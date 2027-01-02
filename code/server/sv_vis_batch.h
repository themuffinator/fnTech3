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

#ifndef FNTECH3_SV_VIS_BATCH_H
#define FNTECH3_SV_VIS_BATCH_H

/*
 * Frozen-tick per-client conservative server snapshot visibility batch kernel.
 *
 * Design and safety contract (JOB-08):
 *   - Strictly for shared-walk multiplayer profiles (Q3, QL, RTCW MP, WolfET,
 *     STVEF MP, JKA MP, JK2 MP). Single-player profiles and dedicated snapshot
 *     walkers (RTCW SP, STVEF SP, JKA SP, JK2 SP, Alice, F.A.K.K.2, MOHAA,
 *     Q3Test, Q3 IHV) never enter this path and stay strictly serial.
 *   - Owner thread copies compact read-only per-tick entity records, area
 *     connectivity bits, and client viewpoints once per tick before dispatch.
 *   - Worker threads read only the frozen input struct and immutable map PVS
 *     rows (protected by JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION) and
 *     write only to disjoint, cache-line-aligned per-client output bitsets.
 *   - Workers never write live entities or sv.snapshotCounter, never invoke
 *     game VM callbacks or engine globals, and never call Com_Error.
 *   - Owner thread reapplies bitmasks in original serial client/entity order,
 *     preserving every game query/callback, recursive portal, entity limit,
 *     sorting, delta encoding, reliable command, and netchan send on the owner.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SV_VIS_MAX_CLIENTS          64u
#define SV_VIS_MAX_ENTITIES         1024u
#define SV_VIS_MAX_ENT_CLUSTERS     16u
#define SV_VIS_MAX_AREA_BYTES       32u
#define SV_VIS_MAX_AREAS            ( SV_VIS_MAX_AREA_BYTES * 8u )
#define SV_VIS_ENTITY_WORDS         ( SV_VIS_MAX_ENTITIES / 64u )
#define SV_VIS_DEFAULT_MIN_CLIENTS  4u

/* Mirror of internal SVF_* bit constants from code/game/g_public.h
 * (static_assert-checked in sv_snapshot.cpp). */
#define SV_VIS_SVF_NOCLIENT             0x00000001u
#define SV_VIS_SVF_CLIENTMASK           0x00000002u
#define SV_VIS_SVF_BROADCAST            0x00000020u
#define SV_VIS_SVF_PORTAL               0x00000040u
#define SV_VIS_SVF_SINGLECLIENT         0x00000100u
#define SV_VIS_SVF_NOTSINGLECLIENT      0x00000800u
#define SV_VIS_SVF_RTCW_VISDUMMY        0x00040000u
#define SV_VIS_SVF_RTCW_VISDUMMY_MULT   0x00200000u
#define SV_VIS_SVF_WOLFET_ORIGIN_ONLY   0x00400000u

/* JKA MP / JK2 MP entity metadata bits packed in svVisEntityInput_t.jediFlags */
#define SV_VIS_JEDI_FLAG_PORTAL_ENT     0x01u
#define SV_VIS_JEDI_FLAG_PERMANENT      0x02u

typedef enum svVisProfileMode_e {
	SV_VIS_PROFILE_STANDARD = 0, /* Q3, STVEF MP */
	SV_VIS_PROFILE_QL       = 1, /* Quake Live */
	SV_VIS_PROFILE_RTCW_MP  = 2, /* Return to Castle Wolfenstein MP */
	SV_VIS_PROFILE_WOLFET   = 3, /* Wolfenstein: Enemy Territory */
	SV_VIS_PROFILE_JKA_MP   = 4, /* Jedi Academy MP */
	SV_VIS_PROFILE_JK2_MP   = 5  /* Jedi Outcast MP */
} svVisProfileMode_t;

typedef enum svVisBatchFlags_e {
	SV_VIS_BATCH_NONE                   = 0u,
	SV_VIS_BATCH_NO_AREAS               = ( 1u << 0 ), /* cm_noAreas != 0 */
	SV_VIS_BATCH_HAS_QL_GAME_QUERIES    = ( 1u << 1 ), /* SV_GameQueryExportsAvailable() */
	SV_VIS_BATCH_HAS_JEDI_INLINE_DATA   = ( 1u << 2 ), /* jediBroadcastClients/jediFlags populated */
	SV_VIS_BATCH_CALLBACKS_MAY_MUTATE   = ( 1u << 3 )  /* Earlier callbacks may invalidate inputs */
} svVisBatchFlags_t;

typedef enum svVisBatchStatus_e {
	SV_VIS_STATUS_OK               = 0,
	SV_VIS_STATUS_EXCLUDED         = 1, /* Safety policy excluded batching; use serial */
	SV_VIS_STATUS_FALLBACK         = 2, /* Scope closed, cancelled, or dispatch failed; use serial */
	SV_VIS_STATUS_INVALID_ARGUMENT = -1
} svVisBatchStatus_t;

/* Compact read-only per-entity visibility record frozen once per tick on owner. */
typedef struct svVisEntityInput_s {
	int32_t  entityNum;
	uint32_t svFlags;
	int32_t  singleClient;
	int32_t  areanum;
	int32_t  areanum2;
	int32_t  numClusters;
	int32_t  lastCluster;
	int32_t  wolfetOriginCluster;
	int32_t  clusternums[SV_VIS_MAX_ENT_CLUSTERS];
	uint32_t jediBroadcastClients[2];
	uint8_t  jediFlags;
	uint8_t  reserved[3];
} svVisEntityInput_t;

/* Compact read-only per-client primary viewpoint record frozen once per tick on owner. */
typedef struct svVisClientInput_s {
	int32_t        viewerClientNum; /* client slot index (cl) */
	int32_t        psClientNum;     /* frame->ps.clientNum */
	int32_t        singleClientNum; /* SV_SnapshotSingleClientNum(frame, cl) */
	int32_t        clientArea;      /* CM_LeafArea(leafnum) */
	int32_t        clientCluster;   /* CM_LeafCluster(leafnum) */
	int32_t        areaBytes;       /* CM_WriteAreaBits return value */
	const uint8_t *pvs;             /* Immutable CM_ClusterPVS(clientCluster) row */
	uint8_t        areaBits[SV_VIS_MAX_AREA_BYTES]; /* Output of CM_WriteAreaBits */
} svVisClientInput_t;

/* Immutable frozen tick input shared across all workers. */
typedef struct svVisBatchInput_s {
	svVisProfileMode_t profileMode;
	uint32_t           flags;
	uint32_t           clientCount;
	uint32_t           entityCount;
	int32_t            numAreas;
	int32_t            numClusters;
	size_t             pvsClusterBytes;
	const svVisClientInput_t *clients;
	const svVisEntityInput_t *entities;
} svVisBatchInput_t;

/*
 * Disjoint per-client visibility bitsets produced by workers.
 * Size is an exact multiple of 64 bytes (832 bytes = 13 cache lines) so
 * adjacent clients never false-share when processed by different workers.
 */
typedef struct svVisClientOutput_s {
	/* Entities passing SV_EntityPassesSnapshotClientFlags (and inline Jedi
	 * admission if enabled), or flagged with a deferred SVF_CLIENTMASK error. */
	uint64_t flagsPassMask[SV_VIS_ENTITY_WORDS];
	/* Entities forced by SVF_BROADCAST (or inline Jedi broadcast). */
	uint64_t broadcastMask[SV_VIS_ENTITY_WORDS];
	/* Entities passing area + PVS (or WolfET origin-only), or area error. */
	uint64_t pvsVisibleMask[SV_VIS_ENTITY_WORDS];
	/* Union for fast owner scan when no per-entity owner predicate runs:
	 * broadcastMask | pvsVisibleMask | clientMaskErrorMask | areaErrorMask. */
	uint64_t candidateMask[SV_VIS_ENTITY_WORDS];
	/* Deferred owner error masks (workers never call Com_Error). */
	uint64_t clientMaskErrorMask[SV_VIS_ENTITY_WORDS];
	uint64_t areaErrorMask[SV_VIS_ENTITY_WORDS];
	uint32_t candidateCount;
	uint32_t flagsPassCount;
	uint32_t hasClientMaskError;
	uint32_t hasAreaError;
	uint32_t reserved[12];
} svVisClientOutput_t;

/* Optional custom range dispatcher (for deterministic tests / reversed order /
 * failure injection). Returns 0 on success, non-zero on cancellation/failure. */
typedef int ( *svVisBatchRangeCallback_t )( uint32_t begin, uint32_t end, void *context );

typedef int ( *svVisBatchDispatchFn_t )(
	uint32_t clientCount,
	uint32_t grain,
	svVisBatchRangeCallback_t callback,
	void *context,
	void *dispatchUser );

typedef struct svVisBatchOptions_s {
	int                    allowParallel;
	uint32_t               minParallelClients; /* 0 -> SV_VIS_DEFAULT_MIN_CLIENTS */
	uint32_t               grain;              /* 0 -> automatic */
	svVisBatchDispatchFn_t dispatchRange;      /* NULL -> use Jobs_RunRangeSync */
	void                  *dispatchUser;
} svVisBatchOptions_t;

typedef struct svVisBatchStats_s {
	int      usedParallel;
	int      usedFallback;
	uint32_t chosenGrain;
	uint32_t clientsEvaluated;
	uint32_t entitiesEvaluated;
} svVisBatchStats_t;

/* Initialize options to safe defaults (serial inline unless enabled). */
void SV_VisBatchDefaultOptions( svVisBatchOptions_t *outOptions );

/* Evaluate conservative visibility bitmasks for a single client range [begin, end).
 * Pure worker-safe function: reads only input, writes only outputs[begin..end). */
void SV_VisBatchEvaluateRange(
	const svVisBatchInput_t *input,
	svVisClientOutput_t *outputs,
	uint32_t begin,
	uint32_t end );

/* Execute visibility batch across clients (parallel via Jobs_RunRangeSync or
 * custom dispatcher when enabled and >= minParallelClients; inline otherwise). */
svVisBatchStatus_t SV_VisBatchExecute(
	const svVisBatchInput_t *input,
	svVisClientOutput_t *outputs,
	uint32_t outputCapacity,
	const svVisBatchOptions_t *options,
	svVisBatchStats_t *outStats );

/* Choose chunk grain for clientCount and active worker count. */
uint32_t SV_VisBatchChooseGrain(
	uint32_t clientCount,
	uint32_t workerCount,
	uint32_t requestedGrain );

/* Portable count-trailing-zeros for non-zero 64-bit bitmask iteration. */
uint32_t SV_VisBatchCtz64( uint64_t mask );

/* Portable popcount for 64-bit bitmask diagnostics. */
uint32_t SV_VisBatchPopcount64( uint64_t mask );

#ifdef __cplusplus
}
#endif

#endif /* FNTECH3_SV_VIS_BATCH_H */
