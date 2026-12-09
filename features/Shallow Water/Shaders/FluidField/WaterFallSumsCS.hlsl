// Fluid Field water, before Forces each sub-step: per falls entry (one group each), over the grid's cells that its foot
// covers (up to FOOT_COVER) and that are vanilla-wet at its level, the sum of the foot's Gaussian (x) and, for a landing,
// of that weight times its impact noise on vanilla's depth (y). Forces normalises the brink's drain and centres the
// landing's noise with them; the noise moves with SimTime, so this runs every sub-step.

#include "FluidField/WaterFalls.hlsli"

RWStructuredBuffer<float2> FallSums : register(u3);

groupshared float2 Partial[64];

[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
	float2 sum = 0.0;
	const uint i = group.x;
	if (i < FallCurrentCount) {
		const FallCurrent c = FallCurrents[i];
		const bool ahead = c.Kind > 0.0 && dot(c.Direction, c.Direction) > 0.5;
		const float reach = c.Kind > 0.0 ? FALL_FOOT : c.HalfWidth;
		// The foot's box: out to sqrt(FOOT_COVER) radii, from the landing's centre FOOT_AHEAD * FALL_FOOT along
		const float box = sqrt(FOOT_COVER) * max(max(c.HalfWidth, reach), 1.0) + FOOT_AHEAD * FALL_FOOT;
		const int2 lo = int2(floor((c.Position - box) / CellSize - 0.5));
		const uint2 size = uint2(int2(ceil((c.Position + box) / CellSize - 0.5)) - lo + 1);
		for (uint k = index; k < size.x * size.y; k += 64) {
			const float2 p = (float2(lo + int2(k % size.x, k / size.x)) + 0.5) * CellSize;
			const float2 d = p - c.Position;
			const float along = dot(d, c.Direction);
			if (ahead && along < 0.0)
				continue;
			const float2 across = d - along * c.Direction;
			const float out_ = ahead ? along - FOOT_AHEAD * FALL_FOOT : along;
			const float foot = dot(across, across) / max(c.HalfWidth * c.HalfWidth, 1.0) + out_ * out_ / (reach * reach);
			if (foot > FOOT_COVER)
				continue;
#if SWE_RUNTIME_Q
			if (any(p < DataMin) || any(p > DataMax))
				continue;
#endif
			const float2 map = SampleWaterMap(p);
			float bed = map.x;
			float detailBed;
			if (ObstacleRes > 0 && LoadObstacle(p, detailBed))
				bed = detailBed;
			const float depth = HasWater(map.y) ? max(map.y - bed, 0.0) : 0.0;
			if (depth <= WetThreshold || abs(map.y - c.Level) > FALL_LEVEL_MATCH)
				continue;
			const float w = exp(-foot);
			sum += float2(w, c.Kind > 0.0 ? w * ImpactNoise(p, depth) : 0.0);
		}
	}
	Partial[index] = sum;
	[unroll] for (uint s = 32; s > 0; s >>= 1)
	{
		GroupMemoryBarrierWithGroupSync();
		if (index < s)
			Partial[index] += Partial[index + s];
	}
	if (index == 0 && i < FallCurrentCount)
		FallSums[i] = Partial[0];
}
