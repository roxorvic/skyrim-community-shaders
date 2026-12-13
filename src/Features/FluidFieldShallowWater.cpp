#include "FluidFieldShallowWater.h"

#include "../I18n/I18n.h"
#include "Features/RemoteControl/DevFlags.h"
#include "FluidField/Field.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"

#include "PBRWater.h"
#include "UnifiedWater.h"
#include "UnifiedWater/Flowmap.h"

#include <DirectXPackedVector.h>
#include <bit>
#include <vector>

#define I18N_KEY_PREFIX "feature.fluid_field_shallow_water."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	FluidFieldShallowWater::Settings,
	Enabled,
	RiverSpeed,
	WaveDamping,
	NoiseHeight,
	NoiseStill,
	NoiseLively,
	NoiseStillRate,
	NoiseLivelyRate,
	Particles,
	RippleHeight,
	FoamStrength,
	ReplaceVanillaFoam,
	SplashStrength,
	FallPush,
	WaterResolution,
	WaterSize,
	FarWater,
	FarWaterScale,
	MeshCutObstacles)

void FluidFieldShallowWater::DrawSettings()
{
	const auto tooltip = [](const char* a_text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	};
	const auto errorText = [](const char* a_text) { ImGui::TextColored(Menu::GetSingleton()->GetTheme().StatusPalette.Error, "%s", a_text); };

	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	tooltip(T(TKEY("enabled_tooltip"), "Simulates the water around the player: currents, waves, wakes and foam on PBR Water's water. Turning it off removes the simulation from the water shaders (they recompile once)."));
	if (waterShaderFailed)
		errorText(T(TKEY("water_shader_failed"), "Water shaders failed to compile, so the water layer is off. Check CommunityShaders.log."));
	if (waterResourceFailed)
		errorText(T(TKEY("water_resource_failed"), "Fluid Field could not create the water textures, so the water layer is off. Check CommunityShaders.log."));

	ImGui::SeparatorText(T(TKEY("water_flow"), "Flow"));
	ImGui::SliderFloat(T(TKEY("river_speed"), "River Speed"), &settings.RiverSpeed, 0.0f, 400.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("river_speed_tooltip"), "How fast rivers flow, from Unified Water's flowmap, in game units per second."));

	ImGui::SeparatorText(T(TKEY("water_look"), "Look"));
	ImGui::SliderFloat(T(TKEY("noise_height"), "Still Water Noise Height"), &settings.NoiseHeight, 0.0f, 40.0f, "%.1f cm", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("noise_height_tooltip"), "Height of the gentle swell that breaks up a surface that stands still, at full strength. The two shares below scale it by how lively the surface is. 0 turns it off."));
	ImGui::SliderFloat(T(TKEY("noise_still"), "Noise On A Still Surface"), &settings.NoiseStill, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("noise_lively"), "Noise On A Lively Surface"), &settings.NoiseLively, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("noise_share_tooltip"), "The share of the noise's height where the water's surface stands still, however fast the water runs under it, and where it is lively. A lively surface has its own relief, so it takes less."));
	ImGui::SliderFloat(T(TKEY("noise_still_rate"), "Still Surface"), &settings.NoiseStillRate, 0.0f, 50.0f, "%.1f cm/s", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("noise_lively_rate"), "Lively Surface"), &settings.NoiseLivelyRate, 0.0f, 50.0f, "%.1f cm/s", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("noise_rate_tooltip"), "How fast the water's level is changing: at the still rate or less the surface takes the still share of the noise, at the lively rate or more the lively share, and a blend in between."));
	ImGui::Checkbox(T(TKEY("particles"), "Water Particles"), &settings.Particles);
	tooltip(T(TKEY("particles_tooltip"), "Parcels of surface water round the camera, carried by the simulated flow and over the rocks: fine ripples drawn out along the flow, and sheets of water over low rocks and through narrow gaps."));
	ImGui::SliderFloat(T(TKEY("ripple_height"), "Fine Ripple Height"), &settings.RippleHeight, 0.0f, 10.0f, "%.1f cm", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("ripple_height_tooltip"), "Height of one particle's ripple. Many overlap, so the surface stands a few times higher."));
	ImGui::SliderFloat(T(TKEY("foam_strength"), "Foam"), &settings.FoamStrength, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("foam_strength_tooltip"), "Foam made by the simulated water where it hits obstacles, breaks over rapids, and around wakes, splashes and waterfalls. It drifts with the flow and fades."));
	ImGui::Checkbox(T(TKEY("replace_vanilla_foam"), "Replace Vanilla Foam"), &settings.ReplaceVanillaFoam);
	tooltip(T(TKEY("replace_vanilla_foam_tooltip"), "Hides vanilla's placed rapids foam, splash and spray effects where the water is simulated."));

	ImGui::SeparatorText(T(TKEY("water_interaction"), "Interaction"));
	ImGui::TextWrapped("%s", T(TKEY("wake_note"), "Wake strength follows PBR Water's Ripples tab."));
	ImGui::SliderFloat(T(TKEY("splash_strength"), "Splash Strength"), &settings.SplashStrength, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("splash_strength_tooltip"), "How hard jumping or falling into the water, or climbing out of it, pushes the water."));
	ImGui::SliderFloat(T(TKEY("fall_push"), "Falls Push"), &settings.FallPush, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	tooltip(T(TKEY("fall_push_tooltip"), "How much water waterfalls pour into the water they land in, and how much they foam it."));

	if (ImGui::CollapsingHeader(T(TKEY("quality"), "Quality"))) {
		ImGui::PushID("QualitySection");
		ImGui::SeparatorText(T(TKEY("water_quality"), "Water"));
		const auto waterResolutionLabel = std::format("{0} x {0}", settings.WaterResolution);
		if (ImGui::BeginCombo(T(TKEY("water_resolution"), "Water Resolution"), waterResolutionLabel.c_str())) {
			for (const uint resolution : FluidFieldSim::Field::GRID_RESOLUTIONS) {
				const auto label = std::format("{0} x {0}", resolution);
				if (ImGui::Selectable(label.c_str(), resolution == settings.WaterResolution)) {
					settings.WaterResolution = resolution;
					waterResourceFailed = false;
				}
			}
			ImGui::EndCombo();
		}
		tooltip(T(TKEY("water_resolution_tooltip"), "Texels per side of each water level. Higher shows finer detail and costs more GPU time."));
		ImGui::SliderFloat(T(TKEY("water_size"), "Water Size"), &settings.WaterSize, FluidFieldSim::Field::MIN_GRID_SIZE, FluidFieldSim::Field::MAX_GRID_SIZE, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("water_size_tooltip"), "Width of the detailed water around the player, in game units: obstacles, bed detail and wakes."));
		ImGui::Text(T(TKEY("water_cell_size"), "Water cell size: %.1f units"), GetWaterCellSize());
		ImGui::Checkbox(T(TKEY("far_water"), "Far Water"), &settings.FarWater);
		tooltip(T(TKEY("far_water_tooltip"), "A coarser water simulation around the detailed one, so rivers flow and churn further out before vanilla takes over."));
		ImGui::SliderFloat(T(TKEY("far_water_scale"), "Far Water Scale"), &settings.FarWaterScale, 2.0f, 8.0f, "%.1fx", ImGuiSliderFlags_AlwaysClamp);
		tooltip(T(TKEY("far_water_scale_tooltip"), "How much wider the far water is than the detailed water, at the same resolution."));

		ImGui::SeparatorText(T(TKEY("depth_map"), "Bed and Obstacles"));
		ImGui::Checkbox(T(TKEY("mesh_cut"), "Cut Meshes at the Water Line"), &settings.MeshCutObstacles);
		tooltip(T(TKEY("mesh_cut_tooltip"), "Finds pillars, posts, walls and boats by cutting their meshes at the water height. Rays then only measure the bed."));
		ImGui::PopID();
	}

	if (Util::Button(T(TKEY("restore_defaults"), "Restore Defaults")))
		FeatureListRenderer::RunFeatureCommand(this, [this] { RestoreDefaultSettings(); });
}

void FluidFieldShallowWater::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const char* views[] = {
		T(TKEY("debug_off"), "Off"),
		T(TKEY("debug_height_layers"), "Height Layers"),
		T(TKEY("debug_fluid_height"), "Fluid Field Height"),
		T(TKEY("debug_fluid_bed"), "Water Depth"),
		T(TKEY("debug_edge_test"), "Waterline Test"),
		T(TKEY("debug_sim_bed"), "Sim Bed vs Ground"),
		T(TKEY("debug_carried_checker"), "Carried Checker"),
		T(TKEY("debug_sim_turbulence"), "Turbulence"),
		T(TKEY("debug_particles"), "Water Particles"),
	};
	ImGui::Combo(T(TKEY("debug_view"), "Debug View"), &debugView, views, IM_ARRAYSIZE(views));
	if (Util::Button(T(TKEY("debug_probe"), "Log Probe")))
		probeWanted = true;
	ImGui::Checkbox(T(TKEY("bed_capture"), "Bed From Depth Capture"), &bedFromCapture);
	ImGui::Text(T(TKEY("null_srv_dispatches"), "Dispatches with an unbound input: %llu"), static_cast<unsigned long long>(FluidFieldSim::ShallowWaterSolver::GetNullSRVDispatches()));
}

#undef I18N_KEY_PREFIX

FluidFieldShallowWater::Settings FluidFieldShallowWater::Sanitize(Settings a_settings)
{
	using FluidFieldSim::Field;
	const Settings defaults{};

	if (std::ranges::find(Field::GRID_RESOLUTIONS, a_settings.WaterResolution) == Field::GRID_RESOLUTIONS.end())
		a_settings.WaterResolution = defaults.WaterResolution;
	a_settings.WaterSize = std::isfinite(a_settings.WaterSize) ? std::clamp(a_settings.WaterSize, Field::MIN_GRID_SIZE, Field::MAX_GRID_SIZE) : defaults.WaterSize;
	a_settings.FarWaterScale = std::isfinite(a_settings.FarWaterScale) ? std::clamp(a_settings.FarWaterScale, 2.0f, 8.0f) : defaults.FarWaterScale;
	a_settings.WaveDamping = std::isfinite(a_settings.WaveDamping) ? std::clamp(a_settings.WaveDamping, 0.0f, 5.0f) : defaults.WaveDamping;
	a_settings.SplashStrength = std::isfinite(a_settings.SplashStrength) ? std::clamp(a_settings.SplashStrength, 0.0f, 3.0f) : defaults.SplashStrength;
	a_settings.FallPush = std::isfinite(a_settings.FallPush) ? std::clamp(a_settings.FallPush, 0.0f, 3.0f) : defaults.FallPush;
	a_settings.RiverSpeed = std::isfinite(a_settings.RiverSpeed) ? std::clamp(a_settings.RiverSpeed, 0.0f, 400.0f) : defaults.RiverSpeed;
	a_settings.NoiseHeight = std::isfinite(a_settings.NoiseHeight) ? std::clamp(a_settings.NoiseHeight, 0.0f, 40.0f) : defaults.NoiseHeight;
	a_settings.NoiseStill = std::isfinite(a_settings.NoiseStill) ? std::clamp(a_settings.NoiseStill, 0.0f, 1.0f) : defaults.NoiseStill;
	a_settings.NoiseLively = std::isfinite(a_settings.NoiseLively) ? std::clamp(a_settings.NoiseLively, 0.0f, 1.0f) : defaults.NoiseLively;
	a_settings.NoiseStillRate = std::isfinite(a_settings.NoiseStillRate) ? std::clamp(a_settings.NoiseStillRate, 0.0f, 50.0f) : defaults.NoiseStillRate;
	a_settings.RippleHeight = std::isfinite(a_settings.RippleHeight) ? std::clamp(a_settings.RippleHeight, 0.0f, 10.0f) : defaults.RippleHeight;
	a_settings.NoiseLivelyRate = std::isfinite(a_settings.NoiseLivelyRate) ? std::clamp(a_settings.NoiseLivelyRate, 0.0f, 50.0f) : defaults.NoiseLivelyRate;
	a_settings.FoamStrength = std::isfinite(a_settings.FoamStrength) ? std::clamp(a_settings.FoamStrength, 0.0f, 3.0f) : defaults.FoamStrength;
	return a_settings;
}

void FluidFieldShallowWater::LoadSettings(json& o_json)
{
	try {
		settings = o_json;
	} catch (const json::exception& e) {
		logger::warn("[Fluid Field] Malformed Shallow Water settings, using defaults: {}", e.what());
		settings = {};
	}
	settings = Sanitize(settings);
	if (!shadersEnabled)
		shadersEnabled = settings.Enabled;
}

void FluidFieldShallowWater::SaveSettings(json& o_json)
{
	o_json = settings;
}

void FluidFieldShallowWater::RestoreDefaultSettings()
{
	settings = {};
	if (!shadersEnabled)
		shadersEnabled = settings.Enabled;
}

void FluidFieldShallowWater::PostPostLoad()
{
	FluidFieldSim::Field::Get().RegisterListeners();
}

void FluidFieldShallowWater::ClearShaderCache()
{
	// Both levels: they compile their own copies of the passes (recompiled on their next step)
	nearWater.solver.ReleaseShaders();
	farWater.solver.ReleaseShaders();
	particles.ReleaseShaders();
	bedCapture.ReleaseShaders();
	waterShaderFailed = false;
}

void FluidFieldShallowWater::CopyCreekGeometries(std::vector<RE::NiPointer<RE::BSGeometry>>& a_out) const
{
	std::lock_guard lock(creekMutex);
	a_out = activeCreekGeoms;
}

void FluidFieldShallowWater::MarkCreekDrawn(uint32_t a_frame)
{
	creekDrawnFrame.store(a_frame, std::memory_order_relaxed);
}

bool FluidFieldShallowWater::IsCreekDrawnRecently(uint32_t a_frame) const
{
	const uint32_t drawn = creekDrawnFrame.load(std::memory_order_relaxed);
	return drawn > 0 && a_frame >= drawn && a_frame - drawn <= 30;
}

void FluidFieldShallowWater::Release()
{
	for (auto* level : { &nearWater, &farWater }) {
		if (level->solver.HasResources() || level->solver.HasShaders()) {
			level->solver.ReleaseResources();
			level->solver.ReleaseShaders();
		}
		level->map.Clear();
		level->awaitingMap = true;
		level->resourceFailed = false;
	}
	particles.Release();
	for (auto& staging : cameraStaging)
		staging = nullptr;
	cameraSurfaceFrame = UINT32_MAX;
	wakeSources.Clear();
	fallSources.Clear();
	reaches.Clear();
	{
		std::lock_guard lock(creekMutex);
		activeCreekGeoms.clear();
	}
	creekDrawnFrame.store(0, std::memory_order_relaxed);
	flowStaging = nullptr;
	flowStagingSize[0] = flowStagingSize[1] = 0;
	flowPending = false;
	reachFlowVersion = 0;
	vanillaFoam.RestoreAll();
	waterShaderData = {};
	if (meshCut.GetFineSpacing() > 0.0f)
		meshCut.Clear();
	bedCapture.Release();
	if (auto* context = globals::d3d::context) {
		ID3D11ShaderResourceView* nulls[6] = {};
		context->PSSetShaderResources(DETAIL_SLOT, 1, nulls);
		context->VSSetShaderResources(DETAIL_SLOT, 1, nulls);
		context->CSSetShaderResources(DETAIL_SLOT, 1, nulls);
		context->PSSetShaderResources(56, 4, nulls);
		context->VSSetShaderResources(56, 4, nulls);
		context->CSSetShaderResources(56, 4, nulls);
		context->VSSetShaderResources(70, 2, nulls);
		context->CSSetShaderResources(70, 2, nulls);
	}
}

bool FluidFieldShallowWater::IsActive() const
{
	return loaded && settings.Enabled && globals::features::pbrWater.loaded;
}

void FluidFieldShallowWater::Prepass()
{
	const bool debugWanted = IsActive() && debugView != 0;
	if (debugWanted != debugCompiled) {
		debugCompiled = debugWanted;
		globals::shaderCache->Clear(RE::BSShader::Type::Water);
		globals::features::pbrWater.ClearShaderCache();  // his compute shaders carry the define too
	}
	if (shadersEnabled && *shadersEnabled != settings.Enabled) {  // FLUID_FIELD is compiled in or out
		shadersEnabled = settings.Enabled;
		globals::shaderCache->Clear(RE::BSShader::Type::Water);
		if (globals::features::pbrWater.loaded)
			globals::features::pbrWater.ClearShaderCache();
	}
	auto& field = FluidFieldSim::Field::Get();
	if (!IsActive()) {
		// Released once, so disabled costs nothing
		if (!released) {
			Release();
			released = true;
		}
		field.ReleaseIfUnused();
		return;
	}
	released = false;

	const FluidFieldSim::Field::PrepassScope scope(*this);
	if (!scope.IsReady())
		return;

	// Every load leaves the player somewhere new: find the bed again and start the water from rest
	const bool reset = field.ConsumeLoad(seenLoads);
	if (reset) {
		meshCut.Clear();
		bedCapture.Invalidate();
	}
	const auto& water = field.GetWater();
	{
		std::lock_guard lock(creekMutex);
		activeCreekGeoms.clear();
		for (const auto& creek : water.GetCreeks())
			if (creek.geometry)
				activeCreekGeoms.push_back(creek.geometry);
	}
	const auto playerPos = field.GetPlayerPosition();
	if (settings.MeshCutObstacles && !bedFromCapture) {
		ZoneScopedN("FluidField - Mesh Cut");
		globals::profiler->BeginPass("FluidField::Mesh Cut");
		meshCut.Update(water, GetObstacleSpacing());
		globals::profiler->EndPass();
	} else if (meshCut.GetFineSpacing() > 0.0f) {
		meshCut.Clear();
	}

	auto context = globals::d3d::context;
	if (reset) {
		ZoneScopedN("FluidField - Reset");
		TracyD3D11Zone(globals::state->tracyCtx, "FluidField - Reset");
		globals::profiler->BeginPass("FluidField::Reset");
		for (auto* level : { &nearWater, &farWater }) {
			level->solver.Reset();
			level->map.Clear();
			level->awaitingMap = true;
		}
		wakeSources.Clear();
		reaches.Clear();  // A load can change the worldspace; the cache's tiles are per worldspace
		flowPending = false;
		reachFlowVersion = 0;
		particles.Reset();
		waterFade = 0.0f;
		waterShaderData.Enabled = 0;
		waterShaderData.FarEnabled = 0;
		globals::profiler->EndPass();
	}

	const float deltaTime = field.GetDeltaTime();
	if (!(deltaTime > 0.0f)) {
		// Paused: keep showing the last water outputs
		BindWaterOutputs(context);
		return;
	}

	ZoneScopedN("FluidField - Water Step");
	TracyD3D11Zone(globals::state->tracyCtx, "FluidField - Water Step");
	StepWater(context, nearWater, true, settings.WaterResolution, settings.WaterSize, playerPos, deltaTime);
	// Ease the simulated water in once it has outputs, rather than switching from vanilla at once
	const bool spinningUp = nearWater.spinUp || (settings.FarWater && farWater.spinUp);  // R8: vanilla shows until both settled
	waterFade = waterShaderData.Enabled && !spinningUp ? std::min(1.0f, waterFade + deltaTime / FADE_IN_SECONDS) : 0.0f;
	if (settings.FarWater) {
		// R6 two-way nesting: the far level takes the near level's water where the near level covers it, clear of its sponge
		// (false: one-way, the far level runs its own copy of the river under the near level)
		constexpr bool NEST_RESTRICT = true;
		// shortcut: whole Far Water Scales only (the default 8); a fractional one would need area-weighted overlaps
		if (NEST_RESTRICT && waterShaderData.Enabled && waterShaderData.FarEnabled && settings.FarWaterScale == std::round(settings.FarWaterScale)) {
			const float nearCell = settings.WaterSize / static_cast<float>(settings.WaterResolution);
			globals::profiler->BeginPass("FluidFieldShallowWater::Water Restrict");
			farWater.solver.Restrict(context, nearWater.solver, static_cast<uint32_t>(settings.FarWaterScale), static_cast<uint32_t>(std::ceil(NEAR_SPONGE_WIDTH / nearCell)));
			globals::profiler->EndPass();
		}
		StepWater(context, farWater, false, settings.WaterResolution, settings.WaterSize * settings.FarWaterScale, playerPos, deltaTime);
	} else if (farWater.solver.HasResources()) {
		farWater.solver.ReleaseResources();
		farWater.solver.ReleaseShaders();
		farWater.map.Clear();
		farWater.awaitingMap = true;
		waterShaderData.FarEnabled = 0;
	}
	UpdateParticles(context, deltaTime);
	BindWaterOutputs(context);
	ReadCameraSurface(context);
	if (probeWanted) {
		probeWanted = false;
		LogProbe(context);
	}
	{
		// D22: the falls over the whole simulated area, far level included
		const float simulated = 0.5f * (settings.FarWater ? settings.WaterSize * settings.FarWaterScale : settings.WaterSize);
		fallSources.Update(water, playerPos.x, playerPos.y, simulated, &field.GetLandscape());
	}
	if (settings.ReplaceVanillaFoam) {
		// The simulated area, less the fade toward vanilla at its edge
		const float simulated = 0.5f * (settings.FarWater ? settings.WaterSize * settings.FarWaterScale : settings.WaterSize) * 0.85f;
		vanillaFoam.Update(water, playerPos.x, playerPos.y, simulated, IsCreekDrawnRecently(globals::state->frameCount));
	} else if (vanillaFoam.GetHiddenCount() > 0) {
		vanillaFoam.RestoreAll();
	}
	globals::state->UpdateSharedData(true, false);  // the water draws read this frame's placement
}

namespace
{
	void NameResource(ID3D11DeviceChild* a_object, const char* a_name)
	{
		Util::SetResourceName(a_object, "%s", a_name);
	}

	/** @brief A falls entry's body by the level histogram FallSums made (LEVEL_WATCH): its cells, its median surface over vanilla's (u, to a bin) and the share of them over BODY_HIGH. */
	struct BodyLevel
	{
		uint32_t cells = 0;
		float median = 0.0f;
		float high = 0.0f;
	};

	constexpr float BODY_HIGH = 32.0f;  // The edge of bin LEVEL_ZERO + 2
	static_assert(BODY_HIGH == 2 * FluidFieldSim::ShallowWaterSolver::LEVEL_BIN);

	BodyLevel BodyLevelOf(const uint32_t* a_bins)
	{
		using Solver = FluidFieldSim::ShallowWaterSolver;
		BodyLevel body;
		for (uint32_t b = 0; b < Solver::LEVEL_BINS; b++)
			body.cells += a_bins[b];
		if (body.cells == 0)
			return body;
		uint32_t seen = 0, high = 0;
		bool found = false;
		for (uint32_t b = 0; b < Solver::LEVEL_BINS; b++) {
			seen += a_bins[b];
			if (!found && 2 * static_cast<uint64_t>(seen) >= body.cells) {
				body.median = (static_cast<float>(b) - static_cast<float>(Solver::LEVEL_ZERO) + 0.5f) * Solver::LEVEL_BIN;
				found = true;
			}
			if (b >= Solver::LEVEL_ZERO + 2)
				high += a_bins[b];
		}
		body.high = static_cast<float>(high) / static_cast<float>(body.cells);
		return body;
	}

	ID3D11ComputeShader* CompileWaterShader(const wchar_t* a_fileName)
	{
		const auto path = std::filesystem::path("Data\\Shaders\\FluidField") / a_fileName;
		// The switches the solver mirrors come from it, so the two cannot disagree (Switches.hlsli fails the compile instead)
		using Solver = FluidFieldSim::ShallowWaterSolver;
		const std::vector<std::pair<const char*, const char*>> defines{ { "SWE_FALL_EXACT", Solver::FALL_EXACT ? "1" : "0" }, { "SWE_FALL_BANK", Solver::FALL_BANK ? "1" : "0" },
			{ "SWE_BRINK_RIM", !Solver::BRINK_RIM ? "0" : Solver::BRINK_RIM_LAST ? "2" :
																				   "1" },
			{ "SWE_FILM_SOAK", Solver::FILM_SOAK ? "1" : "0" }, { "SWE_RIM_NOTCH", Solver::RIM_NOTCH ? "1" : "0" },
			{ "SWE_LANDING_WET", Solver::LANDING_WET ? "1" : "0" }, { "SWE_LEVEL_WATCH", Solver::LEVEL_WATCH ? "1" : "0" },
			{ "SWE_LANDING_SPLIT", Solver::LANDING_SPLIT ? "1" : "0" }, { "SWE_LANDING_WIDTH", Solver::LANDING_WIDTH ? "1" : "0" },
			{ "SWE_LANDING_WAVES", Solver::LANDING_WAVES ? "1" : "0" } };
		winrt::com_ptr<ID3DBlob> blob;
		auto* shader = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), defines, "cs_5_0", "main", blob.put()));
		FluidFieldSim::ShallowWaterSolver::RecordDeclaredSRVs(shader, blob.get());
		return shader;
	}
}

void FluidFieldShallowWater::UpdateParticles(ID3D11DeviceContext* a_context, float a_deltaTime)
{
	waterShaderData.DetailTexel = 0.0f;
	if (!settings.Particles || !waterShaderData.Enabled)
		return;
	ZoneScopedN("FluidField - Water Particles");
	globals::profiler->BeginPass("FluidFieldShallowWater::Water Particles");
	constexpr float UNITS_PER_METRE = 70.0f;
	const auto camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	const FluidFieldSim::WaterParticles::FrameParams params{
		.surface = nearWater.solver.GetSurfaceSRV(),
		.flow = nearWater.solver.GetFlowSRV(),
		.bed = nearWater.solver.GetBedSRV(),
		.falls = nearWater.solver.GetFallCurrentSRV(),
		.fallCount = static_cast<uint32_t>(std::min<std::size_t>(fallCurrents.size(), FluidFieldSim::ShallowWaterSolver::MAX_FALL_CURRENTS)),
		.map = nearWater.solver.GetMapSRV(),
		.mapRes = nearWater.solver.GetMapResolution(),
		.mapSpacing = FluidFieldSim::WaterMapBuilder::MAP_SPACING,
		.gridMin = { waterShaderData.GridMin[0], waterShaderData.GridMin[1] },
		.gridRes = waterShaderData.GridRes,
		.cellSize = waterShaderData.CellSize,
		.bedRes = nearWater.solver.GetObstacleResolution(),
		.bedSpacing = GetObstacleSpacing(),
		.refZ = waterShaderData.RefZ,
		.gravity = FluidFieldSim::WaterParams().gravity,
		.deltaTime = a_deltaTime,
		.centre = { camera.x, camera.y },
		.rippleHeight = settings.RippleHeight * 0.01f * UNITS_PER_METRE
	};
	if (particles.Update(globals::d3d::device, a_context, params, NameResource, CompileWaterShader)) {
		waterShaderData.DetailOrigin[0] = particles.GetWindowMin()[0];
		waterShaderData.DetailOrigin[1] = particles.GetWindowMin()[1];
		waterShaderData.DetailTexel = FluidFieldSim::WaterParticles::DETAIL_TEXEL;
		waterShaderData.DetailRes = FluidFieldSim::WaterParticles::DETAIL_RES;
	}
	globals::profiler->EndPass();
}

bool FluidFieldShallowWater::EnsureWater(WaterLevel& a_level, uint32_t a_resolution, float a_size, bool a_obstacles)
{
	if (waterShaderFailed || a_level.resourceFailed)
		return false;

	const uint mapResolution = FluidFieldSim::WaterMapBuilder::ResolutionFor(a_size);
	// Only the near level takes fine obstacles; the far one keeps a minimal, empty obstacle texture
	const uint obstacleResolution = a_obstacles ? GetBedResolution() : 16u;
	auto& levelSolver = a_level.solver;
	if (levelSolver.GetResolution() != a_resolution || levelSolver.GetMapResolution() != mapResolution || levelSolver.GetObstacleResolution() != obstacleResolution) {
		try {
			levelSolver.CreateResources(globals::d3d::device, a_resolution, mapResolution, obstacleResolution, NameResource);
		} catch (const winrt::hresult_error& e) {
			logger::error("[Fluid Field] Failed to create water GPU resources: {}", winrt::to_string(e.message()));
			levelSolver.ReleaseResources();
			a_level.resourceFailed = true;
			waterResourceFailed = true;
			return false;
		}
		a_level.map.Clear();
		a_level.awaitingMap = true;
	}

	if (!levelSolver.HasShaders()) {
		const bool compiled = levelSolver.CompileShaders(CompileWaterShader);
		if (!compiled) {
			logger::error("[Fluid Field] Water compute shaders failed to compile; the water layer stays off");
			levelSolver.ReleaseShaders();
			waterShaderFailed = true;
			return false;
		}
	}
	return true;
}

std::array<float, FluidFieldSim::MeshCut::BLOCK * FluidFieldSim::MeshCut::BLOCK * 4> FluidFieldShallowWater::ComposeObstacleBlock(int32_t a_originX, int32_t a_originY,
	const FluidFieldSim::LandscapeCache& a_landscape, const FluidFieldSim::WaterSurfaces& a_water, bool& a_content) const
{
	constexpr int32_t n = FluidFieldSim::MeshCut::BLOCK;
	constexpr float NO_WATER = -std::numeric_limits<float>::infinity();
	const float spacing = GetObstacleSpacing();
	std::array<float, n * n * 4> texels{};
	a_content = false;
	const auto level = [&](float a_x, float a_y) {
		float surface = 0.0f;
		return a_water.SampleHeight(a_x, a_y, surface) != FluidFieldSim::WaterSurfaces::Source::None ? surface : NO_WATER;
	};
	// The water's level once for the block where its corners and middle agree: nearly every block lies in one water plane
	const float west = static_cast<float>(a_originX) * spacing, south = static_cast<float>(a_originY) * spacing, size = static_cast<float>(n) * spacing;
	const float corner = level(west, south);
	const bool oneLevel = level(west + size, south) == corner && level(west, south + size) == corner && level(west + size, south + size) == corner &&
	                      level(west + 0.5f * size, south + 0.5f * size) == corner;
	for (int32_t j = 0; j < n; j++) {
		for (int32_t i = 0; i < n; i++) {
			const int32_t fx = a_originX + i;
			const int32_t fy = a_originY + j;
			const float x = (static_cast<float>(fx) + 0.5f) * spacing, y = (static_cast<float>(fy) + 0.5f) * spacing;
			float* texel = &texels[static_cast<std::size_t>(j * n + i) * 4];
			texel[1] = static_cast<float>(fx);
			texel[2] = static_cast<float>(fy);
			const auto spans = settings.MeshCutObstacles ? meshCut.GetSpans(fx, fy) : std::span<const FluidFieldSim::MeshCut::Span>();
			const float water = oneLevel ? corner : level(x, y);
			// Dry land with no mesh on it: kind 0, the water map's bed
			if (water == NO_WATER && spans.empty())
				continue;
			bedMeshPoints += spans.empty() ? 0 : 1;
			bedDryMeshPoints += !spans.empty() && water == NO_WATER ? 1 : 0;
			float landscape = std::numeric_limits<float>::quiet_NaN();
			if (!a_landscape.SampleSurface(x, y, landscape))
				landscape = std::numeric_limits<float>::quiet_NaN();
			bool rock = false;
			const float bed = FluidFieldSim::MeshCut::ResolveBed(spans, landscape, water, rock);
			if (!std::isfinite(bed))
				continue;
			texel[0] = bed;
			texel[3] = rock ? 2.0f : 1.0f;
			a_content = true;
		}
	}
	return texels;
}

void FluidFieldShallowWater::UpdateBed(ID3D11DeviceContext* a_context, const RE::NiPoint3& a_playerPos, const FluidFieldSim::LandscapeCache& a_landscape,
	const FluidFieldSim::WaterSurfaces& a_water)
{
	if (const bool flag = DEV_FLAG("FluidField.MeshCutBed"); flag != meshCutBedFlag) {
		meshCutBedFlag = flag;
		bedFromCapture = !flag;
	}
	if (bedFromCapture != bedFromCaptureUsed) {
		// The other producer's texels must not linger: start the lattice empty
		bedFromCaptureUsed = bedFromCapture;
		nearWater.solver.ClearObstacles(a_context);
		residentMeshBlocks.clear();
		composedBedBlocks.clear();
		pendingBedBlocks.clear();
		meshWindowCentre[0] = meshWindowCentre[1] = INT32_MIN;
		bedCapture.Invalidate();
	}
	if (bedFromCapture) {
		ZoneScopedN("FluidField - Bed Capture");
		if (nearWater.solver.ObstaclesNeedClear())
			bedCapture.Invalidate();
		const float spacing = GetObstacleSpacing();
		const FluidFieldSim::BedCapture::Inputs inputs{ .waterMap = nearWater.solver.GetMapSRV(), .mapRes = nearWater.solver.GetMapResolution(), .mapSpacing = FluidFieldSim::WaterMapBuilder::MAP_SPACING, .mapVersion = nearMapVersion, .mapLandscapeVersion = nearMapLandscapeVersion, .landscapeVersion = a_landscape.GetVersion(), .obstacleRes = nearWater.solver.GetObstacleResolution(), .spacing = spacing, .playerX = a_playerPos.x, .playerY = a_playerPos.y, .meshes = settings.MeshCutObstacles };
		const uint64_t resolves = bedCapture.GetResolves();
		if (bedCapture.Update(a_context, nearWater.solver.GetObstacleUAV(a_context, spacing), a_water, inputs)) {
			if (bedCapture.GetResolves() != resolves)
				nearWater.solver.BedChanged();
			return;
		}
		bedFromCapture = bedFromCaptureUsed = false;  // shaders failed: MeshCut's path from the next frame
		nearWater.solver.ClearObstacles(a_context);
	}
	globals::profiler->BeginPass("FluidField::Mesh Cut Bed Upload");
	UploadObstacles(a_context, a_playerPos, a_landscape, a_water);
	globals::profiler->EndPass();
}

void FluidFieldShallowWater::UploadObstacles(ID3D11DeviceContext* a_context, const RE::NiPoint3& a_playerPos, const FluidFieldSim::LandscapeCache& a_landscape,
	const FluidFieldSim::WaterSurfaces& a_water)
{
	constexpr int32_t n = FluidFieldSim::MeshCut::BLOCK;
	/** CPU time composing blocks may take in one update; a full window is about a quarter of a second of it. */
	constexpr double TIME_BUDGET_MS = 0.75;
	const float spacing = GetObstacleSpacing();
	const auto blockKey = [](int32_t a_originX, int32_t a_originY) {
		return (static_cast<uint64_t>(static_cast<uint32_t>(a_originX)) << 32) | static_cast<uint32_t>(a_originY);
	};
	const auto keyOrigin = [](uint64_t a_key) {
		return std::pair{ static_cast<int32_t>(a_key >> 32), static_cast<int32_t>(static_cast<uint32_t>(a_key)) };
	};

	// Blocks stay inside the texture's window less a block, so no two share a texel of the wrapped texture
	const int32_t windowHalf = static_cast<int32_t>(nearWater.solver.GetObstacleResolution() / 2) - n;
	const int32_t centreX = static_cast<int32_t>(std::floor(a_playerPos.x / spacing / n)) * n;
	const int32_t centreY = static_cast<int32_t>(std::floor(a_playerPos.y / spacing / n)) * n;
	const auto inWindow = [&](int32_t a_x, int32_t a_y) {
		return std::abs(a_x - centreX) <= windowHalf && std::abs(a_y - centreY) <= windowHalf;
	};

	const int32_t rescanDistance = std::max(windowHalf / 8, n);
	bool rescan = meshWindowCentre[0] == INT32_MIN || std::abs(centreX - meshWindowCentre[0]) >= rescanDistance || std::abs(centreY - meshWindowCentre[1]) >= rescanDistance;
	if (nearWater.solver.ObstaclesNeedClear() || meshCut.WasCleared()) {
		nearWater.solver.ClearObstacles(a_context);
		residentMeshBlocks.clear();
		composedBedBlocks.clear();
		rescan = true;
	}
	// The bed is the landscape, the water's planes and the meshes together: a change of any redoes every block (those on
	// the GPU stay until theirs is done)
	const uint64_t inputVersion = a_water.GetSignature() ^ (a_landscape.GetVersion() << 40) ^ (settings.MeshCutObstacles ? 1ull : 0ull);
	if (inputVersion != bedInputVersion) {
		bedInputVersion = inputVersion;
		composedBedBlocks.clear();
		rescan = true;
	}
	for (const auto& [x, y] : meshCut.TakeDirtyBlocks()) {
		if (composedBedBlocks.erase(blockKey(x, y)) > 0)
			rescan = true;
	}

	if (rescan) {
		std::erase_if(residentMeshBlocks, [&](uint64_t a_key) { return !inWindow(keyOrigin(a_key).first, keyOrigin(a_key).second); });
		std::erase_if(composedBedBlocks, [&](uint64_t a_key) { return !inWindow(keyOrigin(a_key).first, keyOrigin(a_key).second); });
		pendingBedBlocks.clear();
		for (int32_t y = centreY - windowHalf; y <= centreY + windowHalf; y += n) {
			for (int32_t x = centreX - windowHalf; x <= centreX + windowHalf; x += n) {
				if (!composedBedBlocks.contains(blockKey(x, y)))
					pendingBedBlocks.emplace_back(x, y);
			}
		}
		// Farthest first: taken from the back, the water round the player gets its bed first
		const auto distance = [&](const std::pair<int32_t, int32_t>& a_block) {
			return std::max(std::abs(a_block.first - centreX), std::abs(a_block.second - centreY));
		};
		std::ranges::sort(pendingBedBlocks, [&](const auto& l, const auto& r) { return distance(l) > distance(r); });
		meshWindowCentre[0] = centreX;
		meshWindowCentre[1] = centreY;
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(TIME_BUDGET_MS);
	while (!pendingBedBlocks.empty() && std::chrono::steady_clock::now() < deadline) {
		const auto [x, y] = pendingBedBlocks.back();
		pendingBedBlocks.pop_back();
		const uint64_t key = blockKey(x, y);
		bool content = false;
		const auto texels = ComposeObstacleBlock(x, y, a_landscape, a_water, content);
		// A block that lost its content is uploaded once more, empty
		if (content || residentMeshBlocks.contains(key))
			nearWater.solver.UploadObstacleBlock(a_context, x, y, n, texels.data(), spacing);
		if (content)
			residentMeshBlocks.insert(key);
		else
			residentMeshBlocks.erase(key);
		composedBedBlocks.insert(key);
	}
}

FluidFieldShallowWater::WaterShaderData FluidFieldShallowWater::GetCommonBufferData() const
{
	if (!IsActive())
		return {};
	WaterShaderData data = waterShaderData;
	data.Fade = waterFade;
	return data;
}

std::array<ID3D11ShaderResourceView*, 4> FluidFieldShallowWater::WaterOutputSRVs() const
{
	const bool hasFar = waterShaderData.FarEnabled != 0;
	return { nearWater.solver.GetSurfaceSRV(), nearWater.solver.GetFlowSRV(), hasFar ? farWater.solver.GetSurfaceSRV() : nullptr,
		hasFar ? farWater.solver.GetFlowSRV() : nullptr };
}

void FluidFieldShallowWater::ReadCameraSurface(ID3D11DeviceContext* a_context)
{
	auto* surface = nearWater.solver.GetSurfaceTexture();
	if (!surface || !waterShaderData.Enabled || waterShaderData.GridRes == 0)
		return;
	const auto copyTexel = [&](uint32_t a_slot, const D3D11_BOX& a_box) {
		a_context->CopySubresourceRegion(cameraStaging[a_slot].get(), 0, 0, 0, 0, surface, 0, &a_box);
	};
	for (auto& staging : cameraStaging) {
		if (staging)
			continue;
		const D3D11_TEXTURE2D_DESC desc{ .Width = 1, .Height = 1, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_STAGING, .BindFlags = 0, .CPUAccessFlags = D3D11_CPU_ACCESS_READ, .MiscFlags = 0 };
		if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, staging.put())))
			return;
		Util::SetResourceName(staging.get(), "FluidFieldShallowWater::CameraSurface");
	}
	// The oldest copy, if the GPU is done with it
	const uint32_t oldest = (cameraSlot + 1) % CAMERA_RING;
	if (auto& copy = cameraCopies[oldest]; copy.pending) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (a_context->Map(cameraStaging[oldest].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) == S_OK) {
			const auto* texel = static_cast<const std::uint16_t*>(mapped.pData);
			cameraSurfaceZ = DirectX::PackedVector::XMConvertHalfToFloat(texel[2]) + copy.refZ;
			cameraSurfaceXY[0] = copy.xy[0];
			cameraSurfaceXY[1] = copy.xy[1];
			cameraSurfaceFrame = globals::state->frameCount;
			a_context->Unmap(cameraStaging[oldest].get(), 0);
			copy.pending = false;
		}
	}
	const auto camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	const int32_t cell[2] = { static_cast<int32_t>(std::floor(camera.x / waterShaderData.CellSize - 0.5f)), static_cast<int32_t>(std::floor(camera.y / waterShaderData.CellSize - 0.5f)) };
	const int32_t resolution = static_cast<int32_t>(waterShaderData.GridRes);
	for (int k = 0; k < 2; ++k) {
		const int32_t logical = cell[k] - waterShaderData.GridMin[k];
		if (logical < 0 || logical >= resolution - 1)
			return;
	}
	const uint32_t mask = waterShaderData.GridRes - 1;
	const auto x = static_cast<uint32_t>(cell[0]) & mask, y = static_cast<uint32_t>(cell[1]) & mask;
	copyTexel(cameraSlot, D3D11_BOX{ x, y, 0, x + 1, y + 1, 1 });
	cameraCopies[cameraSlot] = { true, waterShaderData.RefZ, { camera.x, camera.y } };
	cameraSlot = (cameraSlot + 1) % CAMERA_RING;
}

bool FluidFieldShallowWater::GetSurfaceOffset(const RE::NiPoint3& a_eye, float a_flat, float& o_offset) const
{
	// One cell's drift is the texel the reading came from; the surface is a bounded offset from the still water
	constexpr float MAX_OFFSET = 140.0f;
	if (!IsActive() || globals::state->frameCount - cameraSurfaceFrame.load() > 8)
		return false;
	const float reach = 2.0f * std::max(waterShaderData.CellSize, 1.0f);
	if (std::abs(cameraSurfaceXY[0].load() - a_eye.x) > reach || std::abs(cameraSurfaceXY[1].load() - a_eye.y) > reach)
		return false;
	const float offset = cameraSurfaceZ.load() - a_flat;
	if (!std::isfinite(offset) || std::abs(offset) > MAX_OFFSET)
		return false;
	o_offset = offset * waterFade;
	return true;
}

void FluidFieldShallowWater::BindWaterOutputs(ID3D11DeviceContext* a_context) const
{
	if (!waterShaderData.Enabled)
		return;
	a_context->PSSetShaderResources(56, 4, WaterOutputSRVs().data());
	ID3D11ShaderResourceView* detail = waterShaderData.DetailTexel > 0.0f ? particles.GetDetailSRV() : nullptr;
	a_context->PSSetShaderResources(DETAIL_SLOT, 1, &detail);
}

void FluidFieldShallowWater::LogProbe(ID3D11DeviceContext* a_context)
{
	{
		ID3D11ShaderResourceView* bound = nullptr;
		a_context->PSGetShaderResources(DETAIL_SLOT, 1, &bound);
		logger::info("[Fluid Field] Probe particles: setting {}, detail texel {} from ({:.0f}, {:.0f}), {} texels; its pixel slot holds {}", settings.Particles, waterShaderData.DetailTexel,
			waterShaderData.DetailOrigin[0], waterShaderData.DetailOrigin[1], waterShaderData.DetailRes, !bound ? "nothing" : bound == particles.GetDetailSRV() ? "the detail texture" :
																																								  "something else");
		if (bound)
			bound->Release();
		particles.LogState(globals::d3d::device, a_context);
		if (bedFromCapture)
			bedCapture.LogState();
		logger::info("[Fluid Field] Probe bed: {} lattice points composed with a mesh on them since the last probe, {} of them ({:.0f}%) where there is no water", bedMeshPoints, bedDryMeshPoints,
			bedMeshPoints ? 100.0 * static_cast<double>(bedDryMeshPoints) / static_cast<double>(bedMeshPoints) : 0.0);
		bedMeshPoints = bedDryMeshPoints = 0;
		logger::info("[Fluid Field] Probe reaches: {}", reaches.DescribeReaches());
	}
	std::vector<float> depth, cellMap, velocity;
	std::vector<std::uint16_t> surface;
	if (!waterShaderData.Enabled || !nearWater.solver.ReadState(globals::d3d::device, a_context, depth, cellMap, velocity, surface)) {
		logger::info("[Fluid Field] Probe: no near water to read");
		return;
	}
	const int res = static_cast<int>(settings.WaterResolution);
	const float cell = GetWaterCellSize();
	const int mask = res - 1;
	const auto at = [&](int lx, int ly) { return std::size_t((ly + nearWater.gridMin[1]) & mask) * res + ((lx + nearWater.gridMin[0]) & mask); };
	const auto half = [](std::uint16_t h) { return DirectX::PackedVector::XMConvertHalfToFloat(h); };
	constexpr float WET = 0.5f;  // world units, about WetThreshold

	// B6, diagnosis only (nothing feeds back into Q): with no level caps the water's mass and level are its own. Over the
	// interior (outside the sponge and the landscape data's edge): volume, mean level over vanilla's water, and per link
	// the mean level (the 5 worst)
	{
		float box[4]{};
		const bool hasBox = FluidFieldSim::Field::Get().GetLandscape().GetBounds(box);
		const float sponge = NEAR_SPONGE_WIDTH;
		const auto stations = reaches.GetStations();
		const auto reachCount = reaches.GetReaches().size();
		const auto mapRes = static_cast<int>(nearWater.solver.GetMapResolution());
		struct Sum
		{
			double zeta = 0;
			int count = 0;
		};
		std::vector<Sum> perReach(reachCount);
		double volume = 0, zeta = 0;
		int interior = 0, wet = 0;
		for (int ly = 0; ly < res; ++ly) {
			for (int lx = 0; lx < res; ++lx) {
				const float wx = (static_cast<float>(lx + nearWater.gridMin[0]) + 0.5f) * cell, wy = (static_cast<float>(ly + nearWater.gridMin[1]) + 0.5f) * cell;
				if (std::min({ lx, ly, res - 1 - lx, res - 1 - ly }) * cell < sponge || (hasBox && std::min({ wx - box[0], box[2] - wx, wy - box[1], box[3] - wy }) < sponge))
					continue;
				const std::size_t k = at(lx, ly);
				++interior;
				volume += static_cast<double>(depth[k]) * cell * cell;
				if (cellMap[2 * k + 1] <= WET || cellMap[2 * k] >= 1.0e5f)
					continue;
				const double z = depth[k] - cellMap[2 * k + 1];
				++wet;
				zeta += z;
				if (mapRes > 0 && !nearWater.stationIndex.empty()) {
					const int mx = static_cast<int>(std::lround(wx / FluidFieldSim::WaterMapBuilder::MAP_SPACING)) & (mapRes - 1);
					const int my = static_cast<int>(std::lround(wy / FluidFieldSim::WaterMapBuilder::MAP_SPACING)) & (mapRes - 1);
					const auto station = nearWater.stationIndex[static_cast<std::size_t>(my) * mapRes + mx];
					if (station > 0 && station < stations.size() && stations[station].reach < reachCount) {
						auto& r = perReach[stations[station].reach];
						r.zeta += z;
						++r.count;
					}
				}
			}
		}
		logger::info("[Fluid Field] Probe mass: interior {} cells, volume {:.4e} units3 ({:.4e} m3)", interior, volume, volume * 1.428e-2 * 1.428e-2 * 1.428e-2);
		logger::info("[Fluid Field] Probe level: mean zeta {:.3f} units over {} vanilla-wet interior cells", wet ? zeta / wet : 0.0, wet);
		std::vector<std::pair<double, std::size_t>> worst;
		for (std::size_t i = 0; i < perReach.size(); ++i)
			if (perReach[i].count > 0)
				worst.emplace_back(perReach[i].zeta / perReach[i].count, i);
		std::ranges::sort(worst, [](const auto& a, const auto& b) { return std::abs(a.first) > std::abs(b.first); });
		std::string line;
		for (std::size_t i = 0; i < std::min<std::size_t>(5, worst.size()); ++i)
			line += std::format(" | link {}: {:+.2f} units ({} cells)", worst[i].second, worst[i].first, perReach[worst[i].second].count);
		logger::info("[Fluid Field] Probe level per link, {} links, 5 worst |mean zeta|:{}", worst.size(), worst.empty() ? " none" : line);
	}

	// Where the camera looks: march its ray until it meets vanilla's water
	auto* camera = RE::PlayerCamera::GetSingleton();
	if (!camera || !camera->cameraRoot)
		return;
	const auto& world = camera->cameraRoot->world;
	const RE::NiPoint3 eye = world.translate;
	// Bed sources along four lines out from under the camera, 0.25 m steps: which one stands too high near rocks
	{
		const auto& landscape = FluidFieldSim::Field::Get().GetLandscape();
		const float fine = GetObstacleSpacing();
		const char* dirs[] = { "east", "west", "north", "south" };
		const float dx[] = { 1, -1, 0, 0 }, dy[] = { 0, 0, 1, -1 };
		for (int d = 0; d < 4; ++d) {
			std::string line;
			for (int step = 0; step <= 12; ++step) {
				const float x = eye.x + dx[d] * step * 17.5f, y = eye.y + dy[d] * step * 17.5f;
				float land = -1e9f;
				landscape.SampleSurface(x, y, land);
				// The meshes' solid spans in this column: how many, and the highest top
				const auto spans = meshCut.GetSpans(static_cast<int32_t>(std::floor(x / fine)), static_cast<int32_t>(std::floor(y / fine)));
				float top = -1e9f;
				for (const auto& span : spans)
					top = std::max(top, span.top);
				const int lx = static_cast<int>(std::floor(x / cell)) - nearWater.gridMin[0], ly = static_cast<int>(std::floor(y / cell)) - nearWater.gridMin[1];
				std::string sim = "-";
				if (lx >= 0 && ly >= 0 && lx < res && ly < res) {
					const std::size_t k = at(lx, ly);
					sim = std::format("bed {:.0f} d {:.0f} v {:.0f}", cellMap[2 * k], depth[k], cellMap[2 * k] + cellMap[2 * k + 1]);
				}
				line += std::format(" | {:.2f}m land {:.0f} mesh {} {}", step * 0.25f, land, spans.empty() ? std::string("-") : std::format("{:.0f}x{}", top, spans.size()), sim);
			}
			logger::info("[Fluid Field] Probe bed {}:{}", dirs[d], line);
		}
	}
	const RE::NiPoint3 forward = world.rotate * RE::NiPoint3(0.0f, 1.0f, 0.0f);
	int hx = -1, hy = -1;
	for (float t = 0.0f; t < 8000.0f; t += 4.0f) {
		const RE::NiPoint3 p = eye + forward * t;
		const int lx = static_cast<int>(std::floor(p.x / cell)) - nearWater.gridMin[0];
		const int ly = static_cast<int>(std::floor(p.y / cell)) - nearWater.gridMin[1];
		if (lx < 0 || ly < 0 || lx >= res || ly >= res)
			continue;
		const std::size_t k = at(lx, ly);
		if (cellMap[2 * k + 1] > WET && p.z <= cellMap[2 * k] + cellMap[2 * k + 1]) {
			hx = lx;
			hy = ly;
			break;
		}
	}
	if (bedFromCapture)
		bedCapture.LogTile(hx < 0 ? eye.x : (static_cast<float>(hx + nearWater.gridMin[0]) + 0.5f) * cell, hx < 0 ? eye.y : (static_cast<float>(hy + nearWater.gridMin[1]) + 0.5f) * cell);
	if (hx < 0) {
		logger::info("[Fluid Field] Probe: the camera does not look at simulated water");
		return;
	}
	// Within 8 m of that point: per band of distance to the nearest dry cell, the water above vanilla, the displayed
	// height and the speed, and the highest points
	const int window = static_cast<int>(std::lround(560.0f / cell));
	const int reach = 24;  // cells searched for the nearest dry one
	struct Band
	{
		double rise = 0, shown = 0, speed = 0;
		int count = 0, clamped = 0;
	};
	std::array<Band, 6> bands;  // 0-0.25 m, -0.5, -1, -2, -3, farther
	const float edges[] = { 0.25f, 0.5f, 1.0f, 2.0f, 3.0f };
	float maxRise = -1e9f, maxShown = -1e9f, minRise = 1e9f;
	int maxX = 0, maxY = 0, wetCount = 0, dryCount = 0, climbed = 0, climbedTall = 0, cappedFaces = 0;
	float climbedMax = 0.0f;
	for (int dy = -window; dy <= window; ++dy) {
		for (int dx = -window; dx <= window; ++dx) {
			const int lx = hx + dx, ly = hy + dy;
			if (lx < 1 || ly < 1 || lx >= res - 1 || ly >= res - 1)
				continue;
			const std::size_t k = at(lx, ly);
			if (depth[k] <= WET) {
				++dryCount;
				continue;
			}
			// Faces held at the speed cap (thin water flung off a steep bed ends there)
			for (int axis = 0; axis < 2; ++axis)
				cappedFaces += std::abs(velocity[2 * k + axis]) >= 0.99f * FluidFieldSim::ShallowWaterSolver::MAX_FLOW_SPEED;
			if (cellMap[2 * k + 1] <= WET) {
				// Wet where vanilla is dry (climbed onto a bank or rock): how high it is shown there
				const float shownHere = half(surface[4 * k + 2]) + waterShaderData.RefZ - (cellMap[2 * at(hx, hy)] + cellMap[2 * at(hx, hy) + 1]);
				++climbed;
				climbedTall += shownHere > 31.5f;
				climbedMax = std::max(climbedMax, shownHere);
				continue;
			}
			++wetCount;
			int nearest = reach + 1;
			for (int sy = -reach; sy <= reach && nearest > 1; ++sy) {
				for (int sx = -reach; sx <= reach; ++sx) {
					const int d = std::max(std::abs(sx), std::abs(sy));
					if (d < nearest && lx + sx >= 0 && ly + sy >= 0 && lx + sx < res && ly + sy < res && depth[at(lx + sx, ly + sy)] <= WET)
						nearest = d;
				}
			}
			const float metres = nearest * cell / 70.0f;
			int b = 0;
			while (b < 5 && metres > edges[b])
				++b;
			const float rise = depth[k] - cellMap[2 * k + 1];  // the sim's surface above vanilla's, units
			const float shown = half(surface[4 * k + 2]) + waterShaderData.RefZ - (cellMap[2 * k] + cellMap[2 * k + 1]);
			const float u = 0.5f * (velocity[2 * k] + velocity[2 * at(lx + 1, ly)]), v = 0.5f * (velocity[2 * k + 1] + velocity[2 * at(lx, ly + 1) + 1]);
			auto& band = bands[b];
			band.rise += rise;
			band.shown += shown;
			band.speed += std::sqrt(u * u + v * v);
			band.clamped += std::abs(shown) >= 31.5f;
			++band.count;
			if (rise > maxRise) {
				maxRise = rise;
				maxX = dx;
				maxY = dy;
			}
			minRise = std::min(minRise, rise);
			maxShown = std::max(maxShown, shown);
		}
	}
	const float u2m = 1.0f / 70.0f;
	logger::info("[Fluid Field] Probe at ({:.0f}, {:.0f}): {} wet, {} dry cells within {:.1f} m; sim above vanilla {:.2f} to {:.2f} m (highest {:.1f} m east, {:.1f} m north of the probe); shown at most {:.2f} m",
		(hx + nearWater.gridMin[0] + 0.5f) * cell, (hy + nearWater.gridMin[1] + 0.5f) * cell, wetCount, dryCount, window * cell * u2m, minRise * u2m, maxRise * u2m,
		maxX * cell * u2m, maxY * cell * u2m, maxShown * u2m);
	// Which way the current runs at vanilla's water steps (a river steps down from plane to plane): the flow 1.7-5 m either
	// side of each step, on the same plane (flat there, so gravity does not drive it: the flowmap's current does), against
	// the downhill direction across it. Settles the flowmap decode's sign.
	{
		int steps = 0, downhill = 0, uphill = 0;
		double alongSum = 0.0;
		const auto level = [&](int lx, int ly, float& out) {
			const std::size_t k = at(lx, ly);
			if (cellMap[2 * k + 1] <= WET)
				return false;
			out = cellMap[2 * k] + cellMap[2 * k + 1];
			return true;
		};
		for (int axis = 0; axis < 2; ++axis) {
			for (int ly = 8; ly < res - 8; ++ly) {
				for (int lx = 8; lx < res - 8; ++lx) {
					const int nx = lx + (axis == 0), ny = ly + (axis == 1);
					float a = 0.0f, b = 0.0f;
					if (!level(lx, ly, a) || !level(nx, ny, b) || std::abs(a - b) < 4.0f)
						continue;
					const float down = a > b ? 1.0f : -1.0f;  // +1: downhill toward +axis
					double flowSum = 0.0;
					int n = 0;
					for (int d = 20; d <= 60; d += 4) {
						for (int side = -1; side <= 1; side += 2) {
							const int sx = side < 0 ? lx - (axis == 0) * d : nx + (axis == 0) * d;
							const int sy = side < 0 ? ly - (axis == 1) * d : ny + (axis == 1) * d;
							if (sx < 0 || sy < 0 || sx >= res || sy >= res)
								continue;
							float there = 0.0f;
							const std::size_t k = at(sx, sy);
							if (level(sx, sy, there) && std::abs(there - (side < 0 ? a : b)) < 1.0f && depth[k] > WET) {
								flowSum += velocity[2 * k + axis];
								++n;
							}
						}
					}
					if (n < 4)
						continue;
					const double along = flowSum / n * down;
					++steps;
					alongSum += along;
					if (along > 5.0)
						++downhill;
					else if (along < -5.0)
						++uphill;
				}
			}
		}
		logger::info("[Fluid Field] Probe flow at vanilla water steps: {} steps, flow runs downhill at {}, uphill at {}, mean {:+.2f} m/s along the downhill direction",
			steps, downhill, uphill, steps ? alongSum / steps / 70.0 : 0.0);
	}
	logger::info("[Fluid Field] Probe climbed cells (wet where vanilla is dry): {}, shown over 0.45 m at {}, highest {:.2f} m", climbed, climbedTall, climbedMax / 70.0f);
	logger::info("[Fluid Field] Probe faces at the speed cap: {} of {} ({:.2f}%)", cappedFaces, 2 * (wetCount + climbed), wetCount + climbed ? 50.0 * cappedFaces / (wetCount + climbed) : 0.0);
	const char* names[] = { "0-0.25 m", "0.25-0.5 m", "0.5-1 m", "1-2 m", "2-3 m", ">3 m" };
	for (int b = 0; b < 6; ++b) {
		const auto& band = bands[b];
		if (band.count)
			logger::info("[Fluid Field] Probe   {:>10} from dry: {:5} cells, sim above vanilla {:+.3f} m, shown {:+.3f} m ({:.0f}% at the limit), speed {:.2f} m/s",
				names[b], band.count, band.rise / band.count * u2m, band.shown / band.count * u2m, 100.0 * band.clamped / band.count, band.speed / band.count * u2m);
	}
}

bool FluidFieldShallowWater::Covers(const RE::NiBound& a_bound) const
{
	if (!IsActive() || !waterShaderData.Enabled)
		return false;
	const auto overlaps = [&](const int32_t a_gridMin[2], uint32_t a_res, float a_cell) {
		const float x0 = a_gridMin[0] * a_cell, y0 = a_gridMin[1] * a_cell, size = a_res * a_cell;
		return a_bound.center.x + a_bound.radius > x0 && a_bound.center.x - a_bound.radius < x0 + size &&
		       a_bound.center.y + a_bound.radius > y0 && a_bound.center.y - a_bound.radius < y0 + size;
	};
	return overlaps(waterShaderData.GridMin, waterShaderData.GridRes, waterShaderData.CellSize) ||
	       (waterShaderData.FarEnabled && overlaps(waterShaderData.FarGridMin, waterShaderData.FarGridRes, waterShaderData.FarCellSize));
}

void FluidFieldShallowWater::BindForDisplacement(ID3D11DeviceContext* a_context, bool a_vertex) const
{
	if (!IsActive())
		return;
	// Always the shared (timer) and feature buffers: the feature buffer's Enabled flag tells the shader whether to read the
	// surface, and b5/b6 may hold another feature's buffers in these stages otherwise
	ID3D11Buffer* buffers[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	if (a_vertex)  // a compute caller must leave the VS slots alone: b5 is Grass Collision's between its two passes
		a_context->VSSetConstantBuffers(5, 2, buffers);
	a_context->CSSetConstantBuffers(5, 2, buffers);
	if (!waterShaderData.Enabled)
		return;
	const auto srvs = WaterOutputSRVs();
	if (a_vertex)
		a_context->VSSetShaderResources(56, 4, srvs.data());
	a_context->CSSetShaderResources(56, 4, srvs.data());
	ID3D11ShaderResourceView* detail = waterShaderData.DetailTexel > 0.0f ? particles.GetDetailSRV() : nullptr;
	a_context->CSSetShaderResources(DETAIL_SLOT, 1, &detail);  // PBR Water's compute tessellation displaces the mesh in a compute shader
	if (a_vertex)
		a_context->VSSetShaderResources(DETAIL_SLOT, 1, &detail);
	// Last frame's surfaces, for the stencil pass's motion vectors
	ID3D11ShaderResourceView* previous[] = { nearWater.solver.GetPreviousSurfaceSRV(), waterShaderData.FarEnabled ? farWater.solver.GetPreviousSurfaceSRV() : nullptr };
	if (a_vertex)
		a_context->VSSetShaderResources(70, 2, previous);
	a_context->CSSetShaderResources(70, 2, previous);
}

void FluidFieldShallowWater::UpdateReachFlow(ID3D11DeviceContext* a_context, const FluidFieldSim::WaterMapBuilder& a_map, uint32_t a_res, uint64_t a_version)
{
	if (a_version == reachFlowVersion)
		return;
	const auto settle = [&] {
		flowPending = false;
		reachFlowVersion = a_version;
	};
	RE::NiPointer<RE::NiSourceTexture> flowmapTexture;
	const auto& unifiedWater = globals::features::unifiedWater;
	const auto* flowmap = unifiedWater.loaded ? unifiedWater.GetFlowmap() : nullptr;
	if (settings.RiverSpeed <= 0.0f || !flowmap || !flowmap->TryGetFlowmap(flowmapTexture) || !flowmapTexture || !flowmapTexture->rendererTexture ||
		!flowmapTexture->rendererTexture->texture) {
		reachFlow.clear();
		settle();
		return;
	}
	auto* source = reinterpret_cast<ID3D11Texture2D*>(flowmapTexture->rendererTexture->texture);

	if (!flowPending || flowPendingVersion != a_version) {
		D3D11_TEXTURE2D_DESC sourceDesc{};
		source->GetDesc(&sourceDesc);
		flowSize[0] = flowmap->GetWidth() * 64;
		flowSize[1] = flowmap->GetHeight() * 64;
		flowOffset[0] = flowmap->GetOffsetX();
		flowOffset[1] = flowmap->GetOffsetY();
		constexpr int32_t PAD = 8;  // Lattice points: the map may recentre while the copy is in flight
		FluidFieldSim::ReachDischarge::FlowmapBox(a_res, a_map.GetOrigin(), PAD, flowSize, flowOffset, flowBox);
		const auto width = static_cast<uint32_t>(std::max(flowBox[2] - flowBox[0], 0)), height = static_cast<uint32_t>(std::max(flowBox[3] - flowBox[1], 0));
		if (sourceDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || width == 0 || height == 0 || static_cast<uint32_t>(flowSize[0]) > sourceDesc.Width ||
			static_cast<uint32_t>(flowSize[1]) > sourceDesc.Height) {
			reachFlow.clear();
			settle();
			return;
		}
		if (!flowStaging || flowStagingSize[0] < width || flowStagingSize[1] < height) {
			const D3D11_TEXTURE2D_DESC desc{ .Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_STAGING, .BindFlags = 0, .CPUAccessFlags = D3D11_CPU_ACCESS_READ, .MiscFlags = 0 };
			flowStaging = nullptr;
			if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, flowStaging.put()))) {
				reachFlow.clear();
				settle();
				return;
			}
			Util::SetResourceName(flowStaging.get(), "FluidFieldShallowWater::ReachFlowStaging");
			flowStagingSize[0] = width;
			flowStagingSize[1] = height;
		}
		const D3D11_BOX box{ .left = static_cast<UINT>(flowBox[0]), .top = static_cast<UINT>(flowBox[1]), .front = 0, .right = static_cast<UINT>(flowBox[2]), .bottom = static_cast<UINT>(flowBox[3]), .back = 1 };
		a_context->CopySubresourceRegion(flowStaging.get(), 0, 0, 0, 0, source, 0, &box);
		flowPending = true;
		flowPendingVersion = a_version;
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(a_context->Map(flowStaging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
		return;  // Still in flight
	FluidFieldSim::ReachDischarge::FlowFromFlowmap(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, flowBox, flowSize, flowOffset, a_res, a_map.GetOrigin(), reachFlow);
	a_context->Unmap(flowStaging.get(), 0);
	settle();
}

void FluidFieldShallowWater::StepWater(ID3D11DeviceContext* a_context, WaterLevel& a_level, bool a_near, uint32_t a_resolution, float a_size, const RE::NiPoint3& a_playerPos, float a_deltaTime)
{
	if (!EnsureWater(a_level, a_resolution, a_size, a_near))
		return;
	auto& levelSolver = a_level.solver;
	auto& map = a_level.map;
	const auto& landscape = FluidFieldSim::Field::Get().GetLandscape();
	const auto& water = FluidFieldSim::Field::Get().GetWater();

	// The level's own placement: centred on the player, snapped to whole cells
	const float a_cellSize = a_size / static_cast<float>(a_resolution);
	if (a_cellSize != a_level.lastCellSize) {
		levelSolver.Reset();
		map.Clear();
		a_level.awaitingMap = true;
		a_level.lastCellSize = a_cellSize;
		if (a_near)
			wakeSources.Clear();
	}
	if (SPIN_UP && a_level.awaitingMap) {
		a_level.spinUp = true;
		a_level.spinUpLeft = 0;
	}
	const int32_t halfRes = static_cast<int32_t>(a_resolution / 2);
	a_level.gridMin[0] = static_cast<int32_t>(std::floor(a_playerPos.x / a_cellSize)) - halfRes;
	a_level.gridMin[1] = static_cast<int32_t>(std::floor(a_playerPos.y / a_cellSize)) - halfRes;
	const int32_t* a_gridMin = a_level.gridMin;

	bool mapCompleted = false;
	{
		ZoneScopedN("FluidField - Water Map");
		globals::profiler->BeginPass(a_near ? "FluidFieldShallowWater::Water Map" : "FluidFieldShallowWater::Far Water Map");
		const uint64_t inputVersion = water.GetSignature() ^ (landscape.GetVersion() << 40);
		mapCompleted = map.Update(landscape, water, a_playerPos.x, a_playerPos.y, levelSolver.GetMapResolution(), inputVersion);
		if (mapCompleted) {
			levelSolver.UploadMap(a_context, map.GetData(), FluidFieldSim::WaterMapBuilder::MAP_SPACING);
			if (a_near) {
				nearMapVersion = inputVersion;
				nearMapLandscapeVersion = map.GetBuiltLandscapeVersion();
			}
			// Warm up a couple of seconds at once so the river already flows when it first shows
			if (!SPIN_UP && a_level.awaitingMap)
				a_level.warmupSubsteps = static_cast<uint32_t>(WARMUP_SECONDS / WARMUP_SUBSTEP);
			a_level.awaitingMap = false;
		}
		globals::profiler->EndPass();
	}
	if (!levelSolver.HasMap())
		return;

	// B4: the river's discharge per link (ReachDischarge), rebuilt when the feeding map's inputs change. Each level takes the
	// station of its own map's texels, and its reach passes measure the conveyance on its own bed
	if (a_near != settings.FarWater) {
		fallEnds.clear();
		fallSources.AppendFallEnds(fallEnds);
		// A rescan that moves the falls rebuilds too, so the fall discharges stay aligned with them
		uint64_t reachVersion = map.GetBuiltVersion();
		for (const auto& ends : fallEnds)
			for (const float value : { ends.brink[0], ends.brink[1], ends.landing[0], ends.landing[1], ends.halfWidth, ends.hasBrink ? 1.0f : 0.0f, ends.hasLanding ? 1.0f : 0.0f })
				reachVersion = (reachVersion ^ static_cast<uint64_t>(static_cast<int64_t>(std::round(value)))) * 1099511628211ull;
		// A rebuild waits for the flowmap's directions over the new map (a frame or two)
		UpdateReachFlow(a_context, map, levelSolver.GetMapResolution(), reachVersion);
		if (reachFlowVersion != 0)  // 0: the first flowmap copy is still in flight
			reaches.Update(map.GetData(), map.GetPlaneKeys(), reachFlow, levelSolver.GetMapResolution(), map.GetOrigin(), fallEnds, reachFlowVersion, a_deltaTime);
	}
	if (reaches.IsBuilt()) {
		// The bodies the falls made rivers are driven by what their landings measurably pour, both levels' parts summed; the
		// landings in AppendFallEnds' order (the slots in use)
		std::vector<float> supply;
		for (std::size_t i = 0; i < fallCurrents.size(); i++)
			if (fallCurrents[i].kind > 0.0f && fallCurrents[i].halfWidth > 0.0f && i < nearWater.pourRate.size())
				supply.push_back(nearWater.pourRate[i] + farWater.pourRate[i]);
		reaches.SetSupply(supply);
	}
	{
		const bool reindex = !levelSolver.HasReaches() || mapCompleted || a_level.reachRebuild != reaches.GetRebuildCount();
		if (reindex) {
			if (a_level.reachRebuild != reaches.GetRebuildCount() && reaches.GetStats().dryLandings)
				logger::info("[Fluid Field] {} lone landing(s) with no river-link estimate downstream pour nothing", reaches.GetStats().dryLandings);
			if (a_level.reachRebuild != reaches.GetRebuildCount())
				for (const auto& pick : reaches.GetSpringPicks())
					logger::info("[Fluid Field] Spring: falls {} pours {:.2f} m3/s = min(its sheet {:.2f}, {:.2f} leaving its node over {} link(s), the largest from ({:.0f}, {:.0f}))", pick.fall,
						std::min(pick.sheet, pick.flow), pick.sheet, pick.flow, pick.links.size(), pick.at[0], pick.at[1]);
			reaches.Index(levelSolver.GetMapResolution(), map.GetOrigin(), a_level.stationIndex);
			a_level.reachRebuild = reaches.GetRebuildCount();
		}
		if (reindex || a_level.reachChange != reaches.GetChangeCount()) {
			levelSolver.UploadReaches(a_context, reindex ? std::span<const uint16_t>(a_level.stationIndex) : std::span<const uint16_t>(), reaches.GetReaches(), reaches.GetStations());
			a_level.reachChange = reaches.GetChangeCount();
		}
	}

	// Fine bed detail, and wakes and splashes from the actors around the player (D17), near level only
	levelEmitters.clear();
	if (a_near) {
		ZoneScopedN("FluidField - Water Obstacles");
		UpdateBed(a_context, a_playerPos, landscape, water);
		// One Wake Strength for all water: PBR Water's
		const auto& pbr = globals::features::pbrWater;
		const float frameTime = globals::game::deltaTime ? std::max(*globals::game::deltaTime, a_deltaTime) : a_deltaTime;  // unclamped
		const auto& wakes = wakeSources.Update(water, a_playerPos, a_gridMin, a_cellSize, a_resolution, a_deltaTime, frameTime,
			{ .wakeStrength = pbr.settings.EnableWakes ? std::min(pbr.settings.WakeStrength, 3.0f) : 0.0f, .splashStrength = settings.SplashStrength });
		levelEmitters.assign(wakes.begin(), wakes.end());
	}
	// D22: every loaded falls foams the water where it lands, after the wakes
	const auto emittersBefore = levelEmitters.size();
	fallSources.AppendEmitters(levelEmitters, a_gridMin, a_cellSize, a_resolution, settings.FallPush, FluidFieldSim::ShallowWaterSolver::MAX_EMITTERS, a_near);
	a_level.fallEmitters = static_cast<uint32_t>(levelEmitters.size() - emittersBefore);
	const std::span<const FluidFieldSim::WaterEmitter> emitters = levelEmitters;

	FluidFieldSim::WaterParams params;
	params.damping = settings.WaveDamping;
	params.edgeWidth = std::max(16.0f, 0.12f * static_cast<float>(a_resolution));
	params.foamStrength = settings.FoamStrength;
	// The still-water noise, near level only (the far level's cells are too coarse for it); settings in cm and m/s
	constexpr float UNITS_PER_METRE = 70.0f;
	params.noiseHeight = a_near ? settings.NoiseHeight * 0.01f * UNITS_PER_METRE : 0.0f;
	params.noiseStill = settings.NoiseStill;
	params.noiseLively = settings.NoiseLively;
	params.noiseStillRate = settings.NoiseStillRate * 0.01f * UNITS_PER_METRE;
	params.noiseLivelyRate = std::max(settings.NoiseLivelyRate, settings.NoiseStillRate + 0.1f) * 0.01f * UNITS_PER_METRE;
	// Water comes in at the falls' landings and leaves at their brinks
	fallCurrents.clear();
	fallSources.AppendCurrents(fallCurrents, settings.FallPush);
	params.fallCurrents = fallCurrents;
	// B4.5: what each carries. Falls Push scales their foam and unrest only (the currents' strength), never their water
	fallDischarges.clear();
	fallSources.AppendDischarges(fallDischarges, settings.FallPush, reaches.GetFallDischarges());
	params.fallDischarges = fallDischarges;
	fallLinks.clear();
	fallSources.AppendLinks(fallLinks, settings.FallPush);
	BuildFallLinks(a_level, a_near);
	params.fallLinks = a_level.fallLinks;
	params.levelWatch = globals::state->IsDeveloperMode();
	if constexpr (FluidFieldSim::ShallowWaterSolver::FALL_BANK) {
		// Counter units are depth over a near cell on both levels; each level's brinks bank into the other's
		const float nearCell = settings.WaterSize / static_cast<float>(settings.WaterResolution);
		params.fallUnit = nearCell * nearCell;
		params.fallBankOut = settings.FarWater ? (a_near ? farWater : nearWater).solver.GetFallBankUAV() : nullptr;
		// The far cells the restriction overwrites with the near level's water (WaterRestrictCS Covered), while it runs
		GetFallCoverBox(params.fallCover);
	}
	if constexpr (FluidFieldSim::ShallowWaterSolver::FALL_EXACT) {
		// A2: no impact noise in the sim; a landing's Strength is its drive (the churn's, look only)
		fallDrive.resize(fallCurrents.size(), 0.0f);  // Per slot: kept while the trailing slots come and go
		a_level.sill.resize(fallCurrents.size(), 0.0f);
		for (std::size_t i = 0; i < fallCurrents.size(); i++)
			if (fallCurrents[i].kind > 0.0f)
				fallCurrents[i].strength = std::clamp(fallDrive[i] * settings.FallPush, 0.0f, 3.0f);
			else if constexpr (FluidFieldSim::ShallowWaterSolver::RIM_NOTCH)
				fallCurrents[i].strength = a_level.sill[i];  // A brink's notch (SWE_RIM_NOTCH)
	}
	// Snapped, so it changes rarely: last frame's copies are read against the RefZ they were written with
	const float refZ = 256.0f * std::round(a_playerPos.z / 256.0f);
	params.refZ = refZ;
	if (!a_near) {
		// Far cells are FarWaterScale times wider, so sources cover more water: less foam, held less
		params.foamStrength *= FAR_FOAM_SCALE;
		params.foamMax = FAR_FOAM_MAX;
	}
	// B4.6: the landscape data's box (beyond it a wall), and the sponge measured in H1 T7
	if (float box[4]; landscape.GetBounds(box)) {
		params.dataMin[0] = box[0];
		params.dataMin[1] = box[1];
		params.dataMax[0] = box[2];
		params.dataMax[1] = box[3];
	}
	float spongeWidth = a_near ? NEAR_SPONGE_WIDTH : FAR_SPONGE_WIDTH;
	if (!a_near) {
		const float margin = std::min({ a_playerPos.x - params.dataMin[0], params.dataMax[0] - a_playerPos.x, a_playerPos.y - params.dataMin[1], params.dataMax[1] - a_playerPos.y }) -
		                     0.5f * settings.WaterSize - a_cellSize;
		if (margin < spongeWidth) {
			spongeWidth = std::max(margin, a_cellSize);
			if (std::abs(spongeWidth - loggedFarSponge) > a_cellSize) {
				logger::info("[Fluid Field] Far sponge {:.0f} units, short of the measured {:.0f}: the landscape data's margin", spongeWidth, FAR_SPONGE_WIDTH);
				loggedFarSponge = spongeWidth;
			}
		}
	}
	params.spongeWidth = spongeWidth / a_cellSize;
	params.spongeRelax = a_near ? NEAR_SPONGE_RELAX : FAR_SPONGE_RELAX;
	// Cells entering the near level take the far level's foam, so it doesn't reset as the player approaches; its sponge
	// targets the far level's state (nesting)
	if (a_near && settings.FarWater && farWater.solver.HasMap() && waterShaderData.FarEnabled) {
		params.nestSurface = farWater.solver.GetSurfaceSRV();
		params.nestRefZ = farWater.outputRefZ;
		params.seedFoam = farWater.solver.GetFlowSRV();
		params.seedGridMin[0] = farWater.gridMin[0];
		params.seedGridMin[1] = farWater.gridMin[1];
		params.seedRes = settings.WaterResolution;
		params.seedCellSize = settings.WaterSize * settings.FarWaterScale / static_cast<float>(settings.WaterResolution);
	}
	// River currents from Unified Water's flowmap; still water when there is none
	RE::NiPointer<RE::NiSourceTexture> flowmapTexture;
	const auto& unifiedWater = globals::features::unifiedWater;
	if (settings.RiverSpeed > 0.0f && unifiedWater.loaded) {
		if (const auto* flowmap = unifiedWater.GetFlowmap(); flowmap && flowmap->TryGetFlowmap(flowmapTexture) && flowmapTexture && flowmapTexture->rendererTexture &&
															 flowmapTexture->rendererTexture->resourceView) {
			params.flowmap = flowmapTexture->rendererTexture->resourceView;
			params.flowmapCells[0] = static_cast<float>(flowmap->GetWidth());
			params.flowmapCells[1] = static_cast<float>(flowmap->GetHeight());
			params.flowmapOffset[0] = flowmap->GetOffsetX();
			params.flowmapOffset[1] = flowmap->GetOffsetY();
			params.riverSpeed = settings.RiverSpeed;
		}
	}

	// A fixed step, the frame's time run down in whole steps: a step as long as the frame changed how much the scheme
	// smooths and damps from one frame to the next. The longest whole fraction of 1/60 s that is stable: the fastest wave
	// plus the fastest water crosses at most STABLE_CELLS of a cell per step (CFL); at 0.012 s the fast chutes below drops
	// broke into cell-sized spikes, a hatch the speed limits held in place
	constexpr float STABLE_CELLS = 0.5f;
	constexpr float FRAME = 1.0f / 60.0f;
	const float fastest = std::sqrt(params.gravity * params.maxDepth) + FluidFieldSim::ShallowWaterSolver::MAX_FLOW_SPEED;
	const float step = FRAME / std::ceil(FRAME * fastest / (STABLE_CELLS * a_cellSize));
	// shortcut: the surface shown is the last whole step's, up to one step (under a unit of travel) behind the frame;
	// blend the last two as PBR Water's ripples do if it ever shows
	// No cap of its own: the frame time is clamped (Field::MAX_STEP_SECONDS), so at most ceil(clamp / step) sub-steps (near 9
	// at 1/180 s) and the near and far levels keep the same clock
	a_level.stepTime += a_deltaTime;
	const uint substeps = static_cast<uint>(a_level.stepTime / step);
	a_level.stepTime -= static_cast<float>(substeps) * step;
	const FluidFieldSim::StepParams grid{
		.gridMin = { a_gridMin[0], a_gridMin[1] },
		.cellSize = a_cellSize,
		.deltaTime = step
	};
	const auto wrap = [&](const char* passName, auto&& runPass) {
		globals::profiler->BeginPass(std::format("FluidFieldShallowWater::{}{}", a_near ? "" : "Far ", passName));
		runPass();
		globals::profiler->EndPass();
	};
	if (a_level.warmupSubsteps > 0) {
		ZoneScopedN("FluidField - Water Warm-up");
		auto warmup = grid;
		warmup.deltaTime = WARMUP_SUBSTEP;
		const auto noTiming = [](const char*, auto&& runPass) { runPass(); };
		globals::profiler->BeginPass(a_near ? "FluidFieldShallowWater::Water Warm-up" : "FluidFieldShallowWater::Far Water Warm-up");
		for (uint32_t i = 0; i < a_level.warmupSubsteps; i++)
			levelSolver.Step(a_context, warmup, params, {}, noTiming);
		globals::profiler->EndPass();
		a_level.warmupSubsteps = 0;
	}
	if (a_level.spinUp) {
		// R8: the burst waits for the reach model on this level's map (ReachState feeds the seed's flow and the slope) and, in
		// the near level, for the far level's settled water, which it seeds from (SWE_NEST_SEED)
		if (!reaches.IsBuilt() || a_level.reachRebuild != reaches.GetRebuildCount() || (a_near && settings.FarWater && farWater.spinUp))
			return;
		ZoneScopedN("FluidField - Water Spin-up");
		const auto noTiming = [](const char*, auto&& runPass) { runPass(); };
		globals::profiler->BeginPass(a_near ? "FluidFieldShallowWater::Water Spin-up" : "FluidFieldShallowWater::Far Water Spin-up");
		if (a_level.spinUpLeft == 0) {
			// The reach passes read the cell map, which only a step writes: one step for it, then the seed proper
			levelSolver.Step(a_context, grid, params, {}, noTiming);
			levelSolver.Reach(a_context);
			levelSolver.Reseed();
			a_level.spinUpLeft = static_cast<uint32_t>(std::ceil((a_near && settings.FarWater ? SPIN_UP_NEAR_SECONDS : SPIN_UP_SECONDS) / step));
		}
		levelSolver.Reach(a_context);
		const uint32_t batch = std::min(a_level.spinUpLeft, SPIN_UP_BATCH);
		for (uint32_t i = 0; i < batch; i++)
			levelSolver.Step(a_context, grid, params, {}, noTiming);
		a_level.spinUpLeft -= batch;
		globals::profiler->EndPass();
		if (a_level.spinUpLeft > 0)
			return;
		a_level.spinUp = false;
	}
	if (substeps > 0)
		wrap("Water Reach", [&] { levelSolver.Reach(a_context); });  // Once a frame, before the sub-steps
	// The wakes move through the frame's sub-steps: placed once a frame they stamp a train at a frame's travel
	stepEmitters.assign(emitters.begin(), emitters.end());
	for (uint i = 0; i < substeps; i++) {
		if (a_near)
			wakeSources.Place(emitters, stepEmitters, static_cast<float>(i + 1) / static_cast<float>(substeps));
		levelSolver.Step(a_context, grid, params, stepEmitters, wrap);
	}
	if (FluidFieldSim::ShallowWaterSolver::FALL_EXACT && substeps > 0)
		ReadFallCounters(a_context, a_level, a_near, step, a_deltaTime);

	globals::profiler->BeginPass(a_near ? "FluidFieldShallowWater::Water Output" : "FluidFieldShallowWater::Far Water Output");
	const bool wrote = levelSolver.WriteOutputs(a_context);
	if (wrote)
		a_level.outputRefZ = refZ;
	// The copy holds last frame's surface where last frame's placement put it; without a new write it holds this frame's
	int32_t* previous = a_near ? waterShaderData.PrevGridMin : waterShaderData.PrevFarGridMin;
	const int32_t* placed = a_near ? waterShaderData.GridMin : waterShaderData.FarGridMin;
	const bool hadOutput = a_near ? waterShaderData.Enabled != 0 : waterShaderData.FarEnabled != 0;
	previous[0] = wrote && hadOutput ? placed[0] : a_gridMin[0];
	previous[1] = wrote && hadOutput ? placed[1] : a_gridMin[1];
	if (a_near) {
		waterShaderData.PrevRefZ = wrote && hadOutput ? waterShaderData.RefZ : refZ;
		waterShaderData.RefZ = refZ;
	}
	if (a_near) {
		waterShaderData.GridMin[0] = a_gridMin[0];
		waterShaderData.GridMin[1] = a_gridMin[1];
		waterShaderData.GridRes = a_resolution;
		waterShaderData.CellSize = a_cellSize;
		waterShaderData.Enabled = levelSolver.HasMap() ? 1u : 0u;
		waterShaderData.DebugView = static_cast<uint32_t>(debugView);
	} else {
		waterShaderData.FarGridMin[0] = a_gridMin[0];
		waterShaderData.FarGridMin[1] = a_gridMin[1];
		waterShaderData.FarGridRes = a_resolution;
		waterShaderData.FarCellSize = a_cellSize;
		waterShaderData.FarEnabled = levelSolver.HasMap() ? 1u : 0u;
	}
	globals::profiler->EndPass();
}

bool FluidFieldShallowWater::GetFallCoverBox(float a_box[4]) const
{
	if (!(settings.FarWater && waterShaderData.Enabled && waterShaderData.FarEnabled && settings.FarWaterScale == std::round(settings.FarWaterScale)))
		return false;
	const float nearCell = settings.WaterSize / static_cast<float>(settings.WaterResolution);
	const auto ratio = static_cast<int32_t>(settings.FarWaterScale);
	const auto margin = static_cast<int32_t>(std::ceil(NEAR_SPONGE_WIDTH / nearCell));
	const auto res = static_cast<int32_t>(settings.WaterResolution);
	const auto floorDiv = [](int32_t a_n, int32_t a_d) { return a_n >= 0 ? a_n / a_d : -((a_d - 1 - a_n) / a_d); };
	for (int k = 0; k < 2; k++) {
		a_box[k] = static_cast<float>(-floorDiv(-(nearWater.gridMin[k] + margin), ratio) * ratio) * nearCell;
		a_box[2 + k] = static_cast<float>(floorDiv(nearWater.gridMin[k] + res - margin, ratio) * ratio) * nearCell;
	}
	return true;
}

void FluidFieldShallowWater::BuildFallLinks(WaterLevel& a_level, bool a_near)
{
	using Solver = FluidFieldSim::ShallowWaterSolver;
	const float nearCell = settings.WaterSize / static_cast<float>(settings.WaterResolution);
	const float lo[2] = { nearWater.gridMin[0] * nearCell + NEAR_SPONGE_WIDTH, nearWater.gridMin[1] * nearCell + NEAR_SPONGE_WIDTH };
	const float hi[2] = { (nearWater.gridMin[0] + static_cast<float>(settings.WaterResolution)) * nearCell - NEAR_SPONGE_WIDTH,
		(nearWater.gridMin[1] + static_cast<float>(settings.WaterResolution)) * nearCell - NEAR_SPONGE_WIDTH };
	const auto ownedHere = [&](const FluidFieldSim::WaterFallCurrent& a_current) {
		// The foot's reach (WaterFalls.hlsli): LANDING_COVER radii² of the half-width or FALL_FOOT = 48, past FOOT_AHEAD of FALL_FOOT
		float centre[2] = { a_current.position[0], a_current.position[1] };
		float r[2];
		r[0] = r[1] = std::sqrt(Solver::LANDING_COVER) * std::max(a_current.halfWidth, 48.0f) + 24.0f;
		if (Solver::BRINK_RIM && a_current.kind <= 0.0f) {
			// A brink's rim (WaterBedBakeCS): a cell either side of its cut, CUT_REACH = 256 past its crest (BRINK_RIM_LAST: and
			// up to CUT_REACH behind it), out to LIP_REACH = 4 half-widths
			const float behind = Solver::BRINK_RIM_LAST ? 256.0f : 0.0f;
			const float along = 128.0f + 0.5f * behind + nearCell, across = 4.0f * a_current.halfWidth + nearCell;
			const float dx = std::abs(a_current.direction[0]), dy = std::abs(a_current.direction[1]);
			for (int k = 0; k < 2; k++)
				centre[k] += a_current.direction[k] * (128.0f - 0.5f * behind);
			r[0] = dx * along + dy * across;
			r[1] = dy * along + dx * across;
		}
		const bool inNear = !settings.FarWater || (centre[0] - r[0] >= lo[0] && centre[0] + r[0] <= hi[0] && centre[1] - r[1] >= lo[1] && centre[1] + r[1] <= hi[1]);
		return inNear == a_near;
	};
	constexpr float LEVEL_MATCH = 64.0f;  // FALL_LEVEL_MATCH: one body
	const auto count = fallCurrents.size();
	// LANDING_SPLIT: per landing, the part of its footprint (its pour weights, WaterFalls.hlsli LandingWeight) on the near level's side of
	// the far level's cover: 1 when the whole foot is inside the near grid (ownedHere on the near level), else by sampling
	float coverBox[4];
	const bool hasCover = Solver::LANDING_SPLIT && settings.FarWater && GetFallCoverBox(coverBox);
	const auto nearFraction = [&](std::size_t a_slot) {
		const auto& c = fallCurrents[a_slot];
		if (!settings.FarWater)
			return 1.0f;
		const bool wholeNear = a_near ? ownedHere(c) : !ownedHere(c);
		if (wholeNear || !hasCover)
			return wholeNear ? 1.0f : 0.0f;
		const bool spring = a_slot < fallLinks.size() && fallLinks[a_slot].feeds < 0;
		const float reach = std::sqrt(Solver::LANDING_COVER) * std::max(c.halfWidth, 48.0f) + 24.0f;
		constexpr int N = 48;
		double inside = 0.0, total = 0.0;
		for (int iy = 0; iy < N; iy++)
			for (int ix = 0; ix < N; ix++) {
				const float px = c.position[0] + reach * (2.0f * (static_cast<float>(ix) + 0.5f) / N - 1.0f);
				const float py = c.position[1] + reach * (2.0f * (static_cast<float>(iy) + 0.5f) / N - 1.0f);
				const float dx = px - c.position[0], dy = py - c.position[1];
				const float along = dx * c.direction[0] + dy * c.direction[1];
				const float ax = dx - along * c.direction[0], ay = dy - along * c.direction[1];
				const bool ahead = c.direction[0] * c.direction[0] + c.direction[1] * c.direction[1] > 0.5f;
				const float out = ahead ? along - 24.0f : along;  // FOOT_AHEAD * FALL_FOOT
				const float foot = (ax * ax + ay * ay) / std::max(c.halfWidth * c.halfWidth, 1.0f) + out * out / (48.0f * 48.0f);
				if (foot > (spring ? 9.0f : Solver::LANDING_COVER) || (ahead && along < 0.0f))
					continue;
				const double w = spring ? std::exp(-static_cast<double>(foot)) : 1.0;
				total += w;
				if (px >= coverBox[0] && px < coverBox[2] && py >= coverBox[1] && py < coverBox[3])
					inside += w;
			}
		return total > 0.0 ? static_cast<float>(inside / total) : 0.0f;
	};
	std::vector<float> nearShare(count, 1.0f);  // Per landing slot, nearFraction
	for (std::size_t j = 0; j < count; j++)
		if (fallCurrents[j].kind > 0.0f && fallCurrents[j].halfWidth > 0.0f)
			nearShare[j] = nearFraction(j);
	const auto levelShare = [&](std::size_t a_slot) { return a_near ? nearShare[a_slot] : 1.0f - nearShare[a_slot]; };  // This level's part of a landing
	const auto landingHere = [&](std::size_t a_slot) { return Solver::LANDING_SPLIT ? levelShare(a_slot) > 0.0f : ownedHere(fallCurrents[a_slot]); };
	auto& links = a_level.fallLinks;
	links.assign(count, {});
	// FALL_BANK: per group (its counter entry), the half-widths of its landings on this level and on the other
	std::vector<float> groupWidth[2];
	for (auto& widths : groupWidth)
		widths.assign(count, 0.0f);
	for (std::size_t j = 0; j < count && Solver::FALL_BANK; j++)
		if (const auto& c = fallCurrents[j]; c.kind > 0.0f && c.halfWidth > 0.0f && j < fallLinks.size() && fallLinks[j].feeds >= 0 && static_cast<std::size_t>(fallLinks[j].feeds) < count)
			groupWidth[0][fallLinks[j].feeds] += c.halfWidth * (Solver::LANDING_SPLIT ? levelShare(j) : ownedHere(c) ? 1.0f :
																													   0.0f);
	for (std::size_t j = 0; j < count && Solver::FALL_BANK; j++)
		if (const auto& c = fallCurrents[j]; c.kind > 0.0f && c.halfWidth > 0.0f && j < fallLinks.size() && fallLinks[j].feeds >= 0 && static_cast<std::size_t>(fallLinks[j].feeds) < count)
			groupWidth[1][fallLinks[j].feeds] += c.halfWidth * (Solver::LANDING_SPLIT ? 1.0f - levelShare(j) : ownedHere(c) ? 0.0f :
																															  1.0f);
	uint64_t hash = 1469598103934665603ull;  // Of the cross-level and sink links, so each change is logged once
	for (std::size_t i = 0; i < count; i++) {
		const auto& c = fallCurrents[i];
		const auto a3 = i < fallLinks.size() ? fallLinks[i] : FluidFieldSim::WaterfallSources::FallLink{};
		auto& link = links[i];
		link.share = a3.share;
		// An empty slot, or the other level's end; with FALL_BANK the near level drains the far level's brinks on the cells it
		// covers, the far level leaves those to it
		const bool here = c.kind > 0.0f ? landingHere(i) : ownedHere(c);
		if (!(c.halfWidth > 0.0f) || !(here || (Solver::FALL_BANK && a_near && c.kind <= 0.0f))) {
			link.feeds = Solver::FALL_NOT_OWNED;
			continue;
		}
		link.feeds = a3.feeds;
		if constexpr (Solver::FALL_BANK) {
			// A landing pours its part of its group's landings here; a brink banks the part of its group's landings there
			// (a landing across the cover, LANDING_SPLIT: near pours inside it, far outside it)
			const bool whole = c.kind <= 0.0f || !Solver::LANDING_SPLIT ? here : nearShare[i] >= 1.0f;
			link.cover = !settings.FarWater ? Solver::FALL_COVER_ALL : !a_near ? Solver::FALL_COVER_OUTSIDE :
			                                                       whole       ? Solver::FALL_COVER_ALL :
			                                                                     Solver::FALL_COVER_INSIDE;
			const float levelPart = c.kind > 0.0f && Solver::LANDING_SPLIT ? levelShare(i) : 1.0f;
			if (a3.feeds >= 0 && static_cast<std::size_t>(a3.feeds) < count) {
				const float mine = groupWidth[0][a3.feeds], theirs = groupWidth[1][a3.feeds];
				link.share = c.kind > 0.0f ? c.halfWidth * levelPart / mine : theirs / (mine + theirs);
			} else if (c.kind > 0.0f) {
				link.share = levelPart;  // A spring pours its part of its discharge here
			}
		}
		// Across levels: a landing whose group's counter brink is the other level's, a brink with none of its group's landings here
		bool across = !Solver::FALL_BANK && a3.feeds >= 0 && (c.kind <= 0.0f || static_cast<std::size_t>(a3.feeds) >= count || !ownedHere(fallCurrents[a3.feeds]));
		for (std::size_t j = 0; j < count && a3.feeds >= 0 && c.kind <= 0.0f && across; j++)
			across = !(fallCurrents[j].kind > 0.0f && j < fallLinks.size() && fallLinks[j].feeds == a3.feeds && ownedHere(fallCurrents[j]));
		if (across) {
			link.feeds = c.kind > 0.0f ? Solver::FALL_SPRING : Solver::FALL_OUTFLOW;
			hash = (hash ^ (2 * i + 1)) * 1099511628211ull;
		}
		if (c.kind > 0.0f && std::none_of(fallCurrents.begin(), fallCurrents.end(), [&](const auto& b) { return b.kind <= 0.0f && b.halfWidth > 0.0f && std::abs(b.level - c.level) <= LEVEL_MATCH; })) {
			link.sink = 1;
			hash = (hash ^ (2 * i + 2)) * 1099511628211ull;
		}
	}
	if (hash == a_level.loggedFallLinks)
		return;
	a_level.loggedFallLinks = hash;
	const char* levelName = a_near ? "near" : "far";
	for (std::size_t i = 0; i < count; i++) {
		const auto& c = fallCurrents[i];
		const auto a3 = i < fallLinks.size() ? fallLinks[i] : FluidFieldSim::WaterfallSources::FallLink{};
		if (links[i].feeds != Solver::FALL_NOT_OWNED && a3.feeds >= 0 && links[i].feeds < 0)
			logger::info("[Fluid Field] Falls ({}): {} {} at ({:.0f}, {:.0f}) links to an end on the other level: it is an {} here (not banked across levels)",
				levelName, c.kind > 0.0f ? "landing" : "brink", i, c.position[0], c.position[1], c.kind > 0.0f ? "spring" : "outflow");
		if (links[i].sink && globals::state->IsDeveloperMode())
			logger::info("[Fluid Field] Falls ({}): landing {} at ({:.0f}, {:.0f}) level {:.0f} has no brink in its body (A4: its body loses its inflow unless it reaches the sponge)",
				levelName, i, c.position[0], c.position[1], c.level);
	}
}

void FluidFieldShallowWater::ReadFallCounters(ID3D11DeviceContext* a_context, WaterLevel& a_level, bool a_near, float a_step, float a_deltaTime)
{
	using Solver = FluidFieldSim::ShallowWaterSolver;
	a_level.solver.QueueFallReadback(a_context);
	Solver::FallReadback readback;
	if (!a_level.solver.ReadFalls(a_context, readback))
		return;
	constexpr double M3_PER_U3 = 0.01428 * 0.01428 * 0.01428;
	constexpr float DRIVE_SECONDS = 0.5f;  // The drive's smoothing
	const auto& links = a_level.fallLinks;
	const std::size_t count = std::min({ links.size(), fallCurrents.size(), fallDischarges.size(), fallDrive.size(), static_cast<std::size_t>(Solver::MAX_FALL_CURRENTS) });
	const float ease = 1.0f - std::exp(-a_deltaTime / DRIVE_SECONDS);
	// u³ per counter unit: FALL_BANK counts depth over a near cell
	const float nearCell = settings.WaterSize / static_cast<float>(settings.WaterResolution);
	const double unit = (Solver::FALL_BANK ? nearCell * nearCell : 1.0f) / Solver::FALL_SCALE;
	for (std::size_t i = 0; i < count; i++)
		a_level.bankRate[i] = static_cast<float>(readback.taken[i] * unit / a_step);
	double drained = 0.0, bankedOut = 0.0, banked = 0.0, taken = 0.0, poured = 0.0, springs = 0.0;
	std::array<double, Solver::MAX_FALL_CURRENTS> pourVolume{};  // u³ each landing poured in the last sub-step
	uint32_t peak = 0;
	for (std::size_t i = 0; i < count; i++) {
		const auto& link = links[i];
		if (fallCurrents[i].kind <= 0.0f) {
			// Every counter (a group's sits at its lowest brink, whichever level owns that one)
			drained += readback.drained[i] * unit;
			bankedOut += (a_near ? farWater : nearWater).bankRate[i] * a_step;  // The share its brinks banked for the other level (counted there as taken)
			banked += readback.before[i] * unit;
			taken += readback.taken[i] * unit;
			peak = std::max(peak, readback.drained[i]);
			continue;
		}
		if (link.feeds == Solver::FALL_NOT_OWNED) {
			a_level.pourRate[i] = 0.0f;
			continue;
		}
		// What it poured in the last sub-step (the copy's counters are a frame or two old)
		const bool pours = readback.tally[4 * i] > 0 || (Solver::LANDING_WET && readback.tally[4 * i + 3] > 0);
		const bool linked = link.feeds >= 0 && link.feeds < static_cast<int32_t>(Solver::MAX_FALL_CURRENTS);
		const double volume = linked ? link.share * (static_cast<double>(readback.before[link.feeds]) + readback.taken[link.feeds]) * unit : link.share * fallDischarges[i] / M3_PER_U3 * a_step;
		if (pours) {
			(linked ? poured : springs) += volume;
			pourVolume[i] = volume;
		}
		const float rate = pours ? static_cast<float>(volume * M3_PER_U3 / a_step) : 0.0f;
		a_level.pourRate[i] += (rate - a_level.pourRate[i]) * ease;
		const float target = pours && fallDischarges[i] > 0.0f ? std::min(1.5f, static_cast<float>(volume * M3_PER_U3 / a_step / fallDischarges[i])) : 0.0f;
		fallDrive[i] += (target - fallDrive[i]) * ease;
	}
	if constexpr (Solver::RIM_NOTCH) {
		// Virtual sill: a brink's group's drained flow here (its counter, with the share it banked across), smoothed, over its
		// group's rim width here (FallSums) sets the critical depth h_c = (q² / g)^(1/3) its notch is cut for (Henderson 1966 §6)
		constexpr float NOTCH_SECONDS = 3.0f;  // 1 s rings at 0.25 h_c pin (harness h2/lip.py); 3 s settles in ~15 s
		const float notchEase = 1.0f - std::exp(-a_deltaTime / NOTCH_SECONDS);
		const double cell = a_near ? nearCell : nearCell * settings.FarWaterScale;
		const auto groupOf = [&](std::size_t a_slot) { return links[a_slot].feeds >= 0 ? static_cast<std::size_t>(links[a_slot].feeds) : a_slot; };
		auto& fallFlow = a_level.sillFlow;
		auto& fallSill = a_level.sill;
		fallFlow.resize(fallCurrents.size(), 0.0f);
		fallSill.resize(fallCurrents.size(), 0.0f);
		a_level.rimWidth.fill(0.0f);
		std::array<float, Solver::MAX_FALL_CURRENTS> groupFlow{};
		std::array<uint8_t, Solver::MAX_FALL_CURRENTS> hasGroup{};
		for (std::size_t i = 0; i < count; i++) {
			if (fallCurrents[i].kind > 0.0f || links[i].feeds == Solver::FALL_NOT_OWNED || groupOf(i) >= count)
				continue;
			const std::size_t g = groupOf(i);
			if (hasGroup[g])
				continue;
			hasGroup[g] = 1;
			uint32_t rimCells = 0;
			for (std::size_t j = 0; j < count; j++)
				if (fallCurrents[j].kind <= 0.0f && links[j].feeds != Solver::FALL_NOT_OWNED && groupOf(j) == g)
					rimCells += readback.tally[4 * j];
			// The group's flow over its whole rim: this level's cells and the other's, in world units (each level alone gave h_c 63-75 u)
			a_level.rimWidth[g] = static_cast<float>(rimCells * cell);
			groupFlow[g] = FluidFieldSim::FallChains::GroupFlow(static_cast<float>(readback.drained[g] * unit / a_step), links[i].share, (a_near ? farWater : nearWater).bankRate[g]);
		}
		for (std::size_t i = 0; i < count; i++) {
			if (fallCurrents[i].kind > 0.0f || links[i].feeds == Solver::FALL_NOT_OWNED || groupOf(i) >= count)
				continue;
			double poolFlow = 0.0, poolWidth = 0.0;
			std::array<uint8_t, Solver::MAX_FALL_CURRENTS> seen{};
			for (std::size_t j = 0; j < count; j++) {
				if (fallCurrents[j].kind > 0.0f || links[j].feeds == Solver::FALL_NOT_OWNED || groupOf(j) >= count)
					continue;
				if (std::abs(fallCurrents[j].level - fallCurrents[i].level) > 64.0f)
					continue;
				const std::size_t g = groupOf(j);
				if (seen[g])
					continue;
				seen[g] = 1;
				poolFlow += groupFlow[g];
				poolWidth += a_level.rimWidth[g] + (a_near ? farWater : nearWater).rimWidth[g];
			}
			if (poolWidth <= 0.0)
				continue;
			fallFlow[i] += (static_cast<float>(poolFlow) - fallFlow[i]) * notchEase;
			const double q = fallFlow[i] * M3_PER_U3 / (poolWidth * 0.01428);
			fallSill[i] = static_cast<float>(std::cbrt(q * q / 9.81) / 0.01428);
		}
	}
	if (!globals::state->IsDeveloperMode())
		return;
	const char* levelName = a_near ? "near" : "far";
	if constexpr (Solver::LEVEL_WATCH) {
		// A body whose median stays over vanilla's level by BODY_HIGH for BODY_HIGH_SECONDS: warned once per BODY_HIGH_SECONDS, by its first entry
		constexpr float BODY_HIGH_SECONDS = 5.0f;
		for (std::size_t i = 0; i < count; i++) {
			const auto level = links[i].feeds == Solver::FALL_NOT_OWNED ? BodyLevel{} : BodyLevelOf(&readback.levelHist[Solver::LEVEL_BINS * i]);
			a_level.bodyHighTime[i] = level.cells > 0 && level.median > BODY_HIGH ? a_level.bodyHighTime[i] + a_deltaTime : 0.0f;
			a_level.bodyWarnTime[i] -= a_deltaTime;
			const auto& c = fallCurrents[i];
			bool first = true;
			for (std::size_t j = 0; j < i && first; j++)
				first = links[j].feeds == Solver::FALL_NOT_OWNED || std::abs(fallCurrents[j].level - c.level) > 64.0f;  // FALL_LEVEL_MATCH
			if (a_level.bodyHighTime[i] >= BODY_HIGH_SECONDS && a_level.bodyWarnTime[i] <= 0.0f && first) {
				a_level.bodyWarnTime[i] = BODY_HIGH_SECONDS;
				logger::warn("[Fluid Field] Falls ({}): the body of {} {} (group {}) at ({:.0f}, {:.0f}) level {:.0f}: sim median {:+.0f} u over vanilla's for {:.0f} s ({} cells, {:.0f}% over {:+.0f} u)",
					levelName, c.kind > 0.0f ? "landing" : "brink", i, links[i].feeds >= 0 ? links[i].feeds : static_cast<int32_t>(i), c.position[0], c.position[1], c.level,
					level.median, a_level.bodyHighTime[i], level.cells, 100.0f * level.high, BODY_HIGH);
			}
		}
	}
	if ((a_level.fallLogTime -= a_deltaTime) > 0.0f)
		return;
	a_level.fallLogTime = 5.0f;
	logger::info("[Fluid Field] Falls ({}), last sub-step: brinks drained {:.0f} u³ ({:.0f} of it banked for the other level); landings poured {:.0f} u³ of the {:.0f} counted the sub-step before and {:.0f} taken from the other level's bank (the rest left at outflows or landings with no cells); springs {:.0f} u³",
		levelName, drained + bankedOut, bankedOut, poured, banked, taken, springs);
	const double levelCell = a_near ? nearCell : nearCell * settings.FarWaterScale;
	const auto inGrid = [&](const float a_position[2]) {
		const double res = a_level.solver.GetResolution();
		const double x = a_position[0] / levelCell - a_level.gridMin[0], y = a_position[1] / levelCell - a_level.gridMin[1];
		return x >= 0.0 && y >= 0.0 && x < res && y < res;
	};
	std::size_t landingsInGrid = 0;
	for (const auto& fall : fallSources.GetFalls())
		landingsInGrid += inGrid(fall.plunge) ? 1 : 0;
	logger::info("[Fluid Field] Falls ({}): {} foam emitters for {} landings in this grid", levelName, a_level.fallEmitters, landingsInGrid);
	// Per falls body, to read real data for falls-top detection: its brink's rim and flow, its landing's pour, the body's level
	const double cell = a_near ? nearCell : nearCell * settings.FarWaterScale;
	for (std::size_t i = 0; i < count; i++) {
		const auto& link = links[i];
		const auto& c = fallCurrents[i];
		if (link.feeds == Solver::FALL_NOT_OWNED || (c.kind <= 0.0f && !inGrid(c.position)))
			continue;
		const std::size_t group = link.feeds >= 0 ? static_cast<std::size_t>(link.feeds) : i;
		std::string body;
		if constexpr (Solver::LEVEL_WATCH) {
			const auto level = BodyLevelOf(&readback.levelHist[Solver::LEVEL_BINS * i]);
			// The median's bin (LEVEL_BIN wide), high end first for the bins under vanilla: "0..-16"
			const float binLow = level.median - 0.5f * Solver::LEVEL_BIN, binHigh = level.median + 0.5f * Solver::LEVEL_BIN;
			body = level.cells > 0 ? (binHigh <= 0.0f ? fmt::format("body {} cells, median bin {:.0f}..{:.0f} u over vanilla, {:.0f}% over {:+.0f}", level.cells, binHigh, binLow, 100.0f * level.high, BODY_HIGH) :
														fmt::format("body {} cells, median bin {:.0f}..{:.0f} u over vanilla, {:.0f}% over {:+.0f}", level.cells, binLow, binHigh, 100.0f * level.high, BODY_HIGH)) :
			                         "body not counted";
		}
		if (c.kind <= 0.0f) {
			const double flow = group < Solver::MAX_FALL_CURRENTS ? readback.drained[group] * unit / a_step * M3_PER_U3 : 0.0;
			logger::info("[Fluid Field] Falls body ({}): brink {} (group {}) at ({:.0f}, {:.0f}) level {:.0f}: rim {} cells ({:.0f} u wide), drained {:.2f} m3/s (smoothed {:.2f}), h_c {:.1f} u; {}",
				levelName, i, group, c.position[0], c.position[1], c.level, readback.tally[4 * i], readback.tally[4 * i] * cell,
				flow, i < a_level.sillFlow.size() ? a_level.sillFlow[i] * M3_PER_U3 : 0.0, i < a_level.sill.size() ? a_level.sill[i] : 0.0f, body);
		} else {
			logger::info("[Fluid Field] Falls body ({}): landing {} (group {}) at ({:.0f}, {:.0f}) level {:.0f}: poured {:.2f} m3/s over {:.0f} of {:.0f} footprint cells (weight / 4096); {}",
				levelName, i, group, c.position[0], c.position[1], c.level, pourVolume[i] / a_step * M3_PER_U3,
				readback.tally[4 * i] / 4096.0, (Solver::LANDING_WET ? readback.tally[4 * i + 3] : readback.tally[4 * i]) / 4096.0, body);
		}
	}
	if (peak >= 1u << 31)
		logger::warn("[Fluid Field] Falls ({}): a counter at {} units, over half a uint: FALL_SCALE leaves too little headroom", levelName, peak);
	for (std::size_t i = 0; i < count && Solver::LANDING_WET; i++)
		if (links[i].feeds != Solver::FALL_NOT_OWNED && fallCurrents[i].kind > 0.0f && readback.tally[4 * i] == 0 && readback.tally[4 * i + 3] > 0)
			logger::info("[Fluid Field] Falls ({}): landing {} at ({:.0f}, {:.0f}) has no vanilla-wet cell in its foot: it pours over the whole foot", levelName, i, fallCurrents[i].position[0], fallCurrents[i].position[1]);
	for (std::size_t i = 0; i < count; i++)
		if (links[i].feeds != Solver::FALL_NOT_OWNED && links[i].sink && readback.tally[4 * i] > 0) {
			const uint32_t wet = readback.tally[4 * i + 1], sponge = readback.tally[4 * i + 2];
			if (sponge > 0)
				logger::info("[Fluid Field] Falls ({}): landing {}'s body reaches the sponge ({} of {} wet cells): no A4 sink", levelName, i, sponge, wet);
			else
				logger::info("[Fluid Field] Falls ({}): landing {}'s body has no outlet: A4 sinks its inflow over {} wet cells", levelName, i, wet);
		}
}
