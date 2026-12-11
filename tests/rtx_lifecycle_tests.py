"""Execute RTX attachment barriers and descriptor recreation against Vulkan stubs."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
VK_SOURCE = ROOT / "code/renderervk/vk.c"
PREAMBLE = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#define VK_USE_64_BIT_PTR_DEFINES 0
#include "vulkan/vulkan_core.h"
#define ARRAY_LEN(x) (sizeof(x) / sizeof((x)[0]))
#define Com_Memset memset
enum { qfalse, qtrue };
'''


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2]


class RtxLifecycleTests(unittest.TestCase):
    def run_c(self, fixture):
        compiler = next((path for name in ("clang", "gcc", "cc")
                         if (path := shutil.which(name))), None)
        if compiler is None:
            self.skipTest("requires a C11 compiler")
        scratch = ROOT / ".tmp"
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="rtx-lifecycle-", dir=scratch) as folder:
            path = Path(folder)
            code = path / "lifecycle.c"
            executable = path / ("lifecycle.exe" if os.name == "nt" else "lifecycle")
            code.write_text(PREAMBLE + fixture, encoding="utf-8")
            command = [compiler, "-std=c11", "-I", str(ROOT / "code/renderercommon")]
            if (os.name == "nt" and "clang" in Path(compiler).name.lower()
                    and os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() == "x86"):
                command.append("--target=i686-pc-windows-msvc")
            build = subprocess.run([*command, str(code), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_partial_initialization_shutdown_uses_only_available_resources(self):
        source = VK_SOURCE.read_text(encoding="utf-8")
        release = function(source, "void vk_release_resources( void ) {")
        fixture = r'''
#include <stdlib.h>
#define USE_VULKAN_RT 1
#define NUM_COMMAND_BUFFERS 3
#define RENDER_PASS_COUNT 3
#define IMAGE_CHUNK_SIZE 1024
#define VK_CHECK(expression) assert((expression) == VK_SUCCESS)
typedef struct { unsigned buf_offset[4], vbo_offset[4]; } command_t;
static struct {
    VkDevice device; VkDescriptorPool descriptor_pool;
    int pipelines_world_base, pipelines_count, pipeline_create_count, image_chunk_size;
    struct { unsigned soft_cap; } staging_buffer;
    struct { VkPipeline handle[RENDER_PASS_COUNT]; unsigned key; } pipelines[4];
    struct { unsigned uniform_read_offset, vertex_buffer_offset; } tess[NUM_COMMAND_BUFFERS];
    command_t *cmd;
} vk;
typedef struct { VkDeviceMemory allocation; unsigned used; } image_chunk_t;
static struct {
    int num_image_chunks;
    int image_chunks_capacity;
    image_chunk_t *image_chunks;
} vk_world;
static unsigned calls, waits, discards, poolResets, forgotPooled, forgotLuts, memoryFrees, pipelineFrees;
static unsigned rtShutdowns, stagingCleans, statsResets;
static VkResult VKAPI_PTR wait_device(VkDevice device) {
    assert(device != VK_NULL_HANDLE); ++calls; ++waits; return VK_SUCCESS;
}
static PFN_vkDeviceWaitIdle qvkDeviceWaitIdle = wait_device;
static void vk_wait_idle(void) {
    assert(vk.device != VK_NULL_HANDLE && qvkDeviceWaitIdle != NULL);
    VK_CHECK(qvkDeviceWaitIdle(vk.device));
}
static void vk_discard_unfinished_frame(void) { ++calls; ++discards; }
static void vk_forget_pooled_descriptor_sets(void) { ++calls; ++forgotPooled; }
static void vk_forget_color_grade_luts(void) { ++calls; ++forgotLuts; }
static void vk_rt_shutdown(void) { ++calls; ++rtShutdowns; }
static void vk_clean_staging_buffer(void) { ++calls; ++stagingCleans; }
static void vk_reset_transient_stats(void) { ++calls; ++statsResets; }
static void vk_free_memory_allocation(VkDeviceMemory *allocation) {
    assert(*allocation != VK_NULL_HANDLE); *allocation = VK_NULL_HANDLE; ++calls; ++memoryFrees;
}
static void qvkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *allocator) {
    assert(device == vk.device && pipeline != VK_NULL_HANDLE && allocator == NULL);
    assert(pipeline != 11); ++calls; ++pipelineFrees;
}
static VkResult qvkResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    assert(device == vk.device && pool != VK_NULL_HANDLE && flags == 0); ++calls; ++poolResets;
    return VK_SUCCESS;
}
''' + release + r'''
static void configure(void) {
    memset(&vk, 0, sizeof(vk)); memset(&vk_world, 0, sizeof(vk_world));
    calls = waits = discards = poolResets = forgotPooled = forgotLuts = memoryFrees = pipelineFrees = 0;
    rtShutdowns = stagingCleans = statsResets = 0;
    vk.device = (VkDevice)(uintptr_t)1; qvkDeviceWaitIdle = wait_device;
    vk.staging_buffer.soft_cap = 1234;
    for (unsigned i = 0; i < NUM_COMMAND_BUFFERS; ++i) {
        vk.tess[i].uniform_read_offset = 7; vk.tess[i].vertex_buffer_offset = 9;
    }
}
static void check_zero(const void *memory, size_t size) {
    const unsigned char *bytes = memory;
    for (size_t i = 0; i < size; ++i) assert(bytes[i] == 0);
}
int main(void) {
    // Capability rejection can occur before either the device or its dispatch
    // table exists. Repeated shutdown must make no Vulkan calls or state edits.
    for (int missing = 1; missing < 4; ++missing) {
        configure();
        if (missing & 1) vk.device = VK_NULL_HANDLE;
        if (missing & 2) qvkDeviceWaitIdle = NULL;
        unsigned char before[sizeof(vk)]; memcpy(before, &vk, sizeof(vk));
        vk_release_resources(); vk_release_resources();
        assert(calls == 0 && memcmp(before, &vk, sizeof(vk)) == 0);
    }
    // A valid device can precede descriptor-pool and active-command creation.
    // Test each independently, then verify full cleanup retains base pipelines.
    for (int resources = 0; resources < 4; ++resources) {
        configure();
        command_t command; memset(&command, 3, sizeof(command));
        if (resources & 1) vk.descriptor_pool = 3;
        if (resources & 2) vk.cmd = &command;
        vk_world.num_image_chunks = 2;
        vk_world.image_chunks_capacity = 2;
        vk_world.image_chunks = (image_chunk_t *)calloc(2, sizeof(image_chunk_t));
        assert(vk_world.image_chunks != NULL);
        vk_world.image_chunks[0].allocation = 4; vk_world.image_chunks[1].allocation = 5;
        vk.pipelines_world_base = 1; vk.pipelines_count = 3; vk.pipeline_create_count = 4;
        vk.pipelines[0].handle[0] = 11; vk.pipelines[1].handle[0] = 12;
        vk.pipelines[1].handle[2] = 13; vk.pipelines[2].handle[1] = 14;
        vk_release_resources();
        assert(waits == 1 && discards == 1 && rtShutdowns == 1 && stagingCleans == 1 && forgotLuts == 1 && statsResets == 1);
        assert(poolResets == ((resources & 1) != 0) && forgotPooled == ((resources & 1) != 0));
        assert(memoryFrees == 2 && pipelineFrees == 3 && vk.staging_buffer.soft_cap == 0);
        assert(vk.pipelines_count == 1 && vk.pipeline_create_count == 1);
        assert(vk.pipelines[0].handle[0] == 11 && vk.image_chunk_size == IMAGE_CHUNK_SIZE);
        check_zero(&vk_world, sizeof(vk_world)); check_zero(vk.tess, sizeof(vk.tess));
        check_zero(&vk.pipelines[1], 2 * sizeof(vk.pipelines[1]));
        if (resources & 2) check_zero(&command, sizeof(command));
    }
    return 0;
}
'''
        self.run_c(fixture)

    def test_every_combined_depth_stencil_attachment_transitions_both_aspects(self):
        source = VK_SOURCE.read_text(encoding="utf-8")
        transition = function(source, "static void record_image_layout_transition(")
        self.run_c(r'''
enum { ERR_DROP = 1 };
static struct { int stencilBits; } glConfig = { 8 };
static struct {
    VkFormat depth_format;
    VkImage depth_image, depth_fade_image, dlight_shadow_image, spot_shadow_image, csm_shadow_image;
    int synchronization2;
    struct { uint32_t sync2_barriers, legacy_barriers; } stats;
} vk;
static void (*qvkCmdPipelineBarrier2KHR)(VkCommandBuffer, const VkDependencyInfoKHR *) = NULL;
static VkPipelineStageFlags2 vk_pipeline_stage_flags2(VkPipelineStageFlags s) { return s; }
static VkAccessFlags2 vk_access_flags2(VkAccessFlags a) { return a; }
static void fail(int level, const char *message, ...) {
    (void)level; (void)message; assert(!"unexpected layout rejection");
}
static struct { void (*Error)(int, const char *, ...); } ri = {fail};
static VkImageMemoryBarrier observed;
static uint32_t observedSourceStage, observedDestinationStage, barriers;
static void qvkCmdPipelineBarrier(VkCommandBuffer command, VkPipelineStageFlags source,
    VkPipelineStageFlags destination, VkDependencyFlags dependencies,
    uint32_t memoryCount, const VkMemoryBarrier *memory,
    uint32_t bufferCount, const VkBufferMemoryBarrier *buffers,
    uint32_t imageCount, const VkImageMemoryBarrier *images) {
    (void)command; (void)dependencies; (void)memory; (void)buffers;
    assert(memoryCount == 0 && bufferCount == 0 && imageCount == 1);
    observed = images[0]; observedSourceStage = source;
    observedDestinationStage = destination; ++barriers;
}
''' + transition + r'''
static void check(VkImage image, VkImageAspectFlags requested, VkImageAspectFlags expected,
    VkImageLayout oldLayout, VkImageLayout newLayout) {
    uint32_t previous = barriers;
    record_image_layout_transition((VkCommandBuffer)(uintptr_t)1, image,
        requested, oldLayout, newLayout, 0, 0);
    assert(barriers == previous + 1);
    assert(observed.image == image && observed.subresourceRange.aspectMask == expected);
    assert(observed.oldLayout == oldLayout && observed.newLayout == newLayout);
    assert(observed.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    assert(observed.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    assert(observed.subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS);
    assert(observed.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS);
}
int main(void) {
    const VkImage images[] = {11, 12, 101, 102, 103};
    const VkImageAspectFlags depth = VK_IMAGE_ASPECT_DEPTH_BIT;
    const VkImageAspectFlags both = depth | VK_IMAGE_ASPECT_STENCIL_BIT;
    vk.depth_image = 11; vk.depth_fade_image = 12;
    vk.dlight_shadow_image = 101; vk.spot_shadow_image = 102; vk.csm_shadow_image = 103;
    glConfig.stencilBits = 8;
    for (unsigned i = 0; i < ARRAY_LEN(images); ++i) {
        check(images[i], depth, both, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        assert(observed.srcAccessMask == VK_ACCESS_NONE);
        assert(observed.dstAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        check(images[i], depth, both, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        assert(observed.srcAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        assert(observed.dstAccessMask & VK_ACCESS_SHADER_READ_BIT);
        assert(observedSourceStage & VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
        assert(observedDestinationStage == VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        check(images[i], both, both, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    check(201, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    glConfig.stencilBits = 0;
    check(101, depth, depth, VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    return 0;
}
''')

    def test_vk_descriptor_pool_recreation_never_writes_retained_freed_handles(self):
        self.check_descriptor_recreation("renderervk")

    def check_descriptor_recreation(self, renderer):
        source = (ROOT / "code" / renderer / "vk.c").read_text(encoding="utf-8")
        signatures = (["static void vk_update_shadow_attachment_descriptor("]
                      if renderer == "rendererrtx" else [])
        signatures += [("static " if renderer == "rendererrtx" else "") +
                       "void vk_update_attachment_descriptors( void )",
                       "void vk_init_descriptors( void )"]
        production = "\n".join(function(source, signature) for signature in signatures)
        self.run_c(r'''
#define NUM_COMMAND_BUFFERS 3
#define VK_NUM_MENU_BLUR_IMAGES 4
#define VK_CHECK(expression) assert((expression) == VK_SUCCESS)
#define SET_OBJECT_NAME(object, name, type) ((void)0)
enum { RTX_VK_DESC_LAYOUT_STORAGE, RTX_VK_DESC_LAYOUT_UNIFORM,
    RTX_VK_DESC_LAYOUT_SAMPLER, GL_LINEAR, GL_NEAREST };
typedef struct { int gl_mag_filter, gl_min_filter, address_mode,
    max_lod_1_0, noAnisotropy; } Vk_Sampler_Def;
static struct { int integer; } bloom;
#define r_bloom (&bloom)
static struct {
    VkDevice device; VkDescriptorPool descriptor_pool; int blitFilter;
    VkDescriptorSetLayout set_layout_storage, set_layout_uniform, set_layout_sampler;
    struct { VkDescriptorSet descriptor; VkBuffer buffer; } storage;
    struct { VkDescriptorSet uniform_descriptor; VkBuffer vertex_buffer; } tess[NUM_COMMAND_BUFFERS];
    VkImageView color_image_view, motion_blur_image_view, underwater_image_view,
        depth_sample_image_view, depth_fade_image_view, dlight_shadow_image_view, spot_shadow_image_view, csm_shadow_image_view;
    VkDescriptorSet color_descriptor, motion_blur_descriptor, underwater_descriptor,
        depth_sample_descriptor, depth_fade_descriptor, dlight_shadow_descriptor, spot_shadow_descriptor, csm_shadow_descriptor;
    VkImageView bloom_image_view[3], menu_blur_image_view[VK_NUM_MENU_BLUR_IMAGES];
    VkDescriptorSet bloom_image_descriptor[3], menu_blur_descriptor[VK_NUM_MENU_BLUR_IMAGES];
    struct { VkImageView color_image_view; VkDescriptorSet color_descriptor; } screenMap;
    struct { VkImageView color_image_view; VkDescriptorSet source_descriptor, color_descriptor; } liquidSnapshot;
    struct { VkImageView image_view; VkDescriptorSet descriptor; } liquidDepth;
} vk;
static unsigned char alive[4096], updated[4096];
static uint32_t nextHandle, allocationCount, updateCount;
static const VkDescriptorSetLayout *vk_descriptor_layout_ref(int id) {
    static const VkDescriptorSetLayout layouts[] = {1, 2, 3}; return &layouts[id];
}
static VkResult qvkAllocateDescriptorSets(VkDevice device,
    const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *result) {
    (void)device;
    assert(info->descriptorPool == vk.descriptor_pool);
    for (uint32_t i = 0; i < info->descriptorSetCount; ++i) {
        assert(++nextHandle < ARRAY_LEN(alive));
        result[i] = nextHandle; alive[nextHandle] = 1; ++allocationCount;
    }
    return VK_SUCCESS;
}
static void validate_write(VkDescriptorSet set) {
    assert(set > 0 && set < ARRAY_LEN(alive));
    // Resetting a pool invalidates old handles without clearing the engine's
    // fields. A write before their reallocation must fail this assertion.
    assert(alive[set]); assert(updated[set] == 0);
    updated[set] = 1; ++updateCount;
}
static void qvkUpdateDescriptorSets(VkDevice device, uint32_t writeCount,
    const VkWriteDescriptorSet *writes, uint32_t copyCount, const VkCopyDescriptorSet *copies) {
    (void)device; (void)copies; assert(copyCount == 0);
    for (uint32_t i = 0; i < writeCount; ++i) {
        validate_write(writes[i].dstSet);
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            assert(writes[i].pImageInfo && writes[i].pImageInfo->imageView != VK_NULL_HANDLE);
            assert(writes[i].pImageInfo->sampler != VK_NULL_HANDLE);
        }
    }
}
static void vk_update_descriptor_sets(uint32_t count, const VkWriteDescriptorSet *writes) {
    qvkUpdateDescriptorSets(vk.device, count, writes, 0, NULL);
}
static void vk_update_uniform_descriptor(VkDescriptorSet set, VkBuffer buffer) {
    (void)buffer; validate_write(set);
}
static VkSampler vk_find_sampler(const Vk_Sampler_Def *definition) {
    (void)definition; return 99;
}
''' + production + r'''
static void reset_pool(void) {
    memset(alive, 0, sizeof(alive)); memset(updated, 0, sizeof(updated));
    allocationCount = updateCount = 0;
}
static void configure(int withColor, int withBloom, int shadowMask) {
    memset(&vk, 0, sizeof(vk));
    vk.device = (VkDevice)(uintptr_t)1; vk.descriptor_pool = 1;
    bloom.integer = withBloom;
    if (withColor) {
        vk.color_image_view = 10; vk.screenMap.color_image_view = 11;
        vk.motion_blur_image_view = 12; vk.underwater_image_view = 13;
        vk.depth_sample_image_view = 14; vk.liquidSnapshot.color_image_view = 15;
        vk.liquidDepth.image_view = 16;
        for (unsigned i = 0; i < ARRAY_LEN(vk.bloom_image_view); ++i) vk.bloom_image_view[i] = 20 + i;
        // Leave alternating optional pyramid images absent to exercise guards.
        for (unsigned i = 0; i < VK_NUM_MENU_BLUR_IMAGES; i += 2) vk.menu_blur_image_view[i] = 30 + i;
    }
    if (shadowMask & 8) vk.depth_fade_image_view = 43;
    if (shadowMask & 1) vk.dlight_shadow_image_view = 40;
    if (shadowMask & 2) vk.spot_shadow_image_view = 41;
    if (shadowMask & 4) vk.csm_shadow_image_view = 42;
}
int main(void) {
    for (int withColor = 0; withColor <= 1; ++withColor) {
        for (int withBloom = 0; withBloom <= withColor; ++withBloom) {
            for (int shadows = 0; shadows < 16; ++shadows) {
                configure(withColor, withBloom, shadows);
                reset_pool(); vk_init_descriptors();
                assert(allocationCount == updateCount);
                VkDescriptorSet previousShadow = vk.dlight_shadow_descriptor;
                VkDescriptorSet previousStorage = vk.storage.descriptor;
                reset_pool(); // deliberately retain every engine handle
                vk_init_descriptors();
                assert(allocationCount == updateCount);
                assert(vk.storage.descriptor != previousStorage && !alive[previousStorage]);
                if (shadows & 1) {
                    assert(vk.dlight_shadow_descriptor != previousShadow && !alive[previousShadow]);
                    assert(updated[vk.dlight_shadow_descriptor]);
                }
                if (shadows & 2) assert(updated[vk.spot_shadow_descriptor]);
                if (shadows & 4) assert(updated[vk.csm_shadow_descriptor]);
            }
        }
    }
    return 0;
}
''')


if __name__ == "__main__":
    unittest.main()
