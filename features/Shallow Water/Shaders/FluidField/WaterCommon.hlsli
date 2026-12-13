#ifndef FLUIDFIELD_WATERCOMMON_HLSLI
#define FLUIDFIELD_WATERCOMMON_HLSLI

// Fluid Field shallow water: shared constants, map sampling and staggered-grid helpers.
// State lives on the wind's toroidal grid (Common.hlsli):
//   Depth    R32F:  water depth above the bed at the cell centre
//   Velocity RG32F: staggered; R is u on the cell's west face, G is v on its south face
//   CellMap  RG32F: per-cell bed height and vanilla depth, refreshed every step from WaterMap
// WaterMap: coarse, world-aligned, toroidal, built on the CPU at MapSpacing: R bed height, G vanilla surface height
// (NO_WATER where none), B river flow scale. ObstacleMap: the bed lattice, as fine as the near level's cells or finer (ObstacleSpacing): R bed height,
// GB the texel's own lattice coordinates (to reject stale wrapped texels), A kind (0 none, 1 landscape, 2 mesh, 3 inside a solid: a wall at the clip).

#include "FluidField/Common.hlsli"
#include "FluidField/Switches.hlsli"

// A/B switches (swe-physical-v2 §3): the old path stays under 0
// The river driven by its discharge (B4: ReachDischarge, the reach passes, Forces' body force and boundary flow)
#ifndef SWE_RUNTIME_Q
#	define SWE_RUNTIME_Q 1
#endif
// Bed friction per face on the full velocity (WaterVelocityCS); the slope-driven river needs it, so it follows SWE_RUNTIME_Q
#ifndef SWE_FACE_FRICTION
#	define SWE_FACE_FRICTION SWE_RUNTIME_Q
#endif

cbuffer WaterCB : register(b1)
{
	float Gravity;          // World units per second squared
	float MaxDepth;         // Transport depth cap: keeps waves shallow and the step stable
	float MaxSpeed;         // Face velocity clamp, world units per second
	float WetThreshold;     // Depth below which a cell counts as dry
	float2 Current;         // Background current, world units per second
	uint MapRes;            // WaterMap texels per side, a power of two
	float MapSpacing;       // World units between WaterMap texels
	float EdgeWidth;        // Texels over which the grid edge blends back to vanilla
	float EdgeRelax;        // Per-step blend toward vanilla at the very edge
	uint ObstacleRes;       // ObstacleMap texels per side, a power of two (0: no detail)
	float ObstacleSpacing;  // World units between ObstacleMap texels
	float RiverSpeed;       // World units per second at full flowmap strength
	uint FlowmapEnabled;    // RiverFlowmap is bound and replaces Current
	float2 FlowmapCells;    // Flowmap size in cells
	int2 FlowmapOffset;     // Added to a cell's coordinates to get its flowmap tile
	float SimTime;          // Seconds simulated since the last reset
	float FoamStrength;     // Scales how much foam the foam pass makes (0: none)
	float FoamMax;          // Most foam a cell holds
	int2 SeedGridMin;       // World cell of the foam-seeding level's texel (0, 0)
	uint SeedRes;           // Its texels per side (0: no seed)
	float SeedCellSize;     // Its world units per texel
	uint FallCurrentCount;  // Entries in FallCurrents (WaterForcesCS.hlsl)
	float RefZ;             // World height the surface output's height is stored against (WaterOutputCS)
	float NoiseHeight;      // World units the slow-water noise would stand at full strength (0: none; WaterOutputCS)
	float NoiseStill;       // Share of it where the surface stands still (its depth changing by NoiseStillRate or less)
	float NoiseLively;      // Share of it where the surface is lively (NoiseLivelyRate or more)
	float NoiseStillRate;   // World units per second the water's depth changes by
	float NoiseLivelyRate;
#if SWE_RUNTIME_Q
	float2 DataMin;  // World box of the landscape data (B4.6): outside it a wall, near its edge the sponge
	float2 DataMax;
	uint ReachCount;    // Reaches uploaded (ReachDischarge)
	float NestEnabled;  // 1: the near level's sponge targets the far level's state (WaterForcesCS)
	float SpongeWidth;  // Texels of the absorbing layer, from the grid's or the data's edge (H1 T7)
	float SpongeRelax;  // Its per-second pull at the very edge (quadratic ramp inward)
#else
	float4 NoisePad;
#endif
#if SWE_FALL_BANK
	float4 FallCover;  // World box (min xy, max zw) of the far cells the near level covers: the near level's for the falls
	float FallUnit;    // World units² per falls counter unit (times FALL_SCALE): a near cell's area
	float3 FallPad;
#endif
};

static const float NO_WATER = -1.0e8;

// A falls' landing (it pours water in) or brink (the water leaves over it)
struct FallCurrent
{
	float2 Position;   // World units
	float2 Direction;  // The falls' horizontal direction (unit length), or zero
	float HalfWidth;   // World units, across its direction
	float Strength;    // Scales a landing's pour: the falls' size and the Falls Push setting
	float Level;       // Its water's surface height
	float Kind;        // Above zero a landing: the horizontal speed its water arrives at, in hundreds of world units a second; -1 a brink
};
StructuredBuffer<FallCurrent> FallCurrents : register(t11);
// Water whose surface is further than this from a falls' water level is another pool or river: left alone
static const float FALL_LEVEL_MATCH = 64.0;

// Bed friction (Manning, Chow 1959 §5): a rate g n² |u| / h^(4/3) in 1/s. g n² / h_m^(1/3) is dimensionless and |u| / h
// unit-free, so only the depth's cube root needs metres. n: a rocky mountain stream (s/m^1/3)
static const float MANNING_N = 0.032;
static const float GRAVITY_SI = 9.81;
static const float METRES_PER_UNIT = 0.01428;
float ManningRate(float a_speed, float a_depth)
{
	const float h = max(a_depth, WetThreshold);
	return GRAVITY_SI * MANNING_N * MANNING_N / pow(abs(h * METRES_PER_UNIT), 1.0 / 3.0) * a_speed / h;
}

Texture2D<float4> WaterMap : register(t4);
Texture2D<float4> ObstacleMap : register(t5);
// Unified Water's world flowmap: 64 texels per cell, southern tile row last. RG * 2 - 1 is the flow in world axes
// (east, north), its length the strength; A an intensity mask; B unused.
Texture2D<float4> RiverFlowmap : register(t6);

static const float FLOWMAP_TEXELS_PER_CELL = 64.0;
static const float WORLD_UNITS_PER_CELL = 4096.0;

float2 LoadRiverFlow(int2 texel)
{
	int2 size = int2(FlowmapCells * FLOWMAP_TEXELS_PER_CELL);
	float4 c = RiverFlowmap[uint2(clamp(texel, 0, size - 1))];
	return (c.xy * 2.0 - 1.0) * c.w;
}

/** @brief The river's flow at a world position, world units per second, bilinear between flowmap texels. */
float2 SampleRiverFlow(float2 worldPos)
{
	float2 cells = worldPos / WORLD_UNITS_PER_CELL + float2(FlowmapOffset);
	// Columns run east from the west edge; rows run south from the north edge
	float2 texel = float2(cells.x, FlowmapCells.y - cells.y) * FLOWMAP_TEXELS_PER_CELL - 0.5;
	int2 t0 = int2(floor(texel));
	float2 f = texel - float2(t0);
	float2 flow = lerp(lerp(LoadRiverFlow(t0), LoadRiverFlow(t0 + int2(1, 0)), f.x),
		lerp(LoadRiverFlow(t0 + int2(0, 1)), LoadRiverFlow(t0 + int2(1, 1)), f.x), f.y);
	return flow * RiverSpeed;
}

/** @brief Downstream direction (B4.4): the flowmap's where it has one, else the reach's axis (ReachDischarge). */
float2 RiverDirection(float2 worldPos, float2 a_axis)
{
	const float2 flow = FlowmapEnabled != 0 ? SampleRiverFlow(worldPos) : 0.0;
	return dot(flow, flow) > 1e-6 * RiverSpeed * RiverSpeed ? normalize(flow) : a_axis;
}

/** @brief Manning's uniform flow U = h^{2/3} √S / n (Chow 1959 §5) at a depth in world units, in world units per second. */
float NormalSpeed(float a_depth, float a_slope)
{
	return pow(abs(a_depth * METRES_PER_UNIT), 2.0 / 3.0) * sqrt(max(a_slope, 0.0)) / MANNING_N / METRES_PER_UNIT;
}

/** @brief The bed a wall (kind 3 cell, outside the data box) reads. */
#if SWE_WALL_FLUX
static const float WALL_BED = 1.0e6;
bool IsWall(float a_bed)
{
	return a_bed >= 0.5 * WALL_BED;
}
#endif

#if SWE_FLOWABLE
// WaterBedBakeCS's output: bed, the map's bed, vanilla's surface, the body level (NO_WATER: not flowable)
Texture2D<float4> BedBake : register(t19);
float BakedLevel(int2 a_logical)
{
	return BedBake[LogicalToStorage(clamp(a_logical, 0, int(GridRes) - 1))].w;
}
#endif

/** @brief One point of the bed lattice; false where it holds none (or another place's, wrapped). */
bool LoadObstaclePoint(int2 a_point, out float a_bed, out bool a_wall)
{
	const float4 o = ObstacleMap[uint2(a_point & int(ObstacleRes - 1))];
	a_bed = o.x;
	a_wall = SWE_BED_INSIDE && o.w > 2.5;
	return o.w > 0.5 && all(int2(o.yz) == a_point);
}

/**
 * @brief The bed of the cell at a world position (its centre) from the bed lattice (the landscape as drawn and the placed
 * meshes on it), where it has one. The lattice's points sit at (i + 0.5) * ObstacleSpacing and may be finer than the
 * cells: the bed is their mean within 1.5 points of the centre, tent-weighted. Cells of one point each are lightly
 * smoothed by it (point by point, every pebble and triangle edge stood as a dent or a ledge in still water); cells of
 * two points a side take the mean of their own four, so a rock a cell across still stands.
 */
bool LoadObstacle(float2 worldPos, out float bed)
{
	static const float REACH = 1.5;
	const float2 centre = worldPos / ObstacleSpacing - 0.5;
	bed = 0.0;
	float nearest;
	bool wall;
	if (!LoadObstaclePoint(int2(round(centre)), nearest, wall))
		return false;
	// Inside a solid (kind 3): the cell is a wall; such points never raise a water cell's bed toward the clip. Its top is
	// unknown (the clip is the capture's, not the solid's), so with SWE_INSIDE_WALL no level tops it, like the data box's wall
	if (wall) {
		bed = SWE_INSIDE_WALL ? 1.0e6 : nearest;
		return true;
	}
	const int2 first = int2(floor(centre)) - 1;
	float sum = 0.0, weight = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const int2 at = first + int2(x, y);
			const float2 d = abs(float2(at) - centre);
			const float w = max(0.0, 1.0 - d.x / REACH) * max(0.0, 1.0 - d.y / REACH);
			float value;
			if (w > 0.0 && LoadObstaclePoint(at, value, wall) && !wall) {
				sum += w * value;
				weight += w;
			}
		}
	}
	bed = weight > 0.0 ? sum / weight : nearest;
	return true;
}

float2 LoadMapLattice(int2 lattice)
{
	return WaterMap[uint2(lattice & int(MapRes - 1))].xy;
}

/** @brief How much the water at a world position flows with the river current (from its water type), bilinear. */
float SampleRiverFlowScale(float2 worldPos)
{
	float2 f = worldPos / MapSpacing;
	int2 i = int2(floor(f));
	float2 t = f - float2(i);
	int mask = int(MapRes - 1);
	float s00 = WaterMap[uint2(i & mask)].z;
	float s10 = WaterMap[uint2((i + int2(1, 0)) & mask)].z;
	float s01 = WaterMap[uint2((i + int2(0, 1)) & mask)].z;
	float s11 = WaterMap[uint2((i + int2(1, 1)) & mask)].z;
	return lerp(lerp(s00, s10, t.x), lerp(s01, s11, t.x), t.y);
}

bool HasWater(float surface)
{
	return surface > NO_WATER * 0.5;
}

/** @brief Vanilla's water level near a world position (the mean of the water map's points with water around it), or NO_WATER. */
float NearbyVanillaLevel(float2 worldPos)
{
	int2 i = int2(floor(worldPos / MapSpacing));
	float sum = 0.0, count = 0.0;
	[unroll] for (int y = -1; y <= 2; y++)
	{
		[unroll] for (int x = -1; x <= 2; x++)
		{
			float level = LoadMapLattice(i + int2(x, y)).y;
			if (HasWater(level)) {
				sum += level;
				count += 1.0;
			}
		}
	}
	return count > 0.0 ? sum / count : NO_WATER;
}

/** @brief Bed and vanilla surface at a world position. The surface is interpolated only where all four corners have water. */
float2 SampleWaterMap(float2 worldPos)
{
	float2 f = worldPos / MapSpacing;
	float2 b = floor(f);
	float2 t = f - b;
	int2 i = int2(b);

	float2 m00 = LoadMapLattice(i);
	float2 m10 = LoadMapLattice(i + int2(1, 0));
	float2 m01 = LoadMapLattice(i + int2(0, 1));
	float2 m11 = LoadMapLattice(i + int2(1, 1));

	float bed = lerp(lerp(m00.x, m10.x, t.x), lerp(m01.x, m11.x, t.x), t.y);

	float surface;
	if (HasWater(m00.y) && HasWater(m10.y) && HasWater(m01.y) && HasWater(m11.y))
		surface = lerp(lerp(m00.y, m10.y, t.x), lerp(m01.y, m11.y, t.x), t.y);
	else
		surface = max(max(m00.y, m10.y), max(m01.y, m11.y));

	return float2(bed, surface);
}

float2 CellWorldPos(int2 logical)
{
	return (float2(GridMin + logical) + 0.5) * CellSize;
}

#if SWE_RUNTIME_Q
/** @brief Sponge weight: 1 at the grid's or the landscape data's edge, whichever is nearer, 0 from SpongeWidth texels in. */
float EdgeWeight(int2 logical)
{
	const int2 fromEdge = min(logical, int(GridRes) - 1 - logical);
	const float grid = saturate(1.0 - float(min(fromEdge.x, fromEdge.y)) / max(SpongeWidth, 1.0));
	const float2 worldPos = CellWorldPos(logical);
	const float2 inside = min(worldPos - DataMin, DataMax - worldPos);
	return max(grid, saturate(1.0 - min(inside.x, inside.y) / (max(SpongeWidth, 1.0) * CellSize)));
}
#else
/** @brief Grid edge weight: 1 at the edge, 0 from EdgeWidth texels in. */
float EdgeWeight(int2 logical)
{
	int2 fromEdge = min(logical, int(GridRes) - 1 - logical);
	return saturate(1.0 - float(min(fromEdge.x, fromEdge.y)) / max(EdgeWidth, 1.0));
}
#endif

float LoadDepth(Texture2D<float> tex, int2 logical)
{
	return tex[LogicalToStorage(clamp(logical, 0, int(GridRes) - 1))];
}

float FluxDepth(float d)
{
	return min(d, MaxDepth);
}

/** @brief Share of a cell's outgoing fluxes it can pay this step without going negative (1 when it can pay all). */
float OutflowScale(Texture2D<float> depth, Texture2D<float2> velocity, int2 c)
{
	const float d = LoadDepth(depth, c);
	const float2 here = LoadClamped(velocity, c);
	const float uE = LoadClamped(velocity, c + int2(1, 0)).x, vN = LoadClamped(velocity, c + int2(0, 1)).y;
	const float out_ = (max(-here.x, 0.0) + max(uE, 0.0) + max(-here.y, 0.0) + max(vN, 0.0)) * FluxDepth(d);
	return out_ > 0.0 ? min(1.0, d * CellSize / (out_ * DeltaTime)) : 1.0;
}

#if SWE_EDDY_VISCOSITY
// B8: Lilly's Smagorinsky constant, and the von Karman constant of Elder's bed-generated part
static const float SMAGORINSKY_CS = 0.17;
static const float KARMAN = 0.41;

/** @brief A cell's turbulence estimate. strain 1/s, nu world units^2/s (Advect's), uStar / eps / vPrime in SI (m/s, m^2/s^3, m/s). */
struct Turbulence
{
	float strain;  // |S| = sqrt(2 S_ij S_ij) from the staggered faces
	float nu;      // Smagorinsky (C_s dx)^2 |S| + Elder (kappa / 6) u* h
	float uStar;   // Manning's u* = sqrt(g) n |u| / h^(1/6) from the cell's own speed
	float eps;     // nu_s |S|^2 + g n^2 |u|^3 / h^(4/3): shear and bed production
	float vPrime;  // max(0.85 u*, sqrt(nu_s |S|)): the turbulent velocity
};

/** @brief The cell-centred velocity (mean of its two faces). A wall or dry neighbour reads the velocity texture as is. */
float2 CellVelocity(Texture2D<float2> a_velocity, int2 c)
{
	return 0.5 * (LoadClamped(a_velocity, c) + float2(LoadClamped(a_velocity, c + int2(1, 0)).x, LoadClamped(a_velocity, c + int2(0, 1)).y));
}

Turbulence CellTurbulence(Texture2D<float2> a_velocity, Texture2D<float> a_depth, int2 c)
{
	const float2 uc = CellVelocity(a_velocity, c);
	const float dudx = LoadClamped(a_velocity, c + int2(1, 0)).x - LoadClamped(a_velocity, c).x;
	const float dvdy = LoadClamped(a_velocity, c + int2(0, 1)).y - LoadClamped(a_velocity, c).y;
	const float dudy = 0.5 * (CellVelocity(a_velocity, c + int2(0, 1)).x - CellVelocity(a_velocity, c - int2(0, 1)).x);
	const float dvdx = 0.5 * (CellVelocity(a_velocity, c + int2(1, 0)).y - CellVelocity(a_velocity, c - int2(1, 0)).y);
	Turbulence t;
	t.strain = sqrt(2.0 * (dudx * dudx + dvdy * dvdy) + (dudy + dvdx) * (dudy + dvdx)) / CellSize;

	const float h = max(LoadDepth(a_depth, c), WetThreshold);
	const float hMetres = h * METRES_PER_UNIT, speed = length(uc) * METRES_PER_UNIT;
	t.uStar = sqrt(GRAVITY_SI) * MANNING_N * speed / pow(abs(hMetres), 1.0 / 6.0);
	const float nuSmag = SMAGORINSKY_CS * SMAGORINSKY_CS * CellSize * CellSize * t.strain;
	t.nu = nuSmag + KARMAN / 6.0 * t.uStar / METRES_PER_UNIT * h;
	const float nuSmagSI = nuSmag * METRES_PER_UNIT * METRES_PER_UNIT;
	t.eps = nuSmagSI * t.strain * t.strain + GRAVITY_SI * MANNING_N * MANNING_N * speed * speed * speed / pow(abs(hMetres), 4.0 / 3.0);
	t.vPrime = max(0.85 * t.uStar, sqrt(nuSmagSI * t.strain));
	return t;
}
#endif

/** @brief Mass flux of velocity v through the face between cell behind and cell ahead: scaled by its upwind cell's outflow share (identical from both sides: conservative). */
float MassFlux(Texture2D<float> depth, Texture2D<float2> velocity, float v, int2 behind, int2 ahead)
{
	const int2 up = v > 0.0 ? behind : ahead;
	const float f = v * FluxDepth(LoadDepth(depth, up));
#if SWE_OUTFLOW_LIMIT
	return f * OutflowScale(depth, velocity, up);
#else
	return f;
#endif
}

/** @brief The mass flux through the west face of cell c (x), and through its south face (y), from the velocity textures' own face values. */
float MassFluxX(Texture2D<float> depth, Texture2D<float2> velocity, int2 c)
{
	return MassFlux(depth, velocity, LoadClamped(velocity, c).x, c - int2(1, 0), c);
}

float MassFluxY(Texture2D<float> depth, Texture2D<float2> velocity, int2 c)
{
	return MassFlux(depth, velocity, LoadClamped(velocity, c).y, c - int2(0, 1), c);
}

/** @brief Catmull-Rom weights for the four samples around fractional position t. */
float4 CatmullRomWeights(float t)
{
	float t2 = t * t;
	float t3 = t2 * t;
	return 0.5 * float4(-t3 + 2.0 * t2 - t, 3.0 * t3 - 5.0 * t2 + 2.0, -3.0 * t3 + 4.0 * t2 + t, t3 - t2);
}

/** @brief One velocity component, Catmull-Rom sampled and clamped to the four nearest (no overshoot); keeps eddies longer than bilinear. */
float SampleFace(Texture2D<float2> velocity, float2 f, uint component)
{
	float2 b = floor(f);
	float2 t = f - b;
	int2 i = int2(b);
	float4 wx = CatmullRomWeights(t.x);
	float4 wy = CatmullRomWeights(t.y);
	float result = 0.0;
	float lo = 1.0e30;
	float hi = -1.0e30;
	[unroll] for (int y = 0; y < 4; y++)
	{
		float row = 0.0;
		[unroll] for (int x = 0; x < 4; x++)
		{
			float value = LoadClamped(velocity, i + int2(x - 1, y - 1))[component];
			row += value * wx[x];
			if ((x == 1 || x == 2) && (y == 1 || y == 2)) {
				lo = min(lo, value);
				hi = max(hi, value);
			}
		}
		result += row * wy[y];
	}
	return clamp(result, lo, hi);
}

/** @brief Staggered u (west faces) sampled at a logical position in texel units. u of texel i sits at (i, j + 0.5). */
float SampleU(Texture2D<float2> velocity, float2 position)
{
	return SampleFace(velocity, position - float2(0.0, 0.5), 0);
}

/** @brief Staggered v (south faces) sampled at a logical position in texel units. v of texel j sits at (i + 0.5, j). */
float SampleV(Texture2D<float2> velocity, float2 position)
{
	return SampleFace(velocity, position - float2(0.5, 0.0), 1);
}

/** @brief Water body level at a world position over ground `bed`: the lowest of the 4 map corners with bed < level + 64, else the highest (as WaterSurfaces::SelectBody). */
float BodyLevel(float2 worldPos, float bed)
{
	int2 i = int2(floor(worldPos / MapSpacing));
	float lowest = NO_WATER, highest = NO_WATER;
	[unroll] for (int k = 0; k < 4; k++)
	{
		float level = LoadMapLattice(i + int2(k & 1, k >> 1)).y;
		if (!HasWater(level))
			continue;
		highest = max(highest, level);
		if (bed < level + 64.0 && (!HasWater(lowest) || level < lowest))
			lowest = level;
	}
	return HasWater(lowest) ? lowest : highest;
}

#endif  // FLUIDFIELD_WATERCOMMON_HLSLI
