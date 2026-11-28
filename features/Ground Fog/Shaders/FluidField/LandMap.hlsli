// The loaded landscape round the player (GroundTiles' land map): x height, y flags, 32 units a texel, toroidal, valid within
// LAND_REACH cells of its centre cell. The ground where no tile is resident: shared by FogBedCS, GroundFogCS and GroundDebugCS.

static const float LAND_TEXEL = 32.0, LAND_CELL = 4096.0;
static const int LAND_TEXELS = 1024, LAND_REACH = 2;
static const uint LAND_MAY_FORM = 1, LAND_WATER = 8;
static const uint LAND_FLOWING = 2;  // 5j: water whose type flows (TESWaterForm kEnableFlowmap: rivers)
static const float LAND_NONE = -1.0e6;
/** 5j: a texel's flags plus these times the land's receptivity and its snow's share in 255ths (GroundTiles::UpdateLand). */
static const uint LAND_RECEPTIVE = 16, LAND_SNOW = 4096;

/** Bilinear height at xy, or LAND_NONE off the map; forming, water: its shares fog may form on and that are water. */
float LandHeight(Texture2D<float2> landMap, int2 landCell, float2 xy, out float forming, out float water)
{
	forming = 0.0;
	water = 0.0;
	if (any(abs(int2(floor(xy / LAND_CELL)) - landCell) > LAND_REACH))
		return LAND_NONE;
	const float2 t = xy / LAND_TEXEL - 0.5;
	const int2 base = int2(floor(t));
	const float2 f = t - float2(base);
	float height = 0.0, form = 0.0, wet = 0.0;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		const float2 g = landMap.Load(int3((base + offset) & (LAND_TEXELS - 1), 0));
		const float w = (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y);
		if (g.x < LAND_NONE)
			return LAND_NONE;
		height += g.x * w;
		form += ((uint(g.y) & LAND_MAY_FORM) ? 1.0 : 0.0) * w;
		wet += ((uint(g.y) & LAND_WATER) ? 1.0 : 0.0) * w;
	}
	forming = form;
	water = wet;
	return height;
}

/** 5j: the land's own receptivity to fog at xy, 0 to 1: valleys, hilltops, forest (GroundBuild::LandReceptivity) or its
 * snow's share times snowShare (this season's, Fogginess::SnowShare), whichever is more; bilinear; 0 off the map. */
float LandReceptivity(Texture2D<float2> landMap, int2 landCell, float2 xy, float snowShare)
{
	if (any(abs(int2(floor(xy / LAND_CELL)) - landCell) > LAND_REACH))
		return 0.0;
	const float2 t = xy / LAND_TEXEL - 0.5;
	const int2 base = int2(floor(t));
	const float2 f = t - float2(base);
	float receptive = 0.0;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		const float2 g = landMap.Load(int3((base + offset) & (LAND_TEXELS - 1), 0));
		const uint flags = g.x < LAND_NONE ? 0 : uint(g.y);
		receptive += max(float((flags / LAND_RECEPTIVE) & 255), snowShare * float(flags / LAND_SNOW)) / 255.0 * (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y);
	}
	return receptive;
}

/** 5j: the share of the land at xy that is flowing water (LAND_FLOWING), bilinear; 0 off the map. */
float LandFlowing(Texture2D<float2> landMap, int2 landCell, float2 xy)
{
	if (any(abs(int2(floor(xy / LAND_CELL)) - landCell) > LAND_REACH))
		return 0.0;
	const float2 t = xy / LAND_TEXEL - 0.5;
	const int2 base = int2(floor(t));
	const float2 f = t - float2(base);
	float flowing = 0.0;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		const float2 g = landMap.Load(int3((base + offset) & (LAND_TEXELS - 1), 0));
		flowing += (g.x > LAND_NONE && (uint(g.y) & LAND_FLOWING) ? 1.0 : 0.0) * (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y);
	}
	return flowing;
}
