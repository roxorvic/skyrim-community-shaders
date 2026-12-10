#include "WaterSurfaces.h"

#include "EngineGrid.h"

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Water objects whose bound is taller than this are sloped (rapids, waterfalls); Skin uses the same cut-off. */
		constexpr float MAX_FLAT_BOUND_HALF_HEIGHT = 10.0f;
		/** @brief Cell water heights at or above this mean "unset" (as CommonLib's GetExteriorWaterHeight treats them). */
		constexpr float UNSET_WATER_HEIGHT = 2147483600.0f;
		/** @brief How far from the worldspace's default water height a non-flowmap plane still counts as the sea. */
		constexpr float SEA_LEVEL_TOLERANCE = 1.0f;

		uint64_t HashFloat(uint64_t a_hash, float a_value)
		{
			// FNV-1a over the value rounded to whole units, so tiny float noise does not count as a change
			const auto bits = static_cast<uint32_t>(static_cast<int32_t>(std::round(a_value)));
			for (int i = 0; i < 4; i++) {
				a_hash ^= (bits >> (i * 8)) & 0xFF;
				a_hash *= 1099511628211ull;
			}
			return a_hash;
		}
	}

	void WaterSurfaces::Clear()
	{
		surfaces.clear();
		cellWater.clear();
		slopedCount = 0;
		hasInteriorWater = false;
		updatesUntilRebuild = 0;
		lastSignature = 0;
		lastClassCounts = ~0ull;
	}

	void WaterSurfaces::Update()
	{
		if (updatesUntilRebuild > 0) {
			updatesUntilRebuild--;
			return;
		}
		updatesUntilRebuild = REBUILD_INTERVAL;
		Rebuild();
	}

	void WaterSurfaces::Rebuild()
	{
		surfaces.clear();
		cellWater.clear();
		slopedCount = 0;
		slopedFormID = 0;
		hasInteriorWater = false;

		auto tes = RE::TES::GetSingleton();
		if (!tes)
			return;

		// The sea is the worldspace's default water level. The sim does not run on it: those planes are dropped here, so
		// every user of this list (water map, falls, wakes, MeshCut, BedCapture) sees no water there. Flowmap water
		// (rivers, also at sea level: river mouths) is never the sea; lakes sit at their own level.
		const auto* worldSpace = tes->interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
		const float seaLevel = worldSpace ? worldSpace->GetDefaultWaterHeight() : std::numeric_limits<float>::quiet_NaN();
		const auto isSea = [seaLevel](float a_height) { return std::abs(a_height - seaLevel) <= SEA_LEVEL_TOLERANCE; };  // false for NaN
		uint32_t seaPlanes = 0, lakePlanes = 0, riverPlanes = 0, seaCells = 0;

		if (auto waterSystem = RE::TESWaterSystem::GetSingleton()) {
			// Other threads add and remove water objects; hold the lock while reading them (as UnifiedWater does)
			RE::BSSpinLockGuard guard(waterSystem->lock);
			for (const auto& waterObject : waterSystem->waterObjects) {
				if (!waterObject)
					continue;
				const auto& plane = waterObject->plane;
				const float planeHeight = std::abs(plane.normal.z) > 1e-4f ? plane.constant / plane.normal.z : std::numeric_limits<float>::quiet_NaN();
				const auto* waterType = waterObject->waterType;
				const uint32_t formID = waterType ? waterType->GetFormID() : 0;
				const float flowScale = waterType && waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap) ? 1.0f : 0.0f;
				for (const auto& bound : waterObject->multiBounds) {
					if (!bound)
						continue;
					if (bound->size.z > MAX_FLAT_BOUND_HALF_HEIGHT) {
						slopedCount++;
						slopedFormID = formID;
						continue;
					}
					if (flowScale == 0.0f && isSea(bound->center.z)) {
						seaPlanes++;
						continue;
					}
					(flowScale > 0.0f ? riverPlanes : lakePlanes)++;
					Surface surface{ .minX = bound->center.x - bound->size.x,
						.minY = bound->center.y - bound->size.y,
						.maxX = bound->center.x + bound->size.x,
						.maxY = bound->center.y + bound->size.y,
						.height = bound->center.z,
						.planeHeight = planeHeight,
						.waterFormID = formID,
						.flowScale = flowScale };
					uint64_t key = 14695981039346656037ull;
					for (const float edge : { surface.minX, surface.minY, surface.maxX, surface.maxY })
						key = HashFloat(key, edge / 8.0f);
					surface.key = HashFloat(key, surface.height) & ~CELL_WATER_KEY;
					surfaces.push_back(surface);
				}
			}
		}

		if (auto interior = tes->interiorCell) {
			const float height = interior->GetRuntimeData().waterHeight;
			if (interior->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater) && height < UNSET_WATER_HEIGHT) {
				interiorWater = height;
				hasInteriorWater = true;
			}
		} else if (auto* grid = tes->gridCells) {
			for (uint32_t gx = 0; gx < grid->length; gx++) {
				for (uint32_t gy = 0; gy < grid->length; gy++) {
					auto* cell = GetGridCell(grid, gx, gy);
					if (!cell || cell->IsInteriorCell() || !cell->IsAttached())
						continue;
					auto* coordinates = cell->GetCoordinates();
					const float height = cell->GetExteriorWaterHeight();
					if (!coordinates || height <= -RE::NI_INFINITY)
						continue;
					if (isSea(height))
						seaCells++;
					else
						cellWater[MakeCellKey(coordinates->cellX, coordinates->cellY)] = height;
				}
			}
		}

		uint64_t signature = 14695981039346656037ull;
		for (const auto& surface : surfaces) {
			signature = HashFloat(signature, surface.minX);
			signature = HashFloat(signature, surface.minY);
			signature = HashFloat(signature, surface.height);
		}
		signature = HashFloat(signature, static_cast<float>(cellWater.size()));
		lastSignature = signature;

		const uint64_t counts = (uint64_t(seaPlanes) << 48) | (uint64_t(lakePlanes) << 32) | (uint64_t(riverPlanes) << 16) | seaCells;
		if (counts != lastClassCounts) {
			lastClassCounts = counts;
			logger::info("[Fluid Field] Water planes: sea {} (+{} sea cells, level {:.0f}, left out of the sim), lake {}, river {}",
				seaPlanes, seaCells, seaLevel, lakePlanes, riverPlanes);
		}
	}

	WaterSurfaces::Source WaterSurfaces::SampleHeight(float a_worldX, float a_worldY, float& a_height) const
	{
		float flowScale = 0.0f;
		return SampleHeight(a_worldX, a_worldY, a_height, flowScale);
	}

	WaterSurfaces::Source WaterSurfaces::SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale) const
	{
		uint64_t planeKey = 0;
		return SampleHeight(a_worldX, a_worldY, a_height, a_flowScale, planeKey);
	}

	WaterSurfaces::Source WaterSurfaces::SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale, uint64_t& a_planeKey) const
	{
		// Highest water object covering the point wins
		bool found = false;
		a_flowScale = 0.0f;
		a_planeKey = 0;
		for (const auto& surface : surfaces) {
			if (a_worldX < surface.minX || a_worldX > surface.maxX || a_worldY < surface.minY || a_worldY > surface.maxY)
				continue;
			if (!found || surface.height > a_height) {
				a_height = surface.height;
				a_flowScale = surface.flowScale;
				a_planeKey = surface.key;
			}
			found = true;
		}
		if (found)
			return Source::WaterObject;

		if (hasInteriorWater) {
			a_height = interiorWater;
			a_planeKey = CELL_WATER_KEY;
			return Source::CellWater;
		}

		const int32_t cellX = static_cast<int32_t>(std::floor(a_worldX / 4096.0f));
		const int32_t cellY = static_cast<int32_t>(std::floor(a_worldY / 4096.0f));
		if (const auto it = cellWater.find(MakeCellKey(cellX, cellY)); it != cellWater.end()) {
			a_height = it->second;
			a_planeKey = it->first | CELL_WATER_KEY;
			return Source::CellWater;
		}
		return Source::None;
	}

	void WaterSurfaces::CollectPlanes(float a_minX, float a_minY, float a_maxX, float a_maxY, std::vector<Plane>& a_planes) const
	{
		for (const auto& surface : surfaces) {
			if (surface.maxX < a_minX || surface.minX > a_maxX || surface.maxY < a_minY || surface.minY > a_maxY)
				continue;
			a_planes.push_back({ surface.minX, surface.minY, surface.maxX, surface.maxY, surface.height, Source::WaterObject });
		}
		if (hasInteriorWater) {
			a_planes.push_back({ a_minX, a_minY, a_maxX, a_maxY, interiorWater, Source::CellWater });
			return;
		}
		constexpr float CELL = 4096.0f;
		const auto x0 = static_cast<int32_t>(std::floor(a_minX / CELL));
		const auto y0 = static_cast<int32_t>(std::floor(a_minY / CELL));
		const auto x1 = static_cast<int32_t>(std::floor(a_maxX / CELL));
		const auto y1 = static_cast<int32_t>(std::floor(a_maxY / CELL));
		for (int32_t y = y0; y <= y1; y++) {
			for (int32_t x = x0; x <= x1; x++) {
				if (const auto it = cellWater.find(MakeCellKey(x, y)); it != cellWater.end())
					a_planes.push_back({ x * CELL, y * CELL, (x + 1) * CELL, (y + 1) * CELL, it->second, Source::CellWater });
			}
		}
	}

}
