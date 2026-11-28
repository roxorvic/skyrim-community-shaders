#pragma once

// 5a2: the ground tile build's core, free of plugin headers (no PCH, globals or CommonLib), so tests/FluidField's
// GroundBuildTest runs it on a job the game dumped.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <utility>
#include <vector>

namespace FluidFieldSim::GroundBuild
{
	constexpr uint32_t TILE_TEXELS = 128;
	constexpr float TEXEL = 8.0f;
	constexpr float NO_GROUND = -1.0e7f;
	/** @brief Texels of input round the tile a job carries; the build reads what it needs of them. */
	constexpr int32_t JOB_MARGIN = 32;
	constexpr int32_t JOB_TEXELS = TILE_TEXELS + 2 * JOB_MARGIN;

	/** @brief The disk cache's tile files (GroundTiles): a header of these, then EncodeTile's bytes. Bump the version when the
	 * build or the format changes: older tiles are ignored, and their folders' tiles removed (TrimCache). */
	constexpr uint32_t CACHE_MAGIC = 0x31544746;  // "FGT1"
	constexpr uint32_t CACHE_VERSION = 28;

	/** @brief Flags (texture channel y), as GroundDebugCS reads them. */
	enum Flag : uint32_t
	{
		FOG_MAY_FORM = 1,
		ROCK = 2,
		STEEP = 4,
		WATER = 8,
		PROVISIONAL = 16  ///< Built before its area settled; rebuilt later
	};

	enum class Kind : uint8_t
	{
		Ground,
		Wall,
		Underside  ///< An overhang's: the floor under it is a second level (D195)
	};

	struct Triangle
	{
		float a[3], b[3], c[3];
		Kind kind;
		bool steep = false;    ///< Ground too steep to carry fog: it sets the height only
		bool flat = false;     ///< A rock's face turned up: ground when it lies under an overhang (a mine entrance's floor)
		bool lean = false;     ///< An underside facing down only a little: one only under a thin top (a lip)
		bool rock = false;     ///< From a solid body's model (rocks, trees, logs, mountains, hollows), whatever its facing
		bool terrain = false;  ///< From a `landscape\` model (dirt cliffs): ground at any height
		bool water = false;    ///< 5d3: a water plane's (`water\` models, fake creeks): ground of the water kind
	};

	/** @brief One tile's inputs, copied on the main thread (GroundTiles::Update). */
	struct Input
	{
		int32_t x = 0, y = 0;
		bool settled = false;   ///< Its area is settled (else every texel is flagged PROVISIONAL)
		bool interior = false;  ///< Indoors: no landscape under the ground
		/** @brief Per texel of the JOB_TEXELS² square round the tile (row by row from its south-west corner): the landscape's
		 * height (NO_GROUND where there is none), or water's over it, and its flags (WATER there). */
		std::vector<float> land;
		std::vector<Triangle> triangles;
		std::vector<Triangle> navmesh;  ///< Indoors, the cell's whole navmesh
	};

	/** @brief Rasterizes one tile: TILE_TEXELS² texels of top height, flags, lower height, flags + gap (GroundTiles). */
	void Build(const Input& a_input, std::vector<float>& o_texels);
	/** @brief 5k5: a job with no surface at all (no triangle, no landscape: an interior's empty tile) builds to every texel no
	 * ground, whatever its navmesh (nothing for it to grow from): Empty fills that without the walk. */
	bool IsEmpty(const Input& a_input);
	void Empty(std::vector<float>& o_texels);
	/** @brief A job as a file (TEMP dumps, the offline harness). */
	bool Save(const std::filesystem::path& a_path, const Input& a_input);
	bool Load(const std::filesystem::path& a_path, Input& o_input);

	/** @brief 5g: a tile's texels, lossless: each channel's float bits as differences along its row, in byte planes, zlib'd. */
	std::vector<uint8_t> EncodeTile(const std::vector<float>& a_texels);
	bool DecodeTile(const uint8_t* a_data, std::size_t a_size, std::vector<float>& o_texels);
	/** @brief 5g: under a_root (the FogGround folder): removes the tiles of folders written by another CACHE_VERSION, then the
	 * least recently used tiles over a_capBytes that are older than a_before; .job files are kept. Returns tiles and bytes removed. */
	std::pair<std::size_t, std::uintmax_t> TrimCache(const std::filesystem::path& a_root, std::uintmax_t a_capBytes, std::filesystem::file_time_type a_before);

	/** @brief 5i: a provisional tile's texels as its settled build of the same inputs gives them (flag 16 off). */
	void Settle(std::vector<float>& io_texels);
	/** @brief 5i: a hash of every input but `settled` (two 64-bit multiply-xorshift lanes over the bytes). */
	uint64_t Hash(const Input& a_input);

	/** @brief 5j: relative heights (the land's mean round a point over its own) from which a valley is more receptive to fog and
	 * where wholly: Tamriel's 75th and 95th percentiles; a hilltop's (under 0) its 25th and 5th, at TOP_SHARE; trees in a
	 * 4,096-unit cell: the median and 90th percentile of cells with trees (tools/fog-issues/steps-5j/landstats.txt). */
	constexpr float VALLEY_FROM = 115.0f, VALLEY_FULL = 350.0f, TOP_FROM = 100.0f, TOP_FULL = 400.0f, TOP_SHARE = 0.6f;
	constexpr float FOREST_FROM = 20.0f, FOREST_FULL = 50.0f, FOREST_SHARE = 0.7f;
	/** @brief 5j: the land's own receptivity to fog, 0 to 1 (LandMap.hlsli LandReceptivity, which adds snow by the season):
	 * the most of a valley (a_round, the land's mean height on rings round it, over a_height), a hilltop (under it) and
	 * forest (a_trees in its cell). */
	float LandReceptivity(float a_height, float a_round, uint32_t a_trees);
}
