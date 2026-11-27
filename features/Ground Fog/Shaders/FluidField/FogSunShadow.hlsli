#ifndef FLUIDFIELD_FOG_SUN_SHADOW_HLSLI
#define FLUIDFIELD_FOG_SUN_SHADOW_HLSLI
// Fog v3 5c1: the ground fog's shade on the sun's direct light for what stands in or under it, for CS's world shadow
// (ShadowSampling::GetWorldShadow, GROUND_FOG: the Lighting and Grass shaders). From last frame's drawn cells (GroundFogCS
// TOP 3's DrawA, bound by FluidFieldGroundFog's Prepass); nothing bound reads 0: no shade.

namespace GroundFog
{
	Texture2DArray<float4> FogSunCells : register(t104);   // Per cell and level, toroidal by world cell: x floor, y depth
	StructuredBuffer<float4> FogSunGrid : register(t107);  // xy the grid's first world cell, z the cell size (0: none), w Density

	/** The fog's extinction toward the sun, as a share of its own (forward scattering sends much of what it scatters on to
	 * the floor; a look lever), the lowest sun slant counted, levels apart (GroundFogCS LEVEL_STEP) and the edge band, cells. */
	static const float FOG_SUN_SHADING = 0.5;
	static const float FOG_SUN_LOWEST = 0.35;
	static const float FOG_SUN_LEVEL_STEP = 24.0;
	static const float FOG_SUN_EDGE = 24.0;

	/** The sun's share the fog lets through to a world point: the fog over it on its cells' level (bilinear), along the
	 * sun's slant. Points over the fog, a level under a cell's floor or past the grid: 1. */
	float SunTransmittance(float3 positionWS)
	{
		const float4 grid = FogSunGrid[0];
		if (grid.z <= 0.0)
			return 1.0;
		uint size, height, levels;
		FogSunCells.GetDimensions(size, height, levels);
		const float2 c = positionWS.xy / grid.z - 0.5;
		const float2 logical = c - grid.xy;
		const float fromEdge = min(min(logical.x, logical.y), min(float(size) - 1.0 - logical.x, float(size) - 1.0 - logical.y));
		if (fromEdge < 0.0)
			return 1.0;
		const int2 base = int2(floor(c));
		const float2 f = c - float2(base);
		float above = 0.0;
		[unroll] for (uint k = 0; k < 4; k++)
		{
			const int2 offset = int2(k & 1, k >> 1);
			const uint2 texel = uint2(base + offset) & (size - 1);
			const float4 top = FogSunCells.Load(int4(texel, 0, 0)), lower = FogSunCells.Load(int4(texel, 1, 0));
			const float2 cell = positionWS.z < top.x - FOG_SUN_LEVEL_STEP && lower.x > -1.0e6 ? lower.xy : top.xy;
			const float over = positionWS.z < cell.x - FOG_SUN_LEVEL_STEP ? 0.0 : clamp(cell.x + cell.y - positionWS.z, 0.0, cell.y);
			above += over * (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y);
		}
		return exp(-FOG_SUN_SHADING * grid.w * above * saturate(fromEdge / FOG_SUN_EDGE) / max(SharedData::DirLightDirection.z, FOG_SUN_LOWEST));
	}
}

#endif
