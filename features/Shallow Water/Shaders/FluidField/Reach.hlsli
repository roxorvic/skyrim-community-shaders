#ifndef FLUIDFIELD_REACH_HLSLI
#define FLUIDFIELD_REACH_HLSLI

// The river network's links and stations (ReachDischarge, swe-physical-v2 B4.1) and their per-station energy slope
// (WaterReachSolveCS).

#include "FluidField/WaterCommon.hlsli"

// Mirrors WaterReach in FF/ReachDischarge.h (32 bytes)
struct Reach
{
	float Discharge;   // m³/s, the link's reconciled Lacey discharge; 0 for a lake or still water
	float Width;       // m, the link's mean wetted width
	float2 Axis;       // Downstream unit direction (world x east, y north)
	float OutletRate;  // Lakes: m³/s leaving the lake uniformly; 0 otherwise
	uint Kind;         // 0 river link, 1 lake, 2 still
	float2 ReachPad;
};

// Mirrors WaterStation in FF/ReachDischarge.h (16 bytes)
struct Station
{
	uint ReachIndex;  // Its link
	float Length;     // m of link it covers; 0: unused slot
	uint Neighbours;  // Upstream station (low 16 bits), downstream (high 16); itself at an end
	float MapTexels;  // Its wet map texels; a level holds (MapSpacing / CellSize)² cells per texel
};

static const uint MAX_REACHES = 256;    // ReachDischarge::MAX_REACHES
static const uint MAX_STATIONS = 4096;  // ReachDischarge::MAX_STATIONS

Texture2D<uint> PlaneMap : register(t12);  // Station per WaterMap texel (0 none), same lattice and wrapping
StructuredBuffer<Reach> Reaches : register(t13);
StructuredBuffer<float4> ReachState : register(t14);  // Per station: S_f, K_s (m³/s), cells counted, lake depth rate (units/s)
StructuredBuffer<Station> Stations : register(t16);

/** @brief The station (0 none) of the WaterMap lattice point nearest a world position. */
uint LoadStation(float2 worldPos)
{
	return PlaneMap[uint2(int2(round(worldPos / MapSpacing)) & int(MapRes - 1))];
}

#endif  // FLUIDFIELD_REACH_HLSLI
