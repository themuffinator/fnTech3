"""Run RTX's actual fog compositor with a recording Vulkan host.

A full-screen sky portal must leave the frame's fog pass available to the
main view. Rejected/disabled views must not consume it either, and a successful
draw must restore depth layout and material state before subsequent draws.
"""
import unittest

from entity_sun_shadow_tests import compile_and_run, function, read


HOST = r'''
#define FNTECH3_Q3_ONLY 1
#include "code/qcommon/q_shared.h"
#include "code/renderercommon/tr_global_fog.h"
#include <cassert>
#include <cstring>

enum { VK_NULL_HANDLE = 0,
       VK_PIPELINE_BIND_POINT_GRAPHICS = 5,
       VK_SHADER_STAGE_FRAGMENT_BIT = 7, DEPTH_RANGE_COUNT = 8, VK_DESC_COUNT = 9,
       RDF_NOWORLDMODEL = 1,
       RENDER_PASS_MAIN = 0, RENDER_PASS_POST_BLOOM = 1 };
using VkDescriptorSet = int;
static struct { globalFog_t globalFog; } world;
static struct { decltype(::world) *world; int frameCount, overbrightBits; } tr;
static struct {
    struct { int rdflags; qboolean skyboxPortalScene; } refdef;
    struct { int portalView, stereoFrame, viewportX, viewportY, viewportWidth, viewportHeight;
             float zFar; } viewParms;
} backEnd;
static struct {
    int command_buffer, last_pipeline, depth_range;
    struct { int start, end; } descriptor_set;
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
    cmd = {}; cmd.last_pipeline = 99;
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
    assert( cmd.descriptor_set.start == 0 && cmd.descriptor_set.end == VK_DESC_COUNT - 1 );
    for ( int value : cmd.scissor_rect ) assert( value == -1 );
    assert( pushed[3] == float( 0.8f ) && pushed[4] == 64 && pushed[8] == 4 && pushed[9] == 4096 );
    assert( pushed[11] == 1.0f );
}

int main() {
    SkippedThenMain( [] { backEnd.refdef.rdflags = RDF_NOWORLDMODEL; } );
    SkippedThenMain( [] { vk.fboActive = qfalse; } );
    SkippedThenMain( [] { vk.renderPassIndex = RENDER_PASS_POST_BLOOM; } );
    SkippedThenMain( [] { vk_current_render_pass = 99; } );
    SkippedThenMain( [] { vk.global_fog_pipeline = VK_NULL_HANDLE; } );
    SkippedThenMain( [] { depthReady = false; } );
    SkippedThenMain( [] { tr.world = nullptr; } );
    SkippedThenMain( [] { world.globalFog.loaded = qfalse; } );
    SkippedThenMain( [] { globalFogCvar.integer = 0; } );
    SkippedThenMain( [] { strength.value = 0; } );
    SkippedThenMain( [] { nearPlane.value = 0; } );
    SkippedThenMain( [] { backEnd.viewParms.zFar = 4; } );
    Frame(); vk_current_render_pass = vk.render_pass.main_load;
    int prior = draws;
    vk_draw_global_fog();
    assert( draws == prior + 1 );
    return 0;
}
'''


class RTXGlobalFogViewTests(unittest.TestCase):
    def test_only_the_eligible_world_view_consumes_the_frame_fog_pass(self):
        draw = function(read('code/renderervk/vk.c'), 'void vk_draw_global_fog( void )')
        compile_and_run(self, HOST + draw + CHECKS, prefix='rtx-fog-view-')


if __name__ == '__main__':
    unittest.main()
