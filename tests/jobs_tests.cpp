/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/* Comprehensive C++17 unit, concurrency, failure-injection, watchdog, and
 * overhead microbenchmark suite for JOB-02 (bounded range executor). */

#include "jobs.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined( _WIN32 )
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#endif

extern "C" {
int Jobs_TestCCallerInterop( uint32_t count, uint32_t grain, uint32_t seed );
void JobsTest_BeginGlobalNewTracking( void );
void JobsTest_EndGlobalNewTracking( void );
uint64_t JobsTest_GetGlobalNewCount( void );
}

namespace {

/* =========================================================================
 * Scoped global operator new counter (implemented in jobs_alloc_counter.cpp).
 * ========================================================================= */

struct ScopedGlobalNewGuard {
	ScopedGlobalNewGuard() {
		JobsTest_BeginGlobalNewTracking();
	}
	~ScopedGlobalNewGuard() {
		JobsTest_EndGlobalNewTracking();
	}
	uint64_t count() const {
		return JobsTest_GetGlobalNewCount();
	}
};

/* =========================================================================
 * Test watchdog (aborts immediately with diagnostics if any test hangs).
 * ========================================================================= */

class TestWatchdog {
public:
	explicit TestWatchdog( int timeoutSeconds ) : timeoutSec_( timeoutSeconds ) {
		thread_ = std::thread( [this]() {
			std::unique_lock<std::mutex> lock( mutex_ );
			if ( !cv_.wait_for( lock, std::chrono::seconds( timeoutSec_ ), [this]() { return done_; } ) ) {
				std::fprintf( stderr,
				              "FATAL: fntech3_jobs_tests watchdog expired after %d seconds (possible deadlock/hang)!\n",
				              timeoutSec_ );
				std::fflush( stderr );
				std::abort();
			}
		} );
	}
	~TestWatchdog() {
		{
			std::lock_guard<std::mutex> lock( mutex_ );
			done_ = true;
		}
		cv_.notify_all();
		if ( thread_.joinable() ) {
			thread_.join();
		}
	}

private:
	int timeoutSec_;
	std::mutex mutex_;
	std::condition_variable cv_;
	bool done_ = false;
	std::thread thread_;
};

/* =========================================================================
 * Custom aligned allocator with failure injection and leak tracking.
 * ========================================================================= */

struct TrackingAllocator {
	std::atomic<uint64_t> allocCalls{ 0u };
	std::atomic<uint64_t> freeCalls{ 0u };
	std::atomic<int64_t> liveBlocks{ 0 };
	std::atomic<uint64_t> liveBytes{ 0u };
	std::atomic<uint64_t> failOnCall{ 0u }; /* 1-based call index to fail; 0 = disabled */

	struct Header {
		void *raw;
		size_t bytes;
	};

	static void *Alloc( size_t bytes, size_t alignment, void *userData ) {
		auto *self = static_cast<TrackingAllocator *>( userData );
		const uint64_t callIndex = self->allocCalls.fetch_add( 1u, std::memory_order_acq_rel ) + 1u;
		const uint64_t failTarget = self->failOnCall.load( std::memory_order_acquire );
		if ( failTarget != 0u && callIndex == failTarget ) {
			return nullptr;
		}
		const size_t align = ( alignment < sizeof( void * ) ) ? sizeof( void * ) : alignment;
		const size_t total = bytes + align + sizeof( Header );
		void *raw = std::malloc( total );
		if ( raw == nullptr ) {
			return nullptr;
		}
		const uintptr_t addr = reinterpret_cast<uintptr_t>( raw ) + sizeof( Header );
		const uintptr_t aligned = ( addr + ( align - 1u ) ) & ~static_cast<uintptr_t>( align - 1u );
		auto *hdr = reinterpret_cast<Header *>( aligned - sizeof( Header ) );
		hdr->raw = raw;
		hdr->bytes = bytes;
		self->liveBlocks.fetch_add( 1, std::memory_order_acq_rel );
		self->liveBytes.fetch_add( bytes, std::memory_order_acq_rel );
		return reinterpret_cast<void *>( aligned );
	}

	static void Free( void *ptr, void *userData ) {
		if ( ptr == nullptr ) {
			return;
		}
		auto *self = static_cast<TrackingAllocator *>( userData );
		auto *hdr = reinterpret_cast<Header *>( reinterpret_cast<uintptr_t>( ptr ) - sizeof( Header ) );
		const size_t bytes = hdr->bytes;
		std::free( hdr->raw );
		self->freeCalls.fetch_add( 1u, std::memory_order_acq_rel );
		self->liveBlocks.fetch_sub( 1, std::memory_order_acq_rel );
		self->liveBytes.fetch_sub( bytes, std::memory_order_acq_rel );
	}

	jobAllocator_t Bind() {
		jobAllocator_t a = {};
		a.allocFn = &TrackingAllocator::Alloc;
		a.freeFn = &TrackingAllocator::Free;
		a.userData = this;
		return a;
	}
};

static uint64_t ProcessCpuTimeUs() {
#if defined( _WIN32 )
	FILETIME creation = {}, exitTime = {}, kernel = {}, user = {};
	if ( GetProcessTimes( GetCurrentProcess(), &creation, &exitTime, &kernel, &user ) == 0 ) {
		return 0u;
	}
	ULARGE_INTEGER k = {}, u = {};
	k.LowPart = kernel.dwLowDateTime;
	k.HighPart = kernel.dwHighDateTime;
	u.LowPart = user.dwLowDateTime;
	u.HighPart = user.dwHighDateTime;
	return ( k.QuadPart + u.QuadPart ) / 10u; /* 100ns ticks -> us */
#else
	struct rusage ru = {};
	if ( getrusage( RUSAGE_SELF, &ru ) != 0 ) {
		return 0u;
	}
	const uint64_t userUs = static_cast<uint64_t>( ru.ru_utime.tv_sec ) * 1000000ULL +
	                        static_cast<uint64_t>( ru.ru_utime.tv_usec );
	const uint64_t sysUs = static_cast<uint64_t>( ru.ru_stime.tv_sec ) * 1000000ULL +
	                       static_cast<uint64_t>( ru.ru_stime.tv_usec );
	return userUs + sysUs;
#endif
}

/* =========================================================================
 * 1. Sizing policy & checked arithmetic
 * ========================================================================= */

static void TestSizingAndCheckedArithmetic() {
	size_t out = 0u;
	assert( Jobs_CheckedAddSize( 0u, 0u, &out ) == 1 && out == 0u );
	assert( Jobs_CheckedAddSize( SIZE_MAX, 0u, &out ) == 1 && out == SIZE_MAX );
	assert( Jobs_CheckedAddSize( SIZE_MAX, 1u, &out ) == 0 );
	assert( Jobs_CheckedAddSize( SIZE_MAX / 2u + 1u, SIZE_MAX / 2u + 1u, &out ) == 0 );

	assert( Jobs_CheckedMulSize( 0u, SIZE_MAX, &out ) == 1 && out == 0u );
	assert( Jobs_CheckedMulSize( SIZE_MAX, 0u, &out ) == 1 && out == 0u );
	assert( Jobs_CheckedMulSize( SIZE_MAX, 1u, &out ) == 1 && out == SIZE_MAX );
	assert( Jobs_CheckedMulSize( SIZE_MAX / 2u + 1u, 2u, &out ) == 0 );
	if constexpr ( sizeof( size_t ) == 4u ) {
		assert( Jobs_CheckedMulSize( 65536u, 65536u, &out ) == 0 );
	}

	/* com_jobWorkers sizing policy:
	 *   0  -> 0
	 *  -1  -> min(4, max(0, availableCpus - 1)); unknown (0) -> 0
	 *  >0  -> clamped to hardMaxWorkers and memory budget. */
	assert( Jobs_ResolveWorkerCount( 0, 16u, 16u, 64u << 20, 1u << 20 ) == 0u );
	assert( Jobs_ResolveWorkerCount( -1, 0u, 16u, 64u << 20, 1u << 20 ) == 0u );
	assert( Jobs_ResolveWorkerCount( -1, 1u, 16u, 64u << 20, 1u << 20 ) == 0u );
	assert( Jobs_ResolveWorkerCount( -1, 2u, 16u, 64u << 20, 1u << 20 ) == 1u );
	assert( Jobs_ResolveWorkerCount( -1, 3u, 16u, 64u << 20, 1u << 20 ) == 2u );
	assert( Jobs_ResolveWorkerCount( -1, 5u, 16u, 64u << 20, 1u << 20 ) == 4u );
	assert( Jobs_ResolveWorkerCount( -1, 32u, 16u, 64u << 20, 1u << 20 ) == 4u );
	assert( Jobs_ResolveWorkerCount( 100, 32u, 16u, 64u << 20, 1u << 20 ) == 16u );
	assert( Jobs_ResolveWorkerCount( 100, 32u, 8u, 64u << 20, 1u << 20 ) == 8u );
	assert( Jobs_ResolveWorkerCount( 8, 32u, 16u, 3u << 20, 1u << 20 ) == 3u );
	assert( Jobs_ResolveWorkerCount( 4, 32u, 16u, 512u << 10, 1u << 20 ) == 0u );

	const uint32_t detected = Jobs_DetectAvailableCpus();
	assert( detected <= 1024u );
}

/* =========================================================================
 * 2. Worker sweep across empty, odd, tiny, large, and skewed ranges
 * ========================================================================= */

struct SweepPayload {
	std::atomic<uint32_t> *hits;
	bool skewed;
};

static uint32_t ComputeDeterministicValue( uint32_t inputVal, uint32_t idx ) {
	uint32_t x = inputVal ^ ( idx * 2654435761u );
	x ^= x >> 16;
	x *= 0x7FEB352Du;
	x ^= x >> 15;
	x *= 0x846CA68Bu;
	x ^= x >> 16;
	return x;
}

static jobStatus_t SweepKernel( jobRangeContext_t *ctx ) {
	const auto *in = static_cast<const uint32_t *>( ctx->input );
	auto *out = static_cast<uint32_t *>( ctx->output );
	const auto *payload = static_cast<const SweepPayload *>( ctx->userContext );

	assert( Jobs_InKernelContext() == 1 );
	assert( ctx->begin < ctx->end );
	assert( ctx->end <= ctx->totalCount );
	assert( ctx->scratch != nullptr && ctx->scratchBytes >= 256u );

	/* Private per-worker scratch integrity check. */
	auto *scratch = static_cast<uint32_t *>( ctx->scratch );
	const uint32_t tag = ( ctx->workerIndex << 20 ) ^ ctx->chunkIndex ^ 0x5A3C96E1u;
	for ( uint32_t s = 0u; s < 64u; ++s ) {
		scratch[s] = tag + s;
	}

	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		uint32_t v = ComputeDeterministicValue( in[i], i );
		if ( payload->skewed && i < ( ctx->totalCount / 8u ) ) {
			/* Early indices intentionally perform heavier work. */
			for ( uint32_t k = 0u; k < 24u; ++k ) {
				v = ComputeDeterministicValue( v, i + k );
			}
		}
		out[i] = v;
		payload->hits[i].fetch_add( 1u, std::memory_order_relaxed );
	}

	for ( uint32_t s = 0u; s < 64u; ++s ) {
		assert( scratch[s] == tag + s );
	}
	return JOB_STATUS_OK;
}

static void TestWorkerSweepAndParity() {
	struct RangeCase {
		uint32_t count;
		uint32_t grain;
		bool skewed;
	};
	const RangeCase cases[] = {
		{ 0u, 0u, false },
		{ 1u, 0u, false },
		{ 1u, 1u, false },
		{ 3u, 1u, false },
		{ 7u, 2u, false },
		{ 13u, 0u, false },
		{ 997u, 19u, false },
		{ 4099u, 37u, true },
		{ 32768u, 0u, false },
		{ 16384u, 257u, true },
	};

	/* Precompute serial reference outputs for every case. */
	std::vector<std::vector<uint32_t>> inputs( sizeof( cases ) / sizeof( cases[0] ) );
	std::vector<std::vector<uint32_t>> expected( sizeof( cases ) / sizeof( cases[0] ) );
	for ( size_t c = 0u; c < inputs.size(); ++c ) {
		const uint32_t n = cases[c].count;
		inputs[c].resize( n );
		expected[c].resize( n );
		for ( uint32_t i = 0u; i < n; ++i ) {
			inputs[c][i] = i * 31u + 17u;
			uint32_t v = ComputeDeterministicValue( inputs[c][i], i );
			if ( cases[c].skewed && i < ( n / 8u ) ) {
				for ( uint32_t k = 0u; k < 24u; ++k ) {
					v = ComputeDeterministicValue( v, i + k );
				}
			}
			expected[c][i] = v;
		}
	}

	const uint32_t workerCounts[] = { 0u, 1u, 2u, 4u, JOB_HARD_MAX_WORKERS };
	for ( uint32_t workers : workerCounts ) {
		TrackingAllocator alloc;
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = static_cast<int32_t>( workers );
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
		cfg.memoryBudgetBytes = 64u * 1024u * 1024u;
		cfg.perWorkerStackBudgetBytes = 1024u * 1024u;
		cfg.scratchBytesPerWorker = 4096u;
		cfg.allocator = alloc.Bind();

		assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
		assert( Jobs_WorkerCount() == workers );
		if ( workers == 0u ) {
			assert( alloc.allocCalls.load() == 0u );
		}

		/* Mixed C caller interop on every worker count! */
		assert( Jobs_TestCCallerInterop( 0u, 0u, 0x1111u ) == 0 );
		assert( Jobs_TestCCallerInterop( 257u, 17u, 0xDEADBEEFu ) == 0 );

		for ( size_t c = 0u; c < inputs.size(); ++c ) {
			const uint32_t n = cases[c].count;
			std::vector<uint32_t> out( n, 0u );
			std::vector<std::atomic<uint32_t>> hits( n );
			for ( uint32_t i = 0u; i < n; ++i ) {
				hits[i].store( 0u, std::memory_order_relaxed );
			}
			SweepPayload payload = { n > 0u ? hits.data() : nullptr, cases[c].skewed };

			jobRangeDesc_t desc;
			Jobs_DefaultRangeDesc( &desc );
			desc.scopeMask = JOB_SCOPE_MASK_MAP;
			desc.priority = JOB_PRIORITY_FOREGROUND;
			desc.count = n;
			desc.grain = cases[c].grain;
			desc.fn = ( n > 0u ) ? SweepKernel : nullptr;
			desc.input = n > 0u ? inputs[c].data() : nullptr;
			desc.inputBytes = n * sizeof( uint32_t );
			desc.output = n > 0u ? out.data() : nullptr;
			desc.outputBytes = n * sizeof( uint32_t );
			desc.userContext = &payload;
			desc.minScratchBytes = 256u;

			jobRejectReason_t reject = JOB_REJECT_NONE;
			jobGroup_t g = Jobs_SubmitRange( &desc, &reject );
			assert( Jobs_GroupIsValid( g ) == 1 );
			assert( reject == JOB_REJECT_NONE );

			jobGroupResult_t res = {};
			assert( Jobs_Wait( g, &res ) == JOB_GROUP_COMPLETED );
			assert( res.status == JOB_STATUS_OK );
			assert( res.canPublish == 1 );
			assert( res.executedChunks == res.totalChunks );
			assert( res.cancelledChunks == 0u );
			assert( Jobs_Release( g ) == 1 );

			for ( uint32_t i = 0u; i < n; ++i ) {
				assert( hits[i].load( std::memory_order_relaxed ) == 1u );
				assert( out[i] == expected[c][i] );
			}
		}

		Jobs_Shutdown();
		assert( alloc.liveBlocks.load() == 0 );
		assert( alloc.liveBytes.load() == 0u );
	}
}

/* =========================================================================
 * 3. Deliberately reversed completion order, first-error determinism, exceptions
 * ========================================================================= */

struct ReverseOrderState {
	std::mutex mutex;
	std::condition_variable cv;
	uint32_t totalChunks = 0u;
	uint32_t nextAllowedToComplete = 0u; /* Starts at totalChunks - 1, counts down to 0 */
	bool injectErrors = false;
};

static jobStatus_t ReversedCompletionKernel( jobRangeContext_t *ctx ) {
	const auto *in = static_cast<const uint32_t *>( ctx->input );
	auto *out = static_cast<uint32_t *>( ctx->output );
	auto *state = static_cast<ReverseOrderState *>( ctx->userContext );

	/* Force chunks to finish strictly in reverse order: chunk N-1, N-2, ..., 0. */
	{
		std::unique_lock<std::mutex> lock( state->mutex );
		state->cv.wait( lock, [&]() {
			return state->nextAllowedToComplete == ctx->chunkIndex;
		} );
	}

	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		out[i] = ComputeDeterministicValue( in[i], i );
	}

	jobStatus_t status = JOB_STATUS_OK;
	if ( state->injectErrors ) {
		if ( ctx->chunkIndex == 3u ) {
			ctx->failedIndex = ctx->begin + 2u;
			ctx->errorCode = 300;
			status = JOB_STATUS_IO_ERROR;
		} else if ( ctx->chunkIndex == 1u ) {
			ctx->failedIndex = ctx->begin + 5u;
			ctx->errorCode = 100;
			status = JOB_STATUS_CORRUPT_DATA;
		} else if ( ctx->chunkIndex == 2u ) {
			ctx->failedIndex = ctx->begin + 1u;
			ctx->errorCode = 200;
			status = JOB_STATUS_FAILED;
		}
	}

	{
		std::lock_guard<std::mutex> lock( state->mutex );
		if ( state->nextAllowedToComplete > 0u ) {
			--state->nextAllowedToComplete;
		}
	}
	state->cv.notify_all();
	return status;
}

static jobStatus_t ThrowingKernel( jobRangeContext_t *ctx ) {
	if ( ctx->chunkIndex == 2u ) {
		throw std::runtime_error( "simulated worker exception" );
	}
	return JOB_STATUS_OK;
}

static void TestReversedCompletionAndFirstFailure() {
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 4;
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

	const uint32_t n = 64u;
	const uint32_t grain = 16u; /* 4 chunks -> matches 4 workers so all enter concurrently */
	std::vector<uint32_t> input( n );
	std::vector<uint32_t> output( n, 0u );
	for ( uint32_t i = 0u; i < n; ++i ) {
		input[i] = i * 11u + 3u;
	}

	/* Case A: Reversed completion, no errors -> byte-identical output. */
	{
		ReverseOrderState state;
		state.totalChunks = 4u;
		state.nextAllowedToComplete = 3u;
		state.injectErrors = false;

		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = n;
		desc.grain = grain;
		desc.fn = ReversedCompletionKernel;
		desc.input = input.data();
		desc.output = output.data();
		desc.userContext = &state;

		jobGroup_t g = Jobs_SubmitRange( &desc, nullptr );
		assert( Jobs_GroupIsValid( g ) == 1 );
		jobGroupResult_t res = {};
		assert( Jobs_Wait( g, &res ) == JOB_GROUP_COMPLETED );
		assert( res.canPublish == 1 );
		assert( Jobs_Release( g ) == 1 );

		for ( uint32_t i = 0u; i < n; ++i ) {
			assert( output[i] == ComputeDeterministicValue( input[i], i ) );
		}
	}

	/* Case B: Reversed completion with errors in chunks 3, 2, 1 (3 fails first, 1 fails last).
	 * Must deterministically select chunk 1 (lowest serial item index = 16 + 5 = 21). */
	{
		ReverseOrderState state;
		state.totalChunks = 4u;
		state.nextAllowedToComplete = 3u;
		state.injectErrors = true;

		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = n;
		desc.grain = grain;
		desc.fn = ReversedCompletionKernel;
		desc.input = input.data();
		desc.output = output.data();
		desc.userContext = &state;

		jobGroup_t g = Jobs_SubmitRange( &desc, nullptr );
		assert( Jobs_GroupIsValid( g ) == 1 );
		jobGroupResult_t res = {};
		assert( Jobs_Wait( g, &res ) == JOB_GROUP_FAILED );
		assert( res.status == JOB_STATUS_CORRUPT_DATA );
		assert( res.errorCode == 100 );
		assert( res.failedChunk == 1u );
		assert( res.failedIndex == 21u );
		assert( res.failedChunks == 3u );
		assert( res.canPublish == 0 );
		assert( Jobs_GroupCanPublish( g ) == 0 );
		assert( Jobs_Release( g ) == 1 );
	}

	/* Case C: C++ exception thrown inside worker callback is caught safely. */
	{
		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = 40u;
		desc.grain = 10u;
		desc.fn = ThrowingKernel;

		jobGroupResult_t res = {};
		assert( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_EXCEPTION );
		assert( res.state == JOB_GROUP_FAILED );
		assert( res.failedChunk == 2u );
		assert( res.failedIndex == 20u );
	}

	Jobs_Shutdown();
}

/* =========================================================================
 * 4. Zero allocations per chunk (and per group) after warm-up
 * ========================================================================= */

static jobStatus_t NoAllocKernel( jobRangeContext_t *ctx ) {
	auto *out = static_cast<uint32_t *>( ctx->output );
	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		out[i] = i ^ 0x55AA33CCu;
	}
	return JOB_STATUS_OK;
}

static void TestZeroAllocationsAfterWarmup() {
	TrackingAllocator alloc;
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 4;
	cfg.maxGroups = 32u;
	cfg.allocator = alloc.Bind();

	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
	assert( Jobs_WorkerCount() == 4u );

	std::vector<uint32_t> out( 2048u, 0u );

	/* Warm-up batch */
	jobRangeDesc_t desc;
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.count = 2048u;
	desc.grain = 64u;
	desc.fn = NoAllocKernel;
	desc.output = out.data();
	desc.outputBytes = out.size() * sizeof( uint32_t );
	assert( Jobs_RunRangeSync( &desc, nullptr, nullptr ) == JOB_STATUS_OK );

	const uint64_t customAllocsBefore = alloc.allocCalls.load();
	const uint64_t customFreesBefore = alloc.freeCalls.load();

	{
		ScopedGlobalNewGuard globalNewGuard;
		for ( int iter = 0; iter < 150; ++iter ) {
			jobGroup_t g = Jobs_SubmitRange( &desc, nullptr );
			assert( Jobs_GroupIsValid( g ) == 1 );
			jobGroupResult_t res = {};
			assert( Jobs_Wait( g, &res ) == JOB_GROUP_COMPLETED );
			assert( res.executedChunks == 32u );
			assert( Jobs_Release( g ) == 1 );
		}
		assert( globalNewGuard.count() == 0u );
	}

	assert( alloc.allocCalls.load() == customAllocsBefore );
	assert( alloc.freeCalls.load() == customFreesBefore );

	Jobs_Shutdown();
	assert( alloc.liveBlocks.load() == 0 );
	assert( alloc.liveBytes.load() == 0u );
}

/* =========================================================================
 * 5. 1-slot queue saturation, stale handle recycling, and serial fallback
 * ========================================================================= */

struct GateContext {
	std::mutex mutex;
	std::condition_variable cv;
	bool entered = false;
	bool release = false;
};

static jobStatus_t GateKernel( jobRangeContext_t *ctx ) {
	auto *gate = static_cast<GateContext *>( ctx->userContext );
	std::unique_lock<std::mutex> lock( gate->mutex );
	gate->entered = true;
	gate->cv.notify_all();
	gate->cv.wait( lock, [&]() { return gate->release; } );
	return JOB_STATUS_OK;
}

static void TestOneSlotSaturationAndStaleHandles() {
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	cfg.maxGroups = 1u;
	cfg.reservedForegroundGroups = 0u;
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

	GateContext gate;
	jobRangeDesc_t desc;
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP;
	desc.priority = JOB_PRIORITY_LOAD;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = 1u;
	desc.grain = 1u;
	desc.fn = GateKernel;
	desc.userContext = &gate;

	jobRejectReason_t reject = JOB_REJECT_NONE;
	jobGroup_t g1 = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( g1 ) == 1 );
	assert( reject == JOB_REJECT_NONE );

	/* Wait until worker is inside g1, occupying the sole slot. */
	{
		std::unique_lock<std::mutex> lock( gate.mutex );
		gate.cv.wait( lock, [&]() { return gate.entered; } );
	}

	/* Second submit MUST be rejected cleanly with JOB_REJECT_QUEUE_FULL. */
	jobGroup_t rejectedGroup = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( rejectedGroup ) == 0 );
	assert( reject == JOB_REJECT_QUEUE_FULL );

	/* Synchronous range execution falls back serially inline when queue is full! */
	uint32_t outBuf[32] = {};
	jobRangeDesc_t fallbackDesc;
	Jobs_DefaultRangeDesc( &fallbackDesc );
	fallbackDesc.scopeMask = JOB_SCOPE_MASK_MAP;
	fallbackDesc.priority = JOB_PRIORITY_LOAD;
	fallbackDesc.count = 32u;
	fallbackDesc.grain = 8u;
	fallbackDesc.fn = NoAllocKernel;
	fallbackDesc.output = outBuf;
	fallbackDesc.outputBytes = sizeof( outBuf );
	jobGroupResult_t fallbackRes = {};
	assert( Jobs_RunRangeSync( &fallbackDesc, &fallbackRes, &reject ) == JOB_STATUS_OK );
	assert( fallbackRes.ranInline == 1 );
	for ( uint32_t i = 0u; i < 32u; ++i ) {
		assert( outBuf[i] == ( i ^ 0x55AA33CCu ) );
	}
	jobStats_t stats = {};
	Jobs_GetStats( &stats );
	assert( stats.inlineFallbackCount >= 1u );
	assert( stats.lastFallbackReason == JOB_FALLBACK_QUEUE_FULL );

	/* Release g1, recycle slot 0 with g2, and verify stale handle g1 cannot touch g2! */
	{
		std::lock_guard<std::mutex> lock( gate.mutex );
		gate.release = true;
	}
	gate.cv.notify_all();
	assert( Jobs_Wait( g1, nullptr ) == JOB_GROUP_COMPLETED );
	assert( Jobs_Release( g1 ) == 1 );
	assert( Jobs_Release( g1 ) == 0 ); /* Double release is a safe no-op */

	GateContext gate2;
	desc.userContext = &gate2;
	jobGroup_t g2 = Jobs_SubmitRange( &desc, &reject );
	assert( Jobs_GroupIsValid( g2 ) == 1 );
	assert( g2.index == g1.index );
	assert( g2.generation != g1.generation );

	/* Stale handle operations must fail cleanly and NOT cancel/release g2. */
	assert( Jobs_Poll( g1, nullptr ) == JOB_GROUP_INVALID_HANDLE );
	assert( Jobs_Wait( g1, nullptr ) == JOB_GROUP_INVALID_HANDLE );
	assert( Jobs_CancelGroup( g1 ) == 0 );
	assert( Jobs_Release( g1 ) == 0 );
	assert( Jobs_GroupScopeValid( g1 ) == 0 );
	assert( Jobs_GroupCanPublish( g1 ) == 0 );

	{
		std::unique_lock<std::mutex> lock( gate2.mutex );
		gate2.cv.wait( lock, [&]() { return gate2.entered; } );
		gate2.release = true;
	}
	gate2.cv.notify_all();
	assert( Jobs_Wait( g2, nullptr ) == JOB_GROUP_COMPLETED );
	assert( Jobs_Release( g2 ) == 1 );

	Jobs_Shutdown();
}

/* =========================================================================
 * 6. Foreground slot/byte reservation, budget overflow, and backpressure
 * ========================================================================= */

static void TestForegroundReservationAndBudget() {
	/* First verify tiny memory budget clamps both explicit (>0) and auto (-1)
	 * worker requests down to inline fallback with JOB_FALLBACK_MEMORY_BUDGET. */
	{
		jobConfig_t tightCfg;
		Jobs_DefaultConfig( &tightCfg );
		tightCfg.requestedWorkers = 2;
		tightCfg.memoryBudgetBytes = 4096u; /* Smaller than 1 MiB default worker stack budget */
		assert( Jobs_Init( &tightCfg ) == JOB_INIT_FALLBACK_INLINE );
		assert( Jobs_WorkerCount() == 0u );
		jobStats_t tightStats = {};
		Jobs_GetStats( &tightStats );
		assert( tightStats.initFallbackReason == JOB_FALLBACK_MEMORY_BUDGET );
		Jobs_Shutdown();

		if ( Jobs_DetectAvailableCpus() > 1u ) {
			Jobs_DefaultConfig( &tightCfg );
			tightCfg.requestedWorkers = -1;
			tightCfg.memoryBudgetBytes = 4096u;
			assert( Jobs_Init( &tightCfg ) == JOB_INIT_FALLBACK_INLINE );
			assert( Jobs_WorkerCount() == 0u );
			Jobs_GetStats( &tightStats );
			assert( tightStats.initFallbackReason == JOB_FALLBACK_MEMORY_BUDGET );
			Jobs_Shutdown();
		}
	}

	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	cfg.maxGroups = 4u;
	cfg.reservedForegroundGroups = 2u; /* Non-FG limited to 2 slots */
	cfg.memoryBudgetBytes = 4096u;
	cfg.reservedForegroundBytes = 1024u; /* Non-FG limited to 3072 bytes */
	cfg.perWorkerStackBudgetBytes = 512u;
	cfg.scratchBytesPerWorker = 512u; /* 2 * 1024 <= 4096 -> 2 workers admitted */
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
	assert( Jobs_WorkerCount() == 2u );

	/* Single oversized asset rejected immediately. */
	jobRangeDesc_t bigDesc;
	Jobs_DefaultRangeDesc( &bigDesc );
	bigDesc.scopeMask = JOB_SCOPE_MASK_FS;
	bigDesc.priority = JOB_PRIORITY_FOREGROUND;
	bigDesc.count = 1u;
	bigDesc.extraBytes = 8192u;
	bigDesc.fn = NoAllocKernel;
	jobRejectReason_t reject = JOB_REJECT_NONE;
	assert( !Jobs_GroupIsValid( Jobs_SubmitRange( &bigDesc, &reject ) ) );
	assert( reject == JOB_REJECT_MEMORY_BUDGET );

	/* Fill 2 non-FG slots with 1024 bytes each (2048 total). */
	uint32_t out[4] = {};
	jobRangeDesc_t loadDesc;
	Jobs_DefaultRangeDesc( &loadDesc );
	loadDesc.scopeMask = JOB_SCOPE_MASK_MAP;
	loadDesc.priority = JOB_PRIORITY_LOAD;
	loadDesc.count = 4u;
	loadDesc.fn = NoAllocKernel;
	loadDesc.output = out;
	loadDesc.extraBytes = 1024u;

	jobGroup_t l1 = Jobs_SubmitRange( &loadDesc, &reject );
	jobGroup_t l2 = Jobs_SubmitRange( &loadDesc, &reject );
	assert( Jobs_GroupIsValid( l1 ) && Jobs_GroupIsValid( l2 ) );

	/* 3rd LOAD rejected due to foreground slot reservation. */
	assert( !Jobs_GroupIsValid( Jobs_SubmitRange( &loadDesc, &reject ) ) );
	assert( reject == JOB_REJECT_QUEUE_FULL );

	/* FOREGROUND STILL admitted into reserved slots & reserved bytes! */
	jobRangeDesc_t fgDesc = loadDesc;
	fgDesc.priority = JOB_PRIORITY_FOREGROUND;
	fgDesc.extraBytes = 2048u; /* 2048 + 2048 == 4096 exact budget! */
	jobGroup_t fg1 = Jobs_SubmitRange( &fgDesc, &reject );
	assert( Jobs_GroupIsValid( fg1 ) );
	assert( reject == JOB_REJECT_NONE );

	/* 1 more byte exceeds total memoryBudgetBytes even for FOREGROUND. */
	fgDesc.extraBytes = 1u;
	assert( !Jobs_GroupIsValid( Jobs_SubmitRange( &fgDesc, &reject ) ) );
	assert( reject == JOB_REJECT_MEMORY_BUDGET );

	Jobs_Wait( l1, nullptr );
	Jobs_Wait( l2, nullptr );
	Jobs_Wait( fg1, nullptr );
	Jobs_Release( l1 );
	Jobs_Release( l2 );
	Jobs_Release( fg1 );

	/* Test byte-reservation limit for LOAD (max 3072 bytes). */
	loadDesc.extraBytes = 3073u;
	assert( !Jobs_GroupIsValid( Jobs_SubmitRange( &loadDesc, &reject ) ) );
	assert( reject == JOB_REJECT_MEMORY_BUDGET );
	loadDesc.extraBytes = 3072u;
	jobGroup_t l3 = Jobs_SubmitRange( &loadDesc, &reject );
	assert( Jobs_GroupIsValid( l3 ) );
	Jobs_Wait( l3, nullptr );
	Jobs_Release( l3 );

	jobStats_t stats = {};
	Jobs_GetStats( &stats );
	assert( stats.currentQueueDepth == 0u );
	assert( stats.currentReservedBytes == 0u );
	assert( stats.peakReservedBytes == 4096u );

	Jobs_Shutdown();
}

/* =========================================================================
 * 7. Race last claim against cancellation & forced wakeups
 * ========================================================================= */

static jobStatus_t RaceCountKernel( jobRangeContext_t *ctx ) {
	auto *hits = static_cast<std::atomic<uint32_t> *>( ctx->userContext );
	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		hits[i].fetch_add( 1u, std::memory_order_relaxed );
	}
	return JOB_STATUS_OK;
}

static void TestCancellationRaceAndForcedWakeups() {
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 4;
	cfg.maxGroups = 16u;
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

	constexpr uint32_t kItems = 128u;
	std::vector<std::atomic<uint32_t>> hits( kItems );

	for ( int iter = 0; iter < 300; ++iter ) {
		for ( uint32_t i = 0u; i < kItems; ++i ) {
			hits[i].store( 0u, std::memory_order_relaxed );
		}

		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.priority = JOB_PRIORITY_LOAD;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = kItems;
		desc.grain = 1u; /* 128 fine chunks to maximize race surface on last claim */
		desc.fn = RaceCountKernel;
		desc.userContext = hits.data();

		jobGroup_t g = Jobs_SubmitRange( &desc, nullptr );
		assert( Jobs_GroupIsValid( g ) == 1 );

		/* Race cancellation from owner thread right as workers claim chunks! */
		if ( ( iter % 2 ) == 0 ) {
			Jobs_CancelGroup( g );
		} else {
			Jobs_Cancel( JOB_SCOPE_MASK_MAP );
			Jobs_Drain( JOB_SCOPE_MASK_MAP );
		}

		jobGroupResult_t res = {};
		const jobGroupState_t st = Jobs_Wait( g, &res );
		assert( st == JOB_GROUP_COMPLETED || st == JOB_GROUP_CANCELLED );
		assert( res.executedChunks + res.cancelledChunks == res.totalChunks );
		assert( Jobs_Release( g ) == 1 );

		if ( ( iter % 2 ) != 0 ) {
			assert( Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_MAP ) == 0u );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
		}

		uint32_t executedItems = 0u;
		for ( uint32_t i = 0u; i < kItems; ++i ) {
			const uint32_t h = hits[i].load( std::memory_order_relaxed );
			assert( h == 0u || h == 1u ); /* Exact-once or cancelled! */
			executedItems += h;
		}
		assert( executedItems == res.executedChunks );
	}

	/* Forced sleep-and-wake cycles: verify workers sleep cleanly and wake reliably. */
	Jobs_ResetStats();
	for ( int w = 0; w < 20; ++w ) {
		std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		hits[0].store( 0u, std::memory_order_relaxed );
		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = 1u;
		desc.grain = 1u;
		desc.fn = RaceCountKernel;
		desc.userContext = hits.data();
		assert( Jobs_RunRangeSync( &desc, nullptr, nullptr ) == JOB_STATUS_OK );
		assert( hits[0].load() == 1u );
	}
	jobStats_t stats = {};
	Jobs_GetStats( &stats );
	assert( stats.wakeupsIssued == 20u );
	assert( stats.wakeLatencySamples == 20u );
	assert( stats.currentQueueDepth == 0u );
	assert( stats.currentReservedBytes == 0u );

	Jobs_Shutdown();
}

/* =========================================================================
 * 8. Zero idle CPU polling verification
 * ========================================================================= */

static void TestZeroIdleCpuPolling() {
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 4;
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

	/* Let workers enter steady CV sleep first. */
	std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );

	const uint64_t cpuBeforeUs = ProcessCpuTimeUs();
	std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );
	const uint64_t cpuAfterUs = ProcessCpuTimeUs();
	const uint64_t deltaCpuUs = ( cpuAfterUs >= cpuBeforeUs ) ? ( cpuAfterUs - cpuBeforeUs ) : 0u;

	/* 4 spinning threads over 150ms would burn ~600,000 us of CPU time.
	 * Sleeping CV workers must burn virtually zero (< 30,000 us generous CI margin). */
	assert( deltaCpuUs < 30000u );

	Jobs_Shutdown();
}

/* =========================================================================
 * 9. Failure injection: fail every startup allocation & every thread creation
 * ========================================================================= */

static void TestStartupFailureInjection() {
	/* First discover exact startup allocation count for 4 workers. */
	uint64_t startupAllocs = 0u;
	{
		TrackingAllocator probe;
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.allocator = probe.Bind();
		assert( Jobs_Init( &cfg ) == JOB_INIT_OK );
		startupAllocs = probe.allocCalls.load();
		assert( startupAllocs >= 3u ); /* groups, scratch, workers */
		Jobs_Shutdown();
		assert( probe.liveBlocks.load() == 0 );
	}

	/* Fail each startup allocation 1..startupAllocs in turn. */
	for ( uint64_t failIdx = 1u; failIdx <= startupAllocs; ++failIdx ) {
		TrackingAllocator alloc;
		alloc.failOnCall.store( failIdx, std::memory_order_release );

		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.allocator = alloc.Bind();

		assert( Jobs_Init( &cfg ) == JOB_INIT_FALLBACK_INLINE );
		assert( Jobs_IsInitialized() == 1 );
		assert( Jobs_WorkerCount() == 0u );
		assert( alloc.liveBlocks.load() == 0 );
		assert( alloc.liveBytes.load() == 0u );

		jobStats_t stats = {};
		Jobs_GetStats( &stats );
		assert( stats.initFallbackReason == JOB_FALLBACK_ALLOC_FAILED );

		/* Same kernel must run cleanly inline after fallback! */
		uint32_t out[64] = {};
		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.count = 64u;
		desc.grain = 16u;
		desc.fn = NoAllocKernel;
		desc.output = out;
		jobGroupResult_t res = {};
		assert( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_OK );
		assert( res.ranInline == 1 );
		for ( uint32_t i = 0u; i < 64u; ++i ) {
			assert( out[i] == ( i ^ 0x55AA33CCu ) );
		}

		Jobs_Shutdown();
		Jobs_Shutdown(); /* Repeated shutdown safe */
		assert( alloc.liveBlocks.load() == 0 );
	}

	/* Fail each worker thread creation 0..3 in turn (joins already-started workers!). */
	for ( int32_t failThread = 0; failThread < 4; ++failThread ) {
		TrackingAllocator alloc;
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.allocator = alloc.Bind();
		cfg.failThreadCreateAtIndex = failThread;

		assert( Jobs_Init( &cfg ) == JOB_INIT_FALLBACK_INLINE );
		assert( Jobs_WorkerCount() == 0u );
		assert( alloc.liveBlocks.load() == 0 );
		assert( alloc.liveBytes.load() == 0u );

		jobStats_t stats = {};
		Jobs_GetStats( &stats );
		assert( stats.initFallbackReason == JOB_FALLBACK_THREAD_CREATE_FAILED );

		uint32_t out[32] = {};
		jobRangeDesc_t desc;
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.count = 32u;
		desc.grain = 8u;
		desc.fn = NoAllocKernel;
		desc.output = out;
		jobGroupResult_t res = {};
		assert( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_OK );
		assert( res.ranInline == 1 );
		for ( uint32_t i = 0u; i < 32u; ++i ) {
			assert( out[i] == ( i ^ 0x55AA33CCu ) );
		}

		Jobs_Shutdown();
		assert( alloc.liveBlocks.load() == 0 );
	}
}

/* =========================================================================
 * 10. Priority recheck, background cap, I/O cap, single-worker critical phase, aging
 * ========================================================================= */

struct ConcurrencyProbe {
	std::atomic<uint32_t> active{ 0u };
	std::atomic<uint32_t> peak{ 0u };
	int sleepMs = 4;
};

static jobStatus_t ConcurrencyProbeKernel( jobRangeContext_t *ctx ) {
	auto *probe = static_cast<ConcurrencyProbe *>( ctx->userContext );
	const uint32_t cur = probe->active.fetch_add( 1u, std::memory_order_acq_rel ) + 1u;
	uint32_t prev = probe->peak.load( std::memory_order_relaxed );
	while ( cur > prev && !probe->peak.compare_exchange_weak( prev, cur ) ) {
	}
	std::this_thread::sleep_for( std::chrono::milliseconds( probe->sleepMs ) );
	probe->active.fetch_sub( 1u, std::memory_order_acq_rel );
	return JOB_STATUS_OK;
}

struct OrderLog {
	std::mutex mutex;
	std::vector<int> tags;
};

struct OrderTag {
	OrderLog *log;
	int tag;
	int sleepMs;
};

static jobStatus_t OrderLogKernel( jobRangeContext_t *ctx ) {
	auto *t = static_cast<OrderTag *>( ctx->userContext );
	if ( t->sleepMs > 0 ) {
		std::this_thread::sleep_for( std::chrono::milliseconds( t->sleepMs ) );
	}
	std::lock_guard<std::mutex> lock( t->log->mutex );
	t->log->tags.push_back( t->tag );
	return JOB_STATUS_OK;
}

static void TestPriorityAndSchedulingPolicies() {
	/* A. Background active-chunk cap (cap=1 on 4 workers) and Blocking I/O cap (cap=1). */
	{
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.maxBackgroundActiveChunks = 1u;
		cfg.maxBlockingIoChunks = 1u;
		assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

		ConcurrencyProbe bgProbe;
		bgProbe.sleepMs = 4;
		jobRangeDesc_t bgDesc;
		Jobs_DefaultRangeDesc( &bgDesc );
		bgDesc.scopeMask = JOB_SCOPE_MASK_MAP;
		bgDesc.priority = JOB_PRIORITY_BACKGROUND;
		bgDesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		bgDesc.count = 6u;
		bgDesc.grain = 1u;
		bgDesc.fn = ConcurrencyProbeKernel;
		bgDesc.userContext = &bgProbe;
		assert( Jobs_RunRangeSync( &bgDesc, nullptr, nullptr ) == JOB_STATUS_OK );
		assert( bgProbe.peak.load() == 1u );

		ConcurrencyProbe ioProbe;
		ioProbe.sleepMs = 4;
		jobRangeDesc_t ioDesc;
		Jobs_DefaultRangeDesc( &ioDesc );
		ioDesc.scopeMask = JOB_SCOPE_MASK_FS;
		ioDesc.priority = JOB_PRIORITY_LOAD;
		ioDesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE | JOB_FLAG_BLOCKING_IO;
		ioDesc.count = 5u;
		ioDesc.grain = 1u;
		ioDesc.fn = ConcurrencyProbeKernel;
		ioDesc.userContext = &ioProbe;
		assert( Jobs_RunRangeSync( &ioDesc, nullptr, nullptr ) == JOB_STATUS_OK );
		assert( ioProbe.peak.load() == 1u );

		Jobs_Shutdown();
	}

	/* B. Priority recheck at chunk boundary + single-worker critical phase deferral + aging. */
	{
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 1;
		cfg.agingWaitThresholdMs = 20u;
		assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

		/* Block worker 0 with a gate while we queue LOAD and FOREGROUND. */
		GateContext gate;
		jobRangeDesc_t gateDesc;
		Jobs_DefaultRangeDesc( &gateDesc );
		gateDesc.scopeMask = JOB_SCOPE_MASK_MAP;
		gateDesc.priority = JOB_PRIORITY_LOAD;
		gateDesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		gateDesc.count = 1u;
		gateDesc.grain = 1u;
		gateDesc.fn = GateKernel;
		gateDesc.userContext = &gate;
		jobGroup_t gGate = Jobs_SubmitRange( &gateDesc, nullptr );
		{
			std::unique_lock<std::mutex> lock( gate.mutex );
			gate.cv.wait( lock, [&]() { return gate.entered; } );
		}

		OrderLog log;
		OrderTag loadTag = { &log, 1, 0 };
		OrderTag fgTag = { &log, 2, 0 };

		jobRangeDesc_t loadDesc;
		Jobs_DefaultRangeDesc( &loadDesc );
		loadDesc.scopeMask = JOB_SCOPE_MASK_MAP;
		loadDesc.priority = JOB_PRIORITY_LOAD;
		loadDesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		loadDesc.count = 1u;
		loadDesc.grain = 1u;
		loadDesc.fn = OrderLogKernel;
		loadDesc.userContext = &loadTag;

		jobRangeDesc_t fgDesc = loadDesc;
		fgDesc.priority = JOB_PRIORITY_FOREGROUND;
		fgDesc.userContext = &fgTag;

		/* Enqueue LOAD first, then FOREGROUND. */
		jobGroup_t gLoad = Jobs_SubmitRange( &loadDesc, nullptr );
		jobGroup_t gFg = Jobs_SubmitRange( &fgDesc, nullptr );

		{
			std::lock_guard<std::mutex> lock( gate.mutex );
			gate.release = true;
		}
		gate.cv.notify_all();

		Jobs_Wait( gGate, nullptr );
		Jobs_Wait( gFg, nullptr );
		Jobs_Wait( gLoad, nullptr );
		Jobs_Release( gGate );
		Jobs_Release( gFg );
		Jobs_Release( gLoad );

		/* FOREGROUND (tag 2) must run before LOAD (tag 1)! */
		assert( log.tags.size() == 2u );
		assert( log.tags[0] == 2 );
		assert( log.tags[1] == 1 );

		/* Single-worker critical phase defers BACKGROUND work until phase ends. */
		Jobs_BeginCriticalPhase();
		OrderLog bgLog;
		OrderTag bgTag = { &bgLog, 99, 0 };
		jobRangeDesc_t bgDesc = loadDesc;
		bgDesc.priority = JOB_PRIORITY_BACKGROUND;
		bgDesc.userContext = &bgTag;
		jobGroup_t gBg = Jobs_SubmitRange( &bgDesc, nullptr );
		std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		assert( Jobs_Poll( gBg, nullptr ) == JOB_GROUP_PENDING );
		Jobs_EndCriticalPhase();
		assert( Jobs_Wait( gBg, nullptr ) == JOB_GROUP_COMPLETED );
		assert( bgLog.tags.size() == 1u && bgLog.tags[0] == 99 );
		Jobs_Release( gBg );

		/* Aging within slack: old BACKGROUND beats newer LOAD after threshold. */
		GateContext ageGate;
		gateDesc.userContext = &ageGate;
		jobGroup_t gHold = Jobs_SubmitRange( &gateDesc, nullptr );
		{
			std::unique_lock<std::mutex> lock( ageGate.mutex );
			ageGate.cv.wait( lock, [&]() { return ageGate.entered; } );
		}
		OrderLog ageLog;
		OrderTag oldBg = { &ageLog, 10, 0 };
		OrderTag newLoad = { &ageLog, 20, 0 };
		bgDesc.userContext = &oldBg;
		loadDesc.userContext = &newLoad;
		jobGroup_t gOldBg = Jobs_SubmitRange( &bgDesc, nullptr );
		std::this_thread::sleep_for( std::chrono::milliseconds( 30 ) ); /* Exceeds 20ms threshold */
		jobGroup_t gNewLoad = Jobs_SubmitRange( &loadDesc, nullptr );
		{
			std::lock_guard<std::mutex> lock( ageGate.mutex );
			ageGate.release = true;
		}
		ageGate.cv.notify_all();
		Jobs_Wait( gHold, nullptr );
		Jobs_Wait( gOldBg, nullptr );
		Jobs_Wait( gNewLoad, nullptr );
		Jobs_Release( gHold );
		Jobs_Release( gOldBg );
		Jobs_Release( gNewLoad );
		assert( ageLog.tags.size() == 2u );
		assert( ageLog.tags[0] == 10 ); /* Aged BACKGROUND ran first! */
		assert( ageLog.tags[1] == 20 );

		Jobs_Shutdown();
	}
}

/* =========================================================================
 * 11. Multi-scope invalidation, pins, error quiesce, and thread guards
 * ========================================================================= */

struct PinReleaseProbe {
	int called = 0;
	jobPin_t selfPin = JOB_PIN_INVALID_INIT;
	int calledOnWorker = 0;
};

static void PinZeroCb( void *ctx ) {
	auto *probe = static_cast<PinReleaseProbe *>( ctx );
	probe->called++;
	probe->calledOnWorker = Jobs_IsWorkerThread();
	/* Must NOT hold scheduler mutex when invoking onZeroRefsFn; calling a
	 * mutex-taking API here immediately proves no lock is held! */
	assert( Jobs_PinRefCount( probe->selfPin ) == 0u );
}

static void GroupCleanupProbeCb( void *ctx, int wasCancelled ) {
	auto *counter = static_cast<int *>( ctx );
	*counter += wasCancelled ? 10 : 1;
}

static void TestScopesPinsAndQuiesce() {
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

	/* Multi-scope dependency: MAP | FS. Closing FS invalidates completion! */
	PinReleaseProbe pinProbe;
	jobPin_t pin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_FS, PinZeroCb, &pinProbe );
	pinProbe.selfPin = pin;
	assert( Jobs_PinIsValid( pin ) == 1 );
	assert( Jobs_PinRefCount( pin ) == 1u );

	uint32_t out[16] = {};
	jobRangeDesc_t desc;
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_FS;
	desc.count = 16u;
	desc.grain = 4u;
	desc.fn = NoAllocKernel;
	desc.output = out;
	desc.pins[0] = pin;
	desc.pinCount = 1u;

	jobGroup_t g = Jobs_SubmitRange( &desc, nullptr );
	assert( Jobs_Wait( g, nullptr ) == JOB_GROUP_COMPLETED );
	assert( Jobs_GroupCanPublish( g ) == 1 );

	/* Close ONLY FS before owner adoption -> no late publication! */
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	assert( Jobs_GroupScopeValid( g ) == 0 );
	assert( Jobs_GroupCanPublish( g ) == 0 );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	/* Even after reopening FS, generation changed -> still cannot publish! */
	assert( Jobs_GroupScopeValid( g ) == 0 );
	assert( Jobs_GroupCanPublish( g ) == 0 );

	/* Marking pin closing rejects new submissions using it. */
	assert( Jobs_PinMarkClosing( pin ) == 1 );
	jobRejectReason_t reject = JOB_REJECT_NONE;
	assert( !Jobs_GroupIsValid( Jobs_SubmitRange( &desc, &reject ) ) );
	assert( reject == JOB_REJECT_PIN_CLOSING );

	assert( Jobs_Release( g ) == 1 );
	assert( Jobs_PinRefCount( pin ) == 1u );
	assert( Jobs_PinRelease( pin ) == 0u );
	assert( pinProbe.called == 1 );
	assert( pinProbe.calledOnWorker == 0 );
	assert( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_ALL ) == 0u );

	/* Emergency Com_Error / Q_longjmp quiesce: abandons live group + resets critical phase. */
	int groupCleanupVal = 0;
	GateContext gate;
	jobRangeDesc_t abandonDesc;
	Jobs_DefaultRangeDesc( &abandonDesc );
	abandonDesc.scopeMask = JOB_SCOPE_MASK_RENDERER;
	abandonDesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	abandonDesc.count = 1u;
	abandonDesc.grain = 1u;
	abandonDesc.fn = GateKernel;
	abandonDesc.userContext = &gate;
	abandonDesc.cleanupFn = GroupCleanupProbeCb;
	abandonDesc.cleanupCtx = &groupCleanupVal;

	Jobs_BeginCriticalPhase();
	jobGroup_t abandoned = Jobs_SubmitRange( &abandonDesc, nullptr );
	assert( Jobs_GroupIsValid( abandoned ) == 1 );

	/* Wait until worker is genuinely executing inside GateKernel. */
	{
		std::unique_lock<std::mutex> lock( gate.mutex );
		gate.cv.wait( lock, [&]() { return gate.entered; } );
	}

	/* Unblock worker from helper thread shortly after QuiesceForError starts draining. */
	std::thread unblocker( [&]() {
		std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
		{
			std::lock_guard<std::mutex> lock( gate.mutex );
			gate.release = true;
		}
		gate.cv.notify_all();
	} );

	Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
	unblocker.join();

	assert( groupCleanupVal == 10 ); /* Invoked once with wasCancelled == 1 */
	assert( Jobs_ScopeUnreleasedGroupCount( JOB_SCOPE_MASK_ALL ) == 0u );
	assert( Jobs_Poll( abandoned, nullptr ) == JOB_GROUP_INVALID_HANDLE );

	/* Idempotent second call must not double-run cleanup. */
	Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
	assert( groupCleanupVal == 10 );

	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
	Jobs_Shutdown();
}

/* =========================================================================
 * 12. Overhead microbenchmark mode (--bench / --bench-json)
 * ========================================================================= */

struct BenchWork {
	uint32_t workIters;
};

static jobStatus_t BenchKernel( jobRangeContext_t *ctx ) {
	const auto *w = static_cast<const BenchWork *>( ctx->userContext );
	auto *out = static_cast<uint32_t *>( ctx->output );
	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		uint32_t acc = i * 2654435761u + 1u;
		for ( uint32_t k = 0u; k < w->workIters; ++k ) {
			acc ^= acc << 13;
			acc ^= acc >> 17;
			acc ^= acc << 5;
		}
		out[i] = acc;
	}
	return JOB_STATUS_OK;
}

struct BenchRow {
	uint32_t workers;
	const char *caseName;
	uint32_t count;
	uint32_t grain;
	uint32_t workIters;
	uint32_t chunks;
	uint32_t iterations;
	double meanUs;
	double medianUs;
	double p95Us;
	double p99Us;
	double avgDispatchUs;
	double avgWakeUs;
	double avgJoinUs;
};

static double PercentileSorted( const std::vector<double> &sorted, double pct ) {
	if ( sorted.empty() ) {
		return 0.0;
	}
	const double pos = pct * static_cast<double>( sorted.size() - 1u );
	const size_t idx = static_cast<size_t>( pos );
	return sorted[idx];
}

static int RunMicrobenchmarks( bool jsonOnly ) {
	const uint32_t availCpus = Jobs_DetectAvailableCpus();
	const uint32_t maxBenchWorkers =
		( availCpus > 1u ) ? std::min<uint32_t>( 8u, availCpus ) : 4u;

	std::vector<uint32_t> workerSweep = { 0u, 1u, 2u, 4u };
	if ( maxBenchWorkers > 4u ) {
		workerSweep.push_back( maxBenchWorkers );
	}

	struct BenchCase {
		const char *name;
		uint32_t count;
		uint32_t grain;
		uint32_t workIters;
		uint32_t flags;
		uint32_t warmup;
		uint32_t iters;
	};
	const BenchCase cases[] = {
		{ "dispatch_empty_0",    0u,    1u,   0u, JOB_FLAG_NONE,                  50u, 500u },
		{ "dispatch_1chunk",     1u,    1u,   0u, JOB_FLAG_NONE,                  50u, 400u },
		{ "dispatch_4chunks",    4u,    1u,   0u, JOB_FLAG_NONE,                  50u, 400u },
		{ "dispatch_16chunks",  16u,    1u,   0u, JOB_FLAG_NONE,                  50u, 400u },
		{ "dispatch_64chunks",  64u,    1u,   0u, JOB_FLAG_NONE,                  30u, 300u },
		{ "wake_join_1chunk",    1u,    1u,   0u, JOB_FLAG_NO_CALLER_PARTICIPATE, 30u, 300u },
		{ "wake_join_16chunks", 16u,    1u,   0u, JOB_FLAG_NO_CALLER_PARTICIPATE, 30u, 300u },
		{ "work_4k_g64_light", 4096u,  64u,   8u, JOB_FLAG_NONE,                  30u, 250u },
		{ "work_16k_g256_med",16384u, 256u,  32u, JOB_FLAG_NONE,                  20u, 150u },
		{ "work_64k_auto_hvy",65536u,   0u,  64u, JOB_FLAG_NONE,                  10u,  80u },
	};

	std::vector<uint32_t> output( 65536u, 0u );
	std::vector<BenchRow> rows;

	for ( uint32_t workers : workerSweep ) {
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = static_cast<int32_t>( workers );
		assert( Jobs_Init( &cfg ) == JOB_INIT_OK );

		for ( const BenchCase &bc : cases ) {
			if ( workers == 0u && ( bc.flags & JOB_FLAG_NO_CALLER_PARTICIPATE ) != 0u ) {
				continue;
			}
			BenchWork work = { bc.workIters };
			jobRangeDesc_t desc;
			Jobs_DefaultRangeDesc( &desc );
			desc.scopeMask = JOB_SCOPE_MASK_MAP;
			desc.priority = JOB_PRIORITY_FOREGROUND;
			desc.flags = bc.flags;
			desc.count = bc.count;
			desc.grain = bc.grain;
			desc.fn = ( bc.count > 0u ) ? BenchKernel : nullptr;
			desc.output = output.data();
			desc.outputBytes = bc.count * sizeof( uint32_t );
			desc.userContext = &work;

			uint32_t observedChunks = 0u;
			for ( uint32_t i = 0u; i < bc.warmup; ++i ) {
				jobGroupResult_t res = {};
				assert( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_OK );
				observedChunks = res.totalChunks;
			}

			Jobs_ResetStats();
			std::vector<double> samplesUs;
			samplesUs.reserve( bc.iters );
			double sumUs = 0.0;

			for ( uint32_t i = 0u; i < bc.iters; ++i ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				const jobStatus_t st = Jobs_RunRangeSync( &desc, nullptr, nullptr );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				assert( st == JOB_STATUS_OK );
				const double us = static_cast<double>( t1 - t0 ) / 1000.0;
				samplesUs.push_back( us );
				sumUs += us;
			}

			jobStats_t stats = {};
			Jobs_GetStats( &stats );
			std::sort( samplesUs.begin(), samplesUs.end() );

			BenchRow row = {};
			row.workers = workers;
			row.caseName = bc.name;
			row.count = bc.count;
			row.grain = bc.grain;
			row.workIters = bc.workIters;
			row.chunks = observedChunks;
			row.iterations = bc.iters;
			row.meanUs = sumUs / static_cast<double>( bc.iters );
			row.medianUs = PercentileSorted( samplesUs, 0.50 );
			row.p95Us = PercentileSorted( samplesUs, 0.95 );
			row.p99Us = PercentileSorted( samplesUs, 0.99 );
			row.avgDispatchUs = ( stats.submittedGroups > 0u )
			                        ? ( static_cast<double>( stats.totalDispatchNs ) /
			                            static_cast<double>( stats.submittedGroups ) / 1000.0 )
			                        : 0.0;
			row.avgWakeUs = ( stats.wakeLatencySamples > 0u )
			                    ? ( static_cast<double>( stats.totalWakeLatencyNs ) /
			                        static_cast<double>( stats.wakeLatencySamples ) / 1000.0 )
			                    : 0.0;
			row.avgJoinUs = ( stats.joinWaitSamples > 0u )
			                    ? ( static_cast<double>( stats.totalJoinWaitNs ) /
			                        static_cast<double>( stats.joinWaitSamples ) / 1000.0 )
			                    : 0.0;
			rows.push_back( row );
		}

		Jobs_Shutdown();
	}

	if ( !jsonOnly ) {
		std::printf( "JOB-02 Bounded Range Executor Microbenchmarks (available_cpus=%u, ptr_bits=%u)\n",
		             availCpus,
		             static_cast<unsigned>( sizeof( void * ) * 8u ) );
		std::printf( "%-20s %4s %6s %7s %8s %8s %8s %8s %8s %8s\n",
		             "case", "wkrs", "chunks", "mean_us", "med_us", "p95_us", "p99_us",
		             "disp_us", "wake_us", "join_us" );
		for ( const BenchRow &r : rows ) {
			std::printf( "%-20s %4u %6u %7.2f %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f\n",
			             r.caseName, r.workers, r.chunks, r.meanUs, r.medianUs, r.p95Us, r.p99Us,
			             r.avgDispatchUs, r.avgWakeUs, r.avgJoinUs );
		}
		std::printf( "\nJSON:\n" );
	}

	std::printf( "{\n" );
	std::printf( "  \"available_cpus\": %u,\n", availCpus );
	std::printf( "  \"pointer_bits\": %u,\n", static_cast<unsigned>( sizeof( void * ) * 8u ) );
	std::printf( "  \"results\": [\n" );
	for ( size_t i = 0u; i < rows.size(); ++i ) {
		const BenchRow &r = rows[i];
		std::printf( "    {\"case\": \"%s\", \"workers\": %u, \"count\": %u, \"grain\": %u, "
		             "\"work_iters\": %u, \"chunks\": %u, \"iterations\": %u, "
		             "\"mean_us\": %.3f, \"median_us\": %.3f, \"p95_us\": %.3f, \"p99_us\": %.3f, "
		             "\"avg_dispatch_us\": %.3f, \"avg_wake_us\": %.3f, \"avg_join_us\": %.3f}%s\n",
		             r.caseName, r.workers, r.count, r.grain, r.workIters, r.chunks, r.iterations,
		             r.meanUs, r.medianUs, r.p95Us, r.p99Us,
		             r.avgDispatchUs, r.avgWakeUs, r.avgJoinUs,
		             ( i + 1u < rows.size() ) ? "," : "" );
	}
	std::printf( "  ]\n}\n" );
	return 0;
}

} // namespace

int main( int argc, char **argv ) {
	bool runBench = false;
	bool jsonOnly = false;
	int watchdogSec = 45;

	for ( int i = 1; i < argc; ++i ) {
		if ( std::strcmp( argv[i], "--bench" ) == 0 ) {
			runBench = true;
		} else if ( std::strcmp( argv[i], "--bench-json" ) == 0 ) {
			runBench = true;
			jsonOnly = true;
		} else if ( std::strcmp( argv[i], "--watchdog-sec" ) == 0 && i + 1 < argc ) {
			watchdogSec = std::atoi( argv[++i] );
			if ( watchdogSec < 5 ) {
				watchdogSec = 5;
			}
		}
	}

	TestWatchdog watchdog( watchdogSec );

	if ( runBench ) {
		return RunMicrobenchmarks( jsonOnly );
	}

	TestSizingAndCheckedArithmetic();
	TestWorkerSweepAndParity();
	TestReversedCompletionAndFirstFailure();
	TestZeroAllocationsAfterWarmup();
	TestOneSlotSaturationAndStaleHandles();
	TestForegroundReservationAndBudget();
	TestCancellationRaceAndForcedWakeups();
	TestZeroIdleCpuPolling();
	TestStartupFailureInjection();
	TestPriorityAndSchedulingPolicies();
	TestScopesPinsAndQuiesce();

	std::printf( "fntech3_jobs_tests: PASS (all 11 suites passed under watchdog)\n" );
	return 0;
}
