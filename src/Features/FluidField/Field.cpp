#include "Field.h"

#include "Features/FluidFieldShallowWater.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/D3D.h"

namespace FluidFieldSim
{
	Field& Field::Get()
	{
		static Field field;
		return field;
	}

	bool Field::AnyActive()
	{
		return globals::features::fluidFieldShallowWater.IsActive();
	}

	void Field::RegisterListeners()
	{
		static bool registered = false;
		if (registered)
			return;
		auto ui = globals::game::ui;
		if (!ui) {
			logger::warn("[Fluid Field] UI event source not found; the field will not reset after loads");
			return;
		}
		static MenuOpenCloseEventHandler handler;
		ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&handler);
		registered = true;
	}

	RE::BSEventNotifyControl Field::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
	{
		// Every load leaves the player somewhere new; start the next step from rest
		if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening)
			Field::Get().loads++;
		return RE::BSEventNotifyControl::kContinue;
	}

	bool Field::ConsumeLoad(uint32_t& a_seen) const
	{
		const uint32_t current = loads.load();
		if (a_seen == current)
			return false;
		a_seen = current;
		return true;
	}

	Field::PrepassScope::PrepassScope(const Feature&) :
		ready(Field::Get().Update())
	{
	}

	bool Field::Update()
	{
		const uint32_t frame = globals::state->frameCount;
		if (frame == updatedFrame)
			return ready;
		updatedFrame = frame;
		ready = false;
		released = false;

		auto state = globals::state;
		if (state->isMapMenuOpen || state->IsMainOrLoadingMenuOpen())
			return false;

		auto player = RE::PlayerCharacter::GetSingleton();
		if (!player)
			return false;

		if (ConsumeLoad(landscapeLoads)) {
			landscape.Clear();
			water.Clear();
		}
		{
			ZoneScopedN("FluidField - Landscape Cache");
			globals::profiler->BeginPass("FluidField::Landscape Cache");
			landscape.Update();
			globals::profiler->EndPass();
		}
		{
			ZoneScopedN("FluidField - Water Surfaces");
			globals::profiler->BeginPass("FluidField::Water Surfaces");
			water.Update();
			globals::profiler->EndPass();
		}
		playerPosition = player->GetPosition();

		const auto ui = globals::game::ui;
		const bool paused = ui && ui->GameIsPaused();
		deltaTime = (globals::game::deltaTime && !paused) ? std::min(*globals::game::deltaTime, MAX_STEP_SECONDS) : 0.0f;
		ready = true;
		return true;
	}

	void Field::ReleaseIfUnused()
	{
		if (released || AnyActive())
			return;
		released = true;
		if (landscape.GetCellCount() > 0)
			landscape.Clear();
		if (water.GetSurfaceCount() > 0 || water.GetCellWaterCount() > 0)
			water.Clear();
		updatedFrame = UINT32_MAX;
		ready = false;
	}
}
