#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>

namespace FluidFieldSim
{
	/**
	 * @brief CPU copy of the loaded exterior cells' landscape heights; the depth map's riverbed source (D7).
	 *
	 * Copied once when a cell attaches, dropped when it leaves. Stored heights are cell-relative; adding
	 * `heightExtents.x - min(heights)` makes them world heights.
	 */
	class LandscapeCache
	{
	public:
		static constexpr int32_t CELL_UNITS = 4096;    ///< World units per exterior cell side
		static constexpr int32_t VERTS_PER_SIDE = 33;  ///< Landscape vertices per cell side
		static constexpr int32_t VERT_SPACING = CELL_UNITS / (VERTS_PER_SIDE - 1);

		struct Cell
		{
			int32_t x = 0;
			int32_t y = 0;
			/** @brief World heights in row-major order, index `y * VERTS_PER_SIDE + x`, south-west first. */
			std::array<float, VERTS_PER_SIDE * VERTS_PER_SIDE> heights{};
			/** @brief Added to the engine's stored heights to make them world heights. */
			float anchor = 0.0f;
			/**
			 * @brief Which way each quad is split into the two triangles the game draws: bit x of row y set when the split
			 * runs south-east to north-west, clear when south-west to north-east. Valid when `triangulated`.
			 */
			std::array<uint32_t, VERTS_PER_SIDE - 1> diagonals{};
			bool triangulated = false;
		};

		/** @brief Polls the engine's loaded grid and copies newly attached cells. Main thread only. */
		void Update();

		/** @brief Drops every cached cell; the next update copies the loaded grid again. */
		void Clear();

		/** @brief Cached cell at exterior cell coordinates, or null. */
		const Cell* Find(int32_t a_cellX, int32_t a_cellY) const;

		/**
		 * @brief Bilinearly interpolated landscape height at a world position.
		 * @return False when the position's cell is not cached.
		 */
		bool SampleHeight(float a_worldX, float a_worldY, float& a_height) const { return Sample(a_worldX, a_worldY, false, a_height); }
		/**
		 * @brief The landscape's height at a world position on the triangles the game draws (each quad's own two). The
		 * bilinear SampleHeight differs from them by up to a quarter of a quad's twist: tens of units on a rough riverbed.
		 * Bilinear where a cell's triangles could not be read.
		 * @return False when the position's cell is not cached.
		 */
		bool SampleSurface(float a_worldX, float a_worldY, float& a_height) const { return Sample(a_worldX, a_worldY, true, a_height); }
		/** @brief Changes whenever a cell is copied or dropped. */
		uint64_t GetVersion() const { return version; }

		std::size_t GetCellCount() const { return cells.size(); }
		/** @brief B4.6: the world box (min x, min y, max x, max y) of the cached cells; false when none is cached. */
		bool GetBounds(float a_box[4]) const;
		/** @brief D172: a copy of the cells over a world area, for a worker (the cache changes each frame). */
		LandscapeCache Subset(float a_minX, float a_minY, float a_maxX, float a_maxY) const;

	private:
		bool Sample(float a_worldX, float a_worldY, bool a_drawn, float& a_height) const;

		std::unordered_map<uint64_t, Cell> cells;
		uint64_t version = 0;
		const void* worldSpace = nullptr;  ///< Identity only; never dereferenced
	};
}
