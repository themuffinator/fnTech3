/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#ifndef FNTECH3_CLIENT_CL_CAPTURE_JOBS_H
#define FNTECH3_CLIENT_CL_CAPTURE_JOBS_H

/*
 * Bounded engine-owned capture encoding pipeline (JOB-09).
 *
 * Pure C public interface; all C++17 containers, synchronization, and
 * libjpeg-turbo private error/destination managers remain private inside
 * cl_capture_jobs.cpp.
 *
 * Ownership & safety invariants:
 *   - Readback, watermark decisions, naming, path validation, file writes,
 *     viewpos sidecars, console acknowledgements, and AVI indexing remain
 *     strictly on the engine owner thread in exact captureId order.
 *   - Asynchronous jobs operate exclusively on engine-owned pixel copies
 *     inside a strictly bounded ring buffer (never borrowed renderer memory).
 *   - Workers invoke reentrant codecs with private setjmp error handling
 *     and never touch engine globals, cvars, va(), Hunk/Zone, FS_*, or
 *     Com_Error.
 *   - When the bounded queue or byte budget is full, preceding completed
 *     results are drained first; if still full, preceding in-flight items
 *     are drained in order and the new frame falls back cleanly to
 *     synchronous encoding (never dropping a requested frame or recording).
 *   - Callers requiring immediate file presence (thumbnail saves, saveshots,
 *     levelshots, cubemap faces, clipboard BMP, immediate screenshot users)
 *     pass CL_CAPTURE_FLAG_IMMEDIATE_SYNC and execute synchronously.
 */

#include <stddef.h>
#include <stdint.h>

#include "../qcommon/jobs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CL_CAPTURE_DEFAULT_MAX_PENDING      4u
#define CL_CAPTURE_HARD_MAX_PENDING         32u
#define CL_CAPTURE_DEFAULT_MAX_BYTES        ( 32u * 1024u * 1024u )
#define CL_CAPTURE_MIN_MAX_BYTES            ( 1u * 1024u * 1024u )
#define CL_CAPTURE_HARD_MAX_BYTES           ( 128u * 1024u * 1024u )
#define CL_CAPTURE_DEFAULT_ROW_MIN_PIXELS   262144u /* 512x512 */
#define CL_CAPTURE_MAX_PATH_BYTES           256u
#define CL_CAPTURE_ERROR_MSG_BYTES          256u

typedef enum clCaptureCodec_e {
	CL_CAPTURE_CODEC_RAW_BGR24 = 0, /* Uncompressed 4-byte-padded BGR24 (AVI / pipe) */
	CL_CAPTURE_CODEC_MJPEG,         /* Motion-JPEG frame buffer (AVI) */
	CL_CAPTURE_CODEC_JPEG_FILE,     /* Standalone JPEG screenshot */
	CL_CAPTURE_CODEC_PNG_FILE,      /* Standalone uncompressed-IDAT PNG screenshot */
	CL_CAPTURE_CODEC_TGA_FILE,      /* Standalone 24-bit uncompressed TGA screenshot */
	CL_CAPTURE_CODEC_BMP_FILE       /* Standalone 24-bit uncompressed BMP screenshot */
} clCaptureCodec_t;

typedef enum clCaptureSubmitFlags_e {
	CL_CAPTURE_FLAG_NONE           = 0u,
	CL_CAPTURE_FLAG_IMMEDIATE_SYNC = ( 1u << 0 ), /* Must complete & write before returning */
	CL_CAPTURE_FLAG_ROW_PARALLEL   = ( 1u << 1 )  /* Allow parallel row conversion on sync paths */
} clCaptureSubmitFlags_t;

typedef enum clCaptureSubmitResult_e {
	CL_CAPTURE_SUBMIT_SYNC_OK       = 0,  /* Completed and committed synchronously */
	CL_CAPTURE_SUBMIT_QUEUED_ASYNC  = 1,  /* Copied to owned ring and dispatched async */
	CL_CAPTURE_SUBMIT_ERR_INVALID   = -1, /* Malformed arguments / dimensions / overflow */
	CL_CAPTURE_SUBMIT_ERR_ENCODE    = -2, /* Synchronous encode failure */
	CL_CAPTURE_SUBMIT_ERR_WRITE     = -3, /* Owner sink write failure */
	CL_CAPTURE_SUBMIT_ERR_OOM       = -4, /* Allocation failure */
	CL_CAPTURE_SUBMIT_ERR_THREAD    = -5  /* Called from worker/kernel context */
} clCaptureSubmitResult_t;

typedef enum clCaptureFallbackReason_e {
	CL_CAPTURE_FALLBACK_NONE = 0,
	CL_CAPTURE_FALLBACK_DISABLED,
	CL_CAPTURE_FALLBACK_ZERO_WORKERS,
	CL_CAPTURE_FALLBACK_IMMEDIATE_REQUIRED,
	CL_CAPTURE_FALLBACK_QUEUE_FULL,
	CL_CAPTURE_FALLBACK_BUDGET_FULL,
	CL_CAPTURE_FALLBACK_POOL_PRESSURE,
	CL_CAPTURE_FALLBACK_SCOPE_CLOSED
} clCaptureFallbackReason_t;

typedef struct clCaptureImageDesc_s {
	uint32_t width;
	uint32_t height;
	uint32_t srcStrideBytes;   /* Bytes per input row (>= width * 3) */
	uint32_t dstLinePadAlign;  /* Line alignment for RAW_BGR24 / BMP (e.g. 4); 0 -> default */
	int      quality;          /* 1..100 for MJPEG / JPEG_FILE */
	int      flipVertical;     /* 1 = bottom-up GL/VK readback */
} clCaptureImageDesc_t;

typedef struct clCaptureScreenshotMeta_s {
	const char  *filename;
	int          silent;
	int          hasViewpos;
	float        vieworg[3];
	float        viewaxis[9];
} clCaptureScreenshotMeta_t;

/* Owner-thread I/O and error sinks. Always invoked on the owner thread in
 * exact captureId submission order, never on a worker thread. */
typedef struct clCaptureSinks_s {
	int  ( *writeVideoFrame )( uint64_t captureId, const uint8_t *data, size_t size, void *user );
	int  ( *writeAudioChunk )( uint64_t captureId, const uint8_t *pcm, size_t size, void *user );
	int  ( *writeScreenshot )( uint64_t captureId, const char *filename,
	                           const uint8_t *data, size_t size, int silent,
	                           int hasViewpos, const float vieworg[3], const float viewaxis[9],
	                           void *user );
	void ( *onError )( uint64_t captureId, const char *filenameOrNull,
	                   int status, const char *message, void *user );
	void *user;
} clCaptureSinks_t;

/* Optional deterministic test hook invoked on worker thread right before
 * encoding begins (NULL in production for zero overhead). */
typedef void ( *clCaptureDebugWorkerHookFn_t )( uint64_t captureId, void *user );

typedef struct clCaptureQueueConfig_s {
	uint32_t                     maxPending;          /* Max concurrent async encode slots */
	size_t                       maxBytes;            /* Hard byte budget for owned buffers */
	jobScopeMask_t               scopeMask;           /* Scope bound to async jobs (default FS) */
	int                          asyncEnabled;        /* 0 = serial only, 1 = async enabled */
	int                          rowParallelEnabled;  /* 0 = serial rows, 1 = parallel rows */
	uint32_t                     rowMinParallelPixels;/* Pixel threshold for parallel row prep */
	uint32_t                     rowGrain;            /* 0 = automatic */
	int                          registerCleanup;     /* Register Jobs_RegisterCleanup hook */
	clCaptureSinks_t             sinks;
	clCaptureDebugWorkerHookFn_t debugWorkerBeforeEncode;
	void                        *debugWorkerHookUser;
} clCaptureQueueConfig_t;

typedef struct clCaptureQueueStats_s {
	uint64_t nextCaptureId;
	uint32_t currentPendingJobs;
	uint32_t currentQueuedEntries;
	uint32_t peakPendingJobs;
	uint32_t peakQueuedEntries;
	size_t   currentBytes;
	size_t   peakBytes;
	size_t   maxBytes;
	uint32_t maxPending;
	uint64_t asyncSubmitted;
	uint64_t asyncCompleted;
	uint64_t syncCompleted;
	uint64_t audioQueued;
	uint64_t audioCommitted;
	uint64_t backpressureDrains;
	uint64_t syncFallbacks;
	uint64_t cancelRecoveries; /* Cancelled async jobs finished synchronously on clean flush */
	uint64_t encodeErrors;
	uint64_t writeErrors;
	uint64_t abortedEntries;
	clCaptureFallbackReason_t lastFallbackReason;
} clCaptureQueueStats_t;

typedef struct clCaptureQueue_s clCaptureQueue_t;

/* =========================================================================
 * Synchronous parallel row conversion helpers (engine pool via Jobs_RunRangeSync)
 * ========================================================================= */

int CL_CaptureConvertRgbToBgr(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint32_t dstStrideBytes,
	int flipVertical,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	jobScopeMask_t scopeMask,
	int *outUsedParallel );

int CL_CapturePrepPngScanlines(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	jobScopeMask_t scopeMask,
	int *outUsedParallel );

int CL_CaptureFlipRgbRows(
	const uint8_t *src,
	uint8_t *dst,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint32_t dstStrideBytes,
	int allowParallel,
	uint32_t minParallelPixels,
	uint32_t rowGrain,
	jobScopeMask_t scopeMask,
	int *outUsedParallel );

/* =========================================================================
 * Reentrant, worker-safe standalone codecs (zero engine globals/FS/Com_Error)
 * ========================================================================= */

/* Computes exact output bytes for deterministic formats (PNG/TGA/BMP/RAW_BGR24)
 * or safe worst-case output capacity for JPEG/MJPEG. Returns 0 on invalid/overflow. */
size_t CL_CaptureComputeOutputCapacity(
	clCaptureCodec_t codec,
	uint32_t width,
	uint32_t height,
	uint32_t dstLinePadAlign );

/* Encodes RGB24 pixels into a baseline JPEG in caller's fixed buffer using a
 * private setjmp error manager (never calls Com_Printf or Com_Error).
 * Returns JOB_STATUS_OK on success, JOB_STATUS_OUT_OF_MEMORY on buffer overflow,
 * JOB_STATUS_CANCELLED if cancelCtx signals cancel, or negative jobStatus_t. */
jobStatus_t CL_CaptureEncodeJpegReentrant(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	int quality,
	int flipVertical,
	uint8_t *outBuf,
	size_t outCapacity,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx );

/* Encodes bottom-up RGB24 pixels into a valid PNG (byte-identical to R_SavePNG). */
jobStatus_t CL_CaptureEncodePngReentrant(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint8_t *outBuf,
	size_t outCapacity,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx );

/* Encodes bottom-up RGB24 pixels into a 24-bit uncompressed TGA. */
jobStatus_t CL_CaptureEncodeTgaReentrant(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint8_t *outBuf,
	size_t outCapacity,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx );

/* Encodes bottom-up RGB24 pixels into a 24-bit uncompressed BMP. */
jobStatus_t CL_CaptureEncodeBmpReentrant(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint8_t *outBuf,
	size_t outCapacity,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx );

/* Encodes bottom-up RGB24 pixels into 4-byte-padded BGR24 raw AVI frame bytes. */
jobStatus_t CL_CaptureEncodeRawAviBgrReentrant(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	uint32_t dstLinePadAlign,
	uint8_t *outBuf,
	size_t outCapacity,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx );

/* =========================================================================
 * Bounded ordered asynchronous capture queue (owner-thread API)
 * ========================================================================= */

void              CL_CaptureQueue_DefaultConfig( clCaptureQueueConfig_t *outConfig );
clCaptureQueue_t *CL_CaptureQueue_Create( const clCaptureQueueConfig_t *config );
void              CL_CaptureQueue_Destroy( clCaptureQueue_t *queue );

/* Updates dynamic tuning knobs (maxPending/maxBytes/async/rowParallel) cleanly
 * when idle or applies them to subsequent admissions. */
void CL_CaptureQueue_SetPolicy(
	clCaptureQueue_t *queue,
	int asyncEnabled,
	int rowParallelEnabled,
	uint32_t maxPending,
	size_t maxBytes,
	uint32_t rowMinParallelPixels );

clCaptureSubmitResult_t CL_CaptureQueue_SubmitVideo(
	clCaptureQueue_t *queue,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t *image,
	const uint8_t *pixels,
	uint32_t flags,
	uint64_t *outCaptureId );

clCaptureSubmitResult_t CL_CaptureQueue_SubmitAudio(
	clCaptureQueue_t *queue,
	const uint8_t *pcm,
	size_t size,
	uint64_t *outCaptureId );

clCaptureSubmitResult_t CL_CaptureQueue_SubmitScreenshot(
	clCaptureQueue_t *queue,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t *image,
	const uint8_t *pixels,
	const clCaptureScreenshotMeta_t *meta,
	uint32_t flags,
	uint64_t *outCaptureId );

/* Non-blocking head-of-line commit of completed results in exact captureId order.
 * Returns 0 on success or first non-zero owner write error code. */
int CL_CaptureQueue_Pump( clCaptureQueue_t *queue );

/* Blocking drain & ordered commit of ALL queued entries (video, audio, screenshots).
 * Any job cancelled by a scope close is completed synchronously from its owned
 * pixels so no requested frame or recording is dropped on clean flush/quit.
 * Returns 0 on success or first non-zero owner write error code. */
int CL_CaptureQueue_Flush( clCaptureQueue_t *queue );

/* Emergency abort (e.g. Com_Error unwind): cancels pending jobs, waits for
 * active workers to exit, releases all slots/buffers without invoking write sinks. */
void CL_CaptureQueue_Abort( clCaptureQueue_t *queue );

uint32_t CL_CaptureQueue_PendingCount( const clCaptureQueue_t *queue );
size_t   CL_CaptureQueue_CurrentBytes( const clCaptureQueue_t *queue );
int      CL_CaptureQueue_HasPendingPath( const clCaptureQueue_t *queue, const char *filename );
void     CL_CaptureQueue_GetStats( const clCaptureQueue_t *queue, clCaptureQueueStats_t *outStats );
void     CL_CaptureQueue_ResetStats( clCaptureQueue_t *queue );
const char *CL_CaptureFallbackReasonName( clCaptureFallbackReason_t reason );

#ifndef FNTECH3_CAPTURE_JOBS_STANDALONE
/* =========================================================================
 * Engine client integration hooks (implemented in cl_capture_jobs.cpp)
 * ========================================================================= */

void CL_CaptureJobs_Init( void );
void CL_CaptureJobs_Shutdown( void );
void CL_CaptureJobs_Pump( void );
void CL_CaptureJobs_FlushAll( void );

/* AVI recording capture queue lifecycle hooks (used by cl_avi.cpp / cl_jpeg.cpp). */
typedef int ( *clAviWriteVideoFn_t )( uint64_t captureId, const uint8_t *data, size_t size, void *user );
typedef int ( *clAviWriteAudioFn_t )( uint64_t captureId, const uint8_t *pcm, size_t size, void *user );

void CL_CaptureJobs_AviOpen( clAviWriteVideoFn_t writeVideo, clAviWriteAudioFn_t writeAudio, void *user );
void CL_CaptureJobs_AviFlush( void );
void CL_CaptureJobs_AviAbort( void );
void CL_CaptureJobs_AviPump( void );
int  CL_CaptureJobs_AviHasPending( void );
int  CL_CaptureJobs_AviAsyncEnabled( void );
int  CL_CaptureJobs_AviSubmitMjpeg(
	const uint8_t *rgbBottomUp,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	int quality );
int  CL_CaptureJobs_AviSubmitAudio( const uint8_t *pcm, size_t size );

/* Screenshot capture helpers (used by cl_jpeg.cpp). */
int  CL_CaptureJobs_ScreenshotAsyncEnabled( void );
int  CL_CaptureJobs_ScreenshotSaveJpeg(
	const char *filename,
	int quality,
	uint32_t width,
	uint32_t height,
	const uint8_t *rgbBottomUp,
	uint32_t srcStrideBytes,
	int forceSync );
void CL_CaptureJobs_ScreenshotFlush( void );
#endif /* !FNTECH3_CAPTURE_JOBS_STANDALONE */

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_CLIENT_CL_CAPTURE_JOBS_H */
