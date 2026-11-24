// Ground fog v3, item 9b: the stir loses its divergence: the pressure's gradient (FogPressureCS) taken off the velocity.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

Texture2D<float2> SwirlIn : register(t1);
Texture2D<float> Pressure : register(t2);
RWTexture2D<float2> SwirlOut : register(u0);

// SWIRL_CELLS² texels, 8 x 8 a group, groups in one row (FogSolver::Swirl)
[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	static const uint GROUPS = SWIRL_CELLS / 8;
	const uint2 texel = uint2(group.x % GROUPS, group.x / GROUPS) * 8 + thread.xy;
	const int2 lo = SwirlMin(GridMin);
	const int2 cell = lo + ((int2(texel) - lo) & (SWIRL_CELLS - 1));
	if (Solid(cell)) {
		SwirlOut[texel] = 0.0;
		return;
	}
	const uint mask = SWIRL_CELLS - 1;
	const float centre = Pressure[texel];
	// A solid neighbour mirrors this cell's pressure, as in the solve
	const float e = Solid(cell + int2(1, 0)) ? centre : Pressure[(texel + uint2(1, 0)) & mask];
	const float w = Solid(cell - int2(1, 0)) ? centre : Pressure[(texel - uint2(1, 0)) & mask];
	const float n = Solid(cell + int2(0, 1)) ? centre : Pressure[(texel + uint2(0, 1)) & mask];
	const float s = Solid(cell - int2(0, 1)) ? centre : Pressure[(texel - uint2(0, 1)) & mask];
	SwirlOut[texel] = SwirlIn[texel] - float2(e - w, n - s) / (2.0 * CellSize);
}
