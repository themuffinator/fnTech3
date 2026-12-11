/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.

Path tracer BVHs for the compute backend

Without VK_KHR_ray_tracing_pipeline the path tracer traverses bounding volume
hierarchies of its own (shaders/rt_trace_sw.glsl). Each instance's triangles
get a binary BVH over their bounds, split by the surface area heuristic over
twelve bins of the centroids along all three axes in a single pass; leaves
hold up to four triangles where splitting pays. A node is 32 bytes
(rtBvhNode_t): an interior node's children are adjacent, so it names only the
left one. Leaves store precomputed (p0, e1 = p1 - p0, e2 = p2 - p0) in
rtBvhTri_t alongside the primitive index (v0[3]) and packed culling/mask/
no-shadow flags (v1[3]), so traversal avoids vertex/material fetches on
backfaces and non-shadow casters. Trees stay shallower than the traversal's
stack (RT_SW_STACK = 48): past RT_BVH_MAX_DEPTH a node is split at its middle,
which halves it, until it fits a leaf.

Included by vk.c.
===========================================================================
*/

#include <float.h>

#define RT_BVH_BINS			12
#define RT_BVH_LEAF_SIZE	4
#define RT_BVH_MAX_LEAF		64		// a leaf may grow to this where splitting stops paying
#define RT_BVH_MAX_DEPTH	24		// then middle splits: 2^22 triangles stay below RT_SW_STACK (48)
#define RT_BVH_MAX_TRIS		( 1u << 22 )

typedef struct {
	rtBvhNode_t		*nodes;
	rtBvhTri_t		*tris;
	uint32_t		numNodes;
	uint32_t		numTris;
	uint32_t		nodeCapacity;
	uint32_t		triCapacity;
	// build scratch, per triangle of the tree being built
	float			*bounds;		// min xyz, max xyz
	uint32_t		*ids;
	uint32_t		scratchCapacity;
} rtBvh_t;

typedef struct {
	uint32_t	node;			// the node, relative to the tree's first
	uint32_t	start, end;		// its triangles, positions in ids[]
	uint32_t	depth;
	float		bmin[3];
	float		bmax[3];
	float		cmin[3];		// 2 * centroid bounds (avoids * 0.5 per triangle)
	float		cmax[3];
} rtBvhTask_t;

static ID_INLINE float rt_bvh_minf( float a, float b )
{
	return a < b ? a : b;
}

static ID_INLINE float rt_bvh_maxf( float a, float b )
{
	return a > b ? a : b;
}

static void RT_BvhFree( rtBvh_t *bvh )
{
	if ( bvh->nodes ) RT_HostFree( bvh->nodes );
	if ( bvh->tris ) RT_HostFree( bvh->tris );
	if ( bvh->bounds ) RT_HostFree( bvh->bounds );
	if ( bvh->ids ) RT_HostFree( bvh->ids );
	Com_Memset( bvh, 0, sizeof( *bvh ) );
}

static void RT_BvhReset( rtBvh_t *bvh )
{
	bvh->numNodes = 0;
	bvh->numTris = 0;
}

// Grow *array (elements of size bytes, *capacity of them, the first used
// kept) to hold at least count.
static qboolean RT_BvhGrow( void **array, uint32_t *capacity, uint32_t used, uint32_t count, size_t size )
{
	uint32_t newCapacity;
	void *grown;

	if ( count <= *capacity ) {
		return qtrue;
	}
	// When no old elements need preservation, release the old block first so
	// large world BVH scratch never holds both allocations simultaneously.
	if ( used == 0 && *array ) {
		RT_HostFree( *array );
		*array = NULL;
		*capacity = 0;
	}
	newCapacity = *capacity ? *capacity : 1024;
	while ( newCapacity < count ) {
		if ( newCapacity > ( 1u << 28 ) ) {
			return qfalse;
		}
		newCapacity *= 2;
	}
	// Cap slack on large allocations (world BVHs on 32-bit VA) to 25% instead
	// of up to 100% power-of-two over-allocation.
	if ( count >= 65536u ) {
		const uint32_t capped = count + ( count >> 2 );
		if ( capped >= count && newCapacity > capped ) {
			newCapacity = capped;
		}
	}
	if ( (uint64_t)newCapacity * size > (uint64_t)INT_MAX ) {
		if ( (uint64_t)count * size > (uint64_t)INT_MAX ) {
			return qfalse;
		}
		newCapacity = count;
	}
	grown = RT_HostAlloc( (int)( newCapacity * size ) );
	if ( !grown && newCapacity > count ) {
		newCapacity = count;
		grown = RT_HostAlloc( (int)( newCapacity * size ) );
	}
	if ( !grown ) {
		return qfalse;
	}
	if ( *array ) {
		if ( used ) {
			Com_Memcpy( grown, *array, (size_t)used * size );
		}
		RT_HostFree( *array );
	}
	*array = grown;
	*capacity = newCapacity;
	return qtrue;
}

static qboolean RT_BvhReserveExact( void **array, uint32_t *capacity, uint32_t used, uint32_t count, size_t size )
{
	void *grown;
	if ( count <= *capacity ) {
		return qtrue;
	}
	if ( (uint64_t)count * size > (uint64_t)INT_MAX ) {
		return qfalse;
	}
	if ( used == 0 && *array ) {
		RT_HostFree( *array );
		*array = NULL;
		*capacity = 0;
	}
	grown = RT_HostAlloc( (int)( count * size ) );
	if ( !grown ) {
		return qfalse;
	}
	if ( *array ) {
		if ( used ) {
			Com_Memcpy( grown, *array, (size_t)used * size );
		}
		RT_HostFree( *array );
	}
	*array = grown;
	*capacity = count;
	return qtrue;
}

static ID_INLINE float RT_BvhArea( const float *bmin, const float *bmax )
{
	const float dx = bmax[0] - bmin[0];
	const float dy = bmax[1] - bmin[1];
	const float dz = bmax[2] - bmin[2];
	if ( !( dx >= 0.0f ) || !( dy >= 0.0f ) || !( dz >= 0.0f ) ) {
		return 0.0f;
	}
	return 2.0f * ( dx * dy + dy * dz + dz * dx );
}

static ID_INLINE void RT_BvhClearBounds( float *bmin, float *bmax )
{
	bmin[0] = bmin[1] = bmin[2] = FLT_MAX;
	bmax[0] = bmax[1] = bmax[2] = -FLT_MAX;
}

// box: min xyz, max xyz
static ID_INLINE void RT_BvhAddBox( float *bmin, float *bmax, const float *box )
{
	bmin[0] = rt_bvh_minf( bmin[0], box[0] );
	bmin[1] = rt_bvh_minf( bmin[1], box[1] );
	bmin[2] = rt_bvh_minf( bmin[2], box[2] );
	bmax[0] = rt_bvh_maxf( bmax[0], box[3] );
	bmax[1] = rt_bvh_maxf( bmax[1], box[4] );
	bmax[2] = rt_bvh_maxf( bmax[2], box[5] );
}

static ID_INLINE qboolean RT_BvhVec3Finite( const float v[3] )
{
	uint32_t b0, b1, b2;
	Com_Memcpy( &b0, v + 0, sizeof( b0 ) );
	Com_Memcpy( &b1, v + 1, sizeof( b1 ) );
	Com_Memcpy( &b2, v + 2, sizeof( b2 ) );
	return ( ( b0 & 0x7f800000u ) == 0x7f800000u ||
		( b1 & 0x7f800000u ) == 0x7f800000u ||
		( b2 & 0x7f800000u ) == 0x7f800000u ) ? qfalse : qtrue;
}

static ID_INLINE int RT_BvhBin( float value, float lo, float scale )
{
	const int bin = (int)( ( value - lo ) * scale );
	return bin < 0 ? 0 : bin >= RT_BVH_BINS ? RT_BVH_BINS - 1 : bin;
}

static ID_INLINE uint32_t RT_BvhTriFlags( const vkRtPackedVertex_t *v0, qboolean dynamic )
{
	const uint32_t mflags = RT_MaterialFlags( v0->materialIndex );
	uint32_t flags = 0u;

	if ( mflags & RT_MF_MASKED ) {
		flags |= RT_TRI_MASKED;
	}
	if ( mflags & RT_MF_TWO_SIDED ) {
		flags |= RT_TRI_TWO_SIDED;
	}
	if ( mflags & RT_MF_CULL_FRONT ) {
		flags |= RT_TRI_CULL_FRONT;
	}
	if ( dynamic && v0->normal[3] < 0.0f ) {
		flags |= RT_TRI_NOSHADOW;
	}
	return flags;
}

/*
Evaluate all active axes in a single pass over ids[start, end). Returns the
best split bin (last bin on the left side) or -1 when every axis is degenerate
or every plane leaves a side empty.
*/
static int RT_BvhBestSplitAllAxes( const rtBvh_t *bvh, uint32_t start, uint32_t end,
	const float cmin[3], const float cmax[3], int *outAxis, float *outScale, float *outCost )
{
	float bins[3][RT_BVH_BINS][6];
	uint32_t binCount[3][RT_BVH_BINS];
	float scales[3];
	qboolean active[3];
	int bestAxis = 0, bestBin = -1;
	float bestCost = FLT_MAX;
	uint32_t i;
	int a, b;

	for ( a = 0; a < 3; a++ ) {
		const float extent = cmax[a] - cmin[a];
		active[a] = ( extent > 1e-6f * rt_bvh_maxf( 1.0f, fabsf( cmin[a] ) ) ) ? qtrue : qfalse;
		scales[a] = active[a] ? (float)RT_BVH_BINS / extent : 0.0f;
		if ( active[a] ) {
			for ( b = 0; b < RT_BVH_BINS; b++ ) {
				RT_BvhClearBounds( &bins[a][b][0], &bins[a][b][3] );
				binCount[a][b] = 0;
			}
		}
	}
	if ( !active[0] && !active[1] && !active[2] ) {
		*outCost = FLT_MAX;
		return -1;
	}

	// Single cache pass over triangle bounds to populate all three axis histograms.
	if ( active[0] && active[1] && active[2] ) {
		const float cmin0 = cmin[0], cmin1 = cmin[1], cmin2 = cmin[2];
		const float s0 = scales[0], s1 = scales[1], s2 = scales[2];
		for ( i = start; i < end; i++ ) {
			const float *box = &bvh->bounds[ bvh->ids[i] * 6u ];
			const int bin0 = RT_BvhBin( box[0] + box[3], cmin0, s0 );
			const int bin1 = RT_BvhBin( box[1] + box[4], cmin1, s1 );
			const int bin2 = RT_BvhBin( box[2] + box[5], cmin2, s2 );
			binCount[0][bin0]++;
			RT_BvhAddBox( &bins[0][bin0][0], &bins[0][bin0][3], box );
			binCount[1][bin1]++;
			RT_BvhAddBox( &bins[1][bin1][0], &bins[1][bin1][3], box );
			binCount[2][bin2]++;
			RT_BvhAddBox( &bins[2][bin2][0], &bins[2][bin2][3], box );
		}
	} else {
		for ( i = start; i < end; i++ ) {
			const float *box = &bvh->bounds[ bvh->ids[i] * 6u ];
			if ( active[0] ) {
				const int bin = RT_BvhBin( box[0] + box[3], cmin[0], scales[0] );
				binCount[0][bin]++;
				RT_BvhAddBox( &bins[0][bin][0], &bins[0][bin][3], box );
			}
			if ( active[1] ) {
				const int bin = RT_BvhBin( box[1] + box[4], cmin[1], scales[1] );
				binCount[1][bin]++;
				RT_BvhAddBox( &bins[1][bin][0], &bins[1][bin][3], box );
			}
			if ( active[2] ) {
				const int bin = RT_BvhBin( box[2] + box[5], cmin[2], scales[2] );
				binCount[2][bin]++;
				RT_BvhAddBox( &bins[2][bin][0], &bins[2][bin][3], box );
			}
		}
	}

	for ( a = 0; a < 3; a++ ) {
		float rightArea[RT_BVH_BINS];
		uint32_t rightCount[RT_BVH_BINS];
		float leftMin[3], leftMax[3], rightMin[3], rightMax[3];
		uint32_t leftCount = 0, count = 0;

		if ( !active[a] ) {
			continue;
		}
		RT_BvhClearBounds( rightMin, rightMax );
		for ( b = RT_BVH_BINS - 1; b > 0; b-- ) {
			if ( binCount[a][b] ) {
				RT_BvhAddBox( rightMin, rightMax, bins[a][b] );
			}
			count += binCount[a][b];
			rightCount[b - 1] = count;
			rightArea[b - 1] = RT_BvhArea( rightMin, rightMax );
		}
		RT_BvhClearBounds( leftMin, leftMax );
		for ( b = 0; b < RT_BVH_BINS - 1; b++ ) {
			float splitCost;
			if ( binCount[a][b] ) {
				RT_BvhAddBox( leftMin, leftMax, bins[a][b] );
			}
			leftCount += binCount[a][b];
			if ( leftCount == 0 || rightCount[b] == 0 ) {
				continue;
			}
			splitCost = RT_BvhArea( leftMin, leftMax ) * (float)leftCount + rightArea[b] * (float)rightCount[b];
			if ( splitCost < bestCost ) {
				bestCost = splitCost;
				bestAxis = a;
				bestBin = b;
			}
		}
	}
	*outAxis = bestAxis;
	*outScale = scales[bestAxis];
	*outCost = bestCost;
	return bestBin;
}

/*
Append a BVH over count triangles to bvh: triangle t has corners
indices[t * 3 .. t * 3 + 2] in vertices and is named primBias + t in its leaf
record. *nodeOffset and *triOffset receive where the tree starts; node
indices and leaf ranges inside it are relative to them. A triangle with a
corner outside the vertex array or containing NaN/Inf gets an inverted box and
a degenerate record, so no ray meets it.
*/
static qboolean RT_BvhAppend( rtBvh_t *bvh, const vkRtPackedVertex_t *vertices, uint32_t numVertices,
	const uint32_t *indices, uint32_t count, uint32_t primBias, qboolean dynamic,
	uint32_t *nodeOffset, uint32_t *triOffset )
{
	rtBvhTask_t tasks[RT_BVH_MAX_DEPTH * 2 + 48];
	uint32_t numTasks;
	uint32_t localNodes = 1;
	float rootMin[3], rootMax[3], rootCMin[3], rootCMax[3];
	uint32_t i;

	*nodeOffset = bvh->numNodes;
	*triOffset = bvh->numTris;
	if ( count == 0 ) {
		return qfalse;
	}
	if ( count > RT_BVH_MAX_TRIS ||
		!RT_BvhGrow( (void **)&bvh->nodes, &bvh->nodeCapacity, bvh->numNodes, bvh->numNodes + 2 * count, sizeof( rtBvhNode_t ) ) ||
		!RT_BvhGrow( (void **)&bvh->tris, &bvh->triCapacity, bvh->numTris, bvh->numTris + count, sizeof( rtBvhTri_t ) ) ) {
		ri.Printf( PRINT_WARNING, "Vulkan RT: no memory for a BVH over %u triangles\n", count );
		return qfalse;
	}
	if ( count > bvh->scratchCapacity ) {
		uint32_t capacity = bvh->scratchCapacity;
		uint32_t unused = bvh->scratchCapacity;
		if ( !RT_BvhGrow( (void **)&bvh->bounds, &capacity, 0, count, 6 * sizeof( float ) ) ) {
			return qfalse;
		}
		if ( !RT_BvhGrow( (void **)&bvh->ids, &unused, 0, count, sizeof( uint32_t ) ) ) {
			return qfalse;
		}
		bvh->scratchCapacity = capacity;
	}

	RT_BvhClearBounds( rootMin, rootMax );
	RT_BvhClearBounds( rootCMin, rootCMax );
	for ( i = 0; i < count; i++ ) {
		float *box = &bvh->bounds[i * 6u];
		const uint32_t i0 = indices[i * 3u + 0];
		const uint32_t i1 = indices[i * 3u + 1];
		const uint32_t i2 = indices[i * 3u + 2];

		if ( i0 < numVertices && i1 < numVertices && i2 < numVertices ) {
			const float *p0 = vertices[i0].xyz;
			const float *p1 = vertices[i1].xyz;
			const float *p2 = vertices[i2].xyz;
			if ( RT_BvhVec3Finite( p0 ) && RT_BvhVec3Finite( p1 ) && RT_BvhVec3Finite( p2 ) ) {
				const float min0 = rt_bvh_minf( p0[0], rt_bvh_minf( p1[0], p2[0] ) );
				const float min1 = rt_bvh_minf( p0[1], rt_bvh_minf( p1[1], p2[1] ) );
				const float min2 = rt_bvh_minf( p0[2], rt_bvh_minf( p1[2], p2[2] ) );
				const float max0 = rt_bvh_maxf( p0[0], rt_bvh_maxf( p1[0], p2[0] ) );
				const float max1 = rt_bvh_maxf( p0[1], rt_bvh_maxf( p1[1], p2[1] ) );
				const float max2 = rt_bvh_maxf( p0[2], rt_bvh_maxf( p1[2], p2[2] ) );
				const float c0 = min0 + max0;
				const float c1 = min1 + max1;
				const float c2 = min2 + max2;

				box[0] = min0; box[1] = min1; box[2] = min2;
				box[3] = max0; box[4] = max1; box[5] = max2;
				rootMin[0] = rt_bvh_minf( rootMin[0], min0 );
				rootMin[1] = rt_bvh_minf( rootMin[1], min1 );
				rootMin[2] = rt_bvh_minf( rootMin[2], min2 );
				rootMax[0] = rt_bvh_maxf( rootMax[0], max0 );
				rootMax[1] = rt_bvh_maxf( rootMax[1], max1 );
				rootMax[2] = rt_bvh_maxf( rootMax[2], max2 );
				rootCMin[0] = rt_bvh_minf( rootCMin[0], c0 );
				rootCMax[0] = rt_bvh_maxf( rootCMax[0], c0 );
				rootCMin[1] = rt_bvh_minf( rootCMin[1], c1 );
				rootCMax[1] = rt_bvh_maxf( rootCMax[1], c1 );
				rootCMin[2] = rt_bvh_minf( rootCMin[2], c2 );
				rootCMax[2] = rt_bvh_maxf( rootCMax[2], c2 );
				bvh->ids[i] = i;
				continue;
			}
		}
		// inverted: the slab test never enters it
		box[0] = box[1] = box[2] = 1.0f;
		box[3] = box[4] = box[5] = -1.0f;
		bvh->ids[i] = i;
	}
	if ( rootMin[0] > rootMax[0] ) {
		rootMin[0] = rootMin[1] = rootMin[2] = 1.0f;
		rootMax[0] = rootMax[1] = rootMax[2] = -1.0f;
		rootCMin[0] = rootCMin[1] = rootCMin[2] = 0.0f;
		rootCMax[0] = rootCMax[1] = rootCMax[2] = 0.0f;
	}

	tasks[0].node = 0;
	tasks[0].start = 0;
	tasks[0].end = count;
	tasks[0].depth = 0;
	VectorCopy( rootMin, tasks[0].bmin );
	VectorCopy( rootMax, tasks[0].bmax );
	VectorCopy( rootCMin, tasks[0].cmin );
	VectorCopy( rootCMax, tasks[0].cmax );
	numTasks = 1;

	while ( numTasks > 0 ) {
		const rtBvhTask_t task = tasks[--numTasks];
		rtBvhNode_t *node = &bvh->nodes[ *nodeOffset + task.node ];
		const uint32_t n = task.end - task.start;
		float scale = 0.0f, bestCost = FLT_MAX;
		int axis = 0, bestBin = -1;
		uint32_t mid;
		rtBvhTask_t leftTask, rightTask;

		VectorCopy( task.bmin, node->bmin );
		VectorCopy( task.bmax, node->bmax );

		if ( n <= RT_BVH_LEAF_SIZE || ( task.depth >= RT_BVH_MAX_DEPTH && n <= RT_BVH_MAX_LEAF ) ||
			numTasks + 2 > ARRAY_LEN( tasks ) ) {
			node->first = task.start;
			node->count = n;
			continue;
		}

		if ( task.depth < RT_BVH_MAX_DEPTH ) {
			bestBin = RT_BvhBestSplitAllAxes( bvh, task.start, task.end, task.cmin, task.cmax,
				&axis, &scale, &bestCost );
		}

		// a leaf when no split beats testing every triangle here
		if ( n <= RT_BVH_MAX_LEAF && bestBin >= 0 ) {
			const float nodeArea = RT_BvhArea( node->bmin, node->bmax );
			if ( nodeArea > 0.0f && 1.0f + bestCost / nodeArea >= (float)n ) {
				node->first = task.start;
				node->count = n;
				continue;
			}
		}

		RT_BvhClearBounds( leftTask.bmin, leftTask.bmax );
		RT_BvhClearBounds( leftTask.cmin, leftTask.cmax );
		RT_BvhClearBounds( rightTask.bmin, rightTask.bmax );
		RT_BvhClearBounds( rightTask.cmin, rightTask.cmax );

		mid = task.start;
		if ( bestBin >= 0 ) {
			uint32_t lo = task.start;
			uint32_t hi = task.end;
			while ( lo < hi ) {
				const uint32_t id = bvh->ids[lo];
				const float *box = &bvh->bounds[id * 6u];
				if ( RT_BvhBin( box[axis] + box[3 + axis], task.cmin[axis], scale ) <= bestBin ) {
					if ( box[0] <= box[3] ) {
						RT_BvhAddBox( leftTask.bmin, leftTask.bmax, box );
						leftTask.cmin[0] = rt_bvh_minf( leftTask.cmin[0], box[0] + box[3] );
						leftTask.cmax[0] = rt_bvh_maxf( leftTask.cmax[0], box[0] + box[3] );
						leftTask.cmin[1] = rt_bvh_minf( leftTask.cmin[1], box[1] + box[4] );
						leftTask.cmax[1] = rt_bvh_maxf( leftTask.cmax[1], box[1] + box[4] );
						leftTask.cmin[2] = rt_bvh_minf( leftTask.cmin[2], box[2] + box[5] );
						leftTask.cmax[2] = rt_bvh_maxf( leftTask.cmax[2], box[2] + box[5] );
					}
					lo++;
				} else {
					if ( box[0] <= box[3] ) {
						RT_BvhAddBox( rightTask.bmin, rightTask.bmax, box );
						rightTask.cmin[0] = rt_bvh_minf( rightTask.cmin[0], box[0] + box[3] );
						rightTask.cmax[0] = rt_bvh_maxf( rightTask.cmax[0], box[0] + box[3] );
						rightTask.cmin[1] = rt_bvh_minf( rightTask.cmin[1], box[1] + box[4] );
						rightTask.cmax[1] = rt_bvh_maxf( rightTask.cmax[1], box[1] + box[4] );
						rightTask.cmin[2] = rt_bvh_minf( rightTask.cmin[2], box[2] + box[5] );
						rightTask.cmax[2] = rt_bvh_maxf( rightTask.cmax[2], box[2] + box[5] );
					}
					hi--;
					bvh->ids[lo] = bvh->ids[hi];
					bvh->ids[hi] = id;
				}
			}
			mid = lo;
		}
		if ( mid <= task.start || mid >= task.end ) {
			// too deep, or the centroids coincide: halve the range and compute child bounds
			mid = task.start + n / 2;
			RT_BvhClearBounds( leftTask.bmin, leftTask.bmax );
			RT_BvhClearBounds( leftTask.cmin, leftTask.cmax );
			RT_BvhClearBounds( rightTask.bmin, rightTask.bmax );
			RT_BvhClearBounds( rightTask.cmin, rightTask.cmax );
			for ( i = task.start; i < mid; i++ ) {
				const float *box = &bvh->bounds[ bvh->ids[i] * 6u ];
				if ( box[0] <= box[3] ) {
					RT_BvhAddBox( leftTask.bmin, leftTask.bmax, box );
					leftTask.cmin[0] = rt_bvh_minf( leftTask.cmin[0], box[0] + box[3] );
					leftTask.cmax[0] = rt_bvh_maxf( leftTask.cmax[0], box[0] + box[3] );
					leftTask.cmin[1] = rt_bvh_minf( leftTask.cmin[1], box[1] + box[4] );
					leftTask.cmax[1] = rt_bvh_maxf( leftTask.cmax[1], box[1] + box[4] );
					leftTask.cmin[2] = rt_bvh_minf( leftTask.cmin[2], box[2] + box[5] );
					leftTask.cmax[2] = rt_bvh_maxf( leftTask.cmax[2], box[2] + box[5] );
				}
			}
			for ( i = mid; i < task.end; i++ ) {
				const float *box = &bvh->bounds[ bvh->ids[i] * 6u ];
				if ( box[0] <= box[3] ) {
					RT_BvhAddBox( rightTask.bmin, rightTask.bmax, box );
					rightTask.cmin[0] = rt_bvh_minf( rightTask.cmin[0], box[0] + box[3] );
					rightTask.cmax[0] = rt_bvh_maxf( rightTask.cmax[0], box[0] + box[3] );
					rightTask.cmin[1] = rt_bvh_minf( rightTask.cmin[1], box[1] + box[4] );
					rightTask.cmax[1] = rt_bvh_maxf( rightTask.cmax[1], box[1] + box[4] );
					rightTask.cmin[2] = rt_bvh_minf( rightTask.cmin[2], box[2] + box[5] );
					rightTask.cmax[2] = rt_bvh_maxf( rightTask.cmax[2], box[2] + box[5] );
				}
			}
		}
		if ( leftTask.bmin[0] > leftTask.bmax[0] ) {
			leftTask.bmin[0] = leftTask.bmin[1] = leftTask.bmin[2] = 1.0f;
			leftTask.bmax[0] = leftTask.bmax[1] = leftTask.bmax[2] = -1.0f;
			leftTask.cmin[0] = leftTask.cmin[1] = leftTask.cmin[2] = 0.0f;
			leftTask.cmax[0] = leftTask.cmax[1] = leftTask.cmax[2] = 0.0f;
		}
		if ( rightTask.bmin[0] > rightTask.bmax[0] ) {
			rightTask.bmin[0] = rightTask.bmin[1] = rightTask.bmin[2] = 1.0f;
			rightTask.bmax[0] = rightTask.bmax[1] = rightTask.bmax[2] = -1.0f;
			rightTask.cmin[0] = rightTask.cmin[1] = rightTask.cmin[2] = 0.0f;
			rightTask.cmax[0] = rightTask.cmax[1] = rightTask.cmax[2] = 0.0f;
		}

		node->first = localNodes;
		node->count = 0;
		rightTask.node = localNodes + 1;
		rightTask.start = mid;
		rightTask.end = task.end;
		rightTask.depth = task.depth + 1;
		tasks[numTasks++] = rightTask;
		leftTask.node = localNodes;
		leftTask.start = task.start;
		leftTask.end = mid;
		leftTask.depth = task.depth + 1;
		tasks[numTasks++] = leftTask;
		localNodes += 2;
	}

	for ( i = 0; i < count; i++ ) {
		const uint32_t id = bvh->ids[i];
		rtBvhTri_t *tri = &bvh->tris[ *triOffset + i ];
		const uint32_t i0 = indices[id * 3u + 0];
		const uint32_t i1 = indices[id * 3u + 1];
		const uint32_t i2 = indices[id * 3u + 2];
		const uint32_t prim = primBias + id;
		uint32_t triFlags = 0u;

		Com_Memset( tri, 0, sizeof( *tri ) );
		if ( i0 < numVertices && i1 < numVertices && i2 < numVertices && bvh->bounds[id * 6u] <= bvh->bounds[id * 6u + 3] ) {
			const float *p0 = vertices[i0].xyz;
			const float *p1 = vertices[i1].xyz;
			const float *p2 = vertices[i2].xyz;
			tri->v0[0] = p0[0]; tri->v0[1] = p0[1]; tri->v0[2] = p0[2];
			tri->v1[0] = p1[0] - p0[0]; tri->v1[1] = p1[1] - p0[1]; tri->v1[2] = p1[2] - p0[2];
			tri->v2[0] = p2[0] - p0[0]; tri->v2[1] = p2[1] - p0[1]; tri->v2[2] = p2[2] - p0[2];
			triFlags = RT_BvhTriFlags( &vertices[i0], dynamic );
		}
		Com_Memcpy( &tri->v0[3], &prim, sizeof( prim ) );
		Com_Memcpy( &tri->v1[3], &triFlags, sizeof( triFlags ) );
	}
	bvh->numNodes += localNodes;
	bvh->numTris += count;
	return qtrue;
}

// Update a single cached tree with unchanged triangle connectivity. Leaves
// retain their triangle order; child bounds are ready before their parent
// because the builder always allocates children after it. Leaf vertex updates
// and leaf AABB refits run in a single fused pass.
static qboolean RT_BvhRefit( rtBvh_t *bvh, const vkRtPackedVertex_t *vertices, uint32_t numVertices,
	const uint32_t *indices, uint32_t count, uint32_t oldBias, uint32_t newBias, qboolean dynamic )
{
	uint32_t i;
	if ( !bvh->numNodes || bvh->numTris != count ) return qfalse;
	for ( i = bvh->numNodes; i-- > 0; ) {
		rtBvhNode_t *n = &bvh->nodes[i];
		if ( n->count ) {
			float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
			float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
			uint32_t j;
			const uint32_t end = n->first + n->count;
			if ( n->first > count || n->count > count - n->first ) return qfalse;
			for ( j = n->first; j < end; j++ ) {
				rtBvhTri_t *tri = &bvh->tris[j];
				uint32_t prim, local, i0, i1, i2, triFlags;
				const float *p0, *p1, *p2;
				float a, b, c;

				Com_Memcpy( &prim, &tri->v0[3], sizeof( prim ) );
				if ( prim < oldBias || prim - oldBias >= count ) return qfalse;
				local = prim - oldBias;
				i0 = indices[local * 3u + 0];
				i1 = indices[local * 3u + 1];
				i2 = indices[local * 3u + 2];
				if ( i0 >= numVertices || i1 >= numVertices || i2 >= numVertices ) return qfalse;
				p0 = vertices[i0].xyz;
				p1 = vertices[i1].xyz;
				p2 = vertices[i2].xyz;
				if ( !RT_BvhVec3Finite( p0 ) || !RT_BvhVec3Finite( p1 ) || !RT_BvhVec3Finite( p2 ) ) {
					return qfalse;
				}
				a = p0[0]; b = p1[0]; c = p2[0];
				tri->v0[0] = a; tri->v1[0] = b - a; tri->v2[0] = c - a;
				bmin[0] = rt_bvh_minf( bmin[0], rt_bvh_minf( a, rt_bvh_minf( b, c ) ) );
				bmax[0] = rt_bvh_maxf( bmax[0], rt_bvh_maxf( a, rt_bvh_maxf( b, c ) ) );

				a = p0[1]; b = p1[1]; c = p2[1];
				tri->v0[1] = a; tri->v1[1] = b - a; tri->v2[1] = c - a;
				bmin[1] = rt_bvh_minf( bmin[1], rt_bvh_minf( a, rt_bvh_minf( b, c ) ) );
				bmax[1] = rt_bvh_maxf( bmax[1], rt_bvh_maxf( a, rt_bvh_maxf( b, c ) ) );

				a = p0[2]; b = p1[2]; c = p2[2];
				tri->v0[2] = a; tri->v1[2] = b - a; tri->v2[2] = c - a;
				bmin[2] = rt_bvh_minf( bmin[2], rt_bvh_minf( a, rt_bvh_minf( b, c ) ) );
				bmax[2] = rt_bvh_maxf( bmax[2], rt_bvh_maxf( a, rt_bvh_maxf( b, c ) ) );

				prim = newBias + local;
				triFlags = RT_BvhTriFlags( &vertices[i0], dynamic );
				Com_Memcpy( &tri->v0[3], &prim, sizeof( prim ) );
				Com_Memcpy( &tri->v1[3], &triFlags, sizeof( triFlags ) );
			}
			n->bmin[0] = bmin[0]; n->bmin[1] = bmin[1]; n->bmin[2] = bmin[2];
			n->bmax[0] = bmax[0]; n->bmax[1] = bmax[1]; n->bmax[2] = bmax[2];
		} else {
			const rtBvhNode_t *left, *right;
			if ( n->first <= i || n->first >= bvh->numNodes - 1 ) return qfalse;
			left = &bvh->nodes[n->first];
			right = &bvh->nodes[n->first + 1];
			n->bmin[0] = rt_bvh_minf( left->bmin[0], right->bmin[0] );
			n->bmin[1] = rt_bvh_minf( left->bmin[1], right->bmin[1] );
			n->bmin[2] = rt_bvh_minf( left->bmin[2], right->bmin[2] );
			n->bmax[0] = rt_bvh_maxf( left->bmax[0], right->bmax[0] );
			n->bmax[1] = rt_bvh_maxf( left->bmax[1], right->bmax[1] );
			n->bmax[2] = rt_bvh_maxf( left->bmax[2], right->bmax[2] );
		}
	}
	return qtrue;
}

// Expected traversal work relative to the root area. Pure translation and
// uniform scale leave this unchanged; deformation that makes child boxes
// overlap substantially triggers a rebuild in the caller.
static float RT_BvhCost( const rtBvh_t *bvh )
{
	double cost = 0.0;
	uint32_t i;
	float rootArea;
	if ( !bvh->numNodes ) return 0.0f;
	rootArea = RT_BvhArea( bvh->nodes[0].bmin, bvh->nodes[0].bmax );
	for ( i = 0; i < bvh->numNodes; i++ ) {
		const rtBvhNode_t *n = &bvh->nodes[i];
		cost += (double)RT_BvhArea( n->bmin, n->bmax ) * ( n->count ? n->count : 1u );
	}
	return rootArea > 0.0f ? (float)( cost / rootArea ) : 0.0f;
}
