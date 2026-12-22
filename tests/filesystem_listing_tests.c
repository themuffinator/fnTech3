/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "filesystem_listing.h"
#include <assert.h>

static int live, comparisons;
void *Z_Malloc( int size ) {
	void *p = calloc( 1, size );
	assert( p );
	++live;
	return p;
}
void Z_Free( void *p ) {
	assert( p );
	--live;
	free( p );
}
char *FS_CopyString( const char *name ) {
	return strcpy( Z_Malloc( (int)strlen( name ) + 1 ), name );
}
int Q_stricmp( const char *a, const char *b ) {
	++comparisons;
	for ( ;; ) {
		int x = (unsigned char)*a++, y = (unsigned char)*b++;
		if ( x >= 'A' && x <= 'Z' ) x += 'a' - 'A';
		if ( y >= 'A' && y <= 'Z' ) y += 'a' - 'A';
		if ( x != y || !x ) return x - y;
	}
}

int main( void ) {
	fsFileList_t list = { 0 };
	int depth, last, i;
	char name[64], longPath[4097];

	memset( longPath, 'a', sizeof( longPath ) );
	longPath[2000] = '\\';
	longPath[4000] = '/';
	longPath[4096] = 0;
	assert( FS_ListPathInfo( longPath, &depth, &last ) == 4096 );
	assert( depth == 2 && last == 4000 );
	assert( !FS_ListPathInfo( "", &depth, &last ) && !depth && !last );

	FS_AddFileToList( &list, "A/B" );
	FS_AddFileToList( &list, "a/b" );
	FS_AddFileToList( &list, "a\\b" );
	assert( list.count == 2 && !list.slots );
	/* The suffix varies after a dot, where the pak hash stops. */
	for ( i = 2; i < MAX_FOUND_FILES - 1; ++i ) {
		sprintf( name, "file.%d.cfg", i );
		FS_AddFileToList( &list, name );
		sprintf( name, "File.%d.CFG", i );
		FS_AddFileToList( &list, name );
		assert( list.count == i + 1 );
	}
	assert( comparisons < MAX_FOUND_FILES * 20 );
	FS_AddFileToList( &list, "overflow" );
	assert( list.count == MAX_FOUND_FILES - 1 );
	assert( !strcmp( list.names[0], "A/B" ) && !strcmp( list.names[1], "a\\b" ) );
	for ( i = 2; i < list.count; ++i ) {
		sprintf( name, "file.%d.cfg", i );
		assert( !strcmp( name, list.names[i] ) );
	}
	printf( "%d names, %d comparisons\n", list.count, comparisons );
	for ( i = 0; i < list.count; ++i ) Z_Free( list.names[i] );
	Z_Free( list.slots );
	assert( !live );
	return 0;
}
