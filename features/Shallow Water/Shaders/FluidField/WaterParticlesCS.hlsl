// Fluid Field water particles, pass 1: move each particle, and seed the ones waiting. Three ways a particle is seeded:
// at a falls' landing (most of them, where there are falls: the falling water is where the pool's unrest comes from);
// where the flow runs at a low rock (the spill particles, which then climb and cross it as a sheet); and anywhere on
// moving water, more the more turbulent it is and the nearer the camera.

#include "FluidField/WaterParticles.hlsli"

// Matches FallCurrent in WaterCommon.hlsli
struct Fall
{
	float2 Position;
	float2 Direction;  // The falls' horizontal direction (unit length), or zero
	float HalfWidth;
	float Strength;
	float Level;  // Its water's surface height
	float Kind;   // 1 a landing, -1 a brink
};
StructuredBuffer<Fall> Falls : register(t5);
RWStructuredBuffer<Particle> Particles : register(u0);

/** @brief Per second a particle afloat takes the flow's velocity. */
static const float DRAG = 4.0;
/** @brief Per second a particle on rock loses its speed. */
static const float ROCK_FRICTION = 1.0;
/** @brief Steepest ground (rise over run) that pulls on a particle: a cliff's face does not fling it. */
static const float MAX_SLOPE = 1.5;
/** @brief World units per second. */
static const float MAX_SPEED = 700.0;
/** @brief World units of rise a particle takes whatever its speed (the lattice's own roughness). */
static const float STEP_UP = 1.5;
/** @brief A spill particle climbs this many times what its speed alone would carry it: the water behind pushes it on. */
static const float SPILL_CLIMB = 4.0;
/** @brief World units above the water's level at which a particle is high and dry, and ends. */
static const float DRY_LIMIT = 45.0;
/** @brief Seconds a particle lives, least and most; one born at a falls lives FALL_LIFE times as long, to carry downstream. */
static const float2 LIFE = float2(2.0, 5.0);
static const float FALL_LIFE = 1.2;
/** @brief Places a waiting particle tries each frame. */
static const int SEED_TRIES = 4;
/** @brief Share of the ordinary particles seeded at the falls' landings, where the window holds any. */
static const float FALL_SHARE = 0.30;
/** @brief World units a landing's seeding reaches out from the falling sheet, and the speed it throws a particle out at. */
static const float FALL_REACH = 120.0;
static const float FALL_THROW = 90.0;
/** @brief Anywhere on water: the chance at rest, what the sim's turbulence adds, and the flow speeds (world units per
 * second) over which speed adds up to SEED_SPEED_SHARE. */
static const float SEED_BASE = 0.14;
static const float SEED_TURBULENCE = 1.5;
static const float2 SEED_SPEEDS = float2(10.0, 120.0);
static const float SEED_SPEED_SHARE = 0.5;
/** @brief A spill particle is seeded on water with a rock top up to SPILL_RISE (world units) over the water, within
 * SPILL_AHEAD lattice points downstream. */
static const float SPILL_RISE = 28.0;
static const int SPILL_AHEAD = 4;

/** @brief World units a particle can rise with the speed it has. */
float CanClimb(float2 a_velocity, bool a_spill)
{
	return dot(a_velocity, a_velocity) / (2.0 * Gravity) * (a_spill ? SPILL_CLIMB : 1.0) + STEP_UP;
}

void Begin(inout Particle p, float2 a_position, float2 a_velocity, float a_lifeScale, float a_vigour)
{
	p.Position = a_position;
	p.Velocity = a_velocity;
	p.Age = 0.0;
	p.Life = lerp(LIFE.x, LIFE.y, Random(p.Seed)) * a_lifeScale;
	const float sign = Random(p.Seed) < 0.5 ? -1.0 : 1.0;
	p.Strength = sign * lerp(0.4, 1.0, Random(p.Seed)) * lerp(0.35, 1.0, saturate(a_vigour));
}

/** @brief A place in the window, more often near its middle (the camera) than at its edge. */
float2 PlaceInWindow(inout uint a_seed)
{
	const float2 v = float2(Random(a_seed), Random(a_seed)) * 2.0 - 1.0;
	const float2 shaped = sign(v) * (v * v);
	return WindowMin + (0.5 + 0.5 * shaped) * DetailTexel * float(DetailRes);
}

bool SeedAtFalls(inout Particle p)
{
	const float2 windowMax = WindowMin + DetailTexel * float(DetailRes);
	const uint start = min(uint(Random(p.Seed) * float(FallCount)), FallCount - 1);
	const uint tries = min(FallCount, 24u);
	Fall fall = (Fall)0;
	bool found = false;
	for (uint k = 0; k < tries && !found; k++) {
		const Fall candidate = Falls[(start + k) % FallCount];
		const float pad = FALL_REACH + candidate.HalfWidth;
		if (candidate.Kind > 0.0 && all(candidate.Position >= WindowMin - pad) && all(candidate.Position <= windowMax + pad)) {
			fall = candidate;
			found = true;
		}
	}
	if (!found)
		return false;
	const float2 across = float2(-fall.Direction.y, fall.Direction.x);
	// Along the falling sheet's foot (a disc for a falls with no direction), and out from it
	const float out_ = Random(p.Seed) * FALL_REACH;
	const float side = (Random(p.Seed) * 2.0 - 1.0) * fall.HalfWidth;
	const float2 at = fall.Position + (dot(fall.Direction, fall.Direction) > 0.5 ? across * side + fall.Direction * out_ : float2(side, (Random(p.Seed) * 2.0 - 1.0) * fall.HalfWidth));
	const float2 inWindow = (at - WindowMin) / (DetailTexel * float(DetailRes));
	float4 flow;
	if (any(inWindow < 0.0) || any(inWindow > 1.0) || !SampleGrid(FlowTex, at, flow) || flow.w <= WET_DEPTH || abs(Level(at) - fall.Level) > 64.0)
		return false;
	Begin(p, at, flow.xy + fall.Direction * FALL_THROW * Random(p.Seed), FALL_LIFE, 1.0);
	return true;
}

bool SeedAtRock(inout Particle p)
{
	const float2 at = PlaceInWindow(p.Seed);
	float4 flow;
	if (!SampleGrid(FlowTex, at, flow) || flow.w <= WET_DEPTH)
		return false;
	const float speed = length(flow.xy);
	if (speed < SEED_SPEEDS.x)
		return false;
	const float level = Level(at);
	[unroll] for (int k = 1; k <= SPILL_AHEAD; k++)
	{
		float bed;
		const float rise = FineBed(at + flow.xy / speed * (k * BedSpacing), bed) ? bed - level : -1.0;
		if (rise > 0.0 && rise < SPILL_RISE) {
			Begin(p, at, flow.xy, 1.0, 1.0);
			return true;
		}
	}
	return false;
}

bool SeedAnywhere(inout Particle p)
{
	const float2 at = PlaceInWindow(p.Seed);
	float4 flow;
	if (!SampleGrid(FlowTex, at, flow) || flow.w <= WET_DEPTH)
		return false;
	const float chance = saturate(SEED_BASE + SEED_TURBULENCE * flow.z + SEED_SPEED_SHARE * smoothstep(SEED_SPEEDS.x, SEED_SPEEDS.y, length(flow.xy)));
	if (Random(p.Seed) > chance)
		return false;
	Begin(p, at, flow.xy, 1.0, chance);
	return true;
}

[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= ParticleCount)
		return;
	Particle p = Particles[id.x];
	const bool spill = IsSpill(id.x);

	if (p.Age < p.Life) {
		float4 flow;
		const bool inGrid = SampleGrid(FlowTex, p.Position, flow);
		const float here = Ground(p.Position);
		const float e = BedSpacing;
		float2 slope = float2(Ground(p.Position + float2(e, 0.0)) - Ground(p.Position - float2(e, 0.0)),
						   Ground(p.Position + float2(0.0, e)) - Ground(p.Position - float2(0.0, e))) /
		               (2.0 * e);
		slope *= min(1.0, MAX_SLOPE / max(length(slope), 1e-3));

		float2 velocity = p.Velocity;
		if (flow.w > WET_DEPTH)
			velocity = lerp(velocity, flow.xy, saturate(DRAG * DeltaTime));
		else
			velocity *= exp(-ROCK_FRICTION * DeltaTime);
		velocity -= Gravity * slope * DeltaTime;
		velocity *= min(1.0, MAX_SPEED / max(length(velocity), 1e-3));

		float2 next = p.Position + velocity * DeltaTime;
		if (Ground(next) - here > CanClimb(velocity, spill)) {
			// A wall: the particle keeps its speed along it, and stops if that leads into the wall too
			const float2 normal = slope / max(length(slope), 1e-3);
			velocity -= normal * max(dot(velocity, normal), 0.0);
			next = p.Position + velocity * DeltaTime;
			if (Ground(next) - here > CanClimb(velocity, spill)) {
				next = p.Position;
				velocity = 0.0;
			}
		}
		p.Position = next;
		p.Velocity = velocity;
		p.Age += DeltaTime;

		const float2 inWindow = (p.Position - WindowMin) / (DetailTexel * float(DetailRes));
		if (!inGrid || any(inWindow < 0.0) || any(inWindow > 1.0) || Ground(p.Position) - Level(p.Position) > DRY_LIMIT)
			p.Age = p.Life;
#if SWE_NO_LEVEL
		// Where the bed tile isn't captured yet Ground is the level, so a particle on a cell without water needs its own end
		float4 surface;
		if (SampleGrid(SurfaceTex, p.Position, surface) && !HasLevel(surface.w))
			p.Age = p.Life;
#endif
	} else {
		[loop] for (int k = 0; k < SEED_TRIES; k++)
		{
			// A spill particle that finds no rock on its last try is an ordinary one this time; if no fall lies in window, fall back to SeedAnywhere
			bool seeded = false;
			if (spill && k < SEED_TRIES - 1) {
				seeded = SeedAtRock(p);
			} else {
				if (FallCount > 0 && Random(p.Seed) < FALL_SHARE)
					seeded = SeedAtFalls(p);
				if (!seeded)
					seeded = SeedAnywhere(p);
			}
			if (seeded)
				break;
		}
	}
	Particles[id.x] = p;
}
