/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#ifndef FNTECH3_TESTS_JOB_SCOPE_CALLBACK_MODULE_H
#define FNTECH3_TESTS_JOB_SCOPE_CALLBACK_MODULE_H

#include "../code/qcommon/jobs.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined( _WIN32 )
#define JOB_TEST_MOD_EXPORT __declspec( dllexport )
#elif defined( __GNUC__ ) || defined( __clang__ )
#define JOB_TEST_MOD_EXPORT __attribute__( ( visibility( "default" ) ) )
#else
#define JOB_TEST_MOD_EXPORT
#endif

#define JOB_TEST_MOD_API_VERSION 1u

/*
 * External coordination block owned by the test host (never inside the module
 * image so the host may inspect counters safely after FreeLibrary / dlclose).
 */
typedef struct jobTestModWaitHooks_s {
	void ( *onEnter )( void *hostCtx, uint32_t chunkIndex, uint32_t begin, uint32_t end,
	                   const jobRangeContext_t *rangeCtx );
	void ( *onWaitGate )( void *hostCtx, uint32_t chunkIndex, const jobRangeContext_t *rangeCtx );
	void ( *onExit )( void *hostCtx, uint32_t chunkIndex, jobStatus_t status,
	                  const jobRangeContext_t *rangeCtx );
	int  ( *checkUnloaded )( void *hostCtx );
	void *hostCtx;
} jobTestModWaitHooks_t;

typedef struct jobTestModBatch_s {
	uint32_t             moduleTag;
	uint32_t             failAtChunk;       /* JOB_INDEX_NONE = no failure */
	uint32_t             failItemOffset;    /* offset within chunk [0, end-begin) */
	jobStatus_t          failStatus;
	int32_t              failErrorCode;
	int                  pollCancelLoop;    /* 1 = wait gate checks Jobs_ShouldCancel */
	jobTestModWaitHooks_t hooks;
} jobTestModBatch_t;

typedef struct jobTestModApi_s {
	uint32_t     apiVersion;
	jobRangeFn_t rangeCallback;
	uint32_t ( *getModuleSignature )( void );
} jobTestModApi_t;

typedef int ( *jobTestModGetApiFn_t )( uint32_t expectedVersion, jobTestModApi_t *outApi );

JOB_TEST_MOD_EXPORT int JobTestMod_GetApi( uint32_t expectedVersion, jobTestModApi_t *outApi );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_TESTS_JOB_SCOPE_CALLBACK_MODULE_H */
