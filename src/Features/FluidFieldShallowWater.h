#pragma once

#include "Feature.h"
#include "FluidField/BedCapture.h"
#include "FluidField/MeshCut.h"
#include "FluidField/ReachDischarge.h"
#include "FluidField/ShallowWaterSolver.h"
#include "FluidField/VanillaFoam.h"
#include "FluidField/WakeSources.h"
#include "FluidField/WaterMapBuilder.h"
#include "FluidField/WaterParticles.h"
#include "FluidField/WaterfallSources.h"
#include <atomic>
#include <mutex>
#include <optional>

namespace FluidFieldSim
{
	class LandscapeCache;
}

/**
 * @brief Shallow Water: a shallow-water simulation on the rivers around the player, shown on PBR Water's water.
 *
 * A near level with obstacles, bed detail and wakes, and a coarser far level around it. Defines FLUID_FIELD for the
 * water shader and PBR Water's compute shaders, which read the outputs through
 * SharedData::fluidFieldSettings and t56-t59.
 */
struct FluidFieldShallowWater : Feature
{
	virtual inline std::string GetName() override { return "Shallow Water"; }
	virtual std::string GetDisplayName() override { return T("feature.fluid_field_shallow_water.name", "Shallow Water"); }
	virtual inline std::string GetShortName() override { return "FluidFieldShallowWater"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief The UI summary panel's description and key features. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.fluid_field_shallow_water.description", "Simulates the water of rivers and streams around the player."),
			{ T("feature.fluid_field_shallow_water.key_feature_1", "Currents that follow the river and flow around rocks and pillars"),
				T("feature.fluid_field_shallow_water.key_feature_2", "Wakes and splashes from actors moving through the water"),
				T("feature.fluid_field_shallow_water.key_feature_3", "Foam that gathers at obstacles and rapids and drifts with the flow") } };
	}

	struct Settings
	{
		bool Enabled = true;
		float RiverSpeed = 255.0f;       ///< River current at full flowmap strength, world units per second (0: still water)
		float WaveDamping = 0.3f;        ///< Fraction of the water's speed lost per second, as an exponential rate
		float NoiseHeight = 10.0f;       ///< cm the still-water noise would stand at full strength (0: none)
		float NoiseStill = 0.4f;         ///< Share of it where the surface stands still...
		float NoiseLively = 0.1f;        ///< ...and where it is lively
		float NoiseStillRate = 2.0f;     ///< cm/s the water's level changes by, at or under which the surface counts as still
		float NoiseLivelyRate = 15.0f;   ///< cm/s at or over which it counts as lively
		bool Particles = true;           ///< Water particles round the camera: fine ripples, and sheets of water over rocks the cells are too coarse for
		float RippleHeight = 1.5f;       ///< cm a particle's ripple stands at full strength
		float FoamStrength = 1.0f;       ///< How much foam the flow makes at obstacles, rapids, wakes and splashes (0: none)
		bool ReplaceVanillaFoam = true;  ///< Hide vanilla's placed foam, splash and spray effects where the water is simulated
		float SplashStrength = 1.0f;     ///< How hard actors entering or leaving the water push it
		float FallPush = 1.0f;           ///< How much water the falls pour into the water they land in, and how much they foam it (D22)
		uint WaterResolution = 1024;     ///< Near water texels per side (12 cm cells at the default size: ripples and wakes under a metre need them)
		float WaterSize = 8818.0f;       ///< Near water width in world units (full detail: obstacles, wakes)
		bool FarWater = true;            ///< A coarser water level around the near one, so rivers stay simulated further out
		float FarWaterScale = 8.0f;      ///< Far water width as a multiple of the near width, at the same resolution
		bool MeshCutObstacles = true;    ///< Water-line obstacles from cutting placed meshes at the water height (D15)
	};

	Settings settings;

	/** @brief Draws the ImGui settings UI. */
	virtual void DrawSettings() override;

	/** @brief Never listed on its own: it is part of PBR Water, whose "Water Sim" tab draws it. */
	virtual bool IsInFeatureList() const override { return false; }
	/** @brief Set by go-to: PBR Water's next page draw opens its Water Sim tab (and clears this). */
	bool openTab = false;

	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief FLUID_FIELD_DEBUG for the water shader while a debug view is selected. */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override
	{
		if (IsActive() && debugView != 0)
			return { { "FLUID_FIELD_DEBUG", "" } };
		return {};
	}

	/** @brief Loads and sanitizes the settings. */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Saves the settings. */
	virtual void SaveSettings(json& o_json) override;
	/** @brief Restores the default settings. */
	virtual void RestoreDefaultSettings() override;

	/** @brief Registers the shared loading-screen listener. */
	virtual void PostPostLoad() override;

	/** @brief Steps the water. */
	virtual void Prepass() override;

	/** @brief Drops the water's compute shaders so they recompile. */
	virtual void ClearShaderCache() override;

	/** @brief FLUID_FIELD, defined for the water shader only. */
	virtual std::string_view GetShaderDefineName() override { return "FLUID_FIELD"; }
	/** @brief Only the water shader reads the simulation, and only while it is enabled. */
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Water && settings.Enabled; }
	/** @brief FLUID_FIELD for PBR Water's compute shaders, while enabled. */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetCommonShaderDefines() override
	{
		if (IsActive() && debugView != 0)
			return { { "FLUID_FIELD", "" }, { "FLUID_FIELD_DEBUG", "" } };
		if (settings.Enabled)
			return { { "FLUID_FIELD", "" } };
		return {};
	}

	/** @brief Clamps loaded settings to the ranges the solver supports. */
	static Settings Sanitize(Settings a_settings);

	/** @brief Loaded, enabled, and PBR Water there to show it. */
	bool IsActive() const;
	/** @brief PBR Water's displacement reads the simulated surface: binds it in the compute stage, and in the vertex stage for a water draw (a_vertex). */
	void BindForDisplacement(ID3D11DeviceContext* a_context, bool a_vertex = false) const;
	/** @brief Whether a water draw's bounds reach the simulated area (PBR Water then displaces and tessellates it). */
	bool Covers(const RE::NiBound& a_bound) const;
	/** @brief A falls end (landing or brink) stands on the water of a mesh with these bounds: a river by its falls, flowmap or not. */
	bool HasFallsEnd(const RE::NiBound& a_bound) const { return IsActive() && fallSources.HasEndOn(a_bound.center.x, a_bound.center.y, a_bound.center.z, a_bound.radius); }
	/**
	 * @brief How far the simulated surface stands over a_flat (the still water) at a_eye, read back from the GPU a few
	 * frames late; false outside the near level or without a recent reading. For PBR Water's underwater decision.
	 */
	bool GetSurfaceOffset(const RE::NiPoint3& a_eye, float a_flat, float& o_offset) const;

	/** @brief Water grid placement for the water shader (SharedData::fluidFieldSettings); 16-byte sized. */
	struct WaterShaderData
	{
		int32_t GridMin[2]{};
		uint32_t GridRes = 0;
		float CellSize = 0.0f;
		uint32_t Enabled = 0;
		int32_t FarGridMin[2]{};  ///< The far level's placement; FarEnabled = 0 when it has no valid output
		uint32_t FarGridRes = 0;
		float FarCellSize = 0.0f;
		uint32_t FarEnabled = 0;
		float Fade = 0.0f;         ///< 0 to 1 over the first moments after a (re)start, so the water eases in
		uint32_t DebugView = 0;    ///< The selected debug view (0: off)
		int32_t PrevGridMin[2]{};  ///< Last frame's placement of the surface copies (GetPreviousSurfaceSRV), for motion vectors
		int32_t PrevFarGridMin[2]{};
		float RefZ = 0.0f;         ///< World height the surface's height is stored against (half floats keep it precise near it)
		float PrevRefZ = 0.0f;     ///< RefZ the surface copies were written with
		float DetailOrigin[2]{};   ///< World position of the particles' detail texture's south-west corner
		float DetailTexel = 0.0f;  ///< World units per texel of it; 0: no particles
		uint32_t DetailRes = 0;
		float detailPad[2]{};
	};
	static_assert(sizeof(WaterShaderData) % 16 == 0);
	/** @brief This frame's water grid placement, or all zero when the water is off. */
	WaterShaderData GetCommonBufferData() const;

	/** @brief Copies active creek/rapids water shapes for RiverLattice rendering on the render thread. */
	void CopyCreekGeometries(std::vector<RE::NiPointer<RE::BSGeometry>>& a_out) const;
	/** @brief Marks that PBRWater drew the creek surfaces on frame a_frame. */
	void MarkCreekDrawn(uint32_t a_frame);
	/** @brief True if PBRWater drew the creek surfaces recently enough to hide vanilla modeledWater meshes. */
	bool IsCreekDrawnRecently(uint32_t a_frame) const;

private:
	/** @brief Releases the water levels, bed and obstacle detection, and restores vanilla's foam. */
	void Release();
	bool released = true;
	std::optional<bool> shadersEnabled;  ///< what the water shaders were compiled for
	/** @brief Copies the near surface's texel under the camera into a staging ring, and collects the oldest finished one. */
	void ReadCameraSurface(ID3D11DeviceContext* a_context);
	static constexpr uint32_t CAMERA_RING = 3;
	winrt::com_ptr<ID3D11Texture2D> cameraStaging[CAMERA_RING];
	struct CameraCopy
	{
		bool pending = false;
		float refZ = 0.0f;
		float xy[2]{};
	} cameraCopies[CAMERA_RING];
	uint32_t cameraSlot = 0;
	std::atomic<float> cameraSurfaceZ{ 0.0f };  ///< Absolute height of the simulated surface at cameraSurfaceXY, from the render thread
	std::atomic<float> cameraSurfaceXY[2]{};
	std::atomic<uint32_t> cameraSurfaceFrame{ UINT32_MAX };
	int debugView = 0;           ///< Selected debug view (not saved)
	bool debugCompiled = false;  ///< Whether the water shaders were compiled with FLUID_FIELD_DEBUG
	bool probeWanted = false;    ///< Debug: log the water's numbers where the camera looks, once
	/** @brief Loading screens this feature has reset for (Field::ConsumeLoad). */
	uint32_t seenLoads = UINT32_MAX;

	/** @brief Fewest points a side the bed lattice has: 12 cm apart at the default size, however coarse the near level's cells. */
	static constexpr uint32_t MIN_BED_RESOLUTION = 1024;
	/** @brief Points a side of the bed lattice: the near level's cells, or finer. Its particles ride the lattice itself. */
	uint32_t GetBedResolution() const { return std::max<uint32_t>(settings.WaterResolution, MIN_BED_RESOLUTION); }
	/** @brief World units between the bed lattice's points. */
	float GetObstacleSpacing() const { return settings.WaterSize / static_cast<float>(GetBedResolution()); }

	FluidFieldSim::MeshCut meshCut;
	FluidFieldSim::BedCapture bedCapture;
	/** @brief Debug (not saved): the bed from the top-down capture; off: MeshCut + UploadObstacles. */
	bool bedFromCapture = true;
	/** @brief Which producer the obstacle texture holds the bed of now. */
	bool bedFromCaptureUsed = true;
	/** @brief Last seen value of the FluidField.MeshCutBed dev flag (devbench A/B of the bed producers), applied on change. */
	bool meshCutBedFlag = false;
	/** @brief Inputs of the near level's last uploaded water map. */
	uint64_t nearMapVersion = 0;
	uint64_t nearMapLandscapeVersion = 0;  ///< LandscapeCache version the uploaded near map was built from
	/** @brief Debug, since the last probe: lattice points composed with a mesh on them, and those of them with no water at all. */
	mutable uint64_t bedMeshPoints = 0, bedDryMeshPoints = 0;

	/** @brief One water simulation level: its solver, map and this step's placement on the world. */
	struct WaterLevel
	{
		FluidFieldSim::ShallowWaterSolver solver;
		FluidFieldSim::WaterMapBuilder map;
		bool awaitingMap = true;             ///< After a reset, wait for a map built from settled inputs
		uint32_t warmupSubsteps = 0;         ///< Substeps still to run at once, so the water starts already flowing
		bool spinUp = false;                 ///< R8: not yet spun up since its last (re)start; the water shows vanilla meanwhile
		uint32_t spinUpLeft = 0;             ///< Its burst sub-steps still to run (0 before the seed)
		float lastCellSize = 0.0f;           ///< A change invalidates the level's contents
		float stepTime = 0.0f;               ///< Frame time not yet run as whole fixed steps (StepWater)
		float outputRefZ = 0.0f;             ///< The refZ its surface output was last written against
		int32_t gridMin[2]{};                ///< World cell of logical texel (0, 0) this step
		std::vector<uint16_t> stationIndex;  ///< The map's texel→station (ReachDischarge::Index), as last uploaded
		uint64_t reachRebuild = 0;           ///< ReachDischarge rebuild the uploaded station index is from
		uint64_t reachChange = 0;            ///< ReachDischarge change the uploaded reaches are from
		bool resourceFailed = false;
		std::vector<FluidFieldSim::WaterFallLink> fallLinks;                                     ///< A2: this level's links to the falls, as last stepped
		std::array<float, FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS> bodyHighTime{};  ///< Seconds each falls entry's body median has stood over BODY_HIGH
		std::array<float, FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS> bodyWarnTime{};  ///< Seconds to its next warning
		std::array<float, FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS> bankRate{};      ///< u³/s the other level banked here per counter, as last read (the sill of a brink whose landings are all there)
		std::array<float, FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS> pourRate{};      ///< m³/s each landing poured on this level, smoothed (the supply of the body it feeds, ReachDischarge::SetSupply)
		std::vector<float> sillFlow;                                                             ///< RIM_NOTCH: each brink's group's flow (u³/s), smoothed, from this level's counters
		std::vector<float> sill;                                                                 ///< RIM_NOTCH: each brink's critical depth over its group's whole rim, its Strength on this level
		std::array<float, FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS> rimWidth{};      ///< RIM_NOTCH: per counter, its group's rim width on this level (world units), as last read
		uint32_t fallEmitters = 0;                                                               ///< Foam emitters the falls added this step (every landing in the grid)
		float fallLogTime = 0.0f;                                                                ///< Seconds to the next falls balance log (developer mode)
		uint64_t loggedFallLinks = 0;                                                            ///< Hash of the cross-level and A4 links last logged
	};
	/**
	 * @brief R8 spin-up (false: the WARMUP_SECONDS warm-up). After a (re)start each level, far first, waits for the reach
	 * model on its map, seeds its cells with the vanilla level and the reach model's uniform flow (valid ReachState), and runs
	 * SPIN_UP_SECONDS of its own sub-steps (the near level under a far one SPIN_UP_NEAR_SECONDS), SPIN_UP_BATCH a frame;
	 * vanilla water shows until both are done. Seconds from the r8 harness (water-1208-swe/r8.py, river + falls + pool): volume
	 * and mean speed within 2 % of steady after 41 s on 200 far cells, 101 s on 600, 12 s on 200 near cells from vanilla
	 */
	static constexpr bool SPIN_UP = true;
	static constexpr float SPIN_UP_SECONDS = 120.0f;
	static constexpr float SPIN_UP_NEAR_SECONDS = 15.0f;
	static constexpr uint32_t SPIN_UP_BATCH = 32;  // shortcut: a fixed count, not GPU-timed; tune from the Spin-up passes' profiler ms
	/** @brief Simulated seconds run at once when a level starts, so it begins already flowing around obstacles. */
	static constexpr float WARMUP_SECONDS = 2.0f;
	/** @brief The far water level's foam: a fraction of the near level's, and its most per cell. */
	static constexpr float FAR_FOAM_SCALE = 0.25f;
	static constexpr float FAR_FOAM_MAX = 0.5f;
	/** @brief Substep length of the warm-up, as the regular step's shortest substep. */
	static constexpr float WARMUP_SUBSTEP = 0.0055f;  // Within the stable step at the finest cell size (StepWater)
	/**
	 * @brief B4.6 absorbing layer per level (SWE_RUNTIME_Q), measured in T7 (worst reflection over depths and wave trains):
	 * near 1290 units (150 cells, inside the display's 154-cell fade band) at 16/s (R 0.006), wide enough that the near
	 * water builds its wake round obstacles coming in at a walk well before the interior; far 3720 units at 1/s (R 0.015).
	 * The far width shrinks to the margin between the near level and the landscape data's edge when that is narrower (logged).
	 */
	static constexpr float NEAR_SPONGE_WIDTH = 1290.0f;
	static constexpr float NEAR_SPONGE_RELAX = 16.0f;
	static constexpr float FAR_SPONGE_WIDTH = 3720.0f;
	static constexpr float FAR_SPONGE_RELAX = 1.0f;
	float loggedFarSponge = 0.0f;  ///< Last far sponge width logged as shrunk
	/** @brief Seconds over which the simulated water fades in after a (re)start. */
	static constexpr float FADE_IN_SECONDS = 1.5f;
	float waterFade = 0.0f;  ///< Current fade-in, 0 to 1

	WaterLevel nearWater;  ///< Full detail around the player: obstacles, bed detail, wakes
	WaterLevel farWater;   ///< Coarser and wider: river flow and turbulence further out
	bool waterShaderFailed = false;
	bool waterResourceFailed = false;
	/** @brief Near water world units per texel. */
	float GetWaterCellSize() const { return settings.WaterSize / static_cast<float>(settings.WaterResolution); }
	FluidFieldSim::WaterParticles particles;  ///< On top of the near level, round the camera
	/** @brief Texture slot of the particles' detail (WaterSurface.hlsli WaterDetailTex). Not 74: Skin binds its wetness there for
	 * every character drawn, and the water then read that instead whenever one was in view. */
	static constexpr uint32_t DETAIL_SLOT = 54;
	/** @brief Moves and draws the particles, and places their detail texture for the water shader. */
	void UpdateParticles(ID3D11DeviceContext* a_context, float a_deltaTime);
	FluidFieldSim::WakeSources wakeSources;
	FluidFieldSim::WaterfallSources fallSources;  ///< D22: every loaded falls landing in the water pushes it, cached site or not
	/// B4: the river's discharge per link, shared by both levels; fed by the far level's map when there is one
	FluidFieldSim::ReachDischarge reaches;
	/**
	 * @brief R2: brings Unified Water's flowmap over a map window onto the CPU for the reaches' directions and transects: a
	 * copy of the flowmap box the window samples, read back a frame later without a stall. reachFlowVersion catches up with
	 * a_version once it is read (or at once when there is no flowmap: the reaches then take the bed trend).
	 */
	void UpdateReachFlow(ID3D11DeviceContext* a_context, const FluidFieldSim::WaterMapBuilder& a_map, uint32_t a_res, uint64_t a_version);
	winrt::com_ptr<ID3D11Texture2D> flowStaging;
	uint32_t flowStagingSize[2]{};
	int32_t flowBox[4]{};
	int32_t flowSize[2]{};
	int32_t flowOffset[2]{};
	bool flowPending = false;
	uint64_t flowPendingVersion = 0;
	std::vector<float> reachFlow;   ///< The flowmap's flow per map texel (ReachDischarge::FlowFromFlowmap)
	uint64_t reachFlowVersion = 0;  ///< Reach input version reachFlow belongs to
	FluidFieldSim::VanillaFoam vanillaFoam;
	std::vector<FluidFieldSim::WaterFallCurrent> fallCurrents;         ///< This step's landings and brinks
	std::vector<float> fallDischarges;                                 ///< Their discharges, m³/s (B4.5)
	std::vector<FluidFieldSim::WaterfallSources::FallLink> fallLinks;  ///< Which top feeds which bottom (A3)
	std::vector<float> fallDrive;                                      ///< A2: each landing's smoothed pour over its discharge, its Strength (churn)
	std::vector<FluidFieldSim::ReachDischarge::FallEnds> fallEnds;     ///< The falls' ends, for the reaches
	std::vector<FluidFieldSim::WaterEmitter> levelEmitters;            ///< This level's emitters: wakes and waterfalls
	std::vector<FluidFieldSim::WaterEmitter> stepEmitters;             ///< Them as one sub-step sees them (WakeSources::Place)

	/**
	 * @brief A2/A4: a_level's links to this step's falls. An end belongs to the near level where its whole foot lies inside it
	 * clear of its sponge, else to the far level (the near level alone owns all without one). A link across levels becomes an
	 * outflow (brink) and a spring (landing), logged; a landing whose body has no brink may sink.
	 */
	/** @brief The world box (min xy, max zw) of the far cells the near level covers, clear of its sponge; false (box untouched) while the far level is off. */
	bool GetFallCoverBox(float a_box[4]) const;
	void BuildFallLinks(WaterLevel& a_level, bool a_near);
	/** @brief A2: the level's falls counters as read back: each owned landing's drive, and in developer mode its balance log. */
	void ReadFallCounters(ID3D11DeviceContext* a_context, WaterLevel& a_level, bool a_near, float a_step, float a_deltaTime);
	/** @brief Creates a level's GPU resources and shaders as needed; false if it cannot run. */
	bool EnsureWater(WaterLevel& a_level, uint32_t a_resolution, float a_size, bool a_obstacles);
	/** @brief Updates one level's water map, then steps it centred on the player. */
	void StepWater(ID3D11DeviceContext* a_context, WaterLevel& a_level, bool a_near, uint32_t a_resolution, float a_size, const RE::NiPoint3& a_playerPos, float a_deltaTime);
	/**
	 * @brief Composes and uploads the bed's blocks that are missing or changed, nearest the player first, within a time
	 * budget; only inside the wrapped texture's window, so none alias.
	 */
	void UploadObstacles(ID3D11DeviceContext* a_context, const RE::NiPoint3& a_playerPos, const FluidFieldSim::LandscapeCache& a_landscape, const FluidFieldSim::WaterSurfaces& a_water);
	/** @brief The near level's bed: the capture, or UploadObstacles when it is off or its shaders failed. */
	void UpdateBed(ID3D11DeviceContext* a_context, const RE::NiPoint3& a_playerPos, const FluidFieldSim::LandscapeCache& a_landscape, const FluidFieldSim::WaterSurfaces& a_water);
	/**
	 * @brief One block of the bed at lattice coordinates: per point, the landscape as drawn and the meshes' solid spans
	 * resolved against the water's level there (MeshCut::ResolveBed).
	 * @param a_content Set when any point has a bed for the water (false: dry land with no mesh, left to the water map).
	 */
	std::array<float, FluidFieldSim::MeshCut::BLOCK * FluidFieldSim::MeshCut::BLOCK * 4> ComposeObstacleBlock(int32_t a_originX, int32_t a_originY,
		const FluidFieldSim::LandscapeCache& a_landscape, const FluidFieldSim::WaterSurfaces& a_water, bool& a_content) const;
	/** @brief Bed blocks on the GPU with content, keyed by block coordinates. */
	std::unordered_set<uint64_t> residentMeshBlocks;
	/** @brief Bed blocks composed from the current inputs (with content or without), and those still to do, farthest first. */
	std::unordered_set<uint64_t> composedBedBlocks;
	std::vector<std::pair<int32_t, int32_t>> pendingBedBlocks;
	/** @brief The landscape, water planes and setting the composed blocks are of. */
	uint64_t bedInputVersion = 0;
	/** @brief Placement of the water outputs last written, for the water shader. */
	WaterShaderData waterShaderData;
	/** @brief Binds the water outputs for the water shader (t56 to t59, the particles' detail at DETAIL_SLOT) when they are valid. */
	void BindWaterOutputs(ID3D11DeviceContext* a_context) const;
	std::array<ID3D11ShaderResourceView*, 4> WaterOutputSRVs() const;
	/** @brief Debug: logs the near water's numbers around where the camera looks (DebugProbe). */
	void LogProbe(ID3D11DeviceContext* a_context);
	mutable std::mutex creekMutex;
	std::vector<RE::NiPointer<RE::BSGeometry>> activeCreekGeoms;
	std::atomic<uint32_t> creekDrawnFrame{ 0 };
	int32_t meshWindowCentre[2]{ INT32_MIN, INT32_MIN };
};
