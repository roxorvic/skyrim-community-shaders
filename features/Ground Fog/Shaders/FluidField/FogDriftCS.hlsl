// Ground fog v3 (D194), item 5: the ambient drift's stream function (two scales of slowly changing noise) once per
// DRIFT_TEXEL cells, toroidal over the grid, times Drift; FogInputsCS takes its curl, so the drift never piles fog up.
// Item 9c (Bridson et al. 2007): ramped to zero near rock and closed cells, so the drift runs along walls instead of into
// them, and scaled by a slow large-scale noise, so its strength varies by area.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

RWTexture2D<float> DriftOut : register(u0);

/** World units from a wall over which the drift's stream function ramps up. */
static const float WALL_RAMP = 96.0;
/** The drift's strength by area: its range, the span of its areas and how slowly they change (seconds). */
static const float2 AREA_RANGE = float2(0.4, 1.3);
static const float AREA_SPAN = 3000.0;
static const float AREA_PERIOD = 120.0;

/** Smooth value noise over a lattice, 0 to 1 (the ambient drift's stream function). */
float StreamNoise(float3 p)
{
	const float3 i = floor(p), f = p - i;
	const float3 u = f * f * (3.0 - 2.0 * f);
	float corners[8];
	[unroll] for (uint k = 0; k < 8; k++)
	{
		const float3 c = i + float3(k & 1, (k >> 1) & 1, k >> 2);
		uint h = asuint(int(c.x)) * 374761393u + asuint(int(c.y)) * 668265263u + asuint(int(c.z)) * 2147483647u;
		h = (h ^ (h >> 13)) * 1274126177u;
		corners[k] = float((h ^ (h >> 16)) & 0xFFFF) / 65535.0;
	}
	const float x0 = lerp(lerp(corners[0], corners[1], u.x), lerp(corners[2], corners[3], u.x), u.y);
	const float x1 = lerp(lerp(corners[4], corners[5], u.x), lerp(corners[6], corners[7], u.x), u.y);
	return lerp(x0, x1, u.z);
}

/** Slowly changing noise at a world position, over eddies SPAN units across, centred on zero and times the span (its
 * curl then has the speed the old curl-of-noise drift had). */
float Eddies(float2 xy, float span, float period)
{
	return (StreamNoise(float3(xy / span, Time / period + span)) - 0.5) * span;
}

/** Bridson et al.'s ramp: 0 at a wall, 1 from WALL_RAMP out, smooth (its slope is 0 at the far end). */
float WallRamp(float2 xy)
{
	const int2 cell = int2(floor(xy / CellSize));
	const int reach = int(ceil(WALL_RAMP / CellSize));
	float nearest = WALL_RAMP;
	// Every other cell: a wall a cell thick is still found, at half the lookups
	for (int y = -reach; y <= reach; y += 2)
		for (int x = -reach; x <= reach; x += 2) {
			const int2 other = cell + int2(x, y);
			if (InGrid(other) && Solid(other))
				nearest = min(nearest, length(float2(x, y)) * CellSize);
		}
	const float r = nearest / WALL_RAMP;
	return r >= 1.0 ? 1.0 : r * (15.0 / 8.0 - r * r * (10.0 / 8.0 - r * r * (3.0 / 8.0)));
}

// DRIFT_TEXELS² texels, 8 x 8 a group, groups in one row (FogSolver::Drift)
[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	static const uint GROUPS = DRIFT_TEXELS / 8;
	const uint2 texel = uint2(group.x % GROUPS, group.x / GROUPS) * 8 + thread.xy;
	const int2 driftMin = DriftMin();
	const int2 world = driftMin + ((int2(texel) - driftMin) & (DRIFT_TEXELS - 1));
	const float2 centre = (float2(world) + 0.5) * DRIFT_TEXEL * CellSize;
	// Large slow eddies and smaller quicker ones
	const float area = lerp(AREA_RANGE.x, AREA_RANGE.y, StreamNoise(float3(centre / AREA_SPAN, Time / AREA_PERIOD + 7.0)));
	DriftOut[texel] = (Eddies(centre, 600.0, 40.0) + 0.6 * Eddies(centre, 200.0, 15.0)) * area * WallRamp(centre) * Drift;
}
