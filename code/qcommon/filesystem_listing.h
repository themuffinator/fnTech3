/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FILESYSTEM_LISTING_H
#define FILESYSTEM_LISTING_H

#include "q_shared.h"
#include "qcommon.h"

#if MAX_FOUND_FILES > 65535
#error "File list slot indices must fit in 16 bits"
#endif

/* Search order determines both the result order and the spelling of a
 * duplicate. Index the names already copied, never a transient Sys_ListFiles
 * pointer. Keep short lists allocation-free apart from the names themselves. */
typedef struct {
	char *names[MAX_FOUND_FILES];
	unsigned short *slots;
	unsigned mask;
	int count;
} fsFileList_t;

static unsigned FS_FileListSlot( const fsFileList_t *list, const char *name ) {
	const unsigned char *p = (const unsigned char *)name;
	unsigned hash = 2166136261u;
	unsigned slot;

	/* Unlike pak lookup, include everything after the first dot. Fold only
	 * the ASCII letters Q_stricmp treats as equal. */
	while ( *p ) {
		unsigned c = *p++;
		if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
		hash = ( hash ^ c ) * 16777619u;
	}
	slot = ( hash ^ ( hash >> 16 ) ) & list->mask;
	while ( list->slots[slot] ) {
		if ( !Q_stricmp( name, list->names[list->slots[slot] - 1] ) ) break;
		slot = ( slot + 1 ) & list->mask;
	}
	return slot;
}

static void FS_AddFileToList( fsFileList_t *list, const char *name ) {
	int i;
	if ( list->count >= MAX_FOUND_FILES - 1 ) return;

	if ( list->count < 32 ) {
		for ( i = 0; i < list->count; ++i ) {
			if ( !Q_stricmp( name, list->names[i] ) ) return;
		}
	} else {
		unsigned slot;
		/* Z_Malloc clears the slots. Zero means empty, so indices start at
		 * one. Grow at 75% occupancy to keep at least one free slot. */
		if ( !list->slots || (unsigned)list->count * 4 >= ( list->mask + 1 ) * 3 ) {
			unsigned size = list->slots ? ( list->mask + 1 ) * 2 : 64;
			if ( list->slots ) Z_Free( list->slots );
			list->slots = Z_Malloc( size * sizeof( *list->slots ) );
			list->mask = size - 1;
			for ( i = 0; i < list->count; ++i ) {
				slot = FS_FileListSlot( list, list->names[i] );
				list->slots[slot] = (unsigned short)( i + 1 );
			}
		}
		slot = FS_FileListSlot( list, name );
		if ( list->slots[slot] ) return;
		list->slots[slot] = (unsigned short)( list->count + 1 );
	}
	list->names[list->count++] = FS_CopyString( name );
}

/* Only offsets and depth are needed. A caller's path can be longer than a
 * pak entry, so never copy it into a fixed-size scratch buffer. */
static int FS_ListPathInfo( const char *name, int *depth, int *lastSeparator ) {
	int i;
	*depth = *lastSeparator = 0;
	for ( i = 0; name[i]; ++i ) {
		if ( name[i] == '/' || name[i] == '\\' ) {
			*lastSeparator = i;
			++*depth;
		}
	}
	return i;
}

#endif
