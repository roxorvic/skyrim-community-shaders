// PBR Water - the projected grids' vertices (ProjectedGrid::Build), once a frame for every pass that draws them. One grid
// per water level on screen (the sea's, each lake's), each its own run of the buffers (GridLevel).
//
// The grid is one mesh of (columns + 1) x (rows + 1) vertices over the part of the screen the level's water can cover
// (the rows end at its horizon, the columns and rows at its cells' bounds), cast onto its plane. Its vertices are spread
// by where the waves move: denser where the surface bends most between them, sparser on calm water, every row and column
// monotone, so the mesh never folds, cracks or changes its topology.
//
// CoarseCS  the waves at PBRW_WARP_NI x PBRW_WARP_NJ points spread evenly over the grid's screen rectangle, at their own
//           spacing: how far each point is carried, and whether a breaker curls there.
// DensityCS each point's density: how far the surface strays, on screen, from the straight line between its neighbours
//           (a mesh of spacing h misses a bend of curvature k by about k h^2 / 8, so h goes as 1 / sqrt(k)), raised where a
//           breaker curls (its lip is thinner than the points are apart), eased over a few frames. WarpCS also makes the
//           rows a lip crosses fine.
// WarpCS    the densities, smoothed, into the warp: the rows' cumulative density inverted into where each row of the grid
//           lies, and each row's cumulative density along it into where its columns lie (PBRW_WARP_K entries each), and
//           the densities relative to the rows' and columns' means into the density texture the pixels read (GridSpacing).
// GridCS    each vertex at its warped point of the screen. The waves are evaluated there (EvaluateVertexWaves), filtered to
//           the spacing to its neighbours on the plane, so a cell never carries a wave shorter than itself.
// FlagCS    each cell's two triangles into the cells' index buffer; a cell no water shows in is degenerate.
// The vertices hold camera-relative positions (Water.hlsl GridWaterVertex brings them into the draw's model space).

#if defined(FLUID_FIELD)
#	include "Common/SharedData.hlsli"
#	include "FluidField/WaterSurface.hlsli"  // Fluid Field's surface, which the waves sit on in its area
#endif
#include "PBRWater/ComputeTessellation.hlsli"
#include "PBRWater/PBRWater.hlsli"
#include "PBRWater/ProjectedGrid.hlsli"
#include "PBRWater/VertexWaves.hlsli"

cbuffer ProjectedGridCB : register(b0)
{
	row_major float4x4 ClipToWorld;  // camera-relative inverse view-projection, unjittered
	uint4 Run;                       // x the level this dispatch works on, y the levels this frame
	float4 Cells;                    // SeaLevels' mapping: xy the first cell, zw the cells across (ProjectedGrid::CellsMapping)
	float4 Warp;                     // x the densest a point may be (times the calm water's), y the bend (pixels) a cell may miss, z the share of this frame in the eased density, w unused
};

StructuredBuffer<PBRWaterGrid::Level> Levels : register(t0);
RWStructuredBuffer<PBRWaterTess::Vertex> Vertices : register(u0);
RWByteAddressBuffer CellIndices : register(u1);      // per cell: its two triangles' vertex indices (the cells' index buffer)
RWStructuredBuffer<float4> Coarse : register(u2);    // per level, per point: xyz its displacement, w a breaker curls there
RWStructuredBuffer<float> Density : register(u3);    // per level, per point: its eased density
RWStructuredBuffer<float> WarpTable : register(u4);  // per level: the rows' table (PBRW_WARP_K), then each point row's columns' table
RWTexture2D<float2> DensityTexture : register(u5);   // the first level's: x along its row, y of its row, each over the mean (GridSpacing)

/// Where the ray through NDC `ndc` meets the level's plane, camera-relative. A ray that misses it (past the horizon) or meets
/// it beyond plane.y gives the point plane.y away on the plane in its direction: the grid's last rows fold onto that ring.
float3 Cast(float2 ndc, PBRWaterGrid::Level l)
{
	float4 p = mul(ClipToWorld, float4(ndc, 0.5, 1.0));
	float3 dir = normalize(p.xyz / p.w);
	float level = l.plane.x;
	float3 far = float3(dir.xy * (l.plane.y / max(length(dir.xy), 1e-6)), level);
	if (dir.z * level <= 0.0)
		return far;
	float3 hit = dir * (level / dir.z);
	return dot(hit.xy, hit.xy) < l.plane.y * l.plane.y ? hit : far;
}

/// Whether the exterior cell under absolute `absXY` is one of the level's cells (SeaLevels, at absolute `level`).
bool LevelCellAt(float2 absXY, float level)
{
	float2 cell = floor(absXY * (1.0 / 4096.0)) - Cells.xy;
	return all(cell >= 0.0) && all(cell < Cells.zw) && abs(PBRWater::SeaLevels.Load(int3(cell, 0)) - level) < 2.0;
}

/// Whether one of the level's cells lies within `reach` (at most 2048 units) of absolute `absXY`.
bool LevelWaterNear(float2 absXY, float reach, float level)
{
	bool near = false;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		if (LevelCellAt(absXY + float2(k & 1 ? reach : -reach, k & 2 ? reach : -reach), level))
			near = true;
	}
	return near;
}

/// NDC of the grid rectangle's point `uv` (0..1 across and down it).
float2 RectNdc(float2 uv, PBRWaterGrid::Level l)
{
	return float2(l.range.x, l.range.z) + uv * float2(l.range.y - l.range.x, l.range.w - l.range.z);
}

uint PointIndex(uint2 p)
{
	return p.y * PBRW_WARP_NI + p.x;
}

/// Table `table` (PBRW_WARP_K entries from `first`) at `t` (0..1), linearly between its entries.
float TableAt(uint first, float t)
{
	float k = saturate(t) * (PBRW_WARP_K - 1);
	uint k0 = min((uint)k, PBRW_WARP_K - 2);
	return lerp(WarpTable[first + k0], WarpTable[first + k0 + 1], k - k0);
}

/// The warped point of the grid rectangle (0..1) for grid coordinates `g` (cells).
float2 GridUV(float2 g, PBRWaterGrid::Level l)
{
	float2 st = g / float2(l.layout.xy);
	uint base = l.warp.y;
	float v = TableAt(base, st.y);
	float j = v * (PBRW_WARP_NJ - 1);
	uint j0 = min((uint)j, PBRW_WARP_NJ - 2);
	uint row = base + PBRW_WARP_K;
	float u = lerp(TableAt(row + j0 * PBRW_WARP_K, st.x), TableAt(row + (j0 + 1) * PBRW_WARP_K, st.x), j - j0);
	return float2(u, v);
}

float3 GridPoint(float2 g, PBRWaterGrid::Level l)
{
	return Cast(RectNdc(GridUV(g, l), l), l);
}

[numthreads(8, 8, 1)] void CoarseCS(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(PBRW_WARP_NI, PBRW_WARP_NJ)))
		return;
	PBRWaterGrid::Level l = Levels[Run.x];
	float2 step = 1.0 / float2(PBRW_WARP_NI - 1, PBRW_WARP_NJ - 1);
	float2 uv = id.xy * step;
	float3 p = Cast(RectNdc(uv, l), l);
	float spacing = max(distance(Cast(RectNdc(uv + float2(step.x, 0.0), l), l), p), distance(Cast(RectNdc(uv + float2(0.0, step.y), l), l), p));
	float4 o = 0.0;
	[branch] if (LevelWaterNear(p.xy + FrameBuffer::CameraPosAdjust.xy, 1024.0, l.plane.x + FrameBuffer::CameraPosAdjust.z))
	{
		PBRWater::VertexWaves waves = PBRWater::EvaluateVertexWaves(p, 0.0, max(spacing, 1.0), false);
		o = float4(waves.surface.current, waves.surface.shore.y);
	}
	Coarse[l.warp.x + PointIndex(id.xy)] = o;
}

/// The least share of its even density any water keeps (the cells' count is fixed: what the waves take is taken from
/// the rest): no cell grows past Grid Cell Size / WarpFloor pixels, so the waves far off are never left undersampled.
static const float WarpFloor = 0.8;
/// The finest the warp makes a cell on the water (units, 5 cm): close up an even grid's cells are already millimetres
/// across, and the density is given to the distance instead.
static const float WarpFinest = 0.05 * PBRWater::UnitsPerMetre;
/// The least density close up, where the even grid is far finer than WarpFinest.
static const float WarpCoarsest = 0.3;

/**
 * Holds what the waves take to the cells' budget: the density over 1 (the extra the waves ask for) is scaled down so
 * the mean stays within 1 / WarpFloor and water at the even density keeps WarpFloor of its share. Densities under 1
 * (close up, WarpFinest) are left as they are.
 * @param extra the mean of max(d - 1, 0) over the values
 * @param mean  their mean
 * @return the factor on each value's extra
 */
float WarpBudget(float extra, float mean)
{
	float excess = mean - 1.0 / WarpFloor;
	return excess > 0.0 && extra > 1e-6 ? saturate(1.0 - excess / extra) : 1.0;
}

[numthreads(8, 8, 1)] void DensityCS(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint2(PBRW_WARP_NI, PBRW_WARP_NJ)))
		return;
	PBRWaterGrid::Level l = Levels[Run.x];
	int2 c = int2(id.xy);
	int2 hi = int2(PBRW_WARP_NI, PBRW_WARP_NJ) - 1;
	float4 centre = Coarse[l.warp.x + PointIndex(c)];
	// The bend along each axis: the centre against the mean of its two neighbours (one-sided at the rectangle's edges).
	float3 left = Coarse[l.warp.x + PointIndex(uint2(max(c.x - 1, 0), c.y))].xyz;
	float3 right = Coarse[l.warp.x + PointIndex(uint2(min(c.x + 1, hi.x), c.y))].xyz;
	float3 up = Coarse[l.warp.x + PointIndex(uint2(c.x, max(c.y - 1, 0)))].xyz;
	float3 down = Coarse[l.warp.x + PointIndex(uint2(c.x, min(c.y + 1, hi.y)))].xyz;
	float bend = max(length(centre.xyz - 0.5 * (left + right)), length(centre.xyz - 0.5 * (up + down)));
	float3 p = Cast(RectNdc(id.xy / float2(hi), l), l);
	float bendPixels = bend * PBRWater::Tess0.w / max(length(p), 1.0);
	// The points are many cells apart: the density that holds each cell's miss to Warp.y.
	float cellsAcross = float(l.layout.x) / (PBRW_WARP_NI - 1);
	float density = sqrt(bendPixels / max(Warp.y * cellsAcross * cellsAcross, 1e-3));
	// Never finer than WarpFinest on the water: close up, where the even grid's cells are already smaller, the density
	// falls below 1 and the cells go to the distance (WarpCS holds the rest to the budget).
	float3 next = Cast(RectNdc(min(id.xy + 1, hi) / float2(hi), l), l);
	float cellWorld = max(distance(next.xy, p.xy) / max(1.41421356 * cellsAcross, 1e-3), 1e-3);
	// A breaker's lip is thinner than the points are apart, so its bend never shows between them. Each row of cells
	// crosses the lip at its own phase, so the lip's edge steps from one column to the next by a cell's worth of the
	// curl: teeth along the crest, shrinking with the cells. Where one curls (Coarse.w, ShoreTrain::curlNeed) the cells go
	// as fine as the warp allows, by the curl's share; WarpCS's tent spreads it and the budget takes the cells from the
	// calm water.
	density = max(density, lerp(1.0, Warp.x, saturate(centre.w)));
	// Calm water keeps the even density; the cap close up alone takes it below that.
	density = clamp(density, 1.0, Warp.x);
	density = min(density, max(cellWorld / WarpFinest, WarpCoarsest));
	uint at = l.warp.x + PointIndex(c);
	Density[at] = lerp(Density[at] > 0.0 ? Density[at] : density, density, Warp.z);
}

groupshared float RowDensity[PBRW_WARP_NJ][PBRW_WARP_NI];
groupshared float RowMean[PBRW_WARP_NJ];

/// The table at `first` of where point row `row`'s densities (RowDensity) put each of PBRW_WARP_K evenly spaced shares of
/// their cumulative density (0..1 along the row): the inverse of the density's integral, linear between the points.
void BuildTable(uint first, uint row)
{
	float total = 0.0;
	[loop] for (uint n = 1; n < PBRW_WARP_NI; n++)
		total += 0.5 * (RowDensity[row][n - 1] + RowDensity[row][n]);
	float sum = 0.0;
	uint i = 1;
	[loop] for (uint k = 0; k < PBRW_WARP_K; k++)
	{
		float target = total * k / (PBRW_WARP_K - 1);
		float segment = 0.5 * (RowDensity[row][i - 1] + RowDensity[row][i]);
		[loop] while (i < PBRW_WARP_NI - 1 && sum + segment < target)
		{
			sum += segment;
			i++;
			segment = 0.5 * (RowDensity[row][i - 1] + RowDensity[row][i]);
		}
		float f = saturate((target - sum) / max(segment, 1e-6));
		WarpTable[first + k] = (i - 1 + f) / (PBRW_WARP_NI - 1);
	}
}

[numthreads(64, 1, 1)] void WarpCS(uint3 id : SV_GroupThreadID) {
	PBRWaterGrid::Level l = Levels[Run.x];
	uint row = id.x;
	// The densities smoothed by a 3 x 3 tent, so the warp bends gently.
	if (row < PBRW_WARP_NJ) {
		float mean = 0.0;
		[loop] for (uint i = 0; i < PBRW_WARP_NI; i++)
		{
			float sum = 0.0;
			float weights = 0.0;
			[unroll] for (int dy = -1; dy <= 1; dy++)
			{
				[unroll] for (int dx = -1; dx <= 1; dx++)
				{
					int2 q = int2(i, row) + int2(dx, dy);
					if (all(q >= 0) && q.x < PBRW_WARP_NI && q.y < PBRW_WARP_NJ) {
						float w = (2 - abs(dx)) * (2 - abs(dy));
						sum += w * max(Density[l.warp.x + PointIndex(uint2(q))], WarpCoarsest);
						weights += w;
					}
				}
			}
			RowDensity[row][i] = sum / weights;
			mean += sum / weights;
		}
		mean /= PBRW_WARP_NI;
		// Within the row: the columns the waves take are held to the budget.
		float extra = 0.0;
		[loop] for (uint e = 0; e < PBRW_WARP_NI; e++)
			extra += max(RowDensity[row][e] - 1.0, 0.0);
		float k = WarpBudget(extra / PBRW_WARP_NI, mean);
		mean = 0.0;
		[loop] for (uint s = 0; s < PBRW_WARP_NI; s++)
		{
			float d = RowDensity[row][s];
			d = d > 1.0 ? 1.0 + (d - 1.0) * k : d;
			RowDensity[row][s] = d;
			mean += d;
		}
		// A breaker's lip runs along its crest, across the rows: each row catches its edge at its own phase and the edge
		// steps from one row to the next (teeth), however fine the columns. A row's weight is the mean along it, which a
		// lip a few points long barely moves, so the rows a lip crosses (Coarse.w, ShoreTrain::curlNeed; half for the
		// rows beside them) go as fine as the warp allows, the budget below taking them from the rest.
		float curl = 0.0;
		[unroll] for (int dr = -1; dr <= 1; dr++)
		{
			int r = int(row) + dr;
			if (r >= 0 && r < PBRW_WARP_NJ) {
				[loop] for (uint ci = 0; ci < PBRW_WARP_NI; ci++)
					curl = max(curl, saturate(Coarse[l.warp.x + PointIndex(uint2(ci, r))].w) * (dr == 0 ? 1.0 : 0.5));
			}
		}
		RowMean[row] = max(mean / PBRW_WARP_NI, lerp(1.0, Warp.x, curl));
	}
	GroupMemoryBarrierWithGroupSync();
	// Across the rows: the rows the waves take are held to the budget the same way.
	if (row == 0) {
		float mean = 0.0, extra = 0.0;
		[loop] for (uint r = 0; r < PBRW_WARP_NJ; r++)
		{
			mean += RowMean[r];
			extra += max(RowMean[r] - 1.0, 0.0);
		}
		float k = WarpBudget(extra / PBRW_WARP_NJ, mean / PBRW_WARP_NJ);
		[loop] for (uint q = 0; q < PBRW_WARP_NJ; q++)
			RowMean[q] = RowMean[q] > 1.0 ? 1.0 + (RowMean[q] - 1.0) * k : RowMean[q];
	}
	GroupMemoryBarrierWithGroupSync();
	// Each point row's columns.
	if (row < PBRW_WARP_NJ)
		BuildTable(l.warp.y + PBRW_WARP_K + row * PBRW_WARP_K, row);
	// The rows, from their mean densities down the rectangle.
	if (row == 0) {
		float total = 0.0;
		[loop] for (uint n = 1; n < PBRW_WARP_NJ; n++)
			total += 0.5 * (RowMean[n - 1] + RowMean[n]);
		float sum = 0.0;
		uint j = 1;
		[loop] for (uint k = 0; k < PBRW_WARP_K; k++)
		{
			float target = total * k / (PBRW_WARP_K - 1);
			float segment = 0.5 * (RowMean[j - 1] + RowMean[j]);
			[loop] while (j < PBRW_WARP_NJ - 1 && sum + segment < target)
			{
				sum += segment;
				j++;
				segment = 0.5 * (RowMean[j - 1] + RowMean[j]);
			}
			float f = saturate((target - sum) / max(segment, 1e-6));
			WarpTable[l.warp.y + k] = (j - 1 + f) / (PBRW_WARP_NJ - 1);
		}
	}
	// The first level's densities over the means, for the pixels (GridSpacing).
	if (l.warp.z != 0 && row < PBRW_WARP_NJ) {
		float rowsMean = 0.0;
		[loop] for (uint r = 0; r < PBRW_WARP_NJ; r++)
			rowsMean += RowMean[r];
		rowsMean /= PBRW_WARP_NJ;
		// Along the row over the row's own column mean (RowMean is the row's weight among the rows, held to the budget).
		float columnsMean = 0.0;
		[loop] for (uint c = 0; c < PBRW_WARP_NI; c++)
			columnsMean += RowDensity[row][c];
		columnsMean /= PBRW_WARP_NI;
		[loop] for (uint i = 0; i < PBRW_WARP_NI; i++)
			DensityTexture[uint2(i, row)] = float2(RowDensity[row][i] / max(columnsMean, 1e-3), RowMean[row] / max(rowsMean, 1e-3));
	}
}

/// The vertex at grid coordinates `g` (cells), its waves filtered to the spacing to its neighbours.
PBRWaterTess::Vertex Evaluate(float2 g, PBRWaterGrid::Level l)
{
	float3 p = GridPoint(g, l);
	// The spacing's longer side on the plane: the waves shorter than it are filtered out of the displacement.
	float spacing = max(distance(GridPoint(g + float2(1.0, 0.0), l), p), distance(GridPoint(g + float2(0.0, 1.0), l), p));
	float2 absXY = p.xy + FrameBuffer::CameraPosAdjust.xy;
	// Far from the level's water the waves are not evaluated: FlagCS hides the cells there.
	PBRWater::VertexWaves waves = (PBRWater::VertexWaves)0;
	waves.surface.shore = float4(0.0, 0.0, 0.0, p.z);
	float groundAbove = -1e9;
	// The vertices on the edges past the screen's stay on the plane, undisplaced: waves that carry the next row in (or
	// lift it, near the camera) past the margin stretch the edge cell over the screen's edge instead of opening a gap
	// to see under the water through.
	bool skirt = (g.x == 0.0 && l.range.x < -1.0) || (g.x == (float)l.layout.x && l.range.y > 1.0) ||
	             (g.y == 0.0 && l.range.z < -1.0) || (g.y == (float)l.layout.y && l.range.w > 1.0);
	[branch] if (LevelWaterNear(absXY, 1024.0, l.plane.x + FrameBuffer::CameraPosAdjust.z))
	{
		[branch] if (!skirt)
			waves = PBRWater::EvaluateVertexWaves(p, 0.0, max(spacing, 1.0), true);
		// How far the ground stands above the displaced surface here, for FlagCS's test of cells hidden under the terrain.
		float3 surface = p + waves.surface.current + FrameBuffer::CameraPosAdjust.xyz;
		float ground;
		float2 grad;
		if (PBRWater::SampleTerrain(surface.xy, false, ground, grad))
			groundAbove = ground - surface.z;
	}
	PBRWaterTess::Vertex o;
	o.position = p;
	o.river = groundAbove;  // the ground above the surface (FlagCS); Water.hlsl GridVertexFrom clears it
	o.current = waves.surface.current;
	o.previous = waves.surface.previous;
	o.texCoordX = dot(l.texCoordU.xy, absXY) + l.texCoordU.z;
	o.texCoordY = dot(l.texCoordV.xy, absXY) + l.texCoordV.z;
	o.shore = waves.surface.shore;
	o.color = uint2(0x3C003C00, 0x3C003C00);  // white, alpha 1 (half floats)
	return o;
}

[numthreads(8, 8, 1)] void GridCS(uint3 id : SV_DispatchThreadID) {
	PBRWaterGrid::Level l = Levels[Run.x];
	if (any(id.xy > l.layout.xy))
		return;
	Vertices[l.layout.z + PBRWaterGrid::VertexIndex(id.xy, l.layout.x)] = Evaluate(float2(id.xy), l);
}

/**
 * Whether the water of the level at absolute `level` can show in a cell whose displaced corners are `p[4]` (camera-relative):
 * one of the level's cells (SeaLevels, as SeaCovers tests per pixel) under the corners' bounding box, and the ground not
 * well above the water at all four corners (`ground`, Evaluate's height of the ground above the surface). A cell neither
 * covers is drawn collapsed: under the terrain the stencil pass would run its discarding pixel shader (no early depth
 * test) for nothing.
 */
bool WaterCanShow(float3 p[4], float4 ground, float level)
{
	float2 lo = min(min(p[0].xy, p[1].xy), min(p[2].xy, p[3].xy)) + FrameBuffer::CameraPosAdjust.xy;
	float2 hi = max(max(p[0].xy, p[1].xy), max(p[2].xy, p[3].xy)) + FrameBuffer::CameraPosAdjust.xy;
	// Wider than a cell, the box's corners do not reach every cell under it.
	if (any(hi - lo >= 4096.0))
		return true;
	bool covered = false;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		if (LevelCellAt(float2(k & 1 ? hi.x : lo.x, k & 2 ? hi.y : lo.y), level))
			covered = true;
	}
	if (!covered)
		return false;
	// The ground above the water at every corner by more than it can dip between them (slopes up to 1) and two metres.
	float margin = length(hi - lo) + 2.0 * PBRWater::UnitsPerMetre;
	return any(ground < margin);
}

[numthreads(8, 8, 1)] void FlagCS(uint3 id : SV_DispatchThreadID) {
	PBRWaterGrid::Level l = Levels[Run.x];
	if (any(id.xy >= l.layout.xy))
		return;
	uint columns = l.layout.x;
	PBRWaterTess::Vertex a = Vertices[l.layout.z + PBRWaterGrid::VertexIndex(id.xy, columns)];
	PBRWaterTess::Vertex b = Vertices[l.layout.z + PBRWaterGrid::VertexIndex(id.xy + uint2(1, 0), columns)];
	PBRWaterTess::Vertex c = Vertices[l.layout.z + PBRWaterGrid::VertexIndex(id.xy + uint2(0, 1), columns)];
	PBRWaterTess::Vertex d = Vertices[l.layout.z + PBRWaterGrid::VertexIndex(id.xy + uint2(1, 1), columns)];
	float3 corners[4] = { a.position + a.current, b.position + b.current, c.position + c.current, d.position + d.current };
	bool shows = WaterCanShow(corners, float4(a.river, b.river, c.river, d.river), l.plane.x + FrameBuffer::CameraPosAdjust.z);
	// The cell's two triangles, corners (0,0) (1,0) (0,1) and (1,0) (1,1) (0,1); a hidden cell is degenerate.
	uint i00 = l.layout.z + PBRWaterGrid::VertexIndex(id.xy, columns);
	uint i10 = i00 + 1;
	uint i01 = i00 + columns + 1;
	uint i11 = i01 + 1;
	uint4 first = shows ? uint4(i00, i10, i01, i10) : uint4(i00, i00, i00, i00);
	uint2 second = shows ? uint2(i11, i01) : uint2(i00, i00);
	uint at = (l.layout.w + id.y * columns + id.x) * 24;
	CellIndices.Store4(at, first);
	CellIndices.Store2(at + 16, second);
}
