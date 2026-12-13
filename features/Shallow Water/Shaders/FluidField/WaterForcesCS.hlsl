// Fluid Field water, pass 1: refresh the cell map, carry state over (new and reset cells start as vanilla water), apply
// emitters, the falls' pour and drain, bed friction and the sponge (the relaxation toward vanilla or the far level at the
// grid's and the landscape data's edge). The level is the water's own: nothing caps it.
// When a cell's bed changes under live water (late map data), the surface is kept and depth recomputed so it makes no
// waves; a cell that changes between wet and dry restarts as calm vanilla water.

#include "FluidField/Noise.hlsli"
#include "FluidField/Reach.hlsli"
#include "FluidField/WaterCommon.hlsli"
#include "FluidField/WaterFalls.hlsli"

struct Emitter
{
	float2 Position;    // Logical texel coordinates
	float Radius;       // Texels, Gaussian falloff
	float DepthRate;    // World units per second added to depth at the centre
	float2 Velocity;    // Velocity the water near the emitter is pulled toward
	float RadialSpeed;  // Positive marks a falls (foam only: its water comes in through FallPour), negative an actor's body
	float FoamRate;     // Foam made per second at the centre (read by the foam pass)
};

Texture2D<float> DepthIn : register(t0);
Texture2D<float2> VelocityIn : register(t1);
Texture2D<float2> CellMapIn : register(t2);
StructuredBuffer<Emitter> Emitters : register(t3);

// A river carries about the same water through every cross-section, so it runs slower where it is deep and faster where
// shallow; the flowmap's current is flat, so it is scaled by REFERENCE_DEPTH over vanilla's depth here, within the limits
static const float REFERENCE_DEPTH = 35.0;  // World units (~0.5 m): the depth at which the current runs at its flowmap speed
static const float2 DEPTH_SPEED_LIMITS = float2(0.25, 1.0);
// The current comes and goes: its strength by up to FLOW_GUST and its heading by up to FLOW_TURN radians, in patches
// FLOW_WANDER_SCALE world units across changing over 1 / FLOW_WANDER_RATE seconds (for tuning in game)
static const float FLOW_GUST = 0.2;
static const float FLOW_TURN = 0.15;
static const float FLOW_WANDER_SCALE = 700.0;
static const float FLOW_WANDER_RATE = 0.1;
static const float FLOW_WANDER = 1.0;  // 0: a steady current (A/B of the wandering above)
// The falling water arrives with horizontal speed too (a landing's Kind, in hundreds of world units a second): the water
// at its foot takes FALL_CARRY of it, FALL_CARRY_RATE of the difference a second. This is what feeds a river below a
// falls its current; a straight plunge has none to give
static const float FALL_CARRY = 0.5;
static const float FALL_CARRY_RATE = 4.0;

// B4.5: the falls move the river's own discharge. A landing pours its fall's Q (FallDischarges, m³/s from ReachDischarge's
// reconciliation, else the width rule) over its foot, its momentum mixed in exactly; a brink drains through a weir whose
// crest sits 1.5 h_c under its level (Henderson 1966 §6; Rouse 1936), so at vanilla's level it takes exactly Q. FALL_POUR,
// FALL_CARRY and the brink's FALL_DRAIN go; the impact noise stays (B9), scaled by Strength (Falls Push: foam and unrest only)
#ifndef SWE_FALL_Q
#	define SWE_FALL_Q 1
#endif

// R3 (with SWE_FALL_Q): the brink's drain is normalised by the area of the vanilla-wet, level-matched cells it acts on (its
// weir takes exactly Q at vanilla's level whatever share of the disc is wet), not the whole disc; the impact noise has zero
// mean over those cells, so a landing adds only its Q (0: the earlier whole-disc drain and one-sided noise)
#ifndef SWE_BRINK_COVERAGE
#	define SWE_BRINK_COVERAGE 1
#endif
#ifndef SWE_IMPACT_NEUTRAL
#	define SWE_IMPACT_NEUTRAL 1
#endif
StructuredBuffer<float> FallDischarges : register(t17);  // m³/s per FallCurrents entry

// B5: the water loses energy to bed friction and the open boundary (the sponge) and to nothing else: no pull of the interior
// toward the rest current (VelocityDecay) and no wall-projected rest current. Needs SWE_RUNTIME_Q (0: the earlier damping)
#ifndef SWE_SPONGE_ONLY
#	define SWE_SPONGE_ONLY 1
#endif
#define SPONGE_ONLY (SWE_SPONGE_ONLY && SWE_RUNTIME_Q)

#if SWE_RUNTIME_Q
// B4.6: the far level's flow (xy) and surface (z: height − RefZ, w: coverage), one frame behind (the near level steps
// first), on its grid (SeedGridMin, SeedRes, SeedCellSize): the near level's sponge target when NestEnabled
Texture2D<float4> NestFlow : register(t8);
Texture2D<float4> NestSurface : register(t15);
// The RefZ NestSurface was written against (last frame's, as the surface itself)
#	if SWE_FALL_BANK
#		define NestRefZ FallPad.x
#	else
#		define NestRefZ RefZ
#	endif

float4 SampleNest(Texture2D<float4> a_texture, float2 a_worldPos)
{
	const float2 f = a_worldPos / SeedCellSize - float2(SeedGridMin) - 0.5;
	const int2 i = int2(floor(f));
	const float2 t = f - float2(i);
	const int mask = int(SeedRes - 1);
	const int2 c = SeedGridMin + clamp(i, 0, int(SeedRes) - 2);
	const float4 v00 = a_texture[uint2(c & mask)], v10 = a_texture[uint2((c + int2(1, 0)) & mask)];
	const float4 v01 = a_texture[uint2((c + int2(0, 1)) & mask)], v11 = a_texture[uint2((c + int2(1, 1)) & mask)];
	return lerp(lerp(v00, v10, t.x), lerp(v01, v11, t.x), t.y);
}

// R6: cells entering the near level start as the far level's water (NestState), not vanilla's, so a scrolled-in strip
// carries no step against the level beside it (0: vanilla water)
#	ifndef SWE_NEST_SEED
#		define SWE_NEST_SEED 1
#	endif

/** @brief The far level's water on this cell's bed, as the sponge's target below (mirrors it). False where it has none. */
bool NestState(float2 a_worldPos, float a_mapBed, float a_bed, out float a_depth, out float2 a_velocity)
{
	const float4 far = SampleNest(NestSurface, a_worldPos);
	const float eta = NestRefZ + far.z;
	const float farDepth = max(eta - a_mapBed, 0.0);  // The far level's bed is the map's
	a_depth = max(eta - a_bed, 0.0);
	a_velocity = SampleNest(NestFlow, a_worldPos).xy * min(1.0, pow(abs(a_depth / max(farDepth, WetThreshold)), 2.0 / 3.0));
	return far.w > 0.0;
}
#endif
static const float PI = 3.14159265;
// Share of a landing's Gaussian foot kept ahead of its sheet: 1 - erfc(FOOT_AHEAD) / 2
static const float FOOT_KEPT = 0.76025;
// B6: nothing holds the level; the water keeps what the falls, the brinks and the sponge give and take, and the sim's
// level over vanilla's (the probe's per-link mean) shows where Q or K disagree with the bed (0: no caps; 1: the earlier caps)
#ifndef SWE_LEVEL_EASE
#	define SWE_LEVEL_EASE 1
#endif
#if SWE_LEVEL_EASE
// What stands more than LEVEL_CAP (world units) over vanilla's level, or LEVEL_FLOOR under it, is eased back, LEVEL_EASE of
// it a second (LEVEL_CAP_EASE over the cap). Water on a bank or rock (vanilla dry) is held to DRY_LEVEL_CAP over the vanilla
// level beside it
static const float LEVEL_CAP = 10.0;
static const float LEVEL_FLOOR = 5.0;
static const float LEVEL_EASE = 3.0;
static const float LEVEL_CAP_EASE = 6.0;
static const float DRY_LEVEL_CAP = 14.0;
#endif
// Per second the water inside an actor's body takes its velocity: solid, so the flow parts around it
static const float BODY_PULL = 30.0;

static const float BED_CHANGE_THRESHOLD = 2.0;  // World units
// A cell whose bed changes keeps the water's surface: its own if wet, else its wet same-body neighbours' mean (none: vanilla's
// depth, as before). 0: water standing over vanilla, or a dry cell, restarted at vanilla depth, a step under live water
#ifndef SWE_BED_KEEP
#	define SWE_BED_KEEP 1
#endif
#if !SWE_FLOWABLE
#	undef SWE_BED_KEEP
#	define SWE_BED_KEEP 0
#endif
#if !SWE_BED_KEEP
#	undef SWE_NOTCH_KEEP
#	define SWE_NOTCH_KEEP 0
#endif
// Water on ground over its body level stands there only while vanilla's water feeds it. A cell's link distance is 0 on
// vanilla-wet cells, else its wet same-body neighbours' least (last sub-step's) + 1, so a cut-off film's climbs a cell per
// sub-step (a "linked" flag would vouch for itself). Past LINK_REACH, or fed under SOAK_RATE through its faces (settled), its
// water soaks away at SOAK_RATE. Needs SWE_FLOWABLE. ShallowWaterSolver::FILM_SOAK mirrors it, passed as a define
#if defined(SWE_FILM_SOAK) && SWE_FILM_SOAK && !SWE_FLOWABLE
#	error SWE_FILM_SOAK needs SWE_FLOWABLE: set ShallowWaterSolver::FILM_SOAK to false with it
#endif
#ifndef SWE_FILM_SOAK
#	define SWE_FILM_SOAK 1
#endif
#if !SWE_FLOWABLE
#	undef SWE_FILM_SOAK
#	define SWE_FILM_SOAK 0
#endif
#if SWE_FILM_SOAK
Texture2D<uint> FilmLinkIn : register(t24);    // Last sub-step's link distances
RWTexture2D<uint> FilmLinkOut : register(u5);  // R8_UINT
static const float SOAK_RATE = 0.5;            // World units a second (Victor 12-11)
static const float LINK_REACH = 512.0;         // World units
static const uint LINK_CAP = 255;

/** @brief Writes the cell's link distance; true where its water soaks (see SWE_FILM_SOAK). */
bool FilmSoaks(uint2 a_id, int2 a_logical, float a_level, float a_bed, bool a_vanillaWet)
{
	uint best = LINK_CAP;
	const int2 steps[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
	[unroll] for (int k = 0; k < 4; k++)
	{
		const int2 c = a_logical + steps[k];
		if (LoadDepth(DepthIn, c) > WetThreshold && abs(BakedLevel(c) - a_level) <= FALL_LEVEL_MATCH)
			best = min(best, FilmLinkIn[LogicalToStorage(clamp(c, 0, int(GridRes) - 1))]);
	}
	const uint link = a_vanillaWet ? 0 : min(best + 1, LINK_CAP);
	FilmLinkOut[a_id] = link;
	const float2 own = VelocityIn[a_id];
	const float east = VelocityIn[LogicalToStorage(clamp(a_logical + int2(1, 0), 0, int(GridRes) - 1))].x;
	const float north = VelocityIn[LogicalToStorage(clamp(a_logical + int2(0, 1), 0, int(GridRes) - 1))].y;
	const float inflow = (max(own.x, 0.0) * LoadDepth(DepthIn, a_logical - int2(1, 0)) + max(-east, 0.0) * LoadDepth(DepthIn, a_logical + int2(1, 0)) +
							 max(own.y, 0.0) * LoadDepth(DepthIn, a_logical - int2(0, 1)) + max(-north, 0.0) * LoadDepth(DepthIn, a_logical + int2(0, 1))) /
	                     CellSize;
	return !a_vanillaWet && a_bed > a_level && (link > uint(ceil(LINK_REACH / CellSize)) || inflow <= SOAK_RATE);
}
#endif
// Overshoot reduction: a front this many cells high over one neighbour, eased this much per step (C&M: 2, 0.1 to 0.5)
static const float OVERSHOOT_EDGE = 2.0;
static const float OVERSHOOT_EASE = 0.25;

#if !SPONGE_ONLY
/**
 * @brief The rest current with its part into nearby walls removed: it knows nothing of obstacles, and the water held
 * against it (friction, damping) was pushed into every rock's face, piling far higher than its momentum could.
 */
float2 AlongWalls(int2 logical, float2 a_rest)
{
	float2 toWall = 0.0;
	[unroll] for (int r = 1; r <= 2; r++)
	{
		const float w = r == 1 ? 1.0 : 0.5;
		toWall += w * float2(LoadDepth(DepthIn, logical + int2(r, 0)) <= WetThreshold ? 1.0 : 0.0, 0.0);
		toWall -= w * float2(LoadDepth(DepthIn, logical + int2(-r, 0)) <= WetThreshold ? 1.0 : 0.0, 0.0);
		toWall += w * float2(0.0, LoadDepth(DepthIn, logical + int2(0, r)) <= WetThreshold ? 1.0 : 0.0);
		toWall -= w * float2(0.0, LoadDepth(DepthIn, logical + int2(0, -r)) <= WetThreshold ? 1.0 : 0.0);
	}
	const float len = length(toWall);
	if (len < 1e-3)
		return a_rest;
	const float2 n = toWall / len;
	return a_rest - n * max(dot(a_rest, n), 0.0);
}
#endif

RWTexture2D<float> DepthOut : register(u0);
RWTexture2D<float2> VelocityOut : register(u1);
RWTexture2D<float2> CellMapOut : register(u2);

#if SWE_FALL_EXACT
StructuredBuffer<uint> FallSums : register(t18);      // WaterFallSumsCS: per entry, landing weight sum, body wet cells, of them in the sponge
StructuredBuffer<uint> FallPoured : register(t21);    // The sub-step before's counters: what the landings pour now
RWStructuredBuffer<uint> FallDrained : register(u3);  // This sub-step's counters (cleared before)
#	if SWE_FALL_BANK
StructuredBuffer<uint> FallTaken : register(t22);     // What the other level banked for this level's landings, taken for this sub-step
RWStructuredBuffer<uint> FallBankOut : register(u4);  // The other level's bank
#	endif
#	if SWE_BRINK_RIM
Texture2D<uint> BrinkRim : register(t23);  // WaterBedBakeCS: the cell's rim brink, its slot + 1 (0: none)
#	endif

/**
 * @brief A2/A4 at one flowable cell of body level a_level: the first brink whose foot holds it (SWE_BRINK_RIM: a_rim, the
 * brink whose rim it is) takes all that stands over that level into its counter (floored to whole units, so counter and
 * water agree); each landing of its body pours its share of its brink's last counter (a spring: its discharge) by its weight over its weight sum, momentum mixed exactly;
 * a landing that may sink takes its pour back evenly from its body's wet cells unless the body reaches the sponge.
 */
void FallExact(float2 a_worldPos, float a_level, float a_bed, bool a_sinkCell, bool a_vanillaWet,
#	if SWE_BRINK_RIM
	uint a_rim,
#	endif
	inout float a_depth, inout float2 a_velocity)
{
	const float area = CellSize * CellSize;
#	if !SWE_BRINK_RIM
	bool owned = false;
#	endif
	float added = 0.0;
	float2 momentum = 0.0;
	float sink = 0.0;
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
		const FallLink link = FallLinks[i];
		if (link.Feeds == FALL_NOT_OWNED || abs(a_level - c.Level) > FALL_LEVEL_MATCH)
			continue;
#	if SWE_FALL_BANK
		if (!FallCovers(link, a_worldPos))
			continue;
#	endif
		if (c.Kind <= 0.0) {
#	if SWE_BRINK_RIM
			if (a_rim != i + 1)
				continue;
#	else
			float foot;
			if (owned || !FallFoot(c, a_worldPos, BRINK_COVER, foot))
				continue;
			owned = true;
#	endif
#	if SWE_FALL_BANK
			// Into its group's counter, less the share its group's landings on the other level pour (float(units) may round up)
#		if SWE_RIM_NOTCH
			// Over the notch the rim stands NOTCH_PIN h_c under the level (the approach's loss)
			const uint units = uint(floor(min(max(a_bed + a_depth - (a_level - NOTCH_PIN * c.Strength), 0.0), a_depth) * area / FallUnit * FALL_SCALE));
#		else
			const uint units = uint(floor(min(max(a_bed + a_depth - a_level, 0.0), a_depth) * area / FallUnit * FALL_SCALE));
#		endif
			if (units > 0) {
				const uint banked = min(uint(float(units) * link.Share), units);
				InterlockedAdd(FallDrained[link.Feeds >= 0 ? link.Feeds : i], units - banked);
				if (banked > 0)
					InterlockedAdd(FallBankOut[link.Feeds], banked);
				a_depth -= float(units) * FallUnit / (FALL_SCALE * area);
			}
#	else
			const uint units = uint(floor(min(max(a_bed + a_depth - a_level, 0.0), a_depth) * area * FALL_SCALE));
			if (units > 0) {
				InterlockedAdd(FallDrained[i], units);
				a_depth -= float(units) / (FALL_SCALE * area);
			}
#	endif
			continue;
		}
		uint weightSum = FallSums[4 * i];
#	if SWE_LANDING_WET
		// Poured over vanilla-wet cells; a landing with none pours over its whole footprint
		const bool wetOnly = weightSum > 0;
		if (!wetOnly)
			weightSum = FallSums[4 * i + 3];
#	endif
		if (weightSum == 0)
			continue;
#	if SWE_FALL_BANK
#		if SWE_LANDING_SPLIT
		// A spring pours its share of its discharge here
		const float volume = link.Feeds >= 0 ? link.Share * float(FallPoured[link.Feeds] + FallTaken[link.Feeds]) * FallUnit / FALL_SCALE :
		                                       link.Share * FallDischarges[i] / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * DeltaTime;
#		else
		const float volume = link.Feeds >= 0 ? link.Share * float(FallPoured[link.Feeds] + FallTaken[link.Feeds]) * FallUnit / FALL_SCALE :
		                                       FallDischarges[i] / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * DeltaTime;
#		endif
#	else
		const float volume = link.Feeds >= 0 ? link.Share * float(FallPoured[link.Feeds]) / FALL_SCALE :
		                                       FallDischarges[i] / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * DeltaTime;
#	endif
		uint weight = LandingWeight(c, link.Feeds, a_worldPos);
#	if SWE_LANDING_WET
		if (wetOnly && !a_vanillaWet)
			weight = 0;
#	endif
		const float a = volume * float(weight) / float(weightSum) / area;
		added += a;
		momentum += a * c.Direction * (c.Kind * 100.0);
		const uint wet = FallSums[4 * i + 1];
		if (link.Sink != 0 && a_sinkCell && wet > 0 && FallSums[4 * i + 2] == 0)
			sink += volume / (float(wet) * area);
	}
	if (added > 0.0) {
		a_velocity += (momentum - added * a_velocity) / max(min(a_depth, 40.0) + added, 1e-6);
		a_depth += added;
	}
	a_depth = max(a_depth - sink, 0.0);
}
#else
#	if SWE_FALL_Q && (SWE_BRINK_COVERAGE || SWE_IMPACT_NEUTRAL)
StructuredBuffer<float2> FallSums : register(t18);  // WaterFallSumsCS: per FallCurrents entry, the foot's weight and weighted noise
#	endif

/**
 * @brief The depth the falls add to (landings) or take from (brinks) a cell per second; a_eta its surface, a_level
 * vanilla's, a_depth its depth. a_carry: the velocity the landings' falling water brings, summed by a_carryWeight.
 */
float FallPour(float2 a_worldPos, float a_level, float a_eta, float a_depth, out float2 a_carry, out float a_carryWeight)
{
	float pour = 0.0;
	a_carry = 0.0;
	a_carryWeight = 0.0;
	for (uint i = 0; i < FallCurrentCount; i++) {
		const FallCurrent c = FallCurrents[i];
		if (abs(a_level - c.Level) > FALL_LEVEL_MATCH)
			continue;
		// The foot, in its own radii squared. A landing's: the falling sheet's line, as wide as the falls. A brink's: a disc,
		// which reaches back into its pool wherever the mesh's top sits (often past the pool's edge)
		const float2 d = a_worldPos - c.Position;
		const float along = dot(d, c.Direction);
		const float2 across = d - along * c.Direction;
		const bool ahead = c.Kind > 0.0 && dot(c.Direction, c.Direction) > 0.5;
		if (ahead && along < 0.0)
			continue;
		const float reach = c.Kind > 0.0 ? FALL_FOOT : c.HalfWidth;
		const float out_ = ahead ? along - FOOT_AHEAD * FALL_FOOT : along;
		const float foot = dot(across, across) / max(c.HalfWidth * c.HalfWidth, 1.0) + out_ * out_ / (reach * reach);
		if (foot > 9.0)
			continue;
		if (c.Kind > 0.0) {
			const float hit = ValueNoise(float3(a_worldPos / IMPACT_SCALES.x, SimTime * IMPACT_RATES.x)) + ValueNoise(float3(a_worldPos / IMPACT_SCALES.y + 31.7, SimTime * IMPACT_RATES.y));
			const float force = 1.0 + 0.6 * ValueNoise(float3(a_worldPos / 300.0 - 11.3, SimTime * 0.5));
			const float push = FALL_IMPACT * force * clamp(hit, -1.0, 1.0);
			const float w = c.Strength * exp(-foot);
#	if SWE_FALL_Q
			// Q in units³/s over the foot's Gaussian (its integral π · HalfWidth · FALL_FOOT, the part ahead of the sheet)
			const float rate = FallDischarges[i] / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) /
			                   (PI * max(c.HalfWidth, 1.0) * FALL_FOOT * (ahead ? FOOT_KEPT : 1.0));
#		if SWE_IMPACT_NEUTRAL
			pour += rate + w * (ImpactNoise(a_worldPos, a_depth) - FallSums[i].y / max(FallSums[i].x, 1e-6));
#		else
			pour += rate + w * (push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push);
#		endif
			a_carry += c.Direction * (c.Kind * 100.0) * rate;
			a_carryWeight += rate;
#	else
			pour += w * (FALL_POUR + (push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push));
			a_carry += c.Direction * (c.Kind * 100.0 * FALL_CARRY) * w;
			a_carryWeight += w;
#	endif
		} else {
#	if SWE_FALL_Q
			// Weir over its width 2 · HalfWidth, spread over the brink's disc (integral π HalfWidth²), all in metres
			const float width = 2.0 * max(c.HalfWidth, 1.0) * METRES_PER_UNIT;
			const float q = FallDischarges[i] / width;
			const float criticalDepth = pow(q * q / GRAVITY_SI, 1.0 / 3.0);
			const float head = max(a_eta - (c.Level - 1.5 * criticalDepth / METRES_PER_UNIT), 0.0) * METRES_PER_UNIT;
			const float drain = 0.5443311 * sqrt(GRAVITY_SI) * pow(head, 1.5) * width;  // (2/3)^{3/2} √g H^{3/2} · width, m³/s
#		if SWE_BRINK_COVERAGE
			pour -= drain / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) / max(FallSums[i].x * CellSize * CellSize, 1.0);
#		else
			pour -= drain / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) / (PI * max(c.HalfWidth * c.HalfWidth, 1.0));
#		endif
#	else
			pour -= FALL_DRAIN * exp(-foot) * max(a_eta - (a_level - BRINK_DROP), 0.0);
#	endif
		}
	}
	return pour;
}
#endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	int2 logical = StorageToLogical(id);
	int2 cell = GridMin + logical;

	float2 worldPos = CellWorldPos(logical);
#if SWE_RUNTIME_Q
	// Beyond the landscape data there is no bed and no water (map texels there are another place's, wrapped): a wall, so
	// its faces close. Mass enters and leaves through the sponge inside it
	if (any(worldPos < DataMin) || any(worldPos > DataMax)) {
		CellMapOut[id] = float2(1.0e6, 0.0);
#	if SWE_FILM_SOAK
		FilmLinkOut[id] = LINK_CAP;
#	endif
		DepthOut[id] = 0.0;
		VelocityOut[id] = 0.0;
		return;
	}
#endif
#if SWE_FLOWABLE
	const float4 baked = BedBake[id];
	float2 map = baked.yz;
	float bed = HasWater(baked.w) ? baked.x : WALL_BED;
#	if SWE_RIM_NOTCH
	// Virtual sill: a brink's rim columns stand on a notch deep enough for the flow its group drained (h_c its Strength)
	const uint notch = BrinkRim[id] & ~RIM_BAND;
	const bool notched = HasWater(baked.w) && notch > 0 && notch <= FallCurrentCount;
	if (notched)
		bed = min(bed, FallCurrents[notch - 1].Level - NOTCH_DEPTH * FallCurrents[notch - 1].Strength);
#	endif
#else
	float2 map = SampleWaterMap(worldPos);
	float bed = map.x;
	float detailBed;
	if (ObstacleRes > 0 && LoadObstacle(worldPos, detailBed))
		bed = detailBed;
#endif
	float vanillaDepth = HasWater(map.y) ? max(map.y - bed, 0.0) : 0.0;
	CellMapOut[id] = float2(bed, vanillaDepth);
#if SWE_WALL_FLUX
	if (IsWall(bed)) {
#	if SWE_FILM_SOAK
		FilmLinkOut[id] = LINK_CAP;
#	endif
		DepthOut[id] = 0.0;
		VelocityOut[id] = 0.0;
		return;
	}
#endif

	bool vanillaWet = vanillaDepth > WetThreshold;
#if SWE_RUNTIME_Q
	// The river's energy slope (Chow 1959 §6): its station carries the link's Q (ReachDischarge, from vanilla data only)
	// through a conveyance K measured on this level's bed under vanilla's level, so S = (Q/K)² (WaterReachSolveCS).
	// Gravity pushes the water down it; at vanilla depth each cell then runs Manning's uniform flow, the boundary's and new
	// cells' rest velocity, and every section carries Q. Lakes and still water have none
	const uint station = vanillaWet ? LoadStation(worldPos) : 0;
	const Reach reach = Reaches[Stations[station].ReachIndex];
	const float4 reachState = station > 0 ? ReachState[station] : 0.0;
	const float slope = reach.Kind == 0 ? reachState.x : 0.0;
	const float2 down = RiverDirection(worldPos, reach.Axis);
	float2 restVelocity = down * NormalSpeed(vanillaDepth, slope);
#else
	// Rivers follow the flowmap; lakes and the sea (water types without the flowmap) stay still
	float2 restVelocity = vanillaWet ? (FlowmapEnabled != 0 ? SampleRiverFlow(worldPos) * SampleRiverFlowScale(worldPos) : Current) : 0.0;
	restVelocity *= clamp(REFERENCE_DEPTH / max(vanillaDepth, 1.0), DEPTH_SPEED_LIMITS.x, DEPTH_SPEED_LIMITS.y);
	const float3 wander = float3(worldPos / FLOW_WANDER_SCALE, SimTime * FLOW_WANDER_RATE);
	const float turn = FLOW_TURN * FLOW_WANDER * ValueNoise(wander + 57.3);
	restVelocity = (1.0 + FLOW_GUST * FLOW_WANDER * ValueNoise(wander)) * float2(restVelocity.x * cos(turn) - restVelocity.y * sin(turn), restVelocity.x * sin(turn) + restVelocity.y * cos(turn));
#endif

	// Cells that scrolled in, and every cell after a reset, start as calm vanilla water
	bool kept = HistoryValid != 0 && all(cell >= PrevGridMin) && all(cell < PrevGridMin + int(GridRes));
	float depth = kept ? DepthIn[id] : vanillaDepth;
	float2 velocity = kept ? VelocityIn[id] : restVelocity;
#if SWE_RUNTIME_Q && SWE_NEST_SEED
	if (!kept && NestEnabled > 0.5) {
		float nestDepth;
		float2 nestVelocity;
		if (NestState(worldPos, map.x, bed, nestDepth, nestVelocity)) {
			depth = nestDepth;
			velocity = nestVelocity;
		}
	}
#endif

	if (kept) {
		float oldBed = CellMapIn[id].x;
#if SWE_NOTCH_KEEP
		// The notch is a virtual bed: it keeps the surface at any move (the real water over the lip's own bed is unchanged)
		if (abs(bed - oldBed) > (notched ? 0.0 : BED_CHANGE_THRESHOLD)) {
#elif SWE_RIM_NOTCH
		// The notch keeps the depth (mass exact): never a moved bed
		if (abs(bed - oldBed) > BED_CHANGE_THRESHOLD && !notched) {
#else
		if (abs(bed - oldBed) > BED_CHANGE_THRESHOLD) {
#endif
#if SWE_BED_KEEP
			if (depth > WetThreshold) {
				depth = max(oldBed + depth - bed, 0.0);
			} else {
				float sum = 0.0, wet = 0.0;
				const int2 steps[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
				[unroll] for (int k = 0; k < 4; k++)
				{
					const int2 c = logical + steps[k];
					const float d = LoadDepth(DepthIn, c);
					if (d > WetThreshold && abs(BakedLevel(c) - baked.w) <= FALL_LEVEL_MATCH) {
						sum += CellMapIn[LogicalToStorage(clamp(c, 0, int(GridRes) - 1))].x + d;
						wet += 1.0;
					}
				}
				depth = wet > 0.0 ? max(sum / wet - bed, 0.0) : vanillaDepth;
				if (wet == 0.0)
					velocity = restVelocity;
			}
#else
			bool wasWet = depth > WetThreshold;
			float keptDepth = oldBed + depth - bed;
			if (wasWet && keptDepth > WetThreshold && vanillaWet) {
				depth = keptDepth;
			} else {
				depth = vanillaDepth;
				velocity = restVelocity;
			}
#endif
		}
	}

	if (depth > WetThreshold) {
		float2 position = float2(logical) + 0.5;
		for (uint i = 0; i < EmitterCount; i++) {
			Emitter e = Emitters[i];
			// A falls' emitter only makes foam (WaterFoamCS)
			if (e.RadialSpeed > 0.0)
				continue;
			float2 d = position - e.Position;
			float w = exp(-dot(d, d) / (e.Radius * e.Radius));
			if (e.RadialSpeed < 0.0) {
				velocity = lerp(velocity, e.Velocity, smoothstep(0.3, 0.8, w) * saturate(DeltaTime * BODY_PULL));
				continue;
			}
			velocity = lerp(velocity, e.Velocity, w * saturate(DeltaTime * 8.0));
			depth += e.DepthRate * w * DeltaTime;
		}
	}

#if SWE_RUNTIME_Q
	if (depth > WetThreshold && vanillaWet)
		velocity += Gravity * slope * down * DeltaTime;  // On the cell's west and south faces; the 64-unit flowmap makes the half-cell offset moot
	// A lake loses what its outlets beyond the window carry, uniformly: mass-exact against the estimate, guarded against draining below -3 u
	if (reach.Kind == 1) {
		float delta = reachState.w * DeltaTime;
		if (delta < 0.0)
			delta = max(delta, min(0.0, (map.y - 3.0) - (bed + depth)));
		depth = max(depth + delta, 0.0);
	}
#endif

	// The falls pour water onto their landings and take it at their brinks
#if SWE_FALL_EXACT
#	if SWE_BRINK_RIM
	FallExact(worldPos, baked.w, bed, SinkCell(logical, DepthIn[id]), VanillaWet(baked), BrinkRim[id], depth, velocity);
#		if SWE_BRINK_RIM == 2
	const uint rimVal = BrinkRim[id];
	if (rimVal != 0 && depth > WetThreshold) {
		const bool isBand = (rimVal & RIM_BAND) != 0;
		const uint idx = (rimVal & ~RIM_BAND) - 1;
		if (idx < FallCurrentCount) {
			const FallCurrent c = FallCurrents[idx];
			if (c.Kind <= 0.0 && c.Strength > 0.5 && dot(c.Direction, c.Direction) > 0.5) {
				const float vCrit = sqrt(Gravity * max(c.Strength, 1.0)) * (isBand ? 0.75 : 1.0);
				const float along = dot(velocity, c.Direction);
				if (along < vCrit) {
					velocity += c.Direction * ((vCrit - along) * saturate(DeltaTime * (isBand ? 3.0 : 6.0)));
					const float spd = length(velocity);
					if (spd > MaxSpeed)
						velocity *= MaxSpeed / spd;
				}
			}
		}
	}
#		endif
#	else
	FallExact(worldPos, baked.w, bed, SinkCell(logical, DepthIn[id]), VanillaWet(baked), depth, velocity);
#	endif
#else
#	if SWE_FLOWABLE
	// Every cell here is flowable; FallPour matches its body's level
	const float fallLevel = baked.w;
	{
#	else
	const float fallLevel = map.y;
	if (vanillaWet) {
#	endif
		float2 fallCarry;
		float fallCarryWeight;
		const float before = depth;
		depth = max(depth + FallPour(worldPos, fallLevel, bed + depth, depth, fallCarry, fallCarryWeight) * DeltaTime, 0.0);
#	if SWE_FALL_Q
		// The poured water's momentum, mixed exactly: v += dm / (m + dm) · (V_in − v)
		const float added = fallCarryWeight * DeltaTime;
		if (added > 0.0)
			velocity += added / max(before + added, 1e-6) * (fallCarry / fallCarryWeight - velocity);
#	else
		if (fallCarryWeight > 1e-3)
			velocity = lerp(velocity, fallCarry / fallCarryWeight, saturate(FALL_CARRY_RATE * min(fallCarryWeight, 1.0) * DeltaTime));
#	endif
	}
#endif

#if SWE_FILM_SOAK
	if (FilmSoaks(id, logical, baked.w, bed, vanillaWet))
		depth = max(depth - SOAK_RATE * DeltaTime, 0.0);
#endif

#if !SPONGE_ONLY
	if (kept)
		restVelocity = AlongWalls(logical, restVelocity);
#endif
#if SWE_LEVEL_EASE
	// Water the flow carried onto a bed above vanilla's water (a rock, a bank) leaves by flowing off, or eases off where it
	// stands over DRY_LEVEL_CAP above the vanilla level beside it; brink rim cells still draw down naturally over the lip
	if (vanillaWet) {
		const float over = depth - vanillaDepth;
		float excess = over - clamp(over, -LEVEL_FLOOR, LEVEL_CAP);
#	if SWE_BRINK_RIM
		const uint rimMask = BrinkRim[id];
		if (excess < 0.0 && (rimMask & ~RIM_BAND) != 0 && (rimMask & RIM_BAND) == 0)
			excess = 0.0;
#	endif
		depth -= excess * saturate((excess > 0.0 ? LEVEL_CAP_EASE : LEVEL_EASE) * DeltaTime);
	} else if (HasWater(map.y)) {
		depth -= min(max(bed + depth - map.y - DRY_LEVEL_CAP, 0.0), depth) * saturate(LEVEL_CAP_EASE * DeltaTime);
	}
#endif

	// Absorbing border: a per-second pull to vanilla growing quadratically toward the edge, so waves fade instead of bouncing
	float edgeWeight = EdgeWeight(logical);
#if SWE_RUNTIME_Q
	// Relaxation zone (Israeli & Orszag 1981), σ_max and width from H1 T7. Its target is the edge's discharge: vanilla depth
	// in uniform flow, or in the near level the far level's state, its speed scaled by Manning's (h / h_far)^{2/3} at equal
	// slope so a fine rock cell never takes a coarse cell's speed
	float edge = saturate(edgeWeight * edgeWeight * SpongeRelax * DeltaTime);
	float targetDepth = vanillaDepth;
	float2 targetVelocity = restVelocity;
	if (NestEnabled > 0.5 && edge > 0.0) {
		const float4 far = SampleNest(NestSurface, worldPos);
		if (far.w > 0.0) {
			const float eta = NestRefZ + far.z;
			const float farDepth = max(eta - map.x, 0.0);  // The far level's bed is the map's
			targetDepth = max(eta - bed, 0.0);
			targetVelocity = SampleNest(NestFlow, worldPos).xy * min(1.0, pow(abs(targetDepth / max(farDepth, WetThreshold)), 2.0 / 3.0));
		}
	}
	velocity = lerp(velocity, targetVelocity, edge);
	depth = lerp(depth, targetDepth, edge);
#else
	float edge = saturate(edgeWeight * edgeWeight * EdgeRelax * DeltaTime);
	velocity = lerp(velocity, restVelocity, edge);
	depth = lerp(depth, vanillaDepth, edge);
#endif

#if SWE_OVERSHOOT_EASE
	// Overshoot reduction (Chentanez & Müller 2010, 2.2): a single cell standing more than OVERSHOOT_EDGE over a neighbour
	// on one side and above the other is a front the explicit step overshot; it is eased toward the mean depth with that
	// neighbour (replaces the swirl dip bound and the climb caps)
	if (depth > WetThreshold && kept) {
		const float eta = bed + depth;
		const int2 axes[2] = { int2(1, 0), int2(0, 1) };
		[unroll] for (int k = 0; k < 2; k++)
		{
			const int2 a = axes[k];
			const float dPrev = LoadDepth(DepthIn, logical - a), dNext = LoadDepth(DepthIn, logical + a);
			const float etaPrev = CellMapIn[LogicalToStorage(clamp(logical - a, 0, int(GridRes) - 1))].x + dPrev;
			const float etaNext = CellMapIn[LogicalToStorage(clamp(logical + a, 0, int(GridRes) - 1))].x + dNext;
			// Toward the mean level with the neighbour (C&M average depths, which on our rocky beds poured a pool's depth onto
			// every rock beside it); only ever lowers the peak
			if (dPrev > WetThreshold && dNext > WetThreshold && eta - etaPrev > OVERSHOOT_EDGE * CellSize && eta > etaNext)
				depth -= OVERSHOOT_EASE * max(0.0, eta - 0.5 * (eta + etaNext));
			if (dPrev > WetThreshold && dNext > WetThreshold && eta - etaNext > OVERSHOOT_EDGE * CellSize && eta > etaPrev)
				depth -= OVERSHOOT_EASE * max(0.0, eta - 0.5 * (eta + etaPrev));
		}
	}
#endif
#if !SWE_FACE_FRICTION
	// Bed friction, implicit so a film never reverses. In the river the rest current already stands for its balance of
	// gravity and friction: only the deviation from it feels the bed. Water on a bed above vanilla's (a rock, a bank) feels
	// it whole, so it runs off as a sheet instead of sliding about or sitting there
	{
		const float h = max(depth, WetThreshold);
		const float friction = GRAVITY_SI * MANNING_N * MANNING_N / pow(abs(h * METRES_PER_UNIT), 1.0 / 3.0);
		const float2 felt = vanillaWet ? velocity - restVelocity : velocity;
		velocity -= felt * (1.0 - 1.0 / (1.0 + friction * length(felt) / h * DeltaTime));
	}
#endif
	DepthOut[id] = max(depth, 0.0);
#if SPONGE_ONLY
	float2 faces = velocity;
#else
	// The rest current stands for the river's slope, which vanilla's flat planes lack: the water is not pulled to it, but
	// only its deviation from it decays (and feels the bed, above), so damping calms waves, not the river
	float2 faces = restVelocity + (velocity - restVelocity) * VelocityDecay;
#endif
#if SWE_WALL_FLUX
	// The west and south faces are this cell's: none carries water into a wall beside it (CellMapIn, last step's)
	if (IsWall(CellMapIn[LogicalToStorage(clamp(logical - int2(1, 0), 0, int(GridRes) - 1))].x))
		faces.x = 0.0;
	if (IsWall(CellMapIn[LogicalToStorage(clamp(logical - int2(0, 1), 0, int(GridRes) - 1))].x))
		faces.y = 0.0;
#	if SWE_FLOWABLE
	// Nor between two bodies
	if (abs(baked.w - BakedLevel(logical - int2(1, 0))) > FALL_LEVEL_MATCH)
		faces.x = 0.0;
	if (abs(baked.w - BakedLevel(logical - int2(0, 1))) > FALL_LEVEL_MATCH)
		faces.y = 0.0;
#	endif
#endif
	VelocityOut[id] = faces;
}
