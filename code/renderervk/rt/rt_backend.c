/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.

Path tracer backend

Scene acceleration structures, descriptors, the trace and the composite of
the Vulkan renderer's path tracer (r_rt_mode 1). Included by vk.c, whose
static Vulkan entry points and RT buffer helpers it uses.

Geometry
  The static world is extracted once per map into one vertex/index buffer
  pair. Its triangles are ordered opaque, masked, then special (sky and
  portal), and two BLASes cover them: class WORLD with an opaque and a masked
  geometry, and class WORLD_SPECIAL. Each frame the entities are extracted
  into three classes - the scene's models (DYNAMIC), the first-person weapon
  (WEAPON) and the viewer's own body, which only shadows and reflections see
  (BODY) - and built into per-frame BLASes of the same two-geometry shape.

Tracing backends
  With VK_KHR_ray_tracing_pipeline the instances are acceleration structures
  and rt_main.rgen traces them. Without it, or with r_rt_backend 2, the
  compute backend builds the same instances as BVHs of its own on the CPU
  (rt_bvh.c) - the world's once per map, a frame's dynamic classes with the
  frame - and rt_trace.comp runs the same per-pixel work (rt_path.glsl),
  traversing them (rt_trace_sw.glsl). Both read the same geometry, materials
  and lights.

Filters
  World surfaces compiled with surfaceparm alphashadow or lightfilter (id's
  q3map only knows alphashadow) filter the map's light instead of blocking it.
  They form one more world instance, class WORLD_FILTER, that only filter
  rays test (rt_filter.glsl): a traced one is also in the no-shadow partition,
  where primary and secondary rays see it; a blended one, drawn by raster,
  is in the filter instance alone.

Frames in flight
  Everything a frame's commands read that changes per frame (dynamic
  geometry, BLASes, TLAS, materials, uniforms, descriptor sets) has one copy
  per command buffer. vk_begin_frame waits for a command buffer's fence
  before recording into it again, so its copy is idle when rewritten, and
  every build is recorded into the frame's own command buffer: nothing here
  waits for the GPU during a frame.

Ownership
  The raster renderer draws the traced surfaces first (their colour is
  replaced, their depth kept for the overlay), then the trace runs, the
  composite writes traced pixels over the raster frame, and the overlay pass
  draws everything the trace does not own, plus the fog pass of each traced
  surface inside a fog volume. rt_material.c decides ownership;
  vk_rt_surface_owner applies it to a draw surface for tr_backend.c.
===========================================================================
*/

#define RT_FRAMES NUM_COMMAND_BUFFERS
#include "../../renderercommon/tr_rtcw_fog_gpu.h"
#include "rt_quality.h"
#define RT_DYNAMIC_CLASSES 3	// DYNAMIC, WEAPON, BODY
#define RT_WORLD_INSTANCES 4	// world, no-shadow, special, filter
#define RT_MAX_INSTANCES 8		// TLAS instances: the world's and the dynamic classes
typedef char rtInstancesFit[ ( RT_WORLD_INSTANCES + RT_DYNAMIC_CLASSES <= RT_MAX_INSTANCES ) ? 1 : -1 ];
typedef char rtSwInstancesFit[ ( RT_WORLD_INSTANCES + RT_DYNAMIC_CLASSES <= RT_SW_MAX_INSTANCES ) ? 1 : -1 ];

// The world's triangle partitions, in buffer order: the surfaces the map's
// lights are blocked by, those they pass through (RT_CLASS_WORLD_NOSHADOW),
// each opaque then masked, sky and portal surfaces, and those that filter
// the map's light (RT_CLASS_WORLD_FILTER). A traced filtering surface is in
// a no-shadow partition and the filter partition both.
enum {
	RT_PART_OPAQUE,
	RT_PART_MASKED,
	RT_PART_NOSHADOW_OPAQUE,
	RT_PART_NOSHADOW_MASKED,
	RT_PART_SPECIAL,
	RT_PART_FILTER,
	RT_WORLD_PARTS
};

// World vertex markers (lightmapData[3], extraction only)
#define RT_MARK_NOSHADOW	1		// the map's lights pass through
#define RT_MARK_FILTER		2		// ... filtered

// every renderer image has a slot in the texture table
typedef char rtTextureTableCoversImages[ ( RT_MAX_TEXTURES >= MAX_DRAWIMAGES ) ? 1 : -1 ];
#define RT_TIMING_STAGES 4		// scene build, trace, denoise, composite
#define RT_TIMING_QUERIES ( RT_TIMING_STAGES + 1 )

typedef struct {
	vkRtBuffer_t	buffer;
	void			*mapped;
} rtMappedBuffer_t;

typedef struct {
	vkRtAccelerationStructure_t	as;
	VkDeviceSize	buildScratchSize;
	uint32_t		geometryCount;		// 2: opaque, masked; 1: special
	uint32_t		primCount[2];
	uint32_t		firstPrim[2];		// global primitive index of each geometry
	qboolean		built;
	uint32_t		vertexCount;
	uint32_t		vertexBase;
	VkBuildAccelerationStructureFlagsKHR buildFlags;
	qboolean		anyHitOnly;
	uint32_t		*topology;
	uint32_t		topologyCapacity, topologyCount, updateAge;
} rtBlas_t;

typedef struct {
	VkImage			image;
	VkImageView		view;
	VkFormat		format;
	VkDeviceSize	allocatedBytes;
} rtImage_t;

// The trace's outputs and the denoiser's working images. Pairs alternate:
// normal/depth, info and history by frame, filter images by iteration.
// Noisy trace outputs (diffuse, specular, indirect) alias filter_*[1], and
// the composite output aliases filter_specular[final ^ 1].
typedef enum {
	RT_IMG_REFLECTANCE,		// R32_UINT (RGB9E5 shared exponent)
	RT_IMG_EMISSION,
	RT_IMG_MOTION,			// motion, previous view depth
	RT_IMG_NORMAL_DEPTH,	// and RT_IMG_NORMAL_DEPTH + 1
	RT_IMG_INFO = RT_IMG_NORMAL_DEPTH + 2,
	RT_IMG_HIST_DIFFUSE = RT_IMG_INFO + 2,
	RT_IMG_HIST_SPECULAR = RT_IMG_HIST_DIFFUSE + 2,
	RT_IMG_HIST_MOMENTS = RT_IMG_HIST_SPECULAR + 2,
	RT_IMG_FILTER_DIFFUSE = RT_IMG_HIST_MOMENTS + 2,
	RT_IMG_FILTER_SPECULAR = RT_IMG_FILTER_DIFFUSE + 2,
	RT_IMG_HIST_INDIRECT = RT_IMG_FILTER_SPECULAR + 2,
	RT_IMG_FILTER_INDIRECT = RT_IMG_HIST_INDIRECT + 2,
	RT_IMG_COUNT = RT_IMG_FILTER_INDIRECT + 2
} rtImageId_t;

// Descriptor bindings of the denoiser and composite (rt_denoise_common.glsl)
typedef enum {
	RT_DN_NOISY_DIFFUSE,
	RT_DN_NOISY_SPECULAR,
	RT_DN_REFLECTANCE,
	RT_DN_NORMAL_DEPTH,
	RT_DN_MOTION,
	RT_DN_INFO,
	RT_DN_HIST_DIFFUSE,
	RT_DN_HIST_SPECULAR,
	RT_DN_HIST_MOMENTS,
	RT_DN_FILTER_DIFFUSE,
	RT_DN_FILTER_SPECULAR,
	RT_DN_EMISSION,
	RT_DN_OUTPUT,
	RT_DN_SCENE_COLOR,
	RT_DN_TONE,				// the tone mapper's buffer
	RT_DN_NOISY_INDIRECT,
	RT_DN_HIST_INDIRECT,
	RT_DN_FILTER_INDIRECT,
	RT_DN_FRAME,			// frame uniforms (camera, prev camera, minLight)
	RT_DN_COUNT
} rtDenoiseBinding_t;

typedef struct {
	rtMappedBuffer_t	vertices;
	rtMappedBuffer_t	indices;
	rtMappedBuffer_t	materials;
	rtMappedBuffer_t	stages;
	rtMappedBuffer_t	frame;
	rtMappedBuffer_t	instances;
	rtMappedBuffer_t	lights;			// static lights, then this frame's dlights
	rtMappedBuffer_t	previous;		// dynamic vertices' positions last frame
	uint32_t			lightGeneration;
	qboolean			animatedValid;
	qboolean			animatedEnabled;
	double				animatedTime;
	uint32_t			materialGeneration;
	uint32_t			uploadedMaterials;
	uint32_t			uploadedStages;
	rtBlas_t			blas[RT_DYNAMIC_CLASSES];
	vkRtAccelerationStructure_t tlas;
	VkDeviceSize		tlasScratchSize;
	uint32_t			tlasInstanceCapacity;
	vkRtBuffer_t		scratch;
	// the compute backend: the dynamic classes' BVHs and every instance
	rtMappedBuffer_t	bvhNodes;
	rtMappedBuffer_t	bvhTris;
	uint32_t			swInstanceCount;
	uint32_t			swInstances[RT_SW_MAX_INSTANCES * 2][4];
	VkDescriptorSet		rtSet;
	VkDescriptorSet		denoiseSet;
	int					textureCount;		// tr.numImages the texture array was written for
	uint32_t			textureViews;		// ... and s_vkImageViewChanges
	// cached descriptor bindings so steady-state frames only update changed slots
	qboolean			descValid;
	uint32_t			descResourceGen;
	uint32_t			descColorAttachmentGen;
	VkAccelerationStructureKHR descTlas;
	VkBuffer			descRtBuffers[RT_BINDING_SW_COUNT];
	VkImageView			descRtImages[RT_BINDING_OUT_INDIRECT - RT_BINDING_OUT_COLOR + 1];
	VkBuffer			descDnTone;
	VkBuffer			descDnFrame;
	VkImageView			descDnImages[RT_DN_COUNT][2];
	VkSampler			descDnSceneSampler;
	// the tone mapper's state as this slot's frame left it (rtToneBuffer_t),
	// read when the slot is reused
	rtMappedBuffer_t	tone;
	qboolean			toneWritten;
	qboolean			toneCleared;		// this slot's last frame cleared the tone mapper
	int					tracedFrame;		// tr.frameCount this slot last traced
} rtFrame_t;

// Motion uses profile identities where the module supplies one; ambiguous
// identity-free submissions are never paired merely by proximity.
#include "rt_motion.h"

typedef struct {
	rtMotionEntity_t	*entities;
	uint32_t			numEntities, entityCapacity;
	float				*positions;		// last frame: xyz per vertex
	uint32_t			numPositions, positionCapacity;
} rtMotionFrame_t;

// A compute backend tree: where it starts in its node and triangle buffers
typedef struct {
	uint32_t			nodeOffset;
	uint32_t			triOffset;
	qboolean			valid;
} rtSwTree_t;

typedef struct {
	rtBvh_t bvh;
	uint32_t *indices;
	uint32_t indexCapacity, numIndices, numVertices, primBias;
	uint32_t age;
	float buildCost;
} rtDynamicBvh_t;

typedef struct {
	qboolean			failed;				// a resource could not be created; stay raster
	const world_t		*world;
	// a world whose build failed, tried again after worldRetryDelay ms (at
	// worldRetryTime, ri.Milliseconds), or at once when the map or the
	// settings it is built for change (RT_TraceFrame)
	const world_t		*failedWorld;
	int					worldRetryTime, worldRetryDelay;
	const shader_t		*defaultShader;

	// static world
	vkRtBuffer_t		worldVertices;
	vkRtBuffer_t		worldIndices;
	uint32_t			worldVertexCount;
	uint32_t			worldIndexCount;
	rtBlas_t			worldBlas;
	rtBlas_t			noShadowBlas;	// surfaces the map's lights pass through
	rtBlas_t			specialBlas;
	rtBlas_t			filterBlas;		// surfaces they pass through filtered
	qboolean			worldReady;
	uint32_t			worldTriangles[RT_WORLD_PARTS];
	uint32_t			skyImages[2][4];	// the world sky's farbox, cloud layer and flags
	vkRtBuffer_t		lightGrid;
	vkRtBuffer_t		lightIndices;
	vkRtBuffer_t		primitiveLights;	// per world triangle: the light it emits as, ~0 for none
	// the compute backend's world: a tree per world instance (world,
	// no-shadow, special, filter), and the builder's arrays, kept between
	// frames
	vkRtBuffer_t		worldBvhNodes;
	vkRtBuffer_t		worldBvhTris;
	rtSwTree_t			worldTrees[RT_WORLD_INSTANCES];
	rtBvh_t				bvh;
	rtDynamicBvh_t		dynamicBvh[RT_DYNAMIC_CLASSES];
	uint32_t			bvhBuilds, bvhRefits;
	uint32_t			blasBuilds, blasUpdates;

	rtFrame_t			frames[RT_FRAMES];

	// trace-resolution images pooled into 1..4 device-local allocations
	rtImage_t			images[RT_IMG_COUNT];
	VkDeviceMemory		imagePools[4];
	uint32_t			imagePoolCount;
	VkDeviceSize		imagePoolBytes;
	uint32_t			traceWidth, traceHeight;
	uint32_t			outputWidth, outputHeight;
	uint32_t			parity;				// which normal/depth, info and history set is current
	qboolean			historyValid;
	int64_t				temporalTimeUs;		// wall clock (microseconds) of the previous traced frame
	int					lastTracedFrame;	// tr.frameCount of the previous traced frame
	int					indirectDivisor, budgetDivisor, budgetMinimum, budgetCooldown;
	uint32_t			traceGroupDivisor;	// RT_TraceGroupDivisor, this frame's
	qboolean			budgetSample;
	rtFrameStats_t		gpuFrameStats;

	VkDescriptorPool		pool;
	VkDescriptorSetLayout	rtSetLayout;
	VkDescriptorSetLayout	denoiseSetLayout;
	VkPipelineLayout		rtPipelineLayout;
	VkPipelineLayout		denoisePipelineLayout;
	VkPipeline				rtPipeline;
	VkPipeline				temporalPipeline;
	VkPipeline				atrousPipeline;
	VkPipeline				compositePipeline;
	VkPipeline				tonemapPipeline;
	VkSampler				sceneColorSampler;
	uint32_t				resourceGeneration;
	vkRtBuffer_t			sbt;
	VkStridedDeviceAddressRegionKHR sbtRaygen, sbtMiss, sbtHit, sbtCallable;

	// a small buffer bound where a frame has nothing (no lights yet)
	vkRtBuffer_t			dummy;

	// the tone mapper's histogram, curve and adapted luminance
	// (rtToneBuffer_t), cleared before its first use and after a new world;
	// when it last fitted a curve (microseconds), for the adaptation
	vkRtBuffer_t			tone;
	qboolean				toneClear;
	qboolean				toneActive;
	int64_t					toneTimeUs;
	// the last state read back: the metered log2 luminance and the curve
	float					toneMeteredLog;
	float					toneCurve[RT_TONE_BINS];
	qboolean				toneRead;

	// per-frame CPU scratch geometry, kept between frames
	vkRtCpuGeometry_t		dynamic[RT_DYNAMIC_CLASSES];
	// this frame's dynamic entities as extracted, and last frame's
	rtMotionFrame_t			motion[2];
	uint32_t				*partition;
	byte					*partitionCodes;	// a triangle's partition, in the same block
	uint32_t				partitionCapacity;
	uint32_t				dynamicTriangles[RT_DYNAMIC_CLASSES][2];

	// previous camera for reprojection
	qboolean				hasPrevCamera;
	float					prevOrigin[4], prevForward[4], prevRight[4], prevUp[4];

	// still-frame accumulation
	uint32_t				accumulated;
	double					accumulateTime;
	int						settingsCount;	// RT_TraceSettingsCount
	// what this frame and the last traced of the models and dynamic lights
	// (RT_ExtractDynamic, RT_UploadLights)
	uint32_t				sceneHash, prevSceneHash;
	uint32_t				numDlights;
	uint32_t				numAdditiveLights;	// of them, RT_LIGHT_ADDITIVE ones
	uint32_t				numMaterialLights;	// RTCW light materials after the dynamic lights

	qboolean				loggedActive;
	uint32_t				loggedFailures;	// RT_FrameFailed reasons already reported

	// GPU timestamps: scene build, trace, denoise, composite, per frame slot
	VkQueryPool				timingPool;
	qboolean				timingWritten[RT_FRAMES];
	float					gpuMs[RT_TIMING_STAGES];	// smoothed
	float					cpuMs;						// smoothed extraction and upload
	// of it, smoothed: the models' extraction, the scene's upload and
	// BVHs or acceleration structure builds, and the rest
	float					cpuStageMs[3];
	int						timingReports;
} rtBackend_t;

static rtBackend_t s_rt;

// The world is to be built at the next chance (RT_TraceFrame).
static void RT_RetryWorld( void )
{
	s_rt.failedWorld = NULL;
	s_rt.worldRetryDelay = 0;
}

// This map's world failed to build, and its next try is still to come.
static qboolean RT_WorldRetryPending( void )
{
	return ( s_rt.failedWorld && s_rt.failedWorld == tr.world &&
		ri.Milliseconds() - s_rt.worldRetryTime < 0 ) ? qtrue : qfalse;
}

static const uint32_t s_rtDynamicClass[RT_DYNAMIC_CLASSES] = {
	RT_CLASS_DYNAMIC, RT_CLASS_WEAPON, RT_CLASS_BODY
};
static const uint32_t s_rtDynamicMask[RT_DYNAMIC_CLASSES] = {
	RT_MASK_DYNAMIC, RT_MASK_WEAPON, RT_MASK_BODY
};

// The compute backend (r_rt_backend) traces BVHs of its own in place of
// acceleration structures
static qboolean RT_Compute( void )
{
	return ( vk.caps.rtBackend == VK_RT_BACKEND_COMPUTE ) ? qtrue : qfalse;
}

// The pipeline stage the trace runs in
static VkPipelineStageFlags RT_TraceStage( void )
{
	return RT_Compute() ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
}

/*
====================================================================

Buffers and images

====================================================================
*/

static void RT_DestroyMapped( rtMappedBuffer_t *buffer )
{
	if ( buffer->mapped && buffer->buffer.memory != VK_NULL_HANDLE ) {
		qvkUnmapMemory( vk.device, buffer->buffer.memory );
	}
	buffer->mapped = NULL;
	vk_rt_destroy_buffer( &buffer->buffer );
	s_rt.resourceGeneration++;
}

// Host-visible, coherent and persistently mapped; grows to minSize. With
// deviceLocal, in memory the GPU reads locally where the device offers it.
static qboolean RT_EnsureMapped( rtMappedBuffer_t *buffer, VkDeviceSize minSize, VkBufferUsageFlags usage,
	qboolean deviceAddress, qboolean deviceLocal, const char *name )
{
	VkDeviceSize size;
	VkResult result;

	if ( minSize == 0 ) {
		minSize = 256;
	}
	if ( buffer->buffer.buffer != VK_NULL_HANDLE && buffer->buffer.capacity >= minSize ) {
		return qtrue;
	}
	size = buffer->buffer.capacity ? buffer->buffer.capacity : 4096;
	while ( size < minSize ) {
		if ( size > ( (VkDeviceSize)-1 ) / 2 ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: '%s' cannot grow to %llu bytes\n", name, (unsigned long long)minSize );
			return qfalse;
		}
		size *= 2;
	}
	RT_DestroyMapped( buffer );
	if ( !vk_rt_create_buffer_ex( size, usage,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			deviceLocal && ( !r_rt_device_local || r_rt_device_local->integer ) ?
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0, deviceAddress, name, &buffer->buffer ) ) {
		return qfalse;
	}
	result = qvkMapMemory( vk.device, buffer->buffer.memory, 0, VK_WHOLE_SIZE, 0, &buffer->mapped );
	if ( result != VK_SUCCESS || !buffer->mapped ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to map '%s': %s\n", name, vk_result_string( result ) );
		buffer->mapped = NULL;
		vk_rt_destroy_buffer( &buffer->buffer );
		return qfalse;
	}
	return qtrue;
}

/*
A device-local buffer holding bytes of data, copied through a staging
buffer; the copy's barrier makes it visible to every later command.
*/
static qboolean RT_CreateStatic( vkRtBuffer_t *buffer, const void *data, size_t bytes, VkBufferUsageFlags usage,
	qboolean deviceAddress, const char *name )
{
	vkRtBuffer_t staging;
	VkBufferCopy region;
	VkMemoryBarrier barrier;
	VkCommandBuffer cmd;
	qboolean ok;

	if ( !vk_rt_create_buffer( (VkDeviceSize)bytes, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, deviceAddress, name, buffer ) ) {
		return qfalse;
	}
	if ( !vk_rt_create_buffer( (VkDeviceSize)bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, qfalse, "rt staging", &staging ) ) {
		vk_rt_destroy_buffer( buffer );
		return qfalse;
	}
	if ( !vk_rt_upload_buffer_data( &staging, data, bytes ) ) {
		vk_rt_destroy_buffer( &staging );
		vk_rt_destroy_buffer( buffer );
		return qfalse;
	}
	cmd = begin_command_buffer();
	Com_Memset( &region, 0, sizeof( region ) );
	region.size = (VkDeviceSize)bytes;
	qvkCmdCopyBuffer( cmd, staging.buffer, buffer->buffer, 1, &region );
	Com_Memset( &barrier, 0, sizeof( barrier ) );
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
	qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		0, 1, &barrier, 0, NULL, 0, NULL );
	ok = end_command_buffer_soft( cmd, __func__ );
	vk_rt_destroy_buffer( &staging );
	if ( !ok ) {
		vk_rt_destroy_buffer( buffer );
	}
	return ok;
}

static void RT_DestroyImage( rtImage_t *image )
{
	if ( image->view != VK_NULL_HANDLE ) {
		qvkDestroyImageView( vk.device, image->view, NULL );
	}
	if ( image->image != VK_NULL_HANDLE ) {
		qvkDestroyImage( vk.device, image->image, NULL );
	}
	Com_Memset( image, 0, sizeof( *image ) );
}

static const struct {
	VkFormat	format;
	const char	*name;
} s_rtImageInfo[RT_IMG_COUNT] = {
	{ VK_FORMAT_R32_UINT, "rt reflectance" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt emission" },
	{ VK_FORMAT_R32G32_UINT, "rt motion" },
	{ VK_FORMAT_R32G32_UINT, "rt normal depth 0" },
	{ VK_FORMAT_R32G32_UINT, "rt normal depth 1" },
	{ VK_FORMAT_R32_UINT, "rt info 0" },
	{ VK_FORMAT_R32_UINT, "rt info 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history diffuse 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history diffuse 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history specular 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history specular 1" },
	{ VK_FORMAT_R16G16_SFLOAT, "rt history moments 0" },
	{ VK_FORMAT_R16G16_SFLOAT, "rt history moments 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter diffuse 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter diffuse 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter specular 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter specular 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history indirect 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt history indirect 1" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter indirect 0" },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, "rt filter indirect 1" },
};

static void RT_DestroyImages( void )
{
	uint32_t i;
	for ( i = 0; i < RT_IMG_COUNT; i++ ) {
		RT_DestroyImage( &s_rt.images[i] );
	}
	for ( i = 0; i < s_rt.imagePoolCount; i++ ) {
		if ( s_rt.imagePools[i] != VK_NULL_HANDLE ) {
			qvkFreeMemory( vk.device, s_rt.imagePools[i], NULL );
			s_rt.imagePools[i] = VK_NULL_HANDLE;
		}
	}
	s_rt.imagePoolCount = 0;
	s_rt.imagePoolBytes = 0;
	s_rt.traceWidth = s_rt.traceHeight = 0;
	s_rt.outputWidth = s_rt.outputHeight = 0;
	s_rt.historyValid = qfalse;
	s_rt.resourceGeneration++;
	for ( i = 0; i < RT_FRAMES; i++ ) {
		s_rt.frames[i].descValid = qfalse;
	}
}

/*
The traced view's rectangle in the scene colour, in render pixels from its
top-left corner: the raster passes' viewport (get_viewport_rect), kept inside
the image. A game may inset its main view (Enemy Territory's is one pixel in
from each edge); the trace covers the view and the composite lands on it.
*/
static void RT_ViewRect( VkRect2D *rect )
{
	int32_t x, y, width, height;

	get_viewport_rect( rect );
	x = MIN( MAX( rect->offset.x, 0 ), MAX( (int32_t)vk.renderWidth - 1, 0 ) );
	y = MIN( MAX( rect->offset.y, 0 ), MAX( (int32_t)vk.renderHeight - 1, 0 ) );
	width = MIN( (int32_t)rect->extent.width, (int32_t)vk.renderWidth - x );
	height = MIN( (int32_t)rect->extent.height, (int32_t)vk.renderHeight - y );
	rect->offset.x = x;
	rect->offset.y = y;
	rect->extent.width = (uint32_t)MAX( 1, width );
	rect->extent.height = (uint32_t)MAX( 1, height );
}

static qboolean RT_EnsureImages( uint32_t width, uint32_t height )
{
	VkImageMemoryBarrier barriers[RT_IMG_COUNT];
	VkDeviceSize offsets[RT_IMG_COUNT];
	uint32_t poolForImage[RT_IMG_COUNT];
	uint32_t poolTypes[4];
	VkDeviceSize poolSizes[4];
	uint32_t numPools = 0;
	VkCommandBuffer cmd;
	uint32_t i, p;

	if ( s_rt.traceWidth == width && s_rt.traceHeight == height &&
		s_rt.outputWidth == width && s_rt.outputHeight == height &&
		s_rt.images[0].image != VK_NULL_HANDLE ) {
		return qtrue;
	}
	if ( s_rt.images[0].image != VK_NULL_HANDLE && !vk_rt_wait_for_inflight_frames( "RT image resize" ) ) {
		return qfalse;
	}
	RT_DestroyImages();

	// Create all VkImage objects and pack their sub-allocations by memory type
	// into 1..4 pooled device-local VkDeviceMemory blocks.
	for ( i = 0; i < RT_IMG_COUNT; i++ ) {
		VkImageCreateInfo imageInfo;
		VkMemoryRequirements req;
		VkDeviceSize align;
		uint32_t memType;
		VkResult result;
		const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT |
			( ( i == RT_IMG_FILTER_SPECULAR || i == RT_IMG_FILTER_SPECULAR + 1 ) ?
				VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0 );

		Com_Memset( &imageInfo, 0, sizeof( imageInfo ) );
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.format = s_rtImageInfo[i].format;
		imageInfo.extent.width = width;
		imageInfo.extent.height = height;
		imageInfo.extent.depth = 1;
		imageInfo.mipLevels = 1;
		imageInfo.arrayLayers = 1;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.usage = usage;
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		result = qvkCreateImage( vk.device, &imageInfo, NULL, &s_rt.images[i].image );
		if ( result != VK_SUCCESS ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create image '%s': %s\n",
				s_rtImageInfo[i].name, vk_result_string( result ) );
			RT_DestroyImages();
			return qfalse;
		}
		qvkGetImageMemoryRequirements( vk.device, s_rt.images[i].image, &req );
		memType = find_memory_type2( req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL );
		if ( memType == ~0U ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: no device-local memory type for image '%s'\n", s_rtImageInfo[i].name );
			RT_DestroyImages();
			return qfalse;
		}
		for ( p = 0; p < numPools && poolTypes[p] != memType; p++ ) {
		}
		if ( p == numPools ) {
			if ( numPools >= ARRAY_LEN( poolTypes ) ) {
				ri.Printf( PRINT_ERROR, "Vulkan RT: too many distinct image memory types\n" );
				RT_DestroyImages();
				return qfalse;
			}
			poolTypes[numPools] = memType;
			poolSizes[numPools] = 0;
			numPools++;
		}
		align = MAX( req.alignment, (VkDeviceSize)1 );
		offsets[i] = ( poolSizes[p] + align - 1 ) & ~( align - 1 );
		poolSizes[p] = offsets[i] + req.size;
		poolForImage[i] = p;
		s_rt.images[i].format = s_rtImageInfo[i].format;
		s_rt.images[i].allocatedBytes = req.size;
	}

	s_rt.imagePoolBytes = 0;
	for ( p = 0; p < numPools; p++ ) {
		VkMemoryAllocateInfo allocInfo;
		VkResult result;
		Com_Memset( &allocInfo, 0, sizeof( allocInfo ) );
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = poolSizes[p];
		allocInfo.memoryTypeIndex = poolTypes[p];
		result = qvkAllocateMemory( vk.device, &allocInfo, NULL, &s_rt.imagePools[p] );
		if ( result != VK_SUCCESS ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to allocate image memory pool %u (%.2f MiB): %s\n",
				p, (double)poolSizes[p] / ( 1024.0 * 1024.0 ), vk_result_string( result ) );
			RT_DestroyImages();
			return qfalse;
		}
		s_rt.imagePoolCount = p + 1;
		s_rt.imagePoolBytes += poolSizes[p];
	}

	for ( i = 0; i < RT_IMG_COUNT; i++ ) {
		VkImageViewCreateInfo viewInfo;
		VkResult result = qvkBindImageMemory( vk.device, s_rt.images[i].image,
			s_rt.imagePools[poolForImage[i]], offsets[i] );
		if ( result != VK_SUCCESS ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to bind image '%s': %s\n",
				s_rtImageInfo[i].name, vk_result_string( result ) );
			RT_DestroyImages();
			return qfalse;
		}
		Com_Memset( &viewInfo, 0, sizeof( viewInfo ) );
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = s_rt.images[i].image;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = s_rt.images[i].format;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		viewInfo.subresourceRange.levelCount = 1;
		viewInfo.subresourceRange.layerCount = 1;
		result = qvkCreateImageView( vk.device, &viewInfo, NULL, &s_rt.images[i].view );
		if ( result != VK_SUCCESS ) {
			RT_DestroyImages();
			return qfalse;
		}
		SET_OBJECT_NAME( s_rt.images[i].image, s_rtImageInfo[i].name, VK_DEBUG_REPORT_OBJECT_TYPE_IMAGE_EXT );
	}

	Com_Memset( barriers, 0, sizeof( barriers ) );
	for ( i = 0; i < RT_IMG_COUNT; i++ ) {
		barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
		barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barriers[i].image = s_rt.images[i].image;
		barriers[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barriers[i].subresourceRange.levelCount = 1;
		barriers[i].subresourceRange.layerCount = 1;
		barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	}
	cmd = begin_command_buffer();
	qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		0, 0, NULL, 0, NULL, RT_IMG_COUNT, barriers );
	if ( !end_command_buffer_soft( cmd, __func__ ) ) {
		RT_DestroyImages();
		return qfalse;
	}

	s_rt.traceWidth = s_rt.outputWidth = width;
	s_rt.traceHeight = s_rt.outputHeight = height;
	ri.Printf( PRINT_ALL, "Vulkan RT images: %ux%u, %u images in %u pool(s), %.2f MiB allocated\n",
		width, height, (uint32_t)RT_IMG_COUNT, s_rt.imagePoolCount,
		(double)s_rt.imagePoolBytes / ( 1024.0 * 1024.0 ) );
	s_rt.hasPrevCamera = qfalse;
	s_rt.historyValid = qfalse;
	return qtrue;
}

/*
====================================================================

Geometry

====================================================================
*/

static void RT_ResetCpuGeometry( vkRtCpuGeometry_t *geometry )
{
	geometry->numVertices = 0;
	geometry->numIndices = 0;
	geometry->numMaterials = 0;
	geometry->sourceTriangleCount = 0;
	geometry->degenerateTriangleCount = 0;
	geometry->maskedTriangleCount = 0;
	geometry->anyHitTriangleCount = 0;
	geometry->sourceEntityCount = 0;
	geometry->sourceEffectCount = 0;
}

// Per-geometry material slots to global materials, from firstVertex on.
static void RT_RemapMaterials( vkRtCpuGeometry_t *geometry, uint32_t firstVertex )
{
	uint32_t localMap[256];
	uint32_t defaultMaterial = 0u;
	qboolean hasDefault = qfalse;
	const uint32_t numMaterials = geometry->numMaterials;
	uint32_t i;

	if ( numMaterials <= ARRAY_LEN( localMap ) ) {
		for ( i = 0; i < numMaterials; i++ ) {
			localMap[i] = RT_MaterialIndexForShader( geometry->materialShaders[i] );
		}
		for ( i = firstVertex; i < geometry->numVertices; i++ ) {
			vkRtPackedVertex_t *v = &geometry->vertices[i];
			const uint32_t slot = v->materialIndex;
			if ( slot < numMaterials ) {
				v->materialIndex = localMap[slot];
			} else {
				if ( !hasDefault ) {
					defaultMaterial = RT_MaterialIndexForShader( tr.defaultShader );
					hasDefault = qtrue;
				}
				v->materialIndex = defaultMaterial;
			}
		}
	} else {
		for ( i = firstVertex; i < geometry->numVertices; i++ ) {
			vkRtPackedVertex_t *v = &geometry->vertices[i];
			const shader_t *shader = ( v->materialIndex < numMaterials ) ?
				geometry->materialShaders[ v->materialIndex ] : tr.defaultShader;
			v->materialIndex = RT_MaterialIndexForShader( shader );
		}
	}
	geometry->numMaterials = 0;
}

static qboolean RT_EnsurePartitionScratch( uint32_t count )
{
	// Each triangle takes an index and a one-byte code, and the allocation
	// is an int: keep the whole size representable.
	if ( count > (uint32_t)INT_MAX / ( sizeof( uint32_t ) + 1u ) ) {
		return qfalse;
	}
	if ( count <= s_rt.partitionCapacity ) {
		return qtrue;
	}
	if ( s_rt.partition ) {
		RT_HostFree( s_rt.partition );
	}
	s_rt.partitionCapacity = MAX( count, 4096u );
	s_rt.partition = (uint32_t *)RT_HostAlloc( (int)( s_rt.partitionCapacity * ( sizeof( uint32_t ) + 1u ) ) );
	if ( !s_rt.partition ) {
		s_rt.partitionCapacity = 0;
		s_rt.partitionCodes = NULL;
		return qfalse;
	}
	s_rt.partitionCodes = (byte *)( s_rt.partition + s_rt.partitionCapacity );
	return qtrue;
}

/*
Reorder a geometry's triangles into the partitions by material owner and the
world's markers, dropping degenerate triangles and those the trace neither
owns nor filters light with. Special (sky, portal) and filter triangles are
world only; a traced filtering triangle is written to its no-shadow
partition and to the filter partition. Each triangle is judged once and the
partitions are then written in order, each in the triangles' own order (a
stable counting sort): the frame's moving models pass through here every
frame.
*/
#define RT_PART_CODE_FILTER	0x08u	// also written to the filter partition

static qboolean RT_PartitionTriangles( vkRtCpuGeometry_t *geometry, qboolean world, uint32_t counts[RT_WORLD_PARTS] )
{
	uint32_t start[RT_WORLD_PARTS];
	uint32_t write = 0;
	uint32_t i, t, part;

	Com_Memset( counts, 0, RT_WORLD_PARTS * sizeof( counts[0] ) );
	if ( geometry->numIndices < 3 ) {
		geometry->numIndices = 0;
		return qtrue;
	}
	if ( !RT_EnsurePartitionScratch( geometry->numIndices * ( world ? 2u : 1u ) ) ) {
		return qfalse;
	}

	for ( i = 0, t = 0; i + 2 < geometry->numIndices; i += 3, t++ ) {
		const uint32_t i0 = geometry->indices[i + 0];
		const uint32_t i1 = geometry->indices[i + 1];
		const uint32_t i2 = geometry->indices[i + 2];
		uint32_t material, marker;
		rtOwner_t owner;
		uint32_t bucket = RT_WORLD_PARTS;

		s_rt.partitionCodes[t] = (byte)RT_WORLD_PARTS;
		if ( i0 >= geometry->numVertices || i1 >= geometry->numVertices || i2 >= geometry->numVertices ||
			i0 == i1 || i1 == i2 || i0 == i2 ) {
			continue;
		}
		material = geometry->vertices[i0].materialIndex;
		owner = RT_MaterialOwner( material );
		// RT_ExtractWorld marks what the map's lights pass through, or
		// pass through filtered
		marker = world ? (uint32_t)( geometry->vertices[i0].lightmapData[3] + 0.5f ) : 0u;
		if ( owner == RT_OWNER_TRACED ) {
			// An entity's no-shadow policy needs any-hit on shadow rays,
			// even when its material is otherwise opaque.
			bucket = ( RT_MaterialMasked( material ) || ( !world && geometry->vertices[i0].normal[3] < 0.0f ) ) ?
				RT_PART_MASKED : RT_PART_OPAQUE;
			if ( marker & ( RT_MARK_NOSHADOW | RT_MARK_FILTER ) ) {
				bucket += RT_PART_NOSHADOW_OPAQUE;
			}
		} else if ( owner == RT_OWNER_BASE_RASTER && world ) {
			bucket = RT_PART_SPECIAL;
			marker = 0;
		}
		if ( bucket < RT_WORLD_PARTS ) {
			counts[bucket]++;
		}
		// a filtering triangle goes to the filter partition too, traced or not
		if ( marker & RT_MARK_FILTER ) {
			counts[RT_PART_FILTER]++;
			bucket |= RT_PART_CODE_FILTER;
		}
		s_rt.partitionCodes[t] = (byte)bucket;
	}
	for ( part = 0; part < RT_WORLD_PARTS; part++ ) {
		start[part] = write;
		write += counts[part] * 3u;
	}
	for ( i = 0, t = 0; i + 2 < geometry->numIndices; i += 3, t++ ) {
		const uint32_t code = s_rt.partitionCodes[t];
		const uint32_t bucket = code & ~RT_PART_CODE_FILTER;
		const uint32_t i0 = geometry->indices[i + 0];
		const uint32_t i1 = geometry->indices[i + 1];
		const uint32_t i2 = geometry->indices[i + 2];
		if ( bucket < RT_WORLD_PARTS ) {
			uint32_t *dst = s_rt.partition + start[bucket];
			dst[0] = i0;
			dst[1] = i1;
			dst[2] = i2;
			start[bucket] += 3;
		}
		if ( code & RT_PART_CODE_FILTER ) {
			uint32_t *dst = s_rt.partition + start[RT_PART_FILTER];
			dst[0] = i0;
			dst[1] = i1;
			dst[2] = i2;
			start[RT_PART_FILTER] += 3;
		}
	}
	if ( write > geometry->numIndices &&
		!vk_rt_cpu_geometry_reserve( geometry, 0, write - geometry->numIndices ) ) {
		return qfalse;
	}
	Com_Memcpy( geometry->indices, s_rt.partition, write * sizeof( uint32_t ) );
	geometry->numIndices = write;
	return qtrue;
}

// The skybox faces (tr_sky.c's rt bk lf ft up dn order), the first cloud
// layer and whether the sky is itself a q3map surface light.
static void RT_RecordSky( const shader_t *sky )
{
	int face;

	sky = RT_ResolveShader( sky );
	Com_Memset( s_rt.skyImages, 0xff, sizeof( s_rt.skyImages ) );
	s_rt.skyImages[1][3] = 0;
	for ( face = 0; face < 6; face++ ) {
		const int32_t index = RT_ImageIndex( sky->sky.outerbox[face] );
		s_rt.skyImages[face >> 2][face & 3] = index >= 0 ? (uint32_t)index : RT_NO_IMAGE;
	}
	if ( sky->sky.outerbox[0] && s_rt.skyImages[0][0] != RT_NO_IMAGE ) {
		s_rt.skyImages[1][3] |= RT_SKY_BOX;
	}
	if ( sky->rtNumStages > 0 && sky->rtStages ) {
		const int32_t index = RT_ImageIndex( sky->rtStages[0].images[0] );
		if ( index >= 0 ) {
			s_rt.skyImages[1][2] = (uint32_t)index;
			s_rt.skyImages[1][3] |= RT_SKY_CLOUDS;
		}
	}
	if ( sky->surfaceLightValid && sky->surfaceLight > 0.0f ) {
		s_rt.skyImages[1][3] |= RT_SKY_LIGHTS;
	}
}

// One surface of the static world into its geometry; qfalse when the
// geometry could not grow
static qboolean RT_ExtractWorldSurface( vkRtCpuGeometry_t *geometry, const msurface_t *surface, int filterFlags )
{
	const shader_t *shader = surface->shader ? surface->shader : tr.defaultShader;
	const uint32_t material = RT_MaterialIndexForShader( shader );
	const rtOwner_t owner = RT_MaterialOwner( material );
	const qboolean filters = ( shader->rtCompiledFilter & filterFlags ) && !RT_ShaderIsSky( shader );
	uint32_t firstVertex;
	uint32_t marker = 0;
	qboolean ok = qtrue;

	if ( shader->isSky && !( s_rt.skyImages[1][3] & ( RT_SKY_BOX | RT_SKY_CLOUDS ) ) ) {
		RT_RecordSky( shader );
	}
	// a blended surface stays raster, but a filtering one still shadows
	if ( owner == RT_OWNER_RASTER && !filters ) {
		return qtrue;
	}
	firstVertex = geometry->numVertices;
	switch ( *surface->data ) {
	case SF_FACE:
		ok = vk_rt_append_surface_face_geometry( geometry, (const srfSurfaceFace_t *)surface->data, shader, 0 );
		break;
	case SF_GRID:
		ok = vk_rt_append_surface_grid_geometry( geometry, (const srfGridMesh_t *)surface->data, shader, 0 );
		break;
	case SF_TRIANGLES:
		ok = vk_rt_append_surface_triangles_geometry( geometry, (const srfTriangles_t *)surface->data, shader, 0 );
		break;
	default:
		break;
	}
	if ( !ok ) {
		return qfalse;
	}
	// the compilers cast no shadows from translucent surfaces that do
	// not filter, nor from patches unless run with -patchshadows
	// (r_rt_patch_shadows); a filtering surface filters instead
	if ( filters ) {
		marker = RT_MARK_FILTER;
	} else if ( shader->rtCompiledTranslucent ||
		( *surface->data == SF_GRID && r_rt_patch_shadows && !r_rt_patch_shadows->integer ) ) {
		marker = RT_MARK_NOSHADOW;
	}
	if ( marker ) {
		uint32_t v;
		for ( v = firstVertex; v < geometry->numVertices; v++ ) {
			geometry->vertices[v].lightmapData[3] = (float)marker;
		}
	}
	return qtrue;
}

static qboolean RT_ExtractWorld( vkRtCpuGeometry_t *geometry )
{
	const bmodel_t *worldModel;
	// id's q3map filters with alphashadow alone; q3map2 with lightfilter too
	const int filterFlags = RT_MapIsQ3map2() ? ( RT_COMPILED_ALPHASHADOW | RT_COMPILED_LIGHTFILTER ) :
		RT_COMPILED_ALPHASHADOW;
	int i, s;

	vk_rt_cpu_geometry_init( geometry );
	Com_Memset( s_rt.skyImages, 0, sizeof( s_rt.skyImages ) );
	if ( !tr.world || !tr.worldMapLoaded || !tr.world->bmodels ) {
		return qfalse;
	}
	if ( tr.world->mohaaFirstBuiltSurface < 0 || tr.world->mohaaNumBuiltSurfaces < 0 ||
		tr.world->mohaaFirstBuiltSurface > tr.world->numsurfaces ||
		tr.world->mohaaNumBuiltSurfaces > tr.world->numsurfaces - tr.world->mohaaFirstBuiltSurface ||
		( tr.world->mohaaNumBuiltSurfaces && !tr.world->surfaces ) ) {
		return qfalse;
	}
	worldModel = &tr.world->bmodels[0];
	for ( i = 0; i < worldModel->numSurfaces; i++ ) {
		if ( !RT_ExtractWorldSurface( geometry, &worldModel->firstSurface[i], filterFlags ) ) {
			vk_rt_cpu_geometry_free( geometry );
			return qfalse;
		}
	}
	// MOHAA appends its terrain and static scenery after the BSP's original
	// surfaces, including the inline models. Raster finds them in the leaf
	// lists, but model zero's contiguous range cannot include them. Trace
	// the builder's separate range too, without baking doors into the world.
	// Decals retain their material's raster ownership in ExtractWorldSurface.
	for ( i = 0; i < tr.world->mohaaNumBuiltSurfaces; i++ ) {
		const msurface_t *surface = &tr.world->surfaces[tr.world->mohaaFirstBuiltSurface + i];
		if ( !RT_ExtractWorldSurface( geometry, surface, filterFlags ) ) {
			vk_rt_cpu_geometry_free( geometry );
			return qfalse;
		}
	}
	// Quake Live's advertisements: brush models the renderer draws as world
	// surfaces (R_UpdateAdvertisements), in place, which traced pixels would
	// otherwise cover with whatever lies behind them
	for ( i = 0; i < tr.world->numAdvertisements; i++ ) {
		const bmodel_t *bmodel = tr.world->advertisements[i].bmodel;
		for ( s = 0; bmodel && s < bmodel->numSurfaces; s++ ) {
			if ( !RT_ExtractWorldSurface( geometry, &bmodel->firstSurface[s], filterFlags ) ) {
				vk_rt_cpu_geometry_free( geometry );
				return qfalse;
			}
		}
	}
	RT_RemapMaterials( geometry, 0 );
	return qtrue;
}

// Which dynamic class an entity belongs to, or -1 if the trace skips it.
static int RT_EntityClass( const trRefEntity_t *ent )
{
	const model_t *model;
	int renderfx = ent->e.renderfx;
	qboolean viewInside = qfalse;

	if ( ent->e.reType != RT_MODEL || ent->e.hModel <= 0 ) {
		return -1;
	}
	// a Jedi Academy entity's own colour, alpha or disintegration replaces its
	// stages' (tr_jka_entity.h), which the trace's per-shader materials cannot
	// carry, and a distortion copy only refracts what is behind it
	// (tr_entity_refraction.h): raster draws them
	if ( ent->e.jka.rgbTint || ent->e.jka.forceAlpha || ent->e.jka.distortion ) {
		return -1;
	}
	if ( ent->e.jka.disintegrate1 || ent->e.jka.disintegrate2 ) {
		return -1;
	}
	// nor can they carry Elite Force's forced alpha, which blends an entity's
	// single-texture stages while its alpha is 1 to 254 (R_STVEFForcedAlpha,
	// tr_stvef_alpha.h), as Holomatch's holodeck room fades away after a
	// player joins: raster draws such an entity while the alpha is in force
	if ( ent->e.stvef.forceAlpha && ent->e.shader.rgba[3] > 0 && ent->e.shader.rgba[3] < 255 ) {
		return -1;
	}
	model = R_GetModelByHandle( ent->e.hModel );
	if ( !model ) {
		return -1;
	}
	switch ( model->type ) {
	case MOD_MESH:
	case MOD_MDR:
	case MOD_IQM:
	case MOD_BRUSH:
	case MOD_MDS:
	case MOD_MDC:
	case MOD_WOLFET_MESH:
		break;
	case MOD_ALICE_TIKI:
		// sky/portal-only and multi-pass entities stay with raster (R_AliceTraceable)
		if ( !R_AliceTraceable( ent, model ) ) {
			return -1;
		}
		break;
	case MOD_MOHAA_TIKI:
		// one shader a surface, and never a sky entity (R_MOHAATraceable)
		if ( !R_MOHAATraceable( ent, model ) ) {
			return -1;
		}
		viewInside = R_MOHAAViewInside( ent, model, backEnd.viewParms.or.origin );
		break;
	default:
		return -1;
	}
	// the IHV test marks its portal markers, hidden body and view weapon with
	// its own entity flags; raster draws them as Q3IHV_EntityVisible says
	if ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active ) {
		if ( ent->e.q3IHV.flags & Q3IHV_ENTITY_PORTAL ) {
			return -1;
		}
		if ( ent->e.q3IHV.flags & Q3IHV_ENTITY_FIRST_PERSON ) {
			renderfx |= RF_FIRST_PERSON;
		}
		if ( ent->e.q3IHV.flags & Q3IHV_ENTITY_THIRD_PERSON ) {
			renderfx |= RF_THIRD_PERSON;
		}
	}
	// raster hides a third-person model from the primary view whatever else
	// it is flagged; the trace keeps it for its shadow
	if ( renderfx & RF_THIRD_PERSON ) {
		return 2;	// BODY
	}
	if ( renderfx & ( RF_FIRST_PERSON | RF_DEPTHHACK ) ) {
		if ( backEnd.viewParms.portalView != PV_NONE || ( backEnd.refdef.rdflags & RDF_NOFIRSTPERSON ) ) {
			return -1;
		}
		return 1;	// WEAPON
	}
	// a model the viewer rides inside, whose hull raster sees out through:
	// its shadows and reflections are traced, the view is raster's
	// (vk_rt_surface_owner)
	if ( viewInside ) {
		return 2;	// BODY
	}
	return 0;		// DYNAMIC
}

/*
A model vertex's light as the raster pass draws it (RB_CalcDiffuseColor): the
entity's light-grid ambient, plus its directed light by the normal's cosine,
each channel truncated and clamped at 255. It is the model's lighting term,
which lightmap mode takes as its baked light (rt_geometry.glsl). The top byte
marks it: RT_ENTITY_LIGHT_GRID when the entity's light leaves the dynamic
lights to the per-pixel light pass, RT_ENTITY_LIGHT_ALL when it holds them.
Both markers keep the word a normal float, which any copy preserves; the
word is written into the vertex's unused fourth position lane.
*/
static void RT_StampEntityLight( vkRtPackedVertex_t *v, const trRefEntity_t *ent, const vec3_t lightDir, uint32_t marker )
{
	const float incoming = DotProduct( v->normal, lightDir );
	uint32_t word = marker << 24;
	int c;

	for ( c = 0; c < 3; c++ ) {
		// Raster truncates the evaluated expression directly to a light byte.
		// Avoid an extra binary32 rounding here on x87 builds.
		const double value = ent->ambientLight[c] + ( incoming > 0.0f ? incoming * ent->directedLight[c] : 0.0f );
		const uint32_t byte = !( value > 0.0f ) ? 0u : value >= 255.0f ? 255u : (uint32_t)value;
		word |= byte << ( 8 * c );
	}
	Com_Memcpy( &v->xyz[3], &word, sizeof( word ) );
}

/*
What a model or brush model vertex's normal lane w carries: the entity's
animMap frame, which tr_shade.c RB_BindAnimatedImage takes in place of the
time's - Alice's frame (short) for a frameFromEntity stage, a Jedi Academy
RF_SETANIMINDEX entity's skinNum for every animated stage - and the sign
for RF_NOSHADOW (rt_geometry.glsl). A negative frame is the first, as there.
*/
static float RT_EntityFrameLane( const trRefEntity_t *ent )
{
	int frame = (short)ent->e.alice.frame;
	uint32_t word;

	if ( ( ri.gameId == COM_GAME_JKA_SP || ri.gameId == COM_GAME_JKA_MP ) && ent->e.jka.setAnimIndex ) {
		frame = ent->e.skinNum;
		word = RT_ENTITY_FRAME_ALL;
	} else {
		word = 0;
	}
	word |= frame <= 0 ? 0u : (uint32_t)frame > RT_ENTITY_FRAME_MASK ? RT_ENTITY_FRAME_MASK : (uint32_t)frame;
	return ( ent->e.renderfx & RF_NOSHADOW ) ? -1.0f - (float)word : (float)word;
}

static ID_INLINE uint64_t RT_FinalizeTopologyHash( uint32_t h0, uint32_t h1, uint32_t h2, uint32_t h3 )
{
	const uint32_t lo0 = ( h0 ^ ( ( h1 >> 13 ) | ( h1 << 19 ) ) ^ ( h2 * 2246822519u ) ) * 16777619u;
	const uint32_t hi0 = ( h2 ^ ( ( h3 >> 17 ) | ( h3 << 15 ) ) ^ ( h0 * 3266489917u ) ) * 16777619u;
	const uint32_t lo = lo0 ^ ( lo0 >> 16 );
	const uint32_t hi = hi0 ^ ( hi0 >> 16 );
	return ( (uint64_t)hi << 32 ) | (uint64_t)lo;
}

static void RT_StampEntityVertices( vkRtCpuGeometry_t *geometry, uint32_t firstVertex,
	const trRefEntity_t *ent, qboolean brush )
{
	uint32_t i;
	const uint32_t color = ent->e.shader.u32;
	// the raster pass lit this model (R_SetupEntityLighting), unless it drew
	// it by Quake III IHV's own rules
	const qboolean lit = ( !brush && ent->lightingCalculated &&
		!( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active ) ) ? qtrue : qfalse;
	// only the per-pixel light pass leaves the dynamic lights out of it
	const uint32_t marker = R_GetDlightMode() == 2 ? RT_ENTITY_LIGHT_GRID : RT_ENTITY_LIGHT_ALL;
	const float frameLane = RT_EntityFrameLane( ent );
	vec3_t lightDir;

	if ( lit ) {
		vk_rt_transform_direction( ent, ent->lightDir, lightDir );
	}
	for ( i = firstVertex; i < geometry->numVertices; i++ ) {
		vkRtPackedVertex_t *v = &geometry->vertices[i];
		// Renderer-internal metadata; no external refEntity layout changes.
		v->normal[3] = frameLane;
		if ( brush ) {
			// brush models keep BSP lightmap coordinates and vertex colours
			v->lightmapData[2] = ent->e.shaderTime.f;
			v->lightmapData[3] = 1.0f;
		} else {
			v->color = color;
			v->lightmapData[0] = ent->e.shaderTexCoord[0];
			v->lightmapData[1] = ent->e.shaderTexCoord[1];
			v->lightmapData[2] = ent->e.shaderTime.f;
			v->lightmapData[3] = 0.0f;
			if ( lit ) {
				RT_StampEntityLight( v, ent, lightDir, marker );
			}
		}
	}
}

/* Single streaming pass for a cached model-space pose: transforms position and
 * normal, stamps entity lighting/metadata, remaps local materials to global RT
 * materials directly from src to dst (zero per-vertex stack copies), and reuses
 * or computes the exact RT_MotionRecord topology hash. */
static qboolean RT_AppendCachedEntityFused( vkRtCpuGeometry_t *dst, const vkRtCpuGeometry_t *src,
	rtGeometryCacheEntry_t *cacheEntry, const trRefEntity_t *ent, qboolean brush,
	uint64_t *outTopology, qboolean *outHasTopology, uint32_t *outLocalMap, uint32_t *outLocalMapCount )
{
	const uint32_t first = dst->numVertices;
	const uint32_t numVerts = src->numVertices;
	const uint32_t numIndices = src->numIndices;
	const uint32_t numMaterials = src->numMaterials;
	uint32_t localMap[256];
	uint32_t defaultMaterial = 0u;
	qboolean hasDefault = qfalse;
	const qboolean useLocalMap = ( numMaterials <= ARRAY_LEN( localMap ) ) ? qtrue : qfalse;
	qboolean reuseTopology = qfalse;
	qboolean computeTopology = qfalse;
	const vec3_t *axis = ( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active &&
		( ent->e.q3IHV.flags & Q3IHV_ENTITY_FACE_VIEW ) ) ? backEnd.refdef.viewaxis : ent->e.axis;
	const float ox = ent->e.origin[0], oy = ent->e.origin[1], oz = ent->e.origin[2];
	const float a00 = axis[0][0], a01 = axis[0][1], a02 = axis[0][2];
	const float a10 = axis[1][0], a11 = axis[1][1], a12 = axis[1][2];
	const float a20 = axis[2][0], a21 = axis[2][1], a22 = axis[2][2];
	const qboolean nonNormalized = ent->e.nonNormalizedAxes ? qtrue : qfalse;
	const uint32_t color = ent->e.shader.u32;
	const float st0 = ent->e.shaderTexCoord[0];
	const float st1 = ent->e.shaderTexCoord[1];
	const float shaderTime = ent->e.shaderTime.f;
	const qboolean lit = ( !brush && ent->lightingCalculated &&
		!( ri.gameId == COM_GAME_QUAKE3_IHV && ent->e.q3IHV.active ) ) ? qtrue : qfalse;
	const uint32_t marker = R_GetDlightMode() == 2 ? RT_ENTITY_LIGHT_GRID : RT_ENTITY_LIGHT_ALL;
	const float frameLane = RT_EntityFrameLane( ent );
	vec3_t lightDir;
	const vkRtPackedVertex_t *srcVerts = src->vertices;
	vkRtPackedVertex_t *dstVerts;
	const uint32_t *srcIdx = src->indices;
	uint32_t *dstIdx;
	uint32_t i, v;

	if ( !vk_rt_cpu_geometry_reserve( dst, numVerts, numIndices ) ) {
		return qfalse;
	}
	if ( useLocalMap ) {
		for ( i = 0; i < numMaterials; i++ ) {
			localMap[i] = RT_MaterialIndexForShader( src->materialShaders[i] );
		}
		if ( outLocalMap && outLocalMapCount && numMaterials <= RT_GEOMETRY_CACHE_TOPOLOGY_MATS ) {
			if ( numMaterials ) {
				Com_Memcpy( outLocalMap, localMap, numMaterials * sizeof( uint32_t ) );
			}
			*outLocalMapCount = numMaterials;
		} else if ( outLocalMapCount ) {
			*outLocalMapCount = (uint32_t)-1;
		}
		if ( cacheEntry && cacheEntry->topologyValid &&
			cacheEntry->topologyMaterialGen == s_rtMaterialTables &&
			numMaterials <= RT_GEOMETRY_CACHE_TOPOLOGY_MATS &&
			cacheEntry->topologyMaterialCount == numMaterials &&
			( numMaterials == 0 || !memcmp( cacheEntry->topologyMaterials, localMap, numMaterials * sizeof( uint32_t ) ) ) ) {
			reuseTopology = qtrue;
		} else {
			computeTopology = qtrue;
		}
	} else if ( outLocalMapCount ) {
		*outLocalMapCount = (uint32_t)-1;
	}

	if ( lit ) {
		vk_rt_transform_direction( ent, ent->lightDir, lightDir );
	}

	dstIdx = dst->indices + dst->numIndices;
	for ( i = 0; i < numIndices; i++ ) {
		dstIdx[i] = first + srcIdx[i];
	}

	dstVerts = dst->vertices + first;
	for ( v = 0; v < numVerts; v++ ) {
		const vkRtPackedVertex_t *sv = &srcVerts[v];
		vkRtPackedVertex_t *dv = &dstVerts[v];
		const float lx = sv->xyz[0], ly = sv->xyz[1], lz = sv->xyz[2];
		const float nx = sv->normal[0], ny = sv->normal[1], nz = sv->normal[2];
		float wx = nx * a00 + ny * a10 + nz * a20;
		float wy = nx * a01 + ny * a11 + nz * a21;
		float wz = nx * a02 + ny * a12 + nz * a22;
		const float lenSq = wx * wx + wy * wy + wz * wz;

		dv->xyz[0] = ox + lx * a00 + ly * a10 + lz * a20;
		dv->xyz[1] = oy + lx * a01 + ly * a11 + lz * a21;
		dv->xyz[2] = oz + lx * a02 + ly * a12 + lz * a22;
		dv->xyz[3] = sv->xyz[3];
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
		dv->normal[0] = wx;
		dv->normal[1] = wy;
		dv->normal[2] = wz;
		dv->normal[3] = frameLane;
		dv->texCoord[0] = sv->texCoord[0];
		dv->texCoord[1] = sv->texCoord[1];

		if ( useLocalMap ) {
			if ( sv->materialIndex < numMaterials ) {
				dv->materialIndex = localMap[sv->materialIndex];
			} else {
				if ( !hasDefault ) {
					defaultMaterial = RT_MaterialIndexForShader( tr.defaultShader );
					hasDefault = qtrue;
				}
				dv->materialIndex = defaultMaterial;
			}
		} else {
			const shader_t *shader = ( sv->materialIndex < numMaterials ) ?
				src->materialShaders[sv->materialIndex] : tr.defaultShader;
			dv->materialIndex = RT_MaterialIndexForShader( shader );
		}

		if ( brush ) {
			dv->color = sv->color;
			dv->lightmapData[0] = sv->lightmapData[0];
			dv->lightmapData[1] = sv->lightmapData[1];
			dv->lightmapData[2] = shaderTime;
			dv->lightmapData[3] = 1.0f;
		} else {
			dv->color = color;
			dv->lightmapData[0] = st0;
			dv->lightmapData[1] = st1;
			dv->lightmapData[2] = shaderTime;
			dv->lightmapData[3] = 0.0f;
			if ( lit ) {
				RT_StampEntityLight( dv, ent, lightDir, marker );
			}
		}
	}

	dst->numVertices += numVerts;
	dst->numIndices += numIndices;
	dst->sourceTriangleCount += src->sourceTriangleCount;
	dst->maskedTriangleCount += src->maskedTriangleCount;
	dst->anyHitTriangleCount += src->anyHitTriangleCount;
	dst->sourceEntityCount += src->sourceEntityCount;

	if ( reuseTopology ) {
		if ( outTopology ) *outTopology = cacheEntry->topologyHash;
		if ( outHasTopology ) *outHasTopology = qtrue;
	} else if ( computeTopology ) {
		uint32_t h0 = 2166136261u;
		uint32_t h1 = 2166136261u ^ 0x9e3779b9u;
		uint32_t h2 = 2166136261u ^ 0x7f4a7c15u;
		uint32_t h3 = 2166136261u ^ 0x85ebca6bu;
		uint64_t hash;
		for ( i = 0; i + 3u < numIndices; i += 4u ) {
			h0 = ( h0 ^ srcIdx[i + 0u] ) * 16777619u;
			h1 = ( h1 ^ srcIdx[i + 1u] ) * 16777619u;
			h2 = ( h2 ^ srcIdx[i + 2u] ) * 16777619u;
			h3 = ( h3 ^ srcIdx[i + 3u] ) * 16777619u;
		}
		for ( ; i < numIndices; i++ ) {
			h0 = ( h0 ^ srcIdx[i] ) * 16777619u;
		}
		h3 = ( h3 ^ numIndices ) * 16777619u;
		for ( v = 0; v < numVerts; v++ ) {
			const vkRtPackedVertex_t *dv = &dstVerts[v];
			uint32_t uv0, uv1;
			Com_Memcpy( &uv0, &dv->texCoord[0], sizeof( uv0 ) );
			Com_Memcpy( &uv1, &dv->texCoord[1], sizeof( uv1 ) );
			h0 = ( h0 ^ dv->materialIndex ) * 16777619u;
			h1 = ( h1 ^ uv0 ) * 16777619u;
			h2 = ( h2 ^ uv1 ) * 16777619u;
			h3 = ( h3 ^ ( dv->materialIndex ^ uv0 ^ uv1 ) ) * 16777619u;
		}
		hash = RT_FinalizeTopologyHash( h0, h1, h2, h3 );
		if ( cacheEntry && numMaterials <= RT_GEOMETRY_CACHE_TOPOLOGY_MATS ) {
			cacheEntry->topologyHash = hash;
			cacheEntry->topologyMaterialGen = s_rtMaterialTables;
			cacheEntry->topologyMaterialCount = numMaterials;
			if ( numMaterials ) {
				Com_Memcpy( cacheEntry->topologyMaterials, localMap, numMaterials * sizeof( uint32_t ) );
			}
			cacheEntry->topologyValid = qtrue;
		}
		if ( outTopology ) *outTopology = hash;
		if ( outHasTopology ) *outHasTopology = qtrue;
	} else {
		if ( outHasTopology ) *outHasTopology = qfalse;
	}
	return qtrue;
}

static void RT_MotionFree( rtMotionFrame_t *motion )
{
	if ( motion->entities ) RT_HostFree( motion->entities );
	if ( motion->positions ) RT_HostFree( motion->positions );
	Com_Memset( motion, 0, sizeof( *motion ) );
}

// Record an entity this frame extracted, for the next frame to match.
static void RT_MotionRecord( const trRefEntity_t *ent, int cls, uint32_t first, uint32_t firstIndex )
{
	rtMotionFrame_t *motion = &s_rt.motion[0];
	const vkRtCpuGeometry_t *geometry = &s_rt.dynamic[cls];
	const uint32_t count = geometry->numVertices - first;
	rtMotionEntity_t *record;
	uint64_t topology;
	uint32_t v;
	int identity = -1;

	if ( count == 0 || !RT_Vec3Valid( ent->e.origin, RT_LIGHT_MAX_COORD ) ||
		!RT_BvhGrow( (void **)&motion->entities, &motion->entityCapacity, motion->numEntities,
			motion->numEntities + 1, sizeof( rtMotionEntity_t ) ) ) {
		return;
	}
	record = &motion->entities[ motion->numEntities++ ];
	record->model = ent->e.hModel;
	record->cls = cls;
	record->first = first;
	record->count = count;
	// These are engine-owned translations of frozen module records. Never
	// infer that a field belonging to a different profile is an identity.
	if ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) identity = ent->e.rtcw.entityNum;
	else if ( ri.gameId == COM_GAME_WOLFET ) identity = ent->e.wolfet.entityNum;
	else if ( ri.gameId == COM_GAME_MOHAA ) identity = ent->e.mohaa.pose.entityNumber;
	else if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) ) identity = ent->e.alice.entityNumber;
	record->identity = identity >= 0 && identity < 1022 ? identity : -1;
	// the topology below holds the global material indices, which keep their
	// meaning while the table only grows; a new table renumbers them.
	// Four independent 32-bit FNV-1a lanes avoid serial 64-bit multiplies
	// (__allmul on x86) while staying sensitive to every index, material and UV.
	record->materialGeneration = s_rtMaterialTables;
	{
		uint32_t h0 = 2166136261u;
		uint32_t h1 = 2166136261u ^ 0x9e3779b9u;
		uint32_t h2 = 2166136261u ^ 0x7f4a7c15u;
		uint32_t h3 = 2166136261u ^ 0x85ebca6bu;
		const uint32_t numIndices = geometry->numIndices;
		const uint32_t *indices = geometry->indices;
		const vkRtPackedVertex_t *vertices = geometry->vertices;
		uint32_t lo, hi;

		for ( v = firstIndex; v + 3u < numIndices; v += 4u ) {
			h0 = ( h0 ^ ( indices[v + 0u] - first ) ) * 16777619u;
			h1 = ( h1 ^ ( indices[v + 1u] - first ) ) * 16777619u;
			h2 = ( h2 ^ ( indices[v + 2u] - first ) ) * 16777619u;
			h3 = ( h3 ^ ( indices[v + 3u] - first ) ) * 16777619u;
		}
		for ( ; v < numIndices; v++ ) {
			h0 = ( h0 ^ ( indices[v] - first ) ) * 16777619u;
		}
		// Mix index count so a shift between index and vertex boundaries never collides.
		h3 = ( h3 ^ ( numIndices - firstIndex ) ) * 16777619u;
		for ( v = first; v < geometry->numVertices; v++ ) {
			const vkRtPackedVertex_t *vertex = &vertices[v];
			uint32_t uv0, uv1;
			// UV and material order identify parts even when connectivity and
			// vertex counts alone coincide. Position/normal vary with the pose.
			Com_Memcpy( &uv0, &vertex->texCoord[0], sizeof( uv0 ) );
			Com_Memcpy( &uv1, &vertex->texCoord[1], sizeof( uv1 ) );
			h0 = ( h0 ^ vertex->materialIndex ) * 16777619u;
			h1 = ( h1 ^ uv0 ) * 16777619u;
			h2 = ( h2 ^ uv1 ) * 16777619u;
			h3 = ( h3 ^ ( vertex->materialIndex ^ uv0 ^ uv1 ) ) * 16777619u;
		}
		lo = ( h0 ^ ( ( h1 >> 13 ) | ( h1 << 19 ) ) ^ ( h2 * 2246822519u ) ) * 16777619u;
		hi = ( h2 ^ ( ( h3 >> 17 ) | ( h3 << 15 ) ) ^ ( h0 * 3266489917u ) ) * 16777619u;
		lo ^= lo >> 16;
		hi ^= hi >> 16;
		topology = ( (uint64_t)hi << 32 ) | (uint64_t)lo;
	}
	record->topology = topology;
	VectorCopy( ent->e.origin, record->origin );
	record->taken = qfalse;
}

static void RT_MotionRecordHashed( const trRefEntity_t *ent, int cls, uint32_t first, uint32_t count, uint64_t topology )
{
	rtMotionFrame_t *motion = &s_rt.motion[0];
	rtMotionEntity_t *record;
	int identity = -1;

	if ( count == 0 || !RT_Vec3Valid( ent->e.origin, RT_LIGHT_MAX_COORD ) ||
		!RT_BvhGrow( (void **)&motion->entities, &motion->entityCapacity, motion->numEntities,
			motion->numEntities + 1, sizeof( rtMotionEntity_t ) ) ) {
		return;
	}
	record = &motion->entities[ motion->numEntities++ ];
	record->model = ent->e.hModel;
	record->cls = cls;
	record->first = first;
	record->count = count;
	if ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) identity = ent->e.rtcw.entityNum;
	else if ( ri.gameId == COM_GAME_WOLFET ) identity = ent->e.wolfet.entityNum;
	else if ( ri.gameId == COM_GAME_MOHAA ) identity = ent->e.mohaa.pose.entityNumber;
	else if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) ) identity = ent->e.alice.entityNumber;
	record->identity = identity >= 0 && identity < 1022 ? identity : -1;
	record->materialGeneration = s_rtMaterialTables;
	record->topology = topology;
	VectorCopy( ent->e.origin, record->origin );
	record->taken = qfalse;
}

// FNV-1a over 32-bit words: changing any one word changes the result
static uint32_t RT_HashWords( uint32_t hash, const void *data, uint32_t count )
{
	const byte *bytes = (const byte *)data;
	uint32_t i;

	for ( i = 0; i < count; i++ ) {
		uint32_t word;
		Com_Memcpy( &word, bytes + i * sizeof( word ), sizeof( word ) );
		hash = ( hash ^ word ) * 16777619u;
	}
	return hash;
}

// Hash all 16 words of each 64-byte packed vertex (position, entity light,
// normal, frame/no-shadow, UVs, colour, material, and lightmap/shaderTime).
// Four lanes keep the multiplies from waiting on one another.
static uint32_t RT_HashVertices( uint32_t hash, const vkRtPackedVertex_t *vertices, uint32_t count )
{
	uint32_t lanes[4];
	uint32_t i;

	lanes[0] = hash;
	lanes[1] = hash ^ 0x9e3779b9u;
	lanes[2] = hash ^ 0x7f4a7c15u;
	lanes[3] = hash ^ 0x85ebca6bu;
	for ( i = 0; i < count; i++ ) {
		uint32_t w[16];
		Com_Memcpy( w, &vertices[i], sizeof( w ) );
		lanes[0] = ( ( ( lanes[0] ^ w[0] ) * 16777619u ) ^ w[4] ) * 16777619u;
		lanes[1] = ( ( ( lanes[1] ^ w[1] ) * 16777619u ) ^ w[5] ) * 16777619u;
		lanes[2] = ( ( ( lanes[2] ^ w[2] ) * 16777619u ) ^ w[6] ) * 16777619u;
		lanes[3] = ( ( ( lanes[3] ^ w[3] ) * 16777619u ) ^ w[7] ) * 16777619u;
		lanes[0] = ( ( ( lanes[0] ^ w[8] ) * 16777619u ) ^ w[12] ) * 16777619u;
		lanes[1] = ( ( ( lanes[1] ^ w[9] ) * 16777619u ) ^ w[13] ) * 16777619u;
		lanes[2] = ( ( ( lanes[2] ^ w[10] ) * 16777619u ) ^ w[14] ) * 16777619u;
		lanes[3] = ( ( ( lanes[3] ^ w[11] ) * 16777619u ) ^ w[15] ) * 16777619u;
	}
	return RT_HashWords( hash, lanes, 4 );
}

// A deterministic BODY caster for engine screenshot probes. It traverses
// the same partition, acceleration structure and shadow paths as the own
// player's body. Scripted offsets change every rendered frame without
// synthesizing game input or depending on a particular game module.
static qboolean RT_AppendTestCaster( void )
{
	static const uint32_t indices[36] = {
		0,2,3, 0,3,1, 4,5,7, 4,7,6, 0,1,5, 0,5,4,
		2,6,7, 2,7,3, 0,4,6, 0,6,2, 1,3,7, 1,7,5
	};
	vkRtCpuGeometry_t *g = &s_rt.dynamic[2];
	vec3_t origin;
	float halfWidth;
	int noShadow = 0;
	uint32_t i, first, material;
	if ( !r_rt_test_caster || !r_rt_test_caster->string[0] ) return qtrue;
	if ( sscanf( r_rt_test_caster->string, "%f %f %f %f %d", &origin[0], &origin[1], &origin[2], &halfWidth, &noShadow ) < 4 ||
		!RT_Vec3Valid( origin, RT_LIGHT_MAX_COORD ) || !RT_FloatValid( halfWidth, 128.0f ) || halfWidth <= 0.0f ) {
		return qtrue;
	}
	if ( !vk_rt_cpu_geometry_reserve( g, 8, 36 ) ) return qfalse;
	first = g->numVertices;
	material = RT_MaterialIndexForShader( tr.defaultShader );
	if ( r_rt_test_caster->modified ) {
		ri.Printf( PRINT_DEVELOPER, "Vulkan RT test BODY: %.1f %.1f %.1f, width %.1f, noShadow %d, material %u owner %d\n",
			origin[0], origin[1], origin[2], halfWidth, noShadow, material, (int)RT_MaterialOwner( material ) );
		r_rt_test_caster->modified = qfalse;
	}
	for ( i = 0; i < 8; i++ ) {
		vkRtPackedVertex_t *v = &g->vertices[g->numVertices++];
		Com_Memset( v, 0, sizeof( *v ) );
		v->xyz[0] = origin[0] + ( ( i & 1 ) ? halfWidth : -halfWidth );
		v->xyz[1] = origin[1] + ( ( i & 2 ) ? halfWidth : -halfWidth );
		v->xyz[2] = origin[2] + ( ( i & 4 ) ? 56.0f : 0.0f );
		v->xyz[3] = 1.0f;
		v->normal[2] = 1.0f;
		v->normal[3] = noShadow ? -1.0f : 0.0f;
		v->color = 0xffffffffu;
		v->materialIndex = material;
	}
	for ( i = 0; i < 36; i++ ) g->indices[g->numIndices++] = first + indices[i];
	return qtrue;
}

static qboolean RT_CameraStillCandidate( void )
{
	if ( !s_rt.hasPrevCamera || !s_rt.historyValid || s_rt.accumulateTime != backEnd.refdef.floatTime ) {
		return qfalse;
	}
	return ( VectorCompare( s_rt.prevOrigin, backEnd.viewParms.or.origin ) &&
		VectorCompare( s_rt.prevForward, backEnd.viewParms.or.axis[0] ) &&
		VectorCompare( s_rt.prevUp, backEnd.viewParms.or.axis[2] ) ) ? qtrue : qfalse;
}

static qboolean RT_ExtractDynamic( void )
{
	const qboolean hashStillScene = RT_CameraStillCandidate();
	int c;
	int i;

	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		RT_ResetCpuGeometry( &s_rt.dynamic[c] );
	}
	s_rt.motion[0].numEntities = 0;
	for ( i = 0; backEnd.refdef.entities && i < backEnd.refdef.num_entities; i++ ) {
		const trRefEntity_t *ent = &backEnd.refdef.entities[i];
		const int cls = RT_EntityClass( ent );
		vkRtCpuGeometry_t *geometry;
		const model_t *model;
		uint32_t firstVertex, firstIndex;

		if ( cls < 0 ) {
			continue;
		}
		geometry = &s_rt.dynamic[cls];
		firstVertex = geometry->numVertices;
		firstIndex = geometry->numIndices;
		model = R_GetModelByHandle( ent->e.hModel );
		{
			const qboolean brush = ( model && model->type == MOD_BRUSH ) ? qtrue : qfalse;
			rtGeometryCacheEntry_t *hit = NULL, *slot = NULL;
			rtGeometryKey_t key;
			vkRtCpuGeometry_t extracted;
			size_t bytes = 0;
			uint64_t topology = 0;
			qboolean hasTopology = qfalse;
			int cacheStatus = RT_GeometryCacheAcquire( ent, &hit, &extracted, &key, &slot, &bytes );
			if ( cacheStatus < 0 ) {
				return qfalse;
			}
			if ( cacheStatus > 0 ) {
				uint32_t localMats[RT_GEOMETRY_CACHE_TOPOLOGY_MATS];
				uint32_t localMatCount = (uint32_t)-1;
				const vkRtCpuGeometry_t *src = hit ? &hit->geometry : &extracted;
				const qboolean ok = RT_AppendCachedEntityFused( geometry, src, hit, ent, brush,
					&topology, &hasTopology, hit ? NULL : localMats, hit ? NULL : &localMatCount );
				if ( !ok ) {
					if ( !hit ) vk_rt_cpu_geometry_free( &extracted );
					return qfalse;
				}
				if ( !hit ) {
					rtGeometryCacheEntry_t *committed = RT_GeometryCacheCommit( slot, &key, &extracted, bytes );
					if ( committed && hasTopology && localMatCount <= RT_GEOMETRY_CACHE_TOPOLOGY_MATS ) {
						committed->topologyHash = topology;
						committed->topologyMaterialGen = s_rtMaterialTables;
						committed->topologyMaterialCount = localMatCount;
						if ( localMatCount ) {
							Com_Memcpy( committed->topologyMaterials, localMats, localMatCount * sizeof( uint32_t ) );
						}
						committed->topologyValid = qtrue;
					}
				}
			} else {
				if ( !vk_rt_extract_dynamic_model_entity_geometry( geometry, ent, NULL ) ) {
					return qfalse;
				}
				RT_StampEntityVertices( geometry, firstVertex, ent, brush );
				RT_RemapMaterials( geometry, firstVertex );
			}
			if ( hasTopology ) {
				RT_MotionRecordHashed( ent, cls, firstVertex, geometry->numVertices - firstVertex, topology );
			} else {
				RT_MotionRecord( ent, cls, firstVertex, firstIndex );
			}
		}
	}
	if ( !RT_AppendTestCaster() ) return qfalse;
	s_rt.sceneHash = 2166136261u;
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		const vkRtCpuGeometry_t *geometry = &s_rt.dynamic[c];
		uint32_t counts[RT_WORLD_PARTS];
		if ( !RT_PartitionTriangles( &s_rt.dynamic[c], qfalse, counts ) ) {
			return qfalse;
		}
		s_rt.dynamicTriangles[c][0] = counts[0];
		s_rt.dynamicTriangles[c][1] = counts[1];
		// Only frames whose camera and clock both stood still can accumulate,
		// so skip per-vertex hashing whenever the view is moving.
		if ( hashStillScene ) {
			s_rt.sceneHash = RT_HashWords( s_rt.sceneHash, &geometry->numVertices, 1 );
			s_rt.sceneHash = RT_HashWords( s_rt.sceneHash, &geometry->numIndices, 1 );
			s_rt.sceneHash = RT_HashVertices( s_rt.sceneHash, geometry->vertices, geometry->numVertices );
		}
	}
	return qtrue;
}

/*
====================================================================

Acceleration structures

====================================================================
*/

static VkDeviceSize RT_AlignScratch( VkDeviceSize size )
{
	VkDeviceSize alignment = MAX( 256u, vk.rt.as_props.minAccelerationStructureScratchOffsetAlignment );
	return ( size + alignment - 1 ) & ~( alignment - 1 );
}

static void RT_FillBlasGeometry( VkAccelerationStructureGeometryKHR *geometry, VkDeviceAddress vertexAddress,
	uint32_t vertexCount, VkDeviceAddress indexAddress, qboolean opaque )
{
	Com_Memset( geometry, 0, sizeof( *geometry ) );
	geometry->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	geometry->geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	geometry->flags = opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
	geometry->geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	geometry->geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	geometry->geometry.triangles.vertexData.deviceAddress = vertexAddress;
	geometry->geometry.triangles.vertexStride = sizeof( vkRtPackedVertex_t );
	geometry->geometry.triangles.maxVertex = vertexCount ? vertexCount - 1 : 0;
	geometry->geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
	geometry->geometry.triangles.indexData.deviceAddress = indexAddress;
}

/*
Size (and when needed recreate) a BLAS for the given ranges, then record its
build into cmd with the given scratch address. Growing an AS is only safe
while nothing in flight reads it: the world's is built at load, a frame's
while its command buffer is idle.
*/
static qboolean RT_PrepareBlas( rtBlas_t *blas, VkDeviceAddress vertexAddress, uint32_t vertexCount,
	VkDeviceAddress indexAddress, uint32_t geometryCount, const uint32_t primCount[2], const uint32_t firstPrim[2],
	VkBuildAccelerationStructureFlagsKHR flags, qboolean anyHitOnly, const char *name,
	VkAccelerationStructureGeometryKHR geometries[2], VkAccelerationStructureBuildRangeInfoKHR ranges[2],
	VkAccelerationStructureBuildGeometryInfoKHR *buildInfo )
{
	VkAccelerationStructureBuildSizesInfoKHR sizes;
	uint32_t g;
	qboolean update = blas->built && ( flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR ) &&
		blas->geometryCount == geometryCount && blas->vertexCount == vertexCount &&
		blas->buildFlags == flags && blas->anyHitOnly == anyHitOnly;

	for ( g = 0; g < geometryCount; g++ ) {
		if ( blas->primCount[g] != primCount[g] || blas->firstPrim[g] != firstPrim[g] ) update = qfalse;
		// the first geometry is opaque, unless every hit goes to any-hit
		RT_FillBlasGeometry( &geometries[g], vertexAddress, vertexCount, indexAddress,
			( g == 0 && !anyHitOnly ) ? qtrue : qfalse );
		Com_Memset( &ranges[g], 0, sizeof( ranges[g] ) );
		ranges[g].primitiveCount = primCount[g];
		ranges[g].primitiveOffset = firstPrim[g] * 3u * sizeof( uint32_t );
		blas->primCount[g] = primCount[g];
		blas->firstPrim[g] = firstPrim[g];
	}
	blas->geometryCount = geometryCount;
	blas->vertexCount = vertexCount;
	blas->buildFlags = flags;
	blas->anyHitOnly = anyHitOnly;

	Com_Memset( buildInfo, 0, sizeof( *buildInfo ) );
	buildInfo->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	buildInfo->type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	buildInfo->flags = flags;
	buildInfo->mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	buildInfo->geometryCount = geometryCount;
	buildInfo->pGeometries = geometries;

	Com_Memset( &sizes, 0, sizeof( sizes ) );
	sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	qvkGetAccelerationStructureBuildSizesKHR( vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
		buildInfo, primCount, &sizes );

	if ( blas->as.handle == VK_NULL_HANDLE || blas->as.size < sizes.accelerationStructureSize ) {
		update = qfalse;
		VkDeviceSize size = sizes.accelerationStructureSize;
		if ( blas->as.handle != VK_NULL_HANDLE ) {
			size = MAX( size, blas->as.size + blas->as.size / 2 );
		}
		vk_rt_destroy_as( &blas->as );
		if ( !vk_rt_create_as( VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, size, name, &blas->as ) ) {
			return qfalse;
		}
		{
			VkAccelerationStructureDeviceAddressInfoKHR addressInfo;
			addressInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
			addressInfo.pNext = NULL;
			addressInfo.accelerationStructure = blas->as.handle;
			blas->as.deviceAddress = qvkGetAccelerationStructureDeviceAddressKHR( vk.device, &addressInfo );
		}
	}
	buildInfo->dstAccelerationStructure = blas->as.handle;
	if ( update ) {
		buildInfo->mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
		buildInfo->srcAccelerationStructure = blas->as.handle;
	}
	blas->updateAge = update ? blas->updateAge + 1 : 0;
	if ( flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR ) {
		if ( update ) s_rt.blasUpdates++; else s_rt.blasBuilds++;
	}
	blas->buildScratchSize = RT_AlignScratch( update ? sizes.updateScratchSize : sizes.buildScratchSize );
	return qtrue;
}

/*
The ray-tracing pipeline's world: up to three BLASes over the world buffers,
built once per map.
*/
static qboolean RT_BuildWorldBlases( const uint32_t counts[RT_WORLD_PARTS] )
{
	VkAccelerationStructureGeometryKHR geometries[RT_WORLD_INSTANCES][2];
	VkAccelerationStructureBuildRangeInfoKHR ranges[RT_WORLD_INSTANCES][2];
	VkAccelerationStructureBuildGeometryInfoKHR buildInfos[RT_WORLD_INSTANCES];
	const VkAccelerationStructureBuildRangeInfoKHR *rangePointers[RT_WORLD_INSTANCES];
	rtBlas_t *built[RT_WORLD_INSTANCES];
	vkRtBuffer_t scratch;
	VkDeviceAddress vertexAddress, indexAddress;
	VkDeviceSize scratchOffsets[RT_WORLD_INSTANCES];
	VkDeviceSize scratchSize = 0;
	uint32_t buildCount = 0;
	uint32_t b;
	VkCommandBuffer cmd;
	const VkBuildAccelerationStructureFlagsKHR flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;

	vertexAddress = s_rt.worldVertices.address;
	indexAddress = s_rt.worldIndices.address;
	{
		const uint32_t prims[2] = { counts[RT_PART_OPAQUE], counts[RT_PART_MASKED] };
		const uint32_t first[2] = { 0, counts[RT_PART_OPAQUE] };
		if ( !RT_PrepareBlas( &s_rt.worldBlas, vertexAddress, s_rt.worldVertexCount, indexAddress, 2, prims, first,
				flags, qfalse, "rt world blas", geometries[buildCount], ranges[buildCount], &buildInfos[buildCount] ) ) {
			return qfalse;
		}
		built[buildCount] = &s_rt.worldBlas;
		rangePointers[buildCount] = ranges[buildCount];
		buildCount++;
	}
	if ( counts[RT_PART_NOSHADOW_OPAQUE] + counts[RT_PART_NOSHADOW_MASKED] > 0 ) {
		const uint32_t prims[2] = { counts[RT_PART_NOSHADOW_OPAQUE], counts[RT_PART_NOSHADOW_MASKED] };
		const uint32_t first[2] = { counts[RT_PART_OPAQUE] + counts[RT_PART_MASKED],
			counts[RT_PART_OPAQUE] + counts[RT_PART_MASKED] + counts[RT_PART_NOSHADOW_OPAQUE] };
		if ( !RT_PrepareBlas( &s_rt.noShadowBlas, vertexAddress, s_rt.worldVertexCount, indexAddress, 2, prims, first,
				flags, qfalse, "rt world no-shadow blas", geometries[buildCount], ranges[buildCount],
				&buildInfos[buildCount] ) ) {
			return qfalse;
		}
		built[buildCount] = &s_rt.noShadowBlas;
		rangePointers[buildCount] = ranges[buildCount];
		buildCount++;
	}
	if ( counts[RT_PART_SPECIAL] > 0 ) {
		const uint32_t prims[2] = { counts[RT_PART_SPECIAL], 0 };
		const uint32_t first[2] = { counts[RT_PART_OPAQUE] + counts[RT_PART_MASKED] +
			counts[RT_PART_NOSHADOW_OPAQUE] + counts[RT_PART_NOSHADOW_MASKED], 0 };
		if ( !RT_PrepareBlas( &s_rt.specialBlas, vertexAddress, s_rt.worldVertexCount, indexAddress, 1, prims, first,
				flags, qfalse, "rt world special blas", geometries[buildCount], ranges[buildCount],
				&buildInfos[buildCount] ) ) {
			return qfalse;
		}
		built[buildCount] = &s_rt.specialBlas;
		rangePointers[buildCount] = ranges[buildCount];
		buildCount++;
	}
	if ( counts[RT_PART_FILTER] > 0 ) {
		const uint32_t prims[2] = { counts[RT_PART_FILTER], 0 };
		const uint32_t first[2] = { counts[RT_PART_OPAQUE] + counts[RT_PART_MASKED] + counts[RT_PART_NOSHADOW_OPAQUE] +
			counts[RT_PART_NOSHADOW_MASKED] + counts[RT_PART_SPECIAL], 0 };
		if ( !RT_PrepareBlas( &s_rt.filterBlas, vertexAddress, s_rt.worldVertexCount, indexAddress, 1, prims, first,
				flags, qtrue, "rt world filter blas", geometries[buildCount], ranges[buildCount],
				&buildInfos[buildCount] ) ) {
			return qfalse;
		}
		built[buildCount] = &s_rt.filterBlas;
		rangePointers[buildCount] = ranges[buildCount];
		buildCount++;
	}

	// one scratch buffer, each build's region aligned
	{
		const VkDeviceSize alignment = MAX( 256u, vk.rt.as_props.minAccelerationStructureScratchOffsetAlignment );
		for ( b = 0; b < buildCount; b++ ) {
			scratchOffsets[b] = scratchSize;
			scratchSize += ( built[b]->buildScratchSize + alignment - 1 ) & ~( alignment - 1 );
		}
		if ( !vk_rt_create_buffer( scratchSize + alignment,
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, qtrue, "rt world scratch", &scratch ) ) {
			return qfalse;
		}
		for ( b = 0; b < buildCount; b++ ) {
			const VkDeviceAddress base = ( scratch.address + alignment - 1 ) & ~( (VkDeviceAddress)alignment - 1 );
			buildInfos[b].scratchData.deviceAddress = base + scratchOffsets[b];
		}
	}

	cmd = begin_command_buffer();
	qvkCmdBuildAccelerationStructuresKHR( cmd, buildCount, buildInfos, rangePointers );
	{
		VkMemoryBarrier barrier;
		Com_Memset( &barrier, 0, sizeof( barrier ) );
		barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
			0, 1, &barrier, 0, NULL, 0, NULL );
	}
	if ( !end_command_buffer_soft( cmd, __func__ ) ) {
		vk_rt_destroy_buffer( &scratch );
		return qfalse;
	}
	vk_rt_destroy_buffer( &scratch );

	for ( b = 0; b < buildCount; b++ ) {
		built[b]->built = qtrue;
	}
	return qtrue;
}

/*
The compute backend's world: a BVH per world instance over the partitioned
geometry, uploaded once per map.
*/
static qboolean RT_BuildWorldTrees( const vkRtCpuGeometry_t *geometry, const uint32_t counts[RT_WORLD_PARTS] )
{
	const int64_t start = vk_rt_now_microseconds();
	uint32_t first[RT_WORLD_PARTS];
	uint32_t part, sum = 0;
	int t;

	for ( part = 0; part < RT_WORLD_PARTS; part++ ) {
		first[part] = sum;
		sum += counts[part];
	}
	RT_BvhReset( &s_rt.bvh );
	{
		// world: its opaque then masked part; no-shadow likewise; special; filter
		const uint32_t firstTri[RT_WORLD_INSTANCES] = { first[RT_PART_OPAQUE], first[RT_PART_NOSHADOW_OPAQUE],
			first[RT_PART_SPECIAL], first[RT_PART_FILTER] };
		const uint32_t count[RT_WORLD_INSTANCES] = {
			counts[RT_PART_OPAQUE] + counts[RT_PART_MASKED],
			counts[RT_PART_NOSHADOW_OPAQUE] + counts[RT_PART_NOSHADOW_MASKED],
			counts[RT_PART_SPECIAL],
			counts[RT_PART_FILTER]
		};
		const uint32_t totalTris = count[0] + count[1] + count[2] + count[3];
		if ( totalTris > 0 && !RT_BvhReserveExact( (void **)&s_rt.bvh.tris, &s_rt.bvh.triCapacity, 0,
				totalTris, sizeof( rtBvhTri_t ) ) ) {
			RT_BvhFree( &s_rt.bvh );
			return qfalse;
		}
		for ( t = 0; t < RT_WORLD_INSTANCES; t++ ) {
			rtSwTree_t *tree = &s_rt.worldTrees[t];
			tree->valid = qfalse;
			if ( count[t] == 0 ) {
				continue;
			}
			if ( !RT_BvhAppend( &s_rt.bvh, geometry->vertices, geometry->numVertices,
					geometry->indices + (size_t)firstTri[t] * 3u, count[t], firstTri[t], qfalse,
					&tree->nodeOffset, &tree->triOffset ) ) {
				// nor keep the world-sized arrays of a build that failed
				RT_BvhFree( &s_rt.bvh );
				return qfalse;
			}
			tree->valid = qtrue;
		}
	}
	// Release build scratch before allocating Vulkan staging buffers on 32-bit VA.
	if ( s_rt.bvh.bounds ) { RT_HostFree( s_rt.bvh.bounds ); s_rt.bvh.bounds = NULL; }
	if ( s_rt.bvh.ids ) { RT_HostFree( s_rt.bvh.ids ); s_rt.bvh.ids = NULL; }
	s_rt.bvh.scratchCapacity = 0;
	if ( s_rt.bvh.numNodes == 0 ||
		!RT_CreateStatic( &s_rt.worldBvhNodes, s_rt.bvh.nodes, (size_t)s_rt.bvh.numNodes * sizeof( rtBvhNode_t ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, "rt world bvh nodes" ) ) {
		RT_BvhFree( &s_rt.bvh );
		return qfalse;
	}
	if ( s_rt.bvh.nodes ) { RT_HostFree( s_rt.bvh.nodes ); s_rt.bvh.nodes = NULL; s_rt.bvh.nodeCapacity = 0; }
	if ( !RT_CreateStatic( &s_rt.worldBvhTris, s_rt.bvh.tris, (size_t)s_rt.bvh.numTris * sizeof( rtBvhTri_t ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, "rt world bvh triangles" ) ) {
		RT_BvhFree( &s_rt.bvh );
		return qfalse;
	}
	ri.Printf( PRINT_ALL, "Vulkan RT: compute backend world BVH: %u nodes over %u triangles in %.1f ms\n",
		s_rt.bvh.numNodes, s_rt.bvh.numTris, vk_rt_elapsed_ms( start, vk_rt_now_microseconds() ) );
	// the frames' model trees reuse these arrays at their own, smaller size:
	// a 32-bit client's address space is too short to keep the world's
	RT_BvhFree( &s_rt.bvh );
	return qtrue;
}

static void RT_DestroyWorld( void )
{
	vk_rt_destroy_as( &s_rt.worldBlas.as );
	vk_rt_destroy_as( &s_rt.noShadowBlas.as );
	vk_rt_destroy_as( &s_rt.specialBlas.as );
	vk_rt_destroy_as( &s_rt.filterBlas.as );
	vk_rt_destroy_buffer( &s_rt.worldVertices );
	vk_rt_destroy_buffer( &s_rt.worldIndices );
	vk_rt_destroy_buffer( &s_rt.worldBvhNodes );
	vk_rt_destroy_buffer( &s_rt.worldBvhTris );
	vk_rt_destroy_buffer( &s_rt.primitiveLights );
	Com_Memset( &s_rt.worldBlas, 0, sizeof( s_rt.worldBlas ) );
	Com_Memset( &s_rt.noShadowBlas, 0, sizeof( s_rt.noShadowBlas ) );
	Com_Memset( &s_rt.specialBlas, 0, sizeof( s_rt.specialBlas ) );
	Com_Memset( &s_rt.filterBlas, 0, sizeof( s_rt.filterBlas ) );
	Com_Memset( s_rt.worldTrees, 0, sizeof( s_rt.worldTrees ) );
	s_rt.resourceGeneration++;
}

static qboolean RT_BuildWorld( void )
{
	vkRtCpuGeometry_t geometry;
	uint32_t counts[RT_WORLD_PARTS];
	const qboolean compute = RT_Compute();
	// the ray-tracing pipeline builds its BLASes from these buffers
	const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | ( compute ? 0 :
		VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR );
	qboolean ok;
#ifdef FNTECH3_RENDERER_PROFILE_H
	comProfileToken_t profRtWorld;
	comProfileToken_t profRtStage;
	profRtWorld.active = 0u;
	profRtStage.active = 0u;
	R_ProfileBegin( &profRtWorld, COM_PROF_CAT_LOAD, "load.render.rt_build_world",
		compute ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
	R_ProfileBegin( &profRtStage, COM_PROF_CAT_LOAD, "load.render.rt_extract_world",
		compute ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif

	if ( !RT_ExtractWorld( &geometry ) ) {
#ifdef FNTECH3_RENDERER_PROFILE_H
		R_ProfileEnd( &profRtStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
		R_ProfileEnd( &profRtWorld, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profRtStage, geometry.numIndices / 3u,
		(uint64_t)geometry.numVertices * sizeof( vkRtPackedVertex_t ) + (uint64_t)geometry.numIndices * sizeof( uint32_t ),
		0, 0, COM_PROF_OUTCOME_OK );
#endif
	if ( !RT_PartitionTriangles( &geometry, qtrue, counts ) || geometry.numIndices < 3 ) {
		vk_rt_cpu_geometry_free( &geometry );
#ifdef FNTECH3_RENDERER_PROFILE_H
		R_ProfileEnd( &profRtWorld, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
	// Release world-sized partition scratch before world BVH / staging uploads
	// so 32-bit clients do not hold both simultaneously; dynamic frames regrow
	// it to only the much smaller dynamic triangle count.
	if ( s_rt.partition ) {
		RT_HostFree( s_rt.partition );
		s_rt.partition = NULL;
		s_rt.partitionCodes = NULL;
		s_rt.partitionCapacity = 0;
	}

	RT_DestroyWorld();
	if ( !RT_CreateStatic( &s_rt.worldVertices, geometry.vertices,
			(size_t)geometry.numVertices * sizeof( vkRtPackedVertex_t ), usage, !compute, "rt world vertices" ) ||
		!RT_CreateStatic( &s_rt.worldIndices, geometry.indices,
			(size_t)geometry.numIndices * sizeof( uint32_t ), usage, !compute, "rt world indices" ) ) {
		vk_rt_cpu_geometry_free( &geometry );
#ifdef FNTECH3_RENDERER_PROFILE_H
		R_ProfileEnd( &profRtWorld, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
	s_rt.worldVertexCount = geometry.numVertices;
	s_rt.worldIndexCount = geometry.numIndices;
	Com_Memcpy( s_rt.worldTriangles, counts, sizeof( s_rt.worldTriangles ) );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profRtStage, COM_PROF_CAT_LOAD,
		compute ? "load.render.rt_bvh_build" : "load.render.rt_blas_build",
		compute ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	ok = compute ? RT_BuildWorldTrees( &geometry, counts ) : RT_BuildWorldBlases( counts );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profRtStage, geometry.numIndices / 3u, 0u, 0, 0,
		ok ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_ERROR );
#endif
	if ( !ok ) {
		vk_rt_cpu_geometry_free( &geometry );
#ifdef FNTECH3_RENDERER_PROFILE_H
		R_ProfileEnd( &profRtWorld, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
	s_rt.worldReady = qtrue;
	s_rt.world = tr.world;

	vk_rt_destroy_buffer( &s_rt.lightGrid );
	vk_rt_destroy_buffer( &s_rt.lightIndices );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profRtStage, COM_PROF_CAT_LOAD, "load.render.rt_light_grid",
		compute ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	if ( RT_BuildLights() ) {
		static const uint32_t noIndex = 0;
		if ( !RT_CreateStatic( &s_rt.lightGrid, s_rtLights.cells, (size_t)s_rtLights.gridPairs * 2u * sizeof( uint32_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, "rt light grid" ) ||
			!RT_CreateStatic( &s_rt.lightIndices, s_rtLights.numIndices ? (const void *)s_rtLights.indices : &noIndex,
				(size_t)MAX( s_rtLights.numIndices, 1u ) * sizeof( uint32_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, "rt light indices" ) ) {
			ri.Printf( PRINT_WARNING, "Vulkan RT: light grid upload failed; tracing without static lights\n" );
			vk_rt_destroy_buffer( &s_rt.lightGrid );
			vk_rt_destroy_buffer( &s_rt.lightIndices );
			RT_LightsFree();
		}
	}
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profRtStage, s_rtLights.numIndices, 0u, 0, 0, COM_PROF_OUTCOME_OK );
	R_ProfileBegin( &profRtStage, COM_PROF_CAT_LOAD, "load.render.rt_primitive_lights",
		compute ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	{
		// the light each world triangle emits as, for glossy reflections
		// that meet an emitter (rt/rt_lights.c RT_MapPrimitiveLights)
		static const uint32_t none = ~0u;
		uint32_t *map = RT_MapPrimitiveLights( &geometry, geometry.numIndices / 3u - counts[RT_PART_FILTER] );
		ok = RT_CreateStatic( &s_rt.primitiveLights, map ? (const void *)map : &none,
			map ? (size_t)MAX( geometry.numIndices / 3u, 1u ) * sizeof( uint32_t ) : sizeof( none ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, "rt primitive lights" );
		if ( map ) {
			RT_HostFree( map );
		}
	}
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profRtStage, geometry.numIndices / 3u, 0u, 0, 0,
		ok ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_ERROR );
#endif
	vk_rt_cpu_geometry_free( &geometry );
	if ( !ok ) {
		RT_DestroyWorld();
		s_rt.worldReady = qfalse;
#ifdef FNTECH3_RENDERER_PROFILE_H
		R_ProfileEnd( &profRtWorld, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
	s_rt.resourceGeneration++;
	ri.Printf( PRINT_ALL, "Vulkan RT: world traced triangles opaque=%u masked=%u special=%u, casting no q3map shadow %u,"
		" filtering q3map's light %u, vertices=%u, materials=%u\n",
		counts[RT_PART_OPAQUE], counts[RT_PART_MASKED], counts[RT_PART_SPECIAL],
		counts[RT_PART_NOSHADOW_OPAQUE] + counts[RT_PART_NOSHADOW_MASKED], counts[RT_PART_FILTER],
		s_rt.worldVertexCount, s_rtMaterials.numMaterials );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profRtWorld, s_rt.worldIndexCount / 3u,
		(uint64_t)s_rt.worldVertexCount * sizeof( vkRtPackedVertex_t ), 0, 0, COM_PROF_OUTCOME_OK );
#endif
	return qtrue;
}

static void RT_WriteInstance( VkAccelerationStructureInstanceKHR *instance, VkDeviceAddress blas,
	uint32_t cls, uint32_t mask )
{
	Com_Memset( instance, 0, sizeof( *instance ) );
	instance->transform.matrix[0][0] = 1.0f;
	instance->transform.matrix[1][1] = 1.0f;
	instance->transform.matrix[2][2] = 1.0f;
	instance->instanceCustomIndex = cls << 20;
	instance->mask = mask;
	instance->instanceShaderBindingTableRecordOffset = 0;
	// Quake's front faces wind clockwise; any-hit culls per material
	instance->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
		VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
	instance->accelerationStructureReference = blas;
}

static void RT_BarrierAccelerationBuilds( VkCommandBuffer cmd, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess )
{
	VkMemoryBarrier barrier;
	Com_Memset( &barrier, 0, sizeof( barrier ) );
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	barrier.dstAccessMask = dstAccess;
	qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, dstStage,
		0, 1, &barrier, 0, NULL, 0, NULL );
}

/*
Record the ray-tracing pipeline's scene into cmd: this frame's dynamic BLASes
and the TLAS over every instance. Returns the number of TLAS instances.
*/
/*
A frame's dynamic BLASes are marked built, with the topology they were built
from, as their builds are planned. A frame that is not recorded to the end,
or whose recorded commands are thrown away (vk_rt_frame_discarded), never ran
those builds: its slot must build them afresh, never update a structure the
GPU did not build.
*/
static qboolean RT_AbandonDynamicBlases( rtFrame_t *frame )
{
	int c;
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		frame->blas[c].built = qfalse;
		frame->blas[c].topologyCount = 0;
		frame->blas[c].updateAge = 0;
	}
	return qfalse;
}

static qboolean RT_RecordAccelerationStructures( rtFrame_t *frame, VkCommandBuffer cmd, uint32_t totalVertices,
	const uint32_t primBase[RT_DYNAMIC_CLASSES], uint32_t *outInstances )
{
	VkAccelerationStructureGeometryKHR geometries[RT_DYNAMIC_CLASSES][2];
	VkAccelerationStructureBuildRangeInfoKHR ranges[RT_DYNAMIC_CLASSES][2];
	VkAccelerationStructureBuildGeometryInfoKHR buildInfos[RT_DYNAMIC_CLASSES];
	const VkAccelerationStructureBuildRangeInfoKHR *rangePointers[RT_DYNAMIC_CLASSES];
	VkAccelerationStructureInstanceKHR *instances;
	uint32_t buildCount = 0;
	uint32_t instanceCount = 0;
	uint32_t vertexBase = 0;
	VkDeviceSize scratchSize = 0;
	VkDeviceSize scratchOffsets[RT_DYNAMIC_CLASSES + 1];
	int c;

	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		const uint32_t prims[2] = { s_rt.dynamicTriangles[c][0], s_rt.dynamicTriangles[c][1] };
		const uint32_t first[2] = { primBase[c], primBase[c] + prims[0] };
		const vkRtCpuGeometry_t *g = &s_rt.dynamic[c];
		rtBlas_t *blas = &frame->blas[c];
		const uint32_t base = vertexBase;
		qboolean topologyMatches;
		vertexBase += g->numVertices;

		if ( prims[0] + prims[1] == 0 ) {
			frame->blas[c].built = qfalse;
			continue;
		}
		// Vulkan updates require identical connectivity, not just identical
		// triangle counts. Match exact local indices and refresh periodically
		// so large deformations cannot degrade traversal indefinitely.
		topologyMatches = ( blas->topologyCount == g->numIndices && blas->topology &&
			!memcmp( blas->topology, g->indices, (size_t)g->numIndices * sizeof( uint32_t ) ) ) ? qtrue : qfalse;
		if ( blas->vertexBase != base || blas->updateAge >= 60 || !topologyMatches ) {
			blas->built = qfalse;
		}
		if ( !topologyMatches ) {
			if ( !RT_BvhGrow( (void **)&blas->topology, &blas->topologyCapacity, 0, g->numIndices, sizeof( uint32_t ) ) ) {
				return RT_AbandonDynamicBlases( frame );
			}
			Com_Memcpy( blas->topology, g->indices, (size_t)g->numIndices * sizeof( uint32_t ) );
			blas->topologyCount = g->numIndices;
		}
		blas->vertexBase = base;
		if ( !RT_PrepareBlas( &frame->blas[c], frame->vertices.buffer.address, totalVertices,
				frame->indices.buffer.address, 2, prims, first,
				VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR, qfalse,
				va( "rt dynamic blas %d", c ), geometries[buildCount], ranges[buildCount], &buildInfos[buildCount] ) ) {
			return RT_AbandonDynamicBlases( frame );
		}
		scratchOffsets[buildCount] = scratchSize;
		scratchSize += frame->blas[c].buildScratchSize;
		rangePointers[buildCount] = ranges[buildCount];
		frame->blas[c].built = qtrue;
		buildCount++;
	}

	// TLAS instances
	if ( !RT_EnsureMapped( &frame->instances, RT_MAX_INSTANCES * sizeof( VkAccelerationStructureInstanceKHR ),
			VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
			qtrue, qfalse, "rt tlas instances" ) ) {
		return RT_AbandonDynamicBlases( frame );
	}
	instances = (VkAccelerationStructureInstanceKHR *)frame->instances.mapped;
	if ( s_rt.worldBlas.built ) {
		RT_WriteInstance( &instances[instanceCount++], s_rt.worldBlas.as.deviceAddress, RT_CLASS_WORLD, RT_MASK_WORLD );
	}
	if ( s_rt.noShadowBlas.built ) {
		RT_WriteInstance( &instances[instanceCount++], s_rt.noShadowBlas.as.deviceAddress, RT_CLASS_WORLD_NOSHADOW,
			RT_MASK_NOSHADOW );
	}
	if ( s_rt.specialBlas.built ) {
		RT_WriteInstance( &instances[instanceCount++], s_rt.specialBlas.as.deviceAddress, RT_CLASS_WORLD_SPECIAL, RT_MASK_SPECIAL );
	}
	if ( s_rt.filterBlas.built ) {
		// filter rays select hit group 1 themselves (rt_trace_hw.glsl)
		RT_WriteInstance( &instances[instanceCount++], s_rt.filterBlas.as.deviceAddress, RT_CLASS_WORLD_FILTER,
			RT_MASK_FILTER );
	}
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		if ( frame->blas[c].built ) {
			RT_WriteInstance( &instances[instanceCount++], frame->blas[c].as.deviceAddress, s_rtDynamicClass[c],
				s_rtDynamicMask[c] );
		}
	}

	// TLAS sizing
	{
		VkAccelerationStructureGeometryKHR tlasGeometry;
		VkAccelerationStructureBuildGeometryInfoKHR tlasBuild;
		VkAccelerationStructureBuildSizesInfoKHR sizes;
		VkAccelerationStructureBuildRangeInfoKHR tlasRange;
		const VkAccelerationStructureBuildRangeInfoKHR *tlasRangePointer = &tlasRange;
		const uint32_t capacity = 8;
		VkDeviceSize tlasScratchOffset;
		VkDeviceAddress scratchBase;
		const VkDeviceSize alignment = MAX( 256u, vk.rt.as_props.minAccelerationStructureScratchOffsetAlignment );

		Com_Memset( &tlasGeometry, 0, sizeof( tlasGeometry ) );
		tlasGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		tlasGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
		tlasGeometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
		tlasGeometry.geometry.instances.arrayOfPointers = VK_FALSE;
		tlasGeometry.geometry.instances.data.deviceAddress = frame->instances.buffer.address;

		Com_Memset( &tlasBuild, 0, sizeof( tlasBuild ) );
		tlasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		tlasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
		tlasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
		tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		tlasBuild.geometryCount = 1;
		tlasBuild.pGeometries = &tlasGeometry;

		if ( frame->tlas.handle == VK_NULL_HANDLE ) {
			Com_Memset( &sizes, 0, sizeof( sizes ) );
			sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
			qvkGetAccelerationStructureBuildSizesKHR( vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
				&tlasBuild, &capacity, &sizes );
			if ( !vk_rt_create_as( VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizes.accelerationStructureSize,
					"rt tlas", &frame->tlas ) ) {
				return RT_AbandonDynamicBlases( frame );
			}
			frame->tlasScratchSize = RT_AlignScratch( sizes.buildScratchSize );
			frame->tlasInstanceCapacity = capacity;
			s_rt.resourceGeneration++;
		}
		tlasBuild.dstAccelerationStructure = frame->tlas.handle;

		tlasScratchOffset = scratchSize;
		scratchSize += frame->tlasScratchSize;
		if ( frame->scratch.buffer == VK_NULL_HANDLE || frame->scratch.capacity < scratchSize + alignment ) {
			vk_rt_destroy_buffer( &frame->scratch );
			if ( !vk_rt_create_buffer( scratchSize + alignment + ( scratchSize >> 1 ),
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
					VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, qtrue, "rt frame scratch", &frame->scratch ) ) {
				return RT_AbandonDynamicBlases( frame );
			}
		}
		scratchBase = ( frame->scratch.address + alignment - 1 ) & ~( (VkDeviceAddress)alignment - 1 );

		if ( buildCount > 0 ) {
			uint32_t b;
			for ( b = 0; b < buildCount; b++ ) {
				buildInfos[b].scratchData.deviceAddress = scratchBase + scratchOffsets[b];
			}
			qvkCmdBuildAccelerationStructuresKHR( cmd, buildCount, buildInfos, rangePointers );
			RT_BarrierAccelerationBuilds( cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
				VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR );
		}

		tlasBuild.scratchData.deviceAddress = scratchBase + tlasScratchOffset;
		Com_Memset( &tlasRange, 0, sizeof( tlasRange ) );
		tlasRange.primitiveCount = instanceCount;
		qvkCmdBuildAccelerationStructuresKHR( cmd, 1, &tlasBuild, &tlasRangePointer );
		RT_BarrierAccelerationBuilds( cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
			VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR );
	}

	*outInstances = instanceCount;
	return qtrue;
}

// One instance of the compute backend's table (rt_trace_sw.glsl)
static void RT_AddComputeInstance( rtFrame_t *frame, const rtSwTree_t *tree, uint32_t cls, uint32_t mask,
	uint32_t firstOpaque, uint32_t firstMasked, qboolean dynamic )
{
	uint32_t *a, *b;

	if ( !tree->valid || frame->swInstanceCount >= RT_SW_MAX_INSTANCES ) {
		return;
	}
	a = frame->swInstances[ frame->swInstanceCount * 2 ];
	b = frame->swInstances[ frame->swInstanceCount * 2 + 1 ];
	a[0] = tree->nodeOffset;
	a[1] = tree->triOffset;
	a[2] = cls;
	a[3] = mask;
	b[0] = firstOpaque;
	b[1] = firstMasked;
	b[2] = dynamic ? 1u : 0u;
	b[3] = 0;
	frame->swInstanceCount++;
}

/*
The compute backend's scene: BVHs over this frame's dynamic classes in the
frame's buffers, and the instance table, world trees first, that
RT_WriteFrameUniforms passes to the trace. A tree names each triangle by its
index in the world or dynamic index buffer; the first opaque and first masked
indices recover the geometry and primitive a BLAS hit would report.
*/
static qboolean RT_RecordComputeScene( rtFrame_t *frame, const uint32_t worldFirst[RT_WORLD_PARTS],
	const uint32_t primBase[RT_DYNAMIC_CLASSES], uint32_t *outInstances )
{
	rtSwTree_t trees[RT_DYNAMIC_CLASSES];
	uint32_t numNodes = 0, numTris = 0;
	int c;

	Com_Memset( trees, 0, sizeof( trees ) );
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		const vkRtCpuGeometry_t *g = &s_rt.dynamic[c];
		rtDynamicBvh_t *cache = &s_rt.dynamicBvh[c];
		const uint32_t count = g->numIndices / 3;
		qboolean refit;
		if ( count == 0 ) {
			cache->numIndices = 0;
			RT_BvhReset( &cache->bvh );
			continue;
		}
		refit = cache->bvh.numNodes && cache->numIndices == g->numIndices && cache->numVertices == g->numVertices &&
			cache->age < 120 && !memcmp( cache->indices, g->indices, (size_t)g->numIndices * sizeof( uint32_t ) ) &&
			RT_BvhRefit( &cache->bvh, g->vertices, g->numVertices, g->indices, count, cache->primBias, primBase[c], qtrue );
		if ( refit && cache->age >= 8 && ( cache->age & 7u ) == 0u &&
			RT_BvhCost( &cache->bvh ) > cache->buildCost * 1.5f ) {
			refit = qfalse;
		}
		if ( !refit ) {
			uint32_t nodeOffset, triOffset;
			// Never update a tree after connectivity changes, or indefinitely
			// retain a poor partition after entities move through each other.
			RT_BvhReset( &cache->bvh );
			if ( !RT_BvhAppend( &cache->bvh, g->vertices, g->numVertices, g->indices, count, primBase[c], qtrue,
					&nodeOffset, &triOffset ) ||
				!RT_BvhGrow( (void **)&cache->indices, &cache->indexCapacity, 0, g->numIndices, sizeof( uint32_t ) ) ) {
				cache->numIndices = 0;
				return qfalse;
			}
			Com_Memcpy( cache->indices, g->indices, (size_t)g->numIndices * sizeof( uint32_t ) );
			cache->buildCost = RT_BvhCost( &cache->bvh );
			cache->age = 0;
			s_rt.bvhBuilds++;
		} else {
			cache->age++;
			s_rt.bvhRefits++;
		}
		cache->primBias = primBase[c];
		cache->numVertices = g->numVertices;
		cache->numIndices = g->numIndices;
		trees[c].nodeOffset = numNodes;
		trees[c].triOffset = numTris;
		trees[c].valid = qtrue;
		numNodes += cache->bvh.numNodes;
		numTris += cache->bvh.numTris;
	}
	if ( numNodes > 0 ) {
		if ( !RT_EnsureMapped( &frame->bvhNodes, (VkDeviceSize)numNodes * sizeof( rtBvhNode_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt dynamic bvh nodes" ) ||
			!RT_EnsureMapped( &frame->bvhTris, (VkDeviceSize)numTris * sizeof( rtBvhTri_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt dynamic bvh triangles" ) ) return qfalse;
		for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
			const rtBvh_t *bvh = &s_rt.dynamicBvh[c].bvh;
			if ( !trees[c].valid ) continue;
			Com_Memcpy( (rtBvhNode_t *)frame->bvhNodes.mapped + trees[c].nodeOffset, bvh->nodes,
				(size_t)bvh->numNodes * sizeof( rtBvhNode_t ) );
			Com_Memcpy( (rtBvhTri_t *)frame->bvhTris.mapped + trees[c].triOffset, bvh->tris,
				(size_t)bvh->numTris * sizeof( rtBvhTri_t ) );
		}
	}

	frame->swInstanceCount = 0;
	Com_Memset( frame->swInstances, 0, sizeof( frame->swInstances ) );
	RT_AddComputeInstance( frame, &s_rt.worldTrees[0], RT_CLASS_WORLD, RT_MASK_WORLD,
		worldFirst[RT_PART_OPAQUE], worldFirst[RT_PART_MASKED], qfalse );
	RT_AddComputeInstance( frame, &s_rt.worldTrees[1], RT_CLASS_WORLD_NOSHADOW, RT_MASK_NOSHADOW,
		worldFirst[RT_PART_NOSHADOW_OPAQUE], worldFirst[RT_PART_NOSHADOW_MASKED], qfalse );
	// sky and portal surfaces are opaque, as the special BLAS's one geometry
	RT_AddComputeInstance( frame, &s_rt.worldTrees[2], RT_CLASS_WORLD_SPECIAL, RT_MASK_SPECIAL,
		worldFirst[RT_PART_SPECIAL], 0xFFFFFFFFu, qfalse );
	RT_AddComputeInstance( frame, &s_rt.worldTrees[3], RT_CLASS_WORLD_FILTER, RT_MASK_FILTER,
		worldFirst[RT_PART_FILTER], 0xFFFFFFFFu, qfalse );
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		RT_AddComputeInstance( frame, &trees[c], s_rtDynamicClass[c], s_rtDynamicMask[c],
			primBase[c], primBase[c] + s_rt.dynamicTriangles[c][0], qtrue );
	}
	*outInstances = frame->swInstanceCount;
	return qtrue;
}

/*
Each dynamic vertex's world position last frame, into the frame's buffer: an
entity matched to last frame's (same model, class and vertex count, nearest
within RT_MOTION_MATCH_DISTANCE) gives its vertices' old positions, w 1; an
unmatched one its current positions, w 0, so the denoiser starts it afresh.
This frame's positions then become the next frame's.
*/
static qboolean RT_WritePreviousPositions( rtFrame_t *frame, const uint32_t vertexBase[RT_DYNAMIC_CLASSES],
	uint32_t totalVertices )
{
	rtMotionFrame_t *current = &s_rt.motion[0];
	rtMotionFrame_t *last = &s_rt.motion[1];
	uint32_t cursor[RT_DYNAMIC_CLASSES];
	float *dst;
	uint32_t e, v, total = 0;
	int c;

	if ( !RT_EnsureMapped( &frame->previous, (VkDeviceSize)MAX( totalVertices, 1u ) * 4 * sizeof( float ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt dynamic previous positions" ) ) {
		return qfalse;
	}
	dst = (float *)frame->previous.mapped;
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		cursor[c] = 0;
	}
	if ( !s_rt.hasPrevCamera ) {
		last->numEntities = 0;
	}
	{
		const int64_t nowUs = vk_rt_now_microseconds();
		const float elapsed = s_rt.temporalTimeUs > 0 ? Com_Clamp( 0.0005f, 0.05f,
			(float)( (double)( nowUs - s_rt.temporalTimeUs ) * 1e-6 ) ) : 1.0f / 60.0f;
		const float matchDist = 8.0f + 2000.0f * elapsed;

		// Single streaming write to write-combined mapped GPU memory per vertex,
		// without interleaving write-back RAM writes that would flush WC buffers.
		for ( e = 0; e < current->numEntities; e++ ) {
			const rtMotionEntity_t *now = &current->entities[e];
			const vkRtCpuGeometry_t *g = &s_rt.dynamic[now->cls];
			const int matched = RT_MotionMatch( current->entities, current->numEntities, e,
				last->entities, last->numEntities, matchDist );
			rtMotionEntity_t *best = matched >= 0 ? &last->entities[matched] : NULL;
			const uint32_t first = now->first;
			const uint32_t count = now->count;
			const uint32_t base = vertexBase[now->cls];

			// Fill any unrecorded gap before this entity (e.g. skipped origin) once with w = 0.
			if ( first > cursor[now->cls] ) {
				float *p = dst + ( base + cursor[now->cls] ) * 4u;
				for ( v = cursor[now->cls]; v < first; v++, p += 4 ) {
					const float *xyz = g->vertices[v].xyz;
					p[0] = xyz[0];
					p[1] = xyz[1];
					p[2] = xyz[2];
					p[3] = 0.0f;
				}
			}

			if ( best && best->first + best->count <= last->numPositions ) {
				const float *old = last->positions + best->first * 3u;
				float *p = dst + ( base + first ) * 4u;
				best->taken = qtrue;
				for ( v = 0; v < count; v++, p += 4, old += 3 ) {
					p[0] = old[0];
					p[1] = old[1];
					p[2] = old[2];
					p[3] = 1.0f;
				}
			} else {
				float *p = dst + ( base + first ) * 4u;
				for ( v = 0; v < count; v++, p += 4 ) {
					const float *xyz = g->vertices[first + v].xyz;
					p[0] = xyz[0];
					p[1] = xyz[1];
					p[2] = xyz[2];
					p[3] = 0.0f;
				}
			}
			if ( first + count > cursor[now->cls] ) {
				cursor[now->cls] = first + count;
			}
			total += count;
		}
	}

	// Fill any trailing vertices not covered by a motion record (e.g. test caster).
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		const vkRtCpuGeometry_t *g = &s_rt.dynamic[c];
		if ( cursor[c] < g->numVertices ) {
			float *p = dst + ( vertexBase[c] + cursor[c] ) * 4u;
			for ( v = cursor[c]; v < g->numVertices; v++, p += 4 ) {
				const float *xyz = g->vertices[v].xyz;
				p[0] = xyz[0];
				p[1] = xyz[1];
				p[2] = xyz[2];
				p[3] = 0.0f;
			}
		}
	}

	// Save this frame's positions in write-back RAM for the next frame.
	if ( !RT_BvhGrow( (void **)&current->positions, &current->positionCapacity, 0, total * 3u, sizeof( float ) ) ) {
		current->numEntities = 0;
		current->numPositions = 0;
	} else {
		uint32_t offset = 0;
		for ( e = 0; e < current->numEntities; e++ ) {
			rtMotionEntity_t *now = &current->entities[e];
			const vkRtCpuGeometry_t *g = &s_rt.dynamic[now->cls];
			float *save = current->positions + offset * 3u;
			const uint32_t first = now->first;
			const uint32_t count = now->count;
			for ( v = 0; v < count; v++, save += 3 ) {
				const float *xyz = g->vertices[first + v].xyz;
				save[0] = xyz[0];
				save[1] = xyz[1];
				save[2] = xyz[2];
			}
			now->first = offset;
			now->taken = qfalse;
			offset += count;
		}
		current->numPositions = offset;
	}
	{
		const rtMotionFrame_t swap = s_rt.motion[0];
		s_rt.motion[0] = s_rt.motion[1];
		s_rt.motion[1] = swap;
	}
	return qtrue;
}

/*
Upload this frame's dynamic geometry, then record the backend's scene: the
ray-tracing pipeline's acceleration structure builds, or the compute
backend's BVHs. Returns the number of instances.
*/
static qboolean RT_RecordSceneBuild( rtFrame_t *frame, VkCommandBuffer cmd, uint32_t *outInstances,
	uint32_t classPrims[RT_CLASS_COUNT][4] )
{
	const qboolean compute = RT_Compute();
	// the ray-tracing pipeline builds its BLASes from these buffers
	const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | ( compute ? 0 :
		VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR );
	uint32_t vertexBase[RT_DYNAMIC_CLASSES];
	uint32_t primBase[RT_DYNAMIC_CLASSES];
	uint32_t worldFirst[RT_WORLD_PARTS];
	uint32_t totalVertices = 0;
	uint32_t totalIndices = 0;
	int c;

	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		vertexBase[c] = totalVertices;
		primBase[c] = totalIndices / 3u;
		totalVertices += s_rt.dynamic[c].numVertices;
		totalIndices += s_rt.dynamic[c].numIndices;
	}

	// each class geometry's first triangle in the world or dynamic buffers
	{
		uint32_t part, sum = 0;
		for ( part = 0; part < RT_WORLD_PARTS; part++ ) {
			worldFirst[part] = sum;
			sum += s_rt.worldTriangles[part];
		}
		classPrims[RT_CLASS_WORLD][0] = worldFirst[RT_PART_OPAQUE];
		classPrims[RT_CLASS_WORLD][1] = worldFirst[RT_PART_MASKED];
		classPrims[RT_CLASS_WORLD_NOSHADOW][0] = worldFirst[RT_PART_NOSHADOW_OPAQUE];
		classPrims[RT_CLASS_WORLD_NOSHADOW][1] = worldFirst[RT_PART_NOSHADOW_MASKED];
		classPrims[RT_CLASS_WORLD_SPECIAL][0] = worldFirst[RT_PART_SPECIAL];
		classPrims[RT_CLASS_WORLD_SPECIAL][1] = worldFirst[RT_PART_SPECIAL];
		classPrims[RT_CLASS_WORLD_FILTER][0] = worldFirst[RT_PART_FILTER];
		classPrims[RT_CLASS_WORLD_FILTER][1] = worldFirst[RT_PART_FILTER];
		for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
			classPrims[ s_rtDynamicClass[c] ][0] = primBase[c];
			classPrims[ s_rtDynamicClass[c] ][1] = primBase[c] + s_rt.dynamicTriangles[c][0];
		}
	}

	if ( totalIndices > 0 ) {
		vkRtPackedVertex_t *dstVertices;
		uint32_t *dstIndices;

		if ( !RT_EnsureMapped( &frame->vertices, (VkDeviceSize)totalVertices * sizeof( vkRtPackedVertex_t ),
				usage, !compute, qtrue, "rt dynamic vertices" ) ||
			!RT_EnsureMapped( &frame->indices, (VkDeviceSize)totalIndices * sizeof( uint32_t ),
				usage, !compute, qtrue, "rt dynamic indices" ) ) {
			return qfalse;
		}
		dstVertices = (vkRtPackedVertex_t *)frame->vertices.mapped;
		dstIndices = (uint32_t *)frame->indices.mapped;
		for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
			const vkRtCpuGeometry_t *g = &s_rt.dynamic[c];
			uint32_t i;
			if ( g->numVertices ) {
				Com_Memcpy( dstVertices + vertexBase[c], g->vertices, (size_t)g->numVertices * sizeof( vkRtPackedVertex_t ) );
			}
			if ( g->numIndices ) {
				uint32_t *dst = dstIndices + primBase[c] * 3u;
				if ( vertexBase[c] == 0 ) {
					Com_Memcpy( dst, g->indices, (size_t)g->numIndices * sizeof( uint32_t ) );
				} else {
					const uint32_t base = vertexBase[c];
					for ( i = 0; i < g->numIndices; i++ ) {
						dst[i] = g->indices[i] + base;
					}
				}
			}
		}
	}
	if ( !RT_WritePreviousPositions( frame, vertexBase, totalVertices ) ) {
		return qfalse;
	}

	if ( compute ) {
		return RT_RecordComputeScene( frame, worldFirst, primBase, outInstances );
	}
	return RT_RecordAccelerationStructures( frame, cmd, totalVertices, primBase, outInstances );
}

/*
====================================================================

Pipelines and descriptors

====================================================================
*/

/*
The shader binding table: ray generation; the radiance, shadow and filter
misses; the radiance and shadow hit group and the filter rays' (their
sbtRecordOffset 1 selects it).
*/
#define RT_SBT_GROUPS	7
#define RT_SBT_MISSES	3
#define RT_SBT_HITS		3

static qboolean RT_CreateSbt( void )
{
	const uint32_t groupCount = RT_SBT_GROUPS;
	const uint32_t handleSize = vk.rt.rt_pipeline_props.shaderGroupHandleSize;
	const VkDeviceSize handleAlignment = vk.rt.rt_pipeline_props.shaderGroupHandleAlignment;
	const VkDeviceSize baseAlignment = vk.rt.rt_pipeline_props.shaderGroupBaseAlignment;
	VkDeviceSize stride, missOffset, hitOffset, total;
	byte handles[RT_SBT_GROUPS * 64];
	void *mapped = NULL;
	byte *dst;

	// the masks below need power-of-two alignments
	if ( handleSize == 0 || handleSize > 64 || !vk_rt_is_power_of_two( handleAlignment ) ||
		!vk_rt_is_power_of_two( baseAlignment ) || baseAlignment > 4096 ) {
		return qfalse;
	}
	stride = ( handleSize + handleAlignment - 1 ) & ~( handleAlignment - 1 );
	if ( stride > vk.rt.rt_pipeline_props.maxShaderGroupStride ) {
		return qfalse;
	}
	missOffset = ( stride + baseAlignment - 1 ) & ~( baseAlignment - 1 );
	hitOffset = ( missOffset + RT_SBT_MISSES * stride + baseAlignment - 1 ) & ~( baseAlignment - 1 );
	total = hitOffset + RT_SBT_HITS * stride;

	if ( qvkGetRayTracingShaderGroupHandlesKHR( vk.device, s_rt.rtPipeline, 0, groupCount,
			handleSize * groupCount, handles ) != VK_SUCCESS ) {
		return qfalse;
	}
	vk_rt_destroy_buffer( &s_rt.sbt );
	if ( !vk_rt_create_buffer( total + baseAlignment,
			VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, qtrue, "rt sbt", &s_rt.sbt ) ) {
		return qfalse;
	}
	{
		// the table must start on a base-aligned address
		const VkDeviceAddress base = ( s_rt.sbt.address + baseAlignment - 1 ) & ~( (VkDeviceAddress)baseAlignment - 1 );
		const VkDeviceSize shift = base - s_rt.sbt.address;
		if ( qvkMapMemory( vk.device, s_rt.sbt.memory, 0, VK_WHOLE_SIZE, 0, &mapped ) != VK_SUCCESS ) {
			return qfalse;
		}
		dst = (byte *)mapped + shift;
		Com_Memset( mapped, 0, (size_t)( total + baseAlignment ) );
		uint32_t g;
		Com_Memcpy( dst, handles, handleSize );
		for ( g = 0; g < RT_SBT_MISSES; g++ ) {
			Com_Memcpy( dst + missOffset + g * stride, handles + handleSize * ( 1 + g ), handleSize );
		}
		for ( g = 0; g < RT_SBT_HITS; g++ ) {
			Com_Memcpy( dst + hitOffset + g * stride, handles + handleSize * ( 1 + RT_SBT_MISSES + g ), handleSize );
		}
		qvkUnmapMemory( vk.device, s_rt.sbt.memory );

		s_rt.sbtRaygen.deviceAddress = base;
		s_rt.sbtRaygen.stride = stride;
		s_rt.sbtRaygen.size = stride;
		s_rt.sbtMiss.deviceAddress = base + missOffset;
		s_rt.sbtMiss.stride = stride;
		s_rt.sbtMiss.size = stride * RT_SBT_MISSES;
		s_rt.sbtHit.deviceAddress = base + hitOffset;
		s_rt.sbtHit.stride = stride;
		s_rt.sbtHit.size = stride * RT_SBT_HITS;
		Com_Memset( &s_rt.sbtCallable, 0, sizeof( s_rt.sbtCallable ) );
	}
	return qtrue;
}

// The image (or first of a pair) behind each denoiser binding.
// Noisy trace outputs alias filter_*[1]; output aliases filter_specular[final ^ 1].
static const int s_rtDenoiseImage[RT_DN_COUNT] = {
	RT_IMG_FILTER_DIFFUSE + 1, RT_IMG_FILTER_SPECULAR + 1, RT_IMG_REFLECTANCE, RT_IMG_NORMAL_DEPTH,
	RT_IMG_MOTION, RT_IMG_INFO, RT_IMG_HIST_DIFFUSE, RT_IMG_HIST_SPECULAR, RT_IMG_HIST_MOMENTS,
	RT_IMG_FILTER_DIFFUSE, RT_IMG_FILTER_SPECULAR, RT_IMG_EMISSION, -1, -1, -1,
	RT_IMG_FILTER_INDIRECT + 1, RT_IMG_HIST_INDIRECT, RT_IMG_FILTER_INDIRECT, -1
};
static const uint32_t s_rtDenoiseCount[RT_DN_COUNT] = {
	1, 1, 1, 2, 1, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 2, 2, 1
};

static qboolean RT_CreateComputePipeline( VkShaderModule module, VkPipelineLayout layout, VkPipeline *pipeline,
	const char *name )
{
	VkComputePipelineCreateInfo computeInfo;
	Com_Memset( &computeInfo, 0, sizeof( computeInfo ) );
	computeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	computeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	computeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	computeInfo.stage.module = module;
	computeInfo.stage.pName = "main";
	computeInfo.layout = layout;
	const VkResult result = qvkCreateComputePipelines( vk.device, vk.pipelineCache, 1, &computeInfo, NULL, pipeline );
	if ( result != VK_SUCCESS ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create the %s pipeline (VkResult %d)\n", name, result );
		return qfalse;
	}
	return qtrue;
}

static qboolean RT_EnsurePipelines( void )
{
	const qboolean compute = RT_Compute();
	// the compute backend's set holds its BVH buffers in place of the TLAS
	const uint32_t rtBindingCount = compute ? RT_BINDING_SW_COUNT : RT_BINDING_COUNT;
	VkDescriptorSetLayoutBinding rtBindings[RT_BINDING_SW_COUNT];
	VkDescriptorSetLayoutBinding denoiseBindings[RT_DN_COUNT];
	VkDescriptorSetLayoutCreateInfo layoutInfo;
	VkPipelineLayoutCreateInfo pipelineLayoutInfo;
	VkDescriptorPoolSize poolSizes[5];
	uint32_t poolSizeCount = 0;
	VkDescriptorPoolCreateInfo poolInfo;
	VkDescriptorSetLayout layouts[RT_FRAMES];
	VkDescriptorSetAllocateInfo allocInfo;
	VkDescriptorSet sets[RT_FRAMES];
	VkPushConstantRange pushRange;
	const VkShaderStageFlags rtStages = compute ? VK_SHADER_STAGE_COMPUTE_BIT :
		( VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
		  VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR );
	uint32_t i;

	if ( s_rt.rtPipeline != VK_NULL_HANDLE && s_rt.compositePipeline != VK_NULL_HANDLE ) {
		return qtrue;
	}
	if ( ( compute ? vk.modules.rt_trace == VK_NULL_HANDLE :
			( vk.modules.rt_rgen == VK_NULL_HANDLE || vk.modules.rt_rmiss == VK_NULL_HANDLE ||
			  vk.modules.rt_rmiss_shadow == VK_NULL_HANDLE || vk.modules.rt_rmiss_filter == VK_NULL_HANDLE ||
			  vk.modules.rt_rchit == VK_NULL_HANDLE || vk.modules.rt_rahit == VK_NULL_HANDLE ||
			  vk.modules.rt_rahit_filter == VK_NULL_HANDLE || vk.modules.rt_rahit_shadow == VK_NULL_HANDLE ) ) ||
		vk.modules.rt_composite == VK_NULL_HANDLE || vk.modules.rt_tonemap == VK_NULL_HANDLE ||
		vk.modules.rt_denoise_temporal == VK_NULL_HANDLE || vk.modules.rt_denoise_atrous == VK_NULL_HANDLE ) {
		ri.Printf( PRINT_ERROR, "Vulkan RT: path tracer shader modules are missing\n" );
		return qfalse;
	}

	// trace set
	Com_Memset( rtBindings, 0, sizeof( rtBindings ) );
	for ( i = 0; i < rtBindingCount; i++ ) {
		rtBindings[i].binding = i;
		rtBindings[i].descriptorCount = 1;
		rtBindings[i].stageFlags = rtStages;
		rtBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	}
	if ( !compute ) {
		rtBindings[RT_BINDING_TLAS].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
	}
	rtBindings[RT_BINDING_FRAME].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	rtBindings[RT_BINDING_TEXTURES].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	rtBindings[RT_BINDING_TEXTURES].descriptorCount = RT_MAX_TEXTURES;
	for ( i = RT_BINDING_OUT_COLOR; i <= RT_BINDING_OUT_INDIRECT; i++ ) {
		rtBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		rtBindings[i].stageFlags = compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_RAYGEN_BIT_KHR;
	}
	Com_Memset( &layoutInfo, 0, sizeof( layoutInfo ) );
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = rtBindingCount;
	layoutInfo.pBindings = rtBindings;
	if ( qvkCreateDescriptorSetLayout( vk.device, &layoutInfo, NULL, &s_rt.rtSetLayout ) != VK_SUCCESS ) {
		return qfalse;
	}

	// denoiser and composite set
	Com_Memset( denoiseBindings, 0, sizeof( denoiseBindings ) );
	for ( i = 0; i < RT_DN_COUNT; i++ ) {
		denoiseBindings[i].binding = i;
		denoiseBindings[i].descriptorCount = s_rtDenoiseCount[i];
		denoiseBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		denoiseBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	}
	denoiseBindings[RT_DN_SCENE_COLOR].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	denoiseBindings[RT_DN_TONE].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	denoiseBindings[RT_DN_FRAME].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	layoutInfo.bindingCount = RT_DN_COUNT;
	layoutInfo.pBindings = denoiseBindings;
	if ( qvkCreateDescriptorSetLayout( vk.device, &layoutInfo, NULL, &s_rt.denoiseSetLayout ) != VK_SUCCESS ) {
		return qfalse;
	}

	// pipeline layouts
	Com_Memset( &pipelineLayoutInfo, 0, sizeof( pipelineLayoutInfo ) );
	pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &s_rt.rtSetLayout;
	if ( qvkCreatePipelineLayout( vk.device, &pipelineLayoutInfo, NULL, &s_rt.rtPipelineLayout ) != VK_SUCCESS ) {
		return qfalse;
	}
	pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	pushRange.offset = 0;
	pushRange.size = sizeof( rtDenoisePush_t );
	pipelineLayoutInfo.pSetLayouts = &s_rt.denoiseSetLayout;
	pipelineLayoutInfo.pushConstantRangeCount = 1;
	pipelineLayoutInfo.pPushConstantRanges = &pushRange;
	if ( qvkCreatePipelineLayout( vk.device, &pipelineLayoutInfo, NULL, &s_rt.denoisePipelineLayout ) != VK_SUCCESS ) {
		return qfalse;
	}

	// descriptor pool and per-frame sets
	if ( !compute ) {
		poolSizes[poolSizeCount].type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
		poolSizes[poolSizeCount].descriptorCount = RT_FRAMES;
		poolSizeCount++;
	}
	poolSizes[poolSizeCount].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	poolSizes[poolSizeCount].descriptorCount = RT_FRAMES * 20;
	poolSizeCount++;
	poolSizes[poolSizeCount].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	poolSizes[poolSizeCount].descriptorCount = RT_FRAMES * 2;
	poolSizeCount++;
	poolSizes[poolSizeCount].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	poolSizes[poolSizeCount].descriptorCount = RT_FRAMES * ( RT_MAX_TEXTURES + 1 );
	poolSizeCount++;
	poolSizes[poolSizeCount].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	poolSizes[poolSizeCount].descriptorCount = RT_FRAMES * ( VK_RT_DENOISE_STORAGE_IMAGE_COUNT +
		RT_BINDING_OUT_INDIRECT - RT_BINDING_OUT_COLOR + 1 );
	poolSizeCount++;
	Com_Memset( &poolInfo, 0, sizeof( poolInfo ) );
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = RT_FRAMES * 2;
	poolInfo.poolSizeCount = poolSizeCount;
	poolInfo.pPoolSizes = poolSizes;
	if ( qvkCreateDescriptorPool( vk.device, &poolInfo, NULL, &s_rt.pool ) != VK_SUCCESS ) {
		return qfalse;
	}
	Com_Memset( &allocInfo, 0, sizeof( allocInfo ) );
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = s_rt.pool;
	allocInfo.descriptorSetCount = RT_FRAMES;
	allocInfo.pSetLayouts = layouts;
	for ( i = 0; i < RT_FRAMES; i++ ) {
		layouts[i] = s_rt.rtSetLayout;
	}
	if ( qvkAllocateDescriptorSets( vk.device, &allocInfo, sets ) != VK_SUCCESS ) {
		return qfalse;
	}
	for ( i = 0; i < RT_FRAMES; i++ ) {
		s_rt.frames[i].rtSet = sets[i];
		layouts[i] = s_rt.denoiseSetLayout;
	}
	if ( qvkAllocateDescriptorSets( vk.device, &allocInfo, sets ) != VK_SUCCESS ) {
		return qfalse;
	}
	for ( i = 0; i < RT_FRAMES; i++ ) {
		s_rt.frames[i].denoiseSet = sets[i];
		s_rt.frames[i].textureCount = -1;
		s_rt.frames[i].descValid = qfalse;
	}

	if ( compute ) {
		// the compute backend's trace: one compute shader
		if ( !RT_CreateComputePipeline( vk.modules.rt_trace, s_rt.rtPipelineLayout, &s_rt.rtPipeline,
				"compute path tracing" ) ) {
			return qfalse;
		}
	} else {
		// ray-tracing pipeline: raygen, the radiance, shadow and filter
		// misses, the radiance hit group and the filter rays' (RT_CreateSbt)
		VkPipelineShaderStageCreateInfo stages[8];
		VkRayTracingShaderGroupCreateInfoKHR groups[RT_SBT_GROUPS];
		VkRayTracingPipelineCreateInfoKHR pipelineInfo;
		const VkShaderStageFlagBits stageBits[8] = {
			VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR,
			VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
			VK_SHADER_STAGE_ANY_HIT_BIT_KHR, VK_SHADER_STAGE_ANY_HIT_BIT_KHR
		};
		const VkShaderModule modules[8] = {
			vk.modules.rt_rgen, vk.modules.rt_rmiss, vk.modules.rt_rmiss_shadow, vk.modules.rt_rmiss_filter,
			vk.modules.rt_rchit, vk.modules.rt_rahit, vk.modules.rt_rahit_filter, vk.modules.rt_rahit_shadow
		};

		Com_Memset( stages, 0, sizeof( stages ) );
		for ( i = 0; i < ARRAY_LEN( stages ); i++ ) {
			stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stages[i].stage = stageBits[i];
			stages[i].module = modules[i];
			stages[i].pName = "main";
		}
		Com_Memset( groups, 0, sizeof( groups ) );
		for ( i = 0; i < RT_SBT_GROUPS; i++ ) {
			groups[i].sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
			groups[i].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
			groups[i].generalShader = i;
			groups[i].closestHitShader = VK_SHADER_UNUSED_KHR;
			groups[i].anyHitShader = VK_SHADER_UNUSED_KHR;
			groups[i].intersectionShader = VK_SHADER_UNUSED_KHR;
		}
		groups[4].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
		groups[4].generalShader = VK_SHADER_UNUSED_KHR;
		groups[4].closestHitShader = 4;
		groups[4].anyHitShader = 5;
		groups[5].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
		groups[5].generalShader = VK_SHADER_UNUSED_KHR;
		groups[5].anyHitShader = 6;
		groups[6].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
		groups[6].generalShader = VK_SHADER_UNUSED_KHR;
		groups[6].closestHitShader = 4;
		groups[6].anyHitShader = 7;

		Com_Memset( &pipelineInfo, 0, sizeof( pipelineInfo ) );
		pipelineInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
		pipelineInfo.stageCount = ARRAY_LEN( stages );
		pipelineInfo.pStages = stages;
		pipelineInfo.groupCount = RT_SBT_GROUPS;
		pipelineInfo.pGroups = groups;
		pipelineInfo.maxPipelineRayRecursionDepth = 1;
		pipelineInfo.layout = s_rt.rtPipelineLayout;
		if ( qvkCreateRayTracingPipelinesKHR( vk.device, VK_NULL_HANDLE, vk.pipelineCache, 1, &pipelineInfo,
				NULL, &s_rt.rtPipeline ) != VK_SUCCESS ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create the path tracing pipeline\n" );
			return qfalse;
		}
		if ( !RT_CreateSbt() ) {
			ri.Printf( PRINT_ERROR, "Vulkan RT: failed to create the shader binding table\n" );
			return qfalse;
		}
	}

	if ( !RT_CreateComputePipeline( vk.modules.rt_denoise_temporal, s_rt.denoisePipelineLayout,
			&s_rt.temporalPipeline, "temporal denoise" ) ||
		!RT_CreateComputePipeline( vk.modules.rt_denoise_atrous, s_rt.denoisePipelineLayout,
			&s_rt.atrousPipeline, "spatial denoise" ) ||
		!RT_CreateComputePipeline( vk.modules.rt_composite, s_rt.denoisePipelineLayout,
			&s_rt.compositePipeline, "composite" ) ||
		!RT_CreateComputePipeline( vk.modules.rt_tonemap, s_rt.denoisePipelineLayout,
			&s_rt.tonemapPipeline, "tone mapping" ) ) {
		return qfalse;
	}
	if ( s_rt.tone.buffer == VK_NULL_HANDLE ) {
		// cleared by a fill, copied out for the host (RT_ToneMap)
		if ( !vk_rt_create_buffer( sizeof( rtToneBuffer_t ),
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, qfalse, "rt tone", &s_rt.tone ) ) {
			return qfalse;
		}
		s_rt.toneClear = qtrue;
	}

	if ( s_rt.dummy.buffer == VK_NULL_HANDLE ) {
		static const uint32_t zero[64] = { 0 };
		if ( !vk_rt_create_buffer( sizeof( zero ), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, qfalse,
				"rt empty", &s_rt.dummy ) ||
			!vk_rt_upload_buffer_data( &s_rt.dummy, zero, sizeof( zero ) ) ) {
			return qfalse;
		}
	}
	return qtrue;
}

static qboolean RT_UploadMaterials( rtFrame_t *frame )
{
	if ( frame->materialGeneration == s_rtMaterials.generation && frame->materials.mapped &&
		frame->uploadedMaterials == s_rtMaterials.numMaterials ) {
		return qtrue;
	}
	if ( !RT_EnsureMapped( &frame->materials, (VkDeviceSize)MAX( s_rtMaterials.numMaterials, 1u ) * sizeof( rtGpuMaterial_t ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt materials" ) ||
		!RT_EnsureMapped( &frame->stages, (VkDeviceSize)MAX( s_rtMaterials.numStages, 1u ) * sizeof( rtGpuStage_t ),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt stages" ) ) {
		return qfalse;
	}
	if ( s_rtMaterials.numMaterials ) {
		Com_Memcpy( frame->materials.mapped, s_rtMaterials.materials, s_rtMaterials.numMaterials * sizeof( rtGpuMaterial_t ) );
	}
	if ( s_rtMaterials.numStages ) {
		Com_Memcpy( frame->stages.mapped, s_rtMaterials.stages, s_rtMaterials.numStages * sizeof( rtGpuStage_t ) );
	}
	frame->materialGeneration = s_rtMaterials.generation;
	frame->uploadedMaterials = s_rtMaterials.numMaterials;
	frame->uploadedStages = s_rtMaterials.numStages;
	return qtrue;
}

/*
How an RTCW light material's stages treat what a surface drew
(tr_rtcw_light_backend.h draws each with the projected light): a GL_DST_COLOR
GL_ONE stage multiplies it by one plus the light (flamedlightshader has two),
a GL_ZERO GL_ONE_MINUS_SRC_COLOR stage by one minus it (negdlightshader).
False for a material with neither, whose light the tracer cannot follow.
*/
static qboolean RT_MaterialLightPasses( const shader_t *shader, uint32_t *brighten, uint32_t *darken )
{
	int i;

	*brighten = 0;
	*darken = 0;
	for ( i = 0; i < shader->numUnfoggedPasses && i < MAX_SHADER_STAGES; i++ ) {
		const shaderStage_t *stage = shader->stages[i];
		uint32_t blend;
		if ( !stage ) {
			break;
		}
		blend = stage->stateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
		if ( blend == ( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ONE ) ) {
			( *brighten )++;
		} else if ( blend == ( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) ) {
			( *darken )++;
		}
	}
	return ( *brighten || *darken ) ? qtrue : qfalse;
}

/*
A static map spot (renderercommon/tr_spot_cone.h) is lit from its origin,
not its segment's midpoint, and only inside its cone: its position is the
origin, its reach the segment's length plus the radius raster lights round
the segment, dir its axis and that length, and extra its cone's scale and
bias and that radius. rt_lighting.glsl measures raster's falloff from the
segment.
*/
static void RT_SpotDlight( const dlight_t *dl, rtGpuLight_t *light )
{
	vec3_t axis;
	float length;

	VectorSubtract( dl->origin2, dl->origin, axis );
	length = VectorNormalize( axis );
	if ( !( length > 0.0f ) ) {
		return;
	}
	VectorCopy( dl->origin, light->position );
	light->position[3] = dl->radius + length;
	VectorCopy( axis, light->dir );
	light->dir[3] = length;
	R_SpotConeScaleBias( dl->spotCosInner, dl->spotCosOuter, &light->extra[0], &light->extra[1] );
	light->extra[2] = dl->radius;
}

// Static lights (copied once per world into each frame's buffer), this
// frame's dynamic lights, then RTCW's light materials, which multiply what
// they reach instead of lighting it (rt_lighting.glsl
// rt_material_light_factor). Hashes what they show into s_rt.sceneHash.
static qboolean RT_UploadLights( rtFrame_t *frame )
{
	const uint32_t staticCount = s_rtLights.numLights;
	const float dlightScale = r_rt_dlight_scale ? MAX( 0.0f, r_rt_dlight_scale->value ) : 1.0f;
	const VkDeviceSize size = (VkDeviceSize)( staticCount + MAX_DLIGHTS + 1 ) * sizeof( rtGpuLight_t );
	rtGpuLight_t *dst;
	uint32_t count = 0;
	uint32_t additive = 0;
	uint32_t materials = 0;
	int i;

	if ( !frame->lights.mapped || frame->lights.buffer.capacity < size ) {
		// RT_EnsureMapped replaces the buffer: it holds no static lights yet
		frame->lightGeneration = (uint32_t)-1;
		frame->animatedValid = qfalse;
	}
	if ( !RT_EnsureMapped( &frame->lights, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, qfalse, qtrue, "rt lights" ) ) {
		return qfalse;
	}
	dst = (rtGpuLight_t *)frame->lights.mapped;
	if ( frame->lightGeneration != s_rtLights.generation ) {
		if ( staticCount ) {
			Com_Memcpy( dst, s_rtLights.lights, staticCount * sizeof( rtGpuLight_t ) );
		}
		frame->lightGeneration = s_rtLights.generation;
		frame->animatedValid = qfalse;
	}
	// the lights of shaders whose glow changes with time give what their
	// stages show at the view's clock (rt_lights.c RT_AnimateLights), or
	// their mean with r_rt_animated_lights 0; skip rewriting unchanged slots
	if ( s_rtLights.numAnimated ) {
		const qboolean animate = ( !r_rt_animated_lights || r_rt_animated_lights->integer ) ? qtrue : qfalse;
		const qboolean stale = ( !frame->animatedValid || frame->animatedEnabled != animate ||
			( animate && frame->animatedTime != backEnd.refdef.floatTime ) ) ? qtrue : qfalse;
		if ( stale && animate ) {
			RT_AnimateLights( backEnd.refdef.floatTime );
		}
		for ( i = 0; stale && i < (int)s_rtLights.numAnimated; i++ ) {
			const rtAnimatedLight_t *animated = &s_rtLights.animated[i];
			if ( animated->light < staticCount && animated->animation < s_rtLights.numAnimations ) {
				VectorScale( s_rtLights.lights[ animated->light ].color,
					animate ? s_rtLights.animations[ animated->animation ].scale : 1.0f, dst[ animated->light ].color );
			}
		}
		if ( stale ) {
			frame->animatedValid = qtrue;
			frame->animatedEnabled = animate;
			frame->animatedTime = backEnd.refdef.floatTime;
		}
	}
	for ( i = 0; i < (int)backEnd.refdef.num_dlights && count < MAX_DLIGHTS; i++ ) {
		const dlight_t *dl = &backEnd.refdef.dlights[i];
		rtGpuLight_t localLight;
		rtGpuLight_t *light = &localLight;
		// an additive Alice or F.A.K.K.2 client-game light lights a world or
		// brush-model surface from white, as the raster light pass does
		// (RB_RitualAdditiveWorldLight); every other light keeps the surface's
		// reflectance
		const qboolean additiveLight = ( dl->additive && dl->ritualRadius > 0.0f ) ? qtrue : qfalse;
		// raster's stand-ins for surface lights (r_surfaceLightProxies) are
		// lights the tracer already casts from the surfaces themselves
		if ( dl->sourceFlags & DLIGHT_SOURCE_SURFACE ) {
			continue;
		}
		// game code supplies these: reject a light that is not finite
		if ( dl->rtcwShader || !( dl->radius > 0.0f ) || !RT_FloatValid( dl->radius, RT_LIGHT_MAX_COORD ) ||
			!RT_Vec3Valid( dl->origin, RT_LIGHT_MAX_COORD ) || !RT_Vec3Valid( dl->color, RT_LIGHT_MAX_VALUE ) ||
			( dl->linear && !RT_Vec3Valid( dl->origin2, RT_LIGHT_MAX_COORD ) ) ) {
			continue;
		}
		Com_Memset( light, 0, sizeof( *light ) );
		if ( dl->linear ) {
			// a beam light: the midpoint stands in for the segment
			VectorAdd( dl->origin, dl->origin2, light->position );
			VectorScale( light->position, 0.5f, light->position );
		} else {
			VectorCopy( dl->origin, light->position );
		}
		light->position[3] = dl->radius;
		if ( dl->spot ) {
			RT_SpotDlight( dl, light );
		}
		VectorScale( dl->color, dlightScale, light->color );
		light->color[3] = (float)( RT_LIGHT_DLIGHT | RT_LIGHT_DYNAMIC | ( additiveLight ? RT_LIGHT_ADDITIVE : 0u ) );
		if ( additiveLight ) {
			additive++;
		}
		// not its radius: several games draw one a random size each frame
		// (Quake III's powerups and flags), which the still-frame average
		// can take
		s_rt.sceneHash = RT_HashWords( s_rt.sceneHash, light->position, 3 );
		s_rt.sceneHash = RT_HashWords( s_rt.sceneHash, light->color, 4 );
		dst[ staticCount + count ] = localLight;
		count++;
	}
	for ( i = 0; i < (int)backEnd.refdef.num_dlights && count + materials < MAX_DLIGHTS; i++ ) {
		const dlight_t *dl = &backEnd.refdef.dlights[i];
		rtGpuLight_t localLight;
		rtGpuLight_t *light = &localLight;
		uint32_t brighten, darken;
		if ( !dl->rtcwShader || !RT_MaterialLightPasses( dl->rtcwShader, &brighten, &darken ) ||
			!( dl->radius > 0.0f ) || !RT_FloatValid( dl->radius, RT_LIGHT_MAX_COORD ) ||
			!RT_Vec3Valid( dl->origin, RT_LIGHT_MAX_COORD ) || !RT_Vec3Valid( dl->color, RT_LIGHT_MAX_VALUE ) ) {
			continue;
		}
		Com_Memset( light, 0, sizeof( *light ) );
		VectorCopy( dl->origin, light->position );
		light->position[3] = dl->radius;
		VectorCopy( dl->color, light->color );
		light->color[3] = (float)RT_LIGHT_MATERIAL;
		light->extra[0] = (float)MIN( brighten, 8u );
		light->extra[1] = (float)MIN( darken, 8u );
		s_rt.sceneHash = RT_HashWords( s_rt.sceneHash, light, sizeof( *light ) / sizeof( uint32_t ) );
		dst[ staticCount + count + materials ] = localLight;
		materials++;
	}
	s_rt.numDlights = count;
	s_rt.numAdditiveLights = additive;
	s_rt.numMaterialLights = materials;
	return qtrue;
}

static void RT_BufferInfo( VkDescriptorBufferInfo *info, const vkRtBuffer_t *buffer )
{
	const vkRtBuffer_t *source = ( buffer && buffer->buffer != VK_NULL_HANDLE ) ? buffer : &s_rt.dummy;
	info->buffer = source->buffer;
	info->offset = 0;
	info->range = VK_WHOLE_SIZE;
}

static void RT_UpdateDescriptors( rtFrame_t *frame, uint32_t compositeSlot )
{
	VkWriteDescriptorSetAccelerationStructureKHR asInfo;
	VkDescriptorBufferInfo buffers[RT_BINDING_SW_COUNT];
	VkDescriptorImageInfo storage[RT_BINDING_COUNT];
	VkDescriptorImageInfo denoiseImages[RT_DN_COUNT][2];
	VkDescriptorBufferInfo toneInfo;
	VkDescriptorBufferInfo denoiseFrameInfo;
	VkWriteDescriptorSet writes[(int)RT_BINDING_SW_COUNT + (int)RT_DN_COUNT];
	VkDescriptorImageInfo *textures = s_vkRtDescriptorImageInfos;
	// the trace writes noisy outputs into filter_*[1], plus this frame's normal/depth and info
	const int outputs[RT_BINDING_OUT_INDIRECT - RT_BINDING_OUT_COLOR + 1] = {
		RT_IMG_FILTER_DIFFUSE + 1, RT_IMG_FILTER_SPECULAR + 1, RT_IMG_REFLECTANCE,
		RT_IMG_NORMAL_DEPTH + (int)s_rt.parity, RT_IMG_EMISSION, RT_IMG_MOTION,
		RT_IMG_INFO + (int)s_rt.parity, RT_IMG_FILTER_INDIRECT + 1
	};
	Vk_Sampler_Def samplerDef;
	uint32_t writeCount = 0;
	uint32_t i;
	// Refresh every binding whenever descriptor sets were allocated or any
	// backing RT buffer/image/AS was recreated, eliminating handle-reuse risk.
	const qboolean force = ( !frame->descValid || frame->descResourceGen != s_rt.resourceGeneration ) ? qtrue : qfalse;
	const qboolean sceneColorForce = ( force || frame->descColorAttachmentGen != s_vkColorAttachmentChanges ) ? qtrue : qfalse;
	// a new image, or an image whose view was replaced (vk_create_image)
	const qboolean texturesChanged = ( frame->textureCount != tr.numImages ||
		frame->textureViews != s_vkImageViewChanges ) ? qtrue : qfalse;

	if ( s_rt.sceneColorSampler == VK_NULL_HANDLE ) {
		Com_Memset( &samplerDef, 0, sizeof( samplerDef ) );
		samplerDef.gl_mag_filter = GL_NEAREST;
		samplerDef.gl_min_filter = GL_NEAREST;
		samplerDef.address_mode = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		samplerDef.max_lod_1_0 = qtrue;
		samplerDef.noAnisotropy = qtrue;
		s_rt.sceneColorSampler = vk_find_sampler( &samplerDef );
	}

	Com_Memset( writes, 0, sizeof( writes ) );
	if ( RT_Compute() ) {
		// the BVHs: the world's nodes where the TLAS would be, then the rest
		static const uint32_t bvhBindings[4] = {
			RT_BINDING_TLAS, RT_BINDING_SW_WORLD_TRIS, RT_BINDING_SW_DYNAMIC_NODES, RT_BINDING_SW_DYNAMIC_TRIS
		};
		RT_BufferInfo( &buffers[RT_BINDING_TLAS], &s_rt.worldBvhNodes );
		RT_BufferInfo( &buffers[RT_BINDING_SW_WORLD_TRIS], &s_rt.worldBvhTris );
		RT_BufferInfo( &buffers[RT_BINDING_SW_DYNAMIC_NODES], &frame->bvhNodes.buffer );
		RT_BufferInfo( &buffers[RT_BINDING_SW_DYNAMIC_TRIS], &frame->bvhTris.buffer );
		for ( i = 0; i < ARRAY_LEN( bvhBindings ); i++ ) {
			const uint32_t b = bvhBindings[i];
			if ( !force && frame->descRtBuffers[b] == buffers[b].buffer ) {
				continue;
			}
			frame->descRtBuffers[b] = buffers[b].buffer;
			writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[writeCount].dstSet = frame->rtSet;
			writes[writeCount].dstBinding = b;
			writes[writeCount].descriptorCount = 1;
			writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[writeCount].pBufferInfo = &buffers[b];
			writeCount++;
		}
	} else if ( force || frame->descTlas != frame->tlas.handle ) {
		frame->descTlas = frame->tlas.handle;
		Com_Memset( &asInfo, 0, sizeof( asInfo ) );
		asInfo.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
		asInfo.accelerationStructureCount = 1;
		asInfo.pAccelerationStructures = &frame->tlas.handle;
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].pNext = &asInfo;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = RT_BINDING_TLAS;
		writes[writeCount].descriptorCount = 1;
		writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
		writeCount++;
	}

	RT_BufferInfo( &buffers[RT_BINDING_WORLD_VERTICES], &s_rt.worldVertices );
	RT_BufferInfo( &buffers[RT_BINDING_WORLD_INDICES], &s_rt.worldIndices );
	RT_BufferInfo( &buffers[RT_BINDING_DYNAMIC_VERTICES], &frame->vertices.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_DYNAMIC_INDICES], &frame->indices.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_MATERIALS], &frame->materials.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_STAGES], &frame->stages.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_LIGHTS], &frame->lights.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_LIGHT_GRID], &s_rt.lightGrid );
	RT_BufferInfo( &buffers[RT_BINDING_LIGHT_INDICES], &s_rt.lightIndices );
	RT_BufferInfo( &buffers[RT_BINDING_FRAME], &frame->frame.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_DYNAMIC_PREVIOUS], &frame->previous.buffer );
	RT_BufferInfo( &buffers[RT_BINDING_PRIMITIVE_LIGHTS], &s_rt.primitiveLights );
	for ( i = RT_BINDING_WORLD_VERTICES; i <= RT_BINDING_FRAME; i++ ) {
		if ( !force && frame->descRtBuffers[i] == buffers[i].buffer ) {
			continue;
		}
		frame->descRtBuffers[i] = buffers[i].buffer;
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = i;
		writes[writeCount].descriptorCount = 1;
		writes[writeCount].descriptorType = ( i == RT_BINDING_FRAME ) ?
			VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[writeCount].pBufferInfo = &buffers[i];
		writeCount++;
	}
	if ( force || frame->descRtBuffers[RT_BINDING_DYNAMIC_PREVIOUS] != buffers[RT_BINDING_DYNAMIC_PREVIOUS].buffer ) {
		frame->descRtBuffers[RT_BINDING_DYNAMIC_PREVIOUS] = buffers[RT_BINDING_DYNAMIC_PREVIOUS].buffer;
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = RT_BINDING_DYNAMIC_PREVIOUS;
		writes[writeCount].descriptorCount = 1;
		writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[writeCount].pBufferInfo = &buffers[RT_BINDING_DYNAMIC_PREVIOUS];
		writeCount++;
	}
	if ( force || frame->descRtBuffers[RT_BINDING_PRIMITIVE_LIGHTS] != buffers[RT_BINDING_PRIMITIVE_LIGHTS].buffer ) {
		frame->descRtBuffers[RT_BINDING_PRIMITIVE_LIGHTS] = buffers[RT_BINDING_PRIMITIVE_LIGHTS].buffer;
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = RT_BINDING_PRIMITIVE_LIGHTS;
		writes[writeCount].descriptorCount = 1;
		writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[writeCount].pBufferInfo = &buffers[RT_BINDING_PRIMITIVE_LIGHTS];
		writeCount++;
	}

	if ( texturesChanged ) {
		for ( i = 0; i < RT_MAX_TEXTURES; i++ ) {
			const image_t *image = ( i < (uint32_t)tr.numImages ) ? tr.images[i] : NULL;
			if ( !image || image->view == VK_NULL_HANDLE ) {
				image = tr.whiteImage;
			}
			Com_Memset( &samplerDef, 0, sizeof( samplerDef ) );
			samplerDef.address_mode = image->wrapClampMode;
			if ( image->flags & IMGFLAG_MIPMAP ) {
				samplerDef.gl_mag_filter = gl_filter_max;
				samplerDef.gl_min_filter = gl_filter_min;
			} else {
				samplerDef.gl_mag_filter = GL_LINEAR;
				samplerDef.gl_min_filter = GL_LINEAR;
				samplerDef.noAnisotropy = qtrue;
			}
			textures[i].sampler = vk_find_sampler( &samplerDef );
			textures[i].imageView = image->view;
			textures[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = RT_BINDING_TEXTURES;
		writes[writeCount].descriptorCount = RT_MAX_TEXTURES;
		writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[writeCount].pImageInfo = textures;
		writeCount++;
		frame->textureCount = tr.numImages;
		frame->textureViews = s_vkImageViewChanges;
	}

	for ( i = 0; i < ARRAY_LEN( outputs ); i++ ) {
		const VkImageView view = s_rt.images[ outputs[i] ].view;
		if ( !force && frame->descRtImages[i] == view ) {
			continue;
		}
		frame->descRtImages[i] = view;
		storage[i].sampler = VK_NULL_HANDLE;
		storage[i].imageView = view;
		storage[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->rtSet;
		writes[writeCount].dstBinding = RT_BINDING_OUT_COLOR + i;
		writes[writeCount].descriptorCount = 1;
		writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writes[writeCount].pImageInfo = &storage[i];
		writeCount++;
	}

	// denoiser and composite
	Com_Memset( denoiseImages, 0, sizeof( denoiseImages ) );
	for ( i = 0; i < RT_DN_COUNT; i++ ) {
		uint32_t e;
		qboolean dirty;
		if ( i == RT_DN_TONE ) {
			RT_BufferInfo( &toneInfo, &s_rt.tone );
			if ( !force && frame->descDnTone == toneInfo.buffer ) {
				continue;
			}
			frame->descDnTone = toneInfo.buffer;
			writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[writeCount].dstSet = frame->denoiseSet;
			writes[writeCount].dstBinding = i;
			writes[writeCount].descriptorCount = 1;
			writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[writeCount].pBufferInfo = &toneInfo;
			writeCount++;
			continue;
		}
		if ( i == RT_DN_FRAME ) {
			RT_BufferInfo( &denoiseFrameInfo, &frame->frame.buffer );
			if ( !force && frame->descDnFrame == denoiseFrameInfo.buffer ) {
				continue;
			}
			frame->descDnFrame = denoiseFrameInfo.buffer;
			writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[writeCount].dstSet = frame->denoiseSet;
			writes[writeCount].dstBinding = i;
			writes[writeCount].descriptorCount = 1;
			writes[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			writes[writeCount].pBufferInfo = &denoiseFrameInfo;
			writeCount++;
			continue;
		}
		dirty = ( i == RT_DN_SCENE_COLOR ) ? sceneColorForce : force;
		for ( e = 0; e < s_rtDenoiseCount[i]; e++ ) {
			VkDescriptorImageInfo *info = &denoiseImages[i][e];
			info->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			if ( i == RT_DN_OUTPUT ) {
				info->imageView = s_rt.images[ RT_IMG_FILTER_SPECULAR + (int)( compositeSlot & 1u ) ].view;
			} else if ( i == RT_DN_SCENE_COLOR ) {
				info->sampler = s_rt.sceneColorSampler;
				info->imageView = vk.color_image_view;
				info->imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				if ( frame->descDnSceneSampler != info->sampler ) {
					dirty = qtrue;
				}
			} else {
				info->imageView = s_rt.images[ s_rtDenoiseImage[i] + (int)e ].view;
			}
			if ( frame->descDnImages[i][e] != info->imageView ) {
				dirty = qtrue;
			}
		}
		if ( !dirty ) {
			continue;
		}
		for ( e = 0; e < s_rtDenoiseCount[i]; e++ ) {
			frame->descDnImages[i][e] = denoiseImages[i][e].imageView;
		}
		if ( i == RT_DN_SCENE_COLOR ) {
			frame->descDnSceneSampler = denoiseImages[i][0].sampler;
		}
		writes[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[writeCount].dstSet = frame->denoiseSet;
		writes[writeCount].dstBinding = i;
		writes[writeCount].descriptorCount = s_rtDenoiseCount[i];
		writes[writeCount].descriptorType = ( i == RT_DN_SCENE_COLOR ) ?
			VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writes[writeCount].pImageInfo = denoiseImages[i];
		writeCount++;
	}

	frame->descValid = qtrue;
	frame->descResourceGen = s_rt.resourceGeneration;
	frame->descColorAttachmentGen = s_vkColorAttachmentChanges;
	if ( writeCount > 0 ) {
		qvkUpdateDescriptorSets( vk.device, writeCount, writes, 0, NULL );
	}
}

/*
====================================================================

Frame

====================================================================
*/

static float RT_Halton( uint32_t index, uint32_t base )
{
	float f = 1.0f;
	float r = 0.0f;
	while ( index > 0 ) {
		f /= (float)base;
		r += f * (float)( index % base );
		index /= base;
	}
	return r;
}

/*
The settings that change what a frame traces, by how often they have been
changed. A change starts the still-frame average and the denoiser's history
over: an average thousands of frames deep would otherwise take as many to
show it.
*/
static int RT_TraceSettingsCount( void )
{
	// r_dlightScale sizes the dynamic lights, which the scene hash leaves out
	const cvar_t *settings[] = {
		r_rt_lighting, r_rt_bounces, r_rt_indirect_strength, r_rt_emissive_scale, r_rt_sky_intensity,
		r_rt_sun_intensity, r_rt_specular, r_rt_mis, r_rt_dlight_scale, r_rt_iqm_skinning,
		r_rt_patch_shadows, r_dlightFalloff, r_dlightScale, r_rt_debug_light, r_rt_debug_light_mode,
		r_rt_emissive_light, r_rt_checkerboard, r_rt_camera, r_rt_indirect_divisor,
		r_liquidWarpScale, r_liquidRipples, r_rt_animated_lights, r_rt_parallax, r_rt_light_reuse
	};
	int count = 0;
	int i;

	for ( i = 0; i < (int)ARRAY_LEN( settings ); i++ ) {
		count += settings[i] ? settings[i]->modificationCount : 0;
	}
	return count;
}

/*
The fog the raster pass gives the traced view's surfaces (tr_rtcw_fog_vk.h):
RTCW's and Enemy Territory's global fog, or Alice's far plane. A traced
surface is never sky, a 2D draw or a blended stage, and the snooper view is
left to raster; a nofog material is marked RT_MF_NOFOG. The trace finds each
pixel's visibility and the composite blends toward the colour, so the fog
never enters the accumulated light.
*/
static fnRTCWFogDraw_t RT_ViewFog( void )
{
	fnRTCWFogDraw_t draw;
	int channel;

	if ( !R_GAME_HAS_RITUAL_VIEW( ri.gameId ) ) {
		return FnRTCWFogDraw( &backEnd.refdef.rtcwFog, qfalse, qfalse, qfalse, qfalse, qfalse, qtrue );
	}
	Com_Memset( &draw, 0, sizeof( draw ) );
	if ( backEnd.viewParms.aliceFarFog && backEnd.viewParms.aliceFarDistance > 0.0f &&
		backEnd.viewParms.aliceFarDistance < 1.0e9f ) {
		for ( channel = 0; channel < 3; channel++ ) {
			draw.color[channel] = Com_Clamp( 0.0f, 1.0f, backEnd.viewParms.aliceFarColor[channel] * tr.identityLight );
		}
		draw.color[3] = 1.0f;	// linear, from the eye out to the far plane's distance
		draw.params[1] = backEnd.viewParms.aliceFarDistance;
		draw.params[2] = 1.0f;
		draw.params[3] = 1.0f;	// radial
	}
	return draw;
}

static int RT_IndirectDivisor( void )
{
	const int requested = r_rt_indirect_divisor ? r_rt_indirect_divisor->integer : 0;
	const int minimum = requested ? MIN( MAX( requested, 1 ), 4 ) : ( RT_Compute() ? 2 : 1 );
	const float budget = r_rt_frame_budget_ms ? r_rt_frame_budget_ms->value : 0.0f;
	if ( s_rt.budgetMinimum != minimum || !( budget > 0.0f ) ) {
		s_rt.budgetMinimum = s_rt.budgetDivisor = minimum;
		s_rt.budgetCooldown = 45;
	}
	if ( s_rt.budgetCooldown > 0 ) s_rt.budgetCooldown--;
	if ( budget > 0.0f && s_rt.budgetSample && s_rt.budgetCooldown == 0 ) {
		const float ms = s_rt.gpuMs[0] + s_rt.gpuMs[1] + s_rt.gpuMs[2] + s_rt.gpuMs[3];
		s_rt.budgetDivisor = RT_BudgetDivisor( s_rt.budgetDivisor, minimum, ms, budget );
		s_rt.budgetCooldown = 45;
	}
	s_rt.budgetSample = qfalse;
	// A complete seed after cuts/resizes avoids dark holes at a new surface.
	return s_rt.historyValid ? s_rt.budgetDivisor : 1;
}

/*
The frame number the trace's random sequences and its indirect light's phase
follow (rt_indirect_sampling.glsl), and the denoiser's phase with them. It
reaches the trace as a float, which holds whole numbers exactly only below
2^24; wrapping at a multiple of 144 (divisible by 1, 2, 4, 9 and 16) keeps
checkerboard and sparse indirect phases seamless across the wrap.
*/
static uint32_t RT_FrameIndex( void )
{
	const uint32_t period = ( ( 1u << 23 ) / 144u ) * 144u;
	return (uint32_t)tr.frameCount % period;
}

/*
How the trace lays its 8 x 8 workgroups / launch tiles over the view
(rt_trace.comp and rt_main.rgen). Above indirect divisor 1, one pixel in each
divisor x divisor block traces a diffuse bounce a frame at the same phase.
Grouping pixels of matching phase into whole 8 x 8 tiles avoids warp divergence
on both the compute and hardware ray-tracing backends.
*/
static uint32_t RT_TraceGroupDivisor( qboolean bakedLighting )
{
	const int bounces = r_rt_bounces ? r_rt_bounces->integer : 1;
	const float strength = r_rt_indirect_strength ? r_rt_indirect_strength->value : 1.0f;
	if ( bakedLighting || bounces <= 0 || !( strength > 0.0f ) ) {
		return 1u;
	}
	return (uint32_t)Com_Clamp( 1, 4, s_rt.indirectDivisor );
}

static void RT_WriteFrameUniforms( rtFrame_t *frame, uint32_t classPrims[RT_CLASS_COUNT][4], qboolean weapon )
{
	// Assemble uniforms in cacheable stack memory so comparisons and read-modify-write
	// flags never read back from mapped GPU memory, then publish in one memcpy.
	rtFrameUniforms_t localU;
	rtFrameUniforms_t *u = &localU;
	const float tanX = tanf( DEG2RAD( backEnd.viewParms.fovX * 0.5f ) );
	const float tanY = tanf( DEG2RAD( backEnd.viewParms.fovY * 0.5f ) );
	// the lightmaps light the world only when asked (1); by default the
	// level's own lights do (RT_BuildLights)
	const qboolean bakedLighting = s_rtLights.mode == RT_LIGHTING_LIGHTMAPS ? qtrue : qfalse;
	const int settings = RT_TraceSettingsCount();
	qboolean still;
	int c;

	Com_Memset( u, 0, sizeof( *u ) );
	VectorCopy( backEnd.viewParms.or.origin, u->camOrigin );
	u->camOrigin[3] = tanX;
	VectorCopy( backEnd.viewParms.or.axis[0], u->camForward );
	u->camForward[3] = tanY;
	VectorScale( backEnd.viewParms.or.axis[1], -1.0f, u->camRight );
	u->camRight[3] = (float)s_rt.traceWidth;
	VectorCopy( backEnd.viewParms.or.axis[2], u->camUp );
	u->camUp[3] = (float)s_rt.traceHeight;

	if ( !s_rt.hasPrevCamera ) {
		Com_Memcpy( s_rt.prevOrigin, u->camOrigin, sizeof( s_rt.prevOrigin ) );
		Com_Memcpy( s_rt.prevForward, u->camForward, sizeof( s_rt.prevForward ) );
		Com_Memcpy( s_rt.prevRight, u->camRight, sizeof( s_rt.prevRight ) );
		Com_Memcpy( s_rt.prevUp, u->camUp, sizeof( s_rt.prevUp ) );
		s_rt.hasPrevCamera = qtrue;
		s_rt.accumulated = 0;
	} else {
		// Invalidate temporal history on camera teleports, cuts, or zoom/FOV changes.
		const float moveSq = DistanceSquared( s_rt.prevOrigin, u->camOrigin );
		const float lookDot = DotProduct( s_rt.prevForward, u->camForward );
		if ( moveSq > 256.0f * 256.0f || lookDot < 0.25f ||
			fabsf( s_rt.prevOrigin[3] - u->camOrigin[3] ) > 0.02f ||
			fabsf( s_rt.prevForward[3] - u->camForward[3] ) > 0.02f ) {
			s_rt.historyValid = qfalse;
			s_rt.accumulated = 0;
		}
	}
	if ( settings != s_rt.settingsCount ) {
		s_rt.settingsCount = settings;
		s_rt.historyValid = qfalse;
		s_rt.accumulated = 0;
	}
	// a view that has not moved and a scene whose clock has not advanced
	still = ( !memcmp( s_rt.prevOrigin, u->camOrigin, sizeof( s_rt.prevOrigin ) ) &&
		!memcmp( s_rt.prevForward, u->camForward, sizeof( s_rt.prevForward ) ) &&
		!memcmp( s_rt.prevRight, u->camRight, sizeof( s_rt.prevRight ) ) &&
		!memcmp( s_rt.prevUp, u->camUp, sizeof( s_rt.prevUp ) ) &&
		s_rt.accumulateTime == backEnd.refdef.floatTime && s_rt.historyValid ) ? qtrue : qfalse;
	// ... whose models and dynamic lights are as they were. One changed while
	// the clock stood still (a light switched off, a model hidden) starts the
	// average over, as a setting does; a scene that keeps changing is not
	// averaged, as a moving one is not.
	if ( still && s_rt.sceneHash != s_rt.prevSceneHash ) {
		still = qfalse;
		if ( s_rt.accumulated > 0 ) {
			s_rt.historyValid = qfalse;
		}
	}
	s_rt.prevSceneHash = s_rt.sceneHash;
	Com_Memcpy( u->prevCamOrigin, s_rt.prevOrigin, sizeof( s_rt.prevOrigin ) );
	Com_Memcpy( u->prevCamForward, s_rt.prevForward, sizeof( s_rt.prevForward ) );
	Com_Memcpy( u->prevCamRight, s_rt.prevRight, sizeof( s_rt.prevRight ) );
	Com_Memcpy( u->prevCamUp, s_rt.prevUp, sizeof( s_rt.prevUp ) );
	Com_Memcpy( s_rt.prevOrigin, u->camOrigin, sizeof( s_rt.prevOrigin ) );
	Com_Memcpy( s_rt.prevForward, u->camForward, sizeof( s_rt.prevForward ) );
	Com_Memcpy( s_rt.prevRight, u->camRight, sizeof( s_rt.prevRight ) );
	Com_Memcpy( s_rt.prevUp, u->camUp, sizeof( s_rt.prevUp ) );
	s_rt.accumulateTime = backEnd.refdef.floatTime;

	if ( still && r_rt_accumulate && r_rt_accumulate->integer ) {
		if ( s_rt.accumulated < 65535u ) {
			s_rt.accumulated++;
		}
	} else {
		s_rt.accumulated = 0;
	}

	// sun: the map compiler's q3map_sun (RT_FindSun, validated there), in
	// lightmap units
	if ( s_rtLights.sunValid ) {
		const float sunScale = ( r_rt_sun_intensity ? MAX( 0.0f, r_rt_sun_intensity->value ) : 1.0f ) *
			s_rtLights.scale;
		VectorCopy( s_rtLights.sunDirection, u->sunDirection );
		u->sunDirection[3] = cosf( DEG2RAD( 0.5f ) );
		VectorScale( s_rtLights.sunLight, sunScale, u->sunColor );
		if ( s_rtLights.sunDeviance > 0.0f && s_rtLights.sunSamples > 1 ) {
			u->sunShape[0] = s_rtLights.sunDeviance;
			u->sunShape[1] = 1.0f / (float)s_rtLights.sunSamples;
		}
		u->flags[0] |= RT_FRAME_SUN;
	}

	u->time[0] = (float)backEnd.refdef.floatTime;
	u->time[1] = (float)RT_FrameIndex();
	u->liquidParams[0] = R_LiquidWaveTime( backEnd.refdef.floatTime );
	u->liquidParams[1] = r_liquidWarpScale ? Com_Clamp( 0.0f, 2.0f, r_liquidWarpScale->value ) : 1.0f;
	{
		int i, count = 0;
		for ( i = 0; i < backEnd.refdef.numLiquidInteractions && count < 8; i++ ) {
			const liquidInteraction_t *ring = &backEnd.refdef.liquidInteractions[i];
			float age, life;
			if ( !R_LiquidInteractionActive( ring, backEnd.refdef.time ) ) continue;
			age = (float)( backEnd.refdef.time - ring->time ) * 0.001f;
			life = 1.0f - age * ( 1000.0f / LIQUID_IMPULSE_LIFETIME_MSEC );
			VectorCopy( ring->origin, u->liquidImpulses[count] );
			u->liquidImpulses[count][3] = ring->radius + age * LIQUID_RIPPLE_EXPAND_SPEED;
			u->liquidAmplitudes[count / 4][count & 3] = ring->strength * life *
				( r_liquidRipples ? Com_Clamp( 0.0f, 2.0f, r_liquidRipples->value ) : 1.0f );
			count++;
		}
		u->liquidParams[2] = (float)count;
	}
	VectorCopy( s_rtLights.gridOrigin, u->lightGridOrigin );
	u->lightGridOrigin[3] = s_rtLights.cellSize > 0.0f ? 1.0f / s_rtLights.cellSize : 0.0f;
	if ( s_rt.lightGrid.buffer != VK_NULL_HANDLE ) {
		u->lightGridDims[0] = (uint32_t)s_rtLights.dims[0];
		u->lightGridDims[1] = (uint32_t)s_rtLights.dims[1];
		u->lightGridDims[2] = (uint32_t)s_rtLights.dims[2];
		u->lightGridDims[3] = s_rtLights.numLights;
	}
	u->params0[0] = r_rt_indirect_strength ? MAX( 0.0f, r_rt_indirect_strength->value ) : 1.0f;
	u->params0[1] = r_rt_emissive_scale ? MAX( 0.0f, r_rt_emissive_scale->value ) : 1.0f;
	u->params0[2] = 0.05f;		// roughness floor
	u->params0[3] = r_rt_sky_intensity ? MAX( 0.0f, r_rt_sky_intensity->value ) : 1.0f;
	u->params1[0] = tr.identityLight;
	s_rt.indirectDivisor = RT_IndirectDivisor();
	u->params1[1] = (float)s_rt.indirectDivisor;
	u->params1[2] = 64.0f;		// radiance clamp
	u->params1[3] = 2.0f * tanY / (float)MAX( 1u, s_rt.traceHeight );
	u->flags[0] |= ( bakedLighting ? RT_FRAME_BAKED_LIGHTING : 0u ) |
		( ( r_rt_light_reuse && r_rt_light_reuse->integer ) ? RT_FRAME_LIGHT_REUSE : 0u ) |
		( weapon ? RT_FRAME_WEAPON : 0u ) |
		( s_rt.worldTriangles[RT_PART_FILTER] ? RT_FRAME_FILTERS : 0u ) |
		( s_rtLights.q3map2 ? RT_FRAME_Q3MAP2 : 0u ) |
		( vk_scene_linear_enabled() ? RT_FRAME_SCENE_LINEAR : 0u ) |
		( ( RT_LightingCamera( s_rtLights.mode ) == RT_CAMERA_LINEAR && !vk_scene_linear_enabled() ) ?
			RT_FRAME_LINEAR_LIGHT : 0u ) |
		( ( !r_rt_specular || r_rt_specular->integer ) ? RT_FRAME_SPECULAR : 0u ) |
		( ( !r_rt_mis || r_rt_mis->integer ) ? RT_FRAME_MIS : 0u ) |
		( s_rt.accumulated > 0 ? RT_FRAME_ACCUMULATE : 0u ) |
		( ( !r_rt_parallax || r_rt_parallax->integer ) ? RT_FRAME_PARALLAX : 0u ) |
		( s_rt.numAdditiveLights ? RT_FRAME_ADDITIVE_LIGHTS : 0u );
	// the compute backend traces the bounce in a checkerboard by default: its
	// incoherent rays cost it twice what the primary view does
	{
		const int checkerboard = r_rt_checkerboard ? r_rt_checkerboard->integer : 0;
		// Seed a complete history after a cut/resize; a missing tile has no
		// observation to reconstruct yet.
		if ( s_rt.historyValid && ( checkerboard == 1 ||
			( checkerboard == 0 && RT_Compute() && s_rt.indirectDivisor == 1 ) ) ) {
			u->flags[0] |= RT_FRAME_CHECKERBOARD;
		}
	}
	u->flags[1] = r_rt_bounces ? (uint32_t)Com_Clamp( 0, 4, r_rt_bounces->integer ) : 1u;
	u->flags[2] = r_rt_debug_visualizer ? (uint32_t)MAX( 0, r_rt_debug_visualizer->integer ) : 0u;
	u->flags[3] = s_rt.numDlights;
	u->counts[0] = s_rtMaterials.numMaterials;
	u->counts[1] = s_rtMaterials.numStages;
	u->counts[2] = s_rtLights.numLights + s_rt.numDlights;
	u->counts[3] = s_rtLights.numLights;
	for ( c = 0; c < RT_CLASS_COUNT; c++ ) {
		u->classPrims[c][0] = classPrims[c][0];
		u->classPrims[c][1] = classPrims[c][1];
	}
	VectorCopy( s_rtLights.ambient, u->ambient );
	VectorCopy( s_rtLights.minLight, u->minLight[0] );
	VectorCopy( s_rtLights.minVertexLight, u->minLight[1] );
	VectorCopy( s_rtLights.minGridLight, u->minLight[2] );
	Com_Memcpy( u->skyImages, s_rt.skyImages, sizeof( u->skyImages ) );
	// q3map2's sky light, or the sky's own colour: the light samples reach
	// the sky, not the bounces
	if ( s_rtLights.mode == RT_LIGHTING_EMITTERS ) {
		// an even sky's colour, or the gain on the sky's images
		// (RT_FindSkyLightColor)
		if ( s_rtLights.skyColor[3] > 0.5f ) {
			VectorCopy( s_rtLights.skyColor, u->skyLight );
			u->skyLight[3] = 1.0f;
		} else {
			VectorSet( u->skyLight, 1.0f, 1.0f, 1.0f );
		}
		u->flags[0] |= RT_FRAME_SKY_RADIANCE;
		u->skyImages[1][3] |= RT_SKY_LIGHTS;
	} else if ( s_rtLights.skyLightIterations >= 2 ) {
		VectorScale( s_rtLights.skyLight, s_rtLights.scale, u->skyLight );
		u->skyLight[3] = (float)s_rtLights.skyLightIterations;
		u->skyImages[1][3] |= RT_SKY_LIGHTS;
	}
	// the dynamic lights' falloff, as the raster light pass eases it
	// (tr_shade.c VK_SetLightParams), and RTCW's light materials after them
	u->dlightShape[0] = r_dlightFalloff ? Com_Clamp( 0.0f, 1.0f, r_dlightFalloff->value ) : 1.0f;
	u->materialLights[0] = s_rtLights.numLights + s_rt.numDlights;
	u->materialLights[1] = s_rt.numMaterialLights;
	// r_rt_debug_light: one light alone (its number + 1; 0 for all), and what
	// of it to show
	u->materialLights[2] = ( r_rt_debug_light && r_rt_debug_light->integer >= 0 &&
		(uint32_t)r_rt_debug_light->integer < u->materialLights[0] ) ? (uint32_t)r_rt_debug_light->integer + 1u : 0u;
	u->materialLights[3] = r_rt_debug_light_mode ? (uint32_t)Com_Clamp( 0, 3, r_rt_debug_light_mode->integer ) : 0u;
	{
		const fnRTCWFogDraw_t fog = RT_ViewFog();
		Com_Memcpy( u->fogColor, fog.color, sizeof( u->fogColor ) );
		Com_Memcpy( u->fogParams, fog.params, sizeof( u->fogParams ) );
	}
	if ( s_rt.accumulated > 0 ) {
		// jitter the pixel footprint so accumulation also anti-aliases (avoid index 0)
		const uint32_t haltonIndex = ( s_rt.accumulated & 1023u ) ? ( s_rt.accumulated & 1023u ) : 1024u;
		u->jitter[0] = RT_Halton( haltonIndex, 2 ) - 0.5f;
		u->jitter[1] = RT_Halton( haltonIndex, 3 ) - 0.5f;
	}
	u->jitter[2] = (float)s_rt.accumulated;
	// the compute backend's instances (RT_RecordComputeScene) and launch grouping
	u->swInfo[0] = frame->swInstanceCount;
	s_rt.traceGroupDivisor = RT_TraceGroupDivisor( bakedLighting );
	u->swInfo[1] = s_rt.traceGroupDivisor;
	Com_Memcpy( u->swInstances, frame->swInstances, sizeof( u->swInstances ) );
	Com_Memcpy( frame->frame.mapped, &localU, sizeof( localU ) );
}

static void RT_ImageBarrier( VkImageMemoryBarrier *barrier, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
	VkAccessFlags srcAccess, VkAccessFlags dstAccess )
{
	Com_Memset( barrier, 0, sizeof( *barrier ) );
	barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier->oldLayout = oldLayout;
	barrier->newLayout = newLayout;
	barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier->image = image;
	barrier->subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier->subresourceRange.levelCount = 1;
	barrier->subresourceRange.layerCount = 1;
	barrier->srcAccessMask = srcAccess;
	barrier->dstAccessMask = dstAccess;
}

static void RT_ComputeBarrier( VkCommandBuffer cmd, VkPipelineStageFlags srcStage )
{
	VkMemoryBarrier barrier;
	Com_Memset( &barrier, 0, sizeof( barrier ) );
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	qvkCmdPipelineBarrier( cmd, srcStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL );
}

static void RT_Dispatch( VkCommandBuffer cmd, VkPipeline pipeline, const rtDenoisePush_t *push, uint32_t width, uint32_t height )
{
	qvkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline );
	qvkCmdPushConstants( cmd, s_rt.denoisePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof( *push ), push );
	qvkCmdDispatch( cmd, ( width + 7 ) / 8, ( height + 7 ) / 8, 1 );
}

/*
The tone mapper's passes (rt_tonemap.comp), after the denoiser and before
the composite reads its curve: this frame's histogram, then the curve fitted
to it, which adapts toward it by the real time since the last (the game's
time stands still under timescale 0). A cleared buffer fits its first curve
at once.
*/
static void RT_ToneMap( VkCommandBuffer cmd, rtFrame_t *frame, const rtDenoisePush_t *push )
{
	const int64_t nowUs = vk_rt_now_microseconds();
	const qboolean readback = ( r_rt_perf_timing && r_rt_perf_timing->integer ) ? qtrue : qfalse;
	rtDenoisePush_t tone = *push;

	// what this slot's last frame left, its fence waited for
	if ( frame->toneWritten && frame->tone.mapped ) {
		const rtToneBuffer_t *state = (const rtToneBuffer_t *)frame->tone.mapped;
		if ( state->frames ) {
			s_rt.toneMeteredLog = state->adaptedLog;
			Com_Memcpy( s_rt.toneCurve, state->curve, sizeof( s_rt.toneCurve ) );
			s_rt.toneRead = qtrue;
		}
	}
	frame->toneWritten = qfalse;
	frame->toneCleared = s_rt.toneClear;

	if ( s_rt.toneClear ) {
		VkMemoryBarrier barrier;
		// WAR hazard guard: prior frame's compute/transfer reads on s_rt.tone
		// must finish before transfer-filling it to zero.
		Com_Memset( &barrier, 0, sizeof( barrier ) );
		barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL );
		qvkCmdFillBuffer( cmd, s_rt.tone.buffer, 0, VK_WHOLE_SIZE, 0 );
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &barrier, 0, NULL, 0, NULL );
		s_rt.toneClear = qfalse;
		s_rt.toneTimeUs = nowUs;
	}

	qvkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_rt.tonemapPipeline );
	tone.view[2] = RT_TONE_PASS_HISTOGRAM;
	qvkCmdPushConstants( cmd, s_rt.denoisePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof( tone ), &tone );
	qvkCmdDispatch( cmd, ( s_rt.traceWidth + 15 ) / 16, ( s_rt.traceHeight + 15 ) / 16, 1 );
	RT_ComputeBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );

	// seconds since the last curve, the adaptation's speed, and the
	// display's range in stops
	tone.view[2] = RT_TONE_PASS_CURVE;
	tone.params[0] = s_rt.toneTimeUs > 0 ? Com_Clamp( 0.0f, 1.0f,
		(float)( (double)( nowUs - s_rt.toneTimeUs ) * 1e-6 ) ) : 0.0f;
	tone.params[1] = r_rt_exposure_speed ? Com_Clamp( 0.0f, 100.0f, r_rt_exposure_speed->value ) : 1.0f;
	tone.params[2] = r_rt_tonemap_range ? Com_Clamp( 1.0f, 16.0f, r_rt_tonemap_range->value ) : 7.0f;
	tone.params[3] = 0.0f;
	qvkCmdPushConstants( cmd, s_rt.denoisePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof( tone ), &tone );
	qvkCmdDispatch( cmd, 1, 1, 1 );
	s_rt.toneTimeUs = nowUs;

	// Copy state back to host only when perf/tone telemetry reporting is active.
	if ( readback && RT_EnsureMapped( &frame->tone, sizeof( rtToneBuffer_t ), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			qfalse, qfalse, "rt tone readback" ) ) {
		VkMemoryBarrier barrier;
		VkBufferCopy region;
		Com_Memset( &barrier, 0, sizeof( barrier ) );
		barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 1, &barrier, 0, NULL, 0, NULL );
		region.srcOffset = 0;
		region.dstOffset = 0;
		region.size = sizeof( rtToneBuffer_t );
		qvkCmdCopyBuffer( cmd, s_rt.tone.buffer, frame->tone.buffer.buffer, 1, &region );
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
			0, 1, &barrier, 0, NULL, 0, NULL );
		frame->toneWritten = qtrue;
	}
	RT_ComputeBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );
}

/*
GPU timing: five timestamps per frame slot around the scene build, trace,
denoiser and composite. A slot's results are read when it is reused, after
vk_begin_frame waited for its fence, so reading never stalls.
*/
static qboolean RT_TimingEnabled( void )
{
	if ( vk.timestampValidBits == 0 || !( vk.rt.gpu_timestamp_period_ns > 0.0f ) ) {
		return qfalse;
	}
	return ( ( r_rt_perf_timing && r_rt_perf_timing->integer ) ||
		( r_rt_frame_budget_ms && r_rt_frame_budget_ms->value > 0.0f ) ) ? qtrue : qfalse;
}

static void RT_TimingBegin( VkCommandBuffer cmd, uint32_t slot )
{
	if ( !RT_TimingEnabled() ) {
		return;
	}
	if ( s_rt.timingPool == VK_NULL_HANDLE ) {
		VkQueryPoolCreateInfo info;
		Com_Memset( &info, 0, sizeof( info ) );
		info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		info.queryType = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount = RT_FRAMES * RT_TIMING_QUERIES;
		if ( qvkCreateQueryPool( vk.device, &info, NULL, &s_rt.timingPool ) != VK_SUCCESS ) {
			return;
		}
		Com_Memset( s_rt.timingWritten, 0, sizeof( s_rt.timingWritten ) );
	}
	if ( s_rt.timingWritten[slot] ) {
		uint64_t stamps[RT_TIMING_QUERIES];
		if ( qvkGetQueryPoolResults( vk.device, s_rt.timingPool, slot * RT_TIMING_QUERIES, RT_TIMING_QUERIES,
				sizeof( stamps ), stamps, sizeof( uint64_t ), VK_QUERY_RESULT_64_BIT ) == VK_SUCCESS ) {
			const uint64_t validMask = vk.timestampValidBits >= 64u ? ~0ULL : ( ( 1ULL << vk.timestampValidBits ) - 1ULL );
			const float toMs = vk.rt.gpu_timestamp_period_ns * 1e-6f;
			int i;
			for ( i = 0; i < RT_TIMING_STAGES; i++ ) {
				const float ms = (float)( ( stamps[i + 1] - stamps[i] ) & validMask ) * toMs;
				s_rt.gpuMs[i] = s_rt.gpuMs[i] * 0.9f + ms * 0.1f;
			}
			s_rt.budgetSample = qtrue;
			RT_FrameStatsAdd( &s_rt.gpuFrameStats,
				(float)( ( stamps[RT_TIMING_STAGES] - stamps[0] ) & validMask ) * toMs );
		}
	}
	qvkCmdResetQueryPool( cmd, s_rt.timingPool, slot * RT_TIMING_QUERIES, RT_TIMING_QUERIES );
	// Marked true only after stamp 4 is recorded so an aborted frame never
	// exposes unrecorded timestamps to qvkGetQueryPoolResults.
	s_rt.timingWritten[slot] = qfalse;
}

static void RT_TimingStamp( VkCommandBuffer cmd, uint32_t slot, uint32_t index, VkPipelineStageFlagBits stage )
{
	if ( s_rt.timingPool == VK_NULL_HANDLE || !RT_TimingEnabled() ) {
		return;
	}
	qvkCmdWriteTimestamp( cmd, stage, s_rt.timingPool, slot * RT_TIMING_QUERIES + index );
	if ( index == RT_TIMING_QUERIES - 1 ) {
		s_rt.timingWritten[slot] = qtrue;
	}
}

static void RT_TimingReport( void )
{
	const int interval = r_rt_perf_timing && r_rt_perf_timing->integer == 2 ? 1 :
		( r_rt_perf_interval ? MAX( 1, r_rt_perf_interval->integer ) : 120 );
	if ( !r_rt_perf_timing || !r_rt_perf_timing->integer ) {
		return;
	}
	if ( ++s_rt.timingReports % interval == 0 ) {
		float p50, p95, p99;
		RT_FrameStatsPercentiles( &s_rt.gpuFrameStats, &p50, &p95, &p99 );
		ri.Printf( PRINT_ALL, "Vulkan RT GPU p50/p95/p99: %.2f/%.2f/%.2f ms (%u frames)\n",
			p50, p95, p99, s_rt.gpuFrameStats.count );
		ri.Printf( PRINT_ALL, "Vulkan RT quality: %s backend, direct %ux%u, indirect divisor %d, budget %.2f ms%s\n",
			RT_Compute() ? "compute" : "hardware", s_rt.traceWidth, s_rt.traceHeight, s_rt.indirectDivisor,
			r_rt_frame_budget_ms ? r_rt_frame_budget_ms->value : 0.0f,
			s_rt.indirectDivisor == 4 ? " (minimum indirect density)" : "" );
		ri.Printf( PRINT_ALL, "Vulkan RT timing: gpu build %.2f trace %.2f denoise %.2f composite %.2f = %.2f ms, cpu %.2f ms, %ux%u, "
			"%u still frames\n",
			s_rt.gpuMs[0], s_rt.gpuMs[1], s_rt.gpuMs[2], s_rt.gpuMs[3],
			s_rt.gpuMs[0] + s_rt.gpuMs[1] + s_rt.gpuMs[2] + s_rt.gpuMs[3], s_rt.cpuMs,
			s_rt.traceWidth, s_rt.traceHeight, s_rt.accumulated );
		ri.Printf( PRINT_ALL, "Vulkan RT cpu: extract %.2f, scene %.2f, rest %.2f ms; triangles traced dynamic %u, weapon %u, body %u\n",
			s_rt.cpuStageMs[0], s_rt.cpuStageMs[1], s_rt.cpuStageMs[2],
			s_rt.dynamicTriangles[0][0] + s_rt.dynamicTriangles[0][1], s_rt.dynamicTriangles[1][0] + s_rt.dynamicTriangles[1][1],
			s_rt.dynamicTriangles[2][0] + s_rt.dynamicTriangles[2][1] );
		if ( RT_Compute() ) {
			ri.Printf( PRINT_ALL, "Vulkan RT acceleration: %u dynamic builds, %u refits (all current-frame vertices)\n",
				s_rt.bvhBuilds, s_rt.bvhRefits );
		} else {
			ri.Printf( PRINT_ALL, "Vulkan RT acceleration: %u dynamic BLAS builds, %u updates (all current-frame vertices)\n",
				s_rt.blasBuilds, s_rt.blasUpdates );
		}
		ri.Printf( PRINT_ALL, "Vulkan RT geometry cache: %llu exact-pose hits, %llu extractions, IQM scratch %u influences\n",
			(unsigned long long)s_rtGeometryHits, (unsigned long long)s_rtGeometryMisses, s_rtIqmScratchCount );
		if ( s_rt.toneActive && s_rt.toneRead ) {
			// where the curve takes light 4 and 2 stops either side of the
			// metered luminance, in log2 display luminance before the bias
			const float stops[5] = { -4.0f, -2.0f, 0.0f, 2.0f, 4.0f };
			float mapped[5];
			int i;
			for ( i = 0; i < 5; i++ ) {
				const float x = Com_Clamp( 0.0f, (float)( RT_TONE_BINS - 1 ),
					( s_rt.toneMeteredLog + stops[i] - RT_TONE_LOG_MIN ) *
					( (float)RT_TONE_BINS / ( RT_TONE_LOG_MAX - RT_TONE_LOG_MIN ) ) );
				const int left = (int)x;
				const int right = MIN( left + 1, RT_TONE_BINS - 1 );
				mapped[i] = s_rt.toneCurve[left] + ( s_rt.toneCurve[right] - s_rt.toneCurve[left] ) * ( x - (float)left );
			}
			ri.Printf( PRINT_ALL, "Vulkan RT tone: metered luminance %.4g (%.2f stops); curve at -4 -2 0 +2 +4 stops: "
				"%.2f %.2f %.2f %.2f %.2f\n", exp2f( s_rt.toneMeteredLog ), s_rt.toneMeteredLog,
				mapped[0], mapped[1], mapped[2], mapped[3], mapped[4] );
		}
	}
}

// A traced frame that cannot be drawn says why, once per reason and session.
static qboolean RT_FrameFailed( uint32_t reason, const char *what )
{
	if ( !( s_rt.loggedFailures & ( 1u << reason ) ) ) {
		s_rt.loggedFailures |= 1u << reason;
		ri.Printf( PRINT_WARNING, "Vulkan RT: %s; the frame is not traced\n", what );
	}
	return qfalse;
}

static qboolean RT_TraceFrame( void )
{
	rtFrame_t *frame = &s_rt.frames[ vk.cmd_index % RT_FRAMES ];
	const uint32_t slot = (uint32_t)( vk.cmd_index % RT_FRAMES );
	const int64_t cpuStart = vk_rt_now_microseconds();
	int64_t cpuExtract = 0, cpuScene = 0;
	VkCommandBuffer cmd = vk.cmd->command_buffer;
	uint32_t classPrims[RT_CLASS_COUNT][4];
	uint32_t instanceCount = 0;
	rtDenoisePush_t push;
	VkRect2D view;
	qboolean weapon;
	qboolean denoise;
	qboolean tonemap;
	uint32_t debugView;
	uint32_t iterations;
	uint32_t compositeSlot;
	uint32_t it;
	int i;

	if ( s_rt.failed ) {
		return RT_FrameFailed( 7, "its pipelines failed earlier" );
	}
	if ( s_rt.historyValid && ( tr.frameCount - s_rt.lastTracedFrame ) > 1 ) {
		// One or more frames were skipped (menu/portal/pause); reprojection is stale.
		s_rt.historyValid = qfalse;
		s_rt.hasPrevCamera = qfalse;
	}
	if ( ( r_rt_lighting && r_rt_lighting->modified ) || ( r_rt_emissive_light && r_rt_emissive_light->modified ) ||
		( r_rt_camera && r_rt_camera->modified ) ) {
		// the lights, and which shaders are lights, are built for one mode,
		// and a glowing shader's light for one camera's units: a world built,
		// or tried, with the old ones is built again with new materials. This
		// comes before the settings below that only drop the world, which
		// would hide that one was built. Before any world, the materials the
		// raster passes made follow the settings as they are.
		if ( !( s_rt.worldReady || s_rt.failedWorld ) || vk_rt_wait_for_inflight_frames( "RT lighting change" ) ) {
			if ( r_rt_lighting ) {
				r_rt_lighting->modified = qfalse;
			}
			if ( r_rt_emissive_light ) {
				r_rt_emissive_light->modified = qfalse;
			}
			if ( r_rt_camera ) {
				r_rt_camera->modified = qfalse;
			}
			if ( s_rt.worldReady || s_rt.failedWorld ) {
				RT_MaterialsFree();
				s_rt.worldReady = qfalse;
				RT_RetryWorld();
				for ( i = 0; i < RT_FRAMES; i++ ) {
					s_rt.frames[i].materialGeneration = (uint32_t)-1;
				}
			}
		}
	}
	if ( r_rt_patch_shadows && r_rt_patch_shadows->modified ) {
		// which world surfaces cast shadows is part of the world's BLASes
		r_rt_patch_shadows->modified = qfalse;
		s_rt.worldReady = qfalse;
		RT_RetryWorld();
	}
	if ( s_rt.defaultShader != tr.defaultShader ) {
		// the renderer restarted: shaders, images and the world are new
		s_rt.worldReady = qfalse;
		RT_RetryWorld();
		s_rt.defaultShader = tr.defaultShader;
		for ( i = 0; i < RT_FRAMES; i++ ) {
			s_rt.frames[i].textureCount = -1;
			s_rt.frames[i].materialGeneration = (uint32_t)-1;
		}
	}
	if ( s_rt.rtPipeline == VK_NULL_HANDLE || s_rt.compositePipeline == VK_NULL_HANDLE ) {
#ifdef FNTECH3_RENDERER_PROFILE_H
		comProfileToken_t profRtPipe;
		qboolean pipeOk;
		R_ProfileBegin( &profRtPipe, COM_PROF_CAT_LOAD, "load.render.rt_ensure_pipelines",
			RT_Compute() ? "compute" : "hw_rt", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
		pipeOk = RT_EnsurePipelines();
		R_ProfileEnd( &profRtPipe, 1u, 0u, 0, 0, pipeOk ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_ERROR );
		if ( !pipeOk ) {
			s_rt.failed = qtrue;
			return RT_FrameFailed( 8, "its pipelines could not be created" );
		}
#else
		if ( !RT_EnsurePipelines() ) {
			s_rt.failed = qtrue;
			return RT_FrameFailed( 8, "its pipelines could not be created" );
		}
#endif
	}
	RT_ViewRect( &view );
	if ( !RT_EnsureImages( view.extent.width, view.extent.height ) ) {
		return RT_FrameFailed( 0, "its images could not be created" );
	}
	if ( !s_rt.worldReady || s_rt.world != tr.world ) {
		// A world that failed is not built again every frame, each time after
		// waiting for the GPU, but after a wait that doubles each time it
		// fails, up to about a minute: a 32-bit client's address space can be
		// too fragmented just after a map loads and free enough later.
		// vk_rt_primary_view_eligible leaves the views to raster meanwhile; a
		// new map, a restart or a setting the world is built for tries at once.
		if ( RT_WorldRetryPending() ) {
			return RT_FrameFailed( 9, "its world could not be built" );
		}
		if ( !vk_rt_wait_for_inflight_frames( "RT world build" ) ) {
			return RT_FrameFailed( 10, "the frames in flight could not be waited for to build its world" );
		}
		if ( !RT_BuildWorld() ) {
			const int now = ri.Milliseconds();
			s_rt.worldRetryDelay = s_rt.failedWorld == tr.world ? MIN( MAX( s_rt.worldRetryDelay * 2, 500 ), 64000 ) : 500;
			s_rt.worldRetryTime = now + s_rt.worldRetryDelay;
			s_rt.failedWorld = tr.world;
			ri.Printf( PRINT_DEVELOPER, "Vulkan RT: world build failed; trying again in %d ms\n", s_rt.worldRetryDelay );
			return RT_FrameFailed( 9, "its world could not be built" );
		}
		if ( s_rt.failedWorld ) {
			ri.Printf( PRINT_ALL, "Vulkan RT: the world was built at a later try\n" );
		}
		RT_RetryWorld();
		s_rt.historyValid = qfalse;
		s_rt.toneClear = qtrue;
	}
	cpuExtract = vk_rt_now_microseconds();
	if ( !RT_ExtractDynamic() ) {
		return RT_FrameFailed( 1, "the scene's models could not be extracted" );
	}
	cpuExtract = vk_rt_now_microseconds() - cpuExtract;
	if ( !RT_UploadMaterials( frame ) ) {
		return RT_FrameFailed( 2, "its materials could not be uploaded" );
	}
	if ( !RT_EnsureMapped( &frame->frame, sizeof( rtFrameUniforms_t ), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, qfalse, qfalse,
			"rt frame" ) ) {
		return RT_FrameFailed( 3, "its uniform buffer could not be created" );
	}

	vk_end_render_pass();
	RT_TimingBegin( cmd, slot );
	RT_TimingStamp( cmd, slot, 0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT );

	Com_Memset( classPrims, 0, sizeof( classPrims ) );
	cpuScene = vk_rt_now_microseconds();
	// from here this frame records into its slot (RT_FrameDiscarded)
	frame->tracedFrame = tr.frameCount;
	if ( !RT_RecordSceneBuild( frame, cmd, &instanceCount, classPrims ) ) {
		vk_begin_main_render_pass_load();
		return RT_FrameFailed( 4, "its scene could not be built" );
	}
	cpuScene = vk_rt_now_microseconds() - cpuScene;
	if ( instanceCount == 0 ) {
		vk_begin_main_render_pass_load();
		return RT_FrameFailed( 5, "its scene is empty" );
	}
	if ( !RT_UploadLights( frame ) ) {
		vk_begin_main_render_pass_load();
		return RT_FrameFailed( 6, "its lights could not be uploaded" );
	}
	weapon = ( s_rt.dynamicTriangles[1][0] + s_rt.dynamicTriangles[1][1] > 0 ) ? qtrue : qfalse;
	s_rt.parity ^= 1u;
	debugView = r_rt_debug_visualizer ? (uint32_t)Com_Clamp( 0, 13, r_rt_debug_visualizer->integer ) : 0u;
	denoise = ( !r_rt_denoise || r_rt_denoise->integer ) ? qtrue : qfalse;
	// Debug views 4 (noisy irradiance) and 13 (shadow response) read the raw
	// noisy outputs aliased onto filter_*[1], so skip a-trous passes for them.
	iterations = ( denoise && debugView != 4u && debugView != 13u ) ?
		(uint32_t)( r_rt_denoise_iterations ? Com_Clamp( 0, 6, r_rt_denoise_iterations->integer ) : 4 ) : 0u;
	compositeSlot = ( iterations & 1u ) ^ 1u;

	RT_WriteFrameUniforms( frame, classPrims, weapon );
	RT_UpdateDescriptors( frame, compositeSlot );
	{
		const float total = vk_rt_elapsed_ms( cpuStart, vk_rt_now_microseconds() );
		const float extract = (float)cpuExtract * 0.001f;
		const float scene = (float)cpuScene * 0.001f;
		s_rt.cpuMs = s_rt.cpuMs * 0.9f + total * 0.1f;
		s_rt.cpuStageMs[0] = s_rt.cpuStageMs[0] * 0.9f + extract * 0.1f;
		s_rt.cpuStageMs[1] = s_rt.cpuStageMs[1] * 0.9f + scene * 0.1f;
		s_rt.cpuStageMs[2] = s_rt.cpuStageMs[2] * 0.9f + MAX( 0.0f, total - extract - scene ) * 0.1f;
	}
	RT_TimingStamp( cmd, slot, 1, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT );

	// the previous frame's passes read and wrote these images
	{
		VkImageMemoryBarrier barriers[1];
		VkMemoryBarrier memory;
		Com_Memset( &memory, 0, sizeof( memory ) );
		memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memory.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		memory.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		// the raster frame is sampled by the composite
		RT_ImageBarrier( &barriers[0], vk.color_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT );
		qvkCmdPipelineBarrier( cmd,
			RT_TraceStage() | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			RT_TraceStage() | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &memory, 0, NULL, ARRAY_LEN( barriers ), barriers );
	}

	if ( RT_Compute() ) {
		// divisor x divisor workgroups to every square of 8 * divisor pixels
		// (RT_TraceGroupDivisor); the edges' reach past the view
		const uint32_t divisor = MAX( 1u, s_rt.traceGroupDivisor );
		const uint32_t span = 8u * divisor;
		qvkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_rt.rtPipeline );
		qvkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_rt.rtPipelineLayout, 0, 1,
			&frame->rtSet, 0, NULL );
		qvkCmdDispatch( cmd, divisor * ( ( s_rt.traceWidth + span - 1 ) / span ),
			divisor * ( ( s_rt.traceHeight + span - 1 ) / span ), 1 );
	} else {
		const uint32_t divisor = MAX( 1u, s_rt.traceGroupDivisor );
		const uint32_t span = 8u * divisor;
		const uint32_t launchW = divisor > 1u ? divisor * ( ( s_rt.traceWidth + span - 1 ) / span ) * 8u : s_rt.traceWidth;
		const uint32_t launchH = divisor > 1u ? divisor * ( ( s_rt.traceHeight + span - 1 ) / span ) * 8u : s_rt.traceHeight;
		qvkCmdBindPipeline( cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, s_rt.rtPipeline );
		qvkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, s_rt.rtPipelineLayout, 0, 1,
			&frame->rtSet, 0, NULL );
		qvkCmdTraceRaysKHR( cmd, &s_rt.sbtRaygen, &s_rt.sbtMiss, &s_rt.sbtHit, &s_rt.sbtCallable,
			launchW, launchH, 1 );
	}
	RT_TimingStamp( cmd, slot, 2, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT );
	RT_ComputeBarrier( cmd, RT_TraceStage() );

	// denoise: temporal accumulation, then a-trous iterations
	push.traceSize[0] = (float)s_rt.traceWidth;
	push.traceSize[1] = (float)s_rt.traceHeight;
	push.traceSize[2] = 1.0f / (float)s_rt.traceWidth;
	push.traceSize[3] = 1.0f / (float)s_rt.traceHeight;
	push.outputSize[0] = (float)s_rt.outputWidth;
	push.outputSize[1] = (float)s_rt.outputHeight;
	push.outputSize[2] = 1.0f / (float)s_rt.outputWidth;
	push.outputSize[3] = 1.0f / (float)s_rt.outputHeight;
	// Direct shadows and indirect light use different response times. A slow
	// frame must not turn a short lighting response into seconds of history.
	{
		const int64_t nowUs = vk_rt_now_microseconds();
		const float elapsed = s_rt.temporalTimeUs > 0 ?
			(float)( (double)( nowUs - s_rt.temporalTimeUs ) * 1e-6 ) : 1.0f / 60.0f;
		push.params[0] = s_rt.accumulated > 0 ? 0.0f : Com_Clamp( 0.0005f, 0.25f, elapsed );
		s_rt.temporalTimeUs = nowUs;
	}
	push.params[1] = 4.0f;		// luminance edge stop (sigma)
	push.params[2] = 64.0f;		// normal edge stop (power)
	push.params[3] = 1.0f;		// depth edge stop
	push.state[0] = s_rt.parity;
	push.state[1] = 0u;
	push.state[2] = 1u;
	push.state[3] = ( ( s_rt.historyValid && denoise ) ? 1u : 0u ) | ( denoise ? 0u : 4u );
	// the history's length rides in a half float, whole up to 2048
	push.extra[0] = s_rt.accumulated > 0 ? 2048u : 128u;
	push.extra[1] = debugView;
	push.extra[2] = iterations;
	push.view[3] = (uint32_t)s_rt.indirectDivisor | ( ( RT_FrameIndex() %
		(uint32_t)( s_rt.indirectDivisor * s_rt.indirectDivisor ) ) << 8 );
	// Light in a map compiler's units is shown as it was traced: the light a
	// surface receives times its colour, as the engine shows a surface's
	// light, an SDR scene keeping the engine's lightmap ceiling on it.
	// Linear light is seen through a camera, as Q2RTX's is: its tone mapper,
	// or r_rt_exposure's fixed exposure and a filmic knee, unless a tone
	// mapper follows this pass.
	// exposure[3] carries invObScale so gamma.frag's overbright multiply does
	// not double-expose and clip camera-mapped outputs.
	tonemap = qfalse;
	{
		const int camera = RT_LightingCamera( s_rtLights.mode );
		const qboolean sceneLinear = vk_scene_linear_enabled();
		const float obScale = ( vk.fboActive && tr.overbrightBits > 0 ) ? (float)( 1 << tr.overbrightBits ) : 1.0f;
		const float invObScale = sceneLinear ? ( 1.0f / obScale ) :
			( obScale > 1.0f ? powf( 1.0f / obScale, r_gamma ? Com_Clamp( 0.5f, 3.0f, r_gamma->value ) : 1.0f ) : 1.0f );
		push.extra[3] = ( !sceneLinear && camera != RT_CAMERA_LINEAR ) ? RT_COMPOSITE_SHOULDER : 0u;
		if ( sceneLinear ) {
			push.extra[3] |= RT_COMPOSITE_LINEAR;
		}
		push.exposure[0] = (float)RT_EXPOSURE_NONE;
		push.exposure[1] = 1.0f;
		push.exposure[2] = 1.0f;
		push.exposure[3] = invObScale;
		if ( camera == RT_CAMERA_LINEAR ) {
			const float fixed = r_rt_exposure ? r_rt_exposure->value : 0.0f;
			if ( fixed > 0.0f ) {
				push.exposure[0] = (float)RT_EXPOSURE_FIXED;
				push.exposure[1] = fixed;
				if ( !sceneLinear ) {
					push.extra[3] |= RT_COMPOSITE_KNEE;
				}
			} else {
				push.exposure[0] = (float)RT_EXPOSURE_AUTO;
				push.exposure[1] = r_rt_exposure_bias ? Com_Clamp( -8.0f, 8.0f, r_rt_exposure_bias->value ) : 0.0f;
				push.exposure[2] = r_rt_tonemap_curve ? Com_Clamp( 0.0f, 1.0f, r_rt_tonemap_curve->value ) : 0.5f;
				tonemap = qtrue;
			}
		}
		{
			const fnRTCWFogDraw_t fog = RT_ViewFog();
			Com_Memcpy( push.fog, fog.color, sizeof( push.fog ) );
			if ( sceneLinear ) {
				const float invIdent = tr.identityLight > 0.0f ? ( 1.0f / tr.identityLight ) : 1.0f;
				for ( i = 0; i < 3; i++ ) {
					const float c = MAX( 0.0f, push.fog[i] * invIdent );
					push.fog[i] = powf( c, 2.2f ) * invObScale;
				}
			}
		}
	}
	// a curve fitted before the tone mapper last stopped is stale
	if ( tonemap && !s_rt.toneActive ) {
		s_rt.toneClear = qtrue;
	}
	s_rt.toneActive = tonemap;
	push.view[0] = (uint32_t)view.offset.x;
	push.view[1] = (uint32_t)view.offset.y;
	// the temporal pass's random dither of averages (rt_half_dither);
	// the tone mapper's passes put theirs here
	push.view[2] = RT_FrameIndex();

	qvkCmdBindDescriptorSets( cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_rt.denoisePipelineLayout, 0, 1,
		&frame->denoiseSet, 0, NULL );
	RT_Dispatch( cmd, s_rt.temporalPipeline, &push, s_rt.traceWidth, s_rt.traceHeight );
	for ( it = 0; it < iterations; it++ ) {
		RT_ComputeBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );
		push.state[1] = it;
		push.state[2] = 1u << it;
		// Never feed spatially blurred pass-0 output back into temporal history:
		// temporal history keeps unbiased accumulated samples, preventing
		// spatial-feedback darkening on moving views.
		push.state[3] = 0u;
		RT_Dispatch( cmd, s_rt.atrousPipeline, &push, s_rt.traceWidth, s_rt.traceHeight );
	}
	RT_TimingStamp( cmd, slot, 3, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT );
	RT_ComputeBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );
	if ( tonemap && ( debugView == 0u || debugView == 10u ) ) {
		RT_ToneMap( cmd, frame, &push );
	}
	RT_Dispatch( cmd, s_rt.compositePipeline, &push, s_rt.outputWidth, s_rt.outputHeight );
	s_rt.historyValid = qtrue;

	// composite (aliased onto filter_specular[compositeSlot]) -> scene colour
	{
		VkImage compositeImage = s_rt.images[ RT_IMG_FILTER_SPECULAR + compositeSlot ].image;
		VkImageMemoryBarrier barriers[2];
		VkImageBlit blit;
		RT_ImageBarrier( &barriers[0], compositeImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT );
		RT_ImageBarrier( &barriers[1], vk.color_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT );
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, NULL, 0, NULL, 2, barriers );

		Com_Memset( &blit, 0, sizeof( blit ) );
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.layerCount = 1;
		blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.dstSubresource.layerCount = 1;
		blit.srcOffsets[1].x = (int32_t)s_rt.outputWidth;
		blit.srcOffsets[1].y = (int32_t)s_rt.outputHeight;
		blit.srcOffsets[1].z = 1;
		blit.dstOffsets[0].x = view.offset.x;
		blit.dstOffsets[0].y = view.offset.y;
		blit.dstOffsets[1].x = view.offset.x + (int32_t)s_rt.outputWidth;
		blit.dstOffsets[1].y = view.offset.y + (int32_t)s_rt.outputHeight;
		blit.dstOffsets[1].z = 1;
		qvkCmdBlitImage( cmd, compositeImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			vk.color_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST );

		RT_ImageBarrier( &barriers[0], compositeImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
			VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT );
		RT_ImageBarrier( &barriers[1], vk.color_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT );
		qvkCmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			0, 0, NULL, 0, NULL, 2, barriers );
	}

	RT_TimingStamp( cmd, slot, 4, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT );
	RT_TimingReport();
	vk_begin_main_render_pass_load();

	if ( !s_rt.loggedActive ) {
		ri.Printf( PRINT_ALL, "Vulkan RT primary dispatch validation: path tracer traced %ux%u, composite copied to scene color; shading=native_rt, tracing=%s\n",
			s_rt.traceWidth, s_rt.traceHeight, RT_Compute() ? "compute" : "ray_tracing_pipeline" );
		s_rt.loggedActive = qtrue;
	}
	s_rt.lastTracedFrame = tr.frameCount;
	vk.rt.dispatchValid = qtrue;
	vk.rt.lastFrameBuilt = tr.frameCount;
	vk.rt.stats.dispatch_count++;
	return qtrue;
}

/*
====================================================================

Lifetime

====================================================================
*/

static void RT_DestroyFrame( rtFrame_t *frame )
{
	int c;
	RT_DestroyMapped( &frame->vertices );
	RT_DestroyMapped( &frame->indices );
	RT_DestroyMapped( &frame->materials );
	RT_DestroyMapped( &frame->stages );
	RT_DestroyMapped( &frame->frame );
	RT_DestroyMapped( &frame->instances );
	RT_DestroyMapped( &frame->lights );
	RT_DestroyMapped( &frame->previous );
	frame->lightGeneration = (uint32_t)-1;
	frame->animatedValid = qfalse;
	frame->descValid = qfalse;
	s_rt.resourceGeneration++;
	for ( c = 0; c < RT_DYNAMIC_CLASSES; c++ ) {
		vk_rt_destroy_as( &frame->blas[c].as );
		if ( frame->blas[c].topology ) RT_HostFree( frame->blas[c].topology );
		Com_Memset( &frame->blas[c], 0, sizeof( frame->blas[c] ) );
	}
	vk_rt_destroy_as( &frame->tlas );
	vk_rt_destroy_buffer( &frame->scratch );
	RT_DestroyMapped( &frame->bvhNodes );
	RT_DestroyMapped( &frame->bvhTris );
	RT_DestroyMapped( &frame->tone );
	frame->toneWritten = qfalse;
	frame->swInstanceCount = 0;
	frame->materialGeneration = (uint32_t)-1;
	frame->uploadedMaterials = 0;
	frame->uploadedStages = 0;
	frame->textureCount = -1;
	frame->tlasScratchSize = 0;
	frame->tlasInstanceCapacity = 0;
}

/*
The frame's recorded commands were thrown away (vk_resize_geometry_buffer
resets the command buffer to grow the raster geometry buffers), and the next
frame records into the same slot. What the trace recorded never ran: its
acceleration structure builds, tone mapper clear and readback, timestamps,
and the history and motion it wrote, so nothing may build on them.
*/
static void RT_FrameDiscarded( void )
{
	const uint32_t slot = (uint32_t)( vk.cmd_index % RT_FRAMES );
	rtFrame_t *frame = &s_rt.frames[slot];

	if ( frame->tracedFrame != tr.frameCount ) {
		return;
	}
	frame->tracedFrame = -1;
	RT_AbandonDynamicBlases( frame );
	frame->toneWritten = qfalse;
	if ( frame->toneCleared ) {
		s_rt.toneClear = qtrue;
		frame->toneCleared = qfalse;
	}
	s_rt.timingWritten[slot] = qfalse;
	s_rt.historyValid = qfalse;
	s_rt.hasPrevCamera = qfalse;
	s_rt.prevSceneHash = 0;
	s_rt.lastTracedFrame = -100;
}

// Tracing cannot succeed until something changes: its pipelines failed, or
// this map's world could not be built and is not to be tried yet
// (RT_TraceFrame)
static qboolean RT_TraceUnavailable( void )
{
	return ( s_rt.failed || RT_WorldRetryPending() ) ? qtrue : qfalse;
}

static void RT_MarkDeviceError( void )
{
	s_rt.failed = qtrue;
	s_rt.historyValid = qfalse;
	s_rt.hasPrevCamera = qfalse;
}

static void RT_InvalidateShader( const shader_t *shader )
{
	int i;

	if ( !s_rt.worldReady && !s_rtMaterials.numMaterials ) {
		return;
	}
	if ( shader && !RT_MaterialReferencesShader( shader ) ) {
		return;
	}
	if ( !vk_rt_wait_for_inflight_frames( "RT shader remap" ) ) {
		RT_MarkDeviceError();
		return;
	}
	RT_MaterialsFree();
	s_rt.worldReady = qfalse;
	RT_RetryWorld();
	s_rt.historyValid = qfalse;
	for ( i = 0; i < RT_FRAMES; i++ ) {
		s_rt.frames[i].materialGeneration = (uint32_t)-1;
	}
}

// Drop the world and the per-frame scene; pipelines and images stay.
static void RT_InvalidateScene( void )
{
	int i;
	RT_GeometryCacheClear();
	RT_HostFree( s_rtIqmScratch );
	s_rtIqmScratch = NULL;
	s_rtIqmScratchCount = 0;
	RT_IhvScratchFree();
	RT_MOHAAScratchFree();
	RT_DestroyWorld();
	RT_BvhFree( &s_rt.bvh );
	vk_rt_destroy_buffer( &s_rt.lightGrid );
	vk_rt_destroy_buffer( &s_rt.lightIndices );
	s_rt.worldReady = qfalse;
	s_rt.world = NULL;
	RT_RetryWorld();
	RT_LightsFree();
	for ( i = 0; i < RT_FRAMES; i++ ) {
		VkDescriptorSet rtSet = s_rt.frames[i].rtSet;
		VkDescriptorSet denoiseSet = s_rt.frames[i].denoiseSet;
		RT_DestroyFrame( &s_rt.frames[i] );
		s_rt.frames[i].rtSet = rtSet;
		s_rt.frames[i].denoiseSet = denoiseSet;
	}
	s_rt.hasPrevCamera = qfalse;
	s_rt.historyValid = qfalse;
	for ( i = 0; i < RT_DYNAMIC_CLASSES; i++ ) {
		rtDynamicBvh_t *cache = &s_rt.dynamicBvh[i];
		RT_BvhFree( &cache->bvh );
		if ( cache->indices ) RT_HostFree( cache->indices );
		Com_Memset( cache, 0, sizeof( *cache ) );
	}
	s_rt.bvhBuilds = s_rt.bvhRefits = 0;
	s_rt.blasBuilds = s_rt.blasUpdates = 0;
	RT_MotionFree( &s_rt.motion[0] );
	RT_MotionFree( &s_rt.motion[1] );
	RT_MaterialsFree();
}

static void RT_Shutdown( void )
{
	int i;

	RT_InvalidateScene();
	RT_DestroyImages();
	for ( i = 0; i < RT_FRAMES; i++ ) {
		s_rt.frames[i].rtSet = VK_NULL_HANDLE;
		s_rt.frames[i].denoiseSet = VK_NULL_HANDLE;
	}
	if ( s_rt.rtPipeline != VK_NULL_HANDLE ) {
		qvkDestroyPipeline( vk.device, s_rt.rtPipeline, NULL );
	}
	if ( s_rt.temporalPipeline != VK_NULL_HANDLE ) {
		qvkDestroyPipeline( vk.device, s_rt.temporalPipeline, NULL );
	}
	if ( s_rt.atrousPipeline != VK_NULL_HANDLE ) {
		qvkDestroyPipeline( vk.device, s_rt.atrousPipeline, NULL );
	}
	if ( s_rt.compositePipeline != VK_NULL_HANDLE ) {
		qvkDestroyPipeline( vk.device, s_rt.compositePipeline, NULL );
	}
	if ( s_rt.tonemapPipeline != VK_NULL_HANDLE ) {
		qvkDestroyPipeline( vk.device, s_rt.tonemapPipeline, NULL );
	}
	if ( s_rt.rtPipelineLayout != VK_NULL_HANDLE ) {
		qvkDestroyPipelineLayout( vk.device, s_rt.rtPipelineLayout, NULL );
	}
	if ( s_rt.denoisePipelineLayout != VK_NULL_HANDLE ) {
		qvkDestroyPipelineLayout( vk.device, s_rt.denoisePipelineLayout, NULL );
	}
	if ( s_rt.rtSetLayout != VK_NULL_HANDLE ) {
		qvkDestroyDescriptorSetLayout( vk.device, s_rt.rtSetLayout, NULL );
	}
	if ( s_rt.denoiseSetLayout != VK_NULL_HANDLE ) {
		qvkDestroyDescriptorSetLayout( vk.device, s_rt.denoiseSetLayout, NULL );
	}
	if ( s_rt.pool != VK_NULL_HANDLE ) {
		qvkDestroyDescriptorPool( vk.device, s_rt.pool, NULL );
	}
	vk_rt_destroy_buffer( &s_rt.sbt );
	vk_rt_destroy_buffer( &s_rt.dummy );
	vk_rt_destroy_buffer( &s_rt.tone );
	if ( s_rt.timingPool != VK_NULL_HANDLE ) {
		qvkDestroyQueryPool( vk.device, s_rt.timingPool, NULL );
	}
	for ( i = 0; i < RT_DYNAMIC_CLASSES; i++ ) {
		vk_rt_cpu_geometry_free( &s_rt.dynamic[i] );
	}
	if ( s_rt.partition ) {
		RT_HostFree( s_rt.partition );
	}
	RT_BvhFree( &s_rt.bvh );
	Com_Memset( &s_rt, 0, sizeof( s_rt ) );
}

/*
==================
vk_rt_pick_f

r_rt_pick x y z dx dy dz: the traced world surface a ray meets first, with
its material, hit point, normal and BSP lightmap coordinates. A diagnostic
for comparing traced shading with the map's baked result.
==================
*/
void vk_rt_pick_f( void )
{
	vkRtCpuGeometry_t geometry;
	vec3_t origin, dir;
	float bestT = 1e30f;
	uint32_t best = (uint32_t)-1;
	float bestU = 0.0f, bestV = 0.0f;
	uint32_t t;
	int i;

	if ( ri.Cmd_Argc() == 1 && s_rt.hasPrevCamera ) {
		// the last traced view's centre
		for ( i = 0; i < 3; i++ ) {
			origin[i] = s_rt.prevOrigin[i];
			dir[i] = s_rt.prevForward[i];
		}
	} else if ( ri.Cmd_Argc() < 7 ) {
		ri.Printf( PRINT_ALL, "usage: r_rt_pick [x y z dx dy dz] (no arguments: the traced view's centre)\n" );
		return;
	} else {
		for ( i = 0; i < 3; i++ ) {
			origin[i] = Q_atof( ri.Cmd_Argv( i + 1 ) );
			dir[i] = Q_atof( ri.Cmd_Argv( i + 4 ) );
		}
	}
	if ( VectorNormalize( dir ) == 0.0f || !RT_ExtractWorld( &geometry ) ) {
		ri.Printf( PRINT_ALL, "r_rt_pick: no world or no direction\n" );
		return;
	}
	for ( t = 0; t + 2 < geometry.numIndices; t += 3 ) {
		const float *a = geometry.vertices[ geometry.indices[t + 0] ].xyz;
		const float *b = geometry.vertices[ geometry.indices[t + 1] ].xyz;
		const float *c = geometry.vertices[ geometry.indices[t + 2] ].xyz;
		vec3_t e1, e2, p, q, s;
		float det, inv, u, v, dist;

		// Moller-Trumbore, both faces
		VectorSubtract( b, a, e1 );
		VectorSubtract( c, a, e2 );
		CrossProduct( dir, e2, p );
		det = DotProduct( e1, p );
		if ( fabsf( det ) < 1e-8f ) {
			continue;
		}
		inv = 1.0f / det;
		VectorSubtract( origin, a, s );
		u = DotProduct( s, p ) * inv;
		if ( u < 0.0f || u > 1.0f ) {
			continue;
		}
		CrossProduct( s, e1, q );
		v = DotProduct( dir, q ) * inv;
		if ( v < 0.0f || u + v > 1.0f ) {
			continue;
		}
		dist = DotProduct( e2, q ) * inv;
		if ( dist > 0.01f && dist < bestT ) {
			bestT = dist;
			best = t;
			bestU = u;
			bestV = v;
		}
	}
	if ( best == (uint32_t)-1 ) {
		ri.Printf( PRINT_ALL, "r_rt_pick: no traced surface along the ray\n" );
	} else {
		const vkRtPackedVertex_t *a = &geometry.vertices[ geometry.indices[best + 0] ];
		const vkRtPackedVertex_t *b = &geometry.vertices[ geometry.indices[best + 1] ];
		const vkRtPackedVertex_t *c = &geometry.vertices[ geometry.indices[best + 2] ];
		const float w = 1.0f - bestU - bestV;
		const uint32_t material = a->materialIndex;
		const rtMaterialInfo_t *info = material < s_rtMaterials.numMaterials ? &s_rtMaterials.info[material] : NULL;
		vec3_t hit;
		VectorMA( origin, bestT, dir, hit );
		ri.Printf( PRINT_ALL, "r_rt_pick: %s (material %u, owner %d, flags 0x%x) at %.1f %.1f %.1f, distance %.1f,"
			" normal %.2f %.2f %.2f, lightmap st %.4f %.4f, vertex colour %08x\n",
			info && info->shader ? info->shader->name : "?", material, info ? (int)info->owner : -1,
			material < s_rtMaterials.numMaterials ? s_rtMaterials.materials[material].flags : 0u,
			hit[0], hit[1], hit[2], bestT, a->normal[0], a->normal[1], a->normal[2],
			w * a->lightmapData[0] + bestU * b->lightmapData[0] + bestV * c->lightmapData[0],
			w * a->lightmapData[1] + bestU * b->lightmapData[1] + bestV * c->lightmapData[1], a->color );
		{
			// where the base texture's s and t grow, as a normal map leans
			// (rt_path.glsl rt_shading)
			const float s1 = b->texCoord[0] - a->texCoord[0], t1 = b->texCoord[1] - a->texCoord[1];
			const float s2 = c->texCoord[0] - a->texCoord[0], t2 = c->texCoord[1] - a->texCoord[1];
			const float det = s1 * t2 - s2 * t1;
			vec3_t e1, e2, sdir, tdir;
			VectorSubtract( b->xyz, a->xyz, e1 );
			VectorSubtract( c->xyz, a->xyz, e2 );
			if ( fabsf( det ) > 1e-12f ) {
				for ( i = 0; i < 3; i++ ) {
					sdir[i] = ( e1[i] * t2 - e2[i] * t1 ) / det;
					tdir[i] = ( e2[i] * s1 - e1[i] * s2 ) / det;
				}
				VectorNormalize( sdir );
				VectorNormalize( tdir );
				ri.Printf( PRINT_ALL, "r_rt_pick: texture s grows along %.3f %.3f %.3f, t along %.3f %.3f %.3f\n",
					sdir[0], sdir[1], sdir[2], tdir[0], tdir[1], tdir[2] );
			}
		}
		if ( info && info->shader ) {
			const uint32_t marker = (uint32_t)( a->lightmapData[3] + 0.5f );
			ri.Printf( PRINT_ALL, "r_rt_pick: shader surface flags 0x%x, contents 0x%x, sky %d, sun %d, "
				"surface light %.1f, lightmap %d, q3map's light %s\n",
				info->shader->surfaceFlags, info->shader->contentFlags, info->shader->isSky,
				info->shader->rtSunValid, info->shader->surfaceLight, info->shader->lightmapIndex,
				( marker & RT_MARK_FILTER ) ? "passes filtered" : ( marker & RT_MARK_NOSHADOW ) ? "passes" : "stops" );
			if ( info->shader->rtNormalMap || info->shader->rtMaterialMap ) {
				ri.Printf( PRINT_ALL, "r_rt_pick: stage %d takes normal map %s, material map %s\n",
					info->shader->rtMaterialStage,
					info->shader->rtNormalMap ? info->shader->rtNormalMap->imgName : "none",
					info->shader->rtMaterialMap ? info->shader->rtMaterialMap->imgName : "none" );
			}
		}
	}
	vk_rt_cpu_geometry_free( &geometry );
}

/*
====================================================================

Draw-surface ownership for the raster passes

====================================================================
*/

rtSurfaceOwner_t vk_rt_surface_owner( int entityNum, const shader_t *shader, int fogNum, int surfaceType )
{
	uint32_t material;
	rtOwner_t owner;
	qboolean world = ( entityNum == REFENTITYNUM_WORLD ) ? qtrue : qfalse;

	if ( vk.caps.activeRtMode != VK_RT_MODE_PATH_TRACING || s_rt.failed ) {
		return RT_SURFACE_RASTER;
	}
	switch ( surfaceType ) {
	case SF_FACE:
	case SF_GRID:
	case SF_TRIANGLES:
		break;
	case SF_MD3:
	case SF_MDR:
	case SF_IQM:
	case SF_MDC:
	case SF_MDS:
	case SF_WOLFET:
	case SF_MOHAA_TIKI:
	case SF_ALICE_TIKI:
		// the model formats RT_ExtractDynamic poses
		if ( world ) {
			return RT_SURFACE_RASTER;
		}
		break;
	default:
		return RT_SURFACE_RASTER;
	}
	if ( !world ) {
		const trRefEntity_t *ent = &backEnd.refdef.entities[ entityNum ];
		const int cls = RT_EntityClass( ent );
		if ( cls < 0 ) {
			return RT_SURFACE_RASTER;
		}
		// the view draws a Medal of Honor model the viewer is inside, which
		// the trace keeps for shadows and reflections (R_MOHAAViewInside)
		if ( cls == 2 && surfaceType == SF_MOHAA_TIKI ) {
			return RT_SURFACE_RASTER;
		}
	}
	material = RT_MaterialIndexForShader( shader );
	owner = RT_MaterialOwner( material );
	if ( owner == RT_OWNER_BASE_RASTER ) {
		return world ? RT_SURFACE_BASE_RASTER : RT_SURFACE_RASTER;
	}
	if ( owner != RT_OWNER_TRACED ) {
		return RT_SURFACE_RASTER;
	}
	// a fogged surface is traced; the overlay blends Quake III's fog pass
	// over the traced colour, as raster blends it over the stages
	return fogNum != 0 ? RT_SURFACE_TRACED_FOGGED : RT_SURFACE_TRACED;
}
