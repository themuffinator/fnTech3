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
// win_main.c

#ifdef __cplusplus
extern "C" {
#endif
#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "win_local.h"
#include "resource.h"
#ifdef __cplusplus
}
#endif
#ifndef DEDICATED
#include "../client/client.h"
#endif
#include "win_raii.h"
#include "win_utf8.h"
#include "../platform/process_relaunch.h"
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MEM_THRESHOLD (96*1024*1024)

WinVars_t	g_wv;
static int sys_exitCode;

static void Sys_WriteHeadlessOutput( DWORD stream, const char *text ) {
	HANDLE handle = GetStdHandle( stream );
	DWORD remaining = (DWORD)strlen( text );
	while ( handle && handle != INVALID_HANDLE_VALUE && remaining ) {
		DWORD written = 0;
		if ( !WriteFile( handle, text, remaining, &written, NULL ) || !written ) {
			break;
		}
		text += written;
		remaining -= written;
	}
}

#ifndef DEDICATED

// Prefer the high-performance GPU on hybrid Windows systems.
__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;		// NVIDIA
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;	// AMD

/*
==================
Sys_LowPhysicalMemory
==================
*/
qboolean Sys_LowPhysicalMemory( void ) {
#if	_MSC_VER < 1600 // MSVC 2008 and lower, assume win9x compatibility builds
	MEMORYSTATUS stat;
	GlobalMemoryStatus( &stat );
	return (stat.dwTotalPhys <= MEM_THRESHOLD) ? qtrue : qfalse;
#else
	MEMORYSTATUSEX stat;
	stat.dwLength = sizeof(stat);

	if ( !GlobalMemoryStatusEx( &stat ) ) {
		return qfalse;
	}

	return (stat.ullAvailPhys <= MEM_THRESHOLD) ? qtrue : qfalse;
#endif
}


/*
==================
Sys_BeginProfiling
==================
*/
void Sys_BeginProfiling( void ) {
	// this is just used on the mac build
}

#endif // !DEDICATED

/*
=============
Sys_Error

Show the early console as an error dialog
=============
*/
void NORETURN FORMAT_PRINTF(1, 2) QDECL Sys_Error( const char *error, ... ) {
	va_list	argptr;
	char	text[4096];

	Sys_CancelRelaunch();
	sys_exitCode = 1;

	va_start( argptr, error );
	Q_vsnprintf( text, sizeof( text ), error, argptr );
	va_end( argptr );

	if ( Com_IsWindowless() ) {
		Sys_WriteHeadlessOutput( STD_ERROR_HANDLE, text );
		Sys_WriteHeadlessOutput( STD_ERROR_HANDLE, "\n" );
		timeEndPeriod( 1 );
		SetUnhandledExceptionFilter( NULL );
		exit( 1 );
	}

#ifdef DEDICATED
	// Server supervisors need a diagnostic and a failing process status,
	// including errors before the filesystem or console is initialized.
	fprintf( stderr, "Sys_Error: %s\n", text );
	fflush( stderr );
	timeEndPeriod( 1 );
#else
	MSG msg;
	CL_Shutdown( text, qtrue );

	Conbuf_AppendText( text );
	Conbuf_AppendText( "\n" );

	Sys_SetErrorText( text );
	Sys_ShowConsole( 1, qtrue );

	timeEndPeriod( 1 );

	// wait for the user to quit
	while ( 1 ) {
		if ( GetMessage( &msg, NULL, 0, 0 ) <= 0 ) {
			Cmd_Clear();
			Com_Quit_f();
		}
		TranslateMessage( &msg );
		DispatchMessage( &msg );
	}

#endif // DEDICATED
	SetUnhandledExceptionFilter( NULL );

	Sys_DestroyConsole();

	exit( 1 );
}


/*
==============
Sys_PromptStartupChoice

Modal startup notification with the three standard recovery answers.  The
Win32 buttons map Continue -> proceed, Try Again -> retry, Cancel -> quit.
Any failure to build or show the dialog reports SYS_STARTUP_PROCEED so an
unattended session can never be stalled by a notification it cannot answer.
==============
*/
sysStartupChoice_t Sys_PromptStartupChoice( const char *title, const char *message ) {
	WCHAR wideTitle[128];
	WCHAR wideMessage[2048];

	if ( Com_IsWindowless() || !message || !message[0] ) {
		return SYS_STARTUP_PROCEED;
	}

	// Callers keep both strings well inside these buffers; an over-long or
	// malformed conversion is treated as "no dialog is available".
	if ( MultiByteToWideChar( CP_UTF8, 0, title && title[0] ? title : "FnQL", -1,
			wideTitle, ARRAYSIZE( wideTitle ) ) <= 0 ) {
		return SYS_STARTUP_PROCEED;
	}
	if ( MultiByteToWideChar( CP_UTF8, 0, message, -1, wideMessage,
			ARRAYSIZE( wideMessage ) ) <= 0 ) {
		return SYS_STARTUP_PROCEED;
	}

	switch ( MessageBoxW( g_wv.hWnd, wideMessage, wideTitle, MB_CANCELTRYCONTINUE
		| MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TASKMODAL ) ) {
		case IDTRYAGAIN:
			return SYS_STARTUP_RETRY;
		case IDCANCEL:
			return SYS_STARTUP_QUIT;
		default:
			return SYS_STARTUP_PROCEED;
	}
}


/*
==============
Sys_Quit
==============
*/
void NORETURN Sys_Quit( void ) {

	timeEndPeriod( 1 );

	SetUnhandledExceptionFilter( NULL );

	if ( Sys_HasPendingRelaunch() ) {
		char error[256];
		if ( !Sys_LaunchRelaunch( error, sizeof( error ) ) ) {
			Sys_Error( "%s. Restart this executable with the desired game profile.", error );
		}
	}

	Sys_DestroyConsole();

	exit( sys_exitCode );
}


/*
==============
Sys_Print
==============
*/
void Sys_Print( const char *msg )
{
	if ( Com_IsWindowless() ) {
		Sys_WriteHeadlessOutput( STD_OUTPUT_HANDLE, msg );
		return;
	}
	Conbuf_AppendText( msg );
}


/*
=============
Sys_Sleep
=============
*/
void Sys_Sleep( int msec ) {

	if ( msec < 0 ) {
		// special case: wait for event or network packet
		DWORD dwResult;
		msec = 300;
		do {
			dwResult = MsgWaitForMultipleObjects( 0, NULL, FALSE, msec, QS_ALLEVENTS );
		}
		while ( dwResult == WAIT_TIMEOUT && NET_Sleep( 10 * 1000 ) );
		//WaitMessage();
		return;
	}

	// busy wait there because Sleep(0) will relinquish CPU - which is not what we want
	//if ( msec == 0 )
	//	return;

	Sleep( msec );
}


/*
==============
Sys_Mkdir
==============
*/
qboolean Sys_Mkdir( const char *path )
{
	const fntech3::win::Path widePath( path );
	if ( !widePath ) return qfalse;
	if ( _wmkdir( widePath.c_str() ) == 0 ) {
		return qtrue;
	} else {
		if ( errno == EEXIST ) {
			return qtrue;
		} else {
			return qfalse;
		}
	}
}


/*
==============
Sys_FOpen
==============
*/
FILE *Sys_FOpen( const char *ospath, const char *mode )
{
	size_t length;
	if ( !ospath || !mode ) { errno = EINVAL; return NULL; }

	// Windows API ignores all trailing spaces and periods which can get around Quake 3 file system restrictions.
	length = strlen( ospath );
	if ( length == 0 || ospath[length-1] == ' ' || ospath[length-1] == '.' ) {
		return NULL;
	}

	const fntech3::win::Path path( ospath );
	wchar_t wideMode[32];
	if ( !path || !fntech3::win::ToWide( mode, wideMode ) ) return NULL;
	return _wfopen( path.c_str(), wideMode );
}

/*
==============
Sys_OpenTempFile

Opens an auto-deleting binary read/write temporary file backed by the OS file
cache so large BSP streams stay outside the 32-bit process address space.
==============
*/
FILE *Sys_OpenTempFile( void )
{
	wchar_t tempDir[MAX_PATH + 1];
	wchar_t tempPath[MAX_PATH + 1];
	const DWORD dirLen = GetTempPathW( (DWORD)ARRAY_LEN( tempDir ), tempDir );
	if ( dirLen == 0 || dirLen >= (DWORD)ARRAY_LEN( tempDir ) ) {
		return NULL;
	}
	if ( GetTempFileNameW( tempDir, L"fnt", 0, tempPath ) == 0 ) {
		return NULL;
	}
	HANDLE handle = CreateFileW(
		tempPath,
		GENERIC_READ | GENERIC_WRITE,
		0,
		NULL,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
		NULL );
	if ( handle == INVALID_HANDLE_VALUE ) {
		DeleteFileW( tempPath );
		return NULL;
	}
	const int fd = _open_osfhandle( reinterpret_cast<intptr_t>( handle ), _O_RDWR | _O_BINARY );
	if ( fd == -1 ) {
		CloseHandle( handle );
		return NULL;
	}
	FILE *stream = _fdopen( fd, "w+b" );
	if ( !stream ) {
		_close( fd );
		return NULL;
	}
	return stream;
}

int Sys_Remove( const char *ospath ) {
	const fntech3::win::Path path( ospath );
	return path ? _wremove( path.c_str() ) : -1;
}


/*
==============
Sys_RemoveDirectory

Removes an empty directory. Returns 0 on success, like Sys_Remove.
==============
*/
int Sys_RemoveDirectory( const char *ospath ) {
	const fntech3::win::Path path( ospath );
	return path ? _wrmdir( path.c_str() ) : -1;
}


/*
==============
Sys_IsDirectory
==============
*/
qboolean Sys_IsDirectory( const char *ospath ) {
	const fntech3::win::Path path( ospath );
	if ( !path ) return qfalse;
	struct _stat info;
	if ( _wstat( path.c_str(), &info ) != 0 ) return qfalse;
	return ( info.st_mode & _S_IFDIR ) ? qtrue : qfalse;
}


/*
==============
Sys_ReplaceFile

Atomically replaces an existing destination when the filesystem supports it.
MOVEFILE_WRITE_THROUGH keeps managed profile updates durable across a sudden
shutdown after the replacement succeeds.

A virus scanner or the search indexer routinely opens a file moments after the
engine writes it, and Windows refuses to replace a destination somebody else
holds open. That refusal clears on its own once the handle closes, so absorb
it: eleven attempts spread over 1,023 ms, pausing 1, 2, 4 ... 512 ms between
them. The alternative is a failure the caller cannot recover from, because
unpacking a native module drops the game. Only the three denials another
process can cause are retried; a missing source, an unusable path, or any
other error still fails on the first attempt.
==============
*/
qboolean Sys_ReplaceFile( const char *from, const char *to ) {
	const fntech3::win::Path source( from ), destination( to );
	if ( !source || !destination ) return qfalse;
	for ( DWORD pause = 1; ; pause *= 2 ) {
		if ( MoveFileExW( source.c_str(), destination.c_str(),
			MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH ) ) {
			return qtrue;
		}
		const DWORD error = GetLastError();
		if ( error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED
			&& error != ERROR_LOCK_VIOLATION ) {
			return qfalse;
		}
		if ( pause > 512 ) {
			return qfalse;
		}
		Sleep( pause );
	}
}


/*
==============
Sys_ResetReadOnlyAttribute
==============
*/
qboolean Sys_ResetReadOnlyAttribute( const char *ospath ) {
	DWORD dwAttr;
	const fntech3::win::Path path( ospath );
	if ( !path ) return qfalse;

	dwAttr = GetFileAttributesW( path.c_str() );
	if ( dwAttr != INVALID_FILE_ATTRIBUTES && ( dwAttr & FILE_ATTRIBUTE_READONLY ) ) {
		dwAttr &= ~FILE_ATTRIBUTE_READONLY;
		if ( SetFileAttributesW( path.c_str(), dwAttr ) ) {
			return qtrue;
		} else {
			return qfalse;
		}
	} else {
		return qfalse;
	}
}


/*
==============
Sys_Pwd
==============
*/
const char *Sys_Pwd( void )
{
	static char pwd[ MAX_OSPATH ];
	wchar_t buffer[1024];
	char *s;

	if ( pwd[0] )
		return pwd;

	const DWORD count = GetModuleFileNameW( NULL, buffer, ARRAY_LEN( buffer ) );
	if ( !count || count >= ARRAY_LEN( buffer ) || !fntech3::win::ToUtf8( buffer, pwd ) ) return "";

	s = strrchr( pwd, PATH_SEP );
	if ( s ) 
		*s = '\0';
	else // bogus case?
	{
		if ( !_wgetcwd( buffer, ARRAY_LEN( buffer ) ) || !fntech3::win::ToUtf8( buffer, pwd ) ) return "";
	}

	return pwd;
}


/*
==============
Sys_DefaultBasePath
==============
*/
const char *Sys_DefaultBasePath( void )
{
	return Sys_Pwd();
}


/*
==============================================================

DIRECTORY SCANNING

==============================================================
*/


/*
=============
Sys_ListExtFiles
=============
*/
static int Sys_ListExtFiles( const char *directory, const char *subdir, const char *extension, const char *filter, char **list, int maxfiles, int subdirs ) {
	char		search[MAX_OSPATH*2+MAX_QPATH+1];
	char		filename[MAX_OSPATH * 2];
	int			nfiles;
	struct _wfinddata64_t findinfo;
	char foundName[MAX_OSPATH * 2];
	intptr_t	findhandle;
	int			flag;
	int			extLen;
	const char	*x;
	qboolean	hasPatterns;

	// passing a slash as extension will find directories
	if ( extension[0] == '/' && extension[1] == '\0' ) {
		extension = "";
		flag = 0;
	} else {
		flag = _A_SUBDIR;
	}

	extLen = (int)strlen( extension );
	hasPatterns = Com_HasPatterns( extension ); // contains either '?' or '*'
	if ( hasPatterns && extension[0] == '.' && extension[1] != '\0' ) {
		extension++;
	}

	nfiles = 0;

	if ( *subdir != '\0' ) {
		Com_sprintf( search, sizeof( search ), "%s\\%s\\*", directory, subdir );
	} else {
		Com_sprintf( search, sizeof( search ), "%s\\*", directory );
	}

	if ( subdirs > 0 ) {
		// handle recursion
		const fntech3::win::Path wideSearch( search );
		findhandle = wideSearch ? _wfindfirst64( wideSearch.c_str(), &findinfo ) : -1;
		if ( findhandle != -1 ) {
			do {
				if ( !fntech3::win::ToUtf8( findinfo.name, foundName ) ) continue;
				if ( findinfo.attrib & _A_SUBDIR ) {
					if ( !Q_streq( foundName, "." ) && !Q_streq( foundName, ".." ) ) {
						char subdir2[MAX_OSPATH * 2 + MAX_QPATH + 1];
						if ( *subdir != '\0' ) {
							Com_sprintf( subdir2, sizeof( subdir2 ), "%s\\%s", subdir, foundName );
						} else {
							Q_strncpyz( subdir2, foundName, sizeof( subdir2 ) );
						}
						if ( nfiles >= maxfiles ) {
							break;
						}
						nfiles += Sys_ListExtFiles( directory, subdir2, extension, filter, list + nfiles, maxfiles - nfiles, subdirs - 1);
					}
				}
			} while ( _wfindnext64( findhandle, &findinfo ) == 0 );
			_findclose( findhandle );
		}
	}

	Q_strcat( search, sizeof( search ), extension );

	const fntech3::win::Path wideSearch( search );
	findhandle = wideSearch ? _wfindfirst64( wideSearch.c_str(), &findinfo ) : -1;
	if ( findhandle == -1 ) {
		return nfiles;
	}

	do {
		if ( !fntech3::win::ToUtf8( findinfo.name, foundName ) ) continue;
		if ( flag ^ ( findinfo.attrib & _A_SUBDIR ) ) {
			if ( *subdir != '\0' ) {
				Com_sprintf( filename, sizeof( filename ), "%s\\%s", subdir, foundName );
			} else {
				Q_strncpyz( filename, foundName, sizeof( filename ) );
			}
			if ( filter != NULL && *filter != '\0' ) {
				if ( !Com_FilterPath( filter, filename ) ) {
					continue;
				}
			} else if ( *extension != '\0' ) {
				if ( hasPatterns ) {
					x = strrchr( foundName, '.' );
					if ( x == NULL || !Com_FilterExt( extension, x + 1 ) ) {
						continue;
					}
				} else {
					// check for exact extension
					const int length = strlen( foundName );
					if ( length < extLen || Q_stricmp( foundName + length - extLen, extension ) ) {
						continue;
					}
				}
			}
			if ( nfiles >= maxfiles ) {
				break;
			}
			list[ nfiles++ ] = FS_CopyString( filename );
		}
	} while ( _wfindnext64( findhandle, &findinfo ) == 0 );

	_findclose( findhandle );

	return nfiles;

}

char** Sys_ListFiles( const char *directory, const char *extension, const char *filter, int *numfiles, int subdirs )
{
	char** listCopy;
	char* list[MAX_FOUND_FILES];
	int		i, nfiles;

	if ( extension == NULL ) {
		extension = "";
	}

	nfiles = Sys_ListExtFiles( directory, "", extension, filter, list, ARRAY_LEN( list ), subdirs );

	// copy list from stack, reserve extra space for NULL
	listCopy = static_cast<char **>( Z_Malloc( (nfiles + 1) * sizeof( listCopy[0] ) ) );
	for ( i = 0; i < nfiles; i++ ) {
		listCopy[i] = list[i];
	}
	listCopy[i] = NULL;

	if ( nfiles > 1 ) {
		Com_SortList( listCopy, nfiles - 1 );
		if ( nfiles > 2 ) {
			if ( Q_streq( listCopy[0], "." ) && Q_streq( listCopy[1], ".." ) ) {
				// emulate old strgtr() function sort behavior for special entries
				char* dot1 = listCopy[0];
				char* dot2 = listCopy[1];
				for ( i = 0; i < nfiles - 2; i++ ) {
					listCopy[i] = listCopy[i + 2];
				}
				listCopy[nfiles - 2] = dot1;
				listCopy[nfiles - 1] = dot2;
			}
		}
	}

	*numfiles = nfiles;
	return listCopy;
}


/*
=============
Sys_FreeFileList
=============
*/
void Sys_FreeFileList( char **list ) {
	int		i;

	if ( !list ) {
		return;
	}

	for ( i = 0 ; list[i] ; i++ ) {
		Z_Free( list[i] );
	}

	Z_Free( list );
}


/*
=============
Sys_GetFileStats
=============
*/
qboolean Sys_GetFileStats( const char *filename, fileOffset_t *size, fileTime_t *mtime, fileTime_t *ctime ) {
	struct _stat s;
	const fntech3::win::Path path( filename );

	if ( path && _wstat( path.c_str(), &s ) == 0 ) {
		*size = (fileOffset_t)s.st_size;
		*mtime = (fileTime_t)s.st_mtime;
		*ctime = (fileTime_t)s.st_ctime;
		return qtrue;
	} else {
		*size = 0;
		*mtime = *ctime = 0;
		return qfalse;
	}
}


//========================================================

/*
========================================================================

LOAD/UNLOAD DLL

========================================================================
*/

static int dll_err_count = 0;

/*
=================
Sys_LoadLibrary
=================
*/
void *Sys_LoadLibrary( const char *name )
{
	const char *ext;

	if ( !name || !*name )
		return NULL;

	if ( FS_AllowedExtension( name, qfalse, &ext ) )
	{
		Com_Error( ERR_FATAL, "Sys_LoadLibrary: Unable to load library with '%s' extension", ext );
	}

	const fntech3::win::Path path( name );
	return path ? reinterpret_cast<void *>( LoadLibraryW( path.c_str() ) ) : NULL;
}


/*
=================
Sys_LoadFunction
=================
*/
void *Sys_LoadFunction( void *handle, const char *name )
{
	void *symbol;

	if ( handle == NULL || name == NULL || *name == '\0' ) 
	{
		dll_err_count++;
		return NULL;
	}

	symbol = reinterpret_cast<void *>( GetProcAddress( static_cast<HMODULE>( handle ), name ) );
	if ( !symbol )
		dll_err_count++;

	return symbol;
}


/*
=================
Sys_LoadFunctionErrors
=================
*/
int Sys_LoadFunctionErrors( void )
{
	int result = dll_err_count;
	dll_err_count = 0;
	return result;
}


/*
=================
Sys_UnloadLibrary
=================
*/
void Sys_UnloadLibrary( void *handle )
{
	if ( handle )
		FreeLibrary( static_cast<HMODULE>( handle ) );
}


/*
=================
Sys_UnloadLibraryHeld

Unloads a native game module and keeps the address range its image
occupied reserved until Sys_ReleaseLibraryHold, which the engine calls just
before that module's slot loads again. A 32-bit process has 2 GB: a
renderer restart allocates between a client game module's unload and its
reload, and the hole the module left is often the only one still large
enough for it (Enemy Territory's cgame image is 57 MB), so without the hold
the restart's allocations and the UI module split it and the reload fails.
A 64-bit process has no such shortage and holds nothing. Returns NULL when
nothing is held: the image is still mapped by another reference, or another
thread took part of the range first.
=================
*/
void *Sys_UnloadLibraryHeld( void *handle )
{
#if defined( _WIN64 )
	Sys_UnloadLibrary( handle );
	return NULL;
#else
	const BYTE *image = static_cast<const BYTE *>( handle );
	SIZE_T size = 0;

	if ( !image ) {
		return NULL;
	}
	const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>( image );
	if ( dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 ) {
		const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>( image + dos->e_lfanew );
		if ( nt->Signature == IMAGE_NT_SIGNATURE ) {
			size = nt->OptionalHeader.SizeOfImage;
		}
	}
	FreeLibrary( static_cast<HMODULE>( handle ) );
	return size ? VirtualAlloc( handle, size, MEM_RESERVE, PAGE_NOACCESS ) : NULL;
#endif
}


/*
=================
Sys_ReleaseLibraryHold
=================
*/
void Sys_ReleaseLibraryHold( void *hold )
{
	if ( hold )
		VirtualFree( hold, 0, MEM_RELEASE );
}


#ifndef DEDICATED
/*
=================
WIN_UpdateOffscreen

A window on a desktop other than the input desktop, such as a probe's
private desktop, holds focus there while nobody can see or hear it, so
audio treats it as offscreen. When the input desktop cannot be read, as
while the session is locked, a state already determined stands. Until one
is, as for a client started during a lock, only a desktop named Default,
the one a session shows after sign-in, counts as on screen: a probe on its
private desktop is silent from the start, and a game on the normal desktop
sounds as it always has.
=================
*/
static void WIN_UpdateOffscreen( void )
{
	static int lastCheck;
	static qboolean checked;
	static qboolean determined;
	const int now = Sys_Milliseconds();

	if ( checked && now - lastCheck < 500 ) {
		return;
	}
	checked = qtrue;
	lastCheck = now;

	WCHAR inputName[256], ownName[256];
	HDESK own = GetThreadDesktop( GetCurrentThreadId() );
	if ( own == NULL || !GetUserObjectInformationW( own, UOI_NAME, ownName, sizeof( ownName ), NULL ) ) {
		return;
	}
	HDESK input = OpenInputDesktop( 0, FALSE, DESKTOP_READOBJECTS );
	if ( input != NULL ) {
		if ( GetUserObjectInformationW( input, UOI_NAME, inputName, sizeof( inputName ), NULL ) ) {
			gw_offscreen = _wcsicmp( inputName, ownName ) != 0 ? qtrue : qfalse;
			determined = qtrue;
		}
		CloseDesktop( input );
	}
	if ( !determined ) {
		gw_offscreen = _wcsicmp( ownName, L"Default" ) != 0 ? qtrue : qfalse;
	}
}
#endif


/*
=================
Sys_SendKeyEvents

Platform-dependent event handling
=================
*/
void Sys_SendKeyEvents( void )
{
#ifndef DEDICATED
	if ( !com_dedicated->integer ) {
		WIN_UpdateOffscreen();
		HandleEvents();
	}
	else
#endif
	HandleConsoleEvents();
}


//================================================================


/*
==================
SetTimerResolution

Try to set lower timer period
==================
*/
static void SetTimerResolution( void )
{
	typedef HRESULT (WINAPI *pfnNtQueryTimerResolution)( PULONG MinRes, PULONG MaxRes, PULONG CurRes );
	typedef HRESULT (WINAPI *pfnNtSetTimerResolution)( ULONG NewRes, BOOLEAN SetRes, PULONG CurRes );
	pfnNtQueryTimerResolution pNtQueryTimerResolution;
	pfnNtSetTimerResolution pNtSetTimerResolution;
	ULONG curr, minr, maxr;

	fnql::win::ScopedLibrary dll( LoadLibrary( T( "ntdll" ) ) );
	if ( dll )
	{
		pNtQueryTimerResolution = reinterpret_cast<pfnNtQueryTimerResolution>( GetProcAddress( dll.get(), "NtQueryTimerResolution" ) );
		pNtSetTimerResolution = reinterpret_cast<pfnNtSetTimerResolution>( GetProcAddress( dll.get(), "NtSetTimerResolution" ) );
		if ( pNtQueryTimerResolution && pNtSetTimerResolution )
		{
			pNtQueryTimerResolution( &minr, &maxr, &curr );
			if ( maxr < 5000 ) // well, we don't need less than 0.5ms periods for select()
				maxr = 5000;
			pNtSetTimerResolution( maxr, TRUE, &curr );
		}
	}
}


/*
================
Sys_Init

Called after the common systems (cvars, files, etc)
are initialized
================
*/
void Sys_Init( void ) {

	// make sure the timer is high precision, otherwise
	// NT gets 18ms resolution
	timeBeginPeriod( 1 );

	SetTimerResolution();

	Cvar_Set( "arch", "winnt" );
}

//=======================================================================


/*
==================
SetDPIAwareness
==================
*/
#if 0
static void SetDPIAwareness( void ) 
{
	typedef HANDLE (WINAPI *pfnSetThreadDpiAwarenessContext)( HANDLE dpiContext );
	typedef HRESULT (WINAPI *pfnSetProcessDpiAwareness)( int value );

	pfnSetThreadDpiAwarenessContext pSetThreadDpiAwarenessContext;
	pfnSetProcessDpiAwareness pSetProcessDpiAwareness;
	HMODULE dll;

	dll = GetModuleHandle( T("user32") );
	if ( dll )
	{
		pSetThreadDpiAwarenessContext = (pfnSetThreadDpiAwarenessContext) GetProcAddress( dll, "SetThreadDpiAwarenessContext" );
		if ( pSetThreadDpiAwarenessContext )
		{
			pSetThreadDpiAwarenessContext( (HANDLE)(intptr_t)-2 ); // DPI_AWARENESS_CONTEXT_SYSTEM_AWARE
		}

	}

	dll = LoadLibrary( T("shcore") );
	if ( dll )
	{
		pSetProcessDpiAwareness = (pfnSetProcessDpiAwareness) GetProcAddress( dll, "SetProcessDpiAwareness" );
		if ( pSetProcessDpiAwareness )
		{
			pSetProcessDpiAwareness( 2 ); // PROCESS_PER_MONITOR_DPI_AWARE
		}
		FreeLibrary( dll );
	}
}
#endif


static const char *GetExceptionName( DWORD code )
{
	static char buf[ 32 ];

	switch ( code )
	{
		case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
		case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
		case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
		case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
		case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
		case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "NONCONTINUABLE_EXCEPTION";
		case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
		case EXCEPTION_INVALID_DISPOSITION: return "INVALID_DISPOSITION";
		case EXCEPTION_GUARD_PAGE: return "GUARD_PAGE";
		case EXCEPTION_INVALID_HANDLE: return "INVALID_HANDLE";
		default: break;
	}

	sprintf( buf, "0x%08X", (unsigned int)code );
	return buf;
}


/*
==================
RestoreDesktop

Restore gamma and hide fullscreen window in case of crash
==================
*/
static void RestoreDesktop( void )
{
#ifndef DEDICATED
	if ( !Com_IsHeadless() && com_dedicated && com_dedicated->integer == 0 ) {
		extern cvar_t *com_cl_running;

		// The gamma ramp is desktop-global and outlives the process, so it goes
		// back unconditionally - a crash with the client up is exactly the case
		// that used to strand the user's desktop on the game's ramp.
		GLW_RestoreGamma();

		if ( !com_cl_running || !com_cl_running->integer ) {
			// no client module left to restart, so drop the fullscreen window too
			GLW_HideFullscreenWindow();
		}
	}
#endif
}


// ReportException's locals must stay out of ExceptionFilter's frame, which a
// stack overflow reaches on the last of the stack.
#ifdef _MSC_VER
#define SYS_NOINLINE __declspec(noinline)
#else
#define SYS_NOINLINE __attribute__((noinline))
#endif

/*
==================
ReportException

Turn anything but a breakpoint into an ERR_DROP that names the fault and
where it was raised.
==================
*/
static SYS_NOINLINE LONG ReportException( DWORD code, byte *addr )
{
	RestoreDesktop();

	if ( code != EXCEPTION_BREAKPOINT )
	{
		char msg[128], name[MAX_OSPATH];
		const char *basename;
		HMODULE hModule, hKernel32;

		hModule = NULL;
		name[0] = '\0';
		basename = name;

		hKernel32 = GetModuleHandleA( "kernel32" );
		if ( hKernel32 != NULL ) {
			typedef BOOL (WINAPI *PFN_GetModuleHandleExA)( DWORD dwFlags, LPCSTR lpModuleName, HMODULE *phModule );
			PFN_GetModuleHandleExA pGetModuleHandleExA;

			pGetModuleHandleExA = (PFN_GetModuleHandleExA) GetProcAddress( hKernel32, "GetModuleHandleExA" );
			if ( pGetModuleHandleExA != NULL ) {
				if ( pGetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCTSTR)addr, &hModule ) ) {
					if (GetModuleFileNameA( hModule, name, ARRAY_LEN(name) - 1) != 0 ) {
						name[ARRAY_LEN(name) - 1] = '\0';
						basename = strrchr( name, '\\' );
						if ( basename ) {
							basename = basename + 1;
						}
						else {
							basename = strrchr( name, '/' );
							if ( basename ) {
								basename = basename + 1;
							}
						}
					}
				}
			}
		}

		if ( basename && *basename ) {
			Com_sprintf( msg, sizeof( msg ), "Exception Code: %s\nException Address: %s@%x",
				GetExceptionName( code ), basename, (uint32_t)(addr - (byte*)hModule) );
		} else {
			Com_sprintf( msg, sizeof( msg ), "Exception Code: %s\nException Address: %p",
				GetExceptionName( code ), addr );
		}

		Com_Error( ERR_DROP, "Unhandled exception caught\n%s", msg );
	}

	return EXCEPTION_EXECUTE_HANDLER;
}


// The stack the main thread keeps back for leaving the frame after a stack
// overflow (see ExceptionFilter): that takes the exception's dispatch and the
// unwind of every frame between the fault and the abort point, destructors of
// C++ objects in them included. Windows keeps one page unless a thread asks
// for more.
#define SYS_OVERFLOW_RESERVE ( 32 * 1024 )

static DWORD sys_mainThread;
static byte *sys_overflowAddress;

/*
==================
ReportStackOverflow

Runs at the frame's abort point, once ExceptionFilter has left the frame of a
stack overflow.
==================
*/
static void ReportStackOverflow( void )
{
	// The overflow used up the stack's guard page. It can only go back now
	// that the stack is unwound, and without it a later overflow would end
	// the process.
	if ( !_resetstkoflw() ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: the stack's guard page could not be restored, "
			"so another stack overflow will end the process\n" );
	}

	ReportException( EXCEPTION_STACK_OVERFLOW, sys_overflowAddress );
}


/*
==================
ExceptionFilter

A stack overflow leaves its thread only a small reserve of stack, and
ReportException needs far more: Com_sprintf alone takes 32 KB, so the report
used to fault again in its stack probe, and that second fault ended the
process. On the main thread the filter therefore only notes where the
overflow was raised and leaves the frame, and ReportStackOverflow reports it
from the frame's abort point, where the stack is whole again. The filter's
own frame is kept small for the same reason.
==================
*/
static LONG WINAPI ExceptionFilter( struct _EXCEPTION_POINTERS *ExceptionInfo )
{
	const EXCEPTION_RECORD *record = ExceptionInfo->ExceptionRecord;

	if ( record->ExceptionCode == EXCEPTION_STACK_OVERFLOW ) {
		if ( GetCurrentThreadId() == sys_mainThread ) {
			sys_overflowAddress = (byte *)record->ExceptionAddress;
			Com_ErrorAfterUnwind( ReportStackOverflow );
		}

		// Another thread has no abort point to unwind to, and no stack for a
		// report: put the desktop back and let Windows end the process with
		// the overflow's own code.
		RestoreDesktop();
		return EXCEPTION_CONTINUE_SEARCH;
	}

	return ReportException( record->ExceptionCode, (byte *)record->ExceptionAddress );
}


/*
==================
InstallExceptionFilter
==================
*/
static void InstallExceptionFilter( void )
{
	ULONG reserve = SYS_OVERFLOW_RESERVE;

	sys_mainThread = GetCurrentThreadId();
	SetThreadStackGuarantee( &reserve );
	SetUnhandledExceptionFilter( ExceptionFilter );
}


/*
==================
WinMain
==================
*/
int WINAPI WinMain( HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow ) 
{
	static char	sys_cmdline[ MAX_STRING_CHARS ];
	char con_title[ MAX_CVAR_VALUE_STRING ];
	int xpos, ypos;
	qboolean useXYpos;
	HANDLE hProcess;
	DWORD dwPriority;
	int commandLineValid;

	// should never get a previous instance in Win32
	if ( hPrevInstance ) {
		return 0;
	}

	// slightly boost process priority if it set to default
	hProcess = GetCurrentProcess();
	dwPriority = GetPriorityClass( hProcess );
	if ( dwPriority == NORMAL_PRIORITY_CLASS || dwPriority == ABOVE_NORMAL_PRIORITY_CLASS ) {
		SetPriorityClass( hProcess, HIGH_PRIORITY_CLASS );
	}

	//SetDPIAwareness();

	g_wv.hInstance = hInstance;
	(void)lpCmdLine;
	commandLineValid = Sys_DecodeStartupCommandLine( GetCommandLineW(), sys_cmdline, sizeof( sys_cmdline ) );

	useXYpos = Com_EarlyParseCmdLine( sys_cmdline, con_title, sizeof( con_title ), &xpos, &ypos );
	if ( Com_IsWindowless() ) {
		// Suppress OS crash/open-file dialogs as well as engine-owned UI.
		SetErrorMode( SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX );
#ifdef _MSC_VER
		_set_error_mode( _OUT_TO_STDERR );
#if _MSC_VER >= 1400
		_set_abort_behavior( 0, _CALL_REPORTFAULT );
#endif
#ifdef _DEBUG
		_CrtSetReportMode( _CRT_WARN, _CRTDBG_MODE_FILE );
		_CrtSetReportFile( _CRT_WARN, _CRTDBG_FILE_STDERR );
		_CrtSetReportMode( _CRT_ERROR, _CRTDBG_MODE_FILE );
		_CrtSetReportFile( _CRT_ERROR, _CRTDBG_FILE_STDERR );
		_CrtSetReportMode( _CRT_ASSERT, _CRTDBG_MODE_FILE );
		_CrtSetReportFile( _CRT_ASSERT, _CRTDBG_FILE_STDERR );
#endif
#endif
	}

	// done before Com/Sys_Init since we need this for error output
	Sys_CreateConsole( con_title, xpos, ypos, useXYpos );
	if ( !commandLineValid ) {
		Sys_Error( "The startup command must be valid Unicode and fit in %u UTF-8 bytes. Move other settings into a config file loaded with +exec.", (unsigned)sizeof( sys_cmdline ) - 1 );
	}

	// no abort/retry/fail errors
	if ( !Com_IsWindowless() ) {
		SetErrorMode( SEM_FAILCRITICALERRORS );
	}

	InstallExceptionFilter();

#ifndef DEDICATED
	// before any startup sound can reach a device
	WIN_UpdateOffscreen();
#endif

	Com_Init( sys_cmdline );

	// hide the early console since we've reached the point where we
	// have a working graphics subsystems
	if ( !com_dedicated->integer && !com_viewlog->integer ) {
		Sys_ShowConsole( 0, qfalse );
	}

	// main game loop
	while ( 1 ) {
		// set low precision every frame, because some system calls
		// reset it arbitrarily
		// _controlfp( _PC_24, _MCW_PC );
		// _controlfp( -1, _MCW_EM  ); // no exceptions, even if some crappy syscall turns them back on!

#ifdef DEDICATED
		// run the game
		Com_Frame( qfalse );
#else
		// make sure mouse and joystick are only called once a frame
		if ( !com_dedicated->integer ) {
			CL_RendererPrepareInput();
			IN_Frame();
			CL_RendererInputPolled();
		}
		// run the game
		Com_Frame( CL_NoDelay() );
#endif
	}

	// never gets here
	return 0;
}

#ifdef __cplusplus
}
#endif
