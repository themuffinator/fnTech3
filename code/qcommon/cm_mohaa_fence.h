/*
===========================================================================
Copyright (C) 2026 fnTech3 contributors

This file is part of fnTech3 and is distributed under the terms of the GNU
General Public License, version 2 or (at your option) any later version.

Medal of Honor's fence-mask collision for point traces through CONTENTS_FENCE
brushes (see cm_mohaa_fence.c).
===========================================================================
*/
#ifndef FNTECH3_CM_MOHAA_FENCE_H
#define FNTECH3_CM_MOHAA_FENCE_H

#include "bsp_mohaa.h"

/* 2015's fence brush content and backside exit surface flags (measured across
 * all 54 retail 1.00 maps and OpenMoHAA's surfaceflags.h, reference only). */
#define MOHAA_CONTENTS_FENCE		0x2000
#define MOHAA_SURF_BACKSIDE			0x10000000

#define MOHAA_FENCEMASK_VERSION		1
#define MOHAA_FENCEMASK_MAX_DIM		4096

typedef struct cmMOHAAFenceMask_s {
	char						name[MAX_QPATH];
	int							width;
	int							height;
	byte						*data;
	qboolean					alwaysPass;
	struct cmMOHAAFenceMask_s	*next;
} cmMOHAAFenceMask_t;

typedef struct cmMOHAAFence_s {
	int						numShaders;
	cmMOHAAFenceMask_t		**shaderMasks;
	int						numEquations;
	dsideEquationMOHAA_t	*equations;
	int						numBrushSides;
	int						*sideEquations;
	cmMOHAAFenceMask_t		*maskCache;
} cmMOHAAFence_t;

/* Pure decoders and sampler exposed for direct unit testing as well as
 * collision loading/tracing. */
qboolean	CM_MOHAA_DecodeFenceMaskFCM( const byte *buffer, int length,
				int *outWidth, int *outHeight, const byte **outBits, int *outBitBytes );
qboolean	CM_MOHAA_DecodeFenceMaskTGA( const byte *buffer, int length,
				void *( *allocFn )( int ),
				int *outWidth, int *outHeight, byte **outBits,
				qboolean *outAllOpaque, qboolean *outAllTransparent );
qboolean	CM_MOHAA_DecodeFenceMaskFTX( const byte *buffer, int length,
				void *( *allocFn )( int ),
				int *outWidth, int *outHeight, byte **outBits,
				qboolean *outAllOpaque, qboolean *outAllTransparent );
qboolean	CM_MOHAA_SampleFenceMask( const cmMOHAAFenceMask_t *mask,
				const dsideEquationMOHAA_t *eq, const vec3_t hitPos );

#ifndef CM_MOHAA_FENCE_STANDALONE
void		CMod_LoadMOHAAFence( const mohaa_translation_t *translation );
qboolean	CM_MOHAA_TraceThroughFence( const vec3_t start, const vec3_t end,
				const void *brushSide, float traceFraction );
qboolean	CM_MOHAA_TraceThroughFenceReadOnly( const cmMOHAAFence_t *fence,
				const void *brushSidesBase, const vec3_t start, const vec3_t end,
				const void *brushSide, float traceFraction );
#endif

#endif
