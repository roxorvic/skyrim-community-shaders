#include "WaterSurfaces.h"

#include "EngineGrid.h"
#include "Globals.h"
#include "SeaWater.h"
#include "State.h"

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Water objects whose bound is taller than this are tilted (rapids, waterfalls); Skin uses the same cut-off. */
		constexpr float MAX_FLAT_BOUND_HALF_HEIGHT = 10.0f;
		/** @brief Planes with a smaller normal Z than this (steeper than 60 degrees) have no usable height field. */
		constexpr float MIN_TILTED_NORMAL_Z = 0.5f;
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
		slopedCount = 0;
		tiltedTaken = 0;
		hasInteriorWater = false;
		updatesUntilRebuild = 0;
		lastSignature = 0;
		lastClassCounts = ~0ull;
		lastPlaneLogHash = 0;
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
		tiltedTaken = 0;
		slopedFormID = 0;
		hasInteriorWater = false;

		auto tes = RE::TES::GetSingleton();
		if (!tes)
			return;

		// The sim does not run on the sea (SeaWater): its planes are dropped here, so every user of this list (water map, falls,
		// wakes, MeshCut, BedCapture) sees no water there. Cells go first: their sea-level water types are sea forms.
		const auto* worldSpace = tes->interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
		const float seaLevel = worldSpace ? worldSpace->GetDefaultWaterHeight() : std::numeric_limits<float>::quiet_NaN();
		std::unordered_set<uint32_t> seaForms;
		if (worldSpace && worldSpace->worldWater)
			seaForms.insert(worldSpace->worldWater->GetFormID());
		uint32_t seaPlanes = 0, keptPlanes = 0, seaCells = 0;
		std::string planeLog;
		uint64_t planeLogHash = 14695981039346656037ull;
		const auto logPlane = [&](const char* a_kind, uint32_t a_formID, float a_x, float a_y, float a_height, SeaWater::Reason a_reason) {
			planeLog += std::format("\n    {} {:08X} at ({:.0f}, {:.0f}) z {:.1f}: {}", a_kind, a_formID, a_x, a_y, a_height, SeaWater::Name(a_reason));
			for (const float value : { static_cast<float>(a_formID & 0xFFFFFF), a_x / 64.0f, a_y / 64.0f, a_height, static_cast<float>(a_reason) })
				planeLogHash = HashFloat(planeLogHash, value);
		};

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
					const auto* cellType = cell->extraList.GetByType<RE::ExtraCellWaterType>();
					const auto* form = cellType && cellType->water ? cellType->water : worldSpace ? worldSpace->worldWater :
					                                                                                nullptr;
					const uint32_t formID = form ? form->GetFormID() : 0;
					const auto reason = SeaWater::Classify(seaLevel, seaForms, height, formID, true);
					logPlane("cell", formID, coordinates->cellX * 4096.0f, coordinates->cellY * 4096.0f, height, reason);
					if (SeaWater::IsSea(reason)) {
						seaCells++;
						if (form)
							seaForms.insert(formID);
					} else
						cellWater[MakeCellKey(coordinates->cellX, coordinates->cellY)] = height;
				}
			}
		}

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
					const bool tilted = bound->size.z > MAX_FLAT_BOUND_HALF_HEIGHT;
					if (tilted && !(std::abs(plane.normal.z) >= MIN_TILTED_NORMAL_Z)) {
						slopedCount++;
						slopedFormID = formID;
						continue;
					}
					const auto reason = SeaWater::Classify(seaLevel, seaForms, bound->center.z, formID, false);
					logPlane("plane", formID, bound->center.x, bound->center.y, bound->center.z, reason);
					if (SeaWater::IsSea(reason)) {
						seaPlanes++;
						continue;
					}
					keptPlanes++;
					if (tilted)
						tiltedTaken++;
					Surface surface{ .minX = bound->center.x - bound->size.x,
						.minY = bound->center.y - bound->size.y,
						.maxX = bound->center.x + bound->size.x,
						.maxY = bound->center.y + bound->size.y,
						.height = bound->center.z,
						.planeHeight = planeHeight,
						.waterFormID = formID,
						.flowScale = flowScale,
						.centreX = bound->center.x,
						.centreY = bound->center.y };
					if (tilted) {
						surface.slopeX = -plane.normal.x / plane.normal.z;
						surface.slopeY = -plane.normal.y / plane.normal.z;
					}
					uint64_t key = 14695981039346656037ull;
					for (const float edge : { surface.minX, surface.minY, surface.maxX, surface.maxY })
						key = HashFloat(key, edge / 8.0f);
					surface.key = HashFloat(key, surface.height) & ~CELL_WATER_KEY;
					surfaces.push_back(surface);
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

		if (tiltedTaken && globals::state->IsDeveloperMode() && tiltedTaken != lastTiltedLogged)
			logger::info("[Fluid Field] Tilted vanilla planes taken in as sloped bodies: {} ({} near-vertical skipped)", tiltedTaken, slopedCount);
		lastTiltedLogged = tiltedTaken;

		const uint64_t counts = (uint64_t(seaPlanes) << 48) | (uint64_t(keptPlanes) << 32) | seaCells;
		const bool listPlanes = globals::state->IsDeveloperMode() && planeLogHash != lastPlaneLogHash;
		if (counts != lastClassCounts || listPlanes) {
			lastClassCounts = counts;
			lastPlaneLogHash = planeLogHash;
			logger::info("[Fluid Field] Water planes: sea {} (+{} sea cells, level {:.0f}, {} sea forms, left out of the sim), in the sim {}{}",
				seaPlanes, seaCells, seaLevel, seaForms.size(), keptPlanes, listPlanes ? planeLog : std::string());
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
		return SampleHeight(a_worldX, a_worldY, a_height, a_flowScale, a_planeKey, std::numeric_limits<float>::quiet_NaN());
	}

	WaterSurfaces::Source WaterSurfaces::SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale, uint64_t& a_planeKey, float a_bed) const
	{
		a_flowScale = 0.0f;
		a_planeKey = 0;
		const Surface* body = SelectBody(surfaces.begin(), surfaces.end(), a_worldX, a_worldY, a_bed);
		const bool found = body != nullptr;
		if (found) {
			a_height = body->HeightAt(a_worldX, a_worldY);
			a_flowScale = body->flowScale;
			a_planeKey = body->key;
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
