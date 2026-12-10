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
// cl_input.cpp -- builds an intended movement command to send to the server

extern "C" {
#include "client.h"
}

#include "client_cpp.h"
#include "client_q3test.h"
#include "client_q3ihv.h"
#include "input_compat.hpp"
#include "client_jka_command_values.hpp"
#include "alice_input.hpp"
#include "../compat/ql_game_abi.h"
#include "../compat/rtcw_game_abi.h"
#include "../compat/stvef_game_abi.h"
#include "../compat/wolfet_game_abi.h"
#include "../qcommon/netchan_safety.hpp"
#include "cl_mohaa.h"

#include <array>
#include <cmath>

using fnql::ScopedFileHandle;

namespace {

constexpr std::size_t kInputButtonCount = 16;
constexpr std::size_t kJediButtonCount = 15;
constexpr int kJediButtonAny = 0x100;

struct InputCommandBinding {
	const char *name;
	xcommand_t handler;
	bool wolfensteinOnly = false;
	comGameId_t profile = COM_GAME_AUTO;
	// Alice registers a narrower set than Quake III (alice.exe CL_InitInput
	// 0x00428d60): no +attack and nothing past +button6.
	bool notAlice = false;
};

} // namespace

static unsigned frame_msec;
static unsigned old_com_frameTime;

/*
===============================================================================

KEY BUTTONS

Continuous button event tracking is complicated by the fact that two different
input sources (say, mouse button 1 and the control key) can both press the
same button, but the button should only be released when both of the
pressing key have been released.

When a key event issues a button command (+forward, +attack, etc), it appends
its key number as argv(1) so it can be matched up with the release.

argv(2) will be set to the time the event happened, which allows exact
control even at low framerates when the down and up events may both get queued
at the same time.

===============================================================================
*/

struct kbutton_t {
	std::array<int, 2> down;		// key nums holding it down
	unsigned	downtime;		// msec timestamp
	unsigned	msec;			// msec down this frame if both a down and up happened
	bool		active;			// current state
	bool		wasPressed;		// set when down, not cleared when up
};

static kbutton_t in_left, in_right, in_forward, in_back;
static kbutton_t in_lookup, in_lookdown, in_moveleft, in_moveright;
static kbutton_t in_strafe, in_speed;
static kbutton_t in_up, in_down, in_mlook;
// Alice's +cameralook (in_cameralook at 0x00dceec0): while held, mouse motion
// turns only the client game's camera, which reads it through import 47.
static kbutton_t in_cameralook;
static std::array<kbutton_t, kInputButtonCount> in_buttons;
// RTCW has a separate eight-bit weapon-button field and a kick byte.
static std::array<kbutton_t, 9> in_rtcwButtons;

static cvar_t *cl_nodelta;

static cvar_t *cl_showSend;

static cvar_t *cl_sensitivity;
static cvar_t *cl_mouseAccel;
static cvar_t *cl_mouseAccelDebug;
static cvar_t *cl_mouseAccelOffset;
static cvar_t *cl_mouseAccelPower;
static cvar_t *cl_mouseAccelStyle;
static cvar_t *cl_mouseSensCap;
static cvar_t *cl_showMouseRate;
static cvar_t *cl_viewAccel;

static cvar_t *cl_run;
static cvar_t *cl_freelook;

static cvar_t *cl_yawspeed;
static cvar_t *cl_pitchspeed;
static cvar_t *cl_anglespeedkey;

static cvar_t *cl_maxpackets;
static cvar_t *cl_packetdup;

static cvar_t *m_pitch;
static cvar_t *m_yaw;
static cvar_t *m_forward;
static cvar_t *m_side;
static cvar_t *m_filter;
static cvar_t *m_cpi;
static cvar_t *m_up;	// Alice's alone: mouse Y into upmove under +strafe

static fnql::input::RetailViewAngleFilter retailMouseFilter;
static ScopedFileHandle mouseAccelDebugLog;
static bool mouseAccelDebugOpenFailed;

/*
American McGee's Alice's engine-side view state.

The camera accumulators are retail's float[3] at 0x00532a88: CL_MouseMove adds
every scaled mouse sample into the first two, whether or not the view turns,
and the client game reads all three through its import 47. The engine never
resets them, so they live for the process like retail's and are not part of
the per-connection state CL_ClearState wipes. The third is never written.

The reset flag is retail's 0x00dcc420, set by centerview and cleared when the
client game reads it. Cursor mode is 0x00dced18; while it is on, mouse motion
moves the cursor at 0x00c35d80/0x00c35d84 instead of the view, and MOUSE1 to
MOUSE5 stop at the button mask at 0x00c35d88 instead of reaching bindings.
*/
static float aliceCameraOffset[3];
static bool aliceCameraReset;
static bool aliceCursorMode;
static int aliceCursorX;
static int aliceCursorY;
static int aliceMouseButtons;


/*
Relative mouse deltas have no retained timestamp. If usercmd generation stops
while the platform keeps delivering motion, replaying the whole gap in the
first resumed command creates an artificial view kick (up to the 90-degree
per-command pitch guard). Discard only that unsampleable motion and rebase the
frame clock; held keys and persistent joystick axes retain their normal state.
*/
static void CL_SuspendUsercmdInputSampling( void ) {
	for ( int i = 0; i < 2; ++i ) {
		cl.mouseDx[i] = 0;
		cl.mouseDy[i] = 0;
	}
	retailMouseFilter.Reset(
		{ cl.viewangles[YAW], cl.viewangles[PITCH] } );
	old_com_frameTime = static_cast<unsigned>( com_frameTime );
}

/*
Canonical engine-owned +/- binding commands carry a reserved generation tag as
argv(3). Return their validated source key, reject stale/malformed reserved
tags, and classify every untagged command as legacy so existing manual command
forms retain their semantics.
*/
int CL_ValidateInputCommandSource( void ) {
	const fnql::input::InputCommandGenerationTag tag =
		fnql::input::ParseInputCommandGenerationTag( Cmd_Argv( 3 ) );
	if ( !tag.tagged ) {
		return CL_INPUT_COMMAND_LEGACY;
	}

	const std::optional<unsigned> sourceKey =
		fnql::input::ParseUnsignedInputCommandArgument( Cmd_Argv( 1 ) );
	if ( !tag.valid || !sourceKey || *sourceKey == 0u ||
		*sourceKey >= MAX_KEYS ) {
		return CL_INPUT_COMMAND_STALE;
	}

	const int key = static_cast<int>( *sourceKey );
	return tag.value == Key_GetBindingGeneration( key )
		? key
		: CL_INPUT_COMMAND_STALE;
}


static std::array<kbutton_t *, 14> IN_CommandButtons( void ) {
	return {
		&in_left, &in_right, &in_forward, &in_back,
		&in_lookup, &in_lookdown, &in_moveleft, &in_moveright,
		&in_strafe, &in_speed, &in_up, &in_down, &in_mlook,
		&in_cameralook,
	};
}


static void IN_CenterView( void );


static void IN_ClearCommandInputState( void ) {
	const bool recenterMlook =
		in_mlook.active && cl_freelook && !cl_freelook->integer;
	for ( kbutton_t *button : IN_CommandButtons() ) {
		*button = kbutton_t{};
	}
	in_buttons.fill( kbutton_t{} );
	in_rtcwButtons.fill( kbutton_t{} );
	if ( recenterMlook ) {
		IN_CenterView();
	}
}


static void IN_RemoveCommandInputSource( int sourceKey ) {
	const bool mlookWasActive = in_mlook.active;
	const auto removeSource = [sourceKey]( kbutton_t *button ) {
		if ( !fnql::input::RemoveHeldInputSource(
			button->down, sourceKey ) ) {
			return;
		}
		if ( button->down[0] || button->down[1] ) {
			button->active = true;
			return;
		}

		if ( button->active ) {
			// Match an untimed legacy release for the source that disappeared.
			// Keep aggregate msec/wasPressed: without per-source provenance they
			// may also contain a completed keyboard tap that must survive this
			// deliberately narrow mouse-only recovery.
			button->msec = fnql::input::SaturatingAddUnsigned(
				button->msec, frame_msec / 2 );
		}
		button->active = false;
		button->downtime = 0;
	};

	for ( kbutton_t *button : IN_CommandButtons() ) {
		removeSource( button );
	}
	for ( kbutton_t& button : in_buttons ) {
		removeSource( &button );
	}
	for ( kbutton_t& button : in_rtcwButtons ) {
		removeSource( &button );
	}
	// Mlook shares the source/active mechanics but has no fractional-frame
	// consumer, so do not let its otherwise-unused transient fields accumulate.
	in_mlook.msec = 0;
	in_mlook.wasPressed = false;

	if ( mlookWasActive && !in_mlook.active &&
		cl_freelook && !cl_freelook->integer ) {
		IN_CenterView();
	}
}


void CL_ClearKeyCommandInputState( void ) {
	Key_AdvanceAllBindingGenerations();
	IN_ClearCommandInputState();
	CL_ClearGeneratedVoiceInputState();
}

/*
Input cvars are persisted user data and can contain non-finite values from an
older or hand-edited configuration. Keep normal finite arithmetic identical,
but never let a float outside int's range reach ClampCharMove's int parameter.
*/
static int CL_SafeMoveValue( int current, float delta ) {
	const float finiteDelta = fnql::input::FiniteOr( delta, 0.0f );
	const float combined = fnql::input::FiniteOr(
		static_cast<float>( current ) + finiteDelta,
		static_cast<float>( current ) );
	return fnql::input::TruncateFiniteFloatToInt( combined );
}


/*
ANGLE2SHORT eventually converts view angles to int. Neutralize a non-finite
input delta (or an overflowing addition) at its source so mouse, keyboard, and
joystick look keep the last finite angle.
*/
static void CL_AddViewAngleDelta( int axis, float delta ) {
	const float current =
		fnql::input::FiniteOr( cl.viewangles[axis], 0.0f );
	const float finiteDelta = fnql::input::FiniteOr( delta, 0.0f );
	cl.viewangles[axis] =
		fnql::input::FiniteOr( current + finiteDelta, current );
}


static void IN_CenterView( void ) {
	// Alice's centerview (0x00428080) also raises the flag import 47 reports,
	// on which the client game resynchronises its copy of the camera offset.
	if ( Com_GameIsRitual() ) {
		aliceCameraReset = true;
	}
	cl.viewangles[PITCH] = -SHORT2ANGLE(cl.snap.ps.delta_angles[PITCH]);
}

static void IN_KeyDown( kbutton_t *b );
static void IN_KeyUp( kbutton_t *b );


static void IN_MLookDown( void ) {
	IN_KeyDown( &in_mlook );
	in_mlook.msec = 0;
	in_mlook.wasPressed = false;
}


static void IN_MLookUp( void ) {
	const bool wasActive = in_mlook.active;
	IN_KeyUp( &in_mlook );
	in_mlook.msec = 0;
	in_mlook.wasPressed = false;
	if ( wasActive && !in_mlook.active && !cl_freelook->integer ) {
		IN_CenterView ();
	}
}


static void IN_KeyDown( kbutton_t *b ) {
	const char *c;
	int	k;
	const int commandSource = CL_ValidateInputCommandSource();

	if ( commandSource == CL_INPUT_COMMAND_STALE ) {
		return;
	}

	if ( commandSource >= 0 ) {
		k = commandSource;
	} else {
		c = Cmd_Argv(1);
		if ( c[0] ) {
			const std::optional<int> parsed =
				fnql::input::ParseSignedInputCommandArgument( c );
			if ( !parsed || *parsed == 0 ) {
				return;
			}
			k = *parsed;
		} else {
			k = -1;		// typed manually at the console for continuous down
		}
	}

	if ( k == b->down[0] || k == b->down[1] ) {
		return;		// repeating key
	}

	if ( !b->down[0] ) {
		b->down[0] = k;
	} else if ( !b->down[1] ) {
		b->down[1] = k;
	} else {
		Com_Printf ("Three keys down for a button!\n");
		return;
	}

	if ( b->active ) {
		return;		// still down
	}

	// save timestamp for partial frame summing
	const std::optional<unsigned> timestamp =
		fnql::input::ParseUnsignedInputCommandArgument( Cmd_Argv( 2 ) );
	b->downtime = timestamp.value_or( 0u );

	b->active = true;
	b->wasPressed = true;
}


static void IN_KeyUp( kbutton_t *b ) {
	unsigned uptime;
	const char *c;
	int		k;
	const int commandSource = CL_ValidateInputCommandSource();

	if ( commandSource == CL_INPUT_COMMAND_STALE ) {
		return;
	}

	if ( commandSource >= 0 ) {
		k = commandSource;
	} else {
		c = Cmd_Argv(1);
		if ( c[0] ) {
			const std::optional<int> parsed =
				fnql::input::ParseSignedInputCommandArgument( c );
			if ( !parsed || *parsed == 0 ) {
				return;
			}
			k = *parsed;
		} else {
			// typed manually at the console, assume for unsticking, so clear all
			b->down[0] = b->down[1] = 0;
			b->active = false;
			b->downtime = 0;
			return;
		}
	}

	if ( b->down[0] == k ) {
		b->down[0] = 0;
	} else if ( b->down[1] == k ) {
		b->down[1] = 0;
	} else {
		return;		// key up without corresponding down (menu pass through)
	}
	if ( b->down[0] || b->down[1] ) {
		return;		// some other key is still holding it down
	}

	b->active = false;

	// save timestamp for partial frame summing
	const std::optional<unsigned> timestamp =
		fnql::input::ParseUnsignedInputCommandArgument( Cmd_Argv( 2 ) );
	uptime = timestamp.value_or( 0u );
	if ( uptime ) {
		b->msec = fnql::input::SaturatingAddUnsigned(
			b->msec, uptime - b->downtime );
	} else {
		b->msec = fnql::input::SaturatingAddUnsigned(
			b->msec, frame_msec / 2 );
	}

	b->active = false;
}


/*
===============
CL_KeyState

Returns the fraction of the frame that the key was down
===============
*/
static float CL_KeyState( kbutton_t *key ) {
	float		val;
	unsigned	msec;

	msec = key->msec;
	key->msec = 0;

	if ( key->active ) {
		// still down
		if ( !key->downtime ) {
			msec = fnql::input::SaturatingAddUnsigned(
				msec, frame_msec );
		} else {
			msec = fnql::input::SaturatingAddUnsigned(
				msec, fnql::input::BoundedInputElapsedMilliseconds(
					key->downtime, static_cast<unsigned>( com_frameTime ),
					frame_msec ) );
		}
		key->downtime = static_cast<unsigned>( com_frameTime );
	}
	msec = ( std::min )( msec, frame_msec );

#if 0
	if (msec) {
		Com_Printf ("%i ", msec);
	}
#endif

	val = static_cast<float>( msec ) / frame_msec;
	if ( val > 1 ) {
		val = 1;
	}

	return val;
}


static void IN_UpDown() { IN_KeyDown( &in_up ); }
static void IN_UpUp() { IN_KeyUp( &in_up ); }
static void IN_DownDown() { IN_KeyDown( &in_down ); }
static void IN_DownUp() { IN_KeyUp( &in_down ); }
static void IN_LeftDown() { IN_KeyDown( &in_left ); }
static void IN_LeftUp() { IN_KeyUp( &in_left ); }
static void IN_RightDown() { IN_KeyDown( &in_right ); }
static void IN_RightUp() { IN_KeyUp( &in_right ); }
static void IN_ForwardDown() { IN_KeyDown( &in_forward ); }
static void IN_ForwardUp() { IN_KeyUp( &in_forward ); }
static void IN_BackDown() { IN_KeyDown( &in_back ); }
static void IN_BackUp() { IN_KeyUp( &in_back ); }
static void IN_LookupDown() { IN_KeyDown( &in_lookup ); }
static void IN_LookupUp() { IN_KeyUp( &in_lookup ); }
static void IN_LookdownDown() { IN_KeyDown( &in_lookdown ); }
static void IN_LookdownUp() { IN_KeyUp( &in_lookdown ); }
static void IN_MoveleftDown() { IN_KeyDown( &in_moveleft ); }
static void IN_MoveleftUp() { IN_KeyUp( &in_moveleft ); }
static void IN_MoverightDown() { IN_KeyDown( &in_moveright ); }
static void IN_MoverightUp() { IN_KeyUp( &in_moveright ); }

static void IN_SpeedDown() { IN_KeyDown( &in_speed ); }
static void IN_SpeedUp() { IN_KeyUp( &in_speed ); }
static void IN_StrafeDown() { IN_KeyDown( &in_strafe ); }
static void IN_StrafeUp() { IN_KeyUp( &in_strafe ); }
static void IN_CameraLookDown() { IN_KeyDown( &in_cameralook ); }
static void IN_CameraLookUp() { IN_KeyUp( &in_cameralook ); }

template <std::size_t Index>
static void IN_ButtonDown( void ) {
	static_assert( Index < kInputButtonCount, "input button index out of range" );
	IN_KeyDown( &in_buttons[Index] );
}


template <std::size_t Index>
static void IN_ButtonUp( void ) {
	static_assert( Index < kInputButtonCount, "input button index out of range" );
	IN_KeyUp( &in_buttons[Index] );
}


template <std::size_t Index>
static void IN_RTCWButtonDown( void ) {
	static_assert( Index < in_rtcwButtons.size(), "RTCW input button index out of range" );
	IN_KeyDown( &in_rtcwButtons[Index] );
}

template <std::size_t Index>
static void IN_RTCWButtonUp( void ) {
	static_assert( Index < in_rtcwButtons.size(), "RTCW input button index out of range" );
	IN_KeyUp( &in_rtcwButtons[Index] );
}

static bool IN_CommandBindingEnabled( const InputCommandBinding& binding ) {
	if ( binding.wolfensteinOnly && !Com_GameIsRTCW() && !Com_GameIsWolfET() ) return false;
	if ( binding.notAlice && Com_GameIsRitual() ) return false;
	if ( binding.profile == COM_GAME_RTCW_SP ) return Com_GameIsRTCWSP();
	if ( binding.profile == COM_GAME_RTCW_MP ) return Com_GameIsRTCWMP();
	if ( binding.profile == COM_GAME_STVEF_MP ) return Com_GameIsSTVEFMP();
	if ( binding.profile == COM_GAME_STVEF_SP ) return Com_GameIsSTVEFSP();
	if ( binding.profile == COM_GAME_WOLFET ) return Com_GameIsWolfET();
	if ( binding.profile == COM_GAME_JKA_MP ) return Com_GameIsJKAMP() != 0;
	if ( binding.profile == COM_GAME_JK2_MP ) return Com_GameIsJK2MP() != 0;
	// F.A.K.K.2 shares these buttons at the same bits: its SDK header
	// numbers attackright 0, attackleft 1, sneak 2, holster 4 and use 5.
	if ( binding.profile == COM_GAME_ALICE ) return Com_GameIsRitual();
	if ( binding.profile == COM_GAME_MOHAA ) return Com_GameIsMOHAA() != 0;
	return true;
}

static constexpr std::array kInputCommandBindings{
	InputCommandBinding{ "centerview", IN_CenterView },
	InputCommandBinding{ "+moveup", IN_UpDown },
	InputCommandBinding{ "-moveup", IN_UpUp },
	InputCommandBinding{ "+movedown", IN_DownDown },
	InputCommandBinding{ "-movedown", IN_DownUp },
	InputCommandBinding{ "+left", IN_LeftDown },
	InputCommandBinding{ "-left", IN_LeftUp },
	InputCommandBinding{ "+right", IN_RightDown },
	InputCommandBinding{ "-right", IN_RightUp },
	InputCommandBinding{ "+forward", IN_ForwardDown },
	InputCommandBinding{ "-forward", IN_ForwardUp },
	InputCommandBinding{ "+back", IN_BackDown },
	InputCommandBinding{ "-back", IN_BackUp },
	InputCommandBinding{ "+lookup", IN_LookupDown },
	InputCommandBinding{ "-lookup", IN_LookupUp },
	InputCommandBinding{ "+lookdown", IN_LookdownDown },
	InputCommandBinding{ "-lookdown", IN_LookdownUp },
	InputCommandBinding{ "+strafe", IN_StrafeDown },
	InputCommandBinding{ "-strafe", IN_StrafeUp },
	InputCommandBinding{ "+moveleft", IN_MoveleftDown },
	InputCommandBinding{ "-moveleft", IN_MoveleftUp },
	InputCommandBinding{ "+moveright", IN_MoverightDown },
	InputCommandBinding{ "-moveright", IN_MoverightUp },
	InputCommandBinding{ "+speed", IN_SpeedDown },
	InputCommandBinding{ "-speed", IN_SpeedUp },
	InputCommandBinding{ "+attack", IN_ButtonDown<0>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-attack", IN_ButtonUp<0>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button0", IN_ButtonDown<0> },
	InputCommandBinding{ "-button0", IN_ButtonUp<0> },
	InputCommandBinding{ "+button1", IN_ButtonDown<1> },
	InputCommandBinding{ "-button1", IN_ButtonUp<1> },
	InputCommandBinding{ "+button2", IN_ButtonDown<2> },
	InputCommandBinding{ "-button2", IN_ButtonUp<2> },
	InputCommandBinding{ "+button3", IN_ButtonDown<3> },
	InputCommandBinding{ "-button3", IN_ButtonUp<3> },
	InputCommandBinding{ "+button4", IN_ButtonDown<4> },
	InputCommandBinding{ "-button4", IN_ButtonUp<4> },
	InputCommandBinding{ "+button5", IN_ButtonDown<5> },
	InputCommandBinding{ "-button5", IN_ButtonUp<5> },
	InputCommandBinding{ "+button6", IN_ButtonDown<6> },
	InputCommandBinding{ "-button6", IN_ButtonUp<6> },
	InputCommandBinding{ "+button7", IN_ButtonDown<7>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button7", IN_ButtonUp<7>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button8", IN_ButtonDown<8>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button8", IN_ButtonUp<8>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button9", IN_ButtonDown<9>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button9", IN_ButtonUp<9>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button10", IN_ButtonDown<10>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button10", IN_ButtonUp<10>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button11", IN_ButtonDown<11>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button11", IN_ButtonUp<11>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button12", IN_ButtonDown<12>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button12", IN_ButtonUp<12>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button13", IN_ButtonDown<13>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button13", IN_ButtonUp<13>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button14", IN_ButtonDown<14>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button14", IN_ButtonUp<14>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+button15", IN_ButtonDown<15>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "-button15", IN_ButtonUp<15>, false, COM_GAME_AUTO, true },
	InputCommandBinding{ "+activate", IN_ButtonDown<6>, true },
	InputCommandBinding{ "-activate", IN_ButtonUp<6>, true },
	InputCommandBinding{ "+useitem", IN_ButtonDown<2>, true },
	InputCommandBinding{ "-useitem", IN_ButtonUp<2>, true },
	InputCommandBinding{ "+salute", IN_ButtonDown<3>, true },
	InputCommandBinding{ "-salute", IN_ButtonUp<3>, true },
	InputCommandBinding{ "+sprint", IN_ButtonDown<5>, true },
	InputCommandBinding{ "-sprint", IN_ButtonUp<5>, true },
	// Original ET cl_input.c places prone at bit 7 of the secondary byte.
	InputCommandBinding{ "+prone", IN_RTCWButtonDown<7>, false, COM_GAME_WOLFET },
	InputCommandBinding{ "-prone", IN_RTCWButtonUp<7>, false, COM_GAME_WOLFET },
	InputCommandBinding{ "+attack2", IN_RTCWButtonDown<0>, true },
	InputCommandBinding{ "-attack2", IN_RTCWButtonUp<0>, true },
	InputCommandBinding{ "+zoom", IN_RTCWButtonDown<1>, true },
	InputCommandBinding{ "-zoom", IN_RTCWButtonUp<1>, true },
	InputCommandBinding{ "+quickgren", IN_RTCWButtonDown<2>, true },
	InputCommandBinding{ "-quickgren", IN_RTCWButtonUp<2>, true },
	InputCommandBinding{ "+reload", IN_RTCWButtonDown<3>, true },
	InputCommandBinding{ "-reload", IN_RTCWButtonUp<3>, true },
	InputCommandBinding{ "+leanleft", IN_RTCWButtonDown<4>, true },
	InputCommandBinding{ "-leanleft", IN_RTCWButtonUp<4>, true },
	InputCommandBinding{ "+leanright", IN_RTCWButtonDown<5>, true },
	InputCommandBinding{ "-leanright", IN_RTCWButtonUp<5>, true },
	InputCommandBinding{ "+wbutton6", IN_RTCWButtonDown<6>, true, COM_GAME_RTCW_SP },
	InputCommandBinding{ "-wbutton6", IN_RTCWButtonUp<6>, true, COM_GAME_RTCW_SP },
	InputCommandBinding{ "+dropweapon", IN_RTCWButtonDown<6>, true, COM_GAME_RTCW_MP },
	InputCommandBinding{ "-dropweapon", IN_RTCWButtonUp<6>, true, COM_GAME_RTCW_MP },
	InputCommandBinding{ "+wbutton7", IN_RTCWButtonDown<7>, true },
	InputCommandBinding{ "-wbutton7", IN_RTCWButtonUp<7>, true },
	InputCommandBinding{ "+kick", IN_RTCWButtonDown<8>, true },
	InputCommandBinding{ "-kick", IN_RTCWButtonUp<8>, true },
	// Elite Force binds alternate fire and use to buttons 5 and 6 (stvoyHM.exe
	// shares the +button5 and +button6 handlers, 0x409890 and 0x409930).
	InputCommandBinding{ "+altattack", IN_ButtonDown<5>, false, COM_GAME_STVEF_MP },
	InputCommandBinding{ "-altattack", IN_ButtonUp<5>, false, COM_GAME_STVEF_MP },
	InputCommandBinding{ "+use", IN_ButtonDown<6>, false, COM_GAME_STVEF_MP },
	InputCommandBinding{ "-use", IN_ButtonUp<6>, false, COM_GAME_STVEF_MP },
	// SP's retail callbacks: +use 0x4052f0 is +button5, and +altattack
	// 0x405330 is button7. Holomatch owns different bits for these aliases.
	InputCommandBinding{ "+altattack", IN_ButtonDown<7>, false, COM_GAME_STVEF_SP },
	InputCommandBinding{ "-altattack", IN_ButtonUp<7>, false, COM_GAME_STVEF_SP },
	InputCommandBinding{ "+use", IN_ButtonDown<5>, false, COM_GAME_STVEF_SP },
	InputCommandBinding{ "-use", IN_ButtonUp<5>, false, COM_GAME_STVEF_SP },
	// SP's +careful and -careful (0x405310, 0x405320, registered at
	// 0x40605a..0x406076) hold button 6, between +use's 5 and +altattack's
	// 7; CL_CmdButtons (0x405940) sends button n as bit n.
	InputCommandBinding{ "+careful", IN_ButtonDown<6>, false, COM_GAME_STVEF_SP },
	InputCommandBinding{ "-careful", IN_ButtonUp<6>, false, COM_GAME_STVEF_SP },
	// Both Jedi engines register +altattack with their +button7 handlers
	// (jamp.exe 1.01 0x4192b0/0x4192c0 at 0x41aae7, jk2mp.exe 1.02a
	// 0x406f70/0x406f80 at 0x4080eb): alternate fire is button 7.
	InputCommandBinding{ "+altattack", IN_ButtonDown<7>, false, COM_GAME_JKA_MP },
	InputCommandBinding{ "-altattack", IN_ButtonUp<7>, false, COM_GAME_JKA_MP },
	InputCommandBinding{ "+altattack", IN_ButtonDown<7>, false, COM_GAME_JK2_MP },
	InputCommandBinding{ "-altattack", IN_ButtonUp<7>, false, COM_GAME_JK2_MP },
	// Alice's own buttons (alice.exe CL_InitInput 0x00428d60), each a two-line
	// stub around IN_KeyDown or IN_KeyUp: attackright and attackleft on buttons
	// 0 and 1 (0x00427e80..0x00427eb0), sneak on 2 (0x00427f00), holster on 4
	// (0x00427ec0) and use on 5 (0x00427ee0), and cameralook on a button of its
	// own (0x00427f60). Its +togglemouse has no release half and holds no state,
	// so it is registered beside this table rather than in it.
	InputCommandBinding{ "+attackright", IN_ButtonDown<0>, false, COM_GAME_ALICE },
	InputCommandBinding{ "-attackright", IN_ButtonUp<0>, false, COM_GAME_ALICE },
	InputCommandBinding{ "+attackleft", IN_ButtonDown<1>, false, COM_GAME_ALICE },
	InputCommandBinding{ "-attackleft", IN_ButtonUp<1>, false, COM_GAME_ALICE },
	InputCommandBinding{ "+sneak", IN_ButtonDown<2>, false, COM_GAME_ALICE },
	InputCommandBinding{ "-sneak", IN_ButtonUp<2>, false, COM_GAME_ALICE },
	InputCommandBinding{ "+holster", IN_ButtonDown<4>, false, COM_GAME_ALICE },
	InputCommandBinding{ "-holster", IN_ButtonUp<4>, false, COM_GAME_ALICE },
	InputCommandBinding{ "+use", IN_ButtonDown<5>, false, COM_GAME_ALICE },
	InputCommandBinding{ "-use", IN_ButtonUp<5>, false, COM_GAME_ALICE },
	InputCommandBinding{ "+cameralook", IN_CameraLookDown, false, COM_GAME_ALICE },
	InputCommandBinding{ "-cameralook", IN_CameraLookUp, false, COM_GAME_ALICE },
	// Medal of Honor's own names for its buttons (OpenMoHAA CL_InitInput):
	// primary and secondary attack on 0 and 1, use on 3, the leans on 4
	// and 5; +attack stays the primary.
	InputCommandBinding{ "+attackprimary", IN_ButtonDown<0>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "-attackprimary", IN_ButtonUp<0>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "+attacksecondary", IN_ButtonDown<1>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "-attacksecondary", IN_ButtonUp<1>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "+use", IN_ButtonDown<3>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "-use", IN_ButtonUp<3>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "+leanleft", IN_ButtonDown<4>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "-leanleft", IN_ButtonUp<4>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "+leanright", IN_ButtonDown<5>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "-leanright", IN_ButtonUp<5>, false, COM_GAME_MOHAA },
	InputCommandBinding{ "+mlook", IN_MLookDown },
	InputCommandBinding{ "-mlook", IN_MLookUp },
};


qboolean CL_IsEngineStatefulInputCommand( const char *command ) {
	for ( const InputCommandBinding& binding : kInputCommandBindings ) {
		if ( !IN_CommandBindingEnabled( binding ) ) continue;
		if ( binding.name[0] == '+' &&
			fnql::input::IsCanonicalCommandSegment(
				command, binding.name ) ) {
			return qtrue;
		}
	}
	return fnql::input::IsCanonicalCommandSegment( command, "+voice" )
		? qtrue
		: qfalse;
}


static void IN_AddCommandBindings( void ) {
	for ( const InputCommandBinding& binding : kInputCommandBindings ) {
		if ( !IN_CommandBindingEnabled( binding ) ) continue;
		Cmd_AddCommand( binding.name, binding.handler );
	}
}


static void IN_RemoveCommandBindings( void ) {
	for ( const InputCommandBinding& binding : kInputCommandBindings ) {
		if ( !IN_CommandBindingEnabled( binding ) ) continue;
		Cmd_RemoveCommand( binding.name );
	}
}


//==========================================================================


/*
================
CL_AdjustAngles

Moves the local angle positions
================
*/
static void CL_AdjustAngles( void ) {
	float	speed;

	if ( in_speed.active ) {
		speed = 0.001 * cls.gameFrametime * cl_anglespeedkey->value;
	} else {
		speed = 0.001 * cls.gameFrametime;
	}

	if ( !in_strafe.active ) {
		CL_AddViewAngleDelta(
			YAW, -speed * cl_yawspeed->value * CL_KeyState( &in_right ) );
		CL_AddViewAngleDelta(
			YAW, speed * cl_yawspeed->value * CL_KeyState( &in_left ) );
	}

	CL_AddViewAngleDelta(
		PITCH, -speed * cl_pitchspeed->value * CL_KeyState( &in_lookup ) );
	CL_AddViewAngleDelta(
		PITCH, speed * cl_pitchspeed->value * CL_KeyState( &in_lookdown ) );
}


/*
================
CL_KeyMove

Sets the usercmd_t based on key states
================
*/
static void CL_KeyMove( usercmd_t *cmd ) {
	int		movespeed;
	int		forward, side, up;

	//
	// adjust for speed key / running
	// the walking flag is to keep animations consistent
	// even during acceleration and deceleration
	//
	if ( in_speed.active != ( cl_run->integer != 0 ) ) {
		movespeed = 127;
		cmd->buttons &= ~BUTTON_WALKING;
	} else {
		cmd->buttons |= BUTTON_WALKING;
		movespeed = 64;
	}

	forward = 0;
	side = 0;
	up = 0;
	if ( in_strafe.active ) {
		side = CL_SafeMoveValue(
			side, movespeed * CL_KeyState( &in_right ) );
		side = CL_SafeMoveValue(
			side, -movespeed * CL_KeyState( &in_left ) );
	}

	side = CL_SafeMoveValue(
		side, movespeed * CL_KeyState( &in_moveright ) );
	side = CL_SafeMoveValue(
		side, -movespeed * CL_KeyState( &in_moveleft ) );

	// RTCW uses activate + keyboard strafe to lean without moving sideways.
	if ( ( Com_GameIsRTCW() || Com_GameIsWolfET() ) && ( cmd->buttons & FNTECH3_RTCW_BUTTON_ACTIVATE ) ) {
		if ( side > 0 ) cmd->rtcw.wbuttons |= FNTECH3_RTCW_WBUTTON_LEANRIGHT;
		if ( side < 0 ) cmd->rtcw.wbuttons |= FNTECH3_RTCW_WBUTTON_LEANLEFT;
		side = 0;
	}

	up = CL_SafeMoveValue(
		up, movespeed * CL_KeyState( &in_up ) );
	up = CL_SafeMoveValue(
		up, -movespeed * CL_KeyState( &in_down ) );

	forward = CL_SafeMoveValue(
		forward, movespeed * CL_KeyState( &in_forward ) );
	forward = CL_SafeMoveValue(
		forward, -movespeed * CL_KeyState( &in_back ) );

	cmd->forwardmove = ClampCharMove( forward );
	cmd->rightmove = ClampCharMove( side );
	cmd->upmove = ClampCharMove( up );
}


/*
================
CL_AliceKeyMove

Alice's CL_KeyMove (0x00428170): every term at 127, whatever +speed and cl_run
say, truncated as it is added and clamped to -128..127 at the store. +speed
only sets the run bit (CL_AliceCmdButtons); there is no walking bit.

+right and +left are read here only under +strafe, as CL_AdjustAngles reads
them otherwise, so no key's fraction is consumed twice.
================
*/
static void CL_AliceKeyMove( usercmd_t *cmd ) {
	fntech3::alice::input::KeyFractions held;

	held.strafe = in_strafe.active;
	if ( held.strafe ) {
		held.right = CL_KeyState( &in_right );
		held.left = CL_KeyState( &in_left );
	}
	held.moveRight = CL_KeyState( &in_moveright );
	held.moveLeft = CL_KeyState( &in_moveleft );
	held.up = CL_KeyState( &in_up );
	held.down = CL_KeyState( &in_down );
	held.forward = CL_KeyState( &in_forward );
	held.back = CL_KeyState( &in_back );

	const fntech3::alice::input::Move move = fntech3::alice::input::KeyMove( held );
	cmd->forwardmove = static_cast<signed char>( move.forward );
	cmd->rightmove = static_cast<signed char>( move.right );
	cmd->upmove = static_cast<signed char>( move.up );
}


/*
=================
CL_AliceMoveCursor

Alice's cursor mode (CL_MouseEvent 0x00428343): motion moves a cursor held to
the video size instead of reaching the view.
=================
*/
static void CL_AliceMoveCursor( int dx, int dy ) {
	aliceCursorX = fntech3::alice::input::CursorStep(
		aliceCursorX, dx, cls.glconfig.vidWidth );
	aliceCursorY = fntech3::alice::input::CursorStep(
		aliceCursorY, dy, cls.glconfig.vidHeight );
}


/*
=================
CL_MouseEvent
=================
*/
void CL_MouseEvent( int dx, int dy /*, int time*/ ) {
	if ( Key_GetCatcher() & KEYCATCH_CONSOLE ) {
		Con_MouseEvent( dx, dy );
	} else if ( CL_EntityEditorMouseEvent( dx, dy ) ) {
		return;
	} else if ( Key_GetCatcher() & KEYCATCH_BROWSER ) {
		// SE_MOUSE carries relative motion. An absolute owner may have been
		// selected by an earlier queued key event (for example Escape) after the
		// platform already queued this delta; never reinterpret it as a position.
		return;
	} else if ( Com_GameIsRitual() && aliceCursorMode ) {
		// Retail tests no catcher here. This engine's console keeps its own
		// mouse above: retail's console is one of its menus, which run with the
		// cursor on, so there the two never compete.
		CL_AliceMoveCursor( dx, dy );
	} else if ( !CL_AdvertisementBridge_IsDelayElapsed() ) {
		return;
	} else if ( Cvar_VariableIntegerValue( "cg_ignoreMouseInput" ) ) {
		return;
	} else if ( Key_GetCatcher() & KEYCATCH_UI ) {
		if ( uivm && !Com_GameIsQuakeLive() ) {
			VM_Call( uivm, 2, UI_MOUSE_EVENT, dx, dy );
		}
	} else if ( Key_GetCatcher() & KEYCATCH_CGAME ) {
		if ( cgvm && !Com_GameIsQuakeLive() ) {
			VM_Call( cgvm, 2, CG_MOUSE_EVENT, dx, dy );
		}
	} else if ( ( Key_GetCatcher() & ~KEYCATCH_RETAIL_MOUSEPASS ) == 0 ) {
		cl.mouseDx[cl.mouseIndex] =
			fnql::input::SaturatingAddInt( cl.mouseDx[cl.mouseIndex], dx );
		cl.mouseDy[cl.mouseIndex] =
			fnql::input::SaturatingAddInt( cl.mouseDy[cl.mouseIndex], dy );
	}
}


/*
=================
CL_ProjectDrawableToRetailModule

Platform producers project into renderer drawable pixels, which is the space the
console and the WebUI browser address directly. A supersampling renderer however
enlarges that private target, and CL_CopyRetailGlconfig deliberately keeps
handing native retail modules the public capture dimensions instead. _UI_MouseEvent
and CG_MouseEvent divide the position by their own glconfig, and the retail UI
discards any result that leaves 640x480, so an unconverted position makes an
in-game menu track at double speed and then stop responding entirely outside the
top-left quadrant.

Convert into the space the module was told it owns. Bytecode modules read the
private dimensions through CL_GetGlconfig and draw through the unscaled syscall
lane, so they keep the drawable position; dllExports is the same retail-native
discriminator the rest of the client uses. The projection is an identity whenever
the renderer is not supersampling, and truncating keeps a position strictly
inside the drawable strictly inside the module's space, so the retail UI's
upper-bound test cannot reject the last row and column.
=================
*/
static void CL_ProjectDrawableToRetailModule( const vm_t *vm, int *x, int *y ) {
	fnql::input::PointerProjection projection;
	fnql::input::PointerPosition position;

	if ( !vm || !vm->dllExports ) {
		return;
	}

	projection.hostWidth = cls.glconfig.vidWidth;
	projection.hostHeight = cls.glconfig.vidHeight;
	projection.drawableWidth = cls.captureWidth;
	projection.drawableHeight = cls.captureHeight;

	position = fnql::input::ProjectPointerToDrawable( *x, *y, projection );
	*x = position.x;
	*y = position.y;
}


/*
=================
CL_MouseAbsoluteEvent

Dispatch a renderer-drawable pointer position without converting it into a
gameplay delta. Every platform producer projects from its host-window space
before queueing this event.
=================
*/
void CL_MouseAbsoluteEvent( int x, int y ) {
	if ( Key_GetCatcher() & KEYCATCH_CONSOLE ) {
		Con_SetMousePos( x, y );
	} else if ( CL_EntityEditorMouseAbsoluteEvent( x, y ) ) {
		return;
	} else if ( Key_GetCatcher() & KEYCATCH_BROWSER ) {
		CL_WebView_OnMouseMove( x, y );
	} else if ( !Com_GameIsQuakeLive() ) {
		// Q3/RTCW UI and cgame exports take deltas, not drawable positions.
		// Backends can also queue a click position before a catcher change.
		return;
	} else if ( !CL_AdvertisementBridge_IsDelayElapsed() ) {
		return;
	} else if ( Cvar_VariableIntegerValue( "cg_ignoreMouseInput" ) ) {
		return;
	} else if ( Key_GetCatcher() & KEYCATCH_UI ) {
		if ( uivm ) {
			CL_ProjectDrawableToRetailModule( uivm, &x, &y );
			VM_Call( uivm, 2, UI_MOUSE_EVENT, x, y );
		}
	} else if ( Key_GetCatcher() & KEYCATCH_CGAME ) {
		if ( cgvm ) {
			CL_ProjectDrawableToRetailModule( cgvm, &x, &y );
			VM_Call( cgvm, 2, CG_MOUSE_EVENT, x, y );
		}
	}
}


/*
=================
CL_JoystickEvent

Joystick values stay set until changed
=================
*/
void CL_JoystickEvent( int axis, int value, int time ) {
	if ( axis < 0 || axis >= MAX_JOYSTICK_AXIS ) {
		// A corrupt journal or third-party platform producer must not turn a
		// local input sample into a client disconnect.
		Com_DPrintf( "CL_JoystickEvent: ignoring invalid axis %i\n", axis );
		return;
	}

	// Every supported producer is ultimately a signed 16-bit device axis
	// (retail movement producers use the narrower -127..127 subset).
	cl.joystickAxis[axis] = std::clamp( value, -32768, 32767 );
}


/*
=================
CL_JoystickMove
=================
*/
static void CL_JoystickMove( usercmd_t *cmd ) {
	//int		movespeed;
	float	anglespeed;
	// Retail Alice never posts a joystick axis (its Win32 layer queues none),
	// so this path is a capability beyond it. Its command has no walking bit
	// -- bit 4 is holster -- and its move bytes clamp at -128, so a mouse move
	// that reached -128 must not be pulled to -127 on the way through here.
	const bool alice = Com_GameIsRitual() != 0;
	const auto clampMove = [alice]( int value ) -> signed char {
		return alice
			? static_cast<signed char>( fntech3::alice::input::ClampChar( value ) )
			: ClampCharMove( value );
	};

	if ( in_speed.active != ( cl_run->integer != 0 ) ) {
		//movespeed = 2;
	} else if ( !alice ) {
		//movespeed = 1;
		cmd->buttons |= BUTTON_WALKING;
	}

	if ( in_speed.active ) {
		anglespeed = 0.001 * cls.gameFrametime * cl_anglespeedkey->value;
	} else {
		anglespeed = 0.001 * cls.gameFrametime;
	}

	// Elite Force scales the key turning speeds by 0.01 for its -127..127
	// stick axes, so a full stick turns at 1.27 times the keys' rate, in both
	// modes (stvoyHM.exe 0x409f64/0x409faa, stvoy.exe 0x405694/0x4056da).
	float yawspeed = cl_yawspeed->value;
	float pitchspeed = cl_pitchspeed->value;
	if ( Com_GameIsSTVEF() ) {
		yawspeed *= 0.01f;
		pitchspeed *= 0.01f;
	}

	if ( !in_strafe.active ) {
		CL_AddViewAngleDelta( YAW,
			anglespeed * yawspeed *
			cl.joystickAxis[AXIS_SIDE] );
	} else {
		cmd->rightmove = clampMove( CL_SafeMoveValue(
			cmd->rightmove, static_cast<float>(
				cl.joystickAxis[AXIS_SIDE] ) ) );
	}

	if ( in_mlook.active ) {
		CL_AddViewAngleDelta( PITCH,
			anglespeed * pitchspeed *
			cl.joystickAxis[AXIS_FORWARD] );
	} else {
		cmd->forwardmove = clampMove( CL_SafeMoveValue(
			cmd->forwardmove, static_cast<float>(
				cl.joystickAxis[AXIS_FORWARD] ) ) );
	}

	cmd->upmove = clampMove( CL_SafeMoveValue(
		cmd->upmove, static_cast<float>( cl.joystickAxis[AXIS_UP] ) ) );
}


static void CL_UpdateMouseAccelDebugLog( bool enabled ) {
	if ( !enabled ) {
		mouseAccelDebugLog.reset();
		mouseAccelDebugOpenFailed = false;
		return;
	}

	if ( mouseAccelDebugLog || mouseAccelDebugOpenFailed ) {
		return;
	}

	mouseAccelDebugLog.reset( FS_FOpenFileWrite( "mouse.log" ) );
	if ( !mouseAccelDebugLog ) {
		mouseAccelDebugOpenFailed = true;
		Com_Printf( S_COLOR_YELLOW "Could not open mouse.log for cl_mouseAccelDebug\n" );
		return;
	}

	static constexpr char header[] = "mx my frame_msec rate power\n";
	FS_Write( header, static_cast<int>( sizeof( header ) - 1 ), mouseAccelDebugLog.get() );
}


static void CL_LogRetailMouseMotion(
	const fnql::input::RetailMouseMotion& motion ) {
	if ( !mouseAccelDebugLog ) {
		return;
	}

	std::array<char, 192> line{};
	const int length = Com_sprintf(
		line.data(), static_cast<int>( line.size() ), "%g %g %u %g %g\n",
		motion.sampleX, motion.sampleY, frame_msec, motion.rate,
		motion.accelerationExponent );
	if ( length > 0 ) {
		FS_Write( line.data(), std::min( length, static_cast<int>( line.size() - 1 ) ),
			mouseAccelDebugLog.get() );
	}
}


/*
=================
CL_RetailMouseMove

Independently implements the retail Quake Live gameplay transform while the
legacy styles remain available through cl_mouseAccelStyle 0 and 1. Returns
whether the mouse moved this command.
=================
*/
static bool CL_RetailMouseMove( usercmd_t *cmd ) {
	const float rawX = static_cast<float>( cl.mouseDx[cl.mouseIndex] );
	const float rawY = static_cast<float>( cl.mouseDy[cl.mouseIndex] );

	cl.mouseIndex ^= 1;
	cl.mouseDx[cl.mouseIndex] = 0;
	cl.mouseDy[cl.mouseIndex] = 0;

	CL_UpdateMouseAccelDebugLog( cl_mouseAccelDebug->integer != 0 );
	const int filterSamples = std::clamp(
		m_filter->integer, 0, fnql::input::kRetailMouseFilterMaximum );
	if ( rawX == 0.0f && rawY == 0.0f && filterSamples == 0 ) {
		retailMouseFilter.Reset( { cl.viewangles[YAW], cl.viewangles[PITCH] } );
		return false;
	}

	fnql::input::RetailMouseParameters parameters;
	parameters.sensitivity = cl_sensitivity->value;
	parameters.acceleration = cl_mouseAccel->value;
	parameters.accelerationOffset = cl_mouseAccelOffset->value;
	parameters.accelerationPower = cl_mouseAccelPower->value;
	parameters.sensitivityCap = cl_mouseSensCap->value;
	parameters.countsPerInch = m_cpi->value;
	parameters.frameMilliseconds = static_cast<int>( frame_msec );
	const fnql::input::RetailMouseMotion motion =
		fnql::input::TranslateRetailMouseMotion( rawX, rawY, parameters );

	CL_LogRetailMouseMotion( motion );
	if ( cl_showMouseRate->integer && cl_mouseAccel->value != 0.0f ) {
		Com_Printf( "rate: %g, power: %g, sensitivity: %g\n",
			motion.rate, motion.accelerationExponent, motion.sensitivity );
	}

	fnql::input::ViewAngles view = retailMouseFilter.Begin(
		{
			fnql::input::FiniteOr( cl.viewangles[YAW], 0.0f ),
			fnql::input::FiniteOr( cl.viewangles[PITCH], 0.0f )
		},
		filterSamples );
	cl.viewangles[YAW] = fnql::input::FiniteOr( view.yaw, 0.0f );
	cl.viewangles[PITCH] = fnql::input::FiniteOr( view.pitch, 0.0f );

	const float mx = motion.x * cl.cgameSensitivity;
	const float my = motion.y * cl.cgameSensitivity;
	const float viewAxisMultiplier =
		fnql::input::RetailMouseAxisMultiplier( parameters.countsPerInch );

	if ( in_strafe.active ) {
		cmd->rightmove = ClampCharMove( CL_SafeMoveValue(
			cmd->rightmove, m_side->value * mx ) );
	} else {
		CL_AddViewAngleDelta(
			YAW, -m_yaw->value * viewAxisMultiplier * mx );
	}

	if ( ( in_mlook.active || cl_freelook->integer ) && !in_strafe.active ) {
		CL_AddViewAngleDelta(
			PITCH, m_pitch->value * viewAxisMultiplier * my );
	} else {
		cmd->forwardmove = ClampCharMove( CL_SafeMoveValue(
			cmd->forwardmove, -m_forward->value * my ) );
	}

	const fnql::input::ViewAngles unfiltered{
		cl.viewangles[YAW], cl.viewangles[PITCH]
	};
	view = retailMouseFilter.End( unfiltered );
	cl.viewangles[YAW] =
		fnql::input::FiniteOr( view.yaw, unfiltered.yaw );
	cl.viewangles[PITCH] =
		fnql::input::FiniteOr( view.pitch, unfiltered.pitch );
	return rawX != 0.0f || rawY != 0.0f;
}


/*
=================
CL_MouseMove

Returns whether the mouse moved this command.
=================
*/
static bool CL_MouseMove( usercmd_t *cmd )
{
	float mx, my;

	if ( cl_mouseAccelStyle->integer == 2 ) {
		return CL_RetailMouseMove( cmd );
	}

	CL_UpdateMouseAccelDebugLog( false );
	retailMouseFilter.Reset( { cl.viewangles[YAW], cl.viewangles[PITCH] } );

	// allow mouse smoothing
	if (m_filter->integer)
	{
		// Convert before adding: either accumulator can legitimately saturate
		// under an event flood, and signed-int addition would otherwise overflow.
		mx = ( static_cast<float>( cl.mouseDx[0] ) +
			static_cast<float>( cl.mouseDx[1] ) ) * 0.5f;
		my = ( static_cast<float>( cl.mouseDy[0] ) +
			static_cast<float>( cl.mouseDy[1] ) ) * 0.5f;
	}
	else
	{
		mx = cl.mouseDx[cl.mouseIndex];
		my = cl.mouseDy[cl.mouseIndex];
	}

	cl.mouseIndex ^= 1;
	cl.mouseDx[cl.mouseIndex] = 0;
	cl.mouseDy[cl.mouseIndex] = 0;

	if (mx == 0.0f && my == 0.0f)
		return false;

	if ( cl_mouseAccel->value != 0.0f )
	{
		if ( cl_mouseAccelStyle->integer == 0 )
		{
			float accelSensitivity;
			float rate;

			rate = sqrt(mx * mx + my * my) / static_cast<float>( frame_msec );

			accelSensitivity = cl_sensitivity->value + rate * cl_mouseAccel->value;
			mx *= accelSensitivity;
			my *= accelSensitivity;

			if ( cl_showMouseRate->integer )
				Com_Printf( "rate: %f, accelSensitivity: %f\n", rate, accelSensitivity );
		}
		else
		{
			std::array<float, 2> rate;
			std::array<float, 2> power;
			float offset = cl_mouseAccelOffset->value;

			// clip at a small positive number to avoid division
			// by zero (or indeed going backwards!)
			if ( offset < 0.001f ) {
				offset = 0.001f;
			}

			// sensitivity remains pretty much unchanged at low speeds
			// cl_mouseAccel is a power value to how the acceleration is shaped
			// cl_mouseAccelOffset is the rate for which the acceleration will have doubled the non accelerated amplification
			// NOTE: decouple the config cvars for independent acceleration setup along X and Y?

			rate[0] = fabsf( mx ) / static_cast<float>( frame_msec );
			rate[1] = fabsf( my ) / static_cast<float>( frame_msec );
			power[0] = powf( rate[0] / offset, cl_mouseAccel->value );
			power[1] = powf( rate[1] / offset, cl_mouseAccel->value );

			mx = cl_sensitivity->value * (mx + ((mx < 0) ? -power[0] : power[0]) * offset);
			my = cl_sensitivity->value * (my + ((my < 0) ? -power[1] : power[1]) * offset);

			if(cl_showMouseRate->integer)
				Com_Printf("ratex: %f, ratey: %f, powx: %f, powy: %f\n", rate[0], rate[1], power[0], power[1]);
		}
	}
	else
	{
		mx *= cl_sensitivity->value;
		my *= cl_sensitivity->value;
	}

	// ingame FOV
	mx *= cl.cgameSensitivity;
	my *= cl.cgameSensitivity;

	// add mouse X/Y movement to cmd
	if ( in_strafe.active )
		cmd->rightmove = ClampCharMove( CL_SafeMoveValue(
			cmd->rightmove, m_side->value * mx ) );
	else
		CL_AddViewAngleDelta( YAW, -m_yaw->value * mx );

	if ( (in_mlook.active || cl_freelook->integer) && !in_strafe.active )
		CL_AddViewAngleDelta( PITCH, m_pitch->value * my );
	else
		cmd->forwardmove = ClampCharMove( CL_SafeMoveValue(
			cmd->forwardmove, -m_forward->value * my ) );
	return true;
}


/*
=================
CL_MOHAAMouseMove

2015's CL_MouseMove (OpenMoHAA cl_input.cpp) is Quake III's but for two
things. Its client game has no SetUserCmdValue import to hand the engine a
scale, so the engine asks for one on every move: export 9, SensitivityScale,
which in 1.00 returns the fov_y / 75 the view set last frame (cgamex86.dll
0x30047619, 0x30048909). Left at nought, the scale turned every mouse move
into none. And a move sets the "any key" bit (14), which 1.00's game reads
before the move bytes when it decides a player is idle (g_inactiveKick,
gamex86.dll 0x3111769b), so a player who only turns is not.
=================
*/
static void CL_MOHAAMouseMove( usercmd_t *cmd ) {
	cl.cgameSensitivity = CL_MOHAACGameSensitivityScale();
	if ( CL_MouseMove( cmd ) ) {
		cmd->buttons |= 1 << 14;
	}
}


/*
=================
CL_AliceMouseMove

Alice's CL_MouseMove (0x004284c0), unconditionally: cl_mouseAccelStyle does
not apply to this title, and nothing scales the result by a client-game
sensitivity, because Alice's client game has no SetUserCmdValue import to set
one. The transform itself is fntech3::alice::input::MouseMove.

Every scaled sample also feeds the camera accumulators the client game reads
through import 47, including while +cameralook keeps the view still.
=================
*/
static void CL_AliceMouseMove( usercmd_t *cmd ) {
	CL_UpdateMouseAccelDebugLog( false );
	retailMouseFilter.Reset( { cl.viewangles[YAW], cl.viewangles[PITCH] } );

	fntech3::alice::input::MouseParams params;
	params.mx = fntech3::alice::input::SampleCount(
		cl.mouseDx, cl.mouseIndex, m_filter->integer != 0 );
	params.my = fntech3::alice::input::SampleCount(
		cl.mouseDy, cl.mouseIndex, m_filter->integer != 0 );

	cl.mouseIndex ^= 1;
	cl.mouseDx[cl.mouseIndex] = 0;
	cl.mouseDy[cl.mouseIndex] = 0;

	params.frameMsec = frame_msec;
	params.sensitivity = cl_sensitivity->value;
	params.acceleration = cl_mouseAccel->value;
	params.pitch = m_pitch->value;
	params.yaw = m_yaw->value;
	params.forward = m_forward->value;
	params.side = m_side->value;
	params.up = m_up ? m_up->value : 0.0f;
	params.cameraLook = in_cameralook.active;
	params.strafe = in_strafe.active;
	params.mlook = in_mlook.active;
	params.freelook = cl_freelook->integer != 0;

	const fntech3::alice::input::Move current{
		cmd->forwardmove, cmd->rightmove, cmd->upmove
	};
	const fntech3::alice::input::MouseResult result =
		fntech3::alice::input::MouseMove( params, current );

	// Retail prints both whenever the rate is not zero (string 0x0050e5f4).
	if ( result.rate != 0.0f && cl_showMouseRate->integer ) {
		Com_Printf( "%f : %f\n", result.rate, result.accel );
	}
	if ( !result.moved ) {
		return;
	}

	aliceCameraOffset[0] = fnql::input::FiniteOr(
		aliceCameraOffset[0] + result.cameraPitch, aliceCameraOffset[0] );
	aliceCameraOffset[1] = fnql::input::FiniteOr(
		aliceCameraOffset[1] + result.cameraYaw, aliceCameraOffset[1] );

	CL_AddViewAngleDelta( YAW, result.yaw );
	CL_AddViewAngleDelta( PITCH, result.pitch );
	cmd->forwardmove = static_cast<signed char>( result.move.forward );
	cmd->rightmove = static_cast<signed char>( result.move.right );
	cmd->upmove = static_cast<signed char>( result.move.up );
}


/*
==============
CL_CmdButtons
==============
*/
static void CL_CmdButtons( usercmd_t *cmd ) {
	const int catcher = Key_GetCatcher();
	const bool gameplayInputCaptured = fnql::input::CatcherBlocksGameplayInput(
		catcher, KEYCATCH_RETAIL_MOUSEPASS );

	//
	// figure button bits
	// send a button bit even if the key was pressed and released in
	// less than a frame
	//
	// Holomatch and ET have seven action buttons; Elite Force SP has eight.
	// The Jedi engines read fifteen and set 0x100 for any key, Raven's
	// BUTTON_ANY, where Quake III's 2048 is their force drain (CL_CmdButtons
	// jamp.exe 1.01 0x419e00 and jk2mp.exe 1.02a 0x407660).
	const bool jedi = Com_GameIsJKAMP() || Com_GameIsJK2MP();
	const std::size_t buttonCount = Com_GameIsWolfET() ? FNTECH3_WOLFET_BUTTON_COUNT :
		Com_GameIsSTVEFMP() ? FNTECH3_STVEF_MP_BUTTON_COUNT :
		Com_GameIsSTVEFSP() ? FNTECH3_STVEF_SP_BUTTON_COUNT :
		jedi ? kJediButtonCount : in_buttons.size();
	for ( std::size_t i = 0; i < in_buttons.size(); i++ ) {
		if ( i < buttonCount && ( in_buttons[i].active || in_buttons[i].wasPressed ) ) {
			cmd->buttons |= 1 << static_cast<int>( i );
		}
		in_buttons[i].wasPressed = false;
	}
	if ( Com_GameIsRTCW() || Com_GameIsWolfET() ) {
		for ( std::size_t i = 0; i < in_rtcwButtons.size(); ++i ) {
			const bool pressed = in_rtcwButtons[i].active || in_rtcwButtons[i].wasPressed;
			if ( i < 8 && pressed ) cmd->rtcw.wbuttons |= 1u << i;
			if ( i == 8 && Com_GameIsRTCW() ) cmd->rtcw.wolfkick = pressed ? 1 : 0;
			in_rtcwButtons[i].wasPressed = false;
		}
	}

	// BUTTON_TALK makes retail game code discard movement.  The retail
	// mouse-pass catcher used by held HUD overlays must remain transparent.
	if ( gameplayInputCaptured ) {
		cmd->buttons |= BUTTON_TALK;
	}

	// allow the game to know if any key at all is
	// currently pressed, even if it isn't bound to anything.  Retail Quake
	// Live moved it to 0x1000: its 0x0800 asks the spectator to stop
	// following, so every physical key press (a +scores key, say) left
	// follow mode (FnQL issue #5).
	if ( anykeydown && !gameplayInputCaptured ) {
		cmd->buttons |= Com_GameIsQuakeLive() ? FNTECH3_QL_BUTTON_ANY :
			Com_GameIsWolfET() ? FNTECH3_WOLFET_BUTTON_ANY :
			Com_GameIsRTCW() ? FNTECH3_RTCW_BUTTON_ANY :
			Com_GameIsSTVEFMP() ? FNTECH3_STVEF_MP_BUTTON_ANY :
			Com_GameIsSTVEFSP() ? FNTECH3_STVEF_SP_BUTTON_ANY :
			jedi ? kJediButtonAny : BUTTON_ANY;
	}
}


/*
==============
CL_MOHAACmdButtons

Medal of Honor's command bits (OpenMoHAA CL_CmdButtons): the first fifteen
buttons as pressed; talk (bit 6) while a menu or the console holds the keys;
run (bit 2) when +speed and cl_run disagree; the client game's weapon
command in the bits it chooses; "any key" (bit 14) whenever a key is down,
and the mouse bit (15) when one is down and nothing captures input. There is
no Quake III walking bit: bit 4 is the left lean.
==============
*/
static void CL_MOHAACmdButtons( usercmd_t *cmd ) {
	const bool gameplayInputCaptured = fnql::input::CatcherBlocksGameplayInput(
		Key_GetCatcher(), KEYCATCH_RETAIL_MOUSEPASS );
	int buttons = 0;

	for ( std::size_t i = 0; i < in_buttons.size(); i++ ) {
		if ( i < 15 && ( in_buttons[i].active || in_buttons[i].wasPressed ) ) {
			buttons |= 1 << static_cast<int>( i );
		}
		in_buttons[i].wasPressed = false;
	}
	if ( gameplayInputCaptured ) {
		buttons |= 1 << 6;
	}
	if ( in_speed.active != ( cl_run->integer != 0 ) ) {
		buttons |= 1 << 2;
	}
	if ( cgvm ) {
		buttons |= CL_MOHAACGameWeaponCommandButtonBits();
	}
	if ( anykeydown ) {
		buttons |= 1 << 14;
		if ( !gameplayInputCaptured ) {
			buttons |= 1 << 15;
		}
	}
	cmd->buttons = buttons & 0xffff;
}


/*
================
CL_MOHAAKeyMove

Medal of Honor moves at full speed on every held key (OpenMoHAA CL_KeyMove);
+speed only sets the run bit. +right and +left strafe only under +strafe.
================
*/
static void CL_MOHAAKeyMove( usercmd_t *cmd ) {
	constexpr int movespeed = 127;
	int forward = 0, side = 0, up = 0;

	if ( in_strafe.active ) {
		side = CL_SafeMoveValue( side, movespeed * CL_KeyState( &in_right ) );
		side = CL_SafeMoveValue( side, -movespeed * CL_KeyState( &in_left ) );
	}
	side = CL_SafeMoveValue( side, movespeed * CL_KeyState( &in_moveright ) );
	side = CL_SafeMoveValue( side, -movespeed * CL_KeyState( &in_moveleft ) );
	up = CL_SafeMoveValue( up, movespeed * CL_KeyState( &in_up ) );
	up = CL_SafeMoveValue( up, -movespeed * CL_KeyState( &in_down ) );
	forward = CL_SafeMoveValue( forward, movespeed * CL_KeyState( &in_forward ) );
	forward = CL_SafeMoveValue( forward, -movespeed * CL_KeyState( &in_back ) );

	cmd->forwardmove = ClampCharMove( forward );
	cmd->rightmove = ClampCharMove( side );
	cmd->upmove = ClampCharMove( up );
}


/*
==============
CL_AliceCmdButtons

Alice's CL_CmdButtons (0x00428750): its seven buttons, the run bit from +speed
against cl_run, and the any-key bit while nothing captures input -- and
nothing else. Its game reads bit 6 as a movement lockout and bit 4 as holster,
so no Quake III talk or walking bit may be added here, and bit 7 is the game's
intermission exit rather than a sixteen-bit "any" flag.
==============
*/
static void CL_AliceCmdButtons( usercmd_t *cmd ) {
	const bool gameplayInputCaptured = fnql::input::CatcherBlocksGameplayInput(
		Key_GetCatcher(), KEYCATCH_RETAIL_MOUSEPASS );
	std::uint8_t pressed = 0;

	// Retail reads and clears the seven it has. The rest cannot be pressed
	// here, because +button7 and above are not registered for this title.
	for ( std::size_t i = 0; i < in_buttons.size(); i++ ) {
		if ( i < static_cast<std::size_t>( fntech3::alice::input::kCommandButtons )
			&& ( in_buttons[i].active || in_buttons[i].wasPressed ) ) {
			pressed = static_cast<std::uint8_t>( pressed | ( 1u << i ) );
		}
		in_buttons[i].wasPressed = false;
	}

	cmd->buttons = fntech3::alice::input::CommandButtons( pressed,
		in_speed.active, cl_run->integer != 0, anykeydown != 0,
		gameplayInputCaptured );
}


/*
=================
CL_ResetInputState

Ordered system-event barrier used for focus, window, and queue-overflow
recovery. Key_ClearStates is the logical-key barrier; this full barrier also
clears explicit/manual voice ownership and persistent motion state so input
sampled before it cannot affect a later frame.
=================
*/
void CL_ResetInputState( void ) {
	Key_ClearStates();
	CL_ResetVoiceInputState();

	for ( int i = 0; i < 2; ++i ) {
		cl.mouseDx[i] = 0;
		cl.mouseDy[i] = 0;
	}
	for ( int& axis : cl.joystickAxis ) {
		axis = 0;
	}
	retailMouseFilter.Reset( { cl.viewangles[YAW], cl.viewangles[PITCH] } );
}


/*
=================
CL_ResetMouseInputState

Narrow recovery for loss in a mouse-only device buffer. Releasing the mouse
range prevents a missing button-up from holding a binding, without disrupting
keyboard movement or persistent joystick axes that the failed device cannot
reconstruct. Backends that expose higher mouse buttons through K_AUX pass an
ordered source-state mask with the reset so those bindings are balanced too.
=================
*/
void CL_ResetMouseInputState( unsigned int auxiliaryKeyMask ) {
	for ( int key = K_MOUSE1; key <= K_MWHEELUP; ++key ) {
		if ( keys[key].down ) {
			CL_KeyEvent( key, qfalse, 0 );
		}
	}
	for ( unsigned int bit = 0; bit < 16; ++bit ) {
		if ( ( auxiliaryKeyMask & ( 1u << bit ) ) &&
			keys[K_AUX1 + bit].down ) {
			CL_KeyEvent( K_AUX1 + bit, qfalse, 0 );
		}
	}

	// Invalidate old commands even when the logical key is already up: its
	// deferred press may still be waiting in the command buffer.
	for ( int key = K_MOUSE1; key <= K_MWHEELUP; ++key ) {
		Key_AdvanceBindingGeneration( key );
		IN_RemoveCommandInputSource( key );
		CL_RemoveVoiceInputSource( key );
	}
	for ( unsigned int bit = 0; bit < 16; ++bit ) {
		if ( auxiliaryKeyMask & ( 1u << bit ) ) {
			const int key = K_AUX1 + static_cast<int>( bit );
			Key_AdvanceBindingGeneration( key );
			IN_RemoveCommandInputSource( key );
			CL_RemoveVoiceInputSource( key );
		}
	}

	for ( int i = 0; i < 2; ++i ) {
		cl.mouseDx[i] = 0;
		cl.mouseDy[i] = 0;
	}
	retailMouseFilter.Reset( { cl.viewangles[YAW], cl.viewangles[PITCH] } );
}


/*
=================
CL_AliceReleaseMouseButtons

Release MOUSE1 to MOUSE5 while they can still reach their bindings. Retail does
this before cursor mode goes on (0x00427ac5..0x00427ae1), because once it is on
their releases stop at the button mask and a held +attackright would stay held.
=================
*/
static void CL_AliceReleaseMouseButtons( void ) {
	for ( int key = K_MOUSE1; key <= K_MOUSE5; ++key ) {
		if ( keys[key].down ) {
			CL_KeyEvent( key, qfalse, 0 );
		}
	}
}


/*
=================
CL_AliceSetCursorMode

Alice's menus turn cursor mode on with 0x00427b00 (when a menu is pushed or
the console opens) and off with 0x00427b50 (when the last menu closes or the
in-game view activates). While it is on, a menu reads the cursor through
CL_AliceGetMouseState rather than taking relative motion.
=================
*/
void CL_AliceSetCursorMode( qboolean on ) {
	if ( on && !aliceCursorMode ) {
		CL_AliceReleaseMouseButtons();
	}
	aliceCursorMode = on != qfalse;
}


qboolean CL_AliceCursorMode( void ) {
	return Com_GameIsRitual() && aliceCursorMode ? qtrue : qfalse;
}


/*
=================
CL_AliceGetMouseState

Retail's 0x004282b0: the cursor position, and the button mask only while
cursor mode is on. Each output may be null.
=================
*/
void CL_AliceGetMouseState( int *x, int *y, int *buttons ) {
	if ( x ) {
		*x = aliceCursorX;
	}
	if ( y ) {
		*y = aliceCursorY;
	}
	if ( buttons ) {
		*buttons = aliceCursorMode ? aliceMouseButtons : 0;
	}
}


/*
=================
CL_AliceSetMousePosition

Retail's 0x004282f0: puts the cursor at a point in pixels, held to the video
size as its motion is. Heavy Metal: F.A.K.K.2's inventory moves it onto the
type or item it picks.
=================
*/
void CL_AliceSetMousePosition( int x, int y ) {
	aliceCursorX = fntech3::alice::input::CursorStep( 0, x, cls.glconfig.vidWidth );
	aliceCursorY = fntech3::alice::input::CursorStep( 0, y, cls.glconfig.vidHeight );
}


/*
=================
CL_AliceMouseButtonEvent

MOUSE1 to MOUSE5 always update the button mask (CL_KeyEvent
0x00429cf6..0x00429d2b). Returns true when cursor mode is on, in which case
the event stops there, for a press and a release alike (0x00429d31..0x00429d47).
=================
*/
qboolean CL_AliceMouseButtonEvent( int key, qboolean down ) {
	if ( key < K_MOUSE1 || key > K_MOUSE5 ) {
		return qfalse;
	}
	aliceMouseButtons = fntech3::alice::input::MouseButtonMask(
		aliceMouseButtons, key - K_MOUSE1, down != qfalse );
	return aliceCursorMode ? qtrue : qfalse;
}


/*
=================
IN_AliceToggleMouse

+togglemouse (0x00427ab0). It has no release half: retail registers no
-togglemouse, so a key bound to it forwards its release to the server as an
unknown command, as retail's does.
=================
*/
static void IN_AliceToggleMouse( void ) {
	if ( !aliceCursorMode ) {
		CL_AliceReleaseMouseButtons();
	}
	aliceCursorMode = !aliceCursorMode;
}


/*
=================
CL_AliceGetCameraOffset

Alice's client-game import 47 (0x0042a1f0). It reports whether +cameralook is
held and whether centerview asked for a reset since the last call, clears that
request, and returns the camera accumulators, which the client game keeps its
own previous copy of and differences. Retail writes both outputs without a
null check; this checks each.
=================
*/
float *QDECL CL_AliceGetCameraOffset( qboolean *lookActive, qboolean *resetView ) {
	if ( lookActive ) {
		*lookActive = in_cameralook.active ? qtrue : qfalse;
	}
	if ( resetView ) {
		*resetView = aliceCameraReset ? qtrue : qfalse;
	}
	aliceCameraReset = false;
	return aliceCameraOffset;
}


/*
==============
CL_FinishMove
==============
*/
static void CL_FinishMove( usercmd_t *cmd ) {
	int		i;

	// copy the state that the cgame is currently sending
	cmd->weapon = cl.cgameUserCmdValue;
	cmd->weaponPrimary = cl.cgameUserCmdPrimary;
	cmd->fov = cl.cgameUserCmdFov;
	if ( Com_GameIsRTCW() ) {
		cmd->rtcw.holdable = cl.cgameRTCWCommand.holdable;
		cmd->rtcw.cld = cl.cgameRTCWCommand.cld;
		cmd->rtcw.mpSetup = cl.cgameRTCWCommand.mpSetup;
		cmd->rtcw.identClient = cl.cgameRTCWCommand.identClient;
	} else if ( Com_GameIsWolfET() ) {
		// ET's doubleTap is produced by input, not by the cgame, and is left
		// to whatever this frame's movement decided.
		cmd->wolfet.flags = cl.cgameWolfETCommand.flags;
		cmd->wolfet.identClient = cl.cgameWolfETCommand.identClient;
	} else if ( Com_GameIsJKAMP() || Com_GameIsJK2MP() ) {
		// Outcast's CL_FinishMove 0x4076c0 sends the same two low bytes.
		fntech3::jka::command::selections.Publish( *cmd );
	}

	// send the current server time so the amount of movement
	// can be determined without allowing cheating
	cmd->serverTime = cl.serverTime;

	for (i=0 ; i<3 ; i++) {
		const float safeAngle = fnql::input::FiniteAngleForShort(
			fnql::input::FiniteOr( cl.viewangles[i], 0.0f ) );
		// Keep the reduced value as the next frame's accumulator. Retaining a
		// pathological finite extreme would make ordinary look deltas disappear
		// into float precision even though command serialization was safe.
		cl.viewangles[i] = safeAngle;
		cmd->angles[i] = ANGLE2SHORT( safeAngle );
	}
}


/*
=================
CL_CreateCmd
=================
*/
static usercmd_t CL_CreateCmd( void ) {
	usercmd_t	cmd{};
	vec3_t		oldAngles;
	bool		pitchLimited = false;
	CL_RendererInputSample();

	VectorCopy( cl.viewangles, oldAngles );

	// keyboard angle adjustment
	CL_AdjustAngles ();

	if ( Com_GameIsRitual() ) {
		// Alice's builder (CL_CreateCmd 0x00428800) runs the same steps in
		// the same order, each with rules of its own.
		CL_AliceCmdButtons( &cmd );
		CL_AliceKeyMove( &cmd );
		CL_AliceMouseMove( &cmd );
	} else if ( Com_GameIsMOHAA() ) {
		CL_MOHAACmdButtons( &cmd );
		CL_MOHAAKeyMove( &cmd );
		CL_MOHAAMouseMove( &cmd );
	} else {
		CL_CmdButtons( &cmd );

		// get basic movement from keyboard
		CL_KeyMove( &cmd );

		// get basic movement from mouse
		CL_MouseMove( &cmd );
	}

	// get basic movement from joystick
	CL_JoystickMove( &cmd );

	// check to make sure the angles haven't wrapped
	if ( cl.viewangles[PITCH] - oldAngles[PITCH] > 90 ) {
		cl.viewangles[PITCH] = oldAngles[PITCH] + 90;
		pitchLimited = true;
	} else if ( oldAngles[PITCH] - cl.viewangles[PITCH] > 90 ) {
		cl.viewangles[PITCH] = oldAngles[PITCH] - 90;
		pitchLimited = true;
	}

	// store out the final values
	CL_FinishMove( &cmd );

	// Mouse filtering keeps a private unfiltered base. Retain legitimate look
	// changes made after its End() step, but discard the history when the pitch
	// guard rejected an excessive sample. Translating that hidden overshoot
	// would replay it as another 90-degree step on subsequent commands.
	const fnql::input::ViewAngles finalView{
		cl.viewangles[YAW], cl.viewangles[PITCH]
	};
	if ( pitchLimited ) {
		retailMouseFilter.Reset( finalView );
	} else {
		retailMouseFilter.Synchronize( finalView );
	}

	// draw debug graphs of turning for mouse testing
	if ( cl_debugMove->integer ) {
		if ( cl_debugMove->integer == 1 ) {
			SCR_DebugGraph( fabsf( cl.viewangles[YAW] - oldAngles[YAW] ) );
		} else if ( cl_debugMove->integer == 2 ) {
			SCR_DebugGraph( fabsf( cl.viewangles[PITCH] - oldAngles[PITCH] ) );
		}
	}

	return cmd;
}


/*
=================
CL_CreateNewCommands

Create a new usercmd_t structure for this frame
=================
*/
static void CL_CreateNewCommands( void ) {
	int			cmdNum;

	// no need to create usercmds until we have a gamestate
	if ( cls.state < CA_PRIMED ) {
		CL_SuspendUsercmdInputSampling();
		return;
	}

	frame_msec = static_cast<unsigned>( com_frameTime ) - old_com_frameTime;

	// if running over 1000fps, act as if each frame is 1ms
	// prevents divisions by zero
	if ( frame_msec < 1 ) {
		frame_msec = 1;
	}

	// if running less than 5fps, truncate the extra time to prevent
	// unexpected moves after a hitch
	if ( frame_msec > 200 ) {
		frame_msec = 200;
	}
	old_com_frameTime = static_cast<unsigned>( com_frameTime );


	// A paused demo has no new simulation command to acknowledge. Keep its
	// history instead of replacing the ring with duplicates that make stock
	// Q3 cgame report a lost connection. Still sample the current input so
	// demo UI controls and the first resumed frame do not retain stale input.
	const bool pausedDemo = clc.demoplaying &&
		( ( cl_freezeDemo && cl_freezeDemo->integer ) || com_timescale->value == 0.0f );
	if ( !pausedDemo ) {
		cl.cmdNumber = fnql::net::NextCounter( cl.cmdNumber );
	}
	cmdNum = cl.cmdNumber & CMD_MASK;
	cl.cmds[cmdNum] = CL_CreateCmd();
}


/*
=================
CL_ReadyToSendPacket

Returns qfalse if we are over the maxpackets limit
and should choke back the bandwidth a bit by not sending
a packet this frame.  All the commands will still get
delivered in the next packet, but saving a header and
getting more delta compression will reduce total bandwidth.
=================
*/
static bool CL_ReadyToSendPacket( void ) {
	int		oldPacketNum;
	int		delta;

	// don't send anything if playing back a demo
	if ( clc.demoplaying || cls.state == CA_CINEMATIC ) {
		return false;
	}

	// Retail keys this pacing on its pending Steam Workshop download
	// (quakelive_steam.exe 0x4b5e7e-0x4b5eb5), which is its only download; the
	// in-band download keeps the same rule here.
	const bool downloading = *clc.downloadTempName != '\0'
		|| CL_WorkshopDownloadsActive() != qfalse;

	// If we are downloading, we send no less than 50ms between packets
	if ( downloading && cls.realtime - clc.lastPacketSentTime < 50 ) {
		return false;
	}

	// if we don't have a valid gamestate yet, only send
	// one packet a second
	if ( cls.state != CA_ACTIVE &&
		cls.state != CA_PRIMED &&
		!downloading &&
		cls.realtime - clc.lastPacketSentTime < 1000 ) {
		return false;
	}

	// send every frame for loopbacks
	if ( clc.netchan.remoteAddress.type == NA_LOOPBACK ) {
		return true;
	}

	// send every frame for LAN
	if ( cl_lanForcePackets->integer && clc.netchan.isLANAddress ) {
		return true;
	}

	oldPacketNum = (clc.netchan.outgoingSequence - 1) & PACKET_MASK;
	delta = cls.realtime - cl.outPackets[ oldPacketNum ].p_realtime;
	if ( delta < 1000 / cl_maxpackets->integer ) {
		// the accumulated commands will go out in the next packet
		return false;
	}

	return true;
}


#define RETAIL_CLIENT_MESSAGE_FLAG_VIEWANGLE_DELTA	0x20
#define RETAIL_CLIENT_MESSAGE_FLAG_CGAME_IMPORT_GUARD	0x40
#define RETAIL_CLIENT_MESSAGE_FLAG_INITIAL_HIGH_BIT	0x80
#define RETAIL_CLIENT_MESSAGE_RENDERER_NODE_MASK		0x1f
#define RETAIL_CLIENT_MESSAGE_RENDERER_NODE_LIMIT	0x20

static int cl_retailClientMessageFlags = RETAIL_CLIENT_MESSAGE_FLAG_INITIAL_HIGH_BIT;

void CL_SetRetailClientMessageViewangleDeltaFlag( void ) {
	cl_retailClientMessageFlags |= RETAIL_CLIENT_MESSAGE_FLAG_VIEWANGLE_DELTA;
}

void CL_SetRetailClientMessageCGameImportGuardFlag( void ) {
	cl_retailClientMessageFlags |= RETAIL_CLIENT_MESSAGE_FLAG_CGAME_IMPORT_GUARD;
}

void CL_SetRetailClientMessageRendererNodeCount( int nodeCount ) {
	int clampedNodeCount;

	if ( nodeCount < 0 ) {
		clampedNodeCount = 0;
	} else if ( nodeCount > RETAIL_CLIENT_MESSAGE_RENDERER_NODE_LIMIT ) {
		clampedNodeCount = RETAIL_CLIENT_MESSAGE_RENDERER_NODE_LIMIT;
	} else {
		clampedNodeCount = nodeCount;
	}

	cl_retailClientMessageFlags ^= ( cl_retailClientMessageFlags ^ clampedNodeCount ) & RETAIL_CLIENT_MESSAGE_RENDERER_NODE_MASK;
}

static qboolean CL_UseRetailClientMessageSideband( void ) {
	return clc.netchan.wireProfile == NETCHAN_WIRE_QL_RETAIL ? qtrue : qfalse;
}

static int CL_RetailClientMessageFlags( void ) {
	return cl_retailClientMessageFlags;
}


/*
===================
CL_WritePacket

Create and send the command packet to the server
Including both the reliable commands and the usercmds

During normal gameplay, a client packet will contain something like:

4	sequence number
2	qport
4	serverid
4	acknowledged sequence number
4	clc.serverCommandSequence
<optional reliable commands>
1	clc_move or clc_moveNoDelta
1	command count
<count * usercmds>

===================
*/
void CL_WritePacket( int repeat ) {
	msg_t		buf;
	std::array<byte, MAX_GAME_MSGLEN_BUF> data;
	int			i, j, n;
	usercmd_t	*cmd, *oldcmd;
	usercmd_t	nullcmd{};
	int			packetNum;
	int			oldPacketNum;
	int			count, key;

	// don't send anything if playing back a demo
	if ( clc.demoplaying || cls.state == CA_CINEMATIC ) {
		return;
	}

	oldcmd = &nullcmd;

	MSG_Init( &buf, data.data(), Netchan_MessageLimit( CL_ActiveWireProfile() ) );

	// Elite Force Holomatch writes raw bits and ends where its data ends
	// (stvoyHM.exe CL_WritePacket 0x40a660).
	const bool stvef = CL_LegacyFraming() != qfalse;
	if ( stvef ) {
		MSG_STVEFBitstream( &buf );
	} else {
		MSG_Bitstream( &buf );
	}
	// write the current serverId so the server
	// can tell if this is from the current gameState
	MSG_WriteLong( &buf, cl.serverId );

	// write the last message we received, which can
	// be used for delta compression, and is also used
	// to tell if we dropped a gamestate
	MSG_WriteLong( &buf, clc.serverMessageSequence );

	// write the last reliable message we received
	MSG_WriteLong( &buf, clc.serverCommandSequence );
	if ( CL_UseRetailClientMessageSideband() ) {
		MSG_WriteByte( &buf, CL_RetailClientMessageFlags() ^ ( clc.serverCommandSequence & 0xff ) );
	}

	// write any unacknowledged clientCommands
	std::uint32_t pendingReliable = 0;
	if ( !fnql::net::PendingCounterCount( clc.reliableSequence,
		clc.reliableAcknowledge, pendingReliable ) ||
		pendingReliable > CL_ReliableCommandLimit() ) {
		Com_Error( ERR_DROP, "CL_WritePacket: invalid reliable acknowledgement window" );
		return;
	}
	n = static_cast<int>( pendingReliable );
	for ( i = 0; i < n; i++ ) {
		const int index = fnql::net::CounterAdd( clc.reliableAcknowledge,
			static_cast<std::uint32_t>( i + 1 ) );
		MSG_WriteByte( &buf, clc_clientCommand );
		MSG_WriteLong( &buf, index );
		MSG_WriteStringForWireProfile( &buf,
			clc.reliableCommands[ index & ( CL_ReliableCommandLimit() - 1 ) ],
			clc.netchan.wireProfile );
	}

	// we want to send all the usercmds that were generated in the last
	// few packet, so even if a couple packets are dropped in a row,
	// all the cmds will make it to the server

	oldPacketNum = (clc.netchan.outgoingSequence - 1 - cl_packetdup->integer) & PACKET_MASK;
	std::uint32_t pendingCommands = 0;
	if ( !fnql::net::PendingCounterCount( cl.cmdNumber,
		cl.outPackets[ oldPacketNum ].p_cmdNumber, pendingCommands ) ) {
		Com_Error( ERR_DROP, "CL_WritePacket: invalid usercmd acknowledgement window" );
		return;
	}
	count = static_cast<int>( ( std::min )(
		pendingCommands, static_cast<std::uint32_t>( MAX_PACKET_USERCMDS ) ) );
	if ( pendingCommands > MAX_PACKET_USERCMDS ) {
		count = MAX_PACKET_USERCMDS;
		Com_Printf("MAX_PACKET_USERCMDS\n");
	}
	if ( count >= 1 ) {
		if ( cl_showSend->integer ) {
			Com_Printf( "(%i)", count );
		}

		// begin a client move command
		if ( cl_nodelta->integer || !cl.snap.valid || clc.demowaiting || clc.serverMessageSequence != cl.snap.messageNum ) {
			MSG_WriteByte( &buf, clc_moveNoDelta );
		} else {
			MSG_WriteByte( &buf, clc_move );
		}

		// write the command count
		if ( Com_GameIsSTVEFSP() ) {
			// SP acknowledges ordinals, including commands with equal times.
			MSG_WriteLong( &buf, cl.cmdNumber );
		}
		MSG_WriteByte( &buf, count );

		// Medal of Honor's move carries the player's eyes first.
		if ( clc.netchan.wireProfile == NETCHAN_WIRE_MOHAA ) {
			CL_MOHAAWriteEyeInfo( &buf );
		}

		// use the checksum feed in the key
		key = clc.checksumFeed;
		// also use the message acknowledge
		key ^= clc.serverMessageSequence;
		// also use the last acknowledged server command in the key
		key ^= clc.serverCommandHashes[
			clc.serverCommandSequence & ( CL_ReliableCommandLimit() - 1 ) ];

		// write all the commands, including the predicted command
		const int firstCommand = fnql::net::CounterSubtract(
			cl.cmdNumber, static_cast<std::uint32_t>( count - 1 ) );
		for ( i = 0 ; i < count ; i++ ) {
			j = fnql::net::CounterAdd(
				firstCommand, static_cast<std::uint32_t>( i ) ) & CMD_MASK;
			cmd = &cl.cmds[j];
			if ( clc.netchan.wireProfile == NETCHAN_WIRE_MOHAA ) {
				// and its own command record (cl_mohaa.cpp)
				CL_MOHAAWriteDeltaUsercmdKey( &buf, key, *oldcmd, *cmd );
			} else if ( !MSG_WriteDeltaUsercmdKeyForWireProfile( &buf, key,
				oldcmd, cmd, clc.netchan.wireProfile ) ) {
				Com_Error( ERR_DROP,
					"CL_WritePacket: invalid frozen wire profile" );
				return;
			}
			oldcmd = cmd;
		}
	}

	//
	// deliver the message
	//
	packetNum = clc.netchan.outgoingSequence & PACKET_MASK;
	cl.outPackets[ packetNum ].p_realtime = cls.realtime;
	cl.outPackets[ packetNum ].p_serverTime = oldcmd->serverTime;
	cl.outPackets[ packetNum ].p_cmdNumber = cl.cmdNumber;
	clc.lastPacketSentTime = cls.realtime;

	if ( cl_showSend->integer ) {
		Com_Printf( "%i ", buf.cursize );
	}

	if ( !stvef ) {
		MSG_WriteByte( &buf, clc_EOF );
	}

	if ( buf.overflowed ) {
		if ( cls.state >= CA_CONNECTED && cls.state != CA_CINEMATIC ) {
			cls.state = CA_CONNECTING; // to avoid recursive error
		}
		Com_Error( ERR_DROP, "%s: message overflowed", __func__ );
	}

	if ( repeat == 0 || clc.netchan.remoteAddress.type == NA_LOOPBACK ) {
		CL_Netchan_Transmit( &clc.netchan, &buf );
	} else {
		CL_Netchan_Enqueue( &clc.netchan, &buf, repeat + 1 );
		NET_FlushPacketQueue( 0 );
	}
}


/*
=================
CL_SendCmd

Called every frame to builds and sends a command packet to the server.
=================
*/
void CL_SendCmd( void ) {
	// don't send any message if not connected
	if ( cls.state < CA_CONNECTED ) {
		CL_SuspendUsercmdInputSampling();
		return;
	}

	// don't send commands if paused
	if ( com_sv_running->integer && sv_paused->integer && cl_paused->integer ) {
		CL_SuspendUsercmdInputSampling();
		return;
	}

	// we create commands even if a demo is playing,
	CL_CreateNewCommands();

	// Q3Test's session decides when and what to send (cl_q3test.cpp).
	if ( Com_GameIsQ3Test() ) {
		CL_Q3TestSendCmd();
		return;
	}
	// So does the IHV Test's (cl_q3ihv.cpp).
	if ( Com_GameIsQuake3IHV() ) {
		CL_Q3IHVSendCmd();
		return;
	}

	// don't send a packet if the last packet was sent too recently
	if ( !CL_ReadyToSendPacket() ) {
		if ( cl_showSend->integer ) {
			Com_Printf( ". " );
		}
		return;
	}

	CL_WritePacket( 0 );
}


/*
============
CL_InitInput
============
*/
static void CL_InputStatus_f( void ) {
	const usercmd_t &cmd = cl.cmds[cl.cmdNumber & CMD_MASK];
	Com_Printf( "input-status: profile=%s state=%d catcher=%d mouse=%d freelook=%d "
		"paused=%d/%d cmd=%d time=%d buttons=%d move=%d,%d,%d "
		"view=%.3f,%.3f,%.3f origin=%.3f,%.3f,%.3f\n",
		Com_GameProfile()->key, cls.state, Key_GetCatcher(), Cvar_VariableIntegerValue( "in_mouse" ),
		cl_freelook ? cl_freelook->integer : 0,
		cl_paused ? cl_paused->integer : 0, sv_paused ? sv_paused->integer : 0,
		cl.cmdNumber, cmd.serverTime, cmd.buttons, cmd.forwardmove, cmd.rightmove, cmd.upmove,
		cl.viewangles[0], cl.viewangles[1], cl.viewangles[2],
		cl.snap.ps.origin[0], cl.snap.ps.origin[1], cl.snap.ps.origin[2] );
}

void CL_InitInput( void ) {
	Cmd_AddCommand( "inputstatus", CL_InputStatus_f );
	// American McGee's Alice registers its input cvars under its own names,
	// defaults and flags (alice.exe CL_Init 0x0042c8a5..0x0042ca99); every
	// other profile keeps the registrations below unchanged.
	const bool alice = Com_GameIsRitual() != 0;
	// Both Elite Force engines register the key turning speeds, the speed
	// key, the packet rate, cl_run and the sensitivity archived and
	// unprotected (stvoyHM.exe 0x40f902..0x40f993, stvoy.exe
	// 0x40866d..0x408705).
	const bool eliteForce = Com_GameIsSTVEF() != 0;

	IN_AddCommandBindings();
	if ( alice ) {
		// The alt and ctrl binding commands are the key system's, registered
		// with bind before default.cfg runs (Com_InitKeyCommands).
		Cmd_AddCommand( "+togglemouse", IN_AliceToggleMouse );
	}

	cl_nodelta = Cvar_Get( "cl_nodelta", "0", 0 );
	Cvar_SetDescription( cl_nodelta, "Flag server to disable delta compression on server snapshots." );
	cl_debugMove = Cvar_Get( "cl_debugMove", "0", 0 );
	Cvar_CheckRange( cl_debugMove, "0", "2", CV_INTEGER );
	Cvar_SetDescription( cl_debugMove, "Prints a graph of view angle deltas.\n 0: Disabled\n 1: Yaw\n 2: Pitch" );

	cl_showSend = Cvar_Get( "cl_showSend", "0", CVAR_TEMP );
	Cvar_SetDescription( cl_showSend, "Prints client to server packet information." );

	// Alice archives both turning speeds and gives the speed key no flags;
	// Elite Force archives all three, and its controls menus set the key.
	cl_yawspeed = Cvar_Get( "cl_yawspeed", "140",
		alice || eliteForce ? CVAR_ARCHIVE : CVAR_ARCHIVE_ND | CVAR_CHEAT );
	Cvar_SetDescription( cl_yawspeed, "Side-to-side turning speed using keys (+left and +right)." );
	cl_pitchspeed = Cvar_Get( "cl_pitchspeed", "140",
		alice || eliteForce ? CVAR_ARCHIVE : CVAR_ARCHIVE_ND | CVAR_CHEAT );
	Cvar_SetDescription( cl_pitchspeed, "Up and down pitching speed using keys (+lookup and +lookdown)." );
	cl_anglespeedkey = Cvar_Get( "cl_anglespeedkey", "1.5",
		eliteForce ? CVAR_ARCHIVE : alice ? 0 : CVAR_CHEAT );
	Cvar_SetDescription( cl_anglespeedkey, "Set the speed that the direction keys (not mouse) change the view angle." );

	if ( alice || eliteForce ) {
		// Alice and Elite Force default to 30 and hold it to 15..100 where
		// they send (alice.exe CL_ReadyToSendPacket 0x004289c0, stvoyHM.exe
		// 0x40a5f1..0x40a614; stvoy.exe sends every frame to its own server).
		cl_maxpackets = Cvar_Get( "cl_maxpackets", "30", CVAR_ARCHIVE );
		Cvar_CheckRange( cl_maxpackets, "15", "100", CV_INTEGER );
	} else {
		cl_maxpackets = Cvar_Get( "cl_maxpackets", "125", CVAR_ARCHIVE | CVAR_CHEAT );
		Cvar_CheckRange( cl_maxpackets, "15", "125", CV_INTEGER );
	}
	Cvar_SetDescription( cl_maxpackets, "Set how many client packets are sent to the server per second, can't exceed \\com_maxFPS." );
	cl_packetdup = Cvar_Get( "cl_packetdup", "1", CVAR_ARCHIVE_ND | CVAR_CLOUD );
	Cvar_CheckRange( cl_packetdup, "0", "5", CV_INTEGER );
	Cvar_SetDescription( cl_packetdup, "Limits the number of previous client commands added in packet, helps in packet loss mitigation, increases client command packets size a bit." );

	if ( alice || Com_GameIsSTVEFSP() ) {
		// Alice registers 0 and its default.cfg sets 1; its sensitivity is 5.
		// Elite Force single player registers 0 (stvoy.exe 0x4086ef) and its
		// default.cfg leaves it, so its player walks unless +speed is held.
		cl_run = Cvar_Get( "cl_run", "0", CVAR_ARCHIVE );
		cl_sensitivity = Cvar_Get( "sensitivity", "5", CVAR_ARCHIVE );
	} else if ( eliteForce ) {
		// Holomatch runs (stvoyHM.exe 0x40f97e) with sensitivity 5.
		cl_run = Cvar_Get( "cl_run", "1", CVAR_ARCHIVE );
		cl_sensitivity = Cvar_Get( "sensitivity", "5", CVAR_ARCHIVE );
	} else if ( Com_GameIsMOHAA() ) {
		// Medal of Honor runs with sensitivity 5, both archived (OpenMoHAA's
		// CL_Init [O]; every player config in 1.00's Pak0 saves 5.000000).
		// Its Controls menu Default button resets the slider to this value.
		cl_run = Cvar_Get( "cl_run", "1", CVAR_ARCHIVE );
		cl_sensitivity = Cvar_Get( "sensitivity", "5", CVAR_ARCHIVE );
	} else {
		cl_run = Cvar_Get( "cl_run", "1", CVAR_ARCHIVE_ND );
		cl_sensitivity = Cvar_Get( "sensitivity", "2", CVAR_ARCHIVE );
	}
	Cvar_SetDescription( cl_run, "Persistent player running movement." );
	// Unbounded like every retail engine: player configs shipped with all four
	// games use values from 10 to 40.
	Cvar_CheckRange( cl_sensitivity, nullptr, nullptr, CV_FLOAT );
	Cvar_SetDescription( cl_sensitivity, "Sets base mouse sensitivity (mouse speed)." );
	Cvar_SetDescription( Cvar_Get( "cg_ignoreMouseInput", "0", CVAR_ROM ), "Read-only Quake Live cgame/UI bridge flag that blocks gameplay mouse deltas while retained overlays own input." );
	cl_mouseAccel = Cvar_Get( "cl_mouseAccel", "0",
		CVAR_ARCHIVE_ND | CVAR_PROTECTED | CVAR_CLOUD );
	Cvar_SetDescription( cl_mouseAccel, "Mouse acceleration amount. Negative values select Quake Live deceleration when the retail input style is active." );
	cl_mouseAccelDebug = Cvar_Get( "cl_mouseAccelDebug", "0", CVAR_TEMP );
	Cvar_SetDescription( cl_mouseAccelDebug, "Write bounded Quake Live mouse-transform diagnostics to mouse.log." );
	if ( alice ) {
		// Alice's name for it is plain `freelook`, which its default.cfg sets.
		cl_freelook = Cvar_Get( "freelook", "1", CVAR_ARCHIVE );
	} else {
		cl_freelook = Cvar_Get( "cl_freelook", "1",
			CVAR_ARCHIVE_ND | CVAR_PROTECTED | CVAR_CLOUD );
	}
	Cvar_SetDescription( cl_freelook, "Allow pitching or up/down look with mouse." );

	// 0: legacy mouse acceleration
	// 1: ioquake3 power implementation
	// 2: retail Quake Live CPI/acceleration/filter implementation
	cl_mouseAccelStyle = Cvar_Get( "cl_mouseAccelStyle", "2", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_mouseAccelStyle, "0", "2", CV_INTEGER );
	Cvar_SetDescription( cl_mouseAccelStyle,
		"Mouse transform profile:\n"
		" 0 - classic FnQ3/ioquake3 acceleration and delta filter\n"
		" 1 - ioquake3 power acceleration and delta filter\n"
		" 2 - retail Quake Live CPI, signed acceleration, cap, and view filter" );
	// offset for the power function (for style 1, ignored otherwise)
	// this should be set to the max rate value
	cl_mouseAccelOffset = Cvar_Get( "cl_mouseAccelOffset", "0",
		CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_CLOUD );
	Cvar_CheckRange( cl_mouseAccelOffset, "0", "50000", CV_FLOAT );
	Cvar_SetDescription( cl_mouseAccelOffset, "Acceleration rate offset used by ioquake3 power and retail Quake Live mouse profiles." );
	cl_mouseAccelPower = Cvar_Get( "cl_mouseAccelPower", "2",
		CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_CLOUD );
	Cvar_CheckRange( cl_mouseAccelPower, "0", "16", CV_FLOAT );
	Cvar_SetDescription( cl_mouseAccelPower, "Quake Live mouse acceleration exponent before the retail power-minus-one transform." );
	cl_mouseSensCap = Cvar_Get( "cl_mouseSensCap", "0", CVAR_ARCHIVE | CVAR_CLOUD );
	Cvar_CheckRange( cl_mouseSensCap, "0", "1000", CV_FLOAT );
	Cvar_SetDescription( cl_mouseSensCap, "Optional upper sensitivity cap for the retail Quake Live mouse profile; zero disables the cap." );
	cl_viewAccel = Cvar_Get( "cl_viewAccel", "1.7", CVAR_ARCHIVE | CVAR_CLOUD );
	Cvar_CheckRange( cl_viewAccel, "0", "8", CV_FLOAT );
	Cvar_SetDescription( cl_viewAccel, "Quake Live legacy joystick look acceleration exponent." );

	cl_showMouseRate = Cvar_Get( "cl_showMouseRate", "0", 0 );
	Cvar_SetDescription( cl_showMouseRate, "Prints mouse acceleration info when 'cl_mouseAccel' has a value set (rate of mouse samples per frame)." );

	m_pitch = Cvar_Get( "m_pitch", "0.022", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_pitch, "Set the up and down movement distance of the player in relation to how much the mouse moves." );
	m_yaw = Cvar_Get( "m_yaw", "0.022", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_yaw, "Set the speed at which the player's screen moves left and right while using the mouse." );
	m_forward = Cvar_Get( "m_forward", "0.25", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_forward, "Set the back and forth movement distance of the player in relation to how much the mouse moves." );
	m_side = Cvar_Get( "m_side", "0.25", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_side, "Set the strafe movement distance of the player in relation to how much the mouse moves." );
	if ( alice ) {
		m_up = Cvar_Get( "m_up", "0", CVAR_ARCHIVE );
		Cvar_SetDescription( m_up, "Set the up and down movement of the player in relation to how much the mouse moves while strafing." );
		// Retail sets this from m_pitch as it stands when the client starts,
		// without registering it (0x0042ca70..0x0042ca99).
		Cvar_Set( "m_invert_pitch", m_pitch->value < 0.0f ? "1" : "0" );
	} else {
		m_up = nullptr;
	}
#ifdef MACOS_X
	// Input is jittery on OS X w/o this
	m_filter = Cvar_Get( "m_filter", "1", CVAR_ARCHIVE_ND );
#else
	m_filter = Cvar_Get( "m_filter", "0", CVAR_ARCHIVE_ND );
#endif
	Cvar_CheckRange( m_filter, "0", "31", CV_INTEGER );
	Cvar_SetDescription( m_filter, "Mouse smoothing strength. Styles 0/1 use the legacy two-delta average; style 2 averages 1-31 completed view angles like retail Quake Live." );
	m_cpi = Cvar_Get( "m_cpi", "0", CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_CLOUD );
	Cvar_CheckRange( m_cpi, "0", "100000", CV_FLOAT );
	Cvar_SetDescription( m_cpi, "Physical mouse counts per inch for Quake Live input normalization; zero preserves count-based input." );
}


/*
============
CL_ClearInput
============
*/
void CL_ClearInput( void ) {
	Cmd_RemoveCommand( "inputstatus" );
	mouseAccelDebugLog.reset();
	mouseAccelDebugOpenFailed = false;
	retailMouseFilter.Reset();
	IN_RemoveCommandBindings();
	if ( Com_GameIsRitual() ) {
		Cmd_RemoveCommand( "+togglemouse" );
		CL_AliceShutdownKeyCommands();
		// The cursor belongs to the menus a restarted client will open again.
		// The camera accumulators are left alone: like retail's, they live for
		// the process, and the client game differences them itself.
		aliceCursorMode = false;
		aliceMouseButtons = 0;
	}
}
