// The path tracer's per-pixel work, shared by the ray-tracing pipeline
// (rt_main.rgen) and the compute backend (rt_trace.comp): primary
// visibility, material evaluation, direct light from the map's own lights,
// indirect bounces, glossy/liquid reflections, and the signals the denoiser
// and composite need.
//
// Shading happens in the raster renderer's framebuffer units: a material's
// stages give its reflectance with the lighting term white, irradiance is in
// lightmap units, and reflectance * irradiance is the colour the raster
// renderer would draw with that irradiance in its lightmap.
//
// Requires: rt_common.glsl, rt_bindings.glsl, rt_material.glsl,
// rt_geometry.glsl and a tracing backend (rt_trace_hw.glsl or
// rt_trace_sw.glsl) providing payload, trace_radiance and
// rt_trace_shadow_mask.

#ifndef RT_PATH_GLSL
#define RT_PATH_GLSL

#include "rt_signal_packing.glsl"
#include "rt_liquid.glsl"

layout(set = 0, binding = 12, rgba16f) uniform image2D u_outColor;		// direct diffuse irradiance, a: reactive
layout(set = 0, binding = 13, rgba16f) uniform image2D u_outSpecular;	// specular radiance, a: reflHitT
layout(set = 0, binding = 14, r32ui) uniform uimage2D u_outReflectance;	// RGB9E5 linear/display reflectance
layout(set = 0, binding = 15, rg32ui) uniform uimage2D u_outNormalDepth;
layout(set = 0, binding = 16, rgba16f) uniform image2D u_outEmission;	// alpha: the view fog's visibility
layout(set = 0, binding = 17, rg32ui) uniform uimage2D u_outMotion;
layout(set = 0, binding = 18, r32ui) uniform uimage2D u_outInfo;
layout(set = 0, binding = 19, rgba16f) uniform image2D u_outIndirect;	// alpha: valid sample's inverse density, 0 if skipped

// Shadow rays from the first-person weapon ignore the viewer's own body,
// which the weapon sits inside.
uint g_shadowMask = RT_MASK_SHADOW;
uint g_lightReuseMaterial = 0u; // nonzero only while shading the primary hit
ivec2 g_pixel = ivec2(0);

// the sky's light samples (rt_lighting.glsl) take the sky's own colour
#include "rt_sky.glsl"
#include "rt_lighting.glsl"

// A glossy reflection that meets a q3map surface light is weighed against the
// light sampler, which reaches the same light (multiple importance sampling,
// balance heuristic; Veach 1997): the primary hit's light sample and the
// point, normals, view direction and GGX alpha its reflection leaves from.
bool g_misLights = false;	// the primary hit sampled lights for a reflecting point
bool g_mis = false;			// and its reflection ray is being traced
// The secondary ray being traced left a liquid's interface along its one
// reflected or transmitted direction (a delta path): nothing at the interface
// sampled the lights its hit shows, so the hit shows them itself.
bool g_delta = false;
RtLightChoice g_misChoice;
vec3 g_misP;
vec3 g_misN;
vec3 g_misNg;
vec3 g_misV;
float g_misAlpha;
// the raster pass's fog equation (RTCW's and ET's global fog, Alice's far plane)
#include "../../renderercommon/rtcw_fog.glsl"

vec3 camera_ray(vec2 pixel, vec2 size)
{
	vec2 ndc = (pixel / size) * 2.0 - 1.0;
	ndc.y = -ndc.y;
	vec3 dir = u_frame.camForward.xyz +
		ndc.x * u_frame.camOrigin.w * u_frame.camRight.xyz +
		ndc.y * u_frame.camForward.w * u_frame.camUp.xyz;
	return normalize(dir);
}

// camera_ray's change per pixel along x and y, for its normalised result dir
void camera_ray_differentials(vec3 dir, vec2 size, out vec3 dDdx, out vec3 dDdy)
{
	vec3 ddx = u_frame.camRight.xyz * (2.0 * u_frame.camOrigin.w / size.x);
	vec3 ddy = -u_frame.camUp.xyz * (2.0 * u_frame.camForward.w / size.y);
	// the unnormalised direction's length is 1 / cos(angle to forward)
	float invLength = max(dot(dir, u_frame.camForward.xyz), 1e-3);
	dDdx = (ddx - dir * dot(dir, ddx)) * invLength;
	dDdy = (ddy - dir * dot(dir, ddy)) * invLength;
}

bool project_previous(vec3 worldPos, out vec2 prevUv)
{
	vec3 d = worldPos - u_frame.prevCamOrigin.xyz;
	float z = dot(d, u_frame.prevCamForward.xyz);
	if (z <= 1e-3) {
		prevUv = vec2(-1.0);
		return false;
	}
	float x = dot(d, u_frame.prevCamRight.xyz) / (z * max(u_frame.prevCamOrigin.w, 1e-4));
	float y = dot(d, u_frame.prevCamUp.xyz) / (z * max(u_frame.prevCamForward.w, 1e-4));
	prevUv = vec2(x * 0.5 + 0.5, 0.5 - y * 0.5);
	return true;
}

// Standard GGX / height-correlated Smith terms (Walter et al. 2007; Heitz 2014).
float ggx_d(float NdotH, float alpha)
{
	float a2 = alpha * alpha;
	float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
	return a2 / max(PI * d * d, 1e-8);
}

float smith_lambda(float NdotX, float alpha)
{
	float a2 = alpha * alpha;
	float cos2 = max(NdotX * NdotX, 1e-8);
	return 0.5 * (sqrt(1.0 + a2 * (1.0 - cos2) / cos2) - 1.0);
}

float smith_g1(float NdotX, float alpha)
{
	return 1.0 / (1.0 + smith_lambda(NdotX, alpha));
}

float smith_g2(float NdotL, float NdotV, float alpha)
{
	return 1.0 / (1.0 + smith_lambda(NdotL, alpha) + smith_lambda(NdotV, alpha));
}

// Tightest spherical-cap lower bound factor k for bounded GGX VNDF reflections
// (Tokuyoshi & Eto 2024; Dupuy & Benyoub 2023).
float ggx_vndf_bound_k(float NdotV, float alpha)
{
	float a2 = alpha * alpha;
	float sinV = sqrt(max(1.0 - NdotV * NdotV, 0.0));
	float s = 1.0 + sinV;
	float s2 = s * s;
	return (1.0 - a2) * s2 / max(s2 + a2 * NdotV * NdotV, 1e-8);
}

// Specular reflectance for a light direction, in the same units as the
// diffuse term (which folds Lambert's 1 / pi into the light).
vec3 specular_weight(vec3 N, vec3 V, vec3 L, float roughness, vec3 F0)
{
	float NdotL = dot(N, L);
	float NdotV = dot(N, V);
	if (NdotL <= 0.0 || NdotV <= 0.0) {
		return vec3(0.0);
	}
	vec3 H = normalize(V + L);
	float alpha = max(roughness * roughness, 0.002);
	// V.H can round past 1, and pow's base must not be negative
	vec3 F = F0 + (1.0 - F0) * pow(clamp(1.0 - dot(V, H), 0.0, 1.0), 5.0);
	float D = ggx_d(max(dot(N, H), 0.0), alpha);
	float G2 = smith_g2(NdotL, NdotV, alpha);
	return PI * F * (D * G2 / (4.0 * NdotL * NdotV));
}

// The bounded GGX VNDF reflection sampler's exact solid-angle density of L.
float ggx_reflection_pdf(vec3 N, vec3 Ng, vec3 V, vec3 L, float alpha)
{
	float NdotL = dot(N, L);
	float NdotV = dot(N, V);
	if (NdotL <= 0.0 || NdotV <= 0.0 || dot(Ng, L) <= 0.0) {
		return 0.0;
	}
	vec3 H = normalize(V + L);
	float NdotH = dot(N, H);
	if (NdotH <= 0.0) {
		return 0.0;
	}
	float a2 = alpha * alpha;
	float lenV = sqrt(a2 * max(1.0 - NdotV * NdotV, 0.0) + NdotV * NdotV);
	float k = ggx_vndf_bound_k(NdotV, alpha);
	return ggx_d(NdotH, alpha) / max(2.0 * (lenV + k * NdotV), 1e-8);
}

// Sample a reflected direction L from the bounded GGX VNDF (Dupuy & Benyoub 2023;
// Tokuyoshi & Eto 2024). Returns the strictly bounded throughput factor
// G2 * (||V'|| + k * NdotV) / (2 * NdotV) <= 1.0; caller multiplies by Fresnel F.
float sample_ggx_vndf(vec3 N, vec3 V, float alpha, vec2 u2, out vec3 H, out vec3 L)
{
	vec3 t, b;
	basis_from_normal(N, t, b);
	vec3 Vl = vec3(dot(V, t), dot(V, b), max(dot(V, N), 1e-4));
	vec3 Vh = vec3(alpha * Vl.xy, Vl.z);
	float lenVh = length(Vh);
	vec3 wi = Vh / max(lenVh, 1e-8);

	float k = ggx_vndf_bound_k(Vl.z, alpha);
	float capB = k * wi.z;
	float z = (1.0 - u2.y) * (1.0 + capB) - capB;
	float sinTheta = sqrt(clamp(1.0 - z * z, 0.0, 1.0));
	float phi = 2.0 * PI * u2.x;
	vec3 c = vec3(sinTheta * cos(phi), sinTheta * sin(phi), z);
	vec3 hStd = c + wi;
	vec3 Hl = normalize(vec3(alpha * hStd.xy, max(hStd.z, 0.0)));
	H = normalize(t * Hl.x + b * Hl.y + N * Hl.z);
	L = reflect(-V, H);
	float NdotL = dot(N, L);
	if (NdotL <= 0.0) {
		return 0.0;
	}
	float G2 = smith_g2(NdotL, Vl.z, alpha);
	return G2 * (lenVh + k * Vl.z) / (2.0 * Vl.z);
}

// The light sample's share of its specular light where a glossy reflection is
// traced too. Smoothly blends with reflFade so medium-rough dielectrics
// transition without an energy dip or seam.
float rt_light_weight(RtLightChoice choice, vec3 N, vec3 Ng, vec3 V, vec3 L, float alpha, bool mis, float reflFade)
{
	if (choice.index == ~0u || reflFade <= 0.0) {
		return 1.0;
	}
	uint word = uint(u_lights.lights[choice.index].color.w);
	if ((word & RT_LIGHT_TYPE_MASK) != RT_LIGHT_TRIANGLE) {
		return 1.0;
	}
	if ((word & RT_LIGHT_SKY) != 0u) {
		return 1.0 - reflFade;
	}
	if ((word & RT_LIGHT_TRACED) == 0u || !mis) {
		return 1.0;
	}
	float pLight = rt_chosen_light_pdf(choice, N, L);
	float pReflection = ggx_reflection_pdf(N, Ng, V, L, alpha);
	float reflShare = pLight + pReflection > 0.0 ? pReflection / (pLight + pReflection) : 0.0;
	return 1.0 - reflFade * reflShare;
}

vec3 sample_cosine_u2(vec3 N, vec2 u2)
{
	float r = sqrt(u2.x);
	float phi = 2.0 * PI * u2.y;
	vec3 t, b;
	basis_from_normal(N, t, b);
	return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + N * sqrt(max(1.0 - u2.x, 0.0)));
}

vec3 sample_cosine(vec3 N, inout uint seed)
{
	return sample_cosine_u2(N, vec2(rand01(seed), rand01(seed)));
}

struct ShadeResult {
	float shadowReactive;
	vec3 irradiance;	// diffuse, lightmap units
	vec3 specular;		// radiance
	vec3 additive;		// radiance: an additive light's, lit from white
};

// The reflectance model at a hit: the stages' colour and the material's
// defaults, or a texture pack's material maps where it has them
// (tr_shader.c R_RtFindMaterialMaps).
struct RtShading {
	vec3 N;				// shading normal, facing the ray
	vec3 diffuse;		// the reflectance the lighting term scales
	vec3 F0;			// normal-incidence specular reflectance
	float roughness;	// perceptual; the GGX alpha is its square
	// a material map's occlusion: what the texture's own relief, finer than
	// the geometry the rays meet, hides of the light around the point. The
	// light the rays bring back (bounces, reflections, the compilers'
	// ambient) takes it; the light samples, shadowed by their own rays, not
	float occlusion;
};

// The material stage's tangent frame on the triangle: how far the point moves
// as its s and t grow (Lengyel's), through the stage's own coordinate
// generator and modifiers. False where they do not span the triangle.
bool rt_material_frame(RtStage s, RtTriangle tri, RtHitAttribs h, float time, out vec3 sdir, out vec3 tdir)
{
	vec3 e1 = tri.v1.xyz.xyz - tri.v0.xyz.xyz;
	vec3 e2 = tri.v2.xyz.xyz - tri.v0.xyz.xyz;
	uint tcGen = s.state.y & 0xFFu;
	uint numTexMods = (s.state.z >> 4u) & 0xFu;
	vec2 d1, d2;
	if (tcGen == TCGEN_TEXTURE && numTexMods == 0u) {
		d1 = tri.v1.texCoord - tri.v0.texCoord;
		d2 = tri.v2.texCoord - tri.v0.texCoord;
	} else {
		// the point and the triangle's two edges from it, from one call site
		vec2 st[3];
		[[dont_unroll]] for (uint k = 0u; k < 3u; k++) {
			RtHitAttribs c = h;
			c.position += k == 1u ? e1 : k == 2u ? e2 : vec3(0.0);
			c.uv += k == 1u ? tri.v1.texCoord - tri.v0.texCoord : k == 2u ? tri.v2.texCoord - tri.v0.texCoord : vec2(0.0);
			st[k] = rt_stage_texcoords(s, c, time);
		}
		d1 = st[1] - st[0];
		d2 = st[2] - st[0];
	}
	float det = d1.x * d2.y - d2.x * d1.y;
	sdir = vec3(0.0);
	tdir = vec3(0.0);
	if (!(abs(det) > 1e-12)) {
		return false;
	}
	sdir = (e1 * d2.y - e2 * d1.y) / det;
	tdir = (e2 * d1.x - e1 * d2.x) / det;
	return true;
}

// A material map's occlusion, roughness, metalness and specular, as rend2
// swizzles each packing into that order (OpenJK rd-rend2 tr_image.cpp
// R_LoadPackedMaterialImage). A packing without a specular channel takes
// half its range: rend2's 0.04 for a dielectric.
vec4 rt_material_orms(uint type, vec4 t)
{
	if (type == RT_MATERIAL_MAP_RMO) return vec4(t.b, t.r, t.g, 0.5);
	if (type == RT_MATERIAL_MAP_RMOS) return vec4(t.b, t.r, t.g, t.a);
	if (type == RT_MATERIAL_MAP_MOXR) return vec4(t.g, t.a, t.r, 0.5);
	if (type == RT_MATERIAL_MAP_MOSR) return vec4(t.g, t.a, t.r, t.b);
	if (type == RT_MATERIAL_MAP_ORM) return vec4(t.r, t.g, t.b, 0.5);
	return t;
}

// The material maps sample through the stage whose texture they belong to,
// so they follow its coordinates and modifiers.
RtShading rt_shading(RtMaterial material, RtTriangle tri, RtHitAttribs h, inout RtSurface surf, vec3 geometric,
	float lodBias)
{
	RtShading sh;
	sh.N = h.normal;
	sh.diffuse = surf.reflectance;
	sh.F0 = vec3(material.params.z);
	sh.roughness = material.params.x;
	sh.occlusion = 1.0;
	if ((material.flags & RT_MF_MATERIAL_MAPS) == 0u || !surf.lit || material.maps.w >= material.stageCount) {
		return sh;
	}
	RtStage s = u_stages.stages[material.firstStage + material.maps.w];
	float time = rt_material_time(material, h);
	bool linearLight = (u_frame.flags.x & RT_FRAME_LINEAR_LIGHT) != 0u;

	// the normal, material and emissive maps' texels, from one call site
	uint emissive = material.maps.z >> RT_MAPS_EMISSIVE_SHIFT;
	vec4 texels[3];
	[[dont_unroll]] for (uint k = 0u; k < 3u; k++) {
		uint image = k == 0u ? material.maps.x : k == 1u ? material.maps.y : emissive;
		texels[k] = image < RT_MAX_TEXTURES ? rt_image_texel(s, image, h, time, lodBias) : vec4(0.0);
	}

	vec3 sdir, tdir;
	if (material.maps.x < RT_MAX_TEXTURES && rt_material_frame(s, tri, h, time, sdir, tdir)) {
		vec3 T = sdir - sh.N * dot(sh.N, sdir);
		float lengthSq = dot(T, T);
		if (lengthSq > 1e-20) {
			T *= inversesqrt(lengthSq);
			vec3 B = cross(sh.N, T);
			if (dot(B, tdir) < 0.0) {
				B = -B;
			}
			// Reconstruct Z from the unit normal map before scaling XY so
			// normalScale > 1 amplifies slope without collapsing Z to zero.
			vec2 rawXY = texels[0].rg * 2.0 - 1.0;
			float z = sqrt(max(1.0 - dot(rawXY, rawXY), 0.0));
			vec2 xy = rawXY * material.pbrNormal.xy;
			vec3 N = safe_normalize(T * xy.x + B * xy.y + sh.N * z, sh.N);
			// Keep the mapped normal above the geometric horizon and facing
			// the view so strong normal maps never produce dark silhouettes.
			float gDot = dot(N, geometric);
			if (gDot < 0.05) {
				N = safe_normalize(N + geometric * (0.05 - gDot), sh.N);
			}
			float vDot = dot(N, h.viewDir);
			float gvDot = dot(geometric, h.viewDir);
			if (vDot < 0.02 && gvDot > 0.0) {
				float blend = clamp((0.02 - vDot) / max(gvDot - vDot, 1e-4), 0.0, 1.0);
				N = safe_normalize(mix(N, geometric, blend), geometric);
			}
			sh.N = N;
		}
	}

	if (material.maps.y < RT_MAX_TEXTURES) {
		vec4 texel = texels[1];
		uint type = material.maps.z & RT_MAPS_TYPE_MASK;
		if (type == RT_MATERIAL_MAP_SPECGLOSS) {
			// a colour, decoded as the surface's own colour is for linear light,
			// clamped to physical reflectance with diffuse energy conservation
			sh.F0 = clamp((linearLight ? rt_linear(texel.rgb) : texel.rgb) * material.pbrScale.xyz, vec3(0.0), vec3(1.0));
			float maxF0 = max(sh.F0.r, max(sh.F0.g, sh.F0.b));
			sh.diffuse = surf.reflectance * (1.0 - maxF0);
			sh.roughness = 1.0 - clamp(texel.a * (1.0 - material.pbrScale.w), 0.0, 1.0);
		} else {
			vec4 orms = rt_material_orms(type, texel) * material.pbrScale.zwxy;
			float metallic = clamp(orms.z, 0.0, 1.0);
			sh.roughness = orms.y;
			sh.F0 = mix(vec3(0.08 * clamp(orms.w, 0.0, 1.0)), min(surf.reflectance, vec3(1.0)), metallic);
			sh.diffuse = surf.reflectance * (1.0 - metallic);
			sh.occlusion = clamp(orms.x, 0.0, 1.0);
		}
	}

	if (emissive < RT_MAX_TEXTURES) {
		vec3 glow = max(texels[2].rgb, vec3(0.0));
		surf.emission += linearLight ? rt_linear(glow) : glow;
	}
	sh.roughness = clamp(sh.roughness, 0.0, 1.0);
	return sh;
}

// How much of a reflection a material map's occlusion leaves (Lagarde and de
// Rousiers, "Moving Frostbite to Physically Based Rendering", SIGGRAPH 2014,
// specular occlusion from ambient occlusion); all of it at occlusion 1.
float rt_specular_occlusion(float NdotV, float occlusion, float alpha)
{
	return clamp(pow(NdotV + occlusion, exp2(-16.0 * alpha - 1.0)) - 1.0 + occlusion, 0.0, 1.0);
}

// Relief from a height map, the alpha of a normal map that holds one (a
// texture pack's _nh, a normalHeightMap): 1 is the surface, 0 the material's
// parallax depth below it, in the stage's texture units.
void rt_parallax(RtMaterial material, RtTriangle tri, inout RtHitAttribs h)
{
	if ((u_frame.flags.x & RT_FRAME_PARALLAX) == 0u || (material.flags & RT_MF_MATERIAL_MAPS) == 0u ||
		(material.maps.z & RT_MAPS_HEIGHT) == 0u || material.maps.x >= RT_MAX_TEXTURES ||
		material.maps.w >= material.stageCount || !(material.pbrNormal.z > 0.0) ||
		(material.flags & (RT_MF_LIGHTMAPPED | RT_MF_VERTEX_LIT | RT_MF_ENTITY_LIT)) == 0u) {
		return;
	}
	RtStage s = u_stages.stages[material.firstStage + material.maps.w];
	float time = rt_material_time(material, h);
	vec3 sdir, tdir;
	if (!rt_material_frame(s, tri, h, time, sdir, tdir)) {
		return;
	}
	vec3 N = h.normal;
	vec3 T = sdir - N * dot(N, sdir);
	vec3 B = tdir - N * dot(N, tdir);
	if (!(dot(T, T) > 1e-20) || !(dot(B, B) > 1e-20)) {
		return;
	}
	// the eye in the stage's texture frame, as rend2's tangent-space view
	vec3 V = vec3(dot(h.viewDir, normalize(T)), dot(h.viewDir, normalize(B)), dot(h.viewDir, N));
	if (V.z < 0.05) {
		return;
	}
	uint image = material.maps.x;
	vec2 size = max(vec2(textureSize(u_textures[nonuniformEXT(image)], 0)), vec2(1.0));
	vec3 nonSquare = size.y <= size.x ? vec3(1.0, size.x / size.y, 1.0) : vec3(size.y / size.x, 1.0, 1.0);
	vec3 offsetDir = normalize(V * nonSquare);
	// toward a grazing view the height field's reach along the surface grows
	// as 1 / cos, and the sixteen steps smear it into slabs: the relief fades
	// out between 63 and 81 degrees from the normal (rend2 keeps it whole)
	float fade = smoothstep(0.15, 0.45, offsetDir.z);
	if (fade <= 0.0) {
		return;
	}
	vec2 ds = -offsetDir.xy * (material.pbrNormal.z * fade / offsetDir.z);
	float bias = material.pbrNormal.w;
	vec2 dp = rt_stage_texcoords(s, h, time) - bias * ds;
	float lod = rt_stage_lod(s, h, image, 0.0);

	float stepSize = 1.0 / 16.0;
	float depth = 0.0;
	float best = 1.0;
	[[dont_unroll]] for (int i = 0; i < 15; i++) {
		depth += stepSize;
		if (depth >= 1.0 - textureLod(u_textures[nonuniformEXT(image)], dp + ds * depth, lod).a) {
			best = depth;
			break;
		}
	}
	depth = best;
	[[dont_unroll]] for (int i = 0; i < 8; i++) {
		stepSize *= 0.5;
		if (depth >= 1.0 - textureLod(u_textures[nonuniformEXT(image)], dp + ds * depth, lod).a) {
			best = depth;
			depth -= 2.0 * stepSize;
		}
		depth += stepSize;
	}
	float before = 1.0 - textureLod(u_textures[nonuniformEXT(image)], dp + ds * (depth - stepSize), lod).a -
		(depth - stepSize);
	float after = 1.0 - textureLod(u_textures[nonuniformEXT(image)], dp + ds * depth, lod).a - depth;
	float delta = before - after;
	float t = delta > 1e-5 ? clamp(before / delta, 0.0, 1.0) : 0.0;
	best = clamp(depth - stepSize + t * stepSize, 0.0, 1.0);
	vec2 offset = ds * (best - bias);

	// the texture-space offset as a move along the triangle, and so in its
	// base and lightmap coordinates
	vec3 move = sdir * offset.x + tdir * offset.y;
	vec3 e1 = tri.v1.xyz.xyz - tri.v0.xyz.xyz;
	vec3 e2 = tri.v2.xyz.xyz - tri.v0.xyz.xyz;
	vec3 n = cross(e1, e2);
	float nn = dot(n, n);
	if (!(nn > 1e-12) || any(isnan(move)) || any(isinf(move))) {
		return;
	}
	vec2 db = vec2(dot(cross(move, e2), n), dot(cross(e1, move), n)) / nn;
	h.position += move;
	h.uv += (tri.v1.texCoord - tri.v0.texCoord) * db.x + (tri.v2.texCoord - tri.v0.texCoord) * db.y;
	if (!tri.dynamic || tri.v0.lightmapData.w > 0.5) {
		h.lightmapUv += (tri.v1.lightmapData.xy - tri.v0.lightmapData.xy) * db.x +
			(tri.v2.lightmapData.xy - tri.v0.lightmapData.xy) * db.y;
	}
}

// The surface's light already sits in its lightmap or vertex colours, or in
// a model's light as the raster pass drew it.
bool baked_light(RtMaterial material, RtSurface surf, bool bakedLighting)
{
	return bakedLighting && ((material.flags & (RT_MF_LIGHTMAPPED | RT_MF_VERTEX_LIT)) != 0u || surf.bakedEntity != 0u);
}

// q3map2's _minlight family raises each channel of the light a surface
// receives: lightmap luxels, vertex colours and the models' light grid.
vec3 apply_min_light(RtMaterial material, vec3 irradiance)
{
	if ((material.flags & RT_MF_LIGHTMAPPED) != 0u) {
		return max(irradiance, u_frame.minLight[0].rgb);
	}
	if ((material.flags & RT_MF_VERTEX_LIT) != 0u) {
		return max(irradiance, u_frame.minLight[1].rgb);
	}
	if ((material.flags & RT_MF_ENTITY_LIT) != 0u) {
		return max(irradiance, u_frame.minLight[2].rgb);
	}
	return irradiance;
}

// Direct light at a surface point, split into diffuse irradiance and
// specular radiance.
ShadeResult shade_direct(RtMaterial material, RtSurface surf, RtShading sh, vec3 P, vec3 Ng, vec3 shadowOffset,
	vec3 V, uint candidates, bool bakedLighting, bool wantSpecular, float reflFade, bool mis, bool oneSample,
	bool worldOrBrush, bool primaryRay, inout uint seed)
{
	ShadeResult r;
	r.shadowReactive = 0.0;
	r.irradiance = vec3(0.0);
	r.specular = vec3(0.0);
	r.additive = vec3(0.0);
	if (!surf.lit) {
		return r;
	}

	vec3 N = sh.N;
	vec3 F0 = sh.F0;
	float roughness = max(sh.roughness, u_frame.params0.z);
	float alpha = max(roughness * roughness, 0.002);
	bool reflections = reflFade > 0.0;
	bool doSpecular = wantSpecular && (u_frame.flags.x & RT_FRAME_SPECULAR) != 0u;
	// models take the compilers' grid lights, world surfaces their lightmap
	// lights; a surface the raster light pass skips takes no dynamic light
	uint exclude = (material.flags & RT_MF_ENTITY_LIT) != 0u ? RT_LIGHT_NO_MODELS : RT_LIGHT_NO_SURFACES;
	if ((material.flags & RT_MF_NODLIGHT) != 0u) {
		exclude |= RT_LIGHT_DYNAMIC;
	}

	// One call site samples the lights for both kinds of surface, so the
	// sampler is compiled once: inlined twice, it made the compute backend's
	// trace too large for the 32-bit driver to compile
	bool baked = baked_light(material, surf, bakedLighting);
	uint pick = 7u;
	float share = 1.0;
	if (baked) {
		// the lightmap already holds this surface's static light; the dynamic
		// lights are traced on top of it, unless a model's raster light holds
		// them too (the legacy dynamic-light modes)
		r.irradiance = surf.baked;
		if (surf.bakedEntity == 2u) {
			exclude |= RT_LIGHT_DYNAMIC;
		}
		pick = (u_frame.flags.w > 0u && (exclude & RT_LIGHT_DYNAMIC) == 0u) ? 1u : 0u;
	} else if (oneSample) {
		// One unbiased importance-weighted sample on secondary hits: weight
		// local emitters higher than sky/sun when the cell has nearby lights,
		// cutting indoor bounce variance while keeping every source positive.
		bool emitters = u_frame.counts.z > 0u;
		bool sun = (u_frame.flags.x & RT_FRAME_SUN) != 0u &&
			dot(N, u_frame.sunDirection.xyz) > 0.0 && dot(Ng, u_frame.sunDirection.xyz) > 0.0;
		bool sky = (u_frame.flags.x & RT_FRAME_SKY_RADIANCE) != 0u || u_frame.skyLight.w >= 2.0;
		bool hasLocal = emitters && (((rt_light_cell(P + Ng).y & RT_GRID_CELL_COUNT_MASK) + u_frame.flags.w) > 0u);
		float wEmit = emitters ? (hasLocal ? 0.60 : 0.35) : 0.0;
		float wSun = sun ? 0.25 : 0.0;
		float wSky = sky ? 0.15 : 0.0;
		float wTotal = wEmit + wSun + wSky;
		if (!(wTotal > 0.0)) {
			r.irradiance += u_frame.ambient.rgb * sh.occlusion;
			return r;
		}
		float u = rand01(seed) * wTotal;
		if (u < wEmit) {
			pick = 1u;
			share = wTotal / wEmit;
		} else if (u < wEmit + wSun) {
			pick = 2u;
			share = wTotal / wSun;
		} else {
			pick = 4u;
			share = wTotal / wSky;
		}
	}
	RtLightChoice choice;
	choice.index = ~0u;
	// A world or brush-model surface takes a frame's additive lights in a
	// second sample of their own, the other lights in the first: resampled
	// among the cell's lights, an additive light would reach only the points
	// that chose it, a sparse signal the denoiser's clamps dim. Both samples
	// pass through the sampler's one call site, in this loop; a bounce's
	// point keeps one sample.
	bool split = worldOrBrush && !oneSample && (pick & 1u) != 0u && (exclude & RT_LIGHT_DYNAMIC) == 0u &&
		(u_frame.flags.x & RT_FRAME_ADDITIVE_LIGHTS) != 0u && u_frame.materialLights.z == 0u;
	[[dont_unroll]] for (uint pass = 0u; pass < (split ? 2u : 1u); pass++) {
		vec3 L = vec3(0.0, 0.0, 1.0);
		bool found = false;
		float reactive = 0.0;
		RtLightChoice passChoice;
		passChoice.index = ~0u;
		uint passExclude = !split ? exclude :
			(pass == 0u ? exclude | RT_LIGHT_ADDITIVE : exclude | (RT_LIGHT_ADDITIVE << RT_LIGHT_REQUIRE_SHIFT));
		// over a lightmap, and in the additive lights' sample, the dynamic
		// lights alone
		vec3 E = (pick & 1u) != 0u ? rt_sample_lights(P, N, Ng, shadowOffset, candidates, passExclude,
			baked || pass == 1u, seed, L, found, passChoice, reactive) * share : vec3(0.0);
		r.shadowReactive = max(r.shadowReactive, reactive);
		if (worldOrBrush && passChoice.index != ~0u &&
			(uint(u_lights.lights[passChoice.index].color.w) & RT_LIGHT_ADDITIVE) != 0u) {
			r.additive += E;
		} else {
			r.irradiance += E;
		}
		if (found && doSpecular) {
			float weight = (reflections && !baked) ? rt_light_weight(passChoice, N, Ng, V, L, alpha, mis, reflFade) : 1.0;
			r.specular += E * specular_weight(N, V, L, roughness, F0) * weight;
		}
		// a reflection is weighed against the first sample, the map's lights'
		if (pass == 0u) {
			choice = passChoice;
		}
	}
	if (baked) {
		return r;
	}
	if (reflections && mis) {
		g_misLights = true;
		g_misChoice = choice;
		g_misP = P;
		g_misN = N;
		g_misNg = Ng;
		g_misV = V;
		g_misAlpha = alpha;
	}
	// Sun and sky keep independent samples but share one visibility call
	// site. Duplicating traversal here exhausted the 32-bit driver's shader
	// compiler address space as transport gained additional signals.
	[[dont_unroll]] for (uint sky = 0u; sky < 2u; sky++) {
		if ((pick & (2u << sky)) == 0u) continue;
		vec2 u2 = primaryRay ? rt_r2_sample(g_pixel, uint(u_frame.time.y), sky) : vec2(rand01(seed), rand01(seed));
		vec3 Lsky;
		vec3 Esky = sky == 0u ? rt_sample_sun(P, N, Ng, u2, seed, Lsky) :
			rt_sample_sky_light(P, N, Ng, u2, seed, Lsky);
		if (!any(greaterThan(Esky, vec3(0.0)))) continue;
		float skyReactive;
		vec3 origin = P + shadowOffset + Ng * max(0.05, 1e-6 * length(P));
		Esky *= share * rt_sun_visibility(origin, Lsky, skyReactive);
		r.shadowReactive = max(r.shadowReactive, skyReactive);
		r.irradiance += Esky;
		if (doSpecular) {
			float specShare = sky == 0u ? 1.0 : (1.0 - reflFade);
			if (specShare > 0.0) {
				r.specular += Esky * specular_weight(N, V, Lsky, roughness, F0) * specShare;
			}
		}
	}
	r.irradiance += u_frame.ambient.rgb * sh.occlusion;
	return r;
}

void write_empty(ivec2 pixel, uint info)
{
	imageStore(u_outColor, pixel, vec4(0.0));
	imageStore(u_outSpecular, pixel, vec4(0.0));
	imageStore(u_outReflectance, pixel, uvec4(0u));
	imageStore(u_outNormalDepth, pixel, rt_pack_geometry(vec2(0.0), 1e30));
	imageStore(u_outEmission, pixel, vec4(0.0));
	imageStore(u_outMotion, pixel, uvec4(0u));
	imageStore(u_outInfo, pixel, uvec4(info, 0u, 0u, 0u));
	imageStore(u_outIndirect, pixel, vec4(0.0));
}

void orient_normals(RtTriangle tri, vec3 dir, inout RtHitAttribs h, out vec3 geometric)
{
	geometric = rt_triangle_geometric_normal(tri);
	if (dot(geometric, dir) > 0.0) {
		geometric = -geometric;
	}
	if (dot(h.normal, geometric) < 0.0) {
		h.normal = -h.normal;
	}
}

// The light the light sampler holds a world triangle as, ~0 for none: the
// light build makes lights of the world's surface lights and glowing shaders
// alone, and leaves out what it cannot use (rt/rt_lights.c), so a material
// marked as a light is not always one.
uint rt_hit_light(RtHitPayload hit, RtTriangle tri)
{
	if (tri.dynamic) {
		return ~0u;
	}
	uint prim = rt_global_primitive(hit.customIndex, hit.geometry & 0xFFFFu, hit.primitive);
	return prim < uint(u_primitiveLights.lights.length()) ? u_primitiveLights.lights[prim] : ~0u;
}

// A q3map surface light a glossy reflection ray from origin meets: its
// radiance (pi times the light's, which folds Lambert's 1 / pi into the
// light), weighed against the light sampler's chance of the same path. Both
// shares are taken along the path from the reflecting point.
vec3 rt_reflected_light(RtHitPayload hit, uint index, vec3 origin, vec3 dir)
{
	if (index == ~0u) {
		return vec3(0.0);
	}
	RtLight light = u_lights.lights[index];
	vec3 n = safe_normalize(cross(light.dir.xyz, light.extra.xyz), vec3(0.0, 0.0, 1.0));
	float cosL = -dot(n, dir);
	if (light.extra.w > 0.5) {
		cosL = abs(cosL);
	}
	if (cosL <= 0.0) {
		return vec3(0.0);
	}
	vec3 toLight = origin + dir * hit.hitT - g_misP;
	float dist = length(toLight);
	vec3 L = toLight / max(dist, 1e-6);
	float pReflection = ggx_reflection_pdf(g_misN, g_misNg, g_misV, L, g_misAlpha);
	float pLight = rt_light_pdf_at(g_misChoice, index, g_misP, g_misN, L, dist);
	float share = pReflection + pLight > 0.0 ? pReflection / (pReflection + pLight) : 1.0;
	return PI * light.color.rgb * share;
}

// Radiance arriving along a secondary ray. Records firstHitT on depth 0 for
// virtual reflection motion vectors in the temporal denoiser.
vec3 bounce_radiance(vec3 origin, vec3 dir, float coneWidthAtOrigin, bool bakedLighting, bool reflection,
	uint depth, vec3 extinction, RtLiquidFootprint footprint, out vec3 receiverReflectance, out float firstHitT,
	inout uint seed)
{
	bool skyIsLight = (u_frame.skyImages[1].w & RT_SKY_LIGHTS) != 0u;
	vec3 radiance = vec3(0.0);
	vec3 throughput = vec3(1.0);
	float coneWidth = coneWidthAtOrigin;
	receiverReflectance = vec3(1.0);
	firstHitT = 0.0;
	uint d = 0u;
	// Interfaces do not consume the diffuse bounce budget. Bound their own
	// count, including total internal reflections and malformed nested faces.
	[[dont_unroll]] for (uint step = 0u; step < depth + 8u && d < depth; step++) {
		// the reflection's own hit; every later one is a diffuse bounce
		bool seen = reflection && d == 0u;
		if (!trace_radiance(origin, dir, 0.01, 1e5, RT_MASK_SECONDARY)) {
			if (d == 0u && firstHitT == 0.0) firstHitT = 1e5;
			radiance += throughput * ((seen || !skyIsLight) ? rt_sky_radiance(dir) : vec3(0.0));
			break;
		}
		RtHitPayload hit = payload;
		throughput *= rt_liquid_transmittance(extinction, hit.hitT);
		RtTriangle tri = rt_fetch_triangle(hit.customIndex, hit.geometry & 0xFFFFu, hit.primitive);
		RtMaterial material = rt_triangle_material(tri);
		if ((material.flags & RT_MF_SKY) != 0u) {
			if (d == 0u && firstHitT == 0.0) firstHitT = 1e5;
			radiance += throughput * ((seen || !skyIsLight) ? rt_sky_radiance(dir) : vec3(0.0));
			break;
		}
		if ((material.flags & RT_MF_PORTAL) != 0u) {
			break;
		}
		RtHitAttribs h = rt_hit_attribs(tri, hit.bary, dir);
		vec3 geometric;
		orient_normals(tri, dir, h, geometric);
		// a diffuse bounce spreads widely: sample a coarse mip
		coneWidth += hit.hitT * (seen ? u_frame.params1.w : 0.5);
		h.coneWidth = coneWidth;
		if (footprint.valid) {
			// The existing plane projection with t=1 accepts the complete
			// unprojected footprint dO + hitT*dD, including origin motion.
			rt_hit_differentials(tri, dir, 1.0,
				footprint.originDx + hit.hitT * footprint.directionDx,
				footprint.originDy + hit.hitT * footprint.directionDy, h);
		}
		float lodBias = footprint.valid ? 0.0 : 1.0;
		RtSurface surf = rt_evaluate_material(material, h, bakedLighting, lodBias);
		RtShading sh = rt_shading(material, tri, h, surf, geometric, lodBias);
		vec3 P = origin + dir * hit.hitT;
		float eps = max(0.05, 1e-6 * length(P));
		if ((material.flags & RT_MF_LIQUID) != 0u) {
			RtLiquidInterface liq = rt_liquid_interface(material, tri, h, P, geometric, dir,
				surf.reflectance + surf.emission);
			sh.N = liq.normal;
			if (!seen && (material.flags & RT_MF_TRANSMISSIVE) != 0u) {
				extinction = liq.entering ? liq.extinction : vec3(0.0);
				origin = P + dir * eps;
				continue;
			}
			float F = (u_frame.flags.x & RT_FRAME_SPECULAR) != 0u || liq.fresnel >= 1.0 ? liq.fresnel : 0.0;
			bool reflected = seen && rand01(seed) < F;
			if (reflected || (material.flags & RT_MF_TRANSMISSIVE) != 0u) {
				footprint = rt_liquid_footprint(h, dir, liq.normal,
					liq.entering ? 1.0 / material.params.w : material.params.w, reflected,
					footprint.directionDx, footprint.directionDy);
				if (!reflected) extinction = liq.entering ? liq.extinction : vec3(0.0);
				dir = reflected ? liq.reflected : liq.transmitted;
				origin = P + geometric * (reflected ? eps : -eps);
				g_mis = false; // the previous GGX density no longer describes this path
				g_delta = true;
				continue;
			}
		}
		if (d == 0u) {
			receiverReflectance = max(sh.diffuse + surf.emission, vec3(0.05));
			firstHitT = hit.hitT;
		}
		bool full = seen && g_delta;
		vec3 shadowOffset = seen ? rt_shadow_terminator_offset(tri, P, hit.bary, geometric) : vec3(0.0);
		ShadeResult direct = shade_direct(material, surf, sh, P, geometric, shadowOffset, -dir, full ? 16u : 4u,
			bakedLighting, seen, 0.0, false, !full, rt_world_or_brush(tri), false, seed);
		bool baked = baked_light(material, surf, bakedLighting);
		vec3 irradiance = baked ? direct.irradiance : apply_min_light(material, direct.irradiance);
		// Surface lights held by the light sampler are already sampled directly
		// unless in baked lightmaps mode (which does not trace static emitters)
		// or through a delta liquid interface; unindexed glowing movers always
		// show their glow on reflections and bounces alike.
		bool lightMaterial = (material.flags & RT_MF_SURFACE_LIGHT) != 0u;
		uint hitLight = lightMaterial ? rt_hit_light(hit, tri) : ~0u;
		vec3 emission = surf.emission;
		if (lightMaterial && !bakedLighting && hitLight != ~0u && !(seen && g_delta)) {
			emission = vec3(0.0);
		}
		vec3 lightSeen = vec3(0.0);
		if (seen && g_mis && hitLight != ~0u) {
			lightSeen = rt_reflected_light(hit, hitLight, origin, dir);
		}
		vec3 hitRad = sh.diffuse * irradiance + (seen ? direct.specular : vec3(0.0)) +
			direct.additive + emission * u_frame.params0.y + lightSeen;
		// Apply global view fog inside directly visible reflections/refractions
		// so distant mirrored geometry matches the foggy primary view.
		if (seen && u_frame.fogColor.w != 0.0 && (material.flags & RT_MF_NOFOG) == 0u) {
			float fogVis = rtcwFogVisibility(u_frame.fogColor, u_frame.fogParams, hit.hitT);
			vec3 fogCol = (u_frame.flags.x & RT_FRAME_LINEAR_LIGHT) != 0u ?
				rt_linear(u_frame.fogColor.rgb) : u_frame.fogColor.rgb;
			hitRad = mix(fogCol, hitRad, fogVis);
		}
		radiance += throughput * hitRad;
		if (baked || !surf.lit || d + 1u >= depth) {
			break;
		}
		vec3 bdir = sample_cosine(sh.N, seed);
		if (dot(bdir, geometric) <= 0.0) {
			break;
		}
		throughput *= sh.diffuse * sh.occlusion;
		if (d >= 1u) {
			float survive = clamp(max(throughput.r, max(throughput.g, throughput.b)), 0.05, 0.95);
			if (rand01(seed) >= survive) {
				break;
			}
			throughput /= survive;
		}
		origin = P + geometric * eps;
		dir = bdir;
		footprint.valid = false;
		d++;
	}
	return radiance;
}

// One pixel of the trace: its signals for the denoiser and composite.
#include "rt_indirect_sampling.glsl"

void rt_path_main(ivec2 pixel, vec2 size)
{
	g_pixel = pixel;
	// where the ray leaves the view: still-view accumulation jitters it within
	// the pixel, and the motion below is the surface's own, so a still view
	// reprojects each pixel onto itself
	vec2 uv = (vec2(pixel) + 0.5 + u_frame.jitter.xy) / size;
	vec3 origin = u_frame.camOrigin.xyz;
	vec3 dir = camera_ray(vec2(pixel) + 0.5 + u_frame.jitter.xy, size);
	uint frameIndex = uint(u_frame.time.y);
	uint seed = hash_u32(uint(pixel.x) * 1973u + uint(pixel.y) * 9277u + frameIndex * 26699u);
	bool bakedLighting = (u_frame.flags.x & RT_FRAME_BAKED_LIGHTING) != 0u;
	uint info = 0u;
	bool hit = false;

	// The first-person weapon draws over the world regardless of depth
	// (RF_DEPTHHACK), so it is traced alone first.
	if ((u_frame.flags.x & RT_FRAME_WEAPON) != 0u) {
		hit = trace_radiance(origin, dir, 0.0, 256.0, RT_MASK_WEAPON);
		if (hit) {
			info |= RT_PIXEL_WEAPON;
		}
	}
	if (!hit) {
		hit = trace_radiance(origin, dir, 0.0, 1e6, RT_MASK_PRIMARY);
	}
	if (!hit) {
		write_empty(pixel, RT_PIXEL_SKY);
		return;
	}

	RtHitPayload primary = payload;
	RtTriangle tri = rt_fetch_triangle(primary.customIndex, primary.geometry & 0xFFFFu, primary.primitive);
	RtMaterial material = rt_triangle_material(tri);

	if ((material.flags & RT_MF_SKY) != 0u) {
		write_empty(pixel, RT_PIXEL_SKY);
		return;
	}
	if ((material.flags & RT_MF_PORTAL) != 0u) {
		write_empty(pixel, RT_PIXEL_PORTAL);
		return;
	}

	if ((info & RT_PIXEL_WEAPON) != 0u) {
		g_shadowMask = RT_MASK_WORLD | RT_MASK_DYNAMIC;
	}
	RtHitAttribs h = rt_hit_attribs(tri, primary.bary, dir);
	vec3 geometric;
	orient_normals(tri, dir, h, geometric);
	float pixelAngle = u_frame.params1.w;
	h.coneWidth = primary.hitT * pixelAngle / max(abs(dot(geometric, dir)), 0.2);
	vec3 dDdx, dDdy;
	camera_ray_differentials(dir, size, dDdx, dDdy);
	rt_hit_differentials(tri, dir, primary.hitT, dDdx, dDdy, h);
	rt_parallax(material, tri, h);

	RtSurface surf = rt_evaluate_material(material, h, bakedLighting, 0.0);
	RtShading sh = rt_shading(material, tri, h, surf, geometric, 0.0);
	vec3 P = origin + dir * primary.hitT;
	vec3 V = -dir;
	bool liquid = (material.flags & RT_MF_LIQUID) != 0u;
	bool transmitting = (material.flags & RT_MF_TRANSMISSIVE) != 0u;
	RtLiquidInterface liq;
	float liquidF = 0.0;
	if (liquid) {
		liq = rt_liquid_interface(material, tri, h, P, geometric, dir, surf.reflectance + surf.emission);
		sh.N = liq.normal;
		liquidF = (u_frame.flags.x & RT_FRAME_SPECULAR) != 0u || liq.fresnel >= 1.0 ? liq.fresnel : 0.0;
		if (transmitting) {
			// The scene through the boundary supplies all transmitted light.
			sh.diffuse = vec3(0.0);
			surf.emission = vec3(0.0);
			surf.lit = false;
		} else {
			sh.diffuse *= 1.0 - liquidF;
			surf.emission *= 1.0 - liquidF;
		}
	}
	vec3 N = sh.N;
	// Smooth reflection cutoff: dielectrics fade out over [0.45, 0.65], metals
	// over [0.55, 0.75] with their un-traced broad lobe folded cleanly into the
	// diffuse bounce so rough metals never turn black or fire extra noisy rays.
	float roughness = max(sh.roughness, u_frame.params0.z);
	float maxF0 = max(sh.F0.r, max(sh.F0.g, sh.F0.b));
	bool metallicSurface = maxF0 > 0.15;
	float reflFade = (!liquid && surf.lit && (u_frame.flags.x & RT_FRAME_SPECULAR) != 0u) ?
		(metallicSurface ? (1.0 - smoothstep(0.55, 0.75, roughness)) : (1.0 - smoothstep(0.45, 0.65, roughness))) : 0.0;
	bool reflections = reflFade > 0.0;
	bool mis = reflections && (u_frame.flags.x & RT_FRAME_MIS) != 0u;

	vec3 shadowOffset = rt_shadow_terminator_offset(tri, P, primary.bary, geometric);
	g_lightReuseMaterial = tri.v0.materialIndex + 1u;
	ShadeResult direct = shade_direct(material, surf, sh, P, geometric, shadowOffset, V, 16u, bakedLighting,
		!liquid, reflFade, mis, false, rt_world_or_brush(tri), true, seed);
	g_lightReuseMaterial = 0u;
	float shadowReactive = direct.shadowReactive;
	vec3 irradiance = direct.irradiance;
	vec3 indirect = vec3(0.0);
	vec3 specular = (liquid ? vec3(0.0) : direct.specular) + direct.additive * (1.0 - liquidF);
	float reflHitT = 0.0;

	uint bounces = u_frame.flags.y;
	bool baked = baked_light(material, surf, bakedLighting);
	float bounceWeight = 1.0;
	if (!baked && bounces > 0u && u_frame.params0.x > 0.0) {
		bounceWeight = rt_indirect_density(uint(pixel.x), uint(pixel.y), frameIndex,
			uint(u_frame.params1.y), (u_frame.flags.x & RT_FRAME_CHECKERBOARD) != 0u);
	}
	// All secondary lobes share one call site. This also keeps the compute
	// shader within the 32-bit driver's compiler address-space budget.
	[[dont_unroll]] for (uint lobe = 0u; lobe < 3u; lobe++) {
		RtLiquidFootprint footprint;
		footprint.originDx = footprint.originDy = vec3(0.0);
		footprint.directionDx = footprint.directionDy = vec3(0.0);
		footprint.valid = false;
		vec3 L, weight, medium = vec3(0.0);
		bool visible = lobe != 0u;
		float side = 1.0;
		uint depth = max(bounces, 1u);
		if (lobe == 0u) {
			if (!surf.lit || baked || bounces == 0u || u_frame.params0.x <= 0.0 || bounceWeight <= 0.0) continue;
			L = sample_cosine_u2(N, rt_r2_sample(pixel, frameIndex, 2u));
			if (dot(L, geometric) <= 0.0) continue;
			weight = vec3(u_frame.params0.x);
		} else if (liquid) {
			depth = bounces + 1u;
			footprint = rt_liquid_footprint(h, dir, liq.normal,
				liq.entering ? 1.0 / material.params.w : material.params.w, lobe == 1u, dDdx, dDdy);
			if (lobe == 1u) {
				if (liquidF <= 0.0) continue;
				L = liq.reflected;
				weight = vec3(liquidF);
				if (!liq.entering && transmitting) medium = liq.extinction;
			} else {
				if (!transmitting || liquidF >= 1.0) continue;
				L = liq.transmitted;
				weight = vec3(1.0 - liquidF);
				side = -1.0;
				if (liq.entering) medium = liq.extinction;
			}
		} else {
			if (lobe != 1u || !reflections) continue;
			float NdotV = dot(N, V);
			if (NdotV <= 0.0) continue;
			float alpha = max(roughness * roughness, 0.002);
			vec3 H;
			float vndfFactor = sample_ggx_vndf(N, V, alpha, rt_r2_sample(pixel, frameIndex, 3u), H, L);
			if (vndfFactor <= 0.0 || dot(L, geometric) <= 0.0) continue;
			float VdotH = clamp(dot(V, H), 0.0, 1.0);
			vec3 F = sh.F0 + (1.0 - sh.F0) * pow(1.0 - VdotH, 5.0);
			weight = F * (vndfFactor * reflFade * rt_specular_occlusion(NdotV, sh.occlusion, alpha));
		}
		vec3 rayOrigin = P + (side > 0.0 ? shadowOffset : vec3(0.0)) + geometric * (side * max(0.05, 1e-6 * length(P)));
		g_mis = !liquid && lobe == 1u && g_misLights;
		g_delta = liquid && lobe != 0u;
		vec3 receiverReflectance;
		float hitT;
		vec3 radiance = weight * bounce_radiance(rayOrigin, L, h.coneWidth, bakedLighting, visible, depth, medium,
			footprint, receiverReflectance, hitT, seed);
		g_mis = false;
		g_delta = false;
		if (lobe == 0u) {
			indirect = radiance * sh.occlusion;
			// Rough metals whose specular reflection ray was faded out still
			// receive broad hemisphere indirect light via their F0 reflectance
			// without firing a noisy rough reflection ray.
			if (metallicSurface && reflFade < 1.0) {
				specular += radiance * (sh.F0 * (1.0 - reflFade) * sh.occlusion);
			}
		} else if (lobe == 2u) {
			sh.diffuse = receiverReflectance;
			irradiance = radiance / receiverReflectance;
		} else {
			specular += radiance;
			reflHitT = hitT;
		}
	}
	// A camera inside the water traverses this segment before reaching its
	// exit face. Apply the same distance law on either side of the boundary.
	if (transmitting && !liq.entering) {
		vec3 attenuation = rt_liquid_transmittance(liq.extinction, primary.hitT);
		specular *= attenuation;
		irradiance *= attenuation;
	}

	// _minlight is deferred to rt_composite.comp after denoising so direct
	// irradiance is never contaminated by single-sample indirect noise or
	// skipped checkerboard frames.
	uint minLightClass = 0u;
	if (!baked && !transmitting) {
		if ((material.flags & RT_MF_LIGHTMAPPED) != 0u) {
			minLightClass = 1u;
		} else if ((material.flags & RT_MF_VERTEX_LIT) != 0u) {
			minLightClass = 2u;
		} else if ((material.flags & RT_MF_ENTITY_LIT) != 0u) {
			minLightClass = 3u;
		}
	}

	vec3 emission = surf.emission * u_frame.params0.y;
	// RTCW's light materials multiply all a world surface or brush model
	// drew; as in raster, they leave models alone
	if (u_frame.materialLights.y > 0u && (material.flags & RT_MF_NODLIGHT) == 0u &&
		(!tri.dynamic || tri.v0.lightmapData.w > 0.5)) {
		vec3 factor = rt_material_light_factor(P);
		irradiance *= factor;
		indirect *= factor;
		specular *= factor;
		emission *= factor;
	}

	// Hue-preserving radiance clamps prevent NaNs/fireflies from poisoning
	// denoiser history without washing out saturated lights or zeroing indirect.
	emission = finite_or_zero(emission);
	vec3 reflectance = finite_or_zero(sh.diffuse);
	float clampValue = u_frame.params1.z;
	irradiance = rt_clamp_radiance(irradiance, clampValue);
	indirect = rt_clamp_radiance(indirect, clampValue);
	specular = rt_clamp_radiance(specular, clampValue);

	// where the surface point was last frame: a moving surface's own motion
	// (its entity's matched vertices) on top of the camera's; a surface new
	// this frame or behind the previous camera has no history (prevViewZ = 0)
	vec3 Pprev = P;
	bool history = true;
	if (tri.dynamic) {
		history = rt_previous_position(primary.customIndex, primary.geometry & 0xFFFFu, primary.primitive,
			primary.bary, Pprev);
		if (!history) {
			Pprev = P;
		}
	}
	vec2 prevUv;
	vec2 motion = vec2(0.0);
	bool projected = project_previous(Pprev, prevUv);
	if (projected) {
		motion = uv - prevUv;
	}
	float viewZ = primary.hitT * dot(dir, u_frame.camForward.xyz);
	float prevViewZ = (history && projected) ?
		max(dot(Pprev - u_frame.prevCamOrigin.xyz, u_frame.prevCamForward.xyz), 0.0) : 0.0;

	// how much of the surface the view's global fog leaves, as the raster
	// pass fogs it by its distance from the eye; the composite blends
	float fogVisibility = 1.0;
	if (u_frame.fogColor.w != 0.0 && (material.flags & RT_MF_NOFOG) == 0u) {
		fogVisibility = rtcwFogVisibility(u_frame.fogColor, u_frame.fogParams,
			u_frame.fogParams.w != 0.0 ? primary.hitT : abs(viewZ));
	}

	info |= RT_PIXEL_OWNED;
	if (liquid) info |= RT_PIXEL_LIQUID;
	if (tri.dynamic) {
		info |= RT_PIXEL_DYNAMIC;
	}
	uint roughByte = uint(clamp(liquid ? 0.0 : roughness, 0.0, 1.0) * 255.0 + 0.5);
	uint packedInfo = info |
		((minLightClass & RT_PIXEL_MINLIGHT_MASK) << RT_PIXEL_MINLIGHT_SHIFT) |
		((tri.v0.materialIndex & RT_PIXEL_MAT_MASK) << RT_PIXEL_MAT_SHIFT) |
		(roughByte << RT_PIXEL_ROUGH_SHIFT);

	imageStore(u_outColor, pixel, vec4(irradiance, shadowReactive));
	imageStore(u_outIndirect, pixel, vec4(indirect, bounceWeight));
	imageStore(u_outSpecular, pixel, vec4(specular, reflHitT));
	imageStore(u_outReflectance, pixel, uvec4(rt_pack_rgb9e5(reflectance), 0u, 0u, 0u));
	imageStore(u_outNormalDepth, pixel, rt_pack_geometry(oct_encode(N), viewZ));
	imageStore(u_outEmission, pixel, vec4(emission, fogVisibility));
	imageStore(u_outMotion, pixel, rt_pack_geometry(motion, prevViewZ));
	imageStore(u_outInfo, pixel, uvec4(packedInfo, 0u, 0u, 0u));
}

#endif
