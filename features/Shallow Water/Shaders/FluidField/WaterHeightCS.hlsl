// Fluid Field water, pass 3: conservative depth update from the face fluxes, upwind depth capped at MaxDepth, each cell's outflow limited to its content.

#include "FluidField/WaterCommon.hlsli"

Texture2D<float> DepthIn : register(t0);
Texture2D<float2> Velocity : register(t1);
RWTexture2D<float> DepthOut : register(u0);

// B7.1: the fluxes use the velocity from before the advection, as the advection's own predictor does. Otherwise the depth
// it produces is not the one the advection assumed, and momentum is not conserved (an O(dt) drift in a hydraulic jump)
#if SWE_MOMENTUM_FLUX
Texture2D<float2> VelocityPre : register(t2);
#	define FLUX_VELOCITY VelocityPre
#else
#	define FLUX_VELOCITY Velocity
#endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	int2 logical = StorageToLogical(id);
	float depth = DepthIn[id];

	float uW = FLUX_VELOCITY[id].x;
	float uE = LoadClamped(FLUX_VELOCITY, logical + int2(1, 0)).x;
	float vS = FLUX_VELOCITY[id].y;
	float vN = LoadClamped(FLUX_VELOCITY, logical + int2(0, 1)).y;

	float fluxW = MassFlux(DepthIn, FLUX_VELOCITY, uW, logical + int2(-1, 0), logical);
	float fluxE = MassFlux(DepthIn, FLUX_VELOCITY, uE, logical, logical + int2(1, 0));
	float fluxS = MassFlux(DepthIn, FLUX_VELOCITY, vS, logical + int2(0, -1), logical);
	float fluxN = MassFlux(DepthIn, FLUX_VELOCITY, vN, logical, logical + int2(0, 1));

	depth -= DeltaTime / CellSize * (fluxE - fluxW + fluxN - fluxS);
	DepthOut[id] = max(depth, 0.0);
}
