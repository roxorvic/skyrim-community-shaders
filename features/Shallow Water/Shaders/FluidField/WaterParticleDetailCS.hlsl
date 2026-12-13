// Fluid Field water particles, pass 3: the detail texture the water shader reads (WaterSurface.hlsli SampleDetail), from
// the particles' sums: (ripple height, sheet share, sheet level - RefZ, wetness). A sheet is thin water on a bed the
// level's own cells hold none on just now: over a low rock, up a rock's face, through a gap narrower than a cell.
// Wetness is the memory behind it: 1 where particles are or the level's own cells have water, carried over from last
// frame's texture; it comes at once and drains away over a second. So water a cell holds one moment and not the next
// (a rock the flow washes over) stays as a sheet instead of blinking in and out, and a place the particles reach is wet
// without the cells' help.

#include "FluidField/Noise.hlsli"
#include "FluidField/WaterParticles.hlsli"

Texture2D<int> RippleSum : register(t3);
Texture2D<int> CoverSum : register(t4);
Texture2D<float4> PreviousDetail : register(t5);
RWTexture2D<float4> Detail : register(u0);

/** @brief The particles' summed presence from which they are a whole sheet. */
static const float COVER_FULL = 0.6;
/**
 * @brief The grain between the particles' ripples: where particles are, the surface also carries a finer pattern
 * (FINE_SCALE world units a cell, changing FINE_RATE times a second), up to FINE_SHARE of a ripple's height, riding the
 * flow as two copies half a FINE_PERIOD apart. It stands for the ripples a few times as many particles would draw.
 */
static const float FINE_SCALE = 5.5;
static const float FINE_RATE = 3.0;
static const float FINE_SHARE = 0.75;
static const float FINE_PERIOD = 1.0;

float FineGrain(float2 a_world, float2 a_flow)
{
	const float phase = frac(Time / FINE_PERIOD);
	float sum = 0.0, power = 0.0;
	[unroll] for (int k = 0; k < 2; k++)
	{
		const float ph = frac(phase + 0.5 * k);
		const float w = 1.0 - abs(2.0 * ph - 1.0);
		sum += w * ValueNoise(float3((a_world - a_flow * (ph * FINE_PERIOD)) / FINE_SCALE + 211.0 * k, Time * FINE_RATE));
		power += w * w;
	}
	return sum * rsqrt(max(power, 1e-3));
}

/** @brief Per second the wetness rises where there is water, and falls after it has gone. */
static const float WET_RISE = 20.0;
static const float WET_FALL = 1.0;
/** @brief Bed span (world units) over which a sheet fades out: across a bank or rock step the bilinear bed ramp would carry it. From the 1207 dumps (no knee): untouched below 12 (76% of sheet texels), gone from 32 (the clip plateaus' steps). */
static const float2 STEP_SHEET = float2(12.0, 32.0);
#if SWE_SHEET_REACH
/** @brief The run-up a sheet needs: the climb of a spill particle (WaterParticlesCS SPILL_CLIMB x the velocity head, + STEP_UP). */
static const float RUN_UP_CLIMB = 4.0;
static const float RUN_UP_STEP = 1.5;
#endif

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= DetailRes))
		return;

	// A 3 x 3 tent over the sums: the particles are drawn texel by texel
	float ripple = 0.0, cover = 0.0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const int2 texel = clamp(int2(id.xy) + int2(x, y), 0, int(DetailRes) - 1);
			const float weight = (2.0 - abs(x)) * (2.0 - abs(y)) / 16.0;
			ripple += weight * float(RippleSum[texel]);
			cover += weight * float(CoverSum[texel]);
		}
	}
	ripple *= RippleHeight / FIXED;
	cover /= FIXED;

	const float2 world = WindowMin + (float2(id.xy) + 0.5) * DetailTexel;
	float4 flow;
	SampleGrid(FlowTex, world, flow);
	ripple += RippleHeight * FINE_SHARE * saturate(cover / COVER_FULL) * FineGrain(world, flow.xy);
	const float level = Level(world);
	float bed;
	float bedSpan;
	const bool known = FineBed(world, bed, bedSpan);
	const float wetNow = known ? max(saturate(cover / COVER_FULL), saturate(flow.w / WET_DEPTH)) : 0.0;
	// Last frame's wetness at this place: the window moves with the camera in whole texels
	const int2 before = int2(id.xy) + int2(round((WindowMin - PrevWindowMin) / DetailTexel));
	const float wetBefore = all(before >= 0) && all(before < int(DetailRes)) ? PreviousDetail[before].w : wetNow;
	const float wet = lerp(wetBefore, wetNow, saturate((wetNow > wetBefore ? WET_RISE : WET_FALL) * DeltaTime));
	// A sheet only where the level's own water is thinner than one: elsewhere the surface is the level's
#if SWE_SHEET_REACH
	// ...and only as high as the water beside it can run up (its level and the climb of the fastest water a cell round, as
	// a spill particle climbs): above that a sheet is spray on a rock top, and it lifted the pool's mesh into spikes
	float head = dot(flow.xy, flow.xy);
	[unroll] for (int k = 0; k < 4; k++)
	{
		float4 around;
		SampleGrid(FlowTex, world + CellSize * float2(k < 2 ? k * 2 - 1 : 0, k < 2 ? 0 : k * 2 - 5), around);
		head = max(head, dot(around.xy, around.xy));
	}
	const float runUp = level + head / (2.0 * Gravity) * RUN_UP_CLIMB + RUN_UP_STEP;
	const float reached = known ? 1.0 - smoothstep(0.0, SHEET_THICKNESS, bed - runUp) : 1.0;
	const float sheet = wet * (1.0 - saturate(flow.w / SHEET_THICKNESS)) * (1.0 - smoothstep(STEP_SHEET.x, STEP_SHEET.y, bedSpan)) * reached;
#else
	const float sheet = wet * (1.0 - saturate(flow.w / SHEET_THICKNESS)) * (1.0 - smoothstep(STEP_SHEET.x, STEP_SHEET.y, bedSpan));
#endif
	const float sheetLevel = known ? max(bed + SHEET_THICKNESS, level) : level;
	Detail[id.xy] = float4(ripple, sheet, sheetLevel - RefZ, wet);
}
