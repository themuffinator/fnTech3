/*
===========================================================================
Copyright (C) 2026-2027 fnTech3 contributors

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

fnTech3 source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with fnTech3 source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

#ifndef FNTECH3_PROFILE_H
#define FNTECH3_PROFILE_H 1

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COM_PROFILE_API_VERSION        1u
#define COM_PROFILE_MAX_THREADS        64u
#define COM_PROFILE_DEFAULT_RING_SPANS 4096u
#define COM_PROFILE_MIN_RING_SPANS     64u
#define COM_PROFILE_MAX_RING_SPANS     262144u
#define COM_PROFILE_MAX_STACK_DEPTH    32u
#define COM_PROFILE_NAME_LEN           48u
#define COM_PROFILE_DETAIL_LEN         48u

typedef enum {
	COM_PROF_CAT_ENGINE = 0,
	COM_PROF_CAT_FILESYSTEM,
	COM_PROF_CAT_LOAD,
	COM_PROF_CAT_RENDER_FRONT,
	COM_PROF_CAT_RENDER_BACK,
	COM_PROF_CAT_SERVER,
	COM_PROF_CAT_AUDIO,
	COM_PROF_CAT_CAPTURE,
	COM_PROF_CAT_JOB,
	COM_PROF_CAT_COUNT
} comProfileCategory_t;

typedef enum {
	COM_PROF_OUTCOME_OK = 0,
	COM_PROF_OUTCOME_SKIPPED,
	COM_PROF_OUTCOME_CANCELLED,
	COM_PROF_OUTCOME_FALLBACK,
	COM_PROF_OUTCOME_ERROR,
	COM_PROF_OUTCOME_TIMEOUT,
	COM_PROF_OUTCOME_COUNT
} comProfileOutcome_t;

enum {
	COM_PROF_FLAG_NONE        = 0u,
	COM_PROF_FLAG_PACING      = 1u << 0,
	COM_PROF_FLAG_BLOCKING_IO = 1u << 1,
	COM_PROF_FLAG_GPU_WAIT    = 1u << 2,
	COM_PROF_FLAG_GPU_UPLOAD  = 1u << 3,
	COM_PROF_FLAG_ASYNC       = 1u << 4,
	COM_PROF_FLAG_LOAD_STAGE  = 1u << 5
};

typedef struct comProfileSpan_s {
	uint64_t spanId;
	uint64_t parentSpanId;
	uint64_t dependencySpanId;
	uint64_t frameId;
	uint64_t tickId;
	uint64_t loadId;
	uint32_t viewId;
	uint32_t batchId;
	uint32_t threadId;
	uint32_t itemCount;
	uint64_t byteCount;
	int64_t  enqueueNs;
	int64_t  startNs;
	int64_t  endNs;
	int64_t  waitNs;
	int64_t  commitNs;
	uint16_t category;
	uint16_t outcome;
	uint32_t flags;
	char     name[COM_PROFILE_NAME_LEN];
	char     detail[COM_PROFILE_DETAIL_LEN];
} comProfileSpan_t;

typedef struct comProfileToken_s {
	uint64_t spanId;
	uint64_t parentSpanId;
	uint64_t dependencySpanId;
	uint64_t frameId;
	uint64_t tickId;
	uint64_t loadId;
	uint32_t viewId;
	uint32_t batchId;
	uint32_t flags;
	uint16_t category;
	uint16_t active;
	int64_t  enqueueNs;
	int64_t  startNs;
	char     name[COM_PROFILE_NAME_LEN];
	char     detail[COM_PROFILE_DETAIL_LEN];
} comProfileToken_t;

typedef struct comProfileStats_s {
	uint32_t enabled;
	uint32_t ringCapacityPerThread;
	uint32_t registeredThreads;
	uint32_t activeThreads;
	uint64_t totalRecorded;
	uint64_t totalDropped;
	uint64_t droppedOverflow;
	uint64_t droppedNoSlot;
	uint64_t droppedTorn;
	uint64_t currentFrameId;
	uint64_t currentTickId;
	uint64_t currentLoadId;
} comProfileStats_t;

typedef struct comProfileImport_s {
	uint32_t apiVersion;
	const volatile uint32_t *enabledFlag;
	int64_t  (*NowNs)( void );
	void     (*Begin)( comProfileToken_t *token, comProfileCategory_t category,
		const char *name, const char *detail, uint32_t viewId, uint32_t batchId,
		uint64_t dependencySpanId, int64_t enqueueNs, uint32_t flags );
	void     (*End)( comProfileToken_t *token, uint32_t itemCount, uint64_t byteCount,
		int64_t waitNs, int64_t commitNs, comProfileOutcome_t outcome );
	void     (*RecordSpan)( const comProfileSpan_t *span );
	void     (*SetThreadViewId)( uint32_t viewId );
	uint64_t (*CurrentSpanId)( void );
	uint64_t (*GetLoadId)( void );
} comProfileImport_t;

/*
 * Fast disabled check: when 0, callers skip timestamping, TLS lookups,
 * and ring buffer touches with a single relaxed load and branch.
 */
extern volatile uint32_t com_profileEnabledFlag;

#if defined(_MSC_VER)
#define COM_PROFILE_INLINE __inline
#else
#define COM_PROFILE_INLINE inline
#endif

static COM_PROFILE_INLINE int Com_ProfileEnabled( void ) {
	return com_profileEnabledFlag != 0u;
}

/* High-resolution monotonic clock (nanoseconds relative to process tracer init). */
int64_t Com_ProfileNowNs( void );

/* Lifecycle & configuration (owner thread). */
void Com_ProfileInit( void );
void Com_ProfileShutdown( void );
void Com_ProfileSyncCvars( void );
void Com_ProfileConfigure( uint32_t ringCapacityPerThread );
void Com_ProfileSetEnabled( int enabled );
void Com_ProfileReset( void );

/* Unwind any open spans on the calling thread (for Q_longjmp / Com_Error recovery). */
void Com_ProfileResetThreadStack( void );

/* Context IDs inherited automatically when a span leaves them zero. */
void     Com_ProfileSetFrameId( uint64_t frameId );
void     Com_ProfileSetTickId( uint64_t tickId );
uint64_t Com_ProfileBeginLoad( const char *mapName );
void     Com_ProfileEndLoad( uint64_t loadId, comProfileOutcome_t outcome );
uint64_t Com_ProfileGetLoadId( void );
void     Com_ProfileSetThreadViewId( uint32_t viewId );
uint64_t Com_ProfileCurrentSpanId( void );
void     Com_ProfileSetThreadName( const char *name );

/* Lock-free per-thread span recording. */
void Com_ProfileBegin( comProfileToken_t *token, comProfileCategory_t category,
	const char *name, const char *detail, uint32_t viewId, uint32_t batchId,
	uint64_t dependencySpanId, int64_t enqueueNs, uint32_t flags );
void Com_ProfileEnd( comProfileToken_t *token, uint32_t itemCount, uint64_t byteCount,
	int64_t waitNs, int64_t commitNs, comProfileOutcome_t outcome );
void Com_ProfileRecordSpan( const comProfileSpan_t *span );

/* Owner-side inspection and export (strictly outside the sample window). */
void   Com_ProfileGetStats( comProfileStats_t *outStats );
size_t Com_ProfileSnapshotSpans( comProfileSpan_t *outSpans, size_t maxSpans,
	comProfileStats_t *outStats );

char *Com_ProfileBuildReportJson( size_t *outLength );
char *Com_ProfileBuildChromeTraceJson( size_t *outLength );
char *Com_ProfileBuildSummaryText( uint32_t topN, size_t *outLength );
void  Com_ProfileFreeString( char *str );

/* Direct OS file export helper (returns 1 on success, 0 on failure). */
int Com_ProfileExportFile( const char *osPath, int chromeFormat );

/* Path containment check for homepath-relative dump filenames (1 = valid, 0 = rejected). */
int Com_ProfileValidateRelativePath( const char *qpath );

/* Category / outcome display names. */
const char *Com_ProfileCategoryName( uint16_t category );
const char *Com_ProfileOutcomeName( uint16_t outcome );

/* Read-only import table handed to renderer modules via refimport_t. */
const comProfileImport_t *Com_ProfileGetImportTable( void );

/* Compact inline fast-path helpers for C and C++ callers. */
static COM_PROFILE_INLINE void Com_ProfileBeginFast( comProfileToken_t *token,
	comProfileCategory_t category, const char *name, const char *detail,
	uint32_t viewId, uint32_t batchId, uint64_t dependencySpanId,
	int64_t enqueueNs, uint32_t flags ) {
	if ( Com_ProfileEnabled() ) {
		Com_ProfileBegin( token, category, name, detail, viewId, batchId,
			dependencySpanId, enqueueNs, flags );
	} else if ( token ) {
		token->active = 0;
	}
}

static COM_PROFILE_INLINE void Com_ProfileEndFast( comProfileToken_t *token,
	uint32_t itemCount, uint64_t byteCount, int64_t waitNs, int64_t commitNs,
	comProfileOutcome_t outcome ) {
	if ( token && token->active ) {
		Com_ProfileEnd( token, itemCount, byteCount, waitNs, commitNs, outcome );
	}
}

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_PROFILE_H */
