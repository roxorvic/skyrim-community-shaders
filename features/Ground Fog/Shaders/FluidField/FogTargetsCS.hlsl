// Ground fog v3, item 6a: after the bed pass, each cell's eight flow targets (Target: two levels by four directions, each
// none, 0 or 1, two bits apiece) baked for FogFluxCS and FogDepthCS. A target depends on both cells and on the
// neighbour being in the grid: rebaked where the cell or a neighbour changed (BedChanged), and along the grid's edge.
// 5c4: and in bits 16-23 how sheltered the cell's top level is (Shelter), which reads the beds SHELTER_CELLS round it.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

RWTexture2D<uint> Targets : register(u0);  // Bits level * 8 + direction * 2: the target level + 1; 16-23 Shelter (5c4)

/** 5c4: cold air pools at the feet of walls and in corners. A wall is a cell whose top level is closed or rises faster than
 * a level a cell (rock and ledges too); each within SHELTER_REACH cells counts by its distance, falling to 0 at the reach,
 * and the sum over an inner corner's (SHELTER_CORNER) is 1: a straight wall's foot 0.63, then 0.39, 0.20, 0.08 a cell
 * apart. Ground only: rock, water and closed cells, and every top with nothing higher round it, stay 0. */
static const int SHELTER_CELLS = 5;
static const float SHELTER_REACH = 5.5;
static const float SHELTER_CORNER = 20.83;

uint Shelter(int2 cell)
{
	const float4 bed = Bed[uint3(TexelOf(cell), 0)];
	if (bed.z != KIND_GROUND)
		return 0;
	float sum = 0.0;
	[unroll] for (int y = -SHELTER_CELLS; y <= SHELTER_CELLS; y++)
	{
		[unroll] for (int x = -SHELTER_CELLS; x <= SHELTER_CELLS; x++)
		{
			const float d = length(float2(x, y));
			const int2 other = cell + int2(x, y);
			if (d == 0.0 || d >= SHELTER_REACH || !InGrid(other))
				continue;
			const float4 around = Bed[uint3(TexelOf(other), 0)];
			const float wall = around.z == KIND_CLOSED ? 1.0 : smoothstep(0.5, 1.5, (around.x - bed.x) / (LEVEL_STEP * d));
			sum += wall * (1.0 - d / SHELTER_REACH);
		}
	}
	return uint(round(saturate(sum / SHELTER_CORNER) * 255.0));
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Resolution))
		return;
	const int2 cell = CellOf(id.xy);
	bool changed = BedChanged(cell);
	[unroll] for (uint n = 0; n < 4; n++)
		changed = changed || !InGrid(cell + DIRECTIONS[n]) || BedChanged(cell + DIRECTIONS[n]);
	// 5c4: Shelter's reach; tiles are far wider than it, so its square's corners cover every tile under it
	[unroll] for (uint q = 0; q < 4; q++)
	{
		const int2 corner = cell + int2(q & 1 ? SHELTER_CELLS : -SHELTER_CELLS, q & 2 ? SHELTER_CELLS : -SHELTER_CELLS);
		changed = changed || !InGrid(corner) || BedChanged(corner);
	}
	if (!changed)
		return;
	uint packed = 0;
	[unroll] for (uint level = 0; level < 2; level++)
	{
		[unroll] for (uint d = 0; d < 4; d++)
			packed |= uint(Target(cell, level, DIRECTIONS[d]) + 1) << (level * 8 + d * 2);
	}
	Targets[id.xy] = packed | (Shelter(cell) << 16);
}
