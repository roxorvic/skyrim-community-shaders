#include "GroundBuild.h"

// 5g: stb's zlib (stb_image's own implementation lives in Utils/UI.cpp; the test defines it)
#include <stb_image.h>
#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>

#include <emmintrin.h>

// Value-safe floats under the plugin's /fp:fast: the output must not depend on codegen (GroundBuildTest compares bytes)
#pragma float_control(precise, on)
#pragma fp_contract(off)

namespace FluidFieldSim::GroundBuild
{
	namespace
	{
		constexpr float TILE_UNITS = TILE_TEXELS * TEXEL;
		/** @brief 5a3: a floor is an up-facing ground surface with nothing over it for this much headroom; with something
		 * closer it is buried (a higher floor takes over, or the column is an obstacle there). */
		constexpr float HEADROOM = 24.0f;
		/** @brief Rock or a wall face standing less than this over a floor does not bury it (a log's flat base plate, debris). */
		constexpr float ROCK_RISE = 16.0f;
		/** @brief Each level's flags carry the gap over its floor (to its ceiling) in their higher bits: flags + gap * GAP_SCALE
		 * (5a3: the upper level's too, 0 where nothing is over it). */
		constexpr float GAP_SCALE = 32.0f;
		/** @brief A slope rising this much per texel on both sides of one is steep (~50 deg); a single step is a ledge, not a slope. */
		constexpr float STEEP_RISE = 1.2f * TEXEL;
		/** @brief Indoors, a mesh floor within this height of a navmesh layer is ground (navmeshes float a little over the floor
		 * and ramp over steps). */
		constexpr float NAVMESH_REACH = 48.0f;
		/** @brief Indoors, the navmesh's layers are widened this many texels into the gaps it leaves at walls and props (48
		 * units), so fog reaches the walls. */
		constexpr int32_t NAVMESH_WIDEN = 6;
		/** @brief Navmesh layers kept a texel (a fourth storey's is dropped). */
		constexpr int NAVMESH_LAYERS = 4;
		/** @brief 5d2: indoors, a navmesh triangle facing up less than this (sloping over 7.5 deg) is a stair's or a ramp's: the
		 * floors near it take its height (BFB01, measured: the floors' spread round their navmesh grows from 2.5 deg and levels
		 * off from 7.5). */
		constexpr float RAMP_FACING = 0.9914f;
		/** @brief 5a3 (Victor, 2026-11-26): indoors, a floor with no navmesh on it counts only up to this over the navigable
		 * floor beside it (the nearest point of the navmesh's surface), however far away that is. */
		constexpr float RAISED = 30.0f;
		/** @brief A floor more than RAISED under its nearest navmesh point is judged against the nearest navmesh surface not
		 * over it, if that is no more than this many times as far (where two bracket a floor, the lower decides); with none,
		 * it is a sunken floor and counts. Placeholder. */
		constexpr float BRACKET = 2.0f;
		/** @brief 5d4: indoors, a floor more than RAISED over the lowest navmesh within this many texels (128 u) of it is raised (a
		 * gallery's, a platform's edge); floors joined within a level keep fog only with one that is not. */
		constexpr int32_t GALLERY_REACH = 16;
		/** @brief Under a navmesh triangle where no floor counts, the navmesh's own height is the floor, grown in from a floor
		 * beside it within this (a level) each texel, in at most GROW_PASSES passes (the job's margin). */
		constexpr float GROW_STEP = 24.0f;
		constexpr int GROW_PASSES = JOB_MARGIN;
		/** @brief Indoors, a rock top this close to a neighbouring ground top is a step's or ledge's edge (its riser's faces), not a
		 * rock: ground (item 9; as rock the draw skipped it and took the floor below, and fog hung over the riser). */
		constexpr float STEP_EDGE = 8.0f;
		/** @brief 5k1: indoors, a stair is open (thin treads with air under them) where a face down lies within this under its
		 * navmesh ramp and nothing within HEADROOM under the lowest such face (the 5i shaft's tread undersides, measured: 0-28 u
		 * under the ramp; tools/fog-issues/steps-5k/stairs.txt). Open stairs hold no fog: it would spill through their gaps. */
		constexpr float TREAD_UNDER = 32.0f;
		constexpr float NONE = std::numeric_limits<float>::max();
		constexpr uint32_t JOB_MAGIC = 0x324A4746;  // "FGJ2" (5d3: Triangle has water)

		/** @brief The cross product's z of two edges: twice the triangle's signed area seen from above. */
		float Area2(const float* a_a, const float* a_b, const float* a_c)
		{
			return (a_b[0] - a_a[0]) * (a_c[1] - a_a[1]) - (a_b[1] - a_a[1]) * (a_c[0] - a_a[0]);
		}

		float Dot(const float* a_u, const float* a_v)
		{
			return a_u[0] * a_v[0] + a_u[1] * a_v[1] + a_u[2] * a_v[2];
		}

		/** @brief The point of a (non-degenerate) triangle nearest a point (Ericson, Real-Time Collision Detection, 5.1.5). */
		std::array<float, 3> Closest(const float* a_p, const Triangle& a_t)
		{
			const float* a = a_t.a;
			const float* b = a_t.b;
			const float* c = a_t.c;
			const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, ac[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
			const auto at = [&](float a_v, float a_w) { return std::array{ a[0] + ab[0] * a_v + ac[0] * a_w, a[1] + ab[1] * a_v + ac[1] * a_w, a[2] + ab[2] * a_v + ac[2] * a_w }; };
			const float ap[3] = { a_p[0] - a[0], a_p[1] - a[1], a_p[2] - a[2] };
			const float d1 = Dot(ab, ap), d2 = Dot(ac, ap);
			if (d1 <= 0.0f && d2 <= 0.0f)
				return at(0.0f, 0.0f);
			const float bp[3] = { a_p[0] - b[0], a_p[1] - b[1], a_p[2] - b[2] };
			const float d3 = Dot(ab, bp), d4 = Dot(ac, bp);
			if (d3 >= 0.0f && d4 <= d3)
				return at(1.0f, 0.0f);
			const float vc = d1 * d4 - d3 * d2;
			if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
				return at(d1 / (d1 - d3), 0.0f);
			const float cp[3] = { a_p[0] - c[0], a_p[1] - c[1], a_p[2] - c[2] };
			const float d5 = Dot(ab, cp), d6 = Dot(ac, cp);
			if (d6 >= 0.0f && d5 <= d6)
				return at(0.0f, 1.0f);
			const float vb = d5 * d2 - d1 * d6;
			if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
				return at(0.0f, d2 / (d2 - d6));
			const float va = d3 * d6 - d5 * d4;
			if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f) {
				const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
				return at(1.0f - w, w);
			}
			const float denominator = 1.0f / (va + vb + vc);
			return at(vb * denominator, vc * denominator);
		}

		/** @brief Calls a_texel(x, y, z) for each texel centre in [a_lo, a_hi]² (origin a_origin) inside a triangle seen from
		 * above: the box scan's own test, run only on each row's span from the edges, a texel of slack each side. */
		template <class F>
		void Cover(const Triangle& a_triangle, float a_originX, float a_originY, int32_t a_lo, int32_t a_hi, F&& a_texel)
		{
			const float area = Area2(a_triangle.a, a_triangle.b, a_triangle.c);
			if (std::abs(area) < 1e-4f)
				return;
			const float minX = std::min({ a_triangle.a[0], a_triangle.b[0], a_triangle.c[0] }), maxX = std::max({ a_triangle.a[0], a_triangle.b[0], a_triangle.c[0] });
			const float minY = std::min({ a_triangle.a[1], a_triangle.b[1], a_triangle.c[1] }), maxY = std::max({ a_triangle.a[1], a_triangle.b[1], a_triangle.c[1] });
			const int32_t x0 = std::max(a_lo, static_cast<int32_t>(std::ceil((minX - a_originX) / TEXEL - 0.5f))), x1 = std::min(a_hi, static_cast<int32_t>(std::floor((maxX - a_originX) / TEXEL - 0.5f)));
			const int32_t y0 = std::max(a_lo, static_cast<int32_t>(std::ceil((minY - a_originY) / TEXEL - 0.5f))), y1 = std::min(a_hi, static_cast<int32_t>(std::floor((maxY - a_originY) / TEXEL - 0.5f)));
			const float* corners[3] = { a_triangle.a, a_triangle.b, a_triangle.c };
			for (int32_t y = y0; y <= y1; y++) {
				const float py = a_originY + (y + 0.5f) * TEXEL;
				float lo = NONE, hi = -NONE;
				for (int e = 0; e < 3; e++) {
					const float* p = corners[e];
					const float* q = corners[(e + 1) % 3];
					if ((py < p[1] && py < q[1]) || (py > p[1] && py > q[1]))
						continue;
					if (p[1] == q[1]) {
						lo = std::min({ lo, p[0], q[0] });
						hi = std::max({ hi, p[0], q[0] });
						continue;
					}
					const float x = p[0] + std::clamp((py - p[1]) / (q[1] - p[1]), 0.0f, 1.0f) * (q[0] - p[0]);
					lo = std::min(lo, x);
					hi = std::max(hi, x);
				}
				int32_t sx0 = x0, sx1 = x1;
				if (lo <= hi) {
					sx0 = std::max(x0, static_cast<int32_t>(std::ceil((lo - a_originX) / TEXEL - 0.5f)) - 1);
					sx1 = std::min(x1, static_cast<int32_t>(std::floor((hi - a_originX) / TEXEL - 0.5f)) + 1);
				}
				// Four texels at a time: the scalar test's IEEE operations in its order (SSE2)
				const __m128 ax = _mm_set1_ps(a_triangle.a[0]), ay = _mm_set1_ps(a_triangle.a[1]), bx = _mm_set1_ps(a_triangle.b[0]), by = _mm_set1_ps(a_triangle.b[1]);
				const __m128 cx = _mm_set1_ps(a_triangle.c[0]), cy = _mm_set1_ps(a_triangle.c[1]), vpy = _mm_set1_ps(py), varea = _mm_set1_ps(area);
				const __m128 rowA = _mm_mul_ps(_mm_sub_ps(cx, bx), _mm_sub_ps(vpy, by)), rowB = _mm_mul_ps(_mm_sub_ps(ax, cx), _mm_sub_ps(vpy, cy));
				const __m128 za = _mm_set1_ps(a_triangle.a[2]), zb = _mm_set1_ps(a_triangle.b[2]), zc = _mm_set1_ps(a_triangle.c[2]), zero = _mm_setzero_ps(), one = _mm_set1_ps(1.0f);
				for (int32_t x = sx0; x <= sx1; x += 4) {
					const __m128 px = _mm_add_ps(_mm_set1_ps(a_originX), _mm_mul_ps(_mm_add_ps(_mm_cvtepi32_ps(_mm_add_epi32(_mm_set1_epi32(x), _mm_setr_epi32(0, 1, 2, 3))), _mm_set1_ps(0.5f)), _mm_set1_ps(TEXEL)));
					const __m128 wa = _mm_div_ps(_mm_sub_ps(rowA, _mm_mul_ps(_mm_sub_ps(cy, by), _mm_sub_ps(px, bx))), varea);
					const __m128 wb = _mm_div_ps(_mm_sub_ps(rowB, _mm_mul_ps(_mm_sub_ps(ay, cy), _mm_sub_ps(px, cx))), varea);
					const __m128 wc = _mm_sub_ps(_mm_sub_ps(one, wa), wb);
					const int mask = _mm_movemask_ps(_mm_and_ps(_mm_and_ps(_mm_cmpge_ps(wa, zero), _mm_cmpge_ps(wb, zero)), _mm_cmpge_ps(wc, zero))) & ((1 << std::min(4, sx1 - x + 1)) - 1);
					if (!mask)
						continue;
					alignas(16) float z[4];
					_mm_store_ps(z, _mm_add_ps(_mm_add_ps(_mm_mul_ps(wa, za), _mm_mul_ps(wb, zb)), _mm_mul_ps(wc, zc)));
					for (int k = 0; k < 4; k++)
						if (mask & (1 << k))
							a_texel(x + k, y, z[k]);
				}
			}
		}
	}

	void Build(const Input& a_input, std::vector<float>& o_texels)
	{
		// 5a3: bottom-up over the job's whole square (its margin feeds the navmesh fallback's growth)
		constexpr int32_t N = JOB_TEXELS;
		constexpr std::size_t COUNT = static_cast<std::size_t>(N) * N;
		const float originX = a_input.x * TILE_UNITS - JOB_MARGIN * TEXEL, originY = a_input.y * TILE_UNITS - JOB_MARGIN * TEXEL;
		// Every surface over each texel's centre: the landscape (or water), and each triangle facing up, down or to the side
		enum : uint8_t
		{
			UP,
			DOWN,
			SIDE
		};
		struct Surface
		{
			float z;
			uint8_t face;
			bool rock, steep, water;
		};
		// Flat stacks per texel: a counting pass, then the same pass filling them (each texel's surfaces in the old order)
		// Outdoors nothing past the tile and the texel round it is read (the margin feeds only the navmesh passes)
		const int32_t lo = a_input.interior ? 0 : JOB_MARGIN - 1, hi = a_input.interior ? N - 1 : JOB_MARGIN + static_cast<int32_t>(TILE_TEXELS);
		const auto forEach = [&](auto&& a_push) {
			for (int32_t y = lo; y <= hi; y++)
				for (int32_t x = lo; x <= hi; x++)
					if (const std::size_t i = static_cast<std::size_t>(y) * N + x; a_input.land[i * 2] > NO_GROUND)
						a_push(i, Surface{ a_input.land[i * 2], UP, false, false, (static_cast<uint32_t>(a_input.land[i * 2 + 1]) & WATER) != 0 });
			for (const auto& triangle : a_input.triangles) {
				const uint8_t face = triangle.kind == Kind::Underside ? DOWN : triangle.kind == Kind::Ground || triangle.flat ? UP :
				                                                                                                                SIDE;
				// 5d3: a water plane's faces are floors of the water kind. Outdoors only over the landscape (what hangs past it is not
				// ground); indoors there is none (item 9)
				Cover(triangle, originX, originY, lo, hi, [&](int32_t x, int32_t y, float z) {
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					if (a_input.interior || a_input.land[i * 2] > NO_GROUND)
						a_push(i, triangle.water ? Surface{ z, UP, false, false, true } : Surface{ z, face, triangle.rock, triangle.steep, false });
				});
			}
		};
		std::vector<uint32_t> first(COUNT + 1, 0);
		forEach([&](std::size_t i, const Surface&) { first[i + 1]++; });
		for (std::size_t i = 0; i < COUNT; i++)
			first[i + 1] += first[i];
		std::vector<Surface> surfaces(first[COUNT]);
		{
			std::vector<uint32_t> cursor(first.begin(), first.end() - 1);
			forEach([&](std::size_t i, const Surface& a_surface) { surfaces[cursor[i]++] = a_surface; });
		}
		const auto stackOf = [&](std::size_t i) { return std::span<Surface>(surfaces.data() + first[i], surfaces.data() + first[i + 1]); };

		// Indoors the navmesh's layers per texel, on a grid NAVMESH_WIDEN texels larger each side, widened into the gaps it
		// leaves at walls and props (so tiles agree at their seams); and the lowest layer of the triangles over each texel
		// itself, for the fallback
		constexpr int32_t W = NAVMESH_WIDEN;
		constexpr int32_t M = N + 2 * W;
		std::vector<float> layers(static_cast<std::size_t>(M) * M * NAVMESH_LAYERS, NONE);
		std::vector<uint8_t> layerCount(static_cast<std::size_t>(M) * M, 0);
		const auto addLayer = [&](std::vector<float>& a_layers, std::vector<uint8_t>& a_count, std::size_t a_cell, float a_z) {
			float* layer = &a_layers[a_cell * NAVMESH_LAYERS];
			uint8_t& n = a_count[a_cell];
			for (int k = 0; k < n; k++)
				if (std::abs(layer[k] - a_z) < 1.0f) {
					layer[k] = std::min(layer[k], a_z);
					return;
				}
			if (n < NAVMESH_LAYERS)
				layer[n++] = a_z;
			else if (float* highest = std::max_element(layer, layer + n); a_z < *highest)
				*highest = a_z;
		};
		struct NavTriangle
		{
			const Triangle* triangle;
			float min[3], max[3];
		};
		std::vector<NavTriangle> nav;
		// 5d2: the sloped layers over each texel itself (not widened: a stair's ramp ends at its sides)
		std::vector<float> ramps(COUNT * NAVMESH_LAYERS, NONE);
		std::vector<uint8_t> rampCount(COUNT, 0);
		if (a_input.interior) {
			const float gridX = originX - W * TEXEL, gridY = originY - W * TEXEL;
			for (const auto& triangle : a_input.navmesh) {
				const float e1[3] = { triangle.b[0] - triangle.a[0], triangle.b[1] - triangle.a[1], triangle.b[2] - triangle.a[2] }, e2[3] = { triangle.c[0] - triangle.a[0], triangle.c[1] - triangle.a[1], triangle.c[2] - triangle.a[2] };
				const float cross[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
				const bool ramp = std::abs(cross[2]) < RAMP_FACING * std::sqrt(Dot(cross, cross));
				if (Dot(cross, cross) > 1e-6f)
					nav.push_back({ &triangle, { std::min({ triangle.a[0], triangle.b[0], triangle.c[0] }), std::min({ triangle.a[1], triangle.b[1], triangle.c[1] }), std::min({ triangle.a[2], triangle.b[2], triangle.c[2] }) },
						{ std::max({ triangle.a[0], triangle.b[0], triangle.c[0] }), std::max({ triangle.a[1], triangle.b[1], triangle.c[1] }), std::max({ triangle.a[2], triangle.b[2], triangle.c[2] }) } });
				Cover(triangle, gridX, gridY, 0, M - 1, [&](int32_t x, int32_t y, float z) {
					addLayer(layers, layerCount, static_cast<std::size_t>(y) * M + x, z);
					if (ramp && x >= W && x < W + N && y >= W && y < W + N)
						addLayer(ramps, rampCount, static_cast<std::size_t>(y - W) * N + (x - W), z);
				});
			}
		}
		std::vector<float> navUnder(COUNT, NONE);
		for (int32_t y = 0; y < N; y++)
			for (int32_t x = 0; x < N; x++) {
				const std::size_t cell = static_cast<std::size_t>(y + W) * M + (x + W);
				if (layerCount[cell] > 0)
					navUnder[static_cast<std::size_t>(y) * N + x] = *std::min_element(&layers[cell * NAVMESH_LAYERS], &layers[cell * NAVMESH_LAYERS] + layerCount[cell]);
			}
		for (int pass = 0; pass < W && !nav.empty(); pass++) {
			std::vector<float> widened(layers);
			std::vector<uint8_t> widenedCount(layerCount);
			for (int32_t y = 1; y < M - 1; y++)
				for (int32_t x = 1; x < M - 1; x++) {
					const std::size_t cell = static_cast<std::size_t>(y) * M + x;
					if (layerCount[cell] > 0)
						continue;
					for (int32_t dy = -1; dy <= 1; dy++)
						for (int32_t dx = -1; dx <= 1; dx++) {
							const std::size_t other = static_cast<std::size_t>(y + dy) * M + (x + dx);
							for (int k = 0; k < layerCount[other]; k++)
								addLayer(widened, widenedCount, cell, layers[other * NAVMESH_LAYERS + k]);
						}
				}
			layers.swap(widened);
			layerCount.swap(widenedCount);
		}
		const auto onNavmesh = [&](int32_t a_x, int32_t a_y, float a_z) {
			const std::size_t cell = static_cast<std::size_t>(a_y + W) * M + (a_x + W);
			for (int k = 0; k < layerCount[cell]; k++)
				if (std::abs(layers[cell * NAVMESH_LAYERS + k] - a_z) < NAVMESH_REACH)
					return true;
			return false;
		};
		// A floor with no navmesh on it against the navigable floor beside it: the nearest point of the navmesh's surface (a
		// box test skips most triangles); under that by more than RAISED, the nearest surface not over the floor decides
		std::size_t lastNearest = 0;
		const auto raised = [&](const float a_p[3]) {
			const auto nearest = [&](bool a_under, std::size_t& io_hint) {
				float best = NONE, bestZ = 0.0f;
				for (std::size_t n = 0; n <= nav.size(); n++) {
					const std::size_t k = n == 0 ? io_hint : n - 1;
					if (k >= nav.size() || (n > 0 && k == io_hint))
						continue;
					const NavTriangle& t = nav[k];
					if (a_under && t.min[2] > a_p[2] + RAISED)
						continue;
					float bound = 0.0f;
					for (int axis = 0; axis < 3; axis++) {
						const float out = std::max({ t.min[axis] - a_p[axis], a_p[axis] - t.max[axis], 0.0f });
						bound += out * out;
					}
					if (bound >= best)
						continue;
					const auto q = Closest(a_p, *t.triangle);
					const float d2 = (q[0] - a_p[0]) * (q[0] - a_p[0]) + (q[1] - a_p[1]) * (q[1] - a_p[1]) + (q[2] - a_p[2]) * (q[2] - a_p[2]);
					if (d2 < best && (!a_under || q[2] <= a_p[2] + RAISED)) {
						best = d2;
						bestZ = q[2];
						io_hint = k;
					}
				}
				return std::pair{ best, bestZ };
			};
			const auto [distance2, height] = nearest(false, lastNearest);
			if (a_p[2] - height > RAISED)
				return true;
			if (height - a_p[2] <= RAISED)
				return false;
			std::size_t hint = lastNearest;
			const auto [under2, underHeight] = nearest(true, hint);
			return under2 <= BRACKET * BRACKET * distance2 && a_p[2] - underHeight > RAISED;
		};

		// Per texel: walk its surfaces up once. A floor faces up, is not a solid body's, and nothing lies within HEADROOM over
		// it (rock or a wall face under ROCK_RISE excepted); its ceiling is the first thing over it. A floor under a solid
		// body's top or side is buried at any height; under anything else that is not a higher floor, the column is an
		// obstacle there (its top, rock for the fog). Then the floors that count: outdoors the lowest two at or over the
		// landscape; indoors the lowest two the navmesh lies on, else the lowest one unless it stands over the navigable floor
		// beside it (or, with no navmesh in the cell, the lowest one)
		struct Floor
		{
			float z, ceiling;
			bool steep, water;
			bool open = false;  ///< 5k1: an open stair's (a ramp's)
		};
		std::vector<float> upper(COUNT, NO_GROUND), upperCeiling(COUNT, NONE), lower(COUNT, NO_GROUND), lowerCeiling(COUNT, NONE);
		std::vector<uint8_t> upperFlags(COUNT, 0), lowerFlags(COUNT, 0), steepUpper(COUNT, 0), steepLower(COUNT, 0);
		std::vector<float> rejected(COUNT, NO_GROUND);                  // 5d5: the lowest floor of a texel none of whose floors counts
		std::vector<uint8_t> openUpper(COUNT, 0), openLower(COUNT, 0);  // 5k1
		// A dropped upper floor (5d4 galleries, 5k1 open stairs): the floor under it takes its place, open bit and all (5m7: the
		// galleries' kept the dropped floor's), or the column is an obstacle
		const auto dropUpper = [&](std::size_t i) {
			if (lower[i] > NO_GROUND) {
				upper[i] = lower[i];
				upperCeiling[i] = lowerCeiling[i];
				upperFlags[i] = lowerFlags[i];
				steepUpper[i] = steepLower[i];
				openUpper[i] = openLower[i];
				lower[i] = NO_GROUND;
			} else
				upperFlags[i] = ROCK;
		};
		std::vector<Floor> floors;
		for (int32_t y = lo; y <= hi; y++) {
			for (int32_t x = lo; x <= hi; x++) {
				const std::size_t i = static_cast<std::size_t>(y) * N + x;
				const auto stack = stackOf(i);
				std::ranges::sort(stack, {}, &Surface::z);
				floors.clear();
				float obstacle = NO_GROUND;
				for (std::size_t k = 0; k < stack.size(); k++) {
					const Surface& surface = stack[k];
					// (the same surface twice, a texel centre on two triangles' shared edge, is one floor)
					if (surface.face != UP || surface.rock || (!a_input.interior && surface.z < a_input.land[i * 2] - HEADROOM) || (!floors.empty() && surface.z - floors.back().z <= 0.01f))
						continue;
					float ceiling = NONE;
					bool buried = false;
					for (std::size_t m = k + 1; m < stack.size(); m++) {
						const Surface& above = stack[m];
						const float rise = above.z - surface.z;
						if (rise <= 0.01f)
							continue;
						// 5d3: under water at any depth
						if (above.water) {
							buried = true;
							break;
						}
						const bool body = above.rock && above.face != DOWN;
						if ((body || above.face == SIDE) && rise < ROCK_RISE)
							continue;
						if (body || rise < HEADROOM) {
							buried = true;
							if (above.face != UP || above.rock)
								for (std::size_t q = m; q < stack.size(); q++)
									if (stack[q].rock == above.rock)
										obstacle = std::max(obstacle, stack[q].z);
						} else
							ceiling = above.z;
						break;
					}
					if (!buried)
						floors.push_back({ surface.z, ceiling, surface.steep, surface.water });
				}
				// 5d2: a stair as a ramp: the floors within NAVMESH_REACH of each sloped navmesh layer over the texel become one at its
				// height (the treads round it); where none is that near but a surface lies that far under it (a tread the next one
				// buries), the layer is a floor too. Its ceiling: the first surface a headroom over it
				for (int r = 0; r < rampCount[i]; r++) {
					const float z = ramps[i * NAVMESH_LAYERS + r];
					const auto onRamp = [&](const Floor& a_floor) { return std::abs(a_floor.z - z) < NAVMESH_REACH; };
					if (std::ranges::none_of(floors, onRamp) && std::ranges::none_of(stack, [&](const Surface& a_surface) { return a_surface.face == UP && a_surface.z <= z && z - a_surface.z < NAVMESH_REACH; }))
						continue;
					std::erase_if(floors, onRamp);
					const auto over = std::ranges::find_if(stack, [&](const Surface& a_surface) { return a_surface.z > z + HEADROOM; });
					// 5k1: the tread's lowest underside (a plank on a beam: the beam's), and the air under it
					const auto underside = std::ranges::find_if(stack, [&](const Surface& a_surface) { return a_surface.face == DOWN && a_surface.z < z && z - a_surface.z <= TREAD_UNDER; });
					const bool open = underside != stack.end() && std::ranges::none_of(stack, [&](const Surface& a_surface) { return a_surface.z < underside->z - 0.01f && underside->z - a_surface.z <= HEADROOM; });
					floors.push_back({ z, over != stack.end() ? over->z : NONE, false, false, open });
					std::ranges::sort(floors, {}, &Floor::z);
				}
				std::size_t kept[2];
				int keptCount = 0;
				if (!a_input.interior) {
					for (std::size_t f = 0; f < floors.size() && keptCount < 2; f++)
						kept[keptCount++] = f;
				} else {
					for (std::size_t f = 0; f < floors.size() && keptCount < 2; f++)
						if (onNavmesh(x, y, floors[f].z))
							kept[keptCount++] = f;
					if (keptCount == 0 && !floors.empty()) {
						const float p[3] = { originX + (x + 0.5f) * TEXEL, originY + (y + 0.5f) * TEXEL, floors[0].z };
						if (nav.empty() || !raised(p))
							kept[keptCount++] = 0;
					}
				}
				if (keptCount > 0) {
					const Floor& top = floors[kept[keptCount - 1]];
					upper[i] = top.z;
					upperCeiling[i] = top.ceiling;
					upperFlags[i] = top.water ? WATER : 0;
					steepUpper[i] = top.steep;
					openUpper[i] = top.open;
				} else if (obstacle > NO_GROUND) {
					upper[i] = obstacle;
					upperFlags[i] = ROCK;
				}
				if (keptCount == 0 && !floors.empty())
					rejected[i] = floors.front().z;
				if (keptCount == 2) {
					const Floor& base = floors[kept[0]];
					lower[i] = base.z;
					lowerCeiling[i] = base.ceiling;
					lowerFlags[i] = base.water ? WATER : 0;
					steepLower[i] = base.steep;
					openLower[i] = base.open;
				}
			}
		}
		// Under a navmesh triangle where no floor counts, its own height, grown in from the floors beside it
		for (int pass = 0; pass < GROW_PASSES && !nav.empty(); pass++) {
			std::vector<std::size_t> grown;
			for (int32_t y = 1; y < N - 1; y++)
				for (int32_t x = 1; x < N - 1; x++) {
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					if (upper[i] > NO_GROUND || navUnder[i] == NONE)
						continue;
					float best = NONE;
					for (int32_t dy = -1; dy <= 1; dy++)
						for (int32_t dx = -1; dx <= 1; dx++) {
							const std::size_t j = static_cast<std::size_t>(y + dy) * N + (x + dx);
							for (const float z : { upper[j], lower[j] })
								if (z > NO_GROUND && !((upperFlags[j] & ROCK) && z == upper[j]) && std::abs(z - navUnder[i]) < std::abs(best - navUnder[i]))
									best = z;
						}
					if (std::abs(best - navUnder[i]) <= GROW_STEP)
						grown.push_back(i);
				}
			if (grown.empty())
				break;
			for (const std::size_t i : grown) {
				upper[i] = navUnder[i];
				const auto stack = stackOf(i);
				const auto over = std::ranges::find_if(stack, [&](const Surface& a_surface) { return a_surface.z > navUnder[i] + 0.01f; });
				upperCeiling[i] = over != stack.end() ? over->z : NONE;
			}
		}
		// 5d5: a texel none of whose floors counts (a ledge cut by RAISED, a wall's top) and that nothing grew into is an obstacle at
		// the lowest of them, as a rock: the draw fills it from the floors round it and its own surfaces draw the fog's edge (as
		// no floor it stopped the fog in a wall, stepped per texel); the step-edge rule below makes one level with ground beside
		// it ground again
		for (std::size_t i = 0; i < COUNT; i++)
			if (upper[i] <= NO_GROUND && rejected[i] > NO_GROUND) {
				upper[i] = rejected[i];
				upperFlags[i] = ROCK;
			}
		// 5d4: indoors, a gallery or platform keeps fog only if it connects to a floor that is not raised. The floors, joined where
		// neighbours lie within a level (GROW_STEP), form parts; a part whose every floor is raised, and that stays inside the
		// job (past its edge is unknown), is dropped: an upper floor leaves the floor under it, a single one becomes an obstacle
		// (its deck draws the fog's edge)
		if (a_input.interior && !nav.empty()) {
			// The lowest navmesh layer within GALLERY_REACH of each texel: a separable minimum over the widened layers
			std::vector<float> lowest(static_cast<std::size_t>(M) * M, NONE), spread(lowest.size(), NONE), reach(COUNT, NONE);
			for (std::size_t c = 0; c < lowest.size(); c++)
				for (int k = 0; k < layerCount[c]; k++)
					lowest[c] = std::min(lowest[c], layers[c * NAVMESH_LAYERS + k]);
			for (int32_t y = 0; y < M; y++)
				for (int32_t x = 0; x < M; x++)
					for (int32_t d = std::max(0, x - GALLERY_REACH); d <= std::min(M - 1, x + GALLERY_REACH); d++)
						spread[static_cast<std::size_t>(y) * M + x] = std::min(spread[static_cast<std::size_t>(y) * M + x], lowest[static_cast<std::size_t>(y) * M + d]);
			for (int32_t y = 0; y < N; y++)
				for (int32_t x = 0; x < N; x++)
					for (int32_t d = std::max(0, y + W - GALLERY_REACH); d <= std::min(M - 1, y + W + GALLERY_REACH); d++)
						reach[static_cast<std::size_t>(y) * N + x] = std::min(reach[static_cast<std::size_t>(y) * N + x], spread[static_cast<std::size_t>(d) * M + x + W]);
			// A node is a texel's floor: 2 i its upper one (not an obstacle), 2 i + 1 its lower one
			const auto height = [&](std::size_t a_node) {
				if (a_node & 1)
					return lower[a_node >> 1];
				return (upperFlags[a_node >> 1] & ROCK) ? NO_GROUND : upper[a_node >> 1];
			};
			std::vector<uint8_t> seen(COUNT * 2, 0), dropped(COUNT * 2, 0);
			std::vector<std::size_t> queue, part;
			for (std::size_t seed = 0; seed < COUNT * 2; seed++) {
				if (seen[seed] || height(seed) <= NO_GROUND)
					continue;
				bool keep = false;
				part.clear();
				queue.assign(1, seed);
				seen[seed] = 1;
				while (!queue.empty()) {
					const std::size_t node = queue.back();
					queue.pop_back();
					part.push_back(node);
					const std::size_t i = node >> 1;
					const int32_t x = static_cast<int32_t>(i % N), y = static_cast<int32_t>(i / N);
					const float z = height(node);
					keep = keep || x == 0 || y == 0 || x == N - 1 || y == N - 1 || z - reach[i] <= RAISED;
					for (const auto& [dx, dy] : { std::pair{ 1, 0 }, std::pair{ -1, 0 }, std::pair{ 0, 1 }, std::pair{ 0, -1 } }) {
						if (x + dx < 0 || y + dy < 0 || x + dx >= N || y + dy >= N)
							continue;
						for (std::size_t level = 0; level < 2; level++) {
							const std::size_t other = (static_cast<std::size_t>(y + dy) * N + (x + dx)) * 2 + level;
							if (!seen[other] && height(other) > NO_GROUND && std::abs(height(other) - z) <= GROW_STEP) {
								seen[other] = 1;
								queue.push_back(other);
							}
						}
					}
				}
				if (!keep)
					for (const std::size_t node : part)
						dropped[node] = 1;
			}
			for (std::size_t i = 0; i < COUNT; i++) {
				if (dropped[i * 2 + 1])
					lower[i] = NO_GROUND;
				if (!dropped[i * 2])
					continue;
				dropUpper(i);
			}
		}
		// Indoors, an obstacle level with ground beside it is a step's edge: ground. Outdoors left as tuned
		// shortcut: indoors only; outdoor ledges may want it too, test them before widening it
		if (a_input.interior) {
			const std::vector<uint8_t> rockFlags(upperFlags);
			for (int32_t y = 1; y < N - 1; y++)
				for (int32_t x = 1; x < N - 1; x++) {
					const std::size_t i = static_cast<std::size_t>(y) * N + x;
					if (!(rockFlags[i] & ROCK))
						continue;
					bool edge = false;
					for (int32_t dy = -1; dy <= 1 && !edge; dy++)
						for (int32_t dx = -1; dx <= 1 && !edge; dx++) {
							const std::size_t j = static_cast<std::size_t>(y + dy) * N + (x + dx);
							edge = !(rockFlags[j] & ROCK) && upper[j] > NO_GROUND && std::abs(upper[j] - upper[i]) <= STEP_EDGE;
						}
					if (edge)
						upperFlags[i] = 0;
				}
		}
		// 5k1: an open stair holds no fog, as a dropped gallery (5d4): an upper one leaves the floor under it, a single one is an
		// obstacle. Grown a texel into the stair round it (a tread's edge the underside test missed)
		if (a_input.interior) {
			const auto grow = [&](std::vector<uint8_t>& io_open, const std::vector<float>& a_heights) {
				const std::vector<uint8_t> was(io_open);
				for (int32_t y = 1; y < N - 1; y++)
					for (int32_t x = 1; x < N - 1; x++) {
						const std::size_t i = static_cast<std::size_t>(y) * N + x;
						if (was[i] || a_heights[i] <= NO_GROUND || rampCount[i] == 0)
							continue;
						for (int32_t dy = -1; dy <= 1 && !io_open[i]; dy++)
							for (int32_t dx = -1; dx <= 1 && !io_open[i]; dx++) {
								const std::size_t j = static_cast<std::size_t>(y + dy) * N + (x + dx);
								io_open[i] = was[j] && std::abs(a_heights[j] - a_heights[i]) <= GROW_STEP;
							}
					}
			};
			grow(openUpper, upper);
			grow(openLower, lower);
			for (std::size_t i = 0; i < COUNT; i++) {
				if (openLower[i])
					lower[i] = NO_GROUND;
				if (!openUpper[i] || upper[i] <= NO_GROUND || (upperFlags[i] & ROCK))
					continue;
				dropUpper(i);
			}
		}
		// Steep: rising on both sides along an axis (a slope, not a ledge's single step), or a steep landscape mesh face
		const auto finish = [&](const std::vector<float>& a_heights, std::size_t i, uint32_t a_flag, bool a_steepFace, float a_gap) {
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
			return static_cast<float>(a_flag) + (a_gap < NONE ? GAP_SCALE * std::floor(std::min(a_gap, 4000.0f)) : 0.0f);
		};
		// The lower floors' slopes against their neighbours' lower floors, or their tops where those have none
		std::vector<float> floorsUnder(lower);
		for (std::size_t i = 0; i < COUNT; i++)
			if (floorsUnder[i] <= NO_GROUND)
				floorsUnder[i] = upper[i];
		for (int32_t y = 0; y < static_cast<int32_t>(TILE_TEXELS); y++) {
			for (int32_t x = 0; x < static_cast<int32_t>(TILE_TEXELS); x++) {
				const std::size_t i = static_cast<std::size_t>(y + JOB_MARGIN) * N + (x + JOB_MARGIN);
				float* out = &o_texels[(static_cast<std::size_t>(y) * TILE_TEXELS + x) * 4];
				out[0] = upper[i];
				out[1] = upper[i] > NO_GROUND ? finish(upper, i, upperFlags[i], steepUpper[i], upperCeiling[i] < NONE ? upperCeiling[i] - upper[i] : NONE) : 0.0f;
				out[2] = lower[i];
				out[3] = lower[i] > NO_GROUND ? finish(floorsUnder, i, lowerFlags[i], steepLower[i], lowerCeiling[i] < NONE ? lowerCeiling[i] - lower[i] : NONE) : 0.0f;
			}
		}
	}

	bool IsEmpty(const Input& a_input)
	{
		if (!a_input.triangles.empty())
			return false;
		for (std::size_t i = 0; i < a_input.land.size(); i += 2)
			if (a_input.land[i] > NO_GROUND)
				return false;
		return true;
	}

	void Empty(std::vector<float>& o_texels)
	{
		for (std::size_t i = 0; i + 3 < o_texels.size(); i += 4) {
			o_texels[i] = o_texels[i + 2] = NO_GROUND;
			o_texels[i + 1] = o_texels[i + 3] = 0.0f;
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

	std::vector<uint8_t> EncodeTile(const std::vector<float>& a_texels)
	{
		constexpr std::size_t N = TILE_TEXELS, COUNT = N * N;
		std::vector<uint8_t> planes(COUNT * 16);
		for (std::size_t c = 0; c < 4; c++)
			for (std::size_t i = 0; i < COUNT; i++) {
				const uint32_t v = std::bit_cast<uint32_t>(a_texels[i * 4 + c]) - (i % N ? std::bit_cast<uint32_t>(a_texels[(i - 1) * 4 + c]) : 0u);
				for (std::size_t b = 0; b < 4; b++)
					planes[(c * 4 + b) * COUNT + i] = static_cast<uint8_t>(v >> (8 * b));
			}
		int length = 0;
		unsigned char* packed = stbi_zlib_compress(planes.data(), static_cast<int>(planes.size()), &length, 5);
		std::vector<uint8_t> out(packed, packed + (packed ? length : 0));
		STBIW_FREE(packed);
		return out;
	}

	bool DecodeTile(const uint8_t* a_data, std::size_t a_size, std::vector<float>& o_texels)
	{
		constexpr std::size_t N = TILE_TEXELS, COUNT = N * N;
		std::vector<uint8_t> planes(COUNT * 16);
		if (stbi_zlib_decode_buffer(reinterpret_cast<char*>(planes.data()), static_cast<int>(planes.size()), reinterpret_cast<const char*>(a_data), static_cast<int>(a_size)) != static_cast<int>(planes.size()))
			return false;
		o_texels.resize(COUNT * 4);
		for (std::size_t c = 0; c < 4; c++)
			for (std::size_t i = 0; i < COUNT; i++) {
				uint32_t v = 0;
				for (std::size_t b = 0; b < 4; b++)
					v |= static_cast<uint32_t>(planes[(c * 4 + b) * COUNT + i]) << (8 * b);
				o_texels[i * 4 + c] = std::bit_cast<float>(v + (i % N ? std::bit_cast<uint32_t>(o_texels[(i - 1) * 4 + c]) : 0u));
			}
		return true;
	}

	std::pair<std::size_t, std::uintmax_t> TrimCache(const std::filesystem::path& a_root, std::uintmax_t a_capBytes, std::filesystem::file_time_type a_before)
	{
		namespace fs = std::filesystem;
		if (a_root.filename() != "FogGround")
			return {};
		std::error_code error;
		std::size_t tiles = 0;
		std::uintmax_t bytes = 0;
		const auto list = [&](const fs::path& a_dir, bool a_directories) {
			std::vector<fs::directory_entry> entries;
			for (auto it = fs::directory_iterator(a_dir, error); !error && it != fs::directory_iterator(); it.increment(error))
				if (it->is_directory(error) == a_directories)
					entries.push_back(*it);
			error.clear();
			return entries;
		};
		const auto remove = [&](const fs::path& a_path, std::uintmax_t a_size) {
			if (fs::remove(a_path, error) && !error) {
				tiles++;
				bytes += a_size;
			}
			error.clear();
		};
		struct Tile
		{
			fs::path path;
			std::uintmax_t size;
			fs::file_time_type time;
		};
		std::vector<Tile> kept;
		std::vector<fs::path> folders;
		for (const auto& place : list(a_root, true))
			for (const auto& folder : list(place.path(), true)) {
				folders.push_back(folder.path());
				const auto files = list(folder.path(), false);
				// Another version's folder: every tile and leftover goes. Unknown magic: left alone
				bool stale = false;
				for (const auto& file : files)
					if (file.path().extension() == ".bin") {
						uint32_t header[2]{};
						std::ifstream in(file.path(), std::ios::binary);
						stale = in.read(reinterpret_cast<char*>(header), sizeof(header)) && header[0] == CACHE_MAGIC && header[1] != CACHE_VERSION;
						break;
					}
				for (const auto& file : files) {
					const auto extension = file.path().extension();
					if (extension != ".bin" && extension != ".tmp")
						continue;
					const auto size = file.file_size(error);
					const auto time = file.last_write_time(error);
					if (error) {
						error.clear();
						continue;
					}
					if (stale || (extension == ".tmp" && time < a_before))
						remove(file.path(), size);
					else if (extension == ".bin")
						kept.push_back({ file.path(), size, time });
				}
			}
		std::ranges::sort(kept, std::ranges::greater{}, &Tile::time);
		std::uintmax_t sum = 0;
		for (const auto& tile : kept) {
			sum += tile.size;
			if (sum > a_capBytes && tile.time < a_before)
				remove(tile.path, tile.size);
		}
		for (const auto& folder : folders)
			fs::remove(folder, error);
		for (const auto& place : list(a_root, true))
			fs::remove(place.path(), error);
		return { tiles, bytes };
	}

	void Settle(std::vector<float>& io_texels)
	{
		// Flags + gap are integers under 2^24: exact
		for (std::size_t i = 0; i + 3 < io_texels.size(); i += 4)
			for (const std::size_t c : { std::size_t{ 0 }, std::size_t{ 2 } })
				if (io_texels[i + c] > NO_GROUND)
					io_texels[i + c + 1] -= static_cast<float>(PROVISIONAL);
	}

	uint64_t Hash(const Input& a_input)
	{
		uint64_t h1 = 0x9E3779B97F4A7C15ull, h2 = 0xC2B2AE3D27D4EB4Full;
		const auto mix = [&](const void* a_data, std::size_t a_size) {
			const auto* bytes = static_cast<const uint8_t*>(a_data);
			for (std::size_t i = 0; i < a_size; i += 8) {
				uint64_t w = 0;
				std::memcpy(&w, bytes + i, std::min<std::size_t>(8, a_size - i));
				h1 = (h1 ^ w) * 0x100000001B3ull;
				h1 ^= h1 >> 29;
				h2 = (h2 + w) * 0xFF51AFD7ED558CCDull;
				h2 ^= h2 >> 32;
			}
		};
		const int32_t head[3] = { a_input.x, a_input.y, a_input.interior };
		mix(head, sizeof(head));
		for (const auto* list : { &a_input.triangles, &a_input.navmesh }) {
			const uint64_t count = list->size();
			mix(&count, sizeof(count));
			mix(list->data(), list->size() * sizeof(Triangle));
		}
		mix(a_input.land.data(), a_input.land.size() * sizeof(float));
		return h1 ^ h2;
	}

	float LandReceptivity(float a_height, float a_round, uint32_t a_trees)
	{
		const auto smooth = [](float a_from, float a_to, float a_x) {
			const float t = std::clamp((a_x - a_from) / (a_to - a_from), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		};
		const float relative = a_round - a_height;
		return std::max({ smooth(VALLEY_FROM, VALLEY_FULL, relative), TOP_SHARE * smooth(TOP_FROM, TOP_FULL, -relative),
			FOREST_SHARE * smooth(FOREST_FROM, FOREST_FULL, static_cast<float>(a_trees)) });
	}
}
