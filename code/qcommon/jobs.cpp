/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#include "jobs.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfenv>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined( _WIN32 )
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <malloc.h>
#include <windows.h>
#elif defined( __linux__ )
#include <sched.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace {

constexpr size_t kCacheLineBytes = 64u;
constexpr uint32_t kDefaultHardMaxWorkers = 16u;
constexpr uint32_t kDefaultMaxGroups = 64u;
constexpr uint32_t kDefaultReservedFgGroups = 8u;
constexpr uint32_t kDefaultMaxPins = JOB_INLINE_MAX_PINS;
constexpr size_t kDefaultMemoryBudgetBytes = 64u * 1024u * 1024u;
constexpr size_t kDefaultReservedFgBytes = 16u * 1024u * 1024u;
constexpr size_t kDefaultPerWorkerStackBytes = 1024u * 1024u;
constexpr size_t kDefaultScratchBytes = 16u * 1024u;
constexpr uint32_t kDefaultMaxBackgroundChunks = 1u;
constexpr uint32_t kDefaultMaxBlockingIoChunks = 1u;
constexpr uint32_t kDefaultAgingWaitMs = 50u;
constexpr uint32_t kMaxEnginePins = 256u;

thread_local bool t_isWorkerThread = false;
thread_local bool t_inKernelContext = false;

struct KernelContextGuard {
	bool prev;
	KernelContextGuard() : prev( t_inKernelContext ) {
		t_inKernelContext = true;
	}
	~KernelContextGuard() {
		t_inKernelContext = prev;
	}
	KernelContextGuard( const KernelContextGuard & ) = delete;
	KernelContextGuard &operator=( const KernelContextGuard & ) = delete;
};

static size_t AlignUp( size_t value, size_t alignment ) {
	if ( alignment <= 1u ) {
		return value;
	}
	const size_t mask = alignment - 1u;
	if ( value > ( SIZE_MAX - mask ) ) {
		return 0u;
	}
	return ( value + mask ) & ~mask;
}

static uint32_t NextGeneration( uint32_t current ) {
	uint32_t next = current + 1u;
	if ( next == 0u ) {
		next = 1u;
	}
	return next;
}

static uint64_t NowMonotonicNs() {
	const auto now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::nanoseconds>( now ).count() );
}

static void *DefaultAlloc( size_t bytes, size_t alignment, void * ) {
	if ( bytes == 0u ) {
		bytes = 1u;
	}
	if ( alignment < sizeof( void * ) ) {
		alignment = sizeof( void * );
	}
#if defined( _WIN32 )
	return _aligned_malloc( bytes, alignment );
#else
	void *ptr = nullptr;
	if ( posix_memalign( &ptr, alignment, bytes ) != 0 ) {
		return nullptr;
	}
	return ptr;
#endif
}

static void DefaultFree( void *ptr, void * ) {
	if ( ptr == nullptr ) {
		return;
	}
#if defined( _WIN32 )
	_aligned_free( ptr );
#else
	std::free( ptr );
#endif
}

static void *PoolAlloc( const jobAllocator_t &alloc, size_t bytes, size_t alignment ) {
	if ( alloc.allocFn != nullptr ) {
		return alloc.allocFn( bytes, alignment, alloc.userData );
	}
	return DefaultAlloc( bytes, alignment, nullptr );
}

static void PoolFree( const jobAllocator_t &alloc, void *ptr ) {
	if ( ptr == nullptr ) {
		return;
	}
	if ( alloc.freeFn != nullptr ) {
		alloc.freeFn( ptr, alloc.userData );
	} else {
		DefaultFree( ptr, nullptr );
	}
}

struct ScopeRecord {
	uint64_t generation = 1u;
	bool open = true;
};

struct PinRecord {
	uint32_t generation = 1u;
	bool inUse = false;
	bool closing = false;
	bool pendingOwnerFinalize = false;
	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_NONE;
	uint32_t refCount = 0u;
	uint32_t workerRefs = 0u;
	uint32_t groupRefs = 0u;
	jobPinReleaseFn_t onZeroRefsFn = nullptr;
	void *releaseCtx = nullptr;
};

struct PendingPinRelease {
	jobPinReleaseFn_t fn = nullptr;
	void *ctx = nullptr;
};

struct CleanupRecord {
	uint32_t generation = 1u;
	bool inUse = false;
	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_NONE;
	uint64_t orderSeq = 0u;
	jobCleanupFn_t fn = nullptr;
	void *ctx = nullptr;
};

#ifdef _MSC_VER
#pragma warning( push )
#pragma warning( disable : 4324 )
#endif

struct alignas( kCacheLineBytes ) GroupSlot {
	/* Hot per-chunk claim and cancellation line. */
	std::atomic<uint32_t> nextChunk{ 0u };
	std::atomic<uint32_t> cancelledFlag{ 0u };

	/* Control and bookkeeping fields on a separate cache line. */
	alignas( kCacheLineBytes ) uint32_t generation = 1u;
	bool inUse = false;
	bool finished = false;
	bool cancelled = false;
	bool ranInline = false;
	bool hasError = false;
	bool wokeAnyWorker = false;

	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_NONE;
	uint64_t capturedScopeGen[JOB_SCOPE_COUNT] = {};
	jobPriority_t priority = JOB_PRIORITY_LOAD;
	uint32_t flags = JOB_FLAG_NONE;
	uint32_t count = 0u;
	uint32_t grain = 0u;
	uint32_t totalChunks = 0u;
	uint32_t activeChunks = 0u;
	uint32_t executedChunks = 0u;
	uint32_t failedChunks = 0u;
	uint32_t cancelledChunks = 0u;

	jobStatus_t firstErrorStatus = JOB_STATUS_OK;
	int32_t firstErrorCode = 0;
	uint32_t firstErrorItem = JOB_INDEX_NONE;
	uint32_t firstErrorChunk = JOB_INDEX_NONE;

	jobRangeFn_t fn = nullptr;
	const void *input = nullptr;
	size_t inputBytes = 0u;
	void *output = nullptr;
	size_t outputBytes = 0u;
	void *userContext = nullptr;
	size_t reservedBytes = 0u;

	jobPin_t pins[JOB_MAX_PINS_PER_GROUP] = {};
	uint32_t pinCount = 0u;

	jobGroupCleanupFn_t cleanupFn = nullptr;
	void *cleanupCtx = nullptr;

	uint64_t enqueueSeq = 0u;
	uint64_t enqueueTimeNs = 0u;
};

#ifdef _MSC_VER
#pragma warning( pop )
#endif

struct WorkerSlot {
	std::thread thread;
	bool started = false;
};

/* Static inline/engine-owned storage: zero heap allocations in 0-worker mode
 * and safe for scopes/pins/cleanups even before Jobs_Init or after Shutdown. */
static GroupSlot s_inlineGroups[JOB_INLINE_MAX_GROUPS];
static PinRecord s_pins[kMaxEnginePins];
static CleanupRecord s_cleanups[JOB_MAX_CLEANUP_RECORDS];
alignas( kCacheLineBytes ) static uint8_t s_inlineScratch[JOB_INLINE_SCRATCH_BYTES];

struct SchedulerState {
	std::mutex mutex;
	std::condition_variable workAvailableCv;
	std::condition_variable groupCompletionCv;
	std::condition_variable drainCv;

	bool initialized = false;
	bool shutdownRequested = false;

	jobConfig_t config = {};
	jobAllocator_t activeAllocator = {};
	uint32_t detectedCpus = 0u;
	uint32_t activeWorkerCount = 0u;
	uint32_t activeMaxGroups = JOB_INLINE_MAX_GROUPS;
	uint32_t effectiveReservedFgGroups = 0u;
	size_t effectiveReservedFgBytes = 0u;
	size_t activeScratchBytes = JOB_INLINE_SCRATCH_BYTES;
	size_t scratchStrideBytes = 0u;

	GroupSlot *groups = s_inlineGroups;
	bool groupsHeapAllocated = false;
	uint8_t *scratchBuffer = s_inlineScratch;
	bool scratchHeapAllocated = false;
	WorkerSlot *workers = nullptr;
	uint32_t workerSlotsAllocated = 0u;

	ScopeRecord scopes[JOB_SCOPE_COUNT];

	uint32_t currentQueueDepth = 0u;
	uint32_t currentActiveWorkers = 0u;
	size_t currentReservedBytes = 0u;
	uint32_t currentActivePins = 0u;
	uint32_t activeBackgroundChunks = 0u;
	uint32_t activeIoChunks = 0u;
	uint32_t criticalPhaseDepth = 0u;

	uint32_t peakQueueDepth = 0u;
	uint32_t peakActiveWorkers = 0u;
	size_t peakReservedBytes = 0u;
	uint32_t peakActivePins = 0u;

	uint64_t nextEnqueueSeq = 1u;
	uint64_t nextCleanupSeq = 1u;

	uint64_t submittedGroups = 0u;
	uint64_t completedGroups = 0u;
	uint64_t failedGroups = 0u;
	uint64_t cancelledGroups = 0u;
	uint64_t rejectedSubmissions = 0u;
	uint64_t inlineFallbackCount = 0u;
	uint64_t chunksExecutedWorker = 0u;
	uint64_t chunksExecutedOwner = 0u;
	uint64_t chunksCancelled = 0u;
	uint64_t wakeupsIssued = 0u;
	std::atomic<uint64_t> ownerGuardViolations{ 0u };

	jobFallbackReason_t initFallbackReason = JOB_FALLBACK_NONE;
	jobFallbackReason_t lastFallbackReason = JOB_FALLBACK_NONE;

	uint64_t totalDispatchNs = 0u;
	uint64_t maxDispatchNs = 0u;
	uint64_t totalWakeLatencyNs = 0u;
	uint64_t maxWakeLatencyNs = 0u;
	uint64_t wakeLatencySamples = 0u;
	uint64_t totalJoinWaitNs = 0u;
	uint64_t maxJoinWaitNs = 0u;
	uint64_t joinWaitSamples = 0u;

	std::fenv_t ownerFenv = {};

	std::mutex violationMutex;
	jobThreadViolationFn_t violationFn = nullptr;
	void *violationUserData = nullptr;
};

static SchedulerState &State() {
	static SchedulerState instance;
	return instance;
}

static bool IsValidScopeMask( jobScopeMask_t mask ) {
	return mask != JOB_SCOPE_MASK_NONE && ( mask & ~JOB_SCOPE_MASK_ALL ) == 0u;
}

static bool AllScopesOpenLocked( const SchedulerState &st, jobScopeMask_t mask ) {
	if ( !IsValidScopeMask( mask ) ) {
		return false;
	}
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( mask & JOB_SCOPE_BIT( i ) ) != 0u ) {
			if ( !st.scopes[i].open ) {
				return false;
			}
		}
	}
	return true;
}

static bool GroupScopesValidLocked( const SchedulerState &st, const GroupSlot &slot ) {
	if ( !IsValidScopeMask( slot.scopeMask ) ) {
		return false;
	}
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( slot.scopeMask & JOB_SCOPE_BIT( i ) ) != 0u ) {
			if ( !st.scopes[i].open || st.scopes[i].generation != slot.capturedScopeGen[i] ) {
				return false;
			}
		}
	}
	return true;
}

static jobGroupState_t ComputeGroupStateLocked( const GroupSlot &slot ) {
	if ( !slot.inUse ) {
		return JOB_GROUP_INVALID_HANDLE;
	}
	if ( !slot.finished ) {
		return JOB_GROUP_PENDING;
	}
	if ( slot.cancelled ) {
		return JOB_GROUP_CANCELLED;
	}
	if ( slot.hasError ) {
		return JOB_GROUP_FAILED;
	}
	return JOB_GROUP_COMPLETED;
}

static void FillGroupResultLocked( const SchedulerState &st,
                                   const GroupSlot &slot,
                                   jobGroupResult_t *out ) {
	if ( out == nullptr ) {
		return;
	}
	std::memset( out, 0, sizeof( *out ) );
	out->state = ComputeGroupStateLocked( slot );
	if ( out->state == JOB_GROUP_CANCELLED ) {
		out->status = JOB_STATUS_CANCELLED;
	} else if ( slot.hasError ) {
		out->status = slot.firstErrorStatus;
	} else {
		out->status = JOB_STATUS_OK;
	}
	out->errorCode = slot.firstErrorCode;
	out->failedIndex = slot.firstErrorItem;
	out->failedChunk = slot.firstErrorChunk;
	out->totalChunks = slot.totalChunks;
	out->executedChunks = slot.executedChunks;
	out->failedChunks = slot.failedChunks;
	out->cancelledChunks = slot.cancelledChunks;
	out->scopesValid = GroupScopesValidLocked( st, slot ) ? 1 : 0;
	out->canPublish = ( out->state == JOB_GROUP_COMPLETED &&
	                    out->status == JOB_STATUS_OK &&
	                    out->scopesValid != 0 )
	                      ? 1
	                      : 0;
	out->ranInline = slot.ranInline ? 1 : 0;
}

static void FillInvalidResult( jobGroupResult_t *out ) {
	if ( out == nullptr ) {
		return;
	}
	std::memset( out, 0, sizeof( *out ) );
	out->state = JOB_GROUP_INVALID_HANDLE;
	out->status = JOB_STATUS_INVALID_ARGUMENT;
	out->failedIndex = JOB_INDEX_NONE;
	out->failedChunk = JOB_INDEX_NONE;
}

static PinRecord *FindPinLocked( jobPin_t pin ) {
	if ( pin.generation == 0u || pin.index >= kMaxEnginePins ) {
		return nullptr;
	}
	PinRecord &rec = s_pins[pin.index];
	if ( !rec.inUse || rec.generation != pin.generation ) {
		return nullptr;
	}
	return &rec;
}

static void RecordPinDecreaseLocked( SchedulerState &st,
                                     PinRecord &rec,
                                     bool isGroupRef,
                                     PendingPinRelease *pending,
                                     uint32_t &pendingCount,
                                     uint32_t pendingCap ) {
	if ( isGroupRef && rec.groupRefs > 0u ) {
		--rec.groupRefs;
	}
	if ( rec.refCount > 0u ) {
		--rec.refCount;
		if ( st.currentActivePins > 0u ) {
			--st.currentActivePins;
		}
	}
	if ( rec.refCount == 0u && rec.workerRefs == 0u ) {
		if ( rec.onZeroRefsFn != nullptr && pendingCount < pendingCap ) {
			pending[pendingCount].fn = rec.onZeroRefsFn;
			pending[pendingCount].ctx = rec.releaseCtx;
			++pendingCount;
		}
		rec.inUse = false;
		rec.closing = false;
		rec.pendingOwnerFinalize = false;
		rec.scopeMask = JOB_SCOPE_MASK_NONE;
		rec.groupRefs = 0u;
		rec.workerRefs = 0u;
		rec.onZeroRefsFn = nullptr;
		rec.releaseCtx = nullptr;
		rec.generation = NextGeneration( rec.generation );
	} else if ( rec.refCount == 0u && rec.workerRefs > 0u ) {
		rec.closing = true;
		rec.pendingOwnerFinalize = true;
	}
}

static void InvokePendingPinReleases( const PendingPinRelease *pending, uint32_t count ) {
	for ( uint32_t i = 0u; i < count; ++i ) {
		if ( pending[i].fn != nullptr ) {
			try {
				pending[i].fn( pending[i].ctx );
			} catch ( ... ) {
				/* Keep exceptions contained inside jobs.cpp. */
			}
		}
	}
}

static bool HasActiveWorkOrWorkerPinsLocked( const SchedulerState &st, jobScopeMask_t mask ) {
	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		const GroupSlot &g = st.groups[i];
		if ( g.inUse && ( g.scopeMask & mask ) != 0u && g.activeChunks > 0u ) {
			return true;
		}
	}
	for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
		const PinRecord &p = s_pins[i];
		if ( p.inUse && ( p.scopeMask & mask ) != 0u && p.workerRefs > 0u ) {
			return true;
		}
	}
	return false;
}

static void MarkGroupFinishedLocked( SchedulerState &st, GroupSlot &slot ) {
	if ( slot.finished ) {
		return;
	}
	slot.finished = true;
	if ( slot.cancelled ) {
		++st.cancelledGroups;
	} else if ( slot.hasError ) {
		++st.failedGroups;
	} else {
		++st.completedGroups;
	}
	st.groupCompletionCv.notify_all();
}

static void CancelGroupSlotLocked( SchedulerState &st, GroupSlot &slot ) {
	if ( !slot.inUse ) {
		return;
	}
	slot.cancelled = true;
	slot.cancelledFlag.store( 1u, std::memory_order_release );
	const uint32_t prev = slot.nextChunk.exchange( slot.totalChunks, std::memory_order_acq_rel );
	if ( prev < slot.totalChunks ) {
		const uint32_t retired = slot.totalChunks - prev;
		slot.cancelledChunks += retired;
		st.chunksCancelled += retired;
	}
	if ( slot.activeChunks == 0u && !slot.finished ) {
		MarkGroupFinishedLocked( st, slot );
	}
}

static void RecordChunkResultLocked( GroupSlot &slot,
                                     uint32_t chunkIndex,
                                     uint32_t chunkBegin,
                                     uint32_t chunkEnd,
                                     jobStatus_t status,
                                     int32_t errorCode,
                                     uint32_t failedIndex ) {
	++slot.executedChunks;
	if ( status == JOB_STATUS_OK ) {
		return;
	}
	if ( status == JOB_STATUS_CANCELLED && slot.cancelled ) {
		return;
	}
	++slot.failedChunks;
	uint32_t resolvedIndex = chunkBegin;
	if ( failedIndex >= chunkBegin && failedIndex < chunkEnd ) {
		resolvedIndex = failedIndex;
	}
	if ( !slot.hasError ||
	     resolvedIndex < slot.firstErrorItem ||
	     ( resolvedIndex == slot.firstErrorItem && chunkIndex < slot.firstErrorChunk ) ) {
		slot.hasError = true;
		slot.firstErrorStatus = status;
		slot.firstErrorCode = errorCode;
		slot.firstErrorItem = resolvedIndex;
		slot.firstErrorChunk = chunkIndex;
	}
}

static void ComputeChunkRange( uint32_t count,
                               uint32_t grain,
                               uint32_t chunkIndex,
                               uint32_t &outBegin,
                               uint32_t &outEnd ) {
	const uint64_t begin64 = static_cast<uint64_t>( chunkIndex ) * static_cast<uint64_t>( grain );
	if ( begin64 >= static_cast<uint64_t>( count ) ) {
		outBegin = count;
		outEnd = count;
		return;
	}
	const uint64_t end64 = begin64 + static_cast<uint64_t>( grain );
	outBegin = static_cast<uint32_t>( begin64 );
	outEnd = ( end64 > static_cast<uint64_t>( count ) ) ? count : static_cast<uint32_t>( end64 );
}

static void ComputeChunkPlan( uint32_t count,
                              uint32_t requestedGrain,
                              uint32_t workerPoolSize,
                              uint32_t &outGrain,
                              uint32_t &outTotalChunks ) {
	if ( count == 0u ) {
		outGrain = 1u;
		outTotalChunks = 0u;
		return;
	}
	if ( requestedGrain > 0u ) {
		outGrain = requestedGrain;
	} else {
		const uint32_t participants = workerPoolSize + 1u;
		const uint32_t desiredChunks = participants * 4u;
		const uint32_t targetChunks = ( count < desiredChunks ) ? count : desiredChunks;
		outGrain = ( ( count - 1u ) / targetChunks ) + 1u;
	}
	outTotalChunks = ( ( count - 1u ) / outGrain ) + 1u;
}

static jobStatus_t ExecuteChunkSafely( jobRangeFn_t fn, jobRangeContext_t &ctx ) {
	KernelContextGuard guard;
	try {
		return fn( &ctx );
	} catch ( ... ) {
		ctx.failedIndex = ctx.begin;
		ctx.errorCode = 0;
		return JOB_STATUS_EXCEPTION;
	}
}

static void *ScratchForParticipant( SchedulerState &st, uint32_t participantIndex ) {
	if ( st.activeScratchBytes == 0u || st.scratchBuffer == nullptr ) {
		return nullptr;
	}
	if ( !st.scratchHeapAllocated ) {
		return st.scratchBuffer;
	}
	return st.scratchBuffer + static_cast<size_t>( participantIndex ) * st.scratchStrideBytes;
}

static int PickNextGroupLocked( const SchedulerState &st, uint64_t nowNs ) {
	bool hasForegroundPending = false;

	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		const GroupSlot &g = st.groups[i];
		if ( !g.inUse || g.finished || g.cancelled ) {
			continue;
		}
		if ( g.nextChunk.load( std::memory_order_acquire ) >= g.totalChunks ) {
			continue;
		}
		if ( g.priority == JOB_PRIORITY_FOREGROUND ) {
			hasForegroundPending = true;
			break;
		}
	}

	int bestIndex = -1;
	uint32_t bestRank = UINT32_MAX;
	uint64_t bestSeq = UINT64_MAX;
	const uint64_t agingThresholdNs =
		static_cast<uint64_t>( st.config.agingWaitThresholdMs ) * 1000000ULL;

	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		const GroupSlot &g = st.groups[i];
		if ( !g.inUse || g.finished || g.cancelled ) {
			continue;
		}
		if ( g.nextChunk.load( std::memory_order_acquire ) >= g.totalChunks ) {
			continue;
		}

		if ( ( g.flags & JOB_FLAG_BLOCKING_IO ) != 0u ) {
			uint32_t ioCap = st.config.maxBlockingIoChunks;
			if ( ioCap == 0u ) {
				ioCap = 1u;
			}
			if ( st.criticalPhaseDepth > 0u &&
			     st.activeWorkerCount > 1u &&
			     ioCap >= st.activeWorkerCount ) {
				ioCap = st.activeWorkerCount - 1u;
			}
			if ( st.activeIoChunks >= ioCap ) {
				continue;
			}
		}

		if ( g.priority == JOB_PRIORITY_BACKGROUND ) {
			if ( st.activeWorkerCount == 1u &&
			     ( st.criticalPhaseDepth > 0u || hasForegroundPending ) ) {
				continue;
			}
			if ( st.activeBackgroundChunks >= st.config.maxBackgroundActiveChunks ) {
				continue;
			}
		}

		uint32_t rank = static_cast<uint32_t>( g.priority );
		if ( g.priority == JOB_PRIORITY_BACKGROUND &&
		     agingThresholdNs > 0u &&
		     st.criticalPhaseDepth == 0u &&
		     !hasForegroundPending &&
		     nowNs >= g.enqueueTimeNs &&
		     ( nowNs - g.enqueueTimeNs ) >= agingThresholdNs ) {
			rank = static_cast<uint32_t>( JOB_PRIORITY_LOAD );
		}

		if ( rank < bestRank || ( rank == bestRank && g.enqueueSeq < bestSeq ) ) {
			bestRank = rank;
			bestSeq = g.enqueueSeq;
			bestIndex = static_cast<int>( i );
		}
	}

	return bestIndex;
}

static bool ClaimNextChunk( GroupSlot &slot, uint32_t &outChunk ) {
	uint32_t cur = slot.nextChunk.load( std::memory_order_acquire );
	while ( cur < slot.totalChunks ) {
		if ( slot.nextChunk.compare_exchange_weak(
		         cur, cur + 1u, std::memory_order_acq_rel, std::memory_order_acquire ) ) {
			outChunk = cur;
			return true;
		}
	}
	return false;
}

static void WorkerMain( uint32_t workerIndex ) {
	SchedulerState &st = State();
	t_isWorkerThread = true;
	std::fesetenv( &st.ownerFenv );

	for ( ;; ) {
		uint32_t groupIndex = 0u;
		uint32_t chunkIndex = 0u;
		uint32_t chunkBegin = 0u;
		uint32_t chunkEnd = 0u;
		bool isBackground = false;
		bool isBlockingIo = false;
		jobRangeFn_t fn = nullptr;
		jobRangeContext_t ctx = {};
		jobPin_t chunkPins[JOB_MAX_PINS_PER_GROUP] = {};
		uint32_t chunkPinCount = 0u;

		{
			std::unique_lock<std::mutex> lock( st.mutex );
			int chosen = -1;
			for ( ;; ) {
				if ( st.shutdownRequested ) {
					t_isWorkerThread = false;
					return;
				}
				const uint64_t nowNs = NowMonotonicNs();
				chosen = PickNextGroupLocked( st, nowNs );
				if ( chosen >= 0 ) {
					break;
				}
				st.workAvailableCv.wait( lock );
			}

			groupIndex = static_cast<uint32_t>( chosen );
			GroupSlot &slot = st.groups[groupIndex];
			if ( !ClaimNextChunk( slot, chunkIndex ) ) {
				continue;
			}

			if ( !slot.wokeAnyWorker ) {
				slot.wokeAnyWorker = true;
				const uint64_t wakeNow = NowMonotonicNs();
				if ( wakeNow >= slot.enqueueTimeNs ) {
					const uint64_t delta = wakeNow - slot.enqueueTimeNs;
					st.totalWakeLatencyNs += delta;
					if ( delta > st.maxWakeLatencyNs ) {
						st.maxWakeLatencyNs = delta;
					}
					++st.wakeLatencySamples;
				}
			}

			++slot.activeChunks;
			++st.currentActiveWorkers;
			if ( st.currentActiveWorkers > st.peakActiveWorkers ) {
				st.peakActiveWorkers = st.currentActiveWorkers;
			}

			isBackground = ( slot.priority == JOB_PRIORITY_BACKGROUND );
			isBlockingIo = ( ( slot.flags & JOB_FLAG_BLOCKING_IO ) != 0u );
			if ( isBackground ) {
				++st.activeBackgroundChunks;
			}
			if ( isBlockingIo ) {
				++st.activeIoChunks;
			}

			chunkPinCount = slot.pinCount;
			for ( uint32_t p = 0u; p < chunkPinCount; ++p ) {
				chunkPins[p] = slot.pins[p];
				PinRecord *rec = FindPinLocked( chunkPins[p] );
				if ( rec != nullptr ) {
					++rec->workerRefs;
				}
			}

			ComputeChunkRange( slot.count, slot.grain, chunkIndex, chunkBegin, chunkEnd );
			fn = slot.fn;
			ctx.input = slot.input;
			ctx.inputBytes = slot.inputBytes;
			ctx.output = slot.output;
			ctx.outputBytes = slot.outputBytes;
			ctx.userContext = slot.userContext;
			ctx.scratch = ScratchForParticipant( st, workerIndex );
			ctx.scratchBytes = st.activeScratchBytes;
			ctx.begin = chunkBegin;
			ctx.end = chunkEnd;
			ctx.totalCount = slot.count;
			ctx.chunkIndex = chunkIndex;
			ctx.chunkCount = slot.totalChunks;
			ctx.workerIndex = workerIndex;
			ctx.isOwnerThread = 0;
			ctx.errorCode = 0;
			ctx.failedIndex = chunkBegin;
			ctx.cancelToken = &slot.cancelledFlag;
		}

		const jobStatus_t status = ExecuteChunkSafely( fn, ctx );

		{
			std::lock_guard<std::mutex> lock( st.mutex );
			GroupSlot &slot = st.groups[groupIndex];
			RecordChunkResultLocked(
				slot, chunkIndex, chunkBegin, chunkEnd, status, ctx.errorCode, ctx.failedIndex );

			if ( slot.activeChunks > 0u ) {
				--slot.activeChunks;
			}
			if ( st.currentActiveWorkers > 0u ) {
				--st.currentActiveWorkers;
			}
			if ( isBackground && st.activeBackgroundChunks > 0u ) {
				--st.activeBackgroundChunks;
			}
			if ( isBlockingIo && st.activeIoChunks > 0u ) {
				--st.activeIoChunks;
			}
			++st.chunksExecutedWorker;

			for ( uint32_t p = 0u; p < chunkPinCount; ++p ) {
				PinRecord *rec = FindPinLocked( chunkPins[p] );
				if ( rec != nullptr && rec->workerRefs > 0u ) {
					--rec->workerRefs;
				}
			}

			if ( slot.activeChunks == 0u &&
			     ( slot.cancelled ||
			       slot.nextChunk.load( std::memory_order_acquire ) >= slot.totalChunks ) ) {
				MarkGroupFinishedLocked( st, slot );
			}

			if ( isBackground || isBlockingIo ) {
				st.workAvailableCv.notify_one();
			}
			st.drainCv.notify_all();
		}
	}
}

static bool ReleaseGroupSlotLocked( SchedulerState &st,
                                    uint32_t index,
                                    jobGroupCleanupFn_t &outCleanupFn,
                                    void *&outCleanupCtx,
                                    int &outWasCancelled,
                                    PendingPinRelease *pendingPins,
                                    uint32_t &pendingPinCount ) {
	GroupSlot &slot = st.groups[index];
	if ( !slot.inUse || slot.activeChunks > 0u ) {
		return false;
	}

	outCleanupFn = slot.cleanupFn;
	outCleanupCtx = slot.cleanupCtx;
	outWasCancelled = slot.cancelled ? 1 : 0;

	for ( uint32_t p = 0u; p < slot.pinCount; ++p ) {
		PinRecord *rec = FindPinLocked( slot.pins[p] );
		if ( rec != nullptr ) {
			RecordPinDecreaseLocked(
				st, *rec, true, pendingPins, pendingPinCount, JOB_MAX_PINS_PER_GROUP );
		}
	}

	if ( st.currentReservedBytes >= slot.reservedBytes ) {
		st.currentReservedBytes -= slot.reservedBytes;
	} else {
		st.currentReservedBytes = 0u;
	}
	if ( st.currentQueueDepth > 0u ) {
		--st.currentQueueDepth;
	}

	slot.inUse = false;
	slot.finished = false;
	slot.cancelled = false;
	slot.ranInline = false;
	slot.hasError = false;
	slot.wokeAnyWorker = false;
	slot.scopeMask = JOB_SCOPE_MASK_NONE;
	slot.fn = nullptr;
	slot.input = nullptr;
	slot.output = nullptr;
	slot.userContext = nullptr;
	slot.cleanupFn = nullptr;
	slot.cleanupCtx = nullptr;
	slot.pinCount = 0u;
	slot.reservedBytes = 0u;
	slot.totalChunks = 0u;
	slot.activeChunks = 0u;
	slot.executedChunks = 0u;
	slot.failedChunks = 0u;
	slot.cancelledChunks = 0u;
	slot.nextChunk.store( 0u, std::memory_order_relaxed );
	slot.cancelledFlag.store( 0u, std::memory_order_relaxed );
	slot.generation = NextGeneration( slot.generation );
	return true;
}

static void InvokeCleanupSafely( jobGroupCleanupFn_t fn, void *ctx, int wasCancelled ) {
	if ( fn != nullptr ) {
		try {
			fn( ctx, wasCancelled );
		} catch ( ... ) {
		}
	}
}

static void InvokeEngineCleanupSafely( jobCleanupFn_t fn, void *ctx ) {
	if ( fn != nullptr ) {
		try {
			fn( ctx );
		} catch ( ... ) {
		}
	}
}

static void ResetToInlineTablesLocked( SchedulerState &st, const jobConfig_t &cfg ) {
	st.groups = s_inlineGroups;
	st.groupsHeapAllocated = false;
	st.scratchBuffer = s_inlineScratch;
	st.scratchHeapAllocated = false;
	st.workers = nullptr;
	st.workerSlotsAllocated = 0u;
	st.activeWorkerCount = 0u;
	st.activeMaxGroups =
		( cfg.maxGroups < JOB_INLINE_MAX_GROUPS ) ? cfg.maxGroups : JOB_INLINE_MAX_GROUPS;
	if ( st.activeMaxGroups == 0u ) {
		st.activeMaxGroups = 1u;
	}
	st.effectiveReservedFgGroups =
		( st.activeMaxGroups <= 1u )
			? 0u
			: ( ( cfg.reservedForegroundGroups < st.activeMaxGroups )
			        ? cfg.reservedForegroundGroups
			        : ( st.activeMaxGroups - 1u ) );
	st.effectiveReservedFgBytes =
		( cfg.reservedForegroundBytes < cfg.memoryBudgetBytes )
			? cfg.reservedForegroundBytes
			: 0u;
	st.activeScratchBytes =
		( cfg.scratchBytesPerWorker <= JOB_INLINE_SCRATCH_BYTES )
			? cfg.scratchBytesPerWorker
			: JOB_INLINE_SCRATCH_BYTES;
	st.scratchStrideBytes = AlignUp( st.activeScratchBytes, kCacheLineBytes );

	for ( uint32_t i = 0u; i < JOB_INLINE_MAX_GROUPS; ++i ) {
		const uint32_t savedGen = s_inlineGroups[i].generation;
		s_inlineGroups[i].inUse = false;
		s_inlineGroups[i].finished = false;
		s_inlineGroups[i].cancelled = false;
		s_inlineGroups[i].activeChunks = 0u;
		s_inlineGroups[i].nextChunk.store( 0u, std::memory_order_relaxed );
		s_inlineGroups[i].cancelledFlag.store( 0u, std::memory_order_relaxed );
		s_inlineGroups[i].generation = NextGeneration( savedGen );
	}
}

static void FreeWorkerAllocations( const jobAllocator_t &alloc,
                                   GroupSlot *groups,
                                   uint32_t maxGroups,
                                   uint8_t *scratch,
                                   WorkerSlot *workers,
                                   uint32_t workerSlotsAllocated ) {
	if ( workers != nullptr ) {
		for ( uint32_t i = 0u; i < workerSlotsAllocated; ++i ) {
			workers[i].~WorkerSlot();
		}
		PoolFree( alloc, workers );
	}
	if ( scratch != nullptr ) {
		PoolFree( alloc, scratch );
	}
	if ( groups != nullptr ) {
		for ( uint32_t i = 0u; i < maxGroups; ++i ) {
			groups[i].~GroupSlot();
		}
		PoolFree( alloc, groups );
	}
}

static bool ValidateRangeDescBasic( const jobRangeDesc_t *desc,
                                    size_t &outChargeBytes,
                                    jobRejectReason_t &outReject ) {
	outChargeBytes = 0u;
	if ( desc == nullptr ) {
		outReject = JOB_REJECT_INVALID_ARGUMENT;
		return false;
	}
	if ( !IsValidScopeMask( desc->scopeMask ) ) {
		outReject = JOB_REJECT_INVALID_ARGUMENT;
		return false;
	}
	if ( static_cast<int>( desc->priority ) < 0 ||
	     desc->priority >= JOB_PRIORITY_COUNT ) {
		outReject = JOB_REJECT_INVALID_ARGUMENT;
		return false;
	}
	if ( desc->count > 0u && desc->fn == nullptr ) {
		outReject = JOB_REJECT_INVALID_ARGUMENT;
		return false;
	}
	if ( desc->pinCount > JOB_MAX_PINS_PER_GROUP ) {
		outReject = JOB_REJECT_INVALID_ARGUMENT;
		return false;
	}

	size_t ioTotal = 0u;
	if ( !Jobs_CheckedAddSize( desc->inputBytes, desc->outputBytes, &ioTotal ) ) {
		outReject = JOB_REJECT_OVERFLOW;
		return false;
	}
	size_t itemBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( desc->count ), desc->bytesPerItem, &itemBytes ) ) {
		outReject = JOB_REJECT_OVERFLOW;
		return false;
	}
	if ( !Jobs_CheckedAddSize( itemBytes, desc->extraBytes, &outChargeBytes ) ) {
		outReject = JOB_REJECT_OVERFLOW;
		return false;
	}

	outReject = JOB_REJECT_NONE;
	return true;
}

#if defined( __linux__ )
static uint32_t ReadCgroupCpuLimit() {
	/* Cgroup v2: /sys/fs/cgroup/cpu.max -> "<quota> <period>" or "max <period>" */
	if ( FILE *fp = std::fopen( "/sys/fs/cgroup/cpu.max", "r" ) ) {
		char line[128] = {};
		const bool ok = ( std::fgets( line, sizeof( line ), fp ) != nullptr );
		std::fclose( fp );
		if ( ok ) {
			long long quota = 0;
			long long period = 0;
			if ( std::strncmp( line, "max", 3u ) != 0 &&
			     std::sscanf( line, "%lld %lld", &quota, &period ) == 2 &&
			     quota > 0 && period > 0 ) {
				const long long cpus = quota / period;
				return ( cpus <= 1 ) ? 1u : static_cast<uint32_t>( cpus );
			}
		}
	}

	/* Cgroup v1 fallback: cpu.cfs_quota_us / cpu.cfs_period_us */
	FILE *fq = std::fopen( "/sys/fs/cgroup/cpu/cpu.cfs_quota_us", "r" );
	FILE *fp = std::fopen( "/sys/fs/cgroup/cpu/cpu.cfs_period_us", "r" );
	if ( fq != nullptr && fp != nullptr ) {
		long long quota = -1;
		long long period = 0;
		const bool okQ = ( std::fscanf( fq, "%lld", &quota ) == 1 );
		const bool okP = ( std::fscanf( fp, "%lld", &period ) == 1 );
		std::fclose( fq );
		std::fclose( fp );
		if ( okQ && okP && quota > 0 && period > 0 ) {
			const long long cpus = quota / period;
			return ( cpus <= 1 ) ? 1u : static_cast<uint32_t>( cpus );
		}
		return 0u;
	}
	if ( fq != nullptr ) {
		std::fclose( fq );
	}
	if ( fp != nullptr ) {
		std::fclose( fp );
	}
	return 0u;
}
#endif

} // namespace

extern "C" {

int Jobs_CheckedAddSize( size_t a, size_t b, size_t *out ) {
	if ( a > SIZE_MAX - b ) {
		return 0;
	}
	if ( out != nullptr ) {
		*out = a + b;
	}
	return 1;
}

int Jobs_CheckedMulSize( size_t a, size_t b, size_t *out ) {
	if ( a != 0u && b > SIZE_MAX / a ) {
		return 0;
	}
	if ( out != nullptr ) {
		*out = a * b;
	}
	return 1;
}

uint32_t Jobs_DetectAvailableCpus( void ) {
#if defined( _WIN32 )
	DWORD_PTR processMask = 0;
	DWORD_PTR systemMask = 0;
	if ( GetProcessAffinityMask( GetCurrentProcess(), &processMask, &systemMask ) != 0 ) {
		uint32_t count = 0u;
		DWORD_PTR bits = processMask;
		while ( bits != 0 ) {
			count += static_cast<uint32_t>( bits & 1u );
			bits >>= 1u;
		}
		return count;
	}
	return 0u;
#elif defined( __linux__ )
	uint32_t affinityCpus = 0u;
	cpu_set_t mask;
	CPU_ZERO( &mask );
	if ( sched_getaffinity( 0, sizeof( mask ), &mask ) == 0 ) {
		const int n = CPU_COUNT( &mask );
		if ( n > 0 ) {
			affinityCpus = static_cast<uint32_t>( n );
		}
	}
	const uint32_t cgroupCpus = ReadCgroupCpuLimit();
	if ( affinityCpus > 0u && cgroupCpus > 0u ) {
		return ( affinityCpus < cgroupCpus ) ? affinityCpus : cgroupCpus;
	}
	if ( affinityCpus > 0u ) {
		return affinityCpus;
	}
	if ( cgroupCpus > 0u ) {
		return cgroupCpus;
	}
	const long online = sysconf( _SC_NPROCESSORS_ONLN );
	return ( online > 0 ) ? static_cast<uint32_t>( online ) : 0u;
#else
	const long online = sysconf( _SC_NPROCESSORS_ONLN );
	return ( online > 0 ) ? static_cast<uint32_t>( online ) : 0u;
#endif
}

uint32_t Jobs_ResolveWorkerCount( int32_t requestedWorkers,
                                  uint32_t availableCpus,
                                  uint32_t hardMaxWorkers,
                                  size_t memoryBudgetBytes,
                                  size_t perWorkerOverheadBytes ) {
	if ( requestedWorkers == 0 ) {
		return 0u;
	}

	uint32_t cap = ( hardMaxWorkers == 0u || hardMaxWorkers > JOB_HARD_MAX_WORKERS )
	                   ? JOB_HARD_MAX_WORKERS
	                   : hardMaxWorkers;

	uint32_t desired = 0u;
	if ( requestedWorkers < 0 ) {
		if ( availableCpus <= 1u ) {
			return 0u;
		}
		desired = availableCpus - 1u;
		if ( desired > 4u ) {
			desired = 4u;
		}
	} else {
		desired = static_cast<uint32_t>( requestedWorkers );
	}

	if ( desired > cap ) {
		desired = cap;
	}

	if ( perWorkerOverheadBytes > 0u ) {
		const size_t maxByMemory = memoryBudgetBytes / perWorkerOverheadBytes;
		if ( maxByMemory < static_cast<size_t>( desired ) ) {
			desired = static_cast<uint32_t>( maxByMemory );
		}
	}

	return desired;
}

void Jobs_DefaultConfig( jobConfig_t *outConfig ) {
	if ( outConfig == nullptr ) {
		return;
	}
	std::memset( outConfig, 0, sizeof( *outConfig ) );
	outConfig->requestedWorkers = 0;
	outConfig->hardMaxWorkers = kDefaultHardMaxWorkers;
	outConfig->maxGroups = kDefaultMaxGroups;
	outConfig->reservedForegroundGroups = kDefaultReservedFgGroups;
	outConfig->maxPins = kDefaultMaxPins;
	outConfig->memoryBudgetBytes = kDefaultMemoryBudgetBytes;
	outConfig->reservedForegroundBytes = kDefaultReservedFgBytes;
	outConfig->perWorkerStackBudgetBytes = kDefaultPerWorkerStackBytes;
	outConfig->scratchBytesPerWorker = kDefaultScratchBytes;
	outConfig->maxBackgroundActiveChunks = kDefaultMaxBackgroundChunks;
	outConfig->maxBlockingIoChunks = kDefaultMaxBlockingIoChunks;
	outConfig->agingWaitThresholdMs = kDefaultAgingWaitMs;
	outConfig->inlineMinItems = 0u;
	outConfig->failThreadCreateAtIndex = -1;
}

void Jobs_DefaultRangeDesc( jobRangeDesc_t *outDesc ) {
	if ( outDesc == nullptr ) {
		return;
	}
	std::memset( outDesc, 0, sizeof( *outDesc ) );
	outDesc->scopeMask = JOB_SCOPE_MASK_MAP;
	outDesc->priority = JOB_PRIORITY_LOAD;
	outDesc->flags = JOB_FLAG_NONE;
}

jobInitResult_t Jobs_Init( const jobConfig_t *config ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_Init" );
		return JOB_INIT_ERROR_INVALID_CONFIG;
	}

	jobConfig_t cfg;
	if ( config != nullptr ) {
		cfg = *config;
	} else {
		Jobs_DefaultConfig( &cfg );
	}

	if ( cfg.maxGroups == 0u ) {
		return JOB_INIT_ERROR_INVALID_CONFIG;
	}
	if ( ( cfg.allocator.allocFn == nullptr ) != ( cfg.allocator.freeFn == nullptr ) ) {
		return JOB_INIT_ERROR_INVALID_CONFIG;
	}
	if ( cfg.hardMaxWorkers == 0u || cfg.hardMaxWorkers > JOB_HARD_MAX_WORKERS ) {
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
	}
	if ( cfg.maxBackgroundActiveChunks == 0u ) {
		cfg.maxBackgroundActiveChunks = 1u;
	}
	if ( cfg.maxBlockingIoChunks == 0u ) {
		cfg.maxBlockingIoChunks = 1u;
	}
	if ( cfg.maxPins == 0u ) {
		cfg.maxPins = kDefaultMaxPins;
	}

	SchedulerState &st = State();
	std::unique_lock<std::mutex> lock( st.mutex );
	if ( st.initialized ) {
		return JOB_INIT_ALREADY_INITIALIZED;
	}

	const uint32_t detectedCpus = Jobs_DetectAvailableCpus();

	size_t perWorkerOverhead = 0u;
	if ( !Jobs_CheckedAddSize( cfg.perWorkerStackBudgetBytes,
	                           cfg.scratchBytesPerWorker,
	                           &perWorkerOverhead ) ) {
		return JOB_INIT_ERROR_INVALID_CONFIG;
	}

	const uint32_t desiredBeforeMemory = Jobs_ResolveWorkerCount(
		cfg.requestedWorkers,
		detectedCpus,
		cfg.hardMaxWorkers,
		SIZE_MAX,
		0u );

	const uint32_t resolvedWorkers = Jobs_ResolveWorkerCount(
		cfg.requestedWorkers,
		detectedCpus,
		cfg.hardMaxWorkers,
		cfg.memoryBudgetBytes,
		perWorkerOverhead );

	st.config = cfg;
	st.activeAllocator = cfg.allocator;
	st.detectedCpus = detectedCpus;
	st.shutdownRequested = false;
	st.currentQueueDepth = 0u;
	st.currentActiveWorkers = 0u;
	st.currentReservedBytes = 0u;
	st.activeBackgroundChunks = 0u;
	st.activeIoChunks = 0u;
	st.criticalPhaseDepth = 0u;
	st.peakQueueDepth = 0u;
	st.peakActiveWorkers = 0u;
	st.peakReservedBytes = 0u;
	st.peakActivePins = st.currentActivePins;
	st.submittedGroups = 0u;
	st.completedGroups = 0u;
	st.failedGroups = 0u;
	st.cancelledGroups = 0u;
	st.rejectedSubmissions = 0u;
	st.inlineFallbackCount = 0u;
	st.chunksExecutedWorker = 0u;
	st.chunksExecutedOwner = 0u;
	st.chunksCancelled = 0u;
	st.wakeupsIssued = 0u;
	st.ownerGuardViolations.store( 0u, std::memory_order_relaxed );
	st.initFallbackReason = JOB_FALLBACK_NONE;
	st.lastFallbackReason = JOB_FALLBACK_NONE;
	st.totalDispatchNs = 0u;
	st.maxDispatchNs = 0u;
	st.totalWakeLatencyNs = 0u;
	st.maxWakeLatencyNs = 0u;
	st.wakeLatencySamples = 0u;
	st.totalJoinWaitNs = 0u;
	st.maxJoinWaitNs = 0u;
	st.joinWaitSamples = 0u;
	std::fegetenv( &st.ownerFenv );

	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		st.scopes[i].open = true;
		++st.scopes[i].generation;
		if ( st.scopes[i].generation == 0u ) {
			st.scopes[i].generation = 1u;
		}
	}

	/* Zero-worker mode: strictly zero queue allocation, zero thread startup, zero waits. */
	if ( resolvedWorkers == 0u ) {
		ResetToInlineTablesLocked( st, cfg );
		const bool clampedByBudget = ( desiredBeforeMemory > 0u );
		st.initFallbackReason = clampedByBudget
		                            ? JOB_FALLBACK_MEMORY_BUDGET
		                            : JOB_FALLBACK_ZERO_WORKERS;
		st.lastFallbackReason = st.initFallbackReason;
		st.initialized = true;
		return clampedByBudget ? JOB_INIT_FALLBACK_INLINE : JOB_INIT_OK;
	}

	size_t groupsBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( cfg.maxGroups ), sizeof( GroupSlot ), &groupsBytes ) ) {
		ResetToInlineTablesLocked( st, cfg );
		st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.initialized = true;
		return JOB_INIT_FALLBACK_INLINE;
	}

	const size_t scratchStride = AlignUp( cfg.scratchBytesPerWorker, kCacheLineBytes );
	size_t totalScratchBytes = 0u;
	if ( cfg.scratchBytesPerWorker > 0u ) {
		if ( scratchStride == 0u ||
		     !Jobs_CheckedMulSize( static_cast<size_t>( resolvedWorkers + 1u ),
		                           scratchStride,
		                           &totalScratchBytes ) ) {
			ResetToInlineTablesLocked( st, cfg );
			st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
			st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
			st.initialized = true;
			return JOB_INIT_FALLBACK_INLINE;
		}
	}

	size_t workersBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( resolvedWorkers ), sizeof( WorkerSlot ), &workersBytes ) ) {
		ResetToInlineTablesLocked( st, cfg );
		st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.initialized = true;
		return JOB_INIT_FALLBACK_INLINE;
	}

	GroupSlot *heapGroups = nullptr;
	uint8_t *heapScratch = nullptr;
	WorkerSlot *heapWorkers = nullptr;
	uint32_t constructedGroups = 0u;
	uint32_t constructedWorkers = 0u;

	void *rawGroups = PoolAlloc( st.activeAllocator, groupsBytes, alignof( GroupSlot ) );
	if ( rawGroups == nullptr ) {
		ResetToInlineTablesLocked( st, cfg );
		st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.initialized = true;
		return JOB_INIT_FALLBACK_INLINE;
	}
	heapGroups = static_cast<GroupSlot *>( rawGroups );
	for ( uint32_t i = 0u; i < cfg.maxGroups; ++i ) {
		new ( &heapGroups[i] ) GroupSlot();
		constructedGroups = i + 1u;
	}

	if ( totalScratchBytes > 0u ) {
		void *rawScratch = PoolAlloc( st.activeAllocator, totalScratchBytes, kCacheLineBytes );
		if ( rawScratch == nullptr ) {
			FreeWorkerAllocations( st.activeAllocator, heapGroups, constructedGroups, nullptr, nullptr, 0u );
			ResetToInlineTablesLocked( st, cfg );
			st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
			st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
			st.initialized = true;
			return JOB_INIT_FALLBACK_INLINE;
		}
		heapScratch = static_cast<uint8_t *>( rawScratch );
	}

	void *rawWorkers = PoolAlloc( st.activeAllocator, workersBytes, alignof( WorkerSlot ) );
	if ( rawWorkers == nullptr ) {
		FreeWorkerAllocations( st.activeAllocator, heapGroups, constructedGroups, heapScratch, nullptr, 0u );
		ResetToInlineTablesLocked( st, cfg );
		st.initFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.lastFallbackReason = JOB_FALLBACK_ALLOC_FAILED;
		st.initialized = true;
		return JOB_INIT_FALLBACK_INLINE;
	}
	heapWorkers = static_cast<WorkerSlot *>( rawWorkers );
	for ( uint32_t i = 0u; i < resolvedWorkers; ++i ) {
		new ( &heapWorkers[i] ) WorkerSlot();
		constructedWorkers = i + 1u;
	}

	st.groups = heapGroups;
	st.groupsHeapAllocated = true;
	st.scratchBuffer = heapScratch;
	st.scratchHeapAllocated = ( heapScratch != nullptr );
	st.workers = heapWorkers;
	st.workerSlotsAllocated = constructedWorkers;
	st.activeWorkerCount = resolvedWorkers;
	st.activeMaxGroups = cfg.maxGroups;
	st.effectiveReservedFgGroups =
		( cfg.maxGroups <= 1u )
			? 0u
			: ( ( cfg.reservedForegroundGroups < cfg.maxGroups )
			        ? cfg.reservedForegroundGroups
			        : ( cfg.maxGroups - 1u ) );
	st.effectiveReservedFgBytes =
		( cfg.reservedForegroundBytes < cfg.memoryBudgetBytes )
			? cfg.reservedForegroundBytes
			: 0u;
	st.activeScratchBytes = cfg.scratchBytesPerWorker;
	st.scratchStrideBytes = scratchStride;

	/* Spawn workers while holding st.mutex so workers do not observe half-ready
	 * startup state until lock is released or partial failure stops them. */
	uint32_t startedCount = 0u;
	bool threadFailed = false;
	for ( uint32_t i = 0u; i < resolvedWorkers; ++i ) {
		try {
			if ( cfg.failThreadCreateAtIndex >= 0 &&
			     static_cast<uint32_t>( cfg.failThreadCreateAtIndex ) == i ) {
				throw std::runtime_error( "injected worker creation failure" );
			}
			heapWorkers[i].thread = std::thread( WorkerMain, i );
			heapWorkers[i].started = true;
			startedCount = i + 1u;
		} catch ( ... ) {
			threadFailed = true;
			break;
		}
	}

	if ( threadFailed ) {
		st.shutdownRequested = true;
		st.workAvailableCv.notify_all();
		lock.unlock();

		for ( uint32_t i = 0u; i < startedCount; ++i ) {
			if ( heapWorkers[i].started && heapWorkers[i].thread.joinable() ) {
				heapWorkers[i].thread.join();
			}
		}

		lock.lock();
		FreeWorkerAllocations(
			st.activeAllocator, heapGroups, constructedGroups, heapScratch, heapWorkers, constructedWorkers );
		st.shutdownRequested = false;
		ResetToInlineTablesLocked( st, cfg );
		st.initFallbackReason = JOB_FALLBACK_THREAD_CREATE_FAILED;
		st.lastFallbackReason = JOB_FALLBACK_THREAD_CREATE_FAILED;
		st.initialized = true;
		return JOB_INIT_FALLBACK_INLINE;
	}

	st.initialized = true;
	return JOB_INIT_OK;
}

void Jobs_Shutdown( void ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_Shutdown" );
		return;
	}

	Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );

	SchedulerState &st = State();
	WorkerSlot *workersToJoin = nullptr;
	uint32_t workersCount = 0u;
	GroupSlot *groupsToFree = nullptr;
	uint32_t groupsCount = 0u;
	uint8_t *scratchToFree = nullptr;
	jobAllocator_t allocCopy = {};

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		if ( !st.initialized ) {
			for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
				st.scopes[i].open = true;
				++st.scopes[i].generation;
				if ( st.scopes[i].generation == 0u ) {
					st.scopes[i].generation = 1u;
				}
			}
			return;
		}

		st.shutdownRequested = true;
		workersToJoin = st.workers;
		workersCount = st.workerSlotsAllocated;
		groupsToFree = st.groupsHeapAllocated ? st.groups : nullptr;
		groupsCount = st.activeMaxGroups;
		scratchToFree = st.scratchHeapAllocated ? st.scratchBuffer : nullptr;
		allocCopy = st.activeAllocator;
		st.workAvailableCv.notify_all();
	}

	if ( workersToJoin != nullptr ) {
		for ( uint32_t i = 0u; i < workersCount; ++i ) {
			if ( workersToJoin[i].started && workersToJoin[i].thread.joinable() ) {
				workersToJoin[i].thread.join();
			}
		}
	}

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		FreeWorkerAllocations( allocCopy, groupsToFree, groupsCount, scratchToFree, workersToJoin, workersCount );
		st.workers = nullptr;
		st.workerSlotsAllocated = 0u;
		st.groups = s_inlineGroups;
		st.groupsHeapAllocated = false;
		st.scratchBuffer = s_inlineScratch;
		st.scratchHeapAllocated = false;
		st.activeWorkerCount = 0u;
		st.activeMaxGroups = JOB_INLINE_MAX_GROUPS;
		st.activeScratchBytes = JOB_INLINE_SCRATCH_BYTES;
		st.scratchStrideBytes = AlignUp( JOB_INLINE_SCRATCH_BYTES, kCacheLineBytes );
		st.currentQueueDepth = 0u;
		st.currentActiveWorkers = 0u;
		st.currentReservedBytes = 0u;
		st.activeBackgroundChunks = 0u;
		st.activeIoChunks = 0u;
		st.criticalPhaseDepth = 0u;
		st.shutdownRequested = false;
		st.initialized = false;

		for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
			st.scopes[i].open = true;
			++st.scopes[i].generation;
			if ( st.scopes[i].generation == 0u ) {
				st.scopes[i].generation = 1u;
			}
		}
	}
}

int Jobs_IsInitialized( void ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	return st.initialized ? 1 : 0;
}

uint32_t Jobs_WorkerCount( void ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	return st.initialized ? st.activeWorkerCount : 0u;
}

jobGroup_t Jobs_SubmitRange( const jobRangeDesc_t *desc, jobRejectReason_t *outRejectReason ) {
	const jobGroup_t kInvalid = JOB_GROUP_INVALID_INIT;
	auto reject = [&]( jobRejectReason_t reason ) -> jobGroup_t {
		if ( outRejectReason != nullptr ) {
			*outRejectReason = reason;
		}
		return kInvalid;
	};

	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_SubmitRange" );
		return reject( JOB_REJECT_WORKER_THREAD );
	}

	size_t chargeBytes = 0u;
	jobRejectReason_t basicReject = JOB_REJECT_NONE;
	if ( !ValidateRangeDescBasic( desc, chargeBytes, basicReject ) ) {
		SchedulerState &st = State();
		std::lock_guard<std::mutex> lock( st.mutex );
		++st.rejectedSubmissions;
		return reject( basicReject );
	}

	const uint64_t submitStartNs = NowMonotonicNs();
	SchedulerState &st = State();
	uint32_t chosenSlot = JOB_INDEX_NONE;
	jobGroup_t handle = kInvalid;
	bool runInlineNow = false;
	uint32_t inlineTotalChunks = 0u;
	uint32_t inlineGrain = 1u;
	void *inlineScratch = nullptr;
	size_t inlineScratchBytes = 0u;
	const void *inlineCancelToken = nullptr;

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		if ( !st.initialized ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_NOT_INITIALIZED );
		}
		if ( !AllScopesOpenLocked( st, desc->scopeMask ) ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_SCOPE_CLOSED );
		}
		if ( desc->minScratchBytes > st.activeScratchBytes ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_SCRATCH_TOO_SMALL );
		}

		size_t nextReserved = 0u;
		if ( !Jobs_CheckedAddSize( st.currentReservedBytes, chargeBytes, &nextReserved ) ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_OVERFLOW );
		}
		const size_t byteLimit =
			( desc->priority == JOB_PRIORITY_FOREGROUND )
				? st.config.memoryBudgetBytes
				: ( ( st.config.memoryBudgetBytes >= st.effectiveReservedFgBytes )
				        ? ( st.config.memoryBudgetBytes - st.effectiveReservedFgBytes )
				        : 0u );
		if ( chargeBytes > st.config.memoryBudgetBytes || nextReserved > byteLimit ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_MEMORY_BUDGET );
		}

		const uint32_t slotLimit =
			( desc->priority == JOB_PRIORITY_FOREGROUND )
				? st.activeMaxGroups
				: ( ( st.activeMaxGroups > st.effectiveReservedFgGroups )
				        ? ( st.activeMaxGroups - st.effectiveReservedFgGroups )
				        : 0u );
		if ( st.currentQueueDepth >= slotLimit ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_QUEUE_FULL );
		}

		for ( uint32_t p = 0u; p < desc->pinCount; ++p ) {
			PinRecord *rec = FindPinLocked( desc->pins[p] );
			if ( rec == nullptr ) {
				++st.rejectedSubmissions;
				return reject( JOB_REJECT_INVALID_PIN );
			}
			if ( rec->closing ) {
				++st.rejectedSubmissions;
				return reject( JOB_REJECT_PIN_CLOSING );
			}
		}

		for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
			if ( !st.groups[i].inUse ) {
				chosenSlot = i;
				break;
			}
		}
		if ( chosenSlot == JOB_INDEX_NONE ) {
			++st.rejectedSubmissions;
			return reject( JOB_REJECT_QUEUE_FULL );
		}

		GroupSlot &slot = st.groups[chosenSlot];
		uint32_t grain = 1u;
		uint32_t totalChunks = 0u;
		ComputeChunkPlan( desc->count, desc->grain, st.activeWorkerCount, grain, totalChunks );

		slot.inUse = true;
		slot.finished = ( totalChunks == 0u );
		slot.cancelled = false;
		slot.ranInline = ( st.activeWorkerCount == 0u );
		slot.hasError = false;
		slot.wokeAnyWorker = false;
		slot.scopeMask = desc->scopeMask;
		for ( uint32_t s = 0u; s < JOB_SCOPE_COUNT; ++s ) {
			slot.capturedScopeGen[s] = st.scopes[s].generation;
		}
		slot.priority = desc->priority;
		slot.flags = desc->flags;
		slot.count = desc->count;
		slot.grain = grain;
		slot.totalChunks = totalChunks;
		slot.activeChunks = 0u;
		slot.executedChunks = 0u;
		slot.failedChunks = 0u;
		slot.cancelledChunks = 0u;
		slot.firstErrorStatus = JOB_STATUS_OK;
		slot.firstErrorCode = 0;
		slot.firstErrorItem = JOB_INDEX_NONE;
		slot.firstErrorChunk = JOB_INDEX_NONE;
		slot.fn = desc->fn;
		slot.input = desc->input;
		slot.inputBytes = desc->inputBytes;
		slot.output = desc->output;
		slot.outputBytes = desc->outputBytes;
		slot.userContext = desc->userContext;
		slot.reservedBytes = chargeBytes;
		slot.pinCount = desc->pinCount;
		for ( uint32_t p = 0u; p < desc->pinCount; ++p ) {
			slot.pins[p] = desc->pins[p];
			PinRecord *rec = FindPinLocked( desc->pins[p] );
			if ( rec != nullptr ) {
				++rec->refCount;
				++rec->groupRefs;
				++st.currentActivePins;
				if ( st.currentActivePins > st.peakActivePins ) {
					st.peakActivePins = st.currentActivePins;
				}
			}
		}
		slot.cleanupFn = desc->cleanupFn;
		slot.cleanupCtx = desc->cleanupCtx;
		slot.enqueueSeq = st.nextEnqueueSeq++;
		slot.enqueueTimeNs = submitStartNs;
		slot.nextChunk.store( 0u, std::memory_order_release );
		slot.cancelledFlag.store( 0u, std::memory_order_release );

		st.currentReservedBytes = nextReserved;
		if ( st.currentReservedBytes > st.peakReservedBytes ) {
			st.peakReservedBytes = st.currentReservedBytes;
		}
		++st.currentQueueDepth;
		if ( st.currentQueueDepth > st.peakQueueDepth ) {
			st.peakQueueDepth = st.currentQueueDepth;
		}
		++st.submittedGroups;

		handle.index = chosenSlot;
		handle.generation = slot.generation;

		if ( totalChunks == 0u ) {
			++st.completedGroups;
		} else if ( st.activeWorkerCount == 0u ) {
			runInlineNow = true;
			inlineTotalChunks = totalChunks;
			inlineGrain = grain;
			inlineScratch = ScratchForParticipant( st, 0u );
			inlineScratchBytes = st.activeScratchBytes;
			inlineCancelToken = &slot.cancelledFlag;
			slot.activeChunks = 1u;
			slot.nextChunk.store( totalChunks, std::memory_order_release );
		} else {
			if ( totalChunks == 1u ) {
				st.workAvailableCv.notify_one();
			} else {
				st.workAvailableCv.notify_all();
			}
			++st.wakeupsIssued;
		}

		const uint64_t dispatchNs = NowMonotonicNs() - submitStartNs;
		st.totalDispatchNs += dispatchNs;
		if ( dispatchNs > st.maxDispatchNs ) {
			st.maxDispatchNs = dispatchNs;
		}
	}

	if ( runInlineNow ) {
		uint32_t executed = 0u;
		uint32_t failed = 0u;
		bool hasErr = false;
		jobStatus_t firstStatus = JOB_STATUS_OK;
		int32_t firstCode = 0;
		uint32_t firstItem = JOB_INDEX_NONE;
		uint32_t firstChunk = JOB_INDEX_NONE;

		for ( uint32_t c = 0u; c < inlineTotalChunks; ++c ) {
			uint32_t begin = 0u;
			uint32_t end = 0u;
			ComputeChunkRange( desc->count, inlineGrain, c, begin, end );
			jobRangeContext_t ctx = {};
			ctx.input = desc->input;
			ctx.inputBytes = desc->inputBytes;
			ctx.output = desc->output;
			ctx.outputBytes = desc->outputBytes;
			ctx.userContext = desc->userContext;
			ctx.scratch = inlineScratch;
			ctx.scratchBytes = inlineScratchBytes;
			ctx.begin = begin;
			ctx.end = end;
			ctx.totalCount = desc->count;
			ctx.chunkIndex = c;
			ctx.chunkCount = inlineTotalChunks;
			ctx.workerIndex = 0u;
			ctx.isOwnerThread = 1;
			ctx.errorCode = 0;
			ctx.failedIndex = begin;
			ctx.cancelToken = inlineCancelToken;

			const jobStatus_t status = ExecuteChunkSafely( desc->fn, ctx );
			++executed;
			if ( status != JOB_STATUS_OK ) {
				++failed;
				if ( !hasErr ) {
					hasErr = true;
					firstStatus = status;
					firstCode = ctx.errorCode;
					firstItem = ( ctx.failedIndex >= begin && ctx.failedIndex < end )
					                ? ctx.failedIndex
					                : begin;
					firstChunk = c;
				}
			}
		}

		std::lock_guard<std::mutex> lock( st.mutex );
		GroupSlot &slot = st.groups[chosenSlot];
		if ( slot.inUse && slot.generation == handle.generation ) {
			slot.activeChunks = 0u;
			slot.executedChunks = executed;
			slot.failedChunks = failed;
			slot.hasError = hasErr;
			slot.firstErrorStatus = firstStatus;
			slot.firstErrorCode = firstCode;
			slot.firstErrorItem = firstItem;
			slot.firstErrorChunk = firstChunk;
			st.chunksExecutedOwner += executed;
			MarkGroupFinishedLocked( st, slot );
		}
	}

	if ( outRejectReason != nullptr ) {
		*outRejectReason = JOB_REJECT_NONE;
	}
	return handle;
}

jobGroupState_t Jobs_Poll( jobGroup_t group, jobGroupResult_t *outResult ) {
	if ( group.generation == 0u ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	if ( group.index >= st.activeMaxGroups ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}
	const GroupSlot &slot = st.groups[group.index];
	if ( !slot.inUse || slot.generation != group.generation ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}
	FillGroupResultLocked( st, slot, outResult );
	return ComputeGroupStateLocked( slot );
}

int Jobs_GetGroupResult( jobGroup_t group, jobGroupResult_t *outResult ) {
	return Jobs_Poll( group, outResult ) != JOB_GROUP_INVALID_HANDLE ? 1 : 0;
}

jobGroupState_t Jobs_Wait( jobGroup_t group, jobGroupResult_t *outResult ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_Wait" );
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}
	if ( group.generation == 0u ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}

	SchedulerState &st = State();
	const uint64_t waitStartNs = NowMonotonicNs();
	std::unique_lock<std::mutex> lock( st.mutex );

	if ( group.index >= st.activeMaxGroups ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}

	GroupSlot &slot = st.groups[group.index];
	if ( !slot.inUse || slot.generation != group.generation ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}

	if ( slot.finished ) {
		FillGroupResultLocked( st, slot, outResult );
		return ComputeGroupStateLocked( slot );
	}

	bool waitedOnCv = false;
	while ( slot.inUse && slot.generation == group.generation && !slot.finished ) {
		uint32_t chunkIndex = 0u;
		if ( !slot.cancelled &&
		     ( slot.flags & JOB_FLAG_NO_CALLER_PARTICIPATE ) == 0u &&
		     ClaimNextChunk( slot, chunkIndex ) ) {
			++slot.activeChunks;
			uint32_t chunkBegin = 0u;
			uint32_t chunkEnd = 0u;
			ComputeChunkRange( slot.count, slot.grain, chunkIndex, chunkBegin, chunkEnd );

			const jobRangeFn_t fn = slot.fn;
			jobRangeContext_t ctx = {};
			ctx.input = slot.input;
			ctx.inputBytes = slot.inputBytes;
			ctx.output = slot.output;
			ctx.outputBytes = slot.outputBytes;
			ctx.userContext = slot.userContext;
			ctx.scratch = ScratchForParticipant( st, st.activeWorkerCount );
			ctx.scratchBytes = st.activeScratchBytes;
			ctx.begin = chunkBegin;
			ctx.end = chunkEnd;
			ctx.totalCount = slot.count;
			ctx.chunkIndex = chunkIndex;
			ctx.chunkCount = slot.totalChunks;
			ctx.workerIndex = st.activeWorkerCount;
			ctx.isOwnerThread = 1;
			ctx.errorCode = 0;
			ctx.failedIndex = chunkBegin;
			ctx.cancelToken = &slot.cancelledFlag;

			lock.unlock();
			const jobStatus_t status = ExecuteChunkSafely( fn, ctx );
			lock.lock();

			RecordChunkResultLocked(
				slot, chunkIndex, chunkBegin, chunkEnd, status, ctx.errorCode, ctx.failedIndex );
			if ( slot.activeChunks > 0u ) {
				--slot.activeChunks;
			}
			++st.chunksExecutedOwner;
			if ( slot.activeChunks == 0u &&
			     ( slot.cancelled ||
			       slot.nextChunk.load( std::memory_order_acquire ) >= slot.totalChunks ) ) {
				MarkGroupFinishedLocked( st, slot );
			}
			st.drainCv.notify_all();
			continue;
		}

		waitedOnCv = true;
		st.groupCompletionCv.wait( lock, [&]() {
			return !slot.inUse ||
			       slot.generation != group.generation ||
			       slot.finished;
		} );
	}

	if ( waitedOnCv ) {
		const uint64_t joinNs = NowMonotonicNs() - waitStartNs;
		st.totalJoinWaitNs += joinNs;
		if ( joinNs > st.maxJoinWaitNs ) {
			st.maxJoinWaitNs = joinNs;
		}
		++st.joinWaitSamples;
	}

	if ( !slot.inUse || slot.generation != group.generation ) {
		FillInvalidResult( outResult );
		return JOB_GROUP_INVALID_HANDLE;
	}

	FillGroupResultLocked( st, slot, outResult );
	return ComputeGroupStateLocked( slot );
}

int Jobs_Release( jobGroup_t group ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_Release" );
		return 0;
	}
	if ( group.generation == 0u ) {
		return 0;
	}

	SchedulerState &st = State();
	jobGroupCleanupFn_t cleanupFn = nullptr;
	void *cleanupCtx = nullptr;
	int wasCancelled = 0;
	PendingPinRelease pendingPins[JOB_MAX_PINS_PER_GROUP] = {};
	uint32_t pendingPinCount = 0u;
	bool released = false;

	{
		std::unique_lock<std::mutex> lock( st.mutex );
		if ( group.index >= st.activeMaxGroups ) {
			return 0;
		}
		GroupSlot &slot = st.groups[group.index];
		if ( !slot.inUse || slot.generation != group.generation ) {
			return 0;
		}
		if ( !slot.finished ) {
			CancelGroupSlotLocked( st, slot );
			while ( slot.inUse && slot.generation == group.generation && slot.activeChunks > 0u ) {
				st.groupCompletionCv.wait( lock );
			}
			if ( !slot.inUse || slot.generation != group.generation ) {
				return 0;
			}
		}
		released = ReleaseGroupSlotLocked(
			st, group.index, cleanupFn, cleanupCtx, wasCancelled, pendingPins, pendingPinCount );
	}

	if ( released ) {
		InvokeCleanupSafely( cleanupFn, cleanupCtx, wasCancelled );
		InvokePendingPinReleases( pendingPins, pendingPinCount );
		return 1;
	}
	return 0;
}

int Jobs_CancelGroup( jobGroup_t group ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_CancelGroup" );
		return 0;
	}
	if ( group.generation == 0u ) {
		return 0;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	if ( group.index >= st.activeMaxGroups ) {
		return 0;
	}
	GroupSlot &slot = st.groups[group.index];
	if ( !slot.inUse || slot.generation != group.generation ) {
		return 0;
	}
	CancelGroupSlotLocked( st, slot );
	return 1;
}

int Jobs_GroupScopeValid( jobGroup_t group ) {
	if ( group.generation == 0u ) {
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	if ( group.index >= st.activeMaxGroups ) {
		return 0;
	}
	const GroupSlot &slot = st.groups[group.index];
	if ( !slot.inUse || slot.generation != group.generation ) {
		return 0;
	}
	return GroupScopesValidLocked( st, slot ) ? 1 : 0;
}

int Jobs_GroupCanPublish( jobGroup_t group ) {
	if ( group.generation == 0u ) {
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	if ( group.index >= st.activeMaxGroups ) {
		return 0;
	}
	const GroupSlot &slot = st.groups[group.index];
	if ( !slot.inUse || slot.generation != group.generation ) {
		return 0;
	}
	return ( ComputeGroupStateLocked( slot ) == JOB_GROUP_COMPLETED &&
	         !slot.hasError &&
	         GroupScopesValidLocked( st, slot ) )
	           ? 1
	           : 0;
}

jobStatus_t Jobs_RunRangeSync( const jobRangeDesc_t *desc,
                               jobGroupResult_t *outResult,
                               jobRejectReason_t *outRejectReason ) {
	auto setReject = [&]( jobRejectReason_t r ) {
		if ( outRejectReason != nullptr ) {
			*outRejectReason = r;
		}
	};

	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_RunRangeSync" );
		FillInvalidResult( outResult );
		setReject( JOB_REJECT_WORKER_THREAD );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	size_t chargeBytes = 0u;
	jobRejectReason_t basicReject = JOB_REJECT_NONE;
	if ( !ValidateRangeDescBasic( desc, chargeBytes, basicReject ) ) {
		FillInvalidResult( outResult );
		setReject( basicReject );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	SchedulerState &st = State();
	bool tryPool = false;
	jobFallbackReason_t fallbackReason = JOB_FALLBACK_NONE;
	jobScopeSnapshot_t startSnapshot = {};
	void *inlineScratch = nullptr;
	size_t inlineScratchBytes = 0u;

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		if ( !AllScopesOpenLocked( st, desc->scopeMask ) ) {
			FillInvalidResult( outResult );
			setReject( JOB_REJECT_SCOPE_CLOSED );
			return JOB_STATUS_CANCELLED;
		}
		for ( uint32_t p = 0u; p < desc->pinCount; ++p ) {
			PinRecord *rec = FindPinLocked( desc->pins[p] );
			if ( rec == nullptr ) {
				FillInvalidResult( outResult );
				setReject( JOB_REJECT_INVALID_PIN );
				return JOB_STATUS_INVALID_ARGUMENT;
			}
			if ( rec->closing ) {
				FillInvalidResult( outResult );
				setReject( JOB_REJECT_PIN_CLOSING );
				return JOB_STATUS_INVALID_ARGUMENT;
			}
		}

		startSnapshot.mask = desc->scopeMask;
		for ( uint32_t s = 0u; s < JOB_SCOPE_COUNT; ++s ) {
			startSnapshot.generations[s] = st.scopes[s].generation;
		}

		if ( desc->count == 0u ) {
			tryPool = false;
		} else if ( !st.initialized ) {
			fallbackReason = JOB_FALLBACK_NOT_INITIALIZED;
		} else if ( st.activeWorkerCount == 0u ) {
			fallbackReason = JOB_FALLBACK_ZERO_WORKERS;
		} else if ( st.config.inlineMinItems > 0u && desc->count < st.config.inlineMinItems ) {
			fallbackReason = JOB_FALLBACK_SMALL_RANGE;
		} else {
			tryPool = true;
		}

		inlineScratchBytes = st.initialized ? st.activeScratchBytes : JOB_INLINE_SCRATCH_BYTES;
		inlineScratch = st.initialized
		                    ? ScratchForParticipant( st, st.activeWorkerCount )
		                    : static_cast<void *>( s_inlineScratch );
	}

	if ( desc->count == 0u ) {
		if ( outResult != nullptr ) {
			std::memset( outResult, 0, sizeof( *outResult ) );
			outResult->state = JOB_GROUP_COMPLETED;
			outResult->status = JOB_STATUS_OK;
			outResult->failedIndex = JOB_INDEX_NONE;
			outResult->failedChunk = JOB_INDEX_NONE;
			outResult->scopesValid = 1;
			outResult->canPublish = 1;
			outResult->ranInline = 1;
		}
		InvokeCleanupSafely( desc->cleanupFn, desc->cleanupCtx, 0 );
		setReject( JOB_REJECT_NONE );
		return JOB_STATUS_OK;
	}

	if ( tryPool ) {
		jobRejectReason_t submitReject = JOB_REJECT_NONE;
		const jobGroup_t group = Jobs_SubmitRange( desc, &submitReject );
		if ( Jobs_GroupIsValid( group ) ) {
			jobGroupResult_t res = {};
			Jobs_Wait( group, &res );
			Jobs_Release( group );
			if ( outResult != nullptr ) {
				*outResult = res;
			}
			setReject( JOB_REJECT_NONE );
			return res.status;
		}

		if ( submitReject == JOB_REJECT_QUEUE_FULL ) {
			fallbackReason = JOB_FALLBACK_QUEUE_FULL;
		} else if ( submitReject == JOB_REJECT_MEMORY_BUDGET ) {
			fallbackReason = JOB_FALLBACK_MEMORY_BUDGET;
		} else {
			FillInvalidResult( outResult );
			setReject( submitReject );
			return ( submitReject == JOB_REJECT_SCOPE_CLOSED )
			           ? JOB_STATUS_CANCELLED
			           : ( ( submitReject == JOB_REJECT_SCRATCH_TOO_SMALL )
			                   ? JOB_STATUS_OUT_OF_MEMORY
			                   : JOB_STATUS_INVALID_ARGUMENT );
		}
	}

	if ( desc->minScratchBytes > inlineScratchBytes ) {
		{
			std::lock_guard<std::mutex> lock( st.mutex );
			st.lastFallbackReason = JOB_FALLBACK_SCRATCH_TOO_SMALL;
		}
		FillInvalidResult( outResult );
		setReject( JOB_REJECT_SCRATCH_TOO_SMALL );
		return JOB_STATUS_OUT_OF_MEMORY;
	}

	/* Retain pins for the duration of serial inline fallback execution. */
	uint32_t ownerWorkerIndex = 0u;
	{
		std::lock_guard<std::mutex> lock( st.mutex );
		if ( !AllScopesOpenLocked( st, desc->scopeMask ) ) {
			FillInvalidResult( outResult );
			setReject( JOB_REJECT_SCOPE_CLOSED );
			return JOB_STATUS_CANCELLED;
		}
		for ( uint32_t p = 0u; p < desc->pinCount; ++p ) {
			PinRecord *rec = FindPinLocked( desc->pins[p] );
			if ( rec == nullptr ) {
				for ( uint32_t r = 0u; r < p; ++r ) {
					PinRecord *prev = FindPinLocked( desc->pins[r] );
					if ( prev != nullptr ) {
						PendingPinRelease dummy[1];
						uint32_t dummyCount = 0u;
						RecordPinDecreaseLocked( st, *prev, true, dummy, dummyCount, 1u );
					}
				}
				FillInvalidResult( outResult );
				setReject( JOB_REJECT_INVALID_PIN );
				return JOB_STATUS_INVALID_ARGUMENT;
			}
			++rec->refCount;
			++rec->groupRefs;
			++st.currentActivePins;
			if ( st.currentActivePins > st.peakActivePins ) {
				st.peakActivePins = st.currentActivePins;
			}
		}
		++st.inlineFallbackCount;
		st.lastFallbackReason = fallbackReason;
		ownerWorkerIndex = st.initialized ? st.activeWorkerCount : 0u;
		inlineScratch = st.initialized
		                    ? ScratchForParticipant( st, ownerWorkerIndex )
		                    : static_cast<void *>( s_inlineScratch );
		inlineScratchBytes = st.initialized ? st.activeScratchBytes : JOB_INLINE_SCRATCH_BYTES;
	}

	uint32_t grain = 1u;
	uint32_t totalChunks = 0u;
	ComputeChunkPlan( desc->count, desc->grain, 0u, grain, totalChunks );

	std::atomic<uint32_t> inlineCancelFlag{ 0u };
	uint32_t executed = 0u;
	uint32_t failed = 0u;
	bool hasErr = false;
	jobStatus_t firstStatus = JOB_STATUS_OK;
	int32_t firstCode = 0;
	uint32_t firstItem = JOB_INDEX_NONE;
	uint32_t firstChunk = JOB_INDEX_NONE;

	for ( uint32_t c = 0u; c < totalChunks; ++c ) {
		uint32_t begin = 0u;
		uint32_t end = 0u;
		ComputeChunkRange( desc->count, grain, c, begin, end );
		jobRangeContext_t ctx = {};
		ctx.input = desc->input;
		ctx.inputBytes = desc->inputBytes;
		ctx.output = desc->output;
		ctx.outputBytes = desc->outputBytes;
		ctx.userContext = desc->userContext;
		ctx.scratch = inlineScratch;
		ctx.scratchBytes = inlineScratchBytes;
		ctx.begin = begin;
		ctx.end = end;
		ctx.totalCount = desc->count;
		ctx.chunkIndex = c;
		ctx.chunkCount = totalChunks;
		ctx.workerIndex = ownerWorkerIndex;
		ctx.isOwnerThread = 1;
		ctx.errorCode = 0;
		ctx.failedIndex = begin;
		ctx.cancelToken = &inlineCancelFlag;

		const jobStatus_t status = ExecuteChunkSafely( desc->fn, ctx );
		++executed;
		if ( status != JOB_STATUS_OK ) {
			++failed;
			if ( !hasErr ) {
				hasErr = true;
				firstStatus = status;
				firstCode = ctx.errorCode;
				firstItem = ( ctx.failedIndex >= begin && ctx.failedIndex < end )
				                ? ctx.failedIndex
				                : begin;
				firstChunk = c;
			}
		}
	}

	PendingPinRelease pendingPins[JOB_MAX_PINS_PER_GROUP] = {};
	uint32_t pendingPinCount = 0u;
	int scopesStillValid = 0;

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		st.chunksExecutedOwner += executed;
		for ( uint32_t p = 0u; p < desc->pinCount; ++p ) {
			PinRecord *rec = FindPinLocked( desc->pins[p] );
			if ( rec != nullptr ) {
				RecordPinDecreaseLocked(
					st, *rec, true, pendingPins, pendingPinCount, JOB_MAX_PINS_PER_GROUP );
			}
		}
		scopesStillValid = 1;
		for ( uint32_t s = 0u; s < JOB_SCOPE_COUNT; ++s ) {
			if ( ( startSnapshot.mask & JOB_SCOPE_BIT( s ) ) != 0u ) {
				if ( !st.scopes[s].open ||
				     st.scopes[s].generation != startSnapshot.generations[s] ) {
					scopesStillValid = 0;
					break;
				}
			}
		}
	}

	InvokeCleanupSafely( desc->cleanupFn, desc->cleanupCtx, 0 );
	InvokePendingPinReleases( pendingPins, pendingPinCount );

	if ( outResult != nullptr ) {
		std::memset( outResult, 0, sizeof( *outResult ) );
		outResult->state = hasErr ? JOB_GROUP_FAILED : JOB_GROUP_COMPLETED;
		outResult->status = hasErr ? firstStatus : JOB_STATUS_OK;
		outResult->errorCode = firstCode;
		outResult->failedIndex = firstItem;
		outResult->failedChunk = firstChunk;
		outResult->totalChunks = totalChunks;
		outResult->executedChunks = executed;
		outResult->failedChunks = failed;
		outResult->cancelledChunks = 0u;
		outResult->scopesValid = scopesStillValid;
		outResult->canPublish = ( !hasErr && scopesStillValid != 0 ) ? 1 : 0;
		outResult->ranInline = 1;
	}

	setReject( JOB_REJECT_NONE );
	return hasErr ? firstStatus : JOB_STATUS_OK;
}

int Jobs_ShouldCancel( const jobRangeContext_t *ctx ) {
	if ( ctx == nullptr || ctx->cancelToken == nullptr ) {
		return 0;
	}
	const auto *flag = static_cast<const std::atomic<uint32_t> *>( ctx->cancelToken );
	return flag->load( std::memory_order_acquire ) != 0u ? 1 : 0;
}

void Jobs_ScopeOpen( jobScopeMask_t mask ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_ScopeOpen" );
		return;
	}
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( mask & JOB_SCOPE_BIT( i ) ) != 0u ) {
			st.scopes[i].open = true;
			++st.scopes[i].generation;
			if ( st.scopes[i].generation == 0u ) {
				st.scopes[i].generation = 1u;
			}
		}
	}
}

void Jobs_ScopeClose( jobScopeMask_t mask ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_ScopeClose" );
		return;
	}
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( mask & JOB_SCOPE_BIT( i ) ) != 0u ) {
			st.scopes[i].open = false;
			++st.scopes[i].generation;
			if ( st.scopes[i].generation == 0u ) {
				st.scopes[i].generation = 1u;
			}
		}
	}

	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		GroupSlot &g = st.groups[i];
		if ( g.inUse && ( g.scopeMask & mask ) != 0u ) {
			CancelGroupSlotLocked( st, g );
		}
	}
}

void Jobs_Cancel( jobScopeMask_t mask ) {
	Jobs_ScopeClose( mask );
}

void Jobs_Drain( jobScopeMask_t mask ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_Drain" );
		return;
	}
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return;
	}

	SchedulerState &st = State();
	{
		std::unique_lock<std::mutex> lock( st.mutex );
		if ( HasActiveWorkOrWorkerPinsLocked( st, mask ) ) {
			st.drainCv.wait( lock, [&]() {
				return !HasActiveWorkOrWorkerPinsLocked( st, mask );
			} );
		}
	}

	/* Finalize any pins whose refCount hit 0 while a workerRef was still active,
	 * running onZeroRefsFn strictly on the owner thread outside pool locks. */
	for ( ;; ) {
		PendingPinRelease pending[1];
		uint32_t pendingCount = 0u;
		bool found = false;
		{
			std::lock_guard<std::mutex> lock( st.mutex );
			for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
				PinRecord &rec = s_pins[i];
				if ( rec.inUse && rec.pendingOwnerFinalize &&
				     rec.refCount == 0u && rec.workerRefs == 0u &&
				     ( rec.scopeMask & mask ) != 0u ) {
					if ( rec.onZeroRefsFn != nullptr ) {
						pending[0].fn = rec.onZeroRefsFn;
						pending[0].ctx = rec.releaseCtx;
						pendingCount = 1u;
					}
					rec.inUse = false;
					rec.closing = false;
					rec.pendingOwnerFinalize = false;
					rec.scopeMask = JOB_SCOPE_MASK_NONE;
					rec.groupRefs = 0u;
					rec.onZeroRefsFn = nullptr;
					rec.releaseCtx = nullptr;
					rec.generation = NextGeneration( rec.generation );
					found = true;
					break;
				}
			}
		}
		if ( !found ) {
			break;
		}
		InvokePendingPinReleases( pending, pendingCount );
	}
}

void Jobs_ScopeDrain( jobScopeMask_t mask ) {
	Jobs_Drain( mask );
}

void Jobs_QuiesceForError( jobScopeMask_t mask ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_QuiesceForError" );
		return;
	}
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return;
	}

	Jobs_ScopeClose( mask );
	Jobs_Drain( mask );

	SchedulerState &st = State();
	if ( mask == JOB_SCOPE_MASK_ALL ) {
		std::lock_guard<std::mutex> lock( st.mutex );
		st.criticalPhaseDepth = 0u;
	}

	/* Reclaim all abandoned/unreleased groups touching mask outside locks. */
	for ( ;; ) {
		jobGroupCleanupFn_t cleanupFn = nullptr;
		void *cleanupCtx = nullptr;
		int wasCancelled = 1;
		PendingPinRelease pendingPins[JOB_MAX_PINS_PER_GROUP] = {};
		uint32_t pendingPinCount = 0u;
		bool found = false;

		{
			std::lock_guard<std::mutex> lock( st.mutex );
			for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
				GroupSlot &g = st.groups[i];
				if ( g.inUse && ( g.scopeMask & mask ) != 0u && g.activeChunks == 0u ) {
					found = ReleaseGroupSlotLocked(
						st, i, cleanupFn, cleanupCtx, wasCancelled, pendingPins, pendingPinCount );
					if ( found ) {
						break;
					}
				}
			}
		}

		if ( !found ) {
			break;
		}
		InvokeCleanupSafely( cleanupFn, cleanupCtx, wasCancelled );
		InvokePendingPinReleases( pendingPins, pendingPinCount );
	}

	/* Execute engine-owned cleanup records matching mask in LIFO order outside locks. */
	for ( ;; ) {
		jobCleanupFn_t fn = nullptr;
		void *ctx = nullptr;
		bool found = false;

		{
			std::lock_guard<std::mutex> lock( st.mutex );
			uint32_t bestIdx = JOB_INDEX_NONE;
			uint64_t bestOrder = 0u;
			for ( uint32_t i = 0u; i < JOB_MAX_CLEANUP_RECORDS; ++i ) {
				const CleanupRecord &rec = s_cleanups[i];
				if ( rec.inUse && ( rec.scopeMask & mask ) != 0u ) {
					if ( bestIdx == JOB_INDEX_NONE || rec.orderSeq > bestOrder ) {
						bestIdx = i;
						bestOrder = rec.orderSeq;
					}
				}
			}
			if ( bestIdx != JOB_INDEX_NONE ) {
				CleanupRecord &rec = s_cleanups[bestIdx];
				fn = rec.fn;
				ctx = rec.ctx;
				rec.inUse = false;
				rec.scopeMask = JOB_SCOPE_MASK_NONE;
				rec.orderSeq = 0u;
				rec.fn = nullptr;
				rec.ctx = nullptr;
				rec.generation = NextGeneration( rec.generation );
				found = true;
			}
		}

		if ( !found ) {
			break;
		}
		InvokeEngineCleanupSafely( fn, ctx );
	}
}

jobCleanupHandle_t Jobs_RegisterCleanup( jobScopeMask_t scopeMask,
                                         jobCleanupFn_t fn,
                                         void *cleanupCtx ) {
	const jobCleanupHandle_t kInvalid = JOB_CLEANUP_INVALID_INIT;
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_RegisterCleanup" );
		return kInvalid;
	}
	if ( !IsValidScopeMask( scopeMask ) || fn == nullptr ) {
		return kInvalid;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	for ( uint32_t i = 0u; i < JOB_MAX_CLEANUP_RECORDS; ++i ) {
		if ( !s_cleanups[i].inUse ) {
			CleanupRecord &rec = s_cleanups[i];
			rec.inUse = true;
			rec.scopeMask = scopeMask;
			rec.orderSeq = st.nextCleanupSeq++;
			rec.fn = fn;
			rec.ctx = cleanupCtx;
			jobCleanupHandle_t out = { i, rec.generation };
			return out;
		}
	}
	return kInvalid;
}

int Jobs_UnregisterCleanup( jobCleanupHandle_t handle ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_UnregisterCleanup" );
		return 0;
	}
	if ( handle.generation == 0u || handle.index >= JOB_MAX_CLEANUP_RECORDS ) {
		return 0;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	CleanupRecord &rec = s_cleanups[handle.index];
	if ( !rec.inUse || rec.generation != handle.generation ) {
		return 0;
	}
	rec.inUse = false;
	rec.scopeMask = JOB_SCOPE_MASK_NONE;
	rec.orderSeq = 0u;
	rec.fn = nullptr;
	rec.ctx = nullptr;
	rec.generation = NextGeneration( rec.generation );
	return 1;
}

uint64_t Jobs_ScopeGeneration( jobScopeId_t id ) {
	if ( static_cast<int>( id ) < 0 || id >= JOB_SCOPE_COUNT ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	return st.scopes[id].generation;
}

int Jobs_ScopeIsOpen( jobScopeId_t id ) {
	if ( static_cast<int>( id ) < 0 || id >= JOB_SCOPE_COUNT ) {
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	return st.scopes[id].open ? 1 : 0;
}

int Jobs_ScopeMaskOpen( jobScopeMask_t mask ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	return AllScopesOpenLocked( st, mask ) ? 1 : 0;
}

int Jobs_GetScopeSnapshot( jobScopeMask_t mask, jobScopeSnapshot_t *outSnapshot ) {
	if ( !IsValidScopeMask( mask ) || outSnapshot == nullptr ) {
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	outSnapshot->mask = mask;
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		outSnapshot->generations[i] = st.scopes[i].generation;
	}
	return 1;
}

int Jobs_ScopeSnapshotValid( const jobScopeSnapshot_t *snapshot ) {
	if ( snapshot == nullptr || !IsValidScopeMask( snapshot->mask ) ) {
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	for ( uint32_t i = 0u; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( snapshot->mask & JOB_SCOPE_BIT( i ) ) != 0u ) {
			if ( !st.scopes[i].open || st.scopes[i].generation != snapshot->generations[i] ) {
				return 0;
			}
		}
	}
	return 1;
}

uint32_t Jobs_ScopeActiveWorkerCount( jobScopeMask_t mask ) {
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	uint32_t total = 0u;
	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		const GroupSlot &g = st.groups[i];
		if ( g.inUse && ( g.scopeMask & mask ) != 0u ) {
			total += g.activeChunks;
		}
	}
	return total;
}

uint32_t Jobs_ScopeActiveWorkerPinCount( jobScopeMask_t mask ) {
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	uint32_t total = 0u;
	for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
		const PinRecord &p = s_pins[i];
		if ( p.inUse && ( p.scopeMask & mask ) != 0u ) {
			total += p.workerRefs;
		}
	}
	return total;
}

uint32_t Jobs_ScopeGroupPinCount( jobScopeMask_t mask ) {
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	uint32_t total = 0u;
	for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
		const PinRecord &p = s_pins[i];
		if ( p.inUse && ( p.scopeMask & mask ) != 0u ) {
			total += p.groupRefs;
		}
	}
	return total;
}

uint32_t Jobs_ScopeActivePinCount( jobScopeMask_t mask ) {
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	uint32_t total = 0u;
	for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
		const PinRecord &p = s_pins[i];
		if ( p.inUse && ( p.scopeMask & mask ) != 0u ) {
			total += p.refCount;
		}
	}
	return total;
}

uint32_t Jobs_ScopeUnreleasedGroupCount( jobScopeMask_t mask ) {
	mask &= JOB_SCOPE_MASK_ALL;
	if ( mask == JOB_SCOPE_MASK_NONE ) {
		return 0u;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	uint32_t total = 0u;
	for ( uint32_t i = 0u; i < st.activeMaxGroups; ++i ) {
		const GroupSlot &g = st.groups[i];
		if ( g.inUse && ( g.scopeMask & mask ) != 0u ) {
			++total;
		}
	}
	return total;
}

jobPin_t Jobs_PinCreate( jobScopeMask_t scopeMask,
                         jobPinReleaseFn_t onZeroRefsFn,
                         void *releaseCtx ) {
	const jobPin_t kInvalid = JOB_PIN_INVALID_INIT;
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_PinCreate" );
		return kInvalid;
	}
	if ( !IsValidScopeMask( scopeMask ) ) {
		return kInvalid;
	}

	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	for ( uint32_t i = 0u; i < kMaxEnginePins; ++i ) {
		if ( !s_pins[i].inUse ) {
			PinRecord &rec = s_pins[i];
			rec.inUse = true;
			rec.closing = false;
			rec.scopeMask = scopeMask;
			rec.refCount = 1u;
			rec.workerRefs = 0u;
			rec.groupRefs = 0u;
			rec.onZeroRefsFn = onZeroRefsFn;
			rec.releaseCtx = releaseCtx;
			++st.currentActivePins;
			if ( st.currentActivePins > st.peakActivePins ) {
				st.peakActivePins = st.currentActivePins;
			}
			jobPin_t out = { i, rec.generation };
			return out;
		}
	}
	return kInvalid;
}

int Jobs_PinMarkClosing( jobPin_t pin ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_PinMarkClosing" );
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	PinRecord *rec = FindPinLocked( pin );
	if ( rec == nullptr ) {
		return 0;
	}
	rec->closing = true;
	return 1;
}

int Jobs_PinRetain( jobPin_t pin ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_PinRetain" );
		return 0;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	PinRecord *rec = FindPinLocked( pin );
	if ( rec == nullptr || rec->closing ) {
		return 0;
	}
	++rec->refCount;
	++st.currentActivePins;
	if ( st.currentActivePins > st.peakActivePins ) {
		st.peakActivePins = st.currentActivePins;
	}
	return 1;
}

uint32_t Jobs_PinRelease( jobPin_t pin ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_PinRelease" );
		return 0u;
	}

	SchedulerState &st = State();
	PendingPinRelease pending[1];
	uint32_t pendingCount = 0u;
	uint32_t remaining = 0u;

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		PinRecord *rec = FindPinLocked( pin );
		if ( rec == nullptr ) {
			return 0u;
		}
		RecordPinDecreaseLocked( st, *rec, false, pending, pendingCount, 1u );
		remaining = rec->inUse ? rec->refCount : 0u;
	}

	InvokePendingPinReleases( pending, pendingCount );
	return remaining;
}

int Jobs_PinAcquireWorkerRef( jobPin_t pin ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	PinRecord *rec = FindPinLocked( pin );
	if ( rec == nullptr || rec->closing ) {
		return 0;
	}
	++rec->workerRefs;
	return 1;
}

int Jobs_PinReleaseWorkerRef( jobPin_t pin ) {
	SchedulerState &st = State();
	PendingPinRelease pending[1];
	uint32_t pendingCount = 0u;
	bool released = false;

	{
		std::lock_guard<std::mutex> lock( st.mutex );
		PinRecord *rec = FindPinLocked( pin );
		if ( rec == nullptr || rec->workerRefs == 0u ) {
			return 0;
		}
		--rec->workerRefs;
		released = true;
		if ( rec->refCount == 0u && rec->workerRefs == 0u ) {
			if ( Jobs_IsWorkerThread() ) {
				rec->closing = true;
				rec->pendingOwnerFinalize = true;
			} else {
				if ( rec->onZeroRefsFn != nullptr ) {
					pending[0].fn = rec->onZeroRefsFn;
					pending[0].ctx = rec->releaseCtx;
					pendingCount = 1u;
				}
				rec->inUse = false;
				rec->closing = false;
				rec->pendingOwnerFinalize = false;
				rec->scopeMask = JOB_SCOPE_MASK_NONE;
				rec->groupRefs = 0u;
				rec->onZeroRefsFn = nullptr;
				rec->releaseCtx = nullptr;
				rec->generation = NextGeneration( rec->generation );
			}
		}
		st.drainCv.notify_all();
	}

	if ( pendingCount > 0u ) {
		InvokePendingPinReleases( pending, pendingCount );
	}
	return released ? 1 : 0;
}

uint32_t Jobs_PinRefCount( jobPin_t pin ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	const PinRecord *rec = FindPinLocked( pin );
	return ( rec != nullptr ) ? rec->refCount : 0u;
}

uint32_t Jobs_PinWorkerRefCount( jobPin_t pin ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	const PinRecord *rec = FindPinLocked( pin );
	return ( rec != nullptr ) ? rec->workerRefs : 0u;
}

void Jobs_BeginCriticalPhase( void ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_BeginCriticalPhase" );
		return;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	++st.criticalPhaseDepth;
}

void Jobs_EndCriticalPhase( void ) {
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "Jobs_EndCriticalPhase" );
		return;
	}
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	if ( st.criticalPhaseDepth > 0u ) {
		--st.criticalPhaseDepth;
		if ( st.criticalPhaseDepth == 0u && st.activeWorkerCount > 0u ) {
			st.workAvailableCv.notify_all();
		}
	}
}

int Jobs_IsWorkerThread( void ) {
	return t_isWorkerThread ? 1 : 0;
}

int Jobs_InKernelContext( void ) {
	return ( t_isWorkerThread || t_inKernelContext ) ? 1 : 0;
}

void Jobs_AssertOwnerThread( const char *iface ) {
	if ( !Jobs_InKernelContext() ) {
		return;
	}

	SchedulerState &st = State();
	st.ownerGuardViolations.fetch_add( 1u, std::memory_order_relaxed );

	jobThreadViolationFn_t fn = nullptr;
	void *userData = nullptr;
	{
		std::lock_guard<std::mutex> lock( st.violationMutex );
		fn = st.violationFn;
		userData = st.violationUserData;
	}

	const char *label = ( iface != nullptr ) ? iface : "(unknown)";
	if ( fn != nullptr ) {
		try {
			fn( label, userData );
		} catch ( ... ) {
		}
		return;
	}

#ifndef NDEBUG
	std::fprintf( stderr, "fnTech3 jobs: forbidden call from job kernel/worker context: %s\n", label );
	std::fflush( stderr );
	assert( !"Jobs_AssertOwnerThread violated" );
#endif
}

void Jobs_SetThreadViolationHandler( jobThreadViolationFn_t fn, void *userData ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.violationMutex );
	st.violationFn = fn;
	st.violationUserData = userData;
}

void Jobs_GetStats( jobStats_t *outStats ) {
	if ( outStats == nullptr ) {
		return;
	}
	std::memset( outStats, 0, sizeof( *outStats ) );
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );

	outStats->requestedWorkers = st.config.requestedWorkers;
	outStats->detectedCpus = st.detectedCpus;
	outStats->activeWorkerPoolSize = st.initialized ? st.activeWorkerCount : 0u;
	outStats->maxGroups = st.activeMaxGroups;
	outStats->memoryBudgetBytes = st.config.memoryBudgetBytes;
	outStats->scratchBytesPerWorker = st.activeScratchBytes;

	outStats->currentQueueDepth = st.currentQueueDepth;
	outStats->currentActiveWorkers = st.currentActiveWorkers;
	outStats->currentReservedBytes = st.currentReservedBytes;
	outStats->currentActivePins = st.currentActivePins;

	outStats->peakQueueDepth = st.peakQueueDepth;
	outStats->peakActiveWorkers = st.peakActiveWorkers;
	outStats->peakReservedBytes = st.peakReservedBytes;
	outStats->peakActivePins = st.peakActivePins;

	outStats->submittedGroups = st.submittedGroups;
	outStats->completedGroups = st.completedGroups;
	outStats->failedGroups = st.failedGroups;
	outStats->cancelledGroups = st.cancelledGroups;
	outStats->rejectedSubmissions = st.rejectedSubmissions;
	outStats->inlineFallbackCount = st.inlineFallbackCount;
	outStats->chunksExecutedWorker = st.chunksExecutedWorker;
	outStats->chunksExecutedOwner = st.chunksExecutedOwner;
	outStats->chunksCancelled = st.chunksCancelled;
	outStats->wakeupsIssued = st.wakeupsIssued;
	outStats->ownerGuardViolations = st.ownerGuardViolations.load( std::memory_order_relaxed );

	outStats->initFallbackReason = st.initFallbackReason;
	outStats->lastFallbackReason = st.lastFallbackReason;

	outStats->totalDispatchNs = st.totalDispatchNs;
	outStats->maxDispatchNs = st.maxDispatchNs;
	outStats->totalWakeLatencyNs = st.totalWakeLatencyNs;
	outStats->maxWakeLatencyNs = st.maxWakeLatencyNs;
	outStats->wakeLatencySamples = st.wakeLatencySamples;
	outStats->totalJoinWaitNs = st.totalJoinWaitNs;
	outStats->maxJoinWaitNs = st.maxJoinWaitNs;
	outStats->joinWaitSamples = st.joinWaitSamples;
}

void Jobs_ResetStats( void ) {
	SchedulerState &st = State();
	std::lock_guard<std::mutex> lock( st.mutex );
	st.peakQueueDepth = st.currentQueueDepth;
	st.peakActiveWorkers = st.currentActiveWorkers;
	st.peakReservedBytes = st.currentReservedBytes;
	st.peakActivePins = st.currentActivePins;
	st.submittedGroups = 0u;
	st.completedGroups = 0u;
	st.failedGroups = 0u;
	st.cancelledGroups = 0u;
	st.rejectedSubmissions = 0u;
	st.inlineFallbackCount = 0u;
	st.chunksExecutedWorker = 0u;
	st.chunksExecutedOwner = 0u;
	st.chunksCancelled = 0u;
	st.wakeupsIssued = 0u;
	st.ownerGuardViolations.store( 0u, std::memory_order_relaxed );
	st.lastFallbackReason = JOB_FALLBACK_NONE;
	st.totalDispatchNs = 0u;
	st.maxDispatchNs = 0u;
	st.totalWakeLatencyNs = 0u;
	st.maxWakeLatencyNs = 0u;
	st.wakeLatencySamples = 0u;
	st.totalJoinWaitNs = 0u;
	st.maxJoinWaitNs = 0u;
	st.joinWaitSamples = 0u;
}

const char *Jobs_RejectReasonName( jobRejectReason_t reason ) {
	switch ( reason ) {
	case JOB_REJECT_NONE:              return "none";
	case JOB_REJECT_NOT_INITIALIZED:   return "not_initialized";
	case JOB_REJECT_INVALID_ARGUMENT:  return "invalid_argument";
	case JOB_REJECT_SCOPE_CLOSED:      return "scope_closed";
	case JOB_REJECT_INVALID_PIN:       return "invalid_pin";
	case JOB_REJECT_PIN_CLOSING:       return "pin_closing";
	case JOB_REJECT_OVERFLOW:          return "overflow";
	case JOB_REJECT_MEMORY_BUDGET:     return "memory_budget";
	case JOB_REJECT_SCRATCH_TOO_SMALL: return "scratch_too_small";
	case JOB_REJECT_QUEUE_FULL:        return "queue_full";
	case JOB_REJECT_WORKER_THREAD:     return "worker_thread";
	default:                           return "unknown";
	}
}

const char *Jobs_FallbackReasonName( jobFallbackReason_t reason ) {
	switch ( reason ) {
	case JOB_FALLBACK_NONE:                return "none";
	case JOB_FALLBACK_ZERO_WORKERS:        return "zero_workers";
	case JOB_FALLBACK_NOT_INITIALIZED:     return "not_initialized";
	case JOB_FALLBACK_ALLOC_FAILED:        return "alloc_failed";
	case JOB_FALLBACK_THREAD_CREATE_FAILED:return "thread_create_failed";
	case JOB_FALLBACK_QUEUE_FULL:          return "queue_full";
	case JOB_FALLBACK_MEMORY_BUDGET:       return "memory_budget";
	case JOB_FALLBACK_SCRATCH_TOO_SMALL:   return "scratch_too_small";
	case JOB_FALLBACK_SMALL_RANGE:         return "small_range";
	default:                               return "unknown";
	}
}

const char *Jobs_GroupStateName( jobGroupState_t state ) {
	switch ( state ) {
	case JOB_GROUP_INVALID_HANDLE: return "invalid_handle";
	case JOB_GROUP_PENDING:        return "pending";
	case JOB_GROUP_COMPLETED:      return "completed";
	case JOB_GROUP_FAILED:         return "failed";
	case JOB_GROUP_CANCELLED:      return "cancelled";
	default:                       return "unknown";
	}
}

const char *Jobs_ScopeName( jobScopeId_t id ) {
	switch ( id ) {
	case JOB_SCOPE_MAP:        return "map";
	case JOB_SCOPE_FS:         return "fs";
	case JOB_SCOPE_RENDERER:   return "renderer";
	case JOB_SCOPE_SOUND:      return "sound";
	case JOB_SCOPE_CONNECTION: return "connection";
	default:                   return "unknown";
	}
}

uint64_t Jobs_MonotonicTimeNs( void ) {
	return NowMonotonicNs();
}

} // extern "C"
