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
/*****************************************************************************
 * name:		files.c
 *
 * desc:		handle based filesystem for Quake III Arena 
 *
 * $Archive: /MissionPack/code/qcommon/files.c $
 *
 *****************************************************************************/


#include "q_shared.h"
#include "qcommon.h"
#include "profile.h"
#include "jobs.h"
#include "filesystem_write_bounds.h"
#include "filesystem_listing.h"
#include <limits.h>
#include "q3_pak_contract.h"
#include "unzip.h"
#include "quakelive_pk3_xor.h"

/*
=============================================================================

QUAKE3 FILESYSTEM

All of Quake's data access is through a hierarchical file system, but the contents of 
the file system can be transparently merged from several sources.

A "qpath" is a reference to game file data.  MAX_ZPATH is 256 characters, which must include
a terminating zero. "..", "\\", and ":" are explicitly illegal in qpaths to prevent any
references outside the quake directory system.

The "base path" is the path to the directory holding all the game directories and usually
the executable.  It defaults to ".", but can be overridden with a "+set fs_basepath c:\quake3"
command line to allow code debugging in a different directory.  Basepath cannot
be modified at all after startup.  Any files that are created (demos, screenshots,
etc) will be created relative to the base path, so base path should usually be writable.

The "cd path" is the path to an alternate hierarchy that will be searched if a file
is not located in the base path.  A user can do a partial install that copies some
data to a base path created on their hard drive and leave the rest on the cd.  Files
are never written to the cd path.  It defaults to a value set by the installer, like
"e:\quake3", but it can be overridden with "+set fs_cdpath g:\quake3".

If a user runs the game directly from a CD, the base path would be on the CD.  This
should still function correctly, but all file writes will fail (harmlessly).

The "home path" is the path used for all write access. On win32 systems we have "base path"
== "home path", but on *nix systems the base installation is usually read-only, and
"home path" points to ~/.q3a or similar

The user can also install custom mods and content in "home path", so it should be searched
along with "home path" and "cd path" for game content.


The "base game" is the directory under the paths where data comes from by default, and
can be either "baseq3" or "demoq3".

The "current game" may be the same as the base game, or it may be the name of another
directory under the paths that should be searched for files before looking in the base game.
This is the basis for addons.

Clients automatically set the game directory after receiving a gamestate from a server,
so only servers need to worry about +set fs_game.

No other directories outside of the base game and current game will ever be referenced by
filesystem functions.

To save disk space and speed loading, directory trees can be collapsed into zip files.
The files use a ".pk3" extension to prevent users from unzipping them accidentally, but
otherwise the are simply normal uncompressed zip files.  A game directory can have multiple
zip files of the form "pak0.pk3", "pak1.pk3", etc.  Zip files are searched in decending order
from the highest number to the lowest, and will always take precedence over the filesystem.
This allows a pk3 distributed as a patch to override all existing data.

Because we will have updated executables freely available online, there is no point to
trying to restrict demo / oem versions of the game with code changes.  Demo / oem versions
should be exactly the same executables as release versions, but with different data that
automatically restricts where game media can come from to prevent add-ons from working.

After the paths are initialized, quake will look for the product.txt file.  If not
found and verified, the game will run in restricted mode.  In restricted mode, only 
files contained in demoq3/pak0.pk3 will be available for loading, and only if the zip header is
verified to not have been modified.  A single exception is made for q3config.cfg.  Files
can still be written out in restricted mode, so screenshots and demos are allowed.
Restricted mode can be tested by setting "+set fs_restrict 1" on the command line, even
if there is a valid product.txt under the basepath or cdpath.

If not running in restricted mode, and a file is not found in any local filesystem,
an attempt will be made to download it and save it under the base path.

If the "fs_copyfiles" cvar is set to 1, then every time a file is sourced from the cd
path, it will be copied over to the base path.  This is a development aid to help build
test releases and to copy working sets over slow network links.

File search order: when FS_FOpenFileRead gets called it will go through the fs_searchpaths
structure and stop on the first successful hit. fs_searchpaths is built with successive
calls to FS_AddGameDirectory

Additionally, we search in several subdirectories:
current game is the current mode
base game is a variable to allow mods based on other mods
(such as baseq3 + missionpack content combination in a mod for instance)
BASEGAME is the hardcoded base game ("baseq3")

e.g. the qpath "sound/newstuff/test.wav" would be searched for in the following places:

home path + current game's zip files
home path + current game's directory
base path + current game's zip files
base path + current game's directory
cd path + current game's zip files
cd path + current game's directory

home path + base game's zip file
home path + base game's directory
base path + base game's zip file
base path + base game's directory
cd path + base game's zip file
cd path + base game's directory

home path + BASEGAME's zip file
home path + BASEGAME's directory
base path + BASEGAME's zip file
base path + BASEGAME's directory
cd path + BASEGAME's zip file
cd path + BASEGAME's directory

server download, to be written to home path + current game's directory


The filesystem can be safely shutdown and reinitialized with different
basedir / cddir / game combinations, but all other subsystems that rely on it
(sound, video) must also be forced to restart.

Because the same files are loaded by both the clip model (CM_) and renderer (TR_)
subsystems, a simple single-file caching scheme is used.  The CM_ subsystems will
load the file with a request to cache.  Only one file will be kept cached at a time,
so any models that are going to be referenced by both subsystems should alternate
between the CM_ load function and the ref load function.

TODO: A qpath that starts with a leading slash will always refer to the base game, even if another
game is currently active.  This allows character models, skins, and sounds to be downloaded
to a common directory no matter which game is active.

How to prevent downloading zip files?
Pass pk3 file names in systeminfo, and download before FS_Restart()?

Aborting a download disconnects the client from the server.

How to mark files as downloadable?  Commercial add-ons won't be downloadable.

Non-commercial downloads will want to download the entire zip file.
the game would have to be reset to actually read the zip in

Auto-update information

Path separators

Casing

  separate server gamedir and client gamedir, so if the user starts
  a local game after having connected to a network game, it won't stick
  with the network game.

  allow menu options for game selection?

Read / write config to floppy option.

Different version coexistence?

When building a pak file, make sure a q3config.cfg isn't present in it,
or configs will never get loaded from disk!

  todo:

  downloading (outside fs?)
  game directory passing and restarting

=============================================================================

*/

// every time a new demo pk3 file is built, this checksum must be updated.
// the easiest way to get it is to just run the game and see what it spits out
#define	DEMO_PAK0_CHECKSUM	2985612116u
static const unsigned pak_checksums[] = {
	1566731103u,
	298122907u,
	412165236u,
	2991495316u,
	1197932710u,
	4087071573u,
	3709064859u,
	908855077u,
	977125798u
};

// if this is defined, the executable positively won't work with any paks other
// than the demo pak, even if productid is present.  This is only used for our
// last demo release to prevent the mac and linux users from using the demo
// executable with the production windows pak before the mac/linux products
// hit the shelves a little later
// NOW defined in build files
//#define PRE_RELEASE_TADEMO

#define USE_PK3_CACHE
#define USE_PK3_CACHE_FILE

#define USE_HANDLE_CACHE
#define MAX_CACHED_HANDLES 384

#define MAX_ZPATH			256
#define MAX_FILEHASH_SIZE	4096
#define IDPAKHEADER			0x4b434150u

#define FNTECH3_ROOT_ARCHIVE_NAME			"fntech3-pkg.fnz"
#define FNTECH3_ROOT_ARCHIVE_RENDERER_SHADER "scripts/fnql.shader"
#define FNTECH3_ROOT_ARCHIVE_WEAPON_SOUNDS	"sound/fnql-weapon-sounds.sndshd"
#define FNTECH3_ROOT_ARCHIVE_MAX_PATHS		8
#define FNTECH3_ROOT_ARCHIVE_MAX_ENTRIES	64

/* Retail Quake Live bounds the subscribed Workshop snapshot at 0x100 items. */
#define MAX_WORKSHOP_INSTALLS			256
/* Matches FNQL_STEAM_PATH_CAPACITY without coupling the filesystem to a provider. */
#define MAX_WORKSHOP_INSTALL_PATH		1024
#define MAX_WORKSHOP_OSPATH				( MAX_WORKSHOP_INSTALL_PATH + MAX_OSPATH + 1 )

typedef struct fileInPack_s {
	char					*name;		// name of the file
	unsigned long			pos;		// file info position in zip
	unsigned long			size;		// file size
	struct	fileInPack_s*	next;		// next file in the hash
} fileInPack_t;

typedef struct {
	char		name[56];
	uint32_t	filepos;
	uint32_t	filelen;
} dpackfile_t;

typedef struct {
	uint32_t	ident;
	uint32_t	dirofs;
	uint32_t	dirlen;
} dpackheader_t;

typedef enum {
	PACK_FORMAT_PK3 = 0,
	PACK_FORMAT_PAK
} packFormat_t;

typedef struct pack_s {
	char			*pakFilename;				// c:\quake3\baseq3\pak0.pk3
	char			*pakBasename;				// pak0
	char			*readFilename;				// zip path actually opened by unzip
	const char		*pakGamename;				// baseq3
	packFormat_t	format;						// pk3 zip or Quake II pak
	unzFile			handle;						// handle to zip file
	int				checksum;					// regular checksum
	int				pure_checksum;				// checksum for pure
	int				numfiles;					// number of files in pk3
	int				referenced;					// referenced file flags
	qboolean		exclude;					// found in \fs_excludeReference list
	qboolean		quakeliveEncrypted;
	uint64_t		workshopItemId;			// zero for non-Workshop archives
	int				hashSize;					// hash table size (power of 2)
	fileInPack_t*	*hashTable;					// hash table
	fileInPack_t*	buildBuffer;				// buffer with the filenames etc.
	int				index;

	int				handleUsed;

#ifdef USE_HANDLE_CACHE
	struct pack_s	*next_h;						// double-linked list of unreferenced paks with open file handles
	struct pack_s	*prev_h;
#endif

	// caching subsystem
#ifdef USE_PK3_CACHE
	unsigned int	namehash;
	fileOffset_t	size;
	fileTime_t		mtime;
	fileTime_t		ctime;
	qboolean		touched;
	struct pack_s	*next;
	struct pack_s	*prev;
	int				checksumFeed;
	int				*headerLongs;
	int				numHeaderLongs;
#endif
} pack_t;

typedef struct {
	char		*path;		// c:\quake3
	char		*gamedir;	// baseq3
	char		*osGamedir;	// on-disk case variant (e.g. BaseEF) when different from gamedir
	uint64_t	workshopItemId;
	qboolean	rawPath;	// path is already the virtual game root
} directory_t;

typedef enum {
	DIR_STATIC = 0,	// always allowed, never changes
	DIR_ALLOW,
	DIR_DENY
} dirPolicy_t;

typedef struct searchpath_s {
	struct searchpath_s *next;
	pack_t		*pack;		// only one of pack / dir will be non NULL
	directory_t	*dir;
	dirPolicy_t	policy;
} searchpath_t;

#define MAX_BASEGAMES 4
static  char		basegame_str[MAX_OSPATH], *basegames[MAX_BASEGAMES];
static  int			basegame_cnt;
static  const char  *basegame = ""; /* last value in array */

static	char		fs_gamedir[MAX_OSPATH];	// this will be a single file name with no separators
static	cvar_t		*fs_debug;
static	cvar_t		*fs_homepath;

#ifdef __APPLE__
// Also search the .app bundle for .pk3 files
static  cvar_t          *fs_apppath;
#endif
static	cvar_t		*fs_steampath;

static	cvar_t		*fs_basepath;
static	cvar_t		*fs_basegame;
static	cvar_t		*fs_copyfiles;
static	cvar_t		*fs_gamedirvar;
#ifndef USE_HANDLE_CACHE
static	cvar_t		*fs_locked;
#endif
static	cvar_t		*fs_excludeReference;
static	cvar_t		*fs_skipWorkshop;

static	searchpath_t	*fs_searchpaths;
static	unsigned int	fs_readCount;			// total bytes read
static	int			fs_loadCount;			// total files read
static	int			fs_loadStack;			// total files in memory
static	int			fs_packFiles;			// total number of files in all loaded packs

#define FS_HEAP_FILE_THRESHOLD    ( 8 * 1024 * 1024 )
#define FS_HEAP_FILE_HUNK_RESERVE ( 4 * 1024 * 1024 )
#define FS_HEAP_FILE_MAGIC        0x46534850u

typedef struct fsHeapFileBlock_s {
	struct fsHeapFileBlock_s *prev;
	struct fsHeapFileBlock_s *next;
	size_t magic;
	size_t counted;
} fsHeapFileBlock_t;

static fsHeapFileBlock_t *fs_heapFileHead;

static byte *FS_AllocFileBuffer( int size, const char *qpath ) {
	qboolean useHeap = qfalse;

	if ( size >= FS_HEAP_FILE_THRESHOLD ) {
		useHeap = qtrue;
	} else if ( Hunk_IsInitialized() ) {
		const int remaining = Hunk_MemoryRemaining();
		if ( remaining < size || remaining - size < FS_HEAP_FILE_HUNK_RESERVE ) {
			useHeap = qtrue;
		}
	}

	if ( useHeap ) {
		fsHeapFileBlock_t *block = (fsHeapFileBlock_t *)malloc( sizeof( *block ) + (size_t)size );
		if ( !block ) {
			if ( Hunk_IsInitialized() && Hunk_MemoryRemaining() >= size ) {
				return (byte *)Hunk_AllocateTempMemory( size );
			}
			Com_Error( ERR_DROP, "FS_ReadFile: failed to allocate %i bytes for %s",
				size, qpath ? qpath : "" );
		}
		block->prev = NULL;
		block->next = fs_heapFileHead;
		block->magic = FS_HEAP_FILE_MAGIC;
		block->counted = 0;
		if ( fs_heapFileHead ) {
			fs_heapFileHead->prev = block;
		}
		fs_heapFileHead = block;
		return (byte *)( block + 1 );
	}

	return (byte *)Hunk_AllocateTempMemory( size );
}

static void FS_MarkHeapFileCounted( const void *buffer ) {
	fsHeapFileBlock_t *block;

	for ( block = fs_heapFileHead; block != NULL; block = block->next ) {
		if ( (const void *)( block + 1 ) == buffer ) {
			block->counted = 1;
			return;
		}
	}
}

static qboolean FS_FreeHeapFileBuffer( void *buffer ) {
	fsHeapFileBlock_t *block;

	for ( block = fs_heapFileHead; block != NULL; block = block->next ) {
		if ( (void *)( block + 1 ) == buffer ) {
			if ( block->prev ) {
				block->prev->next = block->next;
			} else {
				fs_heapFileHead = block->next;
			}
			if ( block->next ) {
				block->next->prev = block->prev;
			}
			block->magic = 0;
			free( block );
			return qtrue;
		}
	}
	return qfalse;
}

static void FS_FreeFileBuffer( void *buffer ) {
	if ( !FS_FreeHeapFileBuffer( buffer ) ) {
		Hunk_FreeTempMemory( buffer );
	}
}

static void FS_CloseAllTempStreams( void );

void FS_FreeHeapFileBuffers( void ) {
	fsHeapFileBlock_t *block = fs_heapFileHead;

	fs_heapFileHead = NULL;
	while ( block != NULL ) {
		fsHeapFileBlock_t *next = block->next;
		if ( block->counted && fs_loadStack > 0 ) {
			fs_loadStack--;
		}
		block->magic = 0;
		free( block );
		block = next;
	}

	FS_CloseAllTempStreams();
}

static	int			fs_pk3dirCount;			// total number of pk3 directories in searchpath
static	int			fs_packCount;			// total number of packs in searchpath
static	int			fs_dirCount;			// total number of directories in searchpath

static	int			fs_checksumFeed;
static	unsigned int	fs_quakeLivePk3TempCounter;

typedef struct {
	uint64_t	itemId;
	char		installFolder[MAX_WORKSHOP_INSTALL_PATH];
} workshopInstall_t;

/*
 * The subscribed set is replaced transactionally when the provider refreshes
 * its snapshot.  Transient installs deliberately survive filesystem restarts
 * and snapshot refreshes so server-required, unsubscribed downloads remain
 * mountable for the lifetime of the process, as observed in retail QL.
 */
static workshopInstall_t fs_workshopSubscribed[MAX_WORKSHOP_INSTALLS];
static workshopInstall_t fs_workshopSubscribedStage[MAX_WORKSHOP_INSTALLS];
static workshopInstall_t fs_workshopTransient[MAX_WORKSHOP_INSTALLS];
static int fs_numWorkshopSubscribed;
static int fs_numWorkshopSubscribedStage;
static int fs_numWorkshopTransient;
static qboolean fs_workshopUpdateActive;

static qboolean FS_IsQuakeLiveEncryptedZipFile( const char *zipfile );
static char *FS_CreateQuakeLiveDecryptedZipFile( const char *zipfile );
static pack_t *FS_LoadZipFile( const char *zipfile );
static pack_t *FS_LoadPakFile( const char *pakfile );

typedef union qfile_gus {
	FILE*		o;
	unzFile		z;
	void*		v;
} qfile_gut;

typedef struct qfile_us {
	qfile_gut	file;
	qboolean	unique;
} qfile_ut;

typedef struct {
	qfile_ut	handleFiles;
	qboolean	handleSync;
	qboolean	zipFile;
	int			zipFilePos;
	int			zipFileLen;
	char		name[MAX_ZPATH];
	handleOwner_t	owner;
	int			pakIndex;
	pack_t		*pak;
} fileHandleData_t;

static fileHandleData_t	fsh[MAX_FILE_HANDLES];

// TTimo - https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=540
// whether we did a reorder on the current search path when joining the server
qboolean fs_reordered;

#define MAX_REF_PAKS	MAX_STRING_TOKENS

// never load anything from pk3 files that are not present at the server when pure
static int		fs_numServerPaks = 0;
static int		fs_serverPaks[MAX_REF_PAKS];			// checksums
static char		*fs_serverPakNames[MAX_REF_PAKS];		// pk3 names

// only used for autodownload, to make sure the client has at least
// all the pk3 files that are referenced at the server side
static int		fs_numServerReferencedPaks;
static int		fs_serverReferencedPaks[MAX_REF_PAKS];		// checksums
static char		*fs_serverReferencedPakNames[MAX_REF_PAKS];	// pk3 names

int	fs_lastPakIndex;

#ifdef FS_MISSING
static FILE*		missingFiles = NULL;
#endif

void Com_AppendCDKey( const char *filename );
void Com_ReadCDKey( const char *filename );

static int FS_GetModList( char *listbuf, int bufsize );
static void FS_CheckIdPaks( void );
void FS_Reload( void );


/*
==============
FS_Initialized
==============
*/
qboolean FS_Initialized( void ) {
	return ( fs_searchpaths != NULL );
}


/*
=================
FS_PakIsPure
=================
*/
static qboolean FS_PakIsPure( const pack_t *pack ) {
#ifndef DEDICATED
	int i;
	if ( fs_numServerPaks ) {
		for ( i = 0 ; i < fs_numServerPaks ; i++ ) {
			// FIXME: also use hashed file names
			// NOTE TTimo: a pk3 with same checksum but different name would be validated too
			//   I don't see this as allowing for any exploit, it would only happen if the client does manips of its file names 'not a bug'
			if ( pack->checksum == fs_serverPaks[i] ) {
				return qtrue;		// on the approved list
			}
		}
		return qfalse;	// not on the pure server pak list
	}
#endif
	return qtrue;
}


/*
=================
FS_RitualDirectoryFileAllowed

Ritual's engines serve a pure client nothing loose but configuration, the
savegames and their pictures: their FS_FOpenFileRead skips a directory file
once a server's pak list is in force, unless its name ends ".cfg" or ".dat"
or its last three letters are "ssv", "sav", "spv" or "tga", compared as they
are (alice.exe 0x0043bffe..0x0043c17b; fakk2.exe 1.02 tests the same list
at 0x00430614..0x0043072e). Every other profile reads its directories as
before.
=================
*/
static qboolean FS_RitualDirectoryFileAllowed( const char *filename ) {
	static const char *const tails[] = { ".cfg", ".dat", "ssv", "sav", "spv", "tga" };
	size_t length;
	size_t i;

	if ( !fs_numServerPaks || !Com_GameIsRitual() ) {
		return qtrue;
	}
	length = strlen( filename );
	for ( i = 0; i < ARRAY_LEN( tails ); i++ ) {
		const size_t tail = strlen( tails[i] );
		if ( length >= tail && !strcmp( filename + length - tail, tails[i] ) ) {
			return qtrue;
		}
	}
	return qfalse;
}


/*
=================
FS_LoadStack
return load stack
=================
*/
int FS_LoadStack( void ) {
	return fs_loadStack;
}


/*
================
return a hash value for the filename
================
*/
#define FS_HashFileName Com_GenerateHashValue


/*
=================
FS_HandleForFile
=================
*/
static fileHandle_t	FS_HandleForFile( void ) 
{
	int		i;

	for ( i = 1 ; i < MAX_FILE_HANDLES ; i++ ) 
	{
		if ( fsh[i].handleFiles.file.v == NULL )
			return i;
	}

	Com_Error( ERR_DROP, "FS_HandleForFile: none free" );
	return FS_INVALID_HANDLE;
}


static FILE	*FS_FileForHandle( fileHandle_t f ) {
	if ( f <= 0 || f >= MAX_FILE_HANDLES ) {
		Com_Error( ERR_DROP, "FS_FileForHandle: out of range" );
	}
	if ( fsh[f].zipFile ) {
		Com_Error( ERR_DROP, "FS_FileForHandle: can't get FILE on zip file" );
	}
	if ( ! fsh[f].handleFiles.file.o ) {
		Com_Error( ERR_DROP, "FS_FileForHandle: NULL" );
	}
	
	return fsh[f].handleFiles.file.o;
}


void FS_ForceFlush( fileHandle_t f ) {
	FILE *file;

	file = FS_FileForHandle(f);
	setvbuf( file, NULL, _IONBF, 0 );
}


/*
================
FS_FileLengthByHandle

If this is called on a non-unique FILE (from a pak file),
it will return the size of the pak file, not the expected
size of the file.
================
*/
#if 0
static int FS_FileLengthByHandle( fileHandle_t f ) {
	int		pos;
	int		end;
	FILE*	h;

	h = FS_FileForHandle( f );
	pos = ftell( h );
	fseek( h, 0, SEEK_END );
	end = ftell( h );
	fseek( h, pos, SEEK_SET );

	return end;
}
#endif


/*
================
FS_FileLength
================
*/
static int FS_FileLength( FILE *h )
{
	long pos = ftell( h );
	long end;
	if ( pos < 0 || fseek( h, 0, SEEK_END ) ) return -1;
	end = ftell( h );
	if ( fseek( h, pos, SEEK_SET ) || end < 0 || end > INT_MAX ) return -1;
	return (int)end;
}


/*
====================
FS_PakIndexForHandle
====================
*/
int FS_PakIndexForHandle( fileHandle_t f ) {

	if ( f <= FS_INVALID_HANDLE || f >= MAX_FILE_HANDLES )
		return -1;

	return fsh[ f ].pakIndex;
}


/*
====================
FS_ReplaceSeparators

Fix things up differently for win/unix/mac
====================
*/
static void FS_ReplaceSeparators( char *path ) {
	char	*s;

	for ( s = path ; *s ; s++ ) {
		if ( *s == PATH_SEP_FOREIGN ) {
			*s = PATH_SEP;
		}
	}
}


/*
===================
FS_BuildOSPath

Qpath may have either forward or backwards slashes
===================
*/
char *FS_BuildOSPath( const char *base, const char *game, const char *qpath ) {
	char	temp[MAX_OSPATH*2+1];
	static char ospath[2][sizeof(temp)+MAX_OSPATH];
	static int toggle;
	
	toggle ^= 1;		// flip-flop to allow two returns without clash

	if( !game || !game[0] ) {
		game = fs_gamedir;
	}

	if ( qpath )
		Com_sprintf( temp, sizeof( temp ), "%c%s%c%s", PATH_SEP, game, PATH_SEP, qpath );
	else
		Com_sprintf( temp, sizeof( temp ), "%c%s", PATH_SEP, game );

	FS_ReplaceSeparators( temp );
	Com_sprintf( ospath[toggle], sizeof( ospath[0] ), "%s%s", base, temp );
	
	return ospath[toggle];
}


/*
 * Unlike FS_BuildOSPath, this helper never substitutes fs_gamedir for an empty
 * game component.  Workshop install folders are already virtual game roots.
 */
static char *FS_BuildRawOSPath( const char *base, const char *qpath )
{
	static char ospath[2][MAX_WORKSHOP_OSPATH];
	static int toggle;
	size_t required;

	toggle ^= 1;
	if ( qpath != NULL && qpath[0] != '\0' ) {
		required = strlen( base ) + 1 + strlen( qpath ) + 1;
		if ( required > sizeof( ospath[toggle] ) ) {
			Com_DPrintf( "Workshop path exceeds the filesystem path limit.\n" );
			ospath[toggle][0] = '\0';
			return ospath[toggle];
		}
		Com_sprintf( ospath[toggle], sizeof( ospath[toggle] ), "%s%c%s", base, PATH_SEP, qpath );
	} else {
		Q_strncpyz( ospath[toggle], base, sizeof( ospath[toggle] ) );
	}
	FS_ReplaceSeparators( ospath[toggle] );
	return ospath[toggle];
}


static char *FS_BuildSearchPathOSPath( const directory_t *dir, const char *qpath )
{
	if ( dir->rawPath ) {
		return FS_BuildRawOSPath( dir->path, qpath );
	}

	return FS_BuildOSPath( dir->path, dir->osGamedir ? dir->osGamedir : dir->gamedir, qpath );
}


/*
================
FS_CheckDirTraversal

Check whether the string contains stuff like "../" to prevent directory traversal bugs
and return qtrue if it does.
================
*/
static qboolean FS_CheckDirTraversal( const char *checkdir )
{
	if ( strstr( checkdir, "../" ) || strstr( checkdir, "..\\" ) )
		return qtrue;

	if ( strstr( checkdir, "::" ) )
		return qtrue;
	
	return qfalse;
}


/*
============
FS_CreatePath

Creates any directories needed to store the given filename
============
*/
static qboolean FS_CreatePath( const char *OSPath ) {
	char	path[MAX_OSPATH*2+1];
	char	*ofs;
	
	// make absolutely sure that it can't back up the path
	// FIXME: is c: allowed???
	if ( FS_CheckDirTraversal( OSPath ) ) {
		Com_Printf( "WARNING: refusing to create relative path \"%s\"\n", OSPath );
		return qtrue;
	}

	Q_strncpyz( path, OSPath, sizeof( path ) );
	// Make sure we have OS correct slashes
	FS_ReplaceSeparators( path );
	for ( ofs = path + 1; *ofs; ofs++ ) {
		if ( *ofs == PATH_SEP ) {
			// create the directory
			*ofs = '\0';
			Sys_Mkdir( path );
			*ofs = PATH_SEP;
		}
	}
	return qfalse;
}


/*
=================
FS_CopyFile

Copy a fully specified file from one place to another
=================
*/
static qboolean FS_CopyFile( const char *fromOSPath, const char *toOSPath ) {
	FILE	*f;
	size_t	len;
	byte	*buf;
	char	fromPath[MAX_OSPATH * 3 + 1];
	char	toPath[MAX_OSPATH * 3 + 1];

	// Callers frequently pass FS_BuildOSPath's rotating scratch buffers.
	// Logging and path creation can invoke FS_BuildOSPath again, so take stable
	// copies before doing anything that may re-enter the filesystem.
	Q_strncpyz( fromPath, fromOSPath, sizeof( fromPath ) );
	Q_strncpyz( toPath, toOSPath, sizeof( toPath ) );

	Com_Printf( "copy %s to %s\n", fromPath, toPath );

	if (strstr(fromPath, "journal.dat") || strstr(fromPath, "journaldata.dat")) {
		Com_Printf( "Ignoring journal files\n");
		return qfalse;
	}

	f = Sys_FOpen( fromPath, "rb" );
	if ( !f ) {
		return qfalse;
	}

	len = FS_FileLength( f );

	// we are using direct malloc instead of Z_Malloc here, so it
	// probably won't work on a mac... It's only for developers anyway...
	buf = malloc( len ? len : 1 );
	if ( !buf ) {
		fclose( f );
		Com_Error( ERR_FATAL, "Memory alloc error in FS_Copyfiles()\n" );
	}

	if (fread( buf, 1, len, f ) != len) {
		free( buf );
		fclose( f );
		Com_Error( ERR_FATAL, "Short read in FS_Copyfiles()\n" );
	}
	fclose( f );

	f = Sys_FOpen( toPath, "wb" );
	if ( !f ) {
		if ( FS_CreatePath( toPath ) ) {
			free( buf );
			return qfalse;
		}
		f = Sys_FOpen( toPath, "wb" );
		if ( !f ) {
			free( buf );
			return qfalse;
		}
	}

	if ( fwrite( buf, 1, len, f ) != len ) {
		free( buf );
		fclose( f );
		Com_Error( ERR_FATAL, "Short write in FS_Copyfiles()\n" );
	}
	const int closeResult = fclose( f );
	free( buf );
	return closeResult == 0 ? qtrue : qfalse;
}


static const char *FS_HasExt( const char *fileName, const char **extList, int extCount );

/*
=================
FS_AllowedExtension
=================
*/
qboolean FS_AllowedExtension( const char *fileName, qboolean allowPk3s, const char **ext ) 
{
	static const char *extlist[] =	{ "dll", "exe", "so", "dylib", "qvm", "pk3" };
	const char *e;
	int i, n;

	e = strrchr( fileName, '.' );
	if ( !e )
		return qtrue;

	// check for unix '.so.[0-9]' pattern
	if ( e - fileName >= 3 && *(e+1) >= '0' && *(e+1) <= '9' && *(e+2) == '\0' )
	{
		if ( *(e-3) == '.' && (*(e-2) == 's' || *(e-2) == 'S') && (*(e-1) == 'o' || *(e-1) == 'O') )
		{
			if ( ext )
			{
				*ext = (e-2);
			}
			return qfalse;
		}
	}
	e++; // skip '.'

	if ( allowPk3s )
		n = ARRAY_LEN( extlist ) - 1;
	else
		n = ARRAY_LEN( extlist );
	
	for ( i = 0; i < n; i++ ) 
	{
		if ( Q_stricmp( e, extlist[i] ) == 0 ) 
		{
			if ( ext )
				*ext = e;
			return qfalse;
		}
	}

	return qtrue;
}


/*
=================
FS_CheckFilenameIsNotExecutable

ERR_FATAL if trying to manipulate a file with the platform library extension
=================
 */
static void FS_CheckFilenameIsNotAllowed( const char *filename, const char *function, qboolean allowPk3s )
{
	const char *extension;
	// Check if the filename ends with the library extension
	if ( FS_AllowedExtension( filename, allowPk3s, &extension ) == qfalse ) 
	{
		Com_Error( ERR_FATAL, "%s: Not allowed to manipulate '%s' due "
			"to %s extension", function, filename, extension );
	}
}


/*
===========
FS_Remove

===========
*/
static void FS_Remove( const char *osPath )
{
	if ( !osPath || !osPath[0] ) {
		return;
	}

	FS_CheckFilenameIsNotAllowed( osPath, __func__, qtrue );

	Sys_Remove( osPath );
}


/*
===========
FS_HomeRemove
===========
*/
void FS_HomeRemove( const char *osPath ) 
{
	if ( !FS_WriteQpathIsValid( osPath ) ) {
		return;
	}

	FS_CheckFilenameIsNotAllowed( osPath, __func__, qfalse );

	Sys_Remove( FS_BuildOSPath( fs_homepath->string,
			fs_gamedir, osPath ) );
}


/*
===========
FS_WolfETDelete

Enemy Territory's own delete. It reaches only three named folders under the
home game directory, and a directory is removed with everything inside it.
Returns 1 when the path is gone, 0 otherwise, as ET's does.
===========
*/
static int FS_WolfETDeleteTree( const char *relative, int depth )
{
	char **files;
	int count, i, ok;
	char *ospath;

	/* A profile directory is one level deep in every ET installation; refuse to
	 * walk further rather than follow an unexpectedly deep tree. */
	if ( depth > 4 ) {
		return 0;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, relative );
	if ( !Sys_IsDirectory( ospath ) ) {
		return Sys_Remove( ospath ) == 0 ? 1 : 0;
	}

	/* Directories first, then the files beside them. */
	files = Sys_ListFiles( ospath, "/", NULL, &count, qfalse );
	ok = 1;
	if ( files ) {
		for ( i = 0; i < count; i++ ) {
			char child[MAX_OSPATH];
			if ( !Q_stricmp( files[i], "." ) || !Q_stricmp( files[i], ".." ) ) {
				continue;
			}
			Com_sprintf( child, sizeof( child ), "%s/%s", relative, files[i] );
			if ( !FS_WolfETDeleteTree( child, depth + 1 ) ) {
				ok = 0;
			}
		}
		Sys_FreeFileList( files );
	}
	files = Sys_ListFiles( ospath, NULL, NULL, &count, qfalse );
	if ( files ) {
		for ( i = 0; i < count; i++ ) {
			char *child = FS_BuildOSPath( fs_homepath->string, fs_gamedir,
				va( "%s/%s", relative, files[i] ) );
			if ( Sys_Remove( child ) != 0 ) {
				ok = 0;
			}
		}
		Sys_FreeFileList( files );
	}
	if ( !ok ) {
		return 0;
	}
	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, relative );
	return Sys_RemoveDirectory( ospath ) == 0 ? 1 : 0;
}

int FS_WolfETDelete( const char *path )
{
	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
		return 0;
	}
	if ( !path || !path[0] ) {
		return 0;
	}
	/* ET allows deletion only from these three, and so does this. */
	if ( Q_strncmp( path, "save/", 5 ) != 0 &&
		Q_strncmp( path, "profiles/", 9 ) != 0 &&
		Q_strncmp( path, "demos/", 6 ) != 0 ) {
		return 0;
	}
	if ( !FS_WriteQpathIsValid( path ) ) {
		return 0;
	}
	FS_CheckFilenameIsNotAllowed( path, __func__, qtrue );
	return FS_WolfETDeleteTree( path, 0 );
}


/* Remove a validated path relative to fs_homepath rather than fs_gamedir. */
void FS_SV_HomeRemove( const char *osPath )
{
	if ( !FS_WriteQpathIsValid( osPath ) ) {
		return;
	}

	FS_CheckFilenameIsNotAllowed( osPath, __func__, qtrue );
	Sys_Remove( FS_BuildOSPath( fs_homepath->string, osPath, NULL ) );
}


/*
================
FS_FileExists

Tests if the file exists in the current gamedir, this DOES NOT
search the paths.  This is to determine if opening a file to write
(which always goes into the current gamedir) will cause any overwrites.
NOTE TTimo: this goes with FS_FOpenFileWrite for opening the file afterwards
================
*/
qboolean FS_FileExists( const char *file )
{
	FILE *f;
	char *testpath;

	testpath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, file );

	f = Sys_FOpen( testpath, "rb" );
	if (f) {
		fclose( f );
		return qtrue;
	}
	return qfalse;
}


static qboolean FS_ResolveFileMtime( const char *filename, fileTime_t *outMtime ) {
	const searchpath_t *search;
	long fullHash;

	if ( !fs_searchpaths || !filename || !filename[0] || !outMtime ) {
		return qfalse;
	}
	if ( filename[0] == '/' || filename[0] == '\\' ) {
		filename++;
	}
	if ( !filename[0] || FS_CheckDirTraversal( filename ) || strchr( filename, ':' ) ) {
		return qfalse;
	}

	fullHash = FS_HashFileName( filename, 0U );
	for ( search = fs_searchpaths; search; search = search->next ) {
		if ( search->pack && search->pack->hashTable[ fullHash & ( search->pack->hashSize - 1 ) ] ) {
			pack_t *pak = search->pack;
			fileInPack_t *pakFile;

			if ( !FS_PakIsPure( pak ) ) {
				continue;
			}
			pakFile = pak->hashTable[ fullHash & ( pak->hashSize - 1 ) ];
			do {
				if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
					*outMtime = pak->mtime;
					return qtrue;
				}
				pakFile = pakFile->next;
			} while ( pakFile != NULL );
		} else if ( search->dir && search->policy != DIR_DENY && FS_RitualDirectoryFileAllowed( filename ) ) {
			char *netpath = FS_BuildSearchPathOSPath( search->dir, filename );
			fileOffset_t fsize;
			fileTime_t mtime, ctime;

			if ( netpath[0] == '\0' ) {
				continue;
			}
			if ( Sys_GetFileStats( netpath, &fsize, &mtime, &ctime ) ) {
				*outMtime = mtime;
				return qtrue;
			}
		}
	}
	return qfalse;
}


/*
================
FS_FileNewer

Returns 1 if `source` exists and is newer than `destination` (or `destination`
is absent), -1 if `source` is absent or older than `destination`, and 0 if
both share the same timestamp or either path is invalid.
================
*/
int FS_FileNewer( const char *source, const char *destination ) {
	fileTime_t srcMtime = 0, dstMtime = 0;
	qboolean srcFound, dstFound;

	if ( !source || !source[0] || !destination || !destination[0] ) {
		return 0;
	}
	if ( FS_CheckDirTraversal( source ) || FS_CheckDirTraversal( destination ) ) {
		return 0;
	}

	srcFound = FS_ResolveFileMtime( source, &srcMtime );
	dstFound = FS_ResolveFileMtime( destination, &dstMtime );
	if ( !srcFound ) {
		return -1;
	}
	if ( !dstFound ) {
		return 1;
	}
	if ( srcMtime > dstMtime ) {
		return 1;
	}
	if ( srcMtime < dstMtime ) {
		return -1;
	}
	return 0;
}


static qboolean FS_WorkshopPathIsAbsolute( const char *path )
{
#ifdef _WIN32
	const qboolean drivePath =
		( ( path[0] >= 'A' && path[0] <= 'Z' ) || ( path[0] >= 'a' && path[0] <= 'z' ) )
		&& path[1] == ':' && path[2] == PATH_SEP;
	const char *uncSeparator = path[0] == PATH_SEP && path[1] == PATH_SEP
		? strchr( path + 2, PATH_SEP ) : NULL;
	const qboolean uncPath = uncSeparator != NULL && uncSeparator > path + 2 && uncSeparator[1] != '\0';

	return drivePath || uncPath;
#else
	return path[0] == PATH_SEP;
#endif
}


static qboolean FS_WorkshopPathHasTraversal( const char *path )
{
	const char *component;
	const char *p;

	component = path;
	for ( p = path; ; p++ ) {
		if ( *p != PATH_SEP && *p != '\0' ) {
			continue;
		}

		if ( ( p - component == 1 && component[0] == '.' )
			|| ( p - component == 2 && component[0] == '.' && component[1] == '.' ) ) {
			return qtrue;
		}

		if ( *p == '\0' ) {
			break;
		}
		component = p + 1;
	}

	return qfalse;
}


static qboolean FS_WorkshopPathHasEmptyComponent( const char *path )
{
	const char *p;

#ifdef _WIN32
	/* Skip one separator from the drive or UNC prefix, but inspect the other. */
	p = path + ( path[1] == ':' ? 2 : 1 );
#else
	p = path;
#endif
	for ( ; p[0] != '\0' && p[1] != '\0'; p++ ) {
		if ( p[0] == PATH_SEP && p[1] == PATH_SEP ) {
			return qtrue;
		}
	}
	return qfalse;
}


static qboolean FS_WorkshopPathIsFilesystemRoot( const char *path )
{
#ifdef _WIN32
	const char *serverSeparator;
	const size_t length = strlen( path );

	if ( length == 3 && path[1] == ':' && path[2] == PATH_SEP ) {
		return qtrue;
	}
	if ( path[0] != PATH_SEP || path[1] != PATH_SEP ) {
		return qfalse;
	}

	serverSeparator = strchr( path + 2, PATH_SEP );
	return serverSeparator != NULL
		&& serverSeparator[1] != '\0'
		&& strchr( serverSeparator + 1, PATH_SEP ) == NULL;
#else
	return path[0] == PATH_SEP && path[1] == '\0';
#endif
}


static qboolean FS_NormalizeWorkshopPath( const char *installFolder, char *normalized, int normalizedSize )
{
	size_t length;
	const char *p;

	if ( installFolder == NULL || installFolder[0] == '\0' ) {
		return qfalse;
	}

	length = strlen( installFolder );
	if ( length >= (size_t)normalizedSize || length >= MAX_WORKSHOP_INSTALL_PATH ) {
		return qfalse;
	}

	for ( p = installFolder; *p != '\0'; p++ ) {
		if ( (unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f ) {
			return qfalse;
		}
#ifdef _WIN32
		if ( *p == ':' && p != installFolder + 1 ) {
			return qfalse;
		}
#endif
	}

	Q_strncpyz( normalized, installFolder, normalizedSize );
	FS_ReplaceSeparators( normalized );
	if ( !FS_WorkshopPathIsAbsolute( normalized )
		|| FS_WorkshopPathHasTraversal( normalized )
		|| FS_WorkshopPathHasEmptyComponent( normalized ) ) {
		return qfalse;
	}

	/* Remove redundant trailing separators before rejecting filesystem roots. */
	length = strlen( normalized );
	while ( length > 1 && normalized[length - 1] == PATH_SEP ) {
#ifdef _WIN32
		if ( length == 3 && normalized[1] == ':' ) {
			break;
		}
#endif
		normalized[--length] = '\0';
	}
	if ( FS_WorkshopPathIsFilesystemRoot( normalized ) ) {
		return qfalse;
	}

	return qtrue;
}


static qboolean FS_WorkshopPathEqual( const char *a, const char *b )
{
#ifdef _WIN32
	return Q_stricmp( a, b ) == 0;
#else
	return strcmp( a, b ) == 0;
#endif
}


static qboolean FS_WorkshopPathOwnedByOther(
	const workshopInstall_t *installs,
	int count,
	uint64_t itemId,
	const char *installFolder )
{
	int i;

	for ( i = 0; i < count; i++ ) {
		if ( installs[i].itemId != itemId
			&& FS_WorkshopPathEqual( installs[i].installFolder, installFolder ) ) {
			return qtrue;
		}
	}

	return qfalse;
}


static fsWorkshopRegisterResult_t FS_UpsertWorkshopInstall(
	workshopInstall_t *installs,
	int *count,
	uint64_t itemId,
	const char *installFolder )
{
	int i;

	for ( i = 0; i < *count; i++ ) {
		if ( installs[i].itemId != itemId ) {
			continue;
		}

		if ( FS_WorkshopPathEqual( installs[i].installFolder, installFolder ) ) {
			return FS_WORKSHOP_REGISTER_UNCHANGED;
		}

		Q_strncpyz( installs[i].installFolder, installFolder, sizeof( installs[i].installFolder ) );
		return FS_WORKSHOP_REGISTER_CHANGED;
	}

	if ( *count >= MAX_WORKSHOP_INSTALLS ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Workshop install limit (%d) reached.\n",
			MAX_WORKSHOP_INSTALLS );
		return FS_WORKSHOP_REGISTER_REJECTED;
	}

	installs[*count].itemId = itemId;
	Q_strncpyz( installs[*count].installFolder, installFolder,
		sizeof( installs[*count].installFolder ) );
	( *count )++;
	return FS_WORKSHOP_REGISTER_CHANGED;
}


/*
========================
FS_BeginWorkshopUpdate

Begins a staged replacement of the provider-owned subscribed snapshot.  The
currently active snapshot remains intact until FS_EndWorkshopUpdate commits it.
========================
*/
void FS_BeginWorkshopUpdate( void )
{
	Com_Memset( fs_workshopSubscribedStage, 0, sizeof( fs_workshopSubscribedStage ) );
	fs_numWorkshopSubscribedStage = 0;
	fs_workshopUpdateActive = qtrue;
}


/*
==========================
FS_RegisterWorkshopInstall

Stores a validated read-only Workshop source.  Subscribed items participate in
the current snapshot transaction; unsubscribed items enter the process-lifetime
transient registry used by server-required downloads.
==========================
*/
fsWorkshopRegisterResult_t FS_RegisterWorkshopInstall( uint64_t itemId, const char *installFolder, qboolean subscribed )
{
	workshopInstall_t *target;
	int *targetCount;
	char normalized[MAX_WORKSHOP_INSTALL_PATH];

	if ( itemId == 0 || !FS_NormalizeWorkshopPath( installFolder, normalized, sizeof( normalized ) ) ) {
		Com_DPrintf( "Ignored invalid Workshop install registration.\n" );
		return FS_WORKSHOP_REGISTER_REJECTED;
	}

	if ( subscribed ) {
		if ( fs_workshopUpdateActive ) {
			target = fs_workshopSubscribedStage;
			targetCount = &fs_numWorkshopSubscribedStage;
		} else {
			target = fs_workshopSubscribed;
			targetCount = &fs_numWorkshopSubscribed;
		}

		if ( FS_WorkshopPathOwnedByOther( target, *targetCount, itemId, normalized )
			|| FS_WorkshopPathOwnedByOther( fs_workshopTransient, fs_numWorkshopTransient, itemId, normalized ) ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: Workshop install folder is already owned by another item.\n" );
			return FS_WORKSHOP_REGISTER_REJECTED;
		}
	} else {
		target = fs_workshopTransient;
		targetCount = &fs_numWorkshopTransient;

		if ( FS_WorkshopPathOwnedByOther( target, *targetCount, itemId, normalized )
			|| FS_WorkshopPathOwnedByOther( fs_workshopSubscribed, fs_numWorkshopSubscribed, itemId, normalized )
			|| ( fs_workshopUpdateActive
				&& FS_WorkshopPathOwnedByOther( fs_workshopSubscribedStage,
					fs_numWorkshopSubscribedStage, itemId, normalized ) ) ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: Workshop install folder is already owned by another item.\n" );
			return FS_WORKSHOP_REGISTER_REJECTED;
		}
	}

	return FS_UpsertWorkshopInstall( target, targetCount, itemId, normalized );
}


/*
======================
FS_EndWorkshopUpdate

Commits the staged subscribed snapshot and reports whether its ordered contents
changed.  Mount/restart timing remains the caller's responsibility.
======================
*/
qboolean FS_EndWorkshopUpdate( void )
{
	qboolean changed;
	int i;

	if ( !fs_workshopUpdateActive ) {
		return qfalse;
	}

	changed = fs_numWorkshopSubscribed != fs_numWorkshopSubscribedStage;
	if ( !changed ) {
		for ( i = 0; i < fs_numWorkshopSubscribed; i++ ) {
			if ( fs_workshopSubscribed[i].itemId != fs_workshopSubscribedStage[i].itemId
				|| !FS_WorkshopPathEqual( fs_workshopSubscribed[i].installFolder,
					fs_workshopSubscribedStage[i].installFolder ) ) {
				changed = qtrue;
				break;
			}
		}
	}

	Com_Memset( fs_workshopSubscribed, 0, sizeof( fs_workshopSubscribed ) );
	if ( fs_numWorkshopSubscribedStage > 0 ) {
		Com_Memcpy( fs_workshopSubscribed, fs_workshopSubscribedStage,
			fs_numWorkshopSubscribedStage * sizeof( fs_workshopSubscribed[0] ) );
	}
	fs_numWorkshopSubscribed = fs_numWorkshopSubscribedStage;
	fs_numWorkshopSubscribedStage = 0;
	fs_workshopUpdateActive = qfalse;

	return changed;
}


/*
========================
FS_CancelWorkshopUpdate

Discards a staged subscribed snapshot without disturbing the last committed
set.  Providers use this when one row of an otherwise authoritative snapshot
cannot be validated or read completely.
========================
*/
void FS_CancelWorkshopUpdate( void )
{
	if ( !fs_workshopUpdateActive ) {
		return;
	}

	Com_Memset( fs_workshopSubscribedStage, 0, sizeof( fs_workshopSubscribedStage ) );
	fs_numWorkshopSubscribedStage = 0;
	fs_workshopUpdateActive = qfalse;
}


/*
================
FS_ProfileQpathIsValid

Profile-root access is reserved for trusted engine-owned files. Keep it
separate from the virtual game filesystem and reject absolute/traversing paths
so a future caller cannot accidentally escape the active Steam-user profile.
================
*/
static qboolean FS_ProfileQpathIsValid( const char *qpath ) {
	return FS_WriteQpathIsValid( qpath );
}


/*
================
FS_ProfileFileExists

Tests only the active user-profile root. Unlike FS_FileExists, this does not
append fs_gamedir and does not search retail installation directories or paks.
================
*/
qboolean FS_ProfileFileExists( const char *file ) {
	FILE *handle;
	const char *ospath;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_ProfileQpathIsValid( file ) ) {
		return qfalse;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, file, NULL );
	handle = Sys_FOpen( ospath, "rb" );
	if ( !handle ) {
		return qfalse;
	}

	fclose( handle );
	return qtrue;
}


/*
================
FS_ResolveProfileConfig

Picks the file that holds a Quake Live profile configuration (qzconfig.cfg or
repconfig.cfg) and writes its profile-relative qpath to qpath.

Observed: on the reference Steam install, the copies retail Quake Live
(quakelive_steam.exe 0.1.0.739) wrote, headed "Generated by QUAKE LIVE",
are <profile>/baseq3/qzconfig.cfg and <profile>/baseq3/repconfig.cfg, and
the key bindings are in that repconfig.cfg. fnTech3 reads and writes its own
copies at the profile root, so a first launch used to find nothing and
started from defaults.

The profile-root copy wins whenever it exists. Until fnTech3 has written one,
retail's copy is the player's existing setup and is read instead: a one-way
import, because the next configuration write lands at the profile root and
retail's files are never opened for writing. retailCopy, when given, reports
which of the two was chosen. Returns qfalse when neither exists or when the
active profile is not Quake Live.
================
*/
qboolean FS_ResolveProfileConfig( const char *filename, char *qpath, int qpathSize,
	qboolean *retailCopy ) {
	if ( retailCopy ) {
		*retailCopy = qfalse;
	}
	if ( !qpath || qpathSize <= 0 ) {
		return qfalse;
	}
	qpath[0] = '\0';

	if ( !Com_GameIsQuakeLive() || !filename || ( Q_stricmp( filename, QL_CONFIG_HARDWARE_FILE ) &&
		Q_stricmp( filename, QL_CONFIG_REPLICATE_FILE ) ) ) {
		return qfalse;
	}

	if ( FS_ProfileFileExists( filename ) ) {
		Q_strncpyz( qpath, filename, qpathSize );
		return qtrue;
	}

#ifdef DEDICATED
	// Retail's files are a player's client settings. The dedicated build
	// writes q3config.cfg, never the profile root, so it would take them in
	// again on every launch; it keeps its established configs instead.
	return qfalse;
#else
	{
		char retailPath[MAX_QPATH];

		// Retail's folder is always baseq3, whatever fs_basegame says.
		Com_sprintf( retailPath, sizeof( retailPath ), "%s/%s", BASEGAME, filename );
		if ( !FS_ProfileFileExists( retailPath ) ) {
			return qfalse;
		}

		Q_strncpyz( qpath, retailPath, qpathSize );
		if ( retailCopy ) {
			*retailCopy = qtrue;
		}
		return qtrue;
	}
#endif
}


/*
================
FS_ProfileConfigExists

Whether FS_ResolveProfileConfig finds either copy of a profile configuration.
================
*/
qboolean FS_ProfileConfigExists( const char *filename ) {
	char qpath[MAX_QPATH];

	return FS_ResolveProfileConfig( filename, qpath, sizeof( qpath ), NULL );
}


/*
================
FS_SV_FileExists

Tests if the file exists 
================
*/
qboolean FS_SV_FileExists( const char *file )
{
	FILE *f;
	char *testpath;

	// search in homepath
	testpath = FS_BuildOSPath( fs_homepath->string, file, NULL );
	f = Sys_FOpen( testpath, "rb" );
	if ( f ) {
		fclose( f );
		return qtrue;
	}

	// search in basepath
	if ( Q_stricmp( fs_homepath->string, fs_basepath->string ) ) {
		testpath = FS_BuildOSPath( fs_basepath->string, file, NULL );
		f = Sys_FOpen( testpath, "rb" );
		if ( f ) {
			fclose( f );
			return qtrue;
		}
	}

	return qfalse;
}


/*
===========
FS_InitHandle
===========
*/
static void FS_InitHandle( fileHandleData_t *fd ) {
	fd->pak = NULL;
	fd->pakIndex = -1;
	fs_lastPakIndex = -1;
}


/*
===========
FS_SV_FOpenFileWrite
===========
*/
fileHandle_t FS_SV_FOpenFileWrite( const char *filename ) {
	char *ospath;
	fileHandle_t	f;
	fileHandleData_t *fd;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_WriteQpathIsValid( filename ) ) {
		return FS_INVALID_HANDLE;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );

	f = FS_HandleForFile();
	fd = &fsh[ f ];
	FS_InitHandle( fd );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_SV_FOpenFileWrite: %s\n", ospath );
	}

	FS_CheckFilenameIsNotAllowed( ospath, __func__, qtrue );

	Com_DPrintf( "writing to: %s\n", ospath );

	fd->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
	if ( !fd->handleFiles.file.o ) {
		if ( FS_CreatePath( ospath ) ) {
			return FS_INVALID_HANDLE;
		}
		fd->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
		if ( !fd->handleFiles.file.o ) {
			return FS_INVALID_HANDLE;
		}
	}

	Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
	fd->handleSync = qfalse;
	fd->zipFile = qfalse;

	return f;
}


/*
===========
FS_SV_FOpenFileRead
search for a file somewhere below the home path, base path or cd path
we search in that order, matching FS_SV_FOpenFileRead order
===========
*/
int FS_SV_FOpenFileRead( const char *filename, fileHandle_t *fp ) {
	fileHandleData_t *fd;
	fileHandle_t f;
	char *ospath;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	// should never happen but for safe
	if ( !fp ) { 
		return -1;
	}

	// allocate new file handle
	f = FS_HandleForFile(); 
	fd = &fsh[ f ];
	FS_InitHandle( fd );

#ifndef DEDICATED
	// don't let sound stutter
	// S_ClearSoundBuffer();
#endif

	// search homepath
	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_SV_FOpenFileRead (fs_homepath): %s\n", ospath );
	}

	fd->handleFiles.file.o = Sys_FOpen( ospath, "rb" );
	if ( !fd->handleFiles.file.o )
	{
		// NOTE TTimo on non *nix systems, fs_homepath == fs_basepath, might want to avoid
		if ( Q_stricmp( fs_homepath->string, fs_basepath->string ) != 0 )
		{
			// search basepath
			ospath = FS_BuildOSPath( fs_basepath->string, filename, NULL );

			if ( fs_debug->integer )
			{
				Com_Printf( "FS_SV_FOpenFileRead (fs_basepath): %s\n", ospath );
			}

			fd->handleFiles.file.o = Sys_FOpen( ospath, "rb" );
		}

		// Check fs_steampath too
		if ( !fd->handleFiles.file.o && fs_steampath->string[0] )
		{
			// search steampath
			ospath = FS_BuildOSPath( fs_steampath->string, filename, NULL );

			if ( fs_debug->integer )
			{
				Com_Printf( "FS_SV_FOpenFileRead (fs_steampath): %s\n", ospath );
			}

			fd->handleFiles.file.o = Sys_FOpen( ospath, "rb" );
		}
	}

	if( fd->handleFiles.file.o != NULL ) {
		Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
		fd->handleSync = qfalse;
		fd->zipFile = qfalse;
		*fp = f;
		return FS_FileLength( fd->handleFiles.file.o );
	}

	*fp = FS_INVALID_HANDLE;
	return -1;
}


/*
===========
FS_SV_Rename
===========
*/
void FS_SV_Rename( const char *from, const char *to ) {
	char			from_ospath[MAX_OSPATH * 3 + 1];
	char			to_ospath[MAX_OSPATH * 3 + 1];

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !FS_WriteQpathIsValid( from ) || !FS_WriteQpathIsValid( to ) ) {
		return;
	}
	FS_CheckFilenameIsNotAllowed( from, __func__, qtrue );
	FS_CheckFilenameIsNotAllowed( to, __func__, qtrue );

#ifndef DEDICATED
	// don't let sound stutter
	// S_ClearSoundBuffer();
#endif

	Q_strncpyz( from_ospath, FS_BuildOSPath( fs_homepath->string, from, NULL ), sizeof( from_ospath ) );
	Q_strncpyz( to_ospath, FS_BuildOSPath( fs_homepath->string, to, NULL ), sizeof( to_ospath ) );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_SV_Rename: %s --> %s\n", from_ospath, to_ospath );
	}

	if ( !Sys_ReplaceFile( from_ospath, to_ospath ) ) {
		// Failed, try copying it and deleting the original
		if ( !FS_CopyFile( from_ospath, to_ospath ) ) {
			Com_Error( ERR_DROP, "Failed to copy %s to %s; source retained", from_ospath, to_ospath );
			return;
		}
		FS_Remove( from_ospath );
	}
}


/*
===========
FS_Rename
===========
*/
void FS_Rename( const char *from, const char *to ) {
	char from_ospath[MAX_OSPATH * 3 + 1];
	char to_ospath[MAX_OSPATH * 3 + 1];
	FILE *f;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !FS_WriteQpathIsValid( from ) || !FS_WriteQpathIsValid( to ) ) {
		return;
	}
	FS_CheckFilenameIsNotAllowed( from, __func__, qfalse );
	FS_CheckFilenameIsNotAllowed( to, __func__, qfalse );

#ifndef DEDICATED
	// don't let sound stutter
	// S_ClearSoundBuffer();
#endif

	Q_strncpyz( from_ospath,
		FS_BuildOSPath( fs_homepath->string, fs_gamedir, from ), sizeof( from_ospath ) );
	Q_strncpyz( to_ospath,
		FS_BuildOSPath( fs_homepath->string, fs_gamedir, to ), sizeof( to_ospath ) );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_Rename: %s --> %s\n", from_ospath, to_ospath );
	}

	f = Sys_FOpen( from_ospath, "rb" );
	if ( f ) {
		fclose( f );
		FS_Remove( to_ospath );
	}

	if ( !Sys_ReplaceFile( from_ospath, to_ospath ) ) {
		// Failed, try copying it and deleting the original
		if ( !FS_CopyFile( from_ospath, to_ospath ) ) {
			Com_Error( ERR_DROP, "Failed to copy %s to %s; source retained", from_ospath, to_ospath );
			return;
		}
		FS_Remove( from_ospath );
	}
}

#ifdef USE_HANDLE_CACHE

static int		hpaksCount;
static pack_t	*hhead;

static void FS_RemoveFromHandleList( pack_t *pak )
{
	if ( pak->next_h != pak ) {
		// cut pak from list
		pak->next_h->prev_h = pak->prev_h;
		pak->prev_h->next_h = pak->next_h;
		if ( hhead == pak ) {
			hhead = pak->next_h;
		}
	} else {
#ifdef _DEBUG
		if ( hhead != pak )
			Com_Error( ERR_DROP, "%s(): invalid head pointer", __func__ );
#endif
		hhead = NULL;
	}

	pak->next_h = NULL;
	pak->prev_h = NULL;
	
	hpaksCount--;

#ifdef _DEBUG
	if ( hpaksCount < 0 ) {
		Com_Error( ERR_DROP, "%s(): negative paks count", __func__ );
	}

	if ( hpaksCount == 0 && hhead != NULL ) {
		Com_Error( ERR_DROP, "%s(): non-null head with zero paks count", __func__ );
	}
#endif
}


static void FS_AddToHandleList( pack_t *pak )
{
#ifdef _DEBUG
	if ( !pak->handle ) {
		Com_Error( ERR_DROP, "%s(): invalid pak handle", __func__ );
	}
	if ( pak->next_h || pak->prev_h ) {
		Com_Error( ERR_DROP, "%s(): invalid pak pointers", __func__ );
	}
#endif
	while ( hpaksCount >= MAX_CACHED_HANDLES ) {
		pack_t *pk = hhead->prev_h; // tail item
#ifdef _DEBUG
		if ( pk->handle == NULL || pk->handleUsed != 0 ) {
			Com_Error( ERR_DROP, "%s(): invalid pak handle", __func__ );
		}
#endif
		unzClose( pk->handle );
		pk->handle = NULL;
		FS_RemoveFromHandleList( pk );
	} 

	if ( hhead == NULL ) {
		pak->next_h = pak;
		pak->prev_h = pak;
	} else {
		hhead->prev_h->next_h = pak;
		pak->prev_h = hhead->prev_h;
		hhead->prev_h = pak;
		pak->next_h = hhead;
	}

	hhead = pak;
	hpaksCount++;
}
#endif


/*
==============
FS_FCloseFile

If the FILE pointer is an open pak file, leave it open.

For some reason, other dll's can't just cal fclose()
on files returned by FS_FOpenFile...
==============
*/
void FS_FCloseFile( fileHandle_t f ) {
	fileHandleData_t *fd;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_FCloseFile" );
#endif

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( f <= 0 || f >= MAX_FILE_HANDLES ) return;
	fd = &fsh[ f ];

	if ( fd->zipFile && fd->pak ) {
		unzCloseCurrentFile( fd->handleFiles.file.z );
		if ( fd->handleFiles.unique ) {
			unzClose( fd->handleFiles.file.z );
		}
		fd->handleFiles.file.z = NULL;
		fd->zipFile = qfalse;
		fd->pak->handleUsed--;
#ifdef USE_HANDLE_CACHE
		if ( fd->pak->handleUsed == 0 ) {
			FS_AddToHandleList( fd->pak );
		}
#else
		if ( !fs_locked->integer ) {
			if ( fd->pak->handle && !fd->pak->handleUsed ) {
				unzClose( fd->pak->handle );
				fd->pak->handle = NULL;
			}
		}
#endif
	} else {
		if ( fd->handleFiles.file.o ) {
			fclose( fd->handleFiles.file.o );
			fd->handleFiles.file.o = NULL;
		}
	}

	Com_Memset( fd, 0, sizeof( *fd ) );
}


/* Close a loose output file before publishing it. fwrite may have accepted
 * buffered bytes whose final flush fails, so callers must check fclose too.
 * The ordinary close path and archive-handle ownership remain unchanged. */
qboolean FS_FCloseFileWrite( fileHandle_t f ) {
	fileHandleData_t *fd;
	qboolean success = qtrue;
	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
		return qfalse;
	}
	if ( f <= 0 || f >= MAX_FILE_HANDLES ) {
		return qfalse;
	}
	fd = &fsh[f];
	if ( fd->zipFile || !fd->handleFiles.file.o ) {
		return qfalse;
	}
	if ( ferror( fd->handleFiles.file.o ) ) success = qfalse;
	// Close even if an earlier stream error has already made the save fail.
	if ( fclose( fd->handleFiles.file.o ) != 0 ) success = qfalse;
	Com_Memset( fd, 0, sizeof( *fd ) );
	return success;
}


/*
===========
FS_ResetReadOnlyAttribute
===========
*/
qboolean FS_ResetReadOnlyAttribute( const char *filename ) {
	char *ospath;

	if ( !FS_WriteQpathIsValid( filename ) ) {
		return qfalse;
	}
	
	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, filename );

	return Sys_ResetReadOnlyAttribute( ospath );
}


qboolean FS_ResetProfileReadOnlyAttribute( const char *filename ) {
	const char *ospath;

	if ( !FS_ProfileQpathIsValid( filename ) ) {
		return qfalse;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );
	return Sys_ResetReadOnlyAttribute( ospath );
}


/*
===========
FS_FOpenProfileFileWrite

Opens an engine-owned file at the active user-profile root. Retail Quake Live
uses this location for qzconfig.cfg and repconfig.cfg while normal game writes
continue to use fs_homepath/fs_gamedir.
===========
*/
fileHandle_t FS_FOpenProfileFileWrite( const char *filename ) {
	const char *ospath;
	fileHandle_t handle;
	fileHandleData_t *fileData;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_ProfileQpathIsValid( filename ) ) {
		return FS_INVALID_HANDLE;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );
	FS_CheckFilenameIsNotAllowed( ospath, __func__, qfalse );

	handle = FS_HandleForFile();
	fileData = &fsh[ handle ];
	FS_InitHandle( fileData );
	fileData->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
	if ( !fileData->handleFiles.file.o ) {
		if ( FS_CreatePath( ospath ) ) {
			return FS_INVALID_HANDLE;
		}
		fileData->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
		if ( !fileData->handleFiles.file.o ) {
			return FS_INVALID_HANDLE;
		}
	}

	if ( fs_debug->integer ) {
		Com_Printf( "FS_FOpenProfileFileWrite: %s\n", ospath );
	}

	Q_strncpyz( fileData->name, filename, sizeof( fileData->name ) );
	fileData->handleSync = qfalse;
	fileData->zipFile = qfalse;
	return handle;
}


/*
===========
FS_FOpenProfileFileRead

Opens only the active user-profile root. This intentionally does not fall
through to fs_basepath, fs_steampath, a mod directory, or a package.
===========
*/
int FS_FOpenProfileFileRead( const char *filename, fileHandle_t *file ) {
	const char *ospath;
	fileHandle_t handle;
	fileHandleData_t *fileData;
	FILE *stream;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !file ) {
		return -1;
	}
	*file = FS_INVALID_HANDLE;

	if ( !FS_ProfileQpathIsValid( filename ) ) {
		return -1;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );
	stream = Sys_FOpen( ospath, "rb" );
	if ( !stream ) {
		return -1;
	}

	handle = FS_HandleForFile();
	fileData = &fsh[ handle ];
	FS_InitHandle( fileData );
	fileData->handleFiles.file.o = stream;
	fileData->handleSync = qfalse;
	fileData->zipFile = qfalse;
	Q_strncpyz( fileData->name, filename, sizeof( fileData->name ) );
	*file = handle;

	if ( fs_debug->integer ) {
		Com_Printf( "FS_FOpenProfileFileRead: %s\n", ospath );
	}

	return FS_FileLength( stream );
}


/*
===========
FS_FOpenFileWrite
===========
*/
fileHandle_t FS_FOpenFileWrite( const char *filename ) {
	char			*ospath;
	fileHandle_t	f;
	fileHandleData_t *fd;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_FOpenFileWrite" );
#endif

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_WriteQpathIsValid( filename ) ) {
		return FS_INVALID_HANDLE;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, filename );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_FOpenFileWrite: %s\n", ospath );
	}

	FS_CheckFilenameIsNotAllowed( ospath, __func__, qfalse );

	f = FS_HandleForFile();
	fd = &fsh[ f ];
	FS_InitHandle( fd );

	// enabling the following line causes a recursive function call loop
	// when running with +set logfile 1 +set developer 1
	//Com_DPrintf( "writing to: %s\n", ospath );
	fd->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
	if ( fd->handleFiles.file.o == NULL ) {
		if ( FS_CreatePath( ospath ) ) {
			return FS_INVALID_HANDLE;
		}
		fd->handleFiles.file.o = Sys_FOpen( ospath, "wb" );
		if ( fd->handleFiles.file.o == NULL ) {
			return FS_INVALID_HANDLE;
		}
	}

	Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
	fd->handleSync = qfalse;
	fd->zipFile = qfalse;

	return f;
}


/*
===========
FS_PrepareWritePath

The OS path FS_FOpenFileWrite would write a game file to, with its
directories made, in a static buffer; NULL for a name it refuses. Ritual's
engines hand their modules such a path (FS_PrepFileWrite, alice.exe
0x0043cb80).
===========
*/
const char *FS_PrepareWritePath( const char *filename ) {
	static char path[MAX_OSPATH * 2 + 1];

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !FS_WriteQpathIsValid( filename ) ) {
		return NULL;
	}
	Q_strncpyz( path, FS_BuildOSPath( fs_homepath->string, fs_gamedir, filename ), sizeof( path ) );
	FS_CheckFilenameIsNotAllowed( path, __func__, qfalse );
	if ( FS_CreatePath( path ) ) {
		return NULL;
	}
	return path;
}


/*
===========
FS_FOpenFileAppend
===========
*/
fileHandle_t FS_FOpenFileAppend( const char *filename ) {
	char			*ospath;
	fileHandleData_t *fd;
	fileHandle_t	f;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_WriteQpathIsValid( filename ) ) {
		return FS_INVALID_HANDLE;
	}

#ifndef DEDICATED
	// don't let sound stutter
	// S_ClearSoundBuffer();
#endif

	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, filename );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_FOpenFileAppend: %s\n", ospath );
	}

	FS_CheckFilenameIsNotAllowed( ospath, __func__, qfalse );

	f = FS_HandleForFile();
	fd = &fsh[ f ];
	FS_InitHandle( fd );

	fd->handleFiles.file.o = Sys_FOpen( ospath, "ab" );
	if ( fd->handleFiles.file.o == NULL ) {
		if ( FS_CreatePath( ospath ) ) {
			return FS_INVALID_HANDLE;
		}
		fd->handleFiles.file.o = Sys_FOpen( ospath, "ab" );
		if ( fd->handleFiles.file.o == NULL ) {
			return FS_INVALID_HANDLE;
		}
	}

	Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
	fd->handleSync = qfalse;
	fd->zipFile = qfalse;

	return f;
}


/*
===========
FS_FilenameCompare

Ignore case and separator char distinctions
===========
*/
qboolean FS_FilenameCompare( const char *s1, const char *s2 ) {
	int		c1, c2;
	
	do {
		c1 = *s1++;
		c2 = *s2++;

		if ( c1 <= 'Z' && c1 >= 'A' )
			c1 += ('a' - 'A');
		else if ( c1 == '\\' || c1 == ':' )
			c1 = '/';

		if ( c2 <= 'Z' && c2 >= 'A' )
			c2 += ('a' - 'A');
		else if ( c2 == '\\' || c2 == ':' )
			c2 = '/';

		if ( c1 != c2 ) {
			return qtrue;		// strings not equal
		}
	} while ( c1 );
	
	return qfalse;		// strings are equal
}


/*
===========
FS_IsExt

Return qtrue if ext matches file extension filename
===========
*/
static qboolean FS_IsExt( const char *filename, const char *ext, size_t namelen )
{
	size_t extlen;

	extlen = strlen( ext );

	if ( extlen > namelen )
		return qfalse;

	filename += namelen - extlen;

	return !Q_stricmp( filename, ext );
}


/*
===========
FS_StripExt
===========
*/
qboolean FS_StripExt( char *filename, const char *ext )
{
	int extlen, namelen;

	extlen = strlen( ext );
	namelen = strlen( filename );

	if ( extlen > namelen )
		return qfalse;

	filename += namelen - extlen;

	if ( !Q_stricmp( filename, ext ) ) 
	{
		filename[0] = '\0';
		return qtrue;
	}

	return qfalse;
}


static const char *FS_HasExt( const char *fileName, const char **extList, int extCount ) 
{
	const char *e;
	int i;

	e = strrchr( fileName, '.' );

	if ( !e ) 
		return NULL;

	for ( i = 0, e++; i < extCount; i++ ) 
	{
		if ( !Q_stricmp( e, extList[i] ) )
			return e;
	}

	return NULL;
}


static qboolean FS_GeneralRef( const char *filename ) 
{
	// allowed non-ref extensions
	static const char *extList[] = { "config", "shader", "shaderx", "mtr", "arena", "menu", "bot", "cfg", "txt" };

	if ( FS_HasExt( filename, extList, ARRAY_LEN( extList ) ) )
		return qfalse;
	
	if ( !Q_stricmp( filename, "vm/qagame.qvm" ) )
		return qfalse;

	if ( strstr( filename, "levelshots" ) )
		return qfalse;

	return qtrue;
}


/*
===========
FS_BypassPure
===========
*/
static int numServerPaks;
void FS_BypassPure( void )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_BypassPure" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );
	numServerPaks = fs_numServerPaks;
	fs_numServerPaks = 0;
}


/*
===========
FS_RestorePure
===========
*/
void FS_RestorePure( void )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_RestorePure" );
#endif
	fs_numServerPaks = numServerPaks;
	if ( fs_searchpaths ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	}
}


static int FS_ModuleReferenceFlag( const char *filename ) {
	const comGamePureProof_t proof = Com_GameProfile()->pureProof;
	/* Jedi Academy proves admission with the same native pair, and its own
	 * rule marks both those names and Quake's QVM names, so it falls through
	 * to the QVM comparison below instead of returning here. */
	if ( proof == COM_PURE_PROOF_RTCW_NATIVE || proof == COM_PURE_PROOF_WOLFET_NATIVE ||
		proof == COM_PURE_PROOF_JKA_NATIVE ) {
		unsigned slot;
		char name[MAX_QPATH];
		for ( slot = 0; slot < 2; ++slot ) {
			if ( Com_GameManagerPureModuleFilename( Com_GameProfile(), slot, ARCH_STRING,
				DLL_EXT, name, sizeof( name ) ) && !FS_FilenameCompare( name, filename ) )
				return slot ? FS_UI_REF : FS_CGAME_REF;
		}
		if ( proof != COM_PURE_PROOF_JKA_NATIVE ) return 0;
	}
	if ( !strcmp( filename, "vm/cgame.qvm" ) ) return FS_CGAME_REF;
	if ( !strcmp( filename, "vm/ui.qvm" ) ) return FS_UI_REF;
	return 0;
}

static int FS_OpenFileInPak( fileHandle_t *file, pack_t *pak, fileInPack_t *pakFile, qboolean uniqueFILE ) {
	fileHandleData_t *f;
	fileHandle_t slot;
	unzFile zipHandle;
	FILE *temp;

	// mark the pak as having been referenced and mark specifics on cgame and ui
	// these are loaded from all pk3s
	// from every pk3 file.

	if ( !( pak->referenced & FS_GENERAL_REF ) && FS_GeneralRef( pakFile->name ) ) {
		pak->referenced |= FS_GENERAL_REF;
	}
	pak->referenced |= FS_ModuleReferenceFlag( pakFile->name );

	// Both the handle length and the public return value are signed ints.
	*file = FS_INVALID_HANDLE;
	if ( pakFile->size > INT_MAX ) return -1;
	slot = FS_HandleForFile();

	if ( pak->format == PACK_FORMAT_PAK ) {
		if ( pakFile->pos > (unsigned long)INT_MAX - pakFile->size ) return -1;
		temp = Sys_FOpen( pak->pakFilename, "rb" );
		if ( temp == NULL ) {
			Com_Printf( S_COLOR_RED "Error opening %s@%s\n", pak->pakBasename, pakFile->name );
			*file = FS_INVALID_HANDLE;
			return -1;
		}

		if ( fseek( temp, (long)pakFile->pos, SEEK_SET ) != 0 ) {
			fclose( temp );
			Com_Printf( S_COLOR_RED "Error seeking %s@%s\n", pak->pakBasename, pakFile->name );
			*file = FS_INVALID_HANDLE;
			return -1;
		}

		*file = slot;
		f = &fsh[ *file ];
		FS_InitHandle( f );

		f->zipFile = qfalse;
		f->handleFiles.file.o = temp;
		f->handleFiles.unique = qtrue;
		f->zipFilePos = pakFile->pos;
		f->zipFileLen = pakFile->size;
		f->pakIndex = pak->index;
		fs_lastPakIndex = pak->index;
		f->pak = pak;
		Q_strncpyz( f->name, pakFile->name, sizeof( f->name ) );

		if ( fs_debug->integer ) {
			Com_Printf( "FS_FOpenFileRead: %s (found in '%s')\n",
				pakFile->name, pak->pakFilename );
		}

		return (int)pakFile->size;
	}

	if ( !pak->handle ) {
		pak->handle = unzOpen( pak->readFilename ? pak->readFilename : pak->pakFilename );
		if ( !pak->handle ) {
			Com_Printf( S_COLOR_RED "Error opening %s@%s\n", pak->pakBasename, pakFile->name );
			*file = FS_INVALID_HANDLE;
			return -1;
		}
	}

	// A nested read must never reset or free another open entry's decoder.
	if ( ((unz_s *)pak->handle)->pfile_in_zip_read ) uniqueFILE = qtrue;
	zipHandle = pak->handle;
	if ( uniqueFILE ) {
		zipHandle = unzReOpen( pak->readFilename ? pak->readFilename : pak->pakFilename, pak->handle );
	}

	if ( !zipHandle || unzSetCurrentFileInfoPosition( zipHandle, pakFile->pos ) != UNZ_OK ||
		((unz_s *)zipHandle)->cur_file_info.uncompressed_size != pakFile->size ||
		unzOpenCurrentFile( zipHandle ) != UNZ_OK ) {
		if ( uniqueFILE && zipHandle ) unzClose( zipHandle );
		if ( !pak->handleUsed ) {
#ifdef USE_HANDLE_CACHE
			if ( pak->next_h ) FS_RemoveFromHandleList( pak );
#endif
			unzClose( pak->handle );
			pak->handle = NULL;
		}
		Com_Printf( S_COLOR_RED "Error opening %s@%s\n", pak->pakBasename, pakFile->name );
		return -1;
	}

	*file = slot;
	f = &fsh[slot];
	FS_InitHandle( f );
	f->zipFile = qtrue;
	f->handleFiles.file.z = zipHandle;
	f->handleFiles.unique = uniqueFILE;
	Q_strncpyz( f->name, pakFile->name, sizeof( f->name ) );
	f->zipFilePos = pakFile->pos;
	f->zipFileLen = pakFile->size;
	f->pakIndex = pak->index;
	fs_lastPakIndex = pak->index;
	f->pak = pak;

#ifdef USE_HANDLE_CACHE
	if ( pak->next_h ) {
		FS_RemoveFromHandleList( pak );
	}
#endif

	pak->handleUsed++;

	if ( fs_debug->integer ) {
		Com_Printf( "FS_FOpenFileRead: %s (found in '%s')\n",
			pakFile->name, pak->pakFilename );
	}

	return f->zipFileLen;
}


/*
===========
FS_FOpenFileRead

Finds the file in the search path.
Returns filesize and an open FILE pointer.
Used for streaming data out of either a
separate file or a ZIP file.
===========
*/
extern qboolean		com_fullyInitialized;

int FS_FOpenFileRead( const char *filename, fileHandle_t *file, qboolean uniqueFILE ) {
	const searchpath_t	*search;
	char			*netpath;
	pack_t			*pak;
	fileInPack_t	*pakFile;
	directory_t		*dir;
	long			hash;
	long			fullHash;
	FILE			*temp;
	int				length;
	fileHandleData_t *f;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_FOpenFileRead" );
#endif

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !filename ) {
		Com_Error( ERR_FATAL, "FS_FOpenFileRead: NULL 'filename' parameter passed\n" );
	}

	// qpaths are not supposed to have a leading slash
	if ( filename[0] == '/' || filename[0] == '\\' ) {
		filename++;
	}

	// make absolutely sure that it can't back up the path.
	// The searchpaths do guarantee that something will always
	// be prepended, so we don't need to worry about "c:" or "//limbo"
	if ( FS_CheckDirTraversal( filename ) ) {
		if (file) {
			*file = FS_INVALID_HANDLE;
		}
		return -1;
	}

	// we will calculate full hash only once then just mask it by current pack->hashSize
	// we can do that as long as we know properties of our hash function
	fullHash = FS_HashFileName( filename, 0U );

	if ( file == NULL ) {
		// just wants to see if file is there
		for ( search = fs_searchpaths ; search ; search = search->next ) {
			// is the element a pak file?
			if ( search->pack && search->pack->hashTable[ (hash = fullHash & (search->pack->hashSize-1)) ] ) {
				// skip non-pure files
				if ( !FS_PakIsPure( search->pack ) )
					continue;
				// look through all the pak file elements
				pak = search->pack;
				pakFile = pak->hashTable[hash];
				do {
					// case and separator insensitive comparisons
					if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
						// found it!
						return pakFile->size; 
					}
					pakFile = pakFile->next;
				} while ( pakFile != NULL );
			} else if ( search->dir && search->policy != DIR_DENY && FS_RitualDirectoryFileAllowed( filename ) ) {
				dir = search->dir;
				netpath = FS_BuildSearchPathOSPath( dir, filename );
				if ( netpath[0] == '\0' ) {
					continue;
				}
				temp = Sys_FOpen( netpath, "rb" );
				if ( temp ) {
					length = FS_FileLength( temp );
					fclose( temp );
					return length;
				}
			}
		}
		return -1;
	}

	// make sure the q3key file is only readable by the quake3.exe at initialization
	// any other time the key should only be accessed in memory using the provided functions
	if ( com_fullyInitialized && strstr( filename, "q3key" ) ) {
		*file = FS_INVALID_HANDLE;
		return -1;
	}

	//
	// search through the path, one element at a time
	//
	for ( search = fs_searchpaths ; search ; search = search->next ) {
		// is the element a pak file?
		if ( search->pack && search->pack->hashTable[ (hash = fullHash & (search->pack->hashSize-1)) ] ) {
			// disregard if it doesn't match one of the allowed pure pak files
			if ( !FS_PakIsPure( search->pack ) ) {
				continue;
			}
			// look through all the pak file elements
			pak = search->pack;
			pakFile = pak->hashTable[hash];
			do {
				// case and separator insensitive comparisons
				if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
					// found it!
					return FS_OpenFileInPak( file, pak, pakFile, uniqueFILE );
				}
				pakFile = pakFile->next;
			} while ( pakFile != NULL );
		} else if ( search->dir && search->policy != DIR_DENY && FS_RitualDirectoryFileAllowed( filename ) ) {
			// check a file in the directory tree
			dir = search->dir;

			netpath = FS_BuildSearchPathOSPath( dir, filename );
			if ( netpath[0] == '\0' ) {
				continue;
			}

			temp = Sys_FOpen( netpath, "rb" );
			if ( temp == NULL ) {
				continue;
			}

			*file = FS_HandleForFile();
			f = &fsh[ *file ];
			FS_InitHandle( f );

			f->handleFiles.file.o = temp;
			Q_strncpyz( f->name, filename, sizeof( f->name ) );
			f->zipFile = qfalse;

			if ( fs_debug->integer ) {
				Com_Printf( "FS_FOpenFileRead: %s (found in '%s/%s')\n", filename,
					dir->path, dir->gamedir );
			}

			return FS_FileLength( f->handleFiles.file.o );
		}
	}

#ifdef FS_MISSING
	if ( missingFiles ) {
		fprintf( missingFiles, "%s\n", filename );
	}
#endif

	*file = FS_INVALID_HANDLE;
	return -1;
}


/*
===========
FS_TouchFileInPak
===========
*/
void FS_TouchFileInPak( const char *filename ) {
	const searchpath_t *search;
	long			fullHash, hash;
	pack_t			*pak;
	fileInPack_t	*pakFile;

	fullHash = FS_HashFileName( filename, 0U );

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		
		// is the element a pak file?
		if ( !search->pack )
			continue;
		
		if ( search->pack->exclude ) // skip paks in \fs_excludeReference list
			continue;

		if ( search->pack->hashTable[ (hash = fullHash & (search->pack->hashSize-1)) ] ) {
			pak = search->pack;
			pakFile = pak->hashTable[hash];
			do {
				// case and separator insensitive comparisons
				if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
					// found it!
					if ( !( pak->referenced & FS_GENERAL_REF ) && FS_GeneralRef( filename ) ) {
						pak->referenced |= FS_GENERAL_REF;
					}
					pak->referenced |= FS_ModuleReferenceFlag( filename );
					return;
				}
				pakFile = pakFile->next;
			} while ( pakFile != NULL );
		}
	}
}


/*
===========
FS_Home_FOpenFileRead
===========
*/
int FS_Home_FOpenFileRead( const char *filename, fileHandle_t *file ) 
{
	char path[ MAX_OSPATH*3 + 1 ];
	fileHandleData_t *fd;
	fileHandle_t f;	

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	// should never happen but for safe
	if ( !file ) { 
		return -1;
	}

	// allocate new file handle
	f = FS_HandleForFile(); 
	fd = &fsh[ f ];
	FS_InitHandle( fd );

	Com_sprintf( path, sizeof( path ), "%s%c%s%c%s", fs_homepath->string,
		PATH_SEP, fs_gamedir, PATH_SEP, filename );

	if ( fs_debug->integer ) {
		Com_Printf( "%s: %s\n", __func__, path );
	}

	fd->handleFiles.file.o = Sys_FOpen( path, "rb" );
	if ( fd->handleFiles.file.o != NULL ) {
		Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
		fd->handleSync = qfalse;
		fd->zipFile = qfalse;
		*file = f;
		return FS_FileLength( fd->handleFiles.file.o );
	}

	*file = FS_INVALID_HANDLE;
	return -1;
}


/*
=================
FS_Read

Properly handles partial reads
=================
*/
int FS_Read( void *buffer, int len, fileHandle_t f ) {
	int		block, remaining;
	int		read;
	byte	*buf;
	int		tries;
	FILE	*file;
	long	entryPos;
	long	entryRemaining;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( f <= 0 || f >= MAX_FILE_HANDLES || len <= 0 || !buffer || !fsh[f].handleFiles.file.v ) {
		return 0;
	}

	buf = (byte *)buffer;

	if ( !fsh[f].zipFile && fsh[f].pak && fsh[f].pak->format == PACK_FORMAT_PAK ) {
		file = fsh[f].handleFiles.file.o;
		entryPos = ftell( file );
		if ( entryPos < fsh[f].zipFilePos ) {
			return 0;
		}
		entryRemaining = fsh[f].zipFileLen - ( entryPos - fsh[f].zipFilePos );
		if ( entryRemaining <= 0 ) {
			return 0;
		}
		if ( len > entryRemaining ) {
			len = (int)entryRemaining;
		}
	}

	fs_readCount += len;

	if ( !fsh[f].zipFile ) {
#ifdef FNTECH3_PROFILE_H
		comProfileToken_t profRead;
		const char *readKind = ( fsh[f].pak && fsh[f].pak->format == PACK_FORMAT_PAK ) ? "pak" : "loose";
		Com_ProfileBeginFast( &profRead, COM_PROF_CAT_FILESYSTEM,
			( fsh[f].pak && fsh[f].pak->format == PACK_FORMAT_PAK ) ? "fs.read_pak" : "fs.read_loose",
			readKind, 0u, 0u, 0u, 0, COM_PROF_FLAG_BLOCKING_IO );
#endif
		remaining = len;
		tries = 0;
		while (remaining) {
			block = remaining;
			read = fread( buf, 1, block, fsh[f].handleFiles.file.o );
			if (read == 0) {
				// we might have been trying to read from a CD, which
				// sometimes returns a 0 read on windows
				if (!tries) {
					tries = 1;
				} else {
#ifdef FNTECH3_PROFILE_H
					Com_ProfileEndFast( &profRead, 1u, (uint64_t)( len - remaining ), 0, 0, COM_PROF_OUTCOME_OK );
#endif
					return len-remaining;	//Com_Error (ERR_FATAL, "FS_Read: 0 bytes read");
				}
			}

			if (read == -1) {
#ifdef FNTECH3_PROFILE_H
				Com_ProfileEndFast( &profRead, 0u, (uint64_t)( len - remaining ), 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
				Com_Error (ERR_FATAL, "FS_Read: -1 bytes read");
			}

			remaining -= read;
			buf += read;
		}
#ifdef FNTECH3_PROFILE_H
		Com_ProfileEndFast( &profRead, 1u, (uint64_t)len, 0, 0, COM_PROF_OUTCOME_OK );
#endif
		return len;
	} else {
#ifdef FNTECH3_PROFILE_H
		comProfileToken_t profZip;
		int zipBytes;
		Com_ProfileBeginFast( &profZip, COM_PROF_CAT_FILESYSTEM, "fs.read_pak", "pk3",
			0u, 0u, 0u, 0, COM_PROF_FLAG_BLOCKING_IO );
		zipBytes = unzReadCurrentFile( fsh[f].handleFiles.file.z, buffer, len );
		Com_ProfileEndFast( &profZip, 1u, (uint64_t)( zipBytes > 0 ? zipBytes : 0 ), 0, 0,
			zipBytes >= 0 ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_ERROR );
		return zipBytes;
#else
		return unzReadCurrentFile( fsh[f].handleFiles.file.z, buffer, len );
#endif
	}
}


/*
=================
FS_Write

Properly handles partial writes
=================
*/
int FS_Write( const void *buffer, int len, fileHandle_t h ) {
	int		block, remaining;
	size_t	written;
	byte	*buf;
	int		tries;
	FILE	*f;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !FS_WriteRequestIsValid( buffer, len, h ) ) {
		return 0;
	}
	if ( len == 0 ) {
		return 0;
	}
	if ( fsh[h].zipFile || !fsh[h].handleFiles.file.o ) {
		return 0;
	}

	f = fsh[h].handleFiles.file.o;
	buf = (byte *)buffer;

	remaining = len;
	tries = 0;
	while (remaining) {
		block = remaining;
		written = fwrite (buf, 1, block, f);
		if (written == 0) {
			if (!tries) {
				tries = 1;
			} else {
				Com_Printf( "FS_Write: 0 bytes written\n" );
				return 0;
			}
		}

		remaining -= (int)written;
		buf += written;
	}
	if ( fsh[h].handleSync ) {
		fflush( f );
	}
	return len;
}

void QDECL FS_Printf( fileHandle_t h, const char *fmt, ... ) {
	va_list		argptr;
	char		msg[MAXPRINTMSG];

	va_start (argptr,fmt);
	Q_vsnprintf (msg, sizeof(msg), fmt, argptr);
	va_end (argptr);

	FS_Write(msg, strlen(msg), h);
}

#define PK3_SEEK_BUFFER_SIZE 65536

/*
=================
FS_Seek

=================
*/
int FS_Seek( fileHandle_t f, long offset, fsOrigin_t origin ) {
	int		_origin;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
		return -1;
	}

	if ( f <= 0 || f >= MAX_FILE_HANDLES || !fsh[f].handleFiles.file.v ) return -1;

	if ( fsh[f].zipFile || ( fsh[f].pak && fsh[f].pak->format == PACK_FORMAT_PAK ) ) {
		const int length = fsh[f].zipFileLen;
		const int current = FS_FTell( f );
		int base, target;
		unzFile zip;
		byte buffer[PK3_SEEK_BUFFER_SIZE];

		if ( current < 0 || current > length ) return -1;
		switch ( origin ) {
		case FS_SEEK_SET: base = 0; break;
		case FS_SEEK_CUR: base = current; break;
		case FS_SEEK_END: base = length; break;
		default:
			Com_Error( ERR_FATAL, "Bad origin in FS_Seek" );
			return -1;
		}
		// Clamp before addition, including LONG_MIN and LONG_MAX on Win32.
		if ( offset < -base ) target = 0;
		else if ( offset > length - base ) target = length;
		else target = base + (int)offset;

		if ( !fsh[f].zipFile ) {
			return fseek( FS_FileForHandle( f ), fsh[f].zipFilePos + target, SEEK_SET );
		}

		// ZIP callers expect the requested offset on success, even when clamped.
		if ( target == current ) return (int)offset;
		zip = fsh[f].handleFiles.file.z;
		if ( !((unz_s *)zip)->cur_file_info.compression_method ) {
			return unzSeekStored( zip, target ) == UNZ_OK ? (int)offset : -1;
		}
		if ( target < current ) {
			if ( unzSetCurrentFileInfoPosition( zip, fsh[f].zipFilePos ) != UNZ_OK ||
				unzOpenCurrentFile( zip ) != UNZ_OK ) return -1;
		} else {
			// Reuse the inflater for all forward seeks, including absolute ones.
			target -= current;
		}
		while ( target > 0 ) {
			int chunk = target > PK3_SEEK_BUFFER_SIZE ? PK3_SEEK_BUFFER_SIZE : target;
			if ( FS_Read( buffer, chunk, f ) != chunk ) return -1;
			target -= chunk;
		}
		return (int)offset;
	} else {
		FILE *file = FS_FileForHandle( f );

		switch( origin ) {
		case FS_SEEK_CUR:
			_origin = SEEK_CUR;
			break;
		case FS_SEEK_END:
			_origin = SEEK_END;
			break;
		case FS_SEEK_SET:
			_origin = SEEK_SET;
			break;
		default:
			Com_Error( ERR_FATAL, "Bad origin in FS_Seek" );
			return -1;
		}

		return fseek( file, offset, _origin );
	}
}


/*
======================================================================================

CONVENIENCE FUNCTIONS FOR ENTIRE FILES

======================================================================================
*/

qboolean FS_FileIsInPAK( const char *filename, int *pChecksum, char *pakName ) {
	const searchpath_t	*search;
	const pack_t		*pak;
	const fileInPack_t	*pakFile;
	long			hash;
	long			fullHash;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !filename ) {
		Com_Error( ERR_FATAL, "FS_FOpenFileRead: NULL 'filename' parameter passed" );
	}

	// qpaths are not supposed to have a leading slash
	while ( filename[0] == '/' || filename[0] == '\\' )
		filename++;

	// make absolutely sure that it can't back up the path.
	// The searchpaths do guarantee that something will always
	// be prepended, so we don't need to worry about "c:" or "//limbo" 
	if ( FS_CheckDirTraversal( filename ) ) {
		return qfalse;
	}

	fullHash = FS_HashFileName( filename, 0U );

	//
	// search through the path, one element at a time
	//
	for ( search = fs_searchpaths ; search ; search = search->next ) {

		// is the element a pak file?
		if ( search->pack && search->pack->hashTable[ (hash = fullHash & (search->pack->hashSize-1)) ] ) {
			// disregard if it doesn't match one of the allowed pure pak files
			//if ( !FS_PakIsPure( search->pack ) ) {
			//	continue;
			//}
			//
			if ( search->pack->exclude ) {
				continue;
			}

			// look through all the pak file elements
			pak = search->pack;
			pakFile = pak->hashTable[hash];
			do {
				// case and separator insensitive comparisons
				if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
					if ( pChecksum ) {
						*pChecksum = pak->pure_checksum;
					}
					if ( pakName ) {
						Com_sprintf( pakName, MAX_OSPATH, "%s/%s%s", pak->pakGamename, pak->pakBasename,
							pak->format == PACK_FORMAT_PAK ? ".pak" : "" );
					}
					return qtrue;
				}
				pakFile = pakFile->next;
			} while ( pakFile != NULL );
		}
	}
	return qfalse;
}

static const char *FS_GetPackExtension( const char *filename )
{
	if ( COM_CompareExtension( filename, ".pak" ) ) {
		return ".pak";
	}

	if ( COM_CompareExtension( filename, ".pk3" ) ) {
		return ".pk3";
	}

	return NULL;
}

static qboolean FS_StripPackExtension( char *filename )
{
	return FS_StripExt( filename, ".pk3" ) || FS_StripExt( filename, ".pak" );
}

static pack_t *FS_LoadArchiveFile( const char *archivefile )
{
	const char *ext;
	pack_t *pack;

	ext = FS_GetPackExtension( archivefile );

	if ( ext != NULL && !Q_stricmp( ext, ".pak" ) ) {
		return FS_LoadPakFile( archivefile );
	}

	pack = FS_LoadZipFile( archivefile );
	if ( pack != NULL ) {
		return pack;
	}

	if ( ext != NULL && !Q_stricmp( ext, ".pk3" ) ) {
		return FS_LoadPakFile( archivefile );
	}

	return NULL;
}


/* Archive members are virtual paths, never OS paths. Validate every component
 * before constructing games/<profile>/<gamedir>/<qpath>, including values from
 * search paths, so neither traversal nor truncation can cross a profile. */
static qboolean FS_RootArchiveSafePath( const char *path, qboolean singleComponent )
{
	const char *part;
	const char *p;

	if ( path == NULL || path[0] == '\0' ) return qfalse;
	part = path;
	for ( p = path; ; p++ ) {
		if ( *p == '/' || *p == '\0' ) {
			if ( p == part || ( p - part == 1 && part[0] == '.' ) ||
				( p - part == 2 && part[0] == '.' && part[1] == '.' ) ) return qfalse;
			if ( *p == '\0' ) return qtrue;
			if ( singleComponent ) return qfalse;
			part = p + 1;
		} else if ( *p == '\\' || *p == ':' || (unsigned char) *p < 32 || *p == 127 ) {
			return qfalse;
		}
	}
}


static qboolean FS_RootArchiveAllowsMapSidecar( const char *qpath )
{
	static const char mapsPrefix[] = "maps/";

	if ( qpath == NULL ) {
		return qfalse;
	}

	if ( Q_stricmpn( qpath, mapsPrefix, (int) sizeof( mapsPrefix ) - 1 ) ) {
		return qfalse;
	}

	return COM_CompareExtension( qpath, ".azb" ) ||
		COM_CompareExtension( qpath, ".fog" ) ||
		COM_CompareExtension( qpath, ".lights.json" );
}


static qboolean FS_RootArchiveAllowsFile( const char *qpath )
{
	return FS_RootArchiveSafePath( qpath, qfalse ) &&
		( !FS_FilenameCompare( qpath, FNTECH3_ROOT_ARCHIVE_RENDERER_SHADER ) ||
			!FS_FilenameCompare( qpath, FNTECH3_ROOT_ARCHIVE_WEAPON_SOUNDS ) ||
			( ( Com_GameIsQuake3() || Com_GameIsRTCW() || Com_GameIsWolfET() || Com_GameIsSTVEF()
				|| Com_GameIsRitual() || Com_GameIsJKAMP() || Com_GameIsJK2MP() ) &&
				( !FS_FilenameCompare( qpath, "fntech3-hud.json" ) ||
					!FS_FilenameCompare( qpath, "fnq3-hud.json" ) ) ) ||
			FS_RootArchiveAllowsMapSidecar( qpath ) );
}


static int FS_RootArchiveAddCandidate(
	char candidates[][ MAX_ZPATH ],
	int maxCandidates,
	int candidateCount,
	const char *candidate )
{
	int i;

	if ( candidate == NULL || candidate[ 0 ] == '\0' || candidateCount >= maxCandidates ) {
		return candidateCount;
	}

	if ( strlen( candidate ) >= MAX_ZPATH ) {
		return candidateCount;
	}

	for ( i = 0; i < candidateCount; i++ ) {
		if ( !FS_FilenameCompare( candidates[ i ], candidate ) ) {
			return candidateCount;
		}
	}

	Q_strncpyz( candidates[ candidateCount ], candidate, MAX_ZPATH );
	return candidateCount + 1;
}


static int FS_RootArchiveAddGameCandidate(
	char candidates[][ MAX_ZPATH ],
	int maxCandidates,
	int candidateCount,
	const char *profile,
	const char *game,
	const char *qpath )
{
	char candidate[ MAX_ZPATH ];

	if ( !FS_RootArchiveSafePath( profile, qtrue ) ||
		!FS_RootArchiveSafePath( game, qtrue ) || !FS_RootArchiveSafePath( qpath, qfalse ) ) {
		return candidateCount;
	}

	if ( strlen( "games/" ) + strlen( profile ) + 1 + strlen( game ) + 1 + strlen( qpath ) >= MAX_ZPATH ) {
		return candidateCount;
	}

	Com_sprintf( candidate, sizeof( candidate ), "games/%s/%s/%s", profile, game, qpath );
	return FS_RootArchiveAddCandidate( candidates, maxCandidates, candidateCount, candidate );
}


static const char *FS_RootArchiveSearchPathGameDir( const searchpath_t *search )
{
	if ( search == NULL ) {
		return NULL;
	}

	if ( search->pack != NULL && search->pack->pakGamename != NULL && search->pack->pakGamename[ 0 ] != '\0' ) {
		return search->pack->pakGamename;
	}

	if ( search->dir != NULL && search->dir->gamedir != NULL && search->dir->gamedir[ 0 ] != '\0' ) {
		return search->dir->gamedir;
	}

	return NULL;
}


static int FS_RootArchiveBuildCandidates(
	const char *qpath,
	char candidates[][ MAX_ZPATH ],
	int maxCandidates )
{
	const comGameProfile_t *profile = Com_GameProfile();
	const searchpath_t *search;
	const char *gameDir;
	int candidateCount;

	candidateCount = 0;
	if ( profile == NULL ) return 0;

	/* Preserve the active filesystem's mod/base ordering, but only inside this
	 * immutable profile's namespace. No unscoped or other-profile fallback. */
	for ( search = fs_searchpaths; search != NULL; search = search->next ) {
		gameDir = FS_RootArchiveSearchPathGameDir( search );
		candidateCount = FS_RootArchiveAddGameCandidate(
			candidates, maxCandidates, candidateCount, profile->key, gameDir, qpath );
	}

	if ( fs_gamedirvar != NULL && fs_gamedirvar->string[ 0 ] != '\0' ) {
		candidateCount = FS_RootArchiveAddGameCandidate(
			candidates, maxCandidates, candidateCount, profile->key, fs_gamedirvar->string, qpath );
	}

	if ( basegame != NULL && basegame[ 0 ] != '\0' ) {
		candidateCount = FS_RootArchiveAddGameCandidate(
			candidates, maxCandidates, candidateCount, profile->key, basegame, qpath );
	}

	return FS_RootArchiveAddGameCandidate(
		candidates, maxCandidates, candidateCount, profile->key, profile->baseGame, qpath );
}


static int FS_RootArchiveAddArchivePath(
	char archivePaths[][ MAX_OSPATH ],
	int maxArchivePaths,
	int archivePathCount,
	const char *basePath )
{
	const char *archivePath;
	int i;

	if ( basePath == NULL || basePath[ 0 ] == '\0' || archivePathCount >= maxArchivePaths ) {
		return archivePathCount;
	}

	archivePath = FS_BuildOSPath( basePath, FNTECH3_ROOT_ARCHIVE_NAME, NULL );
	if ( strlen( archivePath ) >= MAX_OSPATH ) {
		return archivePathCount;
	}

	for ( i = 0; i < archivePathCount; i++ ) {
		if ( !FS_FilenameCompare( archivePaths[ i ], archivePath ) ) {
			return archivePathCount;
		}
	}

	Q_strncpyz( archivePaths[ archivePathCount ], archivePath, MAX_OSPATH );
	return archivePathCount + 1;
}


static int FS_RootArchiveBuildArchivePaths(
	char archivePaths[][ MAX_OSPATH ],
	int maxArchivePaths )
{
	int archivePathCount;

	archivePathCount = 0;

#if defined( __APPLE__ ) || defined( __linux__ )
	/* Project-owned engine data must match the executable that consumes it.
	 * Prefer its adjacent archive, then retain the historical working/base path
	 * locations as development and compatibility fallbacks. */
	archivePathCount = FS_RootArchiveAddArchivePath(
		archivePaths, maxArchivePaths, archivePathCount, Sys_DefaultAppPath() );
#endif

	archivePathCount = FS_RootArchiveAddArchivePath(
		archivePaths, maxArchivePaths, archivePathCount, Sys_Pwd() );

	if ( fs_basepath != NULL && fs_basepath->string[ 0 ] != '\0' ) {
		archivePathCount = FS_RootArchiveAddArchivePath(
			archivePaths, maxArchivePaths, archivePathCount, fs_basepath->string );
	}

#ifdef __APPLE__
	if ( fs_apppath != NULL && fs_apppath->string[ 0 ] != '\0' ) {
		archivePathCount = FS_RootArchiveAddArchivePath(
			archivePaths, maxArchivePaths, archivePathCount, fs_apppath->string );
	}
#endif

	return archivePathCount;
}


/*
=================
FS_ReadFileFromRootArchive

Read profile-scoped source-port assets from a fixed archive next to the executable.
Restricted to explicitly owned renderer, audio-zone, global-fog, and sound-shader sidecars so it doesn't widen the general data search path.
=================
*/
// Whole-file validation is explicit: the inherited unzip reader does not
// accumulate or check CRCs during streaming reads/close.
static qboolean FS_ZipPayloadMatches( unzFile archive, const byte *data, int length ) {
	unz_file_info info;
	return length >= 0 && unzGetCurrentFileInfo( archive, &info, NULL, 0, NULL, 0, NULL, 0 ) == UNZ_OK
		&& info.uncompressed_size == (unsigned long) length
		&& info.crc == crc32_buffer( data, (unsigned int) length );
}

static int FS_ReadFileFromRootArchive( const char *qpath, void **buffer )
{
	const char *archivePath;
	const char *archiveEntry;
	unzFile archive;
	unz_file_info fileInfo;
	byte *buf;
	char archivePaths[ FNTECH3_ROOT_ARCHIVE_MAX_PATHS ][ MAX_OSPATH ];
	char candidates[ FNTECH3_ROOT_ARCHIVE_MAX_ENTRIES ][ MAX_ZPATH ];
	int archivePathCount;
	int archivePathIndex;
	int candidateCount;
	int candidateIndex;
	int err;
	int len;
	int total;

	if ( buffer != NULL ) *buffer = NULL;
	if ( !FS_RootArchiveAllowsFile( qpath ) ) {
		return -1;
	}

	archivePathCount = FS_RootArchiveBuildArchivePaths( archivePaths, ARRAY_LEN( archivePaths ) );
	if ( archivePathCount == 0 ) {
		if ( fs_debug->integer ) {
			Com_Printf( "FS_ReadFile: %s (%s has no candidate paths)\n", qpath, FNTECH3_ROOT_ARCHIVE_NAME );
		}
		return -1;
	}

	candidateCount = FS_RootArchiveBuildCandidates( qpath, candidates, ARRAY_LEN( candidates ) );
	if ( candidateCount == 0 ) {
		if ( fs_debug->integer ) {
			Com_Printf( "FS_ReadFile: %s (%s has no candidate entries)\n", qpath, FNTECH3_ROOT_ARCHIVE_NAME );
		}
		return -1;
	}

	archive = NULL;
	archivePath = NULL;
	archiveEntry = NULL;
	for ( archivePathIndex = 0; archivePathIndex < archivePathCount; archivePathIndex++ ) {
		archive = unzOpen( archivePaths[ archivePathIndex ] );
		if ( archive == NULL ) {
			if ( fs_debug->integer ) {
				Com_Printf( "FS_ReadFile: %s (%s not opened: '%s')\n",
					qpath, FNTECH3_ROOT_ARCHIVE_NAME, archivePaths[ archivePathIndex ] );
			}
			continue;
		}

		for ( candidateIndex = 0; candidateIndex < candidateCount; candidateIndex++ ) {
			err = unzGoToFirstFile( archive );
			if ( err != UNZ_OK ) {
				break;
			}

			err = unzLocateFile( archive, candidates[ candidateIndex ], 2 );
			if ( err == UNZ_OK ) {
				archivePath = archivePaths[ archivePathIndex ];
				archiveEntry = candidates[ candidateIndex ];
				break;
			}
		}

		if ( archiveEntry != NULL ) {
			break;
		}

		unzClose( archive );
		archive = NULL;
	}

	if ( archiveEntry == NULL ) {
		if ( fs_debug->integer ) {
			Com_Printf( "FS_ReadFile: %s (not found in %s; tried", qpath, FNTECH3_ROOT_ARCHIVE_NAME );
			for ( candidateIndex = 0; candidateIndex < candidateCount; candidateIndex++ ) {
				Com_Printf( "%s%s", candidateIndex == 0 ? " " : ", ", candidates[ candidateIndex ] );
			}
			Com_Printf( ")\n" );
		}
		return -1;
	}

	err = unzGetCurrentFileInfo( archive, &fileInfo, NULL, 0, NULL, 0, NULL, 0 );
	if ( err != UNZ_OK ) {
		unzClose( archive );
		return -1;
	}

	if ( fileInfo.compression_method != 0 && fileInfo.compression_method != 8 /* Z_DEFLATED */ ) {
		Com_Printf( S_COLOR_YELLOW "%s|%s: unsupported compression method %i\n",
			FNTECH3_ROOT_ARCHIVE_NAME, archiveEntry, (int) fileInfo.compression_method );
		unzClose( archive );
		return -1;
	}

	if ( fileInfo.uncompressed_size >= (unsigned long) INT_MAX ) {
		unzClose( archive );
		return -1;
	}

	len = (int) fileInfo.uncompressed_size;
	if ( buffer == NULL ) {
		if ( fs_debug->integer ) {
			Com_Printf( "FS_ReadFile: %s (found as '%s' in '%s')\n",
				qpath, archiveEntry, archivePath );
		}
		unzClose( archive );
		return len;
	}

	err = unzOpenCurrentFile( archive );
	if ( err != UNZ_OK ) {
		unzClose( archive );
		*buffer = NULL;
		return -1;
	}

	buf = Hunk_AllocateTempMemory( len + 1 );
	*buffer = buf;
	total = 0;

	while ( total < len ) {
		err = unzReadCurrentFile( archive, buf + total, len - total );
		if ( err < 0 ) {
			unzCloseCurrentFile( archive );
			unzClose( archive );
			Hunk_FreeTempMemory( buf );
			*buffer = NULL;
			return -1;
		}
		if ( err == 0 ) {
			break;
		}
		total += err;
	}

	if ( total == len && !FS_ZipPayloadMatches( archive, buf, len ) ) {
		total = -1;
	}
	err = unzCloseCurrentFile( archive );
	unzClose( archive );

	if ( total != len || err != UNZ_OK ) {
		Hunk_FreeTempMemory( buf );
		*buffer = NULL;
		return -1;
	}

	buf[ len ] = '\0';
	fs_loadCount++;
	fs_loadStack++;

	if ( fs_debug->integer ) {
		Com_Printf( "FS_ReadFile: %s (found as '%s' in '%s')\n",
			qpath, archiveEntry, archivePath );
	}

	return len;
}


/*
============
FS_ReadFile

Filename are relative to the quake search path
a null buffer will just return the file length without loading
============
*/
int FS_ReadFile( const char *qpath, void **buffer ) {
	fileHandle_t	h;
	byte*			buf;
	qboolean		isConfig;
	long			len;
	int				result;
#ifdef FNTECH3_PROFILE_H
	comProfileToken_t profReadFile;
	Com_ProfileBeginFast( &profReadFile, COM_PROF_CAT_FILESYSTEM, "fs.read_file",
		qpath ? COM_SkipPath( (char *)qpath ) : "", 0u, 0u, 0u, 0, COM_PROF_FLAG_BLOCKING_IO );
#endif

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_ReadFile" );
#endif

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( qpath == NULL || qpath[0] == '\0' ) {
		Com_Error( ERR_FATAL, "FS_ReadFile with empty name" );
	}

	buf = NULL;	// quiet compiler warning
	isConfig = qfalse;
	result = -1;

	// if this is a .cfg file and we are playing back a journal, read
	// it from the journal file
	if ( com_journalDataFile != FS_INVALID_HANDLE && strstr( qpath, ".cfg" ) ) {
		if ( com_journal->integer == 2 ) {
			int		r;

			Com_DPrintf( "Loading %s from journal file.\n", qpath );
			r = FS_Read( &len, sizeof( len ), com_journalDataFile );
			if ( r != sizeof( len ) ) {
				if (buffer != NULL) *buffer = NULL;
				result = -1;
				goto fs_readfile_done;
			}
			// if the file didn't exist when the journal was created
			if (!len) {
				if (buffer == NULL) {
					result = 1;			// hack for old journal files
					goto fs_readfile_done;
				}
				*buffer = NULL;
				result = -1;
				goto fs_readfile_done;
			}
			if ( len < 0 || len >= INT_MAX ) {
				if ( buffer ) *buffer = NULL;
				result = -1;
				goto fs_readfile_done;
			}
			if (buffer == NULL) {
				result = (int)len;
				goto fs_readfile_done;
			}

			buf = Hunk_AllocateTempMemory(len+1);
			*buffer = buf;

			r = FS_Read( buf, len, com_journalDataFile );
			if ( r != len ) {
				Com_Error( ERR_FATAL, "Read from journalDataFile failed" );
			}

			fs_loadCount++;
			fs_loadStack++;

			// guarantee that it will have a trailing 0 for string operations
			buf[len] = '\0';

			result = (int)len;
			goto fs_readfile_done;
		} else if ( com_journal->integer == 1 ) {
			isConfig = qtrue;
		}
	}

	// fnTech3 profile-scoped package assets are intentionally higher priority than
	// normal game data while staying limited to the fixed allowlist above.
	len = FS_ReadFileFromRootArchive( qpath, buffer );
	if ( len >= 0 ) {
		result = (int)len;
		goto fs_readfile_done;
	}

	// look for it in the filesystem or pack files
	len = FS_FOpenFileRead( qpath, &h, qfalse );
	// The temporary allocator takes int bytes; reserve room for the NUL.
	if ( h != FS_INVALID_HANDLE && ( len < 0 || len >= INT_MAX ) ) {
		FS_FCloseFile( h );
		h = FS_INVALID_HANDLE;
	}
	if ( h == FS_INVALID_HANDLE ) {
		if ( buffer ) {
			*buffer = NULL;
		}
		// if we are journaling and it is a config file, write a zero to the journal file
		if ( isConfig ) {
			Com_DPrintf( "Writing zero for %s to journal file.\n", qpath );
			len = 0;
			FS_Write( &len, sizeof( len ), com_journalDataFile );
			FS_Flush( com_journalDataFile );
		}
		result = -1;
		goto fs_readfile_done;
	}

	if ( !buffer ) {
		if ( isConfig ) {
			Com_DPrintf( "Writing len for %s to journal file.\n", qpath );
			FS_Write( &len, sizeof( len ), com_journalDataFile );
			FS_Flush( com_journalDataFile );
		}
		FS_FCloseFile( h );
		result = (int)len;
		goto fs_readfile_done;
	}

	buf = FS_AllocFileBuffer( len + 1, qpath );
	*buffer = buf;

	// Validate the complete payload before publishing it or updating load counts.
	{
		const int bytesRead = FS_Read( buf, len, h );
		const qboolean payloadValid = bytesRead == len &&
			( !fsh[h].zipFile || FS_ZipPayloadMatches( fsh[h].handleFiles.file.z, buf, len ) );
		FS_FCloseFile( h );
		if ( !payloadValid ) {
			FS_FreeFileBuffer( buf );
			*buffer = NULL;
			Com_Printf( S_COLOR_YELLOW "FS_ReadFile: incomplete or corrupt file %s\n", qpath );
			if ( isConfig ) {
				len = 0;
				FS_Write( &len, sizeof( len ), com_journalDataFile );
				FS_Flush( com_journalDataFile );
			}
			result = -1;
			goto fs_readfile_done;
		}
	}

	fs_loadCount++;
	fs_loadStack++;
	FS_MarkHeapFileCounted( buf );

	// guarantee that it will have a trailing 0 for string operations
	buf[ len ] = '\0';

	// if we are journaling and it is a config file, write it to the journal file
	if ( isConfig ) {
		Com_DPrintf( "Writing %s to journal file.\n", qpath );
		FS_Write( &len, sizeof( len ), com_journalDataFile );
		FS_Write( buf, len, com_journalDataFile );
		FS_Flush( com_journalDataFile );
	}
	result = (int)len;

fs_readfile_done:
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profReadFile, result >= 0 ? 1u : 0u,
		(uint64_t)( result > 0 && buffer != NULL ? result : 0 ), 0, 0,
		result >= 0 ? COM_PROF_OUTCOME_OK : COM_PROF_OUTCOME_SKIPPED );
#endif
	return result;
}


/*
============
FS_ReadProfileFile

Reads an entire engine-owned file from the active user-profile root using the
same temporary-memory ownership contract as FS_ReadFile.
============
*/
int FS_ReadProfileFile( const char *qpath, void **buffer ) {
	fileHandle_t handle;
	byte *data;
	int length;
	int bytesRead;

	length = FS_FOpenProfileFileRead( qpath, &handle );
	if ( handle == FS_INVALID_HANDLE || length < 0 || length >= INT_MAX ) {
		if ( handle != FS_INVALID_HANDLE ) {
			FS_FCloseFile( handle );
		}
		if ( buffer ) {
			*buffer = NULL;
		}
		return -1;
	}

	if ( !buffer ) {
		FS_FCloseFile( handle );
		return length;
	}

	data = Hunk_AllocateTempMemory( length + 1 );
	bytesRead = FS_Read( data, length, handle );
	FS_FCloseFile( handle );
	if ( bytesRead != length ) {
		Hunk_FreeTempMemory( data );
		*buffer = NULL;
		return -1;
	}

	data[ length ] = '\0';
	*buffer = data;
	fs_loadCount++;
	fs_loadStack++;
	return length;
}

/* Native modules retain normal mod/pak precedence. Retail SP's installation
 * root is a last-resort, read-only module location, never an asset searchpath.
 * Feed these bytes through VM's cache/pinning so pure restarts reuse the same
 * image even if the original installation changes after module startup.
 */
int FS_ReadNativeModuleFile( const char *filename, void **buffer, qboolean installationRoot ) {
	char path[MAX_OSPATH * 3 + 1];
	FILE *file;
	byte *data;
	long length;
	qboolean complete;

	if ( buffer ) *buffer = NULL;
	if ( !filename || !filename[0] ) return -1;
	if ( !installationRoot ) return FS_ReadFile( filename, buffer );
	if ( !fs_basepath || !Com_GameManagerResolveRootModule( Com_GameProfile(),
		fs_basepath->string, filename, ARCH_STRING, DLL_EXT, path, sizeof( path ) ) ) return -1;
	file = Sys_FOpen( path, "rb" );
	if ( !file ) return -1;
	if ( fseek( file, 0, SEEK_END ) || ( length = ftell( file ) ) <= 0
		|| length >= INT_MAX || fseek( file, 0, SEEK_SET ) ) {
		fclose( file );
		return -1;
	}
	if ( !buffer ) {
		fclose( file );
		return (int)length;
	}
	data = Hunk_AllocateTempMemory( (int)length + 1 );
	complete = fread( data, 1, (size_t)length, file ) == (size_t)length
		&& fgetc( file ) == EOF && !ferror( file );
	if ( fclose( file ) == EOF ) complete = qfalse;
	if ( !complete ) {
		Hunk_FreeTempMemory( data );
		return -1;
	}
	data[length] = '\0';
	*buffer = data;
	++fs_loadCount;
	++fs_loadStack;
	return (int)length;
}

/* Read only the first allowed pak, never a loose file or a lower-priority
 * replacement. Successful reads restore references cleared by a restart. */
static qboolean FS_MatchNativeModuleBytes( const char *filename, const void *bytes, int length, int *checksum ) {
	const searchpath_t *search;
	long fullHash;
	if ( !filename || !bytes || length <= 0 ||
		(size_t)length > UINTPTR_MAX - (uintptr_t)bytes ) return qfalse;
	fullHash = FS_HashFileName( filename, 0U );
	for ( search = fs_searchpaths; search; search = search->next ) {
		pack_t *pak = search->pack;
		fileInPack_t *entry;
		if ( !pak || pak->exclude || !FS_PakIsPure( pak ) ) continue;
		for ( entry = pak->hashTable[fullHash & ( pak->hashSize - 1 )]; entry; entry = entry->next ) {
			fileHandle_t file = FS_INVALID_HANDLE;
			int previousReferences, position = 0;
			qboolean matches;
			byte block[4096];
			if ( FS_FilenameCompare( filename, entry->name ) ) continue;
			if ( entry->size != (unsigned long)length ) return qfalse;
			previousReferences = pak->referenced;
			matches = FS_OpenFileInPak( &file, pak, entry, qtrue ) == length && file != FS_INVALID_HANDLE;
			while ( matches && position < length ) {
				const int count = length - position < (int)sizeof( block ) ? length - position : (int)sizeof( block );
				matches = FS_Read( block, count, file ) == count &&
					!memcmp( block, (const byte *)bytes + position, count );
				position += count;
			}
			if ( matches && fsh[file].zipFile )
				matches = FS_ZipPayloadMatches( fsh[file].handleFiles.file.z, (const byte *)bytes, length );
			if ( file != FS_INVALID_HANDLE ) FS_FCloseFile( file );
			if ( !matches ) pak->referenced = previousReferences;
			else if ( checksum ) *checksum = pak->pure_checksum;
			return matches;
		}
	}
	return qfalse;
}

qboolean FS_VerifyNativeModulePak( const char *filename, const void *bytes, int length ) {
	if ( !filename || ( Com_GameProfile()->pureProof != COM_PURE_PROOF_RTCW_NATIVE &&
		Com_GameProfile()->pureProof != COM_PURE_PROOF_WOLFET_NATIVE &&
		Com_GameProfile()->pureProof != COM_PURE_PROOF_JKA_NATIVE ) ||
		!FS_ModuleReferenceFlag( filename ) ) return qfalse;
	return FS_MatchNativeModuleBytes( filename, bytes, length, NULL );
}

#ifdef FNTECH3_QL_LINUX_CLIENT
qboolean FS_QLClientModulePak( const char *filename, const void *bytes, int length, int *checksum ) {
	if ( !Com_GameIsQuakeLive() || !filename ||
		( strcmp( filename, "fnql_cgame" ARCH_STRING DLL_EXT ) &&
		  strcmp( filename, "fnql_ui" ARCH_STRING DLL_EXT ) ) ) return qfalse;
	return FS_MatchNativeModuleBytes( filename, bytes, length, checksum );
}
#endif


/*
=============
FS_FreeFile
=============
*/
void FS_FreeFile( void *buffer ) {
	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !buffer ) {
		Com_Error( ERR_FATAL, "FS_FreeFile( NULL )" );
	}
	fs_loadStack--;

	FS_FreeFileBuffer( buffer );

	// if all of our temp files are free, clear all of our space
	if ( fs_loadStack == 0 ) {
		Hunk_ClearTempMemory();
	}
}

typedef struct fsTempStream_s {
	struct fsTempStream_s *prev;
	struct fsTempStream_s *next;
	FILE *file;
	int size;
	int cursor;
} fsTempStream_t;

static fsTempStream_t *fs_tempStreamHead;

static qboolean FS_SeekTempStream( FILE *file, int offset ) {
#if defined(_WIN32)
	return _fseeki64( file, (__int64)offset, SEEK_SET ) == 0 ? qtrue : qfalse;
#else
	return fseeko( file, (off_t)offset, SEEK_SET ) == 0 ? qtrue : qfalse;
#endif
}

static void FS_CloseAllTempStreams( void ) {
	fsTempStream_t *stream = fs_tempStreamHead;

	fs_tempStreamHead = NULL;
	while ( stream != NULL ) {
		fsTempStream_t *next = stream->next;
		if ( stream->file ) {
			fclose( stream->file );
		}
		free( stream );
		stream = next;
	}
}

/*
============
FS_OpenLargeFileStream

Streams files at or above minBytes into an auto-deleting temporary file so
large maps can be read lump-by-lump without a single contiguous allocation in
32-bit virtual address space. Returns NULL for smaller or missing files so
callers fall back to FS_ReadFile().
============
*/
void *FS_OpenLargeFileStream( const char *qpath, int minBytes, int *outSize, unsigned int *outBlockChecksum ) {
	fileHandle_t h = FS_INVALID_HANDLE;
	long len;
	FILE *tempFile;
	byte *chunkBuf;
	const int chunkCap = 256 * 1024;
	int total = 0;
	uLong crc = 0;
	qboolean zipFile;
	qboolean valid = qtrue;
	comBlockChecksumStream_t md4;
	fsTempStream_t *stream;

	if ( outSize ) {
		*outSize = -1;
	}
	if ( outBlockChecksum ) {
		*outBlockChecksum = 0;
	}
	if ( !fs_searchpaths || qpath == NULL || qpath[0] == '\0' || minBytes <= 0 ) {
		return NULL;
	}

	len = FS_FOpenFileRead( qpath, &h, qfalse );
	if ( h == FS_INVALID_HANDLE ) {
		return NULL;
	}
	if ( len < minBytes || len >= INT_MAX ) {
		FS_FCloseFile( h );
		return NULL;
	}

	tempFile = Sys_OpenTempFile();
	if ( !tempFile ) {
		FS_FCloseFile( h );
		return NULL;
	}

	chunkBuf = (byte *)malloc( (size_t)chunkCap );
	if ( !chunkBuf ) {
		fclose( tempFile );
		FS_FCloseFile( h );
		return NULL;
	}

	zipFile = fsh[h].zipFile;
	if ( zipFile ) {
		crc = crc32( 0L, Z_NULL, 0 );
	}
	if ( outBlockChecksum ) {
		Com_BlockChecksumBegin( &md4 );
	}

	while ( total < (int)len ) {
		int remaining = (int)len - total;
		int want = remaining < chunkCap ? remaining : chunkCap;
		int got = FS_Read( chunkBuf, want, h );
		if ( got <= 0 ) {
			valid = qfalse;
			break;
		}
		if ( fwrite( chunkBuf, 1, (size_t)got, tempFile ) != (size_t)got ) {
			valid = qfalse;
			break;
		}
		if ( zipFile ) {
			crc = crc32( crc, chunkBuf, (uInt)got );
		}
		if ( outBlockChecksum ) {
			Com_BlockChecksumUpdate( &md4, chunkBuf, got );
		}
		total += got;
	}

	free( chunkBuf );

	if ( valid && total != (int)len ) {
		valid = qfalse;
	}
	if ( valid && zipFile ) {
		unz_file_info info;
		if ( unzGetCurrentFileInfo( fsh[h].handleFiles.file.z, &info, NULL, 0, NULL, 0, NULL, 0 ) != UNZ_OK
			|| info.uncompressed_size != (unsigned long)len
			|| info.crc != crc ) {
			valid = qfalse;
		}
	}

	FS_FCloseFile( h );

	if ( !valid || fflush( tempFile ) != 0 || !FS_SeekTempStream( tempFile, 0 ) ) {
		fclose( tempFile );
		if ( !valid ) {
			Com_Printf( S_COLOR_YELLOW "FS_OpenLargeFileStream: incomplete or corrupt file %s\n", qpath );
		}
		return NULL;
	}

	stream = (fsTempStream_t *)malloc( sizeof( *stream ) );
	if ( !stream ) {
		fclose( tempFile );
		return NULL;
	}
	stream->prev = NULL;
	stream->next = fs_tempStreamHead;
	stream->file = tempFile;
	stream->size = (int)len;
	stream->cursor = 0;
	if ( fs_tempStreamHead ) {
		fs_tempStreamHead->prev = stream;
	}
	fs_tempStreamHead = stream;

	fs_loadCount++;
	if ( outSize ) {
		*outSize = (int)len;
	}
	if ( outBlockChecksum ) {
		*outBlockChecksum = Com_BlockChecksumEnd( &md4 );
	}
	return stream;
}

qboolean FS_ReadTempStreamAt( void *handle, int offset, void *dst, int length ) {
	fsTempStream_t *stream = (fsTempStream_t *)handle;

	if ( !stream || !stream->file || offset < 0 || length < 0 ) {
		return qfalse;
	}
	if ( offset > stream->size || length > stream->size - offset ) {
		return qfalse;
	}
	if ( length == 0 ) {
		return qtrue;
	}
	if ( !dst ) {
		return qfalse;
	}
#ifdef FNTECH3_PROFILE_H
	comProfileToken_t profStream;
	Com_ProfileBeginFast( &profStream, COM_PROF_CAT_FILESYSTEM, "fs.read_temp_stream", NULL,
		0u, 0u, 0u, 0, COM_PROF_FLAG_BLOCKING_IO );
#endif
	if ( stream->cursor != offset ) {
		if ( !FS_SeekTempStream( stream->file, offset ) ) {
			stream->cursor = -1;
#ifdef FNTECH3_PROFILE_H
			Com_ProfileEndFast( &profStream, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
			return qfalse;
		}
		stream->cursor = offset;
	}
	if ( fread( dst, 1, (size_t)length, stream->file ) != (size_t)length ) {
		stream->cursor = -1;
#ifdef FNTECH3_PROFILE_H
		Com_ProfileEndFast( &profStream, 0u, 0u, 0, 0, COM_PROF_OUTCOME_ERROR );
#endif
		return qfalse;
	}
	stream->cursor = offset + length;
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profStream, 1u, (uint64_t)length, 0, 0, COM_PROF_OUTCOME_OK );
#endif
	return qtrue;
}

void FS_CloseTempStream( void *handle ) {
	fsTempStream_t *stream = (fsTempStream_t *)handle;

	if ( !stream ) {
		return;
	}
	if ( stream->prev ) {
		stream->prev->next = stream->next;
	} else if ( fs_tempStreamHead == stream ) {
		fs_tempStreamHead = stream->next;
	}
	if ( stream->next ) {
		stream->next->prev = stream->prev;
	}
	if ( stream->file ) {
		fclose( stream->file );
	}
	free( stream );
}


/* Resolve a native module's writable qpath without opening/truncating its file.
 * Bound both intermediate FS_BuildOSPath buffers before it can truncate. */
qboolean FS_NativeWritePath( const char *qpath, char *destination, size_t capacity ) {
	const char *path;
	size_t baseLength, gameLength, qpathLength, suffixLength;
	if ( !fs_searchpaths || !destination || !capacity || !FS_WriteQpathIsValid( qpath ) ) return qfalse;
	baseLength = strlen( fs_homepath->string );
	gameLength = strlen( fs_gamedir );
	qpathLength = strlen( qpath );
	if ( baseLength >= MAX_OSPATH || gameLength >= MAX_OSPATH || qpathLength >= MAX_OSPATH * 2 ) return qfalse;
	suffixLength = gameLength + qpathLength + 2;
	if ( suffixLength > MAX_OSPATH * 2 || baseLength + suffixLength >= capacity ) return qfalse;
	path = FS_BuildOSPath( fs_homepath->string, fs_gamedir, qpath );
	if ( strlen( path ) >= capacity ) return qfalse;
	FS_CheckFilenameIsNotAllowed( path, __func__, qfalse );
	if ( FS_CreatePath( path ) ) return qfalse;
	memcpy( destination, path, strlen( path ) + 1 );
	return qtrue;
}

/* Write a complete file relative to the active game directory. */
void FS_WriteFile( const char *qpath, const void *buffer, int size ) {
	fileHandle_t f;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_WriteFile" );
#endif

	if ( !qpath || !buffer ) {
		Com_Error( ERR_FATAL, "FS_WriteFile: NULL parameter" );
	}

	f = FS_FOpenFileWrite( qpath );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( "Failed to open %s\n", qpath );
		return;
	}

	FS_Write( buffer, size, f );

	FS_FCloseFile( f );
}



/*
==========================================================================

ZIP FILE LOADING

==========================================================================
*/
static int FS_PakHashSize( const int filecount )
{
	int hashSize;

	for ( hashSize = 2; hashSize < MAX_FILEHASH_SIZE; hashSize <<= 1 ) {
		if ( hashSize >= filecount ) {
			break;
		}
	}

	return hashSize;
}


/*
============
FS_InstallationArchive

Whether an archive lies directly in the base game's folder under fs_basepath:
one of the installation's own, not a download or a mod under the home path.
============
*/
static qboolean FS_InstallationArchive( const char *archive )
{
	const comGameProfile_t *profile = Com_GameProfile();
	const char *folder;
	size_t length;

	if ( !archive || !fs_basepath || !fs_basepath->string[0] || !profile || !profile->baseGame
		|| !profile->baseGame[0] ) {
		return qfalse;
	}
	folder = FS_BuildOSPath( fs_basepath->string, profile->baseGame, NULL );
	length = strlen( folder );
	if ( Q_stricmpn( archive, folder, (int)length ) || ( archive[length] != '/' && archive[length] != '\\' ) ) {
		return qfalse;
	}
	return strchr( archive + length + 1, '/' ) || strchr( archive + length + 1, '\\' ) ? qfalse : qtrue;
}


/*
============
FS_BannedPakFile

Check if file should NOT be added to hash search table. Medal of Honor's
autoexec.cfg is the game's own, in its Pak0.pk3: it binds the keys it wants
bound, sets the startup intro's cvars and runs custom.cfg, the player's own
settings. Retail reads it from any pak; here only from the installation's.
============
*/
static qboolean FS_BannedPakFile( const char *archive, const char *filename )
{
	if ( !Com_GameManagerIsConfigFile( filename ) ) {
		return qfalse;
	}
	if ( Com_GameIsMOHAA() && !Q_stricmp( filename, "autoexec.cfg" ) && FS_InstallationArchive( archive ) ) {
		return qfalse;
	}
	return qtrue;
}


/*
=================
FS_ConvertFilename

lower case and replace '\\' ':' with '/'
=================
*/
static void FS_ConvertFilename( char *name )
{
	int c;
	while ( (c = *name) != '\0' ) {
		if ( c <= 'Z' && c >= 'A' ) {
			*name = c - 'A' + 'a';
		} else if ( c == '\\' || c == ':' ) {
			*name = '/';
		}
		name++;
	}
}


static qboolean FS_IsQuakeLiveEncryptedZipFile( const char *zipfile )
{
	FILE *f;
	byte head[ 4 ];
	int i;

	if ( FS_QUAKELIVE_PK3_XOR_LEN < 4 ) {
		return qfalse;
	}

	f = Sys_FOpen( zipfile, "rb" );
	if ( f == NULL ) {
		return qfalse;
	}

	if ( fread( head, sizeof( head ), 1, f ) != 1 ) {
		fclose( f );
		return qfalse;
	}

	fclose( f );

	for ( i = 0; i < 4; i++ ) {
		head[ i ] ^= (byte)fs_quakeLivePk3Xor[ i ];
	}

	if ( head[ 0 ] != 'P' || head[ 1 ] != 'K' ) {
		return qfalse;
	}

	if ( ( head[ 2 ] == 0x03 && head[ 3 ] == 0x04 ) ||
		( head[ 2 ] == 0x05 && head[ 3 ] == 0x06 ) ||
		( head[ 2 ] == 0x07 && head[ 3 ] == 0x08 ) ) {
		return qtrue;
	}

	return qfalse;
}


static char *FS_CreateQuakeLiveDecryptedZipFile( const char *zipfile )
{
	static const int bufferSize = 1 << 16;
	FILE *in;
	FILE *out;
	byte buffer[ 1 << 16 ];
	const char *basePath;
	char tempName[ MAX_OSPATH ];
	char *outPath;
	size_t readLen;
	unsigned int keyPos;
	int i;

	basePath = ( fs_homepath && fs_homepath->string[ 0 ] ) ? fs_homepath->string : Sys_Pwd();
	if ( basePath == NULL || basePath[ 0 ] == '\0' ) {
		return NULL;
	}

	Com_sprintf( tempName, sizeof( tempName ), "quakelive-pk3/%08lx_%u.pk3",
		FS_HashFileName( zipfile, 0U ), fs_quakeLivePk3TempCounter++ );

	outPath = Z_TagMalloc( MAX_OSPATH * 3 + 1, TAG_GENERAL );
	Q_strncpyz( outPath, FS_BuildOSPath( basePath, ".tmp", tempName ), MAX_OSPATH * 3 + 1 );

	if ( FS_CreatePath( outPath ) ) {
		Z_Free( outPath );
		return NULL;
	}

	in = Sys_FOpen( zipfile, "rb" );
	if ( in == NULL ) {
		Z_Free( outPath );
		return NULL;
	}

	out = Sys_FOpen( outPath, "wb" );
	if ( out == NULL ) {
		fclose( in );
		Z_Free( outPath );
		return NULL;
	}

	// The key position is kept reduced: a running int byte count goes
	// negative past 2 GiB and would index in front of the key table.
	keyPos = 0;
	while ( ( readLen = fread( buffer, 1, bufferSize, in ) ) > 0 ) {
		for ( i = 0; i < (int)readLen; i++ ) {
			buffer[ i ] ^= (byte)fs_quakeLivePk3Xor[ ( keyPos + (unsigned int)i ) % FS_QUAKELIVE_PK3_XOR_LEN ];
		}

		if ( fwrite( buffer, 1, readLen, out ) != readLen ) {
			fclose( out );
			fclose( in );
			Sys_Remove( outPath );
			Z_Free( outPath );
			return NULL;
		}

		keyPos = ( keyPos + (unsigned int)readLen ) % FS_QUAKELIVE_PK3_XOR_LEN;
	}

	fclose( out );

	if ( ferror( in ) ) {
		fclose( in );
		Sys_Remove( outPath );
		Z_Free( outPath );
		return NULL;
	}

	fclose( in );
	return outPath;
}


#ifdef USE_PK3_CACHE

#define PK3_HASH_SIZE 512

static void FS_FreePak( pack_t *pak );

static pack_t *pakHashTable[ PK3_HASH_SIZE ];

#ifdef USE_PK3_CACHE_FILE

#define CACHE_FILE_NAME "pk3cache.dat"

#define CACHE_SYNC_CONDITION ( fs_paksReaded + fs_paksSkipped + fs_paksReleased >= 8 )

static int fs_paksCached;	// readed from cache file
static int fs_paksSkipped;	// outdated/non-existent cache file pk3 entries

static int fs_paksReaded;	// actually readed from the disk
static int fs_paksReleased;	// unreferenced paks since last FS restart

static qboolean fs_cacheLoaded = qfalse;
static qboolean fs_cacheSynced = qtrue;

#pragma pack( push, 1 )

// platform-specific 4-byte signature:
// 0: [version] anything following depends from it
// 1: [endianess] 0 - LSB, 1 - MSB
// 2: [path separation] '/' or '\\'
// 3: [size of file offset and file time]
// non-matching header will cause whole file being ignored
static const byte cache_header[ 4 ] = {
	0, //version
#ifdef Q3_LITTLE_ENDIAN
	0x0,
#else
	0x1,
#endif
	PATH_SEP,
	( ( sizeof( fileOffset_t ) - 1 ) << 4 ) | ( sizeof( fileTime_t ) - 1 )
};

typedef struct pk3cacheHeader_s {
	int pakNameLen;		// full path
	int namesLen;
	int numFiles;
	int numHeaderLongs; // including first uninitialized
	int contentLen;
	fileTime_t ctime;	// creation/status change time
	fileTime_t mtime;	// modification time
	fileOffset_t size;	// zip file size
} pk3cacheHeader_t;

typedef struct pk3cacheFileItem_s {
	unsigned long name; // offset in namebuffer
	unsigned long size;
	unsigned long pos;	// info position in pk3 file
} pk3cacheFileItem_t;

#pragma pack( pop )

#endif // USE_PK3_CACHE_FILE


static int FS_HashPK3( const char *name )
{
	unsigned int c, hash = 0;
	while ( (c = *name++) != '\0' )
	{
		hash = hash * 101 + c;
	}
	hash = hash ^ (hash >> 16);
	return hash & (PK3_HASH_SIZE-1);
}


static pack_t *FS_FindInCache( const char *zipfile )
{
	pack_t *pack;
	unsigned int hash;

	hash = FS_HashPK3( zipfile );
	pack = pakHashTable[ hash ];
	while ( pack )
	{
		if ( !strcmp( zipfile, pack->pakFilename ) )
		{
			return pack;
		}
		pack = pack->next;
	}

	return NULL;
}


static void FS_AddToCache( pack_t *pack )
{
	pack->namehash = FS_HashPK3( pack->pakFilename );
	pack->next = pakHashTable[ pack->namehash ];
	pack->prev = NULL;
	if ( pakHashTable[ pack->namehash ] )
		pakHashTable[ pack->namehash ]->prev = pack;
	pakHashTable[ pack->namehash ] = pack;
}


static void FS_RemoveFromCache( pack_t *pack )
{
	if ( !pack->next && !pack->prev && pakHashTable[ pack->namehash ] != pack )
	{
		Com_Error( ERR_FATAL, "Invalid pak link" );
	} 

	if ( pack->prev != NULL )
		pack->prev->next = pack->next;
	else
		pakHashTable[ pack->namehash ] = pack->next;

	if ( pack->next != NULL )
		pack->next->prev = pack->prev;
}


static pack_t *FS_LoadCachedPK3( const char *zipfile )
{
	fileOffset_t size;
	fileTime_t mtime;
	fileTime_t ctime;
	pack_t *pak;

	pak = FS_FindInCache( zipfile );
	if ( pak == NULL )
		return NULL;
	
	if ( !Sys_GetFileStats( zipfile, &size, &mtime, &ctime ) )
	{
		FS_RemoveFromCache( pak );
		FS_FreePak( pak );
		return NULL;
	}

	if ( pak->size != size || pak->mtime != mtime || pak->ctime != ctime )
	{
		// release outdated information
		FS_RemoveFromCache( pak );
		FS_FreePak( pak );
		return NULL;
	}

	// A pack loaded from an XOR-encrypted pk3 reads from a decrypted
	// temporary copy.  Keep that path: pointing readFilename back at the
	// encrypted original would make every later open fail, and FS_FreePak
	// would no longer find the temporary file to remove.
	if ( pak->readFilename == NULL ) {
		pak->readFilename = pak->pakFilename;
	}
	return pak;
}


static void FS_InsertPK3ToCache( pack_t *pak )
{
	if ( Sys_GetFileStats( pak->pakFilename, &pak->size, &pak->mtime, &pak->ctime ) )
	{
		FS_AddToCache( pak );
		pak->touched = qtrue;
	}
}


static void FS_ResetCacheReferences( void )
{
	pack_t *pak;
	int i;
	for ( i = 0; i < ARRAY_LEN( pakHashTable ); i++ )
	{
		pak = pakHashTable[ i ];
		while ( pak )
		{
			pak->touched = qfalse;
			pak->referenced = 0;
			pak = pak->next;
		}
	}
}


static void FS_FreeUnusedCache( void )
{
	pack_t *next, *pak;
	int i;

	for ( i = 0; i < ARRAY_LEN( pakHashTable ); i++ )
	{
		pak = pakHashTable[ i ];
		while ( pak ) 
		{
			next = pak->next;
			if ( !pak->touched )
			{
				FS_RemoveFromCache( pak );
				FS_FreePak( pak );
#ifdef USE_PK3_CACHE_FILE
				fs_paksReleased++;
#endif
			}
			pak = next;
		}
	}
}

#ifdef USE_PK3_CACHE_FILE

static void FS_WriteCacheHeader( FILE *f )
{
	fwrite( cache_header, sizeof( cache_header ), 1, f );
}


static qboolean FS_ValidateCacheHeader( FILE *f )
{
	byte buf[ sizeof(cache_header) ];

	if ( fread( buf, sizeof( buf ), 1, f ) != 1 )
		return qfalse;

	if ( memcmp( buf, cache_header, sizeof( buf ) ) != 0 )
		return qfalse;

	return qtrue;
}


static qboolean FS_SavePackToFile( const pack_t *pak, FILE *f )
{
	const char *namePtr;
	const char *pakName;
	int i, pakNameLen;
	pk3cacheHeader_t pk;
	pk3cacheFileItem_t it;
	int namesLen, contentLen;
	
	namePtr = (char*)(pak->buildBuffer + pak->numfiles);

	pakName = pak->pakFilename;
	pakNameLen = (int) strlen( pakName ) + 1;
	pakNameLen = PAD( pakNameLen, sizeof( int ) );

	namesLen = pakName - namePtr;

	// file content length
	contentLen = 0;
#if 0
	for ( i = 0; i < pak->numfiles; i++ )
	{
		if ( pak->buildBuffer[ i ].data && pak->buildBuffer[ i ].size ) 
		{
			contentLen += sizeof( int ) + PAD( pak->buildBuffer[ i ].size, sizeof( int ) );
		}
	}
#endif

	// pak filename length
	pk.pakNameLen = pakNameLen;
	// filenames length
	pk.namesLen = namesLen;
	// number of files
	pk.numFiles = pak->numfiles;
	// number of checksums
	pk.numHeaderLongs = pak->numHeaderLongs;
	// content of some files
	pk.contentLen = contentLen;
	// creation/status change time
	pk.ctime = pak->ctime;
	// modification time
	pk.mtime = pak->mtime;
	// pak file size
	pk.size = pak->size;

	// dump header
	fwrite( &pk, sizeof( pk ), 1, f );

	// pak filename
	fwrite( pakName, pakNameLen, 1, f );

	// filenames
	fwrite( namePtr, namesLen, 1, f );

	// file entries
	for ( i = 0; i < pak->numfiles; i++ )
	{
		it.name = (unsigned long)(pak->buildBuffer[i].name - namePtr);
		it.size = pak->buildBuffer[i].size;
		it.pos = pak->buildBuffer[i].pos;
		fwrite( &it, sizeof( it ), 1, f );
	}

	// pure checksums, excluding first uninitialized
	fwrite( pak->headerLongs + 1, (pak->numHeaderLongs - 1) * sizeof( pak->headerLongs[0] ), 1, f );

#if 0
	if ( contentLen )
	{
		const fileInPack_t *currFile = pak->buildBuffer;
		for ( i = 0; i < pak->numfiles; i++, currFile++ )
		{
			if ( currFile->data && currFile->size ) {
				// file index
				fwrite( &i, sizeof( i ), 1, f );
				// file data
				fwrite( currFile->data, PAD( currFile->size, sizeof( int ) ), 1, f );
			}
		}
	}
#endif

	return qtrue;
}


static qboolean FS_LoadPakFromFile( FILE *f )
{
	fileTime_t ctime, mtime;
	fileOffset_t fsize;
	fileInPack_t *curFile;
	char pakName[ PAD( MAX_OSPATH*3+1, sizeof( int ) ) ];
	char pakBase[ PAD( MAX_OSPATH, sizeof( int ) ) ], *basename;
	char *filename_inzip;
	pk3cacheHeader_t pk;
	pk3cacheFileItem_t it;
	pack_t *pack;
	char *namePtr;
	int size, i;
	int pakBaseLen;
	int hashSize;
	long hash;

	if ( fread( &pk, sizeof( pk ), 1, f ) != 1 )
		return qfalse; // probably EOF

	// validate header data

	if ( pk.pakNameLen > sizeof( pakName ) || pk.pakNameLen & 3 || pk.pakNameLen == 0 )
	{
		//Com_Printf( "bad pakNameLen: %08X\n", pk.pakNameLen );
		return qfalse;
	}

	if ( pk.namesLen & 3 || pk.namesLen < pk.numFiles )
	{
		//Com_Printf( "bad namesLen: %i\n", pk.namesLen );
		return qfalse;
	}

	if ( pk.numHeaderLongs == 0 || pk.numHeaderLongs > pk.numFiles + 1 )
	{
		//Com_Printf( "bad numHeaderLongs: %i\n", pk.numHeaderLongs );
		return qfalse;
	}

	if ( pk.contentLen & 3 || pk.contentLen < 0 )
	{
		//Com_Printf( "bad contentLen: %i\n", pk.contentLen );
		return qfalse;
	}

	// load filename
	if ( fread( pakName, pk.pakNameLen, 1, f ) != 1 )
	{
		//Com_Printf( "error reading pakname\n" );
		return qfalse;
	}

	// pakName must be zero-terminated
	if ( pakName[ pk.pakNameLen - 1 ] != '\0' )
	{
		//Com_Printf( "pakname is not zero-terminated!\n" );
		return qfalse;
	}

	if ( !Sys_GetFileStats( pakName, &fsize, &mtime, &ctime ) || fsize != pk.size || mtime != pk.mtime || ctime != pk.ctime )
	{
		const int seek_len = pk.namesLen + pk.numFiles * sizeof( it ) + (pk.numHeaderLongs-1) * sizeof( pack->headerLongs[0] ) + pk.contentLen;
		if ( fseek( f, seek_len, SEEK_CUR ) != 0 )
		{
			return qfalse;
		}
		else
		{
			fs_paksSkipped++;
			return qtrue; // just outdated info, we can continue
		}
	}

	// extract basename from zip path
	basename = strrchr( pakName, PATH_SEP );
	if ( basename == NULL )
		basename = pakName;
	else
		basename++;

	Q_strncpyz( pakBase, basename, sizeof( pakBase ) );
	FS_StripExt( pakBase, ".pk3" );
	pakBaseLen = (int) strlen( pakBase ) + 1;
	pakBaseLen = PAD( pakBaseLen, sizeof( int ) );

	hashSize = FS_PakHashSize( pk.numFiles );

	size = sizeof( *pack ) + pk.namesLen + pk.numFiles * sizeof( pack->buildBuffer[0] );
	size += hashSize * sizeof( pack->hashTable[0] );
	size += pk.pakNameLen;
	size += pakBaseLen;
	size += pk.numHeaderLongs * sizeof( pack->headerLongs[0] );

	pack = Z_TagMalloc( size, TAG_PACK );
	Com_Memset( pack, 0, size );

	pack->mtime = pk.mtime;
	pack->ctime = pk.ctime;
	pack->size = pk.size;

//	pack->handle = uf;
	pack->numfiles = pk.numFiles;
	pack->numHeaderLongs = pk.numHeaderLongs;

	// setup memory layout
	pack->hashSize = hashSize;
	pack->hashTable = (fileInPack_t **)( pack + 1 );

	pack->buildBuffer = (fileInPack_t*)( pack->hashTable + pack->hashSize );

	namePtr = (char*)( pack->buildBuffer + pack->numfiles );

	pack->pakFilename = (char*)( namePtr + pk.namesLen );
	pack->pakBasename = (char*)( pack->pakFilename + pk.pakNameLen );
	pack->headerLongs = (int*)( pack->pakBasename + pakBaseLen );

	strcpy( pack->pakFilename, pakName );
	strcpy( pack->pakBasename, pakBase );

	if ( fread( namePtr, pk.namesLen, 1, f ) != 1 )
	{
		//Com_Printf( "error reading pak filenames\n" );
		goto __error;
	}

	// filenames buffer must be zero-terminated
	if ( namePtr[ pk.namesLen - 1 ] != '\0' )
	{
		//Com_Printf( "not zero terminated filenames\n" );
		goto __error;
	}

	curFile = pack->buildBuffer;
	for ( i = 0; i < pk.numFiles; i++ )
	{
		if ( fread( &it, sizeof( it ), 1, f ) != 1 )
		{
			//Com_Printf( "error reading file item[%i]\n", i );
			goto __error;
		}
		if ( it.name >= pk.namesLen )
		{
			//Com_Printf( "bad name offset: %i (expecting less than %i)\n", it.name, pk.namesLen );
			goto __error;
		}

		filename_inzip = namePtr + it.name;
		FS_ConvertFilename( filename_inzip );
		if ( !FS_BannedPakFile( pakName, filename_inzip ) ) {
			// store the file position in the zip
			curFile->name = filename_inzip;
			curFile->size = it.size;
			curFile->pos = it.pos;

			// update hash table
			hash = FS_HashFileName( filename_inzip, pack->hashSize );
			curFile->next = pack->hashTable[ hash ];
			pack->hashTable[ hash ] = curFile;
			curFile++;
		} else {
			pack->numfiles--;
		}
	}

	if ( fread( pack->headerLongs + 1, ( pack->numHeaderLongs - 1 ) * sizeof( pack->headerLongs[0] ), 1, f ) != 1 )
	{
		//Com_Printf( "error reading headerLongs\n" );
		goto __error;
	}

	pack->checksumFeed = fs_checksumFeed;
	pack->headerLongs[ 0 ] = LittleLong( fs_checksumFeed );

	pack->checksum = Com_BlockChecksum( pack->headerLongs + 1, sizeof( pack->headerLongs[0] ) * ( pack->numHeaderLongs - 1 ) );
	pack->checksum = LittleLong( pack->checksum );

	pack->pure_checksum = Com_BlockChecksum( pack->headerLongs, sizeof( pack->headerLongs[0] ) * pack->numHeaderLongs );
	pack->pure_checksum = LittleLong( pack->pure_checksum );

	// seek through unused content
	if ( pk.contentLen > 0 )
	{
		if ( fseek( f, pk.contentLen, SEEK_CUR ) != 0 )
			goto __error;
	}
	else if ( pk.contentLen < 0 )
	{
		goto __error;
	}

	fs_paksCached++;

	FS_InsertPK3ToCache( pack );

	return qtrue;

__error:
	FS_FreePak( pack );
	return qfalse;
}


/*
============
FS_SaveCache

Called at the end of FS_Startup() after releasing unused paks
============
*/
static qboolean FS_SaveCache( void )
{
	const char *filename = CACHE_FILE_NAME;
	const char *ospath;
	const searchpath_t *sp;
	FILE *f;

	if ( !fs_searchpaths )
		return qfalse;

	if ( !fs_cacheLoaded )
	{
		Com_DPrintf( "synced FS cache on startup\n" );
		fs_cacheSynced = qfalse;
		fs_cacheLoaded = qtrue;
	}
	else if ( CACHE_SYNC_CONDITION )
	{
		Com_DPrintf( "synced FS cache on readed=%i, released=%i, skipped=%i\n",
			fs_paksReaded, fs_paksReleased, fs_paksSkipped );
		fs_cacheSynced = qfalse;
	}

	if ( fs_cacheSynced )
		return qtrue;

	sp = fs_searchpaths;

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );

	f = Sys_FOpen( ospath, "wb" );
	if ( f == NULL )
		return qfalse;

	FS_WriteCacheHeader( f );

	while ( sp != NULL )
	{
		if ( sp->pack && !sp->pack->quakeliveEncrypted )
		{
			FS_SavePackToFile( sp->pack, f );
		}
		sp = sp->next;
	}

	fclose( f );

	fs_paksReleased = 0;
	fs_paksSkipped = 0;
	fs_paksReaded = 0;

	fs_cacheSynced = qtrue;

	return qtrue;
}


/*
============
FS_LoadCache

Called at FS_Startup() before loading any pk3 file
============
*/
static void FS_LoadCache( void )
{
	const char *filename = CACHE_FILE_NAME;
	const char *ospath;
	FILE *f;

	fs_paksReaded = 0;
	fs_paksReleased = 0;

	if ( fs_cacheLoaded )
		return;

	fs_paksCached = 0;
	fs_paksSkipped = 0;

	ospath = FS_BuildOSPath( fs_homepath->string, filename, NULL );

	f = Sys_FOpen( ospath, "rb" );
	if ( f == NULL )
		return;

	if ( !FS_ValidateCacheHeader( f ) )
	{
		fclose( f );
		return;
	}

	while ( FS_LoadPakFromFile( f ) )
		;

	fclose( f );

	fs_cacheLoaded = qtrue;

	Com_Printf( "...found %i cached paks\n", fs_paksCached );
}

#endif // USE_PK3_CACHE_FILE

#endif // USE_PK3_CACHE


/*
=================
FS_LoadZipFile

Creates a new pak_t in the search chain for the contents
of a zip file.
=================
*/
static pack_t *FS_LoadZipFile( const char *zipfile )
{
	fileInPack_t	*curFile;
	pack_t			*pack;
	unzFile			uf;
	int				err;
	unz_global_info gi;
	char			filename_inzip[MAX_ZPATH];
	unz_file_info	file_info;
	unsigned int	i, namelen, hashSize, size;
	long			hash;
	int				fs_numHeaderLongs;
	int				*fs_headerLongs;
	int				filecount;
	char			*namePtr;
	const char		*basename;
	int				fileNameLen;
	int				baseNameLen;
	char			*readFilename;
	qboolean		encrypted;

	readFilename = NULL;
	encrypted = FS_IsQuakeLiveEncryptedZipFile( zipfile );

#ifdef USE_PK3_CACHE
	pack = FS_LoadCachedPK3( zipfile );
	if ( pack )
	{
		// update pure checksum
		if ( pack->checksumFeed != fs_checksumFeed )
		{
			pack->headerLongs[ 0 ] = LittleLong( fs_checksumFeed );
			pack->pure_checksum = Com_BlockChecksum( pack->headerLongs, sizeof( pack->headerLongs[0] ) * pack->numHeaderLongs );
			pack->pure_checksum = LittleLong( pack->pure_checksum );
			pack->checksumFeed = fs_checksumFeed;
		}

		// a pack restored from the cache file has no decrypted copy yet
		if ( encrypted && pack->readFilename == pack->pakFilename ) {
			readFilename = FS_CreateQuakeLiveDecryptedZipFile( zipfile );
			if ( readFilename == NULL ) {
				FS_RemoveFromCache( pack );
				FS_FreePak( pack );
				return NULL;
			}
			pack->readFilename = readFilename;
		}

		pack->touched = qtrue;
		return pack; // loaded from cache
	}
#endif

	// extract basename from zip path
	basename = strrchr( zipfile, PATH_SEP );
	if ( basename == NULL ) {
		basename = zipfile;
	} else {
		basename++;
	}

	fileNameLen = (int) strlen( zipfile ) + 1;
	baseNameLen = (int) strlen( basename ) + 1;

	if ( encrypted ) {
		readFilename = FS_CreateQuakeLiveDecryptedZipFile( zipfile );
		if ( readFilename == NULL ) {
			return NULL;
		}
		uf = unzOpen( readFilename );
	} else {
		uf = unzOpen( zipfile );
	}
	if ( uf == NULL ) {
		if ( readFilename != NULL ) {
			Sys_Remove( readFilename );
			Z_Free( readFilename );
		}
		return NULL;
	}
	err = unzGetGlobalInfo( uf, &gi );

	if ( err != UNZ_OK ) {
		if ( uf != NULL ) {
			unzClose( uf );
		}
		if ( readFilename != NULL ) {
			Sys_Remove( readFilename );
			Z_Free( readFilename );
		}
		return NULL;
	}

	namelen = 0;
	filecount = 0;
	unzGoToFirstFile( uf );
	for (i = 0; i < gi.number_entry; i++)
	{
		err = unzGetCurrentFileInfo(uf, &file_info, filename_inzip, sizeof(filename_inzip), NULL, 0, NULL, 0);
		filename_inzip[sizeof(filename_inzip)-1] = '\0';
		if (err != UNZ_OK) {
			break;
		}
		if ( file_info.compression_method != 0 && file_info.compression_method != 8 /*Z_DEFLATED*/ ) {
			Com_Printf( S_COLOR_YELLOW "%s|%s: unsupported compression method %i\n", basename, filename_inzip, (int)file_info.compression_method );
			unzGoToNextFile( uf );
			continue;
		} 
		namelen += strlen( filename_inzip ) + 1;
		unzGoToNextFile( uf );
		filecount++;
	}

	if ( filecount == 0 ) {
		unzClose( uf );
		if ( readFilename != NULL ) {
			Sys_Remove( readFilename );
			Z_Free( readFilename );
		}
		return NULL;
	}

	// get the hash table size from the number of files in the zip
	// because lots of custom pk3 files have less than 32 or 64 files
	hashSize = FS_PakHashSize( filecount );

	namelen = PAD( namelen, sizeof( int ) );
	size = sizeof( *pack ) + hashSize * sizeof( pack->hashTable[0] ) + filecount * sizeof( pack->buildBuffer[0] ) + namelen;
	size += PAD( fileNameLen, sizeof( int ) );
	size += PAD( baseNameLen, sizeof( int ) );
#ifdef USE_PK3_CACHE
	size += ( filecount + 1 ) * sizeof( fs_headerLongs[0] );
#endif
	pack = Z_TagMalloc( size, TAG_PACK );
	Com_Memset( pack, 0, size );

	pack->handle = uf;
	pack->format = PACK_FORMAT_PK3;
	pack->numfiles = filecount;
	pack->quakeliveEncrypted = encrypted;
	pack->hashSize = hashSize;
	pack->hashTable = (fileInPack_t **)( pack + 1 );

	pack->buildBuffer = (fileInPack_t*)( pack->hashTable + pack->hashSize );
	namePtr = (char*)( pack->buildBuffer + filecount );

	pack->pakFilename = (char*)( namePtr + namelen );
	pack->pakBasename = (char*)( pack->pakFilename + PAD( fileNameLen, sizeof( int ) ) );
	pack->readFilename = readFilename ? readFilename : pack->pakFilename;

#ifdef USE_PK3_CACHE
	fs_headerLongs = (int*)( pack->pakBasename + PAD( baseNameLen, sizeof( int ) ) );
#else
	fs_headerLongs = Z_Malloc( ( filecount + 1 ) * sizeof( fs_headerLongs[0] ) );
#endif

	fs_numHeaderLongs = 0;
	fs_headerLongs[ fs_numHeaderLongs++ ] = LittleLong( fs_checksumFeed );

	Com_Memcpy( pack->pakFilename, zipfile, fileNameLen );
	Com_Memcpy( pack->pakBasename, basename, baseNameLen );

	// strip .pk3 if needed
	FS_StripExt( pack->pakBasename, ".pk3" );

	unzGoToFirstFile( uf );
	curFile = pack->buildBuffer;
	for ( i = 0; i < gi.number_entry; i++ )
	{
		err = unzGetCurrentFileInfo( uf, &file_info, filename_inzip, sizeof(filename_inzip), NULL, 0, NULL, 0 );
		filename_inzip[sizeof(filename_inzip)-1] = '\0';
		if (err != UNZ_OK) {
			break;
		}
		if ( file_info.compression_method != 0 && file_info.compression_method != 8 /*Z_DEFLATED*/ ) {
			unzGoToNextFile( uf );
			continue;
		} 
		if ( file_info.uncompressed_size > 0 ) {
			fs_headerLongs[fs_numHeaderLongs++] = LittleLong( file_info.crc );
		}

		FS_ConvertFilename( filename_inzip );
		if ( !FS_BannedPakFile( zipfile, filename_inzip ) ) {
			// store the file position in the zip
			unzGetCurrentFileInfoPosition( uf, &curFile->pos );
			curFile->size = file_info.uncompressed_size;
			curFile->name = namePtr;
			strcpy( curFile->name, filename_inzip );
			namePtr += strlen( filename_inzip ) + 1;

			// update hash table
			hash = FS_HashFileName( filename_inzip, pack->hashSize );
			curFile->next = pack->hashTable[ hash ];
			pack->hashTable[ hash ] = curFile; 
			curFile++;
		} else {
			pack->numfiles--;
		}

		unzGoToNextFile( uf );
	}

	pack->checksum = Com_BlockChecksum( fs_headerLongs + 1, sizeof( fs_headerLongs[0] ) * ( fs_numHeaderLongs - 1 ) );
	pack->checksum = LittleLong( pack->checksum );

	pack->pure_checksum = Com_BlockChecksum( fs_headerLongs, sizeof( fs_headerLongs[0] ) * fs_numHeaderLongs );
	pack->pure_checksum = LittleLong( pack->pure_checksum );

#ifdef USE_PK3_CACHE
	pack->headerLongs = fs_headerLongs;
	pack->numHeaderLongs = fs_numHeaderLongs;
	pack->checksumFeed = fs_checksumFeed;
#else
	Z_Free( fs_headerLongs );
#endif

#ifdef USE_HANDLE_CACHE
	FS_AddToHandleList( pack );
#else
	if ( fs_locked->integer == 0 )
	{
		unzClose( pack->handle );
		pack->handle = NULL;
	}
#endif

#ifdef USE_PK3_CACHE
	FS_InsertPK3ToCache( pack );
#ifdef USE_PK3_CACHE_FILE
	fs_paksReaded++;
#endif
#endif

	return pack;
}


/*
=================
FS_LoadPakFile

Creates a new pak_t in the search chain for the contents
of a Quake II style .pak file.
=================
*/
static pack_t *FS_LoadPakFile( const char *pakfile )
{
	fileInPack_t	*curFile;
	pack_t			*pack;
	FILE			*f;
	dpackheader_t	header;
	dpackfile_t		*directory;
	char			filename_inpak[MAX_ZPATH];
	char			*namePtr;
	const char		*basename;
	long			hash;
	long			pakLength;
	unsigned int	i;
	unsigned int	hashSize;
	unsigned int	size;
	unsigned int	filecount;
	unsigned int	validFiles;
	unsigned int	nameLen;
	unsigned int	fileNameLen;
	unsigned int	baseNameLen;
	unsigned int	directoryOffset;
	unsigned int	directoryLength;
	unsigned int	filePos;
	unsigned int	fileLen;

	f = Sys_FOpen( pakfile, "rb" );
	if ( f == NULL ) {
		return NULL;
	}

	pakLength = FS_FileLength( f );
	if ( pakLength < (long)sizeof( header ) || fread( &header, sizeof( header ), 1, f ) != 1 ) {
		fclose( f );
		return NULL;
	}

	if ( LittleLong( header.ident ) != IDPAKHEADER ) {
		fclose( f );
		return NULL;
	}

	directoryOffset = LittleLong( header.dirofs );
	directoryLength = LittleLong( header.dirlen );

	if ( directoryLength < sizeof( dpackfile_t )
		|| directoryLength % sizeof( dpackfile_t ) != 0
		|| directoryOffset > (unsigned int)pakLength
		|| directoryLength > (unsigned int)pakLength - directoryOffset ) {
		fclose( f );
		return NULL;
	}

	filecount = directoryLength / sizeof( dpackfile_t );
	if ( filecount == 0 ) {
		fclose( f );
		return NULL;
	}

	if ( fseek( f, (long)directoryOffset, SEEK_SET ) != 0 ) {
		fclose( f );
		return NULL;
	}

	directory = Z_Malloc( directoryLength );
	if ( fread( directory, directoryLength, 1, f ) != 1 ) {
		Z_Free( directory );
		fclose( f );
		return NULL;
	}

	basename = strrchr( pakfile, PATH_SEP );
	if ( basename == NULL ) {
		basename = pakfile;
	} else {
		basename++;
	}

	nameLen = 0;
	validFiles = 0;
	for ( i = 0; i < filecount; i++ ) {
		filePos = LittleLong( directory[ i ].filepos );
		fileLen = LittleLong( directory[ i ].filelen );

		if ( filePos > (unsigned int)pakLength || fileLen > (unsigned int)pakLength - filePos ) {
			Z_Free( directory );
			fclose( f );
			return NULL;
		}

		Com_Memcpy( filename_inpak, directory[ i ].name, sizeof( directory[ i ].name ) );
		filename_inpak[ sizeof( directory[ i ].name ) - 1 ] = '\0';
		FS_ConvertFilename( filename_inpak );

		if ( FS_BannedPakFile( pakfile, filename_inpak ) ) {
			continue;
		}

		nameLen += strlen( filename_inpak ) + 1;
		validFiles++;
	}

	if ( validFiles == 0 ) {
		Z_Free( directory );
		fclose( f );
		return NULL;
	}

	hashSize = FS_PakHashSize( validFiles );
	fileNameLen = (unsigned int)strlen( pakfile ) + 1;
	baseNameLen = (unsigned int)strlen( basename ) + 1;
	nameLen = PAD( nameLen, sizeof( int ) );
	size = sizeof( *pack ) + hashSize * sizeof( pack->hashTable[0] ) + validFiles * sizeof( pack->buildBuffer[0] ) + nameLen;
	size += PAD( fileNameLen, sizeof( int ) );
	size += PAD( baseNameLen, sizeof( int ) );

	pack = Z_TagMalloc( size, TAG_PACK );
	Com_Memset( pack, 0, size );

	pack->format = PACK_FORMAT_PAK;
	pack->numfiles = validFiles;
	pack->hashSize = hashSize;
	pack->hashTable = (fileInPack_t **)( pack + 1 );
	pack->buildBuffer = (fileInPack_t *)( pack->hashTable + pack->hashSize );
	namePtr = (char *)( pack->buildBuffer + validFiles );
	pack->pakFilename = (char *)( namePtr + nameLen );
	pack->pakBasename = (char *)( pack->pakFilename + PAD( fileNameLen, sizeof( int ) ) );

	Com_Memcpy( pack->pakFilename, pakfile, fileNameLen );
	Com_Memcpy( pack->pakBasename, basename, baseNameLen );
	FS_StripExt( pack->pakBasename, ".pak" );

	curFile = pack->buildBuffer;
	for ( i = 0; i < filecount; i++ ) {
		filePos = LittleLong( directory[ i ].filepos );
		fileLen = LittleLong( directory[ i ].filelen );

		Com_Memcpy( filename_inpak, directory[ i ].name, sizeof( directory[ i ].name ) );
		filename_inpak[ sizeof( directory[ i ].name ) - 1 ] = '\0';
		FS_ConvertFilename( filename_inpak );

		if ( FS_BannedPakFile( pakfile, filename_inpak ) ) {
			continue;
		}

		curFile->pos = filePos;
		curFile->size = fileLen;
		curFile->name = namePtr;
		strcpy( curFile->name, filename_inpak );
		namePtr += strlen( filename_inpak ) + 1;

		hash = FS_HashFileName( filename_inpak, pack->hashSize );
		curFile->next = pack->hashTable[ hash ];
		pack->hashTable[ hash ] = curFile;
		curFile++;
	}

	pack->checksum = Com_BlockChecksum( directory, directoryLength );
	pack->checksum = LittleLong( pack->checksum );
	pack->pure_checksum = pack->checksum;

	Z_Free( directory );
	fclose( f );

	return pack;
}


/*
=================
FS_FreePak

Frees a pak structure and releases all associated resources
=================
*/
static void FS_FreePak( pack_t *pak )
{
	if ( pak->handle )
	{
#ifdef USE_HANDLE_CACHE
		if ( pak->next_h )
			FS_RemoveFromHandleList( pak );
#endif
		unzClose( pak->handle );
		pak->handle = NULL;
	}

	if ( pak->readFilename && pak->readFilename != pak->pakFilename )
	{
		Sys_Remove( pak->readFilename );
		Z_Free( pak->readFilename );
		pak->readFilename = NULL;
	}

	Z_Free( pak );
}


/*
=================
FS_CompareZipChecksum

Compares whether the given pak file matches a referenced checksum
=================
*/
qboolean FS_CompareZipChecksum(const char *zipfile)
{
	pack_t *thepak;
	int index, checksum;
	
	thepak = FS_LoadArchiveFile( zipfile );
	
	if ( !thepak )
		return qfalse;
	
	checksum = thepak->checksum;
#ifndef USE_PK3_CACHE
	FS_FreePak(thepak);
#endif
	
	for(index = 0; index < fs_numServerReferencedPaks; index++)
	{
		if(checksum == fs_serverReferencedPaks[index])
			return qtrue;
	}
	
	return qfalse;
}


/*
=================
FS_GetZipChecksum
=================
*/
int FS_GetZipChecksum( const char *zipfile ) 
{
	pack_t *pak;
	int checksum;
	
	pak = FS_LoadArchiveFile( zipfile );
	
	if ( !pak )
		return 0xFFFFFFFF;
	
	checksum = pak->checksum;
#ifndef USE_PK3_CACHE
	FS_FreePak( pak );
#endif

	return checksum;
} 


/*
=================================================================================

DIRECTORY SCANNING FUNCTIONS

=================================================================================
*/

char *FS_CopyString( const char *in ) {
	char *out;
	//out = S_Malloc( strlen( in ) + 1 );
	out = Z_Malloc( strlen( in ) + 1 );
	strcpy( out, in );
	return out;
}


/*
===============
FS_AllowListExternal
===============
*/
static qboolean FS_AllowListExternal( const char *extension ) 
{
	if ( !extension )
		return qfalse;

	if ( !Q_stricmp( extension, ".shader" ) )
		return qfalse;

	if ( !Q_stricmp( extension, ".shaderx" ) )
		return qfalse;
	
	if ( !Q_stricmp( extension, ".mtr" ) )
		return qfalse;

	return qtrue;
}

static fnamecallback_f fnamecallback = NULL;

void FS_SetFilenameCallback( fnamecallback_f func ) 
{
	fnamecallback = func;
}


/*
===============
FS_ListFilteredFiles

Returns a unique list of files that match the given criteria
from all search paths
===============
*/
static char **FS_ListFilteredFiles( const char *path, const char *extension, const char *filter, int *numfiles, int flags ) {
	fsFileList_t	list;
	char			**listCopy;
	const searchpath_t	*search;
	int				i;
	int				pathLength;
	int				extLen;
	int				length, pathDepth, temp;
	pack_t			*pak;
	fileInPack_t	*buildBuffer;
	qboolean		hasPatterns;
	const char		*x;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if  ( fs_numServerPaks && ( flags & FS_MATCH_STICK ) == 0 ) {
		flags &= ~FS_MATCH_UNPURE;
		if ( !FS_AllowListExternal( extension ) ) {
			flags &= ~FS_MATCH_EXTERN;
		}
	}

	if ( !path ) {
		*numfiles = 0;
		return NULL;
	}

	if ( !extension ) {
		extension = "";
	}

	extLen = (int)strlen( extension );
	hasPatterns = Com_HasPatterns( extension );
	if ( hasPatterns && extension[0] == '.' && extension[1] != '\0' ) {
		extension++;
	}

	pathLength = FS_ListPathInfo( path, &pathDepth, &temp );
	if ( pathLength > 0 && ( path[pathLength-1] == '\\' || path[pathLength-1] == '/' ) ) {
		pathLength--;
	}

	list.count = 0;
	list.slots = NULL;
	list.mask = 0;

	//
	// search through the path, one element at a time, adding to list
	//
	for ( search = fs_searchpaths; search; search = search->next ) {
		// is the element a pak file?
		if ( search->pack && ( flags & FS_MATCH_PK3s ) ) {

			//ZOID:  If we are pure, don't search for files on paks that
			// aren't on the pure list
			if ( !FS_PakIsPure( search->pack ) && !( flags & FS_MATCH_UNPURE ) ) {
				continue;
			}

			// look through all the pak file elements
			pak = search->pack;
			buildBuffer = pak->buildBuffer;
			for (i = 0; i < pak->numfiles; i++) {
				const char *name;
				int zpathLen, depth;

				// check for directory match
				name = buildBuffer[i].name;
				//
				if ( filter ) {
					// case insensitive
					if ( !Com_FilterPath( filter, name ) )
						continue;
					// unique the match
					FS_AddFileToList( &list, name );
				}
				else {

					// Reject unrelated directories before scanning the entire name.
					if ( pathLength && Q_stricmpn( name, path, pathLength ) ) {
						continue;
					}
					length = FS_ListPathInfo( name, &depth, &zpathLen );
					if ( depth - pathDepth > 2 || pathLength > zpathLen ) {
						continue;
					}

					if ( fnamecallback ) {
						// use custom filter
						if ( !fnamecallback( name, length ) )
							continue;
					} else {
						if ( length < extLen )
							continue;
						if ( *extension ) {
							if ( hasPatterns ) {
								x = strrchr( name, '.' );
								if ( !x || !Com_FilterExt( extension, x+1 ) ) {
									continue;
								}
							} else {
								if ( Q_stricmp( name + length - extLen, extension ) ) {
									continue;
								}
							}
						}
					}
					// unique the match

					temp = pathLength;
					if (pathLength) {
						temp++;		// include the '/'
					}
					FS_AddFileToList( &list, name + temp );
				}
			}
		} else if ( search->dir && ( search->policy != DIR_DENY || (flags & FS_MATCH_EXTERN) != 0 ) ) { // scan for files in the filesystem
			const char *netpath;
			int		numSysFiles;
			char	**sysFiles;
			const char *name;

			netpath = FS_BuildSearchPathOSPath( search->dir, path );
			if ( netpath[0] == '\0' ) {
				continue;
			}
			sysFiles = Sys_ListFiles( netpath, extension, filter, &numSysFiles, (flags & FS_MATCH_SUBDIRS) ? FS_MAX_SUBDIRS : 0);
			for ( i = 0; i < numSysFiles; i++ ) {
				// unique the match
				name = sysFiles[ i ];
				length = strlen( name );
				if ( fnamecallback ) {
					// use custom filter
					if ( !fnamecallback( name, length ) )
						continue;
				} // else - should be already filtered by Sys_ListFiles

				FS_AddFileToList( &list, name );
			}
			Sys_FreeFileList( sysFiles );
		}		
	}

	if ( list.slots ) Z_Free( list.slots );
	*numfiles = list.count;
	if ( !list.count ) return NULL;

	listCopy = Z_Malloc( ( list.count + 1 ) * sizeof( listCopy[0] ) );
	Com_Memcpy( listCopy, list.names, list.count * sizeof( listCopy[0] ) );
	listCopy[list.count] = NULL;
	return listCopy;
}


/*
=================
FS_ListFiles
=================
*/
char **FS_ListFiles( const char *path, const char *extension, int *numfiles ) 
{
	char **files;
	char **expanded;
	int count;
	int i;

	if ( !numfiles ) {
		return NULL;
	}
	files = FS_ListFilteredFiles( path, extension, NULL, numfiles, FS_MATCH_ANY );
	count = *numfiles;

	/* The root archive is deliberately not a general search path. Expose its
	 * single owned renderer shader only for the exact list operation used by
	 * renderer startup, then let the normal allowlisted read path serve it. */
	if ( Q_stricmp( path, "scripts" ) || Q_stricmp( extension, ".shader" ) ||
		FS_ReadFileFromRootArchive( FNTECH3_ROOT_ARCHIVE_RENDERER_SHADER, NULL ) < 0 ) {
		return files;
	}

	for ( i = 0; i < count; i++ ) {
		if ( !FS_FilenameCompare( files[i], "fnql.shader" ) ) {
			return files;
		}
	}

	expanded = Z_Malloc( ( count + 2 ) * sizeof( expanded[0] ) );
	for ( i = 0; i < count; i++ ) {
		expanded[i] = files[i];
	}
	expanded[count] = CopyString( "fnql.shader" );
	expanded[count + 1] = NULL;
	// no mounted match at all leaves the list NULL, which Z_Free rejects
	if ( files ) {
		Z_Free( files );
	}
	*numfiles = count + 1;
	return expanded;
}


/*
=================
FS_FreeFileList
=================
*/
void FS_FreeFileList( char **list ) {
	int		i;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}

	if ( !list ) {
		return;
	}

	for ( i = 0 ; list[i] ; i++ ) {
		Z_Free( list[i] );
	}

	Z_Free( list );
}


/*
================
FS_GetFileList
================
*/
int	FS_GetFileList( const char *path, const char *extension, char *listbuf, int bufsize ) {
	int		nFiles, i, nTotal, nLen;
	char **pFiles = NULL;

	// A zero-length module buffer owns no byte, including the terminator.
	if ( !listbuf || bufsize <= 0 ) {
		return 0;
	}
	*listbuf = '\0';
	nFiles = 0;
	nTotal = 0;

	if (Q_stricmp(path, "$modlist") == 0) {
		return FS_GetModList(listbuf, bufsize);
	}

	pFiles = FS_ListFiles(path, extension, &nFiles);

	for (i =0; i < nFiles; i++) {
		nLen = strlen(pFiles[i]) + 1;
		if (nTotal + nLen + 1 < bufsize) {
			strcpy(listbuf, pFiles[i]);
			listbuf += nLen;
			nTotal += nLen;
		}
		else {
			nFiles = i;
			break;
		}
	}

	FS_FreeFileList(pFiles);

	return nFiles;
}


/*
=======================
Sys_ConcatenateFileLists

mkv: Naive implementation. Concatenates three lists into a
     new list, and frees the old lists from the heap.
bk001129 - from cvs1.17 (mkv)

FIXME TTimo those two should move to common.c next to Sys_ListFiles
=======================
 */
static unsigned int Sys_CountFileList( char **list )
{
	int i = 0;

	if ( list )
	{
		while ( *list )
		{
			list++;
			i++;
		}
	}

	return i;
}


static char** FS_ConcatenateFileLists( char **list0, char **list1 )
{
	int totalLength;
	char **src, **dst, **cat;

	totalLength = Sys_CountFileList( list0 );
	totalLength += Sys_CountFileList( list1 );

	/* Create new list. */
	dst = cat = Z_Malloc( ( totalLength + 1 ) * sizeof( char* ) );

	/* Copy over lists. */
	if ( list0 )
	{
		for (src = list0; *src; src++, dst++)
			*dst = *src;
	}

	if ( list1 )
	{
		for ( src = list1; *src; src++, dst++ )
			*dst = *src;
	}

	// Terminate the list
	*dst = NULL;

	// Free our old lists.
	// NOTE: not freeing their content, it's been merged in dst and still being used
	if ( list0 ) Z_Free( list0 );
	if ( list1 ) Z_Free( list1 );

	return cat;
}


/*
================
FS_GetModDescription
================
*/
static void FS_GetModDescription( const char *modDir, char *description, int descriptionLen ) {
	fileHandle_t	descHandle;
	char			descPath[MAX_QPATH];
	int				nDescLen;

	Com_sprintf( descPath, sizeof ( descPath ), "%s%cdescription.txt", modDir, PATH_SEP );
	FS_ReplaceSeparators( descPath );
	nDescLen = FS_SV_FOpenFileRead( descPath, &descHandle );

	if ( descHandle != FS_INVALID_HANDLE ) {
		if ( nDescLen > 0 ) {
			if ( nDescLen > descriptionLen - 1 )
				nDescLen = descriptionLen - 1;
			nDescLen = FS_Read( description, nDescLen, descHandle );
			if ( nDescLen >= 0 ) {
				description[ nDescLen ] = '\0';
				while ( nDescLen > 0 && description[ nDescLen - 1 ] == '\n' ) {
					// strip ending newlines
					description[ nDescLen - 1 ] = '\0';
					nDescLen--;
				}
			}
		} else {
			Q_strncpyz( description, modDir, descriptionLen );
		}
		FS_FCloseFile( descHandle ); 
	} else {
		Q_strncpyz( description, modDir, descriptionLen );
	}
}


/*
================
FS_IsBaseGame
================
*/
static qboolean FS_IsBaseGame( const char *game )
{
	int i;

	if ( game == NULL || *game == '\0' ) {
		return qtrue;
	}

	for ( i = 0; i < basegame_cnt; i++ ) {
		if ( Q_stricmp( basegames[i], game ) == 0 ) {
			return qtrue;
		}
	}

	return qfalse;
}


/*
===========
FS_PathCmp

Ignore case and separator char distinctions
===========
*/
static int FS_PathCmp( const char* s1, const char* s2 ) {
	int		c1, c2;

	do {
		c1 = *s1++;
		c2 = *s2++;

		if ( c1 >= 'a' && c1 <= 'z' ) {
			c1 -= ('a' - 'A');
		}
		if ( c2 >= 'a' && c2 <= 'z' ) {
			c2 -= ('a' - 'A');
		}

		if ( c1 == '\\' || c1 == ':' ) {
			c1 = '/';
		}
		if ( c2 == '\\' || c2 == ':' ) {
			c2 = '/';
		}

		if ( c1 < c2 ) {
			return -1;		// strings not equal
		}
		if ( c1 > c2 ) {
			return 1;
		}
	}
	while ( c1 );

	return 0;		// strings are equal
}


/*
================
FS_SortFileList
================
*/
static void FS_SortFileList( char** list, int n ) {
	const char* m;
	char* temp;
	int i, j;
	i = 0;
	j = n;
	m = list[n >> 1];
	do {
		while ( FS_PathCmp( list[i], m ) < 0 ) i++;
		while ( FS_PathCmp( list[j], m ) > 0 ) j--;
		if ( i <= j ) {
			temp = list[i];
			list[i] = list[j];
			list[j] = temp;
			i++;
			j--;
		}
	}
	while ( i <= j );
	if ( j > 0 ) FS_SortFileList( list, j );
	if ( n > i ) FS_SortFileList( list + i, n - i );
}


/*
================
FS_GetModList

Returns a list of mod directory names
A mod directory is a peer to baseq3 with a pk3 in it
================
*/
static int FS_GetModList( char *listbuf, int bufsize ) {
	int i, j, k;
	int	nMods, nTotal, nLen, nPaks, nPotential, nDescLen;
	int nDirs, nPakDirs;
	char **pFiles = NULL;
	char **pPaks = NULL;
	char **pDirs = NULL;
	const char *name, *path;
	char description[ MAX_OSPATH ];

	int dummy;
	char **pFiles0 = NULL;
	qboolean bDrop = qfalse;

	// paths to search for mods
	cvar_t *const *paths[] = { &fs_basepath, &fs_homepath, &fs_steampath };

	if ( !listbuf || bufsize <= 0 ) {
		return 0;
	}
	*listbuf = '\0';
	nMods = nTotal = 0;

	// iterate through paths and get list of potential mods
	for (i = 0; i < ARRAY_LEN( paths ); i++) {
		if ( !*paths[ i ] || !(*paths[i])->string[0] )
			continue;
		pFiles0 = Sys_ListFiles( (*paths[i])->string, "/", NULL, &dummy, 1 );
		// Sys_ConcatenateFileLists frees the lists so Sys_FreeFileList isn't required
		pFiles = FS_ConcatenateFileLists( pFiles, pFiles0 );
	}

	nPotential = Sys_CountFileList( pFiles );

	if ( nPotential >= 2 ) {
		FS_SortFileList( pFiles, nPotential - 1 );
	}

	for ( i = 0; i < nPotential; i++ ) {
		name = pFiles[i];
		// NOTE: cleaner would involve more changes
		// ignore duplicate mod directories
		if ( i != 0 ) {
			bDrop = qfalse;
			for ( j = 0; j < i; j++ ) {
				if ( Q_stricmp( pFiles[j], name ) == 0 ) {
					// this one can be dropped
					bDrop = qtrue;
					break;
				}
			}
		}

		// we also drop BASEGAME, "." and ".."
		if ( bDrop || strcmp(name, "." ) == 0 || strcmp( name, ".." ) == 0 ) {
			continue;
		}

		if ( FS_IsBaseGame( name ) ) {
			continue;
		}

		// in order to be a valid mod the directory must contain at least one packaged data file
		// we didn't keep the information when we merged the directory names, as to what OS Path it was found under
		// so we will try each of them here
		nPaks = nPakDirs = 0;
		for ( j = 0; j < ARRAY_LEN( paths ); j++ ) {
			int nClassicPaks;
			char **pClassicPaks;

			if ( !*paths[ j ] || !(*paths[ j ])->string[0] )
				break;
			path = FS_BuildOSPath( (*paths[j])->string, name, NULL );

			nPaks = nDirs = nPakDirs = 0;
			nClassicPaks = 0;
			pClassicPaks = NULL;
			pPaks = Sys_ListFiles( path, ".pk3", NULL, &nPaks, 0 );
			pClassicPaks = Sys_ListFiles( path, ".pak", NULL, &nClassicPaks, 0 );
			nPaks += nClassicPaks;
			pDirs = Sys_ListFiles( path, "/", NULL, &nDirs, 0 );
			for ( k = 0; k < nDirs; k++ ) {
				// we only want to count directories ending with ".pk3dir"
				if ( FS_IsExt( pDirs[k], ".pk3dir", strlen( pDirs[k] ) ) ) {
					nPakDirs++;
				}
			}

			// we only use Sys_ListFiles to check whether files are present
			Sys_FreeFileList( pDirs );
			Sys_FreeFileList( pPaks );
			Sys_FreeFileList( pClassicPaks );
			if ( nPaks > 0 || nPakDirs > 0 ) {
				break;
			}
		}

		if ( nPaks > 0 || nPakDirs > 0 ) {
			nLen = strlen( name ) + 1;
			// nLen is the length of the mod path
			// we need to see if there is a description available
			FS_GetModDescription( name, description, sizeof( description ) );
			nDescLen = strlen( description ) + 1;

			if ( nTotal + nLen + 1 + nDescLen + 1 < bufsize ) {
				strcpy( listbuf, name );
				listbuf += nLen;
				strcpy( listbuf, description );
				listbuf += nDescLen;
				nTotal += nLen + nDescLen;
				nMods++;
			} else {
				break;
			}
		}
	}
	Sys_FreeFileList( pFiles );

	return nMods;
}


//============================================================================

/*
================
FS_Dir_f
================
*/
static void FS_Dir_f( void ) {
	const char *path;
	const char *extension;
	char **dirnames;
	int ndirs;
	int i;

	if ( Cmd_Argc() < 2 || Cmd_Argc() > 3 ) {
		Com_Printf( "usage: dir <directory> [extension]\n" );
		return;
	}

	if ( Cmd_Argc() == 2 ) {
		path = Cmd_Argv( 1 );
		extension = "";
	} else {
		path = Cmd_Argv( 1 );
		extension = Cmd_Argv( 2 );
	}

	Com_Printf( "Directory of %s %s\n", path, extension );
	Com_Printf( "---------------\n" );

	dirnames = FS_ListFiles( path, extension, &ndirs );

	for ( i = 0; i < ndirs; i++ ) {
		Com_Printf( "%s\n", dirnames[i] );
	}
	FS_FreeFileList( dirnames );
}


/*
===========
FS_ConvertPath
===========
*/
static void FS_ConvertPath( char *s ) {
	while (*s) {
		if ( *s == '\\' || *s == ':' ) {
			*s = '/';
		}
		s++;
	}
}


/*
================
FS_NewDir_f
================
*/
static void FS_NewDir_f( void ) {
	const char *filter;
	char	**dirnames;
	char	dirname[ MAX_STRING_CHARS ];
	int		ndirs;
	int		i;

	if ( Cmd_Argc() < 2 ) {
		Com_Printf( "usage: fdir <filter>\n" );
		Com_Printf( "example: fdir *q3dm*.bsp\n");
		return;
	}

	filter = Cmd_Argv( 1 );

	Com_Printf( "---------------\n" );

	dirnames = FS_ListFilteredFiles( "", "", filter, &ndirs, FS_MATCH_ANY | FS_MATCH_SUBDIRS );

	if ( ndirs >= 2 ) {
		FS_SortFileList( dirnames, ndirs - 1 );
	}

	for ( i = 0; i < ndirs; i++ ) {
		Q_strncpyz( dirname, dirnames[i], sizeof( dirname ) );
		FS_ConvertPath( dirname );
		Com_Printf( "%s\n", dirname );
	}

	Com_Printf( "%d files listed\n", ndirs );
	FS_FreeFileList( dirnames );
}


/*
============
FS_Path_f
============
*/
static void FS_Path_f( void ) {
	const searchpath_t *s;
	int i;

	Com_Printf( "Current search path:\n" );
	for ( s = fs_searchpaths; s; s = s->next ) {
		if ( s->pack ) {
			Com_Printf( "%s (%i files)\n", s->pack->pakFilename, s->pack->numfiles );
			if ( fs_numServerPaks ) {
				if ( !FS_PakIsPure( s->pack ) ) {
					Com_Printf( S_COLOR_YELLOW "    not on the pure list\n" );
				} else {
					Com_Printf( "    on the pure list\n" );
				}
			}
		} else {
			Com_Printf( "%s%c%s\n", s->dir->path, PATH_SEP, s->dir->gamedir );
		}
	}

	Com_Printf( "\n" );
	for ( i = 1 ; i < MAX_FILE_HANDLES ; i++ ) {
		if ( fsh[i].handleFiles.file.o ) {
			Com_Printf( "handle %i: %s\n", i, fsh[i].name );
		}
	}
}


/*
============
FS_TouchFile_f

The only purpose of this function is to allow game script files to copy
arbitrary files furing an "fs_copyfiles 1" run.
============
*/
static void FS_TouchFile_f( void ) {
	fileHandle_t	f;

	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "Usage: touchFile <file>\n" );
		return;
	}

	FS_FOpenFileRead( Cmd_Argv( 1 ), &f, qfalse );
	if ( f != FS_INVALID_HANDLE ) {
		FS_FCloseFile( f );
	}
}


/*
============
FS_CompleteFileName
============
*/
static void FS_CompleteFileName( const char *args, int argNum ) {
	if( argNum == 2 ) {
		Field_CompleteFilename( "", "", qfalse, FS_MATCH_ANY );
	}
}


/*
============
FS_Which_f
============
*/
static void FS_Which_f( void ) {
	const searchpath_t *search;
	char			*netpath;
	pack_t			*pak;
	fileInPack_t	*pakFile;
	directory_t		*dir;
	long			hash;
	FILE			*temp;
	const char			*filename;
	char			buf[ MAX_OSPATH*2 + 1 ];
	int				numfound;

	hash = 0;
	numfound = 0;
	filename = Cmd_Argv(1);

	if ( !filename[0] ) {
		Com_Printf( "Usage: which <file>\n" );
		return;
	}

	// qpaths are not supposed to have a leading slash
	if ( filename[0] == '/' || filename[0] == '\\' ) {
		filename++;
	}

	// just wants to see if file is there
	for ( search = fs_searchpaths ; search ; search = search->next ) {
		if ( search->pack ) {
			hash = FS_HashFileName(filename, search->pack->hashSize);
		}
		// is the element a pak file?
		if ( search->pack && search->pack->hashTable[hash] ) {
			// look through all the pak file elements
			pak = search->pack;
			pakFile = pak->hashTable[hash];
			do {
				// case and separator insensitive comparisons
				if ( !FS_FilenameCompare( pakFile->name, filename ) ) {
					// found it!
					Com_Printf( "File \"%s\" found in \"%s\"\n", filename, pak->pakFilename );
					if ( ++numfound >= 32 ) {
						return;
					}
				}
				pakFile = pakFile->next;
			} while(pakFile != NULL);
		} else if ( search->dir ) {
			dir = search->dir;

			netpath = FS_BuildSearchPathOSPath( dir, filename );
			if ( netpath[0] == '\0' ) {
				continue;
			}
			temp = Sys_FOpen( netpath, "rb" );
			if ( !temp ) {
				continue;
			}
			fclose(temp);
			Com_sprintf( buf, sizeof( buf ), "%s%c%s", dir->path, PATH_SEP, dir->gamedir );
			FS_ReplaceSeparators( buf );
			Com_Printf( "File \"%s\" found at \"%s\"\n", filename, buf );
			if ( ++numfound >= 32 ) {
				return;
			}
		}
	}

	if ( !numfound ) {
		Com_Printf( "File not found: \"%s\"\n", filename );
	}
}


//===========================================================================

/*
===========================
FS_AddGameDirectoryInternal

Adds a regular game directory or a provider-neutral read-only Workshop root to
the head of the path, then loads its archive headers.
===========================
*/
static int FS_ProfilePakCompare( const void *left, const void *right )
{
	return Com_GameManagerComparePaks( Com_GameProfile(),
		*(const char *const *)left, *(const char *const *)right );
}

static void FS_SortProfilePaks( char **names, int count )
{
	if ( count < 2 ) return;
	if ( Com_GameProfile()->pakOverridePrefix ) {
		qsort( names, count, sizeof( *names ), FS_ProfilePakCompare );
	} else {
		FS_SortFileList( names, count - 1 );
	}
}

/* Resolve a single game directory component case-insensitively on disk when
 * the canonical name (for example, baseEF vs retail's BaseEF) does not match
 * exact case on a case-sensitive filesystem. Logical search-path and pure pak
 * names always keep the canonical `dir`. */
static const char *FS_ResolveGameDirOnDisk( const char *path, const char *dir, char *out, size_t outSize )
{
	char **subdirs;
	int numdirs = 0;
	int i;
	int matchIndex = -1;

	if ( !path || !path[0] || !dir || !dir[0] || strchr( dir, '/' ) || strchr( dir, '\\' ) ) {
		return dir;
	}
	if ( Sys_IsDirectory( FS_BuildOSPath( path, dir, NULL ) ) || !Sys_IsDirectory( path ) ) {
		return dir;
	}
	subdirs = Sys_ListFiles( path, "/", NULL, &numdirs, 0 );
	if ( !subdirs ) {
		return dir;
	}
	for ( i = 0; i < numdirs; i++ ) {
		if ( !Q_stricmp( subdirs[i], dir ) ) {
			if ( matchIndex >= 0 ) {
				matchIndex = -1;
				break;
			}
			matchIndex = i;
		}
	}
	if ( matchIndex >= 0 && strlen( subdirs[matchIndex] ) < outSize ) {
		Q_strncpyz( out, subdirs[matchIndex], (int)outSize );
		Sys_FreeFileList( subdirs );
		return out;
	}
	Sys_FreeFileList( subdirs );
	return dir;
}

static void FS_AddGameDirectoryInternal(
	const char *path,
	const char *dir,
	uint64_t workshopItemId,
	qboolean rawPath,
	qboolean scanArchives ) {
	const searchpath_t *sp;
	int				len;
	searchpath_t	*search;
	const char		*gamedir;
	const char		*osDir;
	char			resolvedDir[MAX_QPATH];
	pack_t			*pak;
	char			curpath[MAX_WORKSHOP_OSPATH];
	char			*pakfile;
	int				numfiles;
	char			**pakfiles;
	int				pakfilesi;
	int				numdirs;
	char			**pakdirs;
	int				pakdirsi;
	int				pakwhich;
	int				path_len;
	int				dir_len;
	int				osdir_len;

	for ( sp = fs_searchpaths ; sp ; sp = sp->next ) {
		if ( sp->dir && sp->dir->rawPath == rawPath
			&& sp->dir->workshopItemId == workshopItemId
			&& !Q_stricmp( sp->dir->path, path ) && !Q_stricmp( sp->dir->gamedir, dir ) ) {
			return;	// we've already got this one
		}
	}
	
	if ( !rawPath ) {
		Q_strncpyz( fs_gamedir, dir, sizeof( fs_gamedir ) );
	}

	osDir = rawPath ? dir : FS_ResolveGameDirOnDisk( path, dir, resolvedDir, sizeof( resolvedDir ) );

	//
	// add the directory to the search path
	//
	path_len = (int) strlen( path ) + 1;
	path_len = PAD( path_len, sizeof( int ) );
	dir_len = (int) strlen( dir ) + 1;
	dir_len = PAD( dir_len, sizeof( int ) );
	osdir_len = ( osDir != dir ) ? PAD( (int) strlen( osDir ) + 1, sizeof( int ) ) : 0;
	len = sizeof( *search ) + sizeof( *search->dir ) + path_len + dir_len + osdir_len;

	search = Z_TagMalloc( len, TAG_SEARCH_PATH );
	Com_Memset( search, 0, len );
	search->dir = (directory_t*)( search + 1 );
	search->dir->path = (char*)( search->dir + 1 );
	search->dir->gamedir = (char*)( search->dir->path + path_len );

	strcpy( search->dir->path, path );
	strcpy( search->dir->gamedir, dir );
	if ( osdir_len > 0 ) {
		search->dir->osGamedir = (char*)( search->dir->gamedir + dir_len );
		strcpy( search->dir->osGamedir, osDir );
	} else {
		search->dir->osGamedir = search->dir->gamedir;
	}
	search->dir->workshopItemId = workshopItemId;
	search->dir->rawPath = rawPath;
	search->policy = workshopItemId != 0 ? DIR_ALLOW : DIR_STATIC;
	gamedir = workshopItemId != 0 ? basegame : search->dir->gamedir;

	search->next = fs_searchpaths;
	fs_searchpaths = search;
	fs_dirCount++;

	/* Retail keeps a missing-base Workshop root available for loose reads, but
	 * does not let archives from that root enter the package search path. */
	if ( !scanArchives ) {
		return;
	}

	// find all pak files in this directory
	if ( rawPath ) {
		Q_strncpyz( curpath, FS_BuildRawOSPath( path, NULL ), sizeof( curpath ) );
	} else {
		Q_strncpyz( curpath, FS_BuildOSPath( path, search->dir->osGamedir, NULL ), sizeof( curpath ) );
	}

	// Get package files
	pakfiles = Sys_ListFiles( curpath, NULL, NULL, &numfiles, 0 );

	FS_SortProfilePaks( pakfiles, numfiles );

	pakfilesi = 0;
	pakdirsi = 0;

	if ( fs_numServerPaks ) {
		numdirs = 0;
		pakdirs = NULL;
	} else {
		// Get top level directories (we'll filter them later since the Sys_ListFiles filtering is terrible)
		pakdirs = Sys_ListFiles( curpath, "/", NULL, &numdirs, 0 );
		FS_SortProfilePaks( pakdirs, numdirs );
	}

	while (( pakfilesi < numfiles) || (pakdirsi < numdirs) ) 
	{
		// Check if a pakfile or pakdir comes next
		if (pakfilesi >= numfiles) {
			// We've used all the pakfiles, it must be a pakdir.
			pakwhich = 0;
		}
		else if (pakdirsi >= numdirs) {
			// We've used all the pakdirs, it must be a pakfile.
			pakwhich = 1;
		}
		else {
			// Could be either, compare to see which name comes first
			pakwhich = ( ( Com_GameProfile()->pakOverridePrefix
				? Com_GameManagerComparePaks( Com_GameProfile(), pakfiles[pakfilesi], pakdirs[pakdirsi] )
				: FS_PathCmp( pakfiles[pakfilesi], pakdirs[pakdirsi] ) ) < 0 );
		}

		if ( pakwhich ) {
			if ( !Com_GameManagerAllowsPak( Com_GameProfile(), pakfiles[pakfilesi] ) ) {
				++pakfilesi;
				continue;
			}

			len = strlen( pakfiles[pakfilesi] );
			if ( !FS_IsExt( pakfiles[pakfilesi], ".pk3", len ) && !FS_IsExt( pakfiles[pakfilesi], ".pak", len ) ) {
				// not a supported package file
				pakfilesi++;
				continue;
			}

			// The next package file is before the next .pk3dir
			if ( rawPath ) {
				pakfile = FS_BuildRawOSPath( path, pakfiles[pakfilesi] );
			} else {
				pakfile = FS_BuildOSPath( path, osDir, pakfiles[pakfilesi] );
			}
			if ( pakfile[0] == '\0' ) {
				pakfilesi++;
				continue;
			}
			pak = FS_LoadArchiveFile( pakfile );
			if ( pak == NULL ) {
				// This isn't a supported package file. Next!
				pakfilesi++;
				continue;
			}

			// store the game name for downloading
			pak->pakGamename = gamedir;

			pak->index = fs_packCount;
			pak->referenced = 0;
			pak->exclude = qfalse;
			pak->workshopItemId = workshopItemId;

			fs_packFiles += pak->numfiles;
			fs_packCount++;

			search = Z_TagMalloc( sizeof( *search ), TAG_SEARCH_PACK );
			Com_Memset( search, 0, sizeof( *search ) );
			search->pack = pak;

			search->next = fs_searchpaths;
			fs_searchpaths = search;

			pakfilesi++;
		} else {
			const char *directoryPath;
			const char *directoryGame;
			qboolean directoryRawPath;
			char workshopPakDir[MAX_WORKSHOP_OSPATH];
			if ( !Com_GameManagerAllowsPak( Com_GameProfile(), pakdirs[pakdirsi] ) ) {
				++pakdirsi;
				continue;
			}

			len = strlen(pakdirs[pakdirsi]);

			// The next .pk3dir is before the next .pk3 file
			// But wait, this could be any directory, we're filtering to only ending with ".pk3dir" here.
			if (!FS_IsExt(pakdirs[pakdirsi], ".pk3dir", len)) {
				// This isn't a .pk3dir! Next!
				pakdirsi++;
				continue;
			}

			if ( rawPath ) {
				Q_strncpyz( workshopPakDir, FS_BuildRawOSPath( curpath, pakdirs[pakdirsi] ),
					sizeof( workshopPakDir ) );
				if ( workshopPakDir[0] == '\0' ) {
					pakdirsi++;
					continue;
				}
				directoryPath = workshopPakDir;
				directoryGame = "";
				directoryRawPath = qtrue;
			} else {
				directoryPath = curpath;
				directoryGame = pakdirs[pakdirsi];
				directoryRawPath = qfalse;
			}

			// add the directory to the search path
			path_len = (int) strlen( directoryPath ) + 1;
			path_len = PAD( path_len, sizeof( int ) );
			dir_len = PAD( (int)strlen( directoryGame ) + 1, sizeof( int ) );
			len = sizeof( *search ) + sizeof( *search->dir ) + path_len + dir_len;

			search = Z_TagMalloc( len, TAG_SEARCH_DIR );
			Com_Memset( search, 0, len );
			search->dir = (directory_t*)(search + 1);
			search->dir->path = (char*)( search->dir + 1 );
			search->dir->gamedir = (char*)( search->dir->path + path_len );
			search->policy = DIR_ALLOW;

			strcpy( search->dir->path, directoryPath );
			strcpy( search->dir->gamedir, directoryGame );
			search->dir->osGamedir = search->dir->gamedir;
			search->dir->workshopItemId = workshopItemId;
			search->dir->rawPath = directoryRawPath;

			search->next = fs_searchpaths;
			fs_searchpaths = search;
			fs_pk3dirCount++;

			pakdirsi++;
		}
	}

	// done
	Sys_FreeFileList( pakdirs );
	Sys_FreeFileList( pakfiles );
}


static void FS_AddGameDirectory( const char *path, const char *dir )
{
	FS_AddGameDirectoryInternal( path, dir, 0, qfalse, qtrue );
}


static void FS_AddWorkshopInstall( const workshopInstall_t *install, qboolean scanArchives )
{
	char childPath[MAX_WORKSHOP_OSPATH];
	char **directories;
	int numDirectories;
	int i;

	/* Root-level content is the dominant retail Workshop layout. */
	FS_AddGameDirectoryInternal( install->installFolder, "", install->itemId, qtrue,
		scanArchives );

	/*
	 * Retail Steam content also contains items whose archives and loose assets
	 * live under an item-local baseq3 directory.  Mount that directory as a
	 * second virtual root when it exists; it overrides the same item's root.
	 */
	directories = Sys_ListFiles( install->installFolder, "/", NULL, &numDirectories, 0 );
	for ( i = 0; i < numDirectories; i++ ) {
		if ( Q_stricmp( directories[i], BASEGAME ) != 0 ) {
			continue;
		}

		Q_strncpyz( childPath, FS_BuildRawOSPath( install->installFolder, directories[i] ),
			sizeof( childPath ) );
		if ( childPath[0] != '\0' ) {
			FS_AddGameDirectoryInternal( childPath, "", install->itemId, qtrue,
				scanArchives );
		}
		break;
	}
	Sys_FreeFileList( directories );
}


static qboolean FS_WorkshopItemAlreadyMounted( uint64_t itemId )
{
	const searchpath_t *search;

	for ( search = fs_searchpaths; search != NULL; search = search->next ) {
		if ( ( search->pack != NULL && search->pack->workshopItemId == itemId )
			|| ( search->dir != NULL && search->dir->workshopItemId == itemId ) ) {
			return qtrue;
		}
	}

	return qfalse;
}


static void FS_AddWorkshopDirectories( qboolean scanArchives )
{
	int i;

	if ( fs_skipWorkshop->integer || Cvar_VariableIntegerValue( "com_buildScript" ) ) {
		return;
	}

	for ( i = 0; i < fs_numWorkshopSubscribed; i++ ) {
		FS_AddWorkshopInstall( &fs_workshopSubscribed[i], scanArchives );
	}

	for ( i = 0; i < fs_numWorkshopTransient; i++ ) {
		if ( !FS_WorkshopItemAlreadyMounted( fs_workshopTransient[i].itemId ) ) {
			FS_AddWorkshopInstall( &fs_workshopTransient[i], scanArchives );
		}
	}
}


/*
=================================
FS_HasTrustedBasePakOnDisk

Checks retail's exact pre-Workshop marker without consulting search paths.
Workshop content therefore cannot authorize its own archive enumeration.
=================================
*/
static qboolean FS_HasTrustedBasePakOnDisk( void )
{
	const char *basePakPath;
	FILE *basePak;

	if ( fs_basepath == NULL || fs_basepath->string[0] == '\0' ) {
		return qfalse;
	}

	basePakPath = FS_BuildOSPath( fs_basepath->string, BASEGAME, "pak00.pk3" );
	if ( basePakPath[0] == '\0' ) {
		return qfalse;
	}

	basePak = Sys_FOpen( basePakPath, "rb" );
	if ( basePak == NULL ) {
		return qfalse;
	}

	fclose( basePak );
	return qtrue;
}


/*
================
FS_idPak
================
*/
qboolean FS_idPak(const char *pak, const char *base, int numPaks)
{
	int i;

	// The two-digit retail pak name belongs to QL. Q3 servers may reference
	// an ordinary add-on with that name; retain Q3's numbered-pak policy.
	if ( Com_GameIsQuakeLive() && !Q_stricmp( base, BASEGAME )
		&& !FS_FilenameCompare( pak, va( "%s/pak00", base ) ) ) {
		return qtrue;
	}

	for (i = 0; i < NUM_ID_PAKS; i++) {
		if ( !FS_FilenameCompare(pak, va("%s/pak%d", base, i)) ) {
			break;
		}
	}
	if (i < numPaks) {
		return qtrue;
	}
	return qfalse;
}


/*
================
FS_OfficialPak

True when pak, given without extension as "gamedir/name", is an official pak of
the ACTIVE profile. Every title refuses the numbered paks of its own base game;
profiles using Quake's base directory also refuse Team Arena's, ET additionally
ships its client modules in etmain/mp_bin and refuses that by name, and QL's
two-digit pak00 is refused only under QL so a Q3 add-on of that name stays
downloadable.

Jedi Academy numbers its own retail paks assets0-assets8 rather than pak0-pak8,
and its own rule refuses that same set under a missionpack directory, which it
inherited from Quake. Alice suffixes some of its numbered paks (pak1_small,
pak4_english), and those are refused too.

FS_idPak compares against the compile-time BASEGAME, which is Quake's directory.
Profiles whose base game is named differently need this instead, or they would
offer the game's own retail paks for download.
================
*/
qboolean FS_OfficialPak( const char *pak )
{
	const comGameProfile_t *profile;
	const char *base;
	const char *stem;
	int i;

	if ( pak == NULL || *pak == '\0' ) {
		return qfalse;
	}

	profile = Com_GameProfile();
	base = profile != NULL ? profile->baseGame : BASEGAME;
	stem = profile != NULL && profile->officialPakStem != NULL
		? profile->officialPakStem : "pak";

	if ( Com_GameIsWolfET() && !FS_FilenameCompare( pak, va( "%s/mp_bin", base ) ) ) {
		return qtrue;
	}

	if ( Com_GameIsQuakeLive() && !FS_FilenameCompare( pak, va( "%s/pak00", base ) ) ) {
		return qtrue;
	}

	for ( i = 0; i < NUM_ID_PAKS; i++ ) {
		if ( !FS_FilenameCompare( pak, va( "%s/%s%d", base, stem, i ) ) ) {
			return qtrue;
		}
	}

	/* Team Arena belongs to Quake's base directory, so both profiles that use
	 * it keep refusing its numbered paks. RTCW and ET have no such pack. */
	if ( !Q_stricmp( base, BASEGAME ) ) {
		for ( i = 0; i < NUM_TA_PAKS; i++ ) {
			if ( !FS_FilenameCompare( pak, va( "%s/pak%d", BASETA, i ) ) ) {
				return qtrue;
			}
		}
	}

	/* Jedi Academy ships no mission pack, but its own rule refuses the same
	 * nine names there, so a server cannot offer them under that directory. */
	if ( Com_GameIsJKA() ) {
		for ( i = 0; i < NUM_ID_PAKS; i++ ) {
			if ( !FS_FilenameCompare( pak, va( "%s/%s%d", BASETA, stem, i ) ) ) {
				return qtrue;
			}
		}
	}

	/* Alice ships pak1 in two texture sizes and its voices in a pak per
	 * language -- pak1_small, pak1_large, pak4_english to pak4_spanish and
	 * pak5_dutch -- so a numbered pak with a suffix after an underscore is
	 * retail's too. */
	if ( Com_GameIsAlice() ) {
		char name[MAX_OSPATH];
		char *c;
		Q_strncpyz( name, pak, sizeof( name ) );
		for ( c = name; *c; ++c ) {
			if ( *c == '\\' ) {
				*c = '/';
			}
		}
		for ( i = 0; i < NUM_ID_PAKS; i++ ) {
			const char *prefix = va( "%s/%s%d_", base, stem, i );
			const size_t length = strlen( prefix );
			if ( strlen( name ) > length && !Q_stricmpn( name, prefix, (int)length ) ) {
				return qtrue;
			}
		}
	}

	return qfalse;
}


/*
================
FS_InvalidGameDir
return true if path is a reference to current directory or directory traversal
or a sub-directory
================
*/
qboolean FS_InvalidGameDir( const char *gamedir ) 
{
	if ( !strcmp( gamedir, "." ) || !strcmp( gamedir, ".." )
		|| strchr( gamedir, '/' ) || strchr( gamedir, '\\' ) ) {
		return qtrue;
	}

	return qfalse;
}


/*
================
FS_ComparePaks

----------------
dlstring == qtrue

Returns a list of pak files that we should download from the server. They all get stored
in the current gamedir and an FS_Restart will be fired up after we download them all.

The string is the format:

@remotename@localname [repeat]

static int		fs_numServerReferencedPaks;
static int		fs_serverReferencedPaks[MAX_REF_PAKS];
static char		*fs_serverReferencedPakNames[MAX_REF_PAKS];

----------------
dlstring == qfalse

we are not interested in a download string format, we want something human-readable
(this is used for diagnostics while connecting to a pure server)

================
*/
qboolean FS_ComparePaks( char *neededpaks, int len, qboolean dlstring ) {
	const searchpath_t	*sp;
	qboolean havepak;
	char *origpos = neededpaks;
	char pakName[MAX_OSPATH];
	const char *packExt;
	int i;

	if (!fs_numServerReferencedPaks)
		return qfalse; // Server didn't send any pack information along

	*neededpaks = '\0';

	for ( i = 0 ; i < fs_numServerReferencedPaks ; i++ )
	{
		// Ok, see if we have this pak file
		havepak = qfalse;
		Q_strncpyz( pakName, fs_serverReferencedPakNames[i], sizeof( pakName ) );
		packExt = FS_GetPackExtension( pakName );
		if ( packExt == NULL ) {
			packExt = ".pk3";
		} else {
			FS_StripPackExtension( pakName );
		}

		// never autodownload any of the profile's official paks
		if ( FS_OfficialPak( pakName ) ) {
			continue;
		}

		// Make sure the server cannot make us write to non-quake3 directories.
		if ( FS_CheckDirTraversal( fs_serverReferencedPakNames[i] ) ) {
			Com_Printf( "WARNING: Invalid download name %s\n", fs_serverReferencedPakNames[i] );
			continue;
		}

		for ( sp = fs_searchpaths ; sp ; sp = sp->next ) {
			if ( sp->pack && sp->pack->checksum == fs_serverReferencedPaks[i] ) {
				havepak = qtrue; // This is it!
				break;
			}
		}

		if ( !havepak && fs_serverReferencedPakNames[i] && *fs_serverReferencedPakNames[i] ) { 
			// Don't got it

      if (dlstring)
      {
		// We need this to make sure we won't hit the end of the buffer or the server could
		// overwrite non-pack files on clients by writing so much crap into neededpaks that
		// Q_strcat cuts off the extension.
	
		origpos += strlen(origpos);
	
        // Remote name
        Q_strcat( neededpaks, len, "@");
        Q_strcat( neededpaks, len, pakName );
        Q_strcat( neededpaks, len, packExt );

        // Local name
        Q_strcat( neededpaks, len, "@");
        // Do we have one with the same name?
        if ( FS_SV_FileExists( va( "%s%s", pakName, packExt ) ) )
        {
          char st[MAX_ZPATH];
          // We already have one called this, we need to download it to another name
          // Make something up with the checksum in it
          Com_sprintf( st, sizeof( st ), "%s.%08x%s", pakName, fs_serverReferencedPaks[i], packExt );
          Q_strcat( neededpaks, len, st );
        } else
        {
          Q_strcat( neededpaks, len, pakName );
          Q_strcat( neededpaks, len, packExt );
        }
        
        // Find out whether it might have overflowed the buffer and don't add this file to the
        // list if that is the case.
        if(strlen(origpos) + (origpos - neededpaks) >= len - 1)
	{
		*origpos = '\0';
		break;
	}
      }
      else
      {
        Q_strcat( neededpaks, len, pakName );
			  Q_strcat( neededpaks, len, packExt );
        // Do we have one with the same name?
        if ( FS_SV_FileExists( va( "%s%s", pakName, packExt ) ) )
        {
          Q_strcat( neededpaks, len, " (local pack exists with wrong checksum)");
        }
        Q_strcat( neededpaks, len, "\n");
      }
		}
	}

	if ( *neededpaks ) {
		return qtrue;
	}

	return qfalse; // We have them all
}


/*
================
FS_Shutdown

Frees all resources.
================
*/
void FS_Shutdown( qboolean closemfp )
{
	searchpath_t	*p, *next;
	int i;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_Shutdown" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );

	FS_FreeHeapFileBuffers();

	// close opened files
	if ( closemfp ) 
	{
		for ( i = 1; i < MAX_FILE_HANDLES; i++ )
		{
			if ( !fsh[i].handleFiles.file.v  )
				continue;

			FS_FCloseFile( i );
		}
	}

#ifdef DELAY_WRITECONFIG
	if ( fs_searchpaths )
	{
		Com_WriteConfiguration();
	}
#endif

#ifdef USE_PK3_CACHE
	FS_ResetCacheReferences();
#endif

	// free everything
	for( p = fs_searchpaths; p; p = next )
	{
		next = p->next;

		if ( p->pack )
		{
#ifdef USE_PK3_CACHE
#ifdef USE_HANDLE_CACHE
			if ( p->pack->next_h )
				FS_RemoveFromHandleList( p->pack );
#endif
#else
			FS_FreePak( p->pack );
#endif
			p->pack = NULL;
		}

		Z_Free( p );
	}

	// any FS_ calls will now be an error until reinitialized
	fs_searchpaths = NULL;
	fs_packFiles = 0;

	fs_pk3dirCount = 0;
	fs_packCount = 0;
	fs_dirCount = 0;

	Cmd_RemoveCommand( "path" );
	Cmd_RemoveCommand( "dir" );
	Cmd_RemoveCommand( "fdir" );
	Cmd_RemoveCommand( "touchFile" );
	Cmd_RemoveCommand( "which" );
	Cmd_RemoveCommand( "lsof" );
	Cmd_RemoveCommand( "fs_restart" );
}


/*
================
FS_ReorderPurePaks
NOTE TTimo: the reordering that happens here is not reflected in the cvars (\cvarlist *pak*)
  this can lead to misleading situations, see https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=540
================
*/
static void FS_ReorderPurePaks( void )
{
	searchpath_t *s;
	int i;
	searchpath_t **p_insert_index, // for linked list reordering
		**p_previous; // when doing the scan

	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );

	fs_reordered = qfalse;

	// only relevant when connected to pure server
	if ( !fs_numServerPaks )
		return;
	
	p_insert_index = &fs_searchpaths; // we insert in order at the beginning of the list 
	for ( i = 0 ; i < fs_numServerPaks ; i++ ) {
		p_previous = p_insert_index; // track the pointer-to-current-item
		for (s = *p_insert_index; s; s = s->next) {
			// the part of the list before p_insert_index has been sorted already
			if (s->pack && fs_serverPaks[i] == s->pack->checksum) {
				fs_reordered = qtrue;
				// move this element to the insert list
				*p_previous = s->next;
				s->next = *p_insert_index;
				*p_insert_index = s;
				// increment insert list
				p_insert_index = &s->next;
				break; // iterate to next server pack
			}
			p_previous = &s->next;
		}
	}
}


/*
================
FS_OwnerName
================
*/
static const char *FS_OwnerName( handleOwner_t owner ) 
{
	static const char *s[4]= { "SY", "QA", "CG", "UI" };
	if ( owner < H_SYSTEM || owner > H_Q3UI )
		return "??";
	return s[owner];
}


/*
================
FS_ListOpenFiles
================
*/
static void FS_ListOpenFiles_f( void ) {
	int i;
	fileHandleData_t *fh;
	fh = fsh;
	for ( i = 0; i < MAX_FILE_HANDLES; i++, fh++ ) {
		if ( !fh->handleFiles.file.v )
			continue;
		Com_Printf( "%2i %2s %s\n", i, FS_OwnerName(fh->owner), fh->name );
	}
}


/*
=====================
FS_LoadedPakPureChecksums
=====================
*/
static int fs_numPureChecksums;
static int fs_pureChecksum[ MAX_FOUND_FILES ];

static void FS_LoadedPakPureChecksums( void )
{
	const searchpath_t *search;

	fs_numPureChecksums = 0;
	for ( search = fs_searchpaths ; search ; search = search->next ) {
		if ( search->pack ) {
			if ( fs_numPureChecksums >= ARRAY_LEN( fs_pureChecksum ) ) {
				Com_DPrintf( "WARNING: pure checksums overflowed\n" );
				fs_numPureChecksums = 0;
				return;
			}
			fs_pureChecksum[ fs_numPureChecksums ] = search->pack->pure_checksum;
			fs_numPureChecksums++;
		}
	}
}


/*
================
FS_IsPureChecksum
================
*/
qboolean FS_IsPureChecksum( int sum )
{
	int i;

	if ( fs_numPureChecksums == 0 )
		return qtrue;
	
	for ( i = 0; i < fs_numPureChecksums; i++ )
		if ( fs_pureChecksum[i] == sum )
			return qtrue;

	return qfalse;
}


/*
================
FS_DefaultHomePath

Retail Windows uses <install>/<SteamID> for configuration and extracted native
modules. Other platforms retain their established user-data location. Command
line fs_homepath still wins because it is registered as an init cvar below.
================
*/
static const char *FS_DefaultHomePath( const char *basePath )
{
	const char *homePath;

#ifdef _WIN32
	if ( Com_GameIsQuakeLive() ) {
		homePath = Sys_QuakeLiveProfilePath( basePath );
		if ( homePath && homePath[0] ) {
			return homePath;
		}
	}
#endif

	homePath = Sys_DefaultHomePath();
	if ( homePath && homePath[0] ) {
		return homePath;
	}

	return basePath ? basePath : "";
}


/*
================
FS_Startup
================
*/
static void FS_Startup( void ) {
	const char *homePath;
	const char *steamPath;
	const char *defaultBasePath;
	qboolean scanWorkshopArchives;
	int i, start, end;

	Com_Printf( "----- FS_Startup -----\n" );

	fs_debug = Cvar_Get( "fs_debug", "0", 0 );
	Cvar_SetDescription( fs_debug, "Debugging tool for the filesystem. Run the game in debug mode. Prints additional information regarding read files into the console." );
	fs_copyfiles = Cvar_Get( "fs_copyfiles", "0", CVAR_INIT );
	Cvar_SetDescription( fs_copyfiles, "Whether or not to copy files when loading them into the game. Every file found in the cdpath will be copied over." );
	steamPath = Sys_SteamPath( Com_GameProfile()->id );
	defaultBasePath = Sys_DefaultBasePath();
	/* Match detection priority: a local installation wins over Steam discovery. */
	if ( !Com_GameManagerInstallationMatches( Com_GameProfile(),
		Com_ProbeGameProfileMarkers( defaultBasePath ) ) && steamPath && steamPath[0] ) {
		defaultBasePath = steamPath;
	}
	fs_basepath = Cvar_Get( "fs_basepath", defaultBasePath, CVAR_INIT | CVAR_PROTECTED | CVAR_PRIVATE );
	Cvar_SetDescription( fs_basepath, "Write-protected path to the selected game's installation folder." );
	fs_basegame = Cvar_Get( "fs_basegame", Com_GameProfile()->baseGame, CVAR_INIT | CVAR_PROTECTED );
	Cvar_SetDescription( fs_basegame, "Write-protected CVAR specifying the path to the base game(s) folder(s), separated by '/'." );
	/* Preserve Q3 search paths: discovery supplies its default basepath but does
	 * not mount a second installation over an explicitly chosen Q3 tree. */
	fs_steampath = Cvar_Get( "fs_steampath", Com_GameIsQuakeLive() && steamPath ? steamPath : "", CVAR_INIT | CVAR_PROTECTED | CVAR_PRIVATE );
	if ( !Com_GameIsQuakeLive() && fs_steampath->string[0] ) {
		Cvar_Set2( "fs_steampath", "", qtrue );
	}
	Cvar_SetDescription( fs_steampath, "Additional Quake Live Steam installation search path; Q3 discovery supplies fs_basepath only." );
	fs_skipWorkshop = Cvar_Get( "fs_skipWorkshop", "0", CVAR_INIT );
	Cvar_SetDescription( fs_skipWorkshop, "Skip mounting registered Steam Workshop content." );

	/* parse fs_basegame cvar */
	if ( basegame_cnt == 0 || Q_stricmp( basegame, fs_basegame->string ) ) {
		Q_strncpyz( basegame_str, fs_basegame->string, sizeof( basegame_str ) );
		basegame_cnt = Com_Split( basegame_str, basegames, ARRAY_LEN( basegames ), '/' );
		/* set up basegame on last item from the list */
		basegame = basegames[0];
		for ( i = 1; i < basegame_cnt; i++ ) {
			if ( *basegames[i] != '\0' ) {
				basegame = basegames[i];
			}
		}
		/* change fs_basegame cvar to last item */
		Cvar_Set( "fs_basegame", basegame );
	}

	if ( fs_basegame->string[0] == '\0' || *basegame == '\0' || basegame_cnt == 0 )
		Com_Error( ERR_FATAL, "* fs_basegame is not set *" );

#ifndef USE_HANDLE_CACHE
	fs_locked = Cvar_Get( "fs_locked", "0", CVAR_INIT );
	Cvar_SetDescription( fs_locked, "Set file handle policy for pack archives:\n"
		" 0 - release after use, unlimited number of pack files can be loaded\n"
		" 1 - keep file handles locked, more consistent, total pack count limited to ~1k-4k\n" );
#endif

	homePath = FS_DefaultHomePath( fs_basepath->string );

	fs_homepath = Cvar_Get( "fs_homepath", homePath, CVAR_INIT | CVAR_PROTECTED | CVAR_PRIVATE );
	Cvar_SetDescription( fs_homepath, "Directory to store user configuration and downloaded files." );
	Com_Printf( "%s filesystem: install '%s', home '%s'\n",
		Com_GameProfile()->displayName, fs_basepath->string, fs_homepath->string );

	fs_gamedirvar = Cvar_Get( "fs_game", "", CVAR_INIT | CVAR_SYSTEMINFO );
	Cvar_CheckRange( fs_gamedirvar, NULL, NULL, CV_FSPATH );
	Cvar_SetDescription( fs_gamedirvar, "Specify an alternate mod directory and run the game with this mod." );

	if ( FS_IsBaseGame( fs_gamedirvar->string ) ) {
		Cvar_ForceReset( "fs_game" );
	}

	fs_excludeReference = Cvar_Get( "fs_excludeReference", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( fs_excludeReference,
		"Exclude specified pak files from download list on client side.\n"
		"Format is <moddir>/<pakname> (without the archive suffix), you may list multiple entries separated by space." );

	start = Sys_Milliseconds();

#ifdef USE_PK3_CACHE
#ifdef USE_PK3_CACHE_FILE
	FS_LoadCache();
#endif
#endif

	/* Retail checks the exact normal base marker before either Workshop skip
	 * gate.  Missing-base roots remain available for loose files, but their
	 * archives cannot establish or replace retail base identity. */
	scanWorkshopArchives = qfalse;
	if ( Com_GameProfile()->supportsWorkshop ) {
		scanWorkshopArchives = FS_HasTrustedBasePakOnDisk();
		if ( !scanWorkshopArchives ) {
			Com_Printf( "WARNING: Skipping Workshop PK3s since %s doesn't exist.\n",
				Com_GameProfile()->basePakName );
		}
		FS_AddWorkshopDirectories( scanWorkshopArchives );
	}

	// add search path elements in reverse priority order
	if ( fs_steampath->string[0] && Q_stricmp( fs_steampath->string, fs_basepath->string ) ) {
		// handle multiple basegames:
		for (i = 0; i < basegame_cnt; i++) {
			FS_AddGameDirectory( fs_steampath->string, basegames[i] );
		}
	}

	if (fs_basepath->string[0]) {
		// handle multiple basegames:
		for (i = 0; i < basegame_cnt; i++) {
			FS_AddGameDirectory( fs_basepath->string, basegames[i] );
		}
	}

#ifdef __APPLE__
	fs_apppath = Cvar_Get( "fs_apppath", Sys_DefaultAppPath(), CVAR_INIT | CVAR_PROTECTED );
	// Make MacOSX also include the base path included with the .app bundle
	if ( fs_apppath->string[0] ) {
		// handle multiple basegames:
		for ( i = 0; i < basegame_cnt; i++ ) {
			FS_AddGameDirectory( fs_apppath->string, basegames[i] );
		}
	}
#endif

	// fs_homepath is somewhat particular to *nix systems, only add if relevant
	// NOTE: same filtering below for mods and basegame
	if ( fs_homepath->string[0] && Q_stricmp( fs_homepath->string, fs_basepath->string ) ) {
		// handle multiple basegames:
		for ( i = 0; i < basegame_cnt; i++ ) {
			FS_AddGameDirectory( fs_homepath->string, basegames[i] );
		}
	}

	// check for additional game folder for mods
	if ( fs_gamedirvar->string[0] != '\0' && !FS_IsBaseGame( fs_gamedirvar->string ) ) {
		if ( fs_steampath->string[0] != '\0' && Q_stricmp( fs_steampath->string, fs_basepath->string ) ) {
			FS_AddGameDirectory( fs_steampath->string, fs_gamedirvar->string );
		}
		if ( fs_basepath->string[0] != '\0' ) {
			FS_AddGameDirectory( fs_basepath->string, fs_gamedirvar->string );
		}
		if ( fs_homepath->string[0] != '\0' && Q_stricmp( fs_homepath->string, fs_basepath->string ) ) {
			FS_AddGameDirectory( fs_homepath->string, fs_gamedirvar->string );
		}
	}

	// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=506
	// reorder the pure pk3 files according to server order
	FS_ReorderPurePaks();

	// get the pure checksums of the pk3 files loaded by the server
	FS_LoadedPakPureChecksums();

	end = Sys_Milliseconds();

	Com_ReadCDKey( basegame );
	if ( !FS_IsBaseGame( fs_gamedirvar->string ) ) {
		Com_AppendCDKey( fs_gamedirvar->string );
	}

	// add our commands
	Cmd_AddCommand( "path", FS_Path_f );
	Cmd_AddCommand( "dir", FS_Dir_f );
	Cmd_AddCommand( "fdir", FS_NewDir_f );
	Cmd_AddCommand( "touchFile", FS_TouchFile_f );
	Cmd_AddCommand( "lsof", FS_ListOpenFiles_f );
 	Cmd_AddCommand( "which", FS_Which_f );
	Cmd_SetCommandCompletionFunc( "which", FS_CompleteFileName );
	Cmd_AddCommand( "fs_restart", FS_Reload );

	// print the current search paths
	//FS_Path_f();
	Com_Printf( "...loaded in %i milliseconds\n", end - start );

	Com_Printf( "----------------------\n" );
	Com_Printf( "%d files in %d pk3 files\n", fs_packFiles, fs_packCount );

	fs_gamedirvar->modified = qfalse; // We just loaded, it's not modified

	// check original q3a files
	if ( FS_IsBaseGame( BASEGAME ) || FS_IsBaseGame( BASEDEMO ) ) {
		FS_CheckIdPaks();
	}

#ifdef FS_MISSING
	if (missingFiles == NULL) {
		missingFiles = Sys_FOpen( "\\missing.txt", "ab" );
	}
#endif

#ifdef USE_PK3_CACHE
	FS_FreeUnusedCache();
#ifdef USE_PK3_CACHE_FILE
	FS_SaveCache();
#endif
#endif
}


static void FS_PrintSearchPaths( void )
{
	const searchpath_t *path = fs_searchpaths;

	Com_Printf( "\nSearch paths:\n" );

	while ( path )
	{
		if ( path->dir && path->policy == DIR_STATIC )
			Com_Printf( " * %s\n", path->dir->path );

		path = path->next;
	}
}


/*
===================
FS_CheckIdPaks

Accepts retail Quake Live's pak00.pk3 marker. Legacy Quake III paks keep their
existing checksum guard for compatibility builds using those assets.
===================
*/
static qboolean FS_HasQuakeLiveBasePak( void )
{
	const searchpath_t *path;

	for ( path = fs_searchpaths; path; path = path->next )
	{
		if ( !path->pack )
			continue;

		if ( path->pack->workshopItemId == 0
			&& !Q_stricmpn( path->pack->pakGamename, BASEGAME, MAX_OSPATH )
			&& !Q_stricmpn( path->pack->pakBasename, "pak00", MAX_OSPATH ) )
		{
			return qtrue;
		}
	}

	return qfalse;
}


static void FS_CheckIdPaks( void )
{
	const searchpath_t *path;
	const char* pakBasename;
	qboolean founddemo = qfalse;
	unsigned foundPak = 0;
	const unsigned requiredPaks = Com_Q3RequiredPakMask( com_protocol->integer );

	if ( Com_GameIsQuake3IHV() ) {
		/* IHV ships loose BSP43 data and root-level API 4 libraries. Its
		 * installation evidence cannot be replaced by a retail pak checksum. */
		if ( !Com_GameManagerInstallationMatches( Com_GameProfile(),
			Com_ProbeGameProfileMarkers( fs_basepath->string ) ) ) {
			Com_Error( ERR_FATAL, "Invalid IHV installation in %s: expected its native modules, default.cfg and BSP43 maps",
				fs_basepath->string );
		}
		return;
	}

	if ( Com_GameIsQ3Test() ) {
		/* The release was pinned from this same evidence before startup; it
		 * must still be there, not replaced by another release's. */
		if ( Com_Q3TestDetectRelease( fs_basepath->string ) != Com_Q3TestRelease()->id ) {
			Com_Error( ERR_FATAL, "Invalid Q3Test %s installation in %s: expected its native modules and demoq3/pak0.pk3",
				Com_Q3TestRelease()->version, fs_basepath->string );
		}
		return;
	}

	if ( Com_GameIsQuakeLive() ) {
		if ( FS_HasQuakeLiveBasePak() ) {
			return;
		}

		FS_PrintSearchPaths();
		Com_Error( ERR_FATAL,
			"\n*** Quake Live pak00.pk3 is missing from %s; "
			"fnTech3 will not start the Quake Live profile with Quake III assets ***",
			fs_basepath->string );
	}

	for ( path = fs_searchpaths; path; path = path->next )
	{
		if ( !path->pack )
			continue;

		pakBasename = path->pack->pakBasename;

		if(!Q_stricmpn( path->pack->pakGamename, BASEDEMO, MAX_OSPATH )
		   && !Q_stricmpn( pakBasename, "pak0", MAX_OSPATH ))
		{
			founddemo = qtrue;

			if( path->pack->checksum == DEMO_PAK0_CHECKSUM )
			{
				Com_Printf( "\n\n"
						"**************************************************\n"
						"WARNING: It looks like you're using pak0.pk3\n"
						"from the demo. This may work fine, but it is not\n"
						"guaranteed or supported.\n"
						"**************************************************\n\n\n" );
			}
		}

		else if(!Q_stricmpn( path->pack->pakGamename, BASEGAME, MAX_OSPATH )
			&& strlen(pakBasename) == 4 && !Q_stricmpn( pakBasename, "pak", 3 )
			&& pakBasename[3] >= '0' && pakBasename[3] <= '8')
		{
			if( (unsigned int)path->pack->checksum != pak_checksums[pakBasename[3]-'0'] &&
				!Com_Q3PointPakChecksum( com_protocol->integer, pakBasename[3]-'0', path->pack->checksum ) )
			{
				FS_PrintSearchPaths();

				if(pakBasename[3] == '0')
				{
					Com_Printf("\n\n"
						"**************************************************\n"
						"ERROR: pak0.pk3 is present but its checksum (%u)\n"
						"is not correct. Please re-copy pak0.pk3 from your\n"
						"legitimate Quake III CDROM.\n"
						"**************************************************\n\n\n",
						path->pack->checksum );
				}
				else
				{
					Com_Printf("\n\n"
						"**************************************************\n"
						"ERROR: pak%d.pk3 is present but its checksum (%u)\n"
						"is not correct. Please re-install legacy Quake III Arena \n"
						"Point Release v1.32 pk3 files\n"
						"**************************************************\n\n\n",
						pakBasename[3]-'0', path->pack->checksum );
				}
				Com_Error(ERR_FATAL, "\n* You need to install correct retail Quake Live or legacy Quake III Arena files in order to play *");
			}

			foundPak |= 1<<(pakBasename[3]-'0');
		}
	}

	if(!founddemo && (foundPak & requiredPaks) != requiredPaks )
	{
		FS_PrintSearchPaths();

		if( (foundPak & requiredPaks) != requiredPaks )
		{
			Com_Printf("\n\n"
			"Legacy Quake III Point Release files are missing.\n");
		}

		Com_Printf("\n\nCheck that fs_basepath points at your %s install "
			"and that every file in the %s directory is present and readable.\n",
			Com_GameProfile()->displayName, BASEGAME);

		if(!fs_gamedirvar->string[0]
		|| !Q_stricmp( fs_gamedirvar->string, BASEGAME )
		|| !Q_stricmp( fs_gamedirvar->string, BASETA ))
			Com_Error(ERR_FATAL, "\n*** you need a valid %s installation in order to play ***",
				Com_GameProfile()->displayName);
	}
}


/*
=====================
FS_LoadedPakChecksums

Returns a space separated string containing the checksums of all loaded pk3 files.
Servers with sv_pure set will get this string and pass it to clients.
=====================
*/
const char *FS_LoadedPakChecksums( qboolean *overflowed ) {
	static char	info[BIG_INFO_STRING];
	const searchpath_t *search;
	char buf[ 32 ];
	char *s, *max;
	int len;

	s = info;
	info[0] = '\0';
	max = &info[sizeof(info)-1];
	*overflowed = qfalse;

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		// is the element a pak file?
		if ( !search->pack )
			continue;

		if ( search->pack->exclude )
			continue;

		if ( info[0] )
			len = sprintf( buf, " %i", search->pack->checksum );
		else
			len = sprintf( buf, "%i", search->pack->checksum );

		if ( s + len > max ) {
			*overflowed = qtrue;
			break;
		}

		s = Q_stradd( s, buf );
	}

	return info;
}


/*
=====================
FS_LoadedPakNames

Returns a space separated string containing the names of all loaded pk3 files.
Servers with sv_pure set will get this string and pass it to clients.
=====================
*/
#ifndef DEDICATED
const char *FS_LoadedPakNames( void ) {
	static char	info[BIG_INFO_STRING];
	const searchpath_t *search;
	const char *packExt;
	char *s, *max;
	int len;

	s = info;
	info[0] = '\0';
	max = &info[sizeof(info)-1];

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		// is the element a pak file?
		if ( !search->pack )
			continue;

		if ( search->pack->exclude )
			continue;

		packExt = search->pack->format == PACK_FORMAT_PAK ? ".pak" : "";
		len = (int)strlen( search->pack->pakBasename ) + (int)strlen( packExt );
		if ( info[0] )
			len++;

		if ( s + len > max )
			break;

		if ( info[0] )
			s = Q_stradd( s, " " );

		s = Q_stradd( s, search->pack->pakBasename );
		s = Q_stradd( s, packExt );
	}

	return info;
}
#endif


/*
=====================
FS_LoadedPakPureNames

Returns a space separated "gamedir/basename" name for every loaded pk3, in the
same order and with the same exclusions as FS_LoadedPakChecksums. RTCW and ET
clients store these names next to the checksums they receive, so their servers
must publish both. Available in dedicated builds, unlike the console-only
FS_LoadedPakNames.
=====================
*/
const char *FS_LoadedPakPureNames( qboolean *overflowed ) {
	static char	info[BIG_INFO_STRING];
	const searchpath_t *search;
	const char *packExt;
	char *s, *max;
	int len;

	s = info;
	info[0] = '\0';
	max = &info[sizeof(info)-1];
	if ( overflowed )
		*overflowed = qfalse;

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		if ( !search->pack )
			continue;

		if ( search->pack->exclude )
			continue;

		packExt = search->pack->format == PACK_FORMAT_PAK ? ".pak" : "";
		len = (int)strlen( search->pack->pakGamename ) + 1
			+ (int)strlen( search->pack->pakBasename ) + (int)strlen( packExt );
		if ( info[0] )
			len++;

		if ( s + len > max ) {
			if ( overflowed )
				*overflowed = qtrue;
			break;
		}

		if ( info[0] )
			s = Q_stradd( s, " " );

		s = Q_stradd( s, search->pack->pakGamename );
		s = Q_stradd( s, "/" );
		s = Q_stradd( s, search->pack->pakBasename );
		s = Q_stradd( s, packExt );
	}

	return info;
}


/*
=====================
FS_ReferencedPakChecksums

Returns a space separated string containing the checksums of all referenced pk3 files.
The server will send this to the clients so they can check which files should be auto-downloaded. 
=====================
*/
const char *FS_ReferencedPakChecksums( void ) {
	static char	info[BIG_INFO_STRING];
	const searchpath_t *search;

	info[0] = '\0';

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		// is the element a pak file?
		if ( search->pack ) {
			if ( search->pack->exclude ) {
				continue;
			}
			if ( search->pack->referenced || !FS_IsBaseGame( search->pack->pakGamename ) ) {
				Q_strcat( info, sizeof( info ), va( "%i ", search->pack->checksum ) );
			}
		}
	}

	return info;
}


/*
============================
FS_ReferencedWorkshopItems

Returns exact, numerically de-duplicated Workshop item IDs for referenced
archives in filesystem search order.  Retail QL publishes a trailing space.
============================
*/
const char *FS_ReferencedWorkshopItems( void )
{
	static char info[BIG_INFO_STRING];
	uint64_t seen[MAX_WORKSHOP_INSTALLS];
	const searchpath_t *search;
	int seenCount;
	int i;
	char itemText[32];

	info[0] = '\0';
	seenCount = 0;

	for ( search = fs_searchpaths; search != NULL; search = search->next ) {
		uint64_t itemId;
		qboolean duplicate;

		if ( search->pack == NULL || search->pack->referenced == 0 ) {
			continue;
		}

		itemId = search->pack->workshopItemId;
		if ( itemId == 0 ) {
			continue;
		}

		duplicate = qfalse;
		for ( i = 0; i < seenCount; i++ ) {
			if ( seen[i] == itemId ) {
				duplicate = qtrue;
				break;
			}
		}
		if ( duplicate ) {
			continue;
		}

		if ( seenCount >= ARRAY_LEN( seen ) ) {
			break;
		}
		seen[seenCount++] = itemId;

		Com_sprintf( itemText, sizeof( itemText ), "%llu ", (unsigned long long)itemId );
		if ( strlen( info ) + strlen( itemText ) >= sizeof( info ) ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: referenced Workshop item list is too long.\n" );
			break;
		}
		Q_strcat( info, sizeof( info ), itemText );
	}

	return info;
}


/*
=====================
FS_ReferencedPakPureChecksums

Returns a space separated string containing the pure checksums of all referenced pk3 files.
Servers with sv_pure set will get this string back from clients for pure validation 

The legacy VM string has a specific order, "cgame ui @ ref1 ref2 ref3 ...".
QL native pure validation prefixes the cgamex86.dll pak checksum in
CL_SendPureChecksums, and normally reaches this helper with native modules as
general references rather than cgame/ui qvm must-have slots.
=====================
*/
static char *FS_AddPureChecksumToken( char *position, const char *end,
	const char *token ) {
	if ( strlen( token ) > (size_t)( end - position ) ) {
		return NULL;
	}
	return Q_stradd( position, token );
}

const char *FS_ReferencedPakPureChecksums( int maxlen ) {
	static char	info[ MAX_STRING_CHARS*2 ];
	char *s, *max;
	const searchpath_t	*search;
	int nFlags, numPaks, checksum;
	qboolean referencesOnly;

	if ( maxlen < 0 ) {
		maxlen = 0;
	} else if ( maxlen >= (int)sizeof( info ) ) {
		maxlen = (int)sizeof( info ) - 1;
	}
	max = info + maxlen;
	s = info;
	*s = '\0';
	if ( Com_GameProfile()->pureProof == COM_PURE_PROOF_UNAVAILABLE ) {
		Com_Printf( S_COLOR_YELLOW "Pure-server verification is unavailable for %s\n", Com_GameProfile()->key );
		return info;
	}

	checksum = fs_checksumFeed;
	numPaks = 0;
	// Medal of Honor sends its general references with no delimiter
	referencesOnly = Com_GameProfile()->pureProof == COM_PURE_PROOF_MOHAA_REFERENCES ? qtrue : qfalse;
	for ( nFlags = Com_GameProfile()->pureProof == COM_PURE_PROOF_QL_NATIVE || referencesOnly ?
		FS_GENERAL_REF : FS_CGAME_REF; nFlags; nFlags = nFlags >> 1 ) {
		if ( ( nFlags & FS_GENERAL_REF ) && !referencesOnly ) {
			// add a delimiter between must haves and general refs
			s = FS_AddPureChecksumToken( s, max, "@ " );
			if ( !s ) {
				goto overflow;
			}
		}
		for ( search = fs_searchpaths ; search ; search = search->next ) {
			// is the element a pak file and has it been referenced based on flag?
			if ( search->pack && (search->pack->referenced & nFlags)) {
				s = FS_AddPureChecksumToken( s, max, va( "%i ", search->pack->pure_checksum ) );
				if ( !s ) {
					goto overflow;
				}
				if ( nFlags & (FS_CGAME_REF | FS_UI_REF) ) {
					break;
				}
				checksum ^= search->pack->pure_checksum;
				numPaks++;
			}
		}
	}

	// last checksum is the encoded number of referenced pk3s
	checksum ^= numPaks;
	s = FS_AddPureChecksumToken( s, max, va( "%i ", checksum ) );
	if ( !s ) {
		goto overflow;
	}
	
	return info;

overflow:
	// A truncated token list can accidentally form a different valid proof.
	// Report failure to the caller instead of emitting any partial command.
	info[0] = '\0';
	Com_Printf( S_COLOR_YELLOW "WARNING: pure checksum list exceeds %i bytes\n", maxlen );
	return info;
}


/*
=====================
FS_ExcludeReference
=====================
*/
qboolean FS_ExcludeReference( void ) {
	const searchpath_t *search;
	const char *pakName;
	int i, nargs;
	qboolean x;

	if ( fs_excludeReference->string[0] == '\0' )
		return qfalse;

	Cmd_TokenizeStringIgnoreQuotes( fs_excludeReference->string );
	nargs = Cmd_Argc();
	x = qfalse;

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		if ( search->pack ) {
			if ( !search->pack->referenced ) {
				continue;
			}
			pakName = va( "%s/%s", search->pack->pakGamename, search->pack->pakBasename );
			for ( i = 0; i < nargs; i++ ) {
				if ( Q_stricmp( Cmd_Argv( i ), pakName ) == 0 ) {
					search->pack->exclude = qtrue;
					x = qtrue;
					break;
				}
			}
		}
	}

	return x;
}


/*
=====================
FS_ReferencedPakNames

Returns a space separated string containing the names of all referenced pk3 files.
The server will send this to the clients so they can check which files should be auto-downloaded. 
=====================
*/
const char *FS_ReferencedPakNames( void ) {
	static char	info[BIG_INFO_STRING];
	const searchpath_t *search;
	const char *pakName;
	const char *packExt;
	info[0] = '\0';

	// we want to return ALL pk3's from the fs_game path
	// and referenced one's from baseq3
	for ( search = fs_searchpaths ; search ; search = search->next ) {
		// is the element a pak file?
		if ( search->pack ) {
			if ( search->pack->exclude ) {
				continue;
			}
			if ( search->pack->referenced || !FS_IsBaseGame( search->pack->pakGamename ) ) {
				packExt = search->pack->format == PACK_FORMAT_PAK ? ".pak" : "";
				pakName = va( "%s/%s%s", search->pack->pakGamename, search->pack->pakBasename, packExt );
				if ( *info != '\0' ) {
					Q_strcat( info, sizeof( info ), " " );
				}
				Q_strcat( info, sizeof( info ), pakName );
			}
		}
	}

	return info;
}


/*
=====================
FS_ClearPakReferences
=====================
*/
void FS_ClearPakReferences( int flags ) {
	const searchpath_t *search;

	if ( !flags ) {
		flags = -1;
	}
	for ( search = fs_searchpaths; search; search = search->next ) {
		// is the element a pak file and has it been referenced?
		if ( search->pack ) {
			search->pack->referenced &= ~flags;
		}
	}
}


/*
=====================
FS_ApplyDirPolicy

Set access rights for non-regular (pk3dir) directories
=====================
*/
static void FS_SetDirPolicy( dirPolicy_t policy ) {
	searchpath_t	*search;

	for ( search = fs_searchpaths ; search ; search = search->next ) {
		if ( search->dir && search->policy != DIR_STATIC ) {
			search->policy = policy;
		}
	}
}


/*
=====================
FS_PureServerSetLoadedPaks

If the string is empty, all data sources will be allowed.
If not empty, only pk3 files that match one of the space
separated checksums will be checked for files, with the
exception of .cfg and .dat files.
=====================
*/
void FS_PureServerSetLoadedPaks( const char *pakSums, const char *pakNames ) {
	searchpath_t	*search;
	int		i, c, d;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_PureServerSetLoadedPaks" );
#endif
	// Invalidate and drain FS readers before mutating pure rules, including
	// when the pure list changes without triggering FS_Restart.
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );

	Cmd_TokenizeString( pakSums );

	c = Cmd_Argc();
	if ( c > ARRAY_LEN( fs_serverPaks ) ) {
		c = ARRAY_LEN( fs_serverPaks );
	}
	// Ritual's engines keep the first 64 (alice.exe 0x0043e426, fakk2.exe 1.02
	// 0x00432516): a pak past them is not on the list.
	if ( Com_GameIsRitual() && c > 64 ) {
		c = 64;
	}

	fs_numServerPaks = c;

	FS_SetDirPolicy( c ? DIR_DENY : DIR_ALLOW );

	for ( i = 0 ; i < c ; i++ ) {
		fs_serverPaks[i] = atoi( Cmd_Argv( i ) );
	}

	if ( fs_numServerPaks ) {
		Com_DPrintf( "Connected to a pure server.\n" );
		// Nothing is read from a pak the server does not list while its list
		// is in force, so such a pak's references were made before the list
		// arrived -- by the menus between two connections, say, when the new
		// gamestate needs no filesystem restart. Naming that pak in the pure
		// proof would have the client dropped as unpure.
		for ( search = fs_searchpaths ; search ; search = search->next ) {
			if ( search->pack && !FS_PakIsPure( search->pack ) ) {
				search->pack->referenced = 0;
			}
		}
	}
	else
	{
		if ( fs_reordered )
		{
			// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=540
			// force a restart to make sure the search order will be correct
			Com_DPrintf( "FS search reorder is required\n" );
			FS_Restart( fs_checksumFeed );
			return;
		}
	}

	for ( i = 0 ; i < ARRAY_LEN( fs_serverPakNames ) ; i++ ) {
		if ( fs_serverPakNames[i] ) {
			Z_Free( fs_serverPakNames[i] );
		}
		fs_serverPakNames[i] = NULL;
	}

	if ( pakNames && *pakNames ) {
		Cmd_TokenizeString( pakNames );

		d = Cmd_Argc();
		if ( d > ARRAY_LEN( fs_serverPakNames ) ) {
			d = ARRAY_LEN( fs_serverPakNames );
		}

		for ( i = 0 ; i < d ; i++ ) {
			fs_serverPakNames[i] = FS_CopyString( Cmd_Argv( i ) );
		}
	}

	if ( fs_searchpaths ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	}
}


/*
=====================
FS_PureServerSetReferencedPaks

The checksums and names of the pk3 files referenced at the server
are sent to the client and stored here. The client will use these
checksums to see if any pk3 files need to be auto-downloaded. 
=====================
*/
void FS_PureServerSetReferencedPaks( const char *pakSums, const char *pakNames ) {
	int		i, c, d = 0;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "FS_PureServerSetReferencedPaks" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_FS );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_FS );

	Cmd_TokenizeString( pakSums );

	c = Cmd_Argc();
	if ( c > ARRAY_LEN( fs_serverReferencedPaks ) ) {
		c = ARRAY_LEN( fs_serverReferencedPaks );
	}

	for ( i = 0 ; i < c ; i++ ) {
		fs_serverReferencedPaks[i] = atoi( Cmd_Argv( i ) );
	}

	for ( i = 0 ; i < ARRAY_LEN( fs_serverReferencedPakNames ); i++ ) {
		if ( fs_serverReferencedPakNames[i] )
			Z_Free( fs_serverReferencedPakNames[i] );
		fs_serverReferencedPakNames[i] = NULL;
	}

	if ( pakNames && *pakNames ) {
		Cmd_TokenizeString( pakNames );

		d = Cmd_Argc();

		if ( d > c )
			d = c;

		for ( i = 0 ; i < d ; i++ ) {

			// Too long pak name may lose its extension during further processing
			if ( strlen( Cmd_Argv( i ) ) >= MAX_OSPATH-13 ) // + ".00000000.pk3"
				Com_Error( ERR_DROP, "Referenced pak name is too long: %s", Cmd_Argv( i ) );

			fs_serverReferencedPakNames[i] = FS_CopyString( Cmd_Argv( i ) );
		}
	}

	// ensure that there are as many checksums as there are pak names.
	if ( d < c )
		c = d;

	fs_numServerReferencedPaks = c;	

	if ( fs_searchpaths ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
	}
}


/*
================
FS_InitFilesystem

Called only at initial startup, not when the filesystem
is resetting due to a game change
================
*/
void FS_InitFilesystem( void ) {
	// allow command line parms to override our defaults
	// we have to specially handle this, because normal command
	// line variable sets don't happen until after the filesystem
	// has already been initialized
	Com_StartupVariable( "fs_basepath" );
	Com_StartupVariable( "fs_homepath" );
	Com_StartupVariable( "fs_game" );
	Com_StartupVariable( "fs_basegame" );
	Com_StartupVariable( "fs_copyfiles" );
	Com_StartupVariable( "fs_restrict" );
#ifndef USE_HANDLE_CACHE
	Com_StartupVariable( "fs_locked" );
#endif

#ifdef _WIN32
 	_setmaxstdio( 2048 );
#endif

	// try to start up normally
	FS_Restart( 0 );
}


/*
================
FS_Restart
================
*/
void FS_Restart( int checksumFeed ) {

	// last valid game folder used
	static char lastValidBase[MAX_OSPATH];
	static char lastValidGame[MAX_OSPATH];

	static qboolean execConfig = qfalse;

	// free anything we currently have loaded
	FS_Shutdown( qfalse );

	// set the checksum feed
	fs_checksumFeed = checksumFeed;

	// try to start up normally
	FS_Startup();

	// A mod owns its delta widths. Reload both tables on every search-path
	// transition, including removal of an override when returning to base.
	if ( Com_GameIsJKAMP() ) {
		void *entityFields = NULL, *playerFields = NULL;
		const int entityBytes = FS_ReadFile( "ext_data/MP/netf_overrides.txt", &entityFields );
		const int playerBytes = FS_ReadFile( "ext_data/MP/psf_overrides.txt", &playerFields );
		const qboolean valid = MSG_SetJKAFieldOverrides(
			(const char *)entityFields, entityBytes > 0 ? (size_t)entityBytes : 0,
			(const char *)playerFields, playerBytes > 0 ? (size_t)playerBytes : 0 );
		if ( entityFields ) FS_FreeFile( entityFields );
		if ( playerFields ) FS_FreeFile( playerFields );
		if ( !valid ) Com_Error( ERR_DROP, "Invalid Jedi Academy delta field override file" );
	}

	// if we can't find default.cfg, assume that the paths are
	// busted and error out now, rather than getting an unreadable
	// graphics screen when the font fails to load
	if ( FS_ReadFile( "default.cfg", NULL ) <= 0 ) {
		// this might happen when connecting to a pure server not using BASEGAME/pak00.pk3
		// (for instance a TA demo server)
		if (lastValidBase[0]) {
			FS_PureServerSetLoadedPaks("", "");
			Cvar_Set( "fs_basepath", lastValidBase );
			Cvar_Set( "fs_game", lastValidGame );
			lastValidBase[0] = '\0';
			lastValidGame[0] = '\0';
			Cvar_Set( "fs_restrict", "0" );
			execConfig = qtrue;
			FS_Restart( checksumFeed );
			Com_Error( ERR_DROP, "Invalid game folder" );
			return;
		}
		Com_Error( ERR_FATAL, "Couldn't load default.cfg" );
	}

	if ( Q_stricmp(fs_gamedirvar->string, lastValidGame) && execConfig ) {
		if ( !Com_GameIsQuakeLive() ) {
			// Local-config profiles reload their selected mod's own config.
			if ( !Com_SafeMode() ) {
				Cbuf_AddText( va( "exec %s\n", Com_ConfigFile() ) );
			}
		} else {
			// QL reapplies profile-global settings after a mod transition.
			if ( !Com_SafeMode() ) {
				if ( FS_ProfileConfigExists( QL_CONFIG_HARDWARE_FILE ) ) {
					Cbuf_AddText( "execq " QL_CONFIG_HARDWARE_FILE "\n" );
				} else {
					Cbuf_AddText( "execq " Q3CONFIG_CFG "\n" );
				}
			}
#ifndef DEDICATED
			Cbuf_AddText( "execq " QL_CONFIG_REPLICATE_FILE "\n" );
#endif
		}
	}
	execConfig = qfalse;

	Q_strncpyz( lastValidBase, fs_basepath->string, sizeof( lastValidBase ) );
	Q_strncpyz( lastValidGame, fs_gamedirvar->string, sizeof( lastValidGame ) );

	/* Any successful search-path transition can add or remove arena, factory,
	 * and map-pool sources (game switches, pure reorder, downloads, or Workshop
	 * snapshots). The server-side hook is a no-op until its registries exist. */
	SV_FactoryRefreshMountedContent();

	Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
}


/*
=================
FS_Reload
=================
*/
void FS_Reload( void ) 
{
	FS_Restart( fs_checksumFeed );
}


/*
=================
FS_ChecksumFeed

The feed the filesystem last restarted with, for a gamestate that carries none.
=================
*/
int FS_ChecksumFeed( void )
{
	return fs_checksumFeed;
}


/*
=================
FS_ConditionalRestart
restart if necessary
=================
*/
qboolean FS_ConditionalRestart( int checksumFeed, qboolean clientRestart )
{
	if ( fs_gamedirvar->modified )
	{
		Com_GameRestart( checksumFeed, clientRestart );
		return qtrue;
	}
	else if ( checksumFeed != fs_checksumFeed )
	{
		FS_Restart( checksumFeed );
		return qtrue;
	}
	else if( fs_numServerPaks && !fs_reordered ) 
	{
		FS_ReorderPurePaks();
		/* The checksum feed can remain unchanged while pure-server ordering
		 * changes which mounted factory source wins. */
		SV_FactoryRefreshMountedContent();
		if ( fs_searchpaths ) {
			Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
		}
	}
	
	return qfalse;
}


/*
========================================================================================

Handle based file calls for virtual machines

========================================================================================
*/

int	FS_FOpenFileByMode( const char *qpath, fileHandle_t *f, fsMode_t mode ) {
	int		r;
	qboolean	sync;
	fileHandleData_t *fhd;

	if ( !qpath || !*qpath ) {
		if ( f ) 
			*f = FS_INVALID_HANDLE;
		return -1;
	}

	r = 0;	// file size
	sync = qfalse;

	switch( mode ) {
	case FS_READ:
		r = FS_FOpenFileRead( qpath, f, qtrue );
		break;
	case FS_WRITE:
		if ( f == NULL )
			return -1;
		*f = FS_FOpenFileWrite( qpath );
		break;
	case FS_APPEND_SYNC:
		sync = qtrue;
	case FS_APPEND:
		if ( f == NULL )
			return -1;
		*f = FS_FOpenFileAppend( qpath );
		break;
	default:
		Com_Error( ERR_FATAL, "FSH_FOpenFile: bad mode %i", mode );
		return -1;
	}

	if ( !f )
		return r;

	if ( *f == FS_INVALID_HANDLE ) {
		return -1;
	}

	fhd = &fsh[ *f ];

	fhd->handleSync = sync;

	return r;
}


int FS_FTell( fileHandle_t f ) {
	long pos;
	if ( f <= 0 || f >= MAX_FILE_HANDLES || !fsh[f].handleFiles.file.v ) return -1;
	if ( fsh[f].zipFile ) {
		pos = unztell( fsh[f].handleFiles.file.z );
	} else {
		pos = ftell( fsh[f].handleFiles.file.o );
		if ( fsh[f].pak && fsh[f].pak->format == PACK_FORMAT_PAK ) {
			if ( pos < fsh[f].zipFilePos ) return -1;
			pos -= fsh[f].zipFilePos;
		}
	}
	return pos < 0 || pos > INT_MAX ? -1 : (int)pos;
}


void FS_Flush( fileHandle_t f ) 
{
	if ( f > 0 && f < MAX_FILE_HANDLES && !fsh[f].zipFile && fsh[f].handleFiles.file.o ) {
		fflush( fsh[f].handleFiles.file.o );
	}
}


void FS_FilenameCompletion( const char *dir, const char *ext, qboolean stripExt, void(*callback)(const char *s), int flags ) {
	char	filename[ MAX_STRING_CHARS ];
	char	**filenames;
	int		nfiles;
	int		i;

	filenames = FS_ListFilteredFiles( dir, ext, NULL, &nfiles, flags );

	if ( nfiles >= 2 )
		FS_SortFileList( filenames, nfiles-1 );

	for( i = 0; i < nfiles; i++ ) {

		Q_strncpyz( filename, filenames[ i ], sizeof( filename ) );
		FS_ConvertPath( filename );

		if ( stripExt ) {
			COM_StripExtension( filename, filename, sizeof( filename ) );
		}

		callback( filename );
	}
	FS_FreeFileList( filenames );
}


/*
	Secure VM functions
*/

int FS_VM_OpenFile( const char *qpath, fileHandle_t *f, fsMode_t mode, handleOwner_t owner ) {
	int r;

	r = FS_FOpenFileByMode( qpath, f, mode );

	if ( f && *f != FS_INVALID_HANDLE )
		fsh[ *f ].owner = owner;

	return r;
}


int FS_VM_ReadFile( void *buffer, int len, fileHandle_t f, handleOwner_t owner ) {

	if ( f <= 0 || f >= MAX_FILE_HANDLES )
		return 0;

	if ( fsh[f].owner != owner || !fsh[f].handleFiles.file.v )
		return 0; 

	return FS_Read( buffer, len, f );
}


int FS_VM_WriteFile( void *buffer, int len, fileHandle_t f, handleOwner_t owner ) {

	if ( !FS_WriteRequestIsValid( buffer, len, f ) )
		return 0;

	if ( fsh[f].owner != owner || !fsh[f].handleFiles.file.v )
		return 0;

	return FS_Write( buffer, len, f );
}


// RTCW commits its autosave by renaming a completed temporary file. Both
// paths belong to the writable game directory. Keep the previous save and
// the temporary file intact if replacement fails; never fall back to a
// truncating copy over the previous save.
void FS_VM_RenameFile( const char *from, const char *to ) {
	char source[MAX_OSPATH * 3 + 1];
	char destination[MAX_OSPATH * 3 + 1];
	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !FS_WriteQpathIsValid( from ) || !FS_WriteQpathIsValid( to ) ) {
		Com_Error( ERR_DROP, "Invalid module rename path" );
		return;
	}
	FS_CheckFilenameIsNotAllowed( from, __func__, qfalse );
	FS_CheckFilenameIsNotAllowed( to, __func__, qfalse );
	if ( !FS_FilenameCompare( from, to ) ) return;
	Q_strncpyz( source, FS_BuildOSPath( fs_homepath->string, fs_gamedir, from ), sizeof( source ) );
	Q_strncpyz( destination, FS_BuildOSPath( fs_homepath->string, fs_gamedir, to ), sizeof( destination ) );
	if ( FS_CreatePath( destination ) || !Sys_ReplaceFile( source, destination ) ) {
		Com_Error( ERR_DROP, "Unable to rename module file %s to %s; files retained", from, to );
	}
}


/*
===========
FS_HomeReplaceFile

Elite Force SP commits a savegame by renaming the file it wrote, and reports
a failure without ending the game (SG_Move, stvoy.exe 0x4274f0). Both paths
belong to the writable game directory. Returns qtrue once the destination is
the written file.
===========
*/
qboolean FS_HomeReplaceFile( const char *from, const char *to ) {
	char source[MAX_OSPATH * 3 + 1];
	char destination[MAX_OSPATH * 3 + 1];
	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !FS_WriteQpathIsValid( from ) || !FS_WriteQpathIsValid( to ) ) {
		return qfalse;
	}
	FS_CheckFilenameIsNotAllowed( from, __func__, qfalse );
	FS_CheckFilenameIsNotAllowed( to, __func__, qfalse );
	if ( !FS_FilenameCompare( from, to ) ) {
		return qtrue;
	}
	Q_strncpyz( source, FS_BuildOSPath( fs_homepath->string, fs_gamedir, from ), sizeof( source ) );
	Q_strncpyz( destination, FS_BuildOSPath( fs_homepath->string, fs_gamedir, to ), sizeof( destination ) );
	if ( FS_CreatePath( destination ) || !Sys_ReplaceFile( source, destination ) ) {
		return qfalse;
	}
	return qtrue;
}


int FS_VM_SeekFile( fileHandle_t f, long offset, fsOrigin_t origin, handleOwner_t owner ) {
	int r;

	if ( f <= 0 || f >= MAX_FILE_HANDLES )
		return -1;

	if ( fsh[f].owner != owner || !fsh[f].handleFiles.file.v )
		return -1;

	r = FS_Seek( f, offset, origin );
	return r;
}


void FS_VM_CloseFile( fileHandle_t f, handleOwner_t owner ) {

	if ( f <= 0 || f >= MAX_FILE_HANDLES )
		return;

	if ( fsh[f].owner != owner || !fsh[f].handleFiles.file.v )
		return;

	FS_FCloseFile( f );
}


void FS_VM_CloseFiles( handleOwner_t owner ) 
{
	int i;
	for ( i = 1; i < MAX_FILE_HANDLES; i++ ) 
	{
		if ( fsh[i].owner != owner )
			continue;
		Com_Printf( S_COLOR_YELLOW"%s:%i:%s leaked filehandle\n", 
			FS_OwnerName( owner ), i, fsh[i].name );
		FS_FCloseFile( i );
	}
}


const char *FS_GetCurrentGameDir( void )
{
	if ( fs_gamedirvar->string[0] != '\0' )
		return fs_gamedirvar->string;

	return basegame; // last basegame
}


const char *FS_GetBaseGameDir( void )
{
	return basegame; // last basegame
}


static const char *FS_GetBasePath( void )
{
	if ( fs_basepath && fs_basepath->string[0] != '\0' )
		return fs_basepath->string;
	else
		return "";
}


const char *FS_GetHomePath( void )
{
	if ( fs_homepath && fs_homepath->string[0] != '\0' )
		return fs_homepath->string;
	else
		return FS_GetBasePath();
}


fileHandle_t FS_PipeOpenWrite( const char *cmd, const char *filename ) {
	fileHandleData_t *fd;
	fileHandle_t f;
	const char *ospath;

	if ( !fs_searchpaths ) {
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );
	}
	if ( !cmd || !cmd[0] || !FS_WriteQpathIsValid( filename ) ) {
		return FS_INVALID_HANDLE;
	}

	ospath = FS_BuildOSPath( fs_homepath->string, fs_gamedir, filename );

	if ( fs_debug->integer ) {
		Com_Printf( "FS_PipeOpenWrite: %s\n", ospath );
	}

	FS_CheckFilenameIsNotAllowed( ospath, __func__, qfalse );

	f = FS_HandleForFile();
	fd = &fsh[ f ];
	FS_InitHandle( fd );

	if ( FS_CreatePath( ospath ) ) {
		return FS_INVALID_HANDLE;
	}

#ifdef _WIN32
	fd->handleFiles.file.o = _popen( cmd, "wb" );
#else
	fd->handleFiles.file.o = popen( cmd, "w" );
#endif

	if ( fd->handleFiles.file.o == NULL ) {
		return FS_INVALID_HANDLE;
	}

	Q_strncpyz( fd->name, filename, sizeof( fd->name ) );
	fd->handleSync = qfalse;
	fd->zipFile = qfalse;

	return f;
}


void FS_PipeClose( fileHandle_t f )
{
	if ( !fs_searchpaths )
		Com_Error( ERR_FATAL, "Filesystem call made without initialization" );

	if ( fsh[f].zipFile )
		return;

	if ( fsh[f].handleFiles.file.o ) {
#ifdef _WIN32
		_pclose( fsh[f].handleFiles.file.o );
#else
		pclose( fsh[f].handleFiles.file.o );
#endif
	}

	Com_Memset( &fsh[f], 0, sizeof( fsh[f] ) );
}


/*
=================
FS_LoadLibrary

Tries to load libraries within known searchpaths
=================
*/
void *FS_LoadLibrary( const char *name )
{
	const searchpath_t *sp = fs_searchpaths;
	void *libHandle = NULL;

	while ( !libHandle && sp ) {
		while ( sp && ( sp->policy != DIR_STATIC || !sp->dir ) ) {
			sp = sp->next;
		}
		if ( sp ) {
			const char *fn = FS_BuildSearchPathOSPath( sp->dir, name );
			libHandle = Sys_LoadLibrary( fn );
			sp = sp->next;
		}
	}

	return libHandle;
}
