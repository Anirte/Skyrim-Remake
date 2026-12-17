#include "Scene.h"
#include "Utils/DredMarkers.h"
#include "Utils/GpuBarriers.h"
#include "Util.h"
#include "SceneGraph.h"

#include "DeveloperSettings.h"
#include "Light/FakeLightRules.h"
#include "Mcp/McpBridge.h"
#include "Utils/Adapter.h"
#include "Utils/Celestial.h"
#include "Utils/DXVKDetection.h"
#include "Window/WindowActive.h"
#include "Host/HostContext.h"
#include "Host/D3D11On12.h"
#include "Host/GamePresent.h"
#include "Host/Preview.h"

#include "Hooks.h"

#include "framework/DescriptorTableManager.h"

#include "Renderer.h"
#include "ShaderCache.h"


#include <chrono>

#include "Renderer/RenderNode.h"

#include "Pass/Raytracing/Common/Skinning.h"
#include "Pass/Raytracing/Common/VertexAnimation.h"
#include "Pass/Raytracing/Common/SceneTLAS.h"
#include "Pass/Raytracing/Common/LightTLAS.h"
#include "Pass/Raytracing/Common/SHaRC.h"
#include "Pass/Raytracing/Common/SHaRCGI.h"

#include "Pass/Utility/FaceNormals.h"
#include "Pass/Utility/Atmosphere.h"
#include "Pass/Utility/PostProcess.h"
#include "Pass/Raytracing/GlobalIllumination.h"
#include "Pass/Raytracing/GBuffer.h"
#include "Pass/Raytracing/PathTracing.h"
#include "Pass/Raytracing/ReSTIRGIPass.h"
#include "Pass/Raytracing/Debug.h"
#include "Pass/Raster/GBuffer.h"
#include "Pass/Raster/WaterNormals.h"
#include "Pass/NRD/NRDIntegration.h"
#include "Pass/Raytracing/Common/Accumulation.h"
#include "Pass/Raytracing/Common/GIComposite.h"
#include "Pass/Raytracing/Common/LandLODOccluder.h"
#include "Pass/Raytracing/Common/TransformComposition.h"
#include "Pass/Raytracing/Common/InstanceLightCulling.h"
#include "Pass/Raytracing/Common/PTComposite.h"

#include "Utils/DXVKInterop.h"

namespace
{
	// Logs operations that took noticeably longer than expected. Used to find first-time
	// path-tracing work (pipeline creation, shader compilation, building the scene).
	struct ScopedTimer
	{
		const char* label;
		float thresholdMs;
		std::chrono::steady_clock::time_point start;

		ScopedTimer(const char* a_label, float a_thresholdMs)
			: label(a_label), thresholdMs(a_thresholdMs), start(std::chrono::steady_clock::now())
		{}

		~ScopedTimer()
		{
			const auto elapsedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
			if (elapsedMs >= thresholdMs) {
				logger::warn("[Perf] {} took {:.1f} ms", label, elapsedMs);
			}
		}
	};
}

Scene::Scene()
{
	m_SceneGraph = eastl::make_unique<SceneGraph>();
}

void Scene::Load()
{
	Hooks::InstallEarly();

	// CERT-only diagnostics: read CreationEngineRaytracing.ini next to the plugin (see DeveloperSettings).
	auto& developerSettings = DeveloperSettings::Get();
	developerSettings.Load();

	if (developerSettings.runRuleSelfTest) {
		std::string errors;
		if (RunLightRuleSelfTest(errors)) {
			logger::info("[LightRules] self-test passed");
		} else {
			logger::error("[LightRules] self-test FAILED:\n{}", errors);
		}
	}

	// File-based remote control for automated in-game testing (MCP bridge).
	McpBridge::Get().Initialize();

	// Keep the engine in its "window is active" state while the player works in another window
	// (see Window/WindowActive.h). Retried from the bridge tick because the window may not exist yet.
	WindowActive::Init();
	m_IsDXVK = Util::DXVK::IsRunning();
	if (m_IsDXVK)
		logger::info("DXVK detected via d3d11.dll/dxgi.dll proxy - Switching to Vulkan mode.");

#if defined(SKYRIM)
	if (!m_IsDXVK && developerSettings.hostBootstrap && !::GetModuleHandleW(L"CommunityShaders.dll")) {
		Host::D3D11On12::InstallHooks();
	}
#endif
}

void Scene::PostPostLoad()
{
	Hooks::Install();
}

void Scene::DataLoaded()
{
	m_INISettings.Initialize();
}

void Scene::SetLogLevel(spdlog::level::level_enum a_level)
{
	logLevel = a_level;

	spdlog::set_level(logLevel);
	spdlog::flush_on(logLevel);

	logger::info("Log Level set to {} ({})", magic_enum::enum_name(logLevel), magic_enum::enum_integer(logLevel));
}

spdlog::level::level_enum Scene::GetLogLevel()
{
	return logLevel;
}

SceneGraph* Scene::GetSceneGraph() const
{
	return m_SceneGraph.get();
}

void Scene::UpdateMode(Mode mode)
{
	auto* renderGraph = Renderer::GetSingleton()->GetRenderGraph();
	renderGraph->ClearNodes();

	if (mode == Mode::None)
		return;

	auto* renderer = Renderer::GetSingleton();

	if (mode == Mode::GlobalIllumination) {
		auto skinning = eastl::make_unique<Pass::Skinning>(renderer);
		auto vertexAnimation = eastl::make_unique<Pass::VertexAnimation>(renderer);
		auto landLod = eastl::make_unique<Pass::LandLODOccluder>(renderer);
		auto transformComp = eastl::make_unique<Pass::TransformComposition>(renderer);

		auto sceneTLAS = eastl::make_unique<Pass::SceneTLAS>(renderer);
		auto* tlasPtr = sceneTLAS.get();

		auto instanceLightCulling = eastl::make_unique<Pass::InstanceLightCulling>(renderer);

		auto waterNormals = eastl::make_unique<Pass::Raster::WaterNormals>(renderer, tlasPtr);

		auto faceNormals = eastl::make_unique<Pass::Utility::FaceNormals>(renderer);

		auto atmosphere = eastl::make_unique<Pass::Utility::Atmosphere>(renderer);
		auto sharc = eastl::make_unique<Pass::Raytracing::Common::SHaRCGI>(renderer, tlasPtr);

		auto giPass = eastl::make_unique<Pass::Raytracing::GlobalIllumination>(renderer, tlasPtr, sharc.get());
		auto postProcess = eastl::make_unique<Pass::Utility::PostProcess>(renderer, Mode::GlobalIllumination, tlasPtr);
		auto nrdReblurPass = eastl::make_unique<Pass::NRD::NRDIntegration>(renderer, nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR, Mode::GlobalIllumination);
		auto nrdRelaxPass = eastl::make_unique<Pass::NRD::NRDIntegration>(renderer, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR, Mode::GlobalIllumination);
		auto giComposite = eastl::make_unique<Pass::Common::GIComposite>(renderer, tlasPtr);

		renderGraph->AddNode({ true, "Vertex Animation", eastl::move(vertexAnimation) });
		renderGraph->AddNode({ true, "Skinning", eastl::move(skinning) });
		renderGraph->AddNode({ true, "LandLOD Occluder", eastl::move(landLod) });
		renderGraph->AddNode({ true, "Transform Composition", eastl::move(transformComp) });

		renderGraph->AddNode({ true, "Scene TLAS", eastl::move(sceneTLAS) });
		renderGraph->AddNode({ true, "Instance Light Culling", eastl::move(instanceLightCulling) });
		renderGraph->AddNode({ m_Settings.RaytracingSettings.WaterIndirectLighting, "Water Normals", eastl::move(waterNormals) });
		renderGraph->AddNode({ true, "Face Normals", eastl::move(faceNormals) });
		renderGraph->AddNode({ true, "Atmosphere", eastl::move(atmosphere) });
		renderGraph->AddNode({ true, "SHaRC", eastl::move(sharc) });
		renderGraph->AddNode({ true, "Global Illumination", eastl::move(giPass) });
		renderGraph->AddNode({ true, "Post Process", eastl::move(postProcess) });
		renderGraph->AddNode({ true, "NRD Reblur Radiance", eastl::move(nrdReblurPass) });
		renderGraph->AddNode({ true, "NRD Relax Radiance", eastl::move(nrdRelaxPass) });
		renderGraph->AddNode({ true, "GI Composite", eastl::move(giComposite) });
	}
	else if (mode == Mode::PathTracing) {
		auto skinning = eastl::make_unique<Pass::Skinning>(renderer);
		auto vertexAnimation = eastl::make_unique<Pass::VertexAnimation>(renderer);
		auto landLod = eastl::make_unique<Pass::LandLODOccluder>(renderer);
		auto transformComp = eastl::make_unique<Pass::TransformComposition>(renderer);
		auto sceneTLAS = eastl::make_unique<Pass::SceneTLAS>(renderer);
		auto* tlasPtr = sceneTLAS.get();

		auto instanceLightCulling = eastl::make_unique<Pass::InstanceLightCulling>(renderer);

		auto atmosphere = eastl::make_unique<Pass::Utility::Atmosphere>(renderer);
		auto sharc = eastl::make_unique<Pass::SHaRC>(renderer, tlasPtr, atmosphere.get()); // [remake] E2: sky LUTs for the SHaRC update pass
		auto* sharcPtr = sharc.get();

		auto ptPass = eastl::make_unique<Pass::PathTracing>(renderer, tlasPtr, sharcPtr, atmosphere.get());
		auto postProcess = eastl::make_unique<Pass::Utility::PostProcess>(renderer, Mode::PathTracing, tlasPtr);
		auto nrdReblurPass = eastl::make_unique<Pass::NRD::NRDIntegration>(renderer, nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR, Mode::PathTracing);
		auto nrdRelaxPass = eastl::make_unique<Pass::NRD::NRDIntegration>(renderer, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR, Mode::PathTracing);
		auto ptComposite = eastl::make_unique<Pass::Common::PTComposite>(renderer);
		auto accumulation = eastl::make_unique<Pass::Common::Accumulation>(renderer);

		renderGraph->AddNode({ true, "Vertex Animation", eastl::move(vertexAnimation) });
		renderGraph->AddNode({ true, "Skinning", eastl::move(skinning) });
		renderGraph->AddNode({ true, "LandLOD Occluder", eastl::move(landLod) });
		renderGraph->AddNode({ true, "Transform Composition", eastl::move(transformComp) });
		renderGraph->AddNode({ true, "Scene TLAS", eastl::move(sceneTLAS) });
		renderGraph->AddNode({ true, "Instance Light Culling", eastl::move(instanceLightCulling) });
		renderGraph->AddNode({ true, "Atmosphere", eastl::move(atmosphere) });
		renderGraph->AddNode({ true, "SHaRC", eastl::move(sharc) });
		renderGraph->AddNode({ true, "PathTracing", eastl::move(ptPass) });
		// [remake] The legacy graph owns ReSTIRGI regardless of its Enabled setting.
		if (!m_Settings.GeneralSettings.RemakePipeline) { // [remake]
			auto restirGI = eastl::make_unique<Pass::Raytracing::ReSTIRGIPass>(renderer, tlasPtr);
			renderGraph->AddNode({ true, "ReSTIRGI", eastl::move(restirGI) });
		}
		renderGraph->AddNode({ true, "Post Process", eastl::move(postProcess) });
		renderGraph->AddNode({ true, "NRD Reblur Radiance", eastl::move(nrdReblurPass) });
		renderGraph->AddNode({ true, "NRD Relax Radiance", eastl::move(nrdRelaxPass) });
		renderGraph->AddNode({ true, "PT Composite", eastl::move(ptComposite) });
		renderGraph->AddNode({ false, "Accumulation", eastl::move(accumulation) });
	}
	else if (mode == Mode::Debug) {
		auto skinning = eastl::make_unique<Pass::Skinning>(renderer);
		auto vertexAnimation = eastl::make_unique<Pass::VertexAnimation>(renderer);
		auto transformComp = eastl::make_unique<Pass::TransformComposition>(renderer);
		auto sceneTLAS = eastl::make_unique<Pass::SceneTLAS>(renderer);
		auto debugPass = eastl::make_unique<Pass::Debug>(renderer, sceneTLAS.get());

		renderGraph->AddNode({ true, "Vertex Animation", eastl::move(vertexAnimation) });
		renderGraph->AddNode({ true, "Skinning", eastl::move(skinning) });
		renderGraph->AddNode({ true, "Transform Composition", eastl::move(transformComp) });
		renderGraph->AddNode({ true, "Scene TLAS", eastl::move(sceneTLAS) });
		renderGraph->AddNode({ true, "Debug", eastl::move(debugPass) });
	}
}

void Scene::Initialize() 
{
	auto* renderer = Renderer::GetSingleton();

	// Initialize global descriptors (mesh and texture bindless arrays)
	m_SceneGraph->Initialize();

	renderer->InitDefaultTextures();

	// Camera Data
	m_CameraData = eastl::make_unique<CameraData>();
	m_CameraBuffer = renderer->GetDevice()->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
		sizeof(CameraData), "Camera Data", Constants::MAX_CB_VERSIONS));

	// Feature Data
	m_FeatureData = eastl::make_unique<FeatureData>();
	m_FeatureBuffer = renderer->GetDevice()->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
		sizeof(FeatureData), "Feature Data", Constants::MAX_CB_VERSIONS));

	CreateSobolBuffer();
}

void Scene::CreateSobolBuffer()
{
	static constexpr uint32_t directions[4][32] = {
		// Dimension 1
		{
			0x80000000u, 0xC0000000u, 0xA0000000u, 0xF0000000u,
			0x88000000u, 0xCC000000u, 0xAA000000u, 0xFF000000u,
			0x80800000u, 0xC0C00000u, 0xA0A00000u, 0xF0F00000u,
			0x88880000u, 0xCCCC0000u, 0xAAAA0000u, 0xFFFF0000u,
			0x80008000u, 0xC000C000u, 0xA000A000u, 0xF000F000u,
			0x88008800u, 0xCC00CC00u, 0xAA00AA00u, 0xFF00FF00u,
			0x80808080u, 0xC0C0C0C0u, 0xA0A0A0A0u, 0xF0F0F0F0u,
			0x88888888u, 0xCCCCCCCCu, 0xAAAAAAAAu, 0xFFFFFFFFu
		},
		// Dimension 2
		{
			0x80000000u, 0xC0000000u, 0x60000000u, 0x90000000u,
			0xE8000000u, 0x5C000000u, 0x8E000000u, 0xC5000000u,
			0x68800000u, 0x9CC00000u, 0xEE600000u, 0x55900000u,
			0x80680000u, 0xC09C0000u, 0x60EE0000u, 0x90550000u,
			0xE8808000u, 0x5CC0C000u, 0x8E606000u, 0xC5909000u,
			0x6868E800u, 0x9C9C5C00u, 0xEEEE8E00u, 0x5555C500u,
			0x8000E880u, 0xC0005CC0u, 0x60008E60u, 0x9000C590u,
			0xE8006868u, 0x5C009C9Cu, 0x8E00EEEEu, 0xC5005555u
		},
		// Dimension 3
		{
			0x80000000u, 0xC0000000u, 0x20000000u, 0x50000000u,
			0xF8000000u, 0x74000000u, 0xA2000000u, 0x93000000u,
			0xD8800000u, 0x25400000u, 0x59E00000u, 0xE6D00000u,
			0x78080000u, 0xB40C0000u, 0x82020000u, 0xC3050000u,
			0x208F8000u, 0x51474000u, 0xFBEA2000u, 0x75D93000u,
			0xA0858800u, 0x914E5400u, 0xDBE79E00u, 0x25DB6D00u,
			0x58800080u, 0xE54000C0u, 0x79E00020u, 0xB6D00050u,
			0x800800F8u, 0xC00C0074u, 0x200200A2u, 0x50050093u
		},
		// Dimension 4
		{
			0x80000000u, 0x40000000u, 0x20000000u, 0xB0000000u,
			0xF8000000u, 0xDC000000u, 0x7A000000u, 0x9D000000u,
			0x5A800000u, 0x2FC00000u, 0xA1600000u, 0xF0B00000u,
			0xDA880000u, 0x6FC40000u, 0x81620000u, 0x40BB0000u,
			0x22878000u, 0xB3C9C000u, 0xFB65A000u, 0xDDB2D000u,
			0x78022800u, 0x9C0B3C00u, 0x5A0FB600u, 0x2D0DDB00u,
			0xA2878080u, 0xF3C9C040u, 0xDB65A020u, 0x6DB2D0B0u,
			0x800228F8u, 0x400B3CDCu, 0x200FB67Au, 0xB00DDB9Du
		}
	};

	constexpr uint32_t numIndices = 65536;
	constexpr uint32_t numDims = 4;
	m_SobolData.resize(numIndices * numDims);

	for (uint32_t d = 0; d < numDims; d++) {
		for (uint32_t i = 0; i < numIndices; i++) {
			uint32_t val = 0;
			for (uint32_t bit = 0; bit < 32; bit++) {
				if ((i >> bit) & 1u)
					val ^= directions[d][bit];
			}
			m_SobolData[i + numIndices * d] = val;
		}
	}

	nvrhi::BufferDesc desc;
	desc.byteSize = numIndices * numDims * sizeof(uint32_t);
	desc.structStride = sizeof(uint32_t);
	desc.canHaveRawViews = false;
	desc.canHaveTypedViews = false;
	desc.canHaveUAVs = false;
	desc.initialState = nvrhi::ResourceStates::ShaderResource;
	desc.keepInitialState = true;
	desc.debugName = "Precomputed Sobol Buffer";

	m_SobolBuffer = Renderer::GetSingleton()->GetDevice()->createBuffer(desc);
	m_NeedsSobolUpload = true;
}

void Scene::Execute()
{
	// [remake] Do not run SceneGraph::Update / RenderGraph::Execute while the engine is tearing
	// the game down (quitGame is set before cells and refs are destroyed).
	if (const auto* main = RE::Main::GetSingleton(); !main || main->quitGame) {
		return;
	}

	// Stall diagnostics: a gap between frames much larger than a normal frame shows where
	// first-time work happens (path-tracing warm-up, cell load, pipeline creation).
	static auto s_LastExecute = std::chrono::steady_clock::now();
	const auto nowTp = std::chrono::steady_clock::now();
	const auto gapMs = std::chrono::duration<float, std::milli>(nowTp - s_LastExecute).count();
	s_LastExecute = nowTp;
	if (gapMs >= 400.0f) {
		logger::warn("[Perf] stall before frame: {:.1f} ms", gapMs);

		// A stall this big is usually one pass paying a first-time cost; list what the
		// previous frame's passes actually cost so the culprit is visible in the log.
		if (gapMs >= 2000.0f) {
			if (auto* renderer = Renderer::GetSingleton()) {
				for (const auto& timing : renderer->GetPassTimings()) {
					logger::warn("[Perf]   pass {} cpu={:.1f} ms gpu={:.1f} ms", timing.name.c_str(), timing.cpuTiming, timing.gpuTiming);
				}
			}
		}
	}

	ScopedTimer frameTimer{ "Scene::Execute", 300.0f };

	// Settings from the UI/host thread are applied here, on the render thread and
	// before any command list for this frame is opened. Rebuilding passes or GPU
	// resources anywhere else races the commands still in flight.
	ApplyPendingSettings();
	m_HasExecuted = true;

	if (!m_Settings.Enabled || m_Settings.GeneralSettings.Mode == Mode::None)
		return;

	auto* sceneGraph = GetSceneGraph();

	sceneGraph->UpdateCamera();

	auto* renderer = Renderer::GetSingleton();

	// Build both NRD denoisers once, on the render thread, before they are needed.
	// Switching Reblur <-> Relax later is then only a flag flip: no NRD instance
	// is rebuilt and no PT pipeline is recreated, so PT and frame generation can
	// stay on.
	if (m_Settings.GeneralSettings.Mode == Mode::PathTracing ||
		m_Settings.GeneralSettings.Mode == Mode::GlobalIllumination) {
		renderer->GetRenderGraph()->ForEach([](RenderNode* node) {
			if (auto* nrd = node->GetPass<Pass::NRD::NRDIntegration>())
				nrd->Warmup();
		});
	}

	auto* commandList = renderer->StartExecution();

	// [remake] Inter-frame GPU ordering: this frame's early passes (VertexAnimation,
	// Skinning, cluster BLAS refits) write resources the previous frame's compute
	// TraceRayInline still reads through the TLAS / bindless tables. A NULL legacy UAV
	// barrier at the head of the command list serializes all preceding shader/AS
	// accesses on the same queue WITHOUT any CPU wait (frame N+1 still overlaps CPU-side
	// recording; GPU execution order is enforced by the queue + barrier chain). Effective
	// only while preSubmitWait is off; with it on, the wait-before-submit below already
	// guarantees the same ordering. Kept unconditional: one NULL barrier per frame is free.
	commandList->commitBarriers();
	GpuBarriers::GlobalUavBarrier(commandList);

	EnsureFallbackSkyHemisphere(commandList);
	UpdateBootstrapLinearLighting(commandList);
	m_CameraData->RenderSize = renderer->GetDynamicResolution();

	if (m_NeedsSobolUpload) {
		commandList->beginTrackingBufferState(m_SobolBuffer, nvrhi::ResourceStates::Common);
		commandList->writeBuffer(m_SobolBuffer, m_SobolData.data(), m_SobolData.size() * sizeof(uint32_t));
		commandList->setPermanentBufferState(m_SobolBuffer, nvrhi::ResourceStates::ShaderResource);
		m_NeedsSobolUpload = false;
		m_SobolData.clear();
		m_SobolData.shrink_to_fit();
	}

	GpuBreadcrumbs::SetFrame(renderer->GetFrameIndex());
	// [remake] Snapshot active switches for the Aftermath crash dump description.
	AftermathCrashDump::SetFrameState(renderer->GetFrameIndex(),
		m_Settings.GeneralSettings.RemakePipeline,
		m_Settings.ExperimentalSettings.RenderGrass,
		m_Settings.ExperimentalSettings.GrassCover,
		m_Settings.SHaRCSettings.Enabled,
		DeveloperSettings::Get().enableGpuOmmBake);

	const auto currentSlot = renderer->GetCurrentSlot();
	const auto& timings = m_Settings.DebugSettings.Timings;
	const auto heavyFrameStart = std::chrono::steady_clock::now();
	float heavyGraphMs = 0.0f;
	float heavyRenderGraphMs = 0.0f;
	float heavyCopyMs = 0.0f;

	if (timings != TimingMode::Disabled) {
		auto cpuStart = std::chrono::high_resolution_clock::now();

		if (!renderer->GetFrameTimerQuery(currentSlot))
			renderer->GetFrameTimerQuery(currentSlot) = renderer->GetDevice()->createTimerQuery();

		commandList->beginTimerQuery(renderer->GetFrameTimerQuery(currentSlot));

		// Update all scene related data and their buffers
		{
			const auto graphStart = std::chrono::steady_clock::now();
			DredMarkers::Begin(commandList, "SceneGraph::Update");
			sceneGraph->Update(commandList);
			DredMarkers::End(commandList);
			heavyGraphMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - graphStart).count();
			if (heavyGraphMs >= 100.0f) {
				logger::warn("[Perf] SceneGraph::Update took {:.1f} ms", heavyGraphMs);
				for (const auto& timing : sceneGraph->GetUpdateTimings()) {
					logger::warn("[Perf]   {} cpu={:.1f} ms", timing.name, timing.cpuTiming);
				}
			}
		}

		commandList->writeBuffer(m_CameraBuffer, m_CameraData.get(), sizeof(CameraData));
		commandList->writeBuffer(m_FeatureBuffer, m_FeatureData.get(), sizeof(FeatureData));

		// Executes attached render nodes
		{
			const auto renderStart = std::chrono::steady_clock::now();
			renderer->GetRenderGraph()->Execute(commandList);
			heavyRenderGraphMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - renderStart).count();
		}

		{
			const auto copyStart = std::chrono::steady_clock::now();
			renderer->RenderTargetManager().CopySharedTextures(commandList);
			heavyCopyMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - copyStart).count();
		}

		commandList->endTimerQuery(renderer->GetFrameTimerQuery(currentSlot));

		auto cpuEnd = std::chrono::high_resolution_clock::now();
		renderer->SetFrameCpuTime(currentSlot, std::chrono::duration<float, std::milli>(cpuEnd - cpuStart).count());
	} else {
		// Update all scene related data and their buffers
		{
			const auto graphStart = std::chrono::steady_clock::now();
			DredMarkers::Begin(commandList, "SceneGraph::Update");
			sceneGraph->Update(commandList);
			DredMarkers::End(commandList);
			heavyGraphMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - graphStart).count();
			if (heavyGraphMs >= 100.0f) {
				logger::warn("[Perf] SceneGraph::Update took {:.1f} ms", heavyGraphMs);
				for (const auto& timing : sceneGraph->GetUpdateTimings()) {
					logger::warn("[Perf]   {} cpu={:.1f} ms", timing.name, timing.cpuTiming);
				}
			}
		}

		commandList->writeBuffer(m_CameraBuffer, m_CameraData.get(), sizeof(CameraData));
		commandList->writeBuffer(m_FeatureBuffer, m_FeatureData.get(), sizeof(FeatureData));

		// Executes attached render nodes
		{
			const auto renderStart = std::chrono::steady_clock::now();
			renderer->GetRenderGraph()->Execute(commandList);
			heavyRenderGraphMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - renderStart).count();
		}

		{
			const auto copyStart = std::chrono::steady_clock::now();
			renderer->RenderTargetManager().CopySharedTextures(commandList);
			heavyCopyMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - copyStart).count();
		}
	}

	// Heavy-frame breakdown (cell streaming, first-time pipeline creation, etc.): per-stage CPU
	// timings so the log shows which stage ate the frame before a GPU hang.
	{
		const float heavyTotalMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - heavyFrameStart).count();
		if (heavyTotalMs >= 200.0f) {
			logger::warn("[Perf] heavy frame {:.1f} ms: SceneGraph::Update={:.1f} RenderGraph::Execute={:.1f} CopySharedTextures={:.1f}",
				heavyTotalMs, heavyGraphMs, heavyRenderGraphMs, heavyCopyMs);
			if (sceneGraph) {
				for (const auto& timing : sceneGraph->GetUpdateTimings()) {
					logger::warn("[Perf]   update {} cpu={:.1f} ms", timing.name, timing.cpuTiming);
				}
			}
			if (auto* graph = renderer->GetRenderGraph()) {
				graph->ForEach([&](RenderNode* node) {
					if (node->m_ExecutedThisFrame[currentSlot]) {
						logger::warn("[Perf]   pass {} cpu={:.1f} ms", node->m_Name.c_str(), node->m_CpuTimes[currentSlot]);
					}
				});
			}
		}
	}

	// Step 2 of dropping CS: mirror our final image into our own preview window/swapchain.
	if (!m_IsDXVK && DeveloperSettings::Get().hostPreview) {
		Host::Preview::Copy(commandList);
	}

	// Present the CERT frame in the game window: recorded into this frame's command list so it reads
	// exactly the image this frame produced (same timing as the preview window).
	{
		static bool loggedGamePresentGate = false;
		if (!loggedGamePresentGate) {
			loggedGamePresentGate = true;
			logger::info("[Host] game present gate: setting={} swapChain={}", DeveloperSettings::Get().gamePresent ? 1 : 0, Host::GamePresent::HasSwapChain() ? 1 : 0);
		}
	}
	if (DeveloperSettings::Get().gamePresent && Host::GamePresent::HasSwapChain()) {
		Host::GamePresent::Copy(commandList);
	}

	renderer->EndExecution();

	if (!m_IsDXVK && DeveloperSettings::Get().hostPreview) {
		Host::Preview::Present();
	}
}

void Scene::UpdateCameraData() const
{
#if defined(FALLOUT4)
	m_PrevCameraRuntimeData = m_CameraRuntimeData;
#endif
	m_CameraRuntimeData = Util::Adapter::GetCameraRuntimeData();

	m_CameraData->PrevViewInverse = m_CameraData->ViewInverse;

	m_CameraData->ViewInverse = m_CameraRuntimeData.viewMat.Invert();
	m_CameraData->ProjInverse = m_CameraRuntimeData.projMat.Invert();

	m_CameraData->CameraData = Util::Game::GetClippingData();

	float2 ndcToViewMult = float2(2.0f / m_CameraRuntimeData.projMat(0, 0), -2.0f / m_CameraRuntimeData.projMat(1, 1));
	float2 ndcToViewAdd = float2(-1.0f / m_CameraRuntimeData.projMat(0, 0), 1.0f / m_CameraRuntimeData.projMat(1, 1));

	m_CameraData->NDCToView = float4(ndcToViewMult.x, ndcToViewMult.y, ndcToViewAdd.x, ndcToViewAdd.y);

	m_CameraData->Position = m_CameraRuntimeData.posAdjust;

#if defined(FALLOUT4)
	// Fallout 4 does not maintain previousViewProj/previousPosAdjust reliably
	m_CameraData->PositionPrev = m_PrevCameraRuntimeData.posAdjust;
	m_CameraData->PrevViewProj = m_PrevCameraRuntimeData.viewProjMatrixUnjittered;
#else
	m_CameraData->PositionPrev = m_CameraRuntimeData.previousPosAdjust;
	m_CameraData->PrevViewProj = m_CameraRuntimeData.previousViewProjMatrixUnjittered;
#endif

	auto* renderer = Renderer::GetSingleton();

	m_CameraData->FrameIndex = renderer->GetFrameIndex() % UINT_MAX;
	m_CameraData->ScreenSize = renderer->GetResolution();
	m_CameraData->RenderSize = renderer->GetDynamicResolution();

#if defined(SKYRIM)
	// [remake] Report the engine clock once while using the monotonic clock below.
	static bool s_loggedCameraTime = false;
	if (!s_loggedCameraTime) {
		logger::info("[CameraTime] using monotonic steady_clock (g_Time={} val={:.3f})", fmt::ptr(g_Time), g_Time ? *g_Time : -1.0f);
		s_loggedCameraTime = true;
	}
	// [remake] Use one monotonic, unpaused clock; engine time can stall or jump backwards.
	static auto s_lastTick = std::chrono::steady_clock::now();
	static double s_simTime = 0.0;
	const auto now = std::chrono::steady_clock::now();
	// [remake] Limit animation time jumps after a long frame or pause.
	const double dt = std::min(std::chrono::duration<double>(now - s_lastTick).count(), static_cast<double>(0.033f));
	s_lastTick = now;
	const auto* ui = RE::UI::GetSingleton();
	if (!(ui && ui->numPausesGame > 0))
		s_simTime += dt;
	m_CameraData->Time = static_cast<float>(s_simTime);
#elif defined(FALLOUT4)
	const auto& shaderState = Util::Adapter::GetShaderManagerState();
	m_CameraData->Time = *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(&shaderState) + 0x28);
#endif

	// Used by raster gbuffer
	m_CameraData->ViewProj = m_CameraRuntimeData.viewProjMatrixUnjittered;

	m_CameraData->Jitter = renderer->GetJitter();

#if defined(SKYRIM)
	// Actually "cameraUnderwater"?
	m_CameraData->IsUnderwater = RE::TESWaterSystem::GetSingleton()->playerUnderwater;

	m_CameraData->UnderwaterColor = float3(1.0f, 1.0f, 1.0f);
	if (m_CameraData->IsUnderwater) {
		auto* waterSystem = RE::TESWaterSystem::GetSingleton();
		if (waterSystem && waterSystem->currentWaterType) {
			m_CameraData->UnderwaterColor = Util::Math::Float3(waterSystem->currentWaterType->data.shallowWaterColor) / 255.0f;
		}
	}

	// Populate per-cell water data (5x5 grid centered on camera)
	{
		auto* tes = RE::TES::GetSingleton();
		auto* sky = RE::Sky::GetSingleton();
		auto eyePos = m_CameraRuntimeData.posAdjust;

		for (int ky = -2; ky <= 2; ky++) {
			for (int kx = -2; kx <= 2; kx++) {
				int waterTile = (kx + 2) + ((ky + 2) * 5);

				float4 data = float4(1.0f, 1.0f, 1.0f, -FLT_MAX);

				RE::NiPoint3 samplePos;
				samplePos.x = eyePos.x + static_cast<float>(kx) * 4096.0f;
				samplePos.y = eyePos.y + static_cast<float>(ky) * 4096.0f;
				samplePos.z = eyePos.z;

				if (tes) {
					if (auto* cell = tes->GetCell(samplePos)) {
						auto* extraWater = cell->extraList.GetByType<RE::ExtraCellWaterType>();
						RE::TESWaterForm* water = extraWater ? extraWater->water : nullptr;
						if (!water) {
							if (auto* worldSpace = tes->GetRuntimeData2().worldSpace) {
								water = worldSpace->worldWater;
							}
						}
						if (water) {
							data.x = (static_cast<float>(water->data.deepWaterColor.red) + static_cast<float>(water->data.shallowWaterColor.red)) / 255.0f * 0.5f;
							data.y = (static_cast<float>(water->data.deepWaterColor.green) + static_cast<float>(water->data.shallowWaterColor.green)) / 255.0f * 0.5f;
							data.z = (static_cast<float>(water->data.deepWaterColor.blue) + static_cast<float>(water->data.shallowWaterColor.blue)) / 255.0f * 0.5f;
						}

						if (sky) {
							const auto& wMul = sky->skyColor[RE::TESWeather::ColorTypes::kWaterMultiplier];
							data.x *= wMul.red;
							data.y *= wMul.green;
							data.z *= wMul.blue;
						}

						data.w = cell->GetExteriorWaterHeight() - eyePos.z;
					}
				}

				m_CameraData->WaterData[waterTile] = data;
			}
		}
	}
#elif defined(FALLOUT4)
	m_CameraData->IsUnderwater = false; // TODO: Fetch from FO4 water system
	m_CameraData->UnderwaterColor = float3(1.0f, 1.0f, 1.0f);
#endif
}

void Scene::UpdateFeatureData(void* data, uint32_t size)
{
	if (!data || size != sizeof(FeatureData)) {
		logger::error("Feature data incoming and actual struct size mismatch: received {}, expected {}.", size, sizeof(FeatureData));
		return;
	}

	FeatureData incoming;
	std::memcpy(&incoming, data, sizeof(incoming));
	const auto& previous = m_FeatureData->LinearLighting;
	const auto& current = incoming.LinearLighting;
	if (current.resetHistory ||
		current.enableLinearLighting != previous.enableLinearLighting ||
		current.enableACEScg != previous.enableACEScg ||
		current.isMainOrLoadingMenu != previous.isMainOrLoadingMenu ||
		std::memcmp(&current.vanillaDiffuseColorMult, &previous.vanillaDiffuseColorMult,
			offsetof(LinearLightingSettings, directionalLightColor) - offsetof(LinearLightingSettings, vanillaDiffuseColorMult)) != 0)
		++m_LightingRevision;

	if (std::memcmp(m_FeatureData.get(), data, sizeof(FeatureData)) == 0)
		return;

	*m_FeatureData = incoming;
	m_DirtyFeatureData = true;
}

void Scene::SetSkyHemisphere(void* skyHemi)
{
	if (skyHemi == m_SkyHemisphereResource)
		return;

	m_SkyHemisphereResource = skyHemi;

	m_SkyHemisphereTexture = Renderer::WrapNativeTexture(skyHemi, "NVRHI Sky Hemisphere Texture");
}

nvrhi::ITexture* Scene::GetSkyHemiTexture() const
{
	if (m_SkyHemisphereTexture)
		return m_SkyHemisphereTexture;
	if (auto* renderer = Renderer::GetSingleton()) {
		if (auto* graph = renderer->GetRenderGraph()) {
			if (auto* atmosphere = graph->GetPass<Pass::Utility::Atmosphere>())
				return atmosphere->GetSkyHemisphere();
		}
	}

	// Bootstrap mode (no Community Shaders): a dim constant sky built in Scene::Execute, otherwise
	// the path tracer would get a black ambient and every surface stays unlit.
	if (m_FallbackSkyTexture)
		return m_FallbackSkyTexture;

	return Renderer::GetSingleton()->GetBlackTexture();
}

void Scene::EnsureFallbackSkyHemisphere(nvrhi::ICommandList* a_commandList)
{
	if (m_SkyHemisphereTexture || m_FallbackSkyTexture || ::GetModuleHandleW(L"CommunityShaders.dll")) {
		return;
	}

	auto* renderer = Renderer::GetSingleton();
	if (!renderer->IsInitialized() || !a_commandList) {
		return;
	}

	nvrhi::TextureDesc desc = nvrhi::TextureDesc()
		.setWidth(1)
		.setHeight(1)
		.setMipLevels(1)
		.setFormat(nvrhi::Format::RGBA32_FLOAT)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
		.setDebugName("Fallback Sky Hemisphere (no CS)");
	m_FallbackSkyTexture = renderer->GetDevice()->createTexture(desc);

	const float texel[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	a_commandList->writeTexture(m_FallbackSkyTexture, 0, 0, texel, sizeof(texel));
	logger::info("[Host] fallback sky hemisphere initialized (Community Shaders not installed)");
}

void Scene::UpdateBootstrapLinearLighting(nvrhi::ICommandList* a_commandList)
{
	if (::GetModuleHandleW(L"CommunityShaders.dll") || !m_FeatureData) {
		return;
	}

	auto& ll = m_FeatureData->LinearLighting;
	const bool wasEnabled = ll.enableLinearLighting != 0;

	ll.enableLinearLighting = 1;
	ll.enableACEScg = 1;  // Physically-based ACEScg working space
	ll.isMainOrLoadingMenu = CanCull() ? 0u : 1u;
	ll.resetHistory = 0;
	m_FeatureData->DebugView.AlbedoMode = m_Settings.DebugSettings.AlbedoDebug;

	// Stage 2 physical luminous scale for ACEScg linear lighting (compensates for 1/pi BRDF
	// normalization and sRGB-to-linear conversion so interiors light naturally with zero ambient).
	ll.vanillaDiffuseColorMult = 1.0f;
	ll.directionalLightMult = 3.14159f;
	ll.pointLightMult = 2.5f;
	ll.ambientMult = 1.0f;
	ll.glowmapMult = 1.0f;
	ll.effectLightingMult = 1.5f;
	ll.membraneEffectMult = 1.0f;
	ll.bloodEffectMult = 1.0f;
	ll.projectedEffectMult = 1.0f;
	ll.deferredEffectMult = 1.0f;
	ll.otherEffectMult = 1.0f;
	ll.emitColorMult = 1.0f;

#if defined(SKYRIM)
	bool isInterior = true;
	bool showSky = false;
	bool useSkyLighting = false;
	std::uint32_t cellFlags = 0;
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		if (auto* cell = player->GetParentCell()) {
			isInterior = cell->IsInteriorCell();
			showSky = cell->cellFlags.any(RE::TESObjectCELL::Flag::kShowSky);
			useSkyLighting = cell->cellFlags.any(RE::TESObjectCELL::Flag::kUseSkyLighting);
			cellFlags = cell->cellFlags.underlying();
		}
	}

	// Show Sky only makes the engine draw the sky dome; Use Sky Lighting is what lets that sky light
	// the cell. Mod cells often carry Show Sky without it (the test cell does), so requiring both
	// stops a sealed room from getting a fake sky ambient.
	const bool openSky = !isInterior || (showSky && useSkyLighting);

	// Closed interiors get strictly zero artificial ambient and no sun;
	// path-traced bounces from scene lights provide realistic indirect ambient.
	float3 dirColorWorking{ 0.0f, 0.0f, 0.0f };
	float dirFade = 0.0f;
	float3 skyWorking{ 0.0f, 0.0f, 0.0f };

	if (openSky) {
		auto* sky = RE::Sky::GetSingleton();
		auto* ssn = Util::Adapter::GetShadowSceneNode(0);

		// 1) Sun / Moon directional light from engine sunLight or weather sunlight color.
		// [remake][probe] The engine sun node is driven by the culled sky pass: at night it can
		// stay frozen at its last DAYTIME transform/colour, which shows up as a sudden sun-lit
		// frame at 23:00. When the analytic sun is below the horizon, take the (per-frame
		// weather-updated) night sky sunlight colour instead of the possibly stale NiLight.
		Util::Celestial::NightLights night;
		const bool haveNight = Util::Celestial::GetNightLights(night);
		const bool sunBelowHorizon = haveNight && night.SunBelowHorizon;

		if (!sunBelowHorizon && ssn && ssn->GetRuntimeData().sunLight && ssn->GetRuntimeData().sunLight->light) {
			auto* sunLight = ssn->GetRuntimeData().sunLight->light.get();
			const auto& rd = sunLight->GetLightRuntimeData();
			const float3 srgbColor(std::max(rd.diffuse.red, 0.0f), std::max(rd.diffuse.green, 0.0f), std::max(rd.diffuse.blue, 0.0f));
			dirColorWorking = Util::Celestial::ToLightInputSpace(srgbColor, ll);
			dirFade = std::max(rd.fade, 0.0f);
		} else if (sky) {
			const auto& sunCol = sky->skyColor[RE::TESWeather::ColorTypes::kSunlight];
			const float3 srgbColor(std::max(sunCol.red, 0.0f), std::max(sunCol.green, 0.0f), std::max(sunCol.blue, 0.0f));
			dirColorWorking = Util::Celestial::ToLightInputSpace(srgbColor, ll);
			dirFade = 1.0f;
		}

		// [remake][probe] Twilight ramp: soften the sun on/off switch within ~5 deg of the
		// horizon so crossing it does not pop the whole scene between day and night.
		if (haveNight && !sunBelowHorizon) {
			const float sunElevSin = night.SunDirection.z;
			if (sunElevSin < 0.087f)
				dirFade *= std::clamp(sunElevSin / 0.087f, 0.0f, 1.0f);
		}

		// 2) Exterior hemisphere sky color from current weather (average of upper and lower sky)
		if (sky) {
			const auto& upper = sky->skyColor[RE::TESWeather::ColorTypes::kSkyUpper];
			const auto& lower = sky->skyColor[RE::TESWeather::ColorTypes::kSkyLower];
			const float3 srgbSky(
				std::max((upper.red + lower.red) * 0.5f, 0.0f),
				std::max((upper.green + lower.green) * 0.5f, 0.0f),
				std::max((upper.blue + lower.blue) * 0.5f, 0.0f));
			skyWorking = Util::Celestial::ToLightInputSpace(srgbSky, ll);
		}
	}

	ll.directionalLightColor = float4(dirColorWorking.x, dirColorWorking.y, dirColorWorking.z, dirFade);

	m_LightingState.linearLighting = true;
	m_LightingState.acescg = true;
#if defined(SKYRIM)
	m_LightingState.interior = isInterior;
	m_LightingState.openSky = openSky;
	m_LightingState.directional[0] = dirColorWorking.x;
	m_LightingState.directional[1] = dirColorWorking.y;
	m_LightingState.directional[2] = dirColorWorking.z;
	m_LightingState.directionalFade = dirFade;
	m_LightingState.sky[0] = skyWorking.x;
	m_LightingState.sky[1] = skyWorking.y;
	m_LightingState.sky[2] = skyWorking.z;
#endif

	if (!wasEnabled) {
		++m_LightingRevision;
	}
	m_DirtyFeatureData = true;

	// Refresh the 1x1 sky hemisphere texture every frame for interior/exterior and weather transitions.
	if (m_FallbackSkyTexture && !m_SkyHemisphereTexture && a_commandList) {
		const float texel[4] = { skyWorking.x, skyWorking.y, skyWorking.z, 1.0f };
		a_commandList->writeTexture(m_FallbackSkyTexture, 0, 0, texel, sizeof(texel));
	}

	static uint64_t s_logCounter = 0;
	if (s_logCounter == 0 || (s_logCounter % 300) == 0) {
		logger::info(
			"[LinearLighting] ACEScg=1 interior={} showSky={} pointMult={:.1f} dir=({:.3f},{:.3f},{:.3f} fade={:.2f}) sky=({:.3f},{:.3f},{:.3f}) (cellFlags=0x{:04X} showSkyFlag={} useSkyLighting={})",
			isInterior ? 1 : 0, openSky ? 1 : 0, ll.pointLightMult,
			dirColorWorking.x, dirColorWorking.y, dirColorWorking.z, dirFade,
			skyWorking.x, skyWorking.y, skyWorking.z,
			cellFlags, showSky ? 1 : 0, useSkyLighting ? 1 : 0);
	}
	++s_logCounter;
#endif
}
nvrhi::ITexture* Scene::GetSkinDetailNormalTexture() const
{
	if (m_SkinDetailNormalTexture)
		return m_SkinDetailNormalTexture;

	return Renderer::GetSingleton()->GetNormalTexture();
}

nvrhi::ITexture* Scene::GetProjNoiseTexture() const
{
	if (m_ProjNoiseTexture)
		return m_ProjNoiseTexture;

	auto* projNoiseMap = Util::Adapter::GetDefaultTextureProjNoiseMap();
	if (projNoiseMap)
		m_ProjNoiseTexture = Renderer::GetSingleton()->ShareTexture(Util::Adapter::GetTextureResource(projNoiseMap), "Projection Noise Map");

	if (!m_ProjNoiseTexture)
		m_ProjNoiseTexture = Renderer::GetSingleton()->GetGrayTexture();

	return m_ProjNoiseTexture;
}

nvrhi::ITexture* Scene::GetFlowMapTexture() const
{
	if (m_WaterFlowMapTexture)
		return m_WaterFlowMapTexture;

	return Renderer::GetSingleton()->GetGrayTexture();
}

void Scene::SetSkinDetailNormal(void* skinDetailNormal)
{
	if (skinDetailNormal == m_SkinDetailNormalResource)
		return;

	auto texture = skinDetailNormal ? Renderer::WrapNativeTexture(skinDetailNormal, "NVRHI Skin Detail Normal Texture") : nullptr;
	if (skinDetailNormal && !texture)
		return;

	auto* renderer = Renderer::GetSingleton();
	if (m_SkinDetailNormalTexture && !renderer->GetDevice()->waitForIdle())
		return;

	m_SkinDetailNormalTexture = texture;
	m_SkinDetailNormalOwner.copy_from(static_cast<IUnknown*>(skinDetailNormal));
	m_SkinDetailNormalResource = skinDetailNormal;

	for (auto& node : renderer->GetRenderGraph()->GetNodes()) {
		if (node.m_RenderPass)
			node.m_RenderPass->SceneTexturesChanged();
	}
}

void Scene::SetWaterFlowMap(void* waterFlowMap)
{
	if (waterFlowMap == m_WaterFlowMapResource)
		return;

	m_WaterFlowMapResource = waterFlowMap;

	m_WaterFlowMapTexture = Renderer::WrapNativeTexture(waterFlowMap, "NVRHI Water FlowMap Texture");
}

void Scene::UpdateSettings(Settings settings)
{
	{
		std::scoped_lock lock(m_PendingSettingsMutex);
		m_PendingSettings = settings;
		m_HasPendingSettings = true;
	}

	// Turning ray tracing off must take effect immediately for the game's render hooks:
	// otherwise they keep culling Skyrim's geometry while the full settings update waits for
	// a frame. Only the two fields those hooks read are written here. Rebuilding the render
	// graph, pipelines and NRD instances must stay on the render thread - doing that from the
	// UI/game thread is what froze the game for tens of seconds when the mode was toggled.
	const bool turningOff = !settings.Enabled || settings.GeneralSettings.Mode == Mode::None;
	if (turningOff) {
		m_Settings.Enabled = settings.Enabled;
		m_Settings.GeneralSettings.Mode = settings.GeneralSettings.Mode;
	}
}

void Scene::ApplyPendingSettings()
{
	auto* renderer = Renderer::GetSingleton();
	auto* renderGraph = renderer ? renderer->GetRenderGraph() : nullptr;

	// Renderer not initialized yet (or shutting down): keep the request pending so
	// it is applied by the first frame instead of being silently dropped.
	if (!renderer || !renderGraph)
		return;

	Settings settings;
	{
		std::scoped_lock lock(m_PendingSettingsMutex);
		if (!m_HasPendingSettings)
			return;

		m_HasPendingSettings = false;
		settings = m_PendingSettings;
	}

	const Settings previousSettings = m_Settings;

	m_Settings = settings;

	const auto currentMode = settings.Enabled ? settings.GeneralSettings.Mode : Mode::None;
	const auto previousMode = previousSettings.Enabled ? previousSettings.GeneralSettings.Mode : Mode::None;

	const bool modeChanged = currentMode != previousMode || renderGraph->GetNodes().empty();
	const bool denoiserChanged = settings.GeneralSettings.Denoiser != previousSettings.GeneralSettings.Denoiser;

	// Settings that free or rebuild GPU resources the in-flight queue may still be
	// reading. Waiting for the device once, at the frame boundary, is what keeps a
	// live mode / cache switch from hanging the driver.
	//
	// A pure denoiser switch is intentionally excluded: both NRD instances stay
	// alive and pipeline/layout handles are reference counted by nvrhi, so there is
	// nothing to wait for. Waiting there only added a full GPU stall to every
	// Reblur <-> Relax switch.
	const bool remakeChanged = settings.GeneralSettings.RemakePipeline != previousSettings.GeneralSettings.RemakePipeline; // [remake]
	const bool gpuResourcesChanged = modeChanged || remakeChanged || // [remake]
		settings.AdvancedSettings.StablePlanes != previousSettings.AdvancedSettings.StablePlanes ||
		settings.ReSTIRGI.Enabled != previousSettings.ReSTIRGI.Enabled ||
		settings.SHaRCSettings.Enabled != previousSettings.SHaRCSettings.Enabled ||
		settings.RaytracingSettings.ResolutionScale != previousSettings.RaytracingSettings.ResolutionScale;

	if (gpuResourcesChanged) {
		const auto waitStart = std::chrono::high_resolution_clock::now();
		if (!renderer->GetDevice()->waitForIdle())
			logger::warn("Scene::ApplyPendingSettings - waitForIdle failed");
		const auto waitEnd = std::chrono::high_resolution_clock::now();
		logger::info("Scene::ApplyPendingSettings - GPU idle before rebuild in {:.1f} ms",
			std::chrono::duration<float, std::milli>(waitEnd - waitStart).count());
	}

	if (modeChanged || denoiserChanged) {
		logger::info("Scene::ApplyPendingSettings - mode {}, denoiser {} (live switch)",
			magic_enum::enum_name(currentMode),
			magic_enum::enum_name(settings.GeneralSettings.Denoiser));
	}

	const bool remakeGraphChanged = currentMode == Mode::PathTracing && remakeChanged; // [remake]
	if (modeChanged || remakeGraphChanged) { // [remake]
		ScopedTimer timer{ "Scene::UpdateMode", 50.0f };
		UpdateMode(currentMode);
	}

	const bool nrd = (settings.GeneralSettings.Denoiser == Denoiser::NRD_Reblur ||
		settings.GeneralSettings.Denoiser == Denoiser::NRD_Relax);

	if (currentMode == Mode::GlobalIllumination) {
		renderGraph->SetEnabled<Pass::Raster::WaterNormals>(settings.RaytracingSettings.WaterIndirectLighting);
	}
	else if (currentMode == Mode::PathTracing) {
		// Accumulation only works in PathTracing mode (PT writes directly to MainTexture)
		const bool accumulation = settings.GeneralSettings.Denoiser == Denoiser::Accumulation;
		renderGraph->SetEnabled<Pass::Common::Accumulation>(accumulation);
		renderGraph->SetEnabled<Pass::Common::PTComposite>(nrd);
	}

	// Constant-buffer-only settings (lighting, material, water) are uploaded every frame in SceneTLAS
	// and do not require rebuilding pipelines or notifying every render pass.
	Settings prevWithoutDynamic = previousSettings;
	prevWithoutDynamic.LightingSettings = settings.LightingSettings;
	prevWithoutDynamic.MaterialSettings = settings.MaterialSettings;
	prevWithoutDynamic.WaterSettings = settings.WaterSettings;
	const bool pipelineSettingsChanged = modeChanged ||
		std::memcmp(&prevWithoutDynamic, &settings, sizeof(Settings)) != 0;

	if (pipelineSettingsChanged) {
		ScopedTimer timer{ "Renderer::SettingsChanged", 50.0f };
		renderer->SettingsChanged(settings);
		ShaderCache::LogStats();
	}
}

float Scene::GetResolutionScale() const
{
	if (m_Settings.GeneralSettings.Mode != Mode::GlobalIllumination)
		return 1.0f;

	if (m_Settings.GeneralSettings.Denoiser != Denoiser::NRD_Reblur &&
		m_Settings.GeneralSettings.Denoiser != Denoiser::NRD_Relax)
		return 1.0f;

	return m_Settings.RaytracingSettings.ResolutionScale;
}

void Scene::ReloadShaders()
{
	auto* renderGraph = Renderer::GetSingleton()->GetRenderGraph();

	for (auto& node: renderGraph->GetNodes())
	{
		auto* renderPass = node.GetPass<RenderPass>();
		if (!renderPass)
			continue;

		renderPass->ReloadShaders();
	}
}

#if defined(FALLOUT4)
void Scene::TryShareBuffer(REX::W32::ID3D11Buffer* a_buffer)
{
	auto buffer = reinterpret_cast<ID3D11Buffer*>(a_buffer);

	std::scoped_lock mutex(m_BufferMutex);
	auto [it, emplaced] = m_Buffers.try_emplace(buffer, nullptr);

	// Already shared and in the map
	if (!emplaced)
		return;

	Util::CreateSharedBuffer(buffer, it->second.put());
}

ID3D12Resource* Scene::GetSharedBuffer(REX::W32::ID3D11Buffer* a_buffer)
{
	auto buffer = reinterpret_cast<ID3D11Buffer*>(a_buffer);

	std::scoped_lock mutex(m_BufferMutex);

	auto it = m_Buffers.find(buffer);
	if (it == m_Buffers.end()) {
		logger::error("Scene::GetSharedBuffer - Buffer {} not found.", fmt::ptr(buffer));
		return nullptr;
	}

	return it->second.get();
}

void Scene::TryReleaseBuffer(REX::W32::ID3D11Buffer* a_buffer)
{
	std::scoped_lock mutex(m_BufferMutex);
	m_Buffers.erase(reinterpret_cast<ID3D11Buffer*>(a_buffer));
}
#endif
