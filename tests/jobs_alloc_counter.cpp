/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/* Separate TU for global operator new/delete allocation tracking in
 * fntech3_jobs_tests, avoiding GCC -Wmismatched-new-delete false positives
 * when std::vector instantiations inline operator delete in tests/jobs_tests.cpp. */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined( __GNUC__ ) || defined( __clang__ )
#define JOBS_TEST_NOINLINE __attribute__( ( noinline ) )
#else
#define JOBS_TEST_NOINLINE
#endif

namespace {
std::atomic<bool> g_trackGlobalNew{ false };
std::atomic<uint64_t> g_globalNewCount{ 0u };
} // namespace

extern "C" {

void JobsTest_BeginGlobalNewTracking( void ) {
	g_globalNewCount.store( 0u, std::memory_order_seq_cst );
	g_trackGlobalNew.store( true, std::memory_order_seq_cst );
}

void JobsTest_EndGlobalNewTracking( void ) {
	g_trackGlobalNew.store( false, std::memory_order_seq_cst );
}

uint64_t JobsTest_GetGlobalNewCount( void ) {
	return g_globalNewCount.load( std::memory_order_seq_cst );
}

} // extern "C"

JOBS_TEST_NOINLINE void *operator new( std::size_t size ) {
	if ( g_trackGlobalNew.load( std::memory_order_relaxed ) ) {
		g_globalNewCount.fetch_add( 1u, std::memory_order_relaxed );
	}
	void *p = std::malloc( size == 0u ? 1u : size );
	if ( p == nullptr ) {
		throw std::bad_alloc();
	}
	return p;
}

JOBS_TEST_NOINLINE void operator delete( void *p ) noexcept {
	std::free( p );
}

JOBS_TEST_NOINLINE void operator delete( void *p, std::size_t ) noexcept {
	std::free( p );
}
