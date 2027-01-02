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

#include "../qcommon/profile_frame_time.h"
#include "../qcommon/profile.h"
#include "../qcommon/jobs.h"
#include "server.h"
#include "ql_extension_engine.hpp"
#include "ql_client_packages.hpp"
#include "../compat/rtcw_game_abi.h"
#include "server_stvef_policy.hpp"

#include <array>
#include <cstring>
#include <type_traits>

namespace {

struct QLCvarConfigstringChannel {
	int cvarFlag;
	int configstring;
	const char *label;
};

constexpr std::array<QLCvarConfigstringChannel, 4> kQLCvarConfigstringChannels{{
	{ CVAR_QL_PMOVE_SETTINGS, CS_QL_PMOVE_SETTINGS, "pmove settings" },
	{ CVAR_QL_ARMOR_TIERED, CS_QL_ARMOR_TIERED, "tiered armor" },
	{ CVAR_QL_WEAPON_RELOAD, CS_QL_WEAPON_RELOAD, "weapon reload" },
	{ CVAR_QL_PLAYER_APPEARANCE, CS_QL_PLAYER_APPEARANCE, "player appearance" },
}};

}

void SV_UpdateSysteminfoConfigstring() {
	if ( Com_GameIsQ3Test() ) {
		SV_SetConfigstring( CS_SYSTEMINFO, SV_Q3TestSysteminfo() );
		// 1.02-1.05 publish cheats in the serverinfo instead.
		SV_SetConfigstring( CS_SERVERINFO, SV_Q3TestServerinfo() );
	} else if ( Com_GameIsQuake3IHV() ) {
		// Original 0x41986e..0x4198bd publishes these two keys before SpawnEntities.
		// API 4 clients do not consume the retail sv_* systeminfo contract.
		SV_SetConfigstring( 1, va( "\\serverid\\%i\\mapChecksum\\%s", sv.serverId,
			Cvar_VariableString( "sv_mapChecksum" ) ) );
	} else {
		SV_SetConfigstring( CS_SYSTEMINFO, Cvar_InfoString_Big( CVAR_SYSTEMINFO, nullptr ) );
	}
	cvar_modifiedFlags &= ~CVAR_SYSTEMINFO;
}

/*
===============
SV_SendConfigstring

Creates and sends the server command necessary to update the CS index for the
given client
===============
*/
static bool SV_SkipCastConfigstrings( const client_t *client ) {
	// SP cast never consume these updates. MP applies the same rule only
	// to its single-player game type; its other modes retain normal delivery.
	return ( Com_GameIsRTCWSP() || ( Com_GameIsRTCWMP()
		&& sv_gametype->integer == GT_SINGLE_PLAYER ) )
		&& SV_ClientIsRTCWCastAI( client );
}

static void SV_SendConfigstring(client_t *client, int index)
{
	int maxChunkSize = MAX_STRING_CHARS - 24;
	int len;

	len = strlen(sv.configstrings[index]);

	if( len >= maxChunkSize ) {
		int		sent = 0;
		int		remaining = len;
		const char	*cmd;
		std::array<char, MAX_STRING_CHARS> buf{};

		while (remaining > 0 ) {
			if ( sent == 0 ) {
				cmd = "bcs0";
			}
			else if( remaining < maxChunkSize ) {
				cmd = "bcs2";
			}
			else {
				cmd = "bcs1";
			}
			Q_strncpyz( buf.data(), &sv.configstrings[index][sent],
				maxChunkSize );

			SV_SendServerCommand( client, "%s %i \"%s\"", cmd,
				index, buf.data() );

			sent += (maxChunkSize - 1);
			remaining -= (maxChunkSize - 1);
		}
	} else {
		// standard cs, just send it
		SV_SendServerCommand( client, "cs %i \"%s\"", index,
			sv.configstrings[index] );
	}
}

/*
===============
SV_UpdateConfigstrings

Called when a client goes from CS_PRIMED to CS_ACTIVE.  Updates all
Configstring indexes that have changed while the client was in CS_PRIMED
===============
*/
void SV_UpdateConfigstrings(client_t *client)
{
	if ( SV_SkipCastConfigstrings( client ) ) {
		for ( auto &updated : client->csUpdated ) updated = qfalse;
		return;
	}
	for( int index : SV_Indices( Com_GameConfigstringLimit() ) ) {
		// if the CS hasn't changed since we went to CS_PRIMED, ignore
		if(!client->csUpdated[index])
			continue;

		// do not always send server info to all clients (Medal of Honor has
		// no such flag; see SV_SetConfigstring)
		if ( index == CS_SERVERINFO && !Com_GameIsMOHAA() ) {
			sharedEntity_t entity;
			if ( !SV_ReadGameEntityByNum( SV_ClientIndex( client ), &entity ) ) {
				Com_Error( ERR_DROP, "%s: invalid client gentity", __func__ );
				return;
			}
			if ( entity.r.svFlags & SVF_NOSERVERINFO ) {
				continue;
			}
		}

		SV_SendConfigstring(client, index);
		client->csUpdated[index] = qfalse;
	}
}

/*
===============
SV_SetConfigstring

===============
*/
void SV_SetConfigstring (int index, const char *val) {
	if ( index < 0 || index >= Com_GameConfigstringLimit() ) {
		Com_Error (ERR_DROP, "SV_SetConfigstring: bad index %i", index);
	}

	if ( !val ) {
		val = "";
	}

	// Q3Test's info strings are its releases' own (server_q3test_net.hpp).
	if ( Com_GameIsQ3Test() && index == CS_SERVERINFO ) {
		val = SV_Q3TestServerinfo();
	} else if ( Com_GameIsQ3Test() && index == CS_SYSTEMINFO ) {
		val = SV_Q3TestSysteminfo();
	} else if ( Com_GameIsQuake3IHV() && index == CS_SERVERINFO ) {
		// So is the IHV Test's serverinfo (server_q3_ihv_net.hpp).
		val = SV_IHVServerinfo();
	}

	// don't bother broadcasting an update if no change
	if ( !strcmp( val, sv.configstrings[ index ] ) ) {
		return;
	}

	// change the string in sv
	SV_ZFree( sv.configstrings[index] );
	sv.configstrings[index] = CopyString( val );

	// IHV carries one sequence for every configstring change in each snapshot
	// header, so a client can tell which updates it has already seen.
	sv.configstringSequence++;

	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestConfigstringChanged( index );
		return;
	}
	// The IHV Test repeats changes in its clients' datagrams instead.
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetConfigstringChanged( index );
		return;
	}

	// send it to all the clients if we aren't
	// spawning a new server
	if ( sv.state == SS_GAME || sv.restarting ) {

		// send the data to all relevant clients
		for ( client_t &client : SV_Clients() ) {
			if ( client.state >= CS_PRIMED && SV_SkipCastConfigstrings( &client ) ) {
				continue;
			}
			if ( client.state < CS_ACTIVE ) {
				if ( client.state == CS_PRIMED || client.state == CS_CONNECTED ) {
					// track CS_CONNECTED clients as well to optimize gamestate acknowledge after downloading/retransmission
					client.csUpdated[index] = qtrue;
				}
				continue;
			}
			// do not always send server info to all clients. Medal of Honor's
			// entities are not Quake III's and it has no such flag.
			if ( index == CS_SERVERINFO && !Com_GameIsMOHAA() ) {
				sharedEntity_t entity;
				if ( !SV_ReadGameEntityByNum( SV_ClientIndex( &client ),
					&entity ) ) {
					Com_Error( ERR_DROP, "%s: invalid client gentity", __func__ );
					return;
				}
				if ( entity.r.svFlags & SVF_NOSERVERINFO ) {
					continue;
				}
			}

			SV_SendConfigstring(&client, index);
		}
	}
}

/*
================
SV_UpdateQLCvarConfigstrings

Retail Quake Live groups native qagame cvars by four public flag bits and
publishes each group as an info string owned by the engine. Native cgame reads
these exact configstrings during bootstrap and whenever a flagged cvar changes.
================
*/
void SV_UpdateQLCvarConfigstrings( qboolean force ) {
	if ( !Com_GameIsQuakeLive() ) {
		return;
	}

	for ( const QLCvarConfigstringChannel &channel : kQLCvarConfigstringChannels ) {
		if ( !force && !( cvar_modifiedFlags & channel.cvarFlag ) ) {
			continue;
		}

		qboolean truncated = qfalse;
		const char *info = Cvar_InfoString( channel.cvarFlag, &truncated );
		SV_SetConfigstring( channel.configstring, info );
		cvar_modifiedFlags &= ~channel.cvarFlag;

		if ( truncated ) {
			Com_Printf( S_COLOR_YELLOW
				"WARNING: truncated Quake Live %s configstring 0x%X\n",
				channel.label, channel.configstring );
		}
	}
}

void SV_UpdateRTCWCvarConfigstrings( qboolean force ) {
	if ( ( !Com_GameIsRTCWMP() && !Com_GameIsWolfET() ) || ( !force && !( cvar_modifiedFlags & CVAR_RTCW_WOLFINFO ) ) ) {
		return;
	}
	qboolean truncated = qfalse;
	const char *info = Cvar_InfoString( CVAR_RTCW_WOLFINFO, &truncated );
	SV_SetConfigstring( Com_GameIsWolfET() ? (int)FNTECH3_WOLFET_CS_WOLFINFO : (int)FNTECH3_RTCW_MP_CS_WOLFINFO, info );
	cvar_modifiedFlags &= ~CVAR_RTCW_WOLFINFO;
	if ( truncated ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: truncated %s WOLFINFO configstring\n", Com_GameProfile()->key );
	}
}


/*
===============
SV_GetConfigstring
===============
*/
void SV_GetConfigstring( int index, char *buffer, int bufferSize ) {
	if ( bufferSize < 1 ) {
		Com_Error( ERR_DROP, "SV_GetConfigstring: bufferSize == %i", bufferSize );
	}
	if ( index < 0 || index >= Com_GameConfigstringLimit() ) {
		Com_Error (ERR_DROP, "SV_GetConfigstring: bad index %i", index);
	}
	if ( !sv.configstrings[index] ) {
		buffer[0] = '\0';
		return;
	}

	Q_strncpyz( buffer, sv.configstrings[index], bufferSize );
}


/*
===============
SV_SetUserinfo

===============
*/
void SV_SetUserinfo( int index, const char *val ) {
	if ( index < 0 || index >= sv.maxclients ) {
		Com_Error( ERR_DROP, "%s: bad index %i", __func__, index );
	}

	if ( !val ) {
		val = "";
	}

	client_t &client = SV_ClientForIndex( index );
	Q_strncpyz( client.userinfo, val, SV_ArraySize( client.userinfo ) );
	Q_strncpyz( client.name, Info_ValueForKey( val, "name" ), SV_ArraySize(client.name) );
}



/*
===============
SV_GetUserinfo

===============
*/
void SV_GetUserinfo( int index, char *buffer, int bufferSize ) {
	if ( bufferSize < 1 ) {
		Com_Error( ERR_DROP, "%s: bufferSize == %i", __func__, bufferSize );
	}
	if ( index < 0 || index >= sv.maxclients ) {
		Com_Error( ERR_DROP, "%s: bad index %i", __func__, index );
	}
	Q_strncpyz( buffer, SV_ClientForIndex( index ).userinfo, bufferSize );
}


/*
================
SV_CreateBaseline

Entity baselines are used to compress non-delta messages
to the clients -- only the fields that differ from the
baseline will be transmitted
================
*/
static void SV_CreateBaseline( void ) {
	sharedEntity_t entity;

	// IHV keeps native entity states as its baselines, and takes Quake II's
	// rule for which entities get one (server_q3_ihv_game.hpp).
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVServerBaselines();
		return;
	}
	// Medal of Honor's baselines are its own entity states.
	if ( Com_GameIsMOHAA() ) {
		SV_MOHAACreateBaselines();
		return;
	}
	// So are Q3Test's.
	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestCreateBaselines();
		return;
	}

	for ( int entnum : SV_Indices( sv.num_entities ) ) {
		if ( !SV_ReadGameEntityByNum( entnum, &entity ) ) {
			Com_Error( ERR_DROP, "%s: invalid gentity %i", __func__, entnum );
			return;
		}
		if ( !entity.r.linked ) {
			continue;
		}
		entity.s.number = entnum;
		if ( !SV_WriteGameEntityByNum( entnum, &entity ) ) {
			Com_Error( ERR_DROP, "%s: gentity write failed for %i",
				__func__, entnum );
			return;
		}

		//
		// take current state as baseline
		//
		sv.svEntities[ entnum ].baseline = entity.s;
		sv.baselineUsed[ entnum ] = 1;
	}
}


/*
===============
SV_BoundMaxClients
===============
*/
static int SV_BoundMaxClients( int minimum ) {
	// get the current maxclients value
	Cvar_Get( "sv_maxclients", Com_GameProfile()->server.clients, 0 );

	if ( sv_maxclients->integer < minimum ) {
		Cvar_SetIntegerValue( "sv_maxclients", minimum );
		sv_maxclients->modified = qfalse;
		return minimum;
	}

	sv_maxclients->modified = qfalse;

	return sv_maxclients->integer;
}


/*
===============
SV_SetSnapshotParams
===============
*/
static void SV_SetSnapshotParams( void )
{
	// PACKET_BACKUP frames is just about 6.67MB so use that even on listen servers
	svs.numSnapshotEntities = PACKET_BACKUP * MAX_GENTITIES;
}


/*
===============
SV_AllocClients
===============
*/
static void SV_AllocClients( int count )
{
	static_assert( std::is_trivial_v<client_t>, "Client storage must support zero initialization" );
	svs.clients = SV_ZTagMallocArray<client_t>( count, TAG_CLIENTS );
	sv.maxclients = count;
	for ( client_t &client : SV_Clients() ) {
		SV_ClearClient( client );
	}
	SV_SetSnapshotParams();
}


/*
===============
SV_Startup

Called when a host starts a map when it wasn't running
one before.  Successive map or map_restart commands will
NOT cause this to be called, unless the game is exited to
the menu system first.
===============
*/
static void SV_Startup( void ) {
	if ( svs.initialized ) {
		Com_Error( ERR_FATAL, "SV_Startup: svs.initialized" );
	}

	// A sv_maxclients set since the cvar was registered, by a server's own
	// cfg say, is latched: take it before the client array is sized, as each
	// retail engine's SV_Startup does (quake3.exe 1.32 0x438b5f, WolfMP.exe
	// 1.4 0x438e98, etded.exe 2.60b 0x42d398). Left latched, the game
	// module's registration applied it later, and the first map_restart --
	// RTCW's and ET's at the end of their warm-up -- reloaded the map for it.
	SV_AllocClients( SV_BoundMaxClients( 1 ) );
	SV_ResetServerCvarRuntime();

	sv_maxclients->modified = qfalse;

	svs.initialized = qtrue;

	// Don't respect sv_killserver unless a server is actually running
	if ( sv_killserver->integer ) {
		Cvar_Set( "sv_killserver", "0" );
	}

	Cvar_Set( "sv_running", "1" );

	// Join the ipv6 multicast group now that a map is running so clients can scan for us on the local network.
#ifdef USE_IPV6
	NET_JoinMulticast6();
#endif
	Jobs_ScopeOpen( JOB_SCOPE_MASK_CONNECTION );
}


/*
==================
SV_ChangeMaxClients
==================
*/
void SV_ChangeMaxClients( void ) {
	client_t *oldClients;
	int		maxclients;
	int		count;

	// get the highest client number in use
	count = 0;
	for ( SV_ClientSlot slot : SV_ClientSlots() ) {
		if ( slot.client.state >= CS_CONNECTED ) {
			if ( slot.index > count ) {
				count = slot.index;
			}
		}
	}
	count++;

	// never go below the highest client number in use
	maxclients = SV_BoundMaxClients( count );

	// if still the same
	if ( maxclients == sv.maxclients ) {
		return;
	}

	oldClients = SV_HunkTempAllocArray<client_t>( count );
	const auto freeOldClients = SV_MakeScopeExit( [&]() { SV_HunkFreeTemp( oldClients ); } );

	// copy the clients to hunk memory
	for ( SV_ClientSlot slot : SV_ClientSlots() ) {
		if ( slot.index >= count ) {
			break;
		}
		if ( slot.client.state >= CS_CONNECTED ) {
			oldClients[slot.index] = slot.client;
		} else {
			SV_ClearClient( oldClients[slot.index] );
		}
	}

	// free old clients arrays
	SV_ZFree( svs.clients );

	// allocate new clients
	SV_AllocClients( maxclients );

	// copy the clients over
	for ( SV_ClientSlot slot : SV_ClientSlots() ) {
		if ( slot.index >= count ) {
			break;
		}
		if ( oldClients[slot.index].state >= CS_CONNECTED ) {
			slot.client = oldClients[slot.index];
			// An empty transmit queue's tail points at the head field inside
			// the client itself, so the copied pointer still aims into the
			// array that was just freed.  A non-empty queue's tail lives in
			// its last heap buffer and stays valid.
			if ( !slot.client.netchan_start_queue ) {
				slot.client.netchan_end_queue = &slot.client.netchan_start_queue;
			}
		}
	}
}


/*
================
SV_KeepsLevelTime

Whether the profile's game runs on the server's own clock, which a map change
keeps and only a shutdown clears (FRAME_KEEP_LEVEL_TIME). The retail Quake III,
RTCW, Enemy Territory, Holomatch and Jedi multiplayer engines' does, whoever is
connected and whatever sv_levelTimeReset says.
================
*/
static bool SV_KeepsLevelTime( void ) {
	return ( Com_ProfileFrameRules( Com_GameProfile()->id ) & FRAME_KEEP_LEVEL_TIME ) != 0;
}

// Whether a map change starts the level clock again: sv_levelTimeReset, or
// always in Quake Live's (FRAME_RESET_LEVEL_TIME).
static bool SV_LevelTimeResets( void ) {
	const unsigned int rules = Com_ProfileFrameRules( Com_GameProfile()->id );
	return ( sv_levelTimeReset->integer || ( rules & FRAME_RESET_LEVEL_TIME ) ) && !SV_KeepsLevelTime();
}

// Whether every level starts its clock at 1000, whatever the last level's
// time and whoever is connected, as Raven's single-player engines do
// (FRAME_LEVEL_TIME_1000).
static bool SV_LevelTimeStartsAt1000( void ) {
	return ( Com_ProfileFrameRules( Com_GameProfile()->id ) & FRAME_LEVEL_TIME_1000 ) != 0;
}


/*
================
SV_ClearServer
================
*/
static void SV_ClearServer( void ) {
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );

	for ( int index : SV_Indices( Com_GameConfigstringLimit() ) ) {
		SV_ZFree( sv.configstrings[index] );
	}

	const int preservedTime = SV_LevelTimeResets() ? 0 : sv.time;
	// Do not use aggregate assignment for these large persistent blocks.  MSVC's
	// debug codegen materializes a complete temporary on the caller's stack.
	std::memset( &sv, 0, sizeof( sv ) );
	sv.time = preservedTime;
}


/*
================
SV_SpawnServer

Change the server to a new map, taking all connected
clients along with it.
This is NOT called for map_restart
================
*/
static void SV_PrepareRTCWCampaign( void ) {
	if ( !Com_GameIsRTCWSP() ) return;
	const auto *profile = Com_GameProfile();
	Cvar_Get( "g_gameskill", "2", CVAR_SERVERINFO | CVAR_LATCH | CVAR_ARCHIVE );
	const auto *gameType = Cvar_Get( "g_gametype", profile->server.gameType,
		CVAR_SERVERINFO | CVAR_LATCH | CVAR_ARCHIVE );
	const auto *bots = Cvar_Get( "bot_enable", "1", CVAR_LATCH );
	if ( gameType->integer != GT_SINGLE_PLAYER ) return;
	// Original SP applies the pending map-command value, then allocates 64 AI
	// slots unless all 128 were explicitly requested. This precedes teardown.
	if ( sv_maxclients->latchedString ) Cvar_Get( "sv_maxclients", profile->server.clients, 0 );
	if ( sv_maxclients->integer < profile->maxClients )
		Cvar_Set( "sv_maxclients", profile->server.campaignClients );
	if ( !bots->integer ) Cvar_Set( "bot_enable", "1" );
}

/*
================
Elite Force Holomatch modes

The five Expansion Pack modes are latched serverinfo cvars whose conflicts
the engine resolves before each map, as retail does (server_stvef_policy.hpp).
================
*/
static std::array<cvar_t *, fntech3::stvef::server::PModCount> stvefModes{};

void SV_STVEFRegisterModes( void ) {
	if ( !Com_GameIsSTVEFMP() ) return;
	for ( std::size_t i = 0; i < stvefModes.size(); ++i ) {
		stvefModes[i] = Cvar_Get( fntech3::stvef::server::PModNames[i], "0",
			CVAR_SERVERINFO | CVAR_LATCH );
	}
}

void SV_STVEFClearModes( void ) {
	if ( !Com_GameIsSTVEFMP() ) return;
	for ( const char *name : fntech3::stvef::server::PModNames ) {
		Cvar_Set( name, "0" );
	}
}

bool SV_STVEFModesModified( void ) {
	if ( !Com_GameIsSTVEFMP() ) return false;
	for ( const cvar_t *mode : stvefModes ) {
		if ( mode && mode->modified ) return true;
	}
	return false;
}

bool SV_STVEFModeActive( void ) {
	if ( !Com_GameIsSTVEFMP() ) return false;
	for ( const cvar_t *mode : stvefModes ) {
		if ( mode && mode->integer ) return true;
	}
	return false;
}

// Applies the pending game type and modes, then switches off every mode the
// game type or another mode excludes. The game reads the result at init.
static void SV_PrepareSTVEFModes( void ) {
	using namespace fntech3::stvef::server;
	if ( !Com_GameIsSTVEFMP() ) return;
	const auto *gameType = Cvar_Get( "g_gametype", Com_GameProfile()->server.gameType,
		CVAR_SERVERINFO | CVAR_LATCH );
	auto &modes = stvefModes;
	PModSet requested{};
	for ( std::size_t i = 0; i < PModCount; ++i ) {
		modes[i] = Cvar_Get( PModNames[i], "0", CVAR_SERVERINFO | CVAR_LATCH );
		requested[i] = modes[i]->integer != 0;
	}
	const PModSet resolved = ResolvePMods( gameType->integer, requested );
	for ( std::size_t i = 0; i < PModCount; ++i ) {
		if ( requested[i] && !resolved[i] ) {
			Com_Printf( "%s is not available with this game type or mode; disabled.\n", PModNames[i] );
			Cvar_Set2( PModNames[i], "0", qtrue );
		}
		modes[i]->modified = qfalse;
	}
}

static void SV_ReferenceNativeModulePaks( void ) {
	if ( Com_GameIsQuakeLive() ) {
		FS_TouchFileInPak( QL_NATIVE_CGAME_DLL );
	} else if ( Com_PureProofIsNativeModulePair( Com_GameProfile() ) ) {
		char name[MAX_QPATH];
		for ( unsigned slot = 0; slot < 2; ++slot ) {
			if ( Com_GameManagerPureModuleFilename( Com_GameProfile(), slot, ARCH_STRING,
				DLL_EXT, name, sizeof( name ) ) ) FS_TouchFileInPak( name );
		}
	}
}

/*
================
SV_SetPurePaks

A pure server lists the checksums of the paks it has loaded in sv_paks, and
its clients load only from those, unless the list would not fit in the
gamestate they are sent; the server then runs degraded pure, and its
clients are not checked. SV_RemainingGameState measures that gamestate.
================
*/
static void SV_SetPurePaks( void ) {
	const char *p;

	if ( Com_GameIsQuakeLive() ) {
		std::array<char, MAX_STRING_CHARS> accepted{};
		sv.numFnqlClientPaks = 0;
		if ( sv.pure && Cvar_VariableIntegerValue( "sv_fnqlClientModules" ) ) {
			// Only the first visible pak for each client name is eligible.
			sv.numFnqlClientPaks = fnql::server::ClientPackageChecksums(
				"fnql_cgame" ARCH_STRING DLL_EXT, sv.fnqlClientPakChecksums,
				[]( const char *name, int *out, int ) {
					return FS_FileIsInPAK( name, out, nullptr ) ? 1 : 0;
				} );
		}
		for ( int i = 0; i < sv.numFnqlClientPaks; ++i ) {
			Q_strcat( accepted.data(), static_cast<int>( accepted.size() ),
				va( i ? " %i" : "%i", sv.fnqlClientPakChecksums[i] ) );
		}
		Cvar_Set( "sv_fnqlClientPaks", accepted.data() );
	}
	Cvar_Set( "sv_paks", "" );
	// Q3 and QL clients ignore the loaded-pak names. Retail ET stores them next
	// to the checksums and then dereferences them for its official-pak check, so
	// it faults without them and ET publishes both. Retail RTCW MP reads the same
	// key but never reads the names back, and a retail MP client admits to a pure
	// server without them, so that profile keeps the empty value; see
	// docs/fntech3/2026-09-17-rtcw-mp-pure-names.md.
	Cvar_Set( "sv_pakNames", "" );

	// No IHV Test or Q3Test engine has a pure mode (their executables have
	// no sv_pure or sv_paks), and their clients are sent a systeminfo of
	// their releases' own keys, which never carries a pak list
	// (SV_UpdateSysteminfoConfigstring); see docs/fntech3/2026-10-15-pure-budget-own-wires.md.
	if ( sv.pure != 0 && ( Com_GameIsQuake3IHV() || Com_GameIsQ3Test() ) ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: %s has no pure mode, so sv_pure has no effect\n",
			Com_GameProfile()->displayName );
		return;
	}

	if ( sv.pure != 0 ) {
		int freespace, pakslen, nameslen, infolen;
		qboolean overflowed = qfalse;
		qboolean infoTruncated = qfalse;
		const bool publishNames = Com_GameIsWolfET();
		qboolean namesOverflowed = qfalse;
		const char *names = publishNames ? FS_LoadedPakPureNames( &namesOverflowed ) : "";

		p = FS_LoadedPakChecksums( &overflowed );

		pakslen = strlen( p ) + 9; // + strlen( "\\sv_paks\\" )
		nameslen = publishNames ? static_cast<int>( strlen( names ) ) + 13 : 0; // + "\\sv_pakNames\\"
		freespace = SV_RemainingGameState();
		infolen = strlen( Cvar_InfoString_Big( CVAR_SYSTEMINFO, &infoTruncated ) );

		if ( infoTruncated ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: truncated systeminfo!\n" );
		}

		if ( pakslen + nameslen > freespace
			|| infolen + pakslen + nameslen >= BIG_INFO_STRING
			|| overflowed || namesOverflowed ) {
			// switch to degraded pure mode
			// this could *potentially* lead to a false "unpure client" detection
			// which is better than guaranteed drop
			Com_DPrintf( S_COLOR_YELLOW "WARNING: skipping sv_paks setup to avoid gamestate overflow\n" );
		} else {
			// the server sends these to the clients so they will only
			// load pk3s also loaded at the server
			Cvar_Set( "sv_paks", p );
			if ( publishNames ) {
				Cvar_Set( "sv_pakNames", names );
			}
			if ( *p == '\0' ) {
				Com_Printf( S_COLOR_YELLOW "WARNING: sv_pure set but no PK3 files loaded\n" );
			}
		}
	}
}

static cvar_t *SV_RegisterPureMode() {
	const auto &policy = Com_GameProfile()->server;
	// Holomatch archives sv_pure and publishes it in its serverinfo too
	// (stvoyHM.exe 1.20 SV_Init 0x433f88).
	const int holomatch = Com_GameIsSTVEFMP() ? CVAR_ARCHIVE | CVAR_SERVERINFO : 0;
	return Cvar_Get("sv_pure", policy.pure,
		CVAR_SYSTEMINFO | holomatch | (policy.pureLatched ? CVAR_LATCH : 0));
}

void SV_SpawnServer( const char *mapname, qboolean killBots ) {
	int			checksum;
	bool		isBot;
	const char	*p;

	// Close and drain map-scoped readers before tearing down game, client,
	// hunk, or collision state for a map change or savegame load.
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );

	// The original engines leave the command that started the map tokenized
	// while the game module initialises, and Enemy Territory's game reads it
	// back there: a map that opens no campaign is loaded again by that same
	// command. Unloading the client and clearing its pure lists tokenize
	// strings of their own, so the command is kept here and restored below.
	char spawnCommand[BIG_INFO_STRING];
	Q_strncpyz( spawnCommand, Cmd_Cmd(), sizeof( spawnCommand ) );

	SV_PrepareRTCWCampaign();
	SV_PrepareSTVEFModes();

	// American McGee's Alice names a spawn target after a `$`: the BSP is the
	// part before it, and the whole string is the level's name, which `mapname`
	// carries and `nextmap` repeats (server_alice_save.hpp).
	char aliceBsp[MAX_QPATH];
	const char *bspName = mapname;
	if ( Com_GameIsRitual() ) {
		bspName = SV_AlicePrepareSpawn( mapname, aliceBsp, sizeof( aliceBsp ) );
	}

#if defined(__linux__) && defined(DEDICATED)
	fnql::extensions::host.dispatch( QL_EXT_MAP_END, sv.time );
#endif
	// shut down the existing game if it is running
	if ( !Com_GameIsQuake3IHV() ) SV_ShutdownGameProgs();

	Com_Printf( "------ Server Initialization ------\n" );
	Com_Printf( "Server: %s\n", mapname );
#ifdef FNTECH3_PROFILE_H
	const uint64_t profLoadId = Com_ProfileBeginLoad( mapname );
	comProfileToken_t profSvSpawn{};
	Com_ProfileBeginFast( &profSvSpawn, COM_PROF_CAT_LOAD, "load.server.spawn", mapname,
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif

	Sys_SetStatus( "Initializing server..." );

#ifndef DEDICATED
	// if not running a dedicated server CL_MapLoading will connect the client to the server
	// also print some status stuff
	CL_MapLoading();

	// make sure all the client stuff is unloaded
	CL_ShutdownAll();
#endif

	// With the old game, the client game and the renderer all shut down,
	// nothing holds a handle into Alice's model definition cache.
	if ( Com_GameIsRitual() ) {
		SV_AliceFlushModels();
	}

	// clear the whole hunk because we're (re)loading the server
	Hunk_ClearForMap();

	// clear collision map data
	CM_ClearMap();

	Cvar_CheckRange( com_timescale, "0", nullptr, CV_FLOAT );

	// Restart renderer?
	// CL_StartHunkUsers( );

	// init client structures and svs.numSnapshotEntities
	if ( !Cvar_VariableIntegerValue( "sv_running" ) ) {
		SV_Startup();
	} else {
		// check for maxclients change
		if ( sv_maxclients->modified ) {
			SV_ChangeMaxClients();
		}
	}

#ifndef DEDICATED
	// remove pure paks that may left from client-side
	FS_PureServerSetLoadedPaks( "", "" );
	FS_PureServerSetReferencedPaks( "", "" );
#endif

	// clear pak references
	FS_ClearPakReferences( 0 );

	// allocate the snapshot entities on the hunk
	svs.snapshotEntities = SV_HunkAllocArray<entityState_t>( svs.numSnapshotEntities, h_high );

	// initialize snapshot storage
	SV_InitSnapshotStorage();

	// toggle the server bit so clients can detect that a
	// server has changed
	svs.snapFlagServerBit ^= SNAPFLAG_SERVERCOUNT;

	// set nextmap to the same map, but it may be overridden
	// by the game startup or another console command
	// Alice's already names this map, as `map <whole argument>`. EF SP reloads
	// the map in full (stvoy.exe 1.20, 0x425a52): it has no multiplayer
	// map_restart command and must reinitialize both DLL halves.
	if ( Com_GameIsSTVEFSP() ) {
		Cvar_Set( "nextmap", va( "map %s", mapname ) );
	} else if ( !Com_GameIsRitual() ) {
		Cvar_Set( "nextmap", "map_restart 0" );
	}
//	Cvar_Set( "nextmap", va("map %s", server) );

	// try to reset level time if server is empty; the retail engines that
	// keep their clock carry on from it whoever is connected, and Quake Live
	// starts every level at zero
	if ( !SV_LevelTimeResets() && !sv.restartTime && !SV_KeepsLevelTime() ) {
		bool hasConnectedClient = false;
		for ( const client_t &client : SV_Clients() ) {
			if ( client.state >= CS_CONNECTED ) {
				hasConnectedClient = true;
				break;
			}
		}
		if ( !hasConnectedClient ) {
			sv.time = 0;
		}
	}

	for ( client_t &client : SV_Clients() ) {
		// save when the server started for each client already connected
		// Alice's level clock restarts with every level (at zero, or at a
		// save's time), so its connected clients carry the old one until they
		// acknowledge the new gamestate, as they do when sv_levelTimeReset is set
		// and always in Quake Live (quakelive_steam.exe 0x4e35f0..0x4e3618).
		if ( client.state >= CS_CONNECTED && ( SV_LevelTimeResets() || Com_GameIsRitual() ) ) {
			client.oldServerTime = sv.time;
		} else {
			client.oldServerTime = 0;
		}
	}

	// preserve maxclients
	const int preservedMaxClients = sv.maxclients;
	// wipe the entire per-level structure
	SV_ClearServer();
	sv.maxclients = preservedMaxClients;
	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestSpawnReset();
	}
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetSpawnReset();
	}
	for ( int index : SV_Indices( Com_GameConfigstringLimit() ) ) {
		sv.configstrings[index] = CopyString("");
	}
	// Jedi Academy's Ghoul2 clock takes the level's time here, before its game
	// starts (jamp.exe 0x45e9e8), and again after each settling frame and the
	// last frame below.
	SV_JKAGhoul2SetTime( sv.time );

	// make sure we are not paused
#ifndef DEDICATED
	Cvar_Set( "cl_paused", "0" );
#endif

	// get latched value
	sv_pure = SV_RegisterPureMode();

	// VMs can change latched cvars instantly which could cause side-effects in SV_UserMove()
	sv.pure = sv_pure->integer;

	// get a new checksum feed and restart the file system
	srand( Com_Milliseconds() );
	Com_RandomBytes( reinterpret_cast<byte *>( &sv.checksumFeed ), sizeof( sv.checksumFeed ) );
	FS_Restart( sv.checksumFeed );
	if ( Com_GameIsWolfET() ) {
		SV_WolfETLoadGameInfo();
	}

	Sys_SetStatus( "Loading map %s", mapname );
	CM_LoadMap( va( "maps/%s.bsp", bspName ), qfalse, &checksum );

	// set serverinfo visible name
	Cvar_Set( "mapname", mapname );

	Cvar_SetIntegerValue( "sv_mapChecksum", checksum );

	// serverid should be different each time
	sv.serverId = com_frameTime;
	sv.restartedServerId = sv.serverId;
	sv.checksumFeedServerId = sv.serverId;
	Cvar_SetIntegerValue( "sv_serverid", sv.serverId );

	// clear physics interaction links
	SV_ClearWorld();
	// Ritual's world clear also names the inline models in the model block.
	if ( Com_GameIsRitual() ) {
		SV_AliceRegisterInlineModels();
	}
	// Medal of Honor's entities are linked into a world of its own.
	if ( Com_GameIsMOHAA() ) {
		SV_MOHAAClearWorld();
	}

	// media configstring setting should be done during
	// the loading stage, so connected clients don't have
	// to load during actual gameplay
	sv.state = SS_LOADING;

	// Retail Elite Force, Jedi Academy and Jedi Outcast SP start each level at
	// 1000, whoever is connected (stvoy.exe 1.20 0x425ac9, jasp.exe 1.01
	// 0x439d35, jk2sp.exe 1.02a 0x437250). They set it right after the clear;
	// nothing here reads it in between for these profiles. Elite Force's
	// delayed reference tags can truncate a fractional delay to the initial
	// time; zero means no think and leaves camera tags absent.
	if ( SV_LevelTimeStartsAt1000() ) {
		sv.time = 1000;
	}

	// load and spawn all other entities
	if ( Com_GameIsQuake3IHV() ) {
		sv.time = 1000;
		SV_UpdateSysteminfoConfigstring();
		SV_SetConfigstring( CS_SERVERINFO, Cvar_InfoString( CVAR_SERVERINFO, nullptr ) );
	}
	/* Every Q3Test engine starts a level at 1000 (SV_SpawnServer 1.02
	 * 0x41bc00, 1.06 0x41cd10). 1.02 to 1.05 publish the system and server
	 * info before the game spawns; 1.06 and later only after reconnecting
	 * the clients, as this engine does for every profile below. */
	if ( Com_GameIsQ3Test() ) {
		sv.time = 1000;
		if ( Com_Q3TestRelease()->protocol <= 36 ) {
			SV_UpdateSysteminfoConfigstring();
			SV_SetConfigstring( CS_SERVERINFO, Cvar_InfoString( CVAR_SERVERINFO, nullptr ) );
		}
	}
	if ( !SV_RTCWRestoreSaveTime() ) {
		Com_Error(ERR_DROP, "Cannot restore RTCW save time");
	}
	if ( Com_GameIsRitual() ) {
		SV_AliceRestoreLevelTime();
	}
	Cmd_TokenizeString( spawnCommand );
	// Enemy Territory's game is told when it starts inside a map load.
	if ( Com_GameIsWolfET() ) {
		Cvar_Set( "sv_serverRestarting", "1" );
	}
	SV_InitGameProgs();

	// Alice's game spawns its level, or reads it back from a save, as a step
	// of its own after Init.
	const qboolean aliceRestored = Com_GameIsRitual() ? SV_AliceSpawnLevel() : qfalse;
	// Medal of Honor's game spawns its level in steps of its own after Init.
	if ( Com_GameIsMOHAA() ) {
		SV_MOHAASpawnLevel( mapname );
	}

	// don't allow a map_restart if game is modified
	if ( sv_ammoPack ) {
		sv_ammoPack->modified = qfalse;
	}
	sv_gametype->modified = qfalse;

	sv_pure->modified = qfalse;

	// run a few frames to allow everything to settle
	if ( Com_GameIsRitual() ) {
		// Alice's three run at 0, 100 and 200, and none follow a level read
		// back from a save.
		SV_AliceSettle( aliceRestored );
	} else if ( Com_GameIsMOHAA() ) {
		// Medal of Honor's three each advance the clock first.
		SV_MOHAASettle();
	} else if ( Com_GameIsWolfET() ) {
		// Enemy Territory runs six, each with its bots at the current time
		// before advancing it (et.exe 0x4469e1..0x446a12, etded.exe
		// 0x42d111..0x42d142), as its map_restart does: the game's first frame
		// runs at the time GAME_INIT was given.
		for ( int ignored : SV_Indices( 6 ) ) {
			(void)ignored;
			Cbuf_Wait();
			VM_Call( gvm, 1, GAME_RUN_FRAME, sv.time );
			SV_BotFrame( sv.time );
			sv.time += 100;
		}
	} else {
		// Every other retail engine runs three, each at the current time
		// before advancing it, as the IHV test does, not after advancing it as
		// Quake3e does: quake3.exe 1.32 0x438d8d..0x438dc5, quakelive_steam.exe
		// 0x4e3766..0x4e37a1, WolfSP.exe 0x436f98..0x436fd7, WolfMP.exe
		// 0x439453..0x43948e, stvoy.exe 0x425b43..0x425b6e, stvoyHM.exe
		// 0x433a9d..0x433ad5, jasp.exe 0x439dbd..0x439de6, jamp.exe
		// 0x45eaee..0x45eb62, jk2sp.exe 0x4372d8..0x437308 and jk2mp.exe
		// 0x44da5c..0x44da94.
		for ( int ignored : SV_Indices( 3 ) ) {
			(void)ignored;
			Cbuf_Wait();
			VM_Call( gvm, 1, GAME_RUN_FRAME, sv.time );
			SV_BotFrame( sv.time );
			sv.time += 100;
			// jamp.exe sets it before each frame and after the last
			// (0x45eb0e, 0x45eb6a): the same clock at every frame.
			SV_JKAGhoul2SetTime( sv.time );
		}
	}

	// create a baseline for more efficient communications
	SV_CreateBaseline();

	// The IHV Test offers its clients, bots included, to its game again.
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetReconnectClients();
	}
	for ( SV_ClientSlot slot : SV_ClientSlots() ) {
		if ( Com_GameIsQuake3IHV() ) {
			break;
		}
		// send the new gamestate to all connected clients
		if ( slot.client.state >= CS_CONNECTED ) {
			const char *denied;

			/* Q3Test frees a bot's slot and clears its name without calling
			 * the game: the reloaded module knows nothing of it (1.02
			 * SV_SpawnServer 0x41be5c, 1.06 0x41cede). */
			if ( slot.client.netchan.remoteAddress.type == NA_BOT && Com_GameIsQ3Test() ) {
				slot.client.state = CS_FREE;
				slot.client.name[0] = 0;
				continue;
			}
			if ( slot.client.netchan.remoteAddress.type == NA_BOT ) {
				// Enemy Territory also drops every bot from a single-player or
				// co-op game type, and gives no reason (et.exe
				// 0x446a3f..0x446a7b, etded.exe 0x42d16f..0x42d1ab).
				// Holomatch drops them from a level its game started as single
				// player, also with no reason (stvoyHM.exe 0x433b42..0x433b7b).
				const bool wolfET = Com_GameIsWolfET();
				const bool holomatch = Com_GameIsSTVEFMP();
				if ( killBots || ( wolfET && ( SV_GameTypeIsSinglePlayer( sv_gametype->integer )
					|| SV_WolfETGameTypeIsCoop( sv_gametype->integer ) ) )
					|| ( holomatch && Cvar_VariableValue( "g_gametype" ) == GT_SINGLE_PLAYER ) ) {
					SV_DropClient( &slot.client, ( wolfET || holomatch ) ? "" : "was kicked" );
					continue;
				}
				isBot = true;
			}
			else {
				isBot = false;
			}

			// connect the client again
			denied = static_cast<const char *>( GVM_ArgPtr( VM_Call( gvm, 3, GAME_CLIENT_CONNECT, slot.index, qfalse, isBot ) ) );	// firstTime = qfalse
			if ( denied ) {
				// this generally shouldn't happen, because the client
				// was connected before the level change
				SV_DropClient( &slot.client, denied );
			} else {
				if ( !isBot ) {
					slot.client.gamestateAck = GSA_INIT; // resend gamestate, accept first correct serverId
					// when we get the next packet from a connected client,
					// the new gamestate will be sent
					slot.client.state = CS_CONNECTED;
					slot.client.gentity = nullptr;
				} else {
					// Bots are driven by botlib rather than by network
					// commands, so their existing lastUsercmd stays the anchor.
					SV_ClientEnterWorld( &slot.client, nullptr );
				}
			}
		}
	}

	// run another frame to allow things to look at all the players; Alice's
	// spawn has no such frame (0x00455363 onwards)
	Cbuf_Wait();
	if ( Com_GameIsWolfET() ) {
		// Enemy Territory's runs at the current time too (et.exe
		// 0x446b14..0x446b3a, etded.exe 0x42d244..0x42d26a).
		VM_Call( gvm, 1, GAME_RUN_FRAME, sv.time );
		SV_BotFrame( sv.time );
		sv.time += 100;
		svs.time += 100;
	} else if ( Com_GameIsQ3Test() ) {
		/* Q3Test runs no frame here, except 1.08, which runs three more
		 * after reconnecting its clients (0x41d876..0x41d8c7). */
		if ( Com_Q3TestRelease()->protocol == 40 ) {
			for ( int ignored : SV_Indices( 3 ) ) {
				(void)ignored;
				VM_Call( gvm, 1, GAME_RUN_FRAME, sv.time );
				sv.time += 100;
				svs.time += 100;
			}
		}
	} else if ( !Com_GameIsQuake3IHV() && !Com_GameIsRitual() && !Com_GameIsMOHAA() ) {
		// So does every other retail engine's (quake3.exe 0x438f02..0x438f31,
		// quakelive_steam.exe 0x4e388b..0x4e38b4, WolfSP.exe 0x437103..0x43712f,
		// WolfMP.exe 0x4395b1..0x4395e2, stvoy.exe 0x425be2..0x425bfb,
		// stvoyHM.exe 0x433c32..0x433c60, jasp.exe 0x439e69..0x439e83, jamp.exe
		// 0x45eca7..0x45eceb, jk2sp.exe 0x43736c..0x437386, jk2mp.exe
		// 0x44db99..0x44dbc8).
		VM_Call( gvm, 1, GAME_RUN_FRAME, sv.time );
		SV_BotFrame( sv.time );
		sv.time += 100;
		svs.time += 100;
		SV_JKAGhoul2SetTime( sv.time );  // jamp.exe 0x45ecf0
	}

	// Publish the selected profile's native module paks for download/proof.
	// Q3 retains its original implicit-reference behavior.
	SV_ReferenceNativeModulePaks();

	// the server sends these to the clients so they can figure
	// out which pk3s should be auto-downloaded
	p = FS_ReferencedPakNames();
	if ( FS_ExcludeReference() ) {
		SV_ReferenceNativeModulePaks();
		// rebuild referenced paks list
		p = FS_ReferencedPakNames();
	}
	Cvar_Set( "sv_referencedPakNames", p );

	p = FS_ReferencedPakChecksums();
	Cvar_Set( "sv_referencedPaks", p );

	SV_SetPurePaks();

	// Retail clients consume Workshop dependencies from this dedicated
	// configstring.  Publish it after all map and module pak references have
	// settled, independently of whether a Steam GameServer identity exists.
	if ( Com_GameProfile()->supportsWorkshop ) {
		SV_PublishWorkshopReferences();
	}

	// save systeminfo and serverinfo strings
	SV_UpdateSysteminfoConfigstring();

	SV_SetConfigstring( CS_SERVERINFO, Cvar_InfoString( CVAR_SERVERINFO, nullptr ) );
	cvar_modifiedFlags &= ~CVAR_SERVERINFO;
	SV_UpdateRTCWCvarConfigstrings( qtrue );
	if ( Com_GameIsWolfET() ) {
		Cvar_Set( "sv_serverRestarting", "0" );
	}

	if ( Com_GameIsQuakeLive() ) {
		// Retail native cgame prediction consumes these engine-owned cvar groups.
		SV_UpdateQLCvarConfigstrings( qtrue );
	} else {
		// This is a normal Quake III map spawn, not demo cinema playback.
		Cvar_Set( "sv_playingDemo", "0" );
	}

	// any media configstring setting now should issue a warning
	// and any configstring changes should be reliably transmitted
	// to all clients
	sv.state = SS_GAME;
	if ( Com_GameIsQuakeLive() ) {
		Zmq_InitStatsPublisher();
		SV_SteamGameServerStart( mapname );
	}

	// send a heartbeat now so the master will get up to date info
	SV_Heartbeat_f();

	Hunk_SetMark();

	Com_Printf ("-----------------------------------\n");

	Sys_SetStatus( "Running map %s", mapname );
#if defined(__linux__) && defined(DEDICATED)
	fnql::extensions::MapStart( mapname );
#endif
	if ( Com_GameIsQuakeLive() ) {
		SV_MapPoolRefreshCvars();
	}

	if ( Com_GameIsRitual() ) {
		SV_AliceSpawnDone();
	}
	if ( Com_GameIsMOHAA() ) {
		SV_MOHAASpawnDone();
		// A multiplayer game has only now registered its sounds, after the
		// pak list was measured, and each sound a level keeps is a
		// configstring of the gamestate: measure the list again with them.
		SV_SetPurePaks();
		SV_UpdateSysteminfoConfigstring();
	}

#ifdef FNTECH3_PROFILE_H
	Com_ProfileEndFast( &profSvSpawn, 1u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#ifdef DEDICATED
	Com_ProfileEndLoad( profLoadId, COM_PROF_OUTCOME_OK );
#else
	if ( com_dedicated && com_dedicated->integer ) {
		Com_ProfileEndLoad( profLoadId, COM_PROF_OUTCOME_OK );
	}
#endif
#endif

	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

	// Retail frame baselines are written only in Com_Frame: a level load
	// contributes to the next frame, up to that profile's cap.
	if ( !( Com_ProfileFrameRules( Com_GameProfile()->id ) & FRAME_RETAIL ) ) {
		Com_FrameInit();
	}
}


/*
===============
SV_RitualInfoKeys

Ritual's engines publish only what they register for their infostrings: the
serverinfo has no download or rate keys, and the systeminfo is `cheats`,
sv_serverid, sv_pure, sv_paks and timescale (alice.exe SV_Init
0x004555b5..0x004556fe and Cvar_Init 0x0043b4f5; fakk2.exe 1.02 SV_Init
0x00446471..0x004465ae and Cvar_Init 0x0042fb45). Their systeminfo predates
Quake III's pak-name triplet, and their clients take the cheat state from
`cheats` (alice.exe 0x0042dee8, fakk2.exe 1.02 0x00423ad8). These keys of
this engine's own stay local under those profiles.
===============
*/
static void SV_RitualInfoKeys( void ) {
	static const char *const serverInfo[] = {
		"sv_allowDownload", "sv_dlURL", "sv_dlRate", "sv_minRate", "sv_playingDemo"
	};
	static const char *const systemInfo[] = {
		"sv_cheats", "sv_pakNames", "sv_referencedPaks", "sv_referencedPakNames"
	};

	for ( const char *name : serverInfo ) {
		Cvar_Get( name, "", 0 )->flags &= ~CVAR_SERVERINFO;
	}
	for ( const char *name : systemInfo ) {
		Cvar_Get( name, "", 0 )->flags &= ~CVAR_SYSTEMINFO;
	}
	cvar_modifiedFlags |= CVAR_SERVERINFO | CVAR_SYSTEMINFO;
}


/*
===============
SV_HolomatchInfoKeys

Holomatch's serverinfo holds none of this engine's own keys: stvoyHM.exe 1.20
registers no sv_dlURL, sv_dlRate, sv_minRate or sv_playingDemo (SV_Init
0x433e00..0x434180), so they stay local under that profile.
===============
*/
static void SV_HolomatchInfoKeys( void ) {
	static const char *const ownKeys[] = { "sv_dlURL", "sv_dlRate", "sv_minRate", "sv_playingDemo" };

	for ( const char *name : ownKeys ) {
		Cvar_Get( name, "", 0 )->flags &= ~CVAR_SERVERINFO;
	}
}


/*
===============
SV_STVEFSPInfoKeys

Elite Force single player's serverinfo, which every full savegame keeps,
holds the game directory, the map, the protocol and the version alone:
stvoy.exe 1.20's SV_Init publishes only protocol and mapname there
(0x425c70..0x425dad), Com_Init the version, and its filesystem fs_game
(0x415fb7, flags 0x14). None of the rules or network keys below is
registered by that engine, so they stay local under this profile; fs_game
also stays in the systeminfo, where this engine's client reads it.
===============
*/
static void SV_STVEFSPInfoKeys( void ) {
	static const char *const ownKeys[] = { "dmflags", "timelimit", "g_gametype", "sv_keywords",
		"sv_privateClients", "sv_hostname", "sv_maxclients", "sv_minRate", "sv_maxRate", "sv_dlRate",
		"sv_floodProtect", "sv_allowDownload", "sv_dlURL", "sv_playingDemo" };

	for ( const char *name : ownKeys ) {
		Cvar_Get( name, "", 0 )->flags &= ~CVAR_SERVERINFO;
	}
	Cvar_Get( "fs_game", "", 0 )->flags |= CVAR_SERVERINFO;
}


/*
===============
SV_Init

Only called at main exe startup, not for each game
===============
*/
void SV_Init( void )
{
	const bool quakeLive = Com_GameIsQuakeLive() != 0;

	SV_AddOperatorCommands();
#if defined(__linux__) && defined(DEDICATED)
	if ( Com_GameIsQuakeLive() ) fnql::extensions::Init();
#endif

	if ( com_dedicated->integer )
		SV_AddDedicatedCommands();

	// serverinfo vars
	Cvar_Get ("dmflags", "0", CVAR_SERVERINFO);
	if ( quakeLive ) {
		// Retail loads arena metadata, the factory registry, and its map pool
		// before registering the gameplay-facing server cvars below.
		SV_FactoryInit();
	}
	const auto &serverPolicy = Com_GameProfile()->server;
	Cvar_Get ("fraglimit", serverPolicy.fragLimit, serverPolicy.fragLimitInServerInfo ? CVAR_SERVERINFO : 0);
	Cvar_Get ("timelimit", "0", CVAR_SERVERINFO);
	if ( Com_GameIsSTVEFMP() ) {
		// Holomatch registers the Expansion Pack game's team time-limit
		// cvar beside timelimit, empty and temporary (stvoyHM.exe
		// 0x433de8..0x433df7), before its game registers it.
		Cvar_Get( "timelimitWinningTeam", "", CVAR_TEMP );
	}
	sv_gametype = Cvar_Get ("g_gametype", serverPolicy.gameType, CVAR_SERVERINFO | CVAR_LATCH );
	if ( serverPolicy.mapSkill ) Cvar_Get( "g_gameskill", serverPolicy.mapSkill, CVAR_SERVERINFO | CVAR_LATCH );
	Cvar_SetDescription( sv_gametype, "Set the gametype to mod." );
	SV_STVEFRegisterModes();
	if ( quakeLive ) {
		sv_ammoPack = Cvar_Get( "g_ammoPack", "1", CVAR_LATCH );
		Cvar_SetDescription( sv_ammoPack,
			"Select the retail Quake Live ammunition-pack ruleset." );
	} else {
		sv_ammoPack = nullptr;
	}
	Cvar_Get ("sv_keywords", "", CVAR_SERVERINFO);
	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestRegisterCvars();
	}
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetRegisterCvars();
	}
	//Cvar_Get ("protocol", va("%i", PROTOCOL_VERSION), CVAR_SERVERINFO | CVAR_ROM);
	if ( Com_GameIsQuake3IHV() ) {
		// IHV's first configstring is the serverinfo, and its protocol-33
		// clients refuse a gamestate or snapshot whose serverinfo does not
		// name that protocol. The other profiles keep their own serverinfo.
		Cvar_Get( "protocol", va( "%i", Com_GameProfile()->preferredProtocol ),
			CVAR_SERVERINFO | CVAR_ROM );
	}
	sv_mapname = Cvar_Get ("mapname", "nomap", CVAR_SERVERINFO | CVAR_ROM);
	Cvar_SetDescription( sv_mapname, "Display the name of the current map being used on a server." );
	if ( !quakeLive ) {
		Cvar_SetDescription(
			Cvar_Get( "sv_playingDemo", "0", CVAR_SERVERINFO | CVAR_ROM ),
			"Read-only: 1 while the server is replaying a demo, 0 otherwise." );
	}
	sv_privateClients = Cvar_Get( "sv_privateClients", "0", CVAR_SERVERINFO );
	Cvar_CheckRange( sv_privateClients, "0", va( "%i", Com_GameClientLimit()-1 ), CV_INTEGER );
	Cvar_SetDescription( sv_privateClients, "The number of spots, out of sv_maxclients, reserved for players with the server password (sv_privatePassword)." );
	sv_hostname = Cvar_Get ("sv_hostname", "noname", CVAR_SERVERINFO | CVAR_ARCHIVE );
	Cvar_SetDescription( sv_hostname, "Sets the name of the server." );
	if ( quakeLive ) {
		sv_tags = Cvar_Get( "sv_tags", "", CVAR_ARCHIVE );
		Cvar_SetDescription( sv_tags,
			"Comma-separated custom tags appended to the retail Steam server tag set." );
	} else {
		sv_tags = nullptr;
	}
	sv_maxclients = Cvar_Get ("sv_maxclients", serverPolicy.clients, CVAR_SERVERINFO | CVAR_LATCH);
	Cvar_CheckRange( sv_maxclients, "1", va( "%i", Com_GameClientLimit() ), CV_INTEGER );
	Cvar_SetDescription( sv_maxclients, "Maximum number of people allowed to join the server." );

	sv_maxclientsPerIP = Cvar_Get( "sv_maxclientsPerIP", "3", CVAR_ARCHIVE );
	Cvar_CheckRange( sv_maxclientsPerIP, "1", nullptr, CV_INTEGER );
	Cvar_SetDescription( sv_maxclientsPerIP, "Limits number of simultaneous connections from the same IP address." );

	sv_clientTLD = Cvar_Get( "sv_clientTLD", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_clientTLD, nullptr, nullptr, CV_INTEGER );
	Cvar_SetDescription( sv_clientTLD, "Client country detection code." );

	sv_minRate = Cvar_Get( "sv_minRate", "0", CVAR_ARCHIVE_ND | CVAR_SERVERINFO );
	Cvar_SetDescription( sv_minRate, "Minimum server bandwidth (in bit per second) a client can use." );
	sv_maxRate = Cvar_Get( "sv_maxRate", "0", CVAR_ARCHIVE_ND | CVAR_SERVERINFO );
	Cvar_SetDescription( sv_maxRate, "Maximum server bandwidth (in bit per second) a client can use." );
	sv_dlRate = Cvar_Get( "sv_dlRate", "100", CVAR_ARCHIVE | CVAR_SERVERINFO );
	Cvar_CheckRange( sv_dlRate, "0", "500", CV_INTEGER );
	Cvar_SetDescription( sv_dlRate, "Bandwidth allotted to pack archive downloads via UDP, in kbyte/s." );
	sv_floodProtect = Cvar_Get( "sv_floodProtect", "1", CVAR_ARCHIVE | CVAR_SERVERINFO );
	Cvar_SetDescription( sv_floodProtect, "Toggle server flood protection to keep players from bringing the server down." );
	if ( quakeLive ) {
		sv_enableRankings = Cvar_Get( "sv_enableRankings", "0", CVAR_ARCHIVE | CVAR_SERVERINFO );
		Cvar_CheckRange( sv_enableRankings, "0", "1", CV_INTEGER );
		Cvar_SetDescription( sv_enableRankings, "Retained Quake Live rankings compatibility toggle. fnTech3 keeps this disabled because no live rankings service is owned by the engine." );
		sv_rankingsActive = Cvar_Get( "sv_rankingsActive", "0", CVAR_SERVERINFO );
		Cvar_SetDescription( sv_rankingsActive, "Reports whether the retained Quake Live rankings compatibility surface is active." );
		sv_gtid = Cvar_Get( "sv_gtid", "", CVAR_SERVERINFO | CVAR_ROM );
		Cvar_SetDescription( sv_gtid,
			"Retail Quake Live game-type identifier published by compatible game modules." );
		sv_idleRestart = Cvar_Get( "sv_idleRestart", "1", 0 );
		Cvar_CheckRange( sv_idleRestart, "0", "1", CV_INTEGER );
		Cvar_SetDescription( sv_idleRestart,
			"Restart an unattended server after the retail 24-hour uptime boundary." );
		sv_idleExit = Cvar_Get( "sv_idleExit", "120", 0 );
		Cvar_CheckRange( sv_idleExit, "0", nullptr, CV_INTEGER );
		Cvar_SetDescription( sv_idleExit,
			"Exit a dedicated process that has no running map after this many seconds; zero disables it." );
		sv_errorExit = Cvar_Get( "sv_errorExit", "1", 0 );
		Cvar_CheckRange( sv_errorExit, "0", "2", CV_INTEGER );
		Cvar_SetDescription( sv_errorExit,
			"Retail recoverable-error policy: 0 recovers, 1 exits while a server is running, 2 always exits." );
		sv_quitOnEmpty = Cvar_Get( "sv_quitOnEmpty", "0", 0 );
		Cvar_CheckRange( sv_quitOnEmpty, "0", nullptr, CV_INTEGER );
		Cvar_SetDescription( sv_quitOnEmpty,
			"Quit after this many seconds without a connected human client; zero disables it." );
		sv_quitOnExitLevel = Cvar_Get( "sv_quitOnExitLevel", "0", 0 );
		Cvar_CheckRange( sv_quitOnExitLevel, "0", nullptr, CV_INTEGER );
		Cvar_SetDescription( sv_quitOnExitLevel,
			"Level-exit policy: 0 continues, 1 stops the server, and values above 1 quit the process." );
		sv_altEntDir = Cvar_Get( "sv_altEntDir", "", 0 );
		Cvar_SetDescription( sv_altEntDir,
			"Virtual-filesystem directory containing per-map retail .ent overrides." );
		sv_dumpEntities = Cvar_Get( "sv_dumpEntities", "0", 0 );
		Cvar_CheckRange( sv_dumpEntities, "0", "1", CV_INTEGER );
		Cvar_SetDescription( sv_dumpEntities,
			"Dump the entity text used by qagame to ents/<map>.ent." );
		sv_cylinderScale = Cvar_Get( "sv_cylinderScale", "1.1f", 0 );
		Cvar_CheckRange( sv_cylinderScale, "0", "16", CV_FLOAT );
		Cvar_SetDescription( sv_cylinderScale,
			"Retail radius scale for vertical cylinder collision traces." );
		sv_vac = Cvar_Get( "sv_vac", "1", CVAR_INIT );
		Cvar_CheckRange( sv_vac, "0", "1", CV_INTEGER );
		Cvar_SetDescription( sv_vac,
			"Allow an explicitly requested Steam secure server; the provider opt-in remains authoritative." );
	} else {
		sv_enableRankings = nullptr;
		sv_rankingsActive = nullptr;
		sv_gtid = nullptr;
		sv_idleRestart = nullptr;
		sv_idleExit = nullptr;
		sv_errorExit = nullptr;
		sv_quitOnEmpty = nullptr;
		sv_quitOnExitLevel = nullptr;
		sv_altEntDir = nullptr;
		sv_dumpEntities = nullptr;
		sv_cylinderScale = nullptr;
		sv_vac = nullptr;
	}
	// Every profile's: the in-game entity editor saves these files, and
	// Quake Live's sv_altEntDir, when it holds the map's, is read first.
	sv_entityOverrides = Cvar_Get( "sv_entityOverrides", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_entityOverrides, "0", "1", CV_INTEGER );
	Cvar_SetDescription( sv_entityOverrides,
		"Load a map's entities from maps/<map>.ent beside its BSP when that file exists; 0 keeps the BSP's own." );

	// systeminfo
	sv_cheats = Cvar_Get( "sv_cheats", "1", CVAR_SYSTEMINFO | CVAR_ROM );
	if ( Com_GameIsSTVEFSP() ) {
		// Elite Force single player registers it in the systeminfo alone
		// and leaves it writable (stvoy.exe Cvar_Init 0x41404c, SV_Init
		// 0x425cb3, flags 8): its console may turn the game's cheats on in
		// the middle of a level.
		sv_cheats->flags &= ~CVAR_ROM;
	}
	if ( Com_GameIsMOHAA() ) {
		// Medal of Honor's game reads 2015's own cheat switch, which that
		// engine registers at 1 and sets as each map starts (SV_Map_f;
		// OpenMoHAA's Cvar_Init and SV_Init [O]).
		Cvar_Get( "cheats", "1", CVAR_LATCH | CVAR_SYSTEMINFO );
	}
	sv_serverid = Cvar_Get( "sv_serverid", "0", CVAR_SYSTEMINFO | CVAR_ROM );
	sv_pure = SV_RegisterPureMode();
	Cvar_SetDescription( sv_pure, "Requires clients to only get data from pack archives the server is using." );
	Cvar_Get( "sv_paks", "", CVAR_SYSTEMINFO | CVAR_ROM );
	Cvar_Get( "sv_pakNames", "", CVAR_SYSTEMINFO | CVAR_ROM );
	Cvar_Get( "sv_referencedPaks", "", CVAR_SYSTEMINFO | CVAR_ROM );
	sv_referencedPakNames = Cvar_Get( "sv_referencedPakNames", "", CVAR_SYSTEMINFO | CVAR_ROM );
	Cvar_SetDescription( sv_referencedPakNames, "Variable holds a list of all the pack archives the server loaded data from." );
	if ( quakeLive ) {
		Cvar_Get( "sv_fnqlClientModules", "0", CVAR_ARCHIVE | CVAR_LATCH );
		Cvar_Get( "sv_fnqlClientPaks", "", CVAR_SYSTEMINFO | CVAR_ROM );
		cvar_t *svReferencedSteamworks = Cvar_Get( "sv_referencedSteamworks", "", CVAR_ROM );
		Cvar_SetDescription( svReferencedSteamworks,
			"Space-separated Workshop item IDs required by the current server map." );
		Cvar_Get( "sv_rankingsProvider", "Unavailable", CVAR_ROM );
		Cvar_Get( "sv_rankingsPolicy", "compatibility-unavailable", CVAR_ROM );
		SV_RefreshPlatformServiceCvars();
		SV_RegisterSteamEventSink();
		SV_GameRefreshRankingsPolicyCvars();
	}

	// server vars
	sv_rconPassword = Cvar_Get ("rconPassword", "", CVAR_TEMP | CVAR_PRIVATE );
	Cvar_SetDescription( sv_rconPassword, "Password for remote server commands." );
	sv_privatePassword = Cvar_Get ("sv_privatePassword", "", CVAR_TEMP | CVAR_PRIVATE );
	Cvar_SetDescription( sv_privatePassword, "Set password for private clients to login with." );
	sv_fps = Cvar_Get ("sv_fps", quakeLive ? "40" : "20", CVAR_TEMP );
	// Both Elite Force servers take any rate from 1 (stvoy.exe 1.20 0x426633,
	// stvoyHM.exe 0x43523b, which set 10 below that); past 1000 their tick is
	// 0 ms and the server never leaves its frame, so the range stops there.
	if ( Com_GameIsSTVEF() ) {
		Cvar_CheckRange( sv_fps, "1", "1000", CV_INTEGER );
	} else {
		Cvar_CheckRange( sv_fps, "10", "125", CV_INTEGER );
	}
	Cvar_SetDescription( sv_fps, "Set the max frames per second the server sends the client." );
	sv_audioPVS = Cvar_Get( "sv_audioPVS", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_audioPVS, "0", "2", CV_INTEGER );
	Cvar_SetDescription( sv_audioPVS, "Compatibility-preserving opt-in for sending nearby occluded sound emitters outside normal visual PVS.\n 0 = disabled, 1 = sound-only emitters, 2 = sound events plus all loopSound and speaker entities." );
	sv_audioPVSRange = Cvar_Get( "sv_audioPVSRange", "1024", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_audioPVSRange, "0", "4096", CV_INTEGER );
	Cvar_SetDescription( sv_audioPVSRange, "Maximum distance for sv_audioPVS sound emitter expansion." );
	sv_audioPVSMaxEntities = Cvar_Get( "sv_audioPVSMaxEntities", "16", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( sv_audioPVSMaxEntities, "0", "64", CV_INTEGER );
	Cvar_SetDescription( sv_audioPVSMaxEntities, "Maximum number of extra sound emitters sv_audioPVS may add to a client snapshot." );
	sv_timeout = Cvar_Get( "sv_timeout", "200", CVAR_TEMP );
	Cvar_CheckRange( sv_timeout, "4", nullptr, CV_INTEGER );
	Cvar_SetDescription( sv_timeout, "Seconds without any message before automatic client disconnect." );
	sv_zombietime = Cvar_Get( "sv_zombietime", "2", CVAR_TEMP );
	Cvar_CheckRange( sv_zombietime, "1", nullptr, CV_INTEGER );
	Cvar_SetDescription( sv_zombietime, "Seconds to sink messages after disconnect." );
	Cvar_Get ("nextmap", "", CVAR_TEMP );
	if ( Com_GameIsSTVEFSP() ) {
		// Single player's game spawns the player at the target a level
		// transition names; the engine registers it empty beside nextmap
		// (stvoy.exe SV_Init 0x425d3c).
		Cvar_Get( "spawntarget", "", 0 );
	}

	sv_allowDownload = Cvar_Get ("sv_allowDownload", "1", CVAR_SERVERINFO);
	Cvar_SetDescription( sv_allowDownload, "Toggle the ability for clients to download files maps etc. from server." );
	Cvar_Get ("sv_dlURL", "", CVAR_SERVERINFO | CVAR_ARCHIVE);
	if ( Com_GameIsSTVEFMP() ) {
		SV_HolomatchInfoKeys();
	}
	if ( Com_GameIsSTVEFSP() ) {
		SV_STVEFSPInfoKeys();
	}
	if ( Com_GameIsRitual() ) {
		SV_RitualInfoKeys();
	}

	// moved to Com_Init()
	//sv_master[0] = Cvar_Get( "sv_master1", MASTER_SERVER_NAME, CVAR_INIT | CVAR_ARCHIVE_ND );
	//sv_master[1] = Cvar_Get( "sv_master2", "master.ioquake3.org", CVAR_INIT | CVAR_ARCHIVE_ND );
	//sv_master[2] = Cvar_Get( "sv_master3", "master.maverickservers.com", CVAR_INIT | CVAR_ARCHIVE_ND );

	// Populate each profile's confirmed-live master servers across sv_master1..5.
	// Retail engines archived empty sv_master2..5 (and dead GameSpy on Elite
	// Force's sv_master2) into retail configs that run before SV_Init. Upgrade
	// empty or confirmed-retired inherited config values to the live defaults,
	// then replay any explicit command-line +set override so +set sv_masterN ""
	// or a custom startup host always wins.
	for ( int index : SV_Indices( MAX_MASTER_SERVERS ) ) {
		const char *masterDefault = Com_GameMasterServer( index );
		const char *value = masterDefault ? masterDefault : "";
		sv_master[ index ] = Cvar_Get( va( "sv_master%d", index + 1 ), value, CVAR_ARCHIVE_ND );
		const char *current = sv_master[ index ]->string;
		if ( value[0] && ( !current[0] || Com_GameMasterServerIsRetired( current ) ) ) {
			Cvar_Set( sv_master[ index ]->name, value );
			Com_StartupVariable( sv_master[ index ]->name );
		} else if ( !value[0] && Com_GameMasterServerIsRetired( current ) ) {
			Cvar_Set( sv_master[ index ]->name, "" );
			Com_StartupVariable( sv_master[ index ]->name );
		}
	}
	sv_masterAdvertise = Cvar_Get( "sv_master", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( sv_masterAdvertise, "0", "1", CV_INTEGER );
	Cvar_SetDescription( sv_masterAdvertise,
		"Enable publication to configured legacy master servers." );

	sv_reconnectlimit = Cvar_Get( "sv_reconnectlimit", "3", 0 );
	Cvar_CheckRange( sv_reconnectlimit, "0", "12", CV_INTEGER );
	Cvar_SetDescription( sv_reconnectlimit, "Number of seconds a disconnected client should wait before next reconnect." );
	if ( quakeLive ) {
		sv_showloss = Cvar_Get( "sv_showloss", "0", 0 );
		Cvar_SetDescription( sv_showloss,
			"Retained retail server packet-loss diagnostic toggle." );
		(void)Cvar_Get( "sv_setSteamAccount", "",
			CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_PRIVATE );
	} else {
		sv_showloss = nullptr;
	}

	if ( Com_GameIsRTCWMP() ) {
		// Original MP sends this in its challenge reply; a set value asks each
		// client to stop drawing players it cannot see (sv_init.c, sv_client.c).
		(void)Cvar_Get( "sv_onlyVisibleClients", "0", 0 );
	}
	if ( Com_GameIsRTCWMP() || Com_GameIsWolfET() || Com_GameIsJK2MP() ) {
		// Their engines register it as serverinfo and publish it in the info
		// reply (WolfMP.exe 1.4 0x4398cf, etded.exe 2.60b 0x42c6cd, jk2mp.exe
		// 1.02a 0x44deb1); nothing in this engine reads it.
		(void)Cvar_Get( "sv_allowAnonymous", "0", CVAR_SERVERINFO );
	}
	if ( SV_ProfileHasPingLimits() ) {
		sv_minPing = Cvar_Get( "sv_minPing", "0", CVAR_ARCHIVE | CVAR_SERVERINFO );
		Cvar_SetDescription( sv_minPing, "Refuse internet clients whose challenge round trip is shorter, in msec (0 is off)." );
		sv_maxPing = Cvar_Get( "sv_maxPing", "0", CVAR_ARCHIVE | CVAR_SERVERINFO );
		Cvar_SetDescription( sv_maxPing, "Refuse internet clients whose challenge round trip is longer, in msec (0 is off)." );
	} else {
		sv_minPing = sv_maxPing = nullptr;
	}

	sv_wwwDownload = Cvar_Get( "sv_wwwDownload", "0", CVAR_ARCHIVE );
	sv_wwwBaseURL = Cvar_Get( "sv_wwwBaseURL", "", CVAR_ARCHIVE );
	sv_wwwDlDisconnected = Cvar_Get( "sv_wwwDlDisconnected", "0", CVAR_ARCHIVE );
	sv_wwwFallbackURL = Cvar_Get( "sv_wwwFallbackURL", "", CVAR_ARCHIVE );
	sv_tempbanmessage = Cvar_Get( "sv_tempbanmessage",
		"You have been kicked and are temporarily banned from joining this server.", 0 );
	sv_padPackets = Cvar_Get( "sv_padPackets", "0", CVAR_DEVELOPER );
	Cvar_SetDescription( sv_padPackets, "Adds padding bytes to network packets for rate debugging." );
	sv_killserver = Cvar_Get( "sv_killserver", "0", 0 );
	Cvar_SetDescription( sv_killserver, "Internal flag to manage server state." );
	sv_mapChecksum = Cvar_Get( "sv_mapChecksum", "", CVAR_ROM );
	Cvar_SetDescription( sv_mapChecksum, "Allows check for client server map to match." );
	sv_lanForceRate = Cvar_Get( "sv_lanForceRate", "1", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( sv_lanForceRate, "Forces LAN clients to the maximum rate instead of accepting client setting." );
	sv_autoRecordDemos = Cvar_Get( "sv_autoRecordDemos", "0", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( sv_autoRecordDemos, "Automatically records a server-side demo for each human client.\n 1 = record per map, 2 = record per map but skip devmap, 3 = record per match, 4 = record per match but skip devmap." );

#ifdef USE_BANS
	sv_banFile = Cvar_Get("sv_banFile", "serverbans.dat", CVAR_ARCHIVE);
	Cvar_SetDescription( sv_banFile, "Name of the file that is used for storing the server bans." );
#endif

	sv_levelTimeReset = Cvar_Get( "sv_levelTimeReset", "0", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( sv_levelTimeReset, "Whether or not to reset leveltime after new map loads." );

	sv_filter = Cvar_Get( "sv_filter", "filter.txt", CVAR_ARCHIVE );
	Cvar_SetDescription( sv_filter, "Cvar that point on filter file, if it is "" then filtering will be disabled." );

	// initialize bot cvars so they are listed and can be set before loading the botlib
	SV_BotInitCvars();

	// init the botlib here because we need the pre-compiler in the UI
	SV_BotInitBotLib();

#ifdef USE_BANS
	// Load saved bans
	Cbuf_AddText("rehashbans\n");
#endif

	// track group cvar changes
	Cvar_SetGroup( sv_lanForceRate, CVG_SERVER );
	Cvar_SetGroup( sv_minRate, CVG_SERVER );
	Cvar_SetGroup( sv_maxRate, CVG_SERVER );
	Cvar_SetGroup( sv_fps, CVG_SERVER );
	if ( quakeLive ) {
		Cvar_SetGroup( sv_enableRankings, CVG_SERVER );
		Cvar_SetGroup( sv_rankingsActive, CVG_SERVER );
	}
	Cvar_SetGroup( sv_audioPVS, CVG_SERVER );
	Cvar_SetGroup( sv_audioPVSRange, CVG_SERVER );
	Cvar_SetGroup( sv_audioPVSMaxEntities, CVG_SERVER );
	Cvar_SetGroup( sv_autoRecordDemos, CVG_SERVER );

	// force initial check
	SV_TrackCvarChanges();

	Zmq_RegisterCvarsAndInitRcon();
	SV_InitChallenger();
}


/*
==================
SV_FinalMessage

Used by SV_Shutdown to send a final message to all
connected clients before the server goes down.  The messages are sent immediately,
not just stuck on the outgoing message list, because the server is going
to totally exit after returning from this function.
==================
*/
static void SV_FinalMessage( const char *message ) {
	int			j;

	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestFinalMessage( message );
		NET_FlushPacketQueue( 99999 );
		return;
	}
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetFinalMessage( message );
		NET_FlushPacketQueue( 99999 );
		return;
	}

	// Elite Force's engines print the message as it is, each of their
	// messages ending its own line, and send no reason with the command:
	// Holomatch's client shows the text after the word (stvoyHM.exe 0x4341b7,
	// 0x4341c3; stvoy.exe 0x425dc6, 0x425dd5).
	const std::size_t messageLength = strlen( message );
	const char *const lineEnd = ( messageLength && message[messageLength - 1] == '\n' ) ? "" : "\n";

	// send it twice, ignoring rate
	for ( j = 0 ; j < 2 ; j++ ) {
		for ( client_t &client : SV_Clients() ) {
			if (client.state >= CS_CONNECTED ) {
				// don't send a disconnect to a local client
				if ( client.netchan.remoteAddress.type != NA_LOOPBACK ) {
					if ( Com_GameIsSTVEF() ) {
						SV_SendServerCommand( &client, "print \"%s%s\"", message, lineEnd );
						SV_SendServerCommand( &client, "%s", Com_GameIsSTVEFMP() ? "disconnect server shut down" : "disconnect" );
					} else if ( client.netchan.wireProfile == NETCHAN_WIRE_QL_RETAIL ) {
						// Retail's final message is the print and then a bare
						// disconnect (quakelive_steam.exe 0x4e3f15); with a
						// reason the retail client words its notice differently.
						SV_SendServerCommand( &client, "print \"%s\"", message );
						SV_SendServerCommand( &client, "disconnect" );
					} else {
						SV_SendServerCommand( &client, "print \"%s\n\"\n", message );
						SV_SendServerCommand( &client, "disconnect \"%s\"", message );
					}
				}
				// force a snapshot to be sent
				client.lastSnapshotTime = svs.time - 9999; // generate a snapshot immediately
				client.state = CS_ZOMBIE; // skip delta generation
				SV_SendClientSnapshot( &client );
			}
		}
	}

	NET_FlushPacketQueue( 99999 );
}


/*
================
SV_Shutdown

Called when each game quits,
before Sys_Quit or Sys_Error
================
*/
void SV_Shutdown( const char *finalmsg ) {
	if ( !com_sv_running || !com_sv_running->integer ) {
		return;
	}

	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );

	Com_Printf( "----- Server Shutdown (%s) -----\n", finalmsg );

#ifdef USE_IPV6
	NET_LeaveMulticast6();
#endif

	if ( svs.clients && !com_errorEntered ) {
		SV_FinalMessage( finalmsg );
	}

#if defined(__linux__) && defined(DEDICATED)
	fnql::extensions::Shutdown();
#endif
	SV_RemoveOperatorCommands();
	SV_ClearPendingAdminCommands();
	SV_MasterShutdown();
	SV_MOHAAGameSpyStop();
	if ( Com_GameIsQuakeLive() ) {
		SV_FlushAllSteamStats();
	}
	SV_ShutdownGameProgs();
	if ( Com_GameIsQuakeLive() ) {
		Zmq_ShutdownStatsPublisher();
	}
	SV_InitChallenger();

	// Free the clients BEFORE SV_ClearServer(): it memsets sv, and SV_Clients()
	// is bounded by sv.maxclients, so clearing first made this loop run zero
	// times and leaked every client's download buffers, queued netchan
	// fragments, demo handles and Steam auth sessions on each shutdown.
	if ( svs.clients ) {
		for ( client_t &client : SV_Clients() ) {
			SV_FreeClient( &client );
		}
	}
	// End each ticket and close its P2P session while the GameServer is still live.
	if ( Com_GameIsQuakeLive() ) {
		SV_SteamGameServerStop();
	}
	// Q3Test's client channels go with their slots, as the IHV Test's do.
	if ( Com_GameIsQ3Test() ) {
		SV_Q3TestClearSessions();
	}
	if ( Com_GameIsQuake3IHV() ) {
		SV_IHVNetClearSessions();
	}

	// free current level
	SV_ClearServer();

	SV_FreeIP4DB();

	// free server static data
	if ( svs.clients ) {
		SV_ZFree( svs.clients );
	}
	// Retail restores factory-backed cvars after GAME_SHUTDOWN, level clearing,
	// and client destruction, but before the server-static state is zeroed.
	if ( Com_GameIsQuakeLive() ) {
		SV_FactoryShutdown();
	}
	// Keep shutdown safe on the small Win32 game thread stack.  An aggregate
	// assignment here creates a temporary larger than 512 KiB in debug builds.
	std::memset( &svs, 0, sizeof( svs ) );
	sv.time = 0;

	Cvar_Set( "sv_running", "0" );
	if ( Com_GameIsRTCWSP() ) {
		Cvar_Set("savegame_loading", "0");
		Cvar_Set("savegame_filename", "");
	}
	SV_ResetServerCvarRuntime();
	if ( !Com_GameIsQuakeLive() ) {
		Cvar_Set( "sv_playingDemo", "0" );
	}

#ifndef DEDICATED
	Cvar_Set( "ui_singlePlayerActive", "0" );
#endif

	Com_Printf( "---------------------------\n" );

#ifndef DEDICATED
	// disconnect any local clients
	if ( sv_killserver->integer != 2 )
		CL_Disconnect( qfalse );
#endif

	// clean some server cvars
	Cvar_Set( "sv_referencedPaks", "" );
	Cvar_Set( "sv_referencedPakNames", "" );
	if ( Com_GameIsQuakeLive() ) {
		Cvar_Set( "sv_referencedSteamworks", "" );
	}
	Cvar_Set( "sv_mapChecksum", "" );
	Cvar_Set( "sv_serverid", "0" );

	Sys_SetStatus( "Server is not running" );
}
