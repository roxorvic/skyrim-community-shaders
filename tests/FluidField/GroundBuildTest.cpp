// 5a2: the ground tile build (GroundBuild) offline. With a job the game dumped (Debug: Dump Ground Jobs, x.y.job beside the
// ground cache): builds it, writes the tile as the cache does, and with the game's cached tile says whether the texels are
// the same byte for byte. With no arguments: built-in checks.
// usage: GroundBuildTest [<x.y.job> <out.bin> [<the cache's x.y.bin>]]

#include "FluidField/GroundBuild.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace FluidFieldSim::GroundBuild;

namespace
{
	constexpr uint32_t CACHE_MAGIC = 0x31544746;  // "FGT1", as GroundTiles writes it

	bool Check(const char* a_case, bool a_pass, const std::string& a_detail)
	{
		std::printf("%-52s %s  %s\n", a_case, a_pass ? "ok  " : "FAIL", a_detail.c_str());
		return a_pass;
	}

	/** @brief A flat triangle pair over a square, as a mesh's faces. */
	void Square(std::vector<Triangle>& o_list, float a_x0, float a_y0, float a_x1, float a_y1, float a_z, Kind a_kind, bool a_rock = false)
	{
		Triangle t{ .a = { a_x0, a_y0, a_z }, .b = { a_x1, a_y0, a_z }, .c = { a_x1, a_y1, a_z }, .kind = a_kind, .rock = a_rock };
		o_list.push_back(t);
		t = Triangle{ .a = { a_x0, a_y0, a_z }, .b = { a_x1, a_y1, a_z }, .c = { a_x0, a_y1, a_z }, .kind = a_kind, .rock = a_rock };
		o_list.push_back(t);
	}

	const float* TexelAt(const std::vector<float>& a_texels, uint32_t a_x, uint32_t a_y)
	{
		return &a_texels[(static_cast<std::size_t>(a_y) * TILE_TEXELS + a_x) * 4];
	}

	int SelfTest()
	{
		bool pass = true;
		// A tile of flat land at 100 with a road on it at 106
		Input input{ .x = 0, .y = 0, .settled = true };
		input.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, 0.0f);
		for (std::size_t i = 0; i < input.land.size(); i += 2)
			input.land[i] = 100.0f;
		Square(input.triangles, 256.0f, 256.0f, 768.0f, 768.0f, 106.0f, Kind::Ground);
		std::vector<float> texels(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
		Build(input, texels);
		const float* road = TexelAt(texels, 64, 64);
		const float* land = TexelAt(texels, 8, 8);
		pass &= Check("1. a road on the land is the top", road[0] == 106.0f && (static_cast<uint32_t>(road[1]) & FOG_MAY_FORM), std::format("road {:.1f} flags {:.0f}, land {:.1f}", road[0], road[1], land[0]));
		// The job file round trip
		const auto path = std::filesystem::temp_directory_path() / "GroundBuildTest.job";
		Input loaded;
		const bool saved = Save(path, input) && Load(path, loaded);
		std::vector<float> again(texels.size());
		if (saved)
			Build(loaded, again);
		std::filesystem::remove(path);
		pass &= Check("1. a saved job builds the same tile", saved && std::memcmp(again.data(), texels.data(), texels.size() * sizeof(float)) == 0, saved ? "loaded" : "could not save or load");
		std::printf("%s\n", pass ? "All cases passed" : "Some cases FAILED");
		return pass ? 0 : 1;
	}
}

int main(int argc, char** argv)
{
	if (argc < 3)
		return SelfTest();
	Input input;
	if (!Load(argv[1], input)) {
		std::fprintf(stderr, "Could not read the job %s\n", argv[1]);
		return 2;
	}
	std::vector<float> texels(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
	Build(input, texels);
	std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
	const uint32_t header[2] = { CACHE_MAGIC, 0 };
	out.write(reinterpret_cast<const char*>(header), sizeof(header));
	out.write(reinterpret_cast<const char*>(texels.data()), static_cast<std::streamsize>(texels.size() * sizeof(float)));
	std::printf("tile (%d, %d), %s, %s: %zu triangles, %zu navmesh triangles\n", input.x, input.y, input.interior ? "interior" : "exterior", input.settled ? "settled" : "provisional", input.triangles.size(), input.navmesh.size());
	if (argc < 4)
		return 0;
	std::ifstream cached(argv[3], std::ios::binary);
	uint32_t cachedHeader[2]{};
	std::vector<float> theirs(texels.size());
	if (!cached.read(reinterpret_cast<char*>(cachedHeader), sizeof(cachedHeader)) || !cached.read(reinterpret_cast<char*>(theirs.data()), static_cast<std::streamsize>(theirs.size() * sizeof(float)))) {
		std::fprintf(stderr, "Could not read the cached tile %s\n", argv[3]);
		return 2;
	}
	std::size_t differ = 0;
	for (std::size_t i = 0; i < texels.size() / 4; i++)
		differ += std::memcmp(&texels[i * 4], &theirs[i * 4], 4 * sizeof(float)) != 0;
	std::printf("against the cache (version %u): %s, %zu of %u texels differ\n", cachedHeader[1], differ ? "DIFFER" : "identical", differ, TILE_TEXELS * TILE_TEXELS);
	return differ ? 1 : 0;
}
