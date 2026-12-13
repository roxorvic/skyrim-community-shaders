#ifndef FLUIDFIELD_WATERSURFACE_HLSLI
#define FLUIDFIELD_WATERSURFACE_HLSLI

#include "FluidField/Switches.hlsli"

// Fluid Field's simulated surface for any water stage: the pixel shader (WaterNormal.hlsli) and PBR Water's
// displacement (vertex and domain shaders). Surface texel: slopes, water surface height (absolute once sampled), coverage.

namespace FluidField
{
	Texture2D<float4> WaterSurfaceTex : register(t56);  // t54-t59: clear of Physical Sky in the water shader
	Texture2D<float4> WaterFlowTex : register(t57);
	Texture2D<float4> FarSurfaceTex : register(t58);
	Texture2D<float4> FarFlowTex : register(t59);
	// Last frame's surfaces, vertex and domain stages only (motion vectors)
	Texture2D<float4> WaterSurfacePrevTex : register(t70);
	Texture2D<float4> FarSurfacePrevTex : register(t71);
	// The water particles' detail round the camera (WaterParticleDetailCS): ripple height, sheet share, sheet level - RefZ,
	// wetness
	Texture2D<float4> WaterDetailTex : register(t54);  // FluidFieldShallowWater::DETAIL_SLOT

	/** Share of the near level's width over which it hands over to the far level (matches WaterOutputCS). */
	static const float NEAR_FADE = 0.15;

	/** One water level's placement on the world. */
	struct Level
	{
		int2 GridMin;
		int GridRes;
		float CellSize;
		bool Enabled;
	};

	Level NearLevel()
	{
		Level level;
		level.GridMin = SharedData::fluidFieldSettings.GridMin;
		level.GridRes = int(SharedData::fluidFieldSettings.GridRes);
		level.CellSize = SharedData::fluidFieldSettings.CellSize;
		level.Enabled = SharedData::fluidFieldSettings.Enabled != 0;
		return level;
	}

	Level FarLevel()
	{
		Level level;
		level.GridMin = SharedData::fluidFieldSettings.FarGridMin;
		level.GridRes = int(SharedData::fluidFieldSettings.FarGridRes);
		level.CellSize = SharedData::fluidFieldSettings.FarCellSize;
		level.Enabled = SharedData::fluidFieldSettings.Enabled != 0 && SharedData::fluidFieldSettings.FarEnabled != 0;
		return level;
	}

	/** A world position in a level's cell coordinates (texel centres at integers); false outside it. */
	bool ToCell(Level a_level, float2 a_worldXY, out float2 a_cellPosition)
	{
		a_cellPosition = a_worldXY / max(a_level.CellSize, 1e-3) - 0.5;
		const int2 logical = int2(floor(a_cellPosition)) - a_level.GridMin;
		return a_level.Enabled && all(logical >= 0) && all(logical < a_level.GridRes - 1);
	}

	float4 BilinearSurface(Texture2D<float4> a_tex, Level a_level, float2 a_cellPosition)
	{
		const int mask = a_level.GridRes - 1;
		const int2 c = int2(floor(a_cellPosition));
		const float2 t = a_cellPosition - float2(c);
		return lerp(lerp(a_tex.Load(int3(c & mask, 0)), a_tex.Load(int3((c + int2(1, 0)) & mask, 0)), t.x),
			lerp(a_tex.Load(int3((c + int2(0, 1)) & mask, 0)), a_tex.Load(int3((c + int2(1, 1)) & mask, 0)), t.x), t.y);
	}

	/** World units from a drawn plane over which the sim's water fades to another pool's (SplineHeight) */
	static const float2 LEVEL_MATCH = float2(48.0, 80.0);

	/**
	 * A level's surface height (z) at a cell position with a uniform cubic B-spline over 4 x 4 cells, and its gradient per
	 * cell. Bilinear reading put a crease at every cell edge and turned a single high cell into a pyramid; the B-spline is
	 * smooth and averages over about two cells, the finest the sim resolves.
	 * Without SWE_ONE_SHORE cells far from a_reference (the drawn plane, stored units) are another pool's water across a
	 * vanilla level step: read as the reference, or a plane straddling a falls was pulled up or down the step into a sheet.
	 */
	float3 SplineHeight(Texture2D<float4> a_tex, Level a_level, float2 a_cellPosition, float a_reference)
	{
		const int mask = a_level.GridRes - 1;
		const int2 c = int2(floor(a_cellPosition));
		const float2 t = a_cellPosition - float2(c);
		const float2 it = 1.0 - t;
		const float2 w0 = it * it * it / 6.0, w1 = (3.0 * t * t * t - 6.0 * t * t + 4.0) / 6.0;
		const float2 w2 = (-3.0 * t * t * t + 3.0 * t * t + 3.0 * t + 1.0) / 6.0, w3 = t * t * t / 6.0;
		const float2 d0 = -0.5 * it * it, d1 = 1.5 * t * t - 2.0 * t, d2 = -1.5 * t * t + t + 0.5, d3 = 0.5 * t * t;
		const float wx[4] = { w0.x, w1.x, w2.x, w3.x }, wy[4] = { w0.y, w1.y, w2.y, w3.y };
		const float dx[4] = { d0.x, d1.x, d2.x, d3.x }, dy[4] = { d0.y, d1.y, d2.y, d3.y };
		float3 r = 0.0;
#if SWE_NO_LEVEL
		float3 kept = 0.0;
#endif
		[unroll] for (int j = 0; j < 4; j++)
		{
			[unroll] for (int i = 0; i < 4; i++)
			{
#if SWE_NO_LEVEL
				// Cells with no level are skipped: the rest's weights renormalised (PlaneHasWater ends the plane there)
				const float2 hc = a_tex.Load(int3((c + int2(i - 1, j - 1)) & mask, 0)).zw;
				const float3 w = float3(wx[i] * wy[j], dx[i] * wy[j], wx[i] * dy[j]) * (HasLevel(hc.y) ? 1.0 : 0.0);
				r += hc.x * w;
				kept += w;
			}
		}
		// A skipped tap reads as the kept mean, so the gradient is r.yz - kept.yz * mean; none kept: the plane's own level
		const float mean = kept.x > 0.0 ? r.x / kept.x : a_reference;
		return float3(mean, r.yz - kept.yz * mean);
#else
#	if SWE_ONE_SHORE
				// Every cell as the sim has it: where a plane ends is PlaneHasWater's
				const float h = a_tex.Load(int3((c + int2(i - 1, j - 1)) & mask, 0)).z;
#	else
				float h = a_tex.Load(int3((c + int2(i - 1, j - 1)) & mask, 0)).z;
				h = lerp(h, a_reference, smoothstep(LEVEL_MATCH.x, LEVEL_MATCH.y, abs(h - a_reference)));
#	endif
				r += h * float3(wx[i] * wy[j], dx[i] * wy[j], wx[i] * dy[j]);
			}
		}
		return r;
#endif
	}

	/** World units below a drawn plane at which the sim's water counts as drained away from it (over a brink): deeper than
	 * a falls' impact pushes its pool down (some 30), which at 18 to 30 cut holes at the falls' feet */
	static const float2 DRAINED = float2(50.0, 70.0);

	/** The share (0 to 1) of a level's water round a cell position not drained away below a_reference (stored units). */
	float LevelMatch(Texture2D<float4> a_tex, Level a_level, float2 a_cellPosition, float a_reference)
	{
		const int mask = a_level.GridRes - 1;
		const int2 c = int2(floor(a_cellPosition - 0.5));
		const float2 t = a_cellPosition - 0.5 - float2(c);
		float share = 0.0;
		[unroll] for (int j = 0; j < 2; j++)
		{
			[unroll] for (int i = 0; i < 2; i++)
			{
				const float h = a_tex.Load(int3((c + int2(i, j)) & mask, 0)).z;
				const float w = (i ? t.x : 1.0 - t.x) * (j ? t.y : 1.0 - t.y);
				share += w * (1.0 - smoothstep(DRAINED.x, DRAINED.y, a_reference - h));
			}
		}
		return share;
	}

#if SWE_ONE_SHORE
	/** The share (0 to 1) of a level's cells round a cell position not past a falls' crest (WaterOutputCS: coverage PAST_CREST). */
	float BeforeCrest(Texture2D<float4> a_tex, Level a_level, float2 a_cellPosition)
	{
		const int mask = a_level.GridRes - 1;
		const int2 c = int2(floor(a_cellPosition - 0.5));
		const float2 t = a_cellPosition - 0.5 - float2(c);
		float share = 0.0;
		[unroll] for (int j = 0; j < 2; j++)
		{
			[unroll] for (int i = 0; i < 2; i++)
			{
				const float w = (i ? t.x : 1.0 - t.x) * (j ? t.y : 1.0 - t.y);
#	if SWE_NOT_SIMS
				// A NOT_SIMS cell keeps the plane: that water is PBR Water's
				const float coverage = a_tex.Load(int3((c + int2(i, j)) & mask, 0)).w;
				share += coverage > 0.5 * (PAST_CREST - 1.0) || coverage < 0.5 * (NO_LEVEL + NOT_SIMS) ? w : 0.0;
#	else
				share += a_tex.Load(int3((c + int2(i, j)) & mask, 0)).w > 0.5 * (PAST_CREST - 1.0) ? w : 0.0;
#	endif
			}
		}
		return share;
	}
#endif

#if SWE_NOT_SIMS
	/** The share (0 to 1) of a level's cells round a cell position that are the sim's (WaterOutputCS: coverage not NOT_SIMS). */
	float SimsCells(Texture2D<float4> a_tex, Level a_level, float2 a_cellPosition)
	{
		const int mask = a_level.GridRes - 1;
		const int2 c = int2(floor(a_cellPosition));
		const float2 t = a_cellPosition - float2(c);
		float share = 0.0;
		[unroll] for (int k = 0; k < 4; k++)
		{
			const int2 o = int2(k & 1, k >> 1);
			const float w = (o.x ? t.x : 1.0 - t.x) * (o.y ? t.y : 1.0 - t.y);
			share += a_tex.Load(int3((c + o) & mask, 0)).w > 0.5 * (NO_LEVEL + NOT_SIMS) ? w : 0.0;
		}
		return share;
	}
#endif

	/**
	 * Whether a vanilla plane at a_planeZ (absolute) has the sim's water at its own level here: false where the plane runs
	 * on past its pool, over a falls' brink or a step into the next pool's water, which it would lie over as a flat sheet
	 * (with SWE_ONE_SHORE: past a falls' crest only, as WaterOutputCS marks it from the crest and the sim's water; the
	 * plane's level is not compared). True outside the sim.
	 */
	bool PlaneHasWater(float3 a_worldPosition, float a_planeZ)
	{
		const Level nearLevel = NearLevel();
		float2 nearCell;
		if (SharedData::fluidFieldSettings.Enabled == 0 || !ToCell(nearLevel, a_worldPosition.xy, nearCell))
			return true;
#if SWE_ONE_SHORE
		return BeforeCrest(WaterSurfaceTex, nearLevel, nearCell) > 0.5;
#else
		return LevelMatch(WaterSurfaceTex, nearLevel, nearCell, a_planeZ - SharedData::fluidFieldSettings.RefZ) > 0.5;
#endif
	}

	/**
	 * Whether a point lies under the sim's water of the pool at a_level (absolute), where that pool still has it: not
	 * past a falls' crest, where WaterOutputCS ends it. The falls' sheet is not drawn there: under its source's water
	 * it is that water. Near level only (the far one knows no crests).
	 */
	bool UnderPool(float3 a_worldPosition, float a_level)
	{
		const Level nearLevel = NearLevel();
		float2 nearCell;
		if (SharedData::fluidFieldSettings.Enabled == 0 || !ToCell(nearLevel, a_worldPosition.xy, nearCell))
			return false;
		const float reference = a_level - SharedData::fluidFieldSettings.RefZ;
		if (LevelMatch(WaterSurfaceTex, nearLevel, nearCell, reference) <= 0.5)
			return false;
		return SplineHeight(WaterSurfaceTex, nearLevel, nearCell, reference).x + SharedData::fluidFieldSettings.RefZ > a_worldPosition.z + 1.0;
	}

	/** How much the near level (rather than the far one) decides the water here: 1 inside, 0 past its edge band. */
	float NearWeight(Level a_near, float2 a_worldXY)
	{
		const float2 logical = a_worldXY / a_near.CellSize - float2(a_near.GridMin);
		const float fromEdge = min(min(logical.x, logical.y), min(a_near.GridRes - logical.x, a_near.GridRes - logical.y));
		return smoothstep(0.0, 1.0, fromEdge / (NEAR_FADE * a_near.GridRes));
	}

	/** The simulated surface at a world position, near level cross-faded into far; false outside both. */
	bool SampleSurface(float3 a_worldPosition, out float4 a_surface)
	{
		a_surface = 0;
		const Level nearLevel = NearLevel();
		const Level farLevel = FarLevel();
		float2 nearCell, farCell;
		const bool inNear = ToCell(nearLevel, a_worldPosition.xy, nearCell);
		const bool inFar = ToCell(farLevel, a_worldPosition.xy, farCell);
		if (!inNear && !inFar)
			return false;
		float4 nearSurface = inNear ? BilinearSurface(WaterSurfaceTex, nearLevel, nearCell) : 0;
		float4 farSurface = inFar ? BilinearSurface(FarSurfaceTex, farLevel, farCell) : 0;
		// Height smooth (B-spline). The near level's slope stays the cells' own (bilinear): the spline's averages two cells
		// each way, and shaded with it every ripple and wake under a metre was gone, the water thick as oil. The far
		// level's is the spline's (its cells are metres across)
		const float reference = a_worldPosition.z - SharedData::fluidFieldSettings.RefZ;
		if (inNear)
			nearSurface.z = SplineHeight(WaterSurfaceTex, nearLevel, nearCell, reference).x;
		if (inFar) {
			const float3 h = SplineHeight(FarSurfaceTex, farLevel, farCell, reference);
			farSurface.xyz = float3(h.yz / farLevel.CellSize, h.x);
		}
		const float weight = inNear ? (inFar ? NearWeight(nearLevel, a_worldPosition.xy) : 1.0) : 0.0;
		a_surface = lerp(farSurface, nearSurface, weight);
		// Eased in by Fade, except the height: absolute, it would sink toward RefZ (PBR Water fades it in by AreaWeight)
		a_surface.xyw *= SharedData::fluidFieldSettings.Fade;
		a_surface.z += SharedData::fluidFieldSettings.RefZ;
		return true;
	}

	/** Debug views (FLUID_FIELD_DEBUG, Water.hlsl); the numbers are FluidFieldSettings::DebugView and the C++ combo's order. */
	static const uint DebugHeightLayers = 1;
	static const uint DebugFluidHeight = 2;
	static const uint DebugFluidDepth = 3;
	static const uint DebugEdgeTest = 4;
	static const uint DebugSimBed = 5;
	static const uint DebugCarried = 6;
	static const uint DebugTurbulence = 7;
	static const uint DebugParticles = 8;

	/** What the water particles add at a point (WaterParticles.hlsli). */
	struct Detail
	{
		float ripple;      // Height of their ripples (units)
		float2 slope;      // ...and its slope
		float sheet;       // 0 to 1: a sheet of water lies here, where the level's own cells hold none just now
		float sheetLevel;  // The sheet's surface (absolute units)
	};

	/**
	 * The particles' detail at a world position; nothing outside their window or without them. a_withSlope: also the
	 * ripples' slope (the shading's), from the heights a texel either side: read off the four texels round the point it
	 * jumped at every texel's edge, and the sun's glints on the ripples were squares.
	 */
	Detail SampleDetail(float2 a_worldXY, bool a_withSlope)
	{
		Detail detail = (Detail)0;
		const float texel = SharedData::fluidFieldSettings.DetailTexel;
		const int res = int(SharedData::fluidFieldSettings.DetailRes);
		if (SharedData::fluidFieldSettings.Enabled == 0 || texel <= 0.0)
			return detail;
		const float2 p = (a_worldXY - SharedData::fluidFieldSettings.DetailOrigin) / texel - 0.5;
		const int2 c = int2(floor(p));
		if (any(c < 1) || any(c >= res - 2))
			return detail;
		const float2 t = p - float2(c);
		const float4 v00 = WaterDetailTex.Load(int3(c, 0)), v10 = WaterDetailTex.Load(int3(c + int2(1, 0), 0));
		const float4 v01 = WaterDetailTex.Load(int3(c + int2(0, 1), 0)), v11 = WaterDetailTex.Load(int3(c + int2(1, 1), 0));
		const float4 v = lerp(lerp(v00, v10, t.x), lerp(v01, v11, t.x), t.y);
		// Eased out toward the window's edge, and in with the water
		const float2 fromEdge = min(p, float(res - 1) - p);
		const float fade = smoothstep(0.0, 0.08 * float(res), min(fromEdge.x, fromEdge.y)) * SharedData::fluidFieldSettings.Fade;
		detail.ripple = v.x * fade;
		detail.sheet = v.y * fade;
		detail.sheetLevel = v.z + SharedData::fluidFieldSettings.RefZ;
		if (a_withSlope) {
			// The bilinear height one texel east, west, north and south of the point, from the eight texels round the four
			const float eE = WaterDetailTex.Load(int3(c + int2(2, 0), 0)).x, fE = WaterDetailTex.Load(int3(c + int2(2, 1), 0)).x;
			const float eW = WaterDetailTex.Load(int3(c + int2(-1, 0), 0)).x, fW = WaterDetailTex.Load(int3(c + int2(-1, 1), 0)).x;
			const float eN = WaterDetailTex.Load(int3(c + int2(0, 2), 0)).x, fN = WaterDetailTex.Load(int3(c + int2(1, 2), 0)).x;
			const float eS = WaterDetailTex.Load(int3(c + int2(0, -1), 0)).x, fS = WaterDetailTex.Load(int3(c + int2(1, -1), 0)).x;
			const float east = lerp(lerp(v10.x, eE, t.x), lerp(v11.x, fE, t.x), t.y), west = lerp(lerp(eW, v00.x, t.x), lerp(fW, v01.x, t.x), t.y);
			const float north = lerp(lerp(v01.x, v11.x, t.x), lerp(eN, fN, t.x), t.y), south = lerp(lerp(eS, fS, t.x), lerp(v00.x, v10.x, t.x), t.y);
			detail.slope = float2(east - west, north - south) / (2.0 * texel) * fade;
		}
		return detail;
	}

	/** The near level's water surface at a world position (absolute units), bilinear between its cells; false outside it. */
	bool NearSurfaceHeight(float2 a_worldXY, out float a_height)
	{
		a_height = 0.0;
		const Level nearLevel = NearLevel();
		float2 nearCell;
		if (!ToCell(nearLevel, a_worldXY, nearCell))
			return false;
#if SWE_NO_LEVEL
		// Over the cells with a level only; none: no water here
		const int mask = nearLevel.GridRes - 1;
		const int2 c = int2(floor(nearCell));
		const float2 t = nearCell - float2(c);
		float weight = 0.0;
		[unroll] for (int k = 0; k < 4; k++)
		{
			const int2 o = int2(k & 1, k >> 1);
			const float2 hc = WaterSurfaceTex.Load(int3((c + o) & mask, 0)).zw;
			const float w = (o.x ? t.x : 1.0 - t.x) * (o.y ? t.y : 1.0 - t.y) * (HasLevel(hc.y) ? 1.0 : 0.0);
			a_height += hc.x * w;
			weight += w;
		}
		a_height = a_height / max(weight, 1e-6) + SharedData::fluidFieldSettings.RefZ;
		return weight > 0.0;
#else
		a_height = BilinearSurface(WaterSurfaceTex, nearLevel, nearCell).z + SharedData::fluidFieldSettings.RefZ;
		return true;
#endif
	}

	/** The share (0 to 1) of the near level's cells round a point that are dry over a bed at or over vanilla's level (WaterOutputCS: coverage -1). */
	float ObstacleDryShare(float2 a_worldXY)
	{
		const Level nearLevel = NearLevel();
		float2 nearCell;
#if SWE_NO_LEVEL
		// NO_LEVEL cells are not obstacle-dry: no water at all, the film bounded by the sim's depth there
		if (!ToCell(nearLevel, a_worldXY, nearCell))
			return 0.0;
		const int mask = nearLevel.GridRes - 1;
		const int2 c = int2(floor(nearCell));
		const float2 t = nearCell - float2(c);
		float coverage = 0.0;
		[unroll] for (int k = 0; k < 4; k++)
		{
			const int2 o = int2(k & 1, k >> 1);
			const float w = WaterSurfaceTex.Load(int3((c + o) & mask, 0)).w;
#	if SWE_DRY_INDICATOR
			// 1 on an obstacle-dry cell (coverage -1), 0 on every other: a wet neighbour's positive coverage cancelled a dry one
			coverage += (o.x ? t.x : 1.0 - t.x) * (o.y ? t.y : 1.0 - t.y) * (abs(w + 1.0) < 0.5 ? 1.0 : 0.0);
#	else
			coverage += (o.x ? t.x : 1.0 - t.x) * (o.y ? t.y : 1.0 - t.y) * (HasLevel(w) ? w : 0.0);
#	endif
		}
#	if SWE_DRY_INDICATOR
		return saturate(coverage);
#	else
		return saturate(-coverage);
#	endif
#else
		return ToCell(nearLevel, a_worldXY, nearCell) ? saturate(-BilinearSurface(WaterSurfaceTex, nearLevel, nearCell).w) : 0.0;
#endif
	}

	/** How far into a level a world position lies, 0 at its edge to 1 past the band it hands over in (matches WaterOutputCS). */
	float LevelInside(Level a_level, float2 a_worldXY)
	{
		float2 cellPosition;
		if (!ToCell(a_level, a_worldXY, cellPosition))
			return 0.0;
		const float2 logical = cellPosition - float2(a_level.GridMin);
		const float fromEdge = min(min(logical.x, logical.y), min(a_level.GridRes - 1 - logical.x, a_level.GridRes - 1 - logical.y));
		return smoothstep(0.0, 1.0, fromEdge / (0.15 * a_level.GridRes));
	}

	/** Last frame's water surface height at a world position (absolute units), read with last frame's placement and RefZ. */
	float PreviousHeight(float3 a_worldPosition)
	{
		Level nearLevel = NearLevel();
		Level farLevel = FarLevel();
		nearLevel.GridMin = SharedData::fluidFieldSettings.PrevGridMin;
		farLevel.GridMin = SharedData::fluidFieldSettings.PrevFarGridMin;
		float2 nearCell, farCell;
		const bool inNear = ToCell(nearLevel, a_worldPosition.xy, nearCell);
		const bool inFar = ToCell(farLevel, a_worldPosition.xy, farCell);
		if (!inNear && !inFar)
			return 0.0;
		const float reference = a_worldPosition.z - SharedData::fluidFieldSettings.PrevRefZ;
		const float nearHeight = inNear ? SplineHeight(WaterSurfacePrevTex, nearLevel, nearCell, reference).x : 0.0;
		const float farHeight = inFar ? SplineHeight(FarSurfacePrevTex, farLevel, farCell, reference).x : 0.0;
		const float weight = inNear ? (inFar ? NearWeight(nearLevel, a_worldPosition.xy) : 1.0) : 0.0;
		return lerp(farHeight, nearHeight, weight) + SharedData::fluidFieldSettings.PrevRefZ;
	}

	/** The flow output at a world position (velocity xy in world units/s, foam z, depth w in units), near level cross-faded
	 * into far like the surface; 0 outside both and on dry cells. Not eased in: callers weigh it with AreaWeight. */
	float4 SampleFlowOutput(float2 a_worldXY)
	{
		const Level nearLevel = NearLevel();
		const Level farLevel = FarLevel();
		float2 nearCell, farCell;
		const bool inNear = ToCell(nearLevel, a_worldXY, nearCell);
		const bool inFar = ToCell(farLevel, a_worldXY, farCell);
		const float4 nearFlow = inNear ? BilinearSurface(WaterFlowTex, nearLevel, nearCell) : 0;
		const float4 farFlow = inFar ? BilinearSurface(FarFlowTex, farLevel, farCell) : 0;
		const float weight = inNear ? (inFar ? NearWeight(nearLevel, a_worldXY) : 1.0) : 0.0;
		return lerp(farFlow, nearFlow, weight);
	}

	/** The sim's share of the water here: 1 inside its area, easing to 0 where it hands over to vanilla. Not faded at
	 * shores or rocks, where the sim's surface is what the water must follow. */
	float AreaWeight(float2 a_worldXY)
	{
#if SWE_NOT_SIMS
		// Only over the sim's own cells (NOT_SIMS water is PBR Water's), near cross-faded into far as SampleSurface
		const Level nearLevel = NearLevel();
		const Level farLevel = FarLevel();
		float2 nearCell, farCell;
		const bool inNear = ToCell(nearLevel, a_worldXY, nearCell);
		const bool inFar = ToCell(farLevel, a_worldXY, farCell);
		const float nearShare = inNear ? SimsCells(WaterSurfaceTex, nearLevel, nearCell) : 0.0;
		const float farShare = inFar ? SimsCells(FarSurfaceTex, farLevel, farCell) : 0.0;
		const float sims = lerp(farShare, nearShare, inNear ? (inFar ? NearWeight(nearLevel, a_worldXY) : 1.0) : 0.0);
		return max(LevelInside(nearLevel, a_worldXY), LevelInside(farLevel, a_worldXY)) * SharedData::fluidFieldSettings.Fade * sims;
#else
		return max(LevelInside(NearLevel(), a_worldXY), LevelInside(FarLevel(), a_worldXY)) * SharedData::fluidFieldSettings.Fade;
#endif
	}
}

#endif  // FLUIDFIELD_WATERSURFACE_HLSLI
