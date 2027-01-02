/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors.

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or (at your
option) any later version.
===========================================================================
*/

/*
 * Comprehensive parity, stability, adversarial-input, failure-fallback,
 * Alice sprite ordering, and barrier/crossover benchmark suite for the shared
 * renderer-common draw-surface radix sort kernel
 * (code/renderercommon/tr_drawsort.{h,c}).
 *
 * Modes:
 *   (default)       Run full unit, stability, endian, fallback, and 0..16w parity suite.
 *   --bench         Sweep 64..131072 drawsurfs across 0/1/2/4/8/16 workers and grains,
 *                   measuring full 8-barrier cost and realistic Q3/WolfET distributions.
 *   --bench-json    Same sweep, emitting machine-readable JSON to stdout.
 */

#include "../code/renderercommon/tr_drawsort.h"

#ifdef FNTECH3_HAVE_JOBS
#include "../code/qcommon/jobs.h"
#endif

#include <algorithm>
#include <cinttypes>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define TEST_CHECK( cond ) do { \
	if ( !( cond ) ) { \
		std::fprintf( stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond ); \
		std::exit( 1 ); \
	} \
} while ( 0 )

namespace {

constexpr uint32_t kMaxDrawSurfs = 0x20000u; /* MAX_DRAWSURFS = 131072 */

/* Mirrors GLx/Vulkan QSORT bit packing (tr_local.h). */
constexpr uint32_t kQSortFogShift    = 1u;
constexpr uint32_t kQSortEntityShift = 6u;
constexpr uint32_t kQSortShaderShift = 16u;
constexpr uint32_t kRefEntityWorld   = 1023u;

/* Exact 12-byte Win32 x86 drawSurf_t layout (sort + surface pointer/id + flags). */
struct DrawSurf12 {
	uint32_t sort;
	uint32_t surfaceId; /* encodes original source index to verify 100% stability */
	uint32_t flags;
};
static_assert( sizeof( DrawSurf12 ) == 12u, "DrawSurf12 size" );

/* Exact 24-byte 64-bit drawSurf_t layout. */
struct DrawSurf24 {
	uint32_t sort;
	uint32_t pad0;
	uint64_t surfacePtr; /* encodes original source index */
	uint32_t flags;
	uint32_t pad1;
};
static_assert( sizeof( DrawSurf24 ) == 24u, "DrawSurf24 size" );

/* Non-zero sortOffset custom layout (20 bytes). */
struct DrawSurfOffset20 {
	uint32_t tagBefore;
	uint32_t sort;
	uint32_t origIndex;
	uint32_t flags;
	uint32_t tagAfter;
};
static_assert( sizeof( DrawSurfOffset20 ) == 20u, "DrawSurfOffset20 size" );

static uint32_t NextRand( uint32_t &state )
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

static uint32_t ByteSwap32( uint32_t v )
{
	return ( ( v & 0x000000FFu ) << 24 ) |
	       ( ( v & 0x0000FF00u ) << 8 )  |
	       ( ( v & 0x00FF0000u ) >> 8 )  |
	       ( ( v & 0xFF000000u ) >> 24 );
}

static uint32_t PackQSortKey( uint32_t shaderIdx, uint32_t entityNum, uint32_t fogNum, uint32_t dlight )
{
	return ( ( shaderIdx & 0x3FFFu ) << kQSortShaderShift ) |
	       ( ( entityNum & 0x3FFu ) << kQSortEntityShift ) |
	       ( ( fogNum & 0x1Fu ) << kQSortFogShift ) |
	       ( dlight & 1u );
}

/* =========================================================================
 * Verbatim independent oracle matching pre-extraction R_Radix / R_RadixSort
 * ========================================================================= */
template <typename T>
static void OriginalRadixPassOracle( int byteOffset, size_t size, const T *source, T *dest, size_t sortOffset )
{
	uint32_t count[256] = {};
	uint32_t index[256] = {};

	const unsigned char *base = reinterpret_cast<const unsigned char *>( source );
	for ( size_t i = 0; i < size; ++i ) {
		const unsigned char b = base[i * sizeof( T ) + sortOffset + static_cast<size_t>( byteOffset )];
		++count[b];
	}

	index[0] = 0u;
	for ( int i = 1; i < 256; ++i ) {
		index[i] = index[i - 1] + count[i - 1];
	}

	for ( size_t i = 0; i < size; ++i ) {
		const unsigned char b = base[i * sizeof( T ) + sortOffset + static_cast<size_t>( byteOffset )];
		dest[index[b]++] = source[i];
	}
}

template <typename T>
static void OriginalRadixSortOracle( T *source, size_t size, size_t sortOffset, bool bigEndian )
{
	if ( size <= 1u ) {
		return;
	}
	std::vector<T> scratch( size );
	if ( !bigEndian ) {
		OriginalRadixPassOracle( 0, size, source, scratch.data(), sortOffset );
		OriginalRadixPassOracle( 1, size, scratch.data(), source, sortOffset );
		OriginalRadixPassOracle( 2, size, source, scratch.data(), sortOffset );
		OriginalRadixPassOracle( 3, size, scratch.data(), source, sortOffset );
	} else {
		OriginalRadixPassOracle( 3, size, source, scratch.data(), sortOffset );
		OriginalRadixPassOracle( 2, size, scratch.data(), source, sortOffset );
		OriginalRadixPassOracle( 1, size, source, scratch.data(), sortOffset );
		OriginalRadixPassOracle( 0, size, scratch.data(), source, sortOffset );
	}
}

/* =========================================================================
 * Guarded allocation helper to verify zero out-of-bounds reads/writes
 * ========================================================================= */
constexpr size_t kGuardBytes = 64u;
constexpr unsigned char kGuardPattern = 0xA5u;

struct GuardedBuffer {
	std::vector<unsigned char> raw;
	size_t payloadBytes = 0u;

	explicit GuardedBuffer( size_t bytes )
		: raw( bytes + kGuardBytes * 2u, kGuardPattern ), payloadBytes( bytes ) {}

	unsigned char *data() { return raw.data() + kGuardBytes; }
	const unsigned char *data() const { return raw.data() + kGuardBytes; }

	void VerifyGuards() const
	{
		for ( size_t i = 0; i < kGuardBytes; ++i ) {
			TEST_CHECK( raw[i] == kGuardPattern );
			TEST_CHECK( raw[kGuardBytes + payloadBytes + i] == kGuardPattern );
		}
	}
};

/* =========================================================================
 * Deterministic distribution generators
 * ========================================================================= */
enum class KeyDist {
	RandomFull32,
	DuplicateHeavy,
	AllEqual,
	Descending,
	AlreadySorted,
	RealisticQ3SmallShaders, /* < 256 shaders -> byte 3 uniform (0) */
	RealisticWolfETLarge,    /* ~900 shaders, world + entities + fog + dlight */
	AliceSpritesInterleaved,
	SingleByte0Only,
	SingleByte1Only,
	SingleByte2Only,
	SingleByte3Only
};

static const char *DistName( KeyDist d )
{
	switch ( d ) {
	case KeyDist::RandomFull32:            return "random_u32";
	case KeyDist::DuplicateHeavy:          return "dup_heavy";
	case KeyDist::AllEqual:                return "all_equal";
	case KeyDist::Descending:              return "descending";
	case KeyDist::AlreadySorted:           return "sorted";
	case KeyDist::RealisticQ3SmallShaders: return "q3_realistic";
	case KeyDist::RealisticWolfETLarge:    return "wolfet_realistic";
	case KeyDist::AliceSpritesInterleaved: return "alice_sprites";
	case KeyDist::SingleByte0Only:         return "byte0_only";
	case KeyDist::SingleByte1Only:         return "byte1_only";
	case KeyDist::SingleByte2Only:         return "byte2_only";
	case KeyDist::SingleByte3Only:         return "byte3_only";
	}
	return "unknown";
}

static uint32_t GenerateKey( KeyDist dist, uint32_t i, uint32_t count, uint32_t &rng )
{
	switch ( dist ) {
	case KeyDist::RandomFull32:
		return NextRand( rng );
	case KeyDist::DuplicateHeavy: {
		static const uint32_t kKeys[8] = {
			0x00000000u, 0x00000001u, 0x0000FFFFu, 0x00FF00FFu,
			0x12345678u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu
		};
		return kKeys[NextRand( rng ) & 7u];
	}
	case KeyDist::AllEqual:
		return 0x0042FFE0u;
	case KeyDist::Descending:
		return count - 1u - i;
	case KeyDist::AlreadySorted:
		return i * 3u;
	case KeyDist::RealisticQ3SmallShaders: {
		uint32_t r = NextRand( rng );
		/* 85% world surfs (entity 1023), 15% entity surfs; 180 shaders (byte 3 == 0). */
		uint32_t shader = ( r % 180u ) + 4u;
		uint32_t entity = ( ( r >> 8 ) % 100u < 85u ) ? kRefEntityWorld : ( ( r >> 16 ) % 48u );
		uint32_t fog = ( ( r >> 24 ) % 16u == 0u ) ? ( ( r >> 20 ) % 4u ) : 0u;
		uint32_t dlight = ( ( r >> 28 ) & 3u ) == 0u ? 1u : 0u;
		return PackQSortKey( shader, entity, fog, dlight );
	}
	case KeyDist::RealisticWolfETLarge: {
		uint32_t r = NextRand( rng );
		/* ~900 shaders (byte 3 varies 0..3), heavy duplicates on world terrain/foliage. */
		uint32_t shader = ( ( r & 3u ) == 0u ) ? ( ( r >> 2 ) % 32u ) : ( ( r >> 2 ) % 920u );
		uint32_t entity = ( ( r >> 12 ) % 100u < 80u ) ? kRefEntityWorld : ( ( r >> 16 ) % 128u );
		uint32_t fog = ( ( r >> 24 ) % 8u == 0u ) ? ( ( r >> 20 ) % 6u ) : 0u;
		uint32_t dlight = ( ( r >> 29 ) & 1u );
		return PackQSortKey( shader, entity, fog, dlight );
	}
	case KeyDist::AliceSpritesInterleaved: {
		uint32_t r = NextRand( rng );
		/* Mix portal shaders (shader 1..2), opaque world (10..60), and Alice sprite bands (500..503). */
		uint32_t kind = r % 10u;
		if ( kind == 0u ) {
			return PackQSortKey( 1u + ( ( r >> 4 ) & 1u ), kRefEntityWorld, 0u, 0u );
		}
		if ( kind < 5u ) {
			uint32_t spriteShader = 500u + ( ( r >> 4 ) & 3u );
			uint32_t spriteEntity = ( r >> 8 ) % 256u;
			return PackQSortKey( spriteShader, spriteEntity, ( r >> 20 ) & 3u, 0u );
		}
		return PackQSortKey( 10u + ( ( r >> 4 ) % 50u ), kRefEntityWorld, 0u, 0u );
	}
	case KeyDist::SingleByte0Only:
		return 0x12345600u | ( NextRand( rng ) & 0xFFu );
	case KeyDist::SingleByte1Only:
		return 0x12340078u | ( ( NextRand( rng ) & 0xFFu ) << 8 );
	case KeyDist::SingleByte2Only:
		return 0x12005678u | ( ( NextRand( rng ) & 0xFFu ) << 16 );
	case KeyDist::SingleByte3Only:
		return 0x00345678u | ( ( NextRand( rng ) & 0xFFu ) << 24 );
	}
	return 0u;
}

static std::vector<DrawSurf12> MakeDrawSurfs12( uint32_t count, KeyDist dist, uint32_t seed )
{
	std::vector<DrawSurf12> out( count );
	uint32_t rng = seed ^ 0x9E3779B9u;
	if ( rng == 0u ) {
		rng = 1u;
	}
	for ( uint32_t i = 0; i < count; ++i ) {
		out[i].sort = GenerateKey( dist, i, count, rng );
		out[i].surfaceId = i;
		out[i].flags = ( i & 1u ) ? 0x00000001u : 0u;
	}
	return out;
}

static void VerifySortedAndStable12( const std::vector<DrawSurf12> &got, const std::vector<DrawSurf12> &expected )
{
	TEST_CHECK( got.size() == expected.size() );
	for ( size_t i = 0; i < got.size(); ++i ) {
		TEST_CHECK( got[i].sort == expected[i].sort );
		TEST_CHECK( got[i].surfaceId == expected[i].surfaceId );
		TEST_CHECK( got[i].flags == expected[i].flags );
		if ( i > 0u ) {
			TEST_CHECK( got[i - 1u].sort <= got[i].sort );
			if ( got[i - 1u].sort == got[i].sort ) {
				/* Strictly ascending original source index proves 100% stability. */
				TEST_CHECK( got[i - 1u].surfaceId < got[i].surfaceId );
			}
		}
	}
}

/* =========================================================================
 * Mock dispatchers (reversed order, forced failure per call/chunk) + Jobs_*
 * ========================================================================= */
struct MockDispatchState {
	uint32_t dispatchCalls = 0u;
	uint32_t chunksExecuted = 0u;
	int      reverseOrder = 0;
	int      failAtDispatchCall = -1; /* 0-based dispatch call index to fail; -1 = never */
	int      failAtChunk = 0;         /* 0-based chunk index inside failing dispatch call */
};

static int MockDispatchRange(
	uint32_t rangeCount,
	uint32_t rangeGrain,
	trDrawSortRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	MockDispatchState *st = static_cast<MockDispatchState *>( dispatchUser );
	TEST_CHECK( st != nullptr );
	uint32_t callIdx = st->dispatchCalls++;
	uint32_t grain = rangeGrain > 0u ? rangeGrain : 1u;
	uint32_t numSlices = ( rangeCount + grain - 1u ) / grain;

	if ( st->failAtDispatchCall >= 0 && static_cast<int>( callIdx ) == st->failAtDispatchCall &&
		st->failAtChunk == 0 ) {
		return -1;
	}

	for ( uint32_t idx = 0; idx < numSlices; ++idx ) {
		uint32_t slice = st->reverseOrder ? ( numSlices - 1u - idx ) : idx;
		uint32_t begin = slice * grain;
		uint32_t end = begin + grain;
		if ( end > rangeCount ) {
			end = rangeCount;
		}
		if ( st->failAtDispatchCall >= 0 && static_cast<int>( callIdx ) == st->failAtDispatchCall &&
			static_cast<int>( idx ) == st->failAtChunk ) {
			return -1;
		}
		int rc = callback( begin, end, context );
		if ( rc != 0 ) {
			return rc;
		}
		st->chunksExecuted++;
	}
	return 0;
}

#ifdef FNTECH3_HAVE_JOBS
struct JobsAdapterCtx {
	trDrawSortRangeCallback_t callback;
	void                     *context;
};

static jobStatus_t JobsDrawSortTrampoline( jobRangeContext_t *ctx )
{
	const JobsAdapterCtx *adapter = static_cast<const JobsAdapterCtx *>( ctx->userContext );
	if ( !adapter || !adapter->callback ) {
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	int rc = adapter->callback( ctx->begin, ctx->end, adapter->context );
	if ( rc != 0 ) {
		ctx->errorCode = rc;
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_FAILED;
	}
	return JOB_STATUS_OK;
}

static int JobsDispatchRange(
	uint32_t rangeCount,
	uint32_t rangeGrain,
	trDrawSortRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	(void)dispatchUser;
	JobsAdapterCtx adapter;
	adapter.callback = callback;
	adapter.context = context;

	jobRangeDesc_t desc;
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_RENDERER;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.count = rangeCount;
	desc.grain = rangeGrain;
	desc.fn = JobsDrawSortTrampoline;
	desc.userContext = &adapter;

	jobGroupResult_t result;
	std::memset( &result, 0, sizeof( result ) );
	jobRejectReason_t reject = JOB_REJECT_NONE;
	jobStatus_t status = Jobs_RunRangeSync( &desc, &result, &reject );
	return ( status == JOB_STATUS_OK && result.scopesValid ) ? 0 : -1;
}
#endif

/* =========================================================================
 * Test 1: Malformed inputs, overflow, aliasing, guarded bounds
 * ========================================================================= */
static void TestValidationAndGuards()
{
	DrawSurf12 smallBuf[8] = {};
	unsigned char overlapBuf[256] = {};
	trDrawSortDesc_t desc;
	std::memset( &desc, 0, sizeof( desc ) );

	/* NULL descriptor */
	TEST_CHECK( R_DrawSortExecute( nullptr, nullptr ) == TR_DRAWSORT_ERR_NULL_PTR );
	TEST_CHECK( R_DrawSortSerialReference( nullptr ) == TR_DRAWSORT_ERR_NULL_PTR );

	/* Invalid layout */
	desc.surfs = smallBuf;
	desc.count = 4u;
	desc.elemSize = 3u;
	desc.sortOffset = 0u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_INVALID_LAYOUT );

	desc.elemSize = 12u;
	desc.sortOffset = 9u; /* 9 + 4 > 12 */
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_INVALID_LAYOUT );

	/* Empty list (count == 0) is valid even with NULL surfs */
	desc.surfs = nullptr;
	desc.count = 0u;
	desc.elemSize = 12u;
	desc.sortOffset = 0u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_OK );
	TEST_CHECK( R_DrawSortSerialReference( &desc ) == TR_DRAWSORT_OK );

	/* Non-empty with NULL surfs rejected */
	desc.count = 1u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_NULL_PTR );

	/* Count * elemSize overflow */
	desc.surfs = smallBuf;
	desc.count = ( static_cast<uint32_t>( INT_MAX ) / 12u ) + 2u;
	desc.elemSize = 12u;
	desc.sortOffset = 0u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_OVERFLOW );

	/* Scratch aliasing checks */
	desc.surfs = overlapBuf;
	desc.count = 4u; /* 48 bytes */
	desc.elemSize = 12u;
	desc.sortOffset = 0u;
	desc.scratch = overlapBuf;
	desc.scratchBytes = 48u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_ALIASING );

	desc.scratch = overlapBuf + 12u;
	desc.scratchBytes = 48u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_ALIASING );

	desc.surfs = overlapBuf + 12u;
	desc.scratch = overlapBuf;
	desc.scratchBytes = 48u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_ERR_ALIASING );

	/* Adjacent non-overlapping scratch MUST succeed (both orderings) */
	desc.surfs = overlapBuf;
	desc.scratch = overlapBuf + 48u;
	desc.scratchBytes = 48u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_OK );

	desc.surfs = overlapBuf + 48u;
	desc.scratch = overlapBuf;
	desc.scratchBytes = 48u;
	TEST_CHECK( R_DrawSortExecute( &desc, nullptr ) == TR_DRAWSORT_OK );

	/* Status strings non-null */
	TEST_CHECK( std::strcmp( R_DrawSortStatusString( TR_DRAWSORT_OK ), "ok" ) == 0 );
	TEST_CHECK( R_DrawSortStatusString( TR_DRAWSORT_ERR_ALIASING ) != nullptr );
	TEST_CHECK( R_DrawSortStatusString( static_cast<trDrawSortStatus_t>( 999 ) ) != nullptr );

	/* Guarded buffer bounds test (both stack-scratch size and heap-scratch size) */
	static const uint32_t kGuardSizes[] = { 1u, 17u, 2730u, 2731u, 5000u };
	for ( uint32_t n : kGuardSizes ) {
		std::vector<DrawSurf12> input = MakeDrawSurfs12( n, KeyDist::RandomFull32, 0x1100u + n );
		std::vector<DrawSurf12> oracle = input;
		OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

		GuardedBuffer gSurfs( n * sizeof( DrawSurf12 ) );
		GuardedBuffer gScratch( n * sizeof( DrawSurf12 ) );
		std::memcpy( gSurfs.data(), input.data(), gSurfs.payloadBytes );

		trDrawSortDesc_t d;
		std::memset( &d, 0, sizeof( d ) );
		d.surfs = gSurfs.data();
		d.count = n;
		d.elemSize = sizeof( DrawSurf12 );
		d.sortOffset = offsetof( DrawSurf12, sort );
		d.scratch = gScratch.data();
		d.scratchBytes = gScratch.payloadBytes;

		trDrawSortOptions_t opts;
		MockDispatchState mock;
		std::memset( &opts, 0, sizeof( opts ) );
		mock.reverseOrder = 1;
		opts.allowParallel = 1;
		opts.minParallelSurfs = 2u;
		opts.grain = 7u;
		opts.dispatchRange = MockDispatchRange;
		opts.dispatchUser = &mock;

		TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
		gSurfs.VerifyGuards();
		gScratch.VerifyGuards();

		std::vector<DrawSurf12> got( n );
		std::memcpy( got.data(), gSurfs.data(), gSurfs.payloadBytes );
		VerifySortedAndStable12( got, oracle );
	}
}

/* =========================================================================
 * Test 2: Endian-specific pass order (Little & Big) and multiple struct layouts
 * ========================================================================= */
static void TestEndiannessAndLayouts()
{
	/* Verify explicit pass byte order tables */
	uint8_t leOrder[4] = {};
	uint8_t beOrder[4] = {};
	R_DrawSortPassByteOrder( TR_DRAWSORT_ENDIAN_LITTLE, leOrder );
	R_DrawSortPassByteOrder( TR_DRAWSORT_ENDIAN_BIG, beOrder );
	TEST_CHECK( leOrder[0] == 0u && leOrder[1] == 1u && leOrder[2] == 2u && leOrder[3] == 3u );
	TEST_CHECK( beOrder[0] == 3u && beOrder[1] == 2u && beOrder[2] == 1u && beOrder[3] == 0u );

	/* Test big-endian pass order on simulated big-endian sort keys */
	{
		const uint32_t n = 1029u;
		std::vector<DrawSurf12> input = MakeDrawSurfs12( n, KeyDist::RandomFull32, 0xBE1234u );
		for ( uint32_t i = 0; i < n; ++i ) {
			input[i].sort = ByteSwap32( input[i].sort ); /* store big-endian bytes in memory */
		}
		std::vector<DrawSurf12> oracle = input;
		OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), true );

		/* Verify oracle actually sorted the big-endian numeric values ascending */
		for ( uint32_t i = 1u; i < n; ++i ) {
			uint32_t prevVal = ByteSwap32( oracle[i - 1u].sort );
			uint32_t currVal = ByteSwap32( oracle[i].sort );
			TEST_CHECK( prevVal <= currVal );
			if ( prevVal == currVal ) {
				TEST_CHECK( oracle[i - 1u].surfaceId < oracle[i].surfaceId );
			}
		}

		for ( int disableSkip = 0; disableSkip <= 1; ++disableSkip ) {
			std::vector<DrawSurf12> got = input;
			trDrawSortDesc_t d;
			std::memset( &d, 0, sizeof( d ) );
			d.surfs = got.data();
			d.count = n;
			d.elemSize = sizeof( DrawSurf12 );
			d.sortOffset = offsetof( DrawSurf12, sort );
			d.endian = TR_DRAWSORT_ENDIAN_BIG;

			trDrawSortOptions_t opts;
			MockDispatchState mock;
			std::memset( &opts, 0, sizeof( opts ) );
			mock.reverseOrder = 1;
			opts.allowParallel = 1;
			opts.minParallelSurfs = 2u;
			opts.grain = 128u;
			opts.disablePassSkip = disableSkip;
			opts.dispatchRange = MockDispatchRange;
			opts.dispatchUser = &mock;

			TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
			TEST_CHECK( std::memcmp( got.data(), oracle.data(), n * sizeof( DrawSurf12 ) ) == 0 );
		}
	}

	/* 24-byte x64 drawSurf_t layout */
	{
		const uint32_t n = 1503u;
		std::vector<DrawSurf24> input( n );
		uint32_t rng = 0x64646464u;
		for ( uint32_t i = 0; i < n; ++i ) {
			input[i].sort = GenerateKey( KeyDist::DuplicateHeavy, i, n, rng );
			input[i].pad0 = 0xAAAAAAAAu;
			input[i].surfacePtr = 0x100000000ULL + static_cast<uint64_t>( i );
			input[i].flags = i & 3u;
			input[i].pad1 = 0x55555555u;
		}
		std::vector<DrawSurf24> oracle = input;
		OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf24, sort ), false );

		std::vector<DrawSurf24> got = input;
		trDrawSortDesc_t d;
		std::memset( &d, 0, sizeof( d ) );
		d.surfs = got.data();
		d.count = n;
		d.elemSize = sizeof( DrawSurf24 );
		d.sortOffset = offsetof( DrawSurf24, sort );

		trDrawSortOptions_t opts;
		MockDispatchState mock;
		std::memset( &opts, 0, sizeof( opts ) );
		mock.reverseOrder = 1;
		opts.allowParallel = 1;
		opts.minParallelSurfs = 2u;
		opts.grain = 97u;
		opts.dispatchRange = MockDispatchRange;
		opts.dispatchUser = &mock;

		TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
		TEST_CHECK( std::memcmp( got.data(), oracle.data(), n * sizeof( DrawSurf24 ) ) == 0 );
	}

	/* Non-zero sortOffset 20-byte struct */
	{
		const uint32_t n = 777u;
		std::vector<DrawSurfOffset20> input( n );
		uint32_t rng = 0x20202020u;
		for ( uint32_t i = 0; i < n; ++i ) {
			input[i].tagBefore = 0xDEADBEEFu ^ i;
			input[i].sort = GenerateKey( KeyDist::RealisticWolfETLarge, i, n, rng );
			input[i].origIndex = i;
			input[i].flags = i % 7u;
			input[i].tagAfter = 0xCAFEBABEu ^ ( i * 13u );
		}
		std::vector<DrawSurfOffset20> oracle = input;
		OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurfOffset20, sort ), false );

		std::vector<DrawSurfOffset20> got = input;
		trDrawSortDesc_t d;
		std::memset( &d, 0, sizeof( d ) );
		d.surfs = got.data();
		d.count = n;
		d.elemSize = sizeof( DrawSurfOffset20 );
		d.sortOffset = offsetof( DrawSurfOffset20, sort );

		trDrawSortOptions_t opts;
		MockDispatchState mock;
		std::memset( &opts, 0, sizeof( opts ) );
		mock.reverseOrder = 1;
		opts.allowParallel = 1;
		opts.minParallelSurfs = 2u;
		opts.grain = 33u;
		opts.dispatchRange = MockDispatchRange;
		opts.dispatchUser = &mock;

		TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
		TEST_CHECK( std::memcmp( got.data(), oracle.data(), n * sizeof( DrawSurfOffset20 ) ) == 0 );
	}
}

/* =========================================================================
 * Test 3: Dispatch failure fallback at EVERY pass & phase (0..7)
 * ========================================================================= */
static void TestMidPassFallbackDeterminism()
{
	const uint32_t n = 3001u; /* exercises heap scratch + multi-chunk */
	std::vector<DrawSurf12> input = MakeDrawSurfs12( n, KeyDist::RandomFull32, 0xFA11BACAu );
	std::vector<DrawSurf12> oracle = input;
	OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

	/* 4 passes * 2 phases = 8 dispatch calls (0..7). Fail at every call, both chunk 0 and mid-chunk! */
	for ( int failCall = 0; failCall < 8; ++failCall ) {
		static const int kFailChunks[] = { 0, 2 };
		for ( int failChunk : kFailChunks ) {
			std::vector<DrawSurf12> got = input;
			trDrawSortDesc_t d;
			std::memset( &d, 0, sizeof( d ) );
			d.surfs = got.data();
			d.count = n;
			d.elemSize = sizeof( DrawSurf12 );
			d.sortOffset = offsetof( DrawSurf12, sort );

			trDrawSortOptions_t opts;
			MockDispatchState mock;
			int usedParallel = -1;
			int usedFallback = -1;
			std::memset( &opts, 0, sizeof( opts ) );
			mock.reverseOrder = 1;
			mock.failAtDispatchCall = failCall;
			mock.failAtChunk = failChunk;
			opts.allowParallel = 1;
			opts.minParallelSurfs = 2u;
			opts.grain = 400u;
			opts.disablePassSkip = 1;
			opts.dispatchRange = MockDispatchRange;
			opts.dispatchUser = &mock;
			opts.outUsedParallel = &usedParallel;
			opts.outUsedFallback = &usedFallback;

			TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
			TEST_CHECK( usedParallel == 0 );
			TEST_CHECK( usedFallback == 1 );
			VerifySortedAndStable12( got, oracle );
		}
	}
}

/* =========================================================================
 * Test 4: Alice sprite sorting + recursive portal/sky view independence
 * ========================================================================= */
static void TestAliceSpritesAndNestedViews()
{
	/* Simulate Alice view containing portals, opaque world, and multiple sprite shaders.
	 * Verify radix sort places each sprite shader's particles in contiguous ascending
	 * entity/input order, ready for R_SortAliceSprites to sort farthest-first within each
	 * shader band without touching other bands. */
	const uint32_t n = 4096u;
	std::vector<DrawSurf12> input = MakeDrawSurfs12( n, KeyDist::AliceSpritesInterleaved, 0xA11CEu );
	std::vector<DrawSurf12> oracle = input;
	OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

	/* Simulate parent view + nested portal view sorting independently (no static scratch). */
	std::vector<DrawSurf12> parentSurfs = input;
	std::vector<DrawSurf12> portalSurfs = MakeDrawSurfs12( 513u, KeyDist::AliceSpritesInterleaved, 0xB07A1u );
	std::vector<DrawSurf12> portalOracle = portalSurfs;
	OriginalRadixSortOracle( portalOracle.data(), portalOracle.size(), offsetof( DrawSurf12, sort ), false );

	/* Sort parent first */
	{
		trDrawSortDesc_t d;
		std::memset( &d, 0, sizeof( d ) );
		d.surfs = parentSurfs.data();
		d.count = static_cast<uint32_t>( parentSurfs.size() );
		d.elemSize = sizeof( DrawSurf12 );
		d.sortOffset = offsetof( DrawSurf12, sort );

		trDrawSortOptions_t opts;
		MockDispatchState mock;
		std::memset( &opts, 0, sizeof( opts ) );
		mock.reverseOrder = 1;
		opts.allowParallel = 1;
		opts.minParallelSurfs = 2u;
		opts.grain = 256u;
		opts.dispatchRange = MockDispatchRange;
		opts.dispatchUser = &mock;

		TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
	}

	/* Sort portal child view afterwards */
	{
		trDrawSortDesc_t d;
		std::memset( &d, 0, sizeof( d ) );
		d.surfs = portalSurfs.data();
		d.count = static_cast<uint32_t>( portalSurfs.size() );
		d.elemSize = sizeof( DrawSurf12 );
		d.sortOffset = offsetof( DrawSurf12, sort );

		trDrawSortOptions_t opts;
		MockDispatchState mock;
		std::memset( &opts, 0, sizeof( opts ) );
		mock.reverseOrder = 1;
		opts.allowParallel = 1;
		opts.minParallelSurfs = 2u;
		opts.grain = 64u;
		opts.dispatchRange = MockDispatchRange;
		opts.dispatchUser = &mock;

		TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
	}

	VerifySortedAndStable12( parentSurfs, oracle );
	VerifySortedAndStable12( portalSurfs, portalOracle );

	/* Verify portals (shader 1..2) come strictly before opaque (10..59) and Alice sprites (500..503). */
	uint32_t prevShader = 0u;
	for ( const DrawSurf12 &s : parentSurfs ) {
		uint32_t shader = s.sort >> kQSortShaderShift;
		TEST_CHECK( shader >= prevShader );
		prevShader = shader;
	}
}

/* =========================================================================
 * Test 5: Exhaustive parity matrix across distributions, sizes (0..MAX_DRAWSURFS),
 *         grains, and real Jobs_* pool worker counts (0, 1, 2, 4, 8, 16)
 * ========================================================================= */
static void TestFullParityMatrix()
{
	static const KeyDist kAllDists[] = {
		KeyDist::RandomFull32,
		KeyDist::DuplicateHeavy,
		KeyDist::AllEqual,
		KeyDist::Descending,
		KeyDist::AlreadySorted,
		KeyDist::RealisticQ3SmallShaders,
		KeyDist::RealisticWolfETLarge,
		KeyDist::AliceSpritesInterleaved,
		KeyDist::SingleByte0Only,
		KeyDist::SingleByte1Only,
		KeyDist::SingleByte2Only,
		KeyDist::SingleByte3Only,
	};
	static const uint32_t kSerialSizes[] = { 0u, 1u, 2u, 3u, 7u, 17u, 255u, 256u, 257u, 1023u, 2731u, 4099u };

	/* 1. Serial reference, serial execute, and reversed mock dispatch across all distributions & sizes */
	for ( KeyDist dist : kAllDists ) {
		for ( uint32_t n : kSerialSizes ) {
			std::vector<DrawSurf12> input = MakeDrawSurfs12( n, dist, 0x3000u + n );
			std::vector<DrawSurf12> oracle = input;
			OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

			/* Serial reference */
			{
				std::vector<DrawSurf12> ref = input;
				trDrawSortDesc_t d;
				std::memset( &d, 0, sizeof( d ) );
				d.surfs = ref.data();
				d.count = n;
				d.elemSize = sizeof( DrawSurf12 );
				d.sortOffset = offsetof( DrawSurf12, sort );
				TEST_CHECK( R_DrawSortSerialReference( &d ) == TR_DRAWSORT_OK );
				VerifySortedAndStable12( ref, oracle );
			}

			/* Execute serial (pass skip on & off) */
			for ( int disableSkip = 0; disableSkip <= 1; ++disableSkip ) {
				std::vector<DrawSurf12> got = input;
				trDrawSortDesc_t d;
				std::memset( &d, 0, sizeof( d ) );
				d.surfs = got.data();
				d.count = n;
				d.elemSize = sizeof( DrawSurf12 );
				d.sortOffset = offsetof( DrawSurf12, sort );

				trDrawSortOptions_t opts;
				std::memset( &opts, 0, sizeof( opts ) );
				opts.disablePassSkip = disableSkip;
				TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
				VerifySortedAndStable12( got, oracle );
			}

			/* Reversed mock parallel dispatch */
			if ( n >= 2u ) {
				static const uint32_t kGrains[] = { 0u, 1u, 3u, 64u, 1024u };
				for ( uint32_t grain : kGrains ) {
					std::vector<DrawSurf12> got = input;
					trDrawSortDesc_t d;
					std::memset( &d, 0, sizeof( d ) );
					d.surfs = got.data();
					d.count = n;
					d.elemSize = sizeof( DrawSurf12 );
					d.sortOffset = offsetof( DrawSurf12, sort );

					trDrawSortOptions_t opts;
					MockDispatchState mock;
					std::memset( &opts, 0, sizeof( opts ) );
					mock.reverseOrder = 1;
					opts.allowParallel = 1;
					opts.minParallelSurfs = 2u;
					opts.grain = grain;
					opts.dispatchRange = MockDispatchRange;
					opts.dispatchUser = &mock;
					TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
					VerifySortedAndStable12( got, oracle );
				}
			}
		}
	}

#ifdef FNTECH3_HAVE_JOBS
	/* 2. Real Jobs_* multi-threaded pool parity across 0, 1, 2, 4, 8, 16 workers */
	static const uint32_t kWorkerCounts[] = { 0u, 1u, 2u, 4u, 8u, 16u };
	static const uint32_t kMtSizes[] = { 0u, 1u, 3u, 257u, 4099u, 16384u };
	static const uint32_t kMtGrains[] = { 0u, 64u, 512u, 4096u };
	static const KeyDist kMtDists[] = {
		KeyDist::RandomFull32,
		KeyDist::DuplicateHeavy,
		KeyDist::AllEqual,
		KeyDist::Descending,
		KeyDist::RealisticWolfETLarge,
		KeyDist::AliceSpritesInterleaved,
		KeyDist::SingleByte2Only,
	};

	for ( uint32_t w : kWorkerCounts ) {
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = static_cast<int32_t>( w );
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
		TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

		for ( KeyDist dist : kMtDists ) {
			for ( uint32_t n : kMtSizes ) {
				std::vector<DrawSurf12> input = MakeDrawSurfs12( n, dist, 0x7000u + n + w * 31u );
				std::vector<DrawSurf12> oracle = input;
				OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

				for ( uint32_t grain : kMtGrains ) {
					std::vector<DrawSurf12> got = input;
					trDrawSortDesc_t d;
					std::memset( &d, 0, sizeof( d ) );
					d.surfs = got.data();
					d.count = n;
					d.elemSize = sizeof( DrawSurf12 );
					d.sortOffset = offsetof( DrawSurf12, sort );

					trDrawSortOptions_t opts;
					int usedParallel = 0;
					int usedFallback = 0;
					std::memset( &opts, 0, sizeof( opts ) );
					opts.allowParallel = 1;
					opts.minParallelSurfs = 2u;
					opts.grain = grain;
					opts.workerCount = w;
					opts.dispatchRange = JobsDispatchRange;
					opts.outUsedParallel = &usedParallel;
					opts.outUsedFallback = &usedFallback;

					TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
					TEST_CHECK( usedFallback == 0 );
					VerifySortedAndStable12( got, oracle );
				}
			}
		}

		/* Full MAX_DRAWSURFS (131,072) stress & exact stability check at every worker count */
		for ( KeyDist maxDist : { KeyDist::RandomFull32, KeyDist::DuplicateHeavy, KeyDist::RealisticWolfETLarge } ) {
			std::vector<DrawSurf12> input = MakeDrawSurfs12( kMaxDrawSurfs, maxDist, 0x90000u + w );
			std::vector<DrawSurf12> oracle = input;
			OriginalRadixSortOracle( oracle.data(), oracle.size(), offsetof( DrawSurf12, sort ), false );

			std::vector<DrawSurf12> got = input;
			trDrawSortDesc_t d;
			std::memset( &d, 0, sizeof( d ) );
			d.surfs = got.data();
			d.count = kMaxDrawSurfs;
			d.elemSize = sizeof( DrawSurf12 );
			d.sortOffset = offsetof( DrawSurf12, sort );

			trDrawSortOptions_t opts;
			int usedParallel = 0;
			int usedFallback = 0;
			uint32_t barriers = 0u;
			std::memset( &opts, 0, sizeof( opts ) );
			opts.allowParallel = 1;
			opts.minParallelSurfs = 2u;
			opts.grain = 0u;
			opts.workerCount = w;
			opts.dispatchRange = JobsDispatchRange;
			opts.outUsedParallel = &usedParallel;
			opts.outUsedFallback = &usedFallback;
			opts.outBarriersExecuted = &barriers;

			TEST_CHECK( R_DrawSortExecute( &d, &opts ) == TR_DRAWSORT_OK );
			TEST_CHECK( usedFallback == 0 );
			TEST_CHECK( usedParallel == 1 );
			TEST_CHECK( barriers >= 2u && barriers <= 8u );
			VerifySortedAndStable12( got, oracle );
		}

		Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
		Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
		Jobs_Shutdown();
	}
#endif
}

/* =========================================================================
 * Test 6: Diagnostic statistics & JSON formatting
 * ========================================================================= */
static void TestStats()
{
	trDrawSortStats_t stats;
	char textBuf[1024];
	char jsonBuf[1024];

	R_DrawSortStatsReset( &stats );
	TEST_CHECK( stats.totalCalls == 0u );

	R_DrawSortStatsRecord( &stats, 128u, 0, 0, 3u, 0u, 8u );
	R_DrawSortStatsRecord( &stats, 800u, 0, 0, 3u, 0u, 22u );
	R_DrawSortStatsRecord( &stats, 3000u, 0, 0, 4u, 0u, 65u );
	R_DrawSortStatsRecord( &stats, 12000u, 0, 1, 4u, 2u, 240u );
	R_DrawSortStatsRecord( &stats, 40000u, 1, 0, 4u, 8u, 520u );
	R_DrawSortStatsRecord( &stats, 131072u, 1, 0, 3u, 6u, 1100u );

	TEST_CHECK( stats.totalCalls == 6u );
	TEST_CHECK( stats.parallelCalls == 2u );
	TEST_CHECK( stats.serialCalls == 4u );
	TEST_CHECK( stats.fallbackCalls == 1u );
	TEST_CHECK( stats.minSurfs == 128u );
	TEST_CHECK( stats.maxSurfs == 131072u );
	TEST_CHECK( stats.passesExecuted == 21u );
	TEST_CHECK( stats.passesSkipped == 3u );
	TEST_CHECK( stats.barriersExecuted == 16u );
	TEST_CHECK( stats.totalTimeUs == 1955u );
	TEST_CHECK( stats.parallelTimeUs == 1620u );
	TEST_CHECK( stats.serialTimeUs == 335u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_LE_256] == 1u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_LE_1024] == 1u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_LE_4096] == 1u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_LE_16384] == 1u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_LE_65536] == 1u );
	TEST_CHECK( stats.buckets[TR_DRAWSORT_BUCKET_GT_65536] == 1u );

	R_DrawSortStatsFormatText( &stats, "vk", textBuf, sizeof( textBuf ) );
	R_DrawSortStatsFormatJson( &stats, "vk", jsonBuf, sizeof( jsonBuf ) );
	TEST_CHECK( std::strstr( textBuf, "DrawSort stats (vk)" ) != nullptr );
	TEST_CHECK( std::strstr( jsonBuf, "\"backend\":\"vk\"" ) != nullptr );
	TEST_CHECK( std::strstr( jsonBuf, "\"barriers_executed\":16" ) != nullptr );
}

/* =========================================================================
 * Crossover & Barrier-Cost Microbenchmark (--bench / --bench-json)
 * ========================================================================= */
#ifdef FNTECH3_HAVE_JOBS
static int EmptyBarrierCallback( uint32_t begin, uint32_t end, void *context )
{
	(void)begin;
	(void)end;
	(void)context;
	return 0;
}

static double MeasureBarrierFloorUs( uint32_t workers, uint32_t numBarriers, uint32_t chunks, int iters )
{
	if ( workers == 0u ) {
		return 0.0;
	}
	std::vector<double> samples( static_cast<size_t>( iters ) );
	/* Warmup */
	for ( int w = 0; w < 5; ++w ) {
		for ( uint32_t b = 0; b < numBarriers; ++b ) {
			TEST_CHECK( JobsDispatchRange( chunks, 1u, EmptyBarrierCallback, nullptr, nullptr ) == 0 );
		}
	}
	for ( int i = 0; i < iters; ++i ) {
		uint64_t t0 = Jobs_MonotonicTimeNs();
		for ( uint32_t b = 0; b < numBarriers; ++b ) {
			TEST_CHECK( JobsDispatchRange( chunks, 1u, EmptyBarrierCallback, nullptr, nullptr ) == 0 );
		}
		uint64_t t1 = Jobs_MonotonicTimeNs();
		samples[static_cast<size_t>( i )] = static_cast<double>( t1 - t0 ) / 1000.0;
	}
	std::sort( samples.begin(), samples.end() );
	return samples[samples.size() / 2u];
}

static double RunSortSamplesUs(
	const std::vector<DrawSurf12> &templateInput,
	const trDrawSortOptions_t &opts,
	int iters,
	double *outP95Us,
	uint32_t *outPasses,
	uint32_t *outBarriers )
{
	std::vector<DrawSurf12> work( templateInput.size() );
	std::vector<DrawSurf12> scratch( templateInput.size() );
	std::vector<double> samples( static_cast<size_t>( iters ) );

	trDrawSortDesc_t desc;
	std::memset( &desc, 0, sizeof( desc ) );
	desc.surfs = work.data();
	desc.count = static_cast<uint32_t>( work.size() );
	desc.elemSize = sizeof( DrawSurf12 );
	desc.sortOffset = offsetof( DrawSurf12, sort );
	desc.scratch = scratch.data();
	desc.scratchBytes = scratch.size() * sizeof( DrawSurf12 );

	uint32_t passes = 0u;
	uint32_t barriers = 0u;
	trDrawSortOptions_t localOpts = opts;
	localOpts.outPassesExecuted = &passes;
	localOpts.outBarriersExecuted = &barriers;

	/* Warmup */
	for ( int w = 0; w < 3; ++w ) {
		std::memcpy( work.data(), templateInput.data(), work.size() * sizeof( DrawSurf12 ) );
		TEST_CHECK( R_DrawSortExecute( &desc, &localOpts ) == TR_DRAWSORT_OK );
	}

	for ( int i = 0; i < iters; ++i ) {
		std::memcpy( work.data(), templateInput.data(), work.size() * sizeof( DrawSurf12 ) );
		uint64_t t0 = Jobs_MonotonicTimeNs();
		trDrawSortStatus_t status = R_DrawSortExecute( &desc, &localOpts );
		uint64_t t1 = Jobs_MonotonicTimeNs();
		TEST_CHECK( status == TR_DRAWSORT_OK );
		samples[static_cast<size_t>( i )] = static_cast<double>( t1 - t0 ) / 1000.0;
	}

	std::sort( samples.begin(), samples.end() );
	if ( outP95Us ) {
		size_t idx95 = static_cast<size_t>( static_cast<double>( samples.size() - 1u ) * 0.95 );
		*outP95Us = samples[idx95];
	}
	if ( outPasses ) {
		*outPasses = passes;
	}
	if ( outBarriers ) {
		*outBarriers = barriers;
	}
	return samples[samples.size() / 2u];
}
#endif

static void RunBenchmark( int emitJson )
{
#ifndef FNTECH3_HAVE_JOBS
	if ( emitJson ) {
		std::printf( "{\"error\":\"built without FNTECH3_HAVE_JOBS\"}\n" );
	} else {
		std::printf( "Benchmark requires FNTECH3_HAVE_JOBS.\n" );
	}
#else
	struct BenchSize {
		uint32_t count;
		int      iters;
	};
	static const BenchSize kBenchSizes[] = {
		{     64u, 200 },
		{    128u, 200 },
		{    256u, 180 },
		{    512u, 160 },
		{   1024u, 140 },
		{   2048u, 120 },
		{   4096u,  90 },
		{   8192u,  60 },
		{  16384u,  40 },
		{  32768u,  25 },
		{  65536u,  17 },
		{ 131072u,  11 },
	};
	static const uint32_t kWorkers[] = { 0u, 1u, 2u, 4u, 8u, 16u };
	const size_t numWorkers = sizeof( kWorkers ) / sizeof( kWorkers[0] );
	const uint32_t detectedCpus = Jobs_DetectAvailableCpus();

	struct ModeSpec {
		const char *name;
		KeyDist     dist;
		int         disablePassSkip;
	};
	static const ModeSpec kModes[] = {
		{ "full_4pass_random", KeyDist::RandomFull32, 1 },
		{ "realistic_q3",      KeyDist::RealisticQ3SmallShaders, 0 },
	};

	if ( emitJson ) {
		std::printf( "{\n" );
		std::printf( "  \"detected_cpus\": %u,\n", detectedCpus );
		std::printf( "  \"elem_size_bytes\": %u,\n", static_cast<unsigned>( sizeof( DrawSurf12 ) ) );
		std::printf( "  \"worker_counts\": [0, 1, 2, 4, 8, 16],\n" );
		std::printf( "  \"barrier_floor_us\": [\n" );
	} else {
		std::printf( "DrawSort parallel radix crossover & barrier benchmark (detected CPUs=%u, elem=%u B)\n\n",
			detectedCpus, static_cast<unsigned>( sizeof( DrawSurf12 ) ) );
		std::printf( "Barrier floor (empty Jobs_RunRangeSync wake+join, 1 chunk/participant):\n" );
		std::printf( "%-8s %12s %12s %12s\n", "workers", "1_barrier_us", "6_barriers_us", "8_barriers_us" );
	}

	for ( size_t wi = 1u; wi < numWorkers; ++wi ) {
		uint32_t w = kWorkers[wi];
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = static_cast<int32_t>( w );
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
		TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

		uint32_t chunks = w + 1u;
		double b1 = MeasureBarrierFloorUs( w, 1u, chunks, 100 );
		double b6 = MeasureBarrierFloorUs( w, 6u, chunks, 60 );
		double b8 = MeasureBarrierFloorUs( w, 8u, chunks, 60 );

		Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
		Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
		Jobs_Shutdown();

		if ( emitJson ) {
			std::printf( "    {\"workers\": %u, \"chunks\": %u, \"barriers_1_us\": %.2f, \"barriers_6_us\": %.2f, \"barriers_8_us\": %.2f}%s\n",
				w, chunks, b1, b6, b8, ( wi + 1u < numWorkers ) ? "," : "" );
		} else {
			std::printf( "%-8u %12.2f %12.2f %12.2f\n", w, b1, b6, b8 );
		}
	}

	if ( emitJson ) {
		std::printf( "  ],\n" );
		std::printf( "  \"sweeps\": [\n" );
	} else {
		std::printf( "\n" );
	}

	for ( size_t mi = 0u; mi < sizeof( kModes ) / sizeof( kModes[0] ); ++mi ) {
		const ModeSpec &mode = kModes[mi];
		uint32_t crossover[6] = {};

		if ( emitJson ) {
			std::printf( "    {\"mode\": \"%s\", \"dist\": \"%s\", \"disable_pass_skip\": %d, \"sizes\": [\n",
				mode.name, DistName( mode.dist ), mode.disablePassSkip );
		} else {
			std::printf( "Mode: %s (dist=%s, disablePassSkip=%d)\n",
				mode.name, DistName( mode.dist ), mode.disablePassSkip );
			std::printf( "%-8s %9s %9s", "surfs", "serial_us", "passes" );
			for ( size_t wi = 1u; wi < numWorkers; ++wi ) {
				std::printf( " %8uw_us %6ux", kWorkers[wi], kWorkers[wi] );
			}
			std::printf( "\n" );
		}

		const size_t numSizes = sizeof( kBenchSizes ) / sizeof( kBenchSizes[0] );
		for ( size_t si = 0u; si < numSizes; ++si ) {
			const BenchSize &bs = kBenchSizes[si];
			std::vector<DrawSurf12> input = MakeDrawSurfs12( bs.count, mode.dist, 0x50000u + static_cast<uint32_t>( si ) * 17u );
			double medians[6] = {};
			double p95s[6] = {};
			uint32_t passes[6] = {};
			uint32_t barriers[6] = {};

			for ( size_t wi = 0u; wi < numWorkers; ++wi ) {
				uint32_t w = kWorkers[wi];
				jobConfig_t cfg;
				Jobs_DefaultConfig( &cfg );
				cfg.requestedWorkers = static_cast<int32_t>( w );
				cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
				TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
				Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

				trDrawSortOptions_t opts;
				std::memset( &opts, 0, sizeof( opts ) );
				opts.allowParallel = ( w > 0u ) ? 1 : 0;
				opts.minParallelSurfs = 0u; /* force parallel dispatch to measure true crossover */
				opts.grain = 0u;
				opts.workerCount = w;
				opts.disablePassSkip = mode.disablePassSkip;
				opts.dispatchRange = ( w > 0u ) ? JobsDispatchRange : nullptr;

				medians[wi] = RunSortSamplesUs( input, opts, bs.iters, &p95s[wi], &passes[wi], &barriers[wi] );

				Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
				Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
				Jobs_Shutdown();

				if ( wi > 0u && crossover[wi] == 0u && medians[wi] < medians[0] ) {
					crossover[wi] = bs.count;
				}
			}

			if ( emitJson ) {
				std::printf( "      {\"surfs\": %u, \"iters\": %d, \"results\": [", bs.count, bs.iters );
				for ( size_t wi = 0u; wi < numWorkers; ++wi ) {
					double speedup = medians[wi] > 0.0 ? ( medians[0] / medians[wi] ) : 0.0;
					std::printf( "%s{\"workers\": %u, \"median_us\": %.2f, \"p95_us\": %.2f, \"speedup\": %.3f, \"passes\": %u, \"barriers\": %u}",
						wi ? ", " : "", kWorkers[wi], medians[wi], p95s[wi], speedup, passes[wi], barriers[wi] );
				}
				std::printf( "]}%s\n", ( si + 1u < numSizes ) ? "," : "" );
			} else {
				std::printf( "%-8u %9.2f %9u", bs.count, medians[0], passes[0] );
				for ( size_t wi = 1u; wi < numWorkers; ++wi ) {
					double speedup = medians[wi] > 0.0 ? ( medians[0] / medians[wi] ) : 0.0;
					std::printf( " %10.2f %6.2fx", medians[wi], speedup );
				}
				std::printf( "\n" );
			}
		}

		if ( emitJson ) {
			std::printf( "    ], \"crossover_surfs\": {\"w1\": %u, \"w2\": %u, \"w4\": %u, \"w8\": %u, \"w16\": %u}}%s\n",
				crossover[1], crossover[2], crossover[3], crossover[4], crossover[5],
				( mi + 1u < sizeof( kModes ) / sizeof( kModes[0] ) ) ? "," : "" );
		} else {
			std::printf( "Crossover (first parallel < serial): 1w=%u, 2w=%u, 4w=%u, 8w=%u, 16w=%u\n\n",
				crossover[1], crossover[2], crossover[3], crossover[4], crossover[5] );
		}
	}

	/* Grain sweep with 4 workers at key large sizes */
	if ( emitJson ) {
		std::printf( "  ],\n" );
		std::printf( "  \"grain_sweep_4w\": [\n" );
	} else {
		std::printf( "Grain sweep (4 workers vs serial, full 4-pass random):\n" );
		std::printf( "%-8s %10s %10s %10s %10s %8s\n", "surfs", "serial_us", "grain", "median_us", "p95_us", "speedup" );
	}

	{
		static const BenchSize kGrainSizes[] = {
			{  16384u, 35 },
			{  32768u, 25 },
			{  65536u, 17 },
			{ 131072u, 11 },
		};
		static const uint32_t kGrains[] = { 0u, 1024u, 2048u, 4096u, 8192u, 16384u };
		jobConfig_t cfg;
		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
		TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

		const size_t numGS = sizeof( kGrainSizes ) / sizeof( kGrainSizes[0] );
		const size_t numG = sizeof( kGrains ) / sizeof( kGrains[0] );
		for ( size_t gs = 0u; gs < numGS; ++gs ) {
			const BenchSize &bs = kGrainSizes[gs];
			std::vector<DrawSurf12> input = MakeDrawSurfs12( bs.count, KeyDist::RandomFull32, 0x77000u + static_cast<uint32_t>( gs ) );
			trDrawSortOptions_t serialOpts;
			std::memset( &serialOpts, 0, sizeof( serialOpts ) );
			serialOpts.disablePassSkip = 1;
			double serialP95 = 0.0;
			double serialMed = RunSortSamplesUs( input, serialOpts, bs.iters, &serialP95, nullptr, nullptr );

			if ( emitJson ) {
				std::printf( "    {\"surfs\": %u, \"serial_median_us\": %.2f, \"grains\": [", bs.count, serialMed );
			}

			for ( size_t gi = 0u; gi < numG; ++gi ) {
				uint32_t reqGrain = kGrains[gi];
				uint32_t effChunks = 0u;
				uint32_t effGrain = R_DrawSortChooseChunkPlan( bs.count, reqGrain, 4u, &effChunks );
				trDrawSortOptions_t opts;
				std::memset( &opts, 0, sizeof( opts ) );
				opts.allowParallel = 1;
				opts.minParallelSurfs = 0u;
				opts.grain = reqGrain;
				opts.workerCount = 4u;
				opts.disablePassSkip = 1;
				opts.dispatchRange = JobsDispatchRange;
				double p95 = 0.0;
				double med = RunSortSamplesUs( input, opts, bs.iters, &p95, nullptr, nullptr );
				double speedup = med > 0.0 ? ( serialMed / med ) : 0.0;

				if ( emitJson ) {
					std::printf( "%s{\"grain\": %u, \"effective_grain\": %u, \"chunks\": %u, \"median_us\": %.2f, \"p95_us\": %.2f, \"speedup\": %.3f}",
						gi ? ", " : "", reqGrain, effGrain, effChunks, med, p95, speedup );
				} else {
					char gbuf[24];
					if ( reqGrain == 0u ) {
						std::snprintf( gbuf, sizeof( gbuf ), "auto(%u)", effGrain );
					} else {
						std::snprintf( gbuf, sizeof( gbuf ), "%u", reqGrain );
					}
					std::printf( "%-8u %10.2f %10s %10.2f %10.2f %7.2fx\n",
						bs.count, serialMed, gbuf, med, p95, speedup );
				}
			}

			if ( emitJson ) {
				std::printf( "]}%s\n", ( gs + 1u < numGS ) ? "," : "" );
			}
		}

		Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
		Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
		Jobs_Shutdown();

		if ( emitJson ) {
			std::printf( "  ]\n}\n" );
		}
	}
#endif
}

} // namespace

int main( int argc, char **argv )
{
	int runBench = 0;
	int emitJson = 0;
	for ( int i = 1; i < argc; ++i ) {
		if ( std::strcmp( argv[i], "--bench" ) == 0 ) {
			runBench = 1;
		} else if ( std::strcmp( argv[i], "--bench-json" ) == 0 ) {
			runBench = 1;
			emitJson = 1;
		}
	}

	if ( runBench ) {
		RunBenchmark( emitJson );
		return 0;
	}

	TestValidationAndGuards();
	TestEndiannessAndLayouts();
	TestMidPassFallbackDeterminism();
	TestAliceSpritesAndNestedViews();
	TestFullParityMatrix();
	TestStats();

	std::printf( "All DrawSort validation, endianness, layout, fallback, Alice-sprite, stats, and 0..16w MAX_DRAWSURFS parity tests passed.\n" );
	return 0;
}
