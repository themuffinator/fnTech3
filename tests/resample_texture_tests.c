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
 * Comprehensive correctness, adversarial-input, byte-for-byte parity, and
 * crossover benchmark suite for the extracted renderer-common ResampleTexture
 * kernel (code/renderercommon/tr_image_resample.c).
 *
 * Modes:
 *   (default)       Run full unit + parity + malformed-input test suite.
 *   --bench         Run dispatch-cost vs pixel-count sweep (16x16..4096x4096)
 *                   across 0/1/2/4/max workers and grains; print human table.
 *   --bench-json    Same sweep, emit machine-readable JSON to stdout.
 */

#include "../code/renderercommon/tr_image_resample.h"

#ifdef FNTECH3_HAVE_JOBS
#include "../code/qcommon/jobs.h"
#endif

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CHECK( cond ) do { \
	if ( !( cond ) ) { \
		fprintf( stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond ); \
		exit( 1 ); \
	} \
} while ( 0 )

#define TEST_ARRAY_LEN( arr ) ( sizeof( arr ) / sizeof( ( arr )[0] ) )

#ifdef FNTECH3_HAVE_JOBS
static uint64_t TestNowNs( void )
{
	return Jobs_MonotonicTimeNs();
}
#endif

/* =========================================================================
 * Verbatim independent oracle matching the pre-extraction GLx & Vulkan
 * ResampleTexture loops (code/renderer/tr_image.c & code/renderervk/tr_image.c).
 * Kept completely independent of tr_image_resample.c so any subtle divergence
 * in quarter-pixel math, fixed-point stepping, or channel shifting is caught.
 * ========================================================================= */
static void OriginalResampleTextureOracle(
	const unsigned char *inBytes,
	int inwidth,
	int inheight,
	unsigned char *outBytes,
	int outwidth,
	int outheight )
{
	int i, j;
	const unsigned *in = (const unsigned *)inBytes;
	unsigned *out = (unsigned *)outBytes;
	const unsigned *inrow, *inrow2;
	unsigned frac, fracstep;
	unsigned *p1 = (unsigned *)malloc( (size_t)outwidth * sizeof( unsigned ) );
	unsigned *p2 = (unsigned *)malloc( (size_t)outwidth * sizeof( unsigned ) );
	const unsigned char *pix1, *pix2, *pix3, *pix4;

	TEST_CHECK( p1 != NULL && p2 != NULL );

	fracstep = (unsigned)( ( (uint64_t)(unsigned)inwidth * 0x10000u ) / (unsigned)outwidth );

	frac = fracstep >> 2;
	for ( i = 0; i < outwidth; i++ ) {
		p1[i] = 4u * ( frac >> 16 );
		frac += fracstep;
	}
	frac = 3u * ( fracstep >> 2 );
	for ( i = 0; i < outwidth; i++ ) {
		p2[i] = 4u * ( frac >> 16 );
		frac += fracstep;
	}

	for ( i = 0; i < outheight; i++, out += outwidth ) {
		inrow = in + (size_t)inwidth * (size_t)(int)( ( i + 0.25 ) * inheight / outheight );
		inrow2 = in + (size_t)inwidth * (size_t)(int)( ( i + 0.75 ) * inheight / outheight );
		for ( j = 0; j < outwidth; j++ ) {
			pix1 = (const unsigned char *)inrow + p1[j];
			pix2 = (const unsigned char *)inrow + p2[j];
			pix3 = (const unsigned char *)inrow2 + p1[j];
			pix4 = (const unsigned char *)inrow2 + p2[j];
			( (unsigned char *)( out + j ) )[0] = (unsigned char)( ( pix1[0] + pix2[0] + pix3[0] + pix4[0] ) >> 2 );
			( (unsigned char *)( out + j ) )[1] = (unsigned char)( ( pix1[1] + pix2[1] + pix3[1] + pix4[1] ) >> 2 );
			( (unsigned char *)( out + j ) )[2] = (unsigned char)( ( pix1[2] + pix2[2] + pix3[2] + pix4[2] ) >> 2 );
			( (unsigned char *)( out + j ) )[3] = (unsigned char)( ( pix1[3] + pix2[3] + pix3[3] + pix4[3] ) >> 2 );
		}
	}

	free( p1 );
	free( p2 );
}

/* Deterministic pseudo-random RGBA pixel pattern covering all 4 channels and
 * boundary values (0, 1, 127, 128, 254, 255) to maximize rounding sensitivity. */
static void FillDeterministicPixels( unsigned char *buf, size_t bytes, uint32_t seed )
{
	uint32_t x = seed ^ 0x9E3779B9u;
	size_t i;
	for ( i = 0; i < bytes; ++i ) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		if ( ( i & 63u ) == 0u ) {
			static const unsigned char corners[6] = { 0u, 1u, 127u, 128u, 254u, 255u };
			buf[i] = corners[( i >> 6 ) % 6u];
		} else {
			buf[i] = (unsigned char)( x & 0xFFu );
		}
	}
}

/* =========================================================================
 * Guarded allocation helper to verify zero out-of-bounds reads/writes
 * ========================================================================= */
#define GUARD_BYTES 64u
#define GUARD_PATTERN 0xA5u

typedef struct {
	unsigned char *raw;
	unsigned char *data;
	size_t         size;
} guardedBuf_t;

static guardedBuf_t GuardedAlloc( size_t size )
{
	guardedBuf_t g;
	g.raw = (unsigned char *)malloc( size + GUARD_BYTES * 2u );
	TEST_CHECK( g.raw != NULL );
	memset( g.raw, GUARD_PATTERN, GUARD_BYTES );
	memset( g.raw + GUARD_BYTES + size, GUARD_PATTERN, GUARD_BYTES );
	g.data = g.raw + GUARD_BYTES;
	g.size = size;
	return g;
}

static void GuardedVerifyAndFree( guardedBuf_t *g )
{
	size_t i;
	for ( i = 0; i < GUARD_BYTES; ++i ) {
		TEST_CHECK( g->raw[i] == GUARD_PATTERN );
		TEST_CHECK( g->raw[GUARD_BYTES + g->size + i] == GUARD_PATTERN );
	}
	free( g->raw );
	g->raw = NULL;
	g->data = NULL;
	g->size = 0;
}

/* =========================================================================
 * Mock dispatchers (reversed order, forced failure) + real Jobs_* adapter
 * ========================================================================= */
typedef struct {
	uint32_t chunksExecuted;
	int      reverseOrder;
	int      failAtChunk; /* -1 = never fail */
} mockDispatchState_t;

static int MockDispatchRange(
	uint32_t rowCount,
	uint32_t rowGrain,
	trResampleRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	mockDispatchState_t *st = (mockDispatchState_t *)dispatchUser;
	uint32_t grain = rowGrain > 0u ? rowGrain : 1u;
	uint32_t chunkCount = ( rowCount + grain - 1u ) / grain;
	uint32_t idx;

	TEST_CHECK( st != NULL );
	st->chunksExecuted = 0;

	if ( st->failAtChunk == 0 ) {
		return -1;
	}

	for ( idx = 0; idx < chunkCount; ++idx ) {
		uint32_t chunk = st->reverseOrder ? ( chunkCount - 1u - idx ) : idx;
		uint32_t begin = chunk * grain;
		uint32_t end = begin + grain;
		int rc;
		if ( end > rowCount ) {
			end = rowCount;
		}
		if ( st->failAtChunk >= 0 && (int)idx == st->failAtChunk ) {
			return -1;
		}
		rc = callback( begin, end, context );
		if ( rc != 0 ) {
			return rc;
		}
		st->chunksExecuted++;
	}
	return 0;
}

#ifdef FNTECH3_HAVE_JOBS
typedef struct {
	trResampleRangeCallback_t callback;
	void                     *context;
} jobsAdapterCtx_t;

static jobStatus_t JobsResampleTrampoline( jobRangeContext_t *ctx )
{
	const jobsAdapterCtx_t *adapter = (const jobsAdapterCtx_t *)ctx->userContext;
	int rc;
	if ( !adapter || !adapter->callback ) {
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	rc = adapter->callback( ctx->begin, ctx->end, adapter->context );
	if ( rc != 0 ) {
		ctx->errorCode = rc;
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_FAILED;
	}
	return JOB_STATUS_OK;
}

static int JobsDispatchRange(
	uint32_t rowCount,
	uint32_t rowGrain,
	trResampleRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	jobsAdapterCtx_t adapter;
	jobRangeDesc_t desc;
	jobGroupResult_t result;
	jobRejectReason_t reject = JOB_REJECT_NONE;
	jobStatus_t status;
	(void)dispatchUser;

	adapter.callback = callback;
	adapter.context = context;

	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_RENDERER;
	desc.priority = JOB_PRIORITY_LOAD;
	desc.count = rowCount;
	desc.grain = rowGrain;
	desc.fn = JobsResampleTrampoline;
	desc.userContext = &adapter;

	memset( &result, 0, sizeof( result ) );
	status = Jobs_RunRangeSync( &desc, &result, &reject );
	return ( status == JOB_STATUS_OK && result.scopesValid ) ? 0 : -1;
}
#endif /* FNTECH3_HAVE_JOBS */

/* =========================================================================
 * Unit Test 1: Malformed dimensions, strides, overflows, width limits, aliasing
 * ========================================================================= */
static void TestMalformedAndValidation( void )
{
	unsigned char dummyIn[64];
	unsigned char dummyOut[64];
	unsigned char overlapBuf[256];
	trResampleDesc_t desc;
	trResamplePlan_t plan;

	memset( dummyIn, 0x11, sizeof( dummyIn ) );
	memset( dummyOut, 0x22, sizeof( dummyOut ) );
	memset( overlapBuf, 0x33, sizeof( overlapBuf ) );

	/* NULL checks */
	TEST_CHECK( R_ResampleTextureExecute( NULL, NULL ) == TR_RESAMPLE_ERR_NULL_PTR );
	TEST_CHECK( R_ResampleTextureSerialReference( NULL ) == TR_RESAMPLE_ERR_NULL_PTR );
	memset( &desc, 0, sizeof( desc ) );
	desc.in = dummyIn; desc.inWidth = 2; desc.inHeight = 2;
	desc.out = dummyOut; desc.outWidth = 2; desc.outHeight = 2;
	TEST_CHECK( R_ResampleTexturePrepare( &desc, NULL, NULL, 0, NULL ) == TR_RESAMPLE_ERR_NULL_PTR );

	desc.in = NULL;
	TEST_CHECK( R_ResampleTextureExecute( &desc, NULL ) == TR_RESAMPLE_ERR_NULL_PTR );
	desc.in = dummyIn;
	desc.out = NULL;
	TEST_CHECK( R_ResampleTextureExecute( &desc, NULL ) == TR_RESAMPLE_ERR_NULL_PTR );
	desc.out = dummyOut;

	/* Zero and negative dimensions */
	{
		static const int badDims[] = { 0, -1, -2048, INT_MIN };
		size_t k;
		for ( k = 0; k < TEST_ARRAY_LEN( badDims ); ++k ) {
			int bad = badDims[k];
			trResampleDesc_t d = desc;
			d.inWidth = bad;
			TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_DIMS );
			d = desc; d.inHeight = bad;
			TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_DIMS );
			d = desc; d.outWidth = bad;
			TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_DIMS );
			d = desc; d.outHeight = bad;
			TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_DIMS );
			if ( bad < 0 ) {
				d = desc; d.maxOutWidth = bad;
				TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_DIMS );
			}
		}
	}

	/* Current renderer width limits (MAX_TEXTURE_SIZE = 2048) and hard max (32768) */
	{
		trResampleDesc_t d = desc;
		d.outWidth = 2049;
		d.maxOutWidth = 2048;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_MAX_WIDTH );
		TEST_CHECK( strcmp( R_ResampleTextureStatusString( TR_RESAMPLE_ERR_MAX_WIDTH ), "max width" ) == 0 );

		d.outWidth = 4097;
		d.maxOutWidth = 4096;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_MAX_WIDTH );

		d.outWidth = TR_RESAMPLE_HARD_MAX_DIM + 1;
		d.maxOutWidth = 0;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_MAX_WIDTH );
	}

	/* Overflow dimensions and stride/height byte products */
	{
		trResampleDesc_t d = desc;
		d.inWidth = TR_RESAMPLE_HARD_MAX_DIM + 1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		d = desc;
		d.inHeight = TR_RESAMPLE_HARD_MAX_DIM + 1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		d = desc;
		d.outHeight = TR_RESAMPLE_HARD_MAX_DIM + 1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		/* 32768 * 16384 * 4 = 2 GiB > INT_MAX (must reject on both 32-bit and 64-bit) */
		d = desc;
		d.inWidth = 32768;
		d.inHeight = 16384;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		d = desc;
		d.outWidth = 32768;
		d.outHeight = 16384;
		d.maxOutWidth = 32768;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		/* Stride * 4 overflow */
		d = desc;
		d.inStridePixels = ( INT_MAX / 4 ) + 1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		d = desc;
		d.outStridePixels = ( INT_MAX / 4 ) + 1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );

		/* Stride * 4 * height overflow */
		d = desc;
		d.inStridePixels = 200000;
		d.inHeight = 4000;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_OVERFLOW );
	}

	/* Invalid strides */
	{
		trResampleDesc_t d = desc;
		d.inWidth = 4; d.inHeight = 2; d.inStridePixels = 3;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_STRIDE );

		d = desc;
		d.inWidth = 4; d.inHeight = 2; d.inStridePixels = -1;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_STRIDE );

		d = desc;
		d.outWidth = 4; d.outHeight = 2; d.outStridePixels = 3;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_STRIDE );

		d = desc;
		d.outWidth = 4; d.outHeight = 2; d.outStridePixels = -4;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_INVALID_STRIDE );
	}

	/* Buffer aliasing / overlap checks */
	{
		/* 4x4 RGBA = 64 bytes */
		trResampleDesc_t d;
		memset( &d, 0, sizeof( d ) );
		d.inWidth = 4; d.inHeight = 4;
		d.outWidth = 4; d.outHeight = 4;

		/* Exact same pointer */
		d.in = overlapBuf; d.out = overlapBuf;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_ALIASING );

		/* out starts inside in */
		d.in = overlapBuf; d.out = overlapBuf + 4;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_ALIASING );
		d.in = overlapBuf; d.out = overlapBuf + 60;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_ALIASING );

		/* in starts inside out */
		d.in = overlapBuf + 4; d.out = overlapBuf;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_ALIASING );
		d.in = overlapBuf + 60; d.out = overlapBuf;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_ERR_ALIASING );

		/* Adjacent non-overlapping buffers MUST succeed (in before out, out before in) */
		d.in = overlapBuf; d.out = overlapBuf + 64;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_OK );
		d.in = overlapBuf + 64; d.out = overlapBuf;
		TEST_CHECK( R_ResampleTextureExecute( &d, NULL ) == TR_RESAMPLE_OK );
	}

	/* Defensive row kernel checks */
	TEST_CHECK( R_ResampleTextureRows( 0, 1, NULL ) != 0 );
	memset( &plan, 0, sizeof( plan ) );
	TEST_CHECK( R_ResampleTextureRows( 0, 1, &plan ) != 0 );
	R_ResampleTextureCleanup( NULL );
	R_ResampleTextureCleanup( &plan );
}

/* =========================================================================
 * Unit Test 2: Strided inputs/outputs & padding preservation
 * ========================================================================= */
static void TestStridedBuffers( void )
{
	const int inW = 13, inH = 11, inStride = 20;
	const int outW = 19, outH = 17, outStride = 27;
	guardedBuf_t inTight = GuardedAlloc( (size_t)inW * (size_t)inH * 4u );
	guardedBuf_t inStrided = GuardedAlloc( (size_t)inStride * (size_t)inH * 4u );
	guardedBuf_t outOracle = GuardedAlloc( (size_t)outW * (size_t)outH * 4u );
	guardedBuf_t outStrided = GuardedAlloc( (size_t)outStride * (size_t)outH * 4u );
	int y, x;
	trResampleDesc_t desc;
	trResampleOptions_t opts;
	mockDispatchState_t mock;

	FillDeterministicPixels( inTight.data, inTight.size, 0x12345678u );
	memset( inStrided.data, 0xCC, inStrided.size );
	for ( y = 0; y < inH; ++y ) {
		memcpy( inStrided.data + (size_t)y * (size_t)inStride * 4u,
			inTight.data + (size_t)y * (size_t)inW * 4u,
			(size_t)inW * 4u );
	}

	OriginalResampleTextureOracle( inTight.data, inW, inH, outOracle.data, outW, outH );

	memset( outStrided.data, 0x5A, outStrided.size );
	memset( &desc, 0, sizeof( desc ) );
	desc.in = inStrided.data;
	desc.inWidth = inW;
	desc.inHeight = inH;
	desc.inStridePixels = inStride;
	desc.out = outStrided.data;
	desc.outWidth = outW;
	desc.outHeight = outH;
	desc.outStridePixels = outStride;
	desc.maxOutWidth = 2048;

	memset( &opts, 0, sizeof( opts ) );
	memset( &mock, 0, sizeof( mock ) );
	mock.reverseOrder = 1;
	mock.failAtChunk = -1;
	opts.allowParallel = 1;
	opts.minParallelPixels = 1;
	opts.rowGrain = 3;
	opts.dispatchRange = MockDispatchRange;
	opts.dispatchUser = &mock;

	TEST_CHECK( R_ResampleTextureExecute( &desc, &opts ) == TR_RESAMPLE_OK );
	TEST_CHECK( mock.chunksExecuted == 6u );

	for ( y = 0; y < outH; ++y ) {
		const unsigned char *gotRow = outStrided.data + (size_t)y * (size_t)outStride * 4u;
		const unsigned char *expRow = outOracle.data + (size_t)y * (size_t)outW * 4u;
		TEST_CHECK( memcmp( gotRow, expRow, (size_t)outW * 4u ) == 0 );
		/* Trailing stride padding bytes must remain completely untouched */
		for ( x = outW * 4; x < outStride * 4; ++x ) {
			TEST_CHECK( gotRow[x] == 0x5Au );
		}
	}

	GuardedVerifyAndFree( &inTight );
	GuardedVerifyAndFree( &inStrided );
	GuardedVerifyAndFree( &outOracle );
	GuardedVerifyAndFree( &outStrided );
}

/* =========================================================================
 * Unit Test 3: Dispatch fallback + width > TR_RESAMPLE_INLINE_MAX_WIDTH
 * ========================================================================= */
static void TestDispatchFallbackAndWideImage( void )
{
	/* Dispatch failure must transparently complete serially with exact output */
	{
		const int inW = 37, inH = 29, outW = 64, outH = 32;
		guardedBuf_t inBuf = GuardedAlloc( (size_t)inW * (size_t)inH * 4u );
		guardedBuf_t outOracle = GuardedAlloc( (size_t)outW * (size_t)outH * 4u );
		guardedBuf_t outTest = GuardedAlloc( (size_t)outW * (size_t)outH * 4u );
		trResampleDesc_t desc;
		trResampleOptions_t opts;
		mockDispatchState_t mock;
		int usedParallel = -1, usedFallback = -1;

		FillDeterministicPixels( inBuf.data, inBuf.size, 0xCAFEBABEu );
		OriginalResampleTextureOracle( inBuf.data, inW, inH, outOracle.data, outW, outH );

		memset( &desc, 0, sizeof( desc ) );
		desc.in = inBuf.data; desc.inWidth = inW; desc.inHeight = inH;
		desc.out = outTest.data; desc.outWidth = outW; desc.outHeight = outH;
		desc.maxOutWidth = 2048;

		/* Fail immediately (chunk 0) AND fail mid-way (chunk 2) */
		{
			static const int failAt[] = { 0, 2 };
			size_t k;
			for ( k = 0; k < TEST_ARRAY_LEN( failAt ); ++k ) {
				memset( outTest.data, 0xEE, outTest.size );
				memset( &opts, 0, sizeof( opts ) );
				memset( &mock, 0, sizeof( mock ) );
				mock.reverseOrder = 0;
				mock.failAtChunk = failAt[k];
				opts.allowParallel = 1;
				opts.minParallelPixels = 1;
				opts.rowGrain = 4;
				opts.dispatchRange = MockDispatchRange;
				opts.dispatchUser = &mock;
				opts.outUsedParallel = &usedParallel;
				opts.outUsedFallback = &usedFallback;

				TEST_CHECK( R_ResampleTextureExecute( &desc, &opts ) == TR_RESAMPLE_OK );
				TEST_CHECK( usedParallel == 0 );
				TEST_CHECK( usedFallback == 1 );
				TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );
			}
		}

		GuardedVerifyAndFree( &inBuf );
		GuardedVerifyAndFree( &outOracle );
		GuardedVerifyAndFree( &outTest );
	}

	/* Width exceeding TR_RESAMPLE_INLINE_MAX_WIDTH (4096) exercises owner heap p1/p2 */
	{
		const int inW = 4099, inH = 3, outW = 4103, outH = 5;
		guardedBuf_t inBuf = GuardedAlloc( (size_t)inW * (size_t)inH * 4u );
		guardedBuf_t outOracle = GuardedAlloc( (size_t)outW * (size_t)outH * 4u );
		guardedBuf_t outTest = GuardedAlloc( (size_t)outW * (size_t)outH * 4u );
		trResampleDesc_t desc;

		FillDeterministicPixels( inBuf.data, inBuf.size, 0x55AA1234u );
		OriginalResampleTextureOracle( inBuf.data, inW, inH, outOracle.data, outW, outH );

		memset( &desc, 0, sizeof( desc ) );
		desc.in = inBuf.data; desc.inWidth = inW; desc.inHeight = inH;
		desc.out = outTest.data; desc.outWidth = outW; desc.outHeight = outH;
		desc.maxOutWidth = 8192;

		TEST_CHECK( R_ResampleTextureExecute( &desc, NULL ) == TR_RESAMPLE_OK );
		TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );

		memset( outTest.data, 0, outTest.size );
		TEST_CHECK( R_ResampleTextureSerialReference( &desc ) == TR_RESAMPLE_OK );
		TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );

		GuardedVerifyAndFree( &inBuf );
		GuardedVerifyAndFree( &outOracle );
		GuardedVerifyAndFree( &outTest );
	}
}

/* =========================================================================
 * Unit Test 4: Exhaustive byte-for-byte parity matrix across shapes, limits,
 * reversed chunk execution, and real Jobs_* worker counts & grain sizes
 * ========================================================================= */
typedef struct {
	int inW, inH;
	int outW, outH;
	int maxOutWidth;
	const char *label;
} parityCase_t;

static const parityCase_t kParityCases[] = {
	/* 1x1, 1xN, Nx1 */
	{    1,    1,    1,    1, 2048, "1x1 -> 1x1" },
	{    1,    1,   17,   13, 2048, "1x1 -> 17x13 enlarge" },
	{    1,   16,    1,    8, 2048, "1x16 -> 1x8 minify" },
	{    1,   17,    1,   33, 2048, "1x17 -> 1x33 odd enlarge" },
	{    1, 2048,    1,  257, 2048, "1x2048 -> 1x257" },
	{   16,    1,    8,    1, 2048, "16x1 -> 8x1 minify" },
	{   17,    1,   33,    1, 2048, "17x1 -> 33x1 odd enlarge" },
	{ 2048,    1,  257,    1, 2048, "2048x1 -> 257x1" },
	{    1,   64,    8,    1, 2048, "1x64 -> 8x1 transpose" },
	{   64,    1,    1,    8, 2048, "64x1 -> 1x8 transpose" },

	/* Odd and non-power-of-two sizes */
	{    3,    5,    7,   11, 2048, "3x5 -> 7x11 odd enlarge" },
	{   13,   19,    5,    7, 2048, "13x19 -> 5x7 odd minify" },
	{  127,  131,  256,  256, 2048, "127x131 -> 256x256 POT up" },
	{  333,  177,  256,  128, 2048, "333x177 -> 256x128 POT down" },
	{  300,  200,  512,  256, 2048, "300x200 -> 512x256" },
	{  200,  300,  128,  512, 2048, "200x300 -> 128x512 mixed" },

	/* Minification and enlargement including MAX_TEXTURE_SIZE=2048 limit */
	{  512,  512,  256,  256, 2048, "512x512 -> 256x256 minify" },
	{  256,  256,  512,  512, 2048, "256x256 -> 512x512 enlarge" },
	{ 2048,   32, 2048,   16, 2048, "2048x32 -> 2048x16 width limit" },
	{ 3000,   19, 2048,   16, 2048, "3000x19 -> 2048x16 clamp to 2048" },
	{   19, 3000,   16, 2048, 2048, "19x3000 -> 16x2048 clamp tall" },
	{ 1001,  777,  512,  512, 2048, "1001x777 -> 512x512 large odd" },
	{  777, 1001, 1024,  512, 2048, "777x1001 -> 1024x512 large mixed" },
	{ 4096,   17, 2048,   16, 2048, "4096x17 -> 2048x16 4K downscale" },
	{ 2500,   17, 4096,   16, 4096, "2500x17 -> 4096x16 4K upscale" },
};

static void TestParityMatrix( void )
{
	static const uint32_t kGrains[] = { 0u, 1u, 2u, 3u, 7u, 16u, 64u, 512u };
	size_t c, g;

	for ( c = 0; c < TEST_ARRAY_LEN( kParityCases ); ++c ) {
		const parityCase_t *tc = &kParityCases[c];
		guardedBuf_t inBuf = GuardedAlloc( (size_t)tc->inW * (size_t)tc->inH * 4u );
		guardedBuf_t outOracle = GuardedAlloc( (size_t)tc->outW * (size_t)tc->outH * 4u );
		guardedBuf_t outSerialRef = GuardedAlloc( (size_t)tc->outW * (size_t)tc->outH * 4u );
		guardedBuf_t outTest = GuardedAlloc( (size_t)tc->outW * (size_t)tc->outH * 4u );
		trResampleDesc_t desc;

		FillDeterministicPixels( inBuf.data, inBuf.size, (uint32_t)( 0x1000u + c * 97u ) );
		OriginalResampleTextureOracle( inBuf.data, tc->inW, tc->inH, outOracle.data, tc->outW, tc->outH );

		memset( &desc, 0, sizeof( desc ) );
		desc.in = inBuf.data;
		desc.inWidth = tc->inW;
		desc.inHeight = tc->inH;
		desc.out = outSerialRef.data;
		desc.outWidth = tc->outW;
		desc.outHeight = tc->outH;
		desc.maxOutWidth = tc->maxOutWidth;

		/* 1. Serial reference must match verbatim GLx/Vulkan oracle byte-for-byte */
		TEST_CHECK( R_ResampleTextureSerialReference( &desc ) == TR_RESAMPLE_OK );
		TEST_CHECK( memcmp( outSerialRef.data, outOracle.data, outOracle.size ) == 0 );

		/* 2. Execute serial mode */
		desc.out = outTest.data;
		memset( outTest.data, 0xFE, outTest.size );
		TEST_CHECK( R_ResampleTextureExecute( &desc, NULL ) == TR_RESAMPLE_OK );
		TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );

		/* 3. Deliberately reversed chunk execution across grains */
		for ( g = 0; g < TEST_ARRAY_LEN( kGrains ); ++g ) {
			trResampleOptions_t opts;
			mockDispatchState_t mock;
			memset( outTest.data, 0xFD, outTest.size );
			memset( &opts, 0, sizeof( opts ) );
			memset( &mock, 0, sizeof( mock ) );
			mock.reverseOrder = 1;
			mock.failAtChunk = -1;
			opts.allowParallel = 1;
			opts.minParallelPixels = 1;
			opts.rowGrain = kGrains[g];
			opts.dispatchRange = MockDispatchRange;
			opts.dispatchUser = &mock;

			TEST_CHECK( R_ResampleTextureExecute( &desc, &opts ) == TR_RESAMPLE_OK );
			TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );
		}

		GuardedVerifyAndFree( &inBuf );
		GuardedVerifyAndFree( &outOracle );
		GuardedVerifyAndFree( &outSerialRef );
		GuardedVerifyAndFree( &outTest );
	}

#ifdef FNTECH3_HAVE_JOBS
	/* 4. Real multi-threaded Jobs_* executor parity across 0, 1, 2, 4, max workers */
	{
		uint32_t detected = Jobs_DetectAvailableCpus();
		uint32_t maxWorkers = detected > 1u ? detected : 4u;
		uint32_t workerCounts[5];
		size_t numWorkerModes = 0;
		size_t w;

		if ( maxWorkers > JOB_HARD_MAX_WORKERS ) {
			maxWorkers = JOB_HARD_MAX_WORKERS;
		}
		workerCounts[numWorkerModes++] = 0u;
		workerCounts[numWorkerModes++] = 1u;
		workerCounts[numWorkerModes++] = 2u;
		workerCounts[numWorkerModes++] = 4u;
		if ( maxWorkers > 4u ) {
			workerCounts[numWorkerModes++] = maxWorkers;
		}

		for ( w = 0; w < numWorkerModes; ++w ) {
			jobConfig_t cfg;
			Jobs_DefaultConfig( &cfg );
			cfg.requestedWorkers = (int32_t)workerCounts[w];
			cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
			TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

			for ( c = 0; c < TEST_ARRAY_LEN( kParityCases ); ++c ) {
				const parityCase_t *tc = &kParityCases[c];
				guardedBuf_t inBuf = GuardedAlloc( (size_t)tc->inW * (size_t)tc->inH * 4u );
				guardedBuf_t outOracle = GuardedAlloc( (size_t)tc->outW * (size_t)tc->outH * 4u );
				guardedBuf_t outTest = GuardedAlloc( (size_t)tc->outW * (size_t)tc->outH * 4u );
				trResampleDesc_t desc;

				FillDeterministicPixels( inBuf.data, inBuf.size, (uint32_t)( 0x8000u + c * 131u + w * 17u ) );
				OriginalResampleTextureOracle( inBuf.data, tc->inW, tc->inH, outOracle.data, tc->outW, tc->outH );

				memset( &desc, 0, sizeof( desc ) );
				desc.in = inBuf.data;
				desc.inWidth = tc->inW;
				desc.inHeight = tc->inH;
				desc.out = outTest.data;
				desc.outWidth = tc->outW;
				desc.outHeight = tc->outH;
				desc.maxOutWidth = tc->maxOutWidth;

				for ( g = 0; g < TEST_ARRAY_LEN( kGrains ); ++g ) {
					trResampleOptions_t opts;
					int usedParallel = 0, usedFallback = 0;
					memset( outTest.data, 0xFC, outTest.size );
					memset( &opts, 0, sizeof( opts ) );
					opts.allowParallel = 1;
					opts.minParallelPixels = 1;
					opts.rowGrain = kGrains[g];
					opts.dispatchRange = JobsDispatchRange;
					opts.outUsedParallel = &usedParallel;
					opts.outUsedFallback = &usedFallback;

					TEST_CHECK( R_ResampleTextureExecute( &desc, &opts ) == TR_RESAMPLE_OK );
					TEST_CHECK( usedFallback == 0 );
					TEST_CHECK( memcmp( outTest.data, outOracle.data, outOracle.size ) == 0 );
				}

				GuardedVerifyAndFree( &inBuf );
				GuardedVerifyAndFree( &outOracle );
				GuardedVerifyAndFree( &outTest );
			}

			Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
			Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
			Jobs_Shutdown();
		}
	}
#endif
}

/* =========================================================================
 * Unit Test 5: Diagnostic statistics counters & buckets
 * ========================================================================= */
static void TestResampleStats( void )
{
	trResampleStats_t stats;
	R_ResampleStatsReset( &stats );
	TEST_CHECK( stats.totalCalls == 0u );

	R_ResampleStatsRecord( &stats, 48, 48, 64, 64, 0, 0, 10u );       /* upscale, <=64 */
	R_ResampleStatsRecord( &stats, 300, 300, 256, 256, 0, 0, 25u );   /* downscale, <=256 */
	R_ResampleStatsRecord( &stats, 400, 600, 512, 512, 1, 0, 40u );   /* mixed, <=512 */
	R_ResampleStatsRecord( &stats, 1500, 1500, 1024, 1024, 1, 0, 90u ); /* downscale, <=1024 */
	R_ResampleStatsRecord( &stats, 3000, 2500, 2048, 2048, 0, 1, 400u ); /* downscale+fallback, <=2048 */
	R_ResampleStatsRecord( &stats, 3000, 3000, 4096, 4096, 1, 0, 900u ); /* upscale, >2048 */

	TEST_CHECK( stats.totalCalls == 6u );
	TEST_CHECK( stats.parallelCalls == 3u );
	TEST_CHECK( stats.serialCalls == 3u );
	TEST_CHECK( stats.fallbackCalls == 1u );
	TEST_CHECK( stats.upscaleCalls == 2u );
	TEST_CHECK( stats.downscaleCalls == 3u );
	TEST_CHECK( stats.mixedScaleCalls == 1u );
	TEST_CHECK( stats.minOutPixels == 64u * 64u );
	TEST_CHECK( stats.maxOutPixels == 4096u * 4096u );
	TEST_CHECK( stats.maxInWidth == 3000 );
	TEST_CHECK( stats.maxInHeight == 3000 );
	TEST_CHECK( stats.maxOutWidth == 4096 );
	TEST_CHECK( stats.maxOutHeight == 4096 );
	TEST_CHECK( stats.totalTimeUs == 1465u );
	TEST_CHECK( stats.parallelTimeUs == 1030u );
	TEST_CHECK( stats.serialTimeUs == 435u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_LE_64] == 1u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_LE_256] == 1u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_LE_512] == 1u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_LE_1024] == 1u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_LE_2048] == 1u );
	TEST_CHECK( stats.buckets[TR_RESAMPLE_BUCKET_GT_2048] == 1u );
}

/* =========================================================================
 * Crossover Benchmark: Dispatch cost vs pixel count (16x16 .. 4096x4096)
 * ========================================================================= */
#ifdef FNTECH3_HAVE_JOBS
static int CompareDouble( const void *a, const void *b )
{
	double da = *(const double *)a;
	double db = *(const double *)b;
	return ( da < db ) ? -1 : ( da > db ? 1 : 0 );
}

typedef struct {
	int inW, inH;
	int outW, outH;
	int iters;
} benchSize_t;

static const benchSize_t kBenchSizes[] = {
	{   24,   24,   16,   16, 400 },
	{   48,   48,   32,   32, 300 },
	{   96,   96,   64,   64, 200 },
	{  192,  192,  128,  128, 120 },
	{  384,  384,  256,  256,  60 },
	{  576,  576,  384,  384,  40 },
	{  768,  768,  512,  512,  30 },
	{ 1152, 1152,  768,  768,  20 },
	{ 1536, 1536, 1024, 1024,  15 },
	{ 2048,   96, 2048,   64,  40 },
	{   96, 2048,   64, 2048,  40 },
	{ 3072, 3072, 2048, 2048,   9 },
	{ 3072, 3072, 4096, 4096,   5 },
};

static double RunBenchSamplesUs(
	const trResampleDesc_t *desc,
	const trResampleOptions_t *opts,
	int iters,
	double *outP95Us )
{
	double *samples = (double *)malloc( (size_t)iters * sizeof( double ) );
	int i;
	double median;

	TEST_CHECK( samples != NULL );

	/* Warmup */
	TEST_CHECK( R_ResampleTextureExecute( desc, opts ) == TR_RESAMPLE_OK );
	TEST_CHECK( R_ResampleTextureExecute( desc, opts ) == TR_RESAMPLE_OK );

	for ( i = 0; i < iters; ++i ) {
		uint64_t t0 = TestNowNs();
		trResampleStatus_t status = R_ResampleTextureExecute( desc, opts );
		uint64_t t1 = TestNowNs();
		TEST_CHECK( status == TR_RESAMPLE_OK );
		samples[i] = (double)( t1 - t0 ) / 1000.0;
	}

	qsort( samples, (size_t)iters, sizeof( double ), CompareDouble );
	median = samples[iters / 2];
	if ( outP95Us ) {
		int idx95 = (int)( (double)( iters - 1 ) * 0.95 );
		*outP95Us = samples[idx95];
	}

	free( samples );
	return median;
}
#endif

static void RunCrossoverBenchmark( int emitJson )
{
#ifndef FNTECH3_HAVE_JOBS
	if ( emitJson ) {
		printf( "{\"error\":\"built without FNTECH3_HAVE_JOBS\"}\n" );
	} else {
		printf( "Benchmark requires FNTECH3_HAVE_JOBS (link code/qcommon/jobs.cpp).\n" );
	}
#else
	uint32_t detected = Jobs_DetectAvailableCpus();
	uint32_t maxWorkers = detected > 1u ? detected : 4u;
	uint32_t workerList[5];
	size_t numWorkers = 0;
	size_t s, w;
	uint64_t crossoverPixels2 = 0, crossoverPixels4 = 0, crossoverPixelsMax = 0;

	if ( maxWorkers > JOB_HARD_MAX_WORKERS ) {
		maxWorkers = JOB_HARD_MAX_WORKERS;
	}
	workerList[numWorkers++] = 0u;
	workerList[numWorkers++] = 1u;
	workerList[numWorkers++] = 2u;
	workerList[numWorkers++] = 4u;
	if ( maxWorkers > 4u ) {
		workerList[numWorkers++] = maxWorkers;
	}

	if ( emitJson ) {
		printf( "{\n" );
		printf( "  \"detected_cpus\": %u,\n", detected );
		printf( "  \"worker_counts\": [" );
		for ( w = 0; w < numWorkers; ++w ) {
			printf( "%s%u", w ? ", " : "", workerList[w] );
		}
		printf( "],\n" );
		printf( "  \"sizes\": [\n" );
	} else {
		printf( "ResampleTexture dispatch cost vs pixel count sweep (detected CPUs=%u)\n", detected );
		printf( "%-11s %10s %10s", "out_size", "out_px", "serial_us" );
		for ( w = 1; w < numWorkers; ++w ) {
			printf( " %8uw_us %6ux", workerList[w], workerList[w] );
		}
		printf( "\n" );
	}

	for ( s = 0; s < TEST_ARRAY_LEN( kBenchSizes ); ++s ) {
		const benchSize_t *bs = &kBenchSizes[s];
		size_t inBytes = (size_t)bs->inW * (size_t)bs->inH * 4u;
		size_t outBytes = (size_t)bs->outW * (size_t)bs->outH * 4u;
		unsigned char *inBuf = (unsigned char *)malloc( inBytes );
		unsigned char *outBuf = (unsigned char *)malloc( outBytes );
		trResampleDesc_t desc;
		double medians[5];
		double p95s[5];
		uint64_t outPixels = (uint64_t)bs->outW * (uint64_t)bs->outH;

		TEST_CHECK( inBuf != NULL && outBuf != NULL );
		FillDeterministicPixels( inBuf, inBytes, (uint32_t)( 0x2000u + s * 53u ) );

		memset( &desc, 0, sizeof( desc ) );
		desc.in = inBuf;
		desc.inWidth = bs->inW;
		desc.inHeight = bs->inH;
		desc.out = outBuf;
		desc.outWidth = bs->outW;
		desc.outHeight = bs->outH;
		desc.maxOutWidth = 4096;

		for ( w = 0; w < numWorkers; ++w ) {
			jobConfig_t cfg;
			trResampleOptions_t opts;

			Jobs_DefaultConfig( &cfg );
			cfg.requestedWorkers = (int32_t)workerList[w];
			cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
			TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

			memset( &opts, 0, sizeof( opts ) );
			opts.allowParallel = ( workerList[w] > 0u ) ? 1 : 0;
			opts.minParallelPixels = 0u; /* force dispatch so we measure true crossover */
			opts.rowGrain = 0u;          /* auto grain */
			opts.dispatchRange = ( workerList[w] > 0u ) ? JobsDispatchRange : NULL;

			medians[w] = RunBenchSamplesUs( &desc, &opts, bs->iters, &p95s[w] );

			Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
			Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
			Jobs_Shutdown();
		}

		if ( bs->outW == bs->outH ) {
			if ( crossoverPixels2 == 0u && numWorkers > 2 && medians[2] < medians[0] ) {
				crossoverPixels2 = outPixels;
			}
			if ( crossoverPixels4 == 0u && numWorkers > 3 && medians[3] < medians[0] ) {
				crossoverPixels4 = outPixels;
			}
			if ( crossoverPixelsMax == 0u && medians[numWorkers - 1] < medians[0] ) {
				crossoverPixelsMax = outPixels;
			}
		}

		if ( emitJson ) {
			printf( "    {\"in\": [%d, %d], \"out\": [%d, %d], \"out_pixels\": %llu, \"auto_grain\": %u, \"iters\": %d, \"results\": [",
				bs->inW, bs->inH, bs->outW, bs->outH,
				(unsigned long long)outPixels,
				R_ResampleTextureChooseGrain( bs->outW, bs->outH ),
				bs->iters );
			for ( w = 0; w < numWorkers; ++w ) {
				double speedup = medians[w] > 0.0 ? ( medians[0] / medians[w] ) : 0.0;
				printf( "%s{\"workers\": %u, \"median_us\": %.2f, \"p95_us\": %.2f, \"speedup\": %.3f}",
					w ? ", " : "", workerList[w], medians[w], p95s[w], speedup );
			}
			printf( "]}%s\n", ( s + 1u < TEST_ARRAY_LEN( kBenchSizes ) ) ? "," : "" );
		} else {
			char sizeStr[32];
			snprintf( sizeStr, sizeof( sizeStr ), "%dx%d", bs->outW, bs->outH );
			printf( "%-11s %10llu %10.2f", sizeStr, (unsigned long long)outPixels, medians[0] );
			for ( w = 1; w < numWorkers; ++w ) {
				double speedup = medians[w] > 0.0 ? ( medians[0] / medians[w] ) : 0.0;
				printf( " %10.2f %6.2fx", medians[w], speedup );
			}
			printf( "\n" );
		}

		free( inBuf );
		free( outBuf );
	}

	if ( emitJson ) {
		printf( "  ],\n" );
		printf( "  \"crossover_pixels\": {\"workers_2\": %llu, \"workers_4\": %llu, \"workers_max\": %llu},\n",
			(unsigned long long)crossoverPixels2,
			(unsigned long long)crossoverPixels4,
			(unsigned long long)crossoverPixelsMax );
		printf( "  \"grain_sweep_4w\": [\n" );
	} else {
		printf( "Square crossover (first size where parallel < serial): 2w=%llu px, 4w=%llu px, maxw=%llu px\n\n",
			(unsigned long long)crossoverPixels2,
			(unsigned long long)crossoverPixels4,
			(unsigned long long)crossoverPixelsMax );
		printf( "Grain sweep (4 workers vs serial):\n" );
		printf( "%-11s %10s %8s %10s %10s %7s\n", "out_size", "serial_us", "grain", "median_us", "p95_us", "speedup" );
	}

	/* Grain sweep at key sizes (256, 512, 1024, 2048) with 4 workers */
	{
		static const benchSize_t kGrainSizes[] = {
			{  384,  384,  256,  256, 60 },
			{  768,  768,  512,  512, 30 },
			{ 1536, 1536, 1024, 1024, 15 },
			{ 3072, 3072, 2048, 2048,  9 },
		};
		static const uint32_t kSweepGrains[] = { 0u, 1u, 4u, 8u, 16u, 32u, 64u, 128u };
		size_t gs, gi;
		jobConfig_t cfg;

		Jobs_DefaultConfig( &cfg );
		cfg.requestedWorkers = 4;
		cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
		TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER );

		for ( gs = 0; gs < TEST_ARRAY_LEN( kGrainSizes ); ++gs ) {
			const benchSize_t *bs = &kGrainSizes[gs];
			size_t inBytes = (size_t)bs->inW * (size_t)bs->inH * 4u;
			size_t outBytes = (size_t)bs->outW * (size_t)bs->outH * 4u;
			unsigned char *inBuf = (unsigned char *)malloc( inBytes );
			unsigned char *outBuf = (unsigned char *)malloc( outBytes );
			trResampleDesc_t desc;
			trResampleOptions_t serialOpts;
			double serialMed, serialP95;

			TEST_CHECK( inBuf != NULL && outBuf != NULL );
			FillDeterministicPixels( inBuf, inBytes, (uint32_t)( 0x5000u + gs * 37u ) );

			memset( &desc, 0, sizeof( desc ) );
			desc.in = inBuf; desc.inWidth = bs->inW; desc.inHeight = bs->inH;
			desc.out = outBuf; desc.outWidth = bs->outW; desc.outHeight = bs->outH;
			desc.maxOutWidth = 4096;

			memset( &serialOpts, 0, sizeof( serialOpts ) );
			serialMed = RunBenchSamplesUs( &desc, &serialOpts, bs->iters, &serialP95 );

			if ( emitJson ) {
				printf( "    {\"out\": [%d, %d], \"serial_median_us\": %.2f, \"grains\": [",
					bs->outW, bs->outH, serialMed );
			}

			for ( gi = 0; gi < TEST_ARRAY_LEN( kSweepGrains ); ++gi ) {
				trResampleOptions_t opts;
				double med, p95, speedup;
				memset( &opts, 0, sizeof( opts ) );
				opts.allowParallel = 1;
				opts.minParallelPixels = 0u;
				opts.rowGrain = kSweepGrains[gi];
				opts.dispatchRange = JobsDispatchRange;
				med = RunBenchSamplesUs( &desc, &opts, bs->iters, &p95 );
				speedup = med > 0.0 ? ( serialMed / med ) : 0.0;

				if ( emitJson ) {
					printf( "%s{\"grain\": %u, \"effective_grain\": %u, \"median_us\": %.2f, \"p95_us\": %.2f, \"speedup\": %.3f}",
						gi ? ", " : "",
						kSweepGrains[gi],
						kSweepGrains[gi] ? kSweepGrains[gi] : R_ResampleTextureChooseGrain( bs->outW, bs->outH ),
						med, p95, speedup );
				} else {
					char sizeStr[32];
					char grainStr[16];
					snprintf( sizeStr, sizeof( sizeStr ), "%dx%d", bs->outW, bs->outH );
					if ( kSweepGrains[gi] == 0u ) {
						snprintf( grainStr, sizeof( grainStr ), "auto(%u)",
							R_ResampleTextureChooseGrain( bs->outW, bs->outH ) );
					} else {
						snprintf( grainStr, sizeof( grainStr ), "%u", kSweepGrains[gi] );
					}
					printf( "%-11s %10.2f %8s %10.2f %10.2f %6.2fx\n",
						sizeStr, serialMed, grainStr, med, p95, speedup );
				}
			}

			if ( emitJson ) {
				printf( "]}%s\n", ( gs + 1u < TEST_ARRAY_LEN( kGrainSizes ) ) ? "," : "" );
			}

			free( inBuf );
			free( outBuf );
		}

		Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER );
		Jobs_Drain( JOB_SCOPE_MASK_RENDERER );
		Jobs_Shutdown();

		if ( emitJson ) {
			printf( "  ]\n}\n" );
		}
	}
#endif
}

int main( int argc, char **argv )
{
	int runBench = 0;
	int emitJson = 0;
	int i;

	for ( i = 1; i < argc; ++i ) {
		if ( strcmp( argv[i], "--bench" ) == 0 ) {
			runBench = 1;
		} else if ( strcmp( argv[i], "--bench-json" ) == 0 ) {
			runBench = 1;
			emitJson = 1;
		}
	}

	if ( runBench ) {
		RunCrossoverBenchmark( emitJson );
		return 0;
	}

	TestMalformedAndValidation();
	TestStridedBuffers();
	TestDispatchFallbackAndWideImage();
	TestParityMatrix();
	TestResampleStats();

	printf( "All ResampleTexture validation, stride, fallback, stats, and %u-case byte-for-byte parity tests passed.\n",
		(unsigned)TEST_ARRAY_LEN( kParityCases ) );
	return 0;
}
