/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) 2005 Stuart Dalton (badcdev@gmail.com)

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

extern "C" {
#include "../client.h"
#include "codecs/snd_codec.h"
#include "snd_local.h"
#include "snd_public.h"
#include "../../qcommon/cm_public.h"
#include "../../qcommon/jobs.h"
}

#include "../client_cpp.h"
#include "snd_rtcw.h"
#include "shared/JKAMusicPreload.h"
#include "shared/MOHAAFade.h"
#include "../../compat/jka_game_abi.h"
#include "../client_jka_sound.hpp"

#include <cstdlib>
#include <cerrno>
#include <climits>

using fnql::ToQboolean;

extern "C" {
cvar_t *s_volume;
cvar_t *s_musicVolume;
cvar_t *s_voiceVolume;
cvar_t *s_voiceStep;
cvar_t *s_doppler;
cvar_t *s_pvs;
cvar_t *s_separation;
cvar_t *s_threshold1;
cvar_t *s_threshold2;
cvar_t *s_threshold3;
cvar_t *s_threshold4;
cvar_t *s_muteWhenMinimized;
cvar_t *s_muteWhenUnfocused;
cvar_t *s_muteBackground;
cvar_t *s_announcerVolume;
cvar_t *s_backend;
cvar_t *s_backendActive;
cvar_t *s_alDevice;
cvar_t *s_alHrtf;
cvar_t *s_alHrtfId;
cvar_t *s_alOutputMode;
cvar_t *s_alDistanceModel;
cvar_t *s_alFrequency;
cvar_t *s_alSourceResampler;
cvar_t *s_alRefresh;
cvar_t *s_alMonoSources;
cvar_t *s_alStereoSources;
cvar_t *s_alOutputLimiter;
cvar_t *s_alSpatializeStereo;
}

namespace {
static soundInterface_t si;
bool jkaQuietSoundRegistration = false;
int jkaSoundListener = 0;
fntech3::audio::rtcw::Music rtcwMusic;
fntech3::audio::rtcw::MasterFade rtcwMasterFade;
struct DisabledRTCWMusicOutput {
	bool Ready() const { return false; }
	void Close( bool ) {}
	int Open( const char * ) { return 0; }
	std::int64_t Clock() const { return 0; }
	void CurrentMusic( const char *name ) { Cvar_Set( "s_currentMusic", name ); }
};
}

fntech3::audio::rtcw::Music &S_RTCWMusic() { return rtcwMusic; }
fntech3::audio::rtcw::MasterFade &S_RTCWMasterFade() { return rtcwMasterFade; }

extern "C" void S_JKASetSoundRegistrationQuiet( qboolean quiet ) {
	if ( !Com_GameIsJKAMP() )
		Com_Error( ERR_DROP, "Jedi Academy MP sound registration control requires its selected profile" );
	jkaQuietSoundRegistration = quiet != qfalse;
}

extern "C" qboolean S_SoundRegistrationWarningsEnabled( void ) {
	return !Com_GameIsJKAMP() || !jkaQuietSoundRegistration ? qtrue : qfalse;
}

// ET's master fade is its own: the other Wolfenstein profile's fade belongs to
// single player and neither may see the other's level.
static fntech3::audio::rtcw::MasterFade wolfetMasterFade;
fntech3::audio::rtcw::MasterFade &S_WolfETMasterFade() { return wolfetMasterFade; }

extern "C" int S_JKAVoiceVolume( intptr_t entity ) {
    if ( !Com_GameIsJKAMP() || entity < 0 || entity >= FNTECH3_JKA_MAX_GENTITIES )
        Com_Error( ERR_DROP, "Invalid Academy voice-volume entity/profile" );
    // Retail0x4128ea reads the entity table produced by the sound backend.
    if ( !si.Shutdown ) return 0;
    if ( !si.JKAVoiceVolume ) Com_Error( ERR_DROP, "Academy lip-sync interface is unavailable" );
    return si.JKAVoiceVolume( static_cast<int>(entity) );
}

extern "C" int S_RTCWVoiceAmplitude( intptr_t entity ) {
	if ( !Com_GameIsRTCW() || entity < INT_MIN || entity > INT_MAX )
		Com_Error( ERR_DROP, "Invalid RTCW voice-amplitude request" );
	/* TALKANIM is disabled in original MP. SP's table stays zero when the
	 * sound system is absent; use the actual interface, not a mutable cvar. */
	if ( Com_GameIsRTCWMP() ) return 0;
	if ( entity < 0 ) Com_Error( ERR_DROP, "Invalid RTCW voice-amplitude entity" );
	if ( entity >= 128 || !si.Shutdown ) return 0;
	if ( !si.RTCWVoiceAmplitude ) Com_Error( ERR_DROP, "RTCW speech interface is unavailable" );
	return si.RTCWVoiceAmplitude( static_cast<int>(entity) );
}

/*
=================
S_ValidateInterface
=================
*/
static bool S_ValidSoundInterface( const soundInterface_t *s )
{
	if( !s->Shutdown ) return false;
	if( !s->StartSound ) return false;
	if( !s->StartLocalSound ) return false;
	if( !s->MarkInterfaceSound ) return false;
	if( !s->StartRTCWSound ) return false;
	if( !s->StartRTCWLocalSound ) return false;
	if( !s->StartRTCWEntityStream ) return false;
	if( !s->StopRTCWEntityStream ) return false;
	if( !s->FadeRTCWEntityStream ) return false;
	if( !s->RTCWVoiceAmplitude ) return false;
	if( !s->JKAVoiceVolume ) return false;
	if( !s->StartBackgroundTrack ) return false;
	if( !s->StartRTCWBackgroundTrack ) return false;
	if( !s->FadeRTCWBackgroundTrack ) return false;
	if( !s->FadeRTCWAllSounds ) return false;
	if( !s->StopBackgroundTrack ) return false;
	if( !s->UpdateBackgroundTrack ) return false;
	if( !s->RawSamples ) return false;
	if( !s->AddVoiceSamples ) return false;
	if( !s->StopAllSounds ) return false;
	if( !s->ClearRTCWSounds ) return false;
	if( !s->ClearLoopingSoundsFrame ) return false;
	if( !s->ClearLoopingSounds ) return false;
	if( !s->AddLoopingSound ) return false;
	if( !s->AddRTCWLoopingSound ) return false;
	if( !s->AddSTVEFAmbientLoopingSound ) return false;
	if( !s->AddJKAAmbientLoopingSound ) return false;
	if( !s->StartMOHAASound ) return false;
	if( !s->AddMOHAALoopingSound ) return false;
	if( !s->STVEFSPMouths ) return false;
	if( !s->AddRealLoopingSound ) return false;
	if( !s->StopLoopingSound ) return false;
	if( !s->Respatialize ) return false;
	if( !s->UpdateEntityPosition ) return false;
	if( !s->Update ) return false;
	if( !s->DisableSounds ) return false;
	if( !s->BeginRegistration ) return false;
	if( !s->RegisterSound ) return false;
	if( !s->ClearSoundBuffer ) return false;
	if( !s->SoundInfo ) return false;
	if( !s->SoundList ) return false;
	if( !s->AliceDevice ) return false;

	return true;
}

/*
=================
S_AliceDevice

The running backend's American McGee's Alice voices.
=================
*/
fntech3::audio::alice::sfx::Device *S_AliceDevice( void )
{
	return si.Shutdown ? si.AliceDevice : nullptr;
}

bool S_AliceBackendStarted( void )
{
	return si.Shutdown != nullptr;
}


/*
=================
S_StartSound
=================
*/
extern "C" void S_StartSound( vec3_t origin, int entnum, int entchannel, sfxHandle_t sfx )
{
	if ( Com_GameIsRTCW() ) { S_StartRTCWSound(origin, entnum, entchannel, sfx, 0); return; }
	S_StartSoundVolume( origin, entnum, entchannel, sfx, 1.0f );
}


/*
=================
S_StartSoundVolume
=================
*/
extern "C" void S_StartSoundVolume( vec3_t origin, int entnum, int entchannel, sfxHandle_t sfx, float volume )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "S_StartSoundVolume" );
#endif
	if ( Com_GameIsRitual() ) {
		// Alice's 32 voices are the engine's own; nothing else may take one.
		S_AliceStartSound( origin, entnum, entchannel, sfx, volume, -1.0f );
		return;
	}
	if( si.StartSound ) {
		si.StartSound( origin, entnum, entchannel, sfx, volume );
	}
}

extern "C" void S_StartJKASound( vec3_t origin, int entnum, int channel, sfxHandle_t sfx ) {
	if ( !Com_GameIsJKAMP() )
		Com_Error( ERR_DROP, "Academy sound requires its selected multiplayer profile" );
	// Retail 0x46ae6f compares with the last sound listener (0xd83140),
	// not the newest snapshot's player. Keep the volume on Fn's spatial path.
	const float volume = entnum == jkaSoundListener
		? fntech3::jka::sound::ListenerVolume( channel ) : 1.0f;
	S_StartSoundVolume( origin, entnum, fntech3::jka::sound::EngineChannel( channel ), sfx, volume );
}

extern "C" void S_MuteJKASound( int entnum, int channel ) {
	if ( !Com_GameIsJKAMP() )
		Com_Error( ERR_DROP, "Academy sound requires its selected multiplayer profile" );
	// Retail 0x46ac30 zeroes the voice S_PickChannel 0x46a110 would give a
	// new sound on that entity and channel: the one playing there. The
	// automatic and less-attenuated channels never replace a sound (0x46a15b),
	// and a channel with nothing playing gets another voice by retail's
	// replacement rule; Fn ends only a sound playing on that channel.
	if ( channel == fntech3::jka::sound::ChanAuto || channel == fntech3::jka::sound::ChanLessAtten ) return;
	if ( si.StopEntityChannelSound )
		si.StopEntityChannelSound( entnum, fntech3::jka::sound::EngineChannel( channel ) );
}

extern "C" void S_MuteJK2Sound( int entnum, int channel ) {
	if ( !Com_GameIsJK2MP() )
		Com_Error( ERR_DROP, "Outcast sound requires its selected multiplayer profile" );
	// Retail jk2mp.exe 0x45d200 returns for a channel below 1 and otherwise
	// silences the voice 0x45d090 finds playing on that entity and channel.
	// Outcast's channels are Quake III's, so they reach Fn untranslated.
	if ( channel < 1 ) return;
	if ( si.StopEntityChannelSound ) si.StopEntityChannelSound( entnum, channel );
}


/*
=================
S_StartLocalSound
=================
*/
extern "C" void S_StartLocalSound( sfxHandle_t sfx, int channelNum )
{
	if ( Com_GameIsRTCW() ) { S_StartRTCWLocalSound(sfx, channelNum); return; }
	S_StartLocalSoundVolume( sfx, channelNum, 1.0f );
}

extern "C" void S_StartRTCWSound( const vec3_t origin, int entity, int channel, sfxHandle_t handle, int flags ) {
	if ( !Com_GameIsRTCW() ) Com_Error(ERR_DROP, "RTCW sound requested for another game profile");
	if ( si.StartRTCWSound ) si.StartRTCWSound(origin, entity, channel, handle, flags);
}

/*
=================
Enemy Territory sound

ET's modules carry values the other Wolfenstein contract has no place for: a
volume with every one-shot, a start time with every looping sound, and a flag
saying whether a fade also stops what it faded. Each is passed through rather
than dropped, and every entry refuses a profile that is not ET so no other
profile can reach ET's behaviour.
=================
*/
static int S_WolfETVolume( int volume ) {
	// ET's modules usually submit 0..255, with 127 as their own default, but
	// ET's mixer takes any volume: one at or below zero is silent and one above
	// 255 is louder. Map speakers use both, so every value passes through; each
	// backend drops a silent sound itself.
	return volume;
}

extern "C" void S_StartWolfETSound( const vec3_t origin, int entity, int channel,
	sfxHandle_t handle, int flags, int volume ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET sound requested for another game profile" );
	if ( si.StartWolfETSound ) si.StartWolfETSound( origin, entity, channel, handle, flags, S_WolfETVolume( volume ) );
}

extern "C" void S_StartWolfETLocalSound( sfxHandle_t handle, int channel, int volume ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET local sound requested for another game profile" );
	if ( si.StartWolfETLocalSound ) si.StartWolfETLocalSound( handle, channel, S_WolfETVolume( volume ) );
}

extern "C" void S_AddWolfETLoopingSound( const vec3_t origin, const vec3_t velocity,
	int range, sfxHandle_t handle, int volume, int soundTime ) {
	if ( !Com_GameIsWolfET() || range < 0 )
		Com_Error( ERR_DROP, "Invalid ET looping sound contract" );
	if ( si.AddWolfETLoopingSound )
		si.AddWolfETLoopingSound( origin, velocity, range, handle, volume, soundTime );
}

extern "C" void S_ClearWolfETLoopingSounds( void ) {
	// ET submits its whole loop set every frame and takes no argument here.
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET loop reset requires the ET profile" );
	S_ClearLoopingSoundsFrame();
}

extern "C" void S_ClearWolfETSounds( qboolean killMusic ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET sound reset requires the ET profile" );
	S_ClearLoopingSoundsFrame();
	if ( si.ClearRTCWSounds ) si.ClearRTCWSounds( killMusic );
}

extern "C" void S_FadeWolfETAllSounds( float volume, int time, qboolean stopSounds ) {
	if ( !Com_GameIsWolfET() || !fntech3::audio::rtcw::ValidFadeVolume( volume ) )
		Com_Error( ERR_DROP, "Invalid ET master fade" );
	if ( si.FadeWolfETAllSounds ) si.FadeWolfETAllSounds( volume, time, stopSounds );
}

extern "C" void S_FadeWolfETStreamingSound( float volume, int time, int stream ) {
	if ( !Com_GameIsWolfET() || !fntech3::audio::rtcw::ValidFadeVolume( volume ) )
		Com_Error( ERR_DROP, "Invalid ET streaming fade" );
	// Stream zero is the music track; the rest are entity slots and are never
	// native pointers.
	if ( stream == 0 && si.FadeRTCWBackgroundTrack ) si.FadeRTCWBackgroundTrack( volume, time );
	else if ( stream > 0 && stream < 12 && si.FadeRTCWEntityStream ) si.FadeRTCWEntityStream( volume, time, stream );
}

extern "C" void S_StartWolfETBackgroundTrack( const char *intro, const char *loop, int fadeTime ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET music requested for another game profile" );
	if ( si.StartRTCWBackgroundTrack ) si.StartRTCWBackgroundTrack( intro, loop, fadeTime );
}

extern "C" int S_StartWolfETEntityStream( const char *intro, const char *loop, int entity,
	int channel, int attenuation ) {
	if ( !Com_GameIsWolfET() || entity >= MAX_GENTITIES )
		Com_Error( ERR_DROP, "Invalid ET streaming sound entity" );
	if ( !si.StartRTCWEntityStream ) return 0;
	si.StartRTCWEntityStream( intro, loop, entity, channel, attenuation );
	// ET's import returns a value its own client never sets, so it stays zero
	// rather than reporting a stream identity this engine does not issue.
	return 0;
}

extern "C" void S_StopWolfETEntityStream( int entity ) {
	if ( !Com_GameIsWolfET() || entity >= MAX_GENTITIES )
		Com_Error( ERR_DROP, "Invalid ET streaming sound stop" );
	if ( si.StopRTCWEntityStream ) si.StopRTCWEntityStream( entity );
}

extern "C" int S_WolfETVoiceAmplitude( int entity ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "Invalid ET voice-amplitude request" );
	if ( entity < 0 ) Com_Error( ERR_DROP, "Invalid ET voice-amplitude entity" );
	// ET declares this import but its own client leaves the table empty, so a
	// talking animation is never driven by an amplitude this engine invented.
	return 0;
}

extern "C" int S_WolfETSoundLength( sfxHandle_t handle ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET sound length requested for another game profile" );
	// ET answers -1 for a handle it does not know.
	return si.WolfETSoundLength ? si.WolfETSoundLength( handle ) : -1;
}

// Elite Force SP asks how long a sound plays, in milliseconds, and gets 0 for
// a handle it does not know (stvoy.exe S_GetSampleLengthInMilliSeconds
// 0x423520).
extern "C" int S_STVEFSoundLength( sfxHandle_t handle ) {
	if ( !Com_GameIsSTVEFSP() ) Com_Error( ERR_DROP, "Elite Force sound length requested for another game profile" );
	const int length = si.WolfETSoundLength ? si.WolfETSoundLength( handle ) : -1;
	return length < 0 ? 0 : length;
}

extern "C" int S_WolfETCurrentSoundTime( void ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET sound time requested for another game profile" );
	return si.WolfETCurrentSoundTime ? si.WolfETCurrentSoundTime() : 0;
}

extern "C" void S_StartRTCWLocalSound( sfxHandle_t handle, int channel ) {
	if ( !Com_GameIsRTCW() ) Com_Error(ERR_DROP, "RTCW local sound requested for another game profile");
	if ( si.StartRTCWLocalSound ) si.StartRTCWLocalSound(handle, channel);
}

extern "C" void S_StartRTCWEntityStream( const char *intro, const char *loop, int entity, int channel, int attenuation ) {
	if ( !Com_GameIsRTCW() || entity >= 1024 ) Com_Error( ERR_DROP, "Invalid RTCW streaming sound entity" );
	if ( si.StartRTCWEntityStream ) si.StartRTCWEntityStream( intro, loop, entity, channel, attenuation );
}

extern "C" void S_StopRTCWEntityStream( int entity ) {
	if ( !Com_GameIsRTCWSP() || entity >= 1024 ) Com_Error( ERR_DROP, "Invalid RTCW streaming sound stop" );
	if ( si.StopRTCWEntityStream ) si.StopRTCWEntityStream( entity );
}


/*
=================
S_StartLocalSoundVolume
=================
*/
extern "C" void S_StartLocalSoundVolume( sfxHandle_t sfx, int channelNum, float volume )
{
	if ( Com_GameIsRitual() ) {
		// A local sound is Alice's menu channel at the listener (0x0044ce10).
		S_AliceStartSound( nullptr, S_AliceListenerNumber(), 9, sfx, volume, -1.0f );
		return;
	}
	if( si.StartLocalSound ) {
		si.StartLocalSound( sfx, channelNum, volume );
	}
}


/*
=================
S_StartInterfaceSound

A sound a game's menus start through their local-sound import. It starts as
the profile's local sound on the channel the module names, so every channel
rule holds, and the backend plays it as interface audio whatever that channel
is: outside the level, with no room, medium or occlusion (AudioTonePolicy.h).
Jedi Academy's menus play their `play` command on the automatic channel and
Elite Force Holomatch's menus several sounds on a number past the announcer's,
which the engine's own channel rules alone would place in the level.
=================
*/
extern "C" void S_StartInterfaceSound( sfxHandle_t sfx, int channelNum, float volume )
{
	if ( si.MarkInterfaceSound ) {
		si.MarkInterfaceSound( qtrue );
	}
	if ( Com_GameIsRTCW() ) {
		// RTCW's local sounds carry no volume of their own.
		S_StartRTCWLocalSound( sfx, channelNum );
	} else {
		S_StartLocalSoundVolume( sfx, channelNum, volume );
	}
	if ( si.MarkInterfaceSound ) {
		si.MarkInterfaceSound( qfalse );
	}
}

// Enemy Territory's menus pass a volume with their sound, as its local sounds do.
extern "C" void S_StartWolfETInterfaceSound( sfxHandle_t handle, int channel, int volume ) {
	if ( !Com_GameIsWolfET() ) Com_Error( ERR_DROP, "ET menu sound requested for another game profile" );
	if ( si.MarkInterfaceSound ) si.MarkInterfaceSound( qtrue );
	S_StartWolfETLocalSound( handle, channel, volume );
	if ( si.MarkInterfaceSound ) si.MarkInterfaceSound( qfalse );
}


/*
=================
S_StartBackgroundTrack
=================
*/
extern "C" void S_StartBackgroundTrack( const char *intro, const char *loop )
{
	if ( Com_GameIsRTCWSP() ) {
		S_StartRTCWBackgroundTrack( intro, loop, 0 );
		return;
	}
	if( si.StartBackgroundTrack ) {
		si.StartBackgroundTrack( intro, loop );
	}
}

extern "C" void S_JKAStartBackgroundTrack( const char *intro, const char *loop, qboolean preloadOnly ) {
	if ( !Com_GameIsJKAMP() ) Com_Error( ERR_DROP, "Academy music requires its selected MP profile" );
	// Retail0x46ec9f returns before reading names when sound is disabled.
	if ( !si.Shutdown || !si.StartBackgroundTrack ) { S_ClearJKAMusicPreload(); return; }
	fntech3::audio::jka::music::Names names;
	const auto error=fntech3::audio::jka::music::PrepareNames(intro,loop,names);
	if ( error==fntech3::audio::jka::music::Error::DynamicSet )
		Com_Error( ERR_DROP, "Academy dynamic music sets are not served yet" );
	if ( error!=fntech3::audio::jka::music::Error::None )
		Com_Error( ERR_DROP, "Invalid Academy music filename" );
	if ( !names.intro[0] ) { S_StopBackgroundTrack(); S_ClearJKAMusicPreload(); return; }
	if ( preloadOnly ) {
		// Retail0x46f020 ends preloading with StopBackgroundTrack. Warm the
		// real Fn decoder owners without queuing them for playback.
		S_StopBackgroundTrack();
		S_CodecPreloadJKAMusic(names.intro.data(),names.loop.data());
	} else {
		S_StartBackgroundTrack(names.intro.data(),names.loop.data());
	}
}

extern "C" void S_StartRTCWBackgroundTrack( const char *intro, const char *loop, int fadeTime ) {
	if ( !Com_GameIsRTCWSP() ) Com_Error( ERR_DROP, "SP music requested for another game profile" );
	if ( si.StartRTCWBackgroundTrack ) si.StartRTCWBackgroundTrack( intro, loop, fadeTime );
	else {
		DisabledRTCWMusicOutput output;
		rtcwMusic.Start( output, intro, loop, fadeTime );
	}
}

extern "C" void S_FadeRTCWStreamingSound( float volume, int time, int stream ) {
	if ( !Com_GameIsRTCWSP() || !fntech3::audio::rtcw::ValidFadeVolume( volume ) )
		Com_Error( ERR_DROP, "Invalid RTCW streaming fade" );
	// External stream zero is music; entity slots are never native pointers.
	if ( stream == 0 && si.FadeRTCWBackgroundTrack ) si.FadeRTCWBackgroundTrack( volume, time );
	else if ( stream > 0 && stream < 12 && si.FadeRTCWEntityStream ) si.FadeRTCWEntityStream( volume, time, stream );
}

extern "C" void S_FadeRTCWAllSounds( float volume, int time ) {
	if ( !Com_GameIsRTCWSP() || !fntech3::audio::rtcw::ValidFadeVolume( volume ) )
		Com_Error( ERR_DROP, "Invalid RTCW master fade" );
	if ( si.FadeRTCWAllSounds ) si.FadeRTCWAllSounds( volume, time );
}


/*
=================
S_StartStreamSource

Hands the backend a music stream built by the caller rather than a file to
open. False, with the stream closed, when the backend cannot take one.
=================
*/
extern "C" qboolean S_StartStreamSource( snd_stream_t *stream )
{
	if ( !stream ) {
		return qfalse;
	}
	if ( !si.StartStreamSource ) {
		S_CodecCloseStream( stream );
		return qfalse;
	}
	si.StartStreamSource( stream );
	return qtrue;
}


/*
=================
S_StopBackgroundTrack
=================
*/
extern "C" void S_StopBackgroundTrack( void )
{
	if( si.StopBackgroundTrack ) {
		si.StopBackgroundTrack( );
	}
}


/*
=================
S_UpdateBackgroundTrack
=================
*/
extern "C" void S_UpdateBackgroundTrack( void )
{
	if ( si.UpdateBackgroundTrack ) {
		si.UpdateBackgroundTrack();
	}
}


/*
=================
S_RawSamples
=================
*/
extern "C" void S_RawSamples (int samples, int rate, int width, int channels,
		   const byte *data, float volume)
{
	if( si.RawSamples ) {
		si.RawSamples( samples, rate, width, channels, data, volume );
	}
}


/*
=================
S_StopAllSounds
=================
*/
extern "C" void S_StopAllSounds( void )
{
	S_AliceSoundStopAll();
	if( si.StopAllSounds ) {
		si.StopAllSounds();
	}
}


/*
=================
S_ClearLoopingSoundsFrame
=================
*/
extern "C" void S_ClearLoopingSoundsFrame( void )
{
	if ( si.ClearLoopingSoundsFrame ) {
		si.ClearLoopingSoundsFrame();
	}
}


/*
=================
S_ClearLoopingSounds
=================
*/
extern "C" void S_ClearLoopingSounds( qboolean killall )
{
	if( si.ClearLoopingSounds ) {
		si.ClearLoopingSounds( killall );
	}
}


/*
=================
S_AddLoopingSound
=================
*/
extern "C" void S_AddLoopingSound( int entityNum, const vec3_t origin,
		const vec3_t velocity, sfxHandle_t sfx )
{
	if( si.AddLoopingSound ) {
		si.AddLoopingSound( entityNum, origin, velocity, sfx );
	}
}


/*
=================
S_AddRealLoopingSound
=================
*/
extern "C" void S_AddRealLoopingSound( int entityNum, const vec3_t origin,
		const vec3_t velocity, sfxHandle_t sfx )
{
	if( si.AddRealLoopingSound ) {
		si.AddRealLoopingSound( entityNum, origin, velocity, sfx );
	}
}

extern "C" const int *S_STVEFSPMouths( void )
{
	return si.STVEFSPMouths ? si.STVEFSPMouths() : NULL;
}


extern "C" void S_StartMOHAASound( const vec3_t origin, int entnum, int entchannel, sfxHandle_t sfx,
	float volume, float minDist, float maxDist, float pitch, int mohaaChannel, qboolean streamed )
{
	if ( si.StartMOHAASound ) si.StartMOHAASound( origin, entnum, entchannel, sfx, volume, minDist, maxDist, pitch, mohaaChannel, streamed );
}

extern "C" void S_StopMOHAASound( int entnum, int mohaaChannel )
{
	if ( si.StopMOHAASound ) si.StopMOHAASound( entnum, mohaaChannel );
}

extern "C" void S_AddMOHAALoopingSound( int slot, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx,
	float volume, float minDist, float maxDist, float pitch )
{
	if ( si.AddMOHAALoopingSound ) si.AddMOHAALoopingSound( slot, origin, velocity, sfx, volume, minDist, maxDist, pitch );
}

/* Medal of Honor's room: the EAX environment and level its client game
 * names from the player state (import 65, S_SetReverb), which a level's
 * script sets for a place (OpenMoHAA cg_snapshot.c, reference only). */
static int mohaaReverbType;
static float mohaaReverbLevel;
static cvar_t *s_mohaaReverb;

extern "C" void S_MOHAASetReverb( int type, float level )
{
	if ( type != mohaaReverbType || level != mohaaReverbLevel ) {
		Com_DPrintf( "Medal of Honor room: environment %i at level %.2f\n", type, static_cast<double>( level ) );
	}
	mohaaReverbType = type;
	mohaaReverbLevel = level;
}

/* True while the named room is one to play: a known environment at a level
 * above 0, with s_reverb letting it replace the engine's own room. */
bool S_MOHAANamedRoom( int *type, float *level )
{
	if ( type ) *type = mohaaReverbType;
	if ( level ) *level = mohaaReverbLevel;
	return Com_GameIsMOHAA() && s_mohaaReverb && s_mohaaReverb->integer != 0 && mohaaReverbLevel > 0.0f
		&& mohaaReverbType >= 0 && mohaaReverbType < 26;
}

/* Medal of Honor's `fadesound` (shared/MOHAAFade.h), timed on the client's
 * real clock as 2015's engine times it; both backends scale their whole mix,
 * music included, by its gain. */
static fntech3::audio::mohaa::Fade mohaaFade;

extern "C" void S_MOHAAFadeSound( float ms )
{
	if ( !Com_GameIsMOHAA() ) {
		return;
	}
	if ( ms > 0.0f || mohaaFade.Active() ) {
		Com_DPrintf( "Medal of Honor sound fade: %.2f ms\n", static_cast<double>( ms ) );
	}
	mohaaFade.Start( ms, cls.realtime );
}

extern "C" float S_MOHAAFadeGain( void )
{
	return Com_GameIsMOHAA() ? mohaaFade.Gain( cls.realtime ) : 1.0f;
}

extern "C" void S_AddSTVEFAmbientLoopingSound( const vec3_t origin, sfxHandle_t sfx, int volume )
{
	if ( si.AddSTVEFAmbientLoopingSound ) si.AddSTVEFAmbientLoopingSound( origin, sfx, volume );
}

extern "C" void S_AddJKAAmbientLoopingSound( const vec3_t origin, sfxHandle_t sfx, int volume )
{
	if ( !Com_GameIsJKAMP() ) Com_Error( ERR_DROP, "Academy ambient loops require the jka-mp profile" );
	if ( si.AddJKAAmbientLoopingSound ) si.AddJKAAmbientLoopingSound( origin, sfx, volume );
}


extern "C" void S_AddRTCWLoopingSound( const vec3_t origin, const vec3_t velocity,
	int range, sfxHandle_t sfx, int volume ) {
	if ( !Com_GameIsRTCW() || range < 0 )
		Com_Error( ERR_DROP, "Invalid RTCW looping sound contract" );
	if ( si.AddRTCWLoopingSound ) si.AddRTCWLoopingSound( origin, velocity, range, sfx, volume );
}

extern "C" void S_ClearRTCWLoopingSounds( int mode ) {
	if ( !Com_GameIsRTCWSP() ) Com_Error( ERR_DROP, "RTCW sound reset requires the SP profile" );
	S_ClearLoopingSoundsFrame();
	if ( si.ClearRTCWSounds && (mode == 1 || mode == 2) ) si.ClearRTCWSounds(mode == 2 ? qtrue : qfalse);
}


/*
=================
S_StopLoopingSound
=================
*/
extern "C" void S_StopLoopingSound( int entityNum )
{
	if( si.StopLoopingSound ) {
		si.StopLoopingSound( entityNum );
	}
}


/*
=================
S_MutedByWindowState

One owner for the focus/minimize mute decision shared by every backend.
Retail s_muteBackground 0 keeps audio playing in the background outright.
=================
*/
extern "C" qboolean S_MutedByWindowState( void )
{
	if ( s_muteBackground != nullptr && !s_muteBackground->integer ) {
		return qfalse;
	}
	if ( gw_minimized ) {
		return ( s_muteWhenMinimized != nullptr && s_muteWhenMinimized->integer ) ? qtrue : qfalse;
	}
	if ( !gw_active ) {
		return ( s_muteWhenUnfocused != nullptr && s_muteWhenUnfocused->integer ) ? qtrue : qfalse;
	}
	return qfalse;
}


/*
=================
S_Respatialize
=================
*/
extern "C" void S_Respatialize( int entityNum, const vec3_t origin,
		vec3_t axis[3], int inwater )
{
	if ( Com_GameIsJKAMP() ) jkaSoundListener = entityNum;
	if( si.Respatialize ) {
		si.Respatialize( entityNum, origin, axis, inwater );
	}
}


/*
=================
S_UpdateEntityPosition
=================
*/
extern "C" void S_UpdateEntityPosition( int entityNum, const vec3_t origin )
{
	if( si.UpdateEntityPosition ) {
		si.UpdateEntityPosition( entityNum, origin );
	}
}


/*
=================
S_Update
=================
*/
extern "C" void S_Update( int msec )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "S_Update" );
#endif
	// Alice's pause, fade, s_volume and loop reaping come before the mix.
	S_AliceSoundUpdate();
	if ( si.Update ) {
		si.Update( msec );
	}
	if ( Com_GameIsSTVEFSP() ) {
		// Elite Force SP's game reads how wide a mouth each entity holds from
		// an array the engine fills as it plays (stvoy.exe 0x421480).
		SV_STVEFSPVoiceVolumes( S_STVEFSPMouths() );
	}
	if ( Com_GameIsRitual() ) {
		S_AliceMusicUpdate();
	}
}


/*
=================
S_DisableSounds
=================
*/
extern "C" void S_DisableSounds( void )
{
	Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );
	S_AliceSoundStopAll();
	if( si.DisableSounds ) {
		si.DisableSounds();
	}
}


/*
=================
S_BeginRegistration
=================
*/
extern "C" void S_BeginRegistration( void )
{
	if ( si.BeginRegistration ) {
		si.BeginRegistration();
	}
	if ( si.Shutdown ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_SOUND );
	}
}


/*
=================
S_RegisterSound
=================
*/
extern "C" sfxHandle_t	S_RegisterSound( const char *sample, qboolean compressed )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "S_RegisterSound" );
#endif
	if ( !sample || !*sample ) {
		Com_Printf( "NULL sound\n" );
		return 0;
	}

	if( si.RegisterSound ) {
		return si.RegisterSound( sample, compressed );
	} else {
		return 0;
	}
}


/*
=================
S_ClearSoundBuffer
=================
*/
extern "C" void S_ClearSoundBuffer( void )
{
	if( si.ClearSoundBuffer ) {
		si.ClearSoundBuffer();
	}
}


/*
=================
S_SoundInfo
=================
*/
static void S_SoundInfo( void )
{
	if( si.SoundInfo ) {
		si.SoundInfo();
		return;
	}

	Com_Printf( "----- Sound Info -----\n" );
	Com_Printf( "No sound backend is active.\n" );
	Com_Printf( "Configured backend: %s\n",
		s_backend != nullptr ? s_backend->string : "not initialized" );
	Com_Printf( "s_initsound: %s\n",
		Cvar_VariableIntegerValue( "s_initsound" ) ? "enabled" : "disabled" );
	Com_Printf( "Master volume: %.2f\n", s_volume != nullptr ? s_volume->value : 0.0f );
	Com_Printf( "Run snd_restart after correcting the device or sound settings.\n" );
	Com_Printf( "----------------------\n" );
}


/*
=================
S_SoundList
=================
*/
static void S_SoundList( void )
{
	if( si.SoundList ) {
		si.SoundList();
	}
}

/*
=================
S_AddVoiceSamples
=================
*/
extern "C" void S_AddVoiceSamples( int clientNum, int samples, int rate, const short *data )
{
	if ( clientNum < 0 || clientNum >= MAX_CLIENTS || samples <= 0 ||
		rate < 8000 || rate > 192000 || data == nullptr ) {
		return;
	}

	if ( si.AddVoiceSamples ) {
		si.AddVoiceSamples( clientNum, samples, rate, data );
	}
}

/*
=================
S_OriginInPVS

Retail s_pvs is fail-open when collision data is unavailable. This preserves
menu/cinematic audio and custom-map robustness while retaining the opt-in QL
visibility cull once a valid world is loaded.
=================
*/
extern "C" qboolean S_OriginInPVS( const vec3_t listener, const vec3_t origin )
{
	if ( listener == nullptr || origin == nullptr || CM_NumClusters() <= 0 ) {
		return qtrue;
	}

	const int listenerCluster = CM_LeafCluster( CM_PointLeafnum( listener ) );
	const int originCluster = CM_LeafCluster( CM_PointLeafnum( origin ) );
	const int clusterCount = CM_NumClusters();
	if ( listenerCluster < 0 || listenerCluster >= clusterCount ||
		originCluster < 0 || originCluster >= clusterCount ) {
		return qtrue;
	}

	const byte *mask = CM_ClusterPVS( listenerCluster );
	if ( mask == nullptr ) {
		return qtrue;
	}

	return ( mask[originCluster >> 3] & ( 1 << ( originCluster & 7 ) ) ) ? qtrue : qfalse;
}

extern "C" qboolean S_GetSpatialAudioDebugInfo( spatialAudioDebugInfo_t *info )
{
	if ( info ) {
		*info = {};
	}

	if ( si.GetSpatialDebugInfo ) {
		return si.GetSpatialDebugInfo( info );
	}

	return qfalse;
}

static void S_AlDebugDump_f( void )
{
	if ( si.DumpSpatialDebug ) {
		si.DumpSpatialDebug();
		return;
	}

	Com_Printf( "Spatial audio debug dump unavailable for backend '%s'\n",
		( s_backendActive != nullptr ) ? s_backendActive->string : "none" );
}

static void S_AlListDevices_f( void )
{
	S_OpenAL_ListDevices();
}

static void S_AlListHrtfs_f( void )
{
	S_OpenAL_ListHrtfs();
}

static void S_AlConfigHints_f( void )
{
	S_OpenAL_ConfigHints();
}

static void S_AlRecoverDevice_f( void )
{
	bool force = false;

	if ( Cmd_Argc() > 1 ) {
		const char *arg = Cmd_Argv( 1 );
		force = ( !Q_stricmp( arg, "force" ) || !Q_stricmp( arg, "true" ) ||
			!Q_stricmp( arg, "yes" ) || std::atoi( arg ) != 0 );
	}

	S_OpenAL_RecoverDevice( ToQboolean( force ) );
}

//=============================================================================

/*
=================
S_Play_f
=================
*/
static void S_Play_f( void ) {
	int 		i;
	int			c;
	sfxHandle_t	h;

	if( !si.RegisterSound || !si.StartLocalSound ) {
		return;
	}

	c = Cmd_Argc();

	if( c < 2 ) {
		Com_Printf ("Usage: play <sound filename> [sound filename] [sound filename] ...\n");
		return;
	}

	for( i = 1; i < c; i++ ) {
		h = si.RegisterSound( Cmd_Argv(i), qfalse );

		if( h ) {
			si.StartLocalSound( h, CHAN_LOCAL_SOUND, 1.0f );
		}
	}
}


/*
=================
S_Music_f
=================
*/
static bool S_RTCWStreamInteger( int argument, int &value ) {
	const char *text = Cmd_Argv( argument );
	char *end;
	errno = 0;
	const long parsed = std::strtol( text, &end, 10 );
	if ( !*text || *end || errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX ) return false;
	value = static_cast<int>( parsed );
	return true;
}

static void S_StreamingSound_f() {
	const int count = Cmd_Argc();
	int entity = -1, channel = 0, attenuation = 0;
	if ( ( count != 2 && count != 5 && count != 6 ) || ( count >= 5 &&
		( !S_RTCWStreamInteger( 2, entity ) || !S_RTCWStreamInteger( 3, channel ) || !S_RTCWStreamInteger( 4, attenuation ) ) ) || entity >= 1024 ) {
		Com_Printf( "Usage: streamingsound <file> [entity channel attenuation [loopfile]]\n" );
		return;
	}
	S_StartRTCWEntityStream( Cmd_Argv(1), count == 6 ? Cmd_Argv(5) : nullptr, entity, channel, attenuation );
}

static void S_StopStreamingSound_f() {
	int entity;
	if ( Cmd_Argc() != 2 || !S_RTCWStreamInteger( 1, entity ) || entity >= 1024 ) {
		Com_Printf( "Usage: stopstreamingsound <entity>\n" );
		return;
	}
	S_StopRTCWEntityStream( entity );
}

static void S_Music_f( void ) {
	int		c;

	if( !si.StartBackgroundTrack && !Com_GameIsRTCWSP() ) {
		return;
	}

	c = Cmd_Argc();

	if ( c == 2 ) {
		S_StartBackgroundTrack( Cmd_Argv(1), Com_GameIsRTCW() ? Cmd_Argv(1) : nullptr );
	} else if ( c == 3 ) {
		S_StartBackgroundTrack( Cmd_Argv(1), Cmd_Argv(2) );
	} else {
		Com_Printf ("Usage: music <musicfile> [loopfile]\n");
		return;
	}

}

static void S_QueueMusic_f( void ) {
	int type = -2;
	if ( ( Cmd_Argc() != 2 && Cmd_Argc() != 3 ) || !*Cmd_Argv( 1 ) ||
		( Cmd_Argc() == 3 && !S_RTCWStreamInteger( 2, type ) ) ) {
		Com_Printf( "Usage: queuemusic <musicfile> [-1|-2]\n" );
		return;
	}
	S_StartRTCWBackgroundTrack( Cmd_Argv( 1 ), Cmd_Argv( 1 ), type == -1 ? -1 : -2 );
}


/*
=================
S_StopMusic_f
=================
*/
static void S_StopMusic_f( void )
{
	if ( !si.StopBackgroundTrack )
		return;

	si.StopBackgroundTrack();
}


//=============================================================================

/*
=================
S_Init
=================
*/
extern "C" void S_Init( void )
{
	cvar_t		*cv;
	bool		started = false;

	Com_Printf( "------ Initializing Sound ------\n" );
	if ( si.Shutdown != nullptr ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: sound initialization requested while backend '%s' is already active\n",
			s_backendActive != nullptr ? s_backendActive->string : "unknown" );
		Com_Printf( "--------------------------------\n" );
		return;
	}
	if ( Com_GameIsSTVEFSP() ) {
		// Elite Force's ambient sets hold sounds of the system being started.
		CL_STVEFSPClearAmbientSets();
	}
	if ( Com_GameIsJKAMP() ) {
		// Academy's ambient player holds sounds of the system being started.
		CL_JKAClearAmbientPlayer();
	}
	si = {};
	jkaQuietSoundRegistration = false;
	jkaSoundListener = 0;
	rtcwMusic = {};
	rtcwMasterFade = {};
	wolfetMasterFade = {};

	// American McGee's Alice ships full volume and music at 0.60
	// (alice.exe S_Init 0x0044c6f0); the other games keep the tree's own.
	const bool alice = Com_GameIsRitual() != 0;
	s_volume = Cvar_Get( "s_volume", alice ? "1.0" : "0.8", CVAR_ARCHIVE );
	Cvar_CheckRange( s_volume, "0", "2", CV_FLOAT );
	Cvar_SetDescription( s_volume, "Sets master volume for all game audio." );
	s_musicVolume = Cvar_Get( "s_musicVolume", alice ? "0.60" : "0.25", CVAR_ARCHIVE );
	Cvar_CheckRange( s_musicVolume, "0", "2", CV_FLOAT );
	Cvar_SetDescription( s_musicVolume, "Sets volume for in-game music only." );
	s_voiceVolume = Cvar_Get( "s_voiceVolume", "1.0", CVAR_ARCHIVE );
	Cvar_CheckRange( s_voiceVolume, "0", "2", CV_FLOAT );
	Cvar_SetDescription( s_voiceVolume, "Sets playback volume for remote Steam voice chat without affecting cinematics or music." );
	s_voiceStep = Cvar_Get( "s_voiceStep", "0.02", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_voiceStep, "0", "0.25", CV_FLOAT );
	Cvar_SetDescription( s_voiceStep, "Adds a small prebuffer delay to newly active remote voice lanes to reduce packet-boundary underruns." );
	s_doppler = Cvar_Get( "s_doppler", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_doppler, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_doppler, "Enables doppler effect on moving projectiles." );
	s_pvs = Cvar_Get( "s_pvs", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pvs, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_pvs, "Optionally culls world sounds outside the listener's BSP visibility set, matching retail QL's compatibility control." );
	s_muteWhenUnfocused = Cvar_Get( "s_muteWhenUnfocused", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( s_muteWhenUnfocused, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_muteWhenUnfocused, "Mutes all audio while game window is unfocused." );
	s_muteWhenMinimized = Cvar_Get( "s_muteWhenMinimized", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( s_muteWhenMinimized, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_muteWhenMinimized, "Mutes all audio while game is minimized." );
	// Retail registers s_muteBackground "1" (flags 0x21) when it creates its
	// DirectSound buffer and requests DSBCAPS_GLOBALFOCUS only while it is 0
	// (quakelive_steam.exe 0x4efd99, 0x4efed2), so 0 keeps audio playing in
	// the background. Apply it live instead of latching it to a snd_restart,
	// as the master switch above the two finer controls.
	s_muteBackground = Cvar_Get( "s_muteBackground", "1", CVAR_ARCHIVE );
	Cvar_CheckRange( s_muteBackground, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_muteBackground, "Quake Live background mute switch. 0 keeps audio playing while the game window is unfocused or minimized; 1 defers to s_muteWhenUnfocused and s_muteWhenMinimized." );
	// Retail QL registers s_announcerVolume "1.0" bounded to [0, 2] with flags
	// 0x81801 during sound init (0x4db8a9) so the settings UI can edit it
	// before cgame loads. cgame owns its use: it passes the value as the
	// volume of import 40 (S_StartLocalSoundVolume) on the announcer channel.
	if ( Com_GameIsQuakeLive() ) {
		s_announcerVolume = Cvar_Get( "s_announcerVolume", "1.0",
			CVAR_ARCHIVE | CVAR_PROTECTED | CVAR_CLOUD );
		Cvar_CheckRange( s_announcerVolume, "0", "2", CV_FLOAT );
		Cvar_SetDescription( s_announcerVolume, "Quake Live announcer volume, applied by cgame to announcer sounds." );
	} else {
		s_announcerVolume = nullptr;
	}
	s_backend = Cvar_Get( "s_backend", "openal", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_backend, "Selects the sound backend to initialize.\n"
		"Available backends:\n"
		"  " S_COLOR_CYAN "openal" S_COLOR_WHITE " - default client backend with OpenAL spatial audio\n"
		"  " S_COLOR_CYAN "legacy" S_COLOR_WHITE " - original software mixer and platform device fallback\n" );
	s_backendActive = Cvar_Get( "s_backendActive", "none", CVAR_ROM );
	Cvar_SetDescription( s_backendActive, "Reports the currently active sound backend." );
	if ( Com_GameIsRTCW() || Com_GameIsWolfET() ) {
		cv = Cvar_Get( "s_defaultsound", "0", CVAR_ARCHIVE );
		Cvar_SetDescription( cv, "Play the Wolfenstein diagnostic placeholder for missing sounds; otherwise keep it silent. Requires snd_restart." );
	}
	if ( Com_GameIsJKASP() || Com_GameIsJKAMP() ) {
		// Registered as both retail S_Inits register it (jamp.exe 0x4695cb,
		// jasp.exe 0x425a2f); the setup menus write it in lower case.
		cv = Cvar_Get( "s_language", "english", CVAR_ARCHIVE | CVAR_NORESTART );
		Cvar_SetDescription( cv, "Jedi Academy voice language: deutsch, francais or espanol plays the German, French or Spanish voices (sound/chr_d, sound/chr_f, sound/chr_e) where the game has them, anything else the English ones. Applies to sounds loaded afterwards; snd_restart reloads them." );
	}
	if ( Com_GameIsSTVEF() ) {
		// Registered as retail S_Init registers it (stvoyHM.exe 0x429b46).
		cv = Cvar_Get( "s_language", "", CVAR_ARCHIVE | CVAR_NORESTART );
		Cvar_SetDescription( cv, "Elite Force voice language: DEUTSCH plays the German voices (sound/vox_d) where the game has them. Applies to sounds loaded afterwards." );
		// Both of Elite Force's executables register this one and spread the
		// two channels by it (stvoy.exe 0x41fad2, stvoyHM.exe 0x429ab7); a
		// half, its default, is the spread the engine has of its own.
		s_separation = Cvar_Get( "s_separation", "0.5", CVAR_ARCHIVE );
		Cvar_SetDescription( s_separation, "How far apart Elite Force places the left and right channels:\n"
			"  0 - a sound is heard only on the side it comes from\n"
			"  0.5 - default, the engine's own spread\n"
			"  1 - both channels hear every sound alike" );
	}
	if ( Com_GameIsJK2() ) {
		// Registered as both retail S_Inits register it (jk2mp.exe 0x45ca1a,
		// jk2sp.exe 0x423350); the setup menus write it in lower case.
		cv = Cvar_Get( "s_language", "english", CVAR_ARCHIVE | CVAR_NORESTART );
		Cvar_SetDescription( cv, "Jedi Outcast voice language: deutsch or francais plays the German or French voices (sound/chr_d, sound/chr_f) where the game has them, anything else the English ones. Applies to sounds loaded afterwards; snd_restart reloads them." );
	}
	if ( alice ) {
		// Retail registers it at 0.3 and spreads only its two-dimensional
		// dialog voices by it (alice.exe 0x0044c756, 0x004724a0).
		s_separation = Cvar_Get( "s_separation", "0.3", CVAR_ARCHIVE );
		Cvar_SetDescription( s_separation, "How far apart American McGee's Alice places the left and right channels of its two-dimensional dialog sounds:\n"
			"  0 - a sound is heard only on the side it comes from\n"
			"  0.3 - default\n"
			"  1 - both channels hear every sound alike" );
	}
	if ( Com_GameIsSTVEFSP() || Com_GameIsJKAMP() ) {
		// Raven compares these in order to choose a speech animation frame.
		// Academy registration is measured at jamp.exe 0x469563..0x4695c6.
		s_threshold1 = Cvar_Get( "s_threshold1", "0.5", 0 );
		s_threshold2 = Cvar_Get( "s_threshold2", "4.0", 0 );
		s_threshold3 = Cvar_Get( "s_threshold3", "7.0", 0 );
		s_threshold4 = Cvar_Get( "s_threshold4", "8.0", 0 );
		Cvar_SetDescription( s_threshold1, "How loud a voice must be before the speaker's mouth opens at all, against the loudest the sound itself reaches." );
		Cvar_SetDescription( s_threshold2, "How loud a voice must be for the speaker's mouth to open past its narrowest." );
		Cvar_SetDescription( s_threshold3, "How loud a voice must be for the speaker's mouth to open wider still." );
		Cvar_SetDescription( s_threshold4, "How loud a voice must be for the speaker's mouth to open its widest." );
	}
	if ( Com_GameIsJKAMP() ) {
		Cvar_Get("s_mp3overhead","31756",CVAR_ARCHIVE);
	}
	if ( Com_GameIsMOHAA() ) {
		s_mohaaReverb = Cvar_Get( "s_reverb", "1", CVAR_ARCHIVE );
		Cvar_CheckRange( s_mohaaReverb, "0", "1", CV_INTEGER );
		Cvar_SetDescription( s_mohaaReverb, "Lets the room a Medal of Honor level's script names -- an EAX "
			"environment and level -- replace the OpenAL backend's own room from the map's audio zones or the "
			"traced room. The room reverb itself follows s_alReverb." );
	}
	s_alDevice = Cvar_Get( "s_alDevice", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alDevice, "Selects the OpenAL playback device when s_backend is set to openal.\n"
		"Leave blank to use the system default device." );
	s_alHrtf = Cvar_Get( "s_alHrtf", "auto", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alHrtf, "Requests OpenAL Soft HRTF rendering for stereo/headphone output. Requires snd_restart.\n"
		"Available values:\n"
		"  " S_COLOR_CYAN "auto" S_COLOR_WHITE " - let OpenAL decide based on device/output\n"
		"  " S_COLOR_CYAN "on" S_COLOR_WHITE " - request HRTF and report if the device denies it\n"
		"  " S_COLOR_CYAN "off" S_COLOR_WHITE " - request non-HRTF rendering" );
	s_alHrtfId = Cvar_Get( "s_alHrtfId", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alHrtfId, "Preferred OpenAL Soft HRTF name or numeric index. Leave blank for the device default. Requires snd_restart." );
	s_alOutputMode = Cvar_Get( "s_alOutputMode", "auto", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alOutputMode, "Requests the OpenAL Soft output mode. Requires snd_restart.\n"
		"Available values: auto, headphones, speakers, surround, quad, 5.1, 6.1, 7.1." );
	s_alDistanceModel = Cvar_Get( "s_alDistanceModel", "inverse_clamped", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alDistanceModel, "Requests the OpenAL distance attenuation model for world sounds. Requires snd_restart.\n"
		"Available values: none, inverse, inverse_clamped, linear, linear_clamped, exponent, exponent_clamped." );
	s_alFrequency = Cvar_Get( "s_alFrequency", "48000", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alFrequency, "8000", "192000", CV_INTEGER );
	Cvar_SetDescription( s_alFrequency, "Requests the OpenAL mix frequency in Hz. Requires snd_restart." );
	s_alSourceResampler = Cvar_Get( "s_alSourceResampler", "balanced", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_alSourceResampler, "Selects band-limited OpenAL source conversion when supported. Requires snd_restart.\n"
		"Available values: fast (smallest sinc), balanced (up to 24 taps), best (largest sinc), library (OpenAL default).\n"
		"s_info reports the selected filter or library fallback." );
	s_alRefresh = Cvar_Get( "s_alRefresh", "100", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alRefresh, "20", "1000", CV_INTEGER );
	Cvar_SetDescription( s_alRefresh, "Requests the OpenAL context refresh rate in Hz. Requires snd_restart." );
	s_alMonoSources = Cvar_Get( "s_alMonoSources", "64", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alMonoSources, "16", "256", CV_INTEGER );
	Cvar_SetDescription( s_alMonoSources, "Requests the number of OpenAL mono/3D source slots. Requires snd_restart." );
	s_alStereoSources = Cvar_Get( "s_alStereoSources", "8", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alStereoSources, "0", "64", CV_INTEGER );
	Cvar_SetDescription( s_alStereoSources, "Requests the number of OpenAL stereo source slots. Requires snd_restart." );
	s_alOutputLimiter = Cvar_Get( "s_alOutputLimiter", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alOutputLimiter, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_alOutputLimiter, "Requests OpenAL Soft output limiting when the device supports it. Requires snd_restart." );
	s_alSpatializeStereo = Cvar_Get( "s_alSpatializeStereo", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_alSpatializeStereo, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_alSpatializeStereo, "Allows two-channel world samples to use OpenAL positional routing instead of the authored direct path. Requires snd_restart." );
	Cvar_Set( "s_backendActive", "none" );

	cv = Cvar_Get( "s_initsound", "1", 0 );
	Cvar_SetDescription( cv, "Whether or not to startup the sound system." );
	if ( !cv->integer ) {
		Com_Printf( "Sound disabled by s_initsound 0. Set s_initsound 1 and run snd_restart to enable it.\n" );
	} else {

		S_CodecInit();

		// Alice has its own `play`, and no music or stopmusic command at all.
		if ( !alice ) {
			Cmd_AddCommand( "play", S_Play_f );
			Cmd_AddCommand( "music", S_Music_f );
			Cmd_AddCommand( "stopmusic", S_StopMusic_f );
		}
		if ( Com_GameIsRTCWSP() ) Cmd_AddCommand( "queuemusic", S_QueueMusic_f );
		if ( Com_GameIsRTCW() ) Cmd_AddCommand( "streamingsound", S_StreamingSound_f );
		if ( Com_GameIsRTCWSP() ) Cmd_AddCommand( "stopstreamingsound", S_StopStreamingSound_f );
		Cmd_AddCommand( "s_list", S_SoundList );
		Cmd_AddCommand( "s_stop", S_StopAllSounds );
		Cmd_AddCommand( "s_info", S_SoundInfo );
		Cmd_AddCommand( "s_alDebugDump", S_AlDebugDump_f );
		Cmd_AddCommand( "s_alListDevices", S_AlListDevices_f );
		Cmd_AddCommand( "s_alListHrtfs", S_AlListHrtfs_f );
		Cmd_AddCommand( "s_alConfigHints", S_AlConfigHints_f );
		Cmd_AddCommand( "s_alRecoverDevice", S_AlRecoverDevice_f );

		if ( !started && !Q_stricmp( s_backend->string, "openal" ) ) {
			started = S_OpenAL_Init( &si );
			if ( started ) {
				Cvar_Set( "s_backendActive", "openal" );
			} else {
				Com_Printf( S_COLOR_YELLOW "WARNING: OpenAL backend failed to initialize, falling back to legacy backend.\n" );
			}
		} else if ( !started && Q_stricmp( s_backend->string, "legacy" ) != 0 ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: unknown s_backend '%s', falling back to legacy backend.\n", s_backend->string );
		}

		if ( !started ) {
			started = S_Base_Init( &si );
			if ( started ) {
				Cvar_Set( "s_backendActive", "legacy" );
			}
		}

		if ( started ) {
			if( !S_ValidSoundInterface( &si ) ) {
				Com_Error( ERR_FATAL, "Sound interface invalid" );
			}

			S_SoundInfo();
			S_AliceSoundInit();
			S_AliceRegisterCommands();
			if ( s_volume != nullptr && s_volume->value <= 0.0f ) {
				Com_Printf( S_COLOR_YELLOW "WARNING: s_volume is 0; the backend is active but all game audio is silent.\n" );
			}
			if ( S_MutedByWindowState() ) {
				Com_Printf( S_COLOR_YELLOW "WARNING: audio is currently muted by the window focus/minimize settings.\n" );
			}
			Com_Printf( "Sound initialization successful.\n" );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_SOUND );
		} else {
			si = {};
			Cvar_Set( "s_backendActive", "none" );
			Com_Printf( S_COLOR_YELLOW "WARNING: no sound backend could initialize.\n" );
			Com_Printf( S_COLOR_YELLOW "         Check the earlier OpenAL/platform-device errors, then run snd_restart.\n" );
			Com_Printf( S_COLOR_YELLOW "         You can also try s_backend legacy (or clear s_alDevice) before snd_restart.\n" );
			S_SoundInfo();
		}
	}

	Com_Printf( "--------------------------------\n");
}


/*
=================
S_Shutdown
=================
*/
extern "C" void S_Shutdown( void )
{
#ifdef JOBS_ASSERT_OWNER_THREAD
	JOBS_ASSERT_OWNER_THREAD( "S_Shutdown" );
#endif
	Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );
	jkaQuietSoundRegistration = false;
	Cmd_RemoveCommand( "streamingsound" );
	Cmd_RemoveCommand( "queuemusic" );
	Cmd_RemoveCommand( "stopstreamingsound" );
	// Alice's voices, song players and cinematic track let go of the backend
	// going away; the soundtrack itself stays, as retail's does.
	S_AliceSoundShutdown();
	if ( si.StopAllSounds ) {
		si.StopAllSounds();
	}

	if ( si.Shutdown ) {
		si.Shutdown();
	}

	si = {};
	Cvar_Set( "s_backendActive", "none" );
	rtcwMusic = {};
	rtcwMasterFade = {};
	wolfetMasterFade = {};

	Cmd_RemoveCommand( "play" );
	Cmd_RemoveCommand( "music");
	Cmd_RemoveCommand( "stopmusic");
	Cmd_RemoveCommand( "s_list" );
	Cmd_RemoveCommand( "s_stop" );
	Cmd_RemoveCommand( "s_info" );
	Cmd_RemoveCommand( "s_alDebugDump" );
	Cmd_RemoveCommand( "s_alListDevices" );
	Cmd_RemoveCommand( "s_alListHrtfs" );
	Cmd_RemoveCommand( "s_alConfigHints" );
	Cmd_RemoveCommand( "s_alRecoverDevice" );

	S_CodecShutdown();

	cls.soundStarted = qfalse;
}
