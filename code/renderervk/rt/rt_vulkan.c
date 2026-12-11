/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.

Vulkan ray-tracing transport layer: device capability gating, RT buffers,
acceleration-structure wrappers, CPU geometry extraction, and frame hooks.
Included by code/renderervk/vk.c under #ifdef USE_VULKAN_RT.
===========================================================================
*/

#include "../renderercommon/tr_q3_ihv_model_surface.h"
#include "../renderercommon/tr_mesh_material.h"
#include "../renderercommon/tr_spot_cone.h"
#include "../tr_mdr_ray_geometry.h"
#include "rt_gpu.h"
#include "rt_stage_source.h"
#include "rt_frame_stats.h"

// Path tracer implementation (rt/rt_backend.c, included at the end of vk.c)
static qboolean RT_TraceFrame( void );
static void RT_InvalidateScene( void );
static void RT_InvalidateShader( const shader_t *shader );
static void RT_MarkDeviceError( void );
static void RT_FrameDiscarded( void );
static qboolean RT_TraceUnavailable( void );
static qboolean RT_EnsurePipelines( void );
static void RT_Shutdown( void );

static VkSampler vk_find_sampler( const Vk_Sampler_Def *def );
static void vk_acquire_frame_image( void );

static uint32_t s_vkImageViewChanges;
static uint32_t s_vkColorAttachmentChanges;
static int s_vkRtTextureBudgetFrame = -1;
static VkDeviceSize s_vkRtTextureBudgetUsed = 0;

typedef struct {
	float xyz[4];
	float normal[4];
	float texCoord[2];
	uint32_t color;
	uint32_t materialIndex;
	// world: BSP lightmap st, unused, 1 where the map's lights pass through
	// (extraction only); dynamic: shaderTexCoord st, shaderTime, 1 for a
	// brush model (rt/rt_backend.c)
	float lightmapData[4];
} vkRtPackedVertex_t;

typedef char vkRtPackedVertexSizeCheck[( sizeof( vkRtPackedVertex_t ) == 64 ) ? 1 : -1];
typedef char vkRtLightmapOffsetCheck[( offsetof( vkRtPackedVertex_t, lightmapData ) == 48 ) ? 1 : -1];

typedef enum {
	VK_RT_MATFLAG_NONE = 0,
	VK_RT_MATFLAG_MASKED = 1u << 0,
	VK_RT_MATFLAG_CULL_FRONT = 1u << 9,
	VK_RT_MATFLAG_CULL_BACK = 1u << 10,
	VK_RT_MATFLAG_RASTER_OVERLAY = 1u << 11
} vkRtMaterialFlags_t;

/* A geometry's material slot names its shader (materialShaders) and keeps
 * extraction flags; the path tracer maps the shader to its shared material
 * table (rt/rt_material.c). */
typedef struct {
	uint32_t flags;
} vkRtMaterial_t;

typedef struct {
	vkRtPackedVertex_t *vertices;
	uint32_t *indices;
	vkRtMaterial_t *materials;
	const shader_t **materialShaders;
	uint32_t numVertices;
	uint32_t numIndices;
	uint32_t numMaterials;
	uint32_t vertexCapacity;
	uint32_t indexCapacity;
	uint32_t materialCapacity;
	uint32_t sourceTriangleCount;
	uint32_t degenerateTriangleCount;
	uint32_t maskedTriangleCount;
	uint32_t anyHitTriangleCount;
	uint32_t sourceEntityCount;
	uint32_t sourceEffectCount;
} vkRtCpuGeometry_t;

/* Descriptor counts for the path tracer's ray-tracing and compute layouts
 * (rt/rt_backend.c). */
#define VK_RT_STORAGE_BUFFER_COUNT ( RT_BINDING_LIGHT_INDICES - RT_BINDING_WORLD_VERTICES + 3u )
#define VK_RT_UNIFORM_BUFFER_COUNT 1u
#define VK_RT_TRACE_STORAGE_IMAGE_COUNT ( RT_BINDING_OUT_INDIRECT - RT_BINDING_OUT_COLOR + 1u )
#define VK_RT_DENOISE_STORAGE_IMAGE_COUNT 25u
#define VK_RT_STORAGE_IMAGE_COUNT VK_RT_DENOISE_STORAGE_IMAGE_COUNT
#define VK_RT_ACCELERATION_STRUCTURE_COUNT 1u
#define VK_RT_SAMPLED_IMAGE_COUNT RT_MAX_TEXTURES
#define VK_RT_PER_STAGE_RESOURCE_COUNT \
	( VK_RT_SAMPLED_IMAGE_COUNT + VK_RT_STORAGE_BUFFER_COUNT + VK_RT_UNIFORM_BUFFER_COUNT + \
	  VK_RT_TRACE_STORAGE_IMAGE_COUNT + VK_RT_ACCELERATION_STRUCTURE_COUNT )
#define VK_RT_COMPUTE_STORAGE_BUFFER_COUNT \
	( VK_RT_STORAGE_BUFFER_COUNT + 1u + ( RT_BINDING_SW_COUNT - RT_BINDING_COUNT ) )
#define VK_RT_COMPUTE_PER_STAGE_RESOURCE_COUNT \
	( VK_RT_SAMPLED_IMAGE_COUNT + VK_RT_COMPUTE_STORAGE_BUFFER_COUNT + VK_RT_UNIFORM_BUFFER_COUNT + \
	  VK_RT_TRACE_STORAGE_IMAGE_COUNT )

/* Descriptor updates run on the renderer thread. Keep the full fixed shader
 * table out of the call stack without paying a per-frame heap allocation. */
static VkDescriptorImageInfo s_vkRtDescriptorImageInfos[RT_MAX_TEXTURES];

typedef enum {
	VK_RT_MODE_DISABLED = 0,
	VK_RT_MODE_PATH_TRACING = 1
} vkRtMode_t;

/* How the path tracer traces: r_rt_backend 0 picks the first available,
 * 1 requests hardware acceleration structures, 2 requests compute BVH. */
typedef enum {
	VK_RT_BACKEND_NONE = 0,
	VK_RT_BACKEND_HARDWARE = 1,	// VK_KHR_ray_tracing_pipeline (+ optional inline ray_query)
	VK_RT_BACKEND_COMPUTE = 2	// compute shaders over the renderer's own BVHs (rt/rt_bvh.c)
} vkRtBackend_t;

static int vk_caps_report_level( void )
{
	if ( !r_rt_caps_report ) {
		return 0;
	}
	return r_rt_caps_report->integer;
}

static int vk_requested_rt_mode( void )
{
	if ( !r_rt_mode || r_rt_mode->integer <= 0 ) {
		return VK_RT_MODE_DISABLED;
	}
	return VK_RT_MODE_PATH_TRACING;
}

static int vk_requested_rt_backend( void )
{
	if ( !r_rt_backend ) {
		return VK_RT_BACKEND_NONE;
	}
	return (int)Com_Clamp( VK_RT_BACKEND_NONE, VK_RT_BACKEND_COMPUTE, r_rt_backend->integer );
}

static const char *vk_rt_backend_name( int backend )
{
	switch ( backend ) {
	case VK_RT_BACKEND_HARDWARE: return "hardware";
	case VK_RT_BACKEND_COMPUTE: return "compute";
	default: return "none";
	}
}

static const char *vk_rt_mode_name( int mode )
{
	switch ( mode ) {
	case VK_RT_MODE_DISABLED: return "disabled";
	case VK_RT_MODE_PATH_TRACING: return "path_tracing";
	default: return "unknown";
	}
}

static qboolean vk_rt_mode_required( void )
{
	if ( !r_rt_require ) {
		return qfalse;
	}
	return r_rt_require->integer ? qtrue : qfalse;
}

static qboolean vk_rt_async_overlap_enabled( void )
{
	if ( !r_rt_async_overlap ) {
		return qfalse;
	}
	return r_rt_async_overlap->integer ? qtrue : qfalse;
}

static int vk_rt_texture_stream_budget_mb( void )
{
	if ( !r_rt_texture_stream_budget_mb ) {
		return 96;
	}
	return Com_Clamp( 0, 2048, r_rt_texture_stream_budget_mb->integer );
}

static int64_t vk_rt_now_microseconds( void )
{
	if ( ri.Microseconds ) {
		return ri.Microseconds();
	}
	return (int64_t)ri.Milliseconds() * 1000;
}

static float vk_rt_elapsed_ms( int64_t startUs, int64_t endUs )
{
	if ( endUs <= startUs ) {
		return 0.0f;
	}
	return (float)( (double)( endUs - startUs ) * ( 1.0 / 1000.0 ) );
}

static struct {
	int64_t events[REF_FRAME_EVENT_COUNT];
	int64_t submit, present, previousPresent;
	float earlyFence, lateFence, earlyAcquire, lateAcquire, submitMs, presentMs;
	qboolean preparingInput;
	int lastSubmittedSlot;
	unsigned reports;
	rtFrameStats_t frames;
} s_vkRtLatency;

// The path tracer traces through VK_KHR_ray_tracing_pipeline
static qboolean vk_rt_pipeline_enabled( void )
{
	return ( vk.caps.activeRtMode == VK_RT_MODE_PATH_TRACING &&
		vk.caps.rtBackend == VK_RT_BACKEND_HARDWARE ) ? qtrue : qfalse;
}

// The path tracer runs, with either backend
static qboolean vk_rt_trace_available( void )
{
	return ( vk.caps.activeRtMode == VK_RT_MODE_PATH_TRACING &&
		vk.caps.rtBackend != VK_RT_BACKEND_NONE ) ? qtrue : qfalse;
}

// Whether this renderer instance traces: the shader parser looks for the
// path tracer's material maps only then.
qboolean vk_rt_tracing( void )
{
	return vk_rt_trace_available();
}

static qboolean vk_rt_latency_timing( void )
{
	return ( r_rt_perf_timing && r_rt_perf_timing->integer && vk_rt_trace_available() ) ? qtrue : qfalse;
}

static void vk_rt_latency_wait( int64_t start, qboolean acquire )
{
	float ms;
	if ( !vk_rt_latency_timing() ) return;
	ms = vk_rt_elapsed_ms( start, vk_rt_now_microseconds() );
	if ( acquire ) {
		if ( s_vkRtLatency.preparingInput ) s_vkRtLatency.earlyAcquire += ms;
		else s_vkRtLatency.lateAcquire += ms;
	} else {
		if ( s_vkRtLatency.preparingInput ) s_vkRtLatency.earlyFence += ms;
		else s_vkRtLatency.lateFence += ms;
	}
}

static void vk_rt_latency_report( int64_t presented )
{
	float p50, p95, p99;
	int interval;
	if ( !vk_rt_latency_timing() ) return;
	if ( s_vkRtLatency.previousPresent ) {
		RT_FrameStatsAdd( &s_vkRtLatency.frames, vk_rt_elapsed_ms( s_vkRtLatency.previousPresent, presented ) );
	}
	s_vkRtLatency.previousPresent = presented;
	interval = r_rt_perf_timing->integer == 2 ? 1 : MAX( 1, r_rt_perf_interval->integer );
	if ( ++s_vkRtLatency.reports % interval ) return;
	RT_FrameStatsPercentiles( &s_vkRtLatency.frames, &p50, &p95, &p99 );
	ri.Printf( PRINT_ALL, "Vulkan RT latency: CPU frame p50/p95/p99 %.2f/%.2f/%.2f ms (%u), input-to-submit %.2f ms, "
		"simulation %.2f, fence before/after input %.2f/%.2f, acquire %.2f/%.2f, submit/present API %.2f/%.2f ms, policy %d\n",
		p50, p95, p99, s_vkRtLatency.frames.count,
		s_vkRtLatency.events[REF_FRAME_INPUT_SAMPLE] ? vk_rt_elapsed_ms( s_vkRtLatency.events[REF_FRAME_INPUT_SAMPLE], s_vkRtLatency.submit ) : 0.0f,
		s_vkRtLatency.events[REF_FRAME_SIMULATION_BEGIN] ? vk_rt_elapsed_ms( s_vkRtLatency.events[REF_FRAME_SIMULATION_BEGIN],
			s_vkRtLatency.events[REF_FRAME_SIMULATION_END] ) : 0.0f,
		s_vkRtLatency.earlyFence, s_vkRtLatency.lateFence, s_vkRtLatency.earlyAcquire, s_vkRtLatency.lateAcquire,
		s_vkRtLatency.submitMs, s_vkRtLatency.presentMs, r_rt_low_latency ? r_rt_low_latency->integer : 0 );
	if ( r_rt_perf_timing->integer == 2 ) {
		ri.Printf( PRINT_ALL, "Vulkan RT CPU stamps us: prepare %lld poll %lld input %lld sim %lld..%lld submit %lld present %lld..%lld\n",
			(long long)s_vkRtLatency.events[REF_FRAME_PREPARE_INPUT], (long long)s_vkRtLatency.events[REF_FRAME_INPUT_POLLED],
			(long long)s_vkRtLatency.events[REF_FRAME_INPUT_SAMPLE], (long long)s_vkRtLatency.events[REF_FRAME_SIMULATION_BEGIN],
			(long long)s_vkRtLatency.events[REF_FRAME_SIMULATION_END], (long long)s_vkRtLatency.submit,
			(long long)s_vkRtLatency.present, (long long)presented );
	}
}

static int vk_rt_debug_as_stats_level( void )
{
	if ( !r_rt_debug_as_stats ) {
		return 0;
	}
	return r_rt_debug_as_stats->integer;
}

static qboolean vk_rt_debug_should_log_skip( int *lastLoggedFrame )
{
	const int logIntervalFrames = 128;
	const int frame = tr.frameCount;

	if ( vk_rt_debug_as_stats_level() < 2 ) {
		return qfalse;
	}
	if ( *lastLoggedFrame >= 0 &&
		frame >= *lastLoggedFrame &&
		frame - *lastLoggedFrame < logIntervalFrames ) {
		return qfalse;
	}

	*lastLoggedFrame = frame;
	return qtrue;
}

static qboolean vk_rt_ui_passthrough_enabled( void )
{
	if ( !r_rt_ui_passthrough ) {
		return qtrue;
	}
	return r_rt_ui_passthrough->integer ? qtrue : qfalse;
}

static void vk_rt_reset_state( void )
{
	Com_Memset( &vk.rt, 0, sizeof( vk.rt ) );
	vk.rt.gpu_timestamp_period_ns = 1.0f;
	s_vkRtTextureBudgetFrame = -1;
	s_vkRtTextureBudgetUsed = 0;
}

static qboolean vk_rt_align_up_checked( VkDeviceSize value, VkDeviceSize alignment, VkDeviceSize *outValue )
{
	VkDeviceSize remainder;
	VkDeviceSize padding;

	if ( !outValue ) {
		return qfalse;
	}
	if ( alignment == 0 ) {
		*outValue = value;
		return qtrue;
	}

	remainder = value % alignment;
	if ( remainder == 0 ) {
		*outValue = value;
		return qtrue;
	}

	padding = alignment - remainder;
	if ( value > ( (VkDeviceSize)-1 ) - padding ) {
		return qfalse;
	}

	*outValue = value + padding;
	return qtrue;
}

static qboolean vk_rt_is_power_of_two( VkDeviceSize value )
{
	return ( value != 0 && ( value & ( value - 1 ) ) == 0 ) ? qtrue : qfalse;
}

static qboolean vk_rt_wait_for_inflight_frames( const char *reason )
{
	VkFence fences[ NUM_COMMAND_BUFFERS + 1 ];
	uint32_t count = 0;
	uint32_t i;
	VkResult result;

	if ( !vk.active || vk.device == VK_NULL_HANDLE ) {
		return qtrue;
	}

	vk_wait_upload_contexts( reason ? reason : "RT resource rebuild" );

	for ( i = 0; i < NUM_COMMAND_BUFFERS; i++ ) {
		if ( vk.tess[i].waitForFence && vk.tess[i].rendering_finished_fence != VK_NULL_HANDLE ) {
			fences[count++] = vk.tess[i].rendering_finished_fence;
		}
	}
#ifdef USE_UPLOAD_QUEUE
	if ( vk.aux_fence_wait && vk.aux_fence != VK_NULL_HANDLE ) {
		fences[count++] = vk.aux_fence;
	}
#endif

	if ( count == 0 ) {
		return qtrue;
	}

	result = qvkWaitForFences( vk.device, count, fences, VK_TRUE, 10000000000ULL );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: wait-for-fences failed before %s: %s\n",
			reason ? reason : "resource rebuild", vk_result_string( result ) );
		return qfalse;
	}

	return qtrue;
}

static VkDeviceAddress vk_get_buffer_device_address( const VkBufferDeviceAddressInfo *addressInfo )
{
	if ( qvkGetBufferDeviceAddress ) {
		return qvkGetBufferDeviceAddress( vk.device, addressInfo );
	}
	if ( qvkGetBufferDeviceAddressKHR ) {
		return qvkGetBufferDeviceAddressKHR( vk.device, addressInfo );
	}
	return 0;
}

static qboolean vk_rt_create_buffer_ex( VkDeviceSize size, VkBufferUsageFlags usage,
	VkMemoryPropertyFlags memoryProps, VkMemoryPropertyFlags preferredProps,
	qboolean needDeviceAddress, const char *debugName, vkRtBuffer_t *outBuffer )
{
	VkBufferCreateInfo bufferInfo;
	VkMemoryRequirements memoryRequirements;
	VkMemoryAllocateInfo allocInfo;
	VkMemoryAllocateFlagsInfo allocFlagsInfo;
	VkResult result;
	void *mapped = NULL;
	uint32_t memoryType;
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;

	Com_Memset( outBuffer, 0, sizeof( *outBuffer ) );

	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.pNext = NULL;
	bufferInfo.flags = 0;
	bufferInfo.size = size;
	bufferInfo.usage = usage;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	bufferInfo.queueFamilyIndexCount = 0;
	bufferInfo.pQueueFamilyIndices = NULL;

	result = qvkCreateBuffer( vk.device, &bufferInfo, NULL, &buffer );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create buffer '%s': %s\n",
			debugName ? debugName : "unnamed", vk_result_string( result ) );
		return qfalse;
	}

	qvkGetBufferMemoryRequirements( vk.device, buffer, &memoryRequirements );
	memoryType = ~0U;
	if ( preferredProps ) {
		memoryType = find_memory_type2( memoryRequirements.memoryTypeBits, memoryProps | preferredProps, NULL );
	}
	if ( memoryType == ~0U ) {
		memoryType = find_memory_type2( memoryRequirements.memoryTypeBits, memoryProps, NULL );
	}
	if ( memoryType == ~0U ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: no memory type for buffer '%s' (props 0x%x)\n",
			debugName ? debugName : "unnamed", (unsigned)memoryProps );
		qvkDestroyBuffer( vk.device, buffer, NULL );
		return qfalse;
	}

	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.pNext = NULL;
	allocInfo.allocationSize = memoryRequirements.size;
	allocInfo.memoryTypeIndex = memoryType;

	if ( needDeviceAddress ) {
		Com_Memset( &allocFlagsInfo, 0, sizeof( allocFlagsInfo ) );
		allocFlagsInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
		allocFlagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
		allocInfo.pNext = &allocFlagsInfo;
	}

	result = qvkAllocateMemory( vk.device, &allocInfo, NULL, &memory );
	if ( result != VK_SUCCESS && preferredProps ) {
		// the preferred heap is full (a small BAR window): take the required type
		const uint32_t requiredType = find_memory_type2( memoryRequirements.memoryTypeBits, memoryProps, NULL );
		if ( requiredType != ~0U && requiredType != memoryType ) {
			allocInfo.memoryTypeIndex = requiredType;
			result = qvkAllocateMemory( vk.device, &allocInfo, NULL, &memory );
		}
	}
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to allocate buffer memory '%s': %s\n",
			debugName ? debugName : "unnamed", vk_result_string( result ) );
		qvkDestroyBuffer( vk.device, buffer, NULL );
		return qfalse;
	}

	result = qvkBindBufferMemory( vk.device, buffer, memory, 0 );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to bind buffer memory '%s': %s\n",
			debugName ? debugName : "unnamed", vk_result_string( result ) );
		qvkFreeMemory( vk.device, memory, NULL );
		qvkDestroyBuffer( vk.device, buffer, NULL );
		return qfalse;
	}

	if ( memoryProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ) {
		result = qvkMapMemory( vk.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped );
		if ( result != VK_SUCCESS ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to map buffer '%s': %s\n",
				debugName ? debugName : "unnamed", vk_result_string( result ) );
			qvkFreeMemory( vk.device, memory, NULL );
			qvkDestroyBuffer( vk.device, buffer, NULL );
			return qfalse;
		}
	}

	outBuffer->buffer = buffer;
	outBuffer->memory = memory;
	outBuffer->capacity = size;
	outBuffer->allocationSize = memoryRequirements.size;
	outBuffer->address = 0;

	if ( needDeviceAddress ) {
		VkBufferDeviceAddressInfo addressInfo;
		addressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		addressInfo.pNext = NULL;
		addressInfo.buffer = buffer;
		outBuffer->address = vk_get_buffer_device_address( &addressInfo );
	}

	if ( mapped ) {
		qvkUnmapMemory( vk.device, memory );
	}

	if ( needDeviceAddress && outBuffer->address == 0 ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: buffer '%s' has no device address\n",
			debugName ? debugName : "unnamed" );
		qvkFreeMemory( vk.device, memory, NULL );
		qvkDestroyBuffer( vk.device, buffer, NULL );
		Com_Memset( outBuffer, 0, sizeof( *outBuffer ) );
		return qfalse;
	}
	if ( debugName ) {
		SET_OBJECT_NAME( buffer, debugName, VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT );
	}
	if ( vk_caps_report_level() >= 2 ) {
		VkPhysicalDeviceMemoryProperties props;
		const uint32_t selected = allocInfo.memoryTypeIndex;
		qvkGetPhysicalDeviceMemoryProperties( vk.physical_device, &props );
		ri.Printf( PRINT_ALL, "Vulkan RT memory: %s, %llu bytes, type %u heap %u, flags 0x%x%s\n",
			debugName ? debugName : "unnamed", (unsigned long long)memoryRequirements.size,
			selected, props.memoryTypes[selected].heapIndex, props.memoryTypes[selected].propertyFlags,
			( props.memoryTypes[selected].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) ? " (GPU local)" : " (host)" );
	}

	return qtrue;
}

static qboolean vk_rt_create_buffer( VkDeviceSize size, VkBufferUsageFlags usage,
	VkMemoryPropertyFlags memoryProps, qboolean needDeviceAddress,
	const char *debugName, vkRtBuffer_t *outBuffer )
{
	return vk_rt_create_buffer_ex( size, usage, memoryProps, 0, needDeviceAddress, debugName, outBuffer );
}

static void vk_rt_destroy_buffer( vkRtBuffer_t *buffer )
{
	if ( !buffer ) {
		return;
	}

	if ( buffer->buffer != VK_NULL_HANDLE ) {
		qvkDestroyBuffer( vk.device, buffer->buffer, NULL );
	}
	if ( buffer->memory != VK_NULL_HANDLE ) {
		qvkFreeMemory( vk.device, buffer->memory, NULL );
	}

	Com_Memset( buffer, 0, sizeof( *buffer ) );
}

static qboolean vk_rt_upload_buffer_data( const vkRtBuffer_t *buffer, const void *src, size_t bytes )
{
	void *mapped = NULL;
	VkResult result;
	VkMappedMemoryRange range;
	VkDeviceSize uploadSize;
	VkDeviceSize atomSize = 1;
	VkDeviceSize flushSize;
	VkPhysicalDeviceProperties props;

	if ( !buffer || buffer->memory == VK_NULL_HANDLE || !src || bytes == 0 ) {
		return qfalse;
	}

	uploadSize = (VkDeviceSize)bytes;
	if ( (size_t)uploadSize != bytes ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: upload size is not representable by Vulkan\n" );
		return qfalse;
	}
	if ( uploadSize > buffer->capacity ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: upload size %llu exceeds buffer size %llu\n",
			(unsigned long long)uploadSize, (unsigned long long)buffer->capacity );
		return qfalse;
	}

	if ( qvkGetPhysicalDeviceProperties ) {
		qvkGetPhysicalDeviceProperties( vk.physical_device, &props );
		if ( props.limits.nonCoherentAtomSize > 0 ) {
			atomSize = props.limits.nonCoherentAtomSize;
		}
	}

	if ( !vk_rt_align_up_checked( uploadSize, atomSize, &flushSize ) ||
		flushSize > buffer->allocationSize ) {
		flushSize = buffer->allocationSize;
	}
	if ( flushSize < uploadSize ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: backing allocation is smaller than upload range\n" );
		return qfalse;
	}

	result = qvkMapMemory( vk.device, buffer->memory, 0, flushSize, 0, &mapped );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to map upload buffer: %s\n", vk_result_string( result ) );
		return qfalse;
	}

	Com_Memcpy( mapped, src, bytes );

	range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
	range.pNext = NULL;
	range.memory = buffer->memory;
	range.offset = 0;
	range.size = flushSize;

	result = qvkFlushMappedMemoryRanges( vk.device, 1, &range );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to flush upload buffer: %s\n", vk_result_string( result ) );
		qvkUnmapMemory( vk.device, buffer->memory );
		return qfalse;
	}

	qvkUnmapMemory( vk.device, buffer->memory );
	return qtrue;
}

static void vk_rt_destroy_as( vkRtAccelerationStructure_t *as )
{
	if ( !as ) {
		return;
	}

	if ( as->handle != VK_NULL_HANDLE ) {
		qvkDestroyAccelerationStructureKHR( vk.device, as->handle, NULL );
	}
	vk_rt_destroy_buffer( &as->storage );
	Com_Memset( as, 0, sizeof( *as ) );
}

static qboolean vk_rt_create_as( VkAccelerationStructureTypeKHR type, VkDeviceSize size,
	const char *debugName, vkRtAccelerationStructure_t *outAs )
{
	VkAccelerationStructureCreateInfoKHR createInfo;
	VkResult result;

	Com_Memset( outAs, 0, sizeof( *outAs ) );

	if ( !vk_rt_create_buffer(
		size,
		VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
		qtrue,
		debugName,
		&outAs->storage ) ) {
		return qfalse;
	}

	createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	createInfo.pNext = NULL;
	createInfo.createFlags = 0;
	createInfo.buffer = outAs->storage.buffer;
	createInfo.offset = 0;
	createInfo.size = size;
	createInfo.type = type;
	createInfo.deviceAddress = 0;

	result = qvkCreateAccelerationStructureKHR( vk.device, &createInfo, NULL, &outAs->handle );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create AS '%s': %s\n",
			debugName ? debugName : "unnamed", vk_result_string( result ) );
		vk_rt_destroy_buffer( &outAs->storage );
		return qfalse;
	}

	outAs->size = size;
	return qtrue;
}

/*
The path tracer's host arrays (the CPU geometry here, and those of rt/*.c)
come from the renderer's own C heap, not the engine's zone. The zone grows in
segments it never gives back, so a large map's world tree and light grid would
hold that much of a 32-bit client's 2 GB address space for the rest of the
session; the heap returns a large block to the system when it is freed.
*/
#define RT_HostAlloc( bytes ) malloc( (size_t)( bytes ) )
#define RT_HostFree( block ) free( block )

static void vk_rt_cpu_geometry_init( vkRtCpuGeometry_t *geometry )
{
	Com_Memset( geometry, 0, sizeof( *geometry ) );
}

static void vk_rt_cpu_geometry_free( vkRtCpuGeometry_t *geometry )
{
	if ( geometry->vertices ) {
		RT_HostFree( geometry->vertices );
	}
	if ( geometry->indices ) {
		RT_HostFree( geometry->indices );
	}
	if ( geometry->materials ) {
		RT_HostFree( geometry->materials );
	}
	if ( geometry->materialShaders ) {
		RT_HostFree( geometry->materialShaders );
	}
	Com_Memset( geometry, 0, sizeof( *geometry ) );
}

static qboolean vk_rt_cpu_array_growth( uint32_t currentCapacity, uint32_t requiredCount,
	uint32_t initialCapacity, size_t elementSize, const char *label,
	uint32_t *outCapacity, size_t *outBytes )
{
	const size_t allocatorMaxCount = elementSize ? (size_t)INT_MAX / elementSize : 0;
	const uint32_t maxCount = allocatorMaxCount > (size_t)UINT32_MAX ?
		UINT32_MAX : (uint32_t)allocatorMaxCount;
	uint32_t newCapacity;

	if ( !outCapacity || !outBytes || elementSize == 0 || requiredCount > maxCount ) {
		ri.Printf( PRINT_WARNING,
			"Vulkan RT: refusing oversized %s geometry allocation (%u elements)\n",
			label ? label : "CPU", requiredCount );
		return qfalse;
	}

	newCapacity = currentCapacity ? currentCapacity : initialCapacity;
	if ( newCapacity > maxCount ) {
		return qfalse;
	}
	while ( newCapacity < requiredCount ) {
		if ( newCapacity > maxCount / 2u ) {
			newCapacity = maxCount;
			break;
		}
		newCapacity *= 2u;
	}
	if ( newCapacity < requiredCount ) {
		return qfalse;
	}

	*outCapacity = newCapacity;
	*outBytes = (size_t)newCapacity * elementSize;
	return qtrue;
}

static qboolean vk_rt_checked_u32_multiply( uint32_t lhs, uint32_t rhs, uint32_t *outValue )
{
	if ( !outValue || ( lhs != 0 && rhs > UINT32_MAX / lhs ) ) {
		return qfalse;
	}
	*outValue = lhs * rhs;
	return qtrue;
}

static qboolean vk_rt_cpu_geometry_grow( vkRtCpuGeometry_t *geometry,
	uint32_t additionalVertices, uint32_t additionalIndices )
{
	vkRtPackedVertex_t *newVertices = NULL;
	uint32_t *newIndices = NULL;
	uint32_t requiredVertices;
	uint32_t requiredIndices;
	uint32_t newVertexCapacity = 0;
	uint32_t newIndexCapacity = 0;
	size_t newVertexBytes = 0;
	size_t newIndexBytes = 0;

	if ( !geometry || additionalVertices > UINT32_MAX - geometry->numVertices ||
		additionalIndices > UINT32_MAX - geometry->numIndices ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: refusing overflowing CPU geometry counts\n" );
		return qfalse;
	}

	requiredVertices = geometry->numVertices + additionalVertices;
	requiredIndices = geometry->numIndices + additionalIndices;

	if ( requiredVertices > geometry->vertexCapacity &&
		!vk_rt_cpu_array_growth( geometry->vertexCapacity, requiredVertices, 1024u,
			sizeof( vkRtPackedVertex_t ), "vertex", &newVertexCapacity, &newVertexBytes ) ) {
		return qfalse;
	}
	if ( requiredIndices > geometry->indexCapacity &&
		!vk_rt_cpu_array_growth( geometry->indexCapacity, requiredIndices, 2048u,
			sizeof( uint32_t ), "index", &newIndexCapacity, &newIndexBytes ) ) {
		return qfalse;
	}

	if ( newVertexBytes > 0 ) {
		newVertices = (vkRtPackedVertex_t *)RT_HostAlloc( newVertexBytes );
		if ( !newVertices ) {
			return qfalse;
		}
	}
	if ( newIndexBytes > 0 ) {
		newIndices = (uint32_t *)RT_HostAlloc( newIndexBytes );
		if ( !newIndices ) {
			if ( newVertices ) {
				RT_HostFree( newVertices );
			}
			return qfalse;
		}
	}

	if ( newVertices ) {
		if ( geometry->vertices && geometry->numVertices > 0 ) {
			Com_Memcpy( newVertices, geometry->vertices,
				(size_t)geometry->numVertices * sizeof( vkRtPackedVertex_t ) );
		}
		if ( geometry->vertices ) {
			RT_HostFree( geometry->vertices );
		}
		geometry->vertices = newVertices;
		geometry->vertexCapacity = newVertexCapacity;
	}
	if ( newIndices ) {
		if ( geometry->indices && geometry->numIndices > 0 ) {
			Com_Memcpy( newIndices, geometry->indices,
				(size_t)geometry->numIndices * sizeof( uint32_t ) );
		}
		if ( geometry->indices ) {
			RT_HostFree( geometry->indices );
		}
		geometry->indices = newIndices;
		geometry->indexCapacity = newIndexCapacity;
	}

	return qtrue;
}

static ID_INLINE qboolean vk_rt_cpu_geometry_reserve( vkRtCpuGeometry_t *geometry,
	uint32_t additionalVertices, uint32_t additionalIndices )
{
	if ( geometry &&
		additionalVertices <= geometry->vertexCapacity - geometry->numVertices &&
		additionalIndices <= geometry->indexCapacity - geometry->numIndices ) {
		return qtrue;
	}
	return vk_rt_cpu_geometry_grow( geometry, additionalVertices, additionalIndices );
}

static qboolean vk_rt_cpu_geometry_reserve_materials( vkRtCpuGeometry_t *geometry, uint32_t additionalMaterials )
{
	vkRtMaterial_t *newMaterials;
	const shader_t **newMaterialShaders;
	uint32_t requiredMaterials;
	uint32_t newCapacity;
	size_t allocationBytes;
	size_t materialBytes;
	size_t shaderBytes;
	const size_t maxElementSize = sizeof( vkRtMaterial_t ) > sizeof( shader_t * ) ?
		sizeof( vkRtMaterial_t ) : sizeof( shader_t * );

	if ( !geometry || additionalMaterials > UINT32_MAX - geometry->numMaterials ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: refusing overflowing material count\n" );
		return qfalse;
	}

	requiredMaterials = geometry->numMaterials + additionalMaterials;
	if ( requiredMaterials <= geometry->materialCapacity ) {
		return qtrue;
	}
	if ( !vk_rt_cpu_array_growth( geometry->materialCapacity, requiredMaterials, 128u,
		maxElementSize, "material", &newCapacity, &allocationBytes ) ) {
		return qfalse;
	}

	materialBytes = (size_t)newCapacity * sizeof( vkRtMaterial_t );
	shaderBytes = (size_t)newCapacity * sizeof( shader_t * );
	newMaterials = (vkRtMaterial_t *)RT_HostAlloc( materialBytes );
	newMaterialShaders = (const shader_t **)RT_HostAlloc( shaderBytes );
	if ( !newMaterials || !newMaterialShaders ) {
		if ( newMaterials ) {
			RT_HostFree( newMaterials );
		}
		if ( newMaterialShaders ) {
			RT_HostFree( newMaterialShaders );
		}
		return qfalse;
	}

	if ( geometry->materials && geometry->numMaterials > 0 ) {
		Com_Memcpy( newMaterials, geometry->materials,
			(size_t)geometry->numMaterials * sizeof( vkRtMaterial_t ) );
		Com_Memcpy( newMaterialShaders, geometry->materialShaders,
			(size_t)geometry->numMaterials * sizeof( shader_t * ) );
	}
	if ( geometry->materials ) {
		RT_HostFree( geometry->materials );
	}
	if ( geometry->materialShaders ) {
		RT_HostFree( geometry->materialShaders );
	}

	geometry->materials = newMaterials;
	geometry->materialShaders = newMaterialShaders;
	geometry->materialCapacity = newCapacity;
	return qtrue;
}

static uint32_t vk_rt_color_u32_from_bytes( const byte *rgba )
{
	color4ub_t packed;
	packed.rgba[0] = rgba ? rgba[0] : 255;
	packed.rgba[1] = rgba ? rgba[1] : 255;
	packed.rgba[2] = rgba ? rgba[2] : 255;
	packed.rgba[3] = rgba ? rgba[3] : 255;
	return packed.u32;
}

static qboolean vk_rt_cpu_geometry_find_or_add_material_ex( vkRtCpuGeometry_t *geometry,
	const shader_t *shader, uint32_t extraFlags, uint32_t *outMaterialIndex )
{
	uint32_t i;
	vkRtMaterial_t material;
	const uint32_t ownershipFlags = VK_RT_MATFLAG_RASTER_OVERLAY;

	for ( i = 0; i < geometry->numMaterials; i++ ) {
		if ( geometry->materialShaders[i] == shader &&
			( geometry->materials[i].flags & ownershipFlags ) ==
				( extraFlags & ownershipFlags ) ) {
			if ( outMaterialIndex ) {
				*outMaterialIndex = i;
			}
			return qtrue;
		}
	}

	if ( !vk_rt_cpu_geometry_reserve_materials( geometry, 1 ) ) {
		return qfalse;
	}

	Com_Memset( &material, 0, sizeof( material ) );
	material.flags = extraFlags;
	geometry->materials[ geometry->numMaterials ] = material;
	geometry->materialShaders[ geometry->numMaterials ] = shader;

	if ( outMaterialIndex ) {
		*outMaterialIndex = geometry->numMaterials;
	}

	geometry->numMaterials++;
	return qtrue;
}

static qboolean vk_rt_cpu_geometry_find_or_add_material( vkRtCpuGeometry_t *geometry,
	const shader_t *shader, uint32_t *outMaterialIndex )
{
	return vk_rt_cpu_geometry_find_or_add_material_ex(
		geometry,
		shader,
		VK_RT_MATFLAG_NONE,
		outMaterialIndex );
}

static qboolean vk_rt_cpu_geometry_add_vertex( vkRtCpuGeometry_t *geometry, const vec3_t xyz,
	const vec3_t normal, const vec2_t texCoord, uint32_t color, uint32_t materialIndex, uint32_t *outIndex )
{
	vkRtPackedVertex_t *vertex;

	if ( !vk_rt_cpu_geometry_reserve( geometry, 1, 0 ) ) {
		return qfalse;
	}

	vertex = &geometry->vertices[ geometry->numVertices ];
	vertex->xyz[0] = xyz[0];
	vertex->xyz[1] = xyz[1];
	vertex->xyz[2] = xyz[2];
	vertex->xyz[3] = 1.0f;
	vertex->normal[0] = normal[0];
	vertex->normal[1] = normal[1];
	vertex->normal[2] = normal[2];
	vertex->normal[3] = 0.0f;
	vertex->texCoord[0] = texCoord[0];
	vertex->texCoord[1] = texCoord[1];
	vertex->color = color;
	vertex->materialIndex = materialIndex;
	vertex->lightmapData[0] = 0.0f;
	vertex->lightmapData[1] = 0.0f;
	vertex->lightmapData[2] = 0.0f;
	vertex->lightmapData[3] = 0.0f;

	if ( outIndex ) {
		*outIndex = geometry->numVertices;
	}

	geometry->numVertices++;
	return qtrue;
}

static qboolean vk_rt_cpu_geometry_add_index( vkRtCpuGeometry_t *geometry, uint32_t index )
{
	if ( !vk_rt_cpu_geometry_reserve( geometry, 0, 1 ) ) {
		return qfalse;
	}

	geometry->indices[ geometry->numIndices ] = index;
	geometry->numIndices++;
	return qtrue;
}

static qboolean vk_rt_cpu_geometry_add_triangle( vkRtCpuGeometry_t *geometry,
	uint32_t i0, uint32_t i1, uint32_t i2 )
{
	uint32_t firstIndex;

	if ( !vk_rt_cpu_geometry_reserve( geometry, 0, 3 ) ) {
		return qfalse;
	}

	firstIndex = geometry->numIndices;
	geometry->indices[firstIndex + 0] = i0;
	geometry->indices[firstIndex + 1] = i1;
	geometry->indices[firstIndex + 2] = i2;
	geometry->numIndices += 3;
	return qtrue;
}

static qboolean vk_rt_append_surface_face_geometry( vkRtCpuGeometry_t *geometry,
	const srfSurfaceFace_t *surface, const shader_t *shader, uint32_t materialFlags )
{
	const int *indices;
	uint32_t baseVertex;
	uint32_t materialIndex = 0;
	uint32_t validTriangleCount = 0;
	int completeIndexCount;
	int i;

	if ( !surface || surface->numPoints < 3 || surface->numIndices < 3 ) {
		return qtrue;
	}

	indices = (const int *)( (const byte *)surface + surface->ofsIndices );
	completeIndexCount = surface->numIndices - surface->numIndices % 3;
	for ( i = 0; i < completeIndexCount; i += 3 ) {
		if ( indices[i + 0] < 0 || indices[i + 0] >= surface->numPoints ||
			indices[i + 1] < 0 || indices[i + 1] >= surface->numPoints ||
			indices[i + 2] < 0 || indices[i + 2] >= surface->numPoints ) {
			continue;
		}
		validTriangleCount++;
	}

	if ( !vk_rt_cpu_geometry_find_or_add_material_ex( geometry, shader, materialFlags, &materialIndex ) ) {
		return qfalse;
	}

	if ( !vk_rt_cpu_geometry_reserve( geometry, (uint32_t)surface->numPoints, validTriangleCount * 3u ) ) {
		return qfalse;
	}

	baseVertex = geometry->numVertices;
	for ( i = 0; i < surface->numPoints; i++ ) {
		const float *p = surface->points[i];
		const vec3_t xyz = { p[0], p[1], p[2] };
		vec3_t normal;
		vec2_t texCoord;
		floatint_t packedColor;

		if ( surface->normals ) {
			// four floats a point (tr_bsp.c GenerateNormals, which smooths a
			// face whose points do not share a plane: Enemy Territory's terrain)
			VectorCopy( &surface->normals[i * 4], normal );
		} else {
			VectorCopy( surface->plane.normal, normal );
		}

		texCoord[0] = p[3];
		texCoord[1] = p[4];
		packedColor.f = p[7];

		if ( !vk_rt_cpu_geometry_add_vertex( geometry, xyz, normal, texCoord, packedColor.u, materialIndex, NULL ) ) {
			return qfalse;
		}
		geometry->vertices[baseVertex + i].lightmapData[0] = p[5];
		geometry->vertices[baseVertex + i].lightmapData[1] = p[6];
	}

	for ( i = 0; i < completeIndexCount; i += 3 ) {
		const int i0 = indices[i + 0];
		const int i1 = indices[i + 1];
		const int i2 = indices[i + 2];

		if ( i0 < 0 || i0 >= surface->numPoints ||
			i1 < 0 || i1 >= surface->numPoints ||
			i2 < 0 || i2 >= surface->numPoints ) {
			continue;
		}
		if ( !vk_rt_cpu_geometry_add_triangle( geometry,
			baseVertex + (uint32_t)i0,
			baseVertex + (uint32_t)i1,
			baseVertex + (uint32_t)i2 ) ) {
			return qfalse;
		}
	}

	geometry->sourceTriangleCount += validTriangleCount;
	if ( geometry->materials[ materialIndex ].flags & VK_RT_MATFLAG_MASKED ) {
		geometry->maskedTriangleCount += validTriangleCount;
	}
	if ( geometry->materials[ materialIndex ].flags &
		( VK_RT_MATFLAG_MASKED |
			VK_RT_MATFLAG_CULL_FRONT |
			VK_RT_MATFLAG_CULL_BACK |
			VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
		geometry->anyHitTriangleCount += validTriangleCount;
	}

	return qtrue;
}

static qboolean vk_rt_append_surface_grid_geometry( vkRtCpuGeometry_t *geometry,
	const srfGridMesh_t *surface, const shader_t *shader, uint32_t materialFlags )
{
	int row;
	int col;
	uint32_t baseVertex;
	uint32_t materialIndex = 0;
	uint32_t vertexCount;
	uint32_t cellCount;
	uint32_t indexCount;
	uint32_t triCount;

	if ( !surface || surface->width < 2 || surface->height < 2 ) {
		return qtrue;
	}
	if ( !vk_rt_checked_u32_multiply( (uint32_t)surface->width,
		(uint32_t)surface->height, &vertexCount ) ||
		!vk_rt_checked_u32_multiply( (uint32_t)( surface->width - 1 ),
			(uint32_t)( surface->height - 1 ), &cellCount ) ||
		!vk_rt_checked_u32_multiply( cellCount, 6u, &indexCount ) ||
		!vk_rt_checked_u32_multiply( cellCount, 2u, &triCount ) ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: refusing overflowing grid geometry\n" );
		return qfalse;
	}

	if ( !vk_rt_cpu_geometry_find_or_add_material_ex( geometry, shader, materialFlags, &materialIndex ) ) {
		return qfalse;
	}

	if ( !vk_rt_cpu_geometry_reserve( geometry, vertexCount, indexCount ) ) {
		return qfalse;
	}

	baseVertex = geometry->numVertices;
	for ( row = 0; row < surface->height; row++ ) {
		for ( col = 0; col < surface->width; col++ ) {
			const drawVert_t *vertex = &surface->verts[ row * surface->width + col ];
			if ( !vk_rt_cpu_geometry_add_vertex( geometry, vertex->xyz, vertex->normal, vertex->st, vertex->color.u32, materialIndex, NULL ) ) {
				return qfalse;
			}
			geometry->vertices[geometry->numVertices - 1].lightmapData[0] = vertex->lightmap[0];
			geometry->vertices[geometry->numVertices - 1].lightmapData[1] = vertex->lightmap[1];
		}
	}

	for ( row = 0; row < surface->height - 1; row++ ) {
		for ( col = 0; col < surface->width - 1; col++ ) {
			uint32_t i0 = baseVertex + (uint32_t)( row * surface->width + col );
			uint32_t i1 = baseVertex + (uint32_t)( row * surface->width + col + 1 );
			uint32_t i2 = baseVertex + (uint32_t)( ( row + 1 ) * surface->width + col );
			uint32_t i3 = baseVertex + (uint32_t)( ( row + 1 ) * surface->width + col + 1 );

			if ( !vk_rt_cpu_geometry_add_index( geometry, i0 ) ||
				!vk_rt_cpu_geometry_add_index( geometry, i2 ) ||
				!vk_rt_cpu_geometry_add_index( geometry, i1 ) ||
				!vk_rt_cpu_geometry_add_index( geometry, i1 ) ||
				!vk_rt_cpu_geometry_add_index( geometry, i2 ) ||
				!vk_rt_cpu_geometry_add_index( geometry, i3 ) ) {
				return qfalse;
			}
		}
	}

	geometry->sourceTriangleCount += triCount;
	if ( geometry->materials[ materialIndex ].flags & VK_RT_MATFLAG_MASKED ) {
		geometry->maskedTriangleCount += triCount;
	}
	if ( geometry->materials[ materialIndex ].flags &
		( VK_RT_MATFLAG_MASKED |
			VK_RT_MATFLAG_CULL_FRONT |
			VK_RT_MATFLAG_CULL_BACK |
			VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
		geometry->anyHitTriangleCount += triCount;
	}

	return qtrue;
}

static qboolean vk_rt_append_surface_triangles_geometry( vkRtCpuGeometry_t *geometry,
	const srfTriangles_t *surface, const shader_t *shader, uint32_t materialFlags )
{
	uint32_t baseVertex;
	uint32_t materialIndex = 0;
	uint32_t validTriangleCount = 0;
	int completeIndexCount;
	int i;

	if ( !surface || surface->numVerts < 3 || surface->numIndexes < 3 ) {
		return qtrue;
	}

	completeIndexCount = surface->numIndexes - surface->numIndexes % 3;
	for ( i = 0; i < completeIndexCount; i += 3 ) {
		if ( surface->indexes[i + 0] < 0 || surface->indexes[i + 0] >= surface->numVerts ||
			surface->indexes[i + 1] < 0 || surface->indexes[i + 1] >= surface->numVerts ||
			surface->indexes[i + 2] < 0 || surface->indexes[i + 2] >= surface->numVerts ) {
			continue;
		}
		validTriangleCount++;
	}

	if ( !vk_rt_cpu_geometry_find_or_add_material_ex( geometry, shader, materialFlags, &materialIndex ) ) {
		return qfalse;
	}

	if ( !vk_rt_cpu_geometry_reserve( geometry, (uint32_t)surface->numVerts, validTriangleCount * 3u ) ) {
		return qfalse;
	}

	baseVertex = geometry->numVertices;
	for ( i = 0; i < surface->numVerts; i++ ) {
		if ( !vk_rt_cpu_geometry_add_vertex( geometry, surface->verts[i].xyz, surface->verts[i].normal,
			surface->verts[i].st, surface->verts[i].color.u32, materialIndex, NULL ) ) {
			return qfalse;
		}
		geometry->vertices[baseVertex + i].lightmapData[0] = surface->verts[i].lightmap[0];
		geometry->vertices[baseVertex + i].lightmapData[1] = surface->verts[i].lightmap[1];
	}

	for ( i = 0; i < completeIndexCount; i += 3 ) {
		const int i0 = surface->indexes[i + 0];
		const int i1 = surface->indexes[i + 1];
		const int i2 = surface->indexes[i + 2];

		if ( i0 < 0 || i0 >= surface->numVerts ||
			i1 < 0 || i1 >= surface->numVerts ||
			i2 < 0 || i2 >= surface->numVerts ) {
			continue;
		}
		if ( !vk_rt_cpu_geometry_add_triangle( geometry,
			baseVertex + (uint32_t)i0,
			baseVertex + (uint32_t)i1,
			baseVertex + (uint32_t)i2 ) ) {
			return qfalse;
		}
	}

	geometry->sourceTriangleCount += validTriangleCount;
	if ( geometry->materials[ materialIndex ].flags & VK_RT_MATFLAG_MASKED ) {
		geometry->maskedTriangleCount += validTriangleCount;
	}
	if ( geometry->materials[ materialIndex ].flags &
		( VK_RT_MATFLAG_MASKED |
			VK_RT_MATFLAG_CULL_FRONT |
			VK_RT_MATFLAG_CULL_BACK |
			VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
		geometry->anyHitTriangleCount += validTriangleCount;
	}

	return qtrue;
}

static void vk_rt_transform_point( const trRefEntity_t *ent, const vec3_t local, vec3_t world )
{
	const vec3_t *axis = ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active &&
		( ent->e.q3IHV.flags & Q3IHV_ENTITY_FACE_VIEW ) ) ? backEnd.refdef.viewaxis : ent->e.axis;
	world[0] = ent->e.origin[0] + local[0] * axis[0][0] + local[1] * axis[1][0] + local[2] * axis[2][0];
	world[1] = ent->e.origin[1] + local[0] * axis[0][1] + local[1] * axis[1][1] + local[2] * axis[2][1];
	world[2] = ent->e.origin[2] + local[0] * axis[0][2] + local[1] * axis[1][2] + local[2] * axis[2][2];
}

static void vk_rt_transform_direction( const trRefEntity_t *ent, const vec3_t local, vec3_t world )
{
	const vec3_t *axis = ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active &&
		( ent->e.q3IHV.flags & Q3IHV_ENTITY_FACE_VIEW ) ) ? backEnd.refdef.viewaxis : ent->e.axis;
	float lenSq;
	world[0] = local[0] * axis[0][0] + local[1] * axis[1][0] + local[2] * axis[2][0];
	world[1] = local[0] * axis[0][1] + local[1] * axis[1][1] + local[2] * axis[2][1];
	world[2] = local[0] * axis[0][2] + local[1] * axis[1][2] + local[2] * axis[2][2];
	lenSq = DotProduct( world, world );
	if ( ent->e.nonNormalizedAxes || lenSq < 0.999f || lenSq > 1.001f ) {
		if ( lenSq > 1e-12f ) {
			const float invLen = 1.0f / sqrtf( lenSq );
			world[0] *= invLen;
			world[1] *= invLen;
			world[2] *= invLen;
		} else {
			world[0] = 0.0f;
			world[1] = 0.0f;
			world[2] = 1.0f;
		}
	}
}

static void vk_rt_transform_geometry_range( vkRtCpuGeometry_t *geometry, uint32_t firstVertex, const trRefEntity_t *ent )
{
	const vec3_t *axis;
	const float ox = ent ? ent->e.origin[0] : 0.0f;
	const float oy = ent ? ent->e.origin[1] : 0.0f;
	const float oz = ent ? ent->e.origin[2] : 0.0f;
	qboolean nonNormalized;
	uint32_t v;

	if ( !geometry || !ent || firstVertex >= geometry->numVertices ) {
		return;
	}

	axis = ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active &&
		( ent->e.q3IHV.flags & Q3IHV_ENTITY_FACE_VIEW ) ) ? backEnd.refdef.viewaxis : ent->e.axis;
	nonNormalized = ent->e.nonNormalizedAxes ? qtrue : qfalse;

	for ( v = firstVertex; v < geometry->numVertices; v++ ) {
		vkRtPackedVertex_t *vertex = &geometry->vertices[v];
		const float lx = vertex->xyz[0], ly = vertex->xyz[1], lz = vertex->xyz[2];
		const float nx = vertex->normal[0], ny = vertex->normal[1], nz = vertex->normal[2];
		float wx = nx * axis[0][0] + ny * axis[1][0] + nz * axis[2][0];
		float wy = nx * axis[0][1] + ny * axis[1][1] + nz * axis[2][1];
		float wz = nx * axis[0][2] + ny * axis[1][2] + nz * axis[2][2];
		const float lenSq = wx * wx + wy * wy + wz * wz;

		vertex->xyz[0] = ox + lx * axis[0][0] + ly * axis[1][0] + lz * axis[2][0];
		vertex->xyz[1] = oy + lx * axis[0][1] + ly * axis[1][1] + lz * axis[2][1];
		vertex->xyz[2] = oz + lx * axis[0][2] + ly * axis[1][2] + lz * axis[2][2];
		if ( nonNormalized || lenSq < 0.999f || lenSq > 1.001f ) {
			if ( lenSq > 1e-12f ) {
				const float invLen = 1.0f / sqrtf( lenSq );
				wx *= invLen;
				wy *= invLen;
				wz *= invLen;
			} else {
				wx = 0.0f;
				wy = 0.0f;
				wz = 1.0f;
			}
		}
		vertex->normal[0] = wx;
		vertex->normal[1] = wy;
		vertex->normal[2] = wz;
	}
}

static qboolean vk_rt_append_brush_entity_geometry( vkRtCpuGeometry_t *geometry,
	const trRefEntity_t *ent, const model_t *model )
{
	const bmodel_t *bmodel;
	int s;

	if ( !geometry || !ent || !model || model->type != MOD_BRUSH || !model->bmodel ) {
		return qtrue;
	}

	bmodel = model->bmodel;
	for ( s = 0; s < bmodel->numSurfaces; s++ ) {
		const msurface_t *surface = &bmodel->firstSurface[s];
		const shader_t *shader = ( surface && surface->shader ) ? surface->shader : tr.defaultShader;
		uint32_t firstVertex = geometry->numVertices;

		if ( !surface || !surface->data ) {
			continue;
		}

		switch ( *surface->data ) {
		case SF_FACE:
			if ( !vk_rt_append_surface_face_geometry(
				geometry,
				(const srfSurfaceFace_t *)surface->data,
				shader,
				VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
				return qfalse;
			}
			break;
		case SF_GRID:
			if ( !vk_rt_append_surface_grid_geometry(
				geometry,
				(const srfGridMesh_t *)surface->data,
				shader,
				VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
				return qfalse;
			}
			break;
		case SF_TRIANGLES:
			if ( !vk_rt_append_surface_triangles_geometry(
				geometry,
				(const srfTriangles_t *)surface->data,
				shader,
				VK_RT_MATFLAG_RASTER_OVERLAY ) ) {
				return qfalse;
			}
			break;
		default:
			break;
		}

		vk_rt_transform_geometry_range( geometry, firstVertex, ent );
	}

	return qtrue;
}

static void vk_rt_decode_md3_normal( short packedNormal, vec3_t outNormal )
{
	unsigned int lat, lng;

	if ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) {
		fnMdcVertex_t vertex = { 0 };
		vertex.normal = (uint16_t)packedNormal;
		FnMdc_DecodeNormal( &r_mdcNormals, &vertex, outNormal );
		return;
	}

	lat = ( (unsigned int)packedNormal >> 8 ) & 0xFFu;
	lng = (unsigned int)packedNormal & 0xFFu;
	lat *= ( FUNCTABLE_SIZE / 256u );
	lng *= ( FUNCTABLE_SIZE / 256u );
	outNormal[0] = tr.sinTable[( lat + ( FUNCTABLE_SIZE / 4u ) ) & FUNCTABLE_MASK] *
		tr.sinTable[lng & FUNCTABLE_MASK];
	outNormal[1] = tr.sinTable[lat & FUNCTABLE_MASK] *
		tr.sinTable[lng & FUNCTABLE_MASK];
	outNormal[2] = tr.sinTable[( lng + ( FUNCTABLE_SIZE / 4u ) ) & FUNCTABLE_MASK];
}

static const shader_t *vk_rt_resolve_md3_shader( const trRefEntity_t *ent, const md3Surface_t *surface, int ordinal )
{
	const shader_t *shader = tr.defaultShader;

	if ( ent->e.customShader ) {
		shader = R_GetShaderByHandle( ent->e.customShader );
	} else if ( ent->e.customSkin > 0 && ent->e.customSkin < tr.numSkins ) {
		const skin_t *skin = R_GetSkinByHandle( ent->e.customSkin );
		shader = R_MeshSkinShaderAt( &ent->e, skin, surface->name, ordinal );
	} else if ( surface->numShaders > 0 ) {
		const md3Shader_t *md3Shader = (const md3Shader_t *)( (const byte *)surface + surface->ofsShaders );
		const int shaderIndex = ent->e.skinNum < 0 ? 0 : ent->e.skinNum % surface->numShaders;
		md3Shader += shaderIndex;
		if ( md3Shader->shaderIndex >= 0 && md3Shader->shaderIndex < tr.numShaders ) {
			shader = tr.shaders[ md3Shader->shaderIndex ];
		}
	}

	return shader ? shader : tr.defaultShader;
}

static const shader_t *vk_rt_resolve_iqm_shader( const trRefEntity_t *ent, const srfIQModel_t *surface )
{
	const shader_t *shader = tr.defaultShader;

	if ( ent->e.customShader ) {
		shader = R_GetShaderByHandle( ent->e.customShader );
	} else if ( ent->e.customSkin > 0 && ent->e.customSkin < tr.numSkins ) {
		const skin_t *skin = R_GetSkinByHandle( ent->e.customSkin );
		int i;
		for ( i = 0; i < skin->numSurfaces; i++ ) {
			if ( !strcmp( skin->surfaces[i].name, surface->name ) ) {
				shader = skin->surfaces[i].shader;
				break;
			}
		}
	} else if ( surface->shader ) {
		shader = surface->shader;
	}

	return shader ? shader : tr.defaultShader;
}

static const shader_t *vk_rt_resolve_mdr_shader( const trRefEntity_t *ent, const mdrSurface_t *surface )
{
	int i;
	if ( ent->e.customShader ) {
		return R_GetShaderByHandle( ent->e.customShader );
	}
	if ( ent->e.customSkin > 0 && ent->e.customSkin < tr.numSkins ) {
		const skin_t *skin = R_GetSkinByHandle( ent->e.customSkin );
		if ( skin ) {
			for ( i = 0; i < skin->numSurfaces; i++ ) {
				if ( !strcmp( skin->surfaces[i].name, surface->name ) ) {
					return skin->surfaces[i].shader;
				}
			}
		}
		return tr.defaultShader;
	}
	return surface->shaderIndex > 0 ? R_GetShaderByHandle( surface->shaderIndex ) : tr.defaultShader;
}

static qboolean vk_rt_append_mdr_entity_geometry( vkRtCpuGeometry_t *geometry, const trRefEntity_t *ent )
{
	const model_t *model = R_GetModelByHandle( ent->e.hModel );
	const mdrHeader_t *header;
	const mdrLOD_t *lod;
	mdrBone_t bones[MDR_MAX_BONES];
	size_t surfaceOffset;
	int i;

	if ( !model || model->type != MOD_MDR || !model->modelData ) {
		return qtrue;
	}
	header = (const mdrHeader_t *)model->modelData;
	if ( model->dataSize <= 0 ||
		!RT_MDRPreparePose( header, (size_t)model->dataSize, ent->e.frame, ent->e.oldframe,
			( ent->e.renderfx & RF_WRAP_FRAMES ) ? qtrue : qfalse, ent->e.backlerp, bones ) ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: refusing malformed MDR pose for '%s'\n", model->name );
		return qfalse;
	}
	/* Secondary-ray silhouettes must not depend on the main camera's LOD or
	 * frontend tr.currentModel. Raster shadow-caster passes also use LOD zero. */
	lod = RT_MDRGetLOD( header, 0 );
	if ( !lod ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: refusing malformed MDR LOD for '%s'\n", model->name );
		return qfalse;
	}
	surfaceOffset = (size_t)lod->ofsSurfaces;
	for ( i = 0; i < lod->numSurfaces; i++ ) {
		const mdrSurface_t *surface;
		const mdrVertex_t *vertex;
		const mdrTriangle_t *triangles;
		uint32_t materialIndex, baseVertex, surfaceIndexCount;
		uint32_t validTriangleCount = 0;
		int v, t;

		if ( surfaceOffset > (size_t)lod->ofsEnd || sizeof( *surface ) > (size_t)lod->ofsEnd - surfaceOffset ) {
			return qfalse;
		}
		surface = (const mdrSurface_t *)( (const byte *)lod + surfaceOffset );
		if ( !RT_MDRValidateSurface( surface, (size_t)lod->ofsEnd - surfaceOffset, header->numBones ) ||
			!vk_rt_checked_u32_multiply( (uint32_t)surface->numTriangles, 3u, &surfaceIndexCount ) ) {
			ri.Printf( PRINT_WARNING, "Vulkan RT: refusing malformed MDR surface for '%s'\n", model->name );
			return qfalse;
		}
		if ( !vk_rt_cpu_geometry_find_or_add_material( geometry, vk_rt_resolve_mdr_shader( ent, surface ), &materialIndex ) ||
			!vk_rt_cpu_geometry_reserve( geometry, (uint32_t)surface->numVerts, surfaceIndexCount ) ) {
			return qfalse;
		}
		baseVertex = geometry->numVertices;
		vertex = (const mdrVertex_t *)( (const byte *)surface + surface->ofsVerts );
		for ( v = 0; v < surface->numVerts; v++ ) {
			vec3_t position, normal, worldPosition, worldNormal;
			if ( !RT_MDRSkinVertex( vertex, bones, position, normal ) ) {
				return qfalse;
			}
			vk_rt_transform_point( ent, position, worldPosition );
			vk_rt_transform_direction( ent, normal, worldNormal );
			if ( !vk_rt_cpu_geometry_add_vertex( geometry, worldPosition, worldNormal,
				vertex->texCoords, 0xFFFFFFFFu, materialIndex, NULL ) ) {
				return qfalse;
			}
			vertex = (const mdrVertex_t *)&vertex->weights[vertex->numWeights];
		}
		triangles = (const mdrTriangle_t *)( (const byte *)surface + surface->ofsTriangles );
		for ( t = 0; t < surface->numTriangles; t++ ) {
			int i0 = triangles[t].indexes[0], i1 = triangles[t].indexes[1], i2 = triangles[t].indexes[2];
			if ( i0 < 0 || i0 >= surface->numVerts || i1 < 0 || i1 >= surface->numVerts ||
				i2 < 0 || i2 >= surface->numVerts ) {
				continue;
			}
			if ( !vk_rt_cpu_geometry_add_triangle( geometry, baseVertex + (uint32_t)i0,
				baseVertex + (uint32_t)i1, baseVertex + (uint32_t)i2 ) ) {
				return qfalse;
			}
			validTriangleCount++;
		}
		geometry->sourceTriangleCount += validTriangleCount;
		if ( geometry->materials[materialIndex].flags & VK_RT_MATFLAG_MASKED ) {
			geometry->maskedTriangleCount += validTriangleCount;
		}
		surfaceOffset += (size_t)surface->ofsEnd;
	}
	geometry->sourceEntityCount++;
	return qtrue;
}

static vec3_t *s_rtIhvScratchXyz;
static vec3_t *s_rtIhvScratchNormal;

static void RT_IhvScratchFree( void )
{
	RT_HostFree( s_rtIhvScratchXyz );
	s_rtIhvScratchXyz = NULL;
	s_rtIhvScratchNormal = NULL;
}

static qboolean RT_IhvScratchEnsure( void )
{
	vec3_t *block;
	if ( s_rtIhvScratchXyz ) {
		return qtrue;
	}
	block = (vec3_t *)RT_HostAlloc( sizeof( vec3_t ) * SHADER_MAX_VERTEXES * 2u );
	if ( !block ) {
		return qfalse;
	}
	s_rtIhvScratchXyz = block;
	s_rtIhvScratchNormal = block + SHADER_MAX_VERTEXES;
	return qtrue;
}

static qboolean vk_rt_append_md3_entity_geometry( vkRtCpuGeometry_t *geometry, const trRefEntity_t *ent )
{
	const model_t *model = R_GetModelByHandle( ent->e.hModel );
	const md3Header_t *header;
	int frame;
	int oldFrame;
	float backlerp;
	vec3_t ihvMove = { 0, 0, 0 };
	const qboolean ihv = ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active ) ? qtrue : qfalse;
	const md3Surface_t *surface;
	int i;

	if ( !model || model->type != MOD_MESH ) {
		return qtrue;
	}

	/* Match shadow-caster geometry, including models outside the camera frustum.
	 * R_ComputeLOD uses frontend globals and cannot be called from this pass. */
	header = model->md3[0];
	if ( !header || header->numSurfaces <= 0 || header->numFrames <= 0 ) {
		return qtrue;
	}

	frame = ent->e.frame;
	oldFrame = ent->e.oldframe;
	if ( ihv && ( frame < 0 || oldFrame < 0 || frame >= header->numFrames || oldFrame >= header->numFrames ) ) {
		frame = oldFrame = 0;
	} else {
		if ( frame < 0 ) {
			frame = 0;
		}
		if ( oldFrame < 0 ) {
			oldFrame = 0;
		}
		frame %= header->numFrames;
		oldFrame %= header->numFrames;
	}

	backlerp = ( oldFrame == frame ) ? 0.0f : ent->e.backlerp;
	if ( !ihv ) {
		backlerp = Com_Clamp( 0.0f, 1.0f, backlerp );
	} else {
		const vec3_t *axis = ( ent->e.q3IHV.flags & Q3IHV_ENTITY_FACE_VIEW ) ? backEnd.refdef.viewaxis : ent->e.axis;
		if ( !RT_IhvScratchEnsure() ) {
			return qfalse;
		}
		backlerp = Q3IHV_ModelFraction( frame, oldFrame, ent->e.backlerp, r_lerpmodels ? &r_lerpmodels->value : NULL );
		if ( !Q3IHV_EntityOriginLerp( ent->e.q3IHV.flags, ent->e.origin, ent->e.oldorigin, axis, backlerp, ihvMove ) ) {
			return qfalse;
		}
	}

	surface = (const md3Surface_t *)( (const byte *)header + header->ofsSurfaces );
	for ( i = 0; i < header->numSurfaces; i++ ) {
		const shader_t *shader = vk_rt_resolve_md3_shader( ent, surface, i );
		uint32_t materialIndex = 0;
		const md3XyzNormal_t *newVerts;
		const md3XyzNormal_t *oldVerts;
		const float *texCoords;
		const int *triangles;
		uint32_t baseVertex;
		uint32_t surfaceIndexCount;
		uint32_t validTriangleCount = 0;
		int v;
		int t;

		if ( R_MeshSurfaceHidden( &ent->e, surface->name ) ) {
			surface = (const md3Surface_t *)( (const byte *)surface + surface->ofsEnd );
			continue;
		}

		/* Stage native animation before this surface publishes any ray vertices. */
		if ( ihv && !Q3IHV_ModelSurface( surface, oldFrame, frame, backlerp, ihvMove,
			tr.ihvModelSines, s_rtIhvScratchXyz, s_rtIhvScratchNormal, SHADER_MAX_VERTEXES ) ) {
			return qfalse;
		}

		if ( !vk_rt_cpu_geometry_find_or_add_material( geometry, shader, &materialIndex ) ) {
			return qfalse;
		}

		if ( surface->numVerts < 0 || surface->numTriangles < 0 ||
			!vk_rt_checked_u32_multiply( (uint32_t)surface->numTriangles, 3u,
				&surfaceIndexCount ) ) {
			ri.Printf( PRINT_WARNING, "Vulkan RT: refusing malformed MD3 geometry\n" );
			return qfalse;
		}
		if ( !vk_rt_cpu_geometry_reserve( geometry, (uint32_t)surface->numVerts, surfaceIndexCount ) ) {
			return qfalse;
		}

		newVerts = (const md3XyzNormal_t *)( (const byte *)surface + surface->ofsXyzNormals ) + frame * surface->numVerts;
		oldVerts = (const md3XyzNormal_t *)( (const byte *)surface + surface->ofsXyzNormals ) + oldFrame * surface->numVerts;
		texCoords = (const float *)( (const byte *)surface + surface->ofsSt );
		baseVertex = geometry->numVertices;

		for ( v = 0; v < surface->numVerts; v++ ) {
			vec3_t localPos;
			vec3_t worldPos;
			vec3_t normalNew;
			vec3_t normalOld;
			vec3_t normalLocal;
			vec3_t normalWorld;
			vec2_t uv;
			const float invScale = (float)MD3_XYZ_SCALE;

			if ( ihv ) {
				VectorCopy( s_rtIhvScratchXyz[v], localPos );
				VectorCopy( s_rtIhvScratchNormal[v], normalLocal );
			} else {
				localPos[0] = newVerts[v].xyz[0] * invScale;
				localPos[1] = newVerts[v].xyz[1] * invScale;
				localPos[2] = newVerts[v].xyz[2] * invScale;

				vk_rt_decode_md3_normal( newVerts[v].normal, normalNew );

				if ( backlerp > 0.0f ) {
					vec3_t oldPos;
					const float frontlerp = 1.0f - backlerp;
					oldPos[0] = oldVerts[v].xyz[0] * invScale;
					oldPos[1] = oldVerts[v].xyz[1] * invScale;
					oldPos[2] = oldVerts[v].xyz[2] * invScale;
					vk_rt_decode_md3_normal( oldVerts[v].normal, normalOld );

					localPos[0] = localPos[0] * frontlerp + oldPos[0] * backlerp;
					localPos[1] = localPos[1] * frontlerp + oldPos[1] * backlerp;
					localPos[2] = localPos[2] * frontlerp + oldPos[2] * backlerp;
					normalLocal[0] = normalNew[0] * frontlerp + normalOld[0] * backlerp;
					normalLocal[1] = normalNew[1] * frontlerp + normalOld[1] * backlerp;
					normalLocal[2] = normalNew[2] * frontlerp + normalOld[2] * backlerp;
					VectorNormalize( normalLocal );
				} else {
					VectorCopy( normalNew, normalLocal );
				}
			}
			vk_rt_transform_point( ent, localPos, worldPos );
			vk_rt_transform_direction( ent, normalLocal, normalWorld );

			uv[0] = texCoords[v * 2 + 0];
			uv[1] = texCoords[v * 2 + 1];

			if ( !vk_rt_cpu_geometry_add_vertex( geometry, worldPos, normalWorld, uv, 0xFFFFFFFFu, materialIndex, NULL ) ) {
				return qfalse;
			}
		}

		triangles = (const int *)( (const byte *)surface + surface->ofsTriangles );
		for ( t = 0; t < surface->numTriangles; t++ ) {
			const int i0 = triangles[t * 3 + 0];
			const int i1 = triangles[t * 3 + 1];
			const int i2 = triangles[t * 3 + 2];
			if ( i0 < 0 || i0 >= surface->numVerts ||
				i1 < 0 || i1 >= surface->numVerts ||
				i2 < 0 || i2 >= surface->numVerts ) {
				continue;
			}
			if ( !vk_rt_cpu_geometry_add_triangle( geometry,
				baseVertex + (uint32_t)i0,
				baseVertex + (uint32_t)i1,
				baseVertex + (uint32_t)i2 ) ) {
				return qfalse;
			}
			validTriangleCount++;
		}

		geometry->sourceTriangleCount += validTriangleCount;
		if ( geometry->materials[ materialIndex ].flags & VK_RT_MATFLAG_MASKED ) {
			geometry->maskedTriangleCount += validTriangleCount;
		}
		geometry->sourceEntityCount++;

		surface = (const md3Surface_t *)( (const byte *)surface + surface->ofsEnd );
	}

	return qtrue;
}

#include "../renderercommon/tr_mdc_ray_geometry.h"
#include "../renderercommon/tr_mds_ray_geometry.h"
#include "../renderercommon/tr_wolfet_ray_geometry.h"
#include "../renderercommon/tr_mohaa_ray_geometry.h"

/* American McGee's Alice & Heavy Metal: F.A.K.K.2 TIKI model extraction. */
static vec4_t *s_rtAliceXyz;
static vec4_t *s_rtAliceNormal;
static vec2_t *s_rtAliceSt;
static glIndex_t *s_rtAliceIndexes;
static uint32_t s_rtAliceScratchVerts, s_rtAliceScratchIndexes;

static void RT_AliceScratchFree( void )
{
	RT_HostFree( s_rtAliceXyz );
	RT_HostFree( s_rtAliceIndexes );
	s_rtAliceXyz = NULL;
	s_rtAliceNormal = NULL;
	s_rtAliceSt = NULL;
	s_rtAliceIndexes = NULL;
	s_rtAliceScratchVerts = s_rtAliceScratchIndexes = 0;
}

static qboolean RT_AliceScratch( uint32_t verts, uint32_t indexes )
{
	uint32_t capacity;
	size_t bytes;
	if ( verts > s_rtAliceScratchVerts ) {
		byte *block;
		if ( !vk_rt_cpu_array_growth( s_rtAliceScratchVerts, verts, 1024u,
			sizeof( vec4_t ) * 2 + sizeof( vec2_t ), "Alice TIKI skinning", &capacity, &bytes ) ) {
			return qfalse;
		}
		block = (byte *)RT_HostAlloc( bytes );
		if ( !block ) {
			return qfalse;
		}
		RT_HostFree( s_rtAliceXyz );
		s_rtAliceXyz = (vec4_t *)block;
		s_rtAliceNormal = (vec4_t *)( block + (size_t)capacity * sizeof( vec4_t ) );
		s_rtAliceSt = (vec2_t *)( block + (size_t)capacity * sizeof( vec4_t ) * 2 );
		s_rtAliceScratchVerts = capacity;
	}
	if ( indexes > s_rtAliceScratchIndexes ) {
		glIndex_t *block;
		if ( !vk_rt_cpu_array_growth( s_rtAliceScratchIndexes, indexes, 3072u,
			sizeof( glIndex_t ), "Alice TIKI skinning", &capacity, &bytes ) ) {
			return qfalse;
		}
		block = (glIndex_t *)RT_HostAlloc( bytes );
		if ( !block ) {
			return qfalse;
		}
		RT_HostFree( s_rtAliceIndexes );
		s_rtAliceIndexes = block;
		s_rtAliceScratchIndexes = capacity;
	}
	return qtrue;
}

static qboolean vk_rt_append_alice_entity_geometry( vkRtCpuGeometry_t *geometry, const trRefEntity_t *ent )
{
	const model_t *model = R_GetModelByHandle( ent->e.hModel );
	trRefEntity_t posed;
	int i;

	if ( !model || model->type != MOD_ALICE_TIKI || !model->aliceModel || !model->aliceSurfaces ) {
		return qtrue;
	}
	posed = *ent;
	if ( !R_AliceTracePose( ent, model, &posed.e.alice ) ) {
		return qtrue;
	}

	for ( i = 0; i < model->numAliceSurfaces; ++i ) {
		const aliceSurface_t *surface = &model->aliceSurfaces[i];
		const shader_t *shader = R_AliceSurfaceShader( &posed, surface, i );
		uint32_t material, base, valid = 0;
		int verts = 0, indexCount = 0, v, t;

		if ( !shader ) {
			continue;
		}
		if ( !RT_AliceScratch( (uint32_t)surface->numVerts, (uint32_t)surface->numIndexes ) ) {
			return qfalse;
		}
		if ( !R_AliceTikiTessellateTraceSurface( &posed, surface, s_rtAliceXyz, s_rtAliceNormal, s_rtAliceSt,
			s_rtAliceIndexes, (int)s_rtAliceScratchVerts, (int)s_rtAliceScratchIndexes, &verts, &indexCount ) ||
			verts <= 0 || indexCount < 3 ) {
			continue;
		}
		if ( !vk_rt_cpu_geometry_find_or_add_material( geometry, shader, &material ) ||
			!vk_rt_cpu_geometry_reserve( geometry, (uint32_t)verts, (uint32_t)indexCount ) ) {
			return qfalse;
		}
		base = geometry->numVertices;
		for ( v = 0; v < verts; ++v ) {
			vec3_t world, worldNormal;
			vk_rt_transform_point( ent, s_rtAliceXyz[v], world );
			vk_rt_transform_direction( ent, s_rtAliceNormal[v], worldNormal );
			if ( !vk_rt_cpu_geometry_add_vertex( geometry, world, worldNormal, s_rtAliceSt[v],
				0xFFFFFFFFu, material, NULL ) ) {
				return qfalse;
			}
		}
		for ( t = 0; t + 2 < indexCount; t += 3 ) {
			const uint32_t i0 = s_rtAliceIndexes[t + 0];
			const uint32_t i1 = s_rtAliceIndexes[t + 1];
			const uint32_t i2 = s_rtAliceIndexes[t + 2];
			if ( i0 >= (uint32_t)verts || i1 >= (uint32_t)verts || i2 >= (uint32_t)verts ) {
				continue;
			}
			if ( !vk_rt_cpu_geometry_add_triangle( geometry, base + i0, base + i1, base + i2 ) ) {
				return qfalse;
			}
			++valid;
		}
		geometry->sourceTriangleCount += valid;
		if ( geometry->materials[material].flags & VK_RT_MATFLAG_MASKED ) {
			geometry->maskedTriangleCount += valid;
		}
		++geometry->sourceEntityCount;
	}
	return qtrue;
}

static void vk_rt_iqm_matrix34_multiply( const float *a, const float *b, float *out )
{
	out[ 0] = a[0] * b[0] + a[1] * b[4] + a[ 2] * b[ 8];
	out[ 1] = a[0] * b[1] + a[1] * b[5] + a[ 2] * b[ 9];
	out[ 2] = a[0] * b[2] + a[1] * b[6] + a[ 2] * b[10];
	out[ 3] = a[0] * b[3] + a[1] * b[7] + a[ 2] * b[11] + a[ 3];
	out[ 4] = a[4] * b[0] + a[5] * b[4] + a[ 6] * b[ 8];
	out[ 5] = a[4] * b[1] + a[5] * b[5] + a[ 6] * b[ 9];
	out[ 6] = a[4] * b[2] + a[5] * b[6] + a[ 6] * b[10];
	out[ 7] = a[4] * b[3] + a[5] * b[7] + a[ 6] * b[11] + a[ 7];
	out[ 8] = a[8] * b[0] + a[9] * b[4] + a[10] * b[ 8];
	out[ 9] = a[8] * b[1] + a[9] * b[5] + a[10] * b[ 9];
	out[10] = a[8] * b[2] + a[9] * b[6] + a[10] * b[10];
	out[11] = a[8] * b[3] + a[9] * b[7] + a[10] * b[11] + a[11];
}

static void vk_rt_iqm_joint_to_matrix( const quat_t rot, const vec3_t scale, const vec3_t trans, float *mat )
{
	float xx = 2.0f * rot[0] * rot[0];
	float yy = 2.0f * rot[1] * rot[1];
	float zz = 2.0f * rot[2] * rot[2];
	float xy = 2.0f * rot[0] * rot[1];
	float xz = 2.0f * rot[0] * rot[2];
	float yz = 2.0f * rot[1] * rot[2];
	float wx = 2.0f * rot[3] * rot[0];
	float wy = 2.0f * rot[3] * rot[1];
	float wz = 2.0f * rot[3] * rot[2];

	mat[ 0] = scale[0] * ( 1.0f - ( yy + zz ) );
	mat[ 1] = scale[0] * ( xy - wz );
	mat[ 2] = scale[0] * ( xz + wy );
	mat[ 3] = trans[0];
	mat[ 4] = scale[1] * ( xy + wz );
	mat[ 5] = scale[1] * ( 1.0f - ( xx + zz ) );
	mat[ 6] = scale[1] * ( yz - wx );
	mat[ 7] = trans[1];
	mat[ 8] = scale[2] * ( xz - wy );
	mat[ 9] = scale[2] * ( yz + wx );
	mat[10] = scale[2] * ( 1.0f - ( xx + yy ) );
	mat[11] = trans[2];
}

static void vk_rt_iqm_quat_slerp( const quat_t from, const quat_t toIn, float fraction, quat_t out )
{
	float angle;
	float cosAngle;
	float sinAngle;
	float backlerp;
	float lerp;
	quat_t to;

	cosAngle = from[0] * toIn[0] + from[1] * toIn[1] + from[2] * toIn[2] + from[3] * toIn[3];
	if ( cosAngle < 0.0f ) {
		cosAngle = -cosAngle;
		to[0] = -toIn[0];
		to[1] = -toIn[1];
		to[2] = -toIn[2];
		to[3] = -toIn[3];
	} else {
		QuatCopy( toIn, to );
	}

	if ( cosAngle < 0.999999f ) {
		angle = acosf( cosAngle );
		sinAngle = sinf( angle );
		backlerp = sinf( ( 1.0f - fraction ) * angle ) / sinAngle;
		lerp = sinf( fraction * angle ) / sinAngle;
	} else {
		backlerp = 1.0f - fraction;
		lerp = fraction;
	}

	out[0] = from[0] * backlerp + to[0] * lerp;
	out[1] = from[1] * backlerp + to[1] * lerp;
	out[2] = from[2] * backlerp + to[2] * lerp;
	out[3] = from[3] * backlerp + to[3] * lerp;
}

static void vk_rt_iqm_compute_pose_mats( const iqmData_t *data, int frame, int oldframe, float backlerp, float *poseMats )
{
	iqmTransform_t relativeJoints[IQM_MAX_JOINTS];
	iqmTransform_t *relativeJoint;
	const iqmTransform_t *pose;
	const iqmTransform_t *oldPose;
	const int *jointParent;
	const float *invBindMat;
	float *poseMat;
	float lerp;
	int i;

	relativeJoint = relativeJoints;

	if ( oldframe == frame ) {
		pose = &data->poses[frame * data->num_poses];
		for ( i = 0; i < data->num_poses; i++, pose++, relativeJoint++ ) {
			VectorCopy( pose->translate, relativeJoint->translate );
			QuatCopy( pose->rotate, relativeJoint->rotate );
			VectorCopy( pose->scale, relativeJoint->scale );
		}
	} else {
		lerp = 1.0f - backlerp;
		pose = &data->poses[frame * data->num_poses];
		oldPose = &data->poses[oldframe * data->num_poses];
		for ( i = 0; i < data->num_poses; i++, oldPose++, pose++, relativeJoint++ ) {
			relativeJoint->translate[0] = oldPose->translate[0] * backlerp + pose->translate[0] * lerp;
			relativeJoint->translate[1] = oldPose->translate[1] * backlerp + pose->translate[1] * lerp;
			relativeJoint->translate[2] = oldPose->translate[2] * backlerp + pose->translate[2] * lerp;

			relativeJoint->scale[0] = oldPose->scale[0] * backlerp + pose->scale[0] * lerp;
			relativeJoint->scale[1] = oldPose->scale[1] * backlerp + pose->scale[1] * lerp;
			relativeJoint->scale[2] = oldPose->scale[2] * backlerp + pose->scale[2] * lerp;

			vk_rt_iqm_quat_slerp( oldPose->rotate, pose->rotate, lerp, relativeJoint->rotate );
		}
	}

	relativeJoint = relativeJoints;
	jointParent = data->jointParents;
	invBindMat = data->invBindJoints;
	poseMat = poseMats;
	for ( i = 0; i < data->num_poses; i++, relativeJoint++, jointParent++, invBindMat += 12, poseMat += 12 ) {
		float mat1[12];
		float mat2[12];

		vk_rt_iqm_joint_to_matrix( relativeJoint->rotate, relativeJoint->scale, relativeJoint->translate, mat1 );

		if ( *jointParent >= 0 && *jointParent < data->num_poses ) {
			vk_rt_iqm_matrix34_multiply( &data->bindJoints[( *jointParent ) * 12], mat1, mat2 );
			vk_rt_iqm_matrix34_multiply( mat2, invBindMat, mat1 );
			vk_rt_iqm_matrix34_multiply( &poseMats[( *jointParent ) * 12], mat1, poseMat );
		} else {
			vk_rt_iqm_matrix34_multiply( mat1, invBindMat, poseMat );
		}
	}
}

static float *s_rtIqmScratch;
static uint32_t s_rtIqmScratchCount;

static qboolean RT_IqmScratch( uint32_t count )
{
	uint32_t capacity;
	size_t bytes;
	float *replacement;
	if ( count <= s_rtIqmScratchCount ) return qtrue;
	if ( !vk_rt_cpu_array_growth( s_rtIqmScratchCount, count, 256u,
		21u * sizeof( float ), "IQM influence scratch", &capacity, &bytes ) ) return qfalse;
	replacement = (float *)RT_HostAlloc( bytes );
	if ( !replacement ) return qfalse;
	RT_HostFree( s_rtIqmScratch );
	s_rtIqmScratch = replacement;
	s_rtIqmScratchCount = capacity;
	return qtrue;
}

static qboolean vk_rt_append_iqm_entity_geometry( vkRtCpuGeometry_t *geometry, const trRefEntity_t *ent )
{
	static const float kIdentity34[12] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	const model_t *model = R_GetModelByHandle( ent->e.hModel );
	const iqmData_t *data;
	float poseMats[IQM_MAX_JOINTS * 12];
	int frame;
	int oldframe;
	float backlerp;
	int skinningMode;
	int s;

	if ( !model || model->type != MOD_IQM ) {
		return qtrue;
	}

	data = (const iqmData_t *)model->modelData;
	if ( !data || data->num_surfaces <= 0 || data->num_poses > IQM_MAX_JOINTS ) {
		return qtrue;
	}

	frame = data->num_frames ? ent->e.frame % data->num_frames : 0;
	oldframe = data->num_frames ? ent->e.oldframe % data->num_frames : 0;
	if ( frame < 0 ) {
		frame += data->num_frames;
	}
	if ( oldframe < 0 ) {
		oldframe += data->num_frames;
	}

	backlerp = Com_Clamp( 0.0f, 1.0f, ent->e.backlerp );
	skinningMode = r_rt_iqm_skinning ? r_rt_iqm_skinning->integer : 1;
	if ( skinningMode <= 0 || data->num_poses <= 0 ) {
		Com_Memset( poseMats, 0, sizeof( poseMats ) );
	} else {
		if ( skinningMode >= 2 ) {
			oldframe = frame;
			backlerp = 0.0f;
		}
		vk_rt_iqm_compute_pose_mats( data, frame, oldframe, backlerp, poseMats );
	}

	for ( s = 0; s < data->num_surfaces; s++ ) {
		const srfIQModel_t *surface = &data->surfaces[s];
		const shader_t *shader = vk_rt_resolve_iqm_shader( ent, surface );
		uint32_t materialIndex = 0;
		uint32_t baseVertex;
		uint32_t surfaceIndexCount;
		uint32_t validTriangleCount = 0;
		float *influenceVtxMat = NULL;
		float *influenceNrmMat = NULL;
		qboolean useSkinning = qfalse;
		int i;

		if ( !vk_rt_cpu_geometry_find_or_add_material( geometry, shader, &materialIndex ) ) {
			return qfalse;
		}

		if ( surface->num_vertexes < 0 || surface->num_triangles < 0 ||
			!vk_rt_checked_u32_multiply( (uint32_t)surface->num_triangles, 3u,
				&surfaceIndexCount ) ) {
			ri.Printf( PRINT_WARNING, "Vulkan RT: refusing malformed IQM geometry\n" );
			return qfalse;
		}
		if ( !vk_rt_cpu_geometry_reserve( geometry, (uint32_t)surface->num_vertexes, surfaceIndexCount ) ) {
			return qfalse;
		}

		if ( skinningMode > 0 && data->num_poses > 0 && data->influences && surface->num_influences > 0 ) {
			useSkinning = qtrue;
			/* Reused across surfaces/frames; allocation failure must not silently
			 * freeze this animated shadow in the model's bind pose. */
			if ( !RT_IqmScratch( (uint32_t)surface->num_influences ) ) return qfalse;
			influenceVtxMat = s_rtIqmScratch;
			influenceNrmMat = s_rtIqmScratch + 12u * s_rtIqmScratchCount;

			for ( i = 0; useSkinning && i < surface->num_influences; i++ ) {
				int influence = surface->first_influence + i;
				float *vtxMat = &influenceVtxMat[12 * i];
				float *nrmMat = &influenceNrmMat[9 * i];
				float blendWeights[4];
				int j;

				if ( data->blendWeightsType == IQM_FLOAT ) {
					blendWeights[0] = data->influenceBlendWeights.f[4 * influence + 0];
					blendWeights[1] = data->influenceBlendWeights.f[4 * influence + 1];
					blendWeights[2] = data->influenceBlendWeights.f[4 * influence + 2];
					blendWeights[3] = data->influenceBlendWeights.f[4 * influence + 3];
				} else {
					blendWeights[0] = (float)data->influenceBlendWeights.b[4 * influence + 0] / 255.0f;
					blendWeights[1] = (float)data->influenceBlendWeights.b[4 * influence + 1] / 255.0f;
					blendWeights[2] = (float)data->influenceBlendWeights.b[4 * influence + 2] / 255.0f;
					blendWeights[3] = (float)data->influenceBlendWeights.b[4 * influence + 3] / 255.0f;
				}

				if ( blendWeights[0] <= 0.0f ) {
					Com_Memcpy( vtxMat, kIdentity34, sizeof( kIdentity34 ) );
				} else {
					const int idx0 = data->influenceBlendIndexes[4 * influence + 0];
					const float *mat0 = ( idx0 < data->num_poses ) ? &poseMats[12 * idx0] : kIdentity34;
					int m;
					for ( m = 0; m < 12; m++ ) {
						vtxMat[m] = blendWeights[0] * mat0[m];
					}

					for ( j = 1; j < 4; j++ ) {
						const int idx = data->influenceBlendIndexes[4 * influence + j];
						const float *matJ;
						if ( blendWeights[j] <= 0.0f ) {
							break;
						}
						matJ = ( idx < data->num_poses ) ? &poseMats[12 * idx] : kIdentity34;
						for ( m = 0; m < 12; m++ ) {
							vtxMat[m] += blendWeights[j] * matJ[m];
						}
					}
				}

				nrmMat[ 0] = vtxMat[ 5] * vtxMat[10] - vtxMat[ 6] * vtxMat[ 9];
				nrmMat[ 1] = vtxMat[ 6] * vtxMat[ 8] - vtxMat[ 4] * vtxMat[10];
				nrmMat[ 2] = vtxMat[ 4] * vtxMat[ 9] - vtxMat[ 5] * vtxMat[ 8];
				nrmMat[ 3] = vtxMat[ 2] * vtxMat[ 9] - vtxMat[ 1] * vtxMat[10];
				nrmMat[ 4] = vtxMat[ 0] * vtxMat[10] - vtxMat[ 2] * vtxMat[ 8];
				nrmMat[ 5] = vtxMat[ 1] * vtxMat[ 8] - vtxMat[ 0] * vtxMat[ 9];
				nrmMat[ 6] = vtxMat[ 1] * vtxMat[ 6] - vtxMat[ 2] * vtxMat[ 5];
				nrmMat[ 7] = vtxMat[ 2] * vtxMat[ 4] - vtxMat[ 0] * vtxMat[ 6];
				nrmMat[ 8] = vtxMat[ 0] * vtxMat[ 5] - vtxMat[ 1] * vtxMat[ 4];
			}
		}

		baseVertex = geometry->numVertices;
		for ( i = 0; i < surface->num_vertexes; i++ ) {
			const int vtx = surface->first_vertex + i;
			const float *xyz = &data->positions[vtx * 3];
			const float *normal = &data->normals[vtx * 3];
			const float *texCoord = &data->texcoords[vtx * 2];
			vec3_t localPos;
			vec3_t localNormal;
			vec3_t worldPos;
			vec3_t worldNormal;
			vec2_t uv;
			uint32_t color = 0xFFFFFFFFu;

			if ( useSkinning ) {
				int influence = data->influences[vtx] - surface->first_influence;
				float *vtxMat;
				float *nrmMat;

				if ( influence < 0 || influence >= surface->num_influences ) {
					influence = 0;
				}

				vtxMat = &influenceVtxMat[12 * influence];
				nrmMat = &influenceNrmMat[9 * influence];

				localPos[0] = vtxMat[0] * xyz[0] + vtxMat[1] * xyz[1] + vtxMat[2] * xyz[2] + vtxMat[3];
				localPos[1] = vtxMat[4] * xyz[0] + vtxMat[5] * xyz[1] + vtxMat[6] * xyz[2] + vtxMat[7];
				localPos[2] = vtxMat[8] * xyz[0] + vtxMat[9] * xyz[1] + vtxMat[10] * xyz[2] + vtxMat[11];

				localNormal[0] = nrmMat[0] * normal[0] + nrmMat[1] * normal[1] + nrmMat[2] * normal[2];
				localNormal[1] = nrmMat[3] * normal[0] + nrmMat[4] * normal[1] + nrmMat[5] * normal[2];
				localNormal[2] = nrmMat[6] * normal[0] + nrmMat[7] * normal[1] + nrmMat[8] * normal[2];
				VectorNormalize( localNormal );
			} else {
				localPos[0] = xyz[0];
				localPos[1] = xyz[1];
				localPos[2] = xyz[2];
				localNormal[0] = normal[0];
				localNormal[1] = normal[1];
				localNormal[2] = normal[2];
			}

			vk_rt_transform_point( ent, localPos, worldPos );
			vk_rt_transform_direction( ent, localNormal, worldNormal );
			uv[0] = texCoord[0];
			uv[1] = texCoord[1];

			if ( data->colors ) {
				color = vk_rt_color_u32_from_bytes( &data->colors[vtx * 4] );
			}

			if ( !vk_rt_cpu_geometry_add_vertex( geometry, worldPos, worldNormal, uv, color, materialIndex, NULL ) ) {
				return qfalse;
			}
		}

		for ( i = 0; i < surface->num_triangles; i++ ) {
			const int *tri = &data->triangles[3 * ( surface->first_triangle + i )];
			int i0 = tri[0] - surface->first_vertex;
			int i1 = tri[1] - surface->first_vertex;
			int i2 = tri[2] - surface->first_vertex;

			if ( i0 < 0 || i0 >= surface->num_vertexes ||
				i1 < 0 || i1 >= surface->num_vertexes ||
				i2 < 0 || i2 >= surface->num_vertexes ) {
				continue;
			}

			if ( !vk_rt_cpu_geometry_add_triangle( geometry,
				baseVertex + (uint32_t)i0,
				baseVertex + (uint32_t)i1,
				baseVertex + (uint32_t)i2 ) ) {
				return qfalse;
			}
			validTriangleCount++;
		}

		geometry->sourceTriangleCount += validTriangleCount;
		if ( geometry->materials[ materialIndex ].flags & VK_RT_MATFLAG_MASKED ) {
			geometry->maskedTriangleCount += validTriangleCount;
		}
		geometry->sourceEntityCount++;
	}

	return qtrue;
}

static qboolean vk_rt_extract_dynamic_model_entity_geometry( vkRtCpuGeometry_t *geometry,
	const trRefEntity_t *ent, uint32_t *outModelCount )
{
	const model_t *model;
	qboolean counted = qfalse;

	if ( !geometry || !ent || ent->e.reType != RT_MODEL || ent->e.hModel <= 0 ) {
		return qtrue;
	}

	model = R_GetModelByHandle( ent->e.hModel );
	if ( !model ) {
		return qtrue;
	}

	switch ( model->type ) {
	case MOD_MDS:
		if ( !vk_rt_append_mds_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_WOLFET_MESH:
		if ( !vk_rt_append_wolfet_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_MOHAA_TIKI:
		if ( !vk_rt_append_mohaa_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_ALICE_TIKI:
		if ( !vk_rt_append_alice_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_MDC:
		if ( !vk_rt_append_mdc_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_MESH:
		if ( !vk_rt_append_md3_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_IQM:
		if ( !vk_rt_append_iqm_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_BRUSH:
		if ( !vk_rt_append_brush_entity_geometry( geometry, ent, model ) ) return qfalse;
		counted = qtrue;
		break;
	case MOD_MDR:
		if ( !vk_rt_append_mdr_entity_geometry( geometry, ent ) ) return qfalse;
		counted = qtrue;
		break;
	default:
		break;
	}

	if ( counted && outModelCount ) {
		*outModelCount += 1u;
	}

	return qtrue;
}

#include "rt_geometry_cache.h"

static qboolean vk_query_rt_device_features(
	VkPhysicalDevice physical_device,
	qboolean queryBufferDeviceAddress,
	qboolean queryDescriptorIndexing,
	qboolean queryAccelerationStructure,
	qboolean queryRayQuery,
	qboolean queryRayTracingPipeline,
	qboolean *bufferDeviceAddress,
	qboolean *descriptorIndexing,
	qboolean *accelerationStructure,
	qboolean *rayQuery,
	qboolean *rayTracingPipeline )
{
	VkPhysicalDeviceFeatures2 features2;
	VkPhysicalDeviceBufferDeviceAddressFeatures bufferDeviceAddressFeatures;
	VkPhysicalDeviceDescriptorIndexingFeatures descriptorIndexingFeatures;
	VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures;
	VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures;
	VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures;
	void **pNextPtr;

	*bufferDeviceAddress = qfalse;
	*descriptorIndexing = qfalse;
	*accelerationStructure = qfalse;
	*rayQuery = qfalse;
	*rayTracingPipeline = qfalse;

	if ( qvkGetPhysicalDeviceFeatures2 == NULL &&
		qvkGetPhysicalDeviceFeatures2KHR == NULL ) {
		return qfalse;
	}

	Com_Memset( &features2, 0, sizeof( features2 ) );
	Com_Memset( &bufferDeviceAddressFeatures, 0, sizeof( bufferDeviceAddressFeatures ) );
	Com_Memset( &descriptorIndexingFeatures, 0, sizeof( descriptorIndexingFeatures ) );
	Com_Memset( &accelerationStructureFeatures, 0, sizeof( accelerationStructureFeatures ) );
	Com_Memset( &rayQueryFeatures, 0, sizeof( rayQueryFeatures ) );
	Com_Memset( &rayTracingPipelineFeatures, 0, sizeof( rayTracingPipelineFeatures ) );

	features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	pNextPtr = (void **)&features2.pNext;

	if ( queryBufferDeviceAddress ) {
		bufferDeviceAddressFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
		*pNextPtr = &bufferDeviceAddressFeatures;
		pNextPtr = (void **)&bufferDeviceAddressFeatures.pNext;
	}
	if ( queryDescriptorIndexing ) {
		descriptorIndexingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
		*pNextPtr = &descriptorIndexingFeatures;
		pNextPtr = (void **)&descriptorIndexingFeatures.pNext;
	}
	if ( queryAccelerationStructure ) {
		accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
		*pNextPtr = &accelerationStructureFeatures;
		pNextPtr = (void **)&accelerationStructureFeatures.pNext;
	}
	if ( queryRayQuery ) {
		rayQueryFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
		*pNextPtr = &rayQueryFeatures;
		pNextPtr = (void **)&rayQueryFeatures.pNext;
	}
	if ( queryRayTracingPipeline ) {
		rayTracingPipelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
		*pNextPtr = &rayTracingPipelineFeatures;
	}

	if ( qvkGetPhysicalDeviceFeatures2 != NULL ) {
		qvkGetPhysicalDeviceFeatures2( physical_device, &features2 );
	} else {
		qvkGetPhysicalDeviceFeatures2KHR( physical_device, &features2 );
	}

	*bufferDeviceAddress = bufferDeviceAddressFeatures.bufferDeviceAddress ? qtrue : qfalse;
	*descriptorIndexing = descriptorIndexingFeatures.shaderSampledImageArrayNonUniformIndexing ? qtrue : qfalse;
	*accelerationStructure = accelerationStructureFeatures.accelerationStructure ? qtrue : qfalse;
	*rayQuery = rayQueryFeatures.rayQuery ? qtrue : qfalse;
	*rayTracingPipeline = rayTracingPipelineFeatures.rayTracingPipeline ? qtrue : qfalse;
	return qtrue;
}

static const char *vk_capability_value( qboolean supported )
{
	return supported ? "yes" : "no";
}

static void vk_report_capabilities( const char *context )
{
	const int reportLevel = vk_caps_report_level();

	if ( reportLevel <= 0 ) {
		return;
	}

	ri.Printf( PRINT_ALL,
		"Vulkan RT capabilities (%s): swapchain=%s debug_markers=%s descriptor_indexing=%s buffer_device_address=%s\n",
		context ? context : "runtime",
		vk_capability_value( vk.caps.swapchain ),
		vk_capability_value( vk.caps.debugMarkers ),
		vk_capability_value( vk.caps.descriptorIndexing ),
		vk_capability_value( vk.caps.bufferDeviceAddress ) );

	if ( reportLevel >= 2 ) {
		ri.Printf( PRINT_ALL,
			"Vulkan RT capabilities (%s): timeline_semaphore=%s memory_model=%s deferred_host_ops=%s dedicated_allocation=%s\n",
			context ? context : "runtime",
			vk_capability_value( vk.caps.timelineSemaphore ),
			vk_capability_value( vk.caps.vulkanMemoryModel ),
			vk_capability_value( vk.caps.deferredHostOperations ),
			vk_capability_value( vk.caps.dedicatedAllocation ) );
		ri.Printf( PRINT_ALL,
			"Vulkan RT capabilities (%s): acceleration_structure=%s ray_query=%s ray_tracing_pipeline=%s\n",
			context ? context : "runtime",
			vk_capability_value( vk.caps.accelerationStructure ),
			vk_capability_value( vk.caps.rayQuery ),
			vk_capability_value( vk.caps.rayTracingPipeline ) );
	}

	ri.Printf( PRINT_ALL, "Vulkan RT capability gate: requested=%s (%d), active=%s (%d), require=%d, backend=%s\n",
		vk_rt_mode_name( vk.caps.requestedRtMode ), vk.caps.requestedRtMode,
		vk_rt_mode_name( vk.caps.activeRtMode ), vk.caps.activeRtMode,
		vk_rt_mode_required() ? 1 : 0, vk_rt_backend_name( vk.caps.rtBackend ) );
}

static qboolean vk_rt_init( void )
{
	if ( vk.rt.initialized ) {
		return qtrue;
	}

	vk_rt_reset_state();

	vk.rt.rt_pipeline_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
	vk.rt.rt_pipeline_props.pNext = &vk.rt.as_props;
	vk.rt.as_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
	vk.rt.as_props.pNext = NULL;

	if ( !qvkGetPhysicalDeviceProperties2 && !qvkGetPhysicalDeviceProperties2KHR ) {
		ri.Printf( PRINT_ERROR,
			"Vulkan RT: vkGetPhysicalDeviceProperties2/core-or-KHR is unavailable\n" );
		return qfalse;
	}

	{
		VkPhysicalDeviceProperties2 props2;
		Com_Memset( &props2, 0, sizeof( props2 ) );
		props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		// the compute backend has no ray-tracing properties to ask for
		props2.pNext = vk_rt_pipeline_enabled() ? &vk.rt.rt_pipeline_props : NULL;
		if ( qvkGetPhysicalDeviceProperties2 ) {
			qvkGetPhysicalDeviceProperties2( vk.physical_device, &props2 );
		} else {
			qvkGetPhysicalDeviceProperties2KHR( vk.physical_device, &props2 );
		}
		vk.rt.gpu_timestamp_period_ns = ( props2.properties.limits.timestampPeriod > 0.0f ) ?
			props2.properties.limits.timestampPeriod : 1.0f;
	}

	vk.rt.initialized = qtrue;
	return qtrue;
}

void vk_rt_invalidate( const char *reason )
{
	if ( !vk.rt.initialized ) {
		return;
	}
	if ( vk_rt_debug_as_stats_level() >= 1 ) {
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT: invalidating RT state (%s)\n", reason ? reason : "unspecified" );
	}
	if ( !vk_rt_wait_for_inflight_frames( reason ? reason : "RT state invalidation" ) ) {
		/* Never retain stale hunk pointers if fence wait fails; drop the scene
		 * and mark the backend failed so it will not dereference freed memory. */
		RT_InvalidateScene();
		RT_MarkDeviceError();
		vk.rt.dispatchValid = qfalse;
		return;
	}
	RT_InvalidateScene();
	vk.rt.dispatchValid = qfalse;
}

void vk_rt_invalidate_shader( const shader_t *shader )
{
	if ( !vk.rt.initialized ) {
		return;
	}
	RT_InvalidateShader( shader );
}

static void vk_rt_shutdown( void )
{
	RT_IhvScratchFree();
	RT_AliceScratchFree();
	if ( !vk.rt.initialized ) {
		return;
	}
	RT_Shutdown();
	vk_rt_reset_state();
}

qboolean vk_rt_primary_view_eligible( void )
{
	static int lastRefusedFrame = -1;
	const qboolean eligible = ( vk_rt_trace_available() &&
		vk.fboActive &&
		!backEnd.screenshotCubeActive &&
		!backEnd.screenshotCubeFrontPending &&
		!( backEnd.refdef.rdflags & ( RDF_NOWORLDMODEL | RDF_HYPERSPACE ) ) &&
		( vk.renderPassIndex == RENDER_PASS_MAIN || vk.renderPassIndex == RENDER_PASS_POST_BLOOM ) &&
		backEnd.viewParms.portalView == PV_NONE &&
		( !RT_TraceUnavailable() || ( r_rt_require && r_rt_require->integer ) ) &&
		!backEnd.refdef.skyboxPortalScene &&
		!backEnd.refdef.rtcw.snooperView &&
		backEnd.viewParms.stereoFrame == STEREO_CENTER &&
		!glConfig.stereoEnabled &&
		backEnd.viewParms.viewportX >= 0 &&
		backEnd.viewParms.viewportY >= 0 &&
		backEnd.viewParms.viewportX + backEnd.viewParms.viewportWidth <= glConfig.vidWidth &&
		backEnd.viewParms.viewportY + backEnd.viewParms.viewportHeight <= glConfig.vidHeight &&
		(int64_t)backEnd.viewParms.viewportWidth * backEnd.viewParms.viewportHeight * 2 >=
			(int64_t)glConfig.vidWidth * glConfig.vidHeight &&
		!( vk.rt.dispatchValid &&
			vk.rt.lastFrameBuilt == (uint32_t)tr.frameCount ) ) ?
			qtrue : qfalse;

	if ( !eligible && vk_rt_trace_available() && !( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) &&
		!backEnd.refdef.skyboxPortalScene && vk_rt_debug_should_log_skip( &lastRefusedFrame ) ) {
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT: view left to raster: fbo=%d rdflags=0x%x renderPass=%d portalView=%d "
			"stereo=%d viewport=%d,%d %dx%d of %dx%d, traced this frame=%d\n",
			vk.fboActive ? 1 : 0, backEnd.refdef.rdflags, (int)vk.renderPassIndex,
			(int)backEnd.viewParms.portalView, (int)backEnd.viewParms.stereoFrame,
			backEnd.viewParms.viewportX, backEnd.viewParms.viewportY,
			backEnd.viewParms.viewportWidth, backEnd.viewParms.viewportHeight,
			glConfig.vidWidth, glConfig.vidHeight,
			( vk.rt.dispatchValid && vk.rt.lastFrameBuilt == (uint32_t)tr.frameCount ) ? 1 : 0 );
	}
	return eligible;
}

qboolean vk_rt_trace_frame( void )
{
	static int lastFboSkipFrame = -1;
	static int lastUiSkipFrame = -1;
	static int lastHyperspaceSkipFrame = -1;
	static int lastNonPrimarySkipFrame = -1;
	if ( r_rt_test_fail_trace && r_rt_test_fail_trace->integer ) return qfalse;

	if ( !vk_rt_trace_available() ) {
		return qfalse;
	}

	if ( !vk.active || !vk.cmd || vk.cmd->command_buffer == VK_NULL_HANDLE ) {
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT: no frame is being recorded\n" );
		return qfalse;
	}

	if ( !vk.rt.initialized && !vk_rt_init() ) {
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT: the path tracer could not be initialised\n" );
		return qfalse;
	}

	if ( !tr.worldMapLoaded || !tr.world ) {
		vk.rt.stats.skipped_dispatches++;
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT: no world is loaded\n" );
		return qfalse;
	}

	if ( !vk.fboActive ) {
		vk.rt.stats.skipped_dispatches++;
		if ( vk_rt_debug_should_log_skip( &lastFboSkipFrame ) ) {
			ri.Printf( PRINT_DEVELOPER, "Vulkan RT: skipping dispatch because r_fbo is disabled\n" );
		}
		return qfalse;
	}

	if ( vk_rt_ui_passthrough_enabled() && ( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) ) {
		vk.rt.stats.skipped_dispatches++;
		if ( vk_rt_debug_should_log_skip( &lastUiSkipFrame ) ) {
			ri.Printf( PRINT_DEVELOPER, "Vulkan RT: skipping dispatch for RDF_NOWORLDMODEL UI/console composition view\n" );
		}
		return qfalse;
	}
	if ( backEnd.refdef.rdflags & RDF_HYPERSPACE ) {
		vk.rt.stats.skipped_dispatches++;
		if ( vk_rt_debug_should_log_skip( &lastHyperspaceSkipFrame ) ) {
			ri.Printf( PRINT_DEVELOPER, "Vulkan RT: skipping dispatch for RDF_HYPERSPACE view\n" );
		}
		return qfalse;
	}

	if ( !vk_rt_primary_view_eligible() ) {
		vk.rt.stats.skipped_dispatches++;
		if ( vk_rt_debug_should_log_skip( &lastNonPrimarySkipFrame ) ) {
			ri.Printf( PRINT_DEVELOPER,
				"Vulkan RT: skipping non-primary/duplicate view (renderPass=%d portalView=%d stereo=%d viewport=%d,%d %dx%d)\n",
				(int)vk.renderPassIndex,
				(int)backEnd.viewParms.portalView,
				(int)backEnd.viewParms.stereoFrame,
				backEnd.viewParms.viewportX,
				backEnd.viewParms.viewportY,
				backEnd.viewParms.viewportWidth,
				backEnd.viewParms.viewportHeight );
		}
		return qfalse;
	}

	return RT_TraceFrame();
}

void vk_rt_frame_event( refFrameEvent_t event, int64_t microseconds )
{
	int policy, slot;

	if ( !vk_rt_trace_available() ) {
		return;
	}
	if ( event < 0 || event >= REF_FRAME_EVENT_COUNT ) {
		return;
	}
	if ( event == REF_FRAME_PREPARE_INPUT ) {
		Com_Memset( s_vkRtLatency.events, 0, sizeof( s_vkRtLatency.events ) );
		s_vkRtLatency.earlyFence = s_vkRtLatency.lateFence = 0.0f;
		s_vkRtLatency.earlyAcquire = s_vkRtLatency.lateAcquire = 0.0f;
		s_vkRtLatency.submitMs = s_vkRtLatency.presentMs = 0.0f;
	}
	s_vkRtLatency.events[event] = microseconds;
	if ( event != REF_FRAME_PREPARE_INPUT || vk.device == VK_NULL_HANDLE ||
		!r_rt_low_latency || !r_rt_low_latency->integer ||
		ri.CL_IsMinimized() ) {
		return;
	}
	policy = r_rt_low_latency->integer;
	vk.cmd = &vk.tess[vk.cmd_index];
	slot = policy == 1 ? s_vkRtLatency.lastSubmittedSlot : (int)vk.cmd_index;
	s_vkRtLatency.preparingInput = qtrue;
	if ( slot >= 0 && slot < NUM_COMMAND_BUFFERS && vk.tess[slot].waitForFence ) {
		const int64_t started = vk_rt_now_microseconds();
		VkResult result = qvkWaitForFences( vk.device, 1, &vk.tess[slot].rendering_finished_fence, VK_TRUE, 10000000000ULL );
		vk_rt_latency_wait( started, qfalse );
		if ( result != VK_SUCCESS ) {
			s_vkRtLatency.preparingInput = qfalse;
			ri.Printf( PRINT_WARNING, "Vulkan RT: pre-input fence wait returned %s\n", vk_result_string( result ) );
			return;
		}
	}
	// Acquisition can block under FIFO presentation even after the GPU has
	// finished. Do it before input too. Fence reset stays in vk_begin_frame;
	// there is no command recording here and no simulation clock adjustment.
	vk_acquire_frame_image();
	s_vkRtLatency.preparingInput = qfalse;
}
