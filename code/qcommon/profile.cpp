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

#include "profile.h"

#ifndef COM_PROFILE_STANDALONE
extern "C" {
#include "q_shared.h"
#include "qcommon.h"
}
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

extern "C" {
volatile uint32_t com_profileEnabledFlag = 0u;
}

namespace {

constexpr uint32_t kSlotFree     = 0u;
constexpr uint32_t kSlotClaiming = 1u;
constexpr uint32_t kSlotReady    = 2u;

struct RingSlot {
	std::atomic<uint32_t> seq{ 0u };
	comProfileSpan_t span{};
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct alignas(64) ThreadBuffer {
	std::atomic<uint32_t> state{ kSlotFree };
	std::atomic<uint32_t> slotGen{ 0u };
	std::atomic<uint32_t> activeWriter{ 0u };
	std::atomic<uint32_t> exitedGen{ 0u };
	uint32_t slotIndex = 0u;
	uint32_t threadId = 0u;
	uint32_t capacity = 0u;
	uint32_t mask = 0u;
	RingSlot *ring = nullptr;
	std::atomic<uint64_t> writeSeq{ 0u };
	std::atomic<uint64_t> droppedOverflow{ 0u };
	uint64_t localSpanSeq = 0u;
	uint64_t stack[COM_PROFILE_MAX_STACK_DEPTH]{};
	uint32_t stackDepth = 0u;
	uint32_t threadViewId = 0u;
	uint32_t seenResetEpoch = 0u;
	char threadName[32]{};
};

struct ProfileState {
	std::mutex controlMutex;
	std::atomic<uint32_t> enabledMode{ 0u };
	std::atomic<uint32_t> configuredCapacity{ COM_PROFILE_DEFAULT_RING_SPANS };
	std::atomic<uint32_t> resetEpoch{ 1u };
	std::atomic<uint64_t> currentFrameId{ 0u };
	std::atomic<uint64_t> currentTickId{ 0u };
	std::atomic<uint64_t> currentLoadId{ 0u };
	std::atomic<uint64_t> nextLoadId{ 0u };
	std::atomic<uint64_t> droppedNoSlot{ 0u };
	std::atomic<uint64_t> droppedTorn{ 0u };
	std::atomic<uint32_t> logicalThreadCounter{ 0u };
	std::atomic<uint32_t> shutdownFlag{ 0u };
	comProfileToken_t activeLoadToken{};
	uint64_t activeLoadTokenId = 0u;
	uint32_t activeLoadThreadId = 0u;
	ThreadBuffer slots[COM_PROFILE_MAX_THREADS];
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

static ProfileState g_prof;

#ifndef COM_PROFILE_STANDALONE
static cvar_t *com_profile = nullptr;
static cvar_t *com_profileBufferSpans = nullptr;
static cvar_t *com_profileFile = nullptr;
static bool g_commandsRegistered = false;
#endif

static uint32_t ClampAndRoundCapacity( uint32_t requested ) {
	if ( requested < COM_PROFILE_MIN_RING_SPANS ) {
		requested = COM_PROFILE_MIN_RING_SPANS;
	} else if ( requested > COM_PROFILE_MAX_RING_SPANS ) {
		requested = COM_PROFILE_MAX_RING_SPANS;
	}
	uint32_t pow2 = COM_PROFILE_MIN_RING_SPANS;
	while ( pow2 < requested && pow2 < COM_PROFILE_MAX_RING_SPANS ) {
		pow2 <<= 1u;
	}
	return pow2;
}

static uint32_t GetCurrentOsThreadId() {
#ifdef _WIN32
	return static_cast<uint32_t>( GetCurrentThreadId() );
#elif defined(__linux__)
	return static_cast<uint32_t>( syscall( SYS_gettid ) );
#elif defined(__APPLE__)
	uint64_t tid = 0;
	pthread_threadid_np( nullptr, &tid );
	return static_cast<uint32_t>( tid & 0xFFFFFFFFu );
#else
	return g_prof.logicalThreadCounter.fetch_add( 1u, std::memory_order_relaxed ) + 1u;
#endif
}

static void CopyBoundedString( char *dst, size_t dstSize, const char *src ) {
	if ( !dst || dstSize == 0u ) {
		return;
	}
	if ( !src ) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0u;
	while ( i + 1u < dstSize && src[i] != '\0' ) {
		dst[i] = src[i];
		++i;
	}
	dst[i] = '\0';
}

static const char *ExtractBaseName( const char *path ) {
	if ( !path ) {
		return "";
	}
	const char *last = path;
	for ( const char *p = path; *p != '\0'; ++p ) {
		if ( *p == '/' || *p == '\\' ) {
			last = p + 1;
		}
	}
	return last;
}

struct ThreadSlotHandle {
	ThreadBuffer *slot = nullptr;
	uint32_t gen = 0u;
};

/* Pure POD TLS cache: zero dynamic __cxa_thread_atexit guard overhead on hot path. */
static thread_local ThreadSlotHandle tls_handle;

static constexpr uint32_t kExitCookieGenMask = 0x03FFFFFFu;
static constexpr uint32_t kExitCookieSlotMask = 0x3Fu;

static void *PackThreadExitCookie( uint32_t slotIdx, uint32_t gen ) {
	const uintptr_t bits =
		( static_cast<uintptr_t>( gen & kExitCookieGenMask ) << 6 ) |
		static_cast<uintptr_t>( slotIdx & kExitCookieSlotMask );
	return reinterpret_cast<void *>( bits );
}

static void MarkThreadExitFromCookie( void *cookie ) {
	/*
	 * Lock-free exit marker: on Windows, FLS callbacks run during thread exit
	 * without touching C++ runtime TLS destructors (safe on MSVC and MinGW32
	 * static builds, and never acquires a mutex under the OS loader lock).
	 */
	if ( !cookie ) {
		return;
	}
	if ( g_prof.shutdownFlag.load( std::memory_order_acquire ) != 0u ) {
		return;
	}
	const uintptr_t bits = reinterpret_cast<uintptr_t>( cookie );
	const uint32_t slotIdx = static_cast<uint32_t>( bits & kExitCookieSlotMask );
	const uint32_t tagGen = static_cast<uint32_t>( ( bits >> 6 ) & kExitCookieGenMask );
	if ( slotIdx >= COM_PROFILE_MAX_THREADS || tagGen == 0u ) {
		return;
	}
	ThreadBuffer &slot = g_prof.slots[slotIdx];
	const uint32_t curGen = slot.slotGen.load( std::memory_order_acquire );
	if ( ( curGen & kExitCookieGenMask ) == tagGen ) {
		slot.exitedGen.store( curGen, std::memory_order_release );
	}
}

#ifdef _WIN32
static constexpr DWORD kProfileFlsInvalid = static_cast<DWORD>( 0xFFFFFFFFu );
typedef VOID ( WINAPI *ProfileFlsCallbackFn )( PVOID );
typedef DWORD ( WINAPI *ProfileFlsAllocFn )( ProfileFlsCallbackFn );
typedef BOOL ( WINAPI *ProfileFlsSetValueFn )( DWORD, PVOID );

static std::once_flag g_exitFlsOnce;
static DWORD g_exitFlsIndex = kProfileFlsInvalid;
static ProfileFlsSetValueFn g_flsSetValueFn = nullptr;

static VOID WINAPI OnThreadExitFls( PVOID flsData ) {
	MarkThreadExitFromCookie( flsData );
}

static void RegisterThreadExitHook( uint32_t slotIdx, uint32_t gen ) {
	std::call_once( g_exitFlsOnce, []() {
		HMODULE kernel32 = GetModuleHandleA( "kernel32.dll" );
		if ( !kernel32 ) {
			return;
		}
		auto allocFn = reinterpret_cast<ProfileFlsAllocFn>(
			reinterpret_cast<void *>( GetProcAddress( kernel32, "FlsAlloc" ) ) );
		auto setFn = reinterpret_cast<ProfileFlsSetValueFn>(
			reinterpret_cast<void *>( GetProcAddress( kernel32, "FlsSetValue" ) ) );
		if ( allocFn && setFn ) {
			const DWORD idx = allocFn( OnThreadExitFls );
			if ( idx != kProfileFlsInvalid ) {
				g_flsSetValueFn = setFn;
				g_exitFlsIndex = idx;
			}
		}
	} );
	if ( g_exitFlsIndex != kProfileFlsInvalid && g_flsSetValueFn ) {
		(void)g_flsSetValueFn( g_exitFlsIndex, PackThreadExitCookie( slotIdx, gen ) );
	}
}
#else
static std::once_flag g_exitKeyOnce;
static pthread_key_t g_exitKey;
static bool g_exitKeyReady = false;

static void OnThreadExitPthread( void *data ) {
	MarkThreadExitFromCookie( data );
}

static void RegisterThreadExitHook( uint32_t slotIdx, uint32_t gen ) {
	std::call_once( g_exitKeyOnce, []() {
		if ( pthread_key_create( &g_exitKey, OnThreadExitPthread ) == 0 ) {
			g_exitKeyReady = true;
		}
	} );
	if ( g_exitKeyReady ) {
		pthread_setspecific( g_exitKey, PackThreadExitCookie( slotIdx, gen ) );
	}
}
#endif

static ThreadBuffer *AcquireOrRegisterThreadBuffer() {
	if ( tls_handle.slot != nullptr ) {
		if ( tls_handle.slot->slotGen.load( std::memory_order_acquire ) == tls_handle.gen &&
			tls_handle.slot->state.load( std::memory_order_acquire ) == kSlotReady ) {
			return tls_handle.slot;
		}
		tls_handle.slot = nullptr;
		tls_handle.gen = 0u;
	}

	if ( g_prof.shutdownFlag.load( std::memory_order_acquire ) != 0u ) {
		return nullptr;
	}

	const uint32_t cap = g_prof.configuredCapacity.load( std::memory_order_acquire );
	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		ThreadBuffer &slot = g_prof.slots[i];
		uint32_t expected = kSlotFree;
		if ( !slot.state.compare_exchange_strong( expected, kSlotClaiming,
				std::memory_order_acq_rel, std::memory_order_relaxed ) ) {
			continue;
		}
		if ( g_prof.shutdownFlag.load( std::memory_order_acquire ) != 0u ) {
			slot.state.store( kSlotFree, std::memory_order_release );
			return nullptr;
		}

		RingSlot *ring = new ( std::nothrow ) RingSlot[cap];
		if ( !ring ) {
			slot.state.store( kSlotFree, std::memory_order_release );
			g_prof.droppedNoSlot.fetch_add( 1u, std::memory_order_relaxed );
			return nullptr;
		}

		uint32_t newGen = slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel ) + 1u;
		if ( ( newGen & kExitCookieGenMask ) == 0u ) {
			newGen = slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel ) + 1u;
		}
		slot.slotIndex = i + 1u;
		slot.threadId = GetCurrentOsThreadId();
		slot.capacity = cap;
		slot.mask = cap - 1u;
		slot.ring = ring;
		slot.writeSeq.store( 0u, std::memory_order_relaxed );
		slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
		slot.exitedGen.store( 0u, std::memory_order_release );
		slot.activeWriter.store( 0u, std::memory_order_relaxed );
		slot.localSpanSeq = 0u;
		slot.stackDepth = 0u;
		slot.threadViewId = 0u;
		slot.seenResetEpoch = g_prof.resetEpoch.load( std::memory_order_acquire );
		std::snprintf( slot.threadName, sizeof( slot.threadName ), "tid-%u", slot.threadId );

		slot.state.store( kSlotReady, std::memory_order_release );
		tls_handle.slot = &slot;
		tls_handle.gen = newGen;
		RegisterThreadExitHook( i, newGen );
		return &slot;
	}

	g_prof.droppedNoSlot.fetch_add( 1u, std::memory_order_relaxed );
	return nullptr;
}

static void WaitAllActiveWritersIdle() {
	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		ThreadBuffer &slot = g_prof.slots[i];
		while ( slot.state.load( std::memory_order_seq_cst ) == kSlotClaiming ||
			slot.activeWriter.load( std::memory_order_seq_cst ) != 0u ) {
			std::this_thread::yield();
		}
	}
}

struct ScopedCapturePause {
	uint32_t savedMode = 0u;
	bool active = false;

	void Pause() {
		savedMode = g_prof.enabledMode.exchange( 0u, std::memory_order_seq_cst );
		com_profileEnabledFlag = 0u;
		WaitAllActiveWritersIdle();
		active = true;
	}

	void Resume() {
		if ( !active ) {
			return;
		}
		g_prof.enabledMode.store( savedMode, std::memory_order_seq_cst );
		com_profileEnabledFlag = savedMode;
		active = false;
	}

	~ScopedCapturePause() {
		Resume();
	}
};

static uint64_t NextSpanIdForSlot( ThreadBuffer *slot ) {
	slot->localSpanSeq++;
	const uint64_t tag = ( static_cast<uint64_t>( slot->slotIndex & 0xFFu ) << 56 ) |
		( static_cast<uint64_t>( slot->slotGen.load( std::memory_order_relaxed ) & 0xFFFFu ) << 40 );
	return tag | ( slot->localSpanSeq & 0xFFFFFFFFFFULL );
}

static void SyncSlotResetEpoch( ThreadBuffer *slot ) {
	const uint32_t epoch = g_prof.resetEpoch.load( std::memory_order_acquire );
	if ( slot->seenResetEpoch != epoch ) {
		slot->stackDepth = 0u;
		slot->seenResetEpoch = epoch;
	}
}

static void CommitSpanToSlot( ThreadBuffer *slot, const comProfileSpan_t &span ) {
	const uint64_t pos = slot->writeSeq.load( std::memory_order_relaxed );
	const uint32_t idx = static_cast<uint32_t>( pos & slot->mask );
	RingSlot &entry = slot->ring[idx];

	const uint32_t oldSeq = entry.seq.load( std::memory_order_relaxed );
	entry.seq.store( oldSeq + 1u, std::memory_order_release );
	entry.span = span;
	entry.seq.store( oldSeq + 2u, std::memory_order_release );

	if ( pos >= slot->capacity ) {
		slot->droppedOverflow.fetch_add( 1u, std::memory_order_relaxed );
	}
	slot->writeSeq.store( pos + 1u, std::memory_order_release );
}

static void CollectSnapshotLocked( std::vector<comProfileSpan_t> &outSpans, comProfileStats_t &outStats ) {
	std::memset( &outStats, 0, sizeof( outStats ) );
	outStats.enabled = g_prof.enabledMode.load( std::memory_order_acquire );
	outStats.ringCapacityPerThread = g_prof.configuredCapacity.load( std::memory_order_acquire );
	outStats.currentFrameId = g_prof.currentFrameId.load( std::memory_order_acquire );
	outStats.currentTickId = g_prof.currentTickId.load( std::memory_order_acquire );
	outStats.currentLoadId = g_prof.currentLoadId.load( std::memory_order_acquire );
	outStats.droppedNoSlot = g_prof.droppedNoSlot.load( std::memory_order_acquire );

	uint64_t tornCount = g_prof.droppedTorn.load( std::memory_order_acquire );
	uint64_t overflowCount = 0u;
	uint64_t totalRecorded = 0u;
	uint32_t registeredThreads = 0u;
	uint32_t activeThreads = 0u;

	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		const ThreadBuffer &slot = g_prof.slots[i];
		if ( slot.state.load( std::memory_order_acquire ) != kSlotReady || !slot.ring ) {
			continue;
		}
		registeredThreads++;
		if ( slot.exitedGen.load( std::memory_order_acquire ) != slot.slotGen.load( std::memory_order_acquire ) ) {
			activeThreads++;
		}
		const uint64_t end = slot.writeSeq.load( std::memory_order_acquire );
		const uint64_t cap = slot.capacity;
		const uint64_t begin = ( end > cap ) ? ( end - cap ) : 0u;
		const uint64_t slotOverflow = ( std::max )( begin,
			slot.droppedOverflow.load( std::memory_order_acquire ) );
		totalRecorded += end;
		overflowCount += slotOverflow;

		for ( uint64_t s = begin; s < end; ++s ) {
			const RingSlot &entry = slot.ring[static_cast<uint32_t>( s & slot.mask )];
			const uint32_t seq1 = entry.seq.load( std::memory_order_acquire );
			comProfileSpan_t copy = entry.span;
			const uint32_t seq2 = entry.seq.load( std::memory_order_acquire );
			if ( seq1 == seq2 && ( seq1 & 1u ) == 0u ) {
				outSpans.push_back( copy );
			} else {
				tornCount++;
			}
		}
	}

	outStats.registeredThreads = registeredThreads;
	outStats.activeThreads = activeThreads;
	outStats.totalRecorded = totalRecorded;
	outStats.droppedOverflow = overflowCount;
	outStats.droppedTorn = tornCount;
	outStats.totalDropped = overflowCount + outStats.droppedNoSlot + tornCount;

	std::stable_sort( outSpans.begin(), outSpans.end(),
		[]( const comProfileSpan_t &a, const comProfileSpan_t &b ) {
			if ( a.startNs != b.startNs ) {
				return a.startNs < b.startNs;
			}
			return a.spanId < b.spanId;
		} );
}

static int64_t SafeDurationNs( const comProfileSpan_t &s ) {
	if ( s.endNs <= s.startNs ) {
		return 0;
	}
	return s.endNs - s.startNs;
}

static int64_t PercentileSorted( const std::vector<int64_t> &sorted, double p ) {
	if ( sorted.empty() ) {
		return 0;
	}
	if ( p <= 0.0 ) {
		return sorted.front();
	}
	if ( p >= 100.0 ) {
		return sorted.back();
	}
	const double rank = ( p / 100.0 ) * static_cast<double>( sorted.size() - 1u );
	const size_t idx = static_cast<size_t>( rank + 0.5 );
	return sorted[( std::min )( idx, sorted.size() - 1u )];
}

struct StageAggregate {
	uint16_t category = 0u;
	std::string name;
	uint64_t count = 0u;
	int64_t totalNs = 0;
	int64_t selfNs = 0;
	int64_t waitNs = 0;
	int64_t commitNs = 0;
	int64_t pacingNs = 0;
	int64_t gpuWaitNs = 0;
	int64_t blockingIoNs = 0;
	uint64_t items = 0u;
	uint64_t bytes = 0u;
	uint64_t errorCount = 0u;
	uint64_t fallbackCount = 0u;
	uint64_t cancelledCount = 0u;
	std::vector<int64_t> durations;
	int64_t minNs = 0;
	int64_t medianNs = 0;
	int64_t p95Ns = 0;
	int64_t p99Ns = 0;
	int64_t maxNs = 0;
};

struct ChainNodeSummary {
	uint64_t spanId = 0u;
	uint64_t parentSpanId = 0u;
	uint64_t dependencySpanId = 0u;
	uint32_t threadId = 0u;
	uint16_t category = 0u;
	uint16_t outcome = 0u;
	int64_t durationNs = 0;
	int64_t waitNs = 0;
	int64_t commitNs = 0;
	uint32_t items = 0u;
	uint64_t bytes = 0u;
	std::string name;
	std::string detail;
};

struct CriticalChainReport {
	bool present = false;
	std::string kind;
	uint64_t groupId = 0u;
	uint64_t sampleCount = 0u;
	int64_t wallSpanNs = 0;
	int64_t chainTotalNs = 0;
	bool usedExplicitDependencies = false;
	std::vector<ChainNodeSummary> chain;
};

static std::vector<StageAggregate> BuildStageAggregates( const std::vector<comProfileSpan_t> &spans ) {
	std::unordered_map<uint64_t, int64_t> childDurByParent;
	childDurByParent.reserve( spans.size() );
	for ( const comProfileSpan_t &s : spans ) {
		if ( s.parentSpanId != 0u && s.parentSpanId != s.spanId ) {
			childDurByParent[s.parentSpanId] += SafeDurationNs( s );
		}
	}

	std::map<std::pair<uint16_t, std::string>, StageAggregate> byKey;
	for ( const comProfileSpan_t &s : spans ) {
		const int64_t dur = SafeDurationNs( s );
		const auto childIt = childDurByParent.find( s.spanId );
		const int64_t childSum = ( childIt != childDurByParent.end() ) ? childIt->second : 0;
		const int64_t selfDur = ( dur > childSum ) ? ( dur - childSum ) : 0;
		const int64_t waitNs = ( s.waitNs > 0 ) ? s.waitNs : 0;
		const int64_t commitNs = ( s.commitNs > 0 ) ? s.commitNs : 0;

		auto key = std::make_pair( s.category, std::string( s.name ) );
		StageAggregate &agg = byKey[key];
		if ( agg.count == 0u ) {
			agg.category = s.category;
			agg.name = s.name;
		}
		agg.count++;
		agg.totalNs += dur;
		agg.selfNs += selfDur;
		agg.waitNs += waitNs;
		agg.commitNs += commitNs;
		if ( s.flags & COM_PROF_FLAG_PACING ) {
			agg.pacingNs += dur;
		}
		if ( s.flags & COM_PROF_FLAG_GPU_WAIT ) {
			agg.gpuWaitNs += dur;
		}
		if ( s.flags & COM_PROF_FLAG_BLOCKING_IO ) {
			agg.blockingIoNs += dur;
		}
		agg.items += s.itemCount;
		agg.bytes += s.byteCount;
		if ( s.outcome == COM_PROF_OUTCOME_ERROR || s.outcome == COM_PROF_OUTCOME_TIMEOUT ) {
			agg.errorCount++;
		} else if ( s.outcome == COM_PROF_OUTCOME_FALLBACK ) {
			agg.fallbackCount++;
		} else if ( s.outcome == COM_PROF_OUTCOME_CANCELLED ) {
			agg.cancelledCount++;
		}
		agg.durations.push_back( dur );
	}

	std::vector<StageAggregate> result;
	result.reserve( byKey.size() );
	for ( auto &kv : byKey ) {
		StageAggregate &agg = kv.second;
		std::sort( agg.durations.begin(), agg.durations.end() );
		agg.minNs = agg.durations.empty() ? 0 : agg.durations.front();
		agg.medianNs = PercentileSorted( agg.durations, 50.0 );
		agg.p95Ns = PercentileSorted( agg.durations, 95.0 );
		agg.p99Ns = PercentileSorted( agg.durations, 99.0 );
		agg.maxNs = agg.durations.empty() ? 0 : agg.durations.back();
		result.push_back( std::move( agg ) );
	}

	std::sort( result.begin(), result.end(), []( const StageAggregate &a, const StageAggregate &b ) {
		if ( a.totalNs != b.totalNs ) {
			return a.totalNs > b.totalNs;
		}
		if ( a.selfNs != b.selfNs ) {
			return a.selfNs > b.selfNs;
		}
		return a.name < b.name;
	} );
	return result;
}

static ChainNodeSummary MakeChainNode( const comProfileSpan_t &s ) {
	ChainNodeSummary node;
	node.spanId = s.spanId;
	node.parentSpanId = s.parentSpanId;
	node.dependencySpanId = s.dependencySpanId;
	node.threadId = s.threadId;
	node.category = s.category;
	node.outcome = s.outcome;
	node.durationNs = SafeDurationNs( s );
	node.waitNs = ( s.waitNs > 0 ) ? s.waitNs : 0;
	node.commitNs = ( s.commitNs > 0 ) ? s.commitNs : 0;
	node.items = s.itemCount;
	node.bytes = s.byteCount;
	node.name = s.name;
	node.detail = s.detail;
	return node;
}

static CriticalChainReport AnalyzeGroupCriticalChain( const std::string &kind,
	const std::vector<comProfileSpan_t> &allSpans,
	uint64_t (*extractGroupId)( const comProfileSpan_t & ),
	bool pickMaxInsteadOfMedian ) {
	CriticalChainReport report;
	report.kind = kind;

	std::map<uint64_t, std::vector<size_t>> groups;
	for ( size_t i = 0u; i < allSpans.size(); ++i ) {
		const uint64_t gid = extractGroupId( allSpans[i] );
		if ( gid != 0u ) {
			groups[gid].push_back( i );
		}
	}
	if ( groups.empty() ) {
		return report;
	}

	struct GroupWall {
		uint64_t gid;
		int64_t wallNs;
	};
	std::vector<GroupWall> rankedGroups;
	rankedGroups.reserve( groups.size() );
	for ( const auto &kv : groups ) {
		bool haveNonPacing = false;
		int64_t minStart = 0;
		int64_t maxEnd = 0;
		for ( size_t idx : kv.second ) {
			const comProfileSpan_t &s = allSpans[idx];
			if ( s.flags & COM_PROF_FLAG_PACING ) {
				continue;
			}
			if ( !haveNonPacing ) {
				minStart = s.startNs;
				maxEnd = s.endNs;
				haveNonPacing = true;
			} else {
				if ( s.startNs < minStart ) {
					minStart = s.startNs;
				}
				if ( s.endNs > maxEnd ) {
					maxEnd = s.endNs;
				}
			}
		}
		if ( !haveNonPacing ) {
			minStart = allSpans[kv.second.front()].startNs;
			maxEnd = allSpans[kv.second.front()].endNs;
			for ( size_t idx : kv.second ) {
				const comProfileSpan_t &s = allSpans[idx];
				if ( s.startNs < minStart ) {
					minStart = s.startNs;
				}
				if ( s.endNs > maxEnd ) {
					maxEnd = s.endNs;
				}
			}
		}
		rankedGroups.push_back( { kv.first, ( maxEnd > minStart ) ? ( maxEnd - minStart ) : 0 } );
	}

	std::sort( rankedGroups.begin(), rankedGroups.end(), []( const GroupWall &a, const GroupWall &b ) {
		if ( a.wallNs != b.wallNs ) {
			return a.wallNs < b.wallNs;
		}
		return a.gid < b.gid;
	} );

	const GroupWall chosen = pickMaxInsteadOfMedian
		? rankedGroups.back()
		: rankedGroups[rankedGroups.size() / 2u];
	const std::vector<size_t> &indices = groups[chosen.gid];

	report.present = true;
	report.groupId = chosen.gid;
	report.sampleCount = static_cast<uint64_t>( groups.size() );
	report.wallSpanNs = chosen.wallNs;

	std::unordered_map<uint64_t, size_t> localIndexBySpanId;
	localIndexBySpanId.reserve( indices.size() );
	for ( size_t localIdx = 0u; localIdx < indices.size(); ++localIdx ) {
		const uint64_t sid = allSpans[indices[localIdx]].spanId;
		if ( sid != 0u ) {
			localIndexBySpanId.emplace( sid, localIdx );
		}
	}

	/* First check for explicit dependencySpanId DAG edges within this group. */
	bool hasExplicitDeps = false;
	for ( size_t idx : indices ) {
		const comProfileSpan_t &s = allSpans[idx];
		if ( s.dependencySpanId != 0u && s.dependencySpanId != s.spanId &&
			localIndexBySpanId.find( s.dependencySpanId ) != localIndexBySpanId.end() ) {
			hasExplicitDeps = true;
			break;
		}
	}

	if ( hasExplicitDeps ) {
		report.usedExplicitDependencies = true;
		const size_t n = indices.size();
		std::vector<int64_t> bestWeight( n, -1 );
		std::vector<int> prevNode( n, -1 );
		std::vector<uint8_t> visitState( n, 0u ); /* 0=unvisited, 1=visiting (cycle guard), 2=done */

		auto computeDp = [&]( auto &&self, size_t u ) -> int64_t {
			if ( visitState[u] == 2u ) {
				return bestWeight[u];
			}
			if ( visitState[u] == 1u ) {
				/* Cycle in synthetic/malformed dependency input: break cleanly. */
				return 0;
			}
			visitState[u] = 1u;
			const comProfileSpan_t &span = allSpans[indices[u]];
			const int64_t dur = SafeDurationNs( span );
			int64_t best = dur;
			int bestPred = -1;

			if ( span.dependencySpanId != 0u && span.dependencySpanId != span.spanId ) {
				auto it = localIndexBySpanId.find( span.dependencySpanId );
				if ( it != localIndexBySpanId.end() ) {
					const size_t pred = it->second;
					if ( visitState[pred] != 1u ) {
						const int64_t predVal = self( self, pred );
						if ( predVal + dur > best ) {
							best = predVal + dur;
							bestPred = static_cast<int>( pred );
						}
					}
				}
			}

			visitState[u] = 2u;
			bestWeight[u] = best;
			prevNode[u] = bestPred;
			return best;
		};

		size_t bestEnd = 0u;
		int64_t bestScore = -1;
		for ( size_t u = 0u; u < n; ++u ) {
			const int64_t score = computeDp( computeDp, u );
			if ( score > bestScore ) {
				bestScore = score;
				bestEnd = u;
			}
		}

		std::vector<size_t> reversed;
		int cursor = static_cast<int>( bestEnd );
		std::vector<uint8_t> emitted( n, 0u );
		while ( cursor >= 0 && !emitted[static_cast<size_t>( cursor )] ) {
			emitted[static_cast<size_t>( cursor )] = 1u;
			reversed.push_back( static_cast<size_t>( cursor ) );
			cursor = prevNode[static_cast<size_t>( cursor )];
		}
		std::reverse( reversed.begin(), reversed.end() );
		report.chainTotalNs = ( bestScore > 0 ) ? bestScore : 0;
		for ( size_t u : reversed ) {
			report.chain.push_back( MakeChainNode( allSpans[indices[u]] ) );
		}
		return report;
	}

	/*
	 * No explicit dependencySpanId chain in this group: trace the dominant
	 * parent->child call chain starting from the heaviest non-pacing root.
	 */
	const size_t n = indices.size();
	std::vector<std::vector<size_t>> children( n );
	std::vector<size_t> roots;
	for ( size_t u = 0u; u < n; ++u ) {
		const comProfileSpan_t &s = allSpans[indices[u]];
		if ( s.parentSpanId != 0u && s.parentSpanId != s.spanId ) {
			auto it = localIndexBySpanId.find( s.parentSpanId );
			if ( it != localIndexBySpanId.end() ) {
				children[it->second].push_back( u );
				continue;
			}
		}
		roots.push_back( u );
	}

	if ( roots.empty() ) {
		roots.push_back( 0u );
	}

	size_t current = roots.front();
	int64_t bestRootDur = -1;
	for ( size_t r : roots ) {
		const comProfileSpan_t &s = allSpans[indices[r]];
		const int64_t d = ( s.flags & COM_PROF_FLAG_PACING ) ? -1 : SafeDurationNs( s );
		if ( d > bestRootDur ) {
			bestRootDur = d;
			current = r;
		}
	}

	std::vector<uint8_t> visited( n, 0u );
	report.chainTotalNs = SafeDurationNs( allSpans[indices[current]] );
	while ( !visited[current] ) {
		visited[current] = 1u;
		report.chain.push_back( MakeChainNode( allSpans[indices[current]] ) );
		if ( children[current].empty() ) {
			break;
		}
		size_t heaviestChild = children[current].front();
		int64_t heaviestDur = -1;
		bool found = false;
		bool foundNonPacing = false;
		for ( size_t child : children[current] ) {
			if ( visited[child] ) {
				continue;
			}
			const comProfileSpan_t &cs = allSpans[indices[child]];
			const bool isPacing = ( cs.flags & COM_PROF_FLAG_PACING ) != 0u;
			const int64_t d = SafeDurationNs( cs );
			if ( !isPacing ) {
				if ( !foundNonPacing || d > heaviestDur ) {
					heaviestDur = d;
					heaviestChild = child;
					found = true;
					foundNonPacing = true;
				}
			} else if ( !foundNonPacing && ( !found || d > heaviestDur ) ) {
				heaviestDur = d;
				heaviestChild = child;
				found = true;
			}
		}
		if ( !found ) {
			break;
		}
		current = heaviestChild;
	}

	return report;
}

static void AppendJsonEscaped( std::string &out, const char *str ) {
	out.push_back( '"' );
	if ( str ) {
		for ( const unsigned char *p = reinterpret_cast<const unsigned char *>( str ); *p != '\0'; ++p ) {
			const unsigned char c = *p;
			switch ( c ) {
			case '"':  out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\b': out += "\\b"; break;
			case '\f': out += "\\f"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if ( c < 0x20u ) {
					char buf[8];
					std::snprintf( buf, sizeof( buf ), "\\u%04x", static_cast<unsigned>( c ) );
					out += buf;
				} else {
					out.push_back( static_cast<char>( c ) );
				}
				break;
			}
		}
	}
	out.push_back( '"' );
}

static void AppendChainJson( std::string &out, const CriticalChainReport &chain ) {
	out += "{";
	out += "\"present\":";
	out += chain.present ? "true" : "false";
	out += ",\"kind\":";
	AppendJsonEscaped( out, chain.kind.c_str() );
	char hdr[256];
	std::snprintf( hdr, sizeof( hdr ),
		",\"groupId\":%" PRIu64 ",\"sampleCount\":%" PRIu64 ",\"wallSpanNs\":%" PRId64
		",\"chainTotalNs\":%" PRId64 ",\"usedExplicitDependencies\":%s,\"nodes\":[",
		chain.groupId, chain.sampleCount, chain.wallSpanNs, chain.chainTotalNs,
		chain.usedExplicitDependencies ? "true" : "false" );
	out += hdr;
	for ( size_t i = 0u; i < chain.chain.size(); ++i ) {
		if ( i > 0u ) {
			out.push_back( ',' );
		}
		const ChainNodeSummary &n = chain.chain[i];
		out += "{\"spanId\":";
		char num[256];
		std::snprintf( num, sizeof( num ),
			"%" PRIu64 ",\"parentSpanId\":%" PRIu64 ",\"dependencySpanId\":%" PRIu64
			",\"threadId\":%u,\"category\":",
			n.spanId, n.parentSpanId, n.dependencySpanId, n.threadId );
		out += num;
		AppendJsonEscaped( out, Com_ProfileCategoryName( n.category ) );
		out += ",\"name\":";
		AppendJsonEscaped( out, n.name.c_str() );
		out += ",\"detail\":";
		AppendJsonEscaped( out, n.detail.c_str() );
		std::snprintf( num, sizeof( num ),
			",\"durationNs\":%" PRId64 ",\"waitNs\":%" PRId64 ",\"commitNs\":%" PRId64
			",\"itemCount\":%u,\"byteCount\":%" PRIu64 ",\"outcome\":",
			n.durationNs, n.waitNs, n.commitNs, n.items, n.bytes );
		out += num;
		AppendJsonEscaped( out, Com_ProfileOutcomeName( n.outcome ) );
		out.push_back( '}' );
	}
	out += "]}";
}

static char *DuplicateCString( const std::string &src, size_t *outLength ) {
	char *buf = static_cast<char *>( std::malloc( src.size() + 1u ) );
	if ( !buf ) {
		if ( outLength ) {
			*outLength = 0u;
		}
		return nullptr;
	}
	std::memcpy( buf, src.data(), src.size() );
	buf[src.size()] = '\0';
	if ( outLength ) {
		*outLength = src.size();
	}
	return buf;
}

static uint64_t ExtractFrameId( const comProfileSpan_t &s ) { return s.frameId; }
static uint64_t ExtractTickId( const comProfileSpan_t &s )  { return s.tickId; }
static uint64_t ExtractLoadId( const comProfileSpan_t &s )  { return s.loadId; }

static const comProfileImport_t g_profileImportTable = {
	COM_PROFILE_API_VERSION,
	&com_profileEnabledFlag,
	Com_ProfileNowNs,
	Com_ProfileBegin,
	Com_ProfileEnd,
	Com_ProfileRecordSpan,
	Com_ProfileSetThreadViewId,
	Com_ProfileCurrentSpanId,
	Com_ProfileGetLoadId
};

#ifndef COM_PROFILE_STANDALONE
static void Com_ProfileStart_f( void ) {
	if ( Cmd_Argc() >= 2 ) {
		const int req = atoi( Cmd_Argv( 1 ) );
		if ( req > 0 ) {
			Cvar_SetIntegerValue( "com_profileBufferSpans", static_cast<int>( ClampAndRoundCapacity( static_cast<uint32_t>( req ) ) ) );
			Com_ProfileConfigure( static_cast<uint32_t>( com_profileBufferSpans->integer ) );
		}
	}
	Com_ProfileReset();
	Cvar_Set( "com_profile", "1" );
	Com_ProfileSyncCvars();
	Com_Printf( "Profiler started (ring=%u spans/thread).\n",
		g_prof.configuredCapacity.load( std::memory_order_acquire ) );
}

static void Com_ProfileStop_f( void ) {
	Cvar_Set( "com_profile", "0" );
	Com_ProfileSyncCvars();
	comProfileStats_t stats;
	Com_ProfileGetStats( &stats );
	Com_Printf( "Profiler stopped (recorded=%" PRIu64 ", dropped=%" PRIu64 ", threads=%u).\n",
		stats.totalRecorded, stats.totalDropped, stats.registeredThreads );
}

static void Com_ProfileReset_f( void ) {
	Com_ProfileReset();
	Com_Printf( "Profiler buffers cleared.\n" );
}

static void Com_ProfileSummary_f( void ) {
	uint32_t topN = 25u;
	if ( Cmd_Argc() >= 2 ) {
		const int arg = atoi( Cmd_Argv( 1 ) );
		if ( arg > 0 ) {
			topN = static_cast<uint32_t>( arg );
		}
	}
	size_t len = 0u;
	char *summary = Com_ProfileBuildSummaryText( topN, &len );
	if ( !summary ) {
		Com_Printf( "Profiler summary failed (out of memory).\n" );
		return;
	}
	/* Print line-by-line so long summaries do not hit MAXPRINTMSG truncation. */
	const char *p = summary;
	while ( *p ) {
		const char *nl = std::strchr( p, '\n' );
		if ( nl ) {
			const size_t lineLen = static_cast<size_t>( nl - p );
			Com_Printf( "%.*s\n", static_cast<int>( lineLen ), p );
			p = nl + 1;
		} else {
			Com_Printf( "%s\n", p );
			break;
		}
	}
	Com_ProfileFreeString( summary );
}

static void Com_ProfileDump_f( void ) {
	const char *filename = nullptr;
	bool chromeFormat = false;

	if ( Cmd_Argc() >= 2 && Cmd_Argv( 1 )[0] != '\0' ) {
		filename = Cmd_Argv( 1 );
	} else if ( com_profileFile && com_profileFile->string[0] != '\0' ) {
		filename = com_profileFile->string;
	} else {
		filename = "profile-dump.json";
	}

	if ( Cmd_Argc() >= 3 && Q_stricmp( Cmd_Argv( 2 ), "chrome" ) == 0 ) {
		chromeFormat = true;
	}

	if ( !Com_ProfileValidateRelativePath( filename ) ) {
		Com_Printf( S_COLOR_YELLOW "com_profileDump: rejected unsafe path '%s' (must be a clean relative path under homepath).\n",
			filename );
		return;
	}

	size_t len = 0u;
	char *payload = chromeFormat
		? Com_ProfileBuildChromeTraceJson( &len )
		: Com_ProfileBuildReportJson( &len );
	if ( !payload ) {
		Com_Printf( S_COLOR_YELLOW "com_profileDump: failed to build %s report.\n",
			chromeFormat ? "chrome-trace" : "json" );
		return;
	}

	if ( len > static_cast<size_t>( INT_MAX ) ) {
		Com_ProfileFreeString( payload );
		Com_Printf( S_COLOR_YELLOW "com_profileDump: report exceeds maximum FS_WriteFile size.\n" );
		return;
	}

	if ( !FS_Initialized() ) {
		Com_ProfileFreeString( payload );
		Com_Printf( S_COLOR_YELLOW "com_profileDump: filesystem is not initialized.\n" );
		return;
	}

	FS_WriteFile( filename, payload, static_cast<int>( len ) );
	Com_ProfileFreeString( payload );
	Com_Printf( "Wrote %s profile report to %s (%zu bytes).\n",
		chromeFormat ? "chrome-trace" : "json", filename, len );
}
#endif

} // namespace

extern "C" {

int64_t Com_ProfileNowNs( void ) {
#ifdef _WIN32
	static std::once_flag initOnce;
	static LARGE_INTEGER base{};
	static uint64_t freqU64 = 0u;

	std::call_once( initOnce, []() {
		LARGE_INTEGER freq{};
		if ( QueryPerformanceFrequency( &freq ) && freq.QuadPart > 0 ) {
			freqU64 = static_cast<uint64_t>( freq.QuadPart );
			QueryPerformanceCounter( &base );
		} else {
			freqU64 = 0u;
		}
	} );

	if ( freqU64 == 0u ) {
		const auto now = std::chrono::steady_clock::now().time_since_epoch();
		return std::chrono::duration_cast<std::chrono::nanoseconds>( now ).count();
	}

	LARGE_INTEGER curr{};
	QueryPerformanceCounter( &curr );
	const uint64_t delta = ( curr.QuadPart >= base.QuadPart )
		? static_cast<uint64_t>( curr.QuadPart - base.QuadPart ) : 0u;
	const uint64_t sec = delta / freqU64;
	const uint64_t rem = delta % freqU64;
	uint64_t subSecNs = 0u;
	if ( freqU64 <= 10000000000ULL ) {
		subSecNs = ( rem * 1000000000ULL ) / freqU64;
	} else {
		subSecNs = static_cast<uint64_t>(
			( static_cast<long double>( rem ) * 1000000000.0L ) / static_cast<long double>( freqU64 ) );
	}
	return static_cast<int64_t>( sec * 1000000000ULL + subSecNs );
#else
	static std::once_flag initOnce;
	static int64_t baseNs = 0;

	auto readMonotonicNs = []() -> int64_t {
#ifdef CLOCK_MONOTONIC
		struct timespec ts;
		if ( clock_gettime( CLOCK_MONOTONIC, &ts ) == 0 ) {
			return static_cast<int64_t>( ts.tv_sec ) * 1000000000LL +
				static_cast<int64_t>( ts.tv_nsec );
		}
#endif
		const auto now = std::chrono::steady_clock::now().time_since_epoch();
		return std::chrono::duration_cast<std::chrono::nanoseconds>( now ).count();
	};

	std::call_once( initOnce, [&]() {
		baseNs = readMonotonicNs();
	} );
	const int64_t curr = readMonotonicNs();
	return ( curr >= baseNs ) ? ( curr - baseNs ) : 0;
#endif
}

const char *Com_ProfileCategoryName( uint16_t category ) {
	static const char *const kNames[COM_PROF_CAT_COUNT] = {
		"engine",
		"filesystem",
		"load",
		"render_front",
		"render_back",
		"server",
		"audio",
		"capture",
		"job"
	};
	if ( category < COM_PROF_CAT_COUNT ) {
		return kNames[category];
	}
	return "unknown";
}

const char *Com_ProfileOutcomeName( uint16_t outcome ) {
	static const char *const kNames[COM_PROF_OUTCOME_COUNT] = {
		"ok",
		"skipped",
		"cancelled",
		"fallback",
		"error",
		"timeout"
	};
	if ( outcome < COM_PROF_OUTCOME_COUNT ) {
		return kNames[outcome];
	}
	return "unknown";
}

int Com_ProfileValidateRelativePath( const char *qpath ) {
	if ( !qpath || qpath[0] == '\0' ) {
		return 0;
	}
	const size_t len = std::strlen( qpath );
	if ( len >= 128u ) {
		return 0;
	}
	if ( qpath[0] == '/' || qpath[0] == '\\' ) {
		return 0;
	}
	size_t segmentStart = 0u;
	for ( size_t i = 0u; i <= len; ++i ) {
		const unsigned char c = static_cast<unsigned char>( qpath[i] );
		if ( c == '\0' || c == '/' ) {
			const size_t segLen = i - segmentStart;
			if ( segLen == 0u ) {
				return 0;
			}
			if ( ( segLen == 1u && qpath[segmentStart] == '.' ) ||
				( segLen == 2u && qpath[segmentStart] == '.' && qpath[segmentStart + 1u] == '.' ) ) {
				return 0;
			}
			segmentStart = i + 1u;
			continue;
		}
		if ( c < 0x20u || c == 0x7fu || c == '\\' || c == ':' ||
			c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ) {
			return 0;
		}
	}
	return 1;
}

void Com_ProfileInit( void ) {
	g_prof.shutdownFlag.store( 0u, std::memory_order_release );
	(void)Com_ProfileNowNs();
#ifndef COM_PROFILE_STANDALONE
	com_profile = Cvar_Get( "com_profile", "0", 0 );
	Cvar_CheckRange( com_profile, "0", "2", CV_INTEGER );
	Cvar_SetDescription( com_profile,
		"Opt-in high-resolution monotonic span profiler:\n"
		" 0: Disabled (zero per-span overhead)\n"
		" 1: Record spans into bounded per-thread ring buffers\n"
		" 2: Record spans and auto-dump JSON report on shutdown" );

	com_profileBufferSpans = Cvar_Get( "com_profileBufferSpans", "4096", 0 );
	Cvar_CheckRange( com_profileBufferSpans, "64", "262144", CV_INTEGER );
	Cvar_SetDescription( com_profileBufferSpans,
		"Bounded per-thread span ring buffer capacity (rounded up to power of two)." );

	com_profileFile = Cvar_Get( "com_profileFile", "", 0 );
	Cvar_SetDescription( com_profileFile,
		"Relative filename under homepath for com_profileDump and com_profile 2 shutdown export." );

	if ( !g_commandsRegistered ) {
		Cmd_AddCommand( "com_profileStart", Com_ProfileStart_f );
		Cmd_AddCommand( "com_profileStop", Com_ProfileStop_f );
		Cmd_AddCommand( "com_profileReset", Com_ProfileReset_f );
		Cmd_AddCommand( "com_profileSummary", Com_ProfileSummary_f );
		Cmd_AddCommand( "com_profileDump", Com_ProfileDump_f );
		g_commandsRegistered = true;
	}
	Com_ProfileSyncCvars();
#endif
}

void Com_ProfileSyncCvars( void ) {
#ifndef COM_PROFILE_STANDALONE
	if ( com_profileBufferSpans && com_profileBufferSpans->modified ) {
		com_profileBufferSpans->modified = qfalse;
		const uint32_t cap = ClampAndRoundCapacity(
			static_cast<uint32_t>( com_profileBufferSpans->integer > 0 ? com_profileBufferSpans->integer : 0 ) );
		Com_ProfileConfigure( cap );
	}
	int mode = 0;
	if ( com_profile ) {
		mode = com_profile->integer;
		if ( com_profile->modified ) {
			com_profile->modified = qfalse;
		}
	}
	if ( mode == 0 && com_speeds && com_speeds->integer >= 5 ) {
		mode = 1;
	}
	const uint32_t desired = ( mode <= 0 ) ? 0u : ( mode >= 2 ? 2u : 1u );
	if ( g_prof.enabledMode.load( std::memory_order_acquire ) != desired ||
		com_profileEnabledFlag != desired ) {
		Com_ProfileSetEnabled( mode );
	}
#endif
}

void Com_ProfileConfigure( uint32_t ringCapacityPerThread ) {
	const uint32_t clamped = ClampAndRoundCapacity( ringCapacityPerThread );
	std::lock_guard<std::mutex> lock( g_prof.controlMutex );
	if ( g_prof.configuredCapacity.load( std::memory_order_acquire ) == clamped ) {
		return;
	}

	ScopedCapturePause pause;
	pause.Pause();

	g_prof.configuredCapacity.store( clamped, std::memory_order_release );
	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		ThreadBuffer &slot = g_prof.slots[i];
		if ( slot.state.load( std::memory_order_acquire ) != kSlotReady ) {
			continue;
		}
		delete[] slot.ring;
		slot.ring = nullptr;
		if ( slot.exitedGen.load( std::memory_order_acquire ) == slot.slotGen.load( std::memory_order_acquire ) ) {
			slot.capacity = 0u;
			slot.mask = 0u;
			slot.writeSeq.store( 0u, std::memory_order_relaxed );
			slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
			slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel );
			slot.exitedGen.store( 0u, std::memory_order_release );
			slot.state.store( kSlotFree, std::memory_order_release );
			continue;
		}
		RingSlot *newRing = new ( std::nothrow ) RingSlot[clamped];
		if ( newRing ) {
			slot.ring = newRing;
			slot.capacity = clamped;
			slot.mask = clamped - 1u;
			slot.writeSeq.store( 0u, std::memory_order_relaxed );
			slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
		} else {
			slot.capacity = 0u;
			slot.mask = 0u;
			slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel );
			slot.state.store( kSlotFree, std::memory_order_release );
		}
	}
	g_prof.droppedNoSlot.store( 0u, std::memory_order_relaxed );
	g_prof.droppedTorn.store( 0u, std::memory_order_relaxed );
	g_prof.resetEpoch.fetch_add( 1u, std::memory_order_acq_rel );
}

void Com_ProfileSetEnabled( int enabled ) {
	const uint32_t mode = ( enabled <= 0 ) ? 0u : ( enabled >= 2 ? 2u : 1u );
	if ( g_prof.enabledMode.load( std::memory_order_acquire ) == mode &&
		com_profileEnabledFlag == mode ) {
		return;
	}
	std::lock_guard<std::mutex> lock( g_prof.controlMutex );
	g_prof.enabledMode.store( mode, std::memory_order_seq_cst );
	com_profileEnabledFlag = mode;
}

void Com_ProfileReset( void ) {
	std::lock_guard<std::mutex> lock( g_prof.controlMutex );
	ScopedCapturePause pause;
	pause.Pause();

	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		ThreadBuffer &slot = g_prof.slots[i];
		if ( slot.state.load( std::memory_order_acquire ) != kSlotReady ) {
			continue;
		}
		if ( slot.exitedGen.load( std::memory_order_acquire ) == slot.slotGen.load( std::memory_order_acquire ) ) {
			delete[] slot.ring;
			slot.ring = nullptr;
			slot.capacity = 0u;
			slot.mask = 0u;
			slot.writeSeq.store( 0u, std::memory_order_relaxed );
			slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
			slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel );
			slot.exitedGen.store( 0u, std::memory_order_release );
			slot.state.store( kSlotFree, std::memory_order_release );
			continue;
		}
		slot.writeSeq.store( 0u, std::memory_order_relaxed );
		slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
	}
	g_prof.droppedNoSlot.store( 0u, std::memory_order_relaxed );
	g_prof.droppedTorn.store( 0u, std::memory_order_relaxed );
	g_prof.resetEpoch.fetch_add( 1u, std::memory_order_acq_rel );
}

void Com_ProfileShutdown( void ) {
#ifndef COM_PROFILE_STANDALONE
	if ( g_prof.enabledMode.load( std::memory_order_acquire ) >= 2u && FS_Initialized() ) {
		const char *filename = ( com_profileFile && com_profileFile->string[0] != '\0' )
			? com_profileFile->string : "profile-shutdown.json";
		if ( Com_ProfileValidateRelativePath( filename ) ) {
			size_t len = 0u;
			char *json = Com_ProfileBuildReportJson( &len );
			if ( json && len <= static_cast<size_t>( INT_MAX ) ) {
				FS_WriteFile( filename, json, static_cast<int>( len ) );
			}
			Com_ProfileFreeString( json );
		}
	}
	if ( g_commandsRegistered ) {
		Cmd_RemoveCommand( "com_profileStart" );
		Cmd_RemoveCommand( "com_profileStop" );
		Cmd_RemoveCommand( "com_profileReset" );
		Cmd_RemoveCommand( "com_profileSummary" );
		Cmd_RemoveCommand( "com_profileDump" );
		g_commandsRegistered = false;
	}
#endif

	std::lock_guard<std::mutex> lock( g_prof.controlMutex );
	g_prof.shutdownFlag.store( 1u, std::memory_order_seq_cst );
	g_prof.enabledMode.store( 0u, std::memory_order_seq_cst );
	com_profileEnabledFlag = 0u;
	WaitAllActiveWritersIdle();

	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		ThreadBuffer &slot = g_prof.slots[i];
		delete[] slot.ring;
		slot.ring = nullptr;
		slot.capacity = 0u;
		slot.mask = 0u;
		slot.writeSeq.store( 0u, std::memory_order_relaxed );
		slot.droppedOverflow.store( 0u, std::memory_order_relaxed );
		slot.exitedGen.store( 0u, std::memory_order_release );
		slot.slotGen.fetch_add( 1u, std::memory_order_acq_rel );
		slot.state.store( kSlotFree, std::memory_order_release );
	}
	g_prof.droppedNoSlot.store( 0u, std::memory_order_relaxed );
	g_prof.droppedTorn.store( 0u, std::memory_order_relaxed );
	g_prof.currentFrameId.store( 0u, std::memory_order_relaxed );
	g_prof.currentTickId.store( 0u, std::memory_order_relaxed );
	g_prof.currentLoadId.store( 0u, std::memory_order_relaxed );
	g_prof.nextLoadId.store( 0u, std::memory_order_relaxed );
	g_prof.activeLoadToken.active = 0u;
	g_prof.activeLoadTokenId = 0u;
	g_prof.activeLoadThreadId = 0u;
}

void Com_ProfileResetThreadStack( void ) {
	if ( g_prof.activeLoadToken.active && g_prof.activeLoadThreadId == GetCurrentOsThreadId() ) {
		const uint64_t activeId = g_prof.activeLoadTokenId;
		Com_ProfileEnd( &g_prof.activeLoadToken, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
		g_prof.activeLoadTokenId = 0u;
		g_prof.activeLoadThreadId = 0u;
		if ( activeId != 0u ) {
			uint64_t expected = activeId;
			g_prof.currentLoadId.compare_exchange_strong( expected, 0u,
				std::memory_order_acq_rel, std::memory_order_relaxed );
		}
	}
	if ( tls_handle.slot != nullptr &&
		tls_handle.slot->slotGen.load( std::memory_order_acquire ) == tls_handle.gen ) {
		tls_handle.slot->stackDepth = 0u;
	}
}

void Com_ProfileSetFrameId( uint64_t frameId ) {
	g_prof.currentFrameId.store( frameId, std::memory_order_relaxed );
}

void Com_ProfileSetTickId( uint64_t tickId ) {
	g_prof.currentTickId.store( tickId, std::memory_order_relaxed );
}

uint64_t Com_ProfileBeginLoad( const char *mapName ) {
	const uint64_t loadId = g_prof.nextLoadId.fetch_add( 1u, std::memory_order_acq_rel ) + 1u;
	g_prof.currentLoadId.store( loadId, std::memory_order_release );
	if ( Com_ProfileEnabled() ) {
		if ( g_prof.activeLoadToken.active ) {
			Com_ProfileEnd( &g_prof.activeLoadToken, 0u, 0u, 0, 0, COM_PROF_OUTCOME_CANCELLED );
		}
		g_prof.activeLoadTokenId = loadId;
		g_prof.activeLoadThreadId = GetCurrentOsThreadId();
		Com_ProfileBegin( &g_prof.activeLoadToken, COM_PROF_CAT_LOAD, "load.map",
			ExtractBaseName( mapName ), 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
	}
	return loadId;
}

void Com_ProfileEndLoad( uint64_t loadId, comProfileOutcome_t outcome ) {
	if ( g_prof.activeLoadToken.active &&
		( loadId == 0u || loadId == g_prof.activeLoadTokenId ) ) {
		Com_ProfileEnd( &g_prof.activeLoadToken, 0u, 0u, 0, 0, outcome );
		g_prof.activeLoadTokenId = 0u;
		g_prof.activeLoadThreadId = 0u;
	}
	if ( loadId == 0u ) {
		g_prof.currentLoadId.store( 0u, std::memory_order_release );
	} else {
		uint64_t expected = loadId;
		g_prof.currentLoadId.compare_exchange_strong( expected, 0u,
			std::memory_order_acq_rel, std::memory_order_relaxed );
	}
}

uint64_t Com_ProfileGetLoadId( void ) {
	return g_prof.currentLoadId.load( std::memory_order_acquire );
}

void Com_ProfileSetThreadViewId( uint32_t viewId ) {
	if ( tls_handle.slot != nullptr &&
		tls_handle.slot->slotGen.load( std::memory_order_acquire ) == tls_handle.gen ) {
		tls_handle.slot->threadViewId = viewId;
	}
}

uint64_t Com_ProfileCurrentSpanId( void ) {
	if ( !Com_ProfileEnabled() ) {
		return 0u;
	}
	if ( tls_handle.slot != nullptr &&
		tls_handle.slot->slotGen.load( std::memory_order_acquire ) == tls_handle.gen ) {
		SyncSlotResetEpoch( tls_handle.slot );
		if ( tls_handle.slot->stackDepth > 0u ) {
			return tls_handle.slot->stack[tls_handle.slot->stackDepth - 1u];
		}
	}
	return 0u;
}

void Com_ProfileSetThreadName( const char *name ) {
	if ( !name || !Com_ProfileEnabled() ) {
		return;
	}
	ThreadBuffer *slot = AcquireOrRegisterThreadBuffer();
	if ( slot ) {
		CopyBoundedString( slot->threadName, sizeof( slot->threadName ), name );
	}
}

void Com_ProfileBegin( comProfileToken_t *token, comProfileCategory_t category,
	const char *name, const char *detail, uint32_t viewId, uint32_t batchId,
	uint64_t dependencySpanId, int64_t enqueueNs, uint32_t flags ) {
	if ( !token ) {
		return;
	}
	token->active = 0u;
	if ( !Com_ProfileEnabled() ) {
		return;
	}

	ThreadBuffer *slot = AcquireOrRegisterThreadBuffer();
	if ( !slot ) {
		return;
	}

	slot->activeWriter.store( 1u, std::memory_order_seq_cst );
	if ( g_prof.enabledMode.load( std::memory_order_seq_cst ) == 0u ||
		slot->slotGen.load( std::memory_order_acquire ) != tls_handle.gen || !slot->ring ) {
		slot->activeWriter.store( 0u, std::memory_order_release );
		return;
	}

	SyncSlotResetEpoch( slot );

	const uint64_t spanId = NextSpanIdForSlot( slot );
	const uint64_t parentId = ( slot->stackDepth > 0u )
		? slot->stack[slot->stackDepth - 1u] : 0u;
	if ( slot->stackDepth < COM_PROFILE_MAX_STACK_DEPTH ) {
		slot->stack[slot->stackDepth++] = spanId;
	}

	const uint32_t effectiveView = ( viewId != 0u ) ? viewId : slot->threadViewId;
	slot->activeWriter.store( 0u, std::memory_order_release );

	token->spanId = spanId;
	token->parentSpanId = parentId;
	token->dependencySpanId = dependencySpanId;
	token->frameId = g_prof.currentFrameId.load( std::memory_order_relaxed );
	token->tickId = g_prof.currentTickId.load( std::memory_order_relaxed );
	token->loadId = g_prof.currentLoadId.load( std::memory_order_relaxed );
	token->viewId = effectiveView;
	token->batchId = batchId;
	token->flags = flags;
	token->category = static_cast<uint16_t>( category < COM_PROF_CAT_COUNT ? category : COM_PROF_CAT_ENGINE );
	token->enqueueNs = enqueueNs;
	token->startNs = Com_ProfileNowNs();
	CopyBoundedString( token->name, sizeof( token->name ), name ? name : "unnamed" );
	CopyBoundedString( token->detail, sizeof( token->detail ), detail );
	token->active = 1u;
}

void Com_ProfileEnd( comProfileToken_t *token, uint32_t itemCount, uint64_t byteCount,
	int64_t waitNs, int64_t commitNs, comProfileOutcome_t outcome ) {
	if ( !token || !token->active ) {
		return;
	}
	token->active = 0u;
	const int64_t endNs = Com_ProfileNowNs();

	ThreadBuffer *slot = tls_handle.slot;
	if ( !slot || slot->slotGen.load( std::memory_order_acquire ) != tls_handle.gen ) {
		return;
	}

	slot->activeWriter.store( 1u, std::memory_order_seq_cst );
	if ( slot->slotGen.load( std::memory_order_acquire ) != tls_handle.gen ) {
		slot->activeWriter.store( 0u, std::memory_order_release );
		return;
	}
	SyncSlotResetEpoch( slot );

	/* Always pop matching span from stack safely (even if tracing stopped mid-span). */
	for ( uint32_t d = slot->stackDepth; d > 0u; --d ) {
		if ( slot->stack[d - 1u] == token->spanId ) {
			slot->stackDepth = d - 1u;
			break;
		}
	}

	if ( g_prof.enabledMode.load( std::memory_order_seq_cst ) == 0u || !slot->ring ) {
		slot->activeWriter.store( 0u, std::memory_order_release );
		return;
	}

	comProfileSpan_t span{};
	span.spanId = token->spanId;
	span.parentSpanId = token->parentSpanId;
	span.dependencySpanId = token->dependencySpanId;
	span.frameId = token->frameId;
	span.tickId = token->tickId;
	span.loadId = token->loadId;
	span.viewId = token->viewId;
	span.batchId = token->batchId;
	span.threadId = slot->threadId;
	span.itemCount = itemCount;
	span.byteCount = byteCount;
	span.enqueueNs = token->enqueueNs;
	span.startNs = token->startNs;
	span.endNs = ( endNs >= token->startNs ) ? endNs : token->startNs;
	span.waitNs = ( waitNs > 0 ) ? waitNs : 0;
	span.commitNs = ( commitNs > 0 ) ? commitNs : 0;
	span.category = token->category;
	span.outcome = static_cast<uint16_t>( outcome < COM_PROF_OUTCOME_COUNT ? outcome : COM_PROF_OUTCOME_OK );
	span.flags = token->flags;
	CopyBoundedString( span.name, sizeof( span.name ), token->name );
	CopyBoundedString( span.detail, sizeof( span.detail ), token->detail );

	CommitSpanToSlot( slot, span );
	slot->activeWriter.store( 0u, std::memory_order_release );
}

void Com_ProfileRecordSpan( const comProfileSpan_t *spanIn ) {
	if ( !spanIn || !Com_ProfileEnabled() ) {
		return;
	}
	ThreadBuffer *slot = AcquireOrRegisterThreadBuffer();
	if ( !slot ) {
		return;
	}

	slot->activeWriter.store( 1u, std::memory_order_seq_cst );
	if ( g_prof.enabledMode.load( std::memory_order_seq_cst ) == 0u ||
		slot->slotGen.load( std::memory_order_acquire ) != tls_handle.gen || !slot->ring ) {
		slot->activeWriter.store( 0u, std::memory_order_release );
		return;
	}

	SyncSlotResetEpoch( slot );

	comProfileSpan_t span = *spanIn;
	if ( span.spanId == 0u ) {
		span.spanId = NextSpanIdForSlot( slot );
	}
	if ( span.parentSpanId == 0u && slot->stackDepth > 0u ) {
		span.parentSpanId = slot->stack[slot->stackDepth - 1u];
	}
	if ( span.frameId == 0u ) {
		span.frameId = g_prof.currentFrameId.load( std::memory_order_relaxed );
	}
	if ( span.tickId == 0u ) {
		span.tickId = g_prof.currentTickId.load( std::memory_order_relaxed );
	}
	if ( span.loadId == 0u ) {
		span.loadId = g_prof.currentLoadId.load( std::memory_order_relaxed );
	}
	if ( span.viewId == 0u ) {
		span.viewId = slot->threadViewId;
	}
	if ( span.threadId == 0u ) {
		span.threadId = slot->threadId;
	}
	if ( span.endNs < span.startNs ) {
		span.endNs = span.startNs;
	}
	if ( span.waitNs < 0 ) {
		span.waitNs = 0;
	}
	if ( span.commitNs < 0 ) {
		span.commitNs = 0;
	}
	if ( span.category >= COM_PROF_CAT_COUNT ) {
		span.category = COM_PROF_CAT_ENGINE;
	}
	if ( span.outcome >= COM_PROF_OUTCOME_COUNT ) {
		span.outcome = COM_PROF_OUTCOME_OK;
	}
	span.name[COM_PROFILE_NAME_LEN - 1u] = '\0';
	span.detail[COM_PROFILE_DETAIL_LEN - 1u] = '\0';
	if ( span.name[0] == '\0' ) {
		CopyBoundedString( span.name, sizeof( span.name ), "unnamed" );
	}

	CommitSpanToSlot( slot, span );
	slot->activeWriter.store( 0u, std::memory_order_release );
}

void Com_ProfileGetStats( comProfileStats_t *outStats ) {
	if ( !outStats ) {
		return;
	}
	std::lock_guard<std::mutex> lock( g_prof.controlMutex );
	std::memset( outStats, 0, sizeof( *outStats ) );
	outStats->enabled = g_prof.enabledMode.load( std::memory_order_acquire );
	outStats->ringCapacityPerThread = g_prof.configuredCapacity.load( std::memory_order_acquire );
	outStats->currentFrameId = g_prof.currentFrameId.load( std::memory_order_acquire );
	outStats->currentTickId = g_prof.currentTickId.load( std::memory_order_acquire );
	outStats->currentLoadId = g_prof.currentLoadId.load( std::memory_order_acquire );
	outStats->droppedNoSlot = g_prof.droppedNoSlot.load( std::memory_order_acquire );
	outStats->droppedTorn = g_prof.droppedTorn.load( std::memory_order_acquire );

	for ( uint32_t i = 0u; i < COM_PROFILE_MAX_THREADS; ++i ) {
		const ThreadBuffer &slot = g_prof.slots[i];
		if ( slot.state.load( std::memory_order_acquire ) != kSlotReady ) {
			continue;
		}
		outStats->registeredThreads++;
		if ( slot.exitedGen.load( std::memory_order_acquire ) != slot.slotGen.load( std::memory_order_acquire ) ) {
			outStats->activeThreads++;
		}
		const uint64_t end = slot.writeSeq.load( std::memory_order_acquire );
		const uint64_t cap = slot.capacity;
		const uint64_t begin = ( end > cap ) ? ( end - cap ) : 0u;
		outStats->totalRecorded += end;
		outStats->droppedOverflow += ( std::max )( begin,
			slot.droppedOverflow.load( std::memory_order_acquire ) );
	}
	outStats->totalDropped = outStats->droppedOverflow + outStats->droppedNoSlot + outStats->droppedTorn;
}

size_t Com_ProfileSnapshotSpans( comProfileSpan_t *outSpans, size_t maxSpans,
	comProfileStats_t *outStats ) {
	try {
		std::lock_guard<std::mutex> lock( g_prof.controlMutex );
		ScopedCapturePause pause;
		pause.Pause();

		std::vector<comProfileSpan_t> spans;
		comProfileStats_t stats{};
		CollectSnapshotLocked( spans, stats );
		stats.enabled = pause.savedMode;

		if ( outStats ) {
			*outStats = stats;
		}
		if ( !outSpans || maxSpans == 0u ) {
			return spans.size();
		}
		const size_t toCopy = ( std::min )( spans.size(), maxSpans );
		if ( toCopy > 0u ) {
			std::memcpy( outSpans, spans.data(), toCopy * sizeof( comProfileSpan_t ) );
		}
		return toCopy;
	} catch ( ... ) {
		return 0u;
	}
}

char *Com_ProfileBuildReportJson( size_t *outLength ) {
	try {
		std::vector<comProfileSpan_t> spans;
		comProfileStats_t stats{};
		{
			std::lock_guard<std::mutex> lock( g_prof.controlMutex );
			ScopedCapturePause pause;
			pause.Pause();
			CollectSnapshotLocked( spans, stats );
			stats.enabled = pause.savedMode;
		}

		const std::vector<StageAggregate> stages = BuildStageAggregates( spans );
		const CriticalChainReport repFrame = AnalyzeGroupCriticalChain( "frame_representative", spans, ExtractFrameId, false );
		const CriticalChainReport worstFrame = AnalyzeGroupCriticalChain( "frame_worst", spans, ExtractFrameId, true );
		const CriticalChainReport repTick = AnalyzeGroupCriticalChain( "tick_representative", spans, ExtractTickId, false );
		const CriticalChainReport worstTick = AnalyzeGroupCriticalChain( "tick_worst", spans, ExtractTickId, true );
		const CriticalChainReport worstLoad = AnalyzeGroupCriticalChain( "load_worst", spans, ExtractLoadId, true );

		std::string out;
		out.reserve( 4096u + spans.size() * 256u );

		char buf[512];
		std::snprintf( buf, sizeof( buf ),
			"{\"schema\":\"fntech3.profile.v1\",\"apiVersion\":%u,\"clock\":\"monotonic_ns\","
			"\"stats\":{\"enabled\":%u,\"ringCapacityPerThread\":%u,\"registeredThreads\":%u,"
			"\"activeThreads\":%u,\"totalRecorded\":%" PRIu64 ",\"retainedSpans\":%zu,"
			"\"totalDropped\":%" PRIu64 ",\"droppedOverflow\":%" PRIu64
			",\"droppedNoSlot\":%" PRIu64 ",\"droppedTorn\":%" PRIu64
			",\"currentFrameId\":%" PRIu64 ",\"currentTickId\":%" PRIu64
			",\"currentLoadId\":%" PRIu64 "},\"rankedStages\":[",
			COM_PROFILE_API_VERSION, stats.enabled, stats.ringCapacityPerThread,
			stats.registeredThreads, stats.activeThreads, stats.totalRecorded,
			spans.size(), stats.totalDropped, stats.droppedOverflow,
			stats.droppedNoSlot, stats.droppedTorn, stats.currentFrameId,
			stats.currentTickId, stats.currentLoadId );
		out += buf;

		for ( size_t i = 0u; i < stages.size(); ++i ) {
			if ( i > 0u ) {
				out.push_back( ',' );
			}
			const StageAggregate &st = stages[i];
			out += "{\"category\":";
			AppendJsonEscaped( out, Com_ProfileCategoryName( st.category ) );
			out += ",\"name\":";
			AppendJsonEscaped( out, st.name.c_str() );
			std::snprintf( buf, sizeof( buf ),
				",\"count\":%" PRIu64 ",\"totalNs\":%" PRId64 ",\"selfNs\":%" PRId64
				",\"minNs\":%" PRId64 ",\"medianNs\":%" PRId64 ",\"p95Ns\":%" PRId64
				",\"p99Ns\":%" PRId64 ",\"maxNs\":%" PRId64 ",\"waitNs\":%" PRId64
				",\"commitNs\":%" PRId64 ",\"pacingNs\":%" PRId64
				",\"gpuWaitNs\":%" PRId64 ",\"blockingIoNs\":%" PRId64
				",\"itemCount\":%" PRIu64 ",\"byteCount\":%" PRIu64
				",\"errorCount\":%" PRIu64 ",\"fallbackCount\":%" PRIu64
				",\"cancelledCount\":%" PRIu64 "}",
				st.count, st.totalNs, st.selfNs, st.minNs, st.medianNs,
				st.p95Ns, st.p99Ns, st.maxNs, st.waitNs, st.commitNs,
				st.pacingNs, st.gpuWaitNs, st.blockingIoNs, st.items, st.bytes,
				st.errorCount, st.fallbackCount, st.cancelledCount );
			out += buf;
		}

		out += "],\"criticalPaths\":{\"frameRepresentative\":";
		AppendChainJson( out, repFrame );
		out += ",\"frameWorst\":";
		AppendChainJson( out, worstFrame );
		out += ",\"tickRepresentative\":";
		AppendChainJson( out, repTick );
		out += ",\"tickWorst\":";
		AppendChainJson( out, worstTick );
		out += ",\"loadWorst\":";
		AppendChainJson( out, worstLoad );
		out += "},\"spans\":[";

		for ( size_t i = 0u; i < spans.size(); ++i ) {
			if ( i > 0u ) {
				out.push_back( ',' );
			}
			const comProfileSpan_t &s = spans[i];
			const int64_t dur = SafeDurationNs( s );
			std::snprintf( buf, sizeof( buf ),
				"{\"spanId\":%" PRIu64 ",\"parentSpanId\":%" PRIu64
				",\"dependencySpanId\":%" PRIu64 ",\"frameId\":%" PRIu64
				",\"tickId\":%" PRIu64 ",\"loadId\":%" PRIu64
				",\"viewId\":%u,\"batchId\":%u,\"threadId\":%u"
				",\"itemCount\":%u,\"byteCount\":%" PRIu64
				",\"enqueueNs\":%" PRId64 ",\"startNs\":%" PRId64
				",\"endNs\":%" PRId64 ",\"durationNs\":%" PRId64
				",\"waitNs\":%" PRId64 ",\"commitNs\":%" PRId64
				",\"flags\":%u,\"category\":",
				s.spanId, s.parentSpanId, s.dependencySpanId, s.frameId,
				s.tickId, s.loadId, s.viewId, s.batchId, s.threadId,
				s.itemCount, s.byteCount, s.enqueueNs, s.startNs, s.endNs,
				dur, s.waitNs, s.commitNs, s.flags );
			out += buf;
			AppendJsonEscaped( out, Com_ProfileCategoryName( s.category ) );
			out += ",\"outcome\":";
			AppendJsonEscaped( out, Com_ProfileOutcomeName( s.outcome ) );
			out += ",\"name\":";
			AppendJsonEscaped( out, s.name );
			out += ",\"detail\":";
			AppendJsonEscaped( out, s.detail );
			out.push_back( '}' );
		}
		out += "]}\n";
		return DuplicateCString( out, outLength );
	} catch ( ... ) {
		if ( outLength ) {
			*outLength = 0u;
		}
		return nullptr;
	}
}

char *Com_ProfileBuildChromeTraceJson( size_t *outLength ) {
	try {
		std::vector<comProfileSpan_t> spans;
		comProfileStats_t stats{};
		{
			std::lock_guard<std::mutex> lock( g_prof.controlMutex );
			ScopedCapturePause pause;
			pause.Pause();
			CollectSnapshotLocked( spans, stats );
			stats.enabled = pause.savedMode;
		}

		std::string out;
		out.reserve( 1024u + spans.size() * 256u );
		out += "{\"displayTimeUnit\":\"ns\",\"traceEvents\":[";
		char buf[512];
		for ( size_t i = 0u; i < spans.size(); ++i ) {
			if ( i > 0u ) {
				out.push_back( ',' );
			}
			const comProfileSpan_t &s = spans[i];
			const double tsUs = static_cast<double>( s.startNs ) / 1000.0;
			const double durUs = static_cast<double>( SafeDurationNs( s ) ) / 1000.0;
			out += "{\"ph\":\"X\",\"pid\":1,\"name\":";
			AppendJsonEscaped( out, s.name );
			out += ",\"cat\":";
			AppendJsonEscaped( out, Com_ProfileCategoryName( s.category ) );
			std::snprintf( buf, sizeof( buf ),
				",\"tid\":%u,\"ts\":%.3f,\"dur\":%.3f,\"args\":{\"spanId\":%" PRIu64
				",\"parentSpanId\":%" PRIu64 ",\"dependencySpanId\":%" PRIu64
				",\"frameId\":%" PRIu64 ",\"tickId\":%" PRIu64 ",\"loadId\":%" PRIu64
				",\"viewId\":%u,\"batchId\":%u,\"itemCount\":%u,\"byteCount\":%" PRIu64
				",\"enqueueNs\":%" PRId64 ",\"waitNs\":%" PRId64 ",\"commitNs\":%" PRId64
				",\"flags\":%u,\"outcome\":",
				s.threadId, tsUs, durUs, s.spanId, s.parentSpanId,
				s.dependencySpanId, s.frameId, s.tickId, s.loadId,
				s.viewId, s.batchId, s.itemCount, s.byteCount,
				s.enqueueNs, s.waitNs, s.commitNs, s.flags );
			out += buf;
			AppendJsonEscaped( out, Com_ProfileOutcomeName( s.outcome ) );
			out += ",\"detail\":";
			AppendJsonEscaped( out, s.detail );
			out += "}}";
		}
		std::snprintf( buf, sizeof( buf ),
			"],\"otherData\":{\"schema\":\"fntech3.chrome_trace.v1\","
			"\"totalRecorded\":\"%" PRIu64 "\",\"totalDropped\":\"%" PRIu64
			"\",\"droppedOverflow\":\"%" PRIu64 "\",\"droppedNoSlot\":\"%" PRIu64
			"\",\"droppedTorn\":\"%" PRIu64 "\"}}\n",
			stats.totalRecorded, stats.totalDropped, stats.droppedOverflow,
			stats.droppedNoSlot, stats.droppedTorn );
		out += buf;
		return DuplicateCString( out, outLength );
	} catch ( ... ) {
		if ( outLength ) {
			*outLength = 0u;
		}
		return nullptr;
	}
}

char *Com_ProfileBuildSummaryText( uint32_t topN, size_t *outLength ) {
	try {
		std::vector<comProfileSpan_t> spans;
		comProfileStats_t stats{};
		{
			std::lock_guard<std::mutex> lock( g_prof.controlMutex );
			ScopedCapturePause pause;
			pause.Pause();
			CollectSnapshotLocked( spans, stats );
			stats.enabled = pause.savedMode;
		}

		const std::vector<StageAggregate> stages = BuildStageAggregates( spans );
		const CriticalChainReport repFrame = AnalyzeGroupCriticalChain( "frame", spans, ExtractFrameId, false );
		const CriticalChainReport repTick = AnalyzeGroupCriticalChain( "tick", spans, ExtractTickId, false );
		const CriticalChainReport worstLoad = AnalyzeGroupCriticalChain( "load", spans, ExtractLoadId, true );

		std::string out;
		out.reserve( 4096u );
		char line[512];
		std::snprintf( line, sizeof( line ),
			"=== fnTech3 Profile Summary ===\n"
			"recorded=%" PRIu64 " retained=%zu dropped=%" PRIu64
			" (overflow=%" PRIu64 " no_slot=%" PRIu64 " torn=%" PRIu64
			") threads=%u/%u ring=%u\n",
			stats.totalRecorded, spans.size(), stats.totalDropped,
			stats.droppedOverflow, stats.droppedNoSlot, stats.droppedTorn,
			stats.activeThreads, stats.registeredThreads, stats.ringCapacityPerThread );
		out += line;

		const size_t limit = ( topN == 0u ) ? stages.size()
			: ( std::min )( static_cast<size_t>( topN ), stages.size() );
		if ( limit > 0u ) {
			out += "Ranked stages (by total ms):\n";
			out += "  stage                              cat          count   total_ms   self_ms   p50_us   p95_us   p99_us   wait_ms    bytes\n";
			for ( size_t i = 0u; i < limit; ++i ) {
				const StageAggregate &st = stages[i];
				std::snprintf( line, sizeof( line ),
					"  %-34.34s %-12.12s %5" PRIu64 " %9.3f %8.3f %8.1f %8.1f %8.1f %8.3f %9" PRIu64 "\n",
					st.name.c_str(), Com_ProfileCategoryName( st.category ), st.count,
					static_cast<double>( st.totalNs ) / 1e6,
					static_cast<double>( st.selfNs ) / 1e6,
					static_cast<double>( st.medianNs ) / 1e3,
					static_cast<double>( st.p95Ns ) / 1e3,
					static_cast<double>( st.p99Ns ) / 1e3,
					static_cast<double>( st.waitNs ) / 1e6,
					st.bytes );
				out += line;
			}
		}

		auto appendChainText = [&]( const char *title, const CriticalChainReport &c ) {
			if ( !c.present ) {
				return;
			}
			std::snprintf( line, sizeof( line ),
				"Critical chain [%s id=%" PRIu64 " samples=%" PRIu64 " wall=%.3fms chain=%.3fms mode=%s]:\n",
				title, c.groupId, c.sampleCount,
				static_cast<double>( c.wallSpanNs ) / 1e6,
				static_cast<double>( c.chainTotalNs ) / 1e6,
				c.usedExplicitDependencies ? "dependency" : "callstack" );
			out += line;
			for ( size_t i = 0u; i < c.chain.size(); ++i ) {
				const ChainNodeSummary &n = c.chain[i];
				std::snprintf( line, sizeof( line ),
					"  %zu. %s [%s] dur=%.3fms wait=%.3fms commit=%.3fms items=%u bytes=%" PRIu64 " tid=%u%s%s\n",
					i + 1u, n.name.c_str(), Com_ProfileCategoryName( n.category ),
					static_cast<double>( n.durationNs ) / 1e6,
					static_cast<double>( n.waitNs ) / 1e6,
					static_cast<double>( n.commitNs ) / 1e6,
					n.items, n.bytes, n.threadId,
					n.detail.empty() ? "" : " detail=",
					n.detail.empty() ? "" : n.detail.c_str() );
				out += line;
			}
		};

		appendChainText( "representative_frame", repFrame );
		appendChainText( "representative_tick", repTick );
		appendChainText( "worst_load", worstLoad );

		return DuplicateCString( out, outLength );
	} catch ( ... ) {
		if ( outLength ) {
			*outLength = 0u;
		}
		return nullptr;
	}
}

void Com_ProfileFreeString( char *str ) {
	std::free( str );
}

int Com_ProfileExportFile( const char *osPath, int chromeFormat ) {
	if ( !osPath || osPath[0] == '\0' ) {
		return 0;
	}
	size_t len = 0u;
	char *payload = chromeFormat
		? Com_ProfileBuildChromeTraceJson( &len )
		: Com_ProfileBuildReportJson( &len );
	if ( !payload ) {
		return 0;
	}
	std::FILE *fp = std::fopen( osPath, "wb" );
	if ( !fp ) {
		Com_ProfileFreeString( payload );
		return 0;
	}
	const size_t written = std::fwrite( payload, 1u, len, fp );
	const int closeOk = ( std::fclose( fp ) == 0 );
	Com_ProfileFreeString( payload );
	return ( written == len && closeOk ) ? 1 : 0;
}

const comProfileImport_t *Com_ProfileGetImportTable( void ) {
	return &g_profileImportTable;
}

} // extern "C"
