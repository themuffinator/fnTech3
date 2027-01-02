/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/* C translation unit linked into fntech3_jobs_tests to prove C and C++
 * callers interoperate seamlessly against the same jobs.h ABI and pool. */

#include "jobs.h"

#include <stdint.h>

typedef struct cCallerBatch_s {
	uint32_t seed;
} cCallerBatch_t;

static jobStatus_t CCallerKernel( jobRangeContext_t *ctx ) {
	const uint32_t *in = (const uint32_t *)ctx->input;
	uint32_t *out = (uint32_t *)ctx->output;
	const cCallerBatch_t *batch = (const cCallerBatch_t *)ctx->userContext;
	uint32_t i;

	if ( !Jobs_InKernelContext() ) {
		return JOB_STATUS_FAILED;
	}
	for ( i = ctx->begin; i < ctx->end; ++i ) {
		out[i] = ( in[i] ^ batch->seed ) + ( i * 7u );
	}
	return JOB_STATUS_OK;
}

int Jobs_TestCCallerInterop( uint32_t count, uint32_t grain, uint32_t seed ) {
	uint32_t input[257];
	uint32_t output[257];
	cCallerBatch_t batch;
	jobRangeDesc_t desc;
	jobGroup_t group;
	jobGroupResult_t res;
	jobRejectReason_t reject = JOB_REJECT_NONE;
	uint32_t i;

	if ( count > 257u ) {
		return -1;
	}
	for ( i = 0u; i < count; ++i ) {
		input[i] = i * 13u + 5u;
		output[i] = 0u;
	}
	batch.seed = seed;

	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.count = count;
	desc.grain = grain;
	desc.fn = CCallerKernel;
	desc.input = input;
	desc.inputBytes = (size_t)count * sizeof( uint32_t );
	desc.output = output;
	desc.outputBytes = (size_t)count * sizeof( uint32_t );
	desc.userContext = &batch;

	group = Jobs_SubmitRange( &desc, &reject );
	if ( !Jobs_GroupIsValid( group ) || reject != JOB_REJECT_NONE ) {
		return -2;
	}
	if ( Jobs_Wait( group, &res ) != JOB_GROUP_COMPLETED ) {
		Jobs_Release( group );
		return -3;
	}
	if ( !Jobs_GroupCanPublish( group ) || res.status != JOB_STATUS_OK ) {
		Jobs_Release( group );
		return -4;
	}
	if ( Jobs_Release( group ) != 1 ) {
		return -5;
	}
	for ( i = 0u; i < count; ++i ) {
		if ( output[i] != ( ( input[i] ^ seed ) + ( i * 7u ) ) ) {
			return -6;
		}
	}
	return 0;
}
