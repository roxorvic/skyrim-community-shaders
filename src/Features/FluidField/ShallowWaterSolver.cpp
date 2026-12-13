#include "ShallowWaterSolver.h"

#include "WaterMapBuilder.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <d3dcompiler.h>
#include <random>
#include <string>
#include <vector>

namespace FluidFieldSim
{
	namespace
	{
		constexpr std::uint32_t GROUP_SIZE = 8;  // FLUIDFIELD_GROUP_SIZE in Common.hlsli
		constexpr std::uint32_t MAX_SRVS = 4;    // t0..t3; the map sits at t4, fine detail at t5, the flowmap at t6
		constexpr std::uint32_t MAP_SLOT = 4;
		constexpr std::uint32_t BOUND_SRVS = 25;         // Slots t0..t24, up to the film links
		constexpr std::uint32_t NOISE_SLOT = 9;          // The slow-water noise's two tiles (t9, t10), read by the output pass
		constexpr std::uint32_t FALL_CURRENT_SLOT = 11;  // The falls' landings and brinks, read by the forces and output passes
		constexpr std::uint32_t FOAM_SLOT = 7;           // The foam pass reads last step's foam here
		constexpr std::uint32_t MAX_UAVS = 3;
		constexpr std::uint32_t REACH_SLOT = 12;     // PlaneMap, Reaches, ReachState (t12..t14), FluidField/Reach.hlsli
		constexpr std::uint32_t STATION_SLOT = 16;   // Stations
		constexpr std::uint32_t NEST_FLOW_SLOT = 8;  // The far level's flow and surface, the near sponge's target (Forces)
		constexpr std::uint32_t NEST_SURFACE_SLOT = 15;
		constexpr std::uint32_t FALL_SUM_SLOT = 18;  // The falls' foot sums, WaterFallSumsCS's output
		constexpr std::uint32_t FALL_SUM_UAV = 3;
		constexpr std::uint32_t BED_BAKE_SLOT = 19;     // WaterBedBakeCS's output, read by Forces and Velocity
		constexpr std::uint32_t FALL_LINK_SLOT = 20;    // FALL_EXACT: the falls' links, read by FallSums and Forces
		constexpr std::uint32_t FALL_POURED_SLOT = 21;  // FALL_EXACT: the counters the landings pour
		constexpr std::uint32_t FALL_COUNTER_UAV = 3;   // FALL_EXACT: the counters Forces adds to
		constexpr std::uint32_t FALL_TAKEN_SLOT = 22;   // FALL_BANK: what Forces' landings pour from this level's bank
		constexpr std::uint32_t FALL_BANK_UAV = 4;      // FALL_BANK: the other level's bank, which Forces' brinks add to
		constexpr std::uint32_t BRINK_RIM_SLOT = 23;    // BRINK_RIM: the bake's rim brinks, read by Forces
		constexpr std::uint32_t FILM_LINK_SLOT = 24;    // FILM_SOAK: last sub-step's link distances, read by Forces
		constexpr std::uint32_t FILM_LINK_UAV = 5;      // FILM_SOAK: this sub-step's, written by Forces
		constexpr std::uint32_t RESTRICT_BED_SLOT = 4;  // WaterRestrictCS: the two levels' cell maps (beds), t4 and t5
		constexpr std::uint32_t FALL_SUM_STRIDE = ShallowWaterSolver::FALL_EXACT ? sizeof(std::uint32_t) : 2 * sizeof(float);
		constexpr std::uint32_t FALL_SUM_COUNT = (ShallowWaterSolver::FALL_EXACT ? 4 + (ShallowWaterSolver::LEVEL_WATCH ? ShallowWaterSolver::LEVEL_BINS : 0) : 1) * ShallowWaterSolver::MAX_FALL_CURRENTS;
		// Private data on a compute shader: the SRV slots it declares (bit per slot, t0..t63)
		constexpr GUID DECLARED_SRVS = { 0x5c1e7a42, 0x93d1, 0x4b6e, { 0x8f, 0x20, 0x6a, 0x3d, 0x51, 0xc9, 0x07, 0xe4 } };
		constexpr auto NULL_SRV_LOG_PERIOD = std::chrono::seconds(10);
		std::uint64_t nullSRVDispatches = 0;
		std::chrono::steady_clock::time_point nullSRVLogged{};

		/** @brief Counts a dispatch with a declared SRV slot left null (it reads 0 without any error), logged at most every NULL_SRV_LOG_PERIOD. */
		void ReportNullSRVs(ID3D11DeviceContext* context, ID3D11ComputeShader* shader)
		{
			std::uint64_t declared = 0;
			UINT size = sizeof(declared);
			if (FAILED(shader->GetPrivateData(DECLARED_SRVS, &size, &declared)) || size != sizeof(declared) || declared == 0)
				return;
			ID3D11ShaderResourceView* views[64] = {};
			const UINT count = 64 - std::countl_zero(declared);
			context->CSGetShaderResources(0, count, views);
			std::uint64_t missing = 0;
			for (UINT slot = 0; slot < count; slot++) {
				if (views[slot])
					views[slot]->Release();
				else if (declared >> slot & 1)
					missing |= 1ull << slot;
			}
			if (missing == 0)
				return;
			nullSRVDispatches++;
			const auto now = std::chrono::steady_clock::now();
			if (now - nullSRVLogged < NULL_SRV_LOG_PERIOD && nullSRVLogged != std::chrono::steady_clock::time_point{})
				return;
			nullSRVLogged = now;
			char name[128] = {};
			UINT nameSize = sizeof(name) - 1;
			shader->GetPrivateData(WKPDID_D3DDebugObjectName, &nameSize, name);
			for (UINT slot = 0; slot < count; slot++) {
				if (missing >> slot & 1)
					logger::error("[Fluid Field] {} dispatched with declared SRV t{} unbound (reads 0); {} such dispatches so far", name, slot, nullSRVDispatches);
			}
		}

		ID3D11ShaderResourceView* const NULL_SRVS[BOUND_SRVS] = {};
		ID3D11UnorderedAccessView* const NULL_UAVS[MAX_UAVS] = {};
	}

	ShallowWaterSolver::Layer ShallowWaterSolver::CreateLayer(ID3D11Device* device, std::uint32_t a_resolution, DXGI_FORMAT format, const NameFn& name, const char* label, bool unordered)
	{
		D3D11_TEXTURE2D_DESC desc{
			.Width = a_resolution,
			.Height = a_resolution,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = format,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | (unordered ? D3D11_BIND_UNORDERED_ACCESS : 0u),
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};

		Layer layer;
		winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, layer.texture.put()));
		winrt::check_hresult(device->CreateShaderResourceView(layer.texture.get(), nullptr, layer.srv.put()));
		if (unordered)
			winrt::check_hresult(device->CreateUnorderedAccessView(layer.texture.get(), nullptr, layer.uav.put()));

		const std::string resourceName = std::string("FluidField::") + label;
		name(layer.texture.get(), resourceName.c_str());
		name(layer.srv.get(), (resourceName + " SRV").c_str());
		if (unordered)
			name(layer.uav.get(), (resourceName + " UAV").c_str());
		return layer;
	}

	ShallowWaterSolver::Layer ShallowWaterSolver::CreateNoise(ID3D11Device* device, std::uint32_t a_seed, const NameFn& name, const char* label)
	{
		// A tileable field of waves three to eight to the tile, in every direction, with random phases: band-limited, so it
		// has no grain finer than an eighth of the tile and no repeat coarser than a third. Heights in -1 to 1.
		constexpr std::uint32_t RES = 256;
		constexpr float TAU = 6.2831853f;
		struct Wave
		{
			float m, n, amplitude, phase;
		};
		std::mt19937 random(a_seed);
		std::uniform_real_distribution<float> phase(0.0f, TAU);
		std::vector<Wave> waves;
		for (int n = 0; n <= 8; n++) {
			for (int m = -8; m <= 8; m++) {
				const float k = std::hypot(static_cast<float>(m), static_cast<float>(n));
				if (k < 3.0f || k > 8.0f || (n == 0 && m < 0))
					continue;
				waves.push_back({ static_cast<float>(m), static_cast<float>(n), 1.0f / k, phase(random) });
			}
		}
		std::vector<float> heights(static_cast<std::size_t>(RES) * RES);
		float most = 0.0f;
		for (std::uint32_t y = 0; y < RES; y++) {
			for (std::uint32_t x = 0; x < RES; x++) {
				float h = 0.0f;
				for (const auto& w : waves)
					h += w.amplitude * std::cos(TAU * (w.m * x + w.n * y) / RES + w.phase);
				heights[static_cast<std::size_t>(y) * RES + x] = h;
				most = std::max(most, std::abs(h));
			}
		}
		for (auto& h : heights)
			h /= most;

		const D3D11_TEXTURE2D_DESC desc{
			.Width = RES,
			.Height = RES,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_IMMUTABLE,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = heights.data(), .SysMemPitch = RES * sizeof(float), .SysMemSlicePitch = 0 };
		Layer layer;
		winrt::check_hresult(device->CreateTexture2D(&desc, &data, layer.texture.put()));
		winrt::check_hresult(device->CreateShaderResourceView(layer.texture.get(), nullptr, layer.srv.put()));
		const std::string resourceName = std::string("FluidField::") + label;
		name(layer.texture.get(), resourceName.c_str());
		name(layer.srv.get(), (resourceName + " SRV").c_str());
		return layer;
	}

	void ShallowWaterSolver::CreateResources(ID3D11Device* device, std::uint32_t a_resolution, std::uint32_t a_mapResolution, std::uint32_t a_obstacleResolution, const NameFn& name)
	{
		ReleaseResources();

		depth[0] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32_FLOAT, name, "WaterDepth0");
		depth[1] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32_FLOAT, name, "WaterDepth1");
		velocity[0] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32G32_FLOAT, name, "WaterVelocity0");
		velocity[1] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32G32_FLOAT, name, "WaterVelocity1");
		cellMap[0] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32G32_FLOAT, name, "WaterCellMap0");
		cellMap[1] = CreateLayer(device, a_resolution, DXGI_FORMAT_R32G32_FLOAT, name, "WaterCellMap1");
		surface = CreateLayer(device, a_resolution, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "WaterSurface");
		previousSurface = CreateLayer(device, a_resolution, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "WaterSurfacePrevious", false);
		flow = CreateLayer(device, a_resolution, DXGI_FORMAT_R16G16B16A16_FLOAT, name, "WaterFlow");
		noise[0] = CreateNoise(device, 0x5EEDB16u, name, "WaterNoiseBig");
		noise[1] = CreateNoise(device, 0x5EED5A11u, name, "WaterNoiseSmall");
		{
			const float zero[4] = {};
			const D3D11_TEXTURE2D_DESC desc{ .Width = 1, .Height = 1, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			const D3D11_SUBRESOURCE_DATA data{ .pSysMem = zero, .SysMemPitch = sizeof(zero), .SysMemSlicePitch = 0 };
			winrt::check_hresult(device->CreateTexture2D(&desc, &data, blank.texture.put()));
			winrt::check_hresult(device->CreateShaderResourceView(blank.texture.get(), nullptr, blank.srv.put()));
			name(blank.texture.get(), "FluidField::WaterBlank");
			name(blank.srv.get(), "FluidField::WaterBlank SRV");
		}
		foam[0] = CreateLayer(device, a_resolution, DXGI_FORMAT_R16_FLOAT, name, "WaterFoam0");
		foam[1] = CreateLayer(device, a_resolution, DXGI_FORMAT_R16_FLOAT, name, "WaterFoam1");
		map = CreateLayer(device, a_mapResolution, DXGI_FORMAT_R32G32B32A32_FLOAT, name, "WaterMap", false);
		obstacles = CreateLayer(device, a_obstacleResolution, DXGI_FORMAT_R32G32B32A32_FLOAT, name, "WaterObstacles");
		planeMap = CreateLayer(device, a_mapResolution, DXGI_FORMAT_R16_UINT, name, "WaterPlaneMap", false);
		bedBake = CreateLayer(device, a_resolution, DXGI_FORMAT_R32G32B32A32_FLOAT, name, "WaterBedBake");
		if constexpr (BRINK_RIM)
			brinkRim = CreateLayer(device, a_resolution, DXGI_FORMAT_R16_UINT, name, "WaterBrinkRim");
		if constexpr (FILM_SOAK) {
			filmLink[0] = CreateLayer(device, a_resolution, DXGI_FORMAT_R8_UINT, name, "WaterFilmLink0");
			filmLink[1] = CreateLayer(device, a_resolution, DXGI_FORMAT_R8_UINT, name, "WaterFilmLink1");
		}

		D3D11_BUFFER_DESC cbDesc{
			.ByteWidth = sizeof(GridConstants),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
			.MiscFlags = 0,
			.StructureByteStride = 0
		};
		winrt::check_hresult(device->CreateBuffer(&cbDesc, nullptr, gridConstants.put()));
		name(gridConstants.get(), "FluidField::WaterGridConstants");
		cbDesc.ByteWidth = sizeof(WaterConstants);
		winrt::check_hresult(device->CreateBuffer(&cbDesc, nullptr, waterConstants.put()));
		name(waterConstants.get(), "FluidField::WaterConstants");
		cbDesc.ByteWidth = sizeof(RestrictConstants);
		winrt::check_hresult(device->CreateBuffer(&cbDesc, nullptr, restrictConstants.put()));
		name(restrictConstants.get(), "FluidField::WaterRestrictConstants");

		D3D11_BUFFER_DESC emitterDesc{
			.ByteWidth = sizeof(WaterEmitter) * MAX_EMITTERS,
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(WaterEmitter)
		};
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, emitterBuffer.put()));
		name(emitterBuffer.get(), "FluidField::WaterEmitters");
		D3D11_SHADER_RESOURCE_VIEW_DESC emitterSRVDesc{
			.Format = DXGI_FORMAT_UNKNOWN,
			.ViewDimension = D3D11_SRV_DIMENSION_BUFFER,
			.Buffer = { .FirstElement = 0, .NumElements = MAX_EMITTERS }
		};
		winrt::check_hresult(device->CreateShaderResourceView(emitterBuffer.get(), &emitterSRVDesc, emitterSRV.put()));
		name(emitterSRV.get(), "FluidField::WaterEmitters SRV");
		emitterDesc.ByteWidth = sizeof(WaterFallCurrent) * MAX_FALL_CURRENTS;
		emitterDesc.StructureByteStride = sizeof(WaterFallCurrent);
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, fallCurrentBuffer.put()));
		name(fallCurrentBuffer.get(), "FluidField::WaterFallCurrents");
		emitterSRVDesc.Buffer.NumElements = MAX_FALL_CURRENTS;
		winrt::check_hresult(device->CreateShaderResourceView(fallCurrentBuffer.get(), &emitterSRVDesc, fallCurrentSRV.put()));
		name(fallCurrentSRV.get(), "FluidField::WaterFallCurrents SRV");
		emitterDesc.ByteWidth = sizeof(float) * MAX_FALL_CURRENTS;
		emitterDesc.StructureByteStride = sizeof(float);
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, fallDischargeBuffer.put()));
		name(fallDischargeBuffer.get(), "FluidField::WaterFallDischarges");
		winrt::check_hresult(device->CreateShaderResourceView(fallDischargeBuffer.get(), &emitterSRVDesc, fallDischargeSRV.put()));
		name(fallDischargeSRV.get(), "FluidField::WaterFallDischarges SRV");
		emitterDesc.ByteWidth = sizeof(WaterFallLink) * MAX_FALL_CURRENTS;
		emitterDesc.StructureByteStride = sizeof(WaterFallLink);
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, fallLinkBuffer.put()));
		name(fallLinkBuffer.get(), "FluidField::WaterFallLinks");
		winrt::check_hresult(device->CreateShaderResourceView(fallLinkBuffer.get(), &emitterSRVDesc, fallLinkSRV.put()));
		name(fallLinkSRV.get(), "FluidField::WaterFallLinks SRV");
		emitterDesc.ByteWidth = FALL_SUM_STRIDE * FALL_SUM_COUNT;
		emitterDesc.StructureByteStride = FALL_SUM_STRIDE;
		emitterDesc.Usage = D3D11_USAGE_DEFAULT;
		emitterDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		emitterDesc.CPUAccessFlags = 0;
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, fallSumBuffer.put()));
		name(fallSumBuffer.get(), "FluidField::WaterFallSums");
		emitterSRVDesc.Buffer.NumElements = FALL_SUM_COUNT;
		winrt::check_hresult(device->CreateShaderResourceView(fallSumBuffer.get(), &emitterSRVDesc, fallSumSRV.put()));
		name(fallSumSRV.get(), "FluidField::WaterFallSums SRV");
		const D3D11_UNORDERED_ACCESS_VIEW_DESC fallSumUAVDesc{ .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = { .FirstElement = 0, .NumElements = FALL_SUM_COUNT, .Flags = 0 } };
		winrt::check_hresult(device->CreateUnorderedAccessView(fallSumBuffer.get(), &fallSumUAVDesc, fallSumUAV.put()));
		name(fallSumUAV.get(), "FluidField::WaterFallSums UAV");
		emitterDesc.ByteWidth = sizeof(std::uint32_t) * MAX_FALL_CURRENTS;
		emitterDesc.StructureByteStride = sizeof(std::uint32_t);
		emitterSRVDesc.Buffer.NumElements = MAX_FALL_CURRENTS;
		D3D11_UNORDERED_ACCESS_VIEW_DESC counterUAVDesc = fallSumUAVDesc;
		counterUAVDesc.Buffer.NumElements = MAX_FALL_CURRENTS;
		for (std::size_t k = 0; k < fallCounterBuffer.size(); k++) {
			const std::string label = k == FALL_BANK_IN ? "FluidField::WaterFallBank" : k == FALL_TAKEN ? "FluidField::WaterFallTaken" :
			                                                                                              "FluidField::WaterFallCounter" + std::to_string(k);
			winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, fallCounterBuffer[k].put()));
			name(fallCounterBuffer[k].get(), label.c_str());
			winrt::check_hresult(device->CreateShaderResourceView(fallCounterBuffer[k].get(), &emitterSRVDesc, fallCounterSRV[k].put()));
			name(fallCounterSRV[k].get(), (label + " SRV").c_str());
			winrt::check_hresult(device->CreateUnorderedAccessView(fallCounterBuffer[k].get(), &counterUAVDesc, fallCounterUAV[k].put()));
			name(fallCounterUAV[k].get(), (label + " UAV").c_str());
		}
		const D3D11_BUFFER_DESC stagingDesc{ .ByteWidth = sizeof(FallReadback), .Usage = D3D11_USAGE_STAGING, .BindFlags = 0, .CPUAccessFlags = D3D11_CPU_ACCESS_READ, .MiscFlags = 0, .StructureByteStride = 0 };
		for (auto& staging : fallStaging) {
			winrt::check_hresult(device->CreateBuffer(&stagingDesc, nullptr, staging.put()));
			name(staging.get(), "FluidField::WaterFallReadback");
		}
		emitterDesc.Usage = D3D11_USAGE_DYNAMIC;
		emitterDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		emitterDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

		// The river network (ReachDischarge) and the reach passes' sums and state, all starting at zero
		emitterDesc.ByteWidth = sizeof(WaterReach) * ReachDischarge::MAX_REACHES;
		emitterDesc.StructureByteStride = sizeof(WaterReach);
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, reachBuffer.put()));
		name(reachBuffer.get(), "FluidField::WaterReaches");
		emitterSRVDesc.Buffer.NumElements = ReachDischarge::MAX_REACHES;
		winrt::check_hresult(device->CreateShaderResourceView(reachBuffer.get(), &emitterSRVDesc, reachSRV.put()));
		name(reachSRV.get(), "FluidField::WaterReaches SRV");
		emitterDesc.ByteWidth = sizeof(WaterStation) * ReachDischarge::MAX_STATIONS;
		emitterDesc.StructureByteStride = sizeof(WaterStation);
		winrt::check_hresult(device->CreateBuffer(&emitterDesc, nullptr, stationBuffer.put()));
		name(stationBuffer.get(), "FluidField::WaterStations");
		emitterSRVDesc.Buffer.NumElements = ReachDischarge::MAX_STATIONS;
		winrt::check_hresult(device->CreateShaderResourceView(stationBuffer.get(), &emitterSRVDesc, stationSRV.put()));
		name(stationSRV.get(), "FluidField::WaterStations SRV");

		const std::vector<std::uint8_t> zeros(16 * (ReachDischarge::MAX_STATIONS + ReachDischarge::MAX_REACHES));
		const D3D11_SUBRESOURCE_DATA zeroData{ .pSysMem = zeros.data(), .SysMemPitch = 0, .SysMemSlicePitch = 0 };
		const auto rawBuffer = [&](std::uint32_t a_bytes, const char* a_label, winrt::com_ptr<ID3D11Buffer>& a_buffer, winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav) {
			const D3D11_BUFFER_DESC desc{ .ByteWidth = a_bytes, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, .StructureByteStride = 0 };
			winrt::check_hresult(device->CreateBuffer(&desc, &zeroData, a_buffer.put()));
			const D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = { .FirstElement = 0, .NumElements = a_bytes / 4, .Flags = D3D11_BUFFER_UAV_FLAG_RAW } };
			winrt::check_hresult(device->CreateUnorderedAccessView(a_buffer.get(), &uavDesc, a_uav.put()));
			const std::string label = std::string("FluidField::") + a_label;
			name(a_buffer.get(), label.c_str());
			name(a_uav.get(), (label + " UAV").c_str());
		};
		rawBuffer((ReachDischarge::MAX_STATIONS + ReachDischarge::MAX_REACHES) * 8, "WaterReachSums", reachSumBuffer, reachSumUAV);
		rawBuffer(ReachDischarge::MAX_STATIONS * 4, "WaterStationLogSlope", stationLogSlopeBuffer, stationLogSlopeUAV);
		{
			const D3D11_BUFFER_DESC desc{ .ByteWidth = 16 * ReachDischarge::MAX_STATIONS, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = 16 };
			winrt::check_hresult(device->CreateBuffer(&desc, &zeroData, reachStateBuffer.put()));
			name(reachStateBuffer.get(), "FluidField::WaterReachState");
			winrt::check_hresult(device->CreateShaderResourceView(reachStateBuffer.get(), &emitterSRVDesc, reachStateSRV.put()));
			name(reachStateSRV.get(), "FluidField::WaterReachState SRV");
			const D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = { .FirstElement = 0, .NumElements = ReachDischarge::MAX_STATIONS, .Flags = 0 } };
			winrt::check_hresult(device->CreateUnorderedAccessView(reachStateBuffer.get(), &uavDesc, reachStateUAV.put()));
			name(reachStateUAV.get(), "FluidField::WaterReachState UAV");
		}

		resolution = a_resolution;
		mapResolution = a_mapResolution;
		obstacleResolution = a_obstacleResolution;
		Reset();
	}

	bool ShallowWaterSolver::CompileShaders(const CompileFn& compile)
	{
		ReleaseShaders();
		const std::pair<winrt::com_ptr<ID3D11ComputeShader>*, const wchar_t*> shaders[] = {
			{ &bedBakeCS, L"WaterBedBakeCS.hlsl" },
			{ &fallSumsCS, L"WaterFallSumsCS.hlsl" },
			{ &forcesCS, L"WaterForcesCS.hlsl" },
			{ &advectCS, L"WaterAdvectCS.hlsl" },
			{ &heightCS, L"WaterHeightCS.hlsl" },
			{ &velocityCS, L"WaterVelocityCS.hlsl" },
			{ &outputCS, L"WaterOutputCS.hlsl" },
			{ &foamCS, L"WaterFoamCS.hlsl" },
			{ &reachSumCS, L"WaterReachSumCS.hlsl" },
			{ &reachSolveCS, L"WaterReachSolveCS.hlsl" },
			{ &reachSmoothCS, L"WaterReachSmoothCS.hlsl" },
			{ &restrictCS, L"WaterRestrictCS.hlsl" },
		};
		for (auto& [program, fileName] : shaders) {
			if (auto shader = compile(fileName))
				program->attach(shader);
		}
		return HasShaders();
	}

	void ShallowWaterSolver::RecordDeclaredSRVs(ID3D11ComputeShader* shader, ID3DBlob* blob)
	{
		winrt::com_ptr<ID3D11ShaderReflection> reflector;
		if (!shader || !blob || FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&reflector))))
			return;
		D3D11_SHADER_DESC desc{};
		reflector->GetDesc(&desc);
		std::uint64_t declared = 0;
		for (UINT i = 0; i < desc.BoundResources; i++) {
			D3D11_SHADER_INPUT_BIND_DESC bind{};
			if (FAILED(reflector->GetResourceBindingDesc(i, &bind)))
				continue;
			const bool srv = bind.Type == D3D_SIT_TEXTURE || bind.Type == D3D_SIT_TBUFFER || bind.Type == D3D_SIT_STRUCTURED || bind.Type == D3D_SIT_BYTEADDRESS;
			for (UINT slot = bind.BindPoint; srv && slot < bind.BindPoint + bind.BindCount && slot < 64; slot++)
				declared |= 1ull << slot;
		}
		shader->SetPrivateData(DECLARED_SRVS, sizeof(declared), &declared);
	}

	std::uint64_t ShallowWaterSolver::GetNullSRVDispatches()
	{
		return nullSRVDispatches;
	}

	bool ShallowWaterSolver::HasShaders() const
	{
		return bedBakeCS && fallSumsCS && forcesCS && advectCS && heightCS && velocityCS && outputCS && foamCS;
	}

	void ShallowWaterSolver::ReleaseShaders()
	{
		bedBakeCS = nullptr;
		fallSumsCS = nullptr;
		forcesCS = nullptr;
		advectCS = nullptr;
		heightCS = nullptr;
		velocityCS = nullptr;
		outputCS = nullptr;
		foamCS = nullptr;
		reachSumCS = nullptr;
		reachSolveCS = nullptr;
		reachSmoothCS = nullptr;
		restrictCS = nullptr;
	}

	void ShallowWaterSolver::ReleaseResources()
	{
		depth = {};
		velocity = {};
		cellMap = {};
		surface = {};
		previousSurface = {};
		flow = {};
		noise[0] = {};
		noise[1] = {};
		blank = {};
		foam = {};
		map = {};
		obstacles = {};
		gridConstants = nullptr;
		waterConstants = nullptr;
		restrictConstants = nullptr;
		emitterBuffer = nullptr;
		emitterSRV = nullptr;
		fallCurrentBuffer = nullptr;
		fallCurrentSRV = nullptr;
		fallDischargeBuffer = nullptr;
		fallDischargeSRV = nullptr;
		fallSumBuffer = nullptr;
		fallSumSRV = nullptr;
		fallSumUAV = nullptr;
		fallLinkBuffer = nullptr;
		fallLinkSRV = nullptr;
		fallCounterBuffer = {};
		fallCounterSRV = {};
		fallCounterUAV = {};
		fallStaging = {};
		planeMap = {};
		bedBake = {};
		brinkRim = {};
		filmLink = {};
		reachBuffer = nullptr;
		reachSRV = nullptr;
		stationBuffer = nullptr;
		stationSRV = nullptr;
		reachSumBuffer = nullptr;
		reachSumUAV = nullptr;
		reachStateBuffer = nullptr;
		reachStateSRV = nullptr;
		reachStateUAV = nullptr;
		stationLogSlopeBuffer = nullptr;
		stationLogSlopeUAV = nullptr;
		resolution = 0;
		mapResolution = 0;
		obstacleResolution = 0;
		Reset();
	}

	void ShallowWaterSolver::Reset()
	{
		// Invalid history makes the forces pass start every cell from vanilla water. Drop the map too: after a load it
		// describes the previous location and would flood or drain the grid once the new map arrives.
		historyValid = false;
		stepped = false;
		mapUploaded = false;
		reachesUploaded = false;
		obstaclesNeedClear = true;
		bedBakeDirty = true;
		fallSumsDirty = true;
		fallCountersNeedClear = true;
		fallStagingRead = fallStagingWrite;
	}

	void ShallowWaterSolver::ClearObstacles(ID3D11DeviceContext* context)
	{
		if (!obstacles.uav)
			return;
		const float zero[4] = {};
		context->ClearUnorderedAccessViewFloat(obstacles.uav.get(), zero);
		obstaclesNeedClear = false;
		bedBakeDirty = true;
	}

	void ShallowWaterSolver::UploadObstacleBlock(ID3D11DeviceContext* context, std::int32_t originX, std::int32_t originY, std::uint32_t size, const float* texels, float a_spacing)
	{
		if (!obstacles.texture || obstacleResolution == 0 || size == 0 || obstacleResolution % size != 0)
			return;
		const auto x = static_cast<std::uint32_t>(originX) & (obstacleResolution - 1);
		const auto y = static_cast<std::uint32_t>(originY) & (obstacleResolution - 1);
		const D3D11_BOX box{ .left = x, .top = y, .front = 0, .right = x + size, .bottom = y + size, .back = 1 };
		context->UpdateSubresource(obstacles.texture.get(), 0, &box, texels, size * sizeof(float) * 4, 0);
		obstacleSpacing = a_spacing;
		bedBakeDirty = true;
	}

	ID3D11UnorderedAccessView* ShallowWaterSolver::GetObstacleUAV(ID3D11DeviceContext* context, float a_spacing)
	{
		if (!obstacles.uav)
			return nullptr;
		if (obstaclesNeedClear)
			ClearObstacles(context);
		obstacleSpacing = a_spacing;
		return obstacles.uav.get();
	}

	void ShallowWaterSolver::UploadMap(ID3D11DeviceContext* context, std::span<const float> bedAndSurface, float a_mapSpacing)
	{
		if (!map.texture || bedAndSurface.size() < static_cast<std::size_t>(mapResolution) * mapResolution * WaterMapBuilder::MAP_CHANNELS)
			return;
		context->UpdateSubresource(map.texture.get(), 0, nullptr, bedAndSurface.data(), mapResolution * sizeof(float) * WaterMapBuilder::MAP_CHANNELS, 0);
		mapSpacing = a_mapSpacing;
		mapUploaded = true;
		bedBakeDirty = true;
	}

	void ShallowWaterSolver::UploadReaches(ID3D11DeviceContext* context, std::span<const std::uint16_t> stationIndex, std::span<const WaterReach> a_reaches, std::span<const WaterStation> a_stations)
	{
		if (!planeMap.texture)
			return;
		const bool indexed = stationIndex.size() >= static_cast<std::size_t>(mapResolution) * mapResolution;
		if (indexed)
			context->UpdateSubresource(planeMap.texture.get(), 0, nullptr, stationIndex.data(), mapResolution * sizeof(std::uint16_t), 0);
		// Whole buffers, zero past the last entry: the passes run over every slot and skip the empty ones
		const auto upload = [&](ID3D11Buffer* a_buffer, const void* a_data, std::size_t a_bytes, std::size_t a_capacity) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				return;
			std::memcpy(mapped.pData, a_data, std::min(a_bytes, a_capacity));
			if (a_bytes < a_capacity)
				std::memset(static_cast<std::uint8_t*>(mapped.pData) + a_bytes, 0, a_capacity - a_bytes);
			context->Unmap(a_buffer, 0);
		};
		upload(reachBuffer.get(), a_reaches.data(), a_reaches.size_bytes(), sizeof(WaterReach) * ReachDischarge::MAX_REACHES);
		reachCount = static_cast<std::uint32_t>(std::min<std::size_t>(a_reaches.size(), ReachDischarge::MAX_REACHES));
		upload(stationBuffer.get(), a_stations.data(), a_stations.size_bytes(), sizeof(WaterStation) * ReachDischarge::MAX_STATIONS);
		reachesUploaded = reachesUploaded || indexed;
	}

	void ShallowWaterSolver::UpdateBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, const void* data, std::size_t size)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, data, size);
			context->Unmap(buffer, 0);
		}
	}

	void ShallowWaterSolver::BeginStep(ID3D11DeviceContext* context, const StepParams& grid, const WaterParams& params, std::span<const WaterEmitter> emitters)
	{
		const auto emitterCount = static_cast<std::uint32_t>(std::min<std::size_t>(emitters.size(), MAX_EMITTERS));
		const auto fallCurrentCount = static_cast<std::uint32_t>(std::min<std::size_t>(params.fallCurrents.size(), MAX_FALL_CURRENTS));
		stepFallCurrents = fallCurrentCount;
		const float dt = grid.deltaTime;

		const GridConstants gridData{
			.gridMin = { grid.gridMin[0], grid.gridMin[1] },
			.prevGridMin = { historyValid ? prevGridMin[0] : grid.gridMin[0], historyValid ? prevGridMin[1] : grid.gridMin[1] },
			.gridRes = resolution,
			.cellSize = grid.cellSize,
			.deltaTime = dt,
			.velocityDecay = std::exp(-params.damping * dt),
			.historyValid = historyValid ? 1u : 0u,
			.emitterCount = emitterCount,
			.pad = {}
		};
		UpdateBuffer(context, gridConstants.get(), &gridData, sizeof(gridData));

		const WaterConstants waterData{
			.gravity = params.gravity,
			.maxDepth = params.maxDepth,
			// The step is sized for MAX_FLOW_SPEED (FluidFieldShallowWater::StepWater); never past half a cell per step
			.maxSpeed = dt > 0.0f ? std::min(MAX_FLOW_SPEED, 0.5f * grid.cellSize / dt) : 0.0f,
			.wetThreshold = params.wetThreshold,
			.current = { params.current[0], params.current[1] },
			.mapRes = mapResolution,
			.mapSpacing = mapSpacing,
			.edgeWidth = params.edgeWidth,
			.edgeRelax = params.edgeRelax,
			.obstacleRes = obstacleResolution,
			.obstacleSpacing = obstacleSpacing,
			.riverSpeed = params.riverSpeed,
			.flowmapEnabled = params.flowmap ? 1u : 0u,
			.flowmapCells = { params.flowmapCells[0], params.flowmapCells[1] },
			.flowmapOffset = { params.flowmapOffset[0], params.flowmapOffset[1] },
			.simTime = simTime,
			.foamStrength = params.foamStrength,
			.foamMax = params.foamMax,
			.seedGridMin = { params.seedGridMin[0], params.seedGridMin[1] },
			.seedRes = params.seedFoam ? params.seedRes : 0u,
			.seedCellSize = params.seedCellSize,
			.fallCurrentCount = fallCurrentCount,
			.refZ = params.refZ,
			.noiseHeight = params.noiseHeight,
			.noiseStill = params.noiseStill,
			.noiseLively = params.noiseLively,
			.noiseStillRate = params.noiseStillRate,
			.noiseLivelyRate = params.noiseLivelyRate,
			.dataMin = { params.dataMin[0], params.dataMin[1] },
			.dataMax = { params.dataMax[0], params.dataMax[1] },
			.reachCount = reachCount,
			.nestEnabled = params.seedFoam && params.nestSurface ? 1.0f : 0.0f,
			.spongeWidth = params.spongeWidth,
			.spongeRelax = params.spongeRelax,
			.fallCover = { params.fallCover[0], params.fallCover[1], params.fallCover[2], params.fallCover[3] },
			.fallUnit = params.fallUnit,
			.fallPad = { params.nestRefZ, LEVEL_WATCH && params.levelWatch ? 1.0f : 0.0f, 0.0f }
		};
		seedFoamSRV = params.seedFoam ? params.seedFoam : blank.srv.get();
		nestSurfaceSRV = params.nestSurface ? params.nestSurface : blank.srv.get();
		flowmapSRV = params.flowmap ? params.flowmap : blank.srv.get();
		fallBankOut = params.fallBankOut;
		UpdateBuffer(context, waterConstants.get(), &waterData, sizeof(waterData));

		if (emitterCount > 0)
			UpdateBuffer(context, emitterBuffer.get(), emitters.data(), sizeof(WaterEmitter) * emitterCount);
		if (fallCurrentCount > 0)
			UpdateBuffer(context, fallCurrentBuffer.get(), params.fallCurrents.data(), sizeof(WaterFallCurrent) * fallCurrentCount);
		if (const auto count = std::min<std::size_t>(params.fallDischarges.size(), fallCurrentCount); count > 0)
			UpdateBuffer(context, fallDischargeBuffer.get(), params.fallDischarges.data(), sizeof(float) * count);
		if constexpr (FALL_EXACT) {
			const auto links = params.fallLinks.first(std::min<std::size_t>(params.fallLinks.size(), fallCurrentCount));
			if (links.size() > 0)
				UpdateBuffer(context, fallLinkBuffer.get(), links.data(), links.size_bytes());
			const auto currents = params.fallCurrents.first(fallCurrentCount);
			const auto same = [](auto a_span, const auto& a_vector) { return a_span.size() == a_vector.size() && std::memcmp(a_span.data(), a_vector.data(), a_span.size_bytes()) == 0; };
			if (!same(currents, fallSumCurrents) || !same(links, fallSumLinks) || !std::equal(fallSumCover.begin(), fallSumCover.end(), params.fallCover)) {
				fallSumCurrents.assign(currents.begin(), currents.end());
				fallSumLinks.assign(links.begin(), links.end());
				std::copy_n(params.fallCover, fallSumCover.size(), fallSumCover.begin());
				fallSumsDirty = true;
			}
			fallWatch = LEVEL_WATCH && params.levelWatch;
			fallSink = std::any_of(links.begin(), links.end(), [](const WaterFallLink& a_link) { return a_link.sink != 0; });
			if constexpr (BRINK_RIM) {
				// The bake cuts the brinks' crests: baked again when one moves, comes or goes
				std::vector<WaterFallCurrent> brinks(currents.begin(), currents.end());
				for (auto& current : brinks)
					if (current.kind > 0.0f)
						current = {};
					else if constexpr (RIM_NOTCH)
						current.strength = 0.0f;  // The notch's depth, set every frame: Forces reads it, not the bake
				if (!same(std::span<const WaterFallCurrent>(brinks), bakedBrinks)) {
					bakedBrinks = std::move(brinks);
					bedBakeDirty = true;
				}
			}
			if (fallCountersNeedClear && fallCounterUAV[0]) {
				const UINT zero[4] = {};
				for (auto& uav : fallCounterUAV)
					context->ClearUnorderedAccessViewUint(uav.get(), zero);
				fallCountersNeedClear = false;
			}
		}

		prevGridMin[0] = grid.gridMin[0];
		prevGridMin[1] = grid.gridMin[1];
		simTime += dt;
		historyValid = true;
		stepped = true;

		ID3D11Buffer* cbs[] = { gridConstants.get(), waterConstants.get() };
		context->CSSetConstantBuffers(0, 2, cbs);
		if (obstaclesNeedClear)
			ClearObstacles(context);
		BindShared(context);
	}

	void ShallowWaterSolver::BindShared(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* mapSRVs[] = { map.srv.get(), obstacles.srv.get(), flowmapSRV };
		context->CSSetShaderResources(MAP_SLOT, 3, mapSRVs);
		ID3D11ShaderResourceView* fallCurrents = fallCurrentSRV.get();
		context->CSSetShaderResources(FALL_CURRENT_SLOT, 1, &fallCurrents);
		ID3D11ShaderResourceView* reachSRVs[] = { planeMap.srv.get(), reachSRV.get(), reachStateSRV.get() };
		context->CSSetShaderResources(REACH_SLOT, 3, reachSRVs);
		ID3D11ShaderResourceView* stations[] = { stationSRV.get(), fallDischargeSRV.get(), fallSumSRV.get() };
		context->CSSetShaderResources(STATION_SLOT, 3, stations);
		ID3D11ShaderResourceView* nest[] = { seedFoamSRV, nestSurfaceSRV };
		context->CSSetShaderResources(NEST_FLOW_SLOT, 1, &nest[0]);
		context->CSSetShaderResources(NEST_SURFACE_SLOT, 1, &nest[1]);
		ID3D11ShaderResourceView* baked = bedBake.srv.get();
		context->CSSetShaderResources(BED_BAKE_SLOT, 1, &baked);
		ID3D11ShaderResourceView* links = fallLinkSRV.get();
		context->CSSetShaderResources(FALL_LINK_SLOT, 1, &links);
		if constexpr (BRINK_RIM) {
			ID3D11ShaderResourceView* rim = brinkRim.srv.get();
			context->CSSetShaderResources(BRINK_RIM_SLOT, 1, &rim);
		}
	}

	void ShallowWaterSolver::EndStep(ID3D11DeviceContext* context)
	{
		ID3D11Buffer* nullCBs[2] = {};
		context->CSSetShaderResources(0, BOUND_SRVS, NULL_SRVS);
		context->CSSetUnorderedAccessViews(0, MAX_UAVS, NULL_UAVS, nullptr);
		context->CSSetConstantBuffers(0, 2, nullCBs);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	void ShallowWaterSolver::Dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, std::span<ID3D11ShaderResourceView* const> srvs, std::span<ID3D11UnorderedAccessView* const> uavs)
	{
		// Unbind the previous pass's outputs before they are read, or D3D11 silently nulls the new SRVs
		context->CSSetUnorderedAccessViews(0, MAX_UAVS, NULL_UAVS, nullptr);

		ID3D11ShaderResourceView* boundSRVs[MAX_SRVS] = {};
		std::copy_n(srvs.begin(), std::min<std::size_t>(srvs.size(), MAX_SRVS), boundSRVs);
		context->CSSetShaderResources(0, MAX_SRVS, boundSRVs);

		ID3D11UnorderedAccessView* boundUAVs[MAX_UAVS] = {};
		std::copy_n(uavs.begin(), std::min<std::size_t>(uavs.size(), MAX_UAVS), boundUAVs);
		context->CSSetUnorderedAccessViews(0, MAX_UAVS, boundUAVs, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		ReportNullSRVs(context, shader);

		const std::uint32_t groups = (resolution + GROUP_SIZE - 1) / GROUP_SIZE;
		context->Dispatch(groups, groups, 1);
	}

	void ShallowWaterSolver::BedBake(ID3D11DeviceContext* context)
	{
		if (!bedBakeDirty && bedBakeGridMin[0] == prevGridMin[0] && bedBakeGridMin[1] == prevGridMin[1])
			return;
		// Unbound while it is the UAV (D3D11 nulls an SRV that is still a UAV), bound again for the step's passes
		ID3D11ShaderResourceView* baked = nullptr;
		context->CSSetShaderResources(BED_BAKE_SLOT, 1, &baked);
		if constexpr (BRINK_RIM)
			context->CSSetShaderResources(BRINK_RIM_SLOT, 1, &baked);
		ID3D11UnorderedAccessView* uavs[] = { bedBake.uav.get(), brinkRim.uav.get() };
		Dispatch(context, bedBakeCS.get(), {}, uavs);
		context->CSSetUnorderedAccessViews(0, MAX_UAVS, NULL_UAVS, nullptr);
		baked = bedBake.srv.get();
		context->CSSetShaderResources(BED_BAKE_SLOT, 1, &baked);
		if constexpr (BRINK_RIM) {
			ID3D11ShaderResourceView* rim = brinkRim.srv.get();
			context->CSSetShaderResources(BRINK_RIM_SLOT, 1, &rim);
		}
		bedBakeGridMin[0] = prevGridMin[0];
		bedBakeGridMin[1] = prevGridMin[1];
		bedBakeDirty = false;
		fallSumsDirty = true;
	}

	void ShallowWaterSolver::FallSums(ID3D11DeviceContext* context)
	{
		if (stepFallCurrents == 0 || (FALL_EXACT && !LANDING_WAVES && !fallSumsDirty && !fallSink && !fallWatch))
			return;
		// Unbound for Forces, which reads them (D3D11 nulls an SRV that is still a UAV)
		ID3D11ShaderResourceView* noSum = nullptr;
		context->CSSetShaderResources(FALL_SUM_SLOT, 1, &noSum);
		ID3D11UnorderedAccessView* uav = fallSumUAV.get();
		if constexpr (FALL_EXACT) {
			// A tally over the grid (weights only change with the bake, currents or links; wet counts every sub-step for A4)
			const UINT zero[4] = {};
			context->ClearUnorderedAccessViewUint(uav, zero);
			context->CSSetUnorderedAccessViews(FALL_SUM_UAV, 1, &uav, nullptr);
			ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get() };
			Dispatch(context, fallSumsCS.get(), srvs, {});
			fallSumsDirty = false;
		} else {
			context->CSSetUnorderedAccessViews(FALL_SUM_UAV, 1, &uav, nullptr);
			context->CSSetShader(fallSumsCS.get(), nullptr, 0);
			context->Dispatch(stepFallCurrents, 1, 1);
		}
		ID3D11UnorderedAccessView* noUAV = nullptr;
		context->CSSetUnorderedAccessViews(FALL_SUM_UAV, 1, &noUAV, nullptr);
		ID3D11ShaderResourceView* sum = fallSumSRV.get();
		context->CSSetShaderResources(FALL_SUM_SLOT, 1, &sum);
	}

	void ShallowWaterSolver::Forces(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get(), cellMap[currentCellMap].srv.get(), emitterSRV.get() };
		ID3D11UnorderedAccessView* uavs[] = { depth[currentDepth ^ 1].uav.get(), velocity[currentVelocity ^ 1].uav.get(), cellMap[currentCellMap ^ 1].uav.get() };
		if constexpr (FALL_EXACT) {
			// The landings pour the last sub-step's counters; this one's start at zero (SRV first, so neither is bound twice)
			ID3D11ShaderResourceView* poured = fallCounterSRV[drainedCounter].get();
			context->CSSetShaderResources(FALL_POURED_SLOT, 1, &poured);
			drainedCounter ^= 1;
			ID3D11UnorderedAccessView* counter = fallCounterUAV[drainedCounter].get();
			const UINT zero[4] = {};
			context->ClearUnorderedAccessViewUint(counter, zero);
			context->CSSetUnorderedAccessViews(FALL_COUNTER_UAV, 1, &counter, nullptr);
		}
		if constexpr (FALL_BANK) {
			// Take all the other level banked since the last sub-step: each unit is poured exactly once
			ID3D11ShaderResourceView* noTaken = nullptr;
			context->CSSetShaderResources(FALL_TAKEN_SLOT, 1, &noTaken);
			context->CopyResource(fallCounterBuffer[FALL_TAKEN].get(), fallCounterBuffer[FALL_BANK_IN].get());
			const UINT zero[4] = {};
			context->ClearUnorderedAccessViewUint(fallCounterUAV[FALL_BANK_IN].get(), zero);
			ID3D11ShaderResourceView* taken = fallCounterSRV[FALL_TAKEN].get();
			context->CSSetShaderResources(FALL_TAKEN_SLOT, 1, &taken);
			context->CSSetUnorderedAccessViews(FALL_BANK_UAV, 1, &fallBankOut, nullptr);
		}
		if constexpr (FILM_SOAK) {
			ID3D11ShaderResourceView* link = filmLink[currentCellMap].srv.get();
			context->CSSetShaderResources(FILM_LINK_SLOT, 1, &link);
			ID3D11UnorderedAccessView* linkOut = filmLink[currentCellMap ^ 1].uav.get();
			context->CSSetUnorderedAccessViews(FILM_LINK_UAV, 1, &linkOut, nullptr);
		}
		Dispatch(context, forcesCS.get(), srvs, uavs);
		if constexpr (FILM_SOAK) {
			ID3D11UnorderedAccessView* noLink = nullptr;
			context->CSSetUnorderedAccessViews(FILM_LINK_UAV, 1, &noLink, nullptr);
		}
		if constexpr (FALL_EXACT) {
			ID3D11UnorderedAccessView* noCounter[2] = {};
			context->CSSetUnorderedAccessViews(FALL_COUNTER_UAV, FALL_BANK ? 2 : 1, noCounter, nullptr);
		}
		currentDepth ^= 1;
		currentVelocity ^= 1;
		currentCellMap ^= 1;
	}

	void ShallowWaterSolver::QueueFallReadback(ID3D11DeviceContext* context)
	{
		if (!FALL_EXACT || !stepped || !fallStaging[0] || fallStagingWrite - fallStagingRead >= fallStaging.size())
			return;
		auto* staging = fallStaging[fallStagingWrite % fallStaging.size()].get();
		context->CopySubresourceRegion(staging, 0, offsetof(FallReadback, drained), 0, 0, fallCounterBuffer[drainedCounter].get(), 0, nullptr);
		context->CopySubresourceRegion(staging, 0, offsetof(FallReadback, before), 0, 0, fallCounterBuffer[drainedCounter ^ 1].get(), 0, nullptr);
		const D3D11_BOX tally{ 0, 0, 0, sizeof(FallReadback::tally), 1, 1 };
		context->CopySubresourceRegion(staging, 0, offsetof(FallReadback, tally), 0, 0, fallSumBuffer.get(), 0, &tally);
		if constexpr (LEVEL_WATCH) {
			const D3D11_BOX hist{ sizeof(FallReadback::tally), 0, 0, sizeof(FallReadback::tally) + sizeof(FallReadback::levelHist), 1, 1 };
			context->CopySubresourceRegion(staging, 0, offsetof(FallReadback, levelHist), 0, 0, fallSumBuffer.get(), 0, &hist);
		}
		if constexpr (FALL_BANK)
			context->CopySubresourceRegion(staging, 0, offsetof(FallReadback, taken), 0, 0, fallCounterBuffer[FALL_TAKEN].get(), 0, nullptr);
		fallStagingWrite++;
	}

	bool ShallowWaterSolver::ReadFalls(ID3D11DeviceContext* context, FallReadback& a_out)
	{
		if (fallStagingRead == fallStagingWrite)
			return false;
		auto* staging = fallStaging[fallStagingRead % fallStaging.size()].get();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
			return false;
		std::memcpy(&a_out, mapped.pData, sizeof(a_out));
		context->Unmap(staging, 0);
		fallStagingRead++;
		return true;
	}

	void ShallowWaterSolver::Advect(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { velocity[currentVelocity].srv.get(), depth[currentDepth].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { velocity[currentVelocity ^ 1].uav.get() };
		Dispatch(context, advectCS.get(), srvs, uavs);
		currentVelocity ^= 1;
	}

	void ShallowWaterSolver::Height(ID3D11DeviceContext* context)
	{
		// t2: the velocity before the advection (the Forces output), which the advection's own mass fluxes used; the advected one is t1
		ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get(), velocity[currentVelocity ^ 1].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { depth[currentDepth ^ 1].uav.get() };
		Dispatch(context, heightCS.get(), srvs, uavs);
		currentDepth ^= 1;
	}

	void ShallowWaterSolver::Velocity(ID3D11DeviceContext* context)
	{
		ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get(), cellMap[currentCellMap].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { velocity[currentVelocity ^ 1].uav.get() };
		Dispatch(context, velocityCS.get(), srvs, uavs);
		currentVelocity ^= 1;
	}

	void ShallowWaterSolver::Foam(ID3D11DeviceContext* context)
	{
		// Last step's foam goes in its own slot, beside the state at t0..t3
		ID3D11ShaderResourceView* previous[2] = { foam[currentFoam].srv.get(), seedFoamSRV };
		context->CSSetShaderResources(FOAM_SLOT, 2, previous);
		ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get(), cellMap[currentCellMap].srv.get(), emitterSRV.get() };
		ID3D11UnorderedAccessView* uavs[] = { foam[currentFoam ^ 1].uav.get() };
		Dispatch(context, foamCS.get(), srvs, uavs);
		ID3D11ShaderResourceView* nullSRVs[2] = {};
		context->CSSetShaderResources(FOAM_SLOT, 2, nullSRVs);
		currentFoam ^= 1;
	}

	void ShallowWaterSolver::Reach(ID3D11DeviceContext* context)
	{
		if (!stepped || !reachesUploaded || !reachSumCS || !reachSolveCS || !reachSmoothCS)
			return;
		ID3D11Buffer* cbs[] = { gridConstants.get(), waterConstants.get() };
		context->CSSetConstantBuffers(0, 2, cbs);
		ID3D11ShaderResourceView* cells = cellMap[currentCellMap].srv.get();
		context->CSSetShaderResources(0, 1, &cells);
		ID3D11ShaderResourceView* reachSRVs[] = { planeMap.srv.get(), reachSRV.get() };
		context->CSSetShaderResources(REACH_SLOT, 2, reachSRVs);
		ID3D11ShaderResourceView* stations = stationSRV.get();
		context->CSSetShaderResources(STATION_SLOT, 1, &stations);
		ID3D11UnorderedAccessView* uavs[] = { reachSumUAV.get(), reachStateUAV.get(), stationLogSlopeUAV.get() };
		context->CSSetUnorderedAccessViews(MAX_UAVS, 3, uavs, nullptr);  // u3..u5

		const std::uint32_t groups = (resolution + GROUP_SIZE - 1) / GROUP_SIZE;
		context->CSSetShader(reachSumCS.get(), nullptr, 0);
		ReportNullSRVs(context, reachSumCS.get());
		context->Dispatch(groups, groups, 1);
		constexpr std::uint32_t STATION_GROUPS = ReachDischarge::MAX_STATIONS / 64;  // numthreads(64) in WaterReachSolveCS
		context->CSSetShader(reachSolveCS.get(), nullptr, 0);
		ReportNullSRVs(context, reachSolveCS.get());
		context->Dispatch(STATION_GROUPS, 1, 1);
		context->CSSetShader(reachSmoothCS.get(), nullptr, 0);
		ReportNullSRVs(context, reachSmoothCS.get());
		context->Dispatch(STATION_GROUPS, 1, 1);

		ID3D11UnorderedAccessView* nullUAVs[3] = {};
		context->CSSetUnorderedAccessViews(MAX_UAVS, 3, nullUAVs, nullptr);
		EndStep(context);
	}

	void ShallowWaterSolver::Restrict(ID3D11DeviceContext* context, const ShallowWaterSolver& a_fine, std::uint32_t a_ratio, std::uint32_t a_fineMargin)
	{
		if (!restrictCS || !stepped || !a_fine.stepped || a_fine.resolution <= 2 * a_fineMargin)
			return;
		const RestrictConstants data{
			.fineGridMin = { a_fine.prevGridMin[0], a_fine.prevGridMin[1] },
			.fineRes = a_fine.resolution,
			.ratio = a_ratio,
			.coarseGridMin = { prevGridMin[0], prevGridMin[1] },
			.coarseRes = resolution,
			.fineMargin = a_fineMargin
		};
		UpdateBuffer(context, restrictConstants.get(), &data, sizeof(data));
		ID3D11Buffer* cb = restrictConstants.get();
		context->CSSetConstantBuffers(0, 1, &cb);
		ID3D11ShaderResourceView* srvs[] = { a_fine.depth[a_fine.currentDepth].srv.get(), a_fine.velocity[a_fine.currentVelocity].srv.get(),
			depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get() };
		ID3D11ShaderResourceView* beds[] = { a_fine.cellMap[a_fine.currentCellMap].srv.get(), cellMap[currentCellMap].srv.get() };
		context->CSSetShaderResources(RESTRICT_BED_SLOT, 2, beds);
		ID3D11UnorderedAccessView* uavs[] = { depth[currentDepth ^ 1].uav.get(), velocity[currentVelocity ^ 1].uav.get() };
		Dispatch(context, restrictCS.get(), srvs, uavs);
		currentDepth ^= 1;
		currentVelocity ^= 1;
		EndStep(context);
	}

	bool ShallowWaterSolver::WriteOutputs(ID3D11DeviceContext* context)
	{
		if (!HasResources())
			return false;
		// Last frame's surface for motion vectors; when nothing steps it equals this frame's, so nothing moves
		context->CopyResource(previousSurface.texture.get(), surface.texture.get());
		if (!outputCS || !stepped)
			return false;

		ID3D11Buffer* cbs[] = { gridConstants.get(), waterConstants.get() };
		context->CSSetConstantBuffers(0, 2, cbs);
		ID3D11ShaderResourceView* srvs[] = { depth[currentDepth].srv.get(), velocity[currentVelocity].srv.get(), cellMap[currentCellMap].srv.get(), foam[currentFoam].srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { surface.uav.get(), flow.uav.get() };
		BindShared(context);  // the map, the brinks (where a plane ends at a crest), A6's body levels
		ID3D11ShaderResourceView* noiseSRVs[] = { noise[0].srv.get(), noise[1].srv.get() };
		context->CSSetShaderResources(NOISE_SLOT, 2, noiseSRVs);
		Dispatch(context, outputCS.get(), srvs, uavs);
		EndStep(context);
		return true;
	}

	bool ShallowWaterSolver::ReadState(ID3D11Device* a_device, ID3D11DeviceContext* a_context, std::vector<float>& a_depth, std::vector<float>& a_cellMap,
		std::vector<float>& a_velocity, std::vector<std::uint16_t>& a_surface) const
	{
		const auto read = [&](ID3D11Texture2D* a_texture, std::uint32_t a_bytesPerTexel, void* a_out) {
			if (!a_texture)
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			a_texture->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			if (FAILED(a_device->CreateTexture2D(&desc, nullptr, staging.put())))
				return false;
			a_context->CopyResource(staging.get(), a_texture);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)))
				return false;
			const std::size_t row = std::size_t(desc.Width) * a_bytesPerTexel;
			for (std::uint32_t y = 0; y < desc.Height; ++y)
				std::memcpy(static_cast<std::uint8_t*>(a_out) + y * row, static_cast<const std::uint8_t*>(mapped.pData) + std::size_t(y) * mapped.RowPitch, row);
			a_context->Unmap(staging.get(), 0);
			return true;
		};
		const std::size_t n = std::size_t(resolution) * resolution;
		if (n == 0)
			return false;
		a_depth.resize(n);
		a_cellMap.resize(n * 2);
		a_velocity.resize(n * 2);
		a_surface.resize(n * 4);
		return read(depth[currentDepth].texture.get(), 4, a_depth.data()) && read(cellMap[currentCellMap].texture.get(), 8, a_cellMap.data()) &&
		       read(velocity[currentVelocity].texture.get(), 8, a_velocity.data()) && read(surface.texture.get(), 8, a_surface.data());
	}
}
