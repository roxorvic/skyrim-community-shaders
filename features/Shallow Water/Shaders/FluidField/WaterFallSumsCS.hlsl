// Fluid Field water, before Forces each sub-step (SWE_FALL_EXACT 0): per falls entry (one group each), over the grid's cells that its foot
// covers (up to FOOT_COVER) and that are vanilla-wet at its level, the sum of the foot's Gaussian (x) and, for a landing,
// of that weight times its impact noise on vanilla's depth (y). Forces normalises the brink's drain and centres the
// landing's noise with them; the noise moves with SimTime, so this runs every sub-step.

#include "FluidField/WaterFalls.hlsli"

#if SWE_FALL_EXACT
// A2/A4 (SWE_FALL_EXACT), over the grid: per landing (4 uints per entry), x its weight sum over the flowable cells of its
// body in its footprint (WEIGHT_SCALE), y its body's wet cells (SinkCell) when it may sink (FallLink.Sink), z of those
// the ones in the sponge (the body has an outlet there), w (SWE_LANDING_WET) the weight sum over all of its footprint. Cleared before; Forces reads it in the same sub-step
Texture2D<float> DepthIn : register(t0);
RWStructuredBuffer<uint> FallSums : register(u3);
#	if SWE_RIM_NOTCH
Texture2D<uint> BrinkRim : register(t23);  // WaterBedBakeCS: per brink x counts its rim cells (its notch's width)
#	endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;
	const int2 logical = StorageToLogical(id);
	const float2 p = CellWorldPos(logical);
#	if SWE_RUNTIME_Q
	if (any(p < DataMin) || any(p > DataMax))
		return;
#	endif
	const float4 baked = BedBake[id];
	const float level = baked.w;
	if (!HasWater(level))
		return;
	const bool wet = SinkCell(logical, DepthIn[id]);
	const bool edge = EdgeWeight(logical) > 0.0;
#	if SWE_RIM_NOTCH
	const uint rim = BrinkRim[id];
	if (rim > 0 && rim <= FallCurrentCount)
		InterlockedAdd(FallSums[4 * (rim - 1)], 1);
#	endif
#	if SWE_LEVEL_WATCH
	// A rim cell's depth is over the notch, not its bed: left out
#		define FallWatch FallPad.y
	const bool watch = FallWatch > 0.5 && VanillaWet(baked) && DepthIn[id] > WetThreshold
#		if SWE_RIM_NOTCH
	                   && rim == 0
#		endif
		;
	const int bin = clamp(int(floor((baked.x + DepthIn[id] - level) / LEVEL_BIN)) + LEVEL_ZERO, 0, LEVEL_BINS - 1);
#	endif
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
		const FallLink link = FallLinks[i];
#	if SWE_LEVEL_WATCH
		if (watch && link.Feeds != FALL_NOT_OWNED && abs(level - c.Level) <= FALL_LEVEL_MATCH
#		if SWE_FALL_BANK
		    && FallCovers(link, p)
#		endif
		)
			InterlockedAdd(FallSums[LEVEL_HIST + LEVEL_BINS * i + bin], 1);
#	endif
		if (c.Kind <= 0.0 || link.Feeds == FALL_NOT_OWNED || abs(level - c.Level) > FALL_LEVEL_MATCH)
			continue;
#	if SWE_FALL_BANK
		if (!FallCovers(link, p))
			continue;
#	endif
		const uint w = LandingWeight(c, link.Feeds, p);
#	if SWE_LANDING_WET
		if (w > 0) {
			InterlockedAdd(FallSums[4 * i + 3], w);
			if (VanillaWet(baked))
				InterlockedAdd(FallSums[4 * i], w);
		}
#	else
		if (w > 0)
			InterlockedAdd(FallSums[4 * i], w);
#	endif
		if (link.Sink != 0 && wet) {
			InterlockedAdd(FallSums[4 * i + 1], 1);
			if (edge)
				InterlockedAdd(FallSums[4 * i + 2], 1);
		}
	}
}
#else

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
#	if SWE_RUNTIME_Q
			if (any(p < DataMin) || any(p > DataMax))
				continue;
#	endif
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
#endif
