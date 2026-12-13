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

#if SWE_FALL_EXACT
// Counter units per u³, floored per cell so counter and water agree exactly (harness: 4096; 256 keeps a uint at 1.7e7 u³,
// 49 m³, per falls and sub-step, with under 2e-5 u of depth left per cell)
static const float FALL_SCALE = 256.0;
// Footprints in foot radii² (FOOT_COVER: the whole pour foot), and shape (1 even, 0 the foot's Gaussian)
static const float BRINK_COVER = FOOT_COVER;
#	if SWE_LANDING_WIDTH
static const float LANDING_COVER = 1.0;
#	else
static const float LANDING_COVER = FOOT_COVER;
#	endif
// Landing weights even over the whole foot: the Gaussian's peak heaped a mound on the landing (harness T14 Q30: 20.4 u, even 7.6 u)
#	ifndef SWE_LANDING_EVEN
#		define SWE_LANDING_EVEN 1
#	endif
static const float LANDING_EVEN = SWE_LANDING_EVEN;
#	if SWE_LANDING_WIDTH
static const float SPRING_COVER = LANDING_COVER;
#	else
static const float SPRING_COVER = FOOT_COVER;
#	endif
static const float SPRING_EVEN = 0.0;
// Landing weights in fixed point, so FallSums can add them atomically
static const float WEIGHT_SCALE = 4096.0;
// FallLink.Feeds beside a brink's entry (FallChains): a spring, an outflow, or an end the other level owns
static const int FALL_SPRING = -1;
static const int FALL_OUTFLOW = -2;
static const int FALL_NOT_OWNED = -3;

#	if SWE_FALL_BANK
struct FallLink
{
	int Feeds;    // Its group's counter (a brink entry). A landing without one: FALL_SPRING; a brink: FALL_OUTFLOW
	float Share;  // A landing: its part of what its group's counter and bank hold here. A brink: the part of its drain banked for the other level
	uint Sink;    // A landing whose body has no brink (A4)
	uint Cover;   // The cells it acts on: 0 all, 1 inside FallCover, 2 outside it
};
#	else
struct FallLink
{
	int Feeds;    // A landing: the brink entry it pours from, or FALL_SPRING. A brink: its first landing, or FALL_OUTFLOW
	float Share;  // A landing: its part of its brink's counter
	uint Sink;    // A landing whose body has no brink (A4)
	float Pad;
};
#	endif
StructuredBuffer<FallLink> FallLinks : register(t20);

#	if SWE_FALL_BANK
/** @brief The cell is this level's for the link: the far level leaves the cells the near level covers to it. */
bool FallCovers(FallLink a_link, float2 a_worldPos)
{
	const bool inside = all(a_worldPos >= FallCover.xy) && all(a_worldPos < FallCover.zw);
	return a_link.Cover == 0 || (a_link.Cover == 1) == inside;
}
#	endif

/** @brief An entry's foot at a point in its radii²; false outside a_cover or behind a landing's sheet. */
bool FallFoot(FallCurrent c, float2 a_worldPos, float a_cover, out float a_foot)
{
	const float2 d = a_worldPos - c.Position;
	const float along = dot(d, c.Direction);
	const float2 across = d - along * c.Direction;
	const bool ahead = c.Kind > 0.0 && dot(c.Direction, c.Direction) > 0.5;
	const float reach = c.Kind > 0.0 ? FALL_FOOT : c.HalfWidth;
	const float out_ = ahead ? along - FOOT_AHEAD * FALL_FOOT : along;
	a_foot = dot(across, across) / max(c.HalfWidth * c.HalfWidth, 1.0) + out_ * out_ / max(reach * reach, 1.0);
	return a_foot <= a_cover && !(ahead && along < 0.0);
}

#	if SWE_LANDING_WAVES
static const float LANDING_WAVE_AMP = 0.6;
static const float LANDING_WAVE_CYCLES = 1.5;
static const float LANDING_WAVE_RATE = 0.35;
#	endif

/** @brief A landing's fixed-point weight at a cell of its body (0 outside its footprint). */
uint LandingWeight(FallCurrent c, int a_feeds, float2 a_worldPos)
{
	const bool spring = a_feeds == FALL_SPRING;
	float foot;
	if (!FallFoot(c, a_worldPos, spring ? SPRING_COVER : LANDING_COVER, foot))
		return 0;
#	if SWE_LANDING_WAVES
	// Rings: the weight swings by LANDING_WAVE_AMP about its mean as they travel out at LANDING_WAVE_RATE cycles a second, LANDING_WAVE_CYCLES across the foot
	precise float wave = 1.0 + LANDING_WAVE_AMP * sin(6.2831853 * (sqrt(foot) * LANDING_WAVE_CYCLES - SimTime * LANDING_WAVE_RATE));
	return uint(round(WEIGHT_SCALE * ((spring ? SPRING_EVEN : LANDING_EVEN) > 0.5 ? 1.0 : exp(-foot)) * wave));
#	else
	return uint(round(WEIGHT_SCALE * ((spring ? SPRING_EVEN : LANDING_EVEN) > 0.5 ? 1.0 : exp(-foot))));
#	endif
}

/** @brief The cell stands over vanilla's water: a_baked is its WaterBedBakeCS texel (bed, map bed, vanilla's surface). */
bool VanillaWet(float4 a_baked)
{
	return HasWater(a_baked.z) && a_baked.z - a_baked.x > WetThreshold;
}

/** @brief A4: a cell counted in its body's wet cells, the same in FallSums and Forces (both read DepthIn). */
bool SinkCell(int2 a_logical, float a_depthIn)
{
	const int2 cell = GridMin + a_logical;
	return HistoryValid != 0 && all(cell >= PrevGridMin) && all(cell < PrevGridMin + int(GridRes)) && a_depthIn > WetThreshold;
}
#endif

/** @brief A landing's impact noise (depth per second) at a position, before its Strength; one-sided in shallow water. */
float ImpactNoise(float2 a_worldPos, float a_depth)
{
	const float hit = ValueNoise(float3(a_worldPos / IMPACT_SCALES.x, SimTime * IMPACT_RATES.x)) + ValueNoise(float3(a_worldPos / IMPACT_SCALES.y + 31.7, SimTime * IMPACT_RATES.y));
	const float force = 1.0 + 0.6 * ValueNoise(float3(a_worldPos / 300.0 - 11.3, SimTime * 0.5));
	const float push = FALL_IMPACT * force * clamp(hit, -1.0, 1.0);
	return push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push;
}

#endif
