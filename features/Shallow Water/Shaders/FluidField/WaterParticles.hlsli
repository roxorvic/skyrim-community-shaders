#ifndef FLUIDFIELD_WATERPARTICLES_HLSLI
#define FLUIDFIELD_WATERPARTICLES_HLSLI

#include "FluidField/Switches.hlsli"

// Fluid Field water particles: parcels of surface water round the camera. Each rides the near level's flow where that
// has water, and the ground itself (the bed lattice, finer than the level's cells) where it has none: up a rock's face
// as far as its speed carries it, over a low rock as a sheet, through a gap narrower than a cell. Each draws a small
// ripple, drawn out along its travel, into a detail texture the water shader lays on the level's surface.
// Passes: WaterParticlesCS (move), WaterParticleSplatCS (draw), WaterParticleDetailCS (the detail texture).

struct Particle
{
	float2 Position;  // World units
	float2 Velocity;  // World units per second
	float Age;        // Seconds lived; at Life or past it the particle waits to be seeded again
	float Life;
	float Strength;  // Its ripple's height as a share of RippleHeight, signed
	uint Seed;       // Random state
};

cbuffer ParticleCB : register(b0)
{
	int2 GridMin;        // The near level: world cell of its south-west corner,
	uint GridRes;        // cells per side (a power of two)
	float CellSize;      // and world units per cell
	uint BedRes;         // The bed lattice: points per side (a power of two)
	float BedSpacing;    // and world units between them
	float RefZ;          // World height the near level's surface is stored against
	float Gravity;       // World units per second squared
	float2 WindowMin;    // World position of the detail texture's south-west corner
	float DetailTexel;   // World units per detail texel
	uint DetailRes;      // Detail texels per side
	float DeltaTime;     // Seconds this frame
	float RippleHeight;  // World units a ripple of strength 1 stands
	uint ParticleCount;
	uint FallCount;        // Entries in Falls (WaterParticlesCS): the falls' landings and brinks
	float2 PrevWindowMin;  // WindowMin of the detail texture written last frame
	float Time;            // Seconds, wrapping every hour
	uint MapRes;           // The water map: texels per side (a power of two; 0 none)
	float MapSpacing;      // and world units between them
	float3 ParticlePad;
};

Texture2D<float4> SurfaceTex : register(t0);  // The near level's surface: slopes, height - RefZ, coverage
Texture2D<float4> FlowTex : register(t1);     // Its flow: velocity, foam (the sim's turbulence), depth
Texture2D<float4> BedTex : register(t2);      // The bed lattice: height, the point's own lattice coordinates, kind
Texture2D<float4> LandMap : register(t6);     // The water map: R the landscape bed, A 1 where R is known

// A lattice point that ended in the capture's clip plateau (kind 3, inside a solid) takes the landscape bed instead, so a bank or rock
// step is not a ramp up to the plateau
#ifndef SWE_SHEET_LAND
#	define SWE_SHEET_LAND 1
#endif

/** @brief World units of water a particle stands for where the level has none (a sheet on rock). */
static const float SHEET_THICKNESS = 4.5;
/** @brief Depth (world units) from which the level's water carries a particle. */
static const float WET_DEPTH = 1.0;
/** @brief The sums the particles are drawn into are whole numbers (interlocked adds): this many steps to one. */
static const float FIXED = 256.0;
/** @brief One particle in this many is a spill particle: seeded where the flow runs at a low rock, and able to climb it. */
static const uint SPILL_ONE_IN = 4;

bool IsSpill(uint a_index)
{
	return a_index % SPILL_ONE_IN == 0;
}

/** @brief One of the near level's outputs at a world position, bilinear between cell centres; false outside it. */
bool SampleGrid(Texture2D<float4> a_tex, float2 a_world, out float4 a_value)
{
	const float2 p = a_world / CellSize - 0.5;
	const int2 c = int2(floor(p));
	const int2 logical = c - GridMin;
	a_value = 0.0;
	if (any(logical < 0) || any(logical >= int(GridRes) - 1))
		return false;
	const float2 t = p - float2(c);
	const int mask = int(GridRes) - 1;
	a_value = lerp(lerp(a_tex[uint2(c & mask)], a_tex[uint2((c + int2(1, 0)) & mask)], t.x),
		lerp(a_tex[uint2((c + int2(0, 1)) & mask)], a_tex[uint2((c + int2(1, 1)) & mask)], t.x), t.y);
	return true;
}

/** @brief The water's level at a world position (absolute); over the level's dry cells, the level of the water beside them. */
float Level(float2 a_world)
{
	float4 surface;
	SampleGrid(SurfaceTex, a_world, surface);
	return surface.z + RefZ;
}

/** @brief The landscape bed at a world position, bilinear between water-map points; false unless all four are known. */
bool LandBed(float2 a_world, out float a_bed)
{
	a_bed = 0.0;
	if (MapRes == 0)
		return false;
	const float2 p = a_world / MapSpacing;
	const int2 i = int2(floor(p));
	const float2 f = p - float2(i);
	const int mask = int(MapRes) - 1;
	const float4 p00 = LandMap[uint2(i & mask)], p10 = LandMap[uint2((i + int2(1, 0)) & mask)];
	const float4 p01 = LandMap[uint2((i + int2(0, 1)) & mask)], p11 = LandMap[uint2((i + int2(1, 1)) & mask)];
	a_bed = lerp(lerp(p00.x, p10.x, f.x), lerp(p01.x, p11.x, f.x), f.y);
	return min(min(p00.w, p10.w), min(p01.w, p11.w)) > 0.5;
}

/** @brief The bed at a world position, bilinear between lattice points, and the height span of those four points (a bed step); false where one of the four is not known. */
bool FineBed(float2 a_world, out float a_bed, out float a_span)
{
	const float2 p = a_world / BedSpacing - 0.5;
	const int2 f = int2(floor(p));
	const float2 t = p - float2(f);
	const int mask = int(BedRes) - 1;
	float bed[4];
	bool known = true;
	[unroll] for (int k = 0; k < 4; k++)
	{
		const int2 corner = f + int2(k & 1, k >> 1);
		const float4 o = BedTex[uint2(corner & mask)];
		known = known && o.w > 0.5 && all(int2(o.yz) == corner);
		bed[k] = o.x;
#if SWE_SHEET_LAND
		float land;
		if (o.w > (SWE_BED_INSIDE ? 2.5 : 1.5) && LandBed((float2(corner) + 0.5) * BedSpacing, land))
			bed[k] = land;
#endif
	}
	a_bed = lerp(lerp(bed[0], bed[1], t.x), lerp(bed[2], bed[3], t.x), t.y);
	a_span = max(max(bed[0], bed[1]), max(bed[2], bed[3])) - min(min(bed[0], bed[1]), min(bed[2], bed[3]));
	return known;
}

bool FineBed(float2 a_world, out float a_bed)
{
	float span;
	return FineBed(a_world, a_bed, span);
}

/** @brief The surface a particle rides: the water's, or the rock's with a sheet on it where that stands higher. */
float Ground(float2 a_world)
{
	const float level = Level(a_world);
	float bed;
	return FineBed(a_world, bed) ? max(bed + SHEET_THICKNESS, level) : level;
}

uint HashState(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

/** @brief The next random number of a state, 0 to 1. */
float Random(inout uint a_state)
{
	a_state = HashState(a_state + 0x9e3779b9u);
	return float(a_state >> 8) / 16777216.0;
}

#endif  // FLUIDFIELD_WATERPARTICLES_HLSLI
