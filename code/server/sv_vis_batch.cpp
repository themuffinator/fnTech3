/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 source code.

fnTech3 source code is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or (at your
option) any later version.
===========================================================================
*/

#include "sv_vis_batch.h"
#include "../qcommon/jobs.h"

#include <cstring>

#if defined( _MSC_VER ) && !defined( __clang__ )
#include <intrin.h>
#endif

static_assert( ( sizeof( svVisClientOutput_t ) % 64u ) == 0u,
	"svVisClientOutput_t must be a multiple of 64 bytes to avoid worker false sharing" );
static_assert( SV_VIS_ENTITY_WORDS * 64u == SV_VIS_MAX_ENTITIES,
	"SV_VIS_ENTITY_WORDS must exactly cover SV_VIS_MAX_ENTITIES" );

namespace {

struct VisBatchKernelCtx {
	const svVisBatchInput_t *input;
	svVisClientOutput_t     *outputs;
};

static inline bool TestClusterBit(
	const uint8_t *pvs,
	size_t pvsClusterBytes,
	int32_t numClusters,
	int32_t cluster )
{
	if ( !pvs || cluster < 0 || cluster >= numClusters ) {
		return false;
	}
	const size_t byteIndex = static_cast<size_t>( cluster ) >> 3u;
	if ( byteIndex >= pvsClusterBytes ) {
		return false;
	}
	return ( pvs[byteIndex] & static_cast<uint8_t>( 1u << ( static_cast<unsigned>( cluster ) & 7u ) ) ) != 0u;
}

static void EvalSingleClient(
	const svVisBatchInput_t &in,
	const svVisClientInput_t &cl,
	svVisClientOutput_t &out )
{
	const uint32_t entityCount = in.entityCount;
	const uint32_t numWords = ( entityCount + 63u ) / 64u;
	const bool isWolfET = ( in.profileMode == SV_VIS_PROFILE_WOLFET );
	const bool isJKAMP = ( in.profileMode == SV_VIS_PROFILE_JKA_MP );
	const bool isJK2MP = ( in.profileMode == SV_VIS_PROFILE_JK2_MP );
	const bool isJediMP = isJKAMP || isJK2MP;
	const bool hasJediInlineData = ( in.flags & SV_VIS_BATCH_HAS_JEDI_INLINE_DATA ) != 0u;
	const bool noAreas = ( in.flags & SV_VIS_BATCH_NO_AREAS ) != 0u;

	const int32_t psClientNum = cl.psClientNum;
	const int32_t singleClientNum = cl.singleClientNum;
	const int32_t clientArea = cl.clientArea;
	const int32_t numAreas = in.numAreas;
	const int32_t numClusters = in.numClusters;
	const size_t pvsClusterBytes = in.pvsClusterBytes;
	const uint8_t *const pvs = cl.pvs;
	const uint8_t *const areaBits = cl.areaBits;
	const svVisEntityInput_t *const entities = in.entities;

	uint32_t candidateCount = 0u;
	uint32_t flagsPassCount = 0u;
	uint32_t hasClientMaskError = 0u;
	uint32_t hasAreaError = 0u;

	for ( uint32_t w = 0u; w < numWords; ++w ) {
		const uint32_t base = w * 64u;
		const uint32_t remaining = entityCount - base;
		const uint32_t countInWord = remaining < 64u ? remaining : 64u;

		uint64_t wFlags = 0u;
		uint64_t wBcast = 0u;
		uint64_t wPvs = 0u;
		uint64_t wCand = 0u;
		uint64_t wCmErr = 0u;
		uint64_t wAreaErr = 0u;

		for ( uint32_t bitIdx = 0u; bitIdx < countInWord; ++bitIdx ) {
			const uint32_t e = base + bitIdx;
			const uint64_t bit = static_cast<uint64_t>( 1u ) << bitIdx;
			const svVisEntityInput_t &ent = entities[e];
			const uint32_t svFlags = ent.svFlags;

			/* 1. Client flag tests (mirrors SV_EntityPassesSnapshotClientFlags). */
			if ( ( svFlags & SV_VIS_SVF_NOCLIENT ) != 0u ) {
				continue;
			}
			if ( ( svFlags & SV_VIS_SVF_SINGLECLIENT ) != 0u ) {
				if ( ent.singleClient != singleClientNum ) {
					continue;
				}
			}
			if ( ( svFlags & SV_VIS_SVF_NOTSINGLECLIENT ) != 0u ) {
				if ( ent.singleClient == psClientNum ) {
					continue;
				}
			}
			if ( !isJediMP && ( ( svFlags & SV_VIS_SVF_CLIENTMASK ) != 0u ) ) {
				if ( psClientNum < 0 || psClientNum >= 32 ) {
					/* Defer exact Com_Error(ERR_DROP) to owner in serial order. */
					wCmErr |= bit;
					wFlags |= bit;
					wCand |= bit;
					hasClientMaskError = 1u;
					continue;
				}
				const uint32_t clientMaskBit = 1u << static_cast<uint32_t>( psClientNum );
				if ( ( ~static_cast<uint32_t>( ent.singleClient ) & clientMaskBit ) != 0u ) {
					continue;
				}
			}

			/* 2. Optional inline Raven MP broadcast/admission rules. */
			bool jediForced = false;
			if ( isJediMP && hasJediInlineData ) {
				if ( ent.entityNum < 0 || ent.entityNum >= static_cast<int32_t>( SV_VIS_MAX_ENTITIES )
					|| psClientNum < 0 || psClientNum >= 32 ) {
					continue;
				}
				if ( isJKAMP && ( ( ent.jediFlags & SV_VIS_JEDI_FLAG_PERMANENT ) != 0u ) ) {
					continue;
				}
				const uint32_t uViewer = static_cast<uint32_t>( psClientNum );
				const bool named = ( ent.jediBroadcastClients[uViewer >> 5u]
					& ( 1u << ( uViewer & 31u ) ) ) != 0u;
				const bool isPortalEnt = isJKAMP
					&& ( ( ent.jediFlags & SV_VIS_JEDI_FLAG_PORTAL_ENT ) != 0u );
				jediForced = ( ent.entityNum == psClientNum ) || named
					|| ( ( svFlags & SV_VIS_SVF_BROADCAST ) != 0u ) || isPortalEnt;
			}

			wFlags |= bit;

			/* 3. Unconditional broadcast entities. */
			if ( ( ( svFlags & SV_VIS_SVF_BROADCAST ) != 0u ) || jediForced ) {
				wBcast |= bit;
				wCand |= bit;
				continue;
			}

			/* 4. WolfET origin-only brush test (bypasses area and extent tests). */
			if ( isWolfET && ( ( svFlags & SV_VIS_SVF_WOLFET_ORIGIN_ONLY ) != 0u ) ) {
				if ( TestClusterBit( pvs, pvsClusterBytes, numClusters, ent.wolfetOriginCluster ) ) {
					wPvs |= bit;
					wCand |= bit;
				}
				continue;
			}

			/* 5. Area connectivity check (exact match to CM_AreasConnected). */
			bool areaVisible = false;
			bool areaErr = false;
			if ( noAreas ) {
				areaVisible = true;
			} else if ( clientArea >= 0 ) {
				if ( ent.areanum >= 0 ) {
					if ( clientArea >= numAreas || ent.areanum >= numAreas ) {
						areaErr = true;
					} else if ( ( areaBits[static_cast<size_t>( ent.areanum ) >> 3u]
						& static_cast<uint8_t>( 1u << ( static_cast<unsigned>( ent.areanum ) & 7u ) ) ) != 0u ) {
						areaVisible = true;
					}
				}
				if ( !areaVisible && !areaErr && ent.areanum2 >= 0 ) {
					if ( clientArea >= numAreas || ent.areanum2 >= numAreas ) {
						areaErr = true;
					} else if ( ( areaBits[static_cast<size_t>( ent.areanum2 ) >> 3u]
						& static_cast<uint8_t>( 1u << ( static_cast<unsigned>( ent.areanum2 ) & 7u ) ) ) != 0u ) {
						areaVisible = true;
					}
				}
			}

			if ( areaErr ) {
				/* Defer exact Com_Error(ERR_DROP) to owner in serial order. */
				wAreaErr |= bit;
				wPvs |= bit;
				wCand |= bit;
				hasAreaError = 1u;
				continue;
			}
			if ( !areaVisible ) {
				continue;
			}

			/* 6. PVS cluster check (verbatim semantics of sv_snapshot.cpp:942-968,
			 * including the historical overflow-cluster scan behavior). */
			if ( ent.numClusters == 0 ) {
				continue;
			}

			bool pvsVisible = true;
			if ( ent.numClusters > 0 ) {
				if ( !pvs ) {
					pvsVisible = false;
				} else {
					const int32_t maxStored = static_cast<int32_t>( SV_VIS_MAX_ENT_CLUSTERS );
					const int32_t clampedClusters = ent.numClusters <= maxStored ? ent.numClusters : maxStored;
					int32_t i = 0;
					int32_t l = 0;
					for ( i = 0; i < clampedClusters; ++i ) {
						l = ent.clusternums[i];
						if ( TestClusterBit( pvs, pvsClusterBytes, numClusters, l ) ) {
							break;
						}
					}
					if ( i == ent.numClusters ) {
						if ( ent.lastCluster != 0 ) {
							const int32_t limitCluster = ent.lastCluster < numClusters
								? ent.lastCluster : ( numClusters > 0 ? numClusters - 1 : -1 );
							for ( ; l <= limitCluster; ++l ) {
								if ( TestClusterBit( pvs, pvsClusterBytes, numClusters, l ) ) {
									break;
								}
							}
							if ( l == ent.lastCluster ) {
								pvsVisible = false;
							}
						} else {
							pvsVisible = false;
						}
					}
				}
			}

			if ( pvsVisible ) {
				wPvs |= bit;
				wCand |= bit;
			}
		}

		out.flagsPassMask[w] = wFlags;
		out.broadcastMask[w] = wBcast;
		out.pvsVisibleMask[w] = wPvs;
		out.candidateMask[w] = wCand;
		out.clientMaskErrorMask[w] = wCmErr;
		out.areaErrorMask[w] = wAreaErr;

		flagsPassCount += SV_VisBatchPopcount64( wFlags );
		candidateCount += SV_VisBatchPopcount64( wCand );
	}

	/* Clear trailing words so stale bits from an earlier tick cannot leak. */
	for ( uint32_t w = numWords; w < SV_VIS_ENTITY_WORDS; ++w ) {
		out.flagsPassMask[w] = 0u;
		out.broadcastMask[w] = 0u;
		out.pvsVisibleMask[w] = 0u;
		out.candidateMask[w] = 0u;
		out.clientMaskErrorMask[w] = 0u;
		out.areaErrorMask[w] = 0u;
	}

	out.candidateCount = candidateCount;
	out.flagsPassCount = flagsPassCount;
	out.hasClientMaskError = hasClientMaskError;
	out.hasAreaError = hasAreaError;
	std::memset( out.reserved, 0, sizeof( out.reserved ) );
}

static int CustomDispatchCallback( uint32_t begin, uint32_t end, void *context )
{
	const auto *ctx = static_cast<const VisBatchKernelCtx *>( context );
	if ( !ctx || !ctx->input || !ctx->outputs ) {
		return -1;
	}
	SV_VisBatchEvaluateRange( ctx->input, ctx->outputs, begin, end );
	return 0;
}

static jobStatus_t JobsKernelTrampoline( jobRangeContext_t *ctx )
{
	const auto *kctx = static_cast<const VisBatchKernelCtx *>( ctx ? ctx->userContext : nullptr );
	if ( !kctx || !kctx->input || !kctx->outputs ) {
		if ( ctx ) {
			ctx->failedIndex = ctx->begin;
		}
		return JOB_STATUS_INVALID_ARGUMENT;
	}
	if ( Jobs_ShouldCancel( ctx ) ) {
		return JOB_STATUS_CANCELLED;
	}
	SV_VisBatchEvaluateRange( kctx->input, kctx->outputs, ctx->begin, ctx->end );
	return JOB_STATUS_OK;
}

static bool ValidateInput(
	const svVisBatchInput_t *input,
	const svVisClientOutput_t *outputs,
	uint32_t outputCapacity )
{
	if ( !input ) {
		return false;
	}
	if ( input->clientCount > SV_VIS_MAX_CLIENTS ) {
		return false;
	}
	if ( input->entityCount > SV_VIS_MAX_ENTITIES ) {
		return false;
	}
	if ( input->numAreas < 0 || static_cast<uint32_t>( input->numAreas ) > SV_VIS_MAX_AREAS ) {
		return false;
	}
	if ( input->numClusters < 0 ) {
		return false;
	}
	if ( input->clientCount > 0u ) {
		if ( !input->clients || !outputs || outputCapacity < input->clientCount ) {
			return false;
		}
	}
	if ( input->entityCount > 0u && !input->entities ) {
		return false;
	}
	switch ( input->profileMode ) {
	case SV_VIS_PROFILE_STANDARD:
	case SV_VIS_PROFILE_QL:
	case SV_VIS_PROFILE_RTCW_MP:
	case SV_VIS_PROFILE_WOLFET:
	case SV_VIS_PROFILE_JKA_MP:
	case SV_VIS_PROFILE_JK2_MP:
		break;
	default:
		return false;
	}
	return true;
}

} // namespace

extern "C" {

void SV_VisBatchDefaultOptions( svVisBatchOptions_t *outOptions )
{
	if ( !outOptions ) {
		return;
	}
	std::memset( outOptions, 0, sizeof( *outOptions ) );
	outOptions->allowParallel = 0;
	outOptions->minParallelClients = SV_VIS_DEFAULT_MIN_CLIENTS;
	outOptions->grain = 0u;
	outOptions->dispatchRange = nullptr;
	outOptions->dispatchUser = nullptr;
}

uint32_t SV_VisBatchChooseGrain(
	uint32_t clientCount,
	uint32_t workerCount,
	uint32_t requestedGrain )
{
	if ( clientCount == 0u ) {
		return 1u;
	}
	if ( requestedGrain > 0u ) {
		return requestedGrain > clientCount ? clientCount : requestedGrain;
	}
	/* Target up to 8 chunks per participant (grain=1 up to 40 clients on 4w,
	 * grain=2 at 41..64 clients) to minimize tail imbalance across skewed PVS views. */
	const uint32_t participants = workerCount + 1u;
	const uint32_t targetChunks = participants * 8u;
	uint32_t grain = ( clientCount + targetChunks - 1u ) / targetChunks;
	if ( grain == 0u ) {
		grain = 1u;
	}
	return grain;
}

void SV_VisBatchEvaluateRange(
	const svVisBatchInput_t *input,
	svVisClientOutput_t *outputs,
	uint32_t begin,
	uint32_t end )
{
	if ( !input || !outputs || begin >= end ) {
		return;
	}
	const uint32_t clampedEnd = end > input->clientCount ? input->clientCount : end;
	for ( uint32_t c = begin; c < clampedEnd; ++c ) {
		EvalSingleClient( *input, input->clients[c], outputs[c] );
	}
}

svVisBatchStatus_t SV_VisBatchExecute(
	const svVisBatchInput_t *input,
	svVisClientOutput_t *outputs,
	uint32_t outputCapacity,
	const svVisBatchOptions_t *options,
	svVisBatchStats_t *outStats )
{
	svVisBatchStats_t localStats{};
	if ( !ValidateInput( input, outputs, outputCapacity ) ) {
		if ( outStats ) {
			*outStats = localStats;
		}
		return SV_VIS_STATUS_INVALID_ARGUMENT;
	}

	if ( ( input->flags & SV_VIS_BATCH_CALLBACKS_MAY_MUTATE ) != 0u ) {
		if ( outStats ) {
			*outStats = localStats;
		}
		return SV_VIS_STATUS_EXCLUDED;
	}

	localStats.clientsEvaluated = input->clientCount;
	localStats.entitiesEvaluated = input->entityCount;

	if ( input->clientCount == 0u ) {
		if ( outStats ) {
			*outStats = localStats;
		}
		return SV_VIS_STATUS_OK;
	}

	svVisBatchOptions_t effOpts{};
	if ( options ) {
		effOpts = *options;
	} else {
		SV_VisBatchDefaultOptions( &effOpts );
	}
	const uint32_t minClients = effOpts.minParallelClients > 0u
		? effOpts.minParallelClients : SV_VIS_DEFAULT_MIN_CLIENTS;

	VisBatchKernelCtx kernelCtx{};
	kernelCtx.input = input;
	kernelCtx.outputs = outputs;

	if ( effOpts.allowParallel && input->clientCount >= minClients ) {
		if ( effOpts.dispatchRange != nullptr ) {
			const uint32_t grain = SV_VisBatchChooseGrain( input->clientCount, 4u, effOpts.grain );
			localStats.chosenGrain = grain;
			const int rc = effOpts.dispatchRange(
				input->clientCount,
				grain,
				CustomDispatchCallback,
				&kernelCtx,
				effOpts.dispatchUser );
			if ( rc != 0 ) {
				localStats.usedFallback = 1;
				if ( outStats ) {
					*outStats = localStats;
				}
				return SV_VIS_STATUS_FALLBACK;
			}
			localStats.usedParallel = 1;
			if ( outStats ) {
				*outStats = localStats;
			}
			return SV_VIS_STATUS_OK;
		}

		const uint32_t workers = Jobs_WorkerCount();
		if ( workers > 0u && Jobs_IsInitialized() ) {
			const uint32_t grain = SV_VisBatchChooseGrain( input->clientCount, workers, effOpts.grain );
			localStats.chosenGrain = grain;

			jobRangeDesc_t desc{};
			Jobs_DefaultRangeDesc( &desc );
			desc.scopeMask = JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION;
			desc.priority = JOB_PRIORITY_FOREGROUND;
			desc.flags = JOB_FLAG_NONE;
			desc.count = input->clientCount;
			desc.grain = grain;
			desc.fn = JobsKernelTrampoline;
			desc.input = input;
			desc.inputBytes = sizeof( svVisBatchInput_t );
			desc.output = outputs;
			desc.outputBytes = static_cast<size_t>( input->clientCount ) * sizeof( svVisClientOutput_t );
			desc.userContext = &kernelCtx;

			jobGroupResult_t result{};
			jobRejectReason_t reject = JOB_REJECT_NONE;
			const jobStatus_t status = Jobs_RunRangeSync( &desc, &result, &reject );
			if ( status != JOB_STATUS_OK || !result.canPublish ) {
				localStats.usedFallback = 1;
				if ( outStats ) {
					*outStats = localStats;
				}
				return SV_VIS_STATUS_FALLBACK;
			}

			localStats.usedParallel = result.ranInline ? 0 : 1;
			localStats.usedFallback = result.ranInline ? 1 : 0;
			if ( outStats ) {
				*outStats = localStats;
			}
			return SV_VIS_STATUS_OK;
		}
	}

	/* Inline serial evaluation. */
	localStats.chosenGrain = input->clientCount;
	SV_VisBatchEvaluateRange( input, outputs, 0u, input->clientCount );
	if ( outStats ) {
		*outStats = localStats;
	}
	return SV_VIS_STATUS_OK;
}

uint32_t SV_VisBatchCtz64( uint64_t mask )
{
	if ( mask == 0u ) {
		return 64u;
	}
#if defined( __GNUC__ ) || defined( __clang__ )
	return static_cast<uint32_t>( __builtin_ctzll( mask ) );
#elif defined( _MSC_VER )
#if defined( _M_X64 ) || defined( _M_ARM64 )
	unsigned long idx = 0ul;
	_BitScanForward64( &idx, mask );
	return static_cast<uint32_t>( idx );
#else
	unsigned long idx = 0ul;
	const unsigned long lo = static_cast<unsigned long>( mask & 0xFFFFFFFFu );
	if ( lo != 0ul ) {
		_BitScanForward( &idx, lo );
		return static_cast<uint32_t>( idx );
	}
	const unsigned long hi = static_cast<unsigned long>( mask >> 32u );
	_BitScanForward( &idx, hi );
	return static_cast<uint32_t>( idx + 32ul );
#endif
#else
	uint32_t idx = 0u;
	while ( ( mask & 1u ) == 0u ) {
		mask >>= 1u;
		++idx;
	}
	return idx;
#endif
}

uint32_t SV_VisBatchPopcount64( uint64_t mask )
{
#if defined( __GNUC__ ) || defined( __clang__ )
	return static_cast<uint32_t>( __builtin_popcountll( mask ) );
#else
	uint64_t x = mask;
	x = x - ( ( x >> 1u ) & 0x5555555555555555ull );
	x = ( x & 0x3333333333333333ull ) + ( ( x >> 2u ) & 0x3333333333333333ull );
	x = ( x + ( x >> 4u ) ) & 0x0F0F0F0F0F0F0F0Full;
	return static_cast<uint32_t>( ( x * 0x0101010101010101ull ) >> 56u );
#endif
}

} // extern "C"
