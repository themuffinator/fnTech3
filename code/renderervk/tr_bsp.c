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
// tr_map.c

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <stdlib.h>

#include "tr_local.h"
#include "../renderercommon/tr_jka_distance_cull.h"
#include "../renderercommon/tr_patch_bounds.h"
#include "../qcommon/bsp_v43.h"
#include "../qcommon/bsp_fakk.h"
#include "../qcommon/bsp_q3test.h"
#include "../qcommon/bsp_mohaa.h"
#include "../renderercommon/tr_mohaa_world.h"
#include "../qcommon/ql_bsp.h"
#include "../qcommon/bsp_index_checks.h"
#ifdef USE_VULKAN
#include "vk.h"
#endif

/*

Loads and prepares a map file for scene rendering.

A single entry point:

void RE_LoadWorldMap( const char *name );

*/

static	world_t		s_worldData;
/* Published only after this module completes the world load. */
static float s_jkaDistanceCull;
static qboolean s_jkaDistanceCullReady;
static	byte		*fileBase;

static int c_gridVerts;

//===============================================================================

static void R_LoadGlobalFogForWorld( void )
{
	union {
		char *c;
		void *v;
	} buffer;
	char filename[MAX_OSPATH];
	char error[128];
	int expectedSize;
	int loadedSize;

	R_GlobalFogClear( &s_worldData.globalFog );
	if ( !r_globalFog || !r_globalFog->integer ) {
		return;
	}

	/* Query and validate the sidecar size before allocation. A second check
	 * after the read closes the filesystem race without trusting a stale size. */
	Com_sprintf( filename, sizeof( filename ), "maps/%s.fog", s_worldData.baseName );
	expectedSize = ri.FS_ReadFile( filename, NULL );
	if ( expectedSize <= 0 ) {
		return;
	}
	if ( expectedSize > GLOBAL_FOG_SIDECAR_MAX_BYTES ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: global fog sidecar %s is too large (%i bytes, limit %i)\n",
			filename, expectedSize, GLOBAL_FOG_SIDECAR_MAX_BYTES );
		return;
	}

	buffer.v = NULL;
	loadedSize = ri.FS_ReadFile( filename, &buffer.v );
	if ( !buffer.v || loadedSize <= 0 ) {
		if ( buffer.v ) {
			ri.FS_FreeFile( buffer.v );
		}
		return;
	}
	if ( loadedSize != expectedSize ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: global fog sidecar %s changed while loading (%i to %i bytes)\n",
			filename, expectedSize, loadedSize );
		ri.FS_FreeFile( buffer.v );
		return;
	}
	if ( loadedSize > GLOBAL_FOG_SIDECAR_MAX_BYTES ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: global fog sidecar %s is too large (%i bytes, limit %i)\n",
			filename, loadedSize, GLOBAL_FOG_SIDECAR_MAX_BYTES );
		ri.FS_FreeFile( buffer.v );
		return;
	}
	if ( !R_GlobalFogParse( &s_worldData.globalFog, buffer.c, loadedSize,
		error, sizeof( error ) ) ) {
		R_GlobalFogClear( &s_worldData.globalFog );
		ri.Printf( PRINT_WARNING, "WARNING: invalid global fog sidecar %s: %s\n",
			filename, error );
	} else {
		ri.Printf( PRINT_DEVELOPER,
			"Global fog: loaded %s (%s, density %.6f, start %.1f, opacity %.2f, sky %i)\n",
			filename,
			s_worldData.globalFog.mode == GLOBAL_FOG_EXP ? "exp" :
				( s_worldData.globalFog.mode == GLOBAL_FOG_EXP2 ? "exp2" : "linear" ),
			s_worldData.globalFog.density, s_worldData.globalFog.start,
			s_worldData.globalFog.opacity, s_worldData.globalFog.sky );
	}

	ri.FS_FreeFile( buffer.v );
}


static void HSVtoRGB( float h, float s, float v, float rgb[3] )
{
	int i;
	float f;
	float p, q, t;

	h *= 5;

	i = floor( h );
	f = h - i;

	p = v * ( 1 - s );
	q = v * ( 1 - s * f );
	t = v * ( 1 - s * ( 1 - f ) );

	switch ( i )
	{
	case 0:
		rgb[0] = v;
		rgb[1] = t;
		rgb[2] = p;
		break;
	case 1:
		rgb[0] = q;
		rgb[1] = v;
		rgb[2] = p;
		break;
	case 2:
		rgb[0] = p;
		rgb[1] = v;
		rgb[2] = t;
		break;
	case 3:
		rgb[0] = p;
		rgb[1] = q;
		rgb[2] = v;
		break;
	case 4:
		rgb[0] = t;
		rgb[1] = p;
		rgb[2] = v;
		break;
	case 5:
		rgb[0] = v;
		rgb[1] = p;
		rgb[2] = q;
		break;
	}
}


/*
===============
R_ClampDenorm

Clamp fp values that may result in denormalization after further multiplication
===============
*/
float R_ClampDenorm( float v ) {
	if ( fabsf( v ) > 0.0f && fabsf( v ) < 1e-9f ) {
		return 0.0f;
	} else {
		return v;
	}
}


/*
===============
R_ColorShiftLightingBytes
===============
*/
void R_ColorShiftLightingBytes( const byte in[4], byte out[4], qboolean hasAlpha ) {
	int		shift, r, g, b;
	const int	cap = r_mapOverBrightCap ? r_mapOverBrightCap->integer : 255;

	// shift the color data based on overbright range
	shift = r_mapOverBrightBits->integer - tr.overbrightBits;

	// shift the data based on overbright range
	if ( shift >= 0 ) {
		r = in[0] << shift;
		g = in[1] << shift;
		b = in[2] << shift;
		// normalize by color instead of saturating to white
		if ( ( r | g | b ) > 255 ) {
			int max = r > g ? r : g;
			max = max > b ? max : b;
			r = r * cap / max;
			g = g * cap / max;
			b = b * cap / max;
		}
	} else {
		r = in[0] >> -shift;
		g = in[1] >> -shift;
		b = in[2] >> -shift;
	}

	if ( r_mapGreyScale->integer ) {
		const byte luma = LUMA( r, g, b );
		out[0] = luma;
		out[1] = luma;
		out[2] = luma;
	} else if( r_mapGreyScale->value ) {
		const float scale = fabs( r_mapGreyScale->value );
		const float luma = LUMA( r, g, b );
		out[0] = LERP( r, luma, scale );
		out[1] = LERP( g, luma, scale );
		out[2] = LERP( b, luma, scale );
	} else {
		out[0] = r;
		out[1] = g;
		out[2] = b;
	}

	if ( hasAlpha ) {
		out[3] = in[3];
	}
}


#define LIGHTMAP_SIZE 128
#define LIGHTMAP_BORDER 2
#define LIGHTMAP_LEN (LIGHTMAP_SIZE + LIGHTMAP_BORDER*2)

static const int lightmapFlags = IMGFLAG_NOLIGHTSCALE | IMGFLAG_NO_COMPRESSION | IMGFLAG_LIGHTMAP | IMGFLAG_NOSCALE | IMGFLAG_COLORSPACE_LINEAR;

static int R_LightmapImageFlags( void ) {
	/* Retail EF exposes compression for its BSP lightmaps. Other profiles
	 * and external lightmap loaders keep the unconditional opt-out.
	 */
	if ( ( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ) &&
		r_ext_compress_lightmaps->integer )
		return lightmapFlags & ~IMGFLAG_NO_COMPRESSION;
	return lightmapFlags;
}

static int lightmapWidth;
static int lightmapHeight;
static int lightmapCountX;
static int lightmapCountY;

static void FillBorders( byte *img )
{
#define PIX(xx,yy,offs) img[((yy)*LIGHTMAP_LEN + (xx))*4+(offs)]
	int x0, y0;
	int x1, y1;
	int n, len, i;

	for ( n = LIGHTMAP_BORDER; n > 0; n-- )
	{
		x0 = n - 1; x1 = LIGHTMAP_LEN - n;
		y0 = n - 1; y1 = LIGHTMAP_LEN - n;
		len = LIGHTMAP_SIZE + (LIGHTMAP_BORDER*2 - n);
		for ( i = n; i < len; i++ ) 
		{
			PIX( i, y0, 0 ) = PIX( i, y0+1, 0 );
			PIX( i, y0, 1 ) = PIX( i, y0+1, 1 );
			PIX( i, y0, 2 ) = PIX( i, y0+1, 2 );
			PIX( i, y0, 3 ) = PIX( i, y0+1, 3 );

			PIX( x0, i, 0 ) = PIX( x0+1, i, 0 );
			PIX( x0, i, 1 ) = PIX( x0+1, i, 1 );
			PIX( x0, i, 2 ) = PIX( x0+1, i, 2 );
			PIX( x0, i, 3 ) = PIX( x0+1, i, 3 );

			PIX( i, y1, 0 ) = PIX( i, y1-1, 0 );
			PIX( i, y1, 1 ) = PIX( i, y1-1, 1 );
			PIX( i, y1, 2 ) = PIX( i, y1-1, 2 );
			PIX( i, y1, 3 ) = PIX( i, y1-1, 3 );

			PIX( x1, i, 0 ) = PIX( x1-1, i, 0 );
			PIX( x1, i, 1 ) = PIX( x1-1, i, 1 );
			PIX( x1, i, 2 ) = PIX( x1-1, i, 2 );
			PIX( x1, i, 3 ) = PIX( x1-1, i, 3 );
		}

		// interpolate corners
		PIX( x0, y0, 0 ) = (int)(PIX( x0, y0+1, 0 ) + PIX( x0+1, y0, 0 )) >> 1;
		PIX( x0, y0, 1 ) = (int)(PIX( x0, y0+1, 1 ) + PIX( x0+1, y0, 1 )) >> 1;
		PIX( x0, y0, 2 ) = (int)(PIX( x0, y0+1, 2 ) + PIX( x0+1, y0, 2 )) >> 1;
		PIX( x0, y0, 3 ) = (int)(PIX( x0, y0+1, 3 ) + PIX( x0+1, y0, 3 )) >> 1;
		
		PIX( x1, y0, 0 ) = (int)(PIX( x1-1, y0, 0 ) + PIX( x1, y0+1, 0 )) >> 1;
		PIX( x1, y0, 1 ) = (int)(PIX( x1-1, y0, 1 ) + PIX( x1, y0+1, 1 )) >> 1;
		PIX( x1, y0, 2 ) = (int)(PIX( x1-1, y0, 2 ) + PIX( x1, y0+1, 2 )) >> 1;
		PIX( x1, y0, 3 ) = (int)(PIX( x1-1, y0, 3 ) + PIX( x1, y0+1, 3 )) >> 1;
	
		PIX( x0, y1, 0 ) = (int)(PIX( x0, y1-1, 0 ) + PIX( x0+1, y1, 0 )) >> 1;
		PIX( x0, y1, 1 ) = (int)(PIX( x0, y1-1, 1 ) + PIX( x0+1, y1, 1 )) >> 1;
		PIX( x0, y1, 2 ) = (int)(PIX( x0, y1-1, 2 ) + PIX( x0+1, y1, 2 )) >> 1;
		PIX( x0, y1, 3 ) = (int)(PIX( x0, y1-1, 3 ) + PIX( x0+1, y1, 3 )) >> 1;

		PIX( x1, y1, 0 ) = (int)(PIX( x1, y1-1, 0 ) + PIX( x1-1, y1, 0 )) >> 1;
		PIX( x1, y1, 1 ) = (int)(PIX( x1, y1-1, 1 ) + PIX( x1-1, y1, 1 )) >> 1;
		PIX( x1, y1, 2 ) = (int)(PIX( x1, y1-1, 2 ) + PIX( x1-1, y1, 2 )) >> 1;
		PIX( x1, y1, 3 ) = (int)(PIX( x1, y1-1, 3 ) + PIX( x1-1, y1, 3 )) >> 1;
	}
}


/*
===============
R_ProcessLightmap

expand the 24 bit on-disk to 32 bit and return max.intensity
===============
*/
static float R_ProcessLightmap( byte *image, const byte *buf_p, float maxIntensity )
{
	const int stride = tr.mergeLightmaps ? LIGHTMAP_LEN : LIGHTMAP_SIZE;
	const int border = tr.mergeLightmaps ? LIGHTMAP_BORDER : 0;
	const qboolean debugIntensity = r_lightmap->integer == 2;
	int x, y;

	for ( y = 0; y < LIGHTMAP_SIZE; y++ ) {
		for ( x = 0; x < LIGHTMAP_SIZE; x++, buf_p += 3 ) {
			byte *dst = &image[( ( y + border ) * stride + x + border ) * 4];

			if ( debugIntensity ) {
				float intensity = 0.33f * buf_p[0] + 0.685f * buf_p[1] + 0.063f * buf_p[2];
				float out[3];

				intensity = intensity > 255.0f ? 1.0f : intensity / 255.0f;
				if ( intensity > maxIntensity ) {
					maxIntensity = intensity;
				}
				HSVtoRGB( intensity, 1.0f, 0.5f, out );
				dst[0] = (byte)( out[0] * 255.0f );
				dst[1] = (byte)( out[1] * 255.0f );
				dst[2] = (byte)( out[2] * 255.0f );
			} else {
				R_ColorShiftLightingBytes( buf_p, dst, qfalse );
			}
			dst[3] = 255;
		}
	}

	if ( tr.mergeLightmaps ) {
		FillBorders( image );
	}

	return maxIntensity;
}

static void R_LightmapAverageColor( const byte *image, int stride, int x0, int y0, int width, int height, vec3_t color )
{
	double accum[3];
	int x, y;

	accum[0] = 0.0;
	accum[1] = 0.0;
	accum[2] = 0.0;

	for ( y = 0; y < height; y++ ) {
		const byte *src = image + ( ( y0 + y ) * stride + x0 ) * 4;

		for ( x = 0; x < width; x++, src += 4 ) {
			accum[0] += src[0];
			accum[1] += src[1];
			accum[2] += src[2];
		}
	}

	if ( width > 0 && height > 0 ) {
		const double scale = 1.0 / ( 255.0 * width * height );

		color[0] = (float)( accum[0] * scale );
		color[1] = (float)( accum[1] * scale );
		color[2] = (float)( accum[2] * scale );
	} else {
		VectorClear( color );
	}
}


static int SetLightmapParams( int numLightmaps, int maxTextureSize )
{
	lightmapWidth = log2pad( LIGHTMAP_LEN, 1 );
	lightmapHeight = log2pad( LIGHTMAP_LEN, 1 );

	lightmapCountX = 1;
	lightmapCountY = 1;

	while ( lightmapWidth < maxTextureSize && lightmapCountX * lightmapCountY < numLightmaps )
	{
		lightmapWidth = log2pad( lightmapWidth + LIGHTMAP_LEN, 1 );
		lightmapCountX = lightmapWidth / LIGHTMAP_LEN;
		if ( lightmapCountX * lightmapCountY >= numLightmaps )
			break;
		lightmapHeight = log2pad( lightmapHeight + LIGHTMAP_LEN, 1 );
		lightmapCountY = lightmapHeight / LIGHTMAP_LEN;
	}

	tr.lightmapMod = lightmapCountX * lightmapCountY;

	tr.lightmapScale[0] = (double)LIGHTMAP_SIZE / (double) lightmapWidth;
	tr.lightmapScale[1] = (double)LIGHTMAP_SIZE / (double) lightmapHeight;

	numLightmaps = ( numLightmaps + tr.lightmapMod - 1 ) / tr.lightmapMod;

	return numLightmaps;
}


int R_GetLightmapCoords( const int lightmapIndex, float *x, float *y )
{
	const int lightmapNum = lightmapIndex / tr.lightmapMod;
	const int cN = lightmapIndex % tr.lightmapMod;
	const int cX = cN % lightmapCountX;
	const int cY = cN / lightmapCountX;

	*x = (float)( LIGHTMAP_BORDER + cX * LIGHTMAP_LEN ) / (float) lightmapWidth;
	*y = (float)( LIGHTMAP_BORDER + cY * LIGHTMAP_LEN ) / (float) lightmapHeight;

	return lightmapNum;
}


/*
===============
R_LoadMergedLightmaps
===============
*/
static void R_LoadMergedLightmaps( const lump_t *l, byte *image )
{
	const byte	*buf;
	int			offs;
	int			i, x, y;
 	float		maxIntensity = 0;

	if ( l->filelen < LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3 )
		return;

	buf = fileBase + l->fileofs;

	// create all the lightmaps
	tr.numLightmaps = l->filelen / (LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3);

	tr.numLightmaps = SetLightmapParams( tr.numLightmaps, glConfig.maxTextureSize );

	tr.lightmaps = ri.Hunk_Alloc( tr.numLightmaps * sizeof(image_t *), h_low );
	tr.lightmapAverageColors = ri.Hunk_Alloc( tr.numLightmaps * sizeof( *tr.lightmapAverageColors ), h_low );

	for ( offs = 0, i = 0 ; i < tr.numLightmaps; i++ ) {
		vec3_t averageAccum;
		int averageCount;

		VectorClear( averageAccum );
		averageCount = 0;

		tr.lightmaps[ i ] = R_CreateImage( va( "*mergedLightmap%d", i ), NULL, NULL,
			lightmapWidth, lightmapHeight, R_LightmapImageFlags() | IMGFLAG_CLAMPTOBORDER );

		for ( y = 0; y < lightmapCountY; y++ ) {
			if ( offs >= l->filelen )
				break;

			for ( x = 0; x < lightmapCountX; x++ ) {
				if ( offs >= l->filelen )
					break;

				maxIntensity = R_ProcessLightmap( image, buf + offs, maxIntensity );
				{
					vec3_t averageColor;

					R_LightmapAverageColor( image, LIGHTMAP_LEN, LIGHTMAP_BORDER, LIGHTMAP_BORDER,
						LIGHTMAP_SIZE, LIGHTMAP_SIZE, averageColor );
					VectorAdd( averageAccum, averageColor, averageAccum );
					averageCount++;
				}
				
#ifdef USE_VULKAN
				vk_upload_image_data( tr.lightmaps[ i ], x * LIGHTMAP_LEN, y * LIGHTMAP_LEN, LIGHTMAP_LEN, LIGHTMAP_LEN, 1, image, LIGHTMAP_LEN * LIGHTMAP_LEN * 4, qtrue );
#else
				R_UploadSubImage( image, x * LIGHTMAP_LEN, y * LIGHTMAP_LEN, LIGHTMAP_LEN, LIGHTMAP_LEN, tr.lightmaps[ i ] );
#endif

				offs += LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3;
			}
		}
#ifdef USE_VULKAN
		//
#else
		ri.Printf( PRINT_DEVELOPER, "lightmaps[%i]=%i\n", i, tr.lightmaps[i]->texnum );
#endif
		if ( averageCount > 0 ) {
			VectorScale( averageAccum, 1.0f / (float)averageCount, tr.lightmapAverageColors[i] );
		} else {
			VectorClear( tr.lightmapAverageColors[i] );
		}
	}

	if ( r_lightmap->integer == 2 ) {
		ri.Printf( PRINT_ALL, "Brightest lightmap value: %d\n", (int)( maxIntensity * 255.0f ) );
	}
}


/*
===============
R_LoadLightmaps
===============
*/
static void R_LoadLightmaps( const lump_t *l ) {
	const byte	*buf;
	byte		image[LIGHTMAP_LEN*LIGHTMAP_LEN*4];
	int			i, numLightmaps;
	float		maxIntensity = 0;

	tr.numLightmaps = 0;
	// the early returns below leave tr.lightmaps pointing into the previous
	// map's hunk block otherwise, and only R_Init() ever cleared it
	tr.lightmaps = NULL;
	tr.lightmapAverageColors = NULL;
	tr.mergeLightmaps = qfalse;
	tr.lightmapScale[0] = 1.0f;
	tr.lightmapScale[1] = 1.0f;
	tr.lightmapOffset[0] = 0.0f;
	tr.lightmapOffset[1] = 0.0f;
	tr.lightmapMod = MAX_QINT;
	lightmapWidth = LIGHTMAP_SIZE;
	lightmapHeight = LIGHTMAP_SIZE;
	lightmapCountX = 1;
	lightmapCountY = 1;

	if ( l->filelen < LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3 ) {
		return;
	}

	// if we are in r_vertexLight mode, we don't need the lightmaps at all
	if ( r_vertexLight->integer || glConfig.hardwareType == GLHW_PERMEDIA2 ) {
		return;
	}

	numLightmaps = l->filelen / (LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3);

	if ( r_mergeLightmaps->integer && numLightmaps > 1 ) {
		// check for low texture sizes
		if ( glConfig.maxTextureSize >= LIGHTMAP_LEN * 2 ) {
			tr.mergeLightmaps = qtrue;
			R_LoadMergedLightmaps( l, image ); // reuse stack space
			return;
		}
	}

	buf = fileBase + l->fileofs;

	// create all the lightmaps
	tr.numLightmaps = numLightmaps;

	tr.lightmaps = ri.Hunk_Alloc( tr.numLightmaps * sizeof(image_t *), h_low );
	tr.lightmapAverageColors = ri.Hunk_Alloc( tr.numLightmaps * sizeof( *tr.lightmapAverageColors ), h_low );

	for ( i = 0 ; i < tr.numLightmaps ; i++ ) {
		maxIntensity = R_ProcessLightmap( image, buf + i * LIGHTMAP_SIZE * LIGHTMAP_SIZE * 3, maxIntensity );
		R_LightmapAverageColor( image, LIGHTMAP_SIZE, 0, 0, LIGHTMAP_SIZE, LIGHTMAP_SIZE,
			tr.lightmapAverageColors[i] );
		tr.lightmaps[i] = R_CreateImage( va( "*lightmap%d", i ), NULL, image, LIGHTMAP_SIZE, LIGHTMAP_SIZE,
			R_LightmapImageFlags() | IMGFLAG_CLAMPTOEDGE );
	}

	if ( r_lightmap->integer == 2 ) {
		ri.Printf( PRINT_ALL, "Brightest lightmap value: %d\n", (int)( maxIntensity * 255.0f ) );
	}
}


#include "../renderercommon/tr_wolfet_lightmap_load.h"


/*
=================
RE_SetWorldVisData

This is called by the clipmodel subsystem so we can share the 1.8 megs of
space in big maps...
=================
*/
void RE_SetWorldVisData( const byte *vis ) {
	tr.externalVisData = vis;
}


/*
=================
R_LoadVisibility
=================
*/
static void R_LoadVisibility( const lump_t *l ) {
	int		len;
	byte	*buf;
	int		numClusters, clusterBytes;

	len = PAD( s_worldData.numClusters, 64 );
	s_worldData.novis = ri.Hunk_Alloc( len, h_low );
	Com_Memset( s_worldData.novis, 0xff, len );

	len = l->filelen;
	if ( !len ) {
		return;
	}
	// As the collision loader does, refuse a partial header, and draw a map
	// unvised whose table does not fit its payload, has no row for a cluster
	// the leafs name or no bit in a row for each: R_ClusterPVS and
	// R_MarkLeaves read the rows by those clusters.
	if ( len < 8 ) {
		ri.Error( ERR_DROP, "%s(): truncated visibility lump (%i bytes) in %s", __func__, len, s_worldData.name );
	}
	buf = fileBase + l->fileofs;

	numClusters = LittleLong( ((int *)buf)[0] );
	clusterBytes = LittleLong( ((int *)buf)[1] );
	if ( numClusters < 0 || clusterBytes <= 0
		|| numClusters > ( len - 8 ) / clusterBytes
		|| numClusters < s_worldData.numClusters
		|| clusterBytes < ( numClusters >> 3 ) + ( ( numClusters & 7 ) != 0 ) ) {
		return;
	}

	s_worldData.numClusters = numClusters;
	s_worldData.clusterBytes = clusterBytes;

	// CM_Load should have given us the vis data to share, so
	// we don't need to allocate another copy
	if ( tr.externalVisData ) {
		s_worldData.vis = tr.externalVisData;
	} else {
		byte	*dest;

		dest = ri.Hunk_Alloc( len - 8, h_low );
		Com_Memcpy( dest, buf + 8, len - 8 );
		s_worldData.vis = dest;
	}
}

//===============================================================================


/*
===============
ShaderForShaderNum
===============
*/
static void R_ClearWorldSun( void )
{
	Com_Memset( &tr.worldSun, 0, sizeof( tr.worldSun ) );

	VectorSet( tr.worldSun.color, 1.0f, 1.0f, 1.0f );
	VectorSet( tr.worldSun.directionToSun, 0.45f, 0.3f, 0.9f );
	VectorNormalize( tr.worldSun.directionToSun );
	VectorScale( tr.worldSun.directionToSun, -1.0f, tr.worldSun.lightDirection );
	VectorClear( tr.worldSun.light );
	tr.worldSun.intensity = 0.0f;

	VectorCopy( tr.worldSun.directionToSun, tr.sunDirection );
	VectorCopy( tr.worldSun.color, tr.sunColor );
	VectorCopy( tr.worldSun.light, tr.sunLight );
	tr.sunIntensity = tr.worldSun.intensity;
	tr.sunParmsValid = qfalse;
}

static void R_SetWorldSunFromShader( const shader_t *shader )
{
	vec3_t directionToSun;

	if ( shader && ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) )
		FnRTCWWorldShaderMerge( &tr.rtcwWorld, &shader->rtcwWorld );
	if ( !shader || !shader->skySunValid || shader->skySunIntensity <= 0.0f ) {
		return;
	}
	if ( VectorNormalize2( shader->skySunDirection, directionToSun ) <= 0.0f ) {
		return;
	}

	Com_Memset( &tr.worldSun, 0, sizeof( tr.worldSun ) );
	tr.worldSun.valid = qtrue;
	Q_strncpyz( tr.worldSun.shaderName, shader->name, sizeof( tr.worldSun.shaderName ) );
	VectorCopy( shader->skySunColor, tr.worldSun.color );
	VectorCopy( directionToSun, tr.worldSun.directionToSun );
	VectorScale( directionToSun, -1.0f, tr.worldSun.lightDirection );
	VectorCopy( shader->skySunLight, tr.worldSun.light );
	tr.worldSun.intensity = shader->skySunIntensity;

	VectorCopy( tr.worldSun.color, tr.sunColor );
	VectorCopy( tr.worldSun.directionToSun, tr.sunDirection );
	VectorCopy( tr.worldSun.light, tr.sunLight );
	tr.sunIntensity = tr.worldSun.intensity;
	tr.sunParmsValid = qtrue;
}

static void R_ClearStaticMapLights( void )
{
	Com_Memset( &tr.staticMapLights, 0, sizeof( tr.staticMapLights ) );
}

#define STATIC_MAP_LIGHTS_SIDECAR_MAX_BYTES ( 256 * 1024 )
#define STATIC_MAP_LIGHTS_MAX_TOKENS 65536
#define STATIC_MAP_LIGHTS_MAX_DEPTH 32

static int s_staticMapLightsTokenCount;

static const char *R_StaticMapLightsNextToken( const char **p )
{
	if ( !p || !*p || s_staticMapLightsTokenCount >= STATIC_MAP_LIGHTS_MAX_TOKENS ) {
		return "";
	}
	s_staticMapLightsTokenCount++;
	return COM_ParseComplex( p, qtrue );
}

static qboolean R_StaticMapLightsSkipCompound( const char **p, const char *openToken )
{
	char closers[STATIC_MAP_LIGHTS_MAX_DEPTH];
	const char *token;
	int depth;

	if ( !openToken || ( openToken[0] != '{' && openToken[0] != '[' ) ) {
		return qfalse;
	}
	depth = 1;
	closers[0] = ( openToken[0] == '{' ) ? '}' : ']';

	while ( depth > 0 ) {
		token = R_StaticMapLightsNextToken( p );
		if ( !*token ) {
			return qfalse;
		}
		if ( !strcmp( token, "{" ) || !strcmp( token, "[" ) ) {
			if ( depth >= STATIC_MAP_LIGHTS_MAX_DEPTH ) {
				return qfalse;
			}
			closers[depth++] = ( token[0] == '{' ) ? '}' : ']';
		} else if ( !strcmp( token, "}" ) || !strcmp( token, "]" ) ) {
			if ( token[0] != closers[depth - 1] ) {
				return qfalse;
			}
			depth--;
		}
	}

	return qtrue;
}

static qboolean R_StaticMapLightsSkipValue( const char **p )
{
	const char *token;

	token = R_StaticMapLightsNextToken( p );
	if ( !*token ) {
		return qfalse;
	}
	if ( !strcmp( token, "{" ) || !strcmp( token, "[" ) ) {
		return R_StaticMapLightsSkipCompound( p, token );
	}
	return qtrue;
}

static qboolean R_StaticMapLightsExpectToken( const char **p, const char *expected )
{
	const char *token;

	token = R_StaticMapLightsNextToken( p );
	return ( strcmp( token, expected ) == 0 ) ? qtrue : qfalse;
}

static qboolean R_StaticMapLightsParseFloat( const char **p, float *value )
{
	char *end;
	double parsed;
	const char *token;

	if ( !value ) {
		return qfalse;
	}
	token = R_StaticMapLightsNextToken( p );
	if ( !*token || strchr( "{}[],:", token[0] ) ) {
		return qfalse;
	}

	errno = 0;
	end = NULL;
	parsed = strtod( token, &end );
	if ( end == token || !end || *end != '\0' || errno == ERANGE ||
		!( parsed >= -(double)FLT_MAX && parsed <= (double)FLT_MAX ) ) {
		return qfalse;
	}
	*value = (float)parsed;
	return qtrue;
}

static qboolean R_StaticMapLightsParseInt( const char **p, int *value )
{
	char *end;
	long parsed;
	const char *token;

	if ( !value ) {
		return qfalse;
	}
	token = R_StaticMapLightsNextToken( p );
	if ( !*token || strchr( "{}[],:", token[0] ) ) {
		return qfalse;
	}

	errno = 0;
	end = NULL;
	parsed = strtol( token, &end, 10 );
	if ( end == token || !end || *end != '\0' || errno == ERANGE ||
		parsed < INT_MIN || parsed > INT_MAX ) {
		return qfalse;
	}
	*value = (int)parsed;
	return qtrue;
}

static qboolean R_StaticMapLightsParseVec3( const char **p, vec3_t value )
{
	const char *token;
	int i;

	if ( !R_StaticMapLightsExpectToken( p, "[" ) ) {
		return qfalse;
	}
	for ( i = 0; i < 3; i++ ) {
		if ( !R_StaticMapLightsParseFloat( p, &value[i] ) ) {
			return qfalse;
		}
		token = R_StaticMapLightsNextToken( p );
		if ( i < 2 ) {
			if ( strcmp( token, "," ) != 0 ) {
				return qfalse;
			}
		} else if ( strcmp( token, "]" ) != 0 ) {
			return qfalse;
		}
	}

	return qtrue;
}

static qboolean R_StaticMapLightsParseBool( const char **p, qboolean *value )
{
	const char *token;

	token = R_StaticMapLightsNextToken( p );
	if ( !Q_stricmp( token, "true" ) || !Q_stricmp( token, "1" ) ) {
		*value = qtrue;
		return qtrue;
	}
	if ( !Q_stricmp( token, "false" ) || !Q_stricmp( token, "0" ) ) {
		*value = qfalse;
		return qtrue;
	}
	return qfalse;
}

typedef enum {
	STATIC_LIGHT_FIELD_NAME = 1u << 0,
	STATIC_LIGHT_FIELD_TYPE = 1u << 1,
	STATIC_LIGHT_FIELD_ORIGIN = 1u << 2,
	STATIC_LIGHT_FIELD_DIRECTION = 1u << 3,
	STATIC_LIGHT_FIELD_COLOR = 1u << 4,
	STATIC_LIGHT_FIELD_INTENSITY = 1u << 5,
	STATIC_LIGHT_FIELD_RADIUS = 1u << 6,
	STATIC_LIGHT_FIELD_INNER_ANGLE = 1u << 7,
	STATIC_LIGHT_FIELD_OUTER_ANGLE = 1u << 8,
	STATIC_LIGHT_FIELD_CASTS_SHADOWS = 1u << 9,
	STATIC_LIGHT_FIELD_RESOLUTION = 1u << 10,
	STATIC_LIGHT_FIELD_PRIORITY = 1u << 11,
	STATIC_LIGHT_FIELD_STYLE = 1u << 12
} staticLightField_t;

static qboolean R_StaticMapLightsMarkField( uint32_t *seenFields, uint32_t field )
{
	if ( !seenFields || ( *seenFields & field ) ) {
		return qfalse;
	}
	*seenFields |= field;
	return qtrue;
}

static void R_StaticMapLightsNormalizeColor( vec3_t color )
{
	float maxComponent;
	int i;

	maxComponent = color[0];
	if ( color[1] > maxComponent ) {
		maxComponent = color[1];
	}
	if ( color[2] > maxComponent ) {
		maxComponent = color[2];
	}
	if ( maxComponent > 4.0f ) {
		VectorScale( color, 1.0f / 255.0f, color );
	}

	for ( i = 0; i < 3; i++ ) {
		color[i] = Com_Clamp( 0.0f, 4.0f, color[i] );
	}
}

static qboolean R_StaticMapLightsParseLightObject( const char **p, mapLightDef_t *light, qboolean *accepted, int *skipReason )
{
	const char *token;
	uint32_t seenFields;
	qboolean hasOrigin;
	qboolean hasDirection;
	qboolean hasEnergy;
	qboolean unsupportedType;

	Com_Memset( light, 0, sizeof( *light ) );
	light->type = MAP_LIGHT_POINT;
	light->leafCluster = -1;
	light->leafArea = -1;
	VectorSet( light->direction, 0.0f, 0.0f, -1.0f );
	VectorSet( light->color, 1.0f, 1.0f, 1.0f );
	light->castsShadows = qtrue;
	light->designerPriority = 1.0f;
	light->resolution = 256;
	light->outerAngle = 45.0f;

	seenFields = 0;
	hasOrigin = qfalse;
	hasDirection = qfalse;
	hasEnergy = qfalse;
	unsupportedType = qfalse;
	*accepted = qfalse;
	*skipReason = 0;

	while ( 1 ) {
		char key[MAX_TOKEN_CHARS];

		token = R_StaticMapLightsNextToken( p );
		if ( !*token ) {
			return qfalse;
		}
		if ( !strcmp( token, "}" ) ) {
			break;
		}
		if ( !strcmp( token, "," ) ) {
			continue;
		}

		Q_strncpyz( key, token, sizeof( key ) );
		if ( !R_StaticMapLightsExpectToken( p, ":" ) ) {
			return qfalse;
		}

		if ( !Q_stricmp( key, "name" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_NAME ) ) {
				return qfalse;
			}
			token = R_StaticMapLightsNextToken( p );
			if ( !*token ) {
				return qfalse;
			}
			Q_strncpyz( light->name, token, sizeof( light->name ) );
		} else if ( !Q_stricmp( key, "type" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_TYPE ) ) {
				return qfalse;
			}
			token = R_StaticMapLightsNextToken( p );
			if ( !*token ) {
				return qfalse;
			}
			if ( !Q_stricmp( token, "point" ) ) {
				light->type = MAP_LIGHT_POINT;
			} else if ( !Q_stricmp( token, "spot" ) ) {
				light->type = MAP_LIGHT_SPOT;
			} else {
				unsupportedType = qtrue;
			}
		} else if ( !Q_stricmp( key, "origin" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_ORIGIN ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseVec3( p, light->origin ) ) {
				return qfalse;
			}
			hasOrigin = qtrue;
		} else if ( !Q_stricmp( key, "direction" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_DIRECTION ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseVec3( p, light->direction ) ) {
				return qfalse;
			}
			hasDirection = ( VectorNormalize( light->direction ) > 0.0f ) ? qtrue : qfalse;
		} else if ( !Q_stricmp( key, "color" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_COLOR ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseVec3( p, light->color ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "intensity" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_INTENSITY ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseFloat( p, &light->intensity ) ) {
				return qfalse;
			}
			hasEnergy = qtrue;
		} else if ( !Q_stricmp( key, "radius" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_RADIUS ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseFloat( p, &light->radius ) ) {
				return qfalse;
			}
			hasEnergy = qtrue;
		} else if ( !Q_stricmp( key, "innerAngle" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_INNER_ANGLE ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseFloat( p, &light->innerAngle ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "outerAngle" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_OUTER_ANGLE ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseFloat( p, &light->outerAngle ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "castsShadows" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_CASTS_SHADOWS ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseBool( p, &light->castsShadows ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "resolution" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_RESOLUTION ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseInt( p, &light->resolution ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "priority" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_PRIORITY ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseFloat( p, &light->designerPriority ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( key, "style" ) ) {
			if ( !R_StaticMapLightsMarkField( &seenFields, STATIC_LIGHT_FIELD_STYLE ) ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseInt( p, &light->style ) ) {
				return qfalse;
			}
		} else if ( !R_StaticMapLightsSkipValue( p ) ) {
			return qfalse;
		}
	}

	if ( unsupportedType ) {
		*skipReason = 1;
		return qtrue;
	}

	if ( !hasEnergy ||
		( light->radius <= 0.0f && light->intensity <= 0.0f ) ) {
		*skipReason = 2;
		return qtrue;
	}

	if ( light->radius <= 0.0f && light->intensity > 0.0f ) {
		light->radius = light->intensity;
	}
	if ( light->intensity <= 0.0f ) {
		light->intensity = light->radius;
	}

	R_StaticMapLightsNormalizeColor( light->color );
	light->radius = Com_Clamp( 1.0f, 8192.0f, light->radius );
	light->intensity = Com_Clamp( 1.0f, 8192.0f, light->intensity );
	light->designerPriority = Com_Clamp( 0.0f, 16.0f, light->designerPriority );
	light->resolution = (int)Com_Clamp( 64.0f, 1024.0f, (float)light->resolution );
	light->outerAngle = Com_Clamp( 1.0f, 179.0f, light->outerAngle );
	light->innerAngle = Com_Clamp( 0.0f, light->outerAngle, light->innerAngle );

	if ( !hasOrigin || light->designerPriority <= 0.0f ) {
		*skipReason = 2;
		return qtrue;
	}
	if ( light->type == MAP_LIGHT_SPOT && !hasDirection ) {
		*skipReason = 2;
		return qtrue;
	}

	*accepted = qtrue;
	return qtrue;
}

static qboolean R_StaticMapLightsParseLightsArray( const char **p )
{
	const char *token;

	if ( !R_StaticMapLightsExpectToken( p, "[" ) ) {
		return qfalse;
	}

	while ( 1 ) {
		token = R_StaticMapLightsNextToken( p );
		if ( !*token ) {
			return qfalse;
		}
		if ( !strcmp( token, "]" ) ) {
			break;
		}
		if ( !strcmp( token, "," ) ) {
			continue;
		}
		if ( strcmp( token, "{" ) != 0 ) {
			return qfalse;
		}

		if ( tr.staticMapLights.count >= MAX_STATIC_MAP_LIGHTS ) {
			tr.staticMapLights.skippedOverflow++;
			if ( !R_StaticMapLightsSkipCompound( p, "{" ) ) {
				return qfalse;
			}
		} else {
			mapLightDef_t light;
			qboolean accepted;
			int skipReason;

			if ( !R_StaticMapLightsParseLightObject( p, &light, &accepted, &skipReason ) ) {
				return qfalse;
			}
			if ( accepted ) {
				if ( R_PointLeafClusterArea( light.origin, &light.leafCluster, &light.leafArea ) ) {
					tr.staticMapLights.spatialized++;
				} else {
					tr.staticMapLights.spatialFallback++;
				}
				if ( light.type == MAP_LIGHT_SPOT ) {
					tr.staticMapLights.spotCount++;
				} else {
					tr.staticMapLights.pointCount++;
				}
				tr.staticMapLights.lights[tr.staticMapLights.count++] = light;
			} else if ( skipReason == 1 ) {
				tr.staticMapLights.skippedUnsupported++;
			} else {
				tr.staticMapLights.skippedInvalid++;
			}
		}
	}

	return qtrue;
}

static qboolean R_ParseStaticMapLights( const char *text )
{
	const char *p;
	const char *token;
	qboolean hasVersion = qfalse;
	qboolean hasLights = qfalse;

	s_staticMapLightsTokenCount = 0;
	p = text;
	token = R_StaticMapLightsNextToken( &p );
	if ( strcmp( token, "{" ) != 0 ) {
		return qfalse;
	}

	while ( 1 ) {
		char key[MAX_TOKEN_CHARS];

		token = R_StaticMapLightsNextToken( &p );
		if ( !*token ) {
			return qfalse;
		}
		if ( !strcmp( token, "}" ) ) {
			break;
		}
		if ( !strcmp( token, "," ) ) {
			continue;
		}

		Q_strncpyz( key, token, sizeof( key ) );
		if ( !R_StaticMapLightsExpectToken( &p, ":" ) ) {
			return qfalse;
		}

		if ( !Q_stricmp( key, "version" ) ) {
			if ( hasVersion ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseInt( &p, &tr.staticMapLights.version ) ) {
				return qfalse;
			}
			hasVersion = qtrue;
		} else if ( !Q_stricmp( key, "lights" ) ) {
			if ( hasLights ) {
				return qfalse;
			}
			if ( !R_StaticMapLightsParseLightsArray( &p ) ) {
				return qfalse;
			}
			hasLights = qtrue;
		} else if ( !R_StaticMapLightsSkipValue( &p ) ) {
			return qfalse;
		}
	}

	if ( !hasVersion || !hasLights || tr.staticMapLights.version != 1 ||
		s_staticMapLightsTokenCount >= STATIC_MAP_LIGHTS_MAX_TOKENS ) {
		return qfalse;
	}

	/* Only whitespace/comments may follow the root object. */
	token = R_StaticMapLightsNextToken( &p );
	return ( *token || s_staticMapLightsTokenCount >= STATIC_MAP_LIGHTS_MAX_TOKENS ) ?
		qfalse : qtrue;
}

/* A map in a folder of maps/ -- Medal of Honor's DM/, obj/ and briefing/ --
 * keeps its lights beside it, as its audio zones are kept; the base name
 * alone, the lookup every other map uses, is taken when that file is absent. */
static void R_StaticMapLightsFilename( char *filename, int size )
{
	char nested[MAX_QPATH];

	Com_sprintf( filename, size, "maps/%s.lights.json", s_worldData.baseName );
	COM_StripExtension( s_worldData.name, nested, sizeof( nested ) );
	Q_strcat( nested, sizeof( nested ), ".lights.json" );
	if ( Q_stricmp( nested, filename ) && ri.FS_ReadFile( nested, NULL ) > 0 ) {
		Q_strncpyz( filename, nested, size );
	}
}

static void R_LoadStaticMapLightsForWorld( void )
{
	union {
		char *c;
		void *v;
	} buffer;
	int expectedSize;
	int loadedSize;
	char filename[MAX_QPATH];

	buffer.v = NULL;
	R_StaticMapLightsFilename( filename, sizeof( filename ) );
	R_ClearStaticMapLights();
	Q_strncpyz( tr.staticMapLights.filename, filename, sizeof( tr.staticMapLights.filename ) );

	expectedSize = ri.FS_ReadFile( filename, NULL );
	if ( expectedSize <= 0 ) {
		return;
	}
	if ( expectedSize > STATIC_MAP_LIGHTS_SIDECAR_MAX_BYTES ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: static map lights sidecar %s is too large (%i bytes, limit %i)\n",
			filename, expectedSize, STATIC_MAP_LIGHTS_SIDECAR_MAX_BYTES );
		return;
	}

	loadedSize = ri.FS_ReadFile( filename, &buffer.v );
	if ( !buffer.v || loadedSize <= 0 ) {
		if ( buffer.v ) {
			ri.FS_FreeFile( buffer.v );
		}
		return;
	}
	if ( loadedSize != expectedSize || loadedSize > STATIC_MAP_LIGHTS_SIDECAR_MAX_BYTES ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: static map lights sidecar %s changed or exceeded its limit while loading (%i to %i bytes)\n",
			filename, expectedSize, loadedSize );
		ri.FS_FreeFile( buffer.v );
		return;
	}
	if ( memchr( buffer.c, '\0', (size_t)loadedSize ) != NULL ) {
		ri.Printf( PRINT_WARNING,
			"WARNING: static map lights sidecar %s contains an embedded NUL byte\n",
			filename );
		ri.FS_FreeFile( buffer.v );
		return;
	}

	tr.staticMapLights.loaded = qtrue;
	if ( !R_ParseStaticMapLights( buffer.c ) ) {
		tr.staticMapLights.parseFailed = qtrue;
		tr.staticMapLights.count = 0;
		ri.Printf( PRINT_WARNING, "WARNING: failed to parse static map lights file %s\n", filename );
	} else if ( r_staticLightDebug && r_staticLightDebug->integer ) {
		ri.Printf( PRINT_ALL,
			"static lights file:%s version:%i loaded:%i point:%i spot:%i spatial:%i/%i skipped unsupported:%i invalid:%i overflow:%i\n",
			filename, tr.staticMapLights.version, tr.staticMapLights.count,
			tr.staticMapLights.pointCount, tr.staticMapLights.spotCount,
			tr.staticMapLights.spatialized, tr.staticMapLights.spatialFallback,
			tr.staticMapLights.skippedUnsupported, tr.staticMapLights.skippedInvalid,
			tr.staticMapLights.skippedOverflow );
	}

	ri.FS_FreeFile( buffer.v );
}

void R_StaticMapLightsReload_f( void )
{
	if ( !tr.worldMapLoaded || !tr.world ) {
		R_ClearStaticMapLights();
		ri.Printf( PRINT_ALL, "No world map loaded; static map lights cleared\n" );
		return;
	}

	R_LoadStaticMapLightsForWorld();
	ri.Printf( PRINT_ALL, "Reloaded %i static map lights from %s\n",
		tr.staticMapLights.count, tr.staticMapLights.filename );
}

static void R_ClearSurfaceLightProxies( void )
{
	Com_Memset( &tr.surfaceLightProxies, 0, sizeof( tr.surfaceLightProxies ) );
}

#define SURFACELIGHT_PROXY_SUBDIVIDE_MIN_SIZE 64.0f
#define SURFACELIGHT_PROXY_SUBDIVIDE_MAX_SIZE 1024.0f
#define SURFACELIGHT_PROXY_SUBDIVIDE_MAX_AXIS 4
#define SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS ( SURFACELIGHT_PROXY_SUBDIVIDE_MAX_AXIS * SURFACELIGHT_PROXY_SUBDIVIDE_MAX_AXIS )

typedef struct {
	vec3_t centroidAccum;
	vec3_t normalAccum;
	vec3_t colorAccum;
	vec3_t boundsMins;
	vec3_t boundsMaxs;
	float area;
} surfaceLightProxyAccum_t;

typedef struct {
	vec3_t axis[2];
	float mins[2];
	float maxs[2];
	float cellSpan[2];
	float targetSize;
	int cells[2];
} surfaceLightProxySubdivision_t;

static void R_ClearSurfaceLightProxyAccum( surfaceLightProxyAccum_t *accum )
{
	VectorClear( accum->centroidAccum );
	VectorClear( accum->normalAccum );
	VectorClear( accum->colorAccum );
	VectorSet( accum->boundsMins, 999999.0f, 999999.0f, 999999.0f );
	VectorSet( accum->boundsMaxs, -999999.0f, -999999.0f, -999999.0f );
	accum->area = 0.0f;
}

static void R_SurfaceLightAccumBoundsPoint( surfaceLightProxyAccum_t *accum, const vec3_t point )
{
	int axis;

	for ( axis = 0; axis < 3; axis++ ) {
		if ( point[axis] < accum->boundsMins[axis] ) {
			accum->boundsMins[axis] = point[axis];
		}
		if ( point[axis] > accum->boundsMaxs[axis] ) {
			accum->boundsMaxs[axis] = point[axis];
		}
	}
}

static void R_SurfaceLightAccumTriangleBounds( surfaceLightProxyAccum_t *accum,
	const vec3_t a, const vec3_t b, const vec3_t c )
{
	R_SurfaceLightAccumBoundsPoint( accum, a );
	R_SurfaceLightAccumBoundsPoint( accum, b );
	R_SurfaceLightAccumBoundsPoint( accum, c );
}

static void R_SurfaceLightAccumulateVertexColor( vec3_t colorAccum, float area,
	const vec3_t color0, const vec3_t color1, const vec3_t color2 )
{
	vec3_t color;

	VectorAdd( color0, color1, color );
	VectorAdd( color, color2, color );
	VectorScale( color, area / 3.0f, color );
	VectorAdd( colorAccum, color, colorAccum );
}

static void R_SurfaceLightPointColor( const float *point, vec3_t color )
{
	const byte *rgba = (const byte *)&point[7];

	color[0] = rgba[0] / 255.0f;
	color[1] = rgba[1] / 255.0f;
	color[2] = rgba[2] / 255.0f;
}

static void R_SurfaceLightDrawVertColor( const drawVert_t *vert, vec3_t color )
{
	color[0] = vert->color.rgba[0] / 255.0f;
	color[1] = vert->color.rgba[1] / 255.0f;
	color[2] = vert->color.rgba[2] / 255.0f;
}

static qboolean R_SurfaceLightColorIsUseful( const vec3_t color )
{
	float maxColor;

	maxColor = MAX( color[0], MAX( color[1], color[2] ) );
	return ( maxColor > 0.01f ) ? qtrue : qfalse;
}

static qboolean R_SurfaceLightLightmapColor( const shader_t *shader, vec3_t color )
{
	if ( !tr.lightmapAverageColors || shader->lightmapIndex < 0 || shader->lightmapIndex >= tr.numLightmaps ) {
		return qfalse;
	}

	VectorCopy( tr.lightmapAverageColors[shader->lightmapIndex], color );
	return R_SurfaceLightColorIsUseful( color );
}

static void R_SurfaceLightResolveColor( const shader_t *shader,
	const vec3_t colorAccum, float area, vec3_t color )
{
	vec3_t bakedColor;

	if ( shader->surfaceLightColorValid ) {
		VectorCopy( shader->surfaceLightColor, color );
		return;
	}

	if ( shader->surfaceLightImageColorValid &&
		R_SurfaceLightColorIsUseful( shader->surfaceLightImageColor ) ) {
		VectorCopy( shader->surfaceLightImageColor, color );
		return;
	}

	if ( R_SurfaceLightLightmapColor( shader, bakedColor ) ) {
		color[0] = Com_Clamp( 0.0f, 1.0f, bakedColor[0] );
		color[1] = Com_Clamp( 0.0f, 1.0f, bakedColor[1] );
		color[2] = Com_Clamp( 0.0f, 1.0f, bakedColor[2] );
		return;
	}

	if ( area > 1.0f ) {
		VectorScale( colorAccum, 1.0f / area, bakedColor );
		if ( R_SurfaceLightColorIsUseful( bakedColor ) ) {
			color[0] = Com_Clamp( 0.0f, 1.0f, bakedColor[0] );
			color[1] = Com_Clamp( 0.0f, 1.0f, bakedColor[1] );
			color[2] = Com_Clamp( 0.0f, 1.0f, bakedColor[2] );
			return;
		}
	}

	VectorCopy( shader->surfaceLightColor, color );
}

static qboolean R_SurfaceLightFloatIsFinite( float value )
{
	return ( value == value && value >= -FLT_MAX && value <= FLT_MAX ) ? qtrue : qfalse;
}

static qboolean R_SurfaceLightVec3IsFinite( const vec3_t value )
{
	return ( R_SurfaceLightFloatIsFinite( value[0] ) &&
		R_SurfaceLightFloatIsFinite( value[1] ) &&
		R_SurfaceLightFloatIsFinite( value[2] ) ) ? qtrue : qfalse;
}

static qboolean R_SurfaceLightTriangleInfo( const vec3_t a, const vec3_t b, const vec3_t c,
	vec3_t centroid, vec3_t cross, float *area )
{
	vec3_t edge0;
	vec3_t edge1;
	float doubleArea;

	VectorSubtract( b, a, edge0 );
	VectorSubtract( c, a, edge1 );
	CrossProduct( edge0, edge1, cross );
	doubleArea = VectorLength( cross );
	if ( doubleArea <= 0.0f || !R_SurfaceLightFloatIsFinite( doubleArea ) ) {
		return qfalse;
	}

	*area = doubleArea * 0.5f;
	VectorAdd( a, b, centroid );
	VectorAdd( centroid, c, centroid );
	VectorScale( centroid, 1.0f / 3.0f, centroid );
	return qtrue;
}

static void R_SurfaceLightAccumulateTriangle( const vec3_t a, const vec3_t b, const vec3_t c,
	const vec3_t color0, const vec3_t color1, const vec3_t color2, surfaceLightProxyAccum_t *accum )
{
	vec3_t cross;
	vec3_t centroid;
	float area;

	if ( !R_SurfaceLightTriangleInfo( a, b, c, centroid, cross, &area ) ) {
		return;
	}

	VectorMA( accum->centroidAccum, area, centroid, accum->centroidAccum );
	VectorAdd( accum->normalAccum, cross, accum->normalAccum );
	R_SurfaceLightAccumulateVertexColor( accum->colorAccum, area, color0, color1, color2 );
	R_SurfaceLightAccumTriangleBounds( accum, a, b, c );
	accum->area += area;
}

static float R_SurfaceLightProxyRadius( const shader_t *shader, float area )
{
	float extent;
	float radius;

	extent = sqrtf( area );
	radius = extent * 2.0f + sqrtf( shader->surfaceLight ) * 8.0f;
	if ( shader->surfaceLightSubdivide > 0.0f && radius < shader->surfaceLightSubdivide ) {
		radius = shader->surfaceLightSubdivide;
	}

	return Com_Clamp( 64.0f, 4096.0f, radius );
}

static float R_SurfaceLightProxyFootprintRadius( const surfaceLightProxyAccum_t *accum,
	const vec3_t normal )
{
	vec3_t axes[2];
	float mins[2];
	float maxs[2];
	float radius;
	float areaRadius;
	int corner;
	int axis;

	if ( accum->boundsMaxs[0] < accum->boundsMins[0] || accum->area <= 1.0f ) {
		return 16.0f;
	}

	MakeNormalVectors( normal, axes[0], axes[1] );
	mins[0] = mins[1] = 999999.0f;
	maxs[0] = maxs[1] = -999999.0f;

	for ( corner = 0; corner < 8; corner++ ) {
		vec3_t point;

		point[0] = ( corner & 1 ) ? accum->boundsMaxs[0] : accum->boundsMins[0];
		point[1] = ( corner & 2 ) ? accum->boundsMaxs[1] : accum->boundsMins[1];
		point[2] = ( corner & 4 ) ? accum->boundsMaxs[2] : accum->boundsMins[2];

		for ( axis = 0; axis < 2; axis++ ) {
			float coord = DotProduct( point, axes[axis] );
			if ( coord < mins[axis] ) {
				mins[axis] = coord;
			}
			if ( coord > maxs[axis] ) {
				maxs[axis] = coord;
			}
		}
	}

	radius = 0.5f * sqrtf( Square( maxs[0] - mins[0] ) +
		Square( maxs[1] - mins[1] ) );
	areaRadius = sqrtf( accum->area / (float)M_PI );
	return Com_Clamp( 16.0f, 2048.0f, MAX( radius, areaRadius ) );
}

static float R_SurfaceLightProxyShadowCasterRadius( const shader_t *shader,
	float footprintRadius, float proxyRadius )
{
	float radius;

	radius = footprintRadius * 1.75f + sqrtf( MAX( shader->surfaceLight, 1.0f ) ) * 6.0f;
	if ( shader->surfaceLightSubdivide > 0.0f ) {
		radius = MAX( radius, shader->surfaceLightSubdivide * 1.25f );
	}

	radius = Com_Clamp( 128.0f, 2048.0f, radius );
	if ( proxyRadius > 0.0f ) {
		radius = MIN( radius, proxyRadius );
	}
	return MAX( radius, 64.0f );
}

static float R_SurfaceLightProxyShadowConeAngle( float footprintRadius, float casterRadius )
{
	float supportRadius;
	float angle;

	supportRadius = MAX( 64.0f, footprintRadius * 1.5f );
	angle = atan2f( supportRadius, MAX( casterRadius, 64.0f ) ) * 180.0f /
		(float)M_PI;
	return Com_Clamp( 35.0f, 70.0f, angle );
}

static surfaceLightProxyProjection_t R_SurfaceLightProxyProjection( float area )
{
	if ( area <= Square( 96.0f ) ) {
		return SURFACE_LIGHT_PROXY_POINT;
	}
	return SURFACE_LIGHT_PROXY_SPOT;
}

static qboolean R_AddSurfaceLightProxy( int surfaceIndex, const shader_t *shader,
	const surfaceLightProxyAccum_t *accum )
{
	surfaceLightProxy_t *proxy;
	vec3_t origin;
	vec3_t normal;
	float offset;

	if ( !R_SurfaceLightFloatIsFinite( accum->area ) ||
		!R_SurfaceLightVec3IsFinite( accum->centroidAccum ) ||
		!R_SurfaceLightVec3IsFinite( accum->normalAccum ) ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}
	if ( accum->area <= 1.0f ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}
	if ( VectorNormalize2( accum->normalAccum, normal ) <= 0.0f ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}

	if ( tr.surfaceLightProxies.count >= MAX_SURFACELIGHT_PROXIES ) {
		tr.surfaceLightProxies.skippedOverflow++;
		return qfalse;
	}

	VectorScale( accum->centroidAccum, 1.0f / accum->area, origin );
	if ( !R_SurfaceLightVec3IsFinite( origin ) ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}

	proxy = &tr.surfaceLightProxies.proxies[tr.surfaceLightProxies.count++];
	Com_Memset( proxy, 0, sizeof( *proxy ) );
	proxy->sourceSurface = surfaceIndex;
	proxy->projection = R_SurfaceLightProxyProjection( accum->area );
	proxy->leafCluster = -1;
	proxy->leafArea = -1;
	Q_strncpyz( proxy->shaderName, shader->name, sizeof( proxy->shaderName ) );
	proxy->area = accum->area;
	proxy->intensity = shader->surfaceLight;
	proxy->radius = R_SurfaceLightProxyRadius( shader, accum->area );
	proxy->footprintRadius = R_SurfaceLightProxyFootprintRadius( accum, normal );
	proxy->shadowCasterRadius = R_SurfaceLightProxyShadowCasterRadius( shader,
		proxy->footprintRadius, proxy->radius );
	proxy->shadowConeAngle = R_SurfaceLightProxyShadowConeAngle(
		proxy->footprintRadius, proxy->shadowCasterRadius );
	if ( !R_SurfaceLightFloatIsFinite( proxy->radius ) ||
		!R_SurfaceLightFloatIsFinite( proxy->footprintRadius ) ||
		!R_SurfaceLightFloatIsFinite( proxy->shadowCasterRadius ) ||
		!R_SurfaceLightFloatIsFinite( proxy->shadowConeAngle ) ) {
		tr.surfaceLightProxies.count--;
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}
	proxy->designerPriority = Com_Clamp( 0.25f, 4.0f, proxy->radius / 512.0f );
	proxy->castsShadows = qtrue;
	VectorCopy( normal, proxy->normal );
	R_SurfaceLightResolveColor( shader, accum->colorAccum, accum->area, proxy->color );
	if ( proxy->projection == SURFACE_LIGHT_PROXY_SPOT ) {
		tr.surfaceLightProxies.spotProjectionCount++;
		tr.surfaceLightProxies.linearProjectionCount++;
	} else {
		tr.surfaceLightProxies.pointProjectionCount++;
	}

	offset = Com_Clamp( 8.0f, 64.0f, proxy->radius * 0.05f );
	VectorMA( origin, offset, normal, proxy->origin );
	if ( R_PointLeafClusterArea( proxy->origin, &proxy->leafCluster, &proxy->leafArea ) ) {
		tr.surfaceLightProxies.spatialized++;
	} else {
		tr.surfaceLightProxies.spatialFallback++;
	}
	return qtrue;
}

static qboolean R_SurfaceLightBeginSubdivision( const shader_t *shader,
	const surfaceLightProxyAccum_t *accum, surfaceLightProxySubdivision_t *subdiv )
{
	vec3_t normal;

	if ( shader->surfaceLightSubdivide <= 0.0f ||
		accum->area <= Square( SURFACELIGHT_PROXY_SUBDIVIDE_MIN_SIZE ) ) {
		return qfalse;
	}
	if ( VectorNormalize2( accum->normalAccum, normal ) <= 0.0f ) {
		return qfalse;
	}

	Com_Memset( subdiv, 0, sizeof( *subdiv ) );
	MakeNormalVectors( normal, subdiv->axis[0], subdiv->axis[1] );
	subdiv->targetSize = Com_Clamp( SURFACELIGHT_PROXY_SUBDIVIDE_MIN_SIZE,
		SURFACELIGHT_PROXY_SUBDIVIDE_MAX_SIZE, shader->surfaceLightSubdivide );
	subdiv->mins[0] = subdiv->mins[1] = 999999.0f;
	subdiv->maxs[0] = subdiv->maxs[1] = -999999.0f;
	return qtrue;
}

static void R_SurfaceLightSubdivisionAddPoint( surfaceLightProxySubdivision_t *subdiv, const vec3_t point )
{
	int axis;

	for ( axis = 0; axis < 2; axis++ ) {
		float coord;

		coord = DotProduct( point, subdiv->axis[axis] );
		if ( coord < subdiv->mins[axis] ) {
			subdiv->mins[axis] = coord;
		}
		if ( coord > subdiv->maxs[axis] ) {
			subdiv->maxs[axis] = coord;
		}
	}
}

static qboolean R_SurfaceLightFinalizeSubdivision( surfaceLightProxySubdivision_t *subdiv )
{
	int axis;

	for ( axis = 0; axis < 2; axis++ ) {
		float span;
		int cells;

		if ( subdiv->maxs[axis] < subdiv->mins[axis] ) {
			return qfalse;
		}

		span = subdiv->maxs[axis] - subdiv->mins[axis];
		if ( !R_SurfaceLightFloatIsFinite( span ) ||
			!R_SurfaceLightFloatIsFinite( subdiv->targetSize ) || subdiv->targetSize <= 0.0f ) {
			return qfalse;
		}
		if ( span <= subdiv->targetSize * 1.1f ) {
			cells = 1;
		} else {
			cells = (int)ceilf( span / subdiv->targetSize );
			if ( cells < 1 ) {
				cells = 1;
			} else if ( cells > SURFACELIGHT_PROXY_SUBDIVIDE_MAX_AXIS ) {
				cells = SURFACELIGHT_PROXY_SUBDIVIDE_MAX_AXIS;
			}
		}

		subdiv->cells[axis] = cells;
		subdiv->cellSpan[axis] = ( span > 1.0f ) ? ( span / (float)cells ) : subdiv->targetSize;
	}

	return ( subdiv->cells[0] * subdiv->cells[1] > 1 ) ? qtrue : qfalse;
}

static int R_SurfaceLightSubdivisionBucketForCentroid( const surfaceLightProxySubdivision_t *subdiv,
	const vec3_t centroid )
{
	int cell[2];
	int axis;

	for ( axis = 0; axis < 2; axis++ ) {
		float coord;

		coord = ( DotProduct( centroid, subdiv->axis[axis] ) - subdiv->mins[axis] ) /
			subdiv->cellSpan[axis];
		if ( !R_SurfaceLightFloatIsFinite( coord ) ) {
			return -1;
		}
		cell[axis] = (int)floorf( coord );
		if ( cell[axis] < 0 ) {
			cell[axis] = 0;
		} else if ( cell[axis] >= subdiv->cells[axis] ) {
			cell[axis] = subdiv->cells[axis] - 1;
		}
	}

	return cell[1] * subdiv->cells[0] + cell[0];
}

static void R_SurfaceLightAccumulateTriangleForSubdivision( const vec3_t a, const vec3_t b, const vec3_t c,
	const vec3_t color0, const vec3_t color1, const vec3_t color2,
	const surfaceLightProxySubdivision_t *subdiv, surfaceLightProxyAccum_t *buckets )
{
	surfaceLightProxyAccum_t *accum;
	vec3_t cross;
	vec3_t centroid;
	float area;
	int bucket;

	if ( !R_SurfaceLightTriangleInfo( a, b, c, centroid, cross, &area ) ) {
		return;
	}

	bucket = R_SurfaceLightSubdivisionBucketForCentroid( subdiv, centroid );
	if ( bucket < 0 ) {
		return;
	}
	accum = &buckets[bucket];
	VectorMA( accum->centroidAccum, area, centroid, accum->centroidAccum );
	VectorAdd( accum->normalAccum, cross, accum->normalAccum );
	R_SurfaceLightAccumulateVertexColor( accum->colorAccum, area, color0, color1, color2 );
	R_SurfaceLightAccumTriangleBounds( accum, a, b, c );
	accum->area += area;
}

static qboolean R_AddSurfaceLightBucketedProxies( int surfaceIndex, const shader_t *shader,
	const surfaceLightProxyAccum_t *total, surfaceLightProxyAccum_t *buckets, int bucketCount )
{
	qboolean added;
	int activeBuckets;
	int i;

	activeBuckets = 0;
	for ( i = 0; i < bucketCount; i++ ) {
		if ( buckets[i].area > 1.0f ) {
			activeBuckets++;
		}
	}
	if ( activeBuckets <= 1 ) {
		return R_AddSurfaceLightProxy( surfaceIndex, shader, total );
	}

	tr.surfaceLightProxies.subdividedSurfaces++;
	added = qfalse;
	for ( i = 0; i < bucketCount; i++ ) {
		if ( buckets[i].area <= 1.0f ) {
			continue;
		}
		if ( R_AddSurfaceLightProxy( surfaceIndex, shader, &buckets[i] ) ) {
			tr.surfaceLightProxies.subdivisionProxies++;
			added = qtrue;
		}
	}

	return added;
}

static qboolean R_BuildSurfaceLightFaceProxy( int surfaceIndex, const shader_t *shader, const srfSurfaceFace_t *face )
{
	const int *indices;
	surfaceLightProxyAccum_t accum;
	surfaceLightProxySubdivision_t subdiv;
	qboolean subdivide;
	int i;

	if ( !face || face->numPoints <= 0 || face->numIndices < 3 ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}

	indices = (const int *)( (const byte *)face + face->ofsIndices );
	R_ClearSurfaceLightProxyAccum( &accum );

	for ( i = 0; i + 2 < face->numIndices; i += 3 ) {
		int i0 = indices[i + 0];
		int i1 = indices[i + 1];
		int i2 = indices[i + 2];
		vec3_t color0;
		vec3_t color1;
		vec3_t color2;

		if ( i0 < 0 || i0 >= face->numPoints || i1 < 0 || i1 >= face->numPoints ||
			i2 < 0 || i2 >= face->numPoints ) {
			continue;
		}
		R_SurfaceLightPointColor( face->points[i0], color0 );
		R_SurfaceLightPointColor( face->points[i1], color1 );
		R_SurfaceLightPointColor( face->points[i2], color2 );
		R_SurfaceLightAccumulateTriangle( face->points[i0], face->points[i1], face->points[i2],
			color0, color1, color2, &accum );
	}

	if ( VectorLengthSquared( accum.normalAccum ) <= 0.0f ) {
		VectorCopy( face->plane.normal, accum.normalAccum );
		VectorScale( accum.normalAccum, accum.area, accum.normalAccum );
	}

	subdivide = R_SurfaceLightBeginSubdivision( shader, &accum, &subdiv );
	if ( subdivide ) {
		surfaceLightProxyAccum_t buckets[SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS];
		int bucketCount;

		for ( i = 0; i < face->numPoints; i++ ) {
			R_SurfaceLightSubdivisionAddPoint( &subdiv, face->points[i] );
		}
		subdivide = R_SurfaceLightFinalizeSubdivision( &subdiv );
		if ( subdivide ) {
			for ( i = 0; i < SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS; i++ ) {
				R_ClearSurfaceLightProxyAccum( &buckets[i] );
			}
			for ( i = 0; i + 2 < face->numIndices; i += 3 ) {
				int i0 = indices[i + 0];
				int i1 = indices[i + 1];
				int i2 = indices[i + 2];
				vec3_t color0;
				vec3_t color1;
				vec3_t color2;

				if ( i0 < 0 || i0 >= face->numPoints || i1 < 0 || i1 >= face->numPoints ||
					i2 < 0 || i2 >= face->numPoints ) {
					continue;
				}
				R_SurfaceLightPointColor( face->points[i0], color0 );
				R_SurfaceLightPointColor( face->points[i1], color1 );
				R_SurfaceLightPointColor( face->points[i2], color2 );
				R_SurfaceLightAccumulateTriangleForSubdivision( face->points[i0], face->points[i1],
					face->points[i2], color0, color1, color2, &subdiv, buckets );
			}
			bucketCount = subdiv.cells[0] * subdiv.cells[1];
			return R_AddSurfaceLightBucketedProxies( surfaceIndex, shader, &accum, buckets, bucketCount );
		}
	}

	return R_AddSurfaceLightProxy( surfaceIndex, shader, &accum );
}

static qboolean R_BuildSurfaceLightGridProxy( int surfaceIndex, const shader_t *shader, const srfGridMesh_t *grid )
{
	surfaceLightProxyAccum_t accum;
	surfaceLightProxySubdivision_t subdiv;
	qboolean subdivide;
	int x, y;

	if ( !grid || grid->width < 2 || grid->height < 2 ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}

	R_ClearSurfaceLightProxyAccum( &accum );

	for ( y = 0; y < grid->height - 1; y++ ) {
		for ( x = 0; x < grid->width - 1; x++ ) {
			const drawVert_t *v00 = &grid->verts[y * grid->width + x];
			const drawVert_t *v10 = &grid->verts[y * grid->width + x + 1];
			const drawVert_t *v01 = &grid->verts[( y + 1 ) * grid->width + x];
			const drawVert_t *v11 = &grid->verts[( y + 1 ) * grid->width + x + 1];
			vec3_t color00;
			vec3_t color10;
			vec3_t color01;
			vec3_t color11;

			R_SurfaceLightDrawVertColor( v00, color00 );
			R_SurfaceLightDrawVertColor( v10, color10 );
			R_SurfaceLightDrawVertColor( v01, color01 );
			R_SurfaceLightDrawVertColor( v11, color11 );
			R_SurfaceLightAccumulateTriangle( v00->xyz, v10->xyz, v11->xyz,
				color00, color10, color11, &accum );
			R_SurfaceLightAccumulateTriangle( v00->xyz, v11->xyz, v01->xyz,
				color00, color11, color01, &accum );
		}
	}

	if ( VectorLengthSquared( accum.normalAccum ) <= 0.0f ) {
		int i;

		for ( i = 0; i < grid->width * grid->height; i++ ) {
			VectorAdd( accum.normalAccum, grid->verts[i].normal, accum.normalAccum );
		}
	}

	subdivide = R_SurfaceLightBeginSubdivision( shader, &accum, &subdiv );
	if ( subdivide ) {
		surfaceLightProxyAccum_t buckets[SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS];
		int bucketCount;
		int i;

		for ( i = 0; i < grid->width * grid->height; i++ ) {
			R_SurfaceLightSubdivisionAddPoint( &subdiv, grid->verts[i].xyz );
		}
		subdivide = R_SurfaceLightFinalizeSubdivision( &subdiv );
		if ( subdivide ) {
			for ( i = 0; i < SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS; i++ ) {
				R_ClearSurfaceLightProxyAccum( &buckets[i] );
			}
			for ( y = 0; y < grid->height - 1; y++ ) {
				for ( x = 0; x < grid->width - 1; x++ ) {
					const drawVert_t *v00 = &grid->verts[y * grid->width + x];
					const drawVert_t *v10 = &grid->verts[y * grid->width + x + 1];
					const drawVert_t *v01 = &grid->verts[( y + 1 ) * grid->width + x];
					const drawVert_t *v11 = &grid->verts[( y + 1 ) * grid->width + x + 1];
					vec3_t color00;
					vec3_t color10;
					vec3_t color01;
					vec3_t color11;

					R_SurfaceLightDrawVertColor( v00, color00 );
					R_SurfaceLightDrawVertColor( v10, color10 );
					R_SurfaceLightDrawVertColor( v01, color01 );
					R_SurfaceLightDrawVertColor( v11, color11 );
					R_SurfaceLightAccumulateTriangleForSubdivision( v00->xyz, v10->xyz, v11->xyz,
						color00, color10, color11, &subdiv, buckets );
					R_SurfaceLightAccumulateTriangleForSubdivision( v00->xyz, v11->xyz, v01->xyz,
						color00, color11, color01, &subdiv, buckets );
				}
			}
			bucketCount = subdiv.cells[0] * subdiv.cells[1];
			return R_AddSurfaceLightBucketedProxies( surfaceIndex, shader, &accum, buckets, bucketCount );
		}
	}

	return R_AddSurfaceLightProxy( surfaceIndex, shader, &accum );
}

static qboolean R_BuildSurfaceLightTriProxy( int surfaceIndex, const shader_t *shader, const srfTriangles_t *tri )
{
	surfaceLightProxyAccum_t accum;
	surfaceLightProxySubdivision_t subdiv;
	qboolean subdivide;
	int i;

	if ( !tri || tri->numVerts <= 0 || tri->numIndexes < 3 ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return qfalse;
	}

	R_ClearSurfaceLightProxyAccum( &accum );

	for ( i = 0; i + 2 < tri->numIndexes; i += 3 ) {
		int i0 = tri->indexes[i + 0];
		int i1 = tri->indexes[i + 1];
		int i2 = tri->indexes[i + 2];
		vec3_t color0;
		vec3_t color1;
		vec3_t color2;

		if ( i0 < 0 || i0 >= tri->numVerts || i1 < 0 || i1 >= tri->numVerts ||
			i2 < 0 || i2 >= tri->numVerts ) {
			continue;
		}
		R_SurfaceLightDrawVertColor( &tri->verts[i0], color0 );
		R_SurfaceLightDrawVertColor( &tri->verts[i1], color1 );
		R_SurfaceLightDrawVertColor( &tri->verts[i2], color2 );
		R_SurfaceLightAccumulateTriangle( tri->verts[i0].xyz, tri->verts[i1].xyz, tri->verts[i2].xyz,
			color0, color1, color2, &accum );
	}

	if ( VectorLengthSquared( accum.normalAccum ) <= 0.0f ) {
		for ( i = 0; i < tri->numVerts; i++ ) {
			VectorAdd( accum.normalAccum, tri->verts[i].normal, accum.normalAccum );
		}
	}

	subdivide = R_SurfaceLightBeginSubdivision( shader, &accum, &subdiv );
	if ( subdivide ) {
		surfaceLightProxyAccum_t buckets[SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS];
		int bucketCount;

		for ( i = 0; i < tri->numVerts; i++ ) {
			R_SurfaceLightSubdivisionAddPoint( &subdiv, tri->verts[i].xyz );
		}
		subdivide = R_SurfaceLightFinalizeSubdivision( &subdiv );
		if ( subdivide ) {
			for ( i = 0; i < SURFACELIGHT_PROXY_SUBDIVIDE_MAX_BUCKETS; i++ ) {
				R_ClearSurfaceLightProxyAccum( &buckets[i] );
			}
			for ( i = 0; i + 2 < tri->numIndexes; i += 3 ) {
				int i0 = tri->indexes[i + 0];
				int i1 = tri->indexes[i + 1];
				int i2 = tri->indexes[i + 2];
				vec3_t color0;
				vec3_t color1;
				vec3_t color2;

				if ( i0 < 0 || i0 >= tri->numVerts || i1 < 0 || i1 >= tri->numVerts ||
					i2 < 0 || i2 >= tri->numVerts ) {
					continue;
				}
				R_SurfaceLightDrawVertColor( &tri->verts[i0], color0 );
				R_SurfaceLightDrawVertColor( &tri->verts[i1], color1 );
				R_SurfaceLightDrawVertColor( &tri->verts[i2], color2 );
				R_SurfaceLightAccumulateTriangleForSubdivision( tri->verts[i0].xyz, tri->verts[i1].xyz,
					tri->verts[i2].xyz, color0, color1, color2, &subdiv, buckets );
			}
			bucketCount = subdiv.cells[0] * subdiv.cells[1];
			return R_AddSurfaceLightBucketedProxies( surfaceIndex, shader, &accum, buckets, bucketCount );
		}
	}

	return R_AddSurfaceLightProxy( surfaceIndex, shader, &accum );
}

static void R_BuildSurfaceLightProxyForSurface( int surfaceIndex, const msurface_t *surf )
{
	const shader_t *shader;
	const surfaceType_t *surfaceType;

	if ( !surf || !surf->shader || !surf->shader->surfaceLightValid ) {
		return;
	}

	shader = surf->shader;
	tr.surfaceLightProxies.sourceSurfaces++;
	if ( shader->isSky || ( shader->surfaceFlags & SURF_SKY ) ) {
		tr.surfaceLightProxies.skippedSky++;
		return;
	}

	surfaceType = surf->data;
	if ( !surfaceType || *surfaceType == SF_SKIP ) {
		tr.surfaceLightProxies.skippedInvalid++;
		return;
	}

	switch ( *surfaceType ) {
	case SF_FACE:
		R_BuildSurfaceLightFaceProxy( surfaceIndex, shader, (const srfSurfaceFace_t *)surfaceType );
		break;
	case SF_GRID:
		R_BuildSurfaceLightGridProxy( surfaceIndex, shader, (const srfGridMesh_t *)surfaceType );
		break;
	case SF_TRIANGLES:
		R_BuildSurfaceLightTriProxy( surfaceIndex, shader, (const srfTriangles_t *)surfaceType );
		break;
	default:
		tr.surfaceLightProxies.skippedInvalid++;
		break;
	}
}

static void R_BuildSurfaceLightProxiesForWorld( void )
{
	int i;

	R_ClearSurfaceLightProxies();
	tr.surfaceLightProxies.built = qtrue;

	if ( !s_worldData.surfaces || s_worldData.numsurfaces <= 0 ) {
		return;
	}

	for ( i = 0; i < s_worldData.numsurfaces; i++ ) {
		R_BuildSurfaceLightProxyForSurface( i, &s_worldData.surfaces[i] );
	}

	if ( r_surfaceLightProxyDebug && r_surfaceLightProxyDebug->integer ) {
		ri.Printf( PRINT_ALL,
			"surfacelight proxies sources:%i built:%i point:%i spot:%i subdiv:%i/%i spatial:%i/%i skip sky:%i invalid:%i overflow:%i\n",
			tr.surfaceLightProxies.sourceSurfaces, tr.surfaceLightProxies.count,
			tr.surfaceLightProxies.pointProjectionCount,
			tr.surfaceLightProxies.spotProjectionCount,
			tr.surfaceLightProxies.subdividedSurfaces,
			tr.surfaceLightProxies.subdivisionProxies,
			tr.surfaceLightProxies.spatialized, tr.surfaceLightProxies.spatialFallback,
			tr.surfaceLightProxies.skippedSky, tr.surfaceLightProxies.skippedInvalid,
			tr.surfaceLightProxies.skippedOverflow );
	}
}

static shader_t *ShaderForShaderNum( const int shaderNum, int lightmapNum ) {
	shader_t	*shader;
	const dshader_t *dsh;

	if ( shaderNum < 0 || shaderNum >= s_worldData.numShaders ) {
		ri.Error( ERR_DROP, "ShaderForShaderNum: bad num %i", shaderNum );
	}

	dsh = &s_worldData.shaders[ shaderNum ];

	if ( ( r_vertexLight->integer && !qlRendererCvars.uiFullscreen->integer ) || glConfig.hardwareType == GLHW_PERMEDIA2 ) {
		lightmapNum = LIGHTMAP_BY_VERTEX;
	}

	if ( r_fullbright->integer ) {
		lightmapNum = LIGHTMAP_WHITEIMAGE;
	}

	shader = R_FindShader( dsh->shader, lightmapNum, qtrue );

	// if the shader had errors, just use default shader
	if ( shader->defaultShader ) {
		return tr.defaultShader;
	}

	R_SetWorldSunFromShader( shader );
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	// the path tracer lights the map as its compiler saw the sky, and the
	// surfaces its lights passed through, filtered or not
	if ( dsh->surfaceFlags & SURF_SKY ) {
		shader->rtCompiledSky = qtrue;
	}
	if ( dsh->contentFlags & CONTENTS_TRANSLUCENT ) {
		shader->rtCompiledTranslucent = qtrue;
	}
	if ( dsh->surfaceFlags & SURF_ALPHASHADOW ) {
		shader->rtCompiledFilter |= RT_COMPILED_ALPHASHADOW;
	}
	if ( dsh->surfaceFlags & SURF_LIGHTFILTER ) {
		shader->rtCompiledFilter |= RT_COMPILED_LIGHTFILTER;
	}
#endif

	if ( r_singleShader->integer && !shader->isSky ) {
		return tr.defaultShader;
	}

	return shader;
}


#ifdef USE_PMLIGHT
static void GenerateNormals( srfSurfaceFace_t *face )
{
	vec3_t ba, ca, cross;
	float *v1, *v2, *v3, *n1, *n2, *n3;
	int i, *indices, i0, i1, i2;

	indices = ((int *)((byte *)face + face->ofsIndices));

	// store as vec4_t so we can simply use memcpy() during tesselation
	face->normals = ri.Hunk_Alloc( face->numPoints * sizeof( tess.normal[0] ), h_low );

	for ( i = 0; i < face->numIndices; i += 3 ) {
		i0 = indices[i+0];
		i1 = indices[i+1];
		i2 = indices[i+2];
		if ( i0 >= face->numPoints || i1 >= face->numPoints || i2 >= face->numPoints )
			continue;
		v1 = face->points[i0];
		v2 = face->points[i1];
		v3 = face->points[i2];
		VectorSubtract( v3, v1, ca );
		VectorSubtract( v2, v1, ba );
		CrossProduct( ca, ba, cross );
		n1 = face->normals + indices[i+0]*4;
		n2 = face->normals + indices[i+1]*4;
		n3 = face->normals + indices[i+2]*4;
		VectorAdd( n1, cross, n1 );
		VectorAdd( n2, cross, n2 );
		VectorAdd( n3, cross, n3 );
	}

	for ( i = 0; i < face->numPoints; i++ ) {
		n1 = face->normals + i*4;
		VectorNormalize2( n1, n1 );
		for ( i0 = 0; i0 < 3; i0++ ) {
			n1[i0] = R_ClampDenorm( n1[i0] );
		}
	}
}
#endif // USE_PMLIGHT


/*
=============
qsort_idx
=============
*/
void qsort_idx( int32_t *a, const int n ) {
	int32_t temp[3], m;
	int i, j, x;

	i = 0;
	j = n;
	x = (n >> 1)*3;
	m = a[ x + 0 ] + a[ x + 1 ] + a[ x + 2 ];

	do {
		while ( a[i*3+0]+a[i*3+1]+a[i*3+2] < m )
			i++;
		while ( a[j*3+0]+a[j*3+1]+a[j*3+2] > m )
			j--;
		if ( i <= j ) {
			memcpy( temp, &a[i*3], sizeof( temp ) );
			memcpy( &a[i*3], &a[j*3], sizeof( temp ) );
			memcpy( &a[j*3], temp, sizeof( temp ) );
			i++;
			j--;
		}
	} while ( i <= j );

	if ( j > 0 ) qsort_idx( a, j );
	if ( n > i ) qsort_idx( a+i*3, n-i );
}


/*
===============
ParseFace

`lumpVerts` and `lumpIndexes` are the map's vertex and index counts.
===============
*/
static void ParseFace( const dsurface_t *ds, const drawVert_t *verts, int lumpVerts, msurface_t *surf,
	int *indexes, int lumpIndexes ) {
	int			i, j;
	srfSurfaceFace_t	*cv;
	int			numPoints, numIndexes;
	int			lightmapNum;
	float		lightmapX, lightmapY;
	int			sfaceSize, ofsIndexes;
	int			maxPoints;
	//static const int idx_pattern[] = {2, 3, 4, 3, 5, 4};
	//static const int idx_pattern2[] = {5, 4, 3, 2, 3, 4};

	// get fog volume
	surf->fogIndex = LittleLong( ds->fogNum ) + 1;

	lightmapNum = LittleLong( ds->lightmapNum );
	if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
		lightmapNum = R_GetLightmapCoords( lightmapNum, &lightmapX, &lightmapY );
	} else {
		lightmapX = lightmapY = 0.0f;
	}

	tr.lightmapOffset[0] = lightmapX;
	tr.lightmapOffset[1] = lightmapY;

	// get shader value
	surf->shader = ShaderForShaderNum( LittleLong( ds->shaderNum ), lightmapNum );

	numPoints = LittleLong( ds->numVerts );
	// Enemy Territory draws a planar surface of any size its compiler
	// wrote, bounded only by what one batch holds; the other profiles keep
	// Quake 3's cap.
	maxPoints = ri.gameId == COM_GAME_WOLFET ? SHADER_MAX_VERTEXES : MAX_FACE_POINTS;
	if (numPoints > maxPoints) {
		ri.Printf( PRINT_WARNING, "WARNING: MAX_FACE_POINTS exceeded: %i\n", numPoints);
		numPoints = maxPoints;
		surf->shader = tr.defaultShader;
	}

	numIndexes = LittleLong( ds->numIndexes );

	// Its vertices and indexes must lie inside their lumps before they size
	// the face and are read. The vertices are all the face declares, of
	// which one over the limit above keeps only the first.
	if ( !BSP_RangeInside( LittleLong( ds->firstVert ), LittleLong( ds->numVerts ), lumpVerts )
		|| !BSP_RangeInside( LittleLong( ds->firstIndex ), numIndexes, lumpIndexes ) ) {
		ri.Error( ERR_DROP, "ParseFace: surface %i has a bad vertex or index range",
			(int)( surf - s_worldData.surfaces ) );
	}

	// create the srfSurfaceFace_t
	sfaceSize = sizeof( *cv ) - sizeof( cv->points ) + sizeof( cv->points[0] ) * numPoints;
	ofsIndexes = sfaceSize;
	sfaceSize += sizeof( int ) * numIndexes;

	cv = ri.Hunk_Alloc( sfaceSize, h_low );
	cv->surfaceType = SF_FACE;
	cv->numPoints = numPoints;
	cv->numIndices = numIndexes;
	cv->ofsIndices = ofsIndexes;
#if defined( USE_LEGACY_DLIGHTS ) || defined( USE_PMLIGHT )
	ClearBounds( cv->bounds[0], cv->bounds[1] );
#endif

	verts += LittleLong( ds->firstVert );
	for ( i = 0 ; i < numPoints ; i++ ) {
		for ( j = 0 ; j < 3 ; j++ ) {
			cv->points[i][j] = LittleFloat( verts[i].xyz[j] );
		}
#if defined( USE_LEGACY_DLIGHTS ) || defined( USE_PMLIGHT )
		AddPointToBounds( cv->points[i], cv->bounds[0], cv->bounds[1] );
#endif
		for ( j = 0 ; j < 2 ; j++ ) {
			cv->points[i][3+j] = LittleFloat( verts[i].st[j] );
			cv->points[i][5+j] = LittleFloat( verts[i].lightmap[j] );
		}
		R_ColorShiftLightingBytes( verts[i].color.rgba, (byte *)&cv->points[i][7], qtrue );
		if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
			// adjust lightmap coords
			cv->points[i][5] = cv->points[i][5] * tr.lightmapScale[0] + lightmapX;
			cv->points[i][6] = cv->points[i][6] * tr.lightmapScale[1] + lightmapY;
		}
	}

	// ofsIndexes is kept in a local: the copy must not steer itself through
	// a field of the block it is filling.  An index is drawn straight out of
	// cv->points, so one outside a face cut to maxPoints above is pointed at
	// the first vertex.
	indexes += LittleLong( ds->firstIndex );
	for ( i = 0 ; i < numIndexes ; i++ ) {
		int index = LittleLong( indexes[ i ] );
		// as a triangle surface's, each names one of the face's vertices
		if ( !BSP_IndexInside( index, LittleLong( ds->numVerts ) ) ) {
			ri.Error( ERR_DROP, "Bad index in face surface" );
		}
		if ( index < 0 || index >= numPoints ) {
			index = 0;
		}
		((int *)((byte *)cv + ofsIndexes ))[i] = index;
	}

	indexes = (int*)((byte *) cv + cv->ofsIndices);

	// reorder certain indexes to avoid bug on intel gen 9.5 hardware/vulkan driver
	// can be observed on lun3dm5 map
	//if ( numIndexes >=6 && memcmp( indexes, idx_pattern, sizeof( idx_pattern ) ) == 0 ) {
	//	memcpy( indexes, idx_pattern2, sizeof( idx_pattern2 ) );
	//}

	if ( numIndexes >= 6 ) {
		qsort_idx( indexes, (numIndexes / 3) - 1 );
	}

	// take the plane information from the lightmap vector
	for ( i = 0 ; i < 3 ; i++ ) {
		cv->plane.normal[i] = LittleFloat( ds->lightmapVecs[2][i] );
	}

#ifdef USE_PMLIGHT
	if ( surf->shader->numUnfoggedPasses && surf->shader->lightingStage >= 0 ) {
		if ( fabsf( cv->plane.normal[0] ) < 0.01f && fabsf( cv->plane.normal[1] ) < 0.01f && fabsf( cv->plane.normal[2] ) < 0.01f ) {
			// Zero-normals case:
			// might happen if surface contains multiple non-coplanar faces for terrain simulation
			// like in 'Pyramid of the Magician', 'tvy-bench' or 'terrast' maps
			// which results in non-working new per-pixel dynamic lighting.
			// So we will try to regenerate normals and apply smooth shading
			// for normals that is shared between multiple faces.
			// It is not a big problem for incorrectly (negative) generated normals
			// because it is unlikely for shared ones and will result in the same non-working lighting.
			// Also we will NOT update existing face->plane.normal to avoid potential surface culling issues
			GenerateNormals( cv );
		}
	}
#endif

	for ( i = 0; i < 3; i++ ) {
		cv->plane.normal[i] = R_ClampDenorm( cv->plane.normal[i] );
	}

	cv->plane.dist = DotProduct( cv->points[0], cv->plane.normal );
	SetPlaneSignbits( &cv->plane );
	cv->plane.type = PlaneTypeForNormal( cv->plane.normal );

	surf->data = (surfaceType_t *)cv;
}


/*
===============
ParseMesh

`lumpVerts` is the map's vertex count.
===============
*/
static void ParseMesh( const dsurface_t *ds, const drawVert_t *verts, int lumpVerts, msurface_t *surf ) {
	srfGridMesh_t	*grid;
	int				i, j;
	int				width, height, numPoints;
	drawVert_t points[MAX_PATCH_SIZE*MAX_PATCH_SIZE];
	int				lightmapNum;
	float			lightmapX, lightmapY;
	vec3_t			bounds[2];
	vec3_t			tmpVec;
	static surfaceType_t	skipData = SF_SKIP;

	// get fog volume
	surf->fogIndex = LittleLong( ds->fogNum ) + 1;

	lightmapNum = LittleLong( ds->lightmapNum );
	if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
		lightmapNum = R_GetLightmapCoords( lightmapNum, &lightmapX, &lightmapY );
	} else {
		lightmapX = lightmapY = 0.0f;
	}

	tr.lightmapOffset[0] = lightmapX;
	tr.lightmapOffset[1] = lightmapY;

	// get shader value
	surf->shader = ShaderForShaderNum( LittleLong( ds->shaderNum ), lightmapNum );

	// we may have a nodraw surface, because they might still need to
	// be around for movement clipping
	if ( s_worldData.shaders[ LittleLong( ds->shaderNum ) ].surfaceFlags & SURF_NODRAW ) {
		surf->data = &skipData;
		return;
	}

	width = LittleLong( ds->patchWidth );
	height = LittleLong( ds->patchHeight );

	// Its control points must lie inside the vertex lump and fit the arrays
	// they are copied to, here and in R_SubdividePatchToGrid.
	if ( width < 1 || height < 1 || width > MAX_GRID_SIZE || height > MAX_GRID_SIZE
		|| width * height > MAX_PATCH_SIZE * MAX_PATCH_SIZE
		|| !BSP_RangeInside( LittleLong( ds->firstVert ), width * height, lumpVerts ) ) {
		ri.Error( ERR_DROP, "ParseMesh: surface %i has a bad size or vertex range",
			(int)( surf - s_worldData.surfaces ) );
	}

	verts += LittleLong( ds->firstVert );
	numPoints = width * height;
	for ( i = 0 ; i < numPoints ; i++ ) {
		for ( j = 0 ; j < 3 ; j++ ) {
			points[i].xyz[j] = LittleFloat( verts[i].xyz[j] );
			points[i].normal[j] = R_ClampDenorm( LittleFloat( verts[i].normal[j] ) );
		}
		for ( j = 0 ; j < 2 ; j++ ) {
			points[i].st[j] = LittleFloat( verts[i].st[j] );
			points[i].lightmap[j] = LittleFloat( verts[i].lightmap[j] );
		}
		R_ColorShiftLightingBytes( verts[i].color.rgba, points[i].color.rgba, qtrue );
		if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
			// adjust lightmap coords
			points[i].lightmap[0] = points[i].lightmap[0] * tr.lightmapScale[0] + lightmapX;
			points[i].lightmap[1] = points[i].lightmap[1] * tr.lightmapScale[1] + lightmapY;
		}
	}

	// pre-tesseleate
	grid = R_SubdividePatchToGrid( width, height, points );
	surf->data = (surfaceType_t *)grid;

	// copy the level of detail origin, which is the center
	// of the group of all curves that must subdivide the same
	// to avoid cracking
	for ( i = 0 ; i < 3 ; i++ ) {
		bounds[0][i] = LittleFloat( ds->lightmapVecs[0][i] );
		bounds[1][i] = LittleFloat( ds->lightmapVecs[1][i] );
	}
	VectorAdd( bounds[0], bounds[1], bounds[1] );
	VectorScale( bounds[1], 0.5f, grid->lodOrigin );
	VectorSubtract( bounds[0], grid->lodOrigin, tmpVec );
	grid->lodRadius = VectorLength( tmpVec );
}


/*
===============
ParseTriSurf

`lumpVerts` and `lumpIndexes` are the map's vertex and index counts.
===============
*/
static void ParseTriSurf( const dsurface_t *ds, const drawVert_t *verts, int lumpVerts, msurface_t *surf,
	int *indexes, int lumpIndexes ) {
	srfTriangles_t	*tri;
	int				i, j;
	int				numVerts, numIndexes;
	int				lightmapNum;
	float			lightmapX, lightmapY;

	// get fog volume
	surf->fogIndex = LittleLong( ds->fogNum ) + 1;

	lightmapNum = LittleLong( ds->lightmapNum );
	if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
		lightmapNum = R_GetLightmapCoords( lightmapNum, &lightmapX, &lightmapY );
	} else {
		lightmapX = lightmapY = 0.0f;
	}

	tr.lightmapOffset[0] = lightmapX;
	tr.lightmapOffset[1] = lightmapY;

	// get shader; Enemy Territory lights a triangle surface with its own
	// lightmap when its compiler gave it one, and so does Medal of Honor,
	// whose only triangle surfaces are the ones its world is built with:
	// terrain, with its patch's lightmap, and vertex-lit static models
	// (tr_mohaa_world.c)
	surf->shader = ShaderForShaderNum( LittleLong( ds->shaderNum ),
		ri.gameId == COM_GAME_WOLFET || ri.gameId == COM_GAME_MOHAA ? lightmapNum : LIGHTMAP_BY_VERTEX );

	numVerts = LittleLong( ds->numVerts );
	numIndexes = LittleLong( ds->numIndexes );

	// its vertices and indexes must lie inside their lumps before they size
	// the surface and are read
	if ( !BSP_RangeInside( LittleLong( ds->firstVert ), numVerts, lumpVerts )
		|| !BSP_RangeInside( LittleLong( ds->firstIndex ), numIndexes, lumpIndexes ) ) {
		ri.Error( ERR_DROP, "ParseTriSurf: surface %i has a bad vertex or index range",
			(int)( surf - s_worldData.surfaces ) );
	}

	tri = ri.Hunk_Alloc( sizeof( *tri ) + numVerts * sizeof( tri->verts[0] ) 
		+ numIndexes * sizeof( tri->indexes[0] ), h_low );
	tri->surfaceType = SF_TRIANGLES;
	tri->numVerts = numVerts;
	tri->numIndexes = numIndexes;
	tri->verts = (drawVert_t *)(tri + 1);
	tri->indexes = (int *)(tri->verts + tri->numVerts );

	surf->data = (surfaceType_t *)tri;

	// copy vertexes
	ClearBounds( tri->bounds[0], tri->bounds[1] );
	verts += LittleLong( ds->firstVert );
	for ( i = 0 ; i < numVerts ; i++ ) {
		for ( j = 0 ; j < 3 ; j++ ) {
			tri->verts[i].xyz[j] = LittleFloat( verts[i].xyz[j] );
			tri->verts[i].normal[j] = R_ClampDenorm( LittleFloat( verts[i].normal[j] ) );
		}
		AddPointToBounds( tri->verts[i].xyz, tri->bounds[0], tri->bounds[1] );
		for ( j = 0 ; j < 2 ; j++ ) {
			tri->verts[i].st[j] = LittleFloat( verts[i].st[j] );
			tri->verts[i].lightmap[j] = LittleFloat( verts[i].lightmap[j] );
		}

		// Medal of Honor's permanent decals keep their colours as the
		// scene's polygons do (tr_mohaa_world.c)
		if ( R_MOHAAStaticDecal( &s_worldData, surf ) ) {
			Com_Memcpy( tri->verts[i].color.rgba, verts[i].color.rgba, 4 );
		} else {
			R_ColorShiftLightingBytes( verts[i].color.rgba, tri->verts[i].color.rgba, qtrue );
		}
		if ( lightmapNum >= 0 && tr.mergeLightmaps ) {
			// adjust lightmap coords
			tri->verts[i].lightmap[0] = tri->verts[i].lightmap[0] * tr.lightmapScale[0] + lightmapX;
			tri->verts[i].lightmap[1] = tri->verts[i].lightmap[1] * tr.lightmapScale[1] + lightmapY;
		}
	}

	// copy indexes
	indexes += LittleLong( ds->firstIndex );
	for ( i = 0 ; i < numIndexes ; i++ ) {
		tri->indexes[i] = LittleLong( indexes[i] );
		if ( tri->indexes[i] < 0 || tri->indexes[i] >= numVerts ) {
			ri.Error( ERR_DROP, "Bad index in triangle surface" );
		}
	}
}


/*
===============
ParseFlare
===============
*/
static void ParseFlare( const dsurface_t *ds, const drawVert_t *verts, msurface_t *surf, int *indexes ) {
	srfFlare_t		*flare;
	int				i;

	// get fog volume
	surf->fogIndex = LittleLong( ds->fogNum ) + 1;

	// get shader
	surf->shader = ShaderForShaderNum( LittleLong( ds->shaderNum ), LIGHTMAP_BY_VERTEX );

	flare = ri.Hunk_Alloc( sizeof( *flare ), h_low );
	flare->surfaceType = SF_FLARE;

	surf->data = (surfaceType_t *)flare;

	for ( i = 0 ; i < 3 ; i++ ) {
		flare->origin[i] = LittleFloat( ds->lightmapOrigin[i] );
		flare->color[i] = LittleFloat( ds->lightmapVecs[0][i] );
		flare->normal[i] = R_ClampDenorm( LittleFloat( ds->lightmapVecs[2][i] ) );
	}
}


/*
=================
R_MergedWidthPoints

returns qtrue if there are grid points merged on a width edge
=================
*/
static qboolean R_MergedWidthPoints( const srfGridMesh_t *grid, int offset ) {
	int i, j;

	for (i = 1; i < grid->width-1; i++) {
		for (j = i + 1; j < grid->width-1; j++) {
			if ( fabs(grid->verts[i + offset].xyz[0] - grid->verts[j + offset].xyz[0]) > .1) continue;
			if ( fabs(grid->verts[i + offset].xyz[1] - grid->verts[j + offset].xyz[1]) > .1) continue;
			if ( fabs(grid->verts[i + offset].xyz[2] - grid->verts[j + offset].xyz[2]) > .1) continue;
			return qtrue;
		}
	}
	return qfalse;
}


/*
=================
R_MergedHeightPoints

returns qtrue if there are grid points merged on a height edge
=================
*/
static qboolean R_MergedHeightPoints( const srfGridMesh_t *grid, int offset ) {
	int i, j;

	for (i = 1; i < grid->height-1; i++) {
		for (j = i + 1; j < grid->height-1; j++) {
			if ( fabs(grid->verts[grid->width * i + offset].xyz[0] - grid->verts[grid->width * j + offset].xyz[0]) > .1) continue;
			if ( fabs(grid->verts[grid->width * i + offset].xyz[1] - grid->verts[grid->width * j + offset].xyz[1]) > .1) continue;
			if ( fabs(grid->verts[grid->width * i + offset].xyz[2] - grid->verts[grid->width * j + offset].xyz[2]) > .1) continue;
			return qtrue;
		}
	}
	return qfalse;
}


/*
=================
R_FixSharedVertexLodError_r

NOTE: never sync LoD through grid edges with merged points!

FIXME: write generalized version that also avoids cracks between a patch and one that meets half way?
=================
*/
static void R_FixSharedVertexLodError_r( int start, srfGridMesh_t *grid1 ) {
	int j, k, l, m, n, offset1, offset2, touch;
	srfGridMesh_t *grid2;

	for ( j = start; j < s_worldData.numsurfaces; j++ ) {
		//
		grid2 = (srfGridMesh_t *) s_worldData.surfaces[j].data;
		// if this surface is not a grid
		if ( grid2->surfaceType != SF_GRID ) continue;
		// if the LOD errors are already fixed for this patch
		if ( grid2->lodFixed == 2 ) continue;
		// grids in the same LOD group should have the exact same lod radius
		if ( grid1->lodRadius != grid2->lodRadius ) continue;
		// grids in the same LOD group should have the exact same lod origin
		if ( grid1->lodOrigin[0] != grid2->lodOrigin[0] ) continue;
		if ( grid1->lodOrigin[1] != grid2->lodOrigin[1] ) continue;
		if ( grid1->lodOrigin[2] != grid2->lodOrigin[2] ) continue;
		if ( !R_PatchBoundsOverlap( grid1->meshBounds, grid2->meshBounds ) ) continue;
		//
		touch = qfalse;
		for (n = 0; n < 2; n++) {
			//
			if (n) offset1 = (grid1->height-1) * grid1->width;
			else offset1 = 0;
			if (R_MergedWidthPoints(grid1, offset1)) continue;
			for (k = 1; k < grid1->width-1; k++) {
				for (m = 0; m < 2; m++) {

					if (m) offset2 = (grid2->height-1) * grid2->width;
					else offset2 = 0;
					if (R_MergedWidthPoints(grid2, offset2)) continue;
					for ( l = 1; l < grid2->width-1; l++) {
					//
						if ( fabs(grid1->verts[k + offset1].xyz[0] - grid2->verts[l + offset2].xyz[0]) > .1) continue;
						if ( fabs(grid1->verts[k + offset1].xyz[1] - grid2->verts[l + offset2].xyz[1]) > .1) continue;
						if ( fabs(grid1->verts[k + offset1].xyz[2] - grid2->verts[l + offset2].xyz[2]) > .1) continue;
						// ok the points are equal and should have the same lod error
						grid2->widthLodError[l] = grid1->widthLodError[k];
						touch = qtrue;
					}
				}
				for (m = 0; m < 2; m++) {

					if (m) offset2 = grid2->width-1;
					else offset2 = 0;
					if (R_MergedHeightPoints(grid2, offset2)) continue;
					for ( l = 1; l < grid2->height-1; l++) {
					//
						if ( fabs(grid1->verts[k + offset1].xyz[0] - grid2->verts[grid2->width * l + offset2].xyz[0]) > .1) continue;
						if ( fabs(grid1->verts[k + offset1].xyz[1] - grid2->verts[grid2->width * l + offset2].xyz[1]) > .1) continue;
						if ( fabs(grid1->verts[k + offset1].xyz[2] - grid2->verts[grid2->width * l + offset2].xyz[2]) > .1) continue;
						// ok the points are equal and should have the same lod error
						grid2->heightLodError[l] = grid1->widthLodError[k];
						touch = qtrue;
					}
				}
			}
		}
		for (n = 0; n < 2; n++) {
			//
			if (n) offset1 = grid1->width-1;
			else offset1 = 0;
			if (R_MergedHeightPoints(grid1, offset1)) continue;
			for (k = 1; k < grid1->height-1; k++) {
				for (m = 0; m < 2; m++) {

					if (m) offset2 = (grid2->height-1) * grid2->width;
					else offset2 = 0;
					if (R_MergedWidthPoints(grid2, offset2)) continue;
					for ( l = 1; l < grid2->width-1; l++) {
					//
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[0] - grid2->verts[l + offset2].xyz[0]) > .1) continue;
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[1] - grid2->verts[l + offset2].xyz[1]) > .1) continue;
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[2] - grid2->verts[l + offset2].xyz[2]) > .1) continue;
						// ok the points are equal and should have the same lod error
						grid2->widthLodError[l] = grid1->heightLodError[k];
						touch = qtrue;
					}
				}
				for (m = 0; m < 2; m++) {

					if (m) offset2 = grid2->width-1;
					else offset2 = 0;
					if (R_MergedHeightPoints(grid2, offset2)) continue;
					for ( l = 1; l < grid2->height-1; l++) {
					//
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[0] - grid2->verts[grid2->width * l + offset2].xyz[0]) > .1) continue;
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[1] - grid2->verts[grid2->width * l + offset2].xyz[1]) > .1) continue;
						if ( fabs(grid1->verts[grid1->width * k + offset1].xyz[2] - grid2->verts[grid2->width * l + offset2].xyz[2]) > .1) continue;
						// ok the points are equal and should have the same lod error
						grid2->heightLodError[l] = grid1->heightLodError[k];
						touch = qtrue;
					}
				}
			}
		}
		if (touch) {
			grid2->lodFixed = 2;
			R_FixSharedVertexLodError_r ( start, grid2 );
			//NOTE: this would be correct but makes things really slow
			//grid2->lodFixed = 1;
		}
	}
}


/*
=================
R_FixSharedVertexLodError

This function assumes that all patches in one group are nicely stitched together for the highest LoD.
If this is not the case this function will still do its job but won't fix the highest LoD cracks.
=================
*/
static void R_FixSharedVertexLodError( void ) {
	int i;
	srfGridMesh_t *grid1;

	for ( i = 0; i < s_worldData.numsurfaces; i++ ) {
		//
		grid1 = (srfGridMesh_t *) s_worldData.surfaces[i].data;
		// if this surface is not a grid
		if ( grid1->surfaceType != SF_GRID )
			continue;
		//
		if ( grid1->lodFixed )
			continue;
		//
		grid1->lodFixed = 2;
		// recursively fix other patches in the same LOD group
		R_FixSharedVertexLodError_r( i + 1, grid1);
	}
}


/*
===============
R_StitchPatches
===============
*/
static int R_StitchPatches( int grid1num, int grid2num ) {
	float *v1, *v2;
	srfGridMesh_t *grid1, *grid2;
	int k, l, m, n, offset1, offset2, row, column;

	grid1 = (srfGridMesh_t *) s_worldData.surfaces[grid1num].data;
	grid2 = (srfGridMesh_t *) s_worldData.surfaces[grid2num].data;
	for (n = 0; n < 2; n++) {
		//
		if (n) offset1 = (grid1->height-1) * grid1->width;
		else offset1 = 0;
		if (R_MergedWidthPoints(grid1, offset1))
			continue;
		for (k = 0; k < grid1->width-2; k += 2) {

			for (m = 0; m < 2; m++) {

				if ( grid2->width >= MAX_GRID_SIZE )
					break;
				if (m) offset2 = (grid2->height-1) * grid2->width;
				else offset2 = 0;
				for ( l = 0; l < grid2->width-1; l++) {
				//
					v1 = grid1->verts[k + offset1].xyz;
					v2 = grid2->verts[l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[k + 2 + offset1].xyz;
					v2 = grid2->verts[l + 1 + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[l + offset2].xyz;
					v2 = grid2->verts[l + 1 + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert column into grid2 right after column l
					if (m) row = grid2->height-1;
					else row = 0;
					grid2 = R_GridInsertColumn( grid2, l+1, row,
									grid1->verts[k + 1 + offset1].xyz, grid1->widthLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
			for (m = 0; m < 2; m++) {

				if (grid2->height >= MAX_GRID_SIZE)
					break;
				if (m) offset2 = grid2->width-1;
				else offset2 = 0;
				for ( l = 0; l < grid2->height-1; l++) {
					//
					v1 = grid1->verts[k + offset1].xyz;
					v2 = grid2->verts[grid2->width * l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[k + 2 + offset1].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[grid2->width * l + offset2].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert row into grid2 right after row l
					if (m) column = grid2->width-1;
					else column = 0;
					grid2 = R_GridInsertRow( grid2, l+1, column,
										grid1->verts[k + 1 + offset1].xyz, grid1->widthLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
		}
	}
	for (n = 0; n < 2; n++) {
		//
		if (n) offset1 = grid1->width-1;
		else offset1 = 0;
		if (R_MergedHeightPoints(grid1, offset1))
			continue;
		for (k = 0; k < grid1->height-2; k += 2) {
			for (m = 0; m < 2; m++) {

				if ( grid2->width >= MAX_GRID_SIZE )
					break;
				if (m) offset2 = (grid2->height-1) * grid2->width;
				else offset2 = 0;
				for ( l = 0; l < grid2->width-1; l++) {
				//
					v1 = grid1->verts[grid1->width * k + offset1].xyz;
					v2 = grid2->verts[l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[grid1->width * (k + 2) + offset1].xyz;
					v2 = grid2->verts[l + 1 + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[l + offset2].xyz;
					v2 = grid2->verts[(l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert column into grid2 right after column l
					if (m) row = grid2->height-1;
					else row = 0;
					grid2 = R_GridInsertColumn( grid2, l+1, row,
									grid1->verts[grid1->width * (k + 1) + offset1].xyz, grid1->heightLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
			for (m = 0; m < 2; m++) {

				if (grid2->height >= MAX_GRID_SIZE)
					break;
				if (m) offset2 = grid2->width-1;
				else offset2 = 0;
				for ( l = 0; l < grid2->height-1; l++) {
				//
					v1 = grid1->verts[grid1->width * k + offset1].xyz;
					v2 = grid2->verts[grid2->width * l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[grid1->width * (k + 2) + offset1].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[grid2->width * l + offset2].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert row into grid2 right after row l
					if (m) column = grid2->width-1;
					else column = 0;
					grid2 = R_GridInsertRow( grid2, l+1, column,
									grid1->verts[grid1->width * (k + 1) + offset1].xyz, grid1->heightLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
		}
	}
	for (n = 0; n < 2; n++) {
		//
		if (n) offset1 = (grid1->height-1) * grid1->width;
		else offset1 = 0;
		if (R_MergedWidthPoints(grid1, offset1))
			continue;
		for (k = grid1->width-1; k > 1; k -= 2) {

			for (m = 0; m < 2; m++) {

				if ( !grid2 || grid2->width >= MAX_GRID_SIZE )
					break;
				if (m) offset2 = (grid2->height-1) * grid2->width;
				else offset2 = 0;
				for ( l = 0; l < grid2->width-1; l++) {
				//
					v1 = grid1->verts[k + offset1].xyz;
					v2 = grid2->verts[l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[k - 2 + offset1].xyz;
					v2 = grid2->verts[l + 1 + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[l + offset2].xyz;
					v2 = grid2->verts[(l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert column into grid2 right after column l
					if (m) row = grid2->height-1;
					else row = 0;
					grid2 = R_GridInsertColumn( grid2, l+1, row,
										grid1->verts[k - 1 + offset1].xyz, grid1->widthLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
			for (m = 0; m < 2; m++) {

				if (!grid2 || grid2->height >= MAX_GRID_SIZE)
					break;
				if (m) offset2 = grid2->width-1;
				else offset2 = 0;
				for ( l = 0; l < grid2->height-1; l++) {
				//
					v1 = grid1->verts[k + offset1].xyz;
					v2 = grid2->verts[grid2->width * l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[k - 2 + offset1].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[grid2->width * l + offset2].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert row into grid2 right after row l
					if (m) column = grid2->width-1;
					else column = 0;
					grid2 = R_GridInsertRow( grid2, l+1, column,
										grid1->verts[k - 1 + offset1].xyz, grid1->widthLodError[k+1]);
					if (!grid2)
						break;
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
		}
	}
	for (n = 0; n < 2; n++) {
		//
		if (n) offset1 = grid1->width-1;
		else offset1 = 0;
		if (R_MergedHeightPoints(grid1, offset1))
			continue;
		for (k = grid1->height-1; k > 1; k -= 2) {
			for (m = 0; m < 2; m++) {

				if ( !grid2 || grid2->width >= MAX_GRID_SIZE )
					break;
				if (m) offset2 = (grid2->height-1) * grid2->width;
				else offset2 = 0;
				for ( l = 0; l < grid2->width-1; l++) {
				//
					v1 = grid1->verts[grid1->width * k + offset1].xyz;
					v2 = grid2->verts[l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[grid1->width * (k - 2) + offset1].xyz;
					v2 = grid2->verts[l + 1 + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[l + offset2].xyz;
					v2 = grid2->verts[(l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert column into grid2 right after column l
					if (m) row = grid2->height-1;
					else row = 0;
					grid2 = R_GridInsertColumn( grid2, l+1, row,
										grid1->verts[grid1->width * (k - 1) + offset1].xyz, grid1->heightLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
			for (m = 0; m < 2; m++) {

				if (!grid2 || grid2->height >= MAX_GRID_SIZE)
					break;
				if (m) offset2 = grid2->width-1;
				else offset2 = 0;
				for ( l = 0; l < grid2->height-1; l++) {
				//
					v1 = grid1->verts[grid1->width * k + offset1].xyz;
					v2 = grid2->verts[grid2->width * l + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;

					v1 = grid1->verts[grid1->width * (k - 2) + offset1].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) > .1)
						continue;
					if ( fabs(v1[1] - v2[1]) > .1)
						continue;
					if ( fabs(v1[2] - v2[2]) > .1)
						continue;
					//
					v1 = grid2->verts[grid2->width * l + offset2].xyz;
					v2 = grid2->verts[grid2->width * (l + 1) + offset2].xyz;
					if ( fabs(v1[0] - v2[0]) < .01 &&
							fabs(v1[1] - v2[1]) < .01 &&
							fabs(v1[2] - v2[2]) < .01)
						continue;
					//
					//ri.Printf( PRINT_ALL, "found highest LoD crack between two patches\n" );
					// insert row into grid2 right after row l
					if (m) column = grid2->width-1;
					else column = 0;
					grid2 = R_GridInsertRow( grid2, l+1, column,
										grid1->verts[grid1->width * (k - 1) + offset1].xyz, grid1->heightLodError[k+1]);
					grid2->lodStitched = qfalse;
					s_worldData.surfaces[grid2num].data = (void *) grid2;
					return qtrue;
				}
			}
		}
	}
	return qfalse;
}


/*
===============
R_TryStitchPatch

This function will try to stitch patches in the same LoD group together for the highest LoD.

Only single missing vertex cracks will be fixed.

Vertices will be joined at the patch side a crack is first found, at the other side
of the patch (on the same row or column) the vertices will not be joined and cracks
might still appear at that side.
===============
*/
static int R_TryStitchingPatch( int grid1num ) {
	int j, numstitches;
	srfGridMesh_t *grid1, *grid2;

	numstitches = 0;
	grid1 = (srfGridMesh_t *) s_worldData.surfaces[grid1num].data;
	for ( j = 0; j < s_worldData.numsurfaces; j++ ) {
		//
		grid2 = (srfGridMesh_t *) s_worldData.surfaces[j].data;
		// if this surface is not a grid
		if ( grid2->surfaceType != SF_GRID ) continue;
		// grids in the same LOD group should have the exact same lod radius
		if ( grid1->lodRadius != grid2->lodRadius ) continue;
		// grids in the same LOD group should have the exact same lod origin
		if ( grid1->lodOrigin[0] != grid2->lodOrigin[0] ) continue;
		if ( grid1->lodOrigin[1] != grid2->lodOrigin[1] ) continue;
		if ( grid1->lodOrigin[2] != grid2->lodOrigin[2] ) continue;
		if ( !R_PatchBoundsOverlap( grid1->meshBounds, grid2->meshBounds ) ) continue;
		//
		while (R_StitchPatches(grid1num, j))
		{
			numstitches++;
		}
	}
	return numstitches;
}


/*
===============
R_StitchAllPatches
===============
*/
static void R_StitchAllPatches( void ) {
	int i, stitched, numstitches;
	srfGridMesh_t *grid1;
#ifdef FNTECH3_RENDERER_PROFILE_H
	comProfileToken_t profStitch;
	R_ProfileBegin( &profStitch, COM_PROF_CAT_LOAD, "load.render.stitch_patches", "vk",
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif

	numstitches = 0;
	do
	{
		stitched = qfalse;
		for ( i = 0; i < s_worldData.numsurfaces; i++ ) {
			//
			grid1 = (srfGridMesh_t *) s_worldData.surfaces[i].data;
			// if this surface is not a grid
			if ( grid1->surfaceType != SF_GRID )
				continue;
			//
			if ( grid1->lodStitched )
				continue;
			//
			grid1->lodStitched = qtrue;
			stitched = qtrue;
			//
			numstitches += R_TryStitchingPatch( i );
		}
	}
	while (stitched);
	ri.Printf( PRINT_ALL, "stitched %d LoD cracks\n", numstitches );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profStitch, (uint32_t)numstitches, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
}


/*
===============
R_MovePatchSurfacesToHunk
===============
*/
static void R_MovePatchSurfacesToHunk( void ) {
	int i, j, k, n, size;
	srfGridMesh_t *grid, *hunkgrid;

	for ( i = 0; i < s_worldData.numsurfaces; i++ ) {
		//
		grid = (srfGridMesh_t *) s_worldData.surfaces[i].data;
		// if this surface is not a grid
		if ( grid->surfaceType != SF_GRID )
			continue;
		//
		n = grid->width * grid->height - 1;
		size = n * sizeof( drawVert_t ) + sizeof( *grid );

		for (j = 0; j < n; j++) {
			for (k = 0; k < 3; k++) {
				grid->verts[j].normal[k] = R_ClampDenorm( grid->verts[j].normal[k] );
			}
		}

		hunkgrid = ri.Hunk_Alloc( size, h_low );
		Com_Memcpy(hunkgrid, grid, size);

		hunkgrid->widthLodError = ri.Hunk_Alloc( grid->width * 4, h_low );
		Com_Memcpy( hunkgrid->widthLodError, grid->widthLodError, grid->width * 4 );

		hunkgrid->heightLodError = ri.Hunk_Alloc( grid->height * 4, h_low );
		Com_Memcpy( hunkgrid->heightLodError, grid->heightLodError, grid->height * 4 );

		R_FreeSurfaceGridMesh( grid );

		s_worldData.surfaces[i].data = (void *) hunkgrid;
	}
}


#include "../renderercommon/tr_wolfet_foliage_parse.h"

/*
===============
R_LoadSurfaces
===============
*/
static void R_LoadSurfaces( const lump_t *surfs, const lump_t *verts, const lump_t *indexLump ) {
	const dsurface_t *in;
	msurface_t	*out;
	const drawVert_t *dv;
	int			*indexes;
	int			count;
	int			numFaces, numMeshes, numTriSurfs, numFlares, numFoliage;
	int			i;
	int			lumpVerts, lumpIndexes;

	numFaces = 0;
	numMeshes = 0;
	numTriSurfs = 0;
	numFlares = 0;
	numFoliage = 0;

	in = (void *)(fileBase + surfs->fileofs);
	if (surfs->filelen % sizeof(*in))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	count = surfs->filelen / sizeof(*in);

	dv = (void *)(fileBase + verts->fileofs);
	if (verts->filelen % sizeof(*dv))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );

	indexes = (void *)(fileBase + indexLump->fileofs);
	if ( indexLump->filelen % sizeof(*indexes))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );

	lumpVerts = verts->filelen / (int)sizeof( *dv );
	lumpIndexes = indexLump->filelen / (int)sizeof( *indexes );

	out = ri.Hunk_Alloc( count * sizeof(*out), h_low );

	s_worldData.surfaces = out;
	s_worldData.numsurfaces = count;

	for ( i = 0 ; i < count ; i++, in++, out++ ) {
		switch ( LittleLong( in->surfaceType ) ) {
		case MST_PATCH:
			ParseMesh( in, dv, lumpVerts, out );
			numMeshes++;
			break;
		case MST_TRIANGLE_SOUP:
			ParseTriSurf( in, dv, lumpVerts, out, indexes, lumpIndexes );
			numTriSurfs++;
			break;
		case MST_PLANAR:
			ParseFace( in, dv, lumpVerts, out, indexes, lumpIndexes );
			numFaces++;
			break;
		case MST_FLARE:
			ParseFlare( in, dv, out, indexes );
			numFlares++;
			break;
		case MST_FOLIAGE:
			// Only Enemy Territory's maps carry foliage.
			if ( ri.gameId != COM_GAME_WOLFET ) {
				ri.Error( ERR_DROP, "Bad surfaceType %i", LittleLong( in->surfaceType ) );
			}
			ParseWolfETFoliage( in, dv, verts->filelen / (int)sizeof( *dv ), out,
				indexes, indexLump->filelen / (int)sizeof( *indexes ) );
			numFoliage++;
			break;
		default:
			ri.Error( ERR_DROP, "Bad surfaceType %i", LittleLong( in->surfaceType ) );
		}
	}

#ifdef PATCH_STITCHING
	R_StitchAllPatches();
#endif

	R_FixSharedVertexLodError();

#ifdef PATCH_STITCHING
	R_MovePatchSurfacesToHunk();
#endif

	ri.Printf( PRINT_ALL, "...loaded %d faces, %i meshes, %i trisurfs, %i flares\n", 
		numFaces, numMeshes, numTriSurfs, numFlares );
	if ( numFoliage ) {
		ri.Printf( PRINT_ALL, "...loaded %i foliage surfaces\n", numFoliage );
	}
}


/*
=================
R_LoadSubmodels
=================
*/
static void R_LoadSubmodels( const lump_t *l ) {
	const dmodel_t *in;
	bmodel_t	*out;
	int			i, j, count;

	in = (void *)(fileBase + l->fileofs);
	if (l->filelen % sizeof(*in))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	count = l->filelen / sizeof(*in);

	s_worldData.numBmodels = count;
	s_worldData.bmodels = out = ri.Hunk_Alloc( count * sizeof(*out), h_low );

	for ( i=0 ; i<count ; i++, in++, out++ ) {
		model_t *model;

		if ( !BSP_RangeInside( LittleLong( in->firstSurface ), LittleLong( in->numSurfaces ), s_worldData.numsurfaces ) ) {
			ri.Error( ERR_DROP, "R_LoadSubmodels: model %i has a bad surface range", i );
		}

		model = R_AllocModel();

		if ( model == NULL ) {
			ri.Error( ERR_DROP, "R_LoadSubmodels: R_AllocModel() failed" );
		}

		model->type = MOD_BRUSH;
		model->bmodel = out;
		Com_sprintf( model->name, sizeof( model->name ), "*%d", i );

		for (j=0 ; j<3 ; j++) {
			out->bounds[0][j] = LittleFloat (in->mins[j]);
			out->bounds[1][j] = LittleFloat (in->maxs[j]);
		}

		out->firstSurface = s_worldData.surfaces + LittleLong( in->firstSurface );
		out->numSurfaces = LittleLong( in->numSurfaces );

		// Enemy Territory keeps 1024 decals on the world and 128 on every
		// other brush model.
		if ( ri.gameId == COM_GAME_WOLFET ) {
			out->numWolfETDecals = i == 0 ? FN_WOLFET_MAX_WORLD_DECALS : FN_WOLFET_MAX_ENTITY_DECALS;
			out->wolfetDecals = ri.Hunk_Alloc( out->numWolfETDecals * sizeof( *out->wolfetDecals ), h_low );
		}
	}
}

/*
=================
R_LoadAdvertisements
=================
*/
static void R_LoadAdvertisements( const lump_t *l ) {
	const byte				*records;
	qlAdvertisement_t		*out;
	bmodel_t				*bmodel;
	int						count;
	int						i;
	int						j;
	int						modelNum;

	s_worldData.numAdvertisements = 0;
	s_worldData.advertisements = NULL;

	if ( !l->filelen ) {
		return;
	}

	if ( l->filelen % sizeof( qlBspAdvertisementDisk_t ) ) {
		ri.Error( ERR_DROP, "R_LoadAdvertisements: funny lump size\n" );
	}

	count = l->filelen / sizeof( qlBspAdvertisementDisk_t );
	if ( count >= MAX_MAP_ADVERTISEMENTS ) {
		ri.Error( ERR_DROP, "R_LoadAdvertisements: number of advertisements exceeds level limit.\n" );
	}

	records = fileBase + l->fileofs;
	out = ri.Hunk_Alloc( count * sizeof( *out ), h_low );
	s_worldData.advertisements = out;

	for ( i = 0; i < count; i++ ) {
		qlBspAdvertisementDisk_t record;
		const qlBspAdvertisementDisk_t *in = &record;

		Com_Memcpy( &record, records + i * sizeof( record ), sizeof( record ) );
		if ( !QLBSP_ParseAdvertisementModel( in->model, &modelNum ) ) {
			modelNum = -1;
		}
		if ( !QLBSP_AdvertisementGeometryFinite( in ) ) {
			ri.Printf( PRINT_DEVELOPER,
				"cell ID %d has non-finite advertisement geometry. It has been ignored.\n",
				LittleLong( in->cellId ) );
			continue;
		}
		if ( modelNum < 0 || modelNum >= s_worldData.numBmodels ) {
			bmodel = NULL;
		} else {
			bmodel = &s_worldData.bmodels[modelNum];
		}

		if ( !bmodel ) {
			ri.Printf( PRINT_DEVELOPER,
				"cell ID %d has no brush model. It has been ignored.\n",
				LittleLong( in->cellId ) );
			continue;
		}

		if ( bmodel->numSurfaces > 1 ) {
			ri.Printf( PRINT_DEVELOPER,
				"cell ID %d has multiple surfaces. It has been ignored.\n",
				LittleLong( in->cellId ) );
			continue;
		}

		out[s_worldData.numAdvertisements].cellId = LittleLong( in->cellId );
		out[s_worldData.numAdvertisements].bmodel = bmodel;
		VectorAdd( bmodel->bounds[0], bmodel->bounds[1], out[s_worldData.numAdvertisements].center );
		VectorScale( out[s_worldData.numAdvertisements].center, 0.5f, out[s_worldData.numAdvertisements].center );
		for ( j = 0; j < 3; j++ ) {
			out[s_worldData.numAdvertisements].normal[j] = LittleFloat( in->normal[j] );
		}
		for ( j = 0; j < 4; j++ ) {
			out[s_worldData.numAdvertisements].points[j][0] = LittleFloat( in->points[j][0] );
			out[s_worldData.numAdvertisements].points[j][1] = LittleFloat( in->points[j][1] );
			out[s_worldData.numAdvertisements].points[j][2] = LittleFloat( in->points[j][2] );
		}
		out[s_worldData.numAdvertisements].cullState = CULL_OUT;
		out[s_worldData.numAdvertisements].occlusionQueryIds[0] = 0;
		out[s_worldData.numAdvertisements].occlusionQueryIds[1] = 0;
		out[s_worldData.numAdvertisements].queryListIndex = -1;
		out[s_worldData.numAdvertisements].viewArea = 0;
		out[s_worldData.numAdvertisements].projectedNormalX = 0.0f;
		out[s_worldData.numAdvertisements].projectedNormalY = 0.0f;
		out[s_worldData.numAdvertisements].sourceIndex = i;

		s_worldData.numAdvertisements++;
	}
}



//==================================================================

/*
=================
R_SetParent
=================
*/
static void R_SetParent( mnode_t *node, mnode_t *parent )
{
	node->parent = parent;
	if ( node->contents != CONTENTS_NODE )
		return;
	R_SetParent( node->children[0], node );
	R_SetParent( node->children[1], node );
}


typedef struct {
	int planeNum;
	int nodeIndex;
} nodePlaneRef_t;

static int R_CompareNodePlaneRef( const void *a, const void *b ) {
	const nodePlaneRef_t *pa = (const nodePlaneRef_t *)a;
	const nodePlaneRef_t *pb = (const nodePlaneRef_t *)b;
	if ( pa->planeNum < pb->planeNum ) {
		return -1;
	}
	if ( pa->planeNum > pb->planeNum ) {
		return 1;
	}
	return ( pa->nodeIndex < pb->nodeIndex ) ? -1 : ( pa->nodeIndex > pb->nodeIndex ? 1 : 0 );
}


/*
=================
R_LoadNodesAndLeafs
=================
*/
static void R_LoadNodesAndLeafs( const lump_t *nodeLump, const lump_t *leafLump, const lump_t *planeLump ) {
	int			i, j, p;
	const dnode_t		*in, *inNodes;
	const dplane_t		*inPlanes;
	dleaf_t		*inLeaf;
	mnode_t 	*out;
	int			numNodes, numLeafs, numRawPlanes;
	int			node, child;
	void		*scratch;
	bspTreeFault_t	fault;

	inNodes = in = (void *)(fileBase + nodeLump->fileofs);
	if (nodeLump->filelen % sizeof(dnode_t) ||
		leafLump->filelen % sizeof(dleaf_t) ||
		planeLump->filelen % sizeof(dplane_t) ) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	numNodes = nodeLump->filelen / sizeof(dnode_t);
	numLeafs = leafLump->filelen / sizeof(dleaf_t);
	numRawPlanes = planeLump->filelen / sizeof(dplane_t);
	inPlanes = (const dplane_t *)(fileBase + planeLump->fileofs);

	out = ri.Hunk_Alloc ( (numNodes + numLeafs) * sizeof(*out), h_low);	

	s_worldData.nodes = out;
	s_worldData.numnodes = numNodes + numLeafs;
	s_worldData.numDecisionNodes = numNodes;

	// load nodes
	for ( i=0 ; i<numNodes; i++, in++, out++)
	{
		for (j=0 ; j<3 ; j++)
		{
			out->mins[j] = LittleLong (in->mins[j]);
			out->maxs[j] = LittleLong (in->maxs[j]);
		}
	
		p = LittleLong(in->planeNum);
		if ( !BSP_IndexInside( p, numRawPlanes ) ) {
			ri.Error( ERR_DROP, "%s(): node %i has a bad plane in %s", __func__, i, s_worldData.name );
		}

		out->contents = CONTENTS_NODE;	// differentiate from leafs

		for (j=0 ; j<2 ; j++)
		{
			p = LittleLong (in->children[j]);
			if ( !BSP_ChildInside( p, numNodes, numLeafs ) ) {
				ri.Error( ERR_DROP, "%s(): node %i has a bad child in %s", __func__, i, s_worldData.name );
			}
			if (p >= 0)
				out->children[j] = s_worldData.nodes + p;
			else
				out->children[j] = s_worldData.nodes + numNodes + (-1 - p);
		}
	}
	
	// load leafs
	inLeaf = (void *)(fileBase + leafLump->fileofs);
	for ( i=0 ; i<numLeafs ; i++, inLeaf++, out++)
	{
		for (j=0 ; j<3 ; j++)
		{
			out->mins[j] = LittleLong (inLeaf->mins[j]);
			out->maxs[j] = LittleLong (inLeaf->maxs[j]);
		}

		out->cluster = LittleLong(inLeaf->cluster);
		out->area = LittleLong(inLeaf->area);

		// the area picks a bit of the scene's area mask, and the surfaces are
		// a range of the leaf surfaces
		if ( !BSP_LeafAreaValid( out->area ) || !BSP_LeafClusterValid( out->cluster )
			|| !BSP_RangeInside( LittleLong( inLeaf->firstLeafSurface ), LittleLong( inLeaf->numLeafSurfaces ),
				s_worldData.nummarksurfaces ) ) {
			ri.Error( ERR_DROP, "%s(): leaf %i has a bad area, cluster or surface range in %s",
				__func__, i, s_worldData.name );
		}

		if ( out->cluster >= s_worldData.numClusters ) {
			s_worldData.numClusters = out->cluster + 1;
		}

		out->firstmarksurface = s_worldData.marksurfaces +
			LittleLong(inLeaf->firstLeafSurface);
		out->nummarksurfaces = LittleLong(inLeaf->numLeafSurfaces);
	}	

	// every descent of the tree from node 0 must end, R_SetParent's first
	scratch = ri.Hunk_AllocateTempMemory( BSP_NodeTreeScratchSize( numNodes ) );
	fault = BSP_NodeTreeFault( inNodes, numNodes, numLeafs, scratch,
		&node, &child );
	ri.Hunk_FreeTempMemory( scratch );
	if ( fault != BSP_TREE_VALID ) {
		ri.Error( ERR_DROP, "%s(): child %i of node %i %s in %s", __func__, child, node,
			BSP_NodeTreeFaultText( fault ), s_worldData.name );
	}

	// Only planes referenced by BSP decision nodes survive map load in the
	// renderer; compacting them avoids keeping millions of collision-only
	// brush planes on the permanent hunk.
	if ( numNodes > 0 ) {
		nodePlaneRef_t *planeRefs;
		cplane_t *planesOut;
		int uniquePlanes;
		int prevPlaneNum;
		int outIdx;

		planeRefs = (nodePlaneRef_t *)ri.Hunk_AllocateTempMemory( numNodes * (int)sizeof( *planeRefs ) );
		for ( i = 0; i < numNodes; i++ ) {
			planeRefs[i].planeNum = LittleLong( inNodes[i].planeNum );
			planeRefs[i].nodeIndex = i;
		}
		qsort( planeRefs, (size_t)numNodes, sizeof( *planeRefs ), R_CompareNodePlaneRef );

		uniquePlanes = 0;
		prevPlaneNum = -1;
		for ( i = 0; i < numNodes; i++ ) {
			if ( planeRefs[i].planeNum != prevPlaneNum ) {
				prevPlaneNum = planeRefs[i].planeNum;
				uniquePlanes++;
			}
		}

		planesOut = ri.Hunk_Alloc( uniquePlanes * (int)sizeof( *planesOut ), h_low );
		s_worldData.planes = planesOut;
		s_worldData.numplanes = uniquePlanes;

		outIdx = -1;
		prevPlaneNum = -1;
		for ( i = 0; i < numNodes; i++ ) {
			if ( planeRefs[i].planeNum != prevPlaneNum ) {
				const dplane_t *srcPlane;
				cplane_t *dstPlane;
				int bits = 0;

				prevPlaneNum = planeRefs[i].planeNum;
				outIdx++;
				srcPlane = &inPlanes[prevPlaneNum];
				dstPlane = &planesOut[outIdx];
				for ( j = 0; j < 3; j++ ) {
					dstPlane->normal[j] = LittleFloat( srcPlane->normal[j] );
					if ( dstPlane->normal[j] < 0 ) {
						bits |= 1 << j;
					}
				}
				dstPlane->dist = LittleFloat( srcPlane->dist );
				dstPlane->type = PlaneTypeForNormal( dstPlane->normal );
				dstPlane->signbits = (byte)bits;
			}
			s_worldData.nodes[planeRefs[i].nodeIndex].plane = &planesOut[outIdx];
		}

		ri.Hunk_FreeTempMemory( planeRefs );
	} else {
		s_worldData.planes = NULL;
		s_worldData.numplanes = 0;
	}

	// chain descendants
	R_SetParent (s_worldData.nodes, NULL);
}

//=============================================================================


/*
=================
R_ReplaceShaders

replaces some buggy map shaders
=================
*/
static void R_ReplaceMapShaders( dshader_t *out, int count ) 
{
	if ( Q_stricmp( s_worldData.baseName, "mapel4b" ) == 0 && count == 86 ) {
		if ( crc32_buffer( (const byte*)out, count*sizeof(*out) ) == 0x1593623C ) {
			if ( strcmp( out[72].shader, "textures/mapel4/crate1_top3" ) == 0 ) {
				strcpy( out[72].shader, "textures/mapel4/crate1_top2" );
			}
		}
	}
}


/*
=================
R_LoadShaders
=================
*/
static void R_LoadShaders( const lump_t *l ) {
	int		i, count;
	dshader_t	*in, *out;
	
	in = (void *)(fileBase + l->fileofs);
	if (l->filelen % sizeof(*in))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	count = l->filelen / sizeof(*in);
	out = ri.Hunk_Alloc ( count*sizeof(*out), h_low );

	s_worldData.shaders = out;
	s_worldData.numShaders = count;

	Com_Memcpy( out, in, count*sizeof(*out) );

	R_ReplaceMapShaders( out, count );

	for ( i=0 ; i<count ; i++ ) {
		out[i].surfaceFlags = LittleLong( out[i].surfaceFlags );
		out[i].contentFlags = LittleLong( out[i].contentFlags );
	}
}


/*
=================
R_LoadMarksurfaces
=================
*/
static void R_LoadMarksurfaces( const lump_t *l )
{	
	int		i, j, count;
	int		*in;
	msurface_t **out;
	
	in = (void *)(fileBase + l->fileofs);
	if (l->filelen % sizeof(*in))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	count = l->filelen / sizeof(*in);
	out = ri.Hunk_Alloc ( count*sizeof(*out), h_low);

	s_worldData.marksurfaces = out;
	s_worldData.nummarksurfaces = count;

	for ( i=0 ; i<count ; i++)
	{
		j = LittleLong(in[i]);
		if ( !BSP_IndexInside( j, s_worldData.numsurfaces ) ) {
			ri.Error( ERR_DROP, "%s(): leaf surface %i names a bad surface in %s", __func__, i, s_worldData.name );
		}
		out[i] = s_worldData.surfaces + j;
	}
}


/*
=================
R_LoadPlanes
=================
*/
static	void R_LoadPlanes( const lump_t *l ) {
	if (l->filelen % sizeof(dplane_t))
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );

	// Node planes are compacted in R_LoadNodesAndLeafs() and fog planes are read
	// directly from LUMP_PLANES in R_LoadFogs().
	s_worldData.planes = NULL;
	s_worldData.numplanes = 0;
}


/*
=================
R_PreLoadFogs
=================
*/
static void R_PreLoadFogs( const lump_t *l ) {
	if ( l->filelen % sizeof( dfog_t ) ) {
		tr.numFogs = 0;
	} else {
		tr.numFogs = l->filelen / sizeof( dfog_t );
	}
}


/*
=================
R_LoadFogs
=================
*/
static void R_LoadFogs( const lump_t *l, const lump_t *brushesLump, const lump_t *sidesLump, const lump_t *planesLump ) {
	int			i, n;
	fog_t		*out;
	const dfog_t		*fogs;
	const dbrush_t 	*brushes, *brush;
	const dbrushside_t	*sides;
	const dplane_t		*planes;
	int			count, brushesCount, sidesCount, planesCount;
	int			sideNum;
	int			planeNum;
	shader_t	*shader;
	float		d;
	int			firstSide;
	vec3_t		fogColor;

	fogs = (void *)(fileBase + l->fileofs);
	if (l->filelen % sizeof(*fogs)) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	count = l->filelen / sizeof(*fogs);

	// create fog structures for them
	s_worldData.numfogs = count + 1;
	s_worldData.fogs = ri.Hunk_Alloc( s_worldData.numfogs*sizeof(*out), h_low);
	out = s_worldData.fogs + 1;

	if ( !count ) {
		return;
	}

	brushes = (void *)(fileBase + brushesLump->fileofs);
	if (brushesLump->filelen % sizeof(*brushes)) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	brushesCount = brushesLump->filelen / sizeof(*brushes);

	sides = (void *)(fileBase + sidesLump->fileofs);
	if (sidesLump->filelen % sizeof(*sides)) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	sidesCount = sidesLump->filelen / sizeof(*sides);

	planes = (void *)(fileBase + planesLump->fileofs);
	if (planesLump->filelen % sizeof(*planes)) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	planesCount = planesLump->filelen / sizeof(*planes);

	for ( i=0 ; i<count ; i++, fogs++) {
		out->originalBrushNumber = LittleLong( fogs->brushNum );

		if ( out->originalBrushNumber == -1 ) {
			// A fog volume with no brush of its own covers the whole world.
			// Enemy Territory compiles exactly one of these per map and lets a
			// module retune it; reading -1 as a brush index refuses the map.
			VectorSet( out->bounds[0], MIN_WORLD_COORD, MIN_WORLD_COORD, MIN_WORLD_COORD );
			VectorSet( out->bounds[1], MAX_WORLD_COORD, MAX_WORLD_COORD, MAX_WORLD_COORD );
			firstSide = 0;
		} else {
			if ( (unsigned)out->originalBrushNumber >= brushesCount ) {
				ri.Error( ERR_DROP, "fog brushNumber out of range" );
			}
			brush = brushes + out->originalBrushNumber;

			firstSide = LittleLong( brush->firstSide );

			// the six axial sides, and the planes that give the bounds
			if ( !BSP_RangeInside( firstSide, 6, sidesCount ) ) {
				ri.Error( ERR_DROP, "fog brush sideNumber out of range" );
			}
			for ( sideNum = firstSide; sideNum < firstSide + 6; sideNum++ ) {
				if ( !BSP_IndexInside( LittleLong( sides[ sideNum ].planeNum ), planesCount ) ) {
					ri.Error( ERR_DROP, "fog brush side planeNum out of range" );
				}
			}

			// brushes are always sorted with the axial sides first
			sideNum = firstSide + 0;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[0][0] = -LittleFloat( planes[ planeNum ].dist );

			sideNum = firstSide + 1;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[1][0] = LittleFloat( planes[ planeNum ].dist );

			sideNum = firstSide + 2;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[0][1] = -LittleFloat( planes[ planeNum ].dist );

			sideNum = firstSide + 3;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[1][1] = LittleFloat( planes[ planeNum ].dist );

			sideNum = firstSide + 4;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[0][2] = -LittleFloat( planes[ planeNum ].dist );

			sideNum = firstSide + 5;
			planeNum = LittleLong( sides[ sideNum ].planeNum );
			out->bounds[1][2] = LittleFloat( planes[ planeNum ].dist );
		}

		// get information from the shader for fog parameters
		shader = R_FindShader( fogs->shader, LIGHTMAP_NONE, qtrue );
	
		VectorCopy( shader->fogParms.color, fogColor );

		if ( r_mapGreyScale->value > 0 ) {
			float luminance;
			luminance = LUMA( fogColor[0], fogColor[1], fogColor[2] );
			fogColor[0] = LERP( fogColor[0], luminance, r_mapGreyScale->value );
			fogColor[1] = LERP( fogColor[1], luminance, r_mapGreyScale->value );
			fogColor[2] = LERP( fogColor[2], luminance, r_mapGreyScale->value );
		}

		out->parms = shader->fogParms;
		if ( ( ri.gameId == COM_GAME_QUAKE3 || ri.gameId == COM_GAME_QUAKE3_IHV ) && out->parms.ihv.enabled && !s_worldData.q3IHVFog ) {
			s_worldData.q3IHVFog = qtrue;
			ri.Printf( PRINT_ALL, "IHV vertex fog: using classic dynamic lighting\n" );
		}

		{
			const float scale = ( ri.gameId == COM_GAME_QUAKE3 || ri.gameId == COM_GAME_QUAKE3_IHV ) && out->parms.ihv.enabled ? 1.0f : tr.identityLight;
			out->colorInt.rgba[0] = ( fogColor[0] * scale ) * 255.0f;
			out->colorInt.rgba[1] = ( fogColor[1] * scale ) * 255.0f;
			out->colorInt.rgba[2] = ( fogColor[2] * scale ) * 255.0f;
		}
		out->colorInt.rgba[3] = 255;

		for ( n = 0; n < 4; n++ )
			out->color[ n ] = (float) out->colorInt.rgba[ n ] / 255.0f;

		d = shader->fogParms.depthForOpaque < 1 ? 1 : shader->fogParms.depthForOpaque;
		out->tcScale = 1.0f / ( d * 8 );

		// Remember what the map authored for the world-covering volume, so a
		// module can send the fog back to it.
		if ( out->originalBrushNumber == -1 ) {
			FnWolfET_GlobalFogAuthored( &s_worldData.wolfetGlobalFog,
				(int)( out - s_worldData.fogs ), shader->fogParms.color,
				shader->fogParms.depthForOpaque );
		}

		// set the gradient vector
		sideNum = LittleLong( fogs->visibleSide );
		// Q3Test's fog shader names the visible face: +z (5) above zero, -z
		// (4) below and none at zero (fogParms' fifth value, 1.02 0x442f90).
		if ( ri.gameId == COM_GAME_Q3TEST ) {
			sideNum = shader->fogParms.q3testType > 0 ? 5 : shader->fogParms.q3testType < 0 ? 4 : -1;
		}

		if ( sideNum == -1 ) {
			out->hasSurface = qfalse;
		} else {
			int sideOffset = firstSide + sideNum;
			if ( (unsigned)sideOffset >= sidesCount ) {
				ri.Printf( PRINT_WARNING, "bad fog side offset %i\n", sideOffset );
				out->hasSurface = qfalse;
			} else if ( !BSP_IndexInside( LittleLong( sides[ sideOffset ].planeNum ), planesCount ) ) {
				ri.Printf( PRINT_WARNING, "bad fog side plane %i\n", LittleLong( sides[ sideOffset ].planeNum ) );
				out->hasSurface = qfalse;
			} else {
				out->hasSurface = qtrue;
				planeNum = LittleLong( sides[ sideOffset ].planeNum );
				out->surface[0] = -LittleFloat( planes[ planeNum ].normal[0] );
				out->surface[1] = -LittleFloat( planes[ planeNum ].normal[1] );
				out->surface[2] = -LittleFloat( planes[ planeNum ].normal[2] );
				out->surface[3] = -LittleFloat( planes[ planeNum ].dist );
			}
		}

		out++;
	}

}


/*
================
R_LoadLightGrid
================
*/
static void R_LoadLightGrid( const lump_t *l ) {
	int		i;
	vec3_t	maxs;
	int		numGridPoints;
	world_t	*w;
	float	*wMins, *wMaxs;

	w = &s_worldData;

	w->lightGridInverseSize[0] = 1.0f / w->lightGridSize[0];
	w->lightGridInverseSize[1] = 1.0f / w->lightGridSize[1];
	w->lightGridInverseSize[2] = 1.0f / w->lightGridSize[2];

	wMins = w->bmodels[0].bounds[0];
	wMaxs = w->bmodels[0].bounds[1];

	for ( i = 0 ; i < 3 ; i++ ) {
		w->lightGridOrigin[i] = w->lightGridSize[i] * ceil( wMins[i] / w->lightGridSize[i] );
		maxs[i] = w->lightGridSize[i] * floor( wMaxs[i] / w->lightGridSize[i] );
		w->lightGridBounds[i] = (maxs[i] - w->lightGridOrigin[i])/w->lightGridSize[i] + 1;
	}

	numGridPoints = w->lightGridBounds[0] * w->lightGridBounds[1] * w->lightGridBounds[2];

	// BSP 44 (Q3Test 1.02-1.05) has no light grid; its entities take the
	// no-grid light, as 1.06-1.08 do without one (docs/fntech3/Q3TEST.md).
	if ( l->filelen == 0 && ri.gameId == COM_GAME_Q3TEST ) {
		w->lightGridData = NULL;
		return;
	}
	if ( l->filelen != numGridPoints * 8 ) {
		ri.Printf( PRINT_WARNING, "WARNING: light grid mismatch\n" );
		w->lightGridData = NULL;
		return;
	}

	w->lightGridData = ri.Hunk_Alloc( l->filelen, h_low );
	Com_Memcpy( w->lightGridData, (void *)(fileBase + l->fileofs), l->filelen );

	// deal with overbright bits
	for ( i = 0 ; i < numGridPoints ; i++ ) {
		R_ColorShiftLightingBytes( &w->lightGridData[i*8], &w->lightGridData[i*8], qfalse );
		R_ColorShiftLightingBytes( &w->lightGridData[i*8+3], &w->lightGridData[i*8+3], qfalse );
	}
}


/*
================
R_LoadEntities
================
*/
static void R_LoadEntities( const lump_t *l ) {
	const char *p, *token, *s;
	char keyname[MAX_TOKEN_CHARS];
	char value[MAX_TOKEN_CHARS], *v[3];
	world_t	*w;

	w = &s_worldData;
	s_jkaDistanceCull = ri.gameId == COM_GAME_JKA_MP ? FN_JKA_DEFAULT_DISTANCE_CULL : 0.0f;
	w->lightGridSize[0] = 64;
	w->lightGridSize[1] = 64;
	w->lightGridSize[2] = 128;

	p = (const char *)(fileBase + l->fileofs);

	// Alice's lens-flare sun belongs to the level that names one
	if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) ) {
		R_AliceSetSunFlare( NULL );
	}
	// and so does Medal of Honor's, whose worldspawn gives a direction
	if ( ri.gameId == COM_GAME_MOHAA ) {
		R_MOHAABeginSunKeys();
	}

	// store for reference by the cgame
	w->entityString = ri.Hunk_Alloc( l->filelen + 1, h_low );
	strcpy( w->entityString, p );
	w->entityParsePoint = w->entityString;

	token = COM_ParseExt( &p, qtrue );
	if (*token != '{') {
		return;
	}

	// only parse the world spawn
	while ( 1 ) {	
		// parse key
		token = COM_ParseExt( &p, qtrue );

		if ( !*token || *token == '}' ) {
			break;
		}
		Q_strncpyz(keyname, token, sizeof(keyname));

		// parse value
		token = COM_ParseExt( &p, qtrue );

		if ( ri.gameId == COM_GAME_JKA_MP && !Q_stricmp( keyname, "distanceCull" ) ) {
			if ( !FnJKA_ParseDistanceCull( token, &s_jkaDistanceCull ) )
				ri.Error( ERR_DROP, "Jedi Academy worldspawn has invalid distanceCull '%s'", token );
			continue;
		}

		if ( !*token || *token == '}' ) {
			break;
		}
		Q_strncpyz(value, token, sizeof(value));

		// check for remapping of shaders for vertex lighting
		s = "vertexremapshader";
		if (!Q_strncmp(keyname, s, strlen(s)) ) {
			char *vs = strchr(value, ';');
			if (!vs) {
				ri.Printf( PRINT_WARNING, "WARNING: no semi colon in vertexshaderremap '%s'\n", value );
				break;
			}
			*vs++ = '\0';
			if ( r_vertexLight->integer ) {
				RE_RemapShader(value, s, "0");
			}
			continue;
		}
		// check for remapping of shaders
		s = "remapshader";
		if (!Q_strncmp(keyname, s, (int)strlen(s)) ) {
			char *vs = strchr(value, ';');
			if (!vs) {
				ri.Printf( PRINT_WARNING, "WARNING: no semi colon in shaderremap '%s'\n", value );
				break;
			}
			*vs++ = '\0';
			RE_RemapShader(value, s, "0");
			continue;
		}
		// Alice's worldspawn places the sun its lens flare draws, in the
		// level or seen through its sky portal; the names are matched
		// exactly (alice.exe 0x004ac53a..0x004ac5f8)
		if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) && !strcmp( keyname, "sunflare" ) ) {
			vec3_t sun = { 0.0f, 0.0f, 0.0f };
			(void)sscanf( value, "%f %f %f", &sun[0], &sun[1], &sun[2] );
			R_AliceSetSunFlare( sun );
			continue;
		}
		if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) && !strcmp( keyname, "sunflare_inportalsky" ) ) {
			if ( atof( value ) != 0.0 ) {
				R_AliceSetSunFlareInPortalSky();
			}
			continue;
		}
		if ( ri.gameId == COM_GAME_MOHAA && R_MOHAASunKey( keyname, value ) ) {
			continue;
		}
		// check for a different grid size
		if (!Q_stricmp(keyname, "gridsize")) {
			//sscanf(value, "%f %f %f", &w->lightGridSize[0], &w->lightGridSize[1], &w->lightGridSize[2] );
			Com_Split( value, v, 3, ' ' );
			w->lightGridSize[0] = Q_atof( v[0] );
			w->lightGridSize[1] = Q_atof( v[1] );
			w->lightGridSize[2] = Q_atof( v[2] );
			continue;
		}
	}

	if ( ri.gameId == COM_GAME_MOHAA ) {
		R_MOHAAEndSunKeys();
	}
}


/* Actual limit of the completed Academy MP world. */
qboolean RE_GetJKADistanceCull( float *distance ) {
	if ( !distance || ri.gameId != COM_GAME_JKA_MP || !tr.registered
		|| !s_jkaDistanceCullReady || tr.world != &s_worldData
		|| !FnJKA_DistanceCullValid( s_jkaDistanceCull ) ) return qfalse;
	*distance = s_jkaDistanceCull;
	return qtrue;
}

/* Academy's zoom fog (cgame import 216) belongs to the loaded world, whose
 * load clears it; retail keeps the word across maps (jamp.exe 0x100d830). */
void RE_SetJKARangedFog( float range ) {
	if ( ri.gameId != COM_GAME_JKA_MP || !tr.world || tr.world != &s_worldData || !isfinite( range ) ) return;
	s_worldData.jkaRangedFog = range;
}

/*
=================
RE_GetEntityToken
=================
*/
qboolean RE_GetEntityToken( char *buffer, int size ) {
	const char	*s;

	/* Retail 0x490f30 resets on -1 without touching the buffer; at EOF
	 * it returns false without Quake III's automatic iterator rewind. */
	if ( ri.gameId == COM_GAME_JKA_MP ) {
		if ( !tr.registered || !s_jkaDistanceCullReady || tr.world != &s_worldData )
			ri.Error( ERR_DROP, "Academy entity tokens require a completed Fn world" );
		if ( size == -1 ) {
			s_worldData.entityParsePoint = s_worldData.entityString;
			return qtrue;
		}
		if ( !buffer || size <= 0 )
			ri.Error( ERR_DROP, "Invalid Academy entity token buffer" );
		s = COM_Parse( &s_worldData.entityParsePoint );
		Q_strncpyz( buffer, s, size );
		return s_worldData.entityParsePoint && s[0] ? qtrue : qfalse;
	}

	s = COM_Parse( &s_worldData.entityParsePoint );
	Q_strncpyz( buffer, s, size );
	if ( !s_worldData.entityParsePoint && !s[0] ) {
		s_worldData.entityParsePoint = s_worldData.entityString;
		return qfalse;
	} else {
		return qtrue;
	}
}


/*
=================
RE_LoadWorldMap

Called directly from cgame
=================
*/
#include "../renderercommon/tr_q3_ihv_model_light_bsp.h"
#include "../renderercommon/tr_ritual_model_light_bsp.h"
#include "../renderercommon/tr_entity_sun.h"
#include "../renderercommon/tr_csm_ambient.h"
#include "../renderercommon/tr_raven_bsp_load.h"
#include "../renderercommon/tr_raven_light_styles.h"
#include "../renderercommon/tr_map_shader_flags.h"

#define R_LARGE_BSP_STREAM_THRESHOLD  ( 64 * 1024 * 1024 )
#define R_STREAM_VERTS_WINDOW_BYTES   ( 4 * 1024 * 1024 )
#define R_STREAM_INDEXES_WINDOW_BYTES ( 4 * 1024 * 1024 )

static byte s_emptyStreamLump[1];
static const drawVert_t s_emptyStreamVert = { { 0 } };
static int s_emptyStreamIndex;
static void *s_streamLumpBuf;
static void *s_streamSurfsBuf;
static void *s_streamIndexesBuf;
static void *s_streamVertsBuf;

void R_FreeWorldStreamBuffers( void ) {
	if ( s_streamLumpBuf ) {
		free( s_streamLumpBuf );
		s_streamLumpBuf = NULL;
	}
	if ( s_streamSurfsBuf ) {
		free( s_streamSurfsBuf );
		s_streamSurfsBuf = NULL;
	}
	if ( s_streamIndexesBuf ) {
		free( s_streamIndexesBuf );
		s_streamIndexesBuf = NULL;
	}
	if ( s_streamVertsBuf ) {
		free( s_streamVertsBuf );
		s_streamVertsBuf = NULL;
	}
}

static void R_LoadStreamLumpPack( void *stream, const lump_t * const *srcLumps, lump_t *dstLumps,
	int numLumps, const char *mapName ) {
	size_t total = 0;
	int i;

	if ( s_streamLumpBuf ) {
		free( s_streamLumpBuf );
		s_streamLumpBuf = NULL;
	}

	for ( i = 0; i < numLumps; i++ ) {
		total = ( total + 7u ) & ~(size_t)7u;
		if ( srcLumps[i]->filelen < 0 || (size_t)srcLumps[i]->filelen > (size_t)INT_MAX - total ) {
			ri.Error( ERR_DROP, "RE_LoadWorldMap: packed lump size overflow in %s", mapName );
		}
		dstLumps[i].fileofs = (int)total;
		dstLumps[i].filelen = srcLumps[i]->filelen;
		total += (size_t)srcLumps[i]->filelen;
	}

	if ( total == 0 ) {
		fileBase = s_emptyStreamLump;
		return;
	}

	s_streamLumpBuf = malloc( total );
	if ( !s_streamLumpBuf ) {
		ri.Error( ERR_DROP, "RE_LoadWorldMap: out of memory reading %u-byte lump pack from %s",
			(unsigned)total, mapName );
	}
	for ( i = 0; i < numLumps; i++ ) {
		if ( srcLumps[i]->filelen > 0
			&& !ri.FS_ReadTempStreamAt( stream, srcLumps[i]->fileofs,
				(byte *)s_streamLumpBuf + dstLumps[i].fileofs, srcLumps[i]->filelen ) ) {
			ri.Error( ERR_DROP, "RE_LoadWorldMap: failed to read lump from %s", mapName );
		}
	}
	fileBase = (byte *)s_streamLumpBuf;
}

static lump_t R_LoadStreamSingleLump( void *stream, const lump_t *src, const char *mapName ) {
	const lump_t *srcPtr = src;
	lump_t dst;

	R_LoadStreamLumpPack( stream, &srcPtr, &dst, 1, mapName );
	return dst;
}

static void R_EnsureStreamVertsWindow( void *stream, const lump_t *verts, int lumpVerts,
	int firstVert, int needVerts, drawVert_t **windowBuf, int *windowStart, int *windowCount, int *windowCap ) {
	int toRead;

	if ( needVerts <= 0 ) {
		return;
	}
	if ( *windowBuf && firstVert >= *windowStart && firstVert + needVerts <= *windowStart + *windowCount ) {
		return;
	}
	if ( needVerts > *windowCap ) {
		int newCap = R_STREAM_VERTS_WINDOW_BYTES / (int)sizeof( drawVert_t );
		if ( newCap < needVerts ) {
			newCap = needVerts;
		}
		if ( s_streamVertsBuf ) {
			free( s_streamVertsBuf );
			s_streamVertsBuf = NULL;
		}
		s_streamVertsBuf = malloc( (size_t)newCap * sizeof( drawVert_t ) );
		if ( !s_streamVertsBuf ) {
			ri.Error( ERR_DROP, "R_LoadSurfacesStreamed: out of memory allocating %i-vertex window for %s",
				newCap, s_worldData.name );
		}
		*windowBuf = (drawVert_t *)s_streamVertsBuf;
		*windowCap = newCap;
	}
	*windowStart = firstVert;
	toRead = lumpVerts - firstVert;
	if ( toRead > *windowCap ) {
		toRead = *windowCap;
	}
	if ( !ri.FS_ReadTempStreamAt( stream, verts->fileofs + firstVert * (int)sizeof( drawVert_t ),
		*windowBuf, toRead * (int)sizeof( drawVert_t ) ) ) {
		ri.Error( ERR_DROP, "R_LoadSurfacesStreamed: failed to read vertices from %s", s_worldData.name );
	}
	*windowCount = toRead;
}

static void R_EnsureStreamIndexesWindow( void *stream, const lump_t *indexLump, int lumpIndexes,
	int firstIndex, int needIndexes, int **windowBuf, int *windowStart, int *windowCount, int *windowCap ) {
	int toRead;

	if ( needIndexes <= 0 ) {
		return;
	}
	if ( *windowBuf && firstIndex >= *windowStart && firstIndex + needIndexes <= *windowStart + *windowCount ) {
		return;
	}
	if ( needIndexes > *windowCap ) {
		int newCap = R_STREAM_INDEXES_WINDOW_BYTES / (int)sizeof( int );
		if ( newCap < needIndexes ) {
			newCap = needIndexes;
		}
		if ( s_streamIndexesBuf ) {
			free( s_streamIndexesBuf );
			s_streamIndexesBuf = NULL;
		}
		s_streamIndexesBuf = malloc( (size_t)newCap * sizeof( int ) );
		if ( !s_streamIndexesBuf ) {
			ri.Error( ERR_DROP, "R_LoadSurfacesStreamed: out of memory allocating %i-index window for %s",
				newCap, s_worldData.name );
		}
		*windowBuf = (int *)s_streamIndexesBuf;
		*windowCap = newCap;
	}
	*windowStart = firstIndex;
	toRead = lumpIndexes - firstIndex;
	if ( toRead > *windowCap ) {
		toRead = *windowCap;
	}
	if ( !ri.FS_ReadTempStreamAt( stream, indexLump->fileofs + firstIndex * (int)sizeof( int ),
		*windowBuf, toRead * (int)sizeof( int ) ) ) {
		ri.Error( ERR_DROP, "R_LoadSurfacesStreamed: failed to read draw indexes from %s", s_worldData.name );
	}
	*windowCount = toRead;
}

static void R_LoadFogsStreamed( void *stream, const lump_t *l, const lump_t *brushesLump,
	const lump_t *sidesLump, const lump_t *planesLump, const char *mapName ) {
	lump_t localFogs;
	const dfog_t *fogs;
	fog_t *out;
	int count, brushesCount, sidesCount, planesCount;
	int i, n;

	if ( l->filelen % sizeof( dfog_t ) ) {
		ri.Error( ERR_DROP, "R_LoadFogs(): funny lump size in %s", s_worldData.name );
	}
	count = l->filelen / (int)sizeof( dfog_t );

	s_worldData.numfogs = count + 1;
	s_worldData.fogs = ri.Hunk_Alloc( s_worldData.numfogs * sizeof( *out ), h_low );
	out = s_worldData.fogs + 1;

	if ( !count ) {
		return;
	}

	if ( brushesLump->filelen % sizeof( dbrush_t )
		|| sidesLump->filelen % sizeof( dbrushside_t )
		|| planesLump->filelen % sizeof( dplane_t ) ) {
		ri.Error( ERR_DROP, "R_LoadFogs(): funny lump size in %s", s_worldData.name );
	}
	brushesCount = brushesLump->filelen / (int)sizeof( dbrush_t );
	sidesCount = sidesLump->filelen / (int)sizeof( dbrushside_t );
	planesCount = planesLump->filelen / (int)sizeof( dplane_t );

	localFogs = R_LoadStreamSingleLump( stream, l, mapName );
	fogs = (const dfog_t *)( fileBase + localFogs.fileofs );

	for ( i = 0; i < count; i++, fogs++ ) {
		int firstSide;
		int sideNum;
		shader_t *shader;
		float d;
		vec3_t fogColor;

		out->originalBrushNumber = LittleLong( fogs->brushNum );
		if ( out->originalBrushNumber == -1 ) {
			VectorSet( out->bounds[0], MIN_WORLD_COORD, MIN_WORLD_COORD, MIN_WORLD_COORD );
			VectorSet( out->bounds[1], MAX_WORLD_COORD, MAX_WORLD_COORD, MAX_WORLD_COORD );
			firstSide = 0;
		} else {
			dbrush_t brush;
			dbrushside_t axialSides[6];
			dplane_t axialPlane;

			if ( (unsigned)out->originalBrushNumber >= (unsigned)brushesCount ) {
				ri.Error( ERR_DROP, "fog brushNumber out of range" );
			}
			if ( !ri.FS_ReadTempStreamAt( stream,
				brushesLump->fileofs + out->originalBrushNumber * (int)sizeof( dbrush_t ),
				&brush, (int)sizeof( brush ) ) ) {
				ri.Error( ERR_DROP, "R_LoadFogs(): failed to read fog brush from %s", s_worldData.name );
			}
			firstSide = LittleLong( brush.firstSide );
			if ( !BSP_RangeInside( firstSide, 6, sidesCount ) ) {
				ri.Error( ERR_DROP, "fog brush sideNumber out of range" );
			}
			if ( !ri.FS_ReadTempStreamAt( stream,
				sidesLump->fileofs + firstSide * (int)sizeof( dbrushside_t ),
				axialSides, 6 * (int)sizeof( dbrushside_t ) ) ) {
				ri.Error( ERR_DROP, "R_LoadFogs(): failed to read fog brush sides from %s", s_worldData.name );
			}
			for ( n = 0; n < 6; n++ ) {
				const int planeNum = LittleLong( axialSides[n].planeNum );
				if ( !BSP_IndexInside( planeNum, planesCount ) ) {
					ri.Error( ERR_DROP, "fog brush side planeNum out of range" );
				}
				if ( !ri.FS_ReadTempStreamAt( stream,
					planesLump->fileofs + planeNum * (int)sizeof( dplane_t ),
					&axialPlane, (int)sizeof( axialPlane ) ) ) {
					ri.Error( ERR_DROP, "R_LoadFogs(): failed to read fog plane from %s", s_worldData.name );
				}
				if ( ( n & 1 ) == 0 ) {
					out->bounds[0][n >> 1] = -LittleFloat( axialPlane.dist );
				} else {
					out->bounds[1][n >> 1] = LittleFloat( axialPlane.dist );
				}
			}
		}

		shader = R_FindShader( fogs->shader, LIGHTMAP_NONE, qtrue );
		VectorCopy( shader->fogParms.color, fogColor );

		if ( r_mapGreyScale->value > 0 ) {
			const float luminance = LUMA( fogColor[0], fogColor[1], fogColor[2] );
			fogColor[0] = LERP( fogColor[0], luminance, r_mapGreyScale->value );
			fogColor[1] = LERP( fogColor[1], luminance, r_mapGreyScale->value );
			fogColor[2] = LERP( fogColor[2], luminance, r_mapGreyScale->value );
		}

		out->parms = shader->fogParms;
		if ( ( ri.gameId == COM_GAME_QUAKE3 || ri.gameId == COM_GAME_QUAKE3_IHV ) && out->parms.ihv.enabled && !s_worldData.q3IHVFog ) {
			s_worldData.q3IHVFog = qtrue;
			ri.Printf( PRINT_ALL, "IHV vertex fog: using classic dynamic lighting\n" );
		}

		{
			const float scale = ( ri.gameId == COM_GAME_QUAKE3 || ri.gameId == COM_GAME_QUAKE3_IHV ) && out->parms.ihv.enabled ? 1.0f : tr.identityLight;
			out->colorInt.rgba[0] = (byte)( ( fogColor[0] * scale ) * 255.0f );
			out->colorInt.rgba[1] = (byte)( ( fogColor[1] * scale ) * 255.0f );
			out->colorInt.rgba[2] = (byte)( ( fogColor[2] * scale ) * 255.0f );
		}
		out->colorInt.rgba[3] = 255;

		for ( n = 0; n < 4; n++ ) {
			out->color[n] = (float)out->colorInt.rgba[n] / 255.0f;
		}

		d = shader->fogParms.depthForOpaque < 1 ? 1 : shader->fogParms.depthForOpaque;
		out->tcScale = 1.0f / ( d * 8 );

		if ( out->originalBrushNumber == -1 ) {
			FnWolfET_GlobalFogAuthored( &s_worldData.wolfetGlobalFog,
				(int)( out - s_worldData.fogs ), shader->fogParms.color,
				shader->fogParms.depthForOpaque );
		}

		sideNum = LittleLong( fogs->visibleSide );
		if ( ri.gameId == COM_GAME_Q3TEST ) {
			sideNum = shader->fogParms.q3testType > 0 ? 5 : shader->fogParms.q3testType < 0 ? 4 : -1;
		}

		if ( sideNum == -1 ) {
			out->hasSurface = qfalse;
		} else {
			const int sideOffset = firstSide + sideNum;
			dbrushside_t visSide;
			if ( (unsigned)sideOffset >= (unsigned)sidesCount ) {
				ri.Printf( PRINT_WARNING, "bad fog side offset %i\n", sideOffset );
				out->hasSurface = qfalse;
			} else if ( !ri.FS_ReadTempStreamAt( stream,
				sidesLump->fileofs + sideOffset * (int)sizeof( dbrushside_t ),
				&visSide, (int)sizeof( visSide ) ) ) {
				ri.Error( ERR_DROP, "R_LoadFogs(): failed to read fog visible side from %s", s_worldData.name );
			} else {
				const int planeNum = LittleLong( visSide.planeNum );
				dplane_t visPlane;
				if ( !BSP_IndexInside( planeNum, planesCount ) ) {
					ri.Printf( PRINT_WARNING, "bad fog side plane %i\n", planeNum );
					out->hasSurface = qfalse;
				} else if ( !ri.FS_ReadTempStreamAt( stream,
					planesLump->fileofs + planeNum * (int)sizeof( dplane_t ),
					&visPlane, (int)sizeof( visPlane ) ) ) {
					ri.Error( ERR_DROP, "R_LoadFogs(): failed to read fog surface plane from %s", s_worldData.name );
				} else {
					out->hasSurface = qtrue;
					out->surface[0] = -LittleFloat( visPlane.normal[0] );
					out->surface[1] = -LittleFloat( visPlane.normal[1] );
					out->surface[2] = -LittleFloat( visPlane.normal[2] );
					out->surface[3] = -LittleFloat( visPlane.dist );
				}
			}
		}

		out++;
	}
}

static void R_LoadNodesAndLeafsStreamed( void *stream, const lump_t *nodeLump, const lump_t *leafLump,
	const lump_t *planeLump, const char *mapName ) {
	const lump_t *srcTree[2] = { nodeLump, leafLump };
	lump_t dstTree[2];
	int i, j, p;
	const dnode_t *in, *inNodes;
	const dleaf_t *inLeaf;
	mnode_t *out;
	int numNodes, numLeafs, numRawPlanes;
	void *scratch;
	int node, child;
	bspTreeFault_t fault;

	if ( nodeLump->filelen % sizeof( dnode_t )
		|| leafLump->filelen % sizeof( dleaf_t )
		|| planeLump->filelen % sizeof( dplane_t ) ) {
		ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): funny lump size in %s", s_worldData.name );
	}
	numNodes = nodeLump->filelen / (int)sizeof( dnode_t );
	numLeafs = leafLump->filelen / (int)sizeof( dleaf_t );
	numRawPlanes = planeLump->filelen / (int)sizeof( dplane_t );

	R_LoadStreamLumpPack( stream, srcTree, dstTree, 2, mapName );
	inNodes = in = (const dnode_t *)( fileBase + dstTree[0].fileofs );

	out = ri.Hunk_Alloc( ( numNodes + numLeafs ) * sizeof( *out ), h_low );
	s_worldData.nodes = out;
	s_worldData.numnodes = numNodes + numLeafs;
	s_worldData.numDecisionNodes = numNodes;

	for ( i = 0; i < numNodes; i++, in++, out++ ) {
		for ( j = 0; j < 3; j++ ) {
			out->mins[j] = (float)LittleLong( in->mins[j] );
			out->maxs[j] = (float)LittleLong( in->maxs[j] );
		}
		p = LittleLong( in->planeNum );
		if ( !BSP_IndexInside( p, numRawPlanes ) ) {
			ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): node %i has a bad plane in %s", i, s_worldData.name );
		}
		out->contents = CONTENTS_NODE;
		for ( j = 0; j < 2; j++ ) {
			p = LittleLong( in->children[j] );
			if ( !BSP_ChildInside( p, numNodes, numLeafs ) ) {
				ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): node %i has a bad child in %s", i, s_worldData.name );
			}
			if ( p >= 0 ) {
				out->children[j] = s_worldData.nodes + p;
			} else {
				out->children[j] = s_worldData.nodes + numNodes + ( -1 - p );
			}
		}
	}

	inLeaf = (const dleaf_t *)( fileBase + dstTree[1].fileofs );
	for ( i = 0; i < numLeafs; i++, inLeaf++, out++ ) {
		for ( j = 0; j < 3; j++ ) {
			out->mins[j] = (float)LittleLong( inLeaf->mins[j] );
			out->maxs[j] = (float)LittleLong( inLeaf->maxs[j] );
		}
		out->cluster = LittleLong( inLeaf->cluster );
		out->area = LittleLong( inLeaf->area );
		if ( !BSP_LeafAreaValid( out->area ) || !BSP_LeafClusterValid( out->cluster )
			|| !BSP_RangeInside( LittleLong( inLeaf->firstLeafSurface ), LittleLong( inLeaf->numLeafSurfaces ),
				s_worldData.nummarksurfaces ) ) {
			ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): leaf %i has a bad area, cluster or surface range in %s",
				i, s_worldData.name );
		}
		if ( out->cluster >= s_worldData.numClusters ) {
			s_worldData.numClusters = out->cluster + 1;
		}
		out->firstmarksurface = s_worldData.marksurfaces + LittleLong( inLeaf->firstLeafSurface );
		out->nummarksurfaces = LittleLong( inLeaf->numLeafSurfaces );
	}

	scratch = ri.Hunk_AllocateTempMemory( BSP_NodeTreeScratchSize( numNodes ) );
	fault = BSP_NodeTreeFault( inNodes, numNodes, numLeafs, scratch, &node, &child );
	ri.Hunk_FreeTempMemory( scratch );
	if ( fault != BSP_TREE_VALID ) {
		ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): child %i of node %i %s in %s", child, node,
			BSP_NodeTreeFaultText( fault ), s_worldData.name );
	}

	if ( numNodes > 0 ) {
		nodePlaneRef_t *planeRefs;
		cplane_t *planesOut;
		int uniquePlanes = 0;
		int prevPlaneNum = -1;
		int outIdx = -1;

		planeRefs = (nodePlaneRef_t *)ri.Hunk_AllocateTempMemory( numNodes * (int)sizeof( *planeRefs ) );
		for ( i = 0; i < numNodes; i++ ) {
			planeRefs[i].planeNum = LittleLong( inNodes[i].planeNum );
			planeRefs[i].nodeIndex = i;
		}
		qsort( planeRefs, (size_t)numNodes, sizeof( *planeRefs ), R_CompareNodePlaneRef );

		for ( i = 0; i < numNodes; i++ ) {
			if ( planeRefs[i].planeNum != prevPlaneNum ) {
				prevPlaneNum = planeRefs[i].planeNum;
				uniquePlanes++;
			}
		}

		planesOut = ri.Hunk_Alloc( uniquePlanes * (int)sizeof( *planesOut ), h_low );
		s_worldData.planes = planesOut;
		s_worldData.numplanes = uniquePlanes;

		prevPlaneNum = -1;
		for ( i = 0; i < numNodes; i++ ) {
			if ( planeRefs[i].planeNum != prevPlaneNum ) {
				dplane_t srcPlane;
				cplane_t *dstPlane;
				int bits = 0;

				prevPlaneNum = planeRefs[i].planeNum;
				outIdx++;
				if ( !ri.FS_ReadTempStreamAt( stream,
					planeLump->fileofs + prevPlaneNum * (int)sizeof( dplane_t ),
					&srcPlane, (int)sizeof( srcPlane ) ) ) {
					ri.Hunk_FreeTempMemory( planeRefs );
					ri.Error( ERR_DROP, "R_LoadNodesAndLeafs(): failed to read plane %i from %s",
						prevPlaneNum, s_worldData.name );
				}
				dstPlane = &planesOut[outIdx];
				for ( j = 0; j < 3; j++ ) {
					dstPlane->normal[j] = LittleFloat( srcPlane.normal[j] );
					if ( dstPlane->normal[j] < 0 ) {
						bits |= 1 << j;
					}
				}
				dstPlane->dist = LittleFloat( srcPlane.dist );
				dstPlane->type = PlaneTypeForNormal( dstPlane->normal );
				dstPlane->signbits = (byte)bits;
			}
			s_worldData.nodes[planeRefs[i].nodeIndex].plane = &planesOut[outIdx];
		}

		ri.Hunk_FreeTempMemory( planeRefs );
	} else {
		s_worldData.planes = NULL;
		s_worldData.numplanes = 0;
	}

	R_SetParent( s_worldData.nodes, NULL );
}

static void R_LoadSurfacesStreamed( void *stream, const lump_t *surfs, const lump_t *verts, const lump_t *indexLump ) {
	const dsurface_t *surfsBuf = NULL;
	drawVert_t *windowBuf = NULL;
	int windowStart = 0;
	int windowCount = 0;
	int windowCap = 0;
	int *idxWindowBuf = NULL;
	int idxWindowStart = 0;
	int idxWindowCount = 0;
	int idxWindowCap = 0;
	msurface_t *out;
	int count;
	int lumpVerts, lumpIndexes;
	int numFaces = 0, numMeshes = 0, numTriSurfs = 0, numFlares = 0, numFoliage = 0;
	int i;

	if ( surfs->filelen % sizeof( dsurface_t ) ) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	if ( verts->filelen % sizeof( drawVert_t ) ) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}
	if ( indexLump->filelen % sizeof( int ) ) {
		ri.Error( ERR_DROP, "%s(): funny lump size in %s", __func__, s_worldData.name );
	}

	count = surfs->filelen / (int)sizeof( dsurface_t );
	lumpVerts = verts->filelen / (int)sizeof( drawVert_t );
	lumpIndexes = indexLump->filelen / (int)sizeof( int );

	if ( surfs->filelen > 0 ) {
		s_streamSurfsBuf = malloc( (size_t)surfs->filelen );
		if ( !s_streamSurfsBuf ) {
			ri.Error( ERR_DROP, "%s(): out of memory reading surfaces for %s", __func__, s_worldData.name );
		}
		if ( !ri.FS_ReadTempStreamAt( stream, surfs->fileofs, s_streamSurfsBuf, surfs->filelen ) ) {
			ri.Error( ERR_DROP, "%s(): failed to read surfaces from %s", __func__, s_worldData.name );
		}
		surfsBuf = (const dsurface_t *)s_streamSurfsBuf;
	}

	out = ri.Hunk_Alloc( count * sizeof( *out ), h_low );
	s_worldData.surfaces = out;
	s_worldData.numsurfaces = count;

	for ( i = 0; i < count; i++, out++ ) {
		const dsurface_t *src = &surfsBuf[i];
		const int surfType = LittleLong( src->surfaceType );
		dsurface_t shifted;
		int firstVert, needVerts;
		int firstIndex, needIndexes;

		switch ( surfType ) {
		case MST_PATCH: {
			const int shaderNum = LittleLong( src->shaderNum );
			if ( shaderNum < 0 || shaderNum >= s_worldData.numShaders
				|| ( s_worldData.shaders[shaderNum].surfaceFlags & SURF_NODRAW ) ) {
				ParseMesh( src, &s_emptyStreamVert, 0, out );
			} else {
				const int width = LittleLong( src->patchWidth );
				const int height = LittleLong( src->patchHeight );
				firstVert = LittleLong( src->firstVert );
				if ( width < 1 || height < 1 || width > MAX_GRID_SIZE || height > MAX_GRID_SIZE
					|| width * height > MAX_PATCH_SIZE * MAX_PATCH_SIZE
					|| !BSP_RangeInside( firstVert, width * height, lumpVerts ) ) {
					ri.Error( ERR_DROP, "ParseMesh: surface %i has a bad size or vertex range", i );
				}
				needVerts = width * height;
				R_EnsureStreamVertsWindow( stream, verts, lumpVerts, firstVert, needVerts,
					&windowBuf, &windowStart, &windowCount, &windowCap );
				shifted = *src;
				shifted.firstVert = LittleLong( firstVert - windowStart );
				ParseMesh( &shifted, windowBuf, windowCount, out );
			}
			numMeshes++;
			break;
		}
		case MST_TRIANGLE_SOUP:
			firstVert = LittleLong( src->firstVert );
			needVerts = LittleLong( src->numVerts );
			firstIndex = LittleLong( src->firstIndex );
			needIndexes = LittleLong( src->numIndexes );
			if ( !BSP_RangeInside( firstVert, needVerts, lumpVerts )
				|| !BSP_RangeInside( firstIndex, needIndexes, lumpIndexes ) ) {
				ri.Error( ERR_DROP, "ParseTriSurf: surface %i has a bad vertex or index range", i );
			}
			R_EnsureStreamVertsWindow( stream, verts, lumpVerts, firstVert, needVerts,
				&windowBuf, &windowStart, &windowCount, &windowCap );
			R_EnsureStreamIndexesWindow( stream, indexLump, lumpIndexes, firstIndex, needIndexes,
				&idxWindowBuf, &idxWindowStart, &idxWindowCount, &idxWindowCap );
			shifted = *src;
			shifted.firstVert = LittleLong( needVerts > 0 ? ( firstVert - windowStart ) : 0 );
			shifted.firstIndex = LittleLong( needIndexes > 0 ? ( firstIndex - idxWindowStart ) : 0 );
			ParseTriSurf( &shifted, needVerts > 0 ? windowBuf : &s_emptyStreamVert,
				needVerts > 0 ? windowCount : 0, out,
				needIndexes > 0 ? idxWindowBuf : &s_emptyStreamIndex,
				needIndexes > 0 ? idxWindowCount : 0 );
			numTriSurfs++;
			break;
		case MST_PLANAR:
			firstVert = LittleLong( src->firstVert );
			needVerts = LittleLong( src->numVerts );
			firstIndex = LittleLong( src->firstIndex );
			needIndexes = LittleLong( src->numIndexes );
			if ( !BSP_RangeInside( firstVert, needVerts, lumpVerts )
				|| !BSP_RangeInside( firstIndex, needIndexes, lumpIndexes ) ) {
				ri.Error( ERR_DROP, "ParseFace: surface %i has a bad vertex or index range", i );
			}
			R_EnsureStreamVertsWindow( stream, verts, lumpVerts, firstVert, needVerts,
				&windowBuf, &windowStart, &windowCount, &windowCap );
			R_EnsureStreamIndexesWindow( stream, indexLump, lumpIndexes, firstIndex, needIndexes,
				&idxWindowBuf, &idxWindowStart, &idxWindowCount, &idxWindowCap );
			shifted = *src;
			shifted.firstVert = LittleLong( needVerts > 0 ? ( firstVert - windowStart ) : 0 );
			shifted.firstIndex = LittleLong( needIndexes > 0 ? ( firstIndex - idxWindowStart ) : 0 );
			ParseFace( &shifted, needVerts > 0 ? windowBuf : &s_emptyStreamVert,
				needVerts > 0 ? windowCount : 0, out,
				needIndexes > 0 ? idxWindowBuf : &s_emptyStreamIndex,
				needIndexes > 0 ? idxWindowCount : 0 );
			numFaces++;
			break;
		case MST_FLARE:
			ParseFlare( src, &s_emptyStreamVert, out, &s_emptyStreamIndex );
			numFlares++;
			break;
		case MST_FOLIAGE: {
			fnWolfETFoliageCounts_t counts;
			if ( ri.gameId != COM_GAME_WOLFET ) {
				ri.Error( ERR_DROP, "Bad surfaceType %i", surfType );
			}
			firstVert = LittleLong( src->firstVert );
			firstIndex = LittleLong( src->firstIndex );
			if ( !FnWolfET_FoliageCounts( LittleLong( src->patchWidth ), LittleLong( src->patchHeight ),
				LittleLong( src->numIndexes ), firstVert, firstIndex,
				lumpVerts, lumpIndexes, SHADER_MAX_VERTEXES, SHADER_MAX_INDEXES, &counts ) ) {
				ri.Error( ERR_DROP, "Bad foliage surface in %s", s_worldData.name );
			}
			needVerts = counts.meshVerts + counts.instances;
			needIndexes = counts.indexes;
			R_EnsureStreamVertsWindow( stream, verts, lumpVerts, firstVert, needVerts,
				&windowBuf, &windowStart, &windowCount, &windowCap );
			R_EnsureStreamIndexesWindow( stream, indexLump, lumpIndexes, firstIndex, needIndexes,
				&idxWindowBuf, &idxWindowStart, &idxWindowCount, &idxWindowCap );
			shifted = *src;
			shifted.firstVert = LittleLong( needVerts > 0 ? ( firstVert - windowStart ) : 0 );
			shifted.firstIndex = LittleLong( needIndexes > 0 ? ( firstIndex - idxWindowStart ) : 0 );
			ParseWolfETFoliage( &shifted, needVerts > 0 ? windowBuf : &s_emptyStreamVert,
				needVerts > 0 ? windowCount : 0, out,
				needIndexes > 0 ? idxWindowBuf : &s_emptyStreamIndex,
				needIndexes > 0 ? idxWindowCount : 0 );
			numFoliage++;
			break;
		}
		default:
			ri.Error( ERR_DROP, "Bad surfaceType %i", surfType );
		}
	}

	if ( s_streamSurfsBuf ) {
		free( s_streamSurfsBuf );
		s_streamSurfsBuf = NULL;
	}
	if ( s_streamIndexesBuf ) {
		free( s_streamIndexesBuf );
		s_streamIndexesBuf = NULL;
	}
	if ( s_streamVertsBuf ) {
		free( s_streamVertsBuf );
		s_streamVertsBuf = NULL;
	}

#ifdef PATCH_STITCHING
	R_StitchAllPatches();
#endif

	R_FixSharedVertexLodError();

#ifdef PATCH_STITCHING
	R_MovePatchSurfacesToHunk();
#endif

	ri.Printf( PRINT_ALL, "...loaded %d faces, %i meshes, %i trisurfs, %i flares\n",
		numFaces, numMeshes, numTriSurfs, numFlares );
	if ( numFoliage ) {
		ri.Printf( PRINT_ALL, "...loaded %i foliage surfaces\n", numFoliage );
	}
}

static qboolean R_LoadWorldMapStreamed( const char *name, byte **outStartMarker ) {
	void *stream;
	int size = -1;
	byte headerBytes[sizeof( dheader_t ) + sizeof( lump_t )];
	int headerReadLen;
	dheader_t header;
	lump_t localLump;
	lump_t qlAdvertisementsLump = { 0, 0 };
	comGameBspFormat_t bspFormat;
	int i;

	R_FreeWorldStreamBuffers();

	stream = ri.FS_OpenLargeFileStream( name, R_LARGE_BSP_STREAM_THRESHOLD, &size, NULL );
	if ( !stream ) {
		return qfalse;
	}

	if ( size < (int)sizeof( dheader_t ) ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has truncated header", name );
	}
	if ( !ri.GameBspFormat ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: game BSP contract unavailable" );
	}

	headerReadLen = size >= (int)sizeof( headerBytes )
		? (int)sizeof( headerBytes )
		: (int)sizeof( dheader_t );
	if ( !ri.FS_ReadTempStreamAt( stream, 0, headerBytes, headerReadLen ) ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: couldn't read header from %s", name );
	}

	bspFormat = ri.GameBspFormat( (int32_t)QLBSP_ReadLE32( headerBytes + 4 ) );
	if ( bspFormat == COM_GAME_BSP_UNSUPPORTED ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has BSP version %i unsupported by the selected game",
			name, (int32_t)QLBSP_ReadLE32( headerBytes + 4 ) );
	}
	if ( bspFormat != COM_GAME_BSP_QUAKE3
		&& bspFormat != COM_GAME_BSP_QUAKELIVE
		&& bspFormat != COM_GAME_BSP_RTCW
		&& bspFormat != COM_GAME_BSP_WOLFET ) {
		ri.FS_CloseTempStream( stream );
		return qfalse;
	}

	tr.mapLoading = qtrue;
	tr.world = NULL;

	Com_Memset( &s_worldData, 0, sizeof( s_worldData ) );
	Q_strncpyz( s_worldData.name, name, sizeof( s_worldData.name ) );
	Q_strncpyz( s_worldData.baseName, COM_SkipPath( s_worldData.name ), sizeof( s_worldData.baseName ) );
	COM_StripExtension( s_worldData.baseName, s_worldData.baseName, sizeof( s_worldData.baseName ) );

	*outStartMarker = ri.Hunk_Alloc( 0, h_low );
	c_gridVerts = 0;

	Com_Memcpy( &header, headerBytes, sizeof( header ) );
	for ( i = 0; i < (int)( sizeof( dheader_t ) / 4 ); i++ ) {
		( (int32_t *)&header )[i] = LittleLong( ( (int32_t *)&header )[i] );
	}

	if ( header.version != BSP_VERSION && header.version != BSP_VERSION_QL ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has wrong version number (%i should be %i or %i)",
			name, header.version, BSP_VERSION, BSP_VERSION_QL );
	}
	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !QLBSP_LumpRangeValid( &header.lumps[i], (size_t)size ) ) {
			ri.FS_CloseTempStream( stream );
			ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has wrong lump[%i] size/offset", name, i );
		}
	}
	if ( header.ident != BSP_IDENT ) {
		ri.FS_CloseTempStream( stream );
		ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has wrong file identifier", name );
	}

	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		const qlBspLumpResult_t lumpResult =
			QLBSP_ReadAdvertisementLump( headerBytes, (size_t)size, &qlAdvertisementsLump );
		if ( lumpResult == QL_BSP_LUMP_TRUNCATED_HEADER ) {
			ri.FS_CloseTempStream( stream );
			ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has truncated QL extra lump header", name );
		}
		if ( lumpResult != QL_BSP_LUMP_OK
			|| !QLBSP_AdvertisementLumpShapeValid( &qlAdvertisementsLump ) ) {
			ri.FS_CloseTempStream( stream );
			ri.Error( ERR_DROP, "RE_LoadWorldMap: %s has wrong QL advertisement lump size/offset", name );
		}
	}

	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_LIGHTMAPS], name );
	R_LoadLightmaps( &localLump );
	if ( ri.gameId == COM_GAME_WOLFET && !r_vertexLight->integer && glConfig.hardwareType != GLHW_PERMEDIA2 ) {
		localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_SURFACES], name );
		R_LoadWolfETExternalLightmaps( &localLump );
	}
	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_FOGS], name );
	R_PreLoadFogs( &localLump );
	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_SHADERS], name );
	R_LoadShaders( &localLump );
	R_MapShaderFlagsToFn( bspFormat, s_worldData.shaders, s_worldData.numShaders );
	R_LoadPlanes( &header.lumps[LUMP_PLANES] );
	R_LoadFogsStreamed( stream, &header.lumps[LUMP_FOGS], &header.lumps[LUMP_BRUSHES],
		&header.lumps[LUMP_BRUSHSIDES], &header.lumps[LUMP_PLANES], name );

	R_FreeWorldStreamBuffers();
	fileBase = NULL;
	R_LoadSurfacesStreamed( stream, &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS], &header.lumps[LUMP_DRAWINDEXES] );

	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_LEAFSURFACES], name );
	R_LoadMarksurfaces( &localLump );
	R_LoadNodesAndLeafsStreamed( stream, &header.lumps[LUMP_NODES], &header.lumps[LUMP_LEAFS],
		&header.lumps[LUMP_PLANES], name );

	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_MODELS], name );
	R_LoadSubmodels( &localLump );
	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		localLump = R_LoadStreamSingleLump( stream, &qlAdvertisementsLump, name );
		R_LoadAdvertisements( &localLump );
	}
	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_VISIBILITY], name );
	R_LoadVisibility( &localLump );
	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_ENTITIES], name );
	R_LoadEntities( &localLump );
	R_LoadEntitySun();
	R_CSMReadAmbient( s_worldData.entityString, ri.gameId, tr.worldSun.ambientLight );
	localLump = R_LoadStreamSingleLump( stream, &header.lumps[LUMP_LIGHTGRID], name );
	R_LoadLightGrid( &localLump );

	fileBase = NULL;
	R_FreeWorldStreamBuffers();
	ri.FS_CloseTempStream( stream );
	return qtrue;
}

void RE_LoadWorldMap( const char *name ) {
	int			i;
	int32_t		size;
	dheader_t	*header;
	bsp43_translation_t translated = { 0 };
	qboolean	translatedMap = qfalse;
	union {
		byte *b;
		void *v;
	} buffer;
	byte		*startMarker;
	lump_t		qlAdvertisementsLump = { 0, 0 };
	comGameBspFormat_t bspFormat;
	mohaaBuiltSurfaces_t	mohaaBuilt = { 0 };
	fnRavenBspView_t ravenOriginal = { 0 };
#ifdef FNTECH3_RENDERER_PROFILE_H
	comProfileToken_t profWorldMap;
	comProfileToken_t profWorldStage;
	profWorldMap.active = 0u;
	profWorldStage.active = 0u;
	R_ProfileBegin( &profWorldMap, COM_PROF_CAT_LOAD, "load.render.world_map", name,
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif

	// American McGee's Alice's loading screen follows the world load: its
	// stage setter (alice.exe 0x0040b590) takes 7 as the load starts
	// (RE_LoadWorldMap 0x0049afe0) and 8 as it ends (0x0049b8f4). No other
	// profile has one. (Inline, as fixtures slice this function alone.)
	if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) && ri.AliceLoadingStage ) {
		ri.AliceLoadingStage( 7 );
	}

	if ( tr.worldMapLoaded ) {
		ri.Error( ERR_DROP, "ERROR: attempted to redundantly load world map" );
	}

#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	vk_rt_invalidate( "world_map_load" );
#endif

	// set default sun direction to be used if it isn't overridden by a shader
	R_ClearWorldSun();
	Com_Memset( &tr.rtcwWorld, 0, sizeof( tr.rtcwWorld ) );
	if ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP || ri.gameId == COM_GAME_WOLFET ) tr.sunShader = NULL;
	R_ClearStaticMapLights();
	R_ClearSurfaceLightProxies();

	tr.worldMapLoaded = qtrue;
	s_jkaDistanceCullReady = qfalse;
	s_jkaDistanceCull = 0.0f;

	if ( ri.FS_OpenLargeFileStream && ri.FS_ReadTempStreamAt && ri.FS_CloseTempStream
		&& R_LoadWorldMapStreamed( name, &startMarker ) ) {
		goto post_bsp_lumps;
	}

	// load it
	size = ri.FS_ReadFile( name, &buffer.v );
	if ( !buffer.b ) {
		ri.Error( ERR_DROP, "%s: couldn't load %s", __func__, name );
	}
	if ( size < (int)sizeof( dheader_t ) ) {
		ri.Error( ERR_DROP, "%s: %s has truncated header", __func__, name );
	}
	if ( !ri.GameBspFormat ) {
		ri.Error( ERR_DROP, "%s: game BSP contract unavailable", __func__ );
	}
	bspFormat = ri.GameBspFormat( (int32_t)QLBSP_ReadLE32( buffer.b + 4 ) );
	if ( bspFormat == COM_GAME_BSP_UNSUPPORTED ) {
		ri.Error( ERR_DROP, "%s: %s has BSP version %i unsupported by the selected game",
			__func__, name, (int32_t)QLBSP_ReadLE32( buffer.b + 4 ) );
	}
	if ( size >= (int)sizeof( dheader43_t ) ) {
		const dheader43_t *rawHeader = (const dheader43_t *)buffer.b;

		if ( LittleLong( rawHeader->ident ) == BSP_IDENT && LittleLong( rawHeader->version ) == BSP_VERSION_IHV ) {
			char translateError[128];

			if ( !BSP43_TranslateToV46( buffer.b, size, ri.Malloc, ri.Free, &translated, translateError, sizeof( translateError ) ) ) {
				ri.Error( ERR_DROP, "%s: %s could not translate IBSP v43: %s", __func__, name, translateError );
			}

			ri.FS_FreeFile( buffer.v );
			buffer.v = translated.data;
			size = translated.length;
			translatedMap = qtrue;
		}
	}

	/* Raven records project into the Fn geometry pipeline while the complete
	 * original map and compressed light-grid indices remain world-owned. */
	if ( bspFormat == COM_GAME_BSP_RBSP ) {
		R_RavenPrepareWorldBuffer( &buffer.v, &size, &ravenOriginal, name );
		translatedMap = qtrue;
	}

	/* Alice's maps are Ritual's FAKK 42. Its records are Quake III's apart
	 * from two trailing fields, so the same translation the collision loader
	 * uses presents it as IBSP 46 -- this time carrying the light grid, whose
	 * record the retail renderer reads exactly as Quake III's. See
	 * code/qcommon/bsp_fakk.h and docs/fntech3/2026-09-22-alice-maps.md. */
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		fakk_translation_t fakkTranslated = { 0 };
		char translateError[128];

		const qboolean fakk2 = ri.gameId == COM_GAME_FAKK2 ? qtrue : qfalse;

		/* F.A.K.K.2's own maps are version 12 of the same records. */
		if ( !FAKK_TranslateToV46Ex( buffer.b, size, ri.Malloc, ri.Free, &fakkTranslated,
			translateError, sizeof( translateError ),
			FAKK_TRANSLATE_LIGHTGRID | ( fakk2 ? FAKK_TRANSLATE_VERSION_FAKK2 : 0 ) ) ) {
			ri.Error( ERR_DROP, "%s: %s could not translate FAKK v%i: %s", __func__, name,
				fakk2 ? FAKK_VERSION_FAKK2 : FAKK_VERSION_ALICE, translateError );
		}
		/* The compiled lights, for model light: the translation drops them
		 * (code/renderercommon/tr_ritual_model_light_bsp.h). */
		R_RitualModelLightsRead( buffer.b, size, name );
		ri.FS_FreeFile( buffer.v );
		buffer.v = fakkTranslated.data;
		size = fakkTranslated.length;
		translatedMap = qtrue;
	}

	/* Medal of Honor's maps are 2015's version 19. Their brush surfaces,
	 * lightmaps, visibility and models are Quake III's records, so the
	 * collision loader's translation (code/qcommon/bsp_mohaa.h) presents
	 * them as IBSP 46 here too; the terrain, the static models, the sphere
	 * lights and 2015's light grid are carried past the last lump and not
	 * drawn from there. See docs/fntech3/2026-09-24-mohaa-maps.md. */
	if ( bspFormat == COM_GAME_BSP_MOHAA ) {
		mohaa_translation_t mohaaTranslated;
		char translateError[128];

		if ( !MOHAA_TranslateToV46( buffer.b, size, ri.Malloc, ri.Free, &mohaaTranslated,
			translateError, sizeof( translateError ) ) ) {
			ri.Error( ERR_DROP, "%s: %s could not translate 2015 v19: %s", __func__, name, translateError );
		}
		ri.FS_FreeFile( buffer.v );
		buffer.v = mohaaTranslated.data;
		size = mohaaTranslated.length;
		translatedMap = qtrue;
		/* Its terrain and static models join the world as its own surfaces
		 * (code/renderercommon/tr_mohaa_world.c). */
		{
			void *world = NULL;
			int worldLength = 0;
			if ( R_MOHAABuildWorld( &mohaaTranslated, name, &world, &worldLength, &mohaaBuilt ) ) {
				ri.Free( buffer.v );
				buffer.v = world;
				size = worldLength;
			}
		}
	}

	/* Q3Test's maps are IBSP 44 (1.02 to 1.05) and 45 (1.06 to 1.08); the
	 * collision loader's translation (code/qcommon/bsp_q3test.h) presents
	 * them as IBSP 46 here too. */
	if ( bspFormat == COM_GAME_BSP_Q3TEST ) {
		q3tBspTranslation_t q3testTranslated;
		char translateError[128];
		const int version = (int32_t)QLBSP_ReadLE32( buffer.b + 4 );

		if ( !Q3TestBSP_TranslateToV46( buffer.b, size, ri.Malloc, ri.Free, &q3testTranslated,
			translateError, sizeof( translateError ) ) ) {
			ri.Error( ERR_DROP, "%s: %s could not translate Q3Test IBSP v%i: %s", __func__, name,
				version, translateError );
		}
		ri.FS_FreeFile( buffer.v );
		buffer.v = q3testTranslated.data;
		size = q3testTranslated.length;
		translatedMap = qtrue;
	}

	tr.mapLoading = qtrue;

	// clear tr.world so if the level fails to load, the next
	// try will not look at the partially loaded version
	tr.world = NULL;

	Com_Memset( &s_worldData, 0, sizeof( s_worldData ) );
	Q_strncpyz( s_worldData.name, name, sizeof( s_worldData.name ) );
	s_worldData.mohaaFirstDecal = mohaaBuilt.firstDecal;
	s_worldData.mohaaNumDecals = mohaaBuilt.numDecals;
	s_worldData.mohaaFirstTerrain = mohaaBuilt.firstTerrain;
	s_worldData.mohaaNumTerrain = mohaaBuilt.numTerrain;
	s_worldData.mohaaFirstBuiltSurface = mohaaBuilt.firstBuiltSurface;
	s_worldData.mohaaNumBuiltSurfaces = mohaaBuilt.numBuiltSurfaces;

	Q_strncpyz( s_worldData.baseName, COM_SkipPath( s_worldData.name ), sizeof( s_worldData.name ) );
	COM_StripExtension(s_worldData.baseName, s_worldData.baseName, sizeof(s_worldData.baseName));

	startMarker = ri.Hunk_Alloc(0, h_low);
	if ( ravenOriginal.bytes ) {
		R_RavenKeepWorldRecords( &ravenOriginal );
	}
	c_gridVerts = 0;

	header = (dheader_t *)buffer.b;
	fileBase = (byte *)header;

	// swap all the lumps
	for ( i = 0; i < sizeof( dheader_t ) / 4; i++ ) {
		( (int32_t *)header )[i] = LittleLong( ( (int32_t *)header )[i] );
	}

	if ( header->version != BSP_VERSION && header->version != BSP_VERSION_QL ) {
		ri.Error( ERR_DROP, "%s: %s has wrong version number (%i should be %i or %i)",
			__func__, name, header->version, BSP_VERSION, BSP_VERSION_QL );
	}

	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !QLBSP_LumpRangeValid( &header->lumps[i], (size_t)size ) ) {
			ri.Error( ERR_DROP, "%s: %s has wrong lump[%i] size/offset", __func__, name, i );
		}
	}
	if ( header->ident != BSP_IDENT ) {
		ri.Error( ERR_DROP, "%s: %s has wrong file identifier", __func__, name );
	}

	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		const qlBspLumpResult_t lumpResult =
			QLBSP_ReadAdvertisementLump( buffer.b, (size_t)size, &qlAdvertisementsLump );
		if ( lumpResult == QL_BSP_LUMP_TRUNCATED_HEADER ) {
			ri.Error( ERR_DROP, "%s: %s has truncated QL extra lump header", __func__, name );
		}
		if ( lumpResult != QL_BSP_LUMP_OK
			|| !QLBSP_AdvertisementLumpShapeValid( &qlAdvertisementsLump ) ) {
			ri.Error( ERR_DROP, "%s: %s has wrong QL advertisement lump size/offset", __func__, name );
		}
	}

	// load into heap
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profWorldStage, COM_PROF_CAT_LOAD, "load.render.lightmaps", "vk",
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	R_LoadLightmaps( &header->lumps[LUMP_LIGHTMAPS] );
	// as for a map's own lightmaps, vertex lighting needs none
	if ( !r_vertexLight->integer && glConfig.hardwareType != GLHW_PERMEDIA2 ) {
		R_LoadWolfETExternalLightmaps( &header->lumps[LUMP_SURFACES] );
	}
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profWorldStage, (uint32_t)tr.numLightmaps, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
	R_PreLoadFogs( &header->lumps[LUMP_FOGS] );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profWorldStage, COM_PROF_CAT_LOAD, "load.render.shaders_lump", "vk",
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	R_LoadShaders( &header->lumps[LUMP_SHADERS] );
	// a map whose compiler wrote other flag values is read in Quake III's
	R_MapShaderFlagsToFn( bspFormat, s_worldData.shaders, s_worldData.numShaders );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profWorldStage, (uint32_t)s_worldData.numShaders, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
	R_LoadPlanes( &header->lumps[LUMP_PLANES] );
	R_LoadFogs( &header->lumps[LUMP_FOGS], &header->lumps[LUMP_BRUSHES], &header->lumps[LUMP_BRUSHSIDES], &header->lumps[LUMP_PLANES] );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profWorldStage, COM_PROF_CAT_LOAD, "load.render.surfaces", "vk",
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	R_LoadSurfaces( &header->lumps[LUMP_SURFACES], &header->lumps[LUMP_DRAWVERTS], &header->lumps[LUMP_DRAWINDEXES] );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profWorldStage, (uint32_t)s_worldData.numsurfaces, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
	R_LoadMarksurfaces( &header->lumps[LUMP_LEAFSURFACES] );
	R_LoadNodesAndLeafs( &header->lumps[LUMP_NODES], &header->lumps[LUMP_LEAFS], &header->lumps[LUMP_PLANES] );
	R_LoadQ3IHVModelLighting( &header->lumps[LUMP_SURFACES], &header->lumps[LUMP_DRAWVERTS], &header->lumps[LUMP_LIGHTMAPS] );
	R_LoadSubmodels( &header->lumps[LUMP_MODELS] );
	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		R_LoadAdvertisements( &qlAdvertisementsLump );
	}
	R_LoadVisibility( &header->lumps[LUMP_VISIBILITY] );
	R_LoadEntities( &header->lumps[LUMP_ENTITIES] );
	R_LoadEntitySun();
	R_CSMReadAmbient( s_worldData.entityString, ri.gameId, tr.worldSun.ambientLight );
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		/* Alice reads no gridsize key: its light grid loader writes this
		 * cell as immediates before it touches the lump. F.A.K.K.2's maps
		 * need the same cell: with it every one of the thirty reproduces
		 * its lump's point count exactly. */
		s_worldData.lightGridSize[0] = FAKK_LIGHTGRID_SIZE_X;
		s_worldData.lightGridSize[1] = FAKK_LIGHTGRID_SIZE_Y;
		s_worldData.lightGridSize[2] = FAKK_LIGHTGRID_SIZE_Z;
	}
	if ( ravenOriginal.bytes ) {
		R_LoadRavenLightGrid( &header->lumps[LUMP_LIGHTGRID] );
		R_RavenInitLightStyles( &header->lumps[LUMP_LIGHTMAPS] );
	} else {
		R_LoadLightGrid( &header->lumps[LUMP_LIGHTGRID] );
	}
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		R_RitualModelLightsKeep();
	}

	// All BSP lumps have been parsed into renderer-owned storage; release the
	// raw BSP buffer before VBO upload and sidecar reads to minimize peak memory.
	fileBase = NULL;
	if ( translatedMap ) {
		ri.Free( buffer.v );
	} else {
		ri.FS_FreeFile( buffer.v );
	}
	buffer.v = NULL;

post_bsp_lumps:
	// Resolve after all material parsing: R_FindShader owns shared parser scratch.
	if ( tr.rtcwWorld.sunShader[0] )
		tr.sunShader = R_FindShader( tr.rtcwWorld.sunShader, LIGHTMAP_NONE, qtrue );

#ifdef USE_VBO
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileBegin( &profWorldStage, COM_PROF_CAT_LOAD, "load.render.world_vbo", "vk",
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE | COM_PROF_FLAG_GPU_UPLOAD );
#endif
	R_BuildWorldVBO( s_worldData.surfaces, s_worldData.numsurfaces );
#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profWorldStage, (uint32_t)s_worldData.numsurfaces, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
#endif

	tr.mapLoading = qfalse;

	s_worldData.dataSize = (byte *)ri.Hunk_Alloc(0, h_low) - startMarker;

	// only set tr.world now that we know the entire level has loaded properly
	tr.world = &s_worldData;
	s_jkaDistanceCullReady = ri.gameId == COM_GAME_JKA_MP && FnJKA_DistanceCullValid( s_jkaDistanceCull ) ? qtrue : qfalse;
	if ( s_jkaDistanceCullReady )
		ri.Printf( PRINT_DEVELOPER, "Academy distanceCull: %g (Fn world)\n", s_jkaDistanceCull );
	R_LoadGlobalFogForWorld();
	R_BuildSurfaceLightProxiesForWorld();
	R_LoadStaticMapLightsForWorld();

#ifdef USE_VULKAN
	vk_warm_pipelines( qtrue );
#endif

#ifdef FNTECH3_RENDERER_PROFILE_H
	R_ProfileEnd( &profWorldMap, (uint32_t)s_worldData.numsurfaces,
		(uint64_t)( s_worldData.dataSize > 0 ? s_worldData.dataSize : 0 ), 0, 0, COM_PROF_OUTCOME_OK );
#endif
	if ( COM_GAME_ID_IS_RITUAL( ri.gameId ) && ri.AliceLoadingStage ) {
		ri.AliceLoadingStage( 8 );
	}
}
