/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

extern "C" {
#include "client.h"
#include "cl_capture_jobs.h"
}
//#include "../qcommon/q_shared.h"
#include <setjmp.h>

#include "client_cpp.h"

#include <array>
#include "DecodedImageCache.h"

using fnql::ScopedTempMemory;

/*
 * Include file for users of JPEG library.
 * You will need to have included system headers that define at least
 * the typedefs FILE and size_t before you can include jpeglib.h.
 * (stdio.h is sufficient on ANSI-conforming systems.)
 * You may also wish to include "jerror.h".
 */

#include <jpeglib.h>
#if JPEG_LIB_VERSION < 80 && !defined(MEM_SRCDST_SUPPORTED)
#	error Need libjpeg >= 80 or jpeg_mem_ support
#endif

/* Catching errors, as done in libjpeg's example.c */
struct q_jpeg_error_mgr_t {
  struct jpeg_error_mgr pub;  /* "public" fields */
  jmp_buf setjmp_buffer;  /* for return to caller */
};


static void CL_JPGErrorExit(j_common_ptr cinfo)
{
	std::array<char, JMSG_LENGTH_MAX> buffer;
  
	/* cinfo->err really points to a q_jpeg_error_mgr_s struct, so coerce pointer */
	q_jpeg_error_mgr_t *jerr = reinterpret_cast<q_jpeg_error_mgr_t *>( cinfo->err );
  
	(*cinfo->err->format_message)( cinfo, buffer.data() );
  
	Com_Printf( "Error: %s", buffer.data() );
  
	/* Return control to the setjmp point */
	Q_longjmp( jerr->setjmp_buffer, 1 );
}


static void CL_JPGOutputMessage(j_common_ptr cinfo)
{
  std::array<char, JMSG_LENGTH_MAX> buffer;
  
  /* Create the message */
  (*cinfo->err->format_message) (cinfo, buffer.data());
  
  /* Send it to stderr, adding a newline */
  Com_Printf( "%s\n", buffer.data() );
}


#if defined(_WIN64) || defined(__LP64__) || (defined(UINTPTR_MAX) && UINTPTR_MAX > 0xffffffffu)
static constexpr std::size_t CL_JPEG_CACHE_DEFAULT_MEGS = 192u;
#define CL_JPEG_CACHE_DEFAULT_STR "192"
#define CL_JPEG_CACHE_MAX_STR "256"
#else
static constexpr std::size_t CL_JPEG_CACHE_DEFAULT_MEGS = 32u;
#define CL_JPEG_CACHE_DEFAULT_STR "32"
#define CL_JPEG_CACHE_MAX_STR "64"
#endif

static constexpr unsigned int CL_JPEG_MAX_DECODE_DIM = 2048u;

static fntech3::DecodedImageCache cl_jpegCache(CL_JPEG_CACHE_DEFAULT_MEGS * 1024u * 1024u);

static void CL_JpegCacheInfo_f(void) {
	Com_Printf("JPEG cache: %.1f MiB, %u hits, %u misses\n",
		cl_jpegCache.Bytes() / (1024.0 * 1024.0),
		static_cast<unsigned>(cl_jpegCache.Hits()), static_cast<unsigned>(cl_jpegCache.Misses()));
}

void CL_LoadJPG( const char *filename, unsigned char **pic, int *width, int *height )
{
	/* This struct contains the JPEG decompression parameters and pointers to
	* working space (which is allocated as needed by the JPEG library).
	*/
	struct jpeg_decompress_struct cinfo{};
	/* We use our private extension JPEG error handler.
	* Note that this struct must live as long as the main JPEG parameter
	* struct, to avoid dangling-pointer problems.
	*/
	/* This struct represents a JPEG error handler.  It is declared separately
	 * because applications often want to supply a specialized error handler
	 * (see the second half of this file for an example).  But here we just
	 * take the easy way out and use the standard error handler, which will
	 * print a message on stderr and call exit() if compression fails.
	* Note that this struct must live as long as the main JPEG parameter
	* struct, to avoid dangling-pointer problems.
	*/
	q_jpeg_error_mgr_t jerr;
	/* More stuff */
	JSAMPARRAY buffer;		/* Output row buffer */
	unsigned int row_stride;	/* physical row width in output buffer */
	unsigned int pixelcount, memcount;
	unsigned int sindex, dindex;
	byte *out;
	int len;
	union {
		byte *b;
		void *v;
	} fbuffer;
	byte  *buf;
	static cvar_t *cacheMegs;
	if (!cacheMegs) {
		cacheMegs = Cvar_Get("cl_jpegCacheMegs", CL_JPEG_CACHE_DEFAULT_STR, CVAR_ARCHIVE);
		Cvar_CheckRange(cacheMegs, "0", CL_JPEG_CACHE_MAX_STR, CV_INTEGER);
		Cvar_SetDescription(cacheMegs, "Memory limit for decoded JPEG reuse between maps. 0 disables the cache.");
		Cmd_AddCommand("jpegcacheinfo", CL_JpegCacheInfo_f);
	}
	cl_jpegCache.SetCapacity(static_cast<size_t>(cacheMegs->integer) * 1024u * 1024u);

	/* In this example we want to open the input file before doing anything else,
	 * so that the setjmp() error recovery below can assume the file is open.
	 * VERY IMPORTANT: use "b" option to fopen() if you are on a machine that
	 * requires it in order to read binary files.
	*/

	len = FS_ReadFile( const_cast<char *>( filename ), &fbuffer.v );
	if ( !fbuffer.b || len < 0 ) {
		return;
	}
	const auto *cached = cl_jpegCache.Find(filename, fbuffer.b, static_cast<size_t>(len));
	if (cached) {
		*pic = static_cast<byte *>(Z_Malloc(static_cast<int>(cached->pixels.size())));
		Com_Memcpy(*pic, cached->pixels.data(), cached->pixels.size());
		*width = cached->width;
		*height = cached->height;
		FS_FreeFile(fbuffer.v);
		return;
	}

	/* Step 1: allocate and initialize JPEG decompression object */

	/* We have to set up the error handler first, in case the initialization
	 * step fails.  (Unlikely, but it could happen if you are out of memory.)
	 * This routine fills in the contents of struct jerr, and returns jerr's
	 * address which we place into the link field in cinfo.
	*/
	cinfo.err = jpeg_std_error(&jerr.pub);
	cinfo.err->error_exit = CL_JPGErrorExit;
	cinfo.err->output_message = CL_JPGOutputMessage;

	/* Establish the setjmp return context for R_JPGErrorExit to use. */
#if defined(_MSC_VER)
#pragma warning(push)
	// libjpeg's documented recovery contract requires setjmp here.  No C++
	// object with a non-trivial destructor is live across this boundary.
#pragma warning(disable: 4611)
#endif
	if ( Q_setjmp( jerr.setjmp_buffer ) )
	{
		/* If we get here, the JPEG code has signaled an error.
		* We need to clean up the JPEG object, close the input file, and return.
		*/
		jpeg_destroy_decompress( &cinfo );
		FS_FreeFile( fbuffer.v );

		/* Append the filename to the error for easier debugging */
		Com_Printf( ", loading file %s\n", filename );
		return;
	}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

  /* Now we can initialize the JPEG decompression object. */
  jpeg_create_decompress(&cinfo);

  /* Step 2: specify data source (eg, a file) */

  jpeg_mem_src(&cinfo, fbuffer.b, len);

  /* Step 3: read file parameters with jpeg_read_header() */

  static_cast<void>( jpeg_read_header( &cinfo, TRUE ) );
  /* We can ignore the return value from jpeg_read_header since
   *   (a) suspension is not possible with the stdio data source, and
   *   (b) we passed TRUE to reject a tables-only JPEG file as an error.
   * See libjpeg.doc for more info.
   */

  /* Step 4: set parameters for decompression */

  /*
   * Both renderers clamp uploaded textures to MAX_TEXTURE_SIZE (2048).
   * Use libjpeg's native DCT downscaling when a source image exceeds that bound
   * so oversized textures (e.g. 8192x8192 = 256 MiB RGBA) decode directly to
   * upload size instead of pinning a giant multi-segment zone block in VA.
   */
  {
    const unsigned int maxDim = cinfo.image_width > cinfo.image_height
      ? cinfo.image_width : cinfo.image_height;
    unsigned int denom = 1;
    while ( denom < 8u && ( ( maxDim + denom - 1u ) / denom ) > CL_JPEG_MAX_DECODE_DIM ) {
      denom <<= 1;
    }
    if ( denom > 1u ) {
      cinfo.scale_num = 1;
      cinfo.scale_denom = denom;
    }
  }

  /*
   * Make sure it always converts images to RGB color space. This will
   * automatically convert 8-bit greyscale images to RGB as well.
   */
#ifdef JCS_ALPHA_EXTENSIONS
  cinfo.out_color_space = JCS_EXT_RGBA;
#else
  cinfo.out_color_space = JCS_RGB;
#endif

  /* Step 5: Start decompressor */

  static_cast<void>( jpeg_start_decompress( &cinfo ) );
  /* We can ignore the return value since suspension is not possible
   * with the stdio data source.
   */

  /* We may need to do some setup of our own at this point before reading
   * the data.  After jpeg_start_decompress() we have the correct scaled
   * output image dimensions available, as well as the output colormap
   * if we asked for color quantization.
   * In this example, we need to make an output work buffer of the right size.
   */ 
  /* JSAMPLEs per row in output buffer */

  pixelcount = cinfo.output_width * cinfo.output_height;

  if(!cinfo.output_width || !cinfo.output_height
      || ((pixelcount * 4) / cinfo.output_width) / 4 != cinfo.output_height
      || pixelcount > 0x1FFFFFFF
      || (cinfo.output_components != 3 && cinfo.output_components != 4)
    )
  {
    // Free the memory to make sure we don't leak memory
    FS_FreeFile( fbuffer.v );
    jpeg_destroy_decompress(&cinfo);
  
    Com_Error( ERR_DROP, "LoadJPG: %s has an invalid image format: %dx%d*4=%d, components: %d", filename,
		    cinfo.output_width, cinfo.output_height, pixelcount * 4, cinfo.output_components);
  }

  memcount = pixelcount * 4;
  row_stride = cinfo.output_width * cinfo.output_components;

#ifdef ZONE_DEBUG
  out = static_cast<byte *>( Z_MallocDebug( static_cast<int>( memcount ), const_cast<char *>( "jpeg pixels" ),
	  const_cast<char *>( __FILE__ ), __LINE__ ) );
#else
  out = static_cast<byte *>( Z_Malloc( memcount ) );
#endif

  *width = cinfo.output_width;
  *height = cinfo.output_height;

  /* Step 6: while (scan lines remain to be read) */
  /*           jpeg_read_scanlines(...); */

  /* Here we use the library's state variable cinfo.output_scanline as the
   * loop counter, so that we don't have to keep track ourselves.
   */
  while (cinfo.output_scanline < cinfo.output_height) {
    /* jpeg_read_scanlines expects an array of pointers to scanlines.
     * Here the array is only one element long, but you could ask for
     * more than one scanline at a time if that's more convenient.
     */
	buf = ((out+(row_stride*cinfo.output_scanline)));
	buffer = &buf;
    static_cast<void>( jpeg_read_scanlines( &cinfo, buffer, 1 ) );
  }
  
  buf = out;

  // libjpeg-turbo writes opaque RGBA directly, avoiding a second pixel pass.
  // Keep the RGB path for system libjpeg without the alpha extensions.
  if (cinfo.output_components == 3) {
  sindex = pixelcount * cinfo.output_components;
  dindex = memcount;

  do
  {	
    buf[--dindex] = 255;
    buf[--dindex] = buf[--sindex];
    buf[--dindex] = buf[--sindex];
    buf[--dindex] = buf[--sindex];
  } while(sindex);
  }

  *pic = out;

  /* Step 7: Finish decompression */

  jpeg_finish_decompress(&cinfo);
  /* We can ignore the return value since suspension is not possible
   * with the stdio data source.
   */

  /* Step 8: Release JPEG decompression object */

  /* This is an important step since it will release a good deal of memory. */
  jpeg_destroy_decompress(&cinfo);

  /* After finish_decompress, we can close the input file.
   * Here we postpone it until after no more JPEG errors are possible,
   * so as to simplify the setjmp error logic above.  (Actually, I don't
   * think that jpeg_destroy can do an error exit, but why assume anything...)
   */
  cl_jpegCache.Store(filename, fbuffer.b, static_cast<size_t>(len), out, *width, *height);
  FS_FreeFile( fbuffer.v );

  /* At this point you may want to check to see whether any corrupt-data
   * warnings occurred (test whether jerr.pub.num_warnings is nonzero).
   */

  /* And we're done! */
}


/*
=================
SaveJPGToBuffer

Encodes JPEG from image in image_buffer and writes to buffer.
Expects RGB input data
=================
*/
size_t CL_SaveJPGToBuffer(byte *buffer, size_t bufSize, int quality,
    int image_width, int image_height, byte *image_buffer, int padding)
{
  if ( image_width <= 0 || image_height <= 0 || padding < 0 || !image_buffer ) {
    return 0;
  }

  // If recording an MJPEG AVI with async capture jobs enabled, copy pixels into
  // the bounded engine-owned ring and dispatch compression asynchronously.
  if ( CL_AVI_TryEnqueueAsyncMjpeg( buffer, bufSize, quality,
      image_width, image_height, image_buffer, padding ) ) {
    return 0;
  }

  const uint32_t stride = static_cast<uint32_t>( image_width ) * 3u + static_cast<uint32_t>( padding );
  size_t outcount = 0u;
  char errMsg[CL_CAPTURE_ERROR_MSG_BYTES] = {};
  const jobStatus_t st = CL_CaptureEncodeJpegReentrant(
    image_buffer,
    static_cast<uint32_t>( image_width ),
    static_cast<uint32_t>( image_height ),
    stride,
    quality,
    1, /* bottom-up scanlines */
    buffer,
    bufSize,
    &outcount,
    errMsg,
    sizeof( errMsg ),
    nullptr );
  if ( st != JOB_STATUS_OK ) {
    Com_Printf( "Error: %s\n", errMsg[0] ? errMsg : "JPEG compression failed" );
    return 0;
  }
  return outcount;
}


void CL_SaveJPG( const char *filename, int quality, int image_width, int image_height, byte *image_buffer, int padding )
{
	if ( !filename || !filename[0] || !image_buffer ||
		image_width <= 0 || image_height <= 0 || padding < 0 ) {
		return;
	}

	const uint32_t stride = static_cast<uint32_t>( image_width ) * 3u + static_cast<uint32_t>( padding );
	const int forceSync = ( cl_captureActive && cl_captureActive->integer != 0 ) ? 1 : 0;

	if ( !forceSync && CL_CaptureJobs_ScreenshotAsyncEnabled() ) {
		CL_CaptureJobs_ScreenshotSaveJpeg(
			filename,
			quality,
			static_cast<uint32_t>( image_width ),
			static_cast<uint32_t>( image_height ),
			image_buffer,
			stride,
			0 );
		return;
	}

	const size_t bufSize = CL_CaptureComputeOutputCapacity(
		CL_CAPTURE_CODEC_JPEG_FILE,
		static_cast<uint32_t>( image_width ),
		static_cast<uint32_t>( image_height ),
		1u );
	if ( bufSize == 0u ) {
		return;
	}
	auto outStorage = ScopedTempMemory::Allocate( bufSize );
	byte *out = outStorage.as<byte>();

	size_t encodedSize = 0u;
	char errMsg[CL_CAPTURE_ERROR_MSG_BYTES] = {};
	const jobStatus_t st = CL_CaptureEncodeJpegReentrant(
		image_buffer,
		static_cast<uint32_t>( image_width ),
		static_cast<uint32_t>( image_height ),
		stride,
		quality,
		1,
		out,
		bufSize,
		&encodedSize,
		errMsg,
		sizeof( errMsg ),
		nullptr );
	if ( st != JOB_STATUS_OK ) {
		Com_Printf( "Error: %s\n", errMsg[0] ? errMsg : "JPEG compression failed" );
		return;
	}
	FS_WriteFile( filename, out, static_cast<int>( encodedSize ) );
}
