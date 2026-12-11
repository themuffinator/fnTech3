"""Execute Alice's polygon view filter and Vulkan RT TIKI traceability / on-demand
posing (code/renderervk/tr_alice.c) against a bounded host.

Pins retail alice.exe's polygon filter (R_AddPolygonSurfaces 0x00491387..
0x004913c2: RF_THIRD_PERSON, RF_SKYENTITY, RF_PORTALENTITY, RF_DUALENTITY),
R_AliceTraceable (sky/portal-only and multi-pass entities left to raster), and
R_AliceTracePose (on-demand posing for frustum-culled skeletal entities without
mutating the back-end entity, plus missing-animation rejection).
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from compiler_support import compiler_target_args
from mesh_tag_tests import function

ROOT = Path(__file__).resolve().parents[1]


def compile_run_c(test, source):
    compiler = shutil.which('clang') or shutil.which('gcc')
    if not compiler:
        test.skipTest('C11 compiler unavailable')
    flags = compiler_target_args(compiler)
    if os.name == 'nt' and not flags:
        flags = ['-DFNTECH3_Q3_ONLY']
    (ROOT / '.tmp').mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='alice-poly-rt-', dir=ROOT / '.tmp') as temp:
        c, exe = Path(temp) / 'probe.c', Path(temp) / 'probe.exe'
        c.write_text(source, encoding='utf-8')
        built = subprocess.run([compiler, *flags, '-std=c11', '-O2', '-I', str(ROOT), str(c), '-o', str(exe)]
                               + ([] if os.name == 'nt' else ['-lm']),
                               cwd=ROOT, capture_output=True, text=True, timeout=120)
        test.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        ran = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=30)
        test.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


def build_source():
    vk_alice = (ROOT / 'code/renderervk/tr_alice.c').read_text(encoding='latin-1')
    prelude = r'''
#define _CRT_SECURE_NO_WARNINGS 1
#include "code/qcommon/q_shared.h"
#include "code/renderercommon/tr_types.h"
#include "code/compat/alice_render_abi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define VPF_PORTAL           0x01
#define VPF_ALICE_SKY_PORTAL 0x40
#define ALICE_SURFACE_NODRAW 0x80

typedef enum { MOD_BAD, MOD_ALICE_TIKI, MOD_MESH } modtype_t;
typedef struct { int passFlags; } viewParms_t;
typedef struct {
    int flags;
    int numVerts;
    int numIndexes;
    int numSkins;
} aliceSurface_t;
typedef struct {
    char name[64];
    modtype_t type;
    const void *aliceModel;
    int numAliceSurfaces;
    aliceSurface_t *aliceSurfaces;
} model_t;
typedef struct { refEntity_t e; } trRefEntity_t;
typedef struct { int aliceRenderfx; } srfPoly_t;
static struct {
    viewParms_t viewParms;
} tr;
static struct { int numSkins; } tr_unused;
#define tr_numSkins_helper 0
static qboolean R_ViewPassIsPortal( const viewParms_t *v ) {
    return ( v->passFlags & VPF_PORTAL ) ? qtrue : qfalse;
}

static qboolean stubCheckResult = qtrue;
static qboolean stubIsSkeletal = qfalse;
static int stubPoseCalls = 0;
static int stubDummyBones = 42;
static const void *stubPoseReturn = &stubDummyBones;

static qboolean RA_TikiCheckAnimation( const void *model, aliceRenderEntity_t *e, const char *name,
    void ( QDECL *print )( printParm_t, const char *, ... ) ) {
    (void)model; (void)name; (void)print;
    if ( !stubCheckResult ) return qfalse;
    if ( e->anim < 0 ) { e->anim = 0; e->frame = 0; }
    return qtrue;
}
static qboolean RA_TikiIsSkeletal( const void *model ) { (void)model; return stubIsSkeletal; }
static const void *RA_TikiPose( const void *model, const aliceRenderEntity_t *e ) {
    (void)model; (void)e;
    stubPoseCalls++;
    return stubPoseReturn;
}
'''
    # tr.numSkins is referenced by R_AliceTraceable; add numSkins to tr.
    prelude = prelude.replace('viewParms_t viewParms;', 'viewParms_t viewParms;\n    int numSkins;')
    fns = (
        function(vk_alice, 'qboolean R_AlicePolyInView(')
        + function(vk_alice, 'qboolean R_AliceTraceable(')
        + function(vk_alice, 'qboolean R_AliceTracePose(')
    )
    main = r'''
int main( void ) {
    srfPoly_t poly;

    /* ---- R_AlicePolyInView (alice.exe 0x00491387..0x004913c2) ---- */
    /* Main view: plain & dual draw; third-person, sky, portal-only do not. */
    tr.viewParms.passFlags = 0;
    poly.aliceRenderfx = 0;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_DUALENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_THIRD_PERSON;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_THIRD_PERSON | FNTECH3_ALICE_RF_DUALENTITY;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_PORTALENTITY;
    assert( !R_AlicePolyInView( &poly ) );

    /* Mirror/portal view (portal without sky): requires PORTALENTITY or DUALENTITY;
     * THIRD_PERSON is allowed in portals. */
    tr.viewParms.passFlags = VPF_PORTAL;
    poly.aliceRenderfx = 0;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_PORTALENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_DUALENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_THIRD_PERSON | FNTECH3_ALICE_RF_DUALENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_THIRD_PERSON;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY | FNTECH3_ALICE_RF_PORTALENTITY;
    assert( !R_AlicePolyInView( &poly ) );

    /* Sky portal view: ONLY RF_SKYENTITY (not portal-only or third-person). */
    tr.viewParms.passFlags = VPF_PORTAL | VPF_ALICE_SKY_PORTAL;
    poly.aliceRenderfx = 0;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY | FNTECH3_ALICE_RF_DUALENTITY;
    assert( R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY | FNTECH3_ALICE_RF_PORTALENTITY;
    assert( !R_AlicePolyInView( &poly ) );
    poly.aliceRenderfx = FNTECH3_ALICE_RF_SKYENTITY | FNTECH3_ALICE_RF_THIRD_PERSON;
    assert( !R_AlicePolyInView( &poly ) );

    /* ---- R_AliceTraceable ---- */
    aliceSurface_t surfs[2] = {
        { 0, 12, 18, 2 },
        { ALICE_SURFACE_NODRAW, 12, 18, 2 },
    };
    int dummyModel = 1;
    model_t mod;
    memset( &mod, 0, sizeof( mod ) );
    strcpy( mod.name, "models/test.tik" );
    mod.type = MOD_ALICE_TIKI;
    mod.aliceModel = &dummyModel;
    mod.numAliceSurfaces = 2;
    mod.aliceSurfaces = surfs;

    trRefEntity_t ent;
    memset( &ent, 0, sizeof( ent ) );
    assert( R_AliceTraceable( &ent, &mod ) );

    /* Sky and portal-only entities never enter the main world's TLAS. */
    ent.e.alice.renderfx = FNTECH3_ALICE_RF_SKYENTITY;
    assert( !R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.renderfx = FNTECH3_ALICE_RF_PORTALENTITY;
    assert( !R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.renderfx = FNTECH3_ALICE_RF_DUALENTITY;
    assert( R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.renderfx = 0;

    /* Custom shader replacement is traceable; customShaderPass (second pass) stays raster. */
    ent.e.customShader = 5;
    ent.e.alice.customShaderPass = qfalse;
    assert( R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.customShaderPass = qtrue;
    assert( !R_AliceTraceable( &ent, &mod ) );
    ent.e.customShader = 0;
    ent.e.alice.customShaderPass = qfalse;

    /* Crossfade on a drawn multi-skin surface stays raster; on a hidden/nodraw surface is ignored. */
    ent.e.alice.surfaces[1] = 0x40;
    assert( R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.surfaces[0] = 0x40;
    assert( !R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.surfaces[0] = 0x44; /* hidden bit 4 suppresses it */
    assert( R_AliceTraceable( &ent, &mod ) );
    ent.e.alice.surfaces[0] = 0;

    /* ---- R_AliceTracePose ---- */
    aliceRenderEntity_t posed;
    /* Frustum-culled skeletal entity (bones == NULL): posed on demand, source untouched. */
    stubCheckResult = qtrue;
    stubIsSkeletal = qtrue;
    stubPoseCalls = 0;
    stubPoseReturn = &stubDummyBones;
    ent.e.alice.bones = NULL;
    ent.e.alice.anim = -3;
    assert( R_AliceTracePose( &ent, &mod, &posed ) );
    assert( stubPoseCalls == 1 && posed.bones == &stubDummyBones && posed.anim == 0 );
    assert( ent.e.alice.bones == NULL && ent.e.alice.anim == -3 );

    /* Already-posed entity reuses its bones without re-posing. */
    ent.e.alice.bones = &stubDummyBones;
    ent.e.alice.anim = 0;
    assert( R_AliceTracePose( &ent, &mod, &posed ) );
    assert( stubPoseCalls == 1 && posed.bones == &stubDummyBones );

    /* Unposable skeletal entity or missing animation file returns false cleanly. */
    ent.e.alice.bones = NULL;
    stubPoseReturn = NULL;
    assert( !R_AliceTracePose( &ent, &mod, &posed ) );
    stubPoseReturn = &stubDummyBones;
    stubCheckResult = qfalse;
    assert( !R_AliceTracePose( &ent, &mod, &posed ) );

    printf( "ok\n" );
    return 0;
}
'''
    return prelude + fns + main


class AlicePolyViewAndRtTests(unittest.TestCase):
    def test_poly_view_filter_and_vk_rt_alice_trace_helpers(self):
        compile_run_c(self, build_source())


if __name__ == '__main__':
    unittest.main()
