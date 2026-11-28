#include "GroundTiles.h"

#include "Utils/FileSystem.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Model folders left out: they neither carry the fog nor stop it. */
		constexpr std::array<std::string_view, 7> IGNORED = { "plants\\", "\\plants\\", "clutter\\", "effects\\", "marker", "critters\\", "fxwaterfall" };
		/** @brief Model folders whose every triangle is rock: things standing on the ground, not ground. Mountains too: their
		 * slabs' flat tops are rock, not ground the fog lies on (MountainTrimSlab, 000A18FE, Riverwood). Registry: fog-v2.md. */
		constexpr std::array<std::string_view, 6> WALLS = { "\\rocks\\", "\\trees\\", "\\logs\\", "\\stumps\\", "treelog", "\\mountains\\" };
		/** @brief Things whose floors face up near the ground but hold no fog (it formed inside a boat, Riverwood): solid like rock.
		 * Tents stay ground (fog in an open tent is fine). Registry: fog-v3.md. */
		constexpr std::array<std::string_view, 7> HOLLOWS = { "boat", "ship", "cart", "wagon", "furniture\\", "coffin", "trough" };
		/** @brief Model names of fires: the fog clears round them. */
		constexpr std::array<std::string_view, 9> FIRES = { "campfire", "firepit", "fireplace", "brazier", "forge", "smelter", "hearth", "fxfire", "fire0" };
		/** @brief A fire clears this far past its model's edge (the falloff fades on beyond), at least LEAST_HEAT, at most MOST_HEAT. */
		constexpr float HEAT_MARGIN = 24.0f;
		constexpr float LEAST_HEAT = 40.0f;
		constexpr float MOST_HEAT = 400.0f;

		/** @brief A triangle facing up at least this much is ground; less, a wall. Landscape meshes' faces up to TERRAIN_GROUND_FACING
		 * are ground too, flagged steep (taken for walls, the landscape under them showed through). */
		constexpr float GROUND_FACING = 0.5f;
		constexpr float TERRAIN_GROUND_FACING = 0.1f;
		/** @brief A tree's triangles count as rock only this close to the ground: its trunk, not its canopy's footprint. */
		constexpr float TRUNK_REACH = 200.0f;
		/** @brief A tree's triangle facing up or down more than this is a branch, not its trunk. */
		constexpr float TRUNK_FACING = 0.5f;
		/** @brief A triangle facing down this much is an underside (an overhang's); facing down from LEAN_FACING, a lean one
		 * (GroundBuild takes it only under a thin top). */
		constexpr float UNDERSIDE_FACING = -0.3f;
		constexpr float LEAN_FACING = -0.1f;

		/** @brief Indoors, seconds after entering before a tile may settle (outdoors the landscape's loading gives the
		 * statics' 3D that time: indoors, tiles settled empty before the room had loaded, and were cached so). */
		constexpr double INTERIOR_SETTLE_SECONDS = 5.0;

		/** @brief Read budgets on the main thread, ms: in play, and just after a load (the screen is still fading in). */
		constexpr double READ_BUDGET_MS = 0.08;
		constexpr double LOAD_READ_BUDGET_MS = 1.0;
		constexpr double LOAD_BOOST_SECONDS = 3.0;
		/** @brief Tiles built (inputs copied) and uploaded per frame. */
		constexpr int BUILDS_PER_FRAME = 2;
		constexpr int UPLOADS_PER_FRAME = 4;
		constexpr int LOAD_UPLOADS_PER_FRAME = 16;  // 5g: in LOAD_BOOST_SECONDS
		/** @brief 5g: builds waiting for a worker at most (about twice the workers): inputs copied just before they are needed. */
		constexpr std::size_t MAX_WAITING_BUILDS = 8;
		/** @brief 5g: build workers at most (half the cores), below the game's threads. */
		constexpr unsigned WORKERS = 4;
		/** @brief 5g: the disk cache is kept under this (about 13,000 tiles at ~19 KiB). */
		constexpr std::uintmax_t CACHE_CAP_BYTES = 256ull << 20;
		/** @brief 5i: provisional builds kept for their settled jobs (256 KiB each). */
		constexpr std::size_t PROVISIONAL_KEPT = 64;
		/** @brief A provisional tile is rebuilt at most this often, and looked at (settled yet?) this often. */
		constexpr double REBUILD_SECONDS = 1.0;
		constexpr double CHECK_SECONDS = 0.5;
		/** @brief Reach of the reference scans: past the window's corners. */
		constexpr float SCAN_RADIUS = (GroundTiles::SLOTS / 2 + 1) * GroundTiles::TILE_UNITS * 1.5f;
		/** @brief A reference waiting this long for its 3D is dropped (disabled, never loads). */
		constexpr double PENDING_SECONDS = 10.0;
		/** @brief TEMP 5k5: a gap between updates longer than this is the game stalled, not our load (seconds). */
		constexpr double RUN_GAP = 0.25;
		/** @brief 5j: a land map texel's flags plus these times its receptivity and its snow's share in 255ths (LandMap.hlsli
		 * LAND_RECEPTIVE, LAND_SNOW); under 2^24, exact in its float. */
		constexpr float LAND_RECEPTIVE = 16.0f, LAND_SNOW = 4096.0f;
		/** @brief 5j: a land map flag: its water flows (LandMap.hlsli LAND_FLOWING). */
		constexpr uint32_t LAND_FLOWING = 2;
	}

	const GroundMeshes::BaseKind& GroundMeshes::KindOf(const RE::TESBoundObject& a_base)
	{
		const auto [it, added] = baseKinds.try_emplace(&a_base);
		if (!added)
			return it->second;
		const auto* model = a_base.As<RE::TESModel>();
		std::string path = model && model->GetModel() ? model->GetModel() : "";
		std::transform(path.begin(), path.end(), path.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
		const auto has = [&](std::string_view a_part) { return path.find(a_part) != std::string::npos; };
		it->second.fire = std::ranges::any_of(FIRES, has);
		ModelClass& modelClass = it->second.modelClass;
		if (!(a_base.Is(RE::FormType::Static) || a_base.Is(RE::FormType::MovableStatic) || a_base.Is(RE::FormType::Tree) || a_base.Is(RE::FormType::Activator)))
			modelClass = ModelClass::Ignored;
		// 5d3: placed water's models (activators) and fake creeks (effects)
		else if (path.starts_with("water\\") || has("fxcreekflat"))
			modelClass = ModelClass::Water;
		else if (path.empty() || a_base.Is(RE::FormType::Activator) || std::ranges::any_of(IGNORED, has))
			modelClass = ModelClass::Ignored;
		else if (a_base.Is(RE::FormType::Tree) || has("\\trees\\"))
			modelClass = ModelClass::Tree;
		else if (std::ranges::any_of(WALLS, has) || std::ranges::any_of(HOLLOWS, has))
			modelClass = ModelClass::Walls;
		else
			modelClass = path.starts_with("landscape\\") ? ModelClass::Terrain : ModelClass::ByFacing;
		return it->second;
	}

	GroundMeshes::ModelClass GroundMeshes::Classify(const RE::TESObjectREFR& a_ref)
	{
		const auto* base = a_ref.GetBaseObject();
		return base ? KindOf(*base).modelClass : ModelClass::Ignored;
	}

	namespace
	{
		/** @brief How far round a fire (any form with a fire's model, GroundMeshes::KindOf) the fog clears. */
		float HeatReach(RE::TESObjectREFR& a_ref)
		{
			// The model's own box (its 3D's bounds hold the flames and smoke too), a little past its edge
			const auto size = a_ref.GetBoundMax() - a_ref.GetBoundMin();
			return std::clamp(0.5f * std::max(size.x, size.y) * a_ref.GetScale() + HEAT_MARGIN, LEAST_HEAT, MOST_HEAT);
		}

		/** @brief The worldspace whose land the current one uses. */
		RE::TESWorldSpace* GetLandWorldspace()
		{
			auto* tes = RE::TES::GetSingleton();
			auto* worldspace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
			while (worldspace && worldspace->parentWorld && worldspace->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData))
				worldspace = worldspace->parentWorld;
			return worldspace;
		}

		/** @brief FNV-1a of the load order and the cache version: a new mod list starts a new cache. */
		uint64_t LoadOrderHash()
		{
			uint64_t hash = 14695981039346656037ull;
			const auto add = [&](const void* a_data, std::size_t a_size) {
				for (std::size_t i = 0; i < a_size; i++)
					hash = (hash ^ static_cast<const uint8_t*>(a_data)[i]) * 1099511628211ull;
			};
			add(&GroundBuild::CACHE_VERSION, sizeof(GroundBuild::CACHE_VERSION));
			if (auto* data = RE::TESDataHandler::GetSingleton()) {
				if (const auto mods = data->GetLoadedMods())
					for (uint32_t i = 0; i < data->GetLoadedModCount(); i++)
						if (mods[i] && mods[i]->fileName)
							add(mods[i]->fileName, std::strlen(mods[i]->fileName) + 1);
				if (const auto mods = data->GetLoadedLightMods())
					for (uint32_t i = 0; i < data->GetLoadedLightModCount(); i++)
						if (mods[i] && mods[i]->fileName)
							add(mods[i]->fileName, std::strlen(mods[i]->fileName) + 1);
			}
			return hash;
		}
	}

	void GroundMeshes::Clear()
	{
		buckets.clear();
		baseKinds.clear();
		seen.clear();
		queue.clear();
		referencesRead = 0;
		dropped += changes.size();
		changes.clear();
		framesToScan = 0;
		waiting.clear();
		scanCount = 0;
		scanRadius = 0.0f;
		inRead.clear();
		std::scoped_lock lock(readMutex);
		captures.clear();
		bucketed.clear();
		readGeneration++;
	}

	void GroundMeshes::Stop()
	{
		reader.request_stop();
		if (reader.joinable())
			reader.join();
	}

	void GroundMeshes::ChangesSince(uint64_t a_version, std::vector<Rect>& o_rects) const
	{
		const uint64_t from = a_version > dropped ? a_version - dropped : 0;
		for (uint64_t i = from; i < changes.size(); i++)
			o_rects.push_back(changes[i]);
	}

	void GroundMeshes::Copy(const float a_min[2], const float a_max[2], std::vector<Chunk>& o_chunks) const
	{
		const auto x0 = static_cast<int32_t>(std::floor(a_min[0] / BUCKET)), x1 = static_cast<int32_t>(std::floor(a_max[0] / BUCKET));
		const auto y0 = static_cast<int32_t>(std::floor(a_min[1] / BUCKET)), y1 = static_cast<int32_t>(std::floor(a_max[1] / BUCKET));
		for (int32_t y = y0; y <= y1; y++)
			for (int32_t x = x0; x <= x1; x++)
				if (const auto it = buckets.find(Key(x, y)); it != buckets.end())
					o_chunks.insert(o_chunks.end(), it->second.begin(), it->second.end());
	}

	bool GroundMeshes::Settled(const Rect& a_rect, uint32_t a_afterScan) const
	{
		if (scanCount <= a_afterScan)
			return false;
		// Inside the last scan's reach, and nothing found near it still waiting to be read (or bucketed)
		for (const float x : { a_rect.min[0], a_rect.max[0] })
			for (const float y : { a_rect.min[1], a_rect.max[1] })
				if (std::hypot(x - scanCentre[0], y - scanCentre[1]) > scanRadius)
					return false;
		const auto nearby = [&](const auto& a_pending) {
			return a_pending.x > a_rect.min[0] - PENDING_REACH && a_pending.x < a_rect.max[0] + PENDING_REACH && a_pending.y > a_rect.min[1] - PENDING_REACH && a_pending.y < a_rect.max[1] + PENDING_REACH;
		};
		return std::ranges::none_of(queue, nearby) && std::ranges::none_of(inRead, nearby);
	}

	void GroundMeshes::Forget(const Rect& a_rect)
	{
		std::erase_if(seen, [&](const auto& a_seen) {
			const auto [x, y] = a_seen.second;
			return x > a_rect.min[0] - PENDING_REACH && x < a_rect.max[0] + PENDING_REACH && y > a_rect.min[1] - PENDING_REACH && y < a_rect.max[1] + PENDING_REACH;
		});
	}

	void GroundMeshes::Update(const LandscapeCache& a_landscape, float a_centreX, float a_centreY, float a_radius, double a_budgetMs, const std::function<bool(const Rect&)>& a_skip)
	{
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!tes || !player)
			return;
		if (!reader.joinable()) {
			reader = std::jthread([this](std::stop_token a_stop) { ReadLoop(a_stop); });
			SetThreadPriority(reader.native_handle(), THREAD_PRIORITY_BELOW_NORMAL);
		}
		// 5i: what the read thread bucketed, in capture order
		{
			std::scoped_lock lock(readMutex);
			for (auto& done : bucketed) {
				for (auto& [key, chunk] : done.chunks)
					buckets[key].push_back(std::move(chunk));
				if (done.bounds.min[0] <= done.bounds.max[0])
					changes.push_back(done.bounds);
				std::erase_if(inRead, [&](const InRead& a_read) { return a_read.serial == done.serial; });
			}
			bucketed.clear();
		}
		// Look for new references every so often (and at once after a Clear)
		if (framesToScan == 0 || framesToScan-- == 0) {
			framesToScan = SCAN_INTERVAL;
			const auto scanStart = std::chrono::steady_clock::now();  // TEMP 5k6
			heat.clear();
			tes->ForEachReferenceInRange(player, a_radius, [&](RE::TESObjectREFR* a_ref) {
				const auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
				if (!base)
					return RE::BSContainer::ForEachResult::kContinue;
				const BaseKind& kind = KindOf(*base);
				if (kind.fire && !a_ref->IsDisabled()) {
					// Round its model's middle, not its origin (a forge's is at one end, its glowing pit at the other)
					const auto* model = a_ref->Get3D();
					const RE::NiPoint3 centre = model ? model->worldBound.center : a_ref->GetPosition();
					heat.push_back({ centre.x, centre.y, a_ref->GetPositionZ(), HeatReach(*a_ref) });
				}
				if (kind.modelClass != ModelClass::Ignored && seen.try_emplace(a_ref->GetFormID(), a_ref->GetPositionX(), a_ref->GetPositionY()).second)
					queue.push_back({ a_ref->GetHandle(), a_ref->GetPositionX(), a_ref->GetPositionY() });
				return RE::BSContainer::ForEachResult::kContinue;
			});
			if (heat.size() != loggedHeat) {
				loggedHeat = heat.size();
				logger::info("[Fluid Field] Ground fog: {} fires round the player{}", heat.size(),
					heat.empty() ? std::string() : std::format(", the first at ({:.0f}, {:.0f}, {:.0f}) clearing {:.0f}", heat[0].x, heat[0].y, heat[0].z, heat[0].radius));
			}
			scanCount++;
			scanMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scanStart).count();
			scanCentre[0] = a_centreX;
			scanCentre[1] = a_centreY;
			scanRadius = a_radius;
			// Buckets far behind the player are dropped, and the references read there, so they are read again on the way back
			const float keep = a_radius + 2.0f * BUCKET;
			std::erase_if(buckets, [&](const auto& a_bucket) {
				const float x = (static_cast<float>(static_cast<int32_t>(a_bucket.first >> 32)) + 0.5f) * BUCKET;
				const float y = (static_cast<float>(static_cast<int32_t>(a_bucket.first & 0xFFFFFFFF)) + 0.5f) * BUCKET;
				return std::abs(x - a_centreX) > keep || std::abs(y - a_centreY) > keep;
			});
			std::erase_if(seen, [&](const auto& a_seen) { return std::abs(a_seen.second.first - a_centreX) > a_radius + BUCKET || std::abs(a_seen.second.second - a_centreY) > a_radius + BUCKET; });
			// 5g: nearest first, as the builds
			std::ranges::sort(queue, {}, [&](const Pending& a_pending) { return (a_pending.x - a_centreX) * (a_pending.x - a_centreX) + (a_pending.y - a_centreY) * (a_pending.y - a_centreY); });
		}
		const auto start = std::chrono::steady_clock::now();
		const auto deadline = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(a_budgetMs));
		for (std::size_t tries = queue.size(); tries > 0 && std::chrono::steady_clock::now() < deadline; tries--) {
			const Pending pending = queue.front();
			queue.pop_front();
			const auto ref = pending.handle.get();
			if (!ref || ref->IsDisabled() || ref->IsDeleted())
				continue;
			if (!ref->Is3DLoaded()) {
				// Its 3D may still be streaming in: wait for it a while
				const auto [it, added] = waiting.try_emplace(ref->GetFormID(), start);
				if (start - it->second < std::chrono::duration<double>(PENDING_SECONDS))
					queue.push_back(pending);
				else
					waiting.erase(it);
				continue;
			}
			waiting.erase(ref->GetFormID());
			const auto* root = ref->Get3D();
			if (!root)
				continue;
			const auto& bound = root->worldBound;
			const Rect rect{ { bound.center.x - bound.radius, bound.center.y - bound.radius }, { bound.center.x + bound.radius, bound.center.y + bound.radius } };
			if (!a_skip(rect)) {
				Capture(*ref.get(), a_landscape);
				referencesRead++;
			}
		}
		// The log of changed rectangles keeps its last few thousand (a consumer further behind rebuilds what it has)
		if (changes.size() > 8192) {
			changes.erase(changes.begin(), changes.begin() + 4096);
			dropped += 4096;
		}
	}

	void GroundMeshes::Capture(RE::TESObjectREFR& a_ref, const LandscapeCache& a_landscape)
	{
		const ModelClass modelClass = Classify(a_ref);
		auto* root = a_ref.Get3D();
		if (modelClass == ModelClass::Ignored || !root)
			return;
		Captured captured{ .serial = nextSerial++, .modelClass = modelClass, .x = a_ref.GetPositionX(), .y = a_ref.GetPositionY() };
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			auto* triShape = a_geometry->AsTriShape();
			auto* renderer = a_geometry->GetGeometryRuntimeData().rendererData;
			if (!triShape || !renderer || !renderer->rawVertexData || !renderer->rawIndexData)
				return RE::BSVisit::BSVisitControl::kContinue;
			// Only what is drawn lit and solid: hidden shapes and effect planes are not ground (a dirt cliff's hidden lid hung over the
			// slope below it, DirtCliffsCornerIn01, 0001924B, Riverwood); 5d3: water's are, whatever their shader
			if (modelClass != ModelClass::Water && !netimmerse_cast<RE::BSLightingShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get()))
				return RE::BSVisit::BSVisitControl::kContinue;
			// A rock's or log's cut-out and see-through cards (twigs, branches, leaves) are not solid; roads blend their edges, so
			// ground keeps them
			if (const auto* alpha = (modelClass == ModelClass::Walls || modelClass == ModelClass::Tree) ? static_cast<const RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get()) : nullptr;
				alpha && (alpha->GetAlphaTesting() || alpha->GetAlphaBlending()))
				return RE::BSVisit::BSVisitControl::kContinue;
			// Hidden within its own model only: above it, indoors, the game hides whole rooms out of view (portals), which
			// skipped every room the player wasn't looking into
			for (const RE::NiAVObject* node = a_geometry; node; node = node == root ? nullptr : node->parent)
				if (node->GetAppCulled())
					return RE::BSVisit::BSVisitControl::kContinue;
			const auto& counts = triShape->GetTrishapeRuntimeData();
			const uint32_t stride = renderer->vertexDesc.GetSize();
			const uint32_t positionOffset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			if (stride < positionOffset + 12)
				return RE::BSVisit::BSVisitControl::kContinue;
			Shape& shape = captured.shapes.emplace_back(Shape{ .world = a_geometry->world, .vertices = counts.vertexCount });
			shape.positions.resize(static_cast<std::size_t>(counts.vertexCount) * 3);
			for (uint32_t v = 0; v < counts.vertexCount; v++)
				std::memcpy(&shape.positions[static_cast<std::size_t>(v) * 3], renderer->rawVertexData + static_cast<std::size_t>(v) * stride + positionOffset, 12);
			shape.indices.assign(renderer->rawIndexData, renderer->rawIndexData + static_cast<std::size_t>(counts.triangleCount) * 3);
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (captured.shapes.empty())
			return;
		// The triangles' centroids lie in the model's bound: the subset samples as the whole cache does there
		const auto& bound = root->worldBound;
		captured.landscape = a_landscape.Subset(bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius);
		inRead.push_back({ captured.serial, captured.x, captured.y });
		{
			std::scoped_lock lock(readMutex);
			captures.push_back(std::move(captured));
		}
		readWake.notify_one();
	}

	void GroundMeshes::ReadLoop(std::stop_token a_stop)
	{
		while (true) {
			Captured captured;
			uint64_t generation = 0;
			{
				std::unique_lock lock(readMutex);
				if (!readWake.wait(lock, a_stop, [&] { return !captures.empty(); }))
					return;
				captured = std::move(captures.front());
				captures.pop_front();
				generation = readGeneration;
			}
			Bucketed done = Bucket(captured);
			std::scoped_lock lock(readMutex);
			if (generation == readGeneration)
				bucketed.push_back(std::move(done));
		}
	}

// Value-safe floats: the triangles must not depend on where this is inlined
#pragma float_control(precise, on, push)
	GroundMeshes::Bucketed GroundMeshes::Bucket(const Captured& a_captured)
	{
		const ModelClass modelClass = a_captured.modelClass;
		const LandscapeCache& landscape = a_captured.landscape;
		Rect bounds{ { FLT_MAX, FLT_MAX }, { -FLT_MAX, -FLT_MAX } };
		// 5i5: this reference's triangles per bucket (keys in first-touch order), each handed to the jobs as one shared chunk
		std::unordered_map<uint64_t, std::vector<Triangle>> perBucket;
		std::vector<uint64_t> order;
		for (const Shape& shape : a_captured.shapes) {
			std::vector<RE::NiPoint3> points(shape.vertices);
			for (uint32_t v = 0; v < shape.vertices; v++)
				points[v] = shape.world * RE::NiPoint3(shape.positions[v * 3], shape.positions[v * 3 + 1], shape.positions[v * 3 + 2]);
			for (std::size_t i = 0; i + 2 < shape.indices.size(); i += 3) {
				const uint16_t* index = shape.indices.data() + i;
				if (index[0] >= shape.vertices || index[1] >= shape.vertices || index[2] >= shape.vertices)
					continue;
				Triangle triangle{ .rock = modelClass == ModelClass::Walls || modelClass == ModelClass::Tree, .terrain = modelClass == ModelClass::Terrain };
				const RE::NiPoint3* corners[3] = { &points[index[0]], &points[index[1]], &points[index[2]] };
				float* out[3] = { triangle.a, triangle.b, triangle.c };
				for (int k = 0; k < 3; k++) {
					out[k][0] = corners[k]->x;
					out[k][1] = corners[k]->y;
					out[k][2] = corners[k]->z;
				}
				const RE::NiPoint3 normal = (*corners[1] - *corners[0]).Cross(*corners[2] - *corners[0]);
				const float length = normal.Length();
				if (length < 1e-6f)
					continue;
				const float facing = normal.z / length;
				const float cx = (triangle.a[0] + triangle.b[0] + triangle.c[0]) / 3.0f, cy = (triangle.a[1] + triangle.b[1] + triangle.c[1]) / 3.0f;
				const float cz = std::min({ triangle.a[2], triangle.b[2], triangle.c[2] });
				float landHeight = 0.0f;
				const bool overLand = landscape.SampleHeight(cx, cy, landHeight);
				if (modelClass == ModelClass::Water) {
					// 5d3: only its surface
					if (facing < GROUND_FACING)
						continue;
					triangle.kind = Kind::Ground;
					triangle.water = true;
				} else if (modelClass == ModelClass::Tree) {
					// The trunk's sides only: branch and needle cards over the ground are not rock
					if ((overLand && cz > landHeight + TRUNK_REACH) || std::abs(facing) > TRUNK_FACING)
						continue;
					triangle.kind = Kind::Wall;
				} else if (modelClass == ModelClass::Walls) {
					// A rock overhang's underside too: the floor under it is a second level (MountainTrimSlab ledges, Riverwood)
					triangle.kind = facing <= LEAN_FACING ? Kind::Underside : Kind::Wall;
					triangle.lean = facing > UNDERSIDE_FACING;
					triangle.flat = facing >= GROUND_FACING;
				} else if (facing >= (modelClass == ModelClass::Terrain ? TERRAIN_GROUND_FACING : GROUND_FACING)) {
					// Ground only near the landscape: a roof or a canopy is not
					if (modelClass != ModelClass::Terrain && overLand && cz > landHeight + GROUND_WINDOW)
						continue;
					triangle.kind = Kind::Ground;
					triangle.steep = facing < GROUND_FACING;
				} else if (facing > LEAN_FACING)
					triangle.kind = Kind::Wall;
				else {
					triangle.kind = Kind::Underside;
					triangle.lean = facing > UNDERSIDE_FACING;
				}
				const float minX = std::min({ triangle.a[0], triangle.b[0], triangle.c[0] }), maxX = std::max({ triangle.a[0], triangle.b[0], triangle.c[0] });
				const float minY = std::min({ triangle.a[1], triangle.b[1], triangle.c[1] }), maxY = std::max({ triangle.a[1], triangle.b[1], triangle.c[1] });
				bounds.min[0] = std::min(bounds.min[0], minX);
				bounds.min[1] = std::min(bounds.min[1], minY);
				bounds.max[0] = std::max(bounds.max[0], maxX);
				bounds.max[1] = std::max(bounds.max[1], maxY);
				for (auto y = static_cast<int32_t>(std::floor(minY / BUCKET)); y <= static_cast<int32_t>(std::floor(maxY / BUCKET)); y++)
					for (auto x = static_cast<int32_t>(std::floor(minX / BUCKET)); x <= static_cast<int32_t>(std::floor(maxX / BUCKET)); x++) {
						auto& chunk = perBucket[Key(x, y)];
						if (chunk.empty())
							order.push_back(Key(x, y));
						chunk.push_back(triangle);
					}
			}
		}
		Bucketed result{ .serial = a_captured.serial, .bounds = bounds };
		for (const uint64_t key : order)
			result.chunks.emplace_back(key, std::make_shared<const std::vector<Triangle>>(std::move(perBucket[key])));
		return result;
	}
#pragma float_control(pop)

	GroundTiles::~GroundTiles()
	{
		Release();
	}

	void GroundTiles::Clear()
	{
		meshes.Clear();
		meshVersion = meshes.GetVersion();
		state = {};
		slots = {};
		uploads.clear();
		landCells = 0;
		landFilled.clear();
		navmesh.reset();
		navmeshRead = false;
		enteredAt = std::chrono::steady_clock::now();
		timing = {};
		timedBuilds = timedCacheHits = timedReused = timedEmpty = 0;
		timedBuildMicros = 0;
		std::scoped_lock lock(mutex);
		jobs.clear();
		results.clear();
		provisional.clear();
		generation++;
	}

	void GroundTiles::Release()
	{
		Clear();
		for (auto& thread : workers)
			thread.request_stop();
		workers.clear();  // joins them
		meshes.Stop();
		if (trimmer.joinable())
			trimmer.join();
		texture = nullptr;
		srv = nullptr;
		maxTexture = nullptr;
		maxSRV = nullptr;
		landTexture = nullptr;
		landSRV = nullptr;
		worldspace.clear();
		cached.clear();
	}

	void GroundTiles::UpdateLand(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const LandscapeCache& a_landscape, const WaterSurfaces& a_water, float a_playerX, float a_playerY)
	{
		constexpr int32_t PER_CELL = static_cast<int32_t>(LandscapeCache::CELL_UNITS / LAND_TEXEL);
		if (!landTexture) {
			const D3D11_TEXTURE2D_DESC desc{ .Width = LAND_TEXELS, .Height = LAND_TEXELS, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			if (FAILED(a_device->CreateTexture2D(&desc, nullptr, landTexture.put())) || FAILED(a_device->CreateShaderResourceView(landTexture.get(), nullptr, landSRV.put()))) {
				landTexture = nullptr;
				landSRV = nullptr;
				return;
			}
			Util::SetResourceName(landTexture.get(), "FluidField::GroundLand");
			landFilled.clear();
		}
		landCell[0] = static_cast<int32_t>(std::floor(a_playerX / LandscapeCache::CELL_UNITS));
		landCell[1] = static_cast<int32_t>(std::floor(a_playerY / LandscapeCache::CELL_UNITS));
		// Cells left behind are forgotten (their texels are rewritten by whichever cell comes into their place)
		std::erase_if(landFilled, [&](const auto& a_entry) {
			const auto x = static_cast<int32_t>(a_entry.first >> 32), y = static_cast<int32_t>(a_entry.first & 0xFFFFFFFF);
			return std::abs(x - landCell[0]) > LAND_REACH || std::abs(y - landCell[1]) > LAND_REACH;
		});
		// One new loaded cell a frame, nearest first
		for (int32_t ring = 0; ring <= LAND_REACH; ring++) {
			for (int32_t cy = landCell[1] - ring; cy <= landCell[1] + ring; cy++) {
				for (int32_t cx = landCell[0] - ring; cx <= landCell[0] + ring; cx++) {
					if (std::max(std::abs(cx - landCell[0]), std::abs(cy - landCell[1])) != ring || landFilled.contains(Key(cx, cy)) || !a_landscape.Find(cx, cy))
						continue;
					landFilled.emplace(Key(cx, cy), clock);
					const float originX = static_cast<float>(cx * LandscapeCache::CELL_UNITS), originY = static_cast<float>(cy * LandscapeCache::CELL_UNITS);
					std::vector<WaterSurfaces::Plane> planes;
					a_water.CollectPlanes(originX, originY, originX + LandscapeCache::CELL_UNITS, originY + LandscapeCache::CELL_UNITS, planes);
					// 5j: the land's receptivity per vertex (GroundBuild::LandReceptivity) from its mean height on two rings of eight
					// round it (the loaded cells'), and its snow, bilinear per texel, packed over its flags (LandMap.hlsli LandReceptivity)
					constexpr int32_t VERTS = LandscapeCache::VERTS_PER_SIDE;
					const auto* landscape = a_landscape.Find(cx, cy);
					std::array<float, VERTS * VERTS> receptive{};
					for (int32_t v = 0; v < VERTS * VERTS; v++) {
						const float vx = originX + static_cast<float>(v % VERTS * LandscapeCache::VERT_SPACING), vy = originY + static_cast<float>(v / VERTS * LandscapeCache::VERT_SPACING);
						float sum = 0.0f, around = 0.0f;
						int32_t count = 0;
						for (const float radius : { 512.0f, 2048.0f }) {
							for (int32_t k = 0; k < 8; k++) {
								if (a_landscape.SampleHeight(vx + radius * std::cos(k * 0.785398f), vy + radius * std::sin(k * 0.785398f), around)) {
									sum += around;
									count++;
								}
							}
						}
						const float height = landscape->heights[v];
						receptive[v] = GroundBuild::LandReceptivity(height, count > 0 ? sum / static_cast<float>(count) : height, landscape->trees);
					}
					std::vector<float> texels(static_cast<std::size_t>(PER_CELL) * PER_CELL * 2);
					for (int32_t y = 0; y < PER_CELL; y++) {
						for (int32_t x = 0; x < PER_CELL; x++) {
							const float px = originX + (x + 0.5f) * LAND_TEXEL, py = originY + (y + 0.5f) * LAND_TEXEL;
							float height = NO_GROUND;
							a_landscape.SampleHeight(px, py, height);
							uint32_t flags = FOG_MAY_FORM;
							for (const auto& plane : planes) {
								if (px >= plane.minX && px <= plane.maxX && py >= plane.minY && py <= plane.maxY && plane.height > height) {
									height = plane.height;
									flags = plane.flowing ? WATER | LAND_FLOWING : WATER;
								}
							}
							const float fx = (static_cast<float>(x) + 0.5f) * LAND_TEXEL / LandscapeCache::VERT_SPACING, fy = (static_cast<float>(y) + 0.5f) * LAND_TEXEL / LandscapeCache::VERT_SPACING;
							const int32_t vx = std::min(static_cast<int32_t>(fx), VERTS - 2), vy = std::min(static_cast<int32_t>(fy), VERTS - 2);
							const float tx = fx - static_cast<float>(vx), ty = fy - static_cast<float>(vy);
							const auto bilinear = [&](const auto& a_vertices) {
								const auto at = [&](int32_t a_i) { return static_cast<float>(a_vertices[a_i]); };
								return std::lerp(std::lerp(at(vy * VERTS + vx), at(vy * VERTS + vx + 1), tx), std::lerp(at((vy + 1) * VERTS + vx), at((vy + 1) * VERTS + vx + 1), tx), ty);
							};
							texels[(static_cast<std::size_t>(y) * PER_CELL + x) * 2] = height;
							texels[(static_cast<std::size_t>(y) * PER_CELL + x) * 2 + 1] = static_cast<float>(flags) + LAND_RECEPTIVE * std::round(std::clamp(bilinear(receptive), 0.0f, 1.0f) * 255.0f) +
							                                                               LAND_SNOW * std::round(bilinear(landscape->snow));
						}
					}
					const auto left = static_cast<UINT>((cx * PER_CELL) & (LAND_TEXELS - 1)), top = static_cast<UINT>((cy * PER_CELL) & (LAND_TEXELS - 1));
					const D3D11_BOX box{ .left = left, .top = top, .front = 0, .right = left + PER_CELL, .bottom = top + PER_CELL, .back = 1 };
					a_context->UpdateSubresource(landTexture.get(), 0, &box, texels.data(), PER_CELL * 2 * sizeof(float), 0);
					landVersion++;
					return;
				}
			}
		}
	}

	std::size_t GroundTiles::GetQueued() const
	{
		std::scoped_lock lock(mutex);
		return jobs.size();
	}

	uint32_t GroundTiles::GetProvisional() const
	{
		return static_cast<uint32_t>(std::ranges::count_if(state, [](const Slot& a_slot) { return a_slot.built && !a_slot.final; }));
	}

	void GroundTiles::EnterWorldspace(const std::string& a_name)
	{
		worldspace = a_name;
		cached.clear();
		{
			std::scoped_lock lock(mutex);
			workerCacheDir = Util::PathHelpers::GetCommunityShaderPath() / "FogGround" / a_name / std::format("{:016x}", LoadOrderHash());
		}
		// 5g: the tiles cached on disk, so their references are not read before the cache's copies arrive
		std::error_code error;
		for (auto it = std::filesystem::directory_iterator(workerCacheDir, error); !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
			const std::string stem = it->path().stem().string();  // x.y of x.y.bin
			const auto dot = stem.find('.', 1);
			int32_t x = 0, y = 0;
			if (it->path().extension() == ".bin" && dot != std::string::npos && std::from_chars(stem.data(), stem.data() + dot, x).ptr == stem.data() + dot &&
				std::from_chars(stem.data() + dot + 1, stem.data() + stem.size(), y).ptr == stem.data() + stem.size())
				cached.insert(Key(x, y));
		}
		if (!trimmer.joinable()) {
			trimmer = std::jthread([root = workerCacheDir.parent_path().parent_path(), before = std::filesystem::file_time_type::clock::now()] {
				const auto [tiles, bytes] = GroundBuild::TrimCache(root, CACHE_CAP_BYTES, before);
				if (tiles > 0)
					logger::info("[Fluid Field] Ground fog cache: removed {} old tiles ({} MB)", tiles, bytes >> 20);
			});
			SetThreadPriority(trimmer.native_handle(), THREAD_PRIORITY_BELOW_NORMAL);
		}
	}

	void GroundTiles::Update(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const LandscapeCache& a_landscape, const WaterSurfaces& a_water, float a_playerX, float a_playerY, float a_deltaTime)
	{
		clock += a_deltaTime;
		// Item 9: indoors, the cell itself (its form ID): its tiles cached per cell, no landscape
		auto* tes = RE::TES::GetSingleton();
		const auto* interior = tes ? tes->interiorCell : nullptr;
		const auto* land = interior ? nullptr : GetLandWorldspace();
		const std::string name = interior ? std::format("Interior{:08X}", interior->GetFormID()) : land && land->GetFormEditorID() ? land->GetFormEditorID() :
		                                                                                                                             "";
		if (name.empty())
			return;
		if (name != worldspace) {
			Clear();
			EnterWorldspace(name);
		}
		if (workers.empty())
			for (unsigned i = 0, count = std::clamp(std::thread::hardware_concurrency() / 2, 1u, WORKERS); i < count; i++)
				SetThreadPriority(workers.emplace_back([this, i](std::stop_token a_stop) { Run(a_stop, i); }).native_handle(), THREAD_PRIORITY_BELOW_NORMAL);
		if (!texture) {
			const D3D11_TEXTURE2D_DESC desc{ .Width = RESIDENT_TEXELS, .Height = RESIDENT_TEXELS, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			const D3D11_TEXTURE2D_DESC maxDesc{ .Width = SLOTS * MAX_PER_TILE, .Height = SLOTS * MAX_PER_TILE, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			if (FAILED(a_device->CreateTexture2D(&desc, nullptr, texture.put())) || FAILED(a_device->CreateShaderResourceView(texture.get(), nullptr, srv.put())) ||
				FAILED(a_device->CreateTexture2D(&maxDesc, nullptr, maxTexture.put())) || FAILED(a_device->CreateShaderResourceView(maxTexture.get(), nullptr, maxSRV.put()))) {
				texture = nullptr;
				srv = nullptr;
				maxTexture = nullptr;
				maxSRV = nullptr;
				return;
			}
			Util::SetResourceName(maxTexture.get(), "FluidField::GroundTilesMax");
			Util::SetResourceName(texture.get(), "FluidField::GroundTiles");
			Util::SetResourceName(srv.get(), "FluidField::GroundTiles SRV");
		}

		if (interior) {
			// Out of every reader's reach: no land map indoors
			landCell[0] = landCell[1] = 1 << 20;
			if (!navmeshRead && interior->IsAttached()) {
				navmeshRead = true;
				std::vector<GroundMeshes::Triangle> read;
				if (const auto* cellNavmeshes = interior->GetRuntimeData().navMeshes)
					for (const auto& mesh : cellNavmeshes->navMeshes) {
						if (!mesh)
							continue;
						const auto& vertices = mesh->vertices;
						for (const auto& source : mesh->triangles) {
							if (source.vertices[0] >= vertices.size() || source.vertices[1] >= vertices.size() || source.vertices[2] >= vertices.size())
								continue;
							GroundMeshes::Triangle triangle{};
							float* out[3] = { triangle.a, triangle.b, triangle.c };
							for (int k = 0; k < 3; k++) {
								const auto& location = vertices[source.vertices[k]].location;
								out[k][0] = location.x;
								out[k][1] = location.y;
								out[k][2] = location.z;
							}
							read.push_back(triangle);
						}
					}
				logger::info("[Fluid Field] Ground fog indoors: {} navmesh triangles (fog forms only on the floor they cover)", read.size());
				navmesh = std::make_shared<const std::vector<GroundMeshes::Triangle>>(std::move(read));
			}
		} else
			UpdateLand(a_device, a_context, a_landscape, a_water, a_playerX, a_playerY);

		// The window: SLOTS tiles a side, the player in its middle two
		tileMin[0] = static_cast<int32_t>(std::floor(a_playerX / TILE_UNITS + 0.5f)) - SLOTS / 2;
		tileMin[1] = static_cast<int32_t>(std::floor(a_playerY / TILE_UNITS + 0.5f)) - SLOTS / 2;
		for (int32_t y = tileMin[1]; y < tileMin[1] + SLOTS; y++) {
			for (int32_t x = tileMin[0]; x < tileMin[0] + SLOTS; x++) {
				Slot& slot = SlotOf(state, x, y);
				if (slot.x != x || slot.y != y) {
					slot = Slot{ .x = x, .y = y };
					slots[&slot - state.data()].valid = 0;
				}
			}
		}
		const auto travelled = [&] {
			const float dx = a_playerX - playerPos[0], dy = a_playerY - playerPos[1];
			const float length = std::hypot(dx, dy);
			return length > 1.0f && length < TILE_UNITS ? std::array{ dx / length, dy / length } : std::array{ 0.0f, 0.0f };
		}();
		{
			std::scoped_lock lock(mutex);
			playerPos[0] = a_playerX;
			playerPos[1] = a_playerY;
			if (travelled[0] != 0.0f || travelled[1] != 0.0f) {
				travel[0] = travelled[0];
				travel[1] = travelled[1];
			}
			// Jobs for tiles that left the window are dropped
			std::erase_if(jobs, [&](const auto& a_job) { return a_job->x < tileMin[0] || a_job->x >= tileMin[0] + SLOTS || a_job->y < tileMin[1] || a_job->y >= tileMin[1] + SLOTS; });
		}
		const auto wanted = [&](int32_t a_x, int32_t a_y) -> Slot* {
			Slot& slot = SlotOf(state, a_x, a_y);
			return slot.x == a_x && slot.y == a_y ? &slot : nullptr;
		};

		// The statics' triangles: references over tiles already cached are not read
		const bool boost = std::chrono::steady_clock::now() - enteredAt < std::chrono::duration<double>(LOAD_BOOST_SECONDS);
		meshes.Update(a_landscape, a_playerX, a_playerY, SCAN_RADIUS, boost ? LOAD_READ_BUDGET_MS : READ_BUDGET_MS, [&](const GroundMeshes::Rect& a_rect) {
			for (auto y = static_cast<int32_t>(std::floor(a_rect.min[1] / TILE_UNITS)); y <= static_cast<int32_t>(std::floor(a_rect.max[1] / TILE_UNITS)); y++)
				for (auto x = static_cast<int32_t>(std::floor(a_rect.min[0] / TILE_UNITS)); x <= static_cast<int32_t>(std::floor(a_rect.max[0] / TILE_UNITS)); x++)
					if (!cached.contains(Key(x, y)))
						return false;
			return true;
		});
		std::vector<GroundMeshes::Rect> changed;
		meshes.ChangesSince(meshVersion, changed);
		meshVersion = meshes.GetVersion();
		for (const auto& rect : changed) {
			for (auto y = static_cast<int32_t>(std::floor((rect.min[1] - TEXEL) / TILE_UNITS)); y <= static_cast<int32_t>(std::floor((rect.max[1] + TEXEL) / TILE_UNITS)); y++)
				for (auto x = static_cast<int32_t>(std::floor((rect.min[0] - TEXEL) / TILE_UNITS)); x <= static_cast<int32_t>(std::floor((rect.max[0] + TEXEL) / TILE_UNITS)); x++)
					if (Slot* slot = wanted(x, y))
						slot->dirty = true;
		}
		if (a_landscape.GetCellCount() != landCells || a_water.GetSignature() != waterSignature) {
			landCells = a_landscape.GetCellCount();
			waterSignature = a_water.GetSignature();
			for (auto& slot : state)
				slot.dirty = true;
		}

		// Finished tiles, nearest first as the worker took them
		{
			std::scoped_lock lock(mutex);
			for (auto& result : results)
				uploads.push_back(std::move(result));
			results.clear();
		}
		int uploaded = 0;
		while (!uploads.empty() && uploaded < (boost ? LOAD_UPLOADS_PER_FRAME : UPLOADS_PER_FRAME)) {
			Result result = std::move(uploads.front());
			uploads.pop_front();
			Slot* slot = wanted(result.x, result.y);
			if (!slot)
				continue;
			slot->inFlight = false;
			if (result.miss) {
				slot->missed = true;
				// 5g: listed as cached but would not load: its references were skipped, so read them before it may settle
				if (cached.erase(Key(result.x, result.y))) {
					meshes.Forget({ { result.x * TILE_UNITS, result.y * TILE_UNITS }, { (result.x + 1) * TILE_UNITS, (result.y + 1) * TILE_UNITS } });
					slot->landScan = UINT32_MAX;
				}
				continue;
			}
			const auto originX = static_cast<UINT>((result.x & (SLOTS - 1)) * TILE_TEXELS), originY = static_cast<UINT>((result.y & (SLOTS - 1)) * TILE_TEXELS);
			const D3D11_BOX box{ .left = originX, .top = originY, .front = 0, .right = originX + TILE_TEXELS, .bottom = originY + TILE_TEXELS, .back = 1 };
			a_context->UpdateSubresource(texture.get(), 0, &box, result.texels.data(), TILE_TEXELS * 4 * sizeof(float), 0);
			// Its highest top per MAX_TEXEL block
			constexpr uint32_t BLOCK = TILE_TEXELS / MAX_PER_TILE;
			std::array<float, MAX_PER_TILE * MAX_PER_TILE> highest;
			highest.fill(NO_GROUND);
			for (uint32_t y = 0; y < TILE_TEXELS; y++)
				for (uint32_t x = 0; x < TILE_TEXELS; x++) {
					float& block = highest[(y / BLOCK) * MAX_PER_TILE + x / BLOCK];
					block = std::max(block, result.texels[(static_cast<std::size_t>(y) * TILE_TEXELS + x) * 4]);
				}
			const auto maxX = static_cast<UINT>((result.x & (SLOTS - 1)) * MAX_PER_TILE), maxY = static_cast<UINT>((result.y & (SLOTS - 1)) * MAX_PER_TILE);
			const D3D11_BOX maxBox{ .left = maxX, .top = maxY, .front = 0, .right = maxX + MAX_PER_TILE, .bottom = maxY + MAX_PER_TILE, .back = 1 };
			a_context->UpdateSubresource(maxTexture.get(), 0, &maxBox, highest.data(), MAX_PER_TILE * sizeof(float), 0);
			slots[slot - state.data()] = { result.x, result.y, 1, ++uploadSerial };
			if (!slot->built)
				slot->arrived = clock;
			slot->built = true;
			slot->final = result.settled;
			if (result.settled)
				cached.insert(Key(result.x, result.y));
			uploaded++;
		}
		// 5g: how new each slot's and land cell's ground is
		const auto youth = [&](double a_at) { return a_at < 0.0 ? 2.0f : static_cast<float>(std::max(0.0, 1.0 - (clock - a_at) / GROW_SECONDS)); };
		const auto young = [](float a_youth) { return a_youth > 0.0f && a_youth <= 1.0f; };
		for (std::size_t i = 0; i < state.size(); i++)
			slotYouth[i] = youth(state[i].arrived);
		for (int32_t i = 0; i < 25; i++) {
			const auto it = landFilled.find(Key(landCell[0] + i % 5 - LAND_REACH, landCell[1] + i / 5 - LAND_REACH));
			landYouth[i] = youth(it != landFilled.end() ? it->second : -1.0);
		}
		anyYoung = std::ranges::any_of(slotYouth, young) || std::ranges::any_of(landYouth.begin(), landYouth.begin() + 25, young);

		// TEMP 5g8: when the ground round the player arrived after this load
		if (!timing.logged) {
			// 5k5: only the seconds this ran (cold loads stalled the game for 26-34 s after their first frames: test-5i-analysis 1)
			const auto now = std::chrono::steady_clock::now();
			timing.running += timing.last == std::chrono::steady_clock::time_point{} ? 0.0 : std::min(std::chrono::duration<double>(now - timing.last).count(), RUN_GAP);
			timing.last = now;
			const double seconds = timing.running;
			const int32_t px = static_cast<int32_t>(std::floor(a_playerX / TILE_UNITS)), py = static_cast<int32_t>(std::floor(a_playerY / TILE_UNITS));
			int built = 0, final = 0;
			for (int32_t y = py - 3; y <= py + 3; y++)
				for (int32_t x = px - 3; x <= px + 3; x++)
					if (const Slot& slot = SlotOf(state, x, y); slot.x == x && slot.y == y && slot.built) {
						built++;
						final += slot.final;
						if (x == px && y == py && timing.under < 0.0)
							timing.under = seconds;
					}
			if (built == 49 && timing.reach < 0.0)
				timing.reach = seconds;
			if (final > 0 && timing.firstFinal < 0.0)
				timing.firstFinal = seconds;
			if (final == 49 && timing.reachFinal < 0.0)
				timing.reachFinal = seconds;
			if (timing.statics < 0.0 && meshes.GetScanCount() > 0 && meshes.GetPending() == 0)
				timing.statics = seconds;
			if (timing.reachFinal >= 0.0 || seconds >= 60.0) {
				timing.logged = true;
				const uint32_t builds = timedBuilds;
				logger::info("[Fluid Field] TEMP 5g load (5k5: seconds running, {:.1f} s since the load): under the player {:.2f} s, sim reach {:.2f} s, first settled {:.2f} s, reach settled {:.2f} s, statics read {:.2f} s ({} references), {} builds at {:.0f} ms ({} reused, {} empty), {} cache hits",
					std::chrono::duration<double>(now - enteredAt).count(), timing.under, timing.reach, timing.firstFinal, timing.reachFinal, timing.statics, meshes.GetReferencesRead(), builds, builds ? static_cast<double>(timedBuildMicros) / 1000.0 / builds : 0.0, timedReused.load(), timedEmpty.load(), timedCacheHits.load());
			}
		}

		// New jobs: a look in the disk cache for every new tile; builds (inputs copied here) for the nearest few that need one
		std::vector<std::unique_ptr<Job>> fresh;
		std::vector<std::pair<float, Slot*>> builds;
		for (auto& slot : state) {
			if (slot.inFlight || slot.x == INT32_MIN || (slot.built && slot.final && !slot.dump))
				continue;
			if (!slot.built && !slot.missed) {
				fresh.push_back(std::make_unique<Job>(Job{ .x = slot.x, .y = slot.y, .loadOnly = true }));
				slot.inFlight = true;
				continue;
			}
			if (slot.built && (clock - slot.lastBuild <= REBUILD_SECONDS || clock < slot.nextCheck))
				continue;
			slot.nextCheck = clock + CHECK_SECONDS;
			// Settled: its landscape all there (and round it, for the statics reaching in), then a scan since and nothing left to read
			const GroundMeshes::Rect rect{ { slot.x * TILE_UNITS, slot.y * TILE_UNITS }, { (slot.x + 1) * TILE_UNITS, (slot.y + 1) * TILE_UNITS } };
			// Indoors no landscape: wait for the cell to load and its statics' 3D to stream in instead
			bool landThere = !interior || (interior->IsAttached() && std::chrono::steady_clock::now() - enteredAt > std::chrono::duration<double>(INTERIOR_SETTLE_SECONDS));
			if (!interior)
				for (auto cy = static_cast<int32_t>(std::floor((rect.min[1] - 512.0f) / LandscapeCache::CELL_UNITS)); cy <= static_cast<int32_t>(std::floor((rect.max[1] + 512.0f) / LandscapeCache::CELL_UNITS)); cy++)
					for (auto cx = static_cast<int32_t>(std::floor((rect.min[0] - 512.0f) / LandscapeCache::CELL_UNITS)); cx <= static_cast<int32_t>(std::floor((rect.max[0] + 512.0f) / LandscapeCache::CELL_UNITS)); cx++)
						landThere = landThere && a_landscape.Find(cx, cy);
			if (!landThere)
				slot.landScan = UINT32_MAX;
			else if (slot.landScan == UINT32_MAX)
				slot.landScan = meshes.GetScanCount();
			slot.settled = landThere && meshes.Settled(rect, slot.landScan);
			if (!slot.built || slot.dirty || slot.settled) {
				const float dx = (slot.x + 0.5f) * TILE_UNITS - a_playerX, dy = (slot.y + 0.5f) * TILE_UNITS - a_playerY;
				builds.emplace_back(std::hypot(dx, dy) - (dx * travel[0] + dy * travel[1]), &slot);
			}
		}
		std::ranges::sort(builds, {}, &std::pair<float, Slot*>::first);
		std::size_t waiting = 0;
		{
			std::scoped_lock lock(mutex);
			waiting = static_cast<std::size_t>(std::ranges::count_if(jobs, [](const auto& a_job) { return !a_job->loadOnly; }));
		}
		for (std::size_t i = 0; i < builds.size() && i < BUILDS_PER_FRAME && waiting + i < MAX_WAITING_BUILDS; i++) {
			Slot& slot = *builds[i].second;
			auto job = std::make_unique<Job>(Job{ .x = slot.x, .y = slot.y, .loadOnly = false, .settled = slot.settled, .interior = interior != nullptr, .dump = slot.dump });
			// 5a2: the job's whole margin (GroundBuild reads what it needs of it) and the cell's whole navmesh
			constexpr float MARGIN = GroundBuild::JOB_MARGIN * TEXEL;
			const float min[2] = { slot.x * TILE_UNITS - MARGIN, slot.y * TILE_UNITS - MARGIN }, max[2] = { (slot.x + 1) * TILE_UNITS + MARGIN, (slot.y + 1) * TILE_UNITS + MARGIN };
			job->landscape = a_landscape.Subset(min[0], min[1], max[0], max[1]);
			a_water.CollectPlanes(min[0], min[1], max[0], max[1], job->water);
			meshes.Copy(min, max, job->chunks);
			job->navmesh = navmesh;
			fresh.push_back(std::move(job));
			buildsStarted++;
			slot.inFlight = true;
			slot.dirty = false;
			slot.dump = false;
			slot.lastBuild = clock;
		}
		if (!fresh.empty()) {
			{
				std::scoped_lock lock(mutex);
				for (auto& job : fresh)
					jobs.push_back(std::move(job));
			}
			wake.notify_all();
		}
	}

	void GroundTiles::Run(std::stop_token a_stop, unsigned a_index)
	{
		std::vector<float> texels;
		while (!a_stop.stop_requested()) {
			std::unique_ptr<Job> job;
			uint64_t jobGeneration = 0;
			std::filesystem::path path;
			{
				std::unique_lock lock(mutex);
				if (!wake.wait(lock, a_stop, [&] { return !jobs.empty(); }))
					return;
				// Nearest the player first, ahead of it before behind
				const auto score = [&](const std::unique_ptr<Job>& a_job) {
					const float dx = (a_job->x + 0.5f) * TILE_UNITS - playerPos[0], dy = (a_job->y + 0.5f) * TILE_UNITS - playerPos[1];
					return std::hypot(dx, dy) - (dx * travel[0] + dy * travel[1]) - (a_job->loadOnly ? 1e6f : 0.0f);
				};
				const auto best = std::ranges::min_element(jobs, {}, score);
				job = std::move(*best);
				jobs.erase(best);
				jobGeneration = generation;
				path = workerCacheDir / std::format("{}.{}.bin", job->x, job->y);
			}
			Result result{ .x = job->x, .y = job->y, .miss = false, .settled = job->settled || job->loadOnly };
			result.texels.resize(static_cast<std::size_t>(TILE_TEXELS) * TILE_TEXELS * 4);
			if (job->loadOnly) {
				std::error_code error;
				const auto size = std::filesystem::file_size(path, error);
				std::vector<uint8_t> bytes;
				if (!error && size > 8) {
					bytes.resize(static_cast<std::size_t>(size));
					std::ifstream file(path, std::ios::binary);
					if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
						bytes.clear();
				}
				uint32_t header[2]{};
				if (bytes.size() > 8)
					std::memcpy(header, bytes.data(), sizeof(header));
				result.miss = bytes.size() <= 8 || header[0] != GroundBuild::CACHE_MAGIC || header[1] != GroundBuild::CACHE_VERSION ||
				              !GroundBuild::DecodeTile(bytes.data() + 8, bytes.size() - 8, result.texels);
				if (!result.miss)
					timedCacheHits++;
				if (!result.miss)
					std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), error);  // 5g: least recently used goes first (TrimCache)
			} else {
				const auto buildStart = std::chrono::steady_clock::now();
				Build(*job, result.texels, job->dump ? std::filesystem::path(path).replace_extension(".job") : std::filesystem::path(), jobGeneration);
				timedBuildMicros += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - buildStart).count());
				timedBuilds++;
				// A tile with no ground at all is cached only settled indoors (5k5: an interior's empty tiles, rebuilt every entry
				// before); read before its room loaded it is not settled
				const bool anyGround = std::ranges::any_of(std::views::iota(std::size_t{ 0 }, result.texels.size() / 4), [&](std::size_t i) { return result.texels[i * 4] > NO_GROUND; });
				if (job->settled && (anyGround || job->interior)) {
					std::error_code error;
					std::filesystem::create_directories(path.parent_path(), error);
					const auto temporary = std::filesystem::path(path).concat(std::format(".{}.tmp", a_index));
					std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
					const uint32_t header[2] = { GroundBuild::CACHE_MAGIC, GroundBuild::CACHE_VERSION };
					const auto packed = GroundBuild::EncodeTile(result.texels);
					if (!packed.empty() && file.write(reinterpret_cast<const char*>(header), sizeof(header)) &&
						file.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()))) {
						file.close();
						std::filesystem::rename(temporary, path, error);
					}
				}
			}
			std::scoped_lock lock(mutex);
			if (jobGeneration == generation)
				results.push_back(std::move(result));
		}
	}

	void GroundTiles::DumpJobs(float a_x, float a_y)
	{
		// TEMP (5a2): the tile under the player and its eight neighbours, rebuilt once with their jobs written beside the cache
		const auto x = static_cast<int32_t>(std::floor(a_x / TILE_UNITS)), y = static_cast<int32_t>(std::floor(a_y / TILE_UNITS));
		for (int32_t dy = -1; dy <= 1; dy++)
			for (int32_t dx = -1; dx <= 1; dx++)
				if (Slot& slot = SlotOf(state, x + dx, y + dy); slot.x == x + dx && slot.y == y + dy) {
					slot.dump = true;
					slot.dirty = true;
					slot.nextCheck = 0.0;
					slot.lastBuild = -1e9;
				}
		std::scoped_lock lock(mutex);
		logger::info("[Fluid Field] TEMP ground job dump: tiles round ({}, {}) into {}", x, y, workerCacheDir.string());
	}

	void GroundTiles::Build(Job& a_job, std::vector<float>& o_texels, const std::filesystem::path& a_dump, uint64_t a_generation)
	{
		// 5a2: the landscape (or water over it) at every texel centre of the job's margin, then the core
		GroundBuild::Input input{ .x = a_job.x, .y = a_job.y, .settled = a_job.settled, .interior = a_job.interior };
		// 5i5: outdoors a triangle whose box misses the texel centres built (the tile and the texel round it) covers none of them
		const float lo[2] = { a_job.x * TILE_UNITS - TEXEL / 2, a_job.y * TILE_UNITS - TEXEL / 2 }, hi[2] = { lo[0] + TILE_UNITS + TEXEL, lo[1] + TILE_UNITS + TEXEL };
		for (const auto& chunk : a_job.chunks)
			for (const auto& t : *chunk)
				if (a_job.interior || (std::max({ t.a[0], t.b[0], t.c[0] }) >= lo[0] && std::min({ t.a[0], t.b[0], t.c[0] }) <= hi[0] &&
										  std::max({ t.a[1], t.b[1], t.c[1] }) >= lo[1] && std::min({ t.a[1], t.b[1], t.c[1] }) <= hi[1]))
					input.triangles.push_back(t);
		if (a_job.navmesh)
			input.navmesh = *a_job.navmesh;
		constexpr int32_t L = GroundBuild::JOB_TEXELS;
		const float originX = a_job.x * TILE_UNITS - GroundBuild::JOB_MARGIN * TEXEL, originY = a_job.y * TILE_UNITS - GroundBuild::JOB_MARGIN * TEXEL;
		input.land.assign(static_cast<std::size_t>(L) * L * 2, 0.0f);
		for (int32_t y = 0; y < L; y++) {
			for (int32_t x = 0; x < L; x++) {
				const float px = originX + (x + 0.5f) * TEXEL, py = originY + (y + 0.5f) * TEXEL;
				float height = 0.0f;
				uint32_t flags = 0;
				if (!a_job.landscape.SampleHeight(px, py, height))
					height = NO_GROUND;
				else
					for (const auto& plane : a_job.water) {
						if (px >= plane.minX && px <= plane.maxX && py >= plane.minY && py <= plane.maxY && plane.height > height) {
							height = plane.height;
							flags = WATER;
						}
					}
				input.land[(static_cast<std::size_t>(y) * L + x) * 2] = height;
				input.land[(static_cast<std::size_t>(y) * L + x) * 2 + 1] = static_cast<float>(flags);
			}
		}
		if (!a_dump.empty() && !GroundBuild::Save(a_dump, input))
			logger::warn("[Fluid Field] TEMP ground job dump: could not write {}", a_dump.string());
		// 5i7: a settled job whose inputs did not change since the tile's provisional build takes that, flag 16 off
		const uint64_t hash = GroundBuild::Hash(input);
		bool reused = false;
		{
			std::scoped_lock lock(mutex);
			if (const auto it = std::ranges::find(provisional, Key(a_job.x, a_job.y), &Provisional::key); it != provisional.end() && a_job.settled) {
				if ((reused = it->generation == a_generation && it->hash == hash))
					o_texels = std::move(it->texels);
				provisional.erase(it);
			}
		}
		if (reused) {
			timedReused++;
			GroundBuild::Settle(o_texels);
			return;
		}
		// 5k5: an empty job skips the walk (same texels)
		if (GroundBuild::IsEmpty(input)) {
			timedEmpty++;
			GroundBuild::Empty(o_texels);
		} else
			GroundBuild::Build(input, o_texels);
		if (!a_job.settled) {
			std::scoped_lock lock(mutex);
			std::erase_if(provisional, [&](const Provisional& a_entry) { return a_entry.key == Key(a_job.x, a_job.y); });
			provisional.push_back({ Key(a_job.x, a_job.y), a_generation, hash, o_texels });
			if (provisional.size() > PROVISIONAL_KEPT)
				provisional.pop_front();
		}
	}
}
