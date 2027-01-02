/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors.

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 2 of the License, or (at your
option) any later version.
===========================================================================
*/

/*
 * Real-binary renderer API version-mismatch & guard-page test.
 *
 * Loads each compiled renderer shared module passed on argv (e.g.
 * fnql_glx_x86.dll, fnql_vk_x86.dll) and invokes its exported GetRefAPI
 * against hardware guard-paged truncated refimport_t prefixes (VirtualAlloc +
 * PAGE_NOACCESS on Windows; mmap + PROT_NONE on POSIX). Any speculative read
 * past Printf (or into newly appended refimport_t fields) before rejecting a
 * mismatched REF_API_VERSION causes an immediate hardware fault.
 */

#include "../code/qcommon/q_shared.h"
#include "../code/qcommon/qcommon.h"
#include "../code/renderercommon/tr_public.h"

#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#define CHECK( cond ) do { \
	if ( !( cond ) ) { \
		std::fprintf( stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond ); \
		std::exit( 1 ); \
	} \
} while ( 0 )

namespace {

using ProbeGetRefAPI_t = refexport_t *( QDECL * )( int apiVersion, refimport_t *rimp );

struct GuardedRegion {
	void *base = nullptr;
	size_t totalSize = 0;
	unsigned char *ptr = nullptr;
};

size_t PageSize() {
#ifdef _WIN32
	SYSTEM_INFO si;
	GetSystemInfo( &si );
	return static_cast<size_t>( si.dwPageSize );
#else
	return static_cast<size_t>( sysconf( _SC_PAGESIZE ) );
#endif
}

GuardedRegion AllocGuardTail( size_t readablePrefixBytes ) {
	const size_t page = PageSize();
	CHECK( readablePrefixBytes > 0 && readablePrefixBytes <= page );
	GuardedRegion r;
	r.totalSize = page * 2;
#ifdef _WIN32
	r.base = VirtualAlloc( nullptr, r.totalSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE );
	CHECK( r.base != nullptr );
	DWORD oldProt = 0;
	BOOL ok = VirtualProtect( static_cast<unsigned char *>( r.base ) + page, page, PAGE_NOACCESS, &oldProt );
	CHECK( ok != 0 );
#else
	r.base = mmap( nullptr, r.totalSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
	CHECK( r.base != MAP_FAILED );
	CHECK( mprotect( static_cast<unsigned char *>( r.base ) + page, page, PROT_NONE ) == 0 );
#endif
	r.ptr = static_cast<unsigned char *>( r.base ) + page - readablePrefixBytes;
	std::memset( r.ptr, 0, readablePrefixBytes );
	return r;
}

void FreeGuardTail( GuardedRegion &r ) {
	if ( !r.base ) {
		return;
	}
#ifdef _WIN32
	VirtualFree( r.base, 0, MEM_RELEASE );
#else
	munmap( r.base, r.totalSize );
#endif
	r.base = nullptr;
	r.ptr = nullptr;
}

int g_printCalls = 0;
char g_lastMessage[512];

void QDECL MockPrintf( printParm_t, const char *fmt, ... ) {
	++g_printCalls;
	va_list ap;
	va_start( ap, fmt );
	std::vsnprintf( g_lastMessage, sizeof( g_lastMessage ), fmt, ap );
	va_end( ap );
}

comGameBspFormat_t MockGameBspFormat( int ) {
	return COM_GAME_BSP_RTCW;
}

uint32_t MockWorkerCount( void ) {
	return 0u;
}

int MockRunRangeSync( uint32_t, uint32_t, refJobPriority_t, refJobRangeFn_t, void * ) {
	return 0;
}

} // namespace

int main( int argc, char **argv ) {
	CHECK( argc >= 2 );

	const size_t printfOnlyBytes = sizeof( void * );
	const size_t preJobsBytes = offsetof( refimport_t, Jobs_WorkerCount );
	CHECK( preJobsBytes > printfOnlyBytes );
	CHECK( offsetof( refimport_t, Jobs_RunRangeSync ) > preJobsBytes );

	GuardedRegion tiny = AllocGuardTail( printfOnlyBytes );
	GuardedRegion prevApi = AllocGuardTail( preJobsBytes );
	const auto printfPtr = &MockPrintf;
	std::memcpy( tiny.ptr, &printfPtr, sizeof( printfPtr ) );
	std::memcpy( prevApi.ptr, &printfPtr, sizeof( printfPtr ) );

	const int badVersions[] = {
		INT_MIN, -1, 0, 14, REF_API_VERSION - 2, REF_API_VERSION - 1, REF_API_VERSION + 1, INT_MAX
	};

	for ( int i = 1; i < argc; ++i ) {
		const char *path = argv[i];
#ifdef _WIN32
		HMODULE lib = LoadLibraryA( path );
		if ( !lib ) {
			std::fprintf( stderr, "LoadLibraryA failed for %s (err=%lu)\n",
				path, static_cast<unsigned long>( GetLastError() ) );
			return 1;
		}
		FARPROC proc = GetProcAddress( lib, "GetRefAPI" );
		ProbeGetRefAPI_t fn = nullptr;
		static_assert( sizeof( fn ) == sizeof( proc ), "function pointer size mismatch" );
		std::memcpy( &fn, &proc, sizeof( fn ) );
#else
		void *lib = dlopen( path, RTLD_NOW );
		if ( !lib ) {
			std::fprintf( stderr, "dlopen failed for %s: %s\n", path, dlerror() );
			return 1;
		}
		auto fn = reinterpret_cast<ProbeGetRefAPI_t>( dlsym( lib, "GetRefAPI" ) );
#endif
		CHECK( fn != nullptr );

		/* NULL import table rejected cleanly before any dereference */
		CHECK( fn( REF_API_VERSION, nullptr ) == nullptr );
		CHECK( fn( REF_API_VERSION - 1, nullptr ) == nullptr );

		/* Mismatched versions against guard-paged truncated tables MUST NOT read past Printf */
		for ( int ver : badVersions ) {
			for ( GuardedRegion *reg : { &tiny, &prevApi } ) {
				g_printCalls = 0;
				g_lastMessage[0] = '\0';
				refexport_t *ret = fn( ver, reinterpret_cast<refimport_t *>( reg->ptr ) );
				CHECK( ret == nullptr );
				CHECK( g_printCalls == 1 );
				CHECK( std::strstr( g_lastMessage, "Mismatched REF_API_VERSION" ) != nullptr );
			}
		}

		/* Matching version with missing required GameBspFormat rejected cleanly */
		refimport_t missingBsp{};
		missingBsp.Printf = MockPrintf;
		g_printCalls = 0;
		CHECK( fn( REF_API_VERSION, &missingBsp ) == nullptr );
		CHECK( g_printCalls == 1 );

		/* Matching version with full valid table (including job imports) succeeds */
		refimport_t valid{};
		valid.Printf = MockPrintf;
		valid.GameBspFormat = MockGameBspFormat;
		valid.Jobs_WorkerCount = MockWorkerCount;
		valid.Jobs_RunRangeSync = MockRunRangeSync;
		refexport_t *exp = fn( REF_API_VERSION, &valid );
		CHECK( exp != nullptr );
		CHECK( exp->Shutdown != nullptr );
		CHECK( exp->BeginRegistration != nullptr );

#ifdef _WIN32
		FreeLibrary( lib );
#else
		dlclose( lib );
#endif
		std::printf( "Verified real renderer module ABI & guard-page version rejection: %s\n", path );
	}

	FreeGuardTail( tiny );
	FreeGuardTail( prevApi );
	return 0;
}
