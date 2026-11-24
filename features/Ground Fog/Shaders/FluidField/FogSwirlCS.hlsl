// Ground fog v3, item 9b: the stir's velocity, SWIRL_CELLS a side round the grid's middle (level 0). Self-advected
// (semi-Lagrangian, Stam 1999), set toward the movers' pushes (FogSplatCS's force, read before FogInputsCS clears it),
// vorticity confinement (Fedkiw et al. 2001) and damping. FogPressureCS and FogProjectCS then take out its divergence, so
// a push swirls instead of piling up. It only carries the clumps (FogCarryCS); the fog's depth moves in its own sim.

#define FOG_BEDS t0
#include "FluidField/FogCommon.hlsli"

Texture2D<float2> SwirlIn : register(t1);
Texture2DArray<int> Force : register(t2);
SamplerState WrapSampler : register(s1);
RWTexture2D<float2> SwirlOut : register(u0);

/** Per second: how fast the stir takes a mover's push, and how fast it dies away. */
static const float INJECT = 8.0;
static const float DAMPING = 0.6;
static const float CONFINEMENT = 2.0;
/** Cells at the window's edge held still, so its wrap never pulls in the far side. */
static const int EDGE = 2;

float SwirlCurl(uint2 texel)
{
	const uint mask = SWIRL_CELLS - 1;
	const float2 e = SwirlIn[(texel + uint2(1, 0)) & mask], w = SwirlIn[(texel - uint2(1, 0)) & mask];
	const float2 n = SwirlIn[(texel + uint2(0, 1)) & mask], s = SwirlIn[(texel - uint2(0, 1)) & mask];
	return ((e.y - w.y) - (n.x - s.x)) / (2.0 * CellSize);
}

// SWIRL_CELLS² texels, 8 x 8 a group, groups in one row (FogSolver::Swirl)
[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	static const uint GROUPS = SWIRL_CELLS / 8;
	const uint2 texel = uint2(group.x % GROUPS, group.x / GROUPS) * 8 + thread.xy;
	const int2 lo = SwirlMin(GridMin);
	const int2 cell = lo + ((int2(texel) - lo) & (SWIRL_CELLS - 1));
	const int2 logical = cell - lo;
	if (!InSwirl(cell, PrevGridMin) || any(logical < EDGE) || any(logical >= SWIRL_CELLS - EDGE) || Solid(cell)) {
		SwirlOut[texel] = 0.0;
		return;
	}
	const float2 here = SwirlIn[texel];
	const float2 back = (float2(cell) + 0.5) * CellSize - here * DeltaTime;
	float2 velocity = SwirlIn.SampleLevel(WrapSampler, back / (CellSize * SWIRL_CELLS), 0);

	const uint2 s = TexelOf(cell);
	float2 push = 0.0;
	[unroll] for (uint level = 0; level < 2; level++)
		push += float2(Force[uint3(s, level * 3)], Force[uint3(s, level * 3 + 1)]) / FORCE_SCALE;
	if (dot(push, push) > 1e-6)
		velocity = lerp(velocity, push, saturate(INJECT * DeltaTime));

	const uint mask = SWIRL_CELLS - 1;
	const float curl = SwirlCurl(texel);
	const float2 gradient = float2(abs(SwirlCurl((texel + uint2(1, 0)) & mask)) - abs(SwirlCurl((texel - uint2(1, 0)) & mask)), abs(SwirlCurl((texel + uint2(0, 1)) & mask)) - abs(SwirlCurl((texel - uint2(0, 1)) & mask)));
	const float length2 = dot(gradient, gradient);
	if (length2 > 1e-12)
		velocity += CONFINEMENT * CellSize * curl * float2(gradient.y, -gradient.x) * rsqrt(length2) * DeltaTime;
	SwirlOut[texel] = velocity * exp(-DAMPING * DeltaTime);
}
