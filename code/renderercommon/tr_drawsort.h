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
#ifndef FNTECH3_TR_DRAWSORT_H
#define FNTECH3_TR_DRAWSORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Radix geometry matching the original 4-byte LSD stable draw-surface sort. */
#define TR_DRAWSORT_RADIX_BINS 256u
#define TR_DRAWSORT_PASSES     4u

/* Hard cap on parallel chunks per pass.
 * 64 chunks * 256 bins * 4 bytes = 64 KiB histogram table (1024 B / chunk,
 * an exact multiple of 64-byte cache lines for zero false sharing). */
#define TR_DRAWSORT_MAX_CHUNKS 64u

/* Call-scoped stack scratch capacity in bytes (32 KiB: covers up to 2,730
 * 12-byte x86 drawSurf_t entries or 1,365 24-byte x64 entries with zero
 * heap allocation). Larger views use caller-supplied scratch or a single
 * owner-scoped allocation freed before return. */
#define TR_DRAWSORT_STACK_SCRATCH_BYTES ( 32u * 1024u )

/* Default minimum draw-surface count before parallel radix sort is attempted.
 * Calibrated from the 4-worker multi-barrier crossover measured in
 * drawsort_tests --bench (parallel wins at >= 32,768 drawsurfs). */
#define TR_DRAWSORT_DEFAULT_MIN_PARALLEL_SURFS 32768u

typedef enum {
	TR_DRAWSORT_OK = 0,
	TR_DRAWSORT_ERR_NULL_PTR,
	TR_DRAWSORT_ERR_INVALID_LAYOUT,
	TR_DRAWSORT_ERR_OVERFLOW,
	TR_DRAWSORT_ERR_ALIASING,
	TR_DRAWSORT_ERR_ALLOC,
	TR_DRAWSORT_ERR_DISPATCH
} trDrawSortStatus_t;

typedef enum {
	TR_DRAWSORT_ENDIAN_HOST   = 0,
	TR_DRAWSORT_ENDIAN_LITTLE = 1,
	TR_DRAWSORT_ENDIAN_BIG    = 2
} trDrawSortEndian_t;

typedef struct trDrawSortDesc_s {
	void              *surfs;        /* In-place draw-surface array to sort */
	uint32_t           count;        /* Number of draw-surface records */
	size_t             elemSize;     /* sizeof(drawSurf_t) */
	size_t             sortOffset;   /* offsetof(drawSurf_t, sort); 4-byte uint32 key */
	void              *scratch;      /* Optional view/call-scoped scratch buffer */
	size_t             scratchBytes; /* Byte capacity of scratch (0 if scratch == NULL) */
	trDrawSortEndian_t endian;       /* TR_DRAWSORT_ENDIAN_HOST (0) in production */
} trDrawSortDesc_t;

/* Worker-safe range callback over half-open chunk index range [begin, end).
 * Returns 0 on success or non-zero on failure. Must not touch engine globals. */
typedef int (*trDrawSortRangeCallback_t)( uint32_t begin, uint32_t end, void *context );

/* Synchronous range dispatcher hook (wired to the engine's single shared job
 * pool via refimport_t::Jobs_RunRangeSync, or to a test runner). Must join
 * all chunks in [0, rangeCount) before returning. Returning non-zero triggers
 * deterministic serial fallback from the intact source buffer. */
typedef int (*trDrawSortDispatchRange_t)( uint32_t rangeCount, uint32_t rangeGrain,
	trDrawSortRangeCallback_t callback, void *context, void *dispatchUser );

typedef struct trDrawSortOptions_s {
	int                        allowParallel;      /* 0 = serial only */
	uint32_t                   minParallelSurfs;   /* threshold on count */
	uint32_t                   grain;              /* items per chunk; 0 = automatic */
	uint32_t                   workerCount;        /* active worker hint; 0 = default 4 */
	int                        disablePassSkip;    /* 0 = skip uniform bytes; 1 = force all 4 passes */
	trDrawSortDispatchRange_t  dispatchRange;      /* optional; NULL => serial */
	void                      *dispatchUser;
	int                       *outUsedParallel;    /* optional diagnostic output */
	int                       *outUsedFallback;    /* optional diagnostic output */
	uint32_t                  *outChosenGrain;     /* optional diagnostic output */
	uint32_t                  *outChosenChunks;    /* optional diagnostic output */
	uint32_t                  *outPassesExecuted;  /* optional diagnostic output (0..4) */
	uint32_t                  *outBarriersExecuted;/* optional diagnostic output (0..8) */
} trDrawSortOptions_t;

enum {
	TR_DRAWSORT_BUCKET_LE_256   = 0,
	TR_DRAWSORT_BUCKET_LE_1024  = 1,
	TR_DRAWSORT_BUCKET_LE_4096  = 2,
	TR_DRAWSORT_BUCKET_LE_16384 = 3,
	TR_DRAWSORT_BUCKET_LE_65536 = 4,
	TR_DRAWSORT_BUCKET_GT_65536 = 5,
	TR_DRAWSORT_BUCKET_COUNT    = 6
};

typedef struct trDrawSortStats_s {
	uint64_t totalCalls;
	uint64_t parallelCalls;
	uint64_t serialCalls;
	uint64_t fallbackCalls;
	uint64_t totalSurfs;
	uint64_t minSurfs;
	uint64_t maxSurfs;
	uint64_t totalTimeUs;
	uint64_t parallelTimeUs;
	uint64_t serialTimeUs;
	uint64_t passesExecuted;
	uint64_t passesSkipped;
	uint64_t barriersExecuted;
	uint64_t buckets[TR_DRAWSORT_BUCKET_COUNT];
} trDrawSortStats_t;

/* Resolve the exact 4-byte LSD-to-MSD byte-offset order for the chosen
 * endianness (little-endian: 0,1,2,3; big-endian: 3,2,1,0). */
void R_DrawSortPassByteOrder( trDrawSortEndian_t endian, uint8_t outByteOrder[TR_DRAWSORT_PASSES] );

/* Choose chunk size (items/chunk) and chunk count for parallel radix sort. */
uint32_t R_DrawSortChooseChunkPlan( uint32_t count, uint32_t requestedGrain,
	uint32_t workerCount, uint32_t *outChunkCount );

/* Execute stable 32-bit radix sort using call/view-scoped storage (zero static
 * mutable scratch). Uses parallel private histograms + deterministic prefix
 * sum + disjoint stable scatter when enabled and above threshold, with
 * deterministic serial fallback on dispatch failure. */
trDrawSortStatus_t R_DrawSortExecute(
	const trDrawSortDesc_t *desc,
	const trDrawSortOptions_t *options );

/* Independent exact 4-pass serial reference matching the original GLx and
 * Vulkan R_RadixSort loops byte-for-byte with call-scoped scratch. */
trDrawSortStatus_t R_DrawSortSerialReference( const trDrawSortDesc_t *desc );

const char *R_DrawSortStatusString( trDrawSortStatus_t status );

void R_DrawSortStatsReset( trDrawSortStats_t *stats );
void R_DrawSortStatsRecord( trDrawSortStats_t *stats,
	uint32_t count, int usedParallel, int usedFallback,
	uint32_t passesExecuted, uint32_t barriersExecuted, uint64_t elapsedUs );
void R_DrawSortStatsFormatText( const trDrawSortStats_t *stats,
	const char *backend, char *buf, size_t bufSize );
void R_DrawSortStatsFormatJson( const trDrawSortStats_t *stats,
	const char *backend, char *buf, size_t bufSize );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_TR_DRAWSORT_H */
