/*
===========================================================================
Copyright (C) 2026-2027 fnTech3 contributors

Unit test suite for JOB-01 high-resolution monotonic span profiler
(code/qcommon/profile.h and code/qcommon/profile.cpp).
===========================================================================
*/

#include "profile.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#define CHECK( expr ) do { \
	if ( !( expr ) ) { \
		std::fprintf( stderr, "CHECK failed: %s (%s:%d)\n", #expr, __FILE__, __LINE__ ); \
		std::abort(); \
	} \
} while ( 0 )

#ifdef _WIN32
#include <process.h>
#define PROFILE_TEST_GETPID() _getpid()
#else
#include <unistd.h>
#define PROFILE_TEST_GETPID() static_cast<int>( getpid() )
#endif

extern "C" {
uint64_t ProfileTest_C_EmitNestedSpans( uint64_t frameId, uint32_t viewId, uint32_t batchId );
int ProfileTest_C_CheckImportTable( void );
}

namespace {

static void TestDisabledZeroCostPath() {
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileSetEnabled( 0 );
	CHECK( !Com_ProfileEnabled() );

	const comProfileImport_t *imp = Com_ProfileGetImportTable();
	CHECK( imp != nullptr );
	CHECK( imp->apiVersion == COM_PROFILE_API_VERSION );
	CHECK( imp->enabledFlag != nullptr );
	CHECK( *imp->enabledFlag == 0u );
	CHECK( ProfileTest_C_CheckImportTable() == 1 );

	const int64_t t0 = Com_ProfileNowNs();
	constexpr int kIterations = 250000;
	for ( int i = 0; i < kIterations; ++i ) {
		comProfileToken_t tok;
		Com_ProfileBeginFast( &tok, COM_PROF_CAT_ENGINE, "disabled.noop", "none",
			0u, static_cast<uint32_t>( i ), 0u, 0, COM_PROF_FLAG_NONE );
		CHECK( tok.active == 0u );
		Com_ProfileEndFast( &tok, 1u, 64u, 0, 0, COM_PROF_OUTCOME_OK );
	}
	const int64_t t1 = Com_ProfileNowNs();
	CHECK( t1 >= t0 );

	/* Direct RecordSpan while disabled must also be a zero-allocation no-op. */
	comProfileSpan_t dummy{};
	dummy.startNs = 100;
	dummy.endNs = 200;
	std::strcpy( dummy.name, "disabled.record" );
	Com_ProfileRecordSpan( &dummy );

	comProfileStats_t stats{};
	Com_ProfileGetStats( &stats );
	CHECK( stats.enabled == 0u );
	CHECK( stats.registeredThreads == 0u );
	CHECK( stats.activeThreads == 0u );
	CHECK( stats.totalRecorded == 0u );
	CHECK( stats.totalDropped == 0u );

	const size_t n = Com_ProfileSnapshotSpans( nullptr, 0u, &stats );
	CHECK( n == 0u );
}

static void TestMonotonicClock() {
	int64_t prev = Com_ProfileNowNs();
	for ( int i = 0; i < 10000; ++i ) {
		const int64_t now = Com_ProfileNowNs();
		CHECK( now >= prev );
		prev = now;
	}

	const int64_t beforeSleep = Com_ProfileNowNs();
	std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
	const int64_t afterSleep = Com_ProfileNowNs();
	const int64_t elapsedNs = afterSleep - beforeSleep;
	CHECK( elapsedNs >= 4000000LL );
	CHECK( elapsedNs < 5000000000LL );
}

static void TestEnabledRecordingAndCAbi() {
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileConfigure( 256u );
	Com_ProfileSetEnabled( 1 );
	CHECK( Com_ProfileEnabled() );
	Com_ProfileSetThreadName( "main" );

	const uint64_t loadId = Com_ProfileBeginLoad( "maps/q3dm1.bsp" );
	CHECK( loadId >= 1u );
	CHECK( Com_ProfileGetLoadId() == loadId );

	Com_ProfileSetTickId( 4200u );
	const uint64_t cParentId = ProfileTest_C_EmitNestedSpans( 77u, 5u, 11u );
	CHECK( cParentId != 0u );
	CHECK( ProfileTest_C_CheckImportTable() == 1 );
	Com_ProfileEndLoad( loadId, COM_PROF_OUTCOME_OK );
	CHECK( Com_ProfileGetLoadId() == 0u );

	comProfileStats_t stats{};
	const size_t count = Com_ProfileSnapshotSpans( nullptr, 0u, &stats );
	CHECK( count == 4u ); /* load.map + c_caller.parent + c_caller.child + c_import.span */
	CHECK( stats.totalRecorded == 4u );
	CHECK( stats.totalDropped == 0u );
	CHECK( stats.registeredThreads == 1u );

	std::vector<comProfileSpan_t> spans( count );
	const size_t copied = Com_ProfileSnapshotSpans( spans.data(), spans.size(), &stats );
	CHECK( copied == 4u );

	bool foundLoad = false;
	bool foundParent = false;
	bool foundChild = false;
	bool foundImport = false;
	uint64_t loadSpanId = 0u;
	for ( const comProfileSpan_t &s : spans ) {
		CHECK( s.spanId != 0u );
		CHECK( s.threadId != 0u );
		CHECK( s.endNs >= s.startNs );
		if ( std::strcmp( s.name, "load.map" ) == 0 ) {
			foundLoad = true;
			loadSpanId = s.spanId;
			CHECK( s.category == COM_PROF_CAT_LOAD );
			CHECK( s.loadId == loadId );
			CHECK( std::strcmp( s.detail, "q3dm1.bsp" ) == 0 );
			CHECK( ( s.flags & COM_PROF_FLAG_LOAD_STAGE ) != 0u );
		} else if ( std::strcmp( s.name, "c_caller.parent" ) == 0 ) {
			foundParent = true;
			CHECK( s.spanId == cParentId );
			CHECK( s.frameId == 77u );
			CHECK( s.tickId == 4200u );
			CHECK( s.loadId == loadId );
			CHECK( s.viewId == 5u );
			CHECK( s.batchId == 11u );
			CHECK( s.itemCount == 1u );
			CHECK( s.byteCount == 1024u );
			CHECK( s.commitNs == 100 );
			CHECK( s.enqueueNs > 0 );
			CHECK( std::strcmp( s.detail, "c11" ) == 0 );
		} else if ( std::strcmp( s.name, "c_caller.child" ) == 0 ) {
			foundChild = true;
			CHECK( s.parentSpanId == cParentId );
			CHECK( s.dependencySpanId == cParentId );
			CHECK( s.viewId == 5u );
			CHECK( s.batchId == 12u );
			CHECK( s.itemCount == 16u );
			CHECK( s.byteCount == 65536u );
			CHECK( s.waitNs == 1200 );
			CHECK( s.commitNs == 350 );
			CHECK( ( s.flags & COM_PROF_FLAG_GPU_UPLOAD ) != 0u );
		} else if ( std::strcmp( s.name, "c_import.span" ) == 0 ) {
			foundImport = true;
			CHECK( s.viewId == 3u );
			CHECK( s.batchId == 7u );
			CHECK( s.itemCount == 4u );
			CHECK( s.byteCount == 2048u );
			CHECK( s.waitNs == 500 );
			CHECK( s.commitNs == 50 );
			CHECK( ( s.flags & COM_PROF_FLAG_GPU_WAIT ) != 0u );
		}
	}
	CHECK( foundLoad && foundParent && foundChild && foundImport );
	CHECK( loadSpanId != 0u );
	for ( const comProfileSpan_t &s : spans ) {
		if ( std::strcmp( s.name, "c_caller.parent" ) == 0 ) {
			CHECK( s.parentSpanId == loadSpanId );
		}
	}
}

static void TestBoundedWrapAndDropCounting() {
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileConfigure( 64u );
	Com_ProfileSetEnabled( 1 );

	constexpr uint32_t kTotal = 250u;
	for ( uint32_t i = 0u; i < kTotal; ++i ) {
		comProfileSpan_t s{};
		s.frameId = 1u;
		s.batchId = i;
		s.itemCount = i;
		s.byteCount = static_cast<uint64_t>( i ) * 16u;
		s.startNs = 1000LL + static_cast<int64_t>( i ) * 100LL;
		s.endNs = s.startNs + 50LL;
		s.category = COM_PROF_CAT_FILESYSTEM;
		s.outcome = COM_PROF_OUTCOME_OK;
		s.flags = COM_PROF_FLAG_BLOCKING_IO;
		std::strcpy( s.name, "fs.wrap_test" );
		Com_ProfileRecordSpan( &s );
	}

	comProfileStats_t stats{};
	const size_t retained = Com_ProfileSnapshotSpans( nullptr, 0u, &stats );
	CHECK( stats.ringCapacityPerThread == 64u );
	CHECK( retained == 64u );
	CHECK( stats.totalRecorded == kTotal );
	CHECK( stats.droppedOverflow == ( kTotal - 64u ) );
	CHECK( stats.totalDropped == ( kTotal - 64u ) );

	std::vector<comProfileSpan_t> spans( retained );
	const size_t copied = Com_ProfileSnapshotSpans( spans.data(), spans.size(), &stats );
	CHECK( copied == 64u );
	for ( size_t i = 0u; i < copied; ++i ) {
		CHECK( spans[i].batchId == ( kTotal - 64u ) + static_cast<uint32_t>( i ) );
	}

	/* Verify reset clears counts and buffers cleanly. */
	Com_ProfileReset();
	Com_ProfileGetStats( &stats );
	CHECK( stats.totalRecorded == 0u );
	CHECK( stats.totalDropped == 0u );
	CHECK( Com_ProfileSnapshotSpans( nullptr, 0u, &stats ) == 0u );
}

static void TestMultiThreadPerThreadBuffersAndExitedRetention() {
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileConfigure( 1024u );
	Com_ProfileSetEnabled( 1 );

	static constexpr uint32_t kThreads = 8u;
	static constexpr uint32_t kPerThread = 500u;
	std::atomic<uint32_t> ready{ 0u };
	std::atomic<bool> go{ false };

	std::vector<std::thread> workers;
	workers.reserve( kThreads );
	for ( uint32_t t = 0u; t < kThreads; ++t ) {
		workers.emplace_back( [t, &ready, &go]() {
			char tname[32];
			std::snprintf( tname, sizeof( tname ), "worker-%u", t );
			Com_ProfileSetThreadName( tname );
			ready.fetch_add( 1u, std::memory_order_release );
			while ( !go.load( std::memory_order_acquire ) ) {
				std::this_thread::yield();
			}
			for ( uint32_t i = 0u; i < kPerThread; ++i ) {
				comProfileToken_t tok;
				Com_ProfileBeginFast( &tok, COM_PROF_CAT_JOB, "job.worker_chunk", tname,
					0u, t * 10000u + i, 0u, Com_ProfileNowNs(), COM_PROF_FLAG_ASYNC );
				Com_ProfileEndFast( &tok, 1u, 128u, 0, 0, COM_PROF_OUTCOME_OK );
			}
		} );
	}

	while ( ready.load( std::memory_order_acquire ) < kThreads ) {
		std::this_thread::yield();
	}
	go.store( true, std::memory_order_release );

	for ( std::thread &w : workers ) {
		w.join();
	}

	/*
	 * All 8 worker threads have now exited; wait briefly if OS TLS detach
	 * callbacks (e.g. MinGW32 winpthreads DLL_THREAD_DETACH) complete just
	 * after join(), then verify spans remain intact for owner export!
	 */
	comProfileStats_t stats{};
	for ( int attempt = 0; attempt < 200; ++attempt ) {
		Com_ProfileGetStats( &stats );
		if ( stats.activeThreads == 0u ) {
			break;
		}
		std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	}
	const size_t total = Com_ProfileSnapshotSpans( nullptr, 0u, &stats );
	CHECK( total == kThreads * kPerThread );
	CHECK( stats.totalRecorded == kThreads * kPerThread );
	CHECK( stats.totalDropped == 0u );
	CHECK( stats.registeredThreads == kThreads );
	CHECK( stats.activeThreads == 0u );

	std::vector<comProfileSpan_t> spans( total );
	CHECK( Com_ProfileSnapshotSpans( spans.data(), spans.size(), &stats ) == total );

	std::set<uint64_t> uniqueSpanIds;
	std::set<uint32_t> uniqueThreadIds;
	for ( const comProfileSpan_t &s : spans ) {
		CHECK( uniqueSpanIds.insert( s.spanId ).second );
		uniqueThreadIds.insert( s.threadId );
		CHECK( s.endNs >= s.startNs );
	}
	CHECK( uniqueThreadIds.size() == kThreads );

	/* Reset must reclaim all exited thread slots so new threads never exhaust table. */
	Com_ProfileReset();
	Com_ProfileGetStats( &stats );
	CHECK( stats.registeredThreads == 0u );
	CHECK( stats.activeThreads == 0u );

	/* Concurrent owner snapshot stress while 4 workers actively write (pause/resume safety). */
	{
		std::atomic<bool> stopStress{ false };
		std::vector<std::thread> stressWorkers;
		for ( uint32_t t = 0u; t < 4u; ++t ) {
			stressWorkers.emplace_back( [t, &stopStress]() {
				uint32_t iter = 0u;
				while ( !stopStress.load( std::memory_order_acquire ) ) {
					comProfileToken_t tok;
					Com_ProfileBeginFast( &tok, COM_PROF_CAT_JOB, "job.stress_chunk", "stress",
						0u, t * 100000u + ( iter++ ), 0u, 0, COM_PROF_FLAG_ASYNC );
					Com_ProfileEndFast( &tok, 1u, 64u, 0, 0, COM_PROF_OUTCOME_OK );
				}
			} );
		}
		for ( int p = 0; p < 15; ++p ) {
			comProfileStats_t midStats{};
			const size_t n = Com_ProfileSnapshotSpans( nullptr, 0u, &midStats );
			CHECK( midStats.droppedTorn == 0u );
			CHECK( midStats.enabled == 1u );
			if ( n > 0u ) {
				std::vector<comProfileSpan_t> midSpans( n );
				(void)Com_ProfileSnapshotSpans( midSpans.data(), midSpans.size(), &midStats );
				for ( const comProfileSpan_t &ms : midSpans ) {
					CHECK( ms.endNs >= ms.startNs );
					CHECK( ms.name[0] != '\0' );
				}
			}
			std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		}
		stopStress.store( true, std::memory_order_release );
		for ( std::thread &w : stressWorkers ) {
			w.join();
		}
		comProfileStats_t postStats{};
		for ( int attempt = 0; attempt < 200; ++attempt ) {
			Com_ProfileGetStats( &postStats );
			if ( postStats.activeThreads == 0u ) {
				break;
			}
			std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		}
		(void)Com_ProfileSnapshotSpans( nullptr, 0u, &postStats );
		CHECK( postStats.droppedTorn == 0u );
		CHECK( postStats.enabled == 1u );
		CHECK( postStats.totalRecorded > 0u );
		Com_ProfileReset();
	}

	/* Saturate beyond COM_PROFILE_MAX_THREADS without reset: excess threads count droppedNoSlot. */
	constexpr uint32_t kOverThreads = COM_PROFILE_MAX_THREADS + 4u;
	for ( uint32_t t = 0u; t < kOverThreads; ++t ) {
		std::thread th( [t]() {
			comProfileSpan_t s{};
			s.startNs = static_cast<int64_t>( t ) * 10;
			s.endNs = s.startNs + 5;
			std::strcpy( s.name, "slot.fill" );
			Com_ProfileRecordSpan( &s );
		} );
		th.join();
	}
	Com_ProfileGetStats( &stats );
	CHECK( stats.registeredThreads == COM_PROFILE_MAX_THREADS );
	CHECK( stats.droppedNoSlot == 4u );
	CHECK( stats.totalDropped >= 4u );

	for ( int attempt = 0; attempt < 200; ++attempt ) {
		Com_ProfileGetStats( &stats );
		if ( stats.activeThreads == 0u ) {
			break;
		}
		std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	}
	Com_ProfileReset();
	Com_ProfileGetStats( &stats );
	CHECK( stats.registeredThreads == 0u );
	CHECK( stats.droppedNoSlot == 0u );
}

static void TestDependencyChainAndExport() {
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileConfigure( 512u );
	Com_ProfileSetEnabled( 1 );

	/*
	 * Frame 100: explicit cross-stage dependency chains.
	 * Short chain: A1 (1ms) -> A2 (2ms) = 3ms
	 * Long chain:  B1 (2ms) -> B2 (5ms, tid=202) -> B3 (4ms, tid=101) = 11ms
	 */
	auto emitManual = []( uint64_t spanId, uint64_t parentId, uint64_t depId,
		uint64_t frameId, uint64_t tickId, uint64_t loadId, uint32_t tid,
		int64_t startNs, int64_t durNs, int64_t waitNs, int64_t commitNs,
		uint16_t cat, uint32_t flags, const char *name, const char *detail,
		uint32_t items, uint64_t bytes ) {
		comProfileSpan_t s{};
		s.spanId = spanId;
		s.parentSpanId = parentId;
		s.dependencySpanId = depId;
		s.frameId = frameId;
		s.tickId = tickId;
		s.loadId = loadId;
		s.threadId = tid;
		s.enqueueNs = startNs;
		s.startNs = startNs;
		s.endNs = startNs + durNs;
		s.waitNs = waitNs;
		s.commitNs = commitNs;
		s.category = cat;
		s.outcome = COM_PROF_OUTCOME_OK;
		s.flags = flags;
		s.itemCount = items;
		s.byteCount = bytes;
		std::strncpy( s.name, name, sizeof( s.name ) - 1u );
		std::strncpy( s.detail, detail, sizeof( s.detail ) - 1u );
		Com_ProfileRecordSpan( &s );
	};

	emitManual( 10u, 0u, 0u, 100u, 0u, 0u, 101u, 1000000, 1000000, 0, 0,
		COM_PROF_CAT_ENGINE, COM_PROF_FLAG_NONE, "short.a1", "s1", 1u, 100u );
	emitManual( 11u, 0u, 10u, 100u, 0u, 0u, 101u, 2000000, 2000000, 0, 0,
		COM_PROF_CAT_ENGINE, COM_PROF_FLAG_NONE, "short.a2", "s2", 1u, 200u );

	emitManual( 20u, 0u, 0u, 100u, 0u, 0u, 101u, 1000000, 2000000, 0, 0,
		COM_PROF_CAT_FILESYSTEM, COM_PROF_FLAG_BLOCKING_IO, "crit.fs_read", "q3dm1\"\\test", 1u, 4096u );
	emitManual( 21u, 0u, 20u, 100u, 0u, 0u, 202u, 3000000, 5000000, 100000, 0,
		COM_PROF_CAT_LOAD, COM_PROF_FLAG_ASYNC, "crit.decode", "png\nline", 4u, 65536u );
	emitManual( 22u, 0u, 21u, 100u, 0u, 0u, 101u, 8000000, 4000000, 500000, 200000,
		COM_PROF_CAT_RENDER_BACK, COM_PROF_FLAG_GPU_UPLOAD, "crit.upload", "vk", 1u, 65536u );

	/* Tick 50: nested serial callstack + deliberate pacing sleep (pacing must not win CPU root). */
	emitManual( 30u, 0u, 0u, 0u, 50u, 0u, 101u, 10000000, 50000000, 50000000, 0,
		COM_PROF_CAT_ENGINE, COM_PROF_FLAG_PACING, "engine.frame.pacing_sleep", "", 0u, 0u );
	emitManual( 31u, 0u, 0u, 0u, 50u, 0u, 101u, 60000000, 6000000, 0, 0,
		COM_PROF_CAT_SERVER, COM_PROF_FLAG_NONE, "server.frame", "", 1u, 0u );
	emitManual( 32u, 31u, 0u, 0u, 50u, 0u, 101u, 60500000, 1500000, 0, 0,
		COM_PROF_CAT_SERVER, COM_PROF_FLAG_NONE, "server.bot_frame", "", 4u, 0u );
	emitManual( 33u, 31u, 0u, 0u, 50u, 0u, 101u, 62000000, 3500000, 0, 0,
		COM_PROF_CAT_SERVER, COM_PROF_FLAG_NONE, "server.snapshot.visibility", "", 64u, 0u );

	/* Export owner-side JSON, Chrome Trace, and Summary (strictly outside capture). */
	Com_ProfileSetEnabled( 0 );

	size_t reportLen = 0u;
	char *reportJson = Com_ProfileBuildReportJson( &reportLen );
	CHECK( reportJson != nullptr && reportLen > 100u );
	const std::string report( reportJson, reportLen );
	Com_ProfileFreeString( reportJson );

	CHECK( report.find( "\"schema\":\"fntech3.profile.v1\"" ) != std::string::npos );
	CHECK( report.find( "\"usedExplicitDependencies\":true" ) != std::string::npos );
	CHECK( report.find( "\"chainTotalNs\":11000000" ) != std::string::npos );
	CHECK( report.find( "\"crit.fs_read\"" ) != std::string::npos );
	CHECK( report.find( "\"crit.decode\"" ) != std::string::npos );
	CHECK( report.find( "\"crit.upload\"" ) != std::string::npos );
	/* Verify JSON string escaping for quotes, backslashes, and newlines. */
	CHECK( report.find( "\"q3dm1\\\"\\\\test\"" ) != std::string::npos );
	CHECK( report.find( "\"png\\nline\"" ) != std::string::npos );
	/* Verify tick callstack chain picks server.frame -> server.snapshot.visibility (not pacing_sleep). */
	const size_t tickPos = report.find( "\"tickRepresentative\":" );
	CHECK( tickPos != std::string::npos );
	const size_t visPos = report.find( "\"server.snapshot.visibility\"", tickPos );
	CHECK( visPos != std::string::npos );

	size_t chromeLen = 0u;
	char *chromeJson = Com_ProfileBuildChromeTraceJson( &chromeLen );
	CHECK( chromeJson != nullptr && chromeLen > 100u );
	const std::string chrome( chromeJson, chromeLen );
	Com_ProfileFreeString( chromeJson );
	CHECK( chrome.find( "\"traceEvents\":[" ) != std::string::npos );
	CHECK( chrome.find( "\"ph\":\"X\"" ) != std::string::npos );
	CHECK( chrome.find( "\"displayTimeUnit\":\"ns\"" ) != std::string::npos );

	size_t summaryLen = 0u;
	char *summaryText = Com_ProfileBuildSummaryText( 10u, &summaryLen );
	CHECK( summaryText != nullptr && summaryLen > 50u );
	const std::string summary( summaryText, summaryLen );
	Com_ProfileFreeString( summaryText );
	CHECK( summary.find( "=== fnTech3 Profile Summary ===" ) != std::string::npos );
	CHECK( summary.find( "crit.decode" ) != std::string::npos );
	CHECK( summary.find( "mode=dependency" ) != std::string::npos );
	CHECK( summary.find( "mode=callstack" ) != std::string::npos );

	/* File export check (both JSON and Chrome Trace), PID-unique for parallel runs. */
	const int pid = PROFILE_TEST_GETPID();
	char jsonFileBuf[96];
	char chromeFileBuf[96];
	std::snprintf( jsonFileBuf, sizeof( jsonFileBuf ), "fntech3_profile_unit_test_report_%d.json", pid );
	std::snprintf( chromeFileBuf, sizeof( chromeFileBuf ), "fntech3_profile_unit_test_chrome_%d.json", pid );
	const char *jsonFile = jsonFileBuf;
	const char *chromeFile = chromeFileBuf;
	CHECK( Com_ProfileExportFile( jsonFile, 0 ) == 1 );
	CHECK( Com_ProfileExportFile( chromeFile, 1 ) == 1 );
	{
		std::ifstream jf( jsonFile, std::ios::binary );
		CHECK( jf.good() );
		std::string fileData( ( std::istreambuf_iterator<char>( jf ) ), std::istreambuf_iterator<char>() );
		CHECK( fileData.find( "\"fntech3.profile.v1\"" ) != std::string::npos );
	}
	{
		std::ifstream cf( chromeFile, std::ios::binary );
		CHECK( cf.good() );
		std::string fileData( ( std::istreambuf_iterator<char>( cf ) ), std::istreambuf_iterator<char>() );
		CHECK( fileData.find( "\"traceEvents\"" ) != std::string::npos );
	}
	std::remove( jsonFile );
	std::remove( chromeFile );
}

static void TestMalformedAndEdgeInputs() {
	/* Path containment checks. */
	CHECK( Com_ProfileValidateRelativePath( nullptr ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "." ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( ".." ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "../escape.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "traces/../escape.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "/etc/passwd" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "\\windows\\system32" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "C:/temp/out.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "C:\\temp\\out.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "bad:stream.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "a//b.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "bad*glob.json" ) == 0 );
	CHECK( Com_ProfileValidateRelativePath( "bad\nline.json" ) == 0 );
	std::string tooLong( 130u, 'a' );
	CHECK( Com_ProfileValidateRelativePath( tooLong.c_str() ) == 0 );

	CHECK( Com_ProfileValidateRelativePath( "profile.json" ) == 1 );
	CHECK( Com_ProfileValidateRelativePath( "traces/q3dm1_load.json" ) == 1 );
	CHECK( Com_ProfileValidateRelativePath( "sub/dir/trace-01.json" ) == 1 );

	/* Safe handling of NULL/bad args, inverted timestamps, cyclic deps, deep nesting, unwind. */
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileConfigure( 1u ); /* clamps up to COM_PROFILE_MIN_RING_SPANS (64) */
	comProfileStats_t stats{};
	Com_ProfileGetStats( &stats );
	CHECK( stats.ringCapacityPerThread == COM_PROFILE_MIN_RING_SPANS );
	Com_ProfileConfigure( 99999999u ); /* clamps down to COM_PROFILE_MAX_RING_SPANS */
	Com_ProfileGetStats( &stats );
	CHECK( stats.ringCapacityPerThread == COM_PROFILE_MAX_RING_SPANS );
	Com_ProfileConfigure( 256u );
	Com_ProfileSetEnabled( 1 );

	Com_ProfileBegin( nullptr, COM_PROF_CAT_ENGINE, nullptr, nullptr, 0u, 0u, 0u, 0, 0u );
	Com_ProfileEnd( nullptr, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
	Com_ProfileRecordSpan( nullptr );
	Com_ProfileGetStats( nullptr );
	CHECK( Com_ProfileExportFile( nullptr, 0 ) == 0 );
	CHECK( Com_ProfileExportFile( "", 0 ) == 0 );

	/* Double-end and inactive token must be no-ops. */
	comProfileToken_t tok{};
	Com_ProfileEnd( &tok, 1u, 1u, 0, 0, COM_PROF_OUTCOME_OK );
	Com_ProfileBegin( &tok, COM_PROF_CAT_ENGINE, "double.end", nullptr, 0u, 0u, 0u, 0, 0u );
	Com_ProfileEnd( &tok, 1u, 1u, 0, 0, COM_PROF_OUTCOME_OK );
	Com_ProfileEnd( &tok, 2u, 2u, 0, 0, COM_PROF_OUTCOME_ERROR );

	/* Inverted timestamps, negative waits, invalid category/outcome, cyclic deps. */
	comProfileSpan_t badA{};
	badA.spanId = 9001u;
	badA.parentSpanId = 9001u; /* self-parent */
	badA.dependencySpanId = 9002u; /* cycle with badB */
	badA.frameId = 555u;
	badA.startNs = 5000;
	badA.endNs = 1000; /* inverted */
	badA.waitNs = -999;
	badA.commitNs = -42;
	badA.category = 999u;
	badA.outcome = 999u;
	std::memset( badA.name, 'X', sizeof( badA.name ) ); /* missing NUL */
	std::memset( badA.detail, 'Y', sizeof( badA.detail ) );
	Com_ProfileRecordSpan( &badA );

	comProfileSpan_t badB{};
	badB.spanId = 9002u;
	badB.dependencySpanId = 9001u; /* cycle back to badA */
	badB.frameId = 555u;
	badB.startNs = 6000;
	badB.endNs = 9000;
	std::strcpy( badB.name, "cycle.b" );
	Com_ProfileRecordSpan( &badB );

	/* Stack overflow past COM_PROFILE_MAX_STACK_DEPTH + Q_longjmp unwind recovery. */
	const uint64_t errLoad = Com_ProfileBeginLoad( "maps/error_drop.bsp" );
	comProfileToken_t deep[COM_PROFILE_MAX_STACK_DEPTH + 6u];
	for ( size_t i = 0u; i < COM_PROFILE_MAX_STACK_DEPTH + 6u; ++i ) {
		Com_ProfileBegin( &deep[i], COM_PROF_CAT_ENGINE, "deep.nest", nullptr, 0u, 0u, 0u, 0, 0u );
	}
	CHECK( Com_ProfileCurrentSpanId() != 0u );
	Com_ProfileResetThreadStack();
	CHECK( Com_ProfileCurrentSpanId() == 0u );

	/* Snapshot + JSON + Summary must handle cyclic deps & clamped fields cleanly. */
	size_t n = Com_ProfileSnapshotSpans( nullptr, 0u, &stats );
	CHECK( n == 4u ); /* double.end + badA + badB + unwound error load.map */
	std::vector<comProfileSpan_t> spans( n );
	CHECK( Com_ProfileSnapshotSpans( spans.data(), spans.size(), &stats ) == n );

	bool sawSanitizedBadA = false;
	bool sawErrorLoad = false;
	for ( const comProfileSpan_t &s : spans ) {
		if ( s.spanId == 9001u ) {
			sawSanitizedBadA = true;
			CHECK( s.endNs == s.startNs );
			CHECK( s.waitNs == 0 );
			CHECK( s.commitNs == 0 );
			CHECK( s.category == COM_PROF_CAT_ENGINE );
			CHECK( s.outcome == COM_PROF_OUTCOME_OK );
			CHECK( s.name[COM_PROFILE_NAME_LEN - 1u] == '\0' );
			CHECK( s.detail[COM_PROFILE_DETAIL_LEN - 1u] == '\0' );
		} else if ( std::strcmp( s.name, "load.map" ) == 0 && s.loadId == errLoad ) {
			sawErrorLoad = true;
			CHECK( s.outcome == COM_PROF_OUTCOME_ERROR );
		}
	}
	CHECK( sawSanitizedBadA && sawErrorLoad );

	char *json = Com_ProfileBuildReportJson( nullptr );
	CHECK( json != nullptr );
	Com_ProfileFreeString( json );

	/* Repeated shutdown / re-init idempotence. */
	Com_ProfileShutdown();
	Com_ProfileShutdown();
	Com_ProfileInit();
	Com_ProfileShutdown();
}

} // namespace

int main() {
	TestDisabledZeroCostPath();
	TestMonotonicClock();
	TestEnabledRecordingAndCAbi();
	TestBoundedWrapAndDropCounting();
	TestMultiThreadPerThreadBuffersAndExitedRetention();
	TestDependencyChainAndExport();
	TestMalformedAndEdgeInputs();
	std::printf( "fntech3_profile_tracer_tests: all tests passed!\n" );
	return 0;
}
