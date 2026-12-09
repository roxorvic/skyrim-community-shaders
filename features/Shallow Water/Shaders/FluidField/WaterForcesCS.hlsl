// Fluid Field water, pass 1: refresh the cell map, carry state over (new and reset cells start as vanilla water), apply
// emitters, the falls' pour and drain, bed friction and the sponge (the relaxation toward vanilla or the far level at the
// grid's and the landscape data's edge). The level is the water's own: nothing caps it.
// When a cell's bed changes under live water (late map data), the surface is kept and depth recomputed so it makes no
// waves; a cell that changes between wet and dry restarts as calm vanilla water.

#include "FluidField/Noise.hlsli"
#include "FluidField/Reach.hlsli"
#include "FluidField/WaterCommon.hlsli"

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
// mean over those cells, so a landing adds only its Q (0: the earlier whole-disc drain and one-sided noise). Each then
// only reaches FOOT_COVER of its foot's radii squared
#ifndef SWE_BRINK_COVERAGE
#	define SWE_BRINK_COVERAGE 1
#endif
#ifndef SWE_IMPACT_NEUTRAL
#	define SWE_IMPACT_NEUTRAL 1
#endif
static const float FOOT_COVER = 4.0;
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
#endif
static const float PI = 3.14159265;
// Share of a landing's Gaussian foot kept ahead of its sheet: 1 - erfc(FOOT_AHEAD) / 2
static const float FOOT_KEPT = 0.76025;
// B6: nothing holds the level; the water keeps what the falls, the brinks and the sponge give and take, and the sim's
// level over vanilla's (the probe's per-link mean) shows where Q or K disagree with the bed (0: no caps; 1: the earlier caps)
#ifndef SWE_LEVEL_EASE
#	define SWE_LEVEL_EASE 0
#endif
#if SWE_LEVEL_EASE
// What stands more than LEVEL_CAP (world units) over vanilla's level, or LEVEL_FLOOR under it, is eased back, LEVEL_EASE of
// it a second (LEVEL_CAP_EASE over the cap). Water on a bank or rock (vanilla dry) is held to DRY_LEVEL_CAP over the vanilla
// level beside it
static const float LEVEL_CAP = 14.0;
static const float LEVEL_FLOOR = 3.0;
static const float LEVEL_EASE = 2.0;
static const float LEVEL_CAP_EASE = 8.0;
static const float DRY_LEVEL_CAP = 24.0;
#endif
// Per second the water inside an actor's body takes its velocity: solid, so the flow parts around it
static const float BODY_PULL = 30.0;

static const float BED_CHANGE_THRESHOLD = 2.0;  // World units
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

/** @brief A landing's impact noise (depth per second) at a position, before its Strength; one-sided in shallow water. */
float ImpactNoise(float2 a_worldPos, float a_depth)
{
	const float hit = ValueNoise(float3(a_worldPos / IMPACT_SCALES.x, SimTime * IMPACT_RATES.x)) + ValueNoise(float3(a_worldPos / IMPACT_SCALES.y + 31.7, SimTime * IMPACT_RATES.y));
	const float force = 1.0 + 0.6 * ValueNoise(float3(a_worldPos / 300.0 - 11.3, SimTime * 0.5));
	const float push = FALL_IMPACT * force * clamp(hit, -1.0, 1.0);
	return push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push;
}

#if SWE_FALL_Q && (SWE_BRINK_COVERAGE || SWE_IMPACT_NEUTRAL)
/**
 * @brief Over the cells round this one that a falls' foot covers (up to FOOT_COVER) and that are vanilla-wet at the falls'
 * level, the sum of the foot's Gaussian and, for a landing, of that weight times its impact noise (on vanilla's depth),
 * a_noiseSum. The cells are the grid's, so every cell of the foot sums the same set.
 */
float FootCoverage(float2 a_worldPos, FallCurrent c, bool a_ahead, out float a_noiseSum)
{
	const float reach = c.Kind > 0.0 ? FALL_FOOT : c.HalfWidth;
	const int span = int(ceil(2.0 * max(max(c.HalfWidth, reach), 1.0) / CellSize));
	float weight = 0.0;
	a_noiseSum = 0.0;
	for (int y = -span; y <= span; y++) {
		for (int x = -span; x <= span; x++) {
			const float2 p = a_worldPos + float2(x, y) * CellSize;
			const float2 d = p - c.Position;
			const float along = dot(d, c.Direction);
			if (a_ahead && along < 0.0)
				continue;
			const float2 across = d - along * c.Direction;
			const float out_ = a_ahead ? along - FOOT_AHEAD * FALL_FOOT : along;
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
			weight += w;
			if (c.Kind > 0.0)
				a_noiseSum += w * ImpactNoise(p, depth);
		}
	}
	return weight;
}
#endif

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
#if SWE_FALL_Q && (SWE_BRINK_COVERAGE || SWE_IMPACT_NEUTRAL)
		if (foot > FOOT_COVER && (c.Kind > 0.0 ? SWE_IMPACT_NEUTRAL : SWE_BRINK_COVERAGE))
			continue;
#endif
		if (c.Kind > 0.0) {
			const float hit = ValueNoise(float3(a_worldPos / IMPACT_SCALES.x, SimTime * IMPACT_RATES.x)) + ValueNoise(float3(a_worldPos / IMPACT_SCALES.y + 31.7, SimTime * IMPACT_RATES.y));
			const float force = 1.0 + 0.6 * ValueNoise(float3(a_worldPos / 300.0 - 11.3, SimTime * 0.5));
			const float push = FALL_IMPACT * force * clamp(hit, -1.0, 1.0);
			const float w = c.Strength * exp(-foot);
#if SWE_FALL_Q
			// Q in units³/s over the foot's Gaussian (its integral π · HalfWidth · FALL_FOOT, the part ahead of the sheet)
			const float rate = FallDischarges[i] / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) /
			                   (PI * max(c.HalfWidth, 1.0) * FALL_FOOT * (ahead ? FOOT_KEPT : 1.0));
#	if SWE_IMPACT_NEUTRAL
			float noiseSum;
			const float covered = FootCoverage(a_worldPos, c, ahead, noiseSum);
			pour += rate + w * (ImpactNoise(a_worldPos, a_depth) - noiseSum / max(covered, 1e-6));
#	else
			pour += rate + w * (push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push);
#	endif
			a_carry += c.Direction * (c.Kind * 100.0) * rate;
			a_carryWeight += rate;
#else
			pour += w * (FALL_POUR + (push < 0.0 ? push * saturate(a_depth / IMPACT_DEEP) : push));
			a_carry += c.Direction * (c.Kind * 100.0 * FALL_CARRY) * w;
			a_carryWeight += w;
#endif
		} else {
#if SWE_FALL_Q
			// Weir over its width 2 · HalfWidth, spread over the brink's disc (integral π HalfWidth²), all in metres
			const float width = 2.0 * max(c.HalfWidth, 1.0) * METRES_PER_UNIT;
			const float q = FallDischarges[i] / width;
			const float criticalDepth = pow(q * q / GRAVITY_SI, 1.0 / 3.0);
			const float head = max(a_eta - (c.Level - 1.5 * criticalDepth / METRES_PER_UNIT), 0.0) * METRES_PER_UNIT;
			const float drain = 0.5443311 * sqrt(GRAVITY_SI) * pow(head, 1.5) * width;  // (2/3)^{3/2} √g H^{3/2} · width, m³/s
#	if SWE_BRINK_COVERAGE
			float unused;
			const float covered = FootCoverage(a_worldPos, c, false, unused);
			pour -= drain / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) / max(covered * CellSize * CellSize, 1.0);
#	else
			pour -= drain / (METRES_PER_UNIT * METRES_PER_UNIT * METRES_PER_UNIT) * exp(-foot) / (PI * max(c.HalfWidth * c.HalfWidth, 1.0));
#	endif
#else
			pour -= FALL_DRAIN * exp(-foot) * max(a_eta - (a_level - BRINK_DROP), 0.0);
#endif
		}
	}
	return pour;
}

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
		DepthOut[id] = 0.0;
		VelocityOut[id] = 0.0;
		return;
	}
#endif
	float2 map = SampleWaterMap(worldPos);
	float bed = map.x;
	float detailBed;
	if (ObstacleRes > 0 && LoadObstacle(worldPos, detailBed))
		bed = detailBed;
	float vanillaDepth = HasWater(map.y) ? max(map.y - bed, 0.0) : 0.0;
	CellMapOut[id] = float2(bed, vanillaDepth);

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

	if (kept) {
		float oldBed = CellMapIn[id].x;
		if (abs(bed - oldBed) > BED_CHANGE_THRESHOLD) {
			bool wasWet = depth > WetThreshold;
			float keptDepth = oldBed + depth - bed;
			if (wasWet && keptDepth > WetThreshold && vanillaWet) {
				depth = keptDepth;
			} else {
				depth = vanillaDepth;
				velocity = restVelocity;
			}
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
	// A lake loses what its outlets beyond the window carry, uniformly: mass-exact against the estimate
	if (reach.Kind == 1)
		depth = max(depth + reachState.w * DeltaTime, 0.0);
#endif

	// The falls pour water onto their landings and take it at their brinks
	if (vanillaWet) {
		float2 fallCarry;
		float fallCarryWeight;
		const float before = depth;
		depth = max(depth + FallPour(worldPos, map.y, bed + depth, depth, fallCarry, fallCarryWeight) * DeltaTime, 0.0);
#if SWE_FALL_Q
		// The poured water's momentum, mixed exactly: v += dm / (m + dm) · (V_in − v)
		const float added = fallCarryWeight * DeltaTime;
		if (added > 0.0)
			velocity += added / max(before + added, 1e-6) * (fallCarry / fallCarryWeight - velocity);
#else
		if (fallCarryWeight > 1e-3)
			velocity = lerp(velocity, fallCarry / fallCarryWeight, saturate(FALL_CARRY_RATE * min(fallCarryWeight, 1.0) * DeltaTime));
#endif
	}

#if !SPONGE_ONLY
	if (kept)
		restVelocity = AlongWalls(logical, restVelocity);
#endif
#if SWE_LEVEL_EASE
	// Water the flow carried onto a bed above vanilla's water (a rock, a bank) leaves by flowing off, or eases off where it
	// stands over DRY_LEVEL_CAP above the vanilla level beside it
	if (vanillaWet) {
		const float over = depth - vanillaDepth;
		const float excess = over - clamp(over, -LEVEL_FLOOR, LEVEL_CAP);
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
			const float eta = RefZ + far.z;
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
	VelocityOut[id] = velocity;
#else
	// The rest current stands for the river's slope, which vanilla's flat planes lack: the water is not pulled to it, but
	// only its deviation from it decays (and feels the bed, above), so damping calms waves, not the river
	VelocityOut[id] = restVelocity + (velocity - restVelocity) * VelocityDecay;
#endif
}
