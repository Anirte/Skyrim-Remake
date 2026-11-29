#include "Bootstrap.h"
#include "Preview.h"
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

		// Temporary diagnostics for the "wrong view / stray tower" investigation: compare the camera
		// CERT renders with (shadow-state eye camera) against the player and the engine's world camera.
		float3 GetCertCameraPosition()
		{
			const auto* cameraData = Scene::GetSingleton()->GetCameraData();
			return cameraData ? cameraData->Position : float3(0.0f, 0.0f, 0.0f);
		}

		float3 GetCertCameraForward()
		{
			const auto& viewMat = Scene::GetSingleton()->GetCameraRuntimeData().viewMat;
			return float3(-viewMat.m[2][0], -viewMat.m[2][1], -viewMat.m[2][2]);
		}

		void LogCameraDiagnostics()
		{
			auto* scene = Scene::GetSingleton();
			auto* player = RE::PlayerCharacter::GetSingleton();
			const auto* cameraData = scene ? scene->GetCameraData() : nullptr;
			if (!cameraData || !player) {
				return;
			}

			const auto playerPos = player->GetPosition();
			const auto playerAngle = player->GetAngle();

			const auto& viewInverse = cameraData->ViewInverse;
			const float3 viewInversePos{ viewInverse.m[3][0], viewInverse.m[3][1], viewInverse.m[3][2] };
			const float3 viewForward = GetCertCameraForward();

			float3 worldCameraPos{ 0.0f, 0.0f, 0.0f };
			float3 worldCameraForward{ 0.0f, 0.0f, 0.0f };
			if (auto* worldCamera = RE::Main::WorldRootCamera()) {
				worldCameraPos = { worldCamera->world.translate.x, worldCamera->world.translate.y, worldCamera->world.translate.z };
				const auto& worldToCam = worldCamera->GetRuntimeData().worldToCam;
				worldCameraForward = { -worldToCam[2][0], -worldToCam[2][1], -worldToCam[2][2] };
			}

			logger::info(
				"[Host] cam diag: playerPos=({:.1f},{:.1f},{:.1f}) playerAng=({:.2f},{:.2f},{:.2f}) | posAdjust=({:.2f},{:.2f},{:.2f}) viPos=({:.2f},{:.2f},{:.2f}) fwd=({:.3f},{:.3f},{:.3f}) proj=({:.3f},{:.3f}) | worldCamPos=({:.1f},{:.1f},{:.1f}) worldCamFwd=({:.3f},{:.3f},{:.3f})",
				playerPos.x, playerPos.y, playerPos.z, playerAngle.x, playerAngle.y, playerAngle.z,
				cameraData->Position.x, cameraData->Position.y, cameraData->Position.z,
				viewInversePos.x, viewInversePos.y, viewInversePos.z, viewForward.x, viewForward.y, viewForward.z,
				scene->GetCameraRuntimeData().projMat.m[0][0], scene->GetCameraRuntimeData().projMat.m[1][1],
				worldCameraPos.x, worldCameraPos.y, worldCameraPos.z, worldCameraForward.x, worldCameraForward.y, worldCameraForward.z);

			// Raw matrices: the shadow-state camera can lag behind the engine's world camera while the
			// player moves. These lines tell which matrix to trust and how they relate.
			const auto& rt = scene->GetCameraRuntimeData();
			if (auto* worldCamera = RE::Main::WorldRootCamera()) {
				const auto& w2c = worldCamera->GetRuntimeData().worldToCam;
				const auto& view = rt.viewMat;
				logger::info("[Host] cam mat: shadowView=[{:.3f},{:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f},{:.3f}] worldToCam=[{:.3f},{:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f},{:.3f}]",
					view.m[0][0], view.m[0][1], view.m[0][2], view.m[0][3],
					view.m[1][0], view.m[1][1], view.m[1][2], view.m[1][3],
					view.m[2][0], view.m[2][1], view.m[2][2], view.m[2][3],
					w2c[0][0], w2c[0][1], w2c[0][2], w2c[0][3],
					w2c[1][0], w2c[1][1], w2c[1][2], w2c[1][3],
					w2c[2][0], w2c[2][1], w2c[2][2], w2c[2][3]);
			}

			// Which convention does the engine use for viewProj? If shadow viewProj == view * proj the
			// renderer's matrices are row-vector and can be rebuilt from a fresh view matrix.
			const auto computedViewProj = rt.viewMat * rt.projMat;
			float maxDiff = 0.0f;
			for (int row = 0; row < 4; ++row) {
				for (int column = 0; column < 4; ++column) {
					maxDiff = std::max(maxDiff, std::abs(computedViewProj.m[row][column] - rt.viewProjMatrixUnjittered.m[row][column]));
				}
			}
			logger::info("[Host] cam mat: viewProj-vs-view*proj diff={:.5f}", maxDiff);

			// Alternative camera sources: the camera node transform and the frustum/PlayerCamera FOV,
			// so a view matrix can be rebuilt every frame instead of relying on the (lagging) shadow state.
			if (auto* worldCamera = RE::Main::WorldRootCamera()) {
				const auto& rotation = worldCamera->world.rotate;
				const auto& frustum = worldCamera->GetRuntimeData2().viewFrustum;
				logger::info("[Host] cam node: rotate=[{:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f} | {:.3f},{:.3f},{:.3f}] frustum near={:.2f} far={:.1f} l={:.3f} r={:.3f} t={:.3f} b={:.3f} ortho={}",
					rotation.entry[0][0], rotation.entry[0][1], rotation.entry[0][2],
					rotation.entry[1][0], rotation.entry[1][1], rotation.entry[1][2],
					rotation.entry[2][0], rotation.entry[2][1], rotation.entry[2][2],
					frustum.fNear, frustum.fFar, frustum.fLeft, frustum.fRight, frustum.fTop, frustum.fBottom,
					frustum.bOrtho ? 1 : 0);
			}
			if (auto* playerCamera = RE::PlayerCamera::GetSingleton()) {
				const auto& cameraRuntime = playerCamera->GetRuntimeData2();
				logger::info("[Host] player camera: worldFOV={:.2f} firstPersonFOV={:.2f} pos=({:.1f},{:.1f},{:.1f}) yaw={:.3f} state={}",
					cameraRuntime.worldFOV, cameraRuntime.firstPersonFOV,
					cameraRuntime.pos.x, cameraRuntime.pos.y, cameraRuntime.pos.z, cameraRuntime.yaw,
					static_cast<std::uint32_t>(playerCamera->currentState ? playerCamera->currentState->id : 0xFF));
			}
		}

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

		void DisableVanillaScreenSpaceEffects()
	{
		struct Entry
		{
			const char* name;
			bool           value;
		};
		static constexpr Entry kSettings[] = {
			{ "bSAOEnable:Display", false },                    // vanilla SSAO (the "photo of shadows" source)
			{ "bSAO_CS_Enable:Display", false },                 // compute-shader SSAO toggle
			{ "bUseTAA:Display", false },                        // temporal anti-aliasing
			{ "bFXAAEnabled:Display", false },                   // fast approximate anti-aliasing
			{ "bScreenSpaceReflectionEnabled:Display", false },  // screen-space reflections
			{ "bIBLFEnable:Display", false },                    // image-based lighting fill
			{ "bVolumetricLightingEnable:Display", false },      // volumetric lighting
			{ "bDoDepthOfField:Imagespace", false },             // depth of field (lives under [Imagespace])
			{ "bLensFlare:Imagespace", false },                  // lens flare
		};
		auto* collection = RE::INIPrefSettingCollection::GetSingleton();
		if (!collection) {
			return;
		}
		for (const auto& entry : kSettings) {
			auto* setting = collection->GetSetting(entry.name);
			if (!setting) {
				continue;
			}
			if (setting->GetType() == RE::Setting::Type::kBool) {
				setting->data.b = entry.value;
				logger::info("[Host] disabled vanilla screen-space setting {}", entry.name);
			}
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

			// Vanilla screen-space effects are computed from the gbuffer/depth buffers, which the culled
			// world passes no longer fill: SSAO then multiplies stale shadow patterns over the
			// path-traced image (camera-locked "photo of shadows"). Community Shaders disables these
			// passes the same way - through the game settings - because path tracing produces the
			// lighting itself.
			DisableVanillaScreenSpaceEffects();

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
		if (g_frames == 30 || g_frames % 120 == 0) {
			LogCameraDiagnostics();
			if (auto* sceneGraph = scene->GetSceneGraph()) {
				sceneGraph->LogWorldDiagnostics(GetCertCameraPosition(), GetCertCameraForward());
			}
		}
	}

	void CompositeFrameToEngine()
	{
		if (!g_active) {
			return;
		}
		// The engine's pending D3D11 work must reach the queue before CERT's D3D12 frame is submitted
		// (D3D11On12 contract), so flush first.
		Host::D3D11On12::FlushD3D11();
		FrameTick();
		if (auto* composite = Host::Preview::GetPathTracedComposite()) {
			Host::D3D11On12::CompositePathTracedToEngine(composite);
		}
	}

	bool IsActive()
	{
		return g_active;
	}
}
