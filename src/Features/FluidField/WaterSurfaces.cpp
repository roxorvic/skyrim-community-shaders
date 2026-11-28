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
		hasInteriorWater = false;
		updatesUntilRebuild = 0;
		lastSignature = 0;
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
		hasInteriorWater = false;

		auto tes = RE::TES::GetSingleton();
		if (!tes)
			return;

		if (auto waterSystem = RE::TESWaterSystem::GetSingleton()) {
			// Other threads add and remove water objects; hold the lock while reading them (as UnifiedWater does)
			RE::BSSpinLockGuard guard(waterSystem->lock);
			for (const auto& waterObject : waterSystem->waterObjects) {
				if (!waterObject)
					continue;
				const bool flowing = waterObject->waterType && waterObject->waterType->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap);
				for (const auto& bound : waterObject->multiBounds) {
					if (!bound || bound->size.z > MAX_FLAT_BOUND_HALF_HEIGHT)
						continue;
					surfaces.push_back({ .minX = bound->center.x - bound->size.x,
						.minY = bound->center.y - bound->size.y,
						.maxX = bound->center.x + bound->size.x,
						.maxY = bound->center.y + bound->size.y,
						.height = bound->center.z,
						.flowing = flowing });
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
					if (coordinates && height > -RE::NI_INFINITY)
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
	}

	void WaterSurfaces::CollectPlanes(float a_minX, float a_minY, float a_maxX, float a_maxY, std::vector<Plane>& a_planes) const
	{
		for (const auto& surface : surfaces) {
			if (surface.maxX < a_minX || surface.minX > a_maxX || surface.maxY < a_minY || surface.minY > a_maxY)
				continue;
			a_planes.push_back({ surface.minX, surface.minY, surface.maxX, surface.maxY, surface.height, surface.flowing });
		}
		if (hasInteriorWater) {
			a_planes.push_back({ a_minX, a_minY, a_maxX, a_maxY, interiorWater });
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
					a_planes.push_back({ x * CELL, y * CELL, (x + 1) * CELL, (y + 1) * CELL, it->second });
			}
		}
	}

}
