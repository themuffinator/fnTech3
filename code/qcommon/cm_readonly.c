/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * Isolated read-only world collision queries and parallel batch execution
 * (JOB-06).
 *
 * All worker-callable queries operate strictly on an immutable, pinned
 * clipMap_t snapshot plus private per-participant cmTraceScratch_t buffers.
 * No worker ever writes to cm.*, cm.checkcount, brush/patch/terrain
 * checkcount fields, global trace counters (c_traces, c_brush_traces,
 * c_patch_traces, c_pointcontents), cm_lastTraceShaderNum, debugPatchCollide,
 * or temporary box/capsule hull globals, and no worker ever calls Cvar_Get,
 * Com_Printf, Com_Error, Hunk/Zone, or va().
 */

#include "cm_local.h"
#include "cm_readonly.h"
#include "cm_trace_contract.h"
#include "cm_mohaa_terrain.h"
#include "cm_mohaa_fence.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

#define CM_RO_MAX_POSITION_LEAFS    1024
#define CM_RO_STACK_HANDLED_COUNT   512u
#define CM_RO_HANDLED_NONE          0u
#define CM_RO_HANDLED_READONLY      1u
#define CM_RO_HANDLED_FALLBACK      2u

typedef struct cmTraceScratchPool_s {
	uint64_t          worldGeneration;
	uint32_t          participantSlots;
	size_t            slotStrideBytes;
	size_t            stampStrideBytes;
	size_t            totalAllocatedBytes;
	void             *rawMemory;
	uint8_t          *slotsBase;
	uint8_t          *stampsBase;
	uint8_t          *fallbackFlags;
	uint32_t          fallbackFlagsCapacity;
} cmTraceScratchPool_t;

typedef struct cmReadOnlyState_s {
	uint64_t                  worldGeneration;
	uint64_t                  nextGeneration;
	jobPin_t                  worldPin;
	jobCleanupHandle_t        cleanupHandle;
	int32_t                   cachedNumPatches;
	int32_t                   cachedPatchStampCount;
	cmTraceScratchPool_t     *scratchPool;
	cmWorldTraceMemoryStats_t memoryStats;
} cmReadOnlyState_t;

static cmReadOnlyState_t cm_roState;

/* =========================================================================
 * Alignment & checked size arithmetic helpers
 * ========================================================================= */

static int CM_RO_AlignUpChecked( size_t value, size_t alignment, size_t *out ) {
	size_t mask;
	size_t sum;

	if ( !out ) {
		return 0;
	}
	if ( alignment <= 1u ) {
		*out = value;
		return 1;
	}
	mask = alignment - 1u;
	if ( !Jobs_CheckedAddSize( value, mask, &sum ) ) {
		return 0;
	}
	*out = sum & ~mask;
	return 1;
}

static uint8_t *CM_RO_AlignPtr( void *ptr, size_t alignment ) {
	uintptr_t addr = (uintptr_t)ptr;
	uintptr_t mask = (uintptr_t)( alignment - 1u );
	return (uint8_t *)( ( addr + mask ) & ~mask );
}

static int CM_RO_ComputeScratchLayout( int32_t numBrushes,
                                       int32_t patchStampCount,
                                       int32_t terrainStampCount,
                                       size_t *outBrushBytes,
                                       size_t *outPatchBytes,
                                       size_t *outTerrainBytes,
                                       size_t *outTotalBytes ) {
	size_t brushRaw = 0u, patchRaw = 0u, terrainRaw = 0u;
	size_t brushAligned = 0u, patchAligned = 0u, terrainAligned = 0u;
	size_t sum = 0u, total = 0u;

	if ( numBrushes < 0 || patchStampCount < 0 || terrainStampCount < 0 ) {
		return 0;
	}
	if ( !Jobs_CheckedMulSize( (size_t)numBrushes, sizeof( uint32_t ), &brushRaw ) ||
	     !Jobs_CheckedMulSize( (size_t)patchStampCount, sizeof( uint32_t ), &patchRaw ) ||
	     !Jobs_CheckedMulSize( (size_t)terrainStampCount, sizeof( uint32_t ), &terrainRaw ) ) {
		return 0;
	}
	if ( !CM_RO_AlignUpChecked( brushRaw, CM_RO_CACHELINE_BYTES, &brushAligned ) ||
	     !CM_RO_AlignUpChecked( patchRaw, CM_RO_CACHELINE_BYTES, &patchAligned ) ||
	     !CM_RO_AlignUpChecked( terrainRaw, CM_RO_CACHELINE_BYTES, &terrainAligned ) ) {
		return 0;
	}
	if ( !Jobs_CheckedAddSize( brushAligned, patchAligned, &sum ) ||
	     !Jobs_CheckedAddSize( sum, terrainAligned, &total ) ) {
		return 0;
	}
	if ( outBrushBytes ) {
		*outBrushBytes = brushAligned;
	}
	if ( outPatchBytes ) {
		*outPatchBytes = patchAligned;
	}
	if ( outTerrainBytes ) {
		*outTerrainBytes = terrainAligned;
	}
	if ( outTotalBytes ) {
		*outTotalBytes = total;
	}
	return 1;
}

/* =========================================================================
 * Thread-safe pure math helpers (avoiding q_math.c static locals & non-const)
 * ========================================================================= */

/*
 * Thread-safe twin of AngleVectors (q_math.c:999 uses static float locals for
 * sr/sp/sy/cr/cp/cy, which would data-race under concurrent workers).
 * Matches q_math.c floating-point promotion order verbatim.
 */
static void CM_RO_AngleVectors( const vec3_t angles, vec3_t forward, vec3_t right, vec3_t up ) {
	float angle;
	float sr, sp, sy, cr, cp, cy;

	angle = (float)( angles[YAW] * ( M_PI * 2 / 360 ) );
	sy = (float)sin( angle );
	cy = (float)cos( angle );
	angle = (float)( angles[PITCH] * ( M_PI * 2 / 360 ) );
	sp = (float)sin( angle );
	cp = (float)cos( angle );
	angle = (float)( angles[ROLL] * ( M_PI * 2 / 360 ) );
	sr = (float)sin( angle );
	cr = (float)cos( angle );

	if ( forward ) {
		forward[0] = cp * cy;
		forward[1] = cp * sy;
		forward[2] = -sp;
	}
	if ( right ) {
		right[0] = ( -1.0f * sr * sp * cy + -1.0f * cr * -sy );
		right[1] = ( -1.0f * sr * sp * sy + -1.0f * cr * cy );
		right[2] = -1.0f * sr * cp;
	}
	if ( up ) {
		up[0] = ( cr * sp * cy + -sr * -sy );
		up[1] = ( cr * sp * sy + -sr * cy );
		up[2] = cr * cp;
	}
}

static void CM_RO_CreateRotationMatrix( const vec3_t angles, vec3_t matrix[3] ) {
	CM_RO_AngleVectors( angles, matrix[0], matrix[1], matrix[2] );
	VectorInverse( matrix[1] );
}

static void CM_RO_RotatePoint( vec3_t point, const vec3_t matrix[3] ) {
	vec3_t tvec;

	VectorCopy( point, tvec );
	point[0] = DotProduct( matrix[0], tvec );
	point[1] = DotProduct( matrix[1], tvec );
	point[2] = DotProduct( matrix[2], tvec );
}

static void CM_RO_TransposeMatrix( const vec3_t matrix[3], vec3_t transpose[3] ) {
	int i, j;

	for ( i = 0; i < 3; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			transpose[i][j] = matrix[j][i];
		}
	}
}

/* Const-clean pure twin of BoxOnPlaneSide (q_math.c:724). */
static int CM_RO_BoxOnPlaneSide( const vec3_t emins, const vec3_t emaxs, const cplane_t *p ) {
	float dist[2];
	int sides, b, i;

	if ( p->type < 3 ) {
		if ( p->dist <= emins[p->type] ) {
			return 1;
		}
		if ( p->dist >= emaxs[p->type] ) {
			return 2;
		}
		return 3;
	}

	dist[0] = 0.0f;
	dist[1] = 0.0f;
	if ( p->signbits < 8 ) {
		for ( i = 0; i < 3; i++ ) {
			b = ( p->signbits >> i ) & 1;
			dist[b] += p->normal[i] * emaxs[i];
			dist[!b] += p->normal[i] * emins[i];
		}
	}

	sides = 0;
	if ( dist[0] >= p->dist ) {
		sides = 1;
	}
	if ( dist[1] < p->dist ) {
		sides |= 2;
	}
	return sides;
}

static qboolean CM_RO_ModelIsTempOrInvalid( const cmWorldReadOnly_t *world, clipHandle_t model ) {
	if ( model < 0 || model >= world->numSubModels ) {
		return qtrue;
	}
	if ( model != 0 && ( model == world->tempBoxHandle || model == world->tempCapsuleHandle ) ) {
		return qtrue;
	}
	return qfalse;
}

/* =========================================================================
 * Scratch pool lifecycle and map-scope cleanup
 * ========================================================================= */

static void CM_RO_DestroyScratchPool( cmTraceScratchPool_t *pool ) {
	if ( !pool ) {
		return;
	}
	if ( pool->fallbackFlags ) {
		free( pool->fallbackFlags );
		pool->fallbackFlags = NULL;
	}
	if ( pool->rawMemory ) {
		free( pool->rawMemory );
		pool->rawMemory = NULL;
	}
	free( pool );
}

static void CM_RO_ReleasePoolInternal( void ) {
	if ( cm_roState.scratchPool ) {
		CM_RO_DestroyScratchPool( cm_roState.scratchPool );
		cm_roState.scratchPool = NULL;
	}
	cm_roState.memoryStats.worldGeneration = 0u;
	cm_roState.memoryStats.participantSlots = 0u;
	cm_roState.memoryStats.bytesPerParticipant = 0u;
	cm_roState.memoryStats.totalAllocatedBytes = 0u;
}

static void CM_RO_MapCleanupCallback( void *cleanupCtx ) {
	jobPin_t pin = cm_roState.worldPin;
	(void)cleanupCtx;
	CM_RO_ReleasePoolInternal();
	cm_roState.cleanupHandle.index = 0u;
	cm_roState.cleanupHandle.generation = 0u;
	cm_roState.worldPin.index = 0u;
	cm_roState.worldPin.generation = 0u;
	if ( Jobs_PinIsValid( pin ) ) {
		Jobs_PinMarkClosing( pin );
		Jobs_PinRelease( pin );
	}
}

static void CM_RO_EnsureCleanupRegistered( void ) {
	if ( !Jobs_CleanupIsValid( cm_roState.cleanupHandle ) ) {
		cm_roState.cleanupHandle = Jobs_RegisterCleanup(
			JOB_SCOPE_MASK_MAP, CM_RO_MapCleanupCallback, NULL );
	}
}

void CM_ReadOnlyMapClearing( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_ReadOnlyMapClearing" );
	if ( Jobs_PinIsValid( cm_roState.worldPin ) ) {
		Jobs_PinMarkClosing( cm_roState.worldPin );
	}
}

void CM_ReadOnlyMapCleared( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_ReadOnlyMapCleared" );
	if ( Jobs_PinIsValid( cm_roState.worldPin ) ) {
		Jobs_PinMarkClosing( cm_roState.worldPin );
		Jobs_PinRelease( cm_roState.worldPin );
		cm_roState.worldPin.index = 0u;
		cm_roState.worldPin.generation = 0u;
	}
	if ( Jobs_CleanupIsValid( cm_roState.cleanupHandle ) ) {
		Jobs_UnregisterCleanup( cm_roState.cleanupHandle );
		cm_roState.cleanupHandle.index = 0u;
		cm_roState.cleanupHandle.generation = 0u;
	}
	CM_RO_ReleasePoolInternal();
	cm_roState.worldGeneration = 0u;
	cm_roState.cachedNumPatches = 0;
	cm_roState.cachedPatchStampCount = 0;
}

void CM_ReadOnlyMapLoaded( void ) {
	int i;
	int32_t numPatches = 0;
	int32_t maxPatchIndex = -1;

	JOBS_ASSERT_OWNER_THREAD( "CM_ReadOnlyMapLoaded" );

	if ( Jobs_PinIsValid( cm_roState.worldPin ) ) {
		Jobs_PinMarkClosing( cm_roState.worldPin );
		Jobs_PinRelease( cm_roState.worldPin );
		cm_roState.worldPin.index = 0u;
		cm_roState.worldPin.generation = 0u;
	}
	CM_RO_ReleasePoolInternal();

	if ( cm.numNodes <= 0 ) {
		cm_roState.worldGeneration = 0u;
		cm_roState.cachedNumPatches = 0;
		cm_roState.cachedPatchStampCount = 0;
		return;
	}

	if ( cm.surfaces && cm.numSurfaces > 0 ) {
		for ( i = 0; i < cm.numSurfaces; i++ ) {
			if ( cm.surfaces[i] != NULL ) {
				numPatches++;
				maxPatchIndex = (int32_t)i;
			}
		}
	}

	cm_roState.nextGeneration++;
	if ( cm_roState.nextGeneration == 0u ) {
		cm_roState.nextGeneration = 1u;
	}
	cm_roState.worldGeneration = cm_roState.nextGeneration;
	cm_roState.cachedNumPatches = numPatches;
	cm_roState.cachedPatchStampCount = ( maxPatchIndex >= 0 ) ? ( maxPatchIndex + 1 ) : 0;
	cm_roState.worldPin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, NULL, NULL );
	CM_RO_EnsureCleanupRegistered();
}

void CM_WorldTraceRefreshForCurrentMap( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceRefreshForCurrentMap" );
	CM_ReadOnlyMapClearing();
	CM_ReadOnlyMapCleared();
	if ( cm.numNodes > 0 ) {
		CM_ReadOnlyMapLoaded();
	}
}

/* =========================================================================
 * Owner-thread snapshot acquire / release / validate
 * ========================================================================= */

cmReadOnlyStatus_t CM_WorldTraceAcquire( cmWorldReadOnly_t *outWorld, jobPin_t *outPin ) {
	uint32_t flags = CM_WORLD_RO_FLAG_NONE;
	int32_t patchStampCount = 0;
	int32_t terrainStampCount = 0;
	size_t scratchBytes = 0u;
	const q3testRelease_t *q3tRelease;

	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceAcquire" );

	if ( outPin ) {
		outPin->index = 0u;
		outPin->generation = 0u;
	}
	if ( !outWorld ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	Com_Memset( outWorld, 0, sizeof( *outWorld ) );

	if ( !Jobs_ScopeIsOpen( JOB_SCOPE_MAP ) ) {
		return CM_RO_SCOPE_CLOSED;
	}
	if ( cm.numNodes <= 0 || cm_roState.worldGeneration == 0u ) {
		return CM_RO_FALLBACK_OWNER;
	}

	/* Recover map pin cleanly if Jobs_Shutdown + Jobs_Init cycled while map stayed loaded. */
	if ( !Jobs_PinIsValid( cm_roState.worldPin ) || Jobs_PinRefCount( cm_roState.worldPin ) == 0u ) {
		cm_roState.worldPin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, NULL, NULL );
		CM_RO_EnsureCleanupRegistered();
	}
	if ( !Jobs_PinIsValid( cm_roState.worldPin ) || !Jobs_PinRetain( cm_roState.worldPin ) ) {
		return CM_RO_SCOPE_CLOSED;
	}

	if ( cm_noCurves && cm_noCurves->integer ) {
		flags |= CM_WORLD_RO_FLAG_NO_CURVES;
	}
	if ( cm_playerCurveClip && cm_playerCurveClip->integer ) {
		flags |= CM_WORLD_RO_FLAG_PLAYER_CURVE_CLIP;
	}
	if ( cm_curveClipHack && cm_curveClipHack->integer ) {
		flags |= CM_WORLD_RO_FLAG_CURVE_CLIP_HACK;
	}
	if ( cm_noAreas && cm_noAreas->integer ) {
		flags |= CM_WORLD_RO_FLAG_NO_AREAS;
	}
	if ( cm.curveHitKeepsContents ) {
		flags |= CM_WORLD_RO_FLAG_CURVE_HIT_KEEPS_CONTENTS;
	}
	if ( cm.curveInsideKeepsContents ) {
		flags |= CM_WORLD_RO_FLAG_CURVE_INSIDE_KEEPS_CONTENTS;
	}
	if ( cm.brushSolidKeepsContents ) {
		flags |= CM_WORLD_RO_FLAG_BRUSH_SOLID_KEEPS_CONTENTS;
	}
	if ( cm.tempModelsAreBoxes ) {
		flags |= CM_WORLD_RO_FLAG_TEMP_MODELS_ARE_BOXES;
	}
	if ( Com_GameIsQ3Test() ) {
		flags |= CM_WORLD_RO_FLAG_Q3TEST_CURVES;
		q3tRelease = Com_Q3TestRelease();
		if ( !q3tRelease ||
		     q3tRelease->id == Q3TEST_RELEASE_1_02 ||
		     q3tRelease->id == Q3TEST_RELEASE_1_03 ) {
			flags |= CM_WORLD_RO_FLAG_Q3TEST_CURVE_BOUNDS_POS;
		}
	}
	if ( Com_GameIsRTCWMP() ) {
		flags |= CM_WORLD_RO_FLAG_RTCW_MP_CURVES;
	}
	if ( cm.mohaaFenceCollision ) {
		flags |= CM_WORLD_RO_FLAG_MOHAA_FENCE_COLLISION;
	}
	if ( CM_MOHAA_TerrainUseSphereCvar() ) {
		flags |= CM_WORLD_RO_FLAG_MOHAA_TERRAIN_USE_SPHERE;
	}
	if ( cm_roState.cachedNumPatches > 0 && cm.surfaces != NULL ) {
		flags |= CM_WORLD_RO_FLAG_HAS_PATCHES;
	}
	if ( cm.numTerrain > 0 && cm.terrain != NULL && cm.leafterrains != NULL ) {
		flags |= CM_WORLD_RO_FLAG_HAS_TERRAIN;
		terrainStampCount = cm.numTerrain;
	}
	if ( ( flags & CM_WORLD_RO_FLAG_HAS_PATCHES ) && !( flags & CM_WORLD_RO_FLAG_NO_CURVES ) ) {
		patchStampCount = cm_roState.cachedPatchStampCount;
	}

	if ( !CM_RO_ComputeScratchLayout( cm.numBrushes, patchStampCount, terrainStampCount,
	                                  NULL, NULL, NULL, &scratchBytes ) ) {
		Jobs_PinRelease( cm_roState.worldPin );
		return CM_RO_OUT_OF_MEMORY;
	}

	outWorld->generation = cm_roState.worldGeneration;
	outWorld->mapScopeGeneration = Jobs_ScopeGeneration( JOB_SCOPE_MAP );
	outWorld->worldPin = cm_roState.worldPin;
	outWorld->flags = flags;
	outWorld->checksum = cm.checksum;
	outWorld->numNodes = cm.numNodes;
	outWorld->numLeafs = cm.numLeafs;
	outWorld->numPlanes = cm.numPlanes;
	outWorld->numBrushes = cm.numBrushes;
	outWorld->numBrushSides = cm.numBrushSides;
	outWorld->numLeafBrushes = cm.numLeafBrushes;
	outWorld->numSurfaces = cm.numSurfaces;
	outWorld->numLeafSurfaces = cm.numLeafSurfaces;
	outWorld->numPatches = cm_roState.cachedNumPatches;
	outWorld->patchStampCount = patchStampCount;
	outWorld->numSubModels = cm.numSubModels;
	outWorld->numTerrain = cm.numTerrain;
	outWorld->numLeafTerrains = cm.numLeafTerrains;
	outWorld->numClusters = cm.numClusters;
	outWorld->clusterBytes = cm.clusterBytes;
	outWorld->numAreas = cm.numAreas;
	outWorld->numShaders = cm.numShaders;
	outWorld->tempBoxHandle = CM_TemporaryModelHandle( qfalse );
	outWorld->tempCapsuleHandle = CM_TemporaryModelHandle( qtrue );
	outWorld->scratchBytesPerParticipant = scratchBytes;
	outWorld->mapRef = (const void *)&cm;

	if ( outPin ) {
		*outPin = outWorld->worldPin;
	}
	return CM_RO_OK;
}

void CM_WorldTraceRelease( cmWorldReadOnly_t *world ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceRelease" );

	if ( !world ) {
		return;
	}
	if ( Jobs_PinIsValid( world->worldPin ) ) {
		Jobs_PinRelease( world->worldPin );
	}
	Com_Memset( world, 0, sizeof( *world ) );
}

int CM_WorldTraceIsValid( const cmWorldReadOnly_t *world ) {
	if ( !world || !world->mapRef || world->generation == 0u ) {
		return 0;
	}
	if ( world->generation != cm_roState.worldGeneration ) {
		return 0;
	}
	if ( !Jobs_ScopeIsOpen( JOB_SCOPE_MAP ) ) {
		return 0;
	}
	if ( Jobs_ScopeGeneration( JOB_SCOPE_MAP ) != world->mapScopeGeneration ) {
		return 0;
	}
	return 1;
}

/* =========================================================================
 * Scratch sizing, initialization, and reusable map-scoped participant pool
 * ========================================================================= */

size_t CM_WorldTraceScratchBytes( const cmWorldReadOnly_t *world ) {
	if ( !world || world->generation == 0u ) {
		return 0u;
	}
	return world->scratchBytesPerParticipant;
}

cmReadOnlyStatus_t CM_TraceScratchInit( cmTraceScratch_t *scratch,
                                        const cmWorldReadOnly_t *world,
                                        void *buffer,
                                        size_t bufferBytes ) {
	size_t brushBytes = 0u, patchBytes = 0u, terrainBytes = 0u, totalBytes = 0u;
	int32_t terrainCount;
	uint8_t *cursor;

	if ( !scratch || !world || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}

	terrainCount = ( world->flags & CM_WORLD_RO_FLAG_HAS_TERRAIN ) ? world->numTerrain : 0;
	if ( !CM_RO_ComputeScratchLayout( world->numBrushes, world->patchStampCount, terrainCount,
	                                  &brushBytes, &patchBytes, &terrainBytes, &totalBytes ) ) {
		return CM_RO_OUT_OF_MEMORY;
	}
	if ( bufferBytes < totalBytes ) {
		return CM_RO_OUT_OF_MEMORY;
	}
	if ( totalBytes > 0u && !buffer ) {
		return CM_RO_INVALID_ARGUMENT;
	}

	Com_Memset( scratch, 0, sizeof( *scratch ) );
	scratch->worldGeneration = world->generation;
	scratch->numBrushStamps = world->numBrushes;
	scratch->numPatchStamps = world->patchStampCount;
	scratch->numTerrainStamps = terrainCount;

	cursor = (uint8_t *)buffer;
	if ( totalBytes > 0u ) {
		Com_Memset( cursor, 0, totalBytes );
	}
	if ( brushBytes > 0u ) {
		scratch->brushStamps = (uint32_t *)cursor;
		cursor += brushBytes;
	}
	if ( patchBytes > 0u ) {
		scratch->patchStamps = (uint32_t *)cursor;
		cursor += patchBytes;
	}
	if ( terrainBytes > 0u ) {
		scratch->terrainStamps = (uint32_t *)cursor;
	}

	return CM_RO_OK;
}

void CM_TraceScratchReset( cmTraceScratch_t *scratch ) {
	if ( !scratch ) {
		return;
	}
	if ( scratch->brushStamps && scratch->numBrushStamps > 0 ) {
		Com_Memset( scratch->brushStamps, 0, (size_t)scratch->numBrushStamps * sizeof( uint32_t ) );
	}
	if ( scratch->patchStamps && scratch->numPatchStamps > 0 ) {
		Com_Memset( scratch->patchStamps, 0, (size_t)scratch->numPatchStamps * sizeof( uint32_t ) );
	}
	if ( scratch->terrainStamps && scratch->numTerrainStamps > 0 ) {
		Com_Memset( scratch->terrainStamps, 0, (size_t)scratch->numTerrainStamps * sizeof( uint32_t ) );
	}
	scratch->stamp = 0u;
	scratch->lastShaderNum = 0;
	Com_Memset( &scratch->counters, 0, sizeof( scratch->counters ) );
}

static cmTraceScratch_t *CM_RO_PoolSlotAt( cmTraceScratchPool_t *pool, uint32_t index ) {
	if ( !pool || index >= pool->participantSlots || !pool->slotsBase ) {
		return NULL;
	}
	return (cmTraceScratch_t *)( pool->slotsBase + (size_t)index * pool->slotStrideBytes );
}

cmReadOnlyStatus_t CM_WorldTraceEnsureScratchPool( const cmWorldReadOnly_t *world,
                                                   cmTraceScratchPool_t **outPool,
                                                   size_t *outTotalBytes ) {
	uint32_t neededParticipants;
	size_t slotStride = 0u;
	size_t stampStride = 0u;
	size_t slotsTotal = 0u;
	size_t stampsTotal = 0u;
	size_t combinedBytes = 0u;
	size_t allocBytes = 0u;
	cmTraceScratchPool_t *pool;
	uint32_t i;

	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceEnsureScratchPool" );

	if ( outPool ) {
		*outPool = NULL;
	}
	if ( outTotalBytes ) {
		*outTotalBytes = 0u;
	}
	if ( !world || !world->mapRef || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	if ( !CM_WorldTraceIsValid( world ) ) {
		return CM_RO_SCOPE_CLOSED;
	}

	neededParticipants = Jobs_WorkerCount() + 1u;
	if ( neededParticipants > ( JOB_HARD_MAX_WORKERS + 1u ) ) {
		neededParticipants = JOB_HARD_MAX_WORKERS + 1u;
	}

	if ( !CM_RO_AlignUpChecked( sizeof( cmTraceScratch_t ), CM_RO_CACHELINE_BYTES, &slotStride ) ||
	     !CM_RO_AlignUpChecked( world->scratchBytesPerParticipant, CM_RO_CACHELINE_BYTES, &stampStride ) ) {
		return CM_RO_OUT_OF_MEMORY;
	}

	/* Reuse existing pool on same map when participant capacity and stamp layout match. */
	pool = cm_roState.scratchPool;
	if ( pool &&
	     pool->worldGeneration == world->generation &&
	     pool->participantSlots >= neededParticipants &&
	     pool->stampStrideBytes == stampStride ) {
		cm_roState.memoryStats.poolReuses++;
		if ( outPool ) {
			*outPool = pool;
		}
		if ( outTotalBytes ) {
			*outTotalBytes = pool->totalAllocatedBytes;
		}
		return CM_RO_OK;
	}

	/* Replacing an old pool requires no active map-scope worker touching it. */
	if ( pool && Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_MAP ) > 0u ) {
		return CM_RO_SCOPE_CLOSED;
	}

	if ( !Jobs_CheckedMulSize( (size_t)neededParticipants, slotStride, &slotsTotal ) ||
	     !Jobs_CheckedMulSize( (size_t)neededParticipants, stampStride, &stampsTotal ) ||
	     !Jobs_CheckedAddSize( slotsTotal, stampsTotal, &combinedBytes ) ||
	     !Jobs_CheckedAddSize( combinedBytes, CM_RO_CACHELINE_BYTES, &allocBytes ) ) {
		return CM_RO_OUT_OF_MEMORY;
	}

	pool = (cmTraceScratchPool_t *)calloc( 1u, sizeof( *pool ) );
	if ( !pool ) {
		return CM_RO_OUT_OF_MEMORY;
	}
	pool->rawMemory = malloc( allocBytes > 0u ? allocBytes : 1u );
	if ( !pool->rawMemory ) {
		free( pool );
		return CM_RO_OUT_OF_MEMORY;
	}

	pool->worldGeneration = world->generation;
	pool->participantSlots = neededParticipants;
	pool->slotStrideBytes = slotStride;
	pool->stampStrideBytes = stampStride;
	pool->totalAllocatedBytes = sizeof( *pool ) + allocBytes;
	pool->slotsBase = CM_RO_AlignPtr( pool->rawMemory, CM_RO_CACHELINE_BYTES );
	pool->stampsBase = ( stampStride > 0u ) ? ( pool->slotsBase + slotsTotal ) : NULL;

	for ( i = 0u; i < neededParticipants; i++ ) {
		cmTraceScratch_t *slot = CM_RO_PoolSlotAt( pool, i );
		void *stampBuf = pool->stampsBase ? (void *)( pool->stampsBase + (size_t)i * stampStride ) : NULL;
		if ( CM_TraceScratchInit( slot, world, stampBuf, stampStride ) != CM_RO_OK ) {
			CM_RO_DestroyScratchPool( pool );
			return CM_RO_OUT_OF_MEMORY;
		}
	}

	CM_RO_ReleasePoolInternal();
	cm_roState.scratchPool = pool;
	CM_RO_EnsureCleanupRegistered();

	cm_roState.memoryStats.worldGeneration = world->generation;
	cm_roState.memoryStats.participantSlots = neededParticipants;
	cm_roState.memoryStats.bytesPerParticipant = stampStride;
	cm_roState.memoryStats.totalAllocatedBytes = pool->totalAllocatedBytes;
	if ( pool->totalAllocatedBytes > cm_roState.memoryStats.peakAllocatedBytes ) {
		cm_roState.memoryStats.peakAllocatedBytes = pool->totalAllocatedBytes;
	}
	cm_roState.memoryStats.poolAllocations++;

	if ( outPool ) {
		*outPool = pool;
	}
	if ( outTotalBytes ) {
		*outTotalBytes = pool->totalAllocatedBytes;
	}
	return CM_RO_OK;
}

cmTraceScratch_t *CM_WorldTracePoolGetScratch( cmTraceScratchPool_t *pool, uint32_t workerIndex ) {
	return CM_RO_PoolSlotAt( pool, workerIndex );
}

void CM_WorldTraceReleaseScratchPool( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceReleaseScratchPool" );
	CM_RO_ReleasePoolInternal();
}

void CM_WorldTraceGetMemoryStats( cmWorldTraceMemoryStats_t *outStats ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceGetMemoryStats" );
	if ( !outStats ) {
		return;
	}
	*outStats = cm_roState.memoryStats;
}

/* =========================================================================
 * Worker-safe stamp allocation (wrap-safe)
 * ========================================================================= */

static uint32_t CM_RO_NextStamp( cmTraceScratch_t *scratch ) {
	const uint32_t limit = scratch->stampWrapLimit ? scratch->stampWrapLimit : UINT32_MAX;

	if ( scratch->stamp >= limit ) {
		if ( scratch->brushStamps && scratch->numBrushStamps > 0 ) {
			Com_Memset( scratch->brushStamps, 0, (size_t)scratch->numBrushStamps * sizeof( uint32_t ) );
		}
		if ( scratch->patchStamps && scratch->numPatchStamps > 0 ) {
			Com_Memset( scratch->patchStamps, 0, (size_t)scratch->numPatchStamps * sizeof( uint32_t ) );
		}
		if ( scratch->terrainStamps && scratch->numTerrainStamps > 0 ) {
			Com_Memset( scratch->terrainStamps, 0, (size_t)scratch->numTerrainStamps * sizeof( uint32_t ) );
		}
		scratch->stamp = 1u;
		scratch->counters.stampWraps++;
	} else {
		scratch->stamp++;
	}
	return scratch->stamp;
}

static void CM_RO_FillPatchRules( const cmWorldReadOnly_t *world, cmPatchTraceRules_t *outRules ) {
	outRules->playerCurveClip = ( world->flags & CM_WORLD_RO_FLAG_PLAYER_CURVE_CLIP ) ? qtrue : qfalse;
	outRules->curveClipHack = ( world->flags & CM_WORLD_RO_FLAG_CURVE_CLIP_HACK ) ? qtrue : qfalse;
	outRules->q3testCurves = ( world->flags & CM_WORLD_RO_FLAG_Q3TEST_CURVES ) ? qtrue : qfalse;
	outRules->q3testBoundsPositionTest = ( world->flags & CM_WORLD_RO_FLAG_Q3TEST_CURVE_BOUNDS_POS ) ? qtrue : qfalse;
	outRules->rtcwMpCurves = ( world->flags & CM_WORLD_RO_FLAG_RTCW_MP_CURVES ) ? qtrue : qfalse;
}

/* =========================================================================
 * Worker-safe pure read-only position test and trace primitives
 * ========================================================================= */

static void CM_RO_TestBoxInBrush( traceWork_t *tw, const cbrush_t *brush ) {
	int i;
	const cplane_t *plane;
	double dist;
	double d1;
	const cbrushside_t *side;
	double t;
	vec3_t startp;

	if ( !brush->numsides ) {
		return;
	}

	if ( tw->bounds[0][0] > brush->bounds[1][0] ||
	     tw->bounds[0][1] > brush->bounds[1][1] ||
	     tw->bounds[0][2] > brush->bounds[1][2] ||
	     tw->bounds[1][0] < brush->bounds[0][0] ||
	     tw->bounds[1][1] < brush->bounds[0][1] ||
	     tw->bounds[1][2] < brush->bounds[0][2] ) {
		return;
	}

	if ( tw->sphere.use ) {
		for ( i = 6; i < brush->numsides; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			dist = plane->dist + tw->sphere.radius;
			t = DotProductDP( plane->normal, tw->sphere.offset );
			if ( t > 0.0 ) {
				VectorSubtract( tw->start, tw->sphere.offset, startp );
			} else {
				VectorAdd( tw->start, tw->sphere.offset, startp );
			}
			d1 = DotProductDP( startp, plane->normal ) - dist;
			if ( d1 > 0.0 ) {
				return;
			}
		}
	} else {
		for ( i = 6; i < brush->numsides; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			dist = plane->dist - DotProduct( tw->offsets[plane->signbits], plane->normal );
			d1 = DotProductDP( tw->start, plane->normal ) - dist;
			if ( d1 > 0.0 ) {
				return;
			}
		}
	}

	tw->trace.startsolid = tw->trace.allsolid = qtrue;
	tw->trace.fraction = 0.0f;
	tw->trace.contents = brush->contents;
	tw->shaderNum = brush->shaderNum;
}

static void CM_RO_TestInLeaf( const cmWorldReadOnly_t *world,
                              const clipMap_t *map,
                              cmTraceScratch_t *scratch,
                              uint32_t stamp,
                              traceWork_t *tw,
                              const cLeaf_t *leaf ) {
	int k;
	int brushnum;
	const cbrush_t *b;
	const cPatch_t *patch;

	for ( k = 0; k < leaf->numLeafBrushes; k++ ) {
		brushnum = map->leafbrushes[leaf->firstLeafBrush + k];
		if ( brushnum < 0 || brushnum >= map->numBrushes ) {
			continue;
		}
		if ( scratch->brushStamps && brushnum < scratch->numBrushStamps ) {
			if ( scratch->brushStamps[brushnum] == stamp ) {
				continue;
			}
			scratch->brushStamps[brushnum] = stamp;
		}

		b = &map->brushes[brushnum];
		if ( !( b->contents & tw->contents ) ) {
			continue;
		}

		CM_RO_TestBoxInBrush( tw, b );
		if ( tw->trace.allsolid ) {
			return;
		}
	}

	if ( !( world->flags & CM_WORLD_RO_FLAG_NO_CURVES ) &&
	     ( world->flags & CM_WORLD_RO_FLAG_HAS_PATCHES ) ) {
		cmPatchTraceRules_t patchRules;
		CM_RO_FillPatchRules( world, &patchRules );

		for ( k = 0; k < leaf->numLeafSurfaces; k++ ) {
			const int surfnum = map->leafsurfaces[leaf->firstLeafSurface + k];
			if ( surfnum < 0 || surfnum >= map->numSurfaces ) {
				continue;
			}
			patch = map->surfaces[surfnum];
			if ( !patch ) {
				continue;
			}
			if ( scratch->patchStamps && surfnum < scratch->numPatchStamps ) {
				if ( scratch->patchStamps[surfnum] == stamp ) {
					continue;
				}
				scratch->patchStamps[surfnum] = stamp;
			}
			if ( !( patch->contents & tw->contents ) ) {
				continue;
			}

			if ( CM_PositionTestInPatchCollideReadOnly( tw, patch->pc, &patchRules ) ) {
				tw->trace.startsolid = tw->trace.allsolid = qtrue;
				tw->trace.fraction = 0.0f;
				if ( !( world->flags & CM_WORLD_RO_FLAG_CURVE_INSIDE_KEEPS_CONTENTS ) ) {
					tw->trace.contents = patch->contents;
				}
				tw->shaderNum = patch->shaderNum;
				return;
			}
		}
	}

	if ( world->flags & CM_WORLD_RO_FLAG_HAS_TERRAIN ) {
		const qboolean terrainUseSphere =
			( world->flags & CM_WORLD_RO_FLAG_MOHAA_TERRAIN_USE_SPHERE ) ? qtrue : qfalse;

		for ( k = 0; k < leaf->numLeafTerrains; k++ ) {
			const cmTerrain_t *terrain = map->leafterrains[leaf->firstLeafTerrain + k];
			ptrdiff_t terrainIdx;

			if ( !terrain ) {
				continue;
			}
			terrainIdx = terrain - map->terrain;
			if ( scratch->terrainStamps &&
			     terrainIdx >= 0 && terrainIdx < (ptrdiff_t)scratch->numTerrainStamps ) {
				if ( scratch->terrainStamps[terrainIdx] == stamp ) {
					continue;
				}
				scratch->terrainStamps[terrainIdx] = stamp;
			}

			if ( CM_MOHAA_PositionTestInTerrainCollideReadOnly( tw, &terrain->tc, terrainUseSphere ) ) {
				tw->trace.startsolid = tw->trace.allsolid = qtrue;
				tw->trace.fraction = 0.0f;
				tw->trace.contents = terrain->contents;
				tw->shaderNum = terrain->shaderNum;
				return;
			}
		}
	}
}

typedef struct cmReadOnlyLeafList_s {
	int      count;
	int      maxcount;
	qboolean overflowed;
	int     *list;
	vec3_t   bounds[2];
	int      lastLeaf;
	int      topnode;
} cmReadOnlyLeafList_t;

static void CM_RO_BoxLeafnums_r( const clipMap_t *map, cmReadOnlyLeafList_t *ll, int nodenum ) {
	const cplane_t *plane;
	const cNode_t *node;
	int s;

	while ( 1 ) {
		if ( nodenum < 0 ) {
			const int leafNum = -1 - nodenum;
			if ( map->leafs[leafNum].cluster != -1 ) {
				ll->lastLeaf = leafNum;
			}
			if ( ll->count >= ll->maxcount ) {
				ll->overflowed = qtrue;
				return;
			}
			ll->list[ll->count++] = leafNum;
			return;
		}

		node = &map->nodes[nodenum];
		plane = node->plane;
		s = CM_RO_BoxOnPlaneSide( ll->bounds[0], ll->bounds[1], plane );
		if ( s == 1 ) {
			nodenum = node->children[0];
		} else if ( s == 2 ) {
			nodenum = node->children[1];
		} else {
			if ( ll->topnode == -1 ) {
				ll->topnode = nodenum;
			}
			CM_RO_BoxLeafnums_r( map, ll, node->children[0] );
			nodenum = node->children[1];
		}
	}
}

static void CM_RO_PositionTest( const cmWorldReadOnly_t *world,
                                const clipMap_t *map,
                                cmTraceScratch_t *scratch,
                                uint32_t stamp,
                                traceWork_t *tw ) {
	int leafs[CM_RO_MAX_POSITION_LEAFS];
	int i;
	cmReadOnlyLeafList_t ll;

	VectorAdd( tw->start, tw->size[0], ll.bounds[0] );
	VectorAdd( tw->start, tw->size[1], ll.bounds[1] );

	for ( i = 0; i < 3; i++ ) {
		ll.bounds[0][i] -= 1.0f;
		ll.bounds[1][i] += 1.0f;
	}

	ll.count = 0;
	ll.maxcount = CM_RO_MAX_POSITION_LEAFS;
	ll.list = leafs;
	ll.lastLeaf = 0;
	ll.topnode = -1;
	ll.overflowed = qfalse;

	CM_RO_BoxLeafnums_r( map, &ll, 0 );

	for ( i = 0; i < ll.count; i++ ) {
		CM_RO_TestInLeaf( world, map, scratch, stamp, tw, &map->leafs[leafs[i]] );
		if ( tw->trace.allsolid ) {
			break;
		}
	}
}

static void CM_RO_TraceThroughPatch( const cmWorldReadOnly_t *world,
                                     cmTraceScratch_t *scratch,
                                     traceWork_t *tw,
                                     const cPatch_t *patch,
                                     const cmPatchTraceRules_t *patchRules ) {
	float oldFrac;

	scratch->counters.patchTraces++;
	oldFrac = tw->trace.fraction;

	CM_TraceThroughPatchCollideReadOnly( tw, patch->pc, patchRules );

	if ( tw->trace.fraction < oldFrac ) {
		tw->trace.surfaceFlags = patch->surfaceFlags;
		if ( !( world->flags & CM_WORLD_RO_FLAG_CURVE_HIT_KEEPS_CONTENTS ) ) {
			tw->trace.contents = patch->contents;
		}
		tw->shaderNum = patch->shaderNum;
	}
}

static void CM_RO_TraceThroughBrush( const cmWorldReadOnly_t *world,
                                     const clipMap_t *map,
                                     cmTraceScratch_t *scratch,
                                     traceWork_t *tw,
                                     const cbrush_t *brush ) {
	int i;
	const cplane_t *plane;
	const cplane_t *clipplane;
	double dist;
	float enterFrac, leaveFrac;
	double d1, d2;
	qboolean getout, startout;
	float f;
	const cbrushside_t *side;
	const cbrushside_t *leadside;
	double t;
	vec3_t startp;
	vec3_t endp;

	enterFrac = -1.0f;
	leaveFrac = 1.0f;
	clipplane = NULL;

	if ( !brush->numsides ) {
		return;
	}

	scratch->counters.brushTraces++;

	getout = qfalse;
	startout = qfalse;
	leadside = NULL;

	if ( ( world->flags & CM_WORLD_RO_FLAG_MOHAA_FENCE_COLLISION ) &&
	     ( brush->contents & MOHAA_CONTENTS_FENCE ) &&
	     tw->isPoint ) {
		float leaveFrac2 = 1.0f;
		const cplane_t *clipplane2 = NULL;
		const cbrushside_t *leadside2 = NULL;

		if ( !( tw->contents & MOHAA_CONTENTS_FENCE ) ) {
			return;
		}

		for ( i = 0; i < brush->numsides; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			dist = plane->dist - DotProductDP( tw->offsets[plane->signbits], plane->normal );
			d1 = DotProductDP( tw->start, plane->normal ) - dist;
			d2 = DotProductDP( tw->end, plane->normal ) - dist;

			if ( d1 <= 0.0 && d2 <= 0.0 ) {
				continue;
			}
			if ( d1 > 0.0 && ( d2 >= SURFACE_CLIP_EPSILON || d2 >= d1 ) ) {
				return;
			}

			if ( d1 > d2 ) {
				f = (float)( ( d1 - SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f < 0.0f ) {
					f = 0.0f;
				}
				if ( f > enterFrac ) {
					enterFrac = f;
					clipplane = plane;
					leadside = side;
				}
			} else {
				f = (float)( ( d1 + SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f > 1.0f ) {
					f = 1.0f;
				}
				if ( f < leaveFrac ) {
					leaveFrac = f;
					clipplane2 = plane;
					leadside2 = side;
					leaveFrac2 = (float)( ( d1 - SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				}
			}
		}

		if ( enterFrac <= leaveFrac ) {
			if ( enterFrac > -1.0f && enterFrac < tw->trace.fraction ) {
				if ( enterFrac < 0.0f ) {
					enterFrac = 0.0f;
				}
				if ( leadside != NULL && clipplane != NULL &&
				     CM_MOHAA_TraceThroughFenceReadOnly( map->mohaaFence, map->brushsides,
				                                         tw->start, tw->end, leadside, enterFrac ) ) {
					tw->trace.fraction = enterFrac;
					tw->trace.plane = *clipplane;
					tw->trace.surfaceFlags = leadside->surfaceFlags;
					tw->shaderNum = leadside->shaderNum;
					tw->trace.contents = brush->contents;
					return;
				}
			}

			if ( leaveFrac2 < 1.0f && leadside2 != NULL && clipplane2 != NULL &&
			     ( leadside2->surfaceFlags & MOHAA_SURF_BACKSIDE ) ) {
				if ( leaveFrac2 < 0.0f ) {
					leaveFrac2 = 0.0f;
				}
				if ( leaveFrac2 < tw->trace.fraction &&
				     CM_MOHAA_TraceThroughFenceReadOnly( map->mohaaFence, map->brushsides,
				                                         tw->start, tw->end, leadside2, leaveFrac ) ) {
					tw->trace.fraction = leaveFrac2;
					tw->trace.plane = *clipplane2;
					tw->trace.surfaceFlags = leadside2->surfaceFlags;
					tw->shaderNum = leadside2->shaderNum;
					tw->trace.contents = brush->contents;
					return;
				}
			}
		}
		return;
	}

	if ( tw->sphere.use ) {
		for ( i = 0; i < brush->numsides; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			dist = plane->dist + tw->sphere.radius;
			t = DotProductDP( plane->normal, tw->sphere.offset );
			if ( t > 0.0 ) {
				VectorSubtract( tw->start, tw->sphere.offset, startp );
				VectorSubtract( tw->end, tw->sphere.offset, endp );
			} else {
				VectorAdd( tw->start, tw->sphere.offset, startp );
				VectorAdd( tw->end, tw->sphere.offset, endp );
			}

			d1 = DotProductDP( startp, plane->normal ) - dist;
			d2 = DotProductDP( endp, plane->normal ) - dist;

			if ( d2 > 0.0 ) {
				getout = qtrue;
			}
			if ( d1 > 0.0 ) {
				startout = qtrue;
			}
			if ( d1 > 0.0 && ( d2 >= SURFACE_CLIP_EPSILON || d2 >= d1 ) ) {
				return;
			}
			if ( d1 <= 0.0 && d2 <= 0.0 ) {
				continue;
			}

			if ( d1 > d2 ) {
				f = (float)( ( d1 - SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f < 0.0f ) {
					f = 0.0f;
				}
				if ( f > enterFrac ) {
					enterFrac = f;
					clipplane = plane;
					leadside = side;
				}
			} else {
				f = (float)( ( d1 + SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f > 1.0f ) {
					f = 1.0f;
				}
				if ( f < leaveFrac ) {
					leaveFrac = f;
				}
			}
		}
	} else {
		for ( i = 0; i < brush->numsides; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			dist = plane->dist - DotProductDP( tw->offsets[plane->signbits], plane->normal );
			d1 = DotProductDP( tw->start, plane->normal ) - dist;
			d2 = DotProductDP( tw->end, plane->normal ) - dist;

			if ( d2 > 0.0 ) {
				getout = qtrue;
			}
			if ( d1 > 0.0 ) {
				startout = qtrue;
			}
			if ( d1 > 0.0 && ( d2 >= SURFACE_CLIP_EPSILON || d2 >= d1 ) ) {
				return;
			}
			if ( d1 <= 0.0 && d2 <= 0.0 ) {
				continue;
			}

			if ( d1 > d2 ) {
				f = (float)( ( d1 - SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f < 0.0f ) {
					f = 0.0f;
				}
				if ( f > enterFrac ) {
					enterFrac = f;
					clipplane = plane;
					leadside = side;
				}
			} else {
				f = (float)( ( d1 + SURFACE_CLIP_EPSILON ) / ( d1 - d2 ) );
				if ( f > 1.0f ) {
					f = 1.0f;
				}
				if ( f < leaveFrac ) {
					leaveFrac = f;
				}
			}
		}
	}

	if ( !startout ) {
		tw->trace.startsolid = qtrue;
		if ( !getout ) {
			tw->trace.allsolid = qtrue;
			tw->trace.fraction = 0.0f;
			if ( !( world->flags & CM_WORLD_RO_FLAG_BRUSH_SOLID_KEEPS_CONTENTS ) ) {
				tw->trace.contents = brush->contents;
			}
			tw->shaderNum = brush->shaderNum;
		}
		return;
	}

	if ( enterFrac < leaveFrac ) {
		if ( enterFrac > -1.0f && enterFrac < tw->trace.fraction ) {
			if ( enterFrac < 0.0f ) {
				enterFrac = 0.0f;
			}
			tw->trace.fraction = enterFrac;
			if ( clipplane != NULL ) {
				tw->trace.plane = *clipplane;
			}
			if ( leadside != NULL ) {
				tw->trace.surfaceFlags = leadside->surfaceFlags;
				tw->shaderNum = leadside->shaderNum;
			} else {
				tw->shaderNum = brush->shaderNum;
			}
			tw->trace.contents = brush->contents;
		}
	}
}

static void CM_RO_TraceThroughLeaf( const cmWorldReadOnly_t *world,
                                    const clipMap_t *map,
                                    cmTraceScratch_t *scratch,
                                    uint32_t stamp,
                                    traceWork_t *tw,
                                    const cLeaf_t *leaf ) {
	int k;
	int brushnum;
	const cbrush_t *b;
	const cPatch_t *patch;

	for ( k = 0; k < leaf->numLeafBrushes; k++ ) {
		brushnum = map->leafbrushes[leaf->firstLeafBrush + k];
		if ( brushnum < 0 || brushnum >= map->numBrushes ) {
			continue;
		}
		if ( scratch->brushStamps && brushnum < scratch->numBrushStamps ) {
			if ( scratch->brushStamps[brushnum] == stamp ) {
				continue;
			}
			scratch->brushStamps[brushnum] = stamp;
		}

		b = &map->brushes[brushnum];
		if ( !( b->contents & tw->contents ) ) {
			continue;
		}

		if ( !CM_BoundsIntersect( tw->bounds[0], tw->bounds[1],
		                          b->bounds[0], b->bounds[1] ) ) {
			continue;
		}

		CM_RO_TraceThroughBrush( world, map, scratch, tw, b );
		if ( tw->trace.fraction == 0.0f ) {
			return;
		}
	}

	if ( !( world->flags & CM_WORLD_RO_FLAG_NO_CURVES ) &&
	     ( world->flags & CM_WORLD_RO_FLAG_HAS_PATCHES ) ) {
		cmPatchTraceRules_t patchRules;
		CM_RO_FillPatchRules( world, &patchRules );

		for ( k = 0; k < leaf->numLeafSurfaces; k++ ) {
			const int surfnum = map->leafsurfaces[leaf->firstLeafSurface + k];
			if ( surfnum < 0 || surfnum >= map->numSurfaces ) {
				continue;
			}
			patch = map->surfaces[surfnum];
			if ( !patch ) {
				continue;
			}
			if ( scratch->patchStamps && surfnum < scratch->numPatchStamps ) {
				if ( scratch->patchStamps[surfnum] == stamp ) {
					continue;
				}
				scratch->patchStamps[surfnum] = stamp;
			}
			if ( !( patch->contents & tw->contents ) ) {
				continue;
			}

			CM_RO_TraceThroughPatch( world, scratch, tw, patch, &patchRules );
			if ( tw->trace.fraction == 0.0f ) {
				return;
			}
		}
	}

	if ( world->flags & CM_WORLD_RO_FLAG_HAS_TERRAIN ) {
		const qboolean terrainUseSphere =
			( world->flags & CM_WORLD_RO_FLAG_MOHAA_TERRAIN_USE_SPHERE ) ? qtrue : qfalse;

		for ( k = 0; k < leaf->numLeafTerrains; k++ ) {
			const cmTerrain_t *terrain = map->leafterrains[leaf->firstLeafTerrain + k];
			const float oldFraction = tw->trace.fraction;
			ptrdiff_t terrainIdx;

			if ( !terrain ) {
				continue;
			}
			terrainIdx = terrain - map->terrain;
			if ( scratch->terrainStamps &&
			     terrainIdx >= 0 && terrainIdx < (ptrdiff_t)scratch->numTerrainStamps ) {
				if ( scratch->terrainStamps[terrainIdx] == stamp ) {
					continue;
				}
				scratch->terrainStamps[terrainIdx] = stamp;
			}

			scratch->counters.terrainTraces++;
			CM_MOHAA_TraceThroughTerrainCollideReadOnly( tw, &terrain->tc, terrainUseSphere );
			if ( tw->trace.fraction < oldFraction ) {
				tw->trace.surfaceFlags = terrain->surfaceFlags;
				tw->trace.contents = terrain->contents;
				tw->shaderNum = terrain->shaderNum;
			}
			if ( tw->trace.fraction == 0.0f ) {
				return;
			}
		}
	}
}

static void CM_RO_TraceThroughTree( const cmWorldReadOnly_t *world,
                                    const clipMap_t *map,
                                    cmTraceScratch_t *scratch,
                                    uint32_t stamp,
                                    traceWork_t *tw,
                                    int num,
                                    float p1f,
                                    float p2f,
                                    const vec3_t p1,
                                    const vec3_t p2 ) {
	const cNode_t *node;
	const cplane_t *plane;
	double t1, t2, offset;
	float frac, frac2;
	float idist;
	vec3_t mid;
	int side;
	float midf;

	if ( tw->trace.fraction <= p1f ) {
		return;
	}

	if ( num < 0 ) {
		CM_RO_TraceThroughLeaf( world, map, scratch, stamp, tw, &map->leafs[-1 - num] );
		return;
	}

	node = map->nodes + num;
	plane = node->plane;

	if ( plane->type < 3 ) {
		t1 = p1[plane->type] - plane->dist;
		t2 = p2[plane->type] - plane->dist;
		offset = tw->extents[plane->type];
	} else {
		t1 = DotProductDP( plane->normal, p1 ) - plane->dist;
		t2 = DotProductDP( plane->normal, p2 ) - plane->dist;
		if ( tw->isPoint ) {
			offset = 0.0;
		} else {
			offset = 2048.0;
		}
	}

	if ( t1 >= offset + 1.0 && t2 >= offset + 1.0 ) {
		CM_RO_TraceThroughTree( world, map, scratch, stamp, tw, node->children[0], p1f, p2f, p1, p2 );
		return;
	}
	if ( t1 < -offset - 1.0 && t2 < -offset - 1.0 ) {
		CM_RO_TraceThroughTree( world, map, scratch, stamp, tw, node->children[1], p1f, p2f, p1, p2 );
		return;
	}

	if ( t1 < t2 ) {
		idist = (float)( 1.0 / ( t1 - t2 ) );
		side = 1;
		frac2 = (float)( ( t1 + offset + SURFACE_CLIP_EPSILON ) * (double)idist );
		frac = (float)( ( t1 - offset + SURFACE_CLIP_EPSILON ) * (double)idist );
	} else if ( t1 > t2 ) {
		idist = (float)( 1.0 / ( t1 - t2 ) );
		side = 0;
		frac2 = (float)( ( t1 - offset - SURFACE_CLIP_EPSILON ) * (double)idist );
		frac = (float)( ( t1 + offset + SURFACE_CLIP_EPSILON ) * (double)idist );
	} else {
		side = 0;
		frac = 1.0f;
		frac2 = 0.0f;
	}

	if ( frac < 0.0f ) {
		frac = 0.0f;
	} else if ( frac > 1.0f ) {
		frac = 1.0f;
	}

	midf = p1f + ( p2f - p1f ) * frac;
	mid[0] = p1[0] + frac * ( p2[0] - p1[0] );
	mid[1] = p1[1] + frac * ( p2[1] - p1[1] );
	mid[2] = p1[2] + frac * ( p2[2] - p1[2] );

	CM_RO_TraceThroughTree( world, map, scratch, stamp, tw, node->children[side], p1f, midf, p1, mid );

	if ( frac2 < 0.0f ) {
		frac2 = 0.0f;
	} else if ( frac2 > 1.0f ) {
		frac2 = 1.0f;
	}

	midf = p1f + ( p2f - p1f ) * frac2;
	mid[0] = p1[0] + frac2 * ( p2[0] - p1[0] );
	mid[1] = p1[1] + frac2 * ( p2[1] - p1[1] );
	mid[2] = p1[2] + frac2 * ( p2[2] - p1[2] );

	CM_RO_TraceThroughTree( world, map, scratch, stamp, tw, node->children[side ^ 1], midf, p2f, mid, p2 );
}

static cmReadOnlyStatus_t CM_RO_TraceInternal( const cmWorldReadOnly_t *world,
                                               cmTraceScratch_t *scratch,
                                               trace_t *results,
                                               const vec3_t start,
                                               const vec3_t end,
                                               const vec3_t mins,
                                               const vec3_t maxs,
                                               clipHandle_t model,
                                               const vec3_t origin,
                                               int brushmask,
                                               qboolean capsule,
                                               const sphere_t *sphere ) {
	const clipMap_t *map;
	int i;
	traceWork_t tw;
	vec3_t offset;
	uint32_t stamp;

	if ( !world || !scratch || !results || !start || !end || !world->mapRef || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	if ( scratch->worldGeneration != world->generation ) {
		return CM_RO_INVALID_ARGUMENT;
	}

	map = (const clipMap_t *)world->mapRef;
	if ( map->numNodes <= 0 ) {
		Com_Memset( results, 0, sizeof( *results ) );
		results->fraction = 1.0f;
		scratch->lastShaderNum = 0;
		return CM_RO_FALLBACK_OWNER;
	}

	if ( CM_RO_ModelIsTempOrInvalid( world, model ) ) {
		scratch->counters.fallbackCount++;
		return CM_RO_FALLBACK_OWNER;
	}

	stamp = CM_RO_NextStamp( scratch );
	scratch->counters.traces++;
	scratch->lastShaderNum = 0;

	Com_Memset( &tw, 0, sizeof( tw ) );
	tw.trace.fraction = 1.0f;
	VectorCopy( origin, tw.modelOrigin );

	if ( !mins ) {
		mins = vec3_origin;
	}
	if ( !maxs ) {
		maxs = vec3_origin;
	}

	tw.contents = brushmask;

	for ( i = 0; i < 3; i++ ) {
		offset[i] = (float)( ( mins[i] + maxs[i] ) * 0.5 );
		tw.size[0][i] = mins[i] - offset[i];
		tw.size[1][i] = maxs[i] - offset[i];
		tw.start[i] = start[i] + offset[i];
		tw.end[i] = end[i] + offset[i];
	}

	if ( sphere ) {
		tw.sphere = *sphere;
	} else {
		tw.sphere.use = capsule;
		tw.sphere.radius = ( tw.size[1][0] > tw.size[1][2] ) ? tw.size[1][2] : tw.size[1][0];
		tw.sphere.halfheight = tw.size[1][2];
		VectorSet( tw.sphere.offset, 0.0f, 0.0f, tw.size[1][2] - tw.sphere.radius );
	}

	tw.maxOffset = tw.size[1][0] + tw.size[1][1] + tw.size[1][2];

	tw.offsets[0][0] = tw.size[0][0];
	tw.offsets[0][1] = tw.size[0][1];
	tw.offsets[0][2] = tw.size[0][2];

	tw.offsets[1][0] = tw.size[1][0];
	tw.offsets[1][1] = tw.size[0][1];
	tw.offsets[1][2] = tw.size[0][2];

	tw.offsets[2][0] = tw.size[0][0];
	tw.offsets[2][1] = tw.size[1][1];
	tw.offsets[2][2] = tw.size[0][2];

	tw.offsets[3][0] = tw.size[1][0];
	tw.offsets[3][1] = tw.size[1][1];
	tw.offsets[3][2] = tw.size[0][2];

	tw.offsets[4][0] = tw.size[0][0];
	tw.offsets[4][1] = tw.size[0][1];
	tw.offsets[4][2] = tw.size[1][2];

	tw.offsets[5][0] = tw.size[1][0];
	tw.offsets[5][1] = tw.size[0][1];
	tw.offsets[5][2] = tw.size[1][2];

	tw.offsets[6][0] = tw.size[0][0];
	tw.offsets[6][1] = tw.size[1][1];
	tw.offsets[6][2] = tw.size[1][2];

	tw.offsets[7][0] = tw.size[1][0];
	tw.offsets[7][1] = tw.size[1][1];
	tw.offsets[7][2] = tw.size[1][2];

	if ( tw.sphere.use ) {
		for ( i = 0; i < 3; i++ ) {
			const double reach = fabs( (double)tw.sphere.offset[i] ) + (double)tw.sphere.radius;
			if ( tw.start[i] < tw.end[i] ) {
				tw.bounds[0][i] = (float)( (double)tw.start[i] - reach );
				tw.bounds[1][i] = (float)( (double)tw.end[i] + reach );
			} else {
				tw.bounds[0][i] = (float)( (double)tw.end[i] - reach );
				tw.bounds[1][i] = (float)( (double)tw.start[i] + reach );
			}
		}
	} else {
		for ( i = 0; i < 3; i++ ) {
			if ( tw.start[i] < tw.end[i] ) {
				tw.bounds[0][i] = tw.start[i] + tw.size[0][i];
				tw.bounds[1][i] = tw.end[i] + tw.size[1][i];
			} else {
				tw.bounds[0][i] = tw.end[i] + tw.size[0][i];
				tw.bounds[1][i] = tw.start[i] + tw.size[1][i];
			}
		}
	}

	if ( start[0] == end[0] && start[1] == end[1] && start[2] == end[2] ) {
		if ( model ) {
			CM_RO_TestInLeaf( world, map, scratch, stamp, &tw, &map->cmodels[model].leaf );
		} else {
			CM_RO_PositionTest( world, map, scratch, stamp, &tw );
		}
	} else {
		if ( tw.size[0][0] == 0.0f && tw.size[0][1] == 0.0f && tw.size[0][2] == 0.0f ) {
			tw.isPoint = qtrue;
			VectorClear( tw.extents );
		} else {
			tw.isPoint = qfalse;
			tw.extents[0] = tw.size[1][0];
			tw.extents[1] = tw.size[1][1];
			tw.extents[2] = tw.size[1][2];
		}

		if ( model ) {
			CM_RO_TraceThroughLeaf( world, map, scratch, stamp, &tw, &map->cmodels[model].leaf );
		} else {
			CM_RO_TraceThroughTree( world, map, scratch, stamp, &tw, 0, 0.0f, 1.0f, tw.start, tw.end );
		}
	}

	if ( tw.trace.fraction == 1.0f ) {
		VectorCopy( end, tw.trace.endpos );
	} else {
		for ( i = 0; i < 3; i++ ) {
			tw.trace.endpos[i] = start[i] + tw.trace.fraction * ( end[i] - start[i] );
		}
	}

	scratch->lastShaderNum = tw.shaderNum;
	*results = tw.trace;
	return CM_RO_OK;
}

/* =========================================================================
 * Public worker-safe read-only query entry points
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
                                             qboolean capsule ) {
	return CM_RO_TraceInternal( world, scratch, results, start, end, mins, maxs,
	                            model, vec3_origin, brushmask, capsule, NULL );
}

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
                                                        qboolean capsule ) {
	trace_t trace;
	vec3_t start_l, end_l;
	qboolean rotated;
	vec3_t offset;
	vec3_t symetricSize[2];
	vec3_t matrix[3], transpose[3];
	int i;
	float halfwidth;
	float halfheight;
	float t;
	sphere_t sphere;
	cmReadOnlyStatus_t status;

	if ( !world || !scratch || !results || !start || !end || !origin || !angles ||
	     !world->mapRef || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	if ( scratch->worldGeneration != world->generation ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	if ( CM_RO_ModelIsTempOrInvalid( world, model ) ) {
		scratch->counters.fallbackCount++;
		return CM_RO_FALLBACK_OWNER;
	}

	if ( !mins ) {
		mins = vec3_origin;
	}
	if ( !maxs ) {
		maxs = vec3_origin;
	}

	for ( i = 0; i < 3; i++ ) {
		offset[i] = (float)( ( mins[i] + maxs[i] ) * 0.5 );
		symetricSize[0][i] = mins[i] - offset[i];
		symetricSize[1][i] = maxs[i] - offset[i];
		start_l[i] = start[i] + offset[i];
		end_l[i] = end[i] + offset[i];
	}

	VectorSubtract( start_l, origin, start_l );
	VectorSubtract( end_l, origin, end_l );

	if ( model != world->tempBoxHandle && ( angles[0] || angles[1] || angles[2] ) ) {
		rotated = qtrue;
	} else {
		rotated = qfalse;
	}

	halfwidth = symetricSize[1][0];
	halfheight = symetricSize[1][2];

	sphere.use = capsule;
	sphere.radius = ( halfwidth > halfheight ) ? halfheight : halfwidth;
	sphere.halfheight = halfheight;
	t = halfheight - sphere.radius;

	if ( rotated ) {
		CM_RO_CreateRotationMatrix( angles, matrix );
		CM_RO_RotatePoint( start_l, matrix );
		CM_RO_RotatePoint( end_l, matrix );
		sphere.offset[0] = matrix[0][2] * t;
		sphere.offset[1] = -matrix[1][2] * t;
		sphere.offset[2] = matrix[2][2] * t;
	} else {
		VectorSet( sphere.offset, 0.0f, 0.0f, t );
	}

	status = CM_RO_TraceInternal( world, scratch, &trace, start_l, end_l,
	                              symetricSize[0], symetricSize[1], model,
	                              origin, brushmask, capsule, &sphere );
	if ( status != CM_RO_OK ) {
		return status;
	}

	if ( rotated && trace.fraction != 1.0f ) {
		CM_RO_TransposeMatrix( matrix, transpose );
		CM_RO_RotatePoint( trace.plane.normal, transpose );
	}

	trace.endpos[0] = start[0] + trace.fraction * ( end[0] - start[0] );
	trace.endpos[1] = start[1] + trace.fraction * ( end[1] - start[1] );
	trace.endpos[2] = start[2] + trace.fraction * ( end[2] - start[2] );

	*results = trace;
	return CM_RO_OK;
}

int CM_WorldPointLeafnumReadOnly( const cmWorldReadOnly_t *world, const vec3_t p ) {
	const clipMap_t *map;
	int num = 0;
	float d;
	const cNode_t *node;
	const cplane_t *plane;

	if ( !world || !p || !world->mapRef || world->generation == 0u ) {
		return 0;
	}
	map = (const clipMap_t *)world->mapRef;
	if ( map->numNodes <= 0 ) {
		return 0;
	}

	while ( num >= 0 ) {
		node = map->nodes + num;
		plane = node->plane;
		if ( plane->type < 3 ) {
			d = p[plane->type] - plane->dist;
		} else {
			d = DotProduct( plane->normal, p ) - plane->dist;
		}
		if ( d < 0.0f ) {
			num = node->children[1];
		} else {
			num = node->children[0];
		}
	}

	return -1 - num;
}

cmReadOnlyStatus_t CM_WorldPointContentsReadOnly( const cmWorldReadOnly_t *world,
                                                  const vec3_t p,
                                                  clipHandle_t model,
                                                  int *outContents ) {
	const clipMap_t *map;
	const cLeaf_t *leaf;
	int i, k, brushnum, contents;
	const cbrush_t *b;
	float d;

	if ( !world || !p || !outContents || !world->mapRef || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	*outContents = 0;

	map = (const clipMap_t *)world->mapRef;
	if ( map->numNodes <= 0 ) {
		return CM_RO_FALLBACK_OWNER;
	}
	if ( CM_RO_ModelIsTempOrInvalid( world, model ) ) {
		return CM_RO_FALLBACK_OWNER;
	}

	if ( model ) {
		leaf = &map->cmodels[model].leaf;
	} else {
		const int leafnum = CM_WorldPointLeafnumReadOnly( world, p );
		leaf = &map->leafs[leafnum];
	}

	contents = 0;
	for ( k = 0; k < leaf->numLeafBrushes; k++ ) {
		brushnum = map->leafbrushes[leaf->firstLeafBrush + k];
		if ( brushnum < 0 || brushnum >= map->numBrushes ) {
			continue;
		}
		b = &map->brushes[brushnum];
		if ( !CM_BoundsIntersectPoint( b->bounds[0], b->bounds[1], p ) ) {
			continue;
		}

		for ( i = 0; i < b->numsides; i++ ) {
			d = DotProduct( p, b->sides[i].plane->normal );
			if ( d > b->sides[i].plane->dist ) {
				break;
			}
		}
		if ( i == b->numsides ) {
			contents |= b->contents;
		}
	}

	*outContents = contents;
	return CM_RO_OK;
}

cmReadOnlyStatus_t CM_WorldTransformedPointContentsReadOnly( const cmWorldReadOnly_t *world,
                                                             const vec3_t p,
                                                             clipHandle_t model,
                                                             const vec3_t origin,
                                                             const vec3_t angles,
                                                             int *outContents ) {
	vec3_t p_l, temp;
	vec3_t forward, right, up;

	if ( !world || !p || !origin || !angles || !outContents || !world->mapRef || world->generation == 0u ) {
		return CM_RO_INVALID_ARGUMENT;
	}
	if ( CM_RO_ModelIsTempOrInvalid( world, model ) ) {
		*outContents = 0;
		return CM_RO_FALLBACK_OWNER;
	}

	VectorSubtract( p, origin, p_l );
	if ( model != world->tempBoxHandle && ( angles[0] || angles[1] || angles[2] ) ) {
		CM_RO_AngleVectors( angles, forward, right, up );
		VectorCopy( p_l, temp );
		p_l[0] = DotProduct( temp, forward );
		p_l[1] = -DotProduct( temp, right );
		p_l[2] = DotProduct( temp, up );
	}

	return CM_WorldPointContentsReadOnly( world, p_l, model, outContents );
}

const byte *CM_WorldClusterPVSReadOnly( const cmWorldReadOnly_t *world, int cluster ) {
	const clipMap_t *map;

	if ( !world || !world->mapRef || world->generation == 0u ) {
		return NULL;
	}
	map = (const clipMap_t *)world->mapRef;
	if ( !map->visibility ) {
		return NULL;
	}
	if ( cluster < 0 || cluster >= map->numClusters || !map->vised ) {
		return map->visibility;
	}
	return map->visibility + (size_t)cluster * (size_t)map->clusterBytes;
}

/* =========================================================================
 * Synchronous parallel batch executor via Jobs_RunRangeSync
 * ========================================================================= */

typedef struct cmTraceBatchContext_s {
	const cmWorldReadOnly_t *world;
	cmTraceScratchPool_t    *pool;
	int                     *outShaderNums;
	uint8_t                 *handledMask;
} cmTraceBatchContext_t;

static jobStatus_t CM_RO_BatchRangeKernel( jobRangeContext_t *ctx ) {
	const cmTraceBatchContext_t *batch;
	const cmTraceRequest_t *reqs;
	trace_t *results;
	cmTraceScratch_t *scratch;
	uint32_t i;

	if ( !ctx || !ctx->userContext || !ctx->input || !ctx->output ) {
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	batch = (const cmTraceBatchContext_t *)ctx->userContext;
	reqs = (const cmTraceRequest_t *)ctx->input;
	results = (trace_t *)ctx->output;
	scratch = CM_RO_PoolSlotAt( batch->pool, ctx->workerIndex );
	if ( !scratch ) {
		return JOB_STATUS_OUT_OF_MEMORY;
	}

	for ( i = ctx->begin; i < ctx->end; i++ ) {
		const cmTraceRequest_t *req = &reqs[i];
		const qboolean capsule = ( req->flags & CM_TRACE_REQ_CAPSULE ) ? qtrue : qfalse;
		cmReadOnlyStatus_t st;

		if ( ( i & 31u ) == 0u && Jobs_ShouldCancel( ctx ) ) {
			return JOB_STATUS_CANCELLED;
		}

		if ( req->flags & CM_TRACE_REQ_TRANSFORMED ) {
			st = CM_WorldTransformedBoxTraceReadOnly( batch->world, scratch, &results[i],
			                                          req->start, req->end, req->mins, req->maxs,
			                                          req->model, req->brushmask,
			                                          req->origin, req->angles, capsule );
		} else {
			st = CM_WorldBoxTraceReadOnly( batch->world, scratch, &results[i],
			                               req->start, req->end, req->mins, req->maxs,
			                               req->model, req->brushmask, capsule );
		}

		if ( st == CM_RO_OK ) {
			if ( batch->outShaderNums ) {
				batch->outShaderNums[i] = scratch->lastShaderNum;
			}
			if ( batch->handledMask ) {
				batch->handledMask[i] = CM_RO_HANDLED_READONLY;
			}
		} else if ( st == CM_RO_FALLBACK_OWNER ) {
			if ( batch->outShaderNums ) {
				batch->outShaderNums[i] = 0;
			}
			if ( batch->handledMask ) {
				batch->handledMask[i] = CM_RO_HANDLED_NONE;
			}
		} else {
			ctx->failedIndex = i;
			ctx->errorCode = (int32_t)st;
			return JOB_STATUS_INVALID_ARGUMENT;
		}
	}

	return JOB_STATUS_OK;
}

static void CM_RO_AddCounterDelta( cmTraceCounters_t *dst,
                                   const cmTraceCounters_t *after,
                                   const cmTraceCounters_t *before ) {
	dst->traces += ( after->traces - before->traces );
	dst->brushTraces += ( after->brushTraces - before->brushTraces );
	dst->patchTraces += ( after->patchTraces - before->patchTraces );
	dst->terrainTraces += ( after->terrainTraces - before->terrainTraces );
	dst->pointContents += ( after->pointContents - before->pointContents );
	dst->stampWraps += ( after->stampWraps - before->stampWraps );
	dst->fallbackCount += ( after->fallbackCount - before->fallbackCount );
}

void CM_DefaultTraceBatchOptions( cmTraceBatchOptions_t *outOptions ) {
	if ( !outOptions ) {
		return;
	}
	Com_Memset( outOptions, 0, sizeof( *outOptions ) );
	outOptions->scopeMask = JOB_SCOPE_MASK_MAP;
	outOptions->priority = JOB_PRIORITY_FOREGROUND;
	outOptions->grain = 0u;
	outOptions->minParallelCount = 0u;
	outOptions->allowOwnerFallback = 0;
}

cmReadOnlyStatus_t CM_WorldTraceBatch( const cmWorldReadOnly_t *world,
                                       const cmTraceRequest_t *reqs,
                                       trace_t *outResults,
                                       uint32_t count,
                                       const cmTraceBatchOptions_t *options,
                                       cmTraceBatchResult_t *outBatchResult ) {
	cmTraceBatchOptions_t opts;
	cmTraceBatchResult_t localResult;
	jobScopeMask_t effectiveScopeMask;
	cmTraceScratchPool_t *pool = NULL;
	size_t poolBytes = 0u;
	size_t inputBytes = 0u;
	size_t outputBytes = 0u;
	cmTraceCounters_t beforeCounters[JOB_HARD_MAX_WORKERS + 1u];
	uint8_t stackHandled[CM_RO_STACK_HANDLED_COUNT];
	uint8_t *handledMask = NULL;
	cmTraceBatchContext_t batchCtx;
	uint32_t p;
	uint32_t i;
	cmReadOnlyStatus_t status;

	JOBS_ASSERT_OWNER_THREAD( "CM_WorldTraceBatch" );

	Com_Memset( &localResult, 0, sizeof( localResult ) );
	localResult.totalCount = count;
	localResult.jobStatus = JOB_STATUS_OK;
	localResult.rejectReason = JOB_REJECT_NONE;

	if ( options ) {
		opts = *options;
	} else {
		CM_DefaultTraceBatchOptions( &opts );
	}
	effectiveScopeMask = ( opts.scopeMask ? opts.scopeMask : JOB_SCOPE_MASK_MAP ) | JOB_SCOPE_MASK_MAP;

	if ( !world || !world->mapRef || world->generation == 0u ||
	     ( count > 0u && ( !reqs || !outResults ) ) ) {
		localResult.jobStatus = JOB_STATUS_INVALID_ARGUMENT;
		localResult.rejectReason = JOB_REJECT_INVALID_ARGUMENT;
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_INVALID_ARGUMENT;
	}

	if ( !CM_WorldTraceIsValid( world ) || !Jobs_ScopeMaskOpen( effectiveScopeMask ) ) {
		localResult.jobStatus = JOB_STATUS_CANCELLED;
		localResult.rejectReason = JOB_REJECT_SCOPE_CLOSED;
		localResult.cancelled = 1;
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_SCOPE_CLOSED;
	}

	if ( count == 0u ) {
		localResult.ranInline = 1;
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_OK;
	}

	if ( !Jobs_CheckedMulSize( (size_t)count, sizeof( cmTraceRequest_t ), &inputBytes ) ||
	     !Jobs_CheckedMulSize( (size_t)count, sizeof( trace_t ), &outputBytes ) ) {
		localResult.jobStatus = JOB_STATUS_INVALID_ARGUMENT;
		localResult.rejectReason = JOB_REJECT_OVERFLOW;
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_INVALID_ARGUMENT;
	}

	status = CM_WorldTraceEnsureScratchPool( world, &pool, &poolBytes );
	if ( status != CM_RO_OK ) {
		localResult.jobStatus = ( status == CM_RO_SCOPE_CLOSED )
			? JOB_STATUS_CANCELLED : JOB_STATUS_OUT_OF_MEMORY;
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return status;
	}

	if ( opts.outHandledMask ) {
		handledMask = opts.outHandledMask;
	} else if ( count <= CM_RO_STACK_HANDLED_COUNT ) {
		handledMask = stackHandled;
	} else {
		if ( pool->fallbackFlagsCapacity < count ) {
			uint8_t *grown = (uint8_t *)realloc( pool->fallbackFlags, (size_t)count );
			if ( !grown ) {
				localResult.jobStatus = JOB_STATUS_OUT_OF_MEMORY;
				if ( outBatchResult ) {
					*outBatchResult = localResult;
				}
				return CM_RO_OUT_OF_MEMORY;
			}
			pool->fallbackFlags = grown;
			pool->fallbackFlagsCapacity = count;
		}
		handledMask = pool->fallbackFlags;
	}
	Com_Memset( handledMask, 0, (size_t)count );

	for ( p = 0u; p < pool->participantSlots; p++ ) {
		const cmTraceScratch_t *slot = CM_RO_PoolSlotAt( pool, p );
		beforeCounters[p] = slot->counters;
	}

	batchCtx.world = world;
	batchCtx.pool = pool;
	batchCtx.outShaderNums = opts.outShaderNums;
	batchCtx.handledMask = handledMask;

	if ( ( opts.minParallelCount > 0u && count < opts.minParallelCount ) ||
	     Jobs_WorkerCount() == 0u ) {
		jobRangeContext_t inlineCtx;
		Com_Memset( &inlineCtx, 0, sizeof( inlineCtx ) );
		inlineCtx.input = reqs;
		inlineCtx.inputBytes = inputBytes;
		inlineCtx.output = outResults;
		inlineCtx.outputBytes = outputBytes;
		inlineCtx.userContext = &batchCtx;
		inlineCtx.begin = 0u;
		inlineCtx.end = count;
		inlineCtx.totalCount = count;
		inlineCtx.chunkIndex = 0u;
		inlineCtx.chunkCount = 1u;
		inlineCtx.workerIndex = 0u;
		inlineCtx.isOwnerThread = 1;

		localResult.jobStatus = CM_RO_BatchRangeKernel( &inlineCtx );
		localResult.ranInline = 1;
	} else {
		jobRangeDesc_t desc;
		jobGroupResult_t groupRes;
		jobRejectReason_t rejectReason = JOB_REJECT_NONE;

		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = effectiveScopeMask;
		desc.priority = opts.priority;
		desc.count = count;
		desc.grain = opts.grain;
		desc.fn = CM_RO_BatchRangeKernel;
		desc.input = reqs;
		desc.inputBytes = inputBytes;
		desc.output = outResults;
		desc.outputBytes = outputBytes;
		desc.userContext = &batchCtx;
		desc.extraBytes = poolBytes;
		desc.minScratchBytes = 0u;
		if ( Jobs_PinIsValid( world->worldPin ) ) {
			desc.pins[0] = world->worldPin;
			desc.pinCount = 1u;
		}

		Com_Memset( &groupRes, 0, sizeof( groupRes ) );
		localResult.jobStatus = Jobs_RunRangeSync( &desc, &groupRes, &rejectReason );
		localResult.rejectReason = rejectReason;
		localResult.ranInline = groupRes.ranInline;
		if ( localResult.jobStatus == JOB_STATUS_CANCELLED || !groupRes.scopesValid ) {
			localResult.cancelled = 1;
		}
	}

	/* Deterministic reduction across participant indices 0..participantSlots-1. */
	for ( p = 0u; p < pool->participantSlots; p++ ) {
		const cmTraceScratch_t *slot = CM_RO_PoolSlotAt( pool, p );
		CM_RO_AddCounterDelta( &localResult.counters, &slot->counters, &beforeCounters[p] );
	}

	if ( localResult.cancelled || localResult.jobStatus == JOB_STATUS_CANCELLED ) {
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_SCOPE_CLOSED;
	}
	if ( localResult.jobStatus != JOB_STATUS_OK ) {
		if ( outBatchResult ) {
			*outBatchResult = localResult;
		}
		return CM_RO_INVALID_ARGUMENT;
	}

	/* Count handled vs fallback items and execute owner fallback in ascending input order. */
	for ( i = 0u; i < count; i++ ) {
		if ( handledMask[i] == CM_RO_HANDLED_READONLY ) {
			localResult.readOnlyCount++;
		} else {
			localResult.fallbackCount++;
			if ( opts.allowOwnerFallback ) {
				const cmTraceRequest_t *req = &reqs[i];
				const qboolean capsule = ( req->flags & CM_TRACE_REQ_CAPSULE ) ? qtrue : qfalse;

				if ( req->flags & CM_TRACE_REQ_TRANSFORMED ) {
					CM_TransformedBoxTrace( &outResults[i], req->start, req->end,
					                        req->mins, req->maxs, req->model, req->brushmask,
					                        req->origin, req->angles, capsule );
				} else {
					CM_BoxTrace( &outResults[i], req->start, req->end,
					             req->mins, req->maxs, req->model, req->brushmask, capsule );
				}
				if ( opts.outShaderNums ) {
					opts.outShaderNums[i] = CM_LastTraceShaderNum();
				}
				handledMask[i] = CM_RO_HANDLED_FALLBACK;
			}
		}
	}

	if ( outBatchResult ) {
		*outBatchResult = localResult;
	}
	if ( localResult.fallbackCount > 0u && !opts.allowOwnerFallback ) {
		return CM_RO_FALLBACK_OWNER;
	}
	return CM_RO_OK;
}
