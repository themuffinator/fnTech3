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

#ifndef TR_LOCAL_H
#define TR_LOCAL_H

#define USE_VBO				// store static world geometry in VBO
#define USE_FOG_ONLY
#define USE_FOG_COLLAPSE	// not compatible with legacy dlights
#if defined (USE_VBO) && !defined(USE_FOG_ONLY)
#define USE_FOG_ONLY
#endif
#define USE_LEGACY_DLIGHTS	// vq3 dynamic lights
#define USE_PMLIGHT			// promode dynamic lights via \r_dlightMode 1|2
#define MAX_REAL_DLIGHTS	(MAX_DLIGHTS*2)
#define MAX_LITSURFS		(MAX_DRAWSURFS)
#define DLIGHT_SHADOW_FACES	6
#define	MAX_FLARES			256

#define MAX_TEXTURE_SIZE	2048 // must be less or equal to 32768

#define USE_BUFFER_CLEAR	/* clear attachments on render pass begin */

#ifdef USE_VBO
#define USE_VBO_GRID		/* put SF_GRID to VBO */
#endif

//#define USE_TESS_NEEDS_NORMAL
//#define USE_TESS_NEEDS_ST2

#include "../qcommon/q_shared.h"
#include "../qcommon/qfiles.h"
#include "../renderercommon/tr_raven_bsp_format.h"
#include "../qcommon/qcommon.h"
#include "../renderercommon/tr_public.h"
#include "../renderercommon/tr_profile_clock.h"
#include "../renderercommon/tr_profile_spans.h"
#include "../renderercommon/tr_q3_ihv_fog.h"
#include "../renderercommon/tr_q3_ihv_model_light.h"
#include "../renderercommon/tr_ritual_model_light.h"
#include "../renderercommon/tr_stvef_scissor.h"
#include "../renderercommon/tr_dlight_shadow.h"
#include "../renderercommon/tr_ql_cvars.h"
#include "../renderercommon/tr_global_fog.h"
#include "../renderercommon/tr_wolfet_global_fog.h"
#include "../renderercommon/tr_wolfet_decal.h"
#include "../renderercommon/tr_rtcw_fog_view.h"
#include "../renderercommon/tr_rtcw_world_shader.h"
#include "../renderercommon/tr_liquid.h"
#include "../renderercommon/tr_jedi_sprite.h"
#include "../renderercommon/tr_underwater.h"
#include "tr_common.h"
#include "iqm.h"


#ifdef USE_VULKAN
#include "vk.h"
// GL constants substitutions
typedef enum {
	GL_NEAREST,
	GL_LINEAR,
	GL_NEAREST_MIPMAP_NEAREST,
	GL_LINEAR_MIPMAP_NEAREST,
	GL_NEAREST_MIPMAP_LINEAR,
	GL_LINEAR_MIPMAP_LINEAR,
	GL_MODULATE,
	GL_ADD,
	GL_ADD_NONIDENTITY,

	GL_BLEND_MODULATE,
	GL_BLEND_ADD,
	GL_BLEND_ALPHA,
	GL_BLEND_ONE_MINUS_ALPHA,
	GL_BLEND_MIX_ALPHA, // SRC_ALPHA + ONE_MINUS_SRC_ALPHA
	GL_BLEND_MIX_ONE_MINUS_ALPHA, // ONE_MINUS_SRC_ALPHA + SRC_ALPHA

	GL_BLEND_DST_COLOR_SRC_ALPHA, // GLS_SRCBLEND_DST_COLOR + GLS_DSTBLEND_SRC_ALPHA

	GL_DECAL,
	GL_BACK_LEFT,
	GL_BACK_RIGHT
} glCompat;

#define GL_INDEX_TYPE		uint32_t
#define GLint				int
#define GLuint				unsigned int
#define GLboolean			VkBool32
#else
#define GL_INDEX_TYPE		GL_UNSIGNED_INT
#endif

typedef uint32_t glIndex_t;

#define	REFENTITYNUM_BITS	12	// as we actually using only 1 bit for dlight mask in opengl1 renderer
#define	REFENTITYNUM_MASK	((1<<REFENTITYNUM_BITS) - 1)
// the last N-bit number (2^REFENTITYNUM_BITS - 1) is reserved for the special world refentity,
//  and this is reflected by the value of MAX_REFENTITIES (which therefore is not a power-of-2)
#define	MAX_REFENTITIES		((1<<REFENTITYNUM_BITS) - 1)
#define	REFENTITYNUM_WORLD	((1<<REFENTITYNUM_BITS) - 1)
// 14 bits
// can't be increased without changing bit packing for drawsurfs
// see QSORT_SHADERNUM_SHIFT
#define SHADERNUM_BITS	14
#define MAX_SHADERS		(1<<SHADERNUM_BITS)
#define SHADERNUM_MASK	(MAX_SHADERS-1)

typedef struct dlight_s {
	struct shader_s *rtcwShader;
	int rtcwOverdraw;
	vec3_t	origin;
	vec3_t	origin2;
	vec3_t	dir;		// origin2 - origin

	vec3_t	color;				// range from 0.0 to 1.0, should be color normalized
	float	radius;

	vec3_t	transformed;		// origin in local coordinate system
	vec3_t	transformed2;		// origin2 in local coordinate system
	int		additive;			// texture detail is lost tho when the lightmap is dark
	qboolean linear;
	// a static map spot (R_AddStaticMapLightsToScene): a linear light lit
	// from its origin and only inside its cone (renderercommon/
	// tr_spot_cone.h); qfalse for every other light
	qboolean spot;
	float	spotCosOuter;		// cosines of the cone's outer and inner
	float	spotCosInner;		// half-angles
	// American McGee's Alice: the lens flare its client game asked for (type
	// bits 1 and 2), drawn from the light's own origin and colour
	int		aliceFlare;
	vec3_t	aliceFlareOrigin;
	vec3_t	aliceFlareColor;
	// Alice and F.A.K.K.2: the radius and colour the client game gave the
	// light, before r_dlightScale, r_dlightIntensity and the colour controls;
	// a radius of 0 for every other light
	float	ritualRadius;
	vec3_t	ritualColor;
	qboolean castsRtShadows;	// RT visibility policy; raster lighting remains unchanged
	unsigned int sourceFlags;	// DLIGHT_SOURCE_* provenance; sources may participate in multiple paths
#ifdef USE_PMLIGHT
	struct litSurf_s	*head;
	struct litSurf_s	*tail;
	// this view's frustum holds none of the light's reach, so it lights
	// none of the view's surfaces (renderercommon/tr_dlight_view_cull.h)
	qboolean outsideView;
	qboolean shadowEligible;
	qboolean shadowPlanned;
	int shadowIndex;
	int shadowAtlasBaseFace;
	int shadowAtlasFaceSize;
	int shadowAtlasX[DLIGHT_SHADOW_FACES];
	int shadowAtlasY[DLIGHT_SHADOW_FACES];
	int shadowReceiverCount;
	float shadowPriority;
	float shadowPriorityMultiplier;
	float shadowProjectionFar;
	int shadowSpotSource;
	int shadowSpotSourceIndex;
#endif
} dlight_t;

typedef struct {
	dlight_t *targetLight;
	dlight_t cullLight;
	qboolean overflow;
} dlightShadowCasterContext_t;

#define DLIGHT_SOURCE_GAME		0x00000001u
#define DLIGHT_SOURCE_STATIC		0x00000002u
#define DLIGHT_SOURCE_SURFACE	0x00000004u

#ifdef USE_PMLIGHT
typedef struct {
	int maxLights;
	int totalFaces;
	int faceSize;
	int columns;
	int rows;
	int width;
	int height;
} dlightShadowAtlasLayout_t;

typedef struct {
	int cascadeCount;
	int cascadeSize;
	int width;
	int height;
} csmShadowAtlasLayout_t;

#define SPOT_SHADOW_MIN_TILE_SIZE 64
#define SPOT_SHADOW_MAX_TILE_SIZE 1024
#define SPOT_SHADOW_MAX_LIGHTS 64

typedef struct {
	int maxLights;
	int tileSize;
	int columns;
	int rows;
	int width;
	int height;
} spotShadowAtlasLayout_t;
#endif


// a trRefEntity_t has all the information passed in by
// the client game, as well as some locally derived info
typedef struct {
	refEntity_t	e;

	float		axisLength;		// compensate for non-normalized axis
#ifdef USE_LEGACY_DLIGHTS
	int			needDlights;	// 1 for bmodels that touch a dlight
#endif
	qboolean	lightingCalculated;
	vec3_t		lightDir;		// normalized direction towards light
	vec3_t		ambientLight;	// color normalized to 0-255
	int			ambientLightInt;	// 32 bit rgba packed
	vec3_t		directedLight;
	vec3_t		csmSunLight;	// estimated grid sun before dynamic lights
#ifdef USE_PMLIGHT
	vec3_t		shadowLightDir;	// normalized direction towards light
#endif
	qboolean	intShaderTime;
	// American McGee's Alice: a TIKI model's level of detail, one for the
	// main view and one for portal views, as retail keeps (entity +0x200,
	// +0x204); set by R_AddAliceTikiSurfaces for the view that draws it
	float		aliceLod[2];
} trRefEntity_t;


typedef struct {
	vec3_t		origin;			// in world coordinates
	vec3_t		axis[3];		// orientation in world
	vec3_t		viewOrigin;		// viewParms->or.origin in local coordinates
	float		modelMatrix[16];
} orientationr_t;

//===============================================================================

typedef enum {
	SS_BAD,
	SS_PORTAL,			// mirrors, portals, viewscreens
	SS_ENVIRONMENT,		// sky box
	SS_OPAQUE,			// opaque

	SS_DECAL,			// scorch marks, etc.
	SS_SEE_THROUGH,		// ladders, grates, grills that may have small blended edges
						// in addition to alpha test
	SS_BANNER,

	SS_FOG,

	SS_UNDERWATER,		// for items that should be drawn in front of the water plane

	SS_BLEND0,			// regular transparency and filters
	SS_BLEND1,			// generally only used for additive type effects
	SS_BLEND2,
	SS_BLEND3,

	SS_BLEND6,
	SS_STENCIL_SHADOW,
	SS_ALMOST_NEAREST,	// gun smoke puffs

	SS_NEAREST			// blood blobs
} shaderSort_t;


#define MAX_SHADER_STAGES 8

typedef enum {
	GF_NONE,

	GF_SIN,
	GF_SQUARE,
	GF_TRIANGLE,
	GF_SAWTOOTH, 
	GF_INVERSE_SAWTOOTH, 

	GF_NOISE,
	GF_RANDOM	// Elite Force: base or base + amplitude, at random each millisecond

} genFunc_t;


typedef enum {
	DEFORM_NONE,
	DEFORM_WAVE,
	DEFORM_NORMALS,
	DEFORM_BULGE,
	DEFORM_MOVE,
	DEFORM_PROJECTION_SHADOW,
	DEFORM_AUTOSPRITE,
	DEFORM_AUTOSPRITE2,
	DEFORM_TEXT0,
	DEFORM_TEXT1,
	DEFORM_TEXT2,
	DEFORM_TEXT3,
	DEFORM_TEXT4,
	DEFORM_TEXT5,
	DEFORM_TEXT6,
	DEFORM_TEXT7,
	// American McGee's Alice: waves the normals, not the positions
	// (`deformVertexes wavenormal`, retail type 16, alice.exe 0x0048dfee)
	DEFORM_ALICE_WAVENORMAL,
	// Medal of Honor (see code/renderercommon/tr_mohaa_shade.h)
	DEFORM_MOHAA_FLAP_S,			// swung along the normal by s
	DEFORM_MOHAA_FLAP_T,			// ... by t
	DEFORM_MOHAA_LIGHTGLOW			// sprites pulled toward the viewer
} deform_t;

typedef enum {
	AGEN_IDENTITY,
	AGEN_SKIP,
	AGEN_ENTITY,
	AGEN_ONE_MINUS_ENTITY,
	AGEN_VERTEX,
	AGEN_ONE_MINUS_VERTEX,
	AGEN_LIGHTING_SPECULAR,
	AGEN_WAVEFORM,
	AGEN_PORTAL,
	AGEN_CONST,
	AGEN_RTCW_NORMALZFADE,
	// American McGee's Alice (see code/renderercommon/tr_alice_shader.h)
	AGEN_ALICE_DOT,					// facing the viewer, scaled into a range
	AGEN_ALICE_ONE_MINUS_DOT,		// grazing the viewer, scaled into a range
	AGEN_ALICE_GLOBAL,				// the last SetColor's alpha
	AGEN_ALICE_SKY_ALPHA,			// the view's sky alpha
	AGEN_ALICE_ONE_MINUS_SKY_ALPHA,
	// Medal of Honor (see code/renderercommon/tr_mohaa_shade.h)
	AGEN_MOHAA_DIST_FADE,			// opaque near the viewer, clear past a range
	AGEN_MOHAA_ONE_MINUS_DIST_FADE,
	AGEN_MOHAA_SCOORD,				// from s, scaled and held between caps
	AGEN_MOHAA_TCOORD,				// ... from t
	AGEN_MOHAA_COLOR_PASS			// `oneMinusVertex`: the colour pass's alpha
} alphaGen_t;

typedef enum {
	CGEN_BAD,
	CGEN_IDENTITY_LIGHTING,	// tr.identityLight
	CGEN_IDENTITY,			// always (1,1,1,1)
	CGEN_ENTITY,			// grabbed from entity's modulate field
	CGEN_ONE_MINUS_ENTITY,	// grabbed from 1 - entity.modulate
	CGEN_EXACT_VERTEX,		// tess.vertexColors
	CGEN_VERTEX,			// tess.vertexColors * tr.identityLight
	CGEN_ONE_MINUS_VERTEX,
	CGEN_WAVEFORM,			// programmatically generated
	CGEN_LIGHTING_DIFFUSE,
	CGEN_FOG,				// standard fog
	CGEN_CONST,				// fixed color
	// American McGee's Alice (see code/renderercommon/tr_alice_shader.h)
	CGEN_ALICE_GLOBAL,		// the last SetColor's colour
	CGEN_ALICE_COLORWAVE,	// a waveform times a fixed colour
	// Medal of Honor (see code/renderercommon/tr_mohaa_shade.h)
	CGEN_MOHAA_DOT,			// facing the viewer, scaled into a range
	CGEN_MOHAA_ONE_MINUS_DOT,
	CGEN_MOHAA_SCOORD,		// from s, scaled and held between caps
	CGEN_MOHAA_TCOORD,		// ... from t
	CGEN_MOHAA_LIGHTING		// the map's colours on the world, else diffuse lighting
} colorGen_t;

typedef enum {
	TCGEN_BAD,
	TCGEN_IDENTITY,			// clear to 0,0
	TCGEN_LIGHTMAP,
	TCGEN_TEXTURE,
	TCGEN_ENVIRONMENT_MAPPED,
	TCGEN_ENVIRONMENT_MAPPED_FP, // with correct first-person mapping
	TCGEN_FOG,
	TCGEN_VECTOR,			// S and T from world coordinates
	// Medal of Honor: the environment reflected in world space
	// (code/renderercommon/tr_mohaa_shade.h)
	TCGEN_MOHAA_ENVIRONMENT_MODEL
} texCoordGen_t;

typedef enum {
	ACFF_NONE,
	ACFF_MODULATE_RGB,
	ACFF_MODULATE_RGBA,
	ACFF_MODULATE_ALPHA
} acff_t;

typedef struct {
	float base;
	float amplitude;
	float phase;
	float frequency;

	genFunc_t	func;
} waveForm_t;

#define TR_MAX_TEXMODS 4

typedef enum {
	TMOD_NONE,
	TMOD_TRANSFORM,
	TMOD_TURBULENT,
	TMOD_SCROLL,
	TMOD_SCALE,
	TMOD_STRETCH,
	TMOD_ROTATE,
	TMOD_ENTITY_TRANSLATE,
	TMOD_OFFSET,
	TMOD_SCALE_OFFSET,
	TMOD_OFFSET_SCALE,
	// American McGee's Alice (see code/renderercommon/tr_alice_shader.h)
	TMOD_ALICE_SCROLL,		// scroll whose speeds may come from the entity
	TMOD_ALICE_ROTATE,		// rotate whose speed comes from the entity
	TMOD_ALICE_OFFSET,		// offset whose components may come from the entity
	TMOD_ALICE_MACRO,		// planar projection by the normal's base axis
	TMOD_ALICE_PARALLAX,	// shifted by the viewer's position
	// Medal of Honor (see code/renderercommon/tr_mohaa_shade.h)
	TMOD_MOHAA_WAVETRANS,	// s shifted by a waveform
	TMOD_MOHAA_WAVETRANT,	// t shifted by a waveform
	TMOD_MOHAA_BULGE,		// parsed; changes nothing
} texMod_t;

#define	MAX_SHADER_DEFORMS	3
typedef struct {
	deform_t	deformation;			// vertex coordinate modification type

	vec3_t		moveVector;
	waveForm_t	deformationWave;
	float		deformationSpread;

	float		bulgeWidth;
	float		bulgeHeight;
	float		bulgeSpeed;
} deformStage_t;


typedef struct {
	texMod_t		type;

	union {

		// used for TMOD_TURBULENT and TMOD_STRETCH
		waveForm_t		wave;

		// used for TMOD_TRANSFORM
		struct {
			float		matrix[2][2];	// s' = s * m[0][0] + t * m[1][0] + trans[0]
			float		translate[2];	// t' = s * m[0][1] + t * m[0][1] + trans[1]
		};

		// used for TMOD_SCALE, TMOD_OFFSET, TMOD_SCALE_OFFSET
		struct {
			float		scale[2];		// s' = s * scale[0] + offset[0]
			float		offset[2];		// t' = t * scale[1] + offset[1]
		};

		// used for TMOD_SCROLL
		float			scroll[2];		// s' = s + scroll[0] * time
										// t' = t + scroll[1] * time
		// used for TMOD_ROTATE
		// + = clockwise
		// - = counterclockwise
		float			rotateSpeed;

	};

} texModInfo_t;


#define MAX_IMAGE_ANIMATIONS		64
#define MAX_IMAGE_ANIMATIONS_VQ3	8

#define LIGHTMAP_INDEX_NONE			0
#define LIGHTMAP_INDEX_SHADER		1
#define LIGHTMAP_INDEX_OFFSET		2

typedef struct {
	image_t			*image[MAX_IMAGE_ANIMATIONS];
	int				numImageAnimations;
	double			imageAnimationSpeed;	// -EC- set to double

	texCoordGen_t	tcGen;
	vec3_t			tcGenVectors[2];

	int				numTexMods;
	texModInfo_t	*texMods;

	waveForm_t		rgbWave;
	colorGen_t		rgbGen;

	waveForm_t		alphaWave;
	alphaGen_t		alphaGen;

	color4ub_t		constantColor;			// for CGEN_CONST and AGEN_CONST
	float rtcwNormalZBounds[2];

	acff_t			adjustColorsForFog;

	int				videoMapHandle;
	int				lightmap;				// LIGHTMAP_INDEX_NONE, LIGHTMAP_INDEX_SHADER, LIGHTMAP_INDEX_OFFSET
	qboolean		vertexLightmap;			// vertex-lit replacement for a world lightmap
	qboolean		isVideoMap;
	unsigned int 	isScreenMap : 1;
	unsigned int 	dlight : 1;
	// American McGee's Alice: `animMapOnce` stops on its last frame, and
	// `frameFromEntity` takes the frame from the entity (retail bundle
	// +0x138 bit 0 and +0x134)
	unsigned int	aliceAnimMapOnce : 1;
	unsigned int	aliceFrameFromEntity : 1;
	// Jedi Academy and Outcast: `oneShotAnimMap` holds its last frame too
	// (Academy's retail bundle +0x19, renderercommon/tr_jka_shader.h)
	unsigned int	jkaOneShotAnimMap : 1;
	// Medal of Honor: `animMapPhase`'s head start, in seconds
	float			mohaaAnimPhase;
} textureBundle_t;

#ifdef USE_VULKAN
#define NUM_TEXTURE_BUNDLES 3
#else
#define NUM_TEXTURE_BUNDLES 2
#endif

typedef struct {
	qboolean		active;
	
	textureBundle_t	bundle[NUM_TEXTURE_BUNDLES];

	unsigned		stateBits;					// GLS_xxxx mask
	GLint			mtEnv;						// 0, GL_MODULATE, GL_ADD, GL_DECAL
	GLint			mtEnv3;						// 0, GL_MODULATE, GL_ADD, GL_DECAL

	qboolean		isDetail;
	qboolean		rtcwFog; // Explicit fog-on stage inside an RTCW nofog material.
	qboolean		depthFragment;

	// American McGee's Alice: the range `alphaGen dot`/`oneMinusDot` scale
	// into, `alphaGen lightingSpecular`'s optional scale and light origin,
	// and whether the stage needs the CPU path (no static VBO, colours and
	// texture coordinates computed per draw) -- see
	// code/renderercommon/tr_alice_shader.h. The colour and alpha sources
	// these serve stay on bundle 0: such a stage is never collapsed.
	float			aliceDotRange[2];
	float			aliceSpecular[4];
	qboolean		aliceSpecularCustom;
	qboolean		aliceDynamic;

	// Medal of Honor: `sCoord`/`tCoord`'s range and byte caps
	// (code/renderercommon/tr_mohaa_shade.h)
	float			mohaaCoordRange[2];
	int				mohaaCoordCaps[2];

#ifdef USE_VULKAN
	uint32_t		tessFlags;
	uint32_t		numTexBundles;

	uint32_t		vk_pipeline[2]; // normal,fogged
	uint32_t		vk_mirror_pipeline[2];

	uint32_t		vk_pipeline_df; // depthFragment
	uint32_t		vk_mirror_pipeline_df;
#endif

#ifdef USE_VBO
	uint32_t		rgb_offset[NUM_TEXTURE_BUNDLES]; // within current shader
	uint32_t		tex_offset[NUM_TEXTURE_BUNDLES]; // within current shader
#endif

	// Raven: the stage's surface-sprite record (tr_jedi_sprite.h)
	jediSurfaceSprite_t	jediSprite;

	// the material words this stage read (tr_shader.c rtStageWords), its
	// entry plus one; 0 for none
	int				rtMaterialWords;

} shaderStage_t;

struct shaderCommands_s;

typedef enum {
	FP_NONE,		// surface is translucent and will just be adjusted properly
	FP_EQUAL,		// surface is opaque but possibly alpha tested
	FP_LE			// surface is translucent, but still needs a fog pass (fog surface)
} fogPass_t;

typedef enum {
	DFT_NONE,
	DFT_BLEND,
	DFT_ADD,
	DFT_MULT,
	DFT_PMA,
	DFT_TBD,
	DFT_COUNT
} depthFadeType_t;

extern const byte r_depthFadeScaleAndBias[DFT_COUNT];

typedef struct {
	float		cloudHeight;
	int		ihvClouds; // 0: later dialect, 1: IHV full, 2: IHV half
	int		ihvLightning;
	float		ihvLastFlash;
	image_t		*outerbox[6], *innerbox[6];
} skyParms_t;

typedef struct {
	vec3_t	color;
	float	depthForOpaque;
	q3IHVFogParms_t ihv;
	int		q3testType;	// Q3Test fogParms' fifth value: the visible face
} fogParms_t;

#define RT_COMPILED_ALPHASHADOW	1
#define RT_COMPILED_LIGHTFILTER	2

// a shader's material map, by its channels (the path tracer's
// RtMaterial.maps.z; renderercommon/tr_material_words.h R_PBR_MAP_*)
#define RT_MATERIAL_MAP_NONE		0
#define RT_MATERIAL_MAP_SPECGLOSS	1	// specular colour, gloss in alpha
#define RT_MATERIAL_MAP_RMO			2	// roughness, metalness, occlusion
#define RT_MATERIAL_MAP_ORM			3	// occlusion, roughness, metalness
#define RT_MATERIAL_MAP_RMOS		4	// roughness, metalness, occlusion, specular
#define RT_MATERIAL_MAP_MOXR		5	// metalness, occlusion, unused, roughness
#define RT_MATERIAL_MAP_MOSR		6	// metalness, occlusion, specular, roughness
#define RT_MATERIAL_MAP_ORMS		7	// occlusion, roughness, metalness, specular

typedef struct shader_s {
	qboolean ihvModelLightmap; // Native model sampling, before stage collapse
	char		name[MAX_QPATH];		// game path, including extension
	int			lightmapSearchIndex;	// for a shader to match, both name and lightmapIndex must match
	qboolean rtcwLightMaterial;		// preserve authored projected-light passes
	qboolean rtcwModelDiffuse;		// separately compiled RTCW brush-fragment material
	int			lightmapIndex;			// for rendering

	int			index;					// this shader == tr.shaders[index]
	int			sortedIndex;			// this shader == tr.sortedShaders[sortedIndex]

	float		sort;					// lower numbered shaders draw before higher numbered

	qboolean	defaultShader;			// we want to return index 0 if the shader failed to
										// load for some reason, but R_FindShader should
										// still keep a name allocated for it, so if
										// something calls RE_RegisterShader again with
										// the same name, we don't try looking for it again

	qboolean	explicitlyDefined;		// found in a .shader file

	int			surfaceFlags;			// if explicitlyDefined, this will have SURF_* flags
	int			contentFlags;

	qboolean	entityMergable;			// merge across entites optimizable (smoke, blood)

	qboolean	isSky;
	skyParms_t	sky;
	fnRTCWWorldShader_t rtcwWorld;
	qboolean	skySunValid;
	vec3_t		skySunColor;
	vec3_t		skySunDirection;
	vec3_t		skySunLight;
	float		skySunIntensity;
	qboolean	surfaceLightValid;
	float		surfaceLight;
	float		surfaceLightSubdivide;
	qboolean	rtBacksplashValid;		// q3map_backsplash <percent> <distance>
	float		rtBacksplashFraction;
	float		rtBacksplashDistance;
	qboolean	surfaceLightColorValid;
	vec3_t		surfaceLightColor;
	qboolean	surfaceLightImageColorValid;
	vec3_t		surfaceLightImageColor;
	fogParms_t	fogParms;

	float		portalRange;			// distance to fog out at
	float		portalRangeR;

	// Medal of Honor's `alphaGen distFade`: opaque to this distance, clear
	// the range further (code/renderercommon/tr_mohaa_shade.h)
	float		mohaaDistNear;
	float		mohaaDistRange;

	qboolean	multitextureEnv;		// if shader has multitexture stage(s)

	cullType_t	cullType;				// CT_FRONT_SIDED, CT_BACK_SIDED, or CT_TWO_SIDED
	qboolean	polygonOffset;			// set for decals and other items that must be offset 
	
	unsigned	noMipMaps:1;			// for console fonts, 2D elements, etc.
	unsigned	noPicMip:1;				// for images that must always be full resolution
	unsigned	noLightScale:1;
	unsigned	noVLcollapse:1;			// ignore vertexlight mode
	qboolean	jkaNoTC;				// Raven noTC uses the shared image compression opt-out.
	qboolean	rtcwNoFog;
	float		wolfetDistanceCull[4];	// ET: opaque, transparent, alpha, 1 / (transparent - opaque)
	unsigned	rtcwCharacterMip:1; // SP character textures use r_picmip2.
	unsigned	rtcwPicMipFiltered:1; // Distinguish the path filter from explicit nopicmip.
	int		rtcwCompression; // Material-local default (0), forbid (-1), allow (1).

	fogPass_t	fogPass;				// draw a blended pass, possibly with depth test equals
	depthFadeType_t dfType;				// soft intersection fade for translucent surfaces
	float		dfInvDist;
	float		dfBias;

	qboolean	needsNormal;			// not all shaders will need all data to be gathered
	//qboolean	needsST1;
	qboolean	needsST2;
	//qboolean	needsColor;

	int			numDeforms;
	deformStage_t	deforms[MAX_SHADER_DEFORMS];


	int			numUnfoggedPasses;
	shaderStage_t	*stages[MAX_SHADER_STAGES];

	// The active stages before multitexture folding, for the path tracer's
	// GPU stage programs (rt/rt_stage_source.h)
	int			rtNumStages;
	struct rtStageSource_s *rtStages;
	// q3map's surface-light colour: q3map_lightRGB, else the normalised
	// average of q3map_lightImage, qer_editorimage or the shader-named image
	qboolean	rtEmitColorValid;
	vec3_t		rtEmitColor;
	// q3map_sun as written, whatever the shader's skyparms: the path tracer
	// picks the map's sun as its compiler did (rt/rt_lights.c)
	qboolean	rtSunValid;
	vec3_t		rtSunColor;				// scaled so its largest component is 1
	vec3_t		rtSunDirection;			// toward the sun
	float		rtSunIntensity;
	float		rtSunDeviance;			// q3map_sunExt: degrees; one sample
	int			rtSunSamples;			// keeps the sun's direction
	qboolean	rtSunExtended;			// written as q3map_sunExt, which only q3map2 reads
	// q3map2's q3map_skyLight: a dome of suns lighting the map where it sees
	// the sky (rt/rt_lights.c), in the surface-light colour
	float		rtSkyLightValue;
	int			rtSkyLightIterations;
	// the loaded map's BSP marks it sky (surfaceparm sky as its compiler saw
	// the shader), though a later script may have dropped the parm
	qboolean	rtCompiledSky;
	// ... translucent (surfaceparm trans), and alphashadow or lightfilter:
	// the map compiler's lights passed through it, or through it filtered
	qboolean	rtCompiledTranslucent;
	int			rtCompiledFilter;		// RT_COMPILED_ALPHASHADOW | RT_COMPILED_LIGHTFILTER
	// material maps of the rtStages entry rtMaterialStage, which only the
	// path tracer samples: its material words' or a texture pack's companion
	// images (tr_shader.c R_RtFindMaterialMaps)
	image_t		*rtNormalMap;
	qboolean	rtNormalHeight;			// the normal map's alpha is its height
	image_t		*rtMaterialMap;
	int			rtMaterialMapType;		// RT_MATERIAL_MAP_*
	image_t		*rtEmissiveMap;			// the light the surface gives off
	float		rtPbrScale[4];			// the material map's channel scales
	float		rtNormalScale[4];		// normal x and y, parallax depth and bias
	int			rtMaterialStage;
	// the image the map compilers filtered light with at an alphashadow or
	// lightfilter surface, or none found (tr_shader.c R_RtFindLightImage)
	image_t		*rtLightImage;
	qboolean	rtLightImageMissing;

#ifdef USE_PMLIGHT
	int			lightingStage;
	int			lightingBundle;
#endif
	qboolean	fogCollapse;
	int			tessFlags;

#ifdef USE_VBO
	// VBO structures
	qboolean	isStaticShader;
	int			svarsSize;
	int			iboOffset;
	int			vboOffset;
	int			normalOffset;
	int			numIndexes;
	int			numVertexes;
	int			curVertexes;
	int			curIndexes;
#endif

	int			hasScreenMap;

	void	(*optimalStageIteratorFunc)( void );

	double	clampTime;						// time this shader is clamped to - set to double for frameloss fix -EC-
	double	timeOffset;						// current time offset for this shader - set to double for frameloss fix -EC-

	struct shader_s *remappedShader;		// current shader this one is remapped too

	// American McGee's Alice: how a sprite drawn with this shader faces, and
	// how large it is against its image (`spritegen`, `spritescale`).
	int		aliceSpriteGen;
	float	aliceSpriteScale;
	// Alice's shader-script dialect (code/renderercommon/tr_alice_shader.h):
	// `portalsky` surfaces are windows onto the sky portal, not drawn;
	// `fogonly` volumes draw the fog pass alone; `foggen` and `subdivisions`
	// are kept as parsed; any stage needing the CPU path keeps the whole
	// shader out of the static world buffers.
	qboolean	alicePortalSky;
	qboolean	aliceFogOnly;
	waveForm_t	aliceFogGen;
	float		aliceSubdivisions;
	qboolean	aliceNoStatic;

	// Raven: the sprite stages drawn after the surface, each its own
	// shader (renderercommon/tr_jedi_sprite_shader.h)
	int					numJediSprites;
	jediSpritePass_t	*jediSprites;

	int		q3test2D;		// Q3Test: this shader's 2D picture shader, once made (tr_q3test_2d.h)

	struct	shader_s	*next;
} shader_t;

// Alice's four sprite orientations, numbered as retail's shader parser
// numbers them (0x0048cb82).
#define ALICE_SPRITEGEN_PARALLEL			0
#define ALICE_SPRITEGEN_PARALLEL_ORIENTED	1
#define ALICE_SPRITEGEN_ORIENTED			2
#define ALICE_SPRITEGEN_PARALLEL_UPRIGHT	3

// Alice's own sort slot for `portalsky`, retail 2.0, between a portal and
// the sky (alice.exe 0x0048e41e); see R_AliceSortValue.
#define ALICE_SORT_PORTALSKY				1.5f
// Alice marks a waveform or texture-modifier parameter taken from the entity
// with this value (alice.exe 0x0048d542, 0x0048d882).
#define ALICE_SHADER_FROM_ENTITY			1234567.0f


// trRefdef_t holds everything that comes in refdef_t,
// as well as the locally generated scene information
typedef struct {
	int			x, y, width, height;
	float		fov_x, fov_y;
	float		fovXAuthored;	// fov_x as the game gave it, before the FOV correction
	vec3_t		vieworg;
	vec3_t		viewaxis[3];		// transformation matrix

	stereoFrame_t	stereoFrame;

	int			time;				// time in milliseconds for shader effects and other time dependent rendering issues
	int			rdflags;			// RDF_NOWORLDMODEL, etc

	// 1 bits will prevent the associated area from rendering at all
	byte		areamask[MAX_MAP_AREA_BYTES];
	qboolean	areamaskModified;	// qtrue if areamask changed since last scene

	double		floatTime;			// tr.refdef.time / 1000.0 -EC- set to double

	// text messages for deform text shaders
	char		text[MAX_RENDER_STRINGS][MAX_RENDER_STRING_LENGTH];
	rtcwRenderView_t rtcw;
	aliceRenderView_t alice;
	// RTCW's, Enemy Territory's and Jedi Academy's portal sky: a scene
	// their client games draw before the view it is seen from (their
	// RDF_SKYBOXPORTAL)
	qboolean	skyboxPortalScene;
	// Jedi Academy's RDF_NOFOG (0x40): clears BSP fogIndex on draw surfaces
	// added to this view (jamp.exe 1.01 0x4a62a0, 0x4a8101, 0x4ab032).
	qboolean	jkaNoFog;
	fnRTCWFogFrame_t rtcwFog;
	int numRTCWCoronas;
	fnRTCWCorona_t rtcwCoronas[FN_RTCW_MAX_CORONAS];

	int			num_entities;
	trRefEntity_t	*entities;

	unsigned int num_dlights;
	struct dlight_s	*dlights;
	// leading dlights the scene's modules submitted; the engine's own follow them
	int			num_moduleDlights;

	int			numLiquidInteractions;
	liquidInteraction_t liquidInteractions[LIQUID_MAX_ACTIVE_IMPULSES];

	// Resolved submerged-view medium for this scene.  Zero contents or zero
	// strength leaves the underwater compositor inactive for the view.
	int			underwaterContents;
	float		underwaterStrength;

	int			numPolys;
	struct srfPoly_s	*polys;

	int			numDrawSurfs;
	struct drawSurf_s	*drawSurfs;
#ifdef USE_PMLIGHT
	int			numLitSurfs;
	struct litSurf_s	*litSurfs;
#endif
#ifdef USE_VULKAN
	qboolean	switchRenderPass;
	qboolean	needScreenMap;
#endif
} trRefdef_t;


typedef struct image_s {
	char		*imgName;			// image path, including extension
	char		*imgName2;			// image path with real file extension
	struct image_s *next;			// for hash search
	int			width, height;		// source image
	int			uploadWidth;		// after power of two and picmip but not including clamp to MAX_TEXTURE_SIZE
	int			uploadHeight;
	imgFlags_t	flags;
	imageColorSpace_t colorSpace;
	qboolean	srgbDecode;
	int			frameUsed;			// for texture usage in frame statistics
	int			index;				// index into tr.images[] for O(1) RT lookup

#ifdef USE_VULKAN
	int			internalFormat;

	VkSamplerAddressMode wrapClampMode;
	VkImage		handle;
	VkImageView	view;
	// Descriptor set that contains single descriptor used to access the given image.
	// It is updated only once during image initialization.
	VkDescriptorSet descriptor;
#else
	GLuint		texnum;				// gl texture binding
	GLint		internalFormat;
	int			TMU;				// only needed for voodoo2
#endif

} image_t;


//=================================================================================

// max surfaces per-skin
// This is an arbitrary limit. Vanilla Q3 only supported 32 surfaces in skins but failed to
// enforce the maximum limit when reading skin files. It was possile to use more than 32
// surfaces which accessed out of bounds memory past end of skin->surfaces hunk block.
#define MAX_SKIN_SURFACES	256

// Model-reference entries are internal storage, not a frozen module layout.
#define MAX_SKIN_MODELS 256
typedef struct { char type[MAX_QPATH], model[MAX_QPATH]; } skinModel_t;

// skins allow models to be retextured without modifying the model file
typedef struct {
	char		name[MAX_QPATH];
	shader_t	*shader;
} skinSurface_t;

typedef struct skin_s {
	char		name[MAX_QPATH];		// game path, including extension
	int			numSurfaces;
	skinSurface_t	*surfaces;			// dynamically allocated array of surfaces
	int numModels;
	skinModel_t *models;
	vec3_t scale;
	qboolean registered;
} skin_t;


typedef struct {
	int			originalBrushNumber;
	vec3_t		bounds[2];

	color4ub_t	colorInt;				// in packed byte format
	vec4_t		color;
	float		tcScale;				// texture coordinate vector scales
	fogParms_t	parms;

	// for clipping distance in fog when outside
	qboolean	hasSurface;
	float		surface[4];
} fog_t;

typedef struct {
	float		eyeT;
	qboolean	eyeOutside;
	vec4_t		fogDistanceVector;
	vec4_t		fogDepthVector;
	const float *fogColor; // vec4_t
} fogProgramParms_t;

typedef enum {
	PV_NONE = 0,
	PV_PORTAL, // this view is through a portal
	PV_MIRROR, // portal + inverted face culling
	PV_COUNT
} portalView_t;

typedef enum {
	VPF_PORTAL = 0x01,
	VPF_MIRROR = 0x02,
	VPF_SCISSOR = 0x04,
	VPF_CLEAR_DEPTH = 0x08,
	VPF_CLEAR_STENCIL = 0x10,
	VPF_DLIGHT_SHADOW = 0x20,
	VPF_ALICE_SKY_PORTAL = 0x40	// Alice's sky portal: a portal pass without a portal plane
} viewPassFlags_t;

typedef struct {
	orientationr_t	or;
	orientationr_t	world;
	vec3_t		pvsOrigin;			// may be different than or.origin for portals
	portalView_t portalView;
	unsigned int passFlags;		// VPF_* backend behavior for this view pass
	int			frameSceneNum;		// copied from tr.frameSceneNum
	int			frameCount;			// copied from tr.frameCount
	cplane_t	portalPlane;		// clip anything behind this if mirroring
	int			viewportX, viewportY, viewportWidth, viewportHeight;
	int			scissorX, scissorY, scissorWidth, scissorHeight;
	float		fovX, fovY;
	float		projectionMatrix[16];
	cplane_t	frustum[5];
	vec3_t		visBounds[2];
	float		zFar;
	stereoFrame_t	stereoFrame;
#ifdef USE_PMLIGHT
	// each view will have its own dlight set
	unsigned int num_dlights;
	struct dlight_s	*dlights;
#endif
	// American McGee's Alice's far plane for this view (alice.exe
	// 0x004777d2): a distance at which everything is fogged to a colour, an
	// optional culling plane there, and whether this view drew its sky
	// portal first (then the colour clear is skipped, 0x004863b5).
	float		aliceFarDistance;
	vec3_t		aliceFarColor;
	qboolean	aliceFarFog;
	qboolean	aliceFarCull;
	cplane_t	aliceFarPlane;
	qboolean	aliceSkyPortalDrawn;
} viewParms_t;

#define CSM_MAX_CASCADES 4
// the cascade atlas's rows: the world's own surfaces, then every entity's
#define CSM_ATLAS_LAYERS 2
#define CSM_LAYER_WORLD 0
#define CSM_LAYER_MODELS 1
// which sun shadows a receiver takes (renderercommon/tr_csm_receivers.h)
#define CSM_RECEIVER_NONE 0
#define CSM_RECEIVER_ALL 1
#define CSM_RECEIVER_LIGHTMAP 2
#define CSM_RECEIVER_VERTEX 3

typedef enum {
	SHADOW_FILTER_HARD = 0,
	SHADOW_FILTER_PCF_2X2,
	SHADOW_FILTER_POISSON_4,
	SHADOW_FILTER_COUNT
} shadowFilterMode_t;

static ID_INLINE int R_ShadowClampFilterMode( int mode ) {
	if ( mode < 0 ) {
		return SHADOW_FILTER_HARD;
	}
	if ( mode >= SHADOW_FILTER_COUNT ) {
		return SHADOW_FILTER_POISSON_4;
	}
	return mode;
}

static ID_INLINE const char *R_ShadowFilterModeName( int mode ) {
	switch ( R_ShadowClampFilterMode( mode ) ) {
		case SHADOW_FILTER_HARD:
			return "hard";
		case SHADOW_FILTER_PCF_2X2:
			return "2x2";
		default:
			return "poisson4";
	}
}

static ID_INLINE const char *R_ShadowFilterModeDescription( void ) {
	return "Selects shadow filtering: 0 hard, 1 2x2 PCF, 2 four-tap poisson PCF.";
}

static ID_INLINE void R_ShadowFilterOffsets( int mode, float *inner, float *outer ) {
	switch ( R_ShadowClampFilterMode( mode ) ) {
		case SHADOW_FILTER_HARD:
			*inner = 0.0f;
			*outer = 0.0f;
			break;
		case SHADOW_FILTER_PCF_2X2:
			*inner = 0.5f;
			*outer = 0.5f;
			break;
		default:
			*inner = 0.25f;
			*outer = 0.75f;
			break;
	}
}

static ID_INLINE int R_ShadowFilterSampleCount( int mode ) {
	return R_ShadowClampFilterMode( mode ) == SHADOW_FILTER_HARD ? 1 : 4;
}

static ID_INLINE int R_ShadowFilterPadTexels( int mode ) {
	float inner = 0.0f;
	float outer = 0.0f;

	R_ShadowFilterOffsets( mode, &inner, &outer );
	return ( inner > 0.0f || outer > 0.0f ) ? 1 : 0;
}

static ID_INLINE int R_ShadowAtlasClampTexels( int mode ) {
	int pad = R_ShadowFilterPadTexels( mode );

	return pad > 0 ? pad : 1;
}

static ID_INLINE float R_ShadowClampReceiverBias( float bias ) {
	return Com_Clamp( 0.0f, 64.0f, bias );
}

static ID_INLINE float R_ShadowClampCasterDepthBias( float bias ) {
	return Com_Clamp( 0.0f, 64.0f, bias );
}

static ID_INLINE float R_ShadowClampCasterSlopeBias( float bias ) {
	return Com_Clamp( 0.0f, 8.0f, bias );
}

static ID_INLINE float R_ShadowClampCasterNormalBias( float bias ) {
	return Com_Clamp( 0.0f, 8.0f, bias );
}

typedef struct {
	float		splitNear;
	float		splitFar;
	float		radius;
	float		texelSize;
	vec3_t		origin;
	vec3_t		axis[3];
	vec3_t		bounds[2];
} csmCascadePlan_t;

typedef struct {
	qboolean	enabled;
	qboolean	skySun;
	int			cascadeCount;
	int			resolution;
	float		maxDistance;
	float		splitLambda;
	int			filterMode;
	float		receiverBias;
	float		casterDepthBias;
	float		casterSlopeBias;
	float		casterNormalBias;
	float		shadowStrength;
	vec3_t		lightDirection;
	vec3_t		lightColor;
	vec3_t		directionToSun;
	vec3_t		sunLightmapColor;	// the sun as the lightmaps hold it, shifted as they are
	vec3_t		ambientLightmapColor;	// retained ambient, in the same units
	char		skyShaderName[MAX_QPATH];
	csmCascadePlan_t cascades[CSM_MAX_CASCADES];
} csmPlan_t;

typedef struct {
	qboolean	valid;
	char		shaderName[MAX_QPATH];
	vec3_t		color;
	vec3_t		directionToSun;
	vec3_t		lightDirection;
	vec3_t		light;
	float		intensity;
	qboolean	unitColour;	// a sky sun stored at unit-length colour (tr_sky_sun_units.h)
	vec3_t		ambientLight;	// authored ambient in compiler light units
} worldSun_t;

#define MAX_STATIC_MAP_LIGHTS 128
#define MAX_SURFACELIGHT_PROXIES 256

typedef enum {
	MAP_LIGHT_POINT,
	MAP_LIGHT_SPOT
} mapLightType_t;

typedef struct {
	char		name[64];
	mapLightType_t type;
	vec3_t		origin;
	vec3_t		direction;
	vec3_t		color;
	int			leafCluster;
	int			leafArea;
	float		intensity;
	float		radius;
	float		innerAngle;
	float		outerAngle;
	int			resolution;
	int			style;
	qboolean	castsShadows;
	float		designerPriority;
} mapLightDef_t;

typedef struct {
	qboolean	loaded;
	qboolean	parseFailed;
	char		filename[MAX_QPATH];
	int			version;
	int			count;
	int			pointCount;
	int			spotCount;
	int			spatialized;
	int			spatialFallback;
	int			skippedUnsupported;
	int			skippedInvalid;
	int			skippedOverflow;
	int			promotedThisFrame;
	int			shadowEligibleThisFrame;
	int			skippedDisabledThisFrame;
	int			skippedPVSThisFrame;
	int			skippedBudgetThisFrame;
	mapLightDef_t lights[MAX_STATIC_MAP_LIGHTS];
} staticMapLights_t;

typedef enum {
	SURFACE_LIGHT_PROXY_POINT,
	SURFACE_LIGHT_PROXY_SPOT,
	SURFACE_LIGHT_PROXY_LINEAR
} surfaceLightProxyProjection_t;

typedef struct {
	int			sourceSurface;
	char		shaderName[MAX_QPATH];
	surfaceLightProxyProjection_t projection;
	vec3_t		origin;
	vec3_t		normal;
	vec3_t		color;
	int			leafCluster;
	int			leafArea;
	float		intensity;
	float		radius;
	float		footprintRadius;
	float		shadowCasterRadius;
	float		shadowConeAngle;
	float		area;
	float		designerPriority;
	qboolean	castsShadows;
} surfaceLightProxy_t;

typedef struct {
	qboolean	built;
	int			count;
	int			sourceSurfaces;
	int			pointProjectionCount;
	int			spotProjectionCount;
	int			linearProjectionCount;
	int			subdividedSurfaces;
	int			subdivisionProxies;
	int			spatialized;
	int			spatialFallback;
	int			skippedSky;
	int			skippedInvalid;
	int			skippedOverflow;
	int			promotedThisFrame;
	int			shadowEligibleThisFrame;
	int			spotShadowDeferredThisFrame;
	int			skippedDisabledThisFrame;
	int			skippedPVSThisFrame;
	int			skippedBudgetThisFrame;
	surfaceLightProxy_t proxies[MAX_SURFACELIGHT_PROXIES];
} surfaceLightProxies_t;

#ifdef USE_PMLIGHT
typedef struct {
	int			dlightIndex;
	int			shadowIndex;
	int			atlasBaseFace;
	int			atlasFaceSize;
	int			atlasX[DLIGHT_SHADOW_FACES];
	int			atlasY[DLIGHT_SHADOW_FACES];
	int			receiverCount;
	float		priority;
	vec3_t		origin;
	vec3_t		color;
	float		radius;
	float		projectionFar;
	qboolean	atlasAllocated;
} shadowPointLightPlan_t;

typedef enum {
	SHADOW_SPOT_SOURCE_STATIC_MAP,
	SHADOW_SPOT_SOURCE_SURFACELIGHT_PROXY
} shadowSpotLightSource_t;

typedef struct {
	shadowSpotLightSource_t source;
	int			sourceIndex;
	int			shadowIndex;
	int			atlasX;
	int			atlasY;
	int			atlasTileSize;
	int			requestedTileSize;
	float		priority;
	vec3_t		origin;
	vec3_t		direction;
	vec3_t		color;
	float		radius;
	float		intensity;
	float		innerAngle;
	float		outerAngle;
	qboolean	atlasAllocated;
} shadowSpotLightPlan_t;
#endif

typedef enum {
	SHADOW_MANAGER_PASS_POINT_ATLAS = 1 << 0,
	SHADOW_MANAGER_PASS_SPOT_ATLAS = 1 << 1,
	SHADOW_MANAGER_PASS_CSM_ATLAS = 1 << 2,
	SHADOW_MANAGER_PASS_CSM_RECEIVER = 1 << 3
} shadowManagerPass_t;

#define SHADOW_MANAGER_MAX_SCHEDULED_PASSES 4

typedef struct {
	qboolean	published;
	unsigned int	generation;
	int			width;
	int			height;
	int			tileSize;
} shadowAtlasPublication_t;

typedef struct {
	qboolean	planned;
	qboolean	noWorldModel;
	int			frameSceneNum;
	int			frameCount;
	int			viewCount;
	int			inputDlights;
	qboolean	csmPlanned;
	int			csmCascadeCount;
	int			csmResolution;
	int			csmAtlasWidth;
	int			csmAtlasHeight;
	csmPlan_t	csmPlan;
	qboolean	dlightPlanned;
	qboolean	pointAtlasScheduled;
	qboolean	csmAtlasScheduled;
	qboolean	csmReceiverScheduled;
	int			scheduledPasses;
	unsigned int	scheduledPassMask;
	shadowManagerPass_t scheduledPassOrder[SHADOW_MANAGER_MAX_SCHEDULED_PASSES];
	shadowAtlasPublication_t pointAtlasPublication;
	shadowAtlasPublication_t csmAtlasPublication;
	qboolean	pointAtlasPublished;
	qboolean	csmAtlasPublished;
	unsigned int	pointAtlasGeneration;
	unsigned int	csmAtlasGeneration;
	int			dlightConsidered;
	int			dlightCandidates;
	int			dlightPlannedCount;
	int			dlightAtlasWidth;
	int			dlightAtlasHeight;
	int			dlightAtlasFaceSize;
	int			dlightAtlasFill;
#ifdef USE_PMLIGHT
	int			pointCandidateCount;
	int			pointPlanCount;
	qboolean	pointAtlasReady;
	dlightShadowAtlasLayout_t pointAtlasLayout;
	shadowPointLightPlan_t pointCandidates[MAX_REAL_DLIGHTS];
	shadowPointLightPlan_t pointPlans[MAX_DLIGHTS];
	int			spotCandidateCount;
	int			spotPlanCount;
	int			spotStaticCandidateCount;
	int			spotStaticPlanCount;
	int			spotSurfaceCandidateCount;
	int			spotSurfacePlanCount;
	int			spotSurfaceRejectedWeak;
	int			spotSurfaceRejectedOffView;
	int			spotSurfaceRejectedOverBudget;
	int			spotSurfaceRejectedMalformed;
	int			spotSurfaceCandidateTileMin;
	int			spotSurfaceCandidateTileMax;
	int			spotSurfaceFootprintMin;
	int			spotSurfaceFootprintMax;
	int			spotSurfaceCasterRadiusMin;
	int			spotSurfaceCasterRadiusMax;
	int			spotSurfacePlanRequestedTileMin;
	int			spotSurfacePlanRequestedTileMax;
	int			spotSurfacePlanTileMin;
	int			spotSurfacePlanTileMax;
	int			spotSurfacePlanAllocatedCount;
	int			spotSurfaceConeInnerMin;
	int			spotSurfaceConeInnerMax;
	int			spotSurfaceConeOuterMin;
	int			spotSurfaceConeOuterMax;
	qboolean	spotAtlasReady;
	qboolean	spotAtlasScheduled;
	shadowAtlasPublication_t spotAtlasPublication;
	qboolean	spotAtlasPublished;
	unsigned int	spotAtlasGeneration;
	int			spotAtlasWidth;
	int			spotAtlasHeight;
	int			spotAtlasTileSize;
	int			spotAtlasFill;
	spotShadowAtlasLayout_t spotAtlasLayout;
	shadowSpotLightPlan_t spotCandidates[MAX_STATIC_MAP_LIGHTS + MAX_SURFACELIGHT_PROXIES];
	shadowSpotLightPlan_t spotPlans[SPOT_SHADOW_MAX_LIGHTS];
#endif
} shadowManager_t;

#define SHADOW_CORRECTNESS_MAX_FACE_RECORDS DLIGHT_SHADOW_FACES

typedef struct {
	qboolean	valid;
	int			dlightIndex;
	int			shadowIndex;
	int			face;
	int			atlasBaseFace;
	int			atlasFaceSize;
	int			atlasX;
	int			atlasY;
	int			viewportX;
	int			viewportY;
	int			viewportWidth;
	int			viewportHeight;
	int			scissorX;
	int			scissorY;
	int			scissorWidth;
	int			scissorHeight;
	int			apiViewportX;
	int			apiViewportY;
	int			apiViewportWidth;
	int			apiViewportHeight;
	int			apiScissorX;
	int			apiScissorY;
	int			apiScissorWidth;
	int			apiScissorHeight;
	float		zNear;
	float		zFar;
	qboolean	cached;
	qboolean	rendered;
	int			surfaces;
	float		projectionMatrix[16];
	float		modelMatrix[16];
} shadowCorrectnessFaceDebug_t;

typedef struct {
	qboolean	active;
	int			frameSceneNum;
	int			frameCount;
	int			viewCount;
	unsigned int	atlasGeneration;
	int			atlasWidth;
	int			atlasHeight;
	int			atlasFaceSize;
	qboolean	atlasPublished;
	qboolean	reversedDepth;
	qboolean	depthZeroToOne;
	qboolean	apiViewportTopLeft;
	qboolean	samplerTopLeft;
	qboolean	clipYFlipped;
	float		clearDepth;
	float		receiverBias;
	float		casterDepthBias;
	float		casterSlopeBias;
	float		casterNormalBias;
	int			requestedFilterMode;
	int			effectiveFilterMode;
	int			filterSampleCount;
	float		filterInnerOffset;
	float		filterOuterOffset;
	int			faceCount;
	shadowCorrectnessFaceDebug_t faces[SHADOW_CORRECTNESS_MAX_FACE_RECORDS];
} shadowCorrectnessDebug_t;

static ID_INLINE qboolean R_ShadowManagerPassScheduled( const shadowManager_t *manager,
	shadowManagerPass_t pass )
{
	return ( manager && manager->planned &&
		( manager->scheduledPassMask & (unsigned int)pass ) ) ? qtrue : qfalse;
}

static ID_INLINE void R_ShadowManagerPublishPointAtlas( shadowManager_t *manager,
	qboolean published, unsigned int generation )
{
	if ( !manager ) {
		return;
	}

	manager->pointAtlasPublication.published = published ? qtrue : qfalse;
	manager->pointAtlasPublication.generation = generation;
	manager->pointAtlasPublication.width = manager->dlightAtlasWidth;
	manager->pointAtlasPublication.height = manager->dlightAtlasHeight;
	manager->pointAtlasPublication.tileSize = manager->dlightAtlasFaceSize;
	manager->pointAtlasPublished = manager->pointAtlasPublication.published;
	manager->pointAtlasGeneration = manager->pointAtlasPublication.generation;
}

static ID_INLINE void R_ShadowManagerPublishCSMAtlas( shadowManager_t *manager,
	qboolean published, unsigned int generation )
{
	if ( !manager ) {
		return;
	}

	manager->csmAtlasPublication.published = published ? qtrue : qfalse;
	manager->csmAtlasPublication.generation = generation;
	manager->csmAtlasPublication.width = manager->csmAtlasWidth;
	manager->csmAtlasPublication.height = manager->csmAtlasHeight;
	manager->csmAtlasPublication.tileSize = manager->csmResolution;
	manager->csmAtlasPublished = manager->csmAtlasPublication.published;
	manager->csmAtlasGeneration = manager->csmAtlasPublication.generation;
}

#ifdef USE_PMLIGHT
static ID_INLINE void R_ShadowManagerPublishSpotAtlas( shadowManager_t *manager,
	qboolean published, unsigned int generation )
{
	if ( !manager ) {
		return;
	}

	manager->spotAtlasPublication.published = published ? qtrue : qfalse;
	manager->spotAtlasPublication.generation = generation;
	manager->spotAtlasPublication.width = manager->spotAtlasWidth;
	manager->spotAtlasPublication.height = manager->spotAtlasHeight;
	manager->spotAtlasPublication.tileSize = manager->spotAtlasTileSize;
	manager->spotAtlasPublished = manager->spotAtlasPublication.published;
	manager->spotAtlasGeneration = manager->spotAtlasPublication.generation;
}
#endif

static ID_INLINE const csmPlan_t *R_ShadowManagerCSMPlan( const shadowManager_t *manager )
{
	return ( manager && manager->planned && manager->csmPlan.enabled ) ?
		&manager->csmPlan : NULL;
}

#ifdef USE_PMLIGHT
static ID_INLINE const shadowPointLightPlan_t *R_ShadowManagerPointPlanForDlight(
	const shadowManager_t *manager, const viewParms_t *viewParms, const dlight_t *dl )
{
	unsigned int dlightIndex;
	int planIndex;

	if ( !manager || !viewParms || !dl || !manager->planned || !viewParms->dlights ) {
		return NULL;
	}

	for ( dlightIndex = 0; dlightIndex < viewParms->num_dlights; dlightIndex++ ) {
		if ( &viewParms->dlights[dlightIndex] == dl ) {
			break;
		}
	}
	if ( dlightIndex >= viewParms->num_dlights ) {
		return NULL;
	}

	for ( planIndex = 0; planIndex < manager->pointPlanCount; planIndex++ ) {
		const shadowPointLightPlan_t *plan = &manager->pointPlans[planIndex];

		if ( plan->dlightIndex == (int)dlightIndex &&
			plan->atlasAllocated && plan->atlasFaceSize > 0 && plan->atlasBaseFace >= 0 ) {
			return plan;
		}
	}

	return NULL;
}

static ID_INLINE const shadowSpotLightPlan_t *R_ShadowManagerSpotPlanForDlight(
	const shadowManager_t *manager, const dlight_t *dl )
{
	int planIndex;

	if ( !manager || !dl || !manager->planned || !dl->linear ||
		dl->shadowSpotSource < 0 || dl->shadowSpotSourceIndex < 0 ) {
		return NULL;
	}

	for ( planIndex = 0; planIndex < manager->spotPlanCount; planIndex++ ) {
		const shadowSpotLightPlan_t *plan = &manager->spotPlans[planIndex];

		if ( (int)plan->source == dl->shadowSpotSource &&
			plan->sourceIndex == dl->shadowSpotSourceIndex &&
			plan->atlasAllocated && plan->atlasTileSize > 0 ) {
			return plan;
		}
	}

	return NULL;
}
#endif

static ID_INLINE void R_FinalizeViewPassFlags( viewParms_t *viewParms ) {
	viewParms->passFlags |= VPF_CLEAR_DEPTH;
	if ( viewParms->portalView != PV_NONE ) {
		viewParms->passFlags |= VPF_PORTAL | VPF_SCISSOR;
	}
	if ( viewParms->portalView == PV_MIRROR ) {
		viewParms->passFlags |= VPF_MIRROR;
	}
	if ( viewParms->passFlags & VPF_MIRROR ) {
		viewParms->passFlags |= VPF_PORTAL | VPF_SCISSOR;
	}
}

static ID_INLINE qboolean R_ViewPassIsPortal( const viewParms_t *viewParms ) {
	return ( viewParms->passFlags & VPF_PORTAL ) ? qtrue : qfalse;
}

static ID_INLINE qboolean R_ViewPassIsMirror( const viewParms_t *viewParms ) {
	return ( viewParms->passFlags & VPF_MIRROR ) ? qtrue : qfalse;
}

static ID_INLINE qboolean R_ViewPassUsesScissor( const viewParms_t *viewParms ) {
	return ( viewParms->passFlags & VPF_SCISSOR ) ? qtrue : qfalse;
}

static ID_INLINE qboolean R_ViewPassClearsDepth( const viewParms_t *viewParms ) {
	return ( viewParms->passFlags & VPF_CLEAR_DEPTH ) ? qtrue : qfalse;
}

static ID_INLINE qboolean R_ViewPassClearsStencil( const viewParms_t *viewParms ) {
	return ( viewParms->passFlags & VPF_CLEAR_STENCIL ) ? qtrue : qfalse;
}

/*
==============================================================================

SURFACES

==============================================================================
*/

// any changes in surfaceType must be mirrored in rb_surfaceTable[]
typedef enum {
	SF_BAD,
	SF_SKIP,				// ignore
	SF_FACE,
	SF_GRID,
	SF_TRIANGLES,
	SF_POLY,
	SF_MD3,
	SF_MDR,
	SF_IQM,
	SF_FLARE,
	SF_ENTITY,				// beams, rails, lightning, etc that can be determined by entity

	SF_MDC,
	SF_MDS,
	SF_WOLFET,
	SF_WOLFET_FOLIAGE,
	SF_WOLFET_DECAL,
	SF_IHV_PARTICLES,
	SF_ALICE_TIKI,
	SF_ALICE_SWIPE,
	SF_MOHAA_TIKI,

	SF_NUM_SURFACE_TYPES,
	SF_MAX = 0x7fffffff			// ensures that sizeof( surfaceType_t ) == sizeof( int )
} surfaceType_t;

typedef struct drawSurf_s {
	unsigned int		sort;			// bit combination for fast compares
	surfaceType_t		*surface;		// any of surface*_t
	unsigned int		flags;
} drawSurf_t;

#define DSF_SHADOW_CASTER_ONLY 0x00000001u

#ifdef USE_PMLIGHT
typedef struct litSurf_s {
	unsigned int		sort;			// bit combination for fast compares
	surfaceType_t		*surface;		// any of surface*_t
	unsigned int		flags;
	struct litSurf_s	*next;
} litSurf_t;

#define LSF_SHADOW_CASTER_ONLY 0x00000001u
#endif

#define	MAX_FACE_POINTS		64

#define	MAX_PATCH_SIZE		32			// max dimensions of a patch mesh in map file
#define	MAX_GRID_SIZE		(128+1)		// max dimensions of a grid mesh in memory

// when cgame directly specifies a polygon, it becomes a srfPoly_t
// as soon as it is called
typedef struct srfPoly_s {
	surfaceType_t	surfaceType;
	qhandle_t		hShader;
	int				fogIndex;
	int				numVerts;
	polyVert_t		*verts;
	int				aliceRenderfx;
} srfPoly_t;


typedef struct srfFlare_s {
	surfaceType_t	surfaceType;
	vec3_t			origin;
	vec3_t			normal;
	vec3_t			color;
} srfFlare_t;

typedef struct srfGridMesh_s {
	surfaceType_t	surfaceType;

	// dynamic lighting information
	int				dlightBits;

	// culling information
	vec3_t			meshBounds[2];
	vec3_t			localOrigin;
	float			meshRadius;

	// lod information, which may be different
	// than the culling information to allow for
	// groups of curves that LOD as a unit
	vec3_t			lodOrigin;
	float			lodRadius;
	int				lodFixed;
	int				lodStitched;
#ifdef USE_VBO
	int				vboItemIndex;
	int				vboExpectIndices;
	int				vboExpectVertices;
#endif
	// vertexes
	int				width, height;
	float			*widthLodError;
	float			*heightLodError;
	drawVert_t		verts[1];		// variable sized
} srfGridMesh_t;


#define	VERTEXSIZE	8
typedef struct {
	surfaceType_t	surfaceType;
	cplane_t	plane;

	// dynamic lighting information
#ifdef USE_LEGACY_DLIGHTS
	int			dlightBits;
#endif
#if defined( USE_LEGACY_DLIGHTS ) || defined( USE_PMLIGHT )
	vec3_t		bounds[2];
#endif
#ifdef USE_VBO
	int			vboItemIndex;
#endif
	float		*normals;

	// triangle definitions (no normals at points)
	int			numPoints;
	int			numIndices;
	int			ofsIndices;
	float		points[1][VERTEXSIZE];	// variable sized
										// there is a variable length list of indices here also
} srfSurfaceFace_t;


// misc_models in maps are turned into direct geometry by q3map
typedef struct {
	surfaceType_t	surfaceType;

	// dynamic lighting information
#ifdef USE_LEGACY_DLIGHTS
	int				dlightBits;
#endif
#ifdef USE_VBO
	int				vboItemIndex;
#endif

	// culling information (FIXME: use this!)
	vec3_t			bounds[2];
	vec3_t			localOrigin;
	float			radius;

	// triangle definitions
	int				numIndexes;
	int				*indexes;

	int				numVerts;
	drawVert_t		*verts;
} srfTriangles_t;

#include "../renderercommon/tr_wolfet_foliage_types.h"
#include "../renderercommon/tr_wolfet_decal_types.h"

typedef struct {
	vec3_t translate;
	quat_t rotate;
	vec3_t scale;
} iqmTransform_t;

// inter-quake-model
typedef struct {
	int		num_vertexes;
	int		num_triangles;
	int		num_frames;
	int		num_surfaces;
	int		num_joints;
	int		num_poses;
	struct srfIQModel_s	*surfaces;

	int		*triangles;

	// vertex arrays
	float		*positions;
	float		*texcoords;
	float		*normals;
	float		*tangents;
	byte		*colors;
	int		*influences; // [num_vertexes] indexes into influenceBlendVertexes

	// unique list of vertex blend indexes/weights for faster CPU vertex skinning
	byte		*influenceBlendIndexes; // [num_influences]
	union {
		float	*f;
		byte	*b;
	} influenceBlendWeights; // [num_influences]

	// depending upon the exporter, blend indices and weights might be int/float
	// as opposed to the recommended byte/byte, for example Noesis exports
	// int/float whereas the official IQM tool exports byte/byte
	int		blendWeightsType; // IQM_UBYTE or IQM_FLOAT

	char		*jointNames;
	int		*jointParents;
	float		*bindJoints; // [num_joints * 12]
	float		*invBindJoints; // [num_joints * 12]
	iqmTransform_t	*poses; // [num_frames * num_poses]
	float		*bounds;
} iqmData_t;

// inter-quake-model surface
typedef struct srfIQModel_s {
	surfaceType_t	surfaceType;
	char		name[MAX_QPATH];
	shader_t	*shader;
	iqmData_t	*data;
	int		first_vertex, num_vertexes;
	int		first_triangle, num_triangles;
	int		first_influence, num_influences;
} srfIQModel_t;


extern	void (*rb_surfaceTable[SF_NUM_SURFACE_TYPES])(void *);

/*
==============================================================================

BRUSH MODELS

==============================================================================
*/


//
// in memory representation
//

#define	SIDE_FRONT	0
#define	SIDE_BACK	1
#define	SIDE_ON		2

typedef struct msurface_s {
	int					viewCount;		// if == tr.viewCount, already added
	struct shader_s		*shader;
	int					fogIndex;
#ifdef USE_PMLIGHT
	int					vcVisible;		// if == tr.viewCount, is actually VISIBLE in this frame, i.e. passed facecull and has been added to the drawsurf list
	int					lightCount;		// if == tr.lightCount, already added to the litsurf list for the current light
	int					pmShadowFrame;	// if == tr.viewCount, pmShadowMask is valid for this view
	uint64_t			pmShadowMask;	// world surfaces already appended for each dlight this view
#endif // USE_PMLIGHT
	surfaceType_t		*data;			// any of srf*_t
	qboolean			ravenStyled;	// Raven vertex light that follows a light style: no static VBO
} msurface_t;


typedef struct mnode_s {
	// common with leaf and node
	int			contents;		// -1 for nodes, to differentiate from leafs
	int			visframe;		// node needs to be traversed if current
	vec3_t		mins, maxs;		// for bounding box culling
	struct mnode_s	*parent;

	// node specific
	cplane_t	*plane;
	struct mnode_s	*children[2];	

	// leaf specific
	int			cluster;
	int			area;

	msurface_t	**firstmarksurface;
	int			nummarksurfaces;
} mnode_t;

typedef struct {
	vec3_t		bounds[2];		// for culling
	msurface_t	*firstSurface;
	int			numSurfaces;
	// Enemy Territory's decals kept on this model; none for other profiles
	fnWolfETDecal_t	*wolfetDecals;
	int			numWolfETDecals;
} bmodel_t;

#define	MAX_MAP_ADVERTISEMENTS	30

typedef struct {
	int			cellId;
	bmodel_t	*bmodel;
	vec3_t		center;
	vec3_t		normal;
	vec3_t		points[4];
	int			cullState;
	GLuint		occlusionQueryIds[2];
	int			queryListIndex;
	int			viewArea;
	float		projectedNormalX;
	float		projectedNormalY;
	int			sourceIndex;
} qlAdvertisement_t;

typedef struct {
	char		name[MAX_QPATH];		// ie: maps/tim_dm2.bsp
	char		baseName[MAX_QPATH];	// ie: tim_dm2

	int			dataSize;

	int			numShaders;
	dshader_t	*shaders;

	int			numBmodels;
	bmodel_t	*bmodels;

	int			numplanes;
	cplane_t	*planes;

	int			numnodes;		// includes leafs
	int			numDecisionNodes;
	mnode_t		*nodes;

	int			numsurfaces;
	msurface_t	*surfaces;
	int			mohaaFirstDecal;		// Medal of Honor's permanent decals, built into
	int			mohaaNumDecals;			// the surfaces by tr_mohaa_world.c
	int			mohaaFirstTerrain;		// and its terrain, a surface a patch in the
	int			mohaaNumTerrain;		// map's order
	int			mohaaFirstBuiltSurface; // appended terrain, static scenery and decals,
	int			mohaaNumBuiltSurfaces;	// outside model zero's original surface range

	int			numAdvertisements;
	qlAdvertisement_t	*advertisements;

	int			nummarksurfaces;
	msurface_t	**marksurfaces;

	int			numfogs;
	qboolean	q3IHVFog;
	q3IHVModelLightNode_t *q3IHVModelLight;
	// Alice's and F.A.K.K.2's compiled lights, for model light
	const ritualModelLights_t *ritualModelLights;
	fog_t		*fogs;
	globalFog_t	globalFog;
	fnWolfETGlobalFog_t	wolfetGlobalFog;	// ET's brushless world fog

	vec3_t		lightGridOrigin;
	vec3_t		lightGridSize;
	vec3_t		lightGridInverseSize;
	int			lightGridBounds[3];
	byte		*lightGridData;
	fnRavenBspView_t ravenBsp; // Original RBSP records and light-array mapping.
	struct fnRavenStyleWorld_s *ravenStyles; // Light styles that change (tr_raven_bsp_load.h).


	int			numClusters;
	int			clusterBytes;
	const byte	*vis;			// may be passed in by CM_LoadMap to save space

	byte		*novis;			// clusterBytes of 0xff

	char		*entityString;
	const char	*entityParsePoint;
	// Academy's zoom fog range (RE_SetJKARangedFog); each world starts at 0.
	float		jkaRangedFog;
} world_t;

// One of Medal of Honor's permanent decals (tr_mohaa_world.c).
static ID_INLINE qboolean R_MOHAAStaticDecal( const world_t *world, const msurface_t *surf ) {
	const int index = (int)( surf - world->surfaces );
	return world->mohaaNumDecals > 0 && index >= world->mohaaFirstDecal
		&& index < world->mohaaFirstDecal + world->mohaaNumDecals ? qtrue : qfalse;
}

// The Medal of Honor terrain patch a surface is, or -1 (tr_mohaa_world.c).
static ID_INLINE int R_MOHAATerrainPatch( const world_t *world, const msurface_t *surf ) {
	const int index = (int)( surf - world->surfaces );
	return world->mohaaNumTerrain > 0 && index >= world->mohaaFirstTerrain
		&& index < world->mohaaFirstTerrain + world->mohaaNumTerrain ? index - world->mohaaFirstTerrain : -1;
}

//======================================================================

typedef enum {
	MOD_BAD,
	MOD_BRUSH,
	MOD_MESH,
	MOD_MDR,
	MOD_IQM,
	MOD_MDC,
	MOD_MDS,
	MOD_WOLFET_MESH,
	MOD_WOLFET_SKELETON,
	MOD_IHV_BEAM,
	MOD_ALICE_TIKI,
	MOD_ALICE_SPRITE,
	MOD_MOHAA_TIKI
} modtype_t;

// American McGee's Alice's definition surface flags the renderer reads.
#define ALICE_SURFACE_NODRAW		0x04
#define ALICE_SURFACE_NOMIPMAPS		0x100
#define ALICE_SURFACE_NOPICMIP		0x200

// One surface of an Alice TIKI model, drawn with the pose its entity gets
// this frame; see tr_alice.c.
typedef struct aliceSurface_s {
	surfaceType_t	surfaceType;
	struct model_s	*model;
	int				index;
	int				flags;
	int				numVerts;
	int				numIndexes;
	int				numSkins;
	struct shader_s	*shaders[4];
} aliceSurface_t;

// One surface of a Medal of Honor TIKI model, skinned by the engine with the
// pose its entity gets this frame; see tr_mohaa.c.
typedef struct mohaaSurface_s {
	surfaceType_t	surfaceType;
	struct model_s	*model;
	int				index;
	int				flags;
	int				numVerts;
	int				numIndexes;
	int				numSkins;
	struct shader_s	*shaders[4];
} mohaaSurface_t;

typedef struct aliceSprite_s {
	float			width, height;
	float			originX, originY;
	struct shader_s	*shader;
} aliceSprite_t;

#include "../renderercommon/tr_mdc_model_types.h"
#include "../renderercommon/tr_mds_model_types.h"
#include "../renderercommon/tr_wolfet_model_types.h"

typedef struct model_s {
	char		name[MAX_QPATH];
	modtype_t	type;
	int			index;		// model = tr.models[model->index]

	int			dataSize;	// just for listing purposes
	bmodel_t	*bmodel;		// only if type == MOD_BRUSH
	md3Header_t	*md3[MD3_MAX_LODS];	// only if type == MOD_MESH
	mdcModel_t	*mdc[MD3_MAX_LODS];	// only if type == MOD_MDC
	mdsModel_t	*mds;	// only if type == MOD_MDS
	wolfetMeshModel_t	*wolfetMesh;		// only if type == MOD_WOLFET_MESH
	wolfetSkeletonModel_t	*wolfetSkeleton;	// only if type == MOD_WOLFET_SKELETON
	void	*modelData;			// only if type == (MOD_MDR | MOD_IQM)
	int		aliceTiki;				// only if type == MOD_ALICE_TIKI: the engine's handle
	const void	*aliceModel;		// ... and the definition it names
	struct aliceSurface_s	*aliceSurfaces;
	int		numAliceSurfaces;
	struct aliceSprite_s	*aliceSprite;	// only if type == MOD_ALICE_SPRITE
	const void	*mohaaTiki;			// only if type == MOD_MOHAA_TIKI: the engine's definition
	struct mohaaSurface_s	*mohaaSurfaces;
	int		numMohaaSurfaces;

	int			 numLods;
} model_t;

#define	MAX_MOD_KNOWN	1024

void		R_ModelInit (void);
model_t		*R_GetModelByHandle( qhandle_t hModel );
int			R_LerpTag( orientation_t *tag, qhandle_t handle, int startFrame, int endFrame, 
					 float frac, const char *tagName );
int R_LerpTagEntity( orientation_t *tag, const refEntity_t *entity, const char *name, int first );
void		R_ModelBounds( qhandle_t handle, vec3_t mins, vec3_t maxs );
qboolean R_ModelIsRuntimeMDR( qhandle_t handle );

void		R_Modellist_f (void);
void		R_AdvertisementList_f( void );
void		R_UpdateAdvertisements( void );

//====================================================

#define	MAX_DRAWIMAGES			2048
#define	MAX_SKINS				1024


#define	MAX_DRAWSURFS			0x20000
#define	DRAWSURF_MASK			(MAX_DRAWSURFS-1)

/*

the drawsurf sort data is packed into a single 32 bit value so it can be
compared quickly during the qsorting process

the bits are allocated as follows:

0 - 1	: dlightmap index
//2		: used to be clipped flag REMOVED - 03.21.00 rad
2 - 6	: fog index
11 - 20	: entity index
21 - 31	: sorted shader index

	TTimo - 1.32
0-1   : dlightmap index
2-6   : fog index
7-16  : entity index
17-30 : sorted shader index
*/
#define	DLIGHT_BITS 1 // qboolean in opengl1 renderer
#define	DLIGHT_MASK ((1<<DLIGHT_BITS)-1)
#define	FOGNUM_BITS 5
#define	FOGNUM_MASK ((1<<FOGNUM_BITS)-1)

#define	QSORT_FOGNUM_SHIFT	DLIGHT_BITS
#define	QSORT_REFENTITYNUM_SHIFT (QSORT_FOGNUM_SHIFT + FOGNUM_BITS)
#define	QSORT_SHADERNUM_SHIFT	(QSORT_REFENTITYNUM_SHIFT+REFENTITYNUM_BITS)
#if (QSORT_SHADERNUM_SHIFT+SHADERNUM_BITS) > 32
	#error "Need to update sorting, too many bits."
#endif
#define QSORT_REFENTITYNUM_MASK (REFENTITYNUM_MASK << QSORT_REFENTITYNUM_SHIFT)

extern	int			gl_filter_min, gl_filter_max;

/*
** performanceCounters_t
*/
typedef struct {
	int		c_sphere_cull_patch_in, c_sphere_cull_patch_clip, c_sphere_cull_patch_out;
	int		c_box_cull_patch_in, c_box_cull_patch_clip, c_box_cull_patch_out;
	int		c_sphere_cull_md3_in, c_sphere_cull_md3_clip, c_sphere_cull_md3_out;
	int		c_box_cull_md3_in, c_box_cull_md3_clip, c_box_cull_md3_out;

	int		c_leafs;
	int		c_dlightSurfaces;
	int		c_dlightSurfacesCulled;
	int		c_csmCascades;
	int		c_csmResolution;
	int		c_csmMaxDistance;
#ifdef USE_PMLIGHT
	int		c_light_cull_out;
	int		c_light_cull_in;
	int		c_lit_leafs;
	int		c_lit_surfs;
	int		c_lit_culls;
	int		c_lit_masks;
	int		c_dlightShadowConsidered;
	int		c_dlightShadowCandidates;
	int		c_dlightShadowPlanned;
	int		c_dlightShadowSkippedDisabled;
	int		c_dlightShadowSkippedLinear;
	int		c_dlightShadowSkippedNoSurfaces;
	int		c_dlightShadowSkippedInvalid;
	int		c_dlightShadowSkippedCasterOverflow;
	int		c_dlightShadowSkippedBudget;
	int		c_dlightShadowSkippedLowValue;
	int		c_dlightShadowAtlasWidth;
	int		c_dlightShadowAtlasHeight;
	int		c_dlightShadowAtlasFaceSize;
	int		c_dlightShadowAtlasFill;
	int		c_csmSkippedDisabled;
	int		c_csmSkippedNoWorldRef;
	int		c_csmSkippedNoSun;
	int		c_csmSkippedProjection;
	int		c_csmSkippedAtlas;
	int		c_csmSkippedStrength;
	int		c_csmSkippedZeroCascades;
#endif
} frontEndCounters_t;

#define	FOG_TABLE_SIZE		256
#define FUNCTABLE_SIZE		1024
#define FUNCTABLE_SIZE2		10
#define FUNCTABLE_MASK		(FUNCTABLE_SIZE-1)

// the renderer front end should never modify glstate_t
typedef struct {
	GLuint		currenttextures[ MAX_TEXTURE_UNITS ];
	int			currenttmu;
	qboolean	finishCalled;
	GLint		texEnv[2];
	cullType_t	faceCulling;
	unsigned	glStateBits;
	unsigned	glClientStateBits[ MAX_TEXTURE_UNITS ];
	int			currentArray;
} glstate_t;

typedef struct glstatic_s {
	// unmodified width/height according to actual \r_mode*
	int windowWidth;
	int windowHeight;
	int captureWidth;
	int captureHeight;
	int maxRenderTargetSize; // GPU attachments bypass the legacy image resampler
	int initTime;
	qboolean deviceSupportsGamma;
} glstatic_t;

typedef struct {
	int		c_surfaces, c_shaders, c_vertexes, c_indexes, c_totalIndexes;
	float	c_overDraw;
	
	int		c_dlightVertexes;
	int		c_dlightIndexes;

	int		c_flareAdds;
	int		c_flareTests;
	int		c_flareRenders;

	int		msec;			// total msec for backend run
#ifdef USE_PMLIGHT
	int		c_lit_batches;
	int		c_lit_vertices;
	int		c_lit_indices;
	int		c_lit_indices_latecull_in;
	int		c_lit_indices_latecull_out;
	int		c_lit_vertices_lateculltest;
	int		c_dlightShadowAtlasLights;
	int		c_dlightShadowAtlasFaces;
	int		c_dlightShadowAtlasBatches;
	int		c_dlightShadowAtlasDraws;
	int		c_dlightShadowAtlasSurfaces;
	int		c_dlightShadowAtlasMsec;
	int		c_spotShadowAtlasCacheHits;
	int		c_spotShadowAtlasCacheMisses;
	int		c_spotShadowAtlasCacheUncacheable;
	int		c_csmShadowAtlasSurfaces;
	int		c_csmShadowAtlasCacheHits;
	int		c_csmShadowAtlasCacheMisses;
	int		c_csmShadowAtlasCacheUncacheable;
	int		c_csmShadowAtlasMsec;
	int		c_csmShadowReceiverWorldSurfaces;
	int		c_csmShadowReceiverEntitySurfaces;
	int		c_csmShadowReceiverBakedSurfaces;
#endif
} backEndCounters_t;

typedef struct videoFrameCommand_s {
	int					commandId;
	int					width;
	int					height;
	byte				*captureBuffer;
	byte				*encodeBuffer;
	qboolean			motionJpeg;
} videoFrameCommand_t;

enum {
	SCREENSHOT_PNG = 1<<0,
	SCREENSHOT_TGA = 1<<1,
	SCREENSHOT_JPG = 1<<2,
	SCREENSHOT_BMP = 1<<3,
	SCREENSHOT_BMP_CLIPBOARD = 1<<4,
	SCREENSHOT_AVI = 1<<5 // take video frame
};

// all state modified by the back end is separated
// from the front end state
typedef struct {
	trRefdef_t	refdef;
	viewParms_t	viewParms;
	orientationr_t	or;
	backEndCounters_t	pc;
#ifdef USE_PMLIGHT
	shadowManager_t	shadowManagerDebug;
#endif
	qboolean	isHyperspace;
	const trRefEntity_t *currentEntity;
	qboolean	skyRenderedThisView;	// flag for drawing sun

	qboolean	projection2D;	// if qtrue, drawstretchpic doesn't need to change modes
	qboolean scissor2DSet;
	fnScissorRect_t scissor2D;
	color4ub_t	color2D;
	qboolean	doneSurfaces;   // done any 3d surfaces already
	qboolean	liquidScreenMapDone; // stable pre-fog snapshot is ready for liquid refraction
	qboolean	bloomProtectHighlights; // preserve dark cel/player-highlight edges during bloom composite
	trRefEntity_t	entity2D;	// currentEntity will point at this when doing 2D rendering

	int		screenshotMask;		// png | tga | jpg | bmp
	char	screenshotPNG[ MAX_OSPATH ];
	char	screenshotTGA[ MAX_OSPATH ];
	char	screenshotJPG[ MAX_OSPATH ];
	char	screenshotBMP[ MAX_OSPATH ];
	qboolean screenShotPNGsilent;
	qboolean levelshotPending;
	// Elite Force single player's picture of the screen, taken at the end of
	// this frame: where its pixels go, how wide they are, and the flag the
	// backend sets once they are there.
	byte	*stvefThumbnail;
	int		stvefThumbnailSide;
	qboolean *stvefThumbnailDone;
	int		aliceSaveshotHeight;	// non-zero: the capture above is Alice's saveshot, this tall
	qboolean screenShotTGAsilent;
	qboolean screenShotJPGsilent;
	qboolean screenShotBMPsilent;
	int		screenshotCubeFormat;
	qboolean screenshotCubeSilent;
	qboolean screenshotCubeActive;
	qboolean screenshotCubeFrontPending;
	qboolean screenshotCubeFailed;
	int		screenshotCubeFrontX;
	int		screenshotCubeFrontY;
	int		screenshotCubeFrontSize;
	char	screenshotCubeNames[6][ MAX_OSPATH ];
	vec3_t	screenshotCubeVieworg[6];
	vec3_t	screenshotCubeViewaxis[6][3];
	videoFrameCommand_t	vcmd;	// avi capture
	
	qboolean throttle;
	qboolean drawConsole;
	qboolean doneShadows;

	qboolean screenMapDone;
	qboolean doneBloom;
	qboolean doneMotionBlur;
	qboolean doneUnderwater;

	// Elite Force: the alpha forced on the batch being flushed, or 0
	// (renderercommon/tr_stvef_alpha.h).
	int stvefForcedAlpha;
} backEndState_t;

typedef struct drawSurfsCommand_s drawSurfsCommand_t;

/*
** trGlobals_t 
**
** Most renderer globals are defined here.
** backend functions should never modify any of these fields,
** but may read fields that aren't dynamically modified
** by the frontend.
*/
typedef struct {
	qboolean				registered;		// cleared at shutdown, set at beginRegistration
	qboolean				inited;			// cleared at shutdown, set at InitOpenGL

	int						visCount;		// incremented every time a new vis cluster is entered
	int						frameCount;		// incremented every frame
	int						sceneCount;		// incremented every scene
	int						viewCount;		// incremented every view (twice a scene if portaled)
											// and every R_MarkFragments call
#ifdef USE_PMLIGHT
	int						lightCount;		// incremented for each dlight in the view
#endif

	int						frameSceneNum;	// zeroed at RE_BeginFrame
	int						cubemapDrawSurfLimit;
	qboolean				cubemapDrawSurfLimitHit;

	qboolean				worldMapLoaded;
	fnRTCWFogState_t		rtcwFog;
	qboolean				rtcwSkyPortal;
	// Jedi Academy: a sky portal's scene has been drawn in this level
	// (renderercommon/tr_jka_sky_portal.h)
	qboolean				jkaSkyPortal;
	// Alice: the `portalsky` surfaces the current view found instead of
	// drawing them, and whether this scene has drawn its sky portal
	int						numAliceSkyPortalSurfaces;
	qboolean				aliceSkyPortalRendered;
	world_t					*world;

	const byte				*externalVisData;	// from RE_SetWorldVisData, shared with CM_Load

	image_t					*defaultImage;
	image_t					*scratchImage[ MAX_VIDEO_HANDLES ];
	image_t					*webUIImage;
	qhandle_t				webUIShader;
	image_t					*fogImage;
	image_t					*dlightImage;	// inverse-quare highlight for projective adding
	image_t					*flareImage;
	image_t					*blackImage;
	image_t					*whiteImage;			// full of 0xff
	image_t					*identityLightImage;	// full of tr.identityLightByte

	shader_t				*defaultShader;
	shader_t				*whiteShader;
	shader_t				*aliceAdditiveWhiteShader;
	shader_t				*ihvParticleShader;
	shader_t *ihvBeamShader;
	shader_t				*cinematicShader;
	image_t *stvefRawImages[32];
	shader_t *stvefRawShaders[32];
	int stvefRawFrame, stvefRawUsed;
	shader_t				*shadowShader;
	shader_t				*projectionShadowShader;
	shader_t				*enemyRimShader;
	shader_t				*enemyOutlineShader;

	shader_t				*flareShader;
	shader_t *rtcwSpotFlareShader;
	shader_t				*lensFlareShader;
	shader_t				*sunShader;
	fnRTCWWorldShader_t rtcwWorld;

	int						numLightmaps;
	image_t					**lightmaps;
	vec3_t					*lightmapAverageColors;

	qboolean				mergeLightmaps;
	float					lightmapOffset[2];	// current shader lightmap offset
	float					lightmapScale[2];	// for lightmap atlases
	int						lightmapMod;		// for lightmap atlases

	trRefEntity_t			*currentEntity;
	trRefEntity_t			worldEntity;		// point currentEntity at this when rendering world
	int						currentEntityNum;
	int						shiftedEntityNum;	// currentEntityNum << QSORT_REFENTITYNUM_SHIFT
	model_t					*currentModel;

	viewParms_t				viewParms;

	float					identityLight;		// 1.0 / ( 1 << overbrightBits )
	int						identityLightByte;	// identityLight * 255
	int						overbrightBits;		// r_overbrightBits->integer, but set to 0 if no hw gamma

	orientationr_t			or;					// for current entity

	trRefdef_t				refdef;

	int						viewCluster;
#ifdef USE_PMLIGHT
	dlight_t				*light;				// current light during R_RecursiveLightNode
#endif
	worldSun_t				worldSun;
	vec3_t					sunLight;			// from the sky shader for this level
	vec3_t					sunColor;
	float					sunIntensity;
	qboolean				sunParmsValid;
	vec3_t					sunDirection;		// direction from the world toward the sky sun
	staticMapLights_t		staticMapLights;
	surfaceLightProxies_t	surfaceLightProxies;
	shadowManager_t			shadowManager;
	shadowCorrectnessDebug_t shadowCorrectnessDebug;
	csmPlan_t				csm;
	csmPlan_t				csmDebugPlan;

	frontEndCounters_t		pc;
	int						frontEndMsec;		// not in pc due to clearing issue

	//
	// put large tables at the end, so most elements will be
	// within the +/32K indexed range on risc processors
	//
	model_t					*models[MAX_MOD_KNOWN];
	int						numModels;

	int						numImages;
	image_t					*images[MAX_DRAWIMAGES];

	// shader indexes from other modules will be looked up in tr.shaders[]
	// shader indexes from drawsurfs will be looked up in sortedShaders[]
	// lower indexed sortedShaders must be rendered first (opaque surfaces before translucent)
	int						numShaders;
	shader_t				*shaders[MAX_SHADERS];
	shader_t				*sortedShaders[MAX_SHADERS];

	int						numSkins;
	skin_t					*skins[MAX_SKINS + 1]; /* IHV has no reserved native fallback slot. */

	float					sinTable[FUNCTABLE_SIZE];
	float					ihvModelSines[1024]; // private native IHV MD3 normal samples
	float					squareTable[FUNCTABLE_SIZE];
	float					triangleTable[FUNCTABLE_SIZE];
	float					sawToothTable[FUNCTABLE_SIZE];
	float					inverseSawToothTable[FUNCTABLE_SIZE];
	float					fogTable[FOG_TABLE_SIZE];

	qboolean				mapLoading;

	int						needScreenMap;
#ifdef USE_VULKAN
	drawSurfsCommand_t		*drawSurfCmd;
	int						numDrawSurfCmds;
	int						lastRenderCommand;
	int						numFogs; // read before parsing shaders
#endif

	qboolean				vertexLightingAllowed;
	// Enemy Territory's decal projectors for the scene being built. Only the
	// front end presses them, so they stay out of the refdef each draw
	// command copies.
	int			numWolfETDecalProjectors;
	fnWolfETDecalProjector_t	wolfetDecalProjectors[FN_WOLFET_MAX_DECAL_PROJECTORS];
} trGlobals_t;


extern backEndState_t	backEnd;
extern trGlobals_t	tr;

extern int	gl_clamp_mode;

extern glstate_t	glState;		// outside of TR since it shouldn't be cleared during ref re-init

extern glstatic_t gls;

extern void myGlMultMatrix(const float *a, const float *b, float *out);

#ifdef USE_VULKAN
extern Vk_Instance	vk;				// shouldn't be cleared during ref re-init
extern Vk_World		vk_world;		// this data is cleared during ref re-init
#endif

//
// cvars
//
extern cvar_t	*r_flareSize;
extern cvar_t	*r_flareFade;
extern cvar_t	*r_flareCoeff;			// coefficient for the flare intensity falloff function. 

extern cvar_t	*r_railWidth;
extern cvar_t	*r_railCoreWidth;
extern cvar_t	*r_railSegmentLength;

extern cvar_t	*r_znear;				// near Z clip plane
extern cvar_t	*r_zproj;				// z distance of projection plane
extern cvar_t	*r_stereoSeparation;			// separation of cameras for stereo rendering

extern cvar_t	*r_lodbias;				// push/pull LOD transitions
extern cvar_t	*r_lodscale;
extern cvar_t	*r_lerpmodels;

extern cvar_t	*r_teleporterFlash;		// teleport hyperspace visual

extern cvar_t	*r_wolffog;
extern cvar_t	*r_drawfoliage;	// registered for Enemy Territory alone
extern cvar_t	*r_fastsky;				// controls whether sky should be cleared or drawn
extern cvar_t	*r_neatsky;				// nomip and nopicmip for skyboxes, cnq3 like look
extern cvar_t	*r_drawSun;				// controls drawing of sun quad
extern cvar_t	*r_dynamiclight;		// dynamic lights enabled/disabled
extern cvar_t	*r_depthFade;			// soft-particle depth fade enabled/disabled
extern cvar_t	*r_fogMode;				// 0 - legacy lookup, 1 - analytic
extern cvar_t	*r_globalFog;			// opt-in per-map screen-space global fog
extern cvar_t	*r_globalFogStrength;	// global fog opacity multiplier
extern cvar_t	*r_celShading;			// cel shading enabled/disabled on model entities
extern cvar_t	*r_celShadingWorld;		// cel edge outlines enabled/disabled on BSP world geometry
extern cvar_t	*r_celShadingWorldWidth;		// screen-space world cel outline radius in pixels
extern cvar_t	*r_celShadingWorldAlpha;		// screen-space world cel outline opacity
extern cvar_t	*r_celShadingWorldDepthThreshold;	// depth discontinuity threshold for world cel outlines
extern cvar_t	*r_celShadingModelShadows;	// diffuse shadow bands enabled/disabled on model entities
extern cvar_t	*r_celViewWeapon;		// first-person weapon cel shading enabled/disabled
extern cvar_t	*r_celShadingSteps;		// diffuse lighting bands for cel shading
extern cvar_t	*r_celOutline;			// outline shell enabled/disabled on model entities
extern cvar_t	*r_celOutlineScale;		// shell expansion factor for cel outlines
extern cvar_t	*r_celOutlineAlpha;		// model cel outline opacity
extern cvar_t	*r_celViewWeaponOutlineScale;	// first-person weapon shell expansion factor
extern cvar_t	*r_celViewWeaponOutlineAlpha;	// first-person weapon cel outline opacity
extern cvar_t	*r_celOutlineColor;		// outline color in "r g b a"
extern cvar_t	*r_mergeLightmaps;
#ifdef USE_PMLIGHT
extern cvar_t	*r_dlightMode;			// 0 - vq3, 1 - pmlight
extern cvar_t	*r_dlightSpecPower;		// 1 - 32
extern cvar_t	*r_dlightSpecColor;		// -1.0 - 1.0
extern cvar_t	*r_dlightFalloff;		// 0.0 - 1.0
extern cvar_t	*r_dlightShadows;		// 0 - 1
extern cvar_t	*r_dlightShadowStrength;	// 0.0 - 1.0
extern cvar_t	*r_dlightShadowBias;		// 0.0 - 64.0
extern cvar_t	*r_dlightShadowCasterDepthBias;	// 0.0 - 64.0
extern cvar_t	*r_dlightShadowCasterSlopeBias;	// 0.0 - 8.0
extern cvar_t	*r_dlightShadowCasterNormalBias;	// 0.0 - 8.0
extern cvar_t	*r_dlightShadowCasterReuse;	// 0 - 1
extern cvar_t	*r_dlightShadowFilter;		// 0 - 2
extern cvar_t	*r_dlightShadowMaxLights;	// 0 - MAX_DLIGHTS
extern cvar_t	*r_dlightShadowResolution;	// 64 - 1024
extern cvar_t	*r_dlightShadowDebug;		// 0 - 1
extern cvar_t	*r_spotShadows;			// 0 - 1
extern cvar_t	*r_spotShadowMaxLights;	// 0 - SPOT_SHADOW_MAX_LIGHTS
extern cvar_t	*r_spotShadowResolution;	// 64 - 1024
extern cvar_t	*r_spotShadowDebug;		// 0 - 1
extern cvar_t	*r_dlightScale;			// 0.1 - 1.0
extern cvar_t	*r_dlightIntensity;		// 0.1 - 1.0
#endif
extern cvar_t	*r_muzzleFlashDlightOffset;	// -64.0 - 64.0
extern cvar_t	*r_muzzleFlashDlightShadows;	// 0 - 1
extern cvar_t	*r_dlightSaturation;	// 0.0 - 1.0
extern cvar_t	*r_dlightOverbrightGamut;	// 0.0 - 1.0
extern cvar_t	*r_staticLights;			// 0 - 1
extern cvar_t	*r_staticLightMaxLights;		// 0 - MAX_DLIGHTS
extern cvar_t	*r_staticLightShadows;		// 0 - 1
extern cvar_t	*r_staticLightShadowMaxLights; // 0 - MAX_DLIGHTS
extern cvar_t	*r_staticLightDebug;			// 0 - 1
extern cvar_t	*r_surfaceLightProxies;		// 0 - 1
extern cvar_t	*r_surfaceLightProxyMaxLights; // 0 - MAX_DLIGHTS
extern cvar_t	*r_surfaceLightProxyShadows;	// 0 - 1
extern cvar_t	*r_surfaceLightProxyShadowMaxLights; // 0 - MAX_DLIGHTS
extern cvar_t	*r_surfaceLightProxyDebug;	// 0 - 1
extern cvar_t	*r_csmShadows;			// 0 - 1
extern cvar_t	*r_csmCascadeCount;		// 1 - CSM_MAX_CASCADES
extern cvar_t	*r_csmMaxDistance;		// maximum shadowed camera distance
extern cvar_t	*r_csmSplitLambda;		// 0.0 - 1.0
extern cvar_t	*r_csmResolution;		// nominal per-cascade shadow-map resolution
extern cvar_t	*r_csmShadowStrength;	// 0.0 - 1.0
extern cvar_t	*r_csmShadowFilter;		// 0 - 2
extern cvar_t	*r_csmShadowBias;		// 0.0 - 64.0
extern cvar_t	*r_csmCasterDepthBias;	// 0.0 - 64.0
extern cvar_t	*r_csmCasterSlopeBias;	// 0.0 - 8.0
extern cvar_t	*r_csmCasterNormalBias;	// 0.0 - 8.0
extern cvar_t	*r_csmDebug;			// 0 - 1
extern cvar_t	*r_csmDebugFallback;		// 0 - 4
extern cvar_t	*r_shadowCorrectness;	// 0 - 1
#ifdef USE_VULKAN
extern cvar_t	*r_device;
#ifdef USE_VBO
extern cvar_t	*r_vbo;
#endif
extern cvar_t	*r_fbo;
extern cvar_t	*r_hdr;
extern cvar_t	*r_hdrPrecision;
extern cvar_t	*r_srgbTextures;
extern cvar_t	*r_hdrDisplay;
extern cvar_t	*r_hdrDisplayPaperWhite;
extern cvar_t	*r_hdrDisplayMaxLuminance;
extern cvar_t	*r_hdrDisplayMaxCLL;
extern cvar_t	*r_hdrDisplayMaxFALL;
extern cvar_t	*r_outputBackend;
extern cvar_t	*r_outputAllowExperimentalLinuxHDR;
extern cvar_t	*r_tonemap;
extern cvar_t	*r_tonemapExposure;
extern cvar_t	*r_hudExcludePostProcess;
extern cvar_t	*r_colorGrade;
extern cvar_t	*r_colorGradeLift;
extern cvar_t	*r_colorGradeGamma;
extern cvar_t	*r_colorGradeGain;
extern cvar_t	*r_colorGradeWhitePoint;
extern cvar_t	*r_colorGradeAdaptWhitePoint;
extern cvar_t	*r_colorGradeLUT;
extern cvar_t	*r_colorGradeLUTScale;
extern cvar_t	*r_bloom;
extern cvar_t	*r_bloom_threshold;
extern cvar_t	*r_bloom_intensity;
extern cvar_t	*r_bloom_threshold_mode;
extern cvar_t	*r_bloom_modulate;
extern cvar_t	*r_bloom_soft_knee;
extern cvar_t	*r_motionBlur;
extern cvar_t	*r_motionBlurStrength;
extern cvar_t	*r_liquid;
extern cvar_t	*r_liquidResolution;
extern cvar_t	*r_liquidRefraction;
extern cvar_t	*r_entityRefraction;
qboolean RB_EntityRefractionReady( void );	// tr_backend.c: the snapshot behind this distortion copy
extern cvar_t	*r_liquidWarpScale;
extern cvar_t	*r_liquidReflection;
extern cvar_t	*r_liquidRipples;

extern cvar_t	*r_underwater;			// opt-in submerged-view compositor
extern cvar_t	*r_underwaterWarp;		// submerged screen warp amplitude
extern cvar_t	*r_underwaterDispersion;	// submerged chromatic dispersion
extern cvar_t	*r_underwaterFog;		// submerged depth absorption strength
extern cvar_t	*r_underwaterVignette;		// submerged edge darkening
extern cvar_t	*r_crt;
extern cvar_t	*r_crtAmount;
extern cvar_t	*r_crtScanlineStrength;
extern cvar_t	*r_crtMaskStrength;
extern cvar_t	*r_crtCurvature;
extern cvar_t	*r_crtChromatic;
extern cvar_t	*r_ext_multisample;
extern cvar_t	*r_ext_supersample;
extern cvar_t	*r_ext_alpha_to_coverage;
extern cvar_t	*r_renderWidth;
extern cvar_t	*r_renderHeight;
extern cvar_t	*r_renderScale;
#endif

extern cvar_t	*r_dlightBacks;			// dlight non-facing surfaces for continuity

extern	cvar_t	*r_norefresh;			// bypasses the ref rendering
extern	cvar_t	*r_drawentities;		// disable/enable entity rendering
extern	cvar_t	*r_drawworld;			// disable/enable world rendering
extern	cvar_t	*r_speeds;				// various levels of information display
extern  cvar_t	*r_detailTextures;		// enables/disables detail texturing stages
// American McGee's Alice only (registered for that profile, null otherwise)
extern	cvar_t	*r_shaderlod;			// `if shaderlod <f>` passes when this exceeds f
extern	cvar_t	*r_drawstaticdecals;	// Medal of Honor: draws the level's permanent decals
extern	cvar_t	*ter_minMarkRadius;		// Medal of Honor: the smallest decal cut on terrain
extern	cvar_t	*r_farplane;			// overrides the far plane distance when nonzero
extern	cvar_t	*r_farplane_color;
extern	cvar_t	*r_farplane_nocull;
extern	cvar_t	*r_farplane_nofog;
extern	cvar_t	*r_farplane_pulse;
extern	cvar_t	*r_farplane_pulseFrequency;
extern	cvar_t	*r_skyportal;			// place the sky portal at r_skyportal_origin
extern	cvar_t	*r_skyportal_origin;
extern	cvar_t	*r_debuglines_depthmask;
extern	cvar_t	*r_stipplelines;
extern	cvar_t	*r_novis;				// disable/enable usage of PVS
extern	cvar_t	*r_nocull;
extern	cvar_t	*r_facePlaneCull;		// enables culling of planar surfaces with back side test
extern	cvar_t	*r_nocurves;
extern	cvar_t	*r_showcluster;

extern cvar_t	*r_gamma;

extern	cvar_t	*r_nobind;						// turns off binding to appropriate textures
extern	cvar_t	*r_singleShader;				// make most world faces use default shader
extern	cvar_t	*r_roundImagesDown;
extern	cvar_t	*r_jobResample;
extern	cvar_t	*r_jobResampleMinPixels;
extern	cvar_t	*r_jobResampleGrain;
extern	cvar_t	*r_resampleLog;
extern	cvar_t	*r_jobSortDrawSurfs;
extern	cvar_t	*r_jobSortMinSurfs;
extern	cvar_t	*r_jobSortGrain;
extern	cvar_t	*r_colorMipLevels;				// development aid to see texture mip usage
extern	cvar_t	*r_picmip;						// controls picmip values
extern cvar_t *r_picmip2; // RTCW SP character texture quality.
extern	cvar_t	*r_picmipFilter;				// filters shader paths allowed to picmip
extern	cvar_t	*r_nomip;						// apply picmip only on worldspawn textures
extern	cvar_t	*r_finish;
extern	cvar_t	*r_textureMode;
extern	cvar_t	*r_offsetFactor;
extern	cvar_t	*r_offsetUnits;

extern	cvar_t	*r_fullbright;					// avoid lightmap pass
extern	cvar_t	*r_lightmap;					// render lightmaps only
extern	cvar_t	*r_vertexLight;					// vertex lighting mode for better performance

extern	cvar_t	*r_showtris;					// enables wireframe rendering of the world
extern	cvar_t	*r_showsky;						// forces sky in front of all surfaces
extern	cvar_t	*r_shownormals;					// draws wireframe normals
extern	cvar_t	*r_clear;						// force screen clear every frame

extern	cvar_t	*r_shadows;						// controls shadows: 0 = none, 1 = blur, 2 = stencil, 3 = black planar projection
extern	cvar_t	*r_flares;						// light flares

extern	cvar_t	*r_intensity;

extern	cvar_t	*r_lockpvs;
extern	cvar_t	*r_noportals;
extern	cvar_t	*r_portalOnly;

extern	cvar_t	*r_subdivisions;
extern	cvar_t	*r_lodCurveError;
extern	cvar_t	*r_skipBackEnd;

extern	cvar_t	*r_greyscale;
extern	cvar_t	*r_dither;
extern	cvar_t	*r_presentBits;

extern	cvar_t	*r_ignoreGLErrors;

extern	cvar_t	*r_overBrightBits;
extern	cvar_t	*r_mapOverBrightBits;
extern	cvar_t	*r_mapOverBrightCap;
extern	cvar_t	*r_mapGreyScale;

extern	cvar_t	*r_debugSurface;
extern	cvar_t	*r_simpleMipMaps;

extern	cvar_t	*r_showImages;
extern	cvar_t	*r_defaultImage;
extern	cvar_t	*r_debugSort;
extern	cvar_t	*r_vk_debug_framegraph;
extern	cvar_t	*r_vk_debug_lifetime;
extern	cvar_t	*r_vk_debug_markers;
extern	cvar_t	*r_vk_debug_validation;
#ifdef USE_VULKAN_RT
extern	cvar_t	*r_rt_caps_report;
extern	cvar_t	*r_rt_mode;
extern	cvar_t	*r_rt_require;
extern	cvar_t	*r_rt_backend;
extern	cvar_t	*r_rt_debug_visualizer;
extern	cvar_t	*r_rt_debug_light;
extern	cvar_t	*r_rt_debug_light_mode;
extern	cvar_t	*r_rt_debug_as_stats;
extern	cvar_t	*r_rt_perf_timing;
extern	cvar_t	*r_rt_perf_interval;
extern	cvar_t	*r_rt_async_overlap;
extern	cvar_t	*r_rt_texture_stream_budget_mb;
extern	cvar_t	*r_rt_ui_passthrough;
extern	cvar_t	*r_rt_iqm_skinning;
extern	cvar_t	*r_rt_emissive_scale;
extern	cvar_t	*r_rt_emissive_light;
extern	cvar_t	*r_rt_animated_lights;
extern	cvar_t	*r_rt_camera;
extern	cvar_t	*r_rt_exposure;
extern	cvar_t	*r_rt_exposure_bias;
extern	cvar_t	*r_rt_exposure_speed;
extern	cvar_t	*r_rt_tonemap_range;
extern	cvar_t	*r_rt_tonemap_curve;
extern	cvar_t	*r_rt_checkerboard;
extern	cvar_t	*r_rt_indirect_divisor;
extern	cvar_t	*r_rt_frame_budget_ms;
extern	cvar_t	*r_rt_low_latency;
extern	cvar_t	*r_rt_device_local;
extern	cvar_t	*r_rt_light_reuse;
extern	cvar_t	*r_rt_test_caster;
extern	cvar_t	*r_rt_test_fail_trace;
extern	cvar_t	*r_rt_lighting;
extern	cvar_t	*r_rt_bounces;
extern	cvar_t	*r_rt_patch_shadows;
extern	cvar_t	*r_rt_material_maps;
extern	cvar_t	*r_rt_liquids;
extern	cvar_t	*r_rt_accumulate;
extern	cvar_t	*r_rt_specular;
extern	cvar_t	*r_rt_mis;
extern	cvar_t	*r_rt_parallax;
extern	cvar_t	*r_rt_dlight_scale;
extern	cvar_t	*r_rt_denoise;
extern	cvar_t	*r_rt_denoise_iterations;
extern	cvar_t	*r_rt_indirect_strength;
extern	cvar_t	*r_rt_sky_intensity;
extern	cvar_t	*r_rt_sun_intensity;
#endif

extern	cvar_t	*r_printShaders;

extern cvar_t	*r_marksOnTriangleMeshes;

//====================================================================

void R_SwapBuffers( int );

void R_RenderView( const viewParms_t *parms );

void R_AddMD3Surfaces( trRefEntity_t *e, dlightShadowCasterContext_t *casterContext );
void R_AddWolfETSurfaces( trRefEntity_t *e, dlightShadowCasterContext_t *casterContext );
qboolean R_LoadAliceTiki( model_t *mod, const char *name );
qboolean R_LoadAliceSprite( model_t *mod, const char *name );
void R_AliceModelBounds( const model_t *mod, vec3_t mins, vec3_t maxs );
void R_AddAliceTikiSurfaces( trRefEntity_t *ent, dlightShadowCasterContext_t *casterContext );
void RB_SurfaceAliceTiki( void *data );
#ifdef USE_VULKAN_RT
const shader_t *R_AliceSurfaceShader( const trRefEntity_t *ent, const aliceSurface_t *surface, int surfaceIndex );
qboolean R_AliceTraceable( const trRefEntity_t *ent, const model_t *mod );
qboolean R_AliceTracePose( const trRefEntity_t *ent, const model_t *mod, aliceRenderEntity_t *outState );
qboolean R_AliceTikiTessellateTraceSurface( const trRefEntity_t *ent, const aliceSurface_t *surface,
	vec4_t *xyz, vec4_t *normal, vec2_t *st, glIndex_t *indexes, int maxVerts, int maxIndexes,
	int *outVerts, int *outIndexes );
#endif
// Medal of Honor's TIKI models (tr_mohaa.c).
qhandle_t RE_RegisterMOHAATiki( const char *name, const void *tiki );
void R_MOHAAModelBounds( const model_t *mod, vec3_t mins, vec3_t maxs );
void R_AddMOHAATikiSurfaces( trRefEntity_t *ent, dlightShadowCasterContext_t *casterContext );
void RB_SurfaceMOHAATiki( void *data );
// ... and as the path tracer carries them (renderercommon/tr_mohaa_ray_geometry.h)
shader_t *R_MOHAASurfaceShader( const trRefEntity_t *ent, const mohaaSurface_t *surface, shader_t **second,
	shader_t **pass );
qboolean R_MOHAATraceable( const trRefEntity_t *ent, const model_t *mod );
qboolean R_MOHAAViewInside( const trRefEntity_t *ent, const model_t *mod, const vec3_t point );
const float *R_MOHAATracePose( const trRefEntity_t *ent, const model_t *mod );
int R_MOHAASkinTraceSurface( const trRefEntity_t *ent, const float *bones, const mohaaSurface_t *surface,
	vec4_t *xyz, vec4_t *normal, vec2_t *st, unsigned int *indexes, int maxVerts, int maxIndexes, int *numIndexes );
void RB_SurfaceAliceSprite( void );
int RE_GetAliceTikiHandle( qhandle_t handle );
void RE_GetShaderImageSize( qhandle_t handle, int *width, int *height );
void RE_AliceSwipeBegin( float thistime, float life, qhandle_t shader );
void RE_AliceSwipePoint( const vec3_t p1, const vec3_t p2, float time );
void R_AddAliceSwipeSurfaces( void );
void RB_SurfaceAliceSwipe( void *data );
float RE_GetAliceModelRadius( qhandle_t handle );
// Alice's view features (tr_main.c front end, tr_backend.c back end)
qboolean R_AliceCollectSkyPortalSurface( const shader_t *shader );
void R_AliceQueueDebugLines( void );
const void *RB_AliceDebugLines( const void *data );
qboolean RB_AliceSkipStage( const shaderStage_t *stage );
void RA_TikiBeginFrame( void );
// Alice's view filter, lens flares, dynamic-light types and lighting (tr_alice.c)
qboolean R_AliceEntityInView( const trRefEntity_t *ent );
qboolean R_AlicePolyInView( const srfPoly_t *poly );
qboolean R_MOHAAEntityInView( const trRefEntity_t *ent );
void R_AliceRegisterCvars( void );
void R_AliceInitLensFlares( void );
void R_AliceSetSunFlare( const vec3_t origin );
void R_AliceSetSunFlareInPortalSky( void );
void RB_AliceLensFlares( void );
void R_MOHAASetSunFlare( const vec3_t direction, const char *section );
void R_MOHAABeginSunKeys( void );
qboolean R_MOHAASunKey( const char *key, const char *value );
void R_MOHAAEndSunKeys( void );
qboolean R_MOHAAWorldSun( vec3_t light, vec3_t towardSun );
void R_MOHAARegisterLensFlareCvars( void );
void RE_AddAliceLightToScene( const vec3_t org, float intensity, float r, float g, float b, int type );
void RE_AddAlicePolyToScene( qhandle_t hShader, int numVerts, const polyVert_t *verts, int renderfx );
void R_SetupAliceEntityLighting( const trRefdef_t *refdef, trRefEntity_t *ent, const vec3_t lightOrigin,
	const float *localPoint, float reach );
void R_AddNullModelSurfaces( trRefEntity_t *e );
void R_AddBeamSurfaces( trRefEntity_t *e );
void R_AddRailSurfaces( trRefEntity_t *e, qboolean isUnderwater );
void R_AddLightningBoltSurfaces( trRefEntity_t *e );

void R_AddPolygonSurfaces( void );

void R_DecomposeSort( unsigned sort, int *entityNum, shader_t **shader, 
					 int *fogNum, int *dlightMap );

void R_AddDrawSurf( surfaceType_t *surface, shader_t *shader, int fogIndex, int dlightMap );
void R_AddDrawSurfFlags( surfaceType_t *surface, shader_t *shader, int fogIndex, int dlightMap, unsigned int flags );
#ifdef USE_PMLIGHT
void R_DecomposeLitSort( unsigned sort, int *entityNum, shader_t **shader, int *fogNum );
void R_AddLitSurf( surfaceType_t *surface, shader_t *shader, int fogIndex );
void R_AddLitSurfFlags( surfaceType_t *surface, shader_t *shader, int fogIndex, unsigned int flags );
qboolean R_DlightShadowFrontendCasterAllowed( const shader_t *shader,
	const surfaceType_t *surface );
qboolean R_AddDlightShadowEntityCasterSurface(
	dlightShadowCasterContext_t *context, surfaceType_t *surface,
	shader_t *shader );
qboolean R_DlightShadowEntityBoundsCulled(
	const dlightShadowCasterContext_t *context, const trRefEntity_t *ent,
	const vec3_t mins, const vec3_t maxs );
#endif

#define	CULL_IN		0		// completely unclipped
#define	CULL_CLIP	1		// clipped by one or more planes
#define	CULL_OUT	2		// completely outside the clipping planes

void R_LocalPointToWorld( const vec3_t local, vec3_t world );
int R_CullLocalBox( const vec3_t bounds[2] );
int R_CullPointAndRadius( const vec3_t origin, float radius );
int R_CullLocalPointAndRadius( const vec3_t origin, float radius );
int R_CullDlight( const dlight_t *dl );

void R_SetupProjection( viewParms_t *dest, float zProj, qboolean computeFrustum );
void R_RotateForEntity( const trRefEntity_t *ent, const viewParms_t *viewParms, orientationr_t *or );

/*
** GL wrapper/helper functions
*/
const float *GL_Ortho( const float left, const float right, const float bottom, const float top, const float znear, const float zfar );
void	GL_Bind( image_t *image );
void	GL_SelectTexture( int unit );
void	GL_TextureMode( const char *string );
void	GL_CheckErrors( void );
void	GL_State( unsigned stateVector );
void	GL_ClientState( int unit, unsigned stateVector );
#ifndef USE_VULKAN
void	GL_TexEnv( GLint env );
void	GL_Cull( cullType_t cullType );
#endif

#define GLS_SRCBLEND_ZERO						0x00000001
#define GLS_SRCBLEND_ONE						0x00000002
#define GLS_SRCBLEND_DST_COLOR					0x00000003
#define GLS_SRCBLEND_ONE_MINUS_DST_COLOR		0x00000004
#define GLS_SRCBLEND_SRC_ALPHA					0x00000005
#define GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA		0x00000006
#define GLS_SRCBLEND_DST_ALPHA					0x00000007
#define GLS_SRCBLEND_ONE_MINUS_DST_ALPHA		0x00000008
#define GLS_SRCBLEND_ALPHA_SATURATE				0x00000009
#define GLS_SRCBLEND_BITS						0x0000000f

#define GLS_DSTBLEND_ZERO						0x00000010
#define GLS_DSTBLEND_ONE						0x00000020
#define GLS_DSTBLEND_SRC_COLOR					0x00000030
#define GLS_DSTBLEND_ONE_MINUS_SRC_COLOR		0x00000040
#define GLS_DSTBLEND_SRC_ALPHA					0x00000050
#define GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA		0x00000060
#define GLS_DSTBLEND_DST_ALPHA					0x00000070
#define GLS_DSTBLEND_ONE_MINUS_DST_ALPHA		0x00000080
#define GLS_DSTBLEND_BITS						0x000000f0

#define GLS_BLEND_BITS							(GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS)

#define GLS_DEPTHMASK_TRUE						0x00000100

#define GLS_POLYMODE_LINE						0x00000200

#define GLS_DEPTHTEST_DISABLE					0x00000400
#define GLS_DEPTHFUNC_EQUAL						0x00000800

#define GLS_ATEST_GT_0							0x00001000
#define GLS_ATEST_LT_80							0x00002000
#define GLS_ATEST_GE_80							0x00003000
#define GLS_ATEST_BITS							0x00003000

// American McGee's Alice's `alphatest <func> <ref>` keeps its own reference
// (0..255, applied as ref / 256) and comparison (1 equal .. 6 lequal) where
// retail's GL_State does, bits 16-23 and 24-27 (alice.exe 0x00485dd7). The
// pipeline turns them into its fragment shader's discard (vk.c).
#define GLS_ALICE_ATEST_REF_SHIFT				16
#define GLS_ALICE_ATEST_REF_BITS				0x00ff0000
#define GLS_ALICE_ATEST_FUNC_SHIFT				24
#define GLS_ALICE_ATEST_FUNC_BITS				0x0f000000
#define GLS_ALICE_ATEST_BITS					( GLS_ALICE_ATEST_REF_BITS | GLS_ALICE_ATEST_FUNC_BITS )

#define GLS_DEFAULT								GLS_DEPTHMASK_TRUE

// vertex array states

#define CLS_NONE								0x00000000
#define CLS_COLOR_ARRAY							0x00000001
#define CLS_TEXCOORD_ARRAY						0x00000002
#define CLS_NORMAL_ARRAY						0x00000004

void		RE_StretchRaw( int x, int y, int w, int h, int cols, int rows, const byte *data, int client, qboolean dirty );
void		RE_UploadCinematic( int w, int h, int cols, int rows, const byte *data, int client, qboolean dirty );
void		RE_DrawWebUISurface( int x, int y, int w, int h, int cols, int rows, const byte *data, qboolean dirty );

void		RE_BeginFrame( stereoFrame_t stereoFrame );
void		RE_BeginRegistration( glconfig_t *glconfig );
void		RE_LoadWorldMap( const char *mapname );
void		R_FreeWorldStreamBuffers( void );
void		RE_SetWorldVisData( const byte *vis );
qhandle_t	RE_RegisterModel( const char *name );
qhandle_t	RE_RegisterSkin( const char *name );
qboolean RE_GetSkinModel( qhandle_t skin, const char *type, char *name );
qhandle_t RE_GetShaderFromModel( qhandle_t model, int surface, int withLightmap );

qboolean	RE_GetJKADistanceCull( float *distance );
void	RE_SetJKARangedFog( float range );
// Raven light styles: the client game's colours, applied before each world view.
void	RE_SetRavenLightStyle( int style, const byte color[4] );
void	R_RavenUpdateLightStyles( void );
qboolean	RE_GetEntityToken( char *buffer, int size );

model_t		*R_AllocModel( void );

void		R_Init( void );

void		R_SetColorMappings( void );
void		R_GammaCorrect( byte *buffer, int bufSize );
void		R_ColorShiftLightingBytes( const byte in[4], byte out[4], qboolean hasAlpha );

void	R_ImageList_f( void );
void	R_ResampleStats_f( void );
void	R_ResampleStatsLogRegistration( void );
void	R_DrawSortStats_f( void );
void	R_DrawSortResetStats( void );
void	R_SkinList_f( void );

void	R_InitFogTable( void );
float	R_FogFactor( float s, float t );
void	R_InitImages( void );
void	R_DeleteTextures( void );
int		R_SumOfUsedImages( void );
void	R_InitSkins( void );
skin_t	*R_GetSkinByHandle( qhandle_t hSkin );

int R_ComputeLOD( trRefEntity_t *ent );

const void *RB_TakeVideoFrameCmd( const void *data );

float R_ClampDenorm( float v );
qboolean R_ImageAverageColor( const char *name, vec3_t color );
qboolean R_ImageSums( const char *name, const float scale[3], float ( *weight )( float r, float g, float b ),
	float rgba[4], float weighted[3] );
byte	*R_LoadImagePixels( const char *name, int *width, int *height );

//
// tr_shader.c
//
shader_t	*R_FindShader( const char *name, int lightmapIndex, qboolean mipRawImage );
shader_t *R_FindModelShader( const char *name, qboolean mipRawImage );
shader_t *R_FindAliceSurfaceShader( const char *name, qboolean mipmaps, qboolean picmip );
shader_t	*R_GetShaderByHandle( qhandle_t hShader );
shader_t	*R_GetShaderByState( int index, long *cycleTime );
shader_t	*R_FindShaderByName( const char *name );
qboolean	R_LiquidShaderSupported( const shader_t *shader );
void		R_InitShaders( void );
void		R_ShaderList_f( void );
void		RE_RemapShader(const char *oldShader, const char *newShader, const char *timeOffset);


//
// tr_surface.c
//
#ifdef USE_VBO_GRID
void		RB_SurfaceGridEstimate( srfGridMesh_t *cv, int *numVertexes, int *numIndexes ); 
#endif

/*
====================================================================

TESSELATOR/SHADER DECLARATIONS

====================================================================
*/

typedef struct stageVars
{
	color4ub_t	colors[NUM_TEXTURE_BUNDLES][SHADER_MAX_VERTEXES]; // we need at least 2xSHADER_MAX_VERTEXES for shadows and normals
	vec2_t		texcoords[NUM_TEXTURE_BUNDLES][SHADER_MAX_VERTEXES];
	vec2_t		*texcoordPtr[NUM_TEXTURE_BUNDLES];
} stageVars_t;

typedef struct shaderCommands_s 
{
#pragma pack(push,16)
	glIndex_t	indexes[SHADER_MAX_INDEXES] QALIGN(16);
	vec4_t		xyz[SHADER_MAX_VERTEXES*2] QALIGN(16); // 2x needed for shadows
	vec4_t		normal[SHADER_MAX_VERTEXES] QALIGN(16);
	vec2_t		texCoords[2][SHADER_MAX_VERTEXES] QALIGN(16);
	vec2_t		texCoords00[SHADER_MAX_VERTEXES] QALIGN(16);
	color4ub_t	vertexColors[SHADER_MAX_VERTEXES] QALIGN(16);
#ifdef USE_LEGACY_DLIGHTS
	int			vertexDlightBits[SHADER_MAX_VERTEXES] QALIGN(16);
#endif
	stageVars_t	svars QALIGN(16);

	color4ub_t	constantColor255[SHADER_MAX_VERTEXES] QALIGN(16);
#pragma pack(pop)

#ifdef USE_VBO
	surfaceType_t	surfType;
	int			vboIndex;
	int			vboStage;
	qboolean	allowVBO;
#endif

	shader_t	*shader;
	int			liquidContentFlags;	// original and remapped shader contents
	float		liquidSort;			// original shader sort used for safe snapshot ordering
	double		shaderTime;	// -EC- set to double for frameloss fix
	int			fogNum;
#ifdef USE_LEGACY_DLIGHTS
	int			dlightBits;	// or together of all vertexDlightBits
#endif
	int			numIndexes;
	int			numVertexes;

#ifdef USE_PMLIGHT
	const dlight_t* light;
	qboolean	dlightPass;
	qboolean	dlightUpdateParams;
	qboolean	csmCasterPass;
	qboolean	csmShadowPass;
	int			csmCascade;
	int			csmReceiverKind;		// CSM_RECEIVER_*
	const textureBundle_t *csmReceiverLightmap;
	cullType_t	shadowCasterCullType;
#endif

#ifdef USE_VULKAN
	Vk_Depth_Range depthRange;
	qboolean	rtFogOnly;	// the path tracer drew this batch; draw only its fog
	qboolean	rtDepthOnly;	// primary RT coverage; retain alpha-tested depth
#endif

	// info extracted from current shader
#ifdef USE_TESS_NEEDS_NORMAL
	int			needsNormal;
#endif
#ifdef USE_TESS_NEEDS_ST2
	int			needsST2;
#endif

	int			numPasses;
	qboolean	ihvSkyActive;
	byte		ihvSkyColors[MAX_SHADER_STAGES];
	qboolean	jkaDisintegrateValid;
	color4ub_t	jkaDisintegrateColors[SHADER_MAX_VERTEXES];
	shaderStage_t **xstages;

} shaderCommands_t;

extern	shaderCommands_t	tess;

void RB_BeginSurface( shader_t *shader, int fogNum );
void RB_EndSurface( void );
void RB_CheckOverflow( int verts, int indexes );
#define RB_CHECKOVERFLOW(v,i) RB_CheckOverflow(v,i)

void RB_StageIteratorGeneric( void );
void RB_StageIteratorSky( void );
qboolean RB_Q3IHVSkyColors( const shaderStage_t *stage, byte *colors );

void RB_AddQuadStamp( const vec3_t origin, const vec3_t left, const vec3_t up, color4ub_t color );
void RB_AddQuadStampExt( const vec3_t origin, const vec3_t left, const vec3_t up, color4ub_t color, float s1, float t1, float s2, float t2 );
void RB_AddQuadStamp2( float x, float y, float w, float h, float s1, float t1, float s2, float t2, color4ub_t color );

void RB_ShowImages( void );


/*
============================================================

WORLD MAP

============================================================
*/

void R_AddBrushModelSurfaces( trRefEntity_t *e, dlightShadowCasterContext_t *casterContext );
void R_AddWorldSurfaces( void );
#ifdef USE_PMLIGHT
void R_AddPlannedDlightShadowCasters( void );
#endif
qboolean R_inPVS( const vec3_t p1, const vec3_t p2 );
qboolean R_PointLeafClusterArea( const vec3_t point, int *cluster, int *area );
qboolean R_LeafClusterInCurrentPVS( const vec3_t vieworg, int cluster, int area );
qboolean R_PointInCurrentPVS( const vec3_t vieworg, const vec3_t point );


/*
============================================================

FLARES

============================================================
*/

void R_ClearFlares( void );

void RB_AddFlare( void *surface, int fogNum, vec3_t point, vec3_t color, vec3_t normal );
void RB_AddDlightFlares( void );
void RB_RenderFlares( void );

/*
============================================================

LIGHTS

============================================================
*/
void R_DlightBmodel( bmodel_t *bmodel );
void R_SetupEntityLighting( const trRefdef_t *refdef, trRefEntity_t *ent );
void R_TransformDlights( int count, dlight_t *dl, orientationr_t *or );
int R_LightForPoint( vec3_t point, vec3_t ambientLight, vec3_t directedLight, vec3_t lightDir );

#ifdef USE_PMLIGHT
void VK_LightingPass( void );
void VK_CSMShadowPass( void );
qboolean R_LightCullBounds( const dlight_t* dl, const vec3_t mins, const vec3_t maxs );
qboolean R_DlightShadowAtlasLayout( int maxLights, int requestedFaceSize, int maxTextureSize, dlightShadowAtlasLayout_t *layout );
qboolean R_SpotShadowAtlasLayout( int maxLights, int requestedTileSize, int maxTextureSize, spotShadowAtlasLayout_t *layout );
qboolean R_CSMShadowAtlasLayout( int cascadeCount, int requestedCascadeSize, int maxTextureSize, csmShadowAtlasLayout_t *layout );
#endif // USE_PMLIGHT

void R_DrawElements( int numIndexes, const glIndex_t *indexes );
void VK_SetRTCWFogParams( vkUniform_t *data, const shaderStage_t *stage );
void R_ComputeColors( const int bundle, color4ub_t *dest, const shaderStage_t *pStage );
void R_ComputeTexCoords( const int b, const textureBundle_t *bundle );

/*
============================================================

SHADOWS

============================================================
*/

void RB_ShadowTessEnd( void );
void RB_ShadowFinish( void );
void RB_EnemyRimTessEnd( void );
void RB_EnemyOutlineTessEnd( void );
void RB_CelOutlineTessEnd( void );
void RB_ProjectionShadowDeform( void );
int R_CelBandCount( void );
qboolean R_CelShadingActive( const trRefEntity_t *ent );
qboolean R_CelShadingWorldActive( void );
qboolean R_CelOutlineActive( const trRefEntity_t *ent, const shader_t *shader );
qboolean R_BloomProtectHighlightsActive( void );
void R_CelQuantizeModelLighting( const trRefEntity_t *ent, byte color[4] );

/*
============================================================

SKIES

============================================================
*/

void R_InitSkyTexCoords( float cloudLayerHeight );
void R_DrawSkyBox( const shaderCommands_t *shader );
void RB_DrawSun( float scale, shader_t *shader );

/*
============================================================

CURVE TESSELATION

============================================================
*/

#define PATCH_STITCHING

srfGridMesh_t *R_SubdividePatchToGrid( int width, int height,
								drawVert_t points[MAX_PATCH_SIZE*MAX_PATCH_SIZE] );
srfGridMesh_t *R_GridInsertColumn( srfGridMesh_t *grid, int column, int row, vec3_t point, float loderror );
srfGridMesh_t *R_GridInsertRow( srfGridMesh_t *grid, int row, int column, vec3_t point, float loderror );
void R_FreeSurfaceGridMesh( srfGridMesh_t *grid );

/*
============================================================

MARKERS, POLYGON PROJECTION ON WORLD POLYGONS

============================================================
*/

void RE_AddRTCWCoronaToScene( const fnRTCWCorona_t *corona );
int R_MarkRTCWFragments( int rotation, const vec3_t *corners, const vec3_t projection,
	int maxPoints, fnRTCWMarkPoint_t *points, int maxFragments, markFragment_t *fragments );
int R_MarkMOHAAFragments( int model, const vec3_t angles, const vec3_t origin, int numPoints, const vec3_t *points,
	const vec3_t projection, int maxPoints, vec3_t pointBuffer, int maxFragments, markFragment_t *fragments,
	int *patches, float radiusSquared );
int R_MarkFragments( int numPoints, const vec3_t *points, const vec3_t projection,
				   int maxPoints, vec3_t pointBuffer, int maxFragments, markFragment_t *fragmentBuffer );


/*
============================================================

SCENE GENERATION

============================================================
*/

void R_InitNextFrame( void );

void RE_ClearScene( void );
void RE_AddRefEntityToScene( const refEntity_t *ent, qboolean intShaderTime );
void RE_AddPolyToScene( qhandle_t hShader , int numVerts, const polyVert_t *verts, int num );
qboolean RE_AddIHVParticlesToScene( int count, const fnQ3IHVParticle_t *particles );
qhandle_t RE_RegisterIHVOverlayShader( qhandle_t hShader );
qboolean RE_AddIHVEntitiesToScene( int count, const fnQ3IHVEntity_t *entities );
void RE_AddRTCWLightToScene( const vec3_t origin, float intensity, float r, float g, float b, int flags );
void RE_ProjectWolfETDecal( qhandle_t hShader, int numPoints, const vec3_t *points,
	const vec4_t projection, const vec4_t color, int lifeTime, int fadeTime );
void RE_ClearWolfETDecals( void );
void R_ResetWolfETDecalSurfaces( void );
void RE_AddWolfETLightToScene( const vec3_t origin, float radius, float intensity,
	float r, float g, float b, qhandle_t hShader, int flags );
void RE_AddWolfET2DPolys( const polyVert_t *verts, int numVerts, qhandle_t hShader );
qboolean RE_LoadWolfETDynamicShader( const char *name, const char *text );
int RE_GetWolfETTextureId( const char *name );
void RE_SaveWolfETViewParms( void );
void RE_RestoreWolfETViewParms( void );
void RE_SetRTCWFog( int command, int first, int second, float r, float g, float b, float density );
void RE_SetWolfETGlobalFog( qboolean restore, int duration, float red, float green, float blue, float depthForOpaque );
shader_t *R_FindRTCWLightShader( const char *name );
void RE_AddLightToScene( const vec3_t org, float intensity, float r, float g, float b );
void RE_AddAdditiveLightToScene( const vec3_t org, float intensity, float r, float g, float b );
void RE_AddLinearLightToScene( const vec3_t start, const vec3_t end, float intensity, float r, float g, float b );
void AdvertisementBridge_UpdateLoadingViewParameters( void );
void RE_AddLiquidInteractionToScene( const liquidInteraction_t *interaction );
void RE_SetUnderwaterView( const underwaterView_t *view );
#ifdef USE_PMLIGHT
void R_DlightTest_f( void );
#endif
void R_StaticMapLightsReload_f( void );

void RE_RenderScene( const refdef_t *fd );

/*
=============================================================

UNCOMPRESSING BONES

=============================================================
*/

#define MC_BITS_X (16)
#define MC_BITS_Y (16)
#define MC_BITS_Z (16)
#define MC_BITS_VECT (16)

#define MC_SCALE_X (1.0f/64)
#define MC_SCALE_Y (1.0f/64)
#define MC_SCALE_Z (1.0f/64)

void MC_UnCompress(float mat[3][4],const unsigned char * comp);

/*
=============================================================

ANIMATED MODELS

=============================================================
*/

void R_MDRAddAnimSurfaces( trRefEntity_t *ent, dlightShadowCasterContext_t *casterContext );
void RB_MDRSurfaceAnim( mdrSurface_t *surface );
qboolean R_LoadIQM (model_t *mod, void *buffer, int filesize, const char *name );
void R_AddIQMSurfaces( trRefEntity_t *ent, dlightShadowCasterContext_t *casterContext );
void RB_IQMSurfaceAnim( const surfaceType_t *surface );
int R_IQMLerpTag( orientation_t *tag, iqmData_t *data,
                  int startFrame, int endFrame,
                  float frac, const char *tagName );

/*
=============================================================
=============================================================
*/
void	R_TransformModelToClip( const vec3_t src, const float *modelMatrix, const float *projectionMatrix,
							vec4_t eye, vec4_t dst );
void	R_TransformClipToWindow( const vec4_t clip, const viewParms_t *view, vec4_t normalized, vec4_t window );

void	RB_DeformTessGeometry( void );

void	RB_CalcEnvironmentTexCoords( float *dstTexCoords );
void	RB_CalcEnvironmentTexCoordsFP( float *dstTexCoords, int screenMap );
void	RB_CalcFogTexCoords( float *dstTexCoords );
qboolean RB_Q3IHVFog( int fogNum );
void RB_CalcFogFactors( float *factors );
void RB_Q3IHVFogColors( byte *colors, float *texCoords );
const fogProgramParms_t *RB_CalcFogProgramParms( void );
void	RB_CalcScrollTexCoords( const float scroll[2], float *srcTexCoords, float *dstTexCoords );
void	RB_CalcRotateTexCoords( float rotSpeed, float *srcTexCoords, float *dstTexCoords );
void	RB_CalcScaleTexCoords( const float scale[2], float *srcTexCoords, float *dstTexCoords );
void	RB_CalcTurbulentTexCoords( const waveForm_t *wf, float *srcTexCoords, float *dstTexCoords );
void	RB_CalcTransformTexCoords( const texModInfo_t *tmi, float *srcTexCoords, float *dstTexCoords );
void	RB_CalcModulateColorsByFog( unsigned char *dstColors );
void	RB_CalcModulateAlphasByFog( unsigned char *dstColors );
void	RB_CalcModulateRGBAsByFog( unsigned char *dstColors );
void	RB_CalcWaveAlpha( const waveForm_t *wf, unsigned char *dstColors );
void	RB_CalcWaveColor( const waveForm_t *wf, unsigned char *dstColors );
void	RB_CalcAlphaFromEntity( unsigned char *dstColors );
void	RB_CalcAlphaFromOneMinusEntity( unsigned char *dstColors );
void	RB_CalcStretchTexCoords( const waveForm_t *wf, float *srcTexCoords, float *dstTexCoords );
void	RB_CalcColorFromEntity( unsigned char *dstColors );
void	RB_CalcColorFromOneMinusEntity( unsigned char *dstColors );
void	RB_CalcSpecularAlpha( unsigned char *alphas );
void	RB_CalcDiffuseColor( unsigned char *colors );
// American McGee's Alice's colour, alpha and texture-coordinate sources
void	RB_AliceCalcGlobalColor( unsigned char *dstColors );
void	RB_AliceCalcGlobalAlpha( unsigned char *dstColors );
void	RB_AliceCalcColorWave( const waveForm_t *wf, const color4ub_t constant, unsigned char *dstColors );
void	RB_AliceCalcDotAlpha( const shaderStage_t *stage, unsigned char *dstColors );
void	RB_AliceCalcSkyAlpha( qboolean oneMinus, unsigned char *dstColors );
void	RB_AliceCalcSpecularAlpha( const shaderStage_t *stage, unsigned char *dstColors );
void	RB_AliceCalcTexMod( const texModInfo_t *tmi, float *src, float *dst );

/*
=============================================================

RENDERER BACK END FUNCTIONS

=============================================================
*/

void RB_ExecuteRenderCommands( const void *data );
void RB_ExecuteRuntimeMDRCommands( const void *data );

/*
=============================================================

RENDERER BACK END COMMAND QUEUE

=============================================================
*/

#define	MAX_RENDER_COMMANDS	0x80000

typedef struct {
	byte	cmds[MAX_RENDER_COMMANDS];
	int		used;
} renderCommandList_t;

typedef struct {
	int		commandId;
	float	color[4];
} setColorCommand_t;

typedef struct {
	int		commandId;
	int		buffer;
} drawBufferCommand_t;

typedef struct {
	int		commandId;
	image_t	*image;
	int		width;
	int		height;
	void	*data;
} subImageCommand_t;

typedef struct {
	int		commandId;
} swapBuffersCommand_t;

typedef struct {
	int		commandId;
} finishBloomCommand_t;

typedef struct {
	int		commandId;
	float	strength;
} menuBlurCommand_t;

typedef struct {
	int		commandId;
	shader_t	*shader;
	float	x, y;
	float	w, h;
	float	s1, t1;
	float	s2, t2;
} stretchPicCommand_t;

typedef struct {
	stretchPicCommand_t base;
	refDrawQuad_t quad;
} drawQuadCommand_t;

// ET's screen-space triangle fan. The vertices live in the frame's polygon
// pool, so the command only points at them.
typedef struct {
	int			commandId;
	shader_t	*shader;
	int			numVerts;
	int			commandBytes;
} wolfet2DPolyCommand_t;

typedef struct drawSurfsCommand_s {
	int		commandId;
	trRefdef_t	refdef;
	viewParms_t	viewParms;
	csmPlan_t	csm;
	shadowManager_t	shadowManager;
	drawSurf_t *drawSurfs;
	int		numDrawSurfs;
} drawSurfsCommand_t;

typedef struct {
	int		commandId;
	int		x, y;
	int		width, height;
	int		format;
	qboolean	silent;
	int		cubemapFace;
	char	fileName[MAX_OSPATH];
} screenshotCommand_t;

typedef struct
{
	int commandId;

	GLboolean rgba[4];
} colorMaskCommand_t;

typedef struct
{
	int commandId;
} clearDepthCommand_t;

typedef struct
{
	int commandId;
} clearColorCommand_t;

typedef enum {
	RC_END_OF_LIST,
	RC_SET_COLOR,
	RC_STRETCH_PIC,
	RC_STVEF_SCISSOR,
	RC_DRAW_SURFS,
	RC_SCREENSHOT,
	RC_DRAW_BUFFER,
	RC_SWAP_BUFFERS,
	RC_FINISHBLOOM,
	RC_MENU_BLUR,
	RC_COLORMASK,
	RC_CLEARDEPTH,
	RC_CLEARCOLOR,
	RC_DRAW_QUAD,
	RC_WOLFET_2D_POLYS,
	RC_ALICE_DEBUG_LINES
} renderCommand_t;

// Alice's debug lines for the view just queued, copied out of the game
// module's array; numLines 48-byte records follow the command. A record is
// code/compat/alice_render_abi.h's fntech3_alice_debugline_t, the layout
// retail's R_DebugLine writes (alice.exe 0x004766f0) and R_DrawDebugLines
// reads (0x004767a0).
#define ALICE_MAX_DEBUG_LINES	4096
typedef struct {
	float			start[3];		// 0x00
	float			end[3];			// 0x0c
	float			color[3];		// 0x18
	float			alpha;			// 0x24
	float			width;			// 0x28
	unsigned short	factor;			// 0x2c
	unsigned short	pattern;		// 0x2e
} aliceDebugLine_t;
typedef char aliceDebugLineIs48Bytes[ sizeof( aliceDebugLine_t ) == 48 ? 1 : -1 ];
typedef struct {
	int		commandId;
	int		numLines;
	int		commandBytes;
} aliceDebugLinesCommand_t;


// these are sort of arbitrary limits.
// the limits apply to the sum of all scenes in a frame --
// the main view, all the 3D icons, etc
#define	MAX_POLYS		8192
#define	MAX_POLYVERTS	32768

// all of the information needed by the back end must be
// contained in a backEndData_t
typedef struct {
	drawSurf_t	drawSurfs[MAX_DRAWSURFS];
#ifdef USE_PMLIGHT
	litSurf_t	litSurfs[MAX_LITSURFS];
	dlight_t	dlights[MAX_REAL_DLIGHTS];
#else
	dlight_t	dlights[MAX_DLIGHTS];
#endif

	trRefEntity_t	entities[MAX_REFENTITIES];
	srfPoly_t	*polys;//[MAX_POLYS];
	polyVert_t	*polyVerts;//[MAX_POLYVERTS];
	renderCommandList_t	commands;
} backEndData_t;

extern	int		max_polys;
extern	int		max_polyverts;

extern	backEndData_t	*backEndData;
extern	qboolean rb_allowScreenshotWatermark;

void RB_ExecuteRenderCommands( const void *data );
qboolean RB_TakeScreenshotPNG( int x, int y, int width, int height, const char *fileName );
qboolean RB_TakeScreenshot( int x, int y, int width, int height, const char *fileName );
qboolean RB_TakeScreenshotJPEG( int x, int y, int width, int height, const char *fileName );
qboolean RB_TakeScreenshotBMP( int x, int y, int width, int height, const char *fileName, int clipboard );
void RB_TakeLevelShot( void );
void RB_TakeSTVEFThumbnail( void );
void RB_SaveCubemapScreenshot( byte *rgb, int width, int height, int format,
	const char *fileName, const vec3_t vieworg, vec3_t viewaxis[3] );

void R_AddDrawSurfCmd( drawSurf_t *drawSurfs, int numDrawSurfs );
void R_AddAliceDebugLinesCmd( const void *lines, int numLines );
qboolean R_AddScreenshotCmd( int x, int y, int width, int height, int format,
	const char *fileName, qboolean silent, int cubemapFace );

void RE_SetColor( const float *rgba );
void RE_DrawQuad( const refDrawQuad_t *quad );
void RE_SetSTVEFScissor( float x, float y, float w, float h );
void RE_DrawSTVEFRaw( int x, int y, int w, int h, int cols, int rows, const byte *data, float lightValue );
shader_t *R_CreateSTVEFRawShader( const char *name, image_t *image );
void RE_StretchPic ( float x, float y, float w, float h, 
					  float s1, float t1, float s2, float t2, qhandle_t hShader );
void RE_BeginFrame( stereoFrame_t stereoFrame );
void RE_EndFrame( int *frontEndMsec, int *backEndMsec );
void RE_TakeVideoFrame( int width, int height,
		byte *captureBuffer, byte *encodeBuffer, qboolean motionJpeg );

void RE_FinishBloom( void );
void RE_DrawMenuBlur( float strength );
void RE_ThrottleBackend( void );
qboolean RE_CanMinimize( void );
const glconfig_t *RE_GetConfig( void );
void RE_VertexLighting( qboolean allowed );

#ifndef USE_VULKAN
#define GLE( ret, name, ... ) extern ret ( APIENTRY * q##name )( __VA_ARGS__ );
	QGL_Core_PROCS
	QGL_Ext_PROCS
#undef GLE
#endif

#ifdef USE_VBO
// VBO functions
extern void R_BuildWorldVBO( msurface_t *surf, int surfCount );

extern void VBO_PushData( int itemIndex, shaderCommands_t *input );
extern void VBO_UnBind( void );

extern void VBO_Cleanup( void );
extern void VBO_QueueItem( int itemIndex );
extern void VBO_ClearQueue( void );
extern void VBO_Flush( void );
#endif

int R_GetLightmapCoords( const int lightmapIndex, float *x, float *y );


static ID_INLINE qboolean R_UsesRTCWLighting( void ) {
	return ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) ? qtrue : qfalse;
}

// RTCW's and Enemy Territory's modules own 32 lights a frame, and keep their
// forced lights at r_dynamiclight 0 (tr_rtcw_engine_lights.h)
static ID_INLINE qboolean R_ReservesModuleLights( void ) {
	return ( R_UsesRTCWLighting() || ri.gameId == COM_GAME_WOLFET ) ? qtrue : qfalse;
}

static ID_INLINE int R_GetDlightMode( void ) {
#ifdef USE_PMLIGHT
#ifdef USE_LEGACY_DLIGHTS
	/* Classic lights are composited before IHV's per-vertex fog overlay. */
	if ( ( ri.gameId == COM_GAME_QUAKE3 || ri.gameId == COM_GAME_QUAKE3_IHV ) && tr.world && tr.world->q3IHVFog ) return 0;
#endif
	return r_dlightMode ? r_dlightMode->integer : 0;
#else
	return 0;
#endif
}

#endif //TR_LOCAL_H
