// Ground fog v3 (D194): each cell's two beds from the ground tiles' 8-unit texels under it. 5a1: every floor of its texels
// (both levels), sorted from the lowest and split into clusters where two neighbours in the sort lie more than a level
// apart. The lowest cluster is the base, the next one the upper floor; higher ones are left out. Level 0 is the upper (or
// the only) floor, level 1 the base under it (D195), closed where there is none. A bed is its cluster's highest member,
// rock if that is a rock's top; a draw floor the mean of one cluster, never of two. Each with the share of it fog may form
// on, 5j: times how receptive the place is (Receptivity). Where no tile is resident, the loaded landscape (top only). 6a:
// only cells whose ground changed (BedChanged).

#include "FluidField/FogCommon.hlsli"
#include "FluidField/LandMap.hlsli"

Texture2D<float4> GroundTiles : register(t0);  // x top height, y flags, z lower height, w flags
Texture2D<float2> LandMap : register(t1);
Texture2D<float4> FlowMap : register(t2);  // 5j: Unified Water's Tamriel flowmap (b strength, a mask); HasFlow 0: none
SamplerState LinearSampler : register(s0);
RWTexture2DArray<float4> Bed : register(u0);        // Per level: x height, y fog source share, z kind, w ceiling (5a5, 5d1)
RWTexture2DArray<float2> DrawFloor : register(u1);  // Per level, for the draw: x the mean floor, y the share that carries fog

/** DrawFloor where a level has no floor. */
static const float NO_FLOOR = -1.0e7;

bool TileValid(int2 texel)
{
	const int2 tile = texel >> 7;
	const int4 slot = SlotTiles[(tile.y & (TILE_SLOTS - 1)) * TILE_SLOTS + (tile.x & (TILE_SLOTS - 1))];
	return all(tile >= TileMin) && all(tile < TileMin + TILE_SLOTS) && slot.z != 0 && all(slot.xy == tile);
}

/** 5j: a hollow's depth (the ground round it over its own) from which it is more receptive, and where it is wholly: the
 * 75th and 95th percentiles of the depth over the tiles' may-form texels (tools/fog-issues/steps-5j/hollowstats.txt). */
static const float HOLLOW_FROM = 4.0, HOLLOW_FULL = 24.0;

/** 5j: how readily fog forms at a cell and stays, R_BASE to 1 (FogShare.hlsli): the more of a hollow it is, its ground
 * lower than the tiles' tops round it at 64 and 192 units (rock left out, as hollowstats.py takes them), or the land's own
 * receptivity there (valleys, hilltops, forest, snow by the season: LandReceptivity), whichever is more. */
float Receptivity(float2 centre, float height)
{
	static const float RINGS[2] = { 64.0, 192.0 };
	float sum = 0.0, count = 0.0;
	[unroll] for (int r = 0; r < 2; r++)
	{
		[unroll] for (int k = 0; k < 8; k++)
		{
			const float angle = k * 0.785398;
			const int2 texel = int2(floor((centre + float2(cos(angle), sin(angle)) * RINGS[r]) / TILE_TEXEL));
			if (!TileValid(texel))
				continue;
			const float4 g = GroundTiles.Load(int3(texel & (TILE_SLOTS * 128 - 1), 0));
			if (g.x > -1e6 && !(uint(g.y) & TILE_ROCK)) {
				sum += g.x;
				count += 1.0;
			}
		}
	}
	const float hollow = count >= 6.0 ? sum / count - height : 0.0;
	return max(R_BASE, max(smoothstep(HOLLOW_FROM, HOLLOW_FULL, hollow), HasLand != 0 ? LandReceptivity(LandMap, LandCell, centre, SnowShare) : 0.0));
}

/** 5j: a flowing water's strength where the flowmap has none (outside Tamriel, a mod's river without its own flow textures). */
static const float FLOW_FALLBACK = 0.6;

/** 5j: how still the water at xy is, 1 still to 0 fast: water whose type flows (rivers, LandFlowing) at the strength of
 * Unified Water's flowmap where it has data there, FLOW_FALLBACK where not; lakes, the sea and cell water are still. */
float Stillness(float2 xy)
{
	const float flowing = HasLand != 0 ? LandFlowing(LandMap, LandCell, xy) : 0.0;
	float strength = FLOW_FALLBACK;
	if (HasFlow != 0 && flowing > 0.0) {
		const float2 uv = xy * FlowUV.xy + FlowUV.zw;
		const float4 flow = all(uv >= 0.0) && all(uv <= 1.0) ? FlowMap.SampleLevel(LinearSampler, uv, 1) : 0.0;
		strength = lerp(FLOW_FALLBACK, flow.b, flow.a);
	}
	return 1.0 - flowing * strength;
}

/** A level's bed from its floors' summary: the highest, its flags, how many fog may form on and how many are water; 5d1:
 * its ceiling from the ceilings that count (their sum and number): floor(their mean) + their share of its floors / 2, which
 * TOP 3 clamps the drawn depth by (1e30 where none counts). */
float4 MakeBed(float height, uint flags, float count, float forming, float water, float2 ceilings)
{
	return float4(height, forming / count, (flags & TILE_ROCK) ? KIND_ROCK : water * 2.0 > count ? KIND_WATER :
																								   KIND_GROUND,
		ceilings.y > 0.0 ? floor(ceilings.x / ceilings.y) + 0.5 * ceilings.y / count : 1e30);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Resolution))
		return;
	const int2 cell = CellOf(id.xy);
	// 6a: the textures are toroidal by world cell, so an unchanged cell keeps last step's
	if (!BedChanged(cell))
		return;
	int2 t0, t1;
	BedTexels(cell, t0, t1);

	// A cell is at most 2 x 2 texels (CellSize up to 16), two floors each; 5d1: each floor's texel and level (texel * 2 + 1
	// for the lower one)
	float heights[8], weights[8];
	uint flags[8], origins[8];
	// 5l1: each texel's bilinear weight at the cell's centre: a 12 u cell over 8 u texels straddles them off its centre, so
	// their plain mean sat 2 u up or down the slope, alternating cell by cell (stripes along every slope)
	const float2 centre = (float2(cell) + 0.5) * CellSize;
	uint count = 0;
	[loop] for (int y = t0.y; y <= t1.y; y++)
	{
		[loop] for (int x = t0.x; x <= t1.x; x++)
		{
			if (!TileValid(int2(x, y)))
				continue;
			const float4 g = GroundTiles.Load(int3(int2(x, y) & (TILE_SLOTS * 128 - 1), 0));
			if (g.x < -1e6)
				continue;
			const uint origin = uint((y - t0.y) * 2 + (x - t0.x)) * 2;
			const float2 tent = saturate(1.0 - abs(centre - (float2(x, y) + 0.5) * TILE_TEXEL) / TILE_TEXEL);
			const float weight = max(tent.x * tent.y, 1e-3);
			heights[count] = g.x;
			weights[count] = weight;
			flags[count] = uint(g.y);
			origins[count] = origin;
			count++;
			if (g.z > -1e6) {
				heights[count] = g.z;
				weights[count] = weight;
				flags[count] = uint(g.w);
				origins[count] = origin + 1;
				count++;
			}
		}
	}
	[loop] for (uint i = 1; i < count; i++)
	{
		const float h = heights[i];
		const float wt = weights[i];
		const uint fl = flags[i];
		const uint o = origins[i];
		uint j = i;
		[loop] for (; j > 0; j--)
		{
			if (heights[j - 1] <= h)
				break;
			heights[j] = heights[j - 1];
			weights[j] = weights[j - 1];
			flags[j] = flags[j - 1];
			origins[j] = origins[j - 1];
		}
		heights[j] = h;
		weights[j] = wt;
		flags[j] = fl;
		origins[j] = o;
	}
	// Per cluster: x its floors, y how many fog may form on, z how many are water, w how many carry fog (not rock or steep); and the sum and count of its floors that are not rock (the draw ignores rock and log tops: their own surfaces
	// hide the fog behind them, and the 8-unit map caught them in stripes), its highest member and that one's flags
	float4 counts[2] = { float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0) };
	float4 members[2] = { float4(0.0, 0.0, -1e30, 0.0), float4(0.0, 0.0, -1e30, 0.0) };
	float2 centred[2] = { float2(0.0, 0.0), float2(0.0, 0.0) };  // 5l1: the not-rock floors' weighted sum and weight
	// 5d1: a texel's lower floor in the same cluster as its own upper one is hidden under it (the land under a road mesh,
	// chained to the road through the heights between): it counts for nothing, so the draw floor is the road's, not a mean
	// 12 u under it (the Riverwood road holes)
	bool hidden[8];
	uint cluster = 0;
	[loop] for (uint k = 0; k < count; k++)
	{
		if (heights[k] - heights[max(k, 1) - 1] > LEVEL_STEP)
			cluster++;
		if (cluster > 1)
			break;
		hidden[k] = false;
		[loop] for (uint m = k + 1; (origins[k] & 1) && m < count; m++)
		{
			if (heights[m] - heights[m - 1] > LEVEL_STEP)
				break;
			if (origins[m] == origins[k] - 1) {
				hidden[k] = true;
				break;
			}
		}
		if (hidden[k])
			continue;
		const uint f = flags[k];
		const bool rock = (f & TILE_ROCK) != 0;
		counts[cluster] += float4(1.0, (f & TILE_MAY_FORM) ? 1.0 : 0.0, (f & TILE_WATER) ? 1.0 : 0.0, (f & (TILE_ROCK | TILE_STEEP | (WaterForms != 0 ? 0u : TILE_WATER))) ? 0.0 : 1.0);  // 5j: over water where it forms
		members[cluster].xy += rock ? 0.0 : float2(heights[k], 1.0);
		centred[cluster] += rock ? 0.0 : float2(heights[k], 1.0) * weights[k];
		members[cluster].zw = float2(heights[k], float(f));
	}
	const uint clusters = count == 0 ? 0 : min(cluster, 1) + 1;
	// 5a5, 5d1: each cluster's ceilings (a texel level's gap over its floor is in its flags' higher bits, GroundTiles
	// GAP_SCALE). One counts only over the cluster's top (measured: a ceiling's height over its cluster's top falls under 0
	// or over 12, hardly between)
	float2 ceilings[2] = { float2(0.0, 0.0), float2(0.0, 0.0) };
	cluster = 0;
	[loop] for (uint n = 0; n < count; n++)
	{
		if (heights[n] - heights[max(n, 1) - 1] > LEVEL_STEP)
			cluster++;
		if (cluster > 1)
			break;
		const float ceiling = heights[n] + float(flags[n] >> 5);
		if (!hidden[n] && (flags[n] >> 5) > 0 && ceiling > members[cluster].z + 0.5 * LEVEL_STEP)
			ceilings[cluster] += float2(ceiling, 1.0);
	}

	float4 topBed;
	float2 topFloor;
	float4 lowerBed = float4(0.0, 0.0, KIND_CLOSED, 1e30);
	float2 lowerFloor = float2(NO_FLOOR, 0.0);
	if (clusters > 0) {
		const uint upper = clusters - 1;
		topBed = MakeBed(members[upper].z, uint(members[upper].w), counts[upper].x, counts[upper].y, counts[upper].z, ceilings[upper]);
		topFloor = members[upper].y > 0.0 ? float2(centred[upper].x / centred[upper].y, counts[upper].w / members[upper].y) : float2(NO_FLOOR, 0.0);
		if (upper == 1) {
			lowerBed = MakeBed(members[0].z, uint(members[0].w), counts[0].x, counts[0].y, counts[0].z, ceilings[0]);
			lowerFloor = members[0].y > 0.0 ? float2(centred[0].x / centred[0].y, counts[0].w / members[0].y) : float2(NO_FLOOR, 0.0);
		}
	} else {
		float landForming, landWater;
		const float land = HasLand != 0 ? LandHeight(LandMap, LandCell, (float2(cell) + 0.5) * CellSize, landForming, landWater) : LAND_NONE;
		topBed = land > LAND_NONE ? float4(land, landForming, landWater > 0.5 ? KIND_WATER : KIND_GROUND, 1e30) : float4(0.0, 0.0, KIND_CLOSED, 1e30);
		topFloor = float2(land > LAND_NONE ? land : NO_FLOOR, landForming + landWater);
	}
	// 5j: a ground level's forming share times how receptive the place is, its own top's; water's how still it is (none indoors)
	const float receptive = Receptivity(centre, topBed.x);
	const float still = WaterForms != 0 ? Stillness(centre) : 0.0;
	topBed.y = topBed.z == KIND_WATER ? still : topBed.y * (topBed.z == KIND_GROUND ? receptive : 1.0);
	lowerBed.y = lowerBed.z == KIND_WATER ? still : lowerBed.y * (lowerBed.z == KIND_GROUND ? receptive : 1.0);
	Bed[uint3(id.xy, 0)] = topBed;
	Bed[uint3(id.xy, 1)] = lowerBed;
	DrawFloor[uint3(id.xy, 0)] = topFloor;
	DrawFloor[uint3(id.xy, 1)] = lowerFloor;
}
