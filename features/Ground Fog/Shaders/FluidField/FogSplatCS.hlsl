// Ground fog v3 (D194): draws this step's movers into the force texture, 64 groups a mover over its own footprint, so
// the cost follows the area moved through rather than the grid. Each mover pushes the fog a little along its motion and
// shoves it out to its sides (a parting trail), and may cut it. D195: into the level it stands in, the one whose floor
// is nearest under its feet; a mover above a level's fog leaves it alone.

#define FOG_BEDS t1
#include "FluidField/FogCommon.hlsli"

StructuredBuffer<Mover> Movers : register(t0);
RWTexture2DArray<int> Force : register(u0);  // Per level, three slices: push x, push y (world units per second), cut

/** Radii past which a mover's falloff is left out. */
static const float REACH = 2.5;
/** Most cells a mover's footprint spans per side (a blast wider than this is clipped). */
static const int MAX_FOOTPRINT = 64;
/** Smallest radius drawn, in cells: finer would alias; widened, its peak drops so its total stays the same (4x2: at
 * 0.75 the legs' pushes piled the fog in ridges a cell or two wide). */
static const float LEAST_RADIUS = 1.5;
/** A mover this far over a level's floor is above its fog. */
static const float ABOVE_FOG = 80.0;
/** 4z6: shedding (Mover.Pad, the CPU's Shed): the side it picks loses up to SHED_SIDE of its shove, never gains (the peak
 * stays); a mover from SHED_KICK_FROM to SHED_KICK_FULL wide (world units) on also gets the shed vortex's sideways kick,
 * SHED_KICK of its shove (narrower, the kick sharpened the fog: lab 4z). A still mover sheds along an axis turning
 * SHED_TURN radians a second. */
static const float SHED_SIDE = 1.0;
static const float SHED_KICK = 1.0;
static const float SHED_KICK_FROM = 96.0;
static const float SHED_KICK_FULL = 110.0;
static const float SHED_TURN = 0.7;

/** 5e4: thread groups a mover (FogSolver::Splat dispatches as many), each one 8 x 8 cell sub-tile of its footprint, a
 * cell a thread: one group looping over the whole footprint waited on itself. */
static const uint SUB_TILES = (MAX_FOOTPRINT / 8) * (MAX_FOOTPRINT / 8);

[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	if (group.x / SUB_TILES >= MoverCount)
		return;
	const Mover m = Movers[group.x / SUB_TILES];
	const float r = max(m.Radius, LEAST_RADIUS * CellSize);
	const float spread = (m.Radius * m.Radius) / (r * r);

	const float2 lo = min(m.From, m.To) - REACH * r;
	const float2 hi = max(m.From, m.To) + REACH * r;
	// Clipped round its middle: an oversized mover still covers where it is
	const int2 middle = int2(floor((m.From + m.To) * 0.5 / CellSize));
	const int2 cellLo = max(max(int2(floor(lo / CellSize)), GridMin), middle - MAX_FOOTPRINT / 2);
	const int2 cellHi = min(min(int2(floor(hi / CellSize)), GridMin + int(Resolution) - 1), middle + MAX_FOOTPRINT / 2 - 1);

	const float speed = length(m.Velocity);
	const float2 heading = speed > 0.0 ? m.Velocity / speed : 0.0;
	const float2 segment = m.To - m.From;
	const float segmentLength2 = max(dot(segment, segment), 1e-6);
	const float turn = Time * SHED_TURN + m.From.x * 0.01;
	const float2 left = speed > 0.0 ? float2(-heading.y, heading.x) : float2(cos(turn), sin(turn));
	const float kick = SHED_KICK * saturate((r - SHED_KICK_FROM) / (SHED_KICK_FULL - SHED_KICK_FROM)) * max(m.Shove, speed) * m.Pad;

	const uint sub = group.x % SUB_TILES;
	const int2 cell = cellLo + int2(sub % (MAX_FOOTPRINT / 8), sub / (MAX_FOOTPRINT / 8)) * 8 + int2(thread.xy);
	if (any(cell > cellHi))
		return;
	const float2 p = (float2(cell) + 0.5) * CellSize;
	const float2 d = p - (m.From + segment * saturate(dot(p - m.From, segment) / segmentLength2));
	const float distance2 = dot(d, d);
	const float g = exp(-distance2 / (r * r));
	if (g < 1e-3)
		return;
	const uint2 s = TexelOf(cell);
	// The level it stands in: the lower one when its feet are under the top's floor
	const float4 top = Bed[uint3(s, 0)], under = Bed[uint3(s, 1)];
	const uint level = under.z != KIND_CLOSED && m.Bottom < top.x - 0.5 * LEVEL_STEP ? 1 : 0;
	const float floorHeight = level == 1 ? under.x : top.x;
	if (m.Bottom > floorHeight + ABOVE_FOG || m.Top < floorHeight)
		return;

	// d/r * exp(-(d/r)^2) peaks at 1/sqrt(2) of the radius; scaled so the peak is the shove. A moving mover parts the fog to
	// its sides (Victor: a parting trail; shoved ahead it piled and lifted in front); a still one (a blast) shoves round
	const float distance = sqrt(distance2);
	const float2 outward = d / max(distance, 1e-3);
	const float2 side = speed > 0.0 ? outward - heading * dot(outward, heading) : outward;
	// 4z6: shedding: one side's shove weakened, the kick across the path
	const float sideGain = 1.0 - 0.5 * SHED_SIDE * abs(m.Pad) + 0.5 * SHED_SIDE * m.Pad * dot(side, left);
	const float2 push = (m.Velocity * g + side * sideGain * m.Shove * 2.33 * (distance / r) * g + left * kick * g) * spread;
	InterlockedAdd(Force[uint3(s, level * 3 + 0)], int(round(push.x * FORCE_SCALE)));
	InterlockedAdd(Force[uint3(s, level * 3 + 1)], int(round(push.y * FORCE_SCALE)));
	if (m.Cut > 0.0)
		InterlockedAdd(Force[uint3(s, level * 3 + 2)], int(round(m.Cut * g * FORCE_SCALE)));
}
