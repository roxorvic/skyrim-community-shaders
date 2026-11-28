#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace FluidFieldSim
{
	/**
	 * @brief Where vanilla water is around the player, and at what height: the fog's ground marks it as water.
	 *
	 * From the engine's water objects (`TESWaterSystem::waterObjects`), falling back to each loaded cell's water height.
	 * Sloped bounds (rapids, waterfalls) are skipped.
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
			float height = 0.0f;   ///< Bound centre height, as Skin's water lookup uses
			bool flowing = false;  ///< 5j: its water type uses the flowmap (rivers; 89a73930f's flowScale)
		};

		/** @brief Rebuilds the surface list from the engine's water objects every few updates. Main thread only. */
		void Update();

		/** @brief Drops every surface; the next update rebuilds immediately. */
		void Clear();

		/** @brief A water plane overlapping a query box: its footprint and height. */
		struct Plane
		{
			float minX, minY, maxX, maxY;
			float height;
			bool flowing = false;  ///< 5j: as Surface's
		};

		/** @brief Every water plane overlapping a world box: water objects and touched cells' water (an interior's covers all). */
		void CollectPlanes(float a_minX, float a_minY, float a_maxX, float a_maxY, std::vector<Plane>& a_planes) const;

		std::size_t GetSurfaceCount() const { return surfaces.size(); }
		std::size_t GetCellWaterCount() const { return cellWater.size(); }
		/** @brief Changes whenever the set of surfaces changes. */
		uint64_t GetSignature() const { return lastSignature; }

	private:
		static constexpr uint32_t REBUILD_INTERVAL = 30;  ///< Updates between rebuilds

		void Rebuild();

		std::vector<Surface> surfaces;
		/** @brief Water height of each loaded exterior cell with water, keyed by packed cell coordinates. */
		std::unordered_map<uint64_t, float> cellWater;
		/** @brief Water height of the current interior, when it has water. */
		float interiorWater = 0.0f;
		bool hasInteriorWater = false;

		uint32_t updatesUntilRebuild = 0;
		uint64_t lastSignature = 0;
	};
}
