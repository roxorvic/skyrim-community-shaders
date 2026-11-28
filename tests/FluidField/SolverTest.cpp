// Fluid Field fog solver referee.
//
// Runs the real FogSolver and its HLSL on a WARP (software) D3D11 device over made-up ground and checks the layer's rules
// (fog-v3.md): fog is conserved, a bowl fills level up to Pool Depth, fog spills off a ledge but never climbs onto it,
// rocks take fog only from higher ground, a push conserves fog, fog under an overhang lies apart from the fog on it, and
// where no tile is resident the bed is the loaded landscape, the stir carries and sleeps, and beds rebuilt only where the
// ground changed equal a full rebuild.
//
// Exit code 0 = every case passed, 1 = a case failed, 2 = setup failure.

#include "FluidField/FogSolver.h"
#include "FluidField/Fogginess.h"

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#if !defined(FLUIDFIELD_SHADER_DIR) || !defined(FLUIDFIELD_COMMON_SHADER_DIR)
#	error "FLUIDFIELD_SHADER_DIR and FLUIDFIELD_COMMON_SHADER_DIR must point at the Ground Fog and the common shaders"
#endif

namespace
{
	using FluidFieldSim::FogGround;
	using FluidFieldSim::FogLayerParams;
	using FluidFieldSim::FogMovers;
	using FluidFieldSim::FogSolver;
	using FluidFieldSim::Mover;
	using FluidFieldSim::StepParams;

	constexpr std::uint32_t N = 64;     // Cells a side
	constexpr float CELL = 16.0f;       // 2 x 2 ground texels a cell
	constexpr int TEXELS = 1024;        // The ground tiles' resident texture
	constexpr float DT = 1.0f / 30.0f;  // The longest frame the game steps
	enum : std::uint32_t
	{
		MAY_FORM = 1,
		ROCK = 2,
		WATER = 8
	};

	/** @brief Resolves `#include "FluidField/..."` against the features' shader roots, which the game merges into one folder. */
	class ShaderInclude final : public ID3DInclude
	{
	public:
		explicit ShaderInclude(std::vector<std::filesystem::path> a_roots) :
			roots(std::move(a_roots)) {}

		HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR fileName, LPCVOID, LPCVOID* data, UINT* bytes) override
		{
			std::ifstream file;
			for (const auto& root : roots) {
				file.open(root / fileName, std::ios::binary);
				if (file.is_open())
					break;
				file.clear();
			}
			if (!file.is_open())
				return E_FAIL;
			auto* buffer = new std::string(std::istreambuf_iterator<char>(file), {});
			*data = buffer->data();
			*bytes = static_cast<UINT>(buffer->size());
			open.push_back(buffer);
			return S_OK;
		}

		HRESULT __stdcall Close(LPCVOID data) override
		{
			auto it = std::ranges::find_if(open, [&](std::string* s) { return s->data() == data; });
			if (it != open.end()) {
				delete *it;
				open.erase(it);
			}
			return S_OK;
		}

	private:
		std::vector<std::filesystem::path> roots;
		std::vector<std::string*> open;
	};

	struct Gpu
	{
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
	};

	ID3D11ComputeShader* CompileShader(ID3D11Device* device, const std::vector<std::filesystem::path>& roots, const wchar_t* fileName)
	{
		ShaderInclude include(roots);
		winrt::com_ptr<ID3DBlob> blob, errors;
		const auto path = roots.front() / L"FluidField" / fileName;
		const HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, &include, "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.put(), errors.put());
		if (FAILED(hr)) {
			std::fprintf(stderr, "Compile failed: %ls\n%s\n", path.c_str(), errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
			return nullptr;
		}
		ID3D11ComputeShader* shader = nullptr;
		if (FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader)))
			return nullptr;
		return shader;
	}

	using GroundFn = std::function<std::pair<float, std::uint32_t>(float, float)>;

	/** @brief One run: the top (height, flags) per 8-unit texel from a_ground, and the floor under an overhang from a_lower. */
	struct Run
	{
		const Gpu& gpu;
		FogSolver& solver;
		winrt::com_ptr<ID3D11Texture2D> tiles;
		winrt::com_ptr<ID3D11ShaderResourceView> tilesSRV;
		FogGround ground;

		Run(const Gpu& a_gpu, FogSolver& a_solver, const GroundFn& a_ground, const GroundFn& a_lower = {}) :
			gpu(a_gpu), solver(a_solver)
		{
			std::vector<float> texels(static_cast<std::size_t>(TEXELS) * TEXELS * 4);
			for (int y = 0; y < TEXELS; y++)
				for (int x = 0; x < TEXELS; x++) {
					const float wx = (x + 0.5f) * 8.0f, wy = (y + 0.5f) * 8.0f;
					const auto [height, flags] = a_ground(wx, wy);
					const auto [lower, lowerFlags] = a_lower ? a_lower(wx, wy) : std::pair{ -1.0e7f, std::uint32_t{ 0 } };
					float* texel = &texels[(static_cast<std::size_t>(y) * TEXELS + x) * 4];
					texel[0] = height;
					texel[1] = static_cast<float>(flags);
					texel[2] = lower;
					texel[3] = static_cast<float>(lowerFlags);
				}
			const D3D11_TEXTURE2D_DESC desc{ .Width = TEXELS, .Height = TEXELS, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			const D3D11_SUBRESOURCE_DATA data{ .pSysMem = texels.data(), .SysMemPitch = TEXELS * 4 * sizeof(float), .SysMemSlicePitch = 0 };
			winrt::check_hresult(gpu.device->CreateTexture2D(&desc, &data, tiles.put()));
			winrt::check_hresult(gpu.device->CreateShaderResourceView(tiles.get(), nullptr, tilesSRV.put()));
			ground.tiles = tilesSRV.get();
			for (int i = 0; i < 256; i++) {
				ground.slots[i * 4] = i % 16;
				ground.slots[i * 4 + 1] = i / 16;
				ground.slots[i * 4 + 2] = 1;
			}
			solver.Reset();
		}

		void Step(const FogLayerParams& a_layer, int a_steps, std::span<const Mover> a_pushers = {}, float a_dt = DT)
		{
			const StepParams grid{ .gridMin = { 0, 0 }, .cellSize = CELL, .deltaTime = a_dt };
			for (int i = 0; i < a_steps; i++)
				solver.Step(gpu.context.get(), grid, a_layer, ground, FogMovers{ .pushers = a_pushers });
		}

		/** @brief A level's depth per cell. */
		std::vector<float> Depth(std::uint32_t a_level = 0) const { return Read(solver.GetDepthTexture(), 1, a_level); }

		/** @brief Every slice's texels as bytes (a_texelBytes each), for bit-for-bit comparisons. */
		std::vector<std::uint8_t> Bytes(ID3D11Resource* a_texture, std::uint32_t a_texelBytes) const
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::check_hresult(a_texture->QueryInterface(texture.put()));
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			winrt::com_ptr<ID3D11Texture2D> staging;
			winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
			gpu.context->CopyResource(staging.get(), a_texture);
			std::vector<std::uint8_t> out;
			for (std::uint32_t slice = 0; slice < desc.ArraySize; slice++) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				winrt::check_hresult(gpu.context->Map(staging.get(), slice, D3D11_MAP_READ, 0, &mapped));
				for (std::uint32_t y = 0; y < desc.Height; y++) {
					const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch;
					out.insert(out.end(), row, row + desc.Width * a_texelBytes);
				}
				gpu.context->Unmap(staging.get(), slice);
			}
			return out;
		}

		/** @brief The texture's first channel per cell (a_channels floats a texel) in one array slice. */
		std::vector<float> Read(ID3D11Texture2D* a_texture, std::uint32_t a_channels, std::uint32_t a_slice) const
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_texture->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			winrt::com_ptr<ID3D11Texture2D> staging;
			winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
			gpu.context->CopyResource(staging.get(), a_texture);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			winrt::check_hresult(gpu.context->Map(staging.get(), a_slice, D3D11_MAP_READ, 0, &mapped));
			std::vector<float> out(static_cast<std::size_t>(N) * N);
			for (std::uint32_t y = 0; y < N; y++)
				for (std::uint32_t x = 0; x < N; x++)
					out[y * N + x] = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch)[x * a_channels];
			gpu.context->Unmap(staging.get(), a_slice);
			return out;
		}
	};

	float Sum(const std::vector<float>& a_depth)
	{
		double sum = 0.0;
		for (const float d : a_depth)
			sum += d;
		return static_cast<float>(sum);
	}

	bool Check(const char* a_case, bool a_pass, const std::string& a_detail)
	{
		std::printf("%-40s %s  %s\n", a_case, a_pass ? "ok  " : "FAIL", a_detail.c_str());
		return a_pass;
	}

	/** @brief Only gravity, damping and the fog it starts with. */
	FogLayerParams Closed()
	{
		FogLayerParams layer;
		layer.sourceRate = 0.0f;
		layer.evaporateRate = 0.0f;
		layer.drift = 0.0f;
		return layer;
	}

	std::size_t At(int x, int y) { return static_cast<std::size_t>(y) * N + x; }
}

int main(int argc, char** argv)
{
	const std::vector<std::filesystem::path> roots = argc > 1 ? std::vector<std::filesystem::path>{ argv[1] } : std::vector<std::filesystem::path>{ FLUIDFIELD_SHADER_DIR, FLUIDFIELD_COMMON_SHADER_DIR };
	Gpu gpu;
	const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, gpu.device.put(), nullptr, gpu.context.put()))) {
		std::fprintf(stderr, "No WARP device\n");
		return 2;
	}
	FogSolver solver;
	try {
		solver.CreateResources(gpu.device.get(), N, nullptr);
	} catch (const winrt::hresult_error&) {
		std::fprintf(stderr, "Could not create the solver's textures\n");
		return 2;
	}
	if (!solver.CompileShaders([&](const wchar_t* name) { return CompileShader(gpu.device.get(), roots, name); }))
		return 2;

	bool pass = true;
	const float centre = N * CELL * 0.5f;

	// 1. Conservation: a bowl, its fog sloshing round with nothing added or taken
	{
		Run run(gpu, solver, [&](float x, float y) { return std::pair{ 0.002f * ((x - centre) * (x - centre) + (y - centre) * (y - centre)), std::uint32_t{ MAY_FORM } }; });
		run.Step(Closed(), 1);
		const float before = Sum(run.Depth(0)) + Sum(run.Depth(1));
		run.Step(Closed(), 300);
		const float after = Sum(run.Depth(0)) + Sum(run.Depth(1));
		pass &= Check("1. conserved", before > 0.0f && std::abs(after - before) <= 1e-3f * before, std::format("{:.2f} -> {:.2f}", before, after));
	}

	// 2. A bowl fills level and stops at Pool Depth: the settled fog drains into it, the excess evaporates
	{
		FogLayerParams layer = Closed();
		layer.evaporateRate = 3.0f;
		layer.gravity = 300.0f;  // Stiffer than the game's, so it levels within the run
		layer.fluxDamping = 1.5f;
		Run run(gpu, solver, [&](float x, float y) { return std::pair{ 0.0005f * ((x - centre) * (x - centre) + (y - centre) * (y - centre)), std::uint32_t{ MAY_FORM } }; });
		run.Step(layer, 1500);
		const auto depth = run.Depth();
		const float middle = depth[At(N / 2, N / 2)];
		// The pool: cells whose ground lies under the middle's surface; its surface level across them
		float lowest = 1e30f, highest = -1e30f;
		for (int y = 0; y < static_cast<int>(N); y++)
			for (int x = 0; x < static_cast<int>(N); x++) {
				const float wx = (x + 0.5f) * CELL - centre, wy = (y + 0.5f) * CELL - centre;
				const float bed = 0.0005f * (wx * wx + wy * wy);
				if (bed < middle - 10.0f) {
					lowest = std::min(lowest, bed + depth[At(x, y)]);
					highest = std::max(highest, bed + depth[At(x, y)]);
				}
			}
		pass &= Check("2. bowl fills to Pool Depth", middle > layer.poolDepth * 0.85f && middle < layer.poolDepth * 1.15f, std::format("middle {:.1f} (pool {:.0f})", middle, layer.poolDepth));
		pass &= Check("2. pool surface level", highest - lowest < 4.0f, std::format("surface spread {:.2f}", highest - lowest));
	}

	// 3. A ledge 100 units high along x = centre: fog on the floor never climbs it; fog on top spills over the brink
	{
		const auto ledge = [&](std::uint32_t a_topFlags, std::uint32_t a_floorFlags) {
			return [=](float x, float) { return x < centre ? std::pair{ 100.0f, a_topFlags } : std::pair{ 0.0f, a_floorFlags }; };
		};
		{
			FogLayerParams layer = Closed();
			layer.groundThickness = 60.0f;  // Deep enough to climb it if it could
			layer.poolDepth = 60.0f;
			Run run(gpu, solver, ledge(0, MAY_FORM));
			run.Step(layer, 300);
			const auto depth = run.Depth();
			float onTop = 0.0f;
			for (int y = 0; y < static_cast<int>(N); y++)
				for (int x = 0; x < static_cast<int>(N) / 2; x++)
					onTop = std::max(onTop, depth[At(x, y)]);
			pass &= Check("3. floor fog never climbs the ledge", onTop < 1e-4f, std::format("most on top {:.5f}", onTop));
		}
		{
			Run run(gpu, solver, ledge(MAY_FORM, 0));
			run.Step(Closed(), 150);
			const auto depth = run.Depth();
			const float below = depth[At(N / 2 + 1, N / 2)];
			pass &= Check("3. top fog spills over the brink", below > 0.5f, std::format("at the foot {:.2f}", below));
		}
	}

	// 4. A rock 30 high: deep fog beside it never enters; fog from a plateau higher than its top lands on it
	{
		const float rockMin = centre - 64.0f, rockMax = centre + 64.0f;
		const auto inRock = [&](float x, float y) { return x > rockMin && x < rockMax && y > rockMin && y < rockMax; };
		{
			FogLayerParams layer = Closed();
			layer.groundThickness = 50.0f;
			layer.poolDepth = 50.0f;
			Run run(gpu, solver, [&](float x, float y) { return inRock(x, y) ? std::pair{ 30.0f, std::uint32_t{ ROCK } } : std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			run.Step(layer, 300);
			const auto depth = run.Depth();
			pass &= Check("4. fog beside a rock never enters", depth[At(N / 2, N / 2)] < 1e-4f, std::format("on the rock {:.5f}", depth[At(N / 2, N / 2)]));
		}
		{
			// The plateau (west of the rock, 60 high) carries fog; the floor round both carries none
			Run run(gpu, solver, [&](float x, float y) {
				if (inRock(x, y))
					return std::pair{ 30.0f, std::uint32_t{ ROCK } };
				if (x <= rockMin && x > rockMin - 160.0f && y > rockMin && y < rockMax)
					return std::pair{ 60.0f, std::uint32_t{ MAY_FORM } };
				return std::pair{ 0.0f, std::uint32_t{ 0 } };
			});
			run.Step(Closed(), 60);
			const auto depth = run.Depth();
			float onRock = 0.0f;
			for (int y = 0; y < static_cast<int>(N); y++)
				for (int x = 0; x < static_cast<int>(N); x++)
					if (inRock((x + 0.5f) * CELL, (y + 0.5f) * CELL))
						onRock = std::max(onRock, depth[At(x, y)]);
			pass &= Check("4. higher fog lands on the rock", onRock > 0.1f, std::format("most on the rock {:.2f}", onRock));
		}
	}

	// 5. A push conserves fog: it piles in front of the mover and thins behind it
	{
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(Closed(), 1);
		const float before = Sum(run.Depth());
		const Mover mover{ .from = { centre - 8.0f, centre }, .to = { centre + 8.0f, centre }, .radius = 24.0f, .shove = 150.0f, .velocity = { 200.0f, 0.0f }, .cut = 0.0f, .bottom = 0.0f, .top = 100.0f, .pad = 0.0f };
		run.Step(Closed(), 20, std::span(&mover, 1));
		const auto depth = run.Depth();
		const float after = Sum(depth);
		const float ahead = depth[At(N / 2 + 3, N / 2)], behind = depth[At(N / 2 - 2, N / 2)];
		pass &= Check("5. a push conserves fog", std::abs(after - before) <= 1e-3f * before, std::format("{:.2f} -> {:.2f}", before, after));
		pass &= Check("5. piles ahead, thins behind", ahead > 20.5f && behind < 19.5f, std::format("ahead {:.2f}, behind {:.2f}", ahead, behind));
	}

	// 6. An overhang 100 high over the middle third, the floor running on under it: fog lies under it, none climbs onto it,
	//    and a mover on top leaves the fog under it alone
	{
		const auto overhang = [&](float x) { return x > centre - 160.0f && x < centre + 160.0f; };
		Run run(
			gpu, solver, [&](float x, float) { return overhang(x) ? std::pair{ 100.0f, std::uint32_t{ 0 } } : std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; },
			[&](float x, float) { return overhang(x) ? std::pair{ 0.0f, std::uint32_t{ MAY_FORM } } : std::pair{ -1.0e7f, std::uint32_t{ 0 } }; });
		run.Step(Closed(), 120);
		const float under = run.Depth(1)[At(N / 2, N / 2)];
		float onTop = 0.0f;
		for (int x = 0; x < static_cast<int>(N); x++)
			onTop = std::max(onTop, overhang((x + 0.5f) * CELL) ? run.Depth(0)[At(x, N / 2)] : 0.0f);
		pass &= Check("6. fog lies under the overhang", under > 15.0f, std::format("under it {:.2f}", under));
		pass &= Check("6. none climbs onto it", onTop < 1e-4f, std::format("most on top {:.5f}", onTop));
		const Mover above{ .from = { centre - 8.0f, centre }, .to = { centre + 8.0f, centre }, .radius = 24.0f, .shove = 150.0f, .velocity = { 200.0f, 0.0f }, .cut = 0.0f, .bottom = 100.0f, .top = 180.0f, .pad = 0.0f };
		run.Step(Closed(), 20, std::span(&above, 1));
		const auto stirred = run.Depth(1);
		Run still(
			gpu, solver, [&](float x, float) { return overhang(x) ? std::pair{ 100.0f, std::uint32_t{ 0 } } : std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; },
			[&](float x, float) { return overhang(x) ? std::pair{ 0.0f, std::uint32_t{ MAY_FORM } } : std::pair{ -1.0e7f, std::uint32_t{ 0 } }; });
		still.Step(Closed(), 140);
		const auto alone = still.Depth(1);
		float moved = 0.0f;
		for (std::size_t i = 0; i < alone.size(); i++)
			moved = std::max(moved, std::abs(stirred[i] - alone[i]));
		pass &= Check("6. a mover on top leaves the fog under it", moved < 0.05f, std::format("most change under it {:.4f}", moved));
	}

	// 7. Where no tile is resident, the bed is the loaded landscape's (the land map: 32-unit texels, 4,096-unit cells)
	{
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.ground.slots = {};
		const auto landHeight = [](float x, float y) { return 300.0f + 0.25f * x - 0.1f * y; };
		std::vector<float> land(1024 * 1024 * 2);
		for (int y = 0; y < 1024; y++)
			for (int x = 0; x < 1024; x++) {
				land[(static_cast<std::size_t>(y) * 1024 + x) * 2] = landHeight((x + 0.5f) * 32.0f, (y + 0.5f) * 32.0f);
				land[(static_cast<std::size_t>(y) * 1024 + x) * 2 + 1] = static_cast<float>(MAY_FORM);
			}
		const D3D11_TEXTURE2D_DESC desc{ .Width = 1024, .Height = 1024, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = land.data(), .SysMemPitch = 1024 * 2 * sizeof(float), .SysMemSlicePitch = 0 };
		winrt::com_ptr<ID3D11Texture2D> landTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> landSRV;
		winrt::check_hresult(gpu.device->CreateTexture2D(&desc, &data, landTexture.put()));
		winrt::check_hresult(gpu.device->CreateShaderResourceView(landTexture.get(), nullptr, landSRV.put()));
		run.ground.land = landSRV.get();
		run.Step(Closed(), 1);
		const auto bed = run.Read(solver.GetBedTexture(), 4, 0);
		// From the second cell in: the first's bilinear reaches texel -1, which wraps to the map's far side
		float worst = 0.0f;
		for (std::uint32_t y = 1; y < N; y++)
			for (std::uint32_t x = 1; x < N; x++)
				worst = std::max(worst, std::abs(bed[y * N + x] - landHeight((x + 0.5f) * CELL, (y + 0.5f) * CELL)));
		pass &= Check("7. no tile: the bed is the land map's", worst < 0.01f, std::format("worst error {:.4f}", worst));
	}

	// 8. The stir (9a/9b): a mover's swing carries the clumps (finite, capped offsets), and they settle once it stops
	{
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		// The longest carried offset, or infinity if any is not finite
		const auto carried = [&] {
			winrt::com_ptr<ID3D11Resource> resource;
			solver.GetCarrySRV()->GetResource(resource.put());
			const auto texture = resource.as<ID3D11Texture2D>();
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			winrt::com_ptr<ID3D11Texture2D> staging;
			winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
			gpu.context->CopyResource(staging.get(), texture.get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			winrt::check_hresult(gpu.context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
			float longest = 0.0f;
			for (std::uint32_t y = 0; y < desc.Height; y++) {
				const auto* row = reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch);
				for (std::uint32_t x = 0; x < desc.Width; x++) {
					const float ox = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2]), oy = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2 + 1]);
					longest = std::isfinite(ox) && std::isfinite(oy) ? std::max(longest, std::hypot(ox, oy)) : std::numeric_limits<float>::infinity();
				}
			}
			gpu.context->Unmap(staging.get(), 0);
			return longest;
		};
		const Mover swing{ .from = { centre - 32.0f, centre }, .to = { centre + 32.0f, centre }, .radius = 24.0f, .shove = 150.0f, .velocity = { 0.0f, 300.0f }, .cut = 0.0f, .bottom = 0.0f, .top = 100.0f, .pad = 0.0f };
		run.Step(Closed(), 30, std::span(&swing, 1));
		const float stirred = carried();
		run.Step(Closed(), 300);
		const float settled = carried();
		pass &= Check("8. a swing carries the clumps", stirred > 2.0f && stirred <= 160.5f, std::format("longest offset {:.1f}", stirred));
		pass &= Check("8. carried clumps settle", settled < 0.25f * stirred, std::format("{:.1f} after 10 s", settled));
		// 9d: idle past STIR_SLEEP_SECONDS the stir sleeps with its fields zeroed; a swing wakes it at once
		run.Step(Closed(), 450);
		const float asleep = carried();
		run.Step(Closed(), 30, std::span(&swing, 1));
		const float woken = carried();
		pass &= Check("8. the stir sleeps, a swing wakes it", asleep == 0.0f && woken > 2.0f, std::format("asleep {:.2f}, woken {:.1f}", asleep, woken));
	}

	// 9. 6a: beds, draw floors and flow targets rebuilt only where the ground changed equal a full rebuild, after a scroll
	//    and after a tile upload
	{
		FogSolver reference;
		try {
			reference.CreateResources(gpu.device.get(), N, nullptr);
		} catch (const winrt::hresult_error&) {
			return 2;
		}
		if (!reference.CompileShaders([&](const wchar_t* name) { return CompileShader(gpu.device.get(), roots, name); }))
			return 2;
		// Terraces a level apart, rock blocks and an overhang band: every kind of target
		const auto terraces = [](float x, float y) {
			const int step = (static_cast<int>(x / 40.0f) + static_cast<int>(y / 56.0f)) % 3;
			const bool rock = static_cast<int>(x / 72.0f) % 5 == 2 && static_cast<int>(y / 72.0f) % 4 == 1;
			return std::pair{ step * 30.0f + (rock ? 40.0f : 0.0f), rock ? std::uint32_t{ ROCK } : std::uint32_t{ MAY_FORM } };
		};
		const auto band = [](float, float y) { return y > 300.0f && y < 420.0f ? std::pair{ -60.0f, std::uint32_t{ MAY_FORM } } : std::pair{ -1.0e7f, std::uint32_t{ 0 } }; };
		Run run(gpu, solver, terraces, band);
		// Every texel and slice of two textures of the same layout
		const auto same = [&](ID3D11Texture2D* a_texture, ID3D11Texture2D* a_other, std::uint32_t a_bytes) {
			std::vector<std::uint8_t> sides[2];
			ID3D11Texture2D* textures[2] = { a_texture, a_other };
			for (int k = 0; k < 2; k++) {
				D3D11_TEXTURE2D_DESC desc{};
				textures[k]->GetDesc(&desc);
				desc.Usage = D3D11_USAGE_STAGING;
				desc.BindFlags = 0;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				winrt::com_ptr<ID3D11Texture2D> staging;
				winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
				gpu.context->CopyResource(staging.get(), textures[k]);
				for (std::uint32_t slice = 0; slice < desc.ArraySize; slice++) {
					D3D11_MAPPED_SUBRESOURCE mapped{};
					winrt::check_hresult(gpu.context->Map(staging.get(), slice, D3D11_MAP_READ, 0, &mapped));
					for (std::uint32_t y = 0; y < desc.Height; y++) {
						const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch;
						sides[k].insert(sides[k].end(), row, row + desc.Width * a_bytes);
					}
					gpu.context->Unmap(staging.get(), slice);
				}
			}
			return sides[0] == sides[1];
		};
		const auto matches = [&] {
			return same(solver.GetBedTexture(), reference.GetBedTexture(), 16) && same(solver.GetDrawFloorTexture(), reference.GetDrawFloorTexture(), 8) &&
			       same(solver.GetTargetsTexture(), reference.GetTargetsTexture(), 4);
		};
		const auto step = [&](FogSolver& a_solver, std::int32_t a_x, std::int32_t a_y) {
			a_solver.Step(gpu.context.get(), StepParams{ .gridMin = { a_x, a_y }, .cellSize = CELL, .deltaTime = DT }, Closed(), run.ground);
		};
		step(solver, 0, 0);
		step(solver, 5, 3);
		reference.Reset();
		step(reference, 5, 3);
		const bool scrolled = matches();
		// Tile (0, 0) uploads again, raised in a disc: its slot's serial moves on
		std::vector<float> texels(128 * 128 * 4);
		for (int y = 0; y < 128; y++)
			for (int x = 0; x < 128; x++) {
				const float wx = (x + 0.5f) * 8.0f, wy = (y + 0.5f) * 8.0f;
				const auto [height, flags] = terraces(wx, wy);
				const auto [lower, lowerFlags] = band(wx, wy);
				float* texel = &texels[(static_cast<std::size_t>(y) * 128 + x) * 4];
				texel[0] = height + (std::hypot(wx - 500.0f, wy - 600.0f) < 200.0f ? 50.0f : 0.0f);
				texel[1] = static_cast<float>(flags);
				texel[2] = lower;
				texel[3] = static_cast<float>(lowerFlags);
			}
		const D3D11_BOX box{ .left = 0, .top = 0, .front = 0, .right = 128, .bottom = 128, .back = 1 };
		gpu.context->UpdateSubresource(run.tiles.get(), 0, &box, texels.data(), 128 * 4 * sizeof(float), 0);
		run.ground.slots[3]++;
		step(solver, 5, 3);
		const bool stale = matches();
		reference.Reset();
		step(reference, 5, 3);
		const bool uploaded = matches();
		pass &= Check("9. incremental beds equal a full rebuild", scrolled && uploaded && !stale, std::format("after a scroll {}, after an upload {}", scrolled ? "equal" : "DIFFER", uploaded ? "equal" : "DIFFER"));
		// 5m3: a step with nothing changed keeps all three (its passes are skipped); a 20 degree wind turn leaves the beds and
		//      the targets' bits 0-23 alone, moves the exposure (24-31) and equals a full rebuild
		const auto windStep = [&](FogSolver& a_solver, float a_angle) {
			FogLayerParams layer = Closed();
			layer.wind[0] = 35.0f * std::cos(a_angle);
			layer.wind[1] = 35.0f * std::sin(a_angle);
			a_solver.Step(gpu.context.get(), StepParams{ .gridMin = { 5, 3 }, .cellSize = CELL, .deltaTime = DT }, layer, run.ground);
		};
		windStep(solver, 0.0f);
		const auto beds = run.Bytes(solver.GetBedTexture(), 16), floors = run.Bytes(solver.GetDrawFloorTexture(), 8), targets = run.Bytes(solver.GetTargetsTexture(), 4);
		windStep(solver, 0.0f);
		const bool still = run.Bytes(solver.GetBedTexture(), 16) == beds && run.Bytes(solver.GetDrawFloorTexture(), 8) == floors && run.Bytes(solver.GetTargetsTexture(), 4) == targets;
		windStep(solver, 0.349f);
		const auto turned = run.Bytes(solver.GetTargetsTexture(), 4);
		const bool bedsKept = run.Bytes(solver.GetBedTexture(), 16) == beds && run.Bytes(solver.GetDrawFloorTexture(), 8) == floors;
		int lowChanged = 0, exposureChanged = 0;
		for (std::size_t i = 0; i < turned.size(); i += 4) {
			lowChanged += turned[i] != targets[i] || turned[i + 1] != targets[i + 1] || turned[i + 2] != targets[i + 2];
			exposureChanged += turned[i + 3] != targets[i + 3];
		}
		reference.Reset();
		windStep(reference, 0.349f);
		const bool asFull = matches();
		pass &= Check("9. a still step and a wind turn", still && bedsKept && lowChanged == 0 && exposureChanged > 0 && asFull,
			std::format("still step {}; turn: beds {}, {} cells' bits 0-23 and {} cells' exposure changed, {} a full rebuild", still ? "kept" : "CHANGED", bedsKept ? "kept" : "CHANGED", lowChanged, exposureChanged, asFull ? "equal to" : "DIFFER from"));
	}

	// 10. 4z6: shedding. Shed stays within -1..1, changes smoothly and alternates; a wide push with it parts the fog to one
	//     side, then the other, and is no sharper than without it
	{
		float most = 0.0f, jump = 0.0f;
		int flips = 0;
		for (int i = 1; i <= 10000; i++) {
			const float a = FluidFieldSim::Shed((i - 1) * 0.01f, 7u), b = FluidFieldSim::Shed(i * 0.01f, 7u);
			most = std::max(most, std::abs(b));
			jump = std::max(jump, std::abs(b - a));
			flips += (a < 0.0f) != (b < 0.0f) ? 1 : 0;
		}
		pass &= Check("10. shedding alternates smoothly", most <= 1.0f && jump < 0.1f && flips >= 80 && flips <= 120, std::format("most {:.2f}, largest step {:.3f}, {} sign changes in 100 lobes", most, jump, flips));
		// A horse-wide body at a run across the middle, 2 s, in the game's ambient drift: its sharpest curvature and how
		// lopsided its wake is
		FogLayerParams drifting = Closed();
		drifting.drift = 25.0f;
		const auto ride = [&](bool a_shed) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			run.Step(drifting, 1);
			float sharpest = 0.0f, lobes = 0.0f, x = 200.0f;
			std::vector<float> depth;
			for (int i = 0; i < 60; i++) {
				lobes += 0.4f * 360.0f / 220.0f * DT;
				const Mover body{ .from = { x, centre }, .to = { x + 360.0f * DT, centre }, .radius = 110.0f, .shove = 150.0f, .velocity = { 28.8f, 0.0f }, .cut = 0.0f, .bottom = 0.0f, .top = 200.0f, .pad = a_shed ? FluidFieldSim::Shed(lobes, 3u) : 0.0f };
				x += 360.0f * DT;
				run.Step(drifting, 1, std::span(&body, 1));
				depth = run.Depth();
				for (int cy = 1; cy < static_cast<int>(N) - 1; cy++)
					for (int cx = 1; cx < static_cast<int>(N) - 1; cx++)
						sharpest = std::max(sharpest, std::abs(4.0f * depth[At(cx, cy)] - depth[At(cx + 1, cy)] - depth[At(cx - 1, cy)] - depth[At(cx, cy + 1)] - depth[At(cx, cy - 1)]));
			}
			float lopsided = 0.0f, moved = 0.0f;
			for (int cy = 0; cy < static_cast<int>(N); cy++)
				for (int cx = 0; cx < static_cast<int>(N); cx++) {
					lopsided += std::abs(depth[At(cx, cy)] - depth[At(cx, static_cast<int>(N) - 1 - cy)]);
					moved += std::abs(depth[At(cx, cy)] - 20.0f);
				}
			return std::pair{ sharpest, lopsided / std::max(moved, 1e-3f) };
		};
		const auto [steadySharpest, steadyLopsided] = ride(false);
		const auto [shedSharpest, shedLopsided] = ride(true);
		pass &= Check("10. a shedding wake is lopsided", shedLopsided > 1.5f * steadyLopsided, std::format("lopsided {:.3f} steady, {:.3f} shedding", steadyLopsided, shedLopsided));
		pass &= Check("10. shedding sharpens nothing", shedSharpest <= steadySharpest, std::format("sharpest {:.3f} steady, {:.3f} shedding", steadySharpest, shedSharpest));
	}

	// 11. 5c4: fog pools at the feet of walls and deepest in an inner corner, conserved, softly (no spike), and none climbs
	//     onto the walls' tops. Walls 100 high along x < 160 and y < 160 round a flat floor
	{
		FogLayerParams layer = Closed();
		layer.gravity = 300.0f;  // Stiffer than the game's, so it settles within the run (as case 2)
		layer.fluxDamping = 1.5f;
		Run run(gpu, solver, [&](float x, float y) { return x < 160.0f || y < 160.0f ? std::pair{ 100.0f, std::uint32_t{ 0 } } : std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(layer, 1);
		const float before = Sum(run.Depth());
		run.Step(layer, 1500);
		const auto depth = run.Depth();
		const float after = Sum(depth);
		// Cells 10..: the floor; along y = 40 the wall at x 9 and the open floor from x 20
		const float corner = depth[At(10, 10)], foot = depth[At(10, 40)], out1 = depth[At(11, 40)], open = depth[At(30, 40)];
		float onTop = 0.0f, sharpest = 0.0f;
		for (int y = 0; y < static_cast<int>(N); y++)
			for (int x = 0; x < static_cast<int>(N); x++) {
				if (x < 10 || y < 10)
					onTop = std::max(onTop, depth[At(x, y)]);
				else if (x > 10 && y > 10 && x < static_cast<int>(N) - 1 && y < static_cast<int>(N) - 1)
					sharpest = std::max(sharpest, std::abs(4.0f * depth[At(x, y)] - depth[At(x + 1, y)] - depth[At(x - 1, y)] - depth[At(x, y + 1)] - depth[At(x, y - 1)]));
			}
		const float pool = 0.5f * layer.groundThickness;  // FogFluxCS WALL_POOL
		pass &= Check("11. pooling at walls conserves fog", std::abs(after - before) <= 1e-3f * before, std::format("{:.2f} -> {:.2f}", before, after));
		pass &= Check("11. deeper at a wall's foot, most in a corner", corner > foot && foot > out1 && out1 > open && foot - open > 0.4f * pool && foot - open < 0.8f * pool,
			std::format("corner {:.2f}, foot {:.2f}, a cell out {:.2f}, open floor {:.2f}", corner, foot, out1, open));
		pass &= Check("11. soft (no spike), none on the tops", sharpest < 0.5f * pool && onTop < 1e-4f, std::format("sharpest {:.3f}, most on top {:.5f}", sharpest, onTop));
	}

	// 12. 5f2: the stir and the flow on alternate frames, each over the step's time, end where whole steps end, bit for bit
	{
		const Mover mover{ .from = { centre - 8.0f, centre }, .to = { centre + 8.0f, centre }, .radius = 24.0f, .shove = 150.0f, .velocity = { 200.0f, 0.0f }, .cut = 0.2f, .bottom = 0.0f, .top = 100.0f, .pad = 0.0f };
		const auto ride = [&](bool a_split) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			const StepParams grid{ .gridMin = { 0, 0 }, .cellSize = CELL, .deltaTime = DT };
			const FogMovers movers{ .pushers = std::span(&mover, 1) };
			for (int i = 0; i < 30; i++) {
				if (!a_split)
					solver.Step(gpu.context.get(), grid, Closed(), run.ground, movers);
				else
					for (const auto part : { FogSolver::Part::Stir, FogSolver::Part::Flow })
						solver.Step(gpu.context.get(), grid, Closed(), run.ground, movers, [](const char*, auto&& a_run) { a_run(); }, part);
			}
			winrt::com_ptr<ID3D11Resource> carry;
			solver.GetCarrySRV()->GetResource(carry.put());
			return std::pair{ run.Bytes(solver.GetDepthTexture(), 4), run.Bytes(carry.get(), 4) };
		};
		const auto whole = ride(false), split = ride(true);
		const auto carried = std::ranges::count_if(whole.second, [](std::uint8_t b) { return b != 0; });
		pass &= Check("12. split steps end as whole ones", whole == split && carried > 0, std::format("depth {}, carry {} (carry bytes set {})", whole.first == split.first ? "equal" : "DIFFER", whole.second == split.second ? "equal" : "DIFFER", carried));
	}

	// 13. 5g: ground that has just arrived is held at the settled field (Ground Thickness on a flat); grown or not yet
	//     arrived, it is not
	{
		const auto seed = [&](float a_youth) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			for (int i = 0; i < 256; i++)
				run.ground.slots[i * 4 + 2] = 0;
			run.Step(Closed(), 1);  // no ground resident: closed, no fog
			for (int i = 0; i < 256; i++)
				run.ground.slots[i * 4 + 2] = 1;
			run.ground.slotYouth.fill(a_youth);
			run.ground.landYouth.fill(a_youth);
			run.ground.anyYoung = a_youth > 0.0f && a_youth <= 1.0f;
			run.Step(Closed(), 1);
			return run.Depth()[At(N / 2, N / 2)];
		};
		const float young = seed(0.5f), grown = seed(0.0f), none = seed(2.0f);
		pass &= Check("13. new ground is seeded", std::abs(young - 20.0f) < 1e-3f && grown == 0.0f && none == 0.0f, std::format("new {:.3f}, grown {:.3f}, not yet {:.3f}", young, grown, none));
	}

	// 14. 5g: new ground's fog grows: the draw's column is the depth times what has grown, the depth itself untouched
	{
		const auto half = [](std::uint16_t a_h) {
			const std::uint32_t sign = (a_h & 0x8000u) << 16, exponent = (a_h >> 10) & 0x1Fu, mantissa = a_h & 0x3FFu;
			const std::uint32_t bits = exponent == 0 ? sign : sign | ((exponent + 112u) << 23) | (mantissa << 13);  // no denormals here
			return std::bit_cast<float>(bits);
		};
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(Closed(), 1);
		const auto drawn = [&] {
			const auto bytes = run.Bytes(solver.GetColumnTexture(), 8);
			std::uint16_t x;
			std::memcpy(&x, &bytes[(static_cast<std::size_t>(N / 2) * N + N / 2) * 8], 2);
			return half(x) / std::max(run.Depth()[At(N / 2, N / 2)], 1e-6f);
		};
		const float grown = drawn();
		run.ground.slotYouth.fill(0.5f);  // smoothstep 0.5: half grown
		run.ground.landYouth.fill(0.5f);  // growth takes the earlier of a tile's and its land cell's arrival
		run.ground.anyYoung = true;
		run.Step(Closed(), 1);
		const float growing = drawn();
		pass &= Check("14. new ground's fog grows", grown == 1.0f && std::abs(growing - 0.5f) < 1e-3f, std::format("drawn share grown {:.4f}, half grown {:.4f}", grown, growing));
	}

	// 15. 5j: the fogginess (Fogginess.h, CPU): none at a clear midday, exactly; thickest just after dawn, half through the night;
	//     a fog weather thinned only a little at midday; winter most, then autumn, spring, summer; vanilla's fog weather
	//     foggy, its clear and rain weathers not (fog distance, max, wind from Skyrim.esm). 5n6: in vanilla's climate
	//     (SkyrimClimate: sunrise 5:30-10:00, sunset 16:00-20:30, so DayHours' night end 5:00, night start 21:00) the fog
	//     rises from 3:00 to its peak at 6:00 and is gone by 9:30 (it peaked at 8:00, the sunrise colours' peak + 0.5)
	{
		namespace F = FluidFieldSim::Fogginess;
		const auto hour = [](float a_hour) { return F::Hour(a_hour, 5.0f, 16.0f, 21.0f); };
		const float clearNoon = F::Combine(hour(12.0f), 0.0f, F::Season(0.5f), F::WindThin(0.1f));
		const float foggyNoon = F::Combine(hour(12.0f), 1.0f, 1.0f, 0.0f);
		pass &= Check("15. fogginess by the hour", clearNoon == 0.0f && hour(6.0f) == 1.0f && hour(2.0f) == F::NIGHT && hour(23.0f) == F::NIGHT && std::abs(foggyNoon - 0.8f) < 1e-6f,
			std::format("clear noon {}, dawn {:.2f}, 02:00 {:.2f}, foggy noon {:.3f}", clearNoon, hour(6.0f), hour(2.0f), foggyNoon));
		pass &= Check("15. the morning in vanilla's climate", hour(3.0f) == F::NIGHT && hour(5.0f) > hour(4.0f) && std::abs(hour(8.0f) - 0.39f) < 0.01f && hour(9.5f) == 0.0f,
			std::format("03:00 {:.2f}, 04:00 {:.2f}, 05:00 {:.2f}, 06:00 {:.2f}, 07:00 {:.2f}, 08:00 {:.2f}, 09:00 {:.2f}, 09:30 {:.2f}", hour(3.0f), hour(4.0f), hour(5.0f), hour(6.0f), hour(7.0f), hour(8.0f), hour(9.0f), hour(9.5f)));
		pass &= Check("15. winter, autumn, spring, summer", F::Season(0.5f) > F::Season(9.5f) && F::Season(9.5f) > F::Season(3.5f) && F::Season(3.5f) > F::Season(6.5f),
			std::format("{:.2f} {:.2f} {:.2f} {:.2f}", F::Season(0.5f), F::Season(9.5f), F::Season(3.5f), F::Season(6.5f)));
		const float fog = F::Weather(F::WeatherKind(2, 0.95f), 13.0f / 255.0f, 25000.0f, 0.0f, 1.0f);
		const float clear = F::Weather(F::WeatherKind(1, 0.85f), 25.0f / 255.0f, 80000.0f, 0.0f, 1.0f);
		const float rain = F::Weather(F::WeatherKind(4, 0.90f), 25.0f / 255.0f, 15000.0f, 0.5f, 1.0f);
		pass &= Check("15. fog weathers foggy, others not", fog > 0.9f && clear == 0.0f && rain < 0.15f, std::format("SkyrimFog {:.2f}, SkyrimClear {:.2f}, SkyrimOvercastRain {:.2f}", fog, clear, rain));
	}

	// 16. 5j: the fogginess on a flat at the game's rates: seeded with what the live sim settles to (no pop), held there; at 0
	//     (a clear midday) none is left anywhere within 4 s
	{
		FogLayerParams layer;
		layer.drift = 0.0f;
		layer.fogginess = 0.8f;  // a fog weather's midday: 0.9 of Ground Thickness on the least receptive ground
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(layer, 1);
		const float seeded = run.Depth()[At(N / 2, N / 2)];
		run.Step(layer, 300);
		const float held = run.Depth()[At(N / 2, N / 2)];
		layer.fogginess = 0.0f;
		run.Step(layer, 120);
		const auto cleared = run.Depth();
		const float most = *std::ranges::max_element(cleared);
		pass &= Check("16. seeded as it settles, and held", std::abs(seeded - 18.0f) < 1e-3f && std::abs(held - seeded) < 0.05f, std::format("seeded {:.3f}, after 10 s {:.3f} (expected 18)", seeded, held));
		pass &= Check("16. none at fogginess 0", most < 0.01f, std::format("most left {:.5f}", most));
	}

	// 17. 5j: a hollow 40 deep in a flat: as the fogginess rises from 0 it fills before the flat; as it falls it clears last
	{
		FogLayerParams layer;
		layer.drift = 0.0f;
		layer.fogginess = 0.0f;
		Run run(gpu, solver, [&](float x, float y) {
			const float r = std::sqrt((x - centre) * (x - centre) + (y - centre) * (y - centre));
			return std::pair{ r < 160.0f ? -20.0f * (1.0f + std::cos(r / 160.0f * 3.14159265f)) : 0.0f, std::uint32_t{ MAY_FORM } };
		});
		run.Step(layer, 1);
		int hollowIn = -1, flatIn = -1, hollowOut = -1, flatOut = -1;
		for (int i = 0; i < 1200; i++) {
			layer.fogginess = i < 600 ? i / 600.0f : 1.0f - (i - 600) / 600.0f;
			run.Step(layer, 1);
			const auto depth = run.Depth();
			const float hollow = depth[At(N / 2, N / 2)], flat = depth[At(4, 4)];
			if (i < 600) {
				hollowIn = hollowIn < 0 && hollow > 1.0f ? i : hollowIn;
				flatIn = flatIn < 0 && flat > 1.0f ? i : flatIn;
			} else {
				hollowOut = hollow > 1.0f ? i : hollowOut;
				flatOut = flat > 1.0f ? i : flatOut;
			}
		}
		pass &= Check("17. a hollow fills first, clears last", hollowIn >= 0 && flatIn > hollowIn && hollowOut > flatOut, std::format("over 1 u at step {} (hollow) and {} (flat); last over it {} and {}", hollowIn, flatIn, hollowOut, flatOut));
	}

	// 18. 5j: the land's receptivity (packed over the land map's flags, GroundTiles::UpdateLand) orders the fog where no tile
	//     is resident: at fogginess 0.5 the wholly receptive half holds Ground Thickness, the other the least receptive share;
	//     snow-covered land by the season's snow share (Fogginess::SnowShare: winter most), its beds rebuilt when it changes
	{
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.ground.slots = {};
		std::vector<float> land(1024 * 1024 * 2);
		for (int y = 0; y < 1024; y++)
			for (int x = 0; x < 1024; x++)
				land[(static_cast<std::size_t>(y) * 1024 + x) * 2 + 1] = static_cast<float>(MAY_FORM) + (x < 16 ? 16.0f * 255.0f : 0.0f) + (y < 8 ? 4096.0f * 255.0f : 0.0f);
		const D3D11_TEXTURE2D_DESC desc{ .Width = 1024, .Height = 1024, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32_FLOAT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = land.data(), .SysMemPitch = 1024 * 2 * sizeof(float), .SysMemSlicePitch = 0 };
		winrt::com_ptr<ID3D11Texture2D> landTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> landSRV;
		winrt::check_hresult(gpu.device->CreateTexture2D(&desc, &data, landTexture.put()));
		winrt::check_hresult(gpu.device->CreateShaderResourceView(landTexture.get(), nullptr, landSRV.put()));
		run.ground.land = landSRV.get();
		FogLayerParams layer = Closed();
		layer.fogginess = 0.5f;
		run.Step(layer, 1);
		const auto depth = run.Depth();
		const float receptive = depth[At(10, N / 2)], open = depth[At(54, N / 2)];
		pass &= Check("18. the land's receptivity orders it", std::abs(receptive - 20.0f) < 1e-3f && std::abs(open - 6.0f) < 1e-3f, std::format("receptive {:.3f} (20), open {:.3f} (6)", receptive, open));
		// Snow (y < 256 u) away from the receptive half: its bed's share (Bed.y) by the season's snow share, rebuilt on a change
		const auto snowBed = [&] {
			const auto bytes = run.Bytes(solver.GetBedTexture(), 16);
			float y;
			std::memcpy(&y, &bytes[(static_cast<std::size_t>(5) * N + 54) * 16 + 4], 4);
			return y;
		};
		namespace F = FluidFieldSim::Fogginess;
		layer.snowShare = F::SnowShare(0);
		run.Step(layer, 1);
		const float winter = snowBed();
		layer.snowShare = F::SnowShare(6);
		run.Step(layer, 1);
		const float summer = snowBed();
		pass &= Check("18. snow by the season, rebuilt", std::abs(winter - F::SNOW_SHARE) < 0.01f && std::abs(summer - std::max(0.3f, F::SnowShare(6))) < 0.01f && F::SnowShare(0) > F::SnowShare(9) && F::SnowShare(9) > F::SnowShare(3) && F::SnowShare(3) > F::SnowShare(6),
			std::format("snow's bed share in winter {:.3f}, in summer {:.3f}", winter, summer));
	}

	// 19. 5j: still water forms its own layer, half Ground Thickness; where the weather's fog over it is thicker it takes that,
	//     never both; indoors (waterForms off) none. A pond of still water (no flowing water in the land map) at the game's rates
	{
		const auto pond = [&](float a_fogginess, float a_weatherFog, bool a_forms = true) {
			FogLayerParams layer;
			layer.drift = 0.0f;
			layer.fogginess = a_fogginess;
			layer.weatherFog = a_weatherFog;
			layer.waterForms = a_forms;
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ WATER } }; });
			run.Step(layer, 1);
			const float seeded = run.Depth()[At(N / 2, N / 2)];
			run.Step(layer, 300);
			return std::pair{ seeded, run.Depth()[At(N / 2, N / 2)] };
		};
		const auto [ownSeeded, own] = pond(1.0f, 0.0f);
		const auto [bothSeeded, both] = pond(1.0f, 1.0f);
		const auto [noneSeeded, none] = pond(0.0f, 0.0f);
		const auto [indoorSeeded, indoor] = pond(1.0f, 0.0f, false);
		pass &= Check("19. still water's own layer", std::abs(ownSeeded - 10.0f) < 1e-3f && std::abs(own - 10.0f) < 0.05f && none < 1e-4f, std::format("{:.3f} seeded, {:.3f} after 10 s (10); at fogginess 0 {:.4f}", ownSeeded, own, none));
		pass &= Check("19. none on water indoors", indoorSeeded == 0.0f && indoor == 0.0f, std::format("{:.4f} seeded, {:.4f} after 10 s", indoorSeeded, indoor));
		pass &= Check("19. the thicker of it and the weather's", std::abs(bothSeeded - 20.0f) < 1e-3f && std::abs(both - 20.0f) < 0.05f, std::format("{:.3f} seeded, {:.3f} after 10 s (20, not 30)", bothSeeded, both));
	}

	// 20. 5k2: spells by element: fog destroyed in 2 s (closed layer: only cuts remove fog) by a still stream (300 u, r 24) and
	//     by a blast (r 96, fading over 0.4 s), against the old ones (0.3, 200; 0.6, 900): fire 1.5x (a blast 1.31x at most),
	//     shock 0.75x, frost 0.5x
	{
		const auto destroyed = [&](float a_cut, float a_shove, bool a_blast) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			run.Step(Closed(), 1);
			const float before = Sum(run.Depth());
			for (int i = 0; i < 60; i++) {
				const float fade = a_blast ? std::max(1.0f - i * DT / 0.4f, 0.0f) : 1.0f;
				const Mover m{ .from = { centre - (a_blast ? 0.0f : 150.0f), centre }, .to = { centre + (a_blast ? 0.0f : 150.0f), centre }, .radius = a_blast ? 96.0f : 24.0f, .shove = a_shove * fade, .velocity = { 0.0f, 0.0f }, .cut = a_cut * fade, .bottom = -100.0f, .top = 100.0f, .pad = 0.0f };
				run.Step(Closed(), 1, fade > 0.0f ? std::span(&m, 1) : std::span<const Mover>());
			}
			return before - Sum(run.Depth());
		};
		const float stream = destroyed(0.3f, 200.0f, false), blast = destroyed(0.6f, 900.0f, true);
		float ratios[2][3];
		for (int e = 0; e < 3; e++) {
			ratios[0][e] = destroyed(FluidFieldSim::SPELL_RESPONSE[e].cut, FluidFieldSim::SPELL_RESPONSE[e].shove, false) / stream;
			ratios[1][e] = destroyed(FluidFieldSim::BLAST_RESPONSE[e].cut, FluidFieldSim::BLAST_RESPONSE[e].shove, true) / blast;
		}
		const auto within = [](float a_ratio, float a_want) { return std::abs(a_ratio / a_want - 1.0f) <= 0.1f; };
		pass &= Check("20. a spell's wake clears by its element", within(ratios[0][0], 1.5f) && within(ratios[0][1], 0.75f) && within(ratios[0][2], 0.5f), std::format("fire {:.2f}, shock {:.2f}, frost {:.2f} of the old", ratios[0][0], ratios[0][1], ratios[0][2]));
		pass &= Check("20. a blast clears by its element", within(ratios[1][0], 1.31f) && within(ratios[1][1], 0.75f) && within(ratios[1][2], 0.5f), std::format("fire {:.2f}, shock {:.2f}, frost {:.2f} of the old", ratios[1][0], ratios[1][1], ratios[1][2]));
	}

	// 26. 5l1: a 20 deg incline at the game's 12 u cells (over 8 u texels): the draw floor follows the slope with no cell-to-cell
	//     zigzag (before, the texels' plain mean sat 2 u off each cell's centre, alternately: stripes on every slope)
	{
		const float rise = std::tan(20.0f * 3.14159265f / 180.0f);
		Run run(gpu, solver, [&](float x, float) { return std::pair{ x * rise, std::uint32_t{ MAY_FORM } }; });
		const StepParams grid{ .gridMin = { 0, 0 }, .cellSize = 12.0f, .deltaTime = DT };
		solver.Step(gpu.context.get(), grid, Closed(), run.ground, FogMovers{});
		const auto drawn = run.Read(solver.GetDrawFloorTexture(), 2, 0);
		float zigzag = 0.0f, error = 0.0f;
		for (int cx = 1; cx + 1 < static_cast<int>(N); cx++) {
			const auto at = [&](int x) { return drawn[At(x, N / 2)]; };
			zigzag = std::max(zigzag, std::abs(at(cx + 1) - 2.0f * at(cx) + at(cx - 1)));
			error = std::max(error, std::abs(at(cx) - (cx + 0.5f) * 12.0f * rise));
		}
		pass &= Check("26. a slope's draw floor has no zigzag", zigzag < 0.05f && error < 0.05f, std::format("largest second difference {:.3f} u, off the slope {:.3f} u", zigzag, error));
	}

	// 21. 5k4: a rock (60 high, r 48) in a 35 u/s wind at the game's rates: its lee (up to 400 u downwind) is no balder than the
	//     open beside it, within 1.5x (before, the uniform tilt emptied it and forming could not refill it: test-5i-analysis 6)
	{
		FogLayerParams layer;
		layer.drift = 0.0f;
		layer.wind[0] = 35.0f;
		const float rockX = 300.0f, rockR = 48.0f;
		Run run(gpu, solver, [&](float x, float y) {
			const bool rock = std::hypot(x - rockX, y - centre) < rockR;
			return std::pair{ rock ? 60.0f : 0.0f, std::uint32_t{ rock ? ROCK : MAY_FORM } };
		});
		run.Step(layer, 900);
		const auto depth = run.Depth();
		int lee = 0, leeBare = 0, open = 0, openBare = 0;
		for (int cy = 0; cy < static_cast<int>(N); cy++)
			for (int cx = 0; cx < static_cast<int>(N); cx++) {
				const float x = (cx + 0.5f) * CELL, y = (cy + 0.5f) * CELL;
				if (x < rockX + rockR + 16.0f || x > rockX + rockR + 400.0f)
					continue;
				const bool bare = depth[At(cx, cy)] <= 0.5f * layer.groundThickness;
				if (std::abs(y - centre) < rockR) {
					lee++;
					leeBare += bare;
				} else if (std::abs(y - centre) > 4.0f * rockR && y > 64.0f && y < N * CELL - 64.0f) {
					open++;
					openBare += bare;
				}
			}
		const float leeShare = static_cast<float>(leeBare) / static_cast<float>(std::max(lee, 1)), openShare = static_cast<float>(openBare) / static_cast<float>(std::max(open, 1));
		pass &= Check("21. a rock's lee keeps its fog in the wind", leeShare <= 1.5f * openShare + 0.02f, std::format("thinner than half: lee {:.2f}, open {:.2f}", leeShare, openShare));
	}

	// 22. 5l2, 5n1: Sparks cleared more than Flames: in game (TEMP 5l2) Sparks reached 523 u, Flames 173 u, Frostbite 32 u
	//     (its 3D a puff, frost no shove: it moved no fog). 5n1: every concentration stream reaches 175 u along its aim, r 26,
	//     its element's STREAM_RESPONSE: shock clears 0.74x what fire does in 2 s, frost parts the fog it hardly clears
	{
		const auto stream = [&](const FluidFieldSim::SpellResponse& a_response, float a_radius, float a_length) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			run.Step(Closed(), 1);
			const auto before = run.Depth();
			const Mover m{ .from = { centre - 0.5f * a_length, centre }, .to = { centre + 0.5f * a_length, centre }, .radius = a_radius, .shove = a_response.shove, .velocity = { 0.0f, 0.0f }, .cut = a_response.cut, .bottom = -100.0f, .top = 100.0f, .pad = 0.0f };
			for (int i = 0; i < 60; i++)
				run.Step(Closed(), 1, std::span(&m, 1));
			const auto after = run.Depth();
			int halved = 0;
			for (std::size_t i = 0; i < after.size(); i++)
				halved += after[i] < 0.5f * before[i];
			return std::pair{ Sum(before) - Sum(after), halved };
		};
		const auto& spell = FluidFieldSim::SPELL_RESPONSE;
		const auto& streams = FluidFieldSim::STREAM_RESPONSE;
		const float oldRatio = stream(spell[1], 24.0f, 523.0f).first / stream(spell[0], 24.0f, 173.0f).first;
		const auto fire = stream(streams[0], 26.0f, 175.0f), shock = stream(streams[1], 26.0f, 175.0f), frost = stream(streams[2], 26.0f, 175.0f);
		const int oldFrost = stream(spell[2], 24.0f, 32.0f).second;
		const float newRatio = shock.first / fire.first;
		pass &= Check("22. Sparks under Flames at one reach", oldRatio > 1.0f && std::abs(newRatio / 0.74f - 1.0f) <= 0.1f, std::format("Sparks over Flames: 5l {:.2f}, 5n {:.2f} (0.74 wanted)", oldRatio, newRatio));
		pass &= Check("22. Frostbite parts the fog", oldFrost == 0 && frost.second >= 0.4f * fire.second && frost.first <= 0.1f * fire.first,
			std::format("cells under half: 5l {}, 5n {} (fire {}); destroyed {:.2f} of fire's", oldFrost, frost.second, fire.second, frost.first / fire.first));
		// 5n2: a bolt (Chain Lightning's 491 u) seen for one step, and held BOLT_SECONDS fading, 1 s after it struck
		const auto bolt = [&](float a_hold) {
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			run.Step(Closed(), 1);
			const auto before = run.Depth();
			for (int i = 0; i < 30; i++) {
				const float fade = 1.0f - i * DT / a_hold;
				const Mover m{ .from = { centre - 245.0f, centre }, .to = { centre + 245.0f, centre }, .radius = 26.0f, .shove = streams[1].shove * fade, .velocity = { 0.0f, 0.0f }, .cut = streams[1].cut * fade, .bottom = -100.0f, .top = 100.0f, .pad = 0.0f };
				run.Step(Closed(), 1, fade > 0.0f ? std::span(&m, 1) : std::span<const Mover>());
			}
			return Sum(before) - Sum(run.Depth());
		};
		const float once = bolt(DT), held = bolt(FluidFieldSim::BOLT_SECONDS);
		pass &= Check("22. a bolt registers", held >= 1.5f * once, std::format("destroyed in 1 s: one step {:.0f}, held {:.0f}", once, held));
	}

	// 23. 5l3: hard rain on a flat at the test's rates for 20 s, at 30 and at 60 steps a second: the share of the dry layer it
	//     leaves is the same at both (each struck cell dented once a tick, not once a step)
	{
		const auto kept = [&](float a_rain, float a_dt) {
			FogLayerParams layer;
			layer.drift = 0.0f;
			layer.rain = a_rain;
			Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
			const int steps = static_cast<int>(std::round(20.0f / a_dt));
			for (int i = 0; i < steps; i++) {
				layer.time = static_cast<float>(i) * a_dt;
				run.Step(layer, 1, {}, a_dt);
			}
			return Sum(run.Depth());
		};
		const float dry = kept(0.0f, DT), at30 = kept(1.0f, DT) / dry, at60 = kept(1.0f, 0.5f * DT) / dry;
		pass &= Check("23. rain dents alike at any frame rate", std::abs(at60 / at30 - 1.0f) < 0.05f, std::format("kept {:.2f} at 30 steps a second, {:.2f} at 60", at30, at60));
	}

	// 24. 5l4: the wind's thinning where it blows: case 21's rock and wind, WindStrip 0.5, 30 s: the open settles near half the
	//     calm layer, unevenly (the gusts), the lee holds more
	{
		const auto field = [&](float a_strip) {
			FogLayerParams layer;
			layer.drift = 0.0f;
			layer.wind[0] = 35.0f;
			layer.windStrip = a_strip;
			Run run(gpu, solver, [&](float x, float y) {
				const bool rock = std::hypot(x - 300.0f, y - centre) < 48.0f;
				return std::pair{ rock ? 60.0f : 0.0f, std::uint32_t{ rock ? ROCK : MAY_FORM } };
			});
			for (int i = 0; i < 900; i++) {
				layer.time = static_cast<float>(i) * DT;
				layer.windPhase = layer.time * 1.0f;
				run.Step(layer, 1);
			}
			return run.Depth();
		};
		const auto calm = field(0.0f), windy = field(0.5f);
		float open = 0.0f, lee = 0.0f, least = 1e9f, most = 0.0f;
		int opens = 0, lees = 0;
		for (int cy = 0; cy < static_cast<int>(N); cy++)
			for (int cx = 0; cx < static_cast<int>(N); cx++) {
				const float x = (cx + 0.5f) * CELL, y = (cy + 0.5f) * CELL;
				if (x < 364.0f || x > 700.0f || calm[At(cx, cy)] <= 0.0f)
					continue;
				const float share = windy[At(cx, cy)] / calm[At(cx, cy)];
				if (std::abs(y - centre) < 48.0f) {
					lee += share;
					lees++;
				} else if (std::abs(y - centre) > 192.0f && y > 64.0f && y < N * CELL - 64.0f) {
					open += share;
					opens++;
					least = std::min(least, share);
					most = std::max(most, share);
				}
			}
		open /= static_cast<float>(std::max(opens, 1));
		lee /= static_cast<float>(std::max(lees, 1));
		pass &= Check("24. the wind thins where it blows", std::abs(open - 0.5f) < 0.1f && lee > open, std::format("open {:.2f} of calm ({:.2f} to {:.2f}), lee {:.2f}", open, least, most, lee));
	}

	// 25. 5l13: the sun dries what it shines on: a flat, the sun on its west half (GroundFogCS's LightFar w, 64 u texels), SunDry
	//     SUN_DRY (5n7: 2), 30 s: the sunlit fog settles near 1 / (1 + SUN_DRY) of the shade's, a soft edge between
	//     (no step a cell over 0.15 of the shade's: half of it over a 64 u texel's 4 cells is 0.125); 5n7: in vanilla's climate it
	//     dries from 7:00, fully from 9:00 to the sunset's start (16:00), none by its peak (18:30)
	{
		std::vector<std::uint32_t> sunTexels(512 * 512, 0);
		for (int y = 0; y < 512; y++)
			for (int x = 0; x < 8; x++)
				sunTexels[static_cast<std::size_t>(y) * 512 + x] = 0xFF000000u;
		const D3D11_TEXTURE2D_DESC desc{ .Width = 512, .Height = 512, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = sunTexels.data(), .SysMemPitch = 512 * 4, .SysMemSlicePitch = 0 };
		winrt::com_ptr<ID3D11Texture2D> sunTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> sunSRV;
		winrt::check_hresult(gpu.device->CreateTexture2D(&desc, &data, sunTexture.put()));
		winrt::check_hresult(gpu.device->CreateShaderResourceView(sunTexture.get(), nullptr, sunSRV.put()));
		FogLayerParams layer;
		layer.drift = 0.0f;
		namespace F = FluidFieldSim::Fogginess;
		layer.sunDry = F::SUN_DRY;
		layer.sunLight = sunSRV.get();
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(layer, 900);
		const auto depth = run.Depth();
		const float sunny = depth[At(N / 8, N / 2)], shade = depth[At(N * 7 / 8, N / 2)];
		float sharpest = 0.0f;
		for (int cx = 1; cx < static_cast<int>(N); cx++)
			sharpest = std::max(sharpest, std::abs(depth[At(cx, N / 2)] - depth[At(cx - 1, N / 2)]));
		pass &= Check("25. the sun dries what it shines on", std::abs(sunny / shade - 1.0f / (1.0f + F::SUN_DRY)) < 0.08f && sharpest < 0.15f * shade, std::format("sunlit {:.2f} of the shade's ({:.2f} wanted), sharpest step a cell {:.2f} of it", sunny / shade, 1.0f / (1.0f + F::SUN_DRY), sharpest / shade));
		const auto sunDay = [&](float a_hour) { return F::SunDay(a_hour, 5.0f, 16.0f, 18.5f); };
		pass &= Check("25. the sun's hours in vanilla's climate", sunDay(7.0f) == 0.0f && sunDay(8.0f) == 0.5f && sunDay(9.0f) == 1.0f && sunDay(16.0f) == 1.0f && sunDay(18.5f) == 0.0f,
			std::format("07:00 {:.2f}, 08:00 {:.2f}, 09:00 {:.2f}, 12:00 {:.2f}, 17:00 {:.2f}, 18:30 {:.2f}", sunDay(7.0f), sunDay(8.0f), sunDay(9.0f), sunDay(12.0f), sunDay(17.0f), sunDay(18.5f)));
	}

	// 27. 5m4: how long the field takes to drain at fogginess 0, which the idle skip waits for (FluidFieldGroundFog IDLE_AFTER):
	//     a hollow 40 deep in a flat at the game's rates (Ground Thickness 13, Pool Depth 27, Ease In 20 s), settled at full
	//     fogginess, then at 0: seconds until no cell of either level holds 1e-3, stepping at 30 and at 60 a second
	{
		const auto drained = [&](float a_dt) {
			FogLayerParams layer;
			layer.drift = 0.0f;
			layer.groundThickness = 13.0f;
			layer.poolDepth = 27.0f;
			layer.sourceRate = 1.0f / 20.0f;
			Run run(gpu, solver, [&](float x, float y) { return std::pair{ -40.0f * std::max(1.0f - std::hypot(x - centre, y - centre) / 200.0f, 0.0f), std::uint32_t{ MAY_FORM } }; });
			const auto most = [&] {
				const auto top = run.Depth(0), lower = run.Depth(1);
				return std::max(*std::ranges::max_element(top), *std::ranges::max_element(lower));
			};
			run.Step(layer, static_cast<int>(std::round(30.0f / a_dt)), {}, a_dt);
			const float full = most();
			layer.fogginess = 0.0f;
			int steps = 0;
			for (float left = full; left >= 1e-3f && steps < static_cast<int>(20.0f / a_dt); steps++) {
				run.Step(layer, 1, {}, a_dt);
				left = most();
			}
			return std::pair{ static_cast<float>(steps) * a_dt, full };
		};
		const auto [at30, full] = drained(DT);
		const float at60 = drained(0.5f * DT).first;
		pass &= Check("27. the field drains at fogginess 0", std::max(at30, at60) <= 6.0f, std::format("from {:.1f} deep to under 1e-3 in {:.2f} s at 30 steps a second, {:.2f} s at 60", full, at30, at60));
	}

	// 28. 5n3: a blast's shockwave (ShockRing, R 240) on a closed layer, 1 s: it moves the fog, destroys none; R/2 to R is
	//     swept bare and the fog piles 1.5 to 2 R out (where the ring ends: test-5l-analysis section 2)
	{
		Run run(gpu, solver, [&](float, float) { return std::pair{ 0.0f, std::uint32_t{ MAY_FORM } }; });
		run.Step(Closed(), 1);
		const float R = 240.0f;
		const auto start = run.Depth();
		for (int i = 0; i < 30; i++) {
			std::vector<Mover> ring;
			FluidFieldSim::ShockRing(centre, centre, -R, R, R, i * DT, 1.0f, ring);
			run.Step(Closed(), 1, ring);
		}
		const auto depth = run.Depth();
		double band[5]{}, count[5]{};
		for (int cy = 0; cy < static_cast<int>(N); cy++)
			for (int cx = 0; cx < static_cast<int>(N); cx++) {
				const float r = std::hypot((cx + 0.5f) * CELL - centre, (cy + 0.5f) * CELL - centre) / R;
				const int b = r < 0.5f ? 0 : r < 1.0f ? 1 :
				                         r < 1.5f     ? 2 :
				                         r < 2.0f     ? 3 :
				                                        4;
				band[b] += depth[At(cx, cy)];
				count[b]++;
			}
		const float swept = static_cast<float>(band[1] / count[1]), piled = static_cast<float>(band[3] / count[3]), was = start[At(0, 0)];
		pass &= Check("28. a shockwave moves the fog out", std::abs(Sum(depth) - Sum(start)) <= 1e-3f * Sum(start) && swept < 1.0f && piled > was,
			std::format("{:.2f} -> {:.2f}; mean depth within R/2 {:.2f}, R/2 to R {:.2f}, R to 1.5 R {:.2f}, 1.5 to 2 R {:.2f}, past {:.2f} (from {:.2f})", Sum(start), Sum(depth), band[0] / count[0], swept, band[2] / count[2], piled, band[4] / count[4], was));
	}

	std::printf("%s\n", pass ? "All cases passed" : "Some cases FAILED");
	return pass ? 0 : 1;
}
