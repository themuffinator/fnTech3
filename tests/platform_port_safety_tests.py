from __future__ import annotations

import unittest
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def read(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8")


class PlatformPortSafetyTests(unittest.TestCase):
    def test_linux_sigint_requests_a_clean_shutdown(self) -> None:
        signals = read("code/unix/linux_signals.cpp")
        unix = read("code/unix/unix_main.cpp")

        self.assertIn("static volatile sig_atomic_t pendingShutdownSignal", signals)
        self.assertIn("signal( SIGINT, shutdown_signal_handler );", signals)
        self.assertNotIn("signal( SIGINT, SIG_IGN );", signals)
        handler = signals[
            signals.index("static void shutdown_signal_handler") :
            signals.index("static void fatal_signal_handler")
        ]
        self.assertIn("pendingShutdownSignal = sig;", handler)
        self.assertNotIn("SV_Shutdown", handler)
        self.assertNotIn("Sys_Exit", handler)
        self.assertIn("Sys_HandlePendingSignals();", unix)

    def test_retail_linux_i386_module_uses_the_native_so_name(self) -> None:
        platform = read("code/qcommon/q_platform.h")
        vm = read("code/qcommon/vm.c")
        build_guide = read("BUILD.md")

        unix_platform = platform[
            platform.index("#else // !defined _WIN32") :
            platform.index("// ============================== Linux")
        ]
        self.assertIn('#define DLL_EXT ".so"', unix_platform)
        self.assertIn(
            '#if defined (__i386__)\n#define ARCH_STRING "i386"',
            unix_platform,
        )
        self.assertIn(
            'name, ARCH_STRING, DLL_EXT, candidate, filename, sizeof( filename ), &installationRoot )',
            vm,
        )
        self.assertIn("qagamei386.so", build_guide)
        self.assertIn("qagamex64.so", build_guide)
        self.assertIn("cannot load PE32 DLLs", build_guide)

    def test_linux_vulkan_and_x11_types_are_width_safe(self) -> None:
        qvk = read("code/unix/linux_qvk.cpp")
        x11 = read("code/unix/linux_glimp.cpp")
        randr = read("code/unix/x11_randr.cpp")

        self.assertIn("size_t i;", qvk)
        self.assertIn("static_cast<Atom>( event.xclient.data.l[0] )", x11)
        query_output = x11.index("void GLimp_QueryDisplayOutput")
        start_opengl = x11.index("static qboolean GLW_StartOpenGL", query_output)
        opengl_guard = x11.rfind("#ifdef USE_OPENGL_API", query_output, start_opengl)
        self.assertGreater(opengl_guard, query_output)
        self.assertIn("int64_t best_dist, best_rate;", randr)
        self.assertIn("int64_t dist, r;", randr)
        self.assertIn("x = (int64_t)*width - modeWidth;", randr)
        self.assertIn("r = (int64_t)*rate - getRefreshRate( mode_info );", randr)

    def test_x11_extension_libraries_outlive_the_display(self) -> None:
        # Observed: a failed DGA probe on XWayland unloaded libXxf86dga while
        # its XESetCloseDisplay hook stayed registered, so every quit crashed
        # inside XCloseDisplay.
        glw = read("code/unix/unix_glw.h")
        x11 = read("code/unix/linux_glimp.cpp")

        helper = glw[
            glw.index("inline void GLW_ReleaseDisplayExtensionLibrary") :
            glw.index("template <std::size_t SymbolCount>")
        ]
        self.assertIn("if ( dpy == NULL )", helper)
        self.assertIn("library.reset();", helper)

        for path, library in (
            ("code/unix/x11_dga.cpp", "d_lib"),
            ("code/unix/x11_randr.cpp", "r_lib"),
            ("code/unix/x11_vidmode.cpp", "v_lib"),
        ):
            with self.subTest(path=path):
                source = read(path)
                self.assertIn(
                    f"GLW_ReleaseDisplayExtensionLibrary( {library} );", source
                )
                self.assertNotIn(f"{library}.reset();", source)

        for shutdown in ("void GLimp_Shutdown(", "void VKimp_Shutdown("):
            with self.subTest(shutdown=shutdown):
                start = x11.index(shutdown)
                body = x11[start : x11.index("\n}\n", start)]
                close = body.index("XCloseDisplay( dpy );")
                cleared = body.index("dpy = NULL;", close)
                for done in ("RandR_Done();", "VidMode_Done();", "DGA_Done();"):
                    self.assertGreater(body.index(done), cleared)

    def test_retail_linux_x64_module_alias_is_dedicated_only(self) -> None:
        vm = read("code/qcommon/vm.c")
        manager = read("code/qcommon/game_profile.cpp")
        self.assertIn("Com_GameManagerNativeModuleCandidate( Com_GameProfile()", vm)
        alias = manager[manager.index("// Preserve the existing Linux game-only x64 alias"):
                        manager.index("name += arch;")]
        self.assertIn('std::strcmp( extension, ".so" )', alias)
        self.assertIn('std::strcmp( arch, "x86_64" )', alias)
        self.assertIn('std::strcmp( module, "qagame" )', alias)
        self.assertIn('arch = "x64";', alias)
        self.assertNotIn('"cgame"', alias)
        self.assertNotIn('"ui"', alias)

    def test_linux_steam_discovery_covers_xdg_snap_and_flatpak(self) -> None:
        unix = read("code/unix/unix_shared.cpp")

        explicit_override = unix.index('getenv( "STEAM_DIR" )')
        xdg = unix.index('getenv( "XDG_DATA_HOME" )')
        snap_environment = unix.index('getenv( "SNAP_USER_COMMON" )')
        snap_home = unix.index('"snap/steam/common/.local/share/Steam"')
        conventional_home = unix.index('".local/share/Steam"', snap_home)
        flatpak = unix.index(
            '".var/app/com.valvesoftware.Steam/.local/share/Steam"'
        )

        self.assertLess(explicit_override, xdg)
        self.assertLess(xdg, snap_environment)
        self.assertLess(snap_environment, snap_home)
        self.assertLess(snap_home, conventional_home)
        self.assertLess(conventional_home, flatpak)
        self.assertGreaterEqual(
            unix.count("platformDataRoot[0] == '/'"),
            2,
            "XDG and Snap roots must be absolute before they affect discovery",
        )

    def test_linux_app_local_runtime_discovery_does_not_depend_on_cwd(self) -> None:
        unix = read("code/unix/unix_main.cpp")
        qcommon = read("code/qcommon/qcommon.h")
        client = read("code/client/cl_main.cpp")
        files = read("code/qcommon/files.c")
        webpak = read("code/client/cl_webpak.cpp")
        steam = read("code/platform/fnql_steam.cpp")

        self.assertIn(
            "#if defined( __APPLE__ ) || defined( __linux__ )\n"
            "static char binaryPath",
            unix,
        )
        self.assertIn("#elif defined (__linux__)", unix)
        self.assertIn("Sys_SetBinaryPath( Sys_BinName( argv[ 0 ] ) );", unix)
        self.assertIn(
            "#if defined(__APPLE__) || defined(__linux__)\n"
            "char    *Sys_DefaultAppPath",
            qcommon,
        )

        loader_start = client.index("static void *CL_LoadRendererLibrary")
        loader_end = client.index("static void CL_InitRef", loader_start)
        loader = client[loader_start:loader_end]
        self.assertIn("defined( __APPLE__ ) || defined( __linux__ )", loader)
        self.assertLess(loader.index("Sys_DefaultAppPath()"), loader.index("Sys_DefaultBasePath()"))

        archive_paths = files[
            files.index("static int FS_RootArchiveBuildArchivePaths") :
            files.index("static int FS_ReadFileFromRootArchive")
        ]
        self.assertIn("defined( __APPLE__ ) || defined( __linux__ )", archive_paths)
        self.assertIn("Sys_DefaultAppPath()", archive_paths)
        self.assertLess(
            archive_paths.index("Sys_DefaultAppPath()"),
            archive_paths.index("Sys_Pwd()"),
        )
        self.assertLess(
            archive_paths.index("Sys_DefaultAppPath()"),
            archive_paths.index("fs_basepath->string"),
        )

        webpak_init = webpak[webpak.index("void CL_WebPak_Init") : webpak.index("void CL_WebPak_Shutdown")]
        self.assertLess(webpak_init.index("Sys_DefaultAppPath()"), webpak_init.index("Sys_Pwd()"))
        self.assertIn("defined( __APPLE__ ) || defined( __linux__ )", webpak_init)

        provider = steam[steam.index("void BuildCandidatePaths") : steam.index("void BuildSteamApiPath")]
        self.assertIn("defined(__APPLE__) || defined(__linux__)", provider)
        self.assertIn("const char *appRoot = Sys_DefaultAppPath()", provider)
        self.assertLess(provider.index("appRoot, PATH_SEP"), provider.index("baseRoot, PATH_SEP"))
        self.assertIn("std::strcmp(appRoot, baseRoot) != 0", provider)

    def test_unix_version_banner_compiles_with_canonical_metadata(self) -> None:
        compiler = shutil.which("clang++") or shutil.which("g++")
        if compiler is None:
            self.skipTest("a native C++ compiler is unavailable")
        unix = read("code/unix/unix_main.cpp")
        start = unix.index("void Sys_PrintBinVersion")
        banner = unix[start:unix.index("\n}", start) + 2]
        fixture = ('#include <cstdio>\n#include "version/fntech3_version.h"\n'
                   '#define OS_STRING "linux"\n#define ARCH_STRING "i386"\n' + banner +
                   '\nint main() { Sys_PrintBinVersion("synthetic-install"); }\n')
        with tempfile.TemporaryDirectory(prefix="fntech3-unix-banner-") as temporary:
            source = Path(temporary) / "banner.cpp"
            source.write_text(fixture, encoding="utf-8")
            for dedicated in (False, True):
                with self.subTest(dedicated=dedicated):
                    # One executable per build: Windows can hold the last one run.
                    name = "banner-dedicated" if dedicated else "banner"
                    executable = Path(temporary) / (name + ".exe" if os.name == "nt" else name)
                    command = [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                               "-I", str(ROOT), str(source), "-o", str(executable)]
                    if (os.name == "nt" and "clang" in Path(compiler).name.lower()
                            and os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() == "x86"):
                        command.append("--target=i686-pc-windows-msvc")
                    if dedicated:
                        command.append("-DDEDICATED")
                    built = subprocess.run(command, capture_output=True, text=True, timeout=60)
                    self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
                    run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                    role = "Dedicated Server" if dedicated else "Client"
                    self.assertIn(f"fnTech3 {role} (linux-i386)", run.stdout)
                    self.assertIn("local install: synthetic-install", run.stdout)

    def test_linux_ansi_console_conversion_is_bounded(self) -> None:
        unix = read("code/unix/unix_main.cpp")

        colorify_start = unix.index("void Sys_ANSIColorify")
        colorify_end = unix.index("void Sys_Print", colorify_start)
        colorify = unix[colorify_start:colorify_end]
        self.assertIn("bufferSize <= 0", colorify)
        self.assertEqual(colorify.count("Q_strcat( buffer, bufferSize, tempBuffer )"), 3)
        self.assertNotIn("strncat", colorify)
        self.assertIn('write( STDOUT_FILENO, "\\033c", 2 );', unix)
        self.assertIn('write( STDOUT_FILENO, "]", 1 );', unix)

    def test_unix_command_line_preserves_argv_values_with_spaces(self) -> None:
        unix = read("code/unix/unix_main.cpp")

        builder_start = unix.index("static bool Sys_CommandLineArgNeedsQuotes")
        builder_end = unix.index("int main(", builder_start)
        builder = unix[builder_start:builder_end]
        self.assertIn("static_cast<unsigned char>( *cursor ) <= ' '", builder)
        self.assertIn("*cursor == ';'", builder)
        self.assertIn("*cursor == '+' && cursor != arg", builder)
        self.assertIn("strchr( arg, '\"' ) == nullptr", builder)
        self.assertEqual(builder.count("cmdline.push_back( '\"' );"), 2)

    def test_win32_display_query_is_available_without_opengl(self) -> None:
        win32 = read("code/win32/win_glimp.cpp")

        query_output = win32.index("void GLimp_QueryDisplayOutput")
        previous_opengl_guard = win32.rfind("#ifdef USE_OPENGL_API", 0, query_output)
        previous_guard_end = win32.rfind("#endif", 0, query_output)
        choose_pixel_format = win32.index("static int GLW_ChoosePFD", query_output)
        opengl_guard = win32.rfind(
            "#ifdef USE_OPENGL_API", query_output, choose_pixel_format
        )

        self.assertGreater(previous_guard_end, previous_opengl_guard)
        self.assertGreater(opengl_guard, query_output)
        self.assertEqual(win32.count("void GLimp_QueryDisplayOutput"), 1)

    def test_supported_renderer_contract_is_consistent(self) -> None:
        cmake = read("CMakeLists.txt")
        makefile = read("Makefile")
        msvc_driver = read("scripts/msvc_meson.py")
        vscode_build = read(".vscode/build-release.ps1")

        self.assertIn('OPTION(USE_VULKAN_RT "Compile ray/path tracing support into the Vulkan renderer" ON)', cmake)
        self.assertIn("SET(RENDERER_DEFAULT glx CACHE STRING", cmake)
        self.assertIn("RENDERER_DEFAULT PROPERTY STRINGS glx vk", cmake)
        self.assertIn("USE_VULKAN_RT    = 1", makefile)
        self.assertIn("RENDERER_DEFAULT = glx", makefile)
        self.assertIn("RE_DrawScaledText=R_VK_DrawScaledText", cmake)
        self.assertIn("RE_DrawScaledText=R_VK_DrawScaledText", makefile)
        self.assertIn(
            'DEFAULT_RENDERERS = ("glx", "vk")',
            msvc_driver,
        )
        self.assertIn("SUPPORTED_RENDERERS = DEFAULT_RENDERERS", msvc_driver)
        self.assertIn("'glx,vk'", vscode_build)
        self.assertIn("'glx', 'vk'", vscode_build)

    def test_renderer_modules_select_their_backend_by_their_own_macros(self) -> None:
        # Meson and Make define USE_OPENGL_API and USE_VULKAN_API for every
        # object; CMake gives them to the client and window-system objects
        # alone. The Vulkan and RTX modules' texture capabilities once tested
        # USE_VULKAN_API, so CMake compiled their OpenGL branch, which cannot
        # build there (GL_CLAMP_TO_EDGE undeclared). A module knows its own
        # backend from its tr_common.h.
        sources = [
            path
            for directory in ("renderer", "renderercommon", "rendererglx", "renderervk")
            for path in sorted((ROOT / "code" / directory).rglob("*"))
            if path.suffix in {".c", ".cpp", ".h", ".hpp"}
        ]
        self.assertTrue(sources)
        offenders = []
        for path in sources:
            text = path.read_text(encoding="utf-8", errors="replace")
            offenders += [
                f"{path.relative_to(ROOT).as_posix()}: {macro}"
                for macro in ("USE_OPENGL_API", "USE_VULKAN_API")
                if macro in text
            ]
        self.assertEqual(offenders, [])
        for renderer in ("renderervk",):
            self.assertIn("#define USE_VULKAN\n", read(f"code/{renderer}/tr_common.h"))
            source = read(f"code/{renderer}/tr_init.c")
            start = source.index("static void RE_GetTextureCapabilities")
            self.assertIn("#ifdef USE_VULKAN\n", source[start : source.index("\n}\n", start)])

    def test_cmake_libjpeg_turbo_build_inherits_the_target_selection(self) -> None:
        # ExternalProject configures libjpeg-turbo on its own. Without these
        # inputs a CMake i686 build (-m32 in CMAKE_C_FLAGS, as Linux CI passes
        # it) built a host x86-64 libjpeg.a and the client link failed.
        cmake = read("CMakeLists.txt")
        jpeg = cmake[
            cmake.index("include(ExternalProject)") :
            cmake.index("add_library(fnql_jpeg STATIC IMPORTED GLOBAL)")
        ]
        external = jpeg.index("ExternalProject_Add(fnql_libjpeg_turbo")
        self.assertIn('"-DCMAKE_C_FLAGS=${CMAKE_C_FLAGS}"', jpeg[:external])
        for variable in (
            "CMAKE_C_COMPILER_ARG1",
            "CMAKE_C_COMPILER_TARGET",
            "CMAKE_SYSROOT",
            "CMAKE_TOOLCHAIN_FILE",
        ):
            self.assertIn(variable, jpeg[:external])
        self.assertIn('"-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"', jpeg[external:])
        self.assertIn("${FNQL_LIBJPEG_TURBO_PLATFORM_ARGS}", jpeg[external:])

    def test_cmake_jka_tests_find_source_root_includes(self) -> None:
        # Meson's implicit include directories put the source root on every
        # test's path, and jka_render_tests.cpp includes code/compat/ from it.
        cmake = read("CMakeLists.txt")
        start = cmake.index("foreach(jka_test ")
        loop = cmake[start : cmake.index("endforeach()", start)]
        self.assertIn(
            'PRIVATE code/compat "${CMAKE_CURRENT_SOURCE_DIR}")',
            loop,
        )
        for name in loop[len("foreach(jka_test ") : loop.index(")")].split():
            for line in read(f"tests/jka_{name}_tests.cpp").splitlines():
                if line.startswith('#include "code/'):
                    self.assertTrue((ROOT / line.split('"')[1]).is_file(), line)

    def test_alsa_preserves_signed_error_results(self) -> None:
        alsa = read("code/unix/linux_snd.cpp")

        self.assertIn("const snd_pcm_sframes_t written", alsa)
        self.assertIn("if ( written < 0 )", alsa)
        self.assertIn("static_cast<snd_pcm_uframes_t>( written )", alsa)
        self.assertIn("while ( ( avail = _snd_pcm_avail_update( handle ) ) >= 0", alsa)

    def test_glx_material_name_formatting_is_bounded(self) -> None:
        glx = read("code/rendererglx/glx_material.cpp")
        start = glx.index("static void GLX_Material_KeyName")
        end = glx.index("static qboolean GLX_Material_AppendSource", start)
        key_name = glx[start:end]

        self.assertIn("Q_strncpyz", key_name)
        self.assertEqual(key_name.count("Q_strcat"), 2)
        self.assertNotIn("snprintf", key_name)

    def test_meson_keeps_fallback_and_windows_policy_composable(self) -> None:
        meson = read("meson.build")

        self.assertIn(
            "quiet_fallback_defaults = fallback_defaults + ['warning_level=0']",
            meson,
        )
        self.assertNotIn("'c_args=-w'", meson)
        self.assertNotIn("'cpp_args=-w'", meson)
        self.assertIn("add_global_arguments(win32_compat_args, language: ['c', 'cpp'])", meson)
        self.assertIn("common_c_args += ['-DWIN32', '-D_WINDOWS', '-DNOMINMAX']", meson)

    def test_make_install_requires_an_explicit_destination(self) -> None:
        makefile = read("Makefile")

        self.assertIn("DESTDIR ?=", makefile)
        self.assertIn("ifneq ($(filter install,$(MAKECMDGOALS)),)", makefile)
        self.assertIn("ifeq ($(strip $(DESTDIR)),)", makefile)
        self.assertIn("DESTDIR is required", makefile)
        self.assertNotIn("DESTDIR=/usr/local/games/quake3", makefile)
        self.assertIn(
            'if [ -d "$(BUILD_DIR)" ]; then find "$(BUILD_DIR)" -type f',
            makefile,
        )
        self.assertNotIn("D_FILES=$(shell find .", makefile)

    def test_cmake_probes_and_fixes_the_32_bit_x86_target(self) -> None:
        cmake = read("CMakeLists.txt")

        self.assertIn("TRY_COMPILE(FNQL_TARGET_IS_32BIT_X86", cmake)
        self.assertNotIn("CHECK_C_SOURCE_COMPILES", cmake)
        self.assertIn("UNSET(FNQL_TARGET_IS_32BIT_X86 CACHE)", cmake)
        self.assertIn("!defined(_M_IX86) && !defined(__i386__)", cmake)
        self.assertIn("sizeof(void *) == 4", cmake)
        self.assertIn("IF(NOT FNQL_TARGET_IS_32BIT_X86)", cmake)
        self.assertIn("fnTech3 shared Q3/QL builds support only 32-bit x86 targets", cmake)
        self.assertIn("SET(RENDEXT _x86)", cmake)
        self.assertNotIn("SET(RENDEXT _x86_64)", cmake)

    def test_cmake_linux_client_enables_available_curl_and_vorbis(self) -> None:
        cmake = read("CMakeLists.txt")

        self.assertIn("OPTION(USE_CURL_DLOPEN", cmake)
        self.assertIn("find_package(CURL QUIET)", cmake)
        self.assertIn(
            "list(APPEND FNQL_CLIENT_COMPILE_DEFINITIONS USE_CURL)", cmake
        )
        self.assertIn(
            "list(APPEND FNQL_CLIENT_COMPILE_DEFINITIONS USE_CURL_DLOPEN)",
            cmake,
        )
        self.assertIn("pkg_check_modules(VORBISFILE QUIET IMPORTED_TARGET vorbisfile)", cmake)
        self.assertIn(
            "list(APPEND FNQL_CLIENT_COMPILE_DEFINITIONS USE_OGG_VORBIS)",
            cmake,
        )
        self.assertIn("PkgConfig::VORBISFILE", cmake)

    def test_cmake_unix_renderer_modules_link_their_math_dependency(self) -> None:
        cmake = read("CMakeLists.txt")

        self.assertIn("FOREACH(FNQL_RENDERER_KIND glx vk)", cmake)
        self.assertIn(
            "TARGET_LINK_LIBRARIES(${FNQL_RENDERER_TARGET} PRIVATE m)", cmake
        )

    def test_legacy_unix_builds_enable_large_file_support(self) -> None:
        # Without it 32-bit glibc's readdir() and stat() fail with EOVERFLOW
        # on inode numbers past 32 bits, and a Make-built server found no paks
        # on a drvfs mount. Meson defines it outside MSVC and macOS.
        makefile = read("Makefile")
        mingw = makefile[
            makefile.index("# SETUP AND BUILD -- MINGW32") :
            makefile.index("# SETUP AND BUILD -- MACOS")
        ]
        macos = makefile[
            makefile.index("# SETUP AND BUILD -- MACOS") :
            makefile.index("# SETUP AND BUILD -- *NIX PLATFORMS")
        ]
        unix = makefile[
            makefile.index("# SETUP AND BUILD -- *NIX PLATFORMS") :
            makefile.index("endif # *NIX platforms")
        ]
        self.assertIn("BASE_CFLAGS += -D_FILE_OFFSET_BITS=64", unix)
        self.assertNotIn("_FILE_OFFSET_BITS", mingw + macos)

        cmake = read("CMakeLists.txt")
        definition = cmake.index(
            "IF(UNIX AND NOT APPLE)\n\tADD_COMPILE_DEFINITIONS(_FILE_OFFSET_BITS=64)\nENDIF()"
        )
        targets = [
            cmake.find(command)
            for command in ("ADD_LIBRARY(", "add_library(", "ADD_EXECUTABLE(", "add_executable(")
        ]
        self.assertLess(definition, min(index for index in targets if index >= 0))

        make = shutil.which("make")
        if make is None and (candidate := Path(r"C:\msys64\usr\bin\make.exe")).is_file():
            make = str(candidate)
        if make is None:
            self.skipTest("GNU Make is unavailable")
        # PLATFORM and COMPILE_PLATFORM choose the branch, so any host can
        # evaluate each one without its toolchain; skipping pkg-config keeps
        # each evaluation under a second on MSYS2.
        flag_sets = ("RELEASE_CFLAGS", "RELEASE_CXXFLAGS", "DEBUG_CFLAGS", "DEBUG_CXXFLAGS")
        recipe = "@echo" + "".join(f" FNQL_LFS_{name}= $({name})" for name in flag_sets)
        for platform, expected in (("linux", True), ("mingw32", False), ("darwin", False)):
            with self.subTest(platform=platform):
                probe = subprocess.run(
                    [
                        make,
                        "-n",
                        "fnql-lfs-probe",
                        f"PLATFORM={platform}",
                        f"COMPILE_PLATFORM={platform}",
                        "ARCH=x86",
                        "COMPILE_ARCH=x86",
                        "BUILD_CLIENT=0",
                        "CC=gcc",
                        "CXX=g++",
                        "PKG_CONFIG=fnql-no-pkg-config",
                        "ZLIB_CFLAGS=",
                        "BUILD_DIR=.tmp/lfs-make-probe-nonexistent",
                        f"--eval=fnql-lfs-probe: ; {recipe}",
                    ],
                    cwd=ROOT,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    check=False,
                    timeout=120,
                )
                self.assertEqual(probe.returncode, 0, probe.stdout)
                line = next(
                    (line for line in probe.stdout.splitlines() if "FNQL_LFS_" in line), ""
                )
                flags: dict[str, list[str]] = {}
                current = None
                for token in line.split():
                    if token.startswith("FNQL_LFS_") and token.endswith("="):
                        current = token[len("FNQL_LFS_") : -1]
                        flags[current] = []
                    elif current is not None:
                        flags[current].append(token)
                self.assertEqual(sorted(flags), sorted(flag_sets), probe.stdout)
                for name, values in flags.items():
                    self.assertEqual(
                        "-D_FILE_OFFSET_BITS=64" in values, expected, f"{platform} {name}"
                    )

    def test_linux_ci_builds_and_verifies_only_i686_artifacts(self) -> None:
        workflow = read(".github/workflows/linux-verification.yml")
        cross_file = read("misc/meson/linux-x86.ini")

        self.assertIn("make-server-i686:", workflow)
        self.assertIn("ARCH=x86", workflow)
        self.assertIn("COMPILE_ARCH=x86", workflow)
        self.assertIn("BUILD_CLIENT=0", workflow)
        self.assertIn("build/release-linux-x86/fntech3.ded", workflow)
        self.assertIn("ELF 32-bit LSB", workflow)
        self.assertIn("meson-x86:", workflow)
        self.assertIn("--cross-file misc/meson/linux-x86.ini", workflow)
        self.assertIn("--wrap-mode=nofallback", workflow)
        self.assertIn("-Dbuild-client=false", workflow)
        self.assertIn("meson-linux-server-only fntech3.ded", workflow)
        self.assertIn("meson-linux-renderers", workflow)
        self.assertIn("-Dbuild-client=true", workflow)
        self.assertIn("-Dbuild-server=false", workflow)
        self.assertIn("-Drenderers=glx,vk", workflow)
        self.assertIn("fnql_${renderer}_x86.so", workflow)
        self.assertIn("Build bundled SDL3 i686 client", workflow)
        self.assertIn("libxcursor-dev:i386", workflow)
        self.assertIn("libxi-dev:i386", workflow)
        self.assertIn("--force-fallback-for=sdl3,fontstash", workflow)
        self.assertIn("-Dsdl=enabled", workflow)
        self.assertIn("meson-linux-sdl fntech3", workflow)
        # Both jobs link the target's zlib; the runner has its i386 runtime
        # library alone unless a job installs the development package.
        jobs = {
            "make-server-i686": workflow.split("  make-server-i686:", 1)[1].split(
                "  meson-x86:", 1
            )[0],
            "meson-x86": workflow.split("  meson-x86:", 1)[1],
        }
        for name, job in jobs.items():
            with self.subTest(job=name):
                self.assertIn("sudo dpkg --add-architecture i386", job)
                self.assertIn("zlib1g-dev:i386", job)
        self.assertIn("Build every CMake i686 target", workflow)
        self.assertIn("-DCMAKE_C_FLAGS=-m32", workflow)
        self.assertIn("-DCMAKE_CXX_FLAGS=-m32", workflow)
        self.assertIn("cmake --build .tmp/cmake-linux-server --parallel 2\n", workflow)
        self.assertNotIn("--target fntech3.ded", workflow)
        self.assertIn(
            "for artifact in fntech3 fntech3.ded fnql_glx_x86.so fnql_vk_x86.so; do",
            workflow,
        )
        self.assertIn('file ".tmp/cmake-linux-server/${artifact}"', workflow)
        self.assertIn(
            "ctest --test-dir .tmp/cmake-linux-server --output-on-failure",
            workflow,
        )
        self.assertIn("Intel 80386", workflow)
        self.assertNotIn("x86_64", workflow)
        self.assertNotIn("ELF 64-bit", workflow)
        self.assertIn("c_args = ['-m32']", cross_file)
        self.assertIn("cpp_args = ['-m32']", cross_file)
        self.assertIn("subsystem = 'linux'", cross_file)
        self.assertIn("cpu_family = 'x86'", cross_file)
        self.assertIn("cpu = 'i686'", cross_file)
        self.assertIn("/usr/lib/i386-linux-gnu/pkgconfig", cross_file)

    def test_meson_server_only_build_skips_client_dependencies(self) -> None:
        meson = read("meson.build")

        self.assertIn("if build_client\n  fontstash_dep = dependency('fontstash'", meson)
        self.assertIn("if build_client\n  freetype_dep = dependency('freetype2'", meson)
        self.assertIn("if build_client and not sdl_opt.disabled()", meson)
        self.assertIn("if build_client and not curl_opt.disabled()", meson)
        self.assertIn("jpeg_source = 'disabled'\nif build_client", meson)
        self.assertIn("if build_client and get_option('ogg-vorbis')", meson)
        self.assertIn("if build_client and renderer_dlopen", meson)
        self.assertIn("if build_client and not renderer_dlopen", meson)
        self.assertIn("'renderer-dlopen': build_client ? renderer_dlopen : false", meson)
        self.assertIn(
            "'renderer modules': build_client and renderer_dlopen ?",
            meson,
        )
        self.assertIn(
            "'static renderer': build_client and not renderer_dlopen ?",
            meson,
        )

    def test_zlib_wrap_is_self_contained_for_clean_fallback_builds(self) -> None:
        zlib_wrap = read("subprojects/zlib.wrap")

        self.assertIn("[wrap-file]", zlib_wrap)
        self.assertIn("directory = zlib-1.3.2", zlib_wrap)
        self.assertIn(
            "source_hash = d7a0654783a4da529d1bb793b7ad9c3318020af77667bcae35f95d0e42a792f3",
            zlib_wrap,
        )
        self.assertIn("dependency_names = zlib", zlib_wrap)
        self.assertNotIn("[wrap-redirect]", zlib_wrap)
        self.assertNotIn("freetype-", zlib_wrap)


if __name__ == "__main__":
    unittest.main()
