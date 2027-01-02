/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/* Standalone pure-C11 test executable exercising code/qcommon/jobs.h. */

#include "jobs.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct cAllocTracker_s {
	size_t allocCalls;
	size_t freeCalls;
	size_t liveBlocks;
} cAllocTracker_t;

typedef struct cTrackedHeader_s {
	void *raw;
} cTrackedHeader_t;

static void *CTestAlloc( size_t bytes, size_t alignment, void *userData ) {
	cAllocTracker_t *tracker = (cAllocTracker_t *)userData;
	size_t align = alignment < sizeof( void * ) ? sizeof( void * ) : alignment;
	size_t total = bytes + align + sizeof( cTrackedHeader_t );
	void *raw = malloc( total );
	uintptr_t addr;
	uintptr_t aligned;
	cTrackedHeader_t *hdr;

	if ( !raw ) {
		return NULL;
	}
	addr = (uintptr_t)raw + sizeof( cTrackedHeader_t );
	aligned = ( addr + ( align - 1u ) ) & ~(uintptr_t)( align - 1u );
	hdr = (cTrackedHeader_t *)( aligned - sizeof( cTrackedHeader_t ) );
	hdr->raw = raw;
	tracker->allocCalls++;
	tracker->liveBlocks++;
	return (void *)aligned;
}

static void CTestFree( void *ptr, void *userData ) {
	cAllocTracker_t *tracker = (cAllocTracker_t *)userData;
	cTrackedHeader_t *hdr;
	if ( !ptr ) {
		return;
	}
	hdr = (cTrackedHeader_t *)( (uintptr_t)ptr - sizeof( cTrackedHeader_t ) );
	free( hdr->raw );
	tracker->freeCalls++;
	assert( tracker->liveBlocks > 0u );
	tracker->liveBlocks--;
}

typedef struct cScaleParams_s {
	uint32_t multiplier;
	uint32_t addend;
	uint32_t *hitCounts;
} cScaleParams_t;

static jobStatus_t CScaleKernel( jobRangeContext_t *ctx ) {
	const uint32_t *in = (const uint32_t *)ctx->input;
	uint32_t *out = (uint32_t *)ctx->output;
	const cScaleParams_t *params = (const cScaleParams_t *)ctx->userContext;
	uint32_t i;

	assert( Jobs_InKernelContext() == 1 );
	assert( ctx->begin < ctx->end );
	assert( ctx->end <= ctx->totalCount );
	if ( ctx->scratchBytes >= 64u ) {
		uint32_t *scratch = (uint32_t *)ctx->scratch;
		scratch[0] = ctx->chunkIndex ^ 0xA5A55A5Au;
		scratch[1] = ctx->workerIndex;
	}

	for ( i = ctx->begin; i < ctx->end; ++i ) {
		out[i] = in[i] * params->multiplier + params->addend + i;
		if ( params->hitCounts != NULL ) {
			params->hitCounts[i] += 1u;
		}
	}

	if ( ctx->scratchBytes >= 64u ) {
		const uint32_t *scratch = (const uint32_t *)ctx->scratch;
		assert( scratch[0] == ( ctx->chunkIndex ^ 0xA5A55A5Au ) );
		assert( scratch[1] == ctx->workerIndex );
	}
	return JOB_STATUS_OK;
}

typedef struct cViolationState_s {
	int count;
	char lastIface[64];
} cViolationState_t;

static void CViolationHandler( const char *iface, void *userData ) {
	cViolationState_t *st = (cViolationState_t *)userData;
	st->count++;
	if ( iface != NULL ) {
		size_t n = strlen( iface );
		if ( n >= sizeof( st->lastIface ) ) {
			n = sizeof( st->lastIface ) - 1u;
		}
		memcpy( st->lastIface, iface, n );
		st->lastIface[n] = '\0';
	}
}

static void CNoopViolationHandler( const char *iface, void *userData ) {
	(void)iface;
	(void)userData;
}

static jobStatus_t CForbiddenKernel( jobRangeContext_t *ctx ) {
	(void)ctx;
	Jobs_AssertOwnerThread( "C_Z_Malloc" );
	return JOB_STATUS_OK;
}

static void CPinReleasedCb( void *ctx ) {
	int *released = (int *)ctx;
	*released += 1;
}

typedef struct cCleanupOrder_s {
	int order[4];
	int count;
} cCleanupOrder_t;

typedef struct cCleanupEntry_s {
	cCleanupOrder_t *log;
	int id;
} cCleanupEntry_t;

static void CCleanupCb( void *ctx ) {
	cCleanupEntry_t *entry = (cCleanupEntry_t *)ctx;
	assert( entry->log->count < 4 );
	entry->log->order[entry->log->count++] = entry->id;
}

static void TestZeroWorkerPureC( void ) {
	cAllocTracker_t alloc = { 0u, 0u, 0u };
	jobConfig_t cfg;
	jobRangeDesc_t desc;
	jobGroup_t group;
	jobGroupResult_t res;
	jobRejectReason_t reject = JOB_REJECT_NONE;
	jobStats_t stats;
	uint32_t input[137];
	uint32_t output[137];
	uint32_t hits[137];
	cScaleParams_t params;
	uint32_t i;
	int pinReleased = 0;
	jobPin_t pin;

	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 0;
	cfg.allocator.allocFn = CTestAlloc;
	cfg.allocator.freeFn = CTestFree;
	cfg.allocator.userData = &alloc;

	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
	assert( Jobs_Init( &cfg ) == JOB_INIT_ALREADY_INITIALIZED );
	assert( Jobs_IsInitialized() == 1 );
	assert( Jobs_WorkerCount() == 0u );
	assert( alloc.allocCalls == 0u );

	for ( i = 0u; i < 137u; ++i ) {
		input[i] = i * 3u + 7u;
		output[i] = 0u;
		hits[i] = 0u;
	}
	params.multiplier = 5u;
	params.addend = 11u;
	params.hitCounts = hits;

	/* Empty range completes immediately without calling callback. */
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP;
	desc.count = 0u;
	desc.fn = NULL;
	group = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( group ) == 1 );
	assert( reject == JOB_REJECT_NONE );
	assert( Jobs_Poll( group, &res ) == JOB_GROUP_COMPLETED );
	assert( res.totalChunks == 0u );
	assert( res.canPublish == 1 );
	assert( Jobs_Release( group ) == 1 );
	assert( Jobs_Release( group ) == 0 );

	/* Odd range with pin in zero-worker inline mode. */
	pin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, CPinReleasedCb, &pinReleased );
	assert( Jobs_PinIsValid( pin ) == 1 );
	assert( Jobs_PinRefCount( pin ) == 1u );

	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.count = 137u;
	desc.grain = 17u;
	desc.fn = CScaleKernel;
	desc.input = input;
	desc.inputBytes = sizeof( input );
	desc.output = output;
	desc.outputBytes = sizeof( output );
	desc.userContext = &params;
	desc.bytesPerItem = sizeof( uint32_t );
	desc.pins[0] = pin;
	desc.pinCount = 1u;

	group = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( group ) == 1 );
	assert( Jobs_PinRefCount( pin ) == 2u );
	assert( Jobs_Wait( group, &res ) == JOB_GROUP_COMPLETED );
	assert( res.ranInline == 1 );
	assert( res.canPublish == 1 );
	assert( Jobs_GroupCanPublish( group ) == 1 );
	assert( Jobs_Release( group ) == 1 );
	assert( Jobs_PinRefCount( pin ) == 1u );
	assert( Jobs_PinRelease( pin ) == 0u );
	assert( pinReleased == 1 );

	for ( i = 0u; i < 137u; ++i ) {
		assert( hits[i] == 1u );
		assert( output[i] == input[i] * 5u + 11u + i );
	}

	/* Overflow rejection before any work runs. */
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_FS;
	desc.count = 0x40000000u;
	desc.bytesPerItem = 16u;
	desc.fn = CScaleKernel;
	group = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( group ) == 0 );
	assert( reject == JOB_REJECT_OVERFLOW );

	/* LIFO error cleanup records & QuiesceForError. */
	{
		cCleanupOrder_t log;
		cCleanupEntry_t e1;
		cCleanupEntry_t e2;
		jobCleanupHandle_t h1;
		jobCleanupHandle_t h2;
		memset( &log, 0, sizeof( log ) );
		e1.log = &log;
		e1.id = 1;
		e2.log = &log;
		e2.id = 2;
		h1 = Jobs_RegisterCleanup( JOB_SCOPE_MASK_CONNECTION, CCleanupCb, &e1 );
		h2 = Jobs_RegisterCleanup( JOB_SCOPE_MASK_CONNECTION, CCleanupCb, &e2 );
		assert( Jobs_CleanupIsValid( h1 ) == 1 );
		assert( Jobs_CleanupIsValid( h2 ) == 1 );
		Jobs_QuiesceForError( JOB_SCOPE_MASK_CONNECTION );
		assert( log.count == 2 );
		assert( log.order[0] == 2 );
		assert( log.order[1] == 1 );
		assert( Jobs_UnregisterCleanup( h1 ) == 0 );
		assert( Jobs_ScopeIsOpen( JOB_SCOPE_CONNECTION ) == 0 );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_CONNECTION );
		assert( Jobs_ScopeIsOpen( JOB_SCOPE_CONNECTION ) == 1 );
	}

	Jobs_GetStats( &stats );
	assert( stats.activeWorkerPoolSize == 0u );
	assert( stats.wakeupsIssued == 0u );
	assert( stats.joinWaitSamples == 0u );
	assert( alloc.allocCalls == 0u );

	Jobs_Shutdown();
	Jobs_Shutdown(); /* Idempotent */
	assert( Jobs_IsInitialized() == 0 );
}

static void TestMultiWorkerPureC( void ) {
	cAllocTracker_t alloc = { 0u, 0u, 0u };
	jobConfig_t cfg;
	jobRangeDesc_t desc;
	jobGroupResult_t res;
	jobRejectReason_t reject = JOB_REJECT_NONE;
	uint32_t input[1024];
	uint32_t output[1024];
	uint32_t hits[1024];
	cScaleParams_t params;
	cViolationState_t violation;
	uint32_t i;
	size_t allocsAfterInit;

	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	cfg.allocator.allocFn = CTestAlloc;
	cfg.allocator.freeFn = CTestFree;
	cfg.allocator.userData = &alloc;

	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
	assert( Jobs_WorkerCount() == 2u );
	allocsAfterInit = alloc.allocCalls;
	assert( allocsAfterInit > 0u );

	for ( i = 0u; i < 1024u; ++i ) {
		input[i] = ( i * 17u ) ^ 0x1234u;
		output[i] = 0u;
		hits[i] = 0u;
	}
	params.multiplier = 3u;
	params.addend = 29u;
	params.hitCounts = hits;

	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_RENDERER;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.count = 1024u;
	desc.grain = 31u;
	desc.fn = CScaleKernel;
	desc.input = input;
	desc.inputBytes = sizeof( input );
	desc.output = output;
	desc.outputBytes = sizeof( output );
	desc.userContext = &params;

	assert( Jobs_RunRangeSync( &desc, &res, &reject ) == JOB_STATUS_OK );
	assert( reject == JOB_REJECT_NONE );
	assert( res.state == JOB_GROUP_COMPLETED );
	assert( res.canPublish == 1 );
	assert( res.ranInline == 0 );
	assert( alloc.allocCalls == allocsAfterInit );

	for ( i = 0u; i < 1024u; ++i ) {
		assert( hits[i] == 1u );
		assert( output[i] == input[i] * 3u + 29u + i );
	}

	/* Verify owner-thread guard trips from worker callback in C without racing
	 * shared handler state:
	 *  1) Single-chunk check verifies custom violation callback & interface name.
	 *  2) Multi-worker concurrent check verifies atomic ownerGuardViolations counter. */
	memset( &violation, 0, sizeof( violation ) );
	Jobs_SetThreadViolationHandler( CViolationHandler, &violation );
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = 1u;
	desc.grain = 1u;
	desc.fn = CForbiddenKernel;
	assert( Jobs_RunRangeSync( &desc, &res, &reject ) == JOB_STATUS_OK );
	assert( violation.count == 1 );
	assert( strcmp( violation.lastIface, "C_Z_Malloc" ) == 0 );

	Jobs_SetThreadViolationHandler( CNoopViolationHandler, NULL );
	desc.count = 4u;
	desc.grain = 1u;
	assert( Jobs_RunRangeSync( &desc, &res, &reject ) == JOB_STATUS_OK );
	Jobs_SetThreadViolationHandler( NULL, NULL );
	{
		jobStats_t stats;
		Jobs_GetStats( &stats );
		assert( stats.ownerGuardViolations == 5u );
	}

	Jobs_Shutdown();
	assert( alloc.liveBlocks == 0u );
	assert( alloc.allocCalls == alloc.freeCalls );
}

int main( void ) {
	size_t sum = 0u;
	size_t prod = 0u;

	assert( Jobs_CheckedAddSize( 10u, 20u, &sum ) == 1 && sum == 30u );
	assert( Jobs_CheckedAddSize( (size_t)-1, 1u, &sum ) == 0 );
	assert( Jobs_CheckedMulSize( 100u, 200u, &prod ) == 1 && prod == 20000u );
	assert( Jobs_CheckedMulSize( (size_t)-1, 2u, &prod ) == 0 );

	TestZeroWorkerPureC();
	TestMultiWorkerPureC();

	printf( "fntech3_jobs_c_tests: PASS\n" );
	return 0;
}
