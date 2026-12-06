// PBR Water - the deferred surface's material (PBRWater::BakeSurfaceMaterial).
//
// After the stencil pass this pass evaluates the waves, shore train and foam coverage once for every recorded pixel
// (PBRWater::EvaluateSurface), rebuilding each from its record as PBRWaterDeferred::Resolve does, and writes the
// material (Material.hlsli). The lighting pixel shader (Water.hlsl, PBRW_MATERIAL) reads it back and
// holds none of that code, which keeps its register pressure and occupancy in check.
//
// A compute shader has no screen derivatives: the pixel's footprint on the water and the cascades' texture-coordinate
// derivatives come from the rays through the neighbouring pixels met with the horizontal plane of the undisplaced point.
// ============================================================================

#define PBRW_MATERIAL_CS

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#if defined(FLUID_FIELD)
#	include "Common/SharedData.hlsli"
#	include "FluidField/WaterSurface.hlsli"  // Fluid Field's surface, which the waves sit on in its area
#endif
#include "PBRWater/DeferredCommon.hlsli"

#include "PBRWater/Material.hlsli"

cbuffer SurfaceMaterialCB : register(b0)
{
	uint2 Size;  // the record's size (pixels)
	uint Unused;
	float FarDistance;  // camera distance beyond which a tile is shaded at half rate (units; DeferredTilesCS); 0: none is
	uint4 TileList;     // x where DeferredTilesCS's list of every tile with water starts in WaterTiles
};

groupshared uint Nearest;                                                    // asuint of the nearest recorded water's distance in the tile (positive floats order as uints)
groupshared float2 LaceXY[PBRWATER_DEFERRED_TILE * PBRWATER_DEFERRED_TILE];  // each pixel's SurfaceShading::laceXY (x 1e30: no water)

Texture2D<uint> Tags : register(t0);
Texture2D<float4> Waves : register(t1);
Texture2D<float> SceneDepth : register(t2);
StructuredBuffer<uint> WaterTiles : register(t3);  // DeferredTilesCS: x | y << 16 of each tile, one group each
RWTexture2D<uint4> OutA : register(u0);
RWTexture2D<uint2> OutB : register(u1);

/// Whether the stencil pass's grid water is still the nearest at `px` (PBRWaterDeferred::Read).
bool RecordedWater(int2 px, out float depth)
{
	uint tag = Tags.Load(int3(px, 0));
	depth = SceneDepth.Load(int3(px, 0));
	return (tag & 0xFF) != 0 && PBRWaterRecordHolds(tag, depth);
}

/// The scene's step from `p` (the water seen at `px`) to the pixels `offset` either side: the nearer of the two, so a
/// silhouette on one side does not count.
float SurfaceStep(int2 px, int2 offset, float3 p)
{
	float2 size = float2(Size);
	float a = length(PBRWaterUnproject(px + offset + 0.5, SceneDepth.Load(int3(px + offset, 0)), size) - p);
	float b = length(PBRWaterUnproject(px - offset + 0.5, SceneDepth.Load(int3(px - offset, 0)), size) - p);
	return min(a, b);
}

[numthreads(PBRWATER_DEFERRED_TILE, PBRWATER_DEFERRED_TILE, 1)] void main(uint3 local : SV_GroupThreadID, uint3 listed : SV_GroupID, uint gi : SV_GroupIndex) {
	// A group is one of DeferredTilesCS's tiles with water: the nearest water in it decides whether the tile is a distant one.
	uint packed = WaterTiles[TileList.x + listed.x];
	uint2 group = uint2(packed & 0xFFFF, packed >> 16);
	uint2 id = group * PBRWATER_DEFERRED_TILE + local.xy;
	if (gi == 0)
		Nearest = 0x7F7FFFFF;
	GroupMemoryBarrierWithGroupSync();
	int2 px = int2(id.xy);
	float depth = 1.0;
	bool water = all(id.xy < Size) && RecordedWater(px, depth);
	float3 displaced = 0.0;
	if (water) {
		displaced = PBRWaterUnproject(px + 0.5, depth, float2(Size));
		if (FarDistance > 0.0)
			InterlockedMin(Nearest, asuint(length(displaced)));
	}
	GroupMemoryBarrierWithGroupSync();
	PBRWater::SurfaceShading surface = (PBRWater::SurfaceShading)0;
	float footprint = 0.0;
	float span = 1.0;
	[branch] if (water)
	{
		// The half-rate pass shades one pixel of every 2x2 of a distant tile, whose derivatives span two pixels: the
		// footprint the coarser sampling has (the pixel program filters the waves and the foam by it).
		span = FarDistance > 0.0 && asfloat(Nearest) > FarDistance ? 2.0 : 1.0;

		float2 centre = px + 0.5;
		float3 undisplaced = displaced - Waves.Load(int3(px, 0)).xyz;

		// How the undisplaced position changes to the next pixel right and down: the rays through them met with the plane
		// of this point; the pixel's footprint is the longer of the two.
		float3 ray = normalize(PBRWaterUnproject(centre, 1.0, float2(Size)));
		float3 rayX = normalize(PBRWaterUnproject(centre + float2(span, 0.0), 1.0, float2(Size)));
		float3 rayY = normalize(PBRWaterUnproject(centre + float2(0.0, span), 1.0, float2(Size)));
		float3 dx, dy;
		[branch] if (undisplaced.z * ray.z > 0.0 && abs(ray.z) > 0.02)
		{
			float3 onPlane = ray * (undisplaced.z / ray.z);
			dx = rayX * (undisplaced.z / (abs(rayX.z) > 1e-3 ? rayX.z : ray.z)) - onPlane;
			dy = rayY * (undisplaced.z / (abs(rayY.z) > 1e-3 ? rayY.z : ray.z)) - onPlane;
			footprint = max(length(dx.xy), length(dy.xy));
		}
		else
		{
			float scale = length(displaced) / max(abs(ray.z), 0.02);
			dx = (rayX - ray) * scale;
			dy = (rayY - ray) * scale;
			footprint = max(length(dx), length(dy));
		}
		// The plane misjudges a steep face seen head-on, a breaker's front from a low camera: each pixel covers far less
		// water than the grazing plane there, and the foam lace, filtered by it, blurred to a flat white sheet. The
		// surface's own step to the neighbouring pixels caps it (on flat water the two agree), as the forward path's
		// derivatives do.
		int s = int(span);
		footprint = min(footprint, max(SurfaceStep(px, int2(s, 0), displaced), SurfaceStep(px, int2(0, s), displaced)));
		PBRWater::PositionDdx = dx.xy;
		PBRWater::PositionDdy = dy.xy;

		surface = PBRWater::EvaluateSurface(float4(undisplaced, 0.0), footprint);
	}
	LaceXY[gi] = water ? surface.laceXY : float2(1e30, 1e30);
	GroupMemoryBarrierWithGroupSync();
	if (!water)
		return;
	// The lace's own step to the neighbouring pixels in the tile, as the forward path's derivatives of it: the nearer
	// side on each axis (a silhouette on one side does not count), the longer axis; the footprint where neither side has
	// water. Scaled by the span, the sampling's own step.
	float2 laceStep = footprint;
	[unroll] for (uint axis = 0; axis < 2; axis++)
	{
		float nearest = 1e30;
		[unroll] for (int side = -1; side <= 1; side += 2)
		{
			int2 n = int2(local.xy);
			n[axis] += side;
			if (all(n >= 0) && all(n < PBRWATER_DEFERRED_TILE)) {
				float2 other = LaceXY[n.y * PBRWATER_DEFERRED_TILE + n.x];
				if (other.x < 1e29)
					nearest = min(nearest, length(other - surface.laceXY) * span);
			}
		}
		laceStep[axis] = nearest < 1e29 ? nearest : footprint;
	}
	PBRWater::ApplyFoamLace(surface, max(footprint, max(laceStep.x, laceStep.y)));
	uint4 a;
	uint2 b;
	PBRWaterMaterial::Encode(surface, a, b);
	OutA[px] = a;
	OutB[px] = b;
}
