// Fluid Field water, bed bake: each cell's static bed, rebuilt only when the map, the bed lattice or the grid's placement
// changed (ShallowWaterSolver::BedBake), so the sub-steps read one texel instead of the map and the lattice

#include "FluidField/WaterCommon.hlsli"

// A1: ground this far over its body's level holds no water (BodyLevel's own margin)
static const float FLOW_CEILING = 64.0;

// x the cell's bed, y the map's bed, z vanilla's surface, w its body's level where it is flowable (A1), else NO_WATER
RWTexture2D<float4> BedBakeOut : register(u0);

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;
	const float2 worldPos = CellWorldPos(StorageToLogical(id));
	const float2 map = SampleWaterMap(worldPos);
	float bed = map.x;
	float detailBed;
	if (ObstacleRes > 0 && LoadObstacle(worldPos, detailBed))
		bed = detailBed;
	const float level = BodyLevel(worldPos, bed);
	BedBakeOut[id] = float4(bed, map, HasWater(level) && bed < level + FLOW_CEILING ? level : NO_WATER);
}
