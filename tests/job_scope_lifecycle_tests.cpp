/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * JOB-03 lifecycle, scope ownership, module pinning, error-order,
 * Q_longjmp recovery, startup-failure, and worker-thread guard test suite.
 */

extern "C" {
#include "../code/qcommon/q_shared.h"
}
#include "../code/qcommon/jobs.h"
#include "job_scope_callback_module.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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
#include <dlfcn.h>
#endif

extern "C" {
void QDECL Com_Printf( const char *, ... ) {
}
void QDECL Com_Error( errorParm_t, const char *, ... ) {
	std::fputs( "unexpected Com_Error in JOB-03 lifecycle test\n", stderr );
	std::abort();
}
float Q_atof( const char *text ) {
	return static_cast<float>( std::atof( text ) );
}
} // extern "C"

namespace {

std::atomic<const char *> g_currentTestName{ "startup" };
std::thread::id g_ownerThreadId;
std::string g_modulePath;

#define CHECK( cond )                                                                  \
	do {                                                                               \
		if ( !( cond ) ) {                                                             \
			std::fprintf( stderr, "JOB-03 CHECK FAILED [%s] at %s:%d: %s\n",           \
			              g_currentTestName.load(), __FILE__, __LINE__, #cond );       \
			std::fflush( stderr );                                                     \
			std::exit( 1 );                                                            \
		}                                                                              \
	} while ( 0 )

class TestWatchdog {
public:
	explicit TestWatchdog( int timeoutSeconds )
	    : thread_( [this, timeoutSeconds]() {
		      std::unique_lock<std::mutex> lock( mutex_ );
		      if ( !cv_.wait_for( lock, std::chrono::seconds( timeoutSeconds ),
		                          [this]() { return stopped_; } ) ) {
			      std::fprintf( stderr,
			                    "JOB-03 WATCHDOG TIMEOUT (%ds) in test: %s (possible deadlock or lock across join)\n",
			                    timeoutSeconds, g_currentTestName.load() );
			      std::fflush( stderr );
			      std::_Exit( 99 );
		      }
	      } ) {}

	~TestWatchdog() {
		{
			std::lock_guard<std::mutex> lock( mutex_ );
			stopped_ = true;
		}
		cv_.notify_all();
		if ( thread_.joinable() ) {
			thread_.join();
		}
	}

	TestWatchdog( const TestWatchdog & ) = delete;
	TestWatchdog &operator=( const TestWatchdog & ) = delete;

private:
	std::mutex              mutex_;
	std::condition_variable cv_;
	bool                    stopped_ = false;
	std::thread             thread_;
};

/* =========================================================================
 * Cross-platform dynamic library wrapper for real callback module pinning
 * ========================================================================= */

struct DynamicModule {
#if defined( _WIN32 )
	HMODULE handle = nullptr;
#else
	void *handle = nullptr;
#endif
	jobTestModApi_t api{};
	std::atomic<uint32_t> unloaded{ 0 };
	std::atomic<uint32_t> unloadCount{ 0 };
	std::atomic<uint32_t> unloadedOnOwner{ 0 };
	std::atomic<uint32_t> workerCountAtUnload{ 0 };
	std::atomic<uint32_t> callsAfterUnload{ 0 };
	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_RENDERER;

	bool Load( const std::string &path ) {
		unloaded.store( 0, std::memory_order_release );
		unloadCount.store( 0, std::memory_order_release );
		unloadedOnOwner.store( 0, std::memory_order_release );
		workerCountAtUnload.store( 0, std::memory_order_release );
		callsAfterUnload.store( 0, std::memory_order_release );
		api = {};
#if defined( _WIN32 )
		handle = LoadLibraryA( path.c_str() );
		if ( !handle ) {
			return false;
		}
		auto getApi = reinterpret_cast<jobTestModGetApiFn_t>(
		    reinterpret_cast<void *>( GetProcAddress( handle, "JobTestMod_GetApi" ) ) );
#else
		handle = dlopen( path.c_str(), RTLD_NOW | RTLD_LOCAL );
		if ( !handle ) {
			return false;
		}
		auto getApi = reinterpret_cast<jobTestModGetApiFn_t>( dlsym( handle, "JobTestMod_GetApi" ) );
#endif
		if ( !getApi ) {
			UnloadRaw();
			return false;
		}
		/* Verify version-mismatch rejection before accepting valid version. */
		jobTestModApi_t badApi{};
		if ( getApi( JOB_TEST_MOD_API_VERSION + 99u, &badApi ) != 0 ) {
			UnloadRaw();
			return false;
		}
		if ( getApi( JOB_TEST_MOD_API_VERSION, &api ) == 0 || api.rangeCallback == nullptr ) {
			UnloadRaw();
			return false;
		}
		if ( api.getModuleSignature == nullptr || api.getModuleSignature() != 0x4A304233u ) {
			UnloadRaw();
			return false;
		}
		return true;
	}

	void UnloadRaw() {
		if ( !handle ) {
			return;
		}
		unloaded.store( 1, std::memory_order_release );
		unloadCount.fetch_add( 1, std::memory_order_acq_rel );
		if ( std::this_thread::get_id() == g_ownerThreadId ) {
			unloadedOnOwner.store( 1, std::memory_order_release );
		}
		workerCountAtUnload.store( Jobs_ScopeActiveWorkerCount( scopeMask ), std::memory_order_release );
#if defined( _WIN32 )
		FreeLibrary( handle );
#else
		dlclose( handle );
#endif
		handle = nullptr;
		api = {};
	}

	static void PinReleaseCallback( void *ctx ) {
		auto *mod = static_cast<DynamicModule *>( ctx );
		/* Query pool stats inside pin release callback to prove no lock is held. */
		jobStats_t stats{};
		Jobs_GetStats( &stats );
		(void)Jobs_ScopeIsOpen( JOB_SCOPE_RENDERER );
		mod->UnloadRaw();
	}
};

/* =========================================================================
 * Host-side synchronization state shared with DLL callbacks
 * ========================================================================= */

struct HostGateState {
	std::atomic<uint32_t> enteredCount{ 0 };
	std::atomic<uint32_t> inFlightCount{ 0 };
	std::atomic<uint32_t> exitedCount{ 0 };
	std::atomic<uint32_t> cancelObservedCount{ 0 };
	std::atomic<bool>     blockWorkers{ false };
	std::atomic<bool>     releaseGate{ false };
	std::atomic<bool>     queryPoolInsideWorker{ false };
	DynamicModule        *module = nullptr;

	static void OnEnter( void *raw, uint32_t /*chunk*/, uint32_t /*begin*/, uint32_t /*end*/,
	                     const jobRangeContext_t * /*rangeCtx*/ ) {
		auto *s = static_cast<HostGateState *>( raw );
		if ( s->module && s->module->unloaded.load( std::memory_order_acquire ) != 0 ) {
			s->module->callsAfterUnload.fetch_add( 1, std::memory_order_acq_rel );
		}
		s->inFlightCount.fetch_add( 1, std::memory_order_acq_rel );
		s->enteredCount.fetch_add( 1, std::memory_order_acq_rel );
	}

	static void OnWaitGate( void *raw, uint32_t /*chunk*/, const jobRangeContext_t *rangeCtx ) {
		auto *s = static_cast<HostGateState *>( raw );
		if ( s->blockWorkers.load( std::memory_order_acquire ) ) {
			while ( !s->releaseGate.load( std::memory_order_acquire ) ) {
				if ( Jobs_ShouldCancel( rangeCtx ) ) {
					s->cancelObservedCount.fetch_add( 1, std::memory_order_acq_rel );
				}
				if ( s->queryPoolInsideWorker.load( std::memory_order_acquire ) ) {
					/* Prove executor holds NO lock across callbacks or Jobs_Drain joins. */
					jobStats_t stats{};
					Jobs_GetStats( &stats );
					(void)Jobs_ScopeGeneration( JOB_SCOPE_RENDERER );
					(void)Jobs_ScopeIsOpen( JOB_SCOPE_MAP );
				}
				std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
			}
		}
		if ( Jobs_ShouldCancel( rangeCtx ) ) {
			s->cancelObservedCount.fetch_add( 1, std::memory_order_acq_rel );
		}
	}

	static void OnExit( void *raw, uint32_t /*chunk*/, jobStatus_t /*status*/,
	                    const jobRangeContext_t * /*rangeCtx*/ ) {
		auto *s = static_cast<HostGateState *>( raw );
		if ( s->module && s->module->unloaded.load( std::memory_order_acquire ) != 0 ) {
			s->module->callsAfterUnload.fetch_add( 1, std::memory_order_acq_rel );
		}
		s->exitedCount.fetch_add( 1, std::memory_order_acq_rel );
		s->inFlightCount.fetch_sub( 1, std::memory_order_acq_rel );
	}

	static int CheckUnloaded( void *raw ) {
		auto *s = static_cast<HostGateState *>( raw );
		if ( s->module && s->module->unloaded.load( std::memory_order_acquire ) != 0 ) {
			s->module->callsAfterUnload.fetch_add( 1, std::memory_order_acq_rel );
			return 1;
		}
		return 0;
	}

	jobTestModWaitHooks_t Hooks() {
		jobTestModWaitHooks_t h{};
		h.onEnter = OnEnter;
		h.onWaitGate = OnWaitGate;
		h.onExit = OnExit;
		h.checkUnloaded = CheckUnloaded;
		h.hostCtx = this;
		return h;
	}
};

bool WaitUntil( const std::function<bool()> &pred, int timeoutMs = 5000 ) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( timeoutMs );
	while ( !pred() ) {
		if ( std::chrono::steady_clock::now() >= deadline ) {
			return false;
		}
		std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	}
	return true;
}

/* =========================================================================
 * Tracking custom allocator for startup-failure & allocation-free proofs
 * ========================================================================= */

struct TrackingAllocator {
	std::atomic<uint64_t> totalAllocs{ 0 };
	std::atomic<uint64_t> totalFrees{ 0 };
	std::atomic<int64_t>  liveAllocs{ 0 };
	std::atomic<int64_t>  failAtAllocIndex{ -1 };
	std::atomic<bool>     forbidAllocs{ false };
	std::atomic<uint64_t> forbiddenAllocCount{ 0 };

	static void *Alloc( size_t bytes, size_t alignment, void *userData ) {
		auto *self = static_cast<TrackingAllocator *>( userData );
		if ( self->forbidAllocs.load( std::memory_order_acquire ) ) {
			self->forbiddenAllocCount.fetch_add( 1, std::memory_order_acq_rel );
			return nullptr;
		}
		const uint64_t idx = self->totalAllocs.fetch_add( 1, std::memory_order_acq_rel );
		const int64_t failIdx = self->failAtAllocIndex.load( std::memory_order_acquire );
		if ( failIdx >= 0 && static_cast<uint64_t>( failIdx ) == idx ) {
			return nullptr;
		}
		if ( alignment < sizeof( void * ) ) {
			alignment = sizeof( void * );
		}
		const size_t size = bytes == 0 ? 1 : bytes;
		void *ptr = nullptr;
#if defined( _WIN32 )
		ptr = _aligned_malloc( size, alignment );
#else
		if ( posix_memalign( &ptr, alignment, size ) != 0 ) {
			ptr = nullptr;
		}
#endif
		if ( ptr ) {
			self->liveAllocs.fetch_add( 1, std::memory_order_acq_rel );
		}
		return ptr;
	}

	static void Free( void *ptr, void *userData ) {
		if ( !ptr ) {
			return;
		}
		auto *self = static_cast<TrackingAllocator *>( userData );
		self->totalFrees.fetch_add( 1, std::memory_order_acq_rel );
		self->liveAllocs.fetch_sub( 1, std::memory_order_acq_rel );
#if defined( _WIN32 )
		_aligned_free( ptr );
#else
		std::free( ptr );
#endif
	}

	jobAllocator_t Make() {
		jobAllocator_t a{};
		a.allocFn = Alloc;
		a.freeFn = Free;
		a.userData = this;
		return a;
	}
};

/* =========================================================================
 * Transition matrix definitions (every row of jobs.md Lifetime table)
 * ========================================================================= */

enum class PausePoint {
	BeforeClaim,
	DuringExecution,
	AfterCompletionBeforeAdoption
};

struct TransitionSpec {
	const char    *name;
	jobScopeMask_t batchScopes;       /* scopes the synthetic job depends on */
	jobScopeMask_t closeMask1;        /* first transition close/drain mask */
	jobScopeMask_t closeMask2;        /* optional second same-frame transition mask */
	bool           unloadModule;      /* release module pin & verify zero calls after unload */
	bool           reopenImmediately; /* reopen scopes right after drain (e.g. pure list without restart) */
};

const TransitionSpec kTransitions[] = {
    { "MapChange", JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_FS, JOB_SCOPE_MASK_MAP, 0u, false, true },
    { "Disconnect", JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP,
      JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP, 0u, false, false },
    { "SaveRestore", JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION, JOB_SCOPE_MASK_MAP, 0u, false, true },
    { "MemoryClear", JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER,
      JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER, 0u, false, true },
    { "PureListChangeWithoutFSRestart", JOB_SCOPE_MASK_FS | JOB_SCOPE_MASK_MAP,
      JOB_SCOPE_MASK_FS, 0u, false, true },
    { "MountOrderAndFSRestart", JOB_SCOPE_MASK_FS, JOB_SCOPE_MASK_FS, 0u, false, true },
    { "VideoRestartKeepContext", JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP,
      JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP, 0u, false, true },
    { "VideoRestartAndRendererSwitchDllUnload", JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_SOUND,
      JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_SOUND, 0u, true, true },
    { "SoundResetAndDeviceLoss", JOB_SCOPE_MASK_SOUND | JOB_SCOPE_MASK_MAP,
      JOB_SCOPE_MASK_SOUND, 0u, false, true },
    { "SameFrameDisconnectPlusVideoRestart",
      JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_FS,
      JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_FS,
      JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_SOUND, true, true },
};

/* Helper: choose an independent blocker scope bit outside a mask. */
jobScopeMask_t PickDisjointScope( jobScopeMask_t exclude ) {
	for ( unsigned i = 0; i < JOB_SCOPE_COUNT; ++i ) {
		const jobScopeMask_t bit = JOB_SCOPE_BIT( i );
		if ( ( exclude & bit ) == 0u ) {
			return bit;
		}
	}
	return 0u;
}

void RunTransitionScenario( const TransitionSpec &spec, PausePoint point, int32_t workerCount ) {
	std::string label = std::string( spec.name ) +
	                    ( point == PausePoint::BeforeClaim ? "/BeforeClaim"
	                      : point == PausePoint::DuringExecution ? "/DuringExecution"
	                                                             : "/AfterCompleteBeforeAdopt" ) +
	                    "/w" + std::to_string( workerCount );
	g_currentTestName.store( label.c_str() );

	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = workerCount;
	cfg.maxGroups = 32;
	cfg.maxPins = 32;
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	CHECK( Jobs_WorkerCount() == static_cast<uint32_t>( workerCount ) );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	DynamicModule mod;
	mod.scopeMask = spec.closeMask1 | spec.closeMask2;
	CHECK( mod.Load( g_modulePath ) );

	jobPin_t modPin = Jobs_PinCreate( spec.batchScopes, DynamicModule::PinReleaseCallback, &mod );
	CHECK( Jobs_PinIsValid( modPin ) );
	CHECK( Jobs_PinRefCount( modPin ) == 1u );

	constexpr uint32_t kItems = 128;
	std::vector<uint32_t> input( kItems );
	std::vector<uint32_t> output( kItems, 0xDEADBEEFu );
	std::vector<uint32_t> published( kItems, 0x55555555u );
	for ( uint32_t i = 0; i < kItems; ++i ) {
		input[i] = i * 31u + 7u;
	}

	HostGateState targetGate;
	targetGate.module = &mod;
	jobTestModBatch_t batch{};
	batch.moduleTag = 0x13579BDFu;
	batch.failAtChunk = JOB_INDEX_NONE;
	batch.hooks = targetGate.Hooks();

	std::atomic<int> groupCleanupCalls{ 0 };
	std::atomic<int> groupCleanupWasCancelled{ -1 };
	auto groupCleanupFn = []( void *ctx, int wasCancelled ) {
		auto *pair = static_cast<std::pair<std::atomic<int> *, std::atomic<int> *> *>( ctx );
		/* Verify no pool lock is held across group cleanup. */
		jobStats_t stats{};
		Jobs_GetStats( &stats );
		pair->first->fetch_add( 1, std::memory_order_acq_rel );
		pair->second->store( wasCancelled, std::memory_order_release );
	};
	std::pair<std::atomic<int> *, std::atomic<int> *> cleanupPair{ &groupCleanupCalls, &groupCleanupWasCancelled };

	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = spec.batchScopes;
	desc.priority = JOB_PRIORITY_LOAD;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = kItems;
	desc.grain = 16;
	desc.fn = mod.api.rangeCallback;
	desc.input = input.data();
	desc.inputBytes = input.size() * sizeof( uint32_t );
	desc.output = output.data();
	desc.outputBytes = output.size() * sizeof( uint32_t );
	desc.userContext = &batch;
	desc.pins[0] = modPin;
	desc.pinCount = 1;
	desc.cleanupFn = groupCleanupFn;
	desc.cleanupCtx = &cleanupPair;

	const jobScopeMask_t allClosed = spec.closeMask1 | spec.closeMask2;
	uint64_t genBefore[JOB_SCOPE_COUNT]{};
	for ( unsigned i = 0; i < JOB_SCOPE_COUNT; ++i ) {
		genBefore[i] = Jobs_ScopeGeneration( static_cast<jobScopeId_t>( i ) );
	}

	if ( point == PausePoint::BeforeClaim ) {
		/* Occupy every worker thread with a blocker job on an independent scope
		 * (or a high-priority blocker if all 5 scopes are used, released right after Close). */
		HostGateState blockerGate;
		blockerGate.blockWorkers.store( true, std::memory_order_release );

		const jobScopeMask_t blockerScope = PickDisjointScope( allClosed );
		jobGroup_t blockerGroup = JOB_GROUP_INVALID_INIT;
		if ( workerCount > 0 ) {
			jobRangeDesc_t bdesc{};
			Jobs_DefaultRangeDesc( &bdesc );
			bdesc.scopeMask = blockerScope != 0u ? blockerScope : JOB_SCOPE_MASK_SOUND;
			bdesc.priority = JOB_PRIORITY_FOREGROUND;
			bdesc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
			bdesc.count = static_cast<uint32_t>( workerCount );
			bdesc.grain = 1;
			bdesc.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
				auto *g = static_cast<HostGateState *>( ctx->userContext );
				g->inFlightCount.fetch_add( 1, std::memory_order_acq_rel );
				while ( !g->releaseGate.load( std::memory_order_acquire ) ) {
					std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
				}
				g->inFlightCount.fetch_sub( 1, std::memory_order_acq_rel );
				return JOB_STATUS_OK;
			};
			bdesc.userContext = &blockerGate;
			jobRejectReason_t reject = JOB_REJECT_NONE;
			blockerGroup = Jobs_SubmitRange( &bdesc, &reject );
			CHECK( Jobs_GroupIsValid( blockerGroup ) );
			CHECK( WaitUntil( [&]() {
				return blockerGate.inFlightCount.load( std::memory_order_acquire ) ==
				       static_cast<uint32_t>( workerCount );
			} ) );
		}

		/* Submit target while all workers are busy -> guaranteed unclaimed! */
		jobRejectReason_t reject = JOB_REJECT_NONE;
		jobGroup_t targetGroup = Jobs_SubmitRange( &desc, &reject );
		CHECK( Jobs_GroupIsValid( targetGroup ) );
		CHECK( Jobs_PinRefCount( modPin ) == 2u );
		CHECK( targetGate.enteredCount.load( std::memory_order_acquire ) == 0u );

		/* Trigger transition(s) BEFORE target is ever claimed. */
		Jobs_ScopeClose( spec.closeMask1 );
		if ( spec.closeMask2 != 0u ) {
			Jobs_ScopeClose( spec.closeMask2 );
		}

		/* Release blocker so workers wake and skip the cancelled target group. */
		if ( workerCount > 0 ) {
			blockerGate.releaseGate.store( true, std::memory_order_release );
			Jobs_Wait( blockerGroup, nullptr );
			CHECK( Jobs_Release( blockerGroup ) == 1 );
		}

		Jobs_ScopeDrain( spec.closeMask1 );
		if ( spec.closeMask2 != 0u ) {
			Jobs_ScopeDrain( spec.closeMask2 );
		}

		/* Assert target never executed a single chunk and cannot publish! */
		CHECK( targetGate.enteredCount.load( std::memory_order_acquire ) == 0u );
		CHECK( Jobs_ScopeActiveWorkerCount( allClosed ) == 0u );
		CHECK( Jobs_ScopeActiveWorkerPinCount( allClosed ) == 0u );
		CHECK( Jobs_GroupScopeValid( targetGroup ) == 0 );
		CHECK( Jobs_GroupCanPublish( targetGroup ) == 0 );

		jobGroupResult_t res{};
		CHECK( Jobs_GetGroupResult( targetGroup, &res ) == 1 );
		CHECK( res.state == JOB_GROUP_CANCELLED );
		CHECK( res.status == JOB_STATUS_CANCELLED );
		CHECK( res.executedChunks == 0u );
		CHECK( res.cancelledChunks == res.totalChunks );
		CHECK( res.canPublish == 0 );

		/* Owner discards and releases target group. */
		CHECK( Jobs_Release( targetGroup ) == 1 );
		CHECK( groupCleanupCalls.load( std::memory_order_acquire ) == 1 );
		CHECK( groupCleanupWasCancelled.load( std::memory_order_acquire ) == 1 );
		CHECK( Jobs_PinRefCount( modPin ) == 1u );
		CHECK( Jobs_ScopeUnreleasedGroupCount( allClosed ) == 0u );
		CHECK( Jobs_ScopeGroupPinCount( allClosed ) == 0u );
	} else if ( point == PausePoint::DuringExecution ) {
		targetGate.blockWorkers.store( true, std::memory_order_release );
		targetGate.queryPoolInsideWorker.store( true, std::memory_order_release );

		jobRejectReason_t reject = JOB_REJECT_NONE;
		jobGroup_t targetGroup = Jobs_SubmitRange( &desc, &reject );
		CHECK( Jobs_GroupIsValid( targetGroup ) );
		CHECK( Jobs_PinRefCount( modPin ) == 2u );

		/* Wait until at least one worker is actively executing inside the DLL. */
		CHECK( WaitUntil( [&]() {
			return targetGate.inFlightCount.load( std::memory_order_acquire ) >= 1u;
		} ) );
		CHECK( Jobs_ScopeActiveWorkerCount( allClosed ) >= 1u );
		CHECK( Jobs_PinWorkerRefCount( modPin ) >= 1u );

		/* Close affected scope(s) while worker is paused inside DLL callback. */
		Jobs_ScopeClose( spec.closeMask1 );
		if ( spec.closeMask2 != 0u ) {
			Jobs_ScopeClose( spec.closeMask2 );
		}
		if ( spec.unloadModule ) {
			CHECK( Jobs_PinMarkClosing( modPin ) == 1 );
		}

		/* Verify cancellation becomes visible inside the executing worker. */
		CHECK( WaitUntil( [&]() {
			return targetGate.cancelObservedCount.load( std::memory_order_acquire ) >= 1u;
		} ) );

		/* Verify Jobs_ScopeDrain genuinely blocks until the in-flight DLL worker exits! */
		std::atomic<bool> drainDone{ false };
		std::thread releaser( [&]() {
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
			CHECK( !drainDone.load( std::memory_order_acquire ) );
			targetGate.releaseGate.store( true, std::memory_order_release );
		} );

		Jobs_ScopeDrain( spec.closeMask1 );
		if ( spec.closeMask2 != 0u ) {
			Jobs_ScopeDrain( spec.closeMask2 );
		}
		drainDone.store( true, std::memory_order_release );
		releaser.join();

		CHECK( targetGate.inFlightCount.load( std::memory_order_acquire ) == 0u );
		CHECK( targetGate.enteredCount.load( std::memory_order_acquire ) ==
		       targetGate.exitedCount.load( std::memory_order_acquire ) );
		CHECK( Jobs_ScopeActiveWorkerCount( allClosed ) == 0u );
		CHECK( Jobs_ScopeActiveWorkerPinCount( allClosed ) == 0u );
		CHECK( Jobs_PinWorkerRefCount( modPin ) == 0u );

		/* No late publication! */
		CHECK( Jobs_GroupScopeValid( targetGroup ) == 0 );
		CHECK( Jobs_GroupCanPublish( targetGroup ) == 0 );
		jobGroupResult_t res{};
		CHECK( Jobs_GetGroupResult( targetGroup, &res ) == 1 );
		CHECK( res.canPublish == 0 );
		CHECK( res.scopesValid == 0 );
		CHECK( res.state == JOB_GROUP_CANCELLED );

		/* Owner discards output and releases group. */
		CHECK( Jobs_Release( targetGroup ) == 1 );
		CHECK( groupCleanupCalls.load( std::memory_order_acquire ) == 1 );
		CHECK( groupCleanupWasCancelled.load( std::memory_order_acquire ) == 1 );
		CHECK( Jobs_PinRefCount( modPin ) == 1u );
		CHECK( Jobs_ScopeUnreleasedGroupCount( allClosed ) == 0u );
		CHECK( Jobs_ScopeGroupPinCount( allClosed ) == 0u );
	} else {
		/* PausePoint::AfterCompletionBeforeAdoption */
		jobRejectReason_t reject = JOB_REJECT_NONE;
		jobGroup_t targetGroup = Jobs_SubmitRange( &desc, &reject );
		CHECK( Jobs_GroupIsValid( targetGroup ) );
		CHECK( Jobs_PinRefCount( modPin ) == 2u );

		/* Wait for full worker completion BEFORE owner adopts/publishes. */
		CHECK( WaitUntil( [&]() {
			jobGroupResult_t pollRes{};
			return Jobs_Poll( targetGroup, &pollRes ) == JOB_GROUP_COMPLETED;
		} ) );
		CHECK( Jobs_ScopeActiveWorkerCount( allClosed ) == 0u );
		CHECK( Jobs_GroupCanPublish( targetGroup ) == 1 );

		/* Now fire the transition(s) BEFORE owner adopts! */
		Jobs_ScopeClose( spec.closeMask1 );
		Jobs_ScopeDrain( spec.closeMask1 );
		if ( spec.closeMask2 != 0u ) {
			Jobs_ScopeClose( spec.closeMask2 );
			Jobs_ScopeDrain( spec.closeMask2 );
		}
		if ( spec.reopenImmediately ) {
			/* Even if scopes immediately reopen with fresh generations (e.g. pure list
			 * change without restart), the completed batch's captured generation is STALE! */
			Jobs_ScopeOpen( allClosed );
		}

		/* Owner attempts adoption -> MUST be rejected (no late publication)! */
		CHECK( Jobs_GroupScopeValid( targetGroup ) == 0 );
		CHECK( Jobs_GroupCanPublish( targetGroup ) == 0 );
		jobGroupResult_t res{};
		CHECK( Jobs_GetGroupResult( targetGroup, &res ) == 1 );
		CHECK( res.scopesValid == 0 );
		CHECK( res.canPublish == 0 );
		if ( res.canPublish ) {
			std::memcpy( published.data(), output.data(), published.size() * sizeof( uint32_t ) );
		}
		for ( uint32_t v : published ) {
			CHECK( v == 0x55555555u );
		}

		CHECK( Jobs_Release( targetGroup ) == 1 );
		CHECK( groupCleanupCalls.load( std::memory_order_acquire ) == 1 );
		CHECK( Jobs_PinRefCount( modPin ) == 1u );
		CHECK( Jobs_ScopeUnreleasedGroupCount( allClosed ) == 0u );
		CHECK( Jobs_ScopeGroupPinCount( allClosed ) == 0u );
	}

	/* Verify generation strictly advanced for every closed scope. */
	for ( unsigned i = 0; i < JOB_SCOPE_COUNT; ++i ) {
		if ( ( allClosed & JOB_SCOPE_BIT( i ) ) != 0u ) {
			CHECK( Jobs_ScopeGeneration( static_cast<jobScopeId_t>( i ) ) > genBefore[i] );
		}
	}

	/* Release owner pin -> unloads real DLL on owner thread outside locks. */
	CHECK( Jobs_PinRelease( modPin ) == 0u );
	CHECK( mod.unloaded.load( std::memory_order_acquire ) == 1u );
	CHECK( mod.unloadCount.load( std::memory_order_acquire ) == 1u );
	CHECK( mod.unloadedOnOwner.load( std::memory_order_acquire ) == 1u );
	CHECK( mod.workerCountAtUnload.load( std::memory_order_acquire ) == 0u );
	CHECK( mod.callsAfterUnload.load( std::memory_order_acquire ) == 0u );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_ALL ) == 0u );

	/* Confirm zero leaked pins, groups, or bytes in global stats. */
	jobStats_t stats{};
	Jobs_GetStats( &stats );
	CHECK( stats.currentActivePins == 0u );
	CHECK( stats.currentQueueDepth == 0u );
	CHECK( stats.currentReservedBytes == 0u );
	CHECK( stats.currentActiveWorkers == 0u );

	/* If this was a renderer switch / reloadable transition, reload DLL on fresh generation
	 * and verify a fresh batch succeeds and publishes cleanly. */
	if ( spec.unloadModule ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
		DynamicModule mod2;
		CHECK( mod2.Load( g_modulePath ) );
		jobPin_t pin2 = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, DynamicModule::PinReleaseCallback, &mod2 );
		CHECK( Jobs_PinIsValid( pin2 ) );

		HostGateState gate2;
		gate2.module = &mod2;
		jobTestModBatch_t batch2{};
		batch2.moduleTag = 0x2468ACE0u;
		batch2.failAtChunk = JOB_INDEX_NONE;
		batch2.hooks = gate2.Hooks();

		std::vector<uint32_t> out2( kItems, 0u );
		jobRangeDesc_t d2{};
		Jobs_DefaultRangeDesc( &d2 );
		d2.scopeMask = JOB_SCOPE_MASK_RENDERER;
		d2.priority = JOB_PRIORITY_FOREGROUND;
		d2.count = kItems;
		d2.grain = 16;
		d2.fn = mod2.api.rangeCallback;
		d2.input = input.data();
		d2.inputBytes = input.size() * sizeof( uint32_t );
		d2.output = out2.data();
		d2.outputBytes = out2.size() * sizeof( uint32_t );
		d2.userContext = &batch2;
		d2.pins[0] = pin2;
		d2.pinCount = 1;

		jobGroupResult_t r2{};
		jobRejectReason_t rej2 = JOB_REJECT_NONE;
		CHECK( Jobs_RunRangeSync( &d2, &r2, &rej2 ) == JOB_STATUS_OK );
		CHECK( r2.canPublish == 1 );
		for ( uint32_t i = 0; i < kItems; ++i ) {
			CHECK( out2[i] == ( ( input[i] ^ batch2.moduleTag ) + ( i * 17u ) + 3u ) );
		}
		CHECK( Jobs_PinRelease( pin2 ) == 0u );
		CHECK( mod2.unloaded.load( std::memory_order_acquire ) == 1u );
		CHECK( mod2.callsAfterUnload.load( std::memory_order_acquire ) == 0u );
	}

	Jobs_Shutdown();
}

void TestAllTransitionsMatrix() {
	const int32_t workerCounts[] = { 1, 2, 4 };
	for ( const TransitionSpec &spec : kTransitions ) {
		for ( int32_t w : workerCounts ) {
			RunTransitionScenario( spec, PausePoint::BeforeClaim, w );
			RunTransitionScenario( spec, PausePoint::DuringExecution, w );
			RunTransitionScenario( spec, PausePoint::AfterCompletionBeforeAdoption, w );
		}
	}
}

/* =========================================================================
 * Q_longjmp / Com_Error unwind safety (allocation-free, idempotent, LIFO)
 * ========================================================================= */

struct LongjmpTestState {
	jmp_buf               abortEnv{};
	TrackingAllocator     alloc;
	DynamicModule         mod;
	jobPin_t              modPin = JOB_PIN_INVALID_INIT;
	jobPin_t              chainedPin = JOB_PIN_INVALID_INIT;
	HostGateState         gate;
	jobTestModBatch_t     batch{};
	std::vector<uint32_t> input;
	std::vector<uint32_t> output;
	std::vector<int>      cleanupOrder;
	std::atomic<int>      groupCleanupCount{ 0 };
	std::atomic<int>      chainedPinReleased{ 0 };
};

void LongjmpTriggerFrame( LongjmpTestState *st ) {
	/* Register 3 LIFO engine-owned cleanup records outside this stack frame! */
	auto recFn = []( void *raw ) {
		auto *pair = static_cast<std::pair<LongjmpTestState *, int> *>( raw );
		CHECK( std::this_thread::get_id() == g_ownerThreadId );
		/* Verify no pool lock is held across registered cleanup callbacks. */
		jobStats_t stats{};
		Jobs_GetStats( &stats );
		pair->first->cleanupOrder.push_back( pair->second );
	};

	static std::pair<LongjmpTestState *, int> recArgs[3];
	for ( int i = 0; i < 3; ++i ) {
		recArgs[i] = { st, i + 1 };
		jobCleanupHandle_t h = Jobs_RegisterCleanup( JOB_SCOPE_MASK_MAP, recFn, &recArgs[i] );
		CHECK( Jobs_CleanupIsValid( h ) );
	}

	/* Enter a critical phase that will be skipped by longjmp! */
	Jobs_BeginCriticalPhase();

	/* Submit a blocked DLL job holding modPin with a heap/state-owned cleanupFn. */
	st->gate.blockWorkers.store( true, std::memory_order_release );
	st->gate.queryPoolInsideWorker.store( true, std::memory_order_release );
	st->gate.module = &st->mod;
	st->batch.moduleTag = 0xCAFEBABEu;
	st->batch.failAtChunk = JOB_INDEX_NONE;
	st->batch.hooks = st->gate.Hooks();

	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER;
	desc.priority = JOB_PRIORITY_LOAD;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = static_cast<uint32_t>( st->input.size() );
	desc.grain = 16;
	desc.fn = st->mod.api.rangeCallback;
	desc.input = st->input.data();
	desc.inputBytes = st->input.size() * sizeof( uint32_t );
	desc.output = st->output.data();
	desc.outputBytes = st->output.size() * sizeof( uint32_t );
	desc.userContext = &st->batch;
	desc.pins[0] = st->modPin;
	desc.pinCount = 1;
	desc.cleanupCtx = st;
	desc.cleanupFn = []( void *raw, int wasCancelled ) {
		auto *s = static_cast<LongjmpTestState *>( raw );
		CHECK( std::this_thread::get_id() == g_ownerThreadId );
		CHECK( wasCancelled == 1 );
		s->groupCleanupCount.fetch_add( 1, std::memory_order_acq_rel );
		/* Chained pin release inside group cleanup proves zero lock inversion. */
		if ( Jobs_PinIsValid( s->chainedPin ) ) {
			CHECK( Jobs_PinRelease( s->chainedPin ) == 0u );
			s->chainedPin = JOB_PIN_INVALID_INIT;
		}
	};

	jobRejectReason_t reject = JOB_REJECT_NONE;
	jobGroup_t localGroupOnSkippedStack = Jobs_SubmitRange( &desc, &reject );
	CHECK( Jobs_GroupIsValid( localGroupOnSkippedStack ) );

	/* Wait until worker is genuinely inside the DLL before jumping! */
	CHECK( WaitUntil( [&]() {
		return st->gate.inFlightCount.load( std::memory_order_acquire ) >= 1u;
	} ) );

	/* Simulate Com_Error -> Q_longjmp skipping this stack frame completely! */
	std::longjmp( st->abortEnv, 1 );
}

/* Isolated POD-only frame for setjmp/longjmp so no C++ destructors exist in
 * skipped frames (zero UB; MSVC still warns C4611 for any setjmp in C++). */
#if defined( _MSC_VER )
#pragma warning( push )
#pragma warning( disable : 4611 )
#endif
static void RunLongjmpAndRecoverPod( LongjmpTestState *st ) {
	if ( setjmp( st->abortEnv ) == 0 ) {
		LongjmpTriggerFrame( st );
		CHECK( false && "longjmp did not jump" );
	} else {
		/* Recovery landing: MUST be allocation-free and idempotent! */
		st->alloc.forbidAllocs.store( true, std::memory_order_release );
		Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
		/* Second call proves idempotency (no double-free, no double-cleanup). */
		Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
		st->alloc.forbidAllocs.store( false, std::memory_order_release );
	}
}
#if defined( _MSC_VER )
#pragma warning( pop )
#endif

void TestLongjmpErrorRecovery() {
	g_currentTestName.store( "TestLongjmpErrorRecovery" );

	auto *st = new LongjmpTestState();
	st->input.assign( 128, 42u );
	st->output.assign( 128, 0u );

	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	cfg.allocator = st->alloc.Make();
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	CHECK( st->mod.Load( g_modulePath ) );
	st->mod.scopeMask = JOB_SCOPE_MASK_RENDERER;
	st->modPin = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, DynamicModule::PinReleaseCallback, &st->mod );
	CHECK( Jobs_PinIsValid( st->modPin ) );
	st->chainedPin = Jobs_PinCreate(
	    JOB_SCOPE_MASK_MAP,
	    []( void *raw ) {
		    auto *s = static_cast<LongjmpTestState *>( raw );
		    s->chainedPinReleased.fetch_add( 1, std::memory_order_acq_rel );
	    },
	    st );
	CHECK( Jobs_PinIsValid( st->chainedPin ) );

	/* Spawn a tiny helper that releases the blocked worker 20ms after cancel becomes visible. */
	std::thread unblocker( [st]() {
		CHECK( WaitUntil( [&]() {
			return st->gate.cancelObservedCount.load( std::memory_order_acquire ) >= 1u;
		} ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		st->gate.releaseGate.store( true, std::memory_order_release );
	} );

	RunLongjmpAndRecoverPod( st );

	unblocker.join();

	CHECK( st->alloc.forbiddenAllocCount.load( std::memory_order_acquire ) == 0u );
	CHECK( st->gate.inFlightCount.load( std::memory_order_acquire ) == 0u );
	CHECK( st->groupCleanupCount.load( std::memory_order_acquire ) == 1 );
	CHECK( st->chainedPinReleased.load( std::memory_order_acquire ) == 1 );
	CHECK( st->cleanupOrder.size() == 3u );
	CHECK( st->cleanupOrder[0] == 3 );
	CHECK( st->cleanupOrder[1] == 2 );
	CHECK( st->cleanupOrder[2] == 1 );
	CHECK( Jobs_ScopeUnreleasedGroupCount( JOB_SCOPE_MASK_ALL ) == 0u );
	CHECK( Jobs_ScopeGroupPinCount( JOB_SCOPE_MASK_ALL ) == 0u );
	CHECK( Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_ALL ) == 0u );

	/* Release owner's module pin -> DLL unloads cleanly on owner thread. */
	CHECK( Jobs_PinRefCount( st->modPin ) == 1u );
	CHECK( Jobs_PinRelease( st->modPin ) == 0u );
	CHECK( st->mod.unloaded.load( std::memory_order_acquire ) == 1u );
	CHECK( st->mod.unloadedOnOwner.load( std::memory_order_acquire ) == 1u );
	CHECK( st->mod.callsAfterUnload.load( std::memory_order_acquire ) == 0u );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_ALL ) == 0u );

	/* Reopen scopes and verify fresh work runs cleanly after recovery (no stuck state). */
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
	std::vector<uint32_t> freshOut( 64, 0u );
	jobRangeDesc_t fresh{};
	Jobs_DefaultRangeDesc( &fresh );
	fresh.scopeMask = JOB_SCOPE_MASK_MAP;
	fresh.priority = JOB_PRIORITY_BACKGROUND; /* exercises non-stuck critical phase too! */
	fresh.count = 64;
	fresh.grain = 8;
	fresh.output = freshOut.data();
	fresh.outputBytes = freshOut.size() * sizeof( uint32_t );
	fresh.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
		auto *out = static_cast<uint32_t *>( ctx->output );
		for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
			out[i] = i + 100u;
		}
		return JOB_STATUS_OK;
	};
	jobGroupResult_t res{};
	CHECK( Jobs_RunRangeSync( &fresh, &res, nullptr ) == JOB_STATUS_OK );
	CHECK( res.canPublish == 1 );
	for ( uint32_t i = 0; i < 64u; ++i ) {
		CHECK( freshOut[i] == i + 100u );
	}

	Jobs_Shutdown();
	CHECK( st->alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
	delete st;
}

/* =========================================================================
 * Deterministic first-failure in serial input order & reversed completion
 * ========================================================================= */

struct ReverseOrderState {
	std::atomic<int32_t> nextAllowedChunk{ 0 };
	uint32_t             totalChunks = 0;
	bool                 injectFailures = false;
	bool                 throwExceptionAtChunk5 = false;
};

jobStatus_t ReverseOrderKernel( jobRangeContext_t *ctx ) {
	auto *st = static_cast<ReverseOrderState *>( ctx->userContext );
	/* Force strict reverse completion order: chunk (N-1) finishes FIRST, chunk 0 LAST! */
	while ( st->nextAllowedChunk.load( std::memory_order_acquire ) !=
	        static_cast<int32_t>( ctx->chunkIndex ) ) {
		std::this_thread::yield();
	}

	auto *out = static_cast<uint32_t *>( ctx->output );
	const auto *in = static_cast<const uint32_t *>( ctx->input );
	for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
		out[i] = in[i] * 3u + 11u;
	}

	/* Allow the previous serial chunk (chunkIndex - 1) to complete next. */
	st->nextAllowedChunk.store( static_cast<int32_t>( ctx->chunkIndex ) - 1, std::memory_order_release );

	if ( st->throwExceptionAtChunk5 && ctx->chunkIndex == 5u ) {
		throw std::runtime_error( "synthetic JOB-03 worker exception" );
	}
	if ( st->injectFailures ) {
		if ( ctx->chunkIndex == 15u ) {
			ctx->failedIndex = ctx->begin + 3u;
			ctx->errorCode = 1500;
			return JOB_STATUS_IO_ERROR;
		}
		if ( ctx->chunkIndex == 9u ) {
			ctx->failedIndex = ctx->begin + 4u;
			ctx->errorCode = 900;
			return JOB_STATUS_CORRUPT_DATA;
		}
		if ( ctx->chunkIndex == 2u ) {
			ctx->failedIndex = ctx->begin + 5u;
			ctx->errorCode = 200;
			return JOB_STATUS_FAILED;
		}
	}
	return JOB_STATUS_OK;
}

void TestReversedCompletionAndFirstFailureOrder() {
	g_currentTestName.store( "TestReversedCompletionAndFirstFailureOrder" );

	constexpr uint32_t kChunks = 16;
	constexpr uint32_t kGrain = 10;
	constexpr uint32_t kCount = kChunks * kGrain;
	std::vector<uint32_t> input( kCount );
	std::vector<uint32_t> serialRef( kCount );
	for ( uint32_t i = 0; i < kCount; ++i ) {
		input[i] = i * 7u + 13u;
		serialRef[i] = input[i] * 3u + 11u;
	}

	/* Test with 4 workers forcing strictly reversed completion order across chunks! */
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 4;
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	/* A. All-OK reversed completion produces identical output to serial reference. */
	{
		/* Use 4 chunks so all 4 workers can hold one chunk each and retire strictly 3->2->1->0. */
		ReverseOrderState st{};
		st.totalChunks = 4;
		st.nextAllowedChunk.store( 3, std::memory_order_release );
		std::vector<uint32_t> output( 40, 0u );

		jobRangeDesc_t desc{};
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = 40;
		desc.grain = 10;
		desc.fn = ReverseOrderKernel;
		desc.input = input.data();
		desc.inputBytes = 40 * sizeof( uint32_t );
		desc.output = output.data();
		desc.outputBytes = 40 * sizeof( uint32_t );
		desc.userContext = &st;

		jobGroupResult_t res{};
		CHECK( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_OK );
		CHECK( res.canPublish == 1 );
		for ( uint32_t i = 0; i < 40u; ++i ) {
			CHECK( output[i] == serialRef[i] );
		}
	}

	/* B. Multiple failures completing strictly in REVERSE serial order (15 -> 9 -> 2).
	 *    Verify deterministic first failure in serial input order: chunk 2, index 25, code 200! */
	{
		/* Non-blocking reverse-delay kernel so 16 chunks work cleanly on 4 workers without deadlock:
		 * lower chunks sleep longer than higher chunks so chunk 15 finishes first and chunk 2 last! */
		struct MultiFailCtx {
			std::atomic<uint32_t> chunk15Done{ 0 };
			std::atomic<uint32_t> chunk9Done{ 0 };
		} mf;

		std::vector<uint32_t> output( kCount, 0u );
		jobRangeDesc_t desc{};
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_FS;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = kCount;
		desc.grain = kGrain;
		desc.input = input.data();
		desc.inputBytes = input.size() * sizeof( uint32_t );
		desc.output = output.data();
		desc.outputBytes = output.size() * sizeof( uint32_t );
		desc.userContext = &mf;
		desc.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			auto *m = static_cast<MultiFailCtx *>( ctx->userContext );
			if ( ctx->chunkIndex == 2u ) {
				/* Delay chunk 2 so chunks 9 and 15 complete first when possible. */
				std::this_thread::sleep_for( std::chrono::milliseconds( 30 ) );
				ctx->failedIndex = ctx->begin + 5u; /* 25 */
				ctx->errorCode = 200;
				return JOB_STATUS_FAILED;
			}
			if ( ctx->chunkIndex == 9u ) {
				std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
				m->chunk9Done.store( 1, std::memory_order_release );
				ctx->failedIndex = ctx->begin + 4u; /* 94 */
				ctx->errorCode = 900;
				return JOB_STATUS_CORRUPT_DATA;
			}
			if ( ctx->chunkIndex == 15u ) {
				m->chunk15Done.store( 1, std::memory_order_release );
				ctx->failedIndex = ctx->begin + 3u; /* 153 */
				ctx->errorCode = 1500;
				return JOB_STATUS_IO_ERROR;
			}
			return JOB_STATUS_OK;
		};

		jobGroupResult_t res{};
		const jobStatus_t st = Jobs_RunRangeSync( &desc, &res, nullptr );
		CHECK( st == JOB_STATUS_FAILED );
		CHECK( res.state == JOB_GROUP_FAILED );
		CHECK( res.status == JOB_STATUS_FAILED );
		CHECK( res.failedChunk == 2u );
		CHECK( res.failedIndex == 25u );
		CHECK( res.errorCode == 200 );
		CHECK( res.canPublish == 0 );
		CHECK( res.failedChunks == 3u );
	}

	/* C. C++ exception thrown inside worker is caught cleanly inside jobs.cpp! */
	{
		jobRangeDesc_t desc{};
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_MAP;
		desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		desc.count = 80;
		desc.grain = 10;
		desc.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			if ( ctx->chunkIndex == 3u ) {
				throw std::runtime_error( "test exception in chunk 3" );
			}
			if ( ctx->chunkIndex == 6u ) {
				ctx->failedIndex = ctx->begin + 2u;
				ctx->errorCode = 600;
				return JOB_STATUS_FAILED;
			}
			return JOB_STATUS_OK;
		};

		jobGroupResult_t res{};
		const jobStatus_t st = Jobs_RunRangeSync( &desc, &res, nullptr );
		CHECK( st == JOB_STATUS_EXCEPTION );
		CHECK( res.state == JOB_GROUP_FAILED );
		CHECK( res.failedChunk == 3u );
		CHECK( res.failedIndex == 30u );
		CHECK( res.canPublish == 0 );
	}

	Jobs_Shutdown();

	/* D. Same multi-failure test in 0-worker inline mode produces identical deterministic error! */
	{
		jobConfig_t zeroCfg{};
		Jobs_DefaultConfig( &zeroCfg );
		zeroCfg.requestedWorkers = 0;
		CHECK( Jobs_Init( &zeroCfg ) == JOB_INIT_OK );
		CHECK( Jobs_WorkerCount() == 0u );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

		jobRangeDesc_t desc{};
		Jobs_DefaultRangeDesc( &desc );
		desc.scopeMask = JOB_SCOPE_MASK_FS;
		desc.count = kCount;
		desc.grain = kGrain;
		desc.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			if ( ctx->chunkIndex == 2u ) {
				ctx->failedIndex = ctx->begin + 5u;
				ctx->errorCode = 200;
				return JOB_STATUS_FAILED;
			}
			if ( ctx->chunkIndex == 9u ) {
				ctx->failedIndex = ctx->begin + 4u;
				ctx->errorCode = 900;
				return JOB_STATUS_CORRUPT_DATA;
			}
			return JOB_STATUS_OK;
		};
		jobGroupResult_t res{};
		CHECK( Jobs_RunRangeSync( &desc, &res, nullptr ) == JOB_STATUS_FAILED );
		CHECK( res.failedChunk == 2u );
		CHECK( res.failedIndex == 25u );
		CHECK( res.errorCode == 200 );
		CHECK( res.canPublish == 0 );
		CHECK( res.ranInline == 1 );
		Jobs_Shutdown();
	}
}

/* =========================================================================
 * Startup failure, partial init, 0-worker zero-alloc, and repeated shutdown
 * ========================================================================= */

void TestStartupFailurePartialInitAndRepeatedStop() {
	g_currentTestName.store( "TestStartupFailurePartialInitAndRepeatedStop" );

	/* 1. Safe operations BEFORE Jobs_Init (all idempotent, allocation-free). */
	Jobs_Shutdown();
	Jobs_Shutdown();
	Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
	Jobs_ScopeClose( JOB_SCOPE_MASK_ALL );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_ALL );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	/* 2. Zero-worker mode performs ZERO heap allocations. */
	{
		TrackingAllocator alloc;
		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 0;
		cfg.allocator = alloc.Make();
		CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
		CHECK( Jobs_WorkerCount() == 0u );
		CHECK( alloc.totalAllocs.load( std::memory_order_acquire ) == 0u );

		/* Repeated Jobs_Init returns ALREADY_INITIALIZED cleanly. */
		CHECK( Jobs_Init( &cfg ) == JOB_INIT_ALREADY_INITIALIZED );

		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
		uint32_t out[16]{};
		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_MAP;
		d.count = 16;
		d.grain = 4;
		d.output = out;
		d.outputBytes = sizeof( out );
		d.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			auto *o = static_cast<uint32_t *>( ctx->output );
			for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
				o[i] = i + 1u;
			}
			return JOB_STATUS_OK;
		};
		jobGroupResult_t res{};
		CHECK( Jobs_RunRangeSync( &d, &res, nullptr ) == JOB_STATUS_OK );
		CHECK( res.ranInline == 1 );
		CHECK( alloc.totalAllocs.load( std::memory_order_acquire ) == 0u );
		for ( uint32_t i = 0; i < 16u; ++i ) {
			CHECK( out[i] == i + 1u );
		}

		Jobs_Shutdown();
		Jobs_Shutdown();
		CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
	}

	/* 3. Fail each startup allocation in turn -> clean fallback to inline + zero leaks! */
	for ( int64_t failIdx = 0; failIdx < 16; ++failIdx ) {
		TrackingAllocator alloc;
		alloc.failAtAllocIndex.store( failIdx, std::memory_order_release );

		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 2;
		cfg.allocator = alloc.Make();

		const jobInitResult_t initRes = Jobs_Init( &cfg );
		if ( initRes == JOB_INIT_OK ) {
			/* Reached past total startup allocation count -> verify clean shutdown and stop sweep. */
			CHECK( Jobs_WorkerCount() == 2u );
			Jobs_Shutdown();
			CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
			break;
		}
		CHECK( initRes == JOB_INIT_FALLBACK_INLINE );
		CHECK( Jobs_WorkerCount() == 0u );
		CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );

		jobStats_t stats{};
		Jobs_GetStats( &stats );
		CHECK( stats.initFallbackReason == JOB_FALLBACK_ALLOC_FAILED );

		/* Verify inline fallback actually executes work safely. */
		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
		uint32_t val = 0;
		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_MAP;
		d.count = 8;
		d.grain = 4;
		d.output = &val;
		d.outputBytes = sizeof( val );
		d.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			*static_cast<uint32_t *>( ctx->output ) += ( ctx->end - ctx->begin );
			return JOB_STATUS_OK;
		};
		CHECK( Jobs_RunRangeSync( &d, nullptr, nullptr ) == JOB_STATUS_OK );
		CHECK( val == 8u );

		/* Repeated shutdown after partial init. */
		Jobs_Shutdown();
		Jobs_Shutdown();
		CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
	}

	/* 4. Fail thread creation at every worker index 0..3 -> already-started workers join cleanly! */
	for ( int32_t failThreadIdx = 0; failThreadIdx < 4; ++failThreadIdx ) {
		TrackingAllocator alloc;
		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.allocator = alloc.Make();
		cfg.failThreadCreateAtIndex = failThreadIdx;

		const jobInitResult_t initRes = Jobs_Init( &cfg );
		CHECK( initRes == JOB_INIT_FALLBACK_INLINE );
		CHECK( Jobs_WorkerCount() == 0u );

		jobStats_t stats{};
		Jobs_GetStats( &stats );
		CHECK( stats.initFallbackReason == JOB_FALLBACK_THREAD_CREATE_FAILED );

		Jobs_Shutdown();
		Jobs_Shutdown();
		CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
	}

	/* 5. Quit (Jobs_Shutdown) while workers are actively blocked inside a loaded DLL!
	 *    Verify Jobs_Shutdown wakes & joins all workers BEFORE releasing pins / unloading DLL. */
	{
		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 2;
		CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

		DynamicModule mod;
		mod.scopeMask = JOB_SCOPE_MASK_RENDERER;
		CHECK( mod.Load( g_modulePath ) );
		jobPin_t pin = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, DynamicModule::PinReleaseCallback, &mod );
		CHECK( Jobs_PinIsValid( pin ) );

		HostGateState gate;
		gate.module = &mod;
		gate.blockWorkers.store( true, std::memory_order_release );
		jobTestModBatch_t batch{};
		batch.moduleTag = 0x99u;
		batch.failAtChunk = JOB_INDEX_NONE;
		batch.hooks = gate.Hooks();

		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_RENDERER;
		d.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		d.count = 64;
		d.grain = 16;
		d.fn = mod.api.rangeCallback;
		d.userContext = &batch;
		d.pins[0] = pin;
		d.pinCount = 1;

		jobGroup_t g = Jobs_SubmitRange( &d, nullptr );
		CHECK( Jobs_GroupIsValid( g ) );
		CHECK( WaitUntil( [&]() {
			return gate.inFlightCount.load( std::memory_order_acquire ) >= 1u;
		} ) );

		std::thread unblocker( [&]() {
			CHECK( WaitUntil( [&]() {
				return gate.cancelObservedCount.load( std::memory_order_acquire ) >= 1u;
			} ) );
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
			gate.releaseGate.store( true, std::memory_order_release );
		} );

		/* Quit wakes, cancels, drains, and joins all workers BEFORE owner unloads the DLL! */
		Jobs_Shutdown();
		unblocker.join();

		CHECK( gate.inFlightCount.load( std::memory_order_acquire ) == 0u );
		CHECK( Jobs_PinWorkerRefCount( pin ) == 0u );
		CHECK( Jobs_PinRefCount( pin ) == 1u );
		CHECK( mod.unloaded.load( std::memory_order_acquire ) == 0u );
		/* Now that all workers are joined, owner releases its final pin and unloads the DLL. */
		CHECK( Jobs_PinRelease( pin ) == 0u );
		CHECK( mod.unloaded.load( std::memory_order_acquire ) == 1u );
		CHECK( mod.unloadedOnOwner.load( std::memory_order_acquire ) == 1u );
		CHECK( mod.callsAfterUnload.load( std::memory_order_acquire ) == 0u );
		/* Repeated shutdown is a clean no-op. */
		Jobs_Shutdown();
	}
}

/* =========================================================================
 * Enforceable worker/kernel boundary guards
 * ========================================================================= */

struct ViolationCapture {
	std::mutex               mu;
	std::vector<std::string> interfaces;

	static void Handler( const char *iface, void *userData ) {
		auto *cap = static_cast<ViolationCapture *>( userData );
		std::lock_guard<std::mutex> lock( cap->mu );
		cap->interfaces.emplace_back( iface ? iface : "(null)" );
	}
};

void TestWorkerThreadGuards() {
	g_currentTestName.store( "TestWorkerThreadGuards" );

	static const char *kForbiddenIfaces[] = {
	    "VM_Call", "Cvar_Get", "Com_Printf", "FS_ReadFile", "Hunk_Alloc",
	    "Z_Malloc", "va", "RendererImport", "OpenAL", "Com_Error"
	};

	ViolationCapture cap;
	Jobs_SetThreadViolationHandler( ViolationCapture::Handler, &cap );

	/* 1. Multi-worker mode: workers trip guard; owner outside kernel & non-job threads do NOT. */
	{
		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 2;
		CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

		/* Owner outside kernel -> 0 violations. */
		CHECK( Jobs_IsWorkerThread() == 0 );
		CHECK( Jobs_InKernelContext() == 0 );
		for ( const char *iface : kForbiddenIfaces ) {
			Jobs_AssertOwnerThread( iface );
		}
		CHECK( cap.interfaces.empty() );

		/* Non-job background thread (simulates Steam/WebUI/ZMQ/audio) -> 0 violations! */
		std::thread nonJobThread( []() {
			CHECK( Jobs_IsWorkerThread() == 0 );
			CHECK( Jobs_InKernelContext() == 0 );
			for ( const char *iface : kForbiddenIfaces ) {
				Jobs_AssertOwnerThread( iface );
			}
		} );
		nonJobThread.join();
		CHECK( cap.interfaces.empty() );

		/* Worker thread calling forbidden engine interfaces + real va() + nested SubmitRange -> caught! */
		Q_SetVaOwnerThreadGuard( Jobs_AssertOwnerThread );
		/* Owner thread outside kernel calling real va() -> 0 violations. */
		(void)va( "owner_ok_%d", 1 );
		CHECK( cap.interfaces.empty() );

		std::atomic<int> nestedRejectWorker{ 0 };
		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_MAP;
		d.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
		d.count = 1;
		d.grain = 1;
		d.userContext = &nestedRejectWorker;
		d.fn = []( jobRangeContext_t *ctx ) -> jobStatus_t {
			CHECK( Jobs_IsWorkerThread() == 1 );
			CHECK( Jobs_InKernelContext() == 1 );
			for ( const char *iface : kForbiddenIfaces ) {
				Jobs_AssertOwnerThread( iface );
			}
			/* Calling real q_shared.c va() from a worker trips the registered guard! */
			(void)va( "illegal_worker_va_%u", ctx->begin );
			/* Workers must never submit child jobs (acyclic dependency rule). */
			jobRangeDesc_t nested{};
			Jobs_DefaultRangeDesc( &nested );
			nested.scopeMask = JOB_SCOPE_MASK_MAP;
			nested.count = 1;
			nested.grain = 1;
			nested.fn = []( jobRangeContext_t * ) -> jobStatus_t { return JOB_STATUS_OK; };
			jobRejectReason_t rej = JOB_REJECT_NONE;
			jobGroup_t ng = Jobs_SubmitRange( &nested, &rej );
			CHECK( !Jobs_GroupIsValid( ng ) );
			if ( rej == JOB_REJECT_WORKER_THREAD ) {
				static_cast<std::atomic<int> *>( ctx->userContext )->store( 1, std::memory_order_release );
			}
			return JOB_STATUS_OK;
		};
		CHECK( Jobs_RunRangeSync( &d, nullptr, nullptr ) == JOB_STATUS_OK );
		CHECK( nestedRejectWorker.load( std::memory_order_acquire ) == 1 );
		const size_t baseCount = sizeof( kForbiddenIfaces ) / sizeof( kForbiddenIfaces[0] );
		CHECK( cap.interfaces.size() == baseCount + 2u );
		CHECK( cap.interfaces[baseCount] == "va" );
		CHECK( cap.interfaces[baseCount + 1u] == "Jobs_SubmitRange" );
		Q_SetVaOwnerThreadGuard( nullptr );

		jobStats_t stats{};
		Jobs_GetStats( &stats );
		CHECK( stats.ownerGuardViolations == cap.interfaces.size() );

		Jobs_Shutdown();
	}

	/* 2. Zero-worker inline mode: Jobs_InKernelContext() still catches forbidden calls! */
	{
		cap.interfaces.clear();
		jobConfig_t cfg{};
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 0;
		CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_MAP;
		d.count = 4;
		d.grain = 4;
		d.fn = []( jobRangeContext_t * ) -> jobStatus_t {
			CHECK( Jobs_IsWorkerThread() == 0 );
			CHECK( Jobs_InKernelContext() == 1 );
			Jobs_AssertOwnerThread( "va" );
			Jobs_AssertOwnerThread( "Cvar_Get" );
			return JOB_STATUS_OK;
		};
		CHECK( Jobs_RunRangeSync( &d, nullptr, nullptr ) == JOB_STATUS_OK );
		CHECK( cap.interfaces.size() == 2u );
		CHECK( cap.interfaces[0] == "va" );
		CHECK( cap.interfaces[1] == "Cvar_Get" );
		CHECK( Jobs_InKernelContext() == 0 );

		Jobs_Shutdown();
	}

	Jobs_SetThreadViolationHandler( nullptr, nullptr );
}

/* =========================================================================
 * 100-cycle rapid mixed lifecycle stress test (zero leaks / zero growth)
 * ========================================================================= */

void TestHundredLifecycleCyclesNoLeaks() {
	g_currentTestName.store( "TestHundredLifecycleCyclesNoLeaks" );

	TrackingAllocator alloc;
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 2;
	cfg.allocator = alloc.Make();
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	const int64_t steadyAllocsAfterWarmup = alloc.liveAllocs.load( std::memory_order_acquire );
	std::vector<uint32_t> input( 64, 7u );
	std::vector<uint32_t> output( 64, 0u );

	for ( int cycle = 0; cycle < 100; ++cycle ) {
		DynamicModule mod;
		CHECK( mod.Load( g_modulePath ) );
		jobPin_t pin = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, DynamicModule::PinReleaseCallback, &mod );
		CHECK( Jobs_PinIsValid( pin ) );

		HostGateState gate;
		gate.module = &mod;
		jobTestModBatch_t batch{};
		batch.moduleTag = static_cast<uint32_t>( cycle + 1 );
		batch.failAtChunk = JOB_INDEX_NONE;
		batch.hooks = gate.Hooks();

		jobRangeDesc_t d{};
		Jobs_DefaultRangeDesc( &d );
		d.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_FS | JOB_SCOPE_MASK_RENDERER;
		d.priority = ( cycle % 2 == 0 ) ? JOB_PRIORITY_LOAD : JOB_PRIORITY_FOREGROUND;
		d.count = 64;
		d.grain = 16;
		d.fn = mod.api.rangeCallback;
		d.input = input.data();
		d.inputBytes = input.size() * sizeof( uint32_t );
		d.output = output.data();
		d.outputBytes = output.size() * sizeof( uint32_t );
		d.userContext = &batch;
		d.pins[0] = pin;
		d.pinCount = 1;

		jobGroup_t g = Jobs_SubmitRange( &d, nullptr );
		CHECK( Jobs_GroupIsValid( g ) );

		if ( cycle % 3 == 0 ) {
			/* Mid-flight invalidation: pure-list + disconnect + vid_restart */
			Jobs_ScopeClose( JOB_SCOPE_MASK_FS | JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_RENDERER );
			Jobs_ScopeDrain( JOB_SCOPE_MASK_FS | JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_RENDERER );
			CHECK( Jobs_GroupCanPublish( g ) == 0 );
			CHECK( Jobs_Release( g ) == 1 );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_FS | JOB_SCOPE_MASK_CONNECTION | JOB_SCOPE_MASK_RENDERER );
		} else {
			jobGroupResult_t res{};
			CHECK( Jobs_Wait( g, &res ) == JOB_GROUP_COMPLETED );
			CHECK( res.canPublish == 1 );
			CHECK( Jobs_Release( g ) == 1 );
			Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
			Jobs_ScopeDrain( JOB_SCOPE_MASK_RENDERER );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );
		}

		CHECK( Jobs_PinRelease( pin ) == 0u );
		CHECK( mod.unloaded.load( std::memory_order_acquire ) == 1u );
		CHECK( mod.callsAfterUnload.load( std::memory_order_acquire ) == 0u );
		CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_ALL ) == 0u );
		CHECK( Jobs_ScopeUnreleasedGroupCount( JOB_SCOPE_MASK_ALL ) == 0u );
		CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == steadyAllocsAfterWarmup );
	}

	jobStats_t stats{};
	Jobs_GetStats( &stats );
	CHECK( stats.currentActivePins == 0u );
	CHECK( stats.currentQueueDepth == 0u );
	CHECK( stats.currentReservedBytes == 0u );

	Jobs_Shutdown();
	CHECK( alloc.liveAllocs.load( std::memory_order_acquire ) == 0 );
}

void TestStaleHandlesAndZeroWorkerTransitions() {
	g_currentTestName.store( "TestStaleHandlesAndZeroWorkerTransitions" );

	TrackingAllocator alloc;
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = 0;
	cfg.maxGroups = 2;
	cfg.maxPins = 2;
	cfg.allocator = alloc.Make();
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	CHECK( Jobs_WorkerCount() == 0u );
	CHECK( alloc.totalAllocs.load( std::memory_order_acquire ) == 0u );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );

	/* Stale pin & cleanup handles must NEVER affect recycled slots. */
	int releasedA = 0, releasedB = 0;
	auto incPin = []( void *ctx ) { ++( *static_cast<int *>( ctx ) ); };
	jobPin_t pinA = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, incPin, &releasedA );
	CHECK( Jobs_PinIsValid( pinA ) );
	CHECK( Jobs_PinRelease( pinA ) == 0u );
	CHECK( releasedA == 1 );
	/* Releasing stale pinA again is a no-op. */
	CHECK( Jobs_PinRelease( pinA ) == 0u );
	CHECK( releasedA == 1 );

	jobPin_t pinB = Jobs_PinCreate( JOB_SCOPE_MASK_RENDERER, incPin, &releasedB );
	CHECK( Jobs_PinIsValid( pinB ) );
	CHECK( Jobs_PinRetain( pinA ) == 0 );
	CHECK( Jobs_PinRelease( pinA ) == 0u );
	CHECK( releasedB == 0 );
	CHECK( Jobs_PinRefCount( pinB ) == 1u );
	CHECK( Jobs_PinRelease( pinB ) == 0u );
	CHECK( releasedB == 1 );

	/* Stale cleanup handle must not unregister a newer slot occupant. */
	int cleanA = 0, cleanB = 0;
	auto incClean = []( void *ctx ) { ++( *static_cast<int *>( ctx ) ); };
	jobCleanupHandle_t cA = Jobs_RegisterCleanup( JOB_SCOPE_MASK_FS, incClean, &cleanA );
	CHECK( Jobs_CleanupIsValid( cA ) );
	CHECK( Jobs_UnregisterCleanup( cA ) == 1 );
	CHECK( Jobs_UnregisterCleanup( cA ) == 0 );
	jobCleanupHandle_t cB = Jobs_RegisterCleanup( JOB_SCOPE_MASK_FS, incClean, &cleanB );
	CHECK( Jobs_CleanupIsValid( cB ) );
	CHECK( Jobs_UnregisterCleanup( cA ) == 0 );
	Jobs_QuiesceForError( JOB_SCOPE_MASK_FS );
	CHECK( cleanA == 0 );
	CHECK( cleanB == 1 );

	/* 0-worker closed-scope rejection & pure-list generation invalidation (still 0 allocs!). */
	Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	jobScopeSnapshot_t snap{};
	CHECK( Jobs_GetScopeSnapshot( JOB_SCOPE_MASK_FS, &snap ) == 1 );
	CHECK( Jobs_ScopeSnapshotValid( &snap ) == 1 );
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );
	jobRangeDesc_t d{};
	Jobs_DefaultRangeDesc( &d );
	d.scopeMask = JOB_SCOPE_MASK_FS;
	d.count = 8;
	d.grain = 4;
	d.fn = []( jobRangeContext_t * ) -> jobStatus_t { return JOB_STATUS_OK; };
	jobRejectReason_t rej = JOB_REJECT_NONE;
	CHECK( !Jobs_GroupIsValid( Jobs_SubmitRange( &d, &rej ) ) );
	CHECK( rej == JOB_REJECT_SCOPE_CLOSED );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	CHECK( Jobs_ScopeSnapshotValid( &snap ) == 0 );
	CHECK( alloc.totalAllocs.load( std::memory_order_acquire ) == 0u );

	Jobs_Shutdown();
}

} // namespace

int main( int argc, char **argv ) {
	g_ownerThreadId = std::this_thread::get_id();
	if ( argc < 2 || argv[1] == nullptr || argv[1][0] == '\0' ) {
		std::fprintf( stderr, "usage: %s <path-to-job_scope_callback_module>\n",
		              ( argc > 0 && argv[0] ) ? argv[0] : "job_scope_lifecycle_tests" );
		return 2;
	}
	g_modulePath = argv[1];

	{
		TestWatchdog watchdog( 45 );

		TestStartupFailurePartialInitAndRepeatedStop();
		TestStaleHandlesAndZeroWorkerTransitions();
		TestWorkerThreadGuards();
		TestReversedCompletionAndFirstFailureOrder();
		TestLongjmpErrorRecovery();
		TestAllTransitionsMatrix();
		TestHundredLifecycleCyclesNoLeaks();
	}

	std::printf( "JOB-03 lifecycle tests passed (all transitions x 3 pause points, DLL pin/unload, "
	             "Q_longjmp recovery, first-failure order, startup failures, thread guards, 100-cycle stress).\n" );
	return 0;
}
