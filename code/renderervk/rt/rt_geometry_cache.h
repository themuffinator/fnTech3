/* Copyright (C) 2026 fnTech3 contributors. GPL-2.0-or-later. */
/* Included by vk.c after the model extractors. Entries are model-space poses,
 * not world-space entities. Every append applies THIS frame's transform, and
 * RT_ExtractDynamic subsequently stamps current colour, lighting and motion.
 * Exact pose keys deliberately never quantize backlerp or throttle BODY. */
#define RT_GEOMETRY_CACHE_SLOTS 64
#define RT_GEOMETRY_CACHE_ENTRY_BYTES (1024u * 1024u)
#define RT_GEOMETRY_CACHE_MAX_BYTES (16u * 1024u * 1024u)
#define RT_GEOMETRY_CACHE_TOPOLOGY_MATS 16

#ifndef RT_CACHE_INLINE
#ifdef ID_INLINE
#define RT_CACHE_INLINE ID_INLINE
#else
#define RT_CACHE_INLINE
#endif
#endif

typedef struct {
	const model_t *model;
	int handle, frame, oldFrame, skin, skinNum, shader, wrap, blink, skinning;
	float backlerp;
} rtGeometryKey_t;
typedef struct {
	rtGeometryKey_t key;
	vkRtCpuGeometry_t geometry;
	uint64_t used;
	size_t bytes;
	uint64_t topologyHash;
	uint32_t topologyMaterials[RT_GEOMETRY_CACHE_TOPOLOGY_MATS];
	uint32_t topologyMaterialGen;
	uint32_t topologyMaterialCount;
	qboolean topologyValid;
} rtGeometryCacheEntry_t;
static rtGeometryCacheEntry_t s_rtGeometryCache[RT_GEOMETRY_CACHE_SLOTS];
static uint64_t s_rtGeometryClock, s_rtGeometryHits, s_rtGeometryMisses;
static size_t s_rtGeometryBytes;

static void RT_GeometryCacheClear( void )
{
	int i;
	for ( i = 0; i < RT_GEOMETRY_CACHE_SLOTS; ++i ) {
		vk_rt_cpu_geometry_free( &s_rtGeometryCache[i].geometry );
	}
	Com_Memset( s_rtGeometryCache, 0, sizeof( s_rtGeometryCache ) );
	s_rtGeometryClock = s_rtGeometryHits = s_rtGeometryMisses = 0;
	s_rtGeometryBytes = 0;
}

static void RT_GeometryCacheEvict( rtGeometryCacheEntry_t *entry )
{
	if ( !entry || !entry->used ) return;
	if ( s_rtGeometryBytes >= entry->bytes ) s_rtGeometryBytes -= entry->bytes;
	else s_rtGeometryBytes = 0;
	vk_rt_cpu_geometry_free( &entry->geometry );
	entry->used = 0;
	entry->bytes = 0;
	entry->topologyValid = qfalse;
	entry->topologyMaterialCount = 0;
}

static qboolean RT_GeometryKey( const trRefEntity_t *ent, rtGeometryKey_t *key )
{
	const model_t *model;
	if ( !ent || ent->e.reType != RT_MODEL || ent->e.hModel <= 0 ||
		ri.gameId == COM_GAME_QUAKE3_IHV ) return qfalse;
	model = R_GetModelByHandle( ent->e.hModel );
	/* MDS/ET have torso, bone and procedural pose inputs beyond frame/backlerp.
	 * They keep their shared skeletal pose routines until a complete key exists.
	 * Medal of Honor's and Alice's TIKI poses blend animations and bone
	 * controllers outside frame/backlerp, so they are skinned afresh each frame. */
	if ( !model || ( model->type != MOD_BRUSH && model->type != MOD_MESH &&
		model->type != MOD_MDR && model->type != MOD_IQM ) ) return qfalse;
	/* A Raven Ghoul2 body is a runtime MDR: always frame 0, its bones
	 * rewritten in place each pose, so its key never changes as it moves. */
	if ( model->type == MOD_MDR && R_ModelIsRuntimeMDR( ent->e.hModel ) ) return qfalse;
	Com_Memset( key, 0, sizeof( *key ) );
	key->model = model;
	key->handle = ent->e.hModel;
	key->frame = ent->e.frame;
	key->oldFrame = ent->e.oldframe;
	key->backlerp = ent->e.backlerp;
	key->skin = ent->e.customSkin;
	key->skinNum = ent->e.skinNum;
	key->shader = ent->e.customShader;
	key->wrap = ent->e.renderfx & RF_WRAP_FRAMES;
	key->blink = ent->e.rtcw.blink;
	key->skinning = r_rt_iqm_skinning ? r_rt_iqm_skinning->integer : 1;
	if ( model->type == MOD_BRUSH ) {
		key->frame = key->oldFrame = 0;
		key->backlerp = 0.0f;
	}
	return qtrue;
}

static RT_CACHE_INLINE qboolean RT_AppendCachedGeometry( vkRtCpuGeometry_t *dst, const vkRtCpuGeometry_t *src,
	const trRefEntity_t *ent )
{
	uint32_t v, i, first = dst->numVertices, material = dst->numMaterials;
	if ( !vk_rt_cpu_geometry_reserve( dst, src->numVertices, src->numIndices ) ||
		!vk_rt_cpu_geometry_reserve_materials( dst, src->numMaterials ) ) return qfalse;
	for ( i = 0; i < src->numMaterials; ++i ) {
		dst->materials[material + i] = src->materials[i];
		dst->materialShaders[material + i] = src->materialShaders[i];
	}
	for ( v = 0; v < src->numVertices; ++v ) {
		dst->vertices[first + v] = src->vertices[v];
		dst->vertices[first + v].materialIndex += material;
	}
	for ( i = 0; i < src->numIndices; ++i ) dst->indices[dst->numIndices + i] = first + src->indices[i];
	dst->numMaterials += src->numMaterials;
	dst->numVertices += src->numVertices;
	dst->numIndices += src->numIndices;
	dst->sourceTriangleCount += src->sourceTriangleCount;
	dst->maskedTriangleCount += src->maskedTriangleCount;
	dst->anyHitTriangleCount += src->anyHitTriangleCount;
	dst->sourceEntityCount += src->sourceEntityCount;
	vk_rt_transform_geometry_range( dst, first, ent );
	return qtrue;
}

static rtGeometryCacheEntry_t *RT_GeometryCacheCommit( rtGeometryCacheEntry_t *entry,
	const rtGeometryKey_t *key, vkRtCpuGeometry_t *extracted, size_t bytes )
{
	if ( !entry || bytes > RT_GEOMETRY_CACHE_ENTRY_BYTES ) {
		vk_rt_cpu_geometry_free( extracted );
		return NULL;
	}
	RT_GeometryCacheEvict( entry );
	while ( s_rtGeometryBytes + bytes > RT_GEOMETRY_CACHE_MAX_BYTES ) {
		rtGeometryCacheEntry_t *victim = NULL;
		uint64_t oldest = UINT64_MAX;
		int i;
		for ( i = 0; i < RT_GEOMETRY_CACHE_SLOTS; ++i ) {
			rtGeometryCacheEntry_t *e = &s_rtGeometryCache[i];
			if ( e->used && e->used < oldest ) {
				oldest = e->used;
				victim = e;
			}
		}
		if ( !victim ) break;
		RT_GeometryCacheEvict( victim );
	}
	entry->geometry = *extracted;
	entry->key = *key;
	entry->used = ++s_rtGeometryClock;
	entry->bytes = bytes;
	entry->topologyValid = qfalse;
	entry->topologyMaterialCount = 0;
	s_rtGeometryBytes += bytes;
	return entry;
}

/* Returns 1 when model-space geometry is ready (in *outEntry or *outTemp),
 * 0 when the entity is not cacheable, or -1 on extraction failure. */
static int RT_GeometryCacheAcquire( const trRefEntity_t *ent, rtGeometryCacheEntry_t **outEntry,
	vkRtCpuGeometry_t *outTemp, rtGeometryKey_t *outKey, rtGeometryCacheEntry_t **outSlot, size_t *outBytes )
{
	rtGeometryKey_t key;
	rtGeometryCacheEntry_t *entry = NULL;
	vkRtCpuGeometry_t extracted;
	uint64_t oldest = UINT64_MAX;
	int i;

	*outEntry = NULL;
	*outSlot = NULL;
	*outBytes = 0;
	vk_rt_cpu_geometry_init( outTemp );
	if ( !RT_GeometryKey( ent, &key ) ) {
		return 0;
	}
	for ( i = 0; i < RT_GEOMETRY_CACHE_SLOTS; ++i ) {
		rtGeometryCacheEntry_t *e = &s_rtGeometryCache[i];
		if ( e->used && !memcmp( &e->key, &key, sizeof( key ) ) ) {
			e->used = ++s_rtGeometryClock;
			++s_rtGeometryHits;
			*outEntry = e;
			return 1;
		}
		if ( e->used < oldest ) { oldest = e->used; entry = e; }
	}
	++s_rtGeometryMisses;
	vk_rt_cpu_geometry_init( &extracted );
	{
		trRefEntity_t local = *ent;
		VectorClear( local.e.origin );
		AxisClear( local.e.axis );
		local.e.nonNormalizedAxes = qfalse;
		if ( !vk_rt_extract_dynamic_model_entity_geometry( &extracted, &local, NULL ) ) {
			vk_rt_cpu_geometry_free( &extracted );
			return -1;
		}
	}
	*outTemp = extracted;
	*outKey = key;
	*outSlot = entry;
	*outBytes = (size_t)extracted.vertexCapacity * sizeof( vkRtPackedVertex_t ) +
		(size_t)extracted.indexCapacity * sizeof( uint32_t ) +
		(size_t)extracted.materialCapacity * ( sizeof( vkRtMaterial_t ) + sizeof( shader_t * ) );
	return 1;
}

static RT_CACHE_INLINE qboolean vk_rt_append_dynamic_model_entity_geometry( vkRtCpuGeometry_t *geometry,
	const trRefEntity_t *ent, uint32_t *outModelCount )
{
	rtGeometryCacheEntry_t *hit = NULL, *slot = NULL;
	rtGeometryKey_t key;
	vkRtCpuGeometry_t extracted;
	size_t bytes = 0;
	int status;
	qboolean result;

	if ( !geometry ) {
		return vk_rt_extract_dynamic_model_entity_geometry( geometry, ent, outModelCount );
	}
	status = RT_GeometryCacheAcquire( ent, &hit, &extracted, &key, &slot, &bytes );
	if ( status == 0 ) {
		return vk_rt_extract_dynamic_model_entity_geometry( geometry, ent, outModelCount );
	}
	if ( status < 0 ) {
		return qfalse;
	}
	if ( hit ) {
		if ( outModelCount ) ++*outModelCount;
		return RT_AppendCachedGeometry( geometry, &hit->geometry, ent );
	}
	result = RT_AppendCachedGeometry( geometry, &extracted, ent );
	if ( result && outModelCount ) ++*outModelCount;
	if ( !result ) {
		vk_rt_cpu_geometry_free( &extracted );
	} else {
		RT_GeometryCacheCommit( slot, &key, &extracted, bytes );
	}
	return result;
}
