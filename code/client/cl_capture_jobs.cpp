/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#include "cl_capture_jobs.h"
#include "../renderercommon/tr_capture_rows.h"

#ifndef FNTECH3_CAPTURE_JOBS_STANDALONE
extern "C" {
#include "client.h"
}
#endif

#include <algorithm>
#include <array>
#include <climits>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <new>
#include <vector>

#include <jpeglib.h>
#if JPEG_LIB_VERSION < 80 && !defined( MEM_SRCDST_SUPPORTED )
#error Need libjpeg >= 80 or jpeg_mem_ support
#endif

namespace {

constexpr uint32_t kCaptureHardMaxDim = TR_CAPTURE_HARD_MAX_DIM;
constexpr size_t   kJpegMinBufBytes = 65536u;
constexpr size_t   kJpegHeadroomBytes = 65536u;
constexpr uint32_t kPngMaxStoredBlock = 65535u;
constexpr size_t   kPngSignatureSize = 8u;
constexpr size_t   kPngIhdrSize = 13u;
constexpr size_t   kPngChunkOverhead = 12u; /* 4 len + 4 type + 4 crc */
constexpr size_t   kTgaHeaderSize = 18u;
constexpr size_t   kBmpHeaderSize = 54u;

constexpr uint8_t kPngSignature[kPngSignatureSize] = {
	0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au
};

/* IEEE 802.3 CRC32 lookup table (pure const, zero mutable state). */
struct Crc32Table {
	std::array<uint32_t, 256> entries{};
	constexpr Crc32Table() {
		for ( uint32_t i = 0u; i < 256u; ++i ) {
			uint32_t c = i;
			for ( int bit = 0; bit < 8; ++bit ) {
				c = ( c & 1u ) ? ( ( c >> 1 ) ^ 0xEDB88320u ) : ( c >> 1 );
			}
			entries[i] = c;
		}
	}
};

constexpr Crc32Table kCrc32Table{};

static uint32_t ComputeCrc32( const uint8_t *data, size_t length ) {
	uint32_t crc = 0xFFFFFFFFu;
	for ( size_t i = 0u; i < length; ++i ) {
		crc = kCrc32Table.entries[( crc ^ data[i] ) & 0xFFu] ^ ( crc >> 8 );
	}
	return ~crc;
}

static uint32_t ComputeAdler32( const uint8_t *data, size_t length ) {
	constexpr uint32_t kModAdler = 65521u;
	constexpr size_t   kMaxBlock = 5552u;
	uint32_t s1 = 1u;
	uint32_t s2 = 0u;
	size_t pos = 0u;
	while ( pos < length ) {
		const size_t n = std::min( length - pos, kMaxBlock );
		for ( size_t i = 0u; i < n; ++i ) {
			s1 += data[pos + i];
			s2 += s1;
		}
		s1 %= kModAdler;
		s2 %= kModAdler;
		pos += n;
	}
	return ( s2 << 16 ) | s1;
}

static void WriteU32BE( uint8_t *out, uint32_t v ) {
	out[0] = static_cast<uint8_t>( ( v >> 24 ) & 0xFFu );
	out[1] = static_cast<uint8_t>( ( v >> 16 ) & 0xFFu );
	out[2] = static_cast<uint8_t>( ( v >> 8 ) & 0xFFu );
	out[3] = static_cast<uint8_t>( v & 0xFFu );
}

static uint8_t *WritePngChunk( uint8_t *out, uint32_t type, const uint8_t *data, uint32_t length ) {
	WriteU32BE( out, length );
	out += 4;
	WriteU32BE( out, type );
	out += 4;
	if ( length > 0u && data != nullptr ) {
		std::memcpy( out, data, length );
	}
	const uint32_t crc = ComputeCrc32( out - 4, static_cast<size_t>( length ) + 4u );
	out += length;
	WriteU32BE( out, crc );
	out += 4;
	return out;
}

static void WriteBmpHeader( uint8_t *out, uint32_t width, uint32_t height, uint32_t pixelBytes ) {
	std::memset( out, 0, kBmpHeaderSize );
	const uint32_t fileSize = pixelBytes + static_cast<uint32_t>( kBmpHeaderSize );
	out[0] = 'B';
	out[1] = 'M';
	out[2] = static_cast<uint8_t>( ( fileSize >> 0 ) & 0xFFu );
	out[3] = static_cast<uint8_t>( ( fileSize >> 8 ) & 0xFFu );
	out[4] = static_cast<uint8_t>( ( fileSize >> 16 ) & 0xFFu );
	out[5] = static_cast<uint8_t>( ( fileSize >> 24 ) & 0xFFu );
	out[10] = static_cast<uint8_t>( kBmpHeaderSize );

	out[14] = 40u;
	out[18] = static_cast<uint8_t>( ( width >> 0 ) & 0xFFu );
	out[19] = static_cast<uint8_t>( ( width >> 8 ) & 0xFFu );
	out[20] = static_cast<uint8_t>( ( width >> 16 ) & 0xFFu );
	out[21] = static_cast<uint8_t>( ( width >> 24 ) & 0xFFu );

	out[22] = static_cast<uint8_t>( ( height >> 0 ) & 0xFFu );
	out[23] = static_cast<uint8_t>( ( height >> 8 ) & 0xFFu );
	out[24] = static_cast<uint8_t>( ( height >> 16 ) & 0xFFu );
	out[25] = static_cast<uint8_t>( ( height >> 24 ) & 0xFFu );
	out[26] = 1u;
	out[28] = 24u;

	out[34] = static_cast<uint8_t>( ( pixelBytes >> 0 ) & 0xFFu );
	out[35] = static_cast<uint8_t>( ( pixelBytes >> 8 ) & 0xFFu );
	out[36] = static_cast<uint8_t>( ( pixelBytes >> 16 ) & 0xFFu );
	out[37] = static_cast<uint8_t>( ( pixelBytes >> 24 ) & 0xFFu );
	out[38] = 0xC4u;
	out[39] = 0x0Eu;
	out[42] = 0xC4u;
	out[43] = 0x0Eu;
}

static uint32_t AlignUpU32( uint32_t value, uint32_t align ) {
	if ( align <= 1u ) {
		return value;
	}
	const uint32_t rem = value % align;
	if ( rem == 0u ) {
		return value;
	}
	const uint32_t add = align - rem;
	if ( value > UINT32_MAX - add ) {
		return 0u;
	}
	return value + add;
}

static void CopyErrorString( char *dst, size_t cap, const char *msg ) {
	if ( dst == nullptr || cap == 0u ) {
		return;
	}
	if ( msg == nullptr ) {
		dst[0] = '\0';
		return;
	}
	const size_t len = std::strlen( msg );
	const size_t copyLen = ( len < cap - 1u ) ? len : ( cap - 1u );
	std::memcpy( dst, msg, copyLen );
	dst[copyLen] = '\0';
}

/* =========================================================================
 * Synchronous Jobs_RunRangeSync bridge for tr_capture_rows.h
 * ========================================================================= */

struct CaptureRowJobsAdapter {
	trCaptureRowRangeFn_t callback = nullptr;
	void                 *context = nullptr;
};

static jobStatus_t CaptureRowRangeTrampoline( jobRangeContext_t *ctx ) {
	const auto *adapter = static_cast<const CaptureRowJobsAdapter *>( ctx->userContext );
	if ( adapter == nullptr || adapter->callback == nullptr ) {
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const int rc = adapter->callback( ctx->begin, ctx->end, adapter->context );
	if ( rc != 0 ) {
		ctx->errorCode = rc;
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_FAILED;
	}
	return JOB_STATUS_OK;
}

struct CaptureRowDispatchConfig {
	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_FS;
};

static int DispatchCaptureRowRangeOnPool(
	uint32_t rowCount,
	uint32_t rowGrain,
	trCaptureRowRangeFn_t callback,
	void *context,
	void *dispatchUser )
{
	if ( !Jobs_IsInitialized() || Jobs_WorkerCount() == 0u ) {
		return -1;
	}
	const auto *cfg = static_cast<const CaptureRowDispatchConfig *>( dispatchUser );
	CaptureRowJobsAdapter adapter{};
	adapter.callback = callback;
	adapter.context = context;

	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = ( cfg != nullptr && cfg->scopeMask != JOB_SCOPE_MASK_NONE )
		? cfg->scopeMask
		: JOB_SCOPE_MASK_FS;
	desc.priority = JOB_PRIORITY_LOAD;
	desc.count = rowCount;
	desc.grain = rowGrain;
	desc.fn = CaptureRowRangeTrampoline;
	desc.userContext = &adapter;

	jobGroupResult_t result{};
	jobRejectReason_t reject = JOB_REJECT_NONE;
	const jobStatus_t st = Jobs_RunRangeSync( &desc, &result, &reject );
	return ( st == JOB_STATUS_OK && result.scopesValid != 0 ) ? 0 : -1;
}

/* =========================================================================
 * Reentrant worker-safe libjpeg-turbo encoder (private setjmp error handler)
 * ========================================================================= */

struct CaptureJpegErrorMgr {
	struct jpeg_error_mgr pub;
	std::jmp_buf          setjmpBuf;
	char                  errorMessage[JMSG_LENGTH_MAX];
	int                   warningCount;
};

struct CaptureJpegDestMgr {
	struct jpeg_destination_mgr pub;
	uint8_t                    *buffer;
	size_t                      capacity;
	size_t                      hardMaxCapacity;
	int                         allowGrowHeap;
};

static void CaptureJpegErrorExit( j_common_ptr cinfo ) {
	auto *jerr = reinterpret_cast<CaptureJpegErrorMgr *>( cinfo->err );
	jerr->errorMessage[0] = '\0';
	( *cinfo->err->format_message )( cinfo, jerr->errorMessage );
	std::longjmp( jerr->setjmpBuf, 1 );
}

static void CaptureJpegOutputMessage( j_common_ptr cinfo ) {
	auto *jerr = reinterpret_cast<CaptureJpegErrorMgr *>( cinfo->err );
	++jerr->warningCount;
	if ( jerr->errorMessage[0] == '\0' ) {
		( *cinfo->err->format_message )( cinfo, jerr->errorMessage );
	}
}

static void CaptureJpegInitDest( j_compress_ptr cinfo ) {
	auto *dest = reinterpret_cast<CaptureJpegDestMgr *>( cinfo->dest );
	dest->pub.next_output_byte = dest->buffer;
	dest->pub.free_in_buffer = dest->capacity;
}

static boolean CaptureJpegEmptyOutputBuffer( j_compress_ptr cinfo ) {
	auto *dest = reinterpret_cast<CaptureJpegDestMgr *>( cinfo->dest );
	auto *jerr = reinterpret_cast<CaptureJpegErrorMgr *>( cinfo->err );

	if ( dest->allowGrowHeap && dest->capacity < dest->hardMaxCapacity ) {
		const size_t used = dest->capacity;
		size_t newCap = ( dest->capacity <= SIZE_MAX / 2u )
			? ( dest->capacity * 2u )
			: dest->hardMaxCapacity;
		if ( newCap > dest->hardMaxCapacity ) {
			newCap = dest->hardMaxCapacity;
		}
		if ( newCap > dest->capacity ) {
			auto *grown = static_cast<uint8_t *>( std::realloc( dest->buffer, newCap ) );
			if ( grown != nullptr ) {
				dest->buffer = grown;
				dest->capacity = newCap;
				dest->pub.next_output_byte = dest->buffer + used;
				dest->pub.free_in_buffer = newCap - used;
				return TRUE;
			}
		}
	}

	std::snprintf( jerr->errorMessage, sizeof( jerr->errorMessage ),
		"JPEG output buffer exceeded capacity (%zu bytes)", dest->capacity );
	std::longjmp( jerr->setjmpBuf, 2 );
}

static void CaptureJpegTermDest( j_compress_ptr ) {
}

/* Strictly C-POD locals across setjmp: zero non-trivial C++ destructors live
 * in this stack frame. */
static jobStatus_t EncodeJpegCore(
	const uint8_t *rgbPixels,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	int quality,
	int flipVertical,
	uint8_t **ioBuf,
	size_t *ioCapacity,
	size_t hardMaxCapacity,
	int allowGrowHeap,
	size_t *outBytesWritten,
	char *errBuf,
	size_t errCapacity,
	const jobRangeContext_t *cancelCtx )
{
	struct jpeg_compress_struct cinfo;
	CaptureJpegErrorMgr jerr;
	CaptureJpegDestMgr dest;
	int clampedQuality;
	int jmpCode;

	std::memset( &cinfo, 0, sizeof( cinfo ) );
	std::memset( &jerr, 0, sizeof( jerr ) );
	std::memset( &dest, 0, sizeof( dest ) );

	if ( outBytesWritten != nullptr ) {
		*outBytesWritten = 0u;
	}
	if ( errBuf != nullptr && errCapacity > 0u ) {
		errBuf[0] = '\0';
	}

	if ( rgbPixels == nullptr || ioBuf == nullptr || *ioBuf == nullptr ||
	     ioCapacity == nullptr || *ioCapacity == 0u || outBytesWritten == nullptr ) {
		CopyErrorString( errBuf, errCapacity, "Invalid JPEG encode buffer argument" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( width == 0u || height == 0u || width > kCaptureHardMaxDim || height > kCaptureHardMaxDim ) {
		CopyErrorString( errBuf, errCapacity, "Invalid JPEG image dimensions" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	size_t minStride = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( width ), 3u, &minStride ) ||
	     static_cast<size_t>( srcStrideBytes ) < minStride ) {
		CopyErrorString( errBuf, errCapacity, "Invalid JPEG source stride" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	size_t totalInputBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( srcStrideBytes ), static_cast<size_t>( height ), &totalInputBytes ) ) {
		CopyErrorString( errBuf, errCapacity, "JPEG input byte size overflow" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	clampedQuality = quality;
	if ( clampedQuality < 1 ) {
		clampedQuality = 1;
	} else if ( clampedQuality > 100 ) {
		clampedQuality = 100;
	}

	cinfo.err = jpeg_std_error( &jerr.pub );
	jerr.pub.error_exit = CaptureJpegErrorExit;
	jerr.pub.output_message = CaptureJpegOutputMessage;

	dest.pub.init_destination = CaptureJpegInitDest;
	dest.pub.empty_output_buffer = CaptureJpegEmptyOutputBuffer;
	dest.pub.term_destination = CaptureJpegTermDest;
	dest.buffer = *ioBuf;
	dest.capacity = *ioCapacity;
	dest.hardMaxCapacity = hardMaxCapacity;
	dest.allowGrowHeap = allowGrowHeap;

#if defined( _MSC_VER )
#pragma warning( push )
#pragma warning( disable : 4611 )
#endif
	jmpCode = setjmp( jerr.setjmpBuf );
#if defined( _MSC_VER )
#pragma warning( pop )
#endif
	if ( jmpCode != 0 ) {
		jpeg_destroy_compress( &cinfo );
		*ioBuf = dest.buffer;
		*ioCapacity = dest.capacity;
		CopyErrorString( errBuf, errCapacity,
			jerr.errorMessage[0] != '\0' ? jerr.errorMessage : "JPEG compression failed" );
		return ( jmpCode == 2 ) ? JOB_STATUS_OUT_OF_MEMORY : JOB_STATUS_FAILED;
	}

	jpeg_create_compress( &cinfo );
	cinfo.dest = &dest.pub;

	cinfo.image_width = static_cast<JDIMENSION>( width );
	cinfo.image_height = static_cast<JDIMENSION>( height );
	cinfo.input_components = 3;
	cinfo.in_color_space = JCS_RGB;

	jpeg_set_defaults( &cinfo );
	jpeg_set_quality( &cinfo, clampedQuality, TRUE );

	if ( clampedQuality >= 85 ) {
		cinfo.comp_info[0].h_samp_factor = 1;
		cinfo.comp_info[0].v_samp_factor = 1;
	}

	jpeg_start_compress( &cinfo, TRUE );

	while ( cinfo.next_scanline < cinfo.image_height ) {
		if ( cancelCtx != nullptr && ( cinfo.next_scanline & 15u ) == 0u && Jobs_ShouldCancel( cancelCtx ) ) {
			jpeg_destroy_compress( &cinfo );
			*ioBuf = dest.buffer;
			*ioCapacity = dest.capacity;
			return JOB_STATUS_CANCELLED;
		}
		const size_t rowIndex = flipVertical
			? static_cast<size_t>( cinfo.image_height - 1u - cinfo.next_scanline )
			: static_cast<size_t>( cinfo.next_scanline );
		/* libjpeg-turbo declares JSAMPROW as non-const unsigned char *,
		 * though jpeg_write_scanlines only reads the input scanline. */
		JSAMPROW rowPtr[1];
		rowPtr[0] = const_cast<JSAMPROW>( rgbPixels + rowIndex * static_cast<size_t>( srcStrideBytes ) );
		(void)jpeg_write_scanlines( &cinfo, rowPtr, 1u );
	}

	jpeg_finish_compress( &cinfo );

	const size_t written = dest.capacity - dest.pub.free_in_buffer;
	jpeg_destroy_compress( &cinfo );

	*ioBuf = dest.buffer;
	*ioCapacity = dest.capacity;
	*outBytesWritten = written;
	return JOB_STATUS_OK;
}

/* =========================================================================
 * Bounded engine-owned ordered capture queue implementation
 * ========================================================================= */

enum class CaptureEntryKind : uint8_t {
	Video = 0,
	Audio = 1,
	Screenshot = 2
};

struct RawHeapBuffer {
	uint8_t *data = nullptr;
	size_t   capacity = 0u;

	RawHeapBuffer() = default;
	~RawHeapBuffer() {
		Reset();
	}
	RawHeapBuffer( const RawHeapBuffer & ) = delete;
	RawHeapBuffer &operator=( const RawHeapBuffer & ) = delete;
	RawHeapBuffer( RawHeapBuffer &&other ) noexcept
		: data( other.data ), capacity( other.capacity ) {
		other.data = nullptr;
		other.capacity = 0u;
	}
	RawHeapBuffer &operator=( RawHeapBuffer &&other ) noexcept {
		if ( this != &other ) {
			Reset();
			data = other.data;
			capacity = other.capacity;
			other.data = nullptr;
			other.capacity = 0u;
		}
		return *this;
	}

	bool Ensure( size_t bytes ) {
		if ( bytes == 0u ) {
			return true;
		}
		if ( capacity >= bytes && data != nullptr ) {
			return true;
		}
		uint8_t *fresh = static_cast<uint8_t *>( std::malloc( bytes ) );
		if ( fresh == nullptr ) {
			return false;
		}
		std::free( data );
		data = fresh;
		capacity = bytes;
		return true;
	}

	void Reset() {
		std::free( data );
		data = nullptr;
		capacity = 0u;
	}
};

struct CaptureEncodeSlot {
	bool             inUse = false;
	uint64_t         captureId = 0u;
	CaptureEntryKind kind = CaptureEntryKind::Video;
	clCaptureCodec_t codec = CL_CAPTURE_CODEC_MJPEG;
	clCaptureImageDesc_t image{};
	jobGroup_t       group = JOB_GROUP_INVALID_INIT;
	size_t           reservedBytes = 0u;

	RawHeapBuffer    inputBuf;
	size_t           inputBytes = 0u;
	RawHeapBuffer    outputBuf;
	size_t           outputHardCap = 0u;
	size_t           encodedBytes = 0u;

	jobStatus_t      encodeStatus = JOB_STATUS_OK;
	char             errorMsg[CL_CAPTURE_ERROR_MSG_BYTES] = {};

	char             filename[CL_CAPTURE_MAX_PATH_BYTES] = {};
	int              silent = 0;
	int              hasViewpos = 0;
	float            vieworg[3] = {};
	float            viewaxis[9] = {};

	clCaptureDebugWorkerHookFn_t debugWorkerHook = nullptr;
	void                        *debugWorkerHookUser = nullptr;
};

struct CaptureAudioSlot {
	bool          inUse = false;
	uint64_t      captureId = 0u;
	RawHeapBuffer pcmBuf;
	size_t        pcmBytes = 0u;
};

struct CommitOrderEntry {
	CaptureEntryKind kind = CaptureEntryKind::Video;
	uint64_t         captureId = 0u;
	uint32_t         slotIndex = 0u;
};

static bool IsValidImageDesc( const clCaptureImageDesc_t *img, size_t *outInputBytes ) {
	if ( img == nullptr ) {
		return false;
	}
	if ( img->width == 0u || img->height == 0u ||
	     img->width > kCaptureHardMaxDim || img->height > kCaptureHardMaxDim ) {
		return false;
	}
	size_t lineBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( img->width ), 3u, &lineBytes ) ) {
		return false;
	}
	if ( static_cast<size_t>( img->srcStrideBytes ) < lineBytes ) {
		return false;
	}
	size_t total = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( img->srcStrideBytes ),
	                           static_cast<size_t>( img->height ), &total ) ||
	     total > static_cast<size_t>( INT_MAX ) ) {
		return false;
	}
	if ( outInputBytes != nullptr ) {
		*outInputBytes = total;
	}
	return true;
}

static size_t InitialOutputReserveBytes( clCaptureCodec_t codec, const clCaptureImageDesc_t &img, size_t inputBytes ) {
	if ( codec == CL_CAPTURE_CODEC_MJPEG || codec == CL_CAPTURE_CODEC_JPEG_FILE ) {
		const size_t hardCap = CL_CaptureComputeOutputCapacity( codec, img.width, img.height, img.dstLinePadAlign );
		if ( hardCap == 0u ) {
			return 0u;
		}
		size_t initial = inputBytes / 2u;
		if ( initial < kJpegMinBufBytes ) {
			initial = kJpegMinBufBytes;
		}
		if ( initial > hardCap ) {
			initial = hardCap;
		}
		return initial;
	}
	return CL_CaptureComputeOutputCapacity( codec, img.width, img.height, img.dstLinePadAlign );
}

static jobStatus_t ExecuteCodecIntoSlot( CaptureEncodeSlot &slot, const jobRangeContext_t *cancelCtx ) {
	slot.encodedBytes = 0u;
	slot.errorMsg[0] = '\0';

	if ( slot.codec == CL_CAPTURE_CODEC_MJPEG || slot.codec == CL_CAPTURE_CODEC_JPEG_FILE ) {
		return EncodeJpegCore(
			slot.inputBuf.data,
			slot.image.width,
			slot.image.height,
			slot.image.srcStrideBytes,
			slot.image.quality,
			slot.image.flipVertical,
			&slot.outputBuf.data,
			&slot.outputBuf.capacity,
			slot.outputHardCap,
			1, /* allow grow up to outputHardCap */
			&slot.encodedBytes,
			slot.errorMsg,
			sizeof( slot.errorMsg ),
			cancelCtx );
	}
	if ( slot.codec == CL_CAPTURE_CODEC_PNG_FILE ) {
		return CL_CaptureEncodePngReentrant(
			slot.inputBuf.data,
			slot.image.width,
			slot.image.height,
			slot.image.srcStrideBytes,
			slot.outputBuf.data,
			slot.outputBuf.capacity,
			&slot.encodedBytes,
			slot.errorMsg,
			sizeof( slot.errorMsg ),
			cancelCtx );
	}
	if ( slot.codec == CL_CAPTURE_CODEC_TGA_FILE ) {
		return CL_CaptureEncodeTgaReentrant(
			slot.inputBuf.data,
			slot.image.width,
			slot.image.height,
			slot.image.srcStrideBytes,
			slot.outputBuf.data,
			slot.outputBuf.capacity,
			&slot.encodedBytes,
			slot.errorMsg,
			sizeof( slot.errorMsg ),
			cancelCtx );
	}
	if ( slot.codec == CL_CAPTURE_CODEC_BMP_FILE ) {
		return CL_CaptureEncodeBmpReentrant(
			slot.inputBuf.data,
			slot.image.width,
			slot.image.height,
			slot.image.srcStrideBytes,
			slot.outputBuf.data,
			slot.outputBuf.capacity,
			&slot.encodedBytes,
			slot.errorMsg,
			sizeof( slot.errorMsg ),
			cancelCtx );
	}
	if ( slot.codec == CL_CAPTURE_CODEC_RAW_BGR24 ) {
		return CL_CaptureEncodeRawAviBgrReentrant(
			slot.inputBuf.data,
			slot.image.width,
			slot.image.height,
			slot.image.srcStrideBytes,
			slot.image.dstLinePadAlign,
			slot.outputBuf.data,
			slot.outputBuf.capacity,
			&slot.encodedBytes,
			slot.errorMsg,
			sizeof( slot.errorMsg ),
			cancelCtx );
	}
	CopyErrorString( slot.errorMsg, sizeof( slot.errorMsg ), "Unsupported capture codec" );
	return JOB_STATUS_INVALID_ARGUMENT;
}

static jobStatus_t CaptureAsyncWorkerKernel( jobRangeContext_t *ctx ) {
	auto *slot = static_cast<CaptureEncodeSlot *>( ctx->userContext );
	if ( slot == nullptr ) {
		ctx->failedIndex = ctx->begin;
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( slot->debugWorkerHook != nullptr ) {
		slot->debugWorkerHook( slot->captureId, slot->debugWorkerHookUser );
	}
	if ( Jobs_ShouldCancel( ctx ) ) {
		slot->encodeStatus = JOB_STATUS_CANCELLED;
		return JOB_STATUS_CANCELLED;
	}
	const jobStatus_t st = ExecuteCodecIntoSlot( *slot, ctx );
	slot->encodeStatus = st;
	if ( st != JOB_STATUS_OK ) {
		ctx->failedIndex = ctx->begin;
		ctx->errorCode = static_cast<int32_t>( st );
	}
	return st;
}

} // namespace

struct clCaptureQueue_s {
	clCaptureQueueConfig_t       config{};
	uint32_t                     encodeSlotCap = 0u;
	uint32_t                     audioSlotCap = 0u;
	std::vector<CaptureEncodeSlot> encodeSlots;
	std::vector<CaptureAudioSlot>  audioSlots;
	std::deque<CommitOrderEntry>   commitOrder;

	/* Reusable scratch slot for synchronous fallback / immediate capture (no
	 * heap-allocated C++ locals on stack across owner sink / Q_longjmp). */
	CaptureEncodeSlot            syncSlot;
	int32_t                      activeCommitEncodeSlot = -1;
	int32_t                      activeCommitAudioSlot = -1;

	jobCleanupHandle_t           cleanupHandle = JOB_CLEANUP_INVALID_INIT;
	clCaptureQueueStats_t        stats{};
};

namespace {

static void QueueEmergencyCleanupThunk( void *ctx ) {
	auto *q = static_cast<clCaptureQueue_t *>( ctx );
	if ( q != nullptr ) {
		q->cleanupHandle = JOB_CLEANUP_INVALID_INIT;
		CL_CaptureQueue_Abort( q );
	}
}

static void ReleaseEncodeSlotAccounting( clCaptureQueue_t *q, CaptureEncodeSlot &slot ) {
	if ( q->stats.currentBytes >= slot.reservedBytes ) {
		q->stats.currentBytes -= slot.reservedBytes;
	} else {
		q->stats.currentBytes = 0u;
	}
	if ( q->stats.currentPendingJobs > 0u ) {
		--q->stats.currentPendingJobs;
	}
	slot.reservedBytes = 0u;
}

static void ResetEncodeSlotState( CaptureEncodeSlot &slot ) {
	slot.inUse = false;
	slot.captureId = 0u;
	slot.group = JOB_GROUP_INVALID_INIT;
	slot.reservedBytes = 0u;
	slot.inputBytes = 0u;
	slot.encodedBytes = 0u;
	slot.encodeStatus = JOB_STATUS_OK;
	slot.errorMsg[0] = '\0';
	slot.filename[0] = '\0';
	slot.silent = 0;
	slot.hasViewpos = 0;
	slot.debugWorkerHook = nullptr;
	slot.debugWorkerHookUser = nullptr;
}

static void ReleaseAudioSlotAccounting( clCaptureQueue_t *q, CaptureAudioSlot &slot ) {
	if ( q->stats.currentBytes >= slot.pcmBytes ) {
		q->stats.currentBytes -= slot.pcmBytes;
	} else {
		q->stats.currentBytes = 0u;
	}
}

static void ResetAudioSlotState( CaptureAudioSlot &slot ) {
	slot.inUse = false;
	slot.captureId = 0u;
	slot.pcmBytes = 0u;
}

static int FindFreeEncodeSlot( clCaptureQueue_t *q ) {
	for ( uint32_t i = 0u; i < q->encodeSlotCap; ++i ) {
		if ( !q->encodeSlots[i].inUse ) {
			return static_cast<int>( i );
		}
	}
	return -1;
}

static int FindFreeAudioSlot( clCaptureQueue_t *q ) {
	for ( uint32_t i = 0u; i < q->audioSlotCap; ++i ) {
		if ( !q->audioSlots[i].inUse ) {
			return static_cast<int>( i );
		}
	}
	return -1;
}

static int CommitEncodedSlotOnOwner( clCaptureQueue_t *q, CaptureEncodeSlot &slot ) {
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_CommitSlot" );

	if ( slot.encodeStatus != JOB_STATUS_OK ) {
		++q->stats.encodeErrors;
		if ( q->config.sinks.onError != nullptr ) {
			q->config.sinks.onError(
				slot.captureId,
				slot.kind == CaptureEntryKind::Screenshot ? slot.filename : nullptr,
				static_cast<int>( slot.encodeStatus ),
				slot.errorMsg[0] != '\0' ? slot.errorMsg : "Capture encode failed",
				q->config.sinks.user );
		}
		return static_cast<int>( slot.encodeStatus );
	}

	int writeRc = 0;
	if ( slot.kind == CaptureEntryKind::Video ) {
		if ( q->config.sinks.writeVideoFrame != nullptr ) {
			writeRc = q->config.sinks.writeVideoFrame(
				slot.captureId, slot.outputBuf.data, slot.encodedBytes, q->config.sinks.user );
		}
	} else if ( slot.kind == CaptureEntryKind::Screenshot ) {
		if ( q->config.sinks.writeScreenshot != nullptr ) {
			writeRc = q->config.sinks.writeScreenshot(
				slot.captureId,
				slot.filename,
				slot.outputBuf.data,
				slot.encodedBytes,
				slot.silent,
				slot.hasViewpos,
				slot.vieworg,
				slot.viewaxis,
				q->config.sinks.user );
		}
	}

	if ( writeRc != 0 ) {
		++q->stats.writeErrors;
		if ( q->config.sinks.onError != nullptr ) {
			q->config.sinks.onError(
				slot.captureId,
				slot.kind == CaptureEntryKind::Screenshot ? slot.filename : nullptr,
				writeRc,
				"Owner capture write failed",
				q->config.sinks.user );
		}
	}
	return writeRc;
}

static int DrainHeadLoop( clCaptureQueue_t *q, bool blockingWait ) {
	int firstError = 0;

	while ( !q->commitOrder.empty() ) {
		const CommitOrderEntry head = q->commitOrder.front();

		if ( head.kind == CaptureEntryKind::Audio ) {
			CaptureAudioSlot &aslot = q->audioSlots[head.slotIndex];
			q->commitOrder.pop_front();
			q->stats.currentQueuedEntries = static_cast<uint32_t>( q->commitOrder.size() );
			ReleaseAudioSlotAccounting( q, aslot );
			q->activeCommitAudioSlot = static_cast<int32_t>( head.slotIndex );

			int rc = 0;
			if ( q->config.sinks.writeAudioChunk != nullptr ) {
				rc = q->config.sinks.writeAudioChunk(
					aslot.captureId, aslot.pcmBuf.data, aslot.pcmBytes, q->config.sinks.user );
			}
			q->activeCommitAudioSlot = -1;
			ResetAudioSlotState( aslot );
			++q->stats.audioCommitted;

			if ( rc != 0 ) {
				++q->stats.writeErrors;
				if ( q->config.sinks.onError != nullptr ) {
					q->config.sinks.onError(
						head.captureId, nullptr, rc, "Owner audio write failed", q->config.sinks.user );
				}
				if ( firstError == 0 ) {
					firstError = rc;
				}
				if ( !blockingWait ) {
					break;
				}
			}
			continue;
		}

		CaptureEncodeSlot &slot = q->encodeSlots[head.slotIndex];
		jobGroupResult_t res{};
		jobGroupState_t state = JOB_GROUP_INVALID_HANDLE;

		if ( Jobs_GroupIsValid( slot.group ) ) {
			state = blockingWait
				? Jobs_Wait( slot.group, &res )
				: Jobs_Poll( slot.group, &res );
			if ( state == JOB_GROUP_PENDING ) {
				break; /* Strict head-of-line order: do not commit later frames yet. */
			}
			Jobs_Release( slot.group );
			slot.group = JOB_GROUP_INVALID_INIT;
		} else {
			state = JOB_GROUP_COMPLETED;
		}

		q->commitOrder.pop_front();
		q->stats.currentQueuedEntries = static_cast<uint32_t>( q->commitOrder.size() );
		ReleaseEncodeSlotAccounting( q, slot );

		/* Clean flush recovery: if a scope close cancelled the async worker job
		 * before CL_CloseAVI / CL_CaptureQueue_Flush ran, finish encoding the
		 * owned pixel copy synchronously on the owner thread so zero requested
		 * frames or screenshots are dropped. */
		if ( state == JOB_GROUP_CANCELLED || slot.encodeStatus == JOB_STATUS_CANCELLED ) {
			slot.encodeStatus = ExecuteCodecIntoSlot( slot, nullptr );
			++q->stats.cancelRecoveries;
		} else if ( state == JOB_GROUP_FAILED && slot.encodeStatus == JOB_STATUS_OK ) {
			slot.encodeStatus = ( res.status != JOB_STATUS_OK ) ? res.status : JOB_STATUS_FAILED;
		}

		q->activeCommitEncodeSlot = static_cast<int32_t>( head.slotIndex );
		const int commitRc = CommitEncodedSlotOnOwner( q, slot );
		q->activeCommitEncodeSlot = -1;
		ResetEncodeSlotState( slot );
		++q->stats.asyncCompleted;

		if ( commitRc != 0 ) {
			if ( firstError == 0 ) {
				firstError = commitRc;
			}
			if ( !blockingWait ) {
				break;
			}
		}
	}

	return firstError;
}

static clCaptureSubmitResult_t ExecuteSynchronousCapture(
	clCaptureQueue_t *q,
	CaptureEntryKind kind,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t &image,
	const uint8_t *pixels,
	size_t inputBytes,
	const clCaptureScreenshotMeta_t *meta,
	uint32_t flags,
	uint64_t *outCaptureId )
{
	/* Preserve strict order: drain any pending preceding entries first. */
	if ( !q->commitOrder.empty() ) {
		const int flushRc = CL_CaptureQueue_Flush( q );
		if ( flushRc != 0 ) {
			return CL_CAPTURE_SUBMIT_ERR_WRITE;
		}
	}

	const uint64_t captureId = ++q->stats.nextCaptureId;
	if ( outCaptureId != nullptr ) {
		*outCaptureId = captureId;
	}

	const size_t hardCap = CL_CaptureComputeOutputCapacity(
		codec, image.width, image.height, image.dstLinePadAlign );
	if ( hardCap == 0u ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}
	const size_t initOut = InitialOutputReserveBytes( codec, image, inputBytes );
	if ( initOut == 0u || !q->syncSlot.outputBuf.Ensure( initOut ) ) {
		return CL_CAPTURE_SUBMIT_ERR_OOM;
	}

	q->syncSlot.inUse = true;
	q->syncSlot.captureId = captureId;
	q->syncSlot.kind = kind;
	q->syncSlot.codec = codec;
	q->syncSlot.image = image;
	q->syncSlot.outputHardCap = hardCap;
	q->syncSlot.encodedBytes = 0u;
	q->syncSlot.encodeStatus = JOB_STATUS_OK;
	q->syncSlot.errorMsg[0] = '\0';
	q->syncSlot.filename[0] = '\0';
	q->syncSlot.silent = 0;
	q->syncSlot.hasViewpos = 0;
	if ( meta != nullptr ) {
		CopyErrorString( q->syncSlot.filename, sizeof( q->syncSlot.filename ), meta->filename );
		q->syncSlot.silent = meta->silent;
		q->syncSlot.hasViewpos = meta->hasViewpos;
		std::memcpy( q->syncSlot.vieworg, meta->vieworg, sizeof( q->syncSlot.vieworg ) );
		std::memcpy( q->syncSlot.viewaxis, meta->viewaxis, sizeof( q->syncSlot.viewaxis ) );
	}

	const bool useRowParallel =
		( ( flags & CL_CAPTURE_FLAG_ROW_PARALLEL ) != 0u || q->config.rowParallelEnabled != 0 ) &&
		Jobs_IsInitialized() && Jobs_WorkerCount() > 0u;

	if ( codec == CL_CAPTURE_CODEC_RAW_BGR24 ) {
		const uint32_t align = image.dstLinePadAlign > 0u ? image.dstLinePadAlign : 4u;
		const uint32_t dstStride = AlignUpU32( image.width * 3u, align );
		const int st = CL_CaptureConvertRgbToBgr(
			pixels,
			q->syncSlot.outputBuf.data,
			image.width,
			image.height,
			image.srcStrideBytes,
			dstStride,
			0,
			useRowParallel ? 1 : 0,
			q->config.rowMinParallelPixels,
			q->config.rowGrain,
			q->config.scopeMask,
			nullptr );
		if ( st == TR_CAPTURE_OK ) {
			q->syncSlot.encodedBytes = static_cast<size_t>( dstStride ) * static_cast<size_t>( image.height );
			q->syncSlot.encodeStatus = JOB_STATUS_OK;
		} else {
			CopyErrorString( q->syncSlot.errorMsg, sizeof( q->syncSlot.errorMsg ), "RAW BGR24 row conversion failed" );
			q->syncSlot.encodeStatus = JOB_STATUS_FAILED;
		}
	} else if ( codec == CL_CAPTURE_CODEC_TGA_FILE ) {
		std::memset( q->syncSlot.outputBuf.data, 0, kTgaHeaderSize );
		q->syncSlot.outputBuf.data[2] = 2u;
		q->syncSlot.outputBuf.data[12] = static_cast<uint8_t>( image.width & 0xFFu );
		q->syncSlot.outputBuf.data[13] = static_cast<uint8_t>( ( image.width >> 8 ) & 0xFFu );
		q->syncSlot.outputBuf.data[14] = static_cast<uint8_t>( image.height & 0xFFu );
		q->syncSlot.outputBuf.data[15] = static_cast<uint8_t>( ( image.height >> 8 ) & 0xFFu );
		q->syncSlot.outputBuf.data[16] = 24u;
		const uint32_t dstStride = image.width * 3u;
		const int st = CL_CaptureConvertRgbToBgr(
			pixels,
			q->syncSlot.outputBuf.data + kTgaHeaderSize,
			image.width,
			image.height,
			image.srcStrideBytes,
			dstStride,
			0,
			useRowParallel ? 1 : 0,
			q->config.rowMinParallelPixels,
			q->config.rowGrain,
			q->config.scopeMask,
			nullptr );
		if ( st == TR_CAPTURE_OK ) {
			q->syncSlot.encodedBytes = kTgaHeaderSize + static_cast<size_t>( dstStride ) * static_cast<size_t>( image.height );
			q->syncSlot.encodeStatus = JOB_STATUS_OK;
		} else {
			CopyErrorString( q->syncSlot.errorMsg, sizeof( q->syncSlot.errorMsg ), "TGA row conversion failed" );
			q->syncSlot.encodeStatus = JOB_STATUS_FAILED;
		}
	} else if ( codec == CL_CAPTURE_CODEC_BMP_FILE ) {
		const uint32_t dstStride = AlignUpU32( image.width * 3u, 4u );
		const size_t pixelBytes = static_cast<size_t>( dstStride ) * static_cast<size_t>( image.height );
		WriteBmpHeader( q->syncSlot.outputBuf.data, image.width, image.height, static_cast<uint32_t>( pixelBytes ) );
		const int st = CL_CaptureConvertRgbToBgr(
			pixels,
			q->syncSlot.outputBuf.data + kBmpHeaderSize,
			image.width,
			image.height,
			image.srcStrideBytes,
			dstStride,
			0,
			useRowParallel ? 1 : 0,
			q->config.rowMinParallelPixels,
			q->config.rowGrain,
			q->config.scopeMask,
			nullptr );
		if ( st == TR_CAPTURE_OK ) {
			q->syncSlot.encodedBytes = kBmpHeaderSize + pixelBytes;
			q->syncSlot.encodeStatus = JOB_STATUS_OK;
		} else {
			CopyErrorString( q->syncSlot.errorMsg, sizeof( q->syncSlot.errorMsg ), "BMP row conversion failed" );
			q->syncSlot.encodeStatus = JOB_STATUS_FAILED;
		}
	} else if ( codec == CL_CAPTURE_CODEC_MJPEG || codec == CL_CAPTURE_CODEC_JPEG_FILE ) {
		q->syncSlot.encodeStatus = EncodeJpegCore(
			pixels,
			image.width,
			image.height,
			image.srcStrideBytes,
			image.quality,
			image.flipVertical,
			&q->syncSlot.outputBuf.data,
			&q->syncSlot.outputBuf.capacity,
			hardCap,
			1,
			&q->syncSlot.encodedBytes,
			q->syncSlot.errorMsg,
			sizeof( q->syncSlot.errorMsg ),
			nullptr );
	} else if ( codec == CL_CAPTURE_CODEC_PNG_FILE ) {
		q->syncSlot.encodeStatus = CL_CaptureEncodePngReentrant(
			pixels,
			image.width,
			image.height,
			image.srcStrideBytes,
			q->syncSlot.outputBuf.data,
			q->syncSlot.outputBuf.capacity,
			&q->syncSlot.encodedBytes,
			q->syncSlot.errorMsg,
			sizeof( q->syncSlot.errorMsg ),
			nullptr );
	} else {
		CopyErrorString( q->syncSlot.errorMsg, sizeof( q->syncSlot.errorMsg ), "Unsupported capture codec" );
		q->syncSlot.encodeStatus = JOB_STATUS_INVALID_ARGUMENT;
	}

	const int commitRc = CommitEncodedSlotOnOwner( q, q->syncSlot );
	const jobStatus_t encStatus = q->syncSlot.encodeStatus;
	ResetEncodeSlotState( q->syncSlot );
	++q->stats.syncCompleted;

	if ( encStatus != JOB_STATUS_OK ) {
		return CL_CAPTURE_SUBMIT_ERR_ENCODE;
	}
	if ( commitRc != 0 ) {
		return CL_CAPTURE_SUBMIT_ERR_WRITE;
	}
	return CL_CAPTURE_SUBMIT_SYNC_OK;
}

static clCaptureSubmitResult_t SubmitImageInternal(
	clCaptureQueue_t *q,
	CaptureEntryKind kind,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t *image,
	const uint8_t *pixels,
	const clCaptureScreenshotMeta_t *meta,
	uint32_t flags,
	uint64_t *outCaptureId )
{
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "CL_CaptureQueue_Submit" );
		return CL_CAPTURE_SUBMIT_ERR_THREAD;
	}
	if ( q == nullptr || image == nullptr || pixels == nullptr ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}
	if ( q->config.registerCleanup != 0 && !Jobs_CleanupIsValid( q->cleanupHandle ) ) {
		q->cleanupHandle = Jobs_RegisterCleanup( q->config.scopeMask, QueueEmergencyCleanupThunk, q );
	}
	if ( kind == CaptureEntryKind::Screenshot &&
	     ( meta == nullptr || meta->filename == nullptr || meta->filename[0] == '\0' ) ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}

	size_t inputBytes = 0u;
	if ( !IsValidImageDesc( image, &inputBytes ) ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}

	const size_t hardCap = CL_CaptureComputeOutputCapacity(
		codec, image->width, image->height, image->dstLinePadAlign );
	if ( hardCap == 0u ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}

	/* Step 1: Always drain preceding completed entries non-blockingly first. */
	const int pumpRc = CL_CaptureQueue_Pump( q );
	if ( pumpRc != 0 ) {
		return CL_CAPTURE_SUBMIT_ERR_WRITE;
	}

	/* Step 2: Check whether async execution is allowed and eligible. */
	if ( ( flags & CL_CAPTURE_FLAG_IMMEDIATE_SYNC ) != 0u ) {
		q->stats.lastFallbackReason = CL_CAPTURE_FALLBACK_IMMEDIATE_REQUIRED;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}
	if ( !q->config.asyncEnabled || q->config.maxPending == 0u ) {
		q->stats.lastFallbackReason = CL_CAPTURE_FALLBACK_DISABLED;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}
	if ( !Jobs_IsInitialized() || Jobs_WorkerCount() == 0u ) {
		q->stats.lastFallbackReason = CL_CAPTURE_FALLBACK_ZERO_WORKERS;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}
	if ( !Jobs_ScopeMaskOpen( q->config.scopeMask ) ) {
		q->stats.lastFallbackReason = CL_CAPTURE_FALLBACK_SCOPE_CLOSED;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}

	/* Step 3: Check slot & byte budget admission. */
	const size_t initOutBytes = InitialOutputReserveBytes( codec, *image, inputBytes );
	size_t slotReserveBytes = 0u;
	if ( initOutBytes == 0u || !Jobs_CheckedAddSize( inputBytes, initOutBytes, &slotReserveBytes ) ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}

	const bool slotsFull = ( q->stats.currentPendingJobs >= q->config.maxPending );
	size_t nextBytes = 0u;
	const bool budgetFull = !Jobs_CheckedAddSize( q->stats.currentBytes, slotReserveBytes, &nextBytes ) ||
	                        nextBytes > q->config.maxBytes;

	if ( slotsFull || budgetFull ) {
		++q->stats.backpressureDrains;
		++q->stats.syncFallbacks;
		q->stats.lastFallbackReason = slotsFull
			? CL_CAPTURE_FALLBACK_QUEUE_FULL
			: CL_CAPTURE_FALLBACK_BUDGET_FULL;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}

	const int slotIdx = FindFreeEncodeSlot( q );
	if ( slotIdx < 0 ) {
		++q->stats.backpressureDrains;
		++q->stats.syncFallbacks;
		q->stats.lastFallbackReason = CL_CAPTURE_FALLBACK_QUEUE_FULL;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}

	/* Step 4: Copy finished pixels into bounded engine-owned slot storage. */
	CaptureEncodeSlot &slot = q->encodeSlots[static_cast<size_t>( slotIdx )];
	if ( !slot.inputBuf.Ensure( inputBytes ) || !slot.outputBuf.Ensure( initOutBytes ) ) {
		return CL_CAPTURE_SUBMIT_ERR_OOM;
	}

	std::memcpy( slot.inputBuf.data, pixels, inputBytes );

	const uint64_t captureId = ++q->stats.nextCaptureId;
	slot.inUse = true;
	slot.captureId = captureId;
	slot.kind = kind;
	slot.codec = codec;
	slot.image = *image;
	slot.inputBytes = inputBytes;
	slot.outputHardCap = hardCap;
	slot.encodedBytes = 0u;
	slot.encodeStatus = JOB_STATUS_OK;
	slot.errorMsg[0] = '\0';
	slot.reservedBytes = slotReserveBytes;
	slot.group = JOB_GROUP_INVALID_INIT;
	slot.debugWorkerHook = q->config.debugWorkerBeforeEncode;
	slot.debugWorkerHookUser = q->config.debugWorkerHookUser;

	if ( meta != nullptr ) {
		CopyErrorString( slot.filename, sizeof( slot.filename ), meta->filename );
		slot.silent = meta->silent;
		slot.hasViewpos = meta->hasViewpos;
		std::memcpy( slot.vieworg, meta->vieworg, sizeof( slot.vieworg ) );
		std::memcpy( slot.viewaxis, meta->viewaxis, sizeof( slot.viewaxis ) );
	} else {
		slot.filename[0] = '\0';
		slot.silent = 0;
		slot.hasViewpos = 0;
	}

	/* Step 5: Submit 1-chunk BACKGROUND job to the shared engine pool. */
	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = q->config.scopeMask;
	desc.priority = JOB_PRIORITY_BACKGROUND;
	desc.flags = JOB_FLAG_NONE;
	desc.count = 1u;
	desc.grain = 1u;
	desc.fn = CaptureAsyncWorkerKernel;
	desc.input = slot.inputBuf.data;
	desc.inputBytes = slot.inputBytes;
	desc.output = slot.outputBuf.data;
	desc.outputBytes = slot.outputBuf.capacity;
	desc.userContext = &slot;
	desc.extraBytes = slotReserveBytes;

	jobRejectReason_t reject = JOB_REJECT_NONE;
	const jobGroup_t group = Jobs_SubmitRange( &desc, &reject );
	if ( !Jobs_GroupIsValid( group ) ) {
		/* Roll back slot reservation and fall back cleanly to sync after draining. */
		ResetEncodeSlotState( slot );
		--q->stats.nextCaptureId;
		++q->stats.backpressureDrains;
		++q->stats.syncFallbacks;
		q->stats.lastFallbackReason = ( reject == JOB_REJECT_SCOPE_CLOSED )
			? CL_CAPTURE_FALLBACK_SCOPE_CLOSED
			: CL_CAPTURE_FALLBACK_POOL_PRESSURE;
		return ExecuteSynchronousCapture( q, kind, codec, *image, pixels, inputBytes, meta, flags, outCaptureId );
	}

	slot.group = group;
	q->stats.currentBytes += slotReserveBytes;
	if ( q->stats.currentBytes > q->stats.peakBytes ) {
		q->stats.peakBytes = q->stats.currentBytes;
	}
	++q->stats.currentPendingJobs;
	if ( q->stats.currentPendingJobs > q->stats.peakPendingJobs ) {
		q->stats.peakPendingJobs = q->stats.currentPendingJobs;
	}
	++q->stats.asyncSubmitted;

	q->commitOrder.push_back( CommitOrderEntry{ kind, captureId, static_cast<uint32_t>( slotIdx ) } );
	q->stats.currentQueuedEntries = static_cast<uint32_t>( q->commitOrder.size() );
	if ( q->stats.currentQueuedEntries > q->stats.peakQueuedEntries ) {
		q->stats.peakQueuedEntries = q->stats.currentQueuedEntries;
	}

	if ( outCaptureId != nullptr ) {
		*outCaptureId = captureId;
	}
	return CL_CAPTURE_SUBMIT_QUEUED_ASYNC;
}

} // namespace

extern "C" {

/* =========================================================================
 * Synchronous parallel row conversion wrappers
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
	int *outUsedParallel )
{
	CaptureRowDispatchConfig cfg{};
	cfg.scopeMask = ( scopeMask != JOB_SCOPE_MASK_NONE ) ? scopeMask : JOB_SCOPE_MASK_FS;
	return static_cast<int>( R_CaptureConvertRgb24ToBgr24Rows(
		src, dst, width, height, srcStrideBytes, dstStrideBytes, flipVertical,
		allowParallel, minParallelPixels, rowGrain,
		allowParallel ? DispatchCaptureRowRangeOnPool : nullptr,
		&cfg, outUsedParallel ) );
}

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
	int *outUsedParallel )
{
	CaptureRowDispatchConfig cfg{};
	cfg.scopeMask = ( scopeMask != JOB_SCOPE_MASK_NONE ) ? scopeMask : JOB_SCOPE_MASK_FS;
	return static_cast<int>( R_CapturePrepPngRgb24Scanlines(
		src, dst, width, height, srcStrideBytes,
		allowParallel, minParallelPixels, rowGrain,
		allowParallel ? DispatchCaptureRowRangeOnPool : nullptr,
		&cfg, outUsedParallel ) );
}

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
	int *outUsedParallel )
{
	CaptureRowDispatchConfig cfg{};
	cfg.scopeMask = ( scopeMask != JOB_SCOPE_MASK_NONE ) ? scopeMask : JOB_SCOPE_MASK_FS;
	return static_cast<int>( R_CaptureFlipRgb24Rows(
		src, dst, width, height, srcStrideBytes, dstStrideBytes,
		allowParallel, minParallelPixels, rowGrain,
		allowParallel ? DispatchCaptureRowRangeOnPool : nullptr,
		&cfg, outUsedParallel ) );
}

/* =========================================================================
 * Reentrant codecs
 * ========================================================================= */

size_t CL_CaptureComputeOutputCapacity(
	clCaptureCodec_t codec,
	uint32_t width,
	uint32_t height,
	uint32_t dstLinePadAlign )
{
	if ( width == 0u || height == 0u || width > kCaptureHardMaxDim || height > kCaptureHardMaxDim ) {
		return 0u;
	}

	size_t lineBytes = 0u;
	if ( !Jobs_CheckedMulSize( static_cast<size_t>( width ), 3u, &lineBytes ) ) {
		return 0u;
	}

	switch ( codec ) {
	case CL_CAPTURE_CODEC_RAW_BGR24: {
		const uint32_t align = dstLinePadAlign > 0u ? dstLinePadAlign : 4u;
		const uint32_t dstStride = AlignUpU32( static_cast<uint32_t>( lineBytes ), align );
		size_t total = 0u;
		if ( dstStride == 0u || !Jobs_CheckedMulSize( static_cast<size_t>( dstStride ), static_cast<size_t>( height ), &total ) ||
		     total > static_cast<size_t>( INT_MAX ) ) {
			return 0u;
		}
		return total;
	}
	case CL_CAPTURE_CODEC_MJPEG:
	case CL_CAPTURE_CODEC_JPEG_FILE: {
		size_t pixels = 0u;
		size_t rgbaLike = 0u;
		size_t total = 0u;
		if ( !Jobs_CheckedMulSize( static_cast<size_t>( width ), static_cast<size_t>( height ), &pixels ) ||
		     !Jobs_CheckedMulSize( pixels, 4u, &rgbaLike ) ||
		     !Jobs_CheckedAddSize( rgbaLike, kJpegHeadroomBytes, &total ) ||
		     total > static_cast<size_t>( INT_MAX ) ) {
			return 0u;
		}
		return ( total < kJpegMinBufBytes ) ? kJpegMinBufBytes : total;
	}
	case CL_CAPTURE_CODEC_PNG_FILE: {
		size_t rowPlusFilter = 0u;
		size_t rawBytes = 0u;
		if ( !Jobs_CheckedAddSize( lineBytes, 1u, &rowPlusFilter ) ||
		     !Jobs_CheckedMulSize( rowPlusFilter, static_cast<size_t>( height ), &rawBytes ) ||
		     rawBytes > 0xFFFFFFFFu ) {
			return 0u;
		}
		const size_t numBlocks = ( rawBytes + ( kPngMaxStoredBlock - 1u ) ) / kPngMaxStoredBlock;
		size_t blockHdrBytes = 0u;
		size_t idatBytes = 0u;
		size_t pngBytes = 0u;
		if ( !Jobs_CheckedMulSize( numBlocks, 5u, &blockHdrBytes ) ||
		     !Jobs_CheckedAddSize( rawBytes, blockHdrBytes, &idatBytes ) ||
		     !Jobs_CheckedAddSize( idatBytes, 6u, &idatBytes ) ||
		     idatBytes > 0xFFFFFFFFu ) {
			return 0u;
		}
		const size_t fixedOverhead = kPngSignatureSize +
			( kPngChunkOverhead + kPngIhdrSize ) +
			kPngChunkOverhead +
			kPngChunkOverhead;
		if ( !Jobs_CheckedAddSize( fixedOverhead, idatBytes, &pngBytes ) ||
		     pngBytes > static_cast<size_t>( INT_MAX ) ) {
			return 0u;
		}
		return pngBytes;
	}
	case CL_CAPTURE_CODEC_TGA_FILE: {
		size_t pixelBytes = 0u;
		size_t total = 0u;
		if ( !Jobs_CheckedMulSize( lineBytes, static_cast<size_t>( height ), &pixelBytes ) ||
		     !Jobs_CheckedAddSize( pixelBytes, kTgaHeaderSize, &total ) ||
		     total > static_cast<size_t>( INT_MAX ) ) {
			return 0u;
		}
		return total;
	}
	case CL_CAPTURE_CODEC_BMP_FILE: {
		const uint32_t dstStride = AlignUpU32( static_cast<uint32_t>( lineBytes ), 4u );
		size_t pixelBytes = 0u;
		size_t total = 0u;
		if ( dstStride == 0u ||
		     !Jobs_CheckedMulSize( static_cast<size_t>( dstStride ), static_cast<size_t>( height ), &pixelBytes ) ||
		     !Jobs_CheckedAddSize( pixelBytes, kBmpHeaderSize, &total ) ||
		     total > static_cast<size_t>( INT_MAX ) ) {
			return 0u;
		}
		return total;
	}
	default:
		return 0u;
	}
}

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
	const jobRangeContext_t *cancelCtx )
{
	uint8_t *bufPtr = outBuf;
	size_t cap = outCapacity;
	return EncodeJpegCore(
		rgbPixels, width, height, srcStrideBytes, quality, flipVertical,
		&bufPtr, &cap, outCapacity, 0,
		outBytesWritten, errBuf, errCapacity, cancelCtx );
}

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
	const jobRangeContext_t *cancelCtx )
{
	if ( outBytesWritten != nullptr ) {
		*outBytesWritten = 0u;
	}
	if ( errBuf != nullptr && errCapacity > 0u ) {
		errBuf[0] = '\0';
	}
	if ( rgbPixels == nullptr || outBuf == nullptr || outBytesWritten == nullptr ) {
		CopyErrorString( errBuf, errCapacity, "Invalid PNG encode argument" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const size_t pngBytes = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_PNG_FILE, width, height, 1u );
	if ( pngBytes == 0u ) {
		CopyErrorString( errBuf, errCapacity, "Invalid PNG dimensions or size overflow" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const size_t rowBytes = static_cast<size_t>( width ) * 3u;
	if ( static_cast<size_t>( srcStrideBytes ) < rowBytes ) {
		CopyErrorString( errBuf, errCapacity, "Invalid PNG source stride" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( outCapacity < pngBytes ) {
		CopyErrorString( errBuf, errCapacity, "PNG output buffer too small" );
		return JOB_STATUS_OUT_OF_MEMORY;
	}

	const size_t rawBytes = ( rowBytes + 1u ) * static_cast<size_t>( height );
	const size_t numBlocks = ( rawBytes + ( kPngMaxStoredBlock - 1u ) ) / kPngMaxStoredBlock;
	const size_t idatBytes = 2u + rawBytes + numBlocks * 5u + 4u;

	std::vector<uint8_t> raw;
	try {
		raw.resize( rawBytes );
	} catch ( ... ) {
		CopyErrorString( errBuf, errCapacity, "Out of memory allocating PNG scanlines" );
		return JOB_STATUS_OUT_OF_MEMORY;
	}

	for ( uint32_t y = 0u; y < height; ++y ) {
		if ( cancelCtx != nullptr && ( y & 31u ) == 0u && Jobs_ShouldCancel( cancelCtx ) ) {
			return JOB_STATUS_CANCELLED;
		}
		const uint8_t *srcRow = rgbPixels + static_cast<size_t>( height - 1u - y ) * static_cast<size_t>( srcStrideBytes );
		uint8_t *dstRow = raw.data() + static_cast<size_t>( y ) * ( rowBytes + 1u );
		dstRow[0] = 0u; /* PNG_FilterType_None */
		std::memcpy( dstRow + 1u, srcRow, rowBytes );
	}

	if ( cancelCtx != nullptr && Jobs_ShouldCancel( cancelCtx ) ) {
		return JOB_STATUS_CANCELLED;
	}

	uint8_t ihdr[kPngIhdrSize];
	WriteU32BE( ihdr + 0, width );
	WriteU32BE( ihdr + 4, height );
	ihdr[8] = 8u;  /* 8-bit depth */
	ihdr[9] = 2u;  /* Truecolor RGB */
	ihdr[10] = 0u; /* Deflate */
	ihdr[11] = 0u; /* Adaptive filter method 0 */
	ihdr[12] = 0u; /* Non-interlaced */

	std::memcpy( outBuf, kPngSignature, kPngSignatureSize );
	uint8_t *out = outBuf + kPngSignatureSize;
	out = WritePngChunk( out, 0x49484452u /* IHDR */, ihdr, static_cast<uint32_t>( kPngIhdrSize ) );

	/* Write IDAT chunk directly into outBuf (no second intermediate idat allocation). */
	WriteU32BE( out, static_cast<uint32_t>( idatBytes ) );
	out += 4;
	uint8_t *idatTypeStart = out;
	WriteU32BE( out, 0x49444154u /* IDAT */ );
	out += 4;

	*out++ = 0x78u;
	*out++ = 0x01u;

	size_t remaining = rawBytes;
	size_t copied = 0u;
	while ( remaining > 0u ) {
		if ( cancelCtx != nullptr && Jobs_ShouldCancel( cancelCtx ) ) {
			return JOB_STATUS_CANCELLED;
		}
		const uint16_t blockBytes = ( remaining > kPngMaxStoredBlock )
			? static_cast<uint16_t>( kPngMaxStoredBlock )
			: static_cast<uint16_t>( remaining );
		const uint16_t nlen = static_cast<uint16_t>( ~blockBytes );
		*out++ = ( remaining <= kPngMaxStoredBlock ) ? 0x01u : 0x00u;
		*out++ = static_cast<uint8_t>( blockBytes & 0xFFu );
		*out++ = static_cast<uint8_t>( ( blockBytes >> 8 ) & 0xFFu );
		*out++ = static_cast<uint8_t>( nlen & 0xFFu );
		*out++ = static_cast<uint8_t>( ( nlen >> 8 ) & 0xFFu );
		std::memcpy( out, raw.data() + copied, blockBytes );
		out += blockBytes;
		copied += blockBytes;
		remaining -= blockBytes;
	}

	const uint32_t adler = ComputeAdler32( raw.data(), rawBytes );
	WriteU32BE( out, adler );
	out += 4;

	const uint32_t idatCrc = ComputeCrc32( idatTypeStart, idatBytes + 4u );
	WriteU32BE( out, idatCrc );
	out += 4;

	out = WritePngChunk( out, 0x49454E44u /* IEND */, nullptr, 0u );

	*outBytesWritten = static_cast<size_t>( out - outBuf );
	return JOB_STATUS_OK;
}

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
	const jobRangeContext_t *cancelCtx )
{
	if ( outBytesWritten != nullptr ) {
		*outBytesWritten = 0u;
	}
	if ( errBuf != nullptr && errCapacity > 0u ) {
		errBuf[0] = '\0';
	}
	if ( rgbPixels == nullptr || outBuf == nullptr || outBytesWritten == nullptr ) {
		CopyErrorString( errBuf, errCapacity, "Invalid TGA encode argument" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const size_t tgaBytes = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_TGA_FILE, width, height, 1u );
	if ( tgaBytes == 0u || width > 65535u || height > 65535u ) {
		CopyErrorString( errBuf, errCapacity, "Invalid TGA dimensions" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( outCapacity < tgaBytes ) {
		CopyErrorString( errBuf, errCapacity, "TGA output buffer too small" );
		return JOB_STATUS_OUT_OF_MEMORY;
	}
	if ( cancelCtx != nullptr && Jobs_ShouldCancel( cancelCtx ) ) {
		return JOB_STATUS_CANCELLED;
	}

	std::memset( outBuf, 0, kTgaHeaderSize );
	outBuf[2] = 2u; /* uncompressed RGB */
	outBuf[12] = static_cast<uint8_t>( width & 0xFFu );
	outBuf[13] = static_cast<uint8_t>( ( width >> 8 ) & 0xFFu );
	outBuf[14] = static_cast<uint8_t>( height & 0xFFu );
	outBuf[15] = static_cast<uint8_t>( ( height >> 8 ) & 0xFFu );
	outBuf[16] = 24u;

	const trCaptureRowStatus_t st = R_CaptureConvertRgb24ToBgr24Serial(
		rgbPixels, outBuf + kTgaHeaderSize, width, height, srcStrideBytes, width * 3u, 0 );
	if ( st != TR_CAPTURE_OK ) {
		CopyErrorString( errBuf, errCapacity, "TGA row conversion failed" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	*outBytesWritten = tgaBytes;
	return JOB_STATUS_OK;
}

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
	const jobRangeContext_t *cancelCtx )
{
	if ( outBytesWritten != nullptr ) {
		*outBytesWritten = 0u;
	}
	if ( errBuf != nullptr && errCapacity > 0u ) {
		errBuf[0] = '\0';
	}
	if ( rgbPixels == nullptr || outBuf == nullptr || outBytesWritten == nullptr ) {
		CopyErrorString( errBuf, errCapacity, "Invalid BMP encode argument" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const size_t bmpBytes = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_BMP_FILE, width, height, 4u );
	if ( bmpBytes == 0u ) {
		CopyErrorString( errBuf, errCapacity, "Invalid BMP dimensions" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( outCapacity < bmpBytes ) {
		CopyErrorString( errBuf, errCapacity, "BMP output buffer too small" );
		return JOB_STATUS_OUT_OF_MEMORY;
	}
	if ( cancelCtx != nullptr && Jobs_ShouldCancel( cancelCtx ) ) {
		return JOB_STATUS_CANCELLED;
	}

	const uint32_t dstStride = AlignUpU32( width * 3u, 4u );
	const size_t pixelBytes = static_cast<size_t>( dstStride ) * static_cast<size_t>( height );
	WriteBmpHeader( outBuf, width, height, static_cast<uint32_t>( pixelBytes ) );

	const trCaptureRowStatus_t st = R_CaptureConvertRgb24ToBgr24Serial(
		rgbPixels, outBuf + kBmpHeaderSize, width, height, srcStrideBytes, dstStride, 0 );
	if ( st != TR_CAPTURE_OK ) {
		CopyErrorString( errBuf, errCapacity, "BMP row conversion failed" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	*outBytesWritten = bmpBytes;
	return JOB_STATUS_OK;
}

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
	const jobRangeContext_t *cancelCtx )
{
	if ( outBytesWritten != nullptr ) {
		*outBytesWritten = 0u;
	}
	if ( errBuf != nullptr && errCapacity > 0u ) {
		errBuf[0] = '\0';
	}
	if ( rgbPixels == nullptr || outBuf == nullptr || outBytesWritten == nullptr ) {
		CopyErrorString( errBuf, errCapacity, "Invalid RAW AVI encode argument" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const uint32_t align = dstLinePadAlign > 0u ? dstLinePadAlign : 4u;
	const size_t rawBytes = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_RAW_BGR24, width, height, align );
	if ( rawBytes == 0u ) {
		CopyErrorString( errBuf, errCapacity, "Invalid RAW AVI dimensions" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( outCapacity < rawBytes ) {
		CopyErrorString( errBuf, errCapacity, "RAW AVI output buffer too small" );
		return JOB_STATUS_OUT_OF_MEMORY;
	}
	if ( cancelCtx != nullptr && Jobs_ShouldCancel( cancelCtx ) ) {
		return JOB_STATUS_CANCELLED;
	}

	const uint32_t dstStride = AlignUpU32( width * 3u, align );
	const trCaptureRowStatus_t st = R_CaptureConvertRgb24ToBgr24Serial(
		rgbPixels, outBuf, width, height, srcStrideBytes, dstStride, 0 );
	if ( st != TR_CAPTURE_OK ) {
		CopyErrorString( errBuf, errCapacity, "RAW AVI row conversion failed" );
		return JOB_STATUS_INVALID_ARGUMENT;
	}

	*outBytesWritten = rawBytes;
	return JOB_STATUS_OK;
}

/* =========================================================================
 * Bounded ordered capture queue C API
 * ========================================================================= */

void CL_CaptureQueue_DefaultConfig( clCaptureQueueConfig_t *outConfig ) {
	if ( outConfig == nullptr ) {
		return;
	}
	std::memset( outConfig, 0, sizeof( *outConfig ) );
	outConfig->maxPending = CL_CAPTURE_DEFAULT_MAX_PENDING;
	outConfig->maxBytes = CL_CAPTURE_DEFAULT_MAX_BYTES;
	outConfig->scopeMask = JOB_SCOPE_MASK_FS;
	outConfig->asyncEnabled = 0;
	outConfig->rowParallelEnabled = 0;
	outConfig->rowMinParallelPixels = CL_CAPTURE_DEFAULT_ROW_MIN_PIXELS;
	outConfig->rowGrain = 0u;
	outConfig->registerCleanup = 0;
}

clCaptureQueue_t *CL_CaptureQueue_Create( const clCaptureQueueConfig_t *config ) {
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_Create" );
	if ( Jobs_InKernelContext() ) {
		return nullptr;
	}

	clCaptureQueueConfig_t cfg{};
	if ( config != nullptr ) {
		cfg = *config;
	} else {
		CL_CaptureQueue_DefaultConfig( &cfg );
	}
	if ( cfg.scopeMask == JOB_SCOPE_MASK_NONE ) {
		cfg.scopeMask = JOB_SCOPE_MASK_FS;
	}
	if ( cfg.maxPending > CL_CAPTURE_HARD_MAX_PENDING ) {
		cfg.maxPending = CL_CAPTURE_HARD_MAX_PENDING;
	}
	if ( cfg.maxBytes > CL_CAPTURE_HARD_MAX_BYTES ) {
		cfg.maxBytes = CL_CAPTURE_HARD_MAX_BYTES;
	}

	clCaptureQueue_t *q = new ( std::nothrow ) clCaptureQueue_t();
	if ( q == nullptr ) {
		return nullptr;
	}

	q->config = cfg;
	q->encodeSlotCap = ( cfg.maxPending > 0u ) ? cfg.maxPending : 1u;
	q->audioSlotCap = q->encodeSlotCap * 8u + 16u;
	try {
		q->encodeSlots.resize( q->encodeSlotCap );
		q->audioSlots.resize( q->audioSlotCap );
	} catch ( ... ) {
		delete q;
		return nullptr;
	}

	q->stats.maxBytes = cfg.maxBytes;
	q->stats.maxPending = cfg.maxPending;

	if ( cfg.registerCleanup != 0 ) {
		q->cleanupHandle = Jobs_RegisterCleanup( cfg.scopeMask, QueueEmergencyCleanupThunk, q );
	}
	return q;
}

void CL_CaptureQueue_Destroy( clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_Destroy" );
	if ( Jobs_CleanupIsValid( queue->cleanupHandle ) ) {
		Jobs_UnregisterCleanup( queue->cleanupHandle );
		queue->cleanupHandle = JOB_CLEANUP_INVALID_INIT;
	}
	CL_CaptureQueue_Abort( queue );
	delete queue;
}

void CL_CaptureQueue_SetPolicy(
	clCaptureQueue_t *queue,
	int asyncEnabled,
	int rowParallelEnabled,
	uint32_t maxPending,
	size_t maxBytes,
	uint32_t rowMinParallelPixels )
{
	if ( queue == nullptr ) {
		return;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_SetPolicy" );

	if ( maxPending > CL_CAPTURE_HARD_MAX_PENDING ) {
		maxPending = CL_CAPTURE_HARD_MAX_PENDING;
	}
	if ( maxBytes > CL_CAPTURE_HARD_MAX_BYTES ) {
		maxBytes = CL_CAPTURE_HARD_MAX_BYTES;
	}

	if ( maxPending > queue->encodeSlotCap && queue->commitOrder.empty() ) {
		try {
			queue->encodeSlots.resize( maxPending );
			queue->encodeSlotCap = maxPending;
			const uint32_t newAudioCap = queue->encodeSlotCap * 8u + 16u;
			queue->audioSlots.resize( newAudioCap );
			queue->audioSlotCap = newAudioCap;
		} catch ( ... ) {
			maxPending = queue->encodeSlotCap;
		}
	} else if ( maxPending > queue->encodeSlotCap ) {
		maxPending = queue->encodeSlotCap;
	}

	queue->config.asyncEnabled = asyncEnabled ? 1 : 0;
	queue->config.rowParallelEnabled = rowParallelEnabled ? 1 : 0;
	queue->config.maxPending = maxPending;
	queue->config.maxBytes = maxBytes;
	queue->config.rowMinParallelPixels = rowMinParallelPixels;
	queue->stats.maxPending = maxPending;
	queue->stats.maxBytes = maxBytes;
}

clCaptureSubmitResult_t CL_CaptureQueue_SubmitVideo(
	clCaptureQueue_t *queue,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t *image,
	const uint8_t *pixels,
	uint32_t flags,
	uint64_t *outCaptureId )
{
	if ( codec != CL_CAPTURE_CODEC_MJPEG && codec != CL_CAPTURE_CODEC_RAW_BGR24 ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}
	return SubmitImageInternal( queue, CaptureEntryKind::Video, codec, image, pixels, nullptr, flags, outCaptureId );
}

clCaptureSubmitResult_t CL_CaptureQueue_SubmitScreenshot(
	clCaptureQueue_t *queue,
	clCaptureCodec_t codec,
	const clCaptureImageDesc_t *image,
	const uint8_t *pixels,
	const clCaptureScreenshotMeta_t *meta,
	uint32_t flags,
	uint64_t *outCaptureId )
{
	if ( codec != CL_CAPTURE_CODEC_JPEG_FILE && codec != CL_CAPTURE_CODEC_PNG_FILE &&
	     codec != CL_CAPTURE_CODEC_TGA_FILE && codec != CL_CAPTURE_CODEC_BMP_FILE ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}
	return SubmitImageInternal( queue, CaptureEntryKind::Screenshot, codec, image, pixels, meta, flags, outCaptureId );
}

clCaptureSubmitResult_t CL_CaptureQueue_SubmitAudio(
	clCaptureQueue_t *queue,
	const uint8_t *pcm,
	size_t size,
	uint64_t *outCaptureId )
{
	if ( Jobs_InKernelContext() ) {
		Jobs_AssertOwnerThread( "CL_CaptureQueue_SubmitAudio" );
		return CL_CAPTURE_SUBMIT_ERR_THREAD;
	}
	if ( queue == nullptr || ( size > 0u && pcm == nullptr ) ) {
		return CL_CAPTURE_SUBMIT_ERR_INVALID;
	}

	const int pumpRc = CL_CaptureQueue_Pump( queue );
	if ( pumpRc != 0 ) {
		return CL_CAPTURE_SUBMIT_ERR_WRITE;
	}

	/* If nothing is queued ahead of us, commit directly on owner thread with zero copy. */
	if ( queue->commitOrder.empty() ) {
		const uint64_t captureId = ++queue->stats.nextCaptureId;
		if ( outCaptureId != nullptr ) {
			*outCaptureId = captureId;
		}
		int rc = 0;
		if ( queue->config.sinks.writeAudioChunk != nullptr ) {
			rc = queue->config.sinks.writeAudioChunk( captureId, pcm, size, queue->config.sinks.user );
		}
		++queue->stats.audioCommitted;
		if ( rc != 0 ) {
			++queue->stats.writeErrors;
			if ( queue->config.sinks.onError != nullptr ) {
				queue->config.sinks.onError( captureId, nullptr, rc, "Owner audio write failed", queue->config.sinks.user );
			}
			return CL_CAPTURE_SUBMIT_ERR_WRITE;
		}
		return CL_CAPTURE_SUBMIT_SYNC_OK;
	}

	/* Otherwise buffer audio in the ordered commit stream so it never overtakes
	 * an earlier video frame! If budget or audio slots are full, flush preceding
	 * entries first and then commit directly. */
	size_t nextBytes = 0u;
	const int audioSlotIdx = FindFreeAudioSlot( queue );
	const bool fitsBudget = Jobs_CheckedAddSize( queue->stats.currentBytes, size, &nextBytes ) &&
	                        nextBytes <= queue->config.maxBytes;

	if ( audioSlotIdx < 0 || !fitsBudget ) {
		++queue->stats.backpressureDrains;
		const int flushRc = CL_CaptureQueue_Flush( queue );
		if ( flushRc != 0 ) {
			return CL_CAPTURE_SUBMIT_ERR_WRITE;
		}
		const uint64_t captureId = ++queue->stats.nextCaptureId;
		if ( outCaptureId != nullptr ) {
			*outCaptureId = captureId;
		}
		int rc = 0;
		if ( queue->config.sinks.writeAudioChunk != nullptr ) {
			rc = queue->config.sinks.writeAudioChunk( captureId, pcm, size, queue->config.sinks.user );
		}
		++queue->stats.audioCommitted;
		if ( rc != 0 ) {
			++queue->stats.writeErrors;
			if ( queue->config.sinks.onError != nullptr ) {
				queue->config.sinks.onError( captureId, nullptr, rc, "Owner audio write failed", queue->config.sinks.user );
			}
			return CL_CAPTURE_SUBMIT_ERR_WRITE;
		}
		return CL_CAPTURE_SUBMIT_SYNC_OK;
	}

	CaptureAudioSlot &aslot = queue->audioSlots[static_cast<size_t>( audioSlotIdx )];
	if ( !aslot.pcmBuf.Ensure( size ) ) {
		return CL_CAPTURE_SUBMIT_ERR_OOM;
	}
	if ( size > 0u ) {
		std::memcpy( aslot.pcmBuf.data, pcm, size );
	}
	const uint64_t captureId = ++queue->stats.nextCaptureId;
	aslot.inUse = true;
	aslot.captureId = captureId;
	aslot.pcmBytes = size;

	queue->stats.currentBytes += size;
	if ( queue->stats.currentBytes > queue->stats.peakBytes ) {
		queue->stats.peakBytes = queue->stats.currentBytes;
	}
	++queue->stats.audioQueued;

	queue->commitOrder.push_back( CommitOrderEntry{
		CaptureEntryKind::Audio, captureId, static_cast<uint32_t>( audioSlotIdx ) } );
	queue->stats.currentQueuedEntries = static_cast<uint32_t>( queue->commitOrder.size() );
	if ( queue->stats.currentQueuedEntries > queue->stats.peakQueuedEntries ) {
		queue->stats.peakQueuedEntries = queue->stats.currentQueuedEntries;
	}

	if ( outCaptureId != nullptr ) {
		*outCaptureId = captureId;
	}
	return CL_CAPTURE_SUBMIT_QUEUED_ASYNC;
}

int CL_CaptureQueue_Pump( clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return 0;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_Pump" );
	if ( Jobs_InKernelContext() ) {
		return -1;
	}
	return DrainHeadLoop( queue, false );
}

int CL_CaptureQueue_Flush( clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return 0;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_Flush" );
	if ( Jobs_InKernelContext() ) {
		return -1;
	}
	return DrainHeadLoop( queue, true );
}

void CL_CaptureQueue_Abort( clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_Abort" );
	if ( Jobs_InKernelContext() ) {
		return;
	}

	/* Cancel all pending async jobs first so workers exit promptly. */
	for ( auto &slot : queue->encodeSlots ) {
		if ( slot.inUse && Jobs_GroupIsValid( slot.group ) ) {
			Jobs_CancelGroup( slot.group );
		}
	}

	/* Wait for every active worker to finish and release every group handle
	 * before resetting or freeing any slot buffer. */
	for ( auto &slot : queue->encodeSlots ) {
		if ( slot.inUse && Jobs_GroupIsValid( slot.group ) ) {
			Jobs_Wait( slot.group, nullptr );
			Jobs_Release( slot.group );
			slot.group = JOB_GROUP_INVALID_INIT;
		}
	}

	queue->stats.abortedEntries += static_cast<uint64_t>( queue->commitOrder.size() );
	queue->commitOrder.clear();

	for ( auto &slot : queue->encodeSlots ) {
		ResetEncodeSlotState( slot );
		slot.inputBuf.Reset();
		slot.outputBuf.Reset();
	}
	for ( auto &aslot : queue->audioSlots ) {
		ResetAudioSlotState( aslot );
		aslot.pcmBuf.Reset();
	}
	ResetEncodeSlotState( queue->syncSlot );
	queue->syncSlot.inputBuf.Reset();
	queue->syncSlot.outputBuf.Reset();

	queue->activeCommitEncodeSlot = -1;
	queue->activeCommitAudioSlot = -1;
	queue->stats.currentPendingJobs = 0u;
	queue->stats.currentQueuedEntries = 0u;
	queue->stats.currentBytes = 0u;
}

uint32_t CL_CaptureQueue_PendingCount( const clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return 0u;
	}
	return queue->stats.currentQueuedEntries;
}

size_t CL_CaptureQueue_CurrentBytes( const clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return 0u;
	}
	return queue->stats.currentBytes;
}

int CL_CaptureQueue_HasPendingPath( const clCaptureQueue_t *queue, const char *filename ) {
	if ( queue == nullptr || filename == nullptr || filename[0] == '\0' ) {
		return 0;
	}
	for ( const auto &entry : queue->commitOrder ) {
		if ( entry.kind == CaptureEntryKind::Screenshot ) {
			const CaptureEncodeSlot &slot = queue->encodeSlots[entry.slotIndex];
			if ( std::strcmp( slot.filename, filename ) == 0 ) {
				return 1;
			}
		}
	}
	return 0;
}

void CL_CaptureQueue_GetStats( const clCaptureQueue_t *queue, clCaptureQueueStats_t *outStats ) {
	if ( outStats == nullptr ) {
		return;
	}
	if ( queue == nullptr ) {
		std::memset( outStats, 0, sizeof( *outStats ) );
		return;
	}
	*outStats = queue->stats;
}

void CL_CaptureQueue_ResetStats( clCaptureQueue_t *queue ) {
	if ( queue == nullptr ) {
		return;
	}
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureQueue_ResetStats" );
	const uint64_t nextId = queue->stats.nextCaptureId;
	const uint32_t curJobs = queue->stats.currentPendingJobs;
	const uint32_t curEntries = queue->stats.currentQueuedEntries;
	const size_t curBytes = queue->stats.currentBytes;
	const size_t maxBytes = queue->stats.maxBytes;
	const uint32_t maxPending = queue->stats.maxPending;
	std::memset( &queue->stats, 0, sizeof( queue->stats ) );
	queue->stats.nextCaptureId = nextId;
	queue->stats.currentPendingJobs = curJobs;
	queue->stats.currentQueuedEntries = curEntries;
	queue->stats.peakPendingJobs = curJobs;
	queue->stats.peakQueuedEntries = curEntries;
	queue->stats.currentBytes = curBytes;
	queue->stats.peakBytes = curBytes;
	queue->stats.maxBytes = maxBytes;
	queue->stats.maxPending = maxPending;
}

const char *CL_CaptureFallbackReasonName( clCaptureFallbackReason_t reason ) {
	switch ( reason ) {
	case CL_CAPTURE_FALLBACK_NONE:               return "none";
	case CL_CAPTURE_FALLBACK_DISABLED:           return "disabled";
	case CL_CAPTURE_FALLBACK_ZERO_WORKERS:       return "zero_workers";
	case CL_CAPTURE_FALLBACK_IMMEDIATE_REQUIRED: return "immediate_required";
	case CL_CAPTURE_FALLBACK_QUEUE_FULL:         return "queue_full";
	case CL_CAPTURE_FALLBACK_BUDGET_FULL:        return "budget_full";
	case CL_CAPTURE_FALLBACK_POOL_PRESSURE:      return "pool_pressure";
	case CL_CAPTURE_FALLBACK_SCOPE_CLOSED:       return "scope_closed";
	default:                                     return "unknown";
	}
}

/* =========================================================================
 * Engine client singleton integration (omitted in standalone test harness)
 * ========================================================================= */
#ifndef FNTECH3_CAPTURE_JOBS_STANDALONE

static cvar_t *cl_jobCapture = nullptr;
static cvar_t *cl_jobCaptureRowParallel = nullptr;
static cvar_t *cl_jobCaptureMaxPending = nullptr;
static cvar_t *cl_jobCaptureMaxBytes = nullptr;
static cvar_t *cl_jobCaptureRowMinPixels = nullptr;

static clCaptureQueue_t *s_aviQueue = nullptr;
static clCaptureQueue_t *s_screenshotQueue = nullptr;

static void CL_CaptureJobs_SyncPolicy( clCaptureQueue_t *q, int asyncMode ) {
	if ( q == nullptr ) {
		return;
	}
	const int rowPar = ( cl_jobCaptureRowParallel != nullptr && cl_jobCaptureRowParallel->integer != 0 ) ? 1 : 0;
	const uint32_t maxPend = ( cl_jobCaptureMaxPending != nullptr && cl_jobCaptureMaxPending->integer > 0 )
		? static_cast<uint32_t>( cl_jobCaptureMaxPending->integer )
		: CL_CAPTURE_DEFAULT_MAX_PENDING;
	const size_t maxBytes = ( cl_jobCaptureMaxBytes != nullptr && cl_jobCaptureMaxBytes->integer > 0 )
		? static_cast<size_t>( cl_jobCaptureMaxBytes->integer )
		: CL_CAPTURE_DEFAULT_MAX_BYTES;
	const uint32_t minPx = ( cl_jobCaptureRowMinPixels != nullptr && cl_jobCaptureRowMinPixels->integer >= 0 )
		? static_cast<uint32_t>( cl_jobCaptureRowMinPixels->integer )
		: CL_CAPTURE_DEFAULT_ROW_MIN_PIXELS;

	CL_CaptureQueue_SetPolicy( q, asyncMode, rowPar, maxPend, maxBytes, minPx );
}

static void CL_CaptureJobs_OnErrorOwner(
	uint64_t captureId,
	const char *filenameOrNull,
	int status,
	const char *message,
	void * )
{
	if ( filenameOrNull != nullptr && filenameOrNull[0] != '\0' ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: capture #%llu (%s) failed (status=%d): %s\n",
			static_cast<unsigned long long>( captureId ), filenameOrNull, status,
			message != nullptr ? message : "error" );
	} else {
		Com_Printf( S_COLOR_YELLOW "WARNING: capture #%llu failed (status=%d): %s\n",
			static_cast<unsigned long long>( captureId ), status,
			message != nullptr ? message : "error" );
	}
}

static int CL_CaptureJobs_WriteScreenshotOwner(
	uint64_t,
	const char *filename,
	const uint8_t *data,
	size_t size,
	int,
	int,
	const float[3],
	const float[9],
	void * )
{
	if ( filename == nullptr || filename[0] == '\0' || data == nullptr || size == 0u ||
	     size > static_cast<size_t>( INT_MAX ) ) {
		return -1;
	}
	FS_WriteFile( filename, data, static_cast<int>( size ) );
	return 0;
}

static void CL_CaptureJobs_EnsureCvars( void ) {
	if ( cl_jobCapture != nullptr ) {
		return;
	}
	cl_jobCapture = Cvar_Get( "cl_jobCapture", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_jobCapture, "0", "2", CV_INTEGER );
	Cvar_SetDescription( cl_jobCapture,
		"Bounded asynchronous capture encoding on the engine job pool (0 = off, 1 = async AVI frames, 2 = async AVI + deferred non-immediate JPEG screenshots)." );

	cl_jobCaptureRowParallel = Cvar_Get( "cl_jobCaptureRowParallel", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_jobCaptureRowParallel, "0", "1", CV_INTEGER );
	Cvar_SetDescription( cl_jobCaptureRowParallel,
		"Parallelize independent scanline row conversions for AVI/TGA/BMP/PNG captures via the shared engine job pool." );

	cl_jobCaptureMaxPending = Cvar_Get( "cl_jobCaptureMaxPending", "4", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_jobCaptureMaxPending, "1", "32", CV_INTEGER );
	Cvar_SetDescription( cl_jobCaptureMaxPending,
		"Maximum in-flight asynchronous capture encode jobs before draining and falling back synchronously." );

	cl_jobCaptureMaxBytes = Cvar_Get( "cl_jobCaptureMaxBytes", "33554432", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_jobCaptureMaxBytes, "1048576", "134217728", CV_INTEGER );
	Cvar_SetDescription( cl_jobCaptureMaxBytes,
		"Maximum byte budget for owned asynchronous capture ring buffers." );

	cl_jobCaptureRowMinPixels = Cvar_Get( "cl_jobCaptureRowMinPixels", "262144", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_jobCaptureRowMinPixels, "0", "1073741824", CV_INTEGER );
	Cvar_SetDescription( cl_jobCaptureRowMinPixels,
		"Minimum pixel count before parallelizing capture row conversions." );
}

void CL_CaptureJobs_Init( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureJobs_Init" );
	CL_CaptureJobs_EnsureCvars();

	if ( s_screenshotQueue == nullptr ) {
		clCaptureQueueConfig_t cfg{};
		CL_CaptureQueue_DefaultConfig( &cfg );
		cfg.scopeMask = JOB_SCOPE_MASK_FS;
		cfg.registerCleanup = 1;
		cfg.sinks.writeScreenshot = CL_CaptureJobs_WriteScreenshotOwner;
		cfg.sinks.onError = CL_CaptureJobs_OnErrorOwner;
		s_screenshotQueue = CL_CaptureQueue_Create( &cfg );
	}
}

void CL_CaptureJobs_Shutdown( void ) {
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureJobs_Shutdown" );
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_aviQueue );
		CL_CaptureQueue_Destroy( s_aviQueue );
		s_aviQueue = nullptr;
	}
	if ( s_screenshotQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_screenshotQueue );
		CL_CaptureQueue_Destroy( s_screenshotQueue );
		s_screenshotQueue = nullptr;
	}
}

void CL_CaptureJobs_Pump( void ) {
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Pump( s_aviQueue );
	}
	if ( s_screenshotQueue != nullptr ) {
		CL_CaptureQueue_Pump( s_screenshotQueue );
	}
}

void CL_CaptureJobs_FlushAll( void ) {
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_aviQueue );
	}
	if ( s_screenshotQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_screenshotQueue );
	}
}

void CL_CaptureJobs_AviOpen( clAviWriteVideoFn_t writeVideo, clAviWriteAudioFn_t writeAudio, void *user ) {
	JOBS_ASSERT_OWNER_THREAD( "CL_CaptureJobs_AviOpen" );
	CL_CaptureJobs_EnsureCvars();

	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Destroy( s_aviQueue );
		s_aviQueue = nullptr;
	}

	clCaptureQueueConfig_t cfg{};
	CL_CaptureQueue_DefaultConfig( &cfg );
	cfg.scopeMask = JOB_SCOPE_MASK_FS;
	cfg.registerCleanup = 1;
	cfg.sinks.writeVideoFrame = writeVideo;
	cfg.sinks.writeAudioChunk = writeAudio;
	cfg.sinks.onError = CL_CaptureJobs_OnErrorOwner;
	cfg.sinks.user = user;
	s_aviQueue = CL_CaptureQueue_Create( &cfg );
	CL_CaptureJobs_SyncPolicy( s_aviQueue, CL_CaptureJobs_AviAsyncEnabled() );
}

void CL_CaptureJobs_AviFlush( void ) {
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_aviQueue );
	}
}

void CL_CaptureJobs_AviAbort( void ) {
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Abort( s_aviQueue );
	}
}

void CL_CaptureJobs_AviPump( void ) {
	if ( s_aviQueue != nullptr ) {
		CL_CaptureQueue_Pump( s_aviQueue );
	}
}

int CL_CaptureJobs_AviHasPending( void ) {
	return ( s_aviQueue != nullptr && CL_CaptureQueue_PendingCount( s_aviQueue ) > 0u ) ? 1 : 0;
}

int CL_CaptureJobs_AviAsyncEnabled( void ) {
	CL_CaptureJobs_EnsureCvars();
	return ( cl_jobCapture != nullptr && cl_jobCapture->integer >= 1 &&
	         Jobs_IsInitialized() && Jobs_WorkerCount() > 0u )
		? 1
		: 0;
}

int CL_CaptureJobs_AviSubmitMjpeg(
	const uint8_t *rgbBottomUp,
	uint32_t width,
	uint32_t height,
	uint32_t srcStrideBytes,
	int quality )
{
	if ( s_aviQueue == nullptr ) {
		return static_cast<int>( CL_CAPTURE_SUBMIT_ERR_INVALID );
	}
	CL_CaptureJobs_SyncPolicy( s_aviQueue, CL_CaptureJobs_AviAsyncEnabled() );

	clCaptureImageDesc_t img{};
	img.width = width;
	img.height = height;
	img.srcStrideBytes = srcStrideBytes;
	img.dstLinePadAlign = 4u;
	img.quality = quality;
	img.flipVertical = 1;

	return static_cast<int>( CL_CaptureQueue_SubmitVideo(
		s_aviQueue, CL_CAPTURE_CODEC_MJPEG, &img, rgbBottomUp, CL_CAPTURE_FLAG_NONE, nullptr ) );
}

int CL_CaptureJobs_AviSubmitAudio( const uint8_t *pcm, size_t size ) {
	if ( s_aviQueue == nullptr ) {
		return static_cast<int>( CL_CAPTURE_SUBMIT_ERR_INVALID );
	}
	return static_cast<int>( CL_CaptureQueue_SubmitAudio( s_aviQueue, pcm, size, nullptr ) );
}

int CL_CaptureJobs_ScreenshotAsyncEnabled( void ) {
	CL_CaptureJobs_EnsureCvars();
	if ( cl_captureActive != nullptr && cl_captureActive->integer != 0 ) {
		/* Cubemaps and levelshots require immediate synchronous completion. */
		return 0;
	}
	return ( cl_jobCapture != nullptr && cl_jobCapture->integer >= 2 &&
	         Jobs_IsInitialized() && Jobs_WorkerCount() > 0u )
		? 1
		: 0;
}

int CL_CaptureJobs_ScreenshotSaveJpeg(
	const char *filename,
	int quality,
	uint32_t width,
	uint32_t height,
	const uint8_t *rgbBottomUp,
	uint32_t srcStrideBytes,
	int forceSync )
{
	CL_CaptureJobs_Init();
	if ( s_screenshotQueue == nullptr ) {
		return static_cast<int>( CL_CAPTURE_SUBMIT_ERR_OOM );
	}
	const int allowAsync = ( !forceSync && CL_CaptureJobs_ScreenshotAsyncEnabled() ) ? 1 : 0;
	CL_CaptureJobs_SyncPolicy( s_screenshotQueue, allowAsync );

	/* If an earlier async screenshot targeted the exact same path, flush first
	 * so overwriting preserves exact chronological order. */
	if ( allowAsync && CL_CaptureQueue_HasPendingPath( s_screenshotQueue, filename ) ) {
		CL_CaptureQueue_Flush( s_screenshotQueue );
	}

	clCaptureImageDesc_t img{};
	img.width = width;
	img.height = height;
	img.srcStrideBytes = srcStrideBytes;
	img.dstLinePadAlign = 1u;
	img.quality = quality;
	img.flipVertical = 1;

	clCaptureScreenshotMeta_t meta{};
	meta.filename = filename;

	const uint32_t flags = allowAsync ? CL_CAPTURE_FLAG_NONE : CL_CAPTURE_FLAG_IMMEDIATE_SYNC;
	return static_cast<int>( CL_CaptureQueue_SubmitScreenshot(
		s_screenshotQueue, CL_CAPTURE_CODEC_JPEG_FILE, &img, rgbBottomUp, &meta, flags, nullptr ) );
}

void CL_CaptureJobs_ScreenshotFlush( void ) {
	if ( s_screenshotQueue != nullptr ) {
		CL_CaptureQueue_Flush( s_screenshotQueue );
	}
}

#endif /* !FNTECH3_CAPTURE_JOBS_STANDALONE */

} // extern "C"
