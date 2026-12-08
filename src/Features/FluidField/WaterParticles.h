#pragma once

#include "ShallowWaterSolver.h"

#include <cstdint>

namespace FluidFieldSim
{
	/**
	 * @brief Parcels of surface water round the camera, on top of the near water level (WaterParticles.hlsli).
	 *
	 * The level's cells are too coarse for ripples a hand across, for a sheet of water over a low rock or for a gap between
	 * two rocks. The particles ride the level's flow and, where it has no water, the bed lattice itself; each frame they
	 * are moved, drawn into two sums and those made into the detail texture the water shader lays on the level's surface.
	 */
	class WaterParticles
	{
	public:
		using NameFn = ShallowWaterSolver::NameFn;
		using CompileFn = ShallowWaterSolver::CompileFn;

		static constexpr std::uint32_t COUNT = 45000;
		/** @brief Detail texels per side, and world units per texel (4.3 cm): 88 m round the camera. */
		static constexpr std::uint32_t DETAIL_RES = 2048;
		static constexpr float DETAIL_TEXEL = 3.0f;

		/** @brief The near level's outputs and placement this frame, and what the particles draw. */
		struct FrameParams
		{
			ID3D11ShaderResourceView* surface = nullptr;
			ID3D11ShaderResourceView* flow = nullptr;
			ID3D11ShaderResourceView* bed = nullptr;    ///< The bed lattice
			ID3D11ShaderResourceView* falls = nullptr;  ///< The falls' landings and brinks (WaterFallCurrent), which seed most particles
			std::uint32_t fallCount = 0;
			ID3D11ShaderResourceView* map = nullptr;  ///< The water map (landscape bed)
			std::uint32_t mapRes = 0;
			float mapSpacing = 0.0f;
			std::int32_t gridMin[2]{};
			std::uint32_t gridRes = 0;
			float cellSize = 0.0f;
			std::uint32_t bedRes = 0;
			float bedSpacing = 0.0f;
			float refZ = 0.0f;
			float gravity = 0.0f;
			float deltaTime = 0.0f;
			float centre[2]{};          ///< World position the detail is centred on (the camera)
			float rippleHeight = 0.0f;  ///< World units a ripple of full strength stands
		};

		/**
		 * @brief Moves and draws the particles; creates its resources and compiles its passes on first use.
		 * @return False when it has no detail texture to show (a resource or shader failed; logged once).
		 */
		bool Update(ID3D11Device* device, ID3D11DeviceContext* context, const FrameParams& params, const NameFn& name, const CompileFn& compile);

		/** @brief Debug: reads the particles and their detail texture back and logs what they hold (the water's DebugProbe). */
		void LogState(ID3D11Device* device, ID3D11DeviceContext* context) const;

		/** @brief Every particle waits to be seeded again (a load, a restart of the water). */
		void Reset() { seeded = false; }
		void ReleaseShaders();
		void Release();

		ID3D11ShaderResourceView* GetDetailSRV() const { return detail[current].srv.get(); }
		/** @brief World position of the detail texture's south-west corner, as last drawn. */
		const float* GetWindowMin() const { return windowMin; }

	private:
		struct Target
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		// Matches Particle in WaterParticles.hlsli
		struct Particle
		{
			float position[2];
			float velocity[2];
			float age;
			float life;
			float strength;
			std::uint32_t seed;
		};
		static_assert(sizeof(Particle) == 32);

		// Matches ParticleCB in WaterParticles.hlsli
		struct alignas(16) Constants
		{
			std::int32_t gridMin[2];
			std::uint32_t gridRes;
			float cellSize;
			std::uint32_t bedRes;
			float bedSpacing;
			float refZ;
			float gravity;
			float windowMin[2];
			float detailTexel;
			std::uint32_t detailRes;
			float deltaTime;
			float rippleHeight;
			std::uint32_t particleCount;
			std::uint32_t fallCount;
			float prevWindowMin[2];
			float time;
			std::uint32_t mapRes;
			float mapSpacing;
			float pad[3];
		};
		static_assert(sizeof(Constants) == 96);

		void CreateResources(ID3D11Device* device, const NameFn& name);
		bool CompileShaders(const CompileFn& compile);
		static Target CreateTarget(ID3D11Device* device, DXGI_FORMAT format, const NameFn& name, const char* label);

		winrt::com_ptr<ID3D11Buffer> particles;
		winrt::com_ptr<ID3D11ShaderResourceView> particleSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> particleUAV;
		winrt::com_ptr<ID3D11Buffer> constants;
		Target rippleSum;  ///< The ripples' heights, summed (fixed point)
		Target coverSum;   ///< The particles' presence, summed
		Target detail[2];  ///< What the water shader reads, and last frame's (the sheets' share carries over)
		std::uint32_t current = 0;
		winrt::com_ptr<ID3D11ComputeShader> moveCS;
		winrt::com_ptr<ID3D11ComputeShader> splatCS;
		winrt::com_ptr<ID3D11ComputeShader> detailCS;
		float windowMin[2]{};
		float prevWindowMin[2]{};
		float time = 0.0f;    ///< Seconds the particles have run, wrapping every hour (the fine grain's clock)
		bool seeded = false;  ///< The particle buffer holds this session's particles
		bool failed = false;
	};
}
