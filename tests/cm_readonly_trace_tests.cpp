/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

/*
 * Comprehensive verification & microbenchmark suite for JOB-06 read-only
 * world collision queries (`code/qcommon/cm_readonly.h` / `cm_readonly.c`).
 *
 * Links the real production collision modules:
 *   cm_readonly.c, cm_trace.c, cm_patch.c, cm_test.c, cm_polylib.c,
 *   cm_mohaa_terrain.c, cm_mohaa_fence.c, jobs.cpp, q_math.c, q_shared.c
 *
 * Coverage:
 *   1. Pure C caller ABI & linkage check (`tests/cm_readonly_c_caller.c`).
 *   2. Bit-for-bit parity vs serial CM_BoxTrace / CM_TransformedBoxTrace /
 *      CM_PointContents / CM_TransformedPointContents / CM_PointLeafnum /
 *      CM_ClusterPVS over:
 *        - Multi-leaf BSP brushes (axial, slanted/beveled, multi-contents,
 *          distinct surfaceFlags and shaderNums, multi-leaf shared brushes).
 *        - Real Bezier patches built via CM_GeneratePatchCollide.
 *        - Inline submodels (translated + rotated transformed sweeps/points).
 *        - MOHAA terrain patches (CM_MOHAA_GenerateTerrainCollide, point, box,
 *          and sphere/cylinder sweeps with cm_ter_usesphere 0 and 1).
 *        - MOHAA fence-mask brushes (opaque bars, transparent gaps,
 *          MOHAA_SURF_BACKSIDE exit hit, solid box sweep).
 *        - Profile-specific collision rules: Q3, QL, Q3Test 1.02, Q3Test 1.08,
 *          RTCW SP, RTCW MP, MOHAA (including cvar snapshots).
 *        - Point rays, symmetric & asymmetric boxes, capsules, zero-length
 *          position tests, grazing/boundary/NaN/Inf/huge-coordinate rays.
 *   3. Forced uint32 stamp wrap every 3 traces across brushes, patches, and
 *      terrain.
 *   4. Temp-model / out-of-range fallback routing (BOX_MODEL_HANDLE,
 *      CAPSULE_MODEL_HANDLE, RTCW 510/511, negative/OOB) with both
 *      allowOwnerFallback=0 and allowOwnerFallback=1.
 *   5. Concurrent interleaving parity test: multi-worker read-only audio-style
 *      batches running simultaneously alongside main-thread serial gameplay
 *      CM_BoxTrace / CM_PointContents calls — proving zero interference with
 *      serial results, c_traces, c_brush_traces, c_patch_traces,
 *      c_pointcontents, cm.checkcount, and CM_LastTraceShaderNum(), plus zero
 *      JOBS_ASSERT_OWNER_THREAD violations.
 *   6. Scope/pin/memory-accounting/teardown/error-quiesce lifecycle tests.
 *   7. Optional real retail IBSP v46 map parity + benchmark (`--bsp <file>`).
 *   8. `--bench` / `--bench-json` throughput & crossover microbenchmark across
 *      1..4096 rays x 0, 1, 2, 4, 8, 16 workers.
 */

extern "C" {
#include "cm_local.h"
#include "cm_readonly.h"
#include "cm_patch.h"
#include "cm_mohaa_terrain.h"
#include "cm_mohaa_fence.h"

int CM_ReadOnlyRunCCallerCheck( const vec3_t rayStart,
                                const vec3_t rayEnd,
                                int brushmask,
                                const trace_t *expectedWorldTrace,
                                int expectedContents,
                                int expectedLeaf );
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

/* =========================================================================
 * Minimal owner-guarded engine stubs (real collision modules link against
 * these; ANY forbidden call from a worker trips JOBS_ASSERT_OWNER_THREAD!)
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
static cplane_t         g_tempBoxPlanes[12];
static cbrushside_t     g_tempBoxSides[6];
static cbrush_t         g_tempBoxBrush;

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
	if ( capsule && !cm.tempModelsAreBoxes ) {
		return CM_TemporaryModelHandle( qtrue );
	}
	g_tempBoxPlanes[0].dist = maxs[0];
	g_tempBoxPlanes[1].dist = -maxs[0];
	g_tempBoxPlanes[2].dist = mins[0];
	g_tempBoxPlanes[3].dist = -mins[0];
	g_tempBoxPlanes[4].dist = maxs[1];
	g_tempBoxPlanes[5].dist = -maxs[1];
	g_tempBoxPlanes[6].dist = mins[1];
	g_tempBoxPlanes[7].dist = -mins[1];
	g_tempBoxPlanes[8].dist = maxs[2];
	g_tempBoxPlanes[9].dist = -maxs[2];
	g_tempBoxPlanes[10].dist = mins[2];
	g_tempBoxPlanes[11].dist = -mins[2];
	VectorCopy( mins, g_tempBoxBrush.bounds[0] );
	VectorCopy( maxs, g_tempBoxBrush.bounds[1] );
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

void SetCvarInt( cvar_t *cv, int value ) {
	if ( !cv ) {
		return;
	}
	cv->integer = value;
	cv->value = static_cast<float>( value );
}

void SetProfile( comGameId_t id, int handleLimit = 256, q3testReleaseId_t q3tId = Q3TEST_RELEASE_NONE ) {
	std::memset( &g_profile, 0, sizeof( g_profile ) );
	g_profile.id = id;
	g_profile.collisionModelHandleCount = handleLimit;
	if ( id == COM_GAME_Q3TEST && q3tId != Q3TEST_RELEASE_NONE ) {
		std::memset( &g_q3testRelease, 0, sizeof( g_q3testRelease ) );
		g_q3testRelease.id = q3tId;
		g_q3testHasRelease = 1;
	} else {
		g_q3testHasRelease = 0;
	}
}

/* =========================================================================
 * Bit-for-bit trace equality (handles NaN endpos safely for adversarial rays)
 * ========================================================================= */

bool FloatBitsEqualOrBothNaN( float a, float b ) {
	if ( std::isnan( a ) && std::isnan( b ) ) {
		return true;
	}
	uint32_t ua = 0u, ub = 0u;
	std::memcpy( &ua, &a, sizeof( ua ) );
	std::memcpy( &ub, &b, sizeof( ub ) );
	return ua == ub;
}

bool TracesBitEqual( const trace_t &a, const trace_t &b, bool allowNaNEndpos = false ) {
	if ( a.allsolid != b.allsolid ||
	     a.startsolid != b.startsolid ||
	     a.surfaceFlags != b.surfaceFlags ||
	     a.contents != b.contents ||
	     a.entityNum != b.entityNum ||
	     a.plane.type != b.plane.type ||
	     a.plane.signbits != b.plane.signbits ) {
		return false;
	}
	if ( !FloatBitsEqualOrBothNaN( a.fraction, b.fraction ) ||
	     !FloatBitsEqualOrBothNaN( a.plane.dist, b.plane.dist ) ) {
		return false;
	}
	for ( int i = 0; i < 3; ++i ) {
		if ( !FloatBitsEqualOrBothNaN( a.plane.normal[i], b.plane.normal[i] ) ) {
			return false;
		}
		if ( allowNaNEndpos ) {
			if ( !FloatBitsEqualOrBothNaN( a.endpos[i], b.endpos[i] ) ) {
				return false;
			}
		} else {
			uint32_t ua = 0u, ub = 0u;
			std::memcpy( &ua, &a.endpos[i], sizeof( ua ) );
			std::memcpy( &ub, &b.endpos[i], sizeof( ub ) );
			if ( ua != ub ) {
				return false;
			}
		}
	}
	return true;
}

/* =========================================================================
 * Deterministic synthetic world builder (brushes, patches, submodels,
 * MOHAA terrain, MOHAA fence, PVS, multi-leaf BSP tree)
 * ========================================================================= */

struct SyntheticWorld {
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

	/* MOHAA fence structures */
	cmMOHAAFence_t                     mohaaFence{};
	std::vector<cmMOHAAFenceMask_t *>  fenceShaderMasks;
	cmMOHAAFenceMask_t                 fenceMask{};
	std::vector<byte>                  fenceMaskBits;
	std::vector<dsideEquationMOHAA_t>  fenceEquations;
	std::vector<int>                   fenceSideEquations;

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
		/* First 6 axial sides follow id Tech 3 CM_BoundBrush order: -X,+X,-Y,+Y,-Z,+Z */
		const int pNegX = AddPlane( -1.0f, 0.0f, 0.0f, -minx );
		const int pPosX = AddPlane(  1.0f, 0.0f, 0.0f,  maxx );
		const int pNegY = AddPlane(  0.0f, -1.0f, 0.0f, -miny );
		const int pPosY = AddPlane(  0.0f,  1.0f, 0.0f,  maxy );
		const int pNegZ = AddPlane(  0.0f, 0.0f, -1.0f, -minz );
		const int pPosZ = AddPlane(  0.0f, 0.0f,  1.0f,  maxz );

		const int sidePlanes[6] = { pNegX, pPosX, pNegY, pPosY, pNegZ, pPosZ };
		for ( int s = 0; s < 6; ++s ) {
			cbrushside_t side{};
			side.plane = reinterpret_cast<cplane_t *>( static_cast<uintptr_t>( sidePlanes[s] ) );
			side.surfaceFlags = surfaceFlags | ( ( s == 1 ) ? backsideFlags : 0 );
			side.shaderNum = shaderNum;
			brushsides.push_back( side );
		}

		int numSides = 6;
		if ( addBevel ) {
			/* 45-degree slanted top-front bevel plane */
			const float invSqrt2 = 0.7071067811865475f;
			const float midX = 0.5f * ( minx + maxx );
			const float midZ = 0.5f * ( minz + maxz );
			const float d = invSqrt2 * ( midX + maxz ) - 0.15f * ( maxx - minx );
			const int pBevel = AddPlane( invSqrt2, 0.0f, invSqrt2, d > ( invSqrt2 * ( minx + minz ) ) ? d : ( invSqrt2 * ( midX + midZ ) ) );
			cbrushside_t bside{};
			bside.plane = reinterpret_cast<cplane_t *>( static_cast<uintptr_t>( pBevel ) );
			bside.surfaceFlags = surfaceFlags | SURF_METALSTEPS;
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

	void Build( int gridPerAxis, bool includeFence, bool includeTerrain ) {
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

		/* Reserve extra space so temporary box brush can be appended after world brushes. */
		for ( int s = 0; s < 16; ++s ) {
			dshader_t sh{};
			std::snprintf( sh.shader, sizeof( sh.shader ), "textures/test/mat_%d", s );
			sh.contentFlags = CONTENTS_SOLID;
			sh.surfaceFlags = ( s == 1 ) ? SURF_SKY : ( ( s == 2 ) ? SURF_METALSTEPS : 0 );
			shaders.push_back( sh );
		}

		/* Build world brushes across [-1024, 1024]^2 x [-256, 512]. */
		/* Floor & sky ceiling */
		AddAxisAlignedBrush( -1024.0f, -1024.0f, -256.0f, 1024.0f, 1024.0f, -128.0f, CONTENTS_SOLID, 0, 0 );
		AddAxisAlignedBrush( -1024.0f, -1024.0f, 448.0f, 1024.0f, 1024.0f, 512.0f, CONTENTS_SOLID, SURF_SKY, 1 );

		/* Water pool brush */
		AddAxisAlignedBrush( -320.0f, -320.0f, -128.0f, -64.0f, -64.0f, 32.0f, CONTENTS_WATER, 0, 3 );
		/* Slime / lava brush */
		AddAxisAlignedBrush( 128.0f, -320.0f, -128.0f, 320.0f, -128.0f, 16.0f, CONTENTS_LAVA, 0, 4 );
		/* Playerclip brush */
		AddAxisAlignedBrush( -96.0f, 160.0f, -128.0f, 96.0f, 224.0f, 192.0f, CONTENTS_PLAYERCLIP, SURF_NODAMAGE, 5 );

		/* Grid of pillars, walls, and beveled ramps for rich BSP/ray traversal */
		const float span = 1600.0f;
		const float step = span / static_cast<float>( gridPerAxis );
		for ( int gx = 0; gx < gridPerAxis; ++gx ) {
			for ( int gy = 0; gy < gridPerAxis; ++gy ) {
				const float cx = -800.0f + ( static_cast<float>( gx ) + 0.5f ) * step;
				const float cy = -800.0f + ( static_cast<float>( gy ) + 0.5f ) * step;
				const float hx = step * 0.24f;
				const float hy = step * 0.24f;
				const float topZ = 64.0f + static_cast<float>( ( gx * 37 + gy * 53 ) % 240 );
				const bool bevel = ( ( gx + gy ) % 3 == 0 );
				const int shaderId = 2 + ( ( gx + gy ) % 6 );
				const int surfFlags = ( ( gx + gy ) & 1 ) ? SURF_METALSTEPS : 0;
				AddAxisAlignedBrush( cx - hx, cy - hy, -128.0f, cx + hx, cy + hy, topZ,
				                     CONTENTS_SOLID, surfFlags, shaderId, bevel );
			}
		}

		/* Long shared wall brushes crossing multiple BSP split planes (stresses checkcount dedup!) */
		AddAxisAlignedBrush( -640.0f, -16.0f, -128.0f, 640.0f, 16.0f, 160.0f, CONTENTS_SOLID, SURF_METALSTEPS, 6, true );
		AddAxisAlignedBrush( -16.0f, -640.0f, -128.0f, 16.0f, 640.0f, 96.0f, CONTENTS_SOLID, 0, 7 );

		/* Optional MOHAA fence brush (shaderNum = 8) at x in [380, 396], y in [-128, 128], z in [-128, 128] */
		int fenceBrushIdx = -1;
		int fenceFirstSide = -1;
		if ( includeFence ) {
			fenceFirstSide = static_cast<int>( brushsides.size() );
			fenceBrushIdx = AddAxisAlignedBrush( 380.0f, -128.0f, -128.0f, 396.0f, 128.0f, 128.0f,
			                                     MOHAA_CONTENTS_FENCE | CONTENTS_SOLID,
			                                     0, 8, false, MOHAA_SURF_BACKSIDE );
		}

		/* Submodel 1 brush (moving/rotating door) and Submodel 2 brush (rotating ramp) */
		const int sub1Brush = AddAxisAlignedBrush( -48.0f, -16.0f, -64.0f, 48.0f, 16.0f, 64.0f,
		                                           CONTENTS_SOLID, SURF_METALSTEPS, 9, false );
		const int sub2Brush = AddAxisAlignedBrush( -40.0f, -40.0f, -40.0f, 40.0f, 40.0f, 40.0f,
		                                           CONTENTS_SOLID, 0, 10, true );

		const int worldBrushCount = sub1Brush;

		/* Real Bezier patches built with CM_GeneratePatchCollide */
		surfaces.resize( 8u, nullptr );
		patchStorage.resize( 2u );

		/* Patch 0: curved ramp/arch spanning x in [-256, 256], y in [256, 512] */
		{
			vec3_t pts[9];
			for ( int j = 0; j < 3; ++j ) {
				for ( int i = 0; i < 3; ++i ) {
					const float x = -256.0f + static_cast<float>( i ) * 256.0f;
					const float y = 256.0f + static_cast<float>( j ) * 128.0f;
					const float z = ( i == 1 ) ? 140.0f : 16.0f;
					VectorSet( pts[j * 3 + i], x, y, z );
				}
			}
			patchStorage[0].checkcount = 0;
			patchStorage[0].contents = CONTENTS_SOLID;
			patchStorage[0].surfaceFlags = SURF_METALSTEPS;
			patchStorage[0].shaderNum = 11;
			patchStorage[0].pc = CM_GeneratePatchCollide( 3, 3, pts, SUBDIVIDE_DISTANCE );
			surfaces[2] = &patchStorage[0];
		}

		/* Patch 1: angled 3x3 curved wall at x in [-512, -256], y in [-256, 0] */
		{
			vec3_t pts[9];
			for ( int j = 0; j < 3; ++j ) {
				for ( int i = 0; i < 3; ++i ) {
					const float x = -512.0f + static_cast<float>( i ) * 128.0f;
					const float y = -256.0f + static_cast<float>( j ) * 128.0f;
					const float z = -64.0f + static_cast<float>( i ) * 80.0f + ( ( j == 1 ) ? 32.0f : 0.0f );
					VectorSet( pts[j * 3 + i], x, y, z );
				}
			}
			patchStorage[1].checkcount = 0;
			patchStorage[1].contents = CONTENTS_SOLID;
			patchStorage[1].surfaceFlags = SURF_NODAMAGE;
			patchStorage[1].shaderNum = 12;
			patchStorage[1].pc = CM_GeneratePatchCollide( 3, 3, pts, SUBDIVIDE_DISTANCE );
			surfaces[5] = &patchStorage[1];
		}

		/* Optional MOHAA terrain patches built with CM_MOHAA_GenerateTerrainCollide */
		if ( includeTerrain ) {
			CM_MOHAA_PrepareTerrainCollide();
			terrain.resize( 2u );
			for ( int t = 0; t < 2; ++t ) {
				dterrainPatchMOHAA_t raw{};
				raw.flags = static_cast<uint8_t>( t == 1 ? MOHAA_TERPATCH_FLIP : 0 );
				raw.x = static_cast<int8_t>( t == 0 ? -8 : 0 ); /* [-512,0] and [0,512] */
				raw.y = static_cast<int8_t>( -8 );              /* [-512,0] */
				raw.iBaseHeight = static_cast<int16_t>( -96 );
				raw.iShader = 13u;
				for ( int j = 0; j < 9; ++j ) {
					for ( int i = 0; i < 9; ++i ) {
						const int h = ( ( i * 7 + j * 11 + t * 5 ) % 30 ) + 4;
						raw.heightmap[j * 9 + i] = static_cast<byte>( h );
					}
				}
				std::memset( &terrain[static_cast<size_t>( t )], 0, sizeof( cmTerrain_t ) );
				CM_MOHAA_GenerateTerrainCollide( &raw, &terrain[static_cast<size_t>( t )].tc );
				terrain[static_cast<size_t>( t )].contents = CONTENTS_SOLID;
				terrain[static_cast<size_t>( t )].surfaceFlags = SURF_METALSTEPS;
				terrain[static_cast<size_t>( t )].shaderNum = 13 + t;
			}
		}

		/* Build a 3-level BSP tree (7 internal nodes -> 8 spatial octant leaves):
		 *   node 0: split X = 0
		 *   node 1,2: split Y = 0
		 *   node 3,4,5,6: split Z = 64
		 * Every brush/patch/terrain intersecting a leaf's octant box is added to that leaf,
		 * so multi-octant brushes/patches/terrain naturally appear in multiple leaves! */
		const int splitPlaneX = AddPlane( 1.0f, 0.0f, 0.0f, 0.0f );
		const int splitPlaneY = AddPlane( 0.0f, 1.0f, 0.0f, 0.0f );
		const int splitPlaneZ = AddPlane( 0.0f, 0.0f, 1.0f, 64.0f );

		/* Fix up plane and brushside pointers now that planes/brushsides will not grow again */
		for ( cbrushside_t &side : brushsides ) {
			const size_t idx = static_cast<size_t>( reinterpret_cast<uintptr_t>( side.plane ) );
			side.plane = &planes[idx];
		}
		for ( cbrush_t &b : brushes ) {
			const size_t idx = static_cast<size_t>( reinterpret_cast<uintptr_t>( b.sides ) );
			b.sides = &brushsides[idx];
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

		/* Inline submodel leaf brush entries appended into leafbrushes */
		const int sub1LeafBrushOfs = static_cast<int>( leafbrushes.size() );
		leafbrushes.push_back( sub1Brush );
		const int sub2LeafBrushOfs = static_cast<int>( leafbrushes.size() );
		leafbrushes.push_back( sub2Brush );

		/* Submodels: 0 = world, 1 = door, 2 = beveled block */
		cmodels.resize( 3u );
		std::memset( cmodels.data(), 0, cmodels.size() * sizeof( cmodel_t ) );
		VectorSet( cmodels[0].mins, -1024, -1024, -256 );
		VectorSet( cmodels[0].maxs, 1024, 1024, 512 );

		VectorCopy( brushes[static_cast<size_t>( sub1Brush )].bounds[0], cmodels[1].mins );
		VectorCopy( brushes[static_cast<size_t>( sub1Brush )].bounds[1], cmodels[1].maxs );
		cmodels[1].leaf.firstLeafBrush = sub1LeafBrushOfs;
		cmodels[1].leaf.numLeafBrushes = 1;

		VectorCopy( brushes[static_cast<size_t>( sub2Brush )].bounds[0], cmodels[2].mins );
		VectorCopy( brushes[static_cast<size_t>( sub2Brush )].bounds[1], cmodels[2].maxs );
		cmodels[2].leaf.firstLeafBrush = sub2LeafBrushOfs;
		cmodels[2].leaf.numLeafBrushes = 1;

		/* Visibility table (8 clusters, 4 bytes per row) */
		visibility.assign( 8u * 4u, 0xFFu );

		/* Build MOHAA fence checkerboard mask (8x8 pixels: alternating opaque/open 16-unit bars) */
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
			std::snprintf( fenceMask.name, sizeof( fenceMask.name ), "textures/test/fence.tga" );
			fenceMask.width = 8;
			fenceMask.height = 8;
			fenceMask.data = fenceMaskBits.data();
			fenceMask.alwaysPass = qfalse;

			fenceShaderMasks.assign( shaders.size(), nullptr );
			fenceShaderMasks[8] = &fenceMask;

			/* Equation 0 (front side): s = y / 128, t = z / 128 */
			/* Equation 1 (back side shifted by 1/8 pixel so entry open can still hit backside!) */
			fenceEquations.resize( 2u );
			std::memset( fenceEquations.data(), 0, fenceEquations.size() * sizeof( dsideEquationMOHAA_t ) );
			fenceEquations[0].fSeq[1] = 1.0f / 128.0f;
			fenceEquations[0].fTeq[2] = 1.0f / 128.0f;
			fenceEquations[1].fSeq[1] = 1.0f / 128.0f;
			fenceEquations[1].fSeq[3] = 0.125f; /* shifts phase by 1 checkerboard cell */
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

		/* Initialize temporary box hull (for serial fallback comparison tests) */
		std::memset( &g_tempBoxModel, 0, sizeof( g_tempBoxModel ) );
		std::memset( g_tempBoxPlanes, 0, sizeof( g_tempBoxPlanes ) );
		std::memset( g_tempBoxSides, 0, sizeof( g_tempBoxSides ) );
		std::memset( &g_tempBoxBrush, 0, sizeof( g_tempBoxBrush ) );
		for ( int i = 0; i < 6; ++i ) {
			const int side = i & 1;
			g_tempBoxSides[i].plane = &g_tempBoxPlanes[i * 2 + side];
			g_tempBoxSides[i].surfaceFlags = 0;
			cplane_t *p0 = &g_tempBoxPlanes[i * 2];
			p0->type = static_cast<byte>( i >> 1 );
			p0->normal[i >> 1] = 1.0f;
			SetPlaneSignbits( p0 );
			cplane_t *p1 = &g_tempBoxPlanes[i * 2 + 1];
			p1->type = static_cast<byte>( 3 + ( i >> 1 ) );
			p1->normal[i >> 1] = -1.0f;
			SetPlaneSignbits( p1 );
		}
		/* Put g_tempBoxBrush at the end of brushes[] so serial CM_TraceThroughLeaf can index it */
		const int tempBrushIdx = static_cast<int>( brushes.size() );
		g_tempBoxBrush.numsides = 6;
		g_tempBoxBrush.sides = g_tempBoxSides;
		g_tempBoxBrush.contents = CONTENTS_BODY;
		brushes.push_back( g_tempBoxBrush );
		const int tempLeafBrushOfs = static_cast<int>( leafbrushes.size() );
		leafbrushes.push_back( tempBrushIdx );
		g_tempBoxModel.leaf.firstLeafBrush = tempLeafBrushOfs;
		g_tempBoxModel.leaf.numLeafBrushes = 1;

		/* Populate global cm */
		std::memset( &cm, 0, sizeof( cm ) );
		std::snprintf( cm.name, sizeof( cm.name ), "maps/synthetic_job06.bsp" );
		cm.numShaders = static_cast<int>( shaders.size() );
		cm.shaders = shaders.data();
		cm.numPlanes = static_cast<int>( planes.size() );
		cm.planes = planes.data();
		cm.numBrushSides = static_cast<int>( brushsides.size() );
		cm.brushsides = brushsides.data();
		cm.numBrushes = tempBrushIdx; /* excludes temp hull brush */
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
		cm.checksum = 0x5A06BEEFu;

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

		/* Keep temp box brush synced inside brushes[tempBrushIdx] */
		brushes[static_cast<size_t>( tempBrushIdx )] = g_tempBoxBrush;
		CM_WorldTraceRefreshForCurrentMap();
	}

	void SyncTempBoxToBrushes( const vec3_t mins, const vec3_t maxs, int capsule ) {
		CM_TempBoxModel( mins, maxs, capsule );
		if ( cm.brushes && static_cast<size_t>( cm.numBrushes ) < brushes.size() ) {
			brushes[static_cast<size_t>( cm.numBrushes )] = g_tempBoxBrush;
		}
	}
};

/* =========================================================================
 * Optional real IBSP v46 loader (for --bsp <path-to-q3-map.bsp>)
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

		/* Build patches */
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

		/* Submodels */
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
				cmodels[static_cast<size_t>( i )].leaf.firstLeafSurface = static_cast<int>( leafsurfaces.size() );
				cmodels[static_cast<size_t>( i )].leaf.numLeafSurfaces = inMd[i].numSurfaces;
				for ( int k = 0; k < inMd[i].numSurfaces; ++k ) {
					leafsurfaces.push_back( inMd[i].firstSurface + k );
				}
			}
		}
		VectorCopy( cmodels[0].mins, worldMins );
		VectorCopy( cmodels[0].maxs, worldMaxs );

		const int clusterBytes = ( maxCluster + 31 ) & ~31;
		visibility.assign( static_cast<size_t>( clusterBytes > 0 ? clusterBytes : 32 ), 0xFFu );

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
		cm.numLeafSurfaces = static_cast<int>( leafsurfaces.size() );
		cm.leafsurfaces = leafsurfaces.data();
		cm.numSurfaces = numSf;
		cm.surfaces = surfaces.data();
		cm.numSubModels = numMd;
		cm.cmodels = cmodels.data();
		cm.numClusters = maxCluster;
		cm.clusterBytes = clusterBytes > 0 ? clusterBytes : 32;
		cm.visibility = visibility.data();
		cm.vised = qfalse;
		cm.checksum = 0x1B504600u;

		CM_WorldTraceRefreshForCurrentMap();
		return true;
	}
};

/* =========================================================================
 * Deterministic PRNG for ray / box / capsule / adversarial test generation
 * ========================================================================= */

struct Rng {
	uint64_t state;
	explicit Rng( uint64_t seed ) : state( seed ? seed : 0x9E3779B97F4A7C15ull ) {}

	uint32_t NextU32() {
		uint64_t x = state;
		x ^= x >> 12;
		x ^= x << 25;
		x ^= x >> 27;
		state = x;
		return static_cast<uint32_t>( ( x * 0x2545F4914F6CDD1Dull ) >> 32 );
	}

	float Range( float lo, float hi ) {
		const float u = static_cast<float>( NextU32() & 0xFFFFFFu ) / static_cast<float>( 0x1000000u );
		return lo + u * ( hi - lo );
	}
};

std::vector<cmTraceRequest_t> BuildMixedRequests( uint32_t count,
                                                  uint64_t seed,
                                                  const vec3_t mins,
                                                  const vec3_t maxs,
                                                  int numSubModels,
                                                  bool includeMohaaFenceMask ) {
	Rng rng( seed );
	std::vector<cmTraceRequest_t> reqs( count );

	for ( uint32_t i = 0u; i < count; ++i ) {
		cmTraceRequest_t &r = reqs[i];
		std::memset( &r, 0, sizeof( r ) );
		for ( int a = 0; a < 3; ++a ) {
			r.start[a] = rng.Range( mins[a], maxs[a] );
			r.end[a] = rng.Range( mins[a], maxs[a] );
		}

		const uint32_t kind = i % 10u;
		if ( kind < 5u ) {
			/* Audio-style point ray */
			r.model = 0;
			r.brushmask = CONTENTS_SOLID | CONTENTS_LAVA | CONTENTS_SLIME |
			              ( includeMohaaFenceMask ? MOHAA_CONTENTS_FENCE : 0 );
			r.flags = CM_TRACE_REQ_NONE;
		} else if ( kind == 5u ) {
			/* Symmetric box sweep */
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
			r.model = 0;
			r.brushmask = CONTENTS_SOLID | CONTENTS_PLAYERCLIP;
			r.flags = CM_TRACE_REQ_NONE;
		} else if ( kind == 6u ) {
			/* Asymmetric box sweep */
			VectorSet( r.mins, -12.0f, -18.0f, -10.0f );
			VectorSet( r.maxs,  20.0f,  14.0f,  46.0f );
			r.model = 0;
			r.brushmask = CONTENTS_SOLID | CONTENTS_WATER | CONTENTS_PLAYERCLIP;
			r.flags = CM_TRACE_REQ_NONE;
		} else if ( kind == 7u ) {
			/* Capsule sweep */
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
			r.model = 0;
			r.brushmask = CONTENTS_SOLID | CONTENTS_PLAYERCLIP;
			r.flags = CM_TRACE_REQ_CAPSULE;
		} else if ( kind == 8u ) {
			/* Zero-length position test */
			VectorCopy( r.start, r.end );
			if ( ( i / 10u ) & 1u ) {
				VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
				VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
				r.flags = ( ( i / 20u ) & 1u ) ? CM_TRACE_REQ_CAPSULE : CM_TRACE_REQ_NONE;
			}
			r.model = 0;
			r.brushmask = CONTENTS_SOLID | CONTENTS_WATER | CONTENTS_PLAYERCLIP;
		} else {
			/* Inline submodel transformed trace (translated + rotated!) */
			r.model = ( numSubModels > 1 ) ? ( 1 + static_cast<int>( i % static_cast<uint32_t>( numSubModels - 1 ) ) ) : 0;
			r.brushmask = CONTENTS_SOLID;
			r.flags = static_cast<uint32_t>( CM_TRACE_REQ_TRANSFORMED ) |
			          static_cast<uint32_t>( ( i & 1u ) ? CM_TRACE_REQ_CAPSULE : CM_TRACE_REQ_NONE );
			if ( ( i & 2u ) != 0u ) {
				VectorSet( r.mins, -10.0f, -10.0f, -16.0f );
				VectorSet( r.maxs,  10.0f,  10.0f,  16.0f );
			}
			VectorSet( r.origin, rng.Range( -64.0f, 64.0f ), rng.Range( -64.0f, 64.0f ), rng.Range( -64.0f, 64.0f ) );
			VectorSet( r.angles, rng.Range( -35.0f, 35.0f ), rng.Range( -180.0f, 180.0f ), rng.Range( -20.0f, 20.0f ) );
			/* Keep start/end near the submodel so many rays actually hit it! */
			for ( int a = 0; a < 3; ++a ) {
				r.start[a] = r.origin[a] + rng.Range( -120.0f, 120.0f );
				r.end[a] = r.origin[a] + rng.Range( -120.0f, 120.0f );
			}
		}
	}

	return reqs;
}

void RunSerialRequest( const cmTraceRequest_t &req, trace_t *outTrace, int *outShaderNum ) {
	const qboolean capsule = ( req.flags & CM_TRACE_REQ_CAPSULE ) ? qtrue : qfalse;
	if ( req.flags & CM_TRACE_REQ_TRANSFORMED ) {
		CM_TransformedBoxTrace( outTrace, req.start, req.end, req.mins, req.maxs,
		                        req.model, req.brushmask, req.origin, req.angles, capsule );
	} else {
		CM_BoxTrace( outTrace, req.start, req.end, req.mins, req.maxs,
		             req.model, req.brushmask, capsule );
	}
	if ( outShaderNum ) {
		*outShaderNum = CM_LastTraceShaderNum();
	}
}

void InitJobsWithWorkers( int workers ) {
	Jobs_Shutdown();
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = workers;
	cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
	const jobInitResult_t r = Jobs_Init( &cfg );
	CHECK( r == JOB_INIT_OK || r == JOB_INIT_FALLBACK_INLINE );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_ALL );
}

/* =========================================================================
 * Test 1: Pure C caller & basic API contract
 * ========================================================================= */

void TestCCaller( SyntheticWorld &world ) {
	SetProfile( COM_GAME_QUAKE3 );
	world.Build( 4, false, false );
	InitJobsWithWorkers( 4 );

	vec3_t start = { -500.0f, -200.0f, 10.0f };
	vec3_t end   = {  500.0f,  200.0f, 10.0f };
	trace_t expected{};
	CM_BoxTrace( &expected, start, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	const int expectedContents = CM_PointContents( start, 0 );
	const int expectedLeaf = CM_PointLeafnum( start );

	const int rc = CM_ReadOnlyRunCCallerCheck( start, end, CONTENTS_SOLID,
	                                           &expected, expectedContents, expectedLeaf );
	CHECK( rc == 0 );
	CHECK( g_ownerViolations.load() == 0u );
}

/* =========================================================================
 * Test 2: Full bit-for-bit parity across brushes, patches, inline models,
 *         MOHAA terrain & fence, point contents, PVS, and all profile rules
 * ========================================================================= */

void TestComprehensiveParity( SyntheticWorld &world ) {
	SetProfile( COM_GAME_MOHAA );
	world.Build( 6, true, true );
	InitJobsWithWorkers( 4 );

	vec3_t wmin = { -960.0f, -960.0f, -220.0f };
	vec3_t wmax = {  960.0f,  960.0f,  480.0f };
	std::vector<cmTraceRequest_t> reqs = BuildMixedRequests( 640u, 0xCAFEBABE1234ull, wmin, wmax, cm.numSubModels, true );

	/* Append targeted fence rays (opaque cell, transparent cell, backside hit, solid box) */
	{
		for ( int row = 0; row < 8; ++row ) {
			for ( int col = 0; col < 8; ++col ) {
				cmTraceRequest_t r{};
				const float y = -120.0f + static_cast<float>( col ) * 16.0f + 8.0f;
				const float z = -120.0f + static_cast<float>( row ) * 16.0f + 8.0f;
				VectorSet( r.start, 350.0f, y, z );
				VectorSet( r.end,   430.0f, y, z );
				r.model = 0;
				r.brushmask = CONTENTS_SOLID | MOHAA_CONTENTS_FENCE;
				r.flags = CM_TRACE_REQ_NONE;
				reqs.push_back( r );
			}
		}
		/* Box sweep through fence (must collide solid regardless of alpha mask) */
		cmTraceRequest_t boxFence{};
		VectorSet( boxFence.start, 340.0f, 8.0f, 8.0f );
		VectorSet( boxFence.end,   440.0f, 8.0f, 8.0f );
		VectorSet( boxFence.mins, -8.0f, -8.0f, -8.0f );
		VectorSet( boxFence.maxs,  8.0f,  8.0f,  8.0f );
		boxFence.model = 0;
		boxFence.brushmask = CONTENTS_SOLID | MOHAA_CONTENTS_FENCE;
		reqs.push_back( boxFence );
	}

	/* Append targeted terrain rays (point, box, capsule, position test) */
	for ( int k = 0; k < 48; ++k ) {
		cmTraceRequest_t r{};
		const float x = -480.0f + static_cast<float>( k ) * 20.0f;
		const float y = -480.0f + static_cast<float>( ( k * 13 ) % 440 );
		VectorSet( r.start, x, y, 160.0f );
		VectorSet( r.end,   x + 12.0f, y - 16.0f, -120.0f );
		r.model = 0;
		r.brushmask = CONTENTS_SOLID;
		if ( k % 3 == 1 ) {
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
		} else if ( k % 3 == 2 ) {
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
			r.flags = CM_TRACE_REQ_CAPSULE;
		}
		reqs.push_back( r );
	}

	/* Append targeted patch rays (through patch 0 arch & patch 1 angled curve) */
	for ( int k = 0; k < 48; ++k ) {
		cmTraceRequest_t r{};
		const float x = -220.0f + static_cast<float>( k ) * 9.0f;
		VectorSet( r.start, x, 360.0f, 240.0f );
		VectorSet( r.end,   x, 360.0f, -40.0f );
		r.model = 0;
		r.brushmask = CONTENTS_SOLID;
		if ( k % 3 == 1 ) {
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
		} else if ( k % 3 == 2 ) {
			VectorSet( r.mins, -15.0f, -15.0f, -24.0f );
			VectorSet( r.maxs,  15.0f,  15.0f,  32.0f );
			r.flags = CM_TRACE_REQ_CAPSULE;
		}
		reqs.push_back( r );
	}

	/* Append adversarial & boundary rays (axial, grazing, tiny, huge) */
	{
		const vec3_t advPairs[][2] = {
			{ { 0.0f, 0.0f, 64.0f }, { 0.0f, 0.0f, 64.0f } },                     /* exact split corner */
			{ { -640.0f, -16.0f, 0.0f }, { 640.0f, -16.0f, 0.0f } },              /* grazing brush plane */
			{ { 1e-6f, 0.0f, 0.0f }, { 2e-6f, 0.0f, 0.0f } },                     /* tiny delta */
			{ { -65000.0f, 0.0f, 10.0f }, { 65000.0f, 0.0f, 10.0f } },            /* huge world span */
			{ { 128.0f, 128.0f, 128.0f }, { -128.0f, -128.0f, -128.0f } },        /* diagonal through split origin */
			{ { 0.0f, 0.0f, -256.0f }, { 0.0f, 0.0f, 512.0f } }                   /* pure vertical axial */
		};
		for ( const auto &pair : advPairs ) {
			cmTraceRequest_t r{};
			VectorCopy( pair[0], r.start );
			VectorCopy( pair[1], r.end );
			r.model = 0;
			r.brushmask = CONTENTS_SOLID;
			reqs.push_back( r );
		}
	}

	struct ProfileScenario {
		const char        *name;
		comGameId_t        game;
		q3testReleaseId_t  q3tId;
		int                noCurves;
		int                playerCurveClip;
		int                curveClipHack;
		int                terUseSphere;
		qboolean           curveHitKeeps;
		qboolean           curveInsideKeeps;
		qboolean           brushSolidKeeps;
	};

	const ProfileScenario scenarios[] = {
		{ "Q3_default",      COM_GAME_QUAKE3,    Q3TEST_RELEASE_NONE, 0, 1, 0, 1, qfalse, qfalse, qfalse },
		{ "QL_noCurves",     COM_GAME_QUAKELIVE, Q3TEST_RELEASE_NONE, 1, 1, 0, 1, qfalse, qfalse, qfalse },
		{ "Q3Test_1.02",     COM_GAME_Q3TEST,    Q3TEST_RELEASE_1_02, 0, 1, 1, 1, qtrue,  qtrue,  qtrue  },
		{ "Q3Test_1.08",     COM_GAME_Q3TEST,    Q3TEST_RELEASE_1_08, 0, 0, 0, 1, qfalse, qtrue,  qtrue  },
		{ "RTCW_SP",         COM_GAME_RTCW_SP,   Q3TEST_RELEASE_NONE, 0, 1, 0, 1, qfalse, qtrue,  qtrue  },
		{ "RTCW_MP_noClip",  COM_GAME_RTCW_MP,   Q3TEST_RELEASE_NONE, 0, 0, 0, 1, qfalse, qtrue,  qtrue  },
		{ "MOHAA_sphere1",   COM_GAME_MOHAA,     Q3TEST_RELEASE_NONE, 0, 1, 0, 1, qfalse, qfalse, qfalse },
		{ "MOHAA_sphere0",   COM_GAME_MOHAA,     Q3TEST_RELEASE_NONE, 0, 1, 0, 0, qfalse, qfalse, qfalse },
	};

	cvar_t *cvTerSphere = Cvar_Get( "cm_ter_usesphere", "1", 0 );

	for ( const ProfileScenario &sc : scenarios ) {
		SetProfile( sc.game, ( sc.game == COM_GAME_RTCW_SP || sc.game == COM_GAME_RTCW_MP ) ? 512 : 256, sc.q3tId );
		SetCvarInt( cm_noCurves, sc.noCurves );
		SetCvarInt( cm_playerCurveClip, sc.playerCurveClip );
		SetCvarInt( cm_curveClipHack, sc.curveClipHack );
		SetCvarInt( cvTerSphere, sc.terUseSphere );
		cm.curveHitKeepsContents = sc.curveHitKeeps;
		cm.curveInsideKeepsContents = sc.curveInsideKeeps;
		cm.brushSolidKeepsContents = sc.brushSolidKeeps;

		/* Capture serial reference results */
		std::vector<trace_t> serialTraces( reqs.size() );
		std::vector<int> serialShaders( reqs.size() );
		for ( size_t i = 0; i < reqs.size(); ++i ) {
			RunSerialRequest( reqs[i], &serialTraces[i], &serialShaders[i] );
		}

		/* Snapshot global counters BEFORE read-only batch */
		const int tracesBefore = c_traces;
		const int brushBefore = c_brush_traces;
		const int patchBefore = c_patch_traces;
		const int pcBefore = c_pointcontents;
		const int checkcountBefore = cm.checkcount;
		const int lastShaderBefore = CM_LastTraceShaderNum();

		cmWorldReadOnly_t roWorld{};
		CHECK( CM_WorldTraceAcquire( &roWorld, nullptr ) == CM_RO_OK );

		std::vector<trace_t> roTraces( reqs.size() );
		std::vector<int> roShaders( reqs.size(), -999 );
		std::vector<uint8_t> handled( reqs.size(), 0u );
		cmTraceBatchOptions_t opts{};
		CM_DefaultTraceBatchOptions( &opts );
		opts.outShaderNums = roShaders.data();
		opts.outHandledMask = handled.data();
		cmTraceBatchResult_t batchRes{};

		CHECK( CM_WorldTraceBatch( &roWorld, reqs.data(), roTraces.data(),
		                           static_cast<uint32_t>( reqs.size() ), &opts, &batchRes ) == CM_RO_OK );
		CHECK( batchRes.readOnlyCount == reqs.size() );
		CHECK( batchRes.fallbackCount == 0u );
		CHECK( batchRes.counters.traces == reqs.size() );

		/* Verify ZERO mutation of any serial global! */
		CHECK( c_traces == tracesBefore );
		CHECK( c_brush_traces == brushBefore );
		CHECK( c_patch_traces == patchBefore );
		CHECK( c_pointcontents == pcBefore );
		CHECK( cm.checkcount == checkcountBefore );
		CHECK( CM_LastTraceShaderNum() == lastShaderBefore );

		size_t mismatches = 0u;
		for ( size_t i = 0; i < reqs.size(); ++i ) {
			const bool hasNonFinite =
				!std::isfinite( reqs[i].start[0] ) || !std::isfinite( reqs[i].start[1] ) || !std::isfinite( reqs[i].start[2] ) ||
				!std::isfinite( reqs[i].end[0] )   || !std::isfinite( reqs[i].end[1] )   || !std::isfinite( reqs[i].end[2] );
			if ( handled[i] != 1u ||
			     !TracesBitEqual( serialTraces[i], roTraces[i], hasNonFinite ) ||
			     serialShaders[i] != roShaders[i] ) {
				if ( mismatches < 5u ) {
					std::fprintf( stderr, "[%s] mismatch req %zu: ser(f=%.9g ep=(%.9g,%.9g,%.9g) n=(%.9g,%.9g,%.9g) d=%.9g s=%d a=%d c=0x%x sf=0x%x sh=%d) vs ro(f=%.9g ep=(%.9g,%.9g,%.9g) n=(%.9g,%.9g,%.9g) d=%.9g s=%d a=%d c=0x%x sf=0x%x sh=%d)\n",
					              sc.name, i,
					              serialTraces[i].fraction,
					              serialTraces[i].endpos[0], serialTraces[i].endpos[1], serialTraces[i].endpos[2],
					              serialTraces[i].plane.normal[0], serialTraces[i].plane.normal[1], serialTraces[i].plane.normal[2],
					              serialTraces[i].plane.dist,
					              serialTraces[i].startsolid, serialTraces[i].allsolid,
					              serialTraces[i].contents, serialTraces[i].surfaceFlags, serialShaders[i],
					              roTraces[i].fraction,
					              roTraces[i].endpos[0], roTraces[i].endpos[1], roTraces[i].endpos[2],
					              roTraces[i].plane.normal[0], roTraces[i].plane.normal[1], roTraces[i].plane.normal[2],
					              roTraces[i].plane.dist,
					              roTraces[i].startsolid, roTraces[i].allsolid,
					              roTraces[i].contents, roTraces[i].surfaceFlags, roShaders[i] );
				}
				++mismatches;
			}
		}
		CHECK( mismatches == 0u );

		/* Verify point contents & transformed point contents & point leaf parity */
		Rng pcRng( 0x55551234ull );
		for ( int i = 0; i < 200; ++i ) {
			vec3_t pt = { pcRng.Range( -900.0f, 900.0f ), pcRng.Range( -900.0f, 900.0f ), pcRng.Range( -200.0f, 460.0f ) };
			const int serLeaf = CM_PointLeafnum( pt );
			const int serCont = CM_PointContents( pt, 0 );
			const int pcSnap = c_pointcontents;

			const int roLeaf = CM_WorldPointLeafnumReadOnly( &roWorld, pt );
			int roCont = -1;
			CHECK( CM_WorldPointContentsReadOnly( &roWorld, pt, 0, &roCont ) == CM_RO_OK );
			CHECK( roLeaf == serLeaf );
			CHECK( roCont == serCont );
			CHECK( c_pointcontents == pcSnap );

			/* Inline submodel transformed point contents */
			vec3_t org = { 10.0f, -20.0f, 15.0f };
			vec3_t ang = { 15.0f, 45.0f, -10.0f };
			vec3_t nearPt = { org[0] + pcRng.Range( -60.0f, 60.0f ),
			                  org[1] + pcRng.Range( -60.0f, 60.0f ),
			                  org[2] + pcRng.Range( -60.0f, 60.0f ) };
			const int serSub = CM_TransformedPointContents( nearPt, 1, org, ang );
			int roSub = -1;
			CHECK( CM_WorldTransformedPointContentsReadOnly( &roWorld, nearPt, 1, org, ang, &roSub ) == CM_RO_OK );
			CHECK( roSub == serSub );
		}

		/* Verify PVS pointer parity */
		for ( int cl = -1; cl <= cm.numClusters; ++cl ) {
			CHECK( CM_WorldClusterPVSReadOnly( &roWorld, cl ) == CM_ClusterPVS( cl ) );
		}

		CM_WorldTraceRelease( &roWorld );
	}

	/* Dedicated NaN/Inf safety check on standard Q3 profile (no crashes, no owner violations, bit parity) */
	{
		SetProfile( COM_GAME_QUAKE3 );
		SetCvarInt( cm_noCurves, 0 );
		SetCvarInt( cm_playerCurveClip, 1 );
		const float qnan = std::numeric_limits<float>::quiet_NaN();
		const float pinf = std::numeric_limits<float>::infinity();
		const vec3_t nanPairs[][2] = {
			{ { qnan, 0.0f, 10.0f }, { 100.0f, 0.0f, 10.0f } },
			{ { 0.0f, 0.0f, 10.0f }, { 0.0f, qnan, 10.0f } },
			{ { pinf, 0.0f, 10.0f }, { -pinf, 0.0f, 10.0f } }
		};
		cmWorldReadOnly_t nanWorld{};
		CHECK( CM_WorldTraceAcquire( &nanWorld, nullptr ) == CM_RO_OK );
		std::vector<cmTraceRequest_t> nanReqs;
		for ( const auto &pair : nanPairs ) {
			cmTraceRequest_t r{};
			VectorCopy( pair[0], r.start );
			VectorCopy( pair[1], r.end );
			r.model = 0;
			r.brushmask = CONTENTS_SOLID;
			nanReqs.push_back( r );
		}
		std::vector<trace_t> nanSer( nanReqs.size() ), nanRo( nanReqs.size() );
		for ( size_t i = 0; i < nanReqs.size(); ++i ) {
			RunSerialRequest( nanReqs[i], &nanSer[i], nullptr );
		}
		CHECK( CM_WorldTraceBatch( &nanWorld, nanReqs.data(), nanRo.data(),
		                           static_cast<uint32_t>( nanReqs.size() ), nullptr, nullptr ) == CM_RO_OK );
		for ( size_t i = 0; i < nanReqs.size(); ++i ) {
			CHECK( TracesBitEqual( nanSer[i], nanRo[i], true ) );
		}
		CM_WorldTraceRelease( &nanWorld );
	}

	/* Restore default Q3 flags */
	SetProfile( COM_GAME_QUAKE3 );
	SetCvarInt( cm_noCurves, 0 );
	SetCvarInt( cm_playerCurveClip, 1 );
	SetCvarInt( cm_curveClipHack, 0 );
	SetCvarInt( cvTerSphere, 1 );
	cm.curveHitKeepsContents = qfalse;
	cm.curveInsideKeepsContents = qfalse;
	cm.brushSolidKeepsContents = qfalse;
	CHECK( g_ownerViolations.load() == 0u );
}

/* =========================================================================
 * Test 3: Forced uint32 stamp wrap every 3 traces across brushes/patches/terrain
 * ========================================================================= */

void TestForcedStampWrap( SyntheticWorld &world ) {
	SetProfile( COM_GAME_MOHAA );
	world.Build( 5, true, true );
	InitJobsWithWorkers( 0 );

	cmWorldReadOnly_t roWorld{};
	CHECK( CM_WorldTraceAcquire( &roWorld, nullptr ) == CM_RO_OK );

	const size_t scratchBytes = CM_WorldTraceScratchBytes( &roWorld );
	CHECK( scratchBytes > 0u );
	std::vector<uint8_t> buf( scratchBytes, 0xCCu );
	cmTraceScratch_t scratch{};
	CHECK( CM_TraceScratchInit( &scratch, &roWorld, buf.data(), buf.size() ) == CM_RO_OK );
	scratch.stampWrapLimit = 3u; /* Wrap every 3 traces! */

	vec3_t wmin = { -800.0f, -800.0f, -200.0f };
	vec3_t wmax = {  800.0f,  800.0f,  400.0f };
	std::vector<cmTraceRequest_t> reqs = BuildMixedRequests( 210u, 0x7777AAAAull, wmin, wmax, cm.numSubModels, true );

	size_t mismatches = 0u;
	for ( size_t i = 0; i < reqs.size(); ++i ) {
		trace_t ser{}, ro{};
		int serSh = 0;
		RunSerialRequest( reqs[i], &ser, &serSh );

		const qboolean cap = ( reqs[i].flags & CM_TRACE_REQ_CAPSULE ) ? qtrue : qfalse;
		cmReadOnlyStatus_t st = ( reqs[i].flags & CM_TRACE_REQ_TRANSFORMED )
			? CM_WorldTransformedBoxTraceReadOnly( &roWorld, &scratch, &ro,
			                                       reqs[i].start, reqs[i].end, reqs[i].mins, reqs[i].maxs,
			                                       reqs[i].model, reqs[i].brushmask, reqs[i].origin, reqs[i].angles, cap )
			: CM_WorldBoxTraceReadOnly( &roWorld, &scratch, &ro,
			                            reqs[i].start, reqs[i].end, reqs[i].mins, reqs[i].maxs,
			                            reqs[i].model, reqs[i].brushmask, cap );
		if ( st != CM_RO_OK || !TracesBitEqual( ser, ro ) || scratch.lastShaderNum != serSh ) {
			++mismatches;
		}
	}

	CHECK( mismatches == 0u );
	CHECK( scratch.counters.traces == 210u );
	CHECK( scratch.counters.stampWraps == 69u ); /* wraps at traces 4, 7, 10, ..., 208 => 69 wraps */
	CHECK( g_ownerViolations.load() == 0u );

	CM_WorldTraceRelease( &roWorld );
}

/* =========================================================================
 * Test 4: Temporary hull & out-of-range model fallback routing
 * ========================================================================= */

void TestFallbackRouting( SyntheticWorld &world ) {
	SetProfile( COM_GAME_QUAKELIVE, 256 );
	world.Build( 4, false, false );
	InitJobsWithWorkers( 4 );

	vec3_t boxMins = { -15.0f, -15.0f, -24.0f };
	vec3_t boxMaxs = {  15.0f,  15.0f,  32.0f };
	world.SyncTempBoxToBrushes( boxMins, boxMaxs, 0 );

	cmWorldReadOnly_t roWorld{};
	CHECK( CM_WorldTraceAcquire( &roWorld, nullptr ) == CM_RO_OK );

	const size_t sb = CM_WorldTraceScratchBytes( &roWorld );
	std::vector<uint8_t> buf( sb > 0u ? sb : 1u );
	cmTraceScratch_t scratch{};
	CHECK( CM_TraceScratchInit( &scratch, &roWorld, buf.data(), sb ) == CM_RO_OK );

	vec3_t s = { 100.0f, 0.0f, 0.0f };
	vec3_t e = { -100.0f, 0.0f, 0.0f };
	trace_t out{};
	int contents = 0;

	/* Direct calls on temp models & OOB handles must cleanly return CM_RO_FALLBACK_OWNER */
	CHECK( CM_WorldBoxTraceReadOnly( &roWorld, &scratch, &out, s, e, vec3_origin, vec3_origin,
	                                 CM_TemporaryModelHandle( qfalse ), CONTENTS_BODY, qfalse ) == CM_RO_FALLBACK_OWNER );
	CHECK( CM_WorldBoxTraceReadOnly( &roWorld, &scratch, &out, s, e, vec3_origin, vec3_origin,
	                                 CM_TemporaryModelHandle( qtrue ), CONTENTS_BODY, qtrue ) == CM_RO_FALLBACK_OWNER );
	CHECK( CM_WorldBoxTraceReadOnly( &roWorld, &scratch, &out, s, e, vec3_origin, vec3_origin,
	                                 -1, CONTENTS_SOLID, qfalse ) == CM_RO_FALLBACK_OWNER );
	CHECK( CM_WorldBoxTraceReadOnly( &roWorld, &scratch, &out, s, e, vec3_origin, vec3_origin,
	                                 cm.numSubModels + 5, CONTENTS_SOLID, qfalse ) == CM_RO_FALLBACK_OWNER );
	CHECK( CM_WorldPointContentsReadOnly( &roWorld, s, CM_TemporaryModelHandle( qfalse ), &contents ) == CM_RO_FALLBACK_OWNER );
	CHECK( CM_WorldPointContentsReadOnly( &roWorld, s, -1, &contents ) == CM_RO_FALLBACK_OWNER );
	CHECK( scratch.counters.fallbackCount == 4u );

	/* Batch with mixed world (0), inline (1), and temp box (255) models */
	std::vector<cmTraceRequest_t> reqs( 32u );
	for ( uint32_t i = 0u; i < 32u; ++i ) {
		std::memset( &reqs[i], 0, sizeof( reqs[i] ) );
		VectorSet( reqs[i].start, 100.0f, static_cast<float>( i ) * 4.0f - 60.0f, 0.0f );
		VectorSet( reqs[i].end,  -100.0f, static_cast<float>( i ) * 4.0f - 60.0f, 0.0f );
		if ( i % 8u == 3u ) {
			reqs[i].model = CM_TemporaryModelHandle( qfalse );
			reqs[i].brushmask = CONTENTS_BODY;
		} else {
			reqs[i].model = ( i & 1u ) ? 1 : 0;
			reqs[i].brushmask = CONTENTS_SOLID;
		}
	}

	/* allowOwnerFallback = 0: must report CM_RO_FALLBACK_OWNER and NOT touch serial globals */
	std::vector<trace_t> resultsNoFb( reqs.size() );
	std::vector<uint8_t> maskNoFb( reqs.size(), 0u );
	cmTraceBatchOptions_t opts{};
	CM_DefaultTraceBatchOptions( &opts );
	opts.allowOwnerFallback = 0;
	opts.outHandledMask = maskNoFb.data();
	cmTraceBatchResult_t resNoFb{};

	const int cTracesBefore = c_traces;
	CHECK( CM_WorldTraceBatch( &roWorld, reqs.data(), resultsNoFb.data(),
	                           static_cast<uint32_t>( reqs.size() ), &opts, &resNoFb ) == CM_RO_FALLBACK_OWNER );
	CHECK( c_traces == cTracesBefore );
	CHECK( resNoFb.readOnlyCount == 28u );
	CHECK( resNoFb.fallbackCount == 4u );
	for ( uint32_t i = 0u; i < 32u; ++i ) {
		CHECK( maskNoFb[i] == ( ( i % 8u == 3u ) ? 0u : 1u ) );
	}

	/* allowOwnerFallback = 1: executes fallback items serially on owner in ascending order */
	std::vector<trace_t> resultsFb( reqs.size() );
	std::vector<uint8_t> maskFb( reqs.size(), 0u );
	opts.allowOwnerFallback = 1;
	opts.outHandledMask = maskFb.data();
	cmTraceBatchResult_t resFb{};
	CHECK( CM_WorldTraceBatch( &roWorld, reqs.data(), resultsFb.data(),
	                           static_cast<uint32_t>( reqs.size() ), &opts, &resFb ) == CM_RO_OK );
	CHECK( c_traces == cTracesBefore + 4 );
	CHECK( resFb.readOnlyCount == 28u );
	CHECK( resFb.fallbackCount == 4u );

	for ( uint32_t i = 0u; i < 32u; ++i ) {
		trace_t expected{};
		RunSerialRequest( reqs[i], &expected, nullptr );
		CHECK( TracesBitEqual( expected, resultsFb[i] ) );
		CHECK( maskFb[i] == ( ( i % 8u == 3u ) ? 2u : 1u ) );
	}

	CM_WorldTraceRelease( &roWorld );
	CHECK( g_ownerViolations.load() == 0u );
}

/* =========================================================================
 * Test 5: CONCURRENT INTERLEAVING PARITY TEST
 *   Simultaneously runs multi-worker read-only audio probes via Jobs_SubmitRange
 *   on 4 worker threads WHILE the main thread runs serial gameplay CM_BoxTrace,
 *   CM_TransformedBoxTrace, and CM_PointContents!
 *   Verifies zero race/interference on serial counters, cm.checkcount,
 *   CM_LastTraceShaderNum(), and bit-for-bit identical results on BOTH sides!
 * ========================================================================= */

struct InterleaveWorkerCtx {
	const cmWorldReadOnly_t      *world;
	cmTraceScratchPool_t         *pool;
	const cmTraceRequest_t       *audioReqs;
	trace_t                      *audioOut;
	int                          *audioShaders;
	int                          *audioPointContents;
	std::atomic<uint32_t>        *workersActive;
	std::atomic<uint32_t>        *workersTotalRuns;
	std::atomic<bool>            *stopFlag;
};

static jobStatus_t InterleaveAudioKernel( jobRangeContext_t *ctx ) {
	auto *ic = static_cast<InterleaveWorkerCtx *>( ctx->userContext );
	cmTraceScratch_t *scratch = CM_WorldTracePoolGetScratch( ic->pool, ctx->workerIndex );
	if ( !scratch ) {
		return JOB_STATUS_OUT_OF_MEMORY;
	}
	ic->workersActive->fetch_add( 1u, std::memory_order_release );

	/* Repeatedly sweep assigned audio rays & point contents until main thread finishes its serial wave */
	uint32_t pass = 0u;
	do {
		for ( uint32_t i = ctx->begin; i < ctx->end; ++i ) {
			const cmTraceRequest_t &req = ic->audioReqs[i];
			const qboolean cap = ( req.flags & CM_TRACE_REQ_CAPSULE ) ? qtrue : qfalse;
			cmReadOnlyStatus_t st = ( req.flags & CM_TRACE_REQ_TRANSFORMED )
				? CM_WorldTransformedBoxTraceReadOnly( ic->world, scratch, &ic->audioOut[i],
				                                       req.start, req.end, req.mins, req.maxs,
				                                       req.model, req.brushmask, req.origin, req.angles, cap )
				: CM_WorldBoxTraceReadOnly( ic->world, scratch, &ic->audioOut[i],
				                            req.start, req.end, req.mins, req.maxs,
				                            req.model, req.brushmask, cap );
			if ( st != CM_RO_OK ) {
				return JOB_STATUS_FAILED;
			}
			ic->audioShaders[i] = scratch->lastShaderNum;
			int pc = 0;
			if ( CM_WorldPointContentsReadOnly( ic->world, req.start, 0, &pc ) != CM_RO_OK ) {
				return JOB_STATUS_FAILED;
			}
			ic->audioPointContents[i] = pc;
		}
		++pass;
		ic->workersTotalRuns->fetch_add( 1u, std::memory_order_relaxed );
	} while ( pass < 4u || !ic->stopFlag->load( std::memory_order_acquire ) );

	return JOB_STATUS_OK;
}

void TestConcurrentInterleavingParity( SyntheticWorld &world ) {
	SetProfile( COM_GAME_MOHAA );
	world.Build( 6, true, true );
	InitJobsWithWorkers( 4 );

	vec3_t wmin = { -900.0f, -900.0f, -200.0f };
	vec3_t wmax = {  900.0f,  900.0f,  460.0f };

	/* 256 audio-style worker rays (mix of point rays, boxes, patches, terrain, fence, submodels) */
	std::vector<cmTraceRequest_t> audioReqs = BuildMixedRequests( 256u, 0xA0D10B07ull, wmin, wmax, cm.numSubModels, true );
	/* 400 serial gameplay traces on the main thread */
	std::vector<cmTraceRequest_t> gameReqs = BuildMixedRequests( 400u, 0x6A3E91A7ull, wmin, wmax, cm.numSubModels, true );

	/* 1. Quiet baseline for audio requests */
	std::vector<trace_t> audioRef( audioReqs.size() );
	std::vector<int> audioShaderRef( audioReqs.size() );
	std::vector<int> audioPcRef( audioReqs.size() );
	for ( size_t i = 0; i < audioReqs.size(); ++i ) {
		RunSerialRequest( audioReqs[i], &audioRef[i], &audioShaderRef[i] );
		audioPcRef[i] = CM_PointContents( audioReqs[i].start, 0 );
	}

	/* 2. Quiet baseline for serial gameplay wave (record exact counter & checkcount deltas!) */
	c_traces = 0;
	c_brush_traces = 0;
	c_patch_traces = 0;
	c_pointcontents = 0;
	cm.checkcount = 1000;
	std::vector<trace_t> gameRef( gameReqs.size() );
	std::vector<int> gameShaderRef( gameReqs.size() );
	std::vector<int> gamePcRef( gameReqs.size() );
	for ( size_t i = 0; i < gameReqs.size(); ++i ) {
		RunSerialRequest( gameReqs[i], &gameRef[i], &gameShaderRef[i] );
		gamePcRef[i] = CM_PointContents( gameReqs[i].start, 0 );
	}
	const int expectedTraces = c_traces;
	const int expectedBrushTraces = c_brush_traces;
	const int expectedPatchTraces = c_patch_traces;
	const int expectedPointContents = c_pointcontents;
	const int expectedCheckcount = cm.checkcount;
	const int expectedLastShader = CM_LastTraceShaderNum();

	/* 3. Now run BOTH concurrently: 4 workers hammering read-only queries while main thread
	 *    runs the EXACT same serial gameplay wave! */
	cmWorldReadOnly_t roWorld{};
	jobPin_t worldPin = JOB_PIN_INVALID_INIT;
	CHECK( CM_WorldTraceAcquire( &roWorld, &worldPin ) == CM_RO_OK );

	cmTraceScratchPool_t *pool = nullptr;
	size_t poolBytes = 0u;
	CHECK( CM_WorldTraceEnsureScratchPool( &roWorld, &pool, &poolBytes ) == CM_RO_OK );
	CHECK( pool != nullptr && poolBytes > 0u );

	std::vector<trace_t> audioOut( audioReqs.size() );
	std::vector<int> audioShaderOut( audioReqs.size(), -1 );
	std::vector<int> audioPcOut( audioReqs.size(), -1 );
	std::atomic<uint32_t> workersActive{ 0u };
	std::atomic<uint32_t> workersTotalRuns{ 0u };
	std::atomic<bool> stopFlag{ false };

	InterleaveWorkerCtx ictx{};
	ictx.world = &roWorld;
	ictx.pool = pool;
	ictx.audioReqs = audioReqs.data();
	ictx.audioOut = audioOut.data();
	ictx.audioShaders = audioShaderOut.data();
	ictx.audioPointContents = audioPcOut.data();
	ictx.workersActive = &workersActive;
	ictx.workersTotalRuns = &workersTotalRuns;
	ictx.stopFlag = &stopFlag;

	/* Reset serial counters to exact same starting state BEFORE launching concurrent workers */
	c_traces = 0;
	c_brush_traces = 0;
	c_patch_traces = 0;
	c_pointcontents = 0;
	cm.checkcount = 1000;

	jobRangeDesc_t desc{};
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND;
	desc.priority = JOB_PRIORITY_FOREGROUND;
	desc.flags = JOB_FLAG_NO_CALLER_PARTICIPATE;
	desc.count = static_cast<uint32_t>( audioReqs.size() );
	desc.grain = static_cast<uint32_t>( audioReqs.size() ) / 4u; /* 4 chunks, 1 per worker */
	desc.fn = InterleaveAudioKernel;
	desc.userContext = &ictx;
	desc.pins[0] = worldPin;
	desc.pinCount = 1u;

	jobRejectReason_t reject = JOB_REJECT_NONE;
	const jobGroup_t grp = Jobs_SubmitRange( &desc, &reject );
	CHECK( Jobs_GroupIsValid( grp ) && reject == JOB_REJECT_NONE );

	/* Wait until at least one worker is actively tracing so overlap is guaranteed */
	const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
	while ( workersActive.load( std::memory_order_acquire ) == 0u &&
	        std::chrono::steady_clock::now() < waitDeadline ) {
		std::this_thread::yield();
	}
	CHECK( workersActive.load( std::memory_order_acquire ) > 0u );

	/* Execute full serial gameplay wave on main thread WHILE workers trace concurrently! */
	std::vector<trace_t> gameOut( gameReqs.size() );
	std::vector<int> gameShaderOut( gameReqs.size(), -1 );
	std::vector<int> gamePcOut( gameReqs.size(), -1 );
	for ( size_t i = 0; i < gameReqs.size(); ++i ) {
		RunSerialRequest( gameReqs[i], &gameOut[i], &gameShaderOut[i] );
		gamePcOut[i] = CM_PointContents( gameReqs[i].start, 0 );
	}

	/* Verify serial counters & last shader IMMEDIATELY before stopping workers! */
	CHECK( c_traces == expectedTraces );
	CHECK( c_brush_traces == expectedBrushTraces );
	CHECK( c_patch_traces == expectedPatchTraces );
	CHECK( c_pointcontents == expectedPointContents );
	CHECK( cm.checkcount == expectedCheckcount );
	CHECK( CM_LastTraceShaderNum() == expectedLastShader );

	stopFlag.store( true, std::memory_order_release );
	jobGroupResult_t gres{};
	Jobs_Wait( grp, &gres );
	Jobs_Release( grp );
	CHECK( gres.state == JOB_GROUP_COMPLETED && gres.status == JOB_STATUS_OK );
	CHECK( workersTotalRuns.load() >= 16u );

	/* Serial counters must STILL be 100% untouched after workers complete! */
	CHECK( c_traces == expectedTraces );
	CHECK( c_brush_traces == expectedBrushTraces );
	CHECK( c_patch_traces == expectedPatchTraces );
	CHECK( c_pointcontents == expectedPointContents );
	CHECK( cm.checkcount == expectedCheckcount );
	CHECK( CM_LastTraceShaderNum() == expectedLastShader );

	/* Verify 100% bit-for-bit parity on BOTH serial gameplay AND concurrent worker audio results! */
	size_t gameMismatches = 0u;
	for ( size_t i = 0; i < gameReqs.size(); ++i ) {
		if ( !TracesBitEqual( gameRef[i], gameOut[i] ) ||
		     gameShaderRef[i] != gameShaderOut[i] ||
		     gamePcRef[i] != gamePcOut[i] ) {
			++gameMismatches;
		}
	}
	CHECK( gameMismatches == 0u );

	size_t audioMismatches = 0u;
	for ( size_t i = 0; i < audioReqs.size(); ++i ) {
		if ( !TracesBitEqual( audioRef[i], audioOut[i] ) ||
		     audioShaderRef[i] != audioShaderOut[i] ||
		     audioPcRef[i] != audioPcOut[i] ) {
			++audioMismatches;
		}
	}
	CHECK( audioMismatches == 0u );
	CHECK( g_ownerViolations.load() == 0u );

	CM_WorldTraceRelease( &roWorld );
}

/* =========================================================================
 * Test 6: Scope teardown, pin refcounts, memory accounting & error quiesce
 * ========================================================================= */

void TestLifecycleAndMemoryAccounting( SyntheticWorld &world ) {
	SetProfile( COM_GAME_QUAKE3 );
	world.Build( 5, false, false );
	InitJobsWithWorkers( 4 );

	/* Closing JOB_SCOPE_MAP must block acquire & batch cleanly */
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	cmWorldReadOnly_t closedWorld{};
	CHECK( CM_WorldTraceAcquire( &closedWorld, nullptr ) == CM_RO_SCOPE_CLOSED );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

	cmWorldReadOnly_t w1{};
	jobPin_t p1 = JOB_PIN_INVALID_INIT;
	CHECK( CM_WorldTraceAcquire( &w1, &p1 ) == CM_RO_OK );
	CHECK( CM_WorldTraceIsValid( &w1 ) == 1 );
	CHECK( Jobs_PinRefCount( p1 ) >= 2u ); /* map owner ref + acquired snapshot ref */

	cmTraceScratchPool_t *pool1 = nullptr;
	size_t poolBytes1 = 0u;
	CHECK( CM_WorldTraceEnsureScratchPool( &w1, &pool1, &poolBytes1 ) == CM_RO_OK );
	CHECK( pool1 != nullptr && poolBytes1 > 0u );

	cmWorldTraceMemoryStats_t statsBefore{};
	CM_WorldTraceGetMemoryStats( &statsBefore );
	CHECK( statsBefore.participantSlots == 5u ); /* 4 workers + 1 owner */
	CHECK( statsBefore.totalAllocatedBytes == poolBytes1 );

	/* Second ensure on same map must reuse with zero new allocations! */
	cmTraceScratchPool_t *pool2 = nullptr;
	size_t poolBytes2 = 0u;
	CHECK( CM_WorldTraceEnsureScratchPool( &w1, &pool2, &poolBytes2 ) == CM_RO_OK );
	CHECK( pool2 == pool1 && poolBytes2 == poolBytes1 );
	cmWorldTraceMemoryStats_t statsAfter{};
	CM_WorldTraceGetMemoryStats( &statsAfter );
	CHECK( statsAfter.poolAllocations == statsBefore.poolAllocations );
	CHECK( statsAfter.poolReuses == statsBefore.poolReuses + 1u );

	/* Map clear invalidates w1 and drains/releases pool cleanly */
	CM_WorldTraceRelease( &w1 );
	CHECK( CM_WorldTraceIsValid( &w1 ) == 0 );

	cmWorldReadOnly_t staleSnap{};
	CHECK( CM_WorldTraceAcquire( &staleSnap, nullptr ) == CM_RO_OK );
	CM_ReadOnlyMapClearing();
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );
	CM_ReadOnlyMapCleared();
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

	/* Stale snapshot must be rejected by CM_WorldTraceBatch! */
	cmTraceRequest_t dummyReq{};
	trace_t dummyOut{};
	cmTraceBatchResult_t staleRes{};
	CHECK( CM_WorldTraceIsValid( &staleSnap ) == 0 );
	CHECK( CM_WorldTraceBatch( &staleSnap, &dummyReq, &dummyOut, 1u, nullptr, &staleRes ) == CM_RO_SCOPE_CLOSED );
	CHECK( staleRes.cancelled == 1 );
	CM_WorldTraceRelease( &staleSnap );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 0u );

	/* Unloaded map acquire returns CM_RO_FALLBACK_OWNER */
	cm.numNodes = 0;
	cmWorldReadOnly_t unloaded{};
	CHECK( CM_WorldTraceAcquire( &unloaded, nullptr ) == CM_RO_FALLBACK_OWNER );

	/* Reload map and verify Jobs_QuiesceForError frees the scratch pool & releases worldPin with zero leaks */
	world.Build( 5, false, false );
	cmWorldReadOnly_t w2{};
	CHECK( CM_WorldTraceAcquire( &w2, nullptr ) == CM_RO_OK );
	CHECK( CM_WorldTraceEnsureScratchPool( &w2, &pool1, &poolBytes1 ) == CM_RO_OK );
	CM_WorldTraceRelease( &w2 );

	Jobs_QuiesceForError( JOB_SCOPE_MASK_MAP );
	cmWorldTraceMemoryStats_t statsQuiesce{};
	CM_WorldTraceGetMemoryStats( &statsQuiesce );
	CHECK( statsQuiesce.totalAllocatedBytes == 0u );
	CHECK( Jobs_ScopeActiveWorkerCount( JOB_SCOPE_MASK_MAP ) == 0u );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 0u );

	/* Snapshot held across Jobs_QuiesceForError must stay invalidated and free its last pin ref on release */
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
	world.Build( 4, false, false );
	cmWorldReadOnly_t heldAcrossError{};
	CHECK( CM_WorldTraceAcquire( &heldAcrossError, nullptr ) == CM_RO_OK );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 2u );
	Jobs_QuiesceForError( JOB_SCOPE_MASK_MAP );
	CHECK( CM_WorldTraceIsValid( &heldAcrossError ) == 0 );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 1u );
	CM_WorldTraceRelease( &heldAcrossError );
	CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 0u );

	/* Stress >64 ERR_DROP quiesce + map reload cycles to prove zero pin-table exhaustion */
	for ( int cycle = 0; cycle < 72; ++cycle ) {
		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
		world.Build( 3, false, false );
		cmWorldReadOnly_t wCycle{};
		CHECK( CM_WorldTraceAcquire( &wCycle, nullptr ) == CM_RO_OK );
		CHECK( CM_WorldTraceEnsureScratchPool( &wCycle, &pool1, &poolBytes1 ) == CM_RO_OK );
		CM_WorldTraceRelease( &wCycle );
		Jobs_QuiesceForError( JOB_SCOPE_MASK_MAP );
		CM_WorldTraceGetMemoryStats( &statsQuiesce );
		CHECK( statsQuiesce.totalAllocatedBytes == 0u );
		CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 0u );
	}
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
	CHECK( g_ownerViolations.load() == 0u );
}

/* =========================================================================
 * Test 7: Optional real IBSP v46 map parity
 * ========================================================================= */

void TestRealBspParity( const std::string &bspPath ) {
	LoadedIBSP46 bsp;
	SetProfile( COM_GAME_QUAKE3 );
	if ( !bsp.LoadFromFile( bspPath ) ) {
		std::fprintf( stderr, "FAIL: could not load IBSP v46 map: %s\n", bspPath.c_str() );
		++g_failures;
		return;
	}
	InitJobsWithWorkers( 4 );

	std::vector<cmTraceRequest_t> reqs = BuildMixedRequests( 2048u, 0xB590462027ull, bsp.worldMins, bsp.worldMaxs, cm.numSubModels, false );
	std::vector<trace_t> serialOut( reqs.size() );
	std::vector<int> serialSh( reqs.size() );
	for ( size_t i = 0; i < reqs.size(); ++i ) {
		RunSerialRequest( reqs[i], &serialOut[i], &serialSh[i] );
	}

	cmWorldReadOnly_t roWorld{};
	CHECK( CM_WorldTraceAcquire( &roWorld, nullptr ) == CM_RO_OK );

	std::vector<trace_t> roOut( reqs.size() );
	std::vector<int> roSh( reqs.size(), -1 );
	cmTraceBatchOptions_t opts{};
	CM_DefaultTraceBatchOptions( &opts );
	opts.outShaderNums = roSh.data();
	cmTraceBatchResult_t batchRes{};

	const int tBefore = c_traces;
	CHECK( CM_WorldTraceBatch( &roWorld, reqs.data(), roOut.data(),
	                           static_cast<uint32_t>( reqs.size() ), &opts, &batchRes ) == CM_RO_OK );
	CHECK( c_traces == tBefore );
	CHECK( batchRes.readOnlyCount == reqs.size() );

	size_t hits = 0u;
	size_t mismatches = 0u;
	for ( size_t i = 0; i < reqs.size(); ++i ) {
		if ( serialOut[i].fraction < 1.0f ) {
			++hits;
		}
		if ( !TracesBitEqual( serialOut[i], roOut[i] ) || serialSh[i] != roSh[i] ) {
			++mismatches;
		}
	}
	CHECK( mismatches == 0u );
	std::printf( "Real BSP parity (%s): brushes=%d patches=%d submodels=%d rays=%zu hits=%zu mismatches=%zu scratch=%zu B/worker\n",
	             bspPath.c_str(), cm.numBrushes, roWorld.numPatches, cm.numSubModels,
	             reqs.size(), hits, mismatches, roWorld.scratchBytesPerParticipant );

	CM_WorldTraceRelease( &roWorld );
	CHECK( g_ownerViolations.load() == 0u );
}

/* =========================================================================
 * Microbenchmark (--bench / --bench-json):
 *   Sweeps ray counts 1..4096 x workers 0, 1, 2, 4, 8, 16
 * ========================================================================= */

struct BenchRow {
	uint32_t rays;
	int      workers;
	double   medianUs;
	double   mraysPerSec;
	double   speedupVsSerial;
};

void RunBenchmark( SyntheticWorld &synth, const std::string &bspPath, bool jsonOut ) {
	LoadedIBSP46 bsp;
	vec3_t wmin = { -960.0f, -960.0f, -200.0f };
	vec3_t wmax = {  960.0f,  960.0f,  460.0f };
	std::string mapLabel = "synthetic_14x14_brushes_patches_terrain";

	SetProfile( COM_GAME_QUAKE3 );
	if ( !bspPath.empty() && bsp.LoadFromFile( bspPath ) ) {
		VectorCopy( bsp.worldMins, wmin );
		VectorCopy( bsp.worldMaxs, wmax );
		mapLabel = bspPath;
	} else {
		synth.Build( 14, false, true );
	}

	const uint32_t rayCounts[] = { 1u, 4u, 16u, 32u, 64u, 128u, 256u, 512u, 1024u, 4096u };
	const int workerCounts[] = { 0, 1, 2, 4, 8, 16 };

	std::vector<cmTraceRequest_t> allReqs = BuildMixedRequests( 4096u, 0xBEEF20270006ull, wmin, wmax, 1, false );
	/* Use realistic audio-style point rays (model=0) across the full world for clean throughput numbers */
	for ( cmTraceRequest_t &r : allReqs ) {
		VectorClear( r.mins );
		VectorClear( r.maxs );
		r.model = 0;
		r.brushmask = CONTENTS_SOLID;
		r.flags = CM_TRACE_REQ_NONE;
	}
	std::vector<trace_t> outBuf( 4096u );

	std::vector<BenchRow> rows;
	std::vector<double> serialBaselineUs( sizeof( rayCounts ) / sizeof( rayCounts[0] ), 0.0 );
	size_t scratchBytesPerWorker = 0u;

	for ( int wi = 0; wi < static_cast<int>( sizeof( workerCounts ) / sizeof( workerCounts[0] ) ); ++wi ) {
		const int w = workerCounts[wi];
		InitJobsWithWorkers( w );

		cmWorldReadOnly_t roWorld{};
		if ( CM_WorldTraceAcquire( &roWorld, nullptr ) != CM_RO_OK ) {
			std::fprintf( stderr, "Bench acquire failed for workers=%d\n", w );
			++g_failures;
			return;
		}
		scratchBytesPerWorker = roWorld.scratchBytesPerParticipant;

		cmTraceBatchOptions_t opts{};
		CM_DefaultTraceBatchOptions( &opts );
		opts.minParallelCount = 0u;

		/* Warm scratch pool & threads */
		CM_WorldTraceBatch( &roWorld, allReqs.data(), outBuf.data(), 256u, &opts, nullptr );

		for ( size_t ri = 0; ri < sizeof( rayCounts ) / sizeof( rayCounts[0] ); ++ri ) {
			const uint32_t rays = rayCounts[ri];
			const int iters = ( rays <= 32u ) ? 200 : ( ( rays <= 256u ) ? 80 : ( ( rays <= 1024u ) ? 30 : 12 ) );
			std::vector<double> samples;
			samples.reserve( static_cast<size_t>( iters ) );

			for ( int it = 0; it < iters; ++it ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				CM_WorldTraceBatch( &roWorld, allReqs.data(), outBuf.data(), rays, &opts, nullptr );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				samples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
			}
			std::sort( samples.begin(), samples.end() );
			const double medUs = samples[samples.size() / 2u];
			if ( w == 0 ) {
				serialBaselineUs[ri] = medUs;
			}
			const double mrays = ( medUs > 0.0 ) ? ( static_cast<double>( rays ) / medUs ) : 0.0;
			const double speedup = ( medUs > 0.0 && serialBaselineUs[ri] > 0.0 )
				? ( serialBaselineUs[ri] / medUs ) : 1.0;

			rows.push_back( { rays, w, medUs, mrays, speedup } );
		}

		CM_WorldTraceRelease( &roWorld );
	}

	if ( jsonOut ) {
		std::string escapedMap;
		escapedMap.reserve( mapLabel.size() + 8u );
		for ( char ch : mapLabel ) {
			if ( ch == '\\' || ch == '"' ) {
				escapedMap.push_back( '\\' );
			}
			escapedMap.push_back( ch );
		}
		std::printf( "{\n" );
		std::printf( "  \"benchmark\": \"job06_cm_readonly_trace\",\n" );
		std::printf( "  \"map\": \"%s\",\n", escapedMap.c_str() );
		std::printf( "  \"brushes\": %d,\n", cm.numBrushes );
		std::printf( "  \"surfaces\": %d,\n", cm.numSurfaces );
		std::printf( "  \"terrain\": %d,\n", cm.numTerrain );
		std::printf( "  \"scratch_bytes_per_participant\": %zu,\n", scratchBytesPerWorker );
		std::printf( "  \"detected_cpus\": %u,\n", Jobs_DetectAvailableCpus() );
		std::printf( "  \"results\": [\n" );
		for ( size_t i = 0; i < rows.size(); ++i ) {
			const BenchRow &r = rows[i];
			std::printf( "    {\"rays\": %u, \"workers\": %d, \"median_us\": %.3f, \"mrays_per_sec\": %.3f, \"speedup_vs_0w\": %.3f}%s\n",
			             r.rays, r.workers, r.medianUs, r.mraysPerSec, r.speedupVsSerial,
			             ( i + 1u < rows.size() ) ? "," : "" );
		}
		std::printf( "  ]\n}\n" );
	} else {
		std::printf( "=== JOB-06 Read-Only World Trace Microbenchmark (%s, brushes=%d, scratch=%zu B/worker, cpus=%u) ===\n",
		             mapLabel.c_str(), cm.numBrushes, scratchBytesPerWorker, Jobs_DetectAvailableCpus() );
		std::printf( "%6s | %7s | %11s | %11s | %9s\n", "Rays", "Workers", "Median (us)", "Mrays/sec", "Speedup" );
		std::printf( "-------+---------+-------------+-------------+----------\n" );
		for ( const BenchRow &r : rows ) {
			std::printf( "%6u | %7d | %11.2f | %11.3f | %8.2fx\n",
			             r.rays, r.workers, r.medianUs, r.mraysPerSec, r.speedupVsSerial );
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

	SyntheticWorld world;

	if ( !runBench ) {
		TestCCaller( world );
		TestComprehensiveParity( world );
		TestForcedStampWrap( world );
		TestFallbackRouting( world );
		TestConcurrentInterleavingParity( world );
		TestLifecycleAndMemoryAccounting( world );
		if ( !bspPath.empty() ) {
			TestRealBspParity( bspPath );
		}
		if ( g_failures == 0 ) {
			std::printf( "ALL JOB-06 READ-ONLY COLLISION TESTS PASSED (0 owner-thread violations)\n" );
		}
	} else {
		RunBenchmark( world, bspPath, benchJson );
	}

	CM_WorldTraceReleaseScratchPool();
	Jobs_Shutdown();
	FreeHunkAllocations();
	return ( g_failures == 0 && g_ownerViolations.load() == 0u ) ? EXIT_SUCCESS : EXIT_FAILURE;
}
