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
 * name:		be_ea.c
 *
 * desc:		elementary actions
 *
 * $Archive: /MissionPack/code/botlib/be_ea.c $
 *
 *****************************************************************************/

#include "../qcommon/q_shared.h"
#include "l_memory.h"
#include "l_script.h"
#include "l_precomp.h"
#include "l_struct.h"
#include "botlib.h"
#include "be_interface.h"
#include "be_ea.h"
#include "../qcommon/game_profile.h"
#include <cstring>

static constexpr int MAX_USERMOVE = 400;
[[maybe_unused]] static constexpr int MAX_COMMANDARGUMENTS = 10;

static bot_input_t *botinputs;
static unsigned actionExtras[MAX_GAME_CLIENTS];

bool EA_ClientInputAvailable(int client) {
	return botinputs && client >= 0 && client < botlibglobals.maxclients;
}

unsigned EA_ExtraInputFlags(int client) {
	return EA_ClientInputAvailable(client) ? actionExtras[client] : 0;
}

void EA_RestoreInput(int client, const bot_input_t *input, unsigned extraFlags) {
	if (!EA_ClientInputAvailable(client)) return;
	if (input) {
		botinputs[client] = *input;
		actionExtras[client] = extraFlags;
	} else {
		EA_ResetInput(client);
	}
}

//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Say( int client, const char *str )
{
	botimport.BotClientCommand( client, va( "say %s", str ) );
} //end of the function EA_Say
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_SayTeam( int client, const char *str )
{
	botimport.BotClientCommand( client, va( "say_team %s", str ) );
} //end of the function EA_SayTeam
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Tell( int client, int clientto, const char *str )
{
	botimport.BotClientCommand( client, va( "tell %d, %s", clientto, str ) );
} //end of the function EA_SayTeam
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_UseItem( int client, const char *it )
{
	botimport.BotClientCommand( client, va( "use %s", it ) );
} //end of the function EA_UseItem
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_DropItem( int client, const char *it )
{
	botimport.BotClientCommand( client, va( "drop %s", it ) );
} //end of the function EA_DropItem
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_UseInv( int client, const char *inv )
{
	botimport.BotClientCommand( client, va( "invuse %s", inv ) );
} //end of the function EA_UseInv
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_DropInv( int client, const char *inv )
{
	botimport.BotClientCommand( client, va( "invdrop %s", inv ) );
} //end of the function EA_DropInv
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Gesture(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_GESTURE;
} //end of the function EA_Gesture
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Command( int client, const char *command )
{
	botimport.BotClientCommand( client, command );
} //end of the function EA_Command
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_SelectWeapon(int client, int weapon)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->weapon = weapon;
} //end of the function EA_SelectWeapon
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Attack(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_ATTACK;
} //end of the function EA_Attack
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Talk(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_TALK;
} //end of the function EA_Talk
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Use(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_USE;
} //end of the function EA_Use
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Respawn(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_RESPAWN;
} //end of the function EA_Respawn
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
// RTCW and Elite Force Holomatch keep Quake III 1.17's action contract: moving
// up is a jump, moving down a crouch, and the previous-jump marker is the
// MOVELEFT bit. Their game modules read those bits back.
void EA_Jump(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	if (bi->actionflags & ((Com_GameIsRTCW() || Com_GameIsSTVEFMP()) ? ACTION_MOVELEFT : ACTION_JUMPEDLASTFRAME))
	{
		bi->actionflags &= ~ACTION_JUMP;
	} //end if
	else
	{
		bi->actionflags |= ACTION_JUMP;
	} //end if
} //end of the function EA_Jump
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_DelayedJump(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	if (bi->actionflags & ((Com_GameIsRTCW() || Com_GameIsSTVEFMP()) ? ACTION_MOVELEFT : ACTION_JUMPEDLASTFRAME))
	{
		bi->actionflags &= ~ACTION_DELAYEDJUMP;
	} //end if
	else
	{
		bi->actionflags |= ACTION_DELAYEDJUMP;
	} //end if
} //end of the function EA_DelayedJump
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Crouch(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_CROUCH;
} //end of the function EA_Crouch
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Walk(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_WALK;
} //end of the function EA_Walk
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Action(int client, int action)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= action;
} //end of function EA_Action
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveUp(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= (Com_GameIsRTCW() || Com_GameIsSTVEFMP()) ? ACTION_JUMP : ACTION_MOVEUP;
} //end of the function EA_MoveUp
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveDown(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= (Com_GameIsRTCW() || Com_GameIsSTVEFMP()) ? ACTION_CROUCH : ACTION_MOVEDOWN;
} //end of the function EA_MoveDown
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveForward(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEFORWARD;
} //end of the function EA_MoveForward
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveBack(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEBACK;
} //end of the function EA_MoveBack
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveLeft(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVELEFT;
} //end of the function EA_MoveLeft
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveRight(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVERIGHT;
} //end of the function EA_MoveRight
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Move(int client, vec3_t dir, float speed)
{
	if (!dir || !EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	VectorCopy(dir, bi->dir);
	//cap speed
	if (speed > MAX_USERMOVE) speed = MAX_USERMOVE;
	else if (speed < -MAX_USERMOVE) speed = -MAX_USERMOVE;
	bi->speed = speed;
} //end of the function EA_Move
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_View(int client, vec3_t viewangles)
{
	if (!viewangles || !EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];

	VectorCopy(viewangles, bi->viewangles);
} //end of the function EA_View
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_EndRegular(int client, float thinktime)
{
} //end of the function EA_EndRegular
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_GetInput(int client, float thinktime, bot_input_t *input)
{
	if (!input) return;
	if (!EA_ClientInputAvailable(client))
	{
		*input = {};
		return;
	}
	bot_input_t *bi = &botinputs[client];
	bi->thinktime = thinktime;
	*input = *bi;
} //end of the function EA_GetInput
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_ResetInput(int client)
{
	if (!EA_ClientInputAvailable(client)) return;
	bot_input_t *bi = &botinputs[client];
	int jumped;

	bi->thinktime = 0;
	VectorClear(bi->dir);
	bi->speed = 0;
	jumped = bi->actionflags & ACTION_JUMP;
	bi->actionflags = 0;
	if ((Com_GameIsRTCW() || Com_GameIsSTVEFMP())) {
		// The 1.17 previous-jump marker aliases MOVELEFT (external bit 128).
		// Keep that observable rule for RTCW and Holomatch; Quake III 1.32
		// has a separate bit.
		if (jumped) bi->actionflags |= ACTION_MOVELEFT;
		actionExtras[client] = 0;
	} else if (jumped) bi->actionflags |= ACTION_JUMPEDLASTFRAME;
} //end of the function EA_ResetInput
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
int EA_Setup(void)
{
	if ( !BotLibClientCapacity() || botlibglobals.maxclients < 1
		|| botlibglobals.maxclients > MAX_GAME_CLIENTS ) return BLERR_LIBRARYNOTSETUP;
	//initialize the bot inputs
	botinputs = botlib::ClearedHunkAlloc<bot_input_t>(botlibglobals.maxclients);
	std::memset(actionExtras, 0, sizeof(actionExtras));
	return BLERR_NOERROR;
} //end of the function EA_Setup
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Shutdown(void)
{
	if (botinputs) FreeMemory(botinputs);
	botinputs = nullptr;
	std::memset(actionExtras, 0, sizeof(actionExtras));
} //end of the function EA_Shutdown
