/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#ifndef FNTECH3_RENDERERCOMMON_TR_CAPTURE_ROWS_H
#define FNTECH3_RENDERERCOMMON_TR_CAPTURE_ROWS_H

/*
 * Pure, reentrant, worker-safe row conversion kernels for screenshot and
 * video capture readback buffers (RGB24 -> BGR24 with arbitrary line padding
 * and optional vertical flip, RGB24 bottom-up -> PNG filtered scanlines, and
 * RGB24 vertical flip / stride pack).
 *
 * Ownership & safety rules:
 *   - Owner thread validates dimensions, strides, integer overflow, and
 *     buffer separation/aliasing BEFORE any row range is dispatched.
 *   - Worker callbacks touch ONLY their assigned [begin, end) output rows
 *     and read-only source rows; zero engine globals, allocations, va(),
 *     FS_*, or Com_Error calls.
 *   - In-place conversion (src == dst) is admitted ONLY when srcStride ==
 *     dstStride and !flipVertical so rows never alias across threads.
 *   - Whenever parallel dispatch is disabled, below minParallelPixels, or
 *     rejected by the dispatcher, the exact serial kernel runs inline.
 */

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined( _MSC_VER ) && !defined( __cplusplus ) && !defined( __clang__ )
#define TR_CAPTURE_INLINE static __inline
#else
#define TR_CAPTURE_INLINE static inline
#endif

#define TR_CAPTURE_HARD_MAX_DIM          32768u
#define TR_CAPTURE_DEFAULT_MIN_PIXELS    262144u /* 512x512 */
#define TR_CAPTURE_TARGET_CHUNK_BYTES    ( 128u * 1024u )

typedef enum trCaptureRowStatus_e {
	TR_CAPTURE_OK = 0,
	TR_CAPTURE_ERR_NULL_PTR = -1,
	TR_CAPTURE_ERR_INVALID_DIMS = -2,
	TR_CAPTURE_ERR_INVALID_STRIDE = -3,
	TR_CAPTURE_ERR_OVERFLOW = -4,
	TR_CAPTURE_ERR_ALIASING = -5
} trCaptureRowStatus_t;

/* Worker-safe half-open row-range callback over [begin, end). Returns 0 on OK. */
typedef int ( *trCaptureRowRangeFn_t )( uint32_t begin, uint32_t end, void *context );

/* Optional synchronous range dispatcher (e.g. ri.Jobs_RunRangeSync or Jobs_RunRangeSync).
 * Returns 0 on full completion, non-zero to trigger deterministic serial fallback. */
typedef int ( *trCaptureRowDispatchFn_t )(
	uint32_t rowCount,
	uint32_t rowGrain,
	trCaptureRowRangeFn_t callback,
	void *context,
	void *dispatchUser );

TR_CAPTURE_INLINE int TR_CaptureCheckedMulSize( size_t a, size_t b, size_t *out )
{
	if ( a != 0u && b > ( SIZE_MAX / a ) ) {
		return 0;
	}
	if ( out ) {
		*out = a * b;
	}
	return 1;
}

TR_CAPTURE_INLINE int TR_CaptureBuffersOverlap(
	const void *a, size_t aBytes,
	const void *b, size_t bBytes )
{
	uintptr_t aStart, aEnd, bStart, bEnd;

	if ( aBytes == 0u || bBytes == 0u ) {
		return 0;
	}
	aStart = (uintptr_t)a;
	bStart = (uintptr_t)b;
	if ( aBytes > ( (uintptr_t)UINTPTR_MAX - aStart ) ||
		bBytes > ( (uintptr_t)UINTPTR_MAX - bStart ) ) {
		return 1;
	}
	aEnd = aStart + aBytes;
	bEnd = bStart + bBytes;
	return ( aStart < bEnd && bStart < aEnd ) ? 1 : 0;
}

TR_CAPTURE_INLINE uint32_t R_CaptureChooseRowGrain(
	uint32_t width,
	uint32_t height,
	uint32_t bytesPerPixel )
{
	size_t rowBytes;
	uint32_t grain;

	if ( height == 0u ) {
		return 1u;
	}
	if ( width == 0u || bytesPerPixel == 0u ) {
		return 1u;
	}
	rowBytes = (size_t)width * (size_t)bytesPerPixel;
	if ( rowBytes == 0u ) {
		return 1u;
	}
	grain = (uint32_t)( TR_CAPTURE_TARGET_CHUNK_BYTES / rowBytes );
	if ( grain < 4u ) {
		grain = 4u;
	}
	if ( grain > height ) {
		grain = height;
	}
	return grain;
}

/* =========================================================================
 * 1. RGB24 -> BGR24 with arbitrary source/destination strides, zero-filled
 *    destination tail padding, and optional vertical flip.
 * ========================================================================= */

typedef struct trCaptureRgbToBgrPlan_s {
	const uint8_t *src;
	uint8_t       *dst;
	uint32_t       width;
	uint32_t       height;
	uint32_t       srcStride;
	uint32_t       dstStride;
	int            flipVertical;
} trCaptureRgbToBgrPlan_t;

TR_CAPTURE_INLINE int R_CaptureConvertRgb24ToBgr24Chunk(
	uint32_t begin,
	uint32_t end,
	void *context )
{
	const trCaptureRgbToBgrPlan_t *p = (const trCaptureRgbToBgrPlan_t *)context;
	uint32_t y;
	size_t lineBytes;
	size_t dstPad;

	if ( !p || !p->src || !p->dst || end > p->height || begin > end ) {
		return -1;
	}

	lineBytes = (size_t)p->width * 3u;
	dstPad = (size_t)p->dstStride - lineBytes;

	if ( p->src == p->dst ) {
		/* Safe in-place: srcStride == dstStride && !flipVertical validated by owner. */
		for ( y = begin; y < end; ++y ) {
			uint8_t *row = p->dst + (size_t)y * (size_t)p->dstStride;
			uint8_t *endPtr = row + lineBytes;
			while ( row < endPtr ) {
				uint8_t r = row[0];
				row[0] = row[2];
				row[2] = r;
				row += 3;
			}
			if ( dstPad > 0u ) {
				memset( endPtr, 0, dstPad );
			}
		}
		return 0;
	}

	for ( y = begin; y < end; ++y ) {
		uint32_t srcY = p->flipVertical ? ( p->height - 1u - y ) : y;
		const uint8_t *srcRow = p->src + (size_t)srcY * (size_t)p->srcStride;
		uint8_t *dstRow = p->dst + (size_t)y * (size_t)p->dstStride;
		const uint8_t *srcEnd = srcRow + lineBytes;

		while ( srcRow < srcEnd ) {
			dstRow[0] = srcRow[2];
			dstRow[1] = srcRow[1];
			dstRow[2] = srcRow[0];
			srcRow += 3;
			dstRow += 3;
		}
		if ( dstPad > 0u ) {
			memset( dstRow, 0, dstPad );
		}
	}
	return 0;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureValidateRgbToBgr(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride,
	int flipVertical,
	trCaptureRgbToBgrPlan_t *outPlan )
{
	size_t lineBytes = 0u;
	size_t srcTotal = 0u;
	size_t dstTotal = 0u;

	if ( !src || !dst || !outPlan ) {
		return TR_CAPTURE_ERR_NULL_PTR;
	}
	if ( width == 0u || height == 0u ||
		width > TR_CAPTURE_HARD_MAX_DIM || height > TR_CAPTURE_HARD_MAX_DIM ) {
		return TR_CAPTURE_ERR_INVALID_DIMS;
	}
	if ( !TR_CaptureCheckedMulSize( (size_t)width, 3u, &lineBytes ) ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( (size_t)srcStride < lineBytes || (size_t)dstStride < lineBytes ) {
		return TR_CAPTURE_ERR_INVALID_STRIDE;
	}
	if ( !TR_CaptureCheckedMulSize( (size_t)srcStride, (size_t)height, &srcTotal ) ||
		!TR_CaptureCheckedMulSize( (size_t)dstStride, (size_t)height, &dstTotal ) ||
		srcTotal > (size_t)INT_MAX || dstTotal > (size_t)INT_MAX ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( src == dst ) {
		if ( srcStride != dstStride || flipVertical != 0 ) {
			return TR_CAPTURE_ERR_ALIASING;
		}
	} else if ( TR_CaptureBuffersOverlap( src, srcTotal, dst, dstTotal ) ) {
		return TR_CAPTURE_ERR_ALIASING;
	}

	outPlan->src = src;
	outPlan->dst = dst;
	outPlan->width = width;
	outPlan->height = height;
	outPlan->srcStride = srcStride;
	outPlan->dstStride = dstStride;
	outPlan->flipVertical = flipVertical ? 1 : 0;
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureConvertRgb24ToBgr24Serial(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride,
	int flipVertical )
{
	trCaptureRgbToBgrPlan_t plan;
	trCaptureRowStatus_t st = R_CaptureValidateRgbToBgr(
		src, dst, width, height, srcStride, dstStride, flipVertical, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}
	R_CaptureConvertRgb24ToBgr24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureConvertRgb24ToBgr24Rows(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride,
	int flipVertical,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	trCaptureRowDispatchFn_t dispatch,
	void *dispatchUser,
	int *outUsedParallel )
{
	trCaptureRgbToBgrPlan_t plan;
	trCaptureRowStatus_t st;
	uint64_t pixels;

	if ( outUsedParallel ) {
		*outUsedParallel = 0;
	}

	st = R_CaptureValidateRgbToBgr(
		src, dst, width, height, srcStride, dstStride, flipVertical, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}

	pixels = (uint64_t)width * (uint64_t)height;
	if ( allowParallel && dispatch && height > 1u && pixels >= (uint64_t)minParallelPixels ) {
		uint32_t grain = rowGrain > 0u ? rowGrain : R_CaptureChooseRowGrain( width, height, 3u );
		if ( dispatch( height, grain, R_CaptureConvertRgb24ToBgr24Chunk, &plan, dispatchUser ) == 0 ) {
			if ( outUsedParallel ) {
				*outUsedParallel = 1;
			}
			return TR_CAPTURE_OK;
		}
	}

	R_CaptureConvertRgb24ToBgr24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

/* =========================================================================
 * 2. RGB24 bottom-up -> PNG top-down scanlines with PNG_FilterType_None (0)
 * ========================================================================= */

typedef struct trCapturePngPrepPlan_s {
	const uint8_t *src;
	uint8_t       *dst;
	uint32_t       width;
	uint32_t       height;
	uint32_t       srcStride;
} trCapturePngPrepPlan_t;

TR_CAPTURE_INLINE int R_CapturePrepPngRgb24Chunk(
	uint32_t begin,
	uint32_t end,
	void *context )
{
	const trCapturePngPrepPlan_t *p = (const trCapturePngPrepPlan_t *)context;
	uint32_t y;
	size_t rowBytes;
	size_t dstStride;

	if ( !p || !p->src || !p->dst || end > p->height || begin > end ) {
		return -1;
	}

	rowBytes = (size_t)p->width * 3u;
	dstStride = rowBytes + 1u;

	for ( y = begin; y < end; ++y ) {
		const uint8_t *srcRow = p->src + (size_t)( p->height - 1u - y ) * (size_t)p->srcStride;
		uint8_t *dstRow = p->dst + (size_t)y * dstStride;
		dstRow[0] = 0u; /* PNG_FilterType_None */
		memcpy( dstRow + 1u, srcRow, rowBytes );
	}
	return 0;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureValidatePngPrep(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	trCapturePngPrepPlan_t *outPlan )
{
	size_t rowBytes = 0u;
	size_t dstStride = 0u;
	size_t srcTotal = 0u;
	size_t dstTotal = 0u;

	if ( !src || !dst || !outPlan ) {
		return TR_CAPTURE_ERR_NULL_PTR;
	}
	if ( width == 0u || height == 0u ||
		width > TR_CAPTURE_HARD_MAX_DIM || height > TR_CAPTURE_HARD_MAX_DIM ) {
		return TR_CAPTURE_ERR_INVALID_DIMS;
	}
	if ( !TR_CaptureCheckedMulSize( (size_t)width, 3u, &rowBytes ) ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( (size_t)srcStride < rowBytes ) {
		return TR_CAPTURE_ERR_INVALID_STRIDE;
	}
	dstStride = rowBytes + 1u;
	if ( !TR_CaptureCheckedMulSize( (size_t)srcStride, (size_t)height, &srcTotal ) ||
		!TR_CaptureCheckedMulSize( dstStride, (size_t)height, &dstTotal ) ||
		srcTotal > (size_t)INT_MAX || dstTotal > (size_t)INT_MAX ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( TR_CaptureBuffersOverlap( src, srcTotal, dst, dstTotal ) ) {
		return TR_CAPTURE_ERR_ALIASING;
	}

	outPlan->src = src;
	outPlan->dst = dst;
	outPlan->width = width;
	outPlan->height = height;
	outPlan->srcStride = srcStride;
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CapturePrepPngRgb24ScanlinesSerial(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride )
{
	trCapturePngPrepPlan_t plan;
	trCaptureRowStatus_t st = R_CaptureValidatePngPrep(
		src, dst, width, height, srcStride, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}
	R_CapturePrepPngRgb24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CapturePrepPngRgb24Scanlines(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	trCaptureRowDispatchFn_t dispatch,
	void *dispatchUser,
	int *outUsedParallel )
{
	trCapturePngPrepPlan_t plan;
	trCaptureRowStatus_t st;
	uint64_t pixels;

	if ( outUsedParallel ) {
		*outUsedParallel = 0;
	}

	st = R_CaptureValidatePngPrep( src, dst, width, height, srcStride, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}

	pixels = (uint64_t)width * (uint64_t)height;
	if ( allowParallel && dispatch && height > 1u && pixels >= (uint64_t)minParallelPixels ) {
		uint32_t grain = rowGrain > 0u ? rowGrain : R_CaptureChooseRowGrain( width, height, 3u );
		if ( dispatch( height, grain, R_CapturePrepPngRgb24Chunk, &plan, dispatchUser ) == 0 ) {
			if ( outUsedParallel ) {
				*outUsedParallel = 1;
			}
			return TR_CAPTURE_OK;
		}
	}

	R_CapturePrepPngRgb24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

/* =========================================================================
 * 3. RGB24 vertical flip & stride pack (for top-down JPEG / scanline prep)
 * ========================================================================= */

typedef struct trCaptureFlipRgbPlan_s {
	const uint8_t *src;
	uint8_t       *dst;
	uint32_t       width;
	uint32_t       height;
	uint32_t       srcStride;
	uint32_t       dstStride;
} trCaptureFlipRgbPlan_t;

TR_CAPTURE_INLINE int R_CaptureFlipRgb24Chunk(
	uint32_t begin,
	uint32_t end,
	void *context )
{
	const trCaptureFlipRgbPlan_t *p = (const trCaptureFlipRgbPlan_t *)context;
	uint32_t y;
	size_t lineBytes;
	size_t dstPad;

	if ( !p || !p->src || !p->dst || end > p->height || begin > end ) {
		return -1;
	}

	lineBytes = (size_t)p->width * 3u;
	dstPad = (size_t)p->dstStride - lineBytes;

	for ( y = begin; y < end; ++y ) {
		const uint8_t *srcRow = p->src + (size_t)( p->height - 1u - y ) * (size_t)p->srcStride;
		uint8_t *dstRow = p->dst + (size_t)y * (size_t)p->dstStride;
		memcpy( dstRow, srcRow, lineBytes );
		if ( dstPad > 0u ) {
			memset( dstRow + lineBytes, 0, dstPad );
		}
	}
	return 0;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureValidateFlipRgb(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride,
	trCaptureFlipRgbPlan_t *outPlan )
{
	size_t lineBytes = 0u;
	size_t srcTotal = 0u;
	size_t dstTotal = 0u;

	if ( !src || !dst || !outPlan ) {
		return TR_CAPTURE_ERR_NULL_PTR;
	}
	if ( width == 0u || height == 0u ||
		width > TR_CAPTURE_HARD_MAX_DIM || height > TR_CAPTURE_HARD_MAX_DIM ) {
		return TR_CAPTURE_ERR_INVALID_DIMS;
	}
	if ( !TR_CaptureCheckedMulSize( (size_t)width, 3u, &lineBytes ) ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( (size_t)srcStride < lineBytes || (size_t)dstStride < lineBytes ) {
		return TR_CAPTURE_ERR_INVALID_STRIDE;
	}
	if ( !TR_CaptureCheckedMulSize( (size_t)srcStride, (size_t)height, &srcTotal ) ||
		!TR_CaptureCheckedMulSize( (size_t)dstStride, (size_t)height, &dstTotal ) ||
		srcTotal > (size_t)INT_MAX || dstTotal > (size_t)INT_MAX ) {
		return TR_CAPTURE_ERR_OVERFLOW;
	}
	if ( TR_CaptureBuffersOverlap( src, srcTotal, dst, dstTotal ) ) {
		return TR_CAPTURE_ERR_ALIASING;
	}

	outPlan->src = src;
	outPlan->dst = dst;
	outPlan->width = width;
	outPlan->height = height;
	outPlan->srcStride = srcStride;
	outPlan->dstStride = dstStride;
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureFlipRgb24RowsSerial(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride )
{
	trCaptureFlipRgbPlan_t plan;
	trCaptureRowStatus_t st = R_CaptureValidateFlipRgb(
		src, dst, width, height, srcStride, dstStride, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}
	R_CaptureFlipRgb24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

TR_CAPTURE_INLINE trCaptureRowStatus_t R_CaptureFlipRgb24Rows(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStride,
	uint32_t dstStride,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	trCaptureRowDispatchFn_t dispatch,
	void *dispatchUser,
	int *outUsedParallel )
{
	trCaptureFlipRgbPlan_t plan;
	trCaptureRowStatus_t st;
	uint64_t pixels;

	if ( outUsedParallel ) {
		*outUsedParallel = 0;
	}

	st = R_CaptureValidateFlipRgb(
		src, dst, width, height, srcStride, dstStride, &plan );
	if ( st != TR_CAPTURE_OK ) {
		return st;
	}

	pixels = (uint64_t)width * (uint64_t)height;
	if ( allowParallel && dispatch && height > 1u && pixels >= (uint64_t)minParallelPixels ) {
		uint32_t grain = rowGrain > 0u ? rowGrain : R_CaptureChooseRowGrain( width, height, 3u );
		if ( dispatch( height, grain, R_CaptureFlipRgb24Chunk, &plan, dispatchUser ) == 0 ) {
			if ( outUsedParallel ) {
				*outUsedParallel = 1;
			}
			return TR_CAPTURE_OK;
		}
	}

	R_CaptureFlipRgb24Chunk( 0u, height, &plan );
	return TR_CAPTURE_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_RENDERERCOMMON_TR_CAPTURE_ROWS_H */
