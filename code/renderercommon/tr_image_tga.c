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

#include "../qcommon/q_shared.h"
#include "../renderercommon/tr_public.h"

/*
========================================================================

TGA files are used for 24/32 bit images

========================================================================
*/

typedef struct _TargaHeader {
	unsigned char 	id_length, colormap_type, image_type;
	unsigned short	colormap_index, colormap_length;
	unsigned char	colormap_size;
	unsigned short	x_origin, y_origin, width, height;
	unsigned char	pixel_size, attributes;
} TargaHeader;

static unsigned short R_TGAReadLittleShort( const byte *data )
{
	return (unsigned short)( data[0] | ( data[1] << 8 ) );
}

/* A legal packet can span several rows. Check the entire packet stream
 * before allocating its output. The minimum compressed size alone cannot
 * rule out a short raw packet or an incomplete run near the end. */
static qboolean R_TGAValidPackets( const byte *src, const byte *end, unsigned remaining, unsigned channels )
{
	while ( remaining ) {
		unsigned header, count, bytes;
		if ( src == end ) {
			return qfalse;
		}
		header = *src++;
		count = 1 + ( header & 127 );
		bytes = ( header & 128 ) ? channels : count * channels;
		if ( count > remaining || bytes > (size_t)( end - src ) ) {
			return qfalse;
		}
		src += bytes;
		remaining -= count;
	}
	return qtrue;
}

/* MOHAA 1.00 main/Pak2.pk3 contains a type 2, 16-bit sharpflame2.tga
 * with one attribute bit. Follow the descriptor for A1RGB555 vs X1RGB555.
 * The asset establishes the format, not how the retail engine drew it. */
static void R_TGAExpand555( byte *dst, const byte *src, unsigned count, qboolean alpha )
{
	for ( ; count; --count, dst += 4, src += 2 ) {
		const unsigned word = R_TGAReadLittleShort( src );
		dst[0] = (byte)( ( ( word >> 10 ) & 31 ) * 255 / 31 );
		dst[1] = (byte)( ( ( word >> 5 ) & 31 ) * 255 / 31 );
		dst[2] = (byte)( ( word & 31 ) * 255 / 31 );
		dst[3] = !alpha || ( word & 0x8000 ) ? 255 : 0;
	}
}

static void R_TGAExpand( byte *dst, const byte *src, unsigned count, unsigned channels )
{
	switch ( channels ) {
	case 1:
		for ( ; count; --count, dst += 4, ++src ) {
			dst[0] = dst[1] = dst[2] = src[0];
			dst[3] = 255;
		}
		break;
	case 3:
		for ( ; count; --count, dst += 4, src += 3 ) {
			dst[0] = src[2];
			dst[1] = src[1];
			dst[2] = src[0];
			dst[3] = 255;
		}
		break;
	case 4:
		for ( ; count; --count, dst += 4, src += 4 ) {
			dst[0] = src[2];
			dst[1] = src[1];
			dst[2] = src[0];
			dst[3] = src[3];
		}
		break;
	}
}

static void R_TGADecodePackets( byte *dst, const byte *src, unsigned columns, unsigned rows, unsigned channels )
{
	unsigned count = 0, repeat = 0;
	byte color[4];

	while ( rows ) {
		byte *pixel = dst + ( --rows * columns * 4 );
		unsigned space = columns;

		while ( space ) {
			unsigned span;
			if ( !count ) {
				const unsigned header = *src++;
				count = 1 + ( header & 127 );
				repeat = header & 128;
				if ( repeat ) {
					R_TGAExpand( color, src, 1, channels );
					src += channels;
				}
			}
			span = count < space ? count : space;
			if ( repeat ) {
				unsigned i;
				for ( i = 0; i < span; ++i ) {
					Com_Memcpy( pixel + i * 4, color, 4 );
				}
			} else {
				R_TGAExpand( pixel, src, span, channels );
				src += span * channels;
			}
			pixel += span * 4;
			count -= span;
			space -= span;
		}
	}
}

void R_LoadTGA( const char *name, byte **pic, int *width, int *height )
{
	unsigned columns, rows, channels, numPixels;
	const byte *buf_p, *end;
	void *file = NULL;
	TargaHeader targa_header;
	byte *targa_rgba;
	int length;
	qboolean mohaa555;
	const qboolean jediRows = ( ri.gameId == COM_GAME_JKA_SP || ri.gameId == COM_GAME_JKA_MP ||
		ri.gameId == COM_GAME_JK2_SP || ri.gameId == COM_GAME_JK2_MP ) ? qtrue : qfalse;

#define TGA_ERROR( ... ) do { \
		ri.FS_FreeFile( file ); \
		ri.Error( ERR_DROP, __VA_ARGS__ ); \
		return; \
	} while ( 0 )

	*pic = NULL;
	if ( width ) {
		*width = 0;
	}
	if ( height ) {
		*height = 0;
	}

	length = ri.FS_ReadFile( name, &file );
	if ( !file ) {
		return;
	}
	if ( length < 0 ) {
		ri.FS_FreeFile( file );
		return;
	}
	if ( length < 18 ) {
		TGA_ERROR( "LoadTGA: header too short (%s)", name );
	}

	buf_p = (const byte *)file;
	end = buf_p + length;
	targa_header.id_length = buf_p[0];
	targa_header.colormap_type = buf_p[1];
	targa_header.image_type = buf_p[2];
	targa_header.colormap_index = R_TGAReadLittleShort( &buf_p[3] );
	targa_header.colormap_length = R_TGAReadLittleShort( &buf_p[5] );
	targa_header.colormap_size = buf_p[7];
	targa_header.x_origin = R_TGAReadLittleShort( &buf_p[8] );
	targa_header.y_origin = R_TGAReadLittleShort( &buf_p[10] );
	targa_header.width = R_TGAReadLittleShort( &buf_p[12] );
	targa_header.height = R_TGAReadLittleShort( &buf_p[14] );
	targa_header.pixel_size = buf_p[16];
	targa_header.attributes = buf_p[17];

	buf_p += 18;

	if ( targa_header.image_type != 2 && targa_header.image_type != 10 && targa_header.image_type != 3 ) {
		TGA_ERROR( "LoadTGA: Only type 2 (RGB), 3 (gray), and 10 (RGB) TGA images supported (%s)", name );
	}
	if ( targa_header.colormap_type != 0 ) {
		TGA_ERROR( "LoadTGA: colormaps not supported (%s)", name );
	}
	/* Retail Academy rejects oriented RLE (jamp.exe 0x49dd4a..0x49dd61), as
	 * does Outcast (jk2mp 0x47c244..0x47c252, jk2sp 0x46b144..0x46b152).
	 * Their uncompressed font atlases do use top-down rows; decode those into
	 * the same engine image storage rather than treating the flag as advisory. */
	if ( jediRows && targa_header.image_type == 10 && ( targa_header.attributes & 0x30 ) ) {
		TGA_ERROR( "LoadTGA: Jedi RLE images require bottom-to-top rows (%s)", name );
	}
	mohaa555 = ( ri.gameId == COM_GAME_MOHAA && targa_header.image_type == 2 &&
		targa_header.pixel_size == 16 && ( targa_header.attributes & 15 ) <= 1 ) ? qtrue : qfalse;
	if ( !mohaa555 && targa_header.pixel_size != 32 && targa_header.pixel_size != 24 &&
		!( targa_header.image_type == 3 && targa_header.pixel_size == 8 ) ) {
		TGA_ERROR( "LoadTGA: illegal pixel_size '%d' in file '%s'", targa_header.pixel_size, name );
	}

	columns = targa_header.width;
	rows = targa_header.height;
	channels = targa_header.pixel_size / 8;
	if ( end - buf_p < targa_header.id_length ) {
		TGA_ERROR( "LoadTGA: header too short (%s)", name );
	}
	buf_p += targa_header.id_length;

	/* ri.Malloc accepts a signed byte count. Check both the expanded and
	 * on-disk sizes in wide arithmetic before narrowing or allocating. */
	{
		const uint64_t pixels = (uint64_t)columns * rows;
		const uint64_t available = (uint64_t)( end - buf_p );
		uint64_t needed;
		if ( !pixels || pixels > INT_MAX / 4 ) {
			TGA_ERROR( "LoadTGA: %s has an invalid image size", name );
		}
		numPixels = (unsigned)( pixels * 4 );
		if ( targa_header.image_type == 10 ) {
			needed = ( ( pixels + 127 ) / 128 ) * ( 1 + channels );
		} else {
			needed = pixels * channels;
		}
		if ( needed > available ) {
			TGA_ERROR( "LoadTGA: file truncated (%s)", name );
		}
		if ( targa_header.image_type == 10 && !R_TGAValidPackets( buf_p, end, (unsigned)pixels, channels ) ) {
			TGA_ERROR( "LoadTGA: invalid or truncated RLE packet (%s)", name );
		}
	}

	targa_rgba = (byte *)ri.Malloc (numPixels);
	if ( !targa_rgba ) {
		TGA_ERROR( "LoadTGA: allocation failed (%s)", name );
	}
#undef TGA_ERROR

	if ( targa_header.image_type == 10 ) {
		R_TGADecodePackets( targa_rgba, buf_p, columns, rows, channels );
	} else {
		unsigned row;
		/* Primary row selection: jamp.exe 0x49dd7b..0x49dda5,
		 * jk2mp.exe 0x47c272..0x47c29e, jk2sp.exe 0x46b172..0x46b19e.
		 * Write top-down rows directly, avoiding a second image pass. */
		const qboolean topDown = jediRows && ( targa_header.attributes & 0x20 ) ? qtrue : qfalse;
		for ( row = 0; row < rows; ++row ) {
			const unsigned dest = topDown ? row : rows - 1 - row;
			byte *dst = targa_rgba + dest * columns * 4;
			if ( mohaa555 ) {
				R_TGAExpand555( dst, buf_p, columns, ( targa_header.attributes & 1 ) ? qtrue : qfalse );
			} else {
				R_TGAExpand( dst, buf_p, columns, channels );
			}
			buf_p += columns * channels;
		}
	}

	/* RTCW SP/MP (WolfSP.exe 0x456c0e, WolfMP.exe 0x46a55e) and Enemy
	 * Territory ignore bit 0x20 silently. */
	if ( ( targa_header.attributes & 0x20 ) && ri.gameId != COM_GAME_WOLFET &&
		ri.gameId != COM_GAME_RTCW_SP && ri.gameId != COM_GAME_RTCW_MP && !jediRows ) {
		ri.Printf( PRINT_WARNING, "WARNING: '%s' TGA file header declares top-down image, ignoring\n", name );
	}
	ri.FS_FreeFile( file );
	if ( width ) {
		*width = columns;
	}
	if ( height ) {
		*height = rows;
	}
	*pic = targa_rgba;
}
