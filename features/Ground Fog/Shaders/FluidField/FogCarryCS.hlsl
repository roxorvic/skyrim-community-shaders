// Ground fog v3, item 9a: how far the stir (FogSwirlCS) has carried the fog at each point, CARRY_TEXELS a side over the
// stir's window (2 a cell), toroidal. The draw samples its clump noise at position + offset, so the clumps wind into curls
// and streaks. Advected as the map back to where the fog came from (offset + position) with MacCormack (Selle et al.
// 2008): forward and back traces, half the error added back, clamped to the backtraced cell's corners. It eases back to
// zero, so stirred clumps settle again.

#include "FluidField/FogCommon.hlsli"

Texture2D<float2> Swirl : register(t0);
Texture2D<float2> CarryIn : register(t1);
SamplerState WrapSampler : register(s1);
RWTexture2D<float2> CarryOut : register(u0);

/** Per second: how fast carried clumps ease back. Longest offset, world units (past it clumps would stretch to threads). */
static const float SETTLE = 0.35;
static const float MAX_OFFSET = 160.0;

float2 Velocity(float2 xy)
{
	return Swirl.SampleLevel(WrapSampler, xy / (CellSize * SWIRL_CELLS), 0);
}

// CARRY_TEXELS² texels, 8 x 8 a group, groups in one row (FogSolver::Carry)
[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	static const uint GROUPS = CARRY_TEXELS / 8;
	const uint2 texel = uint2(group.x % GROUPS, group.x / GROUPS) * 8 + thread.xy;
	const float size = 0.5 * CellSize;
	const int2 lo = SwirlMin(GridMin) * 2;
	const int2 world = lo + ((int2(texel) - lo) & (CARRY_TEXELS - 1));
	if (!InSwirl(world >> 1, PrevGridMin)) {
		CarryOut[texel] = 0.0;
		return;
	}
	const float2 x = (float2(world) + 0.5) * size;
	const float2 v = Velocity(x);
	const uint mask = CARRY_TEXELS - 1;

	// Forward: the map at the backtraced point, bilinear from its cell's corners (their own maps: offset + position)
	const float2 back = x - v * DeltaTime;
	const float2 c = back / size - 0.5;
	const int2 base = int2(floor(c));
	const float2 f = c - float2(base);
	float2 corners[4];
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 corner = base + int2(k & 1, k >> 1);
		corners[k] = CarryIn[uint2(corner) & mask] + (float2(corner) + 0.5) * size;
	}
	const float2 forward = lerp(lerp(corners[0], corners[1], f.x), lerp(corners[2], corners[3], f.x), f.y);
	// Back: the forward map traced back to here; half its error from today's map corrects the forward one
	const float2 ahead = x + v * DeltaTime;
	const float2 returned = CarryIn.SampleLevel(WrapSampler, (ahead - Velocity(ahead) * DeltaTime) / (CellSize * SWIRL_CELLS), 0) + (ahead - Velocity(ahead) * DeltaTime);
	const float2 here = CarryIn[texel] + x;
	float2 corrected = forward + 0.5 * (here - returned);
	// Limiter: never past what the backtraced cell holds (new extrema make it unstable)
	corrected = clamp(corrected, min(min(corners[0], corners[1]), min(corners[2], corners[3])), max(max(corners[0], corners[1]), max(corners[2], corners[3])));

	float2 offset = (corrected - x) * exp(-SETTLE * DeltaTime);
	const float length2 = dot(offset, offset);
	if (length2 > MAX_OFFSET * MAX_OFFSET)
		offset *= MAX_OFFSET * rsqrt(length2);
	CarryOut[texel] = offset;
}
