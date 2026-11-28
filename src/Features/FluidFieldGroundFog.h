#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "FluidField/AirSources.h"
#include "FluidField/FogSolver.h"
#include "FluidField/GroundTiles.h"
#include "FluidField/LandscapeDepth.h"

/**
 * @brief Ground Fog (D194): a thin heavy fog layer lying on a baked ground round the player, drawn as a volume.
 *
 * The ground comes in three tiers (GroundTiles): mesh tiles near the player, built on a worker and cached on disk, the
 * loaded landscape while they build, and the landscape's own depth far out. The fog flows over it (FogSolver): it forms
 * where it may, drains downhill, pools in hollows and spills off ledges but never climbs them; D195: on two levels where
 * the ground has two (under overhangs). Moving actors push it; close by, their legs cut it exactly (the contact map). Runs
 * only while this feature is on.
 */
struct FluidFieldGroundFog : Feature
{
	virtual inline std::string GetName() override { return "Ground Fog"; }
	virtual std::string GetDisplayName() override { return T("feature.fluid_field_ground_fog.name", "Ground Fog"); }
	virtual inline std::string GetShortName() override { return "FluidFieldGroundFog"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kFluidField; }

	/** @brief The UI summary panel's description and key features. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.fluid_field_ground_fog.description", "Low fog lying on the ground around the player, in banks and clearings."),
			{ T("feature.fluid_field_ground_fog.key_feature_1", "Drains downhill and pools in hollows"),
				T("feature.fluid_field_ground_fog.key_feature_2", "Spills off ledges and flows round rocks"),
				T("feature.fluid_field_ground_fog.key_feature_3", "Parted by moving actors, cut where their legs pass") } };
	}

	/** @brief A sim cell's size, world units: what the look was tuned at (wakes, feet, ledges). The grid reaches 43 m. */
	static constexpr float CELL_SIZE = 12.0f;
	static constexpr uint32_t GRID_RESOLUTION = 512;

	struct Settings
	{
		bool Enabled = false;
		float FogDensity = 0.04f;       ///< Extinction per world unit inside the fog
		float GroundThickness = 13.0f;  ///< Fog depth on open ground where it forms, world units
		float PoolDepth = 27.0f;        ///< Deepest fog in hollows, world units
		float EaseIn = 20.0f;           ///< Seconds for fog to form back (about two thirds of the way)
		float Stir = 1.0f;              ///< How hard moving actors push the fog
		uint Movers = 256;              ///< Most movers at once (64, 128 or 256); over it, the nearest to the player
		float DistantReach = 0.9f;      ///< How far the distant fog reaches, as a share of the LOD terrain's reach
		uint Samples = 24;              ///< Samples along each view ray (more: finer shadow edges, more cost)
		bool SimSplit = true;           ///< 5f2: the stir and the flow on alternate frames (at 57 fps and over)
		bool CellsSplit = true;         ///< 5f3: TOP 3 every other band of rows of cells a frame
		bool NoiseOneFetch = false;     ///< 5f4: both noise octaves in one texture, two fetches a sample
		uint MarchResolution = 0;       ///< 5f5: the rays marched a frame: 0 all, 1 a checkerboard, 2 a quarter (rebuilt), 3 every pixel (5h)
		// Indoors (dungeons), their own tuning; GroundFogPlaces.json's per-kind multipliers apply on top
		float InteriorFogDensity = 0.04f;
		float InteriorGroundThickness = 13.0f;
		float InteriorPoolDepth = 27.0f;
		float InteriorEaseIn = 20.0f;
	};

	Settings settings;

	/** @brief Debug: draws the interior's navmesh round the player as a wireframe (no depth test). Not saved. */
	void DrawNavmeshOverlay();
	bool showNavmesh = false;
	/** @brief Debug: colours every surface by what the fog's ground takes it for. Not saved. */
	bool showGround = false;
	/** @brief 5d6: debug: colours every surface by the drawn cell under it (DrawA), over the fog. Not saved. */
	bool showDrawnCells = false;
	/** @brief Tuning sliders for the clump noise (GroundFogCS NoiseFlow, NoiseContrast). Not saved. */
	float noiseFlow = 1.0f, noiseContrast = 1.0f;

	/** @brief The settings in force: indoors (in a dungeon), the interior tuning in place of the outdoor one. */
	Settings ActiveSettings() const;

	/** @brief Draws the ImGui settings UI. */
	virtual void DrawSettings() override;

	virtual bool HasDebugSection() const override { return true; }
	/** @brief Status lines, debug views and tuning sliders. */
	virtual void DrawDebugSection() override;

	/** @brief Loads and sanitizes the settings. */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Saves the settings. */
	virtual void SaveSettings(json& o_json) override;
	/** @brief Restores the default settings. */
	virtual void RestoreDefaultSettings() override;

	/** @brief Registers the shared loading-screen listener. */
	virtual void PostPostLoad() override;
	/** @brief Hooks explosions and listens for shouts (step 6 movers). */
	virtual void DataLoaded() override;

	/** @brief Brings the ground up to date and steps the fog. */
	virtual void Prepass() override;

	virtual inline std::string_view GetShaderDefineName() override { return "GROUND_FOG"; }
	/** @brief 5c1: the lit world and the grass take the sun through the fog over them (FogSunShadow.hlsli). */
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Lighting || a_type == RE::BSShader::Type::Grass; }

	/** @brief Drops the shaders so they recompile. */
	virtual void ClearShaderCache() override;

	/** @brief Loaded and enabled. */
	bool IsActive() const { return loaded && settings.Enabled; }

	/** @brief D21: draws the fog over the finished world, before first person, TAA and tonemapping. 4z3: a_afterHaze right
	 * after Atmosphere and Fog's haze composite, before the effects; then not again after the world that frame. */
	void DrawAfterWorld(bool a_afterHaze = false);

	/** @brief 4z5: the fog last drawn (half resolution, transmittance in a), for Volumetric Lighting's composite; null when
	 * none was drawn this frame or the last. */
	ID3D11ShaderResourceView* GetRaysFog() const;

private:
	void Release();
	bool released = true;
	/** @brief Loading screens this feature has reset for (Field::ConsumeLoad). */
	uint32_t seenLoads = UINT32_MAX;
	/** @brief Creates the solver's resources and shaders; false if it cannot run. */
	bool EnsureSolver();
	FluidFieldSim::FogGround MakeGround() const;

	/** @brief Item 9: a dungeon kind fog forms in indoors (GroundFogPlaces.json), by its location's keywords. */
	struct Place
	{
		std::string name;
		std::vector<std::string> keywords;
		float amount = 1.0f;   ///< Times Ground Thickness
		float density = 1.0f;  ///< Times Density
		std::array<float, 3> tint{ 1.0f, 1.0f, 1.0f };
	};
	std::vector<Place> places;
	/** @brief The player's dungeon kind this frame indoors; null outdoors, or indoors where fog doesn't form. */
	const Place* currentPlace = nullptr;
	void LoadPlaces();
	const Place* FindPlace() const;
	/** @brief Indoors in a dungeon fog forms in. */
	bool InDungeon() const { return currentPlace != nullptr; }
	FluidFieldSim::FogLayerParams MakeLayer() const;

	void DrawFog(ID3D11Texture2D* a_mainTexture, ID3D11UnorderedAccessView* a_main, ID3D11ShaderResourceView* a_depth, bool a_afterHaze);
	void DrawDebug(ID3D11UnorderedAccessView* a_main, ID3D11ShaderResourceView* a_depth, bool a_drawnCells);

	/** @brief Matches GroundFogCB in GroundFogCS.hlsl. */
	struct alignas(16) GroundFogConstants
	{
		int32_t gridMin[2];
		uint32_t resolution;
		float cellSize;
		float density;
		uint32_t stepCount;
		float maxDistance;
		float maxDepth;
		float albedo[3];
		float farDepth;
		FluidFieldSim::GroundTiles::SlotTile slotTiles[FluidFieldSim::GroundTiles::SLOTS * FluidFieldSim::GroundTiles::SLOTS];
		int32_t tileMin[2];
		int32_t landCell[2];
		float vlMix;  ///< Volumetric Lighting's own colour's share over the sun's (4e)
		float contactCell;
		int32_t contactMin[2];
		uint32_t contactResolution;
		float farDistance;
		float vlPhase[2];  ///< Volumetric Lighting's phase: its scattering (anisotropy) and contribution (4e)
		uint32_t hasLod;
		float vlIntensity;
		uint32_t hasSunShadow;    ///< Volumetric Shadows' shadow map bound (t18, t98)
		uint32_t hasSky;          ///< Skylighting's probes bound (t14)
		uint32_t localLights;     ///< 1: CellLight holds this frame's light (LLF's lights, 4l; SSGI's bounce, 4s), else 0
		uint32_t hasSceneShadow;  ///< The game's sun shadow cascades bound (t23): actors' shadows near the camera (4d)
		uint32_t hasVL;           ///< Volumetric Lighting is on: the fog's sun takes its colour, phase and strength
		uint32_t hasHistory;      ///< Last frame's fog is valid to blend with (the TEMPORAL pass)
		float vlColour[3];        ///< Volumetric Lighting's own colour (4e)
		uint32_t lightCount;      ///< The cell lights this frame
		float noiseFlow;          ///< The fog's motion carries the noise this many times as fast
		float noiseContrast;      ///< Stretches the noise round its middle
		uint32_t bounce;          ///< 4s: Screen Space GI's buffers bound (t31 to t34) for TOP 3's bounce
		float giStrength;         ///< SSGI's GI strength, in its radiance and indirect light
		float giFrame[2];         ///< SSGI's frame in full-resolution pixels, under dynamic resolution
		uint32_t giResMip;        ///< SSGI's resolution as a mip of its depth chain: 0 full, 1 half, 2 quarter
		uint32_t hasBlueNoise;    ///< 4x6: Screen Space GI's blue noise bound at t35 for the march's jitter
		float slotYouth[256];     ///< 5g: GroundFogCS SlotYouth, LandYouth, AnyYoung
		float landYouth[28];
		uint32_t anyYoung;
		float fogginess, weatherFog, snowShare;  ///< 5j: GroundFogCS Fogginess, WeatherFog, SnowShare
	};
	static_assert(sizeof(GroundFogConstants) == 48 + 256 * 16 + 128 + 72 * 16);

	/** @brief Matches GroundDebugCB in GroundDebugCS.hlsl. */
	struct alignas(16) GroundDebugConstants
	{
		FluidFieldSim::GroundTiles::SlotTile slotTiles[FluidFieldSim::GroundTiles::SLOTS * FluidFieldSim::GroundTiles::SLOTS];
		int32_t tileMin[2];
		int32_t landCell[2];
		uint32_t resolution;
		float cellSize;
		float poolDepth;
		uint32_t drawnCells;
		int32_t gridMin[2];
		float pad[2];
	};
	static_assert(sizeof(GroundDebugConstants) == 256 * 16 + 48);

	FluidFieldSim::GroundTiles ground;
	FluidFieldSim::FogSolver solver;
	/** @brief The distant fog's reach this frame, world units (Distant Reach of the drawn landscape's reach). */
	float DistantDistance() const;
	FluidFieldSim::AirSources airSources;
	int32_t contactMin[2]{};  ///< The contact map's placement this frame
	/** @brief World units a metre. */
	static constexpr float UNITS_PER_METRE = 70.0f;
	/** @brief Metres round the player within which legs cut the fog exactly (the contact map reaches about 22 m). */
	static constexpr float CONTACT_RADIUS = 18.0f;
	/** @brief The fog's drift at the weather's full wind speed, world units per second. */
	static constexpr float MAX_WIND_DRIFT = 80.0f;
	/** @brief The least drift any real wind gives, and the weather's wind value under which it is calm. 5l8 (Victor,
	 * 2026-11-28): 30, which carries fog to the top of a 20 deg slope and halfway up a 30 deg one (15: a third of the way up
	 * 20 deg; steps-5l/slope-exp-cell12-wind.txt). */
	static constexpr float MIN_WIND_DRIFT = 30.0f;
	static constexpr float CALM_WIND = 0.01f;
	/** @brief How far the LOD fog (past the simulated fog) reaches, world units. */
	static constexpr float FAR_DISTANCE = 30000.0f;
	float fogTime = 0.0f;  ///< Seconds stepped, for the ambient drift
	/** @brief 5j: the wind's gust clock and storminess (Tree Wind's, our own copy: TreeWind::Reset), stepped in Prepass. */
	float windPhase = 0.0f, storminess = 0.0f;
	void UpdateWind(float a_deltaTime);
	/** @brief 5j: how foggy it is (FogShare.hlsli Fogginess) and the weather's share (WeatherFog), eased over Ease In; 1 and 0
	 * indoors. fogTerms: this frame's hour, weather, EHF ratio, season and wind thinning (the debug section). */
	float fogginess = 1.0f, weatherFog = 0.0f, windStrip = 0.0f;  ///< 5l4: windStrip, FogLayerParams' (the fogginess is the calm's)
	/** @brief 5l6: how much faster than tuned the fog forms, evaporates and follows the fogginess: the game's timescale over
	 * the default's (TIMESCALE), never slower (timescale 0, a paused clock, keeps the tuned rates). */
	float timeRate = 1.0f;
	static constexpr float TIMESCALE = 20.0f;
	/** @brief 5l10: outdoors the density follows the fogginess too (the hour and the weather), from this share of Density at
	 * fogginess 0 to all of it at 1: a thinning fog thins as well as shrinks. */
	static constexpr float LEAST_DENSITY = 0.4f;
	/** @brief 5l13: in full sun the fog dries this many times as fast as it forms (FogInputsCS SunDry: it settles at
	 * 1 / (1 + SUN_DRY) of the shade's), times the daylight (sunDay: the hour, the weather's sun). */
	static constexpr float SUN_DRY = 1.0f;
	float sunDay = 0.0f;
	std::array<float, 5> fogTerms{};
	bool snapFogginess = true;  ///< The next update takes the fogginess at once (a load, a reset)
	/** @brief 5m4 (Victor, 2026-11-28): the draw stops once the fogginess (the one used: the override counts) has stayed under
	 * IDLE_BELOW for IDLE_AFTER seconds, the time the field takes to drain at 0 (SolverTest 27), and starts again over
	 * IDLE_RESUME. The sim and the ground keep running. */
	static constexpr float IDLE_BELOW = 0.03f, IDLE_RESUME = 0.04f, IDLE_AFTER = 6.0f;
	float idleFor = 0.0f;
	bool idle = false;
	float debugFogginess = -0.05f;  ///< 5j: debug, not saved: the fogginess forced (under 0: off)
	bool followTimescale = false;   ///< 5l6: debug, not saved: forming and evaporation follow the timescale (timeRate)
	float snowShare = 0.0f;         ///< 5j: snow's receptivity this season (Fogginess::SnowShare), outdoors
	void UpdateFogginess(float a_deltaTime);
	/** @brief World units per second a running actor shoves the fog aside, at Stir 1. */
	static constexpr float SHOVE_SPEED = 150.0f;
	int32_t gridMin[2]{};
	float cellSize = 0.0f;  ///< CELL_SIZE once stepped; 0 after a release, so the next step starts the grid again
	bool fogReady = false;  ///< Stepped this frame
	bool solverFailed = false;
	/** @brief 5f2: the part the last split step ran (true: the stir). */
	bool simParity = false;
	/** @brief Main-thread milliseconds of the ground update, smoothed (the UI shows it). */
	float groundMs = 0.0f;
	float moversMs = 0.0f;  ///< Likewise, of gathering the movers
	/** @brief TEMP 5k6: this second's frames, ground and movers ms (sums and most), and the ground's totals at its start. */
	struct SecondReadout
	{
		std::chrono::steady_clock::time_point start{};
		uint32_t frames = 0;
		float ground = 0.0f, groundMost = 0.0f, movers = 0.0f, moversMost = 0.0f;
		FluidFieldSim::GroundTiles::Activity from{};
	} second;
	winrt::com_ptr<ID3D11ComputeShader> groundFogCS;
	winrt::com_ptr<ID3D11ComputeShader> groundFogCompositeCS;        ///< Lays the half-resolution fog over the scene
	winrt::com_ptr<ID3D11ComputeShader> groundFogCompositeNativeCS;  ///< 5h: the same for Native, compiled on first use
	winrt::com_ptr<ID3D11ComputeShader> groundDebugCS;
	winrt::com_ptr<ID3D11Buffer> groundFogCB;
	winrt::com_ptr<ID3D11Buffer> groundDebugCB;
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	/** @brief Tiling noise for the fog (GroundFogCS), built once, kept in memory, and its wrapping sampler. */
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 4> noiseSRVs;  ///< Detail and clumps (3D), banks (2D), 5f4: both (3D)
	/** @brief 5f4, 5f5: the march by resolution (x 2) and noise (+ 1), compiled on first use (0 is groundFogCS); the
	 * temporal pass for the checkerboard and the quarter, which rebuilds the rays not marched, and 5h Native's. */
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 8> marchCS;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 3> temporalSplitCS;
	winrt::com_ptr<ID3D11SamplerState> wrapSampler;
	winrt::com_ptr<ID3D11SamplerState> shadowSampler;  ///< Comparison, for the game's sun shadow cascades (4d)
	bool EnsureNoise();
	std::unique_ptr<Texture2D> fogHalf;          ///< In-scattered light (rgb) and transmittance (a), half resolution
	std::unique_ptr<Texture2D> fogHalfDistance;  ///< Distance to each half-resolution texel's surface, and to its fog (4p)
	std::unique_ptr<Texture2D> fogHalfRebuilt;   ///< 5f5: as fogHalfDistance, the rebuilt texels' too (for the haze)
	/** @brief 4a/4b: the half-resolution fog blended over frames (GroundFogCS TEMPORAL), ping-ponged, so the march's
	 * jitter averages out while the camera moves too (the game's TAA cannot resolve it then: stripes). */
	std::array<std::unique_ptr<Texture2D>, 2> fogHistory, fogHistoryDistance;

	/** @brief 4l: the local lights, per cell: Light Limit Fix's this frame that reach the fog grid, world positions. */
	static constexpr uint32_t MAX_CELL_LIGHTS = 64;
	std::unique_ptr<StructuredBuffer> cellLights;
	uint32_t cellLightFrame = UINT32_MAX;
	uint32_t cellLightCount = 0;
	/**
	 * @brief Picks LLF's lights whose sphere reaches the grid, nearest the player first, into cellLights; returns how many.
	 * At the cap the last ones fade as the next one catches up, so none pops.
	 * @param a_engineShadows The engine's local shadow maps are bound.
	 * @param a_shadowCache LLF's local shadow cache is bound.
	 */
	uint32_t PickCellLights(bool a_engineShadows, bool a_shadowCache);
	uint32_t historyIndex = 0;
	bool historyValid = false;
	float lastEye[3]{};
	winrt::com_ptr<ID3D11ComputeShader> groundFogTemporalCS;
	bool drawFailed = false;
	/** @brief For the UI: why the last draw was skipped (null: drawn), the target it went to, and draws a frame. */
	const char* drawSkipped = "not called yet";
	uint32_t drawTarget = 0, drawFrame = 0, drawCount = 0, drawsAFrame = 0;
	uint32_t hazeFrame = UINT32_MAX;  ///< 4z3: the frame it last drew right after the haze composite
	uint32_t fogDrawFrame = 0;        ///< 4z5: the frame DrawFog last laid the fog over the scene
	/** @brief The rays' bounds (GroundFogCS's TOP passes): the fog's highest top per 64-unit texel round the player, then
	 * dilated into fogTop's first mip, with max mips. */
	static constexpr uint32_t TOP_TEXELS = 512, TOP_MIPS = 7;
	static_assert(TOP_TEXELS == GRID_RESOLUTION, "GroundFogCS TOP 3 runs one thread a cell and a top map texel");
	winrt::com_ptr<ID3D11Texture2D> fogTopRaw, fogTop;
	winrt::com_ptr<ID3D11ShaderResourceView> fogTopRawSRV, fogTopSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> fogTopRawUAV;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, TOP_MIPS> fogTopMipSRVs;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, TOP_MIPS> fogTopMipUAVs;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 5> fogTopCS;  ///< TOP 0 to 4
	winrt::com_ptr<ID3D11ComputeShader> fogTop3HalfCS;            ///< 5f3: TOP 3 every other band of rows a frame
	bool lastPerCell = false;                                     ///< 5f3: the last draw's per-cell light path
	/** @brief Items 3 and 4 (TOP 3): per cell and level (as the column), all the march reads there: drawA (floor, depth,
	 * velocity) and drawB (churn, carrying share, settled depth, sun and sky visibility packed), both RGBA32F; and the light per top map
	 * texel past the grid (lightFar, RG8). */
	winrt::com_ptr<ID3D11Texture2D> drawA, drawB, lightFar;
	winrt::com_ptr<ID3D11ShaderResourceView> drawASRV, drawBSRV, lightFarSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> drawAUAV, drawBUAV, lightFarUAV;
	/** @brief 5c1: the grid drawA was last written for (x, y its first cell, z the cell size, w Density), with drawA bound
	 * for the world's pixel shaders in Prepass (t104, t107: FogSunShadow.hlsli). */
	std::unique_ptr<StructuredBuffer> sunShadowGrid;
	/** @brief 4l: LLF's lights per cell and level (R11G11B10F, as drawA), written by TOP 3 on the cell-light path. */
	/** @brief 2b: per cell, the highest fog top a march sample blending it and the next cells can find (as drawA),
	 * written by TOP 4 from drawA: the march's first test; 5f1: and the gap between floors (RGBA32F). */
	winrt::com_ptr<ID3D11Texture2D> cellTop;
	winrt::com_ptr<ID3D11ShaderResourceView> cellTopSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> cellTopUAV;
	/** @brief 5e3: per cell, its own highest fog top where it holds fog (R32F), written by TOP 4 for TOP 0. */
	winrt::com_ptr<ID3D11Texture2D> cellFogTop;
	winrt::com_ptr<ID3D11ShaderResourceView> cellFogTopSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> cellFogTopUAV;
	winrt::com_ptr<ID3D11Texture2D> cellLight;
	winrt::com_ptr<ID3D11ShaderResourceView> cellLightSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> cellLightUAV;
	bool EnsureFogTop();
	void ReleaseFogTop();
	void BuildFogTop(ID3D11DeviceContext* a_context);
	/** @brief Set by the Reset button on the UI thread, consumed on the render thread. */
	std::atomic<bool> queuedReset = true;
	/** @brief TEMP (5a2): set by the Dump Ground Jobs button, consumed on the render thread. */
	std::atomic<bool> queuedDump = false;
};
