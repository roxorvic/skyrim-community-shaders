// Fluid Field water, pass 3: conservative depth update from the face fluxes, upwind depth capped at MaxDepth, each cell's outflow limited to its content.

#include "FluidField/WaterCommon.hlsli"

Texture2D<float> DepthIn : register(t0);
Texture2D<float2> Velocity : register(t1);
RWTexture2D<float> DepthOut : register(u0);

#ifndef SWE_OUTFLOW_LIMIT
#	define SWE_OUTFLOW_LIMIT 1  // 0: unlimited upwind fluxes (A/B)
#endif

float FluxDepth(float d)
{
	return min(d, MaxDepth);
}

/** @brief Share of a cell's outgoing fluxes it can pay this step without going negative (1 when it can pay all). */
float OutflowScale(int2 c)
{
	const float d = LoadDepth(DepthIn, c);
	const float2 here = LoadClamped(Velocity, c);
	const float uE = LoadClamped(Velocity, c + int2(1, 0)).x, vN = LoadClamped(Velocity, c + int2(0, 1)).y;
	const float out_ = (max(-here.x, 0.0) + max(uE, 0.0) + max(-here.y, 0.0) + max(vN, 0.0)) * FluxDepth(d);
	return out_ > 0.0 ? min(1.0, d * CellSize / (out_ * DeltaTime)) : 1.0;
}

/** @brief Flux through a face, scaled by its upwind cell's outflow share (identical from both sides: conservative). */
float Flux(float v, int2 behind, int2 ahead)
{
	const int2 up = v > 0.0 ? behind : ahead;
	const float f = v * FluxDepth(LoadDepth(DepthIn, up));
#if SWE_OUTFLOW_LIMIT
	return f * OutflowScale(up);
#else
	return f;
#endif
}

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	int2 logical = StorageToLogical(id);
	float depth = DepthIn[id];

	float uW = Velocity[id].x;
	float uE = LoadClamped(Velocity, logical + int2(1, 0)).x;
	float vS = Velocity[id].y;
	float vN = LoadClamped(Velocity, logical + int2(0, 1)).y;

	float fluxW = Flux(uW, logical + int2(-1, 0), logical);
	float fluxE = Flux(uE, logical, logical + int2(1, 0));
	float fluxS = Flux(vS, logical + int2(0, -1), logical);
	float fluxN = Flux(vN, logical, logical + int2(0, 1));

	depth -= DeltaTime / CellSize * (fluxE - fluxW + fluxN - fluxS);
	DepthOut[id] = max(depth, 0.0);
}
