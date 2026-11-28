// 5a2: the ground tile build (GroundBuild) offline. With a job the game dumped (Debug: Dump Ground Jobs, x.y.job beside the
// ground cache): builds it, writes the tile as the cache does, and with the game's cached tile says whether the texels are
// the same byte for byte. With no arguments: built-in checks (5a3: placement-overhaul's stacks).
// usage: GroundBuildTest [<x.y.job> <out.bin> [<the cache's x.y.bin>]]
//        GroundBuildTest --codec <outdir> <cachedir>...  (5g: every old raw tile of each cache folder through EncodeTile and
//                                                          DecodeTile; writes only under outdir)
//        GroundBuildTest --trim <root> <capMiB>          (5g: TrimCache on a FogGround folder, the result printed)

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <stb_image.h>

#include "FluidField/GroundBuild.h"

#include <array>
#include <chrono>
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
	/** @brief 5g: a cache tile's texels: the old raw format (exactly a header and the floats) or the compressed one. */
	bool ReadTile(const std::filesystem::path& a_path, std::vector<float>& o_texels, uint32_t& o_version)
	{
		std::ifstream file(a_path, std::ios::binary | std::ios::ate);
		if (!file)
			return false;
		std::vector<uint8_t> bytes(static_cast<std::size_t>(file.tellg()));
		file.seekg(0);
		uint32_t header[2]{};
		if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) || bytes.size() <= 8)
			return false;
		std::memcpy(header, bytes.data(), sizeof(header));
		o_version = header[1];
		if (header[0] != CACHE_MAGIC)
			return false;
		if (bytes.size() == 8 + static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4 * sizeof(float)) {
			o_texels.resize(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
			std::memcpy(o_texels.data(), bytes.data() + 8, o_texels.size() * sizeof(float));
			return true;
		}
		return DecodeTile(bytes.data() + 8, bytes.size() - 8, o_texels);
	}

	bool WriteTile(const std::filesystem::path& a_path, const std::vector<float>& a_texels)
	{
		const auto packed = EncodeTile(a_texels);
		std::ofstream out(a_path, std::ios::binary | std::ios::trunc);
		const uint32_t header[2] = { CACHE_MAGIC, CACHE_VERSION };
		out.write(reinterpret_cast<const char*>(header), sizeof(header));
		out.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
		return static_cast<bool>(out);
	}

	int Codec(const std::filesystem::path& a_out, int a_count, char** a_folders)
	{
		namespace fs = std::filesystem;
		using Clock = std::chrono::steady_clock;
		constexpr std::size_t RAW_FILE = 8 + static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4 * sizeof(float);
		std::size_t allFailures = 0;
		for (int f = 0; f < a_count; f++) {
			const fs::path folder = a_folders[f];
			const fs::path outFolder = a_out / folder.filename();
			fs::create_directories(outFolder);
			std::size_t tiles = 0, failures = 0, rawBytes = 0, packedBytes = 0;
			double encodeMs = 0.0, decodeMs = 0.0;
			for (const auto& entry : fs::directory_iterator(folder)) {
				if (entry.path().extension() != ".bin" || entry.file_size() != RAW_FILE)
					continue;
				std::vector<float> raw;
				uint32_t version = 0;
				if (!ReadTile(entry.path(), raw, version)) {
					failures++;
					continue;
				}
				const auto t0 = Clock::now();
				const auto packed = EncodeTile(raw);
				encodeMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
				const auto target = outFolder / entry.path().filename();
				std::vector<float> back;
				const auto t1 = Clock::now();
				DecodeTile(packed.data(), packed.size(), back);
				decodeMs += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
				back.clear();
				const bool ok = WriteTile(target, raw) && ReadTile(target, back, version);
				tiles++;
				rawBytes += raw.size() * sizeof(float);
				packedBytes += packed.size();
				if (!ok || back.size() != raw.size() || std::memcmp(back.data(), raw.data(), raw.size() * sizeof(float)) != 0)
					failures++;
			}
			std::printf("%s: %zu tiles, %zu failures, %.1f KiB a tile, %.1fx, encode %.2f ms, decode %.2f ms\n", folder.filename().string().c_str(), tiles, failures,
				tiles ? static_cast<double>(packedBytes) / 1024.0 / static_cast<double>(tiles) : 0.0, packedBytes ? static_cast<double>(rawBytes) / static_cast<double>(packedBytes) : 0.0,
				tiles ? encodeMs / static_cast<double>(tiles) : 0.0, tiles ? decodeMs / static_cast<double>(tiles) : 0.0);
			allFailures += failures;
		}
		return allFailures ? 1 : 0;
	}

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

	/** @brief 5a3: a surface of a stack, as placement-overhaul's stackwalk.py writes it. */
	struct Layer
	{
		float z;
		char face;  ///< 'u' up, 'd' down, 's' side
		bool rock;
	};

	/** @brief A stack over the whole tile (outdoors its first surface is the landscape); navmesh squares on it at onIt, and
	 * beside it (900 u east of the probed texel) at beside. Returns the probed texel's levels. */
	std::array<float, 4> Stack(const std::vector<Layer>& a_stack, bool a_interior, const std::vector<float>& a_onIt, const std::vector<float>& a_beside)
	{
		Input input{ .x = 0, .y = 0, .settled = true, .interior = a_interior };
		input.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, 0.0f);
		for (std::size_t i = 0; i < input.land.size(); i += 2)
			input.land[i] = a_interior ? NO_GROUND : a_stack[0].z;
		for (std::size_t k = a_interior ? 0 : 1; k < a_stack.size(); k++) {
			const Layer& l = a_stack[k];
			const Kind kind = l.face == 'd' ? Kind::Underside : l.face == 'u' && !l.rock ? Kind::Ground :
			                                                                               Kind::Wall;
			const std::size_t first = input.triangles.size();
			Square(input.triangles, 0.0f, 0.0f, 1024.0f, 1024.0f, l.z, kind, l.rock);
			for (std::size_t t = first; t < input.triangles.size(); t++)
				input.triangles[t].flat = l.face == 'u' && l.rock;
		}
		for (const float z : a_onIt)
			Square(input.navmesh, 0.0f, 0.0f, 1024.0f, 1024.0f, z, Kind::Ground);
		for (const float z : a_beside)
			Square(input.navmesh, 1416.0f, 0.0f, 1900.0f, 1024.0f, z, Kind::Ground);
		std::vector<float> texels(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
		Build(input, texels);
		const float* t = TexelAt(texels, 64, 64);
		return { t[0], t[1], t[2], t[3] };
	}

	/** @brief 5i7: the job built provisional then Settle'd equals it built settled (bytes), and the hash ignores `settled`. */
	bool SettlesInPlace(Input a_input)
	{
		std::vector<float> provisional(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4), settled(provisional.size());
		a_input.settled = false;
		Build(a_input, provisional);
		const uint64_t hash = Hash(a_input);
		a_input.settled = true;
		Build(a_input, settled);
		Settle(provisional);
		return hash == Hash(a_input) && std::memcmp(provisional.data(), settled.data(), settled.size() * sizeof(float)) == 0;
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

		// 5a3: placement-overhaul's stacks (stackwalk.py, Victor's 30 u): the floors kept, from the lowest; and the lower
		// level's gap where the walk gives one
		struct Case
		{
			const char* name;
			std::vector<Layer> stack;
			bool interior;
			std::vector<float> onIt, beside, want;
			float lowerGap;
		};
		const std::vector<Case> cases = {
			{ "bridge: road, deck, rafters", { { 0, 'u', false }, { 200, 'd', false }, { 226, 'u', false }, { 390, 'd', true }, { 404, 'u', true } }, false, {}, {}, { 0, 226 }, 200 },
			{ "bridge: road, deck, rail on it", { { 0, 'u', false }, { 200, 'd', false }, { 226, 'u', false }, { 260, 'u', true } }, false, {}, {}, { 0 }, 0 },
			{ "hall block: floor, ceiling, cap, vault", { { 532, 'u', false }, { 1485, 'd', false }, { 1577, 'u', false }, { 2345, 'd', false }, { 2800, 's', false } }, true, { 535 }, {}, { 532 }, 0 },
			{ "hall control: floor, ceiling, cap", { { 545, 'u', false }, { 1250, 'd', false }, { 1577, 'u', false } }, true, { 548 }, {}, { 545 }, 0 },
			{ "the blob's ledge, navigable floor at 520 beside", { { 638, 'u', false }, { 1221, 'd', false }, { 1283, 'u', false } }, true, {}, { 520 }, {}, 0 },
			{ "floor level with the navmesh beside it", { { 540, 'u', false }, { 1221, 'd', false } }, true, {}, { 520 }, { 540 }, 0 },
			{ "floor between two navmeshed levels", { { 200, 'u', false } }, true, {}, { 260, 0 }, {}, 0 },
			{ "sunken floor 60 u under the navmesh", { { 200, 'u', false } }, true, {}, { 260 }, { 200 }, 0 },
			{ "ceiling piece alone, navmesh beside at 520", { { 1283, 'u', false } }, true, {}, { 520 }, {}, 0 },
			{ "pit 300 u under the navmeshed floor", { { 220, 'u', false } }, true, {}, { 520 }, { 220 }, 0 },
			{ "cell with no navmesh at all", { { 0, 'u', false }, { 280, 'd', false }, { 300, 'u', false } }, true, {}, {}, { 0 }, 0 },
			// 5d4: a gallery joined to no floor that is not raised keeps no fog (test 6 joins one)
			{ "gallery over a hall, both navmeshed", { { 0, 'u', false }, { 280, 'd', false }, { 300, 'u', false }, { 900, 'd', false } }, true, { 2, 303 }, {}, { 0 }, 0 },
			{ "three navmeshed floors", { { 0, 'u', false }, { 280, 'd', false }, { 300, 'u', false }, { 580, 'd', false }, { 600, 'u', false } }, true, { 2, 303, 602 }, {}, { 0 }, 0 },
			{ "low platform 57 u over the navmesh", { { 0, 'u', false }, { 1, 'd', false }, { 60, 'u', false } }, true, { 3 }, {}, {}, 0 },
			{ "a step 27 u over the navmesh", { { 0, 'u', false }, { 1, 'd', false }, { 30, 'u', false } }, true, { 3 }, {}, { 30 }, 0 },
			{ "a floor 28 u over the navmesh beside it", { { 548, 'u', false } }, true, {}, { 520 }, { 548 }, 0 },
			{ "a floor 32 u over the navmesh beside it", { { 552, 'u', false } }, true, {}, { 520 }, {}, 0 },
			{ "boulder on the land", { { 0, 'u', false }, { -20, 'd', true }, { 80, 'u', true } }, false, {}, {}, {}, 0 },
			{ "rock overhang over the land", { { 0, 'u', false }, { 120, 'd', true }, { 180, 'u', true } }, false, {}, {}, { 0 }, 0 },
			{ "terrain ledge over the land", { { 0, 'u', false }, { 150, 'd', false }, { 200, 'u', false } }, false, {}, {}, { 0, 200 }, 150 },
			{ "road mesh on the land", { { 0, 'u', false }, { 6, 'u', false } }, false, {}, {}, { 6 }, 0 },
			{ "a mesh floor under the land", { { 0, 'u', false }, { -100, 'u', false } }, false, {}, {}, { 0 }, 0 },
			{ "table (furniture) on a floor", { { 0, 'u', false }, { 34, 'd', true }, { 40, 'u', true } }, true, { 3 }, {}, { 0 }, 0 },
			{ "pillar with a bottom, navmesh round it", { { 0, 'u', false }, { 1, 'd', false }, { 300, 'u', false } }, true, { 3 }, {}, {}, 0 },
			{ "canopy with no underside faces", { { 0, 'u', false }, { 150, 'u', false } }, false, {}, {}, { 0, 150 }, 150 },
			{ "deck over deck over floor", { { 0, 'u', false }, { 180, 'd', false }, { 200, 'u', false }, { 380, 'd', false }, { 400, 'u', false } }, false, {}, {}, { 0, 200 }, 180 },
			// The 11-26 17:03 hole log's sample texels, as built "top out of reach": a hall block under the vault (-6396, 1028)
			// and a floor under a wall face and a ceiling piece (-6204, 316)
			{ "hole log (-6396, 1028), navmesh 547", { { 542.1f, 'u', false }, { 1485.2f, 'd', false }, { 1576.6f, 'u', false }, { 2418.9f, 'd', false }, { 2768.2f, 'u', false } }, true, { 547.2f }, {}, { 542.1f }, 0 },
			{ "hole log (-6204, 316), navmesh 522", { { 503.1f, 'u', false }, { 512, 'u', false }, { 564.2f, 's', false }, { 570.4f, 'u', false }, { 1409.9f, 'd', false }, { 1501.4f, 'u', false } }, true, { 521.9f }, {}, { 512 }, 0 },
		};
		int good = 0;
		for (const auto& c : cases) {
			const auto t = Stack(c.stack, c.interior, c.onIt, c.beside);
			std::vector<float> got;
			if (t[2] > NO_GROUND)
				got.push_back(t[2]);
			if (t[0] > NO_GROUND && !(static_cast<uint32_t>(t[1]) & ROCK))
				got.push_back(t[0]);
			const float gap = t[2] > NO_GROUND ? std::floor(t[3] / 32.0f) : 0.0f;
			const bool ok = got == c.want && gap == c.lowerGap;
			good += ok;
			if (!ok)
				Check(c.name, false, std::format("floors {} {}, gap {:.0f}; want {} {}, gap {:.0f}", got.size() > 0 ? got[0] : 0.0f, got.size() > 1 ? got[1] : 0.0f, gap, c.want.size() > 0 ? c.want[0] : 0.0f, c.want.size() > 1 ? c.want[1] : 0.0f, c.lowerGap));
		}
		pass &= Check("2. stacks give the wanted floors", good == static_cast<int>(cases.size()), std::format("{} of {}", good, cases.size()));

		// The fallback: a floor over the tile's west half at 0, nothing over its east half, the navmesh at 2 over all of it
		Input hole{ .x = 0, .y = 0, .settled = true, .interior = true };
		hole.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, NO_GROUND);
		Square(hole.triangles, -256.0f, -256.0f, 512.0f, 1280.0f, 0.0f, Kind::Ground);
		Square(hole.navmesh, -256.0f, -256.0f, 1280.0f, 1280.0f, 2.0f, Kind::Ground);
		Build(hole, texels);
		const float near = TexelAt(texels, 64 + 31, 64)[0], far = TexelAt(texels, 64 + 33, 64)[0];
		pass &= Check("3. holes under the navmesh grow in from floors", near == 2.0f && far <= NO_GROUND, std::format("32 texels in {:.1f}, 34 in {:.0f}", near, far));
		// 5d2: a straight stair (8 treads 32 u deep, 20 u rise) up from a landing, its navmesh a ramp over the nosings, over a
		// pit floor 200 u below (navmeshed too): every tread texel's floor is the ramp's height, one level over the pit's floor
		Input stair{ .x = 0, .y = 0, .settled = true, .interior = true };
		stair.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, NO_GROUND);
		Square(stair.triangles, -256.0f, -256.0f, 256.0f, 1280.0f, 0.0f, Kind::Ground);
		Square(stair.navmesh, -256.0f, -256.0f, 256.0f, 1280.0f, 2.0f, Kind::Ground);
		Square(stair.triangles, 256.0f, -256.0f, 1280.0f, 1280.0f, -200.0f, Kind::Ground);
		Square(stair.navmesh, 256.0f, -256.0f, 1280.0f, 1280.0f, -198.0f, Kind::Ground);
		for (int k = 0; k < 8; k++)
			Square(stair.triangles, 256.0f + 32.0f * k, 256.0f, 288.0f + 32.0f * k, 768.0f, 20.0f * (k + 1), Kind::Ground);
		const auto ramp = [](float a_x) { return 20.0f + 20.0f * (a_x - 256.0f) / 32.0f; };
		stair.navmesh.push_back(Triangle{ .a = { 256.0f, 256.0f, ramp(256.0f) }, .b = { 512.0f, 256.0f, ramp(512.0f) }, .c = { 512.0f, 768.0f, ramp(512.0f) }, .kind = Kind::Ground });
		stair.navmesh.push_back(Triangle{ .a = { 256.0f, 256.0f, ramp(256.0f) }, .b = { 512.0f, 768.0f, ramp(512.0f) }, .c = { 256.0f, 768.0f, ramp(256.0f) }, .kind = Kind::Ground });
		Build(stair, texels);
		float offRamp = 0.0f;
		bool floorBelow = true;
		for (uint32_t x = 33; x < 64; x++) {
			const float* tread = TexelAt(texels, x, 64);
			offRamp = std::fmax(offRamp, std::abs(tread[0] - ramp((x + 0.5f) * TEXEL)));
			floorBelow = floorBelow && tread[2] == -200.0f;
		}
		pass &= Check("4. a stair's floors follow its navmesh ramp", offRamp < 0.5f && floorBelow, std::format("most off the ramp {:.2f}, the floor below kept {}", offRamp, floorBelow ? "everywhere" : "NOT everywhere"));
		// 5d3: a water plane 20 u over a cave floor (the navmesh on the floor): the water is the floor, of the water kind
		Input pool{ .x = 0, .y = 0, .settled = true, .interior = true };
		pool.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, NO_GROUND);
		Square(pool.triangles, -256.0f, -256.0f, 1280.0f, 1280.0f, 0.0f, Kind::Ground);
		Square(pool.triangles, 256.0f, 256.0f, 768.0f, 768.0f, 20.0f, Kind::Ground);
		pool.triangles[pool.triangles.size() - 1].water = pool.triangles[pool.triangles.size() - 2].water = true;
		Square(pool.navmesh, -256.0f, -256.0f, 1280.0f, 1280.0f, 2.0f, Kind::Ground);
		Build(pool, texels);
		const float* wet = TexelAt(texels, 64, 64);
		const uint32_t wetFlags = static_cast<uint32_t>(wet[1]) & 31;
		pass &= Check("5. a water plane is ground of the water kind", wet[0] == 20.0f && (wetFlags & WATER) && !(wetFlags & FOG_MAY_FORM) && wet[2] <= NO_GROUND, std::format("top {:.1f} flags {}, lower {:.0f}", wet[0], wetFlags, wet[2]));
		// 5d4: a gallery 300 u over a hall (both navmeshed) keeps its fog only when a ramp joins it to the hall
		for (const bool joined : { false, true }) {
			Input hall{ .x = 0, .y = 0, .settled = true, .interior = true };
			hall.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, NO_GROUND);
			Square(hall.triangles, -256.0f, -256.0f, 1280.0f, 1280.0f, 0.0f, Kind::Ground);
			Square(hall.navmesh, -256.0f, -256.0f, 1280.0f, 1280.0f, 2.0f, Kind::Ground);
			Square(hall.triangles, 128.0f, 256.0f, 512.0f, 768.0f, 280.0f, Kind::Underside);
			Square(hall.triangles, 128.0f, 256.0f, 512.0f, 768.0f, 300.0f, Kind::Ground);
			Square(hall.navmesh, 128.0f, 256.0f, 512.0f, 768.0f, 302.0f, Kind::Ground);
			if (joined)
				for (auto* list : { &hall.triangles, &hall.navmesh }) {
					const float lift = list == &hall.navmesh ? 2.0f : 0.0f;
					list->push_back(Triangle{ .a = { 512.0f, 256.0f, 300.0f + lift }, .b = { 812.0f, 256.0f, lift }, .c = { 812.0f, 768.0f, lift }, .kind = Kind::Ground });
					list->push_back(Triangle{ .a = { 512.0f, 256.0f, 300.0f + lift }, .b = { 812.0f, 768.0f, lift }, .c = { 512.0f, 768.0f, 300.0f + lift }, .kind = Kind::Ground });
				}
			Build(hall, texels);
			const float* deck = TexelAt(texels, 40, 64);
			const bool kept = deck[0] == 300.0f && deck[2] == 0.0f;
			pass &= Check(joined ? "6. a gallery joined to the hall keeps its fog" : "6. a gallery joined to nothing keeps none", kept == joined, std::format("top {:.0f}, lower {:.0f}", deck[0], deck[2]));
		}
		// 5d5: a floor 32 u over the navmesh beside it (cut by RAISED) is an obstacle at its own height, not a hole
		const auto cut = Stack({ { 552, 'u', false } }, true, {}, { 520 });
		pass &= Check("7. a cut floor is an obstacle at its height", cut[0] == 552.0f && (static_cast<uint32_t>(cut[1]) & ROCK), std::format("top {:.1f} flags {:.0f}", cut[0], cut[1]));
		pass &= Check("8. a provisional tile settled in place equals its settled build", SettlesInPlace(input), "flat land and road");
		// 9. 5j: the land's receptivity: none on an open slope, most in a deep valley, less on a hilltop, forest by its share
		const float slope = LandReceptivity(100.0f, 100.0f, 0), valley = LandReceptivity(0.0f, VALLEY_FULL, 0), top = LandReceptivity(TOP_FULL, 0.0f, 0);
		const float forest = LandReceptivity(0.0f, 0.0f, 200);
		pass &= Check("9. land receptivity", slope == 0.0f && valley == 1.0f && top == TOP_SHARE && forest == FOREST_SHARE,
			std::format("slope {:.2f}, valley {:.2f}, top {:.2f}, forest {:.2f}", slope, valley, top, forest));
		// 10. 5k1: case 4's stair with 6 u planks (an underside under each tread) holds no fog: its texels keep the pit floor
		// under it; with a floor 10 u under each plank (a stair on a base) it is solid and keeps its ramp, as case 4
		for (const bool base : { false, true }) {
			Input open = stair;
			for (int k = 0; k < 8; k++) {
				Square(open.triangles, 256.0f + 32.0f * k, 256.0f, 288.0f + 32.0f * k, 768.0f, 20.0f * (k + 1) - 6.0f, Kind::Underside);
				if (base)
					Square(open.triangles, 256.0f + 32.0f * k, 256.0f, 288.0f + 32.0f * k, 768.0f, 20.0f * (k + 1) - 16.0f, Kind::Ground);
			}
			Build(open, texels);
			uint32_t treads = 0, cleared = 0;
			for (uint32_t x = 33; x < 64; x++) {
				const float* tread = TexelAt(texels, x, 64);
				treads++;
				cleared += tread[0] == -200.0f && tread[2] <= NO_GROUND && !(static_cast<uint32_t>(tread[1]) & ROCK);
			}
			pass &= Check(base ? "10. a stair on a base under its planks keeps its ramp" : "10. an open stair holds no fog (the pit floor under it)", base ? cleared == 0 : cleared == treads,
				std::format("{} of {} tread texels show the floor under the stair", cleared, treads));
		}
		// 11. 5k5: an empty job (no triangle, no landscape; a navmesh over part of it) is IsEmpty, and Empty gives Build's bytes,
		// settled or provisional; a job with one triangle is not empty
		Input empty{ .x = 0, .y = 0, .settled = true, .interior = true };
		empty.land.assign(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2, NO_GROUND);
		Square(empty.navmesh, 128.0f, 128.0f, 512.0f, 512.0f, 2.0f, Kind::Ground);
		std::vector<float> fast(texels.size());
		Empty(fast);
		bool same = IsEmpty(empty);
		for (const bool settled : { true, false }) {
			empty.settled = settled;
			Build(empty, texels);
			same = same && std::memcmp(fast.data(), texels.data(), texels.size() * sizeof(float)) == 0;
		}
		Input one = empty;
		Square(one.triangles, 2000.0f, 2000.0f, 2008.0f, 2008.0f, 0.0f, Kind::Ground);
		pass &= Check("11. an empty job's fast path equals its build", same && !IsEmpty(one), same ? "same bytes, settled and provisional" : "DIFFER");
		std::printf("%s\n", pass ? "All cases passed" : "Some cases FAILED");
		return pass ? 0 : 1;
	}
}

int main(int argc, char** argv)
{
	if (argc >= 4 && std::string(argv[1]) == "--codec")
		return Codec(argv[2], argc - 3, argv + 3);
	if (argc == 4 && std::string(argv[1]) == "--trim") {
		const auto [tiles, bytes] = TrimCache(argv[2], static_cast<std::uintmax_t>(std::atof(argv[3]) * 1048576.0), std::filesystem::file_time_type::clock::now());
		std::printf("trim: %zu tiles, %ju bytes removed\n", tiles, bytes);
		return 0;
	}
	if (argc < 3)
		return SelfTest();
	Input input;
	if (!Load(argv[1], input)) {
		std::fprintf(stderr, "Could not read the job %s\n", argv[1]);
		return 2;
	}
	std::vector<float> texels(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
	Build(input, texels);
	if (!WriteTile(argv[2], texels))
		std::fprintf(stderr, "Could not write %s\n", argv[2]);
	std::printf("tile (%d, %d), %s, %s: %zu triangles, %zu navmesh triangles\n", input.x, input.y, input.interior ? "interior" : "exterior", input.settled ? "settled" : "provisional", input.triangles.size(), input.navmesh.size());
	std::printf("provisional settled in place equals the settled build: %s\n", SettlesInPlace(input) ? "yes" : "NO");
	if (argc < 4)
		return 0;
	uint32_t cachedVersion = 0;
	std::vector<float> theirs;
	if (!ReadTile(argv[3], theirs, cachedVersion) || theirs.size() != texels.size()) {
		std::fprintf(stderr, "Could not read the cached tile %s\n", argv[3]);
		return 2;
	}
	std::size_t differ = 0;
	for (std::size_t i = 0; i < texels.size() / 4; i++)
		differ += std::memcmp(&texels[i * 4], &theirs[i * 4], 4 * sizeof(float)) != 0;
	std::printf("against the cache (version %u): %s, %zu of %u texels differ\n", cachedVersion, differ ? "DIFFER" : "identical", differ, TILE_TEXELS * TILE_TEXELS);
	return differ ? 1 : 0;
}
