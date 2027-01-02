/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * Dynamically loadable callback module for JOB-03 lifetime and pinning tests.
 *
 * Built as a standalone shared module (.dll / .so / .dylib) with zero link
 * dependency on the executor so the test host can load it, dispatch worker
 * chunks directly into its code segment, drain scopes/pins, unload the module,
 * and prove zero executions occur after unload.
 */

#include "job_scope_callback_module.h"

#include <stddef.h>
#include <stdint.h>

static uint32_t JobTestMod_Signature( void ) {
	return 0x4A304233u; /* 'J0B3' */
}

static jobStatus_t JobTestMod_RangeCallback( jobRangeContext_t *ctx ) {
	const jobTestModBatch_t *batch;
	const uint32_t          *inVals;
	uint32_t                *outVals;
	uint32_t                 i;
	jobStatus_t              result = JOB_STATUS_OK;

	if ( ctx == NULL || ctx->userContext == NULL ) {
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	batch = (const jobTestModBatch_t *)ctx->userContext;

	if ( batch->hooks.onEnter != NULL ) {
		batch->hooks.onEnter( batch->hooks.hostCtx, ctx->chunkIndex, ctx->begin, ctx->end, ctx );
	}

	if ( batch->hooks.onWaitGate != NULL ) {
		batch->hooks.onWaitGate( batch->hooks.hostCtx, ctx->chunkIndex, ctx );
	}

	if ( batch->hooks.checkUnloaded != NULL && batch->hooks.checkUnloaded( batch->hooks.hostCtx ) ) {
		result = JOB_STATUS_CORRUPT_DATA;
		ctx->failedIndex = ctx->begin;
		ctx->errorCode = -999;
		if ( batch->hooks.onExit != NULL ) {
			batch->hooks.onExit( batch->hooks.hostCtx, ctx->chunkIndex, result, ctx );
		}
		return result;
	}

	if ( batch->failAtChunk != JOB_INDEX_NONE && ctx->chunkIndex == batch->failAtChunk ) {
		uint32_t failIdx = ctx->begin + batch->failItemOffset;
		if ( failIdx >= ctx->end ) {
			failIdx = ctx->begin;
		}
		ctx->failedIndex = failIdx;
		ctx->errorCode = batch->failErrorCode;
		result = batch->failStatus != JOB_STATUS_OK ? batch->failStatus : JOB_STATUS_FAILED;
		if ( batch->hooks.onExit != NULL ) {
			batch->hooks.onExit( batch->hooks.hostCtx, ctx->chunkIndex, result, ctx );
		}
		return result;
	}

	inVals = (const uint32_t *)ctx->input;
	outVals = (uint32_t *)ctx->output;
	if ( inVals != NULL && outVals != NULL ) {
		for ( i = ctx->begin; i < ctx->end; ++i ) {
			outVals[i] = ( inVals[i] ^ batch->moduleTag ) + ( i * 17u ) + 3u;
		}
	}

	if ( batch->hooks.onExit != NULL ) {
		batch->hooks.onExit( batch->hooks.hostCtx, ctx->chunkIndex, result, ctx );
	}
	return result;
}

JOB_TEST_MOD_EXPORT int JobTestMod_GetApi( uint32_t expectedVersion, jobTestModApi_t *outApi ) {
	if ( expectedVersion != JOB_TEST_MOD_API_VERSION || outApi == NULL ) {
		return 0;
	}
	outApi->apiVersion = JOB_TEST_MOD_API_VERSION;
	outApi->rangeCallback = JobTestMod_RangeCallback;
	outApi->getModuleSignature = JobTestMod_Signature;
	return 1;
}
