// 5g: how new the ground under a point is (GroundTiles' youth: 0 long resident, 1 just arrived, 2 not yet), for the fog's
// seeding and its growth out of new ground. Needs the including CB's SlotTiles, TileMin, LandCell, SlotYouth, LandYouth,
// and TILE_SLOTS, TILE_TEXEL.

/** A tile's youth: where resident the earlier arrival of its own upload and its land cell; else its land cell's. o_seed:
 * the youth of the tier the fog lies on there (its own upload, else the land map). */
float TileYouth(int2 tile, out float o_seed)
{
	const int2 land = (tile >> 2) - LandCell + 2;  // 4 tiles a land cell, 5 x 5 cells round LandCell
	const uint l = uint(land.y * 5 + land.x);
	const float landYouth = all(land >= 0) && all(land <= 4) ? LandYouth[l >> 2][l & 3] : 2.0;
	const uint i = uint((tile.y & (TILE_SLOTS - 1)) * TILE_SLOTS + (tile.x & (TILE_SLOTS - 1)));
	const int4 slot = SlotTiles[i];
	const bool resident = all(tile >= TileMin) && all(tile < TileMin + TILE_SLOTS) && slot.z != 0 && all(slot.xy == tile);
	const float tileYouth = SlotYouth[i >> 2][i & 3];
	o_seed = resident ? tileYouth : landYouth;
	return resident ? min(tileYouth, landYouth) : landYouth;
}

/** The share of the fog's thickness grown at xy: each tile's 1 - smoothstep(youth), bilinear between tile centres, so
 * tiles that arrived apart show no seam. Exactly 1 where all four are grown. */
float Grown(float2 xy)
{
	const float2 t = xy / (TILE_TEXEL * 128.0) - 0.5;
	const int2 base = int2(floor(t));
	const float2 f = t - float2(base);
	float young = 0.0, seed;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		young += smoothstep(0.0, 1.0, TileYouth(base + offset, seed)) * (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y);
	}
	return 1.0 - young;
}
