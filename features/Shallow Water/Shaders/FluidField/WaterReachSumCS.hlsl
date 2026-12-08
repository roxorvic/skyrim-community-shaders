// Shallow water reach pass 1 of 3: per station, the sum of h^{5/3} (h the vanilla depth in metres on this level's bed)
// and the cell count, for the section conveyance K_s (WaterReachSolveCS). Also summed per link, for stations this
// level's grid holds only part of. Runs once a frame before the sub-steps.

#include "FluidField/Reach.hlsli"
#include "FluidField/WaterCommon.hlsli"

Texture2D<float2> CellMap : register(t0);  // Bed height, vanilla depth
// (Σ h^{5/3} · SUM_SCALE, count) per station, then per link at MAX_STATIONS + link; WaterReachSolveCS reads and clears them
RWByteAddressBuffer ReachSums : register(u3);

// Fixed point. Depth is capped at MaxDepth (300 units = 4.28 m, h^{5/3} ≤ 11.3), so even a whole 1024² grid in one slot
// sums to 1.05M · 11.3 · 256 = 3.0e9 < 2³²
static const float SUM_SCALE = 256.0;
static const uint SLOTS = 4;  // A near 8x8 group spans 69 units, a station ≥ W ≥ 490: four distinct stations are plenty

groupshared uint SlotStation[SLOTS];
groupshared uint SlotSum[SLOTS];
groupshared uint SlotCount[SLOTS];

void AddGlobal(uint station, uint sum, uint count)
{
	ReachSums.InterlockedAdd(station * 8, sum);
	ReachSums.InterlockedAdd(station * 8 + 4, count);
	const uint link = MAX_STATIONS + Stations[station].ReachIndex;
	ReachSums.InterlockedAdd(link * 8, sum);
	ReachSums.InterlockedAdd(link * 8 + 4, count);
}

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	if (index < SLOTS) {
		SlotStation[index] = 0;
		SlotSum[index] = 0;
		SlotCount[index] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	uint station = 0;
	uint value = 0;
	if (all(id.xy < GridRes)) {
		const int2 logical = int2(id.xy);
		station = LoadStation(CellWorldPos(logical));
		const float depth = clamp(CellMap[LogicalToStorage(logical)].y, 0.0, MaxDepth) * METRES_PER_UNIT;
		value = uint(pow(abs(depth), 5.0 / 3.0) * SUM_SCALE + 0.5);
	}

	if (station > 0 && station < MAX_STATIONS) {
		uint slot = SLOTS;
		[unroll] for (uint s = 0; s < SLOTS; s++)
		{
			if (slot == SLOTS) {
				uint previous;
				InterlockedCompareExchange(SlotStation[s], 0, station, previous);
				if (previous == 0 || previous == station)
					slot = s;
			}
		}
		if (slot < SLOTS) {
			InterlockedAdd(SlotSum[slot], value);
			InterlockedAdd(SlotCount[slot], 1);
		} else
			AddGlobal(station, value, 1);  // A fifth distinct station in this group
	}
	GroupMemoryBarrierWithGroupSync();

	if (index < SLOTS && SlotStation[index] > 0)
		AddGlobal(SlotStation[index], SlotSum[index], SlotCount[index]);
}
