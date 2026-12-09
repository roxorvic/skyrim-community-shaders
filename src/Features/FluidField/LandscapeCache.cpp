#include "LandscapeCache.h"

#include "EngineGrid.h"

namespace FluidFieldSim
{
	namespace
	{
		/**
		 * @brief Height of cell vertex (x, y) from the engine's four 17x17 quadrants (bit 0 east, bit 1 north).
		 * Quadrants share edge vertices; the middle row and column come from the west and south quadrants.
		 */
		float GetLandVertexHeight(const RE::TESObjectLAND::LoadedLandData& a_data, int32_t a_x, int32_t a_y)
		{
			constexpr int32_t quadSide = 17;
			constexpr int32_t half = quadSide - 1;
			const int32_t qx = a_x > half ? 1 : 0;
			const int32_t qy = a_y > half ? 1 : 0;
			const int32_t lx = a_x - qx * half;
			const int32_t ly = a_y - qy * half;
			return a_data.heights[qx | (qy << 1)][ly * quadSide + lx];
		}

		/**
		 * @brief Reads which way each quad of a cell is split, from the four quadrants' drawn meshes (Cell::diagonals).
		 * @param a_heights The cell's heights, which the meshes' vertices are checked against.
		 * @return False when a quadrant's mesh cannot be read or is not the plain 16 x 16 quads over those heights.
		 */
		bool ReadDiagonals(const RE::TESObjectLAND::LoadedLandData& a_data, const std::array<float, LandscapeCache::VERTS_PER_SIDE * LandscapeCache::VERTS_PER_SIDE>& a_heights,
			std::array<uint32_t, LandscapeCache::VERTS_PER_SIDE - 1>& a_diagonals, std::string& a_why)
		{
			constexpr int32_t half = (LandscapeCache::VERTS_PER_SIDE - 1) / 2;
			const auto fail = [&](std::string a_reason) {
				a_why = std::move(a_reason);
				return false;
			};
			std::array<uint32_t, LandscapeCache::VERTS_PER_SIDE - 1> seen{};
			a_diagonals.fill(0);
			std::vector<std::array<float, 3>> positions;
			std::vector<std::pair<int32_t, int32_t>> lattice;
			for (int32_t q = 0; q < 4; q++) {
				auto* shape = GetLandQuadrant(a_data, q);
				auto* renderer = shape ? shape->GetGeometryRuntimeData().rendererData : nullptr;
				if (!renderer || !renderer->rawVertexData || !renderer->rawIndexData)
					return fail(std::format("quadrant {}: {}", q, !shape ? "no mesh" : !renderer            ? "no renderer data" :
																				   !renderer->rawVertexData ? "no CPU vertices" :
																											  "no CPU indices"));
				const auto& counts = shape->GetTrishapeRuntimeData();
				const uint32_t stride = renderer->vertexDesc.GetSize();
				const uint32_t offset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
				if (stride < offset + 12 || counts.vertexCount == 0)
					return fail(std::format("quadrant {}: {} vertices of {} bytes, position at {}", q, counts.vertexCount, stride, offset));

				// Each vertex's place on the cell's lattice, from its position against the quadrant's south-west corner
				positions.resize(counts.vertexCount);
				lattice.resize(counts.vertexCount);
				float minX = FLT_MAX, minY = FLT_MAX;
				for (uint32_t i = 0; i < counts.vertexCount; i++) {
					std::memcpy(positions[i].data(), renderer->rawVertexData + static_cast<std::size_t>(i) * stride + offset, 12);
					minX = std::min(minX, positions[i][0]);
					minY = std::min(minY, positions[i][1]);
				}
				const auto height = [&](uint32_t i) { return a_heights[lattice[i].second * LandscapeCache::VERTS_PER_SIDE + lattice[i].first]; };
				for (uint32_t i = 0; i < counts.vertexCount; i++) {
					lattice[i] = { static_cast<int32_t>(std::lround((positions[i][0] - minX) / LandscapeCache::VERT_SPACING)) + (q & 1) * half,
						static_cast<int32_t>(std::lround((positions[i][1] - minY) / LandscapeCache::VERT_SPACING)) + ((q >> 1) & 1) * half };
					if (lattice[i].first < 0 || lattice[i].first >= LandscapeCache::VERTS_PER_SIDE || lattice[i].second < 0 || lattice[i].second >= LandscapeCache::VERTS_PER_SIDE)
						return fail(std::format("quadrant {}: vertex {} of {} at ({}, {}, {}) is off the lattice (corner {}, {})", q, i, counts.vertexCount, positions[i][0], positions[i][1],
							positions[i][2], minX, minY));
					// The mesh is these heights: its vertices rise and fall with them (whatever its own origin)
					if (std::abs((positions[i][2] - positions[0][2]) - (height(i) - height(0))) > 1.0f)
						return fail(std::format("quadrant {}: vertex {} at ({}, {}, {}) rises {} over vertex 0, the heights {}", q, i, positions[i][0], positions[i][1], positions[i][2],
							positions[i][2] - positions[0][2], height(i) - height(0)));
				}

				const uint16_t* indices = renderer->rawIndexData;
				for (uint32_t t = 0; t < counts.triangleCount; t++) {
					const uint16_t corners[3] = { indices[t * 3], indices[t * 3 + 1], indices[t * 3 + 2] };
					int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
					for (const uint16_t c : corners) {
						if (c >= counts.vertexCount)
							return fail(std::format("quadrant {}: triangle {} names vertex {} of {}", q, t, c, counts.vertexCount));
						x0 = std::min(x0, lattice[c].first);
						x1 = std::max(x1, lattice[c].first);
						y0 = std::min(y0, lattice[c].second);
						y1 = std::max(y1, lattice[c].second);
					}
					if (x1 - x0 != 1 || y1 - y0 != 1)
						return fail(std::format("quadrant {}: triangle {} of {} spans {} x {} quads", q, t, counts.triangleCount, x1 - x0, y1 - y0));
					// A quad's triangle has three of its corners: with both the south-west and the north-east one, the split runs between them
					bool southWest = false, northEast = false;
					for (const uint16_t c : corners) {
						southWest = southWest || (lattice[c].first == x0 && lattice[c].second == y0);
						northEast = northEast || (lattice[c].first == x1 && lattice[c].second == y1);
					}
					if (!(southWest && northEast))
						a_diagonals[y0] |= 1u << x0;
					seen[y0] |= 1u << x0;
				}
			}
			return std::ranges::all_of(seen, [](uint32_t a_row) { return a_row == 0xFFFFFFFFu; }) || fail("its triangles do not cover every quad");
		}

		/**
		 * @brief The same from the engine's own height lookup, for cells whose mesh cannot be read: at a quad's centre the
		 * drawn surface is the middle of the diagonal it is split along, which the lookup then returns.
		 * @param a_report How the lookup compares on the quads twisted enough to tell (for the log).
		 * @return False when the lookup is not the triangles (it agrees with neither diagonal on most twisted quads).
		 */
		bool ReadDiagonalsFromLookup(int32_t a_cellX, int32_t a_cellY, const std::array<float, LandscapeCache::VERTS_PER_SIDE * LandscapeCache::VERTS_PER_SIDE>& a_heights,
			std::array<uint32_t, LandscapeCache::VERTS_PER_SIDE - 1>& a_diagonals, std::string& a_report)
		{
			/** A quad whose diagonals' middles differ by this much (world units) tells which one it is split along. */
			constexpr float TELLING = 4.0f;
			auto* tes = RE::TES::GetSingleton();
			a_diagonals.fill(0);
			uint32_t told = 0, swNe = 0, seNw = 0, neither = 0, swNeEven = 0, seNwEven = 0;
			const auto at = [&](int32_t x, int32_t y) { return a_heights[y * LandscapeCache::VERTS_PER_SIDE + x]; };
			for (int32_t y = 0; y < LandscapeCache::VERTS_PER_SIDE - 1; y++) {
				for (int32_t x = 0; x < LandscapeCache::VERTS_PER_SIDE - 1; x++) {
					const float a = 0.5f * (at(x, y) + at(x + 1, y + 1));  // The middle of the south-west to north-east diagonal
					const float b = 0.5f * (at(x + 1, y) + at(x, y + 1));
					const RE::NiPoint3 centre{ static_cast<float>(a_cellX * LandscapeCache::CELL_UNITS) + (static_cast<float>(x) + 0.5f) * LandscapeCache::VERT_SPACING,
						static_cast<float>(a_cellY * LandscapeCache::CELL_UNITS) + (static_cast<float>(y) + 0.5f) * LandscapeCache::VERT_SPACING, 0.0f };
					float engine = 0.0f;
					if (!tes || !tes->GetLandHeight(centre, engine))
						return false;
					if (std::abs(engine - b) < std::abs(engine - a))
						a_diagonals[y] |= 1u << x;
					if (std::abs(a - b) < TELLING)
						continue;
					told++;
					const bool even = ((x + y) & 1) == 0;
					if (std::abs(engine - a) < 0.25f * std::abs(a - b)) {
						swNe++;
						swNeEven += even ? 1 : 0;
					} else if (std::abs(engine - b) < 0.25f * std::abs(a - b)) {
						seNw++;
						seNwEven += even ? 1 : 0;
					} else {
						neither++;
					}
				}
			}
			a_report = std::format("of {} telling quads the engine's lookup is the south-west to north-east diagonal on {} ({} on even quads), the other on {} ({} on even), neither on {}",
				told, swNe, swNeEven, seNw, seNwEven, neither);
			return told > 0 && neither * 4 < told;
		}
	}

	void LandscapeCache::Clear()
	{
		cells.clear();
		worldSpace = nullptr;
	}

	const LandscapeCache::Cell* LandscapeCache::Find(int32_t a_cellX, int32_t a_cellY) const
	{
		const auto it = cells.find(MakeCellKey(a_cellX, a_cellY));
		return it != cells.end() ? &it->second : nullptr;
	}

	bool LandscapeCache::GetBounds(float a_box[4]) const
	{
		if (cells.empty())
			return false;
		int32_t lo[2] = { INT32_MAX, INT32_MAX }, hi[2] = { INT32_MIN, INT32_MIN };
		for (const auto& [key, cell] : cells) {
			const int32_t x = static_cast<int32_t>(key >> 32), y = static_cast<int32_t>(key & 0xFFFFFFFFull);  // MakeCellKey
			lo[0] = std::min(lo[0], x);
			lo[1] = std::min(lo[1], y);
			hi[0] = std::max(hi[0], x);
			hi[1] = std::max(hi[1], y);
		}
		a_box[0] = static_cast<float>(lo[0]) * CELL_UNITS;
		a_box[1] = static_cast<float>(lo[1]) * CELL_UNITS;
		a_box[2] = static_cast<float>(hi[0] + 1) * CELL_UNITS;
		a_box[3] = static_cast<float>(hi[1] + 1) * CELL_UNITS;
		return true;
	}

	LandscapeCache LandscapeCache::Subset(float a_minX, float a_minY, float a_maxX, float a_maxY) const
	{
		LandscapeCache out;
		out.worldSpace = worldSpace;
		const auto x0 = static_cast<int32_t>(std::floor(a_minX / CELL_UNITS)), x1 = static_cast<int32_t>(std::floor(a_maxX / CELL_UNITS));
		const auto y0 = static_cast<int32_t>(std::floor(a_minY / CELL_UNITS)), y1 = static_cast<int32_t>(std::floor(a_maxY / CELL_UNITS));
		for (int32_t y = y0; y <= y1; y++) {
			for (int32_t x = x0; x <= x1; x++) {
				if (const Cell* cell = Find(x, y))
					out.cells.emplace(MakeCellKey(x, y), *cell);
			}
		}
		return out;
	}

	bool LandscapeCache::Sample(float a_worldX, float a_worldY, bool a_drawn, float& a_height) const
	{
		const int32_t cellX = static_cast<int32_t>(std::floor(a_worldX / CELL_UNITS));
		const int32_t cellY = static_cast<int32_t>(std::floor(a_worldY / CELL_UNITS));
		const Cell* cell = Find(cellX, cellY);
		if (!cell)
			return false;

		const float fx = (a_worldX - static_cast<float>(cellX * CELL_UNITS)) / VERT_SPACING;
		const float fy = (a_worldY - static_cast<float>(cellY * CELL_UNITS)) / VERT_SPACING;
		const int32_t x0 = std::clamp(static_cast<int32_t>(fx), 0, VERTS_PER_SIDE - 2);
		const int32_t y0 = std::clamp(static_cast<int32_t>(fy), 0, VERTS_PER_SIDE - 2);
		const float tx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);
		const float ty = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);

		const auto at = [&](int32_t x, int32_t y) { return cell->heights[y * VERTS_PER_SIDE + x]; };
		const float sw = at(x0, y0), se = at(x0 + 1, y0), nw = at(x0, y0 + 1), ne = at(x0 + 1, y0 + 1);
		if (!a_drawn || !cell->triangulated)
			a_height = std::lerp(std::lerp(sw, se, tx), std::lerp(nw, ne, tx), ty);
		else if ((cell->diagonals[y0] >> x0) & 1u)  // Split south-east to north-west
			a_height = tx + ty <= 1.0f ? sw + tx * (se - sw) + ty * (nw - sw) : ne + (1.0f - tx) * (nw - ne) + (1.0f - ty) * (se - ne);
		else  // Split south-west to north-east
			a_height = tx >= ty ? sw + tx * (se - sw) + ty * (ne - se) : sw + tx * (ne - nw) + ty * (nw - sw);
		return true;
	}

	void LandscapeCache::Update()
	{
		auto tes = RE::TES::GetSingleton();
		if (!tes || !tes->gridCells || tes->interiorCell) {
			// Interiors have no landscape
			if (!cells.empty())
				Clear();
			return;
		}

		const auto* currentWorldSpace = tes->GetRuntimeData2().worldSpace;
		if (currentWorldSpace != worldSpace) {
			cells.clear();
			worldSpace = currentWorldSpace;
		}

		auto* grid = tes->gridCells;
		const uint32_t length = grid->length;
		std::vector<uint64_t> present;
		present.reserve(static_cast<std::size_t>(length) * length);

		for (uint32_t gx = 0; gx < length; gx++) {
			for (uint32_t gy = 0; gy < length; gy++) {
				auto* cell = GetGridCell(grid, gx, gy);
				if (!cell || cell->IsInteriorCell() || !cell->IsAttached())
					continue;

				auto* land = cell->GetRuntimeData().cellLand;
				auto* coordinates = cell->GetCoordinates();
				if (!land || !land->loadedData || !coordinates)
					continue;  // Land 3D can arrive a few frames after the cell attaches; retry next update

				const uint64_t key = MakeCellKey(coordinates->cellX, coordinates->cellY);
				present.push_back(key);
				if (cells.contains(key))
					continue;

				Cell copy;
				copy.x = coordinates->cellX;
				copy.y = coordinates->cellY;
				for (int32_t y = 0; y < VERTS_PER_SIDE; y++) {
					for (int32_t x = 0; x < VERTS_PER_SIDE; x++)
						copy.heights[y * VERTS_PER_SIDE + x] = GetLandVertexHeight(*land->loadedData, x, y);
				}
				// Stored heights are relative; heightExtents.x is the cell's lowest world height (checked against GetLandHeight)
				copy.anchor = land->loadedData->heightExtents.x - *std::ranges::min_element(copy.heights);
				for (float& height : copy.heights)
					height += copy.anchor;
				std::string why, report;
				copy.triangulated = ReadDiagonals(*land->loadedData, copy.heights, copy.diagonals, why);
				const bool fromMesh = copy.triangulated;
				if (!copy.triangulated)
					copy.triangulated = ReadDiagonalsFromLookup(copy.x, copy.y, copy.heights, copy.diagonals, report);
				// The first few cells say how their triangles were found, so a failure can be traced
				static uint32_t told = 0;
				if (told < 4) {
					told++;
					logger::info("[Fluid Field] Landscape cell ({}, {}): {}", copy.x, copy.y,
						fromMesh ? std::string("triangles read from its drawn mesh") :
								   std::format("drawn mesh not readable ({}); {}: the bed {}", why, report.empty() ? "the engine's lookup failed" : report,
									   copy.triangulated ? "follows the engine's lookup" : "is bilinear between its vertices"));
				}

				cells.emplace(key, copy);
				version++;
			}
		}

		// Drop cells that left the loaded grid
		if (std::erase_if(cells, [&](const auto& entry) { return std::ranges::find(present, entry.first) == present.end(); }) > 0)
			version++;
	}

}
