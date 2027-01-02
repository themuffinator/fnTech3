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
#include "tr_local.h"
#include "../renderercommon/tr_rtcw_shader_text.h"
#include "../renderercommon/tr_q3_ihv_shader_text.h"
#include "../renderercommon/tr_q3test_shader_text.h"
#include "../renderercommon/tr_rtcw_shader_material.h"
#include "../renderercommon/tr_rtcw_normal_fade_parser.h"
#include <float.h>

// tr_shader.c -- this file deals with the parsing and definition of shaders

static char *s_shaderText;

static const char *s_extensionOffset;
static int s_extendedShader;

// the shader is parsed into these global variables, then copied into
// dynamically allocated memory if it is valid.
static	shaderStage_t	stages[MAX_SHADER_STAGES];
static	shader_t		shader;
static	texModInfo_t	texMods[MAX_SHADER_STAGES][TR_MAX_TEXMODS+1]; // reserve one additional texmod for lightmap atlas correction

#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
#include "rt/rt_stage_source.h"

// The shader being finished's stages before multitexture folding; copied into
// the permanent shader for the path tracer's material programs.
static	rtStageSource_t	rtStageSnapshot[MAX_SHADER_STAGES];
static	int				rtStageSnapshotCount;
// each snapshot entry's stage's material words (shaderStage_t.rtMaterialWords)
static	int				rtStageSnapshotWords[MAX_SHADER_STAGES];
// qer_editorimage and q3map_lightImage of the shader being parsed
static	char			rtEditorImage[MAX_QPATH];
static	char			rtLightImage[MAX_QPATH];

#define RT_COMPANION_MISS_SLOTS 4096
static char rtCompanionMissCache[RT_COMPANION_MISS_SLOTS][MAX_QPATH];

static void R_RtClearCompanionMissCache( void )
{
	Com_Memset( rtCompanionMissCache, 0, sizeof( rtCompanionMissCache ) );
}

static unsigned int R_RtCompanionMissSlot( const char *name )
{
	unsigned int h = 2166136261u;
	while ( *name ) {
		unsigned char c = (unsigned char)*name++;
		if ( c >= 'A' && c <= 'Z' ) {
			c = (unsigned char)( c - 'A' + 'a' );
		} else if ( c == '\\' ) {
			c = '/';
		}
		h = ( h ^ c ) * 16777619u;
	}
	return h & ( RT_COMPANION_MISS_SLOTS - 1 );
}

static qboolean R_RtCompanionIsKnownMissing( const char *name )
{
	unsigned int slot = R_RtCompanionMissSlot( name );
	int probe;
	for ( probe = 0; probe < 8; probe++ ) {
		const char *entry = rtCompanionMissCache[( slot + (unsigned int)probe ) & ( RT_COMPANION_MISS_SLOTS - 1 )];
		if ( !entry[0] ) {
			return qfalse;
		}
		if ( !Q_stricmp( entry, name ) ) {
			return qtrue;
		}
	}
	return qfalse;
}

static void R_RtCompanionRememberMissing( const char *name )
{
	unsigned int slot = R_RtCompanionMissSlot( name );
	int probe;
	for ( probe = 0; probe < 8; probe++ ) {
		char *entry = rtCompanionMissCache[( slot + (unsigned int)probe ) & ( RT_COMPANION_MISS_SLOTS - 1 )];
		if ( !entry[0] || !Q_stricmp( entry, name ) ) {
			Q_strncpyz( entry, name, MAX_QPATH );
			return;
		}
	}
	Q_strncpyz( rtCompanionMissCache[slot], name, MAX_QPATH );
}

/*
q3map colours a surface light with q3map_lightRGB, else the normalised
average colour of q3map_lightImage, qer_editorimage or the image named like
the shader, in that order (q3map/shaders.c LoadShaderImage and light.c).
*/
static void R_RtResolveEmitColor( void )
{
	vec3_t color;
	float maxColor;

	shader.rtEmitColorValid = qfalse;
	VectorSet( shader.rtEmitColor, 1.0f, 1.0f, 1.0f );
	if ( !vk_rt_tracing() ) {
		return;
	}
	// q3map2 lights a sky light in the colour a surface light would have
	if ( ( !shader.surfaceLightValid || shader.surfaceLight <= 0.0f ) && !( shader.rtSkyLightValue > 0.0f ) ) {
		return;
	}

	if ( shader.surfaceLightColorValid ) {
		VectorCopy( shader.surfaceLightColor, color );
	} else if ( shader.surfaceLightImageColorValid ) {
		VectorCopy( shader.surfaceLightImageColor, color );
	} else if ( !( rtEditorImage[0] && R_ImageAverageColor( rtEditorImage, color ) ) &&
		!R_ImageAverageColor( shader.name, color ) ) {
		// q3map lights a surface whose image it cannot find in white
		VectorSet( color, 1.0f, 1.0f, 1.0f );
	}

	maxColor = MAX( color[0], MAX( color[1], color[2] ) );
	if ( !( maxColor > 0.0f ) ) {
		return;
	}
	VectorScale( color, 1.0f / maxColor, shader.rtEmitColor );
	shader.rtEmitColorValid = qtrue;
}

static void R_RtSnapshotStages( int numStages )
{
	int i, n;

	rtStageSnapshotCount = 0;
	if ( !vk_rt_tracing() ) {
		return;
	}
	for ( i = 0; i < numStages && i < MAX_SHADER_STAGES; i++ ) {
		const shaderStage_t *pStage = &stages[i];
		const textureBundle_t *bundle = &pStage->bundle[0];
		rtStageSource_t *source;

		if ( !pStage->active || !bundle->image[0] ) {
			continue;
		}

		rtStageSnapshotWords[ rtStageSnapshotCount ] = pStage->rtMaterialWords;
		source = &rtStageSnapshot[ rtStageSnapshotCount++ ];
		Com_Memset( source, 0, sizeof( *source ) );
		source->numImages = MAX( 1, MIN( bundle->numImageAnimations, RT_STAGE_MAX_ANIMATIONS ) );
		for ( n = 0; n < source->numImages; n++ ) {
			source->images[n] = bundle->image[n] ? bundle->image[n] : bundle->image[0];
		}
		source->animSpeed = (float)bundle->imageAnimationSpeed;
		source->animPhase = bundle->mohaaAnimPhase;
		source->animHoldLast = ( bundle->aliceAnimMapOnce || bundle->jkaOneShotAnimMap ) ? qtrue : qfalse;
		source->animFrameFromEntity = bundle->aliceFrameFromEntity ? qtrue : qfalse;
		source->stateBits = pStage->stateBits;
		source->tcGen = bundle->tcGen;
		VectorCopy( bundle->tcGenVectors[0], source->tcGenVectors[0] );
		VectorCopy( bundle->tcGenVectors[1], source->tcGenVectors[1] );
		source->numTexMods = MIN( bundle->numTexMods, RT_STAGE_MAX_TEXMODS );
		if ( source->numTexMods > 0 && bundle->texMods ) {
			Com_Memcpy( source->texMods, bundle->texMods, source->numTexMods * sizeof( texModInfo_t ) );
		}
		source->rgbGen = bundle->rgbGen;
		source->rgbWave = bundle->rgbWave;
		source->alphaGen = bundle->alphaGen;
		source->alphaWave = bundle->alphaWave;
		source->constantColor = bundle->constantColor;
		source->lightmap = bundle->lightmap;
		source->vertexLightmap = bundle->vertexLightmap;
		source->isDetail = pStage->isDetail;
		source->isVideoMap = bundle->isVideoMap;
		source->isScreenMap = bundle->isScreenMap;
	}
}
#endif

#include "../renderercommon/tr_wolfet_shader.h"
#include "../renderercommon/tr_q3_ihv_stageless.h"
#include "../renderercommon/tr_jka_shader.h"
#include "../renderercommon/tr_jedi_sprite_shader.h"
#include "../renderercommon/tr_material_words.h"

// The material words (tr_material_words.h) of the stages of the shader being
// parsed; a stage names its entry in shaderStage_t.rtMaterialWords.
static	rMaterialWords_t	rtStageWords[MAX_SHADER_STAGES];
static	int					rtStageWordCount;
typedef char rtPbrMapTypesAgree[ ( RT_MATERIAL_MAP_SPECGLOSS == R_PBR_MAP_SPECGLOSS &&
	RT_MATERIAL_MAP_RMO == R_PBR_MAP_RMO && RT_MATERIAL_MAP_ORM == R_PBR_MAP_ORM &&
	RT_MATERIAL_MAP_RMOS == R_PBR_MAP_RMOS && RT_MATERIAL_MAP_MOXR == R_PBR_MAP_MOXR &&
	RT_MATERIAL_MAP_MOSR == R_PBR_MAP_MOSR && RT_MATERIAL_MAP_ORMS == R_PBR_MAP_ORMS ) ? 1 : -1 ];

// Keeps a stage's words once it reads any, in the entry it holds
static void R_RtKeepMaterialWords( shaderStage_t *stage, const rMaterialWords_t *words )
{
	if ( stage->rtMaterialWords <= 0 ) {
		if ( rtStageWordCount >= MAX_SHADER_STAGES ) {
			return;
		}
		stage->rtMaterialWords = ++rtStageWordCount;
	}
	rtStageWords[ stage->rtMaterialWords - 1 ] = *words;
}

static image_t *R_FindShaderImage( const char *name, imgFlags_t flags ) {
	flags = R_JKAShaderImageFlags( flags, shader.jkaNoTC );
	return R_FindImageFile( name, R_RTCWShaderImageFlags( name, flags, shader.rtcwCompression, shader.rtcwCharacterMip ? qtrue : qfalse ) );
}

#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
static qboolean R_RtSnapshotLit( void )
{
	int i;

	for ( i = 0; i < rtStageSnapshotCount; i++ ) {
		const rtStageSource_t *s = &rtStageSnapshot[i];
		if ( s->lightmap != LIGHTMAP_INDEX_NONE || s->tcGen == TCGEN_LIGHTMAP ||
			s->rgbGen == CGEN_LIGHTING_DIFFUSE ) {
			return qtrue;
		}
		if ( ( s->rgbGen == CGEN_VERTEX || s->rgbGen == CGEN_EXACT_VERTEX ) &&
			( s->vertexLightmap || shader.lightmapIndex == LIGHTMAP_BY_VERTEX ) ) {
			return qtrue;
		}
	}
	return qfalse;
}

// A companion map the shader draws in a stage of its own stays a stage.
static image_t *R_RtCompanionMap( const char *base, const char *suffix, imgFlags_t flags )
{
	char name[MAX_QPATH];
	image_t *image;
	int i, n;

	COM_StripExtension( base, name, sizeof( name ) );
	if ( strlen( name ) + strlen( suffix ) >= sizeof( name ) ) {
		return NULL;
	}
	Q_strcat( name, sizeof( name ), suffix );
	if ( R_RtCompanionIsKnownMissing( name ) ) {
		return NULL;
	}
	image = R_FindShaderImage( name, flags );
	if ( !image ) {
		R_RtCompanionRememberMissing( name );
		return NULL;
	}
	for ( i = 0; i < rtStageSnapshotCount; i++ ) {
		for ( n = 0; n < rtStageSnapshot[i].numImages; n++ ) {
			if ( rtStageSnapshot[i].images[n] == image ) {
				return NULL;
			}
		}
	}
	return image;
}

/*
Quake III materials give the path tracer their colours and emission. A
texture pack may add the rest to a lit material, in one stage's material
words (renderercommon/tr_material_words.h, OpenJK rend2's), else as companion
images named after the texture of that stage or of the material's first
stage, as rend2 finds them (a reference observation of
codemp/rd-rend2/tr_shader.cpp and tr_image.cpp):

- normalMap or normalHeightMap, else <texture>_nh, a normal map with height
  in alpha, else <texture>_n;
- specularMap, rmoMap, rmosMap, moxrMap, mosrMap, ormMap or ormsMap, else
  <texture>_specGloss (specular colour, gloss in alpha), else <texture>_rmo
  (roughness, metalness, occlusion), else <texture>_orm (occlusion,
  roughness, metalness), and then, beyond rend2, <texture>_rmos, _orms, _moxr
  and _mosr in the channel orders of rend2's words; with none, a stage's
  gloss, roughness, specularReflectance or specularScale words alone are a
  specular map of constants;
- and, beyond rend2, <texture>_emissive, else <texture>_luma (DarkPlaces's
  name), the light the surface gives off over what its stages show.

No retail pak of the sixteen profiles pairs a texture with an image under the
companion names. Every other suffix a texture pack might use collides
somewhere: _glow, _light and _e are retail glow and trim textures, and
ioquake3 rend2's _s specular map is a retail texture in Return to Castle
Wolfenstein, Enemy Territory, both Jedi games and Medal of Honor. The maps
follow the stage's own coordinates and modifiers; only the path tracer
samples them.
*/
static image_t *R_RtMaterialWordImage( const char *name, imgFlags_t flags )
{
	if ( !Q_stricmp( name, "$whiteimage" ) || !Q_stricmp( name, "*white" ) ) {
		return tr.whiteImage;
	}
	return R_FindShaderImage( name, flags );
}

static void R_RtFindMaterialMaps( void )
{
	static const struct {
		const char	*suffix;
		int			type;
	} companions[] = {
		{ "_specGloss", RT_MATERIAL_MAP_SPECGLOSS },
		{ "_rmo", RT_MATERIAL_MAP_RMO },
		{ "_orm", RT_MATERIAL_MAP_ORM },
		{ "_rmos", RT_MATERIAL_MAP_RMOS },
		{ "_orms", RT_MATERIAL_MAP_ORMS },
		{ "_moxr", RT_MATERIAL_MAP_MOXR },
		{ "_mosr", RT_MATERIAL_MAP_MOSR },
	};
	const rtStageSource_t *base = NULL;
	const rMaterialWords_t *words = NULL;
	imgFlags_t dataFlags, colorFlags;
	qboolean named;
	const char *name;
	int i;

	shader.rtNormalMap = NULL;
	shader.rtNormalHeight = qfalse;
	shader.rtMaterialMap = NULL;
	shader.rtMaterialMapType = RT_MATERIAL_MAP_NONE;
	shader.rtEmissiveMap = NULL;
	Vector4Set( shader.rtPbrScale, 1.0f, 1.0f, 1.0f, 1.0f );
	Vector4Set( shader.rtNormalScale, 1.0f, 1.0f, 0.05f, 0.0f );
	shader.rtMaterialStage = -1;
	if ( !r_rt_material_maps || !r_rt_material_maps->integer || !vk_rt_tracing() ||
		!R_RtSnapshotLit() ) {
		return;
	}

	// the stage that reads material words is the one they belong to
	for ( i = 0; i < rtStageSnapshotCount; i++ ) {
		const int entry = rtStageSnapshotWords[i];
		if ( entry > 0 && entry <= rtStageWordCount && rtStageWords[entry - 1].words ) {
			base = &rtStageSnapshot[i];
			words = &rtStageWords[entry - 1];
			shader.rtMaterialStage = i;
			break;
		}
	}
	for ( i = 0; !base && i < rtStageSnapshotCount; i++ ) {
		const rtStageSource_t *s = &rtStageSnapshot[i];
		if ( s->lightmap != LIGHTMAP_INDEX_NONE || s->tcGen == TCGEN_LIGHTMAP ||
			s->tcGen == TCGEN_ENVIRONMENT_MAPPED || s->tcGen == TCGEN_ENVIRONMENT_MAPPED_FP ||
			s->tcGen == TCGEN_FOG || s->isDetail || s->isVideoMap || s->isScreenMap ||
			!s->images[0] || ( s->images[0]->flags & IMGFLAG_LIGHTMAP ) ) {
			continue;
		}
		base = s;
		shader.rtMaterialStage = i;
	}
	if ( !base || !base->images[0] ) {
		shader.rtMaterialStage = -1;
		return;
	}
	name = base->images[0]->imgName;
	named = ( name[0] && name[0] != '*' && name[0] != '$' ) ? qtrue : qfalse;

	dataFlags = ( base->images[0]->flags & ( IMGFLAG_MIPMAP | IMGFLAG_PICMIP | IMGFLAG_CLAMPTOEDGE ) ) |
		IMGFLAG_NOLIGHTSCALE | IMGFLAG_NO_COMPRESSION | IMGFLAG_COLORSPACE_DATA;
	// a specular colour and an emission are colours, loaded as the texture is
	colorFlags = base->images[0]->flags & ~IMGFLAG_RGB;

	if ( words && words->normalMap[0] && Q_stricmp( words->normalMap, "$whiteimage" ) ) {
		shader.rtNormalMap = R_FindShaderImage( words->normalMap, dataFlags );
		shader.rtNormalHeight = words->normalHeight;
	}
	if ( !shader.rtNormalMap && named ) {
		shader.rtNormalMap = R_RtCompanionMap( name, "_nh", dataFlags );
		if ( shader.rtNormalMap ) {
			shader.rtNormalHeight = qtrue;
		} else {
			shader.rtNormalMap = R_RtCompanionMap( name, "_n", dataFlags );
		}
	}

	if ( words && words->materialType != RT_MATERIAL_MAP_NONE && words->materialMap[0] ) {
		const qboolean specGloss = words->materialType == RT_MATERIAL_MAP_SPECGLOSS ? qtrue : qfalse;
		image_t *map = R_RtMaterialWordImage( words->materialMap, specGloss ? colorFlags : dataFlags );
		if ( map ) {
			shader.rtMaterialMap = map;
			// a white packed map holds its constants in all four channels
			shader.rtMaterialMapType = ( map == tr.whiteImage && !specGloss ) ?
				RT_MATERIAL_MAP_ORMS : words->materialType;
			// rend2 scales a specular map, and a map of constants, by the
			// stage's scales, and takes a packed image's channels as they are
			if ( specGloss || map == tr.whiteImage ) {
				Vector4Copy( words->specularScale, shader.rtPbrScale );
			}
		}
	}
	for ( i = 0; !shader.rtMaterialMap && named && i < (int)ARRAY_LEN( companions ); i++ ) {
		const qboolean specGloss = companions[i].type == RT_MATERIAL_MAP_SPECGLOSS ? qtrue : qfalse;
		shader.rtMaterialMap = R_RtCompanionMap( name, companions[i].suffix, specGloss ? colorFlags : dataFlags );
		if ( shader.rtMaterialMap ) {
			shader.rtMaterialMapType = companions[i].type;
			if ( specGloss ) {
				Vector4Set( shader.rtPbrScale, 1.0f, 1.0f, 1.0f, 0.0f );
			}
		}
	}
	if ( !shader.rtMaterialMap && words && words->scalars ) {
		// the stage's scales alone: a white specular map's constants
		shader.rtMaterialMap = tr.whiteImage;
		shader.rtMaterialMapType = RT_MATERIAL_MAP_SPECGLOSS;
		Vector4Copy( words->specularScale, shader.rtPbrScale );
	}

	if ( named ) {
		shader.rtEmissiveMap = R_RtCompanionMap( name, "_emissive", colorFlags );
		if ( !shader.rtEmissiveMap ) {
			shader.rtEmissiveMap = R_RtCompanionMap( name, "_luma", colorFlags );
		}
	}

	if ( words ) {
		if ( words->normalScaleSet ) {
			shader.rtNormalScale[0] = words->normalScale[0];
			shader.rtNormalScale[1] = words->normalScale[1];
		}
		shader.rtNormalScale[2] = MAX( words->normalScale[3], 0.0f );
		shader.rtNormalScale[3] = words->parallaxBias;
	}

	if ( !shader.rtNormalMap && !shader.rtMaterialMap && !shader.rtEmissiveMap ) {
		shader.rtMaterialStage = -1;
		return;
	}
	ri.Printf( PRINT_DEVELOPER, "Vulkan RT: %s takes%s%s%s%s%s%s\n", shader.name,
		shader.rtNormalMap ? " normal " : "", shader.rtNormalMap ? shader.rtNormalMap->imgName : "",
		shader.rtMaterialMap ? " material " : "", shader.rtMaterialMap ? shader.rtMaterialMap->imgName : "",
		shader.rtEmissiveMap ? " emissive " : "", shader.rtEmissiveMap ? shader.rtEmissiveMap->imgName : "" );
}

/*
The image the map compilers filtered light with at an alphashadow or
lightfilter surface: q3map_lightImage, else qer_editorimage, else the image
named like the shader (q3map/shaders.c LoadShaderImage; q3map2's
LoadShaderImages), whatever the shader draws. Neither found, they used a
white, opaque image (rtLightImageMissing). The path tracer reads it as they
did, texel by texel at the surface's own texture coordinates
(rt_filter.glsl).
*/
static void R_RtFindLightImage( void )
{
	const char *names[3];
	int i;

	shader.rtLightImage = NULL;
	shader.rtLightImageMissing = qfalse;
	if ( !vk_rt_tracing() || !( shader.surfaceFlags & ( SURF_ALPHASHADOW | SURF_LIGHTFILTER ) ) ) {
		return;
	}
	names[0] = rtLightImage;
	names[1] = rtEditorImage;
	names[2] = shader.name;
	for ( i = 0; i < 3; i++ ) {
		if ( names[i][0] ) {
			shader.rtLightImage = R_FindShaderImage( names[i],
				IMGFLAG_NOLIGHTSCALE | IMGFLAG_NO_COMPRESSION | IMGFLAG_COLORSPACE_DATA );
			if ( shader.rtLightImage ) {
				return;
			}
		}
	}
	shader.rtLightImageMissing = qtrue;
}
#endif

#include "../renderercommon/tr_q3_ihv_shader.h"
#include "../renderercommon/tr_q3_ihv_2d.h"
#include "../renderercommon/tr_q3_ihv_fog_parser.h"
#include "../renderercommon/tr_q3test_shader_dialect.h"
// The Vulkan family keeps rgbGen, alphaGen, constantColor and rgbWave on each
// texture bundle; a parsed stage writes bundle 0.
#define R_ALICE_GEN( stage ) ( &( stage )->bundle[0] )
#include "../renderercommon/tr_alice_shader.h"

static void ParseDepthFade( const char **text );
static void ProcessDepthFade( void );

const byte r_depthFadeScaleAndBias[DFT_COUNT] = {
	0x00, // DFT_NONE
	0x07, // DFT_BLEND: keep rgb, fade alpha to zero
	0x08, // DFT_ADD: fade rgba to zero
	0x78, // DFT_MULT: fade rgb to white, alpha to zero
	0x00, // DFT_PMA
	0x00  // DFT_TBD
};

#define FILE_HASH_SIZE		1024
static	shader_t*		hashTable[FILE_HASH_SIZE];

#define MAX_SHADERTEXT_HASH		2048
static const char **shaderTextHashTable[MAX_SHADERTEXT_HASH];

/*
================
return a hash value for the filename
================
*/
#ifdef __GNUCC__
  #warning TODO: check if long is ok here
#endif

#define generateHashValue Com_GenerateHashValue

#define PICMIP_FILTER_TEXTURES 0x01
#define PICMIP_FILTER_MODELS   0x02
#define PICMIP_FILTER_SPRITES  0x04
#define PICMIP_FILTER_2D       0x08

static qboolean R_ShaderPathStartsWith( const char *name, const char *dir ) {
	int len = strlen( dir );

	return !Q_stricmpn( name, dir, len ) && ( name[len] == '/' || name[len] == '\\' );
}

static qboolean R_ShaderPicMipAllowed( const char *name ) {
	int filter;

	if ( !r_picmipFilter ) {
		return qtrue;
	}

	filter = r_picmipFilter->integer;
	if ( filter <= 0 ) {
		return qtrue;
	}

	if ( ( filter & PICMIP_FILTER_TEXTURES ) && R_ShaderPathStartsWith( name, "textures" ) ) {
		return qtrue;
	}
	if ( ( filter & PICMIP_FILTER_MODELS ) && R_ShaderPathStartsWith( name, "models" ) ) {
		return qtrue;
	}
	if ( ( filter & PICMIP_FILTER_SPRITES ) && R_ShaderPathStartsWith( name, "sprites" ) ) {
		return qtrue;
	}
	if ( filter & PICMIP_FILTER_2D ) {
		if ( R_ShaderPathStartsWith( name, "gfx" ) || R_ShaderPathStartsWith( name, "icons" ) ||
				R_ShaderPathStartsWith( name, "menu" ) || R_ShaderPathStartsWith( name, "ui" ) ||
				R_ShaderPathStartsWith( name, "fonts" ) ) {
			return qtrue;
		}
	}

	return qfalse;
}

static void R_ApplyShaderPicMipFilter( void ) {
	if ( !R_ShaderPicMipAllowed( shader.name ) ) {
		shader.noPicMip = qtrue;
		shader.rtcwPicMipFiltered = ri.gameId == COM_GAME_RTCW_SP;
	}
}

void RE_RemapShader(const char *shaderName, const char *newShaderName, const char *timeOffset) {
	char		strippedName[MAX_QPATH];
	int			hash;
	shader_t	*sh, *sh2;
	qhandle_t	h;

	sh = R_FindShaderByName( shaderName );
	if (sh == NULL || sh == tr.defaultShader) {
		h = RE_RegisterShaderLightMap(shaderName, 0);
		sh = R_GetShaderByHandle(h);
	}
	if (sh == NULL || sh == tr.defaultShader) {
		ri.Printf( PRINT_WARNING, "WARNING: RE_RemapShader: shader %s not found\n", shaderName );
		return;
	}

	sh2 = R_FindShaderByName( newShaderName );
	if (sh2 == NULL || sh2 == tr.defaultShader) {
		h = RE_RegisterShaderLightMap(newShaderName, 0);
		sh2 = R_GetShaderByHandle(h);
	}

	if (sh2 == NULL || sh2 == tr.defaultShader) {
		ri.Printf( PRINT_WARNING, "WARNING: RE_RemapShader: new shader %s not found\n", newShaderName );
		return;
	}

	// remap all the shaders with the given name
	// even tho they might have different lightmaps
	COM_StripExtension(shaderName, strippedName, sizeof(strippedName));
	hash = generateHashValue(strippedName, FILE_HASH_SIZE);
	for (sh = hashTable[hash]; sh; sh = sh->next) {
		if (Q_stricmp(sh->name, strippedName) == 0) {
			if (sh != sh2) {
				sh->remappedShader = sh2;
			} else {
				sh->remappedShader = NULL;
			}
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
			vk_rt_invalidate_shader( sh );
#endif
		}
	}

	if ( timeOffset ) {
		sh2->timeOffset = Q_atof( timeOffset );
	}
}


/*
===============
ParseVector
===============
*/
static qboolean ParseVector( const char **text, int count, float *v ) {
	const char	*token;
	int		i;

	// FIXME: spaces are currently required after parens, should change parseext...
	token = COM_ParseExt( text, qfalse );
	if ( strcmp( token, "(" ) ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing parenthesis in shader '%s'\n", shader.name );
		return qfalse;
	}

	for ( i = 0 ; i < count ; i++ ) {
		token = COM_ParseExt( text, qfalse );
		if ( !token[0] ) {
			ri.Printf( PRINT_WARNING, "WARNING: missing vector element in shader '%s'\n", shader.name );
			return qfalse;
		}
		v[i] = Q_atof( token );
	}

	token = COM_ParseExt( text, qfalse );
	if ( strcmp( token, ")" ) ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing parenthesis in shader '%s'\n", shader.name );
		return qfalse;
	}

	return qtrue;
}


/*
===============
NameToAFunc
===============
*/
static unsigned NameToAFunc( const char *funcname )
{
	if ( !Q_stricmp( funcname, "GT0" ) )
	{
		return GLS_ATEST_GT_0;
	}
	else if ( !Q_stricmp( funcname, "LT128" ) )
	{
		return GLS_ATEST_LT_80;
	}
	else if ( !Q_stricmp( funcname, "GE128" ) )
	{
		return GLS_ATEST_GE_80;
	}
	else if ( R_JediAlphaFuncGE192( funcname ) )
	{
		// the Jedi games' GE192 (tr_jka_shader.h)
		return GLS_JEDI_ATEST_GE_C0;
	}

	ri.Printf( PRINT_WARNING, "WARNING: invalid alphaFunc name '%s' in shader '%s'\n", funcname, shader.name );
	return 0;
}


/*
===============
NameToSrcBlendMode
===============
*/
static int NameToSrcBlendMode( const char *name )
{
	if ( !Q_stricmp( name, "GL_ONE" ) )
	{
		return GLS_SRCBLEND_ONE;
	}
	else if ( !Q_stricmp( name, "GL_ZERO" ) )
	{
		return GLS_SRCBLEND_ZERO;
	}
	else if ( !Q_stricmp( name, "GL_DST_COLOR" ) )
	{
		return GLS_SRCBLEND_DST_COLOR;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_DST_COLOR" ) )
	{
		return GLS_SRCBLEND_ONE_MINUS_DST_COLOR;
	}
	else if ( !Q_stricmp( name, "GL_SRC_ALPHA" ) )
	{
		return GLS_SRCBLEND_SRC_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_SRC_ALPHA" ) )
	{
		return GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_DST_ALPHA" ) )
	{
		return GLS_SRCBLEND_DST_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_DST_ALPHA" ) )
	{
		return GLS_SRCBLEND_ONE_MINUS_DST_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_SRC_ALPHA_SATURATE" ) )
	{
		return GLS_SRCBLEND_ALPHA_SATURATE;
	}

	ri.Printf( PRINT_WARNING, "WARNING: unknown blend mode '%s' in shader '%s', substituting GL_ONE\n", name, shader.name );
	return GLS_SRCBLEND_ONE;
}

/*
===============
NameToDstBlendMode
===============
*/
static int NameToDstBlendMode( const char *name )
{
	if ( !Q_stricmp( name, "GL_ONE" ) )
	{
		return GLS_DSTBLEND_ONE;
	}
	else if ( !Q_stricmp( name, "GL_ZERO" ) )
	{
		return GLS_DSTBLEND_ZERO;
	}
	else if ( !Q_stricmp( name, "GL_SRC_ALPHA" ) )
	{
		return GLS_DSTBLEND_SRC_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_SRC_ALPHA" ) )
	{
		return GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_DST_ALPHA" ) )
	{
		return GLS_DSTBLEND_DST_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_DST_ALPHA" ) )
	{
		return GLS_DSTBLEND_ONE_MINUS_DST_ALPHA;
	}
	else if ( !Q_stricmp( name, "GL_SRC_COLOR" ) )
	{
		return GLS_DSTBLEND_SRC_COLOR;
	}
	else if ( !Q_stricmp( name, "GL_ONE_MINUS_SRC_COLOR" ) )
	{
		return GLS_DSTBLEND_ONE_MINUS_SRC_COLOR;
	}

	ri.Printf( PRINT_WARNING, "WARNING: unknown blend mode '%s' in shader '%s', substituting GL_ONE\n", name, shader.name );
	return GLS_DSTBLEND_ONE;
}


/*
===============
NameToGenFunc
===============
*/
static genFunc_t NameToGenFunc( const char *funcname )
{
	if ( !Q_stricmp( funcname, "sin" ) )
	{
		return GF_SIN;
	}
	else if ( !Q_stricmp( funcname, "square" ) )
	{
		return GF_SQUARE;
	}
	else if ( !Q_stricmp( funcname, "triangle" ) )
	{
		return GF_TRIANGLE;
	}
	else if ( !Q_stricmp( funcname, "sawtooth" ) )
	{
		return GF_SAWTOOTH;
	}
	else if ( !Q_stricmp( funcname, "inversesawtooth" ) )
	{
		return GF_INVERSE_SAWTOOTH;
	}
	else if ( !Q_stricmp( funcname, "noise" ) )
	{
		return GF_NOISE;
	}
	else if ( !Q_stricmp( funcname, "random" ) &&
		( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ||
		  ri.gameId == COM_GAME_JK2_SP || ri.gameId == COM_GAME_JK2_MP ) )
	{
		return GF_RANDOM;
	}

	ri.Printf( PRINT_WARNING, "WARNING: invalid genfunc name '%s' in shader '%s'\n", funcname, shader.name );
	return GF_SIN;
}


/*
===================
ParseWaveForm
===================
*/
static void ParseWaveForm( const char **text, waveForm_t *wave )
{
	const char *token;

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing waveform parm in shader '%s'\n", shader.name );
		return;
	}
	wave->func = NameToGenFunc( token );

	// BASE, AMP, PHASE, FREQ
	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing waveform parm in shader '%s'\n", shader.name );
		return;
	}
	wave->base = R_ShaderWaveParm( token, qfalse );

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing waveform parm in shader '%s'\n", shader.name );
		return;
	}
	wave->amplitude = R_ShaderWaveParm( token, qfalse );

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing waveform parm in shader '%s'\n", shader.name );
		return;
	}
	wave->phase = R_ShaderWaveParm( token, qtrue );

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing waveform parm in shader '%s'\n", shader.name );
		return;
	}
	wave->frequency = R_ShaderWaveParm( token, qfalse );
}


/*
===================
ParseTexMod
===================
*/
static void ParseTexMod( const char *_text, textureBundle_t *bundle )
{
	const char *token;
	const char **text = &_text;
	texModInfo_t *tmi;

	if ( bundle->numTexMods == TR_MAX_TEXMODS ) {
		ri.Error( ERR_DROP, "ERROR: too many tcMod stages in shader '%s'", shader.name );
		return;
	}

	tmi = &bundle->texMods[bundle->numTexMods];
	bundle->numTexMods++;

	token = COM_ParseExt( text, qfalse );

	// American McGee's Alice: offset, macro, parallax and fromEntity speeds
	if ( R_AliceParseTexMod( token, text, tmi ) )
	{
		return;
	}
	//
	// turb
	//
	if ( !Q_stricmp( token, "turb" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing tcMod turb parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.base = Q_atof( token );
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing tcMod turb in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.amplitude = Q_atof( token );
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing tcMod turb in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.phase = Q_atof( token );
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing tcMod turb in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.frequency = Q_atof( token );

		tmi->type = TMOD_TURBULENT;
	}
	//
	// scale
	//
	else if ( !Q_stricmp( token, "scale" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing scale parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->scale[0] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing scale parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->scale[1] = Q_atof( token );
		tmi->type = TMOD_SCALE;
	}
	//
	// scroll
	//
	else if ( !Q_stricmp( token, "scroll" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing scale scroll parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->scroll[0] = Q_atof( token );
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing scale scroll parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->scroll[1] = Q_atof( token );
		tmi->type = TMOD_SCROLL;
	}
	//
	// stretch
	//
	else if ( !Q_stricmp( token, "stretch" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing stretch parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.func = NameToGenFunc( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing stretch parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.base = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing stretch parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.amplitude = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing stretch parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.phase = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing stretch parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->wave.frequency = Q_atof( token );

		tmi->type = TMOD_STRETCH;
	}
	//
	// transform
	//
	else if ( !Q_stricmp( token, "transform" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->matrix[0][0] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->matrix[0][1] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->matrix[1][0] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->matrix[1][1] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->translate[0] = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing transform parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->translate[1] = Q_atof( token );

		tmi->type = TMOD_TRANSFORM;
	}
	//
	// rotate
	//
	else if ( !Q_stricmp( token, "rotate" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing tcMod rotate parms in shader '%s'\n", shader.name );
			return;
		}
		tmi->rotateSpeed = Q_atof( token );
		tmi->type = TMOD_ROTATE;
	}
	//
	// entityTranslate
	//
	else if ( !Q_stricmp( token, "entityTranslate" ) )
	{
		tmi->type = TMOD_ENTITY_TRANSLATE;
	}
	else
	{
		ri.Printf( PRINT_WARNING, "WARNING: unknown tcMod '%s' in shader '%s'\n", token, shader.name );
	}
}


/*
===================
ParseStage
===================
*/
static qboolean ParseStage( shaderStage_t *stage, const char **text )
{
	const char *token;
	int i, depthMaskBits = GLS_DEPTHMASK_TRUE, blendSrcBits = 0, blendDstBits = 0, atestBits = 0, depthFuncBits = 0;
	qboolean depthMaskExplicit = qfalse;
	aliceStageParse_t aliceStage;
	qboolean q3testClamp;
	char aliceKeyword[MAX_TOKEN_CHARS];
	rMaterialWords_t materialWords;

	R_MaterialWordsInit( &materialWords );
	stage->active = qfalse;
	R_AliceBeginStage( &aliceStage );
	q3testClamp = R_Q3TestShaderDialect() && R_Q3TestStageClamps( *text ) ? qtrue : qfalse;

	while ( 1 )
	{
		token = COM_ParseExt( text, qtrue );
		if ( !token[0] )
		{
			ri.Printf( PRINT_WARNING, "WARNING: no matching '}' found\n" );
			return qfalse;
		}

		if ( token[0] == '}' )
		{
			break;
		}
		// American McGee's Alice's stage keywords and values. They look ahead
		// at a value, so the keyword is kept out of COM's token buffer.
		if ( R_AliceShaderDialect() )
		{
			int alice;
			Q_strncpyz( aliceKeyword, token, sizeof( aliceKeyword ) );
			token = aliceKeyword;
			alice = R_AliceStageDirective( stage, token, text, &aliceStage,
				&depthMaskBits, &depthMaskExplicit, &atestBits );
			if ( alice < 0 )
			{
				return qfalse;
			}
			if ( alice )
			{
				continue;
			}
		}
		{
			const rtcwMapDirective_t map = R_RTCWMapDirective( token, glConfig.colorBits,
				glConfig.textureCompression, r_ext_compressed_textures->integer );
			if ( map == RTCW_MAP_SKIP_STATIC || map == RTCW_MAP_SKIP_ANIMATED ) {
				if ( !R_RTCWSkipMapArguments( text, map == RTCW_MAP_SKIP_ANIMATED ? qtrue : qfalse ) ) {
					ri.Printf( PRINT_WARNING, "WARNING: missing RTCW map arguments in shader '%s'\n", shader.name );
					return qfalse;
				}
				continue;
			}
			if ( map == RTCW_MAP_STATIC ) token = "map";
			else if ( map == RTCW_MAP_ANIMATED ) token = "animMap";
		}
		// Enemy Territory names a lightmap stage with a keyword of its own. Its
		// special images read as they do after "map"; any other image is a
		// lightmap of its own, clamped and never compressed.
		if ( ri.gameId == COM_GAME_WOLFET && !Q_stricmp( token, "lightmap" ) )
		{
			const char *argument = *text;
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'lightmap' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}
			if ( token[0] == '$' || token[0] == '*' )
			{
				*text = argument;
				token = "map";
			}
			else
			{
				stage->bundle[0].image[0] = R_FindShaderImage( token,
					IMGFLAG_NOLIGHTSCALE | IMGFLAG_NO_COMPRESSION | IMGFLAG_NOSCALE | IMGFLAG_CLAMPTOEDGE );
				if ( !stage->bundle[0].image[0] )
				{
					ri.Printf( PRINT_WARNING, "WARNING: R_FindImageFile could not find '%s' in shader '%s'\n", token, shader.name );
					return qfalse;
				}
				stage->bundle[0].tcGen = TCGEN_LIGHTMAP;
				continue;
			}
		}
		// Q3Test's clampTexCoords clamps the stage's map (tr_q3test_shader_dialect.h).
		if ( R_Q3TestShaderDialect() && !Q_stricmp( token, "clampTexCoords" ) )
		{
			continue;
		}
		if ( q3testClamp && !Q_stricmp( token, "map" ) && R_Q3TestImageFollows( *text ) )
		{
			token = "clampmap";
		}
		//
		// map <name>
		//
		if ( !Q_stricmp( token, "map" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'map' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}

			if ( !Q_stricmp( token, "$whiteimage" ) )
			{
				stage->bundle[aliceStage.bundle].image[0] = tr.whiteImage;
				continue;
			}
			else if ( !Q_stricmp( token, "$lightmap" ) )
			{
				stage->bundle[aliceStage.bundle].lightmap = LIGHTMAP_INDEX_SHADER; // regular lightmap
				if ( shader.lightmapIndex < 0 || !tr.lightmaps ) {
					stage->bundle[aliceStage.bundle].image[0] = tr.whiteImage;
				} else {
					stage->bundle[aliceStage.bundle].image[0] = tr.lightmaps[shader.lightmapIndex];
				}
				continue;
			}
			else if ( Q_stricmpn( token, "*lightmap", 9 ) == 0 && token[9] >= '0' && token[9] <= '9' )
			{
				const int lightmapIndex = atoi( token + 9 );
				// tr.lightmaps holds exactly tr.numLightmaps entries. On merged
				// maps the shader index names a tile and the page is
				// index / lightmapMod -- which is what R_GetLightmapCoords() and
				// FinishStage() use. The old '%' both disagreed with them and
				// left the index unbounded (lightmapMod is MAX_QINT when maps are
				// not merged, so the modulo was the identity).
				const int page = tr.mergeLightmaps ? ( lightmapIndex / tr.lightmapMod ) : lightmapIndex;
				if ( lightmapIndex < 0 || tr.lightmaps == NULL || page >= tr.numLightmaps ) {
					stage->bundle[aliceStage.bundle].image[0] = tr.whiteImage;
				} else {
					stage->bundle[aliceStage.bundle].lightmap = LIGHTMAP_INDEX_OFFSET + lightmapIndex; //custom index
					stage->bundle[aliceStage.bundle].image[0] = tr.lightmaps[page];
				}
				continue;
			}
			else
			{
				imgFlags_t flags = IMGFLAG_NONE;

				if (!shader.noMipMaps)
					flags |= IMGFLAG_MIPMAP;

				if (!shader.noPicMip)
					flags |= IMGFLAG_PICMIP;

				if (shader.noLightScale)
					flags |= IMGFLAG_NOLIGHTSCALE;

				stage->bundle[aliceStage.bundle].image[0] = R_FindShaderImage( token, flags );

				if ( !stage->bundle[aliceStage.bundle].image[0] )
				{
					ri.Printf( PRINT_WARNING, "WARNING: R_FindImageFile could not find '%s' in shader '%s'\n", token, shader.name );
					return qfalse;
				}
			}
		}
		//
		// clampmap <name>
		//
		else if ( !Q_stricmp( token, "clampmap" ) || ( !Q_stricmp( token, "screenMap" ) && s_extendedShader ) )
		{
			imgFlags_t flags;

			if ( !Q_stricmp( token, "screenMap" ) ) {
				flags = IMGFLAG_NONE;
				if ( vk.fboActive ) {
					stage->bundle[aliceStage.bundle].isScreenMap = 1;
					shader.hasScreenMap = 1;
				}
			} else {
				flags = IMGFLAG_CLAMPTOEDGE;
			}

			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for '%s' keyword in shader '%s'\n",
					stage->bundle[aliceStage.bundle].isScreenMap ? "screenMap" : "clampMap", shader.name );
				return qfalse;
			}

			if (!shader.noMipMaps)
				flags |= IMGFLAG_MIPMAP;

			if (!shader.noPicMip)
				flags |= IMGFLAG_PICMIP;

			if (shader.noLightScale)
				flags |= IMGFLAG_NOLIGHTSCALE;

			stage->bundle[aliceStage.bundle].image[0] = R_FindShaderImage( token, flags );
			if ( !stage->bundle[aliceStage.bundle].image[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: R_FindImageFile could not find '%s' in shader '%s'\n", token, shader.name );
				return qfalse;
			}
		}
		//
		// animMap <frequency> <image1> .... <imageN>
		// Jedi Academy and Outcast: clampAnimMap and oneShotAnimMap (tr_jka_shader.h)
		//
		else if ( !Q_stricmp( token, "animMap" ) || R_JediClampAnimMapKeyword( token ) ||
			R_JediOneShotAnimMapKeyword( token ) )
		{
			int	totalImages = 0;
			// Ritual's engines keep 64 frames (alice.exe 0x0048c5bc, fakk2.exe
			// 1.02 0x00476e00), and so does this one: F.A.K.K.2's caustics use 47.
			int maxAnimations = s_extendedShader || R_AliceShaderDialect() ? MAX_IMAGE_ANIMATIONS :
				R_WolfensteinShaderDialect() ?
				MAX_IMAGE_ANIMATIONS_RTCW : R_JKAShaderProfile() ? MAX_IMAGE_ANIMATIONS_JKA :
				MAX_IMAGE_ANIMATIONS_VQ3;
			const qboolean jediClamp = R_JediClampAnimMapKeyword( token );

			stage->bundle[aliceStage.bundle].jkaOneShotAnimMap = R_JediOneShotAnimMapKeyword( token );
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'animMap' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}
			stage->bundle[aliceStage.bundle].imageAnimationSpeed = Q_atof( token );

			// parse up to MAX_IMAGE_ANIMATIONS animations
			while ( 1 ) {
				int num;

				token = COM_ParseExt( text, qfalse );
				if ( !token[0] ) {
					break;
				}
				num = stage->bundle[aliceStage.bundle].numImageAnimations;
				if ( num < maxAnimations ) {
					imgFlags_t flags = jediClamp ? IMGFLAG_CLAMPTOEDGE : IMGFLAG_NONE;

					if (!shader.noMipMaps)
						flags |= IMGFLAG_MIPMAP;

					if (!shader.noPicMip)
						flags |= IMGFLAG_PICMIP;

					if (shader.noLightScale)
						flags |= IMGFLAG_NOLIGHTSCALE;

					stage->bundle[aliceStage.bundle].image[num] = R_FindShaderImage( token, flags );
					if ( !stage->bundle[aliceStage.bundle].image[num] )
					{
						ri.Printf( PRINT_WARNING, "WARNING: R_FindImageFile could not find '%s' in shader '%s'\n", token, shader.name );
						return qfalse;
					}
					stage->bundle[aliceStage.bundle].numImageAnimations++;
				}
				totalImages++;
			}

			if ( totalImages > maxAnimations ) {
				ri.Printf( PRINT_WARNING, "WARNING: ignoring excess images for 'animMap' (found %d, max is %d) in shader '%s'\n",
					totalImages, maxAnimations, shader.name );
			}
		}
		else if ( !Q_stricmp( token, "videoMap" ) )
		{
			int handle;
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'videoMap' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}
			handle = ri.CIN_PlayCinematic( token, 0, 0, 256, 256, (CIN_loop | CIN_silent | CIN_shader) );
			if ( handle != -1 ) {
				if ( !tr.scratchImage[ handle ] ) {
					tr.scratchImage[ handle ] = R_CreateImage( va( "*scratch%i", handle ), NULL, NULL, 256, 256, IMGFLAG_CLAMPTOEDGE | IMGFLAG_RGB | IMGFLAG_NOSCALE );
				}
				stage->bundle[aliceStage.bundle].isVideoMap = qtrue;
				stage->bundle[aliceStage.bundle].videoMapHandle = handle;
				stage->bundle[aliceStage.bundle].image[0] = tr.scratchImage[ handle ];
			} else {
				ri.Printf( PRINT_WARNING, "WARNING: could not load '%s' for 'videoMap' keyword in shader '%s'\n", token, shader.name );
			}
		}
		//
		// alphafunc <func>
		//
		else if ( !Q_stricmp( token, "alphaFunc" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'alphaFunc' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}

			atestBits = NameToAFunc( token );
		}
		//
		// depthFunc <func>
		//
		else if ( !Q_stricmp( token, "depthfunc" ) )
		{
			token = COM_ParseExt( text, qfalse );

			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameter for 'depthfunc' keyword in shader '%s'\n", shader.name );
				return qfalse;
			}

			if ( !Q_stricmp( token, "lequal" ) )
			{
				depthFuncBits = 0;
			}
			else if ( !Q_stricmp( token, "equal" ) )
			{
				depthFuncBits = GLS_DEPTHFUNC_EQUAL;
			}
			else if ( !Q_stricmp( token, "disable" ) &&
				( ri.gameId == COM_GAME_STVEF_SP || ri.gameId == COM_GAME_STVEF_MP ) )
			{
				// Elite Force turns depth testing off (stvoyHM.exe 0x466267).
				depthFuncBits = GLS_DEPTHTEST_DISABLE;
			}
			else
			{
				ri.Printf( PRINT_WARNING, "WARNING: unknown depthfunc '%s' in shader '%s'\n", token, shader.name );
				continue;
			}
		}
		//
		// detail
		//
		else if ( !Q_stricmp( token, "detail" ) )
		{
			stage->isDetail = qtrue;
		}
		else if ( R_WolfensteinShaderDialect() &&
			!Q_stricmp( token, "fog" ) ) {
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] ) return qfalse;
			stage->rtcwFog = !Q_stricmp( token, "on" ) ? qtrue : qfalse;
		}
		//
		// blendfunc <srcFactor> <dstFactor>
		// or blendfunc <add|filter|blend>
		//
		else if ( !Q_stricmp( token, "blendfunc" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parm for blendFunc in shader '%s'\n", shader.name );
				continue;
			}
			// check for "simple" blends first
			if ( !Q_stricmp( token, "add" ) ) {
				blendSrcBits = GLS_SRCBLEND_ONE;
				blendDstBits = GLS_DSTBLEND_ONE;
			} else if ( !Q_stricmp( token, "filter" ) ) {
				blendSrcBits = GLS_SRCBLEND_DST_COLOR;
				blendDstBits = GLS_DSTBLEND_ZERO;
			} else if ( !Q_stricmp( token, "blend" ) ) {
				blendSrcBits = GLS_SRCBLEND_SRC_ALPHA;
				blendDstBits = GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
			} else if ( ri.gameId == COM_GAME_MOHAA && !Q_stricmp( token, "alphaadd" ) ) {
				// Medal of Honor: added in proportion to its alpha
				blendSrcBits = GLS_SRCBLEND_SRC_ALPHA;
				blendDstBits = GLS_DSTBLEND_ONE;
			} else {
				// complex double blends
				blendSrcBits = NameToSrcBlendMode( token );

				token = COM_ParseExt( text, qfalse );
				if ( token[0] == '\0' )
				{
					ri.Printf( PRINT_WARNING, "WARNING: missing parm for blendFunc in shader '%s'\n", shader.name );
					blendDstBits = GLS_DSTBLEND_ONE; // by default
					continue;
				}
				blendDstBits = NameToDstBlendMode( token );
			}

			// clear depth mask for blended surfaces
			if ( !depthMaskExplicit ) {
				depthMaskBits = 0;
			}

		}
		//
		// rgbGen
		//
		else if ( !Q_stricmp( token, "rgbGen" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameters for rgbGen in shader '%s'\n", shader.name );
				continue;
			}

			if ( !Q_stricmp( token, "wave" ) )
			{
				ParseWaveForm( text, &stage->bundle[0].rgbWave );
				stage->bundle[0].rgbGen = CGEN_WAVEFORM;
			}
			else if ( !Q_stricmp( token, "const" ) )
			{
				vec3_t	color;

				VectorClear( color );

				ParseVector( text, 3, color );
				stage->bundle[0].constantColor.rgba[0] = 255 * color[0];
				stage->bundle[0].constantColor.rgba[1] = 255 * color[1];
				stage->bundle[0].constantColor.rgba[2] = 255 * color[2];

				stage->bundle[0].rgbGen = CGEN_CONST;
			}
			else if ( !Q_stricmp( token, "identity" ) )
			{
				stage->bundle[0].rgbGen = CGEN_IDENTITY;
			}
			else if ( !Q_stricmp( token, "identityLighting" ) )
			{
				stage->bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
			}
			else if ( !Q_stricmp( token, "entity" ) || R_Q3IHVFromClient( token ) )
			{
				stage->bundle[0].rgbGen = CGEN_ENTITY;
			}
			else if ( !Q_stricmp( token, "oneMinusEntity" ) )
			{
				stage->bundle[0].rgbGen = CGEN_ONE_MINUS_ENTITY;
			}
			else if ( !Q_stricmp( token, "vertex" ) )
			{
				stage->bundle[0].rgbGen = CGEN_VERTEX;
				if ( stage->bundle[0].alphaGen == AGEN_IDENTITY ) {
					stage->bundle[0].alphaGen = AGEN_VERTEX;
				}
			}
			else if ( !Q_stricmp( token, "exactVertex" ) )
			{
				stage->bundle[0].rgbGen = CGEN_EXACT_VERTEX;
			}
			else if ( !Q_stricmp( token, "lightingDiffuse" ) )
			{
				stage->bundle[0].rgbGen = CGEN_LIGHTING_DIFFUSE;
			}
			else if ( !Q_stricmp( token, "oneMinusVertex" ) )
			{
				stage->bundle[0].rgbGen = CGEN_ONE_MINUS_VERTEX;
			}
			else
			{
				ri.Printf( PRINT_WARNING, "WARNING: unknown rgbGen parameter '%s' in shader '%s'\n", token, shader.name );
				continue;
			}
		}
		//
		// alphaGen
		//
		else if ( !Q_stricmp( token, "alphaGen" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parameters for alphaGen in shader '%s'\n", shader.name );
				continue;
			}

			if ( !Q_stricmp( token, "wave" ) )
			{
				ParseWaveForm( text, &stage->bundle[0].alphaWave );
				stage->bundle[0].alphaGen = AGEN_WAVEFORM;
			}
			else if ( !Q_stricmp( token, "const" ) )
			{
				token = COM_ParseExt( text, qfalse );
				stage->bundle[0].constantColor.rgba[3] = 255 * Q_atof( token );
				stage->bundle[0].alphaGen = AGEN_CONST;
			}
			else if ( !Q_stricmp( token, "identity" ) )
			{
				stage->bundle[0].alphaGen = AGEN_IDENTITY;
			}
			else if ( !Q_stricmp( token, "entity" ) || R_Q3IHVFromClient( token ) )
			{
				stage->bundle[0].alphaGen = AGEN_ENTITY;
			}
			else if ( !Q_stricmp( token, "oneMinusEntity" ) )
			{
				stage->bundle[0].alphaGen = AGEN_ONE_MINUS_ENTITY;
			}
			else if ( !Q_stricmp( token, "vertex" ) )
			{
				stage->bundle[0].alphaGen = AGEN_VERTEX;
			}
			else if ( R_WolfensteinShaderDialect() &&
				!Q_stricmp( token, "normalzfade" ) ) {
				if ( !R_RTCWParseNormalZFade( text, &stage->bundle[0].constantColor.rgba[3], stage->bundle[0].rtcwNormalZBounds ) ) {
					ri.Printf( PRINT_WARNING, "WARNING: invalid RTCW normalzfade in shader '%s'\n", shader.name );
					return qfalse;
				}
				stage->bundle[0].alphaGen = AGEN_RTCW_NORMALZFADE;
			}
			else if ( !Q_stricmp( token, "lightingSpecular" ) )
			{
				stage->bundle[0].alphaGen = AGEN_LIGHTING_SPECULAR;
			}
			else if ( !Q_stricmp( token, "oneMinusVertex" ) )
			{
				stage->bundle[0].alphaGen = AGEN_ONE_MINUS_VERTEX;
			}
			else if ( !Q_stricmp( token, "portal" ) )
			{
				stage->bundle[0].alphaGen = AGEN_PORTAL;
				token = COM_ParseExt( text, qfalse );
				if ( token[0] == 0 )
				{
					shader.portalRange = 256;
					ri.Printf( PRINT_WARNING, "WARNING: missing range parameter for alphaGen portal in shader '%s', defaulting to 256\n", shader.name );
				}
				else
				{
					shader.portalRange = Q_atof( token );

					if ( shader.portalRange < 0.001f )
						shader.portalRangeR = 0.0f;
					else
						shader.portalRangeR = 1.0f / shader.portalRange;
				}
			}
			else
			{
				ri.Printf( PRINT_WARNING, "WARNING: unknown alphaGen parameter '%s' in shader '%s'\n", token, shader.name );
				continue;
			}
		}
		//
		// tcGen <function>
		//
		else if ( !Q_stricmp(token, "texgen") || !Q_stricmp( token, "tcGen" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing texgen parm in shader '%s'\n", shader.name );
				continue;
			}

			if ( !Q_stricmp( token, "environment" ) )
			{
				const char *t = *text;
				stage->bundle[aliceStage.bundle].tcGen = TCGEN_ENVIRONMENT_MAPPED;
				token = COM_ParseExt( text, qfalse );
				if ( Q_stricmp( token, "firstPerson" ) == 0 )
				{
					stage->bundle[aliceStage.bundle].tcGen = TCGEN_ENVIRONMENT_MAPPED_FP;
				}
				else
				{
					*text = t; // rewind
				}
			}
			else if ( !Q_stricmp( token, "lightmap" ) )
			{
				stage->bundle[aliceStage.bundle].tcGen = TCGEN_LIGHTMAP;
			}
			else if ( !Q_stricmp( token, "texture" ) || !Q_stricmp( token, "base" ) )
			{
				stage->bundle[aliceStage.bundle].tcGen = TCGEN_TEXTURE;
			}
			else if ( !Q_stricmp( token, "vector" ) )
			{
				ParseVector( text, 3, stage->bundle[aliceStage.bundle].tcGenVectors[0] );
				ParseVector( text, 3, stage->bundle[aliceStage.bundle].tcGenVectors[1] );

				stage->bundle[aliceStage.bundle].tcGen = TCGEN_VECTOR;
			}
			else
			{
				ri.Printf( PRINT_WARNING, "WARNING: unknown texgen parm in shader '%s'\n", shader.name );
			}
		}
		//
		// tcMod <type> <...>
		//
		else if ( !Q_stricmp( token, "tcMod" ) )
		{
			char buffer[1024] = "";

			while ( 1 )
			{
				token = COM_ParseExt( text, qfalse );
				if ( token[0] == 0 )
					break;
				Q_strcat( buffer, sizeof (buffer), token );
				Q_strcat( buffer, sizeof (buffer), " " );
			}

			ParseTexMod( buffer, &stage->bundle[aliceStage.bundle] );

			continue;
		}
		//
		// depthmask
		//
		else if ( !Q_stricmp( token, "depthwrite" ) || R_Q3IHVDepthMask( token ) )
		{
			depthMaskBits = GLS_DEPTHMASK_TRUE;
			depthMaskExplicit = qtrue;

			continue;
		}
		else if ( !Q_stricmp( token, "depthFragment" ) && s_extendedShader )
		{
			stage->depthFragment = qtrue;
			continue;
		}
		else if ( !Q_stricmp( token, "dlight" ) && s_extendedShader )
		{
			stage->bundle[0].dlight = 1;
		}
		//
		// glow: Jedi Academy marks a stage for its glow pass (jamp.exe
		// ParseStage 0x4b3fd4, jasp.exe 0x47a188, set the stage's glow byte and
		// read on). The stage draws as any other; Fn's bloom, where enabled,
		// stands in for retail's glow buffer.
		//
		else if ( !Q_stricmp( token, "glow" ) && ( ri.gameId == COM_GAME_JKA_SP || ri.gameId == COM_GAME_JKA_MP ) )
		{
			continue;
		}
		//
		// surfaceSprites and the ss words: Raven's surface sprites
		// (renderercommon/tr_jedi_sprite_shader.h)
		//
		else if ( R_JediParseSpriteStageWord( token, text, stage ) )
		{
			continue;
		}
		//
		// a texture pack's material words (rend2's normalMap, specularMap,
		// rmoMap and the like): the path tracer reads them
		// (R_RtFindMaterialMaps), raster draws the stage as the rest of it says
		//
		else if ( R_MaterialStageWord( token, text, &materialWords, shader.name ) )
		{
			R_RtKeepMaterialWords( stage, &materialWords );
			continue;
		}
		else
		{
			ri.Printf( PRINT_WARNING, "WARNING: unknown parameter '%s' in shader '%s'\n", token, shader.name );
			return qfalse;
		}
	}

	//
	// if cgen isn't explicitly specified, use either identity or identitylighting
	//
	if ( stage->bundle[0].rgbGen == CGEN_BAD ) {
		if ( R_RitualLightmapStageIdentity( stage, &aliceStage ) ) {
			stage->bundle[0].rgbGen = CGEN_IDENTITY;
		} else if ( blendSrcBits == 0 ||
			blendSrcBits == GLS_SRCBLEND_ONE ||
			blendSrcBits == GLS_SRCBLEND_SRC_ALPHA ) {
			stage->bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
		} else {
			stage->bundle[0].rgbGen = CGEN_IDENTITY;
		}
	}


	//
	// implicitly assume that a GL_ONE GL_ZERO blend mask disables blending
	//
	if ( ( blendSrcBits == GLS_SRCBLEND_ONE ) && ( blendDstBits == GLS_DSTBLEND_ZERO ) ) {
		blendDstBits = blendSrcBits = 0;
		depthMaskBits = GLS_DEPTHMASK_TRUE;
	}

	// decide which agens we can skip
	if ( stage->bundle[0].alphaGen == AGEN_IDENTITY ) {
		if ( stage->bundle[0].rgbGen == CGEN_IDENTITY || stage->bundle[0].rgbGen == CGEN_LIGHTING_DIFFUSE ) {
			stage->bundle[0].alphaGen = AGEN_SKIP;
		}
	}

	// Alice sorts a blended, depth-writing stage as see-through in FinishShader
	// (alice.exe 0x0048e569), without Quake III's map-specific decal fix-up.
	if ( depthMaskExplicit && shader.sort == SS_BAD && !R_AliceShaderDialect() ) {
		// fix decals on q3wcp18 and other maps
		if ( blendSrcBits == GLS_SRCBLEND_SRC_ALPHA && blendDstBits == GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA /*&& stage->rgbGen == CGEN_VERTEX*/ ) {
			if ( stage->bundle[0].alphaGen != AGEN_SKIP ) {
				// q3wcp18 @ "textures/ctf_unified/floor_decal_blue" : AGEN_VERTEX, CGEN_VERTEX
				// check for grates on tscabdm3
				if ( atestBits == 0 ) {
					depthMaskBits &= ~GLS_DEPTHMASK_TRUE;
				}
			} else {
				// skip for q3wcp14 jumppads and similar
				// q3wcp14 @ "textures/ctf_unified/bounce_blue" : AGEN_SKIP, CGEN_IDENTITY
			}
			shader.sort = shader.polygonOffset ? SS_DECAL : SS_OPAQUE + 0.01f;
		} else if ( blendSrcBits == GLS_SRCBLEND_ZERO && blendDstBits == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR && stage->bundle[0].rgbGen == CGEN_EXACT_VERTEX ) {
			depthMaskBits &= ~GLS_DEPTHMASK_TRUE;
			shader.sort = SS_SEE_THROUGH;
		}
	}

	//
	// default texture coordinate generation
	//
	for ( i = 0; i < NUM_TEXTURE_BUNDLES; i++ ) {
		if ( stage->bundle[i].tcGen == TCGEN_BAD ) {
			if ( stage->bundle[i].lightmap != LIGHTMAP_INDEX_NONE ) {
				stage->bundle[i].tcGen = TCGEN_LIGHTMAP;
			} else {
				stage->bundle[i].tcGen = TCGEN_TEXTURE;
			}
		}
	}

	//
	// compute state bits
	//
	{
		const unsigned aliceBits = R_AliceStageStateBits( &aliceStage, &depthMaskBits );
		stage->stateBits = depthMaskBits |
			blendSrcBits | blendDstBits |
			atestBits |
			depthFuncBits |
			aliceBits;
	}
	R_AliceEndStage( stage, &aliceStage );

	stage->active = qtrue;

	return qtrue;
}


/*
===============
ParseDeform

deformVertexes wave <spread> <waveform> <base> <amplitude> <phase> <frequency>
deformVertexes normal <frequency> <amplitude>
deformVertexes move <vector> <waveform> <base> <amplitude> <phase> <frequency>
deformVertexes bulge <bulgeWidth> <bulgeHeight> <bulgeSpeed>
deformVertexes projectionShadow
deformVertexes autoSprite
deformVertexes autoSprite2
deformVertexes text[0-7]
===============
*/
static void ParseDeform( const char **text ) {
	const char	*token;
	deformStage_t	*ds;

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 )
	{
		ri.Printf( PRINT_WARNING, "WARNING: missing deform parm in shader '%s'\n", shader.name );
		return;
	}

	if ( shader.numDeforms == MAX_SHADER_DEFORMS ) {
		ri.Printf( PRINT_WARNING, "WARNING: MAX_SHADER_DEFORMS in '%s'\n", shader.name );
		return;
	}

	ds = &shader.deforms[ shader.numDeforms ];
	shader.numDeforms++;

	if ( R_AliceParseDeform( token, text, ds ) ) {
		return;
	}

	if ( !Q_stricmp( token, "projectionShadow" ) ) {
		ds->deformation = DEFORM_PROJECTION_SHADOW;
		return;
	}

	if ( !Q_stricmp( token, "autosprite" ) ) {
		ds->deformation = DEFORM_AUTOSPRITE;
		return;
	}

	if ( !Q_stricmp( token, "autosprite2" ) ) {
		ds->deformation = DEFORM_AUTOSPRITE2;
		return;
	}

	if ( !Q_stricmpn( token, "text", 4 ) ) {
		int		n;

		n = token[4] - '0';
		if ( n < 0 || n > 7 ) {
			n = 0;
		}
		ds->deformation = DEFORM_TEXT0 + n;
		return;
	}

	if ( !Q_stricmp( token, "bulge" ) )	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes bulge parm in shader '%s'\n", shader.name );
			return;
		}
		ds->bulgeWidth = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes bulge parm in shader '%s'\n", shader.name );
			return;
		}
		ds->bulgeHeight = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes bulge parm in shader '%s'\n", shader.name );
			return;
		}
		ds->bulgeSpeed = Q_atof( token );

		ds->deformation = DEFORM_BULGE;
		return;
	}

	if ( !Q_stricmp( token, "wave" ) )
	{
		float f;
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes parm in shader '%s'\n", shader.name );
			return;
		}

		f = Q_atof( token );
		if ( f != 0.0f )
		{
			ds->deformationSpread = 1.0f / f;
		}
		else
		{
			ds->deformationSpread = 100.0f;
			ri.Printf( PRINT_WARNING, "WARNING: illegal div value of 0 in deformVertexes command for shader '%s'\n", shader.name );
		}

		ParseWaveForm( text, &ds->deformationWave );
		ds->deformation = DEFORM_WAVE;
		return;
	}

	if ( !Q_stricmp( token, "normal" ) )
	{
		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes parm in shader '%s'\n", shader.name );
			return;
		}
		ds->deformationWave.amplitude = Q_atof( token );

		token = COM_ParseExt( text, qfalse );
		if ( token[0] == 0 )
		{
			ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes parm in shader '%s'\n", shader.name );
			return;
		}
		ds->deformationWave.frequency = Q_atof( token );

		ds->deformation = DEFORM_NORMALS;
		return;
	}

	if ( !Q_stricmp( token, "move" ) ) {
		int		i;

		for ( i = 0 ; i < 3 ; i++ ) {
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 ) {
				ri.Printf( PRINT_WARNING, "WARNING: missing deformVertexes parm in shader '%s'\n", shader.name );
				return;
			}
			ds->moveVector[i] = Q_atof( token );
		}

		ParseWaveForm( text, &ds->deformationWave );
		ds->deformation = DEFORM_MOVE;
		return;
	}

	ri.Printf( PRINT_WARNING, "WARNING: unknown deformVertexes subtype '%s' found in shader '%s'\n", token, shader.name );
	// An Alice script's unknown deform keeps its arguments off the next
	// general keyword (retail would fail the shader; no shipped script has one).
	if ( R_AliceShaderDialect() ) {
		SkipRestOfLine( text );
	}
}


/*
===============
ParseSkyParms

skyParms <outerbox> <cloudheight> <innerbox>
===============
*/
static void ParseSkyParms( const char **text ) {
	const char		*token;
	static const char	*suf[6] = {"rt", "bk", "lf", "ft", "up", "dn"};
	char		pathname[MAX_QPATH];
	int			i;
	imgFlags_t imgFlags = IMGFLAG_MIPMAP;

	if ( !shader.noPicMip ) {
		imgFlags |= IMGFLAG_PICMIP;
	}

	if ( r_neatsky->integer ) {
		imgFlags = IMGFLAG_NONE;
	}

	// outerbox
	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 ) {
		ri.Printf( PRINT_WARNING, "WARNING: 'skyParms' missing parameter in shader '%s'\n", shader.name );
		return;
	}
	if ( strcmp( token, "-" ) ) {
		for (i=0 ; i<6 ; i++) {
			Com_sprintf( pathname, sizeof(pathname), "%s_%s.tga"
				, token, suf[i] );
			shader.sky.outerbox[i] = R_FindShaderImage( pathname, imgFlags | IMGFLAG_CLAMPTOEDGE );

			if ( !shader.sky.outerbox[i] ) {
				shader.sky.outerbox[i] = tr.defaultImage;
			}
		}
	}

	// cloudheight
	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 ) {
		ri.Printf( PRINT_WARNING, "WARNING: 'skyParms' missing parameter in shader '%s'\n", shader.name );
		return;
	}
	shader.sky.cloudHeight = Q_atof( token );
	if ( shader.sky.cloudHeight == 0.0 ) {
		shader.sky.cloudHeight = 512.0;
	}
	R_InitSkyTexCoords( shader.sky.cloudHeight );

	// innerbox
	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 ) {
		ri.Printf( PRINT_WARNING, "WARNING: 'skyParms' missing parameter in shader '%s'\n", shader.name );
		return;
	}
	if ( strcmp( token, "-" ) ) {
		for (i=0 ; i<6 ; i++) {
			Com_sprintf( pathname, sizeof(pathname), "%s_%s.tga"
				, token, suf[i] );
			shader.sky.innerbox[i] = R_FindShaderImage( pathname, imgFlags );
			if ( !shader.sky.innerbox[i] ) {
				shader.sky.innerbox[i] = tr.defaultImage;
			}
		}
	}

	shader.isSky = qtrue;
}


/*
=================
ParseSort
=================
*/
static void ParseSort( const char **text ) {
	const char	*token;

	token = COM_ParseExt( text, qfalse );
	if ( token[0] == 0 ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing sort parameter in shader '%s'\n", shader.name );
		return;
	}

	if ( !Q_stricmp( token, "portal" ) ) {
		shader.sort = SS_PORTAL;
	} else if ( !Q_stricmp( token, "sky" ) ) {
		shader.sort = SS_ENVIRONMENT;
	} else if ( !Q_stricmp( token, "opaque" ) ) {
		shader.sort = SS_OPAQUE;
	} else if ( !Q_stricmp( token, "decal" ) ) {
		shader.sort = SS_DECAL;
	} else if ( !Q_stricmp( token, "seeThrough" ) ) {
		shader.sort = SS_SEE_THROUGH;
	} else if ( !Q_stricmp( token, "banner" ) ) {
		shader.sort = SS_BANNER;
	} else if ( !Q_stricmp( token, "additive" ) ) {
		shader.sort = SS_BLEND1;
	} else if ( !Q_stricmp( token, "nearest" ) ) {
		shader.sort = SS_NEAREST;
	} else if ( !Q_stricmp( token, "underwater" ) ) {
		shader.sort = SS_UNDERWATER;
	} else {
		shader.sort = Q_atof( token );
		// a number on Alice's own sort scale (alice.exe 0x0048ad7d)
		if ( R_AliceShaderDialect() ) {
			shader.sort = R_AliceSortValue( shader.sort );
		}
	}
}


// this table is also present in q3map

typedef struct {
	const char *name;
	int clearSolid, surfaceFlags, contents;
} infoParm_t;

static const infoParm_t infoParms[] = {
	// server relevant contents
	{"water",		1,	0,	CONTENTS_WATER },
	{"slime",		1,	0,	CONTENTS_SLIME },		// mildly damaging
	{"lava",		1,	0,	CONTENTS_LAVA },		// very damaging
	{"playerclip",	1,	0,	CONTENTS_PLAYERCLIP },
	{"monsterclip",	1,	0,	CONTENTS_MONSTERCLIP },
	{"nodrop",		1,	0,	CONTENTS_NODROP },		// don't drop items or leave bodies (death fog, lava, etc)
	{"nonsolid",	1,	SURF_NONSOLID,	0},						// clears the solid flag

	// utility relevant attributes
	{"origin",		1,	0,	CONTENTS_ORIGIN },		// center of rotating brushes
	{"trans",		0,	0,	CONTENTS_TRANSLUCENT },	// don't eat contained surfaces
	{"detail",		0,	0,	CONTENTS_DETAIL },		// don't include in structural bsp
	{"structural",	0,	0,	CONTENTS_STRUCTURAL },	// force into structural bsp even if trans
	{"areaportal",	1,	0,	CONTENTS_AREAPORTAL },	// divides areas
	{"clusterportal", 1,0,  CONTENTS_CLUSTERPORTAL },	// for bots
	{"donotenter",  1,  0,  CONTENTS_DONOTENTER },		// for bots

	{"fog",			1,	0,	CONTENTS_FOG},			// carves surfaces entering
	{"sky",			0,	SURF_SKY,		0 },		// emit light from an environment map
	{"lightfilter",	0,	SURF_LIGHTFILTER, 0 },		// filter light going through it
	{"alphashadow",	0,	SURF_ALPHASHADOW, 0 },		// test light on a per-pixel basis
	{"hint",		0,	SURF_HINT,		0 },		// use as a primary splitter

	// server attributes
	{"slick",		0,	SURF_SLICK,		0 },
	{"noimpact",	0,	SURF_NOIMPACT,	0 },		// don't make impact explosions or marks
	{"nomarks",		0,	SURF_NOMARKS,	0 },		// don't make impact marks, but still explode
	{"ladder",		0,	SURF_LADDER,	0 },
	{"nodamage",	0,	SURF_NODAMAGE,	0 },
	{"metalsteps",	0,	SURF_METALSTEPS,0 },
	{"flesh",		0,	SURF_FLESH,		0 },
	{"nosteps",		0,	SURF_NOSTEPS,	0 },

	// drawsurf attributes
	{"nodraw",		0,	SURF_NODRAW,	0 },	// don't generate a drawsurface (or a lightmap)
	{"pointlight",	0,	SURF_POINTLIGHT, 0 },	// sample lighting at vertexes
	{"nolightmap",	0,	SURF_NOLIGHTMAP,0 },	// don't generate a lightmap
	{"nodlight",	0,	SURF_NODLIGHT, 0 },		// don't ever add dynamic lights
	{"dust",		0,	SURF_DUST, 0}			// leave a dust trail when walking on this surface
};


/*
===============
ParseSurfaceParm

surfaceparm <name>
===============
*/
static void ParseSurfaceParm( const char **text ) {
	const char	*token;
	int		numInfoParms = ARRAY_LEN( infoParms );
	int		i;

	token = COM_ParseExt( text, qfalse );
	for ( i = 0 ; i < numInfoParms ; i++ ) {
		if ( !Q_stricmp( token, infoParms[i].name ) ) {
			shader.surfaceFlags |= infoParms[i].surfaceFlags;
			shader.contentFlags |= infoParms[i].contents;
#if 0
			if ( infoParms[i].clearSolid ) {
				si->contents &= ~CONTENTS_SOLID;
			}
#endif
			break;
		}
	}
}


typedef enum {
	res_invalid = -1,
	res_false = 0,
	res_true = 1
} resultType;

typedef enum {
	brIF,
	brELIF,
	brELSE
} branchType;

typedef enum {
	maskOR,
	maskAND
} resultMask;


static void derefVariable( const char *name, char *buf, int size )
{
	if ( !Q_stricmp( name, "vid_width" ) ) {
		Com_sprintf( buf, size, "%i", glConfig.vidWidth );
		return;
	}
	if ( !Q_stricmp( name, "vid_height" ) ) {
		Com_sprintf( buf, size, "%i", glConfig.vidHeight );
		return;
	}
	ri.Cvar_VariableStringBuffer( name, buf, size );
}


/*
===============
ParseCondition

if ( $cvar|<integer value> [<condition> $cvar|<integer value> [ [ || .. ] && .. ] ] )
{ shader stage }
[ else
{ shader stage } ]
===============
*/
static qboolean ParseCondition( const char **text, resultType *res )
{
	char lval_str[ MAX_CVAR_VALUE_STRING ];
	char rval_str[ MAX_CVAR_VALUE_STRING ];
	tokenType_t lval_type;
	tokenType_t rval_type;
	const char *token;
	tokenType_t op;
	resultMask	rm;
	qboolean	str;
	int r, r0;

	r = 0;			// resulting value
	rm = maskOR;	// default mask

	for ( ;; )
	{
		rval_str[0] = '\0';
		rval_type = TK_GENEGIC;

		// expect l-value at least
		token = COM_ParseComplex( text, qfalse );
		if ( token[0] == '\0' ) {
			ri.Printf( PRINT_WARNING, "WARNING: expecting lvalue for condition in shader %s\n", shader.name );
			return qfalse;
		}

		Q_strncpyz( lval_str, token, sizeof( lval_str ) );
		lval_type = com_tokentype;

		// get operator
		token = COM_ParseComplex( text, qfalse );
		if ( com_tokentype >= TK_EQ && com_tokentype <= TK_LTE )
		{
			op = com_tokentype;

			// expect r-value
			token = COM_ParseComplex( text, qfalse );
			if ( token[0] == '\0' ) {
				ri.Printf( PRINT_WARNING, "WARNING: expecting rvalue for condition in shader %s\n", shader.name );
				return qfalse;
			}

			Q_strncpyz( rval_str, token, sizeof( rval_str ) );
			rval_type = com_tokentype;

			// read next token, expect '||', '&&' or ')', allow newlines
			/*token =*/ COM_ParseComplex( text, qtrue );
		}
		else if ( com_tokentype == TK_SCOPE_CLOSE || com_tokentype == TK_OR || com_tokentype == TK_AND )
		{
			// no r-value, assume 'not zero' comparison
			op = TK_NEQ;
		}
		else
		{
			ri.Printf( PRINT_WARNING, "WARNING: unexpected operator '%s' for comparison in shader %s\n", token, shader.name );
			return qfalse;
		}

		str = qfalse;

		if ( lval_type == TK_QUOTED ) {
			str = qtrue;
		} else {
			// dereference l-value
			if ( lval_str[0] == '$' ) {
				derefVariable( lval_str + 1, lval_str, sizeof( lval_str ) );
			}
		}

		if ( rval_type == TK_QUOTED ) {
			str = qtrue;
		} else {
			// dereference r-value
			if ( rval_str[0] == '$' ) {
				derefVariable( rval_str + 1, rval_str, sizeof( rval_str ) );
			}
		}

		// evaluate expression
		if ( str ) {
			// string comparison
			switch ( op ) {
				case TK_EQ:  r0 = strcmp( lval_str, rval_str ) == 0; break;
				case TK_NEQ: r0 = strcmp( lval_str, rval_str ) != 0; break;
				case TK_GT:  r0 = strcmp( lval_str, rval_str ) >  0; break;
				case TK_GTE: r0 = strcmp( lval_str, rval_str ) >= 0; break;
				case TK_LT:  r0 = strcmp( lval_str, rval_str ) <  0; break;
				case TK_LTE: r0 = strcmp( lval_str, rval_str ) <= 0; break;
				default:     r0 = 0; break;
			}
		} else {
			// integer comparison
			int lval = atoi( lval_str );
			int rval = atoi( rval_str );
			switch ( op ) {
				case TK_EQ:  r0 = ( lval == rval ); break;
				case TK_NEQ: r0 = ( lval != rval ); break;
				case TK_GT:  r0 = ( lval >  rval ); break;
				case TK_GTE: r0 = ( lval >= rval ); break;
				case TK_LT:  r0 = ( lval <  rval ); break;
				case TK_LTE: r0 = ( lval <= rval ); break;
				default:     r0 = 0; break;
			}
		}

		if ( rm == maskOR )
			r |= r0;
		else
			r &= r0;

		if ( com_tokentype == TK_OR ) {
			rm = maskOR;
			continue;
		}

		if ( com_tokentype == TK_AND ) {
			rm = maskAND;
			continue;
		}

		if ( com_tokentype != TK_SCOPE_CLOSE ) {
			ri.Printf( PRINT_WARNING, "WARNING: expecting ')' in shader %s\n", shader.name );
			return qfalse;
		}

		break;
	}

	if ( res )
		*res = r ? res_true : res_false;

	return qtrue;
}


/*
=================
FinishStage
=================
*/
static void FinishStage( shaderStage_t *stage )
{
	int i, n;

	if ( !tr.mergeLightmaps ) {
		return;
	}

	for ( i = 0; i < ARRAY_LEN( stage->bundle ); i++ ) {
		textureBundle_t *bundle = &stage->bundle[i];
		// offset lightmap coordinates
		if ( bundle->lightmap >= LIGHTMAP_INDEX_OFFSET ) {
			if ( bundle->tcGen == TCGEN_LIGHTMAP ) {
				texModInfo_t *tmi = &bundle->texMods[bundle->numTexMods];
				float x, y;
				const int lightmapIndex = R_GetLightmapCoords( bundle->lightmap - LIGHTMAP_INDEX_OFFSET, &x, &y );
				// rescale tcMod transform
				for ( n = 0; n < bundle->numTexMods; n++ ) {
					tmi = &bundle->texMods[n];
					if ( tmi->type == TMOD_TRANSFORM ) {
						tmi->translate[0] *= tr.lightmapScale[0];
						tmi->translate[1] *= tr.lightmapScale[1];
					}
				}
				// a shader-supplied *lightmapN can name a page that this map
				// does not have; R_GetLightmapCoords() does not bound its result
				if ( tr.lightmaps != NULL && lightmapIndex >= 0 && lightmapIndex < tr.numLightmaps ) {
					bundle->image[0] = tr.lightmaps[lightmapIndex];
				} else {
					bundle->image[0] = tr.whiteImage;
				}
				tmi->type = TMOD_OFFSET;
				tmi->offset[0] = x - tr.lightmapOffset[0];
				tmi->offset[1] = y - tr.lightmapOffset[1];
				bundle->numTexMods++;
			}
			continue;
		}
		// adjust texture coordinates to map on proper lightmap
		if ( bundle->lightmap == LIGHTMAP_INDEX_SHADER ) {
			if ( bundle->tcGen != TCGEN_LIGHTMAP ) {
				texModInfo_t *tmi = &bundle->texMods[bundle->numTexMods];
				tmi->type = TMOD_SCALE_OFFSET;
				tmi->scale[0] = tr.lightmapScale[0];
				tmi->scale[1] = tr.lightmapScale[1];
				tmi->offset[0] = tr.lightmapOffset[0];
				tmi->offset[1] = tr.lightmapOffset[1];
				bundle->numTexMods++;
			} else {
				for ( n = 0; n < bundle->numTexMods; n++ ) {
					texModInfo_t *tmi = &bundle->texMods[n];
					if ( tmi->type == TMOD_TRANSFORM ) {
						tmi->translate[0] *= tr.lightmapScale[0];
						tmi->translate[1] *= tr.lightmapScale[1];
					} else {
						// TODO: correct other transformations?
					}
				}
			}
			continue;
		}
		// revert lightmap texcoord correction if needed
		if ( bundle->lightmap == LIGHTMAP_INDEX_NONE ) {
			if ( bundle->tcGen == TCGEN_LIGHTMAP && shader.lightmapIndex >= 0 ) {
				texModInfo_t *tmi;
				for ( n = bundle->numTexMods; n > 0; --n ) {
					bundle->texMods[n] = bundle->texMods[n - 1];
				}
				tmi = &bundle->texMods[0];
				tmi->type = TMOD_OFFSET_SCALE;
				tmi->offset[0] = -tr.lightmapOffset[0];
				tmi->offset[1] = -tr.lightmapOffset[1];
				tmi->scale[0] = 1.0f / tr.lightmapScale[0];
				tmi->scale[1] = 1.0f / tr.lightmapScale[1];
				bundle->numTexMods++;
			}
		}
	}
}


// colour, intensity, degrees and elevation, as q3map_sun writes them
static qboolean SkySunFromParms( const float parms[6], vec3_t sunColor,
	vec3_t sunDirection, vec3_t sunLight, float *sunIntensity )
{
	vec3_t color;
	float intensity;
	float yaw;
	float elevation;
	float yawRadians;
	float elevationRadians;
	float maxColor;

	VectorCopy( parms, color );
	intensity = parms[3];
	yaw = parms[4];
	elevation = parms[5];

	maxColor = MAX( color[0], MAX( color[1], color[2] ) );
	if ( maxColor <= 0.0f || intensity <= 0.0f ) {
		return qfalse;
	}
	VectorScale( color, 1.0f / maxColor, color );
	color[0] = Com_Clamp( 0.0f, 1.0f, color[0] );
	color[1] = Com_Clamp( 0.0f, 1.0f, color[1] );
	color[2] = Com_Clamp( 0.0f, 1.0f, color[2] );

	VectorCopy( color, sunColor );
	*sunIntensity = intensity;
	VectorScale( color, intensity, sunLight );

	yawRadians = yaw / 180.0f * M_PI;
	elevationRadians = elevation / 180.0f * M_PI;
	sunDirection[0] = cos( yawRadians ) * cos( elevationRadians );
	sunDirection[1] = sin( yawRadians ) * cos( elevationRadians );
	sunDirection[2] = sin( elevationRadians );
	VectorNormalize( sunDirection );
	return qtrue;
}

static qboolean ParseSkySunParms( const char **text, vec3_t sunColor,
	vec3_t sunDirection, vec3_t sunLight, float *sunIntensity )
{
	const char *token;
	float parms[6];
	int i;

	for ( i = 0; i < 6; i++ ) {
		token = COM_ParseExt( text, qfalse );
		if ( !token[0] ) {
			return qfalse;
		}
		parms[i] = Q_atof( token );
	}
	return SkySunFromParms( parms, sunColor, sunDirection, sunLight, sunIntensity );
}

static void ParseQ3MapSurfaceLight( const char **text )
{
	const char *token;
	float value;

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		return;
	}

	value = Q_atof( token );
	if ( value > 0.0f ) {
		shader.surfaceLightValid = qtrue;
		shader.surfaceLight = value;
	}
}

/*
q3map_backsplash <percent> <distance>: the point light the map compilers put
in front of this shader's area lights (rt/rt_lights.c). Values the compilers
could not have meant (not finite, out of any sane range) leave their default.
*/
static void ParseQ3MapBacksplash( const char **text )
{
	const char *token;
	float percent, distance;

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		return;
	}
	percent = Q_atof( token );
	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		return;
	}
	distance = Q_atof( token );
	if ( !( percent >= 0.0f && percent <= 1000.0f ) || !( distance >= -65536.0f && distance <= 65536.0f ) ) {
		return;
	}
	shader.rtBacksplashValid = qtrue;
	shader.rtBacksplashFraction = percent * 0.01f;
	shader.rtBacksplashDistance = distance;
}

static void ParseQ3MapLightSubdivide( const char **text )
{
	const char *token;
	float value;

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		return;
	}

	value = Q_atof( token );
	if ( value > 0.0f ) {
		shader.surfaceLightSubdivide = value;
	}
}

static void ParseQ3MapLightRGB( const char **text )
{
	vec3_t color;
	float maxColor;
	const char *cursor = *text;
	const char *token = COM_ParseExt( &cursor, qfalse );
	const qboolean parenthesized = !strcmp( token, "(" );
	int i;

	// Compiler-light metadata occurs as either a bare RGB triple or a tuple.
	// Parse transactionally so malformed input cannot consume the next stage.
	for ( i = 0; i < 3; ++i ) {
		char *end;
		double value;
		if ( i || parenthesized ) {
			token = COM_ParseExt( &cursor, qfalse );
		}
		value = strtod( token, &end );
		if ( end == token || *end || !( value >= -FLT_MAX && value <= FLT_MAX ) ) {
			ri.Printf( PRINT_WARNING, "WARNING: invalid q3map_lightRGB in shader '%s'\n", shader.name );
			return;
		}
		color[i] = (float)value;
	}
	if ( parenthesized && strcmp( COM_ParseExt( &cursor, qfalse ), ")" ) ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing q3map_lightRGB parenthesis in shader '%s'\n", shader.name );
		return;
	}
	*text = cursor;

	maxColor = MAX( color[0], MAX( color[1], color[2] ) );
	if ( maxColor <= 0.0f ) {
		return;
	}
	if ( maxColor > 1.0f ) {
		VectorScale( color, 1.0f / maxColor, color );
	}

	shader.surfaceLightColor[0] = Com_Clamp( 0.0f, 1.0f, color[0] );
	shader.surfaceLightColor[1] = Com_Clamp( 0.0f, 1.0f, color[1] );
	shader.surfaceLightColor[2] = Com_Clamp( 0.0f, 1.0f, color[2] );
	shader.surfaceLightColorValid = qtrue;
}

static void ParseQ3MapLightImage( const char **text )
{
	const char *token;
	vec3_t color;
	float maxColor;

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		return;
	}
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	Q_strncpyz( rtLightImage, token, sizeof( rtLightImage ) );
#endif

	if ( !R_ImageAverageColor( token, color ) ) {
		ri.Printf( PRINT_DEVELOPER,
			"WARNING: q3map_lightImage '%s' could not be loaded in shader '%s'\n",
			token, shader.name );
		return;
	}

	maxColor = MAX( color[0], MAX( color[1], color[2] ) );
	if ( maxColor <= 0.0f ) {
		return;
	}

	VectorCopy( color, shader.surfaceLightImageColor );
	shader.surfaceLightImageColorValid = qtrue;
}


/*
=================
ParseShader

The current text pointer is at the explicit text definition of the
shader.  Parse it into the global shader variable.  Later functions
will optimize it.
=================
*/
#include "../renderercommon/tr_rtcw_shader_fog.h"

static qboolean ParseShader( const char **text )
{
	resultType res;
	branchType branch;
	const char *token;
	int numStages;
	int rtcwFogDirective;
	qboolean skySunValid;
	vec3_t skySunColor = { 0.0f, 0.0f, 0.0f };
	vec3_t skySunDirection = { 0.0f, 0.0f, 0.0f };
	vec3_t skySunLight = { 0.0f, 0.0f, 0.0f };
	float skySunIntensity;
	float skySunDeviance;
	int skySunSamples;
	qboolean skySunExtended;
	int aliceIfDepth;

	numStages = 0;
	skySunValid = qfalse;
	skySunIntensity = 0.0f;
	skySunDeviance = 0.0f;
	skySunSamples = 1;
	skySunExtended = qfalse;
	aliceIfDepth = 0;
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	rtEditorImage[0] = '\0';
	rtLightImage[0] = '\0';
#endif

	s_extendedShader = (*text >= s_extensionOffset);

	token = COM_ParseExt( text, qtrue );
	if ( token[0] != '{' )
	{
		ri.Printf( PRINT_WARNING, "WARNING: expecting '{', found '%s' instead in shader '%s'\n", token, shader.name );
		return qfalse;
	}

	res = res_invalid;

	while ( 1 )
	{
		//token = COM_ParseExt( text, qtrue );
		token = COM_ParseComplex( text, qtrue );
		if ( !token[0] )
		{
			ri.Printf( PRINT_WARNING, "WARNING: no concluding '}' in shader %s\n", shader.name );
			return qfalse;
		}
		rtcwFogDirective = R_Q3IHVSkyDirective( token, text );
		if ( rtcwFogDirective < 0 ) {
			ri.Printf( PRINT_WARNING, "WARNING: invalid Q3 IHV sky directive in shader %s\n", shader.name );
			return qfalse;
		}
		if ( rtcwFogDirective ) continue;
		rtcwFogDirective = R_Q3IHVFogDirective( token, text );
		if ( rtcwFogDirective < 0 ) {
			ri.Printf( PRINT_WARNING, "WARNING: invalid Q3 IHV fog directive in shader %s\n", shader.name );
			return qfalse;
		}
		if ( rtcwFogDirective ) continue;
		if ( R_Q3TestFogDirective( token, text ) ) continue;
		rtcwFogDirective = R_RTCWShaderFogDirective( token, text );
		if ( rtcwFogDirective < 0 ) {
			ri.Printf( PRINT_WARNING, "WARNING: invalid RTCW fog directive in shader %s\n", shader.name );
			return qfalse;
		}
		if ( rtcwFogDirective ) continue;
		rtcwFogDirective = FnRTCWWorldShaderDirective( ri.gameId, token, text, &shader.rtcwWorld );
		if ( rtcwFogDirective < 0 ) {
			ri.Printf( PRINT_WARNING, "WARNING: invalid RTCW world directive in shader %s\n", shader.name );
			return qfalse;
		}
		if ( rtcwFogDirective ) continue;
		// American McGee's Alice's general keywords and `if`/`endif`
		if ( R_JKAShaderNoTCDirective( token, &shader.jkaNoTC ) ) continue;
		rtcwFogDirective = R_AliceShaderDirective( token, text, &aliceIfDepth, s_extendedShader ? qtrue : qfalse );
		if ( rtcwFogDirective < 0 ) {
			return qfalse;
		}
		if ( rtcwFogDirective ) continue;
		// end of shader definition
		if ( token[0] == '}' )
		{
			break;
		}
		// stage definition
		else if ( token[0] == '{' )
		{
			if ( numStages >= MAX_SHADER_STAGES ) {
				ri.Printf( PRINT_WARNING, "WARNING: too many stages in shader %s (max is %i)\n", shader.name, MAX_SHADER_STAGES );
				return qfalse;
			}

			if ( !ParseStage( &stages[numStages], text ) )
			{
				return qfalse;
			}

			FinishStage( &stages[numStages] );
			numStages++;
			continue;
		}
		// skip stuff that only the QuakeEdRadient needs
		else if ( !Q_stricmpn( token, "qer", 3 ) ) {
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
			// q3map colours a surface light from the editor image when no
			// q3map_lightImage is given (q3map/shaders.c LoadShaderImage)
			if ( !Q_stricmp( token, "qer_editorimage" ) ) {
				token = COM_ParseExt( text, qfalse );
				Q_strncpyz( rtEditorImage, token, sizeof( rtEditorImage ) );
			}
#endif
			SkipRestOfLine( text );
			continue;
		}
		// the Jedi games' sun and q3map_sun: six words, the rest of the line
		// left to this loop (tr_jka_shader.h)
		else if ( R_JediSunKeyword( token ) ) {
			float sunParms[6];
			R_JediSunParms( text, sunParms );
			if ( SkySunFromParms( sunParms, skySunColor,
				skySunDirection, skySunLight, &skySunIntensity ) ) {
				skySunValid = qtrue;
				skySunDeviance = 0.0f;
				skySunSamples = 1;
				skySunExtended = qfalse;
			}
			continue;
		}
		// the Jedi games' lightColor ( r g b ) (tr_jka_shader.h)
		else if ( R_JediLightColorKeyword( token ) ) {
			vec3_t lightColor;
			if ( ri.gameId != COM_GAME_JK2_MP ) {
				SkipRestOfLine( text );
			} else if ( !ParseVector( text, 3, lightColor ) ) {
				return qfalse;
			}
			continue;
		}
		// sun parms
		else if ( !Q_stricmp( token, "q3map_sun" ) ||
			!Q_stricmp( token, "q3map_sunExt" ) ||
			!Q_stricmp( token, "q3map_sunExt2" ) ) {
			const qboolean extended = !Q_stricmp( token, "q3map_sunExt" ) ? qtrue : qfalse;
			if ( ParseSkySunParms( text, skySunColor,
				skySunDirection, skySunLight, &skySunIntensity ) ) {
				skySunValid = qtrue;
				// q3map2's extended sun spreads it over an angular deviance
				// (degrees) in as many samples (shaders.c, CreateSunLight)
				skySunDeviance = 0.0f;
				skySunSamples = 1;
				skySunExtended = extended;
				if ( extended ) {
					token = COM_ParseExt( text, qfalse );
					if ( token[0] ) {
						skySunDeviance = Q_atof( token );
						token = COM_ParseExt( text, qfalse );
						skySunSamples = token[0] ? atoi( token ) : 0;
					}
				}
			}
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "deformVertexes" ) ) {
			ParseDeform( text );
			continue;
		}
		else if ( !Q_stricmp( token, "tesssize" ) ) {
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "clampTime" ) ) {
			token = COM_ParseExt( text, qfalse );
			if ( token[0] ) {
				shader.clampTime = Q_atof( token );
			}
		}
		else if ( !Q_stricmp( token, "q3map_depthFade" ) ) {
			ParseDepthFade( text );
			continue;
		}
		else if ( !Q_stricmp( token, "q3map_surfaceLight" ) ) {
			ParseQ3MapSurfaceLight( text );
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "q3map_lightSubdivide" ) ) {
			ParseQ3MapLightSubdivide( text );
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "q3map_backsplash" ) ) {
			ParseQ3MapBacksplash( text );
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "q3map_lightRGB" ) ||
			!Q_stricmp( token, "q3map_lightColor" ) ) {
			ParseQ3MapLightRGB( text );
			SkipRestOfLine( text );
			continue;
		}
		else if ( !Q_stricmp( token, "q3map_lightImage" ) ) {
			ParseQ3MapLightImage( text );
			SkipRestOfLine( text );
			continue;
		}
		// q3map2's sky light: q3map_skyLight <value> <iterations>, a negative
		// value none and at least two iterations (shaders.c)
		else if ( !Q_stricmp( token, "q3map_skyLight" ) ) {
			token = COM_ParseExt( text, qfalse );
			shader.rtSkyLightValue = MAX( Q_atof( token ), 0.0f );
			token = COM_ParseExt( text, qfalse );
			shader.rtSkyLightIterations = MAX( atoi( token ), 2 );
			SkipRestOfLine( text );
			continue;
		}
		// skip stuff that only the q3map needs
		else if ( !Q_stricmpn( token, "q3map", 5 ) ) {
			SkipRestOfLine( text );
			continue;
		}
		// skip stuff that only q3map or the server needs
		else if ( !Q_stricmp( token, "surfaceParm" ) ) {
			ParseSurfaceParm( text );
			continue;
		}
		else if ( ri.gameId == COM_GAME_RTCW_SP && !Q_stricmp( token, "picmip2" ) ) {
			shader.rtcwCharacterMip = 1;
			if ( shader.rtcwPicMipFiltered ) shader.noPicMip = 0;
			shader.rtcwPicMipFiltered = 0;
			continue;
		}
		else if ( R_RTCWShaderCompressionDirective( token, &shader.rtcwCompression ) ) {
			continue;
		}
		// no mip maps
		else if ( !Q_stricmp( token, "nomipmaps" ) ||
			( ( ri.gameId == COM_GAME_RTCW_MP || ri.gameId == COM_GAME_WOLFET ) && !Q_stricmp( token, "nomipmap" ) ) )
		{
			shader.noMipMaps = 1;
			shader.noPicMip = 1;
			shader.rtcwPicMipFiltered = 0;
			continue;
		}
		// no picmip adjustment
		else if ( !Q_stricmp( token, "nopicmip" ) )
		{
			shader.noPicMip = 1;
			shader.rtcwPicMipFiltered = 0;
			continue;
		}
		else if ( !Q_stricmp( token, "novlcollapse" ) )
		{
			shader.noVLcollapse = 1;
			continue;
		}
		// polygonOffset
		else if ( !Q_stricmp( token, "polygonOffset" ) )
		{
			shader.polygonOffset = qtrue;
			continue;
		}
		// entityMergable, allowing sprite surfaces from multiple entities
		// to be merged into one batch.  This is a savings for smoke
		// puffs and blood, but can't be used for anything where the
		// shader calcs (not the surface function) reference the entity color or scroll
		else if ( !Q_stricmp( token, "entityMergable" ) )
		{
			shader.entityMergable = qtrue;
			continue;
		}
		// fogParms
		else if ( !Q_stricmp( token, "fogParms" ) )
		{
			int ihv = R_Q3IHVFogParms( text );
			if ( ihv < 0 ) {
				ri.Printf( PRINT_WARNING, "WARNING: invalid Q3 IHV fogParms in shader %s\n", shader.name );
				return qfalse;
			}
			if ( ihv ) continue;
			if ( R_Q3TestFogParms( text ) ) continue;
			Com_Memset( &shader.fogParms.ihv, 0, sizeof( shader.fogParms.ihv ) );
			if ( !ParseVector( text, 3, shader.fogParms.color ) ) {
				return qfalse;
			}

			token = COM_ParseExt( text, qfalse );
			if ( !token[0] )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing parm for 'fogParms' keyword in shader '%s'\n", shader.name );
				continue;
			}
			shader.fogParms.depthForOpaque = Q_atof( token );

			// skip any old gradient directions
			SkipRestOfLine( text );
			continue;
		}
		// portal
		else if ( !Q_stricmp( token, "portal" ) )
		{
			shader.sort = SS_PORTAL;
			continue;
		}
		// skyparms <cloudheight> <outerbox> <innerbox>
		else if ( !Q_stricmp( token, "skyparms" ) )
		{
			ParseSkyParms( text );
			if ( r_neatsky->integer ) {
				shader.noPicMip = 1;
				shader.noMipMaps = 1;
			}
			continue;
		}
		// light <value> determines flaring in q3map, not needed here
		else if ( !Q_stricmp(token, "light") )
		{
			COM_ParseExt( text, qfalse );
			continue;
		}
		// cull <face>
		else if ( !Q_stricmp( token, "cull") )
		{
			token = COM_ParseExt( text, qfalse );
			if ( token[0] == 0 )
			{
				ri.Printf( PRINT_WARNING, "WARNING: missing cull parms in shader '%s'\n", shader.name );
				continue;
			}

			if ( !Q_stricmp( token, "none" ) || !Q_stricmp( token, "twosided" ) || !Q_stricmp( token, "disable" ) )
			{
				shader.cullType = CT_TWO_SIDED;
			}
			else if ( !Q_stricmp( token, "back" ) || !Q_stricmp( token, "backside" ) || !Q_stricmp( token, "backsided" ) )
			{
				shader.cullType = CT_BACK_SIDED;
			}
			// Medal of Honor's foliage scripts spell out the default as the
			// Quake III shader manual names it, `cull front`, on its
			// "*_backculled" hedgerows (Pak0 scripts/misc_outside.shader and
			// wilderness.shader). Quake III and OpenMoHAA warn and keep
			// front-sided culling, which this keeps without the warning.
			else if ( ri.gameId == COM_GAME_MOHAA && !Q_stricmp( token, "front" ) )
			{
				shader.cullType = CT_FRONT_SIDED;
			}
			else
			{
				ri.Printf( PRINT_WARNING, "WARNING: invalid cull parm '%s' in shader '%s'\n", token, shader.name );
			}
			continue;
		}
		// Enemy Territory: implicitMap / implicitMask / implicitBlend <image>
		else if ( ri.gameId == COM_GAME_WOLFET && !Q_stricmpn( token, "implicit", 8 ) )
		{
			R_WolfETImplicitDirective( token, text );
			continue;
		}
		// distancecull <opaque distance> <transparent distance> <alpha threshold>
		else if ( ri.gameId == COM_GAME_WOLFET && !Q_stricmp( token, "distancecull" ) )
		{
			int value;
			for ( value = 0; value < 3; value++ ) {
				token = COM_ParseExt( text, qfalse );
				if ( !token[0] ) {
					ri.Printf( PRINT_WARNING, "WARNING: missing distancecull parms in shader '%s'\n", shader.name );
				} else {
					shader.wolfetDistanceCull[value] = Q_atof( token );
				}
			}
			FnWolfET_DistanceCullFinish( shader.wolfetDistanceCull );
			continue;
		}
		// sort
		else if ( !Q_stricmp( token, "sort" ) )
		{
			ParseSort( text );
			continue;
		}
		// American McGee's Alice: how a sprite drawn with this shader faces
		// (retail's parser at 0x0048cb82 also resets its scale to one) and how
		// large it is against its image
		else if ( R_AliceShaderDialect() && !Q_stricmp( token, "spritegen" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] ) {
				ri.Printf( PRINT_WARNING, "WARNING: missing spritegen parm in shader '%s'\n", shader.name );
				continue;
			}
			if ( !Q_stricmp( token, "parallel" ) ) {
				shader.aliceSpriteGen = ALICE_SPRITEGEN_PARALLEL;
			} else if ( !Q_stricmp( token, "parallel_oriented" ) ) {
				shader.aliceSpriteGen = ALICE_SPRITEGEN_PARALLEL_ORIENTED;
			} else if ( !Q_stricmp( token, "parallel_upright" ) ) {
				shader.aliceSpriteGen = ALICE_SPRITEGEN_PARALLEL_UPRIGHT;
			} else if ( !Q_stricmp( token, "oriented" ) ) {
				shader.aliceSpriteGen = ALICE_SPRITEGEN_ORIENTED;
			} else {
				ri.Printf( PRINT_WARNING, "WARNING: invalid spritegen parm '%s' in shader '%s'\n", token, shader.name );
			}
			shader.aliceSpriteScale = 1.0f;
			continue;
		}
		else if ( R_AliceShaderDialect() && !Q_stricmp( token, "spritescale" ) )
		{
			token = COM_ParseExt( text, qfalse );
			if ( !token[0] ) {
				ri.Printf( PRINT_WARNING, "WARNING: missing spritescale parm in shader '%s'\n", shader.name );
				continue;
			}
			shader.aliceSpriteScale = Q_atof( token );
			continue;
		}
		// conditional stage definition
		else if ( ( !Q_stricmp( token, "if" ) || !Q_stricmp( token, "else" ) || !Q_stricmp( token, "elif" ) ) && s_extendedShader )
		{
			if ( Q_stricmp( token, "if" ) == 0 ) {
				branch = brIF;
			} else {
				if ( res == res_invalid  ) {
					// we don't have any previous 'if' statements
					ri.Printf( PRINT_WARNING, "WARNING: unexpected '%s' in '%s'\n", token, shader.name );
					return qfalse;
				}
				if ( Q_stricmp( token, "else" ) == 0 )
					branch = brELSE;
				else
					branch = brELIF;
			}

			if ( branch != brELSE ) { // we can set/update result
				token = COM_ParseComplex( text, qfalse );
				if ( com_tokentype != TK_SCOPE_OPEN ) {
					ri.Printf( PRINT_WARNING, "WARNING: expecting '(' in '%s'\n", shader.name );
					return qfalse;
				}
				if ( !ParseCondition( text, (branch == brIF || res == res_true) ? &res : NULL ) ) {
					ri.Printf( PRINT_WARNING, "WARNING: error parsing condition in '%s'\n", shader.name );
					return qfalse;
				}
			}

			if ( res == res_false )	{
				// skip next stage or keyword until newline
				token = COM_ParseExt( text, qtrue );
				if ( token[0] == '{' )
					SkipBracedSection( text, 1 /* depth */ );
				else
					SkipRestOfLine( text );
			} else {
				// parse next tokens as usual
			}

			if ( branch == brELSE )
				res = res_invalid; // finalize branch
			else
				res ^= 1; // or toggle for possible "elif" / "else" statements

			continue;
		}
		else
		{
			ri.Printf( PRINT_WARNING, "WARNING: unknown general shader parameter '%s' in '%s'\n", token, shader.name );
			return qfalse;
		}
	}

	if ( numStages == 0 && R_Q3TestStagelessSky( shader.surfaceFlags, shader.isSky ) ) {
		const char *black = R_Q3TestBlackStage;
		if ( ParseStage( &stages[0], &black ) ) {
			FinishStage( &stages[0] );
			numStages = 1;
		}
	}

	//
	// ignore shaders that don't have any stages, unless it is a sky or fog
	//
	if ( numStages == 0 && !shader.isSky && !(shader.contentFlags & CONTENTS_FOG ) && !s_wolfetImplicitMap[0] ) {
		// the IHV Test then reads the name as an image (tr_q3_ihv_stageless.h)
		R_Q3IHVStagelessImage();
		return qfalse;
	}

	shader.explicitlyDefined = qtrue;

	if ( shader.isSky && skySunValid ) {
		shader.skySunValid = qtrue;
		VectorCopy( skySunColor, shader.skySunColor );
		VectorCopy( skySunDirection, shader.skySunDirection );
		VectorCopy( skySunLight, shader.skySunLight );
		shader.skySunIntensity = skySunIntensity;
	}
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	if ( skySunValid ) {
		shader.rtSunValid = qtrue;
		VectorCopy( skySunColor, shader.rtSunColor );
		VectorCopy( skySunDirection, shader.rtSunDirection );
		shader.rtSunIntensity = skySunIntensity;
		shader.rtSunDeviance = skySunDeviance;
		shader.rtSunSamples = skySunSamples;
		shader.rtSunExtended = skySunExtended;
	}
#endif

	return qtrue;
}

/*
========================================================================================

SHADER OPTIMIZATION AND FOGGING

========================================================================================
*/

/*
===================
ComputeStageIteratorFunc

See if we can use on of the simple fastpath stage functions,
otherwise set to the generic stage function
===================
*/
static void ComputeStageIteratorFunc( void )
{
	//
	// see if this should go into the sky path
	//
	if ( shader.isSky )
	{
		shader.optimalStageIteratorFunc = RB_StageIteratorSky;
	}
	else
	{
		shader.optimalStageIteratorFunc = RB_StageIteratorGeneric;
	}
}


#define TEST
#define TEST_A

typedef struct {
	int		blendA;
	int		blendB;

	int		multitextureEnv;
	int		multitextureBlend;
} collapse_t;

static const collapse_t collapse[] = {
	{ 0, GLS_DSTBLEND_SRC_COLOR | GLS_SRCBLEND_ZERO,
		GL_MODULATE, 0 },

	{ 0, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR,
		GL_MODULATE, 0 },

	{ GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR,
		GL_MODULATE, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR },

	{ GLS_DSTBLEND_SRC_COLOR | GLS_SRCBLEND_ZERO, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR,
		GL_MODULATE, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR },

	{ GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR, GLS_DSTBLEND_SRC_COLOR | GLS_SRCBLEND_ZERO,
		GL_MODULATE, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR },

	{ GLS_DSTBLEND_SRC_COLOR | GLS_SRCBLEND_ZERO, GLS_DSTBLEND_SRC_COLOR | GLS_SRCBLEND_ZERO,
		GL_MODULATE, GLS_DSTBLEND_ZERO | GLS_SRCBLEND_DST_COLOR },

	{ 0, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE,
		GL_ADD, 0 },

	{ GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE,
		GL_ADD, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE },

	{ GLS_DSTBLEND_ONE | GLS_SRCBLEND_SRC_ALPHA, GLS_DSTBLEND_ONE | GLS_SRCBLEND_SRC_ALPHA,
		GL_BLEND_ALPHA, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE},

	{ GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA,
		GL_BLEND_ONE_MINUS_ALPHA, GLS_DSTBLEND_ONE | GLS_SRCBLEND_ONE},

	{ 0, GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_SRCBLEND_SRC_ALPHA,
		GL_BLEND_MIX_ALPHA, 0},

	{ 0, GLS_DSTBLEND_SRC_ALPHA | GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA,
		GL_BLEND_MIX_ONE_MINUS_ALPHA, 0},

	{ 0, GLS_DSTBLEND_SRC_ALPHA | GLS_SRCBLEND_DST_COLOR,
		GL_BLEND_DST_COLOR_SRC_ALPHA, 0},

#if 0
	{ 0, GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_SRCBLEND_SRC_ALPHA,
		GL_DECAL, 0 },
#endif
	{ -1, 0, 0, 0 }
};


/*
================
CollapseMultitexture

Attempt to combine two stages into a single multitexture stage
FIXME: I think modulated add + modulated add collapses incorrectly
=================
*/
static int CollapseMultitexture( unsigned int st0bits, shaderStage_t *st0, shaderStage_t *st1, int num_stages ) {
	int abits, bbits;
	int i, mtEnv;
	textureBundle_t tmpBundle;
	qboolean nonIdenticalColors;
	qboolean swapLightmap;

	if ( R_Q3IHVSeparateSkyStages() ) return 0;

#ifndef USE_VULKAN
	if ( !qglActiveTextureARB ) {
		return 0;
	}
#endif

	if ( shader.rtcwNoFog && st0->rtcwFog != st1->rtcwFog ) return 0;

	if ( !R_AliceStageCollapses( st0 ) || !R_AliceStageCollapses( st1 ) ) return 0;

	// make sure both stages are active
	if ( !st0->active || !st1->active ) {
		return 0;
	}

	// a collapsed pass alpha-tests its first bundle alone (gen_frag.tmpl), so
	// alpha-tested stages (Alice's included) are left to draw separately
	if ( st0->depthFragment || (st0->stateBits & ( GLS_ATEST_BITS | GLS_ALICE_ATEST_BITS )) ) {
		return 0;
	}

#ifndef USE_VULKAN
	// on voodoo2, don't combine different tmus
	if ( glConfig.driverType == GLDRV_VOODOO ) {
		if ( st0->bundle[0].image[0]->TMU ==
			 st1->bundle[0].image[0]->TMU ) {
			return 0;
		}
	}
#endif

	abits = st0bits; // st0->stateBits;
	bbits = st1->stateBits;

	// make sure that both stages have identical state other than blend modes
	if ( ( abits & ~( GLS_BLEND_BITS | GLS_DEPTHMASK_TRUE ) ) !=
		( bbits & ~( GLS_BLEND_BITS | GLS_DEPTHMASK_TRUE ) ) ) {
		return 0;
	}

	abits &= GLS_BLEND_BITS;
	bbits &= GLS_BLEND_BITS;

	// search for a valid multitexture blend function
	for ( i = 0; collapse[i].blendA != -1 ; i++ ) {
		if ( abits == collapse[i].blendA && bbits == collapse[i].blendB ) {
			break;
		}
	}

	// nothing found
	if ( collapse[i].blendA == -1 ) {
		return 0;
	}

	mtEnv = collapse[i].multitextureEnv;

	// GL_ADD is a separate extension
	if ( mtEnv == GL_ADD && !glConfig.textureEnvAddAvailable ) {
		return 0;
	}

#ifdef USE_VULKAN
	if ( mtEnv == GL_ADD && st0->bundle[0].rgbGen != CGEN_IDENTITY ) {
		mtEnv = GL_ADD_NONIDENTITY;
	}

	if ( st0->mtEnv && st0->mtEnv != mtEnv ) {
		// we don't support different blend modes in 3x mode, yet
		return 0;
	}
#else
	// an add collapse can only have identity colors
	if ( mtEnv == GL_ADD && st0->rgbGen != CGEN_IDENTITY ) {
		return 0;
	}
#endif

	nonIdenticalColors = qfalse;

	// make sure waveforms have identical parameters
	if ( ( st0->bundle[0].rgbGen != st1->bundle[0].rgbGen ) || ( st0->bundle[0].alphaGen != st1->bundle[0].alphaGen ) )
	{
		nonIdenticalColors = qtrue;
	}

	if ( st0->bundle[0].rgbGen == CGEN_WAVEFORM )
	{
		if ( memcmp( &st0->bundle[0].rgbWave, &st1->bundle[0].rgbWave, sizeof( stages[0].bundle[0].rgbWave ) ) )
		{
			nonIdenticalColors = qtrue;
		}
	}

	if ( st0->bundle[0].alphaGen == AGEN_WAVEFORM )
	{
		if ( memcmp( &st0->bundle[0].alphaWave, &st1->bundle[0].alphaWave, sizeof( stages[0].bundle[0].alphaWave ) ) )
		{
			nonIdenticalColors = qtrue;
		}
	}

	if ( st0->bundle[0].alphaGen == AGEN_RTCW_NORMALZFADE &&
		( st0->bundle[0].constantColor.rgba[3] != st1->bundle[0].constantColor.rgba[3] ||
		  memcmp( st0->bundle[0].rtcwNormalZBounds, st1->bundle[0].rtcwNormalZBounds, sizeof( st0->bundle[0].rtcwNormalZBounds ) ) ) )
		nonIdenticalColors = qtrue;

	if ( nonIdenticalColors )
	{
#ifdef USE_VULKAN
		switch ( mtEnv )
		{
			case GL_ADD:
			case GL_ADD_NONIDENTITY: mtEnv = GL_BLEND_ADD; break;
			case GL_MODULATE: mtEnv = GL_BLEND_MODULATE; break;
		}
#else
		return 0;
#endif
	}

	switch ( mtEnv ) {
		case GL_MODULATE:
		case GL_ADD:
			swapLightmap = qtrue;
			break;
		default:
			swapLightmap = qfalse;
			break;
	}

	// make sure that lightmaps are in bundle 1
	if ( swapLightmap && st0->bundle[0].lightmap != LIGHTMAP_INDEX_NONE && !st0->mtEnv )
	{
		tmpBundle = st0->bundle[0];
		st0->bundle[0] = st1->bundle[0];
		st0->bundle[1] = tmpBundle;
	}
	else
	{
#ifdef USE_VULKAN
		if ( st0->mtEnv )
			st0->bundle[2] = st1->bundle[0]; // add to third bundle
		else
#endif
			st0->bundle[1] = st1->bundle[0];
	}

#ifdef USE_VULKAN
	if ( st0->mtEnv )
	{
		st0->mtEnv3 = mtEnv;
	}
	else
#endif
	{
		// set the new blend state bits
		st0->stateBits &= ~GLS_BLEND_BITS;
		st0->stateBits |= collapse[i].multitextureBlend;

		st0->mtEnv = mtEnv;
		shader.multitextureEnv = qtrue;
	}

	st0->numTexBundles++;

	//
	// move down subsequent shaders
	//
	if ( num_stages > 2 )
	{
		memmove( st1, st1+1, sizeof( stages[0] ) * ( num_stages - 2 ) );
	}

	Com_Memset( st0 + num_stages - 1, 0, sizeof( stages[0] ) );

#ifdef USE_VULKAN
	if ( vk.maxBoundDescriptorSets >= 8 && num_stages >= 3 && !st0->mtEnv3 )
	{
		if ( mtEnv == GL_BLEND_ONE_MINUS_ALPHA || mtEnv == GL_BLEND_ALPHA || mtEnv == GL_BLEND_MIX_ALPHA || mtEnv == GL_BLEND_MIX_ONE_MINUS_ALPHA || mtEnv == GL_BLEND_DST_COLOR_SRC_ALPHA )
		{
			// pass original state bits so recursive detection will work for these shaders
			return 1 + CollapseMultitexture( st0bits, st0, st1, num_stages - 1 );
		}
		if ( abits == 0 )
		{
			return 1 + CollapseMultitexture( st0->stateBits, st0, st1, num_stages - 1 );
		}
	}
#endif

	return 1;
}


#ifdef USE_PMLIGHT

static int tcmodWeight2( const shaderStage_t* st )
{
	int i;

	for ( i = 0; i < st->bundle[0].numTexMods; i++ ) {
		switch ( st->bundle[0].texMods[i].type ) {
		case TMOD_NONE:
		case TMOD_SCALE:
		case TMOD_TRANSFORM:
		case TMOD_OFFSET:
		case TMOD_SCALE_OFFSET:
		case TMOD_OFFSET_SCALE:
			break;
		default:
			return 0;
		}
	}
	return 1;
}


/*
====================
FindLightingStage

Find proper stage for dlight pass.
Perform it before multitexture collapse for simplification and to preserve all info (e.g. isDetail)

Key complex shaders to validate/check:
[q3dm0]
* textures/base_wall/comp3 -> stage #3
[q3dm17]
* textures/sfx/diamond2cjumppad -> stage #0
* textures/sfx/launchpad_diamond -> stage #1
* textures/base_floor/diamond2c_ow -> stage #1
[q3wcp17]
* textures/scanctf2/bounce_white -> stage #0
[q3wcp18]
* textures/ctf_unified/weapfloor_* -> stage #1
[q3w8]
* textures/ctf_cas_v/bounce_red_v -> stage #0
[lun3dm5]
* textures/lun3dm5/c_crete6gs -> stage #1
* textures/lun3dm5/c_crete6j -> stage #4
[pom]
* textures/sockter/ter_mossgravel -> stage #1
[simpsons_q3] 
* textures/simpsons/generic_white -> stage #0 (lightmap)

====================
*/
static void FindLightingStage( const int stage ) {
	int i, selected, lightmap, whiteImage;

	for ( i = 0; i < stage; i++ ) {
		if ( stages[i].bundle[0].image[0] == NULL ) {
			continue; // sanity check
		}
		if ( stages[i].bundle[0].dlight ) {
			shader.lightingStage = i;
			return; // already defined via 'dlight' keyword
		}
	}

	if ( shader.isSky || (shader.surfaceFlags & (SURF_NODLIGHT | SURF_SKY)) /* || shader.sort == SS_ENVIRONMENT || shader.sort >= SS_FOG */ ) {
		return;
	}

	selected = -2;
	lightmap = -2;
	whiteImage = -1;
	for ( i = 0; i < stage; i++ ) {
		const shaderStage_t *st = &stages[i];
		const textureBundle_t *b = &st->bundle[0];
		if ( !st->active ) {
			break;
		}
		if ( b->lightmap != LIGHTMAP_INDEX_NONE ) {
			// 1. prefer stages near lightmap
			if ( selected == i - 1 ) {
				break;
			}
			lightmap = i;
			continue;
		}
		if ( b->tcGen != TCGEN_TEXTURE ) {
			continue;
		}
		if ( b->image[0] == tr.whiteImage ) {
			if ( whiteImage < 0 ) {
				whiteImage = i;
			}
			continue;
		}
		if ( selected >= 0 ) {
			// 2. skip detail textures
			if ( st->isDetail ) {
				continue;
			}
			// 3. prefer non-animated stages
			if ( stages[selected].bundle[0].numImageAnimations < b->numImageAnimations ) {
				continue;
			}
			// 4. prefer static tcgens
			if ( tcmodWeight2( &stages[selected] ) > tcmodWeight2( st ) ) {
				continue;
			}
			// 5. special case for lun3dm5 crete6gs stage #2
			if ( ( st->stateBits & GLS_BLEND_BITS ) == ( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_SRC_COLOR ) ) {
				if ( ( stages[selected].stateBits & GLS_BLEND_BITS ) == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_SRC_ALPHA ) ) {
					continue;
				}
			}
			// 6. special case for q3w8 bounce_red_v/bounce_blue_v
			if ( ( st->stateBits == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) ) ) {
				if ( stages[selected].stateBits == ( GLS_DEPTHMASK_TRUE | GLS_ATEST_GE_80 ) ) {
					break;
				}
			}
		}
		selected = i;
		// 1. prefer stages near lightmap
		if ( i == lightmap + 1 ) {
			break;
		}
	}

	// 7. special case for simpsons_q3 textures/simpsons/generic_white - use the only available lighmap
	if ( selected < 0 /*&& whiteImage >= 0*/ && lightmap >= 0 ) {
		selected = lightmap;
	}

	if ( selected >= 0 ) {
		shader.lightingStage = selected;
		stages[selected].bundle[0].dlight = 1;
	}
}


/*
====================
FindLightingStage

Set shader.lightingStage and shader.lightingBundle depending from marked .dlight field
====================
*/
static void FindLightingBundle( void )
{
	int i, n;

	if ( shader.lightingStage < 0 ) {
		return;
	}

	shader.lightingStage = -1;

	if ( /*shader.isSky || (shader.surfaceFlags & (SURF_SKY)) || */ shader.sort == SS_ENVIRONMENT || shader.sort >= SS_FOG ) {
		return;
	}

	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		const shaderStage_t* st = &stages[i];
		if ( !st->active ) {
			break;
		}
		for ( n = 0; n < st->numTexBundles; n++ ) {
			if ( st->bundle[n].dlight ) {
				shader.lightingStage = i;
				shader.lightingBundle = n;
			}
		}
	}
}
#endif // USE_PMLIGHT


/*
=============
FixRenderCommandList
https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=493
Arnout: this is a nasty issue. Shaders can be registered after drawsurfaces are generated
but before the frame is rendered. This will, for the duration of one frame, cause drawsurfaces
to be rendered with bad shaders. To fix this, need to go through all render commands and fix
sortedIndex.
==============
*/
static void FixRenderCommandList( int newShader ) {
	renderCommandList_t	*cmdList = &backEndData->commands;

	if ( cmdList ) {
		const void *curCmd = cmdList->cmds;

		*( (int *)( cmdList->cmds + cmdList->used ) ) = RC_END_OF_LIST;

		while ( 1 ) {
			curCmd = PADP(curCmd, sizeof(void *));

			switch ( *(const int *)curCmd ) {
			case RC_SET_COLOR:
				{
				const setColorCommand_t *sc_cmd = (const setColorCommand_t *)curCmd;
				curCmd = (const void *)(sc_cmd + 1);
				break;
				}
			case RC_STRETCH_PIC:
				{
				const stretchPicCommand_t *sp_cmd = (const stretchPicCommand_t *)curCmd;
				curCmd = (const void *)(sp_cmd + 1);
				break;
				}
			case RC_DRAW_SURFS:
				{
				int i;
				drawSurf_t	*drawSurf;
				shader_t	*sh;
				int			fogNum;
				int			entityNum;
				int			dlightMap;
				int			sortedIndex;
				const drawSurfsCommand_t *ds_cmd =  (const drawSurfsCommand_t *)curCmd;

				for ( i = 0, drawSurf = ds_cmd->drawSurfs; i < ds_cmd->numDrawSurfs; i++, drawSurf++ ) {
					R_DecomposeSort( drawSurf->sort, &entityNum, &sh, &fogNum, &dlightMap );
					sortedIndex = (( drawSurf->sort >> QSORT_SHADERNUM_SHIFT ) & SHADERNUM_MASK);
					if ( sortedIndex >= newShader ) {
						sortedIndex = sh->sortedIndex;
						drawSurf->sort = (sortedIndex << QSORT_SHADERNUM_SHIFT) | (entityNum << QSORT_REFENTITYNUM_SHIFT) | ( fogNum << QSORT_FOGNUM_SHIFT ) | (int)dlightMap;
					}
				}
				curCmd = (const void *)(ds_cmd + 1);
				break;
				}
			case RC_DRAW_BUFFER:
				{
				const drawBufferCommand_t *db_cmd = (const drawBufferCommand_t *)curCmd;
				curCmd = (const void *)(db_cmd + 1);
				break;
				}
			case RC_SWAP_BUFFERS:
				{
				const swapBuffersCommand_t *sb_cmd = (const swapBuffersCommand_t *)curCmd;
				curCmd = (const void *)(sb_cmd + 1);
				break;
				}
			case RC_FINISHBLOOM:
				{
				const finishBloomCommand_t *fb_cmd = (const finishBloomCommand_t *)curCmd;
				curCmd = (const void *)(fb_cmd + 1);
				break;
				}
			case RC_COLORMASK:
				{
				const colorMaskCommand_t *cm_cmd = (const colorMaskCommand_t *)curCmd;
				curCmd = (const void *)(cm_cmd + 1);
				break;
				}
			case RC_CLEARDEPTH:
				{
				const clearDepthCommand_t *cd_cmd = (const clearDepthCommand_t *)curCmd;
				curCmd = (const void *)(cd_cmd + 1);
				break;
				}
			case RC_CLEARCOLOR:
				{
				const clearColorCommand_t *cc_cmd = (const clearColorCommand_t *)curCmd;
				curCmd = (const void *)(cc_cmd + 1);
				break;
				}
			case RC_END_OF_LIST:
			default:
				return;
			}
		}
	}
}


static qboolean EqualACgen( const shaderStage_t *st1, const shaderStage_t *st2 )
{
	if ( st1 == NULL || st2 == NULL ) {
		return qfalse;
	}

	if ( st1->bundle[0].adjustColorsForFog != st2->bundle[0].adjustColorsForFog ) {
		return qfalse;
	}

	return qtrue;
}


static qboolean EqualRGBgen( const shaderStage_t *st1, const shaderStage_t *st2 )
{
	if ( st1 == NULL || st2 == NULL ) {
		return qfalse;
	}

	// An Alice stage computes its own colours: its sources' parameters are
	// not compared here, and it may be skipped while drawing (RB_AliceSkipStage).
	if ( st1->aliceDynamic || st2->aliceDynamic ) {
		return qfalse;
	}

	if ( st1->bundle[0].rgbGen != st2->bundle[0].rgbGen || st1->active != st2->active ) {
		return qfalse;
	}

	if ( st1->bundle[0].rgbGen == CGEN_CONST ) {
		if ( st1->bundle[0].constantColor.u32 != st2->bundle[0].constantColor.u32 ) {
			return qfalse;
		}
	}

	if ( st1->bundle[0].rgbGen == CGEN_WAVEFORM ) {
		if ( memcmp( &st1->bundle[0].rgbWave, &st2->bundle[0].rgbWave, sizeof( st1->bundle[0].rgbWave ) ) != 0 ) {
			return qfalse;
		}
	}

	if ( st1->bundle[0].alphaGen != st2->bundle[0].alphaGen ) {
		return qfalse;
	}

	if ( st1->bundle[0].alphaGen == AGEN_CONST ) {
		if ( st1->bundle[0].rgbGen != CGEN_CONST ) {
			if ( st1->bundle[0].constantColor.rgba[3] != st2->bundle[0].constantColor.rgba[3] ) {
				return qfalse;
			}
		}
	}

	if ( st1->bundle[0].alphaGen == AGEN_RTCW_NORMALZFADE &&
		( st1->bundle[0].constantColor.rgba[3] != st2->bundle[0].constantColor.rgba[3] ||
		  memcmp( st1->bundle[0].rtcwNormalZBounds, st2->bundle[0].rtcwNormalZBounds, sizeof( st1->bundle[0].rtcwNormalZBounds ) ) ) ) return qfalse;

	if ( st1->bundle[0].alphaGen == AGEN_WAVEFORM ) {
		if ( memcmp( &st1->bundle[0].alphaWave, &st2->bundle[0].alphaWave, sizeof( st1->bundle[0].alphaWave ) ) != 0 ) {
			return qfalse;
		}
	}

	return qtrue;
}


static qboolean EqualTCgen( int bundle, const shaderStage_t *st1, const shaderStage_t *st2 )
{
	const textureBundle_t *b1, *b2;
	int tm;

	if ( st1 == NULL || st2 == NULL )
		return qfalse;

	// ... and its own texture coordinates (Alice's texture modifiers carry
	// parameters this does not compare)
	if ( st1->aliceDynamic || st2->aliceDynamic )
		return qfalse;

	if ( st1->active != st2->active )
		return qfalse;

	b1 = &st1->bundle[ bundle ];
	b2 = &st2->bundle[ bundle ];

	if ( b1->tcGen != b2->tcGen ) {
		return qfalse;
	}

	if ( b1->tcGen == TCGEN_VECTOR ) {
		if ( memcmp( b1->tcGenVectors, b2->tcGenVectors, sizeof( b1->tcGenVectors ) ) != 0 ) {
			return qfalse;
		}
	}

	//if ( b1->tcGen == TCGEN_ENVIRONMENT_MAPPED_FP ) {
	//	if ( b1->isScreenMap != b2->isScreenMap ) {
	//		return qfalse;
	//	}
	//}

	//if ( b1->tcGen != TCGEN_LIGHTMAP && b1->lightmap != b2->lightmap && r_mergeLightmaps->integer ) {
	//	return qfalse;
	//}

	if ( b1->numTexMods != b2->numTexMods ) {
		return qfalse;
	}

	for ( tm = 0; tm < b1->numTexMods; tm++ ) {
		const texModInfo_t *tm1 = &b1->texMods[ tm ];
		const texModInfo_t *tm2 = &b2->texMods[ tm ];

		if ( tm1->type != tm2->type ) {
			return qfalse;
		}

		if ( tm1->type == TMOD_TURBULENT || tm1->type == TMOD_STRETCH ) {
			if ( memcmp( &tm1->wave, &tm2->wave, sizeof( tm1->wave ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_SCROLL ) {
			if ( memcmp( tm1->scroll, tm2->scroll, sizeof( tm1->scroll ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_SCALE ) {
			if ( memcmp( tm1->scale, tm2->scale, sizeof( tm1->scale ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_OFFSET ) {
			if ( memcmp( tm1->offset, tm2->offset, sizeof( tm1->offset ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_SCALE_OFFSET ) {
			if ( memcmp( tm1->scale, tm2->scale, sizeof( tm1->scale ) ) != 0 ) {
				return qfalse;
			}
			if ( memcmp( tm1->offset, tm2->offset, sizeof( tm1->offset ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_TRANSFORM ) {
			if ( memcmp( tm1->matrix, tm2->matrix, sizeof( tm1->matrix ) ) != 0 ) {
				return qfalse;
			}
			if ( memcmp( tm1->translate, tm2->translate, sizeof( tm1->translate ) ) != 0 ) {
				return qfalse;
			}
			continue;
		}

		if ( tm1->type == TMOD_ROTATE && tm1->rotateSpeed != tm2->rotateSpeed ) {
			return qfalse;
		}
	}

	return qtrue;
}


/*
==============
SortNewShader

Positions the most recently created shader in the tr.sortedShaders[]
array so that the shader->sort key is sorted relative to the other
shaders.

Sets shader->sortedIndex
==============
*/
static void SortNewShader( void ) {
	int		i;
	float	sort;
	shader_t	*newShader;

	newShader = tr.shaders[ tr.numShaders - 1 ];
	sort = newShader->sort;

	for ( i = tr.numShaders - 2 ; i >= 0 ; i-- ) {
		if ( tr.sortedShaders[ i ]->sort <= sort ) {
			break;
		}
		tr.sortedShaders[i+1] = tr.sortedShaders[i];
		tr.sortedShaders[i+1]->sortedIndex++;
	}

	// Arnout: fix rendercommandlist
	// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=493
	FixRenderCommandList( i+1 );

	newShader->sortedIndex = i+1;
	tr.sortedShaders[i+1] = newShader;
}


/*
====================
GeneratePermanentShader
====================
*/
static shader_t *GeneratePermanentShader( void ) {
	shader_t	*newShader;
	int			i, b;
	int			size, hash;

	if ( tr.numShaders >= MAX_SHADERS ) {
		ri.Printf( PRINT_WARNING, "WARNING: GeneratePermanentShader - MAX_SHADERS hit\n");
		return tr.defaultShader;
	}

	newShader = ri.Hunk_Alloc( sizeof( shader_t ), h_low );

	*newShader = shader;

	tr.shaders[ tr.numShaders ] = newShader;
	newShader->index = tr.numShaders;

	tr.sortedShaders[ tr.numShaders ] = newShader;
	newShader->sortedIndex = tr.numShaders;

	tr.numShaders++;

	for ( i = 0 ; i < newShader->numUnfoggedPasses ; i++ ) {
		if ( !stages[i].active ) {
			break;
		}
		newShader->stages[i] = ri.Hunk_Alloc( sizeof( stages[i] ), h_low );
		*newShader->stages[i] = stages[i];

		for ( b = 0 ; b < NUM_TEXTURE_BUNDLES ; b++ ) {
			size = newShader->stages[i]->bundle[b].numTexMods * sizeof( texModInfo_t );
			if ( size ) {
				newShader->stages[i]->bundle[b].texMods = ri.Hunk_Alloc( size, h_low );
				Com_Memcpy( newShader->stages[i]->bundle[b].texMods, stages[i].bundle[b].texMods, size );
			}
		}
	}

#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	newShader->rtNumStages = 0;
	newShader->rtStages = NULL;
	if ( rtStageSnapshotCount > 0 && vk_rt_tracing() ) {
		size = rtStageSnapshotCount * sizeof( rtStageSource_t );
		newShader->rtStages = ri.Hunk_Alloc( size, h_low );
		Com_Memcpy( newShader->rtStages, rtStageSnapshot, size );
		newShader->rtNumStages = rtStageSnapshotCount;
	}
	rtStageSnapshotCount = 0;
#endif

	SortNewShader();

	hash = generateHashValue(newShader->name, FILE_HASH_SIZE);
	newShader->next = hashTable[hash];
	hashTable[hash] = newShader;

	return newShader;
}


/*
=================
VertexLightingCollapse

If vertex lighting is enabled, only render a single
pass, trying to guess which is the correct one to best approximate
what it is supposed to look like.
=================
*/
static void VertexLightingCollapse( void ) {
	int		stage;
	shaderStage_t	*bestStage;
	int		bestImageRank;
	int		rank;

	// if we aren't opaque, just use the first pass
	if ( shader.sort == SS_OPAQUE ) {

		// pick the best texture for the single pass
		bestStage = &stages[0];
		bestImageRank = -999999;

		for ( stage = 0; stage < MAX_SHADER_STAGES; stage++ ) {
			shaderStage_t *pStage = &stages[stage];

			if ( !pStage->active ) {
				break;
			}
			rank = 0;

			if ( pStage->bundle[0].lightmap != LIGHTMAP_INDEX_NONE ) {
				rank -= 100;
			}
			if ( pStage->bundle[0].tcGen != TCGEN_TEXTURE ) {
				rank -= 5;
			}
			if ( pStage->bundle[0].numTexMods ) {
				rank -= 5;
			}
			if ( pStage->bundle[0].rgbGen != CGEN_IDENTITY && pStage->bundle[0].rgbGen != CGEN_IDENTITY_LIGHTING ) {
				rank -= 3;
			}

			if ( rank > bestImageRank  ) {
				bestImageRank = rank;
				bestStage = pStage;
			}
		}

		stages[0].bundle[0] = bestStage->bundle[0];
		stages[0].stateBits &= ~( GLS_DSTBLEND_BITS | GLS_SRCBLEND_BITS );
		stages[0].stateBits |= GLS_DEPTHMASK_TRUE;
		if ( shader.lightmapIndex == LIGHTMAP_NONE ) {
			stages[0].bundle[0].rgbGen = CGEN_LIGHTING_DIFFUSE;
		} else {
			// Retail always preserves the BSP's exact vertex colors for a
			// lightmapped shader collapsed to vertex lighting.
			stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
		}
		stages[0].bundle[0].alphaGen = AGEN_SKIP;
	} else {
		// don't use a lightmap (tesla coils)
		if ( stages[0].bundle[0].lightmap != LIGHTMAP_INDEX_NONE ) {
			stages[0] = stages[1];
		}

		// if we were in a cross-fade cgen, hack it to normal
		if ( stages[0].bundle[0].rgbGen == CGEN_ONE_MINUS_ENTITY || stages[1].bundle[0].rgbGen == CGEN_ONE_MINUS_ENTITY ) {
			stages[0].bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
		}
		if ( ( stages[0].bundle[0].rgbGen == CGEN_WAVEFORM && stages[0].bundle[0].rgbWave.func == GF_SAWTOOTH )
			&& ( stages[1].bundle[0].rgbGen == CGEN_WAVEFORM && stages[1].bundle[0].rgbWave.func == GF_INVERSE_SAWTOOTH ) ) {
			stages[0].bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
		}
		if ( ( stages[0].bundle[0].rgbGen == CGEN_WAVEFORM && stages[0].bundle[0].rgbWave.func == GF_INVERSE_SAWTOOTH )
			&& ( stages[1].bundle[0].rgbGen == CGEN_WAVEFORM && stages[1].bundle[0].rgbWave.func == GF_SAWTOOTH ) ) {
			stages[0].bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
		}
	}

	// Retail clears the raster-lightmap role and records that this bundle is
	// the single-pass vertex-lit replacement used by r_lightmap diagnostics.
	stages[0].bundle[0].lightmap = LIGHTMAP_INDEX_NONE;
	stages[0].bundle[0].vertexLightmap = qtrue;
	if ( stages[0].mtEnv ) {
		stages[0].mtEnv = 0;
		Com_Memset( &stages[0].bundle[1], 0, sizeof( stages[0].bundle[1] ) );
		shader.multitextureEnv = qfalse;
	}

	for ( stage = 1; stage < MAX_SHADER_STAGES; stage++ ) {
		shaderStage_t *pStage = &stages[stage];

		if ( !pStage->active ) {
			break;
		}

		Com_Memset( pStage, 0, sizeof( *pStage ) );
	}
}


/*
===============
InitShader
===============
*/
static void InitShader( const char *name, int lightmapIndex ) {
	int i;

	// clear the global shader
	Com_Memset( &shader, 0, sizeof( shader ) );
	Com_Memset( &stages, 0, sizeof( stages ) );
	rtStageWordCount = 0;

	Q_strncpyz( shader.name, name, sizeof( shader.name ) );
	shader.lightmapIndex = lightmapIndex;
	VectorSet( shader.surfaceLightColor, 1.0f, 1.0f, 1.0f );
	VectorSet( shader.surfaceLightImageColor, 1.0f, 1.0f, 1.0f );
	R_ApplyShaderPicMipFilter();
	R_WolfETResetImplicit();
	s_q3ihvStagelessImage = qfalse;

	// we need to know original (unmodified) lightmap index
	// because shader search functions expects this
	// otherwise they will fail and cause massive duplication
	shader.lightmapSearchIndex = shader.lightmapIndex;

	for ( i = 0 ; i < MAX_SHADER_STAGES ; i++ ) {
		stages[i].bundle[0].texMods = texMods[i];
	}

#ifdef USE_PMLIGHT
	shader.lightingBundle = 0;
	shader.lightingStage = -1;
#endif
}


static void DetectNeeds( void )
{
	int i, n;

	for ( i = 0; i < MAX_SHADER_STAGES; i++ )
	{
		if ( !stages[i].active )
			break;

		for ( n = 0; n < NUM_TEXTURE_BUNDLES; n++ ) {
			const texCoordGen_t t = stages[i].bundle[n].tcGen;
			if ( t == TCGEN_LIGHTMAP )
			{
				shader.needsST2 = qtrue;
			} 
			if ( t == TCGEN_ENVIRONMENT_MAPPED || t == TCGEN_ENVIRONMENT_MAPPED_FP )
			{
				shader.needsNormal = qtrue;
			}
			if ( stages[i].bundle[n].alphaGen == AGEN_LIGHTING_SPECULAR || stages[i].bundle[n].alphaGen == AGEN_RTCW_NORMALZFADE || stages[i].bundle[n].rgbGen == CGEN_LIGHTING_DIFFUSE )
			{
				shader.needsNormal = qtrue;
			}
		}
		if ( R_AliceStageNeedsNormal( &stages[i] ) )
		{
			shader.needsNormal = qtrue;
		}
#if 0
		t1 = stages[i].bundle[0].tcGen;
		t2 = stages[i].bundle[1].tcGen;

		if ( t1 == TCGEN_LIGHTMAP || t2 == TCGEN_LIGHTMAP )
		{
			shader.needsST2 = qtrue;
		}
		if ( t1 == TCGEN_ENVIRONMENT_MAPPED || t1 == TCGEN_ENVIRONMENT_MAPPED_FP )
		{
			shader.needsNormal = qtrue;
		}
		if ( t2 == TCGEN_ENVIRONMENT_MAPPED || t2 == TCGEN_ENVIRONMENT_MAPPED_FP )
		{
			shader.needsNormal = qtrue;
		}
		if ( stages[i].bundle[0].alphaGen == AGEN_LIGHTING_SPECULAR || stages[i].bundle[0].alphaGen == AGEN_RTCW_NORMALZFADE || stages[i].bundle[0].rgbGen == CGEN_LIGHTING_DIFFUSE )
		{
			shader.needsNormal = qtrue;
		}
#endif
	}
	for ( i = 0; i < shader.numDeforms; i++ )
	{
		if ( shader.deforms[i].deformation == DEFORM_WAVE || shader.deforms[i].deformation == DEFORM_NORMALS || shader.deforms[i].deformation == DEFORM_BULGE ) {
			shader.needsNormal = qtrue;
		}
		if ( shader.deforms[i].deformation >= DEFORM_TEXT0 && shader.deforms[i].deformation <= DEFORM_TEXT7 ) {
			shader.needsNormal = qtrue;
		}
		if ( shader.deforms[i].deformation == DEFORM_ALICE_WAVENORMAL
			|| shader.deforms[i].deformation == DEFORM_MOHAA_FLAP_S
			|| shader.deforms[i].deformation == DEFORM_MOHAA_FLAP_T ) {
			shader.needsNormal = qtrue;
		}
	}
}

static void ParseDepthFade( const char **text )
{
	const char *token;
	float scale, bias;

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing scale for q3map_depthFade in shader '%s'\n", shader.name );
		SkipRestOfLine( text );
		return;
	}
	scale = Q_atof( token );

	token = COM_ParseExt( text, qfalse );
	if ( !token[0] ) {
		ri.Printf( PRINT_WARNING, "WARNING: missing bias for q3map_depthFade in shader '%s'\n", shader.name );
		SkipRestOfLine( text );
		return;
	}
	bias = Q_atof( token );

	SkipRestOfLine( text );

	if ( scale <= 0.0f ) {
		ri.Printf( PRINT_WARNING, "WARNING: q3map_depthFade scale must be greater than zero in shader '%s'\n", shader.name );
		return;
	}

	shader.dfType = DFT_TBD;
	shader.dfInvDist = 1.0f / scale;
	shader.dfBias = bias;
}

static qboolean IsDepthFadeWritable( const shaderStage_t *stage )
{
	return ( stage->stateBits & GLS_DEPTHMASK_TRUE ) ? qfalse : qtrue;
}

static qboolean IsAdditiveBlendDepthFade( void )
{
	int i;

	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		const unsigned blend = stages[i].stateBits & GLS_BLEND_BITS;
		if ( !stages[i].active || !IsDepthFadeWritable( &stages[i] ) )
			return qfalse;
		if ( ( blend & GLS_DSTBLEND_BITS ) != GLS_DSTBLEND_ONE )
			return qfalse;
		switch ( blend & GLS_SRCBLEND_BITS ) {
		case GLS_SRCBLEND_ONE:
		case GLS_SRCBLEND_SRC_ALPHA:
		case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
			break;
		default:
			return qfalse;
		}
	}

	return qtrue;
}

static qboolean IsNormalBlendDepthFade( void )
{
	int i;

	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		const unsigned blend = stages[i].stateBits & GLS_BLEND_BITS;
		if ( !stages[i].active || !IsDepthFadeWritable( &stages[i] ) )
			return qfalse;
		if ( blend != ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) )
			return qfalse;
	}

	return qtrue;
}

static qboolean IsMultiplicativeBlendDepthFade( void )
{
	int i;

	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		const unsigned blend = stages[i].stateBits & GLS_BLEND_BITS;
		if ( !stages[i].active || !IsDepthFadeWritable( &stages[i] ) )
			return qfalse;
		if ( blend != ( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO ) &&
			 blend != ( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_SRC_COLOR ) )
			return qfalse;
	}

	return qtrue;
}

static qboolean IsPremultipliedAlphaBlendDepthFade( void )
{
	int i;

	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		const unsigned blend = stages[i].stateBits & GLS_BLEND_BITS;
		if ( !stages[i].active || !IsDepthFadeWritable( &stages[i] ) )
			return qfalse;
		if ( blend != ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) )
			return qfalse;
	}

	return qtrue;
}

static void ProcessDepthFade( void )
{
	static const struct {
		const char *name;
		float distance;
		float bias;
	} defaultDepthFade[] = {
		{ "rocketExplosion", 24.0f, 0.0f },
		{ "rocketExplosionNPM", 24.0f, 0.0f },
		{ "grenadeExplosion", 24.0f, 0.0f },
		{ "grenadeExplosionNPM", 24.0f, 0.0f },
		{ "grenadeCPMA_NPM", 24.0f, 0.0f },
		{ "grenadeCPMA", 24.0f, 0.0f },
		{ "bloodTrail", 24.0f, 0.0f },
		{ "sprites/particleSmoke", 24.0f, 0.0f },
		{ "plasmaExplosion", 8.0f, 4.0f },
		{ "plasmaExplosionNPM", 8.0f, 4.0f },
		{ "plasmanewExplosion", 8.0f, 4.0f },
		{ "plasmanewExplosionNPM", 8.0f, 4.0f },
		{ "bulletExplosion", 8.0f, 4.0f },
		{ "bulletExplosionNPM", 8.0f, 4.0f },
		{ "railExplosion", 8.0f, 0.0f },
		{ "railExplosionNPM", 8.0f, 0.0f },
		{ "bfgExplosion", 8.0f, 0.0f },
		{ "bfgExplosionNPM", 8.0f, 0.0f },
		{ "bloodExplosion", 8.0f, 0.0f },
		{ "bloodExplosionNPM", 8.0f, 0.0f },
		{ "smokePuff", 8.0f, 0.0f },
		{ "smokePuffNPM", 8.0f, 0.0f },
		{ "shotgunSmokePuff", 8.0f, 0.0f },
		{ "shotgunSmokePuffNPM", 8.0f, 0.0f }
	};
	int i;

	if ( shader.dfType == DFT_NONE ) {
		for ( i = 0; i < ARRAY_LEN( defaultDepthFade ); i++ ) {
			if ( !Q_stricmp( shader.name, defaultDepthFade[i].name ) ) {
				shader.dfType = DFT_TBD;
				shader.dfInvDist = 1.0f / defaultDepthFade[i].distance;
				shader.dfBias = defaultDepthFade[i].bias;
				break;
			}
		}
	}

	if ( shader.dfType != DFT_TBD )
		return;

	shader.dfType = DFT_NONE;

	if ( !r_depthFade->integer || shader.sort <= SS_OPAQUE || shader.numUnfoggedPasses <= 0 )
		return;

	if ( IsAdditiveBlendDepthFade() )
		shader.dfType = DFT_ADD;
	else if ( IsNormalBlendDepthFade() )
		shader.dfType = DFT_BLEND;
	else if ( IsMultiplicativeBlendDepthFade() )
		shader.dfType = DFT_MULT;
	else if ( IsPremultipliedAlphaBlendDepthFade() )
		shader.dfType = DFT_PMA;
}


/*
=========================
FinishShader

Returns a freshly allocated shader with all the needed info
from the current global working shader
=========================
*/
static shader_t *FinishShader( void ) {
	int			stage, i, n, m;
	shaderStage_t	jediSpriteStages[MAX_SHADER_STAGES];
	int			numJediSprites;
	shader_t	*finished;
	qboolean	hasLightmapStage;
	qboolean	vertexLightmap;
	qboolean	vertexLightMode;
	qboolean	colorBlend;
	qboolean	depthMask;
	qboolean	fogCollapse;
	shaderStage_t *lastStage[NUM_TEXTURE_BUNDLES];

	hasLightmapStage = qfalse;
	vertexLightmap = qfalse;
	vertexLightMode = qfalse;
	colorBlend = qfalse;
	depthMask = qfalse;
	fogCollapse = qfalse;

	// Alice's portal-sky and fog-only sorts; a sky shader still sorts as sky
	R_AliceFinishShaderSort();
	// the constant colours Ritual's own multitexture fold leaves
	R_RitualFoldStageColours();

	//
	// set sky stuff appropriate
	//
	if ( shader.isSky ) {
		shader.sort = SS_ENVIRONMENT;
	}

	//
	// set polygon offset
	//
	if ( shader.polygonOffset && shader.sort == SS_BAD ) {
		shader.sort = SS_DECAL;
	}

	//
	// set appropriate stage information
	//
	for ( stage = 0; stage < MAX_SHADER_STAGES; ) {
		shaderStage_t *pStage = &stages[stage];

		if ( !pStage->active ) {
			break;
		}

		// check for a missing texture
		if ( pStage->bundle[0].image[0] == NULL ) {
			ri.Printf( PRINT_WARNING, "Shader %s has a stage with no image\n", shader.name );
			pStage->active = qfalse;
			stage++;
			continue;
		}

		//
		// ditch this stage if it's detail and detail textures are disabled
		//
		if ( pStage->isDetail && !r_detailTextures->integer && !R_AliceKeepsDetailStage() )
		{
			int index;

			for(index = stage + 1; index < MAX_SHADER_STAGES; index++)
			{
				if(!stages[index].active)
					break;
			}

			if(index < MAX_SHADER_STAGES)
				memmove(pStage, pStage + 1, sizeof(*pStage) * (index - stage));
			else
			{
				if(stage + 1 < MAX_SHADER_STAGES)
					memmove(pStage, pStage + 1, sizeof(*pStage) * (index - stage - 1));

				Com_Memset(&stages[index - 1], 0, sizeof(*stages));
			}

			continue;
		}

		//
		// default texture coordinate generation
		//
		if ( pStage->bundle[0].lightmap != LIGHTMAP_INDEX_NONE ) {
			if ( pStage->bundle[0].tcGen == TCGEN_BAD ) {
				pStage->bundle[0].tcGen = TCGEN_LIGHTMAP;
			}
			hasLightmapStage = qtrue;
		} else {
			if ( pStage->bundle[0].tcGen == TCGEN_BAD ) {
				pStage->bundle[0].tcGen = TCGEN_TEXTURE;
			}
		}
		// Medal of Honor's world shaders mostly put the lightmap in a
		// `nextbundle`, which its engine counts as the lightmap stage too
		// (OpenMoHAA's FinishShader)
		if ( ri.gameId == COM_GAME_MOHAA && pStage->bundle[1].lightmap != LIGHTMAP_INDEX_NONE ) {
			hasLightmapStage = qtrue;
		}

		// not a true lightmap but we want to leave existing
		// behaviour in place and not print out a warning
		//if (pStage->rgbGen == CGEN_VERTEX) {
		//  vertexLightmap = qtrue;
		//}

		if ( pStage->stateBits & GLS_DEPTHMASK_TRUE ) {
			depthMask = qtrue;
		}

		//
		// determine fog color adjustment
		//
		if ( ( pStage->stateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) &&
			 ( stages[0].stateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) ) {
			int blendSrcBits = pStage->stateBits & GLS_SRCBLEND_BITS;
			int blendDstBits = pStage->stateBits & GLS_DSTBLEND_BITS;

			// fog color adjustment only works for blend modes that have a contribution
			// that aproaches 0 as the modulate values aproach 0 --
			// GL_ONE, GL_ONE
			// GL_ZERO, GL_ONE_MINUS_SRC_COLOR
			// GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA

			// modulate, additive
			if ( ( ( blendSrcBits == GLS_SRCBLEND_ONE ) && ( blendDstBits == GLS_DSTBLEND_ONE ) ) ||
				( ( blendSrcBits == GLS_SRCBLEND_ZERO ) && ( blendDstBits == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) ) ) {
				pStage->bundle[0].adjustColorsForFog = ACFF_MODULATE_RGB;
			}
			// strict blend
			else if ( ( blendSrcBits == GLS_SRCBLEND_SRC_ALPHA ) && ( blendDstBits == GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) )
			{
				pStage->bundle[0].adjustColorsForFog = ACFF_MODULATE_ALPHA;
			}
			// premultiplied alpha
			else if ( ( blendSrcBits == GLS_SRCBLEND_ONE ) && ( blendDstBits == GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) )
			{
				pStage->bundle[0].adjustColorsForFog = ACFF_MODULATE_RGBA;
			} else {
				// we can't adjust this one correctly, so it won't be exactly correct in fog
			}

			colorBlend = qtrue;
		}

		stage++;
	}

	// there are times when you will need to manually apply a sort to
	// opaque alpha tested shaders that have later blend passes
	if ( shader.sort == SS_BAD ) {
		if ( colorBlend ) {
			// see through item, like a grill or grate
			if ( depthMask ) {
				shader.sort = SS_SEE_THROUGH;
			} else {
				shader.sort = SS_BLEND0;
			}
		} else {
			shader.sort = SS_OPAQUE;
		}
	}

	// Raven's sprite stages draw after the surface, not as its passes
	stage = R_JediTakeSpriteStages( stage, jediSpriteStages, &numJediSprites );

	// The IHV Test colours its 2D art whatever its stages say.
	R_Q3IHV2DStageColors();

	DetectNeeds();

	// fix alphaGen flags to avoid redundant comparisons in R_ComputeColors()
	for ( i = 0; i < MAX_SHADER_STAGES; i++ ) {
		shaderStage_t *pStage = &stages[ i ];
		if ( !pStage->active )
			break;
		if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY && pStage->bundle[0].alphaGen == AGEN_IDENTITY )
			pStage->bundle[0].alphaGen = AGEN_SKIP;
		else if ( pStage->bundle[0].rgbGen == CGEN_CONST && pStage->bundle[0].alphaGen == AGEN_CONST )
			pStage->bundle[0].alphaGen = AGEN_SKIP;
		else if ( pStage->bundle[0].rgbGen == CGEN_VERTEX && pStage->bundle[0].alphaGen == AGEN_VERTEX )
			pStage->bundle[0].alphaGen = AGEN_SKIP;
	}

#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	// The path tracer takes the stages as authored, before vertex-light mode
	// collapses them for raster (it supplies the light either way); RTCW's
	// diffuse-lit brush-model copy below still applies to them.
	if ( vk_rt_tracing() ) {
		R_RtSnapshotStages( stage );
		R_RtFindMaterialMaps();
	}
#endif

	// Vertex-light mode must consume the original stage layout before white
	// lightmap stages are simplified away. Retail applies this collapse whenever
	// vertex lighting is active, including when r_fullbright is also set.
	vertexLightMode = r_vertexLight->integer && !qlRendererCvars.uiFullscreen->integer;

	// Native model samples use the material before renderer stage collapse.
	shader.ihvModelLightmap = ri.gameId == COM_GAME_QUAKE3_IHV && hasLightmapStage;

	// if we are in r_vertexLight mode, never use a lightmap texture
	if ( stage > 1 && vertexLightMode && !shader.noVLcollapse && !R_Q3IHVSeparateSkyStages() &&
		( !shader.rtcwLightMaterial || ri.gameId != COM_GAME_RTCW_MP ) ) {
		VertexLightingCollapse();
		stage = 1;
		hasLightmapStage = qfalse;
	}

	// whiteimage + "filter" texture == texture
	if ( !shader.rtcwLightMaterial && !R_Q3IHVSeparateSkyStages() && !vertexLightMode && stage > 1 && !stages[0].mtEnv && stages[0].bundle[0].image[0] == tr.whiteImage && stages[0].bundle[0].numImageAnimations <= 1 && stages[0].bundle[0].rgbGen == CGEN_IDENTITY && stages[0].bundle[0].alphaGen == AGEN_SKIP ) {
		if ( stages[1].stateBits == ( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO ) ) {
			stages[1].stateBits = stages[0].stateBits & ( GLS_DEPTHMASK_TRUE | GLS_DEPTHTEST_DISABLE | GLS_DEPTHFUNC_EQUAL );
#ifdef USE_PMLIGHT
			stages[1].bundle[0].dlight |= stages[0].bundle[0].dlight;
#endif
			memmove( &stages[0], &stages[1], sizeof( stages[0] ) * ( stage - 1 ) );
			stages[stage - 1].active = qfalse;
			stage--;
		}
	}

	// identity texture + "filter" whiteimage rgbGen == texture + rgbGen
	if ( !shader.rtcwLightMaterial && !R_Q3IHVSeparateSkyStages() && !vertexLightMode && stage > 1 && !stages[0].mtEnv && !stages[1].mtEnv ) {
		if ( stages[0].bundle[0].rgbGen == CGEN_IDENTITY && stages[0].bundle[0].alphaGen == AGEN_SKIP && stages[1].bundle[0].alphaGen == AGEN_SKIP ) {
			if ( ( stages[1].stateBits & GLS_BLEND_BITS ) == ( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO ) ) {
				if ( stages[1].bundle[0].image[0] == tr.whiteImage && !stages[1].bundle[0].dlight ) {
					stages[0].bundle[0].rgbGen = stages[1].bundle[0].rgbGen;
					if ( stage > 2 ) {
						memmove( &stages[1], &stages[2], sizeof( stages[0] ) * ( stage - 2 ) );
					}
					stages[stage - 1].active = qfalse;
					stage--;
				}
			}
		}
	}

	/* RTCW asks for a diffuse-lit copy of a brush material. Apply this after
	 * white/lightmap simplification and before multitexture/pipeline selection. */
	if ( shader.rtcwModelDiffuse && stage > 0 ) {
		stages[0].bundle[0].rgbGen = CGEN_LIGHTING_DIFFUSE;
		shader.needsNormal = qtrue;
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
		if ( rtStageSnapshotCount > 0 ) {
			rtStageSnapshot[0].rgbGen = CGEN_LIGHTING_DIFFUSE;
		}
#endif
	}

	for ( i = 0; i < stage; i++ ) {
		stages[ i ].numTexBundles = R_AliceStageBundles( &stages[ i ] );
	}

#ifdef USE_PMLIGHT
	FindLightingStage( stage );
#endif
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	if ( vk_rt_tracing() ) {
		R_RtResolveEmitColor();
		R_RtFindLightImage();
	}
	rtEditorImage[0] = '\0';
	rtLightImage[0] = '\0';
#endif

	//
	// look for multitexture potential
	//
	if ( !shader.rtcwLightMaterial && !R_Q3IHVSeparateSkyStages() && r_ext_multitexture->integer ) {
		for ( i = 0; i < stage-1; i++ ) {
			stage -= CollapseMultitexture( stages[i+0].stateBits,  &stages[i+0], &stages[i+1], stage-i );
		}
	}

	// Alice stages the static world buffers cannot draw, and whose colours and
	// texture coordinates no later stage may borrow
	R_AliceFinishShaderStages( stage );

	if ( shader.lightmapIndex >= 0 && !hasLightmapStage ) {
		if ( vertexLightmap ) {
			ri.Printf( PRINT_DEVELOPER, "WARNING: shader '%s' has VERTEX forced lightmap!\n", shader.name );
		} else {
			ri.Printf( PRINT_DEVELOPER, "WARNING: shader '%s' has lightmap but no lightmap stage!\n", shader.name );
			shader.lightmapIndex = LIGHTMAP_NONE;
		}
	}

	//
	// compute number of passes
	//
	shader.numUnfoggedPasses = stage;

	// fogonly shaders don't have any normal passes
	if ( stage == 0 && !shader.isSky )
		shader.sort = SS_FOG;

	if ( shader.sort <= SS_OPAQUE ) {
		shader.fogPass = FP_EQUAL;
	} else if ( shader.contentFlags & CONTENTS_FOG ) {
		shader.fogPass = FP_LE;
	}

	ProcessDepthFade();

#ifdef USE_VULKAN

#ifdef USE_FOG_COLLAPSE
	if ( vk.maxBoundDescriptorSets >= VK_DESC_COUNT && !(shader.contentFlags & CONTENTS_FOG) && shader.fogPass != FP_NONE ) {
		fogCollapse = qtrue;
		if ( stage == 1 ) {
			// we can always fog-collapse single-stage shaders
		} else {
			if ( tr.numFogs ) {
				// check for (un)acceptable blend modes
				for ( i = 0; i < stage; i++ ) {
					const uint32_t blendBits = stages[i].stateBits & GLS_BLEND_BITS;
					switch ( blendBits & GLS_SRCBLEND_BITS ) {
					case GLS_SRCBLEND_DST_COLOR:
					case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
					case GLS_SRCBLEND_DST_ALPHA:
					case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
						fogCollapse = qfalse;
						break;
					}
					switch ( blendBits & GLS_DSTBLEND_BITS ) {
						case GLS_DSTBLEND_DST_ALPHA:
						case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
						fogCollapse = qfalse;
						break;
					}
				}
				if ( fogCollapse ) {
					for ( i = 1; i < stage; i++ ) {
						const uint32_t blendBits = stages[i].stateBits & GLS_BLEND_BITS;
						if ( blendBits == (GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA) || blendBits == (GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA) ) {
							if ( stages[i].bundle[0].adjustColorsForFog == ACFF_NONE ) {
								fogCollapse = qfalse;
								break;
							}
						}
					}
				}
				if ( fogCollapse ) {
					// correct add mode
					for ( i = 1; i < stage; i++ ) {
						const uint32_t blendBits = stages[i].stateBits & GLS_BLEND_BITS;
						if ( blendBits == (GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE) ) {
							stages[i].bundle[0].adjustColorsForFog = ACFF_MODULATE_RGBA;
						}
					}
				}
			}
		}
	}
	if ( tr.numFogs == 0 ) {
		// if there is no fogs - assume that we can apply all color optimizations without any restrictions
		fogCollapse = qtrue;
	}
#endif

	shader.tessFlags = TESS_XYZ;

	{
		Vk_Pipeline_Def def;

		Com_Memset( &def, 0, sizeof( def ) );
		def.face_culling = shader.cullType;
		def.polygon_offset = shader.polygonOffset;

		if ( (stages[0].stateBits & GLS_DEPTHMASK_TRUE) == 0 ) {
			def.allow_discard = 1;
		}

		for ( i = 0; i < stage; i++ ) {
			int env_mask;
			shaderStage_t *pStage = &stages[i];
			def.state_bits = pStage->stateBits;
			def.depth_fade = ( vk_depth_fade_supported() && shader.dfType > DFT_NONE && shader.dfType < DFT_TBD &&
				pStage->bundle[1].image[0] == NULL && !pStage->depthFragment ) ? 1 : 0;

			if ( pStage->mtEnv3 ) {
				switch ( pStage->mtEnv3 ) {
					case GL_MODULATE:
						pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_MULTI_TEXTURE_MUL3;
						break;
					case GL_ADD:
						pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_MULTI_TEXTURE_ADD3_1_1;
						break;
					case GL_ADD_NONIDENTITY:
						pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_MULTI_TEXTURE_ADD3;
						break;

					case GL_BLEND_MODULATE:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_MUL;
						break;
					case GL_BLEND_ADD:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_ADD;
						break;
					case GL_BLEND_ALPHA:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_ALPHA;
						break;
					case GL_BLEND_ONE_MINUS_ALPHA:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_ONE_MINUS_ALPHA;
						break;
					case GL_BLEND_MIX_ONE_MINUS_ALPHA:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_MIX_ONE_MINUS_ALPHA;
						break;
					case GL_BLEND_MIX_ALPHA:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_MIX_ALPHA;
						break;
					case GL_BLEND_DST_COLOR_SRC_ALPHA:
						pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_RGBA2 | TESS_ST0 | TESS_ST1 | TESS_ST2;
						def.shader_type = TYPE_BLEND3_DST_COLOR_SRC_ALPHA;
						break;

					default:
						break;
				}
			}
			else {
				switch ( pStage->mtEnv ) {
				case GL_MODULATE:
					pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_MULTI_TEXTURE_MUL2;
					if ( ( pStage->bundle[0].adjustColorsForFog == ACFF_NONE && pStage->bundle[1].adjustColorsForFog == ACFF_NONE ) || fogCollapse ) {
						if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY && pStage->bundle[1].rgbGen == CGEN_IDENTITY ) {
							if ( pStage->bundle[1].alphaGen == AGEN_SKIP && pStage->bundle[0].alphaGen == AGEN_SKIP ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_MUL2_IDENTITY;
							}
						}
						else if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[1].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[0].alphaGen == pStage->bundle[1].alphaGen ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP || pStage->bundle[0].alphaGen == AGEN_IDENTITY ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_MUL2_FIXED_COLOR;
								def.color.rgb = tr.identityLightByte;
								def.color.alpha = pStage->bundle[0].alphaGen == AGEN_IDENTITY ? 255 : tr.identityLightByte;
							}
						}
					}
					break;
				case GL_ADD:
					pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_MULTI_TEXTURE_ADD2_1_1;
					if ( ( pStage->bundle[0].adjustColorsForFog == ACFF_NONE && pStage->bundle[1].adjustColorsForFog == ACFF_NONE ) || fogCollapse ) {
						if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY && pStage->bundle[1].rgbGen == CGEN_IDENTITY ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP && pStage->bundle[1].alphaGen == AGEN_SKIP ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_ADD2_IDENTITY;
							}
						}
						else if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[1].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[0].alphaGen == pStage->bundle[1].alphaGen ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP || pStage->bundle[0].alphaGen == AGEN_IDENTITY ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR;
								def.color.rgb = tr.identityLightByte;
								def.color.alpha = pStage->bundle[0].alphaGen == AGEN_IDENTITY ? 255 : tr.identityLightByte;
							}
						}
					}
					break;
				case GL_ADD_NONIDENTITY:
					pStage->tessFlags = TESS_RGBA0 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_MULTI_TEXTURE_ADD2;
					if ( ( pStage->bundle[0].adjustColorsForFog == ACFF_NONE && pStage->bundle[1].adjustColorsForFog == ACFF_NONE ) || fogCollapse ) {
						if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY && pStage->bundle[1].rgbGen == CGEN_IDENTITY ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP && pStage->bundle[1].alphaGen == AGEN_SKIP ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_ADD2_IDENTITY;
							}
						}
						else if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[1].rgbGen == CGEN_IDENTITY_LIGHTING && pStage->bundle[0].alphaGen == pStage->bundle[1].alphaGen ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP || pStage->bundle[0].alphaGen == AGEN_IDENTITY ) {
								pStage->tessFlags = TESS_ST0 | TESS_ST1;
								def.shader_type = TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR;
								def.color.rgb = tr.identityLightByte;
								def.color.alpha = pStage->bundle[0].alphaGen == AGEN_IDENTITY ? 255 : tr.identityLightByte;
							}
						}
					}
					break;
				// extended blending modes
				case GL_BLEND_MODULATE:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_MUL;
					break;
				case GL_BLEND_ADD:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_ADD;
					break;
				case GL_BLEND_ALPHA:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_ALPHA;
					break;
				case GL_BLEND_ONE_MINUS_ALPHA:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_ONE_MINUS_ALPHA;
					break;
				case GL_BLEND_MIX_ALPHA:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_MIX_ALPHA;
					break;
				case GL_BLEND_MIX_ONE_MINUS_ALPHA:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_MIX_ONE_MINUS_ALPHA;
					break;
				case GL_BLEND_DST_COLOR_SRC_ALPHA:
					pStage->tessFlags = TESS_RGBA0 | TESS_RGBA1 | TESS_ST0 | TESS_ST1;
					def.shader_type = TYPE_BLEND2_DST_COLOR_SRC_ALPHA;
					break;

				default:
					pStage->tessFlags = TESS_RGBA0 | TESS_ST0;
					def.shader_type = TYPE_SIGNLE_TEXTURE;
					if ( pStage->bundle[0].adjustColorsForFog == ACFF_NONE || fogCollapse ) {
						if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP ) {
								pStage->tessFlags = TESS_ST0;
								def.shader_type = TYPE_SIGNLE_TEXTURE_IDENTITY;
							}
						}
						else if ( pStage->bundle[0].rgbGen == CGEN_IDENTITY_LIGHTING ) {
							if ( pStage->bundle[0].alphaGen == AGEN_SKIP || pStage->bundle[0].alphaGen == AGEN_IDENTITY ) {
								pStage->tessFlags = TESS_ST0;
								def.shader_type = TYPE_SIGNLE_TEXTURE_FIXED_COLOR;
								def.color.rgb = tr.identityLightByte;
								def.color.alpha = pStage->bundle[0].alphaGen == AGEN_IDENTITY ? 255 : tr.identityLightByte;
							}
						}
						else if ( pStage->bundle[0].rgbGen == CGEN_ENTITY ) {
							if ( pStage->bundle[0].alphaGen == AGEN_ENTITY || pStage->bundle[0].alphaGen == AGEN_SKIP || pStage->bundle[0].alphaGen == AGEN_IDENTITY ) {
								pStage->tessFlags = TESS_ST0 | TESS_ENT0;
								def.shader_type = TYPE_SIGNLE_TEXTURE_ENT_COLOR;
							}
						}
					}
					break;
				}
			} // switch mtEnv3 / mtEnv

			if ( R_Q3IHVSeparateSkyStages() ) {
				/* Cloud RGB changes per original stage; constant-color pipelines cannot carry it. */
				pStage->tessFlags = TESS_RGBA0 | TESS_ST0;
				def.shader_type = TYPE_SIGNLE_TEXTURE;
			}

			for ( env_mask = 0, n = 0; n < pStage->numTexBundles; n++ ) {
				if ( pStage->bundle[n].numTexMods ) {
					continue;
				}
				if ( pStage->bundle[n].tcGen == TCGEN_ENVIRONMENT_MAPPED && ( pStage->bundle[n].lightmap == LIGHTMAP_INDEX_NONE || !tr.mergeLightmaps ) ) {
					env_mask |= (1 << n);
				}
			}

			// Elite Force maps its own way, on the CPU (tr_stvef_env.h).
			if ( env_mask == 1 && !pStage->depthFragment &&
				ri.gameId != COM_GAME_STVEF_SP && ri.gameId != COM_GAME_STVEF_MP ) {
				if ( def.shader_type >= TYPE_GENERIC_BEGIN && def.shader_type <= TYPE_GENERIC_END ) {
					def.shader_type++; // switch to *_ENV version
					shader.tessFlags |= TESS_NNN | TESS_VPOS;
					pStage->tessFlags &= ~TESS_ST0;
					pStage->tessFlags |= TESS_ENV;
					pStage->bundle[0].tcGen = TCGEN_BAD;
				}
			}

			def.mirror = qfalse;
			pStage->vk_pipeline[0] = vk_find_pipeline_ext( 0, &def, qtrue );
			def.mirror = qtrue;
			pStage->vk_mirror_pipeline[0] = vk_find_pipeline_ext( 0, &def, qfalse );

			if ( pStage->depthFragment ) {
				def.mirror = qfalse;
				def.shader_type = TYPE_SIGNLE_TEXTURE_DF;
				pStage->vk_pipeline_df = vk_find_pipeline_ext( 0, &def, qtrue );
				def.mirror = qtrue;
				def.shader_type = TYPE_SIGNLE_TEXTURE_DF;
				pStage->vk_mirror_pipeline_df = vk_find_pipeline_ext( 0, &def, qfalse );
			}

#ifdef USE_FOG_COLLAPSE
			if ( fogCollapse && tr.numFogs > 0 ) {
				Vk_Pipeline_Def fogDef;
				Vk_Pipeline_Def def_mirror;

				vk_get_pipeline_def( pStage->vk_pipeline[0], &fogDef );
				vk_get_pipeline_def( pStage->vk_mirror_pipeline[0], &def_mirror );

				fogDef.fog_stage = 1;
				def_mirror.fog_stage = 1;
				fogDef.acff = pStage->bundle[0].adjustColorsForFog;
				def_mirror.acff = pStage->bundle[0].adjustColorsForFog;

				pStage->vk_pipeline[1] = vk_find_pipeline_ext( 0, &fogDef, qfalse );
				pStage->vk_mirror_pipeline[1] = vk_find_pipeline_ext( 0, &def_mirror, qfalse );

				pStage->bundle[0].adjustColorsForFog = ACFF_NONE; // will be handled in shader from now

				shader.fogCollapse = qtrue;
			}
#endif
		}
	}
#endif // USE_VULKAN

#ifdef USE_PMLIGHT
	FindLightingBundle();
#endif

#if 1
	// try to avoid redundant per-stage computations
	Com_Memset( lastStage, 0, sizeof( lastStage ) );
	for ( i = 0; i < shader.numUnfoggedPasses - 1; i++ ) {
		if ( !stages[ i+1 ].active )
			break;
		for ( n = 0; n < NUM_TEXTURE_BUNDLES; n++ ) {
			if ( stages[ i ].bundle[ n ].image[ 0 ] != NULL ) {
				lastStage[ n ] = &stages[ i ];
			}
			if ( EqualTCgen( n, lastStage[ n ], &stages[ i+1 ] ) && (lastStage[n]->tessFlags & (TESS_ST0 << n) ) ) {
				stages[ i+1 ].tessFlags &= ~(TESS_ST0 << n);
			}
			if ( !R_Q3IHVSeparateSkyStages() && EqualRGBgen( lastStage[n], &stages[ i+1 ] ) && EqualACgen( lastStage[n], &stages[ i+1 ] ) && (lastStage[n]->tessFlags & (TESS_RGBA0 << n) ) ) {
				stages[ i+1 ].tessFlags &= ~(TESS_RGBA0 << n);
			}
		}
	}
#endif

	// make sure that amplitude for TMOD_STRETCH is not zero
	for ( i = 0; i < shader.numUnfoggedPasses; i++ ) {
		if ( !stages[i].active ) {
			continue;
		}
		for ( n = 0; n < stages[i].numTexBundles; n++ ) {
			for ( m = 0; m < stages[i].bundle[n].numTexMods; m++ ) {
				if ( stages[i].bundle[n].texMods[m].type == TMOD_STRETCH ) {
					if ( fabsf( stages[i].bundle[n].texMods[m].wave.amplitude ) < 1e-6f ) {
						if ( stages[i].bundle[n].texMods[m].wave.amplitude >= 0.0f ) {
							stages[i].bundle[n].texMods[m].wave.amplitude = 1e-6f;
						} else {
							stages[i].bundle[n].texMods[m].wave.amplitude = -1e-6f;
						}
					}
				}
			}
		}
	}

	// determine which stage iterator function is appropriate
	ComputeStageIteratorFunc();

	finished = GeneratePermanentShader();
	R_JediFinishSpriteShaders( finished, jediSpriteStages, numJediSprites );
	return finished;
}

//========================================================================================

/*
====================
FindShaderInShaderText

Scans the combined text description of all the shader files for
the given shader name.

return NULL if not found

If found, it will return a valid shader
=====================
*/
#include "../renderercommon/tr_wolfet_dynamic_shader.h"

static const char *FindShaderInShaderText( const char *shadername ) {

	const char *token, *p;

	int i, hash;

	// ET looks up its runtime definitions before the loaded shader text.
	p = R_WolfETFindDynamicShader( shadername );
	if ( p ) {
		return p;
	}

	hash = generateHashValue(shadername, MAX_SHADERTEXT_HASH);

	if(shaderTextHashTable[hash])
	{
		for (i = 0; shaderTextHashTable[hash][i]; i++)
		{
			p = shaderTextHashTable[hash][i];
			token = COM_ParseExt(&p, qtrue);
			if(!Q_stricmp(token, shadername))
				return p;
		}
	}

	return NULL;
}


qboolean R_LiquidShaderSupported( const shader_t *materialShader ) {
	int i;

	if ( !materialShader || materialShader->numUnfoggedPasses <= 0 ||
		materialShader->dfType != DFT_NONE ) {
		return qfalse;
	}
	for ( i = 0; i < materialShader->numUnfoggedPasses; i++ ) {
		const shaderStage_t *stage = materialShader->stages[i];

		/* The synthetic pass has geometry coverage and ordinary LEQUAL depth.
		 * Leave masked or unusual-depth materials entirely authored rather than
		 * filling pixels their own stages deliberately reject. */
		if ( !stage || stage->depthFragment ||
			( stage->stateBits & ( GLS_ATEST_BITS | GLS_DEPTHTEST_DISABLE |
				GLS_DEPTHFUNC_EQUAL | GLS_POLYMODE_LINE ) ) ) {
			return qfalse;
		}
	}
	return qtrue;
}


/*
==================
R_FindShaderByName

Will always return a valid shader, but it might be the
default shader if the real one can't be found.
==================
*/
shader_t *R_FindShaderByName( const char *name ) {
	char		strippedName[MAX_QPATH];
	int			hash;
	shader_t	*sh;

	if ( (name==NULL) || (name[0] == 0) ) {
		return tr.defaultShader;
	}

	COM_StripExtension(name, strippedName, sizeof(strippedName));
	if ( ri.gameId == COM_GAME_WOLFET ) {
		R_WolfETFixShaderName( strippedName );
	}

	hash = generateHashValue(strippedName, FILE_HASH_SIZE);

	//
	// see if the shader is already loaded
	//
	for (sh=hashTable[hash]; sh; sh=sh->next) {
		// NOTE: if there was no shader or image available with the name strippedName
		// then a default shader is created with lightmapIndex == LIGHTMAP_NONE, so we
		// have to check all default shaders otherwise for every call to R_FindShader
		// with that same strippedName a new default shader is created.
		if (!sh->rtcwModelDiffuse && !sh->rtcwLightMaterial && Q_stricmp(sh->name, strippedName) == 0) {
			// match found
			return sh;
		}
	}

	return tr.defaultShader;
}


/*
===============
R_CreateDefaultShading
===============
*/
static void R_CreateDefaultShading( image_t *image ) {
	if ( shader.lightmapIndex == LIGHTMAP_NONE ) {
		// dynamic colors at vertexes
		stages[0].bundle[0].image[0] = image;
		stages[0].active = qtrue;
		stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[0].bundle[0].rgbGen = CGEN_LIGHTING_DIFFUSE;
		stages[0].stateBits = GLS_DEFAULT;
	} else if ( shader.lightmapIndex == LIGHTMAP_BY_VERTEX ) {
		// explicit colors at vertexes
		stages[0].bundle[0].image[0] = image;
		stages[0].active = qtrue;
		stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
		stages[0].bundle[0].alphaGen = AGEN_SKIP;
		stages[0].stateBits = GLS_DEFAULT;
	} else if ( shader.lightmapIndex == LIGHTMAP_2D ) {
		// GUI elements
		stages[0].bundle[0].image[0] = image;
		stages[0].active = qtrue;
		stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[0].bundle[0].rgbGen = CGEN_VERTEX;
		stages[0].bundle[0].alphaGen = AGEN_VERTEX;
		stages[0].stateBits = GLS_DEPTHTEST_DISABLE |
			GLS_SRCBLEND_SRC_ALPHA |
			GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	} else if ( shader.lightmapIndex == LIGHTMAP_WHITEIMAGE ) {
		// Keep retail's two-stage fullbright structure. Besides producing the
		// same filtered texture, this lets r_vertexLight collapse the white
		// stage when both diagnostic cvars are active.
		stages[0].active = qtrue;
		stages[0].bundle[0].image[0] = tr.whiteImage;
		stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[0].bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
		stages[0].stateBits = GLS_DEFAULT;

		stages[1].active = qtrue;
		stages[1].bundle[0].image[0] = image;
		stages[1].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[1].bundle[0].rgbGen = CGEN_IDENTITY;
		stages[1].stateBits = GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO;
	} else {
		// two pass lightmap
		stages[0].bundle[0].image[0] = tr.lightmaps[shader.lightmapIndex];
		stages[0].bundle[0].lightmap = LIGHTMAP_INDEX_SHADER;
		stages[0].active = qtrue;
		stages[0].bundle[0].tcGen = TCGEN_LIGHTMAP;
		stages[0].bundle[0].rgbGen = CGEN_IDENTITY;	// lightmaps are scaled on creation
											// for identitylight
		stages[0].stateBits = GLS_DEFAULT;

		stages[1].bundle[0].image[0] = image;
		stages[1].active = qtrue;
		stages[1].bundle[0].tcGen = TCGEN_TEXTURE;
		stages[1].bundle[0].rgbGen = CGEN_IDENTITY;
		stages[1].stateBits |= GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO;
	}
}

/*
===============
R_FindShader

Will always return a valid shader, but it might be the
default shader if the real one can't be found.

In the interest of not requiring an explicit shader text entry to
be defined for every single image used in the game, three default
shader behaviors can be auto-created for any image:

If lightmapIndex == LIGHTMAP_NONE, then the image will have
dynamic diffuse lighting applied to it, as appropriate for most
entity skin surfaces.

If lightmapIndex == LIGHTMAP_2D, then the image will be used
for 2D rendering unless an explicit shader is found

If lightmapIndex == LIGHTMAP_BY_VERTEX, then the image will use
the vertex rgba modulate values, as appropriate for misc_model
pre-lit surfaces.

Other lightmapIndex values will have a lightmap stage created
and src*dest blending applied with the texture, as appropriate for
most world construction surfaces.

===============
*/
static shader_t *R_FindShaderInternal( const char *name, int lightmapIndex,
	qboolean mipRawImage, qboolean modelDiffuse, qboolean lightMaterial, int rawImageFlags ) {
	char		strippedName[MAX_QPATH];
	unsigned long hash;
	const char	*shaderText;
	image_t		*image;
	shader_t	*sh;

	if ( name[0] == '\0' ) {
		return tr.defaultShader;
	}

	// use (fullbright) vertex lighting if the bsp file doesn't have
	// lightmaps, or if an external one it names could not be loaded
	if ( lightmapIndex >= 0 && ( lightmapIndex >= tr.numLightmaps || !tr.lightmaps[lightmapIndex] ) ) {
		lightmapIndex = LIGHTMAP_BY_VERTEX;
	} else if ( lightmapIndex < LIGHTMAP_2D ) {
		// negative lightmap indexes cause stray pointers (think tr.lightmaps[lightmapIndex])
		ri.Printf( PRINT_WARNING, "WARNING: shader '%s' has invalid lightmap index of %d\n", name, lightmapIndex  );
		lightmapIndex = LIGHTMAP_BY_VERTEX;
	}

	COM_StripExtension(name, strippedName, sizeof(strippedName));
	if ( ri.gameId == COM_GAME_WOLFET ) {
		R_WolfETFixShaderName( strippedName );
	}

	hash = generateHashValue(strippedName, FILE_HASH_SIZE);

	//
	// see if the shader is already loaded
	//
	for (sh = hashTable[hash]; sh; sh = sh->next) {
		// NOTE: if there was no shader or image available with the name strippedName
		// then a default shader is created with lightmapIndex == LIGHTMAP_NONE, so we
		// have to check all default shaders otherwise for every call to R_FindShader
		// with that same strippedName a new default shader is created.
		if ( sh->rtcwModelDiffuse == modelDiffuse && sh->rtcwLightMaterial == lightMaterial &&
			 (sh->lightmapSearchIndex == lightmapIndex || sh->defaultShader) && !Q_stricmp(sh->name, strippedName)) {
			// match found
			return sh;
		}
	}

	InitShader( strippedName, lightmapIndex );
	shader.rtcwModelDiffuse = modelDiffuse;
	shader.rtcwLightMaterial = lightMaterial;

	// FIXME: set these "need" values appropriately
	//shader.needsNormal = qtrue;
	//shader.needsST1 = qtrue;
	//shader.needsST2 = qtrue;
	//shader.needsColor = qtrue;

	//
	// attempt to define shader from an explicit parameter file
	//
	shaderText = FindShaderInShaderText( strippedName );
	if ( shaderText ) {
		// enable this when building a pak file to get a global list
		// of all explicit shaders
		if ( r_printShaders->integer ) {
			ri.Printf( PRINT_ALL, "*SHADER* %s\n", name );
		}

		if ( !ParseShader( &shaderText ) ) {
			// an IHV Test script without stages goes on to find its image
			if ( !s_q3ihvStagelessImage ) {
				// had errors, so use default shader
				shader.defaultShader = qtrue;
				return FinishShader();
			}
		}

		// an Enemy Territory shader mapped implicitly goes on to find its image
		else if ( !s_wolfetImplicitMap[0] ) {
			return FinishShader();
		}
	}

	//
	// if not defined in the in-memory shader descriptions,
	// look for a single supported image file
	//
	{
		imgFlags_t flags;

		flags = IMGFLAG_NONE;

		if ( ri.gameId == COM_GAME_WOLFET )
		{
			// ET keeps an implicit shader's own mip keywords, and a shader
			// registered without mipmaps never has them
			if ( !mipRawImage ) {
				shader.noMipMaps = qtrue;
				shader.noPicMip = qtrue;
			}
			if ( !shader.noMipMaps )
				flags |= IMGFLAG_MIPMAP;
			if ( !shader.noPicMip )
				flags |= IMGFLAG_PICMIP;
			if ( !mipRawImage )
				flags |= IMGFLAG_CLAMPTOEDGE;
		}
		else if ( rawImageFlags >= 0 )
		{
			// the caller chose the image's flags (R_FindAliceSurfaceShader)
			flags = (imgFlags_t)rawImageFlags;
			// r_picmipFilter still decides picmip, as InitShader decided it for
			// a script naming the same image: a TIKI model's skin would
			// otherwise keep or lose picmip by whichever shader loaded it first
			if ( ( COM_GAME_ID_IS_RITUAL( ri.gameId ) || ri.gameId == COM_GAME_MOHAA ) && shader.noPicMip ) {
				flags = (imgFlags_t)( flags & ~IMGFLAG_PICMIP );
			}
		}
		else if (mipRawImage)
		{
			flags |= IMGFLAG_MIPMAP;
			if ( !shader.noPicMip )
				flags |= IMGFLAG_PICMIP;
		}
		else
		{
			flags |= IMGFLAG_CLAMPTOEDGE;
		}

		image = R_FindShaderImage( R_WolfETImplicitImage( name ), flags );
		if ( !image ) {
			ri.Printf( PRINT_DEVELOPER, "Shader image unavailable for: %s\n", name );
			shader.defaultShader = qtrue;
			return FinishShader();
		}
	}

	//
	// create the default shading commands
	//
	if ( ri.gameId == COM_GAME_WOLFET ) {
		R_CreateWolfETDefaultShading( image );
	} else {
		R_CreateDefaultShading( image );
	}

	return FinishShader();
}


shader_t *R_FindShader( const char *name, int lightmapIndex, qboolean mipRawImage ) {
	return R_FindShaderInternal( name, lightmapIndex, mipRawImage, qfalse, qfalse, -1 );
}

/*
===============
R_FindAliceSurfaceShader

The shader for a surface of an American McGee's Alice model. A surface's
`nomipmaps` and `nopicmip` flags each turn off their own half of a raw
image's treatment, and the image always repeats: retail's model loader
passes both to its R_FindShader with wrapping on (alice.exe
0x0048989a..0x004898be into 0x0048afe0), whose image lookup is the only
part that reads them (0x0048b2ad..0x0048b2d8). A shader with a script
ignores them, as it does there.
===============
*/
shader_t *R_FindAliceSurfaceShader( const char *name, qboolean mipmaps, qboolean picmip ) {
	return R_FindShaderInternal( name, LIGHTMAP_NONE, qtrue, qfalse, qfalse,
		( mipmaps ? IMGFLAG_MIPMAP : 0 ) | ( picmip ? IMGFLAG_PICMIP : 0 ) );
}

shader_t *R_FindRTCWLightShader( const char *name ) {
	return R_FindShaderInternal( name, LIGHTMAP_2D, qtrue, qfalse, qtrue, -1 );
}

shader_t *R_FindModelShader( const char *name, qboolean mipRawImage ) {
	return R_FindShaderInternal( name, LIGHTMAP_NONE, mipRawImage, qtrue, qfalse, -1 );
}

qhandle_t RE_RegisterShaderFromImage(const char *name, int lightmapIndex, image_t *image, qboolean mipRawImage) {
	unsigned long hash;
	shader_t	*sh;

	hash = generateHashValue(name, FILE_HASH_SIZE);

	// probably not necessary since this function
	// only gets called from tr_font.c with lightmapIndex == LIGHTMAP_2D
	// but better safe than sorry.
	if ( lightmapIndex >= tr.numLightmaps ) {
		lightmapIndex = LIGHTMAP_WHITEIMAGE;
	}

	//
	// see if the shader is already loaded
	//
	for (sh=hashTable[hash]; sh; sh=sh->next) {
		// NOTE: if there was no shader or image available with the name strippedName
		// then a default shader is created with lightmapIndex == LIGHTMAP_NONE, so we
		// have to check all default shaders otherwise for every call to R_FindShader
		// with that same strippedName a new default shader is created.
		if ( !sh->rtcwModelDiffuse && !sh->rtcwLightMaterial &&
			 (sh->lightmapSearchIndex == lightmapIndex || sh->defaultShader) && !Q_stricmp(sh->name, name)) {
			// match found
			return sh->index;
		}
	}

	InitShader( name, lightmapIndex );

	// FIXME: set these "need" values appropriately
	//shader.needsNormal = qtrue;
	//shader.needsST1 = qtrue;
	//shader.needsST2 = qtrue;
	//shader.needsColor = qtrue;

	//
	// create the default shading commands
	//
	R_CreateDefaultShading( image );

	sh = FinishShader();

	return sh->index;
}


/*
====================
RE_RegisterShaderLightMap

This is the exported shader entry point for the rest of the system
It will always return an index that will be valid.

This should really only be used for explicit shaders, because there is no
way to ask for different implicit lighting modes (vertex, lightmap, etc)
====================
*/
qhandle_t RE_RegisterShaderLightMap( const char *name, int lightmapIndex ) {
	shader_t	*sh;

	if ( strlen( name ) >= MAX_QPATH ) {
		ri.Printf( PRINT_ALL, "Shader name exceeds MAX_QPATH\n" );
		return 0;
	}

	sh = R_FindShader( name, lightmapIndex, qtrue );

	// we want to return 0 if the shader failed to
	// load for some reason, but R_FindShader should
	// still keep a name allocated for it, so if
	// something calls RE_RegisterShader again with
	// the same name, we don't try looking for it again
	if ( sh->defaultShader ) {
		return 0;
	}

	return sh->index;
}


/*
====================
RE_RegisterShader

This is the exported shader entry point for the rest of the system
It will always return an index that will be valid.

This should really only be used for explicit shaders, because there is no
way to ask for different implicit lighting modes (vertex, lightmap, etc)
====================
*/
qhandle_t RE_RegisterShader( const char *name ) {
	shader_t	*sh;

	if ( !name ) {
		ri.Printf( PRINT_ALL, "NULL shader\n" );
		return 0;
	}

	if ( strlen( name ) >= MAX_QPATH ) {
		ri.Printf( PRINT_ALL, "Shader name exceeds MAX_QPATH\n" );
		return 0;
	}

	if ( name[0] == '<' ) {
		sh = R_FindShaderByName( name );
		if ( sh != tr.defaultShader && !Q_stricmp( sh->name, name ) ) {
			return sh->index;
		}
	}

	sh = R_FindShader( name, LIGHTMAP_2D, qtrue );

	// we want to return 0 if the shader failed to
	// load for some reason, but R_FindShader should
	// still keep a name allocated for it, so if
	// something calls RE_RegisterShader again with
	// the same name, we don't try looking for it again
	if ( sh->defaultShader ) {
		return 0;
	}

	return sh->index;
}


/*
====================
RE_RegisterShaderNoMip

For menu graphics that should never be picmiped
====================
*/
qhandle_t RE_RegisterShaderNoMip( const char *name ) {
	shader_t	*sh;

	if ( strlen( name ) >= MAX_QPATH ) {
		ri.Printf( PRINT_ALL, "Shader name exceeds MAX_QPATH\n" );
		return 0;
	}

	if ( name[0] == '<' ) {
		sh = R_FindShaderByName( name );
		if ( sh != tr.defaultShader && !Q_stricmp( sh->name, name ) ) {
			return sh->index;
		}
	}

	sh = R_FindShader( name, LIGHTMAP_2D, qfalse );

	// we want to return 0 if the shader failed to
	// load for some reason, but R_FindShader should
	// still keep a name allocated for it, so if
	// something calls RE_RegisterShader again with
	// the same name, we don't try looking for it again
	if ( sh->defaultShader ) {
		return 0;
	}

	return sh->index;
}
/*
====================
RE_RegisterShader3D

Elite Force's cgame registers some effect shaders for the 3D scene. An image
without a script then becomes a vertex-lit, depth-tested surface with mipmaps,
under a handle apart from the 2D registration of the same name (stvoyHM.exe
0x4685a0).
====================
*/
qhandle_t RE_RegisterShader3D( const char *name ) {
	shader_t	*sh;

	if ( strlen( name ) >= MAX_QPATH ) {
		ri.Printf( PRINT_ALL, "Shader name exceeds MAX_QPATH\n" );
		return 0;
	}

	sh = R_FindShader( name, LIGHTMAP_NONE, qtrue );
	if ( sh->defaultShader ) {
		return 0;
	}

	return sh->index;
}


/*
====================
R_GetShaderByHandle

When a handle is passed in by another module, this range checks
it and returns a valid (possibly default) shader_t to be used internally.
====================
*/
shader_t *R_GetShaderByHandle( qhandle_t hShader ) {
	if ( hShader < 0 ) {
	  ri.Printf( PRINT_WARNING, "R_GetShaderByHandle: out of range hShader '%d'\n", hShader );
		return tr.defaultShader;
	}
	if ( hShader >= tr.numShaders ) {
		ri.Printf( PRINT_WARNING, "R_GetShaderByHandle: out of range hShader '%d'\n", hShader );
		return tr.defaultShader;
	}
	return tr.shaders[hShader];
}

/*
===============
R_ShaderList_f

Dump information on all valid shaders to the console
A second parameter will cause it to print in sorted order
===============
*/
void	R_ShaderList_f (void) {
	int			i;
	int			count;
	const shader_t *sh;

	ri.Printf (PRINT_ALL, "-----------------------\n");

	count = 0;
	for ( i = 0 ; i < tr.numShaders ; i++ ) {
		if ( ri.Cmd_Argc() > 1 ) {
			sh = tr.sortedShaders[i];
		} else {
			sh = tr.shaders[i];
		}

		ri.Printf( PRINT_ALL, "%i ", sh->numUnfoggedPasses );

		if ( sh->lightmapIndex >= 0 ) {
			ri.Printf (PRINT_ALL, "L ");
		} else {
			ri.Printf (PRINT_ALL, "  ");
		}
		if ( sh->multitextureEnv ) {
			ri.Printf( PRINT_ALL, "MT(x) " ); // TODO: per-stage statistics?
		} else {
			ri.Printf( PRINT_ALL, "      " );
		}
		if ( sh->explicitlyDefined ) {
			ri.Printf( PRINT_ALL, "E " );
		} else {
			ri.Printf( PRINT_ALL, "  " );
		}

		if ( sh->optimalStageIteratorFunc == RB_StageIteratorGeneric ) {
			ri.Printf( PRINT_ALL, "gen " );
		} else if ( sh->optimalStageIteratorFunc == RB_StageIteratorSky ) {
			ri.Printf( PRINT_ALL, "sky " );
		} else {
			ri.Printf( PRINT_ALL, "    " );
		}

		if ( sh->defaultShader ) {
			ri.Printf( PRINT_ALL, ": %s (DEFAULTED)\n", sh->name );
		} else {
			ri.Printf( PRINT_ALL, ": %s\n", sh->name );
		}
		count++;
	}
	ri.Printf (PRINT_ALL, "%i total shaders\n", count);
	ri.Printf (PRINT_ALL, "------------------\n");
}


#define	MAX_SHADER_FILES 16384

static int loadShaderBuffers( char **shaderFiles, const int numShaderFiles, char **buffers, const char *directory )
{
	char filename[MAX_QPATH+8];
	char shaderName[MAX_QPATH];
	const char *p, *token;
	long summand, sum = 0;
	int shaderLine;
	int i;
	const char *shaderStart;
	qboolean denyErrors;

	// load and parse shader files
	for ( i = 0; i < numShaderFiles; i++ )
	{
		Com_sprintf( filename, sizeof( filename ), "%s/%s", directory, shaderFiles[i] );
		//ri.Printf( PRINT_DEVELOPER, "...loading '%s'\n", filename );
		summand = ri.FS_ReadFile( filename, (void **)&buffers[i] );

		if ( !buffers[i] )
			ri.Error( ERR_DROP, "Couldn't load %s", filename );

		if ( ri.gameId == COM_GAME_RTCW_SP || ri.gameId == COM_GAME_RTCW_MP ) {
			sum += R_RTCWNormalizeShaderText( buffers[i], filename );
			continue;
		}

		R_Q3IHVRepairShaderText( buffers[i], summand, filename );
		R_Q3TestRepairShaderText( buffers[i], summand, filename );

		// comment some buggy shaders from pak0
		if ( summand == 35910 && strcmp( shaderFiles[i], "sky.shader" ) == 0 )
		{
			if ( memcmp( buffers[i] + 0x3D3E, "\tcloudparms ", 12 ) == 0 )
			{
				memcpy( buffers[i] + 0x27D7, "/*", 2 );
				memcpy( buffers[i] + 0x2A93, "*/", 2 );

				memcpy( buffers[i] + 0x3CA9, "/*", 2 );
				memcpy( buffers[i] + 0x3FC2, "*/", 2 );
			}
		}
		else if ( summand == 116073 && strcmp( shaderFiles[i], "sfx.shader" ) == 0 )
		{
			if ( memcmp( buffers[i] + 93457, "textures/sfx/xfinalfog\r\n", 24 ) == 0 )
			{
				memcpy( buffers[i] + 93457, "/*", 2 );
				memcpy( buffers[i] + 93663, "*/", 2 );
			}
		}

		p = buffers[i];
		COM_BeginParseSession( filename );

		shaderStart = NULL;
		denyErrors = qfalse;

		while ( 1 )
		{
			token = COM_ParseExt( &p, qtrue );

			if ( !*token )
				break;

			Q_strncpyz( shaderName, token, sizeof( shaderName ) );
			shaderLine = COM_GetCurrentParseLine();

			token = COM_ParseExt( &p, qtrue );
			if ( token[0] != '{' || token[1] != '\0' )
			{
				ri.Printf( PRINT_DEVELOPER, "File %s: shader \"%s\" " \
					"on line %d missing opening brace", filename, shaderName, shaderLine );
				if ( token[0] )
					ri.Printf( PRINT_DEVELOPER, " (found \"%s\" on line %d)\n", token, COM_GetCurrentParseLine() );
				else
					ri.Printf( PRINT_DEVELOPER, "\n" );

				if ( denyErrors || !p )
				{
					ri.Printf( PRINT_WARNING, "Ignoring entire file '%s' due to error.\n", filename );
					ri.FS_FreeFile( buffers[i] );
					buffers[i] = NULL;
					break;
				}

				SkipRestOfLine( &p );
				shaderStart = p;
				continue;
			}

			if ( !SkipBracedSection( &p, 1 ) )
			{
				ri.Printf(PRINT_WARNING, "WARNING: Ignoring shader file %s. Shader \"%s\" " \
					"on line %d missing closing brace.\n", filename, shaderName, shaderLine );
				ri.FS_FreeFile( buffers[i] );
				buffers[i] = NULL;
				break;
			}

			denyErrors = qtrue;
		}

		if ( buffers[ i ] ) {
			if ( shaderStart ) {
				summand -= (shaderStart - buffers[i]);
				if ( summand >= 0 ) {
					memmove( buffers[i], shaderStart, summand + 1 );
				}
			}
			//sum += summand;
			sum += COM_Compress( buffers[ i ] );
		}
	}

	return sum;
}


/*
====================
ScanAndLoadShaderFiles

Finds and loads all .shader files, combining them into
a single large text block that can be scanned for shader names
=====================
*/
static void ScanAndLoadShaderFiles( void )
{
	char **shaderFiles, **shaderxFiles, **profileShaderFiles = NULL;
	char **profileBuffers = NULL;
	int numProfileShaderFiles = 0;
	char *buffers[MAX_SHADER_FILES];
	char *xbuffers[MAX_SHADER_FILES];
	int numShaderFiles, numShaderxFiles;
	int i;
	const char *token, *hashMem;
	char *textEnd;
	const char *p, *oldp;
	int shaderTextHashTableSizes[MAX_SHADERTEXT_HASH], hash, size;

	long sum = 0;

	// Both Jedi titles author their shaders in this directory in SP and MP. Keep the engine
	// scripts and extended shaders available as supplements to the same parser.
	if ( ri.gameId == COM_GAME_JKA_SP || ri.gameId == COM_GAME_JKA_MP ||
		ri.gameId == COM_GAME_JK2_SP || ri.gameId == COM_GAME_JK2_MP ) {
		profileShaderFiles = ri.FS_ListFiles( "shaders", ".shader", &numProfileShaderFiles );
	}

	// scan for legacy shader files
	shaderFiles = ri.FS_ListFiles( "scripts", ".shader", &numShaderFiles );

	if ( 1 ) {
		// if ARB shaders available - scan for extended shader files
		shaderxFiles = ri.FS_ListFiles( "scripts", ".shaderx", &numShaderxFiles );
	} else {
		shaderxFiles = NULL;
		numShaderxFiles = 0;
	}

	if ( (!shaderFiles || !numShaderFiles) && (!shaderxFiles || !numShaderxFiles)
		&& (!profileShaderFiles || !numProfileShaderFiles) ) {
		ri.Printf( PRINT_WARNING, "WARNING: no shader files found\n" );
		return;
	}

	if ( numShaderFiles > MAX_SHADER_FILES ) {
		numShaderFiles = MAX_SHADER_FILES;
	}
	if ( numShaderxFiles > MAX_SHADER_FILES ) {
		numShaderxFiles = MAX_SHADER_FILES;
	}

	if ( numProfileShaderFiles > MAX_SHADER_FILES ) numProfileShaderFiles = MAX_SHADER_FILES;
	if ( numProfileShaderFiles ) {
		profileBuffers = (char **)ri.Malloc( numProfileShaderFiles * sizeof( profileBuffers[0] ) );
	}

	sum = 0;
	sum += loadShaderBuffers( profileShaderFiles, numProfileShaderFiles, profileBuffers, "shaders" );
	sum += loadShaderBuffers( shaderxFiles, numShaderxFiles, xbuffers, "scripts" );
	sum += loadShaderBuffers( shaderFiles, numShaderFiles, buffers, "scripts" );

	// build single large buffer
	s_shaderText = ri.Hunk_Alloc( sum + (numShaderxFiles + numShaderFiles + numProfileShaderFiles)*2 + 1, h_low );
	s_shaderText[ 0 ] = s_shaderText[ sum + (numShaderxFiles + numShaderFiles + numProfileShaderFiles)*2 ] = '\0';

	textEnd = s_shaderText;

	// Authored profile shaders precede supplements; the existing hash builder
	// searches later definitions first, preserving engine and user overrides.
	for ( i = numProfileShaderFiles - 1; i >= 0; i-- ) {
		if ( profileBuffers[i] ) {
			textEnd = Q_stradd( textEnd, profileBuffers[i] );
			textEnd = Q_stradd( textEnd, "\n" );
			ri.FS_FreeFile( profileBuffers[i] );
		}
	}
	if ( profileBuffers ) ri.Free( profileBuffers );
	if ( profileShaderFiles ) ri.FS_FreeFileList( profileShaderFiles );

	// free in reverse order, so the temp files are all dumped
	// legacy shaders
	for ( i = numShaderFiles - 1; i >= 0 ; i-- ) {
		if ( buffers[ i ] ) {
			textEnd = Q_stradd( textEnd, buffers[ i ] );
			textEnd = Q_stradd( textEnd, "\n" );
			ri.FS_FreeFile( buffers[ i ] );
		}
	}

	// if shader text >= s_extensionOffset then it is an extended shader
	// normal shaders will never encounter that
	s_extensionOffset = textEnd;

	// extended shaders
	for ( i = numShaderxFiles - 1; i >= 0 ; i-- ) {
		if ( xbuffers[ i ] ) {
			textEnd = Q_stradd( textEnd, xbuffers[ i ] );
			textEnd = Q_stradd( textEnd, "\n" );
			ri.FS_FreeFile( xbuffers[ i ] );
		}
	}

	// free up memory
	if ( shaderxFiles )
		ri.FS_FreeFileList( shaderxFiles );
	if ( shaderFiles )
		ri.FS_FreeFileList( shaderFiles );

	//COM_Compress( s_shaderText );
	Com_Memset( shaderTextHashTableSizes, 0, sizeof( shaderTextHashTableSizes ) );
	size = 0;

	p = s_shaderText;
	// look for shader names
	while ( 1 ) {
		token = COM_ParseExt( &p, qtrue );
		if ( token[0] == 0 ) {
			break;
		}
		hash = generateHashValue(token, MAX_SHADERTEXT_HASH);
		shaderTextHashTableSizes[hash]++;
		size++;
		SkipBracedSection(&p, 0);
	}

	size += MAX_SHADERTEXT_HASH;

	hashMem = ri.Hunk_Alloc( size * sizeof(char *), h_low );

	for (i = 0; i < MAX_SHADERTEXT_HASH; i++) {
		shaderTextHashTable[i] = (const char **) hashMem;
		hashMem = ((char *) hashMem) + ((shaderTextHashTableSizes[i] + 1) * sizeof(char *));
	}

	p = s_shaderText;
	// look for shader names
	while ( 1 ) {
		oldp = p;
		token = COM_ParseExt( &p, qtrue );
		if ( token[0] == 0 ) {
			break;
		}

		hash = generateHashValue(token, MAX_SHADERTEXT_HASH);
		shaderTextHashTable[hash][--shaderTextHashTableSizes[hash]] = (char*)oldp;

		SkipBracedSection(&p, 0);
	}
}


/*
====================
CreateInternalShaders
====================
*/
#include "../renderercommon/tr_q3_ihv_particle_shader.h"
#include "../renderercommon/tr_q3_ihv_overlay_shader.h"
#include "../renderercommon/tr_q3_ihv_beam_shader.h"

static void CreateInternalShaders( void ) {
	tr.numShaders = 0;

	// init the default shader
	InitShader( "<default>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.defaultImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].stateBits = GLS_DEFAULT;
	tr.defaultShader = FinishShader();

	InitShader( "<white>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.whiteImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
	stages[0].stateBits = GLS_DEPTHTEST_DISABLE | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	tr.whiteShader = FinishShader();

	/* Alice and F.A.K.K.2 additive 2D box (alice.exe DrawAddBox 0x00499250,
	 * GL_State 0x422 = depth-test off, ONE / ONE). */
	InitShader( "<aliceAdditiveWhite>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.whiteImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
	stages[0].stateBits = GLS_DEPTHTEST_DISABLE | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	tr.aliceAdditiveWhiteShader = FinishShader();

	// shadow shader is just a marker
	InitShader( "<stencil shadow>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.defaultImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].stateBits = GLS_DEFAULT;
	shader.sort = SS_STENCIL_SHADOW;
	tr.shadowShader = FinishShader();

	InitShader( "<fnql_enemy_rim>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.whiteImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].stateBits = GLS_DEPTHFUNC_EQUAL | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE;
	shader.sort = SS_BLEND1;
	tr.enemyRimShader = FinishShader();

	InitShader( "<fnql_enemy_outline>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.whiteImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].stateBits = GLS_DEPTHFUNC_EQUAL | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	shader.sort = SS_DECAL;
	tr.enemyOutlineShader = FinishShader();

	InitShader( "<cinematic>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = tr.defaultImage; // will be updated by specific cinematic images
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].bundle[0].rgbGen = CGEN_IDENTITY_LIGHTING;
	stages[0].stateBits = GLS_DEPTHTEST_DISABLE;
	tr.cinematicShader = FinishShader();
	R_CreateIHVParticleShader();
	R_CreateIHVBeamShader();
}

/* SP raw images ignore source alpha and the UI's current drawing color. */
shader_t *R_CreateSTVEFRawShader( const char *name, image_t *image ) {
	InitShader( name, LIGHTMAP_NONE );
	shader.cullType = CT_TWO_SIDED;
	stages[0].bundle[0].image[0] = image;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
	stages[0].stateBits = GLS_DEPTHTEST_DISABLE;
	return FinishShader();
}



/*
====================
CreateExternalShaders
====================
*/
static void CreateExternalShaders( void ) {
	image_t *lensFlareImage = tr.dlightImage;

	tr.projectionShadowShader = R_FindShader( "projectionShadow", LIGHTMAP_NONE, qtrue );
	tr.flareShader = R_FindShader( "flareShader", LIGHTMAP_NONE, qtrue );
	tr.rtcwSpotFlareShader = ri.gameId == COM_GAME_RTCW_SP ? R_FindShader( "spotLight", LIGHTMAP_NONE, qtrue ) : tr.flareShader;

	// Hack to make fogging work correctly on flares. Fog colors are calculated
	// in tr_flare.c already.
	if(!FnRTCWCoronaProfile( ri.gameId ) && !tr.flareShader->defaultShader)
	{
		int index;

		for(index = 0; index < tr.flareShader->numUnfoggedPasses; index++)
		{
			tr.flareShader->stages[index]->bundle[0].adjustColorsForFog = ACFF_NONE;
			tr.flareShader->stages[index]->stateBits |= GLS_DEPTHTEST_DISABLE;
		}

		if ( tr.flareShader->numUnfoggedPasses > 0 && tr.flareShader->stages[0] &&
			tr.flareShader->stages[0]->bundle[0].image[0] ) {
			lensFlareImage = tr.flareShader->stages[0]->bundle[0].image[0];
		}
	}

	InitShader( "<fnql_lens_flare>", LIGHTMAP_NONE );
	stages[0].bundle[0].image[0] = lensFlareImage;
	stages[0].bundle[0].tcGen = TCGEN_TEXTURE;
	stages[0].active = qtrue;
	stages[0].bundle[0].rgbGen = CGEN_EXACT_VERTEX;
	stages[0].bundle[0].adjustColorsForFog = ACFF_NONE;
	stages[0].stateBits = GLS_DEPTHTEST_DISABLE | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	shader.sort = SS_BLEND1;
	tr.lensFlareShader = FinishShader();

	// Enemy Territory names its sun per map, with a sunshader directive,
	// and ships no image for the stock one.
	// Medal of Honor defines no "sun" either: its sun is each map's lens
	// flare (tr_alice.c). Ritual's engines look none up: alice.exe and
	// fakk2.exe 1.02 name "sun" only as a lens-flare section, Alice ships
	// no such shader, and F.A.K.K.2's is its sky model's (fx_edensky2.tik).
	tr.sunShader = ri.gameId == COM_GAME_WOLFET || ri.gameId == COM_GAME_MOHAA ||
		COM_GAME_ID_IS_RITUAL( ri.gameId ) ? NULL : R_FindShader( "sun", LIGHTMAP_NONE, qtrue );
}


/*
==================
R_InitShaders
==================
*/
void R_InitShaders( void ) {
	ri.Printf( PRINT_ALL, "Initializing Shaders\n" );

	Com_Memset(hashTable, 0, sizeof(hashTable));
#if defined(USE_VULKAN) && defined(USE_VULKAN_RT)
	R_RtClearCompanionMissCache();
#endif

	CreateInternalShaders();

#ifdef FNTECH3_RENDERER_PROFILE_H
	{
		comProfileToken_t profScan;
		R_ProfileBegin( &profScan, COM_PROF_CAT_LOAD, "load.render.shader_scan", "vk",
			0u, 0u, 0u, 0, COM_PROF_FLAG_LOAD_STAGE );
		ScanAndLoadShaderFiles();
		R_ProfileEnd( &profScan, 1u, 0u, 0, 0, COM_PROF_OUTCOME_OK );
	}
#else
	ScanAndLoadShaderFiles();
#endif

	CreateExternalShaders();
}
