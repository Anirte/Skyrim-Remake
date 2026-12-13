#include "Preview.h"
#include "GamePresent.h"
#include "HostContext.h"
#include "DeveloperSettings.h"
#include "Renderer.h"
#include "ShaderUtils.h"

#include <dxgi1_6.h>
#include <atomic>
#include <chrono>
#include <thread>

namespace Host::Preview
{
	namespace
	{
		HWND g_window = nullptr;
		winrt::com_ptr<IDXGISwapChain3> g_swapChain;
		std::vector<nvrhi::TextureHandle> g_backbuffers;
		std::vector<nvrhi::BindingSetHandle> g_bindingSets;
		// Swapchain buffers are created by DXGI without D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		// so they cannot be UAV targets: the tonemap writes here and the result is copied to the
		// backbuffer.
		nvrhi::TextureHandle g_tonemapTarget;
		nvrhi::TextureHandle g_engineOverlay;
		nvrhi::ITexture* g_boundOverlay = nullptr;
		uint32_t g_width = 0;
		uint32_t g_height = 0;
		bool g_ready = false;
	bool g_headless = false;   // no preview window/swapchain: only the PT composite runs

		nvrhi::BindingLayoutHandle g_bindingLayout;
		nvrhi::ComputePipelineHandle g_pipeline;
		nvrhi::BufferHandle g_constantBuffer;
		std::thread g_visibilityThread;
		std::atomic<bool> g_visibilityThreadStop{ false };
		std::atomic<bool> g_overlayForcedHidden{ false };

		HWND GetGameWindow()
		{
			auto* main = RE::Main::GetSingleton();
			return main ? reinterpret_cast<HWND>(main->wnd) : nullptr;
		}

		// The preview is a passive overlay, not an application window. Showing it only while the game
		// itself is in the foreground keeps Alt-Tab and every other desktop window usable; running the
		// check on its own thread (instead of the render loop) means the overlay still disappears when
		// the engine stops presenting while unfocused. Ctrl+F11 toggles it manually.
		void StartVisibilityWatchdog()
		{
			g_visibilityThreadStop = false;
			g_visibilityThread = std::thread([]() {
				bool shown = true;
				bool toggleHeld = false;
				while (!g_visibilityThreadStop.load(std::memory_order_relaxed)) {
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					const HWND window = g_window;
					if (!window) {
						break;
					}

					const bool ctrl = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
					const bool f11 = (::GetAsyncKeyState(VK_F11) & 0x8000) != 0;
					if (ctrl && f11 && !toggleHeld) {
						const bool forced = !g_overlayForcedHidden.load(std::memory_order_relaxed);
						g_overlayForcedHidden = forced;
						logger::info("[Host] preview overlay {}", forced ? "hidden (Ctrl+F11)" : "visible (Ctrl+F11)");
					}
					toggleHeld = ctrl && f11;

					bool shouldShow = false;
					if (!g_overlayForcedHidden.load(std::memory_order_relaxed)) {
						const HWND foreground = ::GetForegroundWindow();
						const HWND gameWindow = GetGameWindow();
						shouldShow = gameWindow != nullptr && (foreground == gameWindow || foreground == window);
					}

					if (shouldShow != shown) {
						shown = shouldShow;
						::ShowWindow(window, shouldShow ? SW_SHOWNOACTIVATE : SW_HIDE);
						logger::info("[Host] preview window {}", shouldShow ? "shown" : "hidden (game not in foreground)");
					}
				}
			});
		}

		void StopVisibilityWatchdog()
		{
			g_visibilityThreadStop = true;
			if (g_visibilityThread.joinable()) {
				g_visibilityThread.join();
			}
		}

				struct TonemapConstants
		{
			float exposure;
			float passthrough;   // 1 = hand the linear HDR frame to D3D11On12 unchanged (no ACES here)
			float markerOrigin[2];
			float markerSize[2];
			float markerColor[3];
			float markerEnabled;
			float padding1[2];
		};

		// ---- Optional PT frame dump (diagnostics) -------------------------------------------
		// Writes the tonemapped PT image that the preview shows (centre 640x360 crop) to disk, so the
		// actual renderer output can be inspected without relying on window captures.
		nvrhi::StagingTextureHandle g_dumpStaging;
		bool g_dumpPending = false;
		uint32_t g_dumpFileIndex = 0;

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
			if (const void* mapped = a_device->mapStagingTexture(g_dumpStaging, nvrhi::TextureSlice().setWidth(640).setHeight(360), nvrhi::CpuAccessMode::Read, &rowPitch)) {
				std::error_code ec;
				std::filesystem::create_directories(DumpDirectory(), ec);
				const auto rawPath = DumpDirectory() / std::format("pt_{:05}.raw", g_dumpFileIndex);
				if (FILE* f = fopen(rawPath.string().c_str(), "wb")) {
					const auto* base = static_cast<const std::uint8_t*>(mapped);
					for (uint32_t y = 0; y < 360; ++y) {
						fwrite(base + static_cast<size_t>(y) * rowPitch, 1, 640 * 4, f);
					}
					fclose(f);
					logger::info("[Host] preview: dumped PT frame {}", rawPath.string());
				}
				a_device->unmapStagingTexture(g_dumpStaging);
			}
			g_dumpPending = false;
		}

		void QueueDump(nvrhi::ICommandList* a_commandList, nvrhi::IDevice* a_device, nvrhi::ITexture* a_source)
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
			const uint32_t sourceX = (g_width > 640) ? (g_width - 640) / 2 : 0;
			const uint32_t sourceY = (g_height > 360) ? (g_height - 360) / 2 : 0;
			a_commandList->copyTexture(g_dumpStaging, nvrhi::TextureSlice().setWidth(640).setHeight(360), a_source,
				nvrhi::TextureSlice().setOrigin(sourceX, sourceY, 0).setWidth(640).setHeight(360));
			g_dumpPending = true;
			g_dumpFileIndex++;
		}

		LRESULT CALLBACK WindowProc(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
		{
			switch (a_message) {
			case WM_CLOSE:
				::DestroyWindow(a_window);
				return 0;
			case WM_DESTROY:
				return 0;
			// The preview is a passive display: never take focus or keyboard/mouse input away from the
			// game, otherwise the player cannot move and Alt-Tab gets stuck behind a topmost window.
			case WM_MOUSEACTIVATE:
				return MA_NOACTIVATE;
			case WM_NCHITTEST:
				return HTTRANSPARENT;
			case WM_SETFOCUS:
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

			// Size the window so its CLIENT area matches the render resolution exactly (otherwise the
			// preview shows black bands around the image).
			RECT rect{ 0, 0, static_cast<LONG>(a_width), static_cast<LONG>(a_height) };
			::AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
			int windowWidth = rect.right - rect.left;
			int windowHeight = rect.bottom - rect.top;

			const bool fullscreen = DeveloperSettings::Get().previewFullscreen;
			const int screenWidth = ::GetSystemMetrics(SM_CXSCREEN);
			const int screenHeight = ::GetSystemMetrics(SM_CYSCREEN);
			if (fullscreen) {
				windowWidth = screenWidth;
				windowHeight = screenHeight;
			} else if (windowWidth > screenWidth * 9 / 10 || windowHeight > screenHeight * 9 / 10) {
				// Windowed mode must stay usable next to the game window: scale a 4K-ish preview down
				// so it never covers the whole desktop.
				const float scaleX = static_cast<float>(screenWidth) * 0.7f / static_cast<float>(windowWidth);
				const float scaleY = static_cast<float>(screenHeight) * 0.7f / static_cast<float>(windowHeight);
				const float scale = std::min(scaleX, scaleY);
				windowWidth = std::max(320, static_cast<int>(static_cast<float>(windowWidth) * scale));
				windowHeight = std::max(240, static_cast<int>(static_cast<float>(windowHeight) * scale));
			}

			// WS_EX_NOACTIVATE: clicking the preview never activates it (the game keeps keyboard/mouse).
			// WS_EX_TOOLWINDOW: keeps it out of the Alt-Tab list.
			// WS_EX_TOPMOST: stays above the game window. Input pass-through is handled in WindowProc.
			const DWORD exStyle = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
			g_window = ::CreateWindowExW(exStyle, className, L"CERT host preview",
				fullscreen ? WS_POPUP : (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME),
				0, 0, windowWidth, windowHeight,
				nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
			if (!g_window) {
				logger::error("[Host] CreateWindowExW failed, error {}", ::GetLastError());
				return false;
			}

			::ShowWindow(g_window, SW_SHOWNOACTIVATE);
			::UpdateWindow(g_window);
			StartVisibilityWatchdog();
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
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // tonemapped LDR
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
				textureDesc.format = nvrhi::Format::RGBA8_UNORM;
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

		bool g_gameWindowCopyWritten = false;

		// ---- One-shot full-resolution engine-frame dump (compositing analysis) ---------------
		nvrhi::StagingTextureHandle g_overlayDumpStaging;
		bool g_overlayDumpPending = false;
		bool g_overlayDumpDone = false;
		bool g_engineOverlayFilled = false;

		void QueueOverlayDump(nvrhi::ICommandList* a_commandList, nvrhi::IDevice* a_device, nvrhi::ITexture* a_source)
		{
			if (!a_commandList || !a_source) {
				return;
			}
			if (!g_overlayDumpStaging) {
				nvrhi::TextureDesc desc{};
				desc.width = g_width;
				desc.height = g_height;
				desc.format = nvrhi::Format::RGBA8_UNORM;
				desc.dimension = nvrhi::TextureDimension::Texture2D;
				g_overlayDumpStaging = a_device->createStagingTexture(desc, nvrhi::CpuAccessMode::Read);
				if (!g_overlayDumpStaging) {
					return;
				}
			}
			a_commandList->copyTexture(g_overlayDumpStaging, nvrhi::TextureSlice().setWidth(g_width).setHeight(g_height), a_source,
				nvrhi::TextureSlice().setWidth(g_width).setHeight(g_height));
			g_overlayDumpPending = true;
		}

		void FlushOverlayDump(nvrhi::IDevice* a_device)
		{
			if (!g_overlayDumpPending || !g_overlayDumpStaging) {
				return;
			}
			size_t rowPitch = 0;
			if (const void* mapped = a_device->mapStagingTexture(g_overlayDumpStaging, nvrhi::TextureSlice().setWidth(g_width).setHeight(g_height), nvrhi::CpuAccessMode::Read, &rowPitch)) {
				std::error_code ec;
				std::filesystem::create_directories(DumpDirectory(), ec);
				const auto path = DumpDirectory() / "overlay_full.raw";
				if (FILE* f = fopen(path.string().c_str(), "wb")) {
					const auto* base = static_cast<const std::uint8_t*>(mapped);
					for (uint32_t y = 0; y < g_height; ++y) {
						fwrite(base + static_cast<size_t>(y) * rowPitch, 1, static_cast<size_t>(g_width) * 4, f);
					}
					fclose(f);
					logger::info("[Host] preview: dumped engine overlay {}x{} to {}", g_width, g_height, path.string());
				}
				a_device->unmapStagingTexture(g_overlayDumpStaging);
			}
			g_overlayDumpPending = false;
			g_overlayDumpDone = true;
		}

		bool CreateTonemapPipeline()
		{
			auto* renderer = Renderer::GetSingleton();
			auto* device = renderer->GetDevice();
			if (!device) {
				return false;
			}
			nvrhi::BindingLayoutDesc layoutDesc;
			layoutDesc.visibility = nvrhi::ShaderType::Compute;
			layoutDesc.bindings = {
				nvrhi::BindingLayoutItem::VolatileConstantBuffer(0),
				nvrhi::BindingLayoutItem::Texture_SRV(0),
				nvrhi::BindingLayoutItem::Texture_SRV(1),
				nvrhi::BindingLayoutItem::Texture_UAV(0)
			};
			g_bindingLayout = device->createBindingLayout(layoutDesc);
			if (!g_bindingLayout) {
				return false;
			}

			winrt::com_ptr<IDxcBlob> shaderBlob;
			try {
				ShaderUtils::CompileShader(shaderBlob, L"data/shaders/PreviewComposite.hlsl", {}, ShaderStage::Compute, L"main");
			} catch (const std::exception& e) {
				logger::error("[Host] preview tonemap shader failed to compile: {}", e.what());
				return false;
			}
			if (!shaderBlob) {
				return false;
			}

			auto computeShader = device->createShader({ nvrhi::ShaderType::Compute, "", "main" }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
			auto pipelineDesc = nvrhi::ComputePipelineDesc()
				.setComputeShader(computeShader)
				.addBindingLayout(g_bindingLayout);
			g_pipeline = device->createComputePipeline(pipelineDesc);
			if (!g_pipeline) {
				return false;
			}

			g_constantBuffer = device->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
				sizeof(TonemapConstants), "Host preview tonemap constants", 16));
			return g_constantBuffer != nullptr;
		}
	}

	bool IsReady()
	{
		return g_ready && g_swapChain && g_tonemapTarget;
	}

	bool ConsumeGameWindowCopyWritten()
	{
		const bool written = g_gameWindowCopyWritten;
		g_gameWindowCopyWritten = false;
		return written;
	}

	void NotifyEngineOverlayFilled()
	{
		g_engineOverlayFilled = true;
	}

	bool BlitToGameBackBuffer()
	{
		if (!IsReady()) {
			return false;
		}
		auto* renderer = Renderer::GetSingleton();
		auto* device = renderer ? renderer->GetDevice() : nullptr;
		if (!device) {
			return false;
		}
		auto* gameBackBuffer = Host::GamePresent::GetCurrentBackBuffer();
		if (!gameBackBuffer) {
			return false;
		}
		auto commandList = device->createCommandList();
		if (!commandList) {
			return false;
		}
		commandList->open();
		commandList->beginTrackingTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
		commandList->copyTexture(gameBackBuffer, nvrhi::TextureSlice(), g_tonemapTarget, nvrhi::TextureSlice());
		commandList->close();
		device->executeCommandList(commandList);
		return true;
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

		if (DeveloperSettings::Get().previewWindow) {
			if (!g_window && !CreatePreviewWindow(g_width, g_height)) {
				return false;
			}
			if (!g_swapChain && !CreateSwapChain(g_width, g_height)) {
				return false;
			}
			if (g_backbuffers.empty() && !CreateBackBufferHandles()) {
				return false;
			}
		} else {
			g_headless = true;
		}
		if (!g_tonemapTarget) {
			nvrhi::TextureDesc targetDesc{};
			targetDesc.width = g_width;
			targetDesc.height = g_height;
			targetDesc.format = nvrhi::Format::RGBA16_FLOAT;
			targetDesc.isUAV = true;
			targetDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
			targetDesc.keepInitialState = false;
			targetDesc.dimension = nvrhi::TextureDimension::Texture2D;
			targetDesc.setDebugName("Host preview tonemap target");
			g_tonemapTarget = renderer->GetDevice()->createTexture(targetDesc);
			g_bindingSets.clear();
			if (!g_tonemapTarget) {
				logger::error("[Host] failed to create preview tonemap target");
				return false;
			}
		}
		if (!g_engineOverlay) {
			nvrhi::TextureDesc overlayDesc{};
			overlayDesc.width = g_width;
			overlayDesc.height = g_height;
			overlayDesc.format = nvrhi::Format::RGBA8_UNORM;
			overlayDesc.dimension = nvrhi::TextureDimension::Texture2D;
			overlayDesc.initialState = nvrhi::ResourceStates::ShaderResource;
			overlayDesc.keepInitialState = true;
			overlayDesc.setDebugName("Host preview engine overlay");
			g_engineOverlay = renderer->GetDevice()->createTexture(overlayDesc);
			g_bindingSets.clear();
			if (!g_engineOverlay) {
				logger::error("[Host] failed to create preview engine overlay");
				return false;
			}
		}
		if (!g_pipeline && !CreateTonemapPipeline()) {
			return false;
		}

		g_ready = true;
		logger::info("[Host] preview window ready: {}x{} client, tonemapped LDR swapchain", g_width, g_height);
		return true;
	}

	void Copy(nvrhi::ICommandList* a_commandList)
	{
		if (!a_commandList || !EnsureInitialized()) {
			return;
		}

		auto* device = Renderer::GetSingleton()->GetDevice();
		if (DeveloperSettings::Get().dumpEngineOverlay) {
			FlushOverlayDump(device);
		}

		auto* main = Renderer::GetSingleton()->RenderTargetManager().GetTexture(RenderTarget::Main);
		if (!main) {
			return;
		}

		const auto index = g_headless ? std::size_t{ 0 } : g_swapChain->GetCurrentBackBufferIndex();
		if (!g_headless && (index >= g_backbuffers.size() || !g_backbuffers[index])) {
			return;
		}

		if (g_bindingSets.size() <= index) {
			g_bindingSets.resize(index + 1);
		}
		if (!g_bindingSets[index] || g_boundOverlay != g_engineOverlay) {
			nvrhi::BindingSetDesc setDesc;
			setDesc.bindings = {
				nvrhi::BindingSetItem::ConstantBuffer(0, g_constantBuffer),
				nvrhi::BindingSetItem::Texture_SRV(0, main),
				nvrhi::BindingSetItem::Texture_SRV(1, g_engineOverlay),
				nvrhi::BindingSetItem::Texture_UAV(0, g_tonemapTarget)
			};
			g_bindingSets[index] = Renderer::GetSingleton()->GetDevice()->createBindingSet(setDesc, g_bindingLayout);
			g_boundOverlay = g_engineOverlay;
		}

		TonemapConstants constants{};
		constants.exposure = static_cast<float>(DeveloperSettings::Get().hostExposurePermille) / 1000.0f;
		// D3D11On12 composites this texture into kMAIN and owns the display transform (ACES / AgX /
		// Raw Bypass, ACEScg -> sRGB and the gamma choice). Tonemapping here as well would apply a
		// second ACES pass on top, which also misinterprets linear ACEScg as linear sRGB and shifts
		// neutral colours towards green, so the frame is handed over untouched.
		constants.passthrough = 1.0f;
		a_commandList->writeBuffer(g_constantBuffer, &constants, sizeof(constants));

		// nvrhi cannot guess the prior state of a texture it did not create this frame; declare it.
		// The engine overlay is filled by the D3D11On12 present path with a raw D3D12 copy and is left
		// in the shader-resource state there.
		a_commandList->beginTrackingTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::UnorderedAccess);
		if (g_engineOverlay) {
			a_commandList->beginTrackingTextureState(g_engineOverlay, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
			if (DeveloperSettings::Get().dumpEngineOverlay && g_engineOverlayFilled && !g_overlayDumpDone) {
				QueueOverlayDump(a_commandList, device, g_engineOverlay);
			}
		}

		nvrhi::ComputeState state;
		state.pipeline = g_pipeline;
		state.bindings = { g_bindingSets[index] };
		a_commandList->setComputeState(state);
		a_commandList->dispatch((g_width + 7) / 8, (g_height + 7) / 8, 1);

		if (!g_headless) {
			// The swapchain backbuffer cannot be a UAV target, so copy the tonemapped result into it.
			a_commandList->copyTexture(g_backbuffers[index], nvrhi::TextureSlice(), g_tonemapTarget, nvrhi::TextureSlice());
		}

		// [remake] The D3D11 side reads this texture through a D3D11On12 wrapped resource (see
		// Host::D3D11On12::CompositePathTracedToEngine) on another queue, so leave a real barrier:
		// beginTrackingTextureState only records a state for nvrhi's own tracking and emits no
		// transition here, which let the copy and the D3D11 read race.
		a_commandList->setTextureState(g_tonemapTarget, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
		a_commandList->commitBarriers();

		// Optional PT frame dump: capture the image the preview is about to show.
		const int dumpInterval = DeveloperSettings::Get().dumpFrames;
		const int dumpCount = DeveloperSettings::Get().dumpCount;
		if (dumpInterval > 0 && (dumpCount <= 0 || g_dumpFileIndex < static_cast<uint32_t>(dumpCount))) {
			FlushPendingDump(device);
			const auto frameIndex = Renderer::GetSingleton()->GetFrameIndex();
			if ((frameIndex % static_cast<uint64_t>(dumpInterval)) == 0) {
				QueueDump(a_commandList, device, g_tonemapTarget);
			}
		}
	}

	void Present()
	{
		if (!g_ready || !g_swapChain || g_headless) {
			return;
		}
		if (g_window) {
			MSG msg{};
			while (::PeekMessageW(&msg, g_window, 0, 0, PM_REMOVE)) {
				::TranslateMessage(&msg);
				::DispatchMessageW(&msg);
			}
		}
		const HRESULT presentHr = g_swapChain->Present(0, 0);
		static std::uint32_t presentLog = 0;
		if ((presentLog++ % 120) == 0) {
			UINT lastPresent = 0;
			g_swapChain->GetLastPresentCount(&lastPresent);
			logger::info("[Host] preview present: hr=0x{:08X} lastPresent={} index={}",
				static_cast<std::uint32_t>(presentHr), lastPresent, g_swapChain->GetCurrentBackBufferIndex());
		}
	}

	ID3D12Resource* GetPathTracedComposite()
	{
		if (!g_tonemapTarget) {
			return nullptr;
		}
		return static_cast<ID3D12Resource*>(g_tonemapTarget->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
	}

	ID3D12Resource* GetEngineOverlayResource()
	{
		if (!g_engineOverlay) {
			return nullptr;
		}
		return static_cast<ID3D12Resource*>(g_engineOverlay->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
	}

	nvrhi::ITexture* GetEngineOverlayTexture()
	{
		return g_engineOverlay;
	}

	void Shutdown()
	{
		StopVisibilityWatchdog();
		g_bindingSets.clear();
		g_backbuffers.clear();
		g_tonemapTarget = nullptr;
		g_overlayDumpStaging = nullptr;
		g_overlayDumpPending = false;
		g_engineOverlay = nullptr;
		g_boundOverlay = nullptr;
		g_pipeline = nullptr;
		g_bindingLayout = nullptr;
		g_constantBuffer = nullptr;
		g_swapChain = nullptr;
		g_ready = false;
		if (g_window) {
			::DestroyWindow(g_window);
			g_window = nullptr;
		}
	}
}
