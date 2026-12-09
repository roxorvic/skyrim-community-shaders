#pragma once

#include "Buffer.h"

#include <array>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct CellLevels;

/**
 * @brief The projected grids: per water level on screen (the sea's, each lake's), one mesh over the screen cast onto the
 * level's plane, drawn in place of every water mesh at that level (the loaded cells' and Unified Water's far tiles).
 *
 * One mesh over the whole plane has no border with the far tiles, so the waves reach as far as the water is seen, each
 * cell a few pixels across. Its vertices are spread by where the waves move (ProjectedGridCS.hlsl, the warp): a coarse
 * pass measures how far the surface bends between its points on screen, and the rows and each row's columns are placed
 * by the cumulative density, up to WarpMaxDensity times denser than on calm water, which takes fewer. Every row and
 * column stays monotone: one mesh, no seams. The vertices are evaluated once a frame, filtered to the spacing at each
 * one so the waves they carry do not swim as the grid slides over the water; a cell no water can show in (none of the
 * level's cells under it, or the ground above it) is drawn collapsed. Water.hlsl draws them (Tess0.x 6). The water is
 * where Unified Water's coverage has cells at the grid's level (PBRWater::SeaCovers); rivers keep their meshes, and the
 * cells under them are taken out of the grids, the sea's included.
 */
class ProjectedGrid
{
public:
	static constexpr uint32_t MaxLevels = 4;  ///< grids a frame (the sea and three lakes); PBRW_GRID_MAX_LEVELS
	static constexpr uint32_t MaxVertices = 300000;
	static constexpr uint32_t WarpColumns = 96;    ///< the warp's points across a grid's rectangle; PBRW_WARP_NI
	static constexpr uint32_t WarpRows = 54;       ///< and down it; PBRW_WARP_NJ
	static constexpr uint32_t WarpTable = 128;     ///< entries of each warp table; PBRW_WARP_K
	static constexpr float WarpMaxDensity = 3.0f;  ///< the densest the warp makes a point, times calm water's
	static constexpr float WarpBendPixels = 0.5f;  ///< the bend a cell may cut off the waves, on screen
	static constexpr float WarpEase = 0.3f;        ///< the share of this frame in the eased density

	/** @brief One frame's layout inputs. */
	struct FrameParams
	{
		float viewProj[4][4]{};  ///< camera-relative view-projection, unjittered (clip[r] = sum viewProj[r][c] v[c])
		float cameraX = 0.0f;    ///< absolute camera position
		float cameraY = 0.0f;
		float cameraZ = 0.0f;
		float viewportWidth = 0.0f;
		float viewportHeight = 0.0f;
		float cellPixels = 8.0f;   ///< target cell size on screen (pixels)
		float maxDistance = 0.0f;  ///< the farthest a vertex is cast (units)
		float waveBound = 0.0f;    ///< the most the waves move a point of the water, in any direction (units)
	};

	/** @brief A grid built this frame, for the draws (PBRWater GpuData::Proj0-2). */
	struct BuiltLevel
	{
		float z = 0.0f;  ///< absolute level
		uint32_t columns = 0;
		uint32_t rows = 0;
		uint32_t firstVertex = 0;
		uint32_t firstCell = 0;
		float4 range{};  ///< its rectangle: NDC x from, to, y from, to
	};

	/** @brief Compiles the compute shaders and creates the buffers. */
	void Setup();

	/** @brief Compiles the compute shaders (again when the shader cache is cleared). */
	void CompileShaders();

	/** @brief Takes the worldspace's cells (Unified Water's coverage: each cell's still level), or none outside one. */
	void SetCells(const std::shared_ptr<const CellLevels>& cells);

	/** @brief A water mesh at absolute level `z` was drawn in the main view: its level gets a grid from the next frame. */
	void Want(float z, uint32_t frame);

	/** @brief A river's mesh over `centerX/Y` (radius `radius`) at level `z`: its cells leave the grid at that level. */
	void ExcludeRiver(float centerX, float centerY, float radius, float z);

	/** @brief The sea meshes' (or a lake's) texture coordinates as planes over absolute xy, for the level at `z`. */
	void SetTexCoords(float z, const float4& u, const float4& v);
	bool HasTexCoords(float z) const;

	/**
	 * @brief Lays the grids out over the parts of the screen their levels can cover, warps them by the waves and evaluates
	 * their vertices. The PBR Water constants (b7), the frame constants (b12), the water textures and samplers must be
	 * bound to the compute stage.
	 */
	void Build(const FrameParams& params, uint32_t frame);

	/** @brief The slot of the grid built this frame at absolute level `z`, or -1. */
	int SlotOf(float z, uint32_t frame) const;

	/** @brief The grids built this frame. */
	uint32_t BuiltCount(uint32_t frame) const { return builtFrame == frame ? static_cast<uint32_t>(built.size()) : 0; }
	const BuiltLevel& Built(uint32_t slot) const { return built[slot]; }

	/** @brief Draws grid `slot`'s cells with the bound pipeline (Water.hlsl's vertex shader, Tess0.x 6). */
	void DrawCells(uint32_t slot) const;

	/**
	 * @brief The first grid's warp density over its rectangle (PBRWater.hlsli GridDensity): x along a row, y of the row,
	 * each over the mean. With the rectangle (GpuData::Proj2), the spacing the pixels and the vertices agree on (GridSpacing).
	 */
	ID3D11ShaderResourceView* DensitySRV() const { return densityTexture ? densityTexture->srv.get() : nullptr; }
	/** @brief The rectangle of the first grid of the last frame that built one (GpuData::Proj2), zero before any. */
	float4 WarpRange() const { return built.empty() ? float4{} : built[0].range; }

	/** @brief Whether the worldspace has water levels for grids. */
	bool HasCells() const { return cellsSRV != nullptr; }
	float SeaLevel() const { return levels.empty() ? 0.0f : levels[seaIndex].z; }

	/** @brief The cells texture (SeaLevels, t28): each cell's still level, < -1e8 where it has none or a river's. */
	ID3D11ShaderResourceView* CellsSRV() const { return cellsSRV.get(); }

	/** @brief xy the first cell, zw the cells across (PBRWater GpuData::Proj1). */
	float4 CellsMapping() const { return cellsMapping; }

private:
	/** @brief ProjectedGridCS PBRWaterGrid::Level. */
	struct GpuLevel
	{
		float range[4];
		float plane[4];
		uint32_t layout[4];
		uint32_t warp[4];
		float4 texCoordU;
		float4 texCoordV;
	};

	/** @brief A water level of the worldspace: its cells' bounds (absolute units) and what the grid knows of it. */
	struct Level
	{
		float z = 0.0f;
		uint32_t cells = 0;
		float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
		uint32_t wantedFrame = 0;
		bool hasTexCoords = false;
		float4 texCoordU{};
		float4 texCoordV{};
	};

	void CreateBuffers();
	int FindLevel(float z) const;
	winrt::com_ptr<ID3D11ComputeShader> coarseCS, densityCS, warpCS, gridCS, flagCS;
	std::unique_ptr<ConstantBuffer> constants;
	std::unique_ptr<Buffer> levelsBuffer;
	std::unique_ptr<Buffer> vertices;
	std::unique_ptr<Buffer> coarse;     ///< per level, per warp point: its displacement and curl (CoarseCS)
	std::unique_ptr<Buffer> density;    ///< per level, per warp point: its eased density (DensityCS)
	std::unique_ptr<Buffer> warpTable;  ///< per level: the rows' table, then each point row's columns' table (WarpCS)
	std::unique_ptr<Texture2D> densityTexture;
	winrt::com_ptr<ID3D11Buffer> cellIndices;
	winrt::com_ptr<ID3D11UnorderedAccessView> cellIndicesUAV;

	winrt::com_ptr<ID3D11Texture2D> cellsTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> cellsSRV;
	float4 cellsMapping{};
	int32_t cellsMinX = 0, cellsMinY = 0;
	uint32_t cellsWidth = 0, cellsHeight = 0;
	std::vector<Level> levels;
	uint32_t seaIndex = 0;
	std::unordered_set<uint64_t> excluded;  ///< cells taken out for rivers

	std::vector<BuiltLevel> built;
	uint32_t builtFrame = UINT32_MAX;

	mutable std::unordered_map<ID3D11RasterizerState*, winrt::com_ptr<ID3D11RasterizerState>> twoSided;
};
