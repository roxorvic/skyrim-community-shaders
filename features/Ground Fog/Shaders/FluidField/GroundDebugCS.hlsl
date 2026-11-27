// Fluid Field ground fog debug view (D194): every surface coloured by what the fog's ground takes it for (D195: the floor
// under an overhang for surfaces below its top). Green: fog may
// form; red: rock or log; yellow: steep; cyan: water; grey: a surface under the ground's height (a wall's side); magenta: over it (a surface the map missed); blue: no tile
// yet (the loaded landscape there, darker off it). Provisional tiles (their area not settled yet) are striped. Brighter: fog
// lying there, white at Pool Depth.

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FluidField/LandMap.hlsli"

cbuffer GroundDebugCB : register(b0)
{
	int4 SlotTiles[256];  // Per resident slot: xy the tile uploaded there, z 1 once valid
	int2 TileMin;         // The window's south-west tile
	int2 LandCell;        // The land map's centre cell (LandMap.hlsli)
	uint Resolution;      // The fog grid: cells per side, world units a cell, Pool Depth, world cell of logical texel (0, 0)
	float CellSize;
	float PoolDepth;
	uint DrawnCells;  // 5d6: 1 colours the drawn cells (DrawA) over the fog instead
	int2 GridMin;
	float2 Pad;
};

Texture2D<float> DepthTexture : register(t0);
Texture2D<float4> GroundTiles : register(t1);  // x top height, y flags (GroundTiles::Flag), z lower height, w flags
Texture2D<float2> LandMap : register(t2);
Texture2DArray<float4> Column : register(t3);  // Per level: x fog depth, toroidal
Texture2DArray<float4> DrawA : register(t4);   // 5d6: per level, as the march reads it: x floor, y drawn depth
RWTexture2D<float4> MainRW : register(u0);

static const float TEXEL = 8.0;
static const int TILE_TEXELS = 128;
static const int SLOTS = 16;
static const uint FOG_MAY_FORM = 1, ROCK = 2, STEEP = 4, WATER = 8, PROVISIONAL = 16;
/** A surface this close to the ground's height is the ground. */
static const float ON_GROUND = 12.0;

float3 GroundColour(float3 world, uint2 pixel)
{
	const int2 texel = int2(floor(world.xy / TEXEL));
	const int2 tile = texel >> 7;
	const int4 slot = SlotTiles[(tile.y & (SLOTS - 1)) * SLOTS + (tile.x & (SLOTS - 1))];
	// The level under the surface: the floor under an overhang where it lies below the top (D195)
	const float4 both = GroundTiles.Load(int3(texel & (SLOTS * TILE_TEXELS - 1), 0));
	const uint level = both.z > -1e6 && world.z < both.x - ON_GROUND ? 1 : 0;
	const float2 g = level == 1 ? both.zw : both.xy;
	const uint flags = uint(g.y);
	// Off the ground: grey under the map's height, magenta over it (a surface the map missed)
	float3 colour = world.z > g.x + ON_GROUND ? float3(0.85, 0.1, 0.85) : float3(0.45, 0.45, 0.45);
	if (any(tile < TileMin) || any(tile >= TileMin + SLOTS) || slot.z == 0 || any(slot.xy != tile)) {
		float forming, water;
		const float land = LandHeight(LandMap, LandCell, world.xy, forming, water);
		colour = land > LAND_NONE && abs(world.z - land) < 64.0 ? float3(0.15, 0.3, 1.0) : float3(0.05, 0.05, 0.35);
	} else if (g.x < -1e6)
		colour = float3(0.15, 0.3, 1.0);
	else if (flags & ROCK)
		colour = world.z > g.x - 400.0 ? float3(0.9, 0.15, 0.1) : colour;
	else if (abs(world.z - g.x) < ON_GROUND)
		colour = (flags & WATER) ? float3(0.1, 0.8, 0.9) : (flags & STEEP) ? float3(0.95, 0.85, 0.1) :
		                                                                     float3(0.2, 0.8, 0.2);
	// Brighter where fog lies, up to white at Pool Depth
	const int2 cell = int2(floor(world.xy / CellSize));
	if (all(cell >= GridMin) && all(cell < GridMin + int(Resolution)))
		colour = lerp(colour, 1.0, 0.8 * saturate(Column[uint3(uint2(cell) & (Resolution - 1), level)].x / PoolDepth));
	if ((flags & PROVISIONAL) && ((pixel.x + pixel.y) / 6) % 2 == 0)
		colour *= 0.4;
	return colour;
}

/** 5d6: the cell the fog's draw reads at a surface, at the level the march takes there. Green fog (brighter: deeper);
 * magenta drawn under 70% of the sim's depth (a ceiling or an edge holds it); red no vote (rock, a wall, nothing); grey out of
 * the fog's reach; blue outside the grid. */
float3 DrawnColour(float3 world)
{
	const int2 cell = int2(floor(world.xy / CellSize));
	if (any(cell < GridMin) || any(cell >= GridMin + int(Resolution)))
		return float3(0.05, 0.05, 0.35);
	const uint2 texel = uint2(cell) & (Resolution - 1);
	const float4 upper = DrawA[uint3(texel, 0)], lower = DrawA[uint3(texel, 1)];
	const uint level = lower.x > -1e6 && world.z < upper.x - ON_GROUND ? 1 : 0;
	const float4 drawn = level == 1 ? lower : upper;
	if (drawn.x < -1e6)
		return float3(0.9, 0.15, 0.1);
	if (world.z > drawn.x + max(drawn.y * 2.4, ON_GROUND))
		return float3(0.45, 0.45, 0.45);
	const float3 colour = drawn.y < 0.7 * Column[uint3(texel, level)].x ? float3(0.85, 0.1, 0.85) : float3(0.2, 0.8, 0.2);
	return lerp(colour, 1.0, 0.8 * saturate(drawn.y / PoolDepth));
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint2 size = uint2(SharedData::BufferDim.xy);
	const float depth = DepthTexture[dispatchID.xy];
	if (any(dispatchID.xy >= size) || depth >= 1.0)
		return;
	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;
	const float4 positionCS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1));
	const float3 world = FrameBuffer::CameraPosAdjust.xyz + positionCS.xyz / positionCS.w;
	const float4 scene = MainRW[dispatchID.xy];
	const float3 colour = DrawnCells != 0 ? DrawnColour(world) : GroundColour(world, dispatchID.xy);
	MainRW[dispatchID.xy] = float4(lerp(scene.rgb, colour * max(dot(scene.rgb, 0.333), 0.15) * 2.0, 0.6), scene.a);
}
