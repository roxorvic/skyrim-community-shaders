#include "WaterfallSources.h"

#include "EngineGrid.h"
#include "Globals.h"
#include "LandscapeCache.h"
#include "State.h"
#include "WaterSurfaces.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace FluidFieldSim
{
	namespace
	{
		/** @brief The lowest part of a body (this fraction of its height) is where it lands. */
		constexpr float PLUNGE_BAND = 0.15f;
		/** @brief The plunge band is at least this tall, world units. */
		constexpr float MIN_PLUNGE_BAND = 32.0f;
		/** @brief The water surface may lie this far below a body's lowest point and still catch it. */
		constexpr float MAX_DROP_TO_WATER = 400.0f;
		/** @brief A body must start at least this far above the water it lands in. */
		constexpr float MIN_DROP = 64.0f;
		/** @brief A body whose top lies this close to a water's surface tips over from it: that water's brink. */
		constexpr float BRINK_MATCH = 128.0f;
		/** @brief Step of the walk from found water to the body's edge, world units. */
		constexpr float EDGE_STEP = 32.0f;
		/** @brief Vertices kept per body to find where it meets the water. */
		constexpr std::size_t MAX_POINTS = 512;
		/** @brief Bodies landing closer than this are one fall. */
		constexpr float MERGE_DISTANCE = 400.0f;
		/** @brief Narrowest a fall's plunge counts as, world units. */
		constexpr float MIN_WIDTH = 96.0f;

		/** @brief D56: near zero; only marks a fall's emitter (spreading out from a point dented the water). */
		constexpr float RADIAL_SPEED = 0.001f;
		/** @brief A falls this tall and this wide (world units: 10 m, 11.5 m) hits its pool at the solver's own strength. Taller
		 * and wider ones hit harder, a thin trickle much less: it carries less water. */
		constexpr float REFERENCE_HEIGHT = 700.0f;
		constexpr float REFERENCE_WIDTH = 800.0f;

		/** @brief How hard a landing hits its pool for its size, against the reference falls. */
		float LandingSize(float a_width, float a_height)
		{
			return std::clamp(std::pow(a_width / REFERENCE_WIDTH, 0.75f) * std::sqrt(a_height / REFERENCE_HEIGHT), 0.2f, 2.5f);
		}

		/** @brief Foam made per second at the plunge. */
		constexpr float FOAM_RATE = 0.3f;

		std::string Lowercase(const char* a_text)
		{
			std::string result(a_text ? a_text : "");
			std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return result;
		}

		bool IsWaterfallBody(const char* a_model)
		{
			const std::string model = Lowercase(a_model);
			return model.find("effects\\") != std::string::npos && (model.find("waterfallbody") != std::string::npos || model.find("waterfallthin") != std::string::npos);
		}

		const char* ModelOf(const RE::TESBoundObject* a_base)
		{
			const auto* model = a_base ? a_base->As<RE::TESModel>() : nullptr;
			return model ? model->GetModel() : nullptr;
		}
	}

	void WaterfallSources::Clear()
	{
		bodies.clear();
		falls.clear();
		landings.clear();
		brinks.clear();
		landingBrink.clear();
		brinkCounter.clear();
		for (auto& slots : slotBodies)
			slots.clear();
		phantomCount = 0;
		droppedCount = 0;
		updatesUntilScan = 0;
	}

	bool WaterfallSources::ReadBody(RE::TESObjectREFR& a_ref, Body& a_body)
	{
		auto* root = a_ref.Get3D();
		if (!root)
			return false;

		// World-space vertices, where the mesh keeps them on the CPU
		std::vector<RE::NiPoint3> points;
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			auto* triShape = a_geometry->AsTriShape();
			auto* renderer = a_geometry->GetGeometryRuntimeData().rendererData;
			if (!triShape || !renderer || !renderer->rawVertexData)
				return RE::BSVisit::BSVisitControl::kContinue;
			const auto& counts = triShape->GetTrishapeRuntimeData();
			const uint32_t stride = renderer->vertexDesc.GetSize();
			const uint32_t positionOffset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			if (stride < positionOffset + 12)
				return RE::BSVisit::BSVisitControl::kContinue;
			const auto& transform = a_geometry->world;
			for (uint32_t i = 0; i < counts.vertexCount; i++) {
				float local[3];
				std::memcpy(local, renderer->rawVertexData + static_cast<std::size_t>(i) * stride + positionOffset, sizeof(local));
				points.push_back(transform * RE::NiPoint3(local[0], local[1], local[2]));
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});

		// Without vertex data, the corners of the reference's bounds
		if (points.size() < 4) {
			points.clear();
			const auto boundMin = a_ref.GetBoundMin();
			const auto boundMax = a_ref.GetBoundMax();
			const auto& transform = root->world;
			for (int corner = 0; corner < 8; corner++) {
				const RE::NiPoint3 local((corner & 1) ? boundMax.x : boundMin.x, (corner & 2) ? boundMax.y : boundMin.y, (corner & 4) ? boundMax.z : boundMin.z);
				points.push_back(transform * local);
			}
		}

		float minZ = FLT_MAX;
		float maxZ = -FLT_MAX;
		for (const auto& p : points) {
			minZ = std::min(minZ, p.z);
			maxZ = std::max(maxZ, p.z);
		}
		const float band = std::max((maxZ - minZ) * PLUNGE_BAND, MIN_PLUNGE_BAND);

		// The plunge is the centre of the lowest band; the fall runs from the top band toward it
		RE::NiPoint3 low{}, high{};
		uint32_t lowCount = 0, highCount = 0;
		float lowMin[2] = { FLT_MAX, FLT_MAX }, lowMax[2] = { -FLT_MAX, -FLT_MAX };
		float highMin[2] = { FLT_MAX, FLT_MAX }, highMax[2] = { -FLT_MAX, -FLT_MAX };
		for (const auto& p : points) {
			if (p.z <= minZ + band) {
				low += p;
				lowCount++;
				lowMin[0] = std::min(lowMin[0], p.x);
				lowMin[1] = std::min(lowMin[1], p.y);
				lowMax[0] = std::max(lowMax[0], p.x);
				lowMax[1] = std::max(lowMax[1], p.y);
			}
			if (p.z >= maxZ - band) {
				high += p;
				highCount++;
				highMin[0] = std::min(highMin[0], p.x);
				highMin[1] = std::min(highMin[1], p.y);
				highMax[0] = std::max(highMax[0], p.x);
				highMax[1] = std::max(highMax[1], p.y);
			}
		}
		if (lowCount == 0 || highCount == 0)
			return false;
		low /= static_cast<float>(lowCount);
		high /= static_cast<float>(highCount);

		a_body.plunge[0] = low.x;
		a_body.plunge[1] = low.y;
		a_body.plunge[2] = low.z;
		a_body.lowest = minZ;
		a_body.highest = maxZ;
		a_body.top[0] = high.x;
		a_body.top[1] = high.y;
		a_body.topWidth = std::max(std::max(highMax[0] - highMin[0], highMax[1] - highMin[1]), MIN_WIDTH);
		const std::size_t step = (points.size() + MAX_POINTS - 1) / MAX_POINTS;
		for (std::size_t i = 0; i < points.size(); i += step)
			a_body.points.push_back(points[i]);
		a_body.width = std::max(std::max(lowMax[0] - lowMin[0], lowMax[1] - lowMin[1]), MIN_WIDTH);
		const float dx = low.x - high.x;
		const float dy = low.y - high.y;
		const float length = std::sqrt(dx * dx + dy * dy);
		a_body.direction[0] = length > 1.0f ? dx / length : 0.0f;
		a_body.direction[1] = length > 1.0f ? dy / length : 0.0f;
		return true;
	}

	void WaterfallSources::Update(const WaterSurfaces& a_water, float a_centreX, float a_centreY, float a_halfSize, const LandscapeCache* a_landscape)
	{
		if (updatesUntilScan > 0) {
			updatesUntilScan--;
			return;
		}
		updatesUntilScan = SCAN_INTERVAL;

		auto* tes = RE::TES::GetSingleton();
		if (!tes)
			return;

		struct Found
		{
			Fall fall;
			float distance;
			std::size_t body;  // Into chain
			uint64_t key;      // Its water body
			int merged;        // Into landings / brinks, or -1
		};
		std::vector<Found> found[2];  // Landings, brinks
		std::vector<FallChains::Body> chain;
		std::vector<uint32_t> chainForms;  // Each chain body's form ID
		std::vector<Fall> phantoms;        // Landings on dry ground: their plane runs on under the land
		const auto groundAt = [&](float a_x, float a_y) {
			float ground = std::numeric_limits<float>::quiet_NaN();
			if (!a_landscape || !a_landscape->SampleHeight(a_x, a_y, ground))
				ground = std::numeric_limits<float>::quiet_NaN();
			return ground;
		};
		// For the body visited last (chain.back())
		const auto add = [&](int a_kind, float a_x, float a_y, float a_surface, float a_width, const float a_direction[2], float a_height, uint64_t a_key) {
			Found f{ .body = chain.size() - 1, .key = a_key, .merged = -1 };
			f.fall.plunge[0] = a_x;
			f.fall.plunge[1] = a_y;
			f.fall.plunge[2] = a_surface;
			f.fall.width = a_width;
			f.fall.direction[0] = a_direction[0];
			f.fall.direction[1] = a_direction[1];
			f.fall.height = a_height;
			f.distance = std::hypot(a_x - a_centreX, a_y - a_centreY);
			found[a_kind].push_back(f);
		};
		const auto visitCell = [&](RE::TESObjectCELL* a_cell, bool a_requireAttached) {
			if (!a_cell || (a_requireAttached && !a_cell->IsAttached()))
				return;
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || !a_ref->Get3D())
					return RE::BSContainer::ForEachResult::kContinue;
				if (!IsWaterfallBody(ModelOf(a_ref->GetBaseObject())))
					return RE::BSContainer::ForEachResult::kContinue;
				const auto position = a_ref->GetPosition();
				if (std::abs(position.x - a_centreX) > a_halfSize + 2048.0f || std::abs(position.y - a_centreY) > a_halfSize + 2048.0f)
					return RE::BSContainer::ForEachResult::kContinue;

				auto [it, added] = bodies.try_emplace(a_ref->GetFormID());
				if (added && !ReadBody(*a_ref, it->second)) {
					bodies.erase(it);
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const Body& body = it->second;
				chain.push_back({ .foot = { body.plunge[0], body.plunge[1], body.lowest }, .footWidth = body.width, .top = { body.top[0], body.top[1], body.highest }, .topWidth = body.topWidth });
				chainForms.push_back(a_ref->GetFormID());
				const bool landsInside = std::abs(body.plunge[0] - a_centreX) <= a_halfSize && std::abs(body.plunge[1] - a_centreY) <= a_halfSize;

				// A landing: the water's surface below its top and not far below its bottom; where the body crosses that
				// surface (a tall falls goes on far underwater), else its bottom
				float surface = 0.0f;
				float flowScale = 0.0f;
				uint64_t landingKey = 0;
				const float ground = groundAt(body.plunge[0], body.plunge[1]);
				bool lands = false;
				const bool overWater = landsInside && a_water.SampleHeight(body.plunge[0], body.plunge[1], surface, flowScale, landingKey, ground) != WaterSurfaces::Source::None &&
				                       surface > body.lowest - MAX_DROP_TO_WATER && surface < body.highest - MIN_DROP;
				if (overWater && !FallChains::Flowable(ground, surface))
					phantoms.push_back({ .plunge = { body.plunge[0], body.plunge[1], surface }, .height = ground });
				else if (overWater) {
					lands = true;
					const float band = std::max((body.highest - body.lowest) * PLUNGE_BAND, MIN_PLUNGE_BAND);
					float sum[2]{}, lo[2] = { FLT_MAX, FLT_MAX }, hi[2] = { -FLT_MAX, -FLT_MAX };
					uint32_t count = 0;
					for (const auto& p : body.points) {
						if (std::abs(p.z - surface) > band)
							continue;
						sum[0] += p.x;
						sum[1] += p.y;
						lo[0] = std::min(lo[0], p.x);
						lo[1] = std::min(lo[1], p.y);
						hi[0] = std::max(hi[0], p.x);
						hi[1] = std::max(hi[1], p.y);
						count++;
					}
					if (count > 0) {
						// The sheet's front face at the waterline, not its middle: the mesh has depth (some are tubes), and
						// what the falls do to the water starts in front of it
						const float centre[2] = { sum[0] / count, sum[1] / count };
						float front = 0.0f;
						for (const auto& p : body.points) {
							if (std::abs(p.z - surface) <= band)
								front = std::max(front, (p.x - centre[0]) * body.direction[0] + (p.y - centre[1]) * body.direction[1]);
						}
						add(0, centre[0] + body.direction[0] * front, centre[1] + body.direction[1] * front, surface, std::max(std::max(hi[0] - lo[0], hi[1] - lo[1]), MIN_WIDTH),
							body.direction, body.highest - surface, landingKey);
					} else
						add(0, body.plunge[0], body.plunge[1], surface, body.width, body.direction, body.highest - surface, landingKey);
				}

				// A brink: its top at a water's surface, the water it drains. Looked for back upstream too: the top often sits
				// over the water below (another cell's level). Never the water it lands in: a short falls' body goes on under
				// its own pool with its top not far over it, and read as a brink there it drained and cut that pool
				if (std::abs(body.top[0] - a_centreX) <= a_halfSize && std::abs(body.top[1] - a_centreY) <= a_halfSize) {
					for (const float back : { 0.0f, 0.5f, 1.0f, 2.0f }) {
						const float x = body.top[0] - body.direction[0] * back * body.topWidth;
						const float y = body.top[1] - body.direction[1] * back * body.topWidth;
						float brinkSurface = 0.0f;
						uint64_t brinkKey = 0;
						const float brinkGround = groundAt(x, y);
						if (a_water.SampleHeight(x, y, brinkSurface, flowScale, brinkKey, brinkGround) != WaterSurfaces::Source::None && FallChains::Flowable(brinkGround, brinkSurface) &&
							std::abs(brinkSurface - body.highest) <= BRINK_MATCH && brinkSurface > body.lowest + MIN_DROP && !(lands && std::abs(brinkSurface - surface) < MIN_DROP)) {
							// Where the water found back upstream ends along the falls' direction, not the mesh top past it
							float edge[2] = { x, y };
							const float reach = back * body.topWidth;
							for (float t = EDGE_STEP; t <= reach + EDGE_STEP; t += EDGE_STEP) {
								const float u = std::min(t, reach);
								const float sx = x + body.direction[0] * u, sy = y + body.direction[1] * u;
								float edgeSurface = 0.0f, edgeScale = 0.0f;
								uint64_t edgeKey = 0;
								if (a_water.SampleHeight(sx, sy, edgeSurface, edgeScale, edgeKey, groundAt(sx, sy)) == WaterSurfaces::Source::None || edgeKey != brinkKey)
									break;
								edge[0] = sx;
								edge[1] = sy;
							}
							add(1, edge[0], edge[1], brinkSurface, body.topWidth, body.direction, body.highest - brinkSurface, brinkKey);
							break;
						}
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		};

		if (tes->interiorCell) {
			visitCell(tes->interiorCell, true);
		} else if (auto* grid = tes->gridCells) {
			for (uint32_t gx = 0; gx < grid->length; gx++) {
				for (uint32_t gy = 0; gy < grid->length; gy++)
					visitCell(GetGridCell(grid, gx, gy), true);
			}
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (auto* worldspace = player ? player->GetWorldspace() : nullptr)
				visitCell(worldspace->persistentCell, false);
		}

		// Add synthetic head springs for creek/rapids bodies without an upstream water source
		for (const auto& creek : a_water.GetCreeks()) {
			if (std::abs(creek.headPos[0] - a_centreX) > a_halfSize || std::abs(creek.headPos[1] - a_centreY) > a_halfSize)
				continue;
			const float probeX = creek.headPos[0] - creek.headDir[0] * 64.0f;
			const float probeY = creek.headPos[1] - creek.headDir[1] * 64.0f;
			float upSurface = 0.0f;
			if (a_water.SampleHeight(probeX, probeY, upSurface) != WaterSurfaces::Source::None && upSurface >= creek.headPos[2] - 16.0f)
				continue;
			chain.push_back({ .foot = { creek.headPos[0], creek.headPos[1], creek.headPos[2] }, .footWidth = 2.0f * creek.halfWidth, .top = { creek.headPos[0], creek.headPos[1], creek.headPos[2] + 150.0f }, .topWidth = 2.0f * creek.halfWidth });
			chainForms.push_back(creek.refFormID ^ 0x40000000u);
			add(0, creek.headPos[0], creek.headPos[1], creek.headPos[2], 2.0f * creek.halfWidth, creek.headDir, 150.0f, creek.key);
		}

		// Bodies close together on the same water (a wide fall is several meshes) are one
		const auto merge = [](std::vector<Found>& a_found, std::vector<Fall>& a_out, std::size_t a_most) {
			std::sort(a_found.begin(), a_found.end(), [](const Found& a, const Found& b) { return a.distance < b.distance; });
			a_out.clear();
			std::vector<float> weights;
			for (auto& f : a_found) {
				bool merged = false;
				for (std::size_t i = 0; i < a_out.size(); i++) {
					auto& fall = a_out[i];
					const float distance = std::hypot(f.fall.plunge[0] - fall.plunge[0], f.fall.plunge[1] - fall.plunge[1]);
					if (distance > MERGE_DISTANCE || std::abs(f.fall.plunge[2] - fall.plunge[2]) > MIN_DROP)
						continue;
					// Weighted by width; the merged fall spans both
					const float w = weights[i];
					const float lw = f.fall.width;
					for (int k = 0; k < 2; k++) {
						fall.plunge[k] = (fall.plunge[k] * w + f.fall.plunge[k] * lw) / (w + lw);
						fall.direction[k] = fall.direction[k] * w + f.fall.direction[k] * lw;
					}
					const float length = std::hypot(fall.direction[0], fall.direction[1]);
					if (length > 1e-3f) {
						fall.direction[0] /= length;
						fall.direction[1] /= length;
					}
					fall.width = std::max(fall.width, distance + 0.5f * (fall.width + lw));
					fall.height = std::max(fall.height, f.fall.height);
					weights[i] = w + lw;
					f.merged = static_cast<int>(i);
					merged = true;
					break;
				}
				if (!merged && a_out.size() < a_most) {
					f.merged = static_cast<int>(a_out.size());
					a_out.push_back(f.fall);
					weights.push_back(f.fall.width);
				}
			}
		};
		const auto used = [](const std::vector<Fall>& a_ends) { return std::count_if(a_ends.begin(), a_ends.end(), [](const Fall& f) { return f.width > 0.0f; }); };
		const std::ptrdiff_t before[2] = { used(landings), used(brinks) };
		std::vector<Fall> merged[2];
		merge(found[0], merged[0], MAX_CURRENTS);
		merge(found[1], merged[1], MAX_CURRENTS);
		// Each end keeps its slot while it exists, so the counters and drives indexed by slot stay its own
		std::size_t dropped = 0;
		for (int kind = 0; kind < 2; kind++) {
			std::vector<std::vector<uint32_t>> members(merged[kind].size());
			for (const auto& f : found[kind]) {
				if (f.merged >= 0)
					members[f.merged].push_back(chainForms[f.body]);
				else
					dropped++;
			}
			slotBodies[kind].resize(MAX_CURRENTS);
			const auto slotOf = FallChains::AssignSlots(members, slotBodies[kind]);
			auto& ends = kind == 0 ? landings : brinks;
			ends.assign(MAX_CURRENTS, Fall{});
			for (std::size_t m = 0; m < merged[kind].size(); m++)
				ends[slotOf[m]] = merged[kind][m];
			for (auto& f : found[kind])
				f.merged = f.merged >= 0 ? slotOf[f.merged] : -1;
		}
		for (const auto& f : found[0]) {
			chain[f.body].landing = f.merged;
			chain[f.body].landingLevel = f.fall.plunge[2];
			chain[f.body].landingKey = f.key;
		}
		for (const auto& f : found[1]) {
			chain[f.body].brink = f.merged;
			chain[f.body].brinkLevel = f.fall.plunge[2];
			chain[f.body].brinkKey = f.key;
		}
		FallChains::Link(chain, MAX_CURRENTS, MAX_CURRENTS, landingBrink, brinkCounter);

		if (used(landings) != before[0] || used(brinks) != before[1] || phantoms.size() != phantomCount || dropped != droppedCount) {
			logger::info("[Fluid Field] Falls currents: {} landings, {} brinks", used(landings), used(brinks));
			if (dropped > 0)
				logger::warn("[Fluid Field]   {} falls bodies dropped: their ends lie past the nearest {} landings or brinks", dropped, MAX_CURRENTS);
			for (int kind = 0; kind < 2; kind++) {
				const auto& ends = kind == 0 ? landings : brinks;
				for (std::size_t i = 0; i < ends.size(); i++) {
					const auto& f = ends[i];
					if (!(f.width > 0.0f))
						continue;
					const int link = kind == 0 ? landingBrink[i] : brinkCounter[i];
					logger::info("[Fluid Field]   {} {} at ({:.0f}, {:.0f}), water {:.0f}, {:.0f} wide, {:.0f} {}, toward ({:.2f}, {:.2f}), {}{}", kind == 0 ? "landing" : "brink", i, f.plunge[0], f.plunge[1], f.plunge[2],
						f.width, f.height, kind == 0 ? "tall" : "over its water", f.direction[0], f.direction[1],
						link >= 0 ? (kind == 0 ? "pours the counter of brink " : "drains into the counter of brink ") : (kind == 0 ? "spring (brink not loaded)" : "outflow (landing not loaded)"), link >= 0 ? std::to_string(link) : "");
				}
			}
			if (globals::state->IsDeveloperMode()) {
				for (const auto& p : phantoms)
					logger::info("[Fluid Field]   dropped landing at ({:.0f}, {:.0f}): water {:.0f} under ground {:.0f}", p.plunge[0], p.plunge[1], p.plunge[2], p.height);
			}
		}
		phantomCount = phantoms.size();
		droppedCount = dropped;
		falls.assign(merged[0].begin(), merged[0].end());

		// Forget bodies that unloaded
		for (auto it = bodies.begin(); it != bodies.end();) {
			auto* form = RE::TESForm::LookupByID(it->first);
			auto* ref = form ? form->AsReference() : nullptr;
			if (!ref || !ref->Get3D())
				it = bodies.erase(it);
			else
				++it;
		}
	}

	std::size_t WaterfallSources::BrinkEntries() const
	{
		std::size_t count = brinks.size();
		while (count > 0 && !(brinks[count - 1].width > 0.0f))
			count--;
		return count;
	}

	std::size_t WaterfallSources::LandingEntries(float a_strength) const
	{
		if (!HasLandingEntries(a_strength))
			return 0;
		if (BrinkEntries() > 0)
			return landings.size();
		std::size_t count = landings.size();
		while (count > 0 && !(landings[count - 1].width > 0.0f))
			count--;
		return count;
	}

	void WaterfallSources::AppendCurrents(std::vector<WaterFallCurrent>& a_currents, float a_strength) const
	{
		// The brinks whatever the strength: they are also where the water's plane ends at a crest (WaterOutputCS). An empty
		// slot is a zero-width brink with no direction, which no pass acts on
		for (int kind = 0; kind < 2; kind++) {
			const auto& ends = kind == 0 ? landings : brinks;
			for (std::size_t i = 0; i < (kind == 0 ? LandingEntries(a_strength) : BrinkEntries()); i++) {
				const auto& f = ends[i];
				if (!(f.width > 0.0f)) {
					a_currents.push_back({ .kind = -1.0f });
					continue;
				}
				const float pushKind = std::clamp(1.6f + 0.0012f * std::clamp(f.height, 100.0f, 1200.0f), 1.6f, 2.8f) * std::clamp(a_strength, 0.5f, 2.5f);
				a_currents.push_back({ .position = { f.plunge[0], f.plunge[1] },
					.direction = { f.direction[0], f.direction[1] },
					.halfWidth = 0.5f * f.width,
					.strength = a_strength * (kind == 0 ? LandingSize(f.width, f.height) : 1.0f),
					.level = f.plunge[2],
					.kind = kind == 0 ? pushKind : -1.0f });
			}
		}
	}

	void WaterfallSources::AppendLinks(std::vector<FallLink>& a_links, float a_strength) const
	{
		const std::size_t landingEntries = LandingEntries(a_strength);
		const int firstBrink = static_cast<int>(landingEntries);
		for (std::size_t l = 0; l < landingEntries; l++) {
			const int b = landingBrink[l];
			float fed = 0.0f;
			for (std::size_t o = 0; o < landingEntries; o++)
				fed += landingBrink[o] == b ? landings[o].width : 0.0f;
			a_links.push_back(b >= 0 ? FallLink{ .feeds = firstBrink + b, .share = landings[l].width / fed } : FallLink{});
		}
		for (std::size_t b = 0; b < BrinkEntries(); b++)
			a_links.push_back({ .feeds = landingEntries > 0 && brinkCounter[b] >= 0 ? firstBrink + brinkCounter[b] : FallChains::OUTFLOW });
	}

	bool WaterfallSources::HasEndOn(float a_x, float a_y, float a_level, float a_radius) const
	{
		for (const auto* ends : { &landings, &brinks })
			for (const auto& end : *ends)
				if (end.width > 0.0f && std::abs(end.plunge[2] - a_level) <= FallChains::MIN_DROP && std::hypot(end.plunge[0] - a_x, end.plunge[1] - a_y) <= a_radius)
					return true;
		return false;
	}

	void WaterfallSources::AppendFallEnds(std::vector<ReachDischarge::FallEnds>& a_ends) const
	{
		for (std::size_t l = 0; l < landings.size(); l++) {
			const auto& landing = landings[l];
			if (!(landing.width > 0.0f))
				continue;
			ReachDischarge::FallEnds ends{ .landing = { landing.plunge[0], landing.plunge[1] }, .landingLevel = landing.plunge[2], .halfWidth = 0.5f * landing.width, .hasLanding = true };
			if (const int b = landingBrink[l]; b >= 0) {
				ends.brink[0] = brinks[b].plunge[0];
				ends.brink[1] = brinks[b].plunge[1];
				ends.brinkLevel = brinks[b].plunge[2];
				ends.hasBrink = true;
			}
			a_ends.push_back(ends);
		}
		for (std::size_t b = 0; b < brinks.size(); b++)
			if (brinks[b].width > 0.0f && brinkCounter[b] < 0)
				a_ends.push_back({ .brink = { brinks[b].plunge[0], brinks[b].plunge[1] }, .brinkLevel = brinks[b].plunge[2], .halfWidth = 0.5f * brinks[b].width, .hasBrink = true });
	}

	void WaterfallSources::AppendDischarges(std::vector<float>& a_discharges, float a_strength, std::span<const float> a_fallQ) const
	{
		// Lacey's width rule (ReachDischarge) for a fall the reconciliation never saw; one it saw and found dry pours 0
		const auto widthRule = [](float a_width) {
			const float w = a_width * 0.01428f / 3.1f;
			return w * w;
		};
		// a_fallQ follows AppendFallEnds: the landings in use, then the lone brinks
		std::vector<std::size_t> endOf(landings.size());
		std::size_t lone = 0;
		for (std::size_t l = 0; l < landings.size(); l++)
			endOf[l] = landings[l].width > 0.0f ? lone++ : a_fallQ.size();
		for (std::size_t l = 0; l < LandingEntries(a_strength); l++)
			a_discharges.push_back(!(landings[l].width > 0.0f) ? 0.0f : ReachDischarge::PourOr(a_fallQ, endOf[l], widthRule(landings[l].width)));
		for (std::size_t b = 0; b < BrinkEntries(); b++) {
			if (!(brinks[b].width > 0.0f)) {
				a_discharges.push_back(0.0f);
				continue;
			}
			float q = 0.0f;
			bool seen = true;
			if (brinkCounter[b] >= 0) {
				for (std::size_t l = 0; l < landings.size(); l++)
					if (landings[l].width > 0.0f && landingBrink[l] == brinkCounter[b]) {
						seen = seen && endOf[l] < a_fallQ.size();
						q += ReachDischarge::PourOr(a_fallQ, endOf[l], 0.0f);
					}
			} else {
				seen = lone < a_fallQ.size();
				q = ReachDischarge::PourOr(a_fallQ, lone++, 0.0f);
			}
			a_discharges.push_back(seen ? q : widthRule(brinks[b].width));
		}
	}

	void WaterfallSources::AppendEmitters(std::vector<WaterEmitter>& a_emitters, const int32_t a_gridMin[2], float a_cellSize, uint32_t a_gridRes,
		float a_strength, uint32_t a_maxEmitters, bool a_foam) const
	{
		if (a_strength <= 0.0f || !(a_cellSize > 0.0f))
			return;

		for (std::size_t i = 0; i < falls.size() && a_emitters.size() < a_maxEmitters; i++) {
			const auto& fall = falls[i];
			const float texel[2] = { fall.plunge[0] / a_cellSize - static_cast<float>(a_gridMin[0]), fall.plunge[1] / a_cellSize - static_cast<float>(a_gridMin[1]) };
			if (texel[0] < 0.0f || texel[1] < 0.0f || texel[0] >= static_cast<float>(a_gridRes) || texel[1] >= static_cast<float>(a_gridRes))
				continue;
			// Foam at the plunge; its water comes in through the fall currents
			a_emitters.push_back({ .position = { texel[0], texel[1] },
				.radius = std::max(0.5f * fall.width / a_cellSize, 1.5f),
				.depthRate = 0.0f,  // D55: the falls drive the water's flow and foam, never dent its surface
				.velocity = { 0.0f, 0.0f },
				.pad1 = { RADIAL_SPEED * a_strength, a_foam ? FOAM_RATE * a_strength : 0.0f } });
		}
	}
}
