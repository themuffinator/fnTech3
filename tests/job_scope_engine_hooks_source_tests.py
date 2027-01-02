#!/usr/bin/env python3
# ===========================================================================
# Copyright (C) 2026 fnTech3 contributors
#
# This file is part of fnTech3 and is distributed under the terms of the GNU
# General Public License, version 2 or (at your option) any later version.
# ===========================================================================
"""Source-contract checks for JOB-03 scope invalidation hooks and thread guards."""

import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read_text(rel_path: str) -> str:
    return (ROOT / rel_path).read_text(encoding="utf-8", errors="replace")


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    in_string = False
    in_char = False
    escape = False
    i = brace
    n = len(source)
    while i < n:
        ch = source[i]
        if escape:
            escape = False
            i += 1
            continue
        if in_string:
            if ch == "\\":
                escape = True
            elif ch == '"':
                in_string = False
            i += 1
            continue
        if in_char:
            if ch == "\\":
                escape = True
            elif ch == "'":
                in_char = False
            i += 1
            continue
        if ch == "/" and i + 1 < n and source[i + 1] == "/":
            nl = source.find("\n", i)
            i = n if nl == -1 else nl + 1
            continue
        if ch == "/" and i + 1 < n and source[i + 1] == "*":
            end = source.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        if ch == '"':
            in_string = True
        elif ch == "'":
            in_char = True
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
        i += 1
    raise AssertionError(f"Unclosed function body for {signature}")


class JobScopeEngineHooksTests(unittest.TestCase):
    def test_common_init_shutdown_error_and_hunk_hooks(self):
        common = read_text("code/qcommon/common.c")

        com_init = extract_function(common, "void Com_Init( char *commandLine ) {")
        self.assertIn("com_jobWorkers", com_init)
        self.assertIn("Jobs_Init(", com_init)
        self.assertLess(com_init.index("Com_InitGameProfile();"), com_init.index("Jobs_Init("))
        self.assertLess(com_init.index("Jobs_Init("), com_init.index("VM_Init();"))
        self.assertIn("Q_SetVaOwnerThreadGuard( Jobs_AssertOwnerThread );", com_init)
        # Startup failure landing must still begin with Com_RaiseUnwoundError and join workers.
        init_landing = com_init[com_init.index("if ( Q_setjmp( abortframe ) ) {") :]
        init_landing = init_landing[: init_landing.index("\n\t}")]
        self.assertTrue(
            init_landing.split("{", 1)[1].lstrip().startswith("Com_RaiseUnwoundError();")
        )
        self.assertIn("Jobs_Shutdown();", init_landing)

        com_error = extract_function(
            common, "void NORETURN FORMAT_PRINTF(2, 3) QDECL Com_Error( errorParm_t code, const char *fmt, ... ) {"
        )
        self.assertIn('Jobs_AssertOwnerThread( "Com_Error" );', com_error)
        self.assertIn("Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );", com_error)
        self.assertLess(
            com_error.index("Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );"),
            com_error.index("SV_Shutdown("),
        )

        com_shutdown = extract_function(common, "static void Com_Shutdown( void ) {")
        self.assertIn("Jobs_Shutdown();", com_shutdown)
        self.assertLess(
            com_shutdown.index("Jobs_Shutdown();"),
            com_shutdown.index("Zmq_ShutdownRuntime();"),
        )
        self.assertIn("Q_SetVaOwnerThreadGuard( NULL );", com_shutdown)

        hunk_clear = extract_function(
            common, "static void Hunk_ClearInternal( qboolean preserveGame ) {"
        )
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );", hunk_clear)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );", hunk_clear)
        self.assertLess(
            hunk_clear.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );"),
            hunk_clear.index("hunk_low.mark = 0;"),
        )

        hunk_mark = extract_function(common, "void Hunk_ClearToMark( void ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );", hunk_mark)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );", hunk_mark)
        self.assertLess(
            hunk_mark.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );"),
            hunk_mark.index("hunk_low.permanent"),
        )

    def test_filesystem_and_pure_list_hooks_without_restart(self):
        files = read_text("code/qcommon/files.c")

        fs_shutdown = extract_function(files, "void FS_Shutdown( qboolean closemfp )")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_FS );", fs_shutdown)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );", fs_shutdown)
        self.assertLess(
            fs_shutdown.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );"),
            fs_shutdown.index("FS_FreeHeapFileBuffers();"),
        )

        fs_pure = extract_function(
            files, "void FS_PureServerSetLoadedPaks( const char *pakSums, const char *pakNames ) {"
        )
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_FS );", fs_pure)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );", fs_pure)
        self.assertIn("Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );", fs_pure)
        self.assertLess(
            fs_pure.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );"),
            fs_pure.index("fs_numServerPaks = c;"),
        )

        fs_ref = extract_function(
            files, "void FS_PureServerSetReferencedPaks( const char *pakSums, const char *pakNames ) {"
        )
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_FS );", fs_ref)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );", fs_ref)
        self.assertIn("Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );", fs_ref)

        fs_reorder = extract_function(files, "static void FS_ReorderPurePaks( void )")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_FS );", fs_reorder)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );", fs_reorder)

        fs_restart = extract_function(files, "void FS_Restart( int checksumFeed ) {")
        self.assertIn("Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );", fs_restart)

        fs_cond = extract_function(
            files, "qboolean FS_ConditionalRestart( int checksumFeed, qboolean clientRestart )"
        )
        self.assertLess(
            fs_cond.index("FS_ReorderPurePaks();"),
            fs_cond.index("Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );"),
        )

    def test_client_renderer_disconnect_and_dll_pin_hooks(self):
        cl_main = read_text("code/client/cl_main.cpp")
        self.assertIn("static jobPin_t cl_rendererJobPin = JOB_PIN_INVALID_INIT;", cl_main)

        cl_shutdown_all = extract_function(cl_main, "void CL_ShutdownAll( void ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );", cl_shutdown_all)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );", cl_shutdown_all)
        self.assertLess(
            cl_shutdown_all.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );"),
            cl_shutdown_all.index("re.Shutdown( REF_KEEP_CONTEXT );"),
        )

        cl_shutdown_ref = extract_function(cl_main, "static void CL_ShutdownRef( refShutdownCode_t code ) {")
        self.assertIn("Jobs_ScopeClose(", cl_shutdown_ref)
        self.assertIn("Jobs_ScopeDrain(", cl_shutdown_ref)
        self.assertIn("Jobs_PinRelease( cl_rendererJobPin )", cl_shutdown_ref)
        self.assertLess(
            cl_shutdown_ref.index("Jobs_ScopeDrain("),
            cl_shutdown_ref.index("re.Shutdown( code );"),
        )
        self.assertLess(
            cl_shutdown_ref.index("Jobs_PinRelease( cl_rendererJobPin )"),
            cl_shutdown_ref.index("Sys_UnloadLibrary( rendererLib );"),
        )

        cl_init_ref = extract_function(cl_main, "static void CL_InitRef( void ) {")
        self.assertIn("cl_rendererJobPin = Jobs_PinCreate(", cl_init_ref)

        cl_init_renderer = extract_function(cl_main, "static void CL_InitRenderer( void ) {")
        self.assertLess(
            cl_init_renderer.index("re.BeginRegistration( &cls.glconfig );"),
            cl_init_renderer.index("Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );"),
        )

        cl_disconnect = extract_function(cl_main, "qboolean CL_Disconnect( qboolean showMainMenu ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP );", cl_disconnect)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP );", cl_disconnect)
        self.assertLess(
            cl_disconnect.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP );"),
            cl_disconnect.index("CL_ClearState();"),
        )

        cl_vid = extract_function(cl_main, "static void CL_Vid_Restart( refShutdownCode_t shutdownCode ) {")
        self.assertLess(
            cl_vid.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_RENDERER );"),
            cl_vid.index("CL_ShutdownRef( shutdownCode );"),
        )

        cl_shutdown = extract_function(cl_main, "void CL_Shutdown( const char *finalmsg, qboolean quit ) {")
        self.assertLess(
            cl_shutdown.index("Jobs_ScopeDrain("),
            cl_shutdown.index("CL_ShutdownRef("),
        )

    def test_server_and_collision_map_hooks(self):
        sv_init = read_text("code/server/sv_init.cpp")
        sv_spawn = extract_function(
            sv_init, "void SV_SpawnServer( const char *mapname, qboolean killBots ) {"
        )
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );", sv_spawn)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );", sv_spawn)
        self.assertIn("Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );", sv_spawn)
        self.assertLess(
            sv_spawn.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );"),
            sv_spawn.index("Hunk_ClearForMap();"),
        )

        sv_shutdown = extract_function(sv_init, "void SV_Shutdown( const char *finalmsg ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );", sv_shutdown)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );", sv_shutdown)
        self.assertLess(
            sv_shutdown.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );"),
            sv_shutdown.index("SV_ClearServer();"),
        )

        sv_clear = extract_function(sv_init, "static void SV_ClearServer( void ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );", sv_clear)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );", sv_clear)

        sv_ccmds = read_text("code/server/sv_ccmds.cpp")
        sv_map_restart = extract_function(sv_ccmds, "static void SV_MapRestart_f( void ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );", sv_map_restart)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );", sv_map_restart)
        self.assertIn("Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );", sv_map_restart)
        self.assertLess(
            sv_map_restart.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );"),
            sv_map_restart.index("SV_RestartGameProgs();"),
        )

        cm_load = read_text("code/qcommon/cm_load.c")
        cm_clear = extract_function(cm_load, "void CM_ClearMap( void ) {")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );", cm_clear)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );", cm_clear)

    def test_sound_reset_and_device_loss_hooks(self):
        snd_main = read_text("code/client/audio/snd_main.cpp")
        s_shutdown = extract_function(snd_main, "extern \"C\" void S_Shutdown( void )")
        self.assertLess(
            s_shutdown.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );"),
            s_shutdown.index("si.Shutdown();"),
        )
        s_disable = extract_function(snd_main, "extern \"C\" void S_DisableSounds( void )")
        self.assertIn("Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );", s_disable)
        self.assertIn("Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );", s_disable)

        backend = read_text("code/client/audio/openal/AudioSystemBackend.inl")
        al_shutdown = extract_function(backend, "void AudioSystem::Shutdown() {")
        self.assertLess(
            al_shutdown.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );"),
            al_shutdown.index("device_.Shutdown();"),
        )
        al_recover = extract_function(backend, "bool AudioSystem::RecoverDevice( bool force ) {")
        self.assertLess(
            al_recover.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );"),
            al_recover.index("device_.RecoverDevice( force );"),
        )
        al_update = extract_function(backend, "bool AudioSystem::UpdateDeviceState( int msec ) {")
        self.assertLess(
            al_update.index("Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );"),
            al_update.index("device_.RecoverDevice( false );"),
        )

    def test_worker_thread_guards_across_forbidden_engine_interfaces(self):
        guard_checks = [
            ("code/qcommon/vm.c", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/qcommon/cvar.c", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/qcommon/cmd.c", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/qcommon/common.c", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/qcommon/files.c", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/qcommon/q_shared.c", "Q_SetVaOwnerThreadGuard"),
            ("code/client/cl_main.cpp", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/client/audio/snd_main.cpp", "JOBS_ASSERT_OWNER_THREAD"),
            ("code/client/audio/openal/AudioSystemBackend.inl", "JOBS_ASSERT_OWNER_THREAD"),
        ]
        for path, token in guard_checks:
            with self.subTest(path=path):
                self.assertIn(token, read_text(path))


if __name__ == "__main__":
    unittest.main()
