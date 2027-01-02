/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * End-to-end JOB-07 + JOB-06 integration test & real-BSP audio-tail benchmark.
 *
 * Links `code/client/audio/shared/AudioWorldQueryBatch.h` directly against the
 * REAL production JOB-06 read-only collision stack:
 *   cm_readonly.c, cm_trace.c, cm_patch.c, cm_test.c, cm_polylib.c,
 *   cm_mohaa_terrain.c, cm_mohaa_fence.c, jobs.cpp, q_math.c, q_shared.c
 *
 * Coverage:
 *   1. Bit-for-bit parity of batched AudioWorldQueryBatch (env probes +
 *      due-voice occlusion & liquid checks) via CM_WorldBoxTraceReadOnly /
 *      CM_WorldPointContentsReadOnly vs exact serial CM_BoxTrace /
 *      CM_PointContents across Q3, Raven (JKA MP liquid/occlusion masks),
 *      and MOHAA (terrain + fence), workers 0/1/2/4/8, grains 0/1/4.
 *   2. Zero mutation of serial collision globals (c_traces, c_brush_traces,
 *      c_patch_traces, c_pointcontents, cm.checkcount, CM_LastTraceShaderNum)
 *      and zero JOBS_ASSERT_OWNER_THREAD violations under worker load.
 *   3. Concurrent interleaving: 4-worker audio world batches running alongside
 *      owner-thread serial gameplay CM_BoxTrace / CM_PointContents calls.
 *   4. Map restart / scope close / scratch-pool reuse / error-quiesce cleanup.
 *   5. Optional real retail IBSP v46 parity + voice-heavy p50/p95/p99 tail
 *      benchmark (`--bsp <path.bsp>`, `--bench`, `--bench-json`).
 */

extern "C" {
#include "cm_local.h"
#include "cm_readonly.h"
#include "cm_game_contract.h"
#include "cm_patch.h"
#include "cm_mohaa_terrain.h"
#include "cm_mohaa_fence.h"
}

#include "AudioWorldQueryBatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace awb = fnql_audio_world_batch;
namespace occ = fnql_audio_occlusion;

/* =========================================================================
 * Minimal owner-guarded engine stubs (real collision modules link against
 * these; ANY forbidden call from a worker trips JOBS_ASSERT_OWNER_THREAD).
 * ========================================================================= */

extern "C" {

clipMap_t cm;
int c_pointcontents;
int c_traces;
int c_brush_traces;
int c_patch_traces;

cvar_t *cm_noAreas;
cvar_t *cm_noCurves;
cvar_t *cm_playerCurveClip;
cvar_t *cm_curveClipHack;
cvar_t *com_developer;

static comGameProfile_t g_profile;
static q3testRelease_t  g_q3testRelease;
static int              g_q3testHasRelease = 0;

static cvar_t           g_cvars[32];
static int              g_cvarCount = 0;

static cmodel_t         g_tempBoxModel;
static std::atomic<uint64_t> g_ownerViolations{ 0u };
static std::vector<void *>   g_hunkAllocations;

static void TestThreadViolationCallback( const char *iface, void *userData ) {
	(void)userData;
	g_ownerViolations.fetch_add( 1u, std::memory_order_relaxed );
	std::fprintf( stderr, "THREAD GUARD VIOLATION inside worker/kernel: %s\n",
	              iface ? iface : "<unknown>" );
}

static void TestVaViolationCallback( const char *iface ) {
	Jobs_AssertOwnerThread( iface ? iface : "va" );
}

const comGameProfile_t *Com_GameProfile( void ) {
	return &g_profile;
}

int Com_GameIsQuake3( void ) { return g_profile.id == COM_GAME_QUAKE3 ? 1 : 0; }
int Com_GameIsQuake3IHV( void ) { return g_profile.id == COM_GAME_QUAKE3_IHV ? 1 : 0; }
int Com_GameIsQuakeLive( void ) { return g_profile.id == COM_GAME_QUAKELIVE ? 1 : 0; }
int Com_GameIsRTCW( void ) { return ( g_profile.id == COM_GAME_RTCW_SP || g_profile.id == COM_GAME_RTCW_MP ) ? 1 : 0; }
int Com_GameIsRTCWSP( void ) { return g_profile.id == COM_GAME_RTCW_SP ? 1 : 0; }
int Com_GameIsRTCWMP( void ) { return g_profile.id == COM_GAME_RTCW_MP ? 1 : 0; }
int Com_GameIsWolfET( void ) { return g_profile.id == COM_GAME_WOLFET ? 1 : 0; }
int Com_GameIsSTVEF( void ) { return ( g_profile.id == COM_GAME_STVEF_SP || g_profile.id == COM_GAME_STVEF_MP ) ? 1 : 0; }
int Com_GameIsSTVEFSP( void ) { return g_profile.id == COM_GAME_STVEF_SP ? 1 : 0; }
int Com_GameIsSTVEFMP( void ) { return g_profile.id == COM_GAME_STVEF_MP ? 1 : 0; }
int Com_GameIsJKA( void ) { return ( g_profile.id == COM_GAME_JKA_SP || g_profile.id == COM_GAME_JKA_MP ) ? 1 : 0; }
int Com_GameIsJKASP( void ) { return g_profile.id == COM_GAME_JKA_SP ? 1 : 0; }
int Com_GameIsJKAMP( void ) { return g_profile.id == COM_GAME_JKA_MP ? 1 : 0; }
int Com_GameIsJK2( void ) { return ( g_profile.id == COM_GAME_JK2_SP || g_profile.id == COM_GAME_JK2_MP ) ? 1 : 0; }
int Com_GameIsJK2SP( void ) { return g_profile.id == COM_GAME_JK2_SP ? 1 : 0; }
int Com_GameIsJK2MP( void ) { return g_profile.id == COM_GAME_JK2_MP ? 1 : 0; }
int Com_GameIsAlice( void ) { return g_profile.id == COM_GAME_ALICE ? 1 : 0; }
int Com_GameIsFAKK2( void ) { return g_profile.id == COM_GAME_FAKK2 ? 1 : 0; }
int Com_GameIsRitual( void ) { return ( g_profile.id == COM_GAME_ALICE || g_profile.id == COM_GAME_FAKK2 ) ? 1 : 0; }
int Com_GameIsMOHAA( void ) { return g_profile.id == COM_GAME_MOHAA ? 1 : 0; }
int Com_GameIsQ3Test( void ) { return g_profile.id == COM_GAME_Q3TEST ? 1 : 0; }

const q3testRelease_t *Com_Q3TestRelease( void ) {
	return ( g_profile.id == COM_GAME_Q3TEST && g_q3testHasRelease ) ? &g_q3testRelease : NULL;
}

cvar_t *Cvar_Get( const char *var_name, const char *value, int flags ) {
	JOBS_ASSERT_OWNER_THREAD( "Cvar_Get" );
	for ( int i = 0; i < g_cvarCount; ++i ) {
		if ( !std::strcmp( g_cvars[i].name, var_name ) ) {
			return &g_cvars[i];
		}
	}
	if ( g_cvarCount >= (int)( sizeof( g_cvars ) / sizeof( g_cvars[0] ) ) ) {
		std::fprintf( stderr, "cvar stub overflow: %s\n", var_name );
		std::abort();
	}
	cvar_t *cv = &g_cvars[g_cvarCount++];
	std::memset( cv, 0, sizeof( *cv ) );
	cv->name = const_cast<char *>( var_name );
	cv->string = const_cast<char *>( value );
	cv->value = static_cast<float>( std::atof( value ) );
	cv->integer = std::atoi( value );
	cv->flags = flags;
	return cv;
}

void QDECL Com_Error( errorParm_t level, const char *fmt, ... ) {
	JOBS_ASSERT_OWNER_THREAD( "Com_Error" );
	(void)level;
	std::fprintf( stderr, "unexpected Com_Error: %s\n", fmt ? fmt : "" );
	std::abort();
}

void QDECL Com_Printf( const char *fmt, ... ) {
	JOBS_ASSERT_OWNER_THREAD( "Com_Printf" );
	(void)fmt;
}

void QDECL Com_DPrintf( const char *fmt, ... ) {
	JOBS_ASSERT_OWNER_THREAD( "Com_DPrintf" );
	(void)fmt;
}

#ifdef ZONE_DEBUG
void *Z_MallocDebug( int size, const char *label, const char *file, int line ) {
	JOBS_ASSERT_OWNER_THREAD( "Z_Malloc" );
	(void)label; (void)file; (void)line;
	return std::calloc( 1u, static_cast<size_t>( size > 0 ? size : 1 ) );
}
#else
void *Z_Malloc( int size ) {
	JOBS_ASSERT_OWNER_THREAD( "Z_Malloc" );
	return std::calloc( 1u, static_cast<size_t>( size > 0 ? size : 1 ) );
}
#endif

void Z_Free( void *ptr ) {
	JOBS_ASSERT_OWNER_THREAD( "Z_Free" );
	std::free( ptr );
}

#ifdef HUNK_DEBUG
void *Hunk_AllocDebug( int size, ha_pref preference, const char *label, const char *file, int line ) {
	JOBS_ASSERT_OWNER_THREAD( "Hunk_Alloc" );
	(void)preference; (void)label; (void)file; (void)line;
	void *p = std::calloc( 1u, static_cast<size_t>( size > 0 ? size : 1 ) );
	if ( p ) {
		g_hunkAllocations.push_back( p );
	}
	return p;
}
#else
void *Hunk_Alloc( int size, ha_pref preference ) {
	JOBS_ASSERT_OWNER_THREAD( "Hunk_Alloc" );
	(void)preference;
	void *p = std::calloc( 1u, static_cast<size_t>( size > 0 ? size : 1 ) );
	if ( p ) {
		g_hunkAllocations.push_back( p );
	}
	return p;
}
#endif

int FS_ReadFile( const char *qpath, void **buffer ) {
	JOBS_ASSERT_OWNER_THREAD( "FS_ReadFile" );
	(void)qpath;
	if ( buffer ) {
		*buffer = NULL;
	}
	return -1;
}

void FS_FreeFile( void *buffer ) {
	JOBS_ASSERT_OWNER_THREAD( "FS_FreeFile" );
	std::free( buffer );
}

void BotDrawDebugPolygons( void ( *drawPoly )( int color, int numPoints, float *points ), int value ) {
	JOBS_ASSERT_OWNER_THREAD( "BotDrawDebugPolygons" );
	(void)drawPoly;
	(void)value;
}

cmodel_t *CM_ClipHandleToModel( clipHandle_t handle ) {
	if ( handle >= 0 && handle < cm.numSubModels ) {
		return &cm.cmodels[handle];
	}
	if ( CM_IsTemporaryModelHandle( handle ) ) {
		return &g_tempBoxModel;
	}
	Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i", handle );
	return NULL;
}

void CM_ModelBounds( clipHandle_t model, vec3_t mins, vec3_t maxs ) {
	const cmodel_t *cmod = CM_ClipHandleToModel( model );
	VectorCopy( cmod->mins, mins );
	VectorCopy( cmod->maxs, maxs );
}

clipHandle_t CM_TempBoxModel( const vec3_t mins, const vec3_t maxs, int capsule ) {
	JOBS_ASSERT_OWNER_THREAD( "CM_TempBoxModel" );
	VectorCopy( mins, g_tempBoxModel.mins );
	VectorCopy( maxs, g_tempBoxModel.maxs );
	return CM_TemporaryModelHandle( capsule ? qtrue : qfalse );
}

} /* extern "C" */

namespace {

int g_failures = 0;

void CheckImpl( bool cond, const char *expr, int line ) {
	if ( cond ) {
		return;
	}
	std::fprintf( stderr, "FAIL line %d: %s\n", line, expr );
	++g_failures;
}

#define CHECK( expr ) CheckImpl( ( expr ), #expr, __LINE__ )

void FreeHunkAllocations() {
	for ( void *p : g_hunkAllocations ) {
		std::free( p );
	}
	g_hunkAllocations.clear();
}

void SetProfile( comGameId_t id, int handleLimit = 256 ) {
	std::memset( &g_profile, 0, sizeof( g_profile ) );
	g_profile.id = id;
	g_profile.collisionModelHandleCount = handleLimit;
	g_q3testHasRelease = 0;
}

bool FloatBitsEqual( float a, float b ) {
	uint32_t ua = 0u;
	uint32_t ub = 0u;
	std::memcpy( &ua, &a, sizeof( ua ) );
	std::memcpy( &ub, &b, sizeof( ub ) );
	return ua == ub;
}

void InitJobsWithWorkers( int workers ) {
	CM_WorldTraceReleaseScratchPool();
	Jobs_Shutdown();
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = workers;
	cfg.hardMaxWorkers = ( workers > 0 ) ? static_cast<uint32_t>( workers ) : 1u;
	CHECK( Jobs_Init( &cfg ) == JOB_INIT_OK );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND );
	CM_WorldTraceRefreshForCurrentMap();
}

/* =========================================================================
 * Production read-only adapter (mirrors AudioSystemShared.inl verbatim)
 * ========================================================================= */

struct ProductionAdapter {
	const cmWorldReadOnly_t *world = nullptr;
	cmTraceScratchPool_t    *scratchPool = nullptr;
};

awb::QueryStatus ProdTraceRay(
	const void * /*worldPtr*/,
	uint32_t workerIndex,
	const float start[3],
	const float end[3],
	int brushmask,
	awb::RayHit *outHit,
	void *opsUser ) {
	const ProductionAdapter *adapter = static_cast<const ProductionAdapter *>( opsUser );
	if ( adapter == nullptr || adapter->world == nullptr || adapter->scratchPool == nullptr || outHit == nullptr ) {
		return awb::QueryStatus::FallbackOwner;
	}
	cmTraceScratch_t *scratch = CM_WorldTracePoolGetScratch( adapter->scratchPool, workerIndex );
	if ( scratch == nullptr ) {
		return awb::QueryStatus::FallbackOwner;
	}
	trace_t trace;
	const vec3_t zero = { 0.0f, 0.0f, 0.0f };
	const cmReadOnlyStatus_t st = CM_WorldBoxTraceReadOnly(
		adapter->world, scratch, &trace, start, end, zero, zero, 0, brushmask, qfalse );
	if ( st != CM_RO_OK ) {
		return ( st == CM_RO_FALLBACK_OWNER ) ? awb::QueryStatus::FallbackOwner : awb::QueryStatus::Error;
	}
	outHit->fraction = trace.fraction;
	outHit->surfaceFlags = trace.surfaceFlags;
	outHit->allsolid = trace.allsolid ? 1u : 0u;
	outHit->startsolid = trace.startsolid ? 1u : 0u;
	return awb::QueryStatus::Ok;
}

awb::QueryStatus ProdPointContents(
	const void * /*worldPtr*/,
	uint32_t /*workerIndex*/,
	const float point[3],
	int *outContents,
	void *opsUser ) {
	const ProductionAdapter *adapter = static_cast<const ProductionAdapter *>( opsUser );
	if ( adapter == nullptr || adapter->world == nullptr || outContents == nullptr ) {
		return awb::QueryStatus::FallbackOwner;
	}
	int contents = 0;
	const cmReadOnlyStatus_t st = CM_WorldPointContentsReadOnly( adapter->world, point, 0, &contents );
	if ( st != CM_RO_OK ) {
		return ( st == CM_RO_FALLBACK_OWNER ) ? awb::QueryStatus::FallbackOwner : awb::QueryStatus::Error;
	}
	*outContents = contents;
	return awb::QueryStatus::Ok;
}

/* =========================================================================
 * Exact serial reference (mirrors AudioSystemShared.inl ProbeEnvironment,
 * EvaluateListenerEnvironment, ComputeOcclusionFactor, PointInLiquid)
 * ========================================================================= */

awb::EnvProbeResult SerialProbeEnvironment( const float origin[3], const float dir[3], int occlusionMask ) {
	awb::EnvProbeResult result;
	result.distance = awb::kEnvironmentProbeDistance;
	trace_t trace;
	vec3_t end;
	vec3_t zero = { 0.0f, 0.0f, 0.0f };
	VectorMA( origin, awb::kEnvironmentProbeDistance, dir, end );
	CM_BoxTrace( &trace, origin, end, zero, zero, 0, occlusionMask, qfalse );
	if ( trace.allsolid ) {
		result.distance = 0.0f;
		result.blocked = 1u;
		return result;
	}
	result.distance = awb::ClampFloatFinite( trace.fraction, 0.0f, 1.0f ) * awb::kEnvironmentProbeDistance;
	if ( trace.startsolid || trace.fraction < 1.0f ) {
		result.blocked = 1u;
		result.hitSky = ( ( trace.surfaceFlags & SURF_SKY ) != 0 ) ? 1u : 0u;
	}
	return result;
}

bool SerialTraceBlocked( const float listenerOrigin[3], const float sourceOrigin[3], int occlusionMask ) {
	trace_t trace;
	vec3_t zero = { 0.0f, 0.0f, 0.0f };
	CM_BoxTrace( &trace, listenerOrigin, sourceOrigin, zero, zero, 0, occlusionMask, qfalse );
	return ( trace.allsolid || trace.startsolid || trace.fraction < awb::kOcclusionRayBlockedFraction );
}

awb::VoiceQueryOutput SerialEvaluateVoice(
	const float listenerOrigin[3],
	const float sourceOrigin[3],
	int occlusionMask,
	int liquidMask,
	float strength ) {
	awb::VoiceQueryOutput out;
	out.sourceInLiquid = ( ( CM_PointContents( sourceOrigin, 0 ) & liquidMask ) != 0 ) ? 1u : 0u;

	vec3_t toSource;
	VectorSubtract( sourceOrigin, listenerOrigin, toSource );
	const float distance = VectorNormalize( toSource );
	if ( !occ::DistanceCanOcclude( distance ) ) {
		out.rawOcclusion = 0.0f;
		out.raysTraced = 0u;
		return out;
	}

	const vec3_t worldUp = { 0.0f, 0.0f, 1.0f };
	vec3_t right;
	vec3_t vertical;
	CrossProduct( toSource, worldUp, right );
	if ( VectorNormalize( right ) == 0.0f ) {
		right[0] = 1.0f;
		right[1] = 0.0f;
		right[2] = 0.0f;
	}
	CrossProduct( right, toSource, vertical );
	if ( VectorNormalize( vertical ) == 0.0f ) {
		vertical[0] = 0.0f;
		vertical[1] = 0.0f;
		vertical[2] = 1.0f;
	}

	vec3_t samplePoint;
	VectorMA( sourceOrigin, -occ::kSurfaceBias, toSource, samplePoint );
	if ( ( CM_PointContents( samplePoint, 0 ) & occlusionMask ) != 0 ) {
		VectorMA( sourceOrigin, -occ::kSurfaceEscape, toSource, samplePoint );
		if ( ( CM_PointContents( samplePoint, 0 ) & occlusionMask ) != 0 ) {
			VectorCopy( sourceOrigin, samplePoint );
		}
	}

	const bool centerBlocked = SerialTraceBlocked( listenerOrigin, samplePoint, occlusionMask );
	int blocked = centerBlocked ? 1 : 0;
	int total = 1;

	if ( occ::UsesProbeFan( distance ) ) {
		const float spread = occ::ProbeSpreadForDistance( distance );
		vec3_t shifted;
		const float *const dirs[4] = { right, right, vertical, vertical };
		const float scales[4] = { spread, -spread, spread, -spread };
		for ( int i = 0; i < 4; ++i ) {
			VectorMA( samplePoint, scales[i], dirs[i], shifted );
			if ( ( CM_PointContents( shifted, 0 ) & occlusionMask ) != 0 ) {
				continue;
			}
			++total;
			if ( SerialTraceBlocked( listenerOrigin, shifted, occlusionMask ) ) {
				++blocked;
			}
		}
	}

	out.raysTraced = static_cast<uint16_t>( total );
	out.rawOcclusion = occ::ApplyStrength( occ::OcclusionFromProbeHits( blocked, total, centerBlocked ), strength );
	return out;
}

/* =========================================================================
 * Synthetic multi-leaf clipMap_t world (brushes, Bezier patches, liquids,
 * sky ceiling, optional MOHAA terrain + fence)
 * ========================================================================= */

struct SyntheticAudioWorld {
	std::vector<dshader_t>      shaders;
	std::vector<cplane_t>       planes;
	std::vector<cbrushside_t>   brushsides;
	std::vector<cbrush_t>       brushes;
	std::vector<cNode_t>        nodes;
	std::vector<cLeaf_t>        leafs;
	std::vector<int>            leafbrushes;
	std::vector<int>            leafsurfaces;
	std::vector<cPatch_t>       patchStorage;
	std::vector<cPatch_t *>     surfaces;
	std::vector<cmodel_t>       cmodels;
	std::vector<byte>           visibility;
	std::vector<cmTerrain_t>    terrain;
	std::vector<cmTerrain_t *>  leafterrains;

	cmMOHAAFence_t                    mohaaFence{};
	std::vector<cmMOHAAFenceMask_t *> fenceShaderMasks;
	cmMOHAAFenceMask_t                fenceMask{};
	std::vector<byte>                 fenceMaskBits;
	std::vector<dsideEquationMOHAA_t> fenceEquations;
	std::vector<int>                  fenceSideEquations;

	int AddPlane( float nx, float ny, float nz, float dist ) {
		cplane_t p{};
		p.normal[0] = nx;
		p.normal[1] = ny;
		p.normal[2] = nz;
		p.dist = dist;
		p.type = static_cast<byte>( PlaneTypeForNormal( p.normal ) );
		SetPlaneSignbits( &p );
		planes.push_back( p );
		return static_cast<int>( planes.size() - 1u );
	}

	int AddAxisAlignedBrush( float minx, float miny, float minz,
	                         float maxx, float maxy, float maxz,
	                         int contents, int surfaceFlags, int shaderNum,
	                         bool addBevel = false, int backsideFlags = 0 ) {
		const int firstSide = static_cast<int>( brushsides.size() );
		const int sidePlanes[6] = {
			AddPlane( -1.0f,  0.0f,  0.0f, -minx ),
			AddPlane(  1.0f,  0.0f,  0.0f,  maxx ),
			AddPlane(  0.0f, -1.0f,  0.0f, -miny ),
			AddPlane(  0.0f,  1.0f,  0.0f,  maxy ),
			AddPlane(  0.0f,  0.0f, -1.0f, -minz ),
			AddPlane(  0.0f,  0.0f,  1.0f,  maxz )
		};
		for ( int s = 0; s < 6; ++s ) {
			cbrushside_t side{};
			side.plane = reinterpret_cast<cplane_t *>( static_cast<uintptr_t>( sidePlanes[s] ) );
			side.surfaceFlags = surfaceFlags | ( ( s == 1 ) ? backsideFlags : 0 );
			side.shaderNum = shaderNum;
			brushsides.push_back( side );
		}

		int numSides = 6;
		if ( addBevel ) {
			const float invSqrt2 = 0.7071067811865475f;
			const float midX = 0.5f * ( minx + maxx );
			const float midZ = 0.5f * ( minz + maxz );
			const float d = invSqrt2 * ( midX + maxz ) - 0.15f * ( maxx - minx );
			const int pBevel = AddPlane( invSqrt2, 0.0f, invSqrt2,
			                             d > ( invSqrt2 * ( minx + minz ) ) ? d : ( invSqrt2 * ( midX + midZ ) ) );
			cbrushside_t bside{};
			bside.plane = reinterpret_cast<cplane_t *>( static_cast<uintptr_t>( pBevel ) );
			bside.surfaceFlags = surfaceFlags;
			bside.shaderNum = shaderNum;
			brushsides.push_back( bside );
			++numSides;
		}

		cbrush_t b{};
		b.shaderNum = shaderNum;
		b.contents = contents;
		b.bounds[0][0] = minx; b.bounds[0][1] = miny; b.bounds[0][2] = minz;
		b.bounds[1][0] = maxx; b.bounds[1][1] = maxy; b.bounds[1][2] = maxz;
		b.numsides = numSides;
		b.sides = reinterpret_cast<cbrushside_t *>( static_cast<uintptr_t>( firstSide ) );
		b.checkcount = 0;
		brushes.push_back( b );
		return static_cast<int>( brushes.size() - 1u );
	}

	void Build( int gridPerAxis, comGameId_t gameId, bool includeTerrain, bool includeFence ) {
		FreeHunkAllocations();
		shaders.clear();
		planes.clear();
		brushsides.clear();
		brushes.clear();
		nodes.clear();
		leafs.clear();
		leafbrushes.clear();
		leafsurfaces.clear();
		patchStorage.clear();
		surfaces.clear();
		cmodels.clear();
		visibility.clear();
		terrain.clear();
		leafterrains.clear();
		fenceShaderMasks.clear();
		fenceMaskBits.clear();
		fenceEquations.clear();
		fenceSideEquations.clear();

		for ( int s = 0; s < 16; ++s ) {
			dshader_t sh{};
			std::snprintf( sh.shader, sizeof( sh.shader ), "textures/audio_test/mat_%d", s );
			sh.contentFlags = CONTENTS_SOLID;
			sh.surfaceFlags = ( s == 1 ) ? SURF_SKY : 0;
			shaders.push_back( sh );
		}

		const int waterBits = CM_GameHasRavenLiquids( gameId ) ? 0x4 : CONTENTS_WATER;
		const int lavaBits = CM_GameHasRavenLiquids( gameId ) ? 0x2 : CONTENTS_LAVA;

		/* Floor and sky ceiling */
		AddAxisAlignedBrush( -1024.0f, -1024.0f, -256.0f, 1024.0f, 1024.0f, -128.0f, CONTENTS_SOLID, 0, 0 );
		AddAxisAlignedBrush( -1024.0f, -1024.0f,  448.0f, 1024.0f, 1024.0f,  512.0f, CONTENTS_SOLID, SURF_SKY, 1 );

		/* Liquid pools (water + opaque lava for profile-specific mask parity) */
		AddAxisAlignedBrush( -320.0f, -320.0f, -128.0f, -64.0f, -64.0f, 48.0f, waterBits, 0, 3 );
		AddAxisAlignedBrush(  128.0f, -320.0f, -128.0f, 320.0f, -128.0f, 48.0f, lavaBits, 0, 4 );
		/* Q3 water bit brush (tests that Raven does NOT misclassify Q3 water as liquid!) */
		if ( waterBits != CONTENTS_WATER ) {
			AddAxisAlignedBrush( -320.0f, 128.0f, -128.0f, -128.0f, 320.0f, 48.0f, CONTENTS_WATER, 0, 5 );
		}

		/* Grid of pillars, partitions, and beveled obstacles */
		const float span = 1600.0f;
		const float step = span / static_cast<float>( gridPerAxis );
		for ( int gx = 0; gx < gridPerAxis; ++gx ) {
			for ( int gy = 0; gy < gridPerAxis; ++gy ) {
				const float cx = -800.0f + ( static_cast<float>( gx ) + 0.5f ) * step;
				const float cy = -800.0f + ( static_cast<float>( gy ) + 0.5f ) * step;
				const float hx = step * 0.22f;
				const float hy = step * 0.22f;
				const float topZ = 64.0f + static_cast<float>( ( gx * 37 + gy * 53 ) % 240 );
				const bool bevel = ( ( gx + gy ) % 3 == 0 );
				AddAxisAlignedBrush( cx - hx, cy - hy, -128.0f, cx + hx, cy + hy, topZ,
				                     CONTENTS_SOLID, 0, 2 + ( ( gx + gy ) % 6 ), bevel );
			}
		}

		/* Multi-leaf shared room dividers (stress visited-stamp dedup!) */
		AddAxisAlignedBrush( -640.0f, -16.0f, -128.0f, 640.0f,  16.0f, 160.0f, CONTENTS_SOLID, 0, 6, true );
		AddAxisAlignedBrush(  -16.0f, -640.0f, -128.0f, 16.0f, 640.0f, 112.0f, CONTENTS_SOLID, 0, 7 );

		int fenceFirstSide = -1;
		int fenceBrushIdx = -1;
		if ( includeFence ) {
			fenceFirstSide = static_cast<int>( brushsides.size() );
			fenceBrushIdx = AddAxisAlignedBrush( 280.0f, -128.0f, -128.0f, 296.0f, 128.0f, 128.0f,
			                                     MOHAA_CONTENTS_FENCE | CONTENTS_SOLID,
			                                     0, 8, false, MOHAA_SURF_BACKSIDE );
		}

		const int worldBrushCount = static_cast<int>( brushes.size() );

		/* Curved Bezier patches via real CM_GeneratePatchCollide */
		surfaces.resize( 4u, nullptr );
		patchStorage.resize( 2u );
		{
			vec3_t pts[9];
			for ( int j = 0; j < 3; ++j ) {
				for ( int i = 0; i < 3; ++i ) {
					VectorSet( pts[j * 3 + i],
					           -256.0f + static_cast<float>( i ) * 256.0f,
					           256.0f + static_cast<float>( j ) * 128.0f,
					           ( i == 1 ) ? 140.0f : 16.0f );
				}
			}
			patchStorage[0].checkcount = 0;
			patchStorage[0].contents = CONTENTS_SOLID;
			patchStorage[0].surfaceFlags = 0;
			patchStorage[0].shaderNum = 10;
			patchStorage[0].pc = CM_GeneratePatchCollide( 3, 3, pts, SUBDIVIDE_DISTANCE );
			surfaces[1] = &patchStorage[0];
		}
		{
			vec3_t pts[9];
			for ( int j = 0; j < 3; ++j ) {
				for ( int i = 0; i < 3; ++i ) {
					VectorSet( pts[j * 3 + i],
					           -512.0f + static_cast<float>( i ) * 128.0f,
					           -256.0f + static_cast<float>( j ) * 128.0f,
					           -64.0f + static_cast<float>( i ) * 80.0f + ( ( j == 1 ) ? 32.0f : 0.0f ) );
				}
			}
			patchStorage[1].checkcount = 0;
			patchStorage[1].contents = CONTENTS_SOLID;
			patchStorage[1].surfaceFlags = 0;
			patchStorage[1].shaderNum = 11;
			patchStorage[1].pc = CM_GeneratePatchCollide( 3, 3, pts, SUBDIVIDE_DISTANCE );
			surfaces[3] = &patchStorage[1];
		}

		if ( includeTerrain ) {
			CM_MOHAA_PrepareTerrainCollide();
			terrain.resize( 2u );
			for ( int t = 0; t < 2; ++t ) {
				dterrainPatchMOHAA_t raw{};
				raw.flags = static_cast<uint8_t>( t == 1 ? MOHAA_TERPATCH_FLIP : 0 );
				raw.x = static_cast<int8_t>( t == 0 ? -8 : 0 );
				raw.y = static_cast<int8_t>( -8 );
				raw.iBaseHeight = static_cast<int16_t>( -96 );
				raw.iShader = 12u;
				for ( int j = 0; j < 9; ++j ) {
					for ( int i = 0; i < 9; ++i ) {
						raw.heightmap[j * 9 + i] = static_cast<byte>( ( ( i * 7 + j * 11 + t * 5 ) % 30 ) + 4 );
					}
				}
				std::memset( &terrain[static_cast<size_t>( t )], 0, sizeof( cmTerrain_t ) );
				CM_MOHAA_GenerateTerrainCollide( &raw, &terrain[static_cast<size_t>( t )].tc );
				terrain[static_cast<size_t>( t )].contents = CONTENTS_SOLID;
				terrain[static_cast<size_t>( t )].surfaceFlags = 0;
				terrain[static_cast<size_t>( t )].shaderNum = 12 + t;
			}
		}

		const int splitPlaneX = AddPlane( 1.0f, 0.0f, 0.0f, 0.0f );
		const int splitPlaneY = AddPlane( 0.0f, 1.0f, 0.0f, 0.0f );
		const int splitPlaneZ = AddPlane( 0.0f, 0.0f, 1.0f, 64.0f );

		for ( cbrushside_t &side : brushsides ) {
			side.plane = &planes[static_cast<size_t>( reinterpret_cast<uintptr_t>( side.plane ) )];
		}
		for ( cbrush_t &b : brushes ) {
			b.sides = &brushsides[static_cast<size_t>( reinterpret_cast<uintptr_t>( b.sides ) )];
		}

		nodes.resize( 7u );
		nodes[0].plane = &planes[static_cast<size_t>( splitPlaneX )];
		nodes[0].children[0] = 1;
		nodes[0].children[1] = 2;
		nodes[1].plane = &planes[static_cast<size_t>( splitPlaneY )];
		nodes[1].children[0] = 3;
		nodes[1].children[1] = 4;
		nodes[2].plane = &planes[static_cast<size_t>( splitPlaneY )];
		nodes[2].children[0] = 5;
		nodes[2].children[1] = 6;
		for ( int n = 0; n < 4; ++n ) {
			nodes[static_cast<size_t>( 3 + n )].plane = &planes[static_cast<size_t>( splitPlaneZ )];
			nodes[static_cast<size_t>( 3 + n )].children[0] = -1 - ( n * 2 + 0 );
			nodes[static_cast<size_t>( 3 + n )].children[1] = -1 - ( n * 2 + 1 );
		}

		leafs.resize( 8u );
		for ( int leafIdx = 0; leafIdx < 8; ++leafIdx ) {
			const bool posX = ( leafIdx < 4 );
			const bool posY = ( ( leafIdx & 2 ) == 0 );
			const bool posZ = ( ( leafIdx & 1 ) == 0 );
			vec3_t lmin = { posX ? -4.0f : -2048.0f, posY ? -4.0f : -2048.0f, posZ ? 60.0f : -2048.0f };
			vec3_t lmax = { posX ? 2048.0f : 4.0f,   posY ? 2048.0f : 4.0f,   posZ ? 2048.0f : 68.0f };
			cLeaf_t &lf = leafs[static_cast<size_t>( leafIdx )];
			lf.cluster = leafIdx;
			lf.area = 0;
			lf.firstLeafBrush = static_cast<int>( leafbrushes.size() );
			for ( int bi = 0; bi < worldBrushCount; ++bi ) {
				if ( CM_BoundsIntersect( lmin, lmax, brushes[static_cast<size_t>( bi )].bounds[0],
				                         brushes[static_cast<size_t>( bi )].bounds[1] ) ) {
					leafbrushes.push_back( bi );
				}
			}
			lf.numLeafBrushes = static_cast<int>( leafbrushes.size() ) - lf.firstLeafBrush;

			lf.firstLeafSurface = static_cast<int>( leafsurfaces.size() );
			for ( size_t si = 0; si < surfaces.size(); ++si ) {
				if ( surfaces[si] && CM_BoundsIntersect( lmin, lmax, surfaces[si]->pc->bounds[0],
				                                         surfaces[si]->pc->bounds[1] ) ) {
					leafsurfaces.push_back( static_cast<int>( si ) );
				}
			}
			lf.numLeafSurfaces = static_cast<int>( leafsurfaces.size() ) - lf.firstLeafSurface;

			lf.firstLeafTerrain = static_cast<int>( leafterrains.size() );
			for ( size_t ti = 0; ti < terrain.size(); ++ti ) {
				if ( CM_BoundsIntersect( lmin, lmax, terrain[ti].tc.vBounds[0], terrain[ti].tc.vBounds[1] ) ) {
					leafterrains.push_back( &terrain[ti] );
				}
			}
			lf.numLeafTerrains = static_cast<int>( leafterrains.size() ) - lf.firstLeafTerrain;
		}

		cmodels.resize( 1u );
		std::memset( cmodels.data(), 0, sizeof( cmodel_t ) );
		VectorSet( cmodels[0].mins, -1024, -1024, -256 );
		VectorSet( cmodels[0].maxs,  1024,  1024,  512 );
		visibility.assign( 8u * 4u, 0xFFu );

		if ( includeFence && fenceBrushIdx >= 0 ) {
			fenceMaskBits.assign( 8u, 0u );
			for ( int py = 0; py < 8; ++py ) {
				for ( int px = 0; px < 8; ++px ) {
					if ( ( ( px + py ) & 1 ) == 0 ) {
						const int bit = px + py * 8;
						fenceMaskBits[static_cast<size_t>( bit >> 3 )] |= static_cast<byte>( 1u << ( bit & 7 ) );
					}
				}
			}
			std::memset( &fenceMask, 0, sizeof( fenceMask ) );
			std::snprintf( fenceMask.name, sizeof( fenceMask.name ), "textures/audio_test/fence.tga" );
			fenceMask.width = 8;
			fenceMask.height = 8;
			fenceMask.data = fenceMaskBits.data();
			fenceMask.alwaysPass = qfalse;
			fenceShaderMasks.assign( shaders.size(), nullptr );
			fenceShaderMasks[8] = &fenceMask;
			fenceEquations.resize( 2u );
			std::memset( fenceEquations.data(), 0, fenceEquations.size() * sizeof( dsideEquationMOHAA_t ) );
			fenceEquations[0].fSeq[1] = 1.0f / 128.0f;
			fenceEquations[0].fTeq[2] = 1.0f / 128.0f;
			fenceEquations[1].fSeq[1] = 1.0f / 128.0f;
			fenceEquations[1].fSeq[3] = 0.125f;
			fenceEquations[1].fTeq[2] = 1.0f / 128.0f;
			fenceSideEquations.assign( brushsides.size(), -1 );
			for ( int s = 0; s < 6; ++s ) {
				fenceSideEquations[static_cast<size_t>( fenceFirstSide + s )] = ( s == 1 ) ? 1 : 0;
			}
			mohaaFence.numShaders = static_cast<int>( shaders.size() );
			mohaaFence.shaderMasks = fenceShaderMasks.data();
			mohaaFence.numEquations = static_cast<int>( fenceEquations.size() );
			mohaaFence.equations = fenceEquations.data();
			mohaaFence.numBrushSides = static_cast<int>( brushsides.size() );
			mohaaFence.sideEquations = fenceSideEquations.data();
			mohaaFence.maskCache = &fenceMask;
		}

		std::memset( &cm, 0, sizeof( cm ) );
		std::snprintf( cm.name, sizeof( cm.name ), "maps/synthetic_job07_audio.bsp" );
		cm.numShaders = static_cast<int>( shaders.size() );
		cm.shaders = shaders.data();
		cm.numPlanes = static_cast<int>( planes.size() );
		cm.planes = planes.data();
		cm.numBrushSides = static_cast<int>( brushsides.size() );
		cm.brushsides = brushsides.data();
		cm.numBrushes = worldBrushCount;
		cm.brushes = brushes.data();
		cm.numNodes = static_cast<int>( nodes.size() );
		cm.nodes = nodes.data();
		cm.numLeafs = static_cast<int>( leafs.size() );
		cm.leafs = leafs.data();
		cm.numLeafBrushes = static_cast<int>( leafbrushes.size() );
		cm.leafbrushes = leafbrushes.data();
		cm.numLeafSurfaces = static_cast<int>( leafsurfaces.size() );
		cm.leafsurfaces = leafsurfaces.data();
		cm.numSurfaces = static_cast<int>( surfaces.size() );
		cm.surfaces = surfaces.data();
		cm.numSubModels = static_cast<int>( cmodels.size() );
		cm.cmodels = cmodels.data();
		cm.numClusters = 8;
		cm.clusterBytes = 4;
		cm.visibility = visibility.data();
		cm.vised = qtrue;
		cm.checksum = 0x5A07A0D1u;

		if ( includeTerrain ) {
			cm.numTerrain = static_cast<int>( terrain.size() );
			cm.terrain = terrain.data();
			cm.numLeafTerrains = static_cast<int>( leafterrains.size() );
			cm.leafterrains = leafterrains.data();
		}
		if ( includeFence ) {
			cm.mohaaFence = &mohaaFence;
			cm.mohaaFenceCollision = qtrue;
		}
		CM_WorldTraceRefreshForCurrentMap();
	}
};

/* =========================================================================
 * Optional read-only IBSP v46 loader (mirrors cm_readonly_trace_tests.cpp)
 * ========================================================================= */

struct LoadedIBSP46 {
	std::vector<dshader_t>    shaders;
	std::vector<cplane_t>     planes;
	std::vector<cbrushside_t> brushsides;
	std::vector<cbrush_t>     brushes;
	std::vector<cNode_t>      nodes;
	std::vector<cLeaf_t>      leafs;
	std::vector<int>          leafbrushes;
	std::vector<int>          leafsurfaces;
	std::vector<cPatch_t>     patchStorage;
	std::vector<cPatch_t *>   surfaces;
	std::vector<cmodel_t>     cmodels;
	std::vector<byte>         visibility;
	vec3_t                    worldMins{};
	vec3_t                    worldMaxs{};

	bool LoadFromFile( const std::string &path ) {
		std::ifstream in( path, std::ios::binary | std::ios::ate );
		if ( !in ) {
			return false;
		}
		const std::streamsize len = in.tellg();
		if ( len < static_cast<std::streamsize>( sizeof( dheader_t ) ) ) {
			return false;
		}
		in.seekg( 0 );
		std::vector<byte> buf( static_cast<size_t>( len ) );
		if ( !in.read( reinterpret_cast<char *>( buf.data() ), len ) ) {
			return false;
		}

		dheader_t hdr{};
		std::memcpy( &hdr, buf.data(), sizeof( hdr ) );
		if ( hdr.ident != BSP_IDENT || ( hdr.version != BSP_VERSION && hdr.version != BSP_VERSION_QL ) ) {
			return false;
		}

		FreeHunkAllocations();

		auto checkLump = [&]( int id, size_t elemSize, int &countOut ) -> const byte * {
			const lump_t &l = hdr.lumps[id];
			if ( l.fileofs < 0 || l.filelen < 0 ||
			     static_cast<size_t>( l.fileofs ) + static_cast<size_t>( l.filelen ) > buf.size() ||
			     ( elemSize > 0u && ( static_cast<size_t>( l.filelen ) % elemSize ) != 0u ) ) {
				return nullptr;
			}
			countOut = ( elemSize > 0u ) ? static_cast<int>( static_cast<size_t>( l.filelen ) / elemSize ) : l.filelen;
			return buf.data() + l.fileofs;
		};

		int numSh = 0, numPl = 0, numBs = 0, numBr = 0, numLf = 0, numNd = 0, numLb = 0, numLs = 0, numMd = 0, numSf = 0, numDv = 0;
		const byte *pSh = checkLump( LUMP_SHADERS, sizeof( dshader_t ), numSh );
		const byte *pPl = checkLump( LUMP_PLANES, sizeof( dplane_t ), numPl );
		const byte *pBs = checkLump( LUMP_BRUSHSIDES, sizeof( dbrushside_t ), numBs );
		const byte *pBr = checkLump( LUMP_BRUSHES, sizeof( dbrush_t ), numBr );
		const byte *pLf = checkLump( LUMP_LEAFS, sizeof( dleaf_t ), numLf );
		const byte *pNd = checkLump( LUMP_NODES, sizeof( dnode_t ), numNd );
		const byte *pLb = checkLump( LUMP_LEAFBRUSHES, sizeof( int ), numLb );
		const byte *pLs = checkLump( LUMP_LEAFSURFACES, sizeof( int ), numLs );
		const byte *pMd = checkLump( LUMP_MODELS, sizeof( dmodel_t ), numMd );
		const byte *pSf = checkLump( LUMP_SURFACES, sizeof( dsurface_t ), numSf );
		const byte *pDv = checkLump( LUMP_DRAWVERTS, sizeof( drawVert_t ), numDv );
		if ( !pSh || !pPl || !pBs || !pBr || !pLf || !pNd || !pLb || !pLs || !pMd || !pSf || !pDv ||
		     numSh < 1 || numPl < 1 || numLf < 1 || numNd < 1 || numMd < 1 ) {
			return false;
		}

		shaders.resize( static_cast<size_t>( numSh ) );
		std::memcpy( shaders.data(), pSh, static_cast<size_t>( numSh ) * sizeof( dshader_t ) );

		planes.resize( static_cast<size_t>( numPl ) );
		const auto *inPl = reinterpret_cast<const dplane_t *>( pPl );
		for ( int i = 0; i < numPl; ++i ) {
			VectorCopy( inPl[i].normal, planes[static_cast<size_t>( i )].normal );
			planes[static_cast<size_t>( i )].dist = inPl[i].dist;
			planes[static_cast<size_t>( i )].type = static_cast<byte>( PlaneTypeForNormal( planes[static_cast<size_t>( i )].normal ) );
			SetPlaneSignbits( &planes[static_cast<size_t>( i )] );
		}

		brushsides.resize( static_cast<size_t>( numBs ) );
		const auto *inBs = reinterpret_cast<const dbrushside_t *>( pBs );
		for ( int i = 0; i < numBs; ++i ) {
			if ( inBs[i].planeNum < 0 || inBs[i].planeNum >= numPl ||
			     inBs[i].shaderNum < 0 || inBs[i].shaderNum >= numSh ) {
				return false;
			}
			brushsides[static_cast<size_t>( i )].plane = &planes[static_cast<size_t>( inBs[i].planeNum )];
			brushsides[static_cast<size_t>( i )].shaderNum = inBs[i].shaderNum;
			brushsides[static_cast<size_t>( i )].surfaceFlags = shaders[static_cast<size_t>( inBs[i].shaderNum )].surfaceFlags;
		}

		brushes.resize( static_cast<size_t>( numBr ) );
		const auto *inBr = reinterpret_cast<const dbrush_t *>( pBr );
		for ( int i = 0; i < numBr; ++i ) {
			cbrush_t &b = brushes[static_cast<size_t>( i )];
			if ( inBr[i].firstSide < 0 || inBr[i].numSides < 0 || inBr[i].firstSide + inBr[i].numSides > numBs ||
			     inBr[i].firstSide + 6 > numBs || inBr[i].shaderNum < 0 || inBr[i].shaderNum >= numSh ) {
				return false;
			}
			b.sides = &brushsides[static_cast<size_t>( inBr[i].firstSide )];
			b.numsides = inBr[i].numSides;
			b.shaderNum = inBr[i].shaderNum;
			b.contents = shaders[static_cast<size_t>( inBr[i].shaderNum )].contentFlags;
			b.bounds[0][0] = -b.sides[0].plane->dist;
			b.bounds[1][0] = b.sides[1].plane->dist;
			b.bounds[0][1] = -b.sides[2].plane->dist;
			b.bounds[1][1] = b.sides[3].plane->dist;
			b.bounds[0][2] = -b.sides[4].plane->dist;
			b.bounds[1][2] = b.sides[5].plane->dist;
			b.checkcount = 0;
		}

		leafbrushes.resize( static_cast<size_t>( numLb ) );
		std::memcpy( leafbrushes.data(), pLb, static_cast<size_t>( numLb ) * sizeof( int ) );
		for ( int &bi : leafbrushes ) {
			if ( bi < 0 || bi >= numBr ) {
				bi = 0;
			}
		}

		leafsurfaces.resize( static_cast<size_t>( numLs ) );
		std::memcpy( leafsurfaces.data(), pLs, static_cast<size_t>( numLs ) * sizeof( int ) );

		leafs.resize( static_cast<size_t>( numLf ) );
		const auto *inLf = reinterpret_cast<const dleaf_t *>( pLf );
		int maxCluster = 0;
		for ( int i = 0; i < numLf; ++i ) {
			leafs[static_cast<size_t>( i )] = {};
			leafs[static_cast<size_t>( i )].cluster = inLf[i].cluster;
			leafs[static_cast<size_t>( i )].area = inLf[i].area;
			leafs[static_cast<size_t>( i )].firstLeafBrush = inLf[i].firstLeafBrush;
			leafs[static_cast<size_t>( i )].numLeafBrushes = inLf[i].numLeafBrushes;
			leafs[static_cast<size_t>( i )].firstLeafSurface = inLf[i].firstLeafSurface;
			leafs[static_cast<size_t>( i )].numLeafSurfaces = inLf[i].numLeafSurfaces;
			if ( inLf[i].cluster >= maxCluster ) {
				maxCluster = inLf[i].cluster + 1;
			}
		}

		nodes.resize( static_cast<size_t>( numNd ) );
		const auto *inNd = reinterpret_cast<const dnode_t *>( pNd );
		for ( int i = 0; i < numNd; ++i ) {
			if ( inNd[i].planeNum < 0 || inNd[i].planeNum >= numPl ) {
				return false;
			}
			nodes[static_cast<size_t>( i )].plane = &planes[static_cast<size_t>( inNd[i].planeNum )];
			nodes[static_cast<size_t>( i )].children[0] = inNd[i].children[0];
			nodes[static_cast<size_t>( i )].children[1] = inNd[i].children[1];
		}

		surfaces.assign( static_cast<size_t>( numSf ), nullptr );
		const auto *inSf = reinterpret_cast<const dsurface_t *>( pSf );
		const auto *inDv = reinterpret_cast<const drawVert_t *>( pDv );
		int patchCount = 0;
		for ( int i = 0; i < numSf; ++i ) {
			if ( inSf[i].surfaceType == MST_PATCH ) {
				++patchCount;
			}
		}
		patchStorage.reserve( static_cast<size_t>( patchCount ) );
		for ( int i = 0; i < numSf; ++i ) {
			if ( inSf[i].surfaceType != MST_PATCH ) {
				continue;
			}
			const int w = inSf[i].patchWidth;
			const int h = inSf[i].patchHeight;
			const int c = w * h;
			if ( w <= 2 || h <= 2 || c > 1024 || inSf[i].firstVert < 0 || inSf[i].firstVert + c > numDv ) {
				continue;
			}
			vec3_t pts[1024];
			for ( int k = 0; k < c; ++k ) {
				VectorCopy( inDv[inSf[i].firstVert + k].xyz, pts[k] );
			}
			cPatch_t patch{};
			patch.shaderNum = inSf[i].shaderNum;
			patch.contents = shaders[static_cast<size_t>( inSf[i].shaderNum )].contentFlags;
			patch.surfaceFlags = shaders[static_cast<size_t>( inSf[i].shaderNum )].surfaceFlags;
			patch.pc = CM_GeneratePatchCollide( w, h, pts, SUBDIVIDE_DISTANCE );
			patchStorage.push_back( patch );
			surfaces[static_cast<size_t>( i )] = &patchStorage.back();
		}

		cmodels.resize( static_cast<size_t>( numMd ) );
		const auto *inMd = reinterpret_cast<const dmodel_t *>( pMd );
		for ( int i = 0; i < numMd; ++i ) {
			cmodels[static_cast<size_t>( i )] = {};
			for ( int j = 0; j < 3; ++j ) {
				cmodels[static_cast<size_t>( i )].mins[j] = inMd[i].mins[j] - 1.0f;
				cmodels[static_cast<size_t>( i )].maxs[j] = inMd[i].maxs[j] + 1.0f;
			}
			if ( i > 0 ) {
				cmodels[static_cast<size_t>( i )].leaf.firstLeafBrush = static_cast<int>( leafbrushes.size() );
				cmodels[static_cast<size_t>( i )].leaf.numLeafBrushes = inMd[i].numBrushes;
				for ( int k = 0; k < inMd[i].numBrushes; ++k ) {
					leafbrushes.push_back( inMd[i].firstBrush + k );
				}
			}
		}

		VectorCopy( inMd[0].mins, worldMins );
		VectorCopy( inMd[0].maxs, worldMaxs );

		std::memset( &cm, 0, sizeof( cm ) );
		std::snprintf( cm.name, sizeof( cm.name ), "%s", path.c_str() );
		cm.numShaders = numSh;
		cm.shaders = shaders.data();
		cm.numPlanes = numPl;
		cm.planes = planes.data();
		cm.numBrushSides = numBs;
		cm.brushsides = brushsides.data();
		cm.numBrushes = numBr;
		cm.brushes = brushes.data();
		cm.numNodes = numNd;
		cm.nodes = nodes.data();
		cm.numLeafs = numLf;
		cm.leafs = leafs.data();
		cm.numLeafBrushes = static_cast<int>( leafbrushes.size() );
		cm.leafbrushes = leafbrushes.data();
		cm.numLeafSurfaces = numLs;
		cm.leafsurfaces = leafsurfaces.data();
		cm.numSurfaces = numSf;
		cm.surfaces = surfaces.data();
		cm.numSubModels = numMd;
		cm.cmodels = cmodels.data();
		cm.numClusters = ( maxCluster > 0 ) ? maxCluster : 1;
		cm.clusterBytes = ( cm.numClusters + 7 ) / 8;
		visibility.assign( static_cast<size_t>( cm.numClusters ) * static_cast<size_t>( cm.clusterBytes ), 0xFFu );
		cm.visibility = visibility.data();
		cm.vised = qtrue;
		cm.checksum = static_cast<unsigned>( len );
		CM_WorldTraceRefreshForCurrentMap();
		return true;
	}
};

/* =========================================================================
 * Deterministic audio voice scene generator (mix of close, medium, far,
 * occluded, liquid, and surface-flush impact origins inside map bounds)
 * ========================================================================= */

uint64_t NextRng( uint64_t &state ) {
	state ^= state >> 12;
	state ^= state << 25;
	state ^= state >> 27;
	return state * 2685821657736338717ull;
}

float RngUnit( uint64_t &state ) {
	return static_cast<float>( ( NextRng( state ) >> 40 ) & 0xFFFFFFu ) / static_cast<float>( 0xFFFFFFu );
}

std::vector<awb::VoiceQueryInput> BuildAudioVoices(
	uint32_t count,
	uint64_t seed,
	const float listenerOrigin[3],
	const vec3_t wmin,
	const vec3_t wmax ) {
	uint64_t rng = seed;
	std::vector<awb::VoiceQueryInput> voices;
	voices.reserve( count );

	for ( uint32_t i = 0; i < count; ++i ) {
		awb::VoiceQueryInput v{};
		v.voiceIndex = i;
		v.voiceGeneration = 1u + ( i % 7u );
		v.isLoop = ( ( i & 1u ) != 0u ) ? 1u : 0u;

		if ( i == 0u ) {
			/* Close voice below occlusion minimum distance (0 rays, still checks liquid) */
			v.sourceOrigin[0] = listenerOrigin[0] + 12.0f;
			v.sourceOrigin[1] = listenerOrigin[1] - 8.0f;
			v.sourceOrigin[2] = listenerOrigin[2] + 4.0f;
		} else if ( i == 1u ) {
			/* Center-only ray band (32..96 units) */
			v.sourceOrigin[0] = listenerOrigin[0] + 56.0f;
			v.sourceOrigin[1] = listenerOrigin[1] + 18.0f;
			v.sourceOrigin[2] = listenerOrigin[2] + 6.0f;
		} else if ( i == 2u ) {
			/* Water pool point */
			v.sourceOrigin[0] = -180.0f;
			v.sourceOrigin[1] = -180.0f;
			v.sourceOrigin[2] = -32.0f;
		} else if ( i == 3u ) {
			/* Lava pool point */
			v.sourceOrigin[0] = 220.0f;
			v.sourceOrigin[1] = -220.0f;
			v.sourceOrigin[2] = -32.0f;
		} else if ( i == 4u ) {
			/* Q3 water bit pool (non-liquid under Raven!) */
			v.sourceOrigin[0] = -220.0f;
			v.sourceOrigin[1] = 220.0f;
			v.sourceOrigin[2] = -32.0f;
		} else if ( i == 5u ) {
			/* Flush against floor surface (stresses ResolveOcclusionSamplePoint bias/escape) */
			v.sourceOrigin[0] = listenerOrigin[0] + 240.0f;
			v.sourceOrigin[1] = listenerOrigin[1] - 160.0f;
			v.sourceOrigin[2] = -128.0f;
		} else {
			const float rx = RngUnit( rng );
			const float ry = RngUnit( rng );
			const float rz = RngUnit( rng );
			/* Keep realistic audible distances (~120..1200 units around listener, clamped inside map) */
			const float dx = ( rx * 2.0f - 1.0f ) * 900.0f;
			const float dy = ( ry * 2.0f - 1.0f ) * 900.0f;
			const float dz = ( rz * 2.0f - 1.0f ) * 220.0f;
			v.sourceOrigin[0] = awb::ClampFloatFinite( listenerOrigin[0] + dx, wmin[0] + 32.0f, wmax[0] - 32.0f );
			v.sourceOrigin[1] = awb::ClampFloatFinite( listenerOrigin[1] + dy, wmin[1] + 32.0f, wmax[1] - 32.0f );
			v.sourceOrigin[2] = awb::ClampFloatFinite( listenerOrigin[2] + dz, wmin[2] + 32.0f, wmax[2] - 32.0f );
		}

		v.estimatedRays = awb::EstimateVoiceRays( listenerOrigin, v.sourceOrigin );
		voices.push_back( v );
	}
	return voices;
}

/* =========================================================================
 * Test 1: Multi-profile bit-exact parity vs real serial CM_* across workers
 * ========================================================================= */

void VerifyParityForCurrentWorld(
	const char *label,
	comGameId_t gameId,
	const float listenerOrigin[3],
	const vec3_t wmin,
	const vec3_t wmax,
	uint32_t voiceCount,
	bool assertSyntheticLiquids ) {
	const int occlusionMask = CONTENTS_SOLID | CM_OpaqueLiquidMaskForGame( gameId );
	const int liquidMask = CM_LiquidMaskForGame( gameId );
	const float strength = 1.0f;

	std::vector<awb::VoiceQueryInput> voices = BuildAudioVoices( voiceCount, 0xA0D10007ull + static_cast<uint64_t>( gameId ),
	                                                             listenerOrigin, wmin, wmax );
	uint32_t totalEstimatedRays = awb::kEnvironmentProbeTotal;
	for ( const awb::VoiceQueryInput &v : voices ) {
		totalEstimatedRays += v.estimatedRays;
	}

	/* 1. Serial ground truth using real CM_BoxTrace / CM_PointContents */
	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> refEnv{};
	const auto &dirs = awb::EnvironmentProbeDirections();
	for ( uint32_t i = 0; i < awb::kEnvironmentProbeTotal; ++i ) {
		refEnv[i] = SerialProbeEnvironment( listenerOrigin, dirs[i].data(), occlusionMask );
	}
	const awb::EnvClassification refCls = awb::ClassifyEnvironmentProbes( refEnv.data() );

	std::vector<awb::VoiceQueryOutput> refVoices( voices.size() );
	for ( size_t i = 0; i < voices.size(); ++i ) {
		refVoices[i] = SerialEvaluateVoice( listenerOrigin, voices[i].sourceOrigin, occlusionMask, liquidMask, strength );
	}

	/* Verify Raven & Q3 liquid mask contracts specifically on the synthetic world pools */
	if ( assertSyntheticLiquids ) {
		if ( gameId == COM_GAME_JKA_MP && voices.size() >= 5u ) {
			CHECK( refVoices[2].sourceInLiquid == 1u );
			CHECK( refVoices[3].sourceInLiquid == 1u );
			CHECK( refVoices[4].sourceInLiquid == 0u ); /* Q3 CONTENTS_WATER is NOT liquid in Raven! */
		} else if ( gameId == COM_GAME_QUAKE3 && voices.size() >= 4u ) {
			CHECK( refVoices[2].sourceInLiquid == 1u );
			CHECK( refVoices[3].sourceInLiquid == 1u );
		}
	}

	/* 2. Batched execution across workers {0, 1, 2, 4, 8} and grains {0, 1, 4} */
	const int workerCounts[] = { 0, 1, 2, 4, 8 };
	const uint32_t grains[] = { 0u, 1u, 4u };

	for ( int workers : workerCounts ) {
		InitJobsWithWorkers( workers );

		cmWorldReadOnly_t roWorld{};
		jobPin_t worldPin = JOB_PIN_INVALID_INIT;
		CHECK( CM_WorldTraceAcquire( &roWorld, &worldPin ) == CM_RO_OK );

		cmTraceScratchPool_t *scratchPool = nullptr;
		size_t poolBytes = 0u;
		CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &scratchPool, &poolBytes ) == CM_RO_OK );
		CHECK( scratchPool != nullptr && poolBytes > 0u );

		ProductionAdapter adapter{ &roWorld, scratchPool };

		for ( uint32_t grain : grains ) {
			if ( workers != 4 && grain != 0u ) {
				continue;
			}
			awb::BatchConfig cfg;
			cfg.enabled = true;
			cfg.minParallelRays = 1u;
			cfg.grain = grain;
			cfg.allowZeroWorkerDispatch = ( workers == 0 );

			awb::BatchRequest req;
			req.world = &roWorld;
			req.worldPin = worldPin;
			req.ops.traceRay = &ProdTraceRay;
			req.ops.pointContents = &ProdPointContents;
			req.ops.opsUser = &adapter;
			VectorCopy( listenerOrigin, req.listenerOrigin );
			req.occlusionMask = occlusionMask;
			req.liquidMask = liquidMask;
			req.skySurfaceFlag = SURF_SKY;
			req.occlusionStrength = strength;
			req.includeEnvironmentProbes = true;
			req.voices = voices.data();
			req.voiceCount = static_cast<uint32_t>( voices.size() );
			req.totalEstimatedRays = totalEstimatedRays;

			std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> outEnv{};
			std::vector<awb::VoiceQueryOutput> outVoices( voices.size() );
			awb::BatchOutput out{ outEnv.data(), outVoices.data() };
			awb::BatchRunSummary summary{};

			/* Snapshot serial globals before batch: MUST remain 100% untouched! */
			const int tBefore = c_traces;
			const int btBefore = c_brush_traces;
			const int ptBefore = c_patch_traces;
			const int pcBefore = c_pointcontents;
			const int ccBefore = cm.checkcount;
			const int shBefore = CM_LastTraceShaderNum();

			const bool ok = awb::ExecuteBatch( cfg, req, out, &summary );
			CHECK( ok );
			CHECK( summary.executedViaJobPool );
			CHECK( summary.ownerFallbackItems == 0u );

			CHECK( c_traces == tBefore );
			CHECK( c_brush_traces == btBefore );
			CHECK( c_patch_traces == ptBefore );
			CHECK( c_pointcontents == pcBefore );
			CHECK( cm.checkcount == ccBefore );
			CHECK( CM_LastTraceShaderNum() == shBefore );

			size_t envDiffs = 0u;
			for ( uint32_t i = 0; i < awb::kEnvironmentProbeTotal; ++i ) {
				if ( !FloatBitsEqual( refEnv[i].distance, outEnv[i].distance ) ||
				     refEnv[i].blocked != outEnv[i].blocked ||
				     refEnv[i].hitSky != outEnv[i].hitSky ||
				     outEnv[i].needsOwnerFallback != 0u ) {
					++envDiffs;
				}
			}
			CHECK( envDiffs == 0u );

			const awb::EnvClassification gotCls = awb::ClassifyEnvironmentProbes( outEnv.data() );
			CHECK( gotCls.presetIndex == refCls.presetIndex );
			CHECK( gotCls.outdoors == refCls.outdoors );

			size_t voiceDiffs = 0u;
			for ( size_t i = 0; i < voices.size(); ++i ) {
				if ( !FloatBitsEqual( refVoices[i].rawOcclusion, outVoices[i].rawOcclusion ) ||
				     refVoices[i].sourceInLiquid != outVoices[i].sourceInLiquid ||
				     refVoices[i].raysTraced != outVoices[i].raysTraced ||
				     outVoices[i].needsOwnerFallback != 0u ) {
					++voiceDiffs;
				}
			}
			if ( voiceDiffs != 0u ) {
				std::fprintf( stderr, "Parity mismatch in %s (workers=%d grain=%u): voiceDiffs=%zu\n",
				              label, workers, grain, voiceDiffs );
			}
			CHECK( voiceDiffs == 0u );
		}

		CM_WorldTraceRelease( &roWorld );
	}
	CHECK( g_ownerViolations.load() == 0u );
}

void TestMultiProfileRealCollisionParity( SyntheticAudioWorld &world ) {
	const vec3_t wmin = { -960.0f, -960.0f, -120.0f };
	const vec3_t wmax = {  960.0f,  960.0f,  420.0f };
	const float listener[3] = { -120.0f, 84.0f, 36.0f };

	SetProfile( COM_GAME_QUAKE3 );
	world.Build( 8, COM_GAME_QUAKE3, false, false );
	VerifyParityForCurrentWorld( "Q3 synthetic", COM_GAME_QUAKE3, listener, wmin, wmax, 96u, true );

	SetProfile( COM_GAME_JKA_MP );
	world.Build( 6, COM_GAME_JKA_MP, false, false );
	VerifyParityForCurrentWorld( "JKA MP (Raven masks)", COM_GAME_JKA_MP, listener, wmin, wmax, 64u, true );

	SetProfile( COM_GAME_MOHAA );
	world.Build( 6, COM_GAME_MOHAA, true, true );
	VerifyParityForCurrentWorld( "MOHAA (terrain + fence)", COM_GAME_MOHAA, listener, wmin, wmax, 64u, true );

	std::printf( "[PASS] Multi-profile real CM_World*ReadOnly parity (Q3 + Raven + MOHAA terrain/fence, 0/1/2/4/8w)\n" );
}

/* =========================================================================
 * Test 2: Concurrent interleaving — 4-worker AudioWorldQueryBatch alongside
 * owner-thread serial gameplay CM_BoxTrace / CM_PointContents!
 * ========================================================================= */

struct InterleaveAudioCtx {
	const awb::BatchRequest *req = nullptr;
	awb::EnvProbeResult     *envOut = nullptr;
	awb::VoiceQueryOutput   *voiceOut = nullptr;
	uint32_t                 envCount = 0u;
	std::atomic<uint32_t>   *workersActive = nullptr;
	std::atomic<uint32_t>   *completedPasses = nullptr;
	std::atomic<bool>       *stopFlag = nullptr;
};

jobStatus_t InterleaveAudioKernel( jobRangeContext_t *ctx ) {
	auto *ic = static_cast<InterleaveAudioCtx *>( ctx->userContext );
	ic->workersActive->fetch_add( 1u, std::memory_order_release );
	uint32_t pass = 0u;
	awb::KernelContext kctx{};
	kctx.request = ic->req;
	kctx.envProbes = ic->envOut;
	kctx.voices = ic->voiceOut;
	kctx.envCount = ic->envCount;
	do {
		for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
			awb::EvaluateItem( kctx, i, ctx->workerIndex );
		}
		++pass;
		ic->completedPasses->fetch_add( 1u, std::memory_order_relaxed );
	} while ( pass < 4u || !ic->stopFlag->load( std::memory_order_acquire ) );
	return JOB_STATUS_OK;
}

void TestConcurrentAudioAndGameplayInterleaving( SyntheticAudioWorld &world ) {
	SetProfile( COM_GAME_MOHAA );
	world.Build( 6, COM_GAME_MOHAA, true, true );
	InitJobsWithWorkers( 4 );

	const vec3_t wmin = { -900.0f, -900.0f, -120.0f };
	const vec3_t wmax = {  900.0f,  900.0f,  420.0f };
	const float listener[3] = { 96.0f, -84.0f, 40.0f };
	const int occMask = CONTENTS_SOLID | CM_OpaqueLiquidMaskForGame( COM_GAME_MOHAA );
	const int liqMask = CM_LiquidMaskForGame( COM_GAME_MOHAA );

	std::vector<awb::VoiceQueryInput> voices = BuildAudioVoices( 96u, 0x1A7E21EAu, listener, wmin, wmax );

	/* Reference audio results */
	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> audioEnvRef{};
	const auto &dirs = awb::EnvironmentProbeDirections();
	for ( uint32_t i = 0; i < awb::kEnvironmentProbeTotal; ++i ) {
		audioEnvRef[i] = SerialProbeEnvironment( listener, dirs[i].data(), occMask );
	}
	std::vector<awb::VoiceQueryOutput> audioVoiceRef( voices.size() );
	for ( size_t i = 0; i < voices.size(); ++i ) {
		audioVoiceRef[i] = SerialEvaluateVoice( listener, voices[i].sourceOrigin, occMask, liqMask, 1.0f );
	}

	/* Reference serial gameplay traces on main thread */
	struct GameTrace {
		vec3_t start;
		vec3_t end;
		trace_t result;
		int contents;
	};
	std::vector<GameTrace> gameWave( 300u );
	uint64_t rng = 0x6A3E7777ull;
	for ( GameTrace &g : gameWave ) {
		g.start[0] = -800.0f + RngUnit( rng ) * 1600.0f;
		g.start[1] = -800.0f + RngUnit( rng ) * 1600.0f;
		g.start[2] = -100.0f + RngUnit( rng ) * 480.0f;
		g.end[0]   = -800.0f + RngUnit( rng ) * 1600.0f;
		g.end[1]   = -800.0f + RngUnit( rng ) * 1600.0f;
		g.end[2]   = -100.0f + RngUnit( rng ) * 480.0f;
	}

	c_traces = 0;
	c_brush_traces = 0;
	c_patch_traces = 0;
	c_pointcontents = 0;
	cm.checkcount = 2000;
	const vec3_t mins = { -15.0f, -15.0f, -24.0f };
	const vec3_t maxs = {  15.0f,  15.0f,  32.0f };
	for ( GameTrace &g : gameWave ) {
		CM_BoxTrace( &g.result, g.start, g.end, mins, maxs, 0, CONTENTS_SOLID, qfalse );
		g.contents = CM_PointContents( g.start, 0 );
	}
	const int expTraces = c_traces;
	const int expBrushTraces = c_brush_traces;
	const int expPatchTraces = c_patch_traces;
	const int expPc = c_pointcontents;
	const int expCheckcount = cm.checkcount;
	const int expShader = CM_LastTraceShaderNum();

	/* Now run 4 workers executing AudioWorldQueryBatch kernels while owner runs the gameplay wave! */
	cmWorldReadOnly_t roWorld{};
	jobPin_t worldPin = JOB_PIN_INVALID_INIT;
	CHECK( CM_WorldTraceAcquire( &roWorld, &worldPin ) == CM_RO_OK );
	cmTraceScratchPool_t *pool = nullptr;
	CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool, nullptr ) == CM_RO_OK );
	ProductionAdapter adapter{ &roWorld, pool };

	awb::BatchRequest req;
	req.world = &roWorld;
	req.worldPin = worldPin;
	req.ops.traceRay = &ProdTraceRay;
	req.ops.pointContents = &ProdPointContents;
	req.ops.opsUser = &adapter;
	VectorCopy( listener, req.listenerOrigin );
	req.occlusionMask = occMask;
	req.liquidMask = liqMask;
	req.skySurfaceFlag = SURF_SKY;
	req.occlusionStrength = 1.0f;
	req.includeEnvironmentProbes = true;
	req.voices = voices.data();
	req.voiceCount = static_cast<uint32_t>( voices.size() );

	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> audioEnvOut{};
	std::vector<awb::VoiceQueryOutput> audioVoiceOut( voices.size() );
	std::atomic<uint32_t> workersActive{ 0u };
	std::atomic<uint32_t> completedPasses{ 0u };
	std::atomic<bool> stopFlag{ false };

	InterleaveAudioCtx ictx{
		&req, audioEnvOut.data(), audioVoiceOut.data(), awb::kEnvironmentProbeTotal,
		&workersActive, &completedPasses, &stopFlag
	};

	c_traces = 0;
	c_brush_traces = 0;
	c_patch_traces = 0;
	c_pointcontents = 0;
	cm.checkcount = 2000;

	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = awb::kEnvironmentProbeTotal + static_cast<uint32_t>( voices.size() );
	desc.grain = ( desc.count + 3u ) / 4u;
	desc.fn = InterleaveAudioKernel;
	desc.userContext = &ictx;
	desc.pins[0] = worldPin;
	desc.pinCount = 1u;

	jobRejectReason_t reject = JOB_REJECT_NONE;
	const jobGroup_t grp = Jobs_SubmitRange( &desc, &reject );
	CHECK( Jobs_GroupIsValid( grp ) && reject == JOB_REJECT_NONE );

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
	while ( workersActive.load( std::memory_order_acquire ) == 0u &&
	        std::chrono::steady_clock::now() < deadline ) {
		std::this_thread::yield();
	}
	CHECK( workersActive.load( std::memory_order_acquire ) > 0u );

	size_t gameMismatches = 0u;
	for ( const GameTrace &g : gameWave ) {
		trace_t got{};
		CM_BoxTrace( &got, g.start, g.end, mins, maxs, 0, CONTENTS_SOLID, qfalse );
		const int gotPc = CM_PointContents( g.start, 0 );
		if ( !FloatBitsEqual( got.fraction, g.result.fraction ) ||
		     got.allsolid != g.result.allsolid ||
		     got.startsolid != g.result.startsolid ||
		     got.surfaceFlags != g.result.surfaceFlags ||
		     got.contents != g.result.contents ||
		     gotPc != g.contents ) {
			++gameMismatches;
		}
	}

	CHECK( c_traces == expTraces );
	CHECK( c_brush_traces == expBrushTraces );
	CHECK( c_patch_traces == expPatchTraces );
	CHECK( c_pointcontents == expPc );
	CHECK( cm.checkcount == expCheckcount );
	CHECK( CM_LastTraceShaderNum() == expShader );

	stopFlag.store( true, std::memory_order_release );
	jobGroupResult_t gres{};
	Jobs_Wait( grp, &gres );
	Jobs_Release( grp );
	CHECK( gres.state == JOB_GROUP_COMPLETED && gres.status == JOB_STATUS_OK );
	CHECK( completedPasses.load() >= 16u );
	CHECK( gameMismatches == 0u );

	/* Serial counters must STILL be 100% unchanged after workers finish */
	CHECK( c_traces == expTraces );
	CHECK( c_brush_traces == expBrushTraces );
	CHECK( c_patch_traces == expPatchTraces );
	CHECK( c_pointcontents == expPc );
	CHECK( cm.checkcount == expCheckcount );
	CHECK( CM_LastTraceShaderNum() == expShader );

	size_t audioMismatches = 0u;
	for ( uint32_t i = 0; i < awb::kEnvironmentProbeTotal; ++i ) {
		if ( !FloatBitsEqual( audioEnvRef[i].distance, audioEnvOut[i].distance ) ||
		     audioEnvRef[i].blocked != audioEnvOut[i].blocked ||
		     audioEnvRef[i].hitSky != audioEnvOut[i].hitSky ) {
			++audioMismatches;
		}
	}
	for ( size_t i = 0; i < voices.size(); ++i ) {
		if ( !FloatBitsEqual( audioVoiceRef[i].rawOcclusion, audioVoiceOut[i].rawOcclusion ) ||
		     audioVoiceRef[i].sourceInLiquid != audioVoiceOut[i].sourceInLiquid ||
		     audioVoiceRef[i].raysTraced != audioVoiceOut[i].raysTraced ) {
			++audioMismatches;
		}
	}
	CHECK( audioMismatches == 0u );
	CHECK( g_ownerViolations.load() == 0u );

	CM_WorldTraceRelease( &roWorld );
	std::printf( "[PASS] Concurrent audio-batch + serial gameplay interleaving (passes=%u, 0 mismatches, 0 violations)\n",
	             completedPasses.load() );
}

/* =========================================================================
 * Test 3: Real map restart, device close, pool reuse, and error quiesce
 * ========================================================================= */

void TestRealMapLifecycleAndPoolReuse( SyntheticAudioWorld &world ) {
	SetProfile( COM_GAME_QUAKE3 );
	world.Build( 6, COM_GAME_QUAKE3, false, false );
	InitJobsWithWorkers( 4 );

	cmWorldReadOnly_t roWorld{};
	jobPin_t pin = JOB_PIN_INVALID_INIT;
	CHECK( CM_WorldTraceAcquire( &roWorld, &pin ) == CM_RO_OK );

	cmTraceScratchPool_t *pool1 = nullptr;
	size_t bytes1 = 0u;
	CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool1, &bytes1 ) == CM_RO_OK );
	cmWorldTraceMemoryStats_t m1{};
	CM_WorldTraceGetMemoryStats( &m1 );
	CHECK( m1.totalAllocatedBytes == bytes1 && bytes1 > 0u );

	/* Steady-state second audio frame MUST reuse scratch pool with 0 new allocs */
	cmTraceScratchPool_t *pool2 = nullptr;
	CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool2, nullptr ) == CM_RO_OK );
	CHECK( pool2 == pool1 );
	cmWorldTraceMemoryStats_t m2{};
	CM_WorldTraceGetMemoryStats( &m2 );
	CHECK( m2.poolAllocations == m1.poolAllocations );
	CHECK( m2.poolReuses == m1.poolReuses + 1u );

	/* Closing SOUND scope (device loss/recovery) must cause clean serial fallback */
	Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );
	ProductionAdapter adapter{ &roWorld, pool1 };
	awb::BatchConfig cfg;
	cfg.enabled = true;
	cfg.minParallelRays = 1u;
	awb::BatchRequest req;
	req.world = &roWorld;
	req.worldPin = pin;
	req.ops.traceRay = &ProdTraceRay;
	req.ops.pointContents = &ProdPointContents;
	req.ops.opsUser = &adapter;
	req.occlusionMask = CONTENTS_SOLID;
	req.liquidMask = CONTENTS_WATER | CONTENTS_SLIME | CONTENTS_LAVA;
	req.skySurfaceFlag = SURF_SKY;
	req.includeEnvironmentProbes = true;
	req.totalEstimatedRays = awb::kEnvironmentProbeTotal;
	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envOut{};
	awb::BatchOutput out{ envOut.data(), nullptr };
	awb::BatchRunSummary summary{};
	CHECK( !awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.scopeInvalidated && summary.fellBackToSerial );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_SOUND );

	/* Map clear & reload invalidates snapshot cleanly */
	CM_WorldTraceRelease( &roWorld );
	CM_ReadOnlyMapClearing();
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );
	CM_ReadOnlyMapCleared();
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

	cmWorldTraceMemoryStats_t mCleared{};
	CM_WorldTraceGetMemoryStats( &mCleared );
	CHECK( mCleared.totalAllocatedBytes == 0u );

	/* Reload map and verify batch succeeds again */
	world.Build( 6, COM_GAME_QUAKE3, false, false );
	CHECK( CM_WorldTraceAcquire( &roWorld, &pin ) == CM_RO_OK );
	CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool1, &bytes1 ) == CM_RO_OK );
	adapter.world = &roWorld;
	adapter.scratchPool = pool1;
	req.world = &roWorld;
	req.worldPin = pin;
	CHECK( awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.executedViaJobPool && summary.ownerFallbackItems == 0u );
	CM_WorldTraceRelease( &roWorld );

	Jobs_QuiesceForError( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND );
	cmWorldTraceMemoryStats_t mQuiesce{};
	CM_WorldTraceGetMemoryStats( &mQuiesce );
	CHECK( mQuiesce.totalAllocatedBytes == 0u );
	CHECK( Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND ) == 0u );
	CHECK( g_ownerViolations.load() == 0u );
	std::printf( "[PASS] Real map lifecycle, SOUND scope loss, scratch-pool reuse, and error quiesce\n" );
}

/* =========================================================================
 * Test 4: Optional real retail IBSP v46 parity
 * ========================================================================= */

void FindOpenListenerPoint( const vec3_t wmin, const vec3_t wmax, float outListener[3] ) {
	vec3_t center = {
		0.5f * ( wmin[0] + wmax[0] ),
		0.5f * ( wmin[1] + wmax[1] ),
		0.5f * ( wmin[2] + wmax[2] )
	};
	if ( ( CM_PointContents( center, 0 ) & CONTENTS_SOLID ) == 0 ) {
		VectorCopy( center, outListener );
		return;
	}
	uint64_t rng = 0x1157E4E2ull;
	for ( int attempt = 0; attempt < 4096; ++attempt ) {
		vec3_t p = {
			wmin[0] + ( 0.15f + 0.70f * RngUnit( rng ) ) * ( wmax[0] - wmin[0] ),
			wmin[1] + ( 0.15f + 0.70f * RngUnit( rng ) ) * ( wmax[1] - wmin[1] ),
			wmin[2] + ( 0.15f + 0.70f * RngUnit( rng ) ) * ( wmax[2] - wmin[2] )
		};
		if ( ( CM_PointContents( p, 0 ) & CONTENTS_SOLID ) == 0 ) {
			VectorCopy( p, outListener );
			return;
		}
	}
	VectorCopy( center, outListener );
}

void TestRealBspAudioParity( const std::string &bspPath ) {
	LoadedIBSP46 bsp;
	SetProfile( COM_GAME_QUAKE3 );
	if ( !bsp.LoadFromFile( bspPath ) ) {
		std::fprintf( stderr, "FAIL: could not load IBSP v46 map: %s\n", bspPath.c_str() );
		++g_failures;
		return;
	}
	float listener[3];
	FindOpenListenerPoint( bsp.worldMins, bsp.worldMaxs, listener );
	VerifyParityForCurrentWorld( bspPath.c_str(), COM_GAME_QUAKE3, listener, bsp.worldMins, bsp.worldMaxs, 128u, false );
	std::printf( "[PASS] Real retail BSP audio world query parity (%s: brushes=%d patches=%zu listener=(%.0f,%.0f,%.0f))\n",
	             bspPath.c_str(), cm.numBrushes, bsp.patchStorage.size(),
	             listener[0], listener[1], listener[2] );
}

/* =========================================================================
 * Voice-heavy audio update tail benchmark (--bench / --bench-json)
 *   Measures full audio world query phase (11 env probes + N due voices)
 *   using REAL production CM_WorldBoxTraceReadOnly / CM_WorldPointContentsReadOnly
 *   vs REAL serial CM_BoxTrace / CM_PointContents across 0, 1, 2, 4, 8 workers!
 * ========================================================================= */

double Percentile( const std::vector<double> &sorted, double p ) {
	if ( sorted.empty() ) {
		return 0.0;
	}
	const double idx = p * static_cast<double>( sorted.size() - 1u );
	const size_t lo = static_cast<size_t>( std::floor( idx ) );
	const size_t hi = ( std::min )( lo + 1u, sorted.size() - 1u );
	const double frac = idx - static_cast<double>( lo );
	return sorted[lo] * ( 1.0 - frac ) + sorted[hi] * frac;
}

struct BenchEntry {
	uint32_t voices;
	uint32_t rays;
	int      workers;
	double   p50Us;
	double   p95Us;
	double   p99Us;
	double   speedupP50;
	double   speedupP95;
};

void RunRealCmAudioBenchmark( SyntheticAudioWorld &synth, const std::string &bspPath, bool jsonOut ) {
	LoadedIBSP46 bsp;
	vec3_t wmin = { -960.0f, -960.0f, -120.0f };
	vec3_t wmax = {  960.0f,  960.0f,  420.0f };
	std::string mapLabel = "synthetic_12x12_brushes_patches";

	SetProfile( COM_GAME_QUAKE3 );
	if ( !bspPath.empty() && bsp.LoadFromFile( bspPath ) ) {
		VectorCopy( bsp.worldMins, wmin );
		VectorCopy( bsp.worldMaxs, wmax );
		mapLabel = bspPath;
	} else {
		synth.Build( 12, COM_GAME_QUAKE3, false, false );
	}

	float listener[3];
	FindOpenListenerPoint( wmin, wmax, listener );
	const int occMask = CONTENTS_SOLID | CM_OpaqueLiquidMaskForGame( COM_GAME_QUAKE3 );
	const int liqMask = CM_LiquidMaskForGame( COM_GAME_QUAKE3 );

	const uint32_t voiceCounts[] = { 4u, 8u, 16u, 32u, 64u, 96u, 128u };
	const int workerCounts[] = { 0, 1, 2, 4, 8 };

	std::vector<awb::VoiceQueryInput> allVoices = BuildAudioVoices( 128u, 0xB07B3C40ull, listener, wmin, wmax );
	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envOut{};
	std::vector<awb::VoiceQueryOutput> voiceOut( 128u );
	const auto &envDirs = awb::EnvironmentProbeDirections();

	std::vector<BenchEntry> rows;
	std::vector<double> baseP50( sizeof( voiceCounts ) / sizeof( voiceCounts[0] ), 0.0 );
	std::vector<double> baseP95( sizeof( voiceCounts ) / sizeof( voiceCounts[0] ), 0.0 );
	size_t scratchBytesPerWorker = 0u;

	for ( int workers : workerCounts ) {
		InitJobsWithWorkers( workers );
		cmWorldReadOnly_t roWorld{};
		jobPin_t worldPin = JOB_PIN_INVALID_INIT;
		if ( workers > 0 ) {
			CHECK( CM_WorldTraceAcquire( &roWorld, &worldPin ) == CM_RO_OK );
			scratchBytesPerWorker = roWorld.scratchBytesPerParticipant;
		}
		cmTraceScratchPool_t *pool = nullptr;
		if ( workers > 0 ) {
			CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool, nullptr ) == CM_RO_OK );
		}
		ProductionAdapter adapter{ &roWorld, pool };

		for ( size_t vi = 0; vi < sizeof( voiceCounts ) / sizeof( voiceCounts[0] ); ++vi ) {
			const uint32_t vc = voiceCounts[vi];
			uint32_t estRays = awb::kEnvironmentProbeTotal;
			for ( uint32_t i = 0; i < vc; ++i ) {
				estRays += allVoices[i].estimatedRays;
			}

			awb::BatchConfig cfg;
			cfg.enabled = true;
			cfg.minParallelRays = 1u;
			cfg.grain = 0u;

			awb::BatchRequest req;
			req.world = &roWorld;
			req.worldPin = worldPin;
			req.ops.traceRay = &ProdTraceRay;
			req.ops.pointContents = &ProdPointContents;
			req.ops.opsUser = &adapter;
			VectorCopy( listener, req.listenerOrigin );
			req.occlusionMask = occMask;
			req.liquidMask = liqMask;
			req.skySurfaceFlag = SURF_SKY;
			req.occlusionStrength = 1.0f;
			req.includeEnvironmentProbes = true;
			req.voices = allVoices.data();
			req.voiceCount = vc;
			req.totalEstimatedRays = estRays;
			awb::BatchOutput out{ envOut.data(), voiceOut.data() };

			const int warmup = 10;
			const int iters = ( vc <= 16u ) ? 150 : 100;
			uint32_t tracedRays = 0u;

			auto runOnce = [&]() {
				if ( workers == 0 ) {
					/* True serial owner baseline (s_jobAudioTraces 0) */
					uint32_t r = 0u;
					for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
						envOut[p] = SerialProbeEnvironment( listener, envDirs[p].data(), occMask );
						++r;
					}
					for ( uint32_t i = 0; i < vc; ++i ) {
						voiceOut[i] = SerialEvaluateVoice( listener, allVoices[i].sourceOrigin, occMask, liqMask, 1.0f );
						r += voiceOut[i].raysTraced;
					}
					tracedRays = r;
				} else {
					/* Full batched frame: acquire/pool-reuse + ExecuteBatch + release */
					cmWorldReadOnly_t frameWorld{};
					jobPin_t framePin = JOB_PIN_INVALID_INIT;
					CM_WorldTraceAcquire( &frameWorld, &framePin );
					cmTraceScratchPool_t *framePool = nullptr;
					CM_WorldTraceEnsureScratchPool( &frameWorld, &framePool, nullptr );
					adapter.world = &frameWorld;
					adapter.scratchPool = framePool;
					req.world = &frameWorld;
					req.worldPin = framePin;
					awb::BatchRunSummary summary{};
					awb::ExecuteBatch( cfg, req, out, &summary );
					tracedRays = summary.totalRaysTraced;
					CM_WorldTraceRelease( &frameWorld );
				}
			};

			for ( int w = 0; w < warmup; ++w ) {
				runOnce();
			}

			std::vector<double> samples;
			samples.reserve( static_cast<size_t>( iters ) );
			for ( int it = 0; it < iters; ++it ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				runOnce();
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				samples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
			}
			std::sort( samples.begin(), samples.end() );
			const double p50 = Percentile( samples, 0.50 );
			const double p95 = Percentile( samples, 0.95 );
			const double p99 = Percentile( samples, 0.99 );
			if ( workers == 0 ) {
				baseP50[vi] = p50;
				baseP95[vi] = p95;
			}
			rows.push_back( {
				vc, tracedRays, workers, p50, p95, p99,
				( p50 > 0.0 && baseP50[vi] > 0.0 ) ? ( baseP50[vi] / p50 ) : 1.0,
				( p95 > 0.0 && baseP95[vi] > 0.0 ) ? ( baseP95[vi] / p95 ) : 1.0
			} );
		}

		if ( workers > 0 ) {
			CM_WorldTraceRelease( &roWorld );
		}
	}

	if ( jsonOut ) {
		std::string escaped;
		for ( char c : mapLabel ) {
			if ( c == '\\' || c == '"' ) {
				escaped.push_back( '\\' );
			}
			escaped.push_back( c );
		}
		std::printf( "{\n" );
		std::printf( "  \"benchmark\": \"job07_audio_world_cm_tail\",\n" );
		std::printf( "  \"map\": \"%s\",\n", escaped.c_str() );
		std::printf( "  \"brushes\": %d,\n", cm.numBrushes );
		std::printf( "  \"surfaces\": %d,\n", cm.numSurfaces );
		std::printf( "  \"scratch_bytes_per_participant\": %zu,\n", scratchBytesPerWorker );
		std::printf( "  \"detected_cpus\": %u,\n", Jobs_DetectAvailableCpus() );
		std::printf( "  \"results\": [\n" );
		for ( size_t i = 0; i < rows.size(); ++i ) {
			const BenchEntry &e = rows[i];
			std::printf( "    {\"voices\": %u, \"rays\": %u, \"workers\": %d, \"p50_us\": %.3f, \"p95_us\": %.3f, \"p99_us\": %.3f, \"speedup_p50\": %.3f, \"speedup_p95\": %.3f}%s\n",
			             e.voices, e.rays, e.workers, e.p50Us, e.p95Us, e.p99Us, e.speedupP50, e.speedupP95,
			             ( i + 1u < rows.size() ) ? "," : "" );
		}
		std::printf( "  ]\n}\n" );
	} else {
		std::printf( "=== JOB-07 Real-CM Spatial Audio Update Tail Benchmark (%s, brushes=%d, scratch=%zu B/worker, cpus=%u) ===\n",
		             mapLabel.c_str(), cm.numBrushes, scratchBytesPerWorker, Jobs_DetectAvailableCpus() );
		std::printf( "%6s | %5s | %7s | %10s | %10s | %10s | %8s | %8s\n",
		             "Voices", "Rays", "Workers", "p50 (us)", "p95 (us)", "p99 (us)", "p50 Spd", "p95 Spd" );
		std::printf( "-------+-------+---------+------------+------------+------------+----------+---------\n" );
		for ( const BenchEntry &e : rows ) {
			std::printf( "%6u | %5u | %7d | %10.2f | %10.2f | %10.2f | %7.2fx | %7.2fx\n",
			             e.voices, e.rays, e.workers, e.p50Us, e.p95Us, e.p99Us, e.speedupP50, e.speedupP95 );
		}
	}
}

} /* namespace */

int main( int argc, char **argv ) {
	bool runBench = false;
	bool benchJson = false;
	std::string bspPath;

	for ( int i = 1; i < argc; ++i ) {
		if ( !std::strcmp( argv[i], "--bench" ) ) {
			runBench = true;
		} else if ( !std::strcmp( argv[i], "--bench-json" ) ) {
			runBench = true;
			benchJson = true;
		} else if ( !std::strcmp( argv[i], "--bsp" ) && ( i + 1 ) < argc ) {
			bspPath = argv[++i];
		}
	}

	Jobs_SetThreadViolationHandler( TestThreadViolationCallback, nullptr );
	Q_SetVaOwnerThreadGuard( TestVaViolationCallback );

	cm_noAreas = Cvar_Get( "cm_noAreas", "0", 0 );
	cm_noCurves = Cvar_Get( "cm_noCurves", "0", 0 );
	cm_playerCurveClip = Cvar_Get( "cm_playerCurveClip", "1", 0 );
	cm_curveClipHack = Cvar_Get( "cm_curveClipHack", "0", 0 );
	com_developer = Cvar_Get( "developer", "0", 0 );

	SyntheticAudioWorld world;

	if ( !runBench ) {
		TestMultiProfileRealCollisionParity( world );
		TestConcurrentAudioAndGameplayInterleaving( world );
		TestRealMapLifecycleAndPoolReuse( world );
		if ( !bspPath.empty() ) {
			TestRealBspAudioParity( bspPath );
		}
		if ( g_failures == 0 ) {
			std::printf( "ALL JOB-07 REAL-COLLISION INTEGRATION TESTS PASSED (0 owner-thread violations)\n" );
		}
	} else {
		RunRealCmAudioBenchmark( world, bspPath, benchJson );
	}

	CM_WorldTraceReleaseScratchPool();
	Jobs_Shutdown();
	FreeHunkAllocations();
	return ( g_failures == 0 && g_ownerViolations.load() == 0u ) ? EXIT_SUCCESS : EXIT_FAILURE;
}
