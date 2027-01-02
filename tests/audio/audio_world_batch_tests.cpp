/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#if defined( _WIN32 )
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include "../../code/client/audio/openal/OpenALCompat.h"
#include "../../code/client/audio/shared/AudioOcclusion.h"
#include "../../code/client/audio/shared/AudioTonePolicy.h"
#include "../../code/client/audio/shared/AudioWorldQueryBatch.h"
#include "../../code/client/audio/shared/AudioZoneFormat.h"
#include "../../code/client/audio/shared/AudioZoneRuntime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace occ = fnql_audio_occlusion;
namespace tone = fnql_audio_tone;
namespace awb = fnql_audio_world_batch;
namespace azfmt = fnql_audiozones;
namespace azrt = fnql_audiozones_runtime;

constexpr int kContentsSolid = 1;
constexpr int kContentsLava = 8;
constexpr int kContentsSlime = 16;
constexpr int kContentsWater = 32;
constexpr int kRavenLava = 0x2;
constexpr int kRavenWater = 0x4;
constexpr int kRavenSlime = 0x20000;
constexpr int kSurfSky = 0x4;

constexpr int kVoiceEnvironmentIntervalMs = 75;
constexpr float kOcclusionTargetRiseHysteresis = 0.04f;
constexpr float kOcclusionTargetFallHysteresis = 0.10f;
constexpr float kOcclusionAttackPerSecond = 5.5f;
constexpr float kOcclusionReleasePerSecond = 2.25f;
constexpr float kLiquidBoundaryOcclusionFloor = 0.55f;

constexpr float kPi = 3.14159265358979323846f;

std::atomic<uint32_t> g_ownerGuardViolations{ 0 };

void OnOwnerGuardViolation( const char *iface, void * /*userData*/ ) {
	g_ownerGuardViolations.fetch_add( 1u, std::memory_order_relaxed );
	std::fprintf( stderr, "[FAIL] JOBS_ASSERT_OWNER_THREAD violation in %s\n", iface != nullptr ? iface : "unknown" );
}

bool CheckCond( bool cond, const char *testName, int line, const char *expr ) {
	if ( cond ) {
		return true;
	}
	std::fprintf( stderr, "[FAIL] %s:%d: %s\n", testName, line, expr );
	return false;
}

#define CHECK( expr ) do { if ( !CheckCond( ( expr ), __func__, __LINE__, #expr ) ) return false; } while ( 0 )

bool FloatBitEqual( float a, float b ) {
	uint32_t ua = 0, ub = 0;
	std::memcpy( &ua, &a, sizeof( ua ) );
	std::memcpy( &ub, &b, sizeof( ub ) );
	return ua == ub;
}

/* =========================================================================
 * Deterministic synthetic multi-brush / liquid / sky collision world
 * ========================================================================= */

struct SyntheticBrush {
	float mins[3];
	float maxs[3];
	int contents;
	int surfaceFlags;
};

struct SyntheticWorld {
	std::vector<SyntheticBrush> brushes;
	/* Optional fault-injection hooks (read-only during dispatch). */
	const std::vector<uint8_t> *fallbackVoiceIndices = nullptr;
	uint32_t fallbackRayModulo = 0;
	std::atomic<uint32_t> *pauseGateEntered = nullptr;
	std::atomic<bool> *pauseGateRelease = nullptr;
	std::atomic<uint64_t> *workerTraceCalls = nullptr;
	std::atomic<uint64_t> *workerPointCalls = nullptr;
	std::atomic<uint64_t> *invalidWorkerIndexCount = nullptr;
	uint32_t maxExpectedWorkerIndex = 0;
};

SyntheticWorld BuildMultiRoomWorld( int extraDetailBrushes, bool ravenLiquidBits ) {
	SyntheticWorld world;
	const int waterBit = ravenLiquidBits ? kRavenWater : kContentsWater;
	const int lavaBit = ravenLiquidBits ? kRavenLava : kContentsLava;
	const int slimeBit = ravenLiquidBits ? kRavenSlime : kContentsSlime;

	auto addBox = [&]( float x0, float y0, float z0, float x1, float y1, float z1, int contents, int surfFlags ) {
		SyntheticBrush b{};
		b.mins[0] = x0; b.mins[1] = y0; b.mins[2] = z0;
		b.maxs[0] = x1; b.maxs[1] = y1; b.maxs[2] = z1;
		b.contents = contents;
		b.surfaceFlags = surfFlags;
		world.brushes.push_back( b );
	};

	/* Floor slab across the whole level (also exercises surface-mounted impacts at z=0). */
	addBox( -2048.0f, -2048.0f, -64.0f, 2048.0f, 2048.0f, 0.0f, kContentsSolid, 0 );

	/* Sky ceiling high above the outdoor courtyard (x in [400, 1400]). */
	addBox( 400.0f, -600.0f, 520.0f, 1400.0f, 600.0f, 560.0f, kContentsSolid, kSurfSky );

	/* Small enclosed room around (-400, 0, 64): walls 80u away, ceiling 120u high. */
	addBox( -496.0f, -96.0f, 0.0f, -480.0f, 96.0f, 144.0f, kContentsSolid, 0 );
	addBox( -320.0f, -96.0f, 0.0f, -304.0f, 96.0f, 144.0f, kContentsSolid, 0 );
	addBox( -496.0f, -96.0f, 0.0f, -304.0f, -80.0f, 144.0f, kContentsSolid, 0 );
	addBox( -496.0f, 80.0f, 0.0f, -304.0f, 96.0f, 144.0f, kContentsSolid, 0 );
	addBox( -496.0f, -96.0f, 128.0f, -304.0f, 96.0f, 144.0f, kContentsSolid, 0 );

	/* Narrow hallway around (0, -350, 64): narrow X (-50..50), long Y (-650..-100). */
	addBox( -66.0f, -650.0f, 0.0f, -50.0f, -100.0f, 180.0f, kContentsSolid, 0 );
	addBox( 50.0f, -650.0f, 0.0f, 66.0f, -100.0f, 180.0f, kContentsSolid, 0 );
	addBox( -66.0f, -650.0f, 160.0f, 66.0f, -100.0f, 180.0f, kContentsSolid, 0 );

	/* Central arena dividing walls and pillars around (0, 0, 64). */
	addBox( 140.0f, -120.0f, 0.0f, 164.0f, 120.0f, 220.0f, kContentsSolid, 0 );
	addBox( -180.0f, 130.0f, 0.0f, 180.0f, 152.0f, 200.0f, kContentsSolid, 0 );
	addBox( -240.0f, -220.0f, 0.0f, -200.0f, -180.0f, 240.0f, kContentsSolid, 0 );
	addBox( 220.0f, 200.0f, 0.0f, 260.0f, 240.0f, 240.0f, kContentsSolid, 0 );
	addBox( -80.0f, -160.0f, 0.0f, -56.0f, -120.0f, 140.0f, kContentsSolid, 0 );

	/* Water basin (transparent to occlusion mask, triggers liquidBoundary!). */
	addBox( -120.0f, 220.0f, 0.0f, 120.0f, 440.0f, 110.0f, waterBit, 0 );

	/* Lava and slime vats (opaque liquids that occlude AND trigger liquidBoundary). */
	addBox( 260.0f, -280.0f, 0.0f, 380.0f, -160.0f, 96.0f, lavaBit, 0 );
	addBox( -380.0f, 240.0f, 0.0f, -260.0f, 360.0f, 96.0f, slimeBit, 0 );

	/* Solid ceiling over the central room (x in [-260, 260], y in [-260, 260]). */
	addBox( -260.0f, -260.0f, 310.0f, 260.0f, 260.0f, 330.0f, kContentsSolid, 0 );

	/* Deterministic grid of structural pillars/ribs to represent realistic BSP brush density. */
	for ( int i = 0; i < extraDetailBrushes; ++i ) {
		const int gx = ( i % 16 ) - 8;
		const int gy = ( ( i / 16 ) % 16 ) - 8;
		const int gz = ( i / 256 );
		const float cx = static_cast<float>( gx ) * 115.0f + 22.0f;
		const float cy = static_cast<float>( gy ) * 115.0f - 18.0f;
		const float cz = static_cast<float>( gz ) * 140.0f + 16.0f;
		/* Keep a clear pocket around the main listener origin (0, 0, 64). */
		if ( std::fabs( cx ) < 72.0f && std::fabs( cy ) < 72.0f ) {
			continue;
		}
		addBox( cx - 14.0f, cy - 14.0f, cz, cx + 14.0f, cy + 14.0f, cz + 88.0f, kContentsSolid, 0 );
	}

	return world;
}

int SyntheticPointContents( const SyntheticWorld &world, const float p[3] ) {
	int contents = 0;
	for ( const SyntheticBrush &b : world.brushes ) {
		if ( p[0] >= b.mins[0] && p[0] <= b.maxs[0] &&
			p[1] >= b.mins[1] && p[1] <= b.maxs[1] &&
			p[2] >= b.mins[2] && p[2] <= b.maxs[2] ) {
			contents |= b.contents;
		}
	}
	return contents;
}

awb::RayHit SyntheticTraceRay( const SyntheticWorld &world, const float start[3], const float end[3], int brushmask ) {
	awb::RayHit hit;
	hit.fraction = 1.0f;
	hit.surfaceFlags = 0;
	hit.allsolid = 0;
	hit.startsolid = 0;

	const float dir[3] = {
		end[0] - start[0],
		end[1] - start[1],
		end[2] - start[2]
	};

	for ( const SyntheticBrush &b : world.brushes ) {
		if ( ( b.contents & brushmask ) == 0 ) {
			continue;
		}

		const bool startInside =
			start[0] >= b.mins[0] && start[0] <= b.maxs[0] &&
			start[1] >= b.mins[1] && start[1] <= b.maxs[1] &&
			start[2] >= b.mins[2] && start[2] <= b.maxs[2];
		const bool endInside =
			end[0] >= b.mins[0] && end[0] <= b.maxs[0] &&
			end[1] >= b.mins[1] && end[1] <= b.maxs[1] &&
			end[2] >= b.mins[2] && end[2] <= b.maxs[2];

		if ( startInside ) {
			hit.startsolid = 1;
			hit.surfaceFlags = b.surfaceFlags;
			if ( endInside ) {
				hit.allsolid = 1;
				hit.fraction = 0.0f;
				return hit;
			}
		}

		float tmin = 0.0f;
		float tmax = hit.fraction;
		bool intersects = true;
		for ( int axis = 0; axis < 3; ++axis ) {
			if ( std::fabs( dir[axis] ) < 1e-8f ) {
				if ( start[axis] < b.mins[axis] || start[axis] > b.maxs[axis] ) {
					intersects = false;
					break;
				}
			} else {
				const float invD = 1.0f / dir[axis];
				float t1 = ( b.mins[axis] - start[axis] ) * invD;
				float t2 = ( b.maxs[axis] - start[axis] ) * invD;
				if ( t1 > t2 ) {
					std::swap( t1, t2 );
				}
				if ( t1 > tmin ) {
					tmin = t1;
				}
				if ( t2 < tmax ) {
					tmax = t2;
				}
				if ( tmin > tmax ) {
					intersects = false;
					break;
				}
			}
		}

		if ( intersects && tmin >= 0.0f && tmin < hit.fraction ) {
			hit.fraction = tmin;
			hit.surfaceFlags = b.surfaceFlags;
		}
	}

	return hit;
}

awb::QueryStatus WorldTraceOp(
	const void *worldPtr,
	uint32_t workerIndex,
	const float start[3],
	const float end[3],
	int brushmask,
	awb::RayHit *outHit,
	void * /*opsUser*/ ) {
	const SyntheticWorld *world = static_cast<const SyntheticWorld *>( worldPtr );
	if ( world == nullptr || outHit == nullptr ) {
		return awb::QueryStatus::Error;
	}
	if ( world->workerTraceCalls != nullptr ) {
		world->workerTraceCalls->fetch_add( 1u, std::memory_order_relaxed );
	}
	if ( world->invalidWorkerIndexCount != nullptr && workerIndex > world->maxExpectedWorkerIndex ) {
		world->invalidWorkerIndexCount->fetch_add( 1u, std::memory_order_relaxed );
	}
	if ( world->pauseGateEntered != nullptr && world->pauseGateRelease != nullptr ) {
		world->pauseGateEntered->fetch_add( 1u, std::memory_order_acq_rel );
		while ( !world->pauseGateRelease->load( std::memory_order_acquire ) ) {
			std::this_thread::yield();
		}
	}
	if ( world->fallbackRayModulo > 0u ) {
		const uint32_t hash = static_cast<uint32_t>( std::fabs( end[0] * 13.0f + end[1] * 7.0f + end[2] * 3.0f ) );
		if ( ( hash % world->fallbackRayModulo ) == 0u ) {
			return awb::QueryStatus::FallbackOwner;
		}
	}
	*outHit = SyntheticTraceRay( *world, start, end, brushmask );
	return awb::QueryStatus::Ok;
}

awb::QueryStatus WorldPointContentsOp(
	const void *worldPtr,
	uint32_t workerIndex,
	const float point[3],
	int *outContents,
	void * /*opsUser*/ ) {
	const SyntheticWorld *world = static_cast<const SyntheticWorld *>( worldPtr );
	if ( world == nullptr || outContents == nullptr ) {
		return awb::QueryStatus::Error;
	}
	if ( world->workerPointCalls != nullptr ) {
		world->workerPointCalls->fetch_add( 1u, std::memory_order_relaxed );
	}
	if ( world->invalidWorkerIndexCount != nullptr && workerIndex > world->maxExpectedWorkerIndex ) {
		world->invalidWorkerIndexCount->fetch_add( 1u, std::memory_order_relaxed );
	}
	if ( world->fallbackRayModulo > 0u ) {
		const uint32_t hash = static_cast<uint32_t>( std::fabs( point[0] * 5.0f + point[1] * 11.0f + point[2] * 17.0f ) );
		if ( ( hash % ( world->fallbackRayModulo * 3u ) ) == 1u ) {
			return awb::QueryStatus::FallbackOwner;
		}
	}
	*outContents = SyntheticPointContents( *world, point );
	return awb::QueryStatus::Ok;
}

/* =========================================================================
 * Independent serial reference matching AudioSystemShared.inl verbatim
 * ========================================================================= */

awb::EnvProbeResult SerialProbeEnvironment(
	const SyntheticWorld &world,
	const float listenerOrigin[3],
	const float dir[3],
	int occlusionMask ) {
	awb::EnvProbeResult res;
	res.distance = awb::kEnvironmentProbeDistance;
	float end[3];
	awb::ScaleAddVec3( listenerOrigin, awb::kEnvironmentProbeDistance, dir, end );
	const awb::RayHit hit = SyntheticTraceRay( world, listenerOrigin, end, occlusionMask );
	if ( hit.allsolid != 0 ) {
		res.distance = 0.0f;
		res.blocked = 1;
		return res;
	}
	res.distance = awb::ClampFloatFinite( hit.fraction, 0.0f, 1.0f ) * awb::kEnvironmentProbeDistance;
	if ( hit.startsolid != 0 || hit.fraction < 1.0f ) {
		res.blocked = 1;
		res.hitSky = ( ( hit.surfaceFlags & kSurfSky ) != 0 ) ? 1u : 0u;
	}
	return res;
}

awb::VoiceQueryOutput SerialEvaluateVoice(
	const SyntheticWorld &world,
	const float listenerOrigin[3],
	const float sourceOrigin[3],
	int occlusionMask,
	int liquidMask,
	float strength ) {
	awb::VoiceQueryOutput out;
	out.sourceInLiquid = ( ( SyntheticPointContents( world, sourceOrigin ) & liquidMask ) != 0 ) ? 1u : 0u;

	float toSource[3] = {
		sourceOrigin[0] - listenerOrigin[0],
		sourceOrigin[1] - listenerOrigin[1],
		sourceOrigin[2] - listenerOrigin[2]
	};
	const float distance = awb::NormalizeVec3( toSource );
	if ( !occ::DistanceCanOcclude( distance ) ) {
		out.rawOcclusion = 0.0f;
		out.raysTraced = 0;
		return out;
	}

	const float worldUp[3] = { 0.0f, 0.0f, 1.0f };
	float right[3], vertical[3];
	awb::CrossVec3( toSource, worldUp, right );
	if ( awb::NormalizeVec3( right ) == 0.0f ) {
		right[0] = 1.0f; right[1] = 0.0f; right[2] = 0.0f;
	}
	awb::CrossVec3( right, toSource, vertical );
	if ( awb::NormalizeVec3( vertical ) == 0.0f ) {
		vertical[0] = 0.0f; vertical[1] = 0.0f; vertical[2] = 1.0f;
	}

	float samplePoint[3];
	awb::ScaleAddVec3( sourceOrigin, -occ::kSurfaceBias, toSource, samplePoint );
	if ( ( SyntheticPointContents( world, samplePoint ) & occlusionMask ) != 0 ) {
		awb::ScaleAddVec3( sourceOrigin, -occ::kSurfaceEscape, toSource, samplePoint );
		if ( ( SyntheticPointContents( world, samplePoint ) & occlusionMask ) != 0 ) {
			std::memcpy( samplePoint, sourceOrigin, sizeof( samplePoint ) );
		}
	}

	auto traceBlocked = [&]( const float pt[3] ) -> bool {
		const awb::RayHit hit = SyntheticTraceRay( world, listenerOrigin, pt, occlusionMask );
		return hit.allsolid != 0 || hit.startsolid != 0 || hit.fraction < awb::kOcclusionRayBlockedFraction;
	};

	const bool centerBlocked = traceBlocked( samplePoint );
	int blocked = centerBlocked ? 1 : 0;
	int total = 1;

	if ( occ::UsesProbeFan( distance ) ) {
		const float spread = occ::ProbeSpreadForDistance( distance );
		float shifted[3];
		auto addProbe = [&]() {
			if ( ( SyntheticPointContents( world, shifted ) & occlusionMask ) != 0 ) {
				return;
			}
			++total;
			if ( traceBlocked( shifted ) ) {
				++blocked;
			}
		};
		awb::ScaleAddVec3( samplePoint, spread, right, shifted );
		addProbe();
		awb::ScaleAddVec3( samplePoint, -spread, right, shifted );
		addProbe();
		awb::ScaleAddVec3( samplePoint, spread, vertical, shifted );
		addProbe();
		awb::ScaleAddVec3( samplePoint, -spread, vertical, shifted );
		addProbe();
	}

	out.raysTraced = static_cast<uint16_t>( total );
	out.rawOcclusion = occ::ApplyStrength( occ::OcclusionFromProbeHits( blocked, total, centerBlocked ), strength );
	return out;
}

std::vector<awb::VoiceQueryInput> BuildVoiceScene( uint32_t count, const float listenerOrigin[3] ) {
	std::vector<awb::VoiceQueryInput> voices;
	voices.reserve( count );
	for ( uint32_t i = 0; i < count; ++i ) {
		awb::VoiceQueryInput v;
		v.voiceIndex = i;
		v.voiceGeneration = 100u + i * 3u;
		v.isLoop = ( i % 2u == 1u ) ? 1u : 0u;
		if ( i % 11u == 0u ) {
			/* Near-field (< 64u, 0 occlusion rays, still checks liquid). */
			v.sourceOrigin[0] = listenerOrigin[0] + 24.0f;
			v.sourceOrigin[1] = listenerOrigin[1] + 18.0f;
			v.sourceOrigin[2] = listenerOrigin[2] + 4.0f;
		} else if ( i % 11u == 1u ) {
			/* Mid-field (64..96u, 1 center ray, no fan). */
			v.sourceOrigin[0] = listenerOrigin[0] + 80.0f;
			v.sourceOrigin[1] = listenerOrigin[1] - 12.0f;
			v.sourceOrigin[2] = listenerOrigin[2];
		} else if ( i % 11u == 2u ) {
			/* Surface-mounted impact flush on floor z = 0 (exercises bias/escape). */
			v.sourceOrigin[0] = listenerOrigin[0] + 190.0f;
			v.sourceOrigin[1] = listenerOrigin[1] + 60.0f;
			v.sourceOrigin[2] = 0.0f;
		} else if ( i % 11u == 3u ) {
			/* Inside water basin (liquidBoundary = true when listener is dry). */
			v.sourceOrigin[0] = -40.0f + static_cast<float>( ( i * 17u ) % 80u );
			v.sourceOrigin[1] = 280.0f + static_cast<float>( ( i * 13u ) % 100u );
			v.sourceOrigin[2] = 48.0f;
		} else if ( i % 11u == 4u ) {
			/* Inside lava pit (opaque liquid + liquidBoundary). */
			v.sourceOrigin[0] = 310.0f;
			v.sourceOrigin[1] = -220.0f;
			v.sourceOrigin[2] = 40.0f;
		} else if ( i % 11u == 5u ) {
			/* Embedded deep inside solid wall (exercises raw-origin fallback). */
			v.sourceOrigin[0] = 152.0f;
			v.sourceOrigin[1] = 0.0f;
			v.sourceOrigin[2] = 80.0f;
		} else {
			/* Distributed 3D ring across rooms, walls, and pillars (full 5-ray fan). */
			const float angle = static_cast<float>( i ) * 0.6180339f * 2.0f * kPi;
			const float radius = 140.0f + static_cast<float>( ( i * 47u ) % 520u );
			v.sourceOrigin[0] = listenerOrigin[0] + std::cos( angle ) * radius;
			v.sourceOrigin[1] = listenerOrigin[1] + std::sin( angle ) * radius;
			v.sourceOrigin[2] = 16.0f + static_cast<float>( ( i * 29u ) % 180u );
		}
		v.estimatedRays = awb::EstimateVoiceRays( listenerOrigin, v.sourceOrigin );
		voices.push_back( v );
	}
	return voices;
}

bool InitJobsForWorkers( int32_t workers ) {
	Jobs_Shutdown();
	jobConfig_t cfg;
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = workers;
	cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
	const jobInitResult_t r = Jobs_Init( &cfg );
	if ( r != JOB_INIT_OK && r != JOB_INIT_FALLBACK_INLINE ) {
		return false;
	}
	Jobs_SetThreadViolationHandler( &OnOwnerGuardViolation, nullptr );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND );
	return true;
}

/* =========================================================================
 * Test 1: Bit-exact parity across 0/1/2/4/8 workers, grains, profiles & reversed chunks
 * ========================================================================= */

bool TestParityAcrossWorkersGrainsProfilesAndReversedChunks() {
	const uint32_t prevViolations = g_ownerGuardViolations.load();
	const bool profileRavenModes[] = { false, true };
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8 };
	const uint32_t voiceCounts[] = { 0u, 1u, 3u, 7u, 16u, 32u, 64u, 96u, 128u, 256u };
	const uint32_t grains[] = { 0u, 1u, 2u, 4u, 16u };

	const float listenerLocations[][3] = {
		{ 0.0f, 0.0f, 64.0f },       /* central arena */
		{ -400.0f, 0.0f, 64.0f },    /* small room */
		{ 0.0f, -350.0f, 64.0f },    /* hallway */
		{ 900.0f, 0.0f, 64.0f }      /* outdoors under sky */
	};

	for ( bool ravenBits : profileRavenModes ) {
		const SyntheticWorld world = BuildMultiRoomWorld( 96, ravenBits );
		const int occlusionMask = kContentsSolid | ( ravenBits ? ( kRavenLava | kRavenSlime ) : ( kContentsLava | kContentsSlime ) );
		const int liquidMask = ravenBits ? ( kRavenLava | kRavenWater | kRavenSlime ) : ( kContentsLava | kContentsWater | kContentsSlime );

		for ( int32_t workers : workerCounts ) {
			CHECK( InitJobsForWorkers( workers ) );
			const jobPin_t pin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, nullptr, nullptr );
			CHECK( Jobs_PinIsValid( pin ) != 0 );

			for ( const auto &listener : listenerLocations ) {
				/* Serial reference for environment probes. */
				std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> refEnv{};
				const auto &dirs = awb::EnvironmentProbeDirections();
				for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
					refEnv[p] = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
				}
				const awb::EnvClassification refCls = awb::ClassifyEnvironmentProbes( refEnv.data() );

				for ( uint32_t vCount : voiceCounts ) {
					const std::vector<awb::VoiceQueryInput> voices = BuildVoiceScene( vCount, listener );
					uint32_t estRays = awb::kEnvironmentProbeTotal;
					std::vector<awb::VoiceQueryOutput> refVoices( vCount );
					for ( uint32_t i = 0; i < vCount; ++i ) {
						estRays += voices[i].estimatedRays;
						refVoices[i] = SerialEvaluateVoice( world, listener, voices[i].sourceOrigin,
							occlusionMask, liquidMask, 1.15f );
					}

					for ( uint32_t grain : grains ) {
						if ( grain > 1u && vCount < 32u ) {
							continue;
						}
						std::atomic<uint64_t> invalidIdx{ 0 };
						SyntheticWorld roWorld = world;
						roWorld.invalidWorkerIndexCount = &invalidIdx;
						roWorld.maxExpectedWorkerIndex = Jobs_WorkerCount();

						awb::BatchConfig cfg;
						cfg.enabled = true;
						cfg.minParallelRays = 1u;
						cfg.grain = grain;
						cfg.allowZeroWorkerDispatch = ( workers == 0 );

						awb::BatchRequest req;
						req.world = &roWorld;
						req.worldPin = pin;
						req.ops.traceRay = &WorldTraceOp;
						req.ops.pointContents = &WorldPointContentsOp;
						std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
						req.occlusionMask = occlusionMask;
						req.liquidMask = liquidMask;
						req.skySurfaceFlag = kSurfSky;
						req.occlusionStrength = 1.15f;
						req.includeEnvironmentProbes = true;
						req.voices = voices.empty() ? nullptr : voices.data();
						req.voiceCount = vCount;
						req.totalEstimatedRays = estRays;

						std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> gotEnv{};
						std::vector<awb::VoiceQueryOutput> gotVoices( vCount );
						awb::BatchOutput out;
						out.envProbes = gotEnv.data();
						out.voices = gotVoices.empty() ? nullptr : gotVoices.data();

						awb::BatchRunSummary summary;
						CHECK( awb::ExecuteBatch( cfg, req, out, &summary ) );
						CHECK( summary.executedViaJobPool );
						CHECK( summary.ownerFallbackItems == 0u );
						CHECK( invalidIdx.load() == 0u );

						for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
							CHECK( FloatBitEqual( gotEnv[p].distance, refEnv[p].distance ) );
							CHECK( gotEnv[p].blocked == refEnv[p].blocked );
							CHECK( gotEnv[p].hitSky == refEnv[p].hitSky );
						}
						const awb::EnvClassification gotCls = awb::ClassifyEnvironmentProbes( gotEnv.data() );
						CHECK( gotCls.presetIndex == refCls.presetIndex );
						CHECK( gotCls.outdoors == refCls.outdoors );

						for ( uint32_t i = 0; i < vCount; ++i ) {
							CHECK( FloatBitEqual( gotVoices[i].rawOcclusion, refVoices[i].rawOcclusion ) );
							CHECK( gotVoices[i].sourceInLiquid == refVoices[i].sourceInLiquid );
							CHECK( gotVoices[i].raysTraced == refVoices[i].raysTraced );
							CHECK( gotVoices[i].needsOwnerFallback == 0u );
						}
					}
				}
			}

			/* Deliberately reversed chunk completion order check on 64 voices + 11 env probes. */
			{
				const float listener[3] = { 0.0f, 0.0f, 64.0f };
				const std::vector<awb::VoiceQueryInput> voices = BuildVoiceScene( 64u, listener );
				std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> gotEnv{};
				std::vector<awb::VoiceQueryOutput> gotVoices( 64u );
				awb::BatchRequest req;
				req.world = &world;
				req.ops.traceRay = &WorldTraceOp;
				req.ops.pointContents = &WorldPointContentsOp;
				std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
				req.occlusionMask = occlusionMask;
				req.liquidMask = liquidMask;
				req.skySurfaceFlag = kSurfSky;
				req.occlusionStrength = 1.0f;
				req.includeEnvironmentProbes = true;
				req.voices = voices.data();
				req.voiceCount = 64u;

				awb::KernelContext kctx;
				kctx.request = &req;
				kctx.envProbes = gotEnv.data();
				kctx.voices = gotVoices.data();
				kctx.envCount = awb::kEnvironmentProbeTotal;

				const uint32_t total = awb::kEnvironmentProbeTotal + 64u;
				/* Execute second half strictly BEFORE first half, in reverse item order. */
				for ( uint32_t idx = total; idx > 0u; --idx ) {
					awb::EvaluateItem( kctx, idx - 1u, idx % 4u );
				}
				const auto &dirs = awb::EnvironmentProbeDirections();
				for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
					const awb::EnvProbeResult ref = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
					CHECK( FloatBitEqual( gotEnv[p].distance, ref.distance ) );
					CHECK( gotEnv[p].blocked == ref.blocked );
					CHECK( gotEnv[p].hitSky == ref.hitSky );
				}
				for ( uint32_t i = 0; i < 64u; ++i ) {
					const awb::VoiceQueryOutput ref = SerialEvaluateVoice( world, listener, voices[i].sourceOrigin,
						occlusionMask, liquidMask, 1.0f );
					CHECK( FloatBitEqual( gotVoices[i].rawOcclusion, ref.rawOcclusion ) );
					CHECK( gotVoices[i].sourceInLiquid == ref.sourceInLiquid );
				}
			}

			CHECK( Jobs_PinRelease( pin ) == 0u );
			Jobs_Shutdown();
		}
	}

	CHECK( g_ownerGuardViolations.load() == prevViolations );
	std::printf( "[PASS] parity across 0/1/2/4/8 workers, grains, Q3+Raven masks, and reversed completion\n" );
	return true;
}

/* =========================================================================
 * Test 2: Crossover cutoff & disabled serial path preservation
 * ========================================================================= */

bool TestCrossoverAndDisabledFallback() {
	CHECK( InitJobsForWorkers( 4 ) );
	const SyntheticWorld world = BuildMultiRoomWorld( 32, false );
	const float listener[3] = { 0.0f, 0.0f, 64.0f };
	const std::vector<awb::VoiceQueryInput> smallVoices = BuildVoiceScene( 4u, listener );
	std::vector<awb::VoiceQueryOutput> outVoices( smallVoices.size() );

	awb::BatchRequest req;
	req.world = &world;
	req.ops.traceRay = &WorldTraceOp;
	req.ops.pointContents = &WorldPointContentsOp;
	std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
	req.occlusionMask = kContentsSolid | kContentsLava | kContentsSlime;
	req.liquidMask = kContentsWater | kContentsLava | kContentsSlime;
	req.skySurfaceFlag = kSurfSky;
	req.voices = smallVoices.data();
	req.voiceCount = static_cast<uint32_t>( smallVoices.size() );
	req.totalEstimatedRays = 12u;

	awb::BatchOutput out;
	out.voices = outVoices.data();
	awb::BatchStats stats{};
	awb::BatchRunSummary summary;

	/* Disabled (default s_jobAudioTraces 0) -> must stay strictly serial. */
	awb::BatchConfig cfg;
	cfg.enabled = false;
	cfg.minParallelRays = 1u;
	CHECK( !awb::ExecuteBatch( cfg, req, out, &summary, &stats ) );
	CHECK( !summary.executedViaJobPool );
	CHECK( stats.serialSkippedCalls == 1u );

	/* Enabled, below crossover (12 < 24) -> stays strictly serial. */
	cfg.enabled = true;
	cfg.minParallelRays = 24u;
	CHECK( !awb::ExecuteBatch( cfg, req, out, &summary, &stats ) );
	CHECK( !summary.executedViaJobPool );
	CHECK( stats.serialSkippedCalls == 2u );

	/* Enabled, at/above crossover (24 >= 24) -> dispatches via pool. */
	req.totalEstimatedRays = 24u;
	CHECK( awb::ExecuteBatch( cfg, req, out, &summary, &stats ) );
	CHECK( summary.executedViaJobPool );
	CHECK( stats.batchedCalls == 1u );

	Jobs_Shutdown();
	std::printf( "[PASS] crossover cutoff and disabled serial fallback\n" );
	return true;
}

/* =========================================================================
 * Test 3: Selective owner-thread fallback parity
 * ========================================================================= */

bool TestOwnerThreadFallbackParity() {
	CHECK( InitJobsForWorkers( 4 ) );
	SyntheticWorld world = BuildMultiRoomWorld( 64, false );
	world.fallbackRayModulo = 5u; /* Force ~20% of rays/points to request owner fallback. */

	const float listener[3] = { 0.0f, 0.0f, 64.0f };
	const int occlusionMask = kContentsSolid | kContentsLava | kContentsSlime;
	const int liquidMask = kContentsWater | kContentsLava | kContentsSlime;
	const std::vector<awb::VoiceQueryInput> voices = BuildVoiceScene( 64u, listener );

	awb::BatchConfig cfg;
	cfg.enabled = true;
	cfg.minParallelRays = 1u;

	awb::BatchRequest req;
	req.world = &world;
	req.ops.traceRay = &WorldTraceOp;
	req.ops.pointContents = &WorldPointContentsOp;
	std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
	req.occlusionMask = occlusionMask;
	req.liquidMask = liquidMask;
	req.skySurfaceFlag = kSurfSky;
	req.includeEnvironmentProbes = true;
	req.voices = voices.data();
	req.voiceCount = static_cast<uint32_t>( voices.size() );
	req.totalEstimatedRays = 256u;

	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envOut{};
	std::vector<awb::VoiceQueryOutput> voiceOut( voices.size() );
	awb::BatchOutput out{ envOut.data(), voiceOut.data() };
	awb::BatchRunSummary summary;

	CHECK( awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.executedViaJobPool );
	CHECK( summary.ownerFallbackItems > 0u );

	/* Owner resolves ONLY fallback items serially and compares bit-exact against pure serial. */
	const auto &dirs = awb::EnvironmentProbeDirections();
	for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
		const awb::EnvProbeResult ref = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
		if ( envOut[p].needsOwnerFallback != 0u ) {
			envOut[p] = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
		}
		CHECK( FloatBitEqual( envOut[p].distance, ref.distance ) );
		CHECK( envOut[p].blocked == ref.blocked );
		CHECK( envOut[p].hitSky == ref.hitSky );
	}
	for ( uint32_t i = 0; i < voices.size(); ++i ) {
		const awb::VoiceQueryOutput ref = SerialEvaluateVoice( world, listener, voices[i].sourceOrigin,
			occlusionMask, liquidMask, 1.0f );
		if ( voiceOut[i].needsOwnerFallback != 0u ) {
			voiceOut[i] = SerialEvaluateVoice( world, listener, voices[i].sourceOrigin,
				occlusionMask, liquidMask, 1.0f );
		}
		CHECK( FloatBitEqual( voiceOut[i].rawOcclusion, ref.rawOcclusion ) );
		CHECK( voiceOut[i].sourceInLiquid == ref.sourceInLiquid );
	}

	Jobs_Shutdown();
	std::printf( "[PASS] owner-thread fallback parity (%u fallback items resolved identically)\n",
		summary.ownerFallbackItems );
	return true;
}

/* =========================================================================
 * Test 4: Scope teardown, mid-flight cancel, device recovery, map restart,
 *         zone transitions, smoothing/scheduling parity, and pause
 * ========================================================================= */

struct SimVoice {
	bool active = true;
	uint32_t generation = 1;
	float origin[3] = { 0.0f, 0.0f, 0.0f };
	float occlusion = 0.0f;
	float occlusionTarget = 0.0f;
	int lastSmoothTime = 0;
	bool occlusionInitialized = false;
	bool liquidBoundary = false;
	int nextEnvUpdateTime = 0;
};

static float SimApplyHysteresis( float prev, float measured ) {
	if ( measured > prev + kOcclusionTargetRiseHysteresis ) {
		return measured;
	}
	if ( measured < prev - kOcclusionTargetFallHysteresis ) {
		return measured;
	}
	return prev;
}

static void SimSmoothVoice( SimVoice &v, int now ) {
	if ( !v.occlusionInitialized ) {
		v.occlusion = 0.0f;
		v.occlusionTarget = 0.0f;
		v.lastSmoothTime = now;
		v.occlusionInitialized = true;
		return;
	}
	const int elapsed = ( std::max )( 0, ( std::min )( now - v.lastSmoothTime, 200 ) );
	if ( elapsed <= 0 ) {
		return;
	}
	const float rate = ( v.occlusionTarget > v.occlusion ) ? kOcclusionAttackPerSecond : kOcclusionReleasePerSecond;
	const float delta = rate * static_cast<float>( elapsed ) * 0.001f;
	if ( v.occlusion < v.occlusionTarget ) {
		v.occlusion = ( std::min )( v.occlusion + delta, v.occlusionTarget );
	} else if ( v.occlusion > v.occlusionTarget ) {
		v.occlusion = ( std::max )( v.occlusion - delta, v.occlusionTarget );
	}
	v.lastSmoothTime = now;
}

bool TestLifecycleZoneTransitionsPauseAndCancel() {
	CHECK( InitJobsForWorkers( 4 ) );
	const SyntheticWorld baseWorld = BuildMultiRoomWorld( 64, false );
	const float listener0[3] = { 0.0f, 0.0f, 64.0f };
	const int occlusionMask = kContentsSolid | kContentsLava | kContentsSlime;
	const int liquidMask = kContentsWater | kContentsLava | kContentsSlime;
	const std::vector<awb::VoiceQueryInput> voices = BuildVoiceScene( 64u, listener0 );
	std::vector<awb::VoiceQueryOutput> voiceOut( voices.size() );

	awb::BatchConfig cfg;
	cfg.enabled = true;
	cfg.minParallelRays = 1u;

	awb::BatchRequest req;
	req.world = &baseWorld;
	req.ops.traceRay = &WorldTraceOp;
	req.ops.pointContents = &WorldPointContentsOp;
	std::memcpy( req.listenerOrigin, listener0, sizeof( req.listenerOrigin ) );
	req.occlusionMask = occlusionMask;
	req.liquidMask = liquidMask;
	req.skySurfaceFlag = kSurfSky;
	req.voices = voices.data();
	req.voiceCount = static_cast<uint32_t>( voices.size() );
	req.totalEstimatedRays = 256u;
	awb::BatchOutput out{ nullptr, voiceOut.data() };
	awb::BatchRunSummary summary;

	/* 4A: Map restart (close JOB_SCOPE_MASK_MAP) rejects admission; reopen succeeds. */
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );
	CHECK( !awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.scopeInvalidated );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
	CHECK( awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.executedViaJobPool );

	/* 4B: Device disconnect & recovery (close JOB_SCOPE_MASK_SOUND -> reopen). */
	Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );
	CHECK( !awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.scopeInvalidated );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_SOUND );
	CHECK( awb::ExecuteBatch( cfg, req, out, &summary ) );
	CHECK( summary.executedViaJobPool );

	/* 4C: Mid-flight cancellation while workers are executing -> zero stale pub, zero leaked pins. */
	{
		const jobPin_t mapPin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, nullptr, nullptr );
		CHECK( Jobs_PinIsValid( mapPin ) != 0 );

		std::atomic<uint32_t> entered{ 0 };
		std::atomic<bool> release{ false };
		SyntheticWorld gatedWorld = baseWorld;
		gatedWorld.pauseGateEntered = &entered;
		gatedWorld.pauseGateRelease = &release;

		awb::BatchRequest cancelReq = req;
		cancelReq.world = &gatedWorld;
		cancelReq.worldPin = mapPin;
		awb::BatchConfig cancelCfg = cfg;
		cancelCfg.grain = 1u;

		/* Closer thread waits until at least one worker enters the kernel, then triggers
		 * map-scope invalidation (simulating concurrent teardown) and releases the gate. */
		std::thread invalidator( [&]() {
			while ( entered.load( std::memory_order_acquire ) == 0u ) {
				std::this_thread::yield();
			}
			Jobs_Cancel( JOB_SCOPE_MASK_MAP );
			release.store( true, std::memory_order_release );
		} );

		awb::BatchRunSummary cancelSummary;
		const bool ok = awb::ExecuteBatch( cancelCfg, cancelReq, out, &cancelSummary );
		invalidator.join();

		CHECK( !ok );
		CHECK( cancelSummary.cancelled || cancelSummary.scopeInvalidated );
		CHECK( Jobs_ScopeActiveWorkerPinCount( JOB_SCOPE_MASK_MAP ) == 0u );
		CHECK( Jobs_ScopeGroupPinCount( JOB_SCOPE_MASK_MAP ) == 0u );
		CHECK( Jobs_PinRefCount( mapPin ) == 1u );
		CHECK( Jobs_PinRelease( mapPin ) == 0u );
		CHECK( Jobs_ScopeActivePinCount( JOB_SCOPE_MASK_MAP ) == 0u );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
	}

	/* 4D: Multi-frame zone transitions, underwater transitions, pause/mute, voice generation
	 *     recycling, and exact 75 ms scheduling parity over 40 ticks (800 ms simulated). */
	{
		std::vector<azrt::AudioZone> zones( 2 );
		zones[0].name = "dry_hall";
		zones[0].mins = { { -500.0f, -500.0f, -100.0f } };
		zones[0].maxs = { { 150.0f, 180.0f, 400.0f } };
		zones[0].presetIndex = 4;
		zones[0].occlusionMultiplier = 1.25f;
		zones[0].flags = 0;

		zones[1].name = "wet_pool";
		zones[1].mins = { { -150.0f, 180.0f, -100.0f } };
		zones[1].maxs = { { 150.0f, 500.0f, 400.0f } };
		zones[1].presetIndex = 6;
		zones[1].occlusionMultiplier = 0.85f;
		zones[1].flags = azfmt::ZoneFlagUnderwater;

		std::vector<SimVoice> serialVoices( 64 );
		std::vector<SimVoice> batchVoices( 64 );
		for ( size_t i = 0; i < 64; ++i ) {
			std::memcpy( serialVoices[i].origin, voices[i].sourceOrigin, sizeof( serialVoices[i].origin ) );
			/* Stagger initial update cadence just like live gameplay voices. */
			serialVoices[i].nextEnvUpdateTime = static_cast<int>( ( i % 4u ) * 20u );
			batchVoices[i] = serialVoices[i];
		}

		for ( int tick = 0; tick < 40; ++tick ) {
			const int now = 1000 + tick * 20;
			const bool paused = ( tick >= 15 && tick < 20 );
			/* Listener walks smoothly from dry_hall (y=0) into wet_pool (y=300) and back. */
			const float yPos = ( tick < 20 ) ? static_cast<float>( tick ) * 16.0f : static_cast<float>( 40 - tick ) * 16.0f;
			const float curListener[3] = { 0.0f, yPos, 64.0f };
			const azrt::AudioZone *zone = azrt::FindAudioZone( zones, curListener );
			const float occMult = ( zone != nullptr ) ? zone->occlusionMultiplier : 1.0f;
			const bool underwater = ( zone != nullptr ) && ( ( zone->flags & azfmt::ZoneFlagUnderwater ) != 0 );

			/* Recycle voice 7 mid-run (generation bump). */
			if ( tick == 12 ) {
				++serialVoices[7].generation;
				serialVoices[7].occlusionInitialized = false;
				serialVoices[7].nextEnvUpdateTime = now;
				++batchVoices[7].generation;
				batchVoices[7].occlusionInitialized = false;
				batchVoices[7].nextEnvUpdateTime = now;
			}

			/* Serial update */
			for ( SimVoice &sv : serialVoices ) {
				if ( now >= sv.nextEnvUpdateTime ) {
					const awb::VoiceQueryOutput r = SerialEvaluateVoice( baseWorld, curListener, sv.origin,
						occlusionMask, liquidMask, 1.0f );
					float measured = awb::ClampFloatFinite( r.rawOcclusion * occMult, 0.0f, 1.0f );
					sv.liquidBoundary = ( ( r.sourceInLiquid != 0u ) != underwater );
					if ( sv.liquidBoundary ) {
						measured = ( std::max )( measured, kLiquidBoundaryOcclusionFloor );
					}
					if ( !sv.occlusionInitialized ) {
						sv.occlusion = sv.occlusionTarget = measured;
						sv.lastSmoothTime = now;
						sv.occlusionInitialized = true;
					} else {
						sv.occlusionTarget = SimApplyHysteresis( sv.occlusionTarget, measured );
					}
					sv.nextEnvUpdateTime = now + kVoiceEnvironmentIntervalMs;
				}
				if ( !paused ) {
					SimSmoothVoice( sv, now );
				}
			}

			/* Batched JOB-07 update */
			std::vector<awb::VoiceQueryInput> due;
			uint32_t estRays = 0u;
			for ( size_t i = 0; i < batchVoices.size(); ++i ) {
				if ( now >= batchVoices[i].nextEnvUpdateTime ) {
					awb::VoiceQueryInput item;
					item.voiceIndex = static_cast<uint32_t>( i );
					item.voiceGeneration = batchVoices[i].generation;
					std::memcpy( item.sourceOrigin, batchVoices[i].origin, sizeof( item.sourceOrigin ) );
					item.estimatedRays = awb::EstimateVoiceRays( curListener, item.sourceOrigin );
					estRays += item.estimatedRays;
					due.push_back( item );
				}
			}
			if ( !due.empty() ) {
				std::vector<awb::VoiceQueryOutput> dueOut( due.size() );
				awb::BatchRequest treq = req;
				std::memcpy( treq.listenerOrigin, curListener, sizeof( treq.listenerOrigin ) );
				treq.voices = due.data();
				treq.voiceCount = static_cast<uint32_t>( due.size() );
				treq.totalEstimatedRays = estRays;
				awb::BatchOutput tout{ nullptr, dueOut.data() };
				CHECK( awb::ExecuteBatch( cfg, treq, tout ) );

				for ( size_t k = 0; k < due.size(); ++k ) {
					SimVoice &bv = batchVoices[due[k].voiceIndex];
					CHECK( bv.generation == due[k].voiceGeneration );
					float measured = awb::ClampFloatFinite( dueOut[k].rawOcclusion * occMult, 0.0f, 1.0f );
					bv.liquidBoundary = ( ( dueOut[k].sourceInLiquid != 0u ) != underwater );
					if ( bv.liquidBoundary ) {
						measured = ( std::max )( measured, kLiquidBoundaryOcclusionFloor );
					}
					if ( !bv.occlusionInitialized ) {
						bv.occlusion = bv.occlusionTarget = measured;
						bv.lastSmoothTime = now;
						bv.occlusionInitialized = true;
					} else {
						bv.occlusionTarget = SimApplyHysteresis( bv.occlusionTarget, measured );
					}
					bv.nextEnvUpdateTime = now + kVoiceEnvironmentIntervalMs;
				}
			}
			for ( SimVoice &bv : batchVoices ) {
				if ( !paused ) {
					SimSmoothVoice( bv, now );
				}
			}

			/* Assert 100% bit-exact voice state & scheduling parity on every tick! */
			for ( size_t i = 0; i < serialVoices.size(); ++i ) {
				CHECK( FloatBitEqual( serialVoices[i].occlusion, batchVoices[i].occlusion ) );
				CHECK( FloatBitEqual( serialVoices[i].occlusionTarget, batchVoices[i].occlusionTarget ) );
				CHECK( serialVoices[i].liquidBoundary == batchVoices[i].liquidBoundary );
				CHECK( serialVoices[i].nextEnvUpdateTime == batchVoices[i].nextEnvUpdateTime );
				CHECK( serialVoices[i].lastSmoothTime == batchVoices[i].lastSmoothTime );
			}
		}
	}

	Jobs_Shutdown();
	std::printf( "[PASS] lifecycle (map restart, device recovery, mid-flight cancel, zones, pause, 40-tick scheduling)\n" );
	return true;
}

/* =========================================================================
 * Test 5: Real OpenAL Soft ALC_SOFT_loopback 64-voice PCM parity & underruns
 * ========================================================================= */

struct LoopbackAL {
#if defined( _WIN32 )
	HMODULE handle = nullptr;
#else
	void *handle = nullptr;
#endif
	std::string name;

	decltype( &::alcGetError ) alcGetError = nullptr;
	decltype( &::alcIsExtensionPresent ) alcIsExtensionPresent = nullptr;
	decltype( &::alcGetProcAddress ) alcGetProcAddress = nullptr;
	decltype( &::alcCreateContext ) alcCreateContext = nullptr;
	decltype( &::alcMakeContextCurrent ) alcMakeContextCurrent = nullptr;
	decltype( &::alcDestroyContext ) alcDestroyContext = nullptr;
	decltype( &::alcCloseDevice ) alcCloseDevice = nullptr;

	decltype( &::alGetError ) alGetError = nullptr;
	decltype( &::alGetProcAddress ) alGetProcAddress = nullptr;
	decltype( &::alIsExtensionPresent ) alIsExtensionPresent = nullptr;
	decltype( &::alGenBuffers ) alGenBuffers = nullptr;
	decltype( &::alDeleteBuffers ) alDeleteBuffers = nullptr;
	decltype( &::alBufferData ) alBufferData = nullptr;
	decltype( &::alGenSources ) alGenSources = nullptr;
	decltype( &::alDeleteSources ) alDeleteSources = nullptr;
	decltype( &::alSourcei ) alSourcei = nullptr;
	decltype( &::alSourcef ) alSourcef = nullptr;
	decltype( &::alSource3f ) alSource3f = nullptr;
	decltype( &::alSource3i ) alSource3i = nullptr;
	decltype( &::alSourcePlay ) alSourcePlay = nullptr;
	decltype( &::alSourceStop ) alSourceStop = nullptr;
	decltype( &::alSourceQueueBuffers ) alSourceQueueBuffers = nullptr;
	decltype( &::alSourceUnqueueBuffers ) alSourceUnqueueBuffers = nullptr;
	decltype( &::alGetSourcei ) alGetSourcei = nullptr;
	decltype( &::alListenerf ) alListenerf = nullptr;
	decltype( &::alListener3f ) alListener3f = nullptr;
	decltype( &::alListenerfv ) alListenerfv = nullptr;
	decltype( &::alDistanceModel ) alDistanceModel = nullptr;

	LPALCLOOPBACKOPENDEVICESOFT alcLoopbackOpenDeviceSOFT = nullptr;
	LPALCISRENDERFORMATSUPPORTEDSOFT alcIsRenderFormatSupportedSOFT = nullptr;
	LPALCRENDERSAMPLESSOFT alcRenderSamplesSOFT = nullptr;
	LPALGENFILTERS alGenFilters = nullptr;
	LPALDELETEFILTERS alDeleteFilters = nullptr;
	LPALFILTERI alFilteri = nullptr;
	LPALFILTERF alFilterf = nullptr;
	LPALGENEFFECTS alGenEffects = nullptr;
	LPALDELETEEFFECTS alDeleteEffects = nullptr;
	LPALEFFECTI alEffecti = nullptr;
	LPALEFFECTF alEffectf = nullptr;
	LPALGENAUXILIARYEFFECTSLOTS alGenAuxiliaryEffectSlots = nullptr;
	LPALDELETEAUXILIARYEFFECTSLOTS alDeleteAuxiliaryEffectSlots = nullptr;
	LPALAUXILIARYEFFECTSLOTI alAuxiliaryEffectSloti = nullptr;

	~LoopbackAL() {
		if ( handle != nullptr ) {
#if defined( _WIN32 )
			FreeLibrary( handle );
#else
			dlclose( handle );
#endif
		}
	}

	void *Sym( const char *sym ) const {
		if ( handle == nullptr ) {
			return nullptr;
		}
#if defined( _WIN32 )
		return reinterpret_cast<void *>( GetProcAddress( handle, sym ) );
#else
		return dlsym( handle, sym );
#endif
	}

	template<typename T>
	bool Load( T &dst, const char *sym ) {
		dst = reinterpret_cast<T>( Sym( sym ) );
		return dst != nullptr;
	}

	template<typename T>
	T LoadExt( ALCdevice *dev, const char *sym ) const {
		void *p = nullptr;
		if ( alcGetProcAddress != nullptr ) {
			p = alcGetProcAddress( dev, sym );
			if ( p == nullptr ) {
				p = alcGetProcAddress( nullptr, sym );
			}
		}
		if ( p == nullptr && alGetProcAddress != nullptr ) {
			p = alGetProcAddress( sym );
		}
		if ( p == nullptr ) {
			p = Sym( sym );
		}
		return reinterpret_cast<T>( p );
	}

	bool Open() {
#if defined( _WIN32 )
		const char *names[] = { "soft_oal.dll", "OpenAL32.dll" };
#elif defined( __APPLE__ )
		const char *names[] = { "libopenal.1.dylib", "libopenal.dylib" };
#else
		const char *names[] = { "libopenal.so.1", "libopenal.so" };
#endif
		for ( const char *candidate : names ) {
#if defined( _WIN32 )
			handle = LoadLibraryA( candidate );
#else
			handle = dlopen( candidate, RTLD_NOW | RTLD_LOCAL );
#endif
			if ( handle != nullptr ) {
				name = candidate;
				break;
			}
		}
		if ( handle == nullptr ) {
			return false;
		}
		bool ok = true;
		ok = Load( alcGetError, "alcGetError" ) && ok;
		ok = Load( alcIsExtensionPresent, "alcIsExtensionPresent" ) && ok;
		ok = Load( alcGetProcAddress, "alcGetProcAddress" ) && ok;
		ok = Load( alcCreateContext, "alcCreateContext" ) && ok;
		ok = Load( alcMakeContextCurrent, "alcMakeContextCurrent" ) && ok;
		ok = Load( alcDestroyContext, "alcDestroyContext" ) && ok;
		ok = Load( alcCloseDevice, "alcCloseDevice" ) && ok;
		ok = Load( alGetError, "alGetError" ) && ok;
		ok = Load( alGetProcAddress, "alGetProcAddress" ) && ok;
		ok = Load( alIsExtensionPresent, "alIsExtensionPresent" ) && ok;
		ok = Load( alGenBuffers, "alGenBuffers" ) && ok;
		ok = Load( alDeleteBuffers, "alDeleteBuffers" ) && ok;
		ok = Load( alBufferData, "alBufferData" ) && ok;
		ok = Load( alGenSources, "alGenSources" ) && ok;
		ok = Load( alDeleteSources, "alDeleteSources" ) && ok;
		ok = Load( alSourcei, "alSourcei" ) && ok;
		ok = Load( alSourcef, "alSourcef" ) && ok;
		ok = Load( alSource3f, "alSource3f" ) && ok;
		ok = Load( alSource3i, "alSource3i" ) && ok;
		ok = Load( alSourcePlay, "alSourcePlay" ) && ok;
		ok = Load( alSourceStop, "alSourceStop" ) && ok;
		ok = Load( alSourceQueueBuffers, "alSourceQueueBuffers" ) && ok;
		ok = Load( alSourceUnqueueBuffers, "alSourceUnqueueBuffers" ) && ok;
		ok = Load( alGetSourcei, "alGetSourcei" ) && ok;
		ok = Load( alListenerf, "alListenerf" ) && ok;
		ok = Load( alListener3f, "alListener3f" ) && ok;
		ok = Load( alListenerfv, "alListenerfv" ) && ok;
		ok = Load( alDistanceModel, "alDistanceModel" ) && ok;
		if ( !ok ) {
			return false;
		}
		alcLoopbackOpenDeviceSOFT = LoadExt<LPALCLOOPBACKOPENDEVICESOFT>( nullptr, "alcLoopbackOpenDeviceSOFT" );
		return alcLoopbackOpenDeviceSOFT != nullptr;
	}
};

struct LoopbackRenderResult {
	std::vector<float> pcm;
	bool alError = false;
	uint32_t streamUnderruns = 0;
	int finalPreset = -1;
};

LoopbackRenderResult RenderVoiceHeavyLoopbackScene(
	const LoopbackAL &al,
	ALCdevice *device,
	bool efxAvailable,
	const SyntheticWorld &world,
	bool useBatchedJobs ) {
	LoopbackRenderResult result;
	constexpr int kSampleRate = 48000;
	constexpr int kFramesPerTick = 960; /* 20 ms per audio update tick */
	constexpr int kTicks = 12;          /* 240 ms total rendered */
	constexpr uint32_t kVoiceCount = 64u;

	const bool hrtfAvailable = al.alcIsExtensionPresent( device, "ALC_SOFT_HRTF" ) == ALC_TRUE;
	std::vector<ALCint> attrs = {
		ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT,
		ALC_FORMAT_TYPE_SOFT, ALC_FLOAT_SOFT,
		ALC_FREQUENCY, kSampleRate,
		ALC_REFRESH, 100,
		ALC_MONO_SOURCES, 96,
		ALC_STEREO_SOURCES, 8
	};
	if ( hrtfAvailable ) {
		attrs.push_back( ALC_HRTF_SOFT );
		attrs.push_back( ALC_TRUE );
	}
	attrs.push_back( 0 );
	ALCcontext *ctx = al.alcCreateContext( device, attrs.data() );
	if ( ctx == nullptr || al.alcMakeContextCurrent( ctx ) != ALC_TRUE ) {
		result.alError = true;
		if ( ctx != nullptr ) {
			al.alcDestroyContext( ctx );
		}
		return result;
	}

	al.alGetError();
	al.alDistanceModel( AL_INVERSE_DISTANCE_CLAMPED );
	if ( efxAvailable ) {
		al.alListenerf( AL_METERS_PER_UNIT, 0.0254f );
	}
	const ALfloat orient[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
	al.alListenerfv( AL_ORIENTATION, orient );
	al.alListener3f( AL_VELOCITY, 0.0f, 0.0f, 0.0f );

	ALuint reverbEffect = 0;
	ALuint auxSlot = 0;
	if ( efxAvailable && al.alGenEffects != nullptr && al.alGenAuxiliaryEffectSlots != nullptr ) {
		al.alGenEffects( 1, &reverbEffect );
		al.alEffecti( reverbEffect, AL_EFFECT_TYPE, AL_EFFECT_REVERB );
		al.alEffectf( reverbEffect, AL_REVERB_GAIN, 0.35f );
		al.alEffectf( reverbEffect, AL_REVERB_DECAY_TIME, 1.8f );
		al.alGenAuxiliaryEffectSlots( 1, &auxSlot );
		al.alAuxiliaryEffectSloti( auxSlot, AL_EFFECTSLOT_EFFECT, static_cast<ALint>( reverbEffect ) );
		al.alGetError();
	}

	/* Create 4 distinct mono tone buffers so every voice has deterministic spectral content. */
	std::array<ALuint, 4> buffers{};
	al.alGenBuffers( 4, buffers.data() );
	const float freqs[4] = { 261.63f, 392.0f, 523.25f, 880.0f };
	for ( int b = 0; b < 4; ++b ) {
		std::vector<short> tone( kSampleRate / 2 );
		for ( size_t s = 0; s < tone.size(); ++s ) {
			const float phase = 2.0f * kPi * freqs[b] * static_cast<float>( s ) / static_cast<float>( kSampleRate );
			tone[s] = static_cast<short>( std::sin( phase ) * 4000.0f );
		}
		al.alBufferData( buffers[b], AL_FORMAT_MONO16, tone.data(),
			static_cast<ALsizei>( tone.size() * sizeof( short ) ), kSampleRate );
	}

	/* Streaming source to verify zero stream underruns while world queries batch. */
	ALuint streamSource = 0;
	std::array<ALuint, 4> streamBuffers{};
	al.alGenSources( 1, &streamSource );
	al.alGenBuffers( 4, streamBuffers.data() );
	std::vector<short> streamChunk( kFramesPerTick );
	for ( int s = 0; s < kFramesPerTick; ++s ) {
		streamChunk[static_cast<size_t>( s )] = static_cast<short>(
			std::sin( 2.0f * kPi * 196.0f * static_cast<float>( s ) / static_cast<float>( kSampleRate ) ) * 2500.0f );
	}
	for ( ALuint sb : streamBuffers ) {
		al.alBufferData( sb, AL_FORMAT_MONO16, streamChunk.data(),
			static_cast<ALsizei>( streamChunk.size() * sizeof( short ) ), kSampleRate );
	}
	al.alSourcei( streamSource, AL_SOURCE_RELATIVE, AL_TRUE );
	al.alSource3f( streamSource, AL_POSITION, 0.0f, 0.0f, -1.0f );
	al.alSourcef( streamSource, AL_GAIN, 0.15f );
	al.alSourceQueueBuffers( streamSource, 4, streamBuffers.data() );
	al.alSourcePlay( streamSource );

	/* 64 spatial voices (32 one-shots + 32 looping) with direct & send EFX filters. */
	const float initListener[3] = { 0.0f, 0.0f, 64.0f };
	const std::vector<awb::VoiceQueryInput> baseVoices = BuildVoiceScene( kVoiceCount, initListener );
	std::vector<ALuint> sources( kVoiceCount, 0 );
	std::vector<ALuint> directFilters( kVoiceCount, 0 );
	std::vector<ALuint> sendFilters( kVoiceCount, 0 );
	std::vector<SimVoice> simVoices( kVoiceCount );

	al.alGenSources( static_cast<ALsizei>( kVoiceCount ), sources.data() );
	if ( efxAvailable && al.alGenFilters != nullptr ) {
		al.alGenFilters( static_cast<ALsizei>( kVoiceCount ), directFilters.data() );
		al.alGenFilters( static_cast<ALsizei>( kVoiceCount ), sendFilters.data() );
	}

	for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
		std::memcpy( simVoices[i].origin, baseVoices[i].sourceOrigin, sizeof( simVoices[i].origin ) );
		simVoices[i].generation = 1u;
		simVoices[i].nextEnvUpdateTime = static_cast<int>( ( i % 3u ) * 20u );

		al.alSourcei( sources[i], AL_BUFFER, static_cast<ALint>( buffers[i % 4u] ) );
		al.alSourcei( sources[i], AL_LOOPING, ( i % 2u == 1u ) ? AL_TRUE : AL_FALSE );
		al.alSourcei( sources[i], AL_SOURCE_RELATIVE, AL_FALSE );
		al.alSourcef( sources[i], AL_REFERENCE_DISTANCE, 80.0f );
		al.alSourcef( sources[i], AL_MAX_DISTANCE, 1330.0f );
		al.alSourcef( sources[i], AL_ROLLOFF_FACTOR, 1.0f );
		al.alSource3f( sources[i], AL_POSITION,
			simVoices[i].origin[0], simVoices[i].origin[1], simVoices[i].origin[2] );
		al.alSourcef( sources[i], AL_GAIN, 0.08f );
		al.alSourcePlay( sources[i] );
	}

	const int occlusionMask = kContentsSolid | kContentsLava | kContentsSlime;
	const int liquidMask = kContentsWater | kContentsLava | kContentsSlime;
	result.pcm.resize( static_cast<size_t>( kTicks * kFramesPerTick * 2 ), 0.0f );

	for ( int tick = 0; tick < kTicks; ++tick ) {
		const int now = tick * 20;
		const bool softMuted = ( tick == 6 || tick == 7 ); /* Exercise pause/mute transition. */
		const float listener[3] = { static_cast<float>( tick ) * 18.0f, static_cast<float>( tick ) * 14.0f, 64.0f };
		al.alListener3f( AL_POSITION, listener[0], listener[1], listener[2] );

		const bool envDue = ( tick == 0 || tick == 5 || tick == 10 );
		awb::EnvClassification envCls{ 1, false };

		if ( !useBatchedJobs ) {
			if ( envDue ) {
				std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envProbes{};
				const auto &dirs = awb::EnvironmentProbeDirections();
				for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
					envProbes[p] = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
				}
				envCls = awb::ClassifyEnvironmentProbes( envProbes.data() );
				result.finalPreset = envCls.presetIndex;
			}
			for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
				if ( now >= simVoices[i].nextEnvUpdateTime ) {
					const awb::VoiceQueryOutput r = SerialEvaluateVoice( world, listener, simVoices[i].origin,
						occlusionMask, liquidMask, 1.0f );
					float measured = awb::ClampFloatFinite( r.rawOcclusion, 0.0f, 1.0f );
					simVoices[i].liquidBoundary = ( r.sourceInLiquid != 0u );
					if ( simVoices[i].liquidBoundary ) {
						measured = ( std::max )( measured, kLiquidBoundaryOcclusionFloor );
					}
					if ( !simVoices[i].occlusionInitialized ) {
						simVoices[i].occlusion = simVoices[i].occlusionTarget = measured;
						simVoices[i].lastSmoothTime = now;
						simVoices[i].occlusionInitialized = true;
					} else {
						simVoices[i].occlusionTarget = SimApplyHysteresis( simVoices[i].occlusionTarget, measured );
					}
					simVoices[i].nextEnvUpdateTime = now + kVoiceEnvironmentIntervalMs;
				}
				SimSmoothVoice( simVoices[i], now );
			}
		} else {
			std::vector<awb::VoiceQueryInput> due;
			uint32_t estRays = envDue ? awb::kEnvironmentProbeTotal : 0u;
			for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
				if ( now >= simVoices[i].nextEnvUpdateTime ) {
					awb::VoiceQueryInput item;
					item.voiceIndex = i;
					item.voiceGeneration = simVoices[i].generation;
					std::memcpy( item.sourceOrigin, simVoices[i].origin, sizeof( item.sourceOrigin ) );
					item.estimatedRays = awb::EstimateVoiceRays( listener, item.sourceOrigin );
					estRays += item.estimatedRays;
					due.push_back( item );
				}
			}

			std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envProbes{};
			std::vector<awb::VoiceQueryOutput> dueOut( due.size() );
			awb::BatchConfig cfg;
			cfg.enabled = true;
			cfg.minParallelRays = 1u;

			awb::BatchRequest req;
			req.world = &world;
			req.ops.traceRay = &WorldTraceOp;
			req.ops.pointContents = &WorldPointContentsOp;
			std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
			req.occlusionMask = occlusionMask;
			req.liquidMask = liquidMask;
			req.skySurfaceFlag = kSurfSky;
			req.includeEnvironmentProbes = envDue;
			req.voices = due.empty() ? nullptr : due.data();
			req.voiceCount = static_cast<uint32_t>( due.size() );
			req.totalEstimatedRays = estRays;

			awb::BatchOutput out{ envDue ? envProbes.data() : nullptr, dueOut.empty() ? nullptr : dueOut.data() };
			if ( envDue || !due.empty() ) {
				awb::ExecuteBatch( cfg, req, out );
			}
			if ( envDue ) {
				envCls = awb::ClassifyEnvironmentProbes( envProbes.data() );
				result.finalPreset = envCls.presetIndex;
			}
			for ( size_t k = 0; k < due.size(); ++k ) {
				SimVoice &sv = simVoices[due[k].voiceIndex];
				float measured = awb::ClampFloatFinite( dueOut[k].rawOcclusion, 0.0f, 1.0f );
				sv.liquidBoundary = ( dueOut[k].sourceInLiquid != 0u );
				if ( sv.liquidBoundary ) {
					measured = ( std::max )( measured, kLiquidBoundaryOcclusionFloor );
				}
				if ( !sv.occlusionInitialized ) {
					sv.occlusion = sv.occlusionTarget = measured;
					sv.lastSmoothTime = now;
					sv.occlusionInitialized = true;
				} else {
					sv.occlusionTarget = SimApplyHysteresis( sv.occlusionTarget, measured );
				}
				sv.nextEnvUpdateTime = now + kVoiceEnvironmentIntervalMs;
			}
			for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
				SimSmoothVoice( simVoices[i], now );
			}
		}

		/* Apply exact OpenAL voice routing on owner thread in original voice order. */
		if ( envDue && auxSlot != 0 && reverbEffect != 0 && al.alEffectf != nullptr ) {
			const float decay = 0.9f + static_cast<float>( envCls.presetIndex ) * 0.35f;
			al.alEffectf( reverbEffect, AL_REVERB_DECAY_TIME, decay );
			al.alAuxiliaryEffectSloti( auxSlot, AL_EFFECTSLOT_EFFECT, static_cast<ALint>( reverbEffect ) );
		}
		for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
			const float occVal = simVoices[i].occlusion;
			const float directGain = occ::DirectGain( occVal );
			const float directHF = occ::DirectHF( 0.95f, occVal );
			const float wetGain = softMuted ? 0.0f : occ::WetGain( 0.35f, 0.5f, occVal );
			const float wetHF = occ::WetHF( 0.95f, occVal );
			al.alSourcef( sources[i], AL_GAIN, softMuted ? 0.0f : 0.08f );
			if ( efxAvailable && directFilters[i] != 0 && sendFilters[i] != 0 &&
				al.alFilteri != nullptr && al.alFilterf != nullptr ) {
				al.alFilteri( directFilters[i], AL_FILTER_TYPE, AL_FILTER_LOWPASS );
				al.alFilterf( directFilters[i], AL_LOWPASS_GAIN, directGain );
				al.alFilterf( directFilters[i], AL_LOWPASS_GAINHF, directHF );
				al.alSourcei( sources[i], AL_DIRECT_FILTER, static_cast<ALint>( directFilters[i] ) );

				al.alFilteri( sendFilters[i], AL_FILTER_TYPE, AL_FILTER_LOWPASS );
				al.alFilterf( sendFilters[i], AL_LOWPASS_GAIN, wetGain );
				al.alFilterf( sendFilters[i], AL_LOWPASS_GAINHF, wetHF );
				al.alSource3i( sources[i], AL_AUXILIARY_SEND_FILTER,
					static_cast<ALint>( auxSlot ), 0, static_cast<ALint>( sendFilters[i] ) );
			}
		}

		/* Service streaming source and verify zero underruns. */
		ALint processed = 0;
		ALint streamState = 0;
		al.alGetSourcei( streamSource, AL_BUFFERS_PROCESSED, &processed );
		al.alGetSourcei( streamSource, AL_SOURCE_STATE, &streamState );
		if ( streamState == AL_STOPPED ) {
			++result.streamUnderruns;
		}
		while ( processed > 0 ) {
			ALuint recycled = 0;
			al.alSourceUnqueueBuffers( streamSource, 1, &recycled );
			al.alSourceQueueBuffers( streamSource, 1, &recycled );
			--processed;
		}

		al.alcRenderSamplesSOFT( device,
			result.pcm.data() + static_cast<size_t>( tick * kFramesPerTick * 2 ),
			kFramesPerTick );
	}

	if ( al.alGetError() != AL_NO_ERROR ) {
		result.alError = true;
	}

	for ( uint32_t i = 0; i < kVoiceCount; ++i ) {
		al.alSourceStop( sources[i] );
		if ( efxAvailable ) {
			al.alSourcei( sources[i], AL_DIRECT_FILTER, AL_FILTER_NULL );
			al.alSource3i( sources[i], AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL );
		}
	}
	al.alSourceStop( streamSource );
	al.alSourcei( streamSource, AL_BUFFER, 0 );
	al.alDeleteSources( 1, &streamSource );
	al.alDeleteBuffers( 4, streamBuffers.data() );
	al.alDeleteSources( static_cast<ALsizei>( kVoiceCount ), sources.data() );
	if ( efxAvailable && al.alDeleteFilters != nullptr ) {
		al.alDeleteFilters( static_cast<ALsizei>( kVoiceCount ), directFilters.data() );
		al.alDeleteFilters( static_cast<ALsizei>( kVoiceCount ), sendFilters.data() );
	}
	al.alDeleteBuffers( 4, buffers.data() );
	if ( auxSlot != 0 && al.alDeleteAuxiliaryEffectSlots != nullptr ) {
		al.alAuxiliaryEffectSloti( auxSlot, AL_EFFECTSLOT_EFFECT, AL_EFFECT_NULL );
		al.alDeleteAuxiliaryEffectSlots( 1, &auxSlot );
	}
	if ( reverbEffect != 0 && al.alDeleteEffects != nullptr ) {
		al.alDeleteEffects( 1, &reverbEffect );
	}
	al.alcMakeContextCurrent( nullptr );
	al.alcDestroyContext( ctx );
	return result;
}

bool TestOpenALLoopbackVoiceHeavyPCMParity( bool requireLoopback ) {
	LoopbackAL al;
	if ( !al.Open() ) {
		if ( requireLoopback ) {
			std::fprintf( stderr, "[FAIL] OpenAL Soft ALC_SOFT_loopback required but unavailable\n" );
			return false;
		}
		std::printf( "[SKIP] OpenAL loopback 64-voice PCM parity: ALC_SOFT_loopback unavailable\n" );
		return true;
	}

	ALCdevice *device = al.alcLoopbackOpenDeviceSOFT( nullptr );
	if ( device == nullptr ) {
		if ( requireLoopback ) {
			std::fprintf( stderr, "[FAIL] could not open OpenAL Soft loopback device\n" );
			return false;
		}
		std::printf( "[SKIP] OpenAL loopback 64-voice PCM parity: could not open loopback device\n" );
		return true;
	}

	al.alcIsRenderFormatSupportedSOFT = al.LoadExt<LPALCISRENDERFORMATSUPPORTEDSOFT>( device, "alcIsRenderFormatSupportedSOFT" );
	al.alcRenderSamplesSOFT = al.LoadExt<LPALCRENDERSAMPLESSOFT>( device, "alcRenderSamplesSOFT" );
	if ( al.alcIsRenderFormatSupportedSOFT == nullptr || al.alcRenderSamplesSOFT == nullptr ||
		al.alcIsRenderFormatSupportedSOFT( device, 48000, ALC_STEREO_SOFT, ALC_FLOAT_SOFT ) != ALC_TRUE ) {
		al.alcCloseDevice( device );
		if ( requireLoopback ) {
			std::fprintf( stderr, "[FAIL] stereo float 48kHz loopback unsupported\n" );
			return false;
		}
		std::printf( "[SKIP] OpenAL loopback 64-voice PCM parity: render format unsupported\n" );
		return true;
	}

	const bool efxAvailable = al.alcIsExtensionPresent( device, "ALC_EXT_EFX" ) == ALC_TRUE;
	const bool hrtfAvailable = al.alcIsExtensionPresent( device, "ALC_SOFT_HRTF" ) == ALC_TRUE;
	if ( efxAvailable ) {
		al.alGenFilters = al.LoadExt<LPALGENFILTERS>( device, "alGenFilters" );
		al.alDeleteFilters = al.LoadExt<LPALDELETEFILTERS>( device, "alDeleteFilters" );
		al.alFilteri = al.LoadExt<LPALFILTERI>( device, "alFilteri" );
		al.alFilterf = al.LoadExt<LPALFILTERF>( device, "alFilterf" );
		al.alGenEffects = al.LoadExt<LPALGENEFFECTS>( device, "alGenEffects" );
		al.alDeleteEffects = al.LoadExt<LPALDELETEEFFECTS>( device, "alDeleteEffects" );
		al.alEffecti = al.LoadExt<LPALEFFECTI>( device, "alEffecti" );
		al.alEffectf = al.LoadExt<LPALEFFECTF>( device, "alEffectf" );
		al.alGenAuxiliaryEffectSlots = al.LoadExt<LPALGENAUXILIARYEFFECTSLOTS>( device, "alGenAuxiliaryEffectSlots" );
		al.alDeleteAuxiliaryEffectSlots = al.LoadExt<LPALDELETEAUXILIARYEFFECTSLOTS>( device, "alDeleteAuxiliaryEffectSlots" );
		al.alAuxiliaryEffectSloti = al.LoadExt<LPALAUXILIARYEFFECTSLOTI>( device, "alAuxiliaryEffectSloti" );
	}

	const SyntheticWorld mapA = BuildMultiRoomWorld( 96, false );
	const SyntheticWorld mapB = BuildMultiRoomWorld( 48, false );

	auto runFullCycle = [&]( bool useBatched ) -> LoopbackRenderResult {
		if ( useBatched && !InitJobsForWorkers( 4 ) ) {
			LoopbackRenderResult err;
			err.alError = true;
			return err;
		}
		/* Phase 1: Map A, 64 voices + pause + zone/environment changes + streaming. */
		LoopbackRenderResult phase1 = RenderVoiceHeavyLoopbackScene( al, device, efxAvailable, mapA, useBatched );
		/* Phase 2: Simulated device disconnect + recovery (close/drain/reopen SOUND scope). */
		if ( useBatched ) {
			Jobs_ScopeClose( JOB_SCOPE_MASK_SOUND );
			Jobs_ScopeDrain( JOB_SCOPE_MASK_SOUND );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_SOUND );
		}
		LoopbackRenderResult phase2 = RenderVoiceHeavyLoopbackScene( al, device, efxAvailable, mapA, useBatched );
		/* Phase 3: Simulated map restart (close/drain/reopen MAP scope, swap world to Map B). */
		if ( useBatched ) {
			Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
			Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );
			Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );
		}
		LoopbackRenderResult phase3 = RenderVoiceHeavyLoopbackScene( al, device, efxAvailable, mapB, useBatched );
		if ( useBatched ) {
			Jobs_Shutdown();
		}

		LoopbackRenderResult combined;
		combined.alError = phase1.alError || phase2.alError || phase3.alError;
		combined.streamUnderruns = phase1.streamUnderruns + phase2.streamUnderruns + phase3.streamUnderruns;
		combined.finalPreset = phase3.finalPreset;
		combined.pcm.reserve( phase1.pcm.size() + phase2.pcm.size() + phase3.pcm.size() );
		combined.pcm.insert( combined.pcm.end(), phase1.pcm.begin(), phase1.pcm.end() );
		combined.pcm.insert( combined.pcm.end(), phase2.pcm.begin(), phase2.pcm.end() );
		combined.pcm.insert( combined.pcm.end(), phase3.pcm.begin(), phase3.pcm.end() );
		return combined;
	};

	const LoopbackRenderResult serialRender = runFullCycle( false );
	const LoopbackRenderResult batchRender = runFullCycle( true );

	al.alcCloseDevice( device );

	CHECK( !serialRender.alError );
	CHECK( !batchRender.alError );
	CHECK( serialRender.streamUnderruns == 0u );
	CHECK( batchRender.streamUnderruns == 0u );
	CHECK( serialRender.finalPreset == batchRender.finalPreset );
	CHECK( serialRender.pcm.size() == batchRender.pcm.size() );
	CHECK( !serialRender.pcm.empty() );

	double sumSq = 0.0;
	double maxAbsDiff = 0.0;
	size_t exactDiffSamples = 0;
	for ( size_t i = 0; i < serialRender.pcm.size(); ++i ) {
		const float a = serialRender.pcm[i];
		const float b = batchRender.pcm[i];
		sumSq += static_cast<double>( a ) * static_cast<double>( a );
		const double diff = std::fabs( static_cast<double>( a ) - static_cast<double>( b ) );
		if ( diff > maxAbsDiff ) {
			maxAbsDiff = diff;
		}
		if ( !FloatBitEqual( a, b ) ) {
			++exactDiffSamples;
		}
	}
	const double rms = std::sqrt( sumSq / static_cast<double>( serialRender.pcm.size() ) );
	std::printf( "[PASS] OpenAL loopback 64-voice PCM parity + recovery + map-restart (%s, EFX=%s, HRTF=%s): %zu samples, RMS=%.6f, maxAbsDiff=%.9g, bitDiffs=%zu, underruns=%u\n",
		al.name.c_str(), efxAvailable ? "yes" : "no", hrtfAvailable ? "yes" : "no",
		serialRender.pcm.size(), rms, maxAbsDiff,
		exactDiffSamples, batchRender.streamUnderruns );
	CHECK( rms > 0.001 );
	CHECK( maxAbsDiff <= 1e-6 );
	return true;
}

/* =========================================================================
 * Benchmark: Audio update tail latency (p50/p95/p99) across 0, 1, 2, 4, 8 workers
 * ========================================================================= */

struct TailStats {
	double meanUs = 0.0;
	double minUs = 0.0;
	double p50Us = 0.0;
	double p95Us = 0.0;
	double p99Us = 0.0;
	double maxUs = 0.0;
};

TailStats ComputeTailStats( std::vector<double> samples ) {
	TailStats s;
	if ( samples.empty() ) {
		return s;
	}
	std::sort( samples.begin(), samples.end() );
	double sum = 0.0;
	for ( double v : samples ) {
		sum += v;
	}
	auto pct = [&]( double p ) -> double {
		const size_t idx = static_cast<size_t>( std::ceil( p * static_cast<double>( samples.size() ) ) );
		const size_t clamped = ( idx == 0u ) ? 0u : ( std::min )( idx - 1u, samples.size() - 1u );
		return samples[clamped];
	};
	s.meanUs = sum / static_cast<double>( samples.size() );
	s.minUs = samples.front();
	s.p50Us = pct( 0.50 );
	s.p95Us = pct( 0.95 );
	s.p99Us = pct( 0.99 );
	s.maxUs = samples.back();
	return s;
}

struct BenchEntry {
	uint32_t voices = 0;
	uint32_t rays = 0;
	std::string mode;
	int32_t workers = 0;
	TailStats stats;
	double speedupP50 = 1.0;
	double speedupP95 = 1.0;
	double speedupP99 = 1.0;
};

int RunBenchmark( bool jsonOutput, int iterations ) {
	const SyntheticWorld world = BuildMultiRoomWorld( 480, false );
	const float listener[3] = { 0.0f, 0.0f, 64.0f };
	const int occlusionMask = kContentsSolid | kContentsLava | kContentsSlime;
	const int liquidMask = kContentsWater | kContentsLava | kContentsSlime;
	const uint32_t voiceCounts[] = { 4u, 8u, 16u, 32u, 64u, 96u, 128u };
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8 };
	constexpr int kWarmup = 10;

	std::vector<BenchEntry> results;
	std::array<awb::EnvProbeResult, awb::kEnvironmentProbeTotal> envOut{};
	const auto &dirs = awb::EnvironmentProbeDirections();

	for ( uint32_t vCount : voiceCounts ) {
		const std::vector<awb::VoiceQueryInput> voices = BuildVoiceScene( vCount, listener );
		std::vector<awb::VoiceQueryOutput> voiceOut( vCount );
		uint32_t estRays = awb::kEnvironmentProbeTotal;
		for ( const auto &v : voices ) {
			estRays += v.estimatedRays;
		}

		/* Serial baseline */
		std::vector<double> serialSamples;
		serialSamples.reserve( static_cast<size_t>( iterations ) );
		volatile float sink = 0.0f;
		for ( int it = -kWarmup; it < iterations; ++it ) {
			const uint64_t t0 = Jobs_MonotonicTimeNs();
			for ( uint32_t p = 0; p < awb::kEnvironmentProbeTotal; ++p ) {
				envOut[p] = SerialProbeEnvironment( world, listener, dirs[p].data(), occlusionMask );
			}
			const awb::EnvClassification cls = awb::ClassifyEnvironmentProbes( envOut.data() );
			float acc = static_cast<float>( cls.presetIndex );
			for ( uint32_t i = 0; i < vCount; ++i ) {
				voiceOut[i] = SerialEvaluateVoice( world, listener, voices[i].sourceOrigin,
					occlusionMask, liquidMask, 1.0f );
				acc += voiceOut[i].rawOcclusion;
			}
			const uint64_t t1 = Jobs_MonotonicTimeNs();
			sink = acc;
			if ( it >= 0 ) {
				serialSamples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
			}
		}
		(void)sink;

		BenchEntry serialEntry;
		serialEntry.voices = vCount;
		serialEntry.rays = estRays;
		serialEntry.mode = "serial";
		serialEntry.workers = 0;
		serialEntry.stats = ComputeTailStats( serialSamples );
		results.push_back( serialEntry );

		for ( int32_t w : workerCounts ) {
			if ( !InitJobsForWorkers( w ) ) {
				return 1;
			}
			const jobPin_t pin = Jobs_PinCreate( JOB_SCOPE_MASK_MAP, nullptr, nullptr );
			awb::BatchConfig cfg;
			cfg.enabled = true;
			cfg.minParallelRays = 1u;
			cfg.allowZeroWorkerDispatch = ( w == 0 );

			awb::BatchRequest req;
			req.world = &world;
			req.worldPin = pin;
			req.ops.traceRay = &WorldTraceOp;
			req.ops.pointContents = &WorldPointContentsOp;
			std::memcpy( req.listenerOrigin, listener, sizeof( req.listenerOrigin ) );
			req.occlusionMask = occlusionMask;
			req.liquidMask = liquidMask;
			req.skySurfaceFlag = kSurfSky;
			req.includeEnvironmentProbes = true;
			req.voices = voices.data();
			req.voiceCount = vCount;
			req.totalEstimatedRays = estRays;

			awb::BatchOutput out{ envOut.data(), voiceOut.data() };
			std::vector<double> samples;
			samples.reserve( static_cast<size_t>( iterations ) );
			for ( int it = -kWarmup; it < iterations; ++it ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				const bool ok = awb::ExecuteBatch( cfg, req, out );
				const awb::EnvClassification cls = awb::ClassifyEnvironmentProbes( envOut.data() );
				float acc = static_cast<float>( cls.presetIndex );
				for ( uint32_t i = 0; i < vCount; ++i ) {
					acc += voiceOut[i].rawOcclusion;
				}
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				sink = acc + ( ok ? 1.0f : 0.0f );
				if ( it >= 0 ) {
					samples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
				}
			}

			BenchEntry entry;
			entry.voices = vCount;
			entry.rays = estRays;
			entry.mode = ( w == 0 ) ? "batch-0w-inline" : ( "batch-" + std::to_string( w ) + "w" );
			entry.workers = w;
			entry.stats = ComputeTailStats( samples );
			entry.speedupP50 = entry.stats.p50Us > 0.0 ? ( serialEntry.stats.p50Us / entry.stats.p50Us ) : 0.0;
			entry.speedupP95 = entry.stats.p95Us > 0.0 ? ( serialEntry.stats.p95Us / entry.stats.p95Us ) : 0.0;
			entry.speedupP99 = entry.stats.p99Us > 0.0 ? ( serialEntry.stats.p99Us / entry.stats.p99Us ) : 0.0;
			results.push_back( entry );

			Jobs_PinRelease( pin );
			Jobs_Shutdown();
		}
	}

	if ( jsonOutput ) {
		std::printf( "{\n" );
		std::printf( "  \"benchmark\": \"fntech3_audio_world_batch\",\n" );
		std::printf( "  \"iterations\": %d,\n", iterations );
		std::printf( "  \"brushes\": %zu,\n", world.brushes.size() );
		std::printf( "  \"entries\": [\n" );
		for ( size_t i = 0; i < results.size(); ++i ) {
			const BenchEntry &e = results[i];
			std::printf( "    {\"voices\": %u, \"rays\": %u, \"mode\": \"%s\", \"workers\": %d, "
				"\"mean_us\": %.2f, \"p50_us\": %.2f, \"p95_us\": %.2f, \"p99_us\": %.2f, "
				"\"min_us\": %.2f, \"max_us\": %.2f, \"speedup_p50\": %.3f, \"speedup_p95\": %.3f, \"speedup_p99\": %.3f}%s\n",
				e.voices, e.rays, e.mode.c_str(), e.workers,
				e.stats.meanUs, e.stats.p50Us, e.stats.p95Us, e.stats.p99Us,
				e.stats.minUs, e.stats.maxUs, e.speedupP50, e.speedupP95, e.speedupP99,
				( i + 1u < results.size() ) ? "," : "" );
		}
		std::printf( "  ]\n}\n" );
	} else {
		std::printf( "JOB-07 Spatial Audio World Query Batch Benchmark (%d iters, %zu brushes)\n",
			iterations, world.brushes.size() );
		std::printf( "%-7s %-6s %-16s %9s %9s %9s %9s %8s %8s\n",
			"Voices", "Rays", "Mode", "p50(us)", "p95(us)", "p99(us)", "mean(us)", "x(p50)", "x(p95)" );
		for ( const BenchEntry &e : results ) {
			std::printf( "%-7u %-6u %-16s %9.2f %9.2f %9.2f %9.2f %7.2fx %7.2fx\n",
				e.voices, e.rays, e.mode.c_str(),
				e.stats.p50Us, e.stats.p95Us, e.stats.p99Us, e.stats.meanUs,
				e.speedupP50, e.speedupP95 );
		}
	}
	return 0;
}

} // namespace

int main( int argc, char **argv ) {
	bool runBench = false;
	bool benchJson = false;
	bool requireLoopback = false;
	int benchIters = 150;

	for ( int i = 1; i < argc; ++i ) {
		if ( std::strcmp( argv[i], "--bench" ) == 0 ) {
			runBench = true;
		} else if ( std::strcmp( argv[i], "--bench-json" ) == 0 ) {
			runBench = true;
			benchJson = true;
		} else if ( std::strcmp( argv[i], "--require-loopback" ) == 0 ) {
			requireLoopback = true;
		} else if ( std::strncmp( argv[i], "--bench-iters=", 14 ) == 0 ) {
			const int parsed = std::atoi( argv[i] + 14 );
			if ( parsed > 0 && parsed <= 10000 ) {
				benchIters = parsed;
			}
		}
	}

	if ( runBench ) {
		return RunBenchmark( benchJson, benchIters );
	}

	if ( !TestParityAcrossWorkersGrainsProfilesAndReversedChunks() ) return 1;
	if ( !TestCrossoverAndDisabledFallback() ) return 1;
	if ( !TestOwnerThreadFallbackParity() ) return 1;
	if ( !TestLifecycleZoneTransitionsPauseAndCancel() ) return 1;
	if ( !TestOpenALLoopbackVoiceHeavyPCMParity( requireLoopback ) ) return 1;

	if ( g_ownerGuardViolations.load() != 0u ) {
		std::fprintf( stderr, "[FAIL] owner guard violations recorded: %u\n", g_ownerGuardViolations.load() );
		return 1;
	}

	std::printf( "All JOB-07 spatial audio batch tests passed\n" );
	return 0;
}
