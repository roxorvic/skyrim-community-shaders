#include "GroundBuild.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>

namespace FluidFieldSim::GroundBuild
{
	namespace
	{
		constexpr float TILE_UNITS = TILE_TEXELS * TEXEL;
		/** @brief Rock standing less than this over the ground is ground (a log's flat base plate, debris lying on the grass). */
		constexpr float ROCK_RISE = 16.0f;
		/** @brief An underside facing down only a little counts only under a top less than LIP_THICKNESS over it: a curved
		 * lip's steeper faces count, a leaning cliff's face does not (fog drew up it, SS 2508; without them a slab's lip had
		 * holes, SS 2509). */
		constexpr float LIP_THICKNESS = 120.0f;
		/** @brief Texels out to which an underside fills the holes in a curved one (faces too steep to count, texel centres
		 * between its triangles), where the top stands well over the land. */
		constexpr int UNDERSIDE_FILL = 3;
		/** @brief An overhang's underside clears the floor under it by at least this much. */
		constexpr float OVERHANG_CLEARANCE = 40.0f;
		/** @brief A gap under an overhang lower than this is solid (roots, a lip resting on the ground): no level there. */
		constexpr float LEAST_GAP = 24.0f;
		/** @brief The lower level's flags carry the gap over its floor (to the underside) in their higher bits: flags + gap * GAP_SCALE. */
		constexpr float GAP_SCALE = 32.0f;
		/** @brief A slope rising this much per texel on both sides of one is steep (~50 deg); a single step is a ledge, not a slope. */
		constexpr float STEEP_RISE = 1.2f * TEXEL;
		/** @brief Indoors, a mesh floor within this height of the navmesh's is ground (navmeshes float a little over the floor and
		 * ramp over steps). */
		constexpr float NAVMESH_REACH = 48.0f;
		/** @brief Indoors, the navmesh's floor is widened this many texels into the gaps it leaves at walls and props (48 units),
		 * so fog reaches the walls. */
		constexpr int32_t NAVMESH_WIDEN = 6;
		/** @brief Indoors, a rock top this close to a neighbouring ground top is a step's or ledge's edge (its riser's faces), not a
		 * rock: ground (item 9; as rock the draw skipped it and took the floor below, and fog hung over the riser). */
		constexpr float STEP_EDGE = 8.0f;
		constexpr uint32_t JOB_MAGIC = 0x314A4746;  // "FGJ1"

		/** @brief The cross product's z of two edges: twice the triangle's signed area seen from above. */
		float Area2(const float* a_a, const float* a_b, const float* a_c)
		{
			return (a_b[0] - a_a[0]) * (a_c[1] - a_a[1]) - (a_b[1] - a_a[1]) * (a_c[0] - a_a[0]);
		}
	}

	void Build(const Input& a_input, std::vector<float>& o_texels)
	{
		// One texel of margin round the tile, so steepness at its edge sees its neighbours
		constexpr int32_t N = TILE_TEXELS + 2;
		const float originX = a_input.x * TILE_UNITS - TEXEL, originY = a_input.y * TILE_UNITS - TEXEL;
		// Per texel: the top surface; the landscape (or water) under everything; the highest underside under the top, and the
		// floor under that (D195)
		std::vector<float> heights(N * N, NO_GROUND), rock(N * N, NO_GROUND), land(N * N, NO_GROUND), under(N * N, NO_GROUND), lower(N * N, NO_GROUND), lowerRock(N * N, NO_GROUND);
		std::vector<uint8_t> flags(N * N, 0), steepTop(N * N, 0), lowerFlags(N * N, 0), steepLower(N * N, 0);
		// The landscape (or water) under everything, from the job's margin
		constexpr int32_t OFFSET = JOB_MARGIN - 1;
		for (int32_t y = 0; y < N; y++) {
			for (int32_t x = 0; x < N; x++) {
				const std::size_t j = (static_cast<std::size_t>(y + OFFSET) * JOB_TEXELS + (x + OFFSET)) * 2;
				const float height = a_input.land[j];
				if (height <= NO_GROUND)
					continue;
				const std::size_t i = static_cast<std::size_t>(y) * N + x;
				flags[i] = static_cast<uint8_t>(a_input.land[j + 1]);
				heights[i] = land[i] = height;
				lowerFlags[i] = flags[i];
			}
		}
		// Every texel centre inside a triangle, with the triangle's height there
		const auto cover = [&](const Triangle& a_triangle, auto&& a_texel) {
			const float area = Area2(a_triangle.a, a_triangle.b, a_triangle.c);
			if (std::abs(area) < 1e-4f)
				return;
			const float minX = std::min({ a_triangle.a[0], a_triangle.b[0], a_triangle.c[0] }), maxX = std::max({ a_triangle.a[0], a_triangle.b[0], a_triangle.c[0] });
			const float minY = std::min({ a_triangle.a[1], a_triangle.b[1], a_triangle.c[1] }), maxY = std::max({ a_triangle.a[1], a_triangle.b[1], a_triangle.c[1] });
			const int32_t x0 = std::max(0, static_cast<int32_t>(std::ceil((minX - originX) / TEXEL - 0.5f))), x1 = std::min(N - 1, static_cast<int32_t>(std::floor((maxX - originX) / TEXEL - 0.5f)));
			const int32_t y0 = std::max(0, static_cast<int32_t>(std::ceil((minY - originY) / TEXEL - 0.5f))), y1 = std::min(N - 1, static_cast<int32_t>(std::floor((maxY - originY) / TEXEL - 0.5f)));
			for (int32_t y = y0; y <= y1; y++) {
				for (int32_t x = x0; x <= x1; x++) {
					const float p[2] = { originX + (x + 0.5f) * TEXEL, originY + (y + 0.5f) * TEXEL };
					const float wa = Area2(a_triangle.b, a_triangle.c, p) / area;
					const float wb = Area2(a_triangle.c, a_triangle.a, p) / area;
					const float wc = 1.0f - wa - wb;
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					// Outdoors only over the landscape (what hangs past it is not ground); indoors there is none (item 9)
					if (wa >= 0.0f && wb >= 0.0f && wc >= 0.0f && (land[i] > NO_GROUND || a_input.interior))
						a_texel(i, wa * a_triangle.a[2] + wb * a_triangle.b[2] + wc * a_triangle.c[2]);
				}
			}
		};
		// The top: the highest ground, and the highest rock
		for (const auto& triangle : a_input.triangles) {
			if (triangle.kind == Kind::Underside)
				continue;
			cover(triangle, [&](std::size_t i, float z) {
				if (triangle.kind == Kind::Wall)
					rock[i] = std::max(rock[i], z);
				else if (z > heights[i]) {
					heights[i] = z;
					steepTop[i] = triangle.steep;
					flags[i] &= ~WATER;
				}
			});
		}
		// An overhang: the highest underside under the top, clear of the land; then the highest surface well under it
		for (const auto& triangle : a_input.triangles) {
			if (triangle.kind == Kind::Underside)
				cover(triangle, [&](std::size_t i, float z) {
					const float top = std::max(heights[i], rock[i]);
					if (z < top - 1.0f && z > land[i] + OVERHANG_CLEARANCE && !(triangle.lean && top - z > LIP_THICKNESS))
						under[i] = std::max(under[i], z);
				});
		}
		for (int pass = 0; pass < UNDERSIDE_FILL; pass++) {
			std::vector<float> filled(under);
			for (int32_t y = 1; y < N - 1; y++) {
				for (int32_t x = 1; x < N - 1; x++) {
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					const float top = std::max(heights[i], rock[i]);
					if (under[i] > NO_GROUND || land[i] <= NO_GROUND || top < land[i] + 2.0f * OVERHANG_CLEARANCE)
						continue;
					for (int32_t dy = -1; dy <= 1; dy++)
						for (int32_t dx = -1; dx <= 1; dx++) {
							const float z = under[static_cast<std::size_t>(y + dy) * N + (x + dx)];
							if (z > NO_GROUND && z < top - 1.0f && z > land[i] + OVERHANG_CLEARANCE)
								filled[i] = std::max(filled[i], z);
						}
				}
			}
			under.swap(filled);
		}
		for (std::size_t i = 0; i < under.size(); i++)
			if (under[i] > NO_GROUND)
				lower[i] = land[i];
		for (const auto& triangle : a_input.triangles) {
			if (triangle.kind == Kind::Underside)
				continue;
			cover(triangle, [&](std::size_t i, float z) {
				if (under[i] <= NO_GROUND || z > under[i] - OVERHANG_CLEARANCE)
					return;
				if (triangle.kind == Kind::Wall && !triangle.flat)
					lowerRock[i] = std::max(lowerRock[i], z);
				else if (z > lower[i]) {
					lower[i] = z;
					steepLower[i] = triangle.steep;
					lowerFlags[i] &= ~WATER;
				}
			});
		}
		// Rock standing over the ground is the level's top
		for (std::size_t i = 0; i < heights.size(); i++) {
			if (heights[i] > NO_GROUND && rock[i] > heights[i] + ROCK_RISE) {
				heights[i] = rock[i];
				flags[i] = ROCK;
			}
			if (lower[i] > NO_GROUND && lowerRock[i] > lower[i] + ROCK_RISE) {
				lower[i] = lowerRock[i];
				lowerFlags[i] = ROCK;
			}
		}
		// Indoors with a navmesh (item 9, Victor's single plane): each column's lowest navmesh floor, widened into the gaps the
		// navmesh leaves at walls and props (on a grid NAVMESH_WIDEN texels larger each side, so tiles agree at their seams)
		// The navmesh out to where it spreads (NAVMESH_WIDEN texels past the margin), so neighbouring tiles agree
		constexpr float SPREAD = NAVMESH_WIDEN * TEXEL;
		const float min[2] = { originX - SPREAD, originY - SPREAD }, max[2] = { originX + N * TEXEL + SPREAD, originY + N * TEXEL + SPREAD };
		std::vector<Triangle> navmesh;
		for (const auto& triangle : a_input.navmesh)
			if (std::max({ triangle.a[0], triangle.b[0], triangle.c[0] }) >= min[0] && std::min({ triangle.a[0], triangle.b[0], triangle.c[0] }) <= max[0] &&
				std::max({ triangle.a[1], triangle.b[1], triangle.c[1] }) >= min[1] && std::min({ triangle.a[1], triangle.b[1], triangle.c[1] }) <= max[1])
				navmesh.push_back(triangle);
		const bool navmeshed = a_input.interior && !navmesh.empty();
		std::vector<float> navFloor;
		if (navmeshed) {
			constexpr int32_t W = NAVMESH_WIDEN;
			const int32_t M = N + 2 * W;
			const float gridX = originX - W * TEXEL, gridY = originY - W * TEXEL;
			constexpr float NONE = std::numeric_limits<float>::max();
			std::vector<float> grid(static_cast<std::size_t>(M) * M, NONE);
			for (const auto& triangle : navmesh) {
				const float area = Area2(triangle.a, triangle.b, triangle.c);
				if (std::abs(area) < 1e-4f)
					continue;
				const int32_t x0 = std::max(0, static_cast<int32_t>(std::ceil((std::min({ triangle.a[0], triangle.b[0], triangle.c[0] }) - gridX) / TEXEL - 0.5f)));
				const int32_t x1 = std::min(M - 1, static_cast<int32_t>(std::floor((std::max({ triangle.a[0], triangle.b[0], triangle.c[0] }) - gridX) / TEXEL - 0.5f)));
				const int32_t y0 = std::max(0, static_cast<int32_t>(std::ceil((std::min({ triangle.a[1], triangle.b[1], triangle.c[1] }) - gridY) / TEXEL - 0.5f)));
				const int32_t y1 = std::min(M - 1, static_cast<int32_t>(std::floor((std::max({ triangle.a[1], triangle.b[1], triangle.c[1] }) - gridY) / TEXEL - 0.5f)));
				for (int32_t y = y0; y <= y1; y++)
					for (int32_t x = x0; x <= x1; x++) {
						const float p[2] = { gridX + (x + 0.5f) * TEXEL, gridY + (y + 0.5f) * TEXEL };
						const float wa = Area2(triangle.b, triangle.c, p) / area, wb = Area2(triangle.c, triangle.a, p) / area, wc = 1.0f - wa - wb;
						if (wa < 0.0f || wb < 0.0f || wc < 0.0f)
							continue;
						float& cell = grid[static_cast<std::size_t>(y) * M + x];
						cell = std::min(cell, wa * triangle.a[2] + wb * triangle.b[2] + wc * triangle.c[2]);
					}
			}
			for (int pass = 0; pass < W; pass++) {
				std::vector<float> widened(grid);
				for (int32_t y = 1; y < M - 1; y++)
					for (int32_t x = 1; x < M - 1; x++) {
						float& cell = widened[static_cast<std::size_t>(y) * M + x];
						if (cell != NONE)
							continue;
						for (int32_t dy = -1; dy <= 1; dy++)
							for (int32_t dx = -1; dx <= 1; dx++)
								cell = std::min(cell, grid[static_cast<std::size_t>(y + dy) * M + (x + dx)]);
					}
				grid.swap(widened);
			}
			navFloor.assign(heights.size(), NO_GROUND);
			for (int32_t y = 0; y < N; y++)
				for (int32_t x = 0; x < N; x++) {
					const float z = grid[static_cast<std::size_t>(y + W) * M + (x + W)];
					navFloor[static_cast<std::size_t>(y) * N + x] = z == NONE ? NO_GROUND : z;
				}
		}
		// Indoors, a rock top level with ground beside it is a step's edge: ground. Outdoors left as tuned
		// shortcut: indoors only; outdoor ledges may want it too, test them before widening it
		if (a_input.interior) {
			const std::vector<uint8_t> rockFlags(flags);
			for (int32_t y = 1; y < N - 1; y++)
				for (int32_t x = 1; x < N - 1; x++) {
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					if (!(rockFlags[i] & ROCK))
						continue;
					bool edge = false;
					for (int32_t dy = -1; dy <= 1 && !edge; dy++)
						for (int32_t dx = -1; dx <= 1 && !edge; dx++) {
							const std::size_t j = static_cast<std::size_t>(y + dy) * N + (x + dx);
							edge = !(rockFlags[j] & ROCK) && heights[j] > NO_GROUND && std::abs(heights[j] - heights[i]) <= STEP_EDGE;
						}
					if (edge) {
						flags[i] = 0;
						steepTop[i] = 0;
					}
				}
		}
		// Steep: rising on both sides along an axis (a slope, not a ledge's single step), or a steep landscape mesh face
		const auto finish = [&](const std::vector<float>& a_heights, std::size_t i, uint32_t a_flag, bool a_steepFace) {
			for (const std::size_t step : { std::size_t{ 1 }, static_cast<std::size_t>(N) }) {
				const float before = a_heights[i] - a_heights[i - step], after = a_heights[i + step] - a_heights[i];
				if (a_heights[i - step] > NO_GROUND && a_heights[i + step] > NO_GROUND && before * after > 0.0f && std::min(std::abs(before), std::abs(after)) > STEEP_RISE)
					a_flag |= STEEP;
			}
			if (a_steepFace && !(a_flag & ROCK))
				a_flag |= STEEP;
			if (!(a_flag & (ROCK | STEEP | WATER)))
				a_flag |= FOG_MAY_FORM;
			if (!a_input.settled)
				a_flag |= PROVISIONAL;
			return static_cast<float>(a_flag);
		};
		if (navmeshed) {
			// One level: the mesh floor nearest the navmesh's floor. The navmesh only says where (it is a plane over steps, the
			// fog drawn on it floated over the treads); no mesh floor near it, no ground
			std::vector<float> plane(navFloor.size(), NO_GROUND);
			for (std::size_t i = 0; i < plane.size(); i++) {
				if (navFloor[i] <= NO_GROUND)
					continue;
				float nearest = NAVMESH_REACH;
				for (const auto& [height, flag] : { std::pair{ heights[i], flags[i] }, std::pair{ lower[i], lowerFlags[i] } })
					if (height > NO_GROUND && !(flag & ROCK) && std::abs(height - navFloor[i]) < nearest) {
						nearest = std::abs(height - navFloor[i]);
						plane[i] = height;
					}
			}
			for (int32_t y = 0; y < static_cast<int32_t>(TILE_TEXELS); y++)
				for (int32_t x = 0; x < static_cast<int32_t>(TILE_TEXELS); x++) {
					const std::size_t i = static_cast<std::size_t>(y + 1) * N + (x + 1);
					float* out = &o_texels[(static_cast<std::size_t>(y) * TILE_TEXELS + x) * 4];
					out[0] = plane[i];
					out[1] = plane[i] > NO_GROUND ? finish(plane, i, 0, false) : 0.0f;
					out[2] = NO_GROUND;
					out[3] = 0.0f;
				}
			return;
		}
		// The floors' slopes against their neighbours' floors, or their tops where those have none
		std::vector<float> floors(lower);
		for (std::size_t i = 0; i < floors.size(); i++)
			if (floors[i] <= NO_GROUND)
				floors[i] = heights[i];
		for (int32_t y = 0; y < static_cast<int32_t>(TILE_TEXELS); y++) {
			for (int32_t x = 0; x < static_cast<int32_t>(TILE_TEXELS); x++) {
				const std::size_t i = static_cast<std::size_t>(y + 1) * N + (x + 1);
				float* out = &o_texels[(static_cast<std::size_t>(y) * TILE_TEXELS + x) * 4];
				out[0] = heights[i];
				out[1] = heights[i] > NO_GROUND ? finish(heights, i, flags[i], steepTop[i]) : 0.0f;
				// The gap up to the underside, for the draw's ceiling; a gap too low to hold fog is solid
				const float gap = under[i] - lower[i];
				const bool open = lower[i] > NO_GROUND && gap >= LEAST_GAP;
				out[2] = open ? lower[i] : NO_GROUND;
				out[3] = open ? finish(floors, i, lowerFlags[i], steepLower[i]) + GAP_SCALE * std::floor(std::min(gap, 4000.0f)) : 0.0f;
			}
		}
	}

	bool Save(const std::filesystem::path& a_path, const Input& a_input)
	{
		std::ofstream file(a_path, std::ios::binary | std::ios::trunc);
		const auto put = [&](const void* a_data, std::size_t a_size) { file.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_size)); };
		const int32_t header[6] = { static_cast<int32_t>(JOB_MAGIC), JOB_TEXELS, a_input.x, a_input.y, a_input.settled, a_input.interior };
		put(header, sizeof(header));
		put(a_input.land.data(), a_input.land.size() * sizeof(float));
		for (const auto* list : { &a_input.triangles, &a_input.navmesh }) {
			const auto count = static_cast<uint32_t>(list->size());
			put(&count, sizeof(count));
			put(list->data(), list->size() * sizeof(Triangle));
		}
		return static_cast<bool>(file);
	}

	bool Load(const std::filesystem::path& a_path, Input& o_input)
	{
		std::ifstream file(a_path, std::ios::binary);
		const auto get = [&](void* a_data, std::size_t a_size) { return static_cast<bool>(file.read(static_cast<char*>(a_data), static_cast<std::streamsize>(a_size))); };
		int32_t header[6]{};
		if (!get(header, sizeof(header)) || header[0] != static_cast<int32_t>(JOB_MAGIC) || header[1] != JOB_TEXELS)
			return false;
		o_input = Input{ .x = header[2], .y = header[3], .settled = header[4] != 0, .interior = header[5] != 0 };
		o_input.land.resize(static_cast<std::size_t>(JOB_TEXELS) * JOB_TEXELS * 2);
		if (!get(o_input.land.data(), o_input.land.size() * sizeof(float)))
			return false;
		for (auto* list : { &o_input.triangles, &o_input.navmesh }) {
			uint32_t count = 0;
			if (!get(&count, sizeof(count)))
				return false;
			list->resize(count);
			if (!get(list->data(), list->size() * sizeof(Triangle)))
				return false;
		}
		return true;
	}
}
