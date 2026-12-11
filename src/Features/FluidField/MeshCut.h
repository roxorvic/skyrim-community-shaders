#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace FluidFieldSim
{
	class WaterSurfaces;

	/**
	 * @brief D14: the solid parts of placed references' visual meshes over the water's bed lattice (their CPU copies).
	 *
	 * Every triangle of a reference at the water is walked once: over each lattice point it covers, its height and whether
	 * it faces up or down. Paired top to bottom they are the solid spans of that column, which ResolveBed turns into the
	 * bed with the landscape and the water's level there. Statics don't move, so each is cut once while loaded. Main thread only.
	 */
	class MeshCut
	{
	public:
		/** @brief Points per obstacle block side, matching the obstacle texture upload block. */
		static constexpr int32_t BLOCK = 16;

		/** @brief A solid stretch of one column: from a down-facing face (-infinity under an open mesh) up to an up-facing one. */
		struct Span
		{
			float bottom = 0.0f;
			float top = 0.0f;
			uint32_t formID = 0;  ///< The reference it is of
		};

		/**
		 * @brief The bed in one column: the top of the highest solid that reaches below the water's level. A rock standing
		 * through the surface is a wall as tall as it is; an overhang, a bridge or a canopy starts above the water and is
		 * not the bed; a mesh buried in the landscape is inside it and changes nothing.
		 * @param a_spans The column's mesh spans, in any order (touching and overlapping ones are one solid).
		 * @param a_landscape The landscape's height there, solid all the way down; NaN where unknown.
		 * @param a_water The water's level there; -infinity where there is none (the bed is then the landscape and what stands on it).
		 * @param a_rock Set when the bed is a mesh's surface, not the landscape's.
		 * @return The bed's height, or NaN when nothing solid reaches below the water (no landscape known).
		 */
		static float ResolveBed(std::span<const Span> a_spans, float a_landscape, float a_water, bool& a_rock);

		/**
		 * @brief Finds loaded references at the water line and cuts a few of them, within a time budget.
		 * @param a_fineSpacing World units between lattice points (at (i + 0.5) * spacing); a change re-cuts everything.
		 */
		void Update(const WaterSurfaces& a_water, float a_fineSpacing);

		void Clear();

		/** @brief D176: waterfall and rapids effects are never solid, or they leave dry cells along each fall's foot. */
		static bool IsFallingWater(const RE::TESBoundObject* a_base, bool a_rapids = true);
		/**
		 * @brief Water at a bound's centre, or under one of four points around it, with the bound within reach of its level.
		 * @param a_surface The water's level there.
		 */
		static bool FindWaterAt(const RE::NiBound& a_bound, const WaterSurfaces& a_water, float& a_surface);

		/** @brief The mesh spans of the column at a lattice point; empty where no mesh stands. */
		std::span<const Span> GetSpans(int32_t a_fineX, int32_t a_fineY) const;

		/** @brief Blocks (lattice coordinates of their south-west point) whose spans changed; the list is emptied. */
		std::vector<std::pair<int32_t, int32_t>> TakeDirtyBlocks();
		/** @brief True after a clear until the next TakeDirtyBlocks, so consumers can drop stale blocks. */
		bool WasCleared() const { return cleared; }

		float GetFineSpacing() const { return fineSpacing; }

	private:
		/** @brief World units under the water a reference's top may lie and still be cut (submerged rocks). */
		static constexpr float SUBMERGED_REACH = 210.0f;
		/** @brief Updates between scans of the loaded cells for references that arrived or left. */
		static constexpr uint32_t SCAN_INTERVAL = 30;
		/** @brief CPU time the cuts of one update may take; one reference is always finished once started. */
		static constexpr double TIME_BUDGET_MS = 0.5;

		static uint64_t MakeKey(int32_t a_x, int32_t a_y);
		static std::pair<int32_t, int32_t> SplitKey(uint64_t a_key);

		/** @brief Reconciles the cut set with the references loaded now: queues arrivals, removes departures. */
		void Scan(const WaterSurfaces& a_water);
		/** @brief Cuts one reference and adds its spans. a_water: the water's level at it. */
		void Cut(RE::TESObjectREFR& a_ref, float a_water);
		void Remove(uint32_t a_formID, const std::vector<uint64_t>& a_points);
		void MarkBlockDirty(uint64_t a_pointKey);

		struct Pending
		{
			RE::ObjectRefHandle handle;  ///< Resolved just before cutting, in case the reference unloaded meanwhile
			uint32_t formID = 0;
			float water = 0.0f;  ///< The water's level at the reference when it was found
		};

		std::unordered_map<uint32_t, std::vector<uint64_t>> cut;  ///< The points each cut reference has spans at, by form ID
		std::deque<Pending> queue;
		std::unordered_set<uint32_t> queued;
		std::unordered_map<uint64_t, std::vector<Span>> spans;  ///< By lattice point, every reference's
		std::unordered_set<uint64_t> dirtyBlocks;
		float fineSpacing = 0.0f;
		uint32_t updatesUntilScan = 0;
		bool cleared = true;
		bool checked = false;  ///< ResolveBed's self-check ran
	};
}
