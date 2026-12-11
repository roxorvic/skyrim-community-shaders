#include "FluidField/BedCapture.hlsli"

RWTexture2D<uint> Below : register(u0);
RWTexture2D<uint> Above : register(u1);
#if SWE_BED_TWO_PLANE
RWTexture2D<uint> BelowHi : register(u4);  // The keys round the upper plane (waterline + HI_MARGIN)
RWTexture2D<uint> AboveHi : register(u5);
RWTexture2D<uint> Land : register(u6);  // The landscape's key (its highest fragment)
#endif

struct VSOut
{
	float4 position: SV_Position;
	float3 world: WORLD;
};

VSOut VSMain(float3 a_local : POSITION)
{
	VSOut o;
	o.world = float3(dot(Row0.xyz, a_local) + Row0.w, dot(Row1.xyz, a_local) + Row1.w, dot(Row2.xyz, a_local) + Row2.w);
	const float2 uv = (o.world.xy - TileMin) / TileSize;
	// Row 0 is the tile's south edge (rows run with world y); this mirrors the image, so up-facing triangles are clockwise
	o.position = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.5, 1.0);
	return o;
}

void PSMain(VSOut a_in, bool a_front : SV_IsFrontFace)
{
	const float clip = ClipLevel(a_in.world.xy);
	if (!HasWater(clip))
		return;
	const bool up = (a_front != ((DrawFlags & DRAW_MIRRORED) != 0)) == FRONT_IS_UP;
	const uint key = HeightKey(a_in.world.z, (up ? KEY_UP : 0) | ((DrawFlags & DRAW_MESH) ? KEY_MESH : 0));
	const uint2 p = uint2(a_in.position.xy);
#if SWE_BED_TWO_PLANE
	const float level = clip - ClipMargin;
	if (a_in.world.z <= level)
		InterlockedMax(Below[p], key);
	else
		InterlockedMin(Above[p], key);
	if (a_in.world.z <= level + HI_MARGIN)
		InterlockedMax(BelowHi[p], key);
	else
		InterlockedMin(AboveHi[p], key);
	if (!(DrawFlags & DRAW_MESH))
		InterlockedMax(Land[p], key);
#else
	if (a_in.world.z <= clip)
		InterlockedMax(Below[p], key);
	else
		InterlockedMin(Above[p], key);
#endif
}
