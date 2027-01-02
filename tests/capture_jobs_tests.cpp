/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * Exhaustive correctness, edge-case, failure-injection, lifecycle, AVI
 * interleave/split integrity, and benchmark suite for JOB-09 capture encoding
 * (code/client/cl_capture_jobs.{h,cpp} and code/renderercommon/tr_capture_rows.h).
 *
 * Modes:
 *   (default)       Run full unit, parity, failure, and lifecycle suite under watchdog.
 *   --bench         Measure row conversion & MJPEG/AVI frame encoding latency
 *                   (p50/p95/p99) and owner-thread stall reduction at 1280x720
 *                   and 1920x1080 across 0, 1, 2, 4 workers.
 *   --bench-json    Same benchmark sweep, emitting machine-readable JSON.
 */

#include "../code/client/cl_capture_jobs.h"
#include "../code/qcommon/jobs.h"
#include "../code/renderercommon/tr_capture_rows.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <jpeglib.h>

#define TEST_CHECK( cond ) do { \
	if ( !( cond ) ) { \
		std::fprintf( stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond ); \
		std::fflush( stderr ); \
		std::exit( 1 ); \
	} \
} while ( 0 )

namespace {

/* =========================================================================
 * Watchdog thread to catch any hang/deadlock deterministically
 * ========================================================================= */
struct Watchdog {
	std::atomic<bool> done{ false };
	std::mutex        mtx;
	std::condition_variable cv;
	std::thread       thread;

	explicit Watchdog( int seconds ) {
		thread = std::thread( [this, seconds]() {
			std::unique_lock<std::mutex> lock( mtx );
			if ( !cv.wait_for( lock, std::chrono::seconds( seconds ), [this]() { return done.load(); } ) ) {
				std::fprintf( stderr, "FATAL: fntech3_capture_jobs_tests watchdog expired after %d seconds!\n", seconds );
				std::fflush( stderr );
				std::abort();
			}
		} );
	}

	~Watchdog() {
		{
			std::lock_guard<std::mutex> lock( mtx );
			done.store( true );
		}
		cv.notify_all();
		if ( thread.joinable() ) {
			thread.join();
		}
	}
};

/* =========================================================================
 * Owner-thread violation tracker (active across every test!)
 * ========================================================================= */
static std::atomic<uint64_t> g_threadViolations{ 0u };
static std::thread::id g_ownerThreadId;

static void OnThreadViolation( const char *iface, void * ) {
	g_threadViolations.fetch_add( 1u, std::memory_order_relaxed );
	std::fprintf( stderr, "THREAD GUARD VIOLATION on worker: %s\n", iface ? iface : "(null)" );
	std::fflush( stderr );
}

/* =========================================================================
 * Guarded buffer allocator (detects any OOB read/write by workers or codecs)
 * ========================================================================= */
constexpr size_t  kGuardBytes = 64u;
constexpr uint8_t kGuardByte = 0xA5u;

struct GuardedBuf {
	std::vector<uint8_t> raw;
	size_t               size = 0u;

	explicit GuardedBuf( size_t n ) : size( n ) {
		TEST_CHECK( n <= 128u * 1024u * 1024u );
		raw.assign( n + kGuardBytes * 2u, static_cast<uint8_t>( 0x5Au ) );
		std::memset( raw.data(), kGuardByte, kGuardBytes );
		std::memset( raw.data() + kGuardBytes + n, kGuardByte, kGuardBytes );
	}

	uint8_t *data() {
		return raw.data() + kGuardBytes;
	}
	const uint8_t *data() const {
		return raw.data() + kGuardBytes;
	}

	void VerifyGuards() const {
		for ( size_t i = 0u; i < kGuardBytes; ++i ) {
			TEST_CHECK( raw[i] == kGuardByte );
			TEST_CHECK( raw[kGuardBytes + size + i] == kGuardByte );
		}
	}
};

static uint32_t AlignUp( uint32_t v, uint32_t align ) {
	if ( align <= 1u ) {
		return v;
	}
	return ( ( v + align - 1u ) / align ) * align;
}

static uint8_t TriangleWave255( uint32_t v ) {
	const uint32_t m = v % 510u;
	return static_cast<uint8_t>( m <= 255u ? m : ( 510u - m ) );
}

static void FillPatternRgb24( uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride, uint32_t seed ) {
	std::memset( buf, 0xCC, static_cast<size_t>( stride ) * static_cast<size_t>( h ) );
	const uint32_t wm = ( w > 1u ) ? ( w - 1u ) : 1u;
	const uint32_t hm = ( h > 1u ) ? ( h - 1u ) : 1u;
	for ( uint32_t y = 0u; y < h; ++y ) {
		uint8_t *row = buf + static_cast<size_t>( y ) * static_cast<size_t>( stride );
		for ( uint32_t x = 0u; x < w; ++x ) {
			/* Continuous spatially-varying RGB channels so flipped rows, wrong
			 * strides, or swapped R/B immediately drop PSNR below 15 dB while
			 * legitimate JPEG Q>=75 maintains > 35 dB PSNR. */
			const uint32_t r = ( x * 255u ) / wm + ( y / 8u ) * 3u + ( seed * 19u );
			const uint32_t g = ( y * 255u ) / hm + ( x / 8u ) * 5u + ( seed * 37u );
			const uint32_t b = ( ( ( x + y ) * 255u ) / ( wm + hm ) ) + ( ( x / 16u ) ^ ( y / 16u ) ) * 7u + ( seed * 53u );
			row[x * 3u + 0u] = TriangleWave255( r );
			row[x * 3u + 1u] = TriangleWave255( g );
			row[x * 3u + 2u] = TriangleWave255( b );
		}
	}
}

static void FillNoiseRgb24( uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride, uint32_t seed ) {
	uint32_t x = seed ^ 0x9E3779B9u;
	for ( uint32_t y = 0u; y < h; ++y ) {
		uint8_t *row = buf + static_cast<size_t>( y ) * static_cast<size_t>( stride );
		for ( uint32_t i = 0u; i < w * 3u; ++i ) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			row[i] = static_cast<uint8_t>( x & 0xFFu );
		}
		for ( uint32_t i = w * 3u; i < stride; ++i ) {
			row[i] = 0xDEu;
		}
	}
}

/* =========================================================================
 * Independent verbatim serial oracles (row conversion + R_SavePNG + JPEG decode)
 * ========================================================================= */
static void OracleRgbToBgr(
	const uint8_t *src, uint8_t *dst,
	uint32_t w, uint32_t h,
	uint32_t srcStride, uint32_t dstStride,
	bool flipVertical )
{
	const size_t lineBytes = static_cast<size_t>( w ) * 3u;
	const size_t pad = static_cast<size_t>( dstStride ) - lineBytes;
	for ( uint32_t y = 0u; y < h; ++y ) {
		const uint32_t sy = flipVertical ? ( h - 1u - y ) : y;
		const uint8_t *s = src + static_cast<size_t>( sy ) * srcStride;
		uint8_t *d = dst + static_cast<size_t>( y ) * dstStride;
		for ( uint32_t x = 0u; x < w; ++x ) {
			d[x * 3u + 0u] = s[x * 3u + 2u];
			d[x * 3u + 1u] = s[x * 3u + 1u];
			d[x * 3u + 2u] = s[x * 3u + 0u];
		}
		if ( pad > 0u ) {
			std::memset( d + lineBytes, 0, pad );
		}
	}
}

static void OraclePrepPngScanlines(
	const uint8_t *src, uint8_t *dst,
	uint32_t w, uint32_t h, uint32_t srcStride )
{
	const size_t rowBytes = static_cast<size_t>( w ) * 3u;
	size_t pos = 0u;
	for ( uint32_t y = 0u; y < h; ++y ) {
		const uint8_t *s = src + static_cast<size_t>( h - 1u - y ) * srcStride;
		dst[pos++] = 0u;
		std::memcpy( dst + pos, s, rowBytes );
		pos += rowBytes;
	}
}

static void OracleFlipRgb(
	const uint8_t *src, uint8_t *dst,
	uint32_t w, uint32_t h, uint32_t srcStride, uint32_t dstStride )
{
	const size_t rowBytes = static_cast<size_t>( w ) * 3u;
	const size_t pad = static_cast<size_t>( dstStride ) - rowBytes;
	for ( uint32_t y = 0u; y < h; ++y ) {
		const uint8_t *s = src + static_cast<size_t>( h - 1u - y ) * srcStride;
		uint8_t *d = dst + static_cast<size_t>( y ) * dstStride;
		std::memcpy( d, s, rowBytes );
		if ( pad > 0u ) {
			std::memset( d + rowBytes, 0, pad );
		}
	}
}

/* Verbatim reference copy of R_SavePNG's bit-by-bit CRC32 + Adler32 + PNG builder */
static uint32_t OracleCrc32( const uint8_t *data, size_t len ) {
	uint32_t crc = 0xFFFFFFFFu;
	for ( size_t i = 0u; i < len; ++i ) {
		crc ^= data[i];
		for ( int b = 0; b < 8; ++b ) {
			crc = ( crc & 1u ) ? ( ( crc >> 1 ) ^ 0xEDB88320u ) : ( crc >> 1 );
		}
	}
	return ~crc;
}

static uint32_t OracleAdler32( const uint8_t *data, size_t len ) {
	uint32_t s1 = 1u, s2 = 0u;
	for ( size_t i = 0u; i < len; ++i ) {
		s1 = ( s1 + data[i] ) % 65521u;
		s2 = ( s2 + s1 ) % 65521u;
	}
	return ( s2 << 16 ) | s1;
}

static void OraclePutBE32( uint8_t *p, uint32_t v ) {
	p[0] = static_cast<uint8_t>( ( v >> 24 ) & 0xFFu );
	p[1] = static_cast<uint8_t>( ( v >> 16 ) & 0xFFu );
	p[2] = static_cast<uint8_t>( ( v >> 8 ) & 0xFFu );
	p[3] = static_cast<uint8_t>( v & 0xFFu );
}

static uint32_t ReadBE32( const uint8_t *p ) {
	return ( static_cast<uint32_t>( p[0] ) << 24 ) |
	       ( static_cast<uint32_t>( p[1] ) << 16 ) |
	       ( static_cast<uint32_t>( p[2] ) << 8 ) |
	       static_cast<uint32_t>( p[3] );
}

static uint32_t ReadLE32( const uint8_t *p ) {
	return static_cast<uint32_t>( p[0] ) |
	       ( static_cast<uint32_t>( p[1] ) << 8 ) |
	       ( static_cast<uint32_t>( p[2] ) << 16 ) |
	       ( static_cast<uint32_t>( p[3] ) << 24 );
}

static uint16_t ReadLE16( const uint8_t *p ) {
	return static_cast<uint16_t>( static_cast<uint16_t>( p[0] ) |
	                              ( static_cast<uint16_t>( p[1] ) << 8 ) );
}

static std::vector<uint8_t> OracleBuildPng( const uint8_t *pic, uint32_t w, uint32_t h, uint32_t srcStride ) {
	const size_t rowBytes = static_cast<size_t>( w ) * 3u;
	const size_t rawBytes = ( rowBytes + 1u ) * static_cast<size_t>( h );
	const size_t numBlocks = ( rawBytes + 65534u ) / 65535u;
	const size_t idatBytes = 2u + rawBytes + numBlocks * 5u + 4u;
	const size_t pngBytes = 8u + ( 12u + 13u ) + ( 12u + idatBytes ) + 12u;

	std::vector<uint8_t> raw( rawBytes );
	OraclePrepPngScanlines( pic, raw.data(), w, h, srcStride );

	std::vector<uint8_t> idat( idatBytes );
	size_t p = 0u;
	idat[p++] = 0x78u;
	idat[p++] = 0x01u;
	size_t rem = rawBytes, off = 0u;
	while ( rem > 0u ) {
		const uint16_t blk = rem > 65535u ? 65535u : static_cast<uint16_t>( rem );
		const uint16_t nlen = static_cast<uint16_t>( ~blk );
		idat[p++] = rem <= 65535u ? 0x01u : 0x00u;
		idat[p++] = static_cast<uint8_t>( blk & 0xFFu );
		idat[p++] = static_cast<uint8_t>( ( blk >> 8 ) & 0xFFu );
		idat[p++] = static_cast<uint8_t>( nlen & 0xFFu );
		idat[p++] = static_cast<uint8_t>( ( nlen >> 8 ) & 0xFFu );
		std::memcpy( idat.data() + p, raw.data() + off, blk );
		p += blk;
		off += blk;
		rem -= blk;
	}
	OraclePutBE32( idat.data() + p, OracleAdler32( raw.data(), rawBytes ) );

	std::vector<uint8_t> png( pngBytes );
	static const uint8_t sig[8] = { 0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au };
	std::memcpy( png.data(), sig, 8u );
	uint8_t *out = png.data() + 8u;

	auto putChunk = [&]( uint32_t type, const uint8_t *data, uint32_t len ) {
		OraclePutBE32( out, len );
		out += 4;
		OraclePutBE32( out, type );
		out += 4;
		if ( len > 0u && data ) {
			std::memcpy( out, data, len );
		}
		const uint32_t crc = OracleCrc32( out - 4, static_cast<size_t>( len ) + 4u );
		out += len;
		OraclePutBE32( out, crc );
		out += 4;
	};

	uint8_t ihdr[13];
	OraclePutBE32( ihdr + 0, w );
	OraclePutBE32( ihdr + 4, h );
	ihdr[8] = 8u; ihdr[9] = 2u; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
	putChunk( 0x49484452u, ihdr, 13u );
	putChunk( 0x49444154u, idat.data(), static_cast<uint32_t>( idatBytes ) );
	putChunk( 0x49454E44u, nullptr, 0u );
	return png;
}

/* Reentrant libjpeg decoder helper to verify encoded JPEG/MJPEG pixel fidelity */
struct TestJpegDecodeErr {
	struct jpeg_error_mgr pub;
	std::jmp_buf          jmp;
};

static void TestJpegDecodeErrorExit( j_common_ptr cinfo ) {
	auto *err = reinterpret_cast<TestJpegDecodeErr *>( cinfo->err );
	std::longjmp( err->jmp, 1 );
}

static bool DecodeJpegTopDownRgb(
	const uint8_t *jpegData, size_t jpegSize,
	uint32_t *outW, uint32_t *outH,
	std::vector<uint8_t> *outRgbTopDown )
{
	if ( jpegData == nullptr || jpegSize < 4u ) {
		return false;
	}
	if ( jpegData[0] != 0xFFu || jpegData[1] != 0xD8u ||
	     jpegData[jpegSize - 2u] != 0xFFu || jpegData[jpegSize - 1u] != 0xD9u ) {
		return false;
	}

	struct jpeg_decompress_struct cinfo;
	TestJpegDecodeErr jerr;
	std::memset( &cinfo, 0, sizeof( cinfo ) );
	std::memset( &jerr, 0, sizeof( jerr ) );

	cinfo.err = jpeg_std_error( &jerr.pub );
	jerr.pub.error_exit = TestJpegDecodeErrorExit;

	/* Note: outRgbTopDown is outside this frame so setjmp/longjmp never skips
	 * any live C++ destructor in this function. */
#if defined( _MSC_VER )
#pragma warning( push )
#pragma warning( disable : 4611 )
#endif
	if ( setjmp( jerr.jmp ) != 0 ) {
		jpeg_destroy_decompress( &cinfo );
		return false;
	}
#if defined( _MSC_VER )
#pragma warning( pop )
#endif

	jpeg_create_decompress( &cinfo );
	jpeg_mem_src( &cinfo, jpegData, static_cast<unsigned long>( jpegSize ) );
	if ( jpeg_read_header( &cinfo, TRUE ) != JPEG_HEADER_OK ) {
		jpeg_destroy_decompress( &cinfo );
		return false;
	}
	cinfo.out_color_space = JCS_RGB;
	(void)jpeg_start_decompress( &cinfo );

	const uint32_t w = cinfo.output_width;
	const uint32_t h = cinfo.output_height;
	if ( cinfo.output_components != 3 || w == 0u || h == 0u ) {
		jpeg_destroy_decompress( &cinfo );
		return false;
	}
	*outW = w;
	*outH = h;
	outRgbTopDown->resize( static_cast<size_t>( w ) * static_cast<size_t>( h ) * 3u );

	while ( cinfo.output_scanline < h ) {
		JSAMPROW rowPtr[1];
		rowPtr[0] = outRgbTopDown->data() + static_cast<size_t>( cinfo.output_scanline ) * w * 3u;
		(void)jpeg_read_scanlines( &cinfo, rowPtr, 1u );
	}
	(void)jpeg_finish_decompress( &cinfo );
	jpeg_destroy_decompress( &cinfo );
	return true;
}

static double ComputePsnrAgainstBottomUp(
	const uint8_t *bottomUpRgb, uint32_t w, uint32_t h, uint32_t stride,
	const std::vector<uint8_t> &decodedTopDownRgb )
{
	double mse = 0.0;
	const size_t totalSamples = static_cast<size_t>( w ) * static_cast<size_t>( h ) * 3u;
	for ( uint32_t y = 0u; y < h; ++y ) {
		const uint8_t *orig = bottomUpRgb + static_cast<size_t>( h - 1u - y ) * stride;
		const uint8_t *dec = decodedTopDownRgb.data() + static_cast<size_t>( y ) * w * 3u;
		for ( size_t i = 0u; i < static_cast<size_t>( w ) * 3u; ++i ) {
			const double diff = static_cast<double>( orig[i] ) - static_cast<double>( dec[i] );
			mse += diff * diff;
		}
	}
	mse /= static_cast<double>( totalSamples );
	if ( mse <= 1e-9 ) {
		return 99.0;
	}
	return 10.0 * std::log10( ( 255.0 * 255.0 ) / mse );
}

/* =========================================================================
 * Helper: Initialize / Shutdown engine job pool for tests
 * ========================================================================= */
static void StartPool( uint32_t workers, uint32_t maxBgChunks = 0u, size_t memBudget = 128u * 1024u * 1024u ) {
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = static_cast<int32_t>( workers );
	cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
	cfg.memoryBudgetBytes = memBudget;
	cfg.reservedForegroundBytes = 16u * 1024u * 1024u;
	cfg.maxBackgroundActiveChunks = ( maxBgChunks > 0u ) ? maxBgChunks : ( workers > 0u ? workers : 1u );
	TEST_CHECK( Jobs_Init( &cfg ) >= 0 );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
	Jobs_SetThreadViolationHandler( OnThreadViolation, nullptr );
}

static void StopPool() {
	Jobs_ScopeClose( JOB_SCOPE_MASK_ALL );
	Jobs_Drain( JOB_SCOPE_MASK_ALL );
	TEST_CHECK( Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_ALL ) == 0u );
	TEST_CHECK( Jobs_ScopeUnreleasedGroupCount( JOB_SCOPE_MASK_ALL ) == 0u );
	Jobs_Shutdown();
	TEST_CHECK( g_threadViolations.load() == 0u );
}

/* =========================================================================
 * Mock dispatcher for reversed chunk execution & failure fallback testing
 * ========================================================================= */
struct MockRowDispatcher {
	int      reverseOrder = 1;
	int      failAtChunk = -1;
	uint32_t chunksRun = 0u;
};

static int MockDispatchRows(
	uint32_t rowCount, uint32_t rowGrain,
	trCaptureRowRangeFn_t cb, void *ctx, void *user )
{
	auto *st = static_cast<MockRowDispatcher *>( user );
	const uint32_t grain = rowGrain > 0u ? rowGrain : 1u;
	const uint32_t chunks = ( rowCount + grain - 1u ) / grain;
	st->chunksRun = 0u;
	for ( uint32_t i = 0u; i < chunks; ++i ) {
		const uint32_t c = st->reverseOrder ? ( chunks - 1u - i ) : i;
		const uint32_t begin = c * grain;
		const uint32_t end = std::min( rowCount, begin + grain );
		if ( st->failAtChunk >= 0 && static_cast<int>( i ) == st->failAtChunk ) {
			return -1;
		}
		if ( cb( begin, end, ctx ) != 0 ) {
			return -1;
		}
		++st->chunksRun;
	}
	return 0;
}

/* =========================================================================
 * TEST 1: Synchronous parallel row conversion — validation & parity matrix
 * ========================================================================= */
static void TestRowConversionValidationAndParity() {
	uint8_t dummyA[64] = {};
	uint8_t dummyB[64] = {};
	uint8_t overlap[256] = {};

	/* Malformed arguments */
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( nullptr, dummyB, 4, 4, 12, 12, 0 ) == TR_CAPTURE_ERR_NULL_PTR );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, nullptr, 4, 4, 12, 12, 0 ) == TR_CAPTURE_ERR_NULL_PTR );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, 0, 4, 12, 12, 0 ) == TR_CAPTURE_ERR_INVALID_DIMS );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, 4, 0, 12, 12, 0 ) == TR_CAPTURE_ERR_INVALID_DIMS );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, TR_CAPTURE_HARD_MAX_DIM + 1u, 1, 100000, 100000, 0 ) == TR_CAPTURE_ERR_INVALID_DIMS );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, 4, 4, 11, 12, 0 ) == TR_CAPTURE_ERR_INVALID_STRIDE );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, 4, 4, 12, 11, 0 ) == TR_CAPTURE_ERR_INVALID_STRIDE );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( dummyA, dummyB, 32768, 32768, 32768 * 3, 32768 * 3, 0 ) == TR_CAPTURE_ERR_OVERFLOW );

	/* Aliasing & in-place rules */
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( overlap, overlap + 3, 4, 4, 12, 12, 0 ) == TR_CAPTURE_ERR_ALIASING );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( overlap + 3, overlap, 4, 4, 12, 12, 0 ) == TR_CAPTURE_ERR_ALIASING );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( overlap, overlap, 4, 4, 16, 12, 0 ) == TR_CAPTURE_ERR_ALIASING );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( overlap, overlap, 4, 4, 12, 12, 1 ) == TR_CAPTURE_ERR_ALIASING );
	TEST_CHECK( R_CaptureConvertRgb24ToBgr24Serial( overlap, overlap, 4, 4, 12, 12, 0 ) == TR_CAPTURE_OK );

	TEST_CHECK( R_CapturePrepPngRgb24ScanlinesSerial( overlap, overlap, 4, 4, 12 ) == TR_CAPTURE_ERR_ALIASING );
	TEST_CHECK( R_CaptureFlipRgb24RowsSerial( overlap, overlap, 4, 4, 12, 12 ) == TR_CAPTURE_ERR_ALIASING );

	/* Reversed chunk dispatch + failure fallback */
	{
		const uint32_t w = 37u, h = 29u, srcS = w * 3u + 3u, dstS = AlignUp( w * 3u, 4u );
		GuardedBuf in( static_cast<size_t>( srcS ) * h );
		GuardedBuf expected( static_cast<size_t>( dstS ) * h );
		GuardedBuf actual( static_cast<size_t>( dstS ) * h );
		FillPatternRgb24( in.data(), w, h, srcS, 0x1111u );
		OracleRgbToBgr( in.data(), expected.data(), w, h, srcS, dstS, true );

		MockRowDispatcher mock{};
		mock.reverseOrder = 1;
		mock.failAtChunk = -1;
		int usedPar = 0;
		TEST_CHECK( R_CaptureConvertRgb24ToBgr24Rows(
			in.data(), actual.data(), w, h, srcS, dstS, 1,
			1, 1u, 3u, MockDispatchRows, &mock, &usedPar ) == TR_CAPTURE_OK );
		TEST_CHECK( usedPar == 1 && mock.chunksRun == 10u );
		TEST_CHECK( std::memcmp( actual.data(), expected.data(), expected.size ) == 0 );

		/* Forced failure at chunk 2 -> clean serial fallback with exact output */
		std::memset( actual.data(), 0xEE, actual.size );
		mock.failAtChunk = 2;
		usedPar = -1;
		TEST_CHECK( R_CaptureConvertRgb24ToBgr24Rows(
			in.data(), actual.data(), w, h, srcS, dstS, 1,
			1, 1u, 3u, MockDispatchRows, &mock, &usedPar ) == TR_CAPTURE_OK );
		TEST_CHECK( usedPar == 0 );
		TEST_CHECK( std::memcmp( actual.data(), expected.data(), expected.size ) == 0 );

		in.VerifyGuards();
		expected.VerifyGuards();
		actual.VerifyGuards();
	}

	/* Exhaustive shape matrix across 0, 1, 2, 4, 8 workers (including odd, 1xN, HD, 4K!) */
	struct DimCase { uint32_t w, h, srcPad, dstAlign; };
	static const DimCase kDims[] = {
		{    1,    1, 0, 1 },
		{    1,    1, 3, 4 },
		{    1,   37, 1, 4 },
		{   37,    1, 2, 4 },
		{    3,    5, 1, 4 },
		{   13,   19, 3, 4 },
		{  127,  131, 2, 4 },
		{  333,  177, 1, 8 },
		{ 1280,  720, 0, 4 },
		{ 1920, 1080, 0, 4 },
		{ 3840, 2160, 0, 4 },
	};
	static const uint32_t kWorkers[] = { 0u, 1u, 2u, 4u, 8u };

	for ( uint32_t wc : kWorkers ) {
		StartPool( wc );
		for ( size_t c = 0u; c < sizeof( kDims ) / sizeof( kDims[0] ); ++c ) {
			const DimCase &dc = kDims[c];
			const uint32_t srcStride = dc.w * 3u + dc.srcPad;
			const uint32_t dstStride = AlignUp( dc.w * 3u, dc.dstAlign );

			/* 4K is large (24 MiB/buf) so only test 4K on 0, 2, 4, 8 to keep test runtime brisk */
			if ( dc.w >= 3840u && wc == 1u ) {
				continue;
			}

			GuardedBuf in( static_cast<size_t>( srcStride ) * dc.h );
			GuardedBuf oracleBgr( static_cast<size_t>( dstStride ) * dc.h );
			GuardedBuf outBgr( static_cast<size_t>( dstStride ) * dc.h );
			GuardedBuf oraclePng( ( static_cast<size_t>( dc.w ) * 3u + 1u ) * dc.h );
			GuardedBuf outPng( ( static_cast<size_t>( dc.w ) * 3u + 1u ) * dc.h );
			GuardedBuf oracleFlip( static_cast<size_t>( dstStride ) * dc.h );
			GuardedBuf outFlip( static_cast<size_t>( dstStride ) * dc.h );

			FillPatternRgb24( in.data(), dc.w, dc.h, srcStride, static_cast<uint32_t>( 100u + c * 17u + wc ) );

			for ( int flip = 0; flip <= 1; ++flip ) {
				OracleRgbToBgr( in.data(), oracleBgr.data(), dc.w, dc.h, srcStride, dstStride, flip != 0 );
				int usedPar = 0;
				TEST_CHECK( CL_CaptureConvertRgbToBgr(
					in.data(), outBgr.data(), dc.w, dc.h, srcStride, dstStride, flip,
					1, 1u, 0u, JOB_SCOPE_MASK_FS, &usedPar ) == TR_CAPTURE_OK );
				TEST_CHECK( std::memcmp( outBgr.data(), oracleBgr.data(), oracleBgr.size ) == 0 );
				if ( wc > 0u && dc.h > 1u ) {
					TEST_CHECK( usedPar == 1 );
				} else {
					TEST_CHECK( usedPar == 0 );
				}
			}

			/* In-place BGR swap parity when srcStride == dstStride */
			if ( srcStride == dstStride ) {
				GuardedBuf inplace( in.size );
				std::memcpy( inplace.data(), in.data(), in.size );
				OracleRgbToBgr( in.data(), oracleBgr.data(), dc.w, dc.h, srcStride, dstStride, false );
				TEST_CHECK( CL_CaptureConvertRgbToBgr(
					inplace.data(), inplace.data(), dc.w, dc.h, srcStride, dstStride, 0,
					1, 1u, 0u, JOB_SCOPE_MASK_FS, nullptr ) == TR_CAPTURE_OK );
				TEST_CHECK( std::memcmp( inplace.data(), oracleBgr.data(), oracleBgr.size ) == 0 );
				inplace.VerifyGuards();
			}

			/* PNG scanline prep parity */
			OraclePrepPngScanlines( in.data(), oraclePng.data(), dc.w, dc.h, srcStride );
			TEST_CHECK( CL_CapturePrepPngScanlines(
				in.data(), outPng.data(), dc.w, dc.h, srcStride,
				1, 1u, 0u, JOB_SCOPE_MASK_FS, nullptr ) == TR_CAPTURE_OK );
			TEST_CHECK( std::memcmp( outPng.data(), oraclePng.data(), oraclePng.size ) == 0 );

			/* RGB vertical flip parity */
			OracleFlipRgb( in.data(), oracleFlip.data(), dc.w, dc.h, srcStride, dstStride );
			TEST_CHECK( CL_CaptureFlipRgbRows(
				in.data(), outFlip.data(), dc.w, dc.h, srcStride, dstStride,
				1, 1u, 0u, JOB_SCOPE_MASK_FS, nullptr ) == TR_CAPTURE_OK );
			TEST_CHECK( std::memcmp( outFlip.data(), oracleFlip.data(), oracleFlip.size ) == 0 );

			in.VerifyGuards();
			oracleBgr.VerifyGuards();
			outBgr.VerifyGuards();
			oraclePng.VerifyGuards();
			outPng.VerifyGuards();
			oracleFlip.VerifyGuards();
			outFlip.VerifyGuards();
		}
		StopPool();
	}
}

/* =========================================================================
 * TEST 2: Reentrant codecs, round-trip decode, private setjmp error handling
 * ========================================================================= */
static void TestReentrantCodecsAndDecodeParity() {
	/* 2A: JPEG encode + decode verification across odd, tiny, padded, and noise images */
	struct JpegCase { uint32_t w, h, pad; int quality; bool noise; };
	static const JpegCase kJpegCases[] = {
		{   1,   1, 0,  90, false },
		{   7,   5, 3,  85, false },
		{  64,  48, 2,  75, false },
		{ 321, 243, 3,  90, false },
		{ 256, 192, 0, 100, true  }, /* worst-case random noise at Q=100 */
	};

	for ( size_t i = 0u; i < sizeof( kJpegCases ) / sizeof( kJpegCases[0] ); ++i ) {
		const JpegCase &jc = kJpegCases[i];
		const uint32_t stride = jc.w * 3u + jc.pad;
		GuardedBuf rgb( static_cast<size_t>( stride ) * jc.h );
		if ( jc.noise ) {
			FillNoiseRgb24( rgb.data(), jc.w, jc.h, stride, 0x5555u + static_cast<uint32_t>( i ) );
		} else {
			FillPatternRgb24( rgb.data(), jc.w, jc.h, stride, 0x2222u + static_cast<uint32_t>( i ) );
		}

		const size_t cap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_JPEG_FILE, jc.w, jc.h, 1u );
		TEST_CHECK( cap > 0u );
		GuardedBuf out( cap );
		size_t written = 0u;
		char err[CL_CAPTURE_ERROR_MSG_BYTES] = {};

		TEST_CHECK( CL_CaptureEncodeJpegReentrant(
			rgb.data(), jc.w, jc.h, stride, jc.quality, 1,
			out.data(), out.size, &written, err, sizeof( err ), nullptr ) == JOB_STATUS_OK );
		TEST_CHECK( written > 64u && written <= out.size );

		uint32_t decW = 0u, decH = 0u;
		std::vector<uint8_t> decRgb;
		TEST_CHECK( DecodeJpegTopDownRgb( out.data(), written, &decW, &decH, &decRgb ) );
		TEST_CHECK( decW == jc.w && decH == jc.h );
		const double psnr = ComputePsnrAgainstBottomUp( rgb.data(), jc.w, jc.h, stride, decRgb );
		if ( !jc.noise && jc.w >= 16u ) {
			TEST_CHECK( psnr > 30.0 );
		} else if ( jc.quality == 100 ) {
			TEST_CHECK( psnr > 40.0 );
		}
		rgb.VerifyGuards();
		out.VerifyGuards();
	}

	/* 2B: Private setjmp error handling — deliberately tiny buffer must NOT crash or leak */
	{
		const uint32_t w = 128u, h = 128u, stride = w * 3u;
		GuardedBuf rgb( static_cast<size_t>( stride ) * h );
		FillNoiseRgb24( rgb.data(), w, h, stride, 0xDEADu );
		uint8_t tiny[32] = {};
		size_t written = 999u;
		char err[CL_CAPTURE_ERROR_MSG_BYTES] = {};

		const jobStatus_t st = CL_CaptureEncodeJpegReentrant(
			rgb.data(), w, h, stride, 95, 1,
			tiny, sizeof( tiny ), &written, err, sizeof( err ), nullptr );
		TEST_CHECK( st == JOB_STATUS_OUT_OF_MEMORY );
		TEST_CHECK( written == 0u );
		TEST_CHECK( err[0] != '\0' );

		/* Verify subsequent encode still succeeds cleanly after longjmp recovery */
		const size_t cap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_JPEG_FILE, w, h, 1u );
		GuardedBuf good( cap );
		TEST_CHECK( CL_CaptureEncodeJpegReentrant(
			rgb.data(), w, h, stride, 90, 1,
			good.data(), good.size, &written, err, sizeof( err ), nullptr ) == JOB_STATUS_OK );
		TEST_CHECK( written > 100u );
		rgb.VerifyGuards();
		good.VerifyGuards();
	}

	/* 2C: PNG byte-for-byte parity vs R_SavePNG oracle + chunk/CRC/pixel verification */
	{
		const uint32_t w = 173u, h = 119u, stride = w * 3u + 2u;
		GuardedBuf rgb( static_cast<size_t>( stride ) * h );
		FillPatternRgb24( rgb.data(), w, h, stride, 0x7777u );

		const std::vector<uint8_t> oraclePng = OracleBuildPng( rgb.data(), w, h, stride );
		const size_t cap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_PNG_FILE, w, h, 1u );
		TEST_CHECK( cap == oraclePng.size() );
		GuardedBuf actualPng( cap );
		size_t written = 0u;
		char err[CL_CAPTURE_ERROR_MSG_BYTES] = {};

		TEST_CHECK( CL_CaptureEncodePngReentrant(
			rgb.data(), w, h, stride, actualPng.data(), actualPng.size,
			&written, err, sizeof( err ), nullptr ) == JOB_STATUS_OK );
		TEST_CHECK( written == oraclePng.size() );
		TEST_CHECK( std::memcmp( actualPng.data(), oraclePng.data(), written ) == 0 );

		/* Parse PNG structure and verify signature, IHDR, CRC32, and IEND */
		TEST_CHECK( ReadBE32( actualPng.data() + 8u ) == 13u );
		TEST_CHECK( ReadBE32( actualPng.data() + 12u ) == 0x49484452u );
		TEST_CHECK( ReadBE32( actualPng.data() + 16u ) == w );
		TEST_CHECK( ReadBE32( actualPng.data() + 20u ) == h );
		const uint32_t ihdrCrc = ReadBE32( actualPng.data() + 29u );
		TEST_CHECK( ihdrCrc == OracleCrc32( actualPng.data() + 12u, 17u ) );
		const uint32_t idatLen = ReadBE32( actualPng.data() + 33u );
		TEST_CHECK( ReadBE32( actualPng.data() + 37u ) == 0x49444154u );
		const uint32_t idatCrc = ReadBE32( actualPng.data() + 41u + idatLen );
		TEST_CHECK( idatCrc == OracleCrc32( actualPng.data() + 37u, static_cast<size_t>( idatLen ) + 4u ) );
		TEST_CHECK( ReadBE32( actualPng.data() + 45u + idatLen ) == 0u );
		TEST_CHECK( ReadBE32( actualPng.data() + 49u + idatLen ) == 0x49454E44u );

		rgb.VerifyGuards();
		actualPng.VerifyGuards();
	}

	/* 2D: TGA, BMP, and RAW AVI BGR24 exact header + pixel decode verification */
	{
		const uint32_t w = 31u, h = 19u, stride = w * 3u + 1u;
		GuardedBuf rgb( static_cast<size_t>( stride ) * h );
		FillPatternRgb24( rgb.data(), w, h, stride, 0x9999u );

		/* TGA */
		const size_t tgaCap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_TGA_FILE, w, h, 1u );
		GuardedBuf tga( tgaCap );
		size_t tgaLen = 0u;
		TEST_CHECK( CL_CaptureEncodeTgaReentrant( rgb.data(), w, h, stride, tga.data(), tga.size, &tgaLen, nullptr, 0u, nullptr ) == JOB_STATUS_OK );
		TEST_CHECK( tgaLen == 18u + static_cast<size_t>( w ) * h * 3u );
		TEST_CHECK( tga.data()[2] == 2u && ReadLE16( tga.data() + 12u ) == w && ReadLE16( tga.data() + 14u ) == h && tga.data()[16] == 24u );
		for ( uint32_t y = 0u; y < h; ++y ) {
			for ( uint32_t x = 0u; x < w; ++x ) {
				const uint8_t *s = rgb.data() + static_cast<size_t>( y ) * stride + x * 3u;
				const uint8_t *d = tga.data() + 18u + ( static_cast<size_t>( y ) * w + x ) * 3u;
				TEST_CHECK( d[0] == s[2] && d[1] == s[1] && d[2] == s[0] );
			}
		}

		/* BMP (31*3 = 93 -> padded to 96 bytes/row!) */
		const size_t bmpCap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_BMP_FILE, w, h, 4u );
		GuardedBuf bmp( bmpCap );
		size_t bmpLen = 0u;
		TEST_CHECK( CL_CaptureEncodeBmpReentrant( rgb.data(), w, h, stride, bmp.data(), bmp.size, &bmpLen, nullptr, 0u, nullptr ) == JOB_STATUS_OK );
		const uint32_t bmpRow = AlignUp( w * 3u, 4u );
		TEST_CHECK( bmpLen == 54u + static_cast<size_t>( bmpRow ) * h );
		TEST_CHECK( bmp.data()[0] == 'B' && bmp.data()[1] == 'M' && ReadLE32( bmp.data() + 2u ) == bmpLen );
		TEST_CHECK( ReadLE32( bmp.data() + 18u ) == w && ReadLE32( bmp.data() + 22u ) == h );
		for ( uint32_t y = 0u; y < h; ++y ) {
			const uint8_t *d = bmp.data() + 54u + static_cast<size_t>( y ) * bmpRow;
			for ( uint32_t x = 0u; x < w; ++x ) {
				const uint8_t *s = rgb.data() + static_cast<size_t>( y ) * stride + x * 3u;
				TEST_CHECK( d[x * 3u + 0u] == s[2] && d[x * 3u + 1u] == s[1] && d[x * 3u + 2u] == s[0] );
			}
			for ( uint32_t p = w * 3u; p < bmpRow; ++p ) {
				TEST_CHECK( d[p] == 0u );
			}
		}

		/* RAW AVI BGR24 */
		const size_t rawCap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_RAW_BGR24, w, h, 4u );
		GuardedBuf raw( rawCap );
		size_t rawLen = 0u;
		TEST_CHECK( CL_CaptureEncodeRawAviBgrReentrant( rgb.data(), w, h, stride, 4u, raw.data(), raw.size, &rawLen, nullptr, 0u, nullptr ) == JOB_STATUS_OK );
		TEST_CHECK( rawLen == static_cast<size_t>( bmpRow ) * h );
		TEST_CHECK( std::memcmp( raw.data(), bmp.data() + 54u, rawLen ) == 0 );

		rgb.VerifyGuards();
		tga.VerifyGuards();
		bmp.VerifyGuards();
		raw.VerifyGuards();
	}
}

/* =========================================================================
 * TEST 3: Reversed completion order, borrowed buffer mutation, owner thread
 * ========================================================================= */
struct ReversedOrderFixture {
	std::mutex              mtx;
	std::condition_variable cv;
	int                     laterDoneCount = 0;
	bool                    releaseFirst = false;

	std::vector<uint64_t>              committedIds;
	std::vector<std::vector<uint8_t>>  committedPayloads;
	std::atomic<int>                   sinkErrors{ 0 };
};

static void ReversedWorkerHook( uint64_t captureId, void *user ) {
	auto *fx = static_cast<ReversedOrderFixture *>( user );
	if ( captureId == 1u ) {
		std::unique_lock<std::mutex> lock( fx->mtx );
		fx->cv.wait( lock, [&]() { return fx->laterDoneCount >= 3 && fx->releaseFirst; } );
	}
}

static int ReversedWriteVideoSink( uint64_t captureId, const uint8_t *data, size_t size, void *user ) {
	TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
	TEST_CHECK( !Jobs_IsWorkerThread() && !Jobs_InKernelContext() );
	auto *fx = static_cast<ReversedOrderFixture *>( user );
	fx->committedIds.push_back( captureId );
	fx->committedPayloads.emplace_back( data, data + size );
	return 0;
}

static void TestAsyncReversedOrderAndOwnedCopy() {
	StartPool( 4u, 4u );

	const uint32_t w = 256u, h = 192u, stride = w * 3u;
	std::vector<std::vector<uint8_t>> serialExpected( 4u );
	std::vector<std::vector<uint8_t>> sourceFrames( 4u );

	for ( uint32_t i = 0u; i < 4u; ++i ) {
		sourceFrames[i].resize( static_cast<size_t>( stride ) * h );
		FillPatternRgb24( sourceFrames[i].data(), w, h, stride, 0x300u + i * 29u );
		const size_t cap = CL_CaptureComputeOutputCapacity( CL_CAPTURE_CODEC_MJPEG, w, h, 4u );
		serialExpected[i].resize( cap );
		size_t outLen = 0u;
		TEST_CHECK( CL_CaptureEncodeJpegReentrant(
			sourceFrames[i].data(), w, h, stride, 90, 1,
			serialExpected[i].data(), serialExpected[i].size(), &outLen, nullptr, 0u, nullptr ) == JOB_STATUS_OK );
		serialExpected[i].resize( outLen );
	}

	ReversedOrderFixture fx{};
	clCaptureQueueConfig_t cfg{};
	CL_CaptureQueue_DefaultConfig( &cfg );
	cfg.maxPending = 4u;
	cfg.maxBytes = 32u * 1024u * 1024u;
	cfg.asyncEnabled = 1;
	cfg.sinks.writeVideoFrame = ReversedWriteVideoSink;
	cfg.sinks.user = &fx;
	cfg.debugWorkerBeforeEncode = []( uint64_t captureId, void *user ) {
		auto *f = static_cast<ReversedOrderFixture *>( user );
		if ( captureId == 1u ) {
			ReversedWorkerHook( captureId, user );
		} else {
			/* Delay slightly so 4 finishes first, then 3, then 2 */
			const int delayMs = static_cast<int>( ( 5u - captureId ) * 5u );
			std::this_thread::sleep_for( std::chrono::milliseconds( delayMs ) );
			{
				std::lock_guard<std::mutex> lock( f->mtx );
				++f->laterDoneCount;
			}
			f->cv.notify_all();
		}
	};
	cfg.debugWorkerHookUser = &fx;

	clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
	TEST_CHECK( q != nullptr );

	/* Single shared caller pixel buffer overwritten immediately after every SubmitVideo,
	 * proving the queue copies into engine-owned storage and NEVER retains borrowed memory! */
	std::vector<uint8_t> callerScratch( static_cast<size_t>( stride ) * h );
	clCaptureImageDesc_t img{};
	img.width = w; img.height = h; img.srcStrideBytes = stride;
	img.dstLinePadAlign = 4u; img.quality = 90; img.flipVertical = 1;

	for ( uint32_t i = 0u; i < 4u; ++i ) {
		std::memcpy( callerScratch.data(), sourceFrames[i].data(), callerScratch.size() );
		uint64_t id = 0u;
		TEST_CHECK( CL_CaptureQueue_SubmitVideo(
			q, CL_CAPTURE_CODEC_MJPEG, &img, callerScratch.data(), CL_CAPTURE_FLAG_NONE, &id ) == CL_CAPTURE_SUBMIT_QUEUED_ASYNC );
		TEST_CHECK( id == static_cast<uint64_t>( i + 1u ) );
		/* Immediately poison caller buffer! */
		std::memset( callerScratch.data(), 0xFF, callerScratch.size() );
	}

	/* Wait until frames 2, 3, 4 have ALL completed encoding while frame 1 is still held */
	{
		std::unique_lock<std::mutex> lock( fx.mtx );
		fx.cv.wait( lock, [&]() { return fx.laterDoneCount >= 3; } );
	}
	/* Sleep briefly so workers 2..4 finish encoding & mark their jobGroups COMPLETED */
	std::this_thread::sleep_for( std::chrono::milliseconds( 30 ) );

	/* Head-of-line order check: Pump MUST NOT commit frames 2, 3, or 4 before frame 1! */
	TEST_CHECK( CL_CaptureQueue_Pump( q ) == 0 );
	TEST_CHECK( fx.committedIds.empty() );
	TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 4u );

	/* Release frame 1 and flush */
	{
		std::lock_guard<std::mutex> lock( fx.mtx );
		fx.releaseFirst = true;
	}
	fx.cv.notify_all();
	TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );

	TEST_CHECK( fx.committedIds.size() == 4u );
	for ( uint32_t i = 0u; i < 4u; ++i ) {
		TEST_CHECK( fx.committedIds[i] == static_cast<uint64_t>( i + 1u ) );
		TEST_CHECK( fx.committedPayloads[i] == serialExpected[i] );
	}
	TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );
	TEST_CHECK( CL_CaptureQueue_CurrentBytes( q ) == 0u );

	CL_CaptureQueue_Destroy( q );
	StopPool();
}

/* =========================================================================
 * TEST 4: Full AVI RIFF/LIST/movi/idx1 writer with 2GB split-file simulation
 *         + audio/video interleaving + backpressure + slow storage
 * ========================================================================= */
struct MiniAviWriter {
	uint32_t segmentLimitBytes = 256u * 1024u;
	uint32_t width = 0u;
	uint32_t height = 0u;
	uint32_t frameRate = 25u;
	bool     motionJpeg = true;
	int      slowStorageDelayUs = 0;

	/* Current open segment */
	bool                 open = false;
	std::vector<uint8_t> fileData;
	std::vector<uint8_t> idxData;
	uint32_t             moviOffset = 0u;
	uint32_t             moviSize = 0u;
	uint32_t             numVideoFrames = 0u;
	uint32_t             numAudioFrames = 0u;
	uint32_t             numIndices = 0u;
	uint32_t             maxRecordSize = 0u;
	uint32_t             audioTotalBytes = 0u;
	uint32_t             audioFrameSize = 0u;
	std::vector<uint8_t> pcmBuf;

	/* Completed segments + event trace */
	std::vector<std::vector<uint8_t>> finishedSegments;
	std::vector<std::string>          eventOrder;

	static void PutLE32( std::vector<uint8_t> &v, size_t pos, uint32_t x ) {
		v[pos + 0u] = static_cast<uint8_t>( ( x >> 0 ) & 0xFFu );
		v[pos + 1u] = static_cast<uint8_t>( ( x >> 8 ) & 0xFFu );
		v[pos + 2u] = static_cast<uint8_t>( ( x >> 16 ) & 0xFFu );
		v[pos + 3u] = static_cast<uint8_t>( ( x >> 24 ) & 0xFFu );
	}
	static void AppendStr( std::vector<uint8_t> &v, const char *s ) {
		v.insert( v.end(), s, s + std::strlen( s ) );
	}
	static void AppendLE32( std::vector<uint8_t> &v, uint32_t x ) {
		uint8_t b[4] = {
			static_cast<uint8_t>( ( x >> 0 ) & 0xFFu ),
			static_cast<uint8_t>( ( x >> 8 ) & 0xFFu ),
			static_cast<uint8_t>( ( x >> 16 ) & 0xFFu ),
			static_cast<uint8_t>( ( x >> 24 ) & 0xFFu )
		};
		v.insert( v.end(), b, b + 4 );
	}

	void WriteHeaderPlaceholder() {
		fileData.clear();
		idxData.clear();
		AppendStr( fileData, "RIFF" );
		AppendLE32( fileData, 0u );
		AppendStr( fileData, "AVI " );
		AppendStr( fileData, "LIST" );
		AppendLE32( fileData, 4u + 8u + 56u ); /* hdrl + avih */
		AppendStr( fileData, "hdrl" );
		AppendStr( fileData, "avih" );
		AppendLE32( fileData, 56u );
		AppendLE32( fileData, 1000000u / frameRate );
		AppendLE32( fileData, maxRecordSize * frameRate );
		AppendLE32( fileData, 0u );
		AppendLE32( fileData, 0x110u );
		AppendLE32( fileData, numVideoFrames );
		AppendLE32( fileData, 0u );
		AppendLE32( fileData, 2u ); /* video + audio */
		AppendLE32( fileData, maxRecordSize );
		AppendLE32( fileData, width );
		AppendLE32( fileData, height );
		AppendLE32( fileData, numAudioFrames );
		AppendLE32( fileData, audioTotalBytes );
		AppendLE32( fileData, motionJpeg ? 1u : 0u );
		AppendLE32( fileData, 0u );
		moviOffset = static_cast<uint32_t>( fileData.size() );
		AppendStr( fileData, "LIST" );
		AppendLE32( fileData, 0u );
		AppendStr( fileData, "movi" );
		moviSize = 4u;
		AppendStr( idxData, "idx1" );
		AppendLE32( idxData, 0u );
		numVideoFrames = 0u;
		numAudioFrames = 0u;
		numIndices = 0u;
		maxRecordSize = 0u;
		audioTotalBytes = 0u;
		open = true;
	}

	void Open( uint32_t w, uint32_t h, bool mjpeg, uint32_t splitBytes ) {
		width = w; height = h; motionJpeg = mjpeg; segmentLimitBytes = splitBytes;
		audioFrameSize = ( 44100u * 4u + frameRate - 1u ) / frameRate;
		pcmBuf.clear();
		finishedSegments.clear();
		eventOrder.clear();
		WriteHeaderPlaceholder();
	}

	void FlushPcm() {
		if ( pcmBuf.empty() ) {
			return;
		}
		const uint32_t sz = static_cast<uint32_t>( pcmBuf.size() );
		const uint32_t pad = sz & 1u;
		const uint32_t offset = static_cast<uint32_t>( fileData.size() ) - moviOffset - 8u;
		AppendStr( fileData, "01wb" );
		AppendLE32( fileData, sz );
		fileData.insert( fileData.end(), pcmBuf.begin(), pcmBuf.end() );
		if ( pad ) {
			fileData.push_back( 0u );
		}
		moviSize += 8u + sz + pad;
		++numAudioFrames;
		audioTotalBytes += sz;
		AppendStr( idxData, "01wb" );
		AppendLE32( idxData, 0u );
		AppendLE32( idxData, offset );
		AppendLE32( idxData, sz );
		++numIndices;
		eventOrder.push_back( "01wb:" + std::to_string( sz ) );
		pcmBuf.clear();
	}

	void Close( bool reopen ) {
		if ( !open ) {
			return;
		}
		FlushPcm();
		PutLE32( idxData, 4u, numIndices * 16u );
		fileData.insert( fileData.end(), idxData.begin(), idxData.end() );
		PutLE32( fileData, 4u, static_cast<uint32_t>( fileData.size() ) - 8u );
		PutLE32( fileData, 12u + 8u + 4u + 8u + 4u, maxRecordSize * frameRate );
		PutLE32( fileData, 12u + 8u + 4u + 8u + 16u, numVideoFrames );
		PutLE32( fileData, 12u + 8u + 4u + 8u + 28u, maxRecordSize );
		PutLE32( fileData, 12u + 8u + 4u + 8u + 40u, numAudioFrames );
		PutLE32( fileData, 12u + 8u + 4u + 8u + 44u, audioTotalBytes );
		PutLE32( fileData, moviOffset + 4u, moviSize );
		finishedSegments.push_back( fileData );
		open = false;
		if ( reopen ) {
			WriteHeaderPlaceholder();
		}
	}

	void CheckSplit( uint32_t bytesToAdd ) {
		const uint32_t projected = static_cast<uint32_t>( fileData.size() ) +
		                           bytesToAdd + numIndices * 16u + 8u;
		if ( projected >= segmentLimitBytes && numVideoFrames > 0u ) {
			eventOrder.push_back( "SPLIT" );
			Close( true );
		}
	}

	void WriteVideo( const uint8_t *data, size_t size ) {
		if ( slowStorageDelayUs > 0 ) {
			std::this_thread::sleep_for( std::chrono::microseconds( slowStorageDelayUs ) );
		}
		const uint32_t sz = static_cast<uint32_t>( size );
		const uint32_t pad = sz & 1u;
		CheckSplit( 8u + sz + pad );
		const uint32_t offset = static_cast<uint32_t>( fileData.size() ) - moviOffset - 8u;
		AppendStr( fileData, "00dc" );
		AppendLE32( fileData, sz );
		fileData.insert( fileData.end(), data, data + sz );
		if ( pad ) {
			fileData.push_back( 0u );
		}
		moviSize += 8u + sz + pad;
		++numVideoFrames;
		if ( sz > maxRecordSize ) {
			maxRecordSize = sz;
		}
		AppendStr( idxData, "00dc" );
		AppendLE32( idxData, 0x10u );
		AppendLE32( idxData, offset );
		AppendLE32( idxData, sz );
		++numIndices;
		eventOrder.push_back( "00dc:" + std::to_string( sz ) );
	}

	void WriteAudio( const uint8_t *pcm, size_t size ) {
		CheckSplit( 8u + static_cast<uint32_t>( pcmBuf.size() + size ) + 2u );
		if ( pcmBuf.size() >= audioFrameSize ) {
			FlushPcm();
		}
		if ( pcm != nullptr && size > 0u ) {
			pcmBuf.insert( pcmBuf.end(), pcm, pcm + size );
		}
	}
};

static void VerifyAviSegmentsIntegrity(
	const std::vector<std::vector<uint8_t>> &segments,
	uint32_t expectedTotalFrames,
	uint32_t expectedWidth,
	uint32_t expectedHeight,
	bool motionJpeg,
	const std::vector<std::vector<uint8_t>> &sourceFrames,
	uint32_t srcStride,
	const std::vector<uint8_t> &expectedPcmAll )
{
	uint32_t totalVideoFrames = 0u;
	std::vector<uint8_t> extractedPcm;

	for ( const auto &seg : segments ) {
		TEST_CHECK( seg.size() >= 12u );
		TEST_CHECK( std::memcmp( seg.data(), "RIFF", 4 ) == 0 );
		TEST_CHECK( ReadLE32( seg.data() + 4u ) == seg.size() - 8u );
		TEST_CHECK( std::memcmp( seg.data() + 8u, "AVI ", 4 ) == 0 );

		const uint32_t avihOff = 12u + 12u;
		TEST_CHECK( std::memcmp( seg.data() + avihOff, "avih", 4 ) == 0 );
		const uint32_t segFrames = ReadLE32( seg.data() + avihOff + 8u + 16u );
		const uint32_t segW = ReadLE32( seg.data() + avihOff + 8u + 32u );
		const uint32_t segH = ReadLE32( seg.data() + avihOff + 8u + 36u );
		TEST_CHECK( segW == expectedWidth && segH == expectedHeight );

		const uint32_t moviListOff = avihOff + 8u + 56u;
		TEST_CHECK( std::memcmp( seg.data() + moviListOff, "LIST", 4 ) == 0 );
		const uint32_t moviSize = ReadLE32( seg.data() + moviListOff + 4u );
		TEST_CHECK( std::memcmp( seg.data() + moviListOff + 8u, "movi", 4 ) == 0 );

		const uint32_t idxOff = moviListOff + 8u + moviSize;
		TEST_CHECK( idxOff + 8u <= seg.size() );
		TEST_CHECK( std::memcmp( seg.data() + idxOff, "idx1", 4 ) == 0 );
		const uint32_t idxBytes = ReadLE32( seg.data() + idxOff + 4u );
		TEST_CHECK( idxOff + 8u + idxBytes == seg.size() );
		TEST_CHECK( ( idxBytes % 16u ) == 0u );

		const uint32_t numIdx = idxBytes / 16u;
		uint32_t countedFrames = 0u;
		for ( uint32_t i = 0u; i < numIdx; ++i ) {
			const uint8_t *e = seg.data() + idxOff + 8u + i * 16u;
			const uint32_t chunkOff = ReadLE32( e + 8u );
			const uint32_t chunkLen = ReadLE32( e + 12u );
			const uint32_t absOff = moviListOff + 8u + chunkOff;
			TEST_CHECK( absOff + 8u + chunkLen <= idxOff );
			TEST_CHECK( std::memcmp( seg.data() + absOff, e, 4 ) == 0 );
			TEST_CHECK( ReadLE32( seg.data() + absOff + 4u ) == chunkLen );

			if ( std::memcmp( e, "00dc", 4 ) == 0 ) {
				const uint8_t *payload = seg.data() + absOff + 8u;
				if ( motionJpeg ) {
					uint32_t dw = 0u, dh = 0u;
					std::vector<uint8_t> dec;
					TEST_CHECK( DecodeJpegTopDownRgb( payload, chunkLen, &dw, &dh, &dec ) );
					TEST_CHECK( dw == expectedWidth && dh == expectedHeight );
					const double psnr = ComputePsnrAgainstBottomUp(
						sourceFrames[totalVideoFrames].data(), expectedWidth, expectedHeight, srcStride, dec );
					TEST_CHECK( psnr > 30.0 );
				} else {
					const uint32_t bgrStride = AlignUp( expectedWidth * 3u, 4u );
					std::vector<uint8_t> expBgr( static_cast<size_t>( bgrStride ) * expectedHeight );
					OracleRgbToBgr( sourceFrames[totalVideoFrames].data(), expBgr.data(),
						expectedWidth, expectedHeight, srcStride, bgrStride, false );
					TEST_CHECK( chunkLen == expBgr.size() );
					TEST_CHECK( std::memcmp( payload, expBgr.data(), chunkLen ) == 0 );
				}
				++countedFrames;
				++totalVideoFrames;
			} else if ( std::memcmp( e, "01wb", 4 ) == 0 ) {
				const uint8_t *payload = seg.data() + absOff + 8u;
				extractedPcm.insert( extractedPcm.end(), payload, payload + chunkLen );
			}
		}
		TEST_CHECK( countedFrames == segFrames );
	}

	TEST_CHECK( totalVideoFrames == expectedTotalFrames );
	TEST_CHECK( extractedPcm == expectedPcmAll );
}

static void TestAviInterleaveSplitAndBackpressure() {
	const uint32_t w = 320u, h = 240u, stride = w * 3u;
	const uint32_t frameCount = 20u;
	std::vector<std::vector<uint8_t>> frames( frameCount );
	std::vector<std::vector<uint8_t>> audioChunks( frameCount * 2u );
	std::vector<uint8_t> allPcm;

	for ( uint32_t f = 0u; f < frameCount; ++f ) {
		frames[f].resize( static_cast<size_t>( stride ) * h );
		FillPatternRgb24( frames[f].data(), w, h, stride, 0x1000u + f * 41u );
		/* Two audio sub-chunks per frame (simulating DMA ring wrap in snd_mix.cpp) */
		for ( uint32_t sub = 0u; sub < 2u; ++sub ) {
			const size_t idx = static_cast<size_t>( f ) * 2u + sub;
			const size_t pcmLen = ( sub == 0u ) ? 4096u : 2960u; /* 7056 bytes/frame @ 44.1kHz stereo 16-bit 25fps */
			audioChunks[idx].resize( pcmLen );
			for ( size_t b = 0u; b < pcmLen; ++b ) {
				audioChunks[idx][b] = static_cast<uint8_t>( ( f * 13u + sub * 71u + b ) & 0xFFu );
			}
			allPcm.insert( allPcm.end(), audioChunks[idx].begin(), audioChunks[idx].end() );
		}
	}

	for ( int codecIdx = 0; codecIdx < 2; ++codecIdx ) {
		const bool mjpeg = ( codecIdx == 0 );
		const clCaptureCodec_t codec = mjpeg ? CL_CAPTURE_CODEC_MJPEG : CL_CAPTURE_CODEC_RAW_BGR24;
		/* Choose split threshold that triggers >= 3 segments cleanly */
		const uint32_t splitLimit = mjpeg ? ( 96u * 1024u ) : ( 1024u * 1024u );

		auto runRecording = [&]( uint32_t workers, int asyncOn, uint32_t maxPending, size_t maxBytes,
		                         int slowUs, clCaptureQueueStats_t *outStats ) -> MiniAviWriter {
			StartPool( workers, workers > 0u ? workers : 1u );
			MiniAviWriter avi{};
			avi.slowStorageDelayUs = slowUs;
			avi.Open( w, h, mjpeg, splitLimit );

			clCaptureQueueConfig_t cfg{};
			CL_CaptureQueue_DefaultConfig( &cfg );
			cfg.maxPending = maxPending;
			cfg.maxBytes = maxBytes;
			cfg.asyncEnabled = asyncOn;
			cfg.rowParallelEnabled = ( workers > 0u ) ? 1 : 0;
			cfg.rowMinParallelPixels = 1u;
			cfg.sinks.writeVideoFrame = []( uint64_t, const uint8_t *d, size_t sz, void *u ) -> int {
				TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
				static_cast<MiniAviWriter *>( u )->WriteVideo( d, sz );
				return 0;
			};
			cfg.sinks.writeAudioChunk = []( uint64_t, const uint8_t *p, size_t sz, void *u ) -> int {
				TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
				static_cast<MiniAviWriter *>( u )->WriteAudio( p, sz );
				return 0;
			};
			cfg.sinks.user = &avi;

			clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
			TEST_CHECK( q != nullptr );

			clCaptureImageDesc_t img{};
			img.width = w; img.height = h; img.srcStrideBytes = stride;
			img.dstLinePadAlign = 4u; img.quality = 90; img.flipVertical = 1;

			for ( uint32_t f = 0u; f < frameCount; ++f ) {
				const clCaptureSubmitResult_t sr = CL_CaptureQueue_SubmitVideo(
					q, codec, &img, frames[f].data(), CL_CAPTURE_FLAG_NONE, nullptr );
				TEST_CHECK( sr == CL_CAPTURE_SUBMIT_SYNC_OK || sr == CL_CAPTURE_SUBMIT_QUEUED_ASYNC );

				for ( uint32_t sub = 0u; sub < 2u; ++sub ) {
					const auto &ac = audioChunks[static_cast<size_t>( f ) * 2u + sub];
					const clCaptureSubmitResult_t ar = CL_CaptureQueue_SubmitAudio(
						q, ac.data(), ac.size(), nullptr );
					TEST_CHECK( ar == CL_CAPTURE_SUBMIT_SYNC_OK || ar == CL_CAPTURE_SUBMIT_QUEUED_ASYNC );
				}
				TEST_CHECK( CL_CaptureQueue_Pump( q ) == 0 );
			}

			TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
			avi.Close( false );

			CL_CaptureQueue_GetStats( q, outStats );
			TEST_CHECK( outStats->currentPendingJobs == 0u );
			TEST_CHECK( outStats->currentQueuedEntries == 0u );
			TEST_CHECK( outStats->currentBytes == 0u );
			TEST_CHECK( outStats->peakBytes <= maxBytes );
			TEST_CHECK( outStats->peakPendingJobs <= maxPending );
			TEST_CHECK( outStats->encodeErrors == 0u && outStats->writeErrors == 0u );

			CL_CaptureQueue_Destroy( q );
			StopPool();
			return avi;
		};

		/* 1. Serial reference */
		clCaptureQueueStats_t statsSerial{};
		MiniAviWriter serialAvi = runRecording( 0u, 0, 4u, 32u * 1024u * 1024u, 0, &statsSerial );
		TEST_CHECK( serialAvi.finishedSegments.size() >= 2u );
		VerifyAviSegmentsIntegrity( serialAvi.finishedSegments, frameCount, w, h, mjpeg, frames, stride, allPcm );

		/* 2. Async 4-worker normal */
		clCaptureQueueStats_t statsAsync{};
		MiniAviWriter asyncAvi = runRecording( 4u, 1, 4u, 32u * 1024u * 1024u, 0, &statsAsync );
		TEST_CHECK( statsAsync.asyncSubmitted > 0u );
		TEST_CHECK( asyncAvi.finishedSegments == serialAvi.finishedSegments );
		TEST_CHECK( asyncAvi.eventOrder == serialAvi.eventOrder );

		/* 3. Tight byte budget + maxPending=2 + slow storage simulation -> backpressure + drain-then-sync fallback */
		const size_t oneFrameReserve = static_cast<size_t>( stride ) * h * 2u + 65536u;
		clCaptureQueueStats_t statsPressured{};
		MiniAviWriter pressuredAvi = runRecording( 4u, 1, 2u, oneFrameReserve * 2u, 1500, &statsPressured );
		TEST_CHECK( statsPressured.backpressureDrains > 0u );
		TEST_CHECK( statsPressured.syncFallbacks > 0u );
		TEST_CHECK( statsPressured.peakBytes <= oneFrameReserve * 2u );
		TEST_CHECK( pressuredAvi.finishedSegments == serialAvi.finishedSegments );
		TEST_CHECK( pressuredAvi.eventOrder == serialAvi.eventOrder );

		/* 4. Budget smaller than a single frame -> always clean sync fallback, 0 drops */
		clCaptureQueueStats_t statsTinyBudget{};
		MiniAviWriter tinyBudgetAvi = runRecording( 4u, 1, 4u, 1024u, 0, &statsTinyBudget );
		TEST_CHECK( statsTinyBudget.asyncSubmitted == 0u );
		TEST_CHECK( statsTinyBudget.syncFallbacks == frameCount );
		TEST_CHECK( statsTinyBudget.lastFallbackReason == CL_CAPTURE_FALLBACK_BUDGET_FULL );
		TEST_CHECK( tinyBudgetAvi.finishedSegments == serialAvi.finishedSegments );
	}
}

/* =========================================================================
 * TEST 5: Write failure, immediate quit, vid_restart/map restart, Com_Error
 * ========================================================================= */
static void TestFailureLifecycleAndRestarts() {
	const uint32_t w = 256u, h = 192u, stride = w * 3u;
	std::vector<uint8_t> pixels( static_cast<size_t>( stride ) * h );
	FillPatternRgb24( pixels.data(), w, h, stride, 0x4444u );

	clCaptureImageDesc_t img{};
	img.width = w; img.height = h; img.srcStrideBytes = stride;
	img.dstLinePadAlign = 4u; img.quality = 88; img.flipVertical = 1;

	/* 5A: Owner-side write failure propagation (zero crash, zero leak) */
	{
		StartPool( 4u, 4u );
		struct FailSinkState {
			uint64_t failOnId = 3u;
			int      writes = 0;
			int      errors = 0;
			uint64_t errorId = 0u;
		} st{};

		clCaptureQueueConfig_t cfg{};
		CL_CaptureQueue_DefaultConfig( &cfg );
		cfg.maxPending = 6u;
		cfg.maxBytes = 32u * 1024u * 1024u;
		cfg.asyncEnabled = 1;
		cfg.sinks.writeVideoFrame = []( uint64_t id, const uint8_t *, size_t, void *u ) -> int {
			TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
			auto *s = static_cast<FailSinkState *>( u );
			++s->writes;
			return ( id == s->failOnId ) ? -5 : 0;
		};
		cfg.sinks.onError = []( uint64_t id, const char *, int status, const char *msg, void *u ) {
			TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
			TEST_CHECK( status == -5 && msg != nullptr && msg[0] != '\0' );
			auto *s = static_cast<FailSinkState *>( u );
			++s->errors;
			s->errorId = id;
		};
		cfg.sinks.user = &st;

		clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
		TEST_CHECK( q != nullptr );
		for ( int i = 0; i < 6; ++i ) {
			const clCaptureSubmitResult_t r = CL_CaptureQueue_SubmitVideo(
				q, CL_CAPTURE_CODEC_MJPEG, &img, pixels.data(), CL_CAPTURE_FLAG_NONE, nullptr );
			TEST_CHECK( r == CL_CAPTURE_SUBMIT_QUEUED_ASYNC || r == CL_CAPTURE_SUBMIT_SYNC_OK || r == CL_CAPTURE_SUBMIT_ERR_WRITE );
		}
		const int flushRc = CL_CaptureQueue_Flush( q );
		TEST_CHECK( flushRc == -5 || st.errors == 1 );
		TEST_CHECK( st.errors == 1 && st.errorId == 3u );
		TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );
		TEST_CHECK( CL_CaptureQueue_CurrentBytes( q ) == 0u );
		CL_CaptureQueue_Destroy( q );
		StopPool();
	}

	/* 5B: Immediate quit mid-encode + scope close before CL_CloseAVI flush
	 *     -> MUST finish encoding every owned frame (zero dropped/truncated frames!) */
	{
		StartPool( 4u, 4u );
		MiniAviWriter avi{};
		avi.Open( w, h, true, 10u * 1024u * 1024u );

		std::atomic<bool> gate{ false };
		clCaptureQueueConfig_t cfg{};
		CL_CaptureQueue_DefaultConfig( &cfg );
		cfg.maxPending = 6u;
		cfg.maxBytes = 32u * 1024u * 1024u;
		cfg.asyncEnabled = 1;
		cfg.scopeMask = JOB_SCOPE_MASK_FS;
		cfg.sinks.writeVideoFrame = []( uint64_t, const uint8_t *d, size_t sz, void *u ) -> int {
			static_cast<MiniAviWriter *>( u )->WriteVideo( d, sz );
			return 0;
		};
		cfg.sinks.user = &avi;
		cfg.debugWorkerBeforeEncode = []( uint64_t, void *u ) {
			auto *g = static_cast<std::atomic<bool> *>( u );
			while ( !g->load( std::memory_order_acquire ) ) {
				std::this_thread::yield();
			}
		};
		cfg.debugWorkerHookUser = &gate;

		clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
		TEST_CHECK( q != nullptr );
		std::vector<std::vector<uint8_t>> srcs( 6u, pixels );
		for ( int i = 0; i < 6; ++i ) {
			TEST_CHECK( CL_CaptureQueue_SubmitVideo(
				q, CL_CAPTURE_CODEC_MJPEG, &img, srcs[static_cast<size_t>( i )].data(),
				CL_CAPTURE_FLAG_NONE, nullptr ) == CL_CAPTURE_SUBMIT_QUEUED_ASYNC );
		}

		/* Simulate immediate quit / scope close while jobs are still queued or active */
		Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
		gate.store( true, std::memory_order_release );
		Jobs_Drain( JOB_SCOPE_MASK_FS );

		/* Now clean flush runs (like CL_CloseAVI): cancelled frames recover cleanly
		 * synchronously from their owned pixel copies -> ALL 6 frames valid & intact! */
		TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
		avi.Close( false );

		clCaptureQueueStats_t st{};
		CL_CaptureQueue_GetStats( q, &st );
		TEST_CHECK( st.currentPendingJobs == 0u && st.currentBytes == 0u );
		TEST_CHECK( st.cancelRecoveries > 0u );
		VerifyAviSegmentsIntegrity( avi.finishedSegments, 6u, w, h, true, srcs, stride, {} );

		CL_CaptureQueue_Destroy( q );
		StopPool();
	}

	/* 5C: vid_restart + map restart mid-capture (JOB_SCOPE_MASK_RENDERER & MAP close/reopen) */
	{
		StartPool( 4u, 4u );
		int committed = 0;
		clCaptureQueueConfig_t cfg{};
		CL_CaptureQueue_DefaultConfig( &cfg );
		cfg.maxPending = 4u;
		cfg.maxBytes = 32u * 1024u * 1024u;
		cfg.asyncEnabled = 1;
		cfg.scopeMask = JOB_SCOPE_MASK_FS;
		cfg.registerCleanup = 1;
		cfg.sinks.writeVideoFrame = []( uint64_t, const uint8_t *d, size_t sz, void *u ) -> int {
			TEST_CHECK( d != nullptr && sz > 64u );
			++( *static_cast<int *>( u ) );
			return 0;
		};
		cfg.sinks.user = &committed;

		clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
		TEST_CHECK( q != nullptr );

		for ( int cycle = 0; cycle < 5; ++cycle ) {
			for ( int f = 0; f < 3; ++f ) {
				TEST_CHECK( CL_CaptureQueue_SubmitVideo(
					q, CL_CAPTURE_CODEC_MJPEG, &img, pixels.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
			}
			/* Simulate vid_restart & map restart */
			TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
			Jobs_ScopeClose( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );
			Jobs_Drain( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_RENDERER | JOB_SCOPE_MASK_MAP );
		}
		TEST_CHECK( committed == 15 );
		TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );
		TEST_CHECK( CL_CaptureQueue_CurrentBytes( q ) == 0u );

		/* 5D: Emergency Com_Error / Jobs_QuiesceForError abort + recovery */
		for ( int f = 0; f < 4; ++f ) {
			TEST_CHECK( CL_CaptureQueue_SubmitVideo(
				q, CL_CAPTURE_CODEC_MJPEG, &img, pixels.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
		}
		Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );
		TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );
		TEST_CHECK( CL_CaptureQueue_CurrentBytes( q ) == 0u );
		TEST_CHECK( Jobs_ScopeUnreleasedGroupCount( JOB_SCOPE_MASK_ALL ) == 0u );

		/* Reopen scopes after ERR_DROP recovery and verify capture works again cleanly */
		Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
		const int beforeRecover = committed;
		TEST_CHECK( CL_CaptureQueue_SubmitVideo(
			q, CL_CAPTURE_CODEC_MJPEG, &img, pixels.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
		TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
		TEST_CHECK( committed == beforeRecover + 1 );

		CL_CaptureQueue_Destroy( q );
		StopPool();
	}
}

/* =========================================================================
 * TEST 6: Immediate-sync semantics (thumbnails, saveshots, cubemap faces)
 *         vs optional async screenshots across JPEG/PNG/TGA/BMP
 * ========================================================================= */
static void TestScreenshotsThumbnailsAndCubemaps() {
	StartPool( 4u, 4u );

	struct ShotRecord {
		uint64_t             id = 0u;
		std::string          filename;
		std::vector<uint8_t> bytes;
		int                  silent = 0;
		int                  hasViewpos = 0;
		float                vieworg[3] = {};
	};
	struct ShotSink {
		std::vector<ShotRecord>           log;
		std::map<std::string, ShotRecord> disk;
	} sink{};

	clCaptureQueueConfig_t cfg{};
	CL_CaptureQueue_DefaultConfig( &cfg );
	cfg.maxPending = 4u;
	cfg.maxBytes = 32u * 1024u * 1024u;
	cfg.asyncEnabled = 1;
	cfg.rowParallelEnabled = 1;
	cfg.rowMinParallelPixels = 1u;
	cfg.sinks.writeScreenshot = []( uint64_t id, const char *fname, const uint8_t *d, size_t sz,
	                                int silent, int hasVp, const float org[3], const float[9], void *u ) -> int {
		TEST_CHECK( std::this_thread::get_id() == g_ownerThreadId );
		auto *s = static_cast<ShotSink *>( u );
		ShotRecord r{};
		r.id = id;
		r.filename = fname;
		r.bytes.assign( d, d + sz );
		r.silent = silent;
		r.hasViewpos = hasVp;
		if ( hasVp && org ) {
			std::memcpy( r.vieworg, org, sizeof( r.vieworg ) );
		}
		s->log.push_back( r );
		s->disk[r.filename] = r;
		return 0;
	};
	cfg.sinks.user = &sink;

	clCaptureQueue_t *q = CL_CaptureQueue_Create( &cfg );
	TEST_CHECK( q != nullptr );

	/* 6A: Thumbnail / saveshot MUST complete synchronously before returning */
	{
		const uint32_t side = 128u, stride = side * 3u;
		std::vector<uint8_t> thumb( static_cast<size_t>( stride ) * side );
		FillPatternRgb24( thumb.data(), side, side, stride, 0xAAAAu );

		clCaptureImageDesc_t img{};
		img.width = side; img.height = side; img.srcStrideBytes = stride;
		img.dstLinePadAlign = 1u; img.quality = 90; img.flipVertical = 1;

		clCaptureScreenshotMeta_t meta{};
		meta.filename = "save/autosave_thumb.tga";
		meta.silent = 1;

		TEST_CHECK( CL_CaptureQueue_SubmitScreenshot(
			q, CL_CAPTURE_CODEC_TGA_FILE, &img, thumb.data(), &meta,
			CL_CAPTURE_FLAG_IMMEDIATE_SYNC, nullptr ) == CL_CAPTURE_SUBMIT_SYNC_OK );
		/* File MUST be immediately present on disk right now! */
		TEST_CHECK( sink.disk.count( "save/autosave_thumb.tga" ) == 1u );
		TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );
		TEST_CHECK( sink.disk["save/autosave_thumb.tga"].bytes.size() == 18u + thumb.size() );
	}

	/* 6B: 6 Cubemap faces reusing ONE buffer MUST complete synchronously per face */
	{
		static const char *kFaces[6] = {
			"screenshots/cube-front.jpg", "screenshots/cube-back.jpg",
			"screenshots/cube-left.jpg",  "screenshots/cube-right.jpg",
			"screenshots/cube-top.jpg",   "screenshots/cube-bottom.jpg"
		};
		const uint32_t sz = 128u, stride = sz * 3u;
		std::vector<uint8_t> sharedFaceBuf( static_cast<size_t>( stride ) * sz );

		clCaptureImageDesc_t img{};
		img.width = sz; img.height = sz; img.srcStrideBytes = stride;
		img.dstLinePadAlign = 1u; img.quality = 95; img.flipVertical = 1;

		for ( int f = 0; f < 6; ++f ) {
			FillPatternRgb24( sharedFaceBuf.data(), sz, sz, stride, 0xBB00u + static_cast<uint32_t>( f ) * 61u );
			clCaptureScreenshotMeta_t meta{};
			meta.filename = kFaces[f];
			meta.hasViewpos = 1;
			meta.vieworg[0] = static_cast<float>( f * 10 );

			TEST_CHECK( CL_CaptureQueue_SubmitScreenshot(
				q, CL_CAPTURE_CODEC_JPEG_FILE, &img, sharedFaceBuf.data(), &meta,
				CL_CAPTURE_FLAG_IMMEDIATE_SYNC, nullptr ) == CL_CAPTURE_SUBMIT_SYNC_OK );
			/* Must already exist immediately before sharedFaceBuf is overwritten by next face! */
			TEST_CHECK( sink.disk.count( kFaces[f] ) == 1u );
			TEST_CHECK( CL_CaptureQueue_PendingCount( q ) == 0u );

			uint32_t dw = 0u, dh = 0u;
			std::vector<uint8_t> dec;
			TEST_CHECK( DecodeJpegTopDownRgb( sink.disk[kFaces[f]].bytes.data(),
				sink.disk[kFaces[f]].bytes.size(), &dw, &dh, &dec ) );
			TEST_CHECK( dw == sz && dh == sz );
			TEST_CHECK( ComputePsnrAgainstBottomUp( sharedFaceBuf.data(), sz, sz, stride, dec ) > 32.0 );
		}
	}

	/* 6C: Async non-immediate screenshots across JPEG, PNG, TGA, BMP in exact order */
	{
		const uint32_t w = 160u, h = 120u, stride = w * 3u;
		std::vector<uint8_t> buf( static_cast<size_t>( stride ) * h );
		FillPatternRgb24( buf.data(), w, h, stride, 0xCCCCu );

		clCaptureImageDesc_t img{};
		img.width = w; img.height = h; img.srcStrideBytes = stride;
		img.dstLinePadAlign = 4u; img.quality = 90; img.flipVertical = 1;

		const size_t baseCount = sink.log.size();
		struct ShotSpec { clCaptureCodec_t codec; const char *name; };
		static const ShotSpec kSpecs[] = {
			{ CL_CAPTURE_CODEC_JPEG_FILE, "screenshots/async-0.jpg" },
			{ CL_CAPTURE_CODEC_PNG_FILE,  "screenshots/async-1.png" },
			{ CL_CAPTURE_CODEC_TGA_FILE,  "screenshots/async-2.tga" },
			{ CL_CAPTURE_CODEC_BMP_FILE,  "screenshots/async-3.bmp" },
		};
		for ( const auto &sp : kSpecs ) {
			clCaptureScreenshotMeta_t meta{};
			meta.filename = sp.name;
			const clCaptureSubmitResult_t sr = CL_CaptureQueue_SubmitScreenshot(
				q, sp.codec, &img, buf.data(), &meta, CL_CAPTURE_FLAG_NONE, nullptr );
			TEST_CHECK( sr == CL_CAPTURE_SUBMIT_QUEUED_ASYNC || sr == CL_CAPTURE_SUBMIT_SYNC_OK );
		}

		TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
		TEST_CHECK( sink.log.size() == baseCount + 4u );
		for ( size_t i = 0u; i < 4u; ++i ) {
			TEST_CHECK( sink.log[baseCount + i].filename == kSpecs[i].name );
		}

		/* Verify PNG matches oracle byte-for-byte */
		const std::vector<uint8_t> expPng = OracleBuildPng( buf.data(), w, h, stride );
		TEST_CHECK( sink.disk["screenshots/async-1.png"].bytes == expPng );
		/* Verify JPEG decodes cleanly */
		uint32_t dw = 0u, dh = 0u;
		std::vector<uint8_t> dec;
		TEST_CHECK( DecodeJpegTopDownRgb( sink.disk["screenshots/async-0.jpg"].bytes.data(),
			sink.disk["screenshots/async-0.jpg"].bytes.size(), &dw, &dh, &dec ) );
		TEST_CHECK( dw == w && dh == h );
	}

	CL_CaptureQueue_Destroy( q );
	StopPool();
}

/* =========================================================================
 * BENCHMARK SUITE (--bench / --bench-json):
 *   1. Synchronous parallel row conversion (BGR24 + PNG scanlines)
 *   2. Bounded async MJPEG/AVI frame encoding (owner-thread stall & burst FPS)
 *   at 1280x720 and 1920x1080 across 0, 1, 2, 4 workers (p50 / p95 / p99)
 * ========================================================================= */
struct Percentiles {
	double p50 = 0.0;
	double p95 = 0.0;
	double p99 = 0.0;
};

static Percentiles ComputePercentiles( std::vector<double> samples ) {
	Percentiles out{};
	if ( samples.empty() ) {
		return out;
	}
	std::sort( samples.begin(), samples.end() );
	const size_t n = samples.size();
	out.p50 = samples[n / 2u];
	out.p95 = samples[static_cast<size_t>( static_cast<double>( n - 1u ) * 0.95 )];
	out.p99 = samples[static_cast<size_t>( static_cast<double>( n - 1u ) * 0.99 )];
	return out;
}

static void RunBenchmarks( bool emitJson ) {
	struct BenchRes { uint32_t w, h; const char *label; int rowIters; int mjpegFrames; };
	static const BenchRes kRes[] = {
		{ 1280u,  720u, "1280x720",  40, 24 },
		{ 1920u, 1080u, "1920x1080", 25, 20 },
	};
	static const uint32_t kWorkerSweep[] = { 0u, 1u, 2u, 4u };
	const uint32_t detected = Jobs_DetectAvailableCpus();

	if ( emitJson ) {
		std::printf( "{\n  \"detected_cpus\": %u,\n  \"worker_counts\": [0, 1, 2, 4],\n  \"resolutions\": [\n", detected );
	} else {
		std::printf( "JOB-09 Capture Encoding Benchmark (detected CPUs=%u)\n", detected );
	}

	for ( size_t r = 0u; r < sizeof( kRes ) / sizeof( kRes[0] ); ++r ) {
		const BenchRes &br = kRes[r];
		const uint32_t stride = br.w * 3u;
		const uint32_t bgrStride = AlignUp( stride, 4u );
		std::vector<uint8_t> src( static_cast<size_t>( stride ) * br.h );
		std::vector<uint8_t> dstBgr( static_cast<size_t>( bgrStride ) * br.h );
		std::vector<uint8_t> dstPng( ( static_cast<size_t>( stride ) + 1u ) * br.h );
		FillPatternRgb24( src.data(), br.w, br.h, stride, 0xBEEFu + static_cast<uint32_t>( r ) );

		struct WorkerBenchRow {
			uint32_t    workers = 0u;
			Percentiles bgrUs{};
			Percentiles pngPrepUs{};
			Percentiles mjpegOwnerUs{};
			double      mjpegBurstTotalMs = 0.0;
			double      mjpegFps = 0.0;
			size_t      peakQueueBytes = 0u;
		};
		std::array<WorkerBenchRow, 4> rows{};

		for ( size_t wi = 0u; wi < 4u; ++wi ) {
			const uint32_t wc = kWorkerSweep[wi];
			rows[wi].workers = wc;
			StartPool( wc, wc > 0u ? wc : 1u, 128u * 1024u * 1024u );

			/* Warmup + measure BGR24 row conversion */
			for ( int i = 0; i < 3; ++i ) {
				CL_CaptureConvertRgbToBgr( src.data(), dstBgr.data(), br.w, br.h, stride, bgrStride, 0,
					wc > 0u ? 1 : 0, 0u, 0u, JOB_SCOPE_MASK_FS, nullptr );
			}
			std::vector<double> bgrSamples( static_cast<size_t>( br.rowIters ) );
			for ( int i = 0; i < br.rowIters; ++i ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				CL_CaptureConvertRgbToBgr( src.data(), dstBgr.data(), br.w, br.h, stride, bgrStride, 0,
					wc > 0u ? 1 : 0, 0u, 0u, JOB_SCOPE_MASK_FS, nullptr );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				bgrSamples[static_cast<size_t>( i )] = static_cast<double>( t1 - t0 ) / 1000.0;
			}
			rows[wi].bgrUs = ComputePercentiles( std::move( bgrSamples ) );

			/* Warmup + measure PNG scanline prep */
			for ( int i = 0; i < 3; ++i ) {
				CL_CapturePrepPngScanlines( src.data(), dstPng.data(), br.w, br.h, stride,
					wc > 0u ? 1 : 0, 0u, 0u, JOB_SCOPE_MASK_FS, nullptr );
			}
			std::vector<double> pngSamples( static_cast<size_t>( br.rowIters ) );
			for ( int i = 0; i < br.rowIters; ++i ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				CL_CapturePrepPngScanlines( src.data(), dstPng.data(), br.w, br.h, stride,
					wc > 0u ? 1 : 0, 0u, 0u, JOB_SCOPE_MASK_FS, nullptr );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				pngSamples[static_cast<size_t>( i )] = static_cast<double>( t1 - t0 ) / 1000.0;
			}
			rows[wi].pngPrepUs = ComputePercentiles( std::move( pngSamples ) );

			/* Measure AVI MJPEG capture encoding (owner-thread stall & burst throughput) */
			uint64_t totalWrittenBytes = 0u;
			clCaptureQueueConfig_t qcfg{};
			CL_CaptureQueue_DefaultConfig( &qcfg );
			qcfg.maxPending = 8u;
			qcfg.maxBytes = 96u * 1024u * 1024u;
			qcfg.asyncEnabled = ( wc > 0u ) ? 1 : 0;
			qcfg.sinks.writeVideoFrame = []( uint64_t, const uint8_t *, size_t sz, void *u ) -> int {
				*static_cast<uint64_t *>( u ) += static_cast<uint64_t>( sz );
				return 0;
			};
			qcfg.sinks.user = &totalWrittenBytes;

			clCaptureQueue_t *q = CL_CaptureQueue_Create( &qcfg );
			TEST_CHECK( q != nullptr );

			clCaptureImageDesc_t img{};
			img.width = br.w; img.height = br.h; img.srcStrideBytes = stride;
			img.dstLinePadAlign = 4u; img.quality = 90; img.flipVertical = 1;

			/* Warmup 2 frames */
			for ( int i = 0; i < 2; ++i ) {
				TEST_CHECK( CL_CaptureQueue_SubmitVideo( q, CL_CAPTURE_CODEC_MJPEG, &img, src.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
			}
			TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
			CL_CaptureQueue_ResetStats( q );

			std::vector<double> ownerStallSamples( static_cast<size_t>( br.mjpegFrames ) );
			const uint64_t burstStart = Jobs_MonotonicTimeNs();
			for ( int i = 0; i < br.mjpegFrames; ++i ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				TEST_CHECK( CL_CaptureQueue_SubmitVideo( q, CL_CAPTURE_CODEC_MJPEG, &img, src.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
				TEST_CHECK( CL_CaptureQueue_Pump( q ) == 0 );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				ownerStallSamples[static_cast<size_t>( i )] = static_cast<double>( t1 - t0 ) / 1000.0;
				/* Pace lightly between frames (2 ms) to resemble real game frame cadence when async */
				if ( wc > 0u ) {
					std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
				}
			}
			TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
			const uint64_t burstEnd = Jobs_MonotonicTimeNs();

			/* Also measure unpaced max burst throughput (pure encoder throughput) */
			const uint64_t rawBurstStart = Jobs_MonotonicTimeNs();
			for ( int i = 0; i < br.mjpegFrames; ++i ) {
				TEST_CHECK( CL_CaptureQueue_SubmitVideo( q, CL_CAPTURE_CODEC_MJPEG, &img, src.data(), CL_CAPTURE_FLAG_NONE, nullptr ) >= 0 );
			}
			TEST_CHECK( CL_CaptureQueue_Flush( q ) == 0 );
			const uint64_t rawBurstEnd = Jobs_MonotonicTimeNs();
			(void)burstStart;
			(void)burstEnd;

			clCaptureQueueStats_t st{};
			CL_CaptureQueue_GetStats( q, &st );
			rows[wi].mjpegOwnerUs = ComputePercentiles( std::move( ownerStallSamples ) );
			rows[wi].mjpegBurstTotalMs = static_cast<double>( rawBurstEnd - rawBurstStart ) / 1e6;
			rows[wi].mjpegFps = rows[wi].mjpegBurstTotalMs > 0.0
				? ( static_cast<double>( br.mjpegFrames ) * 1000.0 / rows[wi].mjpegBurstTotalMs )
				: 0.0;
			rows[wi].peakQueueBytes = st.peakBytes;

			CL_CaptureQueue_Destroy( q );
			StopPool();
		}

		const double baseBgrP50 = rows[0].bgrUs.p50;
		const double basePngP50 = rows[0].pngPrepUs.p50;
		const double baseOwnerP50 = rows[0].mjpegOwnerUs.p50;
		const double baseBurstMs = rows[0].mjpegBurstTotalMs;

		if ( emitJson ) {
			std::printf( "    {\n      \"resolution\": \"%s\", \"width\": %u, \"height\": %u,\n      \"workers\": [\n",
				br.label, br.w, br.h );
			for ( size_t wi = 0u; wi < 4u; ++wi ) {
				const auto &x = rows[wi];
				const double bgrSpeedup = x.bgrUs.p50 > 0.0 ? baseBgrP50 / x.bgrUs.p50 : 0.0;
				const double pngSpeedup = x.pngPrepUs.p50 > 0.0 ? basePngP50 / x.pngPrepUs.p50 : 0.0;
				const double ownerReductionPct = baseOwnerP50 > 0.0
					? ( ( baseOwnerP50 - x.mjpegOwnerUs.p50 ) * 100.0 / baseOwnerP50 ) : 0.0;
				const double burstSpeedup = x.mjpegBurstTotalMs > 0.0 ? baseBurstMs / x.mjpegBurstTotalMs : 0.0;
				std::printf(
					"        {\"workers\": %u, "
					"\"bgr_row_us\": {\"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"speedup\": %.3f}, "
					"\"png_prep_us\": {\"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"speedup\": %.3f}, "
					"\"mjpeg_owner_stall_us\": {\"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"reduction_pct\": %.2f}, "
					"\"mjpeg_burst\": {\"frames\": %d, \"total_ms\": %.2f, \"fps\": %.2f, \"speedup\": %.3f, \"peak_queue_bytes\": %zu}}%s\n",
					x.workers,
					x.bgrUs.p50, x.bgrUs.p95, x.bgrUs.p99, bgrSpeedup,
					x.pngPrepUs.p50, x.pngPrepUs.p95, x.pngPrepUs.p99, pngSpeedup,
					x.mjpegOwnerUs.p50, x.mjpegOwnerUs.p95, x.mjpegOwnerUs.p99, ownerReductionPct,
					br.mjpegFrames, x.mjpegBurstTotalMs, x.mjpegFps, burstSpeedup, x.peakQueueBytes,
					( wi + 1u < 4u ) ? "," : "" );
			}
			std::printf( "      ]\n    }%s\n", ( r + 1u < sizeof( kRes ) / sizeof( kRes[0] ) ) ? "," : "" );
		} else {
			std::printf( "\n=== %s ===\n", br.label );
			std::printf( "%-8s | %22s | %22s | %26s | %18s\n",
				"workers", "BGR row p50/p95/p99 us", "PNG prep p50/p95/p99", "MJPEG owner stall p50/p95", "MJPEG burst FPS" );
			for ( size_t wi = 0u; wi < 4u; ++wi ) {
				const auto &x = rows[wi];
				const double bgrSp = x.bgrUs.p50 > 0.0 ? baseBgrP50 / x.bgrUs.p50 : 0.0;
				const double redPct = baseOwnerP50 > 0.0 ? ( ( baseOwnerP50 - x.mjpegOwnerUs.p50 ) * 100.0 / baseOwnerP50 ) : 0.0;
				const double burstSp = x.mjpegBurstTotalMs > 0.0 ? baseBurstMs / x.mjpegBurstTotalMs : 0.0;
				std::printf( "%-8u | %6.1f/%6.1f/%6.1f (%4.2fx) | %6.1f/%6.1f/%6.1f | %7.1f/%7.1f (%+5.1f%%) | %6.1f (%4.2fx)\n",
					x.workers,
					x.bgrUs.p50, x.bgrUs.p95, x.bgrUs.p99, bgrSp,
					x.pngPrepUs.p50, x.pngPrepUs.p95, x.pngPrepUs.p99,
					x.mjpegOwnerUs.p50, x.mjpegOwnerUs.p95, -redPct,
					x.mjpegFps, burstSp );
			}
		}
	}

	if ( emitJson ) {
		std::printf( "  ]\n}\n" );
	}
}

} // namespace

int main( int argc, char **argv ) {
	g_ownerThreadId = std::this_thread::get_id();

	bool runBench = false;
	bool emitJson = false;
	for ( int i = 1; i < argc; ++i ) {
		if ( std::strcmp( argv[i], "--bench" ) == 0 ) {
			runBench = true;
		} else if ( std::strcmp( argv[i], "--bench-json" ) == 0 ) {
			runBench = true;
			emitJson = true;
		}
	}

	Watchdog watchdog( runBench ? 180 : 90 );

	if ( runBench ) {
		RunBenchmarks( emitJson );
		return 0;
	}

	TestRowConversionValidationAndParity();
	TestReentrantCodecsAndDecodeParity();
	TestAsyncReversedOrderAndOwnedCopy();
	TestAviInterleaveSplitAndBackpressure();
	TestFailureLifecycleAndRestarts();
	TestScreenshotsThumbnailsAndCubemaps();

	TEST_CHECK( g_threadViolations.load() == 0u );
	std::printf( "fntech3_capture_jobs_tests: PASS (all 6 suites passed, 0 thread violations, 0 leaks)\n" );
	return 0;
}
