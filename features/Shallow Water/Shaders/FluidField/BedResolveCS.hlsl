#include "FluidField/BedCapture.hlsli"

RWTexture2D<uint> Below : register(u0);
RWTexture2D<uint> Above : register(u1);
RWTexture2D<float4> Obstacles : register(u2);  // The solver's bed lattice (WaterCommon.hlsli ObstacleMap layout)
RWByteAddressBuffer Feedback : register(u3);   // The tile's lattice points with water, and of them those left unknown
#if SWE_BED_TWO_PLANE
RWTexture2D<uint> BelowHi : register(u4);  // BedCaptureDraw's keys round the upper plane and the landscape key
RWTexture2D<uint> AboveHi : register(u5);
RWTexture2D<uint> Land : register(u6);
#endif

// One lattice point: the upper median of its valid samples (holes and single-sample spikes vanish), kind 0 under half valid
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= TilePoints))
		return;
	float heights[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	uint kinds[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	uint count = 0;
	const float step = LatticeSpacing / float(Supersample);
	for (uint sy = 0; sy < Supersample; sy++) {
		for (uint sx = 0; sx < Supersample; sx++) {
			const uint2 p = id * Supersample + uint2(sx, sy);
			float height;
			uint kind;
			const float2 world = TileMin + (float2(p) + 0.5) * step;
#if SWE_BED_TWO_PLANE
			if (!ClassifyTwoPlane(Below[p], Above[p], BelowHi[p], AboveHi[p], Land[p], ClipLevel(world) - ClipMargin, height, kind))
				continue;
#else
			if (!ClassifySample(Below[p], Above[p], ClipLevel(world), world, height, kind))
				continue;
#endif
			// Insertion into the sorted list
			uint at = count++;
			[unroll] for (uint k = 8; k > 0; k--)
			{
				if (k <= at && heights[k - 1] > height) {
					heights[k] = heights[k - 1];
					kinds[k] = kinds[k - 1];
					at = k - 1;
				}
			}
			heights[at] = height;
			kinds[at] = kind;
		}
	}
	const int2 lattice = TileLattice + int2(id);
	const bool known = count * 2 > Supersample * Supersample;
	Obstacles[uint2(lattice & int(ObstacleRes - 1))] = float4(known ? heights[count / 2] : 0.0, float2(lattice), known ? float(kinds[count / 2]) : 0.0);
	const float2 latticeWorld = TileMin + (float2(id) + 0.5) * LatticeSpacing;
	const float clip = ClipLevel(latticeWorld);
	float mapBed;
	// Only real water counts: the water object's box also covers dry land
	if (HasWater(clip) && (!MapBed(latticeWorld, mapBed) || mapBed < clip - ClipMargin)) {
		uint previous;
		Feedback.InterlockedAdd(0, 1, previous);
		if (!known)
			Feedback.InterlockedAdd(4, 1, previous);
	}
}
