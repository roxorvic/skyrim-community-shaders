#include "FluidFieldGroundFog.h"

#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/UnifiedWater.h"
#include "Features/ViewAtmosphere.h"
#include "Features/VolumetricLighting.h"
#include "Features/VolumetricShadows.h"
#include "Features/WetnessEffects.h"
#include "FluidField/Field.h"
#include "FluidField/Fogginess.h"
#include "Menu.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/Climate.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"

#include <numbers>

#define I18N_KEY_PREFIX "feature.fluid_field_ground_fog."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	FluidFieldGroundFog::Settings,
	Enabled,
	FogDensity,
	GroundThickness,
	PoolDepth,
	EaseIn,
	Stir,
	Movers,
	DistantReach,
	Samples,
	SimSplit,
	CellsSplit,
	NoiseOneFetch,
	MarchResolution,
	InteriorFogDensity,
	InteriorGroundThickness,
	InteriorPoolDepth,
	InteriorEaseIn)

namespace
{
	void Tooltip(const char* a_text)
	{
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	}

	// 5h: Low, Performance, Balanced (the defaults), High (the look before 5f's savings), Reference
	struct FogQuality
	{
		uint marchResolution;
		bool simSplit, cellsSplit, noiseOneFetch;
	};
	constexpr FogQuality FOG_QUALITIES[] = { { 2, true, true, true }, { 1, true, true, true }, { 0, true, true, false }, { 0, false, false, false }, { 3, false, false, false } };
	constexpr uint FOG_QUALITY_SAMPLES = 24;
	constexpr int FOG_QUALITY_COUNT = static_cast<int>(std::size(FOG_QUALITIES));

	constexpr bool IsFogQuality(const FluidFieldGroundFog::Settings& a_settings, const FogQuality& a_quality)
	{
		return a_settings.MarchResolution == a_quality.marchResolution && a_settings.SimSplit == a_quality.simSplit && a_settings.CellsSplit == a_quality.cellsSplit && a_settings.NoiseOneFetch == a_quality.noiseOneFetch && a_settings.Samples == FOG_QUALITY_SAMPLES;
	}
	static_assert(IsFogQuality(FluidFieldGroundFog::Settings{}, FOG_QUALITIES[2]), "the default settings are the Balanced preset");

	/** The preset the settings match, or FOG_QUALITY_COUNT (Custom). */
	int MatchFogQuality(const FluidFieldGroundFog::Settings& a_settings)
	{
		int i = 0;
		while (i < FOG_QUALITY_COUNT && !IsFogQuality(a_settings, FOG_QUALITIES[i]))
			i++;
		return i;
	}
}

void FluidFieldGroundFog::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	Tooltip(T(TKEY("enabled_tooltip"), "Fog lying on the ground around you. It drains downhill, pools in hollows and spills off ledges."));
	if (solverFailed || drawFailed)
		ImGui::TextColored(Menu::GetSingleton()->GetTheme().StatusPalette.Error, "%s", T(TKEY("shader_compile_failed"), "Ground Fog shaders failed to compile, so the fog is off. Check CommunityShaders.log."));

	ImGui::SeparatorText(T(TKEY("outdoors"), "Outdoors"));
	ImGui::SliderFloat(T(TKEY("fog_density"), "Density"), &settings.FogDensity, 0.0f, 0.2f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("fog_density_tooltip"), "How thick the fog is inside its layer."));
	ImGui::SliderFloat(T(TKEY("ground_thickness"), "Ground Thickness"), &settings.GroundThickness, 5.0f, 60.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("ground_thickness_tooltip"), "How deep fog lies on open ground where it forms, in world units."));
	ImGui::SliderFloat(T(TKEY("pool_depth"), "Pool Depth"), &settings.PoolDepth, 10.0f, 120.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("pool_depth_tooltip"), "How deep fog gathers in hollows, in world units."));
	ImGui::SliderFloat(T(TKEY("ease_in"), "Ease In"), &settings.EaseIn, 2.0f, 120.0f, "%.0f s", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("ease_in_tooltip"), "How long fog takes to form back where it was parted or drained away."));

	if (ImGui::CollapsingHeader(T(TKEY("interiors"), "Interiors"))) {
		ImGui::PushID("InteriorsSection");
		ImGui::TextWrapped("%s", T(TKEY("interiors_hint"), "Dungeons, caves, mines and ruins use these instead of the values above. Each kind's own strength in GroundFogPlaces.json applies on top."));
		ImGui::SliderFloat(T(TKEY("interior_fog_density"), "Density"), &settings.InteriorFogDensity, 0.0f, 0.2f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip(T(TKEY("fog_density_tooltip"), "How thick the fog is inside its layer."));
		ImGui::SliderFloat(T(TKEY("interior_ground_thickness"), "Ground Thickness"), &settings.InteriorGroundThickness, 5.0f, 60.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip(T(TKEY("ground_thickness_tooltip"), "How deep fog lies on open ground where it forms, in world units."));
		ImGui::SliderFloat(T(TKEY("interior_pool_depth"), "Pool Depth"), &settings.InteriorPoolDepth, 10.0f, 120.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		Tooltip(T(TKEY("pool_depth_tooltip"), "How deep fog gathers in hollows, in world units."));
		ImGui::SliderFloat(T(TKEY("interior_ease_in"), "Ease In"), &settings.InteriorEaseIn, 2.0f, 120.0f, "%.0f s", ImGuiSliderFlags_AlwaysClamp);
		Tooltip(T(TKEY("ease_in_tooltip"), "How long fog takes to form back where it was parted or drained away."));
		ImGui::PopID();
	}

	ImGui::SeparatorText(T(TKEY("actors"), "Actors"));
	ImGui::SliderFloat(T(TKEY("fog_stir"), "Stirring"), &settings.Stir, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("fog_stir_tooltip"), "How hard moving actors push the fog aside, piling it in front and leaving a wake."));
	static constexpr uint MOVER_CAPS[] = { 64, 128, 256 };
	static constexpr const char* MOVER_LABELS[] = { "64", "128", "256" };
	int movers = settings.Movers <= MOVER_CAPS[0] ? 0 : settings.Movers <= MOVER_CAPS[1] ? 1 :
	                                                                                       2;
	if (ImGui::Combo(T(TKEY("movers"), "Movers"), &movers, MOVER_LABELS, IM_ARRAYSIZE(MOVER_LABELS)))
		settings.Movers = MOVER_CAPS[movers];
	Tooltip(T(TKEY("movers_tooltip"), "The most things moving the fog at once: actors' legs and bodies, weapons, projectiles, explosions, shouts and fires. Over it, the nearest to you count."));

	ImGui::SeparatorText(T(TKEY("quality"), "Quality"));
	const char* const qualities[] = { T(TKEY("fog_quality_low"), "Low"), T(TKEY("fog_quality_performance"), "Performance"), T(TKEY("fog_quality_balanced"), "Balanced"), T(TKEY("fog_quality_high"), "High"), T(TKEY("fog_quality_reference"), "Reference"), T(TKEY("fog_quality_custom"), "Custom") };
	const int quality = MatchFogQuality(settings);
	if (ImGui::BeginCombo(T(TKEY("fog_quality"), "Fog Quality"), qualities[quality])) {
		for (int i = 0; i < FOG_QUALITY_COUNT; i++) {
			if (ImGui::Selectable(qualities[i], i == quality)) {
				const FogQuality& preset = FOG_QUALITIES[i];
				settings.MarchResolution = preset.marchResolution;
				settings.SimSplit = preset.simSplit;
				settings.CellsSplit = preset.cellsSplit;
				settings.NoiseOneFetch = preset.noiseOneFetch;
				settings.Samples = FOG_QUALITY_SAMPLES;
			}
			if (i == quality)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	Tooltip(T(TKEY("fog_quality_tooltip"), "Sets the settings below together. Low and Performance march a quarter or half of the rays (grainier, and it shimmers more) with the cheaper noise; Balanced marches all of them, with the sim and the cells each over two frames; High runs every pass every frame; Reference marches every pixel's own ray with twice the samples, at several times the cost. Changing one below shows Custom."));
	float reach = settings.DistantReach * 100.0f;
	if (ImGui::SliderFloat(T(TKEY("distant_reach"), "Distant Fog Reach"), &reach, 30.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
		settings.DistantReach = reach / 100.0f;
	Tooltip(T(TKEY("distant_reach_tooltip"), "How far the distant fog reaches, as a share of the distant terrain's reach. It lies on the distant terrain, not on water."));
	if (FluidFieldSim::LandscapeDepth::GetReach() > 0.0f)
		ImGui::Text(T(TKEY("distant_reach_now"), "Distant fog reaches %.0f m"), DistantDistance() / 70.0f);
	static constexpr uint MIN_SAMPLES = 12, MAX_SAMPLES = 64;
	ImGui::SliderScalar(T(TKEY("samples"), "Samples"), ImGuiDataType_U32, &settings.Samples, &MIN_SAMPLES, &MAX_SAMPLES, "%u", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("samples_tooltip"), "Samples along each view ray through the fog. More: finer shadow edges and wakes, but the fog costs more, roughly in proportion."));
	ImGui::Checkbox(T(TKEY("sim_split"), "Sim Over Two Frames"), &settings.SimSplit);
	Tooltip(T(TKEY("sim_split_tooltip"), "At 57 fps and over, the fog's swirl and its flow each step every other frame, over both frames' time: about 0.09 ms less a frame. The fog's body moves in 30 Hz steps; its clumps, the cuts round legs and the draw stay at the frame rate."));
	ImGui::Checkbox(T(TKEY("cells_split"), "Cells Over Two Frames"), &settings.CellsSplit);
	Tooltip(T(TKEY("cells_split_tooltip"), "The fog's cells (their depth and light for the draw) are updated in every other band of rows a frame: about 0.03 ms less a frame. Half of them are a frame older."));
	ImGui::Checkbox(T(TKEY("noise_one_fetch"), "Cheaper Noise"), &settings.NoiseOneFetch);
	Tooltip(T(TKEY("noise_one_fetch_tooltip"), "The clump noise from one texture holding both its sizes: half the noise reads a sample. The fine detail sits at a slightly different scale, so the clump pattern changes a little."));
	const char* const resolutions[] = { T(TKEY("march_full"), "Full"), T(TKEY("march_checkerboard"), "Checkerboard"), T(TKEY("march_quarter"), "Quarter"), T(TKEY("march_native"), "Native") };
	int resolution = static_cast<int>(std::min(settings.MarchResolution, 3u));
	if (ImGui::Combo(T(TKEY("march_resolution"), "March Resolution"), &resolution, resolutions, IM_ARRAYSIZE(resolutions)))
		settings.MarchResolution = static_cast<uint>(resolution);
	Tooltip(T(TKEY("march_resolution_tooltip"), "How many of the fog's view rays are marched a frame. Full: all. Checkerboard: half, with 1.5 times the samples each (0.1 to 0.2 ms less). Quarter: a quarter, with twice the samples (0.2 to 0.35 ms less). The others are rebuilt from their neighbours and the last frames: grainier, and it shimmers more. Native: every pixel's own ray, with twice the samples: several times the cost, for screenshots and comparisons."));
}

void FluidFieldGroundFog::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	if (IsActive()) {
		ImGui::Text(T(TKEY("ground_status"), "Ground: %zu tiles queued, %u provisional, %.3f ms a frame"), ground.GetQueued(), ground.GetProvisional(), groundMs);
		ImGui::Text(T(TKEY("draw_status"), "Fog draw: %s; %u a frame, into render target %u"), drawSkipped ? drawSkipped : "drawn", drawsAFrame, drawTarget);
		ImGui::Text(T(TKEY("movers_status"), "Movers: %zu pushing and %zu cutting found, %zu and %zu kept, %.3f ms a frame"), airSources.GetGathered()[0], airSources.GetGathered()[1], airSources.GetPushers().size(), airSources.GetContacts().size(), moversMs);
		if (const auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
			// 5j: where the fog's wind blows toward (degrees clockwise from north)
			const float toward = std::fmod(810.0f - std::fmod(sky->windAngle * 180.0f / std::numbers::pi_v<float>, 360.0f), 360.0f);
			ImGui::Text(T(TKEY("fogginess_status"), "Fogginess %.2f (weather's %.2f): hour %.2f, weather %.2f (EHF x%.2f), season %.2f, wind thins %.2f"), fogginess, weatherFog, fogTerms[0], fogTerms[1], fogTerms[2], fogTerms[3], fogTerms[4]);
			ImGui::Text(T(TKEY("wind_status"), "Wind %.2f (its weather's %.2f), blowing toward %.0f deg from north, storminess %.2f"), sky->windSpeed, sky->currentWeather->data.windSpeed / 255.0f, toward, storminess);
		}
	}
	ImGui::Checkbox(T(TKEY("debug_ground"), "Show Ground Map"), &showGround);
	Tooltip(T(TKEY("debug_ground_tooltip"), "Colours every surface by what the fog takes it for: green ground fog may form on, red rock, yellow too steep, cyan water, grey not ground, blue not built yet (the loaded landscape). Striped: still being built. Brighter: fog lying there."));
	ImGui::Checkbox(T(TKEY("debug_drawn"), "Show Drawn Fog Cells"), &showDrawnCells);
	Tooltip(T(TKEY("debug_drawn_tooltip"), "Over the fog, colours every surface by the cell the fog's draw reads there: green fog (brighter: deeper), magenta drawn under 70% of the simulated depth (a ceiling or an edge holds it), red no vote (rock, a wall, nothing), grey out of the fog's reach."));
	ImGui::Checkbox(T(TKEY("debug_navmesh"), "Show Navmesh"), &showNavmesh);
	Tooltip(T(TKEY("debug_navmesh_tooltip"), "Indoors, draws the cell's navmesh round you as lines (seen through walls): green level with your feet, blue below, yellow above. Fog lies on it."));
	if (Util::Button(T(TKEY("reset_field"), "Reset Field")))
		queuedReset = true;
	if (Util::Button(T(TKEY("dump_ground_jobs"), "Dump Ground Jobs (TEMP)")))
		queuedDump = true;
	Tooltip(T(TKEY("dump_ground_jobs_tooltip"), "TEMP: rebuilds the ground tile under you and its eight neighbours once and writes their inputs beside the ground cache (x.y.job), for the offline harness."));

	ImGui::SeparatorText(T(TKEY("tuning"), "Tuning (not saved)"));
	ImGui::SliderFloat(T(TKEY("debug_noise_flow"), "Noise Scroll"), &noiseFlow, 0.0f, 8.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("debug_noise_flow_tooltip"), "Tuning, not saved. How many times the fog's own speed its clump pattern scrolls at. 0: the pattern moves only with the curls a mover leaves. It was fixed at 6."));
	ImGui::SliderFloat(T(TKEY("debug_fogginess"), "Fogginess Override"), &debugFogginess, -0.05f, 1.0f, debugFogginess < 0.0f ? T(TKEY("debug_fogginess_off"), "off") : "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("debug_fogginess_tooltip"), "Tuning, not saved. Forces how foggy it is, 0 none to 1 full: receptive places (hollows, valleys, still water) fill first and clear last. Left of 0: off, the hour, weather, season and wind decide."));
	ImGui::Checkbox(T(TKEY("debug_follow_timescale"), "Fog Follows Timescale"), &followTimescale);
	Tooltip(T(TKEY("debug_follow_timescale_tooltip"), "Tuning, not saved. The fog forms, clears and follows the hour and weather as many times faster as the timescale is over 20 (never slower), so at a showcase's timescale it keeps up with the clock. Off: real seconds, as tuned."));
	ImGui::SliderFloat(T(TKEY("debug_noise_contrast"), "Clump Contrast"), &noiseContrast, 0.5f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Tooltip(T(TKEY("debug_noise_contrast_tooltip"), "Tuning, not saved. Stretches the clump pattern round its middle. Higher: the layer breaks into clearer clumps and gaps."));
}

#undef I18N_KEY_PREFIX

void FluidFieldGroundFog::LoadSettings(json& o_json)
{
	try {
		settings = o_json;
	} catch (const json::exception& e) {
		logger::warn("[Fluid Field] Malformed Ground Fog settings, using defaults: {}", e.what());
		settings = {};
	}
	const Settings defaults{};
	const auto clamp = [](float a_value, float a_min, float a_max, float a_default) { return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default; };
	settings.FogDensity = clamp(settings.FogDensity, 0.0f, 0.2f, defaults.FogDensity);
	settings.GroundThickness = clamp(settings.GroundThickness, 5.0f, 60.0f, defaults.GroundThickness);
	settings.PoolDepth = clamp(settings.PoolDepth, 10.0f, 120.0f, defaults.PoolDepth);
	settings.EaseIn = clamp(settings.EaseIn, 2.0f, 120.0f, defaults.EaseIn);
	settings.InteriorFogDensity = clamp(settings.InteriorFogDensity, 0.0f, 0.2f, defaults.InteriorFogDensity);
	settings.InteriorGroundThickness = clamp(settings.InteriorGroundThickness, 5.0f, 60.0f, defaults.InteriorGroundThickness);
	settings.InteriorPoolDepth = clamp(settings.InteriorPoolDepth, 10.0f, 120.0f, defaults.InteriorPoolDepth);
	settings.InteriorEaseIn = clamp(settings.InteriorEaseIn, 2.0f, 120.0f, defaults.InteriorEaseIn);
	settings.Stir = clamp(settings.Stir, 0.0f, 3.0f, defaults.Stir);
	settings.Movers = settings.Movers <= 64 ? 64 : settings.Movers <= 128 ? 128 :
	                                                                        256;
	settings.DistantReach = clamp(settings.DistantReach, 0.3f, 1.0f, defaults.DistantReach);
	settings.Samples = std::clamp(settings.Samples, 12u, 64u);
	settings.MarchResolution = std::min(settings.MarchResolution, 3u);
}

void FluidFieldGroundFog::DrawNavmeshOverlay()
{
	auto* tes = RE::TES::GetSingleton();
	auto* cell = tes ? tes->interiorCell : nullptr;
	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* playerCamera = RE::PlayerCamera::GetSingleton();
	if (!showNavmesh || !cell || !player || !playerCamera || !playerCamera->cameraRoot)
		return;
	RE::NiCamera* camera = nullptr;
	for (auto& child : playerCamera->cameraRoot->GetChildren())
		if ((camera = netimmerse_cast<RE::NiCamera*>(child.get())))
			break;
	const auto* navmeshes = cell->GetRuntimeData().navMeshes;
	if (!camera || !navmeshes)
		return;
	constexpr float REACH = 2000.0f;
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const auto feet = player->GetPosition();
	auto* drawList = ImGui::GetBackgroundDrawList();
	for (const auto& mesh : navmeshes->navMeshes) {
		if (!mesh)
			continue;
		const auto& vertices = mesh->vertices;
		for (const auto& triangle : mesh->triangles) {
			if (triangle.vertices[0] >= vertices.size() || triangle.vertices[1] >= vertices.size() || triangle.vertices[2] >= vertices.size())
				continue;
			const RE::NiPoint3 corners[3] = { vertices[triangle.vertices[0]].location, vertices[triangle.vertices[1]].location, vertices[triangle.vertices[2]].location };
			const RE::NiPoint3 centre = (corners[0] + corners[1] + corners[2]) / 3.0f;
			if (centre.GetDistance(feet) > REACH)
				continue;
			ImVec2 points[3];
			bool visible = true;
			for (int k = 0; k < 3 && visible; k++) {
				float x = 0.0f, y = 0.0f, z = 0.0f;
				visible = camera->WorldPtToScreenPt3(corners[k], x, y, z, 1e-5f) && z > 0.0f;
				points[k] = ImVec2(x * display.x, (1.0f - y) * display.y);
			}
			if (!visible)
				continue;
			const float rise = centre.z - feet.z;
			const ImU32 colour = std::abs(rise) < 64.0f ? IM_COL32(40, 230, 60, 200) : rise < 0.0f ? IM_COL32(60, 120, 255, 200) :
			                                                                                         IM_COL32(255, 210, 40, 200);
			drawList->AddTriangle(points[0], points[1], points[2], colour, 1.0f);
		}
	}
}

FluidFieldGroundFog::Settings FluidFieldGroundFog::ActiveSettings() const
{
	Settings active = settings;
	if (currentPlace) {
		active.FogDensity = settings.InteriorFogDensity;
		active.GroundThickness = settings.InteriorGroundThickness;
		active.PoolDepth = settings.InteriorPoolDepth;
		active.EaseIn = settings.InteriorEaseIn;
	}
	return active;
}

void FluidFieldGroundFog::SaveSettings(json& o_json)
{
	o_json = settings;
}

void FluidFieldGroundFog::RestoreDefaultSettings()
{
	settings = {};
}

namespace
{
	/** @brief 4z5: the ground fog at t2 for Volumetric Lighting's composite (ISCompositeLensFlareVolumetricLighting.hlsl),
	 * the slot restored after. */
	template <int ID>
	struct VolumetricLightingComposite
	{
		static void thunk(void* a_shader, RE::BSTriShape* a_shape, RE::ImageSpaceEffectParam* a_param)
		{
			auto* context = globals::d3d::context;
			winrt::com_ptr<ID3D11ShaderResourceView> previous;
			context->PSGetShaderResources(2, 1, previous.put());
			ID3D11ShaderResourceView* fog = globals::features::fluidFieldGroundFog.GetRaysFog();
			context->PSSetShaderResources(2, 1, &fog);
			func(a_shader, a_shape, a_param);
			ID3D11ShaderResourceView* restored = previous.get();
			context->PSSetShaderResources(2, 1, &restored);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void FluidFieldGroundFog::PostPostLoad()
{
	FluidFieldSim::Field::Get().RegisterListeners();
	stl::write_vfunc<0x1, VolumetricLightingComposite<0>>(RE::VTABLE_BSImagespaceShaderISCompositeVolumetricLighting[3]);
	stl::write_vfunc<0x1, VolumetricLightingComposite<1>>(RE::VTABLE_BSImagespaceShaderISCompositeLensFlareVolumetricLighting[3]);
}

void FluidFieldGroundFog::DataLoaded()
{
	FluidFieldSim::AirSources::Install();
	FluidFieldSim::LandscapeDepth::Install();
	LoadPlaces();
}

void FluidFieldGroundFog::LoadPlaces()
{
	places.clear();
	const auto path = Util::PathHelpers::GetCommunityShaderPath() / "FluidField" / "GroundFogPlaces.json";
	std::ifstream file(path);
	if (!file) {
		logger::warn("[Fluid Field] Ground fog: no {} (no fog indoors)", path.string());
		return;
	}
	try {
		const json data = json::parse(file);
		for (const auto& entry : data.at("dungeons")) {
			Place place;
			place.name = entry.value("name", std::string{});
			place.keywords = entry.at("keywords").get<std::vector<std::string>>();
			place.amount = std::clamp(entry.value("amount", 1.0f), 0.0f, 4.0f);
			place.density = std::clamp(entry.value("density", 1.0f), 0.0f, 4.0f);
			if (entry.contains("tint"))
				for (std::size_t i = 0; i < 3; i++)
					place.tint[i] = std::clamp(entry.at("tint").at(i).get<float>(), 0.0f, 2.0f);
			places.push_back(std::move(place));
		}
		logger::info("[Fluid Field] Ground fog: {} dungeon kinds", places.size());
	} catch (const std::exception& e) {
		places.clear();
		logger::warn("[Fluid Field] Ground fog: {} unreadable ({}): no fog indoors", path.string(), e.what());
	}
}

const FluidFieldGroundFog::Place* FluidFieldGroundFog::FindPlace() const
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	const auto* location = player ? player->GetCurrentLocation() : nullptr;
	if (!location)
		return nullptr;
	for (const auto& place : places)
		for (const auto* at = location; at; at = at->parentLoc)
			for (const auto& keyword : place.keywords)
				if (at->HasKeywordString(keyword))
					return &place;
	return nullptr;
}

void FluidFieldGroundFog::ClearShaderCache()
{
	solver.ReleaseShaders();
	solverFailed = false;
	groundFogCS = nullptr;
	marchCS = {};
	temporalSplitCS = {};
	groundFogCompositeCS = nullptr;
	groundFogCompositeNativeCS = nullptr;
	groundFogTemporalCS = nullptr;
	groundDebugCS = nullptr;
	fogTopCS = {};
	fogTop3HalfCS = nullptr;
	drawFailed = false;
}

float FluidFieldGroundFog::DistantDistance() const
{
	return settings.DistantReach * FluidFieldSim::LandscapeDepth::GetReach();
}

void FluidFieldGroundFog::Release()
{
	ground.Release();
	FluidFieldSim::LandscapeDepth::SetEnabled(false);
	solver.ReleaseResources();
	solver.ReleaseShaders();
	cellSize = 0.0f;
	fogReady = false;
	groundFogCS = nullptr;
	marchCS = {};
	temporalSplitCS = {};
	groundFogCompositeCS = nullptr;
	groundFogCompositeNativeCS = nullptr;
	groundDebugCS = nullptr;
	groundFogCB = nullptr;
	groundDebugCB = nullptr;
	linearSampler = nullptr;
	noiseSRVs = {};
	wrapSampler = nullptr;
	shadowSampler = nullptr;
	fogHalf.reset();
	fogHalfDistance.reset();
	fogHalfRebuilt.reset();
	fogHistory = {};
	fogHistoryDistance = {};
	historyValid = false;
	groundFogTemporalCS = nullptr;
	ReleaseFogTop();
}

void FluidFieldGroundFog::ReleaseFogTop()
{
	fogTopCS = {};
	fogTop3HalfCS = nullptr;
	drawAUAV = nullptr;
	drawBUAV = nullptr;
	lightFarUAV = nullptr;
	drawASRV = nullptr;
	drawBSRV = nullptr;
	lightFarSRV = nullptr;
	drawA = nullptr;
	drawB = nullptr;
	cellLightUAV = nullptr;
	cellLightSRV = nullptr;
	cellLight = nullptr;
	cellTopUAV = nullptr;
	cellTopSRV = nullptr;
	cellTop = nullptr;
	cellFogTopUAV = nullptr;
	cellFogTopSRV = nullptr;
	cellFogTop = nullptr;
	sunShadowGrid.reset();
	lightFar = nullptr;
	fogTopMipSRVs = {};
	fogTopMipUAVs = {};
	fogTopRawUAV = nullptr;
	fogTopRawSRV = nullptr;
	fogTopSRV = nullptr;
	fogTopRaw = nullptr;
	fogTop = nullptr;
}

bool FluidFieldGroundFog::EnsureFogTop()
{
	if (fogTop)
		return true;
	auto* device = globals::d3d::device;
	D3D11_TEXTURE2D_DESC desc{ .Width = TOP_TEXELS, .Height = TOP_TEXELS, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
	bool ok = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, fogTopRaw.put())) && SUCCEEDED(device->CreateShaderResourceView(fogTopRaw.get(), nullptr, fogTopRawSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(fogTopRaw.get(), nullptr, fogTopRawUAV.put()));
	desc.MipLevels = TOP_MIPS;
	ok = ok && SUCCEEDED(device->CreateTexture2D(&desc, nullptr, fogTop.put())) && SUCCEEDED(device->CreateShaderResourceView(fogTop.get(), nullptr, fogTopSRV.put()));
	for (uint32_t m = 0; ok && m < TOP_MIPS; m++) {
		const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = DXGI_FORMAT_R32_FLOAT, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = m, .MipLevels = 1 } };
		const D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = DXGI_FORMAT_R32_FLOAT, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = m } };
		ok = SUCCEEDED(device->CreateShaderResourceView(fogTop.get(), &srvDesc, fogTopMipSRVs[m].put())) && SUCCEEDED(device->CreateUnorderedAccessView(fogTop.get(), &uavDesc, fogTopMipUAVs[m].put()));
	}
	D3D11_TEXTURE2D_DESC lightDesc{ .Width = GRID_RESOLUTION, .Height = GRID_RESOLUTION, .MipLevels = 1, .ArraySize = 2, .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, drawA.put())) && SUCCEEDED(device->CreateShaderResourceView(drawA.get(), nullptr, drawASRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(drawA.get(), nullptr, drawAUAV.put()));
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, drawB.put())) && SUCCEEDED(device->CreateShaderResourceView(drawB.get(), nullptr, drawBSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(drawB.get(), nullptr, drawBUAV.put()));
	lightDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, cellLight.put())) && SUCCEEDED(device->CreateShaderResourceView(cellLight.get(), nullptr, cellLightSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(cellLight.get(), nullptr, cellLightUAV.put()));
	lightDesc.ArraySize = 1;
	lightDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;  // 5a4: y the height under which a lower level applies; 5f1: z, w the gap
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, cellTop.put())) && SUCCEEDED(device->CreateShaderResourceView(cellTop.get(), nullptr, cellTopSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(cellTop.get(), nullptr, cellTopUAV.put()));
	lightDesc.Format = DXGI_FORMAT_R32_FLOAT;
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, cellFogTop.put())) && SUCCEEDED(device->CreateShaderResourceView(cellFogTop.get(), nullptr, cellFogTopSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(cellFogTop.get(), nullptr, cellFogTopUAV.put()));
	lightDesc.Width = lightDesc.Height = TOP_TEXELS;
	lightDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // 5j: z the land's fog share (GroundFogCS TOP 3)
	ok = ok && SUCCEEDED(device->CreateTexture2D(&lightDesc, nullptr, lightFar.put())) && SUCCEEDED(device->CreateShaderResourceView(lightFar.get(), nullptr, lightFarSRV.put())) && SUCCEEDED(device->CreateUnorderedAccessView(lightFar.get(), nullptr, lightFarUAV.put()));
	if (!ok) {
		ReleaseFogTop();
		return false;
	}
	Util::SetResourceName(fogTopRaw.get(), "FluidField::FogTopRaw");
	Util::SetResourceName(fogTop.get(), "FluidField::FogTop");
	Util::SetResourceName(drawA.get(), "FluidField::FogDrawA");
	Util::SetResourceName(drawB.get(), "FluidField::FogDrawB");
	Util::SetResourceName(cellLight.get(), "FluidField::FogCellLight");
	Util::SetResourceName(cellTop.get(), "FluidField::FogCellTop");
	Util::SetResourceName(cellFogTop.get(), "FluidField::FogCellFogTop");
	Util::SetResourceName(lightFar.get(), "FluidField::FogLightFar");
	return true;
}

void FluidFieldGroundFog::BuildFogTop(ID3D11DeviceContext* a_context)
{
	const auto pass = [&](ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* a_in, ID3D11UnorderedAccessView* a_out, uint32_t a_size) {
		ID3D11ShaderResourceView* nullSRV = nullptr;
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		a_context->CSSetShaderResources(16, 1, &a_in);
		a_context->CSSetUnorderedAccessViews(0, 1, &a_out, nullptr);
		a_context->CSSetShader(a_shader, nullptr, 0);
		a_context->Dispatch((a_size + 7) / 8, (a_size + 7) / 8, 1);
		a_context->CSSetShaderResources(16, 1, &nullSRV);
		a_context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	};
	pass(fogTopCS[0].get(), cellFogTopSRV.get(), fogTopRawUAV.get(), TOP_TEXELS);
	pass(fogTopCS[1].get(), fogTopRawSRV.get(), fogTopMipUAVs[0].get(), TOP_TEXELS);
	for (uint32_t m = 1; m < TOP_MIPS; m++)
		pass(fogTopCS[2].get(), fogTopMipSRVs[m - 1].get(), fogTopMipUAVs[m].get(), TOP_TEXELS >> m);
}

bool FluidFieldGroundFog::EnsureSolver()
{
	if (solverFailed)
		return false;
	if (!solver.HasResources()) {
		try {
			solver.CreateResources(globals::d3d::device, GRID_RESOLUTION, [](ID3D11DeviceChild* object, const char* name) { Util::SetResourceName(object, "%s", name); });
		} catch (const winrt::hresult_error& e) {
			logger::error("[Fluid Field] Ground fog could not create its textures: {}", winrt::to_string(e.message()));
			solverFailed = true;
			return false;
		}
	}
	if (!solver.HasShaders() && !solver.CompileShaders([](const wchar_t* fileName) {
			const auto path = std::filesystem::path("Data\\Shaders\\FluidField") / fileName;
			return reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), {}, "cs_5_0"));
		})) {
		logger::error("[Fluid Field] Ground fog solver shaders failed to compile; the fog stays off");
		solverFailed = true;
		return false;
	}
	return true;
}

FluidFieldSim::FogGround FluidFieldGroundFog::MakeGround() const
{
	FluidFieldSim::FogGround out;
	out.tiles = ground.GetSRV();
	out.land = ground.GetLandSRV();
	out.tileMin[0] = ground.GetTileMin()[0];
	out.tileMin[1] = ground.GetTileMin()[1];
	std::memcpy(out.slots.data(), ground.GetSlots().data(), sizeof(out.slots));
	out.landCell[0] = ground.GetLandCell()[0];
	out.landCell[1] = ground.GetLandCell()[1];
	out.landVersion = ground.GetLandVersion();
	out.slotYouth = ground.GetSlotYouth();
	out.landYouth = ground.GetLandYouth();
	out.anyYoung = ground.AnyYoung();
	// 5j: Unified Water's flowmap, in Tamriel only (it is built from Tamriel's flow textures): x = (x / 4096 + offset x) * 64 /
	// width, y flipped (UnifiedWater/Flowmap.cpp GenerateFlowmap)
	static const auto* tamriel = RE::TESForm::LookupByEditorID<RE::TESWorldSpace>("Tamriel");
	const auto* tes = RE::TES::GetSingleton();
	RE::NiPointer<RE::NiSourceTexture> flowTexture;
	if (const auto* flowmap = globals::features::unifiedWater.loaded ? globals::features::unifiedWater.GetFlowmap() : nullptr;
		flowmap && tamriel && tes && !tes->interiorCell && tes->GetRuntimeData2().worldSpace == tamriel && flowmap->TryGetFlowmap(flowTexture)) {
		const float width = static_cast<float>(flowmap->GetWidth()), height = static_cast<float>(flowmap->GetHeight());
		out.flow = flowTexture->rendererTexture->resourceView;
		out.flowUV[0] = 64.0f / (4096.0f * width);
		out.flowUV[1] = -64.0f / (4096.0f * height);
		out.flowUV[2] = static_cast<float>(flowmap->GetOffsetX()) * 64.0f / width;
		out.flowUV[3] = 1.0f - static_cast<float>(flowmap->GetOffsetY()) * 64.0f / height;
	}
	return out;
}

namespace
{
	/** @brief 5j: TreeWind::GetStorminess at Tree Wind's defaults: the weather's type or its wind, whichever is stormier. */
	float Storminess(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return 0.0f;
		using Flag = RE::TESWeather::WeatherDataFlag;
		const auto& flags = a_weather->data.flags;
		const float type = flags.any(Flag::kRainy) ? 1.0f : flags.any(Flag::kSnow) ? 0.85f :
		                                                flags.any(Flag::kCloudy)   ? 0.35f :
		                                                                             0.0f;
		const float wind = static_cast<float>(a_weather->data.windSpeed) / 255.0f;
		return std::clamp(std::max(type, (wind - 0.15f) / (0.6f - 0.15f)), 0.0f, 1.0f);
	}
}

void FluidFieldGroundFog::UpdateWind(float a_deltaTime)
{
	const auto* sky = RE::Sky::GetSingleton();
	if (!sky)
		return;
	// Tree Wind's clock (BaseSpeed 0.6, WindSpeedGain 1.4), wrapped at 200 pi: whole cycles of every gust frequency
	windPhase = std::fmod(windPhase + a_deltaTime * (0.6f + 1.4f * std::clamp(sky->windSpeed, 0.0f, 1.0f)), 200.0f * std::numbers::pi_v<float>);
	const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
	storminess = sky->lastWeather ? std::lerp(Storminess(sky->lastWeather), Storminess(sky->currentWeather), pct) : Storminess(sky->currentWeather);
}

void FluidFieldGroundFog::UpdateFogginess(float a_deltaTime)
{
	namespace F = FluidFieldSim::Fogginess;
	float target = 1.0f, weather = 0.0f, strip = 0.0f;
	const auto* sky = RE::Sky::GetSingleton();
	const auto* calendar = RE::Calendar::GetSingleton();
	if (!currentPlace && sky && calendar) {
		const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
		const auto kind = [](const RE::TESWeather* a_weather) { return a_weather ? F::WeatherKind(a_weather->data.flags.underlying(), a_weather->fogData.dayMax) : 0.0f; };
		const float rain = globals::features::wetnessEffects.loaded ? std::clamp(globals::features::wetnessEffects.GetCommonBufferData().Raining, 0.0f, 1.0f) : 0.0f;
		// EHF's density over its own where a scene layer sets it (a weather's, a time of day's); shortcut: its lower layer only
		float ehf = 1.0f;
		if (globals::features::exponentialHeightFog.loaded)
			if (const json* base = SceneSettingsManager::GetSingleton()->FindAppliedBaseline({ "ExponentialHeightFog", {}, "fogDensity" }); base && base->is_number() && base->get<float>() > 0.0f)
				ehf = globals::features::exponentialHeightFog.settings.fogDensity / base->get<float>();
		const float weatherKind = sky->lastWeather ? std::lerp(kind(sky->lastWeather), kind(sky->currentWeather), pct) : kind(sky->currentWeather);
		weather = F::Weather(weatherKind, sky->windSpeed, sky->fogFar, rain, ehf);
		const auto day = sky->currentClimate ? Util::Climate::GetDayHours(*sky->currentClimate) : Util::Climate::DayHours{ 5.0f, 6.0f, 7.0f, 17.0f, 18.5f, 20.0f };
		const float hour = F::Hour(calendar->GetHour(), day.nightEnd, day.sunrisePeak + F::DAWN_AFTER, day.dayEnd, day.nightStart);
		// 5l13: the sun's day (full from the sunrise's end to the sunset's start) times how sunny the weather is
		const auto sunny = [](const RE::TESWeather* a_weather) {
			using Flag = RE::TESWeather::WeatherDataFlag;
			return !a_weather ? 1.0f : a_weather->data.flags.any(Flag::kRainy, Flag::kSnow) ? 0.1f :
			                       a_weather->data.flags.any(Flag::kCloudy)                 ? 0.4f :
			                                                                                  1.0f;
		};
		sunDay = F::Smooth(day.sunrisePeak, day.dayStart, calendar->GetHour()) * (1.0f - F::Smooth(day.dayEnd, day.sunsetPeak, calendar->GetHour())) * (sky->lastWeather ? std::lerp(sunny(sky->lastWeather), sunny(sky->currentWeather), pct) : sunny(sky->currentWeather));
		const float season = F::Season(static_cast<float>(calendar->GetMonth()) + std::clamp((calendar->GetDay() - 1.0f) / 30.0f, 0.0f, 1.0f));
		const float thin = F::WindThin(sky->windSpeed);
		// 5l4: the fogginess as if calm; what the wind takes, it takes where it blows (FogInputsCS), not everywhere at once
		target = F::Combine(hour, F::Weather(weatherKind, 0.0f, sky->fogFar, rain, ehf), season, 0.0f);
		strip = target > 0.0f ? std::clamp(1.0f - F::Combine(hour, weather, season, thin) / target, 0.0f, 1.0f) : 0.0f;
		snowShare = F::SnowShare(calendar->GetMonth());
		fogTerms = { hour, weather, ehf, season, thin };
	}
	// Smooth by the weather's blend and the hour already; eased so a forced weather or a cell change does not strip it at once;
	// 5l6: with the debug toggle, in game time over the default timescale, so it keeps up with the hours at a showcase's
	// timescale
	timeRate = followTimescale && calendar && calendar->timeScale ? std::max(calendar->timeScale->value / TIMESCALE, 1.0f) : 1.0f;
	const float ease = snapFogginess ? 1.0f : 1.0f - std::exp(-a_deltaTime * timeRate / ActiveSettings().EaseIn);
	fogginess += (target - fogginess) * ease;
	windStrip += (strip - windStrip) * ease;
	weatherFog += (weather - weatherFog) * ease;
	snapFogginess = false;
	if (debugFogginess >= 0.0f)
		fogginess = debugFogginess;
}

FluidFieldSim::FogLayerParams FluidFieldGroundFog::MakeLayer() const
{
	FluidFieldSim::FogLayerParams layer;
	const auto active = ActiveSettings();
	const float amount = currentPlace ? currentPlace->amount : 1.0f;
	layer.groundThickness = active.GroundThickness * amount;
	layer.poolDepth = std::max(active.PoolDepth, layer.groundThickness);
	layer.sourceRate = timeRate / active.EaseIn;
	// 5j: the engine's live wind, blended across weather changes as the sky is: Sky::windSpeed 0 to 1, Sky::windAngle
	// counter-clockwise from +x, the way rain and snow drift (TreeWind.hlsli)
	if (const auto* sky = RE::Sky::GetSingleton(); sky && !currentPlace) {
		// Any real wind carries it visibly (square root, from a floor); only a near calm leaves it still
		const float wind = std::clamp(sky->windSpeed, 0.0f, 1.0f);
		const float speed = wind < CALM_WIND ? 0.0f : std::lerp(MIN_WIND_DRIFT, MAX_WIND_DRIFT, std::sqrt(wind));
		layer.wind[0] = std::cos(sky->windAngle) * speed;
		layer.wind[1] = std::sin(sky->windAngle) * speed;
		layer.windPhase = windPhase;
		layer.storminess = storminess;
	}
	layer.fogginess = fogginess;
	layer.windStrip = currentPlace ? 0.0f : windStrip;
	layer.sunDry = currentPlace ? 0.0f : SUN_DRY * sunDay;
	layer.sunLight = currentPlace ? nullptr : lightFarSRV.get();
	layer.weatherFog = weatherFog;
	layer.snowShare = snowShare;
	layer.waterForms = !currentPlace;  // Victor: dungeon water stays fogless until the interior kinds (Q1)
	layer.time = fogTime;
	// How hard it rains, from Wetness Effects (its puddle ripples read the same)
	if (globals::features::wetnessEffects.loaded && !currentPlace) {
		const auto wetness = globals::features::wetnessEffects.GetCommonBufferData();
		layer.rain = std::clamp(wetness.Raining, 0.0f, 1.0f);
		// Rain only where the sky is open: the precipitation occlusion map, as Wetness Effects and Skylighting read it
		auto& occlusion = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
		if (layer.rain > 0.0f && occlusion.depthSRV) {
			layer.occlusion = occlusion.depthSRV;
			std::memcpy(layer.occlusionViewProj, &wetness.OcclusionViewProj, sizeof(layer.occlusionViewProj));
			const auto eye = Util::GetEyePosition();
			layer.eye[0] = eye.x;
			layer.eye[1] = eye.y;
			layer.eye[2] = eye.z;
		}
	}
	return layer;
}

void FluidFieldGroundFog::Prepass()
{
	auto& field = FluidFieldSim::Field::Get();
	// 5c1: the fog's sun shade for the world's pixel shaders, from last frame's cells, only while they are in (5m4: drawn)
	const bool sunShadow = settings.Enabled && !idle && sunShadowGrid && drawASRV;
	ID3D11ShaderResourceView* sunShadowCells = sunShadow ? drawASRV.get() : nullptr;
	ID3D11ShaderResourceView* sunShadowGridSRV = sunShadow ? sunShadowGrid->SRV() : nullptr;
	globals::d3d::context->PSSetShaderResources(104, 1, &sunShadowCells);
	globals::d3d::context->PSSetShaderResources(107, 1, &sunShadowGridSRV);
	if (!settings.Enabled) {
		// Released once, so disabled costs nothing
		if (!released) {
			Release();
			released = true;
		}
		field.ReleaseIfUnused();
		return;
	}
	released = false;
	fogReady = false;

	const FluidFieldSim::Field::PrepassScope scope;
	// Item 9: indoors only in dungeons (GroundFogPlaces.json); no distant fog indoors (the extra landscape draws stop)
	const bool interior = Util::IsInterior();
	currentPlace = interior ? FindPlace() : nullptr;
	if (interior)
		FluidFieldSim::LandscapeDepth::SetEnabled(false);
	if (!scope.IsReady() || (interior && !currentPlace))
		return;

	// Every load leaves the player somewhere new
	if (field.ConsumeLoad(seenLoads)) {
		ground.Clear();
		queuedReset = true;
		snapFogginess = true;
	}

	auto* context = globals::d3d::context;
	const auto playerPos = field.GetPlayerPosition();
	const auto start = std::chrono::steady_clock::now();
	globals::profiler->BeginPass("FluidField::Fog Ground");
	if (queuedDump.exchange(false))
		ground.DumpJobs(playerPos.x, playerPos.y);
	ground.Update(globals::d3d::device, context, field.GetLandscape(), field.GetWater(), playerPos.x, playerPos.y, field.GetDeltaTime());
	FluidFieldSim::LandscapeDepth::SetEnabled(!interior);
	// The distant fog fades in from 60% of the near fog's reach (GroundFogCS DISTANCE_FADE, 5l11): landscape wholly inside that,
	// less a margin, is never read (item 8)
	FluidFieldSim::LandscapeDepth::SetNearSkip(0.6f * (FluidFieldSim::GroundTiles::LAND_REACH + 0.5f) * FluidFieldSim::LandscapeCache::CELL_UNITS - 512.0f);
	globals::profiler->EndPass();
	const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
	groundMs += (ms - groundMs) * 0.05f;

	const float deltaTime = field.GetDeltaTime();
	if (!ground.GetSRV() || !(deltaTime > 0.0f) || !EnsureSolver())
		return;

	// The grid centred on the player, snapped to whole cells; another cell size starts it again
	const float wantedCell = CELL_SIZE;
	if (wantedCell != cellSize || queuedReset.exchange(false)) {
		cellSize = wantedCell;
		solver.Reset();
		snapFogginess = true;
		airSources.Clear();
	}
	const int32_t half = static_cast<int32_t>(GRID_RESOLUTION / 2);
	gridMin[0] = static_cast<int32_t>(std::floor(playerPos.x / cellSize)) - half;
	gridMin[1] = static_cast<int32_t>(std::floor(playerPos.y / cellSize)) - half;
	const float step = std::min(deltaTime, 1.0f / 30.0f);
	fogTime += step;
	UpdateWind(step);
	UpdateFogginess(step);
	// 5m4: under the fogginess where the last fog stops showing, once the field has drained, nothing is drawn
	idleFor = fogginess < IDLE_BELOW ? idleFor + step : 0.0f;
	idle = fogginess <= IDLE_RESUME && (idle || idleFor >= IDLE_AFTER);
	// 5f2: at 57 fps and over, the stir and the flow on alternate frames, each over both frames' time (capped as the step)
	using Part = FluidFieldSim::FogSolver::Part;
	const bool split = settings.SimSplit && step <= 1.0f / 57.0f;
	if (split)
		simParity = !simParity;
	const Part part = !split ? Part::Both : (simParity ? Part::Stir : Part::Flow);
	const FluidFieldSim::StepParams grid{ .gridMin = { gridMin[0], gridMin[1] }, .cellSize = cellSize, .deltaTime = split ? std::min(2.0f * step, 1.0f / 30.0f) : step };

	// Moving actors push the fog; close by, their legs cut it (the contact map round the player)
	globals::profiler->BeginPass("FluidField::Fog Movers");
	const auto moversStart = std::chrono::steady_clock::now();
	// Speeds from the frame's real time: the sim's step is capped, so under 30 fps it is shorter than the frame
	airSources.Update(playerPos, CONTACT_RADIUS * UNITS_PER_METRE, cellSize * static_cast<float>(half), *globals::game::deltaTime, settings.Stir, SHOVE_SPEED * settings.Stir, std::min(settings.Movers, FluidFieldSim::FogSolver::MAX_MOVERS), ground.GetHeat());
	const float moverMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - moversStart).count();
	moversMs += (moverMs - moversMs) * 0.05f;
	// TEMP 5k6: once a second while the fog runs, the main thread's ground and movers cost (mean, most) and what the ground did
	{
		const auto now = std::chrono::steady_clock::now();
		const auto activity = ground.GetActivity();
		second.frames++;
		second.ground += ms;
		second.groundMost = std::max(second.groundMost, ms);
		second.movers += moverMs;
		second.moversMost = std::max(second.moversMost, moverMs);
		if (now - second.start >= std::chrono::seconds(1)) {
			if (second.start != std::chrono::steady_clock::time_point{} && now - second.start < std::chrono::seconds(2))
				logger::info("[Fluid Field] TEMP 5k6 second: {} frames; ground {:.3f} ms mean, {:.3f} most; movers {:.3f} mean, {:.3f} most; {} scans, {:.2f} ms; {} uploads; builds {} started, {} finished; {} queued",
					second.frames, second.ground / second.frames, second.groundMost, second.movers / second.frames, second.moversMost, activity.scans >= second.from.scans ? activity.scans - second.from.scans : activity.scans, activity.scanMs - second.from.scanMs,
					activity.uploads - second.from.uploads, activity.started - second.from.started, activity.finished >= second.from.finished ? activity.finished - second.from.finished : activity.finished, activity.queued);
			// TEMP 5l8: the wind and the fogginess at the player, for the next test (wind upslope, downhill)
			if (const auto* sky = RE::Sky::GetSingleton()) {
				const auto layer = MakeLayer();
				logger::info("[Fluid Field] TEMP 5l8 wind: {:.3f} (drift {:.0f} u/s, toward {:.0f} deg from north), storminess {:.2f}; fogginess {:.2f} (hour {:.2f}, weather {:.2f}, season {:.2f}, wind thins {:.2f}), wind strip {:.2f}, time rate {:.1f}, at ({:.0f}, {:.0f})",
					sky->windSpeed, std::hypot(layer.wind[0], layer.wind[1]), std::fmod(810.0f - std::fmod(sky->windAngle * 180.0f / std::numbers::pi_v<float>, 360.0f), 360.0f), storminess, fogginess, fogTerms[0], fogTerms[1], fogTerms[3], fogTerms[4], windStrip, timeRate, playerPos.x, playerPos.y);
			}
			second = { .start = now, .from = activity };
		}
	}
	globals::profiler->EndPass();
	const int32_t contactHalf = static_cast<int32_t>(FluidFieldSim::FogSolver::CONTACT_RESOLUTION / 2);
	contactMin[0] = static_cast<int32_t>(std::floor(playerPos.x / FluidFieldSim::FogSolver::CONTACT_CELL)) - contactHalf;
	contactMin[1] = static_cast<int32_t>(std::floor(playerPos.y / FluidFieldSim::FogSolver::CONTACT_CELL)) - contactHalf;
	const FluidFieldSim::FogMovers movers{ .pushers = airSources.GetPushers(), .contacts = airSources.GetContacts(), .contactMin = { contactMin[0], contactMin[1] } };
	const auto profiled = [&](const char* a_pass, auto&& a_run) {
		globals::profiler->BeginPass(std::format("FluidField::{}", a_pass));
		a_run();
		globals::profiler->EndPass();
	};
	solver.Step(context, grid, MakeLayer(), MakeGround(), movers, profiled, part);
	fogReady = true;
}

void FluidFieldGroundFog::DrawAfterWorld(bool a_afterHaze)
{
	// 4z3: drawn after the haze composite this frame, so not again after the world
	if (!IsActive() || (!a_afterHaze && hazeFrame == globals::state->frameCount))
		return;
	// Why nothing was drawn, for the settings UI
	const auto skip = [&](const char* a_why) { drawSkipped = a_why; };
	if (!fogReady || (Util::IsInterior() && !InDungeon()))
		return skip(!fogReady ? "the fog did not step this frame" : "no fog in this interior");
	if (idle && !showGround) {
		historyValid = false;  // stale by the time the fog comes back
		return skip("no fog: the fogginess is under 3%");
	}
	auto* renderer = globals::game::renderer;
	// The targets the world was just rendered into; not always kMAIN, so the fog follows whatever is bound
	const auto& shadow = globals::game::shadowState->GetRuntimeData();
	const auto colorIndex = static_cast<uint32_t>(shadow.renderTargets[0]);
	const auto depthIndex = shadow.depthStencil;
	drawTarget = colorIndex;
	if (colorIndex >= RE::RENDER_TARGET::kTOTAL || depthIndex >= RE::RENDER_TARGET_DEPTHSTENCIL::kTOTAL)
		return skip("no render target or depth is bound after the world");
	auto& main = renderer->GetRuntimeData().renderTargets[colorIndex];
	auto& depth = renderer->GetDepthStencilData().depthStencils[depthIndex];
	if (!main.UAV || !depth.depthSRV)
		return skip(!main.UAV ? "the bound render target cannot be written by a compute pass" : "the bound depth cannot be read");

	// The live depth holds the water surfaces; it can only be read once it is no longer bound
	globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);
	if (!linearSampler) {
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(globals::d3d::device->CreateSamplerState(&samplerDesc, linearSampler.put())))
			return skip("a sampler could not be created");
	}
	if (drawFrame != globals::state->frameCount) {
		drawFrame = globals::state->frameCount;
		drawsAFrame = drawCount;
		drawCount = 0;
	}
	drawCount++;
	skip(nullptr);
	if (a_afterHaze)
		hazeFrame = globals::state->frameCount;
	if (showGround)
		DrawDebug(main.UAV, depth.depthSRV, false);
	else {
		DrawFog(main.texture, main.UAV, depth.depthSRV, a_afterHaze);
		if (showDrawnCells)
			DrawDebug(main.UAV, depth.depthSRV, true);
	}
	globals::game::shadowState->GetRuntimeData().stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
}

ID3D11ShaderResourceView* FluidFieldGroundFog::GetRaysFog() const
{
	return IsActive() && globals::state->frameCount - fogDrawFrame <= 1 && fogHistory[historyIndex] ? fogHistory[historyIndex]->srv.get() : nullptr;
}

namespace
{
	/** @brief Binds the camera (b12) and shared data (b5, b6): earlier passes unbind or replace them. */
	void BindFrameBuffers(ID3D11DeviceContext* a_context)
	{
		auto* cameraSnapshot = FluidFieldSim::Field::Get().GetCameraSnapshot();
		ID3D11Buffer* perFrame = cameraSnapshot ? cameraSnapshot : *globals::game::perFrame;
		a_context->CSSetConstantBuffers(12, 1, &perFrame);
		ID3D11Buffer* sharedBuffers[2]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		a_context->CSSetConstantBuffers(5, 2, sharedBuffers);
	}

	void UnbindAll(ID3D11DeviceContext* a_context)
	{
		ID3D11ShaderResourceView* nullSRVs[16]{};
		ID3D11UnorderedAccessView* nullUAVs[3]{};
		ID3D11SamplerState* nullSamplers[3]{};
		ID3D11Buffer* nullCB = nullptr;
		a_context->CSSetShaderResources(0, 14, nullSRVs);
		a_context->CSSetShaderResources(14, 16, nullSRVs);
		a_context->CSSetShaderResources(30, 1, nullSRVs);
		a_context->CSSetShaderResources(18, 1, nullSRVs);
		a_context->CSSetShaderResources(35, 3, nullSRVs);
		a_context->CSSetShaderResources(98, 1, nullSRVs);
		a_context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
		a_context->CSSetSamplers(0, 3, nullSamplers);
		a_context->CSSetConstantBuffers(0, 1, &nullCB);
		a_context->CSSetConstantBuffers(12, 1, &nullCB);
		a_context->CSSetShader(nullptr, nullptr, 0);
	}

	template <class T>
	bool Upload(ID3D11DeviceContext* a_context, winrt::com_ptr<ID3D11Buffer>& a_buffer, const T& a_data)
	{
		if (!a_buffer) {
			const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(T), .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, .MiscFlags = 0, .StructureByteStride = 0 };
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, a_buffer.put())))
				return false;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context->Map(a_buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
			return false;
		std::memcpy(mapped.pData, &a_data, sizeof(T));
		a_context->Unmap(a_buffer.get(), 0);
		return true;
	}
}

bool FluidFieldGroundFog::EnsureNoise()
{
	if (noiseSRVs[0] && noiseSRVs[1] && noiseSRVs[2] && noiseSRVs[3] && wrapSampler)
		return true;
	// Tiling value noise: a lattice of a_cells a side that wraps, eased between lattice points, a seed apiece
	const auto hash = [](uint32_t a_x, uint32_t a_y, uint32_t a_z, uint32_t a_cells, uint32_t a_seed) {
		uint32_t h = (a_x % a_cells) * 374761393u + (a_y % a_cells) * 668265263u + (a_z % a_cells) * 2147483647u + a_seed * 2246822519u;
		h = (h ^ (h >> 13)) * 1274126177u;
		return static_cast<float>((h ^ (h >> 16)) & 0xFFFF) / 65535.0f;
	};
	const auto ease = [](float t) { return t * t * (3.0f - 2.0f * t); };
	const auto value = [&](uint32_t a_size, uint32_t a_cells, uint32_t a_seed, uint32_t x, uint32_t y, uint32_t z) {
		const uint32_t perCell = a_size / a_cells;
		const uint32_t cx = x / perCell, cy = y / perCell, cz = z / perCell;
		const float fx = ease((x % perCell + 0.5f) / perCell), fy = ease((y % perCell + 0.5f) / perCell), fz = ease((z % perCell + 0.5f) / perCell);
		const auto plane = [&](uint32_t a_z) {
			const float south = std::lerp(hash(cx, cy, a_z, a_cells, a_seed), hash(cx + 1, cy, a_z, a_cells, a_seed), fx);
			const float north = std::lerp(hash(cx, cy + 1, a_z, a_cells, a_seed), hash(cx + 1, cy + 1, a_z, a_cells, a_seed), fx);
			return std::lerp(south, north, fy);
		};
		return std::lerp(plane(cz), plane(cz + 1), fz);
	};
	// Tiling gradient (Perlin) noise and inverted Worley (1 at a cell's feature point, 0 a cell away), in lattice units
	const auto gradient = [&](uint32_t a_cells, uint32_t a_seed, float x, float y, float z) {
		static constexpr float GRADIENTS[12][3] = { { 1, 1, 0 }, { -1, 1, 0 }, { 1, -1, 0 }, { -1, -1, 0 }, { 1, 0, 1 }, { -1, 0, 1 }, { 1, 0, -1 }, { -1, 0, -1 }, { 0, 1, 1 }, { 0, -1, 1 }, { 0, 1, -1 }, { 0, -1, -1 } };
		const auto ix = static_cast<uint32_t>(x), iy = static_cast<uint32_t>(y), iz = static_cast<uint32_t>(z);
		const float fx = x - static_cast<float>(ix), fy = y - static_cast<float>(iy), fz = z - static_cast<float>(iz);
		const auto corner = [&](uint32_t a, uint32_t b, uint32_t c) {
			const auto& g = GRADIENTS[static_cast<uint32_t>(hash(ix + a, iy + b, iz + c, a_cells, a_seed) * 65535.0f) % 12];
			return g[0] * (fx - static_cast<float>(a)) + g[1] * (fy - static_cast<float>(b)) + g[2] * (fz - static_cast<float>(c));
		};
		const auto fade = [](float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); };
		const float ux = fade(fx), uy = fade(fy), uz = fade(fz);
		const auto plane = [&](uint32_t c) { return std::lerp(std::lerp(corner(0, 0, c), corner(1, 0, c), ux), std::lerp(corner(0, 1, c), corner(1, 1, c), ux), uy); };
		return std::lerp(plane(0), plane(1), uz);
	};
	const auto worley = [&](uint32_t a_cells, uint32_t a_seed, float x, float y, float z) {
		float nearest = 1.0f;
		for (uint32_t c = 0; c < 3; c++)
			for (uint32_t b = 0; b < 3; b++)
				for (uint32_t a = 0; a < 3; a++) {
					// Offset by a whole period, so the neighbour a cell back wraps without going negative
					const uint32_t cx = static_cast<uint32_t>(x) + a + a_cells - 1, cy = static_cast<uint32_t>(y) + b + a_cells - 1, cz = static_cast<uint32_t>(z) + c + a_cells - 1;
					const float px = static_cast<float>(cx) - static_cast<float>(a_cells) + hash(cx, cy, cz, a_cells, a_seed) - x;
					const float py = static_cast<float>(cy) - static_cast<float>(a_cells) + hash(cx, cy, cz, a_cells, a_seed + 101) - y;
					const float pz = static_cast<float>(cz) - static_cast<float>(a_cells) + hash(cx, cy, cz, a_cells, a_seed + 202) - z;
					nearest = std::min(nearest, std::sqrt(px * px + py * py + pz * pz));
				}
		return 1.0f - nearest;
	};
	auto* device = globals::d3d::device;
	// Detail and clumps: 3D, 64³, tiling. Clumps: Perlin-Worley (Schneider 2015), gradient fbm from 4 cells a side
	// remapped by inverted Worley fbm, so they bunch into rounded puffs; detail: Worley fbm from 8 cells, the erosion
	// octave that frays their edges. Each is remapped to the mean and spread of the value noise it replaced (8 and 4
	// cells), so the draw's thresholds keep their meaning
	constexpr uint32_t SIZE_3D = 64, COUNT_3D = SIZE_3D * SIZE_3D * SIZE_3D;
	std::array<std::vector<uint8_t>, 2> baked;
	for (uint32_t k = 0; k < 2; k++) {
		std::vector<float> noise(COUNT_3D), old(COUNT_3D);
		for (uint32_t z = 0; z < SIZE_3D; z++)
			for (uint32_t y = 0; y < SIZE_3D; y++)
				for (uint32_t x = 0; x < SIZE_3D; x++) {
					const uint32_t i = (z * SIZE_3D + y) * SIZE_3D + x;
					old[i] = value(SIZE_3D, k == 0 ? 8 : 4, k + 1, x, y, z);
					// Lattice units at the base octave (4 cells across the texture)
					const float px = (x + 0.5f) / SIZE_3D * 4.0f, py = (y + 0.5f) / SIZE_3D * 4.0f, pz = (z + 0.5f) / SIZE_3D * 4.0f;
					const auto fbm = [&](auto&& a_noise, uint32_t a_octave0, uint32_t a_seed, const std::array<float, 3>& a_weights) {
						float sum = 0.0f;
						for (uint32_t o = 0; o < 3; o++) {
							const float scale = static_cast<float>((a_octave0 << o) / 4);
							sum += a_noise(a_octave0 << o, a_seed + o, px * scale, py * scale, pz * scale) * a_weights[o];
						}
						return sum;
					};
					const float cells = fbm(worley, k == 0 ? 8u : 4u, k == 0 ? 20u : 10u, { 0.625f, 0.25f, 0.125f });
					if (k == 0) {
						noise[i] = cells;
						continue;
					}
					const float perlin = fbm(gradient, 4u, 5u, { 1.0f / 1.75f, 0.5f / 1.75f, 0.25f / 1.75f }) * 0.5f + 0.5f;
					// remap(perlin, cells - 1, 1, 0, 1)
					noise[i] = (perlin - (cells - 1.0f)) / std::max(2.0f - cells, 1e-3f);
				}
		const auto stats = [](const std::vector<float>& a_values) {
			double sum = 0.0, squares = 0.0;
			for (const float v : a_values) {
				sum += v;
				squares += static_cast<double>(v) * v;
			}
			const double mean = sum / a_values.size();
			return std::pair{ static_cast<float>(mean), static_cast<float>(std::sqrt(std::max(squares / a_values.size() - mean * mean, 1e-12))) };
		};
		const auto [mean, spread] = stats(noise);
		const auto [oldMean, oldSpread] = stats(old);
		std::vector<uint8_t> texels(COUNT_3D);
		for (uint32_t i = 0; i < COUNT_3D; i++)
			texels[i] = static_cast<uint8_t>(std::clamp((noise[i] - mean) / spread * oldSpread + oldMean, 0.0f, 1.0f) * 255.0f + 0.5f);
		const D3D11_TEXTURE3D_DESC desc{ .Width = SIZE_3D, .Height = SIZE_3D, .Depth = SIZE_3D, .MipLevels = 1, .Format = DXGI_FORMAT_R8_UNORM, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = texels.data(), .SysMemPitch = SIZE_3D, .SysMemSlicePitch = SIZE_3D * SIZE_3D };
		winrt::com_ptr<ID3D11Texture3D> texture;
		if (FAILED(device->CreateTexture3D(&desc, &data, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, noiseSRVs[k].put())))
			return false;
		Util::SetResourceName(texture.get(), k == 0 ? "FluidField::GroundFogNoise Detail" : "FluidField::GroundFogNoise Clumps");
		baked[k] = std::move(texels);
	}
	// 5f4: both in one, 128³, as the march mixes them (0.6 clumps, 0.4 detail at twice their scale, no offset): the detail's
	// texels fall on this one's, the clumps trilinear between theirs
	{
		constexpr uint32_t SIZE_BOTH = 2 * SIZE_3D;
		const auto clumps = [&](uint32_t a_x, uint32_t a_y, uint32_t a_z) { return baked[1][((a_z % SIZE_3D) * SIZE_3D + a_y % SIZE_3D) * SIZE_3D + a_x % SIZE_3D] / 255.0f; };
		std::vector<uint8_t> both(SIZE_BOTH * SIZE_BOTH * SIZE_BOTH);
		for (uint32_t z = 0; z < SIZE_BOTH; z++)
			for (uint32_t y = 0; y < SIZE_BOTH; y++)
				for (uint32_t x = 0; x < SIZE_BOTH; x++) {
					// A clump texel's coordinate at this one's centre: i / 2 - 0.25, a whole period on so it never goes negative
					const auto corner = [](uint32_t i) { return (i + 2 * SIZE_3D - 1) / 2; };
					const auto weight = [](uint32_t i) { return i & 1 ? 0.25f : 0.75f; };
					const uint32_t cx = corner(x), cy = corner(y), cz = corner(z);
					const float fx = weight(x), fy = weight(y), fz = weight(z);
					const auto plane = [&](uint32_t a_z) { return std::lerp(std::lerp(clumps(cx, cy, a_z), clumps(cx + 1, cy, a_z), fx), std::lerp(clumps(cx, cy + 1, a_z), clumps(cx + 1, cy + 1, a_z), fx), fy); };
					const float detail = baked[0][((z % SIZE_3D) * SIZE_3D + y % SIZE_3D) * SIZE_3D + x % SIZE_3D] / 255.0f;
					both[(z * SIZE_BOTH + y) * SIZE_BOTH + x] = static_cast<uint8_t>(std::clamp(std::lerp(plane(cz), plane(cz + 1), fz) * 0.6f + detail * 0.4f, 0.0f, 1.0f) * 255.0f + 0.5f);
				}
		const D3D11_TEXTURE3D_DESC desc{ .Width = SIZE_BOTH, .Height = SIZE_BOTH, .Depth = SIZE_BOTH, .MipLevels = 1, .Format = DXGI_FORMAT_R8_UNORM, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = both.data(), .SysMemPitch = SIZE_BOTH, .SysMemSlicePitch = SIZE_BOTH * SIZE_BOTH };
		winrt::com_ptr<ID3D11Texture3D> texture;
		if (FAILED(device->CreateTexture3D(&desc, &data, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), nullptr, noiseSRVs[3].put())))
			return false;
		Util::SetResourceName(texture.get(), "FluidField::GroundFogNoise Both");
	}
	// Banks: 2D, 256², 8 lattice cells and an octave of 32
	constexpr uint32_t SIZE_2D = 256;
	std::vector<uint8_t> banks(SIZE_2D * SIZE_2D);
	for (uint32_t y = 0; y < SIZE_2D; y++)
		for (uint32_t x = 0; x < SIZE_2D; x++)
			banks[y * SIZE_2D + x] = static_cast<uint8_t>(std::clamp(value(SIZE_2D, 8, 3, x, y, 0) * 0.7f + value(SIZE_2D, 32, 4, x, y, 0) * 0.3f, 0.0f, 1.0f) * 255.0f + 0.5f);
	const D3D11_TEXTURE2D_DESC desc{ .Width = SIZE_2D, .Height = SIZE_2D, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
	const D3D11_SUBRESOURCE_DATA data{ .pSysMem = banks.data(), .SysMemPitch = SIZE_2D, .SysMemSlicePitch = 0 };
	winrt::com_ptr<ID3D11Texture2D> bankTexture;
	if (FAILED(device->CreateTexture2D(&desc, &data, bankTexture.put())) || FAILED(device->CreateShaderResourceView(bankTexture.get(), nullptr, noiseSRVs[2].put())))
		return false;
	Util::SetResourceName(bankTexture.get(), "FluidField::GroundFogNoise Banks");
	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(device->CreateSamplerState(&samplerDesc, wrapSampler.put())))
		return false;
	samplerDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	return SUCCEEDED(device->CreateSamplerState(&samplerDesc, shadowSampler.put()));
}

void FluidFieldGroundFog::DrawFog(ID3D11Texture2D* a_mainTexture, ID3D11UnorderedAccessView* a_main, ID3D11ShaderResourceView* a_depth, bool a_afterHaze)
{
	const auto active = ActiveSettings();
	if (drawFailed || active.FogDensity <= 0.0f || !EnsureNoise()) {
		drawSkipped = drawFailed ? "its shaders failed to compile" : active.FogDensity <= 0.0f ? "Density is 0" :
		                                                                                         "its noise textures could not be made";
		return;
	}
	auto* context = globals::d3d::context;
	// 4z4: with the haze's defines, as Atmosphere and Fog compiles its composite (ViewAtmosphere::CompositeEnabled)
	const auto compositeDefines = [] {
		std::vector<std::pair<const char*, const char*>> defines{ { "COMPOSITE", "" } };
		if (globals::features::physicalSky.loaded)
			defines.emplace_back("PHYSICAL_SKY", "");
		if (globals::features::exponentialHeightFog.loaded)
			defines.emplace_back("EXP_HEIGHT_FOG", "");
		if (globals::features::ibl.loaded)
			defines.emplace_back("IBL", "");
		if (globals::features::dynamicCubemaps.loaded)
			defines.emplace_back("DYNAMIC_CUBEMAPS", "");
		return defines;
	};
	if (!groundFogCS) {
		groundFogCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", {}, "cs_5_0")));
		groundFogCompositeCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", compositeDefines(), "cs_5_0")));
		groundFogTemporalCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", { { "TEMPORAL", "" } }, "cs_5_0")));
		constexpr const char* TOP_PASSES[] = { "0", "1", "2", "3", "4" };
		for (int i = 0; i < 5; i++) {
			std::vector<std::pair<const char*, const char*>> defines{ { "TOP", TOP_PASSES[i] } };
			// 4i: the per-cell light takes the terrain's and the clouds' shadows, as Exponential Height Fog's volumetric fog does
			if (i == 3 && globals::features::terrainShadows.loaded)
				defines.emplace_back("TERRAIN_SHADOWS", "");
			if (i == 3 && globals::features::cloudShadows.loaded)
				defines.emplace_back("CLOUD_SHADOWS", "");
			// 4l: Light Limit Fix's lights per cell
			if (i == 3 && globals::features::lightLimitFix.loaded)
				defines.emplace_back("LIGHT_LIMIT_FIX", "");
			// 4s: Screen Space GI's bounce per cell
			if (i == 3 && globals::features::screenSpaceGI.loaded)
				defines.emplace_back("SCREEN_SPACE_GI", "");
			fogTopCS[i].attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", defines, "cs_5_0")));
			if (i == 3) {
				defines.emplace_back("HALF_ROWS", "");
				fogTop3HalfCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", defines, "cs_5_0")));
			}
		}
		if (!groundFogCS || !groundFogCompositeCS || !groundFogTemporalCS || !fogTopCS[0] || !fogTopCS[1] || !fogTopCS[2] || !fogTopCS[3] || !fogTopCS[4] || !EnsureFogTop()) {
			logger::error("[Fluid Field] Ground fog shader failed to compile; the ground fog stays off");
			groundFogCS = nullptr;
			groundFogCompositeCS = nullptr;
			drawFailed = true;
			return;
		}
	}

	// 5f4, 5f5: the march for the noise and resolution set, and the temporal pass that rebuilds a reduced one, compiled when
	// first asked for; 5h: Native's march, temporal pass and composite at full resolution
	const uint32_t resolution = std::min(settings.MarchResolution, 3u);
	const bool split = resolution == 1 || resolution == 2;
	const uint32_t variant = resolution * 2 + (settings.NoiseOneFetch ? 1 : 0);
	if (variant != 0 && !marchCS[variant]) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (split)
			defines.emplace_back("MARCH_SPLIT", resolution == 1 ? "2" : "4");
		if (resolution == 3)
			defines.emplace_back("MARCH_NATIVE", "");
		if (settings.NoiseOneFetch)
			defines.emplace_back("NOISE_ONE_FETCH", "");
		marchCS[variant].attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", defines, "cs_5_0")));
	}
	if (resolution != 0 && !temporalSplitCS[resolution - 1])
		temporalSplitCS[resolution - 1].attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", { { "TEMPORAL", "" }, split ? std::pair<const char*, const char*>{ "MARCH_SPLIT", resolution == 1 ? "2" : "4" } : std::pair<const char*, const char*>{ "MARCH_NATIVE", "" } }, "cs_5_0")));
	if (resolution == 3 && !groundFogCompositeNativeCS) {
		auto defines = compositeDefines();
		defines.emplace_back("MARCH_NATIVE", "");
		groundFogCompositeNativeCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundFogCS.hlsl", defines, "cs_5_0")));
	}
	ID3D11ComputeShader* const marchShader = variant != 0 ? marchCS[variant].get() : groundFogCS.get();
	ID3D11ComputeShader* const temporalShader = resolution != 0 ? temporalSplitCS[resolution - 1].get() : groundFogTemporalCS.get();
	ID3D11ComputeShader* const compositeShader = resolution == 3 ? groundFogCompositeNativeCS.get() : groundFogCompositeCS.get();
	if (!marchShader || !temporalShader || !compositeShader) {
		logger::error("[Fluid Field] Ground fog march variant failed to compile; the ground fog stays off");
		drawFailed = true;
		return;
	}

	// The lighting CS already has, where those features are in (Volumetric Shadows, Skylighting)
	auto& volumetricShadows = globals::features::volumetricShadows;
	auto& skylighting = globals::features::skylighting;
	ID3D11ShaderResourceView* sunShadowSRV = volumetricShadows.loaded ? volumetricShadows.shadowCopySRV : nullptr;
	ID3D11ShaderResourceView* directionalShadowSRV = globals::deferred && globals::deferred->directionalShadowLights ? globals::deferred->directionalShadowLights->srv.get() : nullptr;
	// 4d: the game's sun shadow cascades (actors in them), as Skylighting captures them for its probes
	ID3D11ShaderResourceView* sceneShadowSRV = skylighting.loaded ? skylighting.shadowCascadeSRV : nullptr;
	ID3D11ShaderResourceView* skySRV = skylighting.loaded && skylighting.texProbeArray ? skylighting.texProbeArray->srv.get() : nullptr;
	// 4l: the local lights are Light Limit Fix's, per cell, shadowed (its local shadow cache, the engine's local shadow
	// maps, as Exponential Height Fog binds them); without LLF, none
	auto& lightLimitFix = globals::features::lightLimitFix;
	const bool cellLit = lightLimitFix.loaded && lightLimitFix.lights;
	const auto [engineShadowMaps, engineShadowCB] = globals::features::viewAtmosphere.PrepareLocalShadows(cellLit);
	const bool shadowCache = cellLit && lightLimitFix.IsLocalShadowCacheActive() && lightLimitFix.localShadowBuffer && lightLimitFix.localShadowCache;
	const uint32_t lightCount = cellLit ? PickCellLights(engineShadowMaps != nullptr, shadowCache) : 0u;
	// 4s: the bounce from Screen Space GI's buffers, this frame's (its deferred pass ran before the world's end) only while
	// they hold its GI as the settings say, and only for the main view (they are its camera's and target's)
	auto& ssgi = globals::features::screenSpaceGI;
	const auto ssgiOutput = ssgi.GetOutputTextures();
	ID3D11ShaderResourceView* const ilY = std::get<1>(ssgiOutput);
	ID3D11ShaderResourceView* const ilCoCg = std::get<2>(ssgiOutput);
	ID3D11ShaderResourceView* masksSRV = globals::game::renderer->GetRuntimeData().renderTargets[MASKS].SRV;
	const bool bounce = ssgi.loaded && ssgi.settings.Enabled && ssgi.settings.EnableGI && ssgi.settings.GIStrength > 0.0f && ssgi.ShadersOK() && !ssgi.recompileFlag && ilY && ilCoCg && ssgi.texRadiance && ssgi.texWorkingDepth && masksSRV && globals::deferred && drawTarget == static_cast<uint32_t>(globals::deferred->forwardRenderTargets[0]);
	// 4x6: the march's jitter; SSGI loads it whether or not it is enabled
	ID3D11ShaderResourceView* blueNoiseSRV = ssgi.texNoise ? ssgi.texNoise->srv.get() : nullptr;
	// The march reads CellLight only where this frame wrote it (GroundFogCS ReadsCellLight)
	const bool perLight = cellLit && lightCount > 0;
	const bool perCell = perLight || bounce;
	float2 giFrame{};
	if (bounce) {
		giFrame = Util::ConvertToDynamic(float2{ static_cast<float>(ssgi.texRadiance->desc.Width), static_cast<float>(ssgi.texRadiance->desc.Height) });
		giFrame = { std::floor(giFrame.x), std::floor(giFrame.y) };
	}

	// 4e: with Volumetric Lighting on, the fog's sun takes its colour, phase and strength (the weather's, as SkySync reads them)
	static const auto* volumetricLighting = reinterpret_cast<const RE::BSVolumetricLightingRenderData*>(REL::RelocationID(527719, 414629).address() - offsetof(RE::BSVolumetricLightingRenderData, color));
	const bool vlOn = globals::features::volumetricLighting.loaded && globals::game::bEnableVolumetricLighting && *globals::game::bEnableVolumetricLighting;
	// 9h: indoors the sun lights and shadows the fog only through Interior Sun (its cells render the sun's cascades)
	const bool sunHere = !currentPlace || globals::features::interiorSun.IsActiveInteriorSun();

	// Last frame's fog is no use after a cut (a load, a teleport, a big jump)
	{
		const auto eye = Util::GetEyePosition();
		const float dx = eye.x - lastEye[0], dy = eye.y - lastEye[1], dz = eye.z - lastEye[2];
		if (dx * dx + dy * dy + dz * dz > 500.0f * 500.0f)
			historyValid = false;
		lastEye[0] = eye.x;
		lastEye[1] = eye.y;
		lastEye[2] = eye.z;
	}

	const std::array<float, 3> tint = currentPlace ? currentPlace->tint : std::array<float, 3>{ 1.0f, 1.0f, 1.0f };
	GroundFogConstants constants{
		.gridMin = { gridMin[0], gridMin[1] },
		.resolution = GRID_RESOLUTION,
		.cellSize = cellSize,
		.density = active.FogDensity * (currentPlace ? currentPlace->density : std::lerp(LEAST_DENSITY, 1.0f, fogginess)),
		.stepCount = settings.Samples,
		// To the loaded landscape's edge: settled fog past the simulated grid, fading out where Exponential Height Fog takes over
		.maxDistance = (FluidFieldSim::GroundTiles::LAND_REACH + 0.5f) * FluidFieldSim::LandscapeCache::CELL_UNITS,
		.maxDepth = std::max(active.PoolDepth, active.GroundThickness),
		.albedo = { 0.1375f * tint[0], 0.1375f * tint[1], 0.1375f * tint[2] },  // Grey at the old luma (4w4: its blue tinted lit fog)
		.farDepth = active.GroundThickness * (currentPlace ? currentPlace->amount : 1.0f),
		.slotTiles = {},
		.tileMin = { ground.GetTileMin()[0], ground.GetTileMin()[1] },
		.landCell = { ground.GetLandCell()[0], ground.GetLandCell()[1] },
		.vlMix = vlOn ? volumetricLighting->customColor.contribution : 0.0f,
		.contactCell = FluidFieldSim::FogSolver::CONTACT_CELL,
		.contactMin = { contactMin[0], contactMin[1] },
		.contactResolution = FluidFieldSim::FogSolver::CONTACT_RESOLUTION,
		.farDistance = FluidFieldSim::LandscapeDepth::GetSRV() ? std::max(DistantDistance(), 12000.0f) : FAR_DISTANCE,
		.vlPhase = { vlOn ? volumetricLighting->phaseFunction.scattering : 0.0f, vlOn ? volumetricLighting->phaseFunction.contribution : 0.0f },
		.hasLod = FluidFieldSim::LandscapeDepth::GetSRV() ? 1u : 0u,
		.vlIntensity = vlOn ? volumetricLighting->intensity : 0.0f,
		.hasSunShadow = sunShadowSRV && directionalShadowSRV && sunHere ? 1u : 0u,
		.hasSky = skySRV && !currentPlace ? 1u : 0u,
		.localLights = perCell ? 1u : 0u,
		.hasSceneShadow = sceneShadowSRV && directionalShadowSRV && sunHere ? 1u : 0u,
		.hasVL = vlOn && !currentPlace ? 1u : 0u,
		.hasHistory = historyValid ? 1u : 0u,
		.vlColour = { volumetricLighting->color.red, volumetricLighting->color.green, volumetricLighting->color.blue },
		.lightCount = lightCount,
		.noiseFlow = noiseFlow,
		.noiseContrast = noiseContrast,
		.bounce = bounce ? 1u : 0u,
		.giStrength = bounce ? ssgi.settings.GIStrength : 0.0f,
		.giFrame = { giFrame.x, giFrame.y },
		.giResMip = bounce ? static_cast<uint32_t>(std::clamp(ssgi.settings.ResolutionMode, 0, 2)) : 0u,
		.hasBlueNoise = blueNoiseSRV ? 1u : 0u
	};
	std::memcpy(constants.slotTiles, ground.GetSlots().data(), sizeof(constants.slotTiles));
	std::ranges::copy(ground.GetSlotYouth(), constants.slotYouth);
	std::ranges::copy(ground.GetLandYouth(), constants.landYouth);
	constants.anyYoung = ground.AnyYoung() ? 1u : 0u;
	constants.fogginess = fogginess;
	constants.weatherFog = weatherFog;
	constants.snowShare = snowShare;
	if (!Upload(context, groundFogCB, constants))
		return;

	// Marched at half resolution (the nearest of each four pixels' surfaces), composited at full
	D3D11_TEXTURE2D_DESC mainDesc{};
	a_mainTexture->GetDesc(&mainDesc);
	const uint32_t scale = resolution == 3 ? 1 : 2;
	const uint32_t halfWidth = (mainDesc.Width + scale - 1) / scale, halfHeight = (mainDesc.Height + scale - 1) / scale;
	if (!fogHalf || fogHalf->desc.Width != halfWidth || fogHalf->desc.Height != halfHeight || (split && !fogHalfRebuilt)) {
		const auto create = [&](DXGI_FORMAT a_format, const char* a_name) {
			D3D11_TEXTURE2D_DESC desc{ .Width = halfWidth, .Height = halfHeight, .MipLevels = 1, .ArraySize = 1, .Format = a_format, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
			auto texture = std::make_unique<Texture2D>(desc, a_name);
			texture->CreateSRV({ .Format = a_format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
			texture->CreateUAV({ .Format = a_format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
			return texture;
		};
		fogHalf = create(DXGI_FORMAT_R16G16B16A16_FLOAT, "FluidField::GroundFogHalf");
		// 4p: the surface's distance and the fog's own. Not half floats: the distant fog's reach can pass their 65504
		fogHalfDistance = create(DXGI_FORMAT_R32G32_FLOAT, "FluidField::GroundFogHalfDistance");
		for (auto& history : fogHistory)
			history = create(DXGI_FORMAT_R16G16B16A16_FLOAT, "FluidField::GroundFogHistory");
		for (auto& history : fogHistoryDistance)
			history = create(DXGI_FORMAT_R32_FLOAT, "FluidField::GroundFogHistoryDistance");
		if (split)
			fogHalfRebuilt = create(DXGI_FORMAT_R32G32_FLOAT, "FluidField::GroundFogHalfRebuiltDistance");
		historyValid = false;
		constants.hasHistory = 0;
		if (!Upload(context, groundFogCB, constants))
			return;
	}

	ID3D11Buffer* cb = groundFogCB.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	BindFrameBuffers(context);
	ID3D11ShaderResourceView* srvs[] = { a_depth, ground.GetSRV(), solver.GetColumnSRV(), ground.GetMaxSRV(), solver.GetBedSRV(), solver.GetContactLowSRV(), solver.GetContactHighSRV(), noiseSRVs[0].get(), nullptr, nullptr, (settings.NoiseOneFetch ? noiseSRVs[3] : noiseSRVs[1]).get(), noiseSRVs[2].get(), ground.GetLandSRV(), FluidFieldSim::LandscapeDepth::GetSRV() };
	context->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
	ID3D11SamplerState* samplers[] = { linearSampler.get(), wrapSampler.get(), shadowSampler.get() };
	context->CSSetSamplers(0, 3, samplers);
	context->CSSetShaderResources(23, 1, &sceneShadowSRV);
	context->CSSetShaderResources(14, 1, &skySRV);
	context->CSSetShaderResources(18, 1, &sunShadowSRV);
	context->CSSetShaderResources(98, 1, &directionalShadowSRV);
	globals::profiler->BeginPass("FluidField::Fog Cells");
	ID3D11ShaderResourceView* drawFloorSRV = solver.GetDrawFloorSRV();
	context->CSSetShaderResources(22, 1, &drawFloorSRV);
	// 4i: at their own slots; t60 is left bound as Terrain Shadows binds it, t25 is the temporal pass's next
	auto& terrainShadows = globals::features::terrainShadows;
	auto& cloudShadows = globals::features::cloudShadows;
	if (ID3D11ShaderResourceView* terrainSRV = terrainShadows.loaded && terrainShadows.texShadowHeight ? terrainShadows.texShadowHeight->srv.get() : nullptr)
		context->CSSetShaderResources(60, 1, &terrainSRV);
	ID3D11ShaderResourceView* cloudSRV = cloudShadows.loaded && cloudShadows.texCubemapCloudOccCopy ? cloudShadows.texCubemapCloudOccCopy->srv.get() : nullptr;
	context->CSSetShaderResources(25, 1, &cloudSRV);
	ID3D11Buffer* engineShadowBuffer = engineShadowCB;
	if (perLight) {
		// 4l: t27 the engine's local shadow maps, t29 the cell lights; t102, t103 LLF's local shadow cache; b1 the engine's shadows
		ID3D11ShaderResourceView* lightSRVs[] = { engineShadowMaps, nullptr, cellLights->SRV() };
		context->CSSetShaderResources(27, 3, lightSRVs);
		ID3D11ShaderResourceView* cacheSRVs[] = { shadowCache ? lightLimitFix.localShadowBuffer->srv.get() : nullptr, shadowCache ? lightLimitFix.localShadowCache->srv.get() : nullptr };
		context->CSSetShaderResources(102, 2, cacheSRVs);
		context->CSSetConstantBuffers(1, 1, &engineShadowBuffer);
	}
	if (bounce) {
		// 4s: t31 SSGI's radiance, t32 its depth, t33 and t34 its indirect light, t38 Deferred's Masks (4s2)
		ID3D11ShaderResourceView* giSRVs[] = { ssgi.texRadiance->srv.get(), ssgi.texWorkingDepth->srv.get(), ilY, ilCoCg };
		context->CSSetShaderResources(31, 4, giSRVs);
		context->CSSetShaderResources(38, 1, &masksSRV);
	}
	// 5c1: drawA is written next: off the world's pixel shaders until the next Prepass binds it again
	ID3D11ShaderResourceView* noSunShadow = nullptr;
	context->PSSetShaderResources(104, 1, &noSunShadow);
	context->PSSetShaderResources(107, 1, &noSunShadow);
	ID3D11UnorderedAccessView* cellUAVs[] = { drawAUAV.get(), lightFarUAV.get(), drawBUAV.get(), perCell ? cellLightUAV.get() : nullptr };
	context->CSSetUnorderedAccessViews(0, 4, cellUAVs, nullptr);
	// 5f3: every other band of 8 rows of cells a frame, but all of them where the rows not written would be stale: the
	// first draw, a cut or a resize, a frame not drawn, the per-cell light switched on or off
	const bool halfRows = settings.CellsSplit && fogTop3HalfCS && historyValid && globals::state->frameCount - fogDrawFrame <= 1 && perCell == lastPerCell;
	lastPerCell = perCell;
	context->CSSetShader(halfRows ? fogTop3HalfCS.get() : fogTopCS[3].get(), nullptr, 0);
	context->Dispatch((GRID_RESOLUTION + 7) / 8, (GRID_RESOLUTION + 7) / 8 / (halfRows ? 2 : 1), 1);
	if (!sunShadowGrid) {
		sunShadowGrid = std::make_unique<StructuredBuffer>(StructuredBufferDesc<std::array<float, 4>>(1u), 1u, "FluidField::FogSunGrid");
		sunShadowGrid->CreateSRV();
	}
	const std::array<float, 4> sunGrid{ static_cast<float>(gridMin[0]), static_cast<float>(gridMin[1]), cellSize, constants.density };
	sunShadowGrid->Update(sunGrid.data(), sizeof(sunGrid));
	ID3D11UnorderedAccessView* noUAVs[4]{};
	context->CSSetUnorderedAccessViews(0, 4, noUAVs, nullptr);
	if (bounce) {
		ID3D11ShaderResourceView* noSRVs[4]{};
		context->CSSetShaderResources(31, 4, noSRVs);
		context->CSSetShaderResources(38, 1, noSRVs);
	}
	if (perLight) {
		ID3D11ShaderResourceView* noSRVs[3]{};
		context->CSSetShaderResources(27, 3, noSRVs);
		context->CSSetShaderResources(102, 2, noSRVs);
		ID3D11Buffer* noCB = nullptr;
		context->CSSetConstantBuffers(1, 1, &noCB);
	}
	// 2b: the cells' highest fog top, from what TOP 3 just wrote
	ID3D11ShaderResourceView* cellSRVs[] = { drawASRV.get(), lightFarSRV.get(), drawBSRV.get() };
	context->CSSetShaderResources(19, 3, cellSRVs);
	ID3D11UnorderedAccessView* cellTopOuts[] = { cellTopUAV.get(), cellFogTopUAV.get() };
	context->CSSetUnorderedAccessViews(0, 2, cellTopOuts, nullptr);
	context->CSSetShader(fogTopCS[4].get(), nullptr, 0);
	context->Dispatch((GRID_RESOLUTION + 7) / 8, (GRID_RESOLUTION + 7) / 8, 1);
	context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
	globals::profiler->EndPass();
	// 5e3: the fog top map from the cells' fog tops TOP 4 just wrote
	globals::profiler->BeginPass("FluidField::Fog Top");
	BuildFogTop(context);
	globals::profiler->EndPass();
	globals::profiler->BeginPass("FluidField::Ground Fog");
	ID3D11ShaderResourceView* topSRV = fogTopSRV.get();
	context->CSSetShaderResources(15, 1, &topSRV);
	ID3D11ShaderResourceView* carrySRV = solver.GetCarrySRV();
	context->CSSetShaderResources(26, 1, &carrySRV);
	ID3D11ShaderResourceView* cellTopRead = cellTopSRV.get();
	context->CSSetShaderResources(30, 1, &cellTopRead);
	ID3D11ShaderResourceView* cellLightRead = perCell ? cellLightSRV.get() : nullptr;
	context->CSSetShaderResources(28, 1, &cellLightRead);
	context->CSSetShaderResources(35, 1, &blueNoiseSRV);
	ID3D11UnorderedAccessView* halfUAVs[] = { fogHalf->uav.get(), fogHalfDistance->uav.get() };
	context->CSSetUnorderedAccessViews(0, 2, halfUAVs, nullptr);
	// 4y2: last frame's fog tells the march where to take more steps
	ID3D11ShaderResourceView* lastFogSRV = fogHistory[historyIndex]->srv.get();
	context->CSSetShaderResources(24, 1, &lastFogSRV);
	context->CSSetShader(marchShader, nullptr, 0);
	const auto dispatch = Util::GetScreenDispatchCount(true);
	// 5f5: a checkerboard from half the threads across, a quarter from half each way
	const uint32_t marchX = (dispatch.x + scale - 1) / scale, marchY = (dispatch.y + scale - 1) / scale;
	context->Dispatch(split ? (marchX + 1) / 2 : marchX, resolution == 2 ? (marchY + 1) / 2 : marchY, 1);

	ID3D11UnorderedAccessView* nullUAVs[3]{};
	context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	// 4a/4b: blended over frames into this frame's history, which the composite lays over the scene
	const uint32_t previous = historyIndex, current = historyIndex ^ 1;
	ID3D11ShaderResourceView* nowSRVs[] = { fogHalf->srv.get(), fogHalfDistance->srv.get() };
	context->CSSetShaderResources(8, 2, nowSRVs);
	ID3D11ShaderResourceView* historySRVs[] = { fogHistory[previous]->srv.get(), fogHistoryDistance[previous]->srv.get() };
	context->CSSetShaderResources(24, 2, historySRVs);
	ID3D11UnorderedAccessView* historyUAVs[] = { fogHistory[current]->uav.get(), fogHistoryDistance[current]->uav.get(), split ? fogHalfRebuilt->uav.get() : nullptr };
	context->CSSetUnorderedAccessViews(0, 3, historyUAVs, nullptr);
	context->CSSetShader(temporalShader, nullptr, 0);
	context->Dispatch(marchX, marchY, 1);
	context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	ID3D11ShaderResourceView* noHistory[2]{};
	context->CSSetShaderResources(24, 2, noHistory);
	historyIndex = current;
	historyValid = true;
	ID3D11ShaderResourceView* halfSRVs[] = { fogHistory[current]->srv.get(), fogHistoryDistance[current]->srv.get() };
	context->CSSetShaderResources(8, 2, halfSRVs);
	context->CSSetUnorderedAccessViews(0, 1, &a_main, nullptr);
	if (a_afterHaze) {
		// 4z4: the haze's inputs as Atmosphere and Fog's composite binds them (the pixel shaders still hold Exponential Height
		// Fog's volumes), and this frame's fog distance at t39, which turns the haze on in the composite
		// shortcut: copies ViewAtmosphere::CompositeAfterWater's slot list (item 18: their code untouched); update it if theirs changes
		for (const uint32_t slot : { 19u, 22u, 31u, 76u, 77u, 78u, 79u }) {
			winrt::com_ptr<ID3D11ShaderResourceView> inherited;
			context->PSGetShaderResources(slot, 1, inherited.put());
			ID3D11ShaderResourceView* srv = inherited.get();
			context->CSSetShaderResources(slot, 1, &srv);
		}
		auto& sky = globals::features::physicalSky;
		ID3D11ShaderResourceView* luts[] = { sky.texTrLut ? sky.texTrLut->srv.get() : nullptr, sky.texSvLut ? sky.texSvLut->srv.get() : nullptr, sky.texApLut ? sky.texApLut->srv.get() : nullptr, sky.texApShadow ? sky.texApShadow->srv.get() : nullptr };
		context->CSSetShaderResources(61, 4, luts);
		ID3D11ShaderResourceView* clouds[] = { sky.texVolFilteredTr ? sky.texVolFilteredTr->srv.get() : nullptr, sky.texVolFilteredLum ? sky.texVolFilteredLum->srv.get() : nullptr, sky.texShadowVolume ? sky.texShadowVolume->srv.get() : nullptr, sky.texLightningChannels ? sky.texLightningChannels->srv.get() : nullptr };
		context->CSSetShaderResources(110, 4, clouds);
		ID3D11ShaderResourceView* hazeDistances[] = { (split ? fogHalfRebuilt : fogHalfDistance)->srv.get(), nullptr, sky.texVolFilteredAux ? sky.texVolFilteredAux->srv.get() : nullptr };
		context->CSSetShaderResources(39, 3, hazeDistances);
		globals::features::viewAtmosphere.Bind(true);
	}
	context->CSSetShader(compositeShader, nullptr, 0);
	// 5e2: a thread per 2 x 2 pixels (5h Native: per pixel)
	context->Dispatch(marchX, marchY, 1);
	UnbindAll(context);
	if (a_afterHaze) {
		ID3D11ShaderResourceView* none[4]{};
		for (const auto& [start, count] : std::initializer_list<std::pair<uint32_t, uint32_t>>{ { 31, 1 }, { 39, 3 }, { 61, 4 }, { 76, 4 }, { 110, 4 }, { 125, 3 } })
			context->CSSetShaderResources(start, count, none);
	}
	// Cloud Shadows keeps its map at t25 for every compute pass; the temporal pass borrowed the slot
	context->CSSetShaderResources(25, 1, &cloudSRV);
	fogDrawFrame = globals::state->frameCount;
	globals::profiler->EndPass();
}

uint32_t FluidFieldGroundFog::PickCellLights(bool a_engineShadows, bool a_shadowCache)
{
	// Ranked by the nearest point of their reach to the player; at the cap the last ones fade as the next one catches up
	constexpr float HANDOVER = 256.0f;
	// Once a frame: world positions serve every view's draw
	if (cellLightFrame == globals::state->frameCount)
		return cellLightCount;
	cellLightFrame = globals::state->frameCount;
	if (!cellLights) {
		cellLights = std::make_unique<StructuredBuffer>(StructuredBufferDesc<LightLimitFix::LightData>(MAX_CELL_LIGHTS), MAX_CELL_LIGHTS, "FluidField::FogCellLights");
		cellLights->CreateSRV();
	}
	using Flags = LightLimitFix::LightFlags;
	const auto& lightLimitFix = globals::features::lightLimitFix;
	// LLF's positions are relative to the eye it cached when it built them this frame
	const auto& eye = lightLimitFix.eyePositionCached;
	const auto& player = FluidFieldSim::Field::Get().GetPlayerPosition();
	const float lo[2] = { static_cast<float>(gridMin[0]) * cellSize, static_cast<float>(gridMin[1]) * cellSize };
	const float size = static_cast<float>(GRID_RESOLUTION) * cellSize;
	static std::vector<std::pair<float, LightLimitFix::LightData>> candidates;
	candidates.clear();
	const auto count = std::min<std::size_t>(lightLimitFix.lightCount, lightLimitFix.lightsData.size());
	for (std::size_t i = 0; i < count; i++) {
		auto light = lightLimitFix.lightsData[i];
		if (light.lightFlags.any(Flags::Disabled))
			continue;
		// As Exponential Height Fog's SampleLocalLightShadow: a shadow caster whose shadow is not bound gives no light
		const bool cached = light.lightFlags.any(Flags::LocalShadow);
		const bool masked = !cached && light.lightFlags.any(Flags::Shadow);
		if (cached ? !a_shadowCache : masked ? !a_engineShadows || light.shadowMaskIndex >= LightLimitFix::SHADOW_MASK_CHANNEL_COUNT :
											   light.lightFlags.any(Flags::ShadowCaster))
			continue;
		auto& position = light.positionWS.data;
		position.x += eye.x;
		position.y += eye.y;
		position.z += eye.z;
		// Its sphere reaches the grid and the fog's heights (taken as within half the grid's width of the player's)
		const float r = light.radius;
		if (position.x + r < lo[0] || position.x - r > lo[0] + size || position.y + r < lo[1] || position.y - r > lo[1] + size || std::abs(position.z - player.z) > r + 0.5f * size)
			continue;
		const float dx = position.x - player.x, dy = position.y - player.y, dz = position.z - player.z;
		candidates.emplace_back(std::sqrt(dx * dx + dy * dy + dz * dz) - r, light);
	}
	const std::size_t kept = std::min<std::size_t>(MAX_CELL_LIGHTS, candidates.size());
	std::ranges::partial_sort(candidates, candidates.begin() + std::min(kept + 1, candidates.size()), {}, &std::pair<float, LightLimitFix::LightData>::first);
	const float next = candidates.size() > kept ? candidates[kept].first : std::numeric_limits<float>::max();
	std::array<LightLimitFix::LightData, MAX_CELL_LIGHTS> picked{};
	for (std::size_t i = 0; i < kept; i++) {
		picked[i] = candidates[i].second;
		picked[i].fade *= std::clamp((next - candidates[i].first) / HANDOVER, 0.0f, 1.0f);
	}
	cellLights->Update(picked.data(), sizeof(picked));
	cellLightCount = static_cast<uint32_t>(kept);
	return cellLightCount;
}

void FluidFieldGroundFog::DrawDebug(ID3D11UnorderedAccessView* a_main, ID3D11ShaderResourceView* a_depth, bool a_drawnCells)
{
	if (drawFailed)
		return;
	auto* context = globals::d3d::context;
	if (!groundDebugCS) {
		groundDebugCS.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\FluidField\\GroundDebugCS.hlsl", {}, "cs_5_0")));
		if (!groundDebugCS) {
			logger::error("[Fluid Field] Ground fog debug shader failed to compile");
			drawFailed = true;
			return;
		}
	}

	GroundDebugConstants constants{};
	std::memcpy(constants.slotTiles, ground.GetSlots().data(), sizeof(constants.slotTiles));
	constants.tileMin[0] = ground.GetTileMin()[0];
	constants.tileMin[1] = ground.GetTileMin()[1];
	constants.landCell[0] = ground.GetLandCell()[0];
	constants.landCell[1] = ground.GetLandCell()[1];
	constants.resolution = GRID_RESOLUTION;
	constants.cellSize = cellSize;
	constants.poolDepth = std::max(ActiveSettings().PoolDepth, ActiveSettings().GroundThickness);
	constants.gridMin[0] = gridMin[0];
	constants.gridMin[1] = gridMin[1];
	constants.drawnCells = a_drawnCells ? 1 : 0;
	if (!Upload(context, groundDebugCB, constants))
		return;

	globals::profiler->BeginPass("FluidField::Fog Debug");
	ID3D11Buffer* cb = groundDebugCB.get();
	context->CSSetConstantBuffers(0, 1, &cb);
	BindFrameBuffers(context);
	ID3D11ShaderResourceView* srvs[] = { a_depth, ground.GetSRV(), ground.GetLandSRV(), solver.GetColumnSRV(), drawASRV.get() };
	context->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
	context->CSSetUnorderedAccessViews(0, 1, &a_main, nullptr);
	context->CSSetShader(groundDebugCS.get(), nullptr, 0);
	const auto dispatch = Util::GetScreenDispatchCount(true);
	context->Dispatch(dispatch.x, dispatch.y, 1);
	UnbindAll(context);
	globals::profiler->EndPass();
}
