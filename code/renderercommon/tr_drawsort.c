/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) 2026 fnTech3 contributors.

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or (at your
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
#include "tr_drawsort.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimum automatic chunk size when count is large enough to amortize barriers. */
#define TR_DRAWSORT_AUTO_MIN_CHUNK_ITEMS 4096u

static int R_DrawSortHostIsLittleEndian( void )
{
#if defined( Q3_BIG_ENDIAN )
	return 0;
#elif defined( Q3_LITTLE_ENDIAN )
	return 1;
#elif defined( __BYTE_ORDER__ ) && defined( __ORDER_BIG_ENDIAN__ ) && ( __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ )
	return 0;
#elif defined( __BYTE_ORDER__ ) && defined( __ORDER_LITTLE_ENDIAN__ ) && ( __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ )
	return 1;
#else
	const uint16_t probe = 0x0001u;
	unsigned char bytes[2];
	memcpy( bytes, &probe, sizeof( bytes ) );
	return bytes[0] == 1u ? 1 : 0;
#endif
}

void R_DrawSortPassByteOrder( trDrawSortEndian_t endian, uint8_t outByteOrder[TR_DRAWSORT_PASSES] )
{
	int little;

	if ( !outByteOrder ) {
		return;
	}

	if ( endian == TR_DRAWSORT_ENDIAN_LITTLE ) {
		little = 1;
	} else if ( endian == TR_DRAWSORT_ENDIAN_BIG ) {
		little = 0;
	} else {
		little = R_DrawSortHostIsLittleEndian();
	}

	if ( little ) {
		outByteOrder[0] = 0u;
		outByteOrder[1] = 1u;
		outByteOrder[2] = 2u;
		outByteOrder[3] = 3u;
	} else {
		outByteOrder[0] = 3u;
		outByteOrder[1] = 2u;
		outByteOrder[2] = 1u;
		outByteOrder[3] = 0u;
	}
}

uint32_t R_DrawSortChooseChunkPlan( uint32_t count, uint32_t requestedGrain,
	uint32_t workerCount, uint32_t *outChunkCount )
{
	uint32_t chunkSize;
	uint32_t chunkCount;

	if ( count == 0u ) {
		if ( outChunkCount ) {
			*outChunkCount = 0u;
		}
		return 1u;
	}

	if ( requestedGrain > 0u ) {
		chunkSize = requestedGrain;
		chunkCount = (uint32_t)( ( (uint64_t)count + (uint64_t)chunkSize - 1u ) / (uint64_t)chunkSize );
		if ( chunkCount > TR_DRAWSORT_MAX_CHUNKS ) {
			chunkCount = TR_DRAWSORT_MAX_CHUNKS;
			chunkSize = (uint32_t)( ( (uint64_t)count + (uint64_t)chunkCount - 1u ) / (uint64_t)chunkCount );
			chunkCount = (uint32_t)( ( (uint64_t)count + (uint64_t)chunkSize - 1u ) / (uint64_t)chunkSize );
		}
	} else {
		/* Radix sort work is uniform per item, so 1 chunk per participant
		 * (workers + owner) minimizes mutex claims and prefix-sum overhead
		 * without introducing load imbalance. */
		uint32_t participants = ( workerCount > 0u ? workerCount : 4u ) + 1u;
		uint32_t targetChunks = participants;
		if ( targetChunks < 2u ) {
			targetChunks = 2u;
		}
		if ( targetChunks > TR_DRAWSORT_MAX_CHUNKS ) {
			targetChunks = TR_DRAWSORT_MAX_CHUNKS;
		}
		chunkSize = (uint32_t)( ( (uint64_t)count + (uint64_t)targetChunks - 1u ) / (uint64_t)targetChunks );
		if ( count >= TR_DRAWSORT_AUTO_MIN_CHUNK_ITEMS * 2u &&
			chunkSize < TR_DRAWSORT_AUTO_MIN_CHUNK_ITEMS ) {
			chunkSize = TR_DRAWSORT_AUTO_MIN_CHUNK_ITEMS;
		}
		if ( chunkSize < 1u ) {
			chunkSize = 1u;
		}
		chunkCount = (uint32_t)( ( (uint64_t)count + (uint64_t)chunkSize - 1u ) / (uint64_t)chunkSize );
	}

	if ( chunkSize < 1u ) {
		chunkSize = 1u;
	}
	if ( chunkCount < 1u ) {
		chunkCount = 1u;
	}
	if ( outChunkCount ) {
		*outChunkCount = chunkCount;
	}
	return chunkSize;
}

static trDrawSortStatus_t R_DrawSortValidateDesc(
	const trDrawSortDesc_t *desc,
	size_t *outTotalBytes )
{
	size_t maxObjectBytes;
	size_t totalBytes;
	uintptr_t surfsStart;
	uintptr_t surfsEnd;

	if ( !desc ) {
		return TR_DRAWSORT_ERR_NULL_PTR;
	}

	if ( desc->elemSize < sizeof( uint32_t ) ||
		desc->sortOffset > desc->elemSize - sizeof( uint32_t ) ) {
		return TR_DRAWSORT_ERR_INVALID_LAYOUT;
	}

	if ( desc->count == 0u ) {
		*outTotalBytes = 0u;
		return TR_DRAWSORT_OK;
	}

	if ( !desc->surfs ) {
		return TR_DRAWSORT_ERR_NULL_PTR;
	}

	maxObjectBytes = (size_t)INT_MAX < (size_t)PTRDIFF_MAX ? (size_t)INT_MAX : (size_t)PTRDIFF_MAX;
	if ( (size_t)desc->count > maxObjectBytes / desc->elemSize ) {
		return TR_DRAWSORT_ERR_OVERFLOW;
	}
	totalBytes = (size_t)desc->count * desc->elemSize;

	surfsStart = (uintptr_t)desc->surfs;
	if ( totalBytes > (size_t)( UINTPTR_MAX - surfsStart ) ) {
		return TR_DRAWSORT_ERR_OVERFLOW;
	}
	surfsEnd = surfsStart + (uintptr_t)totalBytes;

	if ( desc->scratch ) {
		size_t scratchCheckBytes = desc->scratchBytes >= totalBytes ? totalBytes : desc->scratchBytes;
		uintptr_t scratchStart = (uintptr_t)desc->scratch;
		uintptr_t scratchEnd;
		if ( scratchCheckBytes > (size_t)( UINTPTR_MAX - scratchStart ) ) {
			return TR_DRAWSORT_ERR_OVERFLOW;
		}
		scratchEnd = scratchStart + (uintptr_t)scratchCheckBytes;
		if ( scratchCheckBytes > 0u && !( surfsEnd <= scratchStart || scratchEnd <= surfsStart ) ) {
			return TR_DRAWSORT_ERR_ALIASING;
		}
		if ( scratchStart >= surfsStart && scratchStart < surfsEnd ) {
			return TR_DRAWSORT_ERR_ALIASING;
		}
	}

	*outTotalBytes = totalBytes;
	return TR_DRAWSORT_OK;
}

/* =========================================================================
 * Specialized strict-aliasing-clean scatter helpers
 * Fixed-size memcpy for common drawSurf_t sizes (12 B on x86, 16 B, 24 B on
 * x64) compiles directly to register moves without type-punning UB.
 * ========================================================================= */
static void R_DrawSortScatterRange(
	const unsigned char *srcBase,
	unsigned char *dstBase,
	uint32_t itemBegin,
	uint32_t itemEnd,
	size_t elemSize,
	size_t sortOffset,
	uint8_t byteOffset,
	uint32_t localIdx[TR_DRAWSORT_RADIX_BINS] )
{
	const size_t keyOff = sortOffset + (size_t)byteOffset;
	uint32_t i;

	if ( elemSize == 12u ) {
		const unsigned char *src = srcBase + (size_t)itemBegin * 12u;
		for ( i = itemBegin; i < itemEnd; ++i, src += 12u ) {
			uint32_t dstPos = localIdx[src[keyOff]]++;
			memcpy( dstBase + (size_t)dstPos * 12u, src, 12u );
		}
	} else if ( elemSize == 16u ) {
		const unsigned char *src = srcBase + (size_t)itemBegin * 16u;
		for ( i = itemBegin; i < itemEnd; ++i, src += 16u ) {
			uint32_t dstPos = localIdx[src[keyOff]]++;
			memcpy( dstBase + (size_t)dstPos * 16u, src, 16u );
		}
	} else if ( elemSize == 24u ) {
		const unsigned char *src = srcBase + (size_t)itemBegin * 24u;
		for ( i = itemBegin; i < itemEnd; ++i, src += 24u ) {
			uint32_t dstPos = localIdx[src[keyOff]]++;
			memcpy( dstBase + (size_t)dstPos * 24u, src, 24u );
		}
	} else {
		const unsigned char *src = srcBase + (size_t)itemBegin * elemSize;
		for ( i = itemBegin; i < itemEnd; ++i, src += elemSize ) {
			uint32_t dstPos = localIdx[src[keyOff]]++;
			memcpy( dstBase + (size_t)dstPos * elemSize, src, elemSize );
		}
	}
}

/* Single serial pass over [0, count) matching original R_Radix semantics. */
static void R_DrawSortSerialPass(
	const unsigned char *srcBase,
	unsigned char *dstBase,
	uint32_t count,
	size_t elemSize,
	size_t sortOffset,
	uint8_t byteOffset )
{
	uint32_t counts[TR_DRAWSORT_RADIX_BINS];
	uint32_t offsets[TR_DRAWSORT_RADIX_BINS];
	const unsigned char *keyPtr;
	uint32_t i;
	uint32_t running;

	memset( counts, 0, sizeof( counts ) );

	keyPtr = srcBase + sortOffset + (size_t)byteOffset;
	for ( i = 0u; i < count; ++i, keyPtr += elemSize ) {
		++counts[*keyPtr];
	}

	running = 0u;
	for ( i = 0u; i < TR_DRAWSORT_RADIX_BINS; ++i ) {
		offsets[i] = running;
		running += counts[i];
	}

	R_DrawSortScatterRange( srcBase, dstBase, 0u, count, elemSize, sortOffset, byteOffset, offsets );
}

/* =========================================================================
 * Parallel pass state and worker-safe callbacks
 * ========================================================================= */
typedef struct trDrawSortPassCtx_s {
	const unsigned char *src;
	unsigned char       *dst;
	uint32_t            *histograms;   /* [chunkCount * 256] */
	uint32_t            *chunkDiffs;   /* [chunkCount] (pass 0 only; may be NULL) */
	uint32_t             baseKeyWord;  /* raw 4 bytes of surfs[0].sort (pass 0 only) */
	uint32_t             count;
	uint32_t             chunkSize;
	uint32_t             chunkCount;
	size_t               elemSize;
	size_t               sortOffset;
	uint8_t              byteOffset;
} trDrawSortPassCtx_t;

static int R_DrawSortHistogramChunks( uint32_t chunkBegin, uint32_t chunkEnd, void *context )
{
	const trDrawSortPassCtx_t *ctx = (const trDrawSortPassCtx_t *)context;
	const size_t elemSize = ctx ? ctx->elemSize : 0u;
	const size_t sortOffset = ctx ? ctx->sortOffset : 0u;
	const size_t keyOff = sortOffset + ( ctx ? (size_t)ctx->byteOffset : 0u );
	uint32_t c;

	if ( !ctx || !ctx->src || !ctx->histograms || elemSize < sizeof( uint32_t ) ) {
		return -1;
	}
	if ( chunkBegin >= chunkEnd || chunkBegin >= ctx->chunkCount ) {
		return 0;
	}
	if ( chunkEnd > ctx->chunkCount ) {
		chunkEnd = ctx->chunkCount;
	}

	for ( c = chunkBegin; c < chunkEnd; ++c ) {
		uint32_t localHist[TR_DRAWSORT_RADIX_BINS];
		uint32_t itemBegin = c * ctx->chunkSize;
		uint32_t itemEnd = itemBegin + ctx->chunkSize;
		uint32_t i;

		if ( itemBegin >= ctx->count ) {
			memset( ctx->histograms + (size_t)c * TR_DRAWSORT_RADIX_BINS, 0, sizeof( localHist ) );
			if ( ctx->chunkDiffs ) {
				ctx->chunkDiffs[c] = 0u;
			}
			continue;
		}
		if ( itemEnd > ctx->count ) {
			itemEnd = ctx->count;
		}

		memset( localHist, 0, sizeof( localHist ) );

		if ( ctx->chunkDiffs ) {
			const unsigned char *p = ctx->src + (size_t)itemBegin * elemSize;
			const uint32_t baseWord = ctx->baseKeyWord;
			uint32_t diff = 0u;
			for ( i = itemBegin; i < itemEnd; ++i, p += elemSize ) {
				uint32_t keyWord;
				memcpy( &keyWord, p + sortOffset, sizeof( keyWord ) );
				diff |= ( keyWord ^ baseWord );
				++localHist[p[keyOff]];
			}
			ctx->chunkDiffs[c] = diff;
		} else {
			const unsigned char *keyPtr = ctx->src + (size_t)itemBegin * elemSize + keyOff;
			for ( i = itemBegin; i < itemEnd; ++i, keyPtr += elemSize ) {
				++localHist[*keyPtr];
			}
		}

		memcpy( ctx->histograms + (size_t)c * TR_DRAWSORT_RADIX_BINS, localHist, sizeof( localHist ) );
	}

	return 0;
}

static int R_DrawSortScatterChunks( uint32_t chunkBegin, uint32_t chunkEnd, void *context )
{
	const trDrawSortPassCtx_t *ctx = (const trDrawSortPassCtx_t *)context;
	uint32_t c;

	if ( !ctx || !ctx->src || !ctx->dst || !ctx->histograms || ctx->elemSize < sizeof( uint32_t ) ) {
		return -1;
	}
	if ( chunkBegin >= chunkEnd || chunkBegin >= ctx->chunkCount ) {
		return 0;
	}
	if ( chunkEnd > ctx->chunkCount ) {
		chunkEnd = ctx->chunkCount;
	}

	for ( c = chunkBegin; c < chunkEnd; ++c ) {
		uint32_t localIdx[TR_DRAWSORT_RADIX_BINS];
		uint32_t itemBegin = c * ctx->chunkSize;
		uint32_t itemEnd = itemBegin + ctx->chunkSize;

		if ( itemBegin >= ctx->count ) {
			continue;
		}
		if ( itemEnd > ctx->count ) {
			itemEnd = ctx->count;
		}

		memcpy( localIdx, ctx->histograms + (size_t)c * TR_DRAWSORT_RADIX_BINS, sizeof( localIdx ) );
		R_DrawSortScatterRange(
			ctx->src, ctx->dst,
			itemBegin, itemEnd,
			ctx->elemSize, ctx->sortOffset, ctx->byteOffset,
			localIdx );
	}

	return 0;
}

/* Deterministic owner-side exclusive prefix sum:
 * Outer loop by bin (0..255), inner loop by original chunk order (0..chunks-1).
 * Overwrites histograms[chunk * 256 + bin] in place with chunk's disjoint
 * destination base index for bin. Returns 1 if all items fell into a single
 * bin (identity permutation), 0 otherwise. */
static int R_DrawSortPrefixSum( uint32_t *histograms, uint32_t chunkCount, uint32_t totalCount )
{
	uint32_t running = 0u;
	uint32_t bin;
	int singleBin = 0;

	for ( bin = 0u; bin < TR_DRAWSORT_RADIX_BINS; ++bin ) {
		uint32_t binStart = running;
		uint32_t c;
		for ( c = 0u; c < chunkCount; ++c ) {
			uint32_t idx = c * TR_DRAWSORT_RADIX_BINS + bin;
			uint32_t cnt = histograms[idx];
			histograms[idx] = running;
			running += cnt;
		}
		if ( running - binStart == totalCount ) {
			singleBin = 1;
		}
	}

	return singleBin;
}

/* Single-scan fused 4-byte histogram serial sort:
 * Permuting records never changes the global byte histograms, so all four
 * 256-bin histograms are built in a single sequential read pass (4 KiB L1-hot),
 * eliminating 3 full-array histogram scans and skipping uniform bytes for free. */
static void R_DrawSortExecuteSerialFused(
	unsigned char **ioCurSrc,
	unsigned char **ioCurDst,
	uint32_t count,
	size_t elemSize,
	size_t sortOffset,
	const uint8_t passOrder[TR_DRAWSORT_PASSES],
	int disablePassSkip,
	uint32_t *outPassesExecuted )
{
	uint32_t counts[TR_DRAWSORT_PASSES][TR_DRAWSORT_RADIX_BINS];
	unsigned char *curSrc = *ioCurSrc;
	unsigned char *curDst = *ioCurDst;
	const unsigned char *p = curSrc + sortOffset;
	uint32_t i;
	uint32_t pass;
	uint32_t passesExecuted = 0u;

	memset( counts, 0, sizeof( counts ) );

	for ( i = 0u; i < count; ++i, p += elemSize ) {
		++counts[0][p[0]];
		++counts[1][p[1]];
		++counts[2][p[2]];
		++counts[3][p[3]];
	}

	for ( pass = 0u; pass < TR_DRAWSORT_PASSES; ++pass ) {
		const uint8_t byteOff = passOrder[pass];
		const uint32_t *hist = counts[byteOff];
		uint32_t offsets[TR_DRAWSORT_RADIX_BINS];
		uint32_t running = 0u;
		int singleBin = 0;

		for ( i = 0u; i < TR_DRAWSORT_RADIX_BINS; ++i ) {
			uint32_t cnt = hist[i];
			offsets[i] = running;
			running += cnt;
			if ( cnt == count ) {
				singleBin = 1;
			}
		}

		if ( !disablePassSkip && singleBin ) {
			continue;
		}

		R_DrawSortScatterRange( curSrc, curDst, 0u, count, elemSize, sortOffset, byteOff, offsets );
		{
			unsigned char *tmp = curSrc;
			curSrc = curDst;
			curDst = tmp;
		}
		passesExecuted++;
	}

	*ioCurSrc = curSrc;
	*ioCurDst = curDst;
	*outPassesExecuted = passesExecuted;
}

#define TR_DRAWSORT_STACK_HIST_CHUNKS 16u

static trDrawSortStatus_t R_DrawSortExecuteParallel(
	unsigned char **ioCurSrc,
	unsigned char **ioCurDst,
	uint32_t count,
	size_t elemSize,
	size_t sortOffset,
	const uint8_t passOrder[TR_DRAWSORT_PASSES],
	uint32_t chunkSize,
	uint32_t chunkCount,
	int disablePassSkip,
	trDrawSortDispatchRange_t dispatchRange,
	void *dispatchUser,
	int *outUsedParallel,
	int *outUsedFallback,
	uint32_t *outPassesExecuted,
	uint32_t *outBarriersExecuted )
{
	uint32_t histogramsStack[TR_DRAWSORT_STACK_HIST_CHUNKS * TR_DRAWSORT_RADIX_BINS];
	uint32_t *histograms = histogramsStack;
	uint32_t *heapHistograms = NULL;
	uint32_t chunkDiffs[TR_DRAWSORT_MAX_CHUNKS];
	unsigned char diffBytes[TR_DRAWSORT_PASSES];
	uint32_t baseKeyWord = 0u;
	unsigned char *curSrc = *ioCurSrc;
	unsigned char *curDst = *ioCurDst;
	int haveDiffBytes = 0;
	int fellBackToSerial = 0;
	int usedParallel = 0;
	int usedFallback = 0;
	uint32_t passesExecuted = 0u;
	uint32_t barriersExecuted = 0u;
	uint32_t pass;

	if ( chunkCount > TR_DRAWSORT_STACK_HIST_CHUNKS ) {
		heapHistograms = (uint32_t *)malloc(
			(size_t)chunkCount * TR_DRAWSORT_RADIX_BINS * sizeof( uint32_t ) );
		if ( !heapHistograms ) {
			return TR_DRAWSORT_ERR_ALLOC;
		}
		histograms = heapHistograms;
	}

	memset( diffBytes, 0xFF, sizeof( diffBytes ) );
	memcpy( &baseKeyWord, curSrc + sortOffset, sizeof( baseKeyWord ) );

	for ( pass = 0u; pass < TR_DRAWSORT_PASSES; ++pass ) {
		const uint8_t byteOff = passOrder[pass];
		trDrawSortPassCtx_t passCtx;
		int rc;
		int isSingleBin;

		if ( !disablePassSkip && haveDiffBytes && diffBytes[byteOff] == 0u ) {
			continue;
		}

		if ( fellBackToSerial ) {
			R_DrawSortSerialPass( curSrc, curDst, count, elemSize, sortOffset, byteOff );
			{
				unsigned char *tmp = curSrc;
				curSrc = curDst;
				curDst = tmp;
			}
			passesExecuted++;
			continue;
		}

		memset( &passCtx, 0, sizeof( passCtx ) );
		passCtx.src = curSrc;
		passCtx.dst = curDst;
		passCtx.histograms = histograms;
		passCtx.chunkDiffs = ( pass == 0u && !disablePassSkip ) ? chunkDiffs : NULL;
		passCtx.baseKeyWord = baseKeyWord;
		passCtx.count = count;
		passCtx.chunkSize = chunkSize;
		passCtx.chunkCount = chunkCount;
		passCtx.elemSize = elemSize;
		passCtx.sortOffset = sortOffset;
		passCtx.byteOffset = byteOff;

		/* Phase 1: parallel private 256-bin histograms per chunk + join. */
		rc = dispatchRange(
			chunkCount, 1u,
			R_DrawSortHistogramChunks, &passCtx,
			dispatchUser );
		barriersExecuted++;
		if ( rc != 0 ) {
			/* curSrc is completely intact: finish this and remaining passes serially. */
			fellBackToSerial = 1;
			usedFallback = 1;
			R_DrawSortSerialPass( curSrc, curDst, count, elemSize, sortOffset, byteOff );
			{
				unsigned char *tmp = curSrc;
				curSrc = curDst;
				curDst = tmp;
			}
			passesExecuted++;
			continue;
		}

		if ( passCtx.chunkDiffs ) {
			uint32_t totalDiff = 0u;
			uint32_t c;
			for ( c = 0u; c < chunkCount; ++c ) {
				totalDiff |= chunkDiffs[c];
			}
			memcpy( diffBytes, &totalDiff, TR_DRAWSORT_PASSES );
			haveDiffBytes = 1;
		}

		/* Phase 2: owner-side deterministic prefix sum (bin, then chunk order). */
		isSingleBin = R_DrawSortPrefixSum( histograms, chunkCount, count );
		if ( !disablePassSkip && isSingleBin ) {
			/* All elements share this byte value: scatter would be identity. */
			usedParallel = 1;
			continue;
		}

		/* Phase 3: parallel stable scatter to disjoint destination spans + join. */
		rc = dispatchRange(
			chunkCount, 1u,
			R_DrawSortScatterChunks, &passCtx,
			dispatchUser );
		barriersExecuted++;
		if ( rc != 0 ) {
			/* curSrc is still intact: redo this pass serially over partial curDst. */
			fellBackToSerial = 1;
			usedFallback = 1;
			R_DrawSortSerialPass( curSrc, curDst, count, elemSize, sortOffset, byteOff );
			{
				unsigned char *tmp = curSrc;
				curSrc = curDst;
				curDst = tmp;
			}
			passesExecuted++;
			continue;
		}

		usedParallel = 1;
		passesExecuted++;
		{
			unsigned char *tmp = curSrc;
			curSrc = curDst;
			curDst = tmp;
		}
	}

	free( heapHistograms );

	*ioCurSrc = curSrc;
	*ioCurDst = curDst;
	*outUsedParallel = usedFallback ? 0 : usedParallel;
	*outUsedFallback = usedFallback;
	*outPassesExecuted = passesExecuted;
	*outBarriersExecuted = barriersExecuted;
	return TR_DRAWSORT_OK;
}

trDrawSortStatus_t R_DrawSortExecute(
	const trDrawSortDesc_t *desc,
	const trDrawSortOptions_t *options )
{
	unsigned char stackScratch[TR_DRAWSORT_STACK_SCRATCH_BYTES];
	uint8_t passOrder[TR_DRAWSORT_PASSES];
	size_t totalBytes = 0u;
	trDrawSortStatus_t status;
	unsigned char *scratchBuf = NULL;
	unsigned char *heapScratch = NULL;
	unsigned char *curSrc;
	unsigned char *curDst;
	int usedParallel = 0;
	int usedFallback = 0;
	int disablePassSkip = ( options && options->disablePassSkip ) ? 1 : 0;
	uint32_t chosenGrain = 0u;
	uint32_t chosenChunks = 0u;
	uint32_t passesExecuted = 0u;
	uint32_t barriersExecuted = 0u;
	int tryParallel;

	if ( options ) {
		if ( options->outUsedParallel ) {
			*options->outUsedParallel = 0;
		}
		if ( options->outUsedFallback ) {
			*options->outUsedFallback = 0;
		}
		if ( options->outChosenGrain ) {
			*options->outChosenGrain = 0u;
		}
		if ( options->outChosenChunks ) {
			*options->outChosenChunks = 0u;
		}
		if ( options->outPassesExecuted ) {
			*options->outPassesExecuted = 0u;
		}
		if ( options->outBarriersExecuted ) {
			*options->outBarriersExecuted = 0u;
		}
	}

	status = R_DrawSortValidateDesc( desc, &totalBytes );
	if ( status != TR_DRAWSORT_OK ) {
		return status;
	}

	if ( desc->count <= 1u ) {
		return TR_DRAWSORT_OK;
	}

	R_DrawSortPassByteOrder( desc->endian, passOrder );

	/* Acquire view/call-scoped scratch (never static mutable storage). */
	if ( desc->scratch && desc->scratchBytes >= totalBytes ) {
		scratchBuf = (unsigned char *)desc->scratch;
	} else if ( totalBytes <= sizeof( stackScratch ) ) {
		scratchBuf = stackScratch;
	} else {
		heapScratch = (unsigned char *)malloc( totalBytes );
		if ( !heapScratch ) {
			return TR_DRAWSORT_ERR_ALLOC;
		}
		scratchBuf = heapScratch;
	}

	curSrc = (unsigned char *)desc->surfs;
	curDst = scratchBuf;

	tryParallel = ( options && options->allowParallel && options->dispatchRange &&
		desc->count >= options->minParallelSurfs ) ? 1 : 0;

	if ( tryParallel ) {
		uint32_t chunkCount = 0u;
		uint32_t chunkSize = R_DrawSortChooseChunkPlan(
			desc->count, options->grain, options->workerCount, &chunkCount );

		if ( chunkCount >= 2u ) {
			trDrawSortStatus_t parStatus;
			chosenGrain = chunkSize;
			chosenChunks = chunkCount;
			parStatus = R_DrawSortExecuteParallel(
				&curSrc, &curDst,
				desc->count, desc->elemSize, desc->sortOffset,
				passOrder, chunkSize, chunkCount, disablePassSkip,
				options->dispatchRange, options->dispatchUser,
				&usedParallel, &usedFallback,
				&passesExecuted, &barriersExecuted );
			if ( parStatus != TR_DRAWSORT_OK ) {
				/* Histogram allocation failed: fall back deterministically to serial. */
				usedFallback = 1;
				tryParallel = 0;
			}
		} else {
			tryParallel = 0;
		}
	}

	if ( !tryParallel ) {
		R_DrawSortExecuteSerialFused(
			&curSrc, &curDst,
			desc->count, desc->elemSize, desc->sortOffset,
			passOrder, disablePassSkip, &passesExecuted );
	}

	/* If an odd number of passes executed, final sorted output resides in scratch. */
	if ( curSrc != (unsigned char *)desc->surfs ) {
		memcpy( desc->surfs, curSrc, totalBytes );
	}

	free( heapScratch );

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
		if ( options->outChosenChunks ) {
			*options->outChosenChunks = chosenChunks;
		}
		if ( options->outPassesExecuted ) {
			*options->outPassesExecuted = passesExecuted;
		}
		if ( options->outBarriersExecuted ) {
			*options->outBarriersExecuted = barriersExecuted;
		}
	}

	return TR_DRAWSORT_OK;
}

/* =========================================================================
 * Independent exact 4-pass serial reference (mirrors original R_RadixSort)
 * ========================================================================= */
trDrawSortStatus_t R_DrawSortSerialReference( const trDrawSortDesc_t *desc )
{
	unsigned char stackScratch[TR_DRAWSORT_STACK_SCRATCH_BYTES];
	uint8_t passOrder[TR_DRAWSORT_PASSES];
	size_t totalBytes = 0u;
	trDrawSortStatus_t status;
	unsigned char *scratchBuf = NULL;
	unsigned char *heapScratch = NULL;

	status = R_DrawSortValidateDesc( desc, &totalBytes );
	if ( status != TR_DRAWSORT_OK ) {
		return status;
	}

	if ( desc->count <= 1u ) {
		return TR_DRAWSORT_OK;
	}

	R_DrawSortPassByteOrder( desc->endian, passOrder );

	if ( desc->scratch && desc->scratchBytes >= totalBytes ) {
		scratchBuf = (unsigned char *)desc->scratch;
	} else if ( totalBytes <= sizeof( stackScratch ) ) {
		scratchBuf = stackScratch;
	} else {
		heapScratch = (unsigned char *)malloc( totalBytes );
		if ( !heapScratch ) {
			return TR_DRAWSORT_ERR_ALLOC;
		}
		scratchBuf = heapScratch;
	}

	R_DrawSortSerialPass( (const unsigned char *)desc->surfs, scratchBuf,
		desc->count, desc->elemSize, desc->sortOffset, passOrder[0] );
	R_DrawSortSerialPass( scratchBuf, (unsigned char *)desc->surfs,
		desc->count, desc->elemSize, desc->sortOffset, passOrder[1] );
	R_DrawSortSerialPass( (const unsigned char *)desc->surfs, scratchBuf,
		desc->count, desc->elemSize, desc->sortOffset, passOrder[2] );
	R_DrawSortSerialPass( scratchBuf, (unsigned char *)desc->surfs,
		desc->count, desc->elemSize, desc->sortOffset, passOrder[3] );

	free( heapScratch );
	return TR_DRAWSORT_OK;
}

const char *R_DrawSortStatusString( trDrawSortStatus_t status )
{
	switch ( status ) {
	case TR_DRAWSORT_OK:
		return "ok";
	case TR_DRAWSORT_ERR_NULL_PTR:
		return "null buffer";
	case TR_DRAWSORT_ERR_INVALID_LAYOUT:
		return "invalid draw-surface layout";
	case TR_DRAWSORT_ERR_OVERFLOW:
		return "surface count or byte size overflow";
	case TR_DRAWSORT_ERR_ALIASING:
		return "overlapping surface and scratch buffers";
	case TR_DRAWSORT_ERR_ALLOC:
		return "view scratch allocation failed";
	case TR_DRAWSORT_ERR_DISPATCH:
		return "range dispatch failed";
	default:
		return "unknown error";
	}
}

void R_DrawSortStatsReset( trDrawSortStats_t *stats )
{
	if ( !stats ) {
		return;
	}
	memset( stats, 0, sizeof( *stats ) );
}

void R_DrawSortStatsRecord( trDrawSortStats_t *stats,
	uint32_t count, int usedParallel, int usedFallback,
	uint32_t passesExecuted, uint32_t barriersExecuted, uint64_t elapsedUs )
{
	int bucket;

	if ( !stats ) {
		return;
	}

	if ( stats->totalCalls == 0u || (uint64_t)count < stats->minSurfs ) {
		stats->minSurfs = (uint64_t)count;
	}
	if ( (uint64_t)count > stats->maxSurfs ) {
		stats->maxSurfs = (uint64_t)count;
	}

	stats->totalCalls++;
	stats->totalSurfs += (uint64_t)count;
	stats->totalTimeUs += elapsedUs;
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

	if ( passesExecuted > TR_DRAWSORT_PASSES ) {
		passesExecuted = TR_DRAWSORT_PASSES;
	}
	stats->passesExecuted += (uint64_t)passesExecuted;
	if ( count > 1u ) {
		stats->passesSkipped += (uint64_t)( TR_DRAWSORT_PASSES - passesExecuted );
	}
	stats->barriersExecuted += (uint64_t)barriersExecuted;

	if ( count <= 256u ) {
		bucket = TR_DRAWSORT_BUCKET_LE_256;
	} else if ( count <= 1024u ) {
		bucket = TR_DRAWSORT_BUCKET_LE_1024;
	} else if ( count <= 4096u ) {
		bucket = TR_DRAWSORT_BUCKET_LE_4096;
	} else if ( count <= 16384u ) {
		bucket = TR_DRAWSORT_BUCKET_LE_16384;
	} else if ( count <= 65536u ) {
		bucket = TR_DRAWSORT_BUCKET_LE_65536;
	} else {
		bucket = TR_DRAWSORT_BUCKET_GT_65536;
	}
	stats->buckets[bucket]++;
}

void R_DrawSortStatsFormatText( const trDrawSortStats_t *stats,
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
		"DrawSort stats (%s): calls=%" PRIu64 " (parallel=%" PRIu64 ", serial=%" PRIu64 ", fallback=%" PRIu64 ") "
		"| surfs=%" PRIu64 " (min=%" PRIu64 ", max=%" PRIu64 ") "
		"| passes=%" PRIu64 " (skipped=%" PRIu64 ") barriers=%" PRIu64 " "
		"| time_us=%" PRIu64 " (parallel=%" PRIu64 ", serial=%" PRIu64 ") "
		"| buckets(<=256:%" PRIu64 ", <=1024:%" PRIu64 ", <=4096:%" PRIu64 ", <=16384:%" PRIu64 ", <=65536:%" PRIu64 ", >65536:%" PRIu64 ")",
		backend ? backend : "unknown",
		stats->totalCalls,
		stats->parallelCalls,
		stats->serialCalls,
		stats->fallbackCalls,
		stats->totalSurfs,
		stats->minSurfs,
		stats->maxSurfs,
		stats->passesExecuted,
		stats->passesSkipped,
		stats->barriersExecuted,
		stats->totalTimeUs,
		stats->parallelTimeUs,
		stats->serialTimeUs,
		stats->buckets[TR_DRAWSORT_BUCKET_LE_256],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_1024],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_4096],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_16384],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_65536],
		stats->buckets[TR_DRAWSORT_BUCKET_GT_65536] );
}

void R_DrawSortStatsFormatJson( const trDrawSortStats_t *stats,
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
		"{\"backend\":\"%s\",\"calls\":%" PRIu64 ",\"parallel_calls\":%" PRIu64 ","
		"\"serial_calls\":%" PRIu64 ",\"fallback_calls\":%" PRIu64 ","
		"\"total_surfs\":%" PRIu64 ",\"min_surfs\":%" PRIu64 ",\"max_surfs\":%" PRIu64 ","
		"\"passes_executed\":%" PRIu64 ",\"passes_skipped\":%" PRIu64 ",\"barriers_executed\":%" PRIu64 ","
		"\"total_time_us\":%" PRIu64 ",\"parallel_time_us\":%" PRIu64 ",\"serial_time_us\":%" PRIu64 ","
		"\"buckets\":{\"le_256\":%" PRIu64 ",\"le_1024\":%" PRIu64 ",\"le_4096\":%" PRIu64 ","
		"\"le_16384\":%" PRIu64 ",\"le_65536\":%" PRIu64 ",\"gt_65536\":%" PRIu64 "}}",
		backend ? backend : "unknown",
		stats->totalCalls,
		stats->parallelCalls,
		stats->serialCalls,
		stats->fallbackCalls,
		stats->totalSurfs,
		stats->minSurfs,
		stats->maxSurfs,
		stats->passesExecuted,
		stats->passesSkipped,
		stats->barriersExecuted,
		stats->totalTimeUs,
		stats->parallelTimeUs,
		stats->serialTimeUs,
		stats->buckets[TR_DRAWSORT_BUCKET_LE_256],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_1024],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_4096],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_16384],
		stats->buckets[TR_DRAWSORT_BUCKET_LE_65536],
		stats->buckets[TR_DRAWSORT_BUCKET_GT_65536] );
}
