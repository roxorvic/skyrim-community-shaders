#pragma once

#include "FallChains.h"
#include "ReachDischarge.h"
#include "ShallowWaterSolver.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FluidFieldSim
{
	class LandscapeCache;
	class WaterSurfaces;

	/**
	 * @brief D22: waterfalls that drive the simulated water where they land.
	 *
	 * Each loaded body mesh's (FXWaterfallBody*, FXWaterfallThin*) shape is read once from its geometry (bounds as fallback).
	 * Bodies landing on water merge into falls; each pours water in and foams where it meets the water. Bodies
	 * starting at a water's surface are its brinks, where it drains. Main thread.
	 */
	class WaterfallSources
	{
	public:
		/** @brief A waterfall landing on water. */
		struct Fall
		{
			float plunge[3]{};     ///< Where it meets the water, world units (z is the water surface)
			float width = 0.0f;    ///< Width of the falling water at the plunge, world units
			float direction[2]{};  ///< Horizontal direction it falls toward (unit length), or zero
			float height = 0.0f;   ///< A landing: how far the water falls onto it; a brink: how far the body's top stands over its water (world units)
		};

		/**
		 * @brief Which top feeds which bottom, per AppendCurrents entry and in its order (A3). Indices count from the first
		 * entry AppendCurrents appended.
		 */
		struct FallLink
		{
			int32_t feeds = FallChains::SPRING;  ///< Its group's counter (FallChains::Link): a brink entry. A landing without one: SPRING; a brink: OUTFLOW (always without landing entries)
			float share = 1.0f;                  ///< A landing: its part of its group's counter (by width, 1 over the group's landings); 1 otherwise
		};
		static_assert(sizeof(FallLink) == 8);

		/**
		 * @brief Rescans the loaded waterfalls around a point every few updates.
		 * @param a_landscape Ground for the flowable test of each end; null or an uncached cell counts as flowable.
		 */
		void Update(const WaterSurfaces& a_water, float a_centreX, float a_centreY, float a_halfSize, const LandscapeCache* a_landscape = nullptr);

		/**
		 * @brief This step's emitters for one water level, in its logical texel coordinates.
		 * @param a_strength Scales every effect (0: none).
		 */
		void AppendEmitters(std::vector<WaterEmitter>& a_emitters, const int32_t a_gridMin[2], float a_cellSize, uint32_t a_gridRes, float a_strength,
			uint32_t a_maxEmitters, bool a_foam) const;

		/**
		 * @brief The landings and brinks as the solver's sources and sinks of water (WaterParams::fallCurrents), each at its
		 * slot: MAX_CURRENTS landing entries, then the brinks; an empty slot is an entry of zero width.
		 */
		void AppendCurrents(std::vector<WaterFallCurrent>& a_currents, float a_strength) const;
		/** @brief One FallLink per AppendCurrents entry, same a_strength. */
		void AppendLinks(std::vector<FallLink>& a_links, float a_strength) const;

		/** @brief Each landing with the brink it falls from (if any), then each brink that feeds no landing, for ReachDischarge. */
		void AppendFallEnds(std::vector<ReachDischarge::FallEnds>& a_ends) const;
		/**
		 * @brief The discharge (m³/s) of each AppendCurrents entry, in its order: a landing's from a_fallQ (aligned with
		 * AppendFallEnds), a brink's the sum of what leaves over it; the width rule where a_fallQ gives none.
		 */
		void AppendDischarges(std::vector<float>& a_discharges, float a_strength, std::span<const float> a_fallQ) const;

		/** @brief A landing or brink in use stands within a_radius of (a_x, a_y) at a_level (a body of FALL_LEVEL_MATCH). */
		bool HasEndOn(float a_x, float a_y, float a_level, float a_radius) const;

		void Clear();

		const std::vector<Fall>& GetFalls() const { return falls; }

	private:
		/** @brief A body's shape, read once while its 3D is loaded. */
		struct Body
		{
			float plunge[3]{};
			float width = 0.0f;
			float direction[2]{};
			float lowest = 0.0f;   ///< Lowest point of the body, world units
			float highest = 0.0f;  ///< Highest point
			float top[2]{};        ///< Centre of its top band, where it tips over
			float topWidth = 0.0f;
			std::vector<RE::NiPoint3> points;  ///< World-space vertices, thinned, to find where it meets the water
		};

		/** @brief Updates between scans of the loaded references. */
		static constexpr uint32_t SCAN_INTERVAL = 60;
		/** @brief Most falls kept, nearest first. */
		static constexpr std::size_t MAX_FALLS = 6;
		/** @brief Most landings, and most brinks, given currents (slots), nearest first. */
		static constexpr std::size_t MAX_CURRENTS = 16;
		/** @brief The landings go into the currents (A2: with exact falls always, else only with a strength). */
		static bool HasLandingEntries(float a_strength) { return ShallowWaterSolver::FALL_EXACT || a_strength > 0.0f; }

		static bool ReadBody(RE::TESObjectREFR& a_ref, Body& a_body);
		/** @brief AppendCurrents' brink entries: up to the last brink slot in use. */
		std::size_t BrinkEntries() const;
		/** @brief AppendCurrents' landing entries: every landing slot ahead of brink entries, else up to the last in use. */
		std::size_t LandingEntries(float a_strength) const;

		std::unordered_map<uint32_t, Body> bodies;  ///< Keyed by form ID
		std::vector<Fall> falls;
		std::vector<Fall> landings;  ///< Per slot, the landing kept for the currents (width 0: none; falls holds the nearest few)
		std::vector<Fall> brinks;
		std::vector<std::vector<uint32_t>> slotBodies[2];  ///< Landing and brink slots: the form IDs of the bodies their end had (FallChains::AssignSlots)
		std::vector<int> landingBrink;                     ///< Per landing slot, its group's counter brink slot, or FallChains::SPRING
		std::vector<int> brinkCounter;                     ///< Per brink slot, its group's counter brink slot, or FallChains::OUTFLOW
		std::size_t phantomCount = 0;                      ///< Landings dropped on dry ground at the last scan, for the change log
		std::size_t droppedCount = 0;                      ///< Ends past MAX_CURRENTS at the last scan, for the change log
		uint32_t updatesUntilScan = 0;
	};
}
