// Ground fog v3, item 6a: after the bed pass, each cell's eight flow targets (Target: two levels by four directions, each
// none, 0 or 1, two bits apiece) baked for FogFluxCS and FogDepthCS. A target depends on both cells and on the
// neighbour being in the grid: rebaked where the cell or a neighbour changed (BedChanged), and along the grid's edge.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

RWTexture2D<uint> Targets : register(u0);  // Bits level * 8 + direction * 2: the target level + 1

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Resolution))
		return;
	const int2 cell = CellOf(id.xy);
	bool changed = BedChanged(cell);
	[unroll] for (uint n = 0; n < 4; n++)
		changed = changed || !InGrid(cell + DIRECTIONS[n]) || BedChanged(cell + DIRECTIONS[n]);
	if (!changed)
		return;
	uint packed = 0;
	[unroll] for (uint level = 0; level < 2; level++)
	{
		[unroll] for (uint d = 0; d < 4; d++)
			packed |= uint(Target(cell, level, DIRECTIONS[d]) + 1) << (level * 8 + d * 2);
	}
	Targets[id.xy] = packed;
}
