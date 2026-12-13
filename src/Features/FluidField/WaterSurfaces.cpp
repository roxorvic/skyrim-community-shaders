#include "WaterSurfaces.h"

#include "EngineGrid.h"
#include "Globals.h"
#include "SeaWater.h"
#include "State.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>

namespace FluidFieldSim
{
	namespace
	{
		std::string LowercaseStr(const char* a_text)
		{
			std::string result(a_text ? a_text : "");
			std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return result;
		}

		bool IsCreekModel(const char* a_model)
		{
			const std::string model = LowercaseStr(a_model);
			return model.find("fxcreekflatlong") != std::string::npos || model.find("tundrastreamtransition") != std::string::npos ||
			       model.find("fxcreekflatlarge") != std::string::npos;
		}

		bool IsCreekWaterShapeName(const char* a_name)
		{
			const std::string name = LowercaseStr(a_name);
			return name.find("modeledwater") != std::string::npos || name.find("fakewater") != std::string::npos;
		}

		bool BuildCreekSurface(RE::TESObjectREFR& a_ref, RE::BSGeometry& a_geometry, WaterSurfaces::CreekSurface& a_out)
		{
			auto* triShape = a_geometry.AsTriShape();
			auto* renderer = a_geometry.GetGeometryRuntimeData().rendererData;
			if (!triShape || a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape || !renderer || !renderer->rawVertexData || !renderer->rawIndexData ||
				renderer->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_SKINNED))
				return false;
			const auto& counts = triShape->GetTrishapeRuntimeData();
			const uint32_t stride = renderer->vertexDesc.GetSize();
			const uint32_t posOffset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			if (stride < posOffset + 12 || counts.vertexCount == 0 || counts.triangleCount == 0)
				return false;

			const auto& transform = a_geometry.world;
			std::vector<RE::NiPoint3> world(counts.vertexCount);
			float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
			for (uint32_t i = 0; i < counts.vertexCount; i++) {
				float local[3];
				std::memcpy(local, renderer->rawVertexData + static_cast<std::size_t>(i) * stride + posOffset, sizeof(local));
				const RE::NiPoint3 p = transform * RE::NiPoint3(local[0], local[1], local[2]);
				world[i] = p;
				minX = std::min(minX, p.x);
				minY = std::min(minY, p.y);
				maxX = std::max(maxX, p.x);
				maxY = std::max(maxY, p.y);
			}
			if (!(maxX > minX) || !(maxY > minY))
				return false;

			constexpr float CELL = 32.0f;
			const uint32_t w = std::clamp(static_cast<uint32_t>(std::ceil((maxX - minX) / CELL)) + 1u, 1u, 256u);
			const uint32_t h = std::clamp(static_cast<uint32_t>(std::ceil((maxY - minY) / CELL)) + 1u, 1u, 256u);
			a_out.minX = minX;
			a_out.minY = minY;
			a_out.maxX = maxX;
			a_out.maxY = maxY;
			a_out.cellSize = CELL;
			a_out.width = w;
			a_out.height = h;
			a_out.heights.assign(static_cast<std::size_t>(w) * h, std::numeric_limits<float>::quiet_NaN());

			const uint16_t* indices = renderer->rawIndexData;
			for (uint32_t t = 0; t < counts.triangleCount; t++) {
				const uint16_t i0 = indices[t * 3], i1 = indices[t * 3 + 1], i2 = indices[t * 3 + 2];
				if (i0 >= counts.vertexCount || i1 >= counts.vertexCount || i2 >= counts.vertexCount)
					continue;
				const auto &p0 = world[i0], &p1 = world[i1], &p2 = world[i2];
				const float denom = (p1.y - p2.y) * (p0.x - p2.x) + (p2.x - p1.x) * (p0.y - p2.y);
				if (std::abs(denom) < 1e-3f)
					continue;
				const float triMinX = std::min({ p0.x, p1.x, p2.x }), triMaxX = std::max({ p0.x, p1.x, p2.x });
				const float triMinY = std::min({ p0.y, p1.y, p2.y }), triMaxY = std::max({ p0.y, p1.y, p2.y });
				const int x0 = std::max(0, static_cast<int>(std::floor((triMinX - minX) / CELL)));
				const int x1 = std::min(static_cast<int>(w) - 1, static_cast<int>(std::ceil((triMaxX - minX) / CELL)));
				const int y0 = std::max(0, static_cast<int>(std::floor((triMinY - minY) / CELL)));
				const int y1 = std::min(static_cast<int>(h) - 1, static_cast<int>(std::ceil((triMaxY - minY) / CELL)));
				for (int iy = y0; iy <= y1; iy++) {
					const float py = minY + (static_cast<float>(iy) + 0.5f) * CELL;
					for (int ix = x0; ix <= x1; ix++) {
						const float px = minX + (static_cast<float>(ix) + 0.5f) * CELL;
						const float b0 = ((p1.y - p2.y) * (px - p2.x) + (p2.x - p1.x) * (py - p2.y)) / denom;
						const float b1 = ((p2.y - p0.y) * (px - p2.x) + (p0.x - p2.x) * (py - p2.y)) / denom;
						const float b2 = 1.0f - b0 - b1;
						if (b0 >= -0.05f && b1 >= -0.05f && b2 >= -0.05f) {
							const float z = b0 * p0.z + b1 * p1.z + b2 * p2.z;
							float& dst = a_out.heights[static_cast<std::size_t>(iy) * w + ix];
							if (!std::isfinite(dst) || z > dst)
								dst = z;
						}
					}
				}
			}

			std::vector<float> validZ;
			float bestHighZ = -FLT_MAX, bestLowZ = FLT_MAX;
			float tailPos[2]{};
			for (uint32_t iy = 0; iy < h; iy++) {
				for (uint32_t ix = 0; ix < w; ix++) {
					const float z = a_out.heights[static_cast<std::size_t>(iy) * w + ix];
					if (!std::isfinite(z))
						continue;
					validZ.push_back(z);
					const float wx = minX + (static_cast<float>(ix) + 0.5f) * CELL;
					const float wy = minY + (static_cast<float>(iy) + 0.5f) * CELL;
					if (z > bestHighZ) {
						bestHighZ = z;
						a_out.headPos[0] = wx;
						a_out.headPos[1] = wy;
						a_out.headPos[2] = z;
					}
					if (z < bestLowZ) {
						bestLowZ = z;
						tailPos[0] = wx;
						tailPos[1] = wy;
					}
				}
			}
			if (validZ.empty())
				return false;
			std::nth_element(validZ.begin(), validZ.begin() + validZ.size() / 2, validZ.end());
			a_out.medianHeight = validZ[validZ.size() / 2];

			const float dx = tailPos[0] - a_out.headPos[0], dy = tailPos[1] - a_out.headPos[1];
			const float len = std::hypot(dx, dy);
			a_out.headDir[0] = len > 1.0f ? dx / len : 1.0f;
			a_out.headDir[1] = len > 1.0f ? dy / len : 0.0f;
			const float pxAxis = -a_out.headDir[1], pyAxis = a_out.headDir[0];
			float minP = FLT_MAX, maxP = -FLT_MAX;
			for (uint32_t iy = 0; iy < h; iy++) {
				for (uint32_t ix = 0; ix < w; ix++) {
					if (!std::isfinite(a_out.heights[static_cast<std::size_t>(iy) * w + ix]))
						continue;
					const float wx = minX + (static_cast<float>(ix) + 0.5f) * CELL;
					const float wy = minY + (static_cast<float>(iy) + 0.5f) * CELL;
					const float proj = wx * pxAxis + wy * pyAxis;
					minP = std::min(minP, proj);
					maxP = std::max(maxP, proj);
				}
			}
			a_out.halfWidth = std::clamp(0.5f * (maxP - minP), 40.0f, 250.0f);
			a_out.refFormID = a_ref.GetFormID();
			a_out.geometry.reset(&a_geometry);
			return true;
		}
	}  // namespace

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
		creeks.clear();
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
		creeks.clear();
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

		// Capture creek/rapids FX meshes (modeledWater / FakeWater) as flowable bodies
		const auto scanCreeks = [&](RE::TESObjectCELL* a_cell, bool a_requireAttached) {
			if (!a_cell || (a_requireAttached && !a_cell->IsAttached()))
				return;
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
					return RE::BSContainer::ForEachResult::kContinue;
				const auto* base = a_ref->GetBaseObject();
				const auto* model = base ? base->As<RE::TESModel>() : nullptr;
				if (!model || !IsCreekModel(model->GetModel()))
					return RE::BSContainer::ForEachResult::kContinue;
				auto* root = a_ref->Get3D();
				if (!root)
					return RE::BSContainer::ForEachResult::kContinue;
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
					if (!a_geometry || !IsCreekWaterShapeName(a_geometry->name.c_str()))
						return RE::BSVisit::BSVisitControl::kContinue;
					CreekSurface creek;
					if (BuildCreekSurface(*a_ref, *a_geometry, creek)) {
						uint64_t key = 14695981039346656037ull;
						for (const float edge : { creek.minX, creek.minY, creek.maxX, creek.maxY })
							key = HashFloat(key, edge / 8.0f);
						key = HashFloat(key, creek.medianHeight) & ~CELL_WATER_KEY;
						creek.key = key ? key : 1ull;
						creeks.push_back(std::move(creek));
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
				return RE::BSContainer::ForEachResult::kContinue;
			});
		};
		if (tes->interiorCell) {
			scanCreeks(tes->interiorCell, true);
		} else if (auto* grid = tes->gridCells) {
			for (uint32_t gx = 0; gx < grid->length; gx++)
				for (uint32_t gy = 0; gy < grid->length; gy++)
					scanCreeks(GetGridCell(grid, gx, gy), true);
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (auto* ws = player ? player->GetWorldspace() : nullptr)
				scanCreeks(ws->persistentCell, false);
		}
		// Connected components of overlapping/adjacent creeks (within 64 u) share one plane key
		if (creeks.size() > 1) {
			std::vector<uint8_t> visited(creeks.size(), 0);
			std::vector<std::size_t> comp;
			for (std::size_t s = 0; s < creeks.size(); s++) {
				if (visited[s])
					continue;
				comp.clear();
				comp.push_back(s);
				visited[s] = 1;
				uint64_t minKey = creeks[s].key;
				for (std::size_t h = 0; h < comp.size(); h++) {
					const auto& a = creeks[comp[h]];
					for (std::size_t bIdx = 0; bIdx < creeks.size(); bIdx++) {
						if (visited[bIdx])
							continue;
						const auto& b = creeks[bIdx];
						if (a.minX <= b.maxX + 64.0f && b.minX <= a.maxX + 64.0f && a.minY <= b.maxY + 64.0f && b.minY <= a.maxY + 64.0f) {
							visited[bIdx] = 1;
							minKey = std::min(minKey, b.key);
							comp.push_back(bIdx);
						}
					}
				}
				for (const auto idx : comp)
					creeks[idx].key = minKey;
			}
		}

		uint64_t signature = 14695981039346656037ull;
		for (const auto& surface : surfaces) {
			signature = HashFloat(signature, surface.minX);
			signature = HashFloat(signature, surface.minY);
			signature = HashFloat(signature, surface.height);
		}
		for (const auto& creek : creeks) {
			signature = HashFloat(signature, creek.minX);
			signature = HashFloat(signature, creek.minY);
			signature = HashFloat(signature, creek.medianHeight);
		}
		signature = HashFloat(signature, static_cast<float>(creeks.size()));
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
		bool hasCandidate = false;
		float bestLevel = 0.0f, bestFlow = 0.0f;
		uint64_t bestKey = 0;
		bool bestReaches = false;
		const auto consider = [&](float a_level, float a_flow, uint64_t a_key) {
			const bool reaches = std::isfinite(a_bed) && a_level + BODY_REACH > a_bed;
			if (!hasCandidate) {
				hasCandidate = true;
				bestLevel = a_level;
				bestFlow = a_flow;
				bestKey = a_key;
				bestReaches = reaches;
				return;
			}
			if (reaches && (!bestReaches || a_level < bestLevel)) {
				bestLevel = a_level;
				bestFlow = a_flow;
				bestKey = a_key;
				bestReaches = true;
			} else if (!bestReaches && !reaches && a_level > bestLevel) {
				bestLevel = a_level;
				bestFlow = a_flow;
				bestKey = a_key;
			}
		};
		if (body)
			consider(body->HeightAt(a_worldX, a_worldY), body->flowScale, body->key);
		for (const auto& creek : creeks) {
			float creekZ = 0.0f;
			if (creek.Sample(a_worldX, a_worldY, creekZ))
				consider(creekZ, 1.0f, creek.key);
		}
		if (hasCandidate) {
			a_height = bestLevel;
			a_flowScale = bestFlow;
			a_planeKey = bestKey;
			return Source::WaterObject;
		}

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
		for (const auto& creek : creeks) {
			if (creek.maxX < a_minX || creek.minX > a_maxX || creek.maxY < a_minY || creek.minY > a_maxY)
				continue;
			a_planes.push_back({ creek.minX, creek.minY, creek.maxX, creek.maxY, creek.medianHeight, Source::WaterObject });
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
