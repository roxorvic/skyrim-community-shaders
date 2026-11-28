#pragma once

#include "GroundBuild.h"
#include "LandscapeCache.h"
#include "SolverCommon.h"
#include "WaterSurfaces.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace FluidFieldSim
{
	/**
	 * @brief D193: the triangles of the statics round the player that shape the ground fog, world space, bucketed by area.
	 *
	 * By model folder: plants, clutter, effects and markers are left out; rocks, logs, trees, stumps and mountains are rock
	 * (every triangle); everything else by each triangle's facing: up is ground (within GROUND_WINDOW over the landscape, so
	 * roofs and canopies are not; `Landscape\` meshes at any height), down is dropped (one level per column, D194), steep a
	 * wall. References are found every so often and read a few per frame. Main thread.
	 */
	class GroundMeshes
	{
	public:
		using Kind = GroundBuild::Kind;
		using Triangle = GroundBuild::Triangle;
		using Chunk = std::shared_ptr<const std::vector<Triangle>>;

		/** @brief A world rectangle whose triangles changed (references read in). */
		struct Rect
		{
			float min[2], max[2];
		};

		/**
		 * @brief Finds and reads references round a_centre out to a_radius, within the frame's budget. a_skip says a
		 * reference's bounds are already known (its tiles cached), so it is not read.
		 */
		void Update(const LandscapeCache& a_landscape, float a_centreX, float a_centreY, float a_radius, double a_budgetMs, const std::function<bool(const Rect&)>& a_skip);
		void Clear();
		/** @brief 5i: stops and joins the read thread. */
		void Stop();

		/** @brief Appends the chunks of every bucket touching the rectangle, in bucket then reading order (a triangle may come more than once). */
		void Copy(const float a_min[2], const float a_max[2], std::vector<Chunk>& o_chunks) const;

		/** @brief Rectangles changed since a_version (a consumer's last), and the version now. */
		uint64_t GetVersion() const { return static_cast<uint64_t>(changes.size()) + dropped; }
		void ChangesSince(uint64_t a_version, std::vector<Rect>& o_rects) const;

		/** @brief Scans done since the last Clear; a rectangle is settled once a later scan covered it and nothing is left to read there. */
		uint32_t GetScanCount() const { return scanCount; }
		/** @brief TEMP 5k6: milliseconds spent in the reference scans since the start (they are never reset). */
		double GetScanMs() const { return scanMs; }
		/** @brief TEMP 5g8: references still to read (5i: or captured, not yet bucketed), and read since the last Clear. */
		std::size_t GetPending() const { return queue.size() + inRead.size(); }
		uint32_t GetReferencesRead() const { return referencesRead; }
		/** @brief Fires round the player at the last scan. */
		const std::vector<HeatSource>& GetHeat() const { return heat; }
		bool Settled(const Rect& a_rect, uint32_t a_afterScan) const;
		/** @brief 5g: forgets the references found round a rectangle, so the next scan reads them again. */
		void Forget(const Rect& a_rect);

	private:
		friend class LandscapeCache;
		static constexpr float BUCKET = 512.0f;
		/** @brief World units over the landscape an upward triangle may lie and still be ground (porches, docks, not roofs). */
		static constexpr float GROUND_WINDOW = 300.0f;
		/** @brief Frames between looks for new references. */
		static constexpr uint32_t SCAN_INTERVAL = 90;
		/** @brief How far a reference's triangles may reach from its position before it is read (its bounds unknown). */
		static constexpr float PENDING_REACH = 1024.0f;

		struct Pending
		{
			RE::ObjectRefHandle handle;
			float x, y;
		};
		enum class ModelClass
		{
			Ignored,
			Walls,
			Tree,
			ByFacing,
			Terrain,  ///< By facing, ground at any height over the landscape (a ledge's top over the floor under it)
			Water     ///< 5d3: a water plane (`water\` models, fake creeks): its up-facing faces are ground of the water kind
		};
		/** @brief 5i: a drawn shape's raw positions (local), index triples and world transform, copied on the main thread. */
		struct Shape
		{
			std::vector<float> positions;
			std::vector<uint16_t> indices;
			RE::NiTransform world;
			uint32_t vertices;
		};
		/** @brief 5i: one reference's shapes and the landscape under it, for the read thread. */
		struct Captured
		{
			uint64_t serial = 0;
			ModelClass modelClass = ModelClass::Ignored;
			LandscapeCache landscape;
			std::vector<Shape> shapes;
			float x = 0.0f, y = 0.0f;
		};
		/** @brief 5i: a captured reference's triangles per bucket and its bounds. */
		struct Bucketed
		{
			uint64_t serial;
			std::vector<std::pair<uint64_t, Chunk>> chunks;
			Rect bounds;
		};
		struct InRead
		{
			uint64_t serial;
			float x, y;
		};

		static uint64_t Key(int32_t a_x, int32_t a_y) { return (static_cast<uint64_t>(static_cast<uint32_t>(a_x)) << 32) | static_cast<uint32_t>(a_y); }
		static ModelClass Classify(const RE::TESObjectREFR& a_ref);
		/** @brief 5m1: a base form's class and whether it has a fire's model, worked out once a base (Clear forgets them). Main thread. */
		struct BaseKind
		{
			ModelClass modelClass = ModelClass::Ignored;
			bool fire = false;
		};
		static const BaseKind& KindOf(const RE::TESBoundObject& a_base);
		static inline std::unordered_map<const RE::TESBoundObject*, BaseKind> baseKinds;
		/** @brief Main thread: copies one reference's drawn shapes for the read thread. */
		void Capture(RE::TESObjectREFR& a_ref, const LandscapeCache& a_landscape);
		/** @brief Read thread: classifies and buckets a captured reference's triangles. */
		static Bucketed Bucket(const Captured& a_captured);
		void ReadLoop(std::stop_token a_stop);

		std::unordered_map<uint64_t, std::vector<Chunk>> buckets;
		std::unordered_map<uint32_t, std::pair<float, float>> seen;  ///< Form IDs found, and where (dropped with the buckets)
		std::vector<HeatSource> heat;
		std::size_t loggedHeat = SIZE_MAX;
		std::deque<Pending> queue;                                                    ///< Found, still to read (or waiting for their 3D)
		std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> waiting;  ///< Since when a reference waits for its 3D
		std::vector<Rect> changes;                                                    ///< Every rectangle read in, in order (ChangesSince)
		uint64_t dropped = 0;                                                         ///< Changes forgotten from the front of the log
		uint32_t framesToScan = 0;
		uint32_t scanCount = 0;
		uint32_t referencesRead = 0;  // TEMP 5g8
		double scanMs = 0.0;          // TEMP 5k6
		float scanCentre[2]{}, scanRadius = 0.0f;
		std::vector<InRead> inRead;  ///< Captured, not yet in the buckets (main thread)
		uint64_t nextSerial = 0;

		// Shared with the read thread
		std::mutex readMutex;
		std::condition_variable_any readWake;
		std::deque<Captured> captures;
		std::deque<Bucketed> bucketed;
		uint64_t readGeneration = 0;  ///< Bumped by Clear; the read thread drops what it bucketed before
		std::jthread reader;          ///< Last: joined before the members it uses go
	};

	/**
	 * @brief D194: the ground the fog lies on, in two tiers (the distant fog uses LandscapeDepth). Near: tiles of 1,024 world
	 * units (128² texels of 8 u) built from the landscape and GroundMeshes on a worker thread, cached on disk once settled,
	 * kept in one toroidal texture round the player (height and flags of the top surface and of the floor under an overhang,
	 * D195). Middle: the loaded landscape at LAND_TEXEL, where a tile is not built yet. Main thread: copies inputs, uploads
	 * finished tiles.
	 */
	class GroundTiles
	{
	public:
		static constexpr uint32_t TILE_TEXELS = GroundBuild::TILE_TEXELS;
		static constexpr float TEXEL = GroundBuild::TEXEL;
		static constexpr float TILE_UNITS = TILE_TEXELS * TEXEL;
		/** @brief Resident tiles per side (the texture is SLOTS * TILE_TEXELS texels across). */
		static constexpr int32_t SLOTS = 16;
		static constexpr uint32_t RESIDENT_TEXELS = SLOTS * TILE_TEXELS;
		static constexpr float NO_GROUND = GroundBuild::NO_GROUND;
		using enum GroundBuild::Flag;

		/** @brief A resident slot's tile as uploaded (consumers treat a slot whose tile is not the wanted one as unknown). */
		struct SlotTile
		{
			int32_t x, y, valid;
			int32_t serial;  ///< Item 6a: the upload's, never reused, so a consumer sees any change by comparing
		};

		GroundTiles() = default;
		~GroundTiles();
		GroundTiles(const GroundTiles&) = delete;
		GroundTiles& operator=(const GroundTiles&) = delete;

		/** @brief Places the window round the player, hands the worker its jobs and uploads what it finished. Render thread. */
		void Update(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const LandscapeCache& a_landscape, const WaterSurfaces& a_water, float a_playerX, float a_playerY, float a_deltaTime);
		/** @brief Drops everything (a load, another worldspace); the cache on disk stays. */
		void Clear();
		/** @brief Drops everything and stops the worker. */
		void Release();

		ID3D11ShaderResourceView* GetSRV() const { return srv.get(); }
		/** @brief Per resident tile, as GetSRV: its highest top per 64-unit block (R32F, MAX_PER_TILE a side a tile). */
		ID3D11ShaderResourceView* GetMaxSRV() const { return maxSRV.get(); }
		static constexpr uint32_t MAX_PER_TILE = 16;
		/** @brief Tile coordinates of the window's south-west tile. */
		const int32_t* GetTileMin() const { return tileMin; }
		const std::array<SlotTile, SLOTS * SLOTS>& GetSlots() const { return slots; }
		const std::vector<HeatSource>& GetHeat() const { return meshes.GetHeat(); }
		/** @brief The middle tier: the loaded landscape cells round the player at LAND_TEXEL (height, flags), toroidal (world
		 * texel t in texel t & (LAND_TEXELS - 1)); valid within LAND_REACH cells of GetLandCell(). */
		ID3D11ShaderResourceView* GetLandSRV() const { return landSRV.get(); }
		const int32_t* GetLandCell() const { return landCell; }
		/** @brief Counts the land map's uploads (item 6a): a consumer sees a change by comparing. */
		uint32_t GetLandVersion() const { return landVersion; }
		static constexpr float LAND_TEXEL = 32.0f;
		static constexpr uint32_t LAND_TEXELS = 1024;
		static constexpr int32_t LAND_REACH = 2;
		/** @brief 5g: seconds new ground grows its fog over (and is held at the settled field meanwhile). */
		static constexpr double GROW_SECONDS = 1.0;
		/** @brief 5g: how new each resident slot's ground is (as GetSlots) and each land map cell's (5 x 5 round GetLandCell,
		 * row by row, padded to 28): 0 long resident to 1 just arrived, 2 not yet; AnyYoung: any between 0 and 1. */
		const std::array<float, SLOTS * SLOTS>& GetSlotYouth() const { return slotYouth; }
		const std::array<float, 28>& GetLandYouth() const { return landYouth; }
		bool AnyYoung() const { return anyYoung; }

		/** @brief TEMP (5a2): rebuilds the tile at a world position and its neighbours once, writing their jobs beside the
		 * cache (x.y.job) for tests/FluidField's GroundBuildTest. */
		void DumpJobs(float a_x, float a_y);

		/** @brief Tiles waiting for the worker, and the tiles kept provisional (for the UI). */
		std::size_t GetQueued() const;
		uint32_t GetProvisional() const;
		/** @brief TEMP 5k6: running totals for the once-a-second readout: scans and their ms, uploads, builds started and
		 * finished (finished resets at a load), and the queue now. */
		struct Activity
		{
			uint32_t scans;
			double scanMs;
			int32_t uploads;
			uint32_t started, finished;
			std::size_t queued;
		};
		Activity GetActivity() const { return { meshes.GetScanCount(), meshes.GetScanMs(), uploadSerial, buildsStarted, timedBuilds.load(), GetQueued() }; }

	private:
		/** @brief What the worker needs for one tile: a copy of the inputs over it, so it never touches the game. */
		struct Job
		{
			int32_t x, y;
			bool loadOnly;          ///< Read it from the disk cache; reply with a miss if it is not there
			bool settled;           ///< Its area is settled: cache what is built
			bool interior = false;  ///< Indoors: no landscape under the ground
			bool dump = false;      ///< TEMP (5a2): write the job beside the cache
			LandscapeCache landscape;
			std::vector<WaterSurfaces::Plane> water;
			std::vector<GroundMeshes::Chunk> chunks;
			std::shared_ptr<const std::vector<GroundMeshes::Triangle>> navmesh;  ///< Indoors, the cell's whole navmesh
		};
		struct Result
		{
			int32_t x, y;
			bool miss;                  ///< loadOnly found nothing on disk
			bool settled;               ///< From the cache, or built settled
			std::vector<float> texels;  ///< TILE_TEXELS² (top height, flags, lower height, flags)
		};
		/** @brief A resident slot's state on the main thread. */
		struct Slot
		{
			int32_t x = INT32_MIN, y = INT32_MIN;  ///< The tile wanted here
			bool inFlight = false;
			bool missed = false;             ///< The disk cache had none: build it
			bool built = false;              ///< Uploaded at least once
			bool final = false;              ///< Uploaded settled (from the cache or built settled)
			bool dirty = false;              ///< Its inputs changed since its last build
			bool settled = false;            ///< Its area is settled (GroundMeshes::Settled, landscape all there)
			bool dump = false;               ///< TEMP (5a2): its next build writes its job (DumpJobs)
			uint32_t landScan = UINT32_MAX;  ///< GroundMeshes' scan count when its landscape was first all there
			double lastBuild = -1e9;
			double nextCheck = 0.0;
			double arrived = -1.0;  ///< 5g: clock at its first upload
		};

		static uint64_t Key(int32_t a_x, int32_t a_y) { return (static_cast<uint64_t>(static_cast<uint32_t>(a_x)) << 32) | static_cast<uint32_t>(a_y); }
		static Slot& SlotOf(std::array<Slot, SLOTS * SLOTS>& a_slots, int32_t a_x, int32_t a_y) { return a_slots[static_cast<std::size_t>(a_y & (SLOTS - 1)) * SLOTS + (a_x & (SLOTS - 1))]; }

		/** @brief Worker: runs jobs nearest the player first until stopped. */
		void Run(std::stop_token a_stop, unsigned a_index);
		/** @brief Worker: rasterizes one tile's height and flags from its inputs (GroundBuild; 5i: a settled job may take its provisional build), and writes them to a_dump if given. */
		void Build(Job& a_job, std::vector<float>& o_texels, const std::filesystem::path& a_dump, uint64_t a_generation);
		/** @brief Starts the cache folder for a worldspace. */
		void EnterWorldspace(const std::string& a_name);

		GroundMeshes meshes;
		uint64_t meshVersion = 0;

		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11Texture2D> maxTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> maxSRV;
		winrt::com_ptr<ID3D11Texture2D> landTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> landSRV;
		std::unordered_map<uint64_t, double> landFilled;  ///< Cells rasterized into the land map, and when (5g)
		int32_t landCell[2]{};
		uint32_t landVersion = 0;
		int32_t uploadSerial = 0;
		uint32_t buildsStarted = 0;  // TEMP 5k6
		std::array<float, SLOTS * SLOTS> slotYouth{};
		std::array<float, 28> landYouth{};
		bool anyYoung = false;
		/** @brief Rasterizes one loaded cell a frame into the land map (the middle tier). */
		void UpdateLand(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const LandscapeCache& a_landscape, const WaterSurfaces& a_water, float a_playerX, float a_playerY);
		int32_t tileMin[2]{};
		std::array<Slot, SLOTS * SLOTS> state{};
		std::array<SlotTile, SLOTS * SLOTS> slots{};
		std::deque<Result> uploads;           ///< Finished, waiting for their frame's upload budget
		std::unordered_set<uint64_t> cached;  ///< Tiles known settled on disk: their references need no reading
		std::size_t landCells = 0;
		uint64_t waterSignature = 0;

		std::string worldspace;
		double clock = 0.0;                                                  ///< Seconds of updates
		std::shared_ptr<const std::vector<GroundMeshes::Triangle>> navmesh;  ///< Indoors, the cell's navmesh (world space), read once it is attached
		bool navmeshRead = false;
		std::chrono::steady_clock::time_point enteredAt;  ///< Last Clear: reads run on a bigger budget just after

		// Shared with the worker
		mutable std::mutex mutex;
		std::condition_variable_any wake;
		std::vector<std::unique_ptr<Job>> jobs;
		std::vector<Result> results;
		float playerPos[2]{}, travel[2]{};
		std::filesystem::path workerCacheDir;  ///< This worldspace and load order's cache folder
		uint64_t generation = 0;               ///< Bumped by Clear; the worker drops results from older generations
		std::vector<std::jthread> workers;
		/** @brief 5i: a tile's last provisional build; its settled job takes it (flag 16 off) when the inputs hash the same. */
		struct Provisional
		{
			uint64_t key, generation, hash;
			std::vector<float> texels;
		};
		std::deque<Provisional> provisional;  ///< At most PROVISIONAL_KEPT, oldest first
		std::jthread trimmer;                 ///< 5g: TrimCache, once a session
		/** @brief TEMP 5g8: seconds since enteredAt of each load milestone (-1 not yet), and the workers' counts. 5k5: counted only
		 * while Update runs (a gap over RUN_GAP seconds is the game's, not ours); reused (5i7) and empty (5k5) builds. */
		struct LoadTiming
		{
			double under = -1.0, reach = -1.0, firstFinal = -1.0, reachFinal = -1.0, statics = -1.0;
			bool logged = false;
			double running = 0.0;
			std::chrono::steady_clock::time_point last{};
		} timing;
		std::atomic<uint32_t> timedBuilds{ 0 }, timedCacheHits{ 0 }, timedReused{ 0 }, timedEmpty{ 0 };
		std::atomic<uint64_t> timedBuildMicros{ 0 };
	};
}
