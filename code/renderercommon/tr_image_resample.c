/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) 2026 fnTech3 contributors.

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 2 of the License, or (at your
option) any later version.

fnTech3 source code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with fnTech3 source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
#include "tr_image_resample.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TR_RESAMPLE_BYTES_PER_PIXEL 4u
#define TR_RESAMPLE_TARGET_CHUNK_PIXELS 16384u

static trResampleStatus_t R_ResampleValidateDesc(
	const trResampleDesc_t *desc,
	size_t *outInStrideBytes,
	size_t *outOutStrideBytes )
{
	int inStridePixels;
	int outStridePixels;
	int maxOutWidth;
	size_t maxObjectBytes;
	size_t inStrideBytes;
	size_t outStrideBytes;
	size_t inTotalBytes;
	size_t outTotalBytes;
	uintptr_t inStart;
	uintptr_t outStart;
	uintptr_t inEnd;
	uintptr_t outEnd;

	if ( !desc || !desc->in || !desc->out ) {
		return TR_RESAMPLE_ERR_NULL_PTR;
	}

	if ( desc->inWidth <= 0 || desc->inHeight <= 0 ||
		desc->outWidth <= 0 || desc->outHeight <= 0 ||
		desc->maxOutWidth < 0 ) {
		return TR_RESAMPLE_ERR_INVALID_DIMS;
	}

	maxOutWidth = desc->maxOutWidth > 0 ? desc->maxOutWidth : TR_RESAMPLE_HARD_MAX_DIM;
	if ( desc->outWidth > maxOutWidth || desc->outWidth > TR_RESAMPLE_HARD_MAX_DIM ) {
		return TR_RESAMPLE_ERR_MAX_WIDTH;
	}

	if ( desc->inWidth > TR_RESAMPLE_HARD_MAX_DIM ||
		desc->inHeight > TR_RESAMPLE_HARD_MAX_DIM ||
		desc->outHeight > TR_RESAMPLE_HARD_MAX_DIM ) {
		return TR_RESAMPLE_ERR_OVERFLOW;
	}

	inStridePixels = desc->inStridePixels == 0 ? desc->inWidth : desc->inStridePixels;
	outStridePixels = desc->outStridePixels == 0 ? desc->outWidth : desc->outStridePixels;
	if ( inStridePixels < desc->inWidth || outStridePixels < desc->outWidth ) {
		return TR_RESAMPLE_ERR_INVALID_STRIDE;
	}

	maxObjectBytes = (size_t)INT_MAX < (size_t)PTRDIFF_MAX ? (size_t)INT_MAX : (size_t)PTRDIFF_MAX;
	if ( (size_t)inStridePixels > maxObjectBytes / TR_RESAMPLE_BYTES_PER_PIXEL ||
		(size_t)outStridePixels > maxObjectBytes / TR_RESAMPLE_BYTES_PER_PIXEL ) {
		return TR_RESAMPLE_ERR_OVERFLOW;
	}

	inStrideBytes = (size_t)inStridePixels * TR_RESAMPLE_BYTES_PER_PIXEL;
	outStrideBytes = (size_t)outStridePixels * TR_RESAMPLE_BYTES_PER_PIXEL;

	if ( (size_t)desc->inHeight > maxObjectBytes / inStrideBytes ||
		(size_t)desc->outHeight > maxObjectBytes / outStrideBytes ) {
		return TR_RESAMPLE_ERR_OVERFLOW;
	}

	inTotalBytes = (size_t)desc->inHeight * inStrideBytes;
	outTotalBytes = (size_t)desc->outHeight * outStrideBytes;

	inStart = (uintptr_t)desc->in;
	outStart = (uintptr_t)desc->out;
	if ( inTotalBytes > (size_t)( UINTPTR_MAX - inStart ) ||
		outTotalBytes > (size_t)( UINTPTR_MAX - outStart ) ) {
		return TR_RESAMPLE_ERR_OVERFLOW;
	}

	inEnd = inStart + (uintptr_t)inTotalBytes;
	outEnd = outStart + (uintptr_t)outTotalBytes;
	if ( !( inEnd <= outStart || outEnd <= inStart ) ) {
		return TR_RESAMPLE_ERR_ALIASING;
	}

	*outInStrideBytes = inStrideBytes;
	*outOutStrideBytes = outStrideBytes;
	return TR_RESAMPLE_OK;
}

static void R_ResampleBuildColumnTables(
	int inWidth,
	int outWidth,
	uint32_t *p1,
	uint32_t *p2 )
{
	uint32_t fracstep;
	uint32_t frac;
	int i;

	fracstep = (uint32_t)( ( (uint64_t)(uint32_t)inWidth * 0x10000u ) / (uint32_t)outWidth );

	frac = fracstep >> 2;
	for ( i = 0; i < outWidth; ++i ) {
		p1[i] = 4u * ( frac >> 16 );
		frac += fracstep;
	}

	frac = 3u * ( fracstep >> 2 );
	for ( i = 0; i < outWidth; ++i ) {
		p2[i] = 4u * ( frac >> 16 );
		frac += fracstep;
	}
}

trResampleStatus_t R_ResampleTexturePrepare(
	const trResampleDesc_t *desc,
	uint32_t *p1Storage,
	uint32_t *p2Storage,
	size_t storageCapacity,
	trResamplePlan_t *outPlan )
{
	size_t inStrideBytes = 0;
	size_t outStrideBytes = 0;
	trResampleStatus_t status;
	uint32_t *p1 = NULL;
	uint32_t *p2 = NULL;
	int ownsTables = 0;

	if ( !outPlan ) {
		return TR_RESAMPLE_ERR_NULL_PTR;
	}
	memset( outPlan, 0, sizeof( *outPlan ) );

	status = R_ResampleValidateDesc( desc, &inStrideBytes, &outStrideBytes );
	if ( status != TR_RESAMPLE_OK ) {
		return status;
	}

	if ( p1Storage && p2Storage && storageCapacity >= (size_t)desc->outWidth ) {
		p1 = p1Storage;
		p2 = p2Storage;
	} else {
		size_t count = (size_t)desc->outWidth;
		uint32_t *buf;
		if ( count > SIZE_MAX / ( 2u * sizeof( uint32_t ) ) ) {
			return TR_RESAMPLE_ERR_OVERFLOW;
		}
		buf = (uint32_t *)malloc( count * 2u * sizeof( uint32_t ) );
		if ( !buf ) {
			return TR_RESAMPLE_ERR_ALLOC;
		}
		p1 = buf;
		p2 = buf + count;
		ownsTables = 1;
	}

	R_ResampleBuildColumnTables( desc->inWidth, desc->outWidth, p1, p2 );

	outPlan->in = desc->in;
	outPlan->out = desc->out;
	outPlan->inWidth = desc->inWidth;
	outPlan->inHeight = desc->inHeight;
	outPlan->outWidth = desc->outWidth;
	outPlan->outHeight = desc->outHeight;
	outPlan->inStrideBytes = inStrideBytes;
	outPlan->outStrideBytes = outStrideBytes;
	outPlan->p1 = p1;
	outPlan->p2 = p2;
	outPlan->ownsTables = ownsTables;
	return TR_RESAMPLE_OK;
}

void R_ResampleTextureCleanup( trResamplePlan_t *plan )
{
	if ( !plan ) {
		return;
	}
	if ( plan->ownsTables && plan->p1 ) {
		free( plan->p1 );
	}
	memset( plan, 0, sizeof( *plan ) );
}

int R_ResampleTextureRows( uint32_t rowBegin, uint32_t rowEnd, void *context )
{
	const trResamplePlan_t *plan = (const trResamplePlan_t *)context;
	const unsigned char *inBase;
	unsigned char *outBase;
	const uint32_t *p1;
	const uint32_t *p2;
	size_t inStrideBytes;
	size_t outStrideBytes;
	int inHeight;
	int outWidth;
	int outHeight;
	uint32_t row;

	if ( !plan || !plan->in || !plan->out || !plan->p1 || !plan->p2 ||
		plan->inWidth <= 0 || plan->inHeight <= 0 ||
		plan->outWidth <= 0 || plan->outHeight <= 0 ) {
		return -1;
	}

	if ( rowBegin >= rowEnd || rowBegin >= (uint32_t)plan->outHeight ) {
		return 0;
	}
	if ( rowEnd > (uint32_t)plan->outHeight ) {
		rowEnd = (uint32_t)plan->outHeight;
	}

	inBase = plan->in;
	outBase = plan->out;
	p1 = plan->p1;
	p2 = plan->p2;
	inStrideBytes = plan->inStrideBytes;
	outStrideBytes = plan->outStrideBytes;
	inHeight = plan->inHeight;
	outWidth = plan->outWidth;
	outHeight = plan->outHeight;

	for ( row = rowBegin; row < rowEnd; ++row ) {
		const int srcRow1 = (int)( ( (double)row + 0.25 ) * (double)inHeight / (double)outHeight );
		const int srcRow2 = (int)( ( (double)row + 0.75 ) * (double)inHeight / (double)outHeight );
		const unsigned char *const inrow1 = inBase + (size_t)srcRow1 * inStrideBytes;
		const unsigned char *const inrow2 = inBase + (size_t)srcRow2 * inStrideBytes;
		unsigned char *outPix = outBase + (size_t)row * outStrideBytes;
		int col;

		for ( col = 0; col < outWidth; ++col, outPix += TR_RESAMPLE_BYTES_PER_PIXEL ) {
			const uint32_t off1 = p1[col];
			const uint32_t off2 = p2[col];
			const unsigned char *const pix1 = inrow1 + off1;
			const unsigned char *const pix2 = inrow1 + off2;
			const unsigned char *const pix3 = inrow2 + off1;
			const unsigned char *const pix4 = inrow2 + off2;

			outPix[0] = (unsigned char)( ( (unsigned)pix1[0] + (unsigned)pix2[0] + (unsigned)pix3[0] + (unsigned)pix4[0] ) >> 2 );
			outPix[1] = (unsigned char)( ( (unsigned)pix1[1] + (unsigned)pix2[1] + (unsigned)pix3[1] + (unsigned)pix4[1] ) >> 2 );
			outPix[2] = (unsigned char)( ( (unsigned)pix1[2] + (unsigned)pix2[2] + (unsigned)pix3[2] + (unsigned)pix4[2] ) >> 2 );
			outPix[3] = (unsigned char)( ( (unsigned)pix1[3] + (unsigned)pix2[3] + (unsigned)pix3[3] + (unsigned)pix4[3] ) >> 2 );
		}
	}

	return 0;
}

uint32_t R_ResampleTextureChooseGrain( int outWidth, int outHeight )
{
	uint64_t rows;

	if ( outWidth <= 0 || outHeight <= 0 ) {
		return 1u;
	}

	rows = ( (uint64_t)TR_RESAMPLE_TARGET_CHUNK_PIXELS + (uint64_t)(uint32_t)outWidth - 1u ) /
		(uint64_t)(uint32_t)outWidth;
	if ( rows < 1u ) {
		rows = 1u;
	}
	if ( rows > (uint64_t)(uint32_t)outHeight ) {
		rows = (uint64_t)(uint32_t)outHeight;
	}
	return (uint32_t)rows;
}

trResampleStatus_t R_ResampleTextureExecute(
	const trResampleDesc_t *desc,
	const trResampleOptions_t *options )
{
	uint32_t p1Stack[TR_RESAMPLE_INLINE_MAX_WIDTH];
	uint32_t p2Stack[TR_RESAMPLE_INLINE_MAX_WIDTH];
	trResamplePlan_t plan;
	trResampleStatus_t status;
	uint64_t outPixels;
	int usedParallel = 0;
	int usedFallback = 0;
	uint32_t chosenGrain = 0;

	if ( options ) {
		if ( options->outUsedParallel ) {
			*options->outUsedParallel = 0;
		}
		if ( options->outUsedFallback ) {
			*options->outUsedFallback = 0;
		}
		if ( options->outChosenGrain ) {
			*options->outChosenGrain = 0;
		}
	}

	status = R_ResampleTexturePrepare(
		desc, p1Stack, p2Stack, TR_RESAMPLE_INLINE_MAX_WIDTH, &plan );
	if ( status != TR_RESAMPLE_OK ) {
		return status;
	}

	outPixels = (uint64_t)(uint32_t)plan.outWidth * (uint64_t)(uint32_t)plan.outHeight;
	if ( options && options->allowParallel && options->dispatchRange &&
		plan.outHeight > 1 && outPixels >= options->minParallelPixels ) {
		int dispatchResult;
		chosenGrain = options->rowGrain > 0u
			? options->rowGrain
			: R_ResampleTextureChooseGrain( plan.outWidth, plan.outHeight );
		if ( chosenGrain > (uint32_t)plan.outHeight ) {
			chosenGrain = (uint32_t)plan.outHeight;
		}
		dispatchResult = options->dispatchRange(
			(uint32_t)plan.outHeight,
			chosenGrain,
			R_ResampleTextureRows,
			&plan,
			options->dispatchUser );
		if ( dispatchResult == 0 ) {
			usedParallel = 1;
		} else {
			/* Dispatch rejected, cancelled, or failed: complete deterministically on owner. */
			usedFallback = 1;
			if ( R_ResampleTextureRows( 0u, (uint32_t)plan.outHeight, &plan ) != 0 ) {
				R_ResampleTextureCleanup( &plan );
				return TR_RESAMPLE_ERR_DISPATCH;
			}
		}
	} else {
		if ( R_ResampleTextureRows( 0u, (uint32_t)plan.outHeight, &plan ) != 0 ) {
			R_ResampleTextureCleanup( &plan );
			return TR_RESAMPLE_ERR_DISPATCH;
		}
	}

	R_ResampleTextureCleanup( &plan );

	if ( options ) {
		if ( options->outUsedParallel ) {
			*options->outUsedParallel = usedParallel;
		}
		if ( options->outUsedFallback ) {
			*options->outUsedFallback = usedFallback;
		}
		if ( options->outChosenGrain ) {
			*options->outChosenGrain = chosenGrain;
		}
	}

	return TR_RESAMPLE_OK;
}

trResampleStatus_t R_ResampleTextureSerialReference( const trResampleDesc_t *desc )
{
	uint32_t p1Stack[TR_RESAMPLE_INLINE_MAX_WIDTH];
	uint32_t p2Stack[TR_RESAMPLE_INLINE_MAX_WIDTH];
	size_t inStrideBytes = 0;
	size_t outStrideBytes = 0;
	uint32_t *p1;
	uint32_t *p2;
	uint32_t *heapBuf = NULL;
	trResampleStatus_t status;
	int i, j;
	unsigned char *outRow;

	status = R_ResampleValidateDesc( desc, &inStrideBytes, &outStrideBytes );
	if ( status != TR_RESAMPLE_OK ) {
		return status;
	}

	if ( desc->outWidth <= TR_RESAMPLE_INLINE_MAX_WIDTH ) {
		p1 = p1Stack;
		p2 = p2Stack;
	} else {
		size_t count = (size_t)desc->outWidth;
		if ( count > SIZE_MAX / ( 2u * sizeof( uint32_t ) ) ) {
			return TR_RESAMPLE_ERR_OVERFLOW;
		}
		heapBuf = (uint32_t *)malloc( count * 2u * sizeof( uint32_t ) );
		if ( !heapBuf ) {
			return TR_RESAMPLE_ERR_ALLOC;
		}
		p1 = heapBuf;
		p2 = heapBuf + count;
	}

	R_ResampleBuildColumnTables( desc->inWidth, desc->outWidth, p1, p2 );

	outRow = desc->out;
	for ( i = 0; i < desc->outHeight; ++i, outRow += outStrideBytes ) {
		const unsigned char *inrow = desc->in + (size_t)(int)( ( i + 0.25 ) * desc->inHeight / desc->outHeight ) * inStrideBytes;
		const unsigned char *inrow2 = desc->in + (size_t)(int)( ( i + 0.75 ) * desc->inHeight / desc->outHeight ) * inStrideBytes;
		for ( j = 0; j < desc->outWidth; ++j ) {
			const unsigned char *pix1 = inrow + p1[j];
			const unsigned char *pix2 = inrow + p2[j];
			const unsigned char *pix3 = inrow2 + p1[j];
			const unsigned char *pix4 = inrow2 + p2[j];
			unsigned char *dst = outRow + (size_t)j * TR_RESAMPLE_BYTES_PER_PIXEL;
			dst[0] = (unsigned char)( ( pix1[0] + pix2[0] + pix3[0] + pix4[0] ) >> 2 );
			dst[1] = (unsigned char)( ( pix1[1] + pix2[1] + pix3[1] + pix4[1] ) >> 2 );
			dst[2] = (unsigned char)( ( pix1[2] + pix2[2] + pix3[2] + pix4[2] ) >> 2 );
			dst[3] = (unsigned char)( ( pix1[3] + pix2[3] + pix3[3] + pix4[3] ) >> 2 );
		}
	}

	free( heapBuf );
	return TR_RESAMPLE_OK;
}

const char *R_ResampleTextureStatusString( trResampleStatus_t status )
{
	switch ( status ) {
	case TR_RESAMPLE_OK:
		return "ok";
	case TR_RESAMPLE_ERR_NULL_PTR:
		return "null buffer";
	case TR_RESAMPLE_ERR_INVALID_DIMS:
		return "invalid dimensions";
	case TR_RESAMPLE_ERR_MAX_WIDTH:
		return "max width";
	case TR_RESAMPLE_ERR_INVALID_STRIDE:
		return "invalid stride";
	case TR_RESAMPLE_ERR_OVERFLOW:
		return "dimension or buffer size overflow";
	case TR_RESAMPLE_ERR_ALIASING:
		return "overlapping input and output buffers";
	case TR_RESAMPLE_ERR_ALLOC:
		return "table allocation failed";
	case TR_RESAMPLE_ERR_DISPATCH:
		return "range execution failed";
	default:
		return "unknown error";
	}
}

void R_ResampleStatsReset( trResampleStats_t *stats )
{
	if ( !stats ) {
		return;
	}
	memset( stats, 0, sizeof( *stats ) );
}

void R_ResampleStatsRecord( trResampleStats_t *stats,
	int inWidth, int inHeight, int outWidth, int outHeight,
	int usedParallel, int usedFallback, uint64_t elapsedUs )
{
	uint64_t inPixels;
	uint64_t outPixels;
	int bucket;

	if ( !stats || inWidth <= 0 || inHeight <= 0 || outWidth <= 0 || outHeight <= 0 ) {
		return;
	}

	inPixels = (uint64_t)(uint32_t)inWidth * (uint64_t)(uint32_t)inHeight;
	outPixels = (uint64_t)(uint32_t)outWidth * (uint64_t)(uint32_t)outHeight;

	if ( stats->totalCalls == 0u || outPixels < stats->minOutPixels ) {
		stats->minOutPixels = outPixels;
	}
	if ( outPixels > stats->maxOutPixels ) {
		stats->maxOutPixels = outPixels;
	}
	if ( inWidth > stats->maxInWidth ) {
		stats->maxInWidth = inWidth;
	}
	if ( inHeight > stats->maxInHeight ) {
		stats->maxInHeight = inHeight;
	}
	if ( outWidth > stats->maxOutWidth ) {
		stats->maxOutWidth = outWidth;
	}
	if ( outHeight > stats->maxOutHeight ) {
		stats->maxOutHeight = outHeight;
	}

	stats->totalCalls++;
	if ( usedParallel ) {
		stats->parallelCalls++;
		stats->parallelTimeUs += elapsedUs;
	} else {
		stats->serialCalls++;
		stats->serialTimeUs += elapsedUs;
	}
	if ( usedFallback ) {
		stats->fallbackCalls++;
	}

	if ( outWidth >= inWidth && outHeight >= inHeight ) {
		stats->upscaleCalls++;
	} else if ( outWidth <= inWidth && outHeight <= inHeight ) {
		stats->downscaleCalls++;
	} else {
		stats->mixedScaleCalls++;
	}

	stats->totalInPixels += inPixels;
	stats->totalOutPixels += outPixels;
	stats->totalTimeUs += elapsedUs;

	if ( outPixels <= 64u * 64u ) {
		bucket = TR_RESAMPLE_BUCKET_LE_64;
	} else if ( outPixels <= 256u * 256u ) {
		bucket = TR_RESAMPLE_BUCKET_LE_256;
	} else if ( outPixels <= 512u * 512u ) {
		bucket = TR_RESAMPLE_BUCKET_LE_512;
	} else if ( outPixels <= 1024u * 1024u ) {
		bucket = TR_RESAMPLE_BUCKET_LE_1024;
	} else if ( outPixels <= 2048u * 2048u ) {
		bucket = TR_RESAMPLE_BUCKET_LE_2048;
	} else {
		bucket = TR_RESAMPLE_BUCKET_GT_2048;
	}
	stats->buckets[bucket]++;
}

void R_ResampleStatsFormatText( const trResampleStats_t *stats, int numImages,
	const char *backend, char *buf, size_t bufSize )
{
	if ( !buf || bufSize == 0u ) {
		return;
	}
	if ( !stats ) {
		buf[0] = '\0';
		return;
	}
	snprintf( buf, bufSize,
		"ResampleTexture stats (%s): calls=%llu (parallel=%llu, serial=%llu, fallback=%llu) "
		"images=%d | scale(up=%llu, down=%llu, mixed=%llu) | "
		"in_px=%llu out_px=%llu min_px=%llu max_px=%llu max_in=%dx%d max_out=%dx%d | "
		"time_us=%llu (parallel=%llu, serial=%llu) | "
		"buckets(<=64:%llu, <=256:%llu, <=512:%llu, <=1024:%llu, <=2048:%llu, >2048:%llu)",
		backend ? backend : "unknown",
		(unsigned long long)stats->totalCalls,
		(unsigned long long)stats->parallelCalls,
		(unsigned long long)stats->serialCalls,
		(unsigned long long)stats->fallbackCalls,
		numImages,
		(unsigned long long)stats->upscaleCalls,
		(unsigned long long)stats->downscaleCalls,
		(unsigned long long)stats->mixedScaleCalls,
		(unsigned long long)stats->totalInPixels,
		(unsigned long long)stats->totalOutPixels,
		(unsigned long long)stats->minOutPixels,
		(unsigned long long)stats->maxOutPixels,
		stats->maxInWidth, stats->maxInHeight,
		stats->maxOutWidth, stats->maxOutHeight,
		(unsigned long long)stats->totalTimeUs,
		(unsigned long long)stats->parallelTimeUs,
		(unsigned long long)stats->serialTimeUs,
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_64],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_256],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_512],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_1024],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_2048],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_GT_2048] );
}

void R_ResampleStatsFormatJson( const trResampleStats_t *stats, int numImages,
	const char *backend, char *buf, size_t bufSize )
{
	if ( !buf || bufSize == 0u ) {
		return;
	}
	if ( !stats ) {
		buf[0] = '\0';
		return;
	}
	snprintf( buf, bufSize,
		"{\"backend\":\"%s\",\"num_images\":%d,\"calls\":%llu,\"parallel_calls\":%llu,"
		"\"serial_calls\":%llu,\"fallback_calls\":%llu,\"upscale_calls\":%llu,"
		"\"downscale_calls\":%llu,\"mixed_scale_calls\":%llu,\"total_in_pixels\":%llu,"
		"\"total_out_pixels\":%llu,\"min_out_pixels\":%llu,\"max_out_pixels\":%llu,"
		"\"max_in\":[%d,%d],\"max_out\":[%d,%d],\"total_time_us\":%llu,"
		"\"parallel_time_us\":%llu,\"serial_time_us\":%llu,"
		"\"buckets\":{\"le_64\":%llu,\"le_256\":%llu,\"le_512\":%llu,"
		"\"le_1024\":%llu,\"le_2048\":%llu,\"gt_2048\":%llu}}",
		backend ? backend : "unknown",
		numImages,
		(unsigned long long)stats->totalCalls,
		(unsigned long long)stats->parallelCalls,
		(unsigned long long)stats->serialCalls,
		(unsigned long long)stats->fallbackCalls,
		(unsigned long long)stats->upscaleCalls,
		(unsigned long long)stats->downscaleCalls,
		(unsigned long long)stats->mixedScaleCalls,
		(unsigned long long)stats->totalInPixels,
		(unsigned long long)stats->totalOutPixels,
		(unsigned long long)stats->minOutPixels,
		(unsigned long long)stats->maxOutPixels,
		stats->maxInWidth, stats->maxInHeight,
		stats->maxOutWidth, stats->maxOutHeight,
		(unsigned long long)stats->totalTimeUs,
		(unsigned long long)stats->parallelTimeUs,
		(unsigned long long)stats->serialTimeUs,
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_64],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_256],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_512],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_1024],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_LE_2048],
		(unsigned long long)stats->buckets[TR_RESAMPLE_BUCKET_GT_2048] );
}
