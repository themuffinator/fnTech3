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
// cl_parse.cpp -- parse a message received from the server

extern "C" {
#include "client.h"
#include "../qcommon/jobs.h"
}

#include "client_cpp.h"
#include "client_wolfet_state.hpp"
#include "cl_mohaa.h"
#include "snapshot_history.hpp"
#include "../compat/wolfet_module_abi.h"
#include "../qcommon/netchan_safety.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>

using fnql::CloseFile;
using fnql::FileWrite;
using fnql::ToQboolean;

static constexpr std::array svc_strings = {
	"svc_bad",
	"svc_nop",
	"svc_gamestate",
	"svc_configstring",
	"svc_baseline",
	"svc_serverCommand",
	"svc_download",
	"svc_snapshot",
	"svc_EOF",
	"svc_voipSpeex", // ioq3 extension
	"svc_voipOpus",  // ioq3 extension
};

static void CL_ValidateReliableAcknowledge( int acknowledge ) {
	std::uint32_t pending = 0;
	if ( !fnql::net::PendingCounterCount( clc.reliableSequence,
		acknowledge, pending ) ) {
		if ( clc.demoplaying ) {
			clc.reliableSequence = acknowledge;
		} else {
			Com_Error( ERR_DROP, "%s: incorrect reliable sequence acknowledge number", __func__ );
		}
	} else if ( pending > CL_ReliableCommandLimit() ) {
		if ( !clc.demoplaying ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: dropping %u commands from server\n", pending );
		}
		acknowledge = clc.reliableSequence;
	}
	// Error cleanup may queue a disconnect. Keep its reliable window valid
	// until the incoming acknowledgement has passed validation.
	clc.reliableAcknowledge = acknowledge;
}

static void SHOWNET( msg_t *msg, const char *s ) {
	if ( cl_shownet->integer >= 2) {
		Com_Printf ("%3i:%s\n", msg->readcount-1, s);
	}
}

static bool CL_IsLegacyDemoMessage( void ) {
	return clc.demoplaying && clc.demoLegacyFormat;
}


static int CL_LegacyDemoProtocol( void ) {
	return clc.demoLegacyProtocol ? clc.demoLegacyProtocol : 43;
}

static void CL_AlignLegacyDemoMessage( msg_t *msg ) {
	if ( ( msg->bit & 7 ) == 0 ) {
		return;
	}

	msg->bit = ( msg->bit + 7 ) & ~7;
	msg->readcount = msg->bit >> 3;
}

enum {
	LEGACY_DM3_MAX_CLIENTS = 128,
	LEGACY_DM3_ET_EVENTS = 12,
	LEGACY_CS_GAME_VERSION = 12,
	LEGACY_CS_LEVEL_START_TIME = 13,
	LEGACY_CS_INTERMISSION = 14,
	LEGACY_CS_FLAGSTATUS = 15,
	LEGACY_PERS_SCORE = 0,
	LEGACY_PERS_HITS = 1,
	LEGACY_PERS_RANK = 2,
	LEGACY_PERS_TEAM = 3,
	LEGACY_PERS_SPAWN_COUNT = 4,
	LEGACY_PERS_REWARD_COUNT = 5,
	LEGACY_PERS_REWARD = 6,
	LEGACY_PERS_ATTACKER = 7,
	LEGACY_PERS_KILLED = 8,
	LEGACY_PERS_IMPRESSIVE_COUNT = 9,
	LEGACY_PERS_EXCELLENT_COUNT = 10,
	LEGACY_PERS_GAUNTLET_FRAG_COUNT = 11,
	LEGACY_REWARD_DENIED = 3
};

static int CL_TranslateLegacyConfigstringIndex( int index ) {
	const int legacyLocationBase = CS_PLAYERS + LEGACY_DM3_MAX_CLIENTS;

	if ( !CL_IsLegacyDemoMessage() || CL_LegacyDemoProtocol() >= 46 ) {
		return index;
	}

	switch ( index ) {
		case LEGACY_CS_GAME_VERSION:
			return CS_GAME_VERSION;
		case LEGACY_CS_LEVEL_START_TIME:
			return CS_LEVEL_START_TIME;
		case LEGACY_CS_INTERMISSION:
			return CS_INTERMISSION;
		case LEGACY_CS_FLAGSTATUS:
			return CS_FLAGSTATUS;
		default:
			break;
	}

	if ( index >= CS_PLAYERS + MAX_CLIENTS && index < legacyLocationBase ) {
		// DM3 demos reserve 128 player configstring slots; the baseq3 VM only has room for 64.
		return -1;
	}

	if ( index >= legacyLocationBase && index < legacyLocationBase + MAX_LOCATIONS ) {
		return CS_LOCATIONS + ( index - legacyLocationBase );
	}

	return index;
}

static int CL_TranslateLegacyEventNumber43( int event ) {
	static constexpr std::array legacyEventMap43 = {
		EV_NONE,
		EV_FOOTSTEP,
		EV_FOOTSTEP_METAL,
		EV_FOOTSPLASH,
		EV_FOOTWADE,
		EV_SWIM,
		EV_STEP_4,
		EV_STEP_8,
		EV_STEP_12,
		EV_STEP_16,
		EV_FALL_SHORT,
		EV_FALL_MEDIUM,
		EV_FALL_FAR,
		EV_JUMP_PAD,
		EV_JUMP,
		EV_WATER_TOUCH,
		EV_WATER_LEAVE,
		EV_WATER_UNDER,
		EV_WATER_CLEAR,
		EV_ITEM_PICKUP,
		EV_GLOBAL_ITEM_PICKUP,
		EV_NOAMMO,
		EV_CHANGE_WEAPON,
		EV_FIRE_WEAPON,
		EV_USE_ITEM0,
		EV_USE_ITEM1,
		EV_USE_ITEM2,
		EV_USE_ITEM3,
		EV_USE_ITEM4,
		EV_USE_ITEM5,
		EV_USE_ITEM6,
		EV_USE_ITEM7,
		EV_USE_ITEM8,
		EV_USE_ITEM9,
		EV_USE_ITEM10,
		EV_USE_ITEM11,
		EV_USE_ITEM12,
		EV_USE_ITEM13,
		EV_USE_ITEM14,
		EV_USE_ITEM15,
		EV_ITEM_RESPAWN,
		EV_ITEM_POP,
		EV_PLAYER_TELEPORT_IN,
		EV_PLAYER_TELEPORT_OUT,
		EV_GRENADE_BOUNCE,
		EV_GENERAL_SOUND,
		EV_GLOBAL_SOUND,
		EV_BULLET_HIT_FLESH,
		EV_BULLET_HIT_WALL,
		EV_MISSILE_HIT,
		EV_MISSILE_MISS,
		EV_RAILTRAIL,
		EV_SHOTGUN,
		EV_BULLET,
		EV_PAIN,
		EV_DEATH1,
		EV_DEATH2,
		EV_DEATH3,
		EV_OBITUARY,
		EV_POWERUP_QUAD,
		EV_POWERUP_BATTLESUIT,
		EV_POWERUP_REGEN,
		EV_GIB_PLAYER,
		EV_DEBUG_LINE,
		EV_TAUNT
	};

	if ( event < 0 || static_cast<std::size_t>( event ) >= legacyEventMap43.size() ) {
		return event;
	}

	return legacyEventMap43[event];
}

static int CL_TranslateLegacyEvent( int event ) {
	const int eventBits = event & EV_EVENT_BITS;
	int eventNum = event & ~EV_EVENT_BITS;

	if ( CL_LegacyDemoProtocol() < 46 ) {
		eventNum = CL_TranslateLegacyEventNumber43( eventNum );
	}

	return eventBits | eventNum;
}

static void CL_CanonicalizeLegacyEntityState( entityState_t *state ) {
	if ( !CL_IsLegacyDemoMessage() || CL_LegacyDemoProtocol() >= 46 ) {
		return;
	}

	state->event = CL_TranslateLegacyEvent( state->event );

	/*
	Protocol 43 event entities are encoded relative to the pre-ET_TEAM
	entity enum, so every freestanding event type sits one slot lower than
	the modern baseq3 VM expects.
	*/
	if ( state->eType >= LEGACY_DM3_ET_EVENTS ) {
		const int eventNum = CL_TranslateLegacyEventNumber43( state->eType - LEGACY_DM3_ET_EVENTS );
		state->eType = ET_EVENTS + eventNum;
	}
}

static void CL_CanonicalizeLegacyPlayerstate( const playerState_t *raw, const playerState_t *oldRaw, const playerState_t *oldCanonical, playerState_t *canonical ) {
	int i;

	*canonical = *raw;

	if ( !CL_IsLegacyDemoMessage() || CL_LegacyDemoProtocol() >= 46 ) {
		return;
	}

	canonical->externalEvent = CL_TranslateLegacyEvent( canonical->externalEvent );
	for ( i = 0; i < MAX_PS_EVENTS; i++ ) {
		canonical->events[i] = CL_TranslateLegacyEvent( canonical->events[i] );
	}

	std::fill_n( canonical->persistant, MAX_PERSISTANT, 0 );
	canonical->persistant[PERS_SCORE] = raw->persistant[LEGACY_PERS_SCORE];
	canonical->persistant[PERS_HITS] = raw->persistant[LEGACY_PERS_HITS];
	canonical->persistant[PERS_RANK] = raw->persistant[LEGACY_PERS_RANK];
	canonical->persistant[PERS_TEAM] = raw->persistant[LEGACY_PERS_TEAM];
	canonical->persistant[PERS_SPAWN_COUNT] = raw->persistant[LEGACY_PERS_SPAWN_COUNT];
	canonical->persistant[PERS_ATTACKER] = raw->persistant[LEGACY_PERS_ATTACKER];
	canonical->persistant[PERS_KILLED] = raw->persistant[LEGACY_PERS_KILLED];
	canonical->persistant[PERS_IMPRESSIVE_COUNT] = raw->persistant[LEGACY_PERS_IMPRESSIVE_COUNT];
	canonical->persistant[PERS_EXCELLENT_COUNT] = raw->persistant[LEGACY_PERS_EXCELLENT_COUNT];
	canonical->persistant[PERS_GAUNTLET_FRAG_COUNT] = raw->persistant[LEGACY_PERS_GAUNTLET_FRAG_COUNT];

	if ( oldCanonical ) {
		canonical->persistant[PERS_PLAYEREVENTS] = oldCanonical->persistant[PERS_PLAYEREVENTS];
	}

	if ( oldRaw && raw->persistant[LEGACY_PERS_REWARD_COUNT] != oldRaw->persistant[LEGACY_PERS_REWARD_COUNT] &&
		raw->persistant[LEGACY_PERS_REWARD] == LEGACY_REWARD_DENIED ) {
		canonical->persistant[PERS_PLAYEREVENTS] ^= PLAYEREVENT_DENIEDREWARD;
	}
}

static bool CL_AppendTranslatedToken( char *rewritten, int rewrittenSize, const char *token ) {
	size_t currentLen;
	size_t tokenLen;

	currentLen = strlen( rewritten );
	tokenLen = strlen( token );
	if ( currentLen + ( currentLen ? 1 : 0 ) + tokenLen + 1 > static_cast<size_t>( rewrittenSize ) ) {
		return false;
	}

	if ( currentLen ) {
		rewritten[currentLen++] = ' ';
		rewritten[currentLen] = '\0';
	}

	std::copy_n( token, tokenLen + 1, rewritten + currentLen );
	return true;
}

static bool CL_TranslateLegacyScoresCommand( const char *command, char *rewritten, int rewrittenSize ) {
	static constexpr std::array legacyScorePadding = { "0", "0", "0", "0", "0", "0", "0", "0" };
	int argc;
	int i;
	int numScores;

	// Protocol 43 demos send only the original six score columns per player.
	Cmd_TokenizeString( command );
	argc = Cmd_Argc();
	if ( argc < 4 || Q_stricmp( Cmd_Argv( 0 ), "scores" ) ) {
		Q_strncpyz( rewritten, command, rewrittenSize );
		return true;
	}

	numScores = std::atoi( Cmd_Argv( 1 ) );
	if ( numScores < 0 || argc != ( numScores * 6 + 4 ) ) {
		Q_strncpyz( rewritten, command, rewrittenSize );
		return true;
	}

	rewritten[0] = '\0';
	for ( i = 0; i < 4; i++ ) {
		if ( !CL_AppendTranslatedToken( rewritten, rewrittenSize, Cmd_Argv( i ) ) ) {
			Q_strncpyz( rewritten, command, rewrittenSize );
			return true;
		}
	}

	for ( i = 0; i < numScores; i++ ) {
		int scoreArg;

		for ( scoreArg = 0; scoreArg < 6; scoreArg++ ) {
			if ( !CL_AppendTranslatedToken( rewritten, rewrittenSize, Cmd_Argv( i * 6 + 4 + scoreArg ) ) ) {
				Q_strncpyz( rewritten, command, rewrittenSize );
				return true;
			}
		}

		for ( const char *padding : legacyScorePadding ) {
			if ( !CL_AppendTranslatedToken( rewritten, rewrittenSize, padding ) ) {
				Q_strncpyz( rewritten, command, rewrittenSize );
				return true;
			}
		}
	}

	return true;
}

static bool CL_TranslateLegacyConfigstringCommand( const char *command, char *rewritten, int rewrittenSize ) {
	const char *numberStart;
	char *numberEnd;
	int mappedIndex;
	long rawIndex;
	size_t prefixLen;

	if ( !CL_IsLegacyDemoMessage() || CL_LegacyDemoProtocol() >= 46 ) {
		Q_strncpyz( rewritten, command, rewrittenSize );
		return true;
	}

	if ( !strncmp( command, "cs ", 3 ) ) {
		prefixLen = 3;
	} else if ( !strncmp( command, "bcs0 ", 5 ) ) {
		prefixLen = 5;
	} else if ( !strncmp( command, "scores ", 7 ) ) {
		return CL_TranslateLegacyScoresCommand( command, rewritten, rewrittenSize );
	} else {
		Q_strncpyz( rewritten, command, rewrittenSize );
		return true;
	}

	numberStart = command + prefixLen;
	rawIndex = strtol( numberStart, &numberEnd, 10 );
	if ( numberEnd == numberStart || ( *numberEnd != '\0' && *numberEnd != ' ' ) ) {
		Q_strncpyz( rewritten, command, rewrittenSize );
		return true;
	}

	mappedIndex = CL_TranslateLegacyConfigstringIndex( static_cast<int>( rawIndex ) );
	if ( mappedIndex < 0 ) {
		rewritten[0] = '\0';
		return false;
	}

	Com_sprintf( rewritten, rewrittenSize, "%.*s%d%s", static_cast<int>( prefixLen ), command, mappedIndex, numberEnd );
	return true;
}

static void CL_ReadDeltaEntity( msg_t *msg, const entityState_t *from, entityState_t *to, int number ) {
	if ( CL_IsLegacyDemoMessage() ) {
		MSG_ReadDeltaEntityLegacy( msg, from, to, number, CL_LegacyDemoProtocol() );
		CL_CanonicalizeLegacyEntityState( to );
	} else if ( !MSG_ReadDeltaEntityForWireProfile( msg, from, to, number,
		CL_ActiveWireProfile() ) ) {
		Com_Error( ERR_DROP,
			"CL_ReadDeltaEntity: invalid or truncated entity delta" );
	}
}

static void CL_ReadDeltaPlayerstate( msg_t *msg, const playerState_t *from, playerState_t *to ) {
	if ( CL_IsLegacyDemoMessage() ) {
		MSG_ReadDeltaPlayerstateLegacy( msg, from, to, CL_LegacyDemoProtocol() );
	} else if ( !MSG_ReadDeltaPlayerstateForWireProfile( msg, from, to,
		CL_ActiveWireProfile() ) ) {
		Com_Error( ERR_DROP,
			"CL_ReadDeltaPlayerstate: invalid or truncated player-state delta" );
	}
}


/*
=========================================================================

MESSAGE PARSING

=========================================================================
*/

/*
==================
CL_DeltaEntity

Parses deltas from the given base and adds the resulting entity
to the current frame
==================
*/
/*
==================
RTCW MP only-visible-clients

A server with sv_onlyVisibleClients set asks its clients, in the challenge
reply, to stop drawing players they cannot see. Original RTCW MP (and iortcw)
decide in the client parser: seven solid-only lines from the eye to points on
the player, and a player unseen for more than 600 ms gets EF_NODRAW. Both run
on the parsed state, so the result also becomes the next delta's base, and
the per-player times are never reset. ET uses the same rule and geometry.
Behaviour observed in RTCW-MP and Enemy-Territory src/client/cl_parse.c
(isEntVisible, CL_DeltaEntity); independently written.
==================
*/
static constexpr int RTCW_EF_NODRAW = 0x00000080;	// RTCW MP and ET bg_public.h
static std::array<int, MAX_CLIENTS> clRTCWLastVisible{};

static bool CL_RTCWPlayerVisible( const entityState_t *ent ) {
	vec3_t eye, target, toward, side, farSide, nearSide, up = { 0.0f, 0.0f, 1.0f };
	trace_t trace;

	VectorCopy( Com_GameIsWolfET() ? cl.cgameWolfETLerpOrigin : cl.cgameRTCWLerpOrigin, eye );
	eye[2] += ( cl.snap.ps.viewheight - 1 );
	if ( cl.snap.ps.rtcw.leanf != 0 ) {
		vec3_t angles, leanRight;
		VectorCopy( cl.snap.ps.viewangles, angles );
		angles[ROLL] += cl.snap.ps.rtcw.leanf / 2.0f;
		AngleVectors( angles, nullptr, leanRight, nullptr );
		VectorMA( eye, cl.snap.ps.rtcw.leanf, leanRight, eye );
	}

	// The original moves one end point up and back down between lines, so the
	// later points inherit that exact float arithmetic; keep the same order.
	vec3_t end;
	VectorCopy( ent->pos.trBase, end );
	VectorSubtract( end, eye, toward );
	VectorNormalizeFast( toward );
	CrossProduct( toward, up, side );
	VectorNormalizeFast( side );
	VectorScale( side, 10, nearSide );
	VectorScale( side, 18, farSide );

	const bool low = ent->rtcw.animMovetype != 0;
	const float eyeHeight = low ? 16.0f : 40.0f;
	const auto clear = [&]( const vec3_t point ) {
		CM_BoxTrace( &trace, eye, point, nullptr, nullptr, 0, CONTENTS_SOLID, qfalse );
		return trace.fraction == 1.0f;
	};

	end[2] += eyeHeight;					// eye to eye
	if ( clear( end ) ) return true;
	end[2] += 16;							// eye to top of head
	if ( clear( end ) ) return true;
	end[2] -= 16;
	end[2] -= eyeHeight;					// eye to origin
	if ( clear( end ) ) return true;
	VectorAdd( end, farSide, target );		// right knee
	target[2] += 8;
	if ( clear( target ) ) return true;
	VectorAdd( end, nearSide, target );		// right shoulder
	target[2] += low ? 28 : 52;
	if ( clear( target ) ) return true;
	VectorScale( farSide, -1, farSide );
	VectorScale( nearSide, -1, nearSide );
	VectorAdd( end, nearSide, target );		// left knee
	target[2] += 2;
	if ( clear( target ) ) return true;
	VectorAdd( end, farSide, target );		// left shoulder
	target[2] += low ? 16 : 36;
	return clear( target );
}

static void CL_RTCWApplyOnlyVisibleClients( entityState_t *state, int serverTime ) {
	if ( !clc.rtcwOnlyVisibleClients || ( !Com_GameIsRTCWMP() && !Com_GameIsWolfET() ) ||
		state->number < 0 || state->number >= Com_GameProfile()->maxClients ||
		state->number >= static_cast<int>( clRTCWLastVisible.size() ) ) {
		return;
	}
	if ( CL_RTCWPlayerVisible( state ) ) {
		clRTCWLastVisible[state->number] = serverTime;
		state->eFlags &= ~RTCW_EF_NODRAW;
	} else if ( clRTCWLastVisible[state->number] < serverTime - 600 ) {
		state->eFlags |= RTCW_EF_NODRAW;
	}
}

static void CL_DeltaEntity( msg_t *msg, clSnapshot_t *frame, int newnum, const entityState_t *old, qboolean unchanged) {
	entityState_t	*state;

	// save the parsed entity state into the big circular buffer so
	// it can be used as the source for a later delta
	state = &cl.parseEntities[cl.parseEntitiesNum & (MAX_PARSE_ENTITIES-1)];

	if ( unchanged ) {
		*state = *old;
	} else {
		CL_ReadDeltaEntity( msg, old, state, newnum );
	}

	if ( state->number == (MAX_GENTITIES-1) ) {
		return;		// entity was delta removed
	}
	CL_RTCWApplyOnlyVisibleClients( state, frame->serverTime );
	cl.parseEntitiesNum = fnql::net::NextCounter( cl.parseEntitiesNum );
	frame->numEntities++;
}


/*
==================
CL_ParsePacketEntities
==================
*/
static void CL_ParsePacketEntities( msg_t *msg, const clSnapshot_t *oldframe, clSnapshot_t *newframe ) {
	const entityState_t	*oldstate;
	int	newnum;
	int	oldindex, oldnum;
	int	previousNumber = -1;

	newframe->parseEntitiesNum = cl.parseEntitiesNum;
	newframe->numEntities = 0;

	// delta from the entities present in oldframe
	oldindex = 0;
	oldstate = nullptr;
	if ( !oldframe ) {
		oldnum = MAX_GENTITIES+1;
	} else {
		if ( oldindex >= oldframe->numEntities ) {
			oldnum = MAX_GENTITIES+1;
		} else {
			oldstate = &cl.parseEntities[
				fnql::snapshot::EntityIndex( oldframe->parseEntitiesNum, oldindex, MAX_PARSE_ENTITIES - 1 )];
			oldnum = oldstate->number;
		}
	}

	while ( 1 ) {
		// read the entity index number
		newnum = MSG_ReadEntitynum( msg );

		if ( newnum < 0 ) {
			Com_Error( ERR_DROP, "CL_ParsePacketEntities: end of message" );
		}

		if ( newnum == (MAX_GENTITIES-1) ) {
			break;
		}
		if ( !fnql::snapshot::EntityFollows( previousNumber, newnum, MAX_GENTITIES - 1 ) ) {
			Com_Error( ERR_DROP, "CL_ParsePacketEntities: out-of-order entity %i after %i",
				newnum, previousNumber );
			return;
		}
		previousNumber = newnum;

		while ( oldnum < newnum ) {
			// one or more entities from the old packet are unchanged
			if ( cl_shownet->integer == 3 ) {
				Com_Printf ("%3i:  unchanged: %i\n", msg->readcount, oldnum);
			}
			CL_DeltaEntity( msg, newframe, oldnum, oldstate, qtrue );

			oldindex++;

			if ( oldindex >= oldframe->numEntities ) {
				oldnum = MAX_GENTITIES+1;
			} else {
				oldstate = &cl.parseEntities[
					fnql::snapshot::EntityIndex( oldframe->parseEntitiesNum, oldindex, MAX_PARSE_ENTITIES - 1 )];
				oldnum = oldstate->number;
			}
		}
		if (oldnum == newnum) {
			// delta from previous state
			if ( cl_shownet->integer == 3 ) {
				Com_Printf ("%3i:  delta: %i\n", msg->readcount, newnum);
			}
			CL_DeltaEntity( msg, newframe, newnum, oldstate, qfalse );

			oldindex++;

			if ( oldindex >= oldframe->numEntities ) {
				oldnum = MAX_GENTITIES+1;
			} else {
				oldstate = &cl.parseEntities[
					fnql::snapshot::EntityIndex( oldframe->parseEntitiesNum, oldindex, MAX_PARSE_ENTITIES - 1 )];
				oldnum = oldstate->number;
			}
			continue;
		}

		if ( oldnum > newnum ) {
			// delta from baseline
			if ( cl_shownet->integer == 3 ) {
				Com_Printf ("%3i:  baseline: %i\n", msg->readcount, newnum);
			}
			CL_DeltaEntity( msg, newframe, newnum, &cl.entityBaselines[newnum], qfalse );
			continue;
		}

	}

	// any remaining entities in the old frame are copied over
	while ( oldnum != MAX_GENTITIES+1 ) {
		// one or more entities from the old packet are unchanged
		if ( cl_shownet->integer == 3 ) {
			Com_Printf ("%3i:  unchanged: %i\n", msg->readcount, oldnum);
		}
		CL_DeltaEntity( msg, newframe, oldnum, oldstate, qtrue );

		oldindex++;

		if ( oldindex >= oldframe->numEntities ) {
			oldnum = MAX_GENTITIES+1;
		} else {
			oldstate = &cl.parseEntities[
				fnql::snapshot::EntityIndex( oldframe->parseEntitiesNum, oldindex, MAX_PARSE_ENTITIES - 1 )];
			oldnum = oldstate->number;
		}
	}
}


/*
================
CL_ReportViewAngleAnchor

cl_debugViewAngles diagnostic.

ps.delta_angles is the offset the game adds to a command's angles to produce the
view, and the game only re-anchors it when it spawns a player, teleports one, or
holds one against the pitch limit. One line per change is therefore enough to
attribute a bad spawn view without a running trace.

The command the game last executed is identified by ps.commandTime. Recovering
that command from our own ring and comparing it with the pitch implied by the
snapshot exposes duplicate timestamps separately from commands damaged before
they reached game code. The latter is especially important for keyed usercmd
codec failures: the local ring remains internally consistent while the server
executes a completely different angle.
================
*/
static void CL_ReportViewAngleAnchor( const clSnapshot_t *newSnap ) {
	int i;
	int localPitch = 0;
	int localAge = -1;
	int matchingTimes = 0;
	int oldestMatchingAge = -1;
	int latestPitch;
	int impliedPitch;
	int pitchError = 0;

	for ( i = 0; i < 3; i++ ) {
		if ( cl.snap.ps.delta_angles[i] != newSnap->ps.delta_angles[i] ) {
			break;
		}
	}
	if ( i == 3 ) {
		return;
	}

	for ( i = 0; i < CMD_BACKUP; i++ ) {
		const int commandNumber = fnql::net::CounterSubtract(
			cl.cmdNumber, static_cast<std::uint32_t>( i ) );
		const usercmd_t *cmd = &cl.cmds[ commandNumber & CMD_MASK ];
		if ( cmd->serverTime == newSnap->ps.commandTime ) {
			if ( localAge < 0 ) {
				localPitch = cmd->angles[PITCH];
				localAge = i;
			}
			++matchingTimes;
			oldestMatchingAge = i;
		}
	}

	latestPitch = cl.cmds[ cl.cmdNumber & CMD_MASK ].angles[PITCH];
	const int snapshotPitch = ANGLE2SHORT( newSnap->ps.viewangles[PITCH] );
	impliedPitch = static_cast<unsigned short>(
		snapshotPitch - newSnap->ps.delta_angles[PITCH] );
	if ( localAge >= 0 ) {
		pitchError = static_cast<short>( localPitch - impliedPitch );
	}

	Com_Printf( "viewangles: snap %i t %i cmd_t %i delta_pitch %i->%i "
		"ps_pitch %.1f implied_cmd %i local_cmd %i age %i matches %i "
		"oldest_age %i error %i latest %i%s\n",
		newSnap->messageNum, newSnap->serverTime,
		newSnap->ps.commandTime,
		cl.snap.ps.delta_angles[PITCH], newSnap->ps.delta_angles[PITCH],
		newSnap->ps.viewangles[PITCH], impliedPitch, localPitch, localAge,
		matchingTimes, oldestMatchingAge, pitchError, latestPitch,
		( localAge >= 0 && ( pitchError < -2 || pitchError > 2 ) )
			? " DESYNC" : "" );
}


/*
================
CL_ParseSnapshot

If the snapshot is parsed properly, it will be copied to
cl.snap and saved in cl.snapshots[].  If the snapshot is invalid
for any reason, no changes to the state will be made at all.
================
*/
/*
================
CL_ParseAliceSounds

The sound block American McGee's Alice sends after its packet entities,
read as retail alice.exe reads it at 0x00446e90: a presence bit, a count in
six bits that may not pass 32, and each sound as a stop or a start. A start
carries its origin only when it has one and its volume and minimum distance
only when they are not the default, which reads back as -1.
================
*/
static void CL_ParseAliceSounds( msg_t *msg, clSnapshot_t *snap ) {
	if ( !MSG_ReadAliceSounds( msg, snap->aliceSounds, &snap->aliceNumSounds ) ) {
		Com_Error( ERR_DROP, "CL_ParseSnapshot: an illegible Alice sound block" );
	}
}

static void CL_ParseSnapshot( msg_t *msg ) {
	const clSnapshot_t *old;
	clSnapshot_t	newSnap{};
	int			deltaNum;
	int			i, n, packetNum;

	// read in the new snapshot to a temporary buffer
	// we will only copy to cl.snap if it is valid
	// we will have read any new server commands in this
	// message before we got to svc_snapshot
	newSnap.serverCommandNum = clc.serverCommandSequence;

	if ( CL_LegacyFraming() ) {
		CL_ValidateReliableAcknowledge( MSG_ReadLong( msg ) );
	}

	if ( CL_IsLegacyDemoMessage() && CL_LegacyDemoProtocol() < 46 ) {
		newSnap.cmdNum = MSG_ReadLong( msg );
	}

	newSnap.serverTime = MSG_ReadLong( msg );

	// Ritual's servers follow the time with the milliseconds they have run
	// past their last frame, clamped to a byte (fakk2.exe 1.02
	// SV_WriteSnapshotToClient 0x00447b13). Both retail clients read it next
	// (fakk2.exe 0x0042385e, alice.exe 0x0042dc6e) and keep it with the
	// snapshot, but CL_SetCGameTime takes only the flags and the time, so it
	// is consumed here and not used.
	if ( CL_ActiveWireProfile() == NETCHAN_WIRE_ALICE ) {
		(void)MSG_ReadByte( msg );
	}

	// if we were just unpaused, we can only *now* really let the
	// change come into effect or the client hangs.
	cl_paused->modified = qfalse;

	newSnap.messageNum = clc.serverMessageSequence;

	deltaNum = MSG_ReadByte( msg );
	if ( !deltaNum ) {
		newSnap.deltaNum = -1;
	} else {
		newSnap.deltaNum = fnql::net::RetreatSequence(
			newSnap.messageNum, static_cast<std::uint32_t>( deltaNum ) );
	}
	if ( Com_GameIsSTVEFSP() ) {
		newSnap.cmdNum = MSG_ReadLong( msg );
		if ( msg->readcount > msg->cursize ) {
			Com_Error( ERR_DROP, "CL_ParseSnapshot: truncated SP command acknowledgement" );
			return;
		}
	}
	newSnap.snapFlags = MSG_ReadByte( msg );

	// If the frame is delta compressed from data that we
	// no longer have available, we must suck up the rest of
	// the frame, but not use it, then ask for a non-compressed
	// message
	if ( deltaNum == 0 ) {
		newSnap.valid = qtrue;		// uncompressed frame
		old = nullptr;
		clc.demowaiting = qfalse;	// we can start recording now
	} else {
		old = &cl.snapshots[newSnap.deltaNum & PACKET_MASK];
		if ( !old->valid ) {
			// should never happen
			Com_Printf ("Delta from invalid frame (not supposed to happen!).\n");
		} else if ( old->messageNum != newSnap.deltaNum ) {
			// The frame that the server did the delta from
			// is too old, so we can't reconstruct it properly.
			Com_Printf ("Delta frame too old.\n");
		} else if ( fnql::net::CounterDistance( cl.parseEntitiesNum, old->parseEntitiesNum ) > MAX_PARSE_ENTITIES - MAX_SNAPSHOT_ENTITIES ) {
			Com_Printf ("Delta parseEntitiesNum too old.\n");
		} else {
			newSnap.valid = qtrue;	// valid delta parse
		}
	}

	// read areamask
	newSnap.areabytes = MSG_ReadByte( msg );

	if ( newSnap.areabytes < 0 || newSnap.areabytes > static_cast<int>( sizeof(newSnap.areamask) ) )
	{
		Com_Error( ERR_DROP,"CL_ParseSnapshot: Invalid size %d for areamask", newSnap.areabytes );
		return;
	}

	MSG_ReadData( msg, &newSnap.areamask, newSnap.areabytes );

	// read playerinfo
	SHOWNET( msg, "playerstate" );
	if ( CL_IsLegacyDemoMessage() ) {
		if ( old ) {
			CL_ReadDeltaPlayerstate( msg, &old->psRaw, &newSnap.psRaw );
			CL_CanonicalizeLegacyPlayerstate( &newSnap.psRaw, &old->psRaw, &old->ps, &newSnap.ps );
		} else {
			CL_ReadDeltaPlayerstate( msg, nullptr, &newSnap.psRaw );
			CL_CanonicalizeLegacyPlayerstate( &newSnap.psRaw, nullptr, nullptr, &newSnap.ps );
		}
	} else {
		if ( old ) {
			CL_ReadDeltaPlayerstate( msg, &old->ps, &newSnap.ps );
		} else {
			CL_ReadDeltaPlayerstate( msg, nullptr, &newSnap.ps );
		}
		newSnap.psRaw = newSnap.ps;
	}
	if ( CL_ActiveWireProfile() == NETCHAN_WIRE_JKA_MP && newSnap.ps.raven.m_iVehicleNum ) {
		const playerState_t *vehicleBase = old && old->ps.raven.m_iVehicleNum
			? &old->jkaVehiclePs : nullptr;
		MSG_ReadDeltaJKAVehiclePlayerstate( msg, vehicleBase, &newSnap.jkaVehiclePs );
	}
	// read packet entities
	SHOWNET( msg, "packet entities" );
	CL_ParsePacketEntities( msg, old, &newSnap );

	if ( CL_ActiveWireProfile() == NETCHAN_WIRE_ALICE ) {
		SHOWNET( msg, "sounds" );
		CL_ParseAliceSounds( msg, &newSnap );
	}

	// if not valid, dump the entire thing now that it has
	// been properly read
	if ( !newSnap.valid ) {
		return;
	}

	// clear the valid flags of any snapshots between the last
	// received and this one, so if there was a dropped packet
	// it won't look like something valid to delta from next
	// time we wrap around in the buffer
	const std::uint32_t messageGap = fnql::net::SequenceDistance(
		newSnap.messageNum, cl.snap.messageNum );
	n = static_cast<int>( std::min<std::uint32_t>(
		messageGap > 0 ? messageGap - 1u : 0u, PACKET_BACKUP - 1u ) );
	const int firstMissing = fnql::net::RetreatSequence(
		newSnap.messageNum, static_cast<std::uint32_t>( n ) );
	for ( i = 0; i < n; i++ ) {
		const int missing = fnql::net::AdvanceSequence( firstMissing,
			static_cast<std::uint32_t>( i ) );
		cl.snapshots[ missing & PACKET_MASK ].valid = qfalse;
	}

	// Report before cl.snap is replaced: the previous anchor is the comparison.
	if ( cl_debugViewAngles->integer && cl.snap.valid ) {
		CL_ReportViewAngleAnchor( &newSnap );
	}

	// copy to the current good spot
	cl.snap = newSnap;
	cl.snap.ping = 999;
	// calculate ping time
	for ( i = 0 ; i < PACKET_BACKUP ; i++ ) {
		packetNum = fnql::net::RetreatSequence(
			clc.netchan.outgoingSequence, static_cast<std::uint32_t>( i + 1 ) ) & PACKET_MASK;
		if ( cl.snap.ps.commandTime - cl.outPackets[packetNum].p_serverTime >= 0 ) {
			cl.snap.ping = cls.realtime - cl.outPackets[ packetNum ].p_realtime;
			break;
		}
	}
	// save the frame off in the backup array for later delta comparisons
	cl.snapshots[cl.snap.messageNum & PACKET_MASK] = cl.snap;

	if (cl_shownet->integer == 3) {
		Com_Printf( "   snapshot:%i  delta:%i  ping:%i\n", cl.snap.messageNum,
		cl.snap.deltaNum, cl.snap.ping );
	}

	cl.newSnapshots = qtrue;

	// Holomatch's gamestate names no client; its cgame reads this instead.
	if ( CL_LegacyFraming() ) {
		clc.clientNum = cl.snap.ps.clientNum;
	}

	clc.eventMask |= EM_SNAPSHOT;
}


//=====================================================================

int cl_connectedToPureServer;
int cl_connectedToCheatServer;

/*
==================
CL_SystemInfoChanged

The systeminfo configstring has been changed, so parse
new information out of it.  This will happen at every
gamestate, and possibly during gameplay.
==================
*/
void CL_SystemInfoChanged( qboolean onlyGame ) {
	const char		*systemInfo;
	const char		*s, *t;
	std::array<char, BIG_INFO_KEY> key;
	std::array<char, BIG_INFO_VALUE> value;

	systemInfo = cl.gameState.stringData + cl.gameState.stringOffsets[ CS_SYSTEMINFO ];
	// NOTE TTimo:
	// when the serverId changes, any further messages we send to the server will use this new serverId
	// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=475
	// in some cases, outdated cp commands might get sent with this news serverId
	cl.serverId = std::atoi( Info_ValueForKey( systemInfo, "sv_serverid" ) );

	// don't set any vars when playing a demo
	if ( clc.demoplaying ) {
#ifdef FNTECH3_QL_LINUX_CLIENT
		VM_SetQLClientPaks( qfalse, "" );
#endif
		return;
	}

	s = Info_ValueForKey( systemInfo, "sv_pure" );
	cl_connectedToPureServer = std::atoi( s );
#ifdef FNTECH3_QL_LINUX_CLIENT
	if ( Com_GameIsQuakeLive() ) {
		VM_SetQLClientPaks( cl_connectedToPureServer ? qtrue : qfalse,
			Info_ValueForKey( systemInfo, "sv_fnqlClientPaks" ) );
	}
#endif

	// parse/update fs_game in first place
	s = Info_ValueForKey( systemInfo, "fs_game" );

	if ( FS_InvalidGameDir( s ) ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Server sent invalid fs_game value %s\n", s );
	} else {
		Cvar_Set( "fs_game", s );
	}

	// if game folder should not be set and it is set at the client side
	if ( *s == '\0' && *Cvar_VariableString( "fs_game" ) != '\0' ) {
		Cvar_Set( "fs_game", "" );
	}

	if ( onlyGame && Cvar_Flags( "fs_game" ) & CVAR_MODIFIED ) {
		// game directory change is needed
		// return early to avoid systeminfo-cvar pollution in current fs_game
		return;
	}

	if ( CL_GameSwitch() ) {
		// we just restored fs_game from saved systeminfo
		// reset modified flag to avoid unwanted side-effecfs
		Cvar_SetModified( "fs_game", qfalse );
	}

	if ( Com_GameIsRitual() ) {
		// Ritual's servers publish `cheats` and no sv_cheats, and their
		// clients take the cheat state from it (alice.exe 0x0042dee8..
		// 0x0042df04, fakk2.exe 1.02 0x00423ad8..0x00423af4); it drives this
		// engine's switch, as Q3Test's does (CL_Q3TestSystemInfoChanged).
		s = Info_ValueForKey( systemInfo, "cheats" );
		Cvar_Set( "sv_cheats", std::atoi( s ) ? "1" : "0" );
	} else {
		s = Info_ValueForKey( systemInfo, "sv_cheats" );
	}
	cl_connectedToCheatServer = std::atoi( s );
	if ( !cl_connectedToCheatServer ) {
		Cvar_SetCheatState();
	}

	// Ritual's engines take a pure server's pak list even from their own
	// local server: CL_SystemInfoChanged applies sv_paks whenever no demo
	// plays (alice.exe 0x0042df09..0x0042df19).
	if ( com_sv_running->integer && Com_GameIsRitual() ) {
		FS_PureServerSetLoadedPaks( Info_ValueForKey( systemInfo, "sv_paks" ), "" );
		FS_PureServerSetReferencedPaks( "", "" );
	} else if ( com_sv_running->integer ) {
		// no filesystem restrictions for localhost
		FS_PureServerSetLoadedPaks( "", "" );
		FS_PureServerSetReferencedPaks( "", "" );
	} else {
		// check pure server string
		s = Info_ValueForKey( systemInfo, "sv_paks" );
		t = Info_ValueForKey( systemInfo, "sv_pakNames" );
		FS_PureServerSetLoadedPaks( s, t );

		s = Info_ValueForKey( systemInfo, "sv_referencedPaks" );
		t = Info_ValueForKey( systemInfo, "sv_referencedPakNames" );
		FS_PureServerSetReferencedPaks( s, t );
	}

	// scan through all the variables in the systeminfo and locally set cvars to match
	s = systemInfo;
	do {
		unsigned cvar_flags;

		s = Info_NextPair( s, key.data(), value.data() );
		if ( key[0] == '\0' ) {
			break;
		}

#ifdef FNTECH3_QL_LINUX_CLIENT
		if ( Com_GameIsQuakeLive() && !Q_stricmp( key.data(), "sv_fnqlClientPaks" ) ) {
			continue;
		}
#endif
		// we don't really need any of these server cvars to be set on client-side
		if ( !Q_stricmp( key.data(), "sv_pure" ) || !Q_stricmp( key.data(), "sv_serverid" ) || !Q_stricmp( key.data(), "sv_fps" ) ) {
			continue;
		}
		if ( !Q_stricmp( key.data(), "sv_paks" ) || !Q_stricmp( key.data(), "sv_pakNames" ) ) {
			continue;
		}
		if ( !Q_stricmp( key.data(), "sv_referencedPaks" ) || !Q_stricmp( key.data(), "sv_referencedPakNames" ) ) {
			continue;
		}

		if ( !Q_stricmp( key.data(), "fs_game" ) ) {
			continue; // already processed
		}

		if ( ( cvar_flags = Cvar_Flags( key.data() ) ) == CVAR_NONEXISTENT )
			Cvar_Get( key.data(), value.data(), CVAR_SERVER_CREATED | CVAR_ROM );
		else
		{
			// If this cvar may not be modified by a server discard the value.
			if ( !(cvar_flags & ( CVAR_SYSTEMINFO | CVAR_SERVER_CREATED | CVAR_USER_CREATED ) ) )
			{
#ifndef STANDALONE
				if ( Q_stricmp( key.data(), "g_synchronousClients" ) && Q_stricmp( key.data(), "pmove_fixed" ) && Q_stricmp( key.data(), "pmove_msec" ) )
#endif
				{
					Com_Printf( S_COLOR_YELLOW "WARNING: server is not allowed to set %s=%s\n", key.data(), value.data() );
					continue;
				}
			}

			Cvar_SetSafe( key.data(), value.data() );
		}
	}
	while ( *s != '\0' );
}


/*
==================
CL_GameSwitch
==================
*/
qboolean CL_GameSwitch( void )
{
	return ToQboolean( cls.gameSwitch && !com_errorEntered );
}


/*
==================
CL_ParseServerInfo
==================
*/
static void CL_ParseServerInfo( void )
{
	const char *serverInfo;
	size_t	len;

	serverInfo = cl.gameState.stringData
		+ cl.gameState.stringOffsets[ CS_SERVERINFO ];

	clc.sv_allowDownload = std::atoi(Info_ValueForKey(serverInfo,
		"sv_allowDownload"));
	Q_strncpyz(clc.sv_dlURL,
		Info_ValueForKey(serverInfo, "sv_dlURL"),
		sizeof(clc.sv_dlURL));

	/* remove ending slash in URLs */
	len = strlen( clc.sv_dlURL );
	if ( len > 0 &&  clc.sv_dlURL[len-1] == '/' )
		clc.sv_dlURL[len-1] = '\0';
}


/*
==================
CL_ParseGamestate
==================
*/
static void CL_JKAParseRMGTrailer( msg_t *msg ) {
	// Retail jamp.exe 0x421f10 reads an unsigned length after the checksum
	// feed. Zero returns immediately; nonzero starts its terrain payload.
	const int length = MSG_ReadShort( msg );
	if ( msg->readcount > msg->cursize ) {
		Com_Error( ERR_DROP, "Jedi Academy random terrain gamestate trailer is truncated" );
		return;
	}
	if ( length != 0 ) {
		Com_Error( ERR_DROP, "Jedi Academy random terrain gamestate payload is not served yet "
			"(length %i)", static_cast<int>( static_cast<unsigned short>( length ) ) );
	}
}


static void CL_ParseGamestate( msg_t *msg ) {
	int				i;
	entityState_t	*es;
	int				newnum;
	entityState_t	nullstate{};
	int				cmd;
	const char		*s;
	std::array<char, MAX_QPATH> oldGame;
	std::array<char, MAX_CVAR_VALUE_STRING> reconnectArgs;
	bool			gamedirModified;

	Con_Close();

	clc.connectPacketCount = 0;
	CL_STVEFSPConnectionText( "", qfalse );

	// A new gamestate ends any ET download redirect: a declined one is over,
	// and a transfer still running is for the list this replaces.
	if ( clc.wolfetWebDownload == 1 ) {
#ifdef USE_CLIENT_CURL
		CL_cURL_Cleanup();
#endif
		if ( clc.download != FS_INVALID_HANDLE ) {
			FS_FCloseFile( clc.download );
			clc.download = FS_INVALID_HANDLE;
		}
		FS_SV_HomeRemove( clc.downloadTempName );
	}
	if ( clc.wolfetWebDownload ) {
		*clc.downloadTempName = *clc.downloadName = '\0';
	}
	clc.wolfetWebDownload = 0;

	// clear old error message
	Cvar_Set( "com_errorMessage", "" );

	// wipe local client state
	CL_ClearState();

	// all configstring updates received before new gamestate must be discarded
	for ( i = 0; i < MAX_GAME_RELIABLE_COMMANDS; i++ ) {
		s = clc.serverCommands[ i ];
		if ( !strncmp( s, "cs ", 3 ) || !strncmp( s, "bcs0 ", 5 ) || !strncmp( s, "bcs1 ", 5 ) || !strncmp( s, "bcs2 ", 5 ) ) {
			clc.serverCommandsIgnore[ i ] = qtrue;
		}
	}

	// a gamestate always marks a server command sequence
	clc.serverCommandSequence = MSG_ReadLong( msg );

	// parse all the configstrings and baselines
	cl.gameState.dataCount = 1;	// leave a 0 at the beginning for uninitialized configstrings
	// Baselines are deltas from the profile's null entity, which is not zero
	// for Alice (alice.exe CL_ParseGamestate 0x0042e0ab).
	MSG_NullEntityStateForWireProfile( &nullstate, CL_ActiveWireProfile() );
	const bool stvef = CL_LegacyFraming() != qfalse;
	while ( 1 ) {
		cmd = MSG_ReadByte( msg );

		if ( CL_IsLegacyDemoMessage() && cmd == svc_bad ) {
			break;
		}

		// Elite Force ends the list with a zero byte, or with the end of a
		// demo's record (stvoyHM.exe CL_ParseGamestate 0x411320). Medal of
		// Honor's end byte is 11, past its three extra opcodes.
		if ( stvef ? cmd <= 0 : cmd == Netchan_ServerEOFOpcode( CL_ActiveWireProfile() ) ) {
			break;
		}

		if ( cmd == svc_configstring ) {
			int		len;
			int		rawIndex;

			rawIndex = MSG_ReadShort( msg );
			if ( rawIndex < 0 || rawIndex >= Com_GameConfigstringLimit() ) {
				Com_Error( ERR_DROP, "%s: configstring exceeds profile limit", __func__ );
			}

			s = MSG_ReadBigStringForWireProfile(
				msg, CL_ActiveWireProfile() );
			len = strlen( s );
			i = CL_TranslateLegacyConfigstringIndex( rawIndex );
			if ( i < 0 ) {
				continue;
			}

			if ( len + 1 + cl.gameState.dataCount > Com_GameStateCharLimit() ) {
				Com_Error( ERR_DROP, "%s: MAX_GAMESTATE_CHARS exceeded: %i", __func__,
					len + 1 + cl.gameState.dataCount );
			}

			// append it to the gameState string buffer
			cl.gameState.stringOffsets[ i ] = cl.gameState.dataCount;
			std::copy_n( s, len + 1, cl.gameState.stringData + cl.gameState.dataCount );
			cl.gameState.dataCount += len + 1;

			if ( CL_IsLegacyDemoMessage() && rawIndex == CS_SERVERINFO ) {
				const int protocol = std::atoi( Info_ValueForKey( s, "protocol" ) );
				if ( protocol != clc.demoLegacyProtocol ) {
					Com_Error( ERR_DROP, "Legacy Q3 demo changed protocol inside the stream" );
					return;
				}
			}
		} else if ( cmd == svc_baseline && CL_ActiveWireProfile() == NETCHAN_WIRE_MOHAA ) {
			// Medal of Honor's baselines are its own entity states.
			CL_MOHAAParseBaseline( msg );
		} else if ( cmd == svc_baseline ) {
			newnum = MSG_ReadEntitynum( msg );

			if ( newnum < 0 ) {
				Com_Error( ERR_DROP, "%s: end of message", __func__ );
			}

			if ( newnum >= MAX_GENTITIES ) {
				Com_Error( ERR_DROP, "%s: baseline number out of range: %i", __func__, newnum );
			}

			es = &cl.entityBaselines[ newnum ];
			CL_ReadDeltaEntity( msg, &nullstate, es, newnum );
			cl.baselineUsed[ newnum ] = 1;
		} else {
			Com_Error( ERR_DROP, "%s: bad command byte", __func__ );
		}
	}

	clc.eventMask |= EM_GAMESTATE;

	if ( stvef && CL_ActiveWireProfile() == NETCHAN_WIRE_ALICE ) {
		// Alice's gamestate ends at its zero byte (alice.exe 0x0042e0e2): no
		// client number and no checksum feed, so the filesystem keeps the feed
		// it has rather than restarting for one that never came.
		clc.clientNum = 0;
		clc.checksumFeed = FS_ChecksumFeed();
	} else if ( stvef ) {
		// No client number follows. A demo's gamestate also lacks the checksum
		// feed, which then reads as -1, as it does in retail.
		clc.clientNum = 0;
		clc.checksumFeed = MSG_ReadLong( msg );
	} else if ( !CL_IsLegacyDemoMessage() ) {
		clc.clientNum = MSG_ReadLong(msg);
		// read the checksum feed
		clc.checksumFeed = MSG_ReadLong( msg );
	}
	if ( CL_ActiveWireProfile() == NETCHAN_WIRE_JKA_MP ) {
		CL_JKAParseRMGTrailer( msg );
	}

	// save old gamedir
	Cvar_VariableStringBuffer( "fs_game", oldGame.data(), static_cast<int>( oldGame.size() ) );

	// parse useful values out of CS_SERVERINFO
	CL_ParseServerInfo();

	// parse serverId and other cvars
	CL_SystemInfoChanged( qtrue );

	// stop recording now so the demo won't have an unnecessary level load at the end.
	if ( cl_autoRecordDemo->integer && clc.demorecording ) {
		if ( !clc.demoplaying ) {
			CL_StopRecord_f();
		}
	}

	gamedirModified = ( Cvar_Flags( "fs_game" ) & CVAR_MODIFIED ) != 0;

	if ( !cl_oldGameSet && gamedirModified ) {
		cl_oldGameSet = qtrue;
		Q_strncpyz( cl_oldGame, oldGame.data(), sizeof( cl_oldGame ) );
	}

	// try to keep gamestate and connection state during game switch
	cls.gameSwitch = ToQboolean( gamedirModified );

	// preserve \cl_reconnectAgrs between online game directory changes
	// so after mod switch \reconnect will not restore old value from config but use new one
	if ( gamedirModified ) {
		Cvar_VariableStringBuffer( "cl_reconnectArgs", reconnectArgs.data(), static_cast<int>( reconnectArgs.size() ) );
	}

	// reinitialize the filesystem if the game directory has changed
	FS_ConditionalRestart( clc.checksumFeed, ToQboolean( gamedirModified ) );

	// restore \cl_reconnectAgrs
	if ( gamedirModified ) {
		Cvar_Set( "cl_reconnectArgs", reconnectArgs.data() );
	}

	cls.gameSwitch = qfalse;

	// This used to call CL_StartHunkUsers, but now we enter the download state before loading the cgame
	CL_InitDownloads();

	// make sure the game starts
	Cvar_Set( "cl_paused", "0" );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_CONNECTION );
}


/*
=====================
CL_ValidPakSignature

checks for valid ZIP or PAK signatures
returns qtrue for normal and empty archives
=====================
*/
qboolean CL_ValidPakSignature( const byte *data, int len )
{
	// maybe it is not 100% correct to check for file size here
	// because we may receive more data in future packets
	// but situation when server sends fragmented/shortened
	// archive header in first packet - looks pretty suspicious
	if ( len >= 22 && data[0] == 'P' && data[1] == 'K' ) {
		if ( data[2] == 0x3 && data[3] == 0x4 )
			return qtrue; // local file header

		if ( data[2] == 0x5 && data[3] == 0x6 )
			return qtrue; // EOCD
	}

	if ( len >= 12 && data[0] == 'P' && data[1] == 'A' && data[2] == 'C' && data[3] == 'K' ) {
		return qtrue;
	}

	return qfalse;
}

//=====================================================================

/*
=====================
CL_WolfETDownloadRedirect

Enemy Territory reserves download block -1 for a redirect: the URL to fetch
the file from, its size and flags (retail et.exe 2.60b CL_ParseDownload).
Flag bit zero lets the client leave while it fetches; this client stays,
which the server allows. Bit one marks a plain web page the server sends every
client to (sv_wwwFallbackURL) instead of the file. The server repeats the
redirect until it is answered, so a repeat is read and set aside.

A client that cannot fetch it acknowledges and declines it ("wwwdl fail"),
and the server then sends the gamestate again and the file in blocks.
=====================
*/
static void CL_WolfETDownloadRedirect( msg_t *msg ) {
	std::array<char, MAX_STRING_CHARS> url;
	Q_strncpyz( url.data(), MSG_ReadString( msg ), static_cast<int>( url.size() ) );
	const int size = MSG_ReadLong( msg );
	const int flags = MSG_ReadLong( msg );
	if ( msg->readcount > msg->cursize ) {
		Com_Error( ERR_DROP, "CL_ParseDownload: Truncated download redirect" );
		return;
	}
	if ( clc.wolfetWebDownload ) {
		return;
	}
	if ( flags & ( 1 << 1 ) ) {
		Com_Error( ERR_DROP, "This server asks for its files to be fetched from %s; "
			"download them there, then connect again.", url.data() );
		return;
	}

	Com_DPrintf( "Server redirected download: %s\n", url.data() );
	CL_AddReliableCommand( "wwwdl ack", qfalse );
#ifdef USE_CLIENT_CURL
	if ( size > 0 && url[0] && CL_cURL_Init() ) {
		// The transfer keeps its own copy of the name this request stored.
		std::array<char, sizeof( clc.downloadName )> name;
		Q_strncpyz( name.data(), clc.downloadName, static_cast<int>( name.size() ) );
		CL_WolfETBeginWebDownload( name.data(), url.data() );
		Cvar_SetIntegerValue( "cl_downloadSize", size );
		return;
	}
#else
	(void)size;
#endif
	Com_Printf( "Not fetching %s from %s; asking the server for it instead\n", clc.downloadName, url.data() );
	clc.wolfetWebDownload = 2;
	CL_AddReliableCommand( "wwwdl fail", qfalse );
}


/*
=====================
CL_ParseDownload

A download message has been received from the server
=====================
*/
static void CL_ParseDownload( msg_t *msg ) {
	int		size;
	std::array<byte, MAX_MSGLEN> data;
	uint16_t block;

	if (!*clc.downloadTempName) {
		Com_Printf("Server sending download, but no download was requested\n");
		CL_AddReliableCommand( "stopdl", qfalse );
		return;
	}

	if ( clc.recordfile != FS_INVALID_HANDLE ) {
		CL_StopRecord_f();
	}

	// read the data
	block = MSG_ReadShort ( msg );
	if ( msg->readcount > msg->cursize ) {
		Com_Error( ERR_DROP, "CL_ParseDownload: Truncated download block header" );
		return;
	}

	// ET reserves -1 for a redirect, which must not reach the block reader.
	if ( Com_GameIsWolfET() && block == 0xffff ) {
		CL_WolfETDownloadRedirect( msg );
		return;
	}

	if(!block && !clc.downloadBlock)
	{
		// block zero is special, contains file size
		clc.downloadSize = MSG_ReadLong ( msg );

		Cvar_SetIntegerValue( "cl_downloadSize", clc.downloadSize );

		if (clc.downloadSize < 0)
		{
			if ( CL_LegacyFraming() ) {
				// Elite Force sends an empty chunk instead of a reason, and its
				// client moves on to the next file (stvoyHM.exe 0x4114e0).
				MSG_ReadShort( msg );
				Com_Printf( "File not found.\n" );
				CL_NextDownload();
				return;
			}
			Com_Error( ERR_DROP, "%s", MSG_ReadStringForWireProfile(
				msg, CL_ActiveWireProfile() ) );
			return;
		}
	}

	size = MSG_ReadShort ( msg );
	if (size < 0 || size > static_cast<int>( data.size() ))
	{
		Com_Error(ERR_DROP, "CL_ParseDownload: Invalid size %d for download chunk", size);
		return;
	}

	// An empty chunk carries no data. Elite Force's aligned data would skip a
	// byte even for none, so it is not read at all, as every server writes it.
	if ( size > 0 ) {
		MSG_ReadData( msg, data.data(), size );
	}
	if ( msg->readcount > msg->cursize ) {
		// The outer parser checks overruns too late to protect the download
		// file and nextdl acknowledgement from a partial chunk.
		Com_Error( ERR_DROP, "CL_ParseDownload: Truncated download chunk" );
		return;
	}

	if((clc.downloadBlock & 0xFFFF) != block)
	{
		Com_DPrintf( "CL_ParseDownload: Expected block %d, got %d\n", (clc.downloadBlock & 0xFFFF), block);
		return;
	}

	// Enforce the advertised total before writing or acknowledging this block.
	// Subtraction avoids overflowing downloadCount on a malicious transfer.
	if ( clc.downloadCount < 0 || clc.downloadCount > clc.downloadSize ||
		size > clc.downloadSize - clc.downloadCount ||
		( size == 0 && clc.downloadCount != clc.downloadSize ) ) {
		Com_Error( ERR_DROP, "CL_ParseDownload: Download size mismatch" );
		return;
	}

	// open the file if not opened yet
	if ( clc.download == FS_INVALID_HANDLE )
	{
		if ( !CL_ValidPakSignature( data.data(), size ) )
		{
			Com_Printf( S_COLOR_YELLOW "Invalid pak signature for %s\n", clc.downloadName );
			CL_AddReliableCommand( "stopdl", qfalse );
			CL_NextDownload();
			return;
		}

		clc.download = FS_SV_FOpenFileWrite( clc.downloadTempName );

		if ( clc.download == FS_INVALID_HANDLE )
		{
			Com_Printf( "Could not create %s\n", clc.downloadTempName );
			CL_AddReliableCommand( "stopdl", qfalse );
			CL_NextDownload();
			return;
		}
	}

	if ( size && FileWrite( clc.download, data.data(), size ) != size ) {
		Com_Error( ERR_DROP, "CL_ParseDownload: Failed writing %s", clc.downloadTempName );
		return;
	}

	CL_AddReliableCommand( va("nextdl %d", clc.downloadBlock), qfalse );
	clc.downloadBlock++;

	clc.downloadCount += size;

	// So UI gets access to it
	Cvar_SetIntegerValue( "cl_downloadCount", clc.downloadCount );

	if ( size == 0 ) { // A zero length block means EOF
		if ( clc.download != FS_INVALID_HANDLE ) {
			CloseFile( clc.download );

			// rename the file
			FS_SV_Rename( clc.downloadTempName, clc.downloadName );
		}

		// send intentions now
		// We need this because without it, we would hold the last nextdl and then start
		// loading right away.  If we take a while to load, the server is happily trying
		// to send us that last block over and over.
		// Write it twice to help make sure we acknowledge the download
		CL_WritePacket( 1 );

		// get another file if needed
		CL_NextDownload();
	}
}


/*
=====================
CL_ParseCommandString

Command strings are just saved off until cgame asks for them
when it transitions a snapshot
=====================
*/
static void CL_ParseCommandString( msg_t *msg ) {
	const char *s;
	int		seq;
	int		index;
	int		wireHash;
	std::array<char, MAX_STRING_CHARS> safeCommand;
	std::array<char, MAX_STRING_CHARS> translated;
	bool	keepCommand;
	const char *storedCommand;

	seq = MSG_ReadLong( msg );
	s = MSG_ReadCommandStringForWireProfile( msg, CL_ActiveWireProfile() );
	if ( msg->readcount > msg->cursize ) {
		Com_Error( ERR_DROP, "CL_ParseCommandString: truncated server command" );
		return;
	}
	wireHash = MSG_HashKeyForWireProfile(
		CL_ActiveWireProfile(), s, 32 );
	storedCommand = s;
	if ( CL_ActiveWireProfile() == NETCHAN_WIRE_QL_RETAIL ) {
		std::size_t offset = 0;
		for ( ; s[offset] != '\0' && offset + 1 < safeCommand.size(); ++offset ) {
			safeCommand[offset] = s[offset] == '%' ? '.' : s[offset];
		}
		safeCommand[offset] = '\0';
		storedCommand = safeCommand.data();
	}
	keepCommand = CL_TranslateLegacyConfigstringCommand( storedCommand,
		translated.data(), static_cast<int>( translated.size() ) );
	if ( keepCommand ) {
		storedCommand = translated.data();
	}

	if ( cl_shownet->integer >= 3 )
		Com_Printf( " %3i(%3i) %s\n", seq, clc.serverCommandSequence, s );

	// see if we have already executed stored it off
	if ( !fnql::net::IsNewerCounter( seq, clc.serverCommandSequence ) ) {
		return;
	}
	clc.serverCommandSequence = seq;

	index = seq & (CL_ReliableCommandLimit()-1);
	clc.serverCommandHashes[ index ] = wireHash;
	if ( keepCommand ) {
		Q_strncpyz( clc.serverCommands[ index ], storedCommand, sizeof( clc.serverCommands[ index ] ) );
		clc.serverCommandsIgnore[ index ] = qfalse;
	} else {
		clc.serverCommands[ index ][0] = '\0';
		clc.serverCommandsIgnore[ index ] = qtrue;
	}

#ifdef USE_CURL
	if ( !clc.cURLUsed )
#endif
	// -EC- : we may stuck on downloading because of non-working cgvm
	// or in "awaiting snapshot..." state so handle "disconnect" here
	if ( ( !cgvm && cls.state == CA_CONNECTED && clc.download != FS_INVALID_HANDLE ) || ( cgvm && cls.state == CA_PRIMED ) ) {
		const char *text;
		Cmd_TokenizeString( storedCommand );
		if ( !Q_stricmp( Cmd_Argv(0), "disconnect" ) ) {
			text = ( Cmd_Argc() > 1 ) ? va( "Server disconnected: %s", Cmd_Argv( 1 ) ) : "Server disconnected.";
			Cvar_Set( "com_errorMessage", text );
			Com_Printf( "%s\n", text );
			if ( !CL_Disconnect( qtrue ) ) { // restart client if not done already
				CL_FlushMemory();
			}
			return;
		}
	}

	clc.eventMask |= EM_COMMAND;
}


/*
=====================
CL_ParseServerMessage
=====================
*/
/*
=====================
CL_WolfETParseBinaryMessage

ET's server may append an opaque payload after the end of its message, which
belongs to the cgame rather than to the engine. It is handed over unexamined.
=====================
*/
static void CL_WolfETParseBinaryMessage( msg_t *msg ) {
	using namespace fntech3::wolfet::client;
	if ( !Com_GameIsWolfET() || !cgvm ) return;

	MSG_Uncompressed( msg );

	const int size = msg->cursize - msg->readcount;
	if ( size <= 0 || size > MaxBinaryMessage ) return;
	// The payload is a raw pointer into the packet. Only a native module can be
	// handed one; a bytecode module would need it copied into its own memory,
	// which this engine does not do for ET.
	if ( !cgvm->dllExports ) return;
	VM_Call( cgvm, 3, FNTECH3_WOLFET_CG_MESSAGERECEIVED,
		reinterpret_cast<intptr_t>( &msg->data[msg->readcount] ), size, cl.snap.serverTime );
}

/* Raven sends its game directory before decoding mod-specific state tables.
 * The profile remains immutable; only its validated mod search path changes.
 * Retail jamp.exe service table 0x5707c8 identifies this as opcode eight. */
static void CL_JKAParseSetGame( msg_t *msg ) {
	char directory[MAX_QPATH]{};
	std::size_t length = 0;
	for ( ;; ) {
		const int value = MSG_ReadByte( msg );
		if ( value < 0 || msg->readcount > msg->cursize ) {
			Com_Error( ERR_DROP, "Truncated Jedi Academy game directory" );
		}
		if ( value == 0 ) break;
		if ( length + 1 >= sizeof( directory ) ) {
			Com_Error( ERR_DROP, "Jedi Academy game directory exceeds MAX_QPATH" );
		}
		directory[length++] = static_cast<char>( value );
	}
	if ( FS_InvalidGameDir( directory ) ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Server sent invalid fs_game value %s\n", directory );
		return;
	}
	const char *game = !Q_stricmp( directory, FS_GetBaseGameDir() ) ? "" : directory;
	if ( !Q_stricmp( game, Cvar_VariableString( "fs_game" ) ) ) return;
	Cvar_Set( "fs_game", game );
	CL_JKAStringCacheReset();
	FS_Restart( clc.checksumFeed );
}

void CL_ParseServerMessage( msg_t *msg ) {
	int cmd;

	if ( cl_shownet->integer == 1 ) {
		Com_Printf( "%i ",msg->cursize );
	} else if ( cl_shownet->integer >= 2 ) {
		Com_Printf( "------------------\n" );
	}

	clc.eventMask = 0;
	// Elite Force Holomatch frames its messages as raw bits with no leading
	// acknowledgement and no end marker; its snapshots carry the acknowledgement
	// (stvoyHM.exe CL_ParseServerMessage 0x4116d0, CL_ParseSnapshot 0x410f80).
	const bool stvef = CL_LegacyFraming() != qfalse;
	if ( CL_IsLegacyDemoMessage() ) {
		MSG_RawBitstream( msg );
	} else if ( stvef ) {
		MSG_STVEFBitstream( msg );
	} else {
		MSG_Bitstream( msg );
	}

	if ( !stvef && ( !CL_IsLegacyDemoMessage() || CL_LegacyDemoProtocol() >= 46 ) ) {
		CL_ValidateReliableAcknowledge( MSG_ReadLong( msg ) );
	}

	// parse the message
	while ( 1 ) {
		if ( msg->readcount > msg->cursize ) {
			Com_Error( ERR_DROP,"%s: read past end of server message", __func__ );
			break;
		}

		if ( CL_IsLegacyDemoMessage() && msg->readcount == msg->cursize ) {
			SHOWNET( msg, "END OF MESSAGE" );
			break;
		}

		cmd = MSG_ReadByte( msg );

		// An Elite Force message ends where its data ends.
		if ( stvef ? cmd == -1 : cmd == Netchan_ServerEOFOpcode( CL_ActiveWireProfile() ) ) {
			SHOWNET( msg, "END OF MESSAGE" );
			break;
		}

		/* Retail jk2mp.exe CL_ParseServerMessage 0x40edd7: opcode eight
		 * notifies cgame export 24 with no payload, then parses the next
		 * opcode. Its message ends at nine. */
		if ( CL_ActiveWireProfile() == NETCHAN_WIRE_JK2_MP && cmd == 8 ) {
			SHOWNET( msg, "svc_mapchange" );
			if ( cgvm ) VM_Call( cgvm, 0, 24 );
			continue;
		}

		if ( CL_ActiveWireProfile() == NETCHAN_WIRE_JKA_MP && ( cmd == 8 || cmd == 9 ) ) {
			if ( cmd == 8 ) {
				SHOWNET( msg, "svc_setgame" );
				CL_JKAParseSetGame( msg );
			} else {
				SHOWNET( msg, "svc_mapchange" );
				if ( cgvm ) VM_Call( cgvm, 0, CG_RAVEN_MAP_CHANGE );
			}
			continue;
		}

		// Medal of Honor sends its own snapshot, and three opcodes past it
		// where Quake III ends its message: a centre print, a located print
		// and a client-game message (cl_mohaa.cpp).
		if ( CL_ActiveWireProfile() == NETCHAN_WIRE_MOHAA && cmd >= svc_snapshot && cmd <= 10 ) {
			static const char *const names[] = { "svc_snapshot", "svc_centerprint", "svc_locprint",
				"svc_cgameMessage" };
			SHOWNET( msg, names[cmd - svc_snapshot] );
			switch ( cmd ) {
			case svc_snapshot:
				CL_MOHAAParseSnapshot( msg );
				break;
			case 8:
				CL_MOHAAParseCenterprint( msg );
				break;
			case 9:
				CL_MOHAAParseLocationprint( msg );
				break;
			default:
				CL_MOHAAParseCGameMessage( msg );
				break;
			}
			continue;
		}

		// American McGee's Alice adds two opcodes past the snapshot, a centre
		// print and a located print, which its client draws itself (retail
		// alice.exe parses them at 0x0042dbd0 and 0x0042dbf0).
		if ( stvef && CL_ActiveWireProfile() == NETCHAN_WIRE_ALICE
			&& ( cmd == 8 || cmd == 9 ) ) {
			int x = -1, y = -1;
			if ( cmd == 9 ) {
				x = MSG_ReadShort( msg );
				y = MSG_ReadShort( msg );
			}
			CL_AliceCenterPrint( MSG_ReadStringForWireProfile( msg, NETCHAN_WIRE_ALICE ), x, y,
				cmd == 9 ? qtrue : qfalse );
			continue;
		}

		if ( stvef && cmd > svc_snapshot ) {
			Com_Error( ERR_DROP, "%s: Illegible server message", __func__ );
			break;
		}

		if ( cl_shownet->integer >= 2 ) {
			if ( static_cast<std::size_t>( cmd ) >= svc_strings.size() ) {
				Com_Printf( "%3i:BAD CMD %i\n", msg->readcount-1, cmd );
			} else {
				SHOWNET( msg, svc_strings[cmd] );
			}
		}

		// other commands
		switch ( cmd ) {
		default:
			Com_Error( ERR_DROP,"%s: Illegible server message", __func__ );
			break;
		case svc_nop:
			break;
		case svc_serverCommand:
			CL_ParseCommandString( msg );
			break;
		case svc_gamestate:
			CL_ParseGamestate( msg );
			break;
		case svc_snapshot:
			CL_ParseSnapshot( msg );
			break;
		case svc_download:
			if ( clc.demofile != FS_INVALID_HANDLE )
				return;
			CL_ParseDownload( msg );
			break;
		case svc_voipSpeex: // ioq3 extension
			clc.dm68compat = qfalse;
#ifdef USE_VOIP
			CL_ParseVoip( msg, qtrue );
			break;
#else
			return;
#endif
		case svc_voipOpus: // ioq3 extension
			clc.dm68compat = qfalse;
#ifdef USE_VOIP
			CL_ParseVoip( msg, !clc.voipEnabled );
			break;
#else
			return;
#endif
		}

		if ( CL_IsLegacyDemoMessage() ) {
			CL_AlignLegacyDemoMessage( msg );
		}
	}

	CL_WolfETParseBinaryMessage( msg );
}
