// Tracing through the hardware ray-tracing pipeline (rt_main.rgen):
// radiance rays use traceRayEXT against the TLAS; shadow, solid-visibility,
// and filter rays use inline GL_EXT_ray_query for single-TLAS traversal without
// shader-binding-table dispatch overhead and with full g_shadowBlocker reporting.
//
// Requires: rt_common.glsl, rt_bindings.glsl, rt_material.glsl,
// rt_geometry.glsl, rt_filter.glsl, GL_EXT_ray_tracing, GL_EXT_ray_query.

#ifndef RT_TRACE_HW_GLSL
#define RT_TRACE_HW_GLSL

layout(location = 0) rayPayloadEXT RtHitPayload payload;

// The nearest hit along the ray, in payload.
bool trace_radiance(vec3 origin, vec3 dir, float tMin, float tMax, uint mask)
{
	payload.hitT = -1.0;
	traceRayEXT(u_tlas, gl_RayFlagsNoneEXT, mask, 0, 0, 0, origin, tMin, dir, tMax, 0);
	return payload.hitT >= 0.0;
}

// The nearest surface along the ray, in payload, with the world solid:
// neither alpha tests nor face culling let the ray through static world
// geometry (as the map compilers' light rays saw it), while dynamic models,
// movers, weapon and body keep their alpha tests and RF_NOSHADOW policy.
bool trace_solid(vec3 origin, vec3 dir, float tMin, float tMax, uint mask)
{
	payload.hitT = -1.0;
	if (mask == 0u) {
		return false;
	}
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, u_tlas, gl_RayFlagsNoneEXT, mask, origin, tMin, dir, tMax);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
			uint customIndex = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
			if (!rt_class_dynamic(customIndex)) {
				rayQueryConfirmIntersectionEXT(rq);
				continue;
			}
			uint geom = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
			uint prim = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
			vec2 bary = rayQueryGetIntersectionBarycentricsEXT(rq, false);
			bool front = rayQueryGetIntersectionFrontFaceEXT(rq, false);
			RtTriangle tri = rt_fetch_triangle(customIndex, geom, prim);
			if (rt_casts_shadow(tri) && rt_hit_accepted(tri, bary, front, dir)) {
				rayQueryConfirmIntersectionEXT(rq);
			}
		}
	}
	if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
		payload.hitT = rayQueryGetIntersectionTEXT(rq, true);
		payload.customIndex = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
		payload.primitive = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
		payload.geometry = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, true)) |
			(rayQueryGetIntersectionFrontFaceEXT(rq, true) ? RT_HIT_FRONT_FACING : 0u);
		payload.bary = rayQueryGetIntersectionBarycentricsEXT(rq, true);
		return true;
	}
	return false;
}

// 1 when nothing in the mask's instances blocks the segment, else 0; a solid
// ray is blocked by any static world surface, alpha-tested or not.
// The last shadow ray's blocker (hitT -1 for none), for r_rt_debug_light.
RtHitPayload g_shadowBlocker;

float rt_trace_shadow_mask(vec3 origin, vec3 dir, float tMax, uint mask, bool solid, out float reactive)
{
	reactive = 0.0;
	g_shadowBlocker.hitT = -1.0;
	if (tMax <= 0.02 || mask == 0u) {
		return 1.0;
	}
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, u_tlas, gl_RayFlagsTerminateOnFirstHitEXT, mask, origin, 0.01, dir, tMax);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
			uint customIndex = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
			bool moving = rt_class_dynamic(customIndex);
			if (solid && !moving) {
				rayQueryConfirmIntersectionEXT(rq);
				continue;
			}
			uint geom = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
			uint prim = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
			vec2 bary = rayQueryGetIntersectionBarycentricsEXT(rq, false);
			bool front = rayQueryGetIntersectionFrontFaceEXT(rq, false);
			RtTriangle tri = rt_fetch_triangle(customIndex, geom, prim);
			if (rt_casts_shadow(tri) && rt_hit_accepted(tri, bary, front, dir)) {
				rayQueryConfirmIntersectionEXT(rq);
			}
		}
	}
	if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
		uint customIndex = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
		g_shadowBlocker.hitT = rayQueryGetIntersectionTEXT(rq, true);
		g_shadowBlocker.customIndex = customIndex;
		g_shadowBlocker.primitive = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
		g_shadowBlocker.geometry = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, true)) |
			(rayQueryGetIntersectionFrontFaceEXT(rq, true) ? RT_HIT_FRONT_FACING : 0u);
		g_shadowBlocker.bary = rayQueryGetIntersectionBarycentricsEXT(rq, true);
		uint cls = instance_class(customIndex);
		if (cls == RT_CLASS_DYNAMIC || cls == RT_CLASS_BODY || cls == RT_CLASS_WEAPON) {
			reactive = 1.0;
		}
		return 0.0;
	}
	return 1.0;
}

// The light the map's alphashadow and lightfilter surfaces let through along
// the segment (rt_filter.glsl), evaluated inline without SBT dispatch.
vec3 rt_trace_filter(vec3 origin, vec3 dir, float tMin, float tMax)
{
	if ((u_frame.flags.x & RT_FRAME_FILTERS) == 0u || !(tMax > tMin)) {
		return vec3(1.0);
	}
	vec3 transmission = vec3(1.0);
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, u_tlas, gl_RayFlagsNoOpaqueEXT, RT_MASK_FILTER, origin, tMin, dir, tMax);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
			uint customIndex = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
			uint geom = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
			uint prim = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
			vec2 bary = rayQueryGetIntersectionBarycentricsEXT(rq, false);
			RtTriangle tri = rt_fetch_triangle(customIndex, geom, prim);
			transmission *= rt_filter_transmission(tri, bary);
			if (all(lessThanEqual(transmission, vec3(0.001)))) {
				transmission = vec3(0.0);
				rayQueryTerminateEXT(rq);
			}
		}
	}
	return transmission;
}

#endif
