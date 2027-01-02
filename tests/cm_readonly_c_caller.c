/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * Pure C caller smoke test for code/qcommon/cm_readonly.h.
 * Proves the header compiles cleanly in strict C11 with zero warnings and
 * that every public C entry point is callable from C translation units.
 */

#include "cm_readonly.h"

#include <stdlib.h>
#include <string.h>

int CM_ReadOnlyRunCCallerCheck( const vec3_t rayStart,
                                const vec3_t rayEnd,
                                int brushmask,
                                const trace_t *expectedWorldTrace,
                                int expectedContents,
                                int expectedLeaf ) {
	cmWorldReadOnly_t world;
	jobPin_t pin = JOB_PIN_INVALID_INIT;
	cmTraceScratch_t scratch;
	size_t scratchBytes;
	void *scratchMem = NULL;
	trace_t roTrace;
	trace_t transformedTrace;
	cmTraceRequest_t reqs[2];
	trace_t batchOut[2];
	int shaderNums[2] = { -1, -1 };
	uint8_t handledMask[2] = { 0u, 0u };
	cmTraceBatchOptions_t opts;
	cmTraceBatchResult_t batchRes;
	cmWorldTraceMemoryStats_t memStats;
	int contents = -1;
	int transformedContents = -1;
	int leafnum = -1;
	const byte *pvs;
	vec3_t zero = { 0.0f, 0.0f, 0.0f };
	cmReadOnlyStatus_t st;

	st = CM_WorldTraceAcquire( &world, &pin );
	if ( st != CM_RO_OK || !CM_WorldTraceIsValid( &world ) || !Jobs_PinIsValid( pin ) ) {
		return 1;
	}

	scratchBytes = CM_WorldTraceScratchBytes( &world );
	if ( scratchBytes > 0u ) {
		scratchMem = malloc( scratchBytes );
		if ( !scratchMem ) {
			CM_WorldTraceRelease( &world );
			return 2;
		}
	}

	if ( CM_TraceScratchInit( &scratch, &world, scratchMem, scratchBytes ) != CM_RO_OK ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 3;
	}

	st = CM_WorldBoxTraceReadOnly( &world, &scratch, &roTrace,
	                               rayStart, rayEnd, vec3_origin, vec3_origin,
	                               0, brushmask, qfalse );
	if ( st != CM_RO_OK ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 4;
	}
	if ( expectedWorldTrace && memcmp( &roTrace, expectedWorldTrace, sizeof( trace_t ) ) != 0 ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 5;
	}

	st = CM_WorldTransformedBoxTraceReadOnly( &world, &scratch, &transformedTrace,
	                                          rayStart, rayEnd, vec3_origin, vec3_origin,
	                                          0, brushmask, zero, zero, qfalse );
	if ( st != CM_RO_OK || memcmp( &transformedTrace, &roTrace, sizeof( trace_t ) ) != 0 ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 6;
	}

	leafnum = CM_WorldPointLeafnumReadOnly( &world, rayStart );
	if ( leafnum != expectedLeaf ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 7;
	}

	st = CM_WorldPointContentsReadOnly( &world, rayStart, 0, &contents );
	if ( st != CM_RO_OK || contents != expectedContents ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 8;
	}

	st = CM_WorldTransformedPointContentsReadOnly( &world, rayStart, 0, zero, zero, &transformedContents );
	if ( st != CM_RO_OK || transformedContents != expectedContents ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 9;
	}

	pvs = CM_WorldClusterPVSReadOnly( &world, 0 );
	(void)pvs;

	memset( reqs, 0, sizeof( reqs ) );
	VectorCopy( rayStart, reqs[0].start );
	VectorCopy( rayEnd, reqs[0].end );
	reqs[0].model = 0;
	reqs[0].brushmask = brushmask;
	reqs[0].flags = CM_TRACE_REQ_NONE;

	VectorCopy( rayStart, reqs[1].start );
	VectorCopy( rayEnd, reqs[1].end );
	reqs[1].model = 0;
	reqs[1].brushmask = brushmask;
	reqs[1].flags = CM_TRACE_REQ_TRANSFORMED;

	CM_DefaultTraceBatchOptions( &opts );
	opts.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND;
	opts.outShaderNums = shaderNums;
	opts.outHandledMask = handledMask;

	st = CM_WorldTraceBatch( &world, reqs, batchOut, 2u, &opts, &batchRes );
	if ( st != CM_RO_OK ||
	     batchRes.readOnlyCount != 2u ||
	     batchRes.fallbackCount != 0u ||
	     handledMask[0] != 1u ||
	     handledMask[1] != 1u ||
	     memcmp( &batchOut[0], &roTrace, sizeof( trace_t ) ) != 0 ||
	     memcmp( &batchOut[1], &roTrace, sizeof( trace_t ) ) != 0 ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 10;
	}

	CM_TraceScratchReset( &scratch );
	CM_WorldTraceGetMemoryStats( &memStats );
	if ( memStats.worldGeneration != world.generation ) {
		free( scratchMem );
		CM_WorldTraceRelease( &world );
		return 11;
	}

	free( scratchMem );
	CM_WorldTraceRelease( &world );
	return 0;
}
