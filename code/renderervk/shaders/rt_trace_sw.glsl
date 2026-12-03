// Tracing without VK_KHR_ray_tracing_pipeline: the compute backend
// (rt_trace.comp). Each instance's triangles sit in a binary BVH built on the
// CPU (code/renderervk/rt/rt_bvh.c), traversed nearest child first. Hits
// follow the ray-tracing pipeline's rules: opaque geometry counts from either
// side, masked geometry checks prepacked flags before fetching vertices,
// radiance rays keep the nearest hit and shadow rays stop at the first.
//
// Requires: rt_common.glsl, rt_bindings.glsl (with RT_SOFTWARE_TRACE),
// rt_material.glsl, rt_geometry.glsl, rt_filter.glsl.

#ifndef RT_TRACE_SW_GLSL
#define RT_TRACE_SW_GLSL

// the builder keeps BVHs within RT_BVH_MAX_DEPTH = 24
const uint RT_SW_STACK = 48u;

// barycentric slack: neighbouring triangles overlap along a shared edge, so a
// ray cannot slip between them through rounding
const float RT_SW_EDGE_EPSILON = 1e-6;

RtHitPayload payload;

RtBvhNode rt_sw_node(bool dynamic, uint index)
{
	return dynamic ? u_dynamicBvh.nodes[index] : u_worldBvh.nodes[index];
}

RtBvhTri rt_sw_tri(bool dynamic, uint index)
{
	return dynamic ? u_dynamicTris.tris[index] : u_worldTris.tris[index];
}

// Pack a deferred child's (first, count) directly into a single uint so stack
// pops never reload RtBvhNode from global memory. Tag 255 falls back to node
// reload if a pathological coincident leaf exceeds 254 triangles or 24-bit index.
uint rt_sw_pack_child(uint childNodeIdx, RtBvhNode child)
{
	uint first = floatBitsToUint(child.bmin.w);
	uint count = floatBitsToUint(child.bmax.w);
	if (count < 255u && first < 0x01000000u) {
		return first | (count << 24u);
	}
	return 0xFF000000u | (childNodeIdx & 0x00FFFFFFu);
}

// The slab test: the distance at which the ray enters the box within
// [tMin, tMax], or -1. Subtracting origin before multiplying by invDir avoids
// catastrophic FMA cancellation on large maps with grazing rays.
float rt_sw_box(vec3 origin, vec3 invDir, RtBvhNode node, float tMin, float tMax)
{
	vec3 t0 = (node.bmin.xyz - origin) * invDir;
	vec3 t1 = (node.bmax.xyz - origin) * invDir;
	vec3 lo = min(t0, t1);
	vec3 hi = max(t0, t1);
	float enter = max(max(lo.x, lo.y), max(lo.z, tMin));
	float leave = min(min(hi.x, hi.y), min(hi.z, tMax));
	return enter <= leave ? enter : -1.0;
}

// Moller-Trumbore against precomputed (p0, e1 = p1 - p0, e2 = p2 - p0).
// bary holds the weights of v1 and v2, as the hardware's hit attribute does.
bool rt_sw_triangle(vec3 origin, vec3 dir, vec3 p0, vec3 e1, vec3 e2, float tMin, float tMax,
	out float t, out vec2 bary, out bool front)
{
	vec3 p = cross(dir, e2);
	float det = dot(e1, p);
	t = 0.0;
	bary = vec2(0.0);
	front = false;
	if (det == 0.0) {
		return false;
	}
	float inv = 1.0 / det;
	vec3 s = origin - p0;
	float u = dot(s, p) * inv;
	if (u < -RT_SW_EDGE_EPSILON || u > 1.0 + RT_SW_EDGE_EPSILON) {
		return false;
	}
	vec3 q = cross(s, e1);
	float v = dot(dir, q) * inv;
	if (v < -RT_SW_EDGE_EPSILON || u + v > 1.0 + RT_SW_EDGE_EPSILON) {
		return false;
	}
	t = dot(e2, q) * inv;
	if (!(t > tMin && t < tMax)) {
		return false;
	}
	bary = clamp(vec2(u, v), vec2(0.0), vec2(1.0));
	// det = -dot(dir, e1 x e2); Quake's front faces wind clockwise seen from
	// in front, so e1 x e2 points away from a ray that meets the front
	front = det < 0.0;
	return true;
}

// Trace against the instances in mask. A radiance ray records its nearest
// hit in hit; a shadow ray (firstHit) returns at its first. A solid ray takes
// the world's masked geometry as opaque, as the map compilers' light rays
// took it, and alpha-tests the models, movers, weapon and body they never saw.
bool rt_sw_trace(vec3 origin, vec3 dir, float tMin, float tMax, uint mask, bool firstHit, bool solid,
	inout RtHitPayload hit)
{
	vec3 safeDir = vec3(
		abs(dir.x) > 1e-12 ? dir.x : (dir.x < 0.0 ? -1e-12 : 1e-12),
		abs(dir.y) > 1e-12 ? dir.y : (dir.y < 0.0 ? -1e-12 : 1e-12),
		abs(dir.z) > 1e-12 ? dir.z : (dir.z < 0.0 ? -1e-12 : 1e-12));
	vec3 invDir = 1.0 / safeDir;
	float best = tMax;
	bool found = false;
	uint instanceCount = min(u_frame.swInfo.x, RT_SW_MAX_INSTANCES);
	// Keep packed (first, count) and entry distance with each deferred child.
	uvec2 stack[RT_SW_STACK];

	for (uint i = 0u; i < instanceCount; i++) {
		uvec4 a = u_frame.swInstances[i * 2u];			// nodes, triangles, class, mask
		uvec4 b = u_frame.swInstances[i * 2u + 1u];	// first opaque, first masked, dynamic
		if ((a.w & mask) == 0u) {
			continue;
		}
		bool dynamic = b.z != 0u;
		RtBvhNode root = rt_sw_node(dynamic, a.x);
		if (rt_sw_box(origin, invDir, root, tMin, best) < 0.0) {
			continue;
		}
		uint first = floatBitsToUint(root.bmin.w);
		uint count = floatBitsToUint(root.bmax.w);
		uint sp = 0u;
		for (;;) {
			if (count == 0u) {
				// interior: descend into the nearer child, pack the farther on the stack
				RtBvhNode left = rt_sw_node(dynamic, a.x + first);
				RtBvhNode right = rt_sw_node(dynamic, a.x + first + 1u);
				float tl = rt_sw_box(origin, invDir, left, tMin, best);
				float tr = rt_sw_box(origin, invDir, right, tMin, best);
				if (tl >= 0.0 && tr >= 0.0) {
					bool leftFirst = tl <= tr;
					if (sp < RT_SW_STACK) {
						stack[sp++] = uvec2(
							leftFirst ? rt_sw_pack_child(first + 1u, right) : rt_sw_pack_child(first, left),
							floatBitsToUint(leftFirst ? tr : tl));
					}
					RtBvhNode nearNode = leftFirst ? left : right;
					first = floatBitsToUint(nearNode.bmin.w);
					count = floatBitsToUint(nearNode.bmax.w);
					continue;
				}
				if (tl >= 0.0) {
					first = floatBitsToUint(left.bmin.w);
					count = floatBitsToUint(left.bmax.w);
					continue;
				}
				if (tr >= 0.0) {
					first = floatBitsToUint(right.bmin.w);
					count = floatBitsToUint(right.bmax.w);
					continue;
				}
			} else {
				for (uint k = 0u; k < count; k++) {
					RtBvhTri tri = rt_sw_tri(dynamic, a.y + first + k);
					float t;
					vec2 bary;
					bool front;
					if (!rt_sw_triangle(origin, dir, tri.v0.xyz, tri.v1.xyz, tri.v2.xyz, tMin, best, t, bary, front)) {
						continue;
					}
					uint prim = floatBitsToUint(tri.v0.w);
					uint triFlags = floatBitsToUint(tri.v1.w);
					bool masked = prim >= b.y;
					uint geometry = masked ? 1u : 0u;
					uint local = prim - (masked ? b.y : b.x);
					if (masked && (!solid || dynamic)) {
						if ((firstHit || solid) && (triFlags & RT_TRI_NOSHADOW) != 0u) {
							continue;
						}
						if ((triFlags & RT_TRI_MASKED) != 0u) {
							if ((triFlags & RT_TRI_TWO_SIDED) == 0u) {
								bool cullFront = (triFlags & RT_TRI_CULL_FRONT) != 0u;
								if (cullFront ? front : !front) {
									continue;
								}
							}
							RtTriangle shaded = rt_fetch_triangle(a.z << 20u, geometry, local);
							RtMaterial m = rt_triangle_material(shaded);
							if (!rt_material_covered(m, rt_hit_attribs_masked(shaded, bary, dir))) {
								continue;
							}
						}
					}
					best = t;
					found = true;
					hit.hitT = t;
					hit.customIndex = a.z << 20u;
					hit.primitive = local;
					hit.geometry = geometry | (front ? RT_HIT_FRONT_FACING : 0u);
					hit.bary = bary;
					if (firstHit) {
						return true;
					}
				}
			}
			// the next kept node the ray still reaches before its best hit
			bool more = false;
			while (sp > 0u) {
				uvec2 deferred = stack[--sp];
				if (uintBitsToFloat(deferred.y) <= best) {
					uint tag = deferred.x >> 24u;
					if (tag == 255u) {
						RtBvhNode reloaded = rt_sw_node(dynamic, a.x + (deferred.x & 0x00FFFFFFu));
						first = floatBitsToUint(reloaded.bmin.w);
						count = floatBitsToUint(reloaded.bmax.w);
					} else {
						first = deferred.x & 0x00FFFFFFu;
						count = tag;
					}
					more = true;
					break;
				}
			}
			if (!more) {
				break;
			}
		}
	}
	return found;
}

// The nearest hit along the ray, in payload.
bool trace_radiance(vec3 origin, vec3 dir, float tMin, float tMax, uint mask)
{
	payload.hitT = -1.0;
	return rt_sw_trace(origin, dir, tMin, tMax, mask, false, false, payload);
}

// The nearest surface along the ray, in payload, with every surface solid.
bool trace_solid(vec3 origin, vec3 dir, float tMin, float tMax, uint mask)
{
	payload.hitT = -1.0;
	return rt_sw_trace(origin, dir, tMin, tMax, mask, false, true, payload);
}

// 1 when nothing in the mask's instances blocks the segment, else 0; a solid
// ray is blocked by any surface, alpha-tested or not.
// The last shadow ray's blocker (hitT -1 for none), for r_rt_debug_light
RtHitPayload g_shadowBlocker;

float rt_trace_shadow_mask(vec3 origin, vec3 dir, float tMax, uint mask, bool solid, out float reactive)
{
	reactive = 0.0;
	g_shadowBlocker.hitT = -1.0;
	if (tMax <= 0.02) {
		return 1.0;
	}
	bool blocked = rt_sw_trace(origin, dir, 0.01, tMax, mask, true, solid, g_shadowBlocker);
	if (blocked) {
		uint cls = instance_class(g_shadowBlocker.customIndex);
		if (cls == RT_CLASS_DYNAMIC || cls == RT_CLASS_BODY || cls == RT_CLASS_WEAPON) reactive = 1.0;
	}
	return blocked ? 0.0 : 1.0;
}

// The light the map's alphashadow and lightfilter surfaces let through along
// the segment (rt_filter.glsl), scaled at every one the filter instance holds.
vec3 rt_trace_filter(vec3 origin, vec3 dir, float tMin, float tMax)
{
	if ((u_frame.flags.x & RT_FRAME_FILTERS) == 0u || !(tMax > tMin)) {
		return vec3(1.0);
	}
	vec3 safeDir = vec3(
		abs(dir.x) > 1e-12 ? dir.x : (dir.x < 0.0 ? -1e-12 : 1e-12),
		abs(dir.y) > 1e-12 ? dir.y : (dir.y < 0.0 ? -1e-12 : 1e-12),
		abs(dir.z) > 1e-12 ? dir.z : (dir.z < 0.0 ? -1e-12 : 1e-12));
	vec3 invDir = 1.0 / safeDir;
	vec3 transmission = vec3(1.0);
	uint instanceCount = min(u_frame.swInfo.x, RT_SW_MAX_INSTANCES);
	uint stack[RT_SW_STACK];

	for (uint i = 0u; i < instanceCount; i++) {
		uvec4 a = u_frame.swInstances[i * 2u];
		uvec4 b = u_frame.swInstances[i * 2u + 1u];
		if ((a.w & RT_MASK_FILTER) == 0u) {
			continue;
		}
		bool dynamic = b.z != 0u;
		RtBvhNode root = rt_sw_node(dynamic, a.x);
		if (rt_sw_box(origin, invDir, root, tMin, tMax) < 0.0) {
			continue;
		}
		uint first = floatBitsToUint(root.bmin.w);
		uint count = floatBitsToUint(root.bmax.w);
		uint sp = 0u;
		for (;;) {
			if (count == 0u) {
				// every hit counts, in any order: visit both children
				RtBvhNode left = rt_sw_node(dynamic, a.x + first);
				RtBvhNode right = rt_sw_node(dynamic, a.x + first + 1u);
				bool reachLeft = rt_sw_box(origin, invDir, left, tMin, tMax) >= 0.0;
				bool reachRight = rt_sw_box(origin, invDir, right, tMin, tMax) >= 0.0;
				if (reachLeft && reachRight) {
					if (sp < RT_SW_STACK) {
						stack[sp++] = rt_sw_pack_child(first + 1u, right);
					}
					first = floatBitsToUint(left.bmin.w);
					count = floatBitsToUint(left.bmax.w);
					continue;
				}
				if (reachLeft) {
					first = floatBitsToUint(left.bmin.w);
					count = floatBitsToUint(left.bmax.w);
					continue;
				}
				if (reachRight) {
					first = floatBitsToUint(right.bmin.w);
					count = floatBitsToUint(right.bmax.w);
					continue;
				}
			} else {
				for (uint k = 0u; k < count; k++) {
					RtBvhTri tri = rt_sw_tri(dynamic, a.y + first + k);
					float t;
					vec2 bary;
					bool front;
					if (!rt_sw_triangle(origin, dir, tri.v0.xyz, tri.v1.xyz, tri.v2.xyz, tMin, tMax, t, bary, front)) {
						continue;
					}
					uint prim = floatBitsToUint(tri.v0.w);
					RtTriangle shaded = rt_fetch_triangle(a.z << 20u, 0u, prim - b.x);
					transmission *= rt_filter_transmission(shaded, bary);
					if (all(lessThanEqual(transmission, vec3(0.001)))) {
						return vec3(0.0);
					}
				}
			}
			if (sp == 0u) {
				break;
			}
			uint packed = stack[--sp];
			uint tag = packed >> 24u;
			if (tag == 255u) {
				RtBvhNode reloaded = rt_sw_node(dynamic, a.x + (packed & 0x00FFFFFFu));
				first = floatBitsToUint(reloaded.bmin.w);
				count = floatBitsToUint(reloaded.bmax.w);
			} else {
				first = packed & 0x00FFFFFFu;
				count = tag;
			}
		}
	}
	return transmission;
}

#endif
