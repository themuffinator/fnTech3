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
// tr_image.c
#include "tr_local.h"
#include "../renderercommon/tr_rtcw_image_mip.h"
#include "../renderercommon/tr_fog_math.h"
#include "../renderercommon/tr_image_resample.h"

static trResampleStats_t s_resampleStats;

static byte			 s_intensitytable[256];
static unsigned char s_gammatable[256];

static unsigned char s_gammatable_linear[256];

GLint	gl_filter_min = GL_LINEAR_MIPMAP_NEAREST;
GLint	gl_filter_max = GL_LINEAR;

#define FILE_HASH_SIZE		1024
static	image_t*		hashTable[FILE_HASH_SIZE];

/*
================
return a hash value for the filename
================
*/
#define generateHashValue(fname) Com_GenerateHashValue((fname),FILE_HASH_SIZE)


/*
** R_GammaCorrect
*/
void R_GammaCorrect( byte *buffer, int bufSize ) {
	int i;
#ifdef USE_VULKAN
	if ( vk.capture.image != VK_NULL_HANDLE )
		return;
	if ( !gls.deviceSupportsGamma )
		return;
#endif
	for ( i = 0; i < bufSize; i++ ) {
		buffer[i] = s_gammatable[buffer[i]];
	}
}

typedef struct {
	const char *name;
	GLint minimize, maximize;
} textureMode_t;

static const textureMode_t modes[] = {
	{"GL_NEAREST", GL_NEAREST, GL_NEAREST},
	{"GL_LINEAR", GL_LINEAR, GL_LINEAR},
	{"GL_NEAREST_MIPMAP_NEAREST", GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST},
	{"GL_LINEAR_MIPMAP_NEAREST", GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR},
	{"GL_NEAREST_MIPMAP_LINEAR", GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST},
	{"GL_LINEAR_MIPMAP_LINEAR", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR}
};

/*
===============
GL_TextureMode
===============
*/
void GL_TextureMode( const char *string ) {
	const textureMode_t *mode;
	image_t	*img;
	int		i;

	mode = NULL;
	for ( i = 0 ; i < ARRAY_LEN( modes ) ; i++ ) {
		if ( !Q_stricmp( modes[i].name, string ) ) {
			mode = &modes[i];
			break;
		}
	}

	if ( mode == NULL ) {
		ri.Printf( PRINT_ALL, "bad texture filter name '%s'\n", string );
		return;
	}

	gl_filter_min = mode->minimize;
	gl_filter_max = mode->maximize;

#ifdef USE_VULKAN
	if ( gl_filter_min == vk.samplers.filter_min && gl_filter_max == vk.samplers.filter_max ) {
		return;
	}
	vk_wait_idle();
	vk_destroy_samplers();

	vk.samplers.filter_min = gl_filter_min;
	vk.samplers.filter_max = gl_filter_max;
	vk_update_attachment_descriptors();
	/* vk_destroy_samplers() destroyed every sampler, not only the mipmap
	 * ones, so rewrite every image descriptor; the rest (the white image that
	 * fills unused sets, fog, dlight, UI and WebUI images) would otherwise
	 * keep a destroyed sampler. */
	for ( i = 0; i < tr.numImages; i++ ) {
		img = tr.images[i];
		if ( img == NULL || img->descriptor == VK_NULL_HANDLE || img->view == VK_NULL_HANDLE ) {
			continue;
		}
		vk_update_descriptor_set( img, ( img->flags & IMGFLAG_MIPMAP ) ? qtrue : qfalse );
	}
#else
	// hack to prevent trilinear from being set on voodoo,
	// because their driver freaks...
	if ( glConfig.hardwareType == GLHW_3DFX_2D3D && gl_filter_max == GL_LINEAR &&
		gl_filter_min == GL_LINEAR_MIPMAP_LINEAR ) {
		gl_filter_min = GL_LINEAR_MIPMAP_NEAREST;
		ri.Printf( PRINT_ALL, "Refusing to set trilinear on a voodoo.\n" );
	}

	// change all the existing mipmap texture objects
	for ( i = 0; i < tr.numImages; i++ ) {
		img = tr.images[ i ];
		if ( img->flags & IMGFLAG_MIPMAP ) {
			GL_Bind( img );
			qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter_min );
			qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter_max );
		}
	}
#endif
}


/*
===============
R_SumOfUsedImages
===============
*/
int R_SumOfUsedImages( void ) {
	const image_t *img;
	int i, total = 0;

	for ( i = 0; i < tr.numImages; i++ ) {
		img = tr.images[ i ];
		if ( img->frameUsed == tr.frameCount ) {
			total += img->uploadWidth * img->uploadHeight;
		}
	}

	return total;
}


/*
===============
R_ImageList_f
===============
*/
void R_ImageList_f( void ) {
	const image_t *image;
	int i, estTotalSize = 0;
	char *name, buf[MAX_QPATH*2 + 5];

	ri.Printf( PRINT_ALL, "\n -n- --w-- --h-- type  -size- --name-------\n" );

	for ( i = 0; i < tr.numImages; i++ )
	{
		const char *format = "???? ";
		const char *sizeSuffix;
		int estSize;
		int displaySize;

		image = tr.images[ i ];
		estSize = image->uploadHeight * image->uploadWidth;

		switch ( image->internalFormat )
		{
#ifdef USE_VULKAN
			case VK_FORMAT_B8G8R8A8_UNORM:
				format = "BGRA ";
				estSize *= 4;
				break;
			case VK_FORMAT_R8G8B8A8_UNORM:
				format = "RGBA ";
				estSize *= 4;
				break;
			case VK_FORMAT_R8G8B8A8_SRGB:
				format = "sRGBA";
				estSize *= 4;
				break;
			case VK_FORMAT_R8G8B8_UNORM:
				format = "RGB  ";
				estSize *= 3;
				break;
			case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
				format = "RGBA ";
				estSize *= 2;
				break;
			case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
				format = "RGB  ";
				estSize *= 2;
				break;
#else
			case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
			case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
				format = "DXT1 ";
				// 64 bits per 16 pixels, so 4 bits per pixel
				estSize /= 2;
				break;
			case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
				format = "DXT5 ";
				// Each block occupies 16 bytes, including partial edge blocks.
				estSize = ( ( image->uploadWidth + 3 ) / 4 ) *
					( ( image->uploadHeight + 3 ) / 4 ) * 16;
				break;
			case GL_RGB4_S3TC:
				format = "S3TC ";
				// same as DXT1?
				estSize /= 2;
				break;
			case GL_RGBA4:
			case GL_RGBA8:
			case GL_RGBA:
				format = "RGBA ";
				// 4 bytes per pixel
				estSize *= 4;
				break;
			case GL_RGB5:
			case GL_RGB8:
			case GL_RGB:
				format = "RGB  ";
				// 3 bytes per pixel?
				estSize *= 3;
				break;
#endif
		}

		// mipmap adds about 50%
		if (image->flags & IMGFLAG_MIPMAP)
			estSize += estSize / 2;

		sizeSuffix = "b ";
		displaySize = estSize;

		if ( displaySize >= 2048 )
		{
			displaySize = ( displaySize + 1023 ) / 1024;
			sizeSuffix = "kb";
		}

		if ( displaySize >= 2048 )
		{
			displaySize = ( displaySize + 1023 ) / 1024;
			sizeSuffix = "Mb";
		}

		if ( displaySize >= 2048 )
		{
			displaySize = ( displaySize + 1023 ) / 1024;
			sizeSuffix = "Gb";
		}

		if ( Q_stricmp( image->imgName, image->imgName2 ) == 0 ) {
			name = image->imgName;
		} else {
			Com_sprintf( buf, sizeof( buf ), "%s => " S_COLOR_YELLOW "%s",
				image->imgName, image->imgName2 );
			name = buf;
		}

		ri.Printf( PRINT_ALL, " %3i %5i %5i %s %4i%s %s\n", i, image->uploadWidth, image->uploadHeight, format, displaySize, sizeSuffix, name );
		estTotalSize += estSize;
	}

	ri.Printf( PRINT_ALL, " -----------------------\n" );
	ri.Printf( PRINT_ALL, " approx %i kbytes\n", (estTotalSize + 1023) / 1024 );
	ri.Printf( PRINT_ALL, " %i total images\n\n", tr.numImages );
}

//=======================================================================

/*
================
ResampleTexture

Used to resample images in a more general than quartering fashion.

This will only be filtered properly if the resampled size
is greater than half the original size.

If a larger shrinking is needed, use the mipmap function 
before or after.
================
*/
static int R_ResampleDispatchAdapter(
	uint32_t rowCount,
	uint32_t rowGrain,
	trResampleRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	(void)dispatchUser;
	if ( !ri.Jobs_RunRangeSync ) {
		return -1;
	}
	return ri.Jobs_RunRangeSync( rowCount, rowGrain, REF_JOB_PRIORITY_LOAD,
		callback, context );
}

void R_ResampleStats_f( void ) {
	char summary[1024];

	if ( ri.Cmd_Argc && ri.Cmd_Argv && ri.Cmd_Argc() >= 2 ) {
		const char *arg = ri.Cmd_Argv( 1 );
		if ( !Q_stricmp( arg, "reset" ) ) {
			R_ResampleStatsReset( &s_resampleStats );
			ri.Printf( PRINT_ALL, "ResampleTexture stats reset.\n" );
			return;
		}
		if ( !Q_stricmp( arg, "json" ) ) {
			R_ResampleStatsFormatJson( &s_resampleStats, tr.numImages, "vk",
				summary, sizeof( summary ) );
			ri.Printf( PRINT_ALL, "%s\n", summary );
			return;
		}
	}

	R_ResampleStatsFormatText( &s_resampleStats, tr.numImages, "vk",
		summary, sizeof( summary ) );
	ri.Printf( PRINT_ALL, "%s\n", summary );
}

void R_ResampleStatsLogRegistration( void ) {
	char summary[1024];

	if ( !r_resampleLog || r_resampleLog->integer < 1 ) {
		return;
	}
	R_ResampleStatsFormatText( &s_resampleStats, tr.numImages, "vk",
		summary, sizeof( summary ) );
	ri.Printf( PRINT_ALL, "%s\n", summary );
}

static void ResampleTexture( unsigned *in, int inwidth, int inheight, unsigned *out,
							int outwidth, int outheight ) {
	trResampleDesc_t desc;
	trResampleOptions_t opts;
	trResampleStatus_t status;
	int usedParallel = 0;
	int usedFallback = 0;
	uint32_t chosenGrain = 0;
	int64_t t0 = 0;
	uint64_t elapsedUs = 0;
	qboolean trackTime = ( ri.Microseconds != NULL ) ? qtrue : qfalse;

	Com_Memset( &desc, 0, sizeof( desc ) );
	desc.in = (const unsigned char *)in;
	desc.inWidth = inwidth;
	desc.inHeight = inheight;
	desc.out = (unsigned char *)out;
	desc.outWidth = outwidth;
	desc.outHeight = outheight;
	desc.maxOutWidth = MAX_TEXTURE_SIZE;

	Com_Memset( &opts, 0, sizeof( opts ) );
	if ( r_jobResample && r_jobResample->integer != 0 &&
		ri.Jobs_RunRangeSync && ri.Jobs_WorkerCount && ri.Jobs_WorkerCount() > 0u ) {
		int minPixels = r_jobResampleMinPixels
			? r_jobResampleMinPixels->integer
			: (int)TR_RESAMPLE_DEFAULT_MIN_PARALLEL_PIXELS;
		int grain = r_jobResampleGrain ? r_jobResampleGrain->integer : 0;
		opts.allowParallel = 1;
		opts.minParallelPixels = minPixels > 0 ? (uint64_t)minPixels : 0u;
		opts.rowGrain = grain > 0 ? (uint32_t)grain : 0u;
		opts.dispatchRange = R_ResampleDispatchAdapter;
	}
	opts.outUsedParallel = &usedParallel;
	opts.outUsedFallback = &usedFallback;
	opts.outChosenGrain = &chosenGrain;

	if ( trackTime ) {
		t0 = ri.Microseconds();
	}

	status = R_ResampleTextureExecute( &desc, &opts );
	if ( status == TR_RESAMPLE_ERR_MAX_WIDTH ) {
		ri.Error( ERR_DROP, "ResampleTexture: max width" );
	} else if ( status != TR_RESAMPLE_OK ) {
		ri.Error( ERR_DROP, "ResampleTexture: %s", R_ResampleTextureStatusString( status ) );
	}

	if ( trackTime ) {
		int64_t dt = ri.Microseconds() - t0;
		elapsedUs = dt > 0 ? (uint64_t)dt : 0u;
	}

	R_ResampleStatsRecord( &s_resampleStats, inwidth, inheight, outwidth, outheight,
		usedParallel, usedFallback, elapsedUs );

	if ( r_resampleLog && r_resampleLog->integer >= 2 && ri.Printf ) {
		ri.Printf( PRINT_ALL,
			"ResampleTexture: %dx%d -> %dx%d (%s, grain=%u, fallback=%d, %llu us)\n",
			inwidth, inheight, outwidth, outheight,
			usedParallel ? "parallel" : "serial",
			(unsigned)chosenGrain, usedFallback,
			(unsigned long long)elapsedUs );
	}
}


/*
================
R_LightScaleTexture

Scale up the pixel values in a texture to increase the
lighting range
================
*/
static void R_LightScaleTexture( byte *in, int inwidth, int inheight, qboolean only_gamma )
{
	if ( in == NULL )
		return;
	int		i, c;
	byte	*p;

	(void)only_gamma;

#ifdef USE_VULKAN
	if ( glConfig.deviceSupportsGamma || vk.fboActive )
#else
	if ( glConfig.deviceSupportsGamma )
#endif
		return;

	p = (byte *)in;
	c = inwidth * inheight;

	for ( i = 0; i < c; i++, p += 4 )
	{
		p[0] = s_gammatable[p[0]];
		p[1] = s_gammatable[p[1]];
		p[2] = s_gammatable[p[2]];
	}
}


/*
================
R_MipMap2

Operates in place, quartering the size of the texture
Proper linear filter
================
*/
static void R_MipMap2( unsigned * const out, unsigned * const in, int inWidth, int inHeight ) {
	int			i, j, k;
	byte		*outpix;
	int			inWidthMask, inHeightMask;
	int			total;
	int			outWidth, outHeight;
	unsigned	*temp;

	// A rectangular mip continues along its longer axis after the other
	// reaches one texel. The wrapped filter still applies on both axes.
	outWidth = MAX( 1, inWidth >> 1 );
	outHeight = MAX( 1, inHeight >> 1 );

	if ( out == in )
		temp = ri.Hunk_AllocateTempMemory( outWidth * outHeight * 4 );
	else
		temp = out;

	inWidthMask = inWidth - 1;
	inHeightMask = inHeight - 1;

	for ( i = 0 ; i < outHeight ; i++ ) {
		for ( j = 0 ; j < outWidth ; j++ ) {
			outpix = (byte *) ( temp + i * outWidth + j );
			for ( k = 0 ; k < 4 ; k++ ) {
				total = 
					1 * ((byte *)&in[ ((i*2-1)&inHeightMask)*inWidth + ((j*2-1)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2-1)&inHeightMask)*inWidth + ((j*2)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2-1)&inHeightMask)*inWidth + ((j*2+1)&inWidthMask) ])[k] +
					1 * ((byte *)&in[ ((i*2-1)&inHeightMask)*inWidth + ((j*2+2)&inWidthMask) ])[k] +

					2 * ((byte *)&in[ ((i*2)&inHeightMask)*inWidth + ((j*2-1)&inWidthMask) ])[k] +
					4 * ((byte *)&in[ ((i*2)&inHeightMask)*inWidth + ((j*2)&inWidthMask) ])[k] +
					4 * ((byte *)&in[ ((i*2)&inHeightMask)*inWidth + ((j*2+1)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2)&inHeightMask)*inWidth + ((j*2+2)&inWidthMask) ])[k] +

					2 * ((byte *)&in[ ((i*2+1)&inHeightMask)*inWidth + ((j*2-1)&inWidthMask) ])[k] +
					4 * ((byte *)&in[ ((i*2+1)&inHeightMask)*inWidth + ((j*2)&inWidthMask) ])[k] +
					4 * ((byte *)&in[ ((i*2+1)&inHeightMask)*inWidth + ((j*2+1)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2+1)&inHeightMask)*inWidth + ((j*2+2)&inWidthMask) ])[k] +

					1 * ((byte *)&in[ ((i*2+2)&inHeightMask)*inWidth + ((j*2-1)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2+2)&inHeightMask)*inWidth + ((j*2)&inWidthMask) ])[k] +
					2 * ((byte *)&in[ ((i*2+2)&inHeightMask)*inWidth + ((j*2+1)&inWidthMask) ])[k] +
					1 * ((byte *)&in[ ((i*2+2)&inHeightMask)*inWidth + ((j*2+2)&inWidthMask) ])[k];
				outpix[k] = total / 36;
			}
		}
	}

	if ( out == in ) {
		Com_Memcpy( out, temp, outWidth * outHeight * 4 );
		ri.Hunk_FreeTempMemory( temp );
	}
}


/*
================
R_MipMap

Operates in place, quartering the size of the texture
================
*/
static void R_MipMap( byte *out, byte *in, int width, int height ) {
	int		i, j;
	int		row;

	if ( in == NULL )
		return;

	if ( !r_simpleMipMaps->integer ) {
		R_MipMap2( (unsigned *)out, (unsigned *)in, width, height );
		return;
	}

	if ( width == 1 && height == 1 ) {
		return;
	}

	row = width * 4;
	width >>= 1;
	height >>= 1;

	if ( width == 0 || height == 0 ) {
		width += height;	// get largest
		for (i=0 ; i<width ; i++, out+=4, in+=8 ) {
			out[0] = ( in[0] + in[4] )>>1;
			out[1] = ( in[1] + in[5] )>>1;
			out[2] = ( in[2] + in[6] )>>1;
			out[3] = ( in[3] + in[7] )>>1;
		}
		return;
	}

	for (i=0 ; i<height ; i++, in+=row) {
		for (j=0 ; j<width ; j++, out+=4, in+=8) {
			out[0] = (in[0] + in[4] + in[row+0] + in[row+4])>>2;
			out[1] = (in[1] + in[5] + in[row+1] + in[row+5])>>2;
			out[2] = (in[2] + in[6] + in[row+2] + in[row+6])>>2;
			out[3] = (in[3] + in[7] + in[row+3] + in[row+7])>>2;
		}
	}
}


/*
==================
R_BlendOverTexture

Apply a color blend over a set of pixels
==================
*/
static void R_BlendOverTexture( byte *data, int pixelCount, int mipLevel ) {

	static const byte blendColors[][4] = {
		{255,0,0,128},
		{255,255,0,128},
		{0,255,0,128},
		{0,255,255,128},
		{0,0,255,128},
		{255,0,255,128}
	};

	const byte *blend;
	int		i;
	int		inverseAlpha;
	int		premult[3];

	if ( data == NULL )
		return;

	if ( mipLevel <= 0 )
		return;

	blend = blendColors[ ( mipLevel - 1 ) % ARRAY_LEN( blendColors ) ];

	inverseAlpha = 255 - blend[3];
	premult[0] = blend[0] * blend[3];
	premult[1] = blend[1] * blend[3];
	premult[2] = blend[2] * blend[3];

	for ( i = 0 ; i < pixelCount ; i++, data+=4 ) {
		data[0] = ( data[0] * inverseAlpha + premult[0] ) >> 9;
		data[1] = ( data[1] * inverseAlpha + premult[1] ) >> 9;
		data[2] = ( data[2] * inverseAlpha + premult[2] ) >> 9;
	}
}


static qboolean RawImage_HasAlpha( const byte *scan, const int numPixels )
{
	int i;

	if ( !scan )
		return qtrue;

	for ( i = 0; i < numPixels; i++ )
	{
		if ( scan[i*4 + 3] != 255 )
		{
			return qtrue;
		}
	}

	return qfalse;
}

static imageColorSpace_t R_ImageColorSpaceForFlags( const char *name, imgFlags_t flags )
{
	if ( flags & IMGFLAG_COLORSPACE_DATA ) {
		return IMAGE_COLORSPACE_DATA;
	}
	if ( flags & IMGFLAG_COLORSPACE_LINEAR ) {
		return IMAGE_COLORSPACE_LINEAR;
	}
	if ( flags & IMGFLAG_COLORSPACE_SRGB ) {
		return IMAGE_COLORSPACE_SRGB;
	}
	if ( flags & IMGFLAG_LIGHTMAP ) {
		return IMAGE_COLORSPACE_LINEAR;
	}
	if ( name ) {
		if ( !Q_stricmpn( name, "*dlight", 7 ) ||
			!Q_stricmpn( name, "*identityLight", 14 ) ) {
			return IMAGE_COLORSPACE_LINEAR;
		}
		if ( !Q_stricmpn( name, "*fog", 4 ) ||
			!Q_stricmpn( name, "*white", 6 ) ||
			!Q_stricmpn( name, "*black", 6 ) ) {
			return IMAGE_COLORSPACE_DATA;
		}
	}
	return IMAGE_COLORSPACE_SRGB;
}

static qboolean R_ImageWantsSrgbDecode( imageColorSpace_t colorSpace )
{
#ifdef USE_VULKAN
	return ( colorSpace == IMAGE_COLORSPACE_SRGB &&
		r_srgbTextures && r_srgbTextures->integer &&
		vk_scene_linear_enabled() ) ? qtrue : qfalse;
#else
	(void)colorSpace;
	return qfalse;
#endif
}

#ifdef USE_VULKAN

typedef struct {
	byte *buffer;
	int buffer_size;
	int mip_levels;
	int base_level_width;
	int base_level_height;
} Image_Upload_Data;

static void generate_image_upload_data( image_t *image, byte *data, Image_Upload_Data *upload_data ) {
	
	qboolean mipmap = (image->flags & IMGFLAG_MIPMAP) ? qtrue : qfalse;
	qboolean picmip = (image->flags & IMGFLAG_PICMIP) ? qtrue : qfalse;
	byte* resampled_buffer = NULL;
	int scaled_width, scaled_height;
	int width = image->width;
	int height = image->height;
	unsigned* scaled_buffer;
	int mip_level_size;
	int miplevel;

	Com_Memset( upload_data, 0, sizeof( *upload_data ) );

	if ( image->flags & IMGFLAG_NOSCALE ) {
		//
		// keep original dimensions
		//
		scaled_width = width;
		scaled_height = height;
	} else {
		//
		// convert to exact power of 2 sizes
		//
		for (scaled_width = 1 ; scaled_width < width ; scaled_width<<=1)
			;
		for (scaled_height = 1 ; scaled_height < height ; scaled_height<<=1)
			;

		if ( r_roundImagesDown->integer && scaled_width > width )
			scaled_width >>= 1;
		if ( r_roundImagesDown->integer && scaled_height > height )
			scaled_height >>= 1;
	}

	//
	// clamp to the current upper OpenGL limit
	// scale both axis down equally so we don't have to
	// deal with a half mip resampling
	//
	while ( scaled_width > glConfig.maxTextureSize
		|| scaled_height > glConfig.maxTextureSize ) {
		scaled_width = MAX( 1, scaled_width >> 1 );
		scaled_height = MAX( 1, scaled_height >> 1 );
	}

	{
		int base_w = scaled_width;
		int base_h = scaled_height;
		int buffer_capacity;

		if ( picmip && ( tr.mapLoading || r_nomip->integer == 0 ) ) {
			base_w >>= R_ImagePicMipLevel( image->flags );
			base_h >>= R_ImagePicMipLevel( image->flags );
		}
		if ( base_w < 1 ) {
			base_w = 1;
		}
		if ( base_h < 1 ) {
			base_h = 1;
		}

		buffer_capacity = base_w * base_h * 4;
		if ( mipmap ) {
			int mw = base_w;
			int mh = base_h;
			while ( mw > 1 || mh > 1 ) {
				mw = MAX( 1, mw >> 1 );
				mh = MAX( 1, mh >> 1 );
				buffer_capacity += mw * mh * 4;
			}
		}
		if ( data == NULL ) {
			int src_bytes = scaled_width * scaled_height * 4;
			if ( buffer_capacity < src_bytes ) {
				buffer_capacity = src_bytes;
			}
		}

		upload_data->buffer = (byte*) ri.Hunk_AllocateTempMemory( buffer_capacity );
		if ( data == NULL ) {
			Com_Memset( upload_data->buffer, 0, buffer_capacity );
		}
	}

	if ( ( scaled_width != width || scaled_height != height ) && data ) {
		resampled_buffer = (byte*) ri.Hunk_AllocateTempMemory( scaled_width * scaled_height * 4 );
		ResampleTexture ((unsigned*)data, width, height, (unsigned*)resampled_buffer, scaled_width, scaled_height);
		data = resampled_buffer;
	}

	width = scaled_width;
	height = scaled_height;

	if ( data == NULL ) {
		data = upload_data->buffer;
	} else {
		if ( image->flags & IMGFLAG_COLORSHIFT ) {
			byte *p = data;
			int i, n = width * height;
			for ( i = 0; i < n; i++, p+=4 ) {
				R_ColorShiftLightingBytes( p, p, qfalse );
			}
		}
	}

	//
	// perform optional picmip operation
	//
	if ( picmip && ( tr.mapLoading || r_nomip->integer == 0 ) ) {
		scaled_width >>= R_ImagePicMipLevel( image->flags );
		scaled_height >>= R_ImagePicMipLevel( image->flags );
		//x >>= R_ImagePicMipLevel( image->flags );
		//y >>= R_ImagePicMipLevel( image->flags );
	}

	//
	// clamp to minimum size
	//
	if (scaled_width < 1) {
		scaled_width = 1;
	}
	if (scaled_height < 1) {
		scaled_height = 1;
	}

	upload_data->base_level_width = scaled_width;
	upload_data->base_level_height = scaled_height;

	if ( scaled_width == width && scaled_height == height && !mipmap ) {
		upload_data->mip_levels = 1;
		upload_data->buffer_size = scaled_width * scaled_height * 4;

		if ( data != NULL ) {
			Com_Memcpy( upload_data->buffer, data, upload_data->buffer_size );
		}

		if ( resampled_buffer != NULL ) {
			ri.Hunk_FreeTempMemory( resampled_buffer );
		}

		return;	//return upload_data;
	}

	// Use the normal mip-mapping to go down from [width, height] to [scaled_width, scaled_height] dimensions.
	while (width > scaled_width || height > scaled_height) {
		R_MipMap(data, data, width, height);

		width >>= 1;
		if (width < 1) width = 1;

		height >>= 1;
		if (height < 1) height = 1; 
	}

	// At this point width == scaled_width and height == scaled_height.

	scaled_buffer = (unsigned int*) ri.Hunk_AllocateTempMemory( sizeof( unsigned ) * scaled_width * scaled_height );
	Com_Memcpy(scaled_buffer, data, scaled_width * scaled_height * 4);

	if ( !(image->flags & IMGFLAG_NOLIGHTSCALE ) ) {
		R_LightScaleTexture( (byte*)scaled_buffer, scaled_width, scaled_height, !mipmap );
	}

	miplevel = 0;
	mip_level_size = scaled_width * scaled_height * 4;

	Com_Memcpy(upload_data->buffer, scaled_buffer, mip_level_size);
	upload_data->buffer_size = mip_level_size;
	
	if ( mipmap ) {
		while (scaled_width > 1 || scaled_height > 1) {
			R_MipMap((byte *)scaled_buffer, (byte *)scaled_buffer, scaled_width, scaled_height);

			scaled_width >>= 1;
			if (scaled_width < 1) scaled_width = 1;

			scaled_height >>= 1;
			if (scaled_height < 1) scaled_height = 1;

			miplevel++;
			mip_level_size = scaled_width * scaled_height * 4;

			if ( r_colorMipLevels->integer ) {
				R_BlendOverTexture( (byte *)scaled_buffer, scaled_width * scaled_height, miplevel );
			}

			Com_Memcpy(&upload_data->buffer[upload_data->buffer_size], scaled_buffer, mip_level_size);
			upload_data->buffer_size += mip_level_size;
		}
	}

	upload_data->mip_levels = miplevel + 1;

	ri.Hunk_FreeTempMemory( scaled_buffer );

	if ( resampled_buffer != NULL )
		ri.Hunk_FreeTempMemory( resampled_buffer );
}


static void upload_vk_image( image_t *image, byte *pic ) {

	Image_Upload_Data upload_data;
	int w, h;
	int textureBits = r_texturebits->integer;

	if ( image->flags & IMGFLAG_LIGHTMAP ) {
		/* Lightmaps are opaque, including allocation-only atlas uploads.
		 * EF's explicit positive lightmap precision overrides texture bits.
		 */
		if ( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ) {
			if ( r_texturebitslm->integer > 0 ) textureBits = r_texturebitslm->integer;
			if ( textureBits != 16 ) textureBits = 0;
		} else {
			textureBits = 0;
		}
	}

	generate_image_upload_data( image, pic, &upload_data );

	w = upload_data.base_level_width;
	h = upload_data.base_level_height;

	if ( image->srgbDecode ) {
		image->internalFormat = VK_FORMAT_R8G8B8A8_SRGB;
	} else if ( textureBits > 16 || textureBits == 0 ) {
		image->internalFormat = VK_FORMAT_R8G8B8A8_UNORM;
		//image->internalFormat = VK_FORMAT_B8G8R8A8_UNORM;
	} else {
		qboolean has_alpha = !( image->flags & IMGFLAG_LIGHTMAP ) && RawImage_HasAlpha( upload_data.buffer, w * h );
		image->internalFormat = has_alpha ? VK_FORMAT_B4G4R4A4_UNORM_PACK16 : VK_FORMAT_A1R5G5B5_UNORM_PACK16;
	}

	image->uploadWidth = w;
	image->uploadHeight = h;

	vk_create_image( image, w, h, upload_data.mip_levels );
	vk_upload_image_data( image, 0, 0, w, h, upload_data.mip_levels, upload_data.buffer, upload_data.buffer_size, qfalse );

	ri.Hunk_FreeTempMemory( upload_data.buffer );
}

#else // !USE_VULKAN

static GLint RawImage_GetInternalFormat( const byte *scan, int numPixels, qboolean lightMap, qboolean allowCompression )
{
	GLint internalFormat;

	if ( lightMap ) {
		if ( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ) {
			const int bits = r_texturebitslm->integer > 0 ? r_texturebitslm->integer : r_texturebits->integer;
			/* Native SP/HM choose compression before lightmap precision.
			 * Explicit per-image opt-outs remain authoritative.
			 */
			if ( allowCompression && r_ext_compress_lightmaps->integer ) {
				if ( glConfig.textureCompression == TC_S3TC_ARB )
					return GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
				if ( glConfig.textureCompression == TC_S3TC )
					return GL_RGB4_S3TC;
			}
			if ( bits == 16 ) return GL_RGB5;
			if ( bits == 32 ) return GL_RGB8;
		}
		return GL_RGB;
	}

	if ( RawImage_HasAlpha( scan, numPixels ) )
	{
		/* Elite Force SP/HM compress alpha images with DXT5. The legacy
		 * S3 extension alone cannot provide this format; retain the ordinary
		 * RGBA path for it and for other profiles or material opt-outs.
		 */
		if ( allowCompression && glConfig.textureCompression == TC_S3TC_ARB &&
			( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ) )
		{
			internalFormat = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
		}
		else if ( r_texturebits->integer == 16 )
		{
			internalFormat = GL_RGBA4;
		}
		else if ( r_texturebits->integer == 32 )
		{
			internalFormat = GL_RGBA8;
		}
		else
		{
			internalFormat = GL_RGBA;
		}
	}
	else
	{
		if ( allowCompression && glConfig.textureCompression == TC_S3TC_ARB )
		{
			internalFormat = GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
		}
		else if ( allowCompression && glConfig.textureCompression == TC_S3TC )
		{
			internalFormat = GL_RGB4_S3TC;
		}
		else if ( r_texturebits->integer == 16 )
		{
			internalFormat = GL_RGB5;
		}
		else if ( r_texturebits->integer == 32 )
		{
			internalFormat = GL_RGB8;
		}
		else
		{
			internalFormat = GL_RGB;
		}
	}

	return internalFormat;
}


static void LoadTexture( int miplevel, int x, int y, int width, int height, const byte *data, qboolean subImage, image_t *image )
{
	if ( subImage )
		qglTexSubImage2D( GL_TEXTURE_2D, miplevel, x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, data );
	else
		qglTexImage2D( GL_TEXTURE_2D, miplevel, image->internalFormat, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data );
}


/*
===============
Upload32
===============
*/
static void Upload32( byte *data, int x, int y, int width, int height, image_t *image, qboolean subImage )
{
	qboolean allowCompression = !(image->flags & IMGFLAG_NO_COMPRESSION);
	qboolean lightMap = image->flags & IMGFLAG_LIGHTMAP;
	qboolean mipmap = image->flags & IMGFLAG_MIPMAP;
	qboolean picmip = image->flags & IMGFLAG_PICMIP;
	byte		*resampledBuffer = NULL;
	int			scaled_width, scaled_height;

	if ( image->flags & IMGFLAG_NOSCALE ) {
		//
		// keep original dimensions
		//
		scaled_width = width;
		scaled_height = height;
	} else {
		//
		// convert to exact power of 2 sizes
		//
		for (scaled_width = 1 ; scaled_width < width ; scaled_width<<=1)
			;
		for (scaled_height = 1 ; scaled_height < height ; scaled_height<<=1)
			;

		if ( r_roundImagesDown->integer && scaled_width > width )
			scaled_width >>= 1;
		if ( r_roundImagesDown->integer && scaled_height > height )
			scaled_height >>= 1;
	}

	//
	// clamp to the current texture size limit
	// scale both axis down equally so we don't have to
	// deal with a half mip resampling
	//
	while ( scaled_width > glConfig.maxTextureSize
		|| scaled_height > glConfig.maxTextureSize ) {
		scaled_width = MAX( 1, scaled_width >> 1 );
		scaled_height = MAX( 1, scaled_height >> 1 );
		x >>= 1;
		y >>= 1;
	}

	if ( scaled_width != width || scaled_height != height ) {
		if ( data ) {
			resampledBuffer = ri.Hunk_AllocateTempMemory( scaled_width * scaled_height * 4 );
			ResampleTexture( (unsigned*)data, width, height, (unsigned*)resampledBuffer, scaled_width, scaled_height );
			data = resampledBuffer;
		}
		width = scaled_width;
		height = scaled_height;
	}

	if ( image->flags & IMGFLAG_COLORSHIFT ) {
		byte *p = data;
		int i, n = width * height;
		for ( i = 0; i < n; i++, p+=4 ) {
			R_ColorShiftLightingBytes( p, p, qfalse );
		}
	}

	//
	// perform optional picmip operation
	//
	if ( picmip && ( tr.mapLoading || r_nomip->integer == 0 ) ) {
		scaled_width >>= R_ImagePicMipLevel( image->flags );
		scaled_height >>= R_ImagePicMipLevel( image->flags );
		x >>= R_ImagePicMipLevel( image->flags );
		y >>= R_ImagePicMipLevel( image->flags );
	}

	//
	// clamp to minimum size
	//
	if (scaled_width < 1) {
		scaled_width = 1;
	}
	if (scaled_height < 1) {
		scaled_height = 1;
	}

	if ( !subImage ) {
		// verify if the alpha channel is being used or not
		if ( image->internalFormat == 0 ) {
			image->internalFormat = RawImage_GetInternalFormat( data, width*height, lightMap, allowCompression );
		}
		image->uploadWidth = scaled_width;
		image->uploadHeight = scaled_height;
	}

	// copy or resample data as appropriate for first MIP level
	if ( ( scaled_width == width ) && ( scaled_height == height ) )
	{
		if ( !mipmap )
		{
			LoadTexture( 0, x, y, scaled_width, scaled_height, data, subImage, image );
			goto done;
		}
	}
	else
	{
		// use the normal mip-mapping function to go down from here
		while ( width > scaled_width || height > scaled_height ) {
			R_MipMap( data, data, width, height );
			width = MAX( 1, width >> 1 );
			height = MAX( 1, height >> 1 );
		}
	}

	if ( !(image->flags & IMGFLAG_NOLIGHTSCALE) )
		R_LightScaleTexture( data, scaled_width, scaled_height, !mipmap );

	LoadTexture( 0, x, y, scaled_width, scaled_height, data, subImage, image );

	if ( mipmap )
	{
		int	miplevel = 0;
		while (scaled_width > 1 || scaled_height > 1)
		{
			R_MipMap( data, data, scaled_width, scaled_height );
			scaled_width = MAX( 1, scaled_width >> 1 );
			scaled_height = MAX( 1, scaled_height >> 1 );
			x >>= 1;
			y >>= 1;
			miplevel++;

			if ( r_colorMipLevels->integer ) {
				R_BlendOverTexture( data, scaled_width * scaled_height, miplevel );
			}

			LoadTexture( miplevel, x, y, scaled_width, scaled_height, data, subImage, image );
		}
	}
done:
	if ( resampledBuffer != NULL )
		ri.Hunk_FreeTempMemory( resampledBuffer );

	GL_CheckErrors();
}


/*
================
R_UploadSubImage
================
*/
void R_UploadSubImage( byte *data, int x, int y, int width, int height, image_t *image )
{
	if ( image )
	{
		GL_Bind( image );
		Upload32( data, x, y, width, height, image, qtrue ); // subImage = qtrue
	}
}
#endif // !USE_VULKAN


/*
================
R_CreateImage

This is the only way any image_t are created
Picture data may be modified in-place during mipmap processing
================
*/
image_t *R_CreateImage( const char *name, const char *name2, byte *pic, int width, int height, imgFlags_t flags ) {
	image_t		*image;
	long		hash;
#ifndef USE_VULKAN
	GLint		glWrapClampMode;
	GLuint		currTexture;
	int			currTMU;
#endif
	int			namelen, namelen2;
	const char	*slash;

	namelen = (int)strlen( name ) + 1;
	if ( namelen > MAX_QPATH ) {
		ri.Error( ERR_DROP, "R_CreateImage: \"%s\" is too long", name );
	}

	if ( name2 && Q_stricmp( name, name2 ) != 0 ) {
		// leave only file name
		name2 = ( slash = strrchr( name2, '/' ) ) != NULL ? slash + 1 : name2;
		namelen2 = (int)strlen( name2 ) + 1;
	} else {
		namelen2 = 0;
	}

	if ( tr.numImages == MAX_DRAWIMAGES ) {
		ri.Error( ERR_DROP, "R_CreateImage: MAX_DRAWIMAGES hit" );
	}

	image = ri.Hunk_Alloc( sizeof( *image ) + namelen + namelen2, h_low );
	image->imgName = (char *)( image + 1 );
	strcpy( image->imgName, name );
	if ( namelen2 ) {
		image->imgName2 = image->imgName + namelen;
		strcpy( image->imgName2, name2 );
	} else {
		image->imgName2 = image->imgName; 
	}

	hash = generateHashValue( name );
	image->next = hashTable[ hash ];
	hashTable[ hash ] = image;

	image->index = tr.numImages;
	tr.images[ tr.numImages++ ] = image;

	image->flags = flags;
	image->width = width;
	image->height = height;
	image->colorSpace = R_ImageColorSpaceForFlags( image->imgName, image->flags );

	if ( namelen > 6 && Q_stristr( image->imgName, "maps/" ) == image->imgName && Q_stristr( image->imgName + 6, "/lm_" ) != NULL ) {
		// external lightmap atlases stored in maps/<mapname>/lm_XXXX textures.
		// These arrive through the regular shader/image path, so they must be
		// forced onto the same contract R_LoadLightmaps() gives BSP lightmaps:
		// bake the overbright/greyscale shift (R_ProcessLightmap() does that for
		// the internal ones), skip the intensity+gamma light scale so it is not
		// applied on top of the diffuse texture's, and keep the authored size.
		// picmip and mipmapping are cleared because a packed atlas has no border
		// padding, so they would blur and bleed neighbouring lightmap tiles.
		image->flags &= ~( IMGFLAG_MIPMAP | IMGFLAG_PICMIP );
		image->flags |= IMGFLAG_NOLIGHTSCALE | IMGFLAG_NO_COMPRESSION | IMGFLAG_NOSCALE |
			IMGFLAG_COLORSHIFT | IMGFLAG_COLORSPACE_LINEAR;
		image->colorSpace = IMAGE_COLORSPACE_LINEAR;
	}
	image->srgbDecode = R_ImageWantsSrgbDecode( image->colorSpace );

#ifdef USE_VULKAN
	if ( flags & IMGFLAG_CLAMPTOBORDER )
		image->wrapClampMode = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
	else if ( flags & IMGFLAG_CLAMPTOEDGE )
		image->wrapClampMode = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	else
		image->wrapClampMode = VK_SAMPLER_ADDRESS_MODE_REPEAT;

	image->handle = VK_NULL_HANDLE;
	image->view = VK_NULL_HANDLE;
	image->descriptor = VK_NULL_HANDLE;

	upload_vk_image( image, pic );
#else
	if ( flags & IMGFLAG_RGB )
		image->internalFormat = GL_RGB;
	else
		image->internalFormat = 0; // autodetect

	if ( flags & IMGFLAG_CLAMPTOBORDER )
		glWrapClampMode = GL_CLAMP_TO_BORDER;
	else if ( flags & IMGFLAG_CLAMPTOEDGE )
		glWrapClampMode = gl_clamp_mode;
	else
		glWrapClampMode = GL_REPEAT;

	// save current state
	currTMU = glState.currenttmu;
	currTexture = glState.currenttextures[ glState.currenttmu ];

	qglGenTextures( 1, &image->texnum );

	// lightmaps are always allocated on TMU 1
	if ( qglActiveTextureARB && (flags & IMGFLAG_LIGHTMAP) ) {
		image->TMU = 1;
	} else {
		image->TMU = 0;
	}

	if ( qglActiveTextureARB ) {
		GL_SelectTexture( image->TMU );
	}

	GL_Bind( image );
	Upload32( pic, 0, 0, image->width, image->height, image, qfalse ); // subImage = qfalse

	if ( image->flags & IMGFLAG_MIPMAP )
	{
		if ( textureFilterAnisotropic ) {
			qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, (GLint) maxAnisotropy );
		}

		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter_min );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter_max );
	}
	else
	{
		if ( textureFilterAnisotropic )
			qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1 );

		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	}

	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, glWrapClampMode );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, glWrapClampMode );

	// restore original state
	GL_SelectTexture( currTMU );
	glState.currenttextures[ glState.currenttmu ] = currTexture;
	qglBindTexture( GL_TEXTURE_2D, currTexture );

#endif
	return image;
}

//===================================================================

typedef struct
{
	const char *ext;
	void (*ImageLoader)( const char *, unsigned char **, int *, int * );
} imageExtToLoaderMap_t;

// Note that the ordering indicates the order of preference used
// when there are multiple images of different formats available
static const imageExtToLoaderMap_t imageLoaders[] =
{
	{ "png",  R_LoadPNG },
	{ "tga",  R_LoadTGA },
	{ "jpg",  R_LoadJPG },
	{ "jpeg", R_LoadJPG },
	{ "pcx",  R_LoadPCX },
	{ "bmp",  R_LoadBMP },
	{ "wal",  R_LoadWAL },
	{ "ftx",  R_LoadFTX }
};

static const int numImageLoaders = ARRAY_LEN( imageLoaders );

/* Ritual's FTX is American McGee's Alice's texture format and no other
 * title's: another profile never looks for an .ftx beside a missing image. */
static qboolean R_ImageLoaderEnabled( int i )
{
	return imageLoaders[ i ].ImageLoader != R_LoadFTX || COM_GAME_ID_IS_RITUAL( ri.gameId ) ? qtrue : qfalse;
}

/*
=================
R_LoadImage

Loads any of the supported image types into a canonical
32 bit format.
=================
*/
static const char *R_LoadImageImpl( const char *name, byte **pic, int *width, int *height )
{
	static char localName[ MAX_QPATH ];
	const char *altName, *ext;
	//qboolean orgNameFailed = qfalse;
	int orgLoader = -1;
	int i;

	*pic = NULL;
	*width = 0;
	*height = 0;

	Q_strncpyz( localName, name, sizeof( localName ) );

	ext = COM_GetExtension( localName );

	/* Alice's own loader tries a `.tga` name as FTX first, with the
	 * extension replaced, and only falls back to the named file when no
	 * FTX is there (retail alice.exe 0x00483e80). Its paks carry 5,893 FTX
	 * images and 284 TGA ones, so the order decides which one is drawn. */
	if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) && !Q_stricmp( ext, "tga" ) ) {
		char ftxName[ MAX_QPATH ];

		COM_StripExtension( localName, ftxName, sizeof( ftxName ) );
		Q_strcat( ftxName, sizeof( ftxName ), ".ftx" );
		R_LoadFTX( ftxName, pic, width, height );
		if ( *pic ) {
			Q_strncpyz( localName, ftxName, sizeof( localName ) );
			return localName;
		}
	}
	if ( *ext )
	{
		// Look for the correct loader and use it
		for ( i = 0; i < numImageLoaders; i++ )
		{
			if ( R_ImageLoaderEnabled( i ) && !Q_stricmp( ext, imageLoaders[ i ].ext ) )
			{
				// Load
				imageLoaders[ i ].ImageLoader( localName, pic, width, height );
				break;
			}
		}

		// A loader was found
		if ( i < numImageLoaders )
		{
			if ( *pic == NULL )
			{
				// Loader failed, most likely because the file isn't there;
				// try again without the extension
				//orgNameFailed = qtrue;
				orgLoader = i;
				COM_StripExtension( name, localName, MAX_QPATH );
			}
			else
			{
				// Something loaded
				return localName;
			}
		}
	}

	// Try and find a suitable match using all
	// the image formats supported
	for ( i = 0; i < numImageLoaders; i++ )
	{
		if ( i == orgLoader || !R_ImageLoaderEnabled( i ) )
			continue;

		altName = va( "%s.%s", localName, imageLoaders[ i ].ext );

		// Load
		imageLoaders[ i ].ImageLoader( altName, pic, width, height );

		if ( *pic )
		{
#if 0
			if ( orgNameFailed )
			{
				ri.Printf( PRINT_DEVELOPER, "Image fallback: %s -> %s\n",
						name, altName );
			}
#endif
			Q_strncpyz( localName, altName, sizeof( localName ) );
			break;
		}
	}

	return localName;
}

static const char *R_LoadImage( const char *name, byte **pic, int *width, int *height )
{
#ifdef FNTECH3_RENDERER_PROFILE_H
	comProfileToken_t profDecode;
	const char *resolved;
	R_ProfileBegin( &profDecode, COM_PROF_CAT_LOAD, "load.render.image_decode",
		name ? COM_SkipPath( (char *)name ) : "", 0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
	resolved = R_LoadImageImpl( name, pic, width, height );
	R_ProfileEnd( &profDecode, ( pic && *pic ) ? 1u : 0u,
		( pic && *pic && width && height && *width > 0 && *height > 0 )
			? (uint64_t)( *width ) * (uint64_t)( *height ) * 4u : 0u,
		0, 0, ( pic && *pic ) ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_SKIPPED );
	return resolved;
#else
	return R_LoadImageImpl( name, pic, width, height );
#endif
}

/*
=================
R_LoadImagePixels

Loads an image's pixels, as 32 bit RGBA, without making a texture of them.
The caller frees them with ri.Free.
=================
*/
byte *R_LoadImagePixels( const char *name, int *width, int *height )
{
	byte *pic;

	R_LoadImage( name, &pic, width, height );
	return pic;
}


/*
=================
R_ImageSums

An image's pixels summed for the path tracer's emitters (rt/rt_material.c):
its plain average colour and alpha, and, when weight is given, the average
of each pixel's colour at `scale` times weight() of that colour. All in 0..1.
=================
*/
qboolean R_ImageSums( const char *name, const float scale[3], float ( *weight )( float r, float g, float b ),
	float rgba[4], float weighted[3] )
{
	double sum[4] = { 0.0, 0.0, 0.0, 0.0 };
	double part[3] = { 0.0, 0.0, 0.0 };
	byte *pic;
	const byte *pixel;
	int width, height, pixels, i;

	rgba[0] = rgba[1] = rgba[2] = 0.0f;
	rgba[3] = 1.0f;
	if ( weighted ) {
		weighted[0] = weighted[1] = weighted[2] = 0.0f;
	}
	if ( !name || !name[0] ) {
		return qfalse;
	}
	R_LoadImage( name, &pic, &width, &height );
	if ( !pic || width <= 0 || height <= 0 ) {
		if ( pic ) {
			ri.Free( pic );
		}
		return qfalse;
	}
	pixels = width * height;
	pixel = pic;
	for ( i = 0; i < pixels; i++, pixel += 4 ) {
		sum[0] += pixel[0];
		sum[1] += pixel[1];
		sum[2] += pixel[2];
		sum[3] += pixel[3];
		if ( weighted && weight ) {
			const float r = pixel[0] / 255.0f * scale[0];
			const float g = pixel[1] / 255.0f * scale[1];
			const float b = pixel[2] / 255.0f * scale[2];
			const float w = weight( r, g, b );
			part[0] += r * w;
			part[1] += g * w;
			part[2] += b * w;
		}
	}
	for ( i = 0; i < 4; i++ ) {
		rgba[i] = (float)( sum[i] / ( (double)pixels * 255.0 ) );
	}
	if ( weighted ) {
		for ( i = 0; i < 3; i++ ) {
			weighted[i] = (float)( part[i] / (double)pixels );
		}
	}
	ri.Free( pic );
	return qtrue;
}


qboolean R_ImageAverageColor( const char *name, vec3_t color )
{
	byte *pic;
	const byte *pixel;
	double rgbSum[3];
	double alphaRgbSum[3];
	double alphaSum;
	int width;
	int height;
	int pixels;
	int i;

	VectorClear( color );
	if ( !name || !name[0] ) {
		return qfalse;
	}

	R_LoadImage( name, &pic, &width, &height );
	if ( !pic || width <= 0 || height <= 0 ) {
		if ( pic ) {
			ri.Free( pic );
		}
		return qfalse;
	}

	rgbSum[0] = rgbSum[1] = rgbSum[2] = 0.0;
	alphaRgbSum[0] = alphaRgbSum[1] = alphaRgbSum[2] = 0.0;
	alphaSum = 0.0;
	pixels = width * height;
	pixel = pic;
	for ( i = 0; i < pixels; i++, pixel += 4 ) {
		double alpha;

		alpha = pixel[3] / 255.0;
		rgbSum[0] += pixel[0];
		rgbSum[1] += pixel[1];
		rgbSum[2] += pixel[2];
		alphaRgbSum[0] += pixel[0] * alpha;
		alphaRgbSum[1] += pixel[1] * alpha;
		alphaRgbSum[2] += pixel[2] * alpha;
		alphaSum += alpha;
	}

	if ( alphaSum > 0.001 ) {
		color[0] = (float)( alphaRgbSum[0] / ( alphaSum * 255.0 ) );
		color[1] = (float)( alphaRgbSum[1] / ( alphaSum * 255.0 ) );
		color[2] = (float)( alphaRgbSum[2] / ( alphaSum * 255.0 ) );
	} else {
		color[0] = (float)( rgbSum[0] / ( pixels * 255.0 ) );
		color[1] = (float)( rgbSum[1] / ( pixels * 255.0 ) );
		color[2] = (float)( rgbSum[2] / ( pixels * 255.0 ) );
	}

	color[0] = Com_Clamp( 0.0f, 1.0f, color[0] );
	color[1] = Com_Clamp( 0.0f, 1.0f, color[1] );
	color[2] = Com_Clamp( 0.0f, 1.0f, color[2] );
	ri.Free( pic );
	return qtrue;
}


/*
===============
R_FindImageFile

Finds or loads the given image.
Returns NULL if it fails, not a default image.
==============
*/
image_t	*R_FindImageFile( const char *name, imgFlags_t flags )
{
	image_t	*image;
	const char *localName;
	char	strippedName[ MAX_QPATH ];
	int		width, height;
	byte	*pic;
	int		hash;

	if ( !name ) {
		return NULL;
	}

	hash = generateHashValue( name );

	//
	// see if the image is already loaded
	//
	for ( image = hashTable[ hash ]; image; image = image->next ) {
		if ( !Q_stricmp( name, image->imgName ) ) {
			// the white image can be used with any set of parms, but other mismatches are errors
			if ( strcmp( name, "*white" ) ) {
				if ( image->flags != flags ) {
					ri.Printf( PRINT_DEVELOPER, "WARNING: reused image %s with mixed flags (%i vs %i)\n", name, image->flags, flags );
				}
			}
			return image;
		}
	}

	if ( strrchr( name, '.' ) > name ) {
		// try with stripped extension
		COM_StripExtension( name, strippedName, sizeof( strippedName ) );
		for ( image = hashTable[ hash ]; image; image = image->next ) {
			if ( !Q_stricmp( strippedName, image->imgName ) ) {
				//if ( strcmp( strippedName, "*white" ) ) {
					if ( image->flags != flags ) {
						ri.Printf( PRINT_DEVELOPER, "WARNING: reused image %s with mixed flags (%i vs %i)\n", strippedName, image->flags, flags );
					}
				//}
				return image;
			}
		}
	}

	//
	// load the pic from disk
	//
	localName = R_LoadImage( name, &pic, &width, &height );
	if ( pic == NULL ) {
		return NULL;
	}

	// a data map (a normal map's directions) is not a colour to grey
	if ( tr.mapLoading && r_mapGreyScale->value > 0 && !( flags & IMGFLAG_COLORSPACE_DATA ) ) {
		byte *img;
		int i;
		for ( i = 0, img = pic; i < width * height; i++, img += 4 ) {
			if ( r_mapGreyScale->integer ) {
				byte luma = LUMA( img[0], img[1], img[2] );
				img[0] = luma;
				img[1] = luma;
				img[2] = luma;
			} else {
				float luma = LUMA( img[0], img[1], img[2] );
				img[0] = LERP( img[0], luma, r_mapGreyScale->value );
				img[1] = LERP( img[1], luma, r_mapGreyScale->value );
				img[2] = LERP( img[2], luma, r_mapGreyScale->value );
			}
		}
	}

	image = R_CreateImage( name, localName, pic, width, height, flags );
	ri.Free( pic );
	return image;
}


/*
================
R_CreateDlightImage
================
*/
#define	DLIGHT_SIZE	16
static void R_CreateDlightImage( void ) {
	int		x,y;
	byte	data[DLIGHT_SIZE][DLIGHT_SIZE][4];
	int		b;

	// make a centered inverse-square falloff blob for dynamic lighting
	for (x=0 ; x<DLIGHT_SIZE ; x++) {
		for (y=0 ; y<DLIGHT_SIZE ; y++) {
			float	d;

			d = ( DLIGHT_SIZE/2 - 0.5f - x ) * ( DLIGHT_SIZE/2 - 0.5f - x ) +
				( DLIGHT_SIZE/2 - 0.5f - y ) * ( DLIGHT_SIZE/2 - 0.5f - y );
			b = 4000 / d;
			if (b > 255) {
				b = 255;
			} else if ( b < 75 ) {
				b = 0;
			}
			data[y][x][0] = 
			data[y][x][1] = 
			data[y][x][2] = b;
			data[y][x][3] = 255;
		}
	}
	tr.dlightImage = R_CreateImage( "*dlight", NULL, (byte*)data, DLIGHT_SIZE, DLIGHT_SIZE, IMGFLAG_CLAMPTOEDGE );
}


/*
=================
R_InitFogTable
=================
*/
void R_InitFogTable( void ) {
	int i;

	for ( i = 0; i < FOG_TABLE_SIZE; i++ ) {
		tr.fogTable[i] = powf( (float)i / ( FOG_TABLE_SIZE - 1 ), 0.5f );
	}
}


/* The lookup the fog texture is built from: Ritual's under the Ritual
 * profiles (tr_fog_math.h), else Quake III's. */
static float R_CompatibilityFogFactor( float s, float t ) {
	if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) ) {
		return R_RitualFogFactor( s, t, tr.fogTable, FOG_TABLE_SIZE );
	}
	return R_LegacyFogFactor( s, t, tr.fogTable, FOG_TABLE_SIZE );
}


/*
================
R_FogFactor

Returns a 0.0 to 1.0 fog density value
This follows r_fogMode for transparent shader vertices. The compatibility
fog texture is always generated from the profile's lookup above.
================
*/
float R_FogFactor( float s, float t ) {
	if ( r_fogMode && r_fogMode->integer ) {
		return R_AnalyticFogFactor( s, t );
	}
	return R_CompatibilityFogFactor( s, t );
}


/*
================
R_CreateFogImage
================
*/
#define	FOG_S	256
#define	FOG_T	32
static void R_CreateFogImage( void ) {
	int		x,y;
	byte	*data;
	float	d;

	data = ri.Hunk_AllocateTempMemory( FOG_S * FOG_T * 4 );

	// S is distance, T is depth
	for (x=0 ; x<FOG_S ; x++) {
		for (y=0 ; y<FOG_T ; y++) {
			d = R_CompatibilityFogFactor( ( x + 0.5f ) / FOG_S, ( y + 0.5f ) / FOG_T );

			data[(y*FOG_S+x)*4+0] = 
			data[(y*FOG_S+x)*4+1] = 
			data[(y*FOG_S+x)*4+2] = 255;
			data[(y*FOG_S+x)*4+3] = 255*d;
		}
	}
	tr.fogImage = R_CreateImage( "*fog", NULL, data, FOG_S, FOG_T, IMGFLAG_CLAMPTOEDGE );
	ri.Hunk_FreeTempMemory( data );
}


static int Hex( char c )
{
	if ( c >= '0' && c <= '9' ) {
		return c - '0';
	}
	if ( c >= 'A' && c <= 'F' ) {
		return 10 + c - 'A';
	}
	if ( c >= 'a' && c <= 'f' ) {
		return 10 + c - 'a';
	}

	return -1;
}


/*
==================
R_BuildDefaultImage

Create solid color texture from following input formats (hex):
#rgb
#rrggbb
==================
*/
#define	DEFAULT_SIZE 16
static qboolean R_BuildDefaultImage( const char *format ) {
	byte data[DEFAULT_SIZE][DEFAULT_SIZE][4];
	byte color[4];
	int i, len, hex[6];
	int x, y;

	if ( *format++ != '#' ) {
		return qfalse;
	}

	len = (int)strlen( format );
	if ( len <= 0 || len > 6 ) {
		return qfalse;
	}

	for ( i = 0; i < len; i++ ) {
		hex[i] = Hex( format[i] );
		if ( hex[i] == -1 ) {
			return qfalse;
		}
	}

	switch ( len ) {
		case 3: // #rgb
			color[0] = hex[0] << 4 | hex[0];
			color[1] = hex[1] << 4 | hex[1];
			color[2] = hex[2] << 4 | hex[2];
			color[3] = 255;
			break;
		case 6: // #rrggbb
			color[0] = hex[0] << 4 | hex[1];
			color[1] = hex[2] << 4 | hex[3];
			color[2] = hex[4] << 4 | hex[5];
			color[3] = 255;
			break;
		default: // unsupported format
			return qfalse;
	}

	for ( y = 0; y < DEFAULT_SIZE; y++ ) {
		for ( x = 0; x < DEFAULT_SIZE; x++ ) {
			data[x][y][0] = color[0];
			data[x][y][1] = color[1];
			data[x][y][2] = color[2];
			data[x][y][3] = color[3];
		}
	}

	tr.defaultImage = R_CreateImage( "*default", NULL, (byte *)data, DEFAULT_SIZE, DEFAULT_SIZE, IMGFLAG_MIPMAP );

	return qtrue;
}


/*
==================
R_CreateDefaultImage
==================
*/
static void R_CreateDefaultImage( void ) {
	int		x;
	byte	data[DEFAULT_SIZE][DEFAULT_SIZE][4];

	if ( r_defaultImage->string[0] )
	{
		// build from format
		if ( R_BuildDefaultImage( r_defaultImage->string ) )
			return;
		// load from external file
		tr.defaultImage = R_FindImageFile( r_defaultImage->string, IMGFLAG_MIPMAP | IMGFLAG_PICMIP );
		if ( tr.defaultImage )
			return;
	}

	// the default image will be a box, to allow you to see the mapping coordinates
	Com_Memset( data, 32, sizeof( data ) );
	for ( x = 0 ; x < DEFAULT_SIZE ; x++ ) {
		data[0][x][0] =
		data[0][x][1] =
		data[0][x][2] =
		data[0][x][3] = 255;

		data[x][0][0] =
		data[x][0][1] =
		data[x][0][2] =
		data[x][0][3] = 255;

		data[DEFAULT_SIZE-1][x][0] =
		data[DEFAULT_SIZE-1][x][1] =
		data[DEFAULT_SIZE-1][x][2] =
		data[DEFAULT_SIZE-1][x][3] = 255;

		data[x][DEFAULT_SIZE-1][0] =
		data[x][DEFAULT_SIZE-1][1] =
		data[x][DEFAULT_SIZE-1][2] =
		data[x][DEFAULT_SIZE-1][3] = 255;
	}

	tr.defaultImage = R_CreateImage( "*default", NULL, (byte *)data, DEFAULT_SIZE, DEFAULT_SIZE, IMGFLAG_MIPMAP );
}


/*
==================
R_CreateBuiltinImages
==================
*/
static void R_CreateBuiltinImages( void ) {
	int		x,y;
	byte	data[DEFAULT_SIZE][DEFAULT_SIZE][4];

	R_CreateDefaultImage();

	Com_Memset( data, 0, sizeof( data ) );
	tr.blackImage = R_CreateImage( "*black", NULL, (byte *)data, 8, 8, IMGFLAG_NONE );

	// we use a solid white image instead of disabling texturing
	Com_Memset( data, 255, sizeof( data ) );
	tr.whiteImage = R_CreateImage( "*white", NULL, (byte *)data, 8, 8, IMGFLAG_NONE );

	// with overbright bits active, we need an image which is some fraction of full color,
	// for default lightmaps, etc
	for (x=0 ; x<DEFAULT_SIZE ; x++) {
		for (y=0 ; y<DEFAULT_SIZE ; y++) {
			data[y][x][0] = 
			data[y][x][1] = 
			data[y][x][2] = tr.identityLightByte;
			data[y][x][3] = 255;
		}
	}

	tr.identityLightImage = R_CreateImage( "*identityLight", NULL, (byte *)data, 8, 8, IMGFLAG_NONE );

	//for ( x = 0; x < ARRAY_LEN( tr.scratchImage ); x++ ) {
		// scratchimage is usually used for cinematic drawing
		//tr.scratchImage[x] = R_CreateImage( "*scratch", (byte*)data, DEFAULT_SIZE, DEFAULT_SIZE,
		//	IMGFLAG_PICMIP | IMGFLAG_CLAMPTOEDGE | IMGFLAG_RGB );
	//}

	R_CreateDlightImage();
	R_CreateFogImage();
}


/*
===============
R_SetColorMappings
===============
*/
void R_SetColorMappings( void ) {
	int		i, j;
	float	g;
	int		inf;
	int		shift;
	qboolean applyGamma;

	if ( !tr.inited ) {
		// it may be called from window handling functions where gamma flags is now yet known/set
		return;
	}

	// setup the overbright lighting
	// negative value will force gamma in windowed mode
	tr.overbrightBits = abs( r_overBrightBits->integer );

	// never overbright in windowed mode
#ifdef USE_VULKAN
	if ( !glConfig.isFullscreen && r_overBrightBits->integer >= 0 && !vk.fboActive ) {
#else
	if ( !glConfig.isFullscreen && r_overBrightBits->integer >= 0 ) {
#endif
		tr.overbrightBits = 0;
		applyGamma = qfalse;
	} else {
#ifdef USE_VULKAN
		if ( !glConfig.deviceSupportsGamma && !vk.fboActive ) {
#else
		if ( !glConfig.deviceSupportsGamma ) {
#endif
			tr.overbrightBits = 0; // need hardware gamma for overbright
			applyGamma = qfalse;
		} else {
			applyGamma = qtrue;
		}
	}

	// allow 2 overbright bits in 24 bit, but only 1 in 16 bit
	if ( glConfig.colorBits > 16 ) {
		if ( tr.overbrightBits > 2 ) {
			tr.overbrightBits = 2;
		}
	} else {
		if ( tr.overbrightBits > 1 ) {
			tr.overbrightBits = 1;
		}
	}
	if ( tr.overbrightBits < 0 ) {
		tr.overbrightBits = 0;
	}

	tr.identityLight = 1.0f / ( 1 << tr.overbrightBits );
	tr.identityLightByte = 255 * tr.identityLight;

	if ( r_intensity->value <= 1 ) {
		ri.Cvar_Set( "r_intensity", "1" );
	}

	g = r_gamma->value;

	shift = tr.overbrightBits;

	for ( i = 0; i < ARRAY_LEN( s_gammatable ); i++ ) {
		if ( g == 1.0f ) {
			inf = i;
		} else {
			inf = 255 * powf( i/255.0f, 1.0f / g ) + 0.5f;
		}
		inf <<= shift;
		if (inf < 0) {
			inf = 0;
		}
		if (inf > 255) {
			inf = 255;
		}
		s_gammatable[i] = inf;
	}

	for ( i = 0; i < ARRAY_LEN( s_intensitytable ); i++ ) {
		j = i * r_intensity->value;
		if ( j > 255 ) {
			j = 255;
		}
		s_intensitytable[i] = j;
	}

	if ( gls.deviceSupportsGamma ) {
#ifdef USE_VULKAN
		if ( !vk.fboActive && applyGamma ) {
#else
		if ( applyGamma ) {
#endif
			ri.GLimp_SetGamma( s_gammatable, s_gammatable, s_gammatable );
		} else {
			// Nothing left for the hardware ramp to do: either the shader path
			// owns gamma or the settings resolve to pass-through. Ask for the
			// identity ramp so the platform layer hands the LUT back to the
			// desktop instead of holding the display on a flat curve, which is
			// what makes the image jump between the game and other windows.
			ri.GLimp_SetGamma( s_gammatable_linear, s_gammatable_linear, s_gammatable_linear );
		}
	}
}


/*
===============
R_InitImages
===============
*/
#include "../renderercommon/tr_wolfet_texture_id.h"

void R_InitImages( void ) {

	// initialize linear gamma table before setting color mappings for the first time
	int i;

	for ( i = 0; i < 256; i++ )
		s_gammatable_linear[i] = (unsigned char)i;

	Com_Memset( hashTable, 0, sizeof( hashTable ) );
	R_ResampleStatsReset( &s_resampleStats );

	// build brightness translation tables
	R_SetColorMappings();

	// create default texture and white texture
	R_CreateBuiltinImages();

#ifdef USE_VULKAN
	vk_update_post_process_pipelines();
#endif
}


/*
===============
R_DeleteTextures
===============
*/
void R_DeleteTextures( void ) {
	int i;

	if ( tr.numImages == 0 ) {
		return;
	}

#ifdef USE_VULKAN
	vk_wait_idle();

	for ( i = 0; i < tr.numImages; i++ ) {
		image_t *img = tr.images[ i ];
		vk_destroy_image_resources( &img->handle, &img->view );

		// img->descriptor will be released with pool reset
	}
#else
	for ( i = 0; i < tr.numImages; i++ ) {
		image_t *img = tr.images[ i ];
		qglDeleteTextures( 1, &img->texnum );
	}

	if ( qglActiveTextureARB ) {
		for ( i = glConfig.numTextureUnits - 1; i >= 0; i-- ) {
			qglActiveTextureARB( GL_TEXTURE0_ARB + i );
			qglBindTexture( GL_TEXTURE_2D, 0 );
		}
	} else {
		qglBindTexture( GL_TEXTURE_2D, 0 );
	}
#endif

	Com_Memset( tr.images, 0, sizeof( tr.images ) );
	Com_Memset( tr.scratchImage, 0, sizeof( tr.scratchImage ) );
	tr.numImages = 0;

	Com_Memset( glState.currenttextures, 0, sizeof( glState.currenttextures ) );
}


/*
============================================================================

SKINS

============================================================================
*/

/*
==================
CommaParse

This is unfortunate, but the skin files aren't
compatible with our normal parsing rules.
==================
*/
static char *CommaParse( const char **data_p ) {
	int c, len;
	const char *data;
	static char com_token[ MAX_TOKEN_CHARS ];

	data = *data_p;
	com_token[0] = '\0';

	// make sure incoming data is valid
	if ( !data ) {
		*data_p = NULL;
		return com_token;
	}

	len = 0;

	while ( 1 ) {
		// skip whitespace
		while ( (c = *data) <= ' ' ) {
			if ( c == '\0' ) {
				break;
			}
			data++;
		}

		c = *data;

		// skip double slash comments
		if ( c == '/' && data[1] == '/' )
		{
			data += 2;
			while ( *data && *data != '\n' ) {
				data++;
			}
		}
		// skip /* */ comments
		else if ( c == '/' && data[1] == '*' ) 
		{
			data += 2;
			while ( *data && ( *data != '*' || data[1] != '/' ) ) 
			{
				data++;
			}
			if ( *data ) 
			{
				data += 2;
			}
		}
		else
		{
			break;
		}
	}

	if ( c == '\0' ) {
		return "";
	}

	// handle quoted strings
	if ( c == '\"' )
	{
		data++;
		while (1)
		{
			c = *data;
			if ( c == '\"' || c == '\0' )
			{
				if ( c == '\"' )
					data++;
				com_token[ len ] = '\0';
				*data_p = data;
				return com_token;
			}
			data++;
			if ( len < MAX_TOKEN_CHARS-1 )
			{
				com_token[ len ] = c;
				len++;
			}
		}
	}

	// parse a regular word
	do
	{
		if ( len < MAX_TOKEN_CHARS-1 )
		{
			com_token[ len ] = c;
			len++;
		}
		data++;
		c = *data;
	} while ( c > ' ' && c != ',' );

	com_token[ len ] = '\0';

	*data_p = data;
	return com_token;
}


/*
===============
RE_RegisterSkin
===============
*/
#include "../renderercommon/tr_skin.h"
#include "../renderercommon/tr_model_shader.h"


/*
===============
R_InitSkins
===============
*/
void	R_InitSkins( void ) {
	skin_t		*skin;

	tr.numSkins = 1;

	// make the default skin have all default shaders
	skin = tr.skins[0] = ri.Hunk_Alloc( sizeof( skin_t ), h_low );
	Q_strncpyz( skin->name, "<default skin>", sizeof( skin->name )  );
	skin->numSurfaces = 1;
	skin->surfaces = ri.Hunk_Alloc( sizeof( skinSurface_t ), h_low );
	skin->surfaces[0].shader = tr.defaultShader;
	skin->registered = qtrue;
}


/*
===============
R_GetSkinByHandle
===============
*/
skin_t	*R_GetSkinByHandle( qhandle_t hSkin ) {
	if ( hSkin < 1 || hSkin >= tr.numSkins || !tr.skins[hSkin] || !tr.skins[hSkin]->registered ) {
		return tr.skins[0];
	}
	return tr.skins[ hSkin ];
}


/*
===============
R_SkinList_f
===============
*/
void	R_SkinList_f( void ) {
	int			i, j;
	skin_t		*skin;

	ri.Printf (PRINT_ALL, "------------------\n");

	for ( i = 0 ; i < tr.numSkins ; i++ ) {
		skin = tr.skins[i];

		ri.Printf( PRINT_ALL, "%3i:%s (%d surfaces)\n", i, skin->name, skin->numSurfaces );
		for ( j = 0 ; j < skin->numSurfaces ; j++ ) {
			ri.Printf( PRINT_ALL, "       %s = %s\n", 
				skin->surfaces[j].name, skin->surfaces[j].shader->name );
		}
	}
	ri.Printf (PRINT_ALL, "------------------\n");
}
