#pragma once

#include "LandscapeCache.h"
#include "WaterSurfaces.h"

struct Feature;

namespace FluidFieldSim
{
	/**
	 * @brief What Shallow Water's simulation shares per frame: the landscape and water surface caches, the loading-screen
	 * resets and the player's position.
	 *
	 * Not a feature: its Prepass opens a PrepassScope while it is enabled, which updates the field at most once a
	 * frame. With it off the field holds nothing.
	 */
	class Field
	{
	public:
		/** @brief The one field. */
		static Field& Get();

		/** @brief Whether Shallow Water is loaded and enabled. */
		static bool AnyActive();

		/** @brief Registers the loading-screen listener (once, whichever feature asks first). */
		void RegisterListeners();

		/**
		 * @brief Brackets a feature's Prepass: updates the field once a frame.
		 */
		class PrepassScope
		{
		public:
			explicit PrepassScope(const Feature&);
			PrepassScope(const PrepassScope&) = delete;
			PrepassScope& operator=(const PrepassScope&) = delete;
			/** @brief False in menus, loading screens and without a player: the feature skips its step. */
			bool IsReady() const { return ready; }

		private:
			bool ready = false;
		};

		/** @brief Releases everything once no feature is enabled; cheap to call every frame. */
		void ReleaseIfUnused();

		/** @brief True once per loading screen for each caller's counter, so each feature resets on its own schedule. */
		bool ConsumeLoad(uint32_t& a_seen) const;

		const LandscapeCache& GetLandscape() const { return landscape; }
		const WaterSurfaces& GetWater() const { return water; }
		const RE::NiPoint3& GetPlayerPosition() const { return playerPosition; }
		/** @brief This frame's step in seconds, clamped; 0 while paused. */
		float GetDeltaTime() const { return deltaTime; }

		/** @brief Longest step simulated in one frame, so a hitch does not fling the simulation. */
		static constexpr float MAX_STEP_SECONDS = 1.0f / 20.0f;
		/** @brief Allowed grid resolutions. The shaders wrap with a bitmask, so each must be a power of two. */
		static constexpr std::array<uint32_t, 5> GRID_RESOLUTIONS = { 64, 128, 256, 512, 1024 };
		/** @brief Grid widths in world units, for the water and wind grids alike. */
		static constexpr float MIN_GRID_SIZE = 1024.0f;
		static constexpr float MAX_GRID_SIZE = 16384.0f;

	private:
		Field() = default;

		/** @brief Updates the shared caches once a frame. False when the features should not step. */
		bool Update();

		LandscapeCache landscape;
		WaterSurfaces water;
		RE::NiPoint3 playerPosition;
		float deltaTime = 0.0f;
		uint32_t updatedFrame = UINT32_MAX;
		bool ready = false;
		bool released = true;

		/** @brief Loading screens seen; incremented on the UI thread. */
		std::atomic<uint32_t> loads = 0;
		uint32_t landscapeLoads = UINT32_MAX;

		class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
		};
	};
}
