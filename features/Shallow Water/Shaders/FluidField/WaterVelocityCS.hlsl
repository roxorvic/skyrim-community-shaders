// Fluid Field water, pass 4: accelerate each face by the surface slope. Faces between dry cells, or climbing onto a dry
// cell's higher bed, are closed so banks and rocks reflect waves. Between cells that both have vanilla water, the slope
// is the water's deviation from vanilla's level: vanilla's flat planes step down along a river, and the sim pumped
// water down every step at ~3 m/s. The river's slope is the flowmap's current instead (WaterForcesCS).

#include "FluidField/WaterCommon.hlsli"

Texture2D<float> Depth : register(t0);
Texture2D<float2> VelocityIn : register(t1);
Texture2D<float2> CellMap : register(t2);
RWTexture2D<float2> VelocityOut : register(u0);

/** @brief Bed slope (rise over run) from which a face is a waterfall face. */
static const float FALL_SLOPE = 2.0;
/** @brief The water is a film on the bed from where the bed's step across a face passes this share of its depth (fully one share further). */
static const float FILM_STEP = 0.5;

float2 LoadCellMap(int2 logical)
{
	return CellMap[LogicalToStorage(clamp(logical, 0, int(GridRes) - 1))];
}

/** @brief New velocity on the face between cell a (behind) and cell b (ahead). */
float FaceVelocity(float velocity, float depthA, float2 mapA, float depthB, float2 mapB)
{
	float bedA = mapA.x, bedB = mapB.x;
	bool wetA = depthA > WetThreshold;
	bool wetB = depthB > WetThreshold;
	float etaA = bedA + depthA;
	float etaB = bedB + depthB;

	if (!wetA && !wetB)
		return 0.0;
	if (!wetA && etaB < bedA)
		return 0.0;
	if (!wetB && etaA < bedB)
		return 0.0;

	// A waterfall face (Chentanez & Müller 2010, 2.4.3): the bed drops more than FALL_SLOPE cells' worth across it and the
	// upper bed stands above the water below. Gravity on the whole drop would fling the water; it leaves the upper cell
	// driven by its own depth and the cap slope instead, and never flows back up the face
	const float drop = bedA - bedB;
	if (abs(drop) > FALL_SLOPE * CellSize && (drop > 0.0 ? wetA && bedA > etaB : wetB && bedB > etaA)) {
		const float upperDepth = drop > 0.0 ? depthA : depthB;
		const float outward = Gravity * DeltaTime * (upperDepth / CellSize + FALL_SLOPE);
		velocity = drop > 0.0 ? max(velocity + outward, 0.0) : min(velocity - outward, 0.0);
		return clamp(velocity, -MaxSpeed, MaxSpeed);
	}

	float rise = etaB - etaA;
	if (mapA.y > WetThreshold && mapB.y > WetThreshold)
		rise -= (bedB + mapB.y) - (bedA + mapA.y);
	// Rise over run is the pull on a gentle bed only. A film running down a bed at angle a is pulled g sin a cos a, and
	// rise over run gives g tan a: twice too much at 45 degrees, which flung thin water off a rock's flank. Deep water
	// keeps the full pull (its surface drives it, not the bed under it)
	const float slope = (bedB - bedA) / CellSize;
	const float film = saturate(abs(bedB - bedA) / max(etaA > etaB ? depthA : depthB, 1e-3) - FILM_STEP);
	velocity -= Gravity * DeltaTime * rise / CellSize * lerp(1.0, 1.0 / (1.0 + slope * slope), film);
	return clamp(velocity, -MaxSpeed, MaxSpeed);
}

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	int2 logical = StorageToLogical(id);
	float2 velocity = VelocityIn[id];

	float depth = Depth[id];
	float2 map = CellMap[id];
	float dW = LoadDepth(Depth, logical + int2(-1, 0));
	float dS = LoadDepth(Depth, logical + int2(0, -1));
	float2 mapW = LoadCellMap(logical + int2(-1, 0));
	float2 mapS = LoadCellMap(logical + int2(0, -1));

	VelocityOut[id] = float2(
		FaceVelocity(velocity.x, dW, mapW, depth, map),
		FaceVelocity(velocity.y, dS, mapS, depth, map));
}
