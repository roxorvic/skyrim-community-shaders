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

// A film is water too thin to carry its own surface: only the step's high-side water under FILM_DEPTH takes the slope's
// share (fully under half of it); deeper water, such as a pool's edge over a lip, keeps its surface's full pull (0: any
// water shallower than twice the step)
#ifndef SWE_FILM_DEPTH
#	define SWE_FILM_DEPTH 1
#endif
#if SWE_FILM_DEPTH
// World units; film faces' high-side water in game: median 2-4 u, the count per unit falls tenfold by 6-8 u
static const float FILM_DEPTH = 16.0;
#endif

float2 LoadCellMap(int2 logical)
{
	return CellMap[LogicalToStorage(clamp(logical, 0, int(GridRes) - 1))];
}

/** @brief Semi-implicit Manning friction (Casulli 1990) on the face's own speed, u and the mean of the four other-component faces around it, at its upwind depth. */
float Friction(float velocity, float across, float depthA, float depthB)
{
#if SWE_FACE_FRICTION
	const float hFace = velocity > 0.0 ? depthA : velocity < 0.0 ? depthB :
	                                                               0.5 * (depthA + depthB);
	velocity /= 1.0 + ManningRate(sqrt(velocity * velocity + across * across), hFace) * DeltaTime;
#endif
	return velocity;
}

/** @brief New velocity on the face between cell a (behind) and cell b (ahead). */
float FaceVelocity(float velocity, float across, float depthA, float2 mapA, float depthB, float2 mapB)
{
	float bedA = mapA.x, bedB = mapB.x;
	bool wetA = depthA > WetThreshold;
	bool wetB = depthB > WetThreshold;
	float etaA = bedA + depthA;
	float etaB = bedB + depthB;

#if SWE_WALL_FLUX
	if (IsWall(bedA) || IsWall(bedB))
		return 0.0;
#endif

#if SWE_HR_WETTING
	const float bedStep = max(bedA, bedB);
	const float hA = max(0.0, etaA - bedStep), hB = max(0.0, etaB - bedStep);
	if (!(hA > 0.0 || hB > 0.0))
		return 0.0;
#else
	if (!wetA && !wetB)
		return 0.0;
	if (!wetA && etaB < bedA)
		return 0.0;
	if (!wetB && etaA < bedB)
		return 0.0;
#endif

	// A waterfall face (Chentanez & Müller 2010, 2.4.3): the bed drops more than FALL_SLOPE cells' worth across it and the
	// upper bed stands above the water below. Gravity on the whole drop would fling the water; it leaves the upper cell
	// driven by its own depth and the cap slope instead, and never flows back up the face
	const float drop = bedA - bedB;
	if (abs(drop) > FALL_SLOPE * CellSize && (drop > 0.0 ? wetA && bedA > etaB : wetB && bedB > etaA)) {
		const float upperDepth = drop > 0.0 ? depthA : depthB;
		const float outward = Gravity * DeltaTime * (upperDepth / CellSize + FALL_SLOPE);
		velocity = drop > 0.0 ? max(velocity + outward, 0.0) : min(velocity - outward, 0.0);
		return clamp(Friction(velocity, across, depthA, depthB), -MaxSpeed, MaxSpeed);
	}

	float rise = etaB - etaA;
	if (mapA.y > WetThreshold && mapB.y > WetThreshold)
		rise -= (bedB + mapB.y) - (bedA + mapA.y);
#if SWE_HR_WETTING
	if (!wetA || !wetB)
		rise = (bedStep + hB) - (bedStep + hA);
#endif
	// Rise over run is the pull on a gentle bed only. A film running down a bed at angle a is pulled g sin a cos a, and
	// rise over run gives g tan a: twice too much at 45 degrees, which flung thin water off a rock's flank. Deep water
	// keeps the full pull (its surface drives it, not the bed under it)
	const float slope = (bedB - bedA) / CellSize;
	const float filmDepth = etaA > etaB ? depthA : depthB;
	float film = saturate(abs(bedB - bedA) / max(filmDepth, 1e-3) - FILM_STEP);
#if SWE_FILM_DEPTH
	film *= saturate(2.0 - 2.0 * filmDepth / FILM_DEPTH);
#endif
	velocity -= Gravity * DeltaTime * rise / CellSize * lerp(1.0, 1.0 / (1.0 + 1.5 * slope * slope), film);
	return clamp(Friction(velocity, across, depthA, depthB), -MaxSpeed, MaxSpeed);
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

	// Other-component faces around each face: the v of the cells beside the u face, the u of the cells above/below the v face
	const float acrossU = 0.25 * (LoadClamped(VelocityIn, logical).y + LoadClamped(VelocityIn, logical + int2(0, 1)).y + LoadClamped(VelocityIn, logical + int2(-1, 0)).y + LoadClamped(VelocityIn, logical + int2(-1, 1)).y);
	const float acrossV = 0.25 * (LoadClamped(VelocityIn, logical).x + LoadClamped(VelocityIn, logical + int2(1, 0)).x + LoadClamped(VelocityIn, logical + int2(0, -1)).x + LoadClamped(VelocityIn, logical + int2(1, -1)).x);

#if SWE_FLOWABLE
	// A1: no face joins two bodies
	const float level = BedBake[id].w;
	VelocityOut[id] = float2(
		abs(level - BakedLevel(logical + int2(-1, 0))) > FALL_LEVEL_MATCH ? 0.0 : FaceVelocity(velocity.x, acrossU, dW, mapW, depth, map),
		abs(level - BakedLevel(logical + int2(0, -1))) > FALL_LEVEL_MATCH ? 0.0 : FaceVelocity(velocity.y, acrossV, dS, mapS, depth, map));
#else
	VelocityOut[id] = float2(
		FaceVelocity(velocity.x, acrossU, dW, mapW, depth, map),
		FaceVelocity(velocity.y, acrossV, dS, mapS, depth, map));
#endif
}
