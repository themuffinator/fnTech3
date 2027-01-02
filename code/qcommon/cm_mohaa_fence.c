/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
Medal of Honor's per-pixel fence-mask collision.

Forty-six of Medal of Honor: Allied Assault 1.00's fifty-four maps place
CONTENTS_FENCE (0x2000) brushes on fences, grates, railings, rebar and barbed
wire, pairing each brush side with a side equation (fSeq, fTeq) and each
shader with a fenceMaskImage path (or "ignore" / "nomask"). Bounding-box and
capsule traces collide with a fence brush as solid, whereas point traces
(bullets, hitscans, AI line-of-sight) sample the mask bit at the plane entry
point (and, when transparent on entry and SURF_BACKSIDE is set on the exit
side, at the exit point): alpha >= 128 blocks the trace, alpha < 128 lets it
pass through.

Written anew from retail 1.00 map and asset measurements and OpenMoHAA's
cm_fencemask.c / cm_trace.c contract (GPL-2.0-or-later, reference only). Every
file decoder enforces strict bounds checks before every read and never drops
the map on a corrupt mask image (falling back to solid).
*/

#include <math.h>

#ifdef CM_MOHAA_FENCE_STANDALONE
#include "q_shared.h"
#else
#include "cm_local.h"
#endif
#include "cm_mohaa_fence.h"

static uint16_t CM_MOHAA_ReadLE16( const byte *p ) {
	return (uint16_t)( (uint16_t)p[0] | ( (uint16_t)p[1] << 8 ) );
}

static int32_t CM_MOHAA_ReadLE32( const byte *p ) {
	return (int32_t)( (uint32_t)p[0]
		| ( (uint32_t)p[1] << 8 )
		| ( (uint32_t)p[2] << 16 )
		| ( (uint32_t)p[3] << 24 ) );
}

static qboolean CM_MOHAA_FenceDimsValid( int width, int height, int *outPixels, int *outBitBytes ) {
	int pixels;

	if ( width <= 0 || height <= 0
		|| width > MOHAA_FENCEMASK_MAX_DIM || height > MOHAA_FENCEMASK_MAX_DIM ) {
		return qfalse;
	}
	pixels = width * height;
	if ( outPixels ) {
		*outPixels = pixels;
	}
	if ( outBitBytes ) {
		*outBitBytes = ( pixels + 7 ) >> 3;
	}
	return qtrue;
}

/*
====================
CM_MOHAA_DecodeFenceMaskFCM

Precomputed 1-bit fence mask (.fcm): 12-byte little-endian header
(version == 1, width, height) followed by ceil(width * height / 8) bit bytes.
====================
*/
qboolean CM_MOHAA_DecodeFenceMaskFCM( const byte *buffer, int length,
	int *outWidth, int *outHeight, const byte **outBits, int *outBitBytes ) {
	int version, width, height, bitBytes;

	if ( !buffer || length < 12 || !outWidth || !outHeight || !outBits || !outBitBytes ) {
		return qfalse;
	}
	version = CM_MOHAA_ReadLE32( buffer );
	width = CM_MOHAA_ReadLE32( buffer + 4 );
	height = CM_MOHAA_ReadLE32( buffer + 8 );
	if ( version != MOHAA_FENCEMASK_VERSION ) {
		return qfalse;
	}
	if ( !CM_MOHAA_FenceDimsValid( width, height, NULL, &bitBytes ) ) {
		return qfalse;
	}
	if ( length - 12 != bitBytes ) {
		return qfalse;
	}

	*outWidth = width;
	*outHeight = height;
	*outBits = buffer + 12;
	*outBitBytes = bitBytes;
	return qtrue;
}

/*
====================
CM_MOHAA_DecodeFenceMaskFTX

Ritual/2015 raw RGBA texture (.ftx): 12-byte header (width, height, has_alpha)
followed by width * height * 4 RGBA bytes. Only images with alpha produce a
mask; opaque images return qfalse so the caller treats them as solid.
====================
*/
qboolean CM_MOHAA_DecodeFenceMaskFTX( const byte *buffer, int length,
	void *( *allocFn )( int ),
	int *outWidth, int *outHeight, byte **outBits,
	qboolean *outAllOpaque, qboolean *outAllTransparent ) {
	int width, height, hasAlpha, pixels, bitBytes, i;
	const byte *rgba;
	byte *bits;
	qboolean hasOpaque = qfalse;
	qboolean hasTrans = qfalse;

	if ( !buffer || length < 12 || !allocFn || !outWidth || !outHeight || !outBits
		|| !outAllOpaque || !outAllTransparent ) {
		return qfalse;
	}

	width = CM_MOHAA_ReadLE32( buffer );
	height = CM_MOHAA_ReadLE32( buffer + 4 );
	hasAlpha = CM_MOHAA_ReadLE32( buffer + 8 );
	if ( !hasAlpha ) {
		return qfalse;
	}
	if ( !CM_MOHAA_FenceDimsValid( width, height, &pixels, &bitBytes ) ) {
		return qfalse;
	}
	if ( ( length - 12 ) / 4 < pixels ) {
		return qfalse;
	}

	rgba = buffer + 12;
	for ( i = 0; i < pixels; i++ ) {
		if ( rgba[i * 4 + 3] >= 128 ) {
			hasOpaque = qtrue;
		} else {
			hasTrans = qtrue;
		}
		if ( hasOpaque && hasTrans ) {
			break;
		}
	}

	*outWidth = width;
	*outHeight = height;
	*outBits = NULL;
	*outAllOpaque = ( hasOpaque && !hasTrans ) ? qtrue : qfalse;
	*outAllTransparent = ( !hasOpaque && hasTrans ) ? qtrue : qfalse;
	if ( !hasOpaque || !hasTrans ) {
		return qtrue;
	}

	bits = (byte *)allocFn( bitBytes );
	if ( !bits ) {
		return qfalse;
	}
	memset( bits, 0, (size_t)bitBytes );
	for ( i = 0; i < pixels; i++ ) {
		if ( rgba[i * 4 + 3] >= 128 ) {
			bits[i >> 3] |= (byte)( 1u << ( i & 7 ) );
		}
	}
	*outBits = bits;
	return qtrue;
}

/*
====================
CM_MOHAA_DecodeFenceMaskTGA

32-bit uncompressed (type 2) or RLE (type 10) Targa alpha channel packed into
a top-down 1-bit fence mask. Non-32-bit images have no alpha channel and return
qfalse (treated as solid); truncated or malformed inputs return qfalse safely.
====================
*/
qboolean CM_MOHAA_DecodeFenceMaskTGA( const byte *buffer, int length,
	void *( *allocFn )( int ),
	int *outWidth, int *outHeight, byte **outBits,
	qboolean *outAllOpaque, qboolean *outAllTransparent ) {
	int idLength, colorMapType, imageType, width, height, pixelSize, attributes;
	int pixels, bitBytes, pos, x, row, dstRow, dstIdx;
	qboolean topDown, hasOpaque = qfalse, hasTrans = qfalse;
	byte *bits;

	if ( !buffer || length < 18 || !allocFn || !outWidth || !outHeight || !outBits
		|| !outAllOpaque || !outAllTransparent ) {
		return qfalse;
	}

	idLength = buffer[0];
	colorMapType = buffer[1];
	imageType = buffer[2];
	width = (int)CM_MOHAA_ReadLE16( buffer + 12 );
	height = (int)CM_MOHAA_ReadLE16( buffer + 14 );
	pixelSize = buffer[16];
	attributes = buffer[17];

	if ( colorMapType != 0 || ( imageType != 2 && imageType != 10 ) || pixelSize != 32 ) {
		return qfalse;
	}
	if ( !CM_MOHAA_FenceDimsValid( width, height, &pixels, &bitBytes ) ) {
		return qfalse;
	}
	pos = 18 + idLength;
	if ( pos > length ) {
		return qfalse;
	}

	topDown = ( attributes & 0x20 ) != 0 ? qtrue : qfalse;

	/* First pass for uncompressed: check exact payload and scan for constant
	 * alpha so solid/empty masks need no bit buffer at all. */
	if ( imageType == 2 ) {
		if ( ( length - pos ) / 4 < pixels ) {
			return qfalse;
		}
		for ( dstIdx = 0; dstIdx < pixels; dstIdx++ ) {
			if ( buffer[pos + dstIdx * 4 + 3] >= 128 ) {
				hasOpaque = qtrue;
			} else {
				hasTrans = qtrue;
			}
			if ( hasOpaque && hasTrans ) {
				break;
			}
		}
		*outWidth = width;
		*outHeight = height;
		*outBits = NULL;
		*outAllOpaque = ( hasOpaque && !hasTrans ) ? qtrue : qfalse;
		*outAllTransparent = ( !hasOpaque && hasTrans ) ? qtrue : qfalse;
		if ( !hasOpaque || !hasTrans ) {
			return qtrue;
		}

		bits = (byte *)allocFn( bitBytes );
		if ( !bits ) {
			return qfalse;
		}
		memset( bits, 0, (size_t)bitBytes );
		for ( row = 0; row < height; row++ ) {
			dstRow = topDown ? row : ( height - 1 - row );
			for ( x = 0; x < width; x++ ) {
				if ( buffer[pos + 3] >= 128 ) {
					dstIdx = dstRow * width + x;
					bits[dstIdx >> 3] |= (byte)( 1u << ( dstIdx & 7 ) );
				}
				pos += 4;
			}
		}
		*outBits = bits;
		return qtrue;
	}

	/* RLE-compressed 32-bit TGA (type 10). Dry-validate packets and scan for
	 * constant alpha before allocating so malformed or uniform images never
	 * allocate a bit buffer. */
	{
		int scanPos = pos;
		int scanPixels = 0;

		while ( scanPixels < pixels ) {
			int packetHeader, packetCount, j;

			if ( scanPos >= length ) {
				return qfalse;
			}
			packetHeader = buffer[scanPos++];
			packetCount = 1 + ( packetHeader & 0x7f );
			if ( packetCount > pixels - scanPixels ) {
				return qfalse;
			}
			if ( packetHeader & 0x80 ) {
				if ( length - scanPos < 4 ) {
					return qfalse;
				}
				if ( buffer[scanPos + 3] >= 128 ) {
					hasOpaque = qtrue;
				} else {
					hasTrans = qtrue;
				}
				scanPos += 4;
			} else {
				if ( ( length - scanPos ) / 4 < packetCount ) {
					return qfalse;
				}
				for ( j = 0; j < packetCount; j++ ) {
					if ( buffer[scanPos + j * 4 + 3] >= 128 ) {
						hasOpaque = qtrue;
					} else {
						hasTrans = qtrue;
					}
				}
				scanPos += packetCount * 4;
			}
			scanPixels += packetCount;
		}
	}

	*outWidth = width;
	*outHeight = height;
	*outBits = NULL;
	*outAllOpaque = ( hasOpaque && !hasTrans ) ? qtrue : qfalse;
	*outAllTransparent = ( !hasOpaque && hasTrans ) ? qtrue : qfalse;
	if ( !hasOpaque || !hasTrans ) {
		return qtrue;
	}

	bits = (byte *)allocFn( bitBytes );
	if ( !bits ) {
		return qfalse;
	}
	memset( bits, 0, (size_t)bitBytes );

	row = 0;
	x = 0;
	while ( row < height ) {
		int packetHeader = buffer[pos++];
		int packetCount = 1 + ( packetHeader & 0x7f );
		int j;

		if ( packetHeader & 0x80 ) {
			const byte alpha = buffer[pos + 3];
			pos += 4;
			for ( j = 0; j < packetCount; j++ ) {
				if ( alpha >= 128 ) {
					dstRow = topDown ? row : ( height - 1 - row );
					dstIdx = dstRow * width + x;
					bits[dstIdx >> 3] |= (byte)( 1u << ( dstIdx & 7 ) );
				}
				x++;
				if ( x == width ) {
					x = 0;
					row++;
				}
			}
		} else {
			for ( j = 0; j < packetCount; j++ ) {
				const byte alpha = buffer[pos + 3];
				pos += 4;
				if ( alpha >= 128 ) {
					dstRow = topDown ? row : ( height - 1 - row );
					dstIdx = dstRow * width + x;
					bits[dstIdx >> 3] |= (byte)( 1u << ( dstIdx & 7 ) );
				}
				x++;
				if ( x == width ) {
					x = 0;
					row++;
				}
			}
		}
	}

	*outBits = bits;
	return qtrue;
}

/*
====================
CM_MOHAA_SampleFenceMask

Evaluate the mask bit at a world hit point using the brush side's ST equation.
Returns qtrue if the pixel is solid (blocks the point trace), qfalse if clear.
====================
*/
qboolean CM_MOHAA_SampleFenceMask( const cmMOHAAFenceMask_t *mask,
	const dsideEquationMOHAA_t *eq, const vec3_t hitPos ) {
	float s, t;
	int ix, iy, bitIndex;

	if ( !mask ) {
		return qtrue;
	}
	if ( mask->alwaysPass ) {
		return qfalse;
	}
	if ( !eq || !mask->data || mask->width <= 0 || mask->height <= 0 ) {
		return qtrue;
	}

	s = DotProduct( hitPos, eq->fSeq ) + eq->fSeq[3];
	t = DotProduct( hitPos, eq->fTeq ) + eq->fTeq[3];
	if ( !( s == s ) || !( t == t ) || s - s != 0.0f || t - t != 0.0f ) {
		return qtrue;
	}

	s -= floorf( s );
	t -= floorf( t );
	ix = (int)( s * (float)mask->width );
	iy = (int)( t * (float)mask->height );
	if ( ix < 0 ) {
		ix = 0;
	} else if ( ix >= mask->width ) {
		ix = mask->width - 1;
	}
	if ( iy < 0 ) {
		iy = 0;
	} else if ( iy >= mask->height ) {
		iy = mask->height - 1;
	}

	bitIndex = ix + iy * mask->width;
	return ( mask->data[bitIndex >> 3] & ( 1u << ( bitIndex & 7 ) ) ) != 0 ? qtrue : qfalse;
}

#ifndef CM_MOHAA_FENCE_STANDALONE

static cmMOHAAFenceMask_t cm_mohaaFenceIgnore = {
	"ignore", 0, 0, NULL, qtrue, NULL
};

static void *CM_MOHAA_FenceHunkAlloc( int bytes ) {
	return Hunk_Alloc( bytes, h_high );
}

static cmMOHAAFenceMask_t *CM_MOHAA_LoadFenceMask( cmMOHAAFence_t *fence, const char *maskName ) {
	cmMOHAAFenceMask_t *cached;
	char altPath[MAX_QPATH];
	void *fileBuf = NULL;
	int fileLen;
	int width = 0, height = 0, bitBytes = 0;
	const byte *fcmBits = NULL;
	byte *decodedBits = NULL;
	qboolean allOpaque = qfalse, allTransparent = qfalse;
	qboolean ok = qfalse;

	if ( !maskName || !maskName[0] ) {
		return NULL;
	}
	if ( !Q_stricmp( maskName, "nomask" ) ) {
		return NULL;
	}
	if ( !Q_stricmp( maskName, "ignore" ) ) {
		return &cm_mohaaFenceIgnore;
	}

	for ( cached = fence->maskCache; cached; cached = cached->next ) {
		if ( !Q_stricmp( maskName, cached->name ) ) {
			return cached->alwaysPass || cached->data ? cached : NULL;
		}
	}

	/* 1. Try precompiled .fcm alongside the mask path. */
	COM_StripExtension( maskName, altPath, sizeof( altPath ) );
	Q_strcat( altPath, sizeof( altPath ), ".fcm" );
	fileLen = FS_ReadFile( altPath, &fileBuf );
	if ( fileLen > 0 && fileBuf ) {
		if ( CM_MOHAA_DecodeFenceMaskFCM( (const byte *)fileBuf, fileLen,
			&width, &height, &fcmBits, &bitBytes ) ) {
			decodedBits = (byte *)Hunk_Alloc( bitBytes, h_high );
			Com_Memcpy( decodedBits, fcmBits, bitBytes );
			ok = qtrue;
		}
		FS_FreeFile( fileBuf );
		fileBuf = NULL;
	}

	/* 2. Try .ftx if no valid .fcm was found. */
	if ( !ok ) {
		COM_StripExtension( maskName, altPath, sizeof( altPath ) );
		Q_strcat( altPath, sizeof( altPath ), ".ftx" );
		fileLen = FS_ReadFile( altPath, &fileBuf );
		if ( fileLen > 0 && fileBuf ) {
			ok = CM_MOHAA_DecodeFenceMaskFTX( (const byte *)fileBuf, fileLen,
				CM_MOHAA_FenceHunkAlloc, &width, &height, &decodedBits,
				&allOpaque, &allTransparent );
			FS_FreeFile( fileBuf );
			fileBuf = NULL;
		}
	}

	/* 3. Fall back to the shader's TGA mask image (all 94 retail alpha masks). */
	if ( !ok ) {
		fileLen = FS_ReadFile( maskName, &fileBuf );
		if ( fileLen > 0 && fileBuf ) {
			ok = CM_MOHAA_DecodeFenceMaskTGA( (const byte *)fileBuf, fileLen,
				CM_MOHAA_FenceHunkAlloc, &width, &height, &decodedBits,
				&allOpaque, &allTransparent );
			FS_FreeFile( fileBuf );
			fileBuf = NULL;
		}
	}

	cached = (cmMOHAAFenceMask_t *)Hunk_Alloc( sizeof( *cached ), h_high );
	Q_strncpyz( cached->name, maskName, sizeof( cached->name ) );
	cached->next = fence->maskCache;
	fence->maskCache = cached;

	if ( !ok || allOpaque ) {
		/* NULL data caches the negative lookup as solid. */
		cached->width = 0;
		cached->height = 0;
		cached->data = NULL;
		cached->alwaysPass = qfalse;
		return NULL;
	}
	if ( allTransparent ) {
		cached->width = 0;
		cached->height = 0;
		cached->data = NULL;
		cached->alwaysPass = qtrue;
		return cached;
	}

	cached->width = width;
	cached->height = height;
	cached->data = decodedBits;
	cached->alwaysPass = qfalse;
	return cached;
}

/*
====================
CMod_LoadMOHAAFence

Populate per-map fence masks and brush-side ST equations for Medal of Honor
version 19 maps. Only shaders referenced by sides of CONTENTS_FENCE brushes
decode their mask image, so non-fence shaders incur zero image I/O.
====================
*/
void CMod_LoadMOHAAFence( const mohaa_translation_t *translation ) {
	cmMOHAAFence_t *fence;
	byte *usedOnFence;
	int i, j;

	cm.mohaaFence = NULL;
	cm.mohaaFenceCollision = qfalse;
	if ( !translation ) {
		return;
	}
	cm.mohaaFenceCollision = qtrue;

	if ( cm.numShaders <= 0 || cm.numBrushSides <= 0 ) {
		return;
	}

	usedOnFence = (byte *)Z_Malloc( (size_t)cm.numShaders );
	Com_Memset( usedOnFence, 0, (size_t)cm.numShaders );
	j = 0;
	for ( i = 0; i < cm.numBrushes; i++ ) {
		const cbrush_t *brush = &cm.brushes[i];
		int s;

		if ( !( brush->contents & MOHAA_CONTENTS_FENCE ) ) {
			continue;
		}
		j++;
		for ( s = 0; s < brush->numsides; s++ ) {
			const int sh = brush->sides[s].shaderNum;
			if ( sh >= 0 && sh < cm.numShaders ) {
				usedOnFence[sh] = 1;
			}
		}
	}
	if ( j == 0 ) {
		Z_Free( usedOnFence );
		return;
	}

	fence = (cmMOHAAFence_t *)Hunk_Alloc( sizeof( *fence ), h_high );
	fence->numShaders = cm.numShaders;
	fence->shaderMasks = (cmMOHAAFenceMask_t **)Hunk_Alloc(
		cm.numShaders * (int)sizeof( fence->shaderMasks[0] ), h_high );

	fence->numEquations = translation->numSideEquations;
	if ( fence->numEquations > 0 && translation->sideEquations ) {
		fence->equations = (dsideEquationMOHAA_t *)Hunk_Alloc(
			fence->numEquations * (int)sizeof( fence->equations[0] ), h_high );
		for ( i = 0; i < fence->numEquations; i++ ) {
			int k;
			for ( k = 0; k < 4; k++ ) {
				fence->equations[i].fSeq[k] = LittleFloat( translation->sideEquations[i].fSeq[k] );
				fence->equations[i].fTeq[k] = LittleFloat( translation->sideEquations[i].fTeq[k] );
			}
		}
	}

	fence->numBrushSides = cm.numBrushSides;
	fence->sideEquations = (int *)Hunk_Alloc(
		cm.numBrushSides * (int)sizeof( fence->sideEquations[0] ), h_high );
	for ( i = 0; i < cm.numBrushSides; i++ ) {
		int eqIdx = -1;
		if ( translation->brushSideEquations && i < translation->numBrushSides ) {
			eqIdx = translation->brushSideEquations[i];
			if ( eqIdx < 0 || eqIdx >= fence->numEquations ) {
				eqIdx = -1;
			}
		}
		fence->sideEquations[i] = eqIdx;
	}

	if ( translation->shaderFenceMasks ) {
		const int count = cm.numShaders < translation->numShaders ? cm.numShaders : translation->numShaders;
		for ( i = 0; i < count; i++ ) {
			if ( usedOnFence[i] ) {
				const char *maskName = translation->shaderFenceMasks + i * MAX_QPATH;
				fence->shaderMasks[i] = CM_MOHAA_LoadFenceMask( fence, maskName );
			}
		}
	}

	Z_Free( usedOnFence );
	cm.mohaaFence = fence;
}

qboolean CM_MOHAA_TraceThroughFenceReadOnly( const cmMOHAAFence_t *fence,
	const void *brushSidesBase, const vec3_t start, const vec3_t end,
	const void *brushSide, float traceFraction ) {
	const cbrushside_t *side = (const cbrushside_t *)brushSide;
	const cbrushside_t *base = (const cbrushside_t *)brushSidesBase;
	const cmMOHAAFenceMask_t *mask;
	const dsideEquationMOHAA_t *eq = NULL;
	ptrdiff_t sideIndex;
	vec3_t hitPos;
	int i;

	if ( !fence || !base || !side || !side->plane ) {
		return qtrue;
	}
	if ( side->shaderNum < 0 || side->shaderNum >= fence->numShaders ) {
		return qtrue;
	}
	mask = fence->shaderMasks[side->shaderNum];
	if ( !mask ) {
		return qtrue;
	}
	if ( mask->alwaysPass ) {
		return qfalse;
	}

	sideIndex = side - base;
	if ( sideIndex < 0 || sideIndex >= fence->numBrushSides ) {
		return qtrue;
	}
	i = fence->sideEquations[sideIndex];
	if ( i < 0 || i >= fence->numEquations || !fence->equations ) {
		return qtrue;
	}
	eq = &fence->equations[i];

	for ( i = 0; i < 3; i++ ) {
		hitPos[i] = start[i] + traceFraction * ( end[i] - start[i] )
			- (float)SURFACE_CLIP_EPSILON * side->plane->normal[i];
	}
	return CM_MOHAA_SampleFenceMask( mask, eq, hitPos );
}

qboolean CM_MOHAA_TraceThroughFence( const vec3_t start, const vec3_t end,
	const void *brushSide, float traceFraction ) {
	return CM_MOHAA_TraceThroughFenceReadOnly( cm.mohaaFence, cm.brushsides,
		start, end, brushSide, traceFraction );
}

#endif /* !CM_MOHAA_FENCE_STANDALONE */
