#include "Preview.h"
#include "HostContext.h"
#include "DeveloperSettings.h"
#include "Renderer.h"

#include <dxgi1_6.h>

namespace Host::Preview
{
	namespace
	{
		HWND g_window = nullptr;
		winrt::com_ptr<IDXGISwapChain3> g_swapChain;
		std::vector<nvrhi::TextureHandle> g_backbuffers;
		uint32_t g_width = 0;
		uint32_t g_height = 0;
		bool g_ready = false;

		LRESULT CALLBACK WindowProc(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
		{
			switch (a_message) {
			case WM_CLOSE:
				::DestroyWindow(a_window);
				return 0;
			case WM_DESTROY:
				return 0;
			default:
				return ::DefWindowProcW(a_window, a_message, a_wParam, a_lParam);
			}
		}

		bool CreatePreviewWindow(uint32_t a_width, uint32_t a_height)
		{
			static bool classRegistered = false;
			const wchar_t* className = L"CERTHostPreview";
			if (!classRegistered) {
				WNDCLASSEXW windowClass{};
				windowClass.cbSize = sizeof(windowClass);
				windowClass.lpfnWndProc = WindowProc;
				windowClass.hInstance = ::GetModuleHandleW(nullptr);
				windowClass.lpszClassName = className;
				windowClass.hCursor = ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
				if (!::RegisterClassExW(&windowClass)) {
					logger::error("[Host] RegisterClassExW failed, error {}", ::GetLastError());
					return false;
				}
				classRegistered = true;
			}

			g_window = ::CreateWindowExW(0, className, L"CERT host preview (step 2: own swapchain)",
				0,
				CW_USEDEFAULT, CW_USEDEFAULT, static_cast<int>(a_width), static_cast<int>(a_height),
				nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
			if (!g_window) {
				logger::error("[Host] CreateWindowExW failed, error {}", ::GetLastError());
				return false;
			}

			::ShowWindow(g_window, SW_SHOWNORMAL);
			::UpdateWindow(g_window);
			return true;
		}

		bool CreateSwapChain(uint32_t a_width, uint32_t a_height)
		{
			auto* queue = GetGameGraphicsQueue();
			if (!queue) {
				logger::error("[Host] no game graphics queue stored - swapchain not created");
				return false;
			}

			winrt::com_ptr<IDXGIFactory7> factory;
			if (FAILED(::CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())))) {
				logger::error("[Host] CreateDXGIFactory2 failed for preview swapchain");
				return false;
			}

			DXGI_SWAP_CHAIN_DESC1 desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;  // matches CERT's final RGBA16_FLOAT image
			desc.SampleDesc.Count = 1;
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.BufferCount = 2;
			desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

			winrt::com_ptr<IDXGISwapChain1> swapChain1;
			const HRESULT hr = factory->CreateSwapChainForHwnd(queue, g_window, &desc, nullptr, nullptr, swapChain1.put());
			if (FAILED(hr)) {
				logger::error("[Host] CreateSwapChainForHwnd failed: 0x{:08X}", static_cast<uint32_t>(hr));
				return false;
			}
			g_swapChain = swapChain1.try_as<IDXGISwapChain3>();
			if (!g_swapChain) {
				logger::error("[Host] swapchain is not IDXGISwapChain3");
				return false;
			}

			// CERT writes raw linear HDR (RGBA16_FLOAT). The default colour space of a 16F flip
			// swapchain is gamma-encoded, which makes the image look almost black. scRGB tells
			// Windows the values are linear and it tone-maps them for the display.
			UINT colorSpaceSupport = 0;
			if (SUCCEEDED(g_swapChain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &colorSpaceSupport)) &&
				(colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
				const HRESULT colorSpaceHr = g_swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
				logger::info("[Host] preview swapchain colour space: scRGB hr=0x{:08X}", static_cast<uint32_t>(colorSpaceHr));
			} else {
				logger::warn("[Host] preview swapchain does not support scRGB colour space; image may look dark");
			}

			return true;
		}

		bool CreateBackBufferHandles()
		{
			auto* device = Renderer::GetSingleton()->GetDevice();
			if (!device) {
				return false;
			}

			g_backbuffers.clear();
			for (UINT i = 0; i < 2; ++i) {
				winrt::com_ptr<ID3D12Resource> buffer;
				if (FAILED(g_swapChain->GetBuffer(i, IID_PPV_ARGS(buffer.put())))) {
					logger::error("[Host] GetBuffer({}) failed", i);
					return false;
				}

				nvrhi::TextureDesc textureDesc{};
				textureDesc.width = g_width;
				textureDesc.height = g_height;
				textureDesc.format = nvrhi::Format::RGBA16_FLOAT;
				textureDesc.isRenderTarget = true;
				textureDesc.dimension = nvrhi::TextureDimension::Texture2D;
				textureDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::Present);
				textureDesc.setDebugName(std::format("Host preview backbuffer {}", i).c_str());

				auto handle = device->createHandleForNativeTexture(nvrhi::ObjectTypes::D3D12_Resource, nvrhi::Object(buffer.get()), textureDesc);
				if (!handle) {
					logger::error("[Host] createHandleForNativeTexture failed for preview backbuffer {}", i);
					return false;
				}
				g_backbuffers.push_back(handle);
			}
			return true;
		}
	}

	bool EnsureInitialized()
	{
		if (g_ready) {
			return true;
		}

		auto* renderer = Renderer::GetSingleton();
		if (!renderer || !renderer->GetDevice()) {
			return false;
		}

		const auto resolution = renderer->GetResolution();
		if (resolution.x == 0 || resolution.y == 0) {
			return false;
		}

		if (g_window && (g_width != resolution.x || g_height != resolution.y)) {
			logger::warn("[Host] preview resolution changed {}x{} -> {}x{}, re-creating swapchain", g_width, g_height, resolution.x, resolution.y);
			Shutdown();
		}

		g_width = resolution.x;
		g_height = resolution.y;

		if (!g_window && !CreatePreviewWindow(g_width, g_height)) {
			return false;
		}
		if (!g_swapChain && !CreateSwapChain(g_width, g_height)) {
			return false;
		}
		if (g_backbuffers.empty() && !CreateBackBufferHandles()) {
			return false;
		}

		g_ready = true;
		logger::info("[Host] preview window ready: {}x{}, own swapchain, format R16G16B16A16_FLOAT", g_width, g_height);
		return true;
	}

	void Copy(nvrhi::ICommandList* a_commandList)
	{
		if (!a_commandList || !EnsureInitialized()) {
			return;
		}

		auto* main = Renderer::GetSingleton()->RenderTargetManager().GetTexture(RenderTarget::Main);
		if (!main) {
			return;
		}

		const auto index = g_swapChain->GetCurrentBackBufferIndex();
		if (index >= g_backbuffers.size() || !g_backbuffers[index]) {
			return;
		}

		a_commandList->copyTexture(g_backbuffers[index], nvrhi::TextureSlice(), main, nvrhi::TextureSlice());
	}

	void Present()
	{
		if (!g_ready || !g_swapChain) {
			return;
		}
		if (g_window) {
			MSG msg{};
			while (::PeekMessageW(&msg, g_window, 0, 0, PM_REMOVE)) {
				::TranslateMessage(&msg);
				::DispatchMessageW(&msg);
			}
		}
		g_swapChain->Present(0, 0);
	}

	void Shutdown()
	{
		g_backbuffers.clear();
		g_swapChain = nullptr;
		g_ready = false;
		if (g_window) {
			::DestroyWindow(g_window);
			g_window = nullptr;
		}
	}
}
