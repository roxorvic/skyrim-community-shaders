#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so tests/FluidField can run the solver on a WARP device.

#include "ReachDischarge.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstdint>
#include <functional>
#include <span>

namespace FluidFieldSim
{
	/** @brief Placement and length of one simulation step. */
	struct StepParams
	{
		std::int32_t gridMin[2]{};  ///< World cell of logical texel (0, 0)
		float cellSize = 16.0f;     ///< World units per texel
		float deltaTime = 0.0f;     ///< Seconds to simulate
	};

	/** @brief Water emitter, matching `Emitter` in WaterForcesCS.hlsl: the wind `Emitter`'s layout, first pad as depth rate. */
	struct WaterEmitter
	{
		float position[2];  ///< Logical texel coordinates (texel centres at +0.5)
		float radius;       ///< Gaussian falloff radius in texels
		float depthRate;    ///< World units per second added to depth at the centre
		float velocity[2];  ///< Velocity the water near the emitter is pulled toward
		float pad1[2];      ///< Waterfalls (D22): a marker (above zero) and foam rate; zero otherwise
	};
	static_assert(sizeof(WaterEmitter) == 32);

	/** @brief A falls' landing (it pours water in) or brink (the water leaves over it), matching `FallCurrent` in WaterForcesCS.hlsl. */
	struct WaterFallCurrent
	{
		float position[2];   ///< World units
		float direction[2];  ///< The falls' horizontal direction (unit length), or zero
		float halfWidth;     ///< World units, across its direction
		float strength;      ///< Scales a landing's pour: the falls' size and the Falls Push setting
		float level;         ///< Its water's surface height: other water is left alone
		float kind;          ///< Above zero a landing: the horizontal speed its water arrives at, in hundreds of world units a second; -1 a brink
	};
	static_assert(sizeof(WaterFallCurrent) == 32);

	/** @brief Per WaterFallCurrent (A2/A4), matching `FallLink` in WaterFalls.hlsli. */
	struct WaterFallLink
	{
		std::int32_t feeds = -1;  ///< Its group's counter (a brink entry); -1 a landing without one (a spring: its discharge), -2 a brink without one (an outflow). -3: not acted on here
		float share = 1.0f;       ///< A landing: its part of its group's counter (and, FALL_BANK, bank). A brink (FALL_BANK): the part of its drain banked for the other level
		std::uint32_t sink = 0;   ///< A landing whose body has no brink (A4)
		std::uint32_t cover = 0;  ///< FALL_BANK: the cells it acts on, FALL_COVER_*
	};
	static_assert(sizeof(WaterFallLink) == 16);

	/** @brief Physical and blending parameters, matching `WaterCB` in WaterCommon.hlsli. */
	struct WaterParams
	{
		float gravity = 687.0f;     ///< 9.81 m/s^2 in Skyrim units (1 unit = 1.428 cm)
		float maxDepth = 300.0f;    ///< Depth used for transport is capped here
		float wetThreshold = 1.0f;  ///< Depth below which a cell is dry
		float current[2]{};         ///< Background current, world units per second
		float edgeWidth = 16.0f;    ///< Texels of the absorbing border; set from the grid size each step
		float edgeRelax = 4.0f;     ///< Per-second pull toward calm vanilla water at the very edge (quadratic ramp inward)
		float damping = 0.2f;       ///< Fraction of velocity lost per second
		/// Unified Water's world flowmap (64 texels per cell, rows from the north); when set, replaces `current` as the relax target
		ID3D11ShaderResourceView* flowmap = nullptr;
		float flowmapCells[2]{};          ///< Flowmap size in cells
		std::int32_t flowmapOffset[2]{};  ///< Added to a cell's coordinates to get its flowmap tile
		float riverSpeed = 0.0f;          ///< World units per second at full flowmap strength
		float foamStrength = 1.0f;        ///< Scales how much foam the flow makes (0: none)
		float foamMax = 1.0f;             ///< Most foam a cell holds (1 is fully white once drawn)
		/// Another level's flow output (foam in z) and placement, seeding foam in cells entering the grid so the near level inherits it
		ID3D11ShaderResourceView* seedFoam = nullptr;
		std::int32_t seedGridMin[2]{};
		std::uint32_t seedRes = 0;
		float seedCellSize = 0.0f;
		/// The falls' landings and brinks: where water comes into the sim and leaves it
		std::span<const WaterFallCurrent> fallCurrents;
		/// Each fall current's discharge, m³/s (WaterForcesCS FallDischarges, under SWE_FALL_Q)
		std::span<const float> fallDischarges;
		/// Each fall current's link (A2/A4), same order; read under SWE_FALL_EXACT
		std::span<const WaterFallLink> fallLinks;
		/// FALL_BANK: the other level's bank (GetFallBankUAV; null without one), the world box (min xy, max xy) of the far cells
		/// the near level covers, and the world units² of a counter unit (a near cell), the same on both levels
		ID3D11UnorderedAccessView* fallBankOut = nullptr;
		float fallCover[4]{};
		float fallUnit = 1.0f;
		float refZ = 0.0f;  ///< World height the surface output's height is stored against (FluidFieldSettings::RefZ)
		/// The still-water noise on the surface handed over (WaterOutputCS): world units at full strength (0: none), the shares
		/// of it on a still and on a lively surface, and the rates (world units per second its depth changes by) between them
		float noiseHeight = 0.0f;
		float noiseStill = 0.4f;
		float noiseLively = 0.1f;
		float noiseStillRate = 1.4f;
		float noiseLivelyRate = 10.5f;
		/// B4.6, read under SWE_RUNTIME_Q: the landscape data's world box (outside it a wall, near its edge the sponge), the
		/// sponge's width (texels) and its per-second pull at the very edge (measured: H1 T7)
		float dataMin[2]{ -1.0e9f, -1.0e9f };
		float dataMax[2]{ 1.0e9f, 1.0e9f };
		float spongeWidth = 16.0f;
		float spongeRelax = 4.0f;
		/// The far level's surface output, which with seedFoam (its flow) is the near level's sponge target (nesting)
		ID3D11ShaderResourceView* nestSurface = nullptr;
		float nestRefZ = 0.0f;    ///< The refZ nestSurface was written against (it is last frame's)
		bool levelWatch = false;  ///< LEVEL_WATCH: the tally also histograms each body's level this sub-step (developer mode)
	};

	/**
	 * @brief Shallow water: depth and staggered velocity, semi-Lagrangian advection, height and velocity from the surface slope
	 * (Bridson & Mueller-Fischer, "Fluid Simulation", SIGGRAPH 2007 course, heightfield chapter).
	 *
	 * Bed and vanilla surface come from a coarse world-aligned map the caller uploads. Owns all its GPU resources.
	 */
	class ShallowWaterSolver
	{
	public:
		static constexpr std::uint32_t MAX_EMITTERS = 96;  // Wakes, splashes and the falls' pushes
		static constexpr std::uint32_t MAX_FALL_CURRENTS = 96;
		static constexpr float NO_WATER = -1.0e8f;       ///< Map surface value meaning "no vanilla water here"
		static constexpr float MAX_FLOW_SPEED = 300.0f;  ///< Fastest the water flows (units/s, about 4.3 m/s): it and the fastest wave size the step
		/// Mirrors SWE_FALL_EXACT (Switches.hlsli), passed to the solver's shaders. Exact falls counters, FallSums as their tally, landing drive in Strength
		static constexpr bool FALL_EXACT = true;
		/// Mirrors SWE_FALL_BANK (Switches.hlsli), passed to the shaders like FALL_EXACT: falls groups share a counter, and banks carry their drain across levels
		static constexpr bool FALL_BANK = true;
		static_assert(FALL_EXACT || !FALL_BANK);
		/// Mirrors SWE_BRINK_RIM (Switches.hlsli), passed to the shaders like FALL_EXACT: the bed bake cuts each brink's crest and a brink drains only its rim
		static constexpr bool BRINK_RIM = true;
		static_assert(FALL_EXACT || !BRINK_RIM);
		/// SWE_BRINK_RIM 2 with BRINK_RIM: a brink's rim is the last body cell per column along the falls, up to CUT_REACH behind its crest
		static constexpr bool BRINK_RIM_LAST = true;
		static_assert(BRINK_RIM || !BRINK_RIM_LAST);
		/// Mirrors SWE_RIM_NOTCH (Switches.hlsli), passed to the shaders: a brink's rim columns stand on a virtual sill for its
		/// measured flow, whose critical depth is the brink's Strength (FluidFieldShallowWater::ReadFallCounters)
		static constexpr bool RIM_NOTCH = true;
		static_assert(BRINK_RIM_LAST || !RIM_NOTCH);
		/// Mirrors SWE_LANDING_WET (Switches.hlsli), passed to the shaders: landings pour only on vanilla-wet cells; FallSums w holds the weight over the whole footprint
		static constexpr bool LANDING_WET = true;
		static_assert(FALL_EXACT || !LANDING_WET);
		/// Mirrors SWE_LANDING_SPLIT (Switches.hlsli), passed to the shaders: a landing across the far level's cover is poured by both levels, by footprint area
		static constexpr bool LANDING_SPLIT = true;
		static_assert(FALL_BANK || !LANDING_SPLIT);
		/// Mirrors SWE_LANDING_WIDTH (Switches.hlsli), passed to the shaders: a landing pours over its sheet's width, not 3x
		static constexpr bool LANDING_WIDTH = true;
		static_assert(FALL_EXACT || !LANDING_WIDTH);
		static constexpr float LANDING_COVER = LANDING_WIDTH ? 1.0f : 9.0f;  ///< WaterFalls.hlsli: a landing's footprint in foot radii²
		/// Mirrors SWE_LANDING_WAVES (Switches.hlsli), passed to the shaders: a landing's pour weights travel with the sim's time, so FallSums is redone every sub-step
		static constexpr bool LANDING_WAVES = true;
		static_assert(FALL_EXACT || !LANDING_WAVES);
		/// Mirrors SWE_LEVEL_WATCH (Switches.hlsli), passed to the shaders: with WaterParams::levelWatch FallSums histograms each falls entry's body by its surface over vanilla's level
		static constexpr bool LEVEL_WATCH = true;
		static_assert(FALL_BANK || !LEVEL_WATCH);
		static constexpr std::uint32_t LEVEL_BINS = 16;  ///< Bins of LEVEL_BIN u, bin LEVEL_ZERO from 0 up; the first and last take all beyond
		static constexpr float LEVEL_BIN = 16.0f;
		static constexpr std::uint32_t LEVEL_ZERO = 4;
		static_assert(MAX_FALL_CURRENTS == 96);  // LEVEL_HIST in Switches.hlsli
		/// Mirrors SWE_FILM_SOAK (WaterForcesCS), passed to the shaders like FALL_EXACT: Forces keeps a link distance per cell, and water on a bank cut off from vanilla's or settled soaks away
		static constexpr bool FILM_SOAK = true;
		static constexpr std::uint32_t FALL_COVER_ALL = 0;  ///< WaterFallLink::cover (WaterFalls.hlsli FallCovers)
		static constexpr std::uint32_t FALL_COVER_INSIDE = 1;
		static constexpr std::uint32_t FALL_COVER_OUTSIDE = 2;
		static constexpr float FALL_SCALE = 256.0f;      ///< WaterFalls.hlsli: counter units per u³ (FALL_BANK: per fallUnit u³)
		static constexpr std::int32_t FALL_SPRING = -1;  ///< WaterFallLink::feeds values (WaterFalls.hlsli)
		static constexpr std::int32_t FALL_OUTFLOW = -2;
		static constexpr std::int32_t FALL_NOT_OWNED = -3;

		/** @brief The falls' counters as read back (A2): drained in the last sub-step, in the one before (what the last poured), and the FallSums tally (landing weight sum, body wet cells, of them in the sponge, LANDING_WET: weight sum over the whole footprint) per entry. */
		struct FallReadback
		{
			std::array<std::uint32_t, MAX_FALL_CURRENTS> drained{};
			std::array<std::uint32_t, MAX_FALL_CURRENTS> before{};
			std::array<std::uint32_t, 4 * MAX_FALL_CURRENTS> tally{};
			std::array<std::uint32_t, MAX_FALL_CURRENTS> taken{};                   ///< FALL_BANK: what the last sub-step took from this level's bank
			std::array<std::uint32_t, LEVEL_BINS * MAX_FALL_CURRENTS> levelHist{};  ///< LEVEL_WATCH: per entry the cells of its body per level bin
		};

		using NameFn = std::function<void(ID3D11DeviceChild*, const char*)>;
		using CompileFn = std::function<ID3D11ComputeShader*(const wchar_t* fileName)>;

		/** @brief Creates the state, output, map and obstacle textures. Releases any previous ones first. */
		void CreateResources(ID3D11Device* device, std::uint32_t resolution, std::uint32_t mapResolution, std::uint32_t obstacleResolution, const NameFn& name);
		bool CompileShaders(const CompileFn& compile);
		void ReleaseShaders();
		/** @brief Records the SRV slots a compiled shader declares (reflection, once), which every dispatch checks. */
		static void RecordDeclaredSRVs(ID3D11ComputeShader* shader, ID3DBlob* blob);
		/** @brief Dispatches so far with a declared SRV slot unbound (each logged as an error, rate-limited). */
		static std::uint64_t GetNullSRVDispatches();
		void ReleaseResources();

		bool HasResources() const { return resolution != 0; }
		bool HasShaders() const;
		std::uint32_t GetResolution() const { return resolution; }
		std::uint32_t GetMapResolution() const { return mapResolution; }
		std::uint32_t GetObstacleResolution() const { return obstacleResolution; }

		/** @brief Uploads mapResolution^2 (bed, surface) pairs, toroidal: lattice point (x, y) at texel (x mod res, y mod res). */
		void UploadMap(ID3D11DeviceContext* context, std::span<const float> bedAndSurface, float mapSpacing);
		bool HasMap() const { return mapUploaded; }
		/** @brief A station map was uploaded since the last reset. */
		bool HasReaches() const { return reachesUploaded; }

		/**
		 * @brief Uploads the river network (ReachDischarge): the station of every map texel (mapResolution², as
		 * ReachDischarge::Index gives it), the reaches and the stations. Read by the reach passes and, under SWE_RUNTIME_Q,
		 * by the forces pass. An empty stationIndex keeps the uploaded one (only the discharges changed).
		 */
		void UploadReaches(ID3D11DeviceContext* context, std::span<const std::uint16_t> stationIndex, std::span<const WaterReach> reaches, std::span<const WaterStation> stations);

		/**
		 * @brief Writes a size x size block of fine bed detail (height, fine x, fine y, kind), rows south to north, from fine
		 * point (originX, originY). The origin must be a multiple of size and size must divide the resolution, so it never wraps.
		 */
		void UploadObstacleBlock(ID3D11DeviceContext* context, std::int32_t originX, std::int32_t originY, std::uint32_t size, const float* texels, float spacing);
		/** @brief Erases all fine detail. Needed once after creation or a reset before blocks are uploaded. */
		void ClearObstacles(ID3D11DeviceContext* context);
		bool ObstaclesNeedClear() const { return obstaclesNeedClear; }

		/** @brief Forgets all state and the map; after the next upload, the first step starts every cell from vanilla water. */
		void Reset();

		/**
		 * @brief Runs one sub-step: forces, advection, height and velocity.
		 * @param grid Grid placement and sub-step length.
		 * @param wrap Called as `wrap(passName, runPass)` around each pass, for profiling zones.
		 */
		template <class Wrap>
		void Step(ID3D11DeviceContext* context, const StepParams& grid, const WaterParams& params, std::span<const WaterEmitter> emitters, Wrap&& wrap)
		{
			BeginStep(context, grid, params, emitters);
			wrap("Water Bed Bake", [&] { BedBake(context); });
			wrap("Water Fall Sums", [&] { FallSums(context); });
			wrap("Water Forces", [&] { Forces(context); });
			wrap("Water Advect", [&] { Advect(context); });
			wrap("Water Height", [&] { Height(context); });
			wrap("Water Velocity", [&] { Velocity(context); });
			wrap("Water Foam", [&] { Foam(context); });
			EndStep(context);
		}

		/**
		 * @brief The reach passes (WaterReachSumCS, WaterReachSolveCS, WaterReachSmoothCS): each station's conveyance K_s
		 * on this level's bed under vanilla's level and its energy slope S_f = (Q/K_s)², into ReachState. Run once a frame
		 * before the first Step; uses the last step's placement, which the cell map was written with. Does nothing before
		 * the first step or UploadReaches, or if the reach shaders failed to compile.
		 */
		void Reach(ID3D11DeviceContext* context);
		/** @brief The next Step starts every cell afresh (vanilla level, the reach model's uniform flow), as after Reset, but keeps the map, reaches and cell map. */
		void Reseed() { historyValid = false; }
		/** @brief The bed lattice was written on the GPU (BedCapture): the next Step bakes the cells' bed again. */
		void BedChanged() { bedBakeDirty = true; }

		/**
		 * @brief R6 two-way nesting (WaterRestrictCS): this coarser level's water on the cells a_fine covers, clear of
		 * a_fineMargin fine cells from its edge, becomes a_fine's (volume-exact). Both must have stepped; the lattices share
		 * the world origin and a_ratio fine cells make one of this level's. Does nothing if the shader failed to compile.
		 */
		void Restrict(ID3D11DeviceContext* context, const ShallowWaterSolver& a_fine, std::uint32_t a_ratio, std::uint32_t a_fineMargin);
		/** @brief Writes the surface and flow outputs from the latest state. */
		bool WriteOutputs(ID3D11DeviceContext* context);

		/** @brief (slope x, slope y, height above vanilla, coverage) per texel, in storage order. */
		ID3D11ShaderResourceView* GetSurfaceSRV() const { return surface.srv.get(); }
		ID3D11Texture2D* GetSurfaceTexture() const { return surface.texture.get(); }
		/** @brief Cell-centred velocity (xy) and foam (z, 0 to about 1.5) per texel, in storage order. */
		ID3D11ShaderResourceView* GetFlowSRV() const { return flow.srv.get(); }
		/** @brief The bed lattice (WaterCommon.hlsli ObstacleMap). */
		ID3D11ShaderResourceView* GetBedSRV() const { return obstacles.srv.get(); }
		/** @brief The coarse water map (WaterCommon.hlsli WaterMap): bed, vanilla surface, flow scale. */
		ID3D11ShaderResourceView* GetMapSRV() const { return map.srv.get(); }
		/** @brief The bed lattice for a GPU producer (BedCapture): cleared first if a reset asked for it; a_spacing goes to its constants. */
		ID3D11UnorderedAccessView* GetObstacleUAV(ID3D11DeviceContext* context, float a_spacing);
		/** @brief FALL_BANK: this level's bank, which the other level's brinks add to (WaterParams::fallBankOut). */
		ID3D11UnorderedAccessView* GetFallBankUAV() const { return fallCounterUAV[FALL_BANK_IN].get(); }
		/** @brief The falls' landings and brinks as last stepped (WaterFallCurrent). */
		ID3D11ShaderResourceView* GetFallCurrentSRV() const { return fallCurrentSRV.get(); }
		/** @brief Copies the falls' counters and tally for ReadFalls (once a frame, after the sub-steps; FALL_EXACT). */
		void QueueFallReadback(ID3D11DeviceContext* context);
		/** @brief The oldest queued copy that is ready, without waiting; false if none. */
		bool ReadFalls(ID3D11DeviceContext* context, FallReadback& a_out);
		/** @brief The surface output as it was before the last WriteOutputs (motion vectors). */
		ID3D11ShaderResourceView* GetPreviousSurfaceSRV() const { return previousSurface.srv.get(); }

		/** @brief Debug (stalls the GPU): the latest depth, cell map (bed, vanilla depth), velocity (staggered faces) and
		 * surface output, each as a tightly packed array of resolution^2 texels in storage order. False if unavailable. */
		bool ReadState(ID3D11Device* a_device, ID3D11DeviceContext* a_context, std::vector<float>& a_depth, std::vector<float>& a_cellMap,
			std::vector<float>& a_velocity, std::vector<std::uint16_t>& a_surface) const;

	private:
		struct Layer
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		// Matches FluidFieldCB in Common.hlsli
		struct alignas(16) GridConstants
		{
			std::int32_t gridMin[2];
			std::int32_t prevGridMin[2];
			std::uint32_t gridRes;
			float cellSize;
			float deltaTime;
			float velocityDecay;
			std::uint32_t historyValid;
			std::uint32_t emitterCount;
			std::uint32_t pad[2];
		};
		static_assert(sizeof(GridConstants) == 48);

		// Matches WaterCB in WaterCommon.hlsli
		struct alignas(16) WaterConstants
		{
			float gravity;
			float maxDepth;
			float maxSpeed;
			float wetThreshold;
			float current[2];
			std::uint32_t mapRes;
			float mapSpacing;
			float edgeWidth;
			float edgeRelax;
			std::uint32_t obstacleRes;
			float obstacleSpacing;
			float riverSpeed;
			std::uint32_t flowmapEnabled;
			float flowmapCells[2];
			std::int32_t flowmapOffset[2];
			float simTime;
			float foamStrength;
			float foamMax;
			std::int32_t seedGridMin[2];
			std::uint32_t seedRes;
			float seedCellSize;
			std::uint32_t fallCurrentCount;
			float refZ;
			float noiseHeight;
			float noiseStill;
			float noiseLively;
			float noiseStillRate;
			float noiseLivelyRate;
			float dataMin[2];
			float dataMax[2];
			std::uint32_t reachCount;
			float nestEnabled;
			float spongeWidth;
			float spongeRelax;
			float fallCover[4];
			float fallUnit;
			float fallPad[3];
		};
		static_assert(sizeof(WaterConstants) == 192);
		// Matches RestrictCB in WaterRestrictCS.hlsl
		struct alignas(16) RestrictConstants
		{
			std::int32_t fineGridMin[2];
			std::uint32_t fineRes;
			std::uint32_t ratio;
			std::int32_t coarseGridMin[2];
			std::uint32_t coarseRes;
			std::uint32_t fineMargin;
		};
		static_assert(sizeof(RestrictConstants) == 32);

		static Layer CreateNoise(ID3D11Device* device, std::uint32_t a_seed, const NameFn& name, const char* label);
		static Layer CreateLayer(ID3D11Device* device, std::uint32_t resolution, DXGI_FORMAT format, const NameFn& name, const char* label, bool unordered = true);
		static void UpdateBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, const void* data, std::size_t size);

		void BeginStep(ID3D11DeviceContext* context, const StepParams& grid, const WaterParams& params, std::span<const WaterEmitter> emitters);
		void EndStep(ID3D11DeviceContext* context);
		void BedBake(ID3D11DeviceContext* context);
		void FallSums(ID3D11DeviceContext* context);
		void Forces(ID3D11DeviceContext* context);
		void Advect(ID3D11DeviceContext* context);
		void Height(ID3D11DeviceContext* context);
		void Velocity(ID3D11DeviceContext* context);
		void Foam(ID3D11DeviceContext* context);

		/** @brief Binds the SRVs the passes share (the map, reaches, falls, nest...), for the step's passes and the output's. */
		void BindShared(ID3D11DeviceContext* context);
		/** @brief Binds SRVs t0..t3 (plus the map at t4) and up to three UAVs, then dispatches over the whole grid. */
		void Dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, std::span<ID3D11ShaderResourceView* const> srvs, std::span<ID3D11UnorderedAccessView* const> uavs);

		std::uint32_t resolution = 0;
		ID3D11ShaderResourceView* seedFoamSRV = nullptr;     ///< This step's seed foam (not owned; blank without)
		ID3D11ShaderResourceView* nestSurfaceSRV = nullptr;  ///< This step's WaterParams::nestSurface (not owned; blank without)
		ID3D11ShaderResourceView* flowmapSRV = nullptr;      ///< This step's WaterParams::flowmap (not owned; blank without)
		std::uint32_t mapResolution = 0;
		float mapSpacing = 64.0f;
		bool mapUploaded = false;
		std::uint32_t obstacleResolution = 0;
		float obstacleSpacing = 16.0f;
		bool obstaclesNeedClear = true;

		std::array<Layer, 2> depth;     // Ping-pong, `current` holds the latest
		std::array<Layer, 2> velocity;  // Ping-pong, `current` holds the latest
		std::array<Layer, 2> cellMap;   // Ping-pong: the forces pass compares the new bed with the previous one
		std::array<Layer, 2> foam;      // Ping-pong, `currentFoam` holds the latest
		Layer surface;
		Layer previousSurface;
		Layer flow;
		Layer noise[2];  ///< The slow-water noise's big and small tile, made once (CreateNoise)
		Layer blank;     ///< One zero texel, bound where a step has no flowmap or far level, so no declared SRV is null
		Layer map;
		Layer obstacles;
		Layer planeMap;                 ///< Station per map texel (FluidField/Reach.hlsli PlaneMap)
		Layer bedBake;                  ///< WaterBedBakeCS: per cell bed, map bed, vanilla surface, body level
		Layer brinkRim;                 ///< BRINK_RIM, WaterBedBakeCS: per cell its rim brink's slot + 1
		std::array<Layer, 2> filmLink;  ///< FILM_SOAK: per cell its link distance, ping-pong with cellMap
		bool bedBakeDirty = true;
		std::vector<WaterFallCurrent> bakedBrinks;  ///< BRINK_RIM: the brinks the bake cut (landings zeroed)
		std::int32_t bedBakeGridMin[2]{};
		bool reachesUploaded = false;
		std::uint32_t reachCount = 0;
		std::uint32_t currentDepth = 0;
		std::uint32_t currentVelocity = 0;
		std::uint32_t currentCellMap = 0;
		std::uint32_t currentFoam = 0;

		winrt::com_ptr<ID3D11Buffer> gridConstants;
		winrt::com_ptr<ID3D11Buffer> waterConstants;
		winrt::com_ptr<ID3D11Buffer> restrictConstants;
		winrt::com_ptr<ID3D11Buffer> emitterBuffer;
		winrt::com_ptr<ID3D11ShaderResourceView> emitterSRV;
		winrt::com_ptr<ID3D11Buffer> fallCurrentBuffer;
		winrt::com_ptr<ID3D11ShaderResourceView> fallCurrentSRV;
		winrt::com_ptr<ID3D11Buffer> fallDischargeBuffer;  ///< float × MAX_FALL_CURRENTS
		winrt::com_ptr<ID3D11ShaderResourceView> fallDischargeSRV;
		std::uint32_t stepFallCurrents = 0;          ///< Falls entries of the step in progress
		winrt::com_ptr<ID3D11Buffer> fallSumBuffer;  ///< float2 × MAX_FALL_CURRENTS (WaterFallSumsCS)
		winrt::com_ptr<ID3D11ShaderResourceView> fallSumSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> fallSumUAV;
		bool fallSumsDirty = true;                      ///< FALL_EXACT: the tally's weights need summing (bake, currents or links changed)
		bool fallWatch = false;                         ///< LEVEL_WATCH: the tally runs every sub-step for the level histograms
		bool fallSink = false;                          ///< FALL_EXACT: a landing may sink (A4), so the tally runs every sub-step
		std::vector<WaterFallCurrent> fallSumCurrents;  ///< The currents and links the tally was summed for
		std::vector<WaterFallLink> fallSumLinks;
		std::array<float, 4> fallSumCover{};          ///< And the cover box (FALL_BANK)
		winrt::com_ptr<ID3D11Buffer> fallLinkBuffer;  ///< WaterFallLink × MAX_FALL_CURRENTS
		winrt::com_ptr<ID3D11ShaderResourceView> fallLinkSRV;
		/// The falls' counters (uint × MAX_FALL_CURRENTS): Forces adds to one and the landings pour the other, swapped each sub-step;
		/// then (FALL_BANK) this level's bank, and what Forces took from it for the sub-step
		static constexpr std::size_t FALL_BANK_IN = 2;
		static constexpr std::size_t FALL_TAKEN = 3;
		std::array<winrt::com_ptr<ID3D11Buffer>, 4> fallCounterBuffer;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 4> fallCounterSRV;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 4> fallCounterUAV;
		ID3D11UnorderedAccessView* fallBankOut = nullptr;  ///< This step's WaterParams::fallBankOut (not owned)
		std::uint32_t drainedCounter = 0;                  ///< The counter the last Forces added to
		bool fallCountersNeedClear = true;
		std::array<winrt::com_ptr<ID3D11Buffer>, 3> fallStaging;  ///< FallReadback copies in flight
		std::uint32_t fallStagingWrite = 0;
		std::uint32_t fallStagingRead = 0;
		winrt::com_ptr<ID3D11Buffer> reachBuffer;  ///< WaterReach × MAX_REACHES
		winrt::com_ptr<ID3D11ShaderResourceView> reachSRV;
		winrt::com_ptr<ID3D11Buffer> stationBuffer;  ///< WaterStation × MAX_STATIONS
		winrt::com_ptr<ID3D11ShaderResourceView> stationSRV;
		winrt::com_ptr<ID3D11Buffer> reachSumBuffer;  ///< (Σ h^{5/3}, count) per station, then per link (WaterReachSumCS)
		winrt::com_ptr<ID3D11UnorderedAccessView> reachSumUAV;
		winrt::com_ptr<ID3D11Buffer> reachStateBuffer;  ///< float4 per station (WaterReachSolveCS)
		winrt::com_ptr<ID3D11ShaderResourceView> reachStateSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> reachStateUAV;
		winrt::com_ptr<ID3D11Buffer> stationLogSlopeBuffer;  ///< ln S per station, between the solve and smooth passes
		winrt::com_ptr<ID3D11UnorderedAccessView> stationLogSlopeUAV;

		winrt::com_ptr<ID3D11ComputeShader> bedBakeCS;
		winrt::com_ptr<ID3D11ComputeShader> fallSumsCS;
		winrt::com_ptr<ID3D11ComputeShader> forcesCS;
		winrt::com_ptr<ID3D11ComputeShader> advectCS;
		winrt::com_ptr<ID3D11ComputeShader> heightCS;
		winrt::com_ptr<ID3D11ComputeShader> velocityCS;
		winrt::com_ptr<ID3D11ComputeShader> outputCS;
		winrt::com_ptr<ID3D11ComputeShader> foamCS;
		winrt::com_ptr<ID3D11ComputeShader> reachSumCS;  ///< Optional: Reach() is skipped without the three
		winrt::com_ptr<ID3D11ComputeShader> reachSolveCS;
		winrt::com_ptr<ID3D11ComputeShader> reachSmoothCS;
		winrt::com_ptr<ID3D11ComputeShader> restrictCS;  ///< Optional: Restrict() is skipped without it

		std::int32_t prevGridMin[2]{};
		float simTime = 0.0f;  ///< Seconds simulated since the last reset
		bool historyValid = false;
		bool stepped = false;  ///< A step ran since the last reset, so b0/b1 hold a valid placement
	};
}
