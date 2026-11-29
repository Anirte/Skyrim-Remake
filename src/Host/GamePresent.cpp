#include "GamePresent.h"
#include "DeveloperSettings.h"
#include "Renderer.h"
#include "ShaderUtils.h"

#include <dxgi1_6.h>

namespace Host::GamePresent
{
	namespace
	{
		winrt::com_ptr<IDXGISwapChain3> g_swapChain;
		nvrhi::BindingLayoutHandle g_bindingLayout;
		nvrhi::ComputePipelineHandle g_pipeline;
		nvrhi::BufferHandle g_constantBuffer;
		nvrhi::TextureHandle g_tonemapTarget;
		std::vector<nvrhi::TextureHandle> g_backbufferHandles;
		nvrhi::BindingSetHandle g_bindingSet;
		nvrhi::ITexture* g_boundMain = nullptr;
		uint32_t g_presentIndex = 0;
		bool g_frameWritten = false;
		uint32_t g_frameCounter = 0;

		uint32_t g_width = 0;
		uint32_t g_height = 0;

				struct TonemapConstants
		{
			float exposure;
			float padding0;
			float markerOrigin[2];
			float markerSize[2];
			float markerColor[3];
			float markerEnabled;
			float padding1[2];
		};

		bool EnsurePipeline(nvrhi::IDevice* a_device)
		{
			if (g_pipeline) {
				return true;
			}

			nvrhi::BindingLayoutDesc layoutDesc;
			layoutDesc.visibility = nvrhi::ShaderType::Compute;
			layoutDesc.bindings = {
				nvrhi::BindingLayoutItem::VolatileConstantBuffer(0),
				nvrhi::BindingLayoutItem::Texture_SRV(0),
				nvrhi::BindingLayoutItem::Texture_UAV(0)
			};
			g_bindingLayout = a_device->createBindingLayout(layoutDesc);
			if (!g_bindingLayout) {
				return false;
			}

			winrt::com_ptr<IDxcBlob> shaderBlob;
			try {
				ShaderUtils::CompileShader(shaderBlob, L"data/shaders/Tonemap.hlsl", {}, ShaderStage::Compute, L"main");
			} catch (const std::exception& e) {
				logger::error("[Host] game present: tonemap shader failed to compile: {}", e.what());
				return false;
			}
			if (!shaderBlob) {
				return false;
			}

			auto shader = a_device->createShader({ nvrhi::ShaderType::Compute, "", "main" }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
			g_pipeline = a_device->createComputePipeline(nvrhi::ComputePipelineDesc().setComputeShader(shader).addBindingLayout(g_bindingLayout));
			if (!g_pipeline) {
				return false;
			}

			g_constantBuffer = a_device->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
				sizeof(TonemapConstants), "Host game present constants", 16));
			return g_constantBuffer != nullptr;
		}

		bool EnsureTargets(nvrhi::IDevice* a_device)
		{
			if (!g_swapChain) {
				return false;
			}

			DXGI_SWAP_CHAIN_DESC1 desc{};
			if (FAILED(g_swapChain->GetDesc1(&desc)) || desc.Width == 0 || desc.Height == 0) {
				return false;
			}

			if (g_tonemapTarget && g_width == desc.Width && g_height == desc.Height && !g_backbufferHandles.empty()) {
				return true;
			}

			g_width = desc.Width;
			g_height = desc.Height;

			nvrhi::TextureDesc targetDesc{};
			targetDesc.width = g_width;
			targetDesc.height = g_height;
			targetDesc.format = nvrhi::Format::RGBA8_UNORM;
			targetDesc.isUAV = true;
			targetDesc.dimension = nvrhi::TextureDimension::Texture2D;
			targetDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
			targetDesc.setDebugName("Host game present tonemap target");
			g_tonemapTarget = a_device->createTexture(targetDesc);
			if (!g_tonemapTarget) {
				return false;
			}

			g_backbufferHandles.clear();
			for (UINT i = 0; i < desc.BufferCount; ++i) {
				winrt::com_ptr<ID3D12Resource> buffer;
				if (FAILED(g_swapChain->GetBuffer(i, IID_PPV_ARGS(buffer.put())))) {
					g_backbufferHandles.clear();
					return false;
				}

				nvrhi::TextureDesc bufferDesc{};
				bufferDesc.width = g_width;
				bufferDesc.height = g_height;
				bufferDesc.format = nvrhi::Format::RGBA8_UNORM;
				bufferDesc.dimension = nvrhi::TextureDimension::Texture2D;
				bufferDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::Present);
				bufferDesc.setDebugName(std::format("Host game backbuffer {}", i).c_str());

				auto handle = a_device->createHandleForNativeTexture(nvrhi::ObjectTypes::D3D12_Resource, nvrhi::Object(buffer.get()), bufferDesc);
				if (!handle) {
					g_backbufferHandles.clear();
					return false;
				}
				g_backbufferHandles.push_back(handle);
			}

			g_bindingSet = nullptr;

			// The engine may have configured a linear (HDR) colour space on its swapchain; our
			// tonemapped LDR output must be presented as sRGB-like gamma 2.2 or it looks dark and tinted.
			if (SUCCEEDED(g_swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709))) {
				logger::info("[Host] game present: swapchain colour space set to RGB_FULL_G22_NONE_P709");
			}

			logger::info("[Host] game present ready: {}x{}, {} swapchain buffers", g_width, g_height, desc.BufferCount);
			return true;
		}
	}

		// ---- Optional in-game frame dump -------------------------------------------------
		// Writes the image we actually put into a swapchain buffer to disk, so frames can be
		// inspected without anybody looking at the (flickering) window.
		nvrhi::StagingTextureHandle g_dumpStaging;
		bool g_dumpPending = false;
		uint32_t g_dumpIndex = 0;
		uint32_t g_dumpFileIndex = 0;
		std::string g_dumpTag;
		uint32_t g_dumpWidth = 0;
		uint32_t g_dumpHeight = 0;
		size_t g_dumpRowPitch = 0;

		std::filesystem::path DumpDirectory()
		{
			return std::filesystem::path("E:\\Dev\\skyrim_pt\\shots\\dump");
		}

		void FlushPendingDump(nvrhi::IDevice* a_device)
		{
			if (!g_dumpPending || !g_dumpStaging) {
				return;
			}
			size_t rowPitch = 0;
			if (const void* mapped = a_device->mapStagingTexture(g_dumpStaging, nvrhi::TextureSlice().setWidth(g_dumpWidth).setHeight(g_dumpHeight), nvrhi::CpuAccessMode::Read, &rowPitch)) {
				std::error_code ec;
				std::filesystem::create_directories(DumpDirectory(), ec);
				const auto rawPath = DumpDirectory() / std::format("{}_{:05}.raw", g_dumpTag, g_dumpFileIndex);
				const auto metaPath = DumpDirectory() / std::format("{}_{:05}.txt", g_dumpTag, g_dumpFileIndex);
				if (FILE* f = fopen(rawPath.string().c_str(), "wb")) {
					const auto* base = static_cast<const std::uint8_t*>(mapped);
					const size_t rowBytes = static_cast<size_t>(g_dumpWidth) * 4;
					for (uint32_t y = 0; y < g_dumpHeight; ++y) {
						fwrite(base + static_cast<size_t>(y) * rowPitch, 1, rowBytes, f);
					}
					fclose(f);
				}
				if (FILE* m = fopen(metaPath.string().c_str(), "w")) {
					fprintf(m, "%u %u\n", g_dumpWidth, g_dumpHeight);
					fclose(m);
				}
				logger::info("[Host] dumped frame {}", rawPath.string());
				a_device->unmapStagingTexture(g_dumpStaging);
			}
			g_dumpPending = false;
		}

		void QueueDump(nvrhi::ICommandList* a_commandList, nvrhi::IDevice* a_device, nvrhi::ITexture* a_source, const char* a_tag)
		{
			if (!a_commandList || !a_source) {
				return;
			}
			if (!g_dumpStaging) {
				nvrhi::TextureDesc desc{};
				desc.width = 640;
				desc.height = 360;
				desc.format = nvrhi::Format::RGBA8_UNORM;
				desc.dimension = nvrhi::TextureDimension::Texture2D;
				g_dumpStaging = a_device->createStagingTexture(desc, nvrhi::CpuAccessMode::Read);
				if (!g_dumpStaging) {
					return;
				}
			}
			g_dumpWidth = 640;
			g_dumpHeight = 360;
			g_dumpTag = a_tag;
			const uint32_t sourceX = (g_width > 640) ? (g_width - 640) / 2 : 0;
			const uint32_t sourceY = (g_height > 360) ? (g_height - 360) / 2 : 0;
			a_commandList->copyTexture(g_dumpStaging, nvrhi::TextureSlice().setWidth(640).setHeight(360), a_source,
				nvrhi::TextureSlice().setOrigin(sourceX, sourceY, 0).setWidth(640).setHeight(360));
			g_dumpPending = true;
			g_dumpFileIndex = g_dumpIndex++;
			logger::info("[Host] dump {} slot={} frame={}", g_dumpFileIndex, Renderer::GetSingleton()->GetCurrentSlot(), Renderer::GetSingleton()->GetFrameIndex());
		}

		void SetSwapChain(IDXGISwapChain3* a_swapChain)
	{
		if (g_swapChain.get() == a_swapChain) {
			return;
		}
		g_swapChain = nullptr;
		g_boundMain = nullptr;
		if (a_swapChain) {
			winrt::com_ptr<IDXGISwapChain3> copy;
			if (SUCCEEDED(a_swapChain->QueryInterface(IID_PPV_ARGS(copy.put())))) {
				g_swapChain = copy;
			}
		}
		g_backbufferHandles.clear();
		g_tonemapTarget = nullptr;
		g_bindingSet = nullptr;
		logger::info("[Host] game present: set swapchain {}", a_swapChain != nullptr ? 1 : 0);
	}

	bool IsReady()
	{
		return g_swapChain != nullptr && g_tonemapTarget != nullptr;
	}

	bool HasSwapChain()
	{
		return g_swapChain != nullptr;
	}

	void Copy(nvrhi::ICommandList* a_commandList)
	{
		static bool loggedCopy = false;
		if (!loggedCopy) {
			loggedCopy = true;
			logger::info("[Host] game present copy: entered list={} swapChain={}", a_commandList ? 1 : 0, g_swapChain ? 1 : 0);
		}
		if (!a_commandList || !g_swapChain) {
			return;
		}

		auto* renderer = Renderer::GetSingleton();
		auto* device = renderer ? renderer->GetDevice() : nullptr;
		if (!device) {
			return;
		}

		auto* main = renderer->RenderTargetManager().GetTexture(RenderTarget::Main);
		if (!main) {
			return;
		}

		if (!g_pipeline && !EnsurePipeline(device)) {
			return;
		}
		if (!EnsureTargets(device)) {
			return;
		}

		const UINT index = g_swapChain->GetCurrentBackBufferIndex();
		if (index >= g_backbufferHandles.size()) {
			return;
		}

		// RenderTarget::Main is a per-frame ring buffer: the binding set must follow the current slot,
		// otherwise half the frames read a stale (black) texture - which is exactly the flicker.
		if (!g_bindingSet || g_boundMain != main) {
			nvrhi::BindingSetDesc setDesc;
			setDesc.bindings = {
				nvrhi::BindingSetItem::ConstantBuffer(0, g_constantBuffer),
				nvrhi::BindingSetItem::Texture_SRV(0, main),
				nvrhi::BindingSetItem::Texture_UAV(0, g_tonemapTarget)
			};
			g_bindingSet = device->createBindingSet(setDesc, g_bindingLayout);
			if (!g_bindingSet) {
				return;
			}
			g_boundMain = main;
		}

		TonemapConstants constants{};
		constants.exposure = static_cast<float>(DeveloperSettings::Get().hostExposurePermille) / 1000.0f;
		if (DeveloperSettings::Get().debugMarker) {
			// Marker sits inside the centre crop the dumps read, so both a dump and a screenshot show it.
			constants.markerOrigin[0] = static_cast<float>((g_width > 640 ? (g_width - 640) / 2 : 0) + 16);
			constants.markerOrigin[1] = static_cast<float>((g_height > 360 ? (g_height - 360) / 2 : 0) + 16);
			constants.markerSize[0] = 96.0f;
			constants.markerSize[1] = 96.0f;
			// id mod 16 in base 4 across R/G, swapchain buffer index in B
			const std::uint32_t id = g_frameCounter & 0xF;
			constants.markerColor[0] = static_cast<float>(id % 4) / 4.0f + 0.12f;
			constants.markerColor[1] = static_cast<float>((id / 4) % 4) / 4.0f + 0.12f;
			constants.markerColor[2] = static_cast<float>(index) / 4.0f + 0.12f;
			constants.markerEnabled = 1.0f;
			static std::uint32_t markerLog = 0;
			if ((markerLog++ % 10) == 0) {
				logger::info("[Host] marker id={} buf={} frame={}", id, index, g_frameCounter);
			}
		}
		a_commandList->writeBuffer(g_constantBuffer, &constants, sizeof(constants));

		a_commandList->beginTrackingTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);
		nvrhi::ComputeState state;
		state.pipeline = g_pipeline;
		state.bindings = { g_bindingSet };
		a_commandList->setComputeState(state);
		a_commandList->dispatch((g_width + 7) / 8, (g_height + 7) / 8, 1);

		// Only the current backbuffer may be written: DXGI owns the others. Throttled presents are
		// covered by BlitToBackbuffer(), which copies the cached image into the then-current buffer.
		a_commandList->copyTexture(g_backbufferHandles[index], nvrhi::TextureSlice(), g_tonemapTarget, nvrhi::TextureSlice());
		g_frameWritten = true;

		++g_frameCounter;

		// Optional in-game frame dump: capture what we present without anybody looking at the window.
		const int dumpInterval = DeveloperSettings::Get().dumpFrames;
		const int dumpCount = DeveloperSettings::Get().dumpCount;
		if (dumpInterval > 0 && (dumpCount <= 0 || g_dumpIndex < static_cast<uint32_t>(dumpCount))) {
			FlushPendingDump(device);
			if ((g_frameCounter % static_cast<uint32_t>(dumpInterval)) == 0) {
				QueueDump(a_commandList, device, g_backbufferHandles[index], "frame");
			}
		}
	}

	bool BlitToBackbuffer()
	{
		if (!g_tonemapTarget || g_backbufferHandles.empty() || !g_swapChain) {
			return false;
		}

		auto* renderer = Renderer::GetSingleton();
		auto* device = renderer ? renderer->GetDevice() : nullptr;
		if (!device) {
			return false;
		}

		const UINT index = g_swapChain->GetCurrentBackBufferIndex();
		if (index >= g_backbufferHandles.size()) {
			return false;
		}

		const int dumpInterval = DeveloperSettings::Get().dumpFrames;
		if (dumpInterval > 0) {
			FlushPendingDump(device);
		}

		auto commandList = device->createCommandList();
		if (!commandList) {
			return false;
		}
		commandList->open();
		// A fresh command list does not know the state the cached image was left in by the frame list.
		commandList->beginTrackingTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
		commandList->copyTexture(g_backbufferHandles[index], nvrhi::TextureSlice(), g_tonemapTarget, nvrhi::TextureSlice());
		if (dumpInterval > 0 && (g_frameCounter++ % static_cast<uint32_t>(dumpInterval)) == 0) {
			QueueDump(commandList, device, g_backbufferHandles[index], "blit");
		}
		commandList->close();
		device->executeCommandList(commandList);
		return true;
	}

	bool ConsumeFrameWritten()
	{
		const bool written = g_frameWritten;
		g_frameWritten = false;
		return written;
	}

	nvrhi::ITexture* GetCurrentBackBuffer()
	{
		auto* renderer = Renderer::GetSingleton();
		auto* device = renderer ? renderer->GetDevice() : nullptr;
		if (!device || !g_swapChain) {
			return nullptr;
		}
		if (!EnsureTargets(device)) {
			return nullptr;
		}
		const UINT index = g_swapChain->GetCurrentBackBufferIndex();
		if (index >= g_backbufferHandles.size()) {
			return nullptr;
		}
		return g_backbufferHandles[index];
	}

	void Shutdown()
	{
		g_bindingSet = nullptr;
		g_backbufferHandles.clear();
		g_tonemapTarget = nullptr;
		g_pipeline = nullptr;
		g_bindingLayout = nullptr;
		g_constantBuffer = nullptr;
		g_swapChain = nullptr;
		g_boundMain = nullptr;
		g_width = g_height = 0;
	}
}
