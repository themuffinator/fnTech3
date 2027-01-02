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

/*
 * Offline frozen-tick replay parity, adversarial safety, and crossover
 * benchmark harness for JOB-08 (server snapshot visibility batching).
 *
 * Modes:
 *   (default)       Run full parity, callback-order, packet-byte, profile,
 *                   error-ordering, thread-guard, and malformed-input suite.
 *   --bench         Run honest copy + filter + merge vs serial crossover sweep
 *                   across 0/4/8/12/16/32/64 clients x 128..1024 entities and
 *                   0/1/2/4/8/16 workers; print human-readable tables.
 *   --bench-json    Same sweep, emit machine-readable JSON to stdout.
 */

#include "../code/server/sv_vis_batch.h"
#include "../code/qcommon/jobs.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define TEST_CHECK( cond ) do { \
	if ( !( cond ) ) { \
		std::fprintf( stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond ); \
		std::exit( 1 ); \
	} \
} while ( 0 )

namespace {

constexpr int kMaxEntities = static_cast<int>( SV_VIS_MAX_ENTITIES );
constexpr int kMaxClients = static_cast<int>( SV_VIS_MAX_CLIENTS );
constexpr int kMaxSnapshotEntitiesStandard = 256;
constexpr int kMaxSnapshotEntitiesWolfET = 1024;
constexpr int kDefaultNumClusters = 256;
constexpr int kDefaultClusterBytes = kDefaultNumClusters / 8;
constexpr int kDefaultNumAreas = 32;

constexpr uint32_t kQLSpectatorFlag = 0x00004000u;
constexpr uint32_t kSelfPortal2Flag = 0x00020000u;
constexpr uint32_t kWolfETSelfPortalFlag = 0x00800000u;
constexpr uint32_t kRTCWViewingCameraFlag = 0x00000800u;

enum class AllProfileId {
	Q3 = 0,
	QL,
	RTCW_SP,
	RTCW_MP,
	WolfET,
	STVEF_SP,
	STVEF_MP,
	Q3_IHV,
	JKA_SP,
	JKA_MP,
	JK2_SP,
	JK2_MP,
	Alice,
	FAKK2,
	MOHAA,
	Q3Test,
	Count
};

static bool ProfileIsBatchEligible( AllProfileId profile, svVisProfileMode_t *outMode )
{
	switch ( profile ) {
	case AllProfileId::Q3:
	case AllProfileId::STVEF_MP:
		if ( outMode ) *outMode = SV_VIS_PROFILE_STANDARD;
		return true;
	case AllProfileId::QL:
		if ( outMode ) *outMode = SV_VIS_PROFILE_QL;
		return true;
	case AllProfileId::RTCW_MP:
		if ( outMode ) *outMode = SV_VIS_PROFILE_RTCW_MP;
		return true;
	case AllProfileId::WolfET:
		if ( outMode ) *outMode = SV_VIS_PROFILE_WOLFET;
		return true;
	case AllProfileId::JKA_MP:
		if ( outMode ) *outMode = SV_VIS_PROFILE_JKA_MP;
		return true;
	case AllProfileId::JK2_MP:
		if ( outMode ) *outMode = SV_VIS_PROFILE_JK2_MP;
		return true;
	default:
		/* All SP profiles (RTCW SP, STVEF SP, JKA SP, JK2 SP, Alice, FAKK2)
		 * plus MOHAA, Q3Test, and Q3 IHV stay strictly serial. */
		return false;
	}
}

struct Rng {
	uint32_t state;
	explicit Rng( uint32_t seed ) : state( seed ? seed : 0x9E3779B9u ) {}
	uint32_t Next()
	{
		uint32_t x = state;
		x ^= x << 13u;
		x ^= x >> 17u;
		x ^= x << 5u;
		state = x;
		return x;
	}
	int Range( int lo, int hi )
	{
		if ( hi <= lo ) return lo;
		return lo + static_cast<int>( Next() % static_cast<uint32_t>( hi - lo + 1 ) );
	}
};

struct ReplayEntity {
	int32_t  number = 0;
	bool     linked = true;
	uint32_t svFlags = 0u;
	int32_t  singleClient = 0;
	float    origin[3] = { 0.0f, 0.0f, 0.0f };
	float    origin2[3] = { 0.0f, 0.0f, 0.0f };
	float    currentOrigin[3] = { 0.0f, 0.0f, 0.0f };
	int32_t  generic1 = 0;
	int32_t  otherEntityNum = 0;
	uint32_t eFlags = 0u;
	uint32_t jediBroadcastClients[2] = { 0u, 0u };
	bool     isPortalEnt = false;
	bool     wolfetSnapshotCallback = false;
	/* Synthetic state payload serialized into snapshot packets */
	int32_t  modelindex = 0;
	int32_t  event = 0;
	/* svEntity_t visibility fields */
	int32_t  areanum = 0;
	int32_t  areanum2 = -1;
	int32_t  numClusters = 1;
	int32_t  clusternums[SV_VIS_MAX_ENT_CLUSTERS] = {};
	int32_t  lastCluster = 0;
	int32_t  wolfetOriginCluster = 0;
	int32_t  snapshotCounter = -1;
	/* Mirror of real server's ~1KB sharedEntity_t payload for realistic marshal bench */
	uint8_t  marshalPadding[896] = {};
};

struct ReplayClient {
	int32_t  slot = 0;
	int32_t  state = 4; /* CS_ACTIVE=4, CS_PRIMED=3, CS_CONNECTED=2, CS_ZOMBIE=1, CS_FREE=0 */
	bool     hasGentity = true;
	bool     isBot = false;
	bool     unsentFragments = false;
	bool     rateChoked = false;
	int32_t  lastSnapshotTime = 0;
	int32_t  snapshotMsec = 50;
	int32_t  psClientNum = 0;
	uint32_t psEFlags = 0u;
	float    origin[3] = { 0.0f, 0.0f, 0.0f };
	int32_t  viewArea = 0;
	int32_t  viewCluster = 0;
	int32_t  outgoingSequence = 100;
	int32_t  deltaMessage = 99;
	int32_t  lastClientCommand = 7;
	std::string reliableCommand;
};

enum class CallbackKind : uint8_t {
	QL_SuppressThaw = 1,
	QL_CanSeeClient = 2,
	QL_IsObjective = 3,
	WolfET_SnapshotCallback = 4,
	Jedi_Broadcast = 5
};

struct CallbackRecord {
	int32_t      viewerClient = 0;
	CallbackKind kind = CallbackKind::QL_SuppressThaw;
	int32_t      entityNum = 0;
	int32_t      result = 0;

	bool operator==( const CallbackRecord &o ) const
	{
		return viewerClient == o.viewerClient
			&& kind == o.kind
			&& entityNum == o.entityNum
			&& result == o.result;
	}
};

struct ClientSnapshotResult {
	int32_t              clientSlot = 0;
	bool                 sent = false;
	int32_t              areaBytes = 0;
	std::array<uint8_t, SV_VIS_MAX_AREA_BYTES> areaBits{};
	std::vector<int32_t> entityNumbers;
	std::vector<uint8_t> packetBytes;
	std::string          errorMessage;
	int32_t              errorEntityIndex = -1;

	bool operator==( const ClientSnapshotResult &o ) const
	{
		return clientSlot == o.clientSlot
			&& sent == o.sent
			&& areaBytes == o.areaBytes
			&& areaBits == o.areaBits
			&& entityNumbers == o.entityNumbers
			&& packetBytes == o.packetBytes
			&& errorMessage == o.errorMessage
			&& errorEntityIndex == o.errorEntityIndex;
	}
};

struct TickReplayResult {
	std::vector<ClientSnapshotResult> clients;
	std::vector<CallbackRecord>       callbacks;
	bool                              usedBatch = false;
	svVisBatchStatus_t                batchStatus = SV_VIS_STATUS_OK;
};

/* Deterministic bit-packer modeling SV_WriteSnapshotToClient wire bytes */
struct PacketWriter {
	std::vector<uint8_t> bytes;
	void PutU8( uint8_t v ) { bytes.push_back( v ); }
	void PutI32( int32_t v )
	{
		const uint32_t u = static_cast<uint32_t>( v );
		bytes.push_back( static_cast<uint8_t>( u & 0xFFu ) );
		bytes.push_back( static_cast<uint8_t>( ( u >> 8u ) & 0xFFu ) );
		bytes.push_back( static_cast<uint8_t>( ( u >> 16u ) & 0xFFu ) );
		bytes.push_back( static_cast<uint8_t>( ( u >> 24u ) & 0xFFu ) );
	}
	void PutFloat( float f )
	{
		uint32_t bits = 0u;
		std::memcpy( &bits, &f, sizeof( bits ) );
		PutI32( static_cast<int32_t>( bits ) );
	}
	void PutString( const std::string &s )
	{
		for ( char ch : s ) {
			bytes.push_back( static_cast<uint8_t>( ch ) );
		}
		bytes.push_back( 0u );
	}
};

struct OfflineReplayWorld {
	AllProfileId profile = AllProfileId::Q3;
	bool         qlQueryExports = false;
	bool         noAreas = false;
	bool         jediInlineData = true;
	bool         callbacksMayMutate = false;
	bool         mutatingCallbackTriggered = false;
	int32_t      serverTime = 50000;
	int32_t      svsTime = 50000;
	int32_t      snapFlagServerBit = 0x04;
	int32_t      numClusters = kDefaultNumClusters;
	int32_t      clusterBytes = kDefaultClusterBytes;
	int32_t      numAreas = kDefaultNumAreas;
	std::vector<uint8_t> pvsMatrix;     /* [numClusters * clusterBytes] */
	std::vector<int32_t> areaFloodNums; /* [numAreas] */
	std::vector<ReplayEntity> entities; /* [num_entities] */
	std::vector<ReplayClient> clients;  /* [maxclients] */
	int32_t      snapshotCounter = 0;

	/* Deterministic point->(area, cluster) lookup for portal origins */
	int32_t PointCluster( const float p[3] ) const
	{
		if ( numClusters <= 0 ) return 0;
		const int32_t hx = static_cast<int32_t>( std::floor( p[0] / 64.0f ) );
		const int32_t hy = static_cast<int32_t>( std::floor( p[1] / 64.0f ) );
		const int32_t hz = static_cast<int32_t>( std::floor( p[2] / 64.0f ) );
		uint32_t h = static_cast<uint32_t>( hx * 73856093 )
			^ static_cast<uint32_t>( hy * 19349663 )
			^ static_cast<uint32_t>( hz * 83492791 );
		return static_cast<int32_t>( h % static_cast<uint32_t>( numClusters ) );
	}

	int32_t PointArea( const float p[3] ) const
	{
		if ( numAreas <= 0 ) return 0;
		const int32_t hx = static_cast<int32_t>( std::floor( p[0] / 256.0f ) );
		const int32_t hy = static_cast<int32_t>( std::floor( p[1] / 256.0f ) );
		uint32_t h = static_cast<uint32_t>( hx * 2654435761u ) ^ static_cast<uint32_t>( hy * 2246822519u );
		return static_cast<int32_t>( h % static_cast<uint32_t>( numAreas ) );
	}

	const uint8_t *ClusterPVS( int32_t cluster ) const
	{
		if ( pvsMatrix.empty() ) return nullptr;
		if ( cluster < 0 || cluster >= numClusters ) {
			return pvsMatrix.data();
		}
		return pvsMatrix.data() + static_cast<size_t>( cluster ) * static_cast<size_t>( clusterBytes );
	}

	bool AreasConnected( int32_t a1, int32_t a2, std::string &err ) const
	{
		if ( noAreas ) return true;
		if ( a1 < 0 || a2 < 0 ) return false;
		if ( a1 >= numAreas || a2 >= numAreas ) {
			err = "area >= cm.numAreas";
			return false;
		}
		return areaFloodNums[static_cast<size_t>( a1 )] == areaFloodNums[static_cast<size_t>( a2 )];
	}

	int32_t WriteAreaBits( uint8_t *buf, int32_t area ) const
	{
		const int32_t bytes = ( numAreas + 7 ) >> 3;
		if ( noAreas || area == -1 ) {
			std::memset( buf, 0xFF, static_cast<size_t>( bytes ) );
		} else if ( area >= 0 && area < numAreas ) {
			const int32_t flood = areaFloodNums[static_cast<size_t>( area )];
			for ( int32_t i = 0; i < numAreas; ++i ) {
				if ( areaFloodNums[static_cast<size_t>( i )] == flood ) {
					buf[static_cast<size_t>( i ) >> 3u] |= static_cast<uint8_t>( 1u << ( static_cast<unsigned>( i ) & 7u ) );
				}
			}
		}
		return bytes;
	}

	uint64_t ChecksumLiveEntitiesAndCounters() const
	{
		uint64_t h = 0xCBF29CE484222325ull;
		auto mix = [&]( uint64_t v ) {
			h ^= v;
			h *= 0x100000001B3ull;
		};
		mix( static_cast<uint64_t>( snapshotCounter ) );
		for ( const auto &e : entities ) {
			mix( static_cast<uint64_t>( e.number ) );
			mix( static_cast<uint64_t>( e.svFlags ) );
			mix( static_cast<uint64_t>( e.singleClient ) );
			mix( static_cast<uint64_t>( e.areanum ) );
			mix( static_cast<uint64_t>( e.areanum2 ) );
			mix( static_cast<uint64_t>( e.numClusters ) );
			mix( static_cast<uint64_t>( e.lastCluster ) );
			mix( static_cast<uint64_t>( e.snapshotCounter ) );
		}
		return h;
	}

	/* Deterministic game query / callback behaviors */
	bool QLSuppressesThaw( int32_t viewer, int32_t entNum, std::vector<CallbackRecord> &log ) const
	{
		const bool suppress = ( ( entNum * 7 + viewer * 3 ) % 29 ) == 0;
		log.push_back( { viewer, CallbackKind::QL_SuppressThaw, entNum, suppress ? 1 : 0 } );
		return suppress;
	}

	bool QLCanClientSeeClient( int32_t viewer, int32_t target, std::vector<CallbackRecord> &log ) const
	{
		/* Teammates (same parity) always visible through walls */
		const bool see = ( ( viewer & 1 ) == ( target & 1 ) ) && ( ( target % 5 ) == 0 );
		log.push_back( { viewer, CallbackKind::QL_CanSeeClient, target, see ? 1 : 0 } );
		return see;
	}

	bool QLIsObjective( int32_t viewer, int32_t entNum, std::vector<CallbackRecord> &log ) const
	{
		const bool obj = ( entNum % 47 ) == 11;
		log.push_back( { viewer, CallbackKind::QL_IsObjective, entNum, obj ? 1 : 0 } );
		return obj;
	}

	bool WolfETCallback( int32_t entNum, int32_t clientNum, std::vector<CallbackRecord> &log )
	{
		if ( entNum < 0 || entNum >= static_cast<int32_t>( entities.size() ) ) return false;
		if ( !entities[static_cast<size_t>( entNum )].wolfetSnapshotCallback ) return true;
		const bool allow = ( ( entNum + clientNum ) & 1 ) == 0;
		log.push_back( { clientNum, CallbackKind::WolfET_SnapshotCallback, entNum, allow ? 1 : 0 } );
		if ( callbacksMayMutate ) {
			/* Deliberately mutate a later entity's svFlags and area flood to
			 * prove exclusion preserves exact serial behavior! */
			mutatingCallbackTriggered = true;
			const size_t victim = static_cast<size_t>( ( entNum + 3 ) % entities.size() );
			entities[victim].svFlags ^= SV_VIS_SVF_BROADCAST;
		}
		return allow;
	}

	bool JediBroadcastQuery( int32_t entNum, int32_t viewer, bool &forced, std::vector<CallbackRecord> &log ) const
	{
		if ( entNum < 0 || entNum >= static_cast<int32_t>( entities.size() ) || viewer < 0 || viewer >= 32 ) {
			log.push_back( { viewer, CallbackKind::Jedi_Broadcast, entNum, -1 } );
			forced = false;
			return false;
		}
		const ReplayEntity &e = entities[static_cast<size_t>( entNum )];
		if ( profile == AllProfileId::JKA_MP && ( e.eFlags & 0x80u ) != 0u ) {
			log.push_back( { viewer, CallbackKind::Jedi_Broadcast, entNum, -1 } );
			forced = false;
			return false;
		}
		const uint32_t uViewer = static_cast<uint32_t>( viewer );
		const bool named = ( e.jediBroadcastClients[uViewer >> 5u] & ( 1u << ( uViewer & 31u ) ) ) != 0u;
		forced = ( entNum == viewer ) || named
			|| ( ( e.svFlags & SV_VIS_SVF_BROADCAST ) != 0u )
			|| ( profile == AllProfileId::JKA_MP && e.isPortalEnt );
		log.push_back( { viewer, CallbackKind::Jedi_Broadcast, entNum, forced ? 2 : 1 } );
		return true;
	}
};

struct ReplaySnapshotNumbers {
	std::vector<int32_t> indices;
	bool unordered = false;
	int32_t clientNum = 0;
	bool wolfetSelfPortalAdded = false;
	int32_t limit = kMaxSnapshotEntitiesStandard;
};

static void SerializeClientPacket(
	const OfflineReplayWorld &world,
	const ReplayClient &cl,
	const ClientSnapshotResult &snap,
	const std::vector<int32_t> &commonEnts,
	std::vector<uint8_t> &outBytes )
{
	PacketWriter pw;
	pw.PutI32( cl.outgoingSequence );
	pw.PutI32( cl.lastClientCommand );
	if ( !cl.reliableCommand.empty() ) {
		pw.PutU8( 4u ); /* svc_serverCommand */
		pw.PutI32( cl.outgoingSequence );
		pw.PutString( cl.reliableCommand );
	}
	pw.PutU8( 7u ); /* svc_snapshot */
	pw.PutI32( world.serverTime );
	const int32_t deltaDist = ( cl.state == 4 && cl.outgoingSequence > cl.deltaMessage
		&& ( cl.outgoingSequence - cl.deltaMessage ) < 29 )
		? ( cl.outgoingSequence - cl.deltaMessage ) : 0;
	pw.PutU8( static_cast<uint8_t>( deltaDist ) );
	uint8_t snapFlags = static_cast<uint8_t>( world.snapFlagServerBit );
	if ( cl.rateChoked ) snapFlags |= 1u;
	if ( cl.state != 4 ) snapFlags |= 2u;
	pw.PutU8( snapFlags );
	pw.PutU8( static_cast<uint8_t>( snap.areaBytes ) );
	for ( int32_t b = 0; b < snap.areaBytes && b < static_cast<int32_t>( SV_VIS_MAX_AREA_BYTES ); ++b ) {
		pw.PutU8( snap.areaBits[static_cast<size_t>( b )] );
	}
	/* Player state fields */
	pw.PutI32( cl.psClientNum );
	pw.PutI32( static_cast<int32_t>( cl.psEFlags ) );
	pw.PutFloat( cl.origin[0] );
	pw.PutFloat( cl.origin[1] );
	pw.PutFloat( cl.origin[2] );
	/* Packet entities in exact snapshot order */
	for ( int32_t entNum : snap.entityNumbers ) {
		(void)commonEnts;
		const ReplayEntity &e = world.entities[static_cast<size_t>( entNum )];
		pw.PutI32( e.number );
		pw.PutFloat( e.origin[0] );
		pw.PutFloat( e.origin[1] );
		pw.PutFloat( e.origin[2] );
		pw.PutI32( e.modelindex );
		pw.PutI32( e.event );
		pw.PutI32( static_cast<int32_t>( e.eFlags ) );
	}
	pw.PutI32( kMaxEntities - 1 ); /* end of packetentities */
	outBytes = std::move( pw.bytes );
}

static bool ReplayAddEntity(
	OfflineReplayWorld &world,
	const std::vector<int32_t> &commonEnts,
	int32_t commonIndex,
	ReplaySnapshotNumbers &nums,
	std::vector<CallbackRecord> &callbacks )
{
	const int32_t entNum = commonEnts[static_cast<size_t>( commonIndex )];
	ReplayEntity &ent = world.entities[static_cast<size_t>( entNum )];
	const bool isWolfET = ( world.profile == AllProfileId::WolfET );
	if ( isWolfET && ent.snapshotCounter == world.snapshotCounter ) {
		return false;
	}
	ent.snapshotCounter = world.snapshotCounter;
	if ( static_cast<int32_t>( nums.indices.size() ) >= nums.limit ) {
		return false;
	}
	if ( isWolfET ) {
		if ( !world.WolfETCallback( entNum, nums.clientNum, callbacks ) ) {
			return false;
		}
	}
	nums.indices.push_back( commonIndex );
	return true;
}

static bool ReplayAddWolfETVisTargets(
	OfflineReplayWorld &world,
	const std::vector<int32_t> &commonEnts,
	const ReplayEntity &dummy,
	ReplaySnapshotNumbers &nums,
	std::vector<CallbackRecord> &callbacks )
{
	if ( world.profile != AllProfileId::WolfET ) return false;
	const bool single = ( dummy.svFlags & SV_VIS_SVF_RTCW_VISDUMMY ) != 0u;
	if ( !single && ( dummy.svFlags & SV_VIS_SVF_RTCW_VISDUMMY_MULT ) == 0u ) return false;
	for ( int32_t idx = 0; idx < static_cast<int32_t>( commonEnts.size() ); ++idx ) {
		const ReplayEntity &target = world.entities[static_cast<size_t>( commonEnts[static_cast<size_t>( idx )] )];
		if ( single ? target.number != dummy.otherEntityNum
			: ( target.number == dummy.number || target.otherEntityNum != dummy.number ) ) {
			continue;
		}
		if ( !target.linked || ( !single && ( target.svFlags & SV_VIS_SVF_NOCLIENT ) != 0u ) ) {
			continue;
		}
		ReplayAddEntity( world, commonEnts, idx, nums, callbacks );
		nums.unordered = true;
		if ( single ) break;
	}
	return true;
}

static void ReplaySerialWalkFromPoint(
	OfflineReplayWorld &world,
	const std::vector<int32_t> &commonEnts,
	const float origin[3],
	int32_t viewArea,
	int32_t viewCluster,
	const ReplayClient &cl,
	ClientSnapshotResult &res,
	ReplaySnapshotNumbers &nums,
	bool portal,
	std::vector<CallbackRecord> &callbacks )
{
	const bool isQ3OrQL = ( world.profile == AllProfileId::Q3 || world.profile == AllProfileId::QL );
	const bool isWolfET = ( world.profile == AllProfileId::WolfET );
	const bool isRTCW = ( world.profile == AllProfileId::RTCW_MP || world.profile == AllProfileId::RTCW_SP );
	const bool isJediMP = ( world.profile == AllProfileId::JKA_MP || world.profile == AllProfileId::JK2_MP );
	const bool isJediSP = ( world.profile == AllProfileId::JKA_SP || world.profile == AllProfileId::JK2_SP );
	const bool secondView = portal && isQ3OrQL;

	res.areaBytes = world.WriteAreaBits( res.areaBits.data(), viewArea );
	const uint8_t *const pvs = world.ClusterPVS( viewCluster );
	const int32_t singleClientNum = ( world.profile == AllProfileId::QL && world.qlQueryExports
		&& ( cl.psEFlags & kQLSpectatorFlag ) != 0u ) ? cl.slot : cl.psClientNum;

	if ( isWolfET && !nums.wolfetSelfPortalAdded ) {
		nums.wolfetSelfPortalAdded = true;
		const ReplayEntity &viewerEnt = world.entities[static_cast<size_t>( cl.psClientNum )];
		if ( ( viewerEnt.svFlags & kWolfETSelfPortalFlag ) != 0u ) {
			nums.unordered = true;
			float v[3] = { viewerEnt.origin2[0], viewerEnt.origin2[1], viewerEnt.origin2[2] };
			ReplaySerialWalkFromPoint( world, commonEnts, v,
				world.PointArea( v ), world.PointCluster( v ),
				cl, res, nums, portal, callbacks );
			if ( !res.errorMessage.empty() ) return;
		}
	}

	bool rtcwCamera = false;
	if ( isRTCW && !portal ) {
		const ReplayEntity &viewerEnt = world.entities[static_cast<size_t>( cl.psClientNum )];
		rtcwCamera = ( viewerEnt.eFlags & kRTCWViewingCameraFlag ) != 0u;
	}

	for ( int32_t e = 0; e < static_cast<int32_t>( commonEnts.size() ); ++e ) {
		const int32_t entNum = commonEnts[static_cast<size_t>( e )];
		ReplayEntity &ent = world.entities[static_cast<size_t>( entNum )];

		if ( ( ent.svFlags & SV_VIS_SVF_NOCLIENT ) != 0u ) continue;
		if ( !isJediSP ) {
			if ( ( ent.svFlags & SV_VIS_SVF_SINGLECLIENT ) != 0u && ent.singleClient != singleClientNum ) continue;
			if ( ( ent.svFlags & SV_VIS_SVF_NOTSINGLECLIENT ) != 0u && ent.singleClient == cl.psClientNum ) continue;
			if ( !isJediMP && ( ent.svFlags & SV_VIS_SVF_CLIENTMASK ) != 0u ) {
				if ( cl.psClientNum >= 32 || cl.psClientNum < 0 ) {
					res.errorMessage = "SVF_CLIENTMASK: clientNum >= 32";
					res.errorEntityIndex = e;
					return;
				}
				if ( ( ~static_cast<uint32_t>( ent.singleClient ) & ( 1u << static_cast<uint32_t>( cl.psClientNum ) ) ) != 0u ) {
					continue;
				}
			}
		}

		bool jediBroadcast = false;
		if ( isJediMP ) {
			if ( !world.JediBroadcastQuery( entNum, cl.psClientNum, jediBroadcast, callbacks ) ) {
				continue;
			}
		}

		if ( ent.snapshotCounter == world.snapshotCounter ) continue;

		if ( rtcwCamera ) {
			if ( ( ent.svFlags & SV_VIS_SVF_PORTAL ) != 0u ) {
				ReplayAddEntity( world, commonEnts, e, nums, callbacks );
				nums.unordered = true;
				float v[3] = { ent.origin2[0], ent.origin2[1], ent.origin2[2] };
				ReplaySerialWalkFromPoint( world, commonEnts, v,
					world.PointArea( v ), world.PointCluster( v ),
					cl, res, nums, true, callbacks );
				if ( !res.errorMessage.empty() ) return;
			}
			continue;
		}

		if ( ( ( ent.svFlags & SV_VIS_SVF_BROADCAST ) != 0u ) || jediBroadcast ) {
			ReplayAddEntity( world, commonEnts, e, nums, callbacks );
			continue;
		}

		if ( isJediSP && entNum == 0 ) {
			ReplayAddEntity( world, commonEnts, e, nums, callbacks );
			continue;
		}

		if ( world.profile == AllProfileId::QL && world.qlQueryExports ) {
			if ( world.QLSuppressesThaw( cl.slot, entNum, callbacks ) ) {
				continue;
			}
			const bool forced = ( entNum >= 0 && entNum < kMaxClients )
				? world.QLCanClientSeeClient( cl.slot, entNum, callbacks )
				: world.QLIsObjective( cl.slot, entNum, callbacks );
			if ( forced ) {
				ReplayAddEntity( world, commonEnts, e, nums, callbacks );
				continue;
			}
		}

		if ( isWolfET && ( ent.svFlags & SV_VIS_SVF_WOLFET_ORIGIN_ONLY ) != 0u ) {
			const int32_t c = ent.wolfetOriginCluster;
			if ( pvs && c >= 0 && c < world.numClusters
				&& ( pvs[static_cast<size_t>( c ) >> 3u] & ( 1u << ( static_cast<unsigned>( c ) & 7u ) ) ) ) {
				ReplayAddEntity( world, commonEnts, e, nums, callbacks );
			}
			continue;
		}

		std::string areaErr;
		bool areaVis = world.AreasConnected( viewArea, ent.areanum, areaErr );
		if ( !areaErr.empty() ) {
			res.errorMessage = areaErr;
			res.errorEntityIndex = e;
			return;
		}
		if ( !areaVis ) {
			areaVis = world.AreasConnected( viewArea, ent.areanum2, areaErr );
			if ( !areaErr.empty() ) {
				res.errorMessage = areaErr;
				res.errorEntityIndex = e;
				return;
			}
		}
		if ( !areaVis ) continue;

		if ( ent.numClusters == 0 ) continue;
		int32_t i = 0;
		int32_t l = 0;
		for ( i = 0; i < ent.numClusters; ++i ) {
			l = ent.clusternums[i];
			if ( pvs && l >= 0 && l < world.numClusters
				&& ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( static_cast<unsigned>( l ) & 7u ) ) ) ) {
				break;
			}
		}
		if ( i == ent.numClusters ) {
			if ( ent.lastCluster != 0 ) {
				for ( ; l <= ent.lastCluster; ++l ) {
					if ( pvs && l >= 0 && l < world.numClusters
						&& ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( static_cast<unsigned>( l ) & 7u ) ) ) ) {
						break;
					}
				}
				if ( l == ent.lastCluster ) continue;
			} else {
				continue;
			}
		}

		if ( ReplayAddWolfETVisTargets( world, commonEnts, ent, nums, callbacks ) ) continue;

		ReplayAddEntity( world, commonEnts, e, nums, callbacks );

		if ( ( ent.svFlags & SV_VIS_SVF_PORTAL ) != 0u && !secondView ) {
			if ( ent.generic1 != 0 ) {
				const float dx = ent.origin[0] - origin[0];
				const float dy = ent.origin[1] - origin[1];
				const float dz = ent.origin[2] - origin[2];
				const float g1 = static_cast<float>( ent.generic1 );
				if ( dx * dx + dy * dy + dz * dz > g1 * g1 ) {
					continue;
				}
			}
			nums.unordered = true;
			float v[3] = { ent.origin2[0], ent.origin2[1], ent.origin2[2] };
			ReplaySerialWalkFromPoint( world, commonEnts, v,
				world.PointArea( v ), world.PointCluster( v ),
				cl, res, nums, portal || isJediSP, callbacks );
			if ( !res.errorMessage.empty() ) return;
		}
	}

	const ReplayEntity &viewerEnt = world.entities[static_cast<size_t>( cl.psClientNum )];
	if ( isQ3OrQL && ( viewerEnt.svFlags & kSelfPortal2Flag ) != 0u && !portal ) {
		float v[3] = { viewerEnt.origin2[0], viewerEnt.origin2[1], viewerEnt.origin2[2] };
		ReplaySerialWalkFromPoint( world, commonEnts, v,
			world.PointArea( v ), world.PointCluster( v ),
			cl, res, nums, true, callbacks );
		nums.unordered = true;
	}
}

static bool ClientIsDue( const ReplayClient &cl, int32_t svsTime )
{
	if ( cl.state == 0 || cl.state == 2 ) return false; /* CS_FREE or CS_CONNECTED */
	if ( svsTime - cl.lastSnapshotTime < cl.snapshotMsec ) return false;
	if ( cl.unsentFragments ) return false;
	if ( cl.rateChoked ) return false;
	return true;
}

static std::vector<int32_t> BuildCommonEntityList( const OfflineReplayWorld &world )
{
	std::vector<int32_t> common;
	common.reserve( world.entities.size() );
	const bool isWolfET = ( world.profile == AllProfileId::WolfET );
	for ( const auto &e : world.entities ) {
		if ( !e.linked ) continue;
		if ( ( e.svFlags & SV_VIS_SVF_NOCLIENT ) != 0u && !isWolfET ) continue;
		common.push_back( e.number );
	}
	return common;
}

static void FinalizeClientSnapshot(
	const OfflineReplayWorld &world,
	const ReplayClient &cl,
	const std::vector<int32_t> &commonEnts,
	ReplaySnapshotNumbers &nums,
	ClientSnapshotResult &res )
{
	if ( nums.unordered ) {
		/* Exact insertion sort matching sv_snapshot.cpp */
		for ( size_t i = 1; i < nums.indices.size(); ++i ) {
			size_t d = i;
			while ( d > 0 && nums.indices[d] < nums.indices[d - 1] ) {
				std::swap( nums.indices[d], nums.indices[d - 1] );
				--d;
			}
		}
	}
	for ( size_t i = 0; i < SV_VIS_MAX_AREA_BYTES; ++i ) {
		res.areaBits[i] ^= 0xFFu;
	}
	res.entityNumbers.clear();
	res.entityNumbers.reserve( nums.indices.size() );
	for ( int32_t idx : nums.indices ) {
		res.entityNumbers.push_back( commonEnts[static_cast<size_t>( idx )] );
	}
	if ( !cl.isBot ) {
		SerializeClientPacket( world, cl, res, commonEnts, res.packetBytes );
	}
}

static TickReplayResult RunTickSerial( OfflineReplayWorld world )
{
	TickReplayResult out;
	out.clients.resize( world.clients.size() );
	std::vector<int32_t> commonEnts;
	bool commonBuilt = false;

	for ( size_t ci = 0; ci < world.clients.size(); ++ci ) {
		const ReplayClient &cl = world.clients[ci];
		ClientSnapshotResult &res = out.clients[ci];
		res.clientSlot = cl.slot;
		if ( !ClientIsDue( cl, world.svsTime ) ) continue;
		res.sent = true;
		if ( cl.state == 1 || !cl.hasGentity ) {
			if ( !cl.isBot ) SerializeClientPacket( world, cl, res, commonEnts, res.packetBytes );
			continue;
		}
		if ( !commonBuilt ) {
			commonEnts = BuildCommonEntityList( world );
			for ( auto &e : world.entities ) e.snapshotCounter = -1;
			world.snapshotCounter = -1;
			commonBuilt = true;
		}
		world.snapshotCounter++;
		const bool isSPIncludeSelf = ( world.profile == AllProfileId::STVEF_SP
			|| world.profile == AllProfileId::JKA_SP || world.profile == AllProfileId::JK2_SP );
		if ( !isSPIncludeSelf ) {
			world.entities[static_cast<size_t>( cl.psClientNum )].snapshotCounter = world.snapshotCounter;
		}

		ReplaySnapshotNumbers nums;
		nums.clientNum = cl.psClientNum;
		nums.limit = ( world.profile == AllProfileId::WolfET
			|| world.profile == AllProfileId::JKA_SP || world.profile == AllProfileId::JK2_SP )
			? kMaxSnapshotEntitiesWolfET : kMaxSnapshotEntitiesStandard;

		ReplaySerialWalkFromPoint( world, commonEnts, cl.origin, cl.viewArea, cl.viewCluster,
			cl, res, nums, false, out.callbacks );
		if ( res.errorMessage.empty() ) {
			FinalizeClientSnapshot( world, cl, commonEnts, nums, res );
		}
	}
	return out;
}

static TickReplayResult RunTickBatched(
	OfflineReplayWorld world,
	const svVisBatchOptions_t &opts,
	bool verifyLiveImmutability = true )
{
	TickReplayResult out;
	out.clients.resize( world.clients.size() );
	std::vector<int32_t> commonEnts;
	bool commonBuilt = false;

	svVisProfileMode_t profileMode = SV_VIS_PROFILE_STANDARD;
	const bool eligibleProfile = ProfileIsBatchEligible( world.profile, &profileMode );

	std::array<int8_t, SV_VIS_MAX_CLIENTS> slotMap;
	slotMap.fill( -1 );
	std::vector<svVisClientInput_t> batchClients;
	std::vector<svVisEntityInput_t> batchEntities;
	std::vector<svVisClientOutput_t> batchOutputs;
	bool batchActive = false;
	const uint32_t minClients = opts.minParallelClients > 0u
		? opts.minParallelClients : SV_VIS_DEFAULT_MIN_CLIENTS;

	if ( eligibleProfile ) {
		std::vector<size_t> dueIndices;
		for ( size_t ci = 0; ci < world.clients.size() && dueIndices.size() < SV_VIS_MAX_CLIENTS; ++ci ) {
			const ReplayClient &cl = world.clients[ci];
			if ( !ClientIsDue( cl, world.svsTime ) ) continue;
			if ( cl.state == 1 || !cl.hasGentity ) continue;
			if ( profileMode == SV_VIS_PROFILE_RTCW_MP ) {
				const ReplayEntity &ve = world.entities[static_cast<size_t>( cl.psClientNum )];
				if ( ( ve.eFlags & kRTCWViewingCameraFlag ) != 0u ) continue;
			}
			dueIndices.push_back( ci );
		}
		if ( dueIndices.size() >= minClients ) {
			commonEnts = BuildCommonEntityList( world );
			for ( auto &e : world.entities ) e.snapshotCounter = -1;
			world.snapshotCounter = -1;
			commonBuilt = true;

			batchClients.resize( dueIndices.size() );
			for ( size_t bi = 0; bi < dueIndices.size(); ++bi ) {
				const ReplayClient &cl = world.clients[dueIndices[bi]];
				svVisClientInput_t &dst = batchClients[bi];
				dst.viewerClientNum = cl.slot;
				dst.psClientNum = cl.psClientNum;
				dst.singleClientNum = ( world.profile == AllProfileId::QL && world.qlQueryExports
					&& ( cl.psEFlags & kQLSpectatorFlag ) != 0u ) ? cl.slot : cl.psClientNum;
				dst.clientArea = cl.viewArea;
				dst.clientCluster = cl.viewCluster;
				std::memset( dst.areaBits, 0, sizeof( dst.areaBits ) );
				dst.areaBytes = world.WriteAreaBits( dst.areaBits, cl.viewArea );
				dst.pvs = world.ClusterPVS( cl.viewCluster );
				slotMap[static_cast<size_t>( cl.slot )] = static_cast<int8_t>( bi );
			}

			batchEntities.resize( commonEnts.size() );
			for ( size_t ei = 0; ei < commonEnts.size(); ++ei ) {
				const ReplayEntity &src = world.entities[static_cast<size_t>( commonEnts[ei] )];
				svVisEntityInput_t &dst = batchEntities[ei];
				std::memset( &dst, 0, sizeof( dst ) );
				dst.entityNum = src.number;
				dst.svFlags = src.svFlags;
				dst.singleClient = src.singleClient;
				dst.areanum = src.areanum;
				dst.areanum2 = src.areanum2;
				dst.numClusters = src.numClusters;
				dst.lastCluster = src.lastCluster;
				dst.wolfetOriginCluster = src.wolfetOriginCluster;
				const int32_t cc = std::min<int32_t>(
					std::max<int32_t>( 0, src.numClusters ),
					static_cast<int32_t>( SV_VIS_MAX_ENT_CLUSTERS ) );
				for ( int32_t c = 0; c < cc; ++c ) {
					dst.clusternums[c] = src.clusternums[c];
				}
				dst.jediBroadcastClients[0] = src.jediBroadcastClients[0];
				dst.jediBroadcastClients[1] = src.jediBroadcastClients[1];
				dst.jediFlags = static_cast<uint8_t>(
					( src.isPortalEnt ? SV_VIS_JEDI_FLAG_PORTAL_ENT : 0u )
					| ( ( src.eFlags & 0x80u ) ? SV_VIS_JEDI_FLAG_PERMANENT : 0u ) );
			}

			svVisBatchInput_t bin{};
			bin.profileMode = profileMode;
			bin.flags = SV_VIS_BATCH_NONE;
			if ( world.noAreas ) bin.flags |= SV_VIS_BATCH_NO_AREAS;
			if ( world.profile == AllProfileId::QL && world.qlQueryExports ) {
				bin.flags |= SV_VIS_BATCH_HAS_QL_GAME_QUERIES;
			}
			if ( world.jediInlineData && ( profileMode == SV_VIS_PROFILE_JKA_MP || profileMode == SV_VIS_PROFILE_JK2_MP ) ) {
				bin.flags |= SV_VIS_BATCH_HAS_JEDI_INLINE_DATA;
			}
			if ( world.callbacksMayMutate ) {
				bin.flags |= SV_VIS_BATCH_CALLBACKS_MAY_MUTATE;
			}
			bin.clientCount = static_cast<uint32_t>( batchClients.size() );
			bin.entityCount = static_cast<uint32_t>( batchEntities.size() );
			bin.numAreas = world.numAreas;
			bin.numClusters = world.numClusters;
			bin.pvsClusterBytes = static_cast<size_t>( world.clusterBytes );
			bin.clients = batchClients.data();
			bin.entities = batchEntities.data();

			batchOutputs.resize( batchClients.size() );
			const uint64_t preHash = verifyLiveImmutability ? world.ChecksumLiveEntitiesAndCounters() : 0u;
			svVisBatchStats_t stats{};
			out.batchStatus = SV_VisBatchExecute(
				&bin, batchOutputs.data(), static_cast<uint32_t>( batchOutputs.size() ), &opts, &stats );
			if ( verifyLiveImmutability ) {
				const uint64_t postHash = world.ChecksumLiveEntitiesAndCounters();
				TEST_CHECK( preHash == postHash );
			}
			if ( out.batchStatus == SV_VIS_STATUS_OK ) {
				batchActive = true;
				out.usedBatch = true;
			}
		}
	}

	const bool isQ3OrQL = ( world.profile == AllProfileId::Q3 || world.profile == AllProfileId::QL );
	const bool isWolfET = ( world.profile == AllProfileId::WolfET );
	const bool isJediMP = ( world.profile == AllProfileId::JKA_MP || world.profile == AllProfileId::JK2_MP );
	const bool needsOwnerJedi = isJediMP; /* Always log callback on owner when comparing exact callback order */
	const bool hasQLQueries = ( world.profile == AllProfileId::QL && world.qlQueryExports );

	for ( size_t ci = 0; ci < world.clients.size(); ++ci ) {
		const ReplayClient &cl = world.clients[ci];
		ClientSnapshotResult &res = out.clients[ci];
		res.clientSlot = cl.slot;
		if ( !ClientIsDue( cl, world.svsTime ) ) continue;
		res.sent = true;
		if ( cl.state == 1 || !cl.hasGentity ) {
			if ( !cl.isBot ) SerializeClientPacket( world, cl, res, commonEnts, res.packetBytes );
			continue;
		}
		if ( !commonBuilt ) {
			commonEnts = BuildCommonEntityList( world );
			for ( auto &e : world.entities ) e.snapshotCounter = -1;
			world.snapshotCounter = -1;
			commonBuilt = true;
		}
		world.snapshotCounter++;
		const bool isSPIncludeSelf = ( world.profile == AllProfileId::STVEF_SP
			|| world.profile == AllProfileId::JKA_SP || world.profile == AllProfileId::JK2_SP );
		if ( !isSPIncludeSelf ) {
			world.entities[static_cast<size_t>( cl.psClientNum )].snapshotCounter = world.snapshotCounter;
		}

		ReplaySnapshotNumbers nums;
		nums.clientNum = cl.psClientNum;
		nums.limit = ( world.profile == AllProfileId::WolfET
			|| world.profile == AllProfileId::JKA_SP || world.profile == AllProfileId::JK2_SP )
			? kMaxSnapshotEntitiesWolfET : kMaxSnapshotEntitiesStandard;

		const int8_t bIdx = ( batchActive && cl.slot >= 0 && cl.slot < kMaxClients )
			? slotMap[static_cast<size_t>( cl.slot )] : static_cast<int8_t>( -1 );
		if ( bIdx < 0 ) {
			ReplaySerialWalkFromPoint( world, commonEnts, cl.origin, cl.viewArea, cl.viewCluster,
				cl, res, nums, false, out.callbacks );
		} else {
			const svVisClientInput_t &clIn = batchClients[static_cast<size_t>( bIdx )];
			const svVisClientOutput_t &clOut = batchOutputs[static_cast<size_t>( bIdx )];
			res.areaBytes = clIn.areaBytes;
			for ( int32_t b = 0; b < clIn.areaBytes && b < static_cast<int32_t>( SV_VIS_MAX_AREA_BYTES ); ++b ) {
				res.areaBits[static_cast<size_t>( b )] |= clIn.areaBits[static_cast<size_t>( b )];
			}

			if ( isWolfET && !nums.wolfetSelfPortalAdded ) {
				nums.wolfetSelfPortalAdded = true;
				const ReplayEntity &viewerEnt = world.entities[static_cast<size_t>( cl.psClientNum )];
				if ( ( viewerEnt.svFlags & kWolfETSelfPortalFlag ) != 0u ) {
					nums.unordered = true;
					float v[3] = { viewerEnt.origin2[0], viewerEnt.origin2[1], viewerEnt.origin2[2] };
					ReplaySerialWalkFromPoint( world, commonEnts, v,
						world.PointArea( v ), world.PointCluster( v ),
						cl, res, nums, false, out.callbacks );
				}
			}

			const uint32_t numWords = ( static_cast<uint32_t>( commonEnts.size() ) + 63u ) / 64u;
			const bool useOwnerPredicate = hasQLQueries || ( needsOwnerJedi && !world.jediInlineData );
			for ( uint32_t w = 0u; w < numWords && res.errorMessage.empty(); ++w ) {
				uint64_t walkBits = useOwnerPredicate ? clOut.flagsPassMask[w] : clOut.candidateMask[w];
				const uint64_t bcastWord = clOut.broadcastMask[w];
				const uint64_t pvsWord = clOut.pvsVisibleMask[w];
				const uint64_t cmErrWord = clOut.clientMaskErrorMask[w];
				const uint64_t areaErrWord = clOut.areaErrorMask[w];

				while ( walkBits != 0u ) {
					const uint32_t bitIdx = SV_VisBatchCtz64( walkBits );
					const uint64_t bit = static_cast<uint64_t>( 1u ) << bitIdx;
					walkBits &= walkBits - 1u;

					const int32_t e = static_cast<int32_t>( w * 64u + bitIdx );
					const int32_t entNum = commonEnts[static_cast<size_t>( e )];
					ReplayEntity &ent = world.entities[static_cast<size_t>( entNum )];

					if ( ( cmErrWord & bit ) != 0u ) {
						res.errorMessage = "SVF_CLIENTMASK: clientNum >= 32";
						res.errorEntityIndex = e;
						break;
					}

					bool jediBroadcast = false;
					if ( needsOwnerJedi && !world.jediInlineData ) {
						if ( !world.JediBroadcastQuery( entNum, cl.psClientNum, jediBroadcast, out.callbacks ) ) {
							continue;
						}
					}

					if ( ent.snapshotCounter == world.snapshotCounter ) continue;

					if ( ( ( bcastWord & bit ) != 0u ) || jediBroadcast ) {
						ReplayAddEntity( world, commonEnts, e, nums, out.callbacks );
						continue;
					}

					if ( hasQLQueries ) {
						if ( world.QLSuppressesThaw( cl.slot, entNum, out.callbacks ) ) continue;
						const bool forced = ( entNum >= 0 && entNum < kMaxClients )
							? world.QLCanClientSeeClient( cl.slot, entNum, out.callbacks )
							: world.QLIsObjective( cl.slot, entNum, out.callbacks );
						if ( forced ) {
							ReplayAddEntity( world, commonEnts, e, nums, out.callbacks );
							continue;
						}
					}

					if ( ( pvsWord & bit ) == 0u ) continue;

					if ( ( areaErrWord & bit ) != 0u ) {
						std::string areaErr;
						bool vis = world.AreasConnected( clIn.clientArea, ent.areanum, areaErr );
						if ( !areaErr.empty() ) {
							res.errorMessage = areaErr;
							res.errorEntityIndex = e;
							break;
						}
						if ( !vis ) {
							vis = world.AreasConnected( clIn.clientArea, ent.areanum2, areaErr );
							if ( !areaErr.empty() ) {
								res.errorMessage = areaErr;
								res.errorEntityIndex = e;
								break;
							}
						}
						if ( !vis ) continue;
					}

					if ( isWolfET && ( ent.svFlags & SV_VIS_SVF_WOLFET_ORIGIN_ONLY ) != 0u ) {
						ReplayAddEntity( world, commonEnts, e, nums, out.callbacks );
						continue;
					}

					if ( isWolfET && ReplayAddWolfETVisTargets( world, commonEnts, ent, nums, out.callbacks ) ) {
						continue;
					}

					ReplayAddEntity( world, commonEnts, e, nums, out.callbacks );

					if ( ( ent.svFlags & SV_VIS_SVF_PORTAL ) != 0u ) {
						if ( ent.generic1 != 0 ) {
							const float dx = ent.origin[0] - cl.origin[0];
							const float dy = ent.origin[1] - cl.origin[1];
							const float dz = ent.origin[2] - cl.origin[2];
							const float g1 = static_cast<float>( ent.generic1 );
							if ( dx * dx + dy * dy + dz * dz > g1 * g1 ) {
								continue;
							}
						}
						nums.unordered = true;
						float v[3] = { ent.origin2[0], ent.origin2[1], ent.origin2[2] };
						ReplaySerialWalkFromPoint( world, commonEnts, v,
							world.PointArea( v ), world.PointCluster( v ),
							cl, res, nums, false, out.callbacks );
						if ( !res.errorMessage.empty() ) break;
					}
				}
			}

			if ( res.errorMessage.empty() ) {
				const ReplayEntity &viewerEnt = world.entities[static_cast<size_t>( cl.psClientNum )];
				if ( isQ3OrQL && ( viewerEnt.svFlags & kSelfPortal2Flag ) != 0u ) {
					float v[3] = { viewerEnt.origin2[0], viewerEnt.origin2[1], viewerEnt.origin2[2] };
					ReplaySerialWalkFromPoint( world, commonEnts, v,
						world.PointArea( v ), world.PointCluster( v ),
						cl, res, nums, true, out.callbacks );
					nums.unordered = true;
				}
			}
		}

		if ( res.errorMessage.empty() ) {
			FinalizeClientSnapshot( world, cl, commonEnts, nums, res );
		}
	}

	return out;
}

/* Build a deterministic realistic multiplayer world fixture */
static OfflineReplayWorld BuildSyntheticWorld(
	AllProfileId profile,
	int numClients,
	int numEntities,
	uint32_t seed,
	bool includePortals,
	bool includeFlagMix )
{
	Rng rng( seed );
	OfflineReplayWorld w;
	w.profile = profile;
	w.qlQueryExports = ( profile == AllProfileId::QL );
	w.jediInlineData = false; /* Exercise owner Jedi callback parity by default */
	w.numClusters = kDefaultNumClusters;
	w.clusterBytes = kDefaultClusterBytes;
	w.numAreas = kDefaultNumAreas;
	w.pvsMatrix.assign( static_cast<size_t>( w.numClusters * w.clusterBytes ), 0u );

	/* Realistic ~22% cluster visibility with diagonal self-visibility */
	for ( int c = 0; c < w.numClusters; ++c ) {
		uint8_t *row = w.pvsMatrix.data() + static_cast<size_t>( c * w.clusterBytes );
		row[static_cast<size_t>( c ) >> 3u] |= static_cast<uint8_t>( 1u << ( c & 7 ) );
		for ( int other = 0; other < w.numClusters; ++other ) {
			if ( ( rng.Next() % 100u ) < 22u ) {
				row[static_cast<size_t>( other ) >> 3u] |= static_cast<uint8_t>( 1u << ( other & 7 ) );
			}
		}
	}

	/* 6 distinct flood islands across 32 areas */
	w.areaFloodNums.resize( static_cast<size_t>( w.numAreas ) );
	for ( int a = 0; a < w.numAreas; ++a ) {
		w.areaFloodNums[static_cast<size_t>( a )] = 1 + ( a % 6 );
	}

	const int totalEnts = std::max( numEntities, std::max( numClients + 4, 64 ) );
	w.entities.resize( static_cast<size_t>( totalEnts ) );
	for ( int e = 0; e < totalEnts; ++e ) {
		ReplayEntity &ent = w.entities[static_cast<size_t>( e )];
		ent.number = e;
		ent.linked = ( e < numClients ) || ( ( rng.Next() % 100u ) < 92u );
		ent.origin[0] = static_cast<float>( rng.Range( -2048, 2048 ) );
		ent.origin[1] = static_cast<float>( rng.Range( -2048, 2048 ) );
		ent.origin[2] = static_cast<float>( rng.Range( -256, 512 ) );
		ent.origin2[0] = static_cast<float>( rng.Range( -2048, 2048 ) );
		ent.origin2[1] = static_cast<float>( rng.Range( -2048, 2048 ) );
		ent.origin2[2] = static_cast<float>( rng.Range( -256, 512 ) );
		ent.currentOrigin[0] = ent.origin[0];
		ent.currentOrigin[1] = ent.origin[1];
		ent.currentOrigin[2] = ent.origin[2];
		ent.modelindex = static_cast<int32_t>( rng.Next() % 64u );
		ent.event = static_cast<int32_t>( rng.Next() % 16u );
		ent.areanum = rng.Range( 0, w.numAreas - 1 );
		ent.areanum2 = ( ( rng.Next() % 5u ) == 0u ) ? rng.Range( 0, w.numAreas - 1 ) : -1;
		ent.numClusters = rng.Range( 1, 6 );
		if ( ( rng.Next() % 23u ) == 0u ) {
			ent.numClusters = static_cast<int32_t>( SV_VIS_MAX_ENT_CLUSTERS );
			ent.lastCluster = rng.Range( 8, w.numClusters - 1 );
		} else if ( ( rng.Next() % 31u ) == 0u ) {
			ent.numClusters = 0;
		}
		for ( int c = 0; c < ent.numClusters; ++c ) {
			ent.clusternums[c] = rng.Range( 0, w.numClusters - 1 );
		}
		ent.wolfetOriginCluster = rng.Range( -2, w.numClusters - 1 );
		ent.jediBroadcastClients[0] = rng.Next() & 0x000000FFu;
		ent.jediBroadcastClients[1] = 0u;
		ent.isPortalEnt = ( ( rng.Next() % 41u ) == 0u );

		if ( includeFlagMix && e >= numClients ) {
			const uint32_t roll = rng.Next() % 100u;
			if ( roll < 5u ) {
				ent.svFlags |= SV_VIS_SVF_NOCLIENT;
			} else if ( roll < 10u ) {
				ent.svFlags |= SV_VIS_SVF_BROADCAST;
			} else if ( roll < 14u && numClients > 0 ) {
				ent.svFlags |= SV_VIS_SVF_SINGLECLIENT;
				ent.singleClient = rng.Range( 0, numClients - 1 );
			} else if ( roll < 18u && numClients > 0 ) {
				ent.svFlags |= SV_VIS_SVF_NOTSINGLECLIENT;
				ent.singleClient = rng.Range( 0, numClients - 1 );
			} else if ( roll < 22u && numClients <= 32
				&& profile != AllProfileId::JKA_MP && profile != AllProfileId::JK2_MP ) {
				ent.svFlags |= SV_VIS_SVF_CLIENTMASK;
				ent.singleClient = static_cast<int32_t>( rng.Next() );
			}
		}

		if ( includePortals && e >= numClients && ( e % 61 ) == 7 ) {
			ent.svFlags |= SV_VIS_SVF_PORTAL;
			ent.generic1 = ( ( e & 1 ) == 0 ) ? 1500 : 0;
		}

		if ( profile == AllProfileId::WolfET && e >= numClients ) {
			if ( ( e % 19 ) == 3 ) {
				ent.svFlags |= SV_VIS_SVF_WOLFET_ORIGIN_ONLY;
			}
			if ( ( e % 13 ) == 2 ) {
				ent.wolfetSnapshotCallback = true;
			}
		}

		if ( profile == AllProfileId::JKA_MP && e >= numClients && ( e % 29 ) == 5 ) {
			ent.eFlags |= 0x80u; /* EF_PERMANENT */
		}
	}

	w.clients.resize( static_cast<size_t>( numClients ) );
	for ( int c = 0; c < numClients; ++c ) {
		ReplayClient &cl = w.clients[static_cast<size_t>( c )];
		cl.slot = c;
		cl.state = 4; /* CS_ACTIVE */
		cl.hasGentity = true;
		cl.isBot = false;
		cl.lastSnapshotTime = w.svsTime - 50;
		cl.snapshotMsec = 50;
		cl.psClientNum = c;
		if ( profile == AllProfileId::QL && ( c % 7 ) == 3 && numClients > 1 ) {
			/* Spectator following another client */
			cl.psEFlags |= kQLSpectatorFlag;
			cl.psClientNum = ( c + 1 ) % numClients;
		}
		cl.origin[0] = static_cast<float>( rng.Range( -1536, 1536 ) );
		cl.origin[1] = static_cast<float>( rng.Range( -1536, 1536 ) );
		cl.origin[2] = static_cast<float>( rng.Range( -128, 256 ) );
		cl.viewArea = w.PointArea( cl.origin );
		cl.viewCluster = w.PointCluster( cl.origin );
		cl.outgoingSequence = 1000 + c;
		cl.deltaMessage = ( ( c % 9 ) == 0 ) ? ( 1000 + c - 40 ) : ( 1000 + c - 1 );
		cl.lastClientCommand = 10 + c;
		if ( ( c % 4 ) == 0 ) {
			cl.reliableCommand = "print \"tick test\"";
		}
	}

	return w;
}

static void AssertTickParity( const TickReplayResult &serial, const TickReplayResult &batched, const char *label )
{
	if ( serial.callbacks.size() != batched.callbacks.size() ) {
		std::fprintf( stderr, "FAIL [%s]: callback count mismatch serial=%zu batched=%zu\n",
			label, serial.callbacks.size(), batched.callbacks.size() );
		std::exit( 1 );
	}
	for ( size_t i = 0; i < serial.callbacks.size(); ++i ) {
		if ( !( serial.callbacks[i] == batched.callbacks[i] ) ) {
			std::fprintf( stderr, "FAIL [%s]: callback[%zu] mismatch\n", label, i );
			std::exit( 1 );
		}
	}
	TEST_CHECK( serial.clients.size() == batched.clients.size() );
	for ( size_t c = 0; c < serial.clients.size(); ++c ) {
		if ( !( serial.clients[c] == batched.clients[c] ) ) {
			std::fprintf( stderr,
				"FAIL [%s]: client %zu mismatch (ents serial=%zu batched=%zu, bytes serial=%zu batched=%zu, err='%s'/'%s')\n",
				label, c,
				serial.clients[c].entityNumbers.size(), batched.clients[c].entityNumbers.size(),
				serial.clients[c].packetBytes.size(), batched.clients[c].packetBytes.size(),
				serial.clients[c].errorMessage.c_str(), batched.clients[c].errorMessage.c_str() );
			std::exit( 1 );
		}
	}
}

static std::atomic<int> g_threadViolations{ 0 };

static void OnThreadViolation( const char *iface, void * )
{
	g_threadViolations.fetch_add( 1, std::memory_order_relaxed );
	std::fprintf( stderr, "THREAD GUARD VIOLATION: %s\n", iface ? iface : "(null)" );
}

static void InitPoolWithWorkers( int32_t workers )
{
	Jobs_Shutdown();
	jobConfig_t cfg{};
	Jobs_DefaultConfig( &cfg );
	cfg.requestedWorkers = workers;
	cfg.hardMaxWorkers = JOB_HARD_MAX_WORKERS;
	const jobInitResult_t ir = Jobs_Init( &cfg );
	TEST_CHECK( ir == JOB_INIT_OK || ( workers == 0 && ir == JOB_INIT_FALLBACK_INLINE ) );
	Jobs_SetThreadViolationHandler( OnThreadViolation, nullptr );
	Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP | JOB_SCOPE_MASK_CONNECTION );
}

/* =========================================================================
 * Custom mock dispatchers (reversed order, forced failure)
 * ========================================================================= */
struct MockDispatchCtx {
	bool     reverseOrder = false;
	int      failAtChunk = -1;
	uint32_t chunksRun = 0u;
};

static int MockDispatch(
	uint32_t clientCount,
	uint32_t grain,
	svVisBatchRangeCallback_t callback,
	void *context,
	void *dispatchUser )
{
	auto *m = static_cast<MockDispatchCtx *>( dispatchUser );
	TEST_CHECK( m != nullptr );
	m->chunksRun = 0u;
	const uint32_t g = grain > 0u ? grain : 1u;
	const uint32_t chunkCount = ( clientCount + g - 1u ) / g;
	if ( m->failAtChunk == 0 ) return -1;
	for ( uint32_t idx = 0u; idx < chunkCount; ++idx ) {
		const uint32_t chunk = m->reverseOrder ? ( chunkCount - 1u - idx ) : idx;
		const uint32_t begin = chunk * g;
		const uint32_t end = std::min( clientCount, begin + g );
		if ( m->failAtChunk >= 0 && static_cast<int>( idx ) == m->failAtChunk ) {
			return -1;
		}
		if ( callback( begin, end, context ) != 0 ) {
			return -1;
		}
		m->chunksRun++;
	}
	return 0;
}

/* =========================================================================
 * Test Suite
 * ========================================================================= */
static void TestClientScalingAcrossWorkers()
{
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8, 16 };
	const int clientCounts[] = { 0, 1, 3, 4, 8, 16, 32, 64 };
	const int entityCounts[] = { 128, 256, 512, 1024 };

	for ( int32_t workers : workerCounts ) {
		InitPoolWithWorkers( workers );
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;

		for ( int nc : clientCounts ) {
			for ( int ne : entityCounts ) {
				if ( ( nc == 1 || nc == 3 ) && ne != 256 ) continue;
				const uint32_t seed = static_cast<uint32_t>( nc * 997 + ne * 31 + workers * 7 + 13 );
				OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, nc, ne, seed, true, true );
				const TickReplayResult serial = RunTickSerial( w );
				const TickReplayResult batched = RunTickBatched( w, opts );
				AssertTickParity( serial, batched, "Q3_scaling" );
				if ( nc < 4 ) {
					TEST_CHECK( !batched.usedBatch );
				} else {
					TEST_CHECK( batched.usedBatch );
				}
			}
		}
	}
}

static void TestQLGameQueriesAndNoSkippedCallbacks()
{
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8, 16 };
	for ( int32_t workers : workerCounts ) {
		InitPoolWithWorkers( workers );
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;

		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::QL, 24, 512, 0x11223344u, true, true );
		/* Give one client SVF_SELF_PORTAL2 */
		w.entities[2].svFlags |= kSelfPortal2Flag;
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		TEST_CHECK( !serial.callbacks.empty() );
		AssertTickParity( serial, batched, "QL_queries" );
	}
}

static void TestPortalHeavyAndRecursiveChains()
{
	const int32_t workerCounts[] = { 0, 2, 4, 8 };
	for ( int32_t workers : workerCounts ) {
		InitPoolWithWorkers( workers );
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;

		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 16, 400, 0x55AA1234u, true, true );
		/* Force dense portal chain A -> B -> C -> A (cycle) visible to client 0..7 */
		for ( int p = 20; p < 36; ++p ) {
			ReplayEntity &pe = w.entities[static_cast<size_t>( p )];
			pe.linked = true;
			pe.svFlags = SV_VIS_SVF_PORTAL;
			pe.generic1 = ( p & 1 ) ? 4096 : 0;
			pe.areanum = w.clients[0].viewArea;
			pe.numClusters = 1;
			pe.clusternums[0] = w.clients[0].viewCluster;
			pe.origin[0] = w.clients[0].origin[0] + static_cast<float>( ( p - 20 ) * 100 );
			pe.origin[1] = w.clients[0].origin[1];
			pe.origin[2] = w.clients[0].origin[2];
			pe.origin2[0] = w.clients[static_cast<size_t>( p % 16 )].origin[0];
			pe.origin2[1] = w.clients[static_cast<size_t>( p % 16 )].origin[1];
			pe.origin2[2] = w.clients[static_cast<size_t>( p % 16 )].origin[2];
		}
		w.entities[0].svFlags |= kSelfPortal2Flag;
		w.entities[5].svFlags |= kSelfPortal2Flag;

		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, "portal_heavy" );
	}
}

static void TestWolfETCallbacksVisdummyAndMutatingExclusion()
{
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8, 16 };
	for ( int32_t workers : workerCounts ) {
		InitPoolWithWorkers( workers );
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;

		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::WolfET, 20, 512, 0xCAFEBABEu, true, true );
		/* Add WolfET single visdummy targeting an SVF_NOCLIENT master */
		w.entities[40].linked = true;
		w.entities[40].svFlags = SV_VIS_SVF_NOCLIENT;
		w.entities[40].wolfetSnapshotCallback = true;

		w.entities[41].linked = true;
		w.entities[41].svFlags = SV_VIS_SVF_RTCW_VISDUMMY;
		w.entities[41].otherEntityNum = 40;
		w.entities[41].areanum = w.clients[0].viewArea;
		w.entities[41].numClusters = 1;
		w.entities[41].clusternums[0] = w.clients[0].viewCluster;

		/* Add WolfET multi visdummy fan-out */
		w.entities[42].linked = true;
		w.entities[42].svFlags = SV_VIS_SVF_RTCW_VISDUMMY_MULT;
		w.entities[42].areanum = w.clients[1].viewArea;
		w.entities[42].numClusters = 1;
		w.entities[42].clusternums[0] = w.clients[1].viewCluster;
		w.entities[43].linked = true;
		w.entities[43].svFlags = 0u;
		w.entities[43].otherEntityNum = 42;
		w.entities[43].wolfetSnapshotCallback = true;
		w.entities[44].linked = true;
		w.entities[44].svFlags = SV_VIS_SVF_NOCLIENT; /* Multi proxy skips NOCLIENT */
		w.entities[44].otherEntityNum = 42;

		/* Enable WolfET self-portal on client 2 */
		w.entities[2].svFlags |= kWolfETSelfPortalFlag;

		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		TEST_CHECK( !serial.callbacks.empty() );
		AssertTickParity( serial, batched, "WolfET_callbacks_visdummy" );

		/* Now test mutating callback exclusion: must return EXCLUDED & match serial 100% */
		w.callbacksMayMutate = true;
		const TickReplayResult serialMut = RunTickSerial( w );
		const TickReplayResult batchedMut = RunTickBatched( w, opts );
		TEST_CHECK( !batchedMut.usedBatch );
		TEST_CHECK( batchedMut.batchStatus == SV_VIS_STATUS_EXCLUDED );
		AssertTickParity( serialMut, batchedMut, "WolfET_mutating_excluded" );
	}
}

static void TestAll16ProfilesAndSPUntouched()
{
	InitPoolWithWorkers( 4 );
	svVisBatchOptions_t opts{};
	SV_VisBatchDefaultOptions( &opts );
	opts.allowParallel = 1;
	opts.minParallelClients = 4u;

	const AllProfileId allProfiles[] = {
		AllProfileId::Q3, AllProfileId::QL,
		AllProfileId::RTCW_SP, AllProfileId::RTCW_MP,
		AllProfileId::WolfET,
		AllProfileId::STVEF_SP, AllProfileId::STVEF_MP,
		AllProfileId::Q3_IHV,
		AllProfileId::JKA_SP, AllProfileId::JKA_MP,
		AllProfileId::JK2_SP, AllProfileId::JK2_MP,
		AllProfileId::Alice, AllProfileId::FAKK2,
		AllProfileId::MOHAA, AllProfileId::Q3Test
	};

	for ( AllProfileId pid : allProfiles ) {
		const bool expectBatch = ProfileIsBatchEligible( pid, nullptr );
		const int nc = ( pid == AllProfileId::JKA_MP || pid == AllProfileId::JK2_MP ) ? 16 : 12;
		OfflineReplayWorld w = BuildSyntheticWorld( pid, nc, 300, 0x7000u + static_cast<uint32_t>( pid ), true, true );
		if ( pid == AllProfileId::RTCW_MP ) {
			/* Put two clients in scripted camera mode -> those stay serial while others batch */
			w.entities[1].eFlags |= kRTCWViewingCameraFlag;
			w.entities[4].eFlags |= kRTCWViewingCameraFlag;
		}
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch == expectBatch );
		AssertTickParity( serial, batched, "all16_profiles" );

		/* Also verify JKA/JK2 inline broadcast data path produces identical entity lists & bytes */
		if ( pid == AllProfileId::JKA_MP || pid == AllProfileId::JK2_MP ) {
			w.jediInlineData = true;
			const TickReplayResult batchedInline = RunTickBatched( w, opts );
			TEST_CHECK( batchedInline.usedBatch );
			TEST_CHECK( serial.clients.size() == batchedInline.clients.size() );
			for ( size_t c = 0; c < serial.clients.size(); ++c ) {
				TEST_CHECK( serial.clients[c] == batchedInline.clients[c] );
			}
		}
	}
}

static void TestEdgeCasesErrorsRateLimitsAndOverflowQuirk()
{
	InitPoolWithWorkers( 4 );
	svVisBatchOptions_t opts{};
	SV_VisBatchDefaultOptions( &opts );
	opts.allowParallel = 1;
	opts.minParallelClients = 4u;

	/* 1. SVF_CLIENTMASK with clientNum >= 32 raises exact deferred error at exact index */
	{
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 40, 128, 0x9988u, false, false );
		w.entities[77].linked = true;
		w.entities[77].svFlags = SV_VIS_SVF_CLIENTMASK;
		w.entities[77].singleClient = -1;
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, "clientmask_ge32_error" );
		TEST_CHECK( !batched.clients[32].errorMessage.empty() );
		TEST_CHECK( batched.clients[31].errorMessage.empty() );
	}

	/* 2. Out-of-range entity areanum raises exact deferred area error at exact index */
	{
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 8, 128, 0x7766u, false, false );
		w.entities[53].linked = true;
		w.entities[53].svFlags = 0u;
		w.entities[53].areanum = w.numAreas + 5;
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, "area_oob_error" );
		TEST_CHECK( !batched.clients[0].errorMessage.empty() );
	}

	/* 3. cm_noAreas = 1 AND clientArea = -1 edge cases */
	for ( int mode = 0; mode < 2; ++mode ) {
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 12, 256, 0x3311u + static_cast<uint32_t>( mode ), true, true );
		w.noAreas = ( mode == 1 );
		w.clients[0].viewArea = -1;
		w.clients[3].viewArea = -1;
		w.entities[19].areanum = -1;
		w.entities[19].areanum2 = -1;
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, mode == 1 ? "noAreas_on" : "clientArea_neg1" );
	}

	/* 4. Historical lastCluster overflow quirk: test l == lastCluster hit, l < lastCluster hit, and miss */
	{
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 8, 128, 0x4455u, false, false );
		std::fill( w.pvsMatrix.begin(), w.pvsMatrix.end(), static_cast<uint8_t>( 0u ) );
		for ( int c = 0; c < 8; ++c ) {
			w.clients[static_cast<size_t>( c )].viewCluster = 0;
			w.clients[static_cast<size_t>( c )].viewArea = 0;
		}
		/* Row 0 sees ONLY cluster 40 */
		w.pvsMatrix[40 >> 3] |= static_cast<uint8_t>( 1u << ( 40 & 7 ) );
		/* Entity 20: lastCluster = 40 (hit AT lastCluster -> hidden in Q3 quirk!) */
		w.entities[20].linked = true;
		w.entities[20].areanum = 0;
		w.entities[20].numClusters = static_cast<int32_t>( SV_VIS_MAX_ENT_CLUSTERS );
		for ( int i = 0; i < 16; ++i ) w.entities[20].clusternums[i] = 10 + i;
		w.entities[20].lastCluster = 40;
		/* Entity 21: lastCluster = 45 (hit at 40 < 45 -> visible) */
		w.entities[21] = w.entities[20];
		w.entities[21].number = 21;
		w.entities[21].lastCluster = 45;
		/* Entity 22: lastCluster = 35 (no hit in 25..35, loop ends l=36 != 35 -> visible in Q3 quirk!) */
		w.entities[22] = w.entities[20];
		w.entities[22].number = 22;
		w.entities[22].lastCluster = 35;

		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, "lastCluster_quirk" );
	}

	/* 5. Rate limits, unsentFragments, zombies, unprimed clients, bots */
	{
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 16, 256, 0xABCDu, true, true );
		w.clients[0].state = 0; /* CS_FREE */
		w.clients[1].state = 1; /* CS_ZOMBIE */
		w.clients[2].state = 2; /* CS_CONNECTED */
		w.clients[3].hasGentity = false;
		w.clients[4].unsentFragments = true;
		w.clients[5].rateChoked = true;
		w.clients[6].lastSnapshotTime = w.svsTime; /* not due yet */
		w.clients[7].isBot = true;
		const TickReplayResult serial = RunTickSerial( w );
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		AssertTickParity( serial, batched, "mixed_client_states" );
	}
}

static void TestReversedCompletionScopeCancelFailureAndGuardBytes()
{
	InitPoolWithWorkers( 4 );
	OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, 16, 384, 0xDEADu, true, true );
	const TickReplayResult serial = RunTickSerial( w );

	/* 1. Reversed chunk completion order must produce byte-identical snapshots */
	{
		MockDispatchCtx mock{};
		mock.reverseOrder = true;
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;
		opts.grain = 2u;
		opts.dispatchRange = MockDispatch;
		opts.dispatchUser = &mock;
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( batched.usedBatch );
		TEST_CHECK( mock.chunksRun == 8u );
		AssertTickParity( serial, batched, "reversed_completion" );
	}

	/* 2. Mid-dispatch failure triggers clean fallback to serial */
	{
		MockDispatchCtx mock{};
		mock.failAtChunk = 3;
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;
		opts.grain = 2u;
		opts.dispatchRange = MockDispatch;
		opts.dispatchUser = &mock;
		const TickReplayResult batched = RunTickBatched( w, opts );
		TEST_CHECK( !batched.usedBatch );
		TEST_CHECK( batched.batchStatus == SV_VIS_STATUS_FALLBACK );
		AssertTickParity( serial, batched, "dispatch_failure_fallback" );
	}

	/* 3. Closed MAP or CONNECTION scope rejects parallel execution cleanly */
	{
		svVisBatchOptions_t opts{};
		SV_VisBatchDefaultOptions( &opts );
		opts.allowParallel = 1;
		opts.minParallelClients = 4u;

		Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
		const TickReplayResult bMap = RunTickBatched( w, opts );
		TEST_CHECK( !bMap.usedBatch );
		TEST_CHECK( bMap.batchStatus == SV_VIS_STATUS_FALLBACK );
		AssertTickParity( serial, bMap, "closed_map_scope" );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_MAP );

		Jobs_ScopeClose( JOB_SCOPE_MASK_CONNECTION );
		const TickReplayResult bConn = RunTickBatched( w, opts );
		TEST_CHECK( !bConn.usedBatch );
		TEST_CHECK( bConn.batchStatus == SV_VIS_STATUS_FALLBACK );
		AssertTickParity( serial, bConn, "closed_conn_scope" );
		Jobs_ScopeOpen( JOB_SCOPE_MASK_CONNECTION );
	}

	/* 4. Malformed inputs & guarded output sentinel check */
	{
		svVisBatchInput_t bad{};
		svVisClientOutput_t dummyOut{};
		TEST_CHECK( SV_VisBatchExecute( nullptr, &dummyOut, 1u, nullptr, nullptr ) == SV_VIS_STATUS_INVALID_ARGUMENT );
		bad.clientCount = SV_VIS_MAX_CLIENTS + 1u;
		TEST_CHECK( SV_VisBatchExecute( &bad, &dummyOut, 1u, nullptr, nullptr ) == SV_VIS_STATUS_INVALID_ARGUMENT );
		bad = {};
		bad.entityCount = SV_VIS_MAX_ENTITIES + 1u;
		TEST_CHECK( SV_VisBatchExecute( &bad, &dummyOut, 1u, nullptr, nullptr ) == SV_VIS_STATUS_INVALID_ARGUMENT );
		bad = {};
		bad.numAreas = static_cast<int32_t>( SV_VIS_MAX_AREAS + 1u );
		TEST_CHECK( SV_VisBatchExecute( &bad, &dummyOut, 1u, nullptr, nullptr ) == SV_VIS_STATUS_INVALID_ARGUMENT );
		bad = {};
		bad.clientCount = 4u;
		svVisClientInput_t dummyClients[4]{};
		bad.clients = dummyClients;
		TEST_CHECK( SV_VisBatchExecute( &bad, &dummyOut, 2u, nullptr, nullptr ) == SV_VIS_STATUS_INVALID_ARGUMENT );

		/* Guarded output buffer check */
		constexpr size_t kGuard = 64u;
		std::vector<uint8_t> raw( kGuard + 4u * sizeof( svVisClientOutput_t ) + kGuard, 0xA5u );
		auto *guardedOut = reinterpret_cast<svVisClientOutput_t *>( raw.data() + kGuard );
		svVisBatchInput_t okIn{};
		okIn.profileMode = SV_VIS_PROFILE_STANDARD;
		okIn.clientCount = 4u;
		okIn.entityCount = 0u;
		okIn.numAreas = 1;
		okIn.numClusters = 1;
		okIn.clients = dummyClients;
		TEST_CHECK( SV_VisBatchExecute( &okIn, guardedOut, 4u, nullptr, nullptr ) == SV_VIS_STATUS_OK );
		for ( size_t i = 0; i < kGuard; ++i ) {
			TEST_CHECK( raw[i] == 0xA5u );
			TEST_CHECK( raw[kGuard + 4u * sizeof( svVisClientOutput_t ) + i] == 0xA5u );
		}
	}
}

/* =========================================================================
 * Honest Copy / Filter / Merge vs Serial Crossover Benchmark
 * ========================================================================= */
struct BenchPercentiles {
	double p50Us = 0.0;
	double p95Us = 0.0;
	double p99Us = 0.0;
};

static BenchPercentiles ComputePercentiles( std::vector<double> samples )
{
	BenchPercentiles p{};
	if ( samples.empty() ) return p;
	std::sort( samples.begin(), samples.end() );
	auto at = [&]( double q ) -> double {
		const double pos = q * static_cast<double>( samples.size() - 1 );
		const size_t lo = static_cast<size_t>( pos );
		const size_t hi = std::min( samples.size() - 1, lo + 1 );
		const double frac = pos - static_cast<double>( lo );
		return samples[lo] * ( 1.0 - frac ) + samples[hi] * frac;
	};
	p.p50Us = at( 0.50 );
	p.p95Us = at( 0.95 );
	p.p99Us = at( 0.99 );
	return p;
}

/* Direct serial visibility walk (NO copy, NO marshal overhead — pure PVS+area+flag baseline) */
static uint64_t BenchSerialDirect(
	const OfflineReplayWorld &w,
	const std::vector<int32_t> &commonEnts,
	std::vector<int32_t> &entCounters,
	int32_t &snapCounter )
{
	uint64_t checksum = 0u;
	uint8_t areaBits[SV_VIS_MAX_AREA_BYTES];
	int32_t outIndices[SV_VIS_MAX_ENTITIES];

	for ( size_t ci = 0; ci < w.clients.size(); ++ci ) {
		const ReplayClient &cl = w.clients[ci];
		snapCounter++;
		entCounters[static_cast<size_t>( cl.psClientNum )] = snapCounter;
		std::memset( areaBits, 0, sizeof( areaBits ) );
		(void)w.WriteAreaBits( areaBits, cl.viewArea );
		const uint8_t *const pvs = w.ClusterPVS( cl.viewCluster );
		const int32_t clientFlood = ( cl.viewArea >= 0 && cl.viewArea < w.numAreas )
			? w.areaFloodNums[static_cast<size_t>( cl.viewArea )] : -1;
		int outCount = 0;

		for ( size_t e = 0; e < commonEnts.size(); ++e ) {
			const int32_t entNum = commonEnts[e];
			const ReplayEntity &ent = w.entities[static_cast<size_t>( entNum )];
			if ( ( ent.svFlags & SV_VIS_SVF_NOCLIENT ) != 0u ) continue;
			if ( ( ent.svFlags & SV_VIS_SVF_SINGLECLIENT ) != 0u && ent.singleClient != cl.psClientNum ) continue;
			if ( ( ent.svFlags & SV_VIS_SVF_NOTSINGLECLIENT ) != 0u && ent.singleClient == cl.psClientNum ) continue;
			if ( ( ent.svFlags & SV_VIS_SVF_CLIENTMASK ) != 0u && cl.psClientNum < 32 ) {
				if ( ( ~static_cast<uint32_t>( ent.singleClient ) & ( 1u << static_cast<uint32_t>( cl.psClientNum ) ) ) != 0u ) continue;
			}
			if ( entCounters[static_cast<size_t>( entNum )] == snapCounter ) continue;
			if ( ( ent.svFlags & SV_VIS_SVF_BROADCAST ) != 0u ) {
				entCounters[static_cast<size_t>( entNum )] = snapCounter;
				if ( outCount < kMaxSnapshotEntitiesStandard ) outIndices[outCount++] = static_cast<int32_t>( e );
				continue;
			}
			bool areaOk = w.noAreas;
			if ( !areaOk && clientFlood >= 0 ) {
				if ( ent.areanum >= 0 && ent.areanum < w.numAreas
					&& w.areaFloodNums[static_cast<size_t>( ent.areanum )] == clientFlood ) {
					areaOk = true;
				} else if ( ent.areanum2 >= 0 && ent.areanum2 < w.numAreas
					&& w.areaFloodNums[static_cast<size_t>( ent.areanum2 )] == clientFlood ) {
					areaOk = true;
				}
			}
			if ( !areaOk ) continue;
			if ( ent.numClusters == 0 ) continue;
			int32_t i = 0;
			int32_t l = 0;
			for ( i = 0; i < ent.numClusters; ++i ) {
				l = ent.clusternums[i];
				if ( pvs && ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( l & 7 ) ) ) ) break;
			}
			if ( i == ent.numClusters ) {
				if ( ent.lastCluster != 0 ) {
					for ( ; l <= ent.lastCluster; ++l ) {
						if ( pvs && ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( l & 7 ) ) ) ) break;
					}
					if ( l == ent.lastCluster ) continue;
				} else {
					continue;
				}
			}
			entCounters[static_cast<size_t>( entNum )] = snapCounter;
			if ( outCount < kMaxSnapshotEntitiesStandard ) outIndices[outCount++] = static_cast<int32_t>( e );
		}
		for ( int i = 0; i < outCount; ++i ) checksum += static_cast<uint64_t>( outIndices[i] );
	}
	return checksum;
}

/* Serial walk modeling current sv_snapshot.cpp's per-client SV_ReadGameEntityByNum copy */
static uint64_t BenchSerialWithEntityMarshal(
	const OfflineReplayWorld &w,
	const std::vector<int32_t> &commonEnts,
	std::vector<int32_t> &entCounters,
	int32_t &snapCounter )
{
	uint64_t checksum = 0u;
	uint8_t areaBits[SV_VIS_MAX_AREA_BYTES];
	int32_t outIndices[SV_VIS_MAX_ENTITIES];
	ReplayEntity scratch{};

	for ( size_t ci = 0; ci < w.clients.size(); ++ci ) {
		const ReplayClient &cl = w.clients[ci];
		snapCounter++;
		entCounters[static_cast<size_t>( cl.psClientNum )] = snapCounter;
		std::memset( areaBits, 0, sizeof( areaBits ) );
		(void)w.WriteAreaBits( areaBits, cl.viewArea );
		const uint8_t *const pvs = w.ClusterPVS( cl.viewCluster );
		const int32_t clientFlood = ( cl.viewArea >= 0 && cl.viewArea < w.numAreas )
			? w.areaFloodNums[static_cast<size_t>( cl.viewArea )] : -1;
		int outCount = 0;

		for ( size_t e = 0; e < commonEnts.size(); ++e ) {
			const int32_t entNum = commonEnts[e];
			/* Emulate SV_ReadGameEntityByNum zero-init + field marshal */
			scratch = ReplayEntity{};
			scratch = w.entities[static_cast<size_t>( entNum )];
			if ( ( scratch.svFlags & SV_VIS_SVF_NOCLIENT ) != 0u ) continue;
			if ( ( scratch.svFlags & SV_VIS_SVF_SINGLECLIENT ) != 0u && scratch.singleClient != cl.psClientNum ) continue;
			if ( ( scratch.svFlags & SV_VIS_SVF_NOTSINGLECLIENT ) != 0u && scratch.singleClient == cl.psClientNum ) continue;
			if ( ( scratch.svFlags & SV_VIS_SVF_CLIENTMASK ) != 0u && cl.psClientNum < 32 ) {
				if ( ( ~static_cast<uint32_t>( scratch.singleClient ) & ( 1u << static_cast<uint32_t>( cl.psClientNum ) ) ) != 0u ) continue;
			}
			if ( entCounters[static_cast<size_t>( entNum )] == snapCounter ) continue;
			if ( ( scratch.svFlags & SV_VIS_SVF_BROADCAST ) != 0u ) {
				entCounters[static_cast<size_t>( entNum )] = snapCounter;
				if ( outCount < kMaxSnapshotEntitiesStandard ) outIndices[outCount++] = static_cast<int32_t>( e );
				continue;
			}
			bool areaOk = w.noAreas;
			if ( !areaOk && clientFlood >= 0 ) {
				if ( scratch.areanum >= 0 && scratch.areanum < w.numAreas
					&& w.areaFloodNums[static_cast<size_t>( scratch.areanum )] == clientFlood ) {
					areaOk = true;
				} else if ( scratch.areanum2 >= 0 && scratch.areanum2 < w.numAreas
					&& w.areaFloodNums[static_cast<size_t>( scratch.areanum2 )] == clientFlood ) {
					areaOk = true;
				}
			}
			if ( !areaOk ) continue;
			if ( scratch.numClusters == 0 ) continue;
			int32_t i = 0;
			int32_t l = 0;
			for ( i = 0; i < scratch.numClusters; ++i ) {
				l = scratch.clusternums[i];
				if ( pvs && ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( l & 7 ) ) ) ) break;
			}
			if ( i == scratch.numClusters ) {
				if ( scratch.lastCluster != 0 ) {
					for ( ; l <= scratch.lastCluster; ++l ) {
						if ( pvs && ( pvs[static_cast<size_t>( l ) >> 3u] & ( 1u << ( l & 7 ) ) ) ) break;
					}
					if ( l == scratch.lastCluster ) continue;
				} else {
					continue;
				}
			}
			entCounters[static_cast<size_t>( entNum )] = snapCounter;
			if ( outCount < kMaxSnapshotEntitiesStandard ) outIndices[outCount++] = static_cast<int32_t>( e );
		}
		for ( int i = 0; i < outCount; ++i ) checksum += static_cast<uint64_t>( outIndices[i] );
	}
	return checksum;
}

static int RunBenchmark( bool jsonMode )
{
	const int clientCounts[] = { 0, 4, 8, 12, 16, 32, 64 };
	const int entityCounts[] = { 128, 256, 512, 1024 };
	const int32_t workerCounts[] = { 0, 1, 2, 4, 8, 16 };
	constexpr int kWarmup = 10;
	constexpr int kIters = 60;

	struct CellRow {
		int clients = 0;
		int entities = 0;
		double serialDirectP50 = 0.0;
		double serialMarshalP50 = 0.0;
		double copyP50 = 0.0;
		double mergeP50 = 0.0;
		double filterP50[6] = {};
		double totalP50[6] = {};
		double totalP95[6] = {};
	};
	std::vector<CellRow> rows;
	volatile uint64_t sink = 0u;

	for ( int nc : clientCounts ) {
		for ( int ne : entityCounts ) {
			if ( nc == 0 && ne != 256 ) continue;
			OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, nc, ne,
				static_cast<uint32_t>( 0x2027u + nc * 101 + ne ), false, true );
			const std::vector<int32_t> commonEnts = BuildCommonEntityList( w );
			std::vector<int32_t> entCounters( w.entities.size(), -1 );
			int32_t snapCounter = 0;

			CellRow row{};
			row.clients = nc;
			row.entities = static_cast<int>( commonEnts.size() );

			/* 1. Serial direct & serial-with-marshal baselines */
			{
				std::vector<double> dSamples, mSamples;
				dSamples.reserve( kIters );
				mSamples.reserve( kIters );
				for ( int it = -kWarmup; it < kIters; ++it ) {
					const uint64_t t0 = Jobs_MonotonicTimeNs();
					sink ^= BenchSerialDirect( w, commonEnts, entCounters, snapCounter );
					const uint64_t t1 = Jobs_MonotonicTimeNs();
					sink ^= BenchSerialWithEntityMarshal( w, commonEnts, entCounters, snapCounter );
					const uint64_t t2 = Jobs_MonotonicTimeNs();
					if ( it >= 0 ) {
						dSamples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
						mSamples.push_back( static_cast<double>( t2 - t1 ) / 1000.0 );
					}
				}
				row.serialDirectP50 = ComputePercentiles( dSamples ).p50Us;
				row.serialMarshalP50 = ComputePercentiles( mSamples ).p50Us;
			}

			/* Pre-allocate reusable frozen workspace */
			std::vector<svVisClientInput_t> cIn( static_cast<size_t>( std::max( nc, 1 ) ) );
			std::vector<svVisEntityInput_t> eIn( std::max<size_t>( commonEnts.size(), 1u ) );
			std::vector<svVisClientOutput_t> cOut( static_cast<size_t>( std::max( nc, 1 ) ) );

			auto doCopy = [&]() {
				for ( int ci = 0; ci < nc; ++ci ) {
					const ReplayClient &cl = w.clients[static_cast<size_t>( ci )];
					svVisClientInput_t &dst = cIn[static_cast<size_t>( ci )];
					dst.viewerClientNum = cl.slot;
					dst.psClientNum = cl.psClientNum;
					dst.singleClientNum = cl.psClientNum;
					dst.clientArea = cl.viewArea;
					dst.clientCluster = cl.viewCluster;
					std::memset( dst.areaBits, 0, sizeof( dst.areaBits ) );
					dst.areaBytes = w.WriteAreaBits( dst.areaBits, cl.viewArea );
					dst.pvs = w.ClusterPVS( cl.viewCluster );
				}
				for ( size_t ei = 0; ei < commonEnts.size(); ++ei ) {
					const ReplayEntity &src = w.entities[static_cast<size_t>( commonEnts[ei] )];
					svVisEntityInput_t &dst = eIn[ei];
					dst.entityNum = src.number;
					dst.svFlags = src.svFlags;
					dst.singleClient = src.singleClient;
					dst.areanum = src.areanum;
					dst.areanum2 = src.areanum2;
					dst.numClusters = src.numClusters;
					dst.lastCluster = src.lastCluster;
					dst.wolfetOriginCluster = src.wolfetOriginCluster;
					const int32_t cc = std::min<int32_t>(
						std::max<int32_t>( 0, src.numClusters ),
						static_cast<int32_t>( SV_VIS_MAX_ENT_CLUSTERS ) );
					for ( int32_t k = 0; k < cc; ++k ) dst.clusternums[k] = src.clusternums[k];
				}
			};

			auto doMerge = [&]() -> uint64_t {
				uint64_t acc = 0u;
				int32_t outIndices[SV_VIS_MAX_ENTITIES];
				const uint32_t numWords = ( static_cast<uint32_t>( commonEnts.size() ) + 63u ) / 64u;
				for ( int ci = 0; ci < nc; ++ci ) {
					snapCounter++;
					entCounters[static_cast<size_t>( w.clients[static_cast<size_t>( ci )].psClientNum )] = snapCounter;
					const svVisClientOutput_t &co = cOut[static_cast<size_t>( ci )];
					int outCount = 0;
					for ( uint32_t wd = 0u; wd < numWords; ++wd ) {
						uint64_t bits = co.candidateMask[wd];
						while ( bits != 0u ) {
							const uint32_t bi = SV_VisBatchCtz64( bits );
							bits &= bits - 1u;
							const uint32_t e = wd * 64u + bi;
							const int32_t entNum = commonEnts[e];
							if ( entCounters[static_cast<size_t>( entNum )] == snapCounter ) continue;
							entCounters[static_cast<size_t>( entNum )] = snapCounter;
							if ( outCount < kMaxSnapshotEntitiesStandard ) {
								outIndices[outCount++] = static_cast<int32_t>( e );
							}
						}
					}
					for ( int i = 0; i < outCount; ++i ) acc += static_cast<uint64_t>( outIndices[i] );
				}
				return acc;
			};

			/* 2. Sweep worker counts 0/1/2/4/8/16 */
			std::vector<double> copySamples, mergeSamples;
			copySamples.reserve( kIters );
			mergeSamples.reserve( kIters );
			for ( size_t wi = 0; wi < 6; ++wi ) {
				InitPoolWithWorkers( workerCounts[wi] );
				svVisBatchInput_t bin{};
				bin.profileMode = SV_VIS_PROFILE_STANDARD;
				bin.flags = SV_VIS_BATCH_NONE;
				bin.clientCount = static_cast<uint32_t>( nc );
				bin.entityCount = static_cast<uint32_t>( commonEnts.size() );
				bin.numAreas = w.numAreas;
				bin.numClusters = w.numClusters;
				bin.pvsClusterBytes = static_cast<size_t>( w.clusterBytes );
				bin.clients = nc > 0 ? cIn.data() : nullptr;
				bin.entities = commonEnts.empty() ? nullptr : eIn.data();

				svVisBatchOptions_t opts{};
				SV_VisBatchDefaultOptions( &opts );
				opts.allowParallel = ( workerCounts[wi] > 0 ) ? 1 : 0;
				opts.minParallelClients = 1u; /* Measure exact crossover across all client counts */

				std::vector<double> filtSamples, totSamples;
				filtSamples.reserve( kIters );
				totSamples.reserve( kIters );
				for ( int it = -kWarmup; it < kIters; ++it ) {
					const uint64_t t0 = Jobs_MonotonicTimeNs();
					doCopy();
					const uint64_t t1 = Jobs_MonotonicTimeNs();
					const svVisBatchStatus_t st = SV_VisBatchExecute(
						&bin, cOut.data(), static_cast<uint32_t>( cOut.size() ), &opts, nullptr );
					TEST_CHECK( st == SV_VIS_STATUS_OK );
					const uint64_t t2 = Jobs_MonotonicTimeNs();
					sink ^= doMerge();
					const uint64_t t3 = Jobs_MonotonicTimeNs();
					if ( it >= 0 ) {
						const double cUs = static_cast<double>( t1 - t0 ) / 1000.0;
						const double fUs = static_cast<double>( t2 - t1 ) / 1000.0;
						const double mUs = static_cast<double>( t3 - t2 ) / 1000.0;
						if ( wi == 0 ) {
							copySamples.push_back( cUs );
							mergeSamples.push_back( mUs );
						}
						filtSamples.push_back( fUs );
						totSamples.push_back( cUs + fUs + mUs );
					}
				}
				row.filterP50[wi] = ComputePercentiles( filtSamples ).p50Us;
				const BenchPercentiles tp = ComputePercentiles( totSamples );
				row.totalP50[wi] = tp.p50Us;
				row.totalP95[wi] = tp.p95Us;
			}
			row.copyP50 = ComputePercentiles( copySamples ).p50Us;
			row.mergeP50 = ComputePercentiles( mergeSamples ).p50Us;
			rows.push_back( row );
		}
	}

	/* Grain sweep at 32 & 64 clients x 512 entities on 4 workers */
	struct GrainRow {
		int clients = 0;
		uint32_t grain = 0u;
		double filterP50Us = 0.0;
		double filterP95Us = 0.0;
	};
	std::vector<GrainRow> grainRows;
	const uint32_t grains[] = { 0u, 1u, 2u, 4u, 8u };
	InitPoolWithWorkers( 4 );
	for ( int nc : { 32, 64 } ) {
		OfflineReplayWorld w = BuildSyntheticWorld( AllProfileId::Q3, nc, 512, 0x8080u + static_cast<uint32_t>( nc ), false, true );
		const std::vector<int32_t> commonEnts = BuildCommonEntityList( w );
		std::vector<svVisClientInput_t> cIn( static_cast<size_t>( nc ) );
		std::vector<svVisEntityInput_t> eIn( commonEnts.size() );
		std::vector<svVisClientOutput_t> cOut( static_cast<size_t>( nc ) );
		for ( int ci = 0; ci < nc; ++ci ) {
			const ReplayClient &cl = w.clients[static_cast<size_t>( ci )];
			cIn[static_cast<size_t>( ci )].viewerClientNum = cl.slot;
			cIn[static_cast<size_t>( ci )].psClientNum = cl.psClientNum;
			cIn[static_cast<size_t>( ci )].singleClientNum = cl.psClientNum;
			cIn[static_cast<size_t>( ci )].clientArea = cl.viewArea;
			cIn[static_cast<size_t>( ci )].clientCluster = cl.viewCluster;
			cIn[static_cast<size_t>( ci )].areaBytes = w.WriteAreaBits( cIn[static_cast<size_t>( ci )].areaBits, cl.viewArea );
			cIn[static_cast<size_t>( ci )].pvs = w.ClusterPVS( cl.viewCluster );
		}
		for ( size_t ei = 0; ei < commonEnts.size(); ++ei ) {
			const ReplayEntity &src = w.entities[static_cast<size_t>( commonEnts[ei] )];
			eIn[ei].entityNum = src.number;
			eIn[ei].svFlags = src.svFlags;
			eIn[ei].singleClient = src.singleClient;
			eIn[ei].areanum = src.areanum;
			eIn[ei].areanum2 = src.areanum2;
			eIn[ei].numClusters = src.numClusters;
			eIn[ei].lastCluster = src.lastCluster;
			const int32_t cc = std::min<int32_t>( std::max<int32_t>( 0, src.numClusters ), 16 );
			for ( int32_t k = 0; k < cc; ++k ) eIn[ei].clusternums[k] = src.clusternums[k];
		}
		svVisBatchInput_t bin{};
		bin.profileMode = SV_VIS_PROFILE_STANDARD;
		bin.clientCount = static_cast<uint32_t>( nc );
		bin.entityCount = static_cast<uint32_t>( commonEnts.size() );
		bin.numAreas = w.numAreas;
		bin.numClusters = w.numClusters;
		bin.pvsClusterBytes = static_cast<size_t>( w.clusterBytes );
		bin.clients = cIn.data();
		bin.entities = eIn.data();

		for ( uint32_t g : grains ) {
			svVisBatchOptions_t opts{};
			SV_VisBatchDefaultOptions( &opts );
			opts.allowParallel = 1;
			opts.minParallelClients = 1u;
			opts.grain = g;
			std::vector<double> samples;
			samples.reserve( kIters );
			for ( int it = -kWarmup; it < kIters; ++it ) {
				const uint64_t t0 = Jobs_MonotonicTimeNs();
				TEST_CHECK( SV_VisBatchExecute( &bin, cOut.data(), static_cast<uint32_t>( cOut.size() ), &opts, nullptr ) == SV_VIS_STATUS_OK );
				const uint64_t t1 = Jobs_MonotonicTimeNs();
				if ( it >= 0 ) samples.push_back( static_cast<double>( t1 - t0 ) / 1000.0 );
			}
			const BenchPercentiles p = ComputePercentiles( samples );
			grainRows.push_back( { nc, g, p.p50Us, p.p95Us } );
		}
	}

	Jobs_Shutdown();
	(void)sink;

	if ( jsonMode ) {
		std::printf( "{\n  \"detected_cpus\": %u,\n  \"sweep\": [\n", Jobs_DetectAvailableCpus() );
		for ( size_t i = 0; i < rows.size(); ++i ) {
			const auto &r = rows[i];
			const double spDirect4w = r.totalP50[3] > 0.0 ? ( r.serialDirectP50 / r.totalP50[3] ) : 0.0;
			const double spMarshal4w = r.totalP50[3] > 0.0 ? ( r.serialMarshalP50 / r.totalP50[3] ) : 0.0;
			const double spFilter4w = r.filterP50[3] > 0.0 ? ( r.filterP50[0] / r.filterP50[3] ) : 0.0;
			std::printf(
				"    {\"clients\": %d, \"entities\": %d, \"serial_direct_p50_us\": %.2f, \"serial_marshal_p50_us\": %.2f, "
				"\"copy_p50_us\": %.2f, \"merge_p50_us\": %.2f, "
				"\"filter_p50_us\": {\"0w\": %.2f, \"1w\": %.2f, \"2w\": %.2f, \"4w\": %.2f, \"8w\": %.2f, \"16w\": %.2f}, "
				"\"total_p50_us\": {\"0w\": %.2f, \"1w\": %.2f, \"2w\": %.2f, \"4w\": %.2f, \"8w\": %.2f, \"16w\": %.2f}, "
				"\"total_p95_us\": {\"0w\": %.2f, \"4w\": %.2f, \"8w\": %.2f}, "
				"\"speedup_4w_vs_direct\": %.2f, \"speedup_4w_vs_marshal\": %.2f, \"filter_4w_speedup\": %.2f}%s\n",
				r.clients, r.entities, r.serialDirectP50, r.serialMarshalP50, r.copyP50, r.mergeP50,
				r.filterP50[0], r.filterP50[1], r.filterP50[2], r.filterP50[3], r.filterP50[4], r.filterP50[5],
				r.totalP50[0], r.totalP50[1], r.totalP50[2], r.totalP50[3], r.totalP50[4], r.totalP50[5],
				r.totalP95[0], r.totalP95[3], r.totalP95[4],
				spDirect4w, spMarshal4w, spFilter4w,
				( i + 1 < rows.size() ) ? "," : "" );
		}
		std::printf( "  ],\n  \"grain_sweep_4w\": [\n" );
		for ( size_t i = 0; i < grainRows.size(); ++i ) {
			const auto &g = grainRows[i];
			std::printf( "    {\"clients\": %d, \"grain\": %u, \"filter_p50_us\": %.2f, \"filter_p95_us\": %.2f}%s\n",
				g.clients, g.grain, g.filterP50Us, g.filterP95Us,
				( i + 1 < grainRows.size() ) ? "," : "" );
		}
		std::printf( "  ]\n}\n" );
		return 0;
	}

	std::printf( "JOB-08 Server Visibility Batch Crossover Benchmark (CPUs=%u)\n", Jobs_DetectAvailableCpus() );
	std::printf( "%-4s %-5s | %8s %8s | %6s %6s | %7s %7s %7s %7s %7s | %7s %7s %7s | %6s %6s %6s\n",
		"Cli", "Ents", "SerDir", "SerMar", "Copy", "Merge",
		"Filt0w", "Filt1w", "Filt2w", "Filt4w", "Filt8w",
		"Tot0w", "Tot4w", "Tot8w", "4w/Dir", "4w/Mar", "4wFilt" );
	std::printf( "------------------------------------------------------------------------------------------------------------------------------------------\n" );
	for ( const auto &r : rows ) {
		const double spDirect4w = r.totalP50[3] > 0.0 ? ( r.serialDirectP50 / r.totalP50[3] ) : 0.0;
		const double spMarshal4w = r.totalP50[3] > 0.0 ? ( r.serialMarshalP50 / r.totalP50[3] ) : 0.0;
		const double spFilter4w = r.filterP50[3] > 0.0 ? ( r.filterP50[0] / r.filterP50[3] ) : 0.0;
		std::printf( "%-4d %-5d | %8.2f %8.2f | %6.2f %6.2f | %7.2f %7.2f %7.2f %7.2f %7.2f | %7.2f %7.2f %7.2f | %5.2fx %5.2fx %5.2fx\n",
			r.clients, r.entities, r.serialDirectP50, r.serialMarshalP50, r.copyP50, r.mergeP50,
			r.filterP50[0], r.filterP50[1], r.filterP50[2], r.filterP50[3], r.filterP50[4],
			r.totalP50[0], r.totalP50[3], r.totalP50[4],
			spDirect4w, spMarshal4w, spFilter4w );
	}
	std::printf( "\nGrain sweep (4 workers, 512 entities):\n" );
	for ( const auto &g : grainRows ) {
		std::printf( "  clients=%-2d grain=%-4u filter_p50=%.2f us filter_p95=%.2f us\n",
			g.clients, g.grain, g.filterP50Us, g.filterP95Us );
	}
	return 0;
}

} // namespace

int main( int argc, char **argv )
{
	for ( int i = 1; i < argc; ++i ) {
		if ( std::strcmp( argv[i], "--bench" ) == 0 ) {
			return RunBenchmark( false );
		}
		if ( std::strcmp( argv[i], "--bench-json" ) == 0 ) {
			return RunBenchmark( true );
		}
	}

	g_threadViolations.store( 0, std::memory_order_relaxed );

	TestClientScalingAcrossWorkers();
	TestQLGameQueriesAndNoSkippedCallbacks();
	TestPortalHeavyAndRecursiveChains();
	TestWolfETCallbacksVisdummyAndMutatingExclusion();
	TestAll16ProfilesAndSPUntouched();
	TestEdgeCasesErrorsRateLimitsAndOverflowQuirk();
	TestReversedCompletionScopeCancelFailureAndGuardBytes();

	Jobs_Shutdown();

	TEST_CHECK( g_threadViolations.load( std::memory_order_relaxed ) == 0 );
	std::printf( "fntech3_sv_vis_batch_tests: ALL PASSED (0 thread guard violations)\n" );
	return 0;
}
