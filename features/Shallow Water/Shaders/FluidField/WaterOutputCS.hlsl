// Fluid Field water, pass 5: outputs for other shaders. Surface: (slope x, slope y, water surface height - RefZ, coverage);
// Flow: (cell-centred velocity, foam, depth). Coverage is 0 when dry (-1 when dry over a bed at or over the water's level, for
// SimFilm; PAST_CREST past a falls' crest with SWE_ONE_SHORE) and fades out toward the edge and shores.
// The height is the sim's water surface, absolute (against RefZ, for half-float precision): PBR Water's surface sits on
// it inside the sim's area, each draw against its own plane (DisplaceSurface), so overlapping vanilla planes cannot offset
// it. Dry cells beside water carry the water's level, so the surface never drains into a wall.

#include "FluidField/WaterCommon.hlsli"
// (after WaterCommon.hlsli, whose SimTime it reads: kept apart so the includes are not sorted)
#include "FluidField/SlowWaterNoise.hlsli"

Texture2D<float> Depth : register(t0);
Texture2D<float2> Velocity : register(t1);
Texture2D<float2> CellMap : register(t2);
Texture2D<float> Foam : register(t3);

RWTexture2D<float4> SurfaceOut : register(u0);
RWTexture2D<float4> FlowOut : register(u1);

/** @brief How fast the water's depth is changing at a cell, world units per second: the net flux out of it (WaterHeightCS's). */
float DepthRate(int2 c)
{
	const float d = min(LoadDepth(Depth, c), MaxDepth);
	const float2 here = LoadClamped(Velocity, c);
	const float uE = LoadClamped(Velocity, c + int2(1, 0)).x, vN = LoadClamped(Velocity, c + int2(0, 1)).y;
	const float fluxW = here.x * (here.x > 0.0 ? min(LoadDepth(Depth, c + int2(-1, 0)), MaxDepth) : d);
	const float fluxE = uE * (uE > 0.0 ? d : min(LoadDepth(Depth, c + int2(1, 0)), MaxDepth));
	const float fluxS = here.y * (here.y > 0.0 ? min(LoadDepth(Depth, c + int2(0, -1)), MaxDepth) : d);
	const float fluxN = vN * (vN > 0.0 ? d : min(LoadDepth(Depth, c + int2(0, 1)), MaxDepth));
	return (fluxE - fluxW + fluxN - fluxS) / CellSize;
}

/** @brief How lively the surface is round a cell: the mean of DepthRate's size over 3 x 3 cells (a wave's own nodes pass through). */
float Liveliness(int2 c)
{
	float sum = 0.0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
			sum += (2.0 - abs(x)) * (2.0 - abs(y)) * abs(DepthRate(c + int2(x, y)));
	}
	return sum / 16.0;
}

/**
 * @brief Past a brink's crest line (the falls' top, across its direction) its pool's plane runs on over the drop: there
 * the surface is written CREST_DROP (world units) under the pool's level, where the water shader ends the plane
 * (WaterSurface.hlsli DRAINED) and the falls' sheet is the water. CREST_REACH: how far past the line, world units.
 * With SWE_ONE_SHORE the dry cells there are marked instead (coverage PAST_CREST), whatever their level.
 */
static const float CREST_DROP = 100.0;
static const float CREST_REACH = 1024.0;

bool PastCrest(float2 a_worldPos, float a_level)
{
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
#if SWE_ONE_SHORE
		// Any brink's footprint: the caller asks only for dry cells, where water has left its pool (see main)
		if (c.Kind > 0.0 || dot(c.Direction, c.Direction) < 0.5)
#else
		if (c.Kind > 0.0 || abs(a_level - c.Level) > FALL_LEVEL_MATCH || dot(c.Direction, c.Direction) < 0.5)
#endif
			continue;
		const float2 d = a_worldPos - c.Position;
		const float along = dot(d, c.Direction);
		const float2 across = d - along * c.Direction;
		if (along > 0.0 && along < CREST_REACH && dot(across, across) < c.HalfWidth * c.HalfWidth)
			return true;
	}
	return false;
}

/** @brief Steepest surface slope passed to the water shader (rise over run): guards against spikes at jagged edges. */
static const float MAX_SLOPE = 0.35;
/** @brief Depth (units, ~6 cm) from which water on a rock or bank shows fully as a sheet; a film fades out below it. */
static const float SHEET_DEPTH = 4.0;
/** @brief Cells round a dry cell whose pool water sets the level it carries. */
static const int CARRY_REACH = 4;
/** @brief Depth (units) over which a cell's weight in the carried level rises from nothing (just wet) to full. */
static const float WET_RAMP = 3.0;
/** @brief World units a dry cell's carried water level stays under the obstacle's own surface, so it never shows through. */
static const float SKIN_MARGIN = 2.0;
#if !SWE_NO_LEVEL
/** @brief World units under a rock's sampled surface the mesh is held in cells with no water near (the sampling is coarse). */
static const float DEEP_MARGIN = 35.0;
#endif
// The displayed height blends from the carried level to the cell's own over WET_RAMP of its depth and of vanilla's depth
#ifndef SWE_DISPLAY_BLEND
#	define SWE_DISPLAY_BLEND 1
#endif

float Eta(int2 logical, float fallback)
{
	uint2 storage = LogicalToStorage(clamp(logical, 0, int(GridRes) - 1));
	float depth = Depth[storage];
	// A dry neighbour has no surface; use this cell's so the shoreline does not read as a cliff
	return depth > WetThreshold ? CellMap[storage].x + depth : fallback;
}

bool IsWet(int2 logical)
{
	return Depth[LogicalToStorage(clamp(logical, 0, int(GridRes) - 1))] > WetThreshold;
}

float2 SlopeAt(int2 logical)
{
	uint2 storage = LogicalToStorage(clamp(logical, 0, int(GridRes) - 1));
	float eta = CellMap[storage].x + Depth[storage];
	return float2(Eta(logical + int2(1, 0), eta) - Eta(logical + int2(-1, 0), eta),
			   Eta(logical + int2(0, 1), eta) - Eta(logical + int2(0, -1), eta)) /
	       (2.0 * CellSize);
}

/**
 * @brief The level of the pool water round a cell: a Gaussian-weighted mean of the vanilla-wet cells within CARRY_REACH,
 * each weighted up gradually with its depth so a neighbour turning wet or dry moves the level a little instead of
 * switching it (the nearest-cell pick flickered along every wall). a_weight: the summed weight, 0 with no water near.
 * With SWE_ONE_SHORE every wet cell counts, and the level is the nearest ones' (a Gaussian one cell wide): the water's
 * own level extended flat into the bank, not a mean that lags a sloping surface; a_weight still sums CARRY_REACH's.
 */
float PoolLevel(int2 logical, out float a_weight)
{
	float sum = 0.0;
	a_weight = 0.0;
#if SWE_ONE_SHORE
	float levelWeight = 0.0;
#endif
	[loop] for (int y = -CARRY_REACH; y <= CARRY_REACH; y++)
	{
		[loop] for (int x = -CARRY_REACH; x <= CARRY_REACH; x++)
		{
			const uint2 storage = LogicalToStorage(clamp(logical + int2(x, y), 0, int(GridRes) - 1));
			const float nDepth = Depth[storage];
			const float2 nMap = CellMap[storage];
#if !SWE_ONE_SHORE
			if (nMap.y <= WetThreshold)
				continue;
#endif
#if SWE_ONE_SHORE
			const float ramp = saturate((nDepth - WetThreshold) / WET_RAMP);
			const float w = ramp * exp(-float(x * x + y * y) / (CARRY_REACH * CARRY_REACH * 0.5));
			const float nearWeight = ramp * exp(-float(x * x + y * y));
			sum += (nMap.x + nDepth) * nearWeight;
			levelWeight += nearWeight;
#else
			const float w = saturate((nDepth - WetThreshold) / WET_RAMP) * exp(-float(x * x + y * y) / (CARRY_REACH * CARRY_REACH * 0.5));
			sum += (nMap.x + nDepth) * w;
#endif
			a_weight += w;
		}
	}
#if SWE_ONE_SHORE
	return levelWeight > 0.0 ? sum / levelWeight : 0.0;
#else
	return a_weight > 0.0 ? sum / a_weight : 0.0;
#endif
}

#if !SWE_NO_LEVEL
/** @brief The lowest of the water map's vanilla levels around a world position, or 1e30 where none has water. */
float LowestVanillaLevel(float2 worldPos)
{
	int2 i = int2(floor(worldPos / MapSpacing));
	float lowest = 1e30;
	[unroll] for (int y = -1; y <= 2; y++)
	{
		[unroll] for (int x = -1; x <= 2; x++)
		{
			float level = LoadMapLattice(i + int2(x, y)).y;
			if (HasWater(level))
				lowest = min(lowest, level);
		}
	}
	return lowest;
}
#endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	int2 logical = StorageToLogical(id);
	float depth = Depth[id];
	float2 cellMap = CellMap[id];
	bool wet = depth > WetThreshold;

	float eta = cellMap.x + depth;

	// Tent-smoothed over wet 3 x 3 cells, so water piled against a bank is not a one-cell spike
	float2 slope = 0.0;
	float slopeWeight = 0.0;
	[unroll] for (int dy = -1; dy <= 1; dy++)
	{
		[unroll] for (int dx = -1; dx <= 1; dx++)
		{
			int2 n = logical + int2(dx, dy);
			float w = (2.0 - abs(dx)) * (2.0 - abs(dy));
			if (IsWet(n)) {
				slope += SlopeAt(n) * w;
				slopeWeight += w;
			}
		}
	}
	slope = slopeWeight > 0.0 ? slope / slopeWeight : 0.0;

	// The wet cells within two cells: the shore fade, vanilla's level here, and the level a dry cell carries
	float wetCount = 0.0, nearSum = 0.0, nearCount = 0.0;
	[unroll] for (int fy = -2; fy <= 2; fy++)
	{
		[unroll] for (int fx = -2; fx <= 2; fx++)
		{
			int2 n = logical + int2(fx, fy);
			if (IsWet(n)) {
				wetCount += 1.0;
				if (abs(fx) <= 1 && abs(fy) <= 1) {
					// Weighted by depth: a film is wet rock, not water standing on it (films pushed up rock faces stood as a
					// toothed band along every wall once the tessellated mesh was fine enough to show them). Only vanilla's
					// water: water perched on a rock top lifted the surface over its pool
					const uint2 ns = LogicalToStorage(clamp(n, 0, int(GridRes) - 1));
					const float w = CellMap[ns].y > WetThreshold ? smoothstep(0.0, SHEET_DEPTH, Depth[ns] - WetThreshold) : 0.0;
					nearSum += Eta(n, 0.0) * w;
					nearCount += w;
				}
			}
		}
	}
	float shoreFade = smoothstep(0.5, 1.0, wetCount / 25.0);

	// Wide fade over 15% of the grid, so the hand-over to vanilla has no line
	int2 fromEdge = min(logical, int(GridRes) - 1 - logical);
	float edgeFade = smoothstep(0.0, 1.0, float(min(fromEdge.x, fromEdge.y)) / (0.15 * float(GridRes)));
	float coverage = wet ? edgeFade * shoreFade : 0.0;

	float2 here = Velocity[id];
	float uE = LoadClamped(Velocity, logical + int2(1, 0)).x;
	float vN = LoadClamped(Velocity, logical + int2(0, 1)).y;
	float2 flow = wet ? 0.5 * float2(here.x + uE, here.y + vN) : 0.0;

	float height;
	float carried;
#if SWE_ONE_SHORE
	// The solver's water as it is: a wet cell shows its own surface, whatever vanilla has here; thin water is shown thin by
	// its depth (FlowOut.w and the water shader's per-pixel film), never by moving the surface. A dry cell carries its wet
	// neighbours' level flat into the bank, where the ground hides the mesh and the film draws the waterline; only as the
	// water within CARRY_REACH fades out does it ease to deep (the lowest vanilla level nearby or well under the bed), never
	// over the carried level (under an overhang deep stood 30-100 units over it). Where the solver leaves a cell dry under
	// that level (a hollow, the drop past a brink) it is held SKIN_MARGIN under the bed: no water where the solver has none
	bool overWater = false;  // Dry over a bed at or over the level it carries
#	if SWE_NO_LEVEL
	bool noLevel = false;
#	endif
	if (wet) {
		height = eta;
	} else {
		float poolWeight;
		carried = PoolLevel(logical, poolWeight);
#	if SWE_NO_LEVEL
		// No water within CARRY_REACH: no level (a wall's bed is a sentinel; vanilla's level is not the sim's)
		noLevel = poolWeight <= 0.0;
		const float level = carried;
#	else
		const float deep = min(LowestVanillaLevel(CellWorldPos(logical)), cellMap.x - DEEP_MARGIN);
		const float level = poolWeight > 0.0 ? min(lerp(deep, carried, saturate(poolWeight * 2.0)), carried) : deep;
#	endif
		overWater = cellMap.x >= level;
		// (continuous: a bed just under the level takes the mesh as far under it, up to SKIN_MARGIN; banks keep the level)
		height = min(level, cellMap.x - min(SKIN_MARGIN, level - cellMap.x));
#	if SWE_NO_LEVEL
		if (noLevel) {
			overWater = false;
			height = NO_LEVEL_HEIGHT + RefZ;
		}
#	endif
	}
#else
	// The water's surface: a wet cell's own (water climbed onto a rock or bank: the mean of the wet cells round it, so it
	// ramps up the rock instead of jumping cell by cell). A dry cell, or a film, carries the level of the nearest water
	// beside it, rising and falling with it (held to a fixed level at walls it left a band along them), and is held just
	// under the obstacle's skin so it never shows through. Deep under a rock (no water within CARRY_REACH): the lowest
	// vanilla level nearby or well under the rock's top, only to keep the plane hidden in it.
#	if SWE_DISPLAY_BLEND
	// The cell's own level comes in over WET_RAMP of its depth and of vanilla's depth here, as its weight in its
	// neighbours' carried level does (PoolLevel): never switched
	const float own = saturate((depth - WetThreshold) / WET_RAMP) * saturate((cellMap.y - WetThreshold) / WET_RAMP);
	const bool ownLevel = own >= 1.0;
#	else
	const bool ownLevel = cellMap.y > WetThreshold && wet;
#	endif
	if (ownLevel) {
		height = eta;
	} else {
		float poolWeight;
		carried = PoolLevel(logical, poolWeight);
		// Eased into the deep rule as the pool water round fades, never switched
		const float deep = min(LowestVanillaLevel(CellWorldPos(logical)), cellMap.x - DEEP_MARGIN);
		const float held = min(carried, max(cellMap.x - SKIN_MARGIN, carried - 2.0 * SKIN_MARGIN));
		// Never over the pool's own level: under an overhang deep (the rock's top less DEEP_MARGIN) stood 30-100 units over it
		const float under = poolWeight > 0.0 ? min(lerp(deep, held, saturate(poolWeight * 2.0)), held) : deep;
		// Water on a rock or bank: the depth-weighted mean of the pool's wet cells round it, never perched water's level; as
		// thin as a film it is the rock's, so the level beside it shows there instead
		height = lerp(under, nearSum / max(nearCount, 1e-3), saturate(nearCount));
#	if SWE_DISPLAY_BLEND
		height = lerp(height, eta, own);
#	endif
	}
#endif
#if SWE_ONE_SHORE
	if (NoiseHeight > 0.0 && wet) {
#else
	if (NoiseHeight > 0.0 && cellMap.y > WetThreshold && wet) {
#endif
		const float share = lerp(NoiseStill, NoiseLively, smoothstep(NoiseStillRate, NoiseLivelyRate, Liveliness(logical)));
		// Never more than half the water's depth, so it does not bare the bed; eased out toward the level's edge. Its slope
		// too: PBR Water's near shading takes the stored slope only
		const float amplitude = min(NoiseHeight * share, 0.5 * depth) * edgeFade;
		const float3 noise = CarriedNoise(CellWorldPos(logical), flow);
		height += amplitude * noise.x;
		slope += amplitude * noise.yz;
	}
	float slopeLength = length(slope);
	if (slopeLength > MAX_SLOPE)
		slope *= MAX_SLOPE / slopeLength;
#if SWE_ONE_SHORE
	// Past a brink's crest line, where the pool's water has left (the solver's wet front ended at the drop), the falls'
	// sheet is the water: marked PAST_CREST, where the water shader ends every plane. Wet cells there are drawn as the
	// solver has them, the next pool down and the water running over the drop alike
	if (!wet && PastCrest(CellWorldPos(logical), eta))
		coverage = PAST_CREST;
#else
	if (cellMap.y > WetThreshold && PastCrest(CellWorldPos(logical), cellMap.x + cellMap.y)) {
		height = cellMap.x + cellMap.y - CREST_DROP;
		coverage = 0.0;
	}
#endif
	height -= RefZ;
#if SWE_OBSTACLE_FILM
#	if SWE_ONE_SHORE
	if (overWater)
#	else
	if (!wet && cellMap.y <= WetThreshold)
#	endif
		coverage = -1.0;
#endif
#if SWE_NO_LEVEL
	// Over PAST_CREST too, whose cells keep their height in the spline
	if (noLevel)
		coverage = NO_LEVEL;
#endif

	SurfaceOut[id] = float4(slope, height, coverage);
	// Foam blurred with its four neighbours so single cells do not sparkle
	float foam = 0.0;
	if (wet) {
		foam = 0.5 * Foam[id];
		foam += 0.125 * Foam[LogicalToStorage(clamp(logical + int2(1, 0), 0, int(GridRes) - 1))];
		foam += 0.125 * Foam[LogicalToStorage(clamp(logical + int2(-1, 0), 0, int(GridRes) - 1))];
		foam += 0.125 * Foam[LogicalToStorage(clamp(logical + int2(0, 1), 0, int(GridRes) - 1))];
		foam += 0.125 * Foam[LogicalToStorage(clamp(logical + int2(0, -1), 0, int(GridRes) - 1))];
	}
	// With a far level, foam is not edge-faded: the water shader cross-fades it, and fading here too leaves a seam.
	FlowOut[id] = float4(flow, SeedRes != 0 ? foam : foam * edgeFade, wet ? depth : 0.0);
}
