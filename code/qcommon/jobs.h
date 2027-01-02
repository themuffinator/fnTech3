/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#ifndef FNTECH3_QCOMMON_JOBS_H
#define FNTECH3_QCOMMON_JOBS_H

/*
 * Engine-owned bounded range job executor (pure C header).
 *
 * All C++17 STL types, allocator ownership, exceptions, mutexes, condition
 * variables, and OS thread handles remain strictly private inside jobs.cpp.
 *
 * Ownership and lifetime contract:
 *   - Only the engine owner thread submits, polls, waits, cancels, drains,
 *     releases, manages scope transitions, or publishes results.
 *   - Worker threads execute bounded half-open index ranges [begin, end),
 *     write only to disjoint output/private scratch, never wait on other
 *     jobs or the owner, and never touch engine globals, VMs, cvars, console,
 *     mutable filesystem, hunk/zone allocators, va(), renderer imports,
 *     OpenAL, or Com_Error.
 *   - In zero-worker mode (com_jobWorkers == 0, the initial default), no
 *     queue heap allocation, worker thread startup, or condition-variable
 *     wait occurs.
 *   - Scope, pin, and error-cleanup operations are idempotent, allocation-free,
 *     and safe before Jobs_Init, in 0-worker mode, or after Jobs_Shutdown.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Constants and limits
 * ========================================================================= */

#define JOB_HARD_MAX_WORKERS     16u
#define JOB_MAX_PINS_PER_GROUP   4u
#define JOB_INLINE_MAX_GROUPS    64u
#define JOB_INLINE_MAX_PINS      64u
#define JOB_MAX_CLEANUP_RECORDS  64u
#define JOB_INLINE_SCRATCH_BYTES ( 64u * 1024u )
#define JOB_INDEX_NONE           ( (uint32_t)0xFFFFFFFFu )

#if defined( _MSC_VER ) && !defined( __cplusplus ) && !defined( __clang__ )
#define JOB_STATIC_INLINE static __inline
#else
#define JOB_STATIC_INLINE static inline
#endif

/* =========================================================================
 * Engine lifetime scopes and generations
 * ========================================================================= */

typedef enum jobScopeId_e {
	JOB_SCOPE_MAP = 0,
	JOB_SCOPE_FS,
	JOB_SCOPE_RENDERER,
	JOB_SCOPE_SOUND,
	JOB_SCOPE_CONNECTION,
	JOB_SCOPE_COUNT
} jobScopeId_t;

typedef uint32_t jobScopeMask_t;

#define JOB_SCOPE_BIT( id )          ( (jobScopeMask_t)( 1u << (unsigned)( id ) ) )
#define JOB_SCOPE_MASK_NONE          ( (jobScopeMask_t)0u )
#define JOB_SCOPE_MASK_MAP           JOB_SCOPE_BIT( JOB_SCOPE_MAP )
#define JOB_SCOPE_MASK_FS            JOB_SCOPE_BIT( JOB_SCOPE_FS )
#define JOB_SCOPE_MASK_RENDERER      JOB_SCOPE_BIT( JOB_SCOPE_RENDERER )
#define JOB_SCOPE_MASK_SOUND         JOB_SCOPE_BIT( JOB_SCOPE_SOUND )
#define JOB_SCOPE_MASK_CONNECTION    JOB_SCOPE_BIT( JOB_SCOPE_CONNECTION )
#define JOB_SCOPE_MASK_ALL           ( (jobScopeMask_t)( ( 1u << JOB_SCOPE_COUNT ) - 1u ) )
#define JOB_SCOPE_ALL                JOB_SCOPE_MASK_ALL

/* Snapshot of scope generations captured at admission or on owner thread. */
typedef struct jobScopeSnapshot_s {
	jobScopeMask_t mask;
	uint64_t       generations[JOB_SCOPE_COUNT];
} jobScopeSnapshot_t;

/* =========================================================================
 * Generation-checked handles (generation 0 is always invalid)
 * ========================================================================= */

typedef struct jobGroup_s {
	uint32_t index;
	uint32_t generation;
} jobGroup_t;

typedef struct jobPin_s {
	uint32_t index;
	uint32_t generation;
} jobPin_t;

typedef struct jobCleanupHandle_s {
	uint32_t index;
	uint32_t generation;
} jobCleanupHandle_t;

#define JOB_GROUP_INVALID_INIT   { 0u, 0u }
#define JOB_PIN_INVALID_INIT     { 0u, 0u }
#define JOB_CLEANUP_INVALID_INIT { 0u, 0u }

JOB_STATIC_INLINE int Jobs_GroupIsValid( jobGroup_t group ) {
	return group.generation != 0u;
}

JOB_STATIC_INLINE int Jobs_PinIsValid( jobPin_t pin ) {
	return pin.generation != 0u;
}

JOB_STATIC_INLINE int Jobs_CleanupIsValid( jobCleanupHandle_t handle ) {
	return handle.generation != 0u;
}

/* =========================================================================
 * Priority, flags, status, rejection, and fallback enums
 * ========================================================================= */

typedef enum jobPriority_e {
	JOB_PRIORITY_FOREGROUND = 0, /* Needed this tick or view (highest) */
	JOB_PRIORITY_LOAD       = 1, /* Map / asset loading batches */
	JOB_PRIORITY_BACKGROUND = 2, /* Optional prefetch / background work (lowest) */
	JOB_PRIORITY_COUNT
} jobPriority_t;

typedef enum jobSubmitFlags_e {
	JOB_FLAG_NONE                  = 0u,
	JOB_FLAG_BLOCKING_IO           = ( 1u << 0 ), /* Bounded by maxBlockingIoChunks */
	JOB_FLAG_NO_CALLER_PARTICIPATE = ( 1u << 1 )  /* Jobs_Wait sleeps without claiming on caller */
} jobSubmitFlags_t;

typedef enum jobStatus_e {
	JOB_STATUS_OK               = 0,
	JOB_STATUS_CANCELLED        = -1,
	JOB_STATUS_FAILED           = -2,
	JOB_STATUS_INVALID_ARGUMENT = -3,
	JOB_STATUS_OUT_OF_MEMORY    = -4,
	JOB_STATUS_IO_ERROR         = -5,
	JOB_STATUS_CORRUPT_DATA     = -6,
	JOB_STATUS_EXCEPTION        = -7
} jobStatus_t;

typedef enum jobInitResult_e {
	JOB_INIT_OK                   = 0,  /* Requested worker mode active */
	JOB_INIT_FALLBACK_INLINE      = 1,  /* Fell back cleanly to 0-worker inline mode */
	JOB_INIT_ALREADY_INITIALIZED  = 2,  /* Idempotent no-op: already initialized */
	JOB_INIT_ERROR_INVALID_CONFIG = -1
} jobInitResult_t;

typedef enum jobRejectReason_e {
	JOB_REJECT_NONE = 0,
	JOB_REJECT_NOT_INITIALIZED,
	JOB_REJECT_INVALID_ARGUMENT,
	JOB_REJECT_SCOPE_CLOSED,
	JOB_REJECT_INVALID_PIN,
	JOB_REJECT_PIN_CLOSING,
	JOB_REJECT_OVERFLOW,
	JOB_REJECT_MEMORY_BUDGET,
	JOB_REJECT_SCRATCH_TOO_SMALL,
	JOB_REJECT_QUEUE_FULL,
	JOB_REJECT_WORKER_THREAD
} jobRejectReason_t;

typedef enum jobGroupState_e {
	JOB_GROUP_INVALID_HANDLE = 0,
	JOB_GROUP_PENDING,
	JOB_GROUP_COMPLETED,
	JOB_GROUP_FAILED,
	JOB_GROUP_CANCELLED
} jobGroupState_t;

typedef enum jobFallbackReason_e {
	JOB_FALLBACK_NONE = 0,
	JOB_FALLBACK_ZERO_WORKERS,
	JOB_FALLBACK_NOT_INITIALIZED,
	JOB_FALLBACK_ALLOC_FAILED,
	JOB_FALLBACK_THREAD_CREATE_FAILED,
	JOB_FALLBACK_QUEUE_FULL,
	JOB_FALLBACK_MEMORY_BUDGET,
	JOB_FALLBACK_SCRATCH_TOO_SMALL,
	JOB_FALLBACK_SMALL_RANGE
} jobFallbackReason_t;

/* =========================================================================
 * Allocator, callback, and descriptor types
 * ========================================================================= */

typedef void *( *jobAllocFn_t )( size_t bytes, size_t alignment, void *userData );
typedef void  ( *jobFreeFn_t )( void *ptr, void *userData );

typedef struct jobAllocator_s {
	jobAllocFn_t allocFn;
	jobFreeFn_t  freeFn;
	void        *userData;
} jobAllocator_t;

/* Passed to every chunk callback invocation. */
typedef struct jobRangeContext_s {
	const void *input;         /* Read-only input view */
	size_t      inputBytes;    /* Declared input view size in bytes */
	void       *output;        /* Disjoint output view */
	size_t      outputBytes;   /* Declared output view size in bytes */
	void       *userContext;   /* Immutable per-batch user descriptor */
	void       *scratch;       /* Private cache-line-aligned scratch buffer */
	size_t      scratchBytes;  /* Size of private scratch buffer in bytes */
	uint32_t    begin;         /* Inclusive chunk start index */
	uint32_t    end;           /* Exclusive chunk end index */
	uint32_t    totalCount;    /* Total batch item count */
	uint32_t    chunkIndex;    /* Zero-based deterministic chunk index */
	uint32_t    chunkCount;    /* Total chunk count for this batch */
	uint32_t    workerIndex;   /* 0..N-1 for workers; N for owner participant */
	int         isOwnerThread; /* 1 if executing on owner thread, 0 on worker */
	int32_t     errorCode;     /* Out: optional producer-specific code on failure */
	uint32_t    failedIndex;   /* Out: failing item in [begin, end); defaults to begin */
	const void *cancelToken;   /* Opaque token for Jobs_ShouldCancel(ctx) */
} jobRangeContext_t;

/* Returns JOB_STATUS_OK (0) on success or a non-zero jobStatus_t on failure. */
typedef jobStatus_t ( *jobRangeFn_t )( jobRangeContext_t *ctx );

/* Optional owner-thread cleanup attached to a group; runs exactly once on
 * Jobs_Release or Jobs_QuiesceForError outside all pool locks, strictly after
 * all worker execution has finished. */
typedef void ( *jobGroupCleanupFn_t )( void *cleanupCtx, int wasCancelled );

/* Engine-owned cleanup callback registered outside Q_longjmp stack frames. */
typedef void ( *jobCleanupFn_t )( void *cleanupCtx );

/* Owner-thread callback invoked when a pin's refcount reaches 0 outside locks. */
typedef void ( *jobPinReleaseFn_t )( void *releaseCtx );

/* Optional handler invoked when Jobs_AssertOwnerThread detects a violation. */
typedef void ( *jobThreadViolationFn_t )( const char *iface, void *userData );

typedef struct jobConfig_s {
	/* Startup-only worker policy (maps to com_jobWorkers):
	 *   0  -> inline mode (zero queue allocation, zero threads, zero waits)
	 *  -1  -> auto: min(4, max(0, availableCPUs - 1)) using process CPU allowance
	 *  >0  -> explicit count, clamped to hardMaxWorkers and memory budget. */
	int32_t        requestedWorkers;
	uint32_t       hardMaxWorkers;            /* Clamped to JOB_HARD_MAX_WORKERS */
	uint32_t       maxGroups;                 /* Fixed group table capacity (>= 1) */
	uint32_t       reservedForegroundGroups;  /* Slots reserved strictly for FOREGROUND */
	uint32_t       maxPins;                   /* Fixed pin table capacity (>= 1) */
	size_t         memoryBudgetBytes;         /* Total reserved byte budget */
	size_t         reservedForegroundBytes;   /* Bytes reserved strictly for FOREGROUND */
	size_t         perWorkerStackBudgetBytes; /* Stack budget charged per worker for sizing */
	size_t         scratchBytesPerWorker;     /* Private aligned scratch per participant */
	uint32_t       maxBackgroundActiveChunks; /* Concurrent cap for BACKGROUND chunks */
	uint32_t       maxBlockingIoChunks;       /* Concurrent cap for JOB_FLAG_BLOCKING_IO */
	uint32_t       agingWaitThresholdMs;      /* Wait age before slack promotion (0 = off) */
	uint32_t       inlineMinItems;            /* Optional inline cutoff for RunRangeSync */
	jobAllocator_t allocator;                 /* Optional custom allocator hooks */

	/* Test/diagnostic failure-injection hook:
	 *  -1 (default) disables injection.
	 * >=0 simulates thread-creation failure at that zero-based worker index
	 *     after earlier workers have started, proving clean stop/join + fallback. */
	int32_t        failThreadCreateAtIndex;
} jobConfig_t;

typedef struct jobRangeDesc_s {
	jobScopeMask_t      scopeMask;       /* Non-zero subset of JOB_SCOPE_MASK_ALL */
	jobPriority_t       priority;        /* FOREGROUND, LOAD, or BACKGROUND */
	uint32_t            flags;           /* Bitmask of jobSubmitFlags_t */
	uint32_t            count;           /* Item count in [0, count) */
	uint32_t            grain;           /* Items per chunk; 0 = auto (2..4/participant) */
	jobRangeFn_t        fn;              /* Chunk kernel (required when count > 0) */
	const void         *input;           /* Read-only input view */
	size_t              inputBytes;      /* Declared input size (overflow-checked) */
	void               *output;          /* Disjoint output view */
	size_t              outputBytes;     /* Declared output size (overflow-checked) */
	void               *userContext;     /* Optional immutable batch descriptor */
	size_t              bytesPerItem;    /* Budget charge per item (overflow-checked) */
	size_t              extraBytes;      /* Additional budget charge (overflow-checked) */
	size_t              minScratchBytes; /* Required per-worker scratch bytes */
	jobPin_t            pins[JOB_MAX_PINS_PER_GROUP];
	uint32_t            pinCount;        /* 0..JOB_MAX_PINS_PER_GROUP */
	jobGroupCleanupFn_t cleanupFn;       /* Optional owner-side cleanup callback */
	void               *cleanupCtx;      /* Argument passed to cleanupFn */
} jobRangeDesc_t;

typedef struct jobGroupResult_s {
	jobGroupState_t state;
	jobStatus_t     status;          /* JOB_STATUS_OK, CANCELLED, or first failing status */
	int32_t         errorCode;       /* Producer-specific code for first failure */
	uint32_t        failedIndex;     /* Minimum failing item index (JOB_INDEX_NONE if OK) */
	uint32_t        failedChunk;     /* Chunk index of first failure (JOB_INDEX_NONE if OK) */
	uint32_t        totalChunks;
	uint32_t        executedChunks;
	uint32_t        failedChunks;
	uint32_t        cancelledChunks;
	int             scopesValid;     /* 1 iff all captured scope generations still match */
	int             canPublish;      /* 1 iff COMPLETED && status==OK && scopesValid */
	int             ranInline;       /* 1 if executed via inline/serial path */
} jobGroupResult_t;

typedef struct jobStats_s {
	/* Active configuration */
	int32_t  requestedWorkers;
	uint32_t detectedCpus;
	uint32_t activeWorkerPoolSize;
	uint32_t maxGroups;
	size_t   memoryBudgetBytes;
	size_t   scratchBytesPerWorker;

	/* Current occupancy */
	uint32_t currentQueueDepth;
	uint32_t currentActiveWorkers;
	size_t   currentReservedBytes;
	uint32_t currentActivePins;

	/* High-water marks */
	uint32_t peakQueueDepth;
	uint32_t peakActiveWorkers;
	size_t   peakReservedBytes;
	uint32_t peakActivePins;

	/* Lifetime counters */
	uint64_t submittedGroups;
	uint64_t completedGroups;
	uint64_t failedGroups;
	uint64_t cancelledGroups;
	uint64_t rejectedSubmissions;
	uint64_t inlineFallbackCount;
	uint64_t chunksExecutedWorker;
	uint64_t chunksExecutedOwner;
	uint64_t chunksCancelled;
	uint64_t wakeupsIssued;
	uint64_t ownerGuardViolations;

	/* Fallback diagnostics */
	jobFallbackReason_t initFallbackReason;
	jobFallbackReason_t lastFallbackReason;

	/* Monotonic timings (nanoseconds) */
	uint64_t totalDispatchNs;
	uint64_t maxDispatchNs;
	uint64_t totalWakeLatencyNs;
	uint64_t maxWakeLatencyNs;
	uint64_t wakeLatencySamples;
	uint64_t totalJoinWaitNs;
	uint64_t maxJoinWaitNs;
	uint64_t joinWaitSamples;
} jobStats_t;

/* =========================================================================
 * Checked arithmetic & sizing utilities (pure, thread-safe)
 * ========================================================================= */

int      Jobs_CheckedAddSize( size_t a, size_t b, size_t *out );
int      Jobs_CheckedMulSize( size_t a, size_t b, size_t *out );

/* Detects process CPU allowance (GetProcessAffinityMask / sched_getaffinity +
 * Linux cgroup CPU quota / sysconf). Returns 0 when capacity is unknown. */
uint32_t Jobs_DetectAvailableCpus( void );

/* Pure sizing resolver for com_jobWorkers policy. */
uint32_t Jobs_ResolveWorkerCount( int32_t requestedWorkers,
                                  uint32_t availableCpus,
                                  uint32_t hardMaxWorkers,
                                  size_t memoryBudgetBytes,
                                  size_t perWorkerOverheadBytes );

/* =========================================================================
 * Lifecycle: init and shutdown
 * ========================================================================= */

void            Jobs_DefaultConfig( jobConfig_t *outConfig );
void            Jobs_DefaultRangeDesc( jobRangeDesc_t *outDesc );

/* Initializes the single engine-owned executor. Idempotent if already
 * initialized; safe to call again after Jobs_Shutdown. Passing NULL uses
 * Jobs_DefaultConfig (0-worker inline mode). */
jobInitResult_t Jobs_Init( const jobConfig_t *config );

/* Closes all scopes, cancels and drains all work, joins all worker threads,
 * reclaims abandoned groups/cleanups/pins, and frees all pool storage.
 * Idempotent and safe after partial init, inline fallback, or repeated calls. */
void            Jobs_Shutdown( void );

int             Jobs_IsInitialized( void );
uint32_t        Jobs_WorkerCount( void );

/* =========================================================================
 * Range submission, polling, waiting, release, and synchronous execution
 * ========================================================================= */

/* Reserves slots, memory bytes, and pins atomically before any work runs,
 * returning a generation-checked handle or JOB_GROUP_INVALID on rejection. */
jobGroup_t      Jobs_SubmitRange( const jobRangeDesc_t *desc,
                                  jobRejectReason_t *outRejectReason );

/* Non-blocking poll of group state and result summary (outResult may be NULL). */
jobGroupState_t Jobs_Poll( jobGroup_t group, jobGroupResult_t *outResult );

/* Queries group result summary non-blockingly. Returns 1 if handle is live. */
int             Jobs_GetGroupResult( jobGroup_t group, jobGroupResult_t *outResult );

/* Waits on the owner thread for group completion. May execute unclaimed chunks
 * of this group on the caller (unless JOB_FLAG_NO_CALLER_PARTICIPATE is set),
 * then sleeps on a condition variable with zero idle spinning and zero engine
 * callbacks or event pumping. */
jobGroupState_t Jobs_Wait( jobGroup_t group, jobGroupResult_t *outResult );

/* Reclaims queue slot, reserved bytes, and pins exactly once, invoking any
 * group cleanupFn and pin onZeroRefsFn on the owner thread outside pool locks.
 * Stale or already released handles are safe no-ops returning 0. */
int             Jobs_Release( jobGroup_t group );

/* Cancels one specific group (retiring unclaimed chunks) without closing any
 * scope. Returns 1 if the handle matched a live group, 0 otherwise. */
int             Jobs_CancelGroup( jobGroup_t group );

/* Returns 1 iff handle is valid and every scope bit in group.scopeMask is
 * currently open at the exact generation captured at admission. */
int             Jobs_GroupScopeValid( jobGroup_t group );

/* Returns 1 iff handle is valid, completed, not cancelled, status == OK,
 * AND Jobs_GroupScopeValid(group) is true. */
int             Jobs_GroupCanPublish( jobGroup_t group );

/* Synchronous range execution helper (ideal for synchronous engine/renderer
 * producers such as ResampleTexture):
 *   - Rejects invalid args, closed scopes, invalid/closing pins, or integer
 *     overflow without running any work.
 *   - Dispatches on the pool + participates + waits + releases when active.
 *   - Falls back serially inline on 0-worker mode or admission pressure
 *     (queue full / memory budget), recording stats and fallback reason.
 * Returns JOB_STATUS_OK, JOB_STATUS_CANCELLED, or the deterministic first
 * non-zero jobStatus_t in serial input order. */
jobStatus_t     Jobs_RunRangeSync( const jobRangeDesc_t *desc,
                                   jobGroupResult_t *outResult,
                                   jobRejectReason_t *outRejectReason );

/* Lock-free cancellation poll usable safely from inside a range callback. */
int             Jobs_ShouldCancel( const jobRangeContext_t *ctx );

/* =========================================================================
 * Scopes, cancellation, draining, and Com_Error / Q_longjmp quiesce
 * ========================================================================= */

/* Marks scopes in mask open with fresh incremented generations. Idempotent. */
void     Jobs_ScopeOpen( jobScopeMask_t mask );

/* Marks scopes in mask closed, bumps their generations (invalidating any
 * completed-but-unadopted batches), and cancels all groups whose scopeMask
 * intersects mask (retiring unclaimed chunks immediately). Non-blocking. */
void     Jobs_ScopeClose( jobScopeMask_t mask );

/* Equivalent to Jobs_ScopeClose(mask): stops admission, bumps generations,
 * and retires unclaimed ranges of all matching groups. Non-blocking. */
void     Jobs_Cancel( jobScopeMask_t mask );

/* Blocks on the owner thread until all actively executing worker chunks and
 * active worker pin references touching mask have finished. Never holds pool
 * locks across callbacks, joins, or cleanup, and never deadlocks on owner-held
 * unreleased group handles. */
void     Jobs_Drain( jobScopeMask_t mask );
void     Jobs_ScopeDrain( jobScopeMask_t mask );

/* Allocation-free, idempotent emergency recovery for Com_Error / Q_longjmp /
 * Quit: closes mask, cancels and drains active workers in mask, reclaims all
 * abandoned/unreleased groups touching mask (dropping pins/slots/bytes and
 * running group cleanup callbacks), and runs registered cleanup records for
 * mask in LIFO order on the owner thread outside pool locks. */
void     Jobs_QuiesceForError( jobScopeMask_t mask );

/* Engine-owned cleanup records stored outside Q_longjmp stack frames. */
jobCleanupHandle_t Jobs_RegisterCleanup( jobScopeMask_t scopeMask,
                                         jobCleanupFn_t fn,
                                         void *cleanupCtx );
int                Jobs_UnregisterCleanup( jobCleanupHandle_t handle );

/* Scope queries. */
uint64_t Jobs_ScopeGeneration( jobScopeId_t id );
int      Jobs_ScopeIsOpen( jobScopeId_t id );
int      Jobs_ScopeMaskOpen( jobScopeMask_t mask );
int      Jobs_GetScopeSnapshot( jobScopeMask_t mask, jobScopeSnapshot_t *outSnapshot );
int      Jobs_ScopeSnapshotValid( const jobScopeSnapshot_t *snapshot );

/* Occupancy queries for drain and leak verification. */
uint32_t Jobs_ScopeActiveWorkerCount( jobScopeMask_t mask );
uint32_t Jobs_ScopeActiveWorkerPinCount( jobScopeMask_t mask );
uint32_t Jobs_ScopeGroupPinCount( jobScopeMask_t mask );
uint32_t Jobs_ScopeActivePinCount( jobScopeMask_t mask );
uint32_t Jobs_ScopeUnreleasedGroupCount( jobScopeMask_t mask );

/* =========================================================================
 * Resource and callback-module pinning
 * ========================================================================= */

/* Creates a pin bound to scopeMask with initial owner refCount = 1.
 * onZeroRefsFn (optional) executes on the owner thread outside pool locks
 * when total refCount reaches 0. */
jobPin_t Jobs_PinCreate( jobScopeMask_t scopeMask,
                         jobPinReleaseFn_t onZeroRefsFn,
                         void *releaseCtx );

/* Stops new submissions from attaching this pin while existing refs drain. */
int      Jobs_PinMarkClosing( jobPin_t pin );

/* Increments pin refCount (fails if invalid, stale, or closing). */
int      Jobs_PinRetain( jobPin_t pin );

/* Decrements pin refCount on owner thread; invokes onZeroRefsFn outside pool
 * locks if refCount reaches 0. Returns remaining refCount (0 when freed or
 * invalid; use Jobs_PinIsValid/Jobs_PinRefCount to inspect beforehand). */
uint32_t Jobs_PinRelease( jobPin_t pin );

/* Explicit worker execution pin tracking (counted in Jobs_Drain). */
int      Jobs_PinAcquireWorkerRef( jobPin_t pin );
int      Jobs_PinReleaseWorkerRef( jobPin_t pin );

/* Total live refCount (owner + group + explicit retains), or 0 if invalid/stale. */
uint32_t Jobs_PinRefCount( jobPin_t pin );
uint32_t Jobs_PinWorkerRefCount( jobPin_t pin );

/* =========================================================================
 * Scheduling phase hints & worker/kernel boundary guards
 * ========================================================================= */

/* Marks a critical owner frame/tick phase (nestable). During critical phases,
 * single-worker pools defer BACKGROUND work and blocking I/O cannot occupy
 * every worker. */
void Jobs_BeginCriticalPhase( void );
void Jobs_EndCriticalPhase( void );

/* Fast lock-free thread/context identity queries:
 *   Jobs_IsWorkerThread()  -> 1 ONLY on pool worker threads.
 *   Jobs_InKernelContext() -> 1 on pool worker threads AND during inline or
 *                             caller-participating range kernel execution.
 * Non-job threads (Steam, WebUI, ZMQ, audio devices) return 0 for both. */
int  Jobs_IsWorkerThread( void );
int  Jobs_InKernelContext( void );

/* Enforces the worker/kernel boundary at engine interfaces forbidden inside
 * job kernels (VM, cvar, console, mutable FS, hunk, zone, va(), renderer
 * imports, OpenAL, Com_Error). Triggers violation handler if installed, or
 * asserts/aborts in debug builds when Jobs_InKernelContext() is true. */
void Jobs_AssertOwnerThread( const char *iface );
void Jobs_SetThreadViolationHandler( jobThreadViolationFn_t fn, void *userData );

#if defined( _DEBUG ) || !defined( NDEBUG ) || defined( FNTECH3_JOB_THREAD_GUARDS )
#define JOBS_ASSERT_OWNER_THREAD( iface ) Jobs_AssertOwnerThread( ( iface ) )
#else
#define JOBS_ASSERT_OWNER_THREAD( iface ) ( (void)0 )
#endif

/* =========================================================================
 * Diagnostics and statistics
 * ========================================================================= */

void Jobs_GetStats( jobStats_t *outStats );
void Jobs_ResetStats( void );

const char *Jobs_RejectReasonName( jobRejectReason_t reason );
const char *Jobs_FallbackReasonName( jobFallbackReason_t reason );
const char *Jobs_GroupStateName( jobGroupState_t state );
const char *Jobs_ScopeName( jobScopeId_t id );

/* Monotonic steady high-resolution timestamp in nanoseconds. */
uint64_t Jobs_MonotonicTimeNs( void );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_QCOMMON_JOBS_H */
