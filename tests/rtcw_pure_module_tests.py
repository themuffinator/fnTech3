"""Verify RTCW, ET, Academy and Quake Live packages before pinned native reload."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


PRELUDE = r'''
#include "code/qcommon/game_profile.h"
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
using byte = unsigned char;
using qboolean = int;
using fileHandle_t = int;
enum { qfalse, qtrue };
enum { VM_GAME, VM_CGAME, VM_UI, VM_COUNT };
using vmIndex_t = int;
#define MAX_QPATH 64
#define MAX_OSPATH 256
#define ARCH_STRING "x86"
#define DLL_EXT ".dll"
#define FS_INVALID_HANDLE 0
static comGameProfile_t profile;
const comGameProfile_t *Com_GameProfile() { return &profile; }
static int Com_GameManagerPureModuleFilename(const comGameProfile_t *selected, unsigned slot,
    const char *, const char *, char *out, unsigned bytes) {
    assert(slot < 2 && bytes >= 17);
    const char *name = selected->pureProof == COM_PURE_PROOF_JKA_NATIVE
        ? (slot ? "uix86.dll" : "cgamex86.dll")
        : (slot ? "ui_mp_x86.dll" : "cgame_mp_x86.dll");
    std::memcpy(out, name, std::strlen(name) + 1); return 1;
}
static int FS_FilenameCompare(const char *a, const char *b) {
    while (*a && *b && std::tolower(static_cast<unsigned char>(*a)) == std::tolower(static_cast<unsigned char>(*b))) { ++a; ++b; }
    return *a != *b;
}
static long FS_HashFileName(const char *, unsigned) { return 0; }
struct fileInPack_t { const char *name; unsigned long size; const byte *bytes; fileInPack_t *next; };
struct pack_t { int referenced, exclude, hashSize = 1, pure_checksum; bool pure = true; fileInPack_t *hashTable[1]; };
struct searchpath_t { pack_t *pack; searchpath_t *next; };
static byte payload[9000], pinnedBytes[9000];
static fileInPack_t entry, other;
static pack_t pak, lower;
static searchpath_t paths[3];
static searchpath_t *fs_searchpaths = paths;
static struct { bool zipFile; struct { struct { int z; } file; } handleFiles; } fsh[2];
static int opens, closes, reads, crcChecks, readPosition, caches, writes, loads;
static bool failOpen, failRead, failCrc;
static const fileInPack_t *opened;
static int FS_ModuleReferenceFlag(const char *);
static qboolean FS_PakIsPure(const pack_t *p) { return p->pure; }
static int FS_OpenFileInPak(fileHandle_t *file, pack_t *p, fileInPack_t *e, qboolean unique) {
    assert(unique); ++opens; p->referenced |= FS_GENERAL_REF | FS_ModuleReferenceFlag(e->name);
    if (failOpen) return -1;
    *file = 1; opened = e; readPosition = 0; fsh[1].zipFile = true; fsh[1].handleFiles.file.z = 42;
    return e->size;
}
static int FS_Read(void *out, int count, fileHandle_t file) {
    assert(file == 1 && count > 0 && count <= 4096 && readPosition + count <= opened->size);
    ++reads;
    if (failRead) return count - 1;
    std::memcpy(out, opened->bytes + readPosition, count); readPosition += count; return count;
}
static qboolean FS_ZipPayloadMatches(int archive, const byte *bytes, int length) {
    assert(archive == 42 && bytes == pinnedBytes && length == sizeof(pinnedBytes)); ++crcChecks; return !failCrc;
}
static void FS_FCloseFile(fileHandle_t file) { assert(file == 1); ++closes; }
static void Com_Printf(const char *, ...) {}
struct vmPinnedNative_t { const char *filename; const byte *bytes; int length; };
static vmPinnedNative_t vmPinnedNative[VM_COUNT];
static qboolean VM_HasPinnedNativeModule(vmIndex_t index) { return vmPinnedNative[index].bytes != nullptr; }
static char vmNativeCacheFiles[VM_COUNT][MAX_OSPATH * 3 + 1];
static void Q_strncpyz(char *out, const char *name, size_t size) {
    assert(std::strlen(name) < size);
    std::strcpy(out, name);
}
static void VM_DiscardNativeCacheFile(const char *) { assert(false); }
static const char *VM_NativeCachePath(const char *name, char *out, size_t size) {
    ++caches; Q_strncpyz(out, name, size); return out;
}
static qboolean VM_WriteNativeCacheFile(const char *, const void *bytes, int length) {
    assert(bytes == pinnedBytes && length == sizeof(pinnedBytes)); ++writes; return true;
}
static void *Sys_LoadLibrary(const char *) { ++loads; return &pak; }
static int Q_stricmp(const char *a, const char *b) { return FS_FilenameCompare(a,b); }
'''

QL_PRELUDE = r'''
#undef ARCH_STRING
#undef DLL_EXT
#define ARCH_STRING "i386"
#define DLL_EXT ".so"
#define MAX_STRING_CHARS 1024
#define FNTECH3_QL_LINUX_CLIENT 1
#define Com_sprintf std::snprintf
static const char *vmName[] = {"qagame", "cgame", "ui"};
static qboolean vmQLPure;
static char vmQLClientPaks[MAX_STRING_CHARS];
static bool useCompanion = true;
static const char *Cvar_VariableString(const char *name) {
    assert(!std::strcmp(name, "vm_gameProvider") || !std::strcmp(name, "vm_uiProvider") ||
           !std::strcmp(name, "vm_cgameProvider"));
    return useCompanion ? "fnql" : "retail";
}
int Com_GameIsQuakeLive() { return profile.pureProof == COM_PURE_PROOF_QL_NATIVE; }
'''

CHECKS = r'''
static comGamePureProof_t selectedProof = COM_PURE_PROOF_RTCW_NATIVE;
static const char *CgameName() { return selectedProof == COM_PURE_PROOF_JKA_NATIVE ? "cgamex86.dll" : "cgame_mp_x86.dll"; }
static const char *UIName() { return selectedProof == COM_PURE_PROOF_JKA_NATIVE ? "uix86.dll" : "ui_mp_x86.dll"; }
static void Reset() {
    profile.pureProof = selectedProof;
    for (unsigned i = 0; i < sizeof(payload); ++i) payload[i] = byte(i * 37);
    std::memcpy(pinnedBytes, payload, sizeof(payload));
    entry = {CgameName(), sizeof(payload), payload, nullptr};
    other = entry;
    pak = {}; pak.hashSize = 1; pak.pure = true; pak.hashTable[0] = &entry;
    lower = pak; lower.hashTable[0] = &other;
    // A directory between paks can never satisfy this proof.
    paths[0] = {&pak, paths+1}; paths[1] = {nullptr, paths+2}; paths[2] = {&lower, nullptr};
    for (auto &p : vmPinnedNative) p = {entry.name, pinnedBytes, int(sizeof(pinnedBytes))};
    opens = closes = reads = crcChecks = caches = writes = loads = 0;
    failOpen = failRead = failCrc = false;
}
static qboolean Verify(const char *name = nullptr) {
    return FS_VerifyNativeModulePak(name ? name : CgameName(), pinnedBytes, sizeof(pinnedBytes));
}
int main() {
  for (auto proof : {COM_PURE_PROOF_RTCW_NATIVE, COM_PURE_PROOF_WOLFET_NATIVE, COM_PURE_PROOF_JKA_NATIVE}) {
    selectedProof = proof;
    Reset();
    assert(Verify() && opens == 1 && closes == 1 && reads == 3 && crcChecks == 1);
    assert(pak.referenced == (FS_GENERAL_REF | FS_CGAME_REF) && lower.referenced == 0);
    for (int slot : {VM_CGAME, VM_UI}) {
        Reset();
        entry.name = slot == VM_CGAME ? CgameName() : UIName();
        vmPinnedNative[slot].filename = entry.name;
        assert(VM_LoadPinnedDll(slot, entry.name) == &pak);
        assert(opens == 1 && closes == 1 && caches == 1 && writes == 1 && loads == 1);
        assert(!std::strcmp(vmNativeCacheFiles[slot], entry.name));
        assert(pak.referenced == (FS_GENERAL_REF | (slot == VM_CGAME ? FS_CGAME_REF : FS_UI_REF)));
        pak.referenced = 0;
        assert(VM_LoadPinnedDll(slot, entry.name) == &pak && pak.referenced != 0);
    }
    Reset(); assert(Verify(selectedProof == COM_PURE_PROOF_JKA_NATIVE ? "CGAMEX86.DLL" : "CGAME_MP_X86.DLL"));
    for (int fault = 0; fault < 9; ++fault) {
        Reset(); pak.referenced = 0x80;
        if (fault == 0) failOpen = true;
        if (fault == 1) failRead = true;
        if (fault == 2) failCrc = true;
        if (fault == 3) --entry.size;
        if (fault == 4) pinnedBytes[8192] ^= 1;
        if (fault == 5) { pak.pure = lower.pure = false; }
        if (fault == 6) { pak.exclude = lower.exclude = true; }
        if (fault == 7) { pak.hashTable[0] = lower.hashTable[0] = nullptr; }
        if (fault == 8) entry.size = ~0UL;
        assert(!VM_LoadPinnedDll(VM_CGAME, CgameName()));
        assert(!caches && !writes && !loads && pak.referenced == 0x80 && lower.referenced == 0);
        assert(closes == (fault == 1 || fault == 2 || fault == 4 ? 1 : 0));
    }
    // The highest allowed matching filename owns selection: different bytes
    // must not silently fall through to a matching lower-priority pak.
    Reset();
    byte different[sizeof(payload)]; std::memcpy(different,payload,sizeof(payload));
    different[4096] ^= 1; entry.bytes = different; pak.referenced = 0x80;
    assert(!VM_LoadPinnedDll(VM_CGAME,CgameName()));
    assert(opens == 1 && closes == 1 && reads == 2 && !crcChecks);
    assert(pak.referenced == 0x80 && !lower.referenced && !caches && !writes && !loads);
    entry.bytes = payload;
    assert(VM_LoadPinnedDll(VM_CGAME,CgameName()) == &pak);
    assert(pak.referenced == (0x80 | FS_GENERAL_REF | FS_CGAME_REF) && !lower.referenced);
    pak.referenced = 0;
    assert(VM_LoadPinnedDll(VM_CGAME,CgameName()) == &pak);
    assert(pak.referenced == (FS_GENERAL_REF | FS_CGAME_REF));
    // The verifier applies to the two pure-proof module slots only.
    Reset(); failRead = true;
    assert(VM_LoadPinnedDll(VM_GAME,CgameName()) == &pak && !opens && loads == 1);
    Reset(); pak.pure = false; assert(Verify() && !pak.referenced && lower.referenced);
    Reset(); pak.exclude = true; assert(Verify() && !pak.referenced && lower.referenced);
    Reset();
    fileInPack_t unrelated = {"other", 1, payload, &entry}; pak.hashTable[0] = &unrelated;
    assert(Verify());
    Reset();
    assert(!FS_VerifyNativeModulePak(nullptr,pinnedBytes,sizeof(pinnedBytes)));
    assert(!FS_VerifyNativeModulePak(entry.name,nullptr,sizeof(pinnedBytes)));
    assert(!FS_VerifyNativeModulePak(entry.name,pinnedBytes,0));
    assert(!FS_VerifyNativeModulePak(entry.name,pinnedBytes,-1));
    assert(!FS_VerifyNativeModulePak(entry.name,reinterpret_cast<void *>(UINTPTR_MAX),9));
    for (const char *name : {"vm/cgame.qvm", selectedProof == COM_PURE_PROOF_JKA_NATIVE ? "cgame_mp_x86.dll" : "cgamex86.dll", "qagame_mp_x86.dll", "other/cgame_mp_x86.dll", "../cgame_mp_x86.dll", "other/cgamex86.dll", "../cgamex86.dll"})
        assert(!Verify(name));
    assert(!opens && !pak.referenced);
    assert(!VM_LoadPinnedDll(VM_CGAME, "different.dll") && !caches);
    vmPinnedNative[VM_CGAME].bytes = nullptr;
    assert(!VM_LoadPinnedDll(VM_CGAME, entry.name) && !caches);
    for (auto policy : {COM_PURE_PROOF_QVM, COM_PURE_PROOF_QL_NATIVE, COM_PURE_PROOF_UNAVAILABLE}) {
        Reset(); profile.pureProof = policy; failRead = true;
        assert(!Verify() && !opens);
        // Other profiles retain their existing pinned-module behavior.
        assert(VM_LoadPinnedDll(VM_CGAME, entry.name) == &pak && !opens && loads == 1);
        assert(FS_ModuleReferenceFlag("vm/cgame.qvm") == FS_CGAME_REF);
        assert(FS_ModuleReferenceFlag("vm/ui.qvm") == FS_UI_REF);
        assert(FS_ModuleReferenceFlag("cgame_mp_x86.dll") == 0);
    }
  }
  for (auto slot : {VM_CGAME, VM_UI}) {
    Reset();
    entry.name = other.name = slot == VM_CGAME ? "fnql_cgamei386.so" : "fnql_uii386.so";
    vmPinnedNative[slot].filename = entry.name;
    pak.pure_checksum = -2147483647 - 1;
    lower.pure_checksum = 123;
    int checksum = 999;
    VM_SetQLClientPaks(qtrue, "-2147483648");
    assert(!VM_QLClientPureChecksum(slot, &checksum) && checksum == 999 && !opens);
    profile.pureProof = COM_PURE_PROOF_QL_NATIVE;
    useCompanion = false;
    assert(!VM_QLClientPureChecksum(slot, &checksum) && !opens);
    useCompanion = true;
    assert(VM_QLClientPureChecksum(slot, &checksum) && checksum == pak.pure_checksum);
    assert(!VM_QLClientPureChecksum(VM_GAME, nullptr));
    for (auto list : {"", "123", "2147483648", "0-2147483648", "-21474836480", "-2147483648x"}) {
        VM_SetQLClientPaks(qtrue, list);
        assert(!VM_QLClientPureChecksum(slot, nullptr));
    }
    char huge[MAX_STRING_CHARS+1];
    std::memset(huge, ' ', sizeof(huge));
    std::memcpy(huge, "-2147483648", 11); huge[MAX_STRING_CHARS] = 0;
    VM_SetQLClientPaks(qtrue, huge);
    assert(!VM_QLClientPureChecksum(slot, nullptr));
    VM_SetQLClientPaks(qtrue, "1 -2147483648 123");
    payload[4096] ^= 1;
    assert(!VM_QLClientPureChecksum(slot, nullptr) && !lower.referenced);
    payload[4096] ^= 1;
    failCrc = true;
    assert(!VM_QLClientPureChecksum(slot, nullptr));
    failCrc = false;
    pak.pure = false;
    assert(VM_QLClientPureChecksum(slot, &checksum) && checksum == 123);
    VM_SetQLClientPaks(qfalse, "123");
    assert(!VM_QLClientPureChecksum(slot, nullptr));
    VM_SetQLClientPaks(qtrue, "123");
    vmPinnedNative[slot].filename = "cgamex86.dll";
    assert(!VM_QLClientPureChecksum(slot, nullptr));
    assert(!FS_QLClientModulePak("cgamex86.dll", pinnedBytes, sizeof(pinnedBytes), &checksum));
  }
}
'''


class RTCWPureModuleTests(unittest.TestCase):
    def test_pak_precedence_bytes_crc_references_and_pinned_load_order(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++17 compiler unavailable')
        files = (ROOT / 'code/qcommon/files.c').read_text()
        vm = (ROOT / 'code/qcommon/vm.c').read_text()
        header = (ROOT / 'code/qcommon/qcommon.h').read_text()
        constants = '\n'.join(line for line in header.splitlines() if line.startswith('#define')
                              and any('FS_' + flag + '_REF' in line for flag in ('GENERAL', 'UI', 'CGAME')))
        body = constants + PRELUDE + function(files, 'static int FS_ModuleReferenceFlag(')
        body += function(files, 'static qboolean FS_MatchNativeModuleBytes(')
        body += function(files, 'qboolean FS_VerifyNativeModulePak(')
        body += function(vm, 'static void *VM_LoadPinnedDll(') + QL_PRELUDE
        body += function(files, 'qboolean FS_QLClientModulePak(')
        for signature in ('static qboolean VM_QLCompanionSelected(', 'void VM_SetQLClientPaks(',
                          'static qboolean VM_QLPakListed(', 'qboolean VM_QLClientPureChecksum('):
            body += function(vm, signature)
        body += CHECKS
        (ROOT / '.tmp').mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='rtcw-pure-', dir=ROOT / '.tmp') as temp:
            folder = Path(temp)
            fixture = folder / 'probe.cpp'
            fixture.write_text(body, encoding='utf-8')
            executable = folder / ('probe.exe' if os.name == 'nt' else 'probe')
            build = subprocess.run([compiler, *compiler_target_args(compiler), '-std=c++17', '-I', str(ROOT),
                str(fixture), '-o', str(executable)], capture_output=True, text=True, timeout=60, cwd=ROOT)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=15, cwd=ROOT)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()
