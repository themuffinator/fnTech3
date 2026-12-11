"""Execution and source regression tests for Vulkan memory allocation fallbacks."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def normalized_text(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8").replace("\r\n", "\n")


def function_text(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for idx in range(brace, len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                return source[start : idx + 1]
    raise AssertionError(f"unterminated function: {signature}")


def find_c_compiler() -> list[str]:
    for candidate in ("clang", "gcc", "cc"):
        path = shutil.which(candidate)
        if path:
            cmd = [path, "-std=c11", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-variable", "-Werror"]
            if (
                os.name == "nt"
                and "clang" in Path(path).name.lower()
                and os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() == "x86"
            ):
                cmd.append("--target=i686-pc-windows-msvc")
            return cmd
    cl = shutil.which("cl")
    if cl:
        return [cl, "/nologo", "/std:c11", "/W3"]
    raise unittest.SkipTest("no C compiler found on PATH")


def compile_and_run_c(source: str, test: unittest.TestCase) -> str:
    compiler = find_c_compiler()
    tmp_root = ROOT / ".tmp"
    tmp_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vk-mem-fallback-", dir=tmp_root) as td:
        work = Path(td)
        src = work / "probe.c"
        exe = work / ("probe.exe" if os.name == "nt" else "probe")
        src.write_text(source, encoding="utf-8")
        if Path(compiler[0]).stem.lower() == "cl":
            cmd = compiler + [str(src), f"/Fe:{exe}", f"/Fo:{work / 'probe.obj'}"]
        else:
            cmd = compiler + [str(src), "-o", str(exe)]
        build = subprocess.run(cmd, capture_output=True, text=True, check=False)
        test.assertEqual(build.returncode, 0, f"compile failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
        test.assertEqual(run.returncode, 0, f"test binary failed:\n{run.stdout}\n{run.stderr}")
        return run.stdout


COMMON_HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char byte;
typedef int qboolean;
typedef uint64_t VkDeviceSize;
typedef uint32_t VkFlags;
typedef VkFlags VkMemoryPropertyFlags;
typedef VkFlags VkImageUsageFlags;
typedef VkFlags VkImageAspectFlags;
typedef VkFlags VkPipelineStageFlags;
typedef int VkResult;
typedef int VkFormat;
typedef int VkImageLayout;
typedef int VkImage;
typedef int VkImageView;
typedef int VkBuffer;
typedef int VkDeviceMemory;
typedef int VkCommandBuffer;

enum { qfalse = 0, qtrue = 1 };
enum { VK_NULL_HANDLE = 0 };
enum {
    VK_SUCCESS = 0,
    VK_ERROR_OUT_OF_HOST_MEMORY = -1,
    VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
    VK_ERROR_DEVICE_LOST = -4,
    VK_ERROR_MEMORY_MAP_FAILED = -5,
    VK_ERROR_FEATURE_NOT_PRESENT = -8
};
enum {
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x01,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x02,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x04,
    VK_MEMORY_PROPERTY_HOST_CACHED_BIT = 0x08,
    VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT = 0x10
};
enum {
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 1,
    VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR = 2,
    VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 3,
    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 4
};
enum {
    VK_SHARING_MODE_EXCLUSIVE = 0,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 1,
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 2,
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 4,
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 8,
    VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT = 0x40,
    VK_IMAGE_ASPECT_COLOR_BIT = 1,
    VK_IMAGE_VIEW_TYPE_2D = 1,
    VK_COMPONENT_SWIZZLE_IDENTITY = 0,
    VK_IMAGE_LAYOUT_UNDEFINED = 0,
    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL = 5,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL = 7,
    VK_PIPELINE_STAGE_HOST_BIT = 0x4000
};
typedef enum {
    VK_MEMORY_CATEGORY_STAGING = 0,
    VK_MEMORY_CATEGORY_GEOMETRY,
    VK_MEMORY_CATEGORY_STORAGE,
    VK_MEMORY_CATEGORY_STATIC_VBO,
    VK_MEMORY_CATEGORY_WORLD_IMAGE,
    VK_MEMORY_CATEGORY_ATTACHMENTS,
    VK_MEMORY_CATEGORY_READBACK,
    VK_MEMORY_CATEGORY_COUNT
} vk_memory_category_t;

#define VK_WHOLE_SIZE (~(VkDeviceSize)0)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define PAD(base, alignment) (((base) + (alignment) - 1) & ~((alignment) - 1))
#define ARRAY_LEN(x) (sizeof(x) / sizeof((x)[0]))
#define Com_Memset memset
#define Com_Memcpy memcpy
#define SET_OBJECT_NAME(...) ((void)0)
#define VK_CHECK(call) do { VkResult _r = (call); assert(_r == VK_SUCCESS); } while (0)
#define PRINT_ALL 0
#define PRINT_WARNING 1
#define PRINT_DEVELOPER 2
#define ERR_FATAL 0
#define ERR_DROP 1

#define NUM_COMMAND_BUFFERS 2
#define VERTEX_BUFFER_SIZE (4 * 1024 * 1024)
#define VERTEX_BUFFER_SIZE_HI (8 * 1024 * 1024)
#define VERTEX_BUFFER_MIN_SIZE (1 * 1024 * 1024)
#define STAGING_BUFFER_SIZE (2 * 1024 * 1024)
#define STAGING_BUFFER_SIZE_HI (24 * 1024 * 1024)
#define STAGING_BUFFER_SIZE_32BIT (8 * 1024 * 1024)
#define STAGING_BUFFER_MIN_SIZE (256 * 1024)
#define IMAGE_CHUNK_SIZE (32 * 1024 * 1024)
#define MAX_ATTACHMENTS_IN_POOL 26
#define MAX_IMAGE_CHUNKS 1024

typedef struct {
    VkMemoryPropertyFlags propertyFlags;
    uint32_t heapIndex;
} VkMemoryType;
typedef struct {
    VkDeviceSize size;
    VkFlags flags;
} VkMemoryHeap;
typedef struct {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[8];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[4];
} VkPhysicalDeviceMemoryProperties;
typedef struct {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
} VkMemoryRequirements;
typedef struct {
    int sType;
    const void *pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;
typedef struct {
    int sType;
    const void *pNext;
    VkImage image;
    VkBuffer buffer;
} VkMemoryDedicatedAllocateInfoKHR;
typedef struct {
    int sType;
    const void *pNext;
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    int sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;
typedef struct {
    int r, g, b, a;
} VkComponentMapping;
typedef struct {
    VkImageAspectFlags aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange;
typedef struct {
    int sType;
    const void *pNext;
    VkFlags flags;
    VkImage image;
    int viewType;
    VkFormat format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;
typedef struct {
    VkImageAspectFlags aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers;
typedef struct {
    int32_t x, y, z;
} VkOffset3D;
typedef struct {
    uint32_t width, height, depth;
} VkExtent3D;
typedef struct {
    VkDeviceSize bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct {
    VkDeviceMemory memory;
    VkDeviceSize size;
    uint32_t memory_type_index;
    VkMemoryPropertyFlags properties;
    vk_memory_category_t category;
    qboolean transient;
} vk_memory_allocation_t;

typedef struct {
    VkImage handle;
    int internalFormat;
} image_t;

typedef struct {
    vk_memory_allocation_t allocation;
    VkDeviceSize used;
} ImageChunk;

typedef struct {
    VkBuffer vertex_buffer;
    vk_memory_allocation_t vertex_buffer_allocation;
    byte *vertex_buffer_ptr;
    VkDeviceSize vertex_buffer_offset;
} vk_tess_t;

static struct {
    int device;
    int physical_device;
    qboolean dedicatedAllocation;
    uint32_t image_chunk_size;
    VkDeviceSize dedicated_memory_size;
    vk_memory_allocation_t image_memory[MAX_ATTACHMENTS_IN_POOL];
    uint32_t image_memory_count;
    vk_memory_allocation_t geometry_buffer_allocation;
    VkDeviceSize geometry_buffer_size;
    VkDeviceSize geometry_buffer_size_new;
    vk_tess_t tess[NUM_COMMAND_BUFFERS];
    struct {
        VkBuffer handle;
        vk_memory_allocation_t allocation;
        VkDeviceSize size;
        VkDeviceSize soft_cap;
        byte *ptr;
    } staging_buffer;
    struct {
        VkDeviceSize memory_allocated;
        VkDeviceSize memory_peak_allocated;
        VkDeviceSize memory_by_category[VK_MEMORY_CATEGORY_COUNT];
        uint32_t memory_allocations;
        uint32_t memory_peak_allocations;
        uint32_t memory_allocations_by_category[VK_MEMORY_CATEGORY_COUNT];
    } stats;
} vk;

static struct {
    int num_image_chunks;
    int image_chunks_capacity;
    ImageChunk *image_chunks;
} vk_world;

static int g_warnings = 0;
static int g_fatal_calls = 0;
static char g_last_error[256];
static const char *va(const char *fmt, ...) {
    static char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}
static void stub_printf(int level, const char *fmt, ...) {
    va_list ap;
    if (level == PRINT_WARNING) g_warnings++;
    va_start(ap, fmt);
    va_end(ap);
    (void)fmt;
}
static void stub_error(int code, const char *fmt, ...) {
    va_list ap;
    (void)code;
    g_fatal_calls++;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof(g_last_error), fmt, ap);
    va_end(ap);
    fprintf(stderr, "FATAL: %s\n", g_last_error);
    exit(2);
}
static struct {
    void (*Printf)(int, const char *, ...);
    void (*Error)(int, const char *, ...);
} ri = { stub_printf, stub_error };

static const char *vk_result_string(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        default: return "VK_ERROR";
    }
}

/* Mock GPU memory & object accounting */
static VkPhysicalDeviceMemoryProperties g_mem_props;
static VkDeviceSize g_max_host_alloc = VK_WHOLE_SIZE;
static VkDeviceSize g_max_host_map = VK_WHOLE_SIZE;
static VkDeviceSize g_max_device_alloc = VK_WHOLE_SIZE;
static VkDeviceSize g_max_fallback_alloc = VK_WHOLE_SIZE;
static VkResult g_forced_alloc_error = VK_SUCCESS;
static int g_live_buffers = 0;
static int g_live_memories = 0;
static int g_live_maps = 0;
static int g_next_handle = 10;
static int g_dedicated_alloc_count = 0;
static VkImage g_last_dedicated_image = 0;
static byte g_mem_backing[64][64];
static VkDeviceSize g_mem_size_by_handle[512];
static uint32_t g_mem_type_by_handle[512];
static byte *g_dynamic_staging_backing = NULL;

static void init_rtx4060_memory_props(void) {
    memset(&g_mem_props, 0, sizeof(g_mem_props));
    g_mem_props.memoryTypeCount = 5;
    g_mem_props.memoryTypes[0].propertyFlags = 0; /* non-device-local fallback */
    g_mem_props.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    g_mem_props.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    g_mem_props.memoryTypes[3].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    g_mem_props.memoryTypes[4].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

static void qvkGetPhysicalDeviceMemoryProperties(int pd, VkPhysicalDeviceMemoryProperties *props) {
    (void)pd;
    *props = g_mem_props;
}
static VkResult qvkCreateBuffer(int dev, const VkBufferCreateInfo *info, const void *alloc, VkBuffer *out) {
    (void)dev; (void)alloc;
    g_live_buffers++;
    *out = ++g_next_handle;
    g_mem_size_by_handle[*out & 511] = info->size;
    return VK_SUCCESS;
}
static void qvkDestroyBuffer(int dev, VkBuffer buf, const void *alloc) {
    (void)dev; (void)alloc;
    if (buf != VK_NULL_HANDLE) {
        g_live_buffers--;
        assert(g_live_buffers >= 0);
    }
}
static void qvkGetBufferMemoryRequirements(int dev, VkBuffer buf, VkMemoryRequirements *req) {
    (void)dev;
    req->size = g_mem_size_by_handle[buf & 511];
    req->alignment = 256;
    req->memoryTypeBits = (1u << 2) | (1u << 3) | (1u << 4);
}
static VkResult qvkAllocateMemory(int dev, const VkMemoryAllocateInfo *info, const void *alloc, VkDeviceMemory *out) {
    VkMemoryPropertyFlags flags;
    (void)dev; (void)alloc;
    if (g_forced_alloc_error != VK_SUCCESS) {
        return g_forced_alloc_error;
    }
    assert(info->memoryTypeIndex < g_mem_props.memoryTypeCount);
    flags = g_mem_props.memoryTypes[info->memoryTypeIndex].propertyFlags;
    if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        if (info->allocationSize > g_max_host_alloc) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    } else if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
        if (info->allocationSize > g_max_device_alloc) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    } else {
        if (info->allocationSize > g_max_fallback_alloc) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    if (info->pNext != NULL) {
        const VkMemoryDedicatedAllocateInfoKHR *ded = (const VkMemoryDedicatedAllocateInfoKHR *)info->pNext;
        if (ded->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR) {
            g_dedicated_alloc_count++;
            g_last_dedicated_image = ded->image;
        }
    }
    g_live_memories++;
    *out = ++g_next_handle;
    g_mem_size_by_handle[*out & 511] = info->allocationSize;
    g_mem_type_by_handle[*out & 511] = info->memoryTypeIndex;
    return VK_SUCCESS;
}
static void qvkFreeMemory(int dev, VkDeviceMemory mem, const void *alloc) {
    (void)dev; (void)alloc;
    if (mem != VK_NULL_HANDLE) {
        g_live_memories--;
        assert(g_live_memories >= 0);
    }
}
static VkResult qvkBindBufferMemory(int dev, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off) {
    (void)dev; (void)buf; (void)mem; (void)off;
    return VK_SUCCESS;
}
static VkResult qvkMapMemory(int dev, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize sz, VkFlags flags, void **data) {
    VkDeviceSize allocSize = g_mem_size_by_handle[mem & 511];
    (void)dev; (void)off; (void)sz; (void)flags;
    if (allocSize > g_max_host_map) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    g_live_maps++;
    *data = g_dynamic_staging_backing ? g_dynamic_staging_backing : g_mem_backing[mem & 63];
    return VK_SUCCESS;
}
static void qvkUnmapMemory(int dev, VkDeviceMemory mem) {
    (void)dev; (void)mem;
    g_live_maps--;
    assert(g_live_maps >= 0);
}
static VkResult qvkBindImageMemory(int dev, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    (void)dev; (void)img; (void)mem; (void)off;
    return VK_SUCCESS;
}
static VkResult qvkCreateImageView(int dev, const VkImageViewCreateInfo *info, const void *alloc, VkImageView *out) {
    (void)dev; (void)info; (void)alloc;
    *out = ++g_next_handle;
    return VK_SUCCESS;
}
static VkMemoryRequirements g_next_image_req;
static void qvkGetImageMemoryRequirements(int dev, VkImage img, VkMemoryRequirements *req) {
    (void)dev; (void)img;
    *req = g_next_image_req;
}
static void vk_reset_transient_stats(void) {}
"""


class VulkanMemoryFallbackTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.vk_c = normalized_text("code/renderervk/vk.c")
        cls.vk_h = normalized_text("code/renderervk/vk.h")
        cls.vk_vbo_c = normalized_text("code/renderervk/vk_vbo.c")
        cls.common_c = normalized_text("code/qcommon/common.c")

    def _extract_allocator_core(self) -> str:
        sigs = (
            "static uint32_t find_memory_type(",
            "static uint32_t find_memory_type2(",
            "static VkMemoryPropertyFlags vk_memory_type_properties(",
            "static void vk_track_memory_allocate(",
            "static void vk_track_memory_free(",
            "static qboolean vk_is_oom_result(",
            "static VkResult vk_try_allocate_memory(",
            "static qboolean vk_try_allocate_memory_with_properties(",
            "static void vk_allocate_memory(",
            "static void vk_free_memory_allocation(",
        )
        return "\n\n".join(function_text(self.vk_c, s) for s in sigs)

    def test_staging_buffer_steps_down_under_32bit_va_pressure_without_leaking(self) -> None:
        code = (
            COMMON_HARNESS
            + self._extract_allocator_core()
            + "\n\n"
            + function_text(self.vk_c, "static void vk_clean_staging_buffer( void )")
            + "\n\n"
            + function_text(self.vk_c, "static VkDeviceSize vk_align_staging_size( VkDeviceSize size )")
            + "\n\n"
            + function_text(self.vk_c, "static qboolean vk_try_alloc_staging_buffer(")
            + r"""
int main(void) {
    VkResult res = VK_SUCCESS;
    init_rtx4060_memory_props();

    /* Case 1: simulate NVIDIA 32-bit driver rejecting >= 20 MiB HOST_VISIBLE with VK_ERROR_OUT_OF_DEVICE_MEMORY */
    g_max_host_alloc = 16ULL * 1024 * 1024;
    g_max_host_map = VK_WHOLE_SIZE;
    assert(vk_try_alloc_staging_buffer(24ULL * 1024 * 1024, STAGING_BUFFER_MIN_SIZE, &res) == qtrue);
    assert(res == VK_SUCCESS);
    assert(vk.staging_buffer.size == 12ULL * 1024 * 1024);
    assert(vk.staging_buffer.soft_cap == 12ULL * 1024 * 1024);
    assert(g_live_buffers == 1 && g_live_memories == 1 && g_live_maps == 1);

    /* Case 2: simulate map failure above 2 MiB (tight 32-bit VA space) */
    g_max_host_alloc = 8ULL * 1024 * 1024;
    g_max_host_map = 2ULL * 1024 * 1024;
    assert(vk_try_alloc_staging_buffer(8ULL * 1024 * 1024, STAGING_BUFFER_MIN_SIZE, &res) == qtrue);
    assert(res == VK_SUCCESS);
    assert(vk.staging_buffer.size == 2ULL * 1024 * 1024);
    assert(vk.staging_buffer.soft_cap == 2ULL * 1024 * 1024);
    assert(g_live_buffers == 1 && g_live_memories == 1 && g_live_maps == 1);

    /* Case 3: extreme VA pressure still succeeds at STAGING_BUFFER_MIN_SIZE (256 KiB) */
    g_max_host_alloc = 256ULL * 1024;
    g_max_host_map = 256ULL * 1024;
    assert(vk_try_alloc_staging_buffer(8ULL * 1024 * 1024, STAGING_BUFFER_MIN_SIZE, &res) == qtrue);
    assert(vk.staging_buffer.size == STAGING_BUFFER_MIN_SIZE);
    assert(g_live_buffers == 1 && g_live_memories == 1 && g_live_maps == 1);

    /* Case 4: non-OOM error returns cleanly with zero leaked handles */
    g_forced_alloc_error = VK_ERROR_DEVICE_LOST;
    assert(vk_try_alloc_staging_buffer(8ULL * 1024 * 1024, STAGING_BUFFER_MIN_SIZE, &res) == qfalse);
    assert(res == VK_ERROR_DEVICE_LOST);
    assert(g_live_buffers == 0 && g_live_memories == 0 && g_live_maps == 0);
    return 0;
}
"""
        )
        compile_and_run_c(code, self)

    def test_geometry_buffers_split_and_step_down_on_oom(self) -> None:
        code = (
            COMMON_HARNESS
            + self._extract_allocator_core()
            + "\n\n"
            + function_text(self.vk_c, "static void vk_release_geometry_buffers( void )")
            + "\n\n"
            + function_text(self.vk_c, "static qboolean vk_try_create_geometry_buffers(")
            + "\n\n"
            + function_text(self.vk_c, "static void vk_create_geometry_buffers( VkDeviceSize size )")
            + r"""
int main(void) {
    init_rtx4060_memory_props();

    /* Combined 16 MiB fails with OOM, but individual 8 MiB allocations succeed */
    g_max_host_alloc = 8ULL * 1024 * 1024;
    vk_create_geometry_buffers(VERTEX_BUFFER_SIZE_HI);
    assert(vk.geometry_buffer_size == VERTEX_BUFFER_SIZE_HI);
    assert(vk.geometry_buffer_allocation.memory == VK_NULL_HANDLE);
    assert(vk.tess[0].vertex_buffer_allocation.memory != VK_NULL_HANDLE);
    assert(vk.tess[1].vertex_buffer_allocation.memory != VK_NULL_HANDLE);
    assert(g_live_buffers == 2 && g_live_memories == 2 && g_live_maps == 2);
    vk_release_geometry_buffers();
    assert(g_live_buffers == 0 && g_live_memories == 0 && g_live_maps == 0);

    /* Even individual 8 MiB fails: step down to 4 MiB per buffer */
    g_max_host_alloc = 4ULL * 1024 * 1024;
    vk_create_geometry_buffers(VERTEX_BUFFER_SIZE_HI);
    assert(vk.geometry_buffer_size == 4ULL * 1024 * 1024);
    assert(g_live_buffers == 2 && g_live_memories == 2 && g_live_maps == 2);
    vk_release_geometry_buffers();
    assert(g_live_buffers == 0 && g_live_memories == 0 && g_live_maps == 0);
    return 0;
}
"""
        )
        compile_and_run_c(code, self)

    def test_attachment_batch_splits_respects_dedicated_and_falls_back(self) -> None:
        attach_struct = self.vk_c[
            self.vk_c.index("typedef struct vk_attach_desc_s") : self.vk_c.index("static void vk_clear_attachment_pool")
        ]
        code = (
            COMMON_HARNESS
            + self._extract_allocator_core()
            + "\n\n"
            + attach_struct
            + "\n\n"
            + "\n\n".join(
                function_text(self.vk_c, s)
                for s in (
                    "static void vk_clear_attachment_pool( void )",
                    "static qboolean vk_attachment_is_transient(",
                    "static qboolean vk_attachment_supports_memory(",
                    "static qboolean vk_attachment_matches_pass(",
                    "static void vk_alloc_attachment_batch( int pass )",
                    "static void vk_add_attachment_desc(",
                )
            )
            + r"""
static void run_all_passes(void) {
    int pass;
    for (pass = 0; pass < 3; pass++) {
        qboolean keep;
        do {
            uint32_t oldCount = vk.image_memory_count;
            vk_alloc_attachment_batch(pass);
            keep = (oldCount != vk.image_memory_count) ? qtrue : qfalse;
        } while (keep);
    }
}

int main(void) {
    VkImageView views[8];
    VkMemoryRequirements req;
    uint32_t i;

    init_rtx4060_memory_props();
    vk.dedicatedAllocation = qtrue;

    /* 1) Batch of 6 x 16 MiB (96 MiB total) where VRAM only accepts chunks <= 40 MiB -> must split */
    vk_clear_attachment_pool();
    vk.image_memory_count = 0;
    g_max_device_alloc = 40ULL * 1024 * 1024;
    req.size = 16ULL * 1024 * 1024;
    req.alignment = 65536;
    req.memoryTypeBits = (1u << 0) | (1u << 1);
    for (i = 0; i < 6; i++) {
        views[i] = 0;
        vk_add_attachment_desc(100 + (int)i, &views[i], 0, &req, qfalse, 0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    run_all_passes();
    for (i = 0; i < 6; i++) {
        assert(attachments[i].allocated == qtrue);
        assert(views[i] != 0);
    }
    assert(vk.image_memory_count >= 3);
    for (i = 0; i < vk.image_memory_count; i++) {
        assert(vk.image_memory[i].size <= 40ULL * 1024 * 1024);
        assert((vk.image_memory[i].properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0);
        vk_free_memory_allocation(&vk.image_memory[i]);
    }

    /* 2) requiresDedicated attachment is isolated into its own batch with VkMemoryDedicatedAllocateInfoKHR */
    vk_clear_attachment_pool();
    vk.image_memory_count = 0;
    g_max_device_alloc = 256ULL * 1024 * 1024;
    g_dedicated_alloc_count = 0;
    g_last_dedicated_image = 0;
    vk_add_attachment_desc(201, &views[0], 0, &req, qfalse, 0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vk_add_attachment_desc(202, &views[1], 0, &req, qtrue,  0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vk_add_attachment_desc(203, &views[2], 0, &req, qfalse, 0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    run_all_passes();
    assert(vk.image_memory_count == 2);
    assert(g_dedicated_alloc_count == 1);
    assert(g_last_dedicated_image == 202);
    for (i = 0; i < vk.image_memory_count; i++) {
        vk_free_memory_allocation(&vk.image_memory[i]);
    }

    /* 3) Total DEVICE_LOCAL exhaustion falls back to compatible non-device-local memory (memType 0) */
    vk_clear_attachment_pool();
    vk.image_memory_count = 0;
    g_max_device_alloc = 0;
    g_max_fallback_alloc = 64ULL * 1024 * 1024;
    vk_add_attachment_desc(301, &views[0], 0, &req, qfalse, 0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    run_all_passes();
    assert(attachments[0].allocated == qtrue);
    assert(vk.image_memory_count == 1);
    assert(vk.image_memory[0].memory_type_index == 0);
    vk_free_memory_allocation(&vk.image_memory[0]);
    assert(g_live_memories == 0);
    return 0;
}
"""
        )
        compile_and_run_c(code, self)

    def test_world_image_chunk_steps_down_and_falls_back(self) -> None:
        code = (
            COMMON_HARNESS
            + self._extract_allocator_core()
            + "\n\n"
            + function_text(self.vk_c, "static VkDeviceSize vk_target_image_chunk_size( int existingChunks )")
            + "\n\n"
            + function_text(self.vk_c, "static void allocate_and_bind_image_memory(VkImage image)")
            + r"""
int main(void) {
    int i;
    init_rtx4060_memory_props();
    vk.image_chunk_size = IMAGE_CHUNK_SIZE;
    vk.dedicated_memory_size = 8ULL * 1024 * 1024 * 1024;
    vk_world.num_image_chunks = 0;
    vk_world.image_chunks_capacity = 0;
    vk_world.image_chunks = NULL;

    /* Step down 32 MiB chunk to 8 MiB under VRAM fragmentation */
    g_max_device_alloc = 8ULL * 1024 * 1024;
    g_next_image_req.size = 2ULL * 1024 * 1024;
    g_next_image_req.alignment = 4096;
    g_next_image_req.memoryTypeBits = (1u << 0) | (1u << 1);
    allocate_and_bind_image_memory(401);
    assert(vk_world.num_image_chunks == 1);
    assert(vk_world.image_chunks_capacity == 64);
    assert(vk_world.image_chunks[0].allocation.size == 8ULL * 1024 * 1024);
    assert(vk_world.image_chunks[0].allocation.memory_type_index == 1);

    /* Total DEVICE_LOCAL exhaustion falls back to non-device-local memory */
    g_max_device_alloc = 0;
    g_max_fallback_alloc = 16ULL * 1024 * 1024;
    g_next_image_req.size = 10ULL * 1024 * 1024;
    allocate_and_bind_image_memory(402);
    assert(vk_world.num_image_chunks == 2);
    assert(vk_world.image_chunks[1].allocation.memory_type_index == 0);
    assert(vk_world.image_chunks[1].allocation.size == 16ULL * 1024 * 1024);

    /* Chunk size ramps 32 -> 64 -> 128 MiB on >=4 GiB VRAM GPUs and grows beyond 64 chunks */
    g_max_device_alloc = 256ULL * 1024 * 1024;
    g_next_image_req.size = 64ULL * 1024 * 1024;
    allocate_and_bind_image_memory(403);
    assert(vk_world.num_image_chunks == 3);
    assert(vk_world.image_chunks[2].allocation.size == 64ULL * 1024 * 1024);

    allocate_and_bind_image_memory(404);
    assert(vk_world.num_image_chunks == 4);
    assert(vk_world.image_chunks[3].allocation.size == 64ULL * 1024 * 1024);

    g_next_image_req.size = 128ULL * 1024 * 1024;
    for (i = 0; i < 66; i++) {
        allocate_and_bind_image_memory((VkImage)(500 + i));
    }
    assert(vk_world.num_image_chunks == 70);
    assert(vk_world.image_chunks_capacity == 128);
    assert(vk_world.image_chunks[4].allocation.size == 128ULL * 1024 * 1024);
    assert(vk_world.image_chunks[69].allocation.size == 128ULL * 1024 * 1024);

    free(vk_world.image_chunks);
    return 0;
}
"""
        )
        compile_and_run_c(code, self)

    def test_chunked_texture_upload_copies_every_mip_and_strip_byte_for_byte(self) -> None:
        code = (
            COMMON_HARNESS
            + r"""
static byte g_dst_mips[8][64 * 64 * 4];
static int g_dst_bpp = 4;
static int g_dst_w[8];
static int g_transitions_to_dst = 0;
static int g_transitions_to_read = 0;
static int g_submits = 0;
static int g_copy_regions_total = 0;
static VkDeviceSize g_expected_align = 4;

static VkCommandBuffer begin_command_buffer(void) { return 1; }
static void end_command_buffer(VkCommandBuffer cb, const char *loc) { (void)cb; (void)loc; g_submits++; }
static void record_image_layout_transition(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp,
    VkImageLayout oldL, VkImageLayout newL, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
    (void)cb; (void)img; (void)asp; (void)oldL; (void)srcS; (void)dstS;
    if (newL == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) g_transitions_to_dst++;
    if (newL == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) g_transitions_to_read++;
}
static void qvkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer buf, VkImage img, VkImageLayout layout,
    uint32_t count, const VkBufferImageCopy *regions) {
    uint32_t i;
    (void)cb; (void)buf; (void)img;
    assert(layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    assert(count > 0);
    for (i = 0; i < count; i++) {
        uint32_t m = regions[i].imageSubresource.mipLevel;
        VkDeviceSize rowBytes = (VkDeviceSize)regions[i].imageExtent.width * (VkDeviceSize)g_dst_bpp;
        uint32_t r;
        assert(m < 8);
        assert((regions[i].bufferOffset % g_expected_align) == 0);
        assert(regions[i].bufferOffset + rowBytes * regions[i].imageExtent.height <= vk.staging_buffer.size);
        for (r = 0; r < regions[i].imageExtent.height; r++) {
            int dy = regions[i].imageOffset.y + (int)r;
            int dx = regions[i].imageOffset.x;
            memcpy(
                g_dst_mips[m] + ((size_t)dy * (size_t)g_dst_w[m] + (size_t)dx) * (size_t)g_dst_bpp,
                vk.staging_buffer.ptr + regions[i].bufferOffset + (size_t)r * (size_t)rowBytes,
                (size_t)rowBytes);
        }
        g_copy_regions_total++;
    }
}
"""
            + "\n\n"
            + function_text(self.vk_c, "static void vk_upload_image_data_chunked(")
            + r"""
static void run_case(int bpp, int baseW, int baseH, int offX, int offY, VkDeviceSize stagingBytes, qboolean update) {
    byte staging[4096];
    byte src[64 * 64 * 4 * 2];
    VkBufferImageCopy regions[8];
    image_t img = { 77, 0 };
    int w = baseW, h = baseH, m = 0, total = 0, i;

    assert(stagingBytes <= sizeof(staging));
    memset(g_dst_mips, 0, sizeof(g_dst_mips));
    g_dst_bpp = bpp;
    g_expected_align = (bpp == 3) ? 3 : 4;
    g_transitions_to_dst = 0;
    g_transitions_to_read = 0;
    g_submits = 0;
    g_copy_regions_total = 0;

    while (1) {
        memset(&regions[m], 0, sizeof(regions[m]));
        regions[m].bufferOffset = (VkDeviceSize)total;
        regions[m].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        regions[m].imageSubresource.mipLevel = (uint32_t)m;
        regions[m].imageSubresource.layerCount = 1;
        regions[m].imageOffset.x = offX >> m;
        regions[m].imageOffset.y = offY >> m;
        regions[m].imageExtent.width = (uint32_t)w;
        regions[m].imageExtent.height = (uint32_t)h;
        regions[m].imageExtent.depth = 1;
        g_dst_w[m] = w + (offX >> m);
        total += w * h * bpp;
        m++;
        if (w == 1 && h == 1) break;
        w = MAX(1, w >> 1);
        h = MAX(1, h >> 1);
    }

    for (i = 0; i < total; i++) {
        src[i] = (byte)((i * 37 + bpp * 13 + 7) & 0xff);
    }

    vk.staging_buffer.handle = 55;
    vk.staging_buffer.ptr = staging;
    vk.staging_buffer.size = stagingBytes;

    vk_upload_image_data_chunked(&img, regions, m, src, bpp, update);

    assert(g_transitions_to_dst == 1);
    assert(g_transitions_to_read == 1);
    assert(g_submits >= 2);
    for (i = 0; i < m; i++) {
        uint32_t row;
        size_t rowBytes = (size_t)regions[i].imageExtent.width * (size_t)bpp;
        for (row = 0; row < regions[i].imageExtent.height; row++) {
            int dy = regions[i].imageOffset.y + (int)row;
            int dx = regions[i].imageOffset.x;
            const byte *expected = src + regions[i].bufferOffset + (size_t)row * rowBytes;
            const byte *actual = g_dst_mips[i] + ((size_t)dy * (size_t)g_dst_w[i] + (size_t)dx) * (size_t)bpp;
            assert(memcmp(expected, actual, rowBytes) == 0);
        }
    }
}

int main(void) {
    /* 4-bpp 64x64 mip chain (21844 bytes) through a tiny 1024-byte staging buffer */
    run_case(4, 64, 64, 0, 0, 1024, qfalse);
    /* 3-bpp 48x32 mip chain through a 512-byte staging buffer */
    run_case(3, 48, 32, 0, 0, 512, qfalse);
    /* 2-bpp 32x32 sub-rectangle update through a 256-byte staging buffer */
    run_case(2, 32, 32, 8, 4, 256, qtrue);
    return 0;
}
"""
        )
        compile_and_run_c(code, self)

    def test_source_contracts_cover_32bit_staging_cap_vbo_cubemap_and_hunk_warning(self) -> None:
        self.assertIn("#define STAGING_BUFFER_SIZE_32BIT (8 * 1024 * 1024)", self.vk_h)
        self.assertIn("#define STAGING_BUFFER_MIN_SIZE   (256 * 1024)", self.vk_h)
        self.assertIn("vk_memory_allocation_t vertex_buffer_allocation;", self.vk_h)
        self.assertIn("VkDeviceSize soft_cap;", self.vk_h)

        init_body = function_text(self.vk_c, "void vk_initialize( void )")
        self.assertIn("vk.defaults.staging_size = STAGING_BUFFER_SIZE_32BIT;", init_body)
        self.assertIn("vk_try_alloc_staging_buffer( vk.defaults.staging_size, STAGING_BUFFER_MIN_SIZE", init_body)

        resize_body = function_text(self.vk_c, "static void vk_resize_geometry_buffer( void )")
        self.assertIn("vk_try_create_geometry_buffers( requestedSize, &res )", resize_body)
        self.assertIn("vk_create_geometry_buffers( oldSize );", resize_body)

        vbo_body = function_text(self.vk_c, "qboolean vk_begin_vbo( int vbo_size )")
        self.assertIn("vk_try_allocate_memory_with_properties( &vk.vbo.allocation", vbo_body)
        self.assertIn("vk_try_alloc_staging_buffer(", vbo_body)
        self.assertIn("if ( !vk_begin_vbo( vbo_size ) )", self.vk_vbo_c)
        self.assertIn("if ( vbo->ibo_buffer && index_run < MIN_IBO_RUN )", self.vk_vbo_c)
        self.assertNotIn("vbo->vbo_buffer", self.vk_vbo_c)
        self.assertIn("ImageChunk *image_chunks;", self.vk_h)
        self.assertIn("#define MAX_IMAGE_CHUNKS 1024", self.vk_h)

        cube_body = function_text(self.vk_c, "static qboolean vk_create_cubemap_capture( uint32_t faceSize )")
        self.assertIn("vk_try_allocate_memory( &vk.cubemap_capture.readback_allocation", cube_body)
        self.assertIn("vk_try_allocate_memory_with_properties( &vk.cubemap_capture.image_allocation", cube_body)

        hunk_body = function_text(self.common_c, "static void Com_InitHunkMemory( void )")
        self.assertIn("32-bit virtual address space", hunk_body)


if __name__ == "__main__":
    unittest.main()
