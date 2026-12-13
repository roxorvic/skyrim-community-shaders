// Fluid Field water, bed bake: each cell's static bed, rebuilt only when the map, the bed lattice or the grid's placement
// changed (ShallowWaterSolver::BedBake), so the sub-steps read one texel instead of the map and the lattice

#include "FluidField/WaterCommon.hlsli"

// A1: ground this far over its body's level holds no water (BodyLevel's own margin)
static const float FLOW_CEILING = 64.0;

// x the cell's bed, y the map's bed, z vanilla's surface, w its body's level where it is flowable (A1), else NO_WATER
RWTexture2D<float4> BedBakeOut : register(u0);

float4 Bake(float2 a_worldPos)
{
	const float2 map = SampleWaterMap(a_worldPos);
	float bed = map.x;
	float detailBed;
	if (ObstacleRes > 0 && LoadObstacle(a_worldPos, detailBed))
		bed = detailBed;
	const float level = BodyLevel(a_worldPos, bed);
	return float4(bed, map, HasWater(level) && bed < level + FLOW_CEILING ? level : NO_WATER);
}

#if SWE_BRINK_RIM
// The cell's rim brink, its FallCurrents slot + 1 (0: none), read by Forces
RWTexture2D<uint> BrinkRimOut : register(u1);
// How far past its crest line a brink cuts its body: the plane's overhang (30-67 u in game) with margin. Mirrored by
// FluidFieldShallowWater::BuildFallLinks
static const float CUT_REACH = 256.0;
// How far across its sheet, in half-widths, the cut follows the lip (in game the lip runs 2-3 sheets wide). Mirrored there too
static const float LIP_REACH = 4.0;

/**
 * @brief A cell of the brink's body past its crest line: within its half-width, or further out along the lip, where the
 * body runs unbroken along the cell's row from the sheet's edge. The falls' face, never its pool.
 */
bool Cut(FallCurrent c, float2 a_worldPos, float a_level)
{
	const float2 d = a_worldPos - c.Position;
	const float2 side = float2(-c.Direction.y, c.Direction.x);
	const float along = dot(d, c.Direction);
	const float across = dot(d, side);
	if (!(c.Kind <= 0.0 && c.HalfWidth > 0.0 && HasWater(a_level) && abs(a_level - c.Level) <= FALL_LEVEL_MATCH && along > 0.0 && along <= CUT_REACH &&
			abs(across) <= LIP_REACH * c.HalfWidth))
		return false;
	for (float t = c.HalfWidth; t < abs(across); t += CellSize) {
		const float level = Bake(c.Position + along * c.Direction + sign(across) * t * side).w;
		if (!HasWater(level) || abs(level - c.Level) > FALL_LEVEL_MATCH)
			return false;
	}
	return true;
}

#	if SWE_BRINK_RIM == 2
/**
 * @brief A body cell (not cut) that is the last of the brink's body in its column along the falls' direction, within
 * CUT_REACH either side of the crest line: every cell ahead of it, to CUT_REACH past the crest, is cut or not its body.
 * Within the half-width always (a plane that ends before the crest still drains); further out along the lip only where
 * the column holds a cut cell.
 */
bool Rim(FallCurrent c, float2 a_worldPos)
{
	const float2 d = a_worldPos - c.Position;
	const float along = dot(d, c.Direction);
	const float across = dot(d, float2(-c.Direction.y, c.Direction.x));
	if (!(c.Kind <= 0.0 && c.HalfWidth > 0.0 && abs(along) <= CUT_REACH && abs(across) <= LIP_REACH * c.HalfWidth))
		return false;
	bool cut = false;
	for (float t = CellSize; along + t <= CUT_REACH; t += CellSize) {
		const float2 q = a_worldPos + t * c.Direction;
		const float level = Bake(q).w;
		const bool cutHere = Cut(c, q, level);
		if (!cutHere && HasWater(level) && abs(level - c.Level) <= FALL_LEVEL_MATCH)
			return false;
		cut = cut || cutHere;
	}
	for (float back = CellSize; !cut && abs(across) > c.HalfWidth && along - back >= -CUT_REACH; back += CellSize) {
		const float2 q = a_worldPos - back * c.Direction;
		cut = Cut(c, q, Bake(q).w);
	}
	return cut || abs(across) <= c.HalfWidth;
}

#		if SWE_RIM_NOTCH
/** @brief A body cell behind the brink's rim in its column: its run of body cells ahead ends at a rim cell (its notch). */
bool Band(FallCurrent c, float2 a_worldPos)
{
	const float2 d = a_worldPos - c.Position;
	const float along = dot(d, c.Direction);
	if (!(c.Kind <= 0.0 && c.HalfWidth > 0.0 && along >= -CUT_REACH && abs(dot(d, float2(-c.Direction.y, c.Direction.x))) <= LIP_REACH * c.HalfWidth))
		return false;
	float reached = 0.0;
	for (float t = CellSize; along + t <= CUT_REACH; t += CellSize) {
		const float2 q = a_worldPos + t * c.Direction;
		const float level = Bake(q).w;
		if (Cut(c, q, level) || !HasWater(level) || abs(level - c.Level) > FALL_LEVEL_MATCH)
			break;
		reached = t;
	}
	return reached > 0.0 && Rim(c, a_worldPos + reached * c.Direction);
}
#		endif
#	endif
#endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;
	const float2 worldPos = CellWorldPos(StorageToLogical(id));
	float4 baked = Bake(worldPos);
#if SWE_BRINK_RIM
	bool cut = false;
	for (uint i = 0; i < FallCurrentCount && !cut; i++)
		cut = Cut(FallCurrents[i], worldPos, baked.w);
	// A body cell beside a brink's cut is its rim; beside two brinks' cuts, the nearer crest's
	uint rim = 0;
	if (cut) {
		baked.w = NO_WATER;
	} else if (HasWater(baked.w)) {
#	if SWE_BRINK_RIM == 2
		float nearestRim = 1e30, nearestBand = 1e30;
		uint bestRim = 0, bestBand = 0;
		for (uint i = 0; i < FallCurrentCount; i++) {
			const FallCurrent c = FallCurrents[i];
			const float2 d = worldPos - c.Position;
			const float d2 = dot(d, d);
			if (abs(baked.w - c.Level) <= FALL_LEVEL_MATCH) {
				if (d2 < nearestRim && Rim(c, worldPos)) {
					nearestRim = d2;
					bestRim = i + 1;
				}
#		if SWE_RIM_NOTCH
				else if (d2 < nearestBand && Band(c, worldPos)) {
					nearestBand = d2;
					bestBand = RIM_BAND | (i + 1);
				}
#		endif
			}
		}
		rim = bestRim != 0 ? bestRim : bestBand;
#	else
		const int2 logical = StorageToLogical(id);
		const int2 steps[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
		float2 positions[4];
		float levels[4];
		[unroll] for (int k = 0; k < 4; k++)
		{
			positions[k] = CellWorldPos(logical + steps[k]);
			levels[k] = Bake(positions[k]).w;
		}
		float nearest = 1e30;
		for (uint i = 0; i < FallCurrentCount; i++) {
			const FallCurrent c = FallCurrents[i];
			const float2 d = worldPos - c.Position;
			if (abs(baked.w - c.Level) > FALL_LEVEL_MATCH || dot(d, d) >= nearest)
				continue;
			bool beside = false;
			[unroll] for (int k = 0; k < 4; k++) beside = beside || Cut(c, positions[k], levels[k]);
			if (beside) {
				nearest = dot(d, d);
				rim = i + 1;
			}
		}
#	endif
	}
	BrinkRimOut[id] = rim;
#endif
	BedBakeOut[id] = baked;
}
