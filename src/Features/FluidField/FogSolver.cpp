#include "FogSolver.h"

#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstring>
#include <string>

namespace FluidFieldSim
{
	FogSolver::Layer FogSolver::CreateLayer(ID3D11Device* device, std::uint32_t resolution, std::uint32_t slices, DXGI_FORMAT format, const NameFn& name, const char* label)
	{
		Layer layer;
		const D3D11_TEXTURE2D_DESC desc{ .Width = resolution, .Height = resolution, .MipLevels = 1, .ArraySize = slices, .Format = format, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
		winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, layer.texture.put()));
		winrt::check_hresult(device->CreateShaderResourceView(layer.texture.get(), nullptr, layer.srv.put()));
		winrt::check_hresult(device->CreateUnorderedAccessView(layer.texture.get(), nullptr, layer.uav.put()));
		if (name) {
			const std::string base = std::string("FluidField::Fog ") + label;
			name(layer.texture.get(), base.c_str());
			name(layer.srv.get(), (base + " SRV").c_str());
			name(layer.uav.get(), (base + " UAV").c_str());
		}
		return layer;
	}

	FogSolver::Buffer FogSolver::CreateMoverBuffer(ID3D11Device* device, const NameFn& name, const char* label)
	{
		Buffer out;
		const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(Mover) * MAX_MOVERS, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = sizeof(Mover) };
		winrt::check_hresult(device->CreateBuffer(&desc, nullptr, out.buffer.put()));
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_UNKNOWN;
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = MAX_MOVERS;
		winrt::check_hresult(device->CreateShaderResourceView(out.buffer.get(), &view, out.srv.put()));
		if (name)
			name(out.buffer.get(), (std::string("FluidField::Fog ") + label).c_str());
		return out;
	}

	void FogSolver::CreateResources(ID3D11Device* device, std::uint32_t a_resolution, const NameFn& name)
	{
		ReleaseResources();
		bed = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R32G32B32A32_FLOAT, name, "Bed");
		drift = CreateLayer(device, DRIFT_TEXELS, 1, DXGI_FORMAT_R32_FLOAT, name, "Drift");
		swirl[0] = CreateLayer(device, SWIRL_CELLS, 1, DXGI_FORMAT_R16G16_FLOAT, name, "Swirl A");
		swirl[1] = CreateLayer(device, SWIRL_CELLS, 1, DXGI_FORMAT_R16G16_FLOAT, name, "Swirl B");
		pressure[0] = CreateLayer(device, SWIRL_CELLS, 1, DXGI_FORMAT_R32_FLOAT, name, "Pressure A");
		pressure[1] = CreateLayer(device, SWIRL_CELLS, 1, DXGI_FORMAT_R32_FLOAT, name, "Pressure B");
		carry[0] = CreateLayer(device, CARRY_TEXELS, 1, DXGI_FORMAT_R16G16_FLOAT, name, "Carry A");
		carry[1] = CreateLayer(device, CARRY_TEXELS, 1, DXGI_FORMAT_R16G16_FLOAT, name, "Carry B");
		drawFloor = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R32G32_FLOAT, name, "Draw Floor");
		targets = CreateLayer(device, a_resolution, 1, DXGI_FORMAT_R32_UINT, name, "Targets");  // 5c4: the shelter in bits 16-23
		depth = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R32_FLOAT, name, "Depth");
		column = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "Column");
		flux[0] = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "Flux A");
		flux[1] = CreateLayer(device, a_resolution, LEVELS, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "Flux B");
		force = CreateLayer(device, a_resolution, LEVELS * 3, DXGI_FORMAT_R32_SINT, name, "Force");
		contactLow = CreateLayer(device, CONTACT_RESOLUTION, 1, DXGI_FORMAT_R32_UINT, name, "Contact Low");
		contactHigh = CreateLayer(device, CONTACT_RESOLUTION, 1, DXGI_FORMAT_R32_UINT, name, "Contact High");
		pushers = CreateMoverBuffer(device, name, "Pushers");
		contacts = CreateMoverBuffer(device, name, "Contacts");
		const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(Constants), .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, .MiscFlags = 0, .StructureByteStride = 0 };
		winrt::check_hresult(device->CreateBuffer(&desc, nullptr, constants.put()));
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		winrt::check_hresult(device->CreateSamplerState(&samplerDesc, sampler.put()));
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		winrt::check_hresult(device->CreateSamplerState(&samplerDesc, wrapSampler.put()));
		resolution = a_resolution;
		seeded = false;
	}

	bool FogSolver::CompileShaders(const CompileFn& compile)
	{
		bedCS.attach(compile(L"FogBedCS.hlsl"));
		targetsCS.attach(compile(L"FogTargetsCS.hlsl"));
		splatCS.attach(compile(L"FogSplatCS.hlsl"));
		driftCS.attach(compile(L"FogDriftCS.hlsl"));
		swirlCS.attach(compile(L"FogSwirlCS.hlsl"));
		pressureCS.attach(compile(L"FogPressureCS.hlsl"));
		projectCS.attach(compile(L"FogProjectCS.hlsl"));
		carryCS.attach(compile(L"FogCarryCS.hlsl"));
		inputsCS.attach(compile(L"FogInputsCS.hlsl"));
		fluxCS.attach(compile(L"FogFluxCS.hlsl"));
		depthCS.attach(compile(L"FogDepthCS.hlsl"));
		contactCS.attach(compile(L"FogContactCS.hlsl"));
		if (HasShaders())
			return true;
		ReleaseShaders();
		return false;
	}

	void FogSolver::ReleaseShaders()
	{
		bedCS = targetsCS = splatCS = driftCS = swirlCS = pressureCS = projectCS = carryCS = inputsCS = fluxCS = depthCS = contactCS = nullptr;
	}

	void FogSolver::ReleaseResources()
	{
		bed = drift = drawFloor = targets = depth = column = force = contactLow = contactHigh = flux[0] = flux[1] = {};
		swirl[0] = swirl[1] = pressure[0] = pressure[1] = carry[0] = carry[1] = {};
		pushers = contacts = {};
		constants = nullptr;
		sampler = wrapSampler = nullptr;
		resolution = 0;
	}

	void FogSolver::BeginStep(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer, const FogGround& ground, const FogMovers& movers, Part a_part)
	{
		if (!seeded) {
			driftAge = DRIFT_INTERVAL;
			// Forces start at zero; afterwards each step's inputs clear what they read
			const UINT zero[4] = {};
			context->ClearUnorderedAccessViewUint(force.uav.get(), zero);
			// The stir's passes read neighbours and last step's results: none may start as garbage
			ClearStir(context);
			stirIdle = STIR_SLEEP_SECONDS;
		}
		const auto upload = [&](Buffer& a_buffer, std::span<const Mover> a_movers) {
			const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(a_movers.size(), MAX_MOVERS));
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (count > 0 && SUCCEEDED(context->Map(a_buffer.buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, a_movers.data(), count * sizeof(Mover));
				context->Unmap(a_buffer.buffer.get(), 0);
				return count;
			}
			return 0u;
		};
		pusherCount = upload(pushers, movers.pushers);
		contactCount = upload(contacts, movers.contacts);

		// 9d: the stir runs while a pusher reaches its window (FogSplatCS's footprint), then until its fields have decayed
		const std::int32_t middle = static_cast<std::int32_t>(resolution / 2) - static_cast<std::int32_t>(SWIRL_CELLS / 2);
		const float windowLo[2] = { static_cast<float>(grid.gridMin[0] + middle) * grid.cellSize, static_cast<float>(grid.gridMin[1] + middle) * grid.cellSize };
		const float windowSize = SWIRL_CELLS * grid.cellSize;
		const bool touched = std::ranges::any_of(movers.pushers.first(pusherCount), [&](const Mover& m) {
			const float reach = 2.5f * std::max(m.radius, 1.5f * grid.cellSize);
			return std::max(m.from[0], m.to[0]) + reach > windowLo[0] && std::min(m.from[0], m.to[0]) - reach < windowLo[0] + windowSize &&
			       std::max(m.from[1], m.to[1]) + reach > windowLo[1] && std::min(m.from[1], m.to[1]) - reach < windowLo[1] + windowSize;
		});
		const bool wasAwake = stirIdle < STIR_SLEEP_SECONDS;
		stirIdle = touched ? 0.0f : stirIdle + (a_part == Part::Flow ? 0.0f : grid.deltaTime);
		if (wasAwake && stirIdle >= STIR_SLEEP_SECONDS)
			ClearStir(context);

		Constants c{};
		c.gridMin[0] = grid.gridMin[0];
		c.gridMin[1] = grid.gridMin[1];
		// Unseeded, every cell is new: the previous window lies far away
		c.prevGridMin[0] = seeded ? prevGridMin[0] : INT_MIN / 2;
		c.prevGridMin[1] = seeded ? prevGridMin[1] : INT_MIN / 2;
		c.cellSize = grid.cellSize;
		c.deltaTime = grid.deltaTime;
		c.resolution = resolution;
		c.gravity = layer.gravity;
		c.groundThickness = layer.groundThickness;
		c.poolDepth = layer.poolDepth;
		c.sourceRate = layer.sourceRate;
		c.evaporateRate = layer.evaporateRate;
		c.fluxDamping = layer.fluxDamping;
		c.windX = layer.wind[0];
		c.windY = layer.wind[1];
		c.windPhase = layer.windPhase;
		c.storminess = layer.storminess;
		c.fogginess = layer.fogginess;
		c.weatherFog = layer.weatherFog;
		c.snowShare = layer.snowShare;
		c.windStrip = layer.windStrip;
		c.sunDry = layer.sunDry;
		c.hasSunLight = layer.sunLight ? 1u : 0u;
		c.hasFlow = ground.flow ? 1 : 0;
		c.waterForms = layer.waterForms ? 1 : 0;
		std::copy_n(ground.flowUV, 4, c.flowUV);
		c.drift = layer.drift;
		c.time = layer.time;
		c.rain = layer.rain;
		std::memcpy(c.occlusionViewProj, layer.occlusionViewProj, sizeof(c.occlusionViewProj));
		std::memcpy(c.eye, layer.eye, sizeof(c.eye));
		c.hasOcclusion = layer.occlusion ? 1 : 0;
		std::memcpy(c.slots, ground.slots.data(), sizeof(c.slots));
		std::ranges::copy(ground.slotYouth, c.slotYouth);
		std::ranges::copy(ground.landYouth, c.landYouth);
		c.anyYoung = ground.anyYoung ? 1u : 0u;
		// 6a: w flags a slot changed since last step (an upload, a reassignment); the beds over it are rebuilt
		for (std::size_t i = 0; i < 256; i++)
			c.slots[i * 4 + 3] = std::equal(&ground.slots[i * 4], &ground.slots[i * 4 + 4], &lastSlots[i * 4]) ? 0 : 1;
		// 5k4: the wind's exposure (FogTargetsCS) follows its direction: every cell rebaked when it turns by over WIND_TURN
		const bool windy = layer.wind[0] != 0.0f || layer.wind[1] != 0.0f;
		const float windAngle = windy ? std::atan2(layer.wind[1], layer.wind[0]) : 0.0f;
		const bool windTurned = windy != lastWindy || (windy && std::abs(std::remainder(windAngle - lastWindAngle, 6.2831853f)) > WIND_TURN);
		if (windTurned) {
			lastWindy = windy;
			lastWindAngle = windAngle;
		}
		c.bedAll = !seeded || grid.cellSize != lastCellSize || ground.tileMin[0] != lastTileMin[0] || ground.tileMin[1] != lastTileMin[1] ||
		                   ground.landCell[0] != lastLandCell[0] || ground.landCell[1] != lastLandCell[1] || ground.landVersion != lastLandVersion || ground.land != lastLand || layer.snowShare != lastSnowShare ||
		                   ground.flow != lastFlow || layer.waterForms != lastWaterForms ?
		               1u :
		               0u;
		c.targetsAll = c.bedAll || windTurned ? 1u : 0u;
		bedDue = c.bedAll || !std::ranges::equal(ground.slots, lastSlots) || grid.gridMin[0] != prevGridMin[0] || grid.gridMin[1] != prevGridMin[1];
		targetsDue = bedDue || windTurned;
		lastSlots = ground.slots;
		std::copy_n(ground.tileMin, 2, lastTileMin);
		std::copy_n(ground.landCell, 2, lastLandCell);
		lastLandVersion = ground.landVersion;
		lastLand = ground.land;
		lastSnowShare = layer.snowShare;
		lastFlow = ground.flow;
		lastWaterForms = layer.waterForms;
		lastCellSize = grid.cellSize;
		c.tileMin[0] = ground.tileMin[0];
		c.tileMin[1] = ground.tileMin[1];
		c.landCell[0] = ground.landCell[0];
		c.landCell[1] = ground.landCell[1];
		c.hasLand = ground.land ? 1 : 0;
		c.moverCount = pusherCount;
		c.contactCount = contactCount;
		c.contactCell = CONTACT_CELL;
		c.contactMin[0] = movers.contactMin[0];
		c.contactMin[1] = movers.contactMin[1];
		c.contactResolution = CONTACT_RESOLUTION;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, &c, sizeof(c));
			context->Unmap(constants.get(), 0);
		}
		ID3D11Buffer* cb = constants.get();
		context->CSSetConstantBuffers(0, 1, &cb);
		ID3D11SamplerState* samplers[] = { sampler.get(), wrapSampler.get() };
		context->CSSetSamplers(0, 2, samplers);
		stepConstants = c;
		if (!seeded)
			for (auto& part : partPrev)
				std::copy_n(c.prevGridMin, 2, part);
		prevGridMin[0] = grid.gridMin[0];
		prevGridMin[1] = grid.gridMin[1];
		seeded = true;
	}

	void FogSolver::UsePart(ID3D11DeviceContext* context, const StepParams& grid, Part a_part)
	{
		auto& last = partPrev[a_part == Part::Stir ? 0 : 1];
		if (!std::equal(last, last + 2, stepConstants.prevGridMin)) {
			std::copy_n(last, 2, stepConstants.prevGridMin);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(context->Map(constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, &stepConstants, sizeof(stepConstants));
				context->Unmap(constants.get(), 0);
			}
		}
		std::copy_n(grid.gridMin, 2, last);
	}

	void FogSolver::ClearForce(ID3D11DeviceContext* context)
	{
		const UINT zero[4] = {};
		if (pusherCount > 0)
			context->ClearUnorderedAccessViewUint(force.uav.get(), zero);
	}

	void FogSolver::Dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, std::span<ID3D11ShaderResourceView* const> srvs, std::span<ID3D11UnorderedAccessView* const> uavs, std::uint32_t a_groupsX, std::uint32_t a_slices)
	{
		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		context->CSSetShader(shader, nullptr, 0);
		const UINT groups = (resolution + 7) / 8;
		if (a_groupsX == 0)
			context->Dispatch(groups, groups, a_slices);
		else
			context->Dispatch(a_groupsX, 1, 1);
		// Unbound, so the next pass can read what this one wrote
		ID3D11ShaderResourceView* nullSRVs[8] = {};
		ID3D11UnorderedAccessView* nullUAVs[4] = {};
		assert(srvs.size() <= std::size(nullSRVs) && uavs.size() <= std::size(nullUAVs));
		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), nullSRVs);
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), nullUAVs, nullptr);
	}

	void FogSolver::Bed(ID3D11DeviceContext* context, const FogGround& ground)
	{
		ID3D11ShaderResourceView* srvs[] = { ground.tiles, ground.land, ground.flow };
		ID3D11UnorderedAccessView* uavs[] = { bed.uav.get(), drawFloor.uav.get() };
		Dispatch(context, bedCS.get(), srvs, uavs, 0, 1);
	}

	void FogSolver::Targets(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { bed.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { targets.uav.get() };
		Dispatch(context, targetsCS.get(), srvs, uavs, 0, 1);
	}

	void FogSolver::Splat(ID3D11DeviceContext* context)
	{
		if (pusherCount == 0)
			return;
		ID3D11ShaderResourceView* srvs[] = { pushers.srv.get(), bed.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { force.uav.get() };
		Dispatch(context, splatCS.get(), srvs, uavs, pusherCount * 64, 1);  // 5e4: FogSplatCS's SUB_TILES a mover
	}

	void FogSolver::Drift(ID3D11DeviceContext* context, const StepParams& grid, const FogLayerParams& layer)
	{
		if (layer.drift <= 0.0f)
			return;
		// FogCommon.hlsli DriftMin: a scroll brings in texels that hold the far side's drift
		const std::int32_t windowMin[2] = { grid.gridMin[0] >> 2, grid.gridMin[1] >> 2 };
		if (++driftAge < DRIFT_INTERVAL && windowMin[0] == driftMin[0] && windowMin[1] == driftMin[1])
			return;
		driftAge = 0;
		driftMin[0] = windowMin[0];
		driftMin[1] = windowMin[1];
		ID3D11ShaderResourceView* srvs[] = { bed.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { drift.uav.get() };
		Dispatch(context, driftCS.get(), srvs, uavs, (DRIFT_TEXELS / 8) * (DRIFT_TEXELS / 8), 1);
	}

	void FogSolver::ClearStir(ID3D11DeviceContext* context)
	{
		const float none[4] = {};
		for (auto* stirLayer : { &swirl[0], &swirl[1], &pressure[0], &pressure[1], &carry[0], &carry[1] })
			context->ClearUnorderedAccessViewFloat(stirLayer->uav.get(), none);
	}

	void FogSolver::Swirl(ID3D11DeviceContext* context)
	{
		if (stirIdle >= STIR_SLEEP_SECONDS)
			return;
		constexpr std::uint32_t groups = (SWIRL_CELLS / 8) * (SWIRL_CELLS / 8);
		{
			ID3D11ShaderResourceView* srvs[] = { bed.srv.get(), swirl[0].srv.get(), force.srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { swirl[1].uav.get() };
			Dispatch(context, swirlCS.get(), srvs, uavs, groups, 1);
		}
		// An even count leaves the result in pressure[0], the next step's warm start
		static_assert(PRESSURE_ITERATIONS % 2 == 0);
		for (std::uint32_t i = 0; i < PRESSURE_ITERATIONS; i++) {
			ID3D11ShaderResourceView* srvs[] = { bed.srv.get(), swirl[1].srv.get(), pressure[i & 1].srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { pressure[(i + 1) & 1].uav.get() };
			Dispatch(context, pressureCS.get(), srvs, uavs, groups, 1);
		}
		ID3D11ShaderResourceView* srvs[] = { bed.srv.get(), swirl[1].srv.get(), pressure[0].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { swirl[0].uav.get() };
		Dispatch(context, projectCS.get(), srvs, uavs, groups, 1);
	}

	void FogSolver::Carry(ID3D11DeviceContext* context)
	{
		if (stirIdle >= STIR_SLEEP_SECONDS)
			return;
		ID3D11ShaderResourceView* srvs[] = { swirl[0].srv.get(), carry[carryCurrent].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { carry[carryCurrent ^ 1].uav.get() };
		Dispatch(context, carryCS.get(), srvs, uavs, (CARRY_TEXELS / 8) * (CARRY_TEXELS / 8), 1);
		carryCurrent ^= 1;
	}

	void FogSolver::Inputs(ID3D11DeviceContext* context, const FogLayerParams& layer)
	{
		ID3D11ShaderResourceView* srvs[] = { bed.srv.get(), flux[0].srv.get(), layer.occlusion, drift.srv.get(), targets.srv.get(), layer.sunLight };
		ID3D11UnorderedAccessView* uavs[] = { depth.uav.get(), flux[1].uav.get(), force.uav.get() };
		Dispatch(context, inputsCS.get(), srvs, uavs, 0, LEVELS);
	}

	void FogSolver::Flux(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { bed.srv.get(), depth.srv.get(), flux[1].srv.get(), targets.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { flux[0].uav.get() };
		Dispatch(context, fluxCS.get(), srvs, uavs, 0, LEVELS);
	}

	void FogSolver::Depth(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { flux[0].srv.get(), bed.srv.get(), targets.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { depth.uav.get(), column.uav.get() };
		Dispatch(context, depthCS.get(), srvs, uavs, 0, LEVELS);
	}

	void FogSolver::Contact(ID3D11DeviceContext* context)
	{
		const UINT highest[4] = { UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX }, zero[4] = {};
		context->ClearUnorderedAccessViewUint(contactLow.uav.get(), highest);
		context->ClearUnorderedAccessViewUint(contactHigh.uav.get(), zero);
		if (contactCount == 0)
			return;
		ID3D11ShaderResourceView* srvs[] = { contacts.srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { contactLow.uav.get(), contactHigh.uav.get() };
		Dispatch(context, contactCS.get(), srvs, uavs, contactCount, 1);
	}

	void FogSolver::EndStep(ID3D11DeviceContext* context)
	{
		ID3D11Buffer* nullCB = nullptr;
		ID3D11SamplerState* nullSamplers[2] = {};
		context->CSSetConstantBuffers(0, 1, &nullCB);
		context->CSSetSamplers(0, 2, nullSamplers);
		context->CSSetShader(nullptr, nullptr, 0);
	}
}
