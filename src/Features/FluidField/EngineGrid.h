#pragma once

#include <cstdint>

namespace FluidFieldSim
{
	/** @brief Loaded-grid cell lookup, under the terrain-cell lock that Skyrim 1.7.99 added (as UnifiedWater does). */
	inline RE::TESObjectCELL* GetGridCell(RE::GridCellArray* a_grid, uint32_t a_x, uint32_t a_y)
	{
		if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
			static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
			const RE::BSReadLockGuard lock(*terrainCellMapLock);
			return a_grid->GetCell(a_x, a_y);
		}
		return a_grid->GetCell(a_x, a_y);
	}

	/**
	 * @brief The land quadrant the engine draws: mesh[q]'s first child. LoadedLandData::geom[] is not it: the attach
	 * (AL 18750) rebuilds all four quadrants once per quadrant and attaches build q's quadrant q, so geom[] keeps the last
	 * build and geom[0..2] are unplaced orphans. Mirrors LandscapeSeamsFix's GetQuadGeometry.
	 */
	inline RE::BSTriShape* GetLandQuadrant(const RE::TESObjectLAND::LoadedLandData& a_data, uint32_t a_quadrant)
	{
		auto* node = a_data.mesh[a_quadrant];
		if (!node || node->GetChildren().empty())
			return nullptr;
		auto* child = node->GetChildren()[0].get();
		return child ? child->AsTriShape() : nullptr;
	}

	/** @brief Packs exterior cell coordinates into one map key. */
	inline uint64_t MakeCellKey(int32_t a_cellX, int32_t a_cellY)
	{
		return (static_cast<uint64_t>(static_cast<uint32_t>(a_cellX)) << 32) | static_cast<uint32_t>(a_cellY);
	}
}
