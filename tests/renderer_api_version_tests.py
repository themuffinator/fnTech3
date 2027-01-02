"""Verify renderer API version-mismatch rejection and single-pool contract.

Checks:
1. Both GLx and Vulkan GetRefAPI validate apiVersion BEFORE touching any
   expanded refimport_t field or copying *rimp. Proven with an OS guard page
   (VirtualAlloc PAGE_NOACCESS / mmap PROT_NONE) placed immediately after the
   legacy prefix so any speculative out-of-bounds read triggers an immediate
   hardware fault even without ASan.
2. When built dynamic renderer DLLs/SOs are supplied as arguments (or via
   FNTECH3_RENDERER_MODULES), actually loads each compiled module and invokes
   its exported GetRefAPI against the same hardware-guarded truncated prefix.
3. Confirms tr_public.h appends job-range imports at the tail of refimport_t,
   cl_main.cpp binds them before GetRefAPI, neither renderer creates its own
   worker pool, and both renderers delegate ResampleTexture to the shared
   renderer-common kernel.
"""
from pathlib import Path
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

from compiler_support import engine_fixture_args

ROOT = Path(__file__).resolve().parents[1]

GUARD_PROBE_PREAMBLE = r'''
#include "code/qcommon/q_shared.h"
#include "code/qcommon/qcommon.h"
#include "code/renderercommon/tr_public.h"

#include <cassert>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#undef assert
#define assert(cond) do { if (!(cond)) { std::fprintf(stderr, "CHECK FAILED line %d: %s\n", __LINE__, #cond); std::exit(1); } } while (0)

struct GuardedRegion {
    void *base = nullptr;
    size_t totalSize = 0;
    unsigned char *ptr = nullptr;
};

static size_t PageSize() {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return static_cast<size_t>(si.dwPageSize);
#else
    return static_cast<size_t>(sysconf(_SC_PAGESIZE));
#endif
}

/* Allocates 2 pages: page 0 readable/writable, page 1 inaccessible guard page.
 * Returns a pointer placed exactly `readablePrefixBytes` before the guard page,
 * so reading even 1 byte past `readablePrefixBytes` faults immediately in hardware. */
static GuardedRegion AllocGuardTail(size_t readablePrefixBytes) {
    const size_t page = PageSize();
    assert(readablePrefixBytes > 0 && readablePrefixBytes <= page);
    GuardedRegion r;
    r.totalSize = page * 2;
#ifdef _WIN32
    r.base = VirtualAlloc(nullptr, r.totalSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    assert(r.base != nullptr);
    DWORD oldProt = 0;
    BOOL ok = VirtualProtect(static_cast<unsigned char *>(r.base) + page, page, PAGE_NOACCESS, &oldProt);
    assert(ok != 0);
#else
    r.base = mmap(nullptr, r.totalSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(r.base != MAP_FAILED);
    assert(mprotect(static_cast<unsigned char *>(r.base) + page, page, PROT_NONE) == 0);
#endif
    r.ptr = static_cast<unsigned char *>(r.base) + page - readablePrefixBytes;
    std::memset(r.ptr, 0, readablePrefixBytes);
    return r;
}

static void FreeGuardTail(GuardedRegion &r) {
    if (!r.base) return;
#ifdef _WIN32
    VirtualFree(r.base, 0, MEM_RELEASE);
#else
    munmap(r.base, r.totalSize);
#endif
    r.base = nullptr;
    r.ptr = nullptr;
}

static int g_printCalls = 0;
static char g_lastMessage[512];
static void QDECL MockPrintf(printParm_t, const char *fmt, ...) {
    ++g_printCalls;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(g_lastMessage, sizeof(g_lastMessage), fmt, ap);
    va_end(ap);
}

static comGameBspFormat_t MockGameBspFormat(int) {
    return COM_GAME_BSP_RTCW;
}

static uint32_t MockWorkerCount(void) {
    return 0u;
}

static int MockRunRangeSync(uint32_t, uint32_t, refJobPriority_t, refJobRangeFn_t, void *) {
    return 0;
}
'''


def read(relpath: str) -> str:
    return (ROOT / relpath).read_text(encoding='utf-8')


def detect_module_bits(path: Path) -> int | None:
    data = path.read_bytes()
    if len(data) >= 0x40 and data[:2] == b'MZ':
        pe_offset = struct.unpack_from('<I', data, 0x3C)[0]
        if pe_offset + 6 <= len(data) and data[pe_offset:pe_offset + 4] == b'PE\x00\x00':
            machine = struct.unpack_from('<H', data, pe_offset + 4)[0]
            if machine == 0x014C:
                return 32
            if machine in (0x8664, 0xAA64):
                return 64
    if len(data) >= 5 and data[:4] == b'\x7fELF':
        if data[4] == 1:
            return 32
        if data[4] == 2:
            return 64
    if len(data) >= 4:
        magic = struct.unpack_from('<I', data, 0)[0]
        if magic in (0xFEEDFACE, 0xCEFAEDFE):
            return 32
        if magic in (0xFEEDFACF, 0xCFFAEDFE):
            return 64
    return None


def _select_compiler_for_bits(target_bits: int | None) -> tuple[str, list[str], dict[str, str] | None]:
    if target_bits is None:
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            raise unittest.SkipTest('C++ compiler unavailable')
        return compiler, engine_fixture_args(compiler), None

    candidates: list[tuple[str, list[str], dict[str, str] | None]] = []
    clangxx = shutil.which('clang++')
    gxx = shutil.which('g++')
    if os.name == 'nt':
        if target_bits == 32:
            if clangxx:
                candidates.append((clangxx, ['--target=i686-pc-windows-msvc'], None))
            if gxx:
                candidates.append((gxx, ['-m32'], None))
            mingw32_gxx = Path(r'C:\msys64\mingw32\bin\g++.exe')
            if mingw32_gxx.is_file():
                env = os.environ.copy()
                env['PATH'] = str(mingw32_gxx.parent) + os.pathsep + env.get('PATH', '')
                candidates.append((str(mingw32_gxx), ['-m32', '-static'], env))
        else:
            if clangxx:
                candidates.append((clangxx, ['-DFNTECH3_Q3_ONLY'], None))
            if gxx:
                candidates.append((gxx, ['-m64', '-DFNTECH3_Q3_ONLY'], None))
    else:
        flag = ['-m32'] if target_bits == 32 else ['-m64', '-DFNTECH3_Q3_ONLY']
        for comp in (clangxx, gxx):
            if comp:
                candidates.append((comp, flag, None))

    ptr_bytes = target_bits // 8
    probe_src = f'static_assert(sizeof(void *) == {ptr_bytes}, "bitness"); int main() {{ return 0; }}\n'
    with tempfile.TemporaryDirectory(prefix='ref-api-arch-') as folder:
        src_path = Path(folder) / 'arch.cpp'
        exe_path = Path(folder) / ('arch.exe' if os.name == 'nt' else 'arch')
        src_path.write_text(probe_src, encoding='utf-8')
        for comp, flags, env in candidates:
            built = subprocess.run(
                [comp, *flags, '-std=c++17', str(src_path), '-o', str(exe_path)],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=60,
            )
            if built.returncode == 0:
                return comp, flags, env

    raise unittest.SkipTest(
        f'No {target_bits}-bit C++ compiler/CRT toolchain available in this shell '
        f'to load {target_bits}-bit renderer modules (run fntech3_renderer_module_abi or use a matching arch shell)'
    )


def compile_and_run(
    source: str,
    args: list[str] | None = None,
    target_bits: int | None = None,
) -> subprocess.CompletedProcess[str]:
    compiler, target_flags, env = _select_compiler_for_bits(target_bits)
    with tempfile.TemporaryDirectory(prefix='ref-api-ver-') as folder:
        cpp = Path(folder) / 'probe.cpp'
        exe = Path(folder) / ('probe.exe' if os.name == 'nt' else 'probe')
        cpp.write_text(source, encoding='utf-8')
        cmd = [
            compiler, *target_flags, '-std=c++17', '-O1',
            '-D_CRT_SECURE_NO_WARNINGS', '-I', str(ROOT), str(cpp), '-o', str(exe),
        ]
        if os.name != 'nt':
            cmd.append('-ldl')
        built = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True, timeout=120)
        if built.returncode != 0:
            raise AssertionError(f'Compile failed:\n{built.stdout}\n{built.stderr}')
        options = {'creationflags': subprocess.CREATE_NO_WINDOW} if os.name == 'nt' else {}
        return subprocess.run(
            [str(exe), *(args or [])], cwd=ROOT, env=env, capture_output=True, text=True, timeout=30, **options
        )


class RendererApiVersionTests(unittest.TestCase):
    def test_source_getrefapi_rejects_mismatched_versions_before_touching_expanded_fields(self) -> None:
        source = GUARD_PROBE_PREAMBLE + r'''
refimport_t ri;
static int g_glxPubs = 0;
static void GLX_CompatSetImports(const refimport_t *value) { assert(value == &ri); ++g_glxPubs; }
'''
        for renderer in ('renderer', 'renderervk'):
            code = read(f'code/{renderer}/tr_init.c')
            start = code.index('\tstatic refexport_t\tre;', code.index('refexport_t *GetRefAPI ('))
            end = code.index('// the RE_ functions', start)
            source += f'\nstatic refexport_t *Probe_{renderer}(int apiVersion, refimport_t *rimp) {{\n'
            source += code[start:end] + '\n\treturn &re;\n}\n'

        source += r'''
int main() {
    // Prefix 1: only Printf pointer is readable; guard page starts immediately after Printf.
    const size_t printfOnlyBytes = sizeof(void *);
    // Prefix 2: everything up to (but NOT including) Jobs_WorkerCount (simulates API 36 engine).
    const size_t preJobsBytes = offsetof(refimport_t, Jobs_WorkerCount);
    assert(preJobsBytes > printfOnlyBytes);
    assert(offsetof(refimport_t, Jobs_RunRangeSync) > preJobsBytes);

    GuardedRegion tiny = AllocGuardTail(printfOnlyBytes);
    GuardedRegion api36 = AllocGuardTail(preJobsBytes);
    const auto printfPtr = &MockPrintf;
    std::memcpy(tiny.ptr, &printfPtr, sizeof(printfPtr));
    std::memcpy(api36.ptr, &printfPtr, sizeof(printfPtr));

    const int badVersions[] = {
        INT_MIN, -1, 0, 14, REF_API_VERSION - 2, REF_API_VERSION - 1, REF_API_VERSION + 1, INT_MAX
    };

    for (auto probe : {Probe_renderer, Probe_renderervk}) {
        ri = {};
        ri.GameBspFormat = MockGameBspFormat;
        const refimport_t savedRi = ri;
        g_glxPubs = 0;

        // Hardware guard-page check against BOTH minimal prefix and API-36-sized prefix
        for (int ver : badVersions) {
            for (GuardedRegion *reg : {&tiny, &api36}) {
                g_printCalls = 0;
                g_lastMessage[0] = '\0';
                refexport_t *ret = probe(ver, reinterpret_cast<refimport_t *>(reg->ptr));
                assert(ret == nullptr);
                assert(g_printCalls == 1);
                assert(std::strstr(g_lastMessage, "Mismatched REF_API_VERSION") != nullptr);
                assert(std::memcmp(&ri, &savedRi, sizeof(ri)) == 0);
                assert(g_glxPubs == 0);
            }
        }

        // NULL rimp must never dereference or mutate state
        assert(probe(REF_API_VERSION, nullptr) == nullptr);
        assert(probe(REF_API_VERSION - 1, nullptr) == nullptr);
        assert(std::memcmp(&ri, &savedRi, sizeof(ri)) == 0);

        // Matching version without GameBspFormat rejected cleanly
        refimport_t missingBsp{};
        missingBsp.Printf = MockPrintf;
        g_printCalls = 0;
        assert(probe(REF_API_VERSION, &missingBsp) == nullptr);
        assert(g_printCalls == 1);
        assert(std::memcmp(&ri, &savedRi, sizeof(ri)) == 0);

        // Matching version with optional job imports NULL (unit fixture) succeeds
        refimport_t fixtureValid{};
        fixtureValid.Printf = MockPrintf;
        fixtureValid.GameBspFormat = MockGameBspFormat;
        assert(probe(REF_API_VERSION, &fixtureValid) != nullptr);
        assert(std::memcmp(&ri, &fixtureValid, sizeof(ri)) == 0);

        // Matching version with populated job imports succeeds and preserves pointers
        refimport_t fullValid{};
        fullValid.Printf = MockPrintf;
        fullValid.GameBspFormat = MockGameBspFormat;
        fullValid.Jobs_WorkerCount = MockWorkerCount;
        fullValid.Jobs_RunRangeSync = MockRunRangeSync;
        assert(probe(REF_API_VERSION, &fullValid) != nullptr);
        assert(ri.Jobs_WorkerCount == MockWorkerCount);
        assert(ri.Jobs_RunRangeSync == MockRunRangeSync);
    }

    FreeGuardTail(tiny);
    FreeGuardTail(api36);
    std::printf("Hardware guard-page GetRefAPI version checks passed for GLx and Vulkan.\n");
    return 0;
}
'''
        ran = compile_and_run(source)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_compiled_renderer_modules_reject_mismatched_versions_with_guard_page(self) -> None:
        modules = [m for m in os.environ.get('FNTECH3_RENDERER_MODULES', '').split(os.pathsep) if m]
        if not modules:
            self.skipTest('No compiled renderer modules provided via FNTECH3_RENDERER_MODULES')
        for mod in modules:
            self.assertTrue(Path(mod).is_file(), f'Missing renderer module: {mod}')

        detected_bits = {detect_module_bits(Path(mod)) for mod in modules}
        detected_bits.discard(None)
        if len(detected_bits) > 1:
            self.fail(f'Mixed module architectures in FNTECH3_RENDERER_MODULES: {sorted(detected_bits)}')
        target_bits = next(iter(detected_bits), None)

        source = GUARD_PROBE_PREAMBLE + r'''
using ProbeGetRefAPI_t = refexport_t *(QDECL *)(int apiVersion, refimport_t *rimp);

int main(int argc, char **argv) {
    assert(argc >= 2);
    const size_t printfOnlyBytes = sizeof(void *);
    const size_t preJobsBytes = offsetof(refimport_t, Jobs_WorkerCount);

    GuardedRegion tiny = AllocGuardTail(printfOnlyBytes);
    GuardedRegion api36 = AllocGuardTail(preJobsBytes);
    const auto printfPtr = &MockPrintf;
    std::memcpy(tiny.ptr, &printfPtr, sizeof(printfPtr));
    std::memcpy(api36.ptr, &printfPtr, sizeof(printfPtr));

    const int badVersions[] = { 0, -1, REF_API_VERSION - 2, REF_API_VERSION - 1, REF_API_VERSION + 1 };

    for (int i = 1; i < argc; ++i) {
        const char *path = argv[i];
#ifdef _WIN32
        HMODULE lib = LoadLibraryA(path);
        if (!lib) {
            std::fprintf(stderr, "LoadLibraryA failed for %s (GetLastError=%lu)\n",
                path, static_cast<unsigned long>(GetLastError()));
            std::exit(1);
        }
        FARPROC proc = GetProcAddress(lib, "GetRefAPI");
        ProbeGetRefAPI_t fn = nullptr;
        static_assert(sizeof(fn) == sizeof(proc), "function pointer size mismatch");
        std::memcpy(&fn, &proc, sizeof(fn));
#else
        void *lib = dlopen(path, RTLD_NOW);
        if (!lib) {
            std::fprintf(stderr, "dlopen failed for %s: %s\n", path, dlerror());
            std::exit(1);
        }
        auto fn = reinterpret_cast<ProbeGetRefAPI_t>(dlsym(lib, "GetRefAPI"));
#endif
        assert(fn != nullptr);

        // NULL import pointer rejected cleanly
        assert(fn(REF_API_VERSION, nullptr) == nullptr);
        assert(fn(REF_API_VERSION - 1, nullptr) == nullptr);

        // Mismatched versions against guard-paged truncated prefixes must NOT fault
        for (int ver : badVersions) {
            for (GuardedRegion *reg : {&tiny, &api36}) {
                g_printCalls = 0;
                g_lastMessage[0] = '\0';
                refexport_t *ret = fn(ver, reinterpret_cast<refimport_t *>(reg->ptr));
                assert(ret == nullptr);
                assert(g_printCalls == 1);
                assert(std::strstr(g_lastMessage, "Mismatched REF_API_VERSION") != nullptr);
            }
        }

#ifdef _WIN32
        FreeLibrary(lib);
#else
        dlclose(lib);
#endif
        std::printf("Verified real renderer module version rejection: %s\n", path);
    }

    FreeGuardTail(tiny);
    FreeGuardTail(api36);
    return 0;
}
'''
        ran = compile_and_run(source, modules, target_bits=target_bits)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_single_pool_and_shared_resample_contract(self) -> None:
        public = read('code/renderercommon/tr_public.h')
        self.assertLess(public.index('FS_CloseTempStream'), public.index('Jobs_WorkerCount'))
        self.assertLess(public.index('Jobs_WorkerCount'), public.index('Jobs_RunRangeSync'))

        client = read('code/client/cl_main.cpp')
        init_ref_start = client.index('static void CL_InitRef( void ) {')
        init_ref_end = client.index('\n}\n', init_ref_start)
        init_ref = client[init_ref_start:init_ref_end]
        self.assertLess(init_ref.index('rimp.Jobs_WorkerCount = CL_RefJobsWorkerCount;'),
                        init_ref.index('GetRefAPI( REF_API_VERSION, &rimp )'))
        self.assertLess(init_ref.index('rimp.Jobs_RunRangeSync = CL_RefJobsRunRangeSync;'),
                        init_ref.index('GetRefAPI( REF_API_VERSION, &rimp )'))

        # Neither renderer module may spawn its own thread pool or own Jobs_Init.
        forbidden = (
            r'\bJobs_Init\b',
            r'\bJobs_Shutdown\b',
            r'\bstd::thread\b',
            r'\bCreateThread\b',
            r'\b_beginthread',
            r'\bpthread_create\b',
        )
        for directory in ('code/renderer', 'code/renderervk', 'code/rendererglx'):
            for src in (ROOT / directory).rglob('*'):
                if src.suffix not in {'.c', '.cc', '.cpp', '.h', '.hpp'}:
                    continue
                text = src.read_text(encoding='latin-1')
                for pat in forbidden:
                    self.assertIsNone(
                        re.search(pat, text),
                        f'Renderer module file {src.relative_to(ROOT)} must not own a second thread pool ({pat})',
                    )

        # Both GLx and Vulkan ResampleTexture must delegate to R_ResampleTextureExecute.
        for renderer in ('renderer', 'renderervk'):
            img = read(f'code/{renderer}/tr_image.c')
            self.assertIn('#include "../renderercommon/tr_image_resample.h"', img)
            self.assertIn('R_ResampleTextureExecute( &desc, &opts )', img)
            self.assertNotIn('unsigned\tp1[MAX_TEXTURE_SIZE];', img)
            self.assertNotIn('unsigned\tp2[MAX_TEXTURE_SIZE];', img)


if __name__ == '__main__':
    unittest.main()
