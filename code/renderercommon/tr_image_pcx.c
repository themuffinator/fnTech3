/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
              2008 Ludwig Nussel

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

PCX files are used for 8 bit images

========================================================================
*/

#define PCX_HEADER_BYTES 128
#define PCX_PALETTE_BYTES ( 256 * 3 )

static int R_PCXReadLittleShort( const byte *data )
{
	return data[0] | ( data[1] << 8 );
}

/* The palette marker is the exclusive end of the compressed data. A packet
 * can cross a scanline in old files. Consume its padding without drawing it
 * or losing the run's remaining pixels on the following line. */
static qboolean R_PCXDecode( const byte *src, const byte *marker, byte *dst,
	int width, int height, int stride )
{
	const byte *palette = marker + 1;
	int row, run = 0;
	byte rgba[4] = { 0, 0, 0, 255 };

	for ( row = 0; row < height; ++row ) {
		int column = 0;
		while ( column < stride ) {
			int count, visible;

			if ( !run ) {
				int index;
				if ( src == marker ) {
					return qfalse;
				}
				index = *src++;
				if ( index >= 0xc0 ) {
					run = index & 0x3f;
					if ( !run || src == marker ) {
						return qfalse;
					}
					index = *src++;
				} else {
					run = 1;
				}
				Com_Memcpy( rgba, palette + 3 * index, 3 );
			}

			count = run < stride - column ? run : stride - column;
			visible = count < width - column ? count : width - column;
			for ( ; visible > 0; --visible ) {
				Com_Memcpy( dst, rgba, 4 );
				dst += 4;
			}
			column += count;
			run -= count;
		}
	}
	return run == 0 ? qtrue : qfalse;
}

void R_LoadPCX( const char *filename, byte **pic, int *width, int *height )
{
	void *file = NULL;
	const byte *pcx, *marker;
	byte *out;
	int len, w, h, stride;

	if ( width ) {
		*width = 0;
	}
	if ( height ) {
		*height = 0;
	}
	*pic = NULL;

	len = ri.FS_ReadFile( filename, &file );
	if ( !file ) {
		return;
	}
	if ( len < PCX_HEADER_BYTES ) {
		ri.Printf( PRINT_ALL, "PCX truncated: %s\n", filename );
		ri.FS_FreeFile( file );
		return;
	}

	pcx = (const byte *)file;
	/* PCX stores inclusive bounds. QLSRP's LoadPCX checks xmax and
	 * ymax against 1024 before adding one, so a 1024-pixel edge is legal.
	 * Keep the arithmetic wide through validation, including 0xffff. */
	w = R_PCXReadLittleShort( pcx + 8 ) - R_PCXReadLittleShort( pcx + 4 ) + 1;
	h = R_PCXReadLittleShort( pcx + 10 ) - R_PCXReadLittleShort( pcx + 6 ) + 1;
	stride = R_PCXReadLittleShort( pcx + 66 );
	if ( !stride ) {
		stride = w; // Legacy images with no declared stride are tightly packed.
	}
	if ( pcx[0] != 0x0a || pcx[1] != 5 || pcx[2] != 1 ||
		pcx[3] != 8 || pcx[65] != 1 ||
		w < 1 || h < 1 || w > 1024 || h > 1024 || stride < w ) {
		ri.Printf( PRINT_ALL, "Bad or unsupported pcx file %s (%dx%d@%d)\n", filename, w, h, pcx[3] );
		ri.FS_FreeFile( file );
		return;
	}

	if ( len < PCX_HEADER_BYTES + 1 + PCX_PALETTE_BYTES ||
		pcx[len - PCX_PALETTE_BYTES - 1] != 0x0c ) {
		ri.Printf( PRINT_ALL, "PCX missing palette: %s\n", filename );
		ri.FS_FreeFile( file );
		return;
	}
	marker = pcx + ( len - PCX_PALETTE_BYTES - 1 );
	out = (byte *)ri.Malloc( 4 * w * h );
	if ( !out ) {
		ri.Printf( PRINT_WARNING, "Could not allocate PCX image: %s\n", filename );
		ri.FS_FreeFile( file );
		return;
	}
	if ( !R_PCXDecode( pcx + PCX_HEADER_BYTES, marker, out, w, h, stride ) ) {
		ri.Printf( PRINT_ALL, "Truncated or invalid PCX data: %s\n", filename );
		ri.Free( out );
		ri.FS_FreeFile( file );
		return;
	}

	ri.FS_FreeFile( file );
	if ( width ) {
		*width = w;
	}
	if ( height ) {
		*height = h;
	}
	*pic = out;
}
