#pragma once

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace FluidFieldSim
{
	/**
	 * @brief Where vanilla water is around the player, and at what height: the depth map's surface layer (D7).
	 *
	 * From the engine's water objects (`TESWaterSystem::waterObjects`), falling back to each loaded cell's water height.
	 * Sloped bounds (rapids) join with their height from the plane equation; near-vertical planes are counted and skipped. So is the sea (SeaWater::Classify: cell water at the worldspace's
	 * default water height, and planes there with a sea water form): the sim does not run on the sea.
	 */
	class WaterSurfaces
	{
	public:
		/** @brief Footprint of one flat water object's bound, at its surface height. */
		struct Surface
		{
			float minX = 0.0f;
			float minY = 0.0f;
			float maxX = 0.0f;
			float maxY = 0.0f;
			float height = 0.0f;       ///< Bound centre height, as Skin's water lookup uses
			float planeHeight = 0.0f;  ///< Height implied by the water object's plane, for the check
			uint32_t waterFormID = 0;  ///< The water object's water type, for the check's log
			float flowScale = 0.0f;    ///< 1 when the water type uses the flowmap (rivers); 0 for lakes and the sea
			uint64_t key = 0;          ///< Plane identity: a hash of the bound (8 units) and height (1 unit), stable across rebuilds
			float centreX = 0.0f;      ///< Bound centre, where `height` holds
			float centreY = 0.0f;
			float slopeX = 0.0f;  ///< Height change per unit along X / Y; 0 for flat planes
			float slopeY = 0.0f;

			float HeightAt(float a_x, float a_y) const { return height + slopeX * (a_x - centreX) + slopeY * (a_y - centreY); }
		};

		/** @brief Sloped creek/rapids FX mesh (`modeledWater` / `FakeWater`) captured as a flowable water body. */
		struct CreekSurface
		{
			float minX = 0.0f;
			float minY = 0.0f;
			float maxX = 0.0f;
			float maxY = 0.0f;
			float cellSize = 32.0f;
			uint32_t width = 0;
			uint32_t height = 0;
			std::vector<float> heights;  ///< Top world Z per cellSize texel; NaN where outside mesh
			uint64_t key = 0;
			float medianHeight = 0.0f;
			float headPos[3]{};
			float headDir[2]{};
			float halfWidth = 80.0f;
			uint32_t refFormID = 0;
			RE::NiPointer<RE::BSGeometry> geometry;

			bool Sample(float a_x, float a_y, float& a_z) const
			{
				if (a_x < minX || a_x > maxX || a_y < minY || a_y > maxY || width == 0 || height == 0)
					return false;
				const int ix = std::clamp(static_cast<int>((a_x - minX) / cellSize), 0, static_cast<int>(width) - 1);
				const int iy = std::clamp(static_cast<int>((a_y - minY) / cellSize), 0, static_cast<int>(height) - 1);
				const float z = heights[static_cast<std::size_t>(iy) * width + ix];
				if (!std::isfinite(z))
					return false;
				a_z = z;
				return true;
			}
		};

		/** @brief A body's water must reach within this of the ground to count as covering it (the sim's flowable depth). */
		static constexpr float BODY_REACH = 64.0f;

		/**
		 * @brief Water body of a texel: the lowest covering surface whose level + BODY_REACH is above the bed, else the highest
		 * covering one. A non-finite bed picks the highest. nullptr when none covers the point.
		 */
		template <class It>
		static const Surface* SelectBody(It a_begin, It a_end, float a_x, float a_y, float a_bed)
		{
			const Surface* lowestReaching = nullptr;
			const Surface* highest = nullptr;
			float lowestLevel = 0.0f, highestLevel = 0.0f;
			for (auto it = a_begin; it != a_end; ++it) {
				const Surface& s = *it;
				if (a_x < s.minX || a_x > s.maxX || a_y < s.minY || a_y > s.maxY)
					continue;
				const float level = s.HeightAt(a_x, a_y);
				if (!highest || level > highestLevel) {
					highest = &s;
					highestLevel = level;
				}
				if (std::isfinite(a_bed) && level + BODY_REACH > a_bed && (!lowestReaching || level < lowestLevel)) {
					lowestReaching = &s;
					lowestLevel = level;
				}
			}
			return lowestReaching ? lowestReaching : highest;
		}

		enum class Source : uint8_t
		{
			None,
			WaterObject,
			CellWater
		};

		/** @brief Rebuilds the surface list from the engine's water objects every few updates. Main thread only. */
		void Update();

		/** @brief Drops every surface; the next update rebuilds immediately. */
		void Clear();

		/**
		 * @brief Water surface height at a world position.
		 * @return Where the height came from; `Source::None` when there is no water there.
		 */
		Source SampleHeight(float a_worldX, float a_worldY, float& a_height) const;
		/**
		 * @brief As SampleHeight, plus flow scale: 1 for flowmap water types (rivers), 0 for lakes, sea and cell water
		 * (vanilla renders those still even over world flowmap data).
		 */
		Source SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale) const;
		/**
		 * @brief As SampleHeight, plus the plane's identity (ReachDischarge's networks): Surface::key for a water object, the
		 * packed cell key with CELL_WATER_KEY set for cell water. 0 where there is no water.
		 */
		Source SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale, uint64_t& a_planeKey) const;
		/** @brief As above, choosing the water body by the ground height there (SelectBody) instead of the highest plane. */
		Source SampleHeight(float a_worldX, float a_worldY, float& a_height, float& a_flowScale, uint64_t& a_planeKey, float a_bed) const;

		/** @brief Tag bit of a cell water plane key (SampleHeight); water object keys never have it. */
		static constexpr uint64_t CELL_WATER_KEY = 1ull << 63;

		/** @brief A water plane overlapping a query box: its footprint and height. */
		struct Plane
		{
			float minX, minY, maxX, maxY;
			float height;
			Source source;
		};

		/** @brief Every water plane overlapping a world box: water objects and touched cells' water (an interior's covers all). */
		void CollectPlanes(float a_minX, float a_minY, float a_maxX, float a_maxY, std::vector<Plane>& a_planes) const;

		std::size_t GetSurfaceCount() const { return surfaces.size(); }
		const std::vector<CreekSurface>& GetCreeks() const { return creeks; }
		uint32_t GetSlopedCount() const { return slopedCount; }
		uint32_t GetTiltedTaken() const { return tiltedTaken; }
		std::size_t GetCellWaterCount() const { return cellWater.size(); }
		/** @brief Changes whenever the set of surfaces changes. */
		uint64_t GetSignature() const { return lastSignature; }

	private:
		static constexpr uint32_t REBUILD_INTERVAL = 30;  ///< Updates between rebuilds

		void Rebuild();

		std::vector<Surface> surfaces;
		std::vector<CreekSurface> creeks;
		uint32_t slopedCount = 0;
		uint32_t lastTiltedLogged = 0;
		uint32_t tiltedTaken = 0;   ///< Tilted planes in the list (rapids)
		uint32_t slopedFormID = 0;  ///< Water type of the last near-vertical bound skipped, for the check's log
		/** @brief Water height of each loaded exterior cell with water, keyed by packed cell coordinates. */
		std::unordered_map<uint64_t, float> cellWater;
		/** @brief Water height of the current interior, when it has water. */
		float interiorWater = 0.0f;
		bool hasInteriorWater = false;

		uint32_t updatesUntilRebuild = 0;
		uint64_t lastSignature = 0;
		uint64_t lastClassCounts = ~0ull;  ///< Sea/kept counts last logged
		uint64_t lastPlaneLogHash = 0;     ///< Per-plane classification last listed (developer mode)
	};
}
