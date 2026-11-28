// Ground fog v3 (D194), pass 2, per level: each outflow speeds up by the fall of the fog's surface to the level it flows
// into (Target, D195; baked by FogTargetsCS, 6a). Nothing flows into a rock from ground no higher than its top (across a rock, only level or down),
// across the grid's edge or into a closed level. Outflows are scaled so a level never sends more than it holds: depth
// stays positive and fog is conserved.

#define FOG_BEDS t0
#define FOG_TARGETS t3
#include "FluidField/FogCommon.hlsli"

Texture2DArray<float> DepthIn : register(t1);
Texture2DArray<float4> FluxIn : register(t2);
RWTexture2DArray<float4> Flux : register(u0);

/** Seconds of wind speed taken as surface tilt: at 80 units a second, 16 units a cell (climbs about 15 degrees). */
static const float WIND_HEAD = 0.2;
/** 5c4: how much lower a wholly sheltered cell (an inner corner) stands to the flow, times Ground Thickness: its fog stands
 * that much deeper at rest (a straight wall's foot 0.63 of it). Only moves fog. */
static const float WALL_POOL = 0.5;

/** 5k4: a level's exposure to the wind (FogTargetsCS Exposure): its tilt is the wind's times it, so a lee keeps its fog; the
 * lower level (under an overhang) is open. */
float ExposureOf(int2 cell, uint level)
{
	return level == 0 ? float(Targets[TexelOf(cell)] >> 24) / 255.0 : 1.0;
}

/** 5c4: a level's shelter (FogTargetsCS Shelter); the lower level has none. */
float ShelterOf(int2 cell, uint level)
{
	return level == 0 ? float((Targets[TexelOf(cell)] >> 16) & 255) / 255.0 : 0.0;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Resolution))
		return;
	const uint level = id.z;
	const int2 cell = CellOf(id.xy);
	const float4 bed = Bed[id];
	const float depth = DepthIn[id];
	if (bed.z == KIND_CLOSED || depth <= 0.0) {
		Flux[id] = 0.0;
		return;
	}
	const float surface = bed.x + depth;
	const float shelter = ShelterOf(cell, level);
	const float2 wind = WindAt((float2(cell) + 0.5) * CellSize) * ExposureOf(cell, level);  // 5j: with its gusts; 5k4: in the lee less
	const float4 old = FluxIn[id] * exp(-FluxDamping * DeltaTime);
	float outflow[4] = { old.x, old.y, old.z, old.w };
	[unroll] for (int d = 0; d < 4; d++)
	{
		const int target = BakedTarget(cell, level, d);
		bool open = target >= 0;
		float fall = 0.0;
		if (open) {
			const uint3 there = uint3(TexelOf(cell + DIRECTIONS[d]), target);
			const float4 otherBed = Bed[there];
			open = !(otherBed.z == KIND_ROCK && (bed.z == KIND_ROCK ? bed.x < otherBed.x : bed.x <= otherBed.x));
			// The weather's wind as pressure: as if the fog's surface tilted downwind, so it climbs windward slopes, slips off ridges
			// 5c4: and toward shelter, as if the sheltered cell stood lower
			fall = surface - otherBed.x - DepthIn[there] + dot(wind, float2(DIRECTIONS[d])) * WIND_HEAD + WALL_POOL * GroundThickness * (ShelterOf(cell + DIRECTIONS[d], uint(target)) - shelter);
		}
		outflow[d] = open ? max(outflow[d] + DeltaTime * Gravity * fall / CellSize, 0.0) : 0.0;
	}
	float4 flux = float4(outflow[0], outflow[1], outflow[2], outflow[3]);
	const float total = (flux.x + flux.y + flux.z + flux.w) * DeltaTime;
	Flux[id] = total > depth ? flux * (depth / total) : flux;
}
