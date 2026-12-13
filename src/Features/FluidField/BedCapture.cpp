#include "BedCapture.h"

#include "EngineGrid.h"
#include "Globals.h"
#include "MeshCut.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/D3D.h"
#include "WaterSurfaces.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <initializer_list>

namespace FluidFieldSim
{
	namespace
	{
		// GetSize() omits the land data (TEXCOORD2/3), so land vertices are 8 bytes wider (RenderDoc 1206_233906)
		uint32_t VertexStride(RE::BSGraphics::VertexDesc& a_desc)
		{
			return a_desc.GetSize() + (a_desc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_LANDDATA) ? 8u : 0u);
		}

		constexpr uint32_t MAX_DEPTH = 32;
		// Movable statics (rapids rocks are one FX reference with its whitewater) are bed too, judged per shape by
		// IsBedGeometry; waterfall bodies are opaque but water, so they stay out (false: statics only, rapids out too)
		constexpr bool BED_MOVABLE_STATIC = true;
		constexpr float CELL_SIZE = 4096.0f;
		constexpr uint32_t DRAW_MIRRORED = 1;
		constexpr uint32_t DRAW_MESH = 2;

		/** @brief Mirrors DrawCB in BedCapture.hlsli. */
		struct DrawData
		{
			float rows[3][4];
			uint32_t flags;
			uint32_t pad[3];
		};
		static_assert(sizeof(DrawData) == 64);

		/** @brief Mirrors TileCB in BedCapture.hlsli. */
		struct TileData
		{
			float tileMin[2];
			float tileSize;
			float clipMargin;
			int32_t tileLattice[2];
			float latticeSpacing;
			uint32_t supersample;
			uint32_t mapRes;
			float mapSpacing;
			uint32_t obstacleRes;
			uint32_t tilePoints;
		};
		static_assert(sizeof(TileData) == 48);

		int32_t FloorDiv(float a_value, float a_size)
		{
			return static_cast<int32_t>(std::floor(a_value / a_size));
		}

		/** @brief Some node of the reference's 3D has collision on a layer that is bed: trees, clutter and markers are not. */
		bool HasBedCollision(RE::NiAVObject* a_object, uint32_t a_depth = 0)
		{
			if (!a_object || a_depth > MAX_DEPTH)
				return false;
			if (a_object->collisionObject && BedCapture::IsBedLayer(a_object->GetCollisionLayer()))
				return true;
			if (auto* node = a_object->AsNode()) {
				for (const auto& child : node->GetChildren()) {
					if (HasBedCollision(child.get(), a_depth + 1))
						return true;
				}
			}
			return false;
		}

		uint64_t CellKey(int32_t a_x, int32_t a_y)
		{
			return (static_cast<uint64_t>(static_cast<uint32_t>(a_x)) << 32) | static_cast<uint32_t>(a_y);
		}

		void Name(ID3D11DeviceChild* a_object, const char* a_name)
		{
			Util::SetResourceName(a_object, "%s", a_name);
		}

		constexpr uint64_t INTERIOR_KEY = ~0ull;
		constexpr uint64_t PERSISTENT_KEY = ~0ull - 1;

		/** @brief Null when there is no land or all four quadrants are drawable, else why not. */
		const char* LandWait(const RE::TESObjectLAND* a_land)
		{
			if (!a_land)
				return nullptr;
			if (!a_land->loadedData)
				return "land: no loaded data";
			for (uint32_t q = 0; q < 4; q++) {
				const auto* quadrant = GetLandQuadrant(*a_land->loadedData, q);
				if (!quadrant)
					return "land: quadrant missing";
				const auto* renderer = quadrant->GetGeometryRuntimeData().rendererData;
				if (!renderer)
					return "land: no renderer data";
				if (!renderer->vertexBuffer || !renderer->indexBuffer)
					return "land: no GPU buffers";
				if (quadrant->GetTrishapeRuntimeData().triangleCount == 0)
					return "land: no triangles";
				if (!quadrant->parent)
					return "land: not on the scene graph";
				if (!(quadrant->worldBound.radius > 0.0f))
					return "land: not placed";
			}
			return nullptr;
		}

		template <size_t N, class T>
		void ReleaseAll(T* (&a_array)[N])
		{
			for (auto*& item : a_array) {
				if (item)
					item->Release();
				item = nullptr;
			}
		}

		/**
		 * @brief Exactly the pipeline state CaptureTile and Update bind, saved before and put back after.
		 * IA: layout, topology, VB0, IB. VS, GS, HS, DS, PS: shader; VS and PS CB0-1; PS SRV0. RS: state, viewports.
		 * OM: RTVs, DSV, depth-stencil and blend state, UAVs (the capture unbinds all of them). CS: shader, CB1, SRV0, UAV0-6.
		 * Keep in sync with CaptureTile's bindings.
		 */
		struct CaptureStateBackup
		{
			CaptureStateBackup() = default;
			CaptureStateBackup(const CaptureStateBackup&) = delete;
			CaptureStateBackup& operator=(const CaptureStateBackup&) = delete;
			~CaptureStateBackup()
			{
				ReleaseAll(vsCBs), ReleaseAll(psCBs), ReleaseAll(psSRV), ReleaseAll(csCB), ReleaseAll(csSRV), ReleaseAll(csUAVs), ReleaseAll(rtvs), ReleaseAll(omUAVs);
				for (auto* object : std::initializer_list<IUnknown*>{ layout, vb, ib, vs, gs, hs, ds, ps, rs, dss, blend, dsv, cs })
					if (object)
						object->Release();
			}

			ID3D11InputLayout* layout = nullptr;
			D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
			ID3D11Buffer *vb = nullptr, *ib = nullptr;
			UINT vbStride = 0, vbOffset = 0, ibOffset = 0;
			DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
			ID3D11VertexShader* vs = nullptr;
			ID3D11GeometryShader* gs = nullptr;
			ID3D11HullShader* hs = nullptr;
			ID3D11DomainShader* ds = nullptr;
			ID3D11PixelShader* ps = nullptr;
			ID3D11Buffer* vsCBs[2]{};
			ID3D11Buffer* psCBs[2]{};
			ID3D11ShaderResourceView* psSRV[1]{};
			ID3D11RasterizerState* rs = nullptr;
			UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			ID3D11DepthStencilState* dss = nullptr;
			UINT stencilRef = 0;
			ID3D11BlendState* blend = nullptr;
			FLOAT blendFactor[4]{};
			UINT sampleMask = 0;
			ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ID3D11DepthStencilView* dsv = nullptr;
			ID3D11UnorderedAccessView* omUAVs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
			ID3D11ComputeShader* cs = nullptr;
			ID3D11Buffer* csCB[1]{};
			ID3D11ShaderResourceView* csSRV[1]{};
			ID3D11UnorderedAccessView* csUAVs[7]{};

			void Save(ID3D11DeviceContext* c)
			{
				c->IAGetInputLayout(&layout);
				c->IAGetPrimitiveTopology(&topology);
				c->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
				c->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
				c->VSGetShader(&vs, nullptr, nullptr);
				c->GSGetShader(&gs, nullptr, nullptr);
				c->HSGetShader(&hs, nullptr, nullptr);
				c->DSGetShader(&ds, nullptr, nullptr);
				c->PSGetShader(&ps, nullptr, nullptr);
				c->VSGetConstantBuffers(0, 2, vsCBs);
				c->PSGetConstantBuffers(0, 2, psCBs);
				c->PSGetShaderResources(0, 1, psSRV);
				c->RSGetState(&rs);
				c->RSGetViewports(&viewportCount, viewports);
				c->OMGetDepthStencilState(&dss, &stencilRef);
				c->OMGetBlendState(&blend, blendFactor, &sampleMask);
				c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
				c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, omUAVs);
				c->CSGetShader(&cs, nullptr, nullptr);
				c->CSGetConstantBuffers(1, 1, csCB);
				c->CSGetShaderResources(0, 1, csSRV);
				c->CSGetUnorderedAccessViews(0, 7, csUAVs);
			}

			void Restore(ID3D11DeviceContext* c)
			{
				c->IASetInputLayout(layout);
				c->IASetPrimitiveTopology(topology);
				c->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
				c->IASetIndexBuffer(ib, ibFormat, ibOffset);
				c->VSSetShader(vs, nullptr, 0);
				c->GSSetShader(gs, nullptr, 0);
				c->HSSetShader(hs, nullptr, 0);
				c->DSSetShader(ds, nullptr, 0);
				c->PSSetShader(ps, nullptr, 0);
				c->VSSetConstantBuffers(0, 2, vsCBs);
				c->PSSetConstantBuffers(0, 2, psCBs);
				c->PSSetShaderResources(0, 1, psSRV);
				c->RSSetState(rs);
				c->RSSetViewports(viewportCount, viewports);
				c->OMSetDepthStencilState(dss, stencilRef);
				c->OMSetBlendState(blend, blendFactor, sampleMask);
				c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
				// UAVs from slot 0 would overlap the restored RTVs (invalid call), so only restore when something was bound
				if (std::ranges::any_of(omUAVs, [](auto* uav) { return uav != nullptr; }))
					c->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, omUAVs, nullptr);
				c->CSSetShader(cs, nullptr, 0);
				c->CSSetConstantBuffers(1, 1, csCB);
				c->CSSetShaderResources(0, 1, csSRV);
				c->CSSetUnorderedAccessViews(0, 7, csUAVs, nullptr);
			}
		};

		uint64_t Mix(uint64_t a_value)
		{
			a_value = (a_value ^ (a_value >> 30)) * 0xBF58476D1CE4E5B9ull;
			a_value = (a_value ^ (a_value >> 27)) * 0x94D049BB133111EBull;
			return a_value ^ (a_value >> 31);
		}

		bool Overlaps(const BedCapture::Box& a, float a_minX, float a_minY, float a_maxX, float a_maxY)
		{
			return a.minX < a_maxX && a.maxX > a_minX && a.minY < a_maxY && a.maxY > a_minY;
		}
	}

	bool BedCapture::EnsureResources(ID3D11Device* a_device)
	{
		if (vertexShader && pixelShader && resolveShader && belowUAV && aboveUAV && belowHiUAV && aboveHiUAV && landUAV)
			return true;
		const std::filesystem::path root("Data\\Shaders\\FluidField");
		const auto draw = (root / "BedCaptureDraw.hlsl").wstring();
		const auto resolve = (root / "BedResolveCS.hlsl").wstring();
		vertexBlob = nullptr;
		vertexShader.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(draw.c_str(), {}, "vs_5_0", "VSMain", vertexBlob.put())));
		pixelShader.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(draw.c_str(), {}, "ps_5_0", "PSMain")));
		resolveShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(resolve.c_str(), {}, "cs_5_0", "main")));
		if (!vertexShader || !pixelShader || !resolveShader || !vertexBlob) {
			logger::error("[Fluid Field] The bed capture's shaders failed to compile; the bed falls back to the mesh cut");
			ReleaseShaders();
			failed = true;
			return false;
		}

		const uint32_t side = TILE * SUPERSAMPLE;
		const D3D11_TEXTURE2D_DESC texture{ .Width = side, .Height = side, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32_UINT, .SampleDesc = { 1, 0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_UNORDERED_ACCESS };
		const D3D11_UNORDERED_ACCESS_VIEW_DESC view{ .Format = DXGI_FORMAT_R32_UINT, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D };
		bool ok = SUCCEEDED(a_device->CreateTexture2D(&texture, nullptr, belowTexture.put())) && SUCCEEDED(a_device->CreateTexture2D(&texture, nullptr, aboveTexture.put())) &&
		          SUCCEEDED(a_device->CreateUnorderedAccessView(belowTexture.get(), &view, belowUAV.put())) && SUCCEEDED(a_device->CreateUnorderedAccessView(aboveTexture.get(), &view, aboveUAV.put()));
		for (auto [tex, uav] : { std::pair{ &belowHiTexture, &belowHiUAV }, { &aboveHiTexture, &aboveHiUAV }, { &landTexture, &landUAV } })
			ok = ok && SUCCEEDED(a_device->CreateTexture2D(&texture, nullptr, tex->put())) && SUCCEEDED(a_device->CreateUnorderedAccessView(tex->get(), &view, uav->put()));
		const auto constants = [&](uint32_t a_size, winrt::com_ptr<ID3D11Buffer>& a_buffer) {
			const D3D11_BUFFER_DESC desc{ .ByteWidth = a_size, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE };
			return SUCCEEDED(a_device->CreateBuffer(&desc, nullptr, a_buffer.put()));
		};
		ok = ok && constants(sizeof(DrawData), drawCB) && constants(sizeof(TileData), tileCB);
		// Two counters (wet, unknown) the resolve adds to; each capture copies them to a staging slot
		const D3D11_BUFFER_DESC counters{ .ByteWidth = 8, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS };
		const D3D11_UNORDERED_ACCESS_VIEW_DESC counterView{ .Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = { .FirstElement = 0, .NumElements = 2, .Flags = D3D11_BUFFER_UAV_FLAG_RAW } };
		ok = ok && SUCCEEDED(a_device->CreateBuffer(&counters, nullptr, feedbackBuffer.put())) && SUCCEEDED(a_device->CreateUnorderedAccessView(feedbackBuffer.get(), &counterView, feedbackUAV.put()));
		const D3D11_BUFFER_DESC staging{ .ByteWidth = 8, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ };
		for (auto& slot : feedback)
			ok = ok && SUCCEEDED(a_device->CreateBuffer(&staging, nullptr, slot.staging.put()));
		const D3D11_RASTERIZER_DESC rs{ .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .FrontCounterClockwise = FALSE, .DepthClipEnable = TRUE };
		const D3D11_DEPTH_STENCIL_DESC ds{ .DepthEnable = FALSE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, .DepthFunc = D3D11_COMPARISON_ALWAYS };
		ok = ok && SUCCEEDED(a_device->CreateRasterizerState(&rs, rasterizer.put())) && SUCCEEDED(a_device->CreateDepthStencilState(&ds, depthOff.put()));
		if (!ok) {
			logger::error("[Fluid Field] The bed capture's resources could not be created; the bed falls back to the mesh cut");
			Release();
			failed = true;
			return false;
		}
		Name(belowTexture.get(), "FluidField::BedCapture Below");
		Name(aboveTexture.get(), "FluidField::BedCapture Above");
		Name(belowUAV.get(), "FluidField::BedCapture Below UAV");
		Name(aboveUAV.get(), "FluidField::BedCapture Above UAV");
		Name(belowHiTexture.get(), "FluidField::BedCapture Below Hi");
		Name(aboveHiTexture.get(), "FluidField::BedCapture Above Hi");
		Name(landTexture.get(), "FluidField::BedCapture Land");
		Name(belowHiUAV.get(), "FluidField::BedCapture Below Hi UAV");
		Name(aboveHiUAV.get(), "FluidField::BedCapture Above Hi UAV");
		Name(landUAV.get(), "FluidField::BedCapture Land UAV");
		Name(drawCB.get(), "FluidField::BedCapture Draw CB");
		Name(tileCB.get(), "FluidField::BedCapture Tile CB");
		Name(feedbackBuffer.get(), "FluidField::BedCapture Feedback");
		Name(feedbackUAV.get(), "FluidField::BedCapture Feedback UAV");
		for (auto& slot : feedback)
			Name(slot.staging.get(), "FluidField::BedCapture Feedback Staging");
		Name(rasterizer.get(), "FluidField::BedCapture Rasterizer");
		Name(depthOff.get(), "FluidField::BedCapture Depth Off");
		return true;
	}

	ID3D11InputLayout* BedCapture::GetLayout(ID3D11Device* a_device, uint32_t a_positionOffset)
	{
		auto& layout = layouts[a_positionOffset];
		if (!layout) {
			// GPU buffers hold float4 positions whether or not VF_FULLPREC is set (RenderDoc 1206_224407)
			const D3D11_INPUT_ELEMENT_DESC element{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, a_positionOffset, D3D11_INPUT_PER_VERTEX_DATA, 0 };
			if (SUCCEEDED(a_device->CreateInputLayout(&element, 1, vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize(), layout.put())))
				Name(layout.get(), "FluidField::BedCapture Input Layout");
		}
		return layout.get();
	}

	void BedCapture::Invalidate()
	{
		tiles.clear();
		windowTile[0] = windowTile[1] = INT32_MIN;
	}

	void BedCapture::Release()
	{
		belowTexture = nullptr;
		aboveTexture = nullptr;
		belowUAV = nullptr;
		aboveUAV = nullptr;
		belowHiTexture = aboveHiTexture = landTexture = nullptr;
		belowHiUAV = aboveHiUAV = landUAV = nullptr;
		drawCB = nullptr;
		tileCB = nullptr;
		feedbackBuffer = nullptr;
		feedbackUAV = nullptr;
		feedback = {};
		rasterizer = nullptr;
		depthOff = nullptr;
		cellRefs.clear();
		seededWorldspace = nullptr;
		cells.clear();
		waiting.clear();
		shapes.clear();
		pending.clear();
		tiles.clear();
		windowTile[0] = windowTile[1] = INT32_MIN;
		ReleaseShaders();
	}

	void BedCapture::ReleaseShaders()
	{
		vertexShader = nullptr;
		pixelShader = nullptr;
		resolveShader = nullptr;
		vertexBlob = nullptr;
		layouts.clear();
		failed = false;
	}

	bool BedCapture::InWindow(int32_t a_x, int32_t a_y) const
	{
		const int32_t lowX = windowTile[0] - perSide / 2, lowY = windowTile[1] - perSide / 2;
		return a_x >= lowX && a_x < lowX + perSide && a_y >= lowY && a_y < lowY + perSide;
	}

	void BedCapture::SortPending()
	{
		const auto distance = [&](const Tile& t) { return std::max(std::abs(static_cast<float>(t.x) - focus[0]), std::abs(static_cast<float>(t.y) - focus[1])); };
		std::stable_sort(pending.begin(), pending.end(), [&](const Tile& l, const Tile& r) { return distance(l) > distance(r); });
	}

	void BedCapture::QueueWindow(int32_t a_tileX, int32_t a_tileY)
	{
		windowTile[0] = a_tileX;
		windowTile[1] = a_tileY;
		std::erase_if(tiles, [&](const auto& a_entry) { return !InWindow(static_cast<int32_t>(a_entry.first >> 32), static_cast<int32_t>(a_entry.first & 0xFFFFFFFFu)); });
		pending.clear();
		const int32_t lowX = a_tileX - perSide / 2, lowY = a_tileY - perSide / 2;
		for (int32_t y = lowY; y < lowY + perSide; y++) {
			for (int32_t x = lowX; x < lowX + perSide; x++) {
				if (!tiles.contains(TileKey(x, y)))
					pending.push_back({ x, y });
			}
		}
		SortPending();
	}

	void BedCapture::QueueBox(const Box& a_box)
	{
		const int32_t lowX = windowTile[0] - perSide / 2, lowY = windowTile[1] - perSide / 2;
		const int32_t x0 = std::max(FloorDiv(a_box.minX, tileWorld), lowX), x1 = std::min(FloorDiv(a_box.maxX, tileWorld), lowX + perSide - 1);
		const int32_t y0 = std::max(FloorDiv(a_box.minY, tileWorld), lowY), y1 = std::min(FloorDiv(a_box.maxY, tileWorld), lowY + perSide - 1);
		for (int32_t y = y0; y <= y1; y++) {
			for (int32_t x = x0; x <= x1; x++) {
				tiles.erase(TileKey(x, y));
				const bool queued = std::any_of(pending.begin(), pending.end(), [&](const Tile& t) { return t.x == x && t.y == y; });
				if (!queued)
					pending.push_back({ x, y });
			}
		}
	}

	void BedCapture::RefreshCells(const WaterSurfaces& a_water)
	{
		auto* tes = RE::TES::GetSingleton();
		if (!tes)
			return;
		const auto now = std::chrono::steady_clock::now();
		std::unordered_map<uint64_t, CellInfo> found;
		const bool roundRobinDue = frame % ROUND_ROBIN_INTERVAL == 0;
		const uint32_t roundRobinTarget = roundRobin % static_cast<uint32_t>(cells.size() + 1);
		roundRobin += roundRobinDue;
		uint32_t ordinal = 0;
		uint32_t walksLeft = 1;  // Cells that just became ready: one a frame, so a load does not stall
		const auto poll = [&](RE::TESObjectCELL* a_cell, uint64_t a_key, const Box& a_box, const RE::TESObjectLAND* a_land) {
			const auto old = cells.find(a_key);
			CellInfo info = old != cells.end() ? old->second : CellInfo{};
			info.box = a_box;
			const auto* data = a_cell->GetRuntimeData().loadedData;
			if (!a_cell->IsAttached() || !data) {
				info = { a_box };
				info.wait = "cell not attached";
			} else if (info.ready && info.loadedData == data) {
				// Ready cells only watch for a detach or reload: the full test ran when they became ready
			} else {
				info.ready = false;
				if (info.attachedSince == std::chrono::steady_clock::time_point{})
					info.attachedSince = now;
				const bool timedOut = now - info.attachedSince > std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(REFS_TIMEOUT_SECONDS));
				const bool refsLoaded = (data->queuedRefCount == 0 && data->criticalQueuedRefCount == 0) || timedOut;
				// A timed-out cell is captured anyway; an empty result goes to the retry queue
				const char* landWait = timedOut ? nullptr : LandWait(a_land);
				if (landWait) {
					info.wait = landWait;
				} else if (!refsLoaded) {
					info.wait = "references still loading";
				} else {
					info.ready = true;
					info.walked = false;
					info.wait = nullptr;
					info.loadedData = data;
					info.stamp = Mix(reinterpret_cast<uintptr_t>(data));
					if (a_land && a_land->loadedData) {
						for (uint32_t q = 0; q < 4; q++)
							info.stamp = Mix(info.stamp ^ reinterpret_cast<uintptr_t>(GetLandQuadrant(*a_land->loadedData, q)));
					}
				}
				if (!info.ready)
					info.stamp = 0;
			}
			if (old != cells.end() && old->second.stamp != info.stamp)
				DropCellRefs(a_key);
			const bool turn = roundRobinDue && ordinal++ == roundRobinTarget;
			if (info.ready && ((!info.walked && walksLeft > 0) || (info.walked && turn))) {
				walksLeft -= !info.walked;
				WalkCell(a_cell, a_key, a_water);
				info.walked = true;
			}
			found[a_key] = info;
		};
		if (tes->interiorCell) {
			poll(tes->interiorCell, INTERIOR_KEY, { -1e7f, -1e7f, 1e7f, 1e7f }, nullptr);
		} else if (auto* grid = tes->gridCells) {
			for (uint32_t gx = 0; gx < grid->length; gx++) {
				for (uint32_t gy = 0; gy < grid->length; gy++) {
					auto* cell = GetGridCell(grid, gx, gy);
					auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
					if (!coordinates)
						continue;
					const float x = static_cast<float>(coordinates->cellX) * CELL_SIZE, y = static_cast<float>(coordinates->cellY) * CELL_SIZE;
					poll(cell, CellKey(coordinates->cellX, coordinates->cellY), { x, y, x + CELL_SIZE, y + CELL_SIZE }, cell->GetRuntimeData().cellLand);
				}
			}
			// Persistent references (e.g. Riverwood's stone bridge) live in the worldspace's persistent cell: walked once per worldspace, then in turn
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* worldspace = player ? player->GetWorldspace() : nullptr;
			if (worldspace && worldspace->persistentCell && (seededWorldspace != worldspace || (roundRobinDue && ordinal == roundRobinTarget))) {
				WalkCell(worldspace->persistentCell, PERSISTENT_KEY, a_water);
				seededWorldspace = worldspace;
			}
		}

		// A cell that became ready, changed or left: its tiles are captured again
		for (const auto& [key, info] : found) {
			const auto it = cells.find(key);
			if ((it == cells.end() ? 0 : it->second.stamp) != info.stamp)
				QueueBox(info.box);
		}
		for (const auto& [key, info] : cells) {
			if (!found.contains(key)) {
				QueueBox(info.box);
				DropCellRefs(key);
			}
		}
		cells = std::move(found);
	}

	const char* BedCapture::WaitReason(const Tile& a_tile) const
	{
		const float minX = static_cast<float>(a_tile.x) * tileWorld, minY = static_cast<float>(a_tile.y) * tileWorld;
		for (const auto& [key, cell] : cells) {
			if (!Overlaps(cell.box, minX, minY, minX + tileWorld, minY + tileWorld))
				continue;
			if (!cell.ready)
				return cell.wait;
			if (!cell.walked)
				return "references not collected yet";
			if (key != INTERIOR_KEY && !mapCurrent)
				return "water map older than the landscape";
		}
		return nullptr;
	}

	void BedCapture::DropCellRefs(uint64_t a_key)
	{
		const auto it = cellRefs.find(a_key);
		if (it == cellRefs.end())
			return;
		for (const auto& entry : it->second)
			QueueBox(entry.box);
		cellRefs.erase(it);
	}

	void BedCapture::WalkCell(RE::TESObjectCELL* a_cell, uint64_t a_key, const WaterSurfaces& a_water)
	{
		std::vector<RefEntry> found;
		if (meshes && a_cell) {
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
					return RE::BSContainer::ForEachResult::kContinue;
				const auto* base = a_ref->GetBaseObject();
				const auto type = base ? base->GetFormType() : RE::FormType::None;
				if (BED_MOVABLE_STATIC ? (type != RE::FormType::Static && type != RE::FormType::MovableStatic) || MeshCut::IsFallingWater(base, false) :
										 type != RE::FormType::Static || MeshCut::IsFallingWater(base))
					return RE::BSContainer::ForEachResult::kContinue;
				auto* root = a_ref->Get3D();
				if (!root || !(root->worldBound.radius > 0.0f))
					return RE::BSContainer::ForEachResult::kContinue;
				const auto& bound = root->worldBound;
				float surface = 0.0f;
				if (!MeshCut::FindWaterAt(bound, a_water, surface) || !HasBedCollision(root))
					return RE::BSContainer::ForEachResult::kContinue;
				found.push_back({ a_ref->GetFormID(), a_ref->GetHandle(), root, { bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius } });
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}
		// What arrived, left or moved: the tiles under it, old place and new
		auto& entries = cellRefs[a_key];
		for (const auto& entry : found) {
			const auto old = std::ranges::find(entries, entry.formID, &RefEntry::formID);
			if (old == entries.end() || !(old->box == entry.box)) {
				QueueBox(entry.box);
				if (old != entries.end())
					QueueBox(old->box);
			}
		}
		for (const auto& entry : entries) {
			if (std::ranges::find(found, entry.formID, &RefEntry::formID) == found.end())
				QueueBox(entry.box);
		}
		entries = std::move(found);
		SortPending();
	}

	bool BedCapture::TileReady(const Tile& a_tile) const
	{
		return !WaitReason(a_tile);
	}

	void BedCapture::ReadFeedback(ID3D11DeviceContext* a_context)
	{
		const auto now = std::chrono::steady_clock::now();
		for (auto& slot : feedback) {
			if (!slot.used || slot.frame + FEEDBACK_LATENCY > frame)
				continue;
			D3D11_MAPPED_SUBRESOURCE mapped;
			const HRESULT result = a_context->Map(slot.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING)
				continue;
			slot.used = false;
			if (FAILED(result))
				continue;
			const auto* counts = static_cast<const uint32_t*>(mapped.pData);
			const uint32_t wet = counts[0], unknown = counts[1];
			a_context->Unmap(slot.staging.get(), 0);
			const auto it = tiles.find(slot.key);
			if (it == tiles.end() || it->second.capturedFrame != slot.frame)
				continue;  // recaptured or dropped since
			auto& state = it->second;
			state.wet = wet;
			state.unknown = unknown;
			state.measured = true;
			if (static_cast<float>(unknown) > UNKNOWN_RETRY_SHARE * static_cast<float>(wet) && state.retries < MAX_RETRIES) {
				state.status = TileStatus::Retry;
				state.retryAt = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(RETRY_DELAY_SECONDS[state.retries]));
				state.retries++;
			}
		}
	}

	void BedCapture::QueueRetries()
	{
		const auto now = std::chrono::steady_clock::now();
		for (auto& [key, state] : tiles) {
			const Tile tile{ static_cast<int32_t>(key >> 32), static_cast<int32_t>(key & 0xFFFFFFFFu) };
			if (state.status != TileStatus::Retry || state.retryAt > now || !TileReady(tile))
				continue;
			// Stays Retry until captured (the capture keeps the retry count), so a window move that drops the queue requeues it
			if (!std::any_of(pending.begin(), pending.end(), [&](const Tile& t) { return t.x == tile.x && t.y == tile.y; }))
				pending.push_back(tile);
		}
	}

	void BedCapture::AddShape(RE::BSGeometry* a_geometry, bool a_mesh, const Box* a_landBox)
	{
		if (a_mesh && a_geometry->name.c_str()) {
			std::string lower(a_geometry->name.c_str());
			std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (lower.find("modeledwater") != std::string::npos || lower.find("fakewater") != std::string::npos) {
				skips.filtered++;
				return;
			}
		}
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* renderer = runtime.rendererData;
		const auto* shader = runtime.shaderProperty.get();
		const auto* triShape = a_geometry->AsTriShape();
		GeometryTraits traits{};
		traits.lighting = shader && shader->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get();
		// Landscape quadrants are land tri-shapes of their own type
		traits.triShape = triShape && (!a_mesh || a_geometry->GetType().get() == RE::BSGeometry::Type::kTriShape);
		if (traits.triShape && renderer) {
			const uint32_t stride = VertexStride(renderer->vertexDesc);
			const uint32_t offset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			traits.buffers = renderer->vertexBuffer && renderer->indexBuffer && triShape->GetTrishapeRuntimeData().triangleCount > 0 && stride >= offset + 12u;
		}
		if (a_landBox) {
			// Land is drawn whenever it can be, culled by its cell's box; the mesh filter is not for land
			if (traits.buffers)
				shapes.push_back({ a_geometry, *a_landBox, false });
			else
				(!renderer ? skips.noRenderer : skips.noBuffers)++;
			return;
		}
		traits.skinned = renderer && (renderer->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_SKINNED) || runtime.skinInstance);
		traits.alpha = runtime.alphaProperty && (runtime.alphaProperty->GetAlphaTesting() || runtime.alphaProperty->GetAlphaBlending());
		if (shader) {
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			traits.twoSided = shader->flags.any(Flag::kTwoSided);
			traits.tree = shader->flags.any(Flag::kTreeAnim);
			traits.lod = shader->flags.any(Flag::kLODObjects, Flag::kLODLandscape, Flag::kHDLODObjects);
			traits.decal = shader->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kSkinned);
		}
		if (!IsBedGeometry(traits)) {
			(!renderer ? skips.noRenderer : traits.triShape && !traits.buffers ? skips.noBuffers :
																				 skips.filtered)++;
			return;
		}
		const auto& bound = a_geometry->worldBound;
		shapes.push_back({ a_geometry, { bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius }, a_mesh });
	}

	void BedCapture::CollectShapes(bool a_meshes)
	{
		shapes.clear();
		skips = {};
		if (a_meshes) {
			for (auto& [key, entries] : cellRefs) {
				for (const auto& entry : entries) {
					const auto ref = entry.handle.get();
					auto* root = ref ? ref->Get3D() : nullptr;
					if (root != entry.root) {
						// Its 3D was replaced or is gone: the cell's references are collected again, and its tiles wait for that
						QueueBox(entry.box);
						if (key == PERSISTENT_KEY)
							seededWorldspace = nullptr;
						else if (const auto cell = cells.find(key); cell != cells.end())
							cell->second.walked = false;
						continue;
					}
					RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
						AddShape(a_geometry, true);
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
		}
		auto* tes = RE::TES::GetSingleton();
		auto* grid = tes && !tes->interiorCell ? tes->gridCells : nullptr;
		if (!grid)
			return;
		for (uint32_t gx = 0; gx < grid->length; gx++) {
			for (uint32_t gy = 0; gy < grid->length; gy++) {
				auto* cell = GetGridCell(grid, gx, gy);
				auto* land = cell ? cell->GetRuntimeData().cellLand : nullptr;
				auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
				const auto info = coordinates ? cells.find(CellKey(coordinates->cellX, coordinates->cellY)) : cells.end();
				if (!land || !land->loadedData || info == cells.end() || !info->second.ready)
					continue;
				for (uint32_t q = 0; q < 4; q++) {
					if (auto* quadrant = GetLandQuadrant(*land->loadedData, q))
						AddShape(quadrant, false, &info->second.box);
				}
			}
		}
	}

	bool BedCapture::CaptureTile(ID3D11DeviceContext* a_context, Tile a_tile, ID3D11UnorderedAccessView* a_obstacles, const Inputs& a_in)
	{
		ID3D11Device* device = globals::d3d::device;
		const float tileMinX = static_cast<float>(a_tile.x) * tileWorld, tileMinY = static_cast<float>(a_tile.y) * tileWorld;
		{
			D3D11_MAPPED_SUBRESOURCE mapped;
			if (FAILED(a_context->Map(tileCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				return false;
			*static_cast<TileData*>(mapped.pData) = { { tileMinX, tileMinY }, tileWorld, CLIP_MARGIN, { a_tile.x * TILE, a_tile.y * TILE }, a_in.spacing, SUPERSAMPLE, a_in.mapRes, a_in.mapSpacing, a_in.obstacleRes, static_cast<uint32_t>(TILE) };
			a_context->Unmap(tileCB.get(), 0);
		}
		const UINT none[4]{ 0, 0, 0, 0 };
		const UINT all[4]{ ~0u, ~0u, ~0u, ~0u };
		a_context->ClearUnorderedAccessViewUint(belowUAV.get(), none);
		a_context->ClearUnorderedAccessViewUint(aboveUAV.get(), all);
		a_context->ClearUnorderedAccessViewUint(belowHiUAV.get(), none);
		a_context->ClearUnorderedAccessViewUint(aboveHiUAV.get(), all);
		a_context->ClearUnorderedAccessViewUint(landUAV.get(), none);
		a_context->ClearUnorderedAccessViewUint(feedbackUAV.get(), none);

		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(vertexShader.get(), nullptr, 0);
		a_context->PSSetShader(pixelShader.get(), nullptr, 0);
		ID3D11Buffer* buffers[2]{ drawCB.get(), tileCB.get() };
		a_context->VSSetConstantBuffers(0, 2, buffers);
		a_context->PSSetConstantBuffers(0, 2, buffers);
		a_context->PSSetShaderResources(0, 1, &a_in.waterMap);
		a_context->RSSetState(rasterizer.get());
		const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(TILE * SUPERSAMPLE), static_cast<float>(TILE * SUPERSAMPLE), 0.0f, 1.0f };
		a_context->RSSetViewports(1, &viewport);
		a_context->OMSetDepthStencilState(depthOff.get(), 0);
		a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		// Slots as BedCaptureDraw.hlsl / BedResolveCS.hlsl (2-3 are the resolve's own)
		ID3D11UnorderedAccessView* capture[7]{ belowUAV.get(), aboveUAV.get(), nullptr, nullptr, belowHiUAV.get(), aboveHiUAV.get(), landUAV.get() };
		a_context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 7, capture, nullptr);

		lastDraws = 0;
		lastTile = a_tile;
		for (const auto& shape : shapes) {
			if (!Overlaps(shape.box, tileMinX, tileMinY, tileMinX + tileWorld, tileMinY + tileWorld))
				continue;
			const auto& runtime = shape.geometry->GetGeometryRuntimeData();
			auto* renderer = runtime.rendererData;
			ID3D11InputLayout* layout = GetLayout(device, renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION));
			if (!layout)
				continue;
			const auto& world = shape.geometry->world;
			DrawData draw{};
			for (int i = 0; i < 3; i++) {
				for (int j = 0; j < 3; j++)
					draw.rows[i][j] = world.rotate.entry[i][j] * world.scale;
				draw.rows[i][3] = (&world.translate.x)[i];
			}
			const auto& m = world.rotate.entry;
			const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
			draw.flags = (det < 0.0f ? DRAW_MIRRORED : 0) | (shape.mesh ? DRAW_MESH : 0);
			D3D11_MAPPED_SUBRESOURCE mapped;
			if (FAILED(a_context->Map(drawCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				continue;
			*static_cast<DrawData*>(mapped.pData) = draw;
			a_context->Unmap(drawCB.get(), 0);

			const UINT stride = VertexStride(renderer->vertexDesc), zero = 0;
			auto* vertices = reinterpret_cast<ID3D11Buffer*>(renderer->vertexBuffer);
			a_context->IASetInputLayout(layout);
			a_context->IASetVertexBuffers(0, 1, &vertices, &stride, &zero);
			a_context->IASetIndexBuffer(reinterpret_cast<ID3D11Buffer*>(renderer->indexBuffer), DXGI_FORMAT_R16_UINT, 0);
			a_context->DrawIndexed(static_cast<UINT>(shape.geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount) * 3, 0, 0);
			lastDraws++;
		}

		// Resolve into the solver's lattice
		a_context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 0, nullptr, nullptr);
		a_context->CSSetShader(resolveShader.get(), nullptr, 0);
		a_context->CSSetConstantBuffers(1, 1, &buffers[1]);
		a_context->CSSetShaderResources(0, 1, &a_in.waterMap);
		ID3D11UnorderedAccessView* resolve[7]{ belowUAV.get(), aboveUAV.get(), a_obstacles, feedbackUAV.get(), belowHiUAV.get(), aboveHiUAV.get(), landUAV.get() };
		a_context->CSSetUnorderedAccessViews(0, 7, resolve, nullptr);
		a_context->Dispatch(TILE / 8, TILE / 8, 1);
		resolves++;
		ID3D11UnorderedAccessView* noUAVs[7]{};
		ID3D11ShaderResourceView* noSRV = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 7, noUAVs, nullptr);
		// A slot still in flight is skipped: that tile just goes unmeasured
		if (auto& slot = feedback[feedbackNext]; !slot.used) {
			a_context->CopyResource(slot.staging.get(), feedbackBuffer.get());
			slot.key = TileKey(a_tile.x, a_tile.y);
			slot.frame = frame;
			slot.used = true;
			feedbackNext = (feedbackNext + 1) % FEEDBACK_RING;
		}
		a_context->CSSetShaderResources(0, 1, &noSRV);
		a_context->PSSetShaderResources(0, 1, &noSRV);
		return true;
	}

	bool BedCapture::Update(ID3D11DeviceContext* a_context, ID3D11UnorderedAccessView* a_obstacles, const WaterSurfaces& a_water, const Inputs& a_in)
	{
		if (failed)
			return false;
		if (!EnsureResources(globals::d3d::device))
			return false;
		if (!a_obstacles || !a_in.waterMap || a_in.obstacleRes < TILE || a_in.obstacleRes % TILE != 0 || !(a_in.spacing > 0.0f))
			return true;

		pending.insert(pending.end(), waiting.begin(), waiting.end());
		waiting.clear();
		mapCurrent = a_in.mapLandscapeVersion == a_in.landscapeVersion;
		if (a_in.mapVersion != mapVersion || a_in.meshes != meshes) {
			mapVersion = a_in.mapVersion;
			meshes = a_in.meshes;
			cellRefs.clear();
			seededWorldspace = nullptr;
			for (auto& [key, cell] : cells)
				cell.walked = false;
			Invalidate();
		}
		tileWorld = static_cast<float>(TILE) * a_in.spacing;
		perSide = static_cast<int32_t>(a_in.obstacleRes) / TILE;
		// Ahead of the player by the velocity measured between updates, capped so a teleport does not throw the focus away
		const auto now = std::chrono::steady_clock::now();
		const float dt = std::chrono::duration<float>(now - lastPlayerTime).count();
		float lead[2]{};
		if (lastPlayerTime != std::chrono::steady_clock::time_point{} && dt > 1e-4f) {
			lead[0] = (a_in.playerX - lastPlayer[0]) / dt * LEAD_SECONDS / tileWorld;
			lead[1] = (a_in.playerY - lastPlayer[1]) / dt * LEAD_SECONDS / tileWorld;
			const float length = std::hypot(lead[0], lead[1]);
			if (length > MAX_LEAD_TILES)
				lead[0] *= MAX_LEAD_TILES / length, lead[1] *= MAX_LEAD_TILES / length;
		}
		lastPlayer[0] = a_in.playerX, lastPlayer[1] = a_in.playerY;
		lastPlayerTime = now;
		focus[0] = a_in.playerX / tileWorld + lead[0];
		focus[1] = a_in.playerY / tileWorld + lead[1];
		const int32_t tileX = static_cast<int32_t>(std::lround(a_in.playerX / tileWorld)), tileY = static_cast<int32_t>(std::lround(a_in.playerY / tileWorld));
		if (tileX != windowTile[0] || tileY != windowTile[1])
			QueueWindow(tileX, tileY);
		globals::profiler->BeginPass("FluidField::Bed Capture Refresh");
		RefreshCells(a_water);
		globals::profiler->EndPass();
		frame++;
		ReadFeedback(a_context);
		QueueRetries();
		SortPending();
		std::erase_if(pending, [&](const Tile& t) {
			if (TileReady(t))
				return false;
			waiting.push_back(t);
			return true;
		});
		if (pending.empty()) {
			globals::state->SetPerfMarker(waiting.empty() ? "FluidField::Bed Capture idle" : "FluidField::Bed Capture waiting for cells");
			return true;
		}

		globals::state->BeginPerfEvent("FluidField::Bed Capture");
		globals::profiler->BeginPass("FluidField::Bed Capture");
		TracyD3D11Zone(globals::state->tracyCtx, "FluidField - Bed Capture");
		CollectShapes(meshes);
		CaptureStateBackup backup;
		backup.Save(a_context);
		a_context->GSSetShader(nullptr, nullptr, 0);
		a_context->HSSetShader(nullptr, nullptr, 0);
		a_context->DSSetShader(nullptr, nullptr, 0);

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(TIME_BUDGET_MS));
		const size_t cap = tiles.size() * 2 < static_cast<size_t>(perSide) * perSide ? LOAD_TILES_PER_FRAME : MAX_TILES_PER_FRAME;
		for (size_t taken = 0; taken < cap && !pending.empty() && (taken == 0 || std::chrono::steady_clock::now() < deadline); taken++) {
			const Tile tile = pending.back();
			pending.pop_back();
			if (!InWindow(tile.x, tile.y))
				continue;
			if (CaptureTile(a_context, tile, a_obstacles, a_in)) {
				auto& state = tiles[TileKey(tile.x, tile.y)];
				state.capturedFrame = frame;
				state.draws = lastDraws;
				state.measured = false;
				state.status = TileStatus::Done;
			}
		}

		backup.Restore(a_context);
		globals::profiler->EndPass();
		globals::state->EndPerfEvent();
		return true;
	}

	void BedCapture::LogTile(float a_worldX, float a_worldY) const
	{
		if (!(tileWorld > 0.0f))
			return;
		const Tile tile{ FloorDiv(a_worldX, tileWorld), FloorDiv(a_worldY, tileWorld) };
		const auto done = tiles.find(TileKey(tile.x, tile.y));
		const bool queued = std::any_of(pending.begin(), pending.end(), [&](const Tile& t) { return t.x == tile.x && t.y == tile.y; });
		const char* wait = WaitReason(tile);
		const bool isWaiting = std::any_of(waiting.begin(), waiting.end(), [&](const Tile& t) { return t.x == tile.x && t.y == tile.y; });
		std::string status = !InWindow(tile.x, tile.y) ? "outside the window" : isWaiting ? std::format("waiting ({})", wait ? wait : "ready") :
		                                                                    queued        ? "pending" :
		                                                                                    "not captured";
		if (done != tiles.end() && !queued) {
			const auto& s = done->second;
			status = std::format("done at frame {} ({} frames ago), {} draws, {}, retries {}{}", s.capturedFrame, frame - s.capturedFrame, s.draws,
				s.measured ? std::format("{} of {} wet lattice points unknown", s.unknown, s.wet) : std::string("not measured yet"), s.retries, s.status == TileStatus::Retry ? ", waiting to retry" : "");
		}
		logger::info("[Fluid Field] Probe bed tile ({}, {}): {}", tile.x, tile.y, status);
	}

	void BedCapture::LogState() const
	{
		uint32_t retrying = 0, parked = 0, wet = 0, unknown = 0;
		for (const auto& [key, state] : tiles) {
			retrying += state.status == TileStatus::Retry;
			parked += state.retries >= MAX_RETRIES;
			wet += state.wet;
			unknown += state.unknown;
		}
		size_t refCount = 0;
		for (const auto& [key, entries] : cellRefs)
			refCount += entries.size();
		logger::info("[Fluid Field] Probe bed capture: {} tiles done ({} awaiting a retry, {} out of retries), {} pending, {} waiting; {} refs, {} ready cells, {} shapes (left out: {} no renderer, {} no buffers, {} filtered), {} draws on tile ({}, {}); {} of {} measured wet lattice points unknown",
			tiles.size(), retrying, parked, pending.size(), waiting.size(), refCount, std::ranges::count_if(cells, [](const auto& c) { return c.second.ready; }), shapes.size(), skips.noRenderer, skips.noBuffers, skips.filtered, lastDraws, lastTile.x, lastTile.y, unknown, wet);
		auto* tes = RE::TES::GetSingleton();
		auto* grid = tes && !tes->interiorCell ? tes->gridCells : nullptr;
		if (!grid)
			return;
		const float minX = static_cast<float>(lastTile.x) * tileWorld, minY = static_cast<float>(lastTile.y) * tileWorld;
		for (uint32_t gx = 0; gx < grid->length; gx++) {
			for (uint32_t gy = 0; gy < grid->length; gy++) {
				auto* cell = GetGridCell(grid, gx, gy);
				auto* land = cell ? cell->GetRuntimeData().cellLand : nullptr;
				auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
				const auto info = coordinates ? cells.find(CellKey(coordinates->cellX, coordinates->cellY)) : cells.end();
				if (!land || !land->loadedData || info == cells.end() || !info->second.ready || !Overlaps(info->second.box, minX, minY, minX + tileWorld, minY + tileWorld))
					continue;
				const auto& box = info->second.box;
				std::string line = std::format("[Fluid Field] Probe bed cell ({}, {}) box [{:.0f} {:.0f} {:.0f} {:.0f}] quadrants:", coordinates->cellX, coordinates->cellY, box.minX, box.minY, box.maxX, box.maxY);
				for (uint32_t q = 0; q < 4;) {
					const auto* quadrant = GetLandQuadrant(*land->loadedData, q);
					if (!quadrant) {
						line += std::format(" [{}] null", q++);
						continue;
					}
					const auto& runtime = quadrant->GetGeometryRuntimeData();
					auto* renderer = runtime.rendererData;
					const auto* triShape = quadrant;
					bool drawable = false;
					if (triShape && renderer) {
						const uint32_t stride = VertexStride(renderer->vertexDesc);
						const uint32_t offset = renderer->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
						drawable = renderer->vertexBuffer && renderer->indexBuffer && triShape->GetTrishapeRuntimeData().triangleCount > 0 && stride >= offset + 12u;
					}
					const auto& bound = quadrant->worldBound;
					const Box worldBox{ bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius };
					line += std::format(" [{}] {} world ({:.0f}, {:.0f}, {:.0f}), bound ({:.0f}, {:.0f}) r {:.0f} {} the tile", q++, drawable ? "drawable" : "not drawable", quadrant->world.translate.x, quadrant->world.translate.y, quadrant->world.translate.z, bound.center.x, bound.center.y, bound.radius,
						Overlaps(worldBox, minX, minY, minX + tileWorld, minY + tileWorld) ? "overlaps" : "misses");
				}
				logger::info("{}", line);
			}
		}
	}
}
