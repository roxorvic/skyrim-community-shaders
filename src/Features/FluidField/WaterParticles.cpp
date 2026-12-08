#include "WaterParticles.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Longest frame the particles are moved by, seconds: a hitch does not throw them through a rock. */
		constexpr float MAX_STEP = 1.0f / 30.0f;
		constexpr std::uint32_t MOVE_GROUP = 64;   // Matches numthreads in WaterParticlesCS and WaterParticleSplatCS
		constexpr std::uint32_t DETAIL_GROUP = 8;  // ...and in WaterParticleDetailCS
		constexpr std::uint32_t GRID_SLOT = 0;     // t0..t2: the near level's surface, flow and bed
		constexpr std::uint32_t OWN_SLOT = 3;      // t3, t4: the particles, or their two sums
		constexpr std::uint32_t MAP_SLOT = 6;      // t6: the water map
		constexpr std::uint32_t EXTRA_SLOT = 5;    // t5: the falls (move pass), last frame's detail (detail pass)
	}

	WaterParticles::Target WaterParticles::CreateTarget(ID3D11Device* device, DXGI_FORMAT format, const NameFn& name, const char* label)
	{
		const D3D11_TEXTURE2D_DESC desc{
			.Width = DETAIL_RES,
			.Height = DETAIL_RES,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = format,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		Target target;
		winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, target.texture.put()));
		winrt::check_hresult(device->CreateShaderResourceView(target.texture.get(), nullptr, target.srv.put()));
		winrt::check_hresult(device->CreateUnorderedAccessView(target.texture.get(), nullptr, target.uav.put()));
		const std::string resourceName = std::string("FluidField::") + label;
		name(target.texture.get(), resourceName.c_str());
		name(target.srv.get(), (resourceName + " SRV").c_str());
		name(target.uav.get(), (resourceName + " UAV").c_str());
		return target;
	}

	void WaterParticles::CreateResources(ID3D11Device* device, const NameFn& name)
	{
		const D3D11_BUFFER_DESC particleDesc{
			.ByteWidth = sizeof(Particle) * COUNT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(Particle)
		};
		winrt::check_hresult(device->CreateBuffer(&particleDesc, nullptr, particles.put()));
		winrt::check_hresult(device->CreateShaderResourceView(particles.get(), nullptr, particleSRV.put()));
		winrt::check_hresult(device->CreateUnorderedAccessView(particles.get(), nullptr, particleUAV.put()));
		name(particles.get(), "FluidField::WaterParticles");

		const D3D11_BUFFER_DESC constantDesc{
			.ByteWidth = sizeof(Constants),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
			.MiscFlags = 0,
			.StructureByteStride = 0
		};
		winrt::check_hresult(device->CreateBuffer(&constantDesc, nullptr, constants.put()));
		name(constants.get(), "FluidField::WaterParticleConstants");

		rippleSum = CreateTarget(device, DXGI_FORMAT_R32_SINT, name, "WaterParticleRippleSum");
		coverSum = CreateTarget(device, DXGI_FORMAT_R32_SINT, name, "WaterParticleCoverSum");
		detail[0] = CreateTarget(device, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "WaterDetail0");
		detail[1] = CreateTarget(device, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "WaterDetail1");
		seeded = false;
	}

	bool WaterParticles::CompileShaders(const CompileFn& compile)
	{
		const std::pair<winrt::com_ptr<ID3D11ComputeShader>*, const wchar_t*> shaders[] = {
			{ &moveCS, L"WaterParticlesCS.hlsl" },
			{ &splatCS, L"WaterParticleSplatCS.hlsl" },
			{ &detailCS, L"WaterParticleDetailCS.hlsl" },
		};
		for (auto& [program, fileName] : shaders) {
			if (auto shader = compile(fileName))
				program->attach(shader);
		}
		return moveCS && splatCS && detailCS;
	}

	void WaterParticles::ReleaseShaders()
	{
		moveCS = nullptr;
		splatCS = nullptr;
		detailCS = nullptr;
		failed = false;
	}

	void WaterParticles::Release()
	{
		ReleaseShaders();
		particles = nullptr;
		particleSRV = nullptr;
		particleUAV = nullptr;
		constants = nullptr;
		rippleSum = {};
		coverSum = {};
		detail[0] = {};
		detail[1] = {};
		seeded = false;
	}

	void WaterParticles::LogState(ID3D11Device* device, ID3D11DeviceContext* context) const
	{
		if (!particles || !detail[current].texture) {
			logger::info("[Fluid Field] Probe particles: no resources (failed {})", failed);
			return;
		}
		// The particles
		D3D11_BUFFER_DESC bufferDesc{};
		particles->GetDesc(&bufferDesc);
		bufferDesc.Usage = D3D11_USAGE_STAGING;
		bufferDesc.BindFlags = 0;
		bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		bufferDesc.MiscFlags = 0;
		winrt::com_ptr<ID3D11Buffer> bufferCopy;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(device->CreateBuffer(&bufferDesc, nullptr, bufferCopy.put()))) {
			context->CopyResource(bufferCopy.get(), particles.get());
			if (SUCCEEDED(context->Map(bufferCopy.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				const auto* all = static_cast<const Particle*>(mapped.pData);
				std::uint32_t alive = 0, inWindow = 0;
				double speed = 0.0;
				const float size = DETAIL_TEXEL * static_cast<float>(DETAIL_RES);
				for (std::uint32_t i = 0; i < COUNT; i++) {
					if (!(all[i].age < all[i].life))
						continue;
					alive++;
					speed += std::hypot(all[i].velocity[0], all[i].velocity[1]);
					inWindow += all[i].position[0] >= windowMin[0] && all[i].position[0] < windowMin[0] + size && all[i].position[1] >= windowMin[1] &&
					            all[i].position[1] < windowMin[1] + size;
				}
				logger::info("[Fluid Field] Probe particles: {} of {} alive, {} of them in the window, mean speed {:.1f} units/s; particle 0: at ({:.0f}, {:.0f}), age {:.2f} of {:.2f}, strength {:.2f}, seed {}",
					alive, COUNT, inWindow, alive ? speed / alive : 0.0, all[0].position[0], all[0].position[1], all[0].age, all[0].life, all[0].strength, all[0].seed);
				context->Unmap(bufferCopy.get(), 0);
			}
		}
		// Their detail texture: half floats (ripple, sheet share, sheet level, sheet depth)
		D3D11_TEXTURE2D_DESC textureDesc{};
		detail[current].texture->GetDesc(&textureDesc);
		textureDesc.Usage = D3D11_USAGE_STAGING;
		textureDesc.BindFlags = 0;
		textureDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		winrt::com_ptr<ID3D11Texture2D> textureCopy;
		if (SUCCEEDED(device->CreateTexture2D(&textureDesc, nullptr, textureCopy.put()))) {
			context->CopyResource(textureCopy.get(), detail[current].texture.get());
			if (SUCCEEDED(context->Map(textureCopy.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				const auto half = [](std::uint16_t h) {
					const int exponent = (h >> 10) & 0x1F;
					const float mantissa = static_cast<float>(h & 0x3FF) / 1024.0f;
					const float value = exponent == 0 ? std::ldexp(mantissa, -14) : std::ldexp(1.0f + mantissa, exponent - 15);
					return (h & 0x8000) ? -value : value;
				};
				std::uint32_t rippled = 0, sheets = 0;
				float most = 0.0f;
				for (std::uint32_t y = 0; y < DETAIL_RES; y++) {
					const auto* row = reinterpret_cast<const std::uint16_t*>(static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch);
					for (std::uint32_t x = 0; x < DETAIL_RES; x++) {
						const float ripple = half(row[x * 4]);
						rippled += std::abs(ripple) > 0.01f;
						sheets += half(row[x * 4 + 1]) > 0.5f;
						most = std::max(most, std::abs(ripple));
					}
				}
				logger::info("[Fluid Field] Probe particle detail: window from ({:.0f}, {:.0f}), {} of {} texels with a ripple over 0.01 units, the highest {:.2f}; {} texels of sheet", windowMin[0],
					windowMin[1], rippled, DETAIL_RES * DETAIL_RES, most, sheets);
				context->Unmap(textureCopy.get(), 0);
			}
		}
	}

	bool WaterParticles::Update(ID3D11Device* device, ID3D11DeviceContext* context, const FrameParams& params, const NameFn& name, const CompileFn& compile)
	{
		if (failed)
			return false;
		try {
			if (!particles)
				CreateResources(device, name);
		} catch (const winrt::hresult_error& e) {
			logger::error("[Fluid Field] Failed to create the water particles' GPU resources: {}", winrt::to_string(e.message()));
			Release();
			failed = true;
			return false;
		}
		if (!moveCS && !CompileShaders(compile)) {
			logger::error("[Fluid Field] The water particles' compute shaders failed to compile; the particles stay off");
			ReleaseShaders();
			failed = true;
			return false;
		}

		if (!seeded) {
			// All waiting, each with its own random state
			std::vector<Particle> initial(COUNT);
			for (std::uint32_t i = 0; i < COUNT; i++)
				initial[i].seed = i * 2654435761u + 1u;
			context->UpdateSubresource(particles.get(), 0, nullptr, initial.data(), 0, 0);
			const float none[4] = {};
			context->ClearUnorderedAccessViewFloat(detail[0].uav.get(), none);
			context->ClearUnorderedAccessViewFloat(detail[1].uav.get(), none);
			seeded = true;
		}
		time = std::fmod(time + std::min(params.deltaTime, MAX_STEP), 3600.0f);
		prevWindowMin[0] = windowMin[0];
		prevWindowMin[1] = windowMin[1];
		current ^= 1;

		// The detail follows the camera in whole texels, so a ripple never swims as the window moves
		for (int axis = 0; axis < 2; axis++)
			windowMin[axis] = (std::floor(params.centre[axis] / DETAIL_TEXEL) - static_cast<float>(DETAIL_RES / 2)) * DETAIL_TEXEL;

		const Constants data{
			.gridMin = { params.gridMin[0], params.gridMin[1] },
			.gridRes = params.gridRes,
			.cellSize = params.cellSize,
			.bedRes = params.bedRes,
			.bedSpacing = params.bedSpacing,
			.refZ = params.refZ,
			.gravity = params.gravity,
			.windowMin = { windowMin[0], windowMin[1] },
			.detailTexel = DETAIL_TEXEL,
			.detailRes = DETAIL_RES,
			.deltaTime = std::min(params.deltaTime, MAX_STEP),
			.rippleHeight = params.rippleHeight,
			.particleCount = COUNT,
			.fallCount = params.falls ? params.fallCount : 0u,
			.prevWindowMin = { prevWindowMin[0], prevWindowMin[1] },
			.time = time,
			.mapRes = params.map ? params.mapRes : 0u,
			.mapSpacing = params.mapSpacing,
			.pad = {}
		};
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, &data, sizeof(data));
			context->Unmap(constants.get(), 0);
		}

		ID3D11Buffer* cb = constants.get();
		context->CSSetConstantBuffers(0, 1, &cb);
		ID3D11ShaderResourceView* grid[] = { params.surface, params.flow, params.bed };
		context->CSSetShaderResources(GRID_SLOT, 3, grid);
		context->CSSetShaderResources(MAP_SLOT, 1, &params.map);
		ID3D11UnorderedAccessView* noUAVs[2] = {};
		const std::uint32_t moveGroups = (COUNT + MOVE_GROUP - 1) / MOVE_GROUP;

		// Move
		context->CSSetShaderResources(EXTRA_SLOT, 1, &params.falls);
		ID3D11UnorderedAccessView* moveUAVs[] = { particleUAV.get(), nullptr };
		context->CSSetUnorderedAccessViews(0, 2, moveUAVs, nullptr);
		context->CSSetShader(moveCS.get(), nullptr, 0);
		context->Dispatch(moveGroups, 1, 1);
		context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);

		// Draw into the sums
		const std::uint32_t zero[4] = {};
		context->ClearUnorderedAccessViewUint(rippleSum.uav.get(), zero);
		context->ClearUnorderedAccessViewUint(coverSum.uav.get(), zero);
		ID3D11ShaderResourceView* splatSRVs[] = { particleSRV.get(), nullptr };
		context->CSSetShaderResources(OWN_SLOT, 2, splatSRVs);
		ID3D11UnorderedAccessView* sumUAVs[] = { rippleSum.uav.get(), coverSum.uav.get() };
		context->CSSetUnorderedAccessViews(0, 2, sumUAVs, nullptr);
		context->CSSetShader(splatCS.get(), nullptr, 0);
		context->Dispatch(moveGroups, 1, 1);
		context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);

		// The detail texture, from the sums and last frame's
		ID3D11ShaderResourceView* sumSRVs[] = { rippleSum.srv.get(), coverSum.srv.get(), detail[current ^ 1].srv.get() };
		context->CSSetShaderResources(OWN_SLOT, 3, sumSRVs);
		ID3D11UnorderedAccessView* detailUAVs[] = { detail[current].uav.get(), nullptr };
		context->CSSetUnorderedAccessViews(0, 2, detailUAVs, nullptr);
		context->CSSetShader(detailCS.get(), nullptr, 0);
		context->Dispatch(DETAIL_RES / DETAIL_GROUP, DETAIL_RES / DETAIL_GROUP, 1);

		context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
		ID3D11ShaderResourceView* noOwn[3] = {};
		context->CSSetShaderResources(OWN_SLOT, 3, noOwn);
		ID3D11ShaderResourceView* noGrid[3] = {};
		context->CSSetShaderResources(GRID_SLOT, 3, noGrid);
		ID3D11ShaderResourceView* noMap = nullptr;
		context->CSSetShaderResources(MAP_SLOT, 1, &noMap);
		context->CSSetShader(nullptr, nullptr, 0);
		return true;
	}
}
