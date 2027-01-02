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
// cmodel.c -- model loading

#include "cm_local.h"
#include "profile.h"
#ifndef BSPC
#include "jobs.h"
#endif
#include "cm_patch.h"
#include "cm_game_contract.h"
#include "bsp_rbsp.h"
#include "bsp_fakk.h"
#include "cm_mohaa_terrain.h"
#include "cm_mohaa_lights.h"
#include "cm_mohaa_fence.h"
#include "bsp_v43.h"
#include "bsp_q3test.h"
#include "ql_bsp.h"

#ifdef BSPC

#include "../bspc/l_qfiles.h"

void SetPlaneSignbits( cplane_t *out ) {
	int	bits, j;

	// for fast box on planeside test
	bits = 0;
	for ( j = 0; j < 3; j++) {
		if ( out->normal[j] < 0 ) {
			bits |= 1<<j;
		}
	}
	out->signbits = bits;
}
#endif //BSPC

// to allow boxes to be treated as brush models, we allocate
// some extra indexes along with those needed by the map
#define	BOX_BRUSHES		1
#define	BOX_SIDES		6
#define	BOX_LEAFS		2
#define	BOX_PLANES		12

#define	LL(x) x=LittleLong(x)


clipMap_t	cm;
int			c_pointcontents;
int			c_traces, c_brush_traces, c_patch_traces;


static byte *cmod_base;

#ifndef BSPC
cvar_t		*cm_noAreas;
cvar_t		*cm_noCurves;
cvar_t		*cm_playerCurveClip;
cvar_t		*cm_curveClipHack;
#endif

static cmodel_t box_model;
static cplane_t *box_planes;
static cbrush_t *box_brush;



static void	CM_InitBoxHull (void);
void	CM_FloodAreaConnections (void);


/*
===============================================================================

					MAP LOADING

===============================================================================
*/

/*
=================
CMod_LoadShaders
=================
*/
static void CMod_LoadShaders( const lump_t *l ) {
	dshader_t	*in, *out;
	int			i, count;

	in = (void *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in)) {
		Com_Error (ERR_DROP, "%s: funny lump size", __func__ );
	}

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error (ERR_DROP, "%s: map with no shaders", __func__ );

	cm.shaders = Hunk_Alloc( count * sizeof( *cm.shaders ), h_high );
	cm.numShaders = count;

	Com_Memcpy( cm.shaders, in, count * sizeof( *cm.shaders ) );

	out = cm.shaders;
	for ( i = 0; i < count; i++, in++, out++ ) {
		out->contentFlags = LittleLong( out->contentFlags );
		out->surfaceFlags = LittleLong( out->surfaceFlags );
	}
}


/*
=================
CMod_LoadSubmodels

`surfs` is the surface lump, whose records an inline model's surfaces number.
=================
*/
static void CMod_LoadSubmodels( const lump_t *l, const lump_t *surfs ) {
	dmodel_t	*in;
	cmodel_t	*out;
	int			i, j, count;
	int			*indexes;
	const int	numSurfaces = surfs->filelen / (int)sizeof( dsurface_t );

	in = (void *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no models", __func__ );

	/* Inline geometry must not alias the two reserved temporary hulls. */
	if ( count > CM_ModelHandleLimit() - 2 )
		Com_Error( ERR_DROP, "%s: inline models overlap reserved hull handles", __func__ );
	cm.cmodels = Hunk_Alloc( count * sizeof( *cm.cmodels ), h_high );
	cm.numSubModels = count;
	
	for ( i=0 ; i<count ; i++, in++)
	{
		out = &cm.cmodels[i];

		for (j=0 ; j<3 ; j++)
		{	// spread the mins / maxs by a pixel
			out->mins[j] = LittleFloat (in->mins[j]) - 1;
			out->maxs[j] = LittleFloat (in->maxs[j]) + 1;
		}

		if ( i == 0 ) {
			continue;	// world model doesn't need other info
		}

		// its brushes and surfaces must be the map's own, before their
		// counts size the allocations below
		if ( !BSP_RangeInside( LittleLong( in->firstBrush ), LittleLong( in->numBrushes ), cm.numBrushes )
			|| !BSP_RangeInside( LittleLong( in->firstSurface ), LittleLong( in->numSurfaces ), numSurfaces ) ) {
			Com_Error( ERR_DROP, "%s: model %i has a bad brush or surface range", __func__, i );
		}

		// make a "leaf" just to hold the model's brushes and surfaces
		out->leaf.numLeafBrushes = LittleLong( in->numBrushes );
		indexes = Hunk_Alloc( out->leaf.numLeafBrushes * 4, h_high );
		out->leaf.firstLeafBrush = indexes - cm.leafbrushes;
		for ( j = 0 ; j < out->leaf.numLeafBrushes ; j++ ) {
			indexes[j] = LittleLong( in->firstBrush ) + j;
		}

		out->leaf.numLeafSurfaces = LittleLong( in->numSurfaces );
		indexes = Hunk_Alloc( out->leaf.numLeafSurfaces * 4, h_high );
		out->leaf.firstLeafSurface = indexes - cm.leafsurfaces;
		for ( j = 0 ; j < out->leaf.numLeafSurfaces ; j++ ) {
			indexes[j] = LittleLong( in->firstSurface ) + j;
		}
	}
}


/*
=================
CMod_LoadNodes

=================
*/
static void CMod_LoadNodes( const lump_t *l ) {
	dnode_t	*in;
	int		child, node;
	cNode_t	*out;
	int		i, j, count;
	void	*scratch;
	bspTreeFault_t	fault;

	in = (dnode_t *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map has no nodes", __func__ );

	cm.nodes = Hunk_Alloc( count * sizeof( *cm.nodes ), h_high );
	cm.numNodes = count;

	out = cm.nodes;

	for ( i = 0; i < count; i++, out++, in++ )
	{
		// every trace and point test follows these without a check
		if ( !BSP_IndexInside( LittleLong( in->planeNum ), cm.numPlanes ) ) {
			Com_Error( ERR_DROP, "%s: node %i has a bad plane", __func__, i );
		}
		out->plane = cm.planes + LittleLong( in->planeNum );
		for ( j = 0; j < 2; j++ )
		{
			child = LittleLong( in->children[j] );
			if ( !BSP_ChildInside( child, count, cm.numLeafs ) ) {
				Com_Error( ERR_DROP, "%s: node %i has a bad child", __func__, i );
			}
			out->children[j] = child;
		}
	}

	// and every descent of them from node 0 must end
	scratch = Hunk_AllocateTempMemory( BSP_NodeTreeScratchSize( count ) );
	fault = BSP_NodeTreeFault( (const dnode_t *)( cmod_base + l->fileofs ), count, cm.numLeafs, scratch,
		&node, &child );
	Hunk_FreeTempMemory( scratch );
	if ( fault != BSP_TREE_VALID ) {
		Com_Error( ERR_DROP, "%s: child %i of node %i %s", __func__, child, node, BSP_NodeTreeFaultText( fault ) );
	}
}

/*
=================
CM_BoundBrush

=================
*/
static void CM_BoundBrush( cbrush_t *b ) {
	b->bounds[0][0] = -b->sides[0].plane->dist;
	b->bounds[1][0] = b->sides[1].plane->dist;

	b->bounds[0][1] = -b->sides[2].plane->dist;
	b->bounds[1][1] = b->sides[3].plane->dist;

	b->bounds[0][2] = -b->sides[4].plane->dist;
	b->bounds[1][2] = b->sides[5].plane->dist;
}


/*
=================
CMod_LoadBrushes

=================
*/
static void CMod_LoadBrushes( const lump_t *l ) {
	dbrush_t	*in;
	cbrush_t	*out;
	int			i, count;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.brushes = Hunk_Alloc( ( BOX_BRUSHES + count ) * sizeof( *cm.brushes ), h_high );
	cm.numBrushes = count;

	out = cm.brushes;

	for ( i = 0; i < count; i++, out++, in++ ) {
		// its sides must be the map's own, and so must the six axial ones
		// CM_BoundBrush reads, even of a brush that claims fewer
		if ( !BSP_RangeInside( LittleLong( in->firstSide ), LittleLong( in->numSides ), cm.numBrushSides )
			|| !BSP_RangeInside( LittleLong( in->firstSide ), 6, cm.numBrushSides ) ) {
			Com_Error( ERR_DROP, "%s: brush %i has a bad side range", __func__, i );
		}
		out->sides = cm.brushsides + LittleLong( in->firstSide );
		out->numsides = LittleLong( in->numSides );

		out->shaderNum = LittleLong( in->shaderNum );
		if ( out->shaderNum < 0 || out->shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, out->shaderNum );
		}
		out->contents = cm.shaders[out->shaderNum].contentFlags;

		CM_BoundBrush( out );
	}

}


/*
=================
CMod_LoadLeafs
=================
*/
static void CMod_LoadLeafs( const lump_t *l )
{
	int			i;
	cLeaf_t		*out;
	dleaf_t 	*in;
	int			count;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no leafs", __func__ );

	cm.leafs = Hunk_Alloc( ( BOX_LEAFS + count ) * sizeof( *cm.leafs ), h_high );
	cm.numLeafs = count;

	out = cm.leafs;
	for ( i = 0; i < count; i++, in++, out++ )
	{
		out->cluster = LittleLong( in->cluster );
		out->area = LittleLong( in->area );
		out->firstLeafBrush = LittleLong( in->firstLeafBrush );
		out->numLeafBrushes = LittleLong( in->numLeafBrushes );
		out->firstLeafSurface = LittleLong( in->firstLeafSurface );
		out->numLeafSurfaces = LittleLong( in->numLeafSurfaces );

		// the areas size the portal table below and the area bits a snapshot
		// carries, and a snapshot reads its PVS row by an entity's cluster
		if ( !BSP_LeafAreaValid( out->area ) || !BSP_LeafClusterValid( out->cluster ) ) {
			Com_Error( ERR_DROP, "%s: leaf %i has a bad area or cluster", __func__, i );
		}

		if ( out->cluster >= cm.numClusters )
			cm.numClusters = out->cluster + 1;
		if ( out->area >= cm.numAreas )
			cm.numAreas = out->area + 1;
	}

	cm.areas = Hunk_Alloc( cm.numAreas * sizeof( *cm.areas ), h_high );
	cm.areaPortals = Hunk_Alloc( cm.numAreas * cm.numAreas * sizeof( *cm.areaPortals ), h_high );
}


/*
=================
CMod_LoadPlanes
=================
*/
static void CMod_LoadPlanes( const lump_t *l )
{
	int			i, j;
	cplane_t	*out;
	dplane_t 	*in;
	int			count;
	int			bits;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no planes", __func__ );

	cm.planes = Hunk_Alloc( ( BOX_PLANES + count ) * sizeof( *cm.planes ), h_high );
	cm.numPlanes = count;

	out = cm.planes;

	for ( i = 0; i < count; i++, in++, out++ )
	{
		bits = 0;
		for ( j = 0; j < 3; j++ )
		{
			out->normal[j] = LittleFloat( in->normal[j] );
			if ( out->normal[j] < 0 )
				bits |= 1<<j;
		}

		out->dist = LittleFloat( in->dist );
		out->type = PlaneTypeForNormal( out->normal );
		out->signbits = bits;
	}
}


/*
=================
CMod_LoadLeafBrushes
=================
*/
static void CMod_LoadLeafBrushes( const lump_t *l )
{
	int i;
	int *out;
	int *in;
	int count;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.leafbrushes = Hunk_Alloc( (count + BOX_BRUSHES) * sizeof( *cm.leafbrushes ), h_high );
	cm.numLeafBrushes = count;

	out = cm.leafbrushes;

	for ( i = 0; i < count; i++, in++, out++ ) {
		*out = LittleLong( *in );
	}

	// each leaf's list must lie inside this one; the brushes the list names
	// are checked once they are loaded (CMod_CheckLeafBrushes)
	for ( i = 0; i < cm.numLeafs; i++ ) {
		if ( !BSP_RangeInside( cm.leafs[i].firstLeafBrush, cm.leafs[i].numLeafBrushes, count ) ) {
			Com_Error( ERR_DROP, "%s: leaf %i has a bad leaf brush range", __func__, i );
		}
	}
}


/*
=================
CMod_LoadLeafSurfaces

`surfs` is the surface lump, whose records the leaf surfaces number.
=================
*/
static void CMod_LoadLeafSurfaces( const lump_t *l, const lump_t *surfs )
{
	int i;
	int *out;
	int *in;
	int count;
	const int numSurfaces = surfs->filelen / (int)sizeof( dsurface_t );

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.leafsurfaces = Hunk_Alloc( count * sizeof( *cm.leafsurfaces ), h_high );
	cm.numLeafSurfaces = count;

	out = cm.leafsurfaces;

	for ( i = 0; i < count; i++, in++, out++ ) {
		*out = LittleLong( *in );
		// a trace takes each one as an index into cm.surfaces
		if ( !BSP_IndexInside( *out, numSurfaces ) ) {
			Com_Error( ERR_DROP, "%s: leaf surface %i names a bad surface", __func__, i );
		}
	}

	for ( i = 0; i < cm.numLeafs; i++ ) {
		if ( !BSP_RangeInside( cm.leafs[i].firstLeafSurface, cm.leafs[i].numLeafSurfaces, count ) ) {
			Com_Error( ERR_DROP, "%s: leaf %i has a bad leaf surface range", __func__, i );
		}
	}
}


/*
=================
CMod_CheckLeafBrushes
=================
*/
static void CMod_CheckLeafBrushes( void )
{
	int	i;

	for ( i = 0; i < cm.numLeafBrushes; i++ ) {
		if ( cm.leafbrushes[ i ] < 0 || cm.leafbrushes[ i ] >= cm.numBrushes ) {
			Com_DPrintf( S_COLOR_YELLOW "[%i] invalid leaf brush %08x\n", i, cm.leafbrushes[i] );
			cm.leafbrushes[ i ] = 0;
		}
	}
}


/*
=================
CMod_LoadBrushSides
=================
*/
static void CMod_LoadBrushSides( const lump_t *l )
{
	int				i;
	cbrushside_t	*out;
	dbrushside_t	*in;
	int				count;
	int				num;

	in = (dbrushside_t *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) ) {
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );
	}
	count = l->filelen / sizeof(*in);

	cm.brushsides = Hunk_Alloc( ( BOX_SIDES + count ) * sizeof( *cm.brushsides ), h_high );
	cm.numBrushSides = count;

	out = cm.brushsides;

	for ( i= 0; i < count; i++, in++, out++ ) {
		num = LittleLong( in->planeNum );
		if ( !BSP_IndexInside( num, cm.numPlanes ) ) {
			Com_Error( ERR_DROP, "%s: brush side %i has a bad plane", __func__, i );
		}
		out->plane = &cm.planes[num];
		out->shaderNum = LittleLong( in->shaderNum );
		if ( out->shaderNum < 0 || out->shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, out->shaderNum );
		}
		out->surfaceFlags = cm.shaders[out->shaderNum].surfaceFlags;
	}
}


/*
=================
CMod_LoadEntityString
=================
*/
static comGameId_t CMod_ActiveGameId( void ) {
#ifdef BSPC
	/* Standalone map tools do not activate an engine runtime profile. */
	return COM_GAME_AUTO;
#else
	const comGameProfile_t *gameProfile = Com_GameProfile();

	return gameProfile ? gameProfile->id : COM_GAME_AUTO;
#endif
}

static void CMod_ParseMapTime( void ) {
	const char *p = cm.entityString;
	char key[MAX_TOKEN_CHARS];
	qboolean inWorld = qfalse;

	cm.mapTime[0] = '\0';
	if ( !p ) {
		return;
	}
	for ( ;; ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] ) {
			break;
		}
		if ( token[0] == '{' ) {
			if ( inWorld ) {
				break;
			}
			inWorld = qtrue;
			continue;
		}
		if ( token[0] == '}' ) {
			break;
		}
		if ( !inWorld ) {
			break;
		}
		Q_strncpyz( key, token, sizeof( key ) );
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] || token[0] == '}' ) {
			break;
		}
		if ( !strcmp( key, "map_time" ) ) {
			Q_strncpyz( cm.mapTime, token, sizeof( cm.mapTime ) );
			break;
		}
	}
}

static void CMod_LoadEntityString( const lump_t *l ) {
	cm.entityString = Hunk_Alloc( l->filelen + 1, h_high );
	cm.numEntityChars = CM_CopyEntityStringForGame( CMod_ActiveGameId(),
		(const char *)( cmod_base + l->fileofs ), l->filelen,
		cm.entityString );
	CMod_ParseMapTime();
}


/*
=================
CMod_LoadVisibility
=================
*/
#define	VIS_HEADER	8

// "everything is visible" fallback: used both for maps that ship no VIS lump at
// all and as the degraded state for a lump whose cluster table does not agree
// with the payload we were actually given. Keeps the cluster count derived from
// the leafs rather than the one the file advertises.
static void CMod_SetFullVisibility( void ) {
	cm.vised = qfalse;
	cm.clusterBytes = ( cm.numClusters + 31 ) & ~31;
	cm.visibility = Hunk_Alloc( cm.clusterBytes, h_high );
	Com_Memset( cm.visibility, 255, cm.clusterBytes );
}

static void CMod_LoadVisibility( const lump_t *l ) {
	int		len;
	int		numClusters, clusterBytes;
	byte	*buf;

	len = l->filelen;
	if ( len < VIS_HEADER ) {
		// a partial header would make the payload length below go negative and
		// wrap when it reaches Com_Memcpy()'s size_t parameter
		if ( len != 0 ) {
			Com_Error( ERR_DROP, "%s: truncated visibility lump (%i bytes)", __func__, len );
		}
		CMod_SetFullVisibility();
		return;
	}
	buf = cmod_base + l->fileofs;

	numClusters = LittleLong( ((int *)buf)[0] );
	clusterBytes = LittleLong( ((int *)buf)[1] );

	// CM_ClusterPVS() hands out cm.visibility + cluster * cm.clusterBytes without
	// consulting the allocation size, so the advertised table has to fit inside
	// the payload. Compare by division: numClusters * clusterBytes would itself
	// overflow on the 32-bit target and let the bad case through. A snapshot
	// then reads a row by each entity's leaf cluster, so the table must have a
	// row for every cluster the leafs name and a bit in each row for each.
	if ( numClusters < 0 || clusterBytes <= 0
		|| numClusters > ( len - VIS_HEADER ) / clusterBytes
		|| numClusters < cm.numClusters
		|| clusterBytes < ( numClusters >> 3 ) + ( ( numClusters & 7 ) != 0 ) ) {
		CMod_SetFullVisibility();
		return;
	}

	cm.vised = qtrue;
	cm.numClusters = numClusters;
	cm.clusterBytes = clusterBytes;
	cm.visibility = Hunk_Alloc( len, h_high );
	Com_Memcpy (cm.visibility, buf + VIS_HEADER, len - VIS_HEADER );
}

//==================================================================


/*
=================
CMod_LoadPatches

`subdivisions` is each shader's subdivision count when the map carries one --
an Alice, F.A.K.K.2 or Medal of Honor map -- and NULL for every other map.
Those engines build no collision for a patch whose shader is neither solid
nor a clip, and subdivide the rest by their shader's own count (see
bsp_fakk.h; Medal of Honor's MASK_CLICK is the same five bits).
=================
*/
#define	MAX_PATCH_VERTS		1024
static void CMod_LoadPatches( const lump_t *surfs, const lump_t *verts,
	const int32_t *shaderSubdivisions, int numShaderSubdivisions ) {
	drawVert_t	*dv, *dv_p;
	dsurface_t	*in;
	int			count;
	int			i, j;
	int			c;
	cPatch_t	*patch;
	vec3_t		points[MAX_PATCH_VERTS];
	int			width, height;
	int			shaderNum;
	int			firstVert;
	int			numDrawVerts;
	int			subdivisions;

	in = (void *)(cmod_base + surfs->fileofs);
	if (surfs->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	cm.numSurfaces = count = surfs->filelen / sizeof(*in);
	cm.surfaces = Hunk_Alloc( cm.numSurfaces * sizeof( cm.surfaces[0] ), h_high );

	dv = (void *)(cmod_base + verts->fileofs);
	if (verts->filelen % sizeof(*dv))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	numDrawVerts = verts->filelen / sizeof(*dv);

	// scan through all the surfaces, but only load patches,
	// not planar faces
	for ( i = 0 ; i < count ; i++, in++ ) {
		if ( LittleLong( in->surfaceType ) != MST_PATCH ) {
			continue;		// ignore other surfaces
		}

		shaderNum = LittleLong( in->shaderNum );
		if ( shaderNum < 0 || shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, shaderNum );
		}
		// FIXME: check for non-colliding patches
		// (Alice's engine does: alice.exe 0x004306a1..0x004306bc)
		if ( shaderSubdivisions && !( cm.shaders[shaderNum].contentFlags & FAKK_PATCH_COLLISION_CONTENTS ) ) {
			continue;
		}

		cm.surfaces[ i ] = patch = Hunk_Alloc( sizeof( *patch ), h_high );

		// load the full drawverts onto the stack
		width = LittleLong( in->patchWidth );
		height = LittleLong( in->patchHeight );
		c = width * height;
		if ( c > MAX_PATCH_VERTS ) {
			Com_Error( ERR_DROP, "%s: MAX_PATCH_VERTS", __func__ );
		}

		// the c < 0 term catches a width/height pair whose product overflows into
		// a small positive value; MAX_PATCH_VERTS alone lets that through
		firstVert = LittleLong( in->firstVert );
		if ( c < 0 || firstVert < 0 || firstVert > numDrawVerts || c > numDrawVerts - firstVert ) {
			Com_Error( ERR_DROP, "%s: bad patch vertex range", __func__ );
		}

		dv_p = dv + firstVert;
		for ( j = 0 ; j < c ; j++, dv_p++ ) {
			points[j][0] = LittleFloat( dv_p->xyz[0] );
			points[j][1] = LittleFloat( dv_p->xyz[1] );
			points[j][2] = LittleFloat( dv_p->xyz[2] );
		}

		patch->contents = cm.shaders[shaderNum].contentFlags;
		patch->surfaceFlags = cm.shaders[shaderNum].surfaceFlags;
		patch->shaderNum = shaderNum;

		subdivisions = SUBDIVIDE_DISTANCE;
		if ( shaderSubdivisions ) {
			// alice.exe 0x00430780..0x0043078c
			subdivisions = shaderNum < numShaderSubdivisions ? shaderSubdivisions[shaderNum] : 0;
			if ( subdivisions < FAKK_PATCH_MIN_SUBDIVISIONS ) {
				subdivisions = FAKK_PATCH_MIN_SUBDIVISIONS;
			}
		}

		// create the internal facet structure
		patch->pc = CM_GeneratePatchCollide( width, height, points, (float)subdivisions );
	}
}

//==================================================================


#if 0
static uint32_t CM_LumpChecksum( const lump_t *lump ) {
	return LittleLong( Com_BlockChecksum( cmod_base + lump->fileofs, lump->filelen ) );
}


static uint32_t CM_Checksum( const dheader_t *header ) {
	uint32_t checksums[11];

	checksums[0] = CM_LumpChecksum( &header->lumps[LUMP_SHADERS] );
	checksums[1] = CM_LumpChecksum( &header->lumps[LUMP_LEAFS] );
	checksums[2] = CM_LumpChecksum( &header->lumps[LUMP_LEAFBRUSHES] );
	checksums[3] = CM_LumpChecksum( &header->lumps[LUMP_LEAFSURFACES] );
	checksums[4] = CM_LumpChecksum( &header->lumps[LUMP_PLANES] );
	checksums[5] = CM_LumpChecksum( &header->lumps[LUMP_BRUSHSIDES] );
	checksums[6] = CM_LumpChecksum( &header->lumps[LUMP_BRUSHES] );
	checksums[7] = CM_LumpChecksum( &header->lumps[LUMP_MODELS] );
	checksums[8] = CM_LumpChecksum( &header->lumps[LUMP_NODES] );
	checksums[9] = CM_LumpChecksum( &header->lumps[LUMP_SURFACES] );
	checksums[10] = CM_LumpChecksum( &header->lumps[LUMP_DRAWVERTS] );

	return LittleLong( Com_BlockChecksum( checksums, ARRAY_LEN( checksums ) * 4 ) );
}
#endif

/*
=================
CMod_LoadMOHAATerrain

Medal of Honor's LOD terrain: one collision patch per terrain record, and each
leaf's range of references into them. Every index is bounded before use; a
map whose references leave their tables is refused rather than traced.
=================
*/
static void CMod_LoadMOHAATerrain( const mohaa_translation_t *translation ) {
	int i;

	cm.numTerrain = 0;
	cm.terrain = NULL;
	cm.numLeafTerrains = 0;
	cm.leafterrains = NULL;
	if ( !translation || !translation->numTerrain ) {
		return;
	}

	CM_MOHAA_PrepareTerrainCollide();

	cm.numTerrain = translation->numTerrain;
	cm.terrain = Hunk_Alloc( cm.numTerrain * sizeof( cm.terrain[0] ), h_high );
	for ( i = 0; i < cm.numTerrain; i++ ) {
		const dterrainPatchMOHAA_t *patch = &translation->terrain[i];
		const int shaderNum = (uint16_t)LittleShort( patch->iShader );

		if ( shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: terrain patch %i has bad shader %i", __func__, i, shaderNum );
		}
		CM_MOHAA_GenerateTerrainCollide( patch, &cm.terrain[i].tc );
		cm.terrain[i].contents = cm.shaders[shaderNum].contentFlags;
		cm.terrain[i].surfaceFlags = cm.shaders[shaderNum].surfaceFlags;
		cm.terrain[i].shaderNum = shaderNum;
	}

	cm.numLeafTerrains = translation->numTerrainIndexes;
	cm.leafterrains = Hunk_Alloc( ( cm.numLeafTerrains ? cm.numLeafTerrains : 1 ) * sizeof( cm.leafterrains[0] ), h_high );
	for ( i = 0; i < cm.numLeafTerrains; i++ ) {
		const int index = (int16_t)LittleShort( translation->terrainIndexes[i] );

		if ( index < 0 || index >= cm.numTerrain ) {
			Com_Error( ERR_DROP, "%s: terrain index %i names patch %i of %i", __func__, i, index, cm.numTerrain );
		}
		cm.leafterrains[i] = &cm.terrain[index];
	}

	for ( i = 0; i < cm.numLeafs && i < translation->numLeafs; i++ ) {
		const int first = translation->leafTerrain[i * 2];
		const int count = translation->leafTerrain[i * 2 + 1];

		if ( count < 0 || first < 0 || first > cm.numLeafTerrains || count > cm.numLeafTerrains - first ) {
			Com_Error( ERR_DROP, "%s: leaf %i has a bad terrain range", __func__, i );
		}
		cm.leafs[i].firstLeafTerrain = first;
		cm.leafs[i].numLeafTerrains = count;
	}
}

#ifndef BSPC
/*
=================
CM_Q3TestCurveRules

What Q3Test's curves hand a trace, by release. 1.02 to 1.05's patches carry
their contents and flags from the translation (bsp_q3test.h); 1.06 and 1.07
read a patch's surface flags from its shader's contents as well (1.06
CMod_LoadPatches 0x00409cf0), which 1.08 corrected (0x0040a690). A sweep that
hits a curve takes its contents too only from 1.06 (1.02 0x0040d270, 1.06
0x0040e2d0), and a start found inside one never does (docs/fntech3/Q3TEST.md).
No release's brush sweep writes the contents when it starts and ends inside
the brush, only the solid flags and fraction (CM_TraceThroughBrush, 1.02
0x0040d494..0x0040d4a9, 1.05 0x0040dc64..0x0040dc79, 1.08
0x0040eeb4..0x0040eec9); its position test does.
=================
*/
static void CM_Q3TestCurveRules( void ) {
	const q3testRelease_t *release = Com_Q3TestRelease();
	const q3testReleaseId_t id = release ? release->id : Q3TEST_RELEASE_NONE;
	int i;

	cm.curveHitKeepsContents = id <= Q3TEST_RELEASE_1_05 ? qtrue : qfalse;
	cm.curveInsideKeepsContents = qtrue;
	cm.brushSolidKeepsContents = qtrue;
	if ( id == Q3TEST_RELEASE_1_06 || id == Q3TEST_RELEASE_1_07 ) {
		for ( i = 0; i < cm.numSurfaces; i++ ) {
			if ( cm.surfaces[i] ) {
				cm.surfaces[i]->surfaceFlags = cm.surfaces[i]->contents;
			}
		}
	}
}
#endif

static void *CM_BSP43Alloc( int size ) {
	return Z_Malloc( size );
}

static void CM_BSP43Free( void *ptr ) {
	Z_Free( ptr );
}

/*
A translated BSP image lives in the zone while the loaders below read it.
Any of them can leave through Com_Error( ERR_DROP ), which unwinds past the
release at the end of CM_LoadMap, so the image is tracked here and a stale one
is released by the next load.
*/
static void *cm_translatedMap;

static void CM_FreeTranslatedMap( void ) {
	if ( cm_translatedMap ) {
		Z_Free( cm_translatedMap );
		cm_translatedMap = NULL;
	}
}

#ifndef BSPC
static byte cm_emptyStreamLump[1];
static void *cm_streamBufA;
static void *cm_streamBufB;

static void CM_FreeStreamBuffers( void ) {
	if ( cm_streamBufA ) {
		free( cm_streamBufA );
		cm_streamBufA = NULL;
	}
	if ( cm_streamBufB ) {
		free( cm_streamBufB );
		cm_streamBufB = NULL;
	}
}

static lump_t CM_ReadStreamLump( void *stream, const lump_t *src, const char *mapName ) {
	lump_t local;

	if ( cm_streamBufA ) {
		free( cm_streamBufA );
		cm_streamBufA = NULL;
	}
	local.fileofs = 0;
	local.filelen = src->filelen;
	if ( src->filelen == 0 ) {
		cmod_base = cm_emptyStreamLump;
		return local;
	}
	cm_streamBufA = malloc( (size_t)src->filelen );
	if ( !cm_streamBufA ) {
		Com_Error( ERR_DROP, "CM_LoadMap: out of memory reading %i-byte lump from %s",
			src->filelen, mapName );
	}
	if ( !FS_ReadTempStreamAt( stream, src->fileofs, cm_streamBufA, src->filelen ) ) {
		Com_Error( ERR_DROP, "CM_LoadMap: failed to read lump from %s", mapName );
	}
	cmod_base = (byte *)cm_streamBufA;
	return local;
}

static void CMod_LoadPlanesStreamed( void *stream, const lump_t *l, const char *mapName ) {
	const int chunkRecords = ( 1024 * 1024 ) / (int)sizeof( dplane_t );
	int count, loaded = 0;
	cplane_t *out;

	if ( l->filelen % sizeof( dplane_t ) ) {
		Com_Error( ERR_DROP, "CMod_LoadPlanes: funny lump size" );
	}
	count = l->filelen / (int)sizeof( dplane_t );
	if ( count < 1 ) {
		Com_Error( ERR_DROP, "CMod_LoadPlanes: map with no planes" );
	}

	cm.planes = Hunk_Alloc( ( BOX_PLANES + count ) * sizeof( *cm.planes ), h_high );
	cm.numPlanes = count;
	out = cm.planes;

	CM_FreeStreamBuffers();
	cm_streamBufA = malloc( (size_t)chunkRecords * sizeof( dplane_t ) );
	if ( !cm_streamBufA ) {
		Com_Error( ERR_DROP, "CM_LoadMap: out of memory streaming planes from %s", mapName );
	}

	while ( loaded < count ) {
		int batch = count - loaded;
		const dplane_t *in;
		int i, j;

		if ( batch > chunkRecords ) {
			batch = chunkRecords;
		}
		if ( !FS_ReadTempStreamAt( stream, l->fileofs + loaded * (int)sizeof( dplane_t ),
			cm_streamBufA, batch * (int)sizeof( dplane_t ) ) ) {
			Com_Error( ERR_DROP, "CM_LoadMap: failed to read planes from %s", mapName );
		}
		in = (const dplane_t *)cm_streamBufA;
		for ( i = 0; i < batch; i++, in++, out++ ) {
			int bits = 0;
			for ( j = 0; j < 3; j++ ) {
				out->normal[j] = LittleFloat( in->normal[j] );
				if ( out->normal[j] < 0 ) {
					bits |= 1 << j;
				}
			}
			out->dist = LittleFloat( in->dist );
			out->type = PlaneTypeForNormal( out->normal );
			out->signbits = (byte)bits;
		}
		loaded += batch;
	}

	CM_FreeStreamBuffers();
}

static void CMod_LoadBrushSidesStreamed( void *stream, const lump_t *l, const char *mapName ) {
	const int chunkRecords = ( 1024 * 1024 ) / (int)sizeof( dbrushside_t );
	int count, loaded = 0;
	cbrushside_t *out;

	if ( l->filelen % sizeof( dbrushside_t ) ) {
		Com_Error( ERR_DROP, "CMod_LoadBrushSides: funny lump size" );
	}
	count = l->filelen / (int)sizeof( dbrushside_t );

	cm.brushsides = Hunk_Alloc( ( BOX_SIDES + count ) * sizeof( *cm.brushsides ), h_high );
	cm.numBrushSides = count;
	out = cm.brushsides;

	if ( count == 0 ) {
		return;
	}

	CM_FreeStreamBuffers();
	cm_streamBufA = malloc( (size_t)chunkRecords * sizeof( dbrushside_t ) );
	if ( !cm_streamBufA ) {
		Com_Error( ERR_DROP, "CM_LoadMap: out of memory streaming brush sides from %s", mapName );
	}

	while ( loaded < count ) {
		int batch = count - loaded;
		const dbrushside_t *in;
		int i;

		if ( batch > chunkRecords ) {
			batch = chunkRecords;
		}
		if ( !FS_ReadTempStreamAt( stream, l->fileofs + loaded * (int)sizeof( dbrushside_t ),
			cm_streamBufA, batch * (int)sizeof( dbrushside_t ) ) ) {
			Com_Error( ERR_DROP, "CM_LoadMap: failed to read brush sides from %s", mapName );
		}
		in = (const dbrushside_t *)cm_streamBufA;
		for ( i = 0; i < batch; i++, in++, out++ ) {
			const int num = LittleLong( in->planeNum );
			if ( !BSP_IndexInside( num, cm.numPlanes ) ) {
				Com_Error( ERR_DROP, "CMod_LoadBrushSides: brush side %i has a bad plane", loaded + i );
			}
			out->plane = &cm.planes[num];
			out->shaderNum = LittleLong( in->shaderNum );
			if ( out->shaderNum < 0 || out->shaderNum >= cm.numShaders ) {
				Com_Error( ERR_DROP, "CMod_LoadBrushSides: bad shaderNum: %i", out->shaderNum );
			}
			out->surfaceFlags = cm.shaders[out->shaderNum].surfaceFlags;
		}
		loaded += batch;
	}

	CM_FreeStreamBuffers();
}

static void CMod_LoadPatchesStreamed( void *stream, const lump_t *surfs, const lump_t *verts, const char *mapName ) {
	lump_t localSurfs;
	const dsurface_t *in;
	const drawVert_t *dv_p;
	int count;
	int i, j;
	int c;
	cPatch_t *patch;
	vec3_t points[MAX_PATCH_VERTS];
	int width, height;
	int shaderNum;
	int firstVert;
	int numDrawVerts;

	if ( surfs->filelen % sizeof( *in ) ) {
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );
	}
	if ( verts->filelen % sizeof( drawVert_t ) ) {
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );
	}

	localSurfs = CM_ReadStreamLump( stream, surfs, mapName );
	in = (const dsurface_t *)( cmod_base + localSurfs.fileofs );
	cm.numSurfaces = count = localSurfs.filelen / (int)sizeof( *in );
	cm.surfaces = Hunk_Alloc( cm.numSurfaces * sizeof( cm.surfaces[0] ), h_high );
	numDrawVerts = verts->filelen / (int)sizeof( drawVert_t );

	for ( i = 0; i < count; i++, in++ ) {
		if ( LittleLong( in->surfaceType ) != MST_PATCH ) {
			continue;
		}

		shaderNum = LittleLong( in->shaderNum );
		if ( shaderNum < 0 || shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, shaderNum );
		}

		cm.surfaces[i] = patch = Hunk_Alloc( sizeof( *patch ), h_high );

		width = LittleLong( in->patchWidth );
		height = LittleLong( in->patchHeight );
		c = width * height;
		if ( c > MAX_PATCH_VERTS ) {
			Com_Error( ERR_DROP, "%s: MAX_PATCH_VERTS", __func__ );
		}

		firstVert = LittleLong( in->firstVert );
		if ( width < 0 || height < 0 || c < 0 || firstVert < 0
			|| firstVert > numDrawVerts || c > numDrawVerts - firstVert ) {
			Com_Error( ERR_DROP, "%s: bad patch vertex range", __func__ );
		}

		if ( c > 0 ) {
			if ( !cm_streamBufB ) {
				cm_streamBufB = malloc( MAX_PATCH_VERTS * sizeof( drawVert_t ) );
				if ( !cm_streamBufB ) {
					Com_Error( ERR_DROP, "%s: out of memory reading patch vertices for %s", __func__, mapName );
				}
			}
			if ( !FS_ReadTempStreamAt( stream, verts->fileofs + firstVert * (int)sizeof( drawVert_t ),
				cm_streamBufB, c * (int)sizeof( drawVert_t ) ) ) {
				Com_Error( ERR_DROP, "%s: failed to read patch vertices from %s", __func__, mapName );
			}
			dv_p = (const drawVert_t *)cm_streamBufB;
			for ( j = 0; j < c; j++, dv_p++ ) {
				points[j][0] = LittleFloat( dv_p->xyz[0] );
				points[j][1] = LittleFloat( dv_p->xyz[1] );
				points[j][2] = LittleFloat( dv_p->xyz[2] );
			}
		}

		patch->contents = cm.shaders[shaderNum].contentFlags;
		patch->surfaceFlags = cm.shaders[shaderNum].surfaceFlags;
		patch->shaderNum = shaderNum;
		patch->pc = CM_GeneratePatchCollide( width, height, points, (float)SUBDIVIDE_DISTANCE );
	}

	CM_FreeStreamBuffers();
	cmod_base = NULL;
}

static qboolean CM_LoadMapStreamed( const char *name, qboolean clientload, int *checksum ) {
	void *stream;
	int length = -1;
	unsigned int rawChecksum = 0;
	byte headerBytes[sizeof( dheader_t ) + sizeof( lump_t )];
	int headerReadLen;
	dheader_t header;
	lump_t localLump;
	lump_t qlAdvertisementsLump;
	comGameBspFormat_t bspFormat;
	int i;

	stream = FS_OpenLargeFileStream( name, FS_LARGE_FILE_STREAM_THRESHOLD, &length, &rawChecksum );
	if ( !stream ) {
		return qfalse;
	}

	if ( length < (int)sizeof( dheader_t ) ) {
		FS_CloseTempStream( stream );
		Com_Error( ERR_DROP, "CM_LoadMap: %s has truncated header", name );
	}

	headerReadLen = length >= (int)sizeof( headerBytes )
		? (int)sizeof( headerBytes )
		: (int)sizeof( dheader_t );
	if ( !FS_ReadTempStreamAt( stream, 0, headerBytes, headerReadLen ) ) {
		FS_CloseTempStream( stream );
		Com_Error( ERR_DROP, "CM_LoadMap: couldn't read header from %s", name );
	}

	bspFormat = Com_GameBspFormat( (int32_t)QLBSP_ReadLE32( headerBytes + 4 ) );
	if ( bspFormat == COM_GAME_BSP_UNSUPPORTED ) {
		FS_CloseTempStream( stream );
		Com_Error( ERR_DROP, "CM_LoadMap: %s has BSP version %i unsupported by the selected game",
			name, (int32_t)QLBSP_ReadLE32( headerBytes + 4 ) );
	}
	if ( bspFormat != COM_GAME_BSP_QUAKE3
		&& bspFormat != COM_GAME_BSP_QUAKELIVE
		&& bspFormat != COM_GAME_BSP_RTCW
		&& bspFormat != COM_GAME_BSP_WOLFET ) {
		FS_CloseTempStream( stream );
		return qfalse;
	}

	Com_Memcpy( &header, headerBytes, sizeof( header ) );
	for ( i = 0; i < (int)( sizeof( dheader_t ) / sizeof( int32_t ) ); i++ ) {
		( (int32_t *)&header )[i] = LittleLong( ( (int32_t *)&header )[i] );
	}

	if ( header.version != BSP_VERSION && header.version != BSP_VERSION_QL ) {
		FS_CloseTempStream( stream );
		Com_Error( ERR_DROP, "CM_LoadMap: %s has wrong version number (%i should be %i or %i)",
			name, header.version, BSP_VERSION, BSP_VERSION_QL );
	}
	if ( header.ident != BSP_IDENT ) {
		FS_CloseTempStream( stream );
		Com_Error( ERR_DROP, "CM_LoadMap: %s has wrong file identifier", name );
	}

	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !QLBSP_LumpRangeValid( &header.lumps[i], (size_t)length ) ) {
			FS_CloseTempStream( stream );
			Com_Error( ERR_DROP, "CM_LoadMap: %s has wrong lump[%i] size/offset", name, i );
		}
	}

	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		const qlBspLumpResult_t lumpResult =
			QLBSP_ReadAdvertisementLump( headerBytes, (size_t)length, &qlAdvertisementsLump );
		if ( lumpResult == QL_BSP_LUMP_TRUNCATED_HEADER ) {
			FS_CloseTempStream( stream );
			Com_Error( ERR_DROP, "CM_LoadMap: %s has truncated QL extra lump header", name );
		}
		if ( lumpResult != QL_BSP_LUMP_OK
			|| !QLBSP_AdvertisementLumpShapeValid( &qlAdvertisementsLump ) ) {
			FS_CloseTempStream( stream );
			Com_Error( ERR_DROP, "CM_LoadMap: %s has invalid QL advertisement lump", name );
		}
	}

	*checksum = cm.checksum = LittleLong( rawChecksum );

	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_SHADERS], name );
	CMod_LoadShaders( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_LEAFS], name );
	CMod_LoadLeafs( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_LEAFBRUSHES], name );
	CMod_LoadLeafBrushes( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_LEAFSURFACES], name );
	CMod_LoadLeafSurfaces( &localLump, &header.lumps[LUMP_SURFACES] );
	CMod_LoadPlanesStreamed( stream, &header.lumps[LUMP_PLANES], name );
	CMod_LoadBrushSidesStreamed( stream, &header.lumps[LUMP_BRUSHSIDES], name );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_BRUSHES], name );
	CMod_LoadBrushes( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_MODELS], name );
	CMod_LoadSubmodels( &localLump, &header.lumps[LUMP_SURFACES] );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_NODES], name );
	CMod_LoadNodes( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_ENTITIES], name );
	CMod_LoadEntityString( &localLump );
	localLump = CM_ReadStreamLump( stream, &header.lumps[LUMP_VISIBILITY], name );
	CMod_LoadVisibility( &localLump );

	CMod_LoadPatchesStreamed( stream, &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS], name );

	if ( bspFormat == COM_GAME_BSP_RTCW ) {
		cm.brushSolidKeepsContents = qtrue;
		cm.curveInsideKeepsContents = qtrue;
		cm.tempModelsAreBoxes = Com_GameIsRTCWSP() ? qtrue : qfalse;
	}

	CMod_CheckLeafBrushes();

	CM_FreeStreamBuffers();
	cmod_base = NULL;
	FS_CloseTempStream( stream );

	CM_InitBoxHull();
	CM_FloodAreaConnections();

	if ( !clientload ) {
		Q_strncpyz( cm.name, name, sizeof( cm.name ) );
	}
	CM_ReadOnlyMapLoaded();
	return qtrue;
}
#endif


/*
==================
CM_LoadMap

Loads in the map and all submodels
==================
*/
void CM_LoadMap( const char *name, qboolean clientload, int *checksum ) {
	void			*buf;
	int				i;
	dheader_t		header;
	lump_t			qlAdvertisementsLump;
	comGameBspFormat_t bspFormat;
	int				length;
	unsigned int sourceChecksum;
	bsp43_translation_t translated = { 0 };
	rbsp_translation_t rbspTranslated = { 0 };
	fakk_translation_t fakkTranslated = { 0 };
	mohaa_translation_t mohaaTranslated = { 0 };
	q3tBspTranslation_t q3testTranslated = { 0 };
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
	comProfileToken_t profCmMap;
	comProfileToken_t profCmPatches;
	profCmMap.active = 0u;
	profCmPatches.active = 0u;
#endif

	if ( !name || !name[0] ) {
		Com_Error( ERR_DROP, "%s: NULL name", __func__ );
	}
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
	Com_ProfileBeginFast( &profCmMap, COM_PROF_CAT_LOAD, "load.cm.map", name,
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif

#ifndef BSPC
	cm_noAreas = Cvar_Get( "cm_noAreas", "0", CVAR_CHEAT );
	Cvar_SetDescription( cm_noAreas, "Do not use areaportals, all areas are connected." );
	cm_noCurves = Cvar_Get( "cm_noCurves", "0", CVAR_CHEAT );
	Cvar_SetDescription( cm_noCurves, "Do not collide against curves." );
	cm_playerCurveClip = Cvar_Get( "cm_playerCurveClip", "1", CVAR_ARCHIVE_ND | CVAR_CHEAT );
	Cvar_SetDescription( cm_playerCurveClip, "Collide player against curves." );
	/* Q3Test 1.02 to 1.05 register one more; only 1.02 and 1.03 read it
	 * (cm_patch.c CM_Q3TestPositionTest). */
	if ( Com_GameIsQ3Test() && Com_Q3TestRelease() && Com_Q3TestRelease()->bspVersion == Q3TEST_BSP_VERSION_44 ) {
		cm_curveClipHack = Cvar_Get( "cm_curveClipHack", "0", 0 );
		Cvar_SetDescription( cm_curveClipHack, "Let a box start inside a curve's bounds count as inside it (Q3Test 1.02-1.03)." );
	}
#endif

	Com_DPrintf( "%s( '%s', %i )\n", __func__, name, clientload );

	if ( !strcmp( cm.name, name ) && clientload ) {
		*checksum = cm.checksum;
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
		Com_ProfileEndFast( &profCmMap, 0u, 0u, 0, 0, COM_PROF_OUTCOME_SKIPPED );
#endif
		return;
	}

	// free old stuff
	CM_ClearMap();
	CM_FreeTranslatedMap();

#ifndef BSPC
	if ( CM_LoadMapStreamed( name, clientload, checksum ) ) {
#ifdef FNTECH3_PROFILE_H
		Com_ProfileEndFast( &profCmMap, 0u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
		return;
	}
#endif

#if 0
	if ( !name[0] ) {
		cm.numLeafs = 1;
		cm.numClusters = 1;
		cm.numAreas = 1;
		cm.cmodels = Hunk_Alloc( sizeof( *cm.cmodels ), h_high );
		*checksum = 0;
		return;
	}
#endif

	//
	// load the file
	//
#ifndef BSPC
	length = FS_ReadFile( name, &buf );
#else
	length = LoadQuakeFile( (quakefile_t *) name, &buf );
#endif

	if ( !buf ) {
		Com_Error( ERR_DROP, "%s: couldn't load %s", __func__, name );
	}
	if ( length < (int)offsetof( dheader_t, lumps ) ) {
		Com_Error( ERR_DROP, "%s: %s has truncated header", __func__, name );
	}
#ifndef BSPC
	bspFormat = Com_GameBspFormat( (int32_t)QLBSP_ReadLE32( (byte *)buf + 4 ) );
#else
	/* The legacy standalone Q3 BSP compiler has no runtime game selection. */
	switch ( (int32_t)QLBSP_ReadLE32( (byte *)buf + 4 ) ) {
	case BSP_VERSION_IHV: bspFormat = COM_GAME_BSP_QUAKE3_IHV; break;
	case BSP_VERSION: bspFormat = COM_GAME_BSP_QUAKE3; break;
	case BSP_VERSION_QL: bspFormat = COM_GAME_BSP_QUAKELIVE; break;
	default: bspFormat = COM_GAME_BSP_UNSUPPORTED; break;
	}
#endif
	if ( bspFormat == COM_GAME_BSP_UNSUPPORTED ) {
		Com_Error( ERR_DROP, "%s: %s has BSP version %i unsupported by the selected game",
			__func__, name, (int32_t)QLBSP_ReadLE32( (byte *)buf + 4 ) );
	}
	/* Peers advertise the checksum of the installed file. Translation is an
	 * internal representation and must not change that identity. */
	if ( length < (int)( bspFormat == COM_GAME_BSP_QUAKE3_IHV ? sizeof( dheader43_t )
		: bspFormat == COM_GAME_BSP_Q3TEST ? 8 + Q3TEST_BSP_LUMPS_44 * 8
		: bspFormat == COM_GAME_BSP_RBSP ? sizeof( dheaderRBSP_t )
		: bspFormat == COM_GAME_BSP_FAKK ? sizeof( dheaderFAKK_t )
		: bspFormat == COM_GAME_BSP_MOHAA ? sizeof( dheaderMOHAA_t ) : sizeof( dheader_t ) ) ) {
		Com_Error( ERR_DROP, "%s: %s has truncated header", __func__, name );
	}
	sourceChecksum = LittleLong( Com_BlockChecksum( buf, length ) );
	/* A FAKK map carries its checksum in its header, after the version, and
	 * Ritual's engines return that as they read it, computing none:
	 * alice.exe CM_LoadMap 0x00430a1a..0x00430a20, fakk2.exe 1.02
	 * 0x0042640a..0x00426410. */
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		sourceChecksum = QLBSP_ReadLE32( (byte *)buf + 8 );
	}
	if ( length >= (int)sizeof( dheader43_t ) ) {
		const dheader43_t *rawHeader = (const dheader43_t *)buf;

		if ( LittleLong( rawHeader->ident ) == BSP_IDENT && LittleLong( rawHeader->version ) == BSP_VERSION_IHV ) {
			char translateError[128];

			if ( !BSP43_TranslateToV46( buf, length, CM_BSP43Alloc, CM_BSP43Free, &translated, translateError, sizeof( translateError ) ) ) {
				Com_Error( ERR_DROP, "%s: %s could not translate IBSP v43: %s", __func__, name, translateError );
			}

			FS_FreeFile( buf );
			cm_translatedMap = translated.data;
			buf = translated.data;
			length = translated.length;
		}
	}
	/* Jedi Academy's own maps reach the shared collision loader through the
	 * same translation the IHV maps use, and share its hunk allocator. */
	if ( bspFormat == COM_GAME_BSP_RBSP ) {
		char translateError[128];

		if ( !RBSP_TranslateToV46( buf, length, CM_BSP43Alloc, CM_BSP43Free,
			&rbspTranslated, translateError, sizeof( translateError ) ) ) {
			Com_Error( ERR_DROP, "%s: %s could not translate RBSP v1: %s", __func__, name, translateError );
		}

		FS_FreeFile( buf );
		cm_translatedMap = rbspTranslated.data;
		buf = rbspTranslated.data;
		length = rbspTranslated.length;
	}
	/* Alice's and F.A.K.K.2's maps reach the shared collision loader the
	 * same way. Their ident is Ritual's rather than id's, so an untranslated
	 * FAKK map would otherwise be read as a Quake III header that is not
	 * there. Each profile's translation admits only its own version. */
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		char translateError[128];
		const qboolean fakk2 = Com_GameIsFAKK2() ? qtrue : qfalse;

		if ( !FAKK_TranslateToV46Ex( buf, length, CM_BSP43Alloc, CM_BSP43Free,
			&fakkTranslated, translateError, sizeof( translateError ),
			FAKK_TRANSLATE_SHADER_SUBDIVISIONS | ( fakk2 ? FAKK_TRANSLATE_VERSION_FAKK2 : 0 ) ) ) {
			Com_Error( ERR_DROP, "%s: %s could not translate FAKK v%i: %s", __func__, name,
				fakk2 ? FAKK_VERSION_FAKK2 : FAKK_VERSION_ALICE, translateError );
		}

		FS_FreeFile( buf );
		cm_translatedMap = fakkTranslated.data;
		buf = fakkTranslated.data;
		length = fakkTranslated.length;
	}
	/* Medal of Honor's maps too: 2015's own ident and version 19, with the
	 * terrain and the rest collision needs carried beside the translation. */
	if ( bspFormat == COM_GAME_BSP_MOHAA ) {
		char translateError[128];

		if ( !MOHAA_TranslateToV46( buf, length, CM_BSP43Alloc, CM_BSP43Free,
			&mohaaTranslated, translateError, sizeof( translateError ) ) ) {
			Com_Error( ERR_DROP, "%s: %s could not translate 2015 v%i: %s", __func__, name,
				MOHAA_BSP_VERSION, translateError );
		}

		FS_FreeFile( buf );
		cm_translatedMap = mohaaTranslated.data;
		buf = mohaaTranslated.data;
		length = mohaaTranslated.length;
	}
	/* Q3Test's maps are IBSP 44 (1.02 to 1.05) and 45 (1.06 to 1.08), each
	 * release admitting only its own (code/qcommon/bsp_q3test.h). */
	if ( bspFormat == COM_GAME_BSP_Q3TEST ) {
		char translateError[128];
		const int version = (int32_t)QLBSP_ReadLE32( (byte *)buf + 4 );

		if ( !Q3TestBSP_TranslateToV46( buf, length, CM_BSP43Alloc, CM_BSP43Free,
			&q3testTranslated, translateError, sizeof( translateError ) ) ) {
			Com_Error( ERR_DROP, "%s: %s could not translate Q3Test IBSP v%i: %s", __func__, name,
				version, translateError );
		}

		FS_FreeFile( buf );
		cm_translatedMap = q3testTranslated.data;
		buf = q3testTranslated.data;
		length = q3testTranslated.length;
	}
	if ( length < sizeof( dheader_t ) ) {
		Com_Error( ERR_DROP, "%s: %s has truncated header", __func__, name );
	}

	*checksum = cm.checksum = sourceChecksum;
	header = *(dheader_t *)buf;
	for ( i = 0; i < sizeof( dheader_t ) / sizeof( int32_t ); i++ ) {
		( (int32_t *)&header )[i] = LittleLong( ( (int32_t *)&header )[i] );
	}

	if ( header.version != BSP_VERSION && header.version != BSP_VERSION_QL ) {
		Com_Error( ERR_DROP, "%s: %s has wrong version number (%i should be %i or %i)",
			__func__, name, header.version, BSP_VERSION, BSP_VERSION_QL );
	}
	if ( header.ident != BSP_IDENT ) {
		Com_Error( ERR_DROP, "%s: %s has wrong file identifier", __func__, name );
	}

	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !QLBSP_LumpRangeValid( &header.lumps[i], (size_t)length ) ) {
			Com_Error( ERR_DROP, "%s: %s has wrong lump[%i] size/offset", __func__, name, i );
		}
	}

	cmod_base = (byte *)buf;

	// load into heap
	CMod_LoadShaders( &header.lumps[LUMP_SHADERS] );
#ifndef BSPC
	/* Alice's loading screen is at stage 0 once the shaders are in, and at
	 * stage 1 once the map is (alice.exe CM_LoadMap 0x00430a6b, 0x00430cdb). */
	if ( Com_GameIsAlice() ) {
		Com_AliceLoadingStage( 0 );
	}
#endif
	CMod_LoadLeafs (&header.lumps[LUMP_LEAFS]);
	CMod_LoadLeafBrushes (&header.lumps[LUMP_LEAFBRUSHES]);
	CMod_LoadLeafSurfaces (&header.lumps[LUMP_LEAFSURFACES], &header.lumps[LUMP_SURFACES]);
	CMod_LoadPlanes (&header.lumps[LUMP_PLANES]);
	CMod_LoadBrushSides (&header.lumps[LUMP_BRUSHSIDES]);
	CMod_LoadBrushes (&header.lumps[LUMP_BRUSHES]);
	CMod_LoadSubmodels (&header.lumps[LUMP_MODELS], &header.lumps[LUMP_SURFACES]);
	CMod_LoadNodes (&header.lumps[LUMP_NODES]);
	CMod_LoadEntityString (&header.lumps[LUMP_ENTITIES]);
	CMod_LoadVisibility( &header.lumps[LUMP_VISIBILITY] );
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
	Com_ProfileBeginFast( &profCmPatches, COM_PROF_CAT_LOAD, "load.cm.patches", name,
		0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
#endif
	if ( bspFormat == COM_GAME_BSP_FAKK ) {
		CMod_LoadPatches( &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS],
			fakkTranslated.shaderSubdivisions, fakkTranslated.numShaderSubdivisions );
	} else if ( bspFormat == COM_GAME_BSP_MOHAA ) {
		CMod_LoadPatches( &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS],
			mohaaTranslated.shaderSubdivisions, mohaaTranslated.numShaders );
		CMod_LoadMOHAATerrain( &mohaaTranslated );
		CMod_LoadMOHAALights( &mohaaTranslated );
		CMod_LoadMOHAAFence( &mohaaTranslated );
	} else {
		CMod_LoadPatches( &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS], NULL, 0 );
	}
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
	Com_ProfileEndFast( &profCmPatches, (uint32_t)cm.numSurfaces, 0u, 0, 0, COM_PROF_OUTCOME_OK );
#endif
#ifndef BSPC
	if ( bspFormat == COM_GAME_BSP_Q3TEST ) {
		CM_Q3TestCurveRules();
	}
	// RTCW's brush sweep, as Q3Test's, writes no contents when it starts and
	// ends inside the brush (WolfSP.exe 0x4194bd..0x4194f1, WolfMP.exe
	// 0x41bfdd..0x41c011), nor does its curve position test (WolfSP.exe
	// 0x418b8d..0x418ba2, WolfMP.exe 0x41b6ad..0x41b6c2). SP's CM_Trace turns
	// the capsule off for its box and capsule models alike (0x41a77b..0x41a7ae).
	if ( bspFormat == COM_GAME_BSP_RTCW ) {
		cm.brushSolidKeepsContents = qtrue;
		cm.curveInsideKeepsContents = qtrue;
		cm.tempModelsAreBoxes = Com_GameIsRTCWSP() ? qtrue : qfalse;
	}
#endif

	CMod_CheckLeafBrushes();

	// must run while buf is still mapped: both branches below release it
	if ( bspFormat == COM_GAME_BSP_QUAKELIVE ) {
		const qlBspLumpResult_t lumpResult =
			QLBSP_ReadAdvertisementLump( buf, (size_t)length, &qlAdvertisementsLump );
		if ( lumpResult == QL_BSP_LUMP_TRUNCATED_HEADER ) {
			Com_Error( ERR_DROP, "%s: %s has truncated QL extra lump header", __func__, name );
		}
		if ( lumpResult != QL_BSP_LUMP_OK
			|| !QLBSP_AdvertisementLumpShapeValid( &qlAdvertisementsLump ) ) {
			Com_Error( ERR_DROP, "%s: %s has invalid QL advertisement lump", __func__, name );
		}
	}

	if ( translated.data ) {
		// released here on success; cm_translatedMap covers the error exits
		cm_translatedMap = NULL;
		Z_Free( translated.data );
	} else if ( rbspTranslated.data ) {
		cm_translatedMap = NULL;
		Z_Free( rbspTranslated.data );
	} else if ( fakkTranslated.data ) {
		cm_translatedMap = NULL;
		Z_Free( fakkTranslated.data );
	} else if ( mohaaTranslated.data ) {
		cm_translatedMap = NULL;
		Z_Free( mohaaTranslated.data );
	} else if ( q3testTranslated.data ) {
		cm_translatedMap = NULL;
		Z_Free( q3testTranslated.data );
	} else {
		// we are NOT freeing the file, because it is cached for the ref
		FS_FreeFile( buf );
	}

	CM_InitBoxHull();

	CM_FloodAreaConnections();

	// allow this to be cached if it is loaded by the server
	if ( !clientload ) {
		Q_strncpyz( cm.name, name, sizeof( cm.name ) );
	}
#ifndef BSPC
	CM_ReadOnlyMapLoaded();
#endif
#if !defined(BSPC) && defined(FNTECH3_PROFILE_H)
	Com_ProfileEndFast( &profCmMap, (uint32_t)cm.numSurfaces, (uint64_t)( length > 0 ? length : 0 ),
		0, 0, COM_PROF_OUTCOME_OK );
#endif
#ifndef BSPC
	if ( Com_GameIsAlice() ) {
		Com_AliceLoadingStage( 1 );
	}
#endif
}


/*
==================
CM_ClearMap
==================
*/
void CM_ClearMap( void ) {
#ifndef BSPC
	CM_ReadOnlyMapClearing();
	Jobs_ScopeClose( JOB_SCOPE_MASK_MAP );
	Jobs_ScopeDrain( JOB_SCOPE_MASK_MAP );
	CM_ReadOnlyMapCleared();
	CM_FreeStreamBuffers();
#endif
	Com_Memset( &cm, 0, sizeof( cm ) );
	CM_ClearLevelPatches();
}


/*
==================
CM_ClipHandleToModel
==================
*/
cmodel_t *CM_ClipHandleToModel( clipHandle_t handle ) {
	if ( handle < 0 ) {
		Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i", handle );
	}
	if ( handle < cm.numSubModels ) {
		return &cm.cmodels[handle];
	}
	if ( CM_IsTemporaryModelHandle( handle ) ) {
		return &box_model;
	}
	if ( handle < CM_ModelHandleLimit() ) {
		Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i < %i < %i", 
			cm.numSubModels, handle, CM_ModelHandleLimit() );
	}
	Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i", handle );

	return NULL;
}


/*
==================
CM_InlineModel
==================
*/
clipHandle_t CM_InlineModel( int index ) {
	if ( index < 0 || index >= cm.numSubModels ) {
		Com_Error (ERR_DROP, "CM_InlineModel: bad number");
	}
	return index;
}


int CM_NumClusters( void ) {
	return cm.numClusters;
}


int CM_NumInlineModels( void ) {
	return cm.numSubModels;
}


int CM_NumLeafs( void ) {
	return cm.numLeafs;
}


char *CM_EntityString( void ) {
	return cm.entityString;
}


const char *CM_MapTime( void ) {
	return cm.mapTime;
}


const dshader_t *CM_GetShaderInfo( int shaderNum ) {
	if ( !cm.shaders || shaderNum < 0 || shaderNum >= cm.numShaders ) {
		return NULL;
	}
	return &cm.shaders[shaderNum];
}


int CM_LeafCluster( int leafnum ) {
	if ( leafnum < 0 || leafnum >= cm.numLeafs ) {
		Com_Error( ERR_DROP, "CM_LeafCluster: bad number" );
	}
	return cm.leafs[leafnum].cluster;
}


int CM_LeafArea( int leafnum ) {
	if ( leafnum < 0 || leafnum >= cm.numLeafs ) {
		Com_Error( ERR_DROP, "CM_LeafArea: bad number" );
	}
	return cm.leafs[leafnum].area;
}

//=======================================================================


/*
===================
CM_InitBoxHull

Set up the planes and nodes so that the six floats of a bounding box
can just be stored out and get a proper clipping hull structure.
===================
*/
static void CM_InitBoxHull( void )
{
	int			i;
	int			side;
	cplane_t	*p;
	cbrushside_t	*s;

	box_planes = &cm.planes[cm.numPlanes];

	box_brush = &cm.brushes[cm.numBrushes];
	box_brush->numsides = 6;
	box_brush->sides = cm.brushsides + cm.numBrushSides;
	box_brush->contents = CM_BodyContents();

	box_model.leaf.numLeafBrushes = 1;
//	box_model.leaf.firstLeafBrush = cm.numBrushes;
	box_model.leaf.firstLeafBrush = cm.numLeafBrushes;
	cm.leafbrushes[cm.numLeafBrushes] = cm.numBrushes;

	for ( i = 0; i < 6; i++ )
	{
		side = i & 1;

		// brush sides
		s = &cm.brushsides[cm.numBrushSides + i];
		s->plane = cm.planes + ( cm.numPlanes + i * 2 + side );
		s->surfaceFlags = 0;

		// planes
		p = &box_planes[i * 2];
		p->type = i >> 1;
		p->signbits = 0;
		VectorClear( p->normal );
		p->normal[i >> 1] = 1;

		p = &box_planes[i * 2 + 1];
		p->type = 3 + ( i >> 1 );
		p->signbits = 0;
		VectorClear( p->normal );
		p->normal[i >> 1] = -1;

		SetPlaneSignbits( p );
	}
}


/*
===================
CM_TempBoxModel

To keep everything totally uniform, bounding boxes are turned into small
BSP trees instead of being compared directly.
Capsules are handled differently though.
===================
*/
clipHandle_t CM_TempBoxModel( const vec3_t mins, const vec3_t maxs, int capsule ) {

	VectorCopy( mins, box_model.mins );
	VectorCopy( maxs, box_model.maxs );

	// RTCW SP builds the box for a capsule too, which it traces as one
	// (WolfSP.exe 0x41386e..0x41387b)
	if ( capsule && !cm.tempModelsAreBoxes ) {
		return CM_TemporaryModelHandle( qtrue );
	}

	box_planes[0].dist = maxs[0];
	box_planes[1].dist = -maxs[0];
	box_planes[2].dist = mins[0];
	box_planes[3].dist = -mins[0];
	box_planes[4].dist = maxs[1];
	box_planes[5].dist = -maxs[1];
	box_planes[6].dist = mins[1];
	box_planes[7].dist = -mins[1];
	box_planes[8].dist = maxs[2];
	box_planes[9].dist = -maxs[2];
	box_planes[10].dist = mins[2];
	box_planes[11].dist = -mins[2];

	VectorCopy( mins, box_brush->bounds[0] );
	VectorCopy( maxs, box_brush->bounds[1] );

	return CM_TemporaryModelHandle( capsule ? qtrue : qfalse );
}


/*
===================
CM_SetTempBoxModelContents

RTCW MP and ET trace a box entity as its own contents: their server sets the
temporary box brush's contents before the sweep and puts CONTENTS_BODY back
after it (retail WolfMP.exe 0x4164a0, et.exe 0x420f00). CM_TempBoxModel leaves
them alone, as the originals do.
===================
*/
void CM_SetTempBoxModelContents( int contents ) {
	box_brush->contents = contents;
}


/*
===================
CM_ModelBounds
===================
*/
void CM_ModelBounds( clipHandle_t model, vec3_t mins, vec3_t maxs ) {
	cmodel_t *cmod;

	cmod = CM_ClipHandleToModel( model );
	VectorCopy( cmod->mins, mins );
	VectorCopy( cmod->maxs, maxs );
}
