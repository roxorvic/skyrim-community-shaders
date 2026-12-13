// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#if defined(HORIZON_FIX)
#	include "Common/HorizonFix.hlsli"
#endif

#if defined(UNDERWATERMASK)

#	if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
};
#	endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};

#	ifdef VSHADER

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	float z = min(1, 1e-4 * max(0, input.Position.z - 70000)) * 0.5 + input.Position.z;
	vsout.Position = float4(input.Position.xy, z, 1);

	return vsout;
}
#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#	ifdef PSHADER
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	psout.Color = 1;

	return psout;
}
#	endif

#else

#	include "Common/FrameBuffer.hlsli"
#	include "Common/MotionBlur.hlsli"
#	include "Common/Permutation.hlsli"
#	include "Common/Random.hlsli"
#	include "Common/Shading.hlsli"
#	include "Common/ColorManagement.hlsli"
#	include "Common/BRDF.hlsli"
#	include "Common/LightDisk.hlsli"
#	include "Common/Game.hlsli"

#	define WATER

#	if defined(SPECULAR) || defined(UNDERWATER)
// WADING is undefined in pixel builds (read from the descriptor): `defined(WADING)` there is always false.
#		define WADING_RT
#		if defined(PSHADER)
#			undef WADING
#		endif
#	endif
// The vertex program's wading permutation: its own define, or in the pixel stage (the deferred surface runs the vertex
// program there) the descriptor's flag.
#	if defined(PBR_WATER)
// PBR Water disables the wading mesh: no wading work in the vertex program.
#		define PBRW_VS_WADING false
#	elif defined(WADING)
#		define PBRW_VS_WADING true
#	elif defined(PSHADER) && defined(WADING_RT)
#		define PBRW_VS_WADING ((Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Wading) != 0)
#	else
#		define PBRW_VS_WADING false
#	endif

#	include "Common/SharedData.hlsli"

// The water simulation (Shallow Water) shows on PBR Water only, and not on LOD water
#	if defined(FLUID_FIELD) && (defined(LOD) || !defined(PBR_WATER))
#		undef FLUID_FIELD
#	endif

// PBR Water's deferred surface (PBRWater::RestoreDraw): the grids' surface and point light passes draw screen tiles
// instead of triangles, and every pixel the stencil pass recorded runs the vertex program and the shading once
// (PBRWater/Deferred.hlsli), so small triangles do not shade their pixels several times over.
#	if defined(PBR_WATER) && defined(SPECULAR) && defined(PSHADER)
#		define PBRW_DEFERRED
#	endif
// The deferred surface's lighting program (descriptor flag DeferredMaterial, bound by PBRWater::DrawDeferredSurface):
// the waves, shore train and foam coverage are read from SurfaceMaterialCS's material (PBRWater/Material.hlsli) instead
// of evaluated here. Rivers (FLOWMAP) and the debug views keep the inline evaluation.
#	if defined(PBRW_MATERIAL) && (!defined(PBRW_DEFERRED) || defined(FLOWMAP) || defined(PBRW_DEBUG))
#		undef PBRW_MATERIAL
#	endif

#	if defined(VSHADER) || defined(PBRW_DEFERRED)
struct VS_INPUT
{
#		if defined(SPECULAR) || defined(UNDERWATER) || defined(STENCIL) || defined(SIMPLE)
	float4 Position: POSITION0;
#			if defined(NORMAL_TEXCOORD)
	float2 TexCoord0: TEXCOORD0;
#			endif
#			if defined(VC)
	float4 Color: COLOR0;
#			endif
#		endif

#		if defined(LOD)
	float4 Position: POSITION0;
#			if defined(VC)
	float4 Color: COLOR0;
#			endif
#		endif
};
#	endif

struct VS_OUTPUT
{
#	if defined(SPECULAR) || defined(UNDERWATER)
	float4 HPosition: SV_POSITION0;
#		if !defined(UNIFIED_WATER)
	float4 FogParam: COLOR0;
#		endif
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
#		if defined(WADING_RT) || defined(WADING) || (defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS))) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)) || ((defined(SPECULAR) && NUM_SPECULAR_LIGHTS == 0) && defined(FLOWMAP) /*!defined(NORMAL_TEXCOORD) && !defined(BLEND_NORMALS) && !defined(VC)*/)
	float4 TexCoord3: TEXCOORD3;
#		endif
#		if defined(FLOWMAP)
	nointerpolation float2 TexCoord4: TEXCOORD4;
#		endif
#		if NUM_SPECULAR_LIGHTS == 0
	float4 MPosition: TEXCOORD5;
#		endif
#	endif

#	if defined(SIMPLE)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
	float4 TexCoord2: TEXCOORD2;
	float4 MPosition: TEXCOORD5;
#	endif

#	if defined(LOD)
	float4 HPosition: SV_POSITION0;
	float4 FogParam: COLOR0;
	float4 WPosition: TEXCOORD0;
	float4 TexCoord1: TEXCOORD1;
#	endif

#	if defined(STENCIL)
	float4 HPosition: SV_POSITION0;
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
#		if defined(PBR_WATER)
	// What the deferred surface reads back per pixel (PBRWater/Deferred.hlsli): the grids' vertices only.
	float3 DeferredWave: TEXCOORD9;   // the waves' displacement (units)
	float2 DeferredUV: TEXCOORD10;    // the mesh's texture coordinate
	float DeferredAlpha: TEXCOORD11;  // the mesh's vertex colour alpha
#		endif
#	endif

	float4 NormalsScale: TEXCOORD8;

#	if defined(PBR_WATER) && !defined(STENCIL)
	float4 WaveParam: TEXCOORD9;      // xyz undisplaced camera-relative position, w 1 on a river's mesh
	float2 SurfaceNoise: TEXCOORD10;  // x sediment patches (TurbidityPatches), y unused
#		if defined(PBRW_DEBUG)
	float3 Barycentric: TEXCOORD11;
#		endif
#	endif
#	if defined(PBR_WATER)
	float4 ShoreState: TEXCOORD12;  // x share of the surf simulation, y the shore train's share, z the waves without it (units above the still water), w still water level (camera-relative z; DisplaceSurface)
#	endif
};

#	if defined(PBR_WATER)
#		if defined(FLUID_FIELD)
#			include "FluidField/WaterSurface.hlsli"
#		endif
#		include "PBRWater/PBRWater.hlsli"
// Draws that may be a projected grid's (PBRWater/ProjectedGrid.h). LOD water never is: it is far away and flat.
#		if defined(SPECULAR) || defined(UNDERWATER) || defined(SIMPLE) || defined(STENCIL)
#			define PBRW_TESSELLATION
#		endif
#		define PBR_WATER_SPACING PBRWater::Draw0.x
// The stencil and colour passes must rasterise identical depth: forbid reassociation.
#		define PBRW_PRECISE precise
#	else
#		define PBR_WATER_SPACING 0.0
#		define PBRW_PRECISE
#	endif

#	if defined(VSHADER) || defined(PBRW_DEFERRED)

// The deferred surface runs the vertex program per pixel: the pixel stage gets the draw's vertex constants as well
// (PBRWater::RestoreDraw binds them at b8-b10), under names of their own beside the pixel stage's.
#		if defined(VSHADER)
#			define PBRW_VS_CBUFFER(name, vsSlot, psSlot) cbuffer name : register(vsSlot)
#		else
#			define PBRW_VS_CBUFFER(name, vsSlot, psSlot) cbuffer VS##name : register(psSlot)
#		endif

PBRW_VS_CBUFFER(PerTechnique, b0, b8)
{
	float4 QPosAdjust : packoffset(c0);
};

PBRW_VS_CBUFFER(PerMaterial, b1, b9)
{
	float4 VSFogParam : packoffset(c0);
	float4 VSFogNearColor : packoffset(c1);
	float4 VSFogFarColor : packoffset(c2);
	float4 NormalsScroll0 : packoffset(c3);
	float4 NormalsScroll1 : packoffset(c4);
	float4 NormalsScale : packoffset(c5);
};

PBRW_VS_CBUFFER(PerGeometry, b2, b10)
{
	row_major float4x4 World : packoffset(c0);
	row_major float4x4 PreviousWorld : packoffset(c4);
	row_major float4x4 WorldViewProj : packoffset(c8);
	float3 ObjectUV : packoffset(c12);
	float4 CellTexCoordOffset : packoffset(c13);
};

#		if defined(PBR_WATER) && defined(STENCIL) && defined(VSHADER)
// Unified Water's far tiles in one instanced draw (PBRWater::FlushStencilInstances, Tess0.x = 5): each instance's
// absolute translate (xyz) and uniform scale (w). The tiles are one unrotated mesh beyond the waves' reach (flat).
StructuredBuffer<float4> PBRWStencilInstances : register(t103);
#		endif

#		if defined(PBR_WATER) && defined(VSHADER)
// The engine's meshes' draws (PBRWater::SetupDraw, RiverLattice): x 1 on a river's mesh (rivers keep their meshes, at the
// sea's level too), y 0 the mesh's own vertices, < 0 culled, > 0 its lattice's cuts a side, z then the
// draw's first triangle in RiverTriangles.
cbuffer PBRWaterRiverDraw : register(b8)
{
	float4 PBRWRiver;
};
#		endif

#		if defined(PBR_WATER)
#			include "PBRWater/VertexWaves.hlsli"

/// Inverse of the linear (rotation/scale) part of a world matrix: maps world offsets to model space.
float3x3 InverseLinear(float4x4 m)
{
	float3x3 a = (float3x3)m;
	float3 c0 = cross(a[1], a[2]);
	float3 c1 = cross(a[2], a[0]);
	float3 c2 = cross(a[0], a[1]);
	float det = dot(a[0], c0);
	return transpose(float3x3(c0, c1, c2)) / det;
}
#		endif

/**
 * The water vertex program after the waves: everything but their evaluation. Runs with the waves just evaluated
 * (WaterVertex) or as the projected grid evaluated them for this frame (CachedVertexFrom), so both produce the
 * same attributes.
 */
#		if defined(PBR_WATER)
VS_OUTPUT WaterVertexWith(VS_INPUT input, PBRWater::VertexWaves waves)
#		else
VS_OUTPUT WaterVertexWith(VS_INPUT input)
#		endif
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	vsout.NormalsScale = NormalsScale;

	PBRW_PRECISE float4 inputPosition = float4(input.Position.xyz, 1.0);
	PBRW_PRECISE float4 previousInputPosition = inputPosition;
	PBRW_PRECISE float4 scrollWorldPos = mul(World, inputPosition);

#		if defined(PBR_WATER)
	{
		float3x3 worldToModel = InverseLinear(World);
		previousInputPosition.xyz += mul(worldToModel, waves.surface.previous);
		inputPosition.xyz += mul(worldToModel, waves.surface.current);
		vsout.ShoreState = waves.surface.shore;
#			if !defined(STENCIL)
		vsout.WaveParam = float4(scrollWorldPos.xyz, waves.river);
#				if defined(PSHADER)
		// The deferred surface's vertex program: the stencil pass recorded the noise (Deferred.hlsli).
		vsout.SurfaceNoise = 0.0;
#				else
		float2 absXY = scrollWorldPos.xy + FrameBuffer::CameraPosAdjust.xy;
		vsout.SurfaceNoise = PBRWater::SurfaceNoise(absXY);
#				endif
#				if defined(PBRW_DEBUG)
		vsout.Barycentric = 1.0 / 3.0;
#				endif
#			endif
	}
#		endif

	PBRW_PRECISE float4 worldPos = mul(World, inputPosition);
	PBRW_PRECISE float4 worldViewPos = mul(WorldViewProj, inputPosition);

	float heightMult = min((1.0 / 10000.0) * max(worldViewPos.z - 70000, 0), 1);

	vsout.HPosition.xy = worldViewPos.xy;
	vsout.HPosition.z = heightMult * 0.5 + worldViewPos.z;
	vsout.HPosition.w = worldViewPos.w;

#		if defined(HORIZON_FIX)
	vsout.HPosition.z = min(vsout.HPosition.z, vsout.HPosition.w * HorizonFix::FoldedDepth);
#		endif

#		if defined(STENCIL)
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = mul(PreviousWorld, previousInputPosition);
#			if defined(PBR_WATER)
	vsout.DeferredWave = waves.surface.current;
	vsout.DeferredUV = 0.0;
	vsout.DeferredAlpha = 1.0;
#			endif
#		else

#			if !defined(UNIFIED_WATER)
	float fogDistanceFactor = min(VSFogFarColor.w, pow(saturate(length(worldViewPos.xyz) * VSFogParam.y - VSFogParam.x), NormalsScale.w));
	vsout.FogParam.xyz = lerp(ColorManagement::SRGBToWorking(VSFogNearColor.xyz), ColorManagement::SRGBToWorking(VSFogFarColor.xyz), fogDistanceFactor);
	vsout.FogParam.w = fogDistanceFactor;
#			endif

	vsout.WPosition.xyz = worldPos.xyz;
	vsout.WPosition.w = length(worldPos.xyz);

#			if defined(LOD)
	float4 posAdjust =
		ObjectUV.x ? 0.0 : (QPosAdjust.xyxy + scrollWorldPos.xyxy) / NormalsScale.xxyy;

	vsout.TexCoord1.xyzw = NormalsScroll0 + posAdjust;
#			else
#				if !defined(SPECULAR) || (NUM_SPECULAR_LIGHTS == 0)
	vsout.MPosition.xyzw = inputPosition.xyzw;
#				endif

	float2 posAdjust = scrollWorldPos.xy + QPosAdjust.xy;

	float2 scrollAdjust1 = posAdjust / NormalsScale.xx;
	float2 scrollAdjust2 = posAdjust / NormalsScale.yy;
	float2 scrollAdjust3 = posAdjust / NormalsScale.zz;

#				if defined(UNIFIED_WATER) && defined(NORMAL_TEXCOORD)
	float2 cellShift = float2(floor(ObjectUV.z * 0.5), floor((ObjectUV.z - 1.0) * 0.5));
	float2 scaledUV = input.TexCoord0.xy * ObjectUV.z - cellShift;
#				endif

#				if !(defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS) || defined(DEPTH) || NUM_SPECULAR_LIGHTS == 0))
#					if defined(NORMAL_TEXCOORD)
	float3 normalsScale = 0.001 * NormalsScale.xyz;
	if (ObjectUV.x) {
		scrollAdjust1 = input.TexCoord0.xy / normalsScale.xx;
		scrollAdjust2 = input.TexCoord0.xy / normalsScale.yy;
		scrollAdjust3 = input.TexCoord0.xy / normalsScale.zz;
	}
#					else
	if (ObjectUV.x) {
		scrollAdjust1 = 0.0;
		scrollAdjust2 = 0.0;
		scrollAdjust3 = 0.0;
	}
#					endif
#				endif

	vsout.TexCoord1 = 0.0;
	vsout.TexCoord2 = 0.0;
#				if defined(WADING_RT)
	vsout.TexCoord3 = 0.0;
#				endif
#				if defined(FLOWMAP)
#					if !(((defined(SPECULAR) || NUM_SPECULAR_LIGHTS == 0) || (defined(UNDERWATER) && defined(REFRACTIONS))) && !defined(NORMAL_TEXCOORD))
#						if defined(BLEND_NORMALS)
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
#						else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = 0.0;
	vsout.TexCoord2.xy = 0.0;
#						endif
#					endif
#					if !defined(NORMAL_TEXCOORD)
	vsout.TexCoord3 = 0.0;
#					else
	if (PBRW_VS_WADING) {
#						if defined(UNIFIED_WATER)
		float2 wadingUV = (input.TexCoord0.xy - 0.5f) * 0.5f;
		vsout.TexCoord2.zw = (CellTexCoordOffset.xy + wadingUV) / ObjectUV.xy;
		vsout.TexCoord3.xy = CellTexCoordOffset.zw + wadingUV;
#						else
		vsout.TexCoord2.zw = ((-0.5 + input.TexCoord0.xy) * 0.1 + CellTexCoordOffset.xy) +
		                     float2(CellTexCoordOffset.z, -CellTexCoordOffset.w + ObjectUV.x) / ObjectUV.xx;
		vsout.TexCoord3.xy = -0.25 + (input.TexCoord0.xy * 0.5 + ObjectUV.yz);
#						endif
		vsout.TexCoord3.zw = input.TexCoord0.xy;
	}
#						if (defined(REFRACTIONS) || NUM_SPECULAR_LIGHTS == 0 || defined(BLEND_NORMALS))
	else {
#							if defined(UNIFIED_WATER)
		float2 dims = float2(ObjectUV.x, ObjectUV.y);
		vsout.TexCoord2.zw = (CellTexCoordOffset.xy + scaledUV) / dims;
		vsout.TexCoord3.xy = CellTexCoordOffset.zw + scaledUV;
		vsout.TexCoord3.zw = scaledUV;
#							else
		vsout.TexCoord2.zw = (CellTexCoordOffset.xy + input.TexCoord0.xy) / ObjectUV.xx;
		vsout.TexCoord3.xy = CellTexCoordOffset.zw + input.TexCoord0.xy;
		vsout.TexCoord3.zw = input.TexCoord0.xy;
#							endif
	}
#						endif
#					endif
	vsout.TexCoord4 = ObjectUV.xy;
#				else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
	vsout.TexCoord2.z = worldViewPos.w;
	vsout.TexCoord2.w = 0;
#					if defined(VERTEX_ALPHA_DEPTH) && defined(VC)
	const bool alphaDepth = true;
#					else
	const bool alphaDepth = false;
#					endif
#					if defined(WADING_RT) || defined(WADING) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC))
	if (PBRW_VS_WADING || alphaDepth) {
		vsout.TexCoord3 = 0.0;
#						if defined(NORMAL_TEXCOORD)
#							if !defined(BLEND_NORMALS) && !defined(VERTEX_ALPHA_DEPTH)
		vsout.TexCoord3.xy = input.TexCoord0;
#							else
		if (PBRW_VS_WADING)
			vsout.TexCoord3.xy = input.TexCoord0;
#							endif
#						endif
#						if defined(VERTEX_ALPHA_DEPTH) && defined(VC)
		vsout.TexCoord3.z = input.Color.w;
#						endif
	}
#					endif
#				endif
#			endif
#		endif

	return vsout;
}

#		if defined(VSHADER)
/**
 * The complete water vertex program: the waves at this vertex, then the rest (WaterVertexWith).
 * @param spacing local vertex spacing in world units (for wave Nyquist filtering)
 */
VS_OUTPUT WaterVertex(VS_INPUT input, float spacing)
{
#			if defined(PBR_WATER)
	PBRW_PRECISE float4 scrollWorldPos = mul(World, float4(input.Position.xyz, 1.0));
#				if defined(STENCIL)
	return WaterVertexWith(input, PBRWater::EvaluateVertexWaves(scrollWorldPos.xyz, PBRWRiver.x, spacing, true));
#				else
	return WaterVertexWith(input, PBRWater::EvaluateVertexWaves(scrollWorldPos.xyz, PBRWRiver.x, spacing, false));
#				endif
#			else
	return WaterVertexWith(input);
#			endif
}
#		endif

#	endif  // VSHADER || PBRW_DEFERRED

#	if defined(VSHADER)
#		if defined(PBR_WATER) && defined(PBRW_TESSELLATION)
#			include "PBRWater/ComputeTessellation.hlsli"

// The projected grid's vertices this frame (ProjectedGrid::Draw binds its cells' or its patches').
StructuredBuffer<PBRWaterTess::Vertex> TessellatedVertices : register(t109);

/// A vertex whose waves a compute pass evaluated this frame (`t.position` in the draw's model space): only the cheap rest of
/// the program runs.
VS_OUTPUT CachedVertexFrom(PBRWaterTess::Vertex t)
{
	VS_INPUT v = (VS_INPUT)0;
	v.Position = float4(t.position, 1.0);
#			if defined(NORMAL_TEXCOORD)
	v.TexCoord0 = float2(t.texCoordX, t.texCoordY);
#			endif
#			if defined(VC)
	v.Color = float4(f16tof32(t.color.x), f16tof32(t.color.x >> 16), f16tof32(t.color.y), f16tof32(t.color.y >> 16));
#			endif
	PBRWater::VertexWaves waves;
	waves.surface.current = t.current;
	waves.surface.previous = t.previous;
	waves.surface.shore = t.shore;
	waves.river = t.river;
	VS_OUTPUT vsout = WaterVertexWith(v, waves);
#			if defined(STENCIL)
	// Whatever the stencil pass's own permutation reads of the mesh: the surface's may read more.
	vsout.DeferredUV = float2(t.texCoordX, t.texCoordY);
	vsout.DeferredAlpha = f16tof32(t.color.y >> 16);
#			endif
	return vsout;
}

#			include "PBRWater/ProjectedGrid.hlsli"

/// A projected grid's vertex (ProjectedGrid binds them in TessellatedVertices' slot): its camera-relative position brought
/// into this draw's model space, as the deferred surface does (Deferred.hlsli).
VS_OUTPUT GridVertexFrom(PBRWaterTess::Vertex t)
{
	float3 worldOrigin = float3(World[0].w, World[1].w, World[2].w);
	t.position = mul(InverseLinear(World), t.position - worldOrigin);
	t.river = 0.0;  // the grid's vertices carry the ground's height above them there (ProjectedGridCS Evaluate)
	return CachedVertexFrom(t);
}

/// Tess0.x 6: a vertex of the grid's cells, drawn indexed (ProjectedGridCS FlagCS writes each cell's indices; a cell drawn
/// as a breaker's patch instead, or one no water shows in, is degenerate there).
VS_OUTPUT GridWaterVertex(uint vertexID)
{
	return GridVertexFrom(TessellatedVertices[vertexID]);
}

/// A corner of a river mesh's triangle (PBRWater/RiverLattice.cpp GpuCorner), model space.
struct RiverCorner
{
	float3 position;
	float2 uv;
	uint color;  // RGBA8
};
StructuredBuffer<RiverCorner> RiverCorners : register(t108);
StructuredBuffer<uint> RiverTriangles : register(t106);  // the mesh's triangles by level this frame (RiverLattice::Sort)

/// The longest a river lattice's edge stands on screen (pixels): RiverLatticeCells grid cells (PBRWaterDraws.cpp).
float RiverLatticePixels()
{
	return 2.0 * PBRWater::Tess0.y;
}

/// The cuts of the edge from `a` to `b` (camera-relative): its length on screen over RiverLatticePixels, at most `n`.
/// Symmetric in its ends, so both triangles sharing the edge cut it alike.
float RiverEdgeCuts(float3 a, float3 b, float n)
{
	float3 m = 0.5 * (a + b);
	float3 e = b - a;
	float d2 = max(dot(m, m), 1.0);
	float along = dot(e, m);
	float across = sqrt(max(dot(e, e) - along * along / d2, 0.0));
	return clamp(ceil(across * PBRWater::Tess0.w / (sqrt(d2) * RiverLatticePixels())), 1.0, n);
}

/// The corner weights of lattice point `q` of `n` along the edge from corner `ia` to `ib`, snapped to the edge's own cuts.
/// Counted from the edge's lower end (x, then y) in whole lattice steps, so both triangles sharing it land on the same
/// points.
float3 RiverEdgePoint(uint ia, uint ib, uint q, uint n, float3 world[3])
{
	float3 a = world[ia];
	float3 b = world[ib];
	bool swap = b.x < a.x || (b.x == a.x && b.y < a.y);
	uint from = swap ? n - q : q;
	uint cuts = (uint)RiverEdgeCuts(a, b, (float)n);
	float s = (float)((2 * from * cuts + n) / (2 * n)) / (float)cuts;  // rounded to the nearest cut
	uint lower = swap ? ib : ia;
	uint upper = swap ? ia : ib;
	return float3(lower == 0, lower == 1, lower == 2) * (1.0 - s) + float3(upper == 0, upper == 1, upper == 2) * s;
}

/// PBRWRiver.y > 0: vertex `vertexID` of the lattice of PBRWRiver.y cuts a side on the river triangle RiverTriangles lists
/// at PBRWRiver.z + `instanceID` (PBRWater/RiverLattice.h: one draw a level). Rows j of n + 1 - j points; each edge's points
/// snap to the edge's own cuts, which are at most the level of either triangle sharing it.
VS_OUTPUT RiverLatticeVertex(uint vertexID, uint instanceID)
{
	uint n = (uint)PBRWRiver.y;
	uint source = RiverTriangles[(uint)PBRWRiver.z + instanceID];
	RiverCorner c[3];
	float3 world[3];
	[unroll] for (uint v = 0; v < 3; v++)
	{
		c[v] = RiverCorners[source * 3 + v];
		world[v] = mul(World, float4(c[v].position, 1.0)).xyz;
	}
	uint i = vertexID;
	uint j = 0;
	[loop] while (j < n && i > n - j)
	{
		i -= n + 1 - j;
		j++;
	}
	uint k = n - i - j;  // corner 0's share, in cuts
	float3 w;
	if (j == 0 && i > 0 && i < n)
		w = RiverEdgePoint(0, 1, i, n, world);
	else if (i == 0 && j > 0 && j < n)
		w = RiverEdgePoint(0, 2, j, n, world);
	else if (k == 0 && i > 0 && j > 0)
		w = RiverEdgePoint(1, 2, j, n, world);
	else
		w = float3(k, i, j) / (float)n;  // a corner or the interior

	VS_INPUT input = (VS_INPUT)0;
	input.Position = float4(w.x * c[0].position + w.y * c[1].position + w.z * c[2].position, 1.0);
#			if defined(NORMAL_TEXCOORD)
	input.TexCoord0 = w.x * c[0].uv + w.y * c[1].uv + w.z * c[2].uv;
#			endif
#			if defined(VC)
	float4 colors[3];
	[unroll] for (uint q = 0; q < 3; q++)
		colors[q] = float4(c[q].color & 0xFF, (c[q].color >> 8) & 0xFF, (c[q].color >> 16) & 0xFF, c[q].color >> 24) / 255.0;
	input.Color = w.x * colors[0] + w.y * colors[1] + w.z * colors[2];
#			endif
	// The waves filtered to the lattice's spacing there: a function of the position alone, so the vertices triangles share
	// agree. Along the view the edges are cut by their length on screen, which the grazing angle shortens.
	float3 p = mul(World, input.Position).xyz;
	float d = max(length(p), 1.0);
	float spacing = RiverLatticePixels() * d / max(PBRWater::Tess0.w, 1e-3) / max(abs(p.z) / d, 0.05);
	return WaterVertex(input, spacing);
}

#			if defined(SPECULAR)
#				include "PBRWater/Deferred.hlsli"
#			endif

VS_OUTPUT main(VS_INPUT input, uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	// Tess0.x 6: a projected grid's cells (PBRWater/ProjectedGrid.cpp).
	[branch] if (PBRWater::GridDraw())
	{
		return GridWaterVertex(vertexID);
	}
#			if defined(STENCIL)
	// Tess0.x 5: one of Unified Water's far tiles, drawn instanced (PBRWater::FlushStencilInstances).
	[branch] if (abs(PBRWater::Tess0.x - 5.0) < 0.5)
	{
		float4 instance = PBRWStencilInstances[instanceID];
		float3 local = input.Position.xyz * instance.w;
		VS_OUTPUT o = (VS_OUTPUT)0;
		o.NormalsScale = NormalsScale;
		o.WorldPosition = float4(local + instance.xyz - FrameBuffer::CameraPosAdjust.xyz, 1.0);
		o.PreviousWorldPosition = float4(local + instance.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0);
		float4 clip = mul(FrameBuffer::CameraViewProj, o.WorldPosition);
		// As WaterVertexWith: the far water pushed back past 70000 units, and Horizon Fix's fold.
		float heightMult = min((1.0 / 10000.0) * max(clip.z - 70000, 0), 1);
		o.HPosition = float4(clip.xy, heightMult * 0.5 + clip.z, clip.w);
#				if defined(HORIZON_FIX)
		o.HPosition.z = min(o.HPosition.z, o.HPosition.w * HorizonFix::FoldedDepth);
#				endif
		// This projection differs from the engine's per-tile matrix in the last bits, and the colour pass tests its depth
		// LessEqual against this pass's: the instanced tiles sit a few depth steps behind.
		o.HPosition.z += 4.0 / 16777216.0 * o.HPosition.w;
		o.ShoreState = float4(0.0, 0.0, 0.0, o.WorldPosition.z);
		o.DeferredWave = 0.0;
		o.DeferredUV = 0.0;
		o.DeferredAlpha = 1.0;
		return o;
	}
#			endif
	// Tess0.x: 0 the engine's mesh, 2 the engine's own draw of a mesh the grid draws instead: every vertex outside the
	// frustum, so it rasterises nothing; 3 the deferred surface's tiles of the grid (PBRWater/Deferred.hlsli).
#			if defined(SPECULAR)
	if (PBRWater::Tess0.x > 2.5) {
		VS_OUTPUT tile = (VS_OUTPUT)0;
		tile.HPosition = PBRWaterDeferred::TileVertex(vertexID, instanceID);
		return tile;
	}
#			endif
	if (PBRWater::Tess0.x > 1.5) {
		VS_OUTPUT culled = (VS_OUTPUT)0;
		culled.HPosition = float4(2.0, 2.0, 2.0, 1.0);
		return culled;
	}
	// PBRWRiver.y: a river's mesh near the camera is drawn as its lattice (> 0), the engine's own draw of it culled (< 0).
	[branch] if (PBRWRiver.y != 0.0)
	{
		if (PBRWRiver.y > 0.0)
			return RiverLatticeVertex(vertexID, instanceID);
		VS_OUTPUT culled = (VS_OUTPUT)0;
		culled.HPosition = float4(2.0, 2.0, 2.0, 1.0);
		return culled;
	}
	return WaterVertex(input, PBR_WATER_SPACING);
}
#		else
VS_OUTPUT main(VS_INPUT input)
{
	return WaterVertex(input, PBR_WATER_SPACING);
}
#		endif
#	endif

#	if defined(GSHADER)
// Only bound for the wireframe debug view: tags each triangle corner with its barycentric.
[maxvertexcount(3)] void main(triangle VS_OUTPUT input[3], inout TriangleStream<VS_OUTPUT> stream) {
	[unroll] for (uint i = 0; i < 3; i++)
	{
		VS_OUTPUT v = input[i];
#		if defined(PBR_WATER) && !defined(STENCIL)
#			if defined(PBRW_DEBUG)
		v.Barycentric = float3(i == 0, i == 1, i == 2);
#			endif
#		endif
		stream.Append(v);
	}
	stream.RestartStrip();
}
#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
#	if defined(UNDERWATER) || defined(SIMPLE) || defined(LOD) || defined(SPECULAR)
	float4 Lighting: SV_Target0;
#	endif

#	if defined(STENCIL)
	float4 WaterMask: SV_Target0;
	float2 MotionVector: SV_Target1;
#		if defined(PBR_WATER)
	// The deferred surface's record (PBRWater/Deferred.hlsli): bound for the grids only.
	uint DeferredTag: SV_Target2;
	float4 DeferredWaves: SV_Target3;
	float2 DeferredUV: SV_Target4;
#		endif
#	endif
};

#	ifdef PSHADER

SamplerState ReflectionSampler : register(s0);
SamplerState RefractionSampler : register(s1);
SamplerState DisplacementSampler : register(s2);
SamplerState CubeMapSampler : register(s3);
SamplerState Normals01Sampler : register(s4);
SamplerState Normals02Sampler : register(s5);
SamplerState Normals03Sampler : register(s6);
SamplerState DepthSampler : register(s7);
SamplerState FlowMapSampler : register(s8);
SamplerState FlowMapNormalsSampler : register(s9);
SamplerState SSRReflectionSampler : register(s10);
SamplerState RawSSRReflectionSampler : register(s11);
#		if defined(PHYSICAL_SKY)
SamplerState ApSampler : register(s13);
#		endif

Texture2D<float4> ReflectionTex : register(t0);
Texture2D<float4> RefractionTex : register(t1);
Texture2D<float4> DisplacementTex : register(t2);
TextureCube<float4> CubeMapTex : register(t3);
Texture2D<float4> Normals01Tex : register(t4);
Texture2D<float4> Normals02Tex : register(t5);
Texture2D<float4> Normals03Tex : register(t6);
Texture2D<float4> DepthTex : register(t7);
Texture2D<float4> FlowMapTex : register(t8);
Texture2D<float4> FlowMapNormalsTex : register(t9);
Texture2D<float4> SSRReflectionTex : register(t10);
Texture2D<float4> RawSSRReflectionTex : register(t11);

cbuffer PerTechnique : register(b0)
{
	float4 VPOSOffset : packoffset(c0);  // inverse main render target width and height in xy, 0 in zw
	float4 PosAdjust : packoffset(c1);   // inverse framebuffer range in w
	float4 CameraDataWater : packoffset(c2);
	float4 SunDir : packoffset(c3);
	float4 SunColor : packoffset(c4);
}

cbuffer PerMaterial : register(b1)
{
	float4 ShallowColor : packoffset(c0);
	float4 DeepColor : packoffset(c1);
	float4 ReflectionColor : packoffset(c2);
	float4 FresnelRI : packoffset(c3);    // Fresnel amount in x, specular power in z
	float4 BlendRadius : packoffset(c4);  // flowmap scale in y, specular radius in z
	float4 VarAmounts : packoffset(c5);   // Sun specular power in x, reflection amount in y, alpha in z, refraction magnitude in w
	float4 NormalsAmplitude : packoffset(c6);
	float4 WaterParams : packoffset(c7);   // noise falloff in x, reflection magnitude in y, sun sparkle power in z, framebuffer range in w
	float4 FogNearColor : packoffset(c8);  // above water fog amount in w
	float4 FogFarColor : packoffset(c9);
	float4 FogParam : packoffset(c10);      // above water fog distance far in z, above water fog range in w
	float4 DepthControl : packoffset(c11);  // depth reflections factor in x, depth refractions factor in y, depth normals factor in z, depth specular lighting factor in w
	float4 SSRParams : packoffset(c12);     // fWaterSSRIntensity in x, fWaterSSRBlurAmount in y, inverse main render target width and height in zw
	float4 SSRParams2 : packoffset(c13);    // fWaterSSRNormalPerturbationScale in x
}

cbuffer PerGeometry : register(b2)
{
	float4x4 TextureProj : packoffset(c0);
	float4 ReflectPlane[1] : packoffset(c4);
	float4 ProjData : packoffset(c5);
	float4 LightPos[8] : packoffset(c6);
	float4 LightColor[8] : packoffset(c14);
}

#		define SampColorSampler Normals01Sampler
#		define LinearSampler Normals01Sampler

static const float WATER_F0 = 0.02f;
static const float WATER_SUN_ANGULAR_RADIUS = 0.00465f;

float GetWaterProjectedSolidAngle(float cosAngularRadius)
{
	return max(Math::PI * (1.0f - cosAngularRadius * cosAngularRadius), EPSILON_DIVISION);
}

float GetWaterLightDiskCos()
{
	float cosAngularRadius = cos(WATER_SUN_ANGULAR_RADIUS);
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		cosAngularRadius = cos(SharedData::physSkyData.diskAngularRadius.w);
#		endif
	return cosAngularRadius;
}

/** @brief Physical Sky switches water to a fixed-F0 fresnel and a sun disk highlight; otherwise the water form's values apply. */
bool UsePhysicalWaterReflections()
{
#		if defined(PHYSICAL_SKY)
	return SharedData::physSkyData.enabled != 0;
#		else
	return false;
#		endif
}

float GetWaterFresnel(float cosTheta)
{
	return BRDF::F_Schlick(WATER_F0.xxx, saturate(cosTheta)).x;
}

float GetWaterDirectSpecularScale()
{
	return Color::PBRLightingCompensation * Color::PBRLightingScale;
}

float GetWaterDeltaLightDistributionFromCos(float3 normal, float3 viewDirection, float3 lightDirection, float cosAngularRadius)
{
	float3 V = -viewDirection;
	float3 R = reflect(viewDirection, normal);

	float NdotV = saturate(dot(normal, V));
	float lightMask = step(cosAngularRadius, dot(R, lightDirection));

	return lightMask * GetWaterFresnel(NdotV) / GetWaterProjectedSolidAngle(cosAngularRadius);
}

#		if defined(SKYLIGHTING)
#			include "Skylighting/Skylighting.hlsli"
#		endif

#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif

#		if defined(PHYSICAL_SKY)
#			include "PhysicalSky/Common.hlsli"
#		endif

#		if defined(HORIZON_FIX) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
#			include "Common/ViewMedium.hlsli"

/**
 * @brief Adds the view medium between where the scene depth puts this water and where it really is.
 *
 * The medium composite after water (ViewAtmosphere/Composite.cs.hlsl) fogs each pixel at the distance its
 * scene depth gives. With HorizonFix that falls short of the water's true distance in two places: water past
 * the far plane is folded onto it (HorizonFix::FoldedDepth), and on a triangle that crosses the far plane the
 * folded vertices also pull in the interpolated depth of the fragments in front of it. The skirt's tiles are
 * large, so that reaches well inside the far plane. This applies the medium from the stored point out to the
 * water itself; the composite's camera-to-stored part then completes it to the medium at the true distance:
 * (c * Tseg + Lseg) * Tnear + Lnear = c * Tfar + Lfar.
 *
 * @param color Water color before the medium, in scene space
 * @param worldPosition Camera-relative world position of the water
 * @param storedDepth The depth this fragment writes (SV_Position.z), which the composite reads back
 * @param screenUV Screen position of the pixel
 * @return Water color with the medium the stored depth misses applied
 */
float3 ApplyFarWaterMedium(float3 color, float3 worldPosition, float storedDepth, float2 screenUV)
{
	// Where the composite reconstructs this pixel from its stored depth
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldPosition, 1));
	float4 stored = mul(FrameBuffer::CameraViewProjInverse, float4(clip.xy / clip.w, storedDepth, 1));
	stored.xyz /= stored.w;

	// Only where the stored point falls measurably short of the water (about 0.2%); everywhere else the two
	// agree to depth rounding
	if (dot(stored.xyz, stored.xyz) * 1.004 >= dot(worldPosition, worldPosition))
		return color;

	const ViewAtmosphere::Medium nearMedium = ViewMedium::SampleHeightMedium(stored.xyz, screenUV, LinearSampler);
	const ViewAtmosphere::Medium farMedium = ViewMedium::SampleHeightMedium(worldPosition, screenUV, LinearSampler);

	// Where the near stretch is opaque the composite hides the water anyway, so skip the division
	const float3 seen = step(1e-4, nearMedium.transmittance);
	const float3 nearT = max(nearMedium.transmittance, 1e-4);
	const float3 segmentT = lerp(1.0, saturate(farMedium.transmittance / nearT), seen);
	const float3 segmentL = seen * max(farMedium.luminance - nearMedium.luminance, 0.0) / nearT;
	return ColorManagement::SceneColor::ScaleAndAddLinear(color, segmentT, segmentL);
}
#		endif

#		include "Common/ShadowSampling.hlsli"

#		if defined(PBR_WATER)
#			include "PBRWater/Shading.hlsli"
#			if defined(PBRW_DEFERRED) || defined(STENCIL)
#				include "PBRWater/Deferred.hlsli"
#			endif
#		endif

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
float GetWaterFogFade()
{
#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		return ExponentialHeightFog::GetVanillaFogFade(PosAdjust.w);
	}
#			endif
	return PosAdjust.w;
}

#			if defined(FLOWMAP)

/**
 * Structure containing complete flowmap information
 */
struct FlowmapData
{
	float4 color;       // Raw flowmap color (R=flow_x, G=flow_y, B=flow_strength, A=flow_mask)
	float2 flowVector;  // Flow vector (coordinate space depends on source function)
};

/**
 * Gets raw flowmap data before UV-space coordinate transformation
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for sampling the flowmap texture
 * @return FlowmapData with raw components:
 *         - color: Raw flowmap texture sample (RG=rotation, B=strength, A=mask)
 *         - flowVector: Base flow vector before any coordinate transformation
 *                      Ready for direct application of rotation matrix for world positioning
 *
 * @details This function provides flowmap data in its original coordinate space, suitable
 *          for world-space positioning effects (like ripple movement). The flowVector has
 *          NOT been transformed for UV-space normal sampling - that transformation is only
 *          applied in GetFlowmapDataUV() which uses transpose for UV coordinate perturbation.
 *
 *          Use this function when you need to apply the rotation matrix directly for
 *          world-space effects without needing to reverse any existing transformations.
 *
 * @see GetFlowmapDataUV() for UV-space normal sampling (applies transpose transformation)
 */
FlowmapData GetFlowmapDataTextureSpace(PS_INPUT input, float2 uvShift)
{
	FlowmapData data;
	data.color = FlowMapTex.SampleLevel(FlowMapSampler, input.TexCoord2.zw + uvShift, 0);
	data.flowVector = (64 * input.TexCoord3.xy) * sqrt(1.01 - data.color.z);
	// NOTE: flowVector is NOT transformed yet - this is the raw vector before rotation matrix
	return data;
}
/**
 * Samples flowmap texture and calculates UV-space flow data for texture sampling
 *
 * @param input Pixel shader input containing texture coordinates and world position data
 * @param uvShift UV offset for sampling the flowmap texture (used for animation/variation)
 * @return FlowmapData Complete flowmap information with UV-space flow vector
 *
 * @details This function:
 *          - Samples the flowmap texture at the specified UV coordinates
 *          - Decodes flow direction from RG channels (remapped from [0,1] to [-1,1])
 *          - Calculates flow strength using the blue channel with sqrt falloff
 *          - Applies transpose rotation matrix to transform flow direction to UV space
 *          - Scales flow vector by world position and strength factors
 *
 * @note Flowmap format:
 *       - Red channel: Flow direction X component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Green channel: Flow direction Y component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Blue channel: Flow strength (0 = no flow, 1 = maximum flow)
 *       - Alpha channel: Flow mask/intensity multiplier
 */
FlowmapData GetFlowmapDataUV(PS_INPUT input, float2 uvShift)
{
	FlowmapData data = GetFlowmapDataTextureSpace(input, uvShift);
	float2 flowSinCos = data.color.xy * 2 - 1;
	float2x2 flowRotationMatrix = float2x2(flowSinCos.x, flowSinCos.y, -flowSinCos.y, flowSinCos.x);
	data.flowVector = mul(transpose(flowRotationMatrix), data.flowVector);
	return data;
}
// ----------------------------------------------------------------
// Flowmap Parallax Functions
// ----------------------------------------------------------------

/**
 * Samples height from flowmap texture using the same 4-sample blend as flowmap normals
 * This ensures height transitions match the normal transitions exactly
 *
 * @param input PS_INPUT for flowmap coordinate access
 * @param normalMul The blend weights from the flowmap system (same as used for normals)
 * @param uvShift The UV shift value (1 / (128 * flowmapDimensions))
 * @param mipLevel Mip level for texture sampling
 */
float GetFlowmapHeightBlended(PS_INPUT input, float2 normalMul, float2 uvShift, float mipLevel)
{
	// Sample height using the EXACT same UV computation as GetFlowmapNormal
	// This ensures the height blending matches the normal blending perfectly

	// Sample 0: uvShift, multiplier=9.92, offset=0
	FlowmapData flowData0 = GetFlowmapDataUV(input, uvShift);
	float2 uv0 = 0 + (flowData0.flowVector - float2(9.92 * ((0.001 * ReflectionColor.w) * flowData0.color.w), 0));
	float height0 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv0, mipLevel).w;

	// Sample 1: float2(0, uvShift.y), multiplier=10.64, offset=0.27
	FlowmapData flowData1 = GetFlowmapDataUV(input, float2(0, uvShift.y));
	float2 uv1 = 0.27 + (flowData1.flowVector - float2(10.64 * ((0.001 * ReflectionColor.w) * flowData1.color.w), 0));
	float height1 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv1, mipLevel).w;

	// Sample 2: 0.0.xx, multiplier=8, offset=0
	FlowmapData flowData2 = GetFlowmapDataUV(input, 0.0.xx);
	float2 uv2 = 0 + (flowData2.flowVector - float2(8 * ((0.001 * ReflectionColor.w) * flowData2.color.w), 0));
	float height2 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv2, mipLevel).w;

	// Sample 3: float2(uvShift.x, 0), multiplier=8.48, offset=0.62
	FlowmapData flowData3 = GetFlowmapDataUV(input, float2(uvShift.x, 0));
	float2 uv3 = 0.62 + (flowData3.flowVector - float2(8.48 * ((0.001 * ReflectionColor.w) * flowData3.color.w), 0));
	float height3 = FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, uv3, mipLevel).w;

	// Use the EXACT same blending formula as flowmap normals
	float blendedHeight =
		normalMul.y * (normalMul.x * height2 + (1 - normalMul.x) * height3) +
		(1 - normalMul.y) * (normalMul.x * height1 + (1 - normalMul.x) * height0);

	return blendedHeight;
}

// Keep this for compatibility - just forwards to the proper function
float GetFlowmapHeightBarycentric(PS_INPUT input, float2 flowmapDimensions, float2 baseUV, float mipLevel)
{
	// This is now unused - we use GetFlowmapHeightBlended directly
	return FlowMapNormalsTex.SampleLevel(FlowMapNormalsSampler, baseUV, mipLevel).w;
}

/**
 * Computes mip level from continuous (non-flowmapped) UVs.
 * Flow-rotated UVs have discontinuous ddx/ddy and must not be used for LOD.
 */
float GetFlowmapMipLevel(float2 baseUV)
{
	float2 textureDims;
	FlowMapNormalsTex.GetDimensions(textureDims.x, textureDims.y);

	float2 texCoordsPerSize = baseUV * textureDims;
	float2 dxSize = ddx(texCoordsPerSize);
	float2 dySize = ddy(texCoordsPerSize);
	float2 dTexCoords = dxSize * dxSize + dySize * dySize;
	float minTexCoordDelta = max(dTexCoords.x, dTexCoords.y);
	return max(0.5 * log2(minTexCoordDelta), 0);
}

/**
 * Samples height from flowmap texture (riverflow.dds alpha channel)
 * Uses the same UV calculation as GetFlowmapNormal for consistency
 */

/**
 * Generates flowmap-based normal (no parallax - flowmap normals are not parallax-shifted).
 * Mip LOD uses non-flowmapped TexCoord3 derivatives — flow-rotated UVs break hardware/manual
 * mip selection (stuck mip 0 shimmer, or excessive LOD + UV shrink that flattens normals).
 */
float3 GetFlowmapNormal(PS_INPUT input, float2 uvShift, float multiplier, float offset, float2 dx, float2 dy)
{
	FlowmapData flowData = GetFlowmapDataUV(input, uvShift);
	float2 uv = offset + (flowData.flowVector - float2(multiplier * ((0.001 * ReflectionColor.w) * flowData.color.w), 0));

	// Match UV footprint: flowVector scales by this (see GetFlowmapDataTextureSpace)
	float flowStrength = sqrt(1.01 - flowData.color.z);
	float mipScale = exp2(SharedData::MipBias) * flowStrength;

	return float3(FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv, dx * mipScale, dy * mipScale).xy, flowData.color.z);
}

/**
 * Gets flowmap data with world-space flow vector for positioning effects
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for flowmap sampling (used for animation phases)
 * @return FlowmapData Complete flowmap information with world-space flow vector
 *
 * @details This function:
 *          - Samples raw flowmap data (before UV-space transformations)
 *          - Decodes flow direction from flowmap RG channels
 *          - Applies component-wise directional transformation
 *          - Returns complete flowmap data with world-space flow vector
 *
 * @note Use this for effects that need to move with water current (ripples, debris, foam, etc.)
 *       For UV-space normal sampling, use GetFlowmapDataUV() instead
 */
FlowmapData GetFlowmapDataWorldSpace(PS_INPUT input, float2 uvShift)
{
	FlowmapData data = GetFlowmapDataTextureSpace(input, uvShift);
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}

/**
 * Converts existing texture-space flowmap data to world-space (avoids duplicate sampling)
 *
 * @param textureSpaceData FlowmapData from GetFlowmapDataTextureSpace()
 * @return FlowmapData Complete flowmap data with world-space flow vector
 *
 * @note Use this overload when you already have texture-space flowmap data to avoid duplicate texture sampling
 */
FlowmapData GetFlowmapDataWorldSpace(FlowmapData textureSpaceData)
{
	FlowmapData data = textureSpaceData;
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}
#			endif

#			if defined(LOD)
#				undef WATER_EFFECTS
#				undef WETNESS_EFFECTS
#			endif

// PBR Water's waves are real geometry and its detail is in the shading: Water Effects' parallax is never marched.
#			if defined(WATER_EFFECTS) && !defined(VC) && !defined(PBR_WATER)
#				define WATER_PARALLAX
#				include "WaterEffects/WaterParallax.hlsli"
#			endif

#			if defined(DYNAMIC_CUBEMAPS)
#				include "DynamicCubemaps/DynamicCubemaps.hlsli"
#			endif

#			if defined(WETNESS_EFFECTS)
#				include "WetnessEffects/WetnessEffects.hlsli"
#			endif

// Structure to return both normal and ripple/splash color information
struct WaterNormalData
{
	float3 normal;
	float4 rippleInfo;  // xyz = scaled ripple normal (normalized normal * intensity), w = splash effect intensity
#			if defined(PBR_WATER)
	float detailVariance;  // slope variance the mip filter averaged out of the normal maps (Toksvig), at their blended amplitude
#			endif
};

#			if defined(PBR_WATER)
/**
 * Toksvig (2005): a mip-filtered normal map texel averages normals that point different ways, so the decoded normal is
 * shorter than 1; (1 - |n|) / |n| is the slope variance the filter removed, which the roughness takes over. A magnified
 * map shortens its normals between texels too, where nothing was filtered away: that share is dropped
 * (PBRWater::MinifiedShare).
 * @param n decoded tangent-space normal before normalisation
 * @param map the normal map it was sampled from, at `uv` with the material mip bias
 */
float ToksvigVariance(float3 n, Texture2D<float4> map, float2 uv)
{
	float width, height;
	map.GetDimensions(width, height);
	float2 texels = float2(width, height) * exp2(SharedData::MipBias);
	float len = length(n);
	return max(0.0, (1.0 - len) / max(len, 1e-3)) * PBRWater::MinifiedShare(ddx_fine(uv) * texels, ddy_fine(uv) * texels);
}
#			endif

#			if defined(WETNESS_EFFECTS)
/**
 * Wetness Effects' raindrops on the water: ripple rings and splashes reoriented onto `finalNormal`, and their colour
 * information in `rippleInfo`.
 * @param parallaxOffset Water Effects' parallax offset of the normal maps (0 without it)
 */
float3 AddRaindrops(PS_INPUT input, float3 finalNormal, float2 parallaxOffset, float wetnessOcclusion, inout float4 rippleInfo)
{
	// Wetness Effects Debug System:
	// DEBUG_WETNESS_EFFECTS Color Legend:
	// - BRIGHT MAGENTA: Ripples, BRIGHT GREEN: Splashes, CYAN: Both effects
	float4 raindropInfo = float4(0, 0, 1, 0);
	float maxRainDropDistance = SharedData::wetnessEffectsSettings.RaindropFxRange * SharedData::wetnessEffectsSettings.RaindropFxRange * 3;
	float rainDropDistance = dot(input.WPosition.xyz, input.WPosition.xyz);
	float distanceFadeout = saturate((1 - saturate(rainDropDistance / maxRainDropDistance)) * 3);
	if (finalNormal.z > 0 && SharedData::wetnessEffectsSettings.Raining > 0.0f && SharedData::wetnessEffectsSettings.EnableRaindropFx &&
		(rainDropDistance < maxRainDropDistance) && wetnessOcclusion > 0.05) {
		float rippleStrengthModifier = (wetnessOcclusion * wetnessOcclusion) * distanceFadeout;
		float3 rippleWPosition = input.WPosition.xyz + finalNormal * 16;
		rippleWPosition.xy += parallaxOffset;
#				if defined(FLOWMAP)
		// Flow-following ripple enhancement: Makes raindrops follow water current
		FlowmapData worldFlowData = GetFlowmapDataWorldSpace(input, float2(0, 0));

		// Calculate flow-aware ripple offset using centralized timing logic
		// Parameters: avgFlowmapMultiplier=9.26 (average of GetWaterNormal flowmap normal multipliers: 9.92, 10.64, 8, 8.48)
		// uvToWorldScale=0.125 (1/8 - relates to 64× texture coordinate scaling factor)
		float2 flowOffset = WetnessEffects::GetFlowAwareRippleOffset(
			worldFlowData.flowVector,
			worldFlowData.color.w,      // Flow strength from flowmap alpha
			0.001 * ReflectionColor.w,  // Reflection timing scale (matches GetFlowmapNormal)
			9.26,                       // Average flowmap normal multiplier
			0.125                       // UV-to-world scale factor (1/8)
		);

		rippleWPosition.xy += flowOffset;
#				endif
		raindropInfo = WetnessEffects::GetRainDrops(rippleWPosition + FrameBuffer::CameraPosAdjust.xyz, SharedData::wetnessEffectsSettings.Time, finalNormal, rippleStrengthModifier);

		// Calculate ripple and splash color intensities
		float rippleIntensity = length(raindropInfo.xy) * rippleStrengthModifier;
		float splashIntensity = raindropInfo.w * distanceFadeout;

		// Store ripple and splash information for color effects
		rippleInfo.xyz = raindropInfo.xyz * rippleIntensity;
		rippleInfo.w = splashIntensity;
	}
	float3 rippleNormal = normalize(raindropInfo.xyz);
	finalNormal = ReorientNormal(rippleNormal, finalNormal);
	return finalNormal;
}
#			endif

WaterNormalData GetWaterNormal(PS_INPUT input, float distanceFactor, float normalsDepthFactor, float3 viewDirection, float depth, float wetnessOcclusion)
{
	WaterNormalData result;
	result.rippleInfo = float4(0, 0, 0, 0);
#			if defined(PBR_WATER)
	result.detailVariance = 0.0;
#			endif

#			if defined(PBR_WATER) && !defined(FLOWMAP) && !defined(LOD)
	// Vanilla Normal Maps off: the three normal map reads are skipped; the waves, the ripples and the rain carry the
	// detail. Rivers (FLOWMAP) keep theirs: the flowmap normals are what shows the water flowing.
	[branch] if (PBRWater::SkipVanillaNormals())
	{
#				if defined(WETNESS_EFFECTS)
		float3 raindropNormal = AddRaindrops(input, float3(0, 0, 1), 0.0, wetnessOcclusion, result.rippleInfo);
		result.normal = raindropNormal;
#				else
		result.normal = float3(0, 0, 1);
#				endif
		return result;
	}
#			endif

	float3 normalScalesRcp = rcp(input.NormalsScale.xyz);

	float4 normalsAmplitude = NormalsAmplitude;
	if (SharedData::enbSettings.EnableWater) {
		normalsAmplitude *= SharedData::enbSettings.WaterWavesAmplitude;
	}

#			if defined(WATER_PARALLAX)
	float2 parallaxOffset = 0.0;
#				if defined(PBR_WATER)
	const bool parallax = true;
	[branch] if (parallax)
#				endif
		parallaxOffset = WaterEffects::GetParallaxOffset(input, normalsAmplitude.xyz, normalScalesRcp);
#			endif

#			if defined(FLOWMAP)
#				if defined(UNIFIED_WATER)
	float2 flowmapDimensions = input.TexCoord4.xy;
#				else
	float2 flowmapDimensions = input.TexCoord4.xx;
#				endif
	float2 uvShift = 1 / (128 * flowmapDimensions);

	// Compute flowmap parallax and create parallaxed input for normal sampling
	PS_INPUT flowmapInput = input;
	float2 flowmapParallaxOffset = float2(0, 0);
#				if defined(WATER_PARALLAX) && !defined(LOD)
#					if defined(PBR_WATER)
	[branch] if (parallax)
#					endif
	{
		float parallaxAmount = WaterEffects::GetFlowmapParallaxAmount(input, flowmapDimensions, viewDirection);
		float2 parallaxDir = viewDirection.xy / -viewDirection.z;
		parallaxDir.y = -parallaxDir.y;
		float viewDotUp = -viewDirection.z;
		parallaxDir *= 0.008 * saturate(viewDotUp * 2.0);
		flowmapInput.TexCoord3.xy = input.TexCoord3.xy + parallaxAmount * parallaxDir;
		flowmapParallaxOffset = WaterEffects::GetFlowmapParallaxOffset(input, flowmapDimensions, viewDirection, normalsAmplitude.x, normalScalesRcp);
	}
#				endif

	// Calculate cell blend weights using parallaxed input
	float2 normalMul = 0.5 + -(-0.5 + abs(frac(flowmapInput.TexCoord2.zw * (64 * flowmapDimensions)) * 2 - 1));

	// Same UV scale as flowVector before rotation — shared so all 4 blend samples use matching LOD
	float2 baseUV = 64 * flowmapInput.TexCoord3.xy;
	float2 flowNormalDx = ddx(baseUV);
	float2 flowNormalDy = ddy(baseUV);

	// Sample flowmap normals with parallax applied
	float3 flowmapNormal0 = GetFlowmapNormal(flowmapInput, uvShift, 9.92, 0, flowNormalDx, flowNormalDy);
	float3 flowmapNormal1 = GetFlowmapNormal(flowmapInput, float2(0, uvShift.y), 10.64, 0.27, flowNormalDx, flowNormalDy);
	float3 flowmapNormal2 = GetFlowmapNormal(flowmapInput, 0.0.xx, 8, 0, flowNormalDx, flowNormalDy);
	float3 flowmapNormal3 = GetFlowmapNormal(flowmapInput, float2(uvShift.x, 0), 8.48, 0.62, flowNormalDx, flowNormalDy);

	float2 flowmapNormalWeighted =
		normalMul.y * (normalMul.x * flowmapNormal2.xy + (1 - normalMul.x) * flowmapNormal3.xy) +
		(1 - normalMul.y) *
			(normalMul.x * flowmapNormal1.xy + (1 - normalMul.x) * flowmapNormal0.xy);
	float2 flowmapDenominator = sqrt(normalMul * normalMul + (1 - normalMul) * (1 - normalMul));
	float3 flowmapNormal =
		float3(((-0.5 + flowmapNormalWeighted) / (flowmapDenominator.x * flowmapDenominator.y)) *
				   max(0.4, normalsDepthFactor),
			0);
	flowmapNormal.z =
		sqrt(1 - flowmapNormal.x * flowmapNormal.x - flowmapNormal.y * flowmapNormal.y);
#				if defined(FLUID_FIELD) && SWE_NEAR_HANDOVER
	// In the sim's area the running texture moves with the sim's current, not the vanilla flowmap's: the same texture at its
	// unrotated uv, carried along in two phases half a cycle apart (never stretched past one), shown by the current's speed
	static const float SimFlowCycle = 1.5;       // seconds
	static const float SimFlowRunSpeed = 110.0;  // units/s at which it shows in full (sim wet cells' p75)
	const float simFlowShare = PBRWater::FluidShare(input.WaveParam.xyz);
	float simFlowStrength = 0.0;
	const float2 posDx = ddx(input.WaveParam.xy), posDy = ddy(input.WaveParam.xy);
	[branch] if (simFlowShare > 0.0)
	{
		const float2 flow = FluidField::SampleFlowOutput(input.WaveParam.xy + FrameBuffer::CameraPosAdjust.xy).xy;
		// The current in uv per second, through the screen derivatives: flow = a posDx + b posDy -> a baseUV' + b baseUV'
		const float det = posDx.x * posDy.y - posDy.x * posDx.y;
		const float2 ab = float2(flow.x * posDy.y - posDy.x * flow.y, posDx.x * flow.y - flow.x * posDx.y) / (abs(det) > 1e-8 ? det : 1e-8);
		const float2 uvFlow = ab.x * flowNormalDx + ab.y * flowNormalDy;
		const float mipScale = exp2(SharedData::MipBias);
		float2 simSlope = 0.0;
		float weightSquares = 0.0;
		[unroll] for (uint k = 0; k < 2; k++)
		{
			const float phase = frac(SharedData::Timer / SimFlowCycle + 0.5 * k);
			const float w = 1.0 - abs(2.0 * phase - 1.0);
			const float2 uv = baseUV + 0.5 * k - uvFlow * ((phase - 0.5) * SimFlowCycle);
			simSlope += w * (FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv, flowNormalDx * mipScale, flowNormalDy * mipScale).xy - 0.5);
			weightSquares += w * w;
		}
		simSlope *= rsqrt(max(weightSquares, 1e-4)) * max(0.4, normalsDepthFactor);
		flowmapNormal.xy = lerp(flowmapNormal.xy, simSlope, simFlowShare);
		flowmapNormal.z = sqrt(saturate(1 - dot(flowmapNormal.xy, flowmapNormal.xy)));
		simFlowStrength = saturate(length(flow) / SimFlowRunSpeed);
	}
#				endif
	float2 baseNormalUv = input.TexCoord1.xy;
#				if defined(WATER_PARALLAX)
	// Use flowmap-derived parallax offset for base normals
	baseNormalUv += flowmapParallaxOffset.xy * normalScalesRcp.x;
#				endif
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, baseNormalUv, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#			endif  // End of FLOWMAP block

#			if !defined(FLOWMAP)
#				if defined(PBR_WATER)
	float2 baseNormalUv = input.TexCoord1.xy;
#				endif
#				if defined(WATER_PARALLAX)
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy + parallaxOffset.xy * normalScalesRcp.x, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#				else
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#				endif
#			endif  // End of !FLOWMAP block
#			if defined(FLOWMAP) && !defined(BLEND_NORMALS)
#				ifdef DISABLE_FLOWMAP_NORMALS
	// FLOWMAP NORMALS DISABLED: Using only base normals (flow system still active for ripples/splashes)
	float3 finalNormal = normalize(normals1 + float3(0, 0, 1));
#					if defined(PBR_WATER)
	result.detailVariance = ToksvigVariance(normals1 + float3(0, 0, 1), Normals01Tex, baseNormalUv);
#					endif
#				else
	// FLOWMAP NORMALS ENABLED: Blending flow-based normals with base normals
	float3 finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), flowmapNormal, distanceFactor));
#					if defined(PBR_WATER)
	result.detailVariance = ToksvigVariance(normals1 + float3(0, 0, 1), Normals01Tex, baseNormalUv) * (1.0 - distanceFactor) * (1.0 - distanceFactor);
#					endif
#				endif
#			elif !defined(LOD)

#				if defined(WATER_PARALLAX)
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw + parallaxOffset.xy * normalScalesRcp.y, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy + parallaxOffset.xy * normalScalesRcp.z, SharedData::MipBias).xyz * 2.0 - 1.0;
#				else
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy, SharedData::MipBias).xyz * 2.0 - 1.0;
#				endif

	float3 blendedNormal = normalize(float3(0, 0, 1) + normalsAmplitude.x * normals1 +
									 normalsAmplitude.y * normals2 + normalsAmplitude.z * normals3);
#				if defined(UNDERWATER)
	float3 finalNormal = blendedNormal;
#				else
	float3 finalNormal = normalize(lerp(float3(0, 0, 1), blendedNormal, normalsDepthFactor));
#				endif
#				if defined(PBR_WATER)
	{
		// The maps' slopes enter the blend with their amplitudes over its z of about 1 + a.y + a.z (normals1 is
		// stored offset by -1 in z); the depth fade scales the slopes once more.
		float3 a = normalsAmplitude.xyz;
		float blendZ = 1.0 + a.y + a.z;
		float variance = (a.x * a.x * ToksvigVariance(normals1 + float3(0, 0, 1), Normals01Tex, baseNormalUv) + a.y * a.y * ToksvigVariance(normals2, Normals02Tex, input.TexCoord1.zw) + a.z * a.z * ToksvigVariance(normals3, Normals03Tex, input.TexCoord2.xy)) / (blendZ * blendZ);
#					if !defined(UNDERWATER)
		variance *= normalsDepthFactor * normalsDepthFactor;
#					endif
		result.detailVariance = variance;
	}
#				endif

#				if defined(FLOWMAP)
	float normalBlendFactor =
		normalMul.y * ((1 - normalMul.x) * flowmapNormal3.z + normalMul.x * flowmapNormal2.z) +
		(1 - normalMul.y) * (normalMul.x * flowmapNormal1.z + (1 - normalMul.x) * flowmapNormal0.z);
#					if defined(FLUID_FIELD) && SWE_NEAR_HANDOVER
	normalBlendFactor = lerp(normalBlendFactor, simFlowStrength, simFlowShare);
#					endif
	finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), normalize(lerp(finalNormal, flowmapNormal, normalBlendFactor)), distanceFactor));
#					if defined(PBR_WATER)
	result.detailVariance = lerp(ToksvigVariance(normals1 + float3(0, 0, 1), Normals01Tex, baseNormalUv), result.detailVariance * (1.0 - normalBlendFactor) * (1.0 - normalBlendFactor), distanceFactor);
#					endif
#				endif
#			else
	float3 finalNormal =
		normalize(float3(0, 0, 1) + normalsAmplitude.xxx * normals1);
#				if defined(PBR_WATER)
	result.detailVariance = normalsAmplitude.x * normalsAmplitude.x * ToksvigVariance(normals1 + float3(0, 0, 1), Normals01Tex, baseNormalUv);
#				endif
#			endif

	// PBR water has no vanilla wading displacement (TESWaterSystem_InitializeWater: noDisplacement); its ripple
	// simulation stirs the surface instead. The engine still flags the water as waded while the player is in it, so the
	// never-written DisplacementTex must not be read.
#			if (defined(WADING_RT) || defined(WADING)) && !defined(PBR_WATER)
#				if defined(WADING_RT)
	const bool isWading = Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Wading;
#				else
	const bool isWading = true;
#				endif
	if (isWading) {
#				if defined(FLOWMAP)
		float2 displacementUv = input.TexCoord3.zw;
#				else
		float2 displacementUv = input.TexCoord3.xy;
#				endif
		float3 displacement = normalize(float3(normalsAmplitude.w * (-0.5 + DisplacementTex.Sample(DisplacementSampler, displacementUv).zw),
			0.04));
		finalNormal = lerp(displacement, finalNormal, displacement.z);
	}
#			endif

#			if defined(WETNESS_EFFECTS)
#				if defined(WATER_PARALLAX)
	finalNormal = AddRaindrops(input, finalNormal, parallaxOffset, wetnessOcclusion, result.rippleInfo);
#				else
	finalNormal = AddRaindrops(input, finalNormal, 0.0, wetnessOcclusion, result.rippleInfo);
#				endif
#			endif

	result.normal = finalNormal;
	return result;
}

#			if defined(PBR_WATER) && defined(SKYLIGHTING)
/// Skylighting::SampleNoBias with one filtered read: the probe array is toroidal (ArrayOrigin), so a point whose eight
/// probes straddle the wrap seam or the array's edge takes the eight separate reads instead.
sh2 PBRWaterSkylighting(float3 positionMS)
{
	if (SharedData::InInterior)
		return Skylighting::UNIT_SH / 1e-10;
	const float3 dim = Skylighting::ARRAY_DIM;
	float3 cell = (positionMS - SharedData::skylightingSettings.PosOffset.xyz) / Skylighting::ARRAY_SIZE * dim;
	cell += 0.5 * dim - 0.5;
	float3 base = floor(cell);
	float3 physical = base + SharedData::skylightingSettings.ArrayOrigin.xyz;
	physical -= floor(physical / dim) * dim;
	[branch] if (any(base < 0.0) || any(base + 1.0 >= dim) || any(physical + 1.0 >= dim)) return Skylighting::SampleNoBias(positionMS, false);
	return Skylighting::SkylightingProbeArray.SampleLevel(PBRWater::LinearClampSampler, (physical + (cell - base) + 0.5) / dim, 0);
}
#			endif

float3 GetWaterSpecularColor(PS_INPUT input, float3 normal, float3 viewDirection, float distanceFactor, float skylightingSpecular, float roughness = 0.0)
{
#			if !defined(DYNAMIC_CUBEMAPS)
	if (!(Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Reflections))
		return ReflectionColor.xyz * VarAmounts.y;
#			endif

	float3 R = reflect(viewDirection, WaterParams.y * normal + float3(0, 0, 1 - WaterParams.y));
#			if defined(PBR_WATER)
	// Glossy reflections: rough water (wind, rain, or wave detail filtered out at a distance) reflects a
	// blurred environment, through the reflection cubemap's mips when it has them.
	uint pbrCubeWidth, pbrCubeHeight, pbrCubeLevels;
	CubeMapTex.GetDimensions(0, pbrCubeWidth, pbrCubeHeight, pbrCubeLevels);
	float pbrCubeLevel = roughness * (float)(pbrCubeLevels - 1);
	float pbrEnvironmentLevel = roughness * 8.0;
#			else
	float pbrCubeLevel = 0;
	float pbrEnvironmentLevel = 0;
#			endif

#			if defined(PBR_WATER)
	const bool envReflections = PBRWater::EnvReflectionsEnabled();
	const bool ssrReflections = PBRWater::SSREnabled();
#			else
	const bool envReflections = true;
	const bool ssrReflections = true;
#			endif
	// Environment Reflections off (PBR Water): the water form's reflection colour, no cubemap read.
	float3 reflectionColor = ReflectionColor.xyz * VarAmounts.y;
	[branch] if (envReflections)
	{
#			if defined(DYNAMIC_CUBEMAPS)
		if (SharedData::InInterior)
			return DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, pbrEnvironmentLevel).xyz;

		float3 workingSpecularIrradiance = 0.0;
		if (skylightingSpecular < 1.0)
			workingSpecularIrradiance = DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, pbrEnvironmentLevel).xyz;

		float3 workingSpecularIrradianceReflections = 0.0;
		if (skylightingSpecular > 0.0) {
			workingSpecularIrradianceReflections = DynamicCubemaps::EnvReflectionsTexture.SampleLevel(CubeMapSampler, R, pbrEnvironmentLevel).xyz;
#				if !defined(PBR_WATER)
			// PBR water keeps one environment at every distance: no switch to the vanilla reflection cubemap past 1024
			// units.
			if ((Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Reflections) && !SharedData::HideSky) {
				// Only the sky-visible lobe, without the specular floor, fades to the engine cube
				float minVisibility = SharedData::skylightingSettings.MinSpecularVisibility;
				float skyVisibility = minVisibility < 1.0 ? saturate((skylightingSpecular - minVisibility) / (1.0 - minVisibility)) : 1.0;
				float reflectionAmount = saturate(length(input.WPosition.xyz) / 1024.0) * skyVisibility;
				workingSpecularIrradianceReflections = lerp(workingSpecularIrradianceReflections, CubeMapTex.SampleLevel(CubeMapSampler, R, 0).xyz, reflectionAmount);
			}
#				endif
		}

		reflectionColor = ColorManagement::SceneColor::LerpInLinear(workingSpecularIrradiance, workingSpecularIrradianceReflections, skylightingSpecular);
#			else
		reflectionColor = CubeMapTex.SampleLevel(CubeMapSampler, R, pbrCubeLevel).xyz;
#			endif
	}

#			if !defined(LOD) && NUM_SPECULAR_LIGHTS == 0
	// Screen-Space Reflections off (PBR Water): neither SSR target is read.
	[branch] if (ssrReflections)
	{
		float pointingDirection = dot(viewDirection, R) * 0.5 + 0.5;
		float pointingAlignment = dot(reflect(viewDirection, float3(0, 0, 1)), R) * 0.5 + 0.5;
#				if defined(PBR_WATER)
		// The reflection normal is a blend, not unit length, so the dots can dip just below -1 and the
		// sqrt would return NaN.
		float ssrAmount = sqrt(max(min(pointingAlignment, pointingDirection), 0.0));
#				else
		float ssrAmount = sqrt(min(pointingAlignment, pointingDirection));
#				endif
		float2 ssrReflectionUv = ((FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy) * SSRParams.zw) + 0.05 * normal.xy;
		float2 ssrReflectionUvDR = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(ssrReflectionUv);
		float4 ssrReflectionColorBlurred = SSRReflectionTex.Sample(SSRReflectionSampler, ssrReflectionUvDR);
		float4 ssrReflectionColorRaw = RawSSRReflectionTex.Sample(RawSSRReflectionSampler, ssrReflectionUvDR);
#				if defined(PBR_WATER)
		// Rough water only shows the blurred screen-space reflection.
		float4 ssrReflectionColor = lerp(ssrReflectionColorBlurred, ssrReflectionColorRaw, ssrAmount * 0.7 * saturate(1.0 - roughness * 3.0));
#				else
		float4 ssrReflectionColor = lerp(ssrReflectionColorBlurred, ssrReflectionColorRaw, ssrAmount * 0.7);
#				endif
		float3 finalSsrReflectionColor = max(0, PreExposure::Decode(ssrReflectionColor.xyz));
		float ssrFraction = saturate(ssrReflectionColor.w * distanceFactor * ssrAmount);
		reflectionColor = lerp(reflectionColor, finalSsrReflectionColor, ssrFraction);
	}
#			endif

	return reflectionColor;
}

// Effects 11 water: depth over which the surface reaches full opacity at the shore
static const float ShoreFadeDepth = 12.0;

float GetScreenDepthWater(float2 screenPosition)
{
	float depth = DepthTex.Load(float3(screenPosition, 0)).x;
	return (CameraDataWater.w / (-depth * CameraDataWater.z + CameraDataWater.x));
}

float3 GetLdotN(float3 normal)
{
#			if defined(UNDERWATER)
	return 1;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 1;
	return LightDisk::DiffuseCosine(dot(SunDir.xyz, normal), LightDisk::DirectionalSource());
#			endif
}

float GetFresnelValue(float3 normal, float3 viewDirection)
{
#			if defined(UNDERWATER)
	float3 actualNormal = -normal;
#			else
	float3 actualNormal = normal;
#			endif
	float viewAngle = 1 - saturate(dot(-viewDirection, actualNormal));

	if (SharedData::enbSettings.EnableWater) {
		float fresnelExponent = SharedData::enbSettings.WaterFresnelMultiplier;
		// pow(0, 0) is NaN on GPU
		float fresnelRI = fresnelExponent != 0.0 ? pow(abs(FresnelRI.x), fresnelExponent) : 1.0;
		float fresnel = (1 - fresnelRI) * pow(viewAngle, 5) + fresnelRI;
		fresnel = lerp(SharedData::enbSettings.WaterFresnelMin, SharedData::enbSettings.WaterFresnelMax, fresnel);
		return fresnel * SharedData::enbSettings.WaterReflectionAmount;
	}

	if (UsePhysicalWaterReflections())
		return GetWaterFresnel(dot(-viewDirection, actualNormal));

	return (1 - FresnelRI.x) * pow(viewAngle, 5) + FresnelRI.x;
}

struct DiffuseOutput
{
	float3 refractionColor;
	float3 refractionDiffuseColor;
	float depth;
	float refractionMul;
	float3 refractedViewDirection;
	float refractedPath;  // PBR Water: the refracted ray's length through the water to what it shows (units), < 0 unknown
	float bedDepth;       // and that point's depth below the surface (units), < 0 unknown
};

#			if defined(PBR_WATER)
/// Screen uv (0..1, full resolution) of camera-relative `p`.
float2 PBRWaterScreenUv(float3 p)
{
	float4 clip = mul(FrameBuffer::CameraViewProj, float4(p, 1.0));
	return clip.xy / max(clip.w, 1e-4) * float2(0.5, -0.5) + 0.5;
}

/// Screen shift `d` (uv) from `uv0`, eased so it never leaves the screen: unchanged up to half the way to the edge it heads
/// for, then closing on that edge without reaching it (halving it there instead stepped the image in bands along the edges).
float2 PBRWaterEdgeKnee(float2 d, float2 uv0)
{
	const float borderFade = smoothstep(0.0, 0.04, min(min(uv0.x, 1.0 - uv0.x), min(uv0.y, 1.0 - uv0.y)));
	d *= borderFade;
	float2 room = max(d > 0.0 ? 1.0 - uv0 : uv0, 0.0);
	float2 knee = 0.5 * room;
	float2 eased = knee + (room - knee) * (1.0 - exp(-max(abs(d) - knee, 0.0) / max(room - knee, 1e-5)));
	return sign(d) * min(abs(d), eased);
}

#				if defined(FLUID_FIELD) && SWE_REFRACT_DEPTH_WEIGHTS
/// The refraction colour at `uvRaw` (what RefractionTex.Sample would filter), from only the texels of the bilinear footprint
/// whose own depth lies behind `waterDepth` (where the refraction landed): a texel of a foreground object at the footprint's edge would
/// outline it on the water. The one nearest texel when none passes.
float3 PBRWaterRefractionBehind(float2 uvRaw, float waterDepth)
{
	float2 dim;
	RefractionTex.GetDimensions(dim.x, dim.y);
	float2 maxTexel = floor(dim * float2(FrameBuffer::DynamicResolutionParams2.z, FrameBuffer::DynamicResolutionParams1.y)) - 1.0;
	float2 p = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uvRaw) * dim - 0.5;
	float2 base = floor(p);
	float2 f = p - base;
	float3 sum = 0.0;
	float weight = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		float2 corner = float2(i & 1, i >> 1);
		int3 texel = int3(clamp(base + corner, 0.0, maxTexel), 0);
		float w = (corner.x > 0.5 ? f.x : 1.0 - f.x) * (corner.y > 0.5 ? f.y : 1.0 - f.y);
		float d = CameraDataWater.w / (-DepthTex.Load(texel).x * CameraDataWater.z + CameraDataWater.x);
		if (d >= waterDepth) {
			sum += w * RefractionTex.Load(texel).xyz;
			weight += w;
		}
	}
	if (weight > 1e-4)
		return sum / weight;
	return RefractionTex.Load(int3(clamp(floor(p + 0.5), 0.0, maxTexel), 0)).xyz;
}
#				endif
#				if defined(FLUID_FIELD) && SWE_REFRACT_MARCH
/// The scene's view depth where the refracted ray's point `surfacePoint + ray * t` shows (`uv`, shifted as Refraction
/// Strength and the edge knee ask); the point's own is `pointDepth`: visible where the scene lies at or behind it.
float PBRWaterRaySceneDepth(float3 surfacePoint, float3 ray, float t, float2 straightUv, out float2 uv, out float pointDepth)
{
	float3 p = surfacePoint + ray * t;
	uv = straightUv + PBRWaterEdgeKnee(PBRWater::Light1.z * (PBRWaterScreenUv(p) - straightUv), straightUv);
	pointDepth = mul(FrameBuffer::CameraView, float4(p, 1.0)).z;
	return GetScreenDepthWater(FrameBuffer::DynamicResolutionParams1.xy * (saturate(uv) / VPOSOffset.xy));
}
#				endif
#			endif

DiffuseOutput GetWaterDiffuseColor(PS_INPUT input, float3 normal, float3 viewDirection, inout float4 distanceMul, float refractionsDepthFactor, float fresnel, float3 viewPosition, float depth)
{
#			if defined(REFRACTIONS) && defined(PBR_WATER) && !defined(UNDERWATER)
	// PBR Water takes only the scene behind, seen along the refracted ray: its water column (main) does the depth, the body
	// colour and the transmission. None of the game's refraction-plane fog is worked out.
	DiffuseOutput output;
	output.refractedViewDirection = refract(viewDirection, normal, 1.0 / PBRWater::WaterIOR);
	output.refractedPath = -1.0;
	output.bedDepth = -1.0;
	float rayDepth = viewPosition.z;  // the view depth the refraction landed at
#				if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	// Screen-space refraction along Snell's ray: it meets the bed at the depth the straight view finds there, then once
	// more at the depth found where that lands. The shift grows with the water's depth, as the real one does: none at
	// the waterline, the refracted ray's true offset over a deep bed. Refraction Strength scales the shift (1:
	// physical).
	float2 straightUv = FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
	float3 surfacePoint = input.WPosition.xyz;
	float3 ray = output.refractedViewDirection;
	float down = max(-ray.z, 0.15);
	// The farthest the image shifts (units): past it the bed is lost in the water's colour anyway.
	static const float MaxShift = 30.0 * PBRWater::UnitsPerMetre;
	float bed = max(surfacePoint.z - surfacePoint.z * depth / max(viewPosition.z, 1e-3), 0.0);
#					if defined(FLUID_FIELD) && SWE_REFRACT_MARCH
	// Eight steps, closer near the surface (rock tops), over twice the straight bed's path, then 5 binary refinement
	// steps between the last visible sample and the first hidden one so sloping beds and rock edges never step-band.
	// Foreground occluders (scene depth in front of the water surface) keep the straight bed instead of cutting to 0.
	float2 refractionUvRaw = straightUv;
	float reach = min(2.0 * bed / down, MaxShift);
	float tVisible = 0.0, tHidden = 0.0;
	float2 uv;
	float pointDepth;
	float hiddenSceneDepth = viewPosition.z;
	[loop] for (uint pbrStep = 1; pbrStep <= 8; pbrStep++)
	{
		float t = reach * (pbrStep * pbrStep) / 64.0;
		float sceneD = PBRWaterRaySceneDepth(surfacePoint, ray, t, straightUv, uv, pointDepth);
		if (sceneD < pointDepth) {
			tHidden = t;
			hiddenSceneDepth = sceneD;
			break;
		}
		tVisible = t;
		refractionUvRaw = uv;
		rayDepth = pointDepth;
	}
	if (tHidden > 0.0) {
		[unroll] for (uint pbrRefine = 0; pbrRefine < 5; pbrRefine++)
		{
			float tMid = 0.5 * (tVisible + tHidden);
			float2 midUv;
			float midPointDepth;
			float midSceneDepth = PBRWaterRaySceneDepth(surfacePoint, ray, tMid, straightUv, midUv, midPointDepth);
			if (midSceneDepth >= midPointDepth) {
				tVisible = tMid;
				refractionUvRaw = midUv;
				rayDepth = midPointDepth;
			} else {
				tHidden = tMid;
				hiddenSceneDepth = midSceneDepth;
			}
		}
	}
	if (tVisible > 0.0) {
		float2 landedPixel = FrameBuffer::DynamicResolutionParams1.xy * (saturate(refractionUvRaw) / VPOSOffset.xy);
		float landedSceneDepth = GetScreenDepthWater(landedPixel);
		if (landedSceneDepth >= viewPosition.z && !(tHidden > 0.0 && hiddenSceneDepth < viewPosition.z)) {
			float4 landed = mul(FrameBuffer::CameraViewProjInverse, float4((refractionUvRaw * 2 - 1) * float2(1, -1), DepthTex.Load(float3(landedPixel, 0)).x, 1));
			bed = max(surfacePoint.z - landed.z / landed.w, 0.0);
		}
	}
	rayDepth = min(viewPosition.z, rayDepth);
#					else
	// Toward the screen's edge the shift eases in (PBRWaterEdgeKnee), so it always lands on screen. Each step's shift
	// halves (at most twice) until it lands behind the water (not on a leg or a hull in front of it); one that never does
	// keeps the last landing, the straight view for the first.
	float2 refractionUvRaw = straightUv;
	[unroll] for (uint pbrStep = 0; pbrStep < 2; pbrStep++)
	{
		float shift = min(bed / down, MaxShift);
		float landedRaw = -1.0;
		[unroll] for (uint pbrTry = 0; pbrTry < 3; pbrTry++)
		{
			float2 uv = straightUv + PBRWaterEdgeKnee(PBRWater::Light1.z * (PBRWaterScreenUv(surfacePoint + ray * shift) - straightUv), straightUv);
			float2 landedPixel = FrameBuffer::DynamicResolutionParams1.xy * (saturate(uv) / VPOSOffset.xy);
			if (GetScreenDepthWater(landedPixel) >= viewPosition.z) {
				refractionUvRaw = uv;
				landedRaw = DepthTex.Load(float3(landedPixel, 0)).x;
				break;
			}
			shift *= 0.5;
		}
		if (pbrStep == 1 || landedRaw < 0.0)
			break;
		float4 landed = mul(FrameBuffer::CameraViewProjInverse, float4((refractionUvRaw * 2 - 1) * float2(1, -1), landedRaw, 1));
		bed = max(surfacePoint.z - landed.z / landed.w, 0.0);
	}
#					endif
	output.refractedPath = bed / down;
	output.bedDepth = bed;
#				else
	float4 refractionNormal = mul(transpose(TextureProj), float4((VarAmounts.w * PBRWater::Light1.z * refractionsDepthFactor * normal.xy) + input.MPosition.xy, input.MPosition.z, 1));
	float2 refractionUvRaw = float2(refractionNormal.x, refractionNormal.w - refractionNormal.y) / refractionNormal.ww;
#				endif
#				if defined(FLUID_FIELD) && SWE_REFRACT_DEPTH_WEIGHTS
	output.refractionColor = PreExposure::Decode(PBRWaterRefractionBehind(refractionUvRaw, rayDepth));
#				else
	output.refractionColor = PreExposure::Decode(RefractionTex.Sample(RefractionSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(refractionUvRaw)).xyz);
#				endif
	output.refractionDiffuseColor = DeepColor.xyz;  // the light an optically deep column scatters back
	output.depth = depth;
	output.refractionMul = 1.0;
	return output;
#			elif defined(REFRACTIONS)
	float refractionMagnitude = VarAmounts.w;
	float4 refractionNormal = mul(transpose(TextureProj), float4((refractionMagnitude * refractionsDepthFactor * normal.xy) + input.MPosition.xy, input.MPosition.z, 1));

	float2 refractionUvRaw = float2(refractionNormal.x, refractionNormal.w - refractionNormal.y) / refractionNormal.ww;
	float2 screenPosition = FrameBuffer::DynamicResolutionParams1.xy * (FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy);

	float2 refractionScreenPosition = FrameBuffer::DynamicResolutionParams1.xy * (refractionUvRaw / VPOSOffset.xy);
	float4 refractionWorldPosition = float4(input.WPosition.xyz * depth / viewPosition.z, 0);

#				if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	float refractionDepth = GetScreenDepthWater(refractionScreenPosition);
	depth = refractionDepth;
	float refractionDepthMul = length(float3((((VPOSOffset.zw + refractionUvRaw) * 2 - 1)) * refractionDepth / ProjData.xy, refractionDepth));

	float3 refractionDepthAdjustedViewDirection = -viewDirection * refractionDepthMul;
	float refractionViewSurfaceAngle = dot(refractionDepthAdjustedViewDirection, ReflectPlane[0].xyz);

	float refractionPlaneMul = (1 - ReflectPlane[0].w / refractionViewSurfaceAngle);

	if (refractionPlaneMul < 0.0) {
		refractionUvRaw = FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
	} else {
		float muddiness = SharedData::enbSettings.EnableWater ? SharedData::enbSettings.WaterMuddiness : 1.0;
		distanceMul = saturate(float4(1, muddiness, 1, 1) * refractionPlaneMul * float4(length(refractionDepthAdjustedViewDirection).xx, abs(refractionViewSurfaceAngle).xx) / FogParam.z);

		refractionWorldPosition = mul(FrameBuffer::CameraViewProjInverse, float4((refractionUvRaw * 2 - 1) * float2(1, -1), DepthTex.Load(float3(refractionScreenPosition, 0)).x, 1));
		refractionWorldPosition.xyz /= refractionWorldPosition.w;
	}

#					if defined(HORIZON_FIX)
	if (DepthTex.Load(float3(refractionScreenPosition, 0)).x >= HorizonFix::EmptyDepthThreshold)
		distanceMul = 1.0.xxxx;
#					endif
#				endif

	float2 refractionUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(refractionUvRaw);
	float3 refractionColor = PreExposure::Decode(RefractionTex.Sample(RefractionSampler, refractionUV).xyz);

#				if defined(UNDERWATER)
	float refractionMul = 0;
#				else
	float refractionMul = 1 - pow(saturate((-distanceMul.x * FogParam.z + FogParam.z) / FogParam.w), FogNearColor.w);
#				endif

	float3 refractionDiffuseColor;

	if (SharedData::enbSettings.EnableWater) {
		float3 shallowColor = ShallowColor.xyz;
		float maxValue = max(shallowColor.x, max(shallowColor.y, shallowColor.z));
		if (maxValue > 0.0)
			shallowColor /= maxValue;
		else
			shallowColor = 1.0;

		// Tinted refraction only reads near the surface; deeper water fades to the flat shallow color
		shallowColor = lerp(shallowColor.xyz * refractionColor, ShallowColor.xyz, lerp(SharedData::enbSettings.WaterMuddiness, 1.0, refractionMul));
		refractionDiffuseColor = lerp(shallowColor.xyz, DeepColor.xyz, distanceMul.y);
	} else {
		refractionDiffuseColor = lerp(ShallowColor.xyz, DeepColor.xyz, distanceMul.y);
	}

	DiffuseOutput output;
	output.refractionColor = refractionColor;
	output.refractionDiffuseColor = refractionDiffuseColor;
	output.depth = depth;
	output.refractionMul = refractionMul;
	output.refractedViewDirection = normalize(refractionWorldPosition.xyz - input.WPosition.xyz);
	output.refractedPath = -1.0;
	output.bedDepth = -1.0;
	return output;
#			else
	DiffuseOutput output;
	output.refractionColor = lerp(ShallowColor.xyz, DeepColor.xyz, fresnel) * GetLdotN(normal);
	output.refractionDiffuseColor = output.refractionColor;
	output.depth = 1;
	output.refractionMul = 1;
	output.refractedViewDirection = viewDirection;
	output.refractedPath = -1.0;
	output.bedDepth = -1.0;
	return output;
#			endif
}

float3 GetSunColor(float3 normal, float3 viewDirection, float3 worldPosition, float roughness = 0.0)
{
#			if defined(UNDERWATER)
	return 0.0.xxx;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 0.0.xxx;

#				if defined(PBR_WATER)
	// Clamp what one pixel can reflect: a sub-pixel glint the AA kernel misses must not bloom across the screen.
	float lightDistribution = min(PBRWater::SpecularGGX(normal, -viewDirection, SunDir.xyz, roughness, PBRWater::SunAngularRadius), 12.0) * PBRWater::Light0.w;
#				else
	float lightDistribution;
	if (UsePhysicalWaterReflections()) {
		lightDistribution = GetWaterDeltaLightDistributionFromCos(normal, viewDirection, SunDir.xyz, GetWaterLightDiskCos()) * GetWaterDirectSpecularScale();
	} else {
		float3 reflectionDirection = reflect(viewDirection, normal);
		lightDistribution = VarAmounts.x > 0 ? exp2(VarAmounts.x * log2(saturate(dot(reflectionDirection, SunDir.xyz)))) : 1.0;
	}
#				endif

	float3 sunColor = Color::DirectionalLight(ColorManagement::SRGBToWorking(SunColor.xyz)) * SunDir.w * (1.0 - exp(-DeepColor.w));
#				if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		sunColor *= PhysSky::SampleTr(normalize(reflect(viewDirection, normal)), DepthSampler);
		sunColor *= PhysSky::GetDirlightTransmittance(worldPosition + FrameBuffer::CameraPosAdjust.xyz, DepthSampler, true);
	}
#				endif

#				if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		sunColor *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#				endif
	return lightDistribution * sunColor;
#			endif
}
#		endif

#		if defined(LIGHT_LIMIT_FIX)
#			include "LightLimitFix/LightLimitFix.hlsli"
#		endif

#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#		if defined(PBRW_MATERIAL)
	// Only the deferred surface's tiles draw with this program (Deferred.hlsli).
	if (!PBRWaterDeferred::Resolve(input))
		discard;
#		else
#			if defined(PBRW_DEFERRED)
	// The deferred surface's tiles (Deferred.hlsli): the pixels the stencil pass left to this mesh, already tested
	// against the waterline there. The rest only lend their quad its derivatives (discard demotes them to helpers).
	[branch] if (abs(PBRWater::Tess0.x - 3.0) < 0.5)
	{
		if (!PBRWaterDeferred::Resolve(input))
			discard;
	}
	else
#			endif
#			if defined(PBR_WATER)
	{
		// Dry: the bed rises above the waves and the surf, where DisplaceSurface held the mesh just above it. Both passes
		// test the same pixels; the colour pass then finds the exact waterline against the ground behind it.
#				if defined(STENCIL)
		float3 pbrPosition = input.WorldPosition.xyz;
#				else
		float3 pbrPosition = input.WPosition.xyz;
#				endif
#				if defined(FLUID_FIELD) && defined(FLUID_FIELD_DEBUG)
		if (PBRWater::AboveWaterline(pbrPosition, input.ShoreState) && SharedData::fluidFieldSettings.DebugView != FluidField::DebugEdgeTest)
#				else
		if (PBRWater::AboveWaterline(pbrPosition, input.ShoreState))
#				endif
			discard;
		// Inside a boat: the waves passing through its hull are not drawn on its deck (FloatingObjects::HullMask). Both
		// passes test the same pixels, so the stencil's depth and mask leave the hull's inside to it.
		if (PBRWater::InsideHull(pbrPosition))
			discard;
		// The sea's projected grid covers the whole plane: only the cells the sea is in keep it (ProjectedGrid).
		[branch] if (PBRWater::GridDraw())
		{
			if (!PBRWater::SeaCovers(pbrPosition.xy + FrameBuffer::CameraPosAdjust.xy))
				discard;
		}
#				if defined(FLUID_FIELD) && SWE_PLANE_END_DISCARD
		// Where the sim ends the plane: both passes, so the stencil's depth never hides the water behind it (Water Sim)
		if (PBRWater::SimEndsPlane(float3(pbrPosition.xy, input.ShoreState.w)))
			discard;
#				endif
	}
#			endif
#		endif

	float2 screenPosition = FrameBuffer::DynamicResolutionParams1.xy * (FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy);

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
	float3 viewDirection = normalize(input.WPosition.xyz);

	float distanceFactor = saturate(lerp(FrameBuffer::FrameParams.w, 1, (length(input.WPosition.xyz) - 8192) / (WaterParams.x - 8192)));
	float4 distanceMul = saturate(lerp(VarAmounts.z, 1, -(distanceFactor - 1))).xxxx;
	float distanceBlendFactor = distanceFactor;
#			if defined(UNIFIED_WATER)
	distanceBlendFactor = 1.0f;
#			endif

	bool isSpecular = false;

	float depth = 0;

#			if defined(DEPTH)
#				if defined(VERTEX_ALPHA_DEPTH)
#					if defined(VC)
	distanceMul = saturate(input.TexCoord3.z);
#					endif
#				else
	distanceMul = 0;

	depth = GetScreenDepthWater(screenPosition);
	float2 depthOffset =
		FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
	float depthMul = length(float3((depthOffset * 2 - 1) * depth / ProjData.xy, depth));
#					if defined(PBR_WATER)
	// The water in front of what is seen, measured from the surface this pixel shows rather than the game's flat water
	// plane (ReflectPlane), which waves stand above and dip below. x, y along the view, z, w the vertical depth, as the
	// plane's terms.
	{
		float pbrViewPath = max(depthMul - length(input.WPosition.xyz), 0.0);
		float pbrVertical = pbrViewPath * abs(viewDirection.z);
		distanceMul = saturate(float4(pbrViewPath, pbrViewPath, pbrVertical, pbrVertical) / FogParam.z);
	}
#					else
	float3 depthAdjustedViewDirection = -viewDirection * depthMul;
	float viewSurfaceAngle = dot(depthAdjustedViewDirection, ReflectPlane[0].xyz);

	float planeMul = (1 - ReflectPlane[0].w / viewSurfaceAngle);
	distanceMul = saturate(
		planeMul * float4(length(depthAdjustedViewDirection).xx, abs(viewSurfaceAngle).xx) /
		FogParam.z);
#					endif

#					if defined(HORIZON_FIX)
	if (DepthTex.Load(float3(screenPosition, 0)).x >= HorizonFix::EmptyDepthThreshold)
		distanceMul = 1.0.xxxx;
#					endif
#				endif
#			endif

#			if defined(UNDERWATER)
	float4 depthControl = float4(0, 1, 1, 0);
#			elif defined(LOD)
	float4 depthControl = float4(1, 0, 0, 1);
#			elif defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float4 depthControl = float4(0, 0, 1, 0);
#			else
	float4 depthControl = DepthControl * (distanceMul - 1) + 1;
#			endif
	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);

#			if defined(SKYLIGHTING)
	float wetnessOcclusion = 1.0;

	float3 positionMSSkylight = input.WPosition.xyz;

#				if defined(PBR_WATER)
	// The waves are in Skylighting's occlusion maps (PBR Water): read the sky just above this point of the surface,
	// where a trough sees less of it past the crests around than a crest does. The water surface itself is never lifted
	// out of the water (Skylighting::SampleNoBias).
	positionMSSkylight.z += Skylighting::CELL_SIZE.z;
	// Skylighting off (PBR Water): the open sky, as Skylighting itself gives indoors; its probes are not read.
	sh2 skylightingSH = Skylighting::UNIT_SH / 1e-10;
	[branch] if (PBRWater::SkylightingEnabled())
		skylightingSH = PBRWaterSkylighting(positionMSSkylight);
#				else
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, float3(0, 0, 1));
#				endif
	float skylighting = SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1));

	float skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, float3(0, 0, 1), Skylighting::GetFadeOutFactor(input.WPosition.xyz));

	wetnessOcclusion = inWorld ? pow(saturate(skylighting), 2) : 0;
#			endif

#			if defined(SKYLIGHTING)
	WaterNormalData waterData = GetWaterNormal(input, distanceBlendFactor, depthControl.z, viewDirection, depth, wetnessOcclusion);
#			else
	WaterNormalData waterData = GetWaterNormal(input, distanceBlendFactor, depthControl.z, viewDirection, depth, inWorld);
#			endif

	float3 normal = waterData.normal;

#			if defined(PBR_WATER)
#				if defined(PBRW_MATERIAL)
	// The waves, shore train and foam coverage were evaluated in SurfaceMaterialCS: the detail normal maps go over them here.
	PBRWater::SurfaceShading pbrSurface = PBRWaterMaterial::DecodeWaves(PBRWaterDeferred::ReadMaterial(waterData.detailVariance));
	PBRWater::ApplyDetail(pbrSurface, normal, waterData.detailVariance);
#				else
	PBRWater::SurfaceShading pbrSurface = PBRWater::ShadeSurface(input.WaveParam, normal, waterData.detailVariance);
#				endif
	normal = pbrSurface.normal;
	// A curling lip can turn its far side to the camera. Its normal is mirrored across the view direction, keeping its
	// lean along the surface and facing the side that is seen. From below every normal faces away from the camera: the
	// underside is what is seen, about the normal as it is.
#				if !defined(UNDERWATER)
	float pbrFacing = dot(normal, viewDirection);
	if (pbrFacing > 0.0)
		normal = normalize(normal - 2.0 * pbrFacing * viewDirection);
#				endif
	pbrSurface.normal = normal;  // the normals debug view shows what is shaded
	float pbrRoughness = pbrSurface.roughness;
#			else
	float pbrRoughness = 0.0;
#			endif

#			if defined(SKYLIGHTING)
#				if defined(PBR_WATER)
	// The sky each wave facet sees: tilted towards a cliff or a hull it sees less of it.
	skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, normal, Skylighting::GetFadeOutFactor(input.WPosition.xyz));
#				endif
	sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normal, -viewDirection, 0.0);
	float skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSH, specularLobe, Skylighting::GetFadeOutFactor(input.WPosition.xyz));
#			endif

#			if defined(PBR_WATER) && !defined(UNDERWATER)
	// Roughness-aware environment Fresnel for F0 = 0.02 (air -> water); the game's curve is not evaluated.
	float2 pbrEnvBRDF = BRDF::EnvBRDF(pbrRoughness, saturate(dot(-viewDirection, normal)));
	float fresnel = saturate(0.02 * pbrEnvBRDF.x + pbrEnvBRDF.y);
#			else
	float fresnel = GetFresnelValue(normal, viewDirection);
#			endif

#			if defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float3 finalColor = 0.0.xxx;

#				if !defined(LIGHT_LIMIT_FIX)
	[unroll] for (int lightIndex = 0; lightIndex < NUM_SPECULAR_LIGHTS; ++lightIndex)
	{
		float3 lightVector = LightPos[lightIndex].xyz - (PosAdjust.xyz + input.WPosition.xyz);
		float3 lightDirection = normalize(normalize(lightVector) - viewDirection);
		float lightFade = saturate(length(lightVector) / LightPos[lightIndex].w);
		float lightColorMul = (1 - lightFade * lightFade);
#					if defined(ENABLE_LL)
		lightColorMul = pow(lightColorMul, TransferFunctions::GAME_GAMMA);
#					endif
#					if defined(PBR_WATER)
		float pbrLightDistance = length(lightVector);
		float3 lightColor = Color::PointLight(LightColor[lightIndex].xyz) * lightColorMul *
		                    PBRWater::SpecularGGX(normal, -viewDirection, PBRWater::SafeNormalize(lightVector, normal), pbrRoughness,
								PBRWater::EmitterAngularRadius(PBRWater::PointLightEmitterRadius(), pbrLightDistance)) *
		                    PBRWater::Light1.w;
#					else
		float LdotN = saturate(dot(lightDirection, normal));
		float3 lightColor = (Color::PointLight(LightColor[lightIndex].xyz) * (FresnelRI.z > 0.0 ? pow(LdotN, FresnelRI.z) : 1.0)) * lightColorMul;
#					endif
		finalColor += lightColor;
	}
#				endif

#				if !defined(PBR_WATER)
	finalColor *= fresnel;
#				endif
#				if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override specular color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorSpecular(waterData.rippleInfo, 2.5, 4.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#				endif

	isSpecular = true;
#			else

#				if defined(SKYLIGHTING)
	float3 specularColor = GetWaterSpecularColor(input, normal, viewDirection, distanceBlendFactor, skylightingSpecular, pbrRoughness);
#				else
	float3 specularColor = GetWaterSpecularColor(input, normal, viewDirection, distanceBlendFactor, 1.0, pbrRoughness);
#				endif

	DiffuseOutput diffuseOutput = GetWaterDiffuseColor(input, normal, viewDirection, distanceMul, depthControl.y, fresnel, viewPosition, depth);

#				if defined(PBR_WATER)
	// Sun Shadows off (PBR Water): nothing stands between the water and the sun, no shadow map or cloud shadow read.
	float surfaceShadow = 1.0;
	float dirShadow = 1.0;
	// The surface's own shadow only: the refracted ray's volume march (Get3DFilteredShadow) costs ~1 ms for shafts the
	// water's turbidity mostly hides.
	[branch] if (PBRWater::SunShadowsEnabled())
		dirShadow = surfaceShadow = ShadowSampling::GetSurfaceShadow(input.WPosition.xyz);
#				else
	float surfaceShadow;
	float dirShadow = ShadowSampling::Get3DFilteredShadow(input.WPosition.xyz, diffuseOutput.refractedViewDirection, input.HPosition.xy, surfaceShadow);
#				endif
#				if defined(PBR_WATER) && !defined(UNDERWATER)
	// The waves' own shadows: the water the sunlight crosses to get here (the engine's shadow map holds no water).
	PBRWater::SunThroughWaves pbrWaveSun = PBRWater::SunPathThroughWaves(input.WPosition.xyz, SunDir.xyz, input.ShoreState.w, Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount));
#					if defined(FLUID_FIELD)
	PBRWater::SimSunPath(input.WaveParam, input.WPosition.xyz, SunDir.xyz, Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount), pbrWaveSun);
#					endif
#				endif

	float3 dirColor;
	float3 ambientColor;
	ShadowSampling::ExtractLighting(diffuseOutput.refractionDiffuseColor, input.WPosition.xyz, dirColor, ambientColor);

	dirColor *= dirShadow;

#				if defined(SKYLIGHTING)
	ambientColor = ColorManagement::SceneColor::ScaleByLinear(ambientColor, skylightingDiffuse);
#				endif

	diffuseOutput.refractionDiffuseColor = dirColor + ambientColor;

#				if !defined(UNDERWATER)
	if (SharedData::enbSettings.EnableWater) {
		const float2 lightDisk = LightDisk::DirectionalSource();
		const float normalScatter = LightDisk::WrappedCosine(dot(normal.xyz, SharedData::DirLightDirection.xyz), 1.0, 0.5, lightDisk);
		const float viewScatter = LightDisk::WrappedCosine(dot(viewDirection.xyz, SharedData::DirLightDirection.xyz), 1.0, 0.5, lightDisk);
		float3 dirScatter = normalScatter * viewScatter * ShadowSampling::GetDirectionalLighting();
		diffuseOutput.refractionDiffuseColor += DeepColor.xyz * dirScatter * surfaceShadow * SharedData::enbSettings.WaterSunLightingMultiplier;
	}
#				endif

	float3 diffuseColor = lerp(diffuseOutput.refractionColor, diffuseOutput.refractionDiffuseColor, diffuseOutput.refractionMul);

	depthControl = DepthControl * (distanceMul - 1) + 1;

	float3 specularLighting = 0;

#				if defined(LIGHT_LIMIT_FIX)
	uint lightCount = 0;

	uint clusterIndex = 0;
#					if defined(PBR_WATER)
	// Enable Point Light Specular off: the cluster's lights are not visited at all.
	const bool pbrPointLights = PBRWater::Light1.w > 0.0;
#					else
	const bool pbrPointLights = true;
#					endif
	if (pbrPointLights && LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
#					if defined(PBR_WATER)
		// A lamp shows on water only as its reflection: four lights a pixel (the first in reach) are plenty.
		uint pbrLightsShaded = 0;
#					endif
		[loop] for (uint i = 0; i < lightCount; i++)
		{
#					if defined(PBR_WATER)
			if (pbrLightsShaded >= 4)
				break;
#					endif
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
			LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];
			// Water has no engine shadow mask, so only shadow casters with a cached local shadow can light it.
			const bool localShadow = light.lightFlags & LightLimitFix::LightFlags::LocalShadow;
			if (LightLimitFix::IsLightIgnored(light) || ((light.lightFlags & LightLimitFix::LightFlags::ShadowCaster) && !localShadow)) {
				continue;
			}

			float3 lightDirection = light.positionWS.xyz - input.WPosition.xyz;
			float lightDist = length(lightDirection);

#					if defined(PBR_WATER)
			// A lamp further than 30 m from this point of the water lights it with next to nothing.
			if (lightDist > 30.0 * PBRWater::UnitsPerMetre)
				continue;
#					endif
			float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
			// Out of the light's reach here (the cluster holds it for its other pixels): no shadow lookup or lobe.
			if (intensityMultiplier < 1e-5)
				continue;

			float3 normalizedLightDirection = normalize(lightDirection);

#					if defined(PBR_WATER)
			pbrLightsShaded++;
			float3 lightColor = Color::PointLight(light.color.xyz) * light.fade *
			                    PBRWater::SpecularGGX(normal, -viewDirection, PBRWater::SafeNormalize(lightDirection, normal), pbrRoughness,
									PBRWater::EmitterAngularRadius(PBRWater::PointLightEmitterRadius(), lightDist)) *
			                    PBRWater::Light1.w * intensityMultiplier;
			// Water lights only with its specular lobe, which a lamp's reflection fills on a few pixels: the local
			// shadow (a filtered cube map lookup) is only read where it does.
			[branch] if (localShadow && max(lightColor.x, max(lightColor.y, lightColor.z)) > 1e-4)
				lightColor *= LightLimitFix::GetLocalShadowWithLightFade(DepthSampler, light.localShadowIndex, input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, normalizedLightDirection, false, Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount));
			specularLighting += lightColor;
#					else
			float3 H = normalize(normalizedLightDirection - viewDirection);
			float HdotN = saturate(dot(H, normal));

			float3 lightColor = Color::PointLight(light.color.xyz) * (FresnelRI.z > 0.0 ? pow(HdotN, FresnelRI.z) : 1.0) * light.fade * intensityMultiplier;

			// Water lights only with its narrow specular lobe, which a lamp's reflection fills on a few pixels: the local
			// shadow (a filtered cube map lookup) is only read where the lobe adds something.
			[branch] if (localShadow && max(lightColor.x, max(lightColor.y, lightColor.z)) > 1e-4)
				lightColor *= LightLimitFix::GetLocalShadowWithLightFade(DepthSampler, light.localShadowIndex, input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, normalizedLightDirection, false, Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount));

			specularLighting += lightColor;
#					endif
		}
	}
	specularColor += specularLighting * 3;
#				endif

#				if defined(UNDERWATER)
#					if defined(PBR_WATER)
	// The surface seen from below. Light leaves the water only inside Snell's window (48.6 degrees off the normal):
	// there the world above shows through, bent along the refracted ray, and the surface reflects a little of the water
	// below; outside it every ray is totally reflected and the surface mirrors the lit water under it. Between the
	// camera and the surface the light crosses the same water as from above (Beer-Lambert with its extinction),
	// scattering in the water's own colour.
	float pbrCosUp = saturate(dot(viewDirection, normal));
	float pbrReflected = PBRWater::FresnelDielectric(pbrCosUp, PBRWater::WaterIOR);
	// The water's own light: the HP Water volume term along the view ray, sunlight and skylight entering through the surface.
	float3 pbrSunIn = PBRWater::RefractedSunDirection(SunDir.xyz);
	float3 pbrSunEntry = ColorManagement::SceneToLinear(ShadowSampling::GetDirectionalLighting()) * dirShadow *
	                     (saturate(SunDir.z) * (1.0 - PBRWater::FresnelAirWater(SunDir.z)));
	float3 pbrSkyEntry = ColorManagement::SceneToLinear(ShadowSampling::GetAmbientLighting(input.WPosition.xyz));
	PBRWater::WaterOptics pbrBelowOptics = PBRWater::GetWaterOptics(PBRWater::Extinction(ShallowColor.xyz, FogParam.z * PBRWater::Light1.x), 0.0);
	float pbrCameraDepth = max(length(input.WPosition.xyz) * viewDirection.z, 0.0);
	float3 pbrWaterLight = PBRWater::VolumeScatter(pbrBelowOptics, viewDirection, 1e9, pbrCameraDepth, -pbrSunIn, pbrSunEntry, pbrSkyEntry);
	float3 pbrAbove = ColorManagement::SceneToLinear(specularColor);
#						if defined(REFRACTIONS)
	{
		float3 pbrOut = refract(viewDirection, -normal, PBRWater::WaterIOR);
		if (any(pbrOut != 0.0)) {
			float2 pbrAboveUv = saturate(PBRWaterScreenUv(input.WPosition.xyz + pbrOut * (10.0 * PBRWater::UnitsPerMetre)));
			pbrAbove = ColorManagement::SceneToLinear(PreExposure::Decode(RefractionTex.Sample(RefractionSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(pbrAboveUv)).xyz));
		}
	}
#						endif
	float3 pbrSurfaceLight = lerp(pbrAbove, pbrWaterLight, pbrReflected);
	float3 pbrExtinction = PBRWater::Extinction(ShallowColor.xyz, FogParam.z * PBRWater::Light1.x);
	float3 pbrSeen = exp(-pbrExtinction * length(input.WPosition.xyz));
	float3 finalColor = ColorManagement::LinearToScene(pbrSurfaceLight * pbrSeen + pbrWaterLight * (1.0 - pbrSeen));
#					else
	float3 finalSpecularColor = lerp(ShallowColor.xyz, specularColor, 0.5);
	float3 finalColor = saturate(1 - length(input.WPosition.xyz) * 0.002) * ((1 - fresnel) * (diffuseColor - finalSpecularColor)) + finalSpecularColor;
#					endif
	// Add ripple and splash color effects for underwater
#					if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization (darker for underwater)
	float3 debugColor = WetnessEffects::GetDebugWetnessColorUnderwater(waterData.rippleInfo, 1.5, 2.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#					endif
#				else

	float3 sunColor = GetSunColor(normal, viewDirection, input.WPosition.xyz, pbrRoughness) * surfaceShadow;

	// Reflection and sun weights. On refracting water vanilla fades both with refractionMul, which only
	// reaches 1 once the water is deep enough to fog, so shallow water lost its reflections.
	float surfaceMul = diffuseOutput.refractionMul;
	float sunMul = depthControl.w;
	bool shoreFadedSurface = false;

	if (SharedData::enbSettings.EnableWater) {
		sunColor *= SharedData::enbSettings.WaterSunSpecularMultiplier;
#					if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH) && defined(REFRACTIONS)
		// distanceMul.w is the water depth below the surface over FogParam.z, saturated
		surfaceMul = saturate(distanceMul.w * FogParam.z / max(min(ShoreFadeDepth, FogParam.z), 1e-4));
		sunMul = max(sunMul, surfaceMul);
		shoreFadedSurface = true;
#					endif
	}

#					if defined(VC) && !defined(PBR_WATER)
	float specularFraction = lerp(1, fresnel * surfaceMul, distanceBlendFactor);
	float3 finalColorPreFog = lerp(diffuseColor, specularColor, specularFraction) + sunColor * sunMul;

#						if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const float3 waterViewDir = normalize(input.WPosition.xyz);
		const float waterDist = length(input.WPosition.xyz);
		const float4 apSample = PhysSky::SampleAp(waterViewDir, input.HPosition.xy, waterDist, ApSampler);
		finalColorPreFog = finalColorPreFog * apSample.w + apSample.xyz;
		if (!SharedData::PostWaterComposite)
			finalColorPreFog = PhysSky::CompositeVolumetricClouds(finalColorPreFog, input.HPosition.xy);
	}
#						endif

	if (!SharedData::PostWaterComposite) {
#						if !defined(UNIFIED_WATER)
		float fogDistanceFactor = input.FogParam.w;
		float3 fogColor = input.FogParam.xyz;
#						else
		float fogDistanceFactor = min(FogFarColor.w, pow(saturate(length(input.WPosition.xyz) * FogParam.y - FogParam.x), FresnelRI.y));
		float3 fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogDistanceFactor);
#						endif

#						if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WPosition.xyz);
		}
#						endif
#						if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, fogColor, float4(input.HPosition.xy * FrameBuffer::DynamicResolutionParams2.xy, input.HPosition.z, 1));
			if (ExponentialHeightFog::ShouldDisableVanillaFog()) {
				fogColor = exponentialHeightFog.xyz;
				fogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, fogColor, exponentialHeightFog.w);
			} else {
				fogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
				float3 expFogColor = exponentialHeightFog.xyz * GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, expFogColor, exponentialHeightFog.w);
			}
		} else {
			fogColor *= GetWaterFogFade();
			finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
		}
#						else
		fogColor *= GetWaterFogFade();
		finalColorPreFog = lerp(finalColorPreFog, fogColor, fogDistanceFactor);
#						endif
	}

	float3 finalColor = finalColorPreFog;

#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif

#					else
#						if defined(PBR_WATER)
	// Water column: Beer-Lambert transmittance of the refracted scene plus in-scattered body colour.
	float pbrPathLength = distanceMul.x * FogParam.z;
#							if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	{
		// Nothing rendered behind the water (sky / far plane): treat the column as infinitely deep.
		float pbrRawDepth = DepthTex.Load(float3(screenPosition, 0)).x;
#								if defined(HORIZON_FIX)
		bool pbrEmpty = pbrRawDepth >= HorizonFix::EmptyDepthThreshold;
#								else
		bool pbrEmpty = pbrRawDepth >= 0.999999;
#								endif
		pbrPathLength = pbrEmpty ? 1e7 : max(depthMul - length(input.WPosition.xyz), 0.0);
	}
#							endif
	// Vertical depth of what is seen through the water, and the path the refracted ray really takes to it: Snell bends
	// it towards the vertical, so at grazing angles light crosses far less water than the straight view ray suggests.
	float pbrBottomDepth = pbrPathLength * abs(viewDirection.z);
	float3 pbrRefracted = refract(viewDirection, normal, 1.0 / PBRWater::WaterIOR);
	float pbrWaterPath = pbrBottomDepth / max(-pbrRefracted.z, 0.2);
	// Where the refraction found the bed the image shows (GetWaterDiffuseColor): its depth and the refracted ray's path
	// to it, so the colour seen and the water it is seen through belong to the same point.
	if (diffuseOutput.refractedPath >= 0.0 && pbrPathLength < 1e6) {
		pbrBottomDepth = diffuseOutput.bedDepth;
		pbrWaterPath = diffuseOutput.refractedPath;
	}
	// A breaker's face is no slab: the ray seen through it runs into the crest nearly level and leaves through its
	// back, crossing only the crest's thickness at that height, about three times the height still above it (a crest's
	// back is about a third as steep as a breaking face). So the face is thin and bright near the top and deepens
	// towards the trough.
#							if defined(PBRW_MATERIAL)
	PBRWaterMaterial::DecodeCrest(PBRWaterDeferred::ReadMaterial(normal.x), pbrSurface);
#							endif
	float pbrSteepFace = smoothstep(0.6, 0.2, abs(normal.z)) * saturate(pbrSurface.crest / (0.1 * PBRWater::UnitsPerMetre));
	float pbrCrestPath = 3.0 * max(pbrSurface.crest - pbrSurface.height, 0.0) + 0.05 * PBRWater::UnitsPerMetre;
	pbrWaterPath = lerp(pbrWaterPath, min(pbrWaterPath, pbrCrestPath), pbrSteepFace);
	// What the depth buffer shows behind a wave that rises above the still water (icebergs, cliffs, the far shore) is
	// no part of the water's background: the ray refracted into the wave bends down into the sea and never reaches it.
	// Only the bed under the water is seen. (One depth-tested layer of water: the nearest wave already hides the ones
	// behind it.)
	float pbrReachable = 1.0;
#							if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	if (pbrPathLength < 1e6) {
		float pbrBehind = input.WPosition.z + viewDirection.z * pbrPathLength - input.WaveParam.z;
		// Nor is anything far behind: past the wave the ray would cross the waves behind, not the land beyond them.
		float pbrBeyond = pbrPathLength * length(viewDirection.xy);
		float pbrHeightWave = pbrSurface.height;
#								if defined(FLUID_FIELD)
		float fluidSurfaceH;
		float2 fluidSlopeUnused;
		PBRWater::FluidSurface(input.WaveParam.xyz, fluidSurfaceH, fluidSlopeUnused);
		pbrHeightWave -= fluidSurfaceH * PBRWater::FluidShare(input.WaveParam.xyz);
#								endif
		float pbrUnreachable = max(saturate(pbrBehind / (0.25 * PBRWater::UnitsPerMetre)), saturate((pbrBeyond - 5.0 * PBRWater::UnitsPerMetre) / (5.0 * PBRWater::UnitsPerMetre))) *
		                       saturate(pbrHeightWave / (0.05 * PBRWater::UnitsPerMetre));
		// Blended as a share of the light, not of the path: lerp(path, 1e7, w) is ~1e5 units even for w = 0.01, which
		// would turn everything just under a raised surface opaque.
		pbrReachable = 1.0 - pbrUnreachable;
	}
#							endif

	// Clarity: drifting sediment patches, wave-stirred shallows, river silt, wading.
#							if defined(PBRW_MATERIAL)
	PBRWaterMaterial::DecodeColumn(PBRWaterDeferred::ReadMaterial(pbrBottomDepth), pbrSurface);
#							endif
	float pbrColumnDepth = min(pbrSurface.depth, pbrBottomDepth);
	PBRWater::Turbidity pbrTurbidity = PBRWater::GetTurbidity(input.WaveParam.xyz, input.SurfaceNoise.x, pbrColumnDepth, pbrSurface.fetchRatio, 1.0 - input.WaveParam.w, pbrSurface.breakStage);
	pbrSurface.turbidity = PBRWater::ColumnTurbidity(pbrTurbidity, pbrColumnDepth);
	PBRWater::WaterOptics pbrOptics = PBRWater::GetWaterOptics(PBRWater::Extinction(ShallowColor.xyz, FogParam.z * PBRWater::Light1.x), pbrSurface.turbidity);

	// The water's light is the HP Water BSDF (Optics.hlsli), lit from the bottom up: sun and sky enter through the
	// surface (G_entry T_entry), scatter along the refracted view ray (volume term) and what the viewer does not
	// receive through the crest is the transmission term further below. The surface's own Fresnel reflection is the
	// specular mix, so no exit transmission is applied here.
	float pbrSunShare = Color::RGBToLuminance(dirColor) / max(Color::RGBToLuminance(dirColor + ambientColor), 1e-5);
	// Sunlight that reached this water through a crest lost what that water took (K_d: what it scatters forwards still
	// arrives): the volume's and the bed's share of it, and the foam's.
	float3 pbrWaveSunLight = exp(-pbrOptics.downwelling * pbrWaveSun.path);
	float3 pbrWaveSunShare = lerp(1.0, pbrWaveSunLight, pbrSunShare);
	float pbrSunCosine = dot(normal, SunDir.xyz);
	float3 pbrSunEntry = ColorManagement::SceneToLinear(ShadowSampling::GetDirectionalLighting()) * dirShadow * pbrWaveSunLight *
	                     (saturate(pbrSunCosine) * (1.0 - PBRWater::FresnelAirWater(pbrSunCosine)));
	float3 pbrSkyEntry = ColorManagement::SceneToLinear(ShadowSampling::GetAmbientLighting(input.WPosition.xyz));
	float3 pbrViewIn = refract(viewDirection, normal, 1.0 / PBRWater::WaterIOR);
	pbrViewIn = any(pbrViewIn != 0.0) ? normalize(pbrViewIn) : viewDirection;
#							if defined(REFRACTIONS)
	float3 pbrTransmittance = exp(-pbrOptics.extinction * pbrWaterPath) * pbrReachable;
	float3 pbrBottomLight = PBRWater::DownwellingTransmittance(pbrOptics, pbrBottomDepth, PBRWater::RefractedSunDirection(SunDir.xyz).z, pbrSunShare);
	float pbrVolumePath = pbrWaterPath;
#							else
	float3 pbrTransmittance = 0.0;
	float3 pbrBottomLight = 1.0;
	float pbrVolumePath = 1e9;
#							endif
	pbrBottomLight *= pbrWaveSunShare;
	float3 pbrVolume = PBRWater::VolumeScatter(pbrOptics, pbrViewIn, pbrVolumePath, 0.0, -PBRWater::RefractedSunDirection(SunDir.xyz), pbrSunEntry, pbrSkyEntry);
	float3 pbrTransmitted = ColorManagement::LinearToScene(ColorManagement::SceneToLinear(diffuseOutput.refractionColor) * pbrTransmittance * pbrBottomLight + pbrVolume);
	// A breaker's lip is a thin sheet of water over the air in its tube: the refraction shows the bed far behind it, which
	// drew the lip as deep, dark water. Through the lip is the wave's own face across the tube, water of the same body
	// colour under the same light; the lip adds its own scattering over its thickness, and the sun's glow through it is
	// the subsurface term's (below, thinnest at the lip).
	float pbrLip = saturate(pbrSurface.curl);
	[branch] if (pbrLip > 0.0)
		pbrTransmitted = lerp(pbrTransmitted, ColorManagement::LinearToScene(PBRWater::VolumeScatter(pbrOptics, pbrViewIn, 1e9, 0.0, -PBRWater::RefractedSunDirection(SunDir.xyz), pbrSunEntry, pbrSkyEntry)), pbrLip);

	// Transmission through the crests (thin-layer scattering and backlit light). Enable Subsurface Scattering off:
	// Light0.y is 0 and none of it is evaluated.
	[branch] if (PBRWater::Light0.y > 0.0)
	{
		// The sun's own colour, as the other PBR terms take it (splitting white light against the ambient gives its complement).
		float3 pbrSunLight = ColorManagement::SceneToLinear(ShadowSampling::GetDirectionalLighting());
		// A curling lip is thinner than any crest: it glows the most.
		// Crests stand only where there is a sea: the open sea's height as the fetch lets it grow here, none on a river's
		// mesh (BuildWaveContext's sea). Water calmer than the thinnest crest has none to glow through; a curling lip has.
		float pbrCrests = max(saturate(PBRWater::Optics0.w * pbrSurface.fetchRatio * (1.0 - input.WaveParam.w) / (0.4 * PBRWater::UnitsPerMetre)), pbrLip);
		float pbrCrestThickness = lerp(max(PBRWater::Optics0.w * 0.6, 0.4 * PBRWater::UnitsPerMetre), 0.15 * PBRWater::UnitsPerMetre, pbrLip);
		// Through the water's real thickness towards the sun where the heightfield reaches, but never less than the
		// estimate without it: a sun-facing slope marches ~0 water, which would let the whole thickness glow unattenuated.
		float pbrCrestSunPath = pbrWaveSun.valid ? max(pbrWaveSun.path, 0.5 * pbrCrestThickness) : -1.0;
		// Added in linear light, as pbrSunLight is, then back to the scene's space.
		pbrTransmitted = ColorManagement::LinearToScene(ColorManagement::SceneToLinear(pbrTransmitted) + PBRWater::WaveTransmission(normal, -viewDirection, SunDir.xyz, pbrOptics, pbrCrestThickness, pbrCrestSunPath, pbrSunLight * dirShadow) * (PBRWater::Light0.y * pbrCrests));
	}

	// The waterline per pixel: the water's surface here (the waves, or the surf simulation's sheet) against the ground
	// seen through it, so the edge follows the true bed and anything standing in the water, not the mesh's triangles.
	// Over the last few centimetres the surface (reflection, body colour) fades into the ground; foam stays on the thin
	// sheet.
#							if defined(PBRW_MATERIAL)
	PBRWaterMaterial::DecodeFoam(PBRWaterDeferred::ReadMaterial(pbrPathLength), pbrSurface);
#							endif
	float pbrBed = pbrSurface.elevation;
#							if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	if (pbrPathLength < 1e6) {
		// Only ground just behind the surface is the bed under it: what stands far behind a wave (an iceberg, a
		// mountain, the horizon) is not. Further out, the terrain under the pixel.
		if (pbrPathLength * length(viewDirection.xy) < 3.0 * PBRWater::UnitsPerMetre)
			pbrBed = input.WPosition.z + viewDirection.z * pbrPathLength - input.WaveParam.z;
	}
#							endif
	float pbrFilm = pbrSurface.height - pbrBed;
#							if defined(FLUID_FIELD)
	PBRWater::SimFilm(input.WaveParam.xyz, pbrFilm);
#							endif
	// With refractions, dry pixels show the ground instead (pbrEdge = 0): the stencil pass put them in the water mask,
	// and ISWaterBlend composites whatever this target holds there - after a discard, an old frame's water. The last
	// centimetres of a sheet on sand read as glossy wet sand that turns into water as it deepens (faded over 12 cm).
	float pbrEdge = smoothstep(0.0, 0.12 * PBRWater::UnitsPerMetre, pbrFilm);
	pbrEdge *= pbrEdge * (3.0 - 2.0 * pbrEdge);

	// Foam: one Jacobian coverage (after GarrettGunnell/Water), drawn plainly: the open sea's whitecaps (fftFoam, the
	// cascades' accumulated foam) and the shore's (breakerFoam: the breakers, their curl and the bores, accumulated on the
	// surf's grid). Enable Foam off: none, and the lit foam below is not entered.
	float pbrFoamCoverage = max(saturate(pbrSurface.fftFoam), saturate(pbrSurface.breakerFoam)) * (PBRWater::FoamEnabled() ? 1.0 : 0.0);
	// The bubble cloud breaking drives under the foam lingers a little past it (Callaghan, Deane and Stokes 2013): the
	// water under and around the foam is milky, not the clear sea's dark. The same coverage, so it follows the foam.
	// The bubbles scatter back the light that reached them through the water (a pale green-blue) in place of part of the
	// clear water's dark; the reflection and the ripples stay on top.
	float pbrBubbles = saturate(1.5 * pbrFoamCoverage);
	[branch] if (pbrBubbles > 0.0)
	{
		float3 pbrBubbleLight = ColorManagement::SceneToLinear(ShadowSampling::GetDirectionalLighting()) * dirShadow * saturate(SunDir.z) +
		                        ColorManagement::SceneToLinear(ShadowSampling::GetAmbientLighting(input.WPosition.xyz));
		float3 pbrBubbleColor = ColorManagement::LinearToScene(float3(0.16, 0.30, 0.32) * pbrBubbleLight);
		pbrTransmitted = lerp(pbrTransmitted, pbrBubbleColor, 0.4 * pbrBubbles);
	}

	float specularFraction = lerp(1, fresnel, distanceBlendFactor);
	float3 finalColorPreFog = lerp(pbrTransmitted, specularColor, specularFraction);
	float3 pbrSunGlint = sunColor * (depthControl.w * pbrWaveSun.visible);
#							if !defined(REFRACTIONS)
#								if defined(FLUID_FIELD) && defined(FLUID_FIELD_DEBUG)
	if (pbrFilm <= 0.0 && SharedData::fluidFieldSettings.DebugView != FluidField::DebugEdgeTest)
#								else
	if (pbrFilm <= 0.0)
#								endif
		discard;
#							endif
	pbrSunGlint *= pbrEdge;
	float pbrFilmFoam = smoothstep(0.0, 0.04 * PBRWater::UnitsPerMetre, pbrFilm);
	float pbrFoam = pbrFoamCoverage * pbrFilmFoam;
	// The foam's relief: its coverage is a thickness (a few centimetres of bubbles), and the screen-space slope of that
	// thickness tilts the water's normal (Mikkelsen's surface gradient), so the foam is lit as a layer on the waves.
	// Taken here, in uniform control flow.
	float3 pbrFoamDpdx = ddx_fine(input.WPosition.xyz);
	float3 pbrFoamDpdy = ddy_fine(input.WPosition.xyz);
	float pbrFoamHeight = pbrFoam * 0.04 * PBRWater::UnitsPerMetre;
	float pbrFoamDhdx = ddx_fine(pbrFoamHeight);
	float pbrFoamDhdy = ddy_fine(pbrFoamHeight);
	// Lit only where there is foam: most of the water has none.
	[branch] if (pbrFoam > 0.0)
	{
		float3 pbrFoamR1 = cross(pbrFoamDpdy, normal);
		float3 pbrFoamR2 = cross(normal, pbrFoamDpdx);
		float pbrFoamDet = dot(pbrFoamDpdx, pbrFoamR1);
		float3 pbrFoamGrad = sign(pbrFoamDet) * (pbrFoamDhdx * pbrFoamR1 + pbrFoamDhdy * pbrFoamR2);
		float3 pbrBumpedNormal = PBRWater::SafeNormalize(abs(pbrFoamDet) * normal - pbrFoamGrad, normal);
		// Whitewater is a layer of bubbles light scatters through: it is lit about the normal bent halfway up, with the
		// sun wrapping around it, so the foam under a curling lip is not dark. The water's normal (with the foam's
		// relief) carries three parts in four, so the waves' own shading reads through.
		float3 pbrFoamNormal = PBRWater::SafeNormalize(3.0 * pbrBumpedNormal + float3(0.0, 0.0, 1.0), float3(0.0, 0.0, 1.0));
		float3 pbrFoamIrradiance = ColorManagement::SceneToLinear(ShadowSampling::GetDirectionalLighting()) * (dirShadow * saturate((dot(pbrFoamNormal, SunDir.xyz) + 0.5) / 1.5)) * pbrWaveSunLight;
		float3 pbrSkyIrradiance = ColorManagement::SceneToLinear(ShadowSampling::GetAmbientLighting(input.WPosition.xyz));
#							if defined(SKYLIGHTING)
		pbrSkyIrradiance *= Skylighting::EvaluateDiffuse(skylightingSH, pbrFoamNormal, Skylighting::GetFadeOutFactor(input.WPosition.xyz));
#							endif
		float3 pbrFoamLight = pbrFoamIrradiance + pbrSkyIrradiance;
		float3 pbrFoamColor = ColorManagement::LinearToScene(PBRWaterFoam::Albedo * pbrFoamLight);
		finalColorPreFog = lerp(finalColorPreFog, pbrFoamColor, pbrFoam);
	}
	// Foam scatters the glint with the rest of the light that reaches it.
	finalColorPreFog += pbrSunGlint * (1.0 - pbrFoam);
#						else
	float specularFraction = lerp(1, fresnel, distanceBlendFactor);
	float waterOpacity = diffuseOutput.refractionMul;
	float3 finalColorPreFog;
	if (shoreFadedSurface) {
		// Reflection takes its share first; the rest splits between the water color and the see-through refraction.
		// The sun is a reflection too, so it fades in with the surface instead of rimming see-through water.
		// Divided by the opacity because the composite below lerps from the refraction by it; the floor keeps that
		// continuous and moves at most 0.1% of the weight off the refraction.
		float reflectionWeight = specularFraction * surfaceMul;
		waterOpacity = max(lerp(diffuseOutput.refractionMul, 1.0, reflectionWeight), 1e-3);
		finalColorPreFog = (diffuseOutput.refractionDiffuseColor * (diffuseOutput.refractionMul * (1.0 - reflectionWeight)) + specularColor * reflectionWeight + sunColor * (sunMul * surfaceMul)) / waterOpacity;
	} else {
		finalColorPreFog = lerp(diffuseOutput.refractionDiffuseColor, specularColor, specularFraction) + sunColor * depthControl.w;
	}
#						endif

#						if defined(PBR_WATER)
	// Fog off (PBR Water): no aerial perspective, height fog or distance fog on the water.
	const bool waterFog = PBRWater::FogEnabled();
#						else
	const bool waterFog = true;
#						endif
#						if defined(PHYSICAL_SKY)
	if (waterFog && SharedData::physSkyData.enabled) {
		const float3 waterViewDir = normalize(input.WPosition.xyz);
		const float waterDist = length(input.WPosition.xyz);
		const float4 apSample = PhysSky::SampleAp(waterViewDir, input.HPosition.xy, waterDist, ApSampler);
		finalColorPreFog = finalColorPreFog * apSample.w + apSample.xyz;
		if (!SharedData::PostWaterComposite)
			finalColorPreFog = PhysSky::CompositeVolumetricClouds(finalColorPreFog, input.HPosition.xy);
	}
#						endif

	if (waterFog && !SharedData::PostWaterComposite) {
#						if !defined(UNIFIED_WATER)
		float fogDistanceFactor = input.FogParam.w;
		float3 preFogColor = input.FogParam.xyz;
#						else
		float fogDistanceFactor = min(FogFarColor.w, pow(saturate(length(input.WPosition.xyz) * FogParam.y - FogParam.x), FresnelRI.y));
		float3 preFogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogDistanceFactor);
#						endif

#						if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			preFogColor = ImageBasedLighting::GetFogIBLColor(preFogColor, input.WPosition.xyz);
		}
#						endif
#						if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled) {
			float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust.xyz, preFogColor, float4(input.HPosition.xy * FrameBuffer::DynamicResolutionParams2.xy, input.HPosition.z, 1));
			if (ExponentialHeightFog::ShouldDisableVanillaFog()) {
				preFogColor = exponentialHeightFog.xyz;
				preFogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, preFogColor, exponentialHeightFog.w);
			} else {
				preFogColor *= GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
				float3 expFogColor = exponentialHeightFog.xyz * GetWaterFogFade();
				finalColorPreFog = lerp(finalColorPreFog, expFogColor, exponentialHeightFog.w);
			}
		} else {
			preFogColor *= GetWaterFogFade();
			finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
		}
#						else
		preFogColor *= GetWaterFogFade();

		finalColorPreFog = lerp(finalColorPreFog, preFogColor, fogDistanceFactor);
#						endif
	}

#						if defined(PBR_WATER)
	float3 finalColor = finalColorPreFog;
	// Debug views go through the same per-pixel waterline as the water, so they cover what is drawn.
#							if defined(PBRW_DEBUG)
	if (PBRWater::Draw0.z > 0.5)
		finalColor = PBRWater::DebugView((uint)PBRWater::Draw0.z, pbrSurface, pbrFoam, input.ShoreState.z);
	// The waves' sun shadows: red the sun's glint hidden, green the water the sunlight crosses (2 m), blue off the heightfield.
	if ((uint)PBRWater::Draw0.z == PBRWater::DebugWaveSun)
		finalColor = float3(1.0 - pbrWaveSun.visible, saturate(pbrWaveSun.path / (2.0 * PBRWater::UnitsPerMetre)), pbrWaveSun.valid ? 0.0 : 0.3);
#							endif
#							if defined(FLUID_FIELD) && defined(FLUID_FIELD_DEBUG)
	{
		// Heights in metres above the still water. The surface = waves (his) + the sim's surface in its area (or his ripples
		// outside it) + the lift that holds the mesh above the bed near the waterline (DisplaceSurface).
		float fluidHeight;
		float2 fluidSlope;
		PBRWater::FluidSurface(input.WaveParam.xyz, fluidHeight, fluidSlope);
		const float fluidMetres = fluidHeight * PBRWater::FluidShare(input.WPosition.xyz) * PBRWater::MetresPerUnit;
		const float waveMetres = input.ShoreState.z * PBRWater::MetresPerUnit - fluidMetres;
		const float liftMetres = (input.WPosition.z - input.ShoreState.w - input.ShoreState.z) * PBRWater::MetresPerUnit;
		// Height layers: red his waves and ripples, green the sim, blue the lift; each |m|, full at 1 m
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugHeightLayers)
			finalColor = saturate(abs(float3(waveMetres, fluidMetres, liftMetres)));
		// The sim's surface against this draw's still plane: red above, blue below (full at 1 m), grey contour lines every
		// 0.25 m, white beyond 1 m, dark outside the simulation. A flat colour over a whole draw is an offset between them.
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugFluidHeight) {
			float4 fluidSurface;
			const bool simulated = FluidField::SampleSurface(input.WaveParam.xyz + FrameBuffer::CameraPosAdjust.xyz, fluidSurface);
			const float raw = fluidHeight * PBRWater::MetresPerUnit;
			const float contour = step(0.9, frac(abs(raw) * 4.0)) * 0.3;
			finalColor = !simulated ? 0.05 : abs(raw) >= 1.0 ? 1.0 :
			                                                   float3(saturate(raw), fluidSurface.w * 0.3, saturate(-raw)) + contour;
		}
		// Waterline test: magenta where his mesh test (AboveWaterline, his terrain only) cuts the water; otherwise red how
		// much the per-pixel edge (pbrEdge, the sim's surface counted) fades it into the ground behind
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugEdgeTest)
			finalColor = PBRWater::AboveWaterline(input.WPosition.xyz, input.ShoreState) ? float3(1.0, 0.0, 1.0) : float3(1.0 - pbrEdge, 0.0, 0.0);
		// The sim's turbulence, as its foam pass keeps it: made where the flow shears, hits rock, rushes along a wall or
		// breaks, by wakes, splashes and falls; carried by the flow and fading in seconds. Black none, through red and
		// yellow to white at 1; dark blue where the sim has no water.
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugTurbulence) {
			const float4 turbulent = FluidField::SampleFlowOutput(input.WaveParam.xy + FrameBuffer::CameraPosAdjust.xy);
			finalColor = turbulent.w <= 0.0 ? float3(0.0, 0.0, 0.08) : saturate(turbulent.z * 3.0 - float3(0.0, 1.0, 2.0));
		}
		// The water particles' detail: green and red their ripples (up and down, full at 2 units), blue where they carry a
		// sheet; dark grey outside their window
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugParticles) {
			const FluidField::Detail shown = FluidField::SampleDetail(input.WaveParam.xy + FrameBuffer::CameraPosAdjust.xy, false);
			finalColor = SharedData::fluidFieldSettings.DetailTexel <= 0.0 ? 0.1 : float3(saturate(-shown.ripple * 0.5), saturate(shown.ripple * 0.5), shown.sheet);
		}
		// Carried checker: a 1 m checker read back along the sim's flow at two phases half a period apart, cross-faded (how
		// the water's detail and noise are to be carried). It should travel with the water at the water's speed and turn in
		// the eddies; tearing, a lattice or pulsing at the period say the carry needs more than the flow of the moment.
		// Dark where the sim has no water.
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugCarried) {
			static const float CARRY_PERIOD = 2.0;  // s
			const float3 absPos = input.WaveParam.xyz + FrameBuffer::CameraPosAdjust.xyz;
			const float4 carried = FluidField::SampleFlowOutput(absPos.xy);
			const float phase = frac(PBRWater::ClarityTime() / CARRY_PERIOD);
			const float2 p0 = (absPos.xy - carried.xy * (phase * CARRY_PERIOD)) * PBRWater::MetresPerUnit;
			const float2 p1 = (absPos.xy - carried.xy * (frac(phase + 0.5) * CARRY_PERIOD)) * PBRWater::MetresPerUnit;
			const float c0 = 2.0 * frac(0.5 * (floor(p0.x) + floor(p0.y))), c1 = 2.0 * frac(0.5 * (floor(p1.x) + floor(p1.y)));
			finalColor = carried.w <= 0.0 ? 0.03 : lerp(0.15, 0.85, lerp(c1, c0, 1.0 - abs(2.0 * phase - 1.0)));
		}
		// Sim bed vs the ground behind the pixel (depth buffer, within 3 m), both above the still water: green within 5 cm,
		// red the sim's bed higher (it has rock where there is none: gaps), blue lower (it misses rock: lips, shards), 1 at
		// 0.5 m; black where the sim has no water, grey where the ground behind is out of reach
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugSimBed) {
			const float3 absPos = input.WPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
			const float simDepth = FluidField::SampleFlowOutput(absPos.xy).w;
			const float simBed = fluidHeight - simDepth;
			const bool groundSeen = pbrPathLength < 1e6 && pbrPathLength * length(viewDirection.xy) < 3.0 * PBRWater::UnitsPerMetre;
			const float diff = (simBed - pbrBed) * PBRWater::MetresPerUnit;
			finalColor = simDepth <= 0.0 ? 0.0 : !groundSeen  ? 0.3 :
			                                 abs(diff) < 0.05 ? float3(0.0, 0.8, 0.0) :
			                                                    float3(saturate(diff * 2.0), 0.0, saturate(-diff * 2.0));
		}
		// The sim's water depth (its bed: terrain, rays and mesh cuts): blue deep (2 m), red shallow, white contours every
		// 0.25 m, black where the sim has no water (a rock's top it counts as dry); dark grey outside the simulation
		if (SharedData::fluidFieldSettings.DebugView == FluidField::DebugFluidDepth) {
			const float3 absPos = input.WPosition.xyz + FrameBuffer::CameraPosAdjust.xyz;
			const FluidField::Level nearLevel = FluidField::NearLevel();
			float2 nearCell;
			// Point read of the near level: the bilinear blend would average dry (0) cells into the depth
			const bool inNear = FluidField::ToCell(nearLevel, absPos.xy, nearCell);
			const float depthUnits = inNear ? FluidField::WaterFlowTex.Load(int3(int2(round(nearCell)) & (nearLevel.GridRes - 1), 0)).w : -2.0;
			const float metres = depthUnits * PBRWater::MetresPerUnit;
			const float t = saturate(metres / 2.0);
			const float contour = step(0.9, frac(metres * 4.0)) * 0.6;
			finalColor = !inNear ? 0.05 : depthUnits <= 0.0 ? 0.0 :
			                                                  float3(1.0 - t, 0.2, t) + contour;
		}
	}
#							endif  // FLUID_FIELD_DEBUG
#							if defined(REFRACTIONS)
	// The thinnest water shows the ground it covers (as it is, already lit and fogged).
	float3 pbrGround = PreExposure::Decode(RefractionTex.Sample(RefractionSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw)).xyz);
	finalColor = lerp(pbrGround, finalColor, pbrEdge);
#							endif
#						else
	float3 refractionColor = diffuseOutput.refractionColor;

	if (!SharedData::PostWaterComposite) {
		float fogFactor = min(FogParam.w, pow(saturate(-diffuseOutput.depth * FogParam.y - FogParam.x), FogParam.z));
		float3 fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogFactor);
#							if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled && ExponentialHeightFog::ShouldDisableVanillaFog()) {
			fogFactor = 0;
		}
#							endif
#							if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WPosition.xyz);
		}
#							endif
		refractionColor = lerp(refractionColor, fogColor, fogFactor);
	}

	float3 finalColor = lerp(refractionColor, finalColorPreFog, waterOpacity);
#						endif
#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif
#					endif

#					if defined(HORIZON_FIX) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
	if (SharedData::PostWaterComposite && inWorld && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection))
		finalColor = ApplyFarWaterMedium(finalColor, input.WPosition.xyz, input.HPosition.z, screenUV);
#					endif

#				endif
#			endif
#			if defined(PBR_WATER) && defined(PBRW_DEBUG)
	if (PBRWater::Draw0.y > 0.5) {
		float wire = PBRWater::WireframeMask(input.Barycentric);
		float3 background = PBRWater::Draw0.y > 1.5 ? 0.0 : finalColor;
		finalColor = lerp(background, float3(0.1, 1.0, 0.6), wire);
	}
#			endif
	psout.Lighting = float4(PreExposure::EncodeScene(finalColor), isSpecular);
#			if defined(PBRW_DEFERRED)
	// The half-rate pass's target carries which of its 2x2 pixels was shaded (DeferredFar.hlsl), not the blend's alpha:
	// only the surface technique draws it, whose alpha is 0 (isSpecular).
	if (PBRWaterDeferred::HalfRateKey > 0.0)
		psout.Lighting.w = PBRWaterDeferred::HalfRateKey;
#			endif
#		endif

#		if defined(STENCIL)
	float3 viewDirection = normalize(input.WorldPosition.xyz);
	float3 normal =
		normalize(cross(ddx_coarse(input.WorldPosition.xyz), ddy_coarse(input.WorldPosition.xyz)));
	float VdotN = dot(viewDirection, normal);
#			if defined(PBR_WATER)
	// The mask also marks the water for ISWaterBlend and the upscaler: kept above 0 so a wave face seen edge-on or from
	// behind does not round to 0 in the UNORM target.
	VdotN = max(abs(VdotN), 2.0 / 255.0);
#			endif
	psout.WaterMask = float4(0, 0, VdotN, 0);

	float4 previousPosition = input.PreviousWorldPosition;
	psout.MotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, previousPosition);
#			if defined(PBR_WATER)
	PBRWaterDeferred::Record pbrRecord = PBRWaterDeferred::Pack(input.HPosition.z, input.DeferredWave, input.ShoreState.z, input.DeferredUV, input.DeferredAlpha);
	psout.DeferredTag = pbrRecord.tag;
	psout.DeferredWaves = pbrRecord.waves;
	psout.DeferredUV = pbrRecord.uv;
#			endif
#		endif

	return psout;
}

#	endif

#endif
