// Ground fog v3, item 9b: one Jacobi iteration of the stir's pressure (Harris, GPU Gems 38): solves lap(p) = div(u), solid
// neighbours mirrored (no flow through them), zero at the window's edge and in cells new to it. Warm-started each step
// from the last one's result.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

Texture2D<float2> Swirl : register(t1);
Texture2D<float> PressureIn : register(t2);
RWTexture2D<float> PressureOut : register(u0);

// SWIRL_CELLS² texels, 8 x 8 a group, groups in one row (FogSolver::Swirl)
[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	static const uint GROUPS = SWIRL_CELLS / 8;
	const uint2 texel = uint2(group.x % GROUPS, group.x / GROUPS) * 8 + thread.xy;
	const int2 lo = SwirlMin(GridMin);
	const int2 cell = lo + ((int2(texel) - lo) & (SWIRL_CELLS - 1));
	const int2 logical = cell - lo;
	if (!InSwirl(cell, PrevGridMin) || any(logical < 1) || any(logical >= SWIRL_CELLS - 1) || Solid(cell)) {
		PressureOut[texel] = 0.0;
		return;
	}
	const uint mask = SWIRL_CELLS - 1;
	const float centre = PressureIn[texel];
	float sum = 0.0, divergence = 0.0;
	[unroll] for (uint d = 0; d < 4; d++)
	{
		const uint2 other = uint2(int2(texel) + DIRECTIONS[d]) & mask;
		const bool solid = Solid(cell + DIRECTIONS[d]);
		sum += solid ? centre : PressureIn[other];
		const float2 u = solid ? 0.0 : Swirl[other];
		divergence += dot(u, float2(DIRECTIONS[d]));
	}
	divergence /= 2.0 * CellSize;
	PressureOut[texel] = (sum - divergence * CellSize * CellSize) * 0.25;
}
