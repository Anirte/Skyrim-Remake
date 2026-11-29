#include "Bootstrap.h"
#include "HostContext.h"
#include "D3D11On12.h"
#include "DeveloperSettings.h"
#include "Renderer.h"
#include "Scene.h"

#include <dxgi1_6.h>

namespace Host::Bootstrap
{
	namespace
	{
		bool g_active = false;
		bool g_checked = false;
		bool g_ownedByCS = false;
		uint2 g_renderTargetsResolution{};
		std::chrono::steady_clock::time_point g_lastFrame{};
		std::uint64_t g_frames = 0;

		void EnsureBootstrapRenderTargets(uint2 a_resolution)
		{
			auto* certRenderer = Renderer::GetSingleton();
			if (!certRenderer || !certRenderer->IsInitialized() || a_resolution.x == 0 || a_resolution.y == 0) {
				return;
			}

			auto* rts = certRenderer->GetRenderTargets();
			if (!rts->normalRoughness || g_renderTargetsResolution != a_resolution) {
				nvrhi::TextureDesc desc{};
				desc.width = a_resolution.x;
				desc.height = a_resolution.y;
				desc.format = nvrhi::Format::RGBA16_FLOAT;
				desc.dimension = nvrhi::TextureDimension::Texture2D;
				desc.isUAV = true;
				desc.initialState = nvrhi::ResourceStates::UnorderedAccess;
				desc.keepInitialState = true;
				desc.debugName = "Bootstrap NormalRoughness";

				rts->normalRoughness = certRenderer->GetDevice()->createTexture(desc);
				g_renderTargetsResolution = a_resolution;
			}

			if (!rts->albedo) {
				rts->albedo = certRenderer->GetBlackTexture();
			}
			if (!rts->gnmao) {
				rts->gnmao = certRenderer->GetGrayTexture();
			}
		}

		bool InitFromEngine()
		{
			auto* certRenderer = Renderer::GetSingleton();
			const bool on12Active = Host::D3D11On12::IsActive();

			if (certRenderer->IsInitialized() && !on12Active) {
				// Community Shaders already owns the renderer - nothing to bootstrap.
				g_ownedByCS = true;
				logger::info("[Host] bootstrap: renderer already initialized by Community Shaders; host bootstrap disabled");
				return false;
			}

			auto* engineWindowRenderer = RE::BSGraphics::Renderer::GetSingleton();
			if (!engineWindowRenderer) {
				return false;
			}

			if (!on12Active) {
				// The engine exposes its own W32 wrappers; convert to the real COM interface.
				auto* d3d11Device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
				if (!d3d11Device) {
					return false;
				}

				// The D3D12 device must live on the same adapter as the engine's D3D11 device.
				winrt::com_ptr<IDXGIDevice> dxgiDevice;
				if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())))) {
					logger::error("[Host] bootstrap: engine D3D11 device has no IDXGIDevice");
					return false;
				}
				winrt::com_ptr<IDXGIAdapter> adapter;
				if (FAILED(dxgiDevice->GetAdapter(adapter.put()))) {
					logger::error("[Host] bootstrap: GetAdapter failed");
					return false;
				}

				if (!Host::CreateOwnDevice(adapter.get())) {
					logger::error("[Host] bootstrap: failed to create D3D12 device/queues on the engine adapter");
					return false;
				}

				winrt::com_ptr<ID3D11Device5> d3d11Device5;
				if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(d3d11Device5.put())))) {
					logger::error("[Host] bootstrap: engine device is not ID3D11Device5");
					return false;
				}

				Host::SetGraphicsQueue(Host::GetGraphicsQueue());
				RendererSettings rendererSettings{};
				if (!certRenderer->Initialize(&rendererSettings, d3d11Device5.get(), Host::GetDevice(), Host::GetGraphicsQueue(), Host::GetComputeQueue(), Host::GetCopyQueue())) {
					logger::error("[Host] bootstrap: CERT Renderer::Initialize failed");
					return false;
				}
			} else {
				Host::SetGraphicsQueue(Host::GetGraphicsQueue());
			}

			// Scene buffers (camera/feature/Sobol) are created by Scene::Initialize and need a live
			// renderer, so this runs only now - Community Shaders does the same via CERT's Initialize().
			Scene::GetSingleton()->Initialize();

			// Resolution from the engine window (same size the game renders at).
			const auto& window = engineWindowRenderer->GetRuntimeData().renderWindows[0];
			const uint2 resolution{ static_cast<uint32_t>(window.windowWidth), static_cast<uint32_t>(window.windowHeight) };
			if (resolution.x && resolution.y) {
				certRenderer->SetResolution(resolution);
				EnsureBootstrapRenderTargets(resolution);
			}

			Settings settings{};
			settings.Enabled = true;
			settings.GeneralSettings.Mode = Mode::PathTracing;
			switch (DeveloperSettings::Get().hostDenoiser) {
			case 0: settings.GeneralSettings.Denoiser = Denoiser::None; break;
			case 2: settings.GeneralSettings.Denoiser = Denoiser::NRD_Reblur; break;
			default: settings.GeneralSettings.Denoiser = Denoiser::NRD_Relax; break;
			}
			Scene::GetSingleton()->UpdateSettings(settings);

			logger::info("[Host] bootstrap: CERT renderer initialized ({}) resolution {}x{}",
				on12Active ? "D3D11On12" : "fallback", resolution.x, resolution.y);
			return true;
		}
	}

	void TryStart()
	{
		if (!DeveloperSettings::Get().hostBootstrap || g_checked || g_active || g_ownedByCS) {
			return;
		}
		g_checked = true;
		g_active = InitFromEngine();
		if (g_active) {
			logger::info("[Host] bootstrap active: CERT drives its own frames without Community Shaders");
		}
	}

	void FrameTick()
	{
		if (!g_active) {
			return;
		}

		thread_local bool inTick = false;
		if (inTick) {
			return;
		}
		struct Guard { bool& flag; ~Guard() { flag = false; } } guard{ inTick };
		inTick = true;

		// Render-pass hooks also fire for the main-menu background: there is no player/camera then,
		// and CERT needs a real world camera to render.
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->GetParentCell() || !RE::BSGraphics::RendererShadowState::GetSingleton()) {
			return;
		}

		if (auto* ui = RE::UI::GetSingleton()) {
			if (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::FaderMenu::MENU_NAME)) {
				return;
			}
		}

		// Drive at most ~120 fps: the hook fires for every render pass of every frame.
		const auto now = std::chrono::steady_clock::now();
		const int throttleMs = DeveloperSettings::Get().frameThrottleMs;
		if (throttleMs > 0 && now - g_lastFrame < std::chrono::milliseconds(throttleMs)) {
			return;
		}
		g_lastFrame = now;

		auto* certRenderer = Renderer::GetSingleton();
		EnsureBootstrapRenderTargets(certRenderer->GetResolution());

		auto* scene = Scene::GetSingleton();
		scene->UpdateCameraData();
		scene->Execute();
		certRenderer->PostExecution();

		++g_frames;
		if (g_frames == 1 || g_frames == 60 || g_frames % 600 == 0) {
			logger::info("[Host] bootstrap frames: {}", g_frames);
		}
	}

	bool IsActive()
	{
		return g_active;
	}
}
