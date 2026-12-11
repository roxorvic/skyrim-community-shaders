#include "MeshCut.h"

#include "EngineGrid.h"
#include "Globals.h"
#include "WaterSurfaces.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Deepest node nesting walked when looking for collision. */
		constexpr uint32_t MAX_DEPTH = 32;
		/** @brief Solids within this of each other (world units) are one: a rock resting on another, or on the bed. */
		constexpr float TOUCH = 2.0f;
		/** @brief Most solids of one column ResolveBed looks at; the highest are kept. */
		constexpr std::size_t MAX_SOLIDS = 16;
		constexpr float NEG_INFINITY = -std::numeric_limits<float>::infinity();

		int32_t FloorDiv(int32_t a_value, int32_t a_divisor)
		{
			return a_value >= 0 ? a_value / a_divisor : -((-a_value + a_divisor - 1) / a_divisor);
		}

		/** @brief Kinds of placed objects that can stand in water: architecture, rocks, boats, docks. */
		bool IsCandidateBase(const RE::TESBoundObject* a_base)
		{
			if (!a_base)
				return false;
			switch (a_base->GetFormType()) {
			case RE::FormType::Static:
			case RE::FormType::MovableStatic:
			case RE::FormType::Activator:
			case RE::FormType::Furniture:
			case RE::FormType::Door:
			case RE::FormType::Container:
				return true;
			default:
				return false;
			}
		}

		/** @brief Has collision somewhere in its 3D: mist, clouds and markers have none and never block water. */
		bool HasCollision(RE::NiAVObject* a_object, uint32_t a_depth = 0)
		{
			if (!a_object || a_depth > MAX_DEPTH)
				return false;
			if (a_object->collisionObject)
				return true;
			if (auto* node = a_object->AsNode()) {
				for (const auto& child : node->GetChildren()) {
					if (HasCollision(child.get(), a_depth + 1))
						return true;
				}
			}
			return false;
		}

		/** @brief ResolveBed against the cases it is for; logs an error for each it gets wrong. */
		void CheckResolveBed()
		{
			using Span = MeshCut::Span;
			struct Case
			{
				const char* name;
				std::vector<Span> spans;
				float landscape, water, bed;
				bool rock;
			};
			const float none = std::numeric_limits<float>::quiet_NaN();
			const Case cases[] = {
				{ "landscape alone", {}, -100.0f, 0.0f, -100.0f, false },
				{ "rock through the surface", { { -120.0f, 40.0f } }, -100.0f, 0.0f, 40.0f, true },
				{ "overhang", { { 20.0f, 60.0f } }, -100.0f, 0.0f, -100.0f, false },
				{ "mesh buried in the landscape", { { -900.0f, -500.0f } }, -100.0f, 0.0f, -100.0f, false },
				{ "submerged rock", { { -110.0f, -30.0f } }, -100.0f, 0.0f, -30.0f, true },
				{ "rock on a rock", { { 9.0f, 80.0f }, { -120.0f, 10.0f } }, -100.0f, 0.0f, 80.0f, true },
				{ "open mesh, no landscape", { { NEG_INFINITY, 50.0f } }, none, 0.0f, 50.0f, true },
				{ "no water, rock on the ground", { { 5.0f, 30.0f } }, 10.0f, NEG_INFINITY, 30.0f, true },
				{ "no water, mesh overhead", { { 50.0f, 60.0f } }, 10.0f, NEG_INFINITY, 10.0f, false },
				{ "nothing solid", { { 20.0f, 60.0f } }, none, 0.0f, none, false },
			};
			for (const auto& c : cases) {
				bool rock = false;
				const float bed = MeshCut::ResolveBed(c.spans, c.landscape, c.water, rock);
				if (!(std::isnan(c.bed) ? std::isnan(bed) : bed == c.bed) || rock != c.rock)
					logger::error("[Fluid Field] ResolveBed is wrong for '{}': bed {} (rock {}), expected {} (rock {})", c.name, bed, rock, c.bed, c.rock);
			}
		}
	}

	uint64_t MeshCut::MakeKey(int32_t a_x, int32_t a_y)
	{
		return (static_cast<uint64_t>(static_cast<uint32_t>(a_x)) << 32) | static_cast<uint32_t>(a_y);
	}

	std::pair<int32_t, int32_t> MeshCut::SplitKey(uint64_t a_key)
	{
		return { static_cast<int32_t>(a_key >> 32), static_cast<int32_t>(static_cast<uint32_t>(a_key)) };
	}

	float MeshCut::ResolveBed(std::span<const Span> a_spans, float a_landscape, float a_water, bool& a_rock)
	{
		struct Solid
		{
			float bottom, top;
			bool rock;
		};
		// The solids of the column, highest top first; the landscape is one more, solid all the way down
		std::array<Solid, MAX_SOLIDS> solids;
		std::size_t count = 0;
		const auto insert = [&](Solid a_solid) {
			std::size_t at = count;
			while (at > 0 && solids[at - 1].top < a_solid.top)
				at--;
			if (at >= MAX_SOLIDS)
				return;
			count = std::min(count + 1, MAX_SOLIDS);
			for (std::size_t i = count - 1; i > at; i--)
				solids[i] = solids[i - 1];
			solids[at] = a_solid;
		};
		for (const auto& span : a_spans)
			insert({ span.bottom, span.top, true });
		if (std::isfinite(a_landscape))
			insert({ NEG_INFINITY, a_landscape, false });

		// From the top: solids that touch are one; the first one that reaches below the water is the bed
		for (std::size_t i = 0; i < count;) {
			const Solid& highest = solids[i];
			float bottom = highest.bottom;
			for (i++; i < count && solids[i].top >= bottom - TOUCH; i++)
				bottom = std::min(bottom, solids[i].bottom);
			if (bottom < a_water || bottom == NEG_INFINITY) {
				a_rock = highest.rock;
				return highest.top;
			}
		}
		a_rock = false;
		return std::numeric_limits<float>::quiet_NaN();
	}

	void MeshCut::Clear()
	{
		cut.clear();
		queue.clear();
		queued.clear();
		spans.clear();
		dirtyBlocks.clear();
		updatesUntilScan = 0;
		cleared = true;
	}

	std::span<const MeshCut::Span> MeshCut::GetSpans(int32_t a_fineX, int32_t a_fineY) const
	{
		const auto it = spans.find(MakeKey(a_fineX, a_fineY));
		return it != spans.end() ? std::span<const Span>(it->second) : std::span<const Span>();
	}

	std::vector<std::pair<int32_t, int32_t>> MeshCut::TakeDirtyBlocks()
	{
		std::vector<std::pair<int32_t, int32_t>> blocks;
		blocks.reserve(dirtyBlocks.size());
		for (const uint64_t key : dirtyBlocks) {
			const auto [bx, by] = SplitKey(key);
			blocks.emplace_back(bx * BLOCK, by * BLOCK);
		}
		dirtyBlocks.clear();
		cleared = false;
		return blocks;
	}

	void MeshCut::MarkBlockDirty(uint64_t a_pointKey)
	{
		const auto [fx, fy] = SplitKey(a_pointKey);
		dirtyBlocks.insert(MakeKey(FloorDiv(fx, BLOCK), FloorDiv(fy, BLOCK)));
	}

	void MeshCut::Remove(uint32_t a_formID, const std::vector<uint64_t>& a_points)
	{
		for (const uint64_t key : a_points) {
			const auto it = spans.find(key);
			if (it == spans.end())
				continue;
			std::erase_if(it->second, [&](const Span& a_span) { return a_span.formID == a_formID; });
			if (it->second.empty())
				spans.erase(it);
			MarkBlockDirty(key);
		}
	}

	/** @brief D176: waterfall and rapids effects are never solid, or they leave dry cells along each fall's foot. */
	bool MeshCut::IsFallingWater(const RE::TESBoundObject* a_base, bool a_rapids)
	{
		const auto* model = a_base ? a_base->As<RE::TESModel>() : nullptr;
		const char* path = model ? model->GetModel() : nullptr;
		if (!path)
			return false;
		std::string lower(path);
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
		return lower.find("effects\\") != std::string::npos && (lower.find("waterfall") != std::string::npos || lower.find("waterwall") != std::string::npos || (a_rapids && lower.find("rapids") != std::string::npos));
	}

	bool MeshCut::FindWaterAt(const RE::NiBound& a_bound, const WaterSurfaces& a_water, float& a_surface)
	{
		// Water at the centre, or under one of four points around it for long walls and banks
		bool found = a_water.SampleHeight(a_bound.center.x, a_bound.center.y, a_surface) != WaterSurfaces::Source::None;
		const float reach = a_bound.radius * 0.7f;
		for (int i = 0; i < 4 && !found; i++) {
			const float dx = (i == 0) ? reach : (i == 1) ? -reach :
			                                               0.0f;
			const float dy = (i == 2) ? reach : (i == 3) ? -reach :
			                                               0.0f;
			found = a_water.SampleHeight(a_bound.center.x + dx, a_bound.center.y + dy, a_surface) != WaterSurfaces::Source::None;
		}
		return found && !(a_surface < a_bound.center.z - a_bound.radius || a_surface > a_bound.center.z + a_bound.radius + SUBMERGED_REACH);
	}

	void MeshCut::Scan(const WaterSurfaces& a_water)
	{
		auto* tes = RE::TES::GetSingleton();
		if (!tes)
			return;

		std::unordered_set<uint32_t> present;
		const auto visitCell = [&](RE::TESObjectCELL* a_cell, bool a_requireAttached) {
			if (!a_cell || (a_requireAttached && !a_cell->IsAttached()))
				return;
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || !IsCandidateBase(a_ref->GetBaseObject()) || IsFallingWater(a_ref->GetBaseObject()))
					return RE::BSContainer::ForEachResult::kContinue;
				auto* root = a_ref->Get3D();
				if (!root)
					return RE::BSContainer::ForEachResult::kContinue;
				const auto& bound = root->worldBound;
				if (!(bound.radius > 0.0f))
					return RE::BSContainer::ForEachResult::kContinue;

				float surface = 0.0f;
				if (!FindWaterAt(bound, a_water, surface))
					return RE::BSContainer::ForEachResult::kContinue;
				if (!HasCollision(root))
					return RE::BSContainer::ForEachResult::kContinue;

				const uint32_t formID = a_ref->GetFormID();
				present.insert(formID);
				if (!cut.contains(formID) && queued.insert(formID).second)
					queue.push_back({ .handle = a_ref->GetHandle(), .formID = formID, .water = surface });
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
			// Persistent references (e.g. Riverwood's stone bridge) live in the persistent cell; only loaded 3D passes
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (auto* worldspace = player ? player->GetWorldspace() : nullptr)
				visitCell(worldspace->persistentCell, false);
		}

		// References that unloaded (or left the water) give their spans back
		for (auto it = cut.begin(); it != cut.end();) {
			if (!present.contains(it->first)) {
				Remove(it->first, it->second);
				it = cut.erase(it);
			} else {
				++it;
			}
		}
	}

	void MeshCut::Cut(RE::TESObjectREFR& a_ref, float a_water)
	{
		struct Crossing
		{
			uint64_t key;
			float z;
			bool up;
		};
		auto* root = a_ref.Get3D();
		std::vector<Crossing> crossings;
		std::vector<RE::NiPoint3> world;
		uint32_t skipped = 0;
		const float spacing = fineSpacing;
		// Lattice points sit at (i + 0.5) * spacing: the water's cell centres
		const auto rasterise = [&](const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c) {
			const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
			if (std::abs(area) < 1e-3f)
				return;  // Edge-on from above: a vertical face crosses no column
			const auto x0 = static_cast<int32_t>(std::ceil(std::min({ a.x, b.x, c.x }) / spacing - 0.5f));
			const auto x1 = static_cast<int32_t>(std::floor(std::max({ a.x, b.x, c.x }) / spacing - 0.5f));
			const auto y0 = static_cast<int32_t>(std::ceil(std::min({ a.y, b.y, c.y }) / spacing - 0.5f));
			const auto y1 = static_cast<int32_t>(std::floor(std::max({ a.y, b.y, c.y }) / spacing - 0.5f));
			for (int32_t py = y0; py <= y1; py++) {
				for (int32_t px = x0; px <= x1; px++) {
					const float x = (static_cast<float>(px) + 0.5f) * spacing, y = (static_cast<float>(py) + 0.5f) * spacing;
					const float wb = ((x - a.x) * (c.y - a.y) - (c.x - a.x) * (y - a.y)) / area;
					const float wc = ((b.x - a.x) * (y - a.y) - (x - a.x) * (b.y - a.y)) / area;
					const float wa = 1.0f - wb - wc;
					if (wa < 0.0f || wb < 0.0f || wc < 0.0f)
						continue;
					crossings.push_back({ MakeKey(px, py), wa * a.z + wb * b.z + wc * c.z, area > 0.0f });
				}
			}
		};

		// The mesh's outline at the water's level: where each lattice row crosses it, west to east. A column stands inside
		// the mesh there when an odd number of crossings lie west of it
		std::unordered_map<int32_t, std::vector<float>> outline;
		const auto slice = [&](const RE::NiPoint3& a, const RE::NiPoint3& b, const RE::NiPoint3& c) {
			const RE::NiPoint3* corners[3] = { &a, &b, &c };
			float x[2]{}, y[2]{};
			int ends = 0;
			for (int e = 0; e < 3 && ends < 2; e++) {
				const auto& from = *corners[e];
				const auto& to = *corners[(e + 1) % 3];
				if ((from.z > a_water) == (to.z > a_water))
					continue;
				const float t = (a_water - from.z) / (to.z - from.z);
				x[ends] = from.x + t * (to.x - from.x);
				y[ends] = from.y + t * (to.y - from.y);
				ends++;
			}
			if (ends < 2 || y[0] == y[1])
				return;
			// Rows from the segment's south end up to, not including, its north end: one through a shared corner counts once
			const auto row0 = static_cast<int32_t>(std::ceil(std::min(y[0], y[1]) / spacing - 0.5f));
			const auto row1 = static_cast<int32_t>(std::ceil(std::max(y[0], y[1]) / spacing - 0.5f)) - 1;
			for (int32_t row = row0; row <= row1; row++) {
				const float at = (static_cast<float>(row) + 0.5f) * spacing;
				outline[row].push_back(x[0] + (at - y[0]) / (y[1] - y[0]) * (x[1] - x[0]));
			}
		};
		const auto insideAtWater = [&](uint64_t a_key) {
			const auto [px, py] = SplitKey(a_key);
			const auto row = outline.find(py);
			if (row == outline.end())
				return false;
			const float at = (static_cast<float>(px) + 0.5f) * spacing;
			return (std::lower_bound(row->second.begin(), row->second.end(), at) - row->second.begin()) % 2 == 1;
		};

		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			auto* triShape = a_geometry->AsTriShape();
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* renderer = runtime.rendererData;
			// Only lit surfaces are solid: water, effect and sky meshes use other shaders
			const auto* shader = runtime.shaderProperty.get();
			if (!shader || shader->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get()) {
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			if (!triShape || a_geometry->GetType().get() != RE::BSGeometry::Type::kTriShape || !renderer || !renderer->rawVertexData || !renderer->rawIndexData ||
				renderer->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_SKINNED)) {
				skipped++;
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			const auto& counts = triShape->GetTrishapeRuntimeData();
			const uint32_t stride = renderer->vertexDesc.GetSize();
			const uint32_t positionOffset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			if (stride < positionOffset + 12 || counts.vertexCount == 0 || counts.triangleCount == 0) {
				skipped++;
				return RE::BSVisit::BSVisitControl::kContinue;
			}

			// Vertex positions are 4 floats in SE/AE whether or not VF_FULLPREC is set (checked live)
			const auto& transform = a_geometry->world;
			world.resize(counts.vertexCount);
			for (uint32_t i = 0; i < counts.vertexCount; i++) {
				float local[3];
				std::memcpy(local, renderer->rawVertexData + static_cast<std::size_t>(i) * stride + positionOffset, sizeof(local));
				world[i] = transform * RE::NiPoint3(local[0], local[1], local[2]);
			}
			// Every triangle, above the water too: a solid's faces only pair up when none is left out
			const uint16_t* indices = renderer->rawIndexData;
			for (uint32_t t = 0; t < counts.triangleCount; t++) {
				const uint16_t i0 = indices[t * 3];
				const uint16_t i1 = indices[t * 3 + 1];
				const uint16_t i2 = indices[t * 3 + 2];
				if (i0 >= counts.vertexCount || i1 >= counts.vertexCount || i2 >= counts.vertexCount)
					continue;
				rasterise(world[i0], world[i1], world[i2]);
				slice(world[i0], world[i1], world[i2]);
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		const uint32_t formID = a_ref.GetFormID();
		// A shape with no readable triangles leaves a hole in the bed: said once per reference, so it can be found
		if (skipped > 0)
			logger::info("[Fluid Field] Mesh cut: {:08X} has {} shape(s) it cannot read (not a plain tri-shape, or no CPU copy)", formID, skipped);

		for (auto& [row, crossed] : outline)
			std::sort(crossed.begin(), crossed.end());

		// Each column's faces, top to bottom (of two at one height, the up-facing one first: a sheet seen from both sides)
		std::sort(crossings.begin(), crossings.end(), [](const Crossing& l, const Crossing& r) {
			return l.key != r.key ? l.key < r.key : l.z != r.z ? l.z > r.z :
			                                                     l.up && !r.up;
		});
		// Which winding faces up: a column's highest face is the top of something (counted: a mirrored reference's is the other)
		int32_t topsUp = 0;
		for (std::size_t i = 0; i < crossings.size(); i++) {
			if (i == 0 || crossings[i].key != crossings[i - 1].key)
				topsUp += crossings[i].up ? 1 : -1;
		}
		const bool flip = topsUp < 0;

		// Down a column, an up-facing face enters a solid and a down-facing one leaves it. One left open has no underside:
		// standing in the water (inside the mesh's outline at the water's level) it is solid all the way down, a rock or a
		// pier set into the bed; otherwise it is a shell over the water (a bridge's deck, an arch's stones, whose loose
		// faces made a comb of walls under every arch) and ends at the column's lowest face
		std::vector<uint64_t> points;
		for (std::size_t i = 0; i < crossings.size();) {
			const uint64_t key = crossings[i].key;
			std::vector<Span>* column = nullptr;
			const auto add = [&](float a_bottom, float a_top) {
				if (!column) {
					column = &spans[key];
					points.push_back(key);
					MarkBlockDirty(key);
				}
				column->push_back({ a_bottom, a_top, formID });
			};
			int32_t inside = 0;
			float top = 0.0f, lastZ = 0.0f;
			bool lastUp = false, any = false;
			for (; i < crossings.size() && crossings[i].key == key; i++) {
				const bool up = crossings[i].up != flip;
				const float z = crossings[i].z;
				// A point on an edge two triangles share is crossed once
				if (any && up == lastUp && lastZ - z < 0.01f)
					continue;
				any = true;
				lastUp = up;
				lastZ = z;
				if (up) {
					if (inside++ == 0)
						top = z;
				} else if (inside > 0 && --inside == 0) {
					add(z, top);
				}
			}
			if (inside > 0)
				add(insideAtWater(key) ? NEG_INFINITY : lastZ, top);
		}
		cut[formID] = std::move(points);
	}

	void MeshCut::Update(const WaterSurfaces& a_water, float a_fineSpacing)
	{
		const auto start = std::chrono::steady_clock::now();
		if (!checked) {
			checked = true;
			CheckResolveBed();
		}
		if (a_fineSpacing != fineSpacing) {
			Clear();
			fineSpacing = a_fineSpacing;
		}
		if (!(fineSpacing > 0.0f))
			return;

		if (updatesUntilScan == 0) {
			Scan(a_water);
			updatesUntilScan = SCAN_INTERVAL;
		} else {
			updatesUntilScan--;
		}

		const auto deadline = start + std::chrono::duration<double, std::milli>(TIME_BUDGET_MS);
		while (!queue.empty() && std::chrono::steady_clock::now() < deadline) {
			const Pending pending = queue.front();
			queue.pop_front();
			queued.erase(pending.formID);
			const auto ref = pending.handle.get();
			if (!ref || ref->GetFormID() != pending.formID || !ref->Get3D() || cut.contains(pending.formID))
				continue;
			Cut(*ref, pending.water);
		}
	}
}
