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
// common.c -- misc functions used in client and server

#include "profile_frame_time.h"
#include "q_shared.h"
#include "qcommon.h"
#include "profile.h"
#include "jobs.h"
#include "../compat/game_abi_adapter.h"
#include "../platform/fnql_steam.h"
#include "../platform/process_relaunch.h"
#include "native_seh.h"
#include <setjmp.h>
#ifndef _WIN32
#include <netinet/in.h>
#include <sys/stat.h> // umask
#include <sys/time.h>
#else
#include <winsock.h>
#if defined(_DEBUG)
#include "../win32/win_local.h"
#endif
#endif

#include "../client/keys.h"

/* Every demo protocol this engine can parse. The client admits only those the
 * active profile owns; Q3's entries keep their historical search order. */
const int demo_protocols[] = {
	66,
	67,
	OLD_PROTOCOL_VERSION,
	NEW_PROTOCOL_VERSION,
	43,
	45,
	46,
	48,
	QL_RETAIL_PROTOCOL_VERSION,
	NETCHAN_RTCW_SP_PROTOCOL_VERSION,
	NETCHAN_RTCW_MP_PROTOCOL_VERSION,
	NETCHAN_WOLFET_PROTOCOL_VERSION,
	NETCHAN_MOHAA_PROTOCOL_VERSION,
	NETCHAN_IOEF_PROTOCOL_VERSION,
	0
};

qboolean Com_DemoProtocolSupported( int protocol ) {
	const int *candidate;

	for ( candidate = demo_protocols; *candidate; candidate++ ) {
		if ( *candidate == protocol ) {
			return qtrue;
		}
	}

	return qfalse;
}

#define USE_MULTI_SEGMENT // allocate additional zone segments on demand

#ifdef DEDICATED
#define MIN_COMHUNKMEGS		48
#define DEF_COMHUNKMEGS		56
#else
#define MIN_COMHUNKMEGS		64
#define DEF_COMHUNKMEGS		256
#define MIN_WOLFET_COMHUNKMEGS	128
#define MIN_STVEF_SP_COMHUNKMEGS	160
#define MIN_STVEF_MP_COMHUNKMEGS	128
#define MIN_STVEF_SP_COMZONEMEGS	96
#endif

#define DEF_COMZONEMEGS		64

static jmp_buf abortframe;	// an ERR_DROP occurred, exit the entire frame

int		CPU_Flags = 0;

static fileHandle_t logfile = FS_INVALID_HANDLE;
static fileHandle_t com_journalFile = FS_INVALID_HANDLE ; // events are written here
fileHandle_t com_journalDataFile = FS_INVALID_HANDLE; // config files are written here

cvar_t	*com_viewlog;
cvar_t	*com_speeds;
cvar_t	*com_developer;
cvar_t	*com_dedicated;
cvar_t	*com_timescale;
static cvar_t *com_fixedtime;
cvar_t	*com_journal;
cvar_t	*com_gameProfile;
cvar_t	*com_protocol;
qboolean com_protocolCompat;
#ifndef DEDICATED
cvar_t	*com_maxfps;
cvar_t	*com_maxfpsUnfocused;
cvar_t	*com_yieldCPU;
cvar_t	*com_timedemo;
#endif
#ifdef USE_AFFINITY_MASK
cvar_t	*com_affinityMask;
#endif
static cvar_t *com_jobWorkers;
static cvar_t *com_logfile;		// 1 = buffer log, 2 = flush after each print
static cvar_t *com_showtrace;
cvar_t	*com_version;
static cvar_t *com_buildScript;	// for automated data building scripts

#ifndef DEDICATED
static cvar_t	*com_introPlayed;
cvar_t	*com_skipIdLogo;

cvar_t	*cl_paused;
cvar_t	*cl_packetdelay;
cvar_t	*com_cl_running;
#endif

cvar_t	*sv_paused;
cvar_t  *sv_packetdelay;
cvar_t	*com_sv_running;

cvar_t	*com_cameraMode;
#if defined(_WIN32) && defined(_DEBUG)
cvar_t	*com_noErrorInterrupt;
#endif

// com_speeds times
int		time_game;
int		time_frontend;		// renderer frontend time
int		time_backend;		// renderer backend time

static int	lastTime;
int			com_frameTime;
static int	com_frameNumber;
static int	com_frameEndTime;	// Sys_Milliseconds() as the last frame ended

qboolean	com_errorEntered = qfalse;
qboolean	com_fullyInitialized = qfalse;

// renderer window states
qboolean	gw_minimized = qfalse; // this will be always true for dedicated servers
#ifndef DEDICATED
qboolean	gw_active = qtrue;
qboolean	gw_offscreen = qfalse; // window's desktop is not the one on screen
#endif

static char com_errorMessage[ MAXPRINTMSG ];

static void Com_Shutdown( void );
static void Com_WriteConfig_f( void );
#ifndef DEDICATED
static void Com_WriteClientConfig_f( void );
#endif
void CIN_CloseAllVideos( void );
void Zmq_BroadcastRconOutput( const char *message );
void Zmq_ShutdownRuntime( void );

//============================================================================

static char	*rd_buffer;
static int	rd_buffersize;
static qboolean rd_flushing = qfalse;
static void	(*rd_flush)( const char *buffer );

void Com_BeginRedirect( char *buffer, int buffersize, void (*flush)(const char *) )
{
	if (!buffer || !buffersize || !flush)
		return;
	rd_buffer = buffer;
	rd_buffersize = buffersize;
	rd_flush = flush;

	*rd_buffer = '\0';
}


void Com_EndRedirect( void )
{
	if ( rd_flush ) {
		rd_flushing = qtrue;
		rd_flush( rd_buffer );
		rd_flushing = qfalse;
	}

	rd_buffer = NULL;
	rd_buffersize = 0;
	rd_flush = NULL;
}


/*
=============
Com_Printf

Both client and server can use this, and it will output
to the appropriate place.

A raw string should NEVER be passed as fmt, because of "%f" type crashers.
=============
*/
void FORMAT_PRINTF(1, 2) QDECL Com_Printf( const char *fmt, ... ) {
	static qboolean opening_qconsole = qfalse;
	va_list		argptr;
	char		msg[MAXPRINTMSG];
	int			len;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Com_Printf" );
#endif

	va_start( argptr, fmt );
	len = Q_vsnprintf( msg, sizeof( msg ), fmt, argptr );
	va_end( argptr );

	if ( rd_buffer && !rd_flushing ) {
		if ( len + (int)strlen( rd_buffer ) > ( rd_buffersize - 1 ) ) {
			rd_flushing = qtrue;
			rd_flush( rd_buffer );
			rd_flushing = qfalse;
			*rd_buffer = '\0';
		}
		Q_strcat( rd_buffer, rd_buffersize, msg );
		// TTimo nooo .. that would defeat the purpose
		//rd_flush(rd_buffer);
		//*rd_buffer = '\0';
		return;
	}

	Zmq_BroadcastRconOutput( msg );

#ifndef DEDICATED
	// echo to client console if we're not a dedicated server
	if ( !com_dedicated || !com_dedicated->integer ) {
		CL_ConsolePrint( msg );
	}
#endif

	// echo to dedicated console and early console
	Sys_Print( msg );

	// logfile
	if ( com_logfile && com_logfile->integer ) {
		// TTimo: only open the qconsole.log if the filesystem is in an initialized state
		//   also, avoid recursing in the qconsole.log opening (i.e. if fs_debug is on)
		if ( logfile == FS_INVALID_HANDLE && FS_Initialized() && !opening_qconsole ) {
			const char *logName = "qconsole.log";
			int mode;

			opening_qconsole = qtrue;

			mode = com_logfile->integer - 1;

			// Retail `appendlogfile 1` reopens qconsole.log for append instead of
			// truncating it (quakelive_steam.exe 0x4c99af); logfile 3 and 4
			// select the same thing.
			if ( ( mode & 2 ) || Cvar_VariableIntegerValue( "appendlogfile" ) )
				logfile = FS_FOpenFileAppend( logName );
			else
				logfile = FS_FOpenFileWrite( logName );

			if ( logfile != FS_INVALID_HANDLE ) {
				struct tm *newtime;
				time_t aclock;
				char timestr[32];

				time( &aclock );
				newtime = localtime( &aclock );
				strftime( timestr, sizeof( timestr ), "%a %b %d %X %Y", newtime );

				Com_Printf( "logfile opened on %s\n", timestr );

				if ( mode & 1 ) {
					// force it to not buffer so we get valid
					// data even if we are crashing
					FS_ForceFlush( logfile );
				}
			} else {
				Com_Printf( S_COLOR_YELLOW "Opening %s failed!\n", logName );
				Cvar_Set( "logfile", "0" );
			}

			opening_qconsole = qfalse;
		}
		if ( logfile != FS_INVALID_HANDLE && FS_Initialized() ) {
			FS_Write( msg, len, logfile );
		}
	}
}


/*
================
Com_DPrintf

A Com_Printf that only shows up if the "developer" cvar is set
================
*/
void FORMAT_PRINTF(1, 2) QDECL Com_DPrintf( const char *fmt, ... ) {
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Com_DPrintf" );
#endif
	va_list		argptr;
	char		msg[MAXPRINTMSG];

	if ( !com_developer || !com_developer->integer ) {
		return;			// don't confuse non-developers with techie stuff...
	}

	va_start( argptr,fmt );
	Q_vsnprintf( msg, sizeof( msg ), fmt, argptr );
	va_end( argptr );

	Com_Printf( S_COLOR_DEVEL "%s", msg );
}


/*
=============
Com_Error

Both client and server can use this, and it will
do the appropriate things.
=============
*/
void NORETURN FORMAT_PRINTF(2, 3) QDECL Com_Error( errorParm_t code, const char *fmt, ... ) {
	va_list		argptr;
	static int	lastErrorTime;
	static int	errorCount;
	static qboolean	calledSysError = qfalse;
	int			currentTime;

	// A recoverable error or shutdown failure must not leave a later quit
	// armed to launch a different mode.
	Sys_CancelRelaunch();

	// Enforce owner-thread boundary and quiesce all job scopes before Com_Error
	// begins tearing down VMs, renderer, audio, hunk, or filesystem state.
	Jobs_AssertOwnerThread( "Com_Error" );
	Jobs_QuiesceForError( JOB_SCOPE_MASK_ALL );

#if defined(_WIN32) && defined(_DEBUG)
	if ( code != ERR_DISCONNECT && code != ERR_NEED_CD && code != ERR_ENDGAME ) {
		if ( !Com_IsWindowless() && com_noErrorInterrupt && !com_noErrorInterrupt->integer ) {
			ShowWindow( g_wv.hWnd, SW_MINIMIZE );
			DebugBreak();
		}
	}
#endif

	if ( com_errorEntered ) {
		if ( !calledSysError ) {
			char recursiveMessage[sizeof(com_errorMessage)];
			calledSysError = qtrue;
			/* Preserve the original error, but also report what failed while
			 * unwinding it. Previously the recursive fmt/args were discarded. */
			va_start( argptr, fmt );
			Q_vsnprintf( recursiveMessage, sizeof(recursiveMessage), fmt, argptr );
			va_end( argptr );
			Sys_Error( "recursive error after: %s\nrecursive cause: %s", com_errorMessage, recursiveMessage );
		}
	}

	com_errorEntered = qtrue;

	Cvar_SetIntegerValue( "com_errorCode", code );

	// when we are running automated scripts, make sure we
	// know if anything failed
	// Ending RTCW SP's campaign is not a failure, even for a build script.
	if ( com_buildScript && com_buildScript->integer && code != ERR_ENDGAME ) {
		code = ERR_FATAL;
	}

	// if we are getting a solid stream of ERR_DROP, do an ERR_FATAL
	currentTime = Sys_Milliseconds();
	if ( currentTime - lastErrorTime < 100 ) {
		if ( ++errorCount > 3 ) {
			code = ERR_FATAL;
		}
	} else {
		errorCount = 0;
	}
	lastErrorTime = currentTime;

	va_start( argptr, fmt );
	Q_vsnprintf( com_errorMessage, sizeof( com_errorMessage ), fmt, argptr );
	va_end( argptr );

	/* Retail sv_errorExit promotes recoverable server failures only after the
	 * message is safely captured.  The server owns the policy, while common
	 * remains the single error-unwind owner. */
	if ( SV_ShouldErrorExit( code ) ) {
		code = ERR_FATAL;
		Cvar_SetIntegerValue( "com_errorCode", code );
	}

	if ( code != ERR_DISCONNECT && code != ERR_NEED_CD && code != ERR_ENDGAME ) {
		// we can't recover from ERR_FATAL so there is no recipients for com_errorMessage
		// also if ERR_FATAL was called from S_Malloc - CopyString for a long (2+ chars) text
		// will trigger recursive error without proper client/server shutdown
		if ( code != ERR_FATAL ) {
			Cvar_Set( "com_errorMessage", com_errorMessage );
		}
	}

	/* Every code below unloads the modules and none returns to the frames it
	 * interrupted. A native module's exception registrations must leave this
	 * thread's handler list before its image does, or the unwind in Q_longjmp
	 * -- or any later exception -- walks into unmapped handlers and the process
	 * dies with STATUS_BAD_STACK. Nothing is unlinked unless a native module
	 * has a registration on this stack. */
	{
		const int unlinked = VM_UnlinkNativeExceptionRecords();

		if ( unlinked > 0 ) {
			Com_DPrintf( "Com_Error: unlinked %i exception registration%s of native module frames "
				"the error abandons\n", unlinked, unlinked == 1 ? "" : "s" );
		}
	}

	Cbuf_Init();

	if ( Com_GameIsSTVEFSP() ) {
#ifndef DEDICATED
		CL_STVEFSPUnprecacheScreenshot();
#endif
		if ( code == ERR_DROP ) {
			SV_STVEFSPSaveAbort();
		}
	}
	if ( Com_GameIsRitual() ) {
		SV_AliceSaveAbort();
	}

	if ( code == ERR_DISCONNECT || code == ERR_SERVERDISCONNECT ) {
		VM_Forced_Unload_Start();
		SV_Shutdown( "Server disconnected" );
		Com_EndRedirect();
#ifndef DEDICATED
		CL_Disconnect( qtrue );
		CL_FlushMemory();
#endif
		VM_Forced_Unload_Done();

		// make sure we can get at our local stuff
		FS_PureServerSetLoadedPaks( "", "" );
		com_errorEntered = qfalse;

		Q_longjmp( abortframe, 1 );
	} else if ( code == ERR_DROP ) {
		Com_Printf( "********************\nERROR: %s\n********************\n",
			com_errorMessage );
		VM_Forced_Unload_Start();
		SV_Shutdown( va( "Server crashed: %s",  com_errorMessage ) );
		Com_EndRedirect();
#ifndef DEDICATED
		CL_Disconnect( qtrue );
		CL_FlushMemory();
#endif
		VM_Forced_Unload_Done();

		FS_PureServerSetLoadedPaks( "", "" );
		com_errorEntered = qfalse;

		Q_longjmp( abortframe, 1 );
	} else if ( code == ERR_NEED_CD ) {
		SV_Shutdown( "Server didn't have CD" );
		Com_EndRedirect();
#ifndef DEDICATED
		if ( com_cl_running && com_cl_running->integer ) {
			CL_Disconnect( qtrue );
			VM_Forced_Unload_Start();
			CL_FlushMemory();
			VM_Forced_Unload_Done();
			CL_CDDialog();
		} else {
			Com_Printf( "Server didn't have CD\n" );
		}
#endif
		FS_PureServerSetLoadedPaks( "", "" );
		com_errorEntered = qfalse;

		Q_longjmp( abortframe, 1 );
	} else if ( code == ERR_ENDGAME ) {
		// RTCW SP's game module ends the campaign from inside its own frame, as
		// original SP does: no message, the server stops, and the UI opens its
		// endgame menu (credits) on the next client frame.
		VM_Forced_Unload_Start();
		SV_Shutdown( "endgame" );
		Com_EndRedirect();
#ifndef DEDICATED
		if ( com_cl_running && com_cl_running->integer ) {
			CL_Disconnect( qtrue );
			CL_FlushMemory();
			CL_EndgameMenu();
		}
#endif
		VM_Forced_Unload_Done();

		FS_PureServerSetLoadedPaks( "", "" );
		com_errorEntered = qfalse;

		Q_longjmp( abortframe, 1 );
	} else {
		VM_Forced_Unload_Start();
#ifndef DEDICATED
		CL_Shutdown( va( "Server fatal crashed: %s", com_errorMessage ), qtrue );
#endif
		SV_Shutdown( va( "Server fatal crashed: %s", com_errorMessage ) );
		Com_EndRedirect();
		VM_Forced_Unload_Done();
	}

	Com_Shutdown();

	calledSysError = qtrue;
	Sys_Error( "%s", com_errorMessage );
}


/*
=============
Com_ErrorAfterUnwind

For an error found where the stack cannot hold Com_Error's own work: the
platform's exception filter calls this for a stack overflow, when its thread
has only a small reserve of stack left. Nothing is printed, shut down or
formatted here. The frame is left at once, as Com_Error leaves it, and report
is called from the frame's abort point, where the stack is whole again, to
raise the error there.

Com_Error does its work while the frames it leaves are still on the stack;
here the report's own calls reuse their memory, so nothing it uses may point
into them. The print redirect can: rcon's buffer is a local of the frame that
ran the command. Its text moves to storage of its own first, so the report
still reaches the rcon client, as an ERR_DROP's does.

A native module's exception registrations are unlinked first, as Com_Error
unlinks them, so its frames are abandoned as an ERR_DROP abandons them and no
module code runs on what is left of the stack.
=============
*/
static void (*com_unwoundError)( void );
static char com_unwoundRedirect[ MAXPRINTMSG ];

void NORETURN Com_ErrorAfterUnwind( void (*report)( void ) ) {
	com_unwoundError = report;

	if ( rd_buffer && rd_buffer != com_unwoundRedirect ) {
		Q_strncpyz( com_unwoundRedirect, rd_buffer, sizeof( com_unwoundRedirect ) );
		rd_buffer = com_unwoundRedirect;
		if ( rd_buffersize > (int)sizeof( com_unwoundRedirect ) ) {
			rd_buffersize = sizeof( com_unwoundRedirect );
		}
	}

	VM_UnlinkNativeExceptionRecords();
	Q_longjmp( abortframe, 1 );
}


/*
=============
Com_RaiseUnwoundError

An abort point's first step: raise the error Com_ErrorAfterUnwind left
behind, if any.
=============
*/
static void Com_RaiseUnwoundError( void ) {
	void (*report)( void ) = com_unwoundError;

	if ( report ) {
		com_unwoundError = NULL;
		report();
	}
}


/*
=============
Com_Quit_f

Both client and server can use this, and it will
do the appropriate things.
=============
*/
void Com_Quit_f( void ) {
	const char *p = Sys_HasPendingRelaunch() ? "Switching game mode" : Cmd_ArgsFrom( 1 );
	// don't try to shutdown if we are in a recursive error
	if ( !com_errorEntered ) {
		// Some VMs might execute "quit" command directly,
		// which would trigger an unload of active VM error.
		// Sys_Quit will kill this process anyways, so
		// a corrupt call stack makes no difference
		VM_Forced_Unload_Start();
		SV_Shutdown( p[0] ? p : "Server quit" );
#ifndef DEDICATED
		CL_Shutdown( p[0] ? p : "Client quit", qtrue );
#endif
		VM_Forced_Unload_Done();
		Com_Shutdown();
		FS_Shutdown( qtrue );
		// A new process must not race the old process for its listening port.
		if ( Sys_HasPendingRelaunch() ) NET_Shutdown();
	} else {
		Sys_CancelRelaunch();
	}
	Sys_Quit();
}


/*
============================================================================

COMMAND LINE FUNCTIONS

+ characters separate the commandLine string into multiple console
command lines.

All of these are valid:

quake3 +set test blah +map test
quake3 set test blah+map test
quake3 set test blah + map test

============================================================================
*/

#define	MAX_CONSOLE_LINES	32
static int	com_numConsoleLines;
static char	*com_consoleLines[MAX_CONSOLE_LINES];

// master rcon password
char	rconPassword2[MAX_CVAR_VALUE_STRING];

/*
==================
Com_ParseCommandLine

Break it up into multiple console lines
==================
*/
static void Com_ParseCommandLine( char *commandLine ) {
	static int parsed = 0;
	int inq;

	if ( parsed )
		return;

	inq = 0;
	com_consoleLines[0] = commandLine;
	rconPassword2[0] = '\0';

	while ( *commandLine ) {
		if (*commandLine == '"') {
			inq = !inq;
		}
		// look for a + separating character
		// if commandLine came from a file, we might have real line separators
		if ( (*commandLine == '+' && !inq) || *commandLine == '\n'  || *commandLine == '\r' ) {
			if ( com_numConsoleLines == MAX_CONSOLE_LINES ) {
				Sys_Error( "Too many startup commands (maximum %d). Move non-startup settings into a config file and load it with +exec; keep the game profile and installation paths on the command line.", MAX_CONSOLE_LINES );
				return;
			}
			com_consoleLines[com_numConsoleLines] = commandLine + 1;
			com_numConsoleLines++;
			*commandLine = '\0';
		}
		commandLine++;
	}
	parsed = 1;
}

char cl_title[ MAX_CVAR_VALUE_STRING ] = CLIENT_WINDOW_TITLE;
static qboolean com_customClientTitle;
static qboolean com_customConsoleTitle;

// Fixed before any platform UI is created; configs and runtime commands must
// not turn an unattended process into an interactive client later.
// 0: interactive; 1: headless dedicated (no client); 2: windowless client,
// which renders and runs the game but never shows a window or prompt, for
// unattended captures and gates.
static int com_headless;

qboolean Com_IsHeadless( void ) {
	return com_headless == 1 ? qtrue : qfalse;
}

qboolean Com_IsWindowless( void ) {
	return com_headless != 0 ? qtrue : qfalse;
}

/*
===================
Com_EarlyParseCmdLine

returns qtrue if both vid_xpos and vid_ypos was set
===================
*/
qboolean Com_EarlyParseCmdLine( char *commandLine, char *con_title, int title_size, int *vid_xpos, int *vid_ypos )
{
	int		flags = 0;
	int		i;
	int		headless = -1;
#ifdef DEDICATED
	int		dedicated = 1;
#else
	int		dedicated = 0;
#endif

	*con_title = '\0';
	Com_ParseCommandLine( commandLine );

	for ( i = 0 ; i < com_numConsoleLines ; i++ ) {
		Cmd_TokenizeString( com_consoleLines[i] );
		// Match Com_StartupVariable: only +set takes effect before startup.
		if ( !Q_stricmp( Cmd_Argv(0), "set" ) && Cmd_Argc() >= 3 ) {
			if ( !Q_stricmp( Cmd_Argv(1), "dedicated" ) ) {
#ifndef DEDICATED
				dedicated = atoi( Cmd_Argv(2) ) > 0;
#endif
			} else if ( !Q_stricmp( Cmd_Argv(1), "com_headless" ) ) {
				const int level = atoi( Cmd_Argv(2) );
				headless = level == 2 ? 2 : level != 0 ? 1 : 0;
				// Consume this platform option so later +set passes cannot
				// change the registered, read-only effective value.
				com_consoleLines[i][0] = '\0';
				continue;
			}
		}
		if ( !Q_stricmpn( Cmd_Argv(0), "set", 3 ) && !Q_stricmp( Cmd_Argv(1), "cl_title" ) ) {
			com_consoleLines[i][0] = '\0';
			Q_strncpyz( cl_title, Cmd_ArgsFrom( 2 ), sizeof(cl_title) );
			com_customClientTitle = qtrue;
			continue;
		}
		if ( !Q_stricmp( Cmd_Argv(0), "cl_title" ) ) {
			com_consoleLines[i][0] = '\0';
			Q_strncpyz( cl_title, Cmd_ArgsFrom( 1 ), sizeof(cl_title) );
			com_customClientTitle = qtrue;
			continue;
		}
		if ( !Q_stricmpn( Cmd_Argv(0), "set", 3 ) && !Q_stricmp( Cmd_Argv(1), "con_title" ) ) {
			com_consoleLines[i][0] = '\0';
			Q_strncpyz( con_title, Cmd_ArgsFrom( 2 ), title_size );
			continue;
		}
		if ( !Q_stricmp( Cmd_Argv(0), "con_title" ) ) {
			com_consoleLines[i][0] = '\0';
			Q_strncpyz( con_title, Cmd_ArgsFrom( 1 ), title_size );
			continue;
		}
		if ( !Q_stricmpn( Cmd_Argv(0), "set", 3 ) && !Q_stricmp( Cmd_Argv(1), "vid_xpos" ) ) {
			*vid_xpos = atoi( Cmd_Argv( 2 ) );
			flags |= 1;
			continue;
		}
		if ( !Q_stricmp( Cmd_Argv(0), "vid_xpos" ) ) {
			*vid_xpos = atoi( Cmd_Argv( 1 ) );
			flags |= 1;
			continue;
		}
		if ( !Q_stricmpn( Cmd_Argv(0), "set", 3 ) && !Q_stricmp( Cmd_Argv(1), "vid_ypos" ) ) {
			*vid_ypos = atoi( Cmd_Argv( 2 ) );
			flags |= 2;
			continue;
		}
		if ( !Q_stricmp( Cmd_Argv(0), "vid_ypos" ) ) {
			*vid_ypos = atoi( Cmd_Argv( 1 ) );
			flags |= 2;
			continue;
		}
		if ( !Q_stricmpn( Cmd_Argv(0), "set", 3 ) && !Q_stricmp( Cmd_Argv(1), "rconPassword2" ) ) {
			com_consoleLines[i][0] = '\0';
			Q_strncpyz( rconPassword2, Cmd_Argv( 2 ), sizeof( rconPassword2 ) );
			continue;
		}
	}

	if ( headless < 0 ) {
		// Automation (test runners, gates, agents) can make every launch
		// unattended without editing each command line; an explicit
		// +set com_headless still wins.
		const char *policy = getenv( "FNTECH3_HEADLESS" );
		if ( !policy || !policy[0] ) {
			policy = getenv( "FNQL_HEADLESS" );
		}
		if ( policy && policy[0] >= '0' && policy[0] <= '9' ) {
			const int level = atoi( policy );
			headless = level == 2 ? 2 : level != 0 ? 1 : 0;
		}
	}
	if ( headless < 0 ) {
		headless = dedicated ? 1 : 0;
	} else if ( headless == 2 && dedicated ) {
		// A dedicated launch has no client to keep windowless.
		headless = 1;
	}
	com_headless = headless;

	com_customConsoleTitle = con_title[0] ? qtrue : qfalse;
	return (flags == 3) ? qtrue : qfalse ;
}


/*
===================
Com_SafeMode

Check for "safe" on the command line, which will
skip loading of q3config.cfg
===================
*/
qboolean Com_SafeMode( void ) {
	int		i;

	for ( i = 0 ; i < com_numConsoleLines ; i++ ) {
		Cmd_TokenizeString( com_consoleLines[i] );
		if ( !Q_stricmp( Cmd_Argv(0), "safe" )
			|| !Q_stricmp( Cmd_Argv(0), "cvar_restart" ) ) {
			com_consoleLines[i][0] = '\0';
			return qtrue;
		}
	}
	return qfalse;
}


/*
===============
Com_StartupVariable

Searches for command line parameters that are set commands.
If match is not NULL, only that cvar will be looked for.
That is necessary because cddir and basedir need to be set
before the filesystem is started, but all other sets should
be after execing the config and default.
===============
*/
void Com_StartupVariable( const char *match ) {
	int i;
	const char *name;

	for ( i = 0; i < com_numConsoleLines; i++ ) {
		Cmd_TokenizeString( com_consoleLines[i] );
		if ( Q_stricmp( Cmd_Argv( 0 ), "set" ) ) {
			continue;
		}

		name = Cmd_Argv( 1 );
		if ( !match || Q_stricmp( name, match ) == 0 ) {
			// Once selected, the public mirror must keep the canonical profile
			// key. Replaying +set auto/q3/ql after configs must not replace it.
			if ( Com_GameProfile() && !Q_stricmp( name, "com_gameProfile" ) ) {
				continue;
			}
			if ( Cvar_Flags( name ) == CVAR_NONEXISTENT )
				Cvar_Get( name, Cmd_ArgsFrom( 2 ), CVAR_USER_CREATED );
			else
				// Command-line +set values are trusted local startup policy and
				// must win over managed configs, including protected path cvars.
				Cvar_Set2( name, Cmd_ArgsFrom( 2 ), qtrue );
		}
	}
}


/*
=================
Com_AddStartupCommands

Adds command line parameters as script statements
Commands are separated by + signs

Returns qtrue if any late commands were added, which
will keep the demoloop from immediately starting
=================
*/
static qboolean Com_AddStartupCommands( void ) {
	int		i;
	qboolean	added;

	added = qfalse;
	// quote every token, so args with semicolons can work
	for (i=0 ; i < com_numConsoleLines ; i++) {
		if ( !com_consoleLines[i] || !com_consoleLines[i][0] ) {
			continue;
		}

		// set commands already added with Com_StartupVariable
		if ( !Q_stricmpn( com_consoleLines[i], "set ", 4 ) ) {
			continue;
		}

		added = qtrue;
		Cbuf_AddText( com_consoleLines[i] );
		Cbuf_AddText( "\n" );
	}

	return added;
}


//============================================================================

void Info_Print( const char *s ) {
	char	key[BIG_INFO_KEY];
	char	value[BIG_INFO_VALUE];

	do {
		s = Info_NextPair( s, key, value );
		if ( key[0] == '\0' )
			break;

		if ( value[0] == '\0' )
			strcpy( value, "MISSING VALUE" );

		Com_Printf( "%-20s %s\n", key, value );

	} while ( *s != '\0' );
}


/*
============
Com_StringContains
============
*/
static const char *Com_StringContains( const char *str1, const char *str2, int len2 ) {
	int len, i, j;

	len = strlen(str1) - len2;
	for (i = 0; i <= len; i++, str1++) {
		for (j = 0; str2[j]; j++) {
			if (locase[(byte)str1[j]] != locase[(byte)str2[j]]) {
				break;
			}
		}
		if (!str2[j]) {
			return str1;
		}
	}
	return NULL;
}


/*
============
Com_Filter
============
*/
int Com_Filter( const char *filter, const char *name )
{
	char buf[ MAX_TOKEN_CHARS ];
	const char *ptr;
	int i, found;

	while(*filter) {
		if (*filter == '*') {
			filter++;
			for (i = 0; *filter; i++) {
				if (*filter == '*' || *filter == '?')
					break;
				buf[i] = *filter;
				filter++;
			}
			buf[i] = '\0';
			if ( i ) {
				ptr = Com_StringContains( name, buf, i );
				if ( !ptr )
					return qfalse;
				name = ptr + i;
			}
		}
		else if (*filter == '?') {
			filter++;
			name++;
		}
		else if (*filter == '[' && *(filter+1) == '[') {
			filter++;
		}
		else if (*filter == '[') {
			filter++;
			found = qfalse;
			while(*filter && !found) {
				if (*filter == ']' && *(filter+1) != ']') break;
				if (*(filter+1) == '-' && *(filter+2) && (*(filter+2) != ']' || *(filter+3) == ']')) {
					if (locase[(byte)*name] >= locase[(byte)*filter] &&
						locase[(byte)*name] <= locase[(byte)*(filter+2)])
							found = qtrue;
					filter += 3;
				}
				else {
					if (locase[(byte)*filter] == locase[(byte)*name])
						found = qtrue;
					filter++;
				}
			}
			if (!found) return qfalse;
			while(*filter) {
				if (*filter == ']' && *(filter+1) != ']') break;
				filter++;
			}
			filter++;
			name++;
		}
		else {
			if (locase[(byte)*filter] != locase[(byte)*name])
				return qfalse;
			filter++;
			name++;
		}
	}
	return qtrue;
}


/*
============
Com_FilterExt
============
*/
qboolean Com_FilterExt( const char *filter, const char *name )
{
	char buf[ MAX_TOKEN_CHARS ];
	const char *ptr;
	int i;

	while ( *filter ) {
		if ( *filter == '*' ) {
			filter++;
			for ( i = 0; *filter != '\0' && i < sizeof(buf)-1; i++ ) {
				if ( *filter == '*' || *filter == '?' )
					break;
				buf[i] = *filter++;
			}
			buf[ i ] = '\0';
			if ( i ) {
				ptr = Com_StringContains( name, buf, i );
				if ( !ptr )
					return qfalse;
				name = ptr + i;
			} else if ( *filter == '\0' ) {
				return qtrue;
			}
		}
		else if ( *filter == '?' ) {
			if ( *name == '\0' )
				return qfalse;
			filter++;
			name++;
		}
		else {
			if ( locase[(byte)*filter] != locase[(byte)*name] )
				return qfalse;
			filter++;
			name++;
		}
	}
	if ( *name ) {
		return qfalse;
	}
	return qtrue;
}


/*
============
Com_HasPatterns
============
*/
qboolean Com_HasPatterns( const char *str )
{
	int c;

	while ( (c = *str++) != '\0' )
	{
		if ( c == '*' || c == '?' )
		{
			return qtrue;
		}
	}

	return qfalse;
}


/*
============
Com_FilterPath
============
*/
int Com_FilterPath( const char *filter, const char *name )
{
	int i;
	char new_filter[MAX_QPATH];
	char new_name[MAX_QPATH];

	for (i = 0; i < MAX_QPATH-1 && filter[i]; i++) {
		if ( filter[i] == '\\' || filter[i] == ':' ) {
			new_filter[i] = '/';
		}
		else {
			new_filter[i] = filter[i];
		}
	}
	new_filter[i] = '\0';
	for (i = 0; i < MAX_QPATH-1 && name[i]; i++) {
		if ( name[i] == '\\' || name[i] == ':' ) {
			new_name[i] = '/';
		}
		else {
			new_name[i] = name[i];
		}
	}
	new_name[i] = '\0';
	return Com_Filter( new_filter, new_name );
}


/*
================
Com_RealTime
================
*/
int Com_RealTime(qtime_t *qtime) {
	time_t t;
	struct tm *tms;

	t = time(NULL);
	if (!qtime)
		return t;
	tms = localtime(&t);
	if (tms) {
		qtime->tm_sec = tms->tm_sec;
		qtime->tm_min = tms->tm_min;
		qtime->tm_hour = tms->tm_hour;
		qtime->tm_mday = tms->tm_mday;
		qtime->tm_mon = tms->tm_mon;
		qtime->tm_year = tms->tm_year;
		qtime->tm_wday = tms->tm_wday;
		qtime->tm_yday = tms->tm_yday;
		qtime->tm_isdst = tms->tm_isdst;
	}
	return t;
}

int Com_RealTimeRTCW( void *destination ) {
	qtime_t internal = { 0 };
	int result;
	// Com_RealTime leaves its output untouched if localtime fails. A valid
	// conversion always supplies month 0..11; never read an output-only buffer.
	internal.tm_mon = -1;
	result = Com_RealTime( destination ? &internal : NULL );
	if ( destination && internal.tm_mon >= 0 ) {
		FnTech3_RTCWTimeFromInternal( (fntech3_rtcw_qtime_t *)destination, &internal );
	}
	return result;
}


/*
================
Sys_Microseconds
================
*/
int64_t Sys_Microseconds( void )
{
#ifdef _WIN32
	static qboolean inited = qfalse;
	static LARGE_INTEGER base;
	static LARGE_INTEGER freq;
	LARGE_INTEGER curr;

	if ( !inited )
	{
		QueryPerformanceFrequency( &freq );
		QueryPerformanceCounter( &base );
		if ( !freq.QuadPart )
		{
			return (int64_t)Sys_Milliseconds() * 1000LL; // fallback
		}
		inited = qtrue;
		return 0;
	}

	QueryPerformanceCounter( &curr );

	return ((curr.QuadPart - base.QuadPart) * 1000000LL) / freq.QuadPart;
#else
	// Counted from the first call on a monotonic clock, as the Windows branch
	// counts from its first QueryPerformanceCounter reading. The wall clock
	// counted from the epoch is about 1.8e12 ms, which the renderers' profile
	// clock (R_ProfileMilliseconds) cut down to an int, and a clock step moved
	// every delta taken across it.
	static qboolean inited = qfalse;
	static int64_t base;
	int64_t curr;
#ifdef CLOCK_MONOTONIC
	struct timespec ts;
	if ( clock_gettime( CLOCK_MONOTONIC, &ts ) == 0 ) {
		curr = (int64_t)ts.tv_sec * 1000000LL + (int64_t)( ts.tv_nsec / 1000 );
	} else
#endif
	{
		struct timeval tv;
		gettimeofday( &tv, NULL );
		curr = (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec;
	}

	if ( !inited ) {
		base = curr;
		inited = qtrue;
	}
	return curr - base;
#endif
}


/*
==============================================================================

						ZONE MEMORY ALLOCATION

There is never any space between memblocks, and there will never be two
contiguous free memblocks.

The rover can be left pointing at a non-empty block

The zone calls are pretty much only used for small strings and structures,
all big things are allocated on the hunk.
==============================================================================
*/

#define	ZONEID	0x1d4a11
#define MINFRAGMENT	64

#ifdef USE_MULTI_SEGMENT
#if 1 // forward lookup, faster allocation
#define DIRECTION next
// we may have up to 4 lists to group free blocks by size
//#define TINY_SIZE	32
#define SMALL_SIZE	64
#define MEDIUM_SIZE	128
#else // backward lookup, better free space consolidation
#define DIRECTION prev
#define TINY_SIZE	64
#define SMALL_SIZE	128
#define MEDIUM_SIZE	256
#endif
#endif

#define USE_STATIC_TAGS
#define USE_TRASH_TEST

#ifdef ZONE_DEBUG
typedef struct zonedebug_s {
	const char *label;
	const char *file;
	int line;
	int allocSize;
} zonedebug_t;
#endif

typedef struct memblock_s {
	struct memblock_s	*next, *prev;
	int			size;	// including the header and possibly tiny fragments
	memtag_t	tag;	// a tag of 0 is a free block
	int			id;		// should be ZONEID
#ifdef ZONE_DEBUG
	zonedebug_t d;
#endif
} memblock_t;

typedef struct freeblock_s {
	struct freeblock_s *prev;
	struct freeblock_s *next;
} freeblock_t;

typedef struct memzone_s {
	int		size;			// total bytes malloced, including header
	int		used;			// total bytes used
	memblock_t	blocklist;	// start / end cap for linked list
#ifdef USE_MULTI_SEGMENT
	memblock_t	dummy0;		// just to allocate some space before freelist
	freeblock_t	freelist_tiny;
	memblock_t	dummy1;
	freeblock_t	freelist_small;
	memblock_t	dummy2;
	freeblock_t	freelist_medium;
	memblock_t	dummy3;
	freeblock_t	freelist;
#else
	memblock_t	*rover;
#endif
} memzone_t;

static int minfragment = MINFRAGMENT; // may be adjusted at runtime

// main zone for all "dynamic" memory allocation
static memzone_t *mainzone;

// we also have a small zone for small allocations that would only
// fragment the main zone (think of cvar and cmd strings)
static memzone_t *smallzone;


#ifdef USE_MULTI_SEGMENT

static void InitFree( freeblock_t *fb )
{
	memblock_t *block = (memblock_t*)( (byte*)fb - sizeof( memblock_t ) );
	Com_Memset( block, 0, sizeof( *block ) );
}


static void RemoveFree( memblock_t *block )
{
	freeblock_t *fb = (freeblock_t*)( block + 1 );
	freeblock_t *prev;
	freeblock_t *next;

#ifdef ZONE_DEBUG
	if ( fb->next == NULL || fb->prev == NULL || fb->next == fb || fb->prev == fb ) {
		Com_Error( ERR_FATAL, "RemoveFree: bad pointers fb->next: %p, fb->prev: %p\n", fb->next, fb->prev );
	}
#endif

	prev = fb->prev;
	next = fb->next;

	prev->next = next;
	next->prev = prev;
}


static void InsertFree( memzone_t *zone, memblock_t *block )
{
	freeblock_t *fb = (freeblock_t*)( block + 1 );
	freeblock_t *prev, *next;
#ifdef TINY_SIZE
	if ( block->size <= TINY_SIZE )
		prev = &zone->freelist_tiny;
	else
#endif
#ifdef SMALL_SIZE
	if ( block->size <= SMALL_SIZE )
		prev = &zone->freelist_small;
	else
#endif
#ifdef MEDIUM_SIZE
	if ( block->size <= MEDIUM_SIZE )
		prev = &zone->freelist_medium;
	else
#endif
		prev = &zone->freelist;

	next = prev->next;

#ifdef ZONE_DEBUG
	if ( block->size < sizeof( *fb ) + sizeof( *block ) ) {
		Com_Error( ERR_FATAL, "InsertFree: bad block size: %i\n", block->size );
	}
#endif

	prev->next = fb;
	next->prev = fb;

	fb->prev = prev;
	fb->next = next;
}


/*
================
NewBlock

Allocates new free block within specified memory zone

Separator is needed to avoid additional runtime checks in Z_Free()
to prevent merging it with previous free block
================
*/
static freeblock_t *NewBlock( memzone_t *zone, int size )
{
	memblock_t *prev, *next;
	memblock_t *block, *sep;
	int alloc_size;

	// zone->prev is pointing on last block in the list
	prev = zone->blocklist.prev;
	next = prev->next;

	size = PAD( size, 1<<21 ); // round up to 2M blocks
	// allocate separator block before new free block
	alloc_size = size + sizeof( *sep );

	sep = (memblock_t *) calloc( alloc_size, 1 );
	if ( sep == NULL ) {
		Com_Error( ERR_FATAL, "Z_Malloc: failed on allocation of %i bytes from the %s zone",
			size, zone == smallzone ? "small" : "main" );
		return NULL;
	}
	block = sep+1;

	// link separator with prev
	prev->next = sep;
	sep->prev = prev;

	// link separator with block
	sep->next = block;
	block->prev = sep;

	// link block with next
	block->next = next;
	next->prev = block;

	sep->tag = TAG_GENERAL; // in-use block
	sep->id = -ZONEID;
	sep->size = 0;

	block->tag = TAG_FREE;
	block->id = ZONEID;
	block->size = size;

	// update zone statistics
	zone->size += alloc_size;
	zone->used += sizeof( *sep );

	InsertFree( zone, block );

	return (freeblock_t*)( block + 1 );
}


static memblock_t *SearchFree( memzone_t *zone, int size )
{
	const freeblock_t *fb;
	memblock_t *base;

#ifdef TINY_SIZE
	if ( size <= TINY_SIZE )
		fb = zone->freelist_tiny.DIRECTION;
	else
#endif
#ifdef SMALL_SIZE
	if ( size <= SMALL_SIZE )
		fb = zone->freelist_small.DIRECTION;
	else
#endif
#ifdef MEDIUM_SIZE
	if ( size <= MEDIUM_SIZE )
		fb = zone->freelist_medium.DIRECTION;
	else
#endif
		fb = zone->freelist.DIRECTION;

	for ( ;; ) {
		// not found, allocate new segment?
		if ( fb == &zone->freelist ) {
			fb = NewBlock( zone, size );
		} else {
#ifdef TINY_SIZE
			if ( fb == &zone->freelist_tiny ) {
				fb = zone->freelist_small.DIRECTION;
				continue;
			}
#endif
#ifdef SMALL_SIZE
			if ( fb == &zone->freelist_small ) {
				fb = zone->freelist_medium.DIRECTION;
				continue;
			}
#endif
#ifdef MEDIUM_SIZE
			if ( fb == &zone->freelist_medium ) {
				fb = zone->freelist.DIRECTION;
				continue;
			}
#endif
		}
		base = (memblock_t*)( (byte*) fb - sizeof( *base ) );
		fb = fb->DIRECTION;
		if ( base->size >= size ) {
			return base;
		}
	}
	return NULL;
}
#endif // USE_MULTI_SEGMENT


/*
========================
Z_ClearZone
========================
*/
static void Z_ClearZone( memzone_t *zone, memzone_t *head, int size, int segnum ) {
	memblock_t	*block;
	int min_fragment;

#ifdef USE_MULTI_SEGMENT
	min_fragment = sizeof( memblock_t ) + sizeof( freeblock_t );
#else
	min_fragment = sizeof( memblock_t );
#endif

	if ( minfragment < min_fragment ) {
		// in debug mode size of memblock_t may exceed MINFRAGMENT
		minfragment = PAD( min_fragment, sizeof( intptr_t ) );
		Com_DPrintf( "zone.minfragment adjusted to %i bytes\n", minfragment );
	}

	// set the entire zone to one free block
	zone->blocklist.next = zone->blocklist.prev = block = (memblock_t *)( zone + 1 );
	zone->blocklist.tag = TAG_GENERAL; // in use block
	zone->blocklist.id = -ZONEID;
	zone->blocklist.size = 0;
#ifndef USE_MULTI_SEGMENT
	zone->rover = block;
#endif
	zone->size = size;
	zone->used = 0;

	block->prev = block->next = &zone->blocklist;
	block->tag = TAG_FREE;	// free block
	block->id = ZONEID;

	block->size = size - sizeof(memzone_t);

#ifdef USE_MULTI_SEGMENT
	InitFree( &zone->freelist );
	zone->freelist.next = zone->freelist.prev = &zone->freelist;

	InitFree( &zone->freelist_medium );
	zone->freelist_medium.next = zone->freelist_medium.prev = &zone->freelist_medium;

	InitFree( &zone->freelist_small );
	zone->freelist_small.next = zone->freelist_small.prev = &zone->freelist_small;

	InitFree( &zone->freelist_tiny );
	zone->freelist_tiny.next = zone->freelist_tiny.prev = &zone->freelist_tiny;

	InsertFree( zone, block );
#endif
}


/*
========================
Z_AvailableZoneMemory
========================
*/
static int Z_AvailableZoneMemory( const memzone_t *zone ) {
#ifdef USE_MULTI_SEGMENT
	return (1024*1024*1024); // unlimited
#else
	return zone->size - zone->used;
#endif
}


/*
========================
Z_AvailableMemory
========================
*/
int Z_AvailableMemory( void ) {
	return Z_AvailableZoneMemory( mainzone );
}


static void MergeBlock( memblock_t *curr_free, const memblock_t *next )
{
	curr_free->size += next->size;
	curr_free->next = next->next;
	curr_free->next->prev = curr_free;
}


/*
========================
Z_Free
========================
*/
void Z_Free( void *ptr ) {
	memblock_t	*block, *other;
	memzone_t *zone;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Z_Free" );
#endif

	if (!ptr) {
		Com_Error( ERR_DROP, "Z_Free: NULL pointer" );
	}

	block = (memblock_t *) ( (byte *)ptr - sizeof(memblock_t));
	if (block->id != ZONEID) {
		Com_Error( ERR_FATAL, "Z_Free: freed a pointer without ZONEID" );
	}

	if (block->tag == TAG_FREE) {
		Com_Error( ERR_FATAL, "Z_Free: freed a freed pointer" );
	}

	// if static memory
#ifdef USE_STATIC_TAGS
	if (block->tag == TAG_STATIC) {
		return;
	}
#endif

	// check the memory trash tester
#ifdef USE_TRASH_TEST
	if ( *(int *)((byte *)block + block->size - 4 ) != ZONEID ) {
		Com_Error( ERR_FATAL, "Z_Free: memory block wrote past end" );
	}
#endif

	if ( block->tag == TAG_SMALL ) {
		zone = smallzone;
	} else {
		zone = mainzone;
	}

	zone->used -= block->size;

	// set the block to something that should cause problems
	// if it is referenced...
	Com_Memset( ptr, 0xaa, block->size - sizeof( *block ) );

	block->tag = TAG_FREE; // mark as free
	block->id = ZONEID;

	other = block->prev;
	if ( other->tag == TAG_FREE ) {
#ifdef USE_MULTI_SEGMENT
		RemoveFree( other );
#endif
		// merge with previous free block
		MergeBlock( other, block );
#ifndef USE_MULTI_SEGMENT
		if ( block == zone->rover ) {
			zone->rover = other;
		}
#endif
		block = other;
	}

#ifndef USE_MULTI_SEGMENT
	zone->rover = block;
#endif

	other = block->next;
	if ( other->tag == TAG_FREE ) {
#ifdef USE_MULTI_SEGMENT
		RemoveFree( other );
#endif
		// merge the next free block onto the end
		MergeBlock( block, other );
	}

#ifdef USE_MULTI_SEGMENT
	InsertFree( zone, block );
#endif
}


/*
================
Z_FreeTags
================
*/
int Z_FreeTags( memtag_t tag ) {
	int			count;
	memzone_t	*zone;
	memblock_t	*block, *freed;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Z_FreeTags" );
#endif

	if ( tag == TAG_STATIC ) {
		Com_Error( ERR_FATAL, "Z_FreeTags( TAG_STATIC )" );
		return 0;
	} else if ( tag == TAG_SMALL ) {
		zone = smallzone;
	} else {
		zone = mainzone;
	}

	count = 0;
	for ( block = zone->blocklist.next ; ; ) {
		if ( block->tag == tag && block->id == ZONEID ) {
			if ( block->prev->tag == TAG_FREE )
				freed = block->prev;  // current block will be merged with previous
			else
				freed = block; // will leave in place
			Z_Free( (void*)( block + 1 ) );
			block = freed;
			count++;
		}
		if ( block->next == &zone->blocklist ) {
			break;	// all blocks have been hit
		}
		block = block->next;
	}

	return count;
}


/*
================
Z_TagMalloc
================
*/
#ifdef ZONE_DEBUG
void *Z_TagMallocDebug( int size, memtag_t tag, const char *label, const char *file, int line ) {
	int		allocSize;
#else
void *Z_TagMalloc( int size, memtag_t tag ) {
#endif
	int		extra;
#ifndef USE_MULTI_SEGMENT
	memblock_t	*start, *rover;
#endif
	memblock_t *base;
	memzone_t *zone;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Z_TagMalloc" );
#endif

	if ( tag == TAG_FREE ) {
		Com_Error( ERR_FATAL, "Z_TagMalloc: tried to use with TAG_FREE" );
	}

	if ( tag == TAG_SMALL ) {
		zone = smallzone;
	} else {
		zone = mainzone;
	}

#ifdef ZONE_DEBUG
	allocSize = size;
#endif

#ifdef USE_MULTI_SEGMENT
	if ( size < (sizeof( freeblock_t ) ) ) {
		size = (sizeof( freeblock_t ) );
	}
#endif

	//
	// scan through the block list looking for the first free block
	// of sufficient size
	//
	size += sizeof( *base );	// account for size of block header
#ifdef USE_TRASH_TEST
	size += 4;					// space for memory trash tester
#endif

	size = PAD(size, sizeof(intptr_t));		// align to 32/64 bit boundary

#ifdef USE_MULTI_SEGMENT
	base = SearchFree( zone, size );

	RemoveFree( base );
#else

	base = rover = zone->rover;
	start = base->prev;

	do {
		if ( rover == start ) {
			// scanned all the way around the list
#ifdef ZONE_DEBUG
			Z_LogHeap();
			Com_Error( ERR_FATAL, "Z_Malloc: failed on allocation of %i bytes from the %s zone: %s, line: %d (%s)",
								size, zone == smallzone ? "small" : "main", file, line, label );
#else
			Com_Error( ERR_FATAL, "Z_Malloc: failed on allocation of %i bytes from the %s zone",
								size, zone == smallzone ? "small" : "main" );
#endif
			return NULL;
		}
		if ( rover->tag != TAG_FREE ) {
			base = rover = rover->next;
		} else {
			rover = rover->next;
		}
	} while (base->tag != TAG_FREE || base->size < size);
#endif

	//
	// found a block big enough
	//
	extra = base->size - size;
	if ( extra >= minfragment ) {
		memblock_t *fragment;
		// there will be a free fragment after the allocated block
		fragment = (memblock_t *)( (byte *)base + size );
		fragment->size = extra;
		fragment->tag = TAG_FREE; // free block
		fragment->id = ZONEID;
		fragment->prev = base;
		fragment->next = base->next;
		fragment->next->prev = fragment;
		base->next = fragment;
		base->size = size;
#ifdef USE_MULTI_SEGMENT
		InsertFree( zone, fragment );
#endif
	}

#ifndef USE_MULTI_SEGMENT
	zone->rover = base->next;	// next allocation will start looking here
#endif
	zone->used += base->size;

	base->tag = tag;			// no longer a free block
	base->id = ZONEID;

#ifdef ZONE_DEBUG
	base->d.label = label;
	base->d.file = file;
	base->d.line = line;
	base->d.allocSize = allocSize;
#endif

#ifdef USE_TRASH_TEST
	// marker for memory trash testing
	*(int *)((byte *)base + base->size - 4) = ZONEID;
#endif

	return (void *) ( base + 1 );
}


/*
========================
Z_Malloc
========================
*/
#ifdef ZONE_DEBUG
void *Z_MallocDebug( int size, const char *label, const char *file, int line ) {
#else
void *Z_Malloc( int size ) {
#endif
	void	*buf;

  //Z_CheckHeap ();	// DEBUG

#ifdef ZONE_DEBUG
	buf = Z_TagMallocDebug( size, TAG_GENERAL, label, file, line );
#else
	buf = Z_TagMalloc( size, TAG_GENERAL );
#endif
	Com_Memset( buf, 0, size );

	return buf;
}


/*
========================
S_Malloc
========================
*/
#ifdef ZONE_DEBUG
void *S_MallocDebug( int size, const char *label, const char *file, int line ) {
	return Z_TagMallocDebug( size, TAG_SMALL, label, file, line );
}
#else
void *S_Malloc( int size ) {
	return Z_TagMalloc( size, TAG_SMALL );
}
#endif


/*
========================
Z_CheckHeap
========================
*/
static void Z_CheckHeap( void ) {
	const memblock_t *block;
	const memzone_t *zone;

	zone =  mainzone;
	for ( block = zone->blocklist.next ; ; ) {
		if ( block->next == &zone->blocklist ) {
			break;	// all blocks have been hit
		}
		if ( (byte *)block + block->size != (byte *)block->next) {
#ifdef USE_MULTI_SEGMENT
			const memblock_t *next = block->next;
			if ( next->size == 0 && next->id == -ZONEID && next->tag == TAG_GENERAL ) {
				block = next; // new zone segment
			} else
#endif
			Com_Error( ERR_FATAL, "Z_CheckHeap: block size does not touch the next block" );
		}
		if ( block->next->prev != block) {
			Com_Error( ERR_FATAL, "Z_CheckHeap: next block doesn't have proper back link" );
		}
		if ( block->tag == TAG_FREE && block->next->tag == TAG_FREE ) {
			Com_Error( ERR_FATAL, "Z_CheckHeap: two consecutive free blocks" );
		}
		block = block->next;
	}
}


/*
========================
Z_LogZoneHeap
========================
*/
static void Z_LogZoneHeap( memzone_t *zone, const char *name ) {
#ifdef ZONE_DEBUG
	char dump[32], *ptr;
	int  i, j;
#endif
	memblock_t	*block;
	char		buf[4096];
	int size, allocSize, numBlocks;
	int len;

	if ( logfile == FS_INVALID_HANDLE || !FS_Initialized() )
		return;

	size = numBlocks = 0;
#ifdef ZONE_DEBUG
	allocSize = 0;
#endif
	len = Com_sprintf( buf, sizeof(buf), "\r\n================\r\n%s log\r\n================\r\n", name );
	FS_Write( buf, len, logfile );
	for ( block = zone->blocklist.next ; ; ) {
		if ( block->tag != TAG_FREE ) {
#ifdef ZONE_DEBUG
			ptr = ((char *) block) + sizeof(memblock_t);
			j = 0;
			for (i = 0; i < 20 && i < block->d.allocSize; i++) {
				if (ptr[i] >= 32 && ptr[i] < 127) {
					dump[j++] = ptr[i];
				}
				else {
					dump[j++] = '_';
				}
			}
			dump[j] = '\0';
			len = Com_sprintf(buf, sizeof(buf), "size = %8d: %s, line: %d (%s) [%s]\r\n", block->d.allocSize, block->d.file, block->d.line, block->d.label, dump);
			FS_Write( buf, len, logfile );
			allocSize += block->d.allocSize;
#endif
			size += block->size;
			numBlocks++;
		}
		if ( block->next == &zone->blocklist ) {
			break; // all blocks have been hit
		}
		block = block->next;
	}
#ifdef ZONE_DEBUG
	// subtract debug memory
	size -= numBlocks * sizeof(zonedebug_t);
#else
	allocSize = numBlocks * sizeof(memblock_t); // + 32 bit alignment
#endif
	len = Com_sprintf( buf, sizeof( buf ), "%d %s memory in %d blocks\r\n", size, name, numBlocks );
	FS_Write( buf, len, logfile );
	len = Com_sprintf( buf, sizeof( buf ), "%d %s memory overhead\r\n", size - allocSize, name );
	FS_Write( buf, len, logfile );
	FS_Flush( logfile );
}


/*
========================
Z_LogHeap
========================
*/
void Z_LogHeap( void ) {
	Z_LogZoneHeap( mainzone, "MAIN" );
	Z_LogZoneHeap( smallzone, "SMALL" );
}

#ifdef USE_STATIC_TAGS

// static mem blocks to reduce a lot of small zone overhead
typedef struct memstatic_s {
	memblock_t b;
	byte mem[2];
} memstatic_t;

#ifdef ZONE_DEBUG
#define MEM_STATIC_DEBUG_INITIALIZER , { NULL, NULL, 0, 0 }
#else
#define MEM_STATIC_DEBUG_INITIALIZER
#endif
#define MEM_STATIC(chr) { { NULL, NULL, PAD(sizeof(memstatic_t),4), TAG_STATIC, ZONEID MEM_STATIC_DEBUG_INITIALIZER }, {chr,'\0'} }

static const memstatic_t emptystring =
	MEM_STATIC( '\0' );

static const memstatic_t numberstring[] = {
	MEM_STATIC( '0' ),
	MEM_STATIC( '1' ),
	MEM_STATIC( '2' ),
	MEM_STATIC( '3' ),
	MEM_STATIC( '4' ),
	MEM_STATIC( '5' ),
	MEM_STATIC( '6' ),
	MEM_STATIC( '7' ),
	MEM_STATIC( '8' ),
	MEM_STATIC( '9' )
};
#undef MEM_STATIC
#undef MEM_STATIC_DEBUG_INITIALIZER
#endif // USE_STATIC_TAGS

/*
========================
CopyString

 NOTE:	never write over the memory CopyString returns because
		memory from a memstatic_t might be returned
========================
*/
char *CopyString( const char *in ) {
	char *out;
#ifdef USE_STATIC_TAGS
	if ( in[0] == '\0' ) {
		return ((char *)&emptystring) + sizeof(memblock_t);
	}
	else if ( in[0] >= '0' && in[0] <= '9' && in[1] == '\0' ) {
		return ((char *)&numberstring[in[0]-'0']) + sizeof(memblock_t);
	}
#endif
	out = S_Malloc( strlen( in ) + 1 );
	strcpy( out, in );
	return out;
}


/*
==============================================================================

Goals:
	reproducible without history effects -- no out of memory errors on weird map to map changes
	allow restarting of the client without fragmentation
	minimize total pages in use at run time
	minimize total pages needed during load time

  Single block of memory with stack allocators coming from both ends towards the middle.

  One side is designated the temporary memory allocator.

  Temporary memory can be allocated and freed in any order.

  A highwater mark is kept of the most in use at any time.

  When there is no temporary memory allocated, the permanent and temp sides
  can be switched, allowing the already touched temp memory to be used for
  permanent storage.

  Temp memory must never be allocated on two ends at once, or fragmentation
  could occur.

  If we have any in-use temp memory, additional temp allocations must come from
  that side.

  If not, we can choose to make either side the new temp side and push future
  permanent allocations to the other side.  Permanent allocations should be
  kept on the side that has the current greatest wasted highwater mark.

==============================================================================
*/


#define	HUNK_MAGIC	0x89537892
#define	HUNK_FREE_MAGIC	0x89537893

typedef struct {
	unsigned int magic;
	unsigned int size;
} hunkHeader_t;

typedef struct {
	int		mark;
	int		permanent;
	int		temp;
	int		tempHighwater;
} hunkUsed_t;

typedef struct hunkblock_s {
	int size;
	byte printed;
	struct hunkblock_s *next;
	const char *label;
	const char *file;
	int line;
} hunkblock_t;

static	hunkblock_t *hunkblocks;

static	hunkUsed_t	hunk_low, hunk_high;
static	hunkUsed_t	*hunk_permanent, *hunk_temp;

static	byte	*s_hunkData = NULL;
static	int		s_hunkTotal;

static const char *tagName[ TAG_COUNT ] = {
	"FREE",
	"GENERAL",
	"PACK",
	"SEARCH-PATH",
	"SEARCH-PACK",
	"SEARCH-DIR",
	"BOTLIB",
	"RENDERER",
	"CLIENTS",
	"SMALL",
	"STATIC"
};

typedef struct zone_stats_s {
	int	zoneSegments;
	int zoneBlocks;
	int	zoneBytes;
	int	botlibBytes;
	int	rendererBytes;
	int freeBytes;
	int freeBlocks;
	int freeSmallest;
	int freeLargest;
} zone_stats_t;


static void Zone_Stats( const char *name, const memzone_t *z, qboolean printDetails, zone_stats_t *stats )
{
	const memblock_t *block;
	const memzone_t *zone;
	zone_stats_t st;

	memset( &st, 0, sizeof( st ) );
	zone = z;
	st.zoneSegments = 1;
	st.freeSmallest = 0x7FFFFFFF;

	//if ( printDetails ) {
	//	Com_Printf( "---------- %s zone segment #%i ----------\n", name, zone->segnum );
	//}

	for ( block = zone->blocklist.next ; ; ) {
		if ( printDetails ) {
			int tag = block->tag;
			Com_Printf( "block:%p  size:%8i  tag: %s\n", (void *)block, block->size,
				(unsigned)tag < TAG_COUNT ? tagName[ tag ] : va( "%i", tag ) );
		}
		if ( block->tag != TAG_FREE ) {
			st.zoneBytes += block->size;
			st.zoneBlocks++;
			if ( block->tag == TAG_BOTLIB ) {
				st.botlibBytes += block->size;
			} else if ( block->tag == TAG_RENDERER ) {
				st.rendererBytes += block->size;
			}
		} else {
			st.freeBytes += block->size;
			st.freeBlocks++;
			if ( block->size > st.freeLargest )
				st.freeLargest = block->size;
			if ( block->size < st.freeSmallest )
				st.freeSmallest = block->size;
		}
		if ( block->next == &zone->blocklist ) {
			break; // all blocks have been hit
		}
		if ( (byte *)block + block->size != (byte *)block->next) {
#ifdef USE_MULTI_SEGMENT
			const memblock_t *next = block->next;
			if ( next->size == 0 && next->id == -ZONEID && next->tag == TAG_GENERAL ) {
				st.zoneSegments++;
				if ( printDetails ) {
					Com_Printf( "---------- %s zone segment #%i ----------\n", name, st.zoneSegments );
				}
				block = next->next;
				continue;
			} else
#endif
				Com_Printf( "ERROR: block size does not touch the next block\n" );
		}
		if ( block->next->prev != block) {
			Com_Printf( "ERROR: next block doesn't have proper back link\n" );
		}
		if ( block->tag == TAG_FREE && block->next->tag == TAG_FREE ) {
			Com_Printf( "ERROR: two consecutive free blocks\n" );
		}
		block = block->next;
	}

	// export stats
	if ( stats ) {
		memcpy( stats, &st, sizeof( *stats ) );
	}
}


/*
=================
Com_Meminfo_f
=================
*/
static void Com_Meminfo_f( void ) {
	zone_stats_t st;
	int		unused;

	Com_Printf( "%8i bytes total hunk\n", s_hunkTotal );
	Com_Printf( "\n" );
	Com_Printf( "%8i low mark\n", hunk_low.mark );
	Com_Printf( "%8i low permanent\n", hunk_low.permanent );
	if ( hunk_low.temp != hunk_low.permanent ) {
		Com_Printf( "%8i low temp\n", hunk_low.temp );
	}
	Com_Printf( "%8i low tempHighwater\n", hunk_low.tempHighwater );
	Com_Printf( "\n" );
	Com_Printf( "%8i high mark\n", hunk_high.mark );
	Com_Printf( "%8i high permanent\n", hunk_high.permanent );
	if ( hunk_high.temp != hunk_high.permanent ) {
		Com_Printf( "%8i high temp\n", hunk_high.temp );
	}
	Com_Printf( "%8i high tempHighwater\n", hunk_high.tempHighwater );
	Com_Printf( "\n" );
	Com_Printf( "%8i total hunk in use\n", hunk_low.permanent + hunk_high.permanent );
	unused = 0;
	if ( hunk_low.tempHighwater > hunk_low.permanent ) {
		unused += hunk_low.tempHighwater - hunk_low.permanent;
	}
	if ( hunk_high.tempHighwater > hunk_high.permanent ) {
		unused += hunk_high.tempHighwater - hunk_high.permanent;
	}
	Com_Printf( "%8i unused highwater\n", unused );
	Com_Printf( "\n" );

	Zone_Stats( "main", mainzone, !Q_stricmp( Cmd_Argv(1), "main" ) || !Q_stricmp( Cmd_Argv(1), "all" ), &st );
	Com_Printf( "%8i bytes total main zone\n\n", mainzone->size );
	Com_Printf( "%8i bytes in %i main zone blocks%s\n", st.zoneBytes, st.zoneBlocks,
		st.zoneSegments > 1 ? va( " and %i segments", st.zoneSegments ) : "" );
	Com_Printf( "        %8i bytes in botlib\n", st.botlibBytes );
	Com_Printf( "        %8i bytes in renderer\n", st.rendererBytes );
	Com_Printf( "        %8i bytes in other\n", st.zoneBytes - ( st.botlibBytes + st.rendererBytes ) );
	Com_Printf( "        %8i bytes in %i free blocks\n", st.freeBytes, st.freeBlocks );
	if ( st.freeBlocks > 1 ) {
		Com_Printf( "        (largest: %i bytes, smallest: %i bytes)\n\n", st.freeLargest, st.freeSmallest );
	}

	Zone_Stats( "small", smallzone, !Q_stricmp( Cmd_Argv(1), "small" ) || !Q_stricmp( Cmd_Argv(1), "all" ), &st );
	Com_Printf( "%8i bytes total small zone\n\n", smallzone->size );
	Com_Printf( "%8i bytes in %i small zone blocks%s\n", st.zoneBytes, st.zoneBlocks,
		st.zoneSegments > 1 ? va( " and %i segments", st.zoneSegments ) : "" );
	Com_Printf( "        %8i bytes in %i free blocks\n", st.freeBytes, st.freeBlocks );
	if ( st.freeBlocks > 1 ) {
		Com_Printf( "        (largest: %i bytes, smallest: %i bytes)\n\n", st.freeLargest, st.freeSmallest );
	}
}


/*
===============
Com_TouchMemory

Touch all known used data to make sure it is paged in
===============
*/
unsigned int Com_TouchMemory( void ) {
	const memblock_t *block;
	const memzone_t *zone;
	int		start, end;
	int		i, j;
	unsigned int sum;

	Z_CheckHeap();

	start = Sys_Milliseconds();

	sum = 0;

	j = hunk_low.permanent >> 2;
	for ( i = 0 ; i < j ; i+=64 ) {			// only need to touch each page
		sum += ((unsigned int *)s_hunkData)[i];
	}

	i = ( s_hunkTotal - hunk_high.permanent ) >> 2;
	j = hunk_high.permanent >> 2;
	for (  ; i < j ; i+=64 ) {			// only need to touch each page
		sum += ((unsigned int *)s_hunkData)[i];
	}

	zone = mainzone;
	for (block = zone->blocklist.next ; ; block = block->next) {
		if ( block->tag != TAG_FREE ) {
			j = block->size >> 2;
			for ( i = 0 ; i < j ; i+=64 ) {				// only need to touch each page
				sum += ((unsigned int *)block)[i];
			}
		}
		if ( block->next == &zone->blocklist ) {
			break; // all blocks have been hit
		}
	}

	end = Sys_Milliseconds();

	Com_Printf( "Com_TouchMemory: %i msec\n", end - start );

	return sum; // just to silent compiler warning
}


/*
=================
Com_InitSmallZoneMemory
=================
*/
static void Com_InitSmallZoneMemory( void ) {
	static byte s_buf[ 512 * 1024 ];
	int smallZoneSize;

	smallZoneSize = sizeof( s_buf );
	Com_Memset( s_buf, 0, smallZoneSize );
	smallzone = (memzone_t *)s_buf;
	Z_ClearZone( smallzone, smallzone, smallZoneSize, 1 );
}


/*
=================
Com_InitZoneMemory
=================
*/
static void Com_InitZoneMemory( void ) {
	int		mainZoneSize;
	cvar_t	*cv;

	// Please note: com_zoneMegs can only be set on the command line, and
	// not in q3config.cfg or Com_StartupVariable, as they haven't been
	// executed by this point. It's a chicken and egg problem. We need the
	// memory manager configured to handle those places where you would
	// configure the memory manager.

	// allocate the random block zone
	cv = Cvar_Get( "com_zoneMegs", XSTRING( DEF_COMZONEMEGS ), CVAR_LATCH | CVAR_ARCHIVE );
	Cvar_CheckRange( cv, "1", NULL, CV_INTEGER );
#ifndef DEDICATED
	if ( Com_GameIsSTVEFSP() ) {
		// Large SP loads need a contiguous allocation beyond the 64 MiB zone.
		// Reserve that room before the x86 renderer fragments address space;
		// a late 66 MiB segment can fail despite ample total free memory.
		if ( cv->integer < MIN_STVEF_SP_COMZONEMEGS ) {
			Com_Printf( "com_zoneMegs %i is below what Elite Force SP needs here; using %i.\n",
				cv->integer, MIN_STVEF_SP_COMZONEMEGS );
			cv = Cvar_Set2( "com_zoneMegs", XSTRING( MIN_STVEF_SP_COMZONEMEGS ), qtrue );
		}
		Cvar_CheckRange( cv, XSTRING( MIN_STVEF_SP_COMZONEMEGS ), NULL, CV_INTEGER );
	}
#endif
	Cvar_SetDescription( cv, "Initial amount of memory (RAM) allocated for the main block zone (in MB)." );

#ifndef USE_MULTI_SEGMENT
	if ( cv->integer < DEF_COMZONEMEGS )
		mainZoneSize = 1024 * 1024 * DEF_COMZONEMEGS;
	else
#endif
		mainZoneSize = cv->integer * 1024 * 1024;

	mainzone = calloc( mainZoneSize, 1 );
	if ( !mainzone ) {
		Com_Error( ERR_FATAL, "Zone data failed to allocate %i megs", mainZoneSize / (1024*1024) );
	}
	Z_ClearZone( mainzone, mainzone, mainZoneSize, 1 );
}


/*
=================
Hunk_Log
=================
*/
void Hunk_Log( void ) {
	hunkblock_t	*block;
	char		buf[4096];
	int size, numBlocks;

	if ( logfile == FS_INVALID_HANDLE || !FS_Initialized() )
		return;

	size = 0;
	numBlocks = 0;
	Com_sprintf(buf, sizeof(buf), "\r\n================\r\nHunk log\r\n================\r\n");
	FS_Write(buf, strlen(buf), logfile);
	for (block = hunkblocks ; block; block = block->next) {
#ifdef HUNK_DEBUG
		Com_sprintf(buf, sizeof(buf), "size = %8d: %s, line: %d (%s)\r\n", block->size, block->file, block->line, block->label);
		FS_Write(buf, strlen(buf), logfile);
#endif
		size += block->size;
		numBlocks++;
	}
	Com_sprintf(buf, sizeof(buf), "%d Hunk memory\r\n", size);
	FS_Write(buf, strlen(buf), logfile);
	Com_sprintf(buf, sizeof(buf), "%d hunk blocks\r\n", numBlocks);
	FS_Write(buf, strlen(buf), logfile);
}


/*
=================
Hunk_SmallLog
=================
*/
#ifdef HUNK_DEBUG
void Hunk_SmallLog( void ) {
	hunkblock_t	*block, *block2;
	char		buf[4096];
	int size, locsize, numBlocks;

	if ( logfile == FS_INVALID_HANDLE || !FS_Initialized() )
		return;

	for (block = hunkblocks ; block; block = block->next) {
		block->printed = qfalse;
	}
	size = 0;
	numBlocks = 0;
	Com_sprintf(buf, sizeof(buf), "\r\n================\r\nHunk Small log\r\n================\r\n");
	FS_Write(buf, strlen(buf), logfile);
	for (block = hunkblocks; block; block = block->next) {
		if (block->printed) {
			continue;
		}
		locsize = block->size;
		for (block2 = block->next; block2; block2 = block2->next) {
			if (block->line != block2->line) {
				continue;
			}
			if (Q_stricmp(block->file, block2->file)) {
				continue;
			}
			size += block2->size;
			locsize += block2->size;
			block2->printed = qtrue;
		}
		Com_sprintf(buf, sizeof(buf), "size = %8d: %s, line: %d (%s)\r\n", locsize, block->file, block->line, block->label);
		FS_Write(buf, strlen(buf), logfile);
		size += block->size;
		numBlocks++;
	}
	Com_sprintf(buf, sizeof(buf), "%d Hunk memory\r\n", size);
	FS_Write(buf, strlen(buf), logfile);
	Com_sprintf(buf, sizeof(buf), "%d hunk blocks\r\n", numBlocks);
	FS_Write(buf, strlen(buf), logfile);
}
#endif


/*
=================
Com_InitHunkMemory
=================
*/
static void Com_InitHunkMemory( void ) {
	cvar_t	*cv;

	// make sure the file system has allocated and "not" freed any temp blocks
	// this allows the config and product id files ( journal files too ) to be loaded
	// by the file system without redundant routines in the file system utilizing different
	// memory systems
	if ( FS_LoadStack() != 0 ) {
		Com_Error( ERR_FATAL, "Hunk initialization failed. File system load stack not zero" );
	}

	// allocate the stack based hunk allocator
	cv = Cvar_Get( "com_hunkMegs", XSTRING( DEF_COMHUNKMEGS ), CVAR_LATCH | CVAR_ARCHIVE );
#ifndef DEDICATED
	// Enemy Territory's own configuration asks for 56 megabytes, sized for its
	// original engine. This client keeps more of a map on the hunk: the six
	// official maps peak between 60 and 70 megabytes here, where the original
	// recorded 36 to 47. The floor leaves room for larger custom maps.
	if ( Com_GameIsWolfET() ) {
		// The range check below would raise a lower value as well; setting
		// the floor first says why, in Enemy Territory's terms.
		if ( cv->integer < MIN_WOLFET_COMHUNKMEGS ) {
			Com_Printf( "com_hunkMegs %i is below what Enemy Territory's maps need here; using %i.\n",
				cv->integer, MIN_WOLFET_COMHUNKMEGS );
			cv = Cvar_Set2( "com_hunkMegs", XSTRING( MIN_WOLFET_COMHUNKMEGS ), qtrue );
		}
		Cvar_CheckRange( cv, XSTRING( MIN_WOLFET_COMHUNKMEGS ), NULL, CV_INTEGER );
	} else
	if ( Com_GameIsSTVEF() ) {
		// Retail's 36/47 MiB settings predate the shared engine's larger
		// records, renderer allocations and Vulkan's 32 MiB upload scratch.
		// SP's borg6/stasis2 also exceed 128 MiB during temporary allocations;
		// Holomatch's complete installed inventory fits its smaller floor.
		const int minimumMegs = Com_GameIsSTVEFSP() ? MIN_STVEF_SP_COMHUNKMEGS : MIN_STVEF_MP_COMHUNKMEGS;
		const char *minimumText = Com_GameIsSTVEFSP() ? XSTRING( MIN_STVEF_SP_COMHUNKMEGS ) : XSTRING( MIN_STVEF_MP_COMHUNKMEGS );
		if ( cv->integer < minimumMegs ) {
			Com_Printf( "com_hunkMegs %i is below what Elite Force's maps need here; using %i.\n",
				cv->integer, minimumMegs );
			cv = Cvar_Set2( "com_hunkMegs", minimumText, qtrue );
		}
		Cvar_CheckRange( cv, minimumText, NULL, CV_INTEGER );
	} else
#endif
	Cvar_CheckRange( cv, XSTRING( MIN_COMHUNKMEGS ), NULL, CV_INTEGER );
	Cvar_SetDescription( cv, "The size of the hunk memory segment." );

#if !defined(DEDICATED) && !defined(_WIN64) && !defined(__LP64__) && !(defined(UINTPTR_MAX) && UINTPTR_MAX > 0xffffffffu)
	if ( cv->integer > 512 ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: com_hunkMegs %i reserves a large share of 32-bit virtual address space and may leave too little room for GPU drivers or renderer buffers; 256-512 is recommended.\n",
			cv->integer );
	}
#endif

	s_hunkTotal = cv->integer * 1024 * 1024;

	s_hunkData = calloc( s_hunkTotal + 63, 1 );
	if ( !s_hunkData ) {
		Com_Error( ERR_FATAL, "Hunk data failed to allocate %i megs", s_hunkTotal / (1024*1024) );
	}

	// cacheline align
	s_hunkData = PADP( s_hunkData, 64 );
	Hunk_Clear();

	Cmd_AddCommand( "meminfo", Com_Meminfo_f );
#ifdef ZONE_DEBUG
	Cmd_AddCommand( "zonelog", Z_LogHeap );
#endif
#ifdef HUNK_DEBUG
	Cmd_AddCommand( "hunklog", Hunk_Log );
	Cmd_AddCommand( "hunksmalllog", Hunk_SmallLog );
#endif
}


/*
====================
Hunk_IsInitialized
====================
*/
qboolean Hunk_IsInitialized( void ) {
	return s_hunkData != NULL ? qtrue : qfalse;
}


/*
====================
Hunk_MemoryRemaining
====================
*/
int	Hunk_MemoryRemaining( void ) {
	int		low, high;

	low = hunk_low.permanent > hunk_low.temp ? hunk_low.permanent : hunk_low.temp;
	high = hunk_high.permanent > hunk_high.temp ? hunk_high.permanent : hunk_high.temp;

	return s_hunkTotal - ( low + high );
}


/*
===================
Hunk_SetMark

The server calls this after the level and game VM have been loaded
===================
*/
void Hunk_SetMark( void ) {
	hunk_low.mark = hunk_low.permanent;
	hunk_high.mark = hunk_high.permanent;
}


/*
=================
Hunk_ClearToMark

The client calls this before starting a vid_restart or snd_restart
=================
*/
void Hunk_ClearToMark( void ) {
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_ClearToMark" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );
	hunk_low.permanent = hunk_low.temp = hunk_low.mark;
	hunk_high.permanent = hunk_high.temp = hunk_high.mark;
	FS_FreeHeapFileBuffers();
}


/*
=================
Hunk_CheckMark
=================
*/
qboolean Hunk_CheckMark( void ) {
	if( hunk_low.mark || hunk_high.mark ) {
		return qtrue;
	}
	return qfalse;
}

void CL_ShutdownCGame( void );
void CL_ShutdownUI( void );
void SV_ShutdownGameProgs( void );

/*
=================
Hunk_Clear

The server calls this before shutting down or loading a new map
=================
*/
static void Hunk_ClearInternal( qboolean preserveGame ) {
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_Clear" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_RENDERER );

#ifndef DEDICATED
	CL_ShutdownCGame();
	CL_ShutdownUI();
#endif
	if ( !preserveGame ) SV_ShutdownGameProgs();
#ifndef DEDICATED
	CIN_CloseAllVideos();
#endif
	hunk_low.mark = 0;
	hunk_low.permanent = 0;
	hunk_low.temp = 0;
	hunk_low.tempHighwater = 0;

	hunk_high.mark = 0;
	hunk_high.permanent = 0;
	hunk_high.temp = 0;
	hunk_high.tempHighwater = 0;

	hunk_permanent = &hunk_low;
	hunk_temp = &hunk_high;

	FS_FreeHeapFileBuffers();

	Com_Printf( "Hunk_Clear: reset the hunk ok\n" );
	VM_ClearExcept( preserveGame ? VM_GAME : VM_COUNT );
#ifdef HUNK_DEBUG
	hunkblocks = NULL;
#endif
}

void Hunk_Clear( void ) {
	Hunk_ClearInternal( qfalse );
}

void Hunk_ClearForMap( void ) {
	Hunk_ClearInternal( Com_GameIsQuake3IHV() ? qtrue : qfalse );
}


static void Hunk_SwapBanks( void ) {
	hunkUsed_t	*swap;

	// can't swap banks if there is any temp already allocated
	if ( hunk_temp->temp != hunk_temp->permanent ) {
		return;
	}

	// if we have a larger highwater mark on this side, start making
	// our permanent allocations here and use the other side for temp
	if ( hunk_temp->tempHighwater - hunk_temp->permanent >
		hunk_permanent->tempHighwater - hunk_permanent->permanent ) {
		swap = hunk_temp;
		hunk_temp = hunk_permanent;
		hunk_permanent = swap;
	}
}


/*
=================
Hunk_Alloc

Allocate permanent (until the hunk is cleared) memory
=================
*/
#ifdef HUNK_DEBUG
void *Hunk_AllocDebug( int size, ha_pref preference, const char *label, const char *file, int line ) {
#else
void *Hunk_Alloc( int size, ha_pref preference ) {
#endif
	void	*buf;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_Alloc" );
#endif

	if ( s_hunkData == NULL)
	{
		Com_Error( ERR_FATAL, "Hunk_Alloc: Hunk memory system not initialized" );
	}

	// A size computed from a damaged file can be negative or wrap; refuse it
	// before the padding and the bank sum below wrap too, as
	// Hunk_AllocateTempMemory does, rather than clearing memory off the hunk.
	if ( size < 0 || size > INT_MAX - 64 - (int)sizeof( hunkblock_t ) ) {
		Com_Error( ERR_DROP, "Hunk_Alloc: invalid size %i", size );
	}

	// can't do preference if there is any temp allocated
	if (preference == h_dontcare || hunk_temp->temp != hunk_temp->permanent) {
		Hunk_SwapBanks();
	} else {
		if (preference == h_low && hunk_permanent != &hunk_low) {
			Hunk_SwapBanks();
		} else if (preference == h_high && hunk_permanent != &hunk_high) {
			Hunk_SwapBanks();
		}
	}

#ifdef HUNK_DEBUG
	size += sizeof(hunkblock_t);
#endif

	// round to cacheline
	size = PAD( size, 64 );

	// the banks never hold more than the total, so this cannot wrap
	if ( size > s_hunkTotal - hunk_low.temp - hunk_high.temp ) {
#ifdef HUNK_DEBUG
		Hunk_Log();
		Hunk_SmallLog();

		Com_Error(ERR_DROP, "Hunk_Alloc failed on %i: %s, line: %d (%s)", size, file, line, label);
#else
		Com_Error(ERR_DROP, "Hunk_Alloc failed on %i", size);
#endif
	}

	if ( hunk_permanent == &hunk_low ) {
		buf = (void *)(s_hunkData + hunk_permanent->permanent);
		hunk_permanent->permanent += size;
	} else {
		hunk_permanent->permanent += size;
		buf = (void *)(s_hunkData + s_hunkTotal - hunk_permanent->permanent );
	}

	hunk_permanent->temp = hunk_permanent->permanent;

	Com_Memset( buf, 0, size );

#ifdef HUNK_DEBUG
	{
		hunkblock_t *block;

		block = (hunkblock_t *) buf;
		block->size = size - sizeof(hunkblock_t);
		block->file = file;
		block->label = label;
		block->line = line;
		block->next = hunkblocks;
		hunkblocks = block;
		buf = ((byte *) buf) + sizeof(hunkblock_t);
	}
#endif
	return buf;
}


/*
=================
Hunk_AllocateTempMemory

This is used by the file loading system.
Multiple files can be loaded in temporary memory.
When the files-in-use count reaches zero, all temp memory will be deleted
=================
*/
void *Hunk_AllocateTempMemory( int size ) {
	void		*buf;
	hunkHeader_t	*hdr;
	const size_t overhead = s_hunkData == NULL
		? sizeof( memblock_t ) + 4u : sizeof( hunkHeader_t );

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_AllocateTempMemory" );
#endif

	// Include alignment and the selected allocator's header before int math.
	if ( size < 0 || (size_t) size + overhead + sizeof( intptr_t ) - 1u > INT_MAX ) {
		Com_Error( ERR_DROP, "Hunk_AllocateTempMemory: invalid size %i", size );
	}

	// return a Z_Malloc'd block if the hunk has not been initialized
	// this allows the config and product id files ( journal files too ) to be loaded
	// by the file system without redundant routines in the file system utilizing different
	// memory systems
	if ( s_hunkData == NULL )
	{
		return Z_Malloc(size);
	}

	Hunk_SwapBanks();

	size = PAD(size, sizeof(intptr_t)) + sizeof( hunkHeader_t );

	if ( (uint64_t) hunk_temp->temp + hunk_permanent->permanent + size > (uint64_t) s_hunkTotal ) {
		Com_Error( ERR_DROP, "Hunk_AllocateTempMemory: failed on %i", size );
	}

	if ( hunk_temp == &hunk_low ) {
		buf = (void *)(s_hunkData + hunk_temp->temp);
		hunk_temp->temp += size;
	} else {
		hunk_temp->temp += size;
		buf = (void *)(s_hunkData + s_hunkTotal - hunk_temp->temp );
	}

	if ( hunk_temp->temp > hunk_temp->tempHighwater ) {
		hunk_temp->tempHighwater = hunk_temp->temp;
	}

	hdr = (hunkHeader_t *)buf;
	buf = (void *)(hdr+1);

	hdr->magic = HUNK_MAGIC;
	hdr->size = size;

	// don't bother clearing, because we are going to load a file over it
	return buf;
}


/*
==================
Hunk_FreeTempMemory
==================
*/
void Hunk_FreeTempMemory( void *buf ) {
	hunkHeader_t	*hdr;

#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_FreeTempMemory" );
#endif

	// free with Z_Free if the hunk has not been initialized
	// this allows the config and product id files ( journal files too ) to be loaded
	// by the file system without redundant routines in the file system utilizing different
	// memory systems
	if ( s_hunkData == NULL )
	{
		Z_Free(buf);
		return;
	}

	hdr = ( (hunkHeader_t *)buf ) - 1;
	if ( hdr->magic != HUNK_MAGIC ) {
		Com_Error( ERR_FATAL, "Hunk_FreeTempMemory: bad magic" );
	}

	hdr->magic = HUNK_FREE_MAGIC;

	// this only works if the files are freed in stack order,
	// otherwise the memory will stay around until Hunk_ClearTempMemory
	if ( hunk_temp == &hunk_low ) {
		if ( hdr == (void *)(s_hunkData + hunk_temp->temp - hdr->size ) ) {
			hunk_temp->temp -= hdr->size;
		} else {
			Com_Printf( "Hunk_FreeTempMemory: not the final block\n" );
		}
	} else {
		if ( hdr == (void *)(s_hunkData + s_hunkTotal - hunk_temp->temp ) ) {
			hunk_temp->temp -= hdr->size;
		} else {
			Com_Printf( "Hunk_FreeTempMemory: not the final block\n" );
		}
	}
}


/*
=================
Hunk_ClearTempMemory

The temp space is no longer needed.  If we have left more
touched but unused memory on this side, have future
permanent allocs use this side.
=================
*/
void Hunk_ClearTempMemory( void ) {
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "Hunk_ClearTempMemory" );
#endif
	if ( s_hunkData != NULL ) {
		hunk_temp->temp = hunk_temp->permanent;
	}
}

/*
===================================================================

EVENTS AND JOURNALING

In addition to these events, .cfg files are also copied to the
journaled file
===================================================================
*/

#define	MAX_PUSHED_EVENTS 256
static unsigned int com_pushedEventsHead = 0;
static unsigned int com_pushedEventsTail = 0;
static sysEvent_t com_pushedEvents[MAX_PUSHED_EVENTS];


/*
=================
Com_InitJournaling
=================
*/
static void Com_InitJournaling( void ) {
	if ( !com_journal->integer ) {
		return;
	}

	if ( com_journal->integer == 1 ) {
		Com_Printf( "Journaling events\n" );
		com_journalFile = FS_FOpenFileWrite( "journal.dat" );
		com_journalDataFile = FS_FOpenFileWrite( "journaldata.dat" );
	} else if ( com_journal->integer == 2 ) {
		Com_Printf( "Replaying journaled events\n" );
		FS_FOpenFileRead( "journal.dat", &com_journalFile, qtrue );
		FS_FOpenFileRead( "journaldata.dat", &com_journalDataFile, qtrue );
	}

	if ( com_journalFile == FS_INVALID_HANDLE || com_journalDataFile == FS_INVALID_HANDLE ) {
		Cvar_Set( "com_journal", "0" );
		if ( com_journalFile != FS_INVALID_HANDLE ) {
			FS_FCloseFile( com_journalFile );
			com_journalFile = FS_INVALID_HANDLE;
		}
		if ( com_journalDataFile != FS_INVALID_HANDLE ) {
			FS_FCloseFile( com_journalDataFile );
			com_journalDataFile = FS_INVALID_HANDLE;
		}
		Com_Printf( "Couldn't open journal files\n" );
	}
}


/*
========================================================================

EVENT LOOP

========================================================================
*/

#define MAX_QUED_EVENTS		256
#define MASK_QUED_EVENTS	( MAX_QUED_EVENTS - 1 )

static sysEvent_t			eventQue[ MAX_QUED_EVENTS ];
static sysEvent_t			*lastEvent = eventQue + MAX_QUED_EVENTS - 1;
static unsigned int			eventHead = 0;
static unsigned int			eventTail = 0;

static const char *Sys_EventName( sysEventType_t evType ) {

	static const char *evNames[ SE_MAX ] = {
		"SE_NONE",
		"SE_KEY",
		"SE_CHAR",
		"SE_MOUSE",
		"SE_MOUSE_ABSOLUTE",
		"SE_JOYSTICK_AXIS",
		"SE_CONSOLE",
		"SE_INPUT_RESET",
		"SE_MOUSE_RESET"
	};

	if ( (unsigned)evType >= ARRAY_LEN( evNames ) ) {
		return "SE_UNKNOWN";
	} else {
		return evNames[ evType ];
	}
}


static int Sys_SaturatingAddInt( int lhs, int rhs ) {
	if ( rhs > 0 && lhs > INT_MAX - rhs ) {
		return INT_MAX;
	}
	if ( rhs < 0 && lhs < INT_MIN - rhs ) {
		return INT_MIN;
	}
	return lhs + rhs;
}


static void Sys_DiscardOldestEvent( void ) {
	sysEvent_t *discarded;

	if ( eventHead == eventTail ) {
		return;
	}

	discarded = &eventQue[ eventTail & MASK_QUED_EVENTS ];
	if ( discarded->evPtr ) {
		Z_Free( discarded->evPtr );
		discarded->evPtr = NULL;
	}
	eventTail++;
}


/*
================
Sys_QueEvent

A time of 0 will get the current time
Ptr should either be null, or point to a block of data that can
be freed by the game later.
================
*/
void Sys_QueEvent( int evTime, sysEventType_t evType, int value, int value2, int ptrLength, void *ptr ) {
	sysEvent_t	*ev;

#if 0
	Com_Printf( "%-10s: evTime=%i, evTail=%i, evHead=%i\n",
		Sys_EventName( evType ), evTime, eventTail, eventHead );
#endif

	if ( evTime == 0 ) {
		evTime = Sys_Milliseconds();
	}

	// try to combine all sequential mouse moves in one event
	if ( evType == SE_MOUSE && lastEvent->evType == SE_MOUSE && eventHead != eventTail ) {
		lastEvent->evValue = Sys_SaturatingAddInt( lastEvent->evValue, value );
		lastEvent->evValue2 = Sys_SaturatingAddInt( lastEvent->evValue2, value2 );
		lastEvent->evTime = evTime;
		return;
	}
	// Absolute menu/browser positions cannot be summed like relative gameplay
	// deltas. Retain only the newest consecutive position, matching the latest
	// system cursor sample without growing the queue.
	if ( evType == SE_MOUSE_ABSOLUTE && lastEvent->evType == SE_MOUSE_ABSOLUTE
		&& eventHead != eventTail ) {
		lastEvent->evValue = value;
		lastEvent->evValue2 = value2;
		lastEvent->evTime = evTime;
		return;
	}

	if ( eventHead - eventTail >= MAX_QUED_EVENTS ) {
		Com_Printf( "%s(type=%s,keys=(%i,%i),time=%i): overflow; recovering input state\n",
			__func__, Sys_EventName( evType ), value, value2, evTime );

		// A silently discarded release can leave a +binding held forever. Make
		// room for an ordered reset immediately before the newest event, so all
		// retained transitions are balanced even under an input flood.
		Sys_DiscardOldestEvent();
		if ( evType != SE_INPUT_RESET ) {
			Sys_DiscardOldestEvent();
			Sys_QueEvent( evTime, SE_INPUT_RESET, 0, 0, 0, NULL );
		}
	}

	ev = &eventQue[ eventHead & MASK_QUED_EVENTS ];
	eventHead++;

	ev->evTime = evTime;
	ev->evType = evType;
	ev->evValue = value;
	ev->evValue2 = value2;
	ev->evPtrLength = ptrLength;
	ev->evPtr = ptr;

	lastEvent = ev;
}


/*
================
Com_GetSystemEvent
================
*/
static sysEvent_t Com_GetSystemEvent( void )
{
	sysEvent_t  ev;
	const char	*s;
	int			evTime;

	// return if we have data
	if ( eventHead - eventTail > 0 )
		return eventQue[ ( eventTail++ ) & MASK_QUED_EVENTS ];

	Sys_SendKeyEvents();

	evTime = Sys_Milliseconds();

	// check for console commands
	s = Sys_ConsoleInput();
	if ( s )
	{
		char  *b;
		int   len;

		len = strlen( s ) + 1;
		b = Z_Malloc( len );
		strcpy( b, s );
		Sys_QueEvent( evTime, SE_CONSOLE, 0, 0, len, b );
	}

	// return if we have data
	if ( eventHead - eventTail > 0 )
		return eventQue[ ( eventTail++ ) & MASK_QUED_EVENTS ];

	// create an empty event to return
	memset( &ev, 0, sizeof( ev ) );
	ev.evTime = evTime;

	return ev;
}


/*
=================
Com_GetRealEvent
=================
*/
static sysEvent_t Com_GetRealEvent( void ) {

	// get or save an event from/to the journal file
	if ( com_journalFile != FS_INVALID_HANDLE ) {
		int			r;
		sysEvent_t	ev;

		if ( com_journal->integer == 2 ) {
			Sys_SendKeyEvents();
			r = FS_Read( &ev, sizeof(ev), com_journalFile );
			if ( r != sizeof(ev) ) {
				Com_Error( ERR_FATAL, "Error reading from journal file" );
			}
			if ( ev.evPtrLength ) {
				ev.evPtr = Z_Malloc( ev.evPtrLength );
				r = FS_Read( ev.evPtr, ev.evPtrLength, com_journalFile );
				if ( r != ev.evPtrLength ) {
					Com_Error( ERR_FATAL, "Error reading from journal file" );
				}
			}
		} else {
			ev = Com_GetSystemEvent();

			// write the journal value out if needed
			if ( com_journal->integer == 1 ) {
				r = FS_Write( &ev, sizeof(ev), com_journalFile );
				if ( r != sizeof(ev) ) {
					Com_Error( ERR_FATAL, "Error writing to journal file" );
				}
				if ( ev.evPtrLength ) {
					r = FS_Write( ev.evPtr, ev.evPtrLength, com_journalFile );
					if ( r != ev.evPtrLength ) {
						Com_Error( ERR_FATAL, "Error writing to journal file" );
					}
				}
			}
		}

		return ev;
	}

	return Com_GetSystemEvent();
}


/*
=================
Com_InitPushEvent
=================
*/
static void Com_InitPushEvent( void ) {
  // clear the static buffer array
  // this requires SE_NONE to be accepted as a valid but NOP event
  memset( com_pushedEvents, 0, sizeof(com_pushedEvents) );
  // reset counters while we are at it
  // beware: GetEvent might still return an SE_NONE from the buffer
  com_pushedEventsHead = 0;
  com_pushedEventsTail = 0;
}


static void Com_DiscardOldestPushedEvent( void ) {
	sysEvent_t *discarded;

	if ( com_pushedEventsHead == com_pushedEventsTail ) {
		return;
	}

	discarded = &com_pushedEvents[
		com_pushedEventsTail & ( MAX_PUSHED_EVENTS - 1 ) ];
	if ( discarded->evPtr ) {
		Z_Free( discarded->evPtr );
		discarded->evPtr = NULL;
	}
	com_pushedEventsTail++;
}


/*
=================
Com_PushEvent
=================
*/
static void Com_PushEvent( const sysEvent_t *event ) {
	sysEvent_t		*ev;
	static int printedWarning = 0;

	if ( com_pushedEventsHead - com_pushedEventsTail >= MAX_PUSHED_EVENTS ) {
		sysEvent_t resetEvent;

		// don't print the warning constantly, or it can give time for more...
		if ( !printedWarning ) {
			printedWarning = qtrue;
			Com_Printf( "WARNING: Com_PushEvent overflow; recovering input state\n" );
		}

		// Match the system queue's recovery contract. Losing an arbitrary
		// release while Com_Milliseconds temporarily owns events must not leave
		// a binding held after those events are replayed.
		Com_DiscardOldestPushedEvent();
		if ( event->evType != SE_INPUT_RESET ) {
			Com_DiscardOldestPushedEvent();
			memset( &resetEvent, 0, sizeof( resetEvent ) );
			resetEvent.evTime = event->evTime;
			resetEvent.evType = SE_INPUT_RESET;
			ev = &com_pushedEvents[
				com_pushedEventsHead & ( MAX_PUSHED_EVENTS - 1 ) ];
			*ev = resetEvent;
			com_pushedEventsHead++;
		}
	} else {
		printedWarning = qfalse;
	}

	ev = &com_pushedEvents[
		com_pushedEventsHead & ( MAX_PUSHED_EVENTS - 1 ) ];
	*ev = *event;
	com_pushedEventsHead++;
}


/*
=================
Com_GetEvent
=================
*/
static sysEvent_t Com_GetEvent( void ) {
	if ( com_pushedEventsHead - com_pushedEventsTail > 0 ) {
		return com_pushedEvents[ (com_pushedEventsTail++) & (MAX_PUSHED_EVENTS-1) ];
	}
	return Com_GetRealEvent();
}


/*
=================
Com_RunAndTimeServerPacket
=================
*/
void Com_RunAndTimeServerPacket( const netadr_t *evFrom, msg_t *buf ) {
	int		t1, t2, msec;
#ifdef FNTECH3_PROFILE_H
	comProfileToken_t profPacket;
	Com_ProfileBeginFast( &profPacket, COM_PROF_CAT_SERVER, "server.packet_event", NULL,
		0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif

	t1 = 0;

	if ( com_speeds->integer ) {
		t1 = Sys_Milliseconds ();
	}

	SV_PacketEvent( evFrom, buf );

	if ( com_speeds->integer ) {
		t2 = Sys_Milliseconds ();
		msec = t2 - t1;
		if ( com_speeds->integer == 3 ) {
			Com_Printf( "SV_PacketEvent time: %i\n", msec );
		}
	}
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profPacket, 1u, buf ? (uint64_t)buf->cursize : 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
}


/*
=================
Com_EventLoop

Returns last event time
=================
*/
int Com_EventLoop( void ) {
	sysEvent_t	ev;

#ifndef DEDICATED
	byte		bufData[ MAX_GAME_MSGLEN_BUF ];
	msg_t		buf;

	MSG_Init( &buf, bufData, sizeof( bufData ) );
#endif // !DEDICATED

	while ( 1 ) {
		ev = Com_GetEvent();

		// if no more events are available
		if ( ev.evType == SE_NONE ) {
			// manually send packet events for the loopback channel
#ifndef DEDICATED
			netadr_t evFrom;
			while ( NET_GetLoopPacket( NS_CLIENT, &evFrom, &buf ) ) {
				CL_PacketEvent( &evFrom, &buf );
			}
			while ( NET_GetLoopPacket( NS_SERVER, &evFrom, &buf ) ) {
				// if the server just shut down, flush the events
				if ( com_sv_running->integer ) {
					Com_RunAndTimeServerPacket( &evFrom, &buf );
				}
			}
#endif // !DEDICATED
			return ev.evTime;
		}

		switch ( ev.evType ) {
#ifndef DEDICATED
		case SE_KEY:
			CL_KeyEvent( ev.evValue, ev.evValue2, ev.evTime );
			break;
		case SE_CHAR:
			CL_CharEvent( ev.evValue );
			break;
		case SE_MOUSE:
			CL_MouseEvent( ev.evValue, ev.evValue2 /*, ev.evTime*/ );
			break;
		case SE_MOUSE_ABSOLUTE:
			CL_MouseAbsoluteEvent( ev.evValue, ev.evValue2 );
			break;
		case SE_JOYSTICK_AXIS:
			CL_JoystickEvent( ev.evValue, ev.evValue2, ev.evTime );
			break;
#endif // !DEDICATED
		case SE_INPUT_RESET:
#ifndef DEDICATED
			CL_ResetInputState();
#endif
			break;
		case SE_MOUSE_RESET:
#ifndef DEDICATED
			CL_ResetMouseInputState( (unsigned int)ev.evValue );
#endif
			break;
		case SE_CONSOLE:
			Cbuf_AddText( (char *)ev.evPtr );
			Cbuf_AddText( "\n" );
			break;
		default:
				Com_Error( ERR_FATAL, "Com_EventLoop: bad event type %i", ev.evType );
			break;
		}

		// free any block data
		if ( ev.evPtr ) {
			Z_Free( ev.evPtr );
			ev.evPtr = NULL;
		}
	}

	return 0;	// never reached
}


/*
================
Com_Milliseconds

Can be used for profiling, but will be journaled accurately.

This is NOT a cheap clock. Draining the queue calls Sys_SendKeyEvents(), which
pumps the platform message loop; on Windows a single pump can block for several
milliseconds even when it produces no events, because the windowing and input
backends do their own device and window bookkeeping there. The returned value is
just the Sys_Milliseconds() sample taken by the terminating null event, so any
caller that only wants the current time must call Sys_Milliseconds() directly.
Reserve this for the main event loop and for journaled one-shot timestamps;
calling it from per-frame or per-object code reintroduces frame hitches.
================
*/
int Com_Milliseconds( void ) {

	sysEvent_t	ev;

	// get events and push them until we get a null event with the current time
	do {
		ev = Com_GetRealEvent();
		if ( ev.evType != SE_NONE ) {
			Com_PushEvent( &ev );
		}
	} while ( ev.evType != SE_NONE );

	return ev.evTime;
}

//============================================================================

/*
=============
Com_Error_f

Just throw a fatal error to
test error shutdown procedures
=============
*/
static void __attribute__((__noreturn__)) Com_Error_f (void) {
	if ( Cmd_Argc() > 1 ) {
		Com_Error( ERR_DROP, "Testing drop error" );
	} else {
		Com_Error( ERR_FATAL, "Testing fatal error" );
	}
}


/*
=============
Com_Freeze_f

Just freeze in place for a given number of seconds to test
error recovery
=============
*/
static void Com_Freeze_f( void ) {
	int		s;
	int		start, now;

	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "freeze <seconds>\n" );
		return;
	}
	s = atoi( Cmd_Argv(1) ) * 1000;

	start = Com_Milliseconds();

	while ( 1 ) {
		now = Com_Milliseconds();
		if ( now - start > s ) {
			break;
		}
	}
}


/*
=================
Com_OverflowStack

Recurses until the stack runs out: the depth test never passes first, and
each level keeps its frame until the one below it returns.
=================
*/
static int Com_OverflowStack( int depth ) {
	volatile byte frame[64];

	frame[0] = (byte)depth;
	if ( depth == INT_MAX ) {
		return frame[0];
	}
	frame[1] = (byte)Com_OverflowStack( depth + 1 );
	return frame[1];
}


/*
=================
Com_Crash_f

A way to force a bus error for development reasons; "crash stack" overflows
the stack instead
=================
*/
static void Com_Crash_f( void ) {
	if ( !Q_stricmp( Cmd_Argv( 1 ), "stack" ) ) {
		Com_OverflowStack( 0 );
		return;
	}
	* ( volatile int * ) 0 = 0x12345678;
}


/*
==================
Com_SelectRitualConfig

Ritual's Com_Init names the configuration by its `config` cvar: the name the
command line gives, if longer than one character, else the one it saved in
the registry, else config.cfg (alice.exe 0x004398ff..0x004399c8, fakk2.exe
1.02 0x0042e15f..0x0042e228). fnTech3 keeps no registry, so a name holds for
its launch only.
==================
*/
static void Com_SelectRitualConfig( void )
{
	Com_StartupVariable( "config" );
	if ( strlen( Cvar_Get( "config", "", 0 )->string ) <= 1 ) {
		Cvar_Set( "config", Com_GameProfile()->clientConfig );
	}
}


/*
==================
Com_ConfigFile

Ritual's engines also write the configuration back to the file the `config`
cvar names, as it stands then (alice.exe 0x00439eb0, fakk2.exe 1.02
0x0042e710). The default name keeps the profile's own file, which fnTech3's
dedicated server keeps apart as config_server.cfg. A name without an
extension is given .cfg, as `exec` reads it (fakk2.exe 0x0042c6d1); retail
wrote it bare (0x0042e650), so the file it wrote was never the one it read
back. As `writeconfig` does, a name no file may carry, such as a library's,
keeps the profile's own.
==================
*/
const char *Com_ConfigFile( void )
{
	static char name[MAX_QPATH];
	const char *config, *extension;

	if ( !Com_GameIsRitual() ) {
		return Com_GameConfigFile();
	}
	config = Cvar_VariableString( "config" );
	if ( !config[0] || !Q_stricmp( config, Com_GameProfile()->clientConfig ) ) {
		return Com_GameConfigFile();
	}
	Q_strncpyz( name, config, sizeof( name ) );
	COM_DefaultExtension( name, sizeof( name ), ".cfg" );
	return FS_AllowedExtension( name, qfalse, &extension ) ? name : Com_GameConfigFile();
}


/*
==================
Com_ExecuteCfg

For controlling environment variables
==================
*/
static void Com_ExecuteCfg( void )
{
	Cbuf_ExecuteText(EXEC_NOW, "exec default.cfg\n");
	Cbuf_Execute(); // Always execute after exec to prevent text buffer overflowing

	// Ritual's Com_Init queues menu.cfg after default.cfg, then the saved
	// configuration unless in safe mode, then localized.cfg and autoexec.cfg
	// (alice.exe 0x004398eb..0x00439a13). Heavy Metal: F.A.K.K.2's menu.cfg
	// holds its camera, skill and binding defaults.
	if ( Com_GameIsRitual() ) {
		Cbuf_ExecuteText( EXEC_NOW, "exec menu.cfg\n" );
		Cbuf_Execute();
		Com_SelectRitualConfig();
		if ( !Com_SafeMode() ) {
			Cbuf_ExecuteText( EXEC_NOW, va( "exec %s\n", Com_ConfigFile() ) );
			Cbuf_Execute();
		}
		Cbuf_ExecuteText( EXEC_NOW, "exec localized.cfg\n" );
		Cbuf_Execute();
		Cbuf_ExecuteText( EXEC_NOW, "exec autoexec.cfg\n" );
		Cbuf_Execute();
		return;
	}

	if ( !Com_GameIsQuakeLive() ) {
		const qboolean safeMode = Com_SafeMode();
		// Each local-config profile owns its filename. Q3 skips autoexec in
		// safe mode; RTCW's published startup sequence still executes it.
		if ( !safeMode ) {
			Cbuf_ExecuteText( EXEC_NOW, va( "exec %s\n", Com_GameConfigFile() ) );
			Cbuf_Execute();
		}
		if ( !safeMode || Com_GameIsRTCW() ) {
			Cbuf_ExecuteText( EXEC_NOW, "exec autoexec.cfg\n" );
			Cbuf_Execute();
		}
		return;
	}

	// fnTech3 keeps the managed QL client config at the active Steam profile
	// root. Until it has written one, retail's copy in <profile>/baseq3 is
	// imported (FS_ResolveProfileConfig); existing q3config.cfg files remain
	// the last one-way migration fallback when neither qzconfig.cfg exists.
	if ( !Com_SafeMode() ) {
		const qboolean legacyConfig = !FS_ProfileConfigExists( QL_CONFIG_HARDWARE_FILE );
		if ( !legacyConfig ) {
			Cbuf_ExecuteText( EXEC_NOW, "execq " QL_CONFIG_HARDWARE_FILE "\n" );
		} else {
			Cbuf_ExecuteText( EXEC_NOW, "execq " Q3CONFIG_CFG "\n" );
		}
		Cbuf_Execute();
		if ( legacyConfig ) {
			// Q3 archives compiled-QVM choices in this shared legacy filename.
			// Migrate user settings without selecting QVMs for retail QL. Later
			// QL configs/autoexec and command-line replay retain their overrides.
#ifndef DEDICATED
			Cvar_Set( "vm_ui", "0" );
			Cvar_Set( "vm_cgame", "0" );
#endif
			Cvar_Set( "vm_game", "0" );
		}
	}

#ifndef DEDICATED
	Cbuf_ExecuteText( EXEC_NOW, "execq " QL_CONFIG_REPLICATE_FILE "\n" );
#else
	Cbuf_ExecuteText( EXEC_NOW, "execq server.cfg\n" );
#endif
	Cbuf_Execute();

	Cbuf_ExecuteText( EXEC_NOW, "execq autoexec.cfg\n" );
	Cbuf_Execute();
}


/*
==================
Com_GameRestart

Change to a new mod properly with cleaning up cvars before switching.
==================
*/
void Com_GameRestart( int checksumFeed, qboolean clientRestart )
{
	static qboolean com_gameRestarting = qfalse;

	// make sure no recursion can be triggered
	if ( !com_gameRestarting && com_fullyInitialized )
	{
		com_gameRestarting = qtrue;
#ifndef DEDICATED
		if ( clientRestart )
		{
			CL_Disconnect( qfalse );
			CL_ShutdownAll();
			CL_ClearMemory(); // Hunk_Clear(); // -EC-
		}
#endif

		// Kill server if we have one
		if ( com_sv_running->integer )
			SV_Shutdown( "Game directory changed" );

		// Reset console command history
		Con_ResetHistory();

		// The console log is one of the handles FS_Shutdown closes: close it
		// here, so that the next print opens it again under the new game
		// directory instead of writing to a closed handle.
		if ( logfile != FS_INVALID_HANDLE ) {
			FS_FCloseFile( logfile );
			logfile = FS_INVALID_HANDLE;
		}

		// Shutdown FS early so Cvar_Restart will not reset old game cvars
		FS_Shutdown( qtrue );

		// Clean out any user and VM created cvars
		Cvar_Restart( qtrue );

#ifndef DEDICATED
		// Reparse pure paks and update cvars before FS startup
		if ( CL_GameSwitch() )
			CL_SystemInfoChanged( qfalse );
#endif

		FS_Restart( checksumFeed );

		// Load new configuration
		Com_ExecuteCfg();

#ifndef DEDICATED
		if ( clientRestart )
			CL_StartHunkUsers();
#endif

		com_gameRestarting = qfalse;
	}
}


/*
==================
Com_GameRestart_f

Expose possibility to change current running mod to the user
==================
*/
static void Com_GameRestart_f( void )
{
	Cvar_Set( "fs_game", Cmd_Argv( 1 ) );

	Com_GameRestart( 0, qtrue );
}


// TTimo: centralizing the cl_cdkey stuff after I discovered a buffer overflow problem with the dedicated server version
//   not sure it's necessary to have different defaults for regular and dedicated, but I don't want to risk it
//   https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=470
#ifndef DEDICATED
char	cl_cdkey[34] = "                                ";
#else
char	cl_cdkey[34] = "123456789";
#endif

/*
=================
bool CL_CDKeyValidate
=================
*/
qboolean Com_CDKeyValidate( const char *key, const char *checksum ) {
#ifdef STANDALONE
	return qtrue;
#else
	char	ch;
	byte	sum;
	char	chs[10];
	int i, len;

	len = strlen(key);
	if( len != CDKEY_LEN ) {
		return qfalse;
	}

	if( checksum && strlen( checksum ) != CDCHKSUM_LEN ) {
		return qfalse;
	}

	sum = 0;
	// for loop gets rid of conditional assignment warning
	for (i = 0; i < len; i++) {
		ch = *key++;
		if (ch>='a' && ch<='z') {
			ch -= 32;
		}
		switch( ch ) {
		case '2':
		case '3':
		case '7':
		case 'A':
		case 'B':
		case 'C':
		case 'D':
		case 'G':
		case 'H':
		case 'J':
		case 'L':
		case 'P':
		case 'R':
		case 'S':
		case 'T':
		case 'W':
			sum += ch;
			continue;
		default:
			return qfalse;
		}
	}

	sprintf(chs, "%02x", sum);

	if (checksum && !Q_stricmp(chs, checksum)) {
		return qtrue;
	}

	if (!checksum) {
		return qtrue;
	}

	return qfalse;
#endif
}


/*
=================
Com_ReadCDKey
=================
*/
void Com_ReadCDKey( const char *filename ) {
	fileHandle_t	f;
	char			buffer[33];
	char			fbuffer[MAX_OSPATH];

	Com_sprintf( fbuffer, sizeof( fbuffer ), "%s/q3key", filename );

	FS_SV_FOpenFileRead( fbuffer, &f );
	if ( f == FS_INVALID_HANDLE ) {
		Q_strncpyz( cl_cdkey, "                ", 17 );
		return;
	}

	Com_Memset( buffer, 0, sizeof( buffer ) );

	FS_Read( buffer, 16, f );
	FS_FCloseFile( f );

	if ( Com_CDKeyValidate(buffer, NULL) ) {
		Q_strncpyz( cl_cdkey, buffer, 17 );
	} else {
		Q_strncpyz( cl_cdkey, "                ", 17 );
	}
}


/*
=================
Com_AppendCDKey
=================
*/
void Com_AppendCDKey( const char *filename ) {
	fileHandle_t	f;
	char			buffer[33];
	char			fbuffer[MAX_OSPATH];

	Com_sprintf(fbuffer, sizeof(fbuffer), "%s/q3key", filename);

	FS_SV_FOpenFileRead( fbuffer, &f );
	if ( f == FS_INVALID_HANDLE ) {
		Q_strncpyz( &cl_cdkey[16], "                ", 17 );
		return;
	}

	Com_Memset( buffer, 0, sizeof(buffer) );

	FS_Read( buffer, 16, f );
	FS_FCloseFile( f );

	if ( Com_CDKeyValidate(buffer, NULL)) {
		strcat( &cl_cdkey[16], buffer );
	} else {
		Q_strncpyz( &cl_cdkey[16], "                ", 17 );
	}
}


#ifndef DEDICATED // bk001204
/*
=================
Com_WriteCDKey
=================
*/
static void Com_WriteCDKey( const char *filename, const char *ikey ) {
	fileHandle_t	f;
	char			fbuffer[MAX_OSPATH];
	char			key[17];
#ifndef _WIN32
	mode_t			savedumask;
#endif

	Com_sprintf( fbuffer, sizeof(fbuffer), "%s/q3key", filename );

	Q_strncpyz( key, ikey, 17 );

	if( !Com_CDKeyValidate(key, NULL) ) {
		return;
	}

#ifndef _WIN32
	savedumask = umask(0077);
#endif
	f = FS_SV_FOpenFileWrite( fbuffer );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( "Couldn't write CD key to %s.\n", fbuffer );
		goto out;
	}

	FS_Write( key, 16, f );

	FS_Printf( f, Q_NEWLINE "// generated by quake, do not modify" Q_NEWLINE );
	FS_Printf( f, "// Do not give this file to ANYONE." Q_NEWLINE );
	FS_Printf( f, "// id Software and Activision will NOT ask you to send this file to them." Q_NEWLINE );

	FS_FCloseFile( f );
out:
#ifndef _WIN32
	umask(savedumask);
#else
	;
#endif
}
#endif


/*
** --------------------------------------------------------------------------------
**
** PROCESSOR STUFF
**
** --------------------------------------------------------------------------------
*/

#ifdef USE_AFFINITY_MASK
static uint64_t eCoreMask;
static uint64_t pCoreMask;
static uint64_t affinityMask; // saved at startup
#endif

#if (idx64 || id386)

#if defined _MSC_VER
#include <intrin.h>
static void CPUID( int func, unsigned int *regs )
{
	__cpuid( (int*)regs, func );
}

#ifdef USE_AFFINITY_MASK
#if idx64 && !defined(__clang__) && !defined( Q3_NO_CUSTOM_SETJMP )
extern void CPUID_EX( int func, int param, unsigned int *regs );
#else
static void CPUID_EX( int func, int param, unsigned int *regs )
{
#if defined(__clang__) || idx64
	__cpuidex( (int*)regs, func, param );
#else
	__asm {
		push edi
		mov eax, func
		mov ecx, param
		cpuid
		mov edi, regs
		mov [edi +0], eax
		mov [edi +4], ebx
		mov [edi +8], ecx
		mov [edi+12], edx
		pop edi
	}
#endif
}
#endif // !idx64 || __clang__
#endif // USE_AFFINITY_MASK

#else // clang/gcc/mingw

static void CPUID( int func, unsigned int *regs )
{
	__asm__ __volatile__( "cpuid" :
		"=a"(regs[0]),
		"=b"(regs[1]),
		"=c"(regs[2]),
		"=d"(regs[3]) :
		"a"(func) );
}

#ifdef USE_AFFINITY_MASK
static void CPUID_EX( int func, int param, unsigned int *regs )
{
	__asm__ __volatile__( "cpuid" :
		"=a"(regs[0]),
		"=b"(regs[1]),
		"=c"(regs[2]),
		"=d"(regs[3]) :
		"a"(func),
		"c"(param) );
}
#endif // USE_AFFINITY_MASK

#endif  // clang/gcc/mingw

static void Sys_GetProcessorId( char *vendor )
{
	uint32_t regs[4]; // EAX, EBX, ECX, EDX
	uint32_t cpuid_level_ex;
	char vendor_str[12 + 1]; // short CPU vendor string

	// setup initial features
#if idx64
	CPU_Flags |= CPU_SSE | CPU_SSE2 | CPU_FCOM;
#else
	CPU_Flags = 0;
#endif
	vendor[0] = '\0';

	CPUID( 0x80000000, regs );
	cpuid_level_ex = regs[0];

	// get CPUID level & short CPU vendor string
	CPUID( 0x0, regs );
	memcpy(vendor_str + 0, (char*)&regs[1], 4);
	memcpy(vendor_str + 4, (char*)&regs[3], 4);
	memcpy(vendor_str + 8, (char*)&regs[2], 4);
	vendor_str[12] = '\0';

	// get CPU feature bits
	CPUID( 0x1, regs );

	// bit 15 of EDX denotes CMOV/FCMOV/FCOMI existence
	if ( regs[3] & ( 1 << 15 ) )
		CPU_Flags |= CPU_FCOM;

	// bit 23 of EDX denotes MMX existence
	if ( regs[3] & ( 1 << 23 ) )
		CPU_Flags |= CPU_MMX;

	// bit 25 of EDX denotes SSE existence
	if ( regs[3] & ( 1 << 25 ) )
		CPU_Flags |= CPU_SSE;

	// bit 26 of EDX denotes SSE2 existence
	if ( regs[3] & ( 1 << 26 ) )
		CPU_Flags |= CPU_SSE2;

	// bit 0 of ECX denotes SSE3 existence
	//if ( regs[2] & ( 1 << 0 ) )
	//	CPU_Flags |= CPU_SSE3;

	// bit 19 of ECX denotes SSE41 existence
	if ( regs[ 2 ] & ( 1 << 19 ) )
		CPU_Flags |= CPU_SSE41;

	if ( vendor ) {
		if ( cpuid_level_ex >= 0x80000004 ) {
			// read CPU Brand string
			uint32_t i;
			for ( i = 0x80000002; i <= 0x80000004; i++) {
				CPUID( i, regs );
				memcpy( vendor+0, (char*)&regs[0], 4 );
				memcpy( vendor+4, (char*)&regs[1], 4 );
				memcpy( vendor+8, (char*)&regs[2], 4 );
				memcpy( vendor+12, (char*)&regs[3], 4 );
				vendor[16] = '\0';
				vendor += strlen( vendor );
			}
		} else {
			const int print_flags = CPU_Flags;
			vendor = Q_stradd( vendor, vendor_str );
			if (print_flags) {
				// print features
				strcat(vendor, " w/");
				if (print_flags & CPU_FCOM)
					strcat(vendor, " CMOV");
				if (print_flags & CPU_MMX)
					strcat(vendor, " MMX");
				if (print_flags & CPU_SSE)
					strcat(vendor, " SSE");
				if (print_flags & CPU_SSE2)
					strcat(vendor, " SSE2");
				//if ( CPU_Flags & CPU_SSE3 )
				//	strcat( vendor, " SSE3" );
				if (print_flags & CPU_SSE41)
					strcat(vendor, " SSE4.1");
			}
		}
	}
}


#ifdef USE_AFFINITY_MASK
static void DetectCPUCoresConfig( void )
{
	uint32_t regs[4];
	uint32_t i;

	// get highest function parameter and vendor id
	CPUID( 0x0, regs );
	if ( regs[1] != 0x756E6547 || regs[2] != 0x6C65746E || regs[3] != 0x49656E69 || regs[0] < 0x1A ) {
		// non-intel signature or too low cpuid level - unsupported
		eCoreMask = pCoreMask = affinityMask;
		return;
	}

	eCoreMask = 0;
	pCoreMask = 0;

	for ( i = 0; i < sizeof( affinityMask ) * 8; i++ ) {
		const uint64_t mask = 1ULL << i;
		if ( (mask & affinityMask) && Sys_SetAffinityMask( mask ) ) {
			CPUID_EX( 0x1A, 0x0, regs );
			switch ( (regs[0] >> 24) & 0xFF ) {
				case 0x20: eCoreMask |= mask; break;
				case 0x40: pCoreMask |= mask; break;
				default: // non-existing leaf
					eCoreMask = pCoreMask = 0;
					break;
			}
		}
	}

	// restore original affinity
	Sys_SetAffinityMask( affinityMask );

	if ( pCoreMask == 0 || eCoreMask == 0 ) {
		// if either mask is empty - assume non-hybrid configuration
		eCoreMask = pCoreMask = affinityMask;
	}
}
#endif // USE_AFFINITY_MASK

#else // non-x86

#ifndef __linux__

static void Sys_GetProcessorId( char *vendor )
{
	Com_sprintf( vendor, 100, "%s", ARCH_STRING );
#ifdef _WIN32
	CPU_Flags |= CPU_ARMv7 | CPU_IDIVA | CPU_VFPv3;
#endif
}

#else // __linux__

#include <sys/auxv.h>

#if arm32
#include <asm/hwcap.h>
#endif

static void Sys_GetProcessorId( char *vendor )
{
#if arm32
	const char *platform;
	long hwcaps;
	CPU_Flags = 0;

	platform = (const char*)getauxval( AT_PLATFORM );

	if ( !platform || *platform == '\0' ) {
		platform = "(unknown)";
	}

	if ( platform[0] == 'v' || platform[0] == 'V' ) {
		if ( atoi( platform + 1 ) >= 7 ) {
			CPU_Flags |= CPU_ARMv7;
		}
	}

	Com_sprintf( vendor, 100, "ARM %s", platform );
	hwcaps = getauxval( AT_HWCAP );
	if ( hwcaps & ( HWCAP_IDIVA | HWCAP_VFPv3 ) ) {
		strcat( vendor, " /w" );

		if ( hwcaps & HWCAP_IDIVA ) {
			CPU_Flags |= CPU_IDIVA;
			strcat( vendor, " IDIVA" );
		}

		if ( hwcaps & HWCAP_VFPv3 ) {
			CPU_Flags |= CPU_VFPv3;
			strcat( vendor, " VFPv3" );
		}

		if ( ( CPU_Flags & ( CPU_ARMv7 | CPU_VFPv3 ) ) == ( CPU_ARMv7 | CPU_VFPv3 ) ) {
			strcat( vendor, " QVM-bytecode" );
		}
	}
#else // !arm32
	CPU_Flags = 0;
#if arm64
	Com_sprintf( vendor, 100, "%s", ARCH_STRING );
#else
	Com_sprintf( vendor, 128, "%s %s", ARCH_STRING, (const char*)getauxval( AT_PLATFORM ) );
#endif
#endif // !arm32
}

#endif // __linux__

#endif // non-x86

/*
================
Sys_SnapVector
================
*/
#ifdef _MSC_VER
#if idx64
void Sys_SnapVector( float *vector )
{
	__m128 vf0, vf1, vf2;
	__m128i vi;
	DWORD mxcsr;

	mxcsr = _mm_getcsr();
	vf0 = _mm_setr_ps( vector[0], vector[1], vector[2], 0.0f );

	_mm_setcsr( mxcsr & ~0x6000 ); // enforce rounding mode to "round to nearest"

	vi = _mm_cvtps_epi32( vf0 );
	vf0 = _mm_cvtepi32_ps( vi );

	vf1 = _mm_shuffle_ps(vf0, vf0, _MM_SHUFFLE(1,1,1,1));
	vf2 = _mm_shuffle_ps(vf0, vf0, _MM_SHUFFLE(2,2,2,2));

	_mm_setcsr( mxcsr ); // restore rounding mode

	_mm_store_ss( &vector[0], vf0 );
	_mm_store_ss( &vector[1], vf1 );
	_mm_store_ss( &vector[2], vf2 );
}
#endif // idx64

#if id386
void Sys_SnapVector( float *vector )
{
	static const DWORD cw037F = 0x037F;
	DWORD cwCurr;
__asm {
	fnstcw word ptr [cwCurr]
	mov ecx, vector
	fldcw word ptr [cw037F]

	fld   dword ptr[ecx+8]
	fistp dword ptr[ecx+8]
	fild  dword ptr[ecx+8]
	fstp  dword ptr[ecx+8]

	fld   dword ptr[ecx+4]
	fistp dword ptr[ecx+4]
	fild  dword ptr[ecx+4]
	fstp  dword ptr[ecx+4]

	fld   dword ptr[ecx+0]
	fistp dword ptr[ecx+0]
	fild  dword ptr[ecx+0]
	fstp  dword ptr[ecx+0]

	fldcw word ptr cwCurr
	}; // __asm
}
#endif // id386

#if arm64 || arm32
void Sys_SnapVector( float *vector )
{
	vector[0] = rint( vector[0] );
	vector[1] = rint( vector[1] );
	vector[2] = rint( vector[2] );
}
#endif

#else // clang/gcc/mingw

#if id386

#define QROUNDX87(src) \
	"flds " src "\n" \
	"fistpl " src "\n" \
	"fildl " src "\n" \
	"fstps " src "\n"

void Sys_SnapVector( float *vector )
{
	static const unsigned short cw037F = 0x037F;
	unsigned short cwCurr;

	__asm__ volatile
	(
		"fnstcw %1\n" \
		"fldcw %2\n" \
		QROUNDX87("0(%0)")
		QROUNDX87("4(%0)")
		QROUNDX87("8(%0)")
		"fldcw %1\n" \
		:
		: "r" (vector), "m"(cwCurr), "m"(cw037F)
		: "memory", "st"
	);
}

#else // idx64, non-x86

void Sys_SnapVector( float *vector )
{
	vector[0] = rint( vector[0] );
	vector[1] = rint( vector[1] );
	vector[2] = rint( vector[2] );
}

#endif

#endif // clang/gcc/mingw

#ifdef USE_AFFINITY_MASK

static int hex_code( const int code ) {
	if ( code >= '0' && code <= '9' ) {
		return code - '0';
	}
	if ( code >= 'A' && code <= 'F' ) {
		return code - 'A' + 10;
	}
	if ( code >= 'a' && code <= 'f' ) {
		return code - 'a' + 10;
	}
	return -1;
}


static const char *parseAffinityMask( const char *str, uint64_t *outv, int level ) {
	uint64_t v, mask = 0;

	while ( *str != '\0' ) {
		if ( *str == 'A' || *str == 'a' ) {
			mask = affinityMask;
			++str;
			continue;
		}
		else if ( *str == 'P' || *str == 'p' ) {
			mask = pCoreMask;
			++str;
			continue;
		}
		else if ( *str == 'E' || *str == 'e' ) {
			mask = eCoreMask;
			++str;
			continue;
		}
		else if ( *str == '0' && (str[1] == 'x' || str[1] == 'X') && (v = hex_code( str[2] )) >= 0 ) {
			int hex;
			str += 3; // 0xH
			while ( (hex = hex_code( *str )) >= 0 ) {
				v = v * 16 + hex;
				str++;
			}
			mask = v;
			continue;
		}
		else if ( *str >= '0' && *str <= '9' ) {
			mask = *str++ - '0';
			while ( *str >= '0' && *str <= '9' ) {
				mask = mask * 10 + *str - '0';
				++str;
			}
			continue;
		}

		if ( level == 0 ) {
			while ( *str == '+' || *str == '-' ) {
				str = parseAffinityMask( str + 1, &v, level + 1 );
				switch ( *str ) {
					case '+': mask |= v; break;
					case '-': mask &= ~v; break;
					default: str = ""; break;
				}
			}
			if ( *str != '\0' ) {
				++str; // skip unknown characters
			}
		} else {
			break;
		}
	}

	*outv = mask;
	return str;
}


// parse and set affinity mask
static void Com_SetAffinityMask( const char *str )
{
	uint64_t mask = 0;

	parseAffinityMask( str, &mask, 0 );

	if ( ( mask & affinityMask ) == 0 ) {
		mask = affinityMask; // reset to default
	}

	if ( mask != 0 ) {
		Sys_SetAffinityMask( mask );
	}
}
#endif // USE_AFFINITY_MASK


/*
=================
Com_GameList_f

List registered titles, their mode profiles and actual startup availability.
=================
*/
static void Com_GameList_f( void ) {
	for ( unsigned t = 0; t < Com_GameManagerTitleCount(); ++t ) {
		const comGameTitle_t *title = Com_GameManagerTitleAt( t );
		Com_Printf( "%s\n", title->displayName );
		for ( unsigned i = 0; i < Com_GameManagerTitleProfileCount( title->id ); ++i ) {
			const comGameProfile_t *profile = Com_GameManagerTitleProfileAt( title->id, i );
			const char *status = Com_GameManagerCanActivate( profile ) ? "startup enabled"
				: profile->compatibilityWarning ? profile->compatibilityWarning : "unavailable in this build";
			Com_Printf( " %c %-12s protocol %d: %s\n",
				profile == Com_GameProfile() ? '*' : ' ', profile->key,
				profile->preferredProtocol, status );
		}
	}
	Com_Printf( "Select a profile at startup with +set com_gameProfile <key>.\n" );
}

/* Select the immutable contract before protocol, filesystem, VM, renderer or
 * platform-service initialization. Live ABIs and wire codecs must not mix. */
#ifndef DEDICATED
static void Com_GameMode_f( void ) {
	const comGameProfile_t *current = Com_GameProfile();
	const comGameProfile_t *target = NULL;
	comGameModeLaunchStatus_t status;
	const char *basePath;
	char command[COM_GAME_MODE_LAUNCH_BYTES];
	char error[256];

	if ( !com_fullyInitialized || com_errorEntered || !com_dedicated || com_dedicated->integer ) {
		Com_Printf( "Game mode switching requires an initialized game client.\n" );
		return;
	}
	if ( !Q_stricmp( Cmd_Argv( 0 ), "gameMode" ) && Cmd_Argc() == 2 ) {
		target = Com_GameManagerFindProfile( Cmd_Argv( 1 ) );
	} else if ( current && current->titleId == COM_GAME_TITLE_RTCW && Cmd_Argc() == 1 ) {
		if ( !Q_stricmp( Cmd_Argv( 0 ), "startSingleplayer" ) ) target = Com_GameProfileById( COM_GAME_RTCW_SP );
		if ( !Q_stricmp( Cmd_Argv( 0 ), "startMultiplayer" ) ) target = Com_GameProfileById( COM_GAME_RTCW_MP );
	}
	if ( !target ) {
		Com_Printf( "Usage: gameMode <profile from gameList>\n" );
		return;
	}
	basePath = Cvar_VariableString( "fs_basepath" );
	status = Com_GameManagerFormatModeLaunch( current, target, basePath,
		Cvar_VariableString( "fs_homepath" ), Cvar_VariableIntegerValue( "r_fullscreen" ) != 0,
		command, sizeof( command ) );
	if ( status != COM_GAME_MODE_LAUNCH_READY ) {
		Com_Printf( "Game mode: %s.\n", Com_GameManagerModeLaunchStatusMessage( status ) );
		return;
	}
	if ( !Com_GameManagerCanActivate( target ) ) {
		Com_Printf( "Cannot start %s: %s.\n", target->displayName,
			target->compatibilityWarning ? target->compatibilityWarning : "unavailable in this build" );
		return;
	}
	if ( !Com_GameManagerInstallationMatches( target, Com_ProbeGameProfileMarkers( basePath ) ) ) {
		Com_Printf( "Cannot start %s: this installation does not contain its game data. Check fs_basepath.\n",
			target->displayName );
		return;
	}
	if ( !Sys_PrepareRelaunch( command, error, sizeof( error ) ) ) {
		Com_Printf( "Cannot switch game mode: %s.\n", error );
		return;
	}
	Com_Printf( "Switching to %s using the same engine executable.\n", target->displayName );
	Com_WriteConfiguration();
	Com_Quit_f();
}
#endif

static void Com_InitGameProfile( void ) {
	comGameDetectionInputs_t inputs = { 0 };
	comGameDetectionResult_t detection;
	const char *basePath;

	Com_StartupVariable( "com_gameProfile" );
	com_gameProfile = Cvar_Get( "com_gameProfile", "auto",
		CVAR_INIT | CVAR_PROTECTED );
	basePath = Cvar_VariableString( "fs_basepath" );

	inputs.requestedProfile = com_gameProfile->string;
	inputs.basePath = ( basePath && basePath[0] ) ? basePath : NULL;
	inputs.appPath = Sys_DefaultBasePath();
	for ( unsigned i = 0; i < Com_GameManagerProfileCount(); ++i ) {
		const comGameProfile_t *profile = Com_GameManagerProfileAt( i );
		inputs.steamPaths[profile->id] = Sys_SteamPath( profile->id );
	}
	detection = Com_DetectGameProfile( &inputs );

	if ( detection.status != COM_GAME_DETECTION_OK || !detection.profile ) {
		/* Name the profiles this build can actually activate. A fixed list
		 * goes stale every time a title is added or a gate moves, and then
		 * tells the player to select a profile that is not there. */
		char selectable[512];
		unsigned length = 0;

		selectable[0] = '\0';
		for ( unsigned i = 0; i < Com_GameManagerProfileCount(); ++i ) {
			const comGameProfile_t *candidate = Com_GameManagerProfileAt( i );
			unsigned keyLength;

			if ( !Com_GameManagerCanActivate( candidate ) ) {
				continue;
			}
			keyLength = (unsigned)strlen( candidate->key );
			if ( length + keyLength + 2 >= sizeof( selectable ) ) {
				break;
			}
			if ( length ) {
				selectable[length++] = '|';
			}
			memcpy( selectable + length, candidate->key, keyLength );
			length += keyLength;
			selectable[length] = '\0';
		}
		Com_Error( ERR_FATAL,
			"fnTech3 game profile detection failed (%s, evidence: %s). "
			"Set fs_basepath to the game's installation and select "
			"+set com_gameProfile %s.",
			Com_GameDetectionStatusName( detection.status ),
			Com_GameDetectionEvidenceName( detection.evidence ),
			selectable[0] ? selectable : "a profile this build enables" );
	}

#if defined( FNTECH3_QL_LINUX_SERVER )
	if ( detection.profile->id != COM_GAME_QUAKELIVE ) {
		Com_Error( ERR_FATAL, "This experimental Linux server supports only +set com_gameProfile quakelive." );
	}
#endif
	if ( detection.profile->id == COM_GAME_STVEF_SP ) {
		char nativeModule[MAX_QPATH];
		if ( !Com_GameManagerNativeModuleFilename( detection.profile, "qagame",
			ARCH_STRING, DLL_EXT, 0, nativeModule, sizeof( nativeModule ) ) ) {
			Com_Error( ERR_FATAL, "Elite Force single player requires Windows x86 and "
				"the installation's efgamex86.dll and efuix86.dll. "
				"Use +set com_gameProfile stvef-mp for Holomatch on this platform." );
		}
	}

	if ( !Com_ActivateGameProfile( detection.profile->id ) ) {
		Com_Error( ERR_FATAL, "fnTech3 attempted to change an active game profile" );
	}
	// The early console now has an immutable title identity, even when its
	// caption was overridden. Apply its palette and built-in game icon.
	Sys_UpdateConsolePresentation();
	if ( Com_GameIsQ3Test() ) {
		/* Q3Test's releases do not share a protocol, a map format or a module
		 * table, so one is pinned here, from the installation, before any of
		 * them starts. */
		const char *root = inputs.basePath ? inputs.basePath : inputs.appPath;
		const q3testReleaseId_t release = Com_Q3TestDetectRelease( root );
		if ( !Com_Q3TestActivateRelease( release ) ) {
			Com_Error( ERR_FATAL, "Q3Test: %s is not a recognized Q3Test 1.02, 1.03, 1.05, 1.06, 1.07 or 1.08 "
				"installation. Set fs_basepath to the folder holding quake3.exe, qagamex86.dll and demoq3/pak0.pk3.",
				root && root[0] ? root : "the installation" );
		}
		Com_Printf( "Q3Test release %s (protocol %i, BSP %i)\n", Com_Q3TestRelease()->version,
			Com_Q3TestRelease()->protocol, Com_Q3TestRelease()->bspVersion );
	}
	// F.A.K.K.2 shares Alice's framing but delta-codes its own records.
	MSG_UseFAKK2Bodies( Com_GameIsFAKK2() ? qtrue : qfalse );

	// The console already exists; client windows are created after profile selection.
	if ( !com_customClientTitle ) {
		Com_sprintf( cl_title, sizeof( cl_title ), CLIENT_WINDOW_TITLE " - %s",
			detection.profile->displayName );
	}
	if ( !com_customConsoleTitle ) {
		Sys_SetConsoleTitle( va( CONSOLE_WINDOW_TITLE " - %s",
			detection.profile->displayName ) );
	}

	Cvar_Set2( "com_gameProfile", detection.profile->key, qtrue );
	com_gameProfile->flags &= ~CVAR_USER_CREATED;
	com_gameProfile->flags |= CVAR_INIT | CVAR_PROTECTED | CVAR_ROM;
	Cvar_SetDescription( com_gameProfile,
		"Immutable compatibility profile selected at startup. Use auto, quake3, quakelive, rtcw-sp, rtcw-mp, wolfet, stvef-sp, stvef-mp, q3-ihv, jka-sp, jka-mp, jk2-sp, jk2-mp, alice, fakk2, mohaa, or q3test on the command line." );

	Com_Printf( "Game profile: %s (%s, detected from %s)\n",
		detection.profile->displayName, detection.profile->key,
		Com_GameDetectionEvidenceName( detection.evidence ) );
	if ( detection.profile->compatibilityWarning ) {
		Com_Printf( "EXPERIMENTAL PROFILE %s: %s. See docs/fntech3/COMPATIBILITY.md.\n",
			detection.profile->key, detection.profile->compatibilityWarning );
	}
}

static void Com_InitGameCommands( void ) {
	// Command entries use the main zone; profile selection itself uses only
	// the already initialized cvar/small-zone and installation-probe services.
	Cmd_AddCommand( "gameList", Com_GameList_f );
#ifndef DEDICATED
	Cmd_AddCommand( "gameMode", Com_GameMode_f );
	if ( Com_GameIsRTCW() ) {
		Cmd_AddCommand( "startSingleplayer", Com_GameMode_f );
		Cmd_AddCommand( "startMultiplayer", Com_GameMode_f );
	}
#endif
}


#ifndef DEDICATED
static void Com_QueueIntroCinematics( void ) {
	const comGameCinematicPolicy_t *movies = &Com_GameProfile()->cinematics;
	const qboolean showLogo = movies->logoCommand &&
		!( com_skipIdLogo && com_skipIdLogo->integer ) ? qtrue : qfalse;
	if ( movies->introCommand && !com_introPlayed->integer ) {
		if ( !movies->repeatIntro ) Cvar_Set( com_introPlayed->name, "1" );
		if ( showLogo ) {
			Cvar_Set( "nextmap", movies->introCommand );
		} else {
			Cbuf_AddText( va( "%s\n", movies->introCommand ) );
		}
	}
	if ( showLogo ) Cbuf_AddText( va( "%s\n", movies->logoCommand ) );
}
#endif

/*
=================
Com_Init
=================
*/
void Com_Init( char *commandLine ) {
	const char *s;
	int	qport;

	// get the initial time base
	Sys_Milliseconds();

	Com_Printf( "%s %s %s\n", SVN_VERSION, PLATFORM_STRING, __DATE__ );

	if ( Q_setjmp( abortframe ) ) {
		Com_RaiseUnwoundError();
		Jobs_Shutdown();
		Q_SetVaOwnerThreadGuard( NULL );
		// A disconnect-class error jumps here without printing, so carry its
		// message into the report rather than losing it.
		Sys_Error( "Error during initialization%s%s", com_errorMessage[0] ? ": " : "", com_errorMessage );
	}

	// bk001129 - do this before anything else decides to push events
	Com_InitPushEvent();

	Com_InitSmallZoneMemory();
	Cvar_Init();
	Cvar_Get( "com_headless", va( "%i", com_headless ), CVAR_ROM );

#if defined(_WIN32) && defined(_DEBUG)
	com_noErrorInterrupt = Cvar_Get( "com_noErrorInterrupt", "0", 0 );
#endif

#ifdef DEFAULT_GAME
	Cvar_Set( "fs_game", DEFAULT_GAME );
#endif

	// prepare enough of the subsystems to handle
	// cvar and command buffer management
	Com_ParseCommandLine( commandLine );

//	Swap_Init ();
	Cbuf_Init();

	// override anything from the config files with command line args
	Com_StartupVariable( NULL );

	// The profile owns the initial memory policy too. Freeze it before the
	// main zone is allocated, then register commands once that zone exists.
	Com_InitGameProfile();
	Com_InitZoneMemory();
	Cmd_Init();
	Com_InitGameCommands();

	// get the developer cvar set as early as possible
	Com_StartupVariable( "developer" );
	// It and logfile outlive the cvar reset of a game directory change, as
	// they do in a retail engine, which only restarts its filesystem when a
	// server names another mod (FS_ConditionalRestart).
	com_developer = Cvar_Get( "developer", "0", CVAR_TEMP | CVAR_NORESTART );
	Cvar_CheckRange( com_developer, NULL, NULL, CV_INTEGER );

	Com_StartupVariable( "vm_rtChecks" );
	vm_rtChecks = Cvar_Get( "vm_rtChecks", "15", CVAR_INIT | CVAR_PROTECTED );
	Cvar_CheckRange( vm_rtChecks, "0", "15", CV_INTEGER );
	Cvar_SetDescription( vm_rtChecks,
		"Runtime checks in compiled vm code, bitmask:\n 1 - program stack overflow\n" \
		" 2 - opcode stack overflow\n 4 - jump target range\n 8 - data read/write range" );

	Com_StartupVariable( "journal" );
	com_journal = Cvar_Get( "journal", "0", CVAR_INIT | CVAR_PROTECTED );
	Cvar_CheckRange( com_journal, "0", "2", CV_INTEGER );
	Cvar_SetDescription( com_journal, "When enabled, writes events and its data to 'journal.dat' and 'journaldata.dat'.");

	com_protocol = Cvar_Get( "protocol", va( "%i", Com_GamePreferredProtocol() ), 0 );
	Cvar_SetDescription( com_protocol,
		"Network protocol version. The selected game profile supplies the compatibility-safe default." );
	if ( Q_stristr( com_protocol->string, "-compat" ) > com_protocol->string ) {
		// strip -compat suffix
		Cvar_Set2( "protocol", va( "%i", com_protocol->integer ), qtrue );
		// enforce legacy stream encoding but with new challenge format
		com_protocolCompat = qtrue;
	} else {
		com_protocolCompat = qfalse;
	}

	Cvar_CheckRange( com_protocol, "0", NULL, CV_INTEGER );
	if ( !Com_GameProfileAllowsProtocol( Com_GameProfile(),
		com_protocol->integer ) ) {
		Com_Error( ERR_FATAL,
			"Protocol %i is not supported by the active %s game profile.",
			com_protocol->integer, Com_GameProfile()->displayName );
	}
	com_protocol->flags &= ~CVAR_USER_CREATED;
	com_protocol->flags |= CVAR_SERVERINFO | CVAR_ROM;

	// done early so bind command exists
	Com_InitKeyCommands();

	FS_InitFilesystem();

	com_logfile = Cvar_Get( "logfile", "0", CVAR_TEMP | CVAR_NORESTART );
	Cvar_SetDescription( Cvar_Get( "appendlogfile", "0", CVAR_TEMP ),
		"Quake Live switch: append to qconsole.log instead of overwriting it." );
	Cvar_CheckRange( com_logfile, "0", "4", CV_INTEGER );
	Cvar_SetDescription( com_logfile, "System console logging:\n"
		" 0 - disabled\n"
		" 1 - overwrite mode, buffered\n"
		" 2 - overwrite mode, synced\n"
		" 3 - append mode, buffered\n"
		" 4 - append mode, synced\n" );

	Com_InitJournaling();

	Com_ExecuteCfg();

	// override anything from the config files with command line args
	Com_StartupVariable( NULL );

	// get dedicated here for proper hunk megs initialization
#ifdef DEDICATED
	com_dedicated = Cvar_Get( "dedicated", "1", CVAR_INIT );
	Cvar_CheckRange( com_dedicated, "1", "2", CV_INTEGER );
#else
	com_dedicated = Cvar_Get( "dedicated", "0", CVAR_LATCH );
	Cvar_CheckRange( com_dedicated, "0", "2", CV_INTEGER );
#endif
	Cvar_SetDescription( com_dedicated, "Enables dedicated server mode.\n 0: Listen server\n 1: Unlisted dedicated server \n 2: Listed dedicated server" );
	if ( com_headless == 1 ) {
		if ( !com_dedicated->integer ) {
			Cvar_Set( "dedicated", "1" );
		}
		com_dedicated->flags &= ~CVAR_LATCH;
		com_dedicated->flags |= CVAR_INIT;
	}
	// allocate the stack based hunk allocator
	Com_InitHunkMemory();

	// if any archived cvars are modified after this, we will trigger a writing
	// of the config file
	cvar_modifiedFlags &= ~( CVAR_ARCHIVE | CVAR_CLOUD );

	//
	// init commands and vars
	//
#ifndef DEDICATED
	// Quake Live persists the frame cap: QLSRP registers it CVAR_ARCHIVE |
	// CVAR_VM_CREATED | CVAR_CLOUD, its cgame adds CVAR_PROTECTED, and a retail
	// install writes "seta com_maxfps" into repconfig.cfg. FnQ3 left it
	// unflagged, which reset a menu-chosen cap on every launch. CVAR_PROTECTED
	// selects the same replicated config file here. CVAR_VM_CREATED is
	// deliberately not copied: Cvar_Restart( qtrue ) on a game-directory change
	// unsets those, and this cvar is held by an engine pointer read every frame.
	// fnTech3 keeps the wider 0..1000 range, and under Quake Live validates
	// it as retail does (CV_RETAIL_BOUNDED): retail configs set "250x", which
	// retail stores verbatim with integer 0 so the limiter is off. All other
	// profiles keep CV_INTEGER.
	com_maxfps = Cvar_Get( "com_maxfps", "125",
		CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_CLOUD );
	Cvar_CheckRange( com_maxfps, "0", "1000",
		Com_GameIsQuakeLive() ? CV_RETAIL_BOUNDED : CV_INTEGER );
	Cvar_SetDescription( com_maxfps, "Sets maximum frames per second." );
	com_maxfpsUnfocused = Cvar_Get( "com_maxfpsUnfocused", "60", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( com_maxfpsUnfocused, "0", "1000", CV_INTEGER );
	Cvar_SetDescription( com_maxfpsUnfocused, "Sets maximum frames per second in unfocused game window." );
	com_yieldCPU = Cvar_Get( "com_yieldCPU", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( com_yieldCPU, "0", "16", CV_INTEGER );
	Cvar_SetDescription( com_yieldCPU, "Attempt to sleep specified amount of time between rendered frames when game is active, this will greatly reduce CPU load. Use 0 only if you're experiencing some lag." );
#endif

#ifdef USE_AFFINITY_MASK
	com_affinityMask = Cvar_Get( "com_affinityMask", "", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( com_affinityMask, "Bind game process to bitmask-specified CPU core(s), special characters:\n A or a - all default cores\n P or p - performance cores\n E or e - efficiency cores\n 0x<value> - use hexadecimal notation\n + or - can be used to add or exclude particular cores" );
	com_affinityMask->modified = qfalse;
#endif

	// com_blood = Cvar_Get( "com_blood", "1", CVAR_ARCHIVE_ND );

	com_timescale = Cvar_Get( "timescale", "1", CVAR_CHEAT | CVAR_SYSTEMINFO );
	Cvar_CheckRange( com_timescale, "0", NULL, CV_FLOAT );
	Cvar_SetDescription( com_timescale, "System timing factor:\n < 1: Slows the game down\n = 1: Regular speed\n > 1: Speeds the game up" );
	com_fixedtime = Cvar_Get( "fixedtime", "0", CVAR_CHEAT );
	Cvar_SetDescription( com_fixedtime, "Toggle the rendering of every frame the game will wait until each frame is completely rendered before sending the next frame." );
	com_showtrace = Cvar_Get( "com_showtrace", "0", CVAR_CHEAT );
	Cvar_SetDescription( com_showtrace, "Debugging tool that prints out trace information." );
	com_viewlog = Cvar_Get( "viewlog", "0", 0 );
	Cvar_SetDescription( com_viewlog, "Toggle the display of the startup console window over the game screen." );
	com_speeds = Cvar_Get( "com_speeds", "0", 0 );
	Cvar_SetDescription( com_speeds, "Prints speed information per frame to the console. Used for debugging (4=stage timings, 5=also enables high-res span tracing)." );
#ifdef FNTECH3_PROFILE_H
	Com_ProfileInit();
#endif
	com_cameraMode = Cvar_Get( "com_cameraMode", "0", CVAR_CHEAT );

#ifndef DEDICATED
	com_timedemo = Cvar_Get( "timedemo", "0", 0 );
	Cvar_CheckRange( com_timedemo, "0", "1", CV_INTEGER );
	Cvar_SetDescription( com_timedemo, "When set to '1' times a demo and returns frames per second like a benchmark." );
	cl_paused = Cvar_Get( "cl_paused", "0", CVAR_ROM );
	Cvar_SetDescription( cl_paused, "Read-only CVAR to toggle functionality of paused games (the variable holds the status of the paused flag on the client side)." );
	cl_packetdelay = Cvar_Get( "cl_packetdelay", "0", CVAR_CHEAT );
	Cvar_SetDescription( cl_packetdelay, "Artificially set the client's latency. Simulates packet delay, which can lead to packet loss." );
	com_cl_running = Cvar_Get( "cl_running", "0", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_SetDescription( com_cl_running, "Can be used to check the status of the client game." );
#endif

	sv_paused = Cvar_Get( "sv_paused", "0", CVAR_ROM );
	sv_packetdelay = Cvar_Get( "sv_packetdelay", "0", CVAR_CHEAT );
	Cvar_SetDescription( sv_packetdelay, "Simulates packet delay, which can lead to packet loss. Server side." );
	com_sv_running = Cvar_Get( "sv_running", "0", CVAR_ROM | CVAR_NOTABCOMPLETE );
	Cvar_SetDescription( com_sv_running, "Communicates to game modules if there is a server currently running." );

	com_buildScript = Cvar_Get( "com_buildScript", "0", 0 );
	Cvar_SetDescription( com_buildScript, "Loads all game assets, regardless whether they are required or not." );

	Cvar_Get( "com_errorMessage", "", CVAR_ROM | CVAR_NORESTART );

#ifndef DEDICATED
	com_introPlayed = Cvar_Get( "com_introplayed", "0", CVAR_ARCHIVE );
	Cvar_SetDescription( com_introPlayed, "Skips the introduction cinematic." );
	com_skipIdLogo  = Cvar_Get( "com_skipIdLogo", "0", CVAR_ARCHIVE );
	Cvar_SetDescription( com_skipIdLogo, "Skip playing Id Software logo cinematic at startup." );
#endif

	if ( com_dedicated->integer ) {
		if ( !com_viewlog->integer ) {
			Cvar_Set( "viewlog", "1" );
		}
		gw_minimized = qtrue;
	} else {
		gw_minimized = qfalse;
	}

	if ( com_developer->integer ) {
		Cmd_AddCommand( "error", Com_Error_f );
		Cmd_AddCommand( "crash", Com_Crash_f );
		Cmd_AddCommand( "freeze", Com_Freeze_f );
	}

	Cmd_AddCommand( "quit", Com_Quit_f );
	Cmd_AddCommand( "changeVectors", MSG_ReportChangeVectors_f );
	Cmd_AddCommand( "writeconfig", Com_WriteConfig_f );
	Cmd_SetCommandCompletionFunc( "writeconfig", Cmd_CompleteWriteCfgName );
#ifndef DEDICATED
	if ( Com_GameIsQuakeLive() ) {
		Cmd_AddCommand( "writeClientConfig", Com_WriteClientConfig_f );
		Cmd_SetCommandCompletionFunc( "writeClientConfig", Cmd_CompleteWriteCfgName );
	}
#endif
	Cmd_AddCommand( "game_restart", Com_GameRestart_f );

	s = va( "%s %s %s", Q3_VERSION, PLATFORM_STRING, __DATE__ );
	com_version = Cvar_Get( "version", s, CVAR_PROTECTED | CVAR_ROM | CVAR_SERVERINFO );
	Cvar_SetDescription( com_version, "Read-only CVAR to see the version of the game." );

	// this cvar is the single entry point of the entire extension system
	Cvar_Get( "//trap_GetValue", va( "%i", COM_TRAP_GETVALUE ), CVAR_PROTECTED | CVAR_ROM | CVAR_NOTABCOMPLETE );

	Sys_Init();

	// CPU detection
	Cvar_Get( "sys_cpustring", "detect", CVAR_PROTECTED | CVAR_ROM | CVAR_NORESTART );
	if ( !Q_stricmp( Cvar_VariableString( "sys_cpustring" ), "detect" ) ) {
		char vendor[128];
		Com_Printf( "...detecting CPU, found " );
		Sys_GetProcessorId( vendor );
		Cvar_Set( "sys_cpustring", vendor );
	}
	Com_Printf( "%s\n", Cvar_VariableString( "sys_cpustring" ) );

#ifdef USE_AFFINITY_MASK
	// get initial process affinity - we will respect it when setting custom affinity masks
	eCoreMask = pCoreMask = affinityMask = Sys_GetAffinityMask();
#if (idx64 || id386)
	DetectCPUCoresConfig();
#endif
	if ( com_affinityMask->string[0] != '\0' ) {
		Com_SetAffinityMask( com_affinityMask->string );
		com_affinityMask->modified = qfalse;
	}
#endif

	// Initialize the single engine-owned job pool after immutable profile
	// selection, startup settings, and process affinity are fixed, and before
	// any subsystem producer starts.
	com_jobWorkers = Cvar_Get( "com_jobWorkers", "0", CVAR_INIT | CVAR_ARCHIVE_ND );
	Cvar_CheckRange( com_jobWorkers, "-1", va( "%u", (unsigned)JOB_HARD_MAX_WORKERS ), CV_INTEGER );
	Cvar_SetDescription( com_jobWorkers,
		"Startup-only worker count for the engine job pool (0 = inline serial mode, -1 = automatic, >0 = fixed count)." );
	Q_SetVaOwnerThreadGuard( Jobs_AssertOwnerThread );
	{
		jobConfig_t jobCfg;
		Jobs_DefaultConfig( &jobCfg );
		jobCfg.requestedWorkers = com_jobWorkers->integer;
		Jobs_Init( &jobCfg );
		if ( FS_Initialized() ) {
			Jobs_ScopeOpen( JOB_SCOPE_MASK_FS );
		}
	}

	// Pick a random port value
	Com_RandomBytes( (byte*)&qport, sizeof( qport ) );
	Netchan_Init( qport & 0xffff );

	VM_Init();
	SV_Init();
	SV_RegisterGameCvars();
	if ( Com_GameProfile()->usesSteam ) {
		FNQL_Steam_Init( com_dedicated->integer
			? FNQL_STEAM_ROLE_GAME_SERVER
			: ( FNQL_STEAM_ROLE_CLIENT | FNQL_STEAM_ROLE_GAME_SERVER ) );
		/* Retail initializes the Steam GameServer owner during common startup,
		 * not on the first map. */
		SV_SteamGameServerStart( "" );
		Com_WorkshopInit();
		/* Workshop initialization can mount subscribed packages and restart the
		 * filesystem. Rebuild retail registries after those paths are visible. */
		SV_FactoryRefreshMountedContent();
		SV_RefreshPlatformServiceCvars();
	}

	com_dedicated->modified = qfalse;

#ifndef DEDICATED
	if ( !com_dedicated->integer ) {
		CL_RegisterCGameCvars();
	}

	if ( !com_dedicated->integer ) {
		CL_Init();
		// Sys_ShowConsole( com_viewlog->integer, qfalse ); // moved down
	}
#endif

	// add + commands from command line
	if ( !Com_AddStartupCommands() ) {
		// if the user didn't give any commands, run default action
		if ( !com_dedicated->integer ) {
#ifndef DEDICATED
			Com_QueueIntroCinematics();
#endif
		}
	}

#ifndef DEDICATED
	CL_StartHunkUsers();
#endif

	// set com_frameTime so that if a map is started on the
	// command line it will still be able to count on com_frameTime
	// being random enough for a serverid
	// lastTime = com_frameTime = Com_Milliseconds();
	Com_FrameInit();

	if ( !com_errorEntered )
		Sys_ShowConsole( com_viewlog->integer, qfalse );

#ifndef DEDICATED
	// make sure single player is off by default
	Cvar_Set( "ui_singlePlayerActive", "0" );
#endif

	com_fullyInitialized = qtrue;

	Com_Printf( "--- Common Initialization Complete ---\n" );

	// Ritual's engine names its release here, read-only: "1.00" in alice.exe
	// (0x00439c9e), "1.02" in fakk2.exe 1.02 (0x0042e4fd), whose main and quit
	// menus show it.
	if ( Com_GameIsRitual() ) {
		Cvar_Get( "shortversion", Com_GameIsFAKK2() ? "1.02" : "1.00", CVAR_ROM );
	}

	// Retail dedicated configuration selects its first map through this
	// hook (normally `startRandomMap`) after common initialization and
	// after any explicit late startup commands already in the buffer.
	if ( com_dedicated->integer ) {
		Cbuf_AddText( "vstr serverstartup\n" );
	}

	NET_Init();

	Com_Printf( "Working directory: %s\n", Sys_Pwd() );
}


//==================================================================

static void Com_WriteConfigToFile( const char *filename ) {
	fileHandle_t	f;

	f = FS_FOpenFileWrite( filename );
	if ( f == FS_INVALID_HANDLE ) {
		if ( !FS_ResetReadOnlyAttribute( filename ) || ( f = FS_FOpenFileWrite( filename ) ) == FS_INVALID_HANDLE ) {
			Com_Printf( "Couldn't write %s.\n", filename );
			return;
		}
	}

	FS_Printf( f, "// generated by quake, do not modify" Q_NEWLINE );
#ifndef DEDICATED
	Key_WriteBindings( f );
#endif
	Cvar_WriteVariables( f );
	// Ritual's configuration keeps the aliases too (alice.exe 0x004380a0), which
	// holds Heavy Metal: F.A.K.K.2's weapon groups between sessions.
	if ( Com_GameIsRitual() ) {
		FS_Printf( f, "// Aliases" Q_NEWLINE );
		Cmd_WriteAliases( f );
	}
	FS_FCloseFile( f );
}


#ifndef DEDICATED
/*
===============================
Com_WriteQLConfigurationFiles

Stages both retail QL configuration halves before replacing either live file.
This avoids truncating a known-good profile when one of the two writes cannot
be opened, while FS_SV_Rename provides the established cross-platform replace
fallback at the profile root.
===============================
*/
static qboolean Com_WriteQLConfigurationFiles( void ) {
	static const char hardwareTemp[] = QL_CONFIG_HARDWARE_FILE ".tmp";
	static const char replicateTemp[] = QL_CONFIG_REPLICATE_FILE ".tmp";
	fileHandle_t hardwareFile;
	fileHandle_t replicateFile;

	hardwareFile = FS_FOpenProfileFileWrite( hardwareTemp );
	if ( hardwareFile == FS_INVALID_HANDLE ) {
		Com_Printf( "Couldn't stage %s.\n", QL_CONFIG_HARDWARE_FILE );
		return qfalse;
	}

	replicateFile = FS_FOpenProfileFileWrite( replicateTemp );
	if ( replicateFile == FS_INVALID_HANDLE ) {
		FS_FCloseFile( hardwareFile );
		Com_Printf( "Couldn't stage %s.\n", QL_CONFIG_REPLICATE_FILE );
		return qfalse;
	}

	FS_Printf( hardwareFile,
		"// Hardware cfg - Generated by FnQL for QUAKE LIVE compatibility. Do not modify" Q_NEWLINE );
	FS_Printf( replicateFile,
		"// Replicate cfg - Generated by FnQL for QUAKE LIVE compatibility. Do not modify" Q_NEWLINE );
	Key_WriteBindings( replicateFile );
	Cmd_WriteAliases( hardwareFile );
	Cvar_WriteQLConfigVariables( hardwareFile, replicateFile, qfalse );

	FS_FCloseFile( replicateFile );
	FS_FCloseFile( hardwareFile );
	FS_SV_Rename( hardwareTemp, QL_CONFIG_HARDWARE_FILE );
	FS_SV_Rename( replicateTemp, QL_CONFIG_REPLICATE_FILE );
	return qtrue;
}


/*
===============
Com_WriteClientConfig_f

Retail `writeClientConfig <filename>` (quakelive_steam.exe 0x4cb630) writes one
portable file holding the key bindings, the aliases, and every cloud-flagged
(0x80000) cvar whose value differs from its default, skipping cl_cdkey and
password. It is the export half of the Quake Live profile: the settings a
player takes to another machine, without the hardware-specific ones.
===============
*/
static void Com_WriteClientConfig_f( void ) {
	char	filename[MAX_QPATH];
	const char *ext;
	fileHandle_t f;

	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "Usage: writeClientConfig <filename>\n" );
		return;
	}

	Q_strncpyz( filename, Cmd_Argv(1), sizeof( filename ) );
	COM_DefaultExtension( filename, sizeof( filename ), ".cfg" );

	if ( !FS_AllowedExtension( filename, qfalse, &ext ) ) {
		Com_Printf( "%s: Invalid filename extension: '%s'.\n", __func__, ext );
		return;
	}

	Com_Printf( "Writing %s.\n", filename );

	f = FS_FOpenFileWrite( filename );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( "Couldn't write %s.\n", filename );
		return;
	}

	FS_Printf( f, "// Client cfg - Generated by FnQL for QUAKE LIVE compatibility. Do not modify" Q_NEWLINE );
	Key_WriteBindings( f );
	Cmd_WriteAliases( f );
	Cvar_WriteQLConfigVariables( f, f, qtrue );
	FS_FCloseFile( f );
}
#endif


/*
===============
Com_WriteConfiguration

Writes key bindings and archived cvars to config file if modified
===============
*/
void Com_WriteConfiguration( void ) {
#ifndef DEDICATED
	const char *basegame;
	const char *gamedir;
#endif
	// if we are quitting without fully initializing, make sure
	// we don't write out anything
	if ( !com_fullyInitialized ) {
		return;
	}

	if ( !( cvar_modifiedFlags & ( CVAR_ARCHIVE | CVAR_CLOUD ) ) ) {
		return;
	}

#ifndef DEDICATED
	if ( Com_GameIsQuakeLive() && !com_dedicated->integer ) {
		if ( !Com_WriteQLConfigurationFiles() ) {
			return;
		}
	} else {
		Com_WriteConfigToFile( Com_ConfigFile() );
	}
#else
	Com_WriteConfigToFile( Com_ConfigFile() );
#endif
	cvar_modifiedFlags &= ~( CVAR_ARCHIVE | CVAR_CLOUD );

#ifndef DEDICATED
	gamedir = FS_GetCurrentGameDir();
	basegame = FS_GetBaseGameDir();
	if ( UI_usesUniqueCDKey() && gamedir[0] && Q_stricmp( basegame, gamedir ) ) {
		Com_WriteCDKey( gamedir, &cl_cdkey[16] );
	} else {
		Com_WriteCDKey( basegame, cl_cdkey );
	}
#endif
}


/*
===============
Com_WriteConfig_f

Write the config file to a specific name
===============
*/
static void Com_WriteConfig_f( void ) {
	char	filename[MAX_QPATH];
	const char *ext;

	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "Usage: writeconfig <filename>\n" );
		return;
	}

	Q_strncpyz( filename, Cmd_Argv(1), sizeof( filename ) );
	COM_DefaultExtension( filename, sizeof( filename ), ".cfg" );

	if ( !FS_AllowedExtension( filename, qfalse, &ext ) ) {
		Com_Printf( "%s: Invalid filename extension: '%s'.\n", __func__, ext );
		return;
	}

	Com_Printf( "Writing %s.\n", filename );
	Com_WriteConfigToFile( filename );
}


/*
================
Com_ModifyMsec
================
*/
static float com_frameFractionMsec;

float Com_FrameFractionMsec( void ) {
	return com_frameFractionMsec;
}

static int Com_ModifyMsec( int msec ) {
	int		clampTime;
	const unsigned int rules = Com_ProfileFrameRules( Com_GameProfile()->id );
	com_frameFractionMsec = 0.0f;

	if ( com_fixedtime->integer
		|| ( ( rules & FRAME_FIXEDTIME_FLOAT ) && com_fixedtime->value != 0.0f ) ) {
		msec = ( rules & FRAME_FIXEDTIME_FLOAT ) ? (int)com_fixedtime->value : com_fixedtime->integer;
	} else if ( rules & FRAME_RETAIL ) {
		if ( com_timescale->value != 0.0f
			|| ( ( rules & FRAME_CAMERA_SCALE ) && com_cameraMode->integer ) ) {
			if ( rules & FRAME_X87_PRODUCT ) {
				const double elapsed = ( rules & FRAME_FLOAT_INPUT ) ? (double)(float)msec : (double)msec;
				const double scaled = elapsed * (double)com_timescale->value;
				msec = (int)scaled;
				if ( rules & FRAME_FRACTION ) {
					/* Raven retains the rounded float product minus its integer
					 * part, then carries it in the server (cl_newClock's default). */
					com_frameFractionMsec = (float)scaled - (float)msec;
				}
			} else {
				// The installed ET executable rounds its SSE product to float.
				// Materialize it even on targets with excess x87 precision.
				volatile float scaled = (float)msec * com_timescale->value;
				msec = (int)scaled;
			}
		}
	} else if ( com_timescale->value != 1.0f || com_cameraMode->integer ) {
		msec *= com_timescale->value;
	}

	if ( msec < 1 && ( ( rules & FRAME_ALWAYS_FLOOR )
		|| ( ( rules & FRAME_RETAIL ) ? com_timescale->value != 0.0f : com_timescale->value > 0.0f ) ) ) {
		msec = 1;
		com_frameFractionMsec = 0.0f;
	}

	if ( rules & FRAME_CAP_200 ) {
		clampTime = 200;
	} else if ( rules & FRAME_CINEMATIC_CAP ) {
		clampTime = Cvar_VariableIntegerValue( "skippingCinematic" ) ? 500 : 200;
	} else
	if ( com_dedicated->integer ) {
		// dedicated servers don't want to clamp for a much longer
		// period, because it would mess up all the client's views
		// of time.
		if (com_sv_running->integer && msec > 500)
			Com_Printf( "Hitch warning: %i msec frame time\n", msec );

		clampTime = 5000;
	} else
	if ( !com_sv_running->integer ) {
		// clients of remote servers do not want to clamp time, because
		// it would skew their view of the server's time temporarily
		clampTime = 5000;
	} else {
		// for local single player gaming
		// we may want to clamp the time to prevent players from
		// flying off edges when something hitches.
		clampTime = 200;
	}

	if ( msec > clampTime ) {
		msec = clampTime;
		com_frameFractionMsec = 0.0f;
	}

	return msec;
}


/*
=================
Com_TimeVal
=================
*/
static int Com_TimeVal( int minMsec )
{
	int timeVal;

	timeVal = Com_Milliseconds() - com_frameTime;

	if ( timeVal >= minMsec )
		timeVal = 0;
	else
		timeVal = minMsec - timeVal;

	return timeVal;
}

/*
=================
Com_FrameInit
=================
*/
void Com_FrameInit( void )
{
	lastTime = com_frameTime = Com_Milliseconds();
}

/*
=================
Com_Frame
=================
*/
void Com_Frame( qboolean noDelay ) {

#ifndef DEDICATED
	static int bias = 0;
#endif
	int	gameMsec, realMsec, minMsec;
	int	sleepMsec;
	int	timeVal;
	int	timeValSV;

	int	timeBeforeFirstEvents;
	int	timeBeforeServer;
	int	timeBeforeEvents;
	int	timeBeforeClient;
	int	timeAfter;
#ifdef FNTECH3_PROFILE_H
	comProfileToken_t profFrame;
	comProfileToken_t profPacing;
	comProfileToken_t profCpu;
	comProfileToken_t profStage;
	qboolean traceHiRes;
	qboolean haveHiResTiming;
	int64_t pacingStartNs;
	int64_t pacingWaitNs;
	int64_t cpuStartNs;
	int64_t cpuEndNs;
#endif

	if ( Q_setjmp( abortframe ) ) {
		Com_RaiseUnwoundError();
#ifdef FNTECH3_PROFILE_H
		Com_ProfileResetThreadStack();
#endif
		return;			// an ERR_DROP was thrown
	}

#ifdef FNTECH3_PROFILE_H
	Com_ProfileSyncCvars();
	Com_ProfileSetFrameId( (uint64_t)com_frameNumber + 1u );
	profFrame.active = 0u;
	profPacing.active = 0u;
	profCpu.active = 0u;
	profStage.active = 0u;
	traceHiRes = ( com_speeds && com_speeds->integer >= 4 ) ? qtrue : qfalse;
	haveHiResTiming = qfalse;
	pacingStartNs = 0;
	pacingWaitNs = 0;
	cpuStartNs = 0;
	cpuEndNs = 0;
	Com_ProfileBeginFast( &profFrame, COM_PROF_CAT_ENGINE, "engine.frame", NULL,
		0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif

	minMsec = 0; // silent compiler warning

	// bk001204 - init to zero.
	//  also:  might be clobbered by `longjmp' or `vfork'
	timeBeforeFirstEvents = 0;
	timeBeforeServer = 0;
	timeBeforeEvents = 0;
	timeBeforeClient = 0;
	timeAfter = 0;

	// write config file if anything changed
#ifndef DELAY_WRITECONFIG
	Com_WriteConfiguration();
#endif

	// if "viewlog" has been modified, show or hide the log console
	if ( com_viewlog->modified ) {
		if ( !com_dedicated->integer ) {
			Sys_ShowConsole( com_viewlog->integer, qfalse );
		}
		com_viewlog->modified = qfalse;
	}

#ifdef USE_AFFINITY_MASK
	if ( com_affinityMask->modified ) {
		Com_SetAffinityMask( com_affinityMask->string );
		com_affinityMask->modified = qfalse;
	}
#endif

	//
	// main event loop
	//
	if ( com_speeds->integer ) {
		timeBeforeFirstEvents = Sys_Milliseconds();
	}

	// we may want to spin here if things are going too fast
	if ( com_dedicated->integer ) {
		// A dedicated Holomatch server sleeps 5 ms after each frame, as
		// stvoyHM.exe 1.20 does (Sleep( 5 ) before each Com_Frame, WinMain
		// 0x440a1a): the next frame starts on the first millisecond after
		// five whole ones have passed. Its SV_Frame does nothing until a
		// tick is owed, so under a timescale its frames carry about the game
		// time retail's do, 1 ms floor included, and owe ticks as they do.
		minMsec = Com_GameIsSTVEFMP() ? com_frameEndTime + 6 - com_frameTime : SV_FrameMsec();
#ifndef DEDICATED
		bias = 0;
#endif
	} else {
#ifndef DEDICATED
		if ( noDelay ) {
			minMsec = 0;
			bias = 0;
		} else {
			if ( !gw_active && com_maxfpsUnfocused->integer > 0 )
				minMsec = 1000 / com_maxfpsUnfocused->integer;
			else
			if ( com_maxfps->integer > 0 )
				minMsec = 1000 / com_maxfps->integer;
			else
				minMsec = 1;

			timeVal = com_frameTime - lastTime;
			bias += timeVal - minMsec;

			if ( bias > minMsec )
				bias = minMsec;

			// Adjust minMsec if previous frame took too long to render so
			// that framerate is stable at the requested value.
			minMsec -= bias;
		}
#endif
	}

	// waiting for incoming packets
#ifdef FNTECH3_PROFILE_H
	if ( traceHiRes || Com_ProfileEnabled() ) {
		pacingStartNs = Com_ProfileNowNs();
	}
	if ( Com_ProfileEnabled() ) {
		Com_ProfileBegin( &profPacing, COM_PROF_CAT_ENGINE, "engine.frame.pacing_sleep", NULL,
			0u, 0u, 0u, 0, COM_PROF_FLAG_PACING );
	}
#endif
	if ( noDelay == qfalse )
	do {
		if ( com_sv_running->integer ) {
			timeValSV = SV_SendQueuedPackets();
			timeVal = Com_TimeVal( minMsec );
			if ( timeValSV < timeVal )
				timeVal = timeValSV;
		} else {
			timeVal = Com_TimeVal( minMsec );
		}
		sleepMsec = timeVal;
#ifndef DEDICATED
		if ( !gw_minimized && timeVal > com_yieldCPU->integer )
			sleepMsec = com_yieldCPU->integer;
		if ( timeVal > sleepMsec )
			Com_EventLoop();
#endif
		NET_Sleep( sleepMsec * 1000 - 500 );
	} while( Com_TimeVal( minMsec ) );
#ifdef FNTECH3_PROFILE_H
	if ( profPacing.active || traceHiRes ) {
		const int64_t pacingEndNs = Com_ProfileNowNs();
		pacingWaitNs = ( pacingEndNs > pacingStartNs ) ? ( pacingEndNs - pacingStartNs ) : 0;
		if ( profPacing.active ) {
			Com_ProfileEnd( &profPacing, 0u, 0u, pacingWaitNs, 0, COM_PROF_OUTCOME_OK );
		}
		cpuStartNs = pacingEndNs;
		haveHiResTiming = traceHiRes;
	}
	if ( Com_ProfileEnabled() ) {
		Com_ProfileBegin( &profCpu, COM_PROF_CAT_ENGINE, "engine.frame.cpu", NULL,
			0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
		Com_ProfileBegin( &profStage, COM_PROF_CAT_ENGINE, "engine.frame.events_pre", NULL,
			0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
	}
#endif

	lastTime = com_frameTime;
	com_frameTime = Com_EventLoop();
	realMsec = com_frameTime - lastTime;

	// Alice's first pass counts no wait down (alice.exe Com_Frame 0x0043a0b6
	// passes 0); its client pass below does.
	Cbuf_Execute();
	if ( Com_GameProfile()->usesSteam ) {
		FNQL_Steam_Pump();
		Com_WorkshopFrame();
	}
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif

	// mess with msec if needed
	gameMsec = Com_ModifyMsec( realMsec );

	//
	// server side
	//
	if ( com_speeds->integer ) {
		timeBeforeServer = Sys_Milliseconds();
	}

#ifdef FNTECH3_PROFILE_H
	Com_ProfileBeginFast( &profStage, COM_PROF_CAT_SERVER, "engine.frame.server", NULL,
		0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif
#ifndef DEDICATED
	if ( !com_dedicated->integer ) CL_RendererSimulation( qtrue );
#endif
	SV_Frame( gameMsec, realMsec );
#ifndef DEDICATED
	if ( !com_dedicated->integer ) CL_RendererSimulation( qfalse );
#endif
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif

	// if "dedicated" has been modified, start up
	// or shut down the client system.
	// Do this after the server may have started,
	// but before the client tries to auto-connect
	if ( com_dedicated->modified ) {
		// get the latched value
		Cvar_Get( "dedicated", "0", 0 );
		com_dedicated->modified = qfalse;
		if ( !com_dedicated->integer ) {
			SV_Shutdown( "dedicated set to 0" );
			SV_RemoveDedicatedCommands();
#ifndef DEDICATED
			CL_Init();
#endif
			Sys_ShowConsole( com_viewlog->integer, qfalse );
#ifndef DEDICATED
			gw_minimized = qfalse;
			CL_StartHunkUsers();
#endif
		} else {
#ifndef DEDICATED
			CL_Shutdown( "", qfalse );
			CL_ClearMemory();
#endif
			Sys_ShowConsole( 1, qtrue );
			SV_AddDedicatedCommands();
			gw_minimized = qtrue;
		}
		if ( Com_GameProfile()->usesSteam ) {
			FNQL_Steam_Reconfigure( com_dedicated->integer
				? FNQL_STEAM_ROLE_GAME_SERVER
				: ( FNQL_STEAM_ROLE_CLIENT | FNQL_STEAM_ROLE_GAME_SERVER ) );
			SV_SteamGameServerStart( "" );
			Com_WorkshopProviderChanged();
			SV_RefreshPlatformServiceCvars();
		}
	}

#ifdef DEDICATED
	if ( com_speeds->integer ) {
		timeAfter = Sys_Milliseconds ();
		timeBeforeEvents = timeAfter;
		timeBeforeClient = timeAfter;
	}
#else
	//
	// client system
	//
	if ( !com_dedicated->integer ) {
		//
		// run event loop a second time to get server to client packets
		// without a frame of latency
		//
		if ( com_speeds->integer ) {
			timeBeforeEvents = Sys_Milliseconds();
		}
#ifdef FNTECH3_PROFILE_H
		Com_ProfileBeginFast( &profStage, COM_PROF_CAT_ENGINE, "engine.frame.events_client", NULL,
			0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif
		Com_EventLoop();

		// Alice counts its millisecond waits down here, by the frame time the
		// server has just run (alice.exe 0x0043a183, after SV_Frame); a
		// dedicated server never makes this pass, so there only a one-frame
		// wait ever ends. Only Alice reads the time.
		Cbuf_SetFrameMsec( gameMsec );
		Cbuf_Execute();

		if ( Com_GameIsQuakeLive() ) {
			CL_WebHost_Frame();
		}
#ifdef FNTECH3_PROFILE_H
		Com_ProfileEndFast( &profStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif

		//
		// client side
		//
		if ( com_speeds->integer ) {
			timeBeforeClient = Sys_Milliseconds();
		}

#ifdef FNTECH3_PROFILE_H
		Com_ProfileBeginFast( &profStage, COM_PROF_CAT_ENGINE, "engine.frame.client", NULL,
			0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif
		CL_Frame( gameMsec, realMsec );
#ifdef FNTECH3_PROFILE_H
		Com_ProfileEndFast( &profStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif

		if ( com_speeds->integer ) {
			timeAfter = Sys_Milliseconds();
		}
	}
#endif

#ifdef FNTECH3_PROFILE_H
	Com_ProfileBeginFast( &profStage, COM_PROF_CAT_ENGINE, "engine.frame.net_flush", NULL,
		0u, 0u, 0u, 0, COM_PROF_FLAG_NONE );
#endif
	NET_FlushPacketQueue( 0 );
#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profStage, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif

	Cbuf_Wait();

#ifdef FNTECH3_PROFILE_H
	if ( profCpu.active || haveHiResTiming ) {
		cpuEndNs = Com_ProfileNowNs();
		if ( profCpu.active ) {
			Com_ProfileEnd( &profCpu, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
		}
	}
	Com_ProfileEndFast( &profFrame, 0u, 0u, pacingWaitNs, 0, COM_PROF_OUTCOME_OK );
#endif

	//
	// report timing information
	//
	if ( com_speeds->integer ) {
		int			all, sv, ev, cl;

		all = timeAfter - timeBeforeServer;
		sv = timeBeforeEvents - timeBeforeServer;
		ev = timeBeforeServer - timeBeforeFirstEvents + timeBeforeClient - timeBeforeEvents;
		cl = timeAfter - timeBeforeClient;
		sv -= time_game;
		cl -= time_frontend + time_backend;

#ifdef FNTECH3_PROFILE_H
		if ( com_speeds->integer >= 4 && haveHiResTiming && cpuEndNs >= cpuStartNs ) {
			Com_Printf( "frame:%i all:%3i sv:%3i ev:%3i cl:%3i gm:%3i rf:%3i bk:%3i cpu_us:%lld pacing_us:%lld\n",
				com_frameNumber, all, sv, ev, cl, time_game, time_frontend, time_backend,
				(long long)( ( cpuEndNs - cpuStartNs ) / 1000 ), (long long)( pacingWaitNs / 1000 ) );
		} else
#endif
		Com_Printf ("frame:%i all:%3i sv:%3i ev:%3i cl:%3i gm:%3i rf:%3i bk:%3i\n",
					 com_frameNumber, all, sv, ev, cl, time_game, time_frontend, time_backend );
	}

	//
	// trace optimization tracking
	//
	if ( com_showtrace->integer ) {

		extern	int c_traces, c_brush_traces, c_patch_traces;
		extern	int	c_pointcontents;

		Com_Printf ("%4i traces  (%ib %ip) %4i points\n", c_traces,
			c_brush_traces, c_patch_traces, c_pointcontents);
		c_traces = 0;
		c_brush_traces = 0;
		c_patch_traces = 0;
		c_pointcontents = 0;
	}

	com_frameNumber++;
	com_frameEndTime = Sys_Milliseconds();
}


/*
=================
Com_Shutdown
=================
*/
static void Com_Shutdown( void ) {
	// Wake, cancel, drain, and join all job workers before tearing down
	// profiler state, shared services, logs, or filesystem state.
	Jobs_Shutdown();
	Q_SetVaOwnerThreadGuard( NULL );

#ifdef FNTECH3_PROFILE_H
	Com_ProfileShutdown();
#endif
	if ( Com_GameProfile() && Com_GameProfile()->usesSteam ) {
		Com_WorkshopShutdown();
		FNQL_Steam_Shutdown();
	}
	Zmq_ShutdownRuntime();

	if ( logfile != FS_INVALID_HANDLE ) {
		FS_FCloseFile( logfile );
		logfile = FS_INVALID_HANDLE;
	}

	if ( com_journalFile != FS_INVALID_HANDLE ) {
		FS_FCloseFile( com_journalFile );
		com_journalFile = FS_INVALID_HANDLE;
	}

	if ( com_journalDataFile != FS_INVALID_HANDLE ) {
		FS_FCloseFile( com_journalDataFile );
		com_journalDataFile = FS_INVALID_HANDLE;
	}
}

//------------------------------------------------------------------------


/*
===========================================
command line completion
===========================================
*/

/*
==================
Field_Clear
==================
*/
void Field_Clear( field_t *edit ) {
	memset( edit->buffer, 0, sizeof( edit->buffer ) );
	edit->cursor = 0;
	edit->scroll = 0;
}

static const char *completionString;
static char shortestMatch[MAX_TOKEN_CHARS];
static int	matchCount;
// field we are working on, passed to Field_AutoComplete(&g_consoleCommand for instance)
static field_t *completionField;
static qboolean completionQueryMode;
static fieldCompletionQueryCallback_t completionQueryCallback;
static void *completionQueryContext;
static qboolean completionQueryAppendSpace;
static qboolean completionQueryCollectAll;

static qboolean Field_IsUtf8ContinuationByte( unsigned char value )
{
	return ( value & 0xc0u ) == 0x80u ? qtrue : qfalse;
}


static size_t Field_ClampUtf8Boundary( const char *text, size_t offset )
{
	while ( offset > 0 &&
		Field_IsUtf8ContinuationByte( (unsigned char)text[ offset ] ) ) {
		offset--;
	}

	return offset;
}


static void Field_CopyUtf8Prefix( char *destination, size_t capacity,
	const char *source )
{
	size_t sourceLength;
	size_t copyLength;

	if ( capacity == 0 ) {
		return;
	}

	sourceLength = strlen( source );
	copyLength = sourceLength < capacity ? sourceLength : capacity - 1;
	if ( copyLength < sourceLength ) {
		copyLength = Field_ClampUtf8Boundary( source, copyLength );
	}

	memcpy( destination, source, copyLength );
	destination[ copyLength ] = '\0';
}


static unsigned char Field_FoldCompletionByte( unsigned char value )
{
	if ( value >= 'A' && value <= 'Z' ) {
		return (unsigned char)( value + ( 'a' - 'A' ) );
	}

	return value;
}

/*
===============
FindMatches
===============
*/
static void FindMatches( const char *s ) {
	int		i, n;
	qboolean prefixMatch;

	prefixMatch = ( Q_stricmpn( s, completionString, strlen( completionString ) ) == 0 ) ? qtrue : qfalse;
	if ( !prefixMatch && !( completionQueryMode && completionQueryCollectAll ) ) {
		return;
	}

	if ( completionQueryMode && completionQueryCallback ) {
		if ( ( prefixMatch || completionQueryCollectAll ) &&
			!completionQueryCallback( s, completionQueryContext ) ) {
			completionQueryCallback = NULL;
		}
	}

	if ( !prefixMatch ) {
		return;
	}

	matchCount++;
	if ( matchCount == 1 ) {
		Field_CopyUtf8Prefix( shortestMatch, sizeof( shortestMatch ), s );
		return;
	}

	n = (int)strlen(s);
	// cut shortestMatch to the amount common with s
	for ( i = 0 ; shortestMatch[i] ; i++ ) {
		if ( i >= n ) {
			shortestMatch[i] = '\0';
			break;
		}

		if ( Field_FoldCompletionByte( (unsigned char)shortestMatch[i] ) !=
			Field_FoldCompletionByte( (unsigned char)s[i] ) ) {
			i = (int)Field_ClampUtf8Boundary( shortestMatch, (size_t)i );
			shortestMatch[i] = '\0';
			break;
		}
	}
}


/*
===============
PrintMatches
===============
*/
static void PrintMatches( const char *s ) {
	if ( !Q_stricmpn( s, shortestMatch, strlen( shortestMatch ) ) ) {
		Com_Printf( "    %s\n", s );
	}
}


/*
===============
PrintCvarMatches
===============
*/
static void PrintCvarMatches( const char *s ) {
	char value[ TRUNCATE_LENGTH ];

	if ( !Q_stricmpn( s, shortestMatch, strlen( shortestMatch ) ) ) {
		Com_TruncateLongString( value, Cvar_VariableString( s ) );
		Com_Printf( "    %s = \"%s\"\n", s, value );
	}
}


/*
===============
Field_FindFirstSeparator
===============
*/
static const char *Field_FindFirstSeparator( const char *s )
{
	char c;
	while ( (c = *s) != '\0' ) {
		if ( c == ';' )
			return s;
		s++;
	}
	return NULL;
}


/*
===============
Field_AddSpace
===============
*/
static void Field_AddSpace( void )
{
	size_t len = strlen( completionField->buffer );
	if ( len && len < sizeof( completionField->buffer ) - 2 && completionField->buffer[ len - 1 ] != ' ' )
	{
		memcpy( completionField->buffer + len, " ", 2 );
		completionField->cursor = (int)(len + 1);
	}
}


/*
===============
Field_Complete
===============
*/
static qboolean Field_Complete( void )
{
	size_t bufferLength;
	size_t completionLength;
	size_t completionOffset;
	size_t replacementLength;

	if( matchCount == 0 )
		return qtrue;

	if ( completionQueryMode ) {
		completionQueryAppendSpace = ( matchCount == 1 ) ? qtrue : qfalse;
		return qtrue;
	}

	bufferLength = strlen( completionField->buffer );
	completionLength = strlen( completionString );
	if ( completionLength > bufferLength ) {
		return qtrue;
	}

	completionOffset = bufferLength - completionLength;
	replacementLength = strlen( shortestMatch );
	if ( completionOffset + replacementLength >
		sizeof( completionField->buffer ) - 2 ) {
		return qtrue;
	}

	memcpy( &completionField->buffer[ completionOffset ], shortestMatch,
		replacementLength + 1 );
	completionField->cursor = (int)( completionOffset + replacementLength );

	if( matchCount == 1 )
	{
		Field_AddSpace();
		return qtrue;
	}

	Com_Printf( "]%s\n", completionField->buffer );

	return qfalse;
}


/*
===============
Field_CompleteKeyname
===============
*/
void Field_CompleteKeyname( void )
{
	matchCount = 0;
	shortestMatch[ 0 ] = '\0';

	Key_KeynameCompletion( FindMatches );

	if ( !Field_Complete() )
		Key_KeynameCompletion( PrintMatches );
}


/*
===============
Field_CompleteKeyBind
===============
*/
void Field_CompleteKeyBind( int key )
{
	const char *value;
	int vlen;
	int blen;

	value = Key_GetBinding( key );
	if ( value == NULL || *value == '\0' )
		return;

	blen = (int)strlen( completionField->buffer );
	vlen = (int)strlen( value );

	if ( Field_FindFirstSeparator( (char*)value ) )
	{
		value = va( "\"%s\"", value );
		vlen += 2;
	}

	if ( vlen + blen > sizeof( completionField->buffer ) - 2 )
	{
		//vlen = sizeof( completionField->buffer ) - 1 - blen;
		return;
	}

	memcpy( completionField->buffer + blen, value, vlen + 1 );
	completionField->cursor = blen + vlen;

	Field_AddSpace();
}


static void Field_CompleteCvarValue( const char *value, const char *current )
{
	int vlen;
	int blen;

	if ( *value == '\0' )
		return;

	blen = (int)strlen( completionField->buffer );
	vlen = (int)strlen( value );

	if ( *current != '\0' )
	{
#if 0
		int clen = (int) strlen( current );
		if ( strncmp( value, current, clen ) == 0 ) // current value is a substring of new value
		{
			value += clen;
			vlen -= clen;
		}
		else // modification, nothing to complete
#endif
		{
			return;
		}
	}

	if ( Field_FindFirstSeparator( (char*)value ) )
	{
		value = va( "\"%s\"", value );
		vlen += 2;
	}

	if ( vlen + blen > sizeof( completionField->buffer ) - 2 )
	{
		//vlen = sizeof( completionField->buffer ) - 1 - blen;
		return;
	}

	if ( blen > 1 )
	{
		if ( completionField->buffer[ blen-1 ] == '"' && completionField->buffer[ blen-2 ] == ' ' )
		{
			completionField->buffer[ blen-- ] = '\0'; // strip starting quote
		}
	}

	memcpy( completionField->buffer + blen, value, vlen + 1 );
	completionField->cursor = vlen + blen;

	Field_AddSpace();
}


/*
===============
Field_CompleteFilename
===============
*/
void Field_CompleteFilename( const char *dir, const char *ext, qboolean stripExt, int flags )
{
	matchCount = 0;
	shortestMatch[ 0 ] = '\0';

	FS_FilenameCompletion( dir, ext, stripExt, FindMatches, flags );

	if ( !Field_Complete() )
		FS_FilenameCompletion( dir, ext, stripExt, PrintMatches, flags );
}


/*
===============
Field_CompleteCommand
===============
*/
void Field_CompleteCommand( const char *cmd, qboolean doCommands, qboolean doCvars )
{
	int	completionArgument;

	// Skip leading whitespace and quotes
	cmd = Com_SkipCharset( cmd, " \"" );
	if ( !cmd[0] ) {
		return;
	}

	Cmd_TokenizeStringIgnoreQuotes( cmd );
	completionArgument = Cmd_Argc();

	// If there is trailing whitespace on the cmd
	if( *( cmd + strlen( cmd ) - 1 ) == ' ' )
	{
		completionString = "";
		completionArgument++;
	}
	else
		completionString = Cmd_Argv( completionArgument - 1 );

#ifndef DEDICATED
	// Ensure command completion has an explicit command prefix.
	if ( completionField->buffer[ 0 ] &&
		completionField->buffer[ 0 ] != '\\' &&
		completionField->buffer[ 0 ] != '/' )
	{
		// Buffer is full, refuse to complete
		if ( strlen( completionField->buffer ) >=
			sizeof( completionField->buffer ) - 2 )
			return;

		memmove( &completionField->buffer[ 1 ],
			&completionField->buffer[ 0 ],
			strlen( completionField->buffer ) + 1 );
		completionField->buffer[ 0 ] = '/';
		completionField->cursor++;
	}
#endif

	if ( completionArgument > 1 )
	{
		const char *baseCmd = Cmd_Argv( 0 );
		const char *p;

#ifndef DEDICATED
			// This should always be true
			if ( baseCmd[ 0 ] == '\\' || baseCmd[ 0 ] == '/' )
				baseCmd++;
#endif

		if( ( p = Field_FindFirstSeparator( cmd ) ) != NULL )
		{
 			Field_CompleteCommand( p + 1, qtrue, qtrue ); // Compound command
		}
		else
		{
			qboolean argumentCompleted = Cmd_CompleteArgument( baseCmd, cmd, completionArgument );
			if ( ( matchCount == 1 || argumentCompleted ) && doCvars )
			{
				if ( cmd[0] == '/' || cmd[0] == '\\' )
					cmd++;
				Cmd_TokenizeString( cmd );
				Field_CompleteCvarValue( Cvar_VariableString( Cmd_Argv( 0 ) ), Cmd_Argv( 1 ) );
			}
		}
	}
	else
	{
		if ( completionString[0] == '\\' || completionString[0] == '/' )
			completionString++;

		matchCount = 0;
		shortestMatch[ 0 ] = '\0';

		if ( completionString[0] == '\0' ) {
			return;
		}

		if ( doCommands )
			Cmd_CommandCompletion( FindMatches );

		if ( doCvars )
			Cvar_CommandCompletion( FindMatches );

		if ( !Field_Complete() )
		{
			// run through again, printing matches
			if ( doCommands )
				Cmd_CommandCompletion( PrintMatches );

			if ( doCvars )
				Cvar_CommandCompletion( PrintCvarMatches );
		}
	}
}


/*
===============
Field_AutoComplete

Perform Tab expansion
===============
*/
void Field_AutoComplete( field_t *field )
{
	completionField = field;

	Field_CompleteCommand( completionField->buffer, qtrue, qtrue );
}


/*
===========================
Field_QueryCompletionMatches
===========================
*/
int Field_QueryCompletionMatches( const char *cmd, qboolean *appendSpace,
	fieldCompletionQueryCallback_t callback, void *context )
{
	field_t queryField;
	field_t *savedField;
	fieldCompletionQueryCallback_t savedCallback;
	void *savedContext;
	qboolean savedQueryMode;
	qboolean savedAppendSpace;
	qboolean savedCollectAll;
	size_t commandLength;

	if ( appendSpace ) {
		*appendSpace = qfalse;
	}
	if ( !cmd ) {
		return 0;
	}

	commandLength = strlen( cmd );
	if ( commandLength > sizeof( queryField.buffer ) - 2 ) {
		return 0;
	}

	Field_Clear( &queryField );
	memcpy( queryField.buffer, cmd, commandLength + 1 );
	queryField.cursor = strlen( queryField.buffer );
	queryField.widthInChars = MAX_EDIT_LINE - 1;

	savedField = completionField;
	savedCallback = completionQueryCallback;
	savedContext = completionQueryContext;
	savedQueryMode = completionQueryMode;
	savedAppendSpace = completionQueryAppendSpace;
	savedCollectAll = completionQueryCollectAll;

	completionField = &queryField;
	completionQueryMode = qtrue;
	completionQueryCallback = callback;
	completionQueryContext = context;
	completionQueryAppendSpace = qfalse;
	completionQueryCollectAll = qfalse;
	matchCount = 0;
	shortestMatch[ 0 ] = '\0';

	Field_CompleteCommand( queryField.buffer, qtrue, qtrue );

	if ( appendSpace ) {
		*appendSpace = completionQueryAppendSpace;
	}

	completionField = savedField;
	completionQueryCallback = savedCallback;
	completionQueryContext = savedContext;
	completionQueryMode = savedQueryMode;
	completionQueryAppendSpace = savedAppendSpace;
	completionQueryCollectAll = savedCollectAll;

	return matchCount;
}


/*
===========================
Field_QueryCompletionCandidates
===========================
*/
int Field_QueryCompletionCandidates( const char *cmd,
	fieldCompletionQueryCallback_t callback, void *context )
{
	field_t queryField;
	field_t *savedField;
	fieldCompletionQueryCallback_t savedCallback;
	void *savedContext;
	qboolean savedQueryMode;
	qboolean savedAppendSpace;
	qboolean savedCollectAll;
	size_t commandLength;

	if ( !cmd ) {
		return 0;
	}

	commandLength = strlen( cmd );
	if ( commandLength > sizeof( queryField.buffer ) - 2 ) {
		return 0;
	}

	Field_Clear( &queryField );
	memcpy( queryField.buffer, cmd, commandLength + 1 );
	queryField.cursor = strlen( queryField.buffer );
	queryField.widthInChars = MAX_EDIT_LINE - 1;

	savedField = completionField;
	savedCallback = completionQueryCallback;
	savedContext = completionQueryContext;
	savedQueryMode = completionQueryMode;
	savedAppendSpace = completionQueryAppendSpace;
	savedCollectAll = completionQueryCollectAll;

	completionField = &queryField;
	completionQueryMode = qtrue;
	completionQueryCallback = callback;
	completionQueryContext = context;
	completionQueryAppendSpace = qfalse;
	completionQueryCollectAll = qtrue;
	matchCount = 0;
	shortestMatch[ 0 ] = '\0';

	Field_CompleteCommand( queryField.buffer, qtrue, qtrue );

	completionField = savedField;
	completionQueryCallback = savedCallback;
	completionQueryContext = savedContext;
	completionQueryMode = savedQueryMode;
	completionQueryAppendSpace = savedAppendSpace;
	completionQueryCollectAll = savedCollectAll;

	return matchCount;
}


/*
==================
Com_RandomBytes

fills string array with len random bytes, preferably from the OS randomizer
==================
*/
void Com_RandomBytes( byte *string, int len )
{
	int i;

	if ( Sys_RandomBytes( string, len ) )
		return;

	Com_Printf( S_COLOR_YELLOW "Com_RandomBytes: using weak randomization\n" );
	srand( time( NULL ) );
	for( i = 0; i < len; i++ )
		string[i] = (unsigned char)( rand() % 256 );
}


#if 0
static qboolean strgtr(const char *s0, const char *s1) {
	int l0, l1, i;

	l0 = strlen( s0 );
	l1 = strlen( s1 );

	if ( l1 < l0 ) {
		l0 = l1;
	}

	for( i = 0; i < l0; i++ ) {
		if ( s1[i] > s0[i] ) {
			return qtrue;
		}
		if ( s1[i] < s0[i] ) {
			return qfalse;
		}
	}
	return qfalse;
}
#endif


/*
==================
Com_SortList
==================
*/
void Com_SortList( char **list, int n )
{
	const char *m;
	char *temp;
	int i, j;
	i = 0;
	j = n;
	m = list[ n >> 1 ];
	do
	{
		while ( strcmp( list[i], m ) < 0 ) i++;
		while ( strcmp( list[j], m ) > 0 ) j--;
		if ( i <= j )
		{
			temp = list[i];
			list[i] = list[j];
			list[j] = temp;
			i++;
			j--;
		}
	}
	while ( i <= j );
	if ( j > 0 ) Com_SortList( list, j );
	if ( n > i ) Com_SortList( list+i, n-i );
}


/*
==================
Com_SortFileList
==================
*/
#if 0
void Com_SortFileList( char **list, int nfiles, int fastSort )
{
	if ( nfiles > 1 && fastSort )
	{
		Com_SortList( list, nfiles-1 );
	}
	else // defrag mod demo UI can't handle _properly_ sorted directories
	{
		int i, flag;
		do {
			flag = 0;
			for( i = 1; i < nfiles; i++ ) {
				if ( strgtr( list[i-1], list[i] ) ) {
					char *temp = list[i];
					list[i] = list[i-1];
					list[i-1] = temp;
					flag = 1;
				}
			}
		} while( flag );
	}
}
#endif
