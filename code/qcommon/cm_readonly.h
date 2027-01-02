/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#ifndef FNTECH3_QCOMMON_CM_READONLY_H
#define FNTECH3_QCOMMON_CM_READONLY_H

/*
 * Read-only world collision snapshot, per-worker scratch, and batch trace API
 * (pure C header).
 *
 * Design contract (JOB-06):
 *   - Owner thread acquires an immutable world snapshot pinned to
 *     JOB_SCOPE_MASK_MAP (capturing map geometry pointers, generation,
 *     per-profile collision flags, and cvar snapshots once on the owner).
 *   - Worker threads run CM_WorldBoxTraceReadOnly,
 *     CM_WorldTransformedBoxTraceReadOnly, CM_WorldPointContentsReadOnly,
 *     CM_WorldTransformedPointContentsReadOnly, CM_WorldPointLeafnumReadOnly,
 *     and CM_WorldClusterPVSReadOnly with private per-participant
 *     cmTraceScratch_t buffers.
 *   - Worker-callable paths NEVER mutate cm.*, cm.checkcount,
 *     brush/patch/terrain checkcount fields, c_traces, c_brush_traces,
 *     c_patch_traces, c_pointcontents, cm_lastTraceShaderNum,
 *     debugPatchCollide/debugFacet, or temporary box/capsule hull globals,
 *     and NEVER call Cvar_Get, Com_Printf, Com_Error, Hunk/Zone, or va().
 *   - Any path requiring mutable temporary hull state (e.g. BOX_MODEL_HANDLE /
 *     CAPSULE_MODEL_HANDLE) or an out-of-range model handle returns
 *     CM_RO_FALLBACK_OWNER so the caller executes serial CM_* on the owner.
 *   - Live game, prediction, bot, and VM CM_BoxTrace calls stay serial and
 *     unchanged in behavior.
 */

#include "q_shared.h"
#include "jobs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CM_RO_CACHELINE_BYTES 64u

typedef enum cmReadOnlyStatus_e {
	CM_RO_OK               = 0,  /* Completed purely read-only with zero global writes */
	CM_RO_FALLBACK_OWNER   = 1,  /* Temp box/capsule hull, out-of-range model, or unloaded map */
	CM_RO_INVALID_ARGUMENT = -1, /* NULL pointer, mismatched generation, or malformed input */
	CM_RO_SCOPE_CLOSED     = -2, /* Required job scope closed or map generation stale */
	CM_RO_OUT_OF_MEMORY    = -3  /* Scratch buffer too small or allocation/budget failure */
} cmReadOnlyStatus_t;

typedef enum cmWorldReadOnlyFlags_e {
	CM_WORLD_RO_FLAG_NONE                        = 0u,
	CM_WORLD_RO_FLAG_NO_CURVES                   = ( 1u << 0 ),
	CM_WORLD_RO_FLAG_PLAYER_CURVE_CLIP           = ( 1u << 1 ),
	CM_WORLD_RO_FLAG_CURVE_CLIP_HACK             = ( 1u << 2 ),
	CM_WORLD_RO_FLAG_CURVE_HIT_KEEPS_CONTENTS    = ( 1u << 3 ),
	CM_WORLD_RO_FLAG_CURVE_INSIDE_KEEPS_CONTENTS = ( 1u << 4 ),
	CM_WORLD_RO_FLAG_BRUSH_SOLID_KEEPS_CONTENTS  = ( 1u << 5 ),
	CM_WORLD_RO_FLAG_TEMP_MODELS_ARE_BOXES       = ( 1u << 6 ),
	CM_WORLD_RO_FLAG_Q3TEST_CURVES               = ( 1u << 7 ),
	CM_WORLD_RO_FLAG_Q3TEST_CURVE_BOUNDS_POS     = ( 1u << 8 ),
	CM_WORLD_RO_FLAG_RTCW_MP_CURVES              = ( 1u << 9 ),
	CM_WORLD_RO_FLAG_MOHAA_FENCE_COLLISION       = ( 1u << 10 ),
	CM_WORLD_RO_FLAG_MOHAA_TERRAIN_USE_SPHERE    = ( 1u << 11 ),
	CM_WORLD_RO_FLAG_HAS_PATCHES                 = ( 1u << 12 ),
	CM_WORLD_RO_FLAG_HAS_TERRAIN                 = ( 1u << 13 ),
	CM_WORLD_RO_FLAG_NO_AREAS                    = ( 1u << 14 )
} cmWorldReadOnlyFlags_t;

typedef struct cmTraceCounters_s {
	uint64_t traces;
	uint64_t brushTraces;
	uint64_t patchTraces;
	uint64_t terrainTraces;
	uint64_t pointContents;
	uint64_t stampWraps;
	uint64_t fallbackCount;
} cmTraceCounters_t;

/* Immutable snapshot of the currently loaded collision map, pinned against
 * CM_ClearMap / map-scope teardown until CM_WorldTraceRelease(). */
typedef struct cmWorldReadOnly_s {
	uint64_t    generation;
	uint64_t    mapScopeGeneration;
	jobPin_t    worldPin;
	uint32_t    flags;
	uint32_t    checksum;
	int32_t     numNodes;
	int32_t     numLeafs;
	int32_t     numPlanes;
	int32_t     numBrushes;
	int32_t     numBrushSides;
	int32_t     numLeafBrushes;
	int32_t     numSurfaces;
	int32_t     numLeafSurfaces;
	int32_t     numPatches;
	int32_t     patchStampCount;
	int32_t     numSubModels;
	int32_t     numTerrain;
	int32_t     numLeafTerrains;
	int32_t     numClusters;
	int32_t     clusterBytes;
	int32_t     numAreas;
	int32_t     numShaders;
	int32_t     tempBoxHandle;
	int32_t     tempCapsuleHandle;
	size_t      scratchBytesPerParticipant;
	const void *mapRef;
} cmWorldReadOnly_t;

/* Private per-participant visited-stamp arrays, wrap state, hit identity, and
 * counters. Never shared concurrently across threads. */
typedef struct cmTraceScratch_s {
	uint64_t          worldGeneration;
	uint32_t         *brushStamps;
	uint32_t         *patchStamps;
	uint32_t         *terrainStamps;
	int32_t           numBrushStamps;
	int32_t           numPatchStamps;
	int32_t           numTerrainStamps;
	uint32_t          stamp;
	uint32_t          stampWrapLimit; /* 0 => UINT32_MAX; >0 forces wrap every N traces (testing) */
	int32_t           lastShaderNum;
	cmTraceCounters_t counters;
} cmTraceScratch_t;

/* Opaque engine-owned reusable per-participant scratch pool (64B-aligned slots,
 * freed automatically on CM_ClearMap / Jobs_QuiesceForError / shutdown). */
typedef struct cmTraceScratchPool_s cmTraceScratchPool_t;

typedef struct cmWorldTraceMemoryStats_s {
	uint64_t worldGeneration;
	uint32_t participantSlots;
	size_t   bytesPerParticipant;
	size_t   totalAllocatedBytes;
	size_t   peakAllocatedBytes;
	uint64_t poolAllocations;
	uint64_t poolReuses;
} cmWorldTraceMemoryStats_t;

typedef enum cmTraceRequestFlags_e {
	CM_TRACE_REQ_NONE        = 0u,
	CM_TRACE_REQ_CAPSULE     = ( 1u << 0 ),
	CM_TRACE_REQ_TRANSFORMED = ( 1u << 1 )
} cmTraceRequestFlags_t;

typedef struct cmTraceRequest_s {
	vec3_t       start;
	vec3_t       end;
	vec3_t       mins;
	vec3_t       maxs;
	vec3_t       origin;
	vec3_t       angles;
	clipHandle_t model;
	int          brushmask;
	uint32_t     flags;
} cmTraceRequest_t;

typedef struct cmTraceBatchOptions_s {
	jobScopeMask_t scopeMask;          /* 0 => JOB_SCOPE_MASK_MAP; always ORs JOB_SCOPE_MASK_MAP */
	jobPriority_t  priority;           /* Default: JOB_PRIORITY_FOREGROUND */
	uint32_t       grain;              /* 0 => executor auto grain */
	uint32_t       minParallelCount;   /* 0 => always use Jobs_RunRangeSync; >0 runs < threshold inline */
	int            allowOwnerFallback; /* Non-zero runs CM_RO_FALLBACK_OWNER items serially on owner after join */
	int           *outShaderNums;      /* Optional [count] output of per-trace winning BSP shaderNum */
	uint8_t       *outHandledMask;     /* Optional [count]: 1=read-only, 2=owner-fallback, 0=unhandled */
} cmTraceBatchOptions_t;

typedef struct cmTraceBatchResult_s {
	jobStatus_t       jobStatus;
	jobRejectReason_t rejectReason;
	uint32_t          totalCount;
	uint32_t          readOnlyCount;
	uint32_t          fallbackCount;
	int               ranInline;
	int               cancelled;
	cmTraceCounters_t counters;
} cmTraceBatchResult_t;

/* =========================================================================
 * Owner-thread snapshot and pin lifecycle
 * ========================================================================= */

cmReadOnlyStatus_t CM_WorldTraceAcquire( cmWorldReadOnly_t *outWorld, jobPin_t *outPin );
void               CM_WorldTraceRelease( cmWorldReadOnly_t *world );
int                CM_WorldTraceIsValid( const cmWorldReadOnly_t *world );
void               CM_WorldTraceRefreshForCurrentMap( void );

/* =========================================================================
 * Per-participant scratch sizing, manual init, and reusable map pool
 * ========================================================================= */

size_t             CM_WorldTraceScratchBytes( const cmWorldReadOnly_t *world );
cmReadOnlyStatus_t CM_TraceScratchInit( cmTraceScratch_t *scratch,
                                        const cmWorldReadOnly_t *world,
                                        void *buffer,
                                        size_t bufferBytes );
void               CM_TraceScratchReset( cmTraceScratch_t *scratch );

cmReadOnlyStatus_t CM_WorldTraceEnsureScratchPool( const cmWorldReadOnly_t *world,
                                                   cmTraceScratchPool_t **outPool,
                                                   size_t *outTotalBytes );
cmTraceScratch_t  *CM_WorldTracePoolGetScratch( cmTraceScratchPool_t *pool,
                                                uint32_t workerIndex );
void               CM_WorldTraceReleaseScratchPool( void );
void               CM_WorldTraceGetMemoryStats( cmWorldTraceMemoryStats_t *outStats );

/* =========================================================================
 * Worker-safe pure read-only collision queries
 * ========================================================================= */

cmReadOnlyStatus_t CM_WorldBoxTraceReadOnly( const cmWorldReadOnly_t *world,
                                             cmTraceScratch_t *scratch,
                                             trace_t *results,
                                             const vec3_t start,
                                             const vec3_t end,
                                             const vec3_t mins,
                                             const vec3_t maxs,
                                             clipHandle_t model,
                                             int brushmask,
                                             qboolean capsule );

cmReadOnlyStatus_t CM_WorldTransformedBoxTraceReadOnly( const cmWorldReadOnly_t *world,
                                                        cmTraceScratch_t *scratch,
                                                        trace_t *results,
                                                        const vec3_t start,
                                                        const vec3_t end,
                                                        const vec3_t mins,
                                                        const vec3_t maxs,
                                                        clipHandle_t model,
                                                        int brushmask,
                                                        const vec3_t origin,
                                                        const vec3_t angles,
                                                        qboolean capsule );

int                CM_WorldPointLeafnumReadOnly( const cmWorldReadOnly_t *world,
                                                 const vec3_t p );

cmReadOnlyStatus_t CM_WorldPointContentsReadOnly( const cmWorldReadOnly_t *world,
                                                  const vec3_t p,
                                                  clipHandle_t model,
                                                  int *outContents );

cmReadOnlyStatus_t CM_WorldTransformedPointContentsReadOnly( const cmWorldReadOnly_t *world,
                                                             const vec3_t p,
                                                             clipHandle_t model,
                                                             const vec3_t origin,
                                                             const vec3_t angles,
                                                             int *outContents );

const byte        *CM_WorldClusterPVSReadOnly( const cmWorldReadOnly_t *world,
                                               int cluster );

/* =========================================================================
 * Owner-thread synchronous parallel batch API
 * ========================================================================= */

void               CM_DefaultTraceBatchOptions( cmTraceBatchOptions_t *outOptions );

cmReadOnlyStatus_t CM_WorldTraceBatch( const cmWorldReadOnly_t *world,
                                       const cmTraceRequest_t *reqs,
                                       trace_t *outResults,
                                       uint32_t count,
                                       const cmTraceBatchOptions_t *options,
                                       cmTraceBatchResult_t *outBatchResult );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_QCOMMON_CM_READONLY_H */
