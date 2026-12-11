"""Medal of Honor: contract and parity checks for the compatibility gap fixes.

Covers fence-mask brush gating, client cylinder trace parity, shaderNum and
GetShader wiring, MapTime/FileNewer wiring, capture keys, AllowPaused,
CVAR_SAVEGAME/NextCvar/LevelArchiveValid, deferred server disconnect, attached
entity cluster walk, and renderer portal visibility truth table in both GLx
and Vulkan."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8', errors='replace')


def extract_function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


class MohaaCompatGapsTests(unittest.TestCase):
    def test_fence_collision_gated_to_mohaa_point_traces(self):
        cm_trace = read('code/qcommon/cm_trace.c')
        brush_fn = extract_function(cm_trace, 'static void CM_TraceThroughBrush(')
        self.assertIn('cm.mohaaFenceCollision && ( brush->contents & MOHAA_CONTENTS_FENCE ) && tw->isPoint', brush_fn)
        self.assertIn('!( tw->contents & MOHAA_CONTENTS_FENCE )', brush_fn)
        self.assertIn('CM_MOHAA_TraceThroughFence( tw->start, tw->end, leadside, enterFrac )', brush_fn)
        self.assertIn('MOHAA_SURF_BACKSIDE', brush_fn)
        self.assertIn('CM_MOHAA_TraceThroughFence( tw->start, tw->end, leadside2, leaveFrac )', brush_fn)

    def test_client_cylinder_trace_and_shader_queries(self):
        cgame = read('code/client/cl_mohaa_cgame.cpp')
        box = extract_function(cgame, 'void QDECL BoxTrace(')
        tbox = extract_function(cgame, 'void QDECL TransformedBoxTrace(')
        get_sh = extract_function(cgame, 'mohaa::BaseShader *QDECL GetShader(')
        self.assertIn('cylinder ? qtrue : qfalse', box)
        self.assertIn('CM_LastTraceShaderNum()', box)
        self.assertIn('cylinder ? qtrue : qfalse', tbox)
        self.assertIn('CM_LastTraceShaderNum()', tbox)
        self.assertIn('CM_GetShaderInfo( shaderNum )', get_sh)

    def test_server_world_and_game_queries(self):
        world = read('code/server/server_mohaa_world.hpp')
        game = read('code/server/server_mohaa_game.hpp')
        self.assertIn('clip.trace.shaderNum = CM_LastTraceShaderNum();', world)
        self.assertIn('out->shaderNum = in.shaderNum;', world)
        self.assertIn('return CM_MapTime();', game)
        self.assertIn('return FS_FileNewer( source, destination );', game)
        self.assertIn('CM_GetShaderInfo( shaderNum )', game)
        self.assertIn('return Cvar_Next( var );', game)
        self.assertIn('MOHAA_CVAR_SAVEGAME', extract_function(game, 'cvar_t *QDECL CvarGet('))
        self.assertIn('ResetSaveGameCvars();', game)
        self.assertIn('GE_AllowPaused', game)
        self.assertIn('MOHAA_ConvertString(', game)

    def test_savegame_level_archive_validation_and_server_pause(self):
        save = read('code/server/server_mohaa_save.hpp')
        load_fn = extract_function(save, 'void LoadGame( const char *name ) {')
        self.assertIn('GE_LevelArchiveValid', load_fn)
        self.assertLess(load_fn.index('GE_LevelArchiveValid'), load_fn.index('SV_SpawnServer'))
        sv_main = read('code/server/sv_main.cpp')
        pause_fn = extract_function(sv_main, 'static bool SV_CheckPaused( void ) {')
        self.assertIn('Com_GameIsMOHAA() && !SV_MOHAAAllowPaused()', pause_fn)

    def test_capture_keys_deferred_disconnect_and_cluster_walk(self):
        keys = read('code/client/cl_keys.cpp')
        self.assertIn('Com_GameIsMOHAA() && cgvm && CL_MOHAACGameCheckCaptureKey( key, qtrue )', keys)
        cgame_cl = read('code/client/cl_cgame.cpp')
        self.assertIn('CL_MOHAAUIForceMenuOff( true );', cgame_cl)
        self.assertIn('disconnect;pushmenu disconnected', cgame_cl)
        net = read('code/server/server_mohaa_net.hpp')
        self.assertIn('if ( !svCheckEnt->numClusters )', net)
        self.assertNotIn('if ( !svEnt->numClusters )', net)

    def test_renderer_portal_visibility_truth_table_in_both_renderers(self):
        compiler = shutil.which('clang') or shutil.which('gcc')
        if not compiler:
            self.skipTest('C compiler required')
        target = compiler_target_args(compiler)
        if os.name == 'nt' and not target:
            target = ['-DFNTECH3_Q3_ONLY']
        for rel in ('code/renderer/tr_mohaa.c', 'code/renderervk/tr_mohaa.c'):
            src = read(rel)
            fn = extract_function(src, 'qboolean R_MOHAAEntityInView( const trRefEntity_t *ent ) {')
            harness = r'''
#include <assert.h>
#include <stdio.h>
typedef int qboolean;
enum { qfalse, qtrue };
#define VPF_PORTAL           0x01
#define VPF_ALICE_SKY_PORTAL 0x40
#define MOHAA_RF_SKYENTITY    ( 1 << 14 )
#define MOHAA_RF_SHADOW_PLANE ( 1 << 20 )
#define MOHAA_RF_WRAP_FRAMES  ( 1 << 21 )
typedef struct { unsigned int passFlags; } viewParms_t;
typedef struct { viewParms_t viewParms; } trGlobals_t;
typedef struct { struct { struct { int renderfx; } mohaa; } e; } trRefEntity_t;
static trGlobals_t tr;
static qboolean R_ViewPassIsPortal( const viewParms_t *vp ) { return ( vp->passFlags & VPF_PORTAL ) ? qtrue : qfalse; }
''' + fn + r'''
int main(void) {
    trRefEntity_t normal = {0}, portalOnly = {0}, both = {0}, sky = {0};
    portalOnly.e.mohaa.renderfx = MOHAA_RF_SHADOW_PLANE;
    both.e.mohaa.renderfx = MOHAA_RF_WRAP_FRAMES;
    sky.e.mohaa.renderfx = MOHAA_RF_SKYENTITY;

    /* Main view: normal & both draw; portalOnly & sky hidden. */
    tr.viewParms.passFlags = 0;
    assert(R_MOHAAEntityInView(&normal) == qtrue);
    assert(R_MOHAAEntityInView(&both) == qtrue);
    assert(R_MOHAAEntityInView(&portalOnly) == qfalse);
    assert(R_MOHAAEntityInView(&sky) == qfalse);

    /* Non-sky portal pass: portalOnly & both draw; normal & sky hidden. */
    tr.viewParms.passFlags = VPF_PORTAL;
    assert(R_MOHAAEntityInView(&normal) == qfalse);
    assert(R_MOHAAEntityInView(&both) == qtrue);
    assert(R_MOHAAEntityInView(&portalOnly) == qtrue);
    assert(R_MOHAAEntityInView(&sky) == qfalse);

    /* Sky portal pass (with or without VPF_PORTAL): only sky draws. */
    tr.viewParms.passFlags = VPF_ALICE_SKY_PORTAL | VPF_PORTAL;
    assert(R_MOHAAEntityInView(&normal) == qfalse);
    assert(R_MOHAAEntityInView(&both) == qfalse);
    assert(R_MOHAAEntityInView(&portalOnly) == qfalse);
    assert(R_MOHAAEntityInView(&sky) == qtrue);

    puts("ok");
    return 0;
}
'''
            with tempfile.TemporaryDirectory() as directory:
                cfile = Path(directory) / 'vis.c'
                exe = Path(directory) / 'vis.exe'
                cfile.write_text(harness, encoding='utf-8')
                built = subprocess.run([compiler, *target, str(cfile), '-o', str(exe)],
                                       cwd=ROOT, capture_output=True, text=True, timeout=60)
                self.assertEqual(built.returncode, 0, f'{rel}: {built.stdout}{built.stderr}')
                ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
                self.assertEqual(ran.returncode, 0, f'{rel}: {ran.stdout}{ran.stderr}')


if __name__ == '__main__':
    unittest.main()
