#ifndef FLUIDFIELD_BEDCAPTURE_HLSLI
#define FLUIDFIELD_BEDCAPTURE_HLSLI

#include "FluidField/Switches.hlsli"

// Bed capture (BedCapture.cpp): the meshes and landscape of a 128-point tile drawn top-down; per sample the nearest
// surface below the local clip (vanilla level + ClipMargin) and the nearest above it, as sortable height keys

cbuffer DrawCB : register(b0)
{
	float4 Row0;  // world = (dot(Row.xyz, local) + Row.w) per axis: the geometry's rotate * scale and translate
	float4 Row1;
	float4 Row2;
	uint DrawFlags;  // DRAW_MIRRORED | DRAW_MESH
	uint3 DrawPad;
};

cbuffer TileCB : register(b1)
{
	float2 TileMin;    // World position of the tile's south-west corner
	float TileSize;    // World units a side
	float ClipMargin;  // World units over the vanilla level the clip sits at
	int2 TileLattice;  // Lattice point of the tile's south-west corner
	float LatticeSpacing;
	uint Supersample;  // Samples a side per lattice point
	uint MapRes;       // WaterMap texels a side (toroidal, lattice point i at i * MapSpacing)
	float MapSpacing;
	uint ObstacleRes;
	uint TilePoints;  // Lattice points a side
};

Texture2D<float4> BedWaterMap : register(t0);  // The near level's WaterMap: R the landscape bed, G the vanilla surface (NO_WATER where none), A 1 where R is known

static const uint DRAW_MIRRORED = 1;
static const uint DRAW_MESH = 2;
static const uint KEY_UP = 1;    // The face's outward normal points up
static const uint KEY_MESH = 2;  // A placed mesh, not landscape
static const uint KEY_NONE_BELOW = 0;
static const uint KEY_NONE_ABOVE = 0xFFFFFFFF;
/** Engine meshes: the right-hand normal is outward; with BedCaptureDraw's mirrored y that is D3D's default front face */
static const bool FRONT_IS_UP = true;
/** A sample under an up-facing face (above the clip, nothing between) is inside a solid: open-bottomed cliffs */
static const bool RULE_ABOVE = true;
static const float NO_WATER = -1.0e8;  // Mirrors WaterCommon.hlsli
/** A surface this far under the landscape bed is a mesh beneath missing land, not a bed (the map's bed is bilinear at 64 units) */
static const float DEEP_BELOW = 96.0;
// A mesh face under the landscape bed is buried in the land: the bed there is the land's (replaces DEEP_BELOW's rejection)
#ifndef SWE_BED_FLOOR
#	define SWE_BED_FLOOR 1
#endif

bool HasWater(float a_level)
{
	return a_level > NO_WATER * 0.5;
}

/** The clip at a world position: the highest vanilla level of the four water-map points round it, plus the margin */
float ClipLevel(float2 a_world)
{
	const int2 i = int2(floor(a_world / MapSpacing));
	const int mask = int(MapRes) - 1;
	float level = NO_WATER;
	[unroll] for (int k = 0; k < 4; k++)
		level = max(level, BedWaterMap[uint2((i + int2(k & 1, k >> 1)) & mask)].y);
	return HasWater(level) ? level + ClipMargin : NO_WATER;
}

/** The map's bed at a world position, bilinear; false unless all four points round it have a known landscape bed */
bool MapBed(float2 a_world, out float a_bed)
{
	const float2 p = a_world / MapSpacing;
	const int2 i = int2(floor(p));
	const float2 f = p - float2(i);
	const int mask = int(MapRes) - 1;
	const float4 p00 = BedWaterMap[uint2(i & mask)], p10 = BedWaterMap[uint2((i + int2(1, 0)) & mask)];
	const float4 p01 = BedWaterMap[uint2((i + int2(0, 1)) & mask)], p11 = BedWaterMap[uint2((i + int2(1, 1)) & mask)];
	a_bed = lerp(lerp(p00.x, p10.x, f.x), lerp(p01.x, p11.x, f.x), f.y);
	return min(min(p00.w, p10.w), min(p01.w, p11.w)) > 0.5;
}

/** A height as a key that sorts as the height does (its two lowest bits replaced by flags) */
uint HeightKey(float a_z, uint a_flags)
{
	const uint u = asuint(a_z);
	return ((u & 0x80000000u) ? ~u : (u | 0x80000000u)) & ~3u | a_flags;
}

float KeyHeight(uint a_key)
{
	return asfloat((a_key & 0x80000000u) ? (a_key & 0x7FFFFFFFu) : ~a_key);
}

/**
 * @brief One sample's bed. Landscape above the clip: its height. A down-facing face over the water's level is a roof: the
 * land's bed under it (SWE_BED_INSIDE). Inside a solid at the clip (the nearest face below faces down, or the nearest above
 * is a mesh facing up): the clip, kind 3; else the nearest surface below it, but a mesh face under the
 * known landscape bed is buried in the land and gives the land's bed (SWE_BED_FLOOR). False where there is no water near or
 * nothing was drawn.
 */
bool ClassifySample(uint a_below, uint a_above, float a_clip, float2 a_world, out float a_height, out uint a_kind)
{
	a_height = 0.0;
	a_kind = 0;
	if (!HasWater(a_clip))
		return false;
	// Landscape is a heightfield: an up-facing face above the clip is the ground itself
	const bool aboveUp = RULE_ABOVE && a_above != KEY_NONE_ABOVE && (a_above & KEY_UP);
	if (aboveUp && !(a_above & KEY_MESH)) {
		a_height = KeyHeight(a_above);
		a_kind = 1;
		return true;
	}
	// shortcut: the map's bed is bilinear at 64 u (+-3.3 u vs the drawn land), so land within that of the clip may read either side; both are dry ground at the water's level, upgrade with an exact landscape key (R9)
	float landBed;
	if (MapBed(a_world, landBed) && landBed > a_clip) {
		a_height = landBed;
		a_kind = 1;
		return true;
	}
#if SWE_BED_FLOOR
	float mapBed;
	if (a_below != KEY_NONE_BELOW && (a_below & KEY_MESH) && MapBed(a_world, mapBed) && KeyHeight(a_below) < mapBed)
		a_below = HeightKey(mapBed, KEY_UP);
	const bool below = a_below != KEY_NONE_BELOW;
#else
	bool below = a_below != KEY_NONE_BELOW;
	float mapBed;
	if (below && MapBed(a_world, mapBed) && KeyHeight(a_below) < mapBed - DEEP_BELOW)
		below = false;
#endif
#if SWE_BED_INSIDE
	float roofBed;
	// shortcut: the bed under a roof is the land's (the capture keeps one face below the clip); a mesh bed under a roof needs a third key, upgrade if shots show wrong beds under docks or arches
	if (below && !(a_below & KEY_UP) && KeyHeight(a_below) > a_clip - ClipMargin && MapBed(a_world, roofBed) && roofBed < KeyHeight(a_below)) {
		a_height = roofBed;
		a_kind = 1;
		return true;
	}
#endif
	const bool inside = aboveUp || (below && !(a_below & KEY_UP));
	if (inside) {
		a_height = a_clip;
		a_kind = SWE_BED_INSIDE ? 3 : 2;
		return true;
	}
	if (!below)
		return false;
	a_height = KeyHeight(a_below);
	a_kind = (a_below & KEY_MESH) ? 2 : 1;
	return true;
}

#if SWE_BED_TWO_PLANE
static const float HI_MARGIN = 64.0;  // The upper plane over the waterline (the falls level match): a solid reaching it is a wall

/** Inside a solid at a plane: the nearest face above faces up, the nearest below faces down, or the landscape is above it */
bool InsideAt(uint a_below, uint a_above, uint a_land, float a_plane)
{
	return (a_above != KEY_NONE_ABOVE && (a_above & KEY_UP)) || (a_below != KEY_NONE_BELOW && !(a_below & KEY_UP)) ||
	       (a_land != KEY_NONE_BELOW && KeyHeight(a_land) > a_plane);
}

/**
 * @brief R9: one sample's bed from its keys at the waterline (lo) and at lo + HI_MARGIN (hi). Solid at both: a wall (kind 3).
 * Solid at lo only: the solid's real top, the nearest surface under hi. Solid at neither (docks, bridges, overhang lips,
 * anything wholly above the water): ignored, the bed is the nearest surface under lo, where a mesh face under the landscape
 * is buried and gives the land's (SWE_BED_FLOOR). False where there is no water near or nothing was drawn.
 */
bool ClassifyTwoPlane(uint a_below, uint a_above, uint a_belowHi, uint a_aboveHi, uint a_land, float a_level, out float a_height, out uint a_kind)
{
	a_height = 0.0;
	a_kind = 0;
	if (!HasWater(a_level))
		return false;
	const float hi = a_level + HI_MARGIN;
	const bool solidLo = InsideAt(a_below, a_above, a_land, a_level);
	if (solidLo && (InsideAt(a_belowHi, a_aboveHi, a_land, hi) || a_belowHi == KEY_NONE_BELOW)) {
		a_height = hi;
		a_kind = SWE_BED_INSIDE ? 3 : 2;
		return true;
	}
	uint bed = solidLo ? a_belowHi : a_below;
#	if SWE_BED_FLOOR
	if (bed != KEY_NONE_BELOW && (bed & KEY_MESH) && a_land != KEY_NONE_BELOW && KeyHeight(bed) < KeyHeight(a_land))
		bed = a_land;
#	endif
	if (bed == KEY_NONE_BELOW)
		return false;
	a_height = KeyHeight(bed);
	a_kind = (bed & KEY_MESH) ? 2 : 1;
	return true;
}
#endif

#endif
