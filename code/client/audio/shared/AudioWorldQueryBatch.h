/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.
===========================================================================
*/

#pragma once

#include "AudioOcclusion.h"
#include "../../../qcommon/jobs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fnql_audio_world_batch {

namespace occ = fnql_audio_occlusion;

constexpr uint32_t kEnvironmentAxialProbeCount = 6u;
constexpr uint32_t kEnvironmentSkyProbeCount = 5u;
constexpr uint32_t kEnvironmentProbeTotal = kEnvironmentAxialProbeCount + kEnvironmentSkyProbeCount;
constexpr float kEnvironmentProbeDistance = 768.0f;
constexpr float kDiagonalProbeComponent = 0.70710677f;
constexpr float kOcclusionRayBlockedFraction = 0.999f;

constexpr uint32_t kDefaultMinParallelRays = 64u;
constexpr uint32_t kMaxMinParallelRays = 4096u;
constexpr uint32_t kMaxGrain = 256u;

enum class QueryStatus : int {
	Ok = 0,
	FallbackOwner = 1,
	Error = -1
};

struct RayHit {
	float fraction = 1.0f;
	int surfaceFlags = 0;
	uint8_t allsolid = 0;
	uint8_t startsolid = 0;
};

/* Pure read-only world query callbacks executed inside worker kernels.
 * Must touch zero mutable engine globals, cvars, console, hunk/zone, va(),
 * VMs, or OpenAL state, and must use only private per-worker scratch indexed
 * by workerIndex. Returning QueryStatus::FallbackOwner defers the item to the
 * owner thread after the batch joins. */
struct WorldQueryOps {
	QueryStatus ( *traceRay )( const void *world, uint32_t workerIndex,
		const float start[3], const float end[3], int brushmask,
		RayHit *outHit, void *opsUser ) = nullptr;
	QueryStatus ( *pointContents )( const void *world, uint32_t workerIndex,
		const float point[3], int *outContents, void *opsUser ) = nullptr;
	void *opsUser = nullptr;
};

struct EnvProbeResult {
	float distance = kEnvironmentProbeDistance;
	uint8_t blocked = 0;
	uint8_t hitSky = 0;
	uint8_t needsOwnerFallback = 0;
};

struct EnvClassification {
	int presetIndex = 0;
	bool outdoors = false;
};

struct VoiceQueryInput {
	uint32_t voiceIndex = 0;
	uint32_t voiceGeneration = 0;
	uint8_t isLoop = 0;
	uint8_t reserved0 = 0;
	uint8_t reserved1 = 0;
	uint8_t reserved2 = 0;
	float sourceOrigin[3] = { 0.0f, 0.0f, 0.0f };
	uint32_t estimatedRays = 0;
};

struct VoiceQueryOutput {
	float rawOcclusion = 0.0f;
	uint8_t sourceInLiquid = 0;
	uint8_t needsOwnerFallback = 0;
	uint16_t raysTraced = 0;
};

struct BatchConfig {
	bool enabled = false;
	uint32_t minParallelRays = kDefaultMinParallelRays;
	uint32_t grain = 0; /* 0 = automatic grain */
	jobScopeMask_t scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND;
	jobPriority_t priority = JOB_PRIORITY_FOREGROUND;
	bool allowZeroWorkerDispatch = false;
};

struct BatchRequest {
	const void *world = nullptr;
	jobPin_t worldPin = JOB_PIN_INVALID_INIT;
	WorldQueryOps ops{};
	float listenerOrigin[3] = { 0.0f, 0.0f, 0.0f };
	int occlusionMask = 0;
	int liquidMask = 0;
	int skySurfaceFlag = 0;
	float occlusionStrength = 1.0f;
	bool includeEnvironmentProbes = false;
	const VoiceQueryInput *voices = nullptr;
	uint32_t voiceCount = 0;
	uint32_t totalEstimatedRays = 0;
};

struct BatchOutput {
	EnvProbeResult *envProbes = nullptr; /* [kEnvironmentProbeTotal] when includeEnvironmentProbes */
	VoiceQueryOutput *voices = nullptr;  /* [voiceCount] */
};

struct BatchRunSummary {
	bool executedViaJobPool = false;
	bool ranInline = false;
	bool fellBackToSerial = false;
	bool scopeInvalidated = false;
	bool cancelled = false;
	jobStatus_t jobStatus = JOB_STATUS_OK;
	jobRejectReason_t rejectReason = JOB_REJECT_NONE;
	uint32_t totalItems = 0;
	uint32_t envProbeCount = 0;
	uint32_t voiceCount = 0;
	uint32_t ownerFallbackItems = 0;
	uint32_t totalRaysTraced = 0;
};

struct BatchStats {
	uint64_t totalCalls = 0;
	uint64_t batchedCalls = 0;
	uint64_t serialSkippedCalls = 0;
	uint64_t fallbackCalls = 0;
	uint64_t cancelledCalls = 0;
	uint64_t ownerFallbackItems = 0;
	uint64_t totalEnvProbes = 0;
	uint64_t totalVoices = 0;
	uint64_t totalRaysTraced = 0;
};

inline float ClampFloatFinite( float value, float minimum, float maximum ) {
	if ( !std::isfinite( value ) || value < minimum ) {
		return minimum;
	}
	if ( value > maximum ) {
		return maximum;
	}
	return value;
}

/* Matches q_math.c VectorNormalize arithmetic identically so worker and serial
 * occlusion basis vectors are bit-for-bit identical under IEEE-754 float. */
inline float NormalizeVec3( float v[3] ) {
	float length = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
	if ( length != 0.0f ) {
		const float ilength = 1.0f / static_cast<float>( std::sqrt( length ) );
		length *= ilength;
		v[0] *= ilength;
		v[1] *= ilength;
		v[2] *= ilength;
	}
	return length;
}

inline void CrossVec3( const float a[3], const float b[3], float out[3] ) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

inline void ScaleAddVec3( const float base[3], float scale, const float dir[3], float out[3] ) {
	out[0] = base[0] + dir[0] * scale;
	out[1] = base[1] + dir[1] * scale;
	out[2] = base[2] + dir[2] * scale;
}

inline const std::array<std::array<float, 3>, kEnvironmentProbeTotal> &EnvironmentProbeDirections() {
	static const std::array<std::array<float, 3>, kEnvironmentProbeTotal> kDirs = {{
		{{  1.0f,  0.0f,  0.0f }},
		{{ -1.0f,  0.0f,  0.0f }},
		{{  0.0f,  1.0f,  0.0f }},
		{{  0.0f, -1.0f,  0.0f }},
		{{  0.0f,  0.0f,  1.0f }},
		{{  0.0f,  0.0f, -1.0f }},
		{{  0.0f,  0.0f,  1.0f }},
		{{  kDiagonalProbeComponent,  0.0f, kDiagonalProbeComponent }},
		{{ -kDiagonalProbeComponent,  0.0f, kDiagonalProbeComponent }},
		{{  0.0f,  kDiagonalProbeComponent, kDiagonalProbeComponent }},
		{{  0.0f, -kDiagonalProbeComponent, kDiagonalProbeComponent }}
	}};
	return kDirs;
}

inline uint32_t EstimateVoiceRays( const float listenerOrigin[3], const float sourceOrigin[3] ) {
	float toSource[3] = {
		sourceOrigin[0] - listenerOrigin[0],
		sourceOrigin[1] - listenerOrigin[1],
		sourceOrigin[2] - listenerOrigin[2]
	};
	const float distance = NormalizeVec3( toSource );
	if ( !occ::DistanceCanOcclude( distance ) ) {
		return 0u;
	}
	return occ::UsesProbeFan( distance ) ? 5u : 1u;
}

inline EnvProbeResult EvaluateEnvironmentProbeRay(
	const BatchRequest &req,
	uint32_t probeIndex,
	uint32_t workerIndex ) {
	EnvProbeResult result;
	result.distance = kEnvironmentProbeDistance;
	if ( probeIndex >= kEnvironmentProbeTotal ) {
		result.needsOwnerFallback = 1;
		return result;
	}

	const auto &dirs = EnvironmentProbeDirections();
	float end[3];
	ScaleAddVec3( req.listenerOrigin, kEnvironmentProbeDistance, dirs[probeIndex].data(), end );

	RayHit hit;
	const QueryStatus status = req.ops.traceRay(
		req.world, workerIndex, req.listenerOrigin, end, req.occlusionMask, &hit, req.ops.opsUser );
	if ( status != QueryStatus::Ok ) {
		result.needsOwnerFallback = 1;
		return result;
	}

	if ( hit.allsolid != 0 ) {
		result.distance = 0.0f;
		result.blocked = 1;
		result.hitSky = 0;
		return result;
	}

	result.distance = ClampFloatFinite( hit.fraction, 0.0f, 1.0f ) * kEnvironmentProbeDistance;
	if ( hit.startsolid != 0 || hit.fraction < 1.0f ) {
		result.blocked = 1;
		result.hitSky = ( ( hit.surfaceFlags & req.skySurfaceFlag ) != 0 ) ? 1u : 0u;
	}
	return result;
}

inline EnvClassification ClassifyEnvironmentProbes( const EnvProbeResult probes[kEnvironmentProbeTotal] ) {
	float distances[kEnvironmentAxialProbeCount];
	for ( uint32_t i = 0; i < kEnvironmentAxialProbeCount; ++i ) {
		distances[i] = probes[i].distance;
	}

	int skyHits = 0;
	int skyOpenings = 0;
	for ( uint32_t i = 0; i < kEnvironmentSkyProbeCount; ++i ) {
		const EnvProbeResult &result = probes[kEnvironmentAxialProbeCount + i];
		if ( result.hitSky != 0 ) {
			++skyHits;
		}
		if ( result.hitSky != 0 || result.blocked == 0 || result.distance > 512.0f ) {
			++skyOpenings;
		}
	}

	const float horizontalAverage = ( distances[0] + distances[1] + distances[2] + distances[3] ) * 0.25f;
	const float horizontalMin = ( std::min )( ( std::min )( distances[0], distances[1] ),
		( std::min )( distances[2], distances[3] ) );
	const float horizontalMax = ( std::max )( ( std::max )( distances[0], distances[1] ),
		( std::max )( distances[2], distances[3] ) );
	const float ceilingDistance = distances[4];
	const bool skyDominated = ( skyHits >= 3 ) || ( skyHits >= 2 && skyOpenings >= 4 );
	const bool outdoors = skyDominated || ( skyOpenings >= 4 && horizontalAverage > 192.0f && ceilingDistance > 256.0f );
	const bool hallway = ( horizontalMin > 1.0f && ( horizontalMax / horizontalMin ) > 1.85f && horizontalAverage < 320.0f );

	int presetIndex = 0;
	if ( outdoors ) {
		presetIndex = 5;
	} else if ( hallway ) {
		presetIndex = 3;
	} else if ( horizontalAverage < 110.0f ) {
		presetIndex = 0;
	} else if ( horizontalAverage < 220.0f ) {
		presetIndex = 1;
	} else if ( horizontalAverage < 360.0f ) {
		presetIndex = 2;
	} else {
		presetIndex = 4;
	}

	EnvClassification classification;
	classification.presetIndex = presetIndex;
	classification.outdoors = outdoors;
	return classification;
}

inline VoiceQueryOutput EvaluateVoiceOcclusionQuery(
	const BatchRequest &req,
	const VoiceQueryInput &voiceIn,
	uint32_t workerIndex ) {
	VoiceQueryOutput out;

	/* 1. Raw source-origin liquid check (performed even below occlusion min distance). */
	int sourceContents = 0;
	if ( req.ops.pointContents( req.world, workerIndex, voiceIn.sourceOrigin, &sourceContents, req.ops.opsUser ) != QueryStatus::Ok ) {
		out.needsOwnerFallback = 1;
		return out;
	}
	out.sourceInLiquid = ( ( sourceContents & req.liquidMask ) != 0 ) ? 1u : 0u;

	/* 2. Distance and orthonormal fan basis (matches ComputeOcclusionFactor). */
	float toSource[3] = {
		voiceIn.sourceOrigin[0] - req.listenerOrigin[0],
		voiceIn.sourceOrigin[1] - req.listenerOrigin[1],
		voiceIn.sourceOrigin[2] - req.listenerOrigin[2]
	};
	const float distance = NormalizeVec3( toSource );
	if ( !occ::DistanceCanOcclude( distance ) ) {
		out.rawOcclusion = 0.0f;
		out.raysTraced = 0;
		return out;
	}

	const float worldUp[3] = { 0.0f, 0.0f, 1.0f };
	float right[3];
	float vertical[3];
	CrossVec3( toSource, worldUp, right );
	if ( NormalizeVec3( right ) == 0.0f ) {
		right[0] = 1.0f;
		right[1] = 0.0f;
		right[2] = 0.0f;
	}
	CrossVec3( right, toSource, vertical );
	if ( NormalizeVec3( vertical ) == 0.0f ) {
		vertical[0] = 0.0f;
		vertical[1] = 0.0f;
		vertical[2] = 1.0f;
	}

	/* 3. ResolveOcclusionSamplePoint (surface bias -> surface escape -> raw origin). */
	float samplePoint[3];
	ScaleAddVec3( voiceIn.sourceOrigin, -occ::kSurfaceBias, toSource, samplePoint );
	int sampleContents = 0;
	if ( req.ops.pointContents( req.world, workerIndex, samplePoint, &sampleContents, req.ops.opsUser ) != QueryStatus::Ok ) {
		out.needsOwnerFallback = 1;
		return out;
	}
	if ( ( sampleContents & req.occlusionMask ) != 0 ) {
		ScaleAddVec3( voiceIn.sourceOrigin, -occ::kSurfaceEscape, toSource, samplePoint );
		if ( req.ops.pointContents( req.world, workerIndex, samplePoint, &sampleContents, req.ops.opsUser ) != QueryStatus::Ok ) {
			out.needsOwnerFallback = 1;
			return out;
		}
		if ( ( sampleContents & req.occlusionMask ) != 0 ) {
			samplePoint[0] = voiceIn.sourceOrigin[0];
			samplePoint[1] = voiceIn.sourceOrigin[1];
			samplePoint[2] = voiceIn.sourceOrigin[2];
		}
	}

	/* 4. Center ray. */
	RayHit centerHit;
	if ( req.ops.traceRay( req.world, workerIndex, req.listenerOrigin, samplePoint, req.occlusionMask, &centerHit, req.ops.opsUser ) != QueryStatus::Ok ) {
		out.needsOwnerFallback = 1;
		return out;
	}
	const bool centerBlocked = ( centerHit.allsolid != 0 || centerHit.startsolid != 0 || centerHit.fraction < kOcclusionRayBlockedFraction );
	int blocked = centerBlocked ? 1 : 0;
	int total = 1;

	/* 5. Optional 4-ray probe fan (discarding buried probes). */
	if ( occ::UsesProbeFan( distance ) ) {
		const float spread = occ::ProbeSpreadForDistance( distance );
		const float *const dirs[4] = { right, right, vertical, vertical };
		const float scales[4] = { spread, -spread, spread, -spread };

		for ( int i = 0; i < 4; ++i ) {
			float shifted[3];
			ScaleAddVec3( samplePoint, scales[i], dirs[i], shifted );

			int probeContents = 0;
			if ( req.ops.pointContents( req.world, workerIndex, shifted, &probeContents, req.ops.opsUser ) != QueryStatus::Ok ) {
				out.needsOwnerFallback = 1;
				return out;
			}
			if ( ( probeContents & req.occlusionMask ) != 0 ) {
				continue;
			}

			++total;
			RayHit fanHit;
			if ( req.ops.traceRay( req.world, workerIndex, req.listenerOrigin, shifted, req.occlusionMask, &fanHit, req.ops.opsUser ) != QueryStatus::Ok ) {
				out.needsOwnerFallback = 1;
				return out;
			}
			if ( fanHit.allsolid != 0 || fanHit.startsolid != 0 || fanHit.fraction < kOcclusionRayBlockedFraction ) {
				++blocked;
			}
		}
	}

	out.raysTraced = static_cast<uint16_t>( total );
	out.rawOcclusion = occ::ApplyStrength( occ::OcclusionFromProbeHits( blocked, total, centerBlocked ), req.occlusionStrength );
	return out;
}

struct KernelContext {
	const BatchRequest *request = nullptr;
	EnvProbeResult *envProbes = nullptr;
	VoiceQueryOutput *voices = nullptr;
	uint32_t envCount = 0;
};

inline void EvaluateItem( const KernelContext &ctx, uint32_t index, uint32_t workerIndex ) {
	if ( index < ctx.envCount ) {
		ctx.envProbes[index] = EvaluateEnvironmentProbeRay( *ctx.request, index, workerIndex );
		return;
	}
	const uint32_t voiceIdx = index - ctx.envCount;
	ctx.voices[voiceIdx] = EvaluateVoiceOcclusionQuery( *ctx.request, ctx.request->voices[voiceIdx], workerIndex );
}

inline jobStatus_t RangeKernel( jobRangeContext_t *jobCtx ) {
	if ( jobCtx == nullptr || jobCtx->userContext == nullptr ) {
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	const KernelContext *kctx = static_cast<const KernelContext *>( jobCtx->userContext );
	for ( uint32_t index = jobCtx->begin; index < jobCtx->end; ++index ) {
		if ( Jobs_ShouldCancel( jobCtx ) != 0 ) {
			return JOB_STATUS_CANCELLED;
		}
		EvaluateItem( *kctx, index, jobCtx->workerIndex );
	}
	return JOB_STATUS_OK;
}

inline uint32_t ChooseBatchGrain( uint32_t totalItems, uint32_t requestedGrain, uint32_t workerCount ) {
	if ( requestedGrain > 0u ) {
		return ( std::min )( requestedGrain, kMaxGrain );
	}
	if ( totalItems <= 1u ) {
		return 1u;
	}
	/* Target ~3 dynamic chunks per participant (workers + owner) so fast env
	 * rays and heavier 5-ray voices balance cleanly with low atomic contention. */
	const uint32_t participants = workerCount + 1u;
	const uint32_t targetChunks = participants * 3u;
	const uint32_t grain = ( totalItems + targetChunks - 1u ) / targetChunks;
	return ( std::max )( 1u, ( std::min )( grain, kMaxGrain ) );
}

/* Executes a frozen batch of independent world environment-probe rays and
 * due-voice occlusion queries via Jobs_RunRangeSync, joining synchronously
 * before returning. Returns true only when all outputs were computed and the
 * captured scope generations remained valid; returns false when disabled,
 * below crossover, rejected, cancelled, or invalidated so the owner can run
 * the authoritative serial path cleanly. */
inline bool ExecuteBatch(
	const BatchConfig &cfg,
	const BatchRequest &req,
	BatchOutput &out,
	BatchRunSummary *outSummary = nullptr,
	BatchStats *stats = nullptr ) {
	BatchRunSummary summary;
	const uint32_t envCount = req.includeEnvironmentProbes ? kEnvironmentProbeTotal : 0u;
	summary.envProbeCount = envCount;
	summary.voiceCount = req.voiceCount;
	summary.totalItems = envCount + req.voiceCount;

	if ( stats != nullptr ) {
		++stats->totalCalls;
	}

	auto finish = [&]( bool ok ) {
		if ( outSummary != nullptr ) {
			*outSummary = summary;
		}
		return ok;
	};

	if ( summary.totalItems == 0u ) {
		return finish( true );
	}

	if ( !cfg.enabled || req.world == nullptr ||
		req.ops.traceRay == nullptr || req.ops.pointContents == nullptr ) {
		if ( stats != nullptr ) {
			++stats->serialSkippedCalls;
		}
		return finish( false );
	}
	if ( envCount > 0u && out.envProbes == nullptr ) {
		if ( stats != nullptr ) {
			++stats->fallbackCalls;
		}
		summary.fellBackToSerial = true;
		return finish( false );
	}
	if ( req.voiceCount > 0u && ( req.voices == nullptr || out.voices == nullptr ) ) {
		if ( stats != nullptr ) {
			++stats->fallbackCalls;
		}
		summary.fellBackToSerial = true;
		return finish( false );
	}

	const uint32_t workers = Jobs_WorkerCount();
	if ( workers == 0u && !cfg.allowZeroWorkerDispatch ) {
		if ( stats != nullptr ) {
			++stats->serialSkippedCalls;
		}
		return finish( false );
	}

	if ( req.totalEstimatedRays < cfg.minParallelRays ) {
		if ( stats != nullptr ) {
			++stats->serialSkippedCalls;
		}
		return finish( false );
	}

	const jobScopeMask_t scopeMask = ( cfg.scopeMask != JOB_SCOPE_MASK_NONE )
		? cfg.scopeMask
		: ( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_SOUND );
	if ( Jobs_ScopeMaskOpen( scopeMask ) == 0 ) {
		summary.scopeInvalidated = true;
		summary.fellBackToSerial = true;
		if ( stats != nullptr ) {
			++stats->fallbackCalls;
		}
		return finish( false );
	}

	jobScopeSnapshot_t scopeSnapshot{};
	if ( Jobs_GetScopeSnapshot( scopeMask, &scopeSnapshot ) == 0 ) {
		summary.scopeInvalidated = true;
		summary.fellBackToSerial = true;
		if ( stats != nullptr ) {
			++stats->fallbackCalls;
		}
		return finish( false );
	}

	KernelContext kernelCtx;
	kernelCtx.request = &req;
	kernelCtx.envProbes = out.envProbes;
	kernelCtx.voices = out.voices;
	kernelCtx.envCount = envCount;

	jobRangeDesc_t desc;
	Jobs_DefaultRangeDesc( &desc );
	desc.scopeMask = scopeMask;
	desc.priority = cfg.priority;
	desc.count = summary.totalItems;
	desc.grain = ChooseBatchGrain( summary.totalItems, cfg.grain, workers );
	desc.fn = &RangeKernel;
	desc.input = req.voices;
	desc.inputBytes = static_cast<size_t>( req.voiceCount ) * sizeof( VoiceQueryInput );
	desc.output = out.voices;
	desc.outputBytes = static_cast<size_t>( req.voiceCount ) * sizeof( VoiceQueryOutput );
	desc.userContext = &kernelCtx;
	desc.bytesPerItem = sizeof( VoiceQueryInput ) + sizeof( VoiceQueryOutput );
	desc.extraBytes = ( envCount > 0u ) ? ( static_cast<size_t>( envCount ) * sizeof( EnvProbeResult ) ) : 0u;
	if ( Jobs_PinIsValid( req.worldPin ) != 0 ) {
		desc.pins[0] = req.worldPin;
		desc.pinCount = 1u;
	}

	jobGroupResult_t groupResult{};
	jobRejectReason_t rejectReason = JOB_REJECT_NONE;
	const jobStatus_t status = Jobs_RunRangeSync( &desc, &groupResult, &rejectReason );
	summary.jobStatus = status;
	summary.rejectReason = rejectReason;
	summary.ranInline = ( groupResult.ranInline != 0 );

	if ( status == JOB_STATUS_CANCELLED || groupResult.state == JOB_GROUP_CANCELLED ) {
		summary.cancelled = true;
		summary.fellBackToSerial = true;
		if ( stats != nullptr ) {
			++stats->cancelledCalls;
		}
		return finish( false );
	}
	if ( status != JOB_STATUS_OK || groupResult.canPublish == 0 ||
		Jobs_ScopeSnapshotValid( &scopeSnapshot ) == 0 ) {
		summary.scopeInvalidated = ( Jobs_ScopeSnapshotValid( &scopeSnapshot ) == 0 );
		summary.fellBackToSerial = true;
		if ( stats != nullptr ) {
			++stats->fallbackCalls;
		}
		return finish( false );
	}

	uint32_t ownerFallbacks = 0u;
	uint32_t raysTraced = 0u;
	for ( uint32_t i = 0; i < envCount; ++i ) {
		if ( out.envProbes[i].needsOwnerFallback != 0 ) {
			++ownerFallbacks;
		} else {
			++raysTraced;
		}
	}
	for ( uint32_t i = 0; i < req.voiceCount; ++i ) {
		if ( out.voices[i].needsOwnerFallback != 0 ) {
			++ownerFallbacks;
		} else {
			raysTraced += static_cast<uint32_t>( out.voices[i].raysTraced );
		}
	}

	summary.executedViaJobPool = true;
	summary.ownerFallbackItems = ownerFallbacks;
	summary.totalRaysTraced = raysTraced;
	if ( stats != nullptr ) {
		++stats->batchedCalls;
		stats->ownerFallbackItems += ownerFallbacks;
		stats->totalEnvProbes += envCount;
		stats->totalVoices += req.voiceCount;
		stats->totalRaysTraced += raysTraced;
	}
	return finish( true );
}

} // namespace fnql_audio_world_batch
