"""Run Vulkan's and GLx's actual fog compositors with recording hosts.

A full-screen sky portal must leave the frame's fog pass available to the
main view. Rejected/disabled views must not consume it either, and a successful
draw must restore cached material/render state before subsequent draws.
"""
import unittest

from entity_sun_shadow_tests import compile_and_run, function, read


HOST = r'''
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
#define FNTECH3_Q3_ONLY 1
#endif
#include "code/qcommon/q_shared.h"
#include "code/renderercommon/tr_global_fog.h"
#include <cassert>
#include <cstring>

enum { VK_NULL_HANDLE = 0,
       VK_PIPELINE_BIND_POINT_GRAPHICS = 5,
       VK_SHADER_STAGE_FRAGMENT_BIT = 7, DEPTH_RANGE_COUNT = 8, VK_DESC_COUNT = 9,
       RDF_NOWORLDMODEL = 1, PV_NONE = 0, VPF_PORTAL = 1, STEREO_CENTER = 0,
       RENDER_PASS_MAIN = 0, RENDER_PASS_POST_BLOOM = 1 };
using VkDescriptorSet = int;
struct viewParms_t {
    int portalView, passFlags, stereoFrame, viewportX, viewportY, viewportWidth, viewportHeight;
    float zFar;
};
static qboolean R_ViewPassIsPortal( const viewParms_t *v ) {
    return ( v->portalView != PV_NONE || ( v->passFlags & VPF_PORTAL ) ) ? qtrue : qfalse;
}
static struct { globalFog_t globalFog; } world;
static struct { decltype(::world) *world; int frameCount, overbrightBits; } tr;
static struct {
    struct { int rdflags; qboolean skyboxPortalScene; } refdef;
    viewParms_t viewParms;
} backEnd;
static struct { int vidWidth, vidHeight; } glConfig = { 800, 600 };
static struct {
    int command_buffer, last_pipeline, depth_range;
    struct { int start, end; qboolean all_bound; } descriptor_set;
    qboolean mvp_stale;
    int scissor_rect[4];
} cmd;
static struct {
    qboolean fboActive;
    int global_fog_pipeline, depth_fade_descriptor, pipeline_layout_post_process, renderPassIndex;
    struct { int main, main_load; } render_pass;
    decltype(::cmd) *cmd;
} vk;
static int vk_current_render_pass;
static cvar_t globalFogCvar, strength, nearPlane, exposure;
static cvar_t *r_globalFog = &globalFogCvar, *r_globalFogStrength = &strength,
              *r_znear = &nearPlane, *r_tonemapExposure = &exposure;
static bool depthReady = true;
static int draws;
static float pushed[12];
float Com_Clamp( float min, float max, float value ) { return value < min ? min : value > max ? max : value; }
static qboolean vk_depth_fade_ready() { return depthReady ? qtrue : qfalse; }
static qboolean vk_scene_linear_enabled() { return qfalse; }
static void vk_invalidate_main_layout( void ) {
    if ( vk.cmd ) { vk.cmd->descriptor_set.all_bound = qfalse; vk.cmd->mvp_stale = qtrue; }
}
template<typename... T> void qvkCmdBindPipeline( T... ) {}
template<typename... T> void qvkCmdBindDescriptorSets( T... ) {}
static void qvkCmdPushConstants( int, int, int, int, size_t size, const float *data ) {
    assert( size == sizeof( pushed ) ); memcpy( pushed, data, size );
}
static void qvkCmdDraw( int, int vertices, int instances, int, int ) {
    assert( vertices == 4 && instances == 1 ); draws++;
}
'''


CHECKS = r'''
static void Frame() {
    tr.world = &world; tr.frameCount++; tr.overbrightBits = 1;
    R_GlobalFogClear( &world.globalFog );
    world.globalFog.loaded = qtrue; world.globalFog.density = 0.0015f;
    world.globalFog.opacity = 0.8f; world.globalFog.start = 64;
    VectorSet( world.globalFog.color, 0.25f, 0.4f, 0.55f );
    backEnd = {}; backEnd.viewParms.viewportWidth = 800;
    backEnd.viewParms.viewportHeight = 600; backEnd.viewParms.zFar = 4096;
    cmd = {}; cmd.last_pipeline = 99; cmd.descriptor_set.all_bound = qtrue; cmd.mvp_stale = qfalse;
    vk = {}; vk.cmd = &cmd; vk.fboActive = qtrue; vk.global_fog_pipeline = 11;
    vk.depth_fade_descriptor = 12; vk.pipeline_layout_post_process = 13;
    vk.render_pass.main = 14; vk.render_pass.main_load = 15;
    vk.renderPassIndex = RENDER_PASS_MAIN;
    vk_current_render_pass = vk.render_pass.main;
    globalFogCvar.integer = 1; strength.value = 1; nearPlane.value = 4; exposure.value = 1;
    depthReady = true;
}

template<typename Change> static void SkippedThenMain( Change change ) {
    Frame();
    auto savedBackEnd = backEnd; auto savedVK = vk; auto savedWorld = world;
    int priorDraws = draws;
    change();
    vk_draw_global_fog();
    assert( draws == priorDraws );
    backEnd = savedBackEnd; vk = savedVK; world = savedWorld; tr.world = &world;
    vk_current_render_pass = vk.render_pass.main;
    globalFogCvar.integer = 1; depthReady = true; strength.value = 1; nearPlane.value = 4;
    vk_draw_global_fog();
    assert( draws == priorDraws + 1 );
    assert( cmd.last_pipeline == VK_NULL_HANDLE && cmd.depth_range == DEPTH_RANGE_COUNT );
    assert( !cmd.descriptor_set.all_bound && cmd.mvp_stale );
    for ( int value : cmd.scissor_rect ) assert( value == -1 );
    assert( pushed[3] == float( 0.8f ) && pushed[4] == 64 && pushed[8] == 4 && pushed[9] == 4096 );
    assert( pushed[11] == 1.0f );
    /* Second eligible call in the same frame must not fog a second time. */
    vk_draw_global_fog();
    assert( draws == priorDraws + 1 );
}

int main() {
    SkippedThenMain( [] { backEnd.refdef.skyboxPortalScene = qtrue; } );
    SkippedThenMain( [] { backEnd.refdef.rdflags = RDF_NOWORLDMODEL; } );
    SkippedThenMain( [] { backEnd.viewParms.portalView = 1; } );
    SkippedThenMain( [] { backEnd.viewParms.passFlags = VPF_PORTAL; } );
    SkippedThenMain( [] { backEnd.viewParms.stereoFrame = 1; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportX = 10; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportY = 10; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportWidth = 400; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportHeight = 300; } );
    SkippedThenMain( [] { vk.fboActive = qfalse; } );
    SkippedThenMain( [] { vk.renderPassIndex = RENDER_PASS_POST_BLOOM; } );
    SkippedThenMain( [] { vk_current_render_pass = 99; } );
    SkippedThenMain( [] { vk.global_fog_pipeline = VK_NULL_HANDLE; } );
    SkippedThenMain( [] { depthReady = false; } );
    SkippedThenMain( [] { tr.world = nullptr; } );
    SkippedThenMain( [] { world.globalFog.loaded = qfalse; } );
    SkippedThenMain( [] { globalFogCvar.integer = 0; } );
    SkippedThenMain( [] { strength.value = 0; } );
    SkippedThenMain( [] { world.globalFog.density = 0; } );
    SkippedThenMain( [] { nearPlane.value = 0; } );
    SkippedThenMain( [] { backEnd.viewParms.zFar = 4; } );
    Frame(); vk_current_render_pass = vk.render_pass.main_load;
    int prior = draws;
    vk_draw_global_fog();
    assert( draws == prior + 1 );
    vk_draw_global_fog();
    assert( draws == prior + 1 );
    return 0;
}
'''


GLX_HOST = r'''
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
#define FNTECH3_Q3_ONLY 1
#endif
#include "code/qcommon/q_shared.h"
#include "code/renderercommon/tr_global_fog.h"
#include <cassert>

enum { RDF_NOWORLDMODEL = 1, PV_NONE = 0, VPF_PORTAL = 1, STEREO_CENTER = 0,
       GL_PROJECTION = 1, GL_MODELVIEW = 2, GL_FRAMEBUFFER = 3, GL_READ_FRAMEBUFFER = 4,
       GL_DRAW_FRAMEBUFFER = 5, GL_COLOR_BUFFER_BIT = 6, GL_NEAREST = 7,
       GL_FRAGMENT_PROGRAM_ARB = 8, CT_TWO_SIDED = 9,
       GLS_DEPTHTEST_DISABLE = 1, GLS_SRCBLEND_ONE = 2, GLS_DSTBLEND_ZERO = 4,
       DUMMY_VERTEX = 1, GLOBAL_FOG_FRAGMENT = 2 };
struct viewParms_t {
    int portalView, passFlags, stereoFrame, viewportX, viewportY, viewportWidth, viewportHeight;
    float zFar;
};
static qboolean R_ViewPassIsPortal( const viewParms_t *v ) {
    return ( v->portalView != PV_NONE || ( v->passFlags & VPF_PORTAL ) ) ? qtrue : qfalse;
}
struct frameBuffer_t { int fbo, color, width, height; };
static struct { globalFog_t globalFog; } world;
static struct { decltype(::world) *world; int frameCount, overbrightBits; } tr;
static struct {
    struct { int rdflags; qboolean skyboxPortalScene; } refdef;
    viewParms_t viewParms;
    qboolean projection2D;
} backEnd;
static struct { int vidWidth, vidHeight; } glConfig = { 800, 600 };
static void TestPrintf( int, const char *, ... ) {}
static struct { void (*Printf)( int, const char *, ... ); } ri = { TestPrintf };
static cvar_t globalFogCvar, strength, nearPlane;
static cvar_t *r_globalFog = &globalFogCvar, *r_globalFogStrength = &strength, *r_znear = &nearPlane;
static qboolean fboEnabled = qtrue, programCompiled = qtrue, globalFogProgramCompiled = qtrue;
static qboolean globalFogCompositorStateLogged = qtrue, globalFogCompositorActiveLogged = qtrue;
static qboolean frameBufferMultiSampling = qfalse, blitMSfbo = qfalse;
static int fboReadIndex = 0, depthFadeTexture = 5;
static frameBuffer_t frameBuffers[2] = { { 1, 10, 800, 600 }, { 2, 20, 800, 600 } };
static bool depthAvail = true, depthReady = true;
static int draws, copies;
float Com_Clamp( float min, float max, float value ) { return value < min ? min : value > max ? max : value; }
static qboolean FBO_DepthTextureAvailable() { return depthAvail ? qtrue : qfalse; }
static qboolean FBO_DepthTextureReady() { return depthReady ? qtrue : qfalse; }
static void FBO_CopyDepthTexture() { copies++; depthReady = true; }
static qboolean FBO_HdrSceneLinearColorMode() { return qfalse; }
static float FBO_TonemapExposure() { return 1.0f; }
static void FBO_BlitMS( qboolean ) {}
static void FBO_Bind( int, int ) {}
static void RB_SetGL2D() { backEnd.projection2D = qtrue; }
static void GL_Cull( int ) {}
static void GL_State( int ) {}
static void GL_BindTexture( int, int ) {}
static void GL_SelectTexture( int ) {}
static void ARB_ProgramEnable( int, int ) {}
static void ARB_ProgramDisable() {}
static void qglMatrixMode( int ) {}
static void qglPushMatrix() {}
static void qglPopMatrix() {}
static void qglColor4f( float, float, float, float ) {}
static void qglProgramLocalParameter4fARB( int, int, float, float, float, float ) {}
static void qglBlitFramebuffer( int, int, int, int, int, int, int, int, int, int ) {}
static void RenderQuad( int w, int h ) { assert( w == 800 && h == 600 ); draws++; }
'''


GLX_CHECKS = r'''
static void Frame() {
    tr.world = &world; tr.frameCount++; tr.overbrightBits = 1;
    R_GlobalFogClear( &world.globalFog );
    world.globalFog.loaded = qtrue; world.globalFog.density = 0.0015f;
    world.globalFog.opacity = 0.8f; world.globalFog.start = 64;
    VectorSet( world.globalFog.color, 0.25f, 0.4f, 0.55f );
    backEnd = {}; backEnd.viewParms.viewportWidth = 800;
    backEnd.viewParms.viewportHeight = 600; backEnd.viewParms.zFar = 4096;
    globalFogCvar.integer = 1; strength.value = 1; nearPlane.value = 4;
    programCompiled = qtrue; globalFogProgramCompiled = qtrue;
    depthAvail = true; depthReady = false; fboReadIndex = 0;
    frameBuffers[0] = { 1, 10, 800, 600 }; frameBuffers[1] = { 2, 20, 800, 600 };
}

template<typename Change> static void SkippedThenMain( Change change ) {
    Frame();
    auto savedBackEnd = backEnd; auto savedWorld = world;
    int priorDraws = draws, priorCopies = copies;
    change();
    FBO_DrawGlobalFog();
    assert( draws == priorDraws && copies == priorCopies );
    backEnd = savedBackEnd; world = savedWorld; tr.world = &world;
    globalFogCvar.integer = 1; strength.value = 1; nearPlane.value = 4;
    programCompiled = qtrue; globalFogProgramCompiled = qtrue;
    depthAvail = true; depthReady = false; fboReadIndex = 0;
    FBO_DrawGlobalFog();
    assert( draws == priorDraws + 1 && copies == priorCopies + 1 );
    FBO_DrawGlobalFog();
    assert( draws == priorDraws + 1 );
}

int main() {
    SkippedThenMain( [] { backEnd.refdef.skyboxPortalScene = qtrue; } );
    SkippedThenMain( [] { backEnd.refdef.rdflags = RDF_NOWORLDMODEL; } );
    SkippedThenMain( [] { backEnd.viewParms.portalView = 1; } );
    SkippedThenMain( [] { backEnd.viewParms.passFlags = VPF_PORTAL; } );
    SkippedThenMain( [] { backEnd.viewParms.stereoFrame = 1; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportX = 10; } );
    SkippedThenMain( [] { backEnd.viewParms.viewportWidth = 400; } );
    SkippedThenMain( [] { depthAvail = false; } );
    SkippedThenMain( [] { world.globalFog.density = 0; } );
    SkippedThenMain( [] { strength.value = 0; } );
    SkippedThenMain( [] { nearPlane.value = 0; } );
    SkippedThenMain( [] { backEnd.viewParms.zFar = 4; } );
    return 0;
}
'''


class RTXGlobalFogViewTests(unittest.TestCase):
    def test_only_the_eligible_world_view_consumes_the_frame_fog_pass(self):
        draw = function(read('code/renderervk/vk.c'), 'void vk_draw_global_fog( void )')
        compile_and_run(self, HOST + draw + CHECKS, prefix='rtx-fog-view-')

    def test_glx_only_the_eligible_world_view_consumes_the_frame_fog_pass(self):
        draw = function(read('code/renderer/tr_arb.c'), 'void FBO_DrawGlobalFog( void )')
        compile_and_run(self, GLX_HOST + draw + GLX_CHECKS, prefix='glx-fog-view-')

    def test_skybox_portal_scene_excluded_from_full_view_post_passes(self):
        vk = read('code/renderervk/vk.c')
        vk_be = read('code/renderervk/tr_backend.c')
        glx_arb = read('code/renderer/tr_arb.c')
        for fn in ('qboolean vk_motion_blur( void )', 'qboolean vk_draw_underwater( void )',
                   'void vk_draw_world_cel_outline( void )'):
            self.assertIn('backEnd.refdef.skyboxPortalScene', function(vk, fn))
        self.assertIn('!backEnd.refdef.skyboxPortalScene', function(vk_be, 'static qboolean RB_IsPrimaryFullView( void )'))
        for fn in ('void FBO_MotionBlur( void )', 'void FBO_DrawUnderwater( void )',
                   'void FBO_DrawWorldCelOutline( void )'):
            self.assertIn('backEnd.refdef.skyboxPortalScene', function(glx_arb, fn))


if __name__ == '__main__':
    unittest.main()
