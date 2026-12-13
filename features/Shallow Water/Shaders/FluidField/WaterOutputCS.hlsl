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

// A6: a dry cell carries only its own water body's level (A1's bed bake), so a bank between two bodies takes no panel at
// their mean level; dry neighbours are skipped before their other loads (0: every vanilla-wet neighbour counts)
#ifndef SWE_BODY_CARRY
#	define SWE_BODY_CARRY 1
#endif
#if !SWE_FLOWABLE
#	undef SWE_BODY_CARRY
#	define SWE_BODY_CARRY 0
#endif

bool PastCrest(float2 a_worldPos, float a_level)
{
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
#if SWE_BODY_CARRY
		// Foot beyond the crest's whole reach: the test below cannot pass
		const float2 toFoot = a_worldPos - c.Position;
		if (dot(toFoot, toFoot) > (CREST_REACH + c.HalfWidth) * (CREST_REACH + c.HalfWidth))
			continue;
#endif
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
static const float MAX_SLOPE = 0.45;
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
#if SWE_BODY_CARRY
	// A cell outside every body takes the nearest wet cell's body; with no wet body cell within reach it carries nothing
	int reach = CARRY_REACH;
	float body = BakedLevel(logical);
	if (!HasWater(body)) {
		int nearest = 0x7fffffff;
		[loop] for (int by = -CARRY_REACH; by <= CARRY_REACH; by++)
		{
			[loop] for (int bx = -CARRY_REACH; bx <= CARRY_REACH; bx++)
			{
				const int2 n = logical + int2(bx, by);
				const int r2 = bx * bx + by * by;
				if (r2 < nearest && IsWet(n) && HasWater(BakedLevel(n))) {
					nearest = r2;
					body = BakedLevel(n);
				}
			}
		}
		if (!HasWater(body))
			reach = -1;  // no taps (an early return here warns X4000)
	}
	[loop] for (int y = -reach; y <= reach; y++)
	{
		[loop] for (int x = -reach; x <= reach; x++)
#else
	[loop] for (int y = -CARRY_REACH; y <= CARRY_REACH; y++)
	{
		[loop] for (int x = -CARRY_REACH; x <= CARRY_REACH; x++)
#endif
		{
			const uint2 storage = LogicalToStorage(clamp(logical + int2(x, y), 0, int(GridRes) - 1));
			const float nDepth = Depth[storage];
#if SWE_BODY_CARRY
			// A dry neighbour weighs nothing anyway
			if (nDepth <= WetThreshold || abs(BedBake[storage].w - body) > FALL_LEVEL_MATCH)
				continue;
#endif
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

#if SWE_CHURN
// Falls churn (CHURN-DESIGN.md): world units, seconds. The footprint's centre is the pour foot's, CHURN_AHEAD past the sheet
static const float CHURN_AHEAD = 24.0;
static const float CHURN_CORE = 70.0;    // boil radius
static const float CHURN_REACH = 150.0;  // rings fall to 1/e over this
static const float CHURN_END = 2.5;      // footprint ends at core + CHURN_END reach
static const float CHURN_ELONG = 1.5;    // longer downstream...
static const float CHURN_BACK = 2.5;     // ...shorter toward the cliff
// A landing farther than this (plus its half width) cannot reach the cell
static const float CHURN_BOUND = CHURN_AHEAD + CHURN_ELONG * (CHURN_CORE + CHURN_END * CHURN_REACH);
static const float CHURN_BIG_TILE = 900.0;
static const float CHURN_BIG_HEIGHT = 4.0;  // the only part in the mesh height
static const float CHURN_SMALL_TILE = 330.0;
static const float CHURN_SMALL_HEIGHT = 1.8;
// Each pair's two reads slide apart (a pure shift: no stretch, no reset, no pulse); lumps last ~1 s and ~0.3 s
static const float2 CHURN_SLIDE_BIG = float2(45.0, 25.0);
static const float2 CHURN_SLIDE_SMALL = float2(-60.0, 80.0);
static const float CHURN_SURGE = 0.5;  // the big lumps swing the small ones and the ring foam
static const float CHURN_RING_TILE = 480.0;
static const float CHURN_RING_ALONG = 0.35;  // fronts ~3 times longer than their spacing
static const float CHURN_RING_SPEED = 75.0;  // a 0.7 m gravity wave
static const float CHURN_RING_HEIGHT = 1.5;
static const float CHURN_RING_WARP = 40.0;
static const float CHURN_WARP_TILE = 700.0;
static const float CHURN_FOAM_CORE = 0.52;  // on the sim foam's scale
static const float CHURN_FOAM_RING = 0.34;
static const float2 CHURN_FOAM_LUMP = float2(0.55, 1.45);  // the sim's own foam, trough to lump

/** @brief Two reads of a tile sliding apart, averaged: value and gradient in world axes. */
float3 ChurnSlide(Texture2D<float> a_tex, float2 a_p, float a_tile, float2 a_slide, float2x2 a_turn)
{
	const float3 a = LoadNoise(a_tex, a_p - a_slide * SimTime, a_tile);
	const float3 b = LoadNoise(a_tex, mul(a_turn, a_p) + a_slide.yx * SimTime + 311.0, a_tile);
	return 0.5 * float3(a.x + b.x, a.yz + mul(b.yz, a_turn));
}

/**
 * @brief The landings' churn at a wet near cell: height and slope added in place; a_core (boil weight), a_lump (0..1) and
 * a_churnFoam for the foam. Strength is each landing's drive (FallCurrent.Strength); a_cover fades it with the cell's coverage.
 */
void Churn(float2 p, float eta, float depth, float2 flow, float a_cover, inout float height, inout float2 slope, out float a_core, out float a_lump,
	out float a_churnFoam)
{
	float core = 0.0, ringFoam = 0.0;
	float2 ringSlope = 0.0;
	a_core = 0.0;
	a_lump = 0.5;
	a_churnFoam = 0.0;
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
		const float2 toFoot = p - c.Position;
		const float bound = CHURN_BOUND + c.HalfWidth;
		if (c.Kind <= 0.0 || c.Strength <= 0.0 || dot(toFoot, toFoot) > bound * bound || abs(eta - c.Level) > FALL_LEVEL_MATCH)
			continue;
		const bool lined = dot(c.Direction, c.Direction) > 0.5;
		const float2 dir = lined ? c.Direction : float2(1.0, 0.0), side = float2(-dir.y, dir.x);
		const float2 rel = toFoot - dir * (lined ? CHURN_AHEAD : 0.0);
		const float s = dot(rel, side), along = dot(rel, dir);
		const float a = lined ? along * (along > 0.0 ? 1.0 / CHURN_ELONG : CHURN_BACK) : along;
		const float e = lined ? sign(s) * max(abs(s) - c.HalfWidth, 0.0) : s;
		const float d = length(float2(e, a));
		const float drive = c.Strength;
		const float coreR = CHURN_CORE + (lined ? 0.0 : c.HalfWidth);
		const float reach = CHURN_REACH * lerp(0.6, 1.0, saturate(drive));
		const float end = coreR + CHURN_END * reach;
		if (d >= end)
			continue;
		const float fade = 1.0 - smoothstep(0.7 * end, end, d);
		core += drive * exp(-d * d / (coreR * coreR)) * fade;
		// Rings scroll outward along d only; a fixed warp bends the fronts (and breaks a disc's mirror image). Damped where
		// the current runs against them
		const float2 outward = (side * e + dir * a) / max(d, 1e-3);
		const float w = drive * smoothstep(0.4 * coreR, coreR, d) * exp(-(d - coreR) / reach) * fade * saturate(1.0 + dot(flow, outward) / CHURN_RING_SPEED);
		const float warp = CHURN_RING_WARP * LoadNoise(NoiseBig, p, CHURN_WARP_TILE).x;
		const float3 r = LoadNoise(NoiseSmall, float2(d + warp - CHURN_RING_SPEED * SimTime, s * CHURN_RING_ALONG) + 173.0 * float(i), CHURN_RING_TILE);
		ringSlope += w * CHURN_RING_HEIGHT * (r.y * outward + r.z * CHURN_RING_ALONG * side);
		ringFoam += w * smoothstep(0.1, 0.6, r.x);
	}
	if (core <= 0.0 && ringFoam <= 0.0 && dot(ringSlope, ringSlope) <= 0.0)
		return;
	core *= a_cover;
	static const float2x2 TURN = float2x2(0.8, -0.6, 0.6, 0.8);  // 37 degrees
	const float3 big = ChurnSlide(NoiseBig, p, CHURN_BIG_TILE, CHURN_SLIDE_BIG, TURN);
	const float3 small = ChurnSlide(NoiseSmall, p, CHURN_SMALL_TILE, CHURN_SLIDE_SMALL, TURN);
	const float surge = 1.0 + CHURN_SURGE * big.x;
	const float room = min(1.0, 0.5 * depth / CHURN_BIG_HEIGHT);  // never bares the bed
	height += core * room * CHURN_BIG_HEIGHT * big.x;
	slope += core * (room * CHURN_BIG_HEIGHT * big.yz + surge * CHURN_SMALL_HEIGHT * small.yz) + a_cover * ringSlope;
	a_core = core;
	a_lump = saturate(0.5 + 0.8 * (0.6 * big.x + 0.4 * small.x));
	a_churnFoam = CHURN_FOAM_CORE * core * lerp(0.6, 1.0, a_lump) + CHURN_FOAM_RING * a_cover * ringFoam * surge;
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

	// 5-tap cross-filtered slope over wet neighbours for crisp wake crests without one-cell spikes
	float2 slope = 0.0;
	float slopeWeight = 0.0;
	if (wet) {
		slope = SlopeAt(logical) * 4.0;
		slopeWeight = 4.0;
	}
	const int2 slopeOffsets[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
	[unroll] for (int si = 0; si < 4; si++)
	{
		int2 n = logical + slopeOffsets[si];
		if (IsWet(n)) {
			slope += SlopeAt(n);
			slopeWeight += 1.0;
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
#if SWE_CHURN
	// Near level only (the one a far level seeds): the far level's outputs feed the near level's sponge and foam
	float churnCore = 0.0, churnLump = 0.5, churnFoam = 0.0;
	if (wet && SeedRes != 0)
		Churn(CellWorldPos(logical), eta, depth, flow, coverage, height, slope, churnCore, churnLump, churnFoam);
#endif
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
#if SWE_NOT_SIMS
	// No body in the map here (sea, a too-steep plane), or outside the data box (the map wraps there): not the sim's water
	const float2 worldPos = CellWorldPos(logical);
#	if SWE_SEA_STRIP
	// Ground under the nearby vanilla level and no body of the map here: the sea beside a river's mouth, the ocean's to draw
	// (a bank or rock stands over it and keeps NO_LEVEL: the plane ends there)
	if (noLevel) {
		const float nearby = NearbyVanillaLevel(worldPos);
		if (any(worldPos < DataMin) || any(worldPos > DataMax) || !HasWater(nearby) || (cellMap.y <= WetThreshold && cellMap.x < nearby - SEA_STRIP_DEPTH))
			coverage = NOT_SIMS;
	}
#	else
	if (noLevel && (any(worldPos < DataMin) || any(worldPos > DataMax) || !HasWater(NearbyVanillaLevel(worldPos))))
		coverage = NOT_SIMS;
#	endif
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
#if SWE_CHURN
	// The sim's own landing foam is a smooth Gaussian near full: the lumps modulate it, or a plain max leaves a flat disc
	foam = max(foam * lerp(1.0, lerp(CHURN_FOAM_LUMP.x, CHURN_FOAM_LUMP.y, churnLump), saturate(churnCore)), churnFoam);
#endif
	// With a far level, foam is not edge-faded: the water shader cross-fades it, and fading here too leaves a seam.
	FlowOut[id] = float4(flow, SeedRes != 0 ? foam : foam * edgeFade, wet ? depth : 0.0);
}
