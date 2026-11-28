// Ground fog v3 (D194): heavy fog on a toroidal grid round the player, moved by a virtual-pipe model. Fog flows only from
// a higher fog surface (ground + depth) to a lower one; rocks take fog only from ground above their tops. D195: up to two
// levels a cell (the top surface, and the floor under an overhang or at a ledge's foot), each with its own depth; texture
// arrays hold one slice a level. Shared by the Fog*CS passes.

cbuffer FogCB : register(b0)
{
	int2 GridMin;      // World cell of logical texel (0, 0)
	int2 PrevGridMin;  // Last step's; cells new since then are seeded with the settled field
	float CellSize;    // World units per cell
	float DeltaTime;   // Seconds
	uint Resolution;   // Cells per side, a power of two
	float Gravity;     // Fog's reduced gravity, world units per second squared
	float GroundThickness;
	float PoolDepth;
	float SourceRate;     // Per second, toward Ground Thickness where fog may form
	float EvaporateRate;  // Per second, of the depth over Pool Depth
	float FluxDamping;    // Per second
	float Confinement;    // Vorticity confinement strength
	float HollowGain;     // Settled depth added per unit of hollowness
	uint BedAll;          // 6a: every cell's bed is rebuilt (a reset, another cell size, tile window or land map)
	int4 SlotTiles[256];  // Ground tiles: per resident slot, xy the tile there, z 1 once valid, w 1 if changed since last step
	int2 TileMin;
	int2 LandCell;  // The land map's centre cell (LandMap.hlsli)
	uint HasLand;
	uint MoverCount;
	uint ContactCount;
	float ContactCell;  // World units per contact map texel
	int2 ContactMin;    // Contact map: world texel of texel (0, 0)
	uint ContactResolution;
	float WindX;  // The weather's wind carrying the fog, world units per second
	float WindY;
	float Drift;                           // Ambient drift's speed, world units per second
	float Time;                            // Seconds, for the ambient drift
	float Rain;                            // How hard it rains, 0 to 1: drops strike the top level
	row_major float4x4 OcclusionViewProj;  // The precipitation occlusion map's projection, from the eye (Skylighting's use)
	float3 Eye;
	uint HasOcclusion;
	float4 SlotYouth[64];  // 5g: per resident slot, how new its tile is (GroundYouth.hlsli)
	float4 LandYouth[7];   // 5g: per land map cell, 5 x 5 round LandCell row by row (25 used)
	uint AnyYoung;         // 5g: any youth between 0 and 1
	float WindPhase;       // 5j: the wind's clock (Tree Wind's), for its gusts (WindAt)
	float Storminess;      // 5j: 0 to 1 (Tree Wind's): stronger, more frequent gusts
	float Fogginess;       // 5j: how foggy it is, 0 none to 1 (FogShare.hlsli)
	float WeatherFog;      // 5j: the weather's own share of it
	float SnowShare;       // 5j: snow's receptivity this season (Fogginess::SnowShare); a change rebuilds every bed
	uint HasFlow;          // 5j: Unified Water's flowmap is bound (FogBedCS Stillness)
	uint WaterForms;       // 5j: still water forms its own layer (0 indoors: water stays fogless there for now)
	float4 FlowUV;         // 5j: world xy to the flowmap's uv: times xy, plus zw
	float WindStrip;       // 5l4: the share of the fog the wind's mean speed takes in the open (FogInputsCS)
	float SunDry;          // 5l13: in full sun the fog dries at this times the forming rate (by day; 0 at night and indoors)
	uint HasSunLight;      // 5l13: SunLight is bound
};

/** Bed kinds (FogBed z). */
static const float KIND_GROUND = 0.0, KIND_ROCK = 1.0, KIND_CLOSED = 2.0, KIND_WATER = 3.0;
/** GroundTiles' texels: 8 units, 128 a tile, 8 tiles a side. */
static const float TILE_TEXEL = 8.0;
static const int TILE_SLOTS = 16;
static const uint TILE_MAY_FORM = 1, TILE_ROCK = 2, TILE_STEEP = 4, TILE_WATER = 8;
#include "FluidField/FogShare.hlsli"
#include "FluidField/GroundYouth.hlsli"
/** Floors more than this apart in height are two levels, not one slope. */
static const float LEVEL_STEP = 24.0;
/** Movers' pushes and cuts are summed as fixed point (InterlockedAdd). */
static const float FORCE_SCALE = 256.0;

/** The ambient drift's texture (FogDriftCS): a texel every DRIFT_TEXEL cells, DRIFT_TEXELS a side, toroidal. */
static const int DRIFT_TEXEL = 4;
static const int DRIFT_TEXELS = 128;

/** The stir (FogSwirlCS, 9b): SWIRL_CELLS a side of the sim's cells round the grid's middle, toroidal; the carried offsets
 * (FogCarryCS, 9a) twice as fine over the same window. Both sample at world xy / (CellSize * SWIRL_CELLS), wrapping. */
static const int SWIRL_CELLS = 128;
static const int CARRY_TEXELS = 256;

int2 SwirlMin(int2 gridMin)
{
	return gridMin + int(Resolution / 2) - SWIRL_CELLS / 2;
}

bool InSwirl(int2 cell, int2 gridMin)
{
	const int2 lo = SwirlMin(gridMin);
	return all(cell >= lo) && all(cell < lo + SWIRL_CELLS);
}

/** World drift texel of the drift texture's texel (0, 0) window corner. */
int2 DriftMin()
{
	return GridMin >> 2;
}

/** Toroidal texel of a world cell. */
uint2 TexelOf(int2 cell)
{
	return uint2(cell & int(Resolution - 1));
}

/** World cell held by a texel. */
int2 CellOf(uint2 texel)
{
	return GridMin + ((int2(texel) - GridMin) & int(Resolution - 1));
}

bool InGrid(int2 cell)
{
	return all(cell >= GridMin) && all(cell < GridMin + int(Resolution));
}

/** The ground texels a cell's bed is built from (FogBedCS), inclusive. */
void BedTexels(int2 cell, out int2 t0, out int2 t1)
{
	const float2 lo = float2(cell) * CellSize, hi = lo + CellSize - 0.01;
	t0 = int2(floor(lo / TILE_TEXEL));
	t1 = int2(floor(hi / TILE_TEXEL));
}

/** 6a: whether a cell's bed must be rebuilt this step: new to the grid, or a ground tile under it changed. */
bool BedChanged(int2 cell)
{
	if (BedAll != 0 || any(cell < PrevGridMin) || any(cell >= PrevGridMin + int(Resolution)))
		return true;
	int2 t0, t1;
	BedTexels(cell, t0, t1);
	[loop] for (int y = t0.y >> 7; y <= t1.y >> 7; y++)
	{
		[loop] for (int x = t0.x >> 7; x <= t1.x >> 7; x++)
		{
			if (SlotTiles[(y & (TILE_SLOTS - 1)) * TILE_SLOTS + (x & (TILE_SLOTS - 1))].w != 0)
				return true;
		}
	}
	return false;
}

/** 5j: the wind at a world point: the weather's, swept by Tree Wind's gust fronts (TreeWind.hlsli Sway and its rare
 * pulse, on the same clock and frequencies), GUST_SHARE of its speed either way; zero where there is no wind. */
static const float GUST_SHARE = 0.5;
float2 WindAt(float2 xy)
{
	const float p = dot(xy, float2(0.00177, -0.00049));  // TreeWind: dot(xy, (0.00047, 0.00061)) + dot(xy, (0.0013, -0.0011))
	const float gust = sin(WindPhase * 1.10 + p) + 0.35 * sin(WindPhase * 2.70 + p * 1.7);
	const float side = 0.30 * sin(WindPhase * 1.90 + p * 1.3);
	const float pulse = pow(saturate(sin(WindPhase * 0.23 + dot(xy, float2(0.00031, 0.00027)))), lerp(40.0, 4.0, Storminess));
	const float2 wind = float2(WindX, WindY);
	return (wind * max(1.0 + GUST_SHARE * gust, 0.0) + float2(-wind.y, wind.x) * GUST_SHARE * side) * (1.0 + lerp(0.25, 1.0, Storminess) * pulse);
}

/** Outflow directions, as Flux's channels: east, west, north, south. */
static const int2 DIRECTIONS[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };

/** A moving thing (FluidFieldSim::Mover): a segment with a Gaussian falloff, and the heights it spans. */
struct Mover
{
	float2 From;
	float2 To;
	float Radius;
	float Shove;      // World units per second it shoves the fog aside at its edge
	float2 Velocity;  // Push, world units per second
	float Cut;        // Share of the fog it clears where it passes
	float Bottom;     // Lowest and highest point, world units
	float Top;
	float Pad;
};

#ifdef FOG_BEDS
Texture2DArray<float4> Bed : register(FOG_BEDS);  // Per level: x height, y fog source share, z kind

/** A cell the stir and the drift go round: the top level is rock or closed (a wall indoors). */
bool Solid(int2 cell)
{
	const float kind = Bed[uint3(TexelOf(cell), 0)].z;
	return kind == KIND_ROCK || kind == KIND_CLOSED;
}

/**
 * The level of a neighbouring cell that a level's fog flows into: its floor the nearest at or under this floor (a step up
 * at most), under this level's ceiling (the top's floor, for the lower level); -1 for none. Both sides of a face agree.
 */
int Target(int2 cell, uint level, int2 direction)
{
	const int2 other = cell + direction;
	if (!InGrid(other))
		return -1;
	const float floorHere = Bed[uint3(TexelOf(cell), level)].x;
	const float ceiling = level == 1 ? Bed[uint3(TexelOf(cell), 0)].x - 0.5 * LEVEL_STEP : 1e30;
	int best = -1, lowest = -1;
	float bestFloor = -1e30, lowestFloor = 1e30;
	[unroll] for (uint m = 0; m < 2; m++)
	{
		const float4 bed = Bed[uint3(TexelOf(other), m)];
		if (bed.z == KIND_CLOSED || bed.x >= ceiling)
			continue;
		if (bed.x <= floorHere + LEVEL_STEP && bed.x > bestFloor) {
			best = int(m);
			bestFloor = bed.x;
		}
		if (bed.x < lowestFloor) {
			lowest = int(m);
			lowestFloor = bed.x;
		}
	}
	return best >= 0 ? best : lowest;
}
#endif

#ifdef FOG_TARGETS
Texture2D<uint> Targets : register(FOG_TARGETS);  // 6a: Target per level and direction, baked by FogTargetsCS

/** Target(cell, level, DIRECTIONS[d]), as FogTargetsCS baked it. */
int BakedTarget(int2 cell, uint level, uint d)
{
	return int((Targets[TexelOf(cell)] >> (level * 8 + d * 2)) & 3) - 1;
}

/** 5k4: a level's exposure to the wind (FogTargetsCS Exposure): its tilt is the wind's times it, so a lee keeps its fog; the
 * lower level (under an overhang) is open. */
float ExposureOf(int2 cell, uint level)
{
	return level == 0 ? float(Targets[TexelOf(cell)] >> 24) / 255.0 : 1.0;
}
#endif
