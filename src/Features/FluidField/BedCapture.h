#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace FluidFieldSim
{
	class WaterSurfaces;

	/**
	 * @brief The near level's bed lattice from a top-down capture of the loaded landscape and static, collidable meshes,
	 * clipped at the local vanilla level plus CLIP_MARGIN (BedCapture.hlsli). Tiles are captured nearest first, a few per
	 * frame, and only again when what lies on them changes. Render thread (Prepass).
	 */
	class BedCapture
	{
	public:
		static constexpr int32_t TILE = 128;        ///< Lattice points a tile side; divides every bed resolution
		static constexpr uint32_t SUPERSAMPLE = 3;  ///< Samples a side per lattice point (BedResolveCS holds 9)
		static constexpr uint32_t MAX_TILES_PER_FRAME = 8;
		static constexpr uint32_t LOAD_TILES_PER_FRAME = 16;  ///< While under half the window is captured
		static constexpr double TIME_BUDGET_MS = 0.4;         ///< CPU a frame's captures may start in; at least one tile is always taken
		static constexpr float LEAD_SECONDS = 0.5f;           ///< Tiles are taken nearest first to where the player will be this far ahead
		static constexpr float MAX_LEAD_TILES = 1.5f;
		static constexpr float CLIP_MARGIN = 32.0f;           ///< Over vanilla: a solid reaching the clip is a wall (kind 3) at any level
		static constexpr float REFS_TIMEOUT_SECONDS = 2.0f;   ///< Longest a cell's queued references hold its tiles back
		static constexpr uint32_t ROUND_ROBIN_INTERVAL = 15;  ///< Frames between walks of one more cell's references, for any the first walk missed
		static constexpr uint32_t FEEDBACK_RING = 16;         ///< Tiles whose counts are in flight to the CPU
		static constexpr uint32_t FEEDBACK_LATENCY = 2;       ///< Frames before a count is read, so the read does not stall
		static constexpr float UNKNOWN_RETRY_SHARE = 0.02f;   ///< Of the wet lattice points: more left unknown recaptures the tile
		static constexpr uint32_t MAX_RETRIES = 4;
		static constexpr float RETRY_DELAY_SECONDS[MAX_RETRIES]{ 0.25f, 1.0f, 4.0f, 4.0f };
		static_assert(SUPERSAMPLE * SUPERSAMPLE <= 9);

		struct Inputs
		{
			ID3D11ShaderResourceView* waterMap = nullptr;
			uint32_t mapRes = 0;
			float mapSpacing = 0.0f;
			uint64_t mapVersion = 0;           ///< Inputs of the uploaded water map: a change recaptures every tile
			uint64_t mapLandscapeVersion = 0;  ///< LandscapeCache version the uploaded map was built from
			uint64_t landscapeVersion = 0;     ///< Its current version: tiles wait until the two match
			uint32_t obstacleRes = 0;
			float spacing = 0.0f;  ///< World units between lattice points
			float playerX = 0.0f, playerY = 0.0f;
			bool meshes = true;  ///< Settings::MeshCutObstacles: false draws the landscape only
		};

		struct Box
		{
			float minX, minY, maxX, maxY;
			bool operator==(const Box&) const = default;
		};

		/** @brief Pure filters, separate so they can be checked at compile time. */
		struct GeometryTraits
		{
			bool lighting, triShape, buffers, skinned, alpha, twoSided, tree, lod, decal;
		};
		static constexpr bool IsBedGeometry(const GeometryTraits& t)
		{
			return t.lighting && t.triShape && t.buffers && !t.skinned && !t.alpha && !t.twoSided && !t.tree && !t.lod && !t.decal;
		}
		static constexpr bool IsBedLayer(RE::COL_LAYER a_layer)
		{
			return a_layer == RE::COL_LAYER::kStatic || a_layer == RE::COL_LAYER::kGround || a_layer == RE::COL_LAYER::kTerrain;
		}

		/**
		 * @brief Polls cells, then captures and resolves pending tiles into a_obstacles.
		 * @return False when the capture cannot run (shaders failed): the caller falls back to MeshCut.
		 */
		bool Update(ID3D11DeviceContext* a_context, ID3D11UnorderedAccessView* a_obstacles, const WaterSurfaces& a_water, const Inputs& a_in);
		/** @brief Every tile is captured again (the obstacle texture was cleared, a load, the switch). */
		void Invalidate();
		/** @brief Tiles resolved into the lattice so far: a change means the bed was rewritten. */
		uint64_t GetResolves() const { return resolves; }
		void Release();
		void ReleaseShaders();
		/** @brief Debug: tile counts, the last draw's shapes and the tiles' unknown counts. */
		void LogState() const;
		/** @brief Debug: the state of the tile under a world position (pending, done, or outside the window). */
		void LogTile(float a_worldX, float a_worldY) const;

	private:
		struct Shape
		{
			RE::BSGeometry* geometry;  ///< This frame only
			Box box;
			bool mesh;
		};
		struct Tile
		{
			int32_t x, y;
		};
		enum class TileStatus : uint8_t
		{
			Done,
			Retry  ///< Too many wet lattice points came back unknown: captured again once retryAt has passed
		};
		/** @brief A tile captured from the current inputs; a tile without one is pending or outside the window. */
		struct TileState
		{
			uint32_t capturedFrame = 0;
			uint32_t draws = 0;
			uint32_t wet = 0, unknown = 0;  ///< Lattice points with water and of them unknown, once measured
			bool measured = false;
			TileStatus status = TileStatus::Done;
			uint32_t retries = 0;  ///< At MAX_RETRIES the tile stays as it is until something recaptures it
			std::chrono::steady_clock::time_point retryAt{};
		};
		/** @brief One tile's counts copied to a staging buffer, read FEEDBACK_LATENCY frames later. */
		struct FeedbackSlot
		{
			winrt::com_ptr<ID3D11Buffer> staging;
			uint64_t key = 0;
			uint32_t frame = 0;
			bool used = false;
		};
		/** @brief A loaded-grid cell (or the interior cell) as the readiness poll last saw it. */
		struct CellInfo
		{
			Box box{};
			bool ready = false;
			const char* wait = nullptr;        ///< Why not ready
			uint64_t stamp = 0;                ///< 0 until ready; changes when its landscape does
			const void* loadedData = nullptr;  ///< LOADED_CELL_DATA seen when it became ready
			std::chrono::steady_clock::time_point attachedSince{};
			bool walked = false;  ///< Its references are in cellRefs
		};
		/** @brief A qualifying reference: static, over water, with bed collision, and its 3D when found. */
		struct RefEntry
		{
			uint32_t formID;
			RE::ObjectRefHandle handle;
			const RE::NiAVObject* root;  ///< Compared with the reference's current 3D; a mismatch means it was replaced
			Box box;
		};
		/** @brief Why AddShape left geometry out, for the capture that last collected shapes. */
		struct SkipCounts
		{
			uint32_t noRenderer = 0, noBuffers = 0, filtered = 0;
		};

		bool EnsureResources(ID3D11Device* a_device);
		/** @brief Polls the loaded cells' readiness each frame and queues the tiles under a cell whose landscape changed. */
		void RefreshCells(const WaterSurfaces& a_water);
		/** @brief Why a tile cannot be captured yet, or null when it can. */
		const char* WaitReason(const Tile& a_tile) const;
		/** @brief Collects a cell's qualifying references, queueing the tiles under any that arrived, left or moved. */
		void WalkCell(RE::TESObjectCELL* a_cell, uint64_t a_key, const WaterSurfaces& a_water);
		/** @brief Forgets a cell's references and queues the tiles under them. */
		void DropCellRefs(uint64_t a_key);
		/** @brief This frame's shapes from refs and cells. */
		void CollectShapes(bool a_meshes);
		/** @brief a_landBox: a landscape quadrant, taken with that box and only the drawability checks. */
		void AddShape(RE::BSGeometry* a_geometry, bool a_mesh, const Box* a_landBox = nullptr);
		void QueueWindow(int32_t a_tileX, int32_t a_tileY);
		void QueueBox(const Box& a_box);
		void SortPending();
		/** @brief Takes the counts that have arrived and schedules tiles with too many unknown points for another capture. */
		void ReadFeedback(ID3D11DeviceContext* a_context);
		/** @brief Queues the tiles whose retry delay has passed. */
		void QueueRetries();
		/** @brief Whether every cell under a tile is ready and the water map was built from the current landscape. */
		bool TileReady(const Tile& a_tile) const;
		bool InWindow(int32_t a_x, int32_t a_y) const;
		ID3D11InputLayout* GetLayout(ID3D11Device* a_device, uint32_t a_positionOffset);
		bool CaptureTile(ID3D11DeviceContext* a_context, Tile a_tile, ID3D11UnorderedAccessView* a_obstacles, const Inputs& a_in);

		static uint64_t TileKey(int32_t a_x, int32_t a_y) { return (static_cast<uint64_t>(static_cast<uint32_t>(a_x)) << 32) | static_cast<uint32_t>(a_y); }

		std::unordered_map<uint64_t, std::vector<RefEntry>> cellRefs;  ///< By cell key; the worldspace's persistent cell under PERSISTENT_KEY
		const void* seededWorldspace = nullptr;                        ///< Worldspace whose persistent cell was walked
		uint32_t roundRobin = 0;
		std::unordered_map<uint64_t, CellInfo> cells;  ///< Loaded-grid cells by packed coordinates; the interior cell under INTERIOR_KEY
		std::vector<Tile> waiting;                     ///< Pending tiles whose cells are not ready, rechecked every frame
		bool mapCurrent = false;                       ///< The uploaded map was built from the current landscape
		std::vector<Shape> shapes;
		std::unordered_map<uint64_t, TileState> tiles;  ///< Tiles of the current window done from the current inputs
		SkipCounts skips;
		uint32_t frame = 0;
		float focus[2]{};  ///< Where tiles are prioritised around, in tile units
		float lastPlayer[2]{};
		std::chrono::steady_clock::time_point lastPlayerTime{};
		std::array<FeedbackSlot, FEEDBACK_RING> feedback;
		uint32_t feedbackNext = 0;
		std::vector<Tile> pending;  ///< Farthest first (taken from the back)
		int32_t windowTile[2]{ INT32_MIN, INT32_MIN };
		int32_t perSide = 0;
		float tileWorld = 0.0f;
		uint64_t mapVersion = 0;
		uint64_t resolves = 0;
		bool meshes = true;
		bool failed = false;
		uint32_t lastDraws = 0;
		Tile lastTile{ 0, 0 };

		winrt::com_ptr<ID3D11Texture2D> belowTexture, aboveTexture;
		winrt::com_ptr<ID3D11UnorderedAccessView> belowUAV, aboveUAV;
		winrt::com_ptr<ID3D11Texture2D> belowHiTexture, aboveHiTexture, landTexture;  ///< R9: keys round the upper plane, landscape key
		winrt::com_ptr<ID3D11UnorderedAccessView> belowHiUAV, aboveHiUAV, landUAV;
		winrt::com_ptr<ID3D11Buffer> drawCB, tileCB, feedbackBuffer;
		winrt::com_ptr<ID3D11UnorderedAccessView> feedbackUAV;
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> pixelShader;
		winrt::com_ptr<ID3D11ComputeShader> resolveShader;
		winrt::com_ptr<ID3DBlob> vertexBlob;
		winrt::com_ptr<ID3D11RasterizerState> rasterizer;
		winrt::com_ptr<ID3D11DepthStencilState> depthOff;
		std::unordered_map<uint32_t, winrt::com_ptr<ID3D11InputLayout>> layouts;  ///< By position offset
	};

	// The filter's self-check: a wrong filter fails the build
	static_assert(BedCapture::IsBedGeometry({ true, true, true, false, false, false, false, false, false }));    // a rock
	static_assert(!BedCapture::IsBedGeometry({ true, true, true, false, true, false, false, false, false }));    // alpha-tested card
	static_assert(!BedCapture::IsBedGeometry({ true, true, true, false, false, true, false, false, false }));    // two-sided
	static_assert(!BedCapture::IsBedGeometry({ true, true, true, false, false, false, true, false, false }));    // tree
	static_assert(!BedCapture::IsBedGeometry({ false, true, true, false, false, false, false, false, false }));  // effect shader
	static_assert(BedCapture::IsBedLayer(RE::COL_LAYER::kStatic) && !BedCapture::IsBedLayer(RE::COL_LAYER::kTrees) &&
				  !BedCapture::IsBedLayer(RE::COL_LAYER::kClutter) && !BedCapture::IsBedLayer(RE::COL_LAYER::kUnidentified));
}
