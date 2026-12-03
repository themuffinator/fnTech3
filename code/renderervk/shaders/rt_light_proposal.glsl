// Copyright (C) 2026 fnTech3 contributors. GPL-2.0-or-later.
#ifndef RT_LIGHT_PROPOSAL_GLSL
#define RT_LIGHT_PROPOSAL_GLSL

// The bounded cell list is an efficient proposal, not the set of lights
// that exists. A weighted global component gives every emitter support on
// both sides of an overflowed cell boundary. An O(1) Vose/Walker alias table
// and packed exact float PMFs follow the cells in the same immutable buffer
// (rt/rt_lights.c RT_BuildLightAliasTable).
uint rt_global_light_offset()
{
	return u_frame.lightGridDims.x * u_frame.lightGridDims.y * u_frame.lightGridDims.z;
}

float rt_global_light_pdf(uint index)
{
	uint count = u_frame.counts.w;
	if (index >= count) {
		return 0.0;
	}
	uvec2 pair = u_lightGrid.cells[rt_global_light_offset() + count + (index >> 1u)];
	return uintBitsToFloat((index & 1u) == 0u ? pair.x : pair.y);
}

uint rt_global_light_pick(float u)
{
	uint count = u_frame.counts.w;
	if (count <= 1u) {
		return 0u;
	}
	float scaled = u * float(count);
	uint bin = min(uint(scaled), count - 1u);
	float frac = scaled - float(bin);
	uvec2 entry = u_lightGrid.cells[rt_global_light_offset() + bin];
	return frac < uintBitsToFloat(entry.x) ? bin : entry.y;
}

uint rt_local_light_slot(uvec2 cell, uint index)
{
	if (index >= u_frame.counts.w && index < u_frame.counts.w + u_frame.flags.w) {
		return cell.y + index - u_frame.counts.w;
	}
	uint lo = 0u, hi = cell.y;
	while (lo < hi) {
		uint mid = (lo + hi) / 2u;
		uint id = u_lightIndices.indices[cell.x + mid];
		if (id < index) lo = mid + 1u;
		else hi = mid;
	}
	return lo < cell.y && u_lightIndices.indices[cell.x + lo] == index ? lo : ~0u;
}

float rt_light_proposal_pdf(uvec2 cell, uint total, float globalShare, uint index)
{
	float local = total > 0u && rt_local_light_slot(cell, index) != ~0u ? 1.0 / float(total) : 0.0;
	return globalShare * rt_global_light_pdf(index) + (1.0 - globalShare) * local;
}

#endif
