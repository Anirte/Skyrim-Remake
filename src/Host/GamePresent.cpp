#include "GamePresent.h"
#include "DeveloperSettings.h"
#include "Renderer.h"
#include "ShaderUtils.h"

#include <dxgi1_6.h>

namespace Host::GamePresent
{
	namespace
	{
		nvrhi::BindingLayoutHandle g_bindingLayout;
		nvrhi::ComputePipelineHandle g_pipeline;
		nvrhi::BufferHandle g_constantBuffer;
		nvrhi::TextureHandle g_tonemapTarget;
		std::vector<nvrhi::TextureHandle> g_backbufferHandles;
		nvrhi::BindingSetHandle g_bindingSet;

		uint32_t g_width = 0;
		uint32_t g_height = 0;

		struct TonemapConstants
		{
			float exposure;
			float padding[3];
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

		bool EnsureTargets(nvrhi::IDevice* a_device, IDXGISwapChain3* a_swapChain)
		{
			DXGI_SWAP_CHAIN_DESC1 desc{};
			if (FAILED(a_swapChain->GetDesc1(&desc)) || desc.Width == 0 || desc.Height == 0) {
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
				if (FAILED(a_swapChain->GetBuffer(i, IID_PPV_ARGS(buffer.put())))) {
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
			if (SUCCEEDED(a_swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709))) {
				logger::info("[Host] game present: swapchain colour space set to RGB_FULL_G22_NONE_P709");
			}

			logger::info("[Host] game present ready: {}x{}, {} swapchain buffers", g_width, g_height, desc.BufferCount);
			return true;
		}
	}

	bool TonemapToBackbuffer(IDXGISwapChain3* a_swapChain, ID3D12Device* a_device, ID3D12CommandQueue* a_queue)
	{
		(void)a_device;
		(void)a_queue;

		auto* renderer = Renderer::GetSingleton();
		auto* device = renderer ? renderer->GetDevice() : nullptr;
		if (!device || !a_swapChain) {
			return false;
		}

		auto* main = renderer->RenderTargetManager().GetTexture(RenderTarget::Main);
		if (!main) {
			return false;
		}

		if (!EnsurePipeline(device) || !EnsureTargets(device, a_swapChain)) {
			return false;
		}

		const UINT index = a_swapChain->GetCurrentBackBufferIndex();
		if (index >= g_backbufferHandles.size()) {
			return false;
		}

		if (!g_bindingSet) {
			nvrhi::BindingSetDesc setDesc;
			setDesc.bindings = {
				nvrhi::BindingSetItem::ConstantBuffer(0, g_constantBuffer),
				nvrhi::BindingSetItem::Texture_SRV(0, main),
				nvrhi::BindingSetItem::Texture_UAV(0, g_tonemapTarget)
			};
			g_bindingSet = device->createBindingSet(setDesc, g_bindingLayout);
			if (!g_bindingSet) {
				return false;
			}
		}

		auto commandList = device->createCommandList();
		if (!commandList) {
			return false;
		}
		commandList->open();

		TonemapConstants constants{};
		constants.exposure = static_cast<float>(DeveloperSettings::Get().hostExposurePermille) / 1000.0f;
		commandList->writeBuffer(g_constantBuffer, &constants, sizeof(constants));

		commandList->beginTrackingTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);
		nvrhi::ComputeState state;
		state.pipeline = g_pipeline;
		state.bindings = { g_bindingSet };
		commandList->setComputeState(state);
		commandList->dispatch((g_width + 7) / 8, (g_height + 7) / 8, 1);

		commandList->copyTexture(g_backbufferHandles[index], nvrhi::TextureSlice(), g_tonemapTarget, nvrhi::TextureSlice());
		commandList->close();

		device->executeCommandList(commandList);
		return true;
	}

	void Shutdown()
	{
		g_bindingSet = nullptr;
		g_backbufferHandles.clear();
		g_tonemapTarget = nullptr;
		g_pipeline = nullptr;
		g_bindingLayout = nullptr;
		g_constantBuffer = nullptr;
		g_width = g_height = 0;
	}
}
