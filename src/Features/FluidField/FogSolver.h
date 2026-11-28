#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so tests/FluidField can run the solver on a WARP device.

#include "SolverCommon.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstdint>
#include <span>

namespace FluidFieldSim
{
	/** @brief The fog's ground: GroundTiles' resident texture and land map, as FogCB takes them. */
	struct FogGround
	{
		ID3D11ShaderResourceView* tiles = nullptr;  ///< Top height, flags, lower height, flags per 8-unit texel, toroidal
		ID3D11ShaderResourceView* land = nullptr;   ///< GroundTiles::GetLandSRV, where no tile is resident; may be null
		std::int32_t tileMin[2]{};
		std::array<std::int32_t, 256 * 4> slots{};  ///< Per resident slot (16 a side): tile x, y, valid, upload serial
		std::int32_t landCell[2]{};                 ///< GroundTiles::GetLandCell
		std::uint32_t landVersion = 0;              ///< GroundTiles::GetLandVersion
		std::array<float, 256> slotYouth{};         ///< 5g: GroundTiles::GetSlotYouth (zero: grown)
		std::array<float, 28> landYouth{};          ///< 5g: GroundTiles::GetLandYouth
		bool anyYoung = false;                      ///< 5g: GroundTiles::AnyYoung
		/** @brief 5j: Unified Water's Tamriel flowmap (FogBedCS Stillness), null where none; world xy to its uv: times xy, plus zw. */
		ID3D11ShaderResourceView* flow = nullptr;
		float flowUV[4]{};
	};

	/** @brief The layer's look and behaviour for a step. */
	struct FogLayerParams
	{
		float gravity = 200.0f;  ///< Reduced gravity, world units per second squared: how fast fog runs downhill (5n4: 150 -> 200, a third faster)
		float groundThickness = 20.0f;
		float poolDepth = 40.0f;
		float sourceRate = 0.1f;     ///< Per second, toward Ground Thickness
		float evaporateRate = 3.0f;  ///< Per second, of depth over Pool Depth
		float fluxDamping = 3.0f;    ///< Per second
		float wind[2]{};             ///< The weather's wind carrying the fog, world units per second
		float windPhase = 0.0f;      ///< 5j: the wind's clock (Tree Wind's), for its gusts
		float storminess = 0.0f;     ///< 5j: 0 to 1, Tree Wind's: stronger, more frequent gusts
		float fogginess = 1.0f;      ///< 5j: how foggy it is, 0 none to 1 (FogShare.hlsli)
		float weatherFog = 0.0f;     ///< 5j: the weather's own share of it
		float snowShare = 0.8f;      ///< 5j: snow's receptivity this season (Fogginess::SnowShare); a change rebuilds every bed
		float windStrip = 0.0f;      ///< 5l4: the share of the fog the wind takes in the open at its mean speed, where it blows
		float sunDry = 0.0f;         ///< 5l13: in full sun it dries at this times the forming rate (0 at night)
		/** @brief 5l13: GroundFogCS's LightFar (w the sun on the ground, toroidal, 64 u a texel); none when null. */
		ID3D11ShaderResourceView* sunLight = nullptr;
		bool waterForms = true;  ///< 5j: still water forms its own layer (false indoors: fogless there for now)
		float drift = 25.0f;     ///< Ambient drift (slow eddies the fog wanders in), world units per second
		float time = 0.0f;       ///< Seconds, for the ambient drift
		float rain = 0.0f;       ///< How hard it rains, 0 to 1
		/** @brief The precipitation occlusion map (rain only where the sky is open), its projection from the eye; none when null. */
		ID3D11ShaderResourceView* occlusion = nullptr;
		float occlusionViewProj[16]{};
		float eye[3]{};
	};

	/** @brief What moves through the fog this step: pushers for the sim, capsules for the contact map round contactMin. */
	struct FogMovers
	{
		std::span<const Mover> pushers;
		std::span<const Mover> contacts;
		std::int32_t contactMin[2]{};  ///< World texel (of CONTACT_CELL) of the contact map's texel (0, 0)
	};

	/**
	 * @brief D194: heavy fog on a toroidal grid round the player, moved by a virtual-pipe model (FogCommon.hlsli); D195: up
	 * to two levels a cell. Each step: beds and flow targets where the ground changed, movers splatted, inputs (seeding, sources, evaporation, pushes,
	 * cuts), flux, depth, and the contact map. Owns its GPU resources.
	 */
	// C4324: the aligned Constants member pads the solver
#pragma warning(push)
#pragma warning(disable: 4324)
	class FogSolver
	{
	public:
		static constexpr std::uint32_t LEVELS = 2;
		static constexpr std::uint32_t MAX_MOVERS = 256;
		static constexpr std::uint32_t CONTACT_RESOLUTION = 512;
		static constexpr float CONTACT_CELL = 6.0f;

		void CreateResources(ID3D11Device* device, std::uint32_t resolution, const NameFn& name);
		bool CompileShaders(const CompileFn& compile);
		void ReleaseShaders();
		void ReleaseResources();
		bool HasResources() const { return resolution != 0; }
		bool HasShaders() const { return bedCS && targetsCS && splatCS && driftCS && swirlCS && pressureCS && projectCS && carryCS && inputsCS && fluxCS && depthCS && contactCS; }
		std::uint32_t GetResolution() const { return resolution; }

		/** @brief The next step seeds every cell with the settled field. */
		void Reset() { seeded = false; }

		/** @brief 5f2: a step's two chains, which share only the movers' splat: the stir, and the flow (drift, inputs, flux,
		 * depth). Either alone runs over the time given (both frames'); the beds, the splat and the contact map always run. */
		enum class Part
		{
			Both,
			Stir,
			Flow
		};

		/**
		 * @brief Runs one step.
		 * @param wrap Called as `wrap(passName, runPass)` around each pass, for profiling zones.
		 */
		template <class Wrap>
		void Step(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer, const FogGround& ground, const FogMovers& movers, Wrap&& wrap, Part a_part = Part::Both)
		{
			BeginStep(context, grid, layer, ground, movers, a_part);
			if (bedDue)
				wrap("Fog Bed", [&] { Bed(context, ground); });
			if (targetsDue)
				wrap("Fog Targets", [&] { Targets(context); });
			wrap("Fog Splat", [&] { Splat(context); });
			if (a_part != Part::Stir)
				wrap("Fog Drift", [&] { Drift(context, grid, layer); });
			if (a_part != Part::Flow) {
				UsePart(context, grid, Part::Stir);
				wrap("Fog Swirl", [&] { Swirl(context); });
				wrap("Fog Carry", [&] { Carry(context); });
			}
			if (a_part == Part::Stir)
				ClearForce(context);
			if (a_part != Part::Stir) {
				UsePart(context, grid, Part::Flow);
				wrap("Fog Inputs", [&] { Inputs(context, layer); });
				wrap("Fog Flux", [&] { Flux(context); });
				wrap("Fog Depth", [&] { Depth(context); });
			}
			wrap("Fog Contact", [&] { Contact(context); });
			EndStep(context);
		}
		void Step(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer, const FogGround& ground, const FogMovers& movers = {})
		{
			Step(context, grid, layer, ground, movers, [](const char*, auto&& runPass) { runPass(); });
		}

		/** @brief Per level (array slice): depth, velocity (xy) and churn per cell, toroidal (world cell c in texel c & (resolution - 1)). */
		ID3D11ShaderResourceView* GetColumnSRV() const { return column.srv.get(); }
		/** @brief Per level, as GetColumnSRV: x height, y fog source share, z kind (FogCommon.hlsli). */
		ID3D11ShaderResourceView* GetBedSRV() const { return bed.srv.get(); }
		/** @brief Per level, for the draw: x the level's mean floor (-1e7 where none), y its share that carries fog. */
		ID3D11ShaderResourceView* GetDrawFloorSRV() const { return drawFloor.srv.get(); }
		/** @brief The contact map's lowest and highest points per texel (encoded as FogContactCS's EncodeHeight). */
		ID3D11ShaderResourceView* GetContactLowSRV() const { return contactLow.srv.get(); }
		ID3D11ShaderResourceView* GetContactHighSRV() const { return contactHigh.srv.get(); }
		/** @brief Items 9a/9b: how far the stir has carried the fog, CARRY_TEXELS a side over the stir's window (FogCommon.hlsli). */
		ID3D11ShaderResourceView* GetCarrySRV() const { return carry[carryCurrent].srv.get(); }
		ID3D11Texture2D* GetDepthTexture() const { return depth.texture.get(); }
		ID3D11Texture2D* GetBedTexture() const { return bed.texture.get(); }              ///< For tests/FluidField
		ID3D11Texture2D* GetDrawFloorTexture() const { return drawFloor.texture.get(); }  ///< For tests/FluidField
		ID3D11Texture2D* GetTargetsTexture() const { return targets.texture.get(); }      ///< For tests/FluidField
		ID3D11Texture2D* GetColumnTexture() const { return column.texture.get(); }        ///< For tests/FluidField

	private:
		struct Layer
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};
		struct Buffer
		{
			winrt::com_ptr<ID3D11Buffer> buffer;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};
		/** @brief Matches FogCB in FogCommon.hlsli. */
		struct alignas(16) Constants
		{
			std::int32_t gridMin[2];
			std::int32_t prevGridMin[2];
			float cellSize, deltaTime;
			std::uint32_t resolution;
			float gravity, groundThickness, poolDepth, sourceRate, evaporateRate, fluxDamping;
			std::uint32_t bedAll, targetsAll;
			std::uint32_t pad;  ///< FogCB's SlotTiles start on a register
			std::int32_t slots[256 * 4];
			std::int32_t tileMin[2];
			std::int32_t landCell[2];
			std::uint32_t hasLand, moverCount, contactCount;
			float contactCell;
			std::int32_t contactMin[2];
			std::uint32_t contactResolution;
			float windX, windY, drift, time;
			float rain;
			float occlusionViewProj[16];
			float eye[3];
			std::uint32_t hasOcclusion;
			float slotYouth[256];  ///< 5g: FogCommon.hlsli SlotYouth, LandYouth, AnyYoung
			float landYouth[28];
			std::uint32_t anyYoung;
			float windPhase, storminess, fogginess;  ///< 5j: FogCommon.hlsli WindPhase, Storminess, Fogginess, WeatherFog
			float weatherFog, snowShare;
			std::uint32_t hasFlow, waterForms;  ///< 5j: FogCommon.hlsli HasFlow, WaterForms, FlowUV
			float flowUV[4];
			float windStrip;  ///< 5l4: FogCommon.hlsli WindStrip
			float sunDry;     ///< 5l13: FogCommon.hlsli SunDry, HasSunLight
			std::uint32_t hasSunLight;
		};
		static_assert(sizeof(Constants) == 1232 + 192 * 16 + 72 * 16 + 48);

		static Layer CreateLayer(ID3D11Device* device, std::uint32_t resolution, std::uint32_t slices, DXGI_FORMAT format, const NameFn& name, const char* label);
		static Buffer CreateMoverBuffer(ID3D11Device* device, const NameFn& name, const char* label);
		void BeginStep(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer, const FogGround& ground, const FogMovers& movers, Part a_part);
		/** @brief 5f2: the constants with the part's own last grid (cells new since it last ran are seeded), if not the beds'. */
		void UsePart(ID3D11DeviceContext* context, const StepParams& grid, Part a_part);
		/** @brief 5f2: a stir alone read this frame's splat; the flow next frame takes its own. */
		void ClearForce(ID3D11DeviceContext* context);
		void Bed(ID3D11DeviceContext* context, const FogGround& ground);
		void Targets(ID3D11DeviceContext* context);
		void Splat(ID3D11DeviceContext* context);
		void Drift(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer);
		void Swirl(ID3D11DeviceContext* context);
		void Carry(ID3D11DeviceContext* context);
		void Inputs(ID3D11DeviceContext* context, const FogLayerParams& layer);
		void Flux(ID3D11DeviceContext* context);
		void Depth(ID3D11DeviceContext* context);
		void Contact(ID3D11DeviceContext* context);
		void EndStep(ID3D11DeviceContext* context);
		/** @brief Binds, dispatches and unbinds; a_groupsX 0 covers the grid (a_slices groups deep), else that many groups. */
		void Dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, std::span<ID3D11ShaderResourceView* const> srvs, std::span<ID3D11UnorderedAccessView* const> uavs, std::uint32_t a_groupsX, std::uint32_t a_slices);

		std::uint32_t resolution = 0;
		/** @brief The ambient drift (FogDriftCS), DRIFT_TEXELS a side, a texel every 4 cells. */
		static constexpr std::uint32_t DRIFT_TEXELS = 128;
		/** @brief 9e: steps between drift updates; its eddies change over 15 s and more. Sooner when its window scrolls. */
		static constexpr std::uint32_t DRIFT_INTERVAL = 4;
		Layer drift;
		std::int32_t driftMin[2]{};
		std::uint32_t driftAge = DRIFT_INTERVAL;
		Layer bed, drawFloor, depth, column, force, contactLow, contactHigh;
		/** @brief Item 6a: per cell, the level each level flows into per direction (FogTargetsCS), two bits apiece. */
		Layer targets;
		/** @brief Item 6a: the ground last step's beds were built from; a change rebuilds the cells it touches. */
		std::array<std::int32_t, 256 * 4> lastSlots{};
		std::int32_t lastTileMin[2]{}, lastLandCell[2]{};
		std::uint32_t lastLandVersion = 0;
		ID3D11ShaderResourceView* lastLand = nullptr;
		float lastSnowShare = 0.0f;  ///< 5j
		ID3D11ShaderResourceView* lastFlow = nullptr;
		bool lastWaterForms = true;
		/** @brief 5k4: the wind's direction the exposure was baked for, and the turn (radians) that rebakes it (item F: ~10 deg). */
		bool lastWindy = false;
		float lastWindAngle = 0.0f;
		static constexpr float WIND_TURN = 0.1745f;
		/** @brief 5m3: this step's beds or targets can change (the ground or the grid moved; for the targets, or the wind turned):
		 * else their passes would rewrite what they hold. */
		bool bedDue = true, targetsDue = true;
		float lastCellSize = 0.0f;
		Layer flux[2];  ///< Ping-pong; flux[0] holds the step's result
		/** @brief Items 9a/9b (FogCommon.hlsli SWIRL_CELLS, CARRY_TEXELS); swirl[0] and pressure[0] hold each step's result. */
		static constexpr std::uint32_t SWIRL_CELLS = 128, CARRY_TEXELS = 256, PRESSURE_ITERATIONS = 20;
		/** @brief 9d: seconds without a pusher in the stir's window after which it sleeps (both fields long decayed). */
		static constexpr float STIR_SLEEP_SECONDS = 20.0f;
		Layer swirl[2], pressure[2], carry[2];
		std::uint32_t carryCurrent = 0;
		float stirIdle = STIR_SLEEP_SECONDS;  ///< Seconds since a pusher last reached the stir's window
		/** @brief Zeroes the stir's fields, so the draw reads no offset while it sleeps. */
		void ClearStir(ID3D11DeviceContext* context);
		Buffer pushers, contacts;
		std::uint32_t pusherCount = 0, contactCount = 0;
		winrt::com_ptr<ID3D11Buffer> constants;
		winrt::com_ptr<ID3D11SamplerState> sampler, wrapSampler;
		winrt::com_ptr<ID3D11ComputeShader> bedCS, targetsCS, splatCS, driftCS, swirlCS, pressureCS, projectCS, carryCS, inputsCS, fluxCS, depthCS, contactCS;
		std::int32_t prevGridMin[2]{};
		/** @brief 5f2: the grid the stir and the flow last ran on, and the constants this step uploaded. */
		std::int32_t partPrev[2][2]{};
		Constants stepConstants{};
		bool seeded = false;
	};
#pragma warning(pop)
}
