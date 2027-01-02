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
#ifndef FNTECH3_TR_IMAGE_RESAMPLE_H
#define FNTECH3_TR_IMAGE_RESAMPLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stack-allocated table capacity on the owner (4096 * 4 * 2 = 32 KiB).
 * Covers current renderer MAX_TEXTURE_SIZE (2048) and 4096-wide images with
 * zero heap allocation. Larger widths up to TR_RESAMPLE_HARD_MAX_DIM remain
 * supported via caller storage or a single owner-side allocation before
 * dispatch. */
#define TR_RESAMPLE_INLINE_MAX_WIDTH 4096

/* Absolute dimension ceiling for 16.16 fixed-point horizontal stepping and
 * exact IEEE-754 double quarter-pixel row addressing without overflow. */
#define TR_RESAMPLE_HARD_MAX_DIM 32768

/* Default minimum output pixel count before parallel row dispatch is tried.
 * Tuned from dispatch-cost vs pixel-count crossover sweeps. */
#define TR_RESAMPLE_DEFAULT_MIN_PARALLEL_PIXELS 65536u

typedef enum {
	TR_RESAMPLE_OK = 0,
	TR_RESAMPLE_ERR_NULL_PTR,
	TR_RESAMPLE_ERR_INVALID_DIMS,
	TR_RESAMPLE_ERR_MAX_WIDTH,
	TR_RESAMPLE_ERR_INVALID_STRIDE,
	TR_RESAMPLE_ERR_OVERFLOW,
	TR_RESAMPLE_ERR_ALIASING,
	TR_RESAMPLE_ERR_ALLOC,
	TR_RESAMPLE_ERR_DISPATCH
} trResampleStatus_t;

typedef struct trResampleDesc_s {
	const unsigned char *in;
	int                  inWidth;
	int                  inHeight;
	int                  inStridePixels;  /* 0 => contiguous (inWidth) */
	unsigned char       *out;
	int                  outWidth;
	int                  outHeight;
	int                  outStridePixels; /* 0 => contiguous (outWidth) */
	int                  maxOutWidth;     /* 0 => TR_RESAMPLE_HARD_MAX_DIM */
} trResampleDesc_t;

/* Validated, read-only plan prepared once on the owner before dispatch.
 * Workers read only from this plan and write disjoint contiguous output rows. */
typedef struct trResamplePlan_s {
	const unsigned char *in;
	unsigned char       *out;
	int                  inWidth;
	int                  inHeight;
	int                  outWidth;
	int                  outHeight;
	size_t               inStrideBytes;
	size_t               outStrideBytes;
	uint32_t            *p1;
	uint32_t            *p2;
	int                  ownsTables;
} trResamplePlan_t;

/* Pure worker-safe range callback over half-open row range [rowBegin, rowEnd).
 * Returns 0 on success, non-zero on failure. Must not touch engine globals. */
typedef int (*trResampleRangeCallback_t)( uint32_t rowBegin, uint32_t rowEnd, void *context );

/* Synchronous range dispatcher hook (wired to the engine's single shared job
 * pool via refimport_t, or to a test runner). Must complete all rows in
 * [0, rowCount) before returning. Returning non-zero requests serial fallback. */
typedef int (*trResampleDispatchRange_t)( uint32_t rowCount, uint32_t rowGrain,
	trResampleRangeCallback_t callback, void *context, void *dispatchUser );

typedef struct trResampleOptions_s {
	int                       allowParallel;     /* 0 = serial only */
	uint64_t                  minParallelPixels; /* threshold on outWidth * outHeight */
	uint32_t                  rowGrain;          /* 0 = automatic grain */
	trResampleDispatchRange_t dispatchRange;     /* optional; NULL => serial */
	void                     *dispatchUser;
	int                      *outUsedParallel;   /* optional diagnostic output */
	int                      *outUsedFallback;   /* optional diagnostic output */
	uint32_t                 *outChosenGrain;    /* optional diagnostic output */
} trResampleOptions_t;

enum {
	TR_RESAMPLE_BUCKET_LE_64 = 0,   /* <= 64x64     (4,096 px) */
	TR_RESAMPLE_BUCKET_LE_256 = 1,  /* <= 256x256   (65,536 px) */
	TR_RESAMPLE_BUCKET_LE_512 = 2,  /* <= 512x512   (262,144 px) */
	TR_RESAMPLE_BUCKET_LE_1024 = 3, /* <= 1024x1024 (1,048,576 px) */
	TR_RESAMPLE_BUCKET_LE_2048 = 4, /* <= 2048x2048 (4,194,304 px) */
	TR_RESAMPLE_BUCKET_GT_2048 = 5, /* >  2048x2048 */
	TR_RESAMPLE_BUCKET_COUNT = 6
};

typedef struct trResampleStats_s {
	uint64_t totalCalls;
	uint64_t parallelCalls;
	uint64_t serialCalls;
	uint64_t fallbackCalls;
	uint64_t upscaleCalls;
	uint64_t downscaleCalls;
	uint64_t mixedScaleCalls;
	uint64_t totalInPixels;
	uint64_t totalOutPixels;
	uint64_t totalTimeUs;
	uint64_t parallelTimeUs;
	uint64_t serialTimeUs;
	uint64_t minOutPixels;
	uint64_t maxOutPixels;
	int      maxInWidth;
	int      maxInHeight;
	int      maxOutWidth;
	int      maxOutHeight;
	uint64_t buckets[TR_RESAMPLE_BUCKET_COUNT];
} trResampleStats_t;

/* Validate dimensions, strides, byte-size overflows, and buffer separation on
 * the owner, then precompute the two column-offset tables p1 and p2 once.
 * If p1Storage/p2Storage are non-NULL and storageCapacity >= (size_t)outWidth,
 * those caller buffers are used with zero allocation. */
trResampleStatus_t R_ResampleTexturePrepare(
	const trResampleDesc_t *desc,
	uint32_t *p1Storage,
	uint32_t *p2Storage,
	size_t storageCapacity,
	trResamplePlan_t *outPlan );

/* Release any owner-allocated offset tables in plan. Idempotent. */
void R_ResampleTextureCleanup( trResamplePlan_t *plan );

/* Worker-safe row kernel processing [rowBegin, rowEnd) using absolute row
 * indices and the exact quarter-pixel integer-averaging filter. */
int R_ResampleTextureRows( uint32_t rowBegin, uint32_t rowEnd, void *context );

/* Choose an automatic row grain scaled by output width so both wide and tall
 * images produce balanced chunks. */
uint32_t R_ResampleTextureChooseGrain( int outWidth, int outHeight );

/* Full validated execution: owner-side validation + table precomputation,
 * synchronous parallel row dispatch when enabled and above threshold (with
 * automatic serial fallback on dispatch failure), and cleanup before return. */
trResampleStatus_t R_ResampleTextureExecute(
	const trResampleDesc_t *desc,
	const trResampleOptions_t *options );

/* Independent exact serial reference matching the original GLx and Vulkan
 * ResampleTexture loops byte-for-byte. */
trResampleStatus_t R_ResampleTextureSerialReference( const trResampleDesc_t *desc );

const char *R_ResampleTextureStatusString( trResampleStatus_t status );

void R_ResampleStatsReset( trResampleStats_t *stats );
void R_ResampleStatsRecord( trResampleStats_t *stats,
	int inWidth, int inHeight, int outWidth, int outHeight,
	int usedParallel, int usedFallback, uint64_t elapsedUs );
void R_ResampleStatsFormatText( const trResampleStats_t *stats, int numImages,
	const char *backend, char *buf, size_t bufSize );
void R_ResampleStatsFormatJson( const trResampleStats_t *stats, int numImages,
	const char *backend, char *buf, size_t bufSize );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_TR_IMAGE_RESAMPLE_H */
