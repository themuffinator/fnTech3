/*
 * In-memory tests for the shared TGA and PCX readers. Exercise the real
 * renderer import boundary, including non-returning ERR_DROP and failed
 * allocations. No file or image allocation may survive a failed load.
 */

#include "../code/qcommon/q_shared.h"
#include "../code/renderercommon/tr_public.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void R_LoadTGA( const char *name, byte **pic, int *width, int *height );
void R_LoadPCX( const char *name, byte **pic, int *width, int *height );
typedef void ( *loader_t )( const char *, byte **, int *, int * );

refimport_t ri;

#define CHECK( expression ) do { \
		if ( !( expression ) ) { \
			fprintf( stderr, "Fixture at line %d, check at line %d failed: %s\n", \
				fixtureLine, __LINE__, #expression ); \
			exit( EXIT_FAILURE ); \
		} \
	} while ( 0 )

static byte storage[2048], output[4096 + 2];
static byte *const file = storage + 1; // Exercise unaligned header access.
static int fixtureLine, length, fileLive, requested, allocated, denyAllocation;
static int width, height;
static byte *pic;
static jmp_buf dropped;

static int Read( const char *name, void **buffer )
{
	(void)name;
	CHECK( !fileLive );
	fileLive = 1;
	*buffer = file;
	return length;
}

static void Release( void *buffer )
{
	CHECK( fileLive && buffer == file );
	fileLive = 0;
}

static void *Allocate( int size )
{
	CHECK( !requested && size > 0 && size <= (int)sizeof( output ) - 2 );
	requested = size;
	if ( denyAllocation ) {
		return NULL;
	}
	allocated = 1;
	memset( output, 0xa5, sizeof( output ) );
	return output + 1;
}

static void Free( void *buffer )
{
	CHECK( allocated && buffer == output + 1 );
	CHECK( output[0] == 0xa5 && output[requested + 1] == 0xa5 );
	allocated = 0;
}

static void NORETURN QDECL Error( errorParm_t level, const char *format, ... )
{
	CHECK( level == ERR_DROP && format && *format );
	CHECK( !fileLive && !allocated );
	longjmp( dropped, 1 );
}

static void QDECL Print( printParm_t level, const char *format, ... )
{
	(void)level;
	(void)format;
}

static void Load( int line, loader_t loader, int w, int h, int expectedBytes )
{
	fixtureLine = line;
	CHECK( !fileLive && !allocated );
	requested = 0;
	pic = file;
	width = height = -1;
	if ( setjmp( dropped ) == 0 ) {
		loader( "fixture", &pic, &width, &height );
		CHECK( loader == R_LoadPCX || w || length < 0 );
	} else {
		CHECK( loader == R_LoadTGA && !w );
	}
	CHECK( !fileLive && width == w && height == h );
	CHECK( requested == expectedBytes );
	if ( w ) {
		CHECK( allocated && pic == output + 1 && requested == 4 * w * h );
	} else {
		CHECK( !allocated && !pic );
	}
	denyAllocation = 0;
}

static void Put16( int offset, int value )
{
	file[offset] = (byte)value;
	file[offset + 1] = (byte)( value >> 8 );
}

static void TGA( byte type, byte bits, int w, int h, const byte *data, size_t bytes )
{
	memset( storage, 0, sizeof( storage ) );
	file[0] = 2;
	file[2] = type;
	Put16( 12, w );
	Put16( 14, h );
	file[16] = bits;
	memcpy( file + 20, data, bytes );
	length = 20 + (int)bytes;
}

static void TestTGA( void )
{
	/* Raw and repeat packets both cross rows, with non-opaque alpha. */
	static const byte packets[] = {
		2, 3, 2, 1, 4, 7, 6, 5, 8, 11, 10, 9, 12,
		0x82, 15, 14, 13, 16
	};
	static const byte expected[] = {
		13, 14, 15, 16, 13, 14, 15, 16,
		9, 10, 11, 12, 13, 14, 15, 16,
		1, 2, 3, 4, 5, 6, 7, 8
	};
	static const byte run[] = { 0xff, 10, 20, 30 };
	static const byte gray[] = { 2, 3, 4, 5 };
	static const byte rgb[] = { 10, 20, 30 };
	int i;

	TGA( 10, 32, 2, 3, packets, sizeof( packets ) );
	Load( __LINE__, R_LoadTGA, 2, 3, 24 );
	CHECK( !memcmp( pic, expected, sizeof( expected ) ) );
	Free( pic );

	/* Every truncated prefix fails before allocation, including a partial
	 * run after a complete raw packet and a missing final packet. */
	for ( length = 0; length < 20 + (int)sizeof( packets ); ++length ) {
		Load( __LINE__, R_LoadTGA, 0, 0, 0 );
	}
	file[20] = 6;
	Load( __LINE__, R_LoadTGA, 0, 0, 0 );

	TGA( 10, 24, 8, 16, run, sizeof( run ) );
	Load( __LINE__, R_LoadTGA, 8, 16, 512 );
	for ( i = 0; i < 128; ++i ) {
		CHECK( !memcmp( pic + i * 4, "\x1e\x14\x0a\xff", 4 ) );
	}
	Free( pic );
	Put16( 14, 15 ); // Run longer than the image.
	Load( __LINE__, R_LoadTGA, 0, 0, 0 );

	TGA( 3, 8, 2, 2, gray, sizeof( gray ) );
	file[17] = 0x20; // The default policy ignores the top-down bit.
	Load( __LINE__, R_LoadTGA, 2, 2, 16 );
	for ( i = 0; i < 4; i++ ) {
		CHECK( pic[4 * i] == gray[i ^ 2] && pic[4 * i + 3] == 255 );
		CHECK( pic[4 * i] == pic[4 * i + 1] && pic[4 * i] == pic[4 * i + 2] );
	}
	Free( pic );
	file[16] = 0;
	Load( __LINE__, R_LoadTGA, 0, 0, 0 );
	TGA( 2, 24, 1, 1, rgb, sizeof( rgb ) );
	Load( __LINE__, R_LoadTGA, 1, 1, 4 );
	CHECK( !memcmp( pic, "\x1e\x14\x0a\xff", 4 ) );
	Free( pic );
	denyAllocation = 1;
	Load( __LINE__, R_LoadTGA, 0, 0, 4 );
	Put16( 12, 65535 );
	Put16( 14, 65535 );
	Load( __LINE__, R_LoadTGA, 0, 0, 0 );
	length = -1;
	Load( __LINE__, R_LoadTGA, 0, 0, 0 );
}

static void PCX( int w, int h, int stride, const byte *data, size_t bytes )
{
	int i;
	byte *palette = file + 128 + bytes + 1;
	memset( storage, 0, sizeof( storage ) );
	file[0] = 10;
	file[1] = 5;
	file[2] = 1;
	file[3] = 8;
	Put16( 8, w - 1 );
	Put16( 10, h - 1 );
	file[65] = 1;
	Put16( 66, stride );
	memcpy( file + 128, data, bytes );
	palette[-1] = 0x0c;
	for ( i = 0; i < 256; ++i ) {
		palette[i * 3] = (byte)i;
		palette[i * 3 + 1] = (byte)( 255 - i );
		palette[i * 3 + 2] = 42;
	}
	length = 128 + (int)bytes + 769;
}

static void TestPCX( void )
{
	/* The run covers a visible pixel, padding, then the next row's first
	 * pixel. 0xff is an escaped palette index, not a transparency key. */
	static const byte data[] = { 1, 2, 0xc3, 3, 4, 0xc1, 255, 55 };
	static const byte expected[] = { 1, 2, 3, 3, 4, 255 };
	static const byte broken[] = { 1, 2, 0xc1 };
	byte edge[34];
	int i;

	PCX( 3, 2, 4, data, sizeof( data ) );
	Put16( 4, 12 ); Put16( 8, 14 );
	Put16( 6, 9 ); Put16( 10, 10 );
	Load( __LINE__, R_LoadPCX, 3, 2, 24 );
	for ( i = 0; i < 6; ++i ) {
		CHECK( pic[i * 4] == expected[i] && pic[i * 4 + 1] == 255 - expected[i] );
		CHECK( pic[i * 4 + 2] == 42 && pic[i * 4 + 3] == 255 );
	}
	Free( pic );
	denyAllocation = 1;
	Load( __LINE__, R_LoadPCX, 0, 0, 24 );
	Put16( 66, 2 );
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );
	Put16( 66, 4 );
	Put16( 4, 15 );
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );

	/* 16 full runs of 63 followed by 16 pixels. */
	memset( edge, 0xff, sizeof( edge ) );
	edge[32] = 0xd0;
	PCX( 1024, 1, 0, edge, sizeof( edge ) );
	Load( __LINE__, R_LoadPCX, 1024, 1, 4096 );
	CHECK( !memcmp( pic + 4092, "\xff\x00\x2a\xff", 4 ) );
	Free( pic );
	Put16( 8, 1024 );
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );
	Put16( 8, 65535 );
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );

	PCX( 3, 1, 3, broken, sizeof( broken ) );
	Load( __LINE__, R_LoadPCX, 0, 0, 12 ); // Missing run index before the palette.
	file[128] = 0xc0;
	Load( __LINE__, R_LoadPCX, 0, 0, 12 ); // Zero run.
	file[128] = 0xc4;
	Load( __LINE__, R_LoadPCX, 0, 0, 12 ); // Overlong run.
	file[length - 769] = 0;
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );
	length = 128;
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );
	length = -1;
	Load( __LINE__, R_LoadPCX, 0, 0, 0 );
}

int main( void )
{
	ri.FS_ReadFile = Read;
	ri.FS_FreeFile = Release;
	ri.Malloc = Allocate;
	ri.Free = Free;
	ri.Printf = Print;
	ri.Error = Error;
	TestTGA();
	TestPCX();
	return 0;
}
