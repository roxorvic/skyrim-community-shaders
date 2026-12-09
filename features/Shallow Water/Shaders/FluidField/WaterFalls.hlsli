#ifndef FLUIDFIELD_WATERFALLS_HLSLI
#define FLUIDFIELD_WATERFALLS_HLSLI

// The falls' feet: shared by WaterForcesCS and WaterFallSumsCS

#include "FluidField/Noise.hlsli"
#include "FluidField/WaterCommon.hlsli"

// The falls move the water's amount, never its speed: the flow that follows is the sim's own and follows the bed.
// (Currents the water was pulled toward there pumped the whole pool up 20 to 30 cm.) A landing pours water onto its foot,
// FALL_POUR (world units of depth a second, times its strength) on average: about what the river below carries off. On
// top of it the falling water hits unevenly, all the time: it pushes the surface down and throws it up by up to
// FALL_IMPACT (the same units), in an erratic pattern of two sizes of lump (IMPACT_SCALES across, changing IMPACT_RATES
// times a second) whose strength itself comes and goes over a few metres and seconds. That is the pool's unrest (the
// falls' own baked flow is to feed it): poured evenly, a deep pool carries the water off without a ripple. A brink
// takes, each second, FALL_DRAIN of what stands over BRINK_DROP under vanilla's level.
static const float FALL_POUR = 20.0;
static const float FALL_IMPACT = 240.0;
static const float2 IMPACT_SCALES = float2(45.0, 110.0);
static const float2 IMPACT_RATES = float2(5.0, 2.3);
// The impact pushes water shallower than this (world units) down less, in proportion: at full strength it emptied the
// shallows by a falls' foot down to the bed, a hole in the pool
static const float IMPACT_DEEP = 100.0;
static const float BRINK_DROP = 2.0;
static const float FALL_DRAIN = 20.0;
// A landing's foot lies ahead of the falling sheet's front face (its Position), never under or behind the sheet:
// centred FOOT_AHEAD times FALL_FOOT (world units) out along the falls' direction, FALL_FOOT deep; across it, the falls'
// half-width
static const float FALL_FOOT = 48.0;
static const float FOOT_AHEAD = 0.5;
// R3: the cells WaterFallSumsCS sums: all of a foot that FallPour pours on (a narrower cut left a landing 1.3 % short of its Q)
static const float FOOT_COVER = 9.0;

/** @brief A landing's impact noise (depth per second) at a position, before its Strength; one-sided in shallow water. */
float ImpactNoise(float2 a_worldPos, float a_depth)
{
	const float hit = ValueNoise(float3(a_worldPos / IMPACT_SCALES.x, SimTime * IMPACT_RATES.x)) + ValueNoise(float3(a_worldPos / IMPACT_SCALES.y + 31.7, SimTime * IMPACT_RATES.y));
	const float force = 1.0 + 0.6 * ValueNoise(float3(a_worldPos / 300.0 - 11.3, SimTime * 0.5));
	const float push = FALL_IMPACT * force * clamp(hit, -1.0, 1.0);
	return push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push;
}

#endif
