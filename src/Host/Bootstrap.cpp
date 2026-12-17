#include "Bootstrap.h"
#include "Preview.h"
#include "HostContext.h"
#include "D3D11On12.h"
#include "PerfMenu.h"
#include "DeveloperSettings.h"
#include "Renderer.h"
#include "Renderer/RenderNode.h"

#include <d3d12.h>
#include "Scene.h"
#include "ShaderCache.h"
#include "ShaderWarmup.h"
#include "Utils/Shader.h"
#include "Utils/GpuBreadcrumbs.h"
#include "Utils/AftermathCrashDump.h"
#include "Utils/GpuVaTrace.h"
#include "Utils/VRAMTracker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <dxgi1_6.h>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Host::Bootstrap
{
	namespace
	{
		bool g_active = false;
		bool g_checked = false;
		bool g_ownedByCS = false;
		std::atomic<bool> g_ptEnabled = true;
		uint2 g_renderTargetsResolution{};
		std::chrono::steady_clock::time_point g_lastFrame{};
		std::uint64_t g_frames = 0;

		// Two-phase shader precompilation. Phase 1 blocks the main menu (only the active preset),
		// phase 2 keeps warming the remaining permutations on low-priority threads while the player
		// is already in game. Read by PerfMenu for the blocking screen and the small status line.
		std::mutex g_warmupMutex;
		std::atomic<bool> g_warmupStarted = false;
		std::atomic<bool> g_warmupActive = false;      // phase 1: blocking overlay + input lock
		std::atomic<bool> g_warmupFinished = false;    // both phases finished
		std::atomic<bool> g_bgActive = false;          // phase 2: silent background prewarm
		std::atomic<int> g_warmupCompleted = 0;
		std::atomic<int> g_warmupTotal = 0;
		std::atomic<int> g_bgCompleted = 0;
		std::atomic<int> g_bgTotal = 0;
		std::atomic<bool> g_warmupStop = false;
		std::mutex g_warmupThreadsMutex;
		std::vector<std::thread> g_warmupThreads;
		std::chrono::steady_clock::time_point g_warmupStartTime{};
		std::chrono::steady_clock::time_point g_phase1StartTime{};
		char g_warmupCurrentLabel[64] = "";

		void SetWarmupLabel(const char* a_label)
		{
			std::scoped_lock lock(g_warmupMutex);
			std::snprintf(g_warmupCurrentLabel, sizeof(g_warmupCurrentLabel), "%s", a_label ? a_label : "");
		}

		// Pull jobs from a shared cursor until the queue is empty or shutdown was requested.
		void RunWarmupJobs(const std::vector<ShaderWarmup::Job>& a_jobs, std::atomic<std::size_t>& a_next,
			std::atomic<int>& a_completed, const char* a_phaseTag)
		{
			for (;;) {
				if (g_warmupStop.load(std::memory_order_acquire)) {
					return;
				}
				const std::size_t index = a_next.fetch_add(1, std::memory_order_acq_rel);
				if (index >= a_jobs.size()) {
					return;
				}

				const auto& job = a_jobs[index];
				SetWarmupLabel(job.label.c_str());
				const auto t0 = std::chrono::steady_clock::now();

				// GetDXCDefines only stores pointers into job.defines, so the job must outlive the call.
				auto dxcDefines = Util::Shader::GetDXCDefines(job.defines);
				ShaderCache::GetShader(job.path, dxcDefines, job.stage, job.entryPoint);

				const float ms = std::chrono::duration<float, std::milli>(
					std::chrono::steady_clock::now() - t0).count();
				const int done = a_completed.fetch_add(1, std::memory_order_acq_rel) + 1;
				logger::info("[Host] shader warmup {}: [{}/{}] {} ready in {:.1f} ms",
					a_phaseTag, done, static_cast<int>(a_jobs.size()), job.label.c_str(), ms);
			}
		}

		void StartShaderWarmup(const Settings& a_baseSettings, bool a_useRayQuery)
		{
			if (!a_useRayQuery || g_warmupStarted.exchange(true)) {
				return;
			}

			ShaderWarmup::JobSet jobSet = ShaderWarmup::BuildJobs(a_baseSettings);
			if (jobSet.critical.empty() && jobSet.background.empty()) {
				return;
			}

			g_warmupTotal.store(static_cast<int>(jobSet.critical.size()), std::memory_order_release);
			g_bgTotal.store(static_cast<int>(jobSet.background.size()), std::memory_order_release);
			g_warmupCompleted.store(0, std::memory_order_release);
			g_bgCompleted.store(0, std::memory_order_release);
			g_warmupFinished.store(false, std::memory_order_release);
			g_bgActive.store(false, std::memory_order_release);
			g_warmupStartTime = std::chrono::steady_clock::now();
			if (!jobSet.critical.empty()) {
				SetWarmupLabel(jobSet.critical.front().label.c_str());
			}
			g_warmupActive.store(!jobSet.critical.empty(), std::memory_order_release);

			const unsigned phase1Threads = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);
			constexpr unsigned kPhase2Threads = 2;

			logger::info("[Host] shader warmup: phase 1 = {} variants on {} threads, phase 2 = {} variants on {} low-priority threads",
				jobSet.critical.size(), phase1Threads, jobSet.background.size(), kPhase2Threads);

			std::thread coordinator([critical = std::move(jobSet.critical),
				                        background = std::move(jobSet.background),
				                        phase1Threads]() {
				// ---- Phase 1: blocking, only what the current preset needs -------------------
				g_phase1StartTime = std::chrono::steady_clock::now();
				if (!critical.empty()) {
					std::atomic<std::size_t> next{ 0 };
					std::vector<std::thread> pool;
					pool.reserve(phase1Threads);
					for (unsigned i = 0; i < phase1Threads; ++i) {
						pool.emplace_back([&critical, &next]() {
							RunWarmupJobs(critical, next, g_warmupCompleted, "P1");
						});
					}
					for (auto& thread : pool) {
						thread.join();
					}
				}

				const float phase1Seconds = std::chrono::duration<float>(
					std::chrono::steady_clock::now() - g_phase1StartTime).count();
				logger::info("[Host] shader warmup: phase 1 finished ({} variants) in {:.2f} s - main menu unblocked",
					critical.size(), phase1Seconds);
				SetWarmupLabel("Ready");
				g_warmupActive.store(false, std::memory_order_release);

				// ---- Phase 2: background, low priority, never blocks the game ----------------
				if (!background.empty() && !g_warmupStop.load(std::memory_order_acquire)) {
					g_bgActive.store(true, std::memory_order_release);
					std::atomic<std::size_t> next{ 0 };
					std::vector<std::thread> pool;
					pool.reserve(kPhase2Threads);
					for (unsigned i = 0; i < kPhase2Threads; ++i) {
						pool.emplace_back([&background, &next]() {
							::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
							RunWarmupJobs(background, next, g_bgCompleted, "P2");
						});
					}
					for (auto& thread : pool) {
						thread.join();
					}
					g_bgActive.store(false, std::memory_order_release);

					const float totalSeconds = std::chrono::duration<float>(
						std::chrono::steady_clock::now() - g_warmupStartTime).count();
					logger::info("[Host] shader warmup: phase 2 finished ({} variants) in {:.2f} s total",
						background.size(), totalSeconds);
				}

				SetWarmupLabel("Done");
				g_warmupFinished.store(true, std::memory_order_release);
				g_bgActive.store(false, std::memory_order_release);
			});

			{
				std::scoped_lock lock(g_warmupThreadsMutex);
				g_warmupThreads.emplace_back(std::move(coordinator));
			}
		}

		void StopShaderWarmupImpl()
		{
			g_warmupStop.store(true, std::memory_order_release);

			std::vector<std::thread> threads;
			{
				std::scoped_lock lock(g_warmupThreadsMutex);
				threads.swap(g_warmupThreads);
			}
			for (auto& thread : threads) {
				if (!thread.joinable()) {
					continue;
				}
				if (thread.get_id() == std::this_thread::get_id()) {
					thread.detach();
				} else {
					thread.join();
				}
			}
		}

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
			// Real-time PT baseline (1 SPP, 2 bounces); raise in the menu or combine with ReSTIR GI / SHaRC.
			settings.RaytracingSettings.Bounces = 2;
			settings.RaytracingSettings.SamplesPerPixel = 1;
			// The light performance overlay needs per-pass timer queries; they are off otherwise.
			if (DeveloperSettings::Get().perfMenu) {
				settings.DebugSettings.Timings = TimingMode::Extended;
			}
			switch (DeveloperSettings::Get().hostDenoiser) {
			case 0: settings.GeneralSettings.Denoiser = Denoiser::None; break;
			case 2: settings.GeneralSettings.Denoiser = Denoiser::NRD_Reblur; break;
			default: settings.GeneralSettings.Denoiser = Denoiser::NRD_Relax; break;
			}
			// Override defaults with the user's saved menu settings so the game starts directly in their chosen state.
			Host::PerfMenu::LoadUserSettings(settings);
			g_ptEnabled.store(settings.Enabled, std::memory_order_release);
			Scene::GetSingleton()->UpdateSettings(settings);

			// Precompile main PT shader variants on a background thread while the user is in the main menu.
			StartShaderWarmup(settings, certRenderer->UseRayQuery(settings));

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

	static std::string WideToUtf8(const wchar_t* a_text)
	{
		if (!a_text || !*a_text)
			return {};
		const int size = ::WideCharToMultiByte(CP_UTF8, 0, a_text, -1, nullptr, 0, nullptr, nullptr);
		if (size <= 1)
			return {};
		std::string result(static_cast<std::size_t>(size - 1), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, a_text, -1, result.data(), size, nullptr, nullptr);
		return result;
	}

	static const char* DredOpName(D3D12_AUTO_BREADCRUMB_OP a_op)
	{
		switch (a_op) {
		case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SETMARKER";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BEGINEVENT";
		case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "ENDEVENT";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DRAWINSTANCED";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DRAWINDEXEDINSTANCED";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "EXECUTEINDIRECT";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "DISPATCH";
		case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "COPYBUFFERREGION";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "COPYTEXTUREREGION";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "COPYRESOURCE";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "COPYTILES";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "RESOLVESUBRESOURCE";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "CLEARRENDERTARGETVIEW";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "CLEARUNORDEREDACCESSVIEW";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "CLEARDEPTHSTENCILVIEW";
		case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "RESOURCEBARRIER";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "EXECUTEBUNDLE";
		case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "PRESENT";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "RESOLVEQUERYDATA";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BEGINSUBMISSION";
		case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "ENDSUBMISSION";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: return "DECODEFRAME";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: return "PROCESSFRAMES";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "ATOMICCOPYBUFFERUINT";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return "ATOMICCOPYBUFFERUINT64";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "RESOLVESUBRESOURCEREGION";
		case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WRITEBUFFERIMMEDIATE";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: return "DECODEFRAME1";
		case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SETPROTECTEDRESOURCESESSION";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: return "DECODEFRAME2";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: return "PROCESSFRAMES1";
		case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return "BUILDRAYTRACINGACCELERATIONSTRUCTURE";
		case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return "COPYRAYTRACINGACCELERATIONSTRUCTURE";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DISPATCHRAYS";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "INITIALIZEMETACOMMAND";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "EXECUTEMETACOMMAND";
		case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return "ESTIMATEMOTION";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: return "RESOLVEMOTIONVECTORHEAP";
		case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return "SETPIPELINESTATE1";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: return "INITIALIZEEXTENSIONCOMMAND";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: return "EXECUTEEXTENSIONCOMMAND";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DISPATCHMESH";
		case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME: return "ENCODEFRAME";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA: return "RESOLVEENCODEROUTPUTMETADATA";
		case D3D12_AUTO_BREADCRUMB_OP_BARRIER: return "BARRIER";
		case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST: return "BEGIN_COMMAND_LIST";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHGRAPH: return "DISPATCHGRAPH";
		case D3D12_AUTO_BREADCRUMB_OP_SETPROGRAM: return "SETPROGRAM";
		default: return "UNKNOWN";
		}
	}

	static void LogDredDiagnostics(ID3D12Device* a_device)
	{
		if (!a_device)
			return;
		winrt::com_ptr<ID3D12DeviceRemovedExtendedData> dred;
		const bool hasDred = SUCCEEDED(a_device->QueryInterface(IID_PPV_ARGS(dred.put())));
		if (!hasDred) {
			logger::warn("[DRED] ID3D12DeviceRemovedExtendedData unavailable");
		}
		else {
			D3D12_DRED_PAGE_FAULT_OUTPUT pageFault{};
			if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pageFault))) {
				logger::error("[DRED] PageFaultVA=0x{:X}", pageFault.PageFaultVA);
				auto logNodes = [](const char* a_tag, const D3D12_DRED_ALLOCATION_NODE* a_node) {
					int i = 0;
					for (; a_node && i < 8; a_node = a_node->pNext, ++i) {
						const std::string name = WideToUtf8(a_node->ObjectNameW);
						logger::error("[DRED] {}[{}] name='{}' allocType={}", a_tag, i, name,
							static_cast<uint32_t>(a_node->AllocationType));
					}
				};
				logNodes("Existing", pageFault.pHeadExistingAllocationNode);
				logNodes("RecentFreed", pageFault.pHeadRecentFreedAllocationNode);
			}
			else {
				logger::warn("[DRED] GetPageFaultAllocationOutput failed");
			}
		}

		// DRED v1.2: auto breadcrumbs with marker context strings (pBreadcrumbContexts).
		winrt::com_ptr<ID3D12DeviceRemovedExtendedData1> dred1;
		if (SUCCEEDED(a_device->QueryInterface(IID_PPV_ARGS(dred1.put())))) {
			D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
			if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&breadcrumbs)) && breadcrumbs.pHeadAutoBreadcrumbNode) {
				for (const D3D12_AUTO_BREADCRUMB_NODE1* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
					const uint32_t total = node->BreadcrumbCount;
					const uint32_t last = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
					if (last >= total || !node->pCommandHistory)
						continue;

					std::unordered_map<uint32_t, std::string> contexts;
					for (uint32_t i = 0; i < node->BreadcrumbContextsCount && node->pBreadcrumbContexts; ++i) {
						const auto& entry = node->pBreadcrumbContexts[i];
						contexts.emplace(entry.BreadcrumbIndex, WideToUtf8(entry.pContextString));
					}
					auto contextAt = [&contexts](uint32_t a_index) -> const std::string* {
						auto it = contexts.find(a_index);
						return it != contexts.end() ? &it->second : nullptr;
					};

					logger::error("[DRED] Breadcrumbs v1.2 list='{}' queue='{}' last={} total={} contexts={}",
						WideToUtf8(node->pCommandListDebugNameW), WideToUtf8(node->pCommandQueueDebugNameW),
						last, total, node->BreadcrumbContextsCount);

					// Innermost unclosed BEGINEVENT up to the last completed breadcrumb.
					std::vector<uint32_t> openEvents;
					for (uint32_t i = 0; i <= last && i < total; ++i) {
						const auto op = node->pCommandHistory[i];
						if (op == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT)
							openEvents.push_back(i);
						else if (op == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT && !openEvents.empty())
							openEvents.pop_back();
					}
					if (!openEvents.empty()) {
						const uint32_t openIndex = openEvents.back();
						const std::string* name = contextAt(openIndex);
						logger::error("[DRED]   unclosed BEGINEVENT breadcrumb[{}] name='{}'", openIndex, name ? *name : "<none>");
					}
					else {
						uint32_t markerIndex = UINT32_MAX;
						for (uint32_t i = 0; i <= last && i < total; ++i) {
							const auto op = node->pCommandHistory[i];
							if (op == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT || op == D3D12_AUTO_BREADCRUMB_OP_SETMARKER)
								markerIndex = i;
						}
						if (markerIndex != UINT32_MAX) {
							const std::string* name = contextAt(markerIndex);
							logger::error("[DRED]   last marker breadcrumb[{}] op={} name='{}'", markerIndex,
								static_cast<uint32_t>(node->pCommandHistory[markerIndex]), name ? *name : "<none>");
						}
						else {
							logger::error("[DRED]   no open marker before last completed breadcrumb");
						}
					}

					const uint32_t begin = last > 10 ? last - 10 : 0;
					const uint32_t end = std::min(total, last + 11);
					for (uint32_t op = begin; op < end; ++op) {
						const auto code = node->pCommandHistory[op];
						const std::string* ctx = contextAt(op);
						logger::error("[DRED]   breadcrumb[{}] op={}({}) ctx='{}'{}", op,
							static_cast<uint32_t>(code), DredOpName(code), ctx ? *ctx : "",
							op == last ? " <-- last completed" : "");
					}
				}
			}
			else {
				logger::warn("[DRED] GetAutoBreadcrumbsOutput1 returned no data");
			}
		}
		else {
			logger::warn("[DRED] ID3D12DeviceRemovedExtendedData1 unavailable");
			if (hasDred) {
				D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
				if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs)) && breadcrumbs.pHeadAutoBreadcrumbNode) {
					for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
						const uint32_t total = node->BreadcrumbCount;
						const uint32_t last = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
						if (last >= total || !node->pCommandHistory)
							continue;
						logger::error("[DRED] Breadcrumbs list='{}' queue='{}' last={} total={}",
							WideToUtf8(node->pCommandListDebugNameW), WideToUtf8(node->pCommandQueueDebugNameW), last, total);
						const uint32_t begin = last > 10 ? last - 10 : 0;
						const uint32_t end = std::min(total, last + 11);
						for (uint32_t op = begin; op < end; ++op) {
							const auto code = node->pCommandHistory[op];
							logger::error("[DRED]   breadcrumb[{}] op={}({}){}", op,
								static_cast<uint32_t>(code), DredOpName(code),
								op == last ? " <-- last completed" : "");
						}
					}
				}
			}
		}
	}

	static void LogVramUsage(const char* a_tag)
	{
		auto* renderer = Renderer::GetSingleton();
		auto* d3d12Device = renderer ? renderer->GetNativeD3D12Device() : nullptr;
		if (!d3d12Device)
			return;
		IDXGIFactory4* factory = nullptr;
		if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || !factory)
			return;
		IDXGIAdapter* adapter = nullptr;
		IDXGIAdapter3* adapter3 = nullptr;
		if (SUCCEEDED(factory->EnumAdapterByLuid(d3d12Device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) && adapter) {
			adapter->QueryInterface(IID_PPV_ARGS(&adapter3));
			adapter->Release();
		}
		factory->Release();
		if (!adapter3)
			return;
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
			auto* scene = Scene::GetSingleton();
			const bool remake = scene && scene->m_Settings.GeneralSettings.RemakePipeline;
			logger::info("[VRAM] {} usage={:.1f} MB / budget={:.1f} MB (remake={})", a_tag,
				static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0),
				static_cast<double>(info.Budget) / (1024.0 * 1024.0), remake ? 1 : 0);
		}
		adapter3->Release();
	}

	static bool DeviceLost()
	{
		auto* device = Host::GetDevice();
		const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
		if (SUCCEEDED(reason))
			return false;

		auto* renderer = Renderer::GetSingleton();
		logger::error("[Host] D3D12 device lost (0x{:08X}), stopping CERT until restart; frame={} lastPass='{}' lastPassFrame={}",
			static_cast<uint32_t>(reason), renderer ? renderer->GetFrameIndex() : 0,
			GetLastExecutedPassName(), GetLastExecutedPassFrame());

		const auto marker = GpuBreadcrumbs::ReadLast();
		logger::error("[GPU-Breadcrumb] raw=0x{:X} passId={} name='{}' state={} frame={}",
			marker.raw, marker.id, marker.name, marker.isEnd ? "OUT" : "IN", marker.frame);

		std::vector<GpuBreadcrumbs::MarkerStatus> ring;
		GpuBreadcrumbs::ReadRing(ring, 24);
		for (size_t i = 0; i < ring.size(); ++i) {
			logger::error("[GPU-Ring] [{}] name='{}' state={} frame={}",
				i, ring[i].name, ring[i].isEnd ? "OUT" : "IN", ring[i].frame);
		}

		Host::PumpDebugLayerMessages();
		LogDredDiagnostics(device);
		LogVramUsage("on-device-lost");
		// [remake] Dump the GPU VA allocation history next to the Aftermath crash dump.
		GpuVaTrace::DumpHistory(AftermathCrashDump::GetDumpDir(), renderer ? renderer->GetFrameIndex() : 0);
		// [remake] Wait for Aftermath to finish writing the .nv-gpudmp and log its status/path.
		AftermathCrashDump::WaitForCrashDump(5000);

		g_active = false;
		return true;
	}

	void FrameTick()
	{
		if (!g_active) {
			return;
		}
		// [remake] Skyrim sets quitGame before tearing down cells and refs: stop touching world
		// objects (SceneGraph workers especially) so nothing dereferences a half-destroyed refr.
		if (const auto* main = RE::Main::GetSingleton(); !main || main->quitGame) {
			return;
		}
		if (!g_ptEnabled.load(std::memory_order_acquire) || g_warmupActive.load(std::memory_order_acquire)) {
			// PT is not rendering, but menu changes must still reach Scene::m_Settings: the menu saves
			// its edit buffer and re-syncs from the scene, so a frozen m_Settings loses values.
			if (!g_warmupActive.load(std::memory_order_acquire)) {
				if (auto* scene = Scene::GetSingleton()) {
					scene->ApplyPendingSettings();
				}
			}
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
			// Allow PT to render during FaderMenu so the save fades straight into path tracing instead of vanilla.
			if (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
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

		if (DeviceLost())
			return;
		auto* certRenderer = Renderer::GetSingleton();
		EnsureBootstrapRenderTargets(certRenderer->GetResolution());

		auto* scene = Scene::GetSingleton();
		scene->UpdateCameraData();
		scene->Execute();
		if (DeviceLost())
			return;
		certRenderer->PostExecution();

		++g_frames;
		// [remake] Drain D3D12 debug messages periodically; no-op when the debug layer is off.
		if (g_frames % 60 == 0) {
			Host::PumpDebugLayerMessages();
		}
		if (g_frames == 1 || g_frames == 60 || g_frames % 600 == 0) {
			logger::info("[Host] bootstrap frames: {}", g_frames);
		}
		if (g_frames == 30 || g_frames % 120 == 0) {
			LogVramUsage("frame");
			LogCameraDiagnostics();
			if (auto* sceneGraph = scene->GetSceneGraph()) {
				sceneGraph->LogWorldDiagnostics(GetCertCameraPosition(), GetCertCameraForward());
			}
		}
	}

	void CompositeFrameToEngine()
	{
		if (!g_active || !g_ptEnabled.load(std::memory_order_acquire) || g_warmupActive.load(std::memory_order_acquire)) {
			return;
		}
		// The engine's pending D3D11 work must reach the queue before CERT's D3D12 frame is submitted
		// (D3D11On12 contract), so flush first.
		Host::D3D11On12::FlushD3D11();
		FrameTick();
		if (!g_active)
			return;
		if (auto* composite = Host::Preview::GetPathTracedComposite()) {
			Host::D3D11On12::CompositePathTracedToEngine(composite);
		}
	}

	bool IsActive()
	{
		return g_active;
	}

	bool IsPathTracingEnabled()
	{
		return g_active && g_ptEnabled.load(std::memory_order_acquire) && !g_warmupActive.load(std::memory_order_acquire);
	}

	void SetPathTracingEnabled(bool a_enabled)
	{
		g_ptEnabled.store(a_enabled, std::memory_order_release);
		if (auto* scene = Scene::GetSingleton()) {
			Settings updated = scene->m_Settings;
			updated.Enabled = a_enabled;
			// Turning PT back on must restore the mode too: the turning-off path in
			// Scene::UpdateSettings resets it to None.
			if (a_enabled) {
				updated.GeneralSettings.Mode = Mode::PathTracing;
			}
			scene->UpdateSettings(updated);
		}
	}

	void StopShaderWarmup()
	{
		StopShaderWarmupImpl();
	}

	WarmupProgress GetWarmupProgress()
	{		WarmupProgress progress{};
		progress.active = g_warmupActive.load(std::memory_order_acquire);
		progress.finished = g_warmupFinished.load(std::memory_order_acquire);
		progress.completed = g_warmupCompleted.load(std::memory_order_acquire);
		progress.total = g_warmupTotal.load(std::memory_order_acquire);
		progress.bgActive = g_bgActive.load(std::memory_order_acquire);
		progress.bgCompleted = g_bgCompleted.load(std::memory_order_acquire);
		progress.bgTotal = g_bgTotal.load(std::memory_order_acquire);
		if (progress.active) {
			progress.elapsedSeconds = std::chrono::duration<float>(
				std::chrono::steady_clock::now() - g_warmupStartTime).count();
		}
		{
			std::scoped_lock lock(g_warmupMutex);
			std::snprintf(progress.currentLabel, sizeof(progress.currentLabel), "%s", g_warmupCurrentLabel);
		}
		return progress;
	}
}
