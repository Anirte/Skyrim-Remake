#include "PathTracing.h"
#include "Utils/DredMarkers.h"
#include "Utils/GpuBarriers.h"
#include "Mcp/TestHarness.h"
#include "Weather/LocalState.h"
#include "Pass/Utility/Atmosphere.h"
#include "Renderer.h"
#include "Scene.h"
#include "ShaderCache.h"
#include "Host/D3D11On12.h"
#include "Host/PerfStats.h"
#include "Host/ShaderPerf.h"
#include "Core/Mesh/BaseMesh.h"
#include "Core/Material/Skyrim/LightingMaterial.h"
#include "Core/ClusterManager.h"
#include "Remake/Grass/GrassCoverSpawner.h"

namespace Pass
{
	PathTracing::PathTracing(Renderer* renderer, SceneTLAS* sceneTLAS, SHaRC* sharc, Utility::Atmosphere* atmosphere)
		: RenderPass(renderer), m_SceneTLAS(sceneTLAS), m_SHaRC(sharc), m_Atmosphere(atmosphere)
	{
		auto device = renderer->GetDevice();

		m_LinearWrapSampler = device->createSampler(
			nvrhi::SamplerDesc()
			.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap)
			.setAllFilters(true));

		m_LinearClampSampler = device->createSampler(
			nvrhi::SamplerDesc()
			.setAllAddressModes(nvrhi::SamplerAddressMode::Clamp)
			.setAllFilters(true));

		m_PointWrapSampler = device->createSampler(
			nvrhi::SamplerDesc()
			.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap)
			.setAllFilters(false));

		const auto& settings = Scene::GetSingleton()->m_Settings;

		m_Defines = Util::Shader::GetPathTracingDefines(settings, m_SHaRC != nullptr, false);
		m_UseRayQuery = GetRenderer()->UseRayQuery(settings);

		m_UseStablePlanes = settings.AdvancedSettings.StablePlanes;
		m_UseRestirGI = settings.ReSTIRGI.Enabled;

		// [remake] свой трейсер — только reference-режим, без StablePlanes/ReSTIR (не пишет их UAV)
		m_RemakePipeline = settings.GeneralSettings.RemakePipeline;
		if (m_RemakePipeline) {
			m_UseStablePlanes = false;
			m_UseRestirGI = false;
		}

		m_SceneTLAS->GetTopLevelAS().AddListener(this);
	}

	void PathTracing::Initialize()
	{
		CreateBindingLayout();
		CreatePipeline();
	}

	void PathTracing::ResolutionChanged([[maybe_unused]] uint2 resolution)
	{
		m_BindingSetDirty.fill(true);
	}

	void PathTracing::SettingsChanged(const Settings& settings)
	{
		m_UseStablePlanes = settings.AdvancedSettings.StablePlanes;
		m_UseRestirGI = settings.ReSTIRGI.Enabled;

		// [remake] переключение own/upstream требует пересборки пайплайна
		const bool remakeChanged = (settings.GeneralSettings.RemakePipeline != m_RemakePipeline);
		m_RemakePipeline = settings.GeneralSettings.RemakePipeline;
		if (m_RemakePipeline) {
			m_UseStablePlanes = false;
			m_UseRestirGI = false;
		}

		auto defines = Util::Shader::GetPathTracingDefines(settings, m_SHaRC != nullptr, false);

		if (defines != m_Defines || remakeChanged) {
			m_Defines = defines;
			m_UseRayQuery = GetRenderer()->UseRayQuery(settings);
			m_BindingSets.fill(nullptr);
			CreateBindingLayout();
			CreatePipeline();
			m_BindingSetDirty.fill(true);
		}
	}

	void PathTracing::CreateBindingLayout()
	{
		nvrhi::BindingLayoutDesc globalBindingLayoutDesc;
		globalBindingLayoutDesc.visibility = (m_UseRayQuery || m_RemakePipeline) ? nvrhi::ShaderType::Compute : nvrhi::ShaderType::AllRayTracing;
		globalBindingLayoutDesc.bindings = {
			nvrhi::BindingLayoutItem::Sampler(0),
			nvrhi::BindingLayoutItem::Sampler(1),
			nvrhi::BindingLayoutItem::Sampler(2),
			nvrhi::BindingLayoutItem::Sampler(3),
			nvrhi::BindingLayoutItem::VolatileConstantBuffer(4),
			nvrhi::BindingLayoutItem::Texture_SRV(14),
			nvrhi::BindingLayoutItem::Texture_SRV(28), // [remake]
			nvrhi::BindingLayoutItem::Texture_SRV(15),
			nvrhi::BindingLayoutItem::VolatileConstantBuffer(0),
			nvrhi::BindingLayoutItem::VolatileConstantBuffer(1),
			nvrhi::BindingLayoutItem::VolatileConstantBuffer(2),
			nvrhi::BindingLayoutItem::RayTracingAccelStruct(0),
			nvrhi::BindingLayoutItem::Texture_SRV(1),
			nvrhi::BindingLayoutItem::Texture_SRV(2),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5),
			nvrhi::BindingLayoutItem::Texture_SRV(8),
			nvrhi::BindingLayoutItem::Texture_SRV(9),           // Water displacement
			nvrhi::BindingLayoutItem::Texture_SRV(10),          // Projection noise
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(11), // Transforms
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(12), // Instance light list
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(13), // Precomputed Sobol Buffer
			nvrhi::BindingLayoutItem::RawBuffer_SRV(19),        // MeshSlotRemap
			nvrhi::BindingLayoutItem::RawBuffer_SRV(20),        // PropertiesBuffer
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(23), // Grass transforms
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(16), // [remake][RTXMG] ClusterTriOffsets
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(17), // [remake][RTXMG] ClusterTriMap
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(29), // [remake][grasscover] spawned tuft payloads
			nvrhi::BindingLayoutItem::Texture_UAV(0),           // Color output
			nvrhi::BindingLayoutItem::Texture_UAV(1),           // Normal Roughness
			nvrhi::BindingLayoutItem::Texture_UAV(2),           // MotionVectors (RWTexture2D<float4>)
			nvrhi::BindingLayoutItem::Texture_UAV(3)            // Depth (RWTexture2D<float>)
		};

		const auto& settings = Scene::GetSingleton()->m_Settings;

		if (settings.SHaRCSettings.Enabled) {
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(7));
		}

		const bool nrd = (settings.GeneralSettings.Denoiser == Denoiser::NRD_Reblur ||
			settings.GeneralSettings.Denoiser == Denoiser::NRD_Relax);
		const bool dlssrr = (settings.GeneralSettings.Denoiser == Denoiser::DLSS_RR);

		if (nrd || dlssrr) {
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(4)); // Diffuse Albedo

			if (nrd) {
				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(5)); // ViewZ

				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(6)); // Diffuse Radiance
				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(7)); // Specular Radiance

				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(8)); // Diffuse Factor
				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(9)); // Specular Factor
			}
			else {
				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(5)); // Specular Albedo (EnvBRDF)
				globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(6)); // Specular Hit Distance
			}
		}

		if (m_UseStablePlanes) {
			// Stable Planes UAVs
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(10));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(11));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(12));
		}

		if (m_UseRestirGI) {
			// ReSTIR GI: Secondary G-Buffer UAVs
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(13)); // SecondaryGBufPositionNormal
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(14)); // SecondaryGBufRadiance
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(15)); // SecondaryGBufDiffuseAlbedo
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(16)); // SecondaryGBufSpecularRough

			// ReSTIR GI: Packed primary surface data (ping-pong StructuredBuffer)
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(17)); // SurfaceDataBuffer
		}

		if (m_RemakePipeline) {
			// [remake] center-pixel probe record (u10 is free: StablePlanes/ReSTIR are off)
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(10));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(18));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(19));
			// [remake] Camera-only cloud buffers. SHaRC keeps the omnidirectional sky.
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(24));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(25));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(26));
			globalBindingLayoutDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(27)); // [remake]
		}

#if defined(NVAPI)
		// The NVAPI shader extension slot is D3D12-only; Vulkan uses SPIR-V SER intrinsics.
		if (!GetRenderer()->IsVulkan() && !(m_UseRayQuery || m_RemakePipeline))
			globalBindingLayoutDesc.bindings.push_back(nvrhi::BindingLayoutItem::TypedBuffer_UAV(127));
#endif

		m_BindingLayout = GetRenderer()->GetDevice()->createBindingLayout(globalBindingLayoutDesc);
	}

	void PathTracing::CreatePipeline()
	{
		if (m_UseRayQuery || m_RemakePipeline) {
			CreateComputePipeline();
			// [remake] обнуляем RT-пайплайны: ExecuteDispatch предпочитает rayPipeline,
			// и старый RayGeneration продолжал рисовать кадр поверх нашего compute.
			m_RayPipeline = nullptr;
			m_ShaderTable = nullptr;
			m_BuildRayPipeline = nullptr;
			m_FillRayPipeline = nullptr;
			m_BuildShaderTable = nullptr;
			m_FillShaderTable = nullptr;
		} else {
			CreateRayTracingPipeline();
			m_ComputePipeline = nullptr;
			m_BuildComputePipeline = nullptr;
			m_FillComputePipeline = nullptr;
		}
	}

	void PathTracing::CreateRayTracingPipelineForMode(int mode, nvrhi::rt::PipelineHandle& outPipeline, nvrhi::rt::ShaderTableHandle& outShaderTable)
	{
		auto defines = Util::Shader::GetDXCDefines(m_Defines);
		defines.emplace_back(L"USE_RAY_QUERY", L"0");
		defines.emplace_back(L"PATH_TRACER_MODE", mode == 1 ? L"1" : (mode == 2 ? L"2" : L"0"));
		eastl::vector<DxcDefine> commonDefines;

		auto device = GetRenderer()->GetDevice();

		auto rayGenLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/PathTracing/RayGeneration.hlsl", defines);
		auto missLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/Common/Miss.hlsl", commonDefines);
		auto hitLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/Common/ClosestHit.hlsl", commonDefines);
		auto anyHitLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/Common/AnyHit.hlsl", commonDefines);
		auto shadowMissLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/Common/ShadowMiss.hlsl", commonDefines);
		auto shadowAnyHitLib = ShaderUtils::CompileShaderLibrary(device, L"data/shaders/old/raytracing/Common/ShadowAnyHit.hlsl", commonDefines);

		nvrhi::rt::PipelineDesc pipelineDesc;
		pipelineDesc.shaders = {
			{ "RayGen", rayGenLib->getShader("Main", nvrhi::ShaderType::RayGeneration), nullptr },
			{ "Miss", missLib->getShader("Main", nvrhi::ShaderType::Miss), nullptr },
			{ "ShadowMiss", shadowMissLib->getShader("Main", nvrhi::ShaderType::Miss), nullptr }
		};

		pipelineDesc.hitGroups = {
			{
				"HitGroup",
				hitLib->getShader("Main", nvrhi::ShaderType::ClosestHit),
				anyHitLib->getShader("Main", nvrhi::ShaderType::AnyHit),
				nullptr, nullptr, false
			},
			{
				"ShadowHitGroup",
				nullptr,
				shadowAnyHitLib->getShader("Main", nvrhi::ShaderType::AnyHit),
				nullptr, nullptr, false
			}
		};

		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		pipelineDesc.addBindingLayout(m_BindingLayout)
		.addBindingLayout(sceneGraph->GetTriangleDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetVertexDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetMaterialDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetTextureDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetPrevPositionDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetCubemapDescriptors()->m_Layout)
		.addBindingLayout(sceneGraph->GetDynamicVertexDescriptors()->m_Layout);

		pipelineDesc.maxPayloadSize = 20;
		pipelineDesc.allowOpacityMicromaps = GetRenderer()->SupportsFeature(nvrhi::Feature::RayTracingOpacityMicromap);

#if defined(NVAPI)
		pipelineDesc.hlslExtensionsUAV = 127;
#endif

		outPipeline = device->createRayTracingPipeline(pipelineDesc);
		if (!outPipeline)
			return;

		auto shaderTableDesc = nvrhi::rt::ShaderTableDesc()
			.enableCaching(5)
			.setDebugName("Shader Table");

		outShaderTable = outPipeline->createShaderTable(shaderTableDesc);
		if (!outShaderTable)
			return;

		outShaderTable->setRayGenerationShader("RayGen");
		outShaderTable->addMissShader("Miss");
		outShaderTable->addMissShader("ShadowMiss");
		outShaderTable->addHitGroup("HitGroup");
		outShaderTable->addHitGroup("ShadowHitGroup");
	}

	void PathTracing::CreateRayTracingPipeline()
	{
		if (m_UseStablePlanes) {
			// BUILD mode (mode 1)
			CreateRayTracingPipelineForMode(1, m_BuildRayPipeline, m_BuildShaderTable);
			// FILL mode (mode 2)
			CreateRayTracingPipelineForMode(2, m_FillRayPipeline, m_FillShaderTable);
		}
		else{
			// Reference mode (mode 0)
			CreateRayTracingPipelineForMode(0, m_RayPipeline, m_ShaderTable);
		}
	}

	void PathTracing::CreateComputePipelineForMode(int mode, nvrhi::ShaderHandle& outShader, nvrhi::ComputePipelineHandle& outPipeline)
	{
		auto defines = Util::Shader::GetDXCDefines(m_Defines);
		defines.emplace_back(L"USE_RAY_QUERY", L"1");
		defines.emplace_back(L"PATH_TRACER_MODE", mode == 1 ? L"1" : (mode == 2 ? L"2" : L"0"));

		auto device = GetRenderer()->GetDevice();

		// [remake] свой трейсер: тот же контракт регистров, entry Main, без upstream-дефайнов
		const wchar_t* shaderPath = L"data/shaders/old/raytracing/PathTracing/RayGeneration.hlsl";
		if (m_RemakePipeline) {
			shaderPath = L"data/shaders/pathtracer/RemakePathTracing.hlsl";
			defines.clear();
			// [remake] E2 - SHaRC consumption is a compile-time permutation of the remake tracer.
			// The platform define is appended once by ShaderUtils, so it is not repeated here.
			if (Scene::GetSingleton()->m_Settings.SHaRCSettings.Enabled) {
				defines.emplace_back(L"SHARC", L"1");
				defines.emplace_back(L"SHARC_UPDATE", L"0");
				defines.emplace_back(L"SHARC_QUERY", L"1");
			} else {
				defines.emplace_back(L"SHARC_UPDATE", L"0");
				defines.emplace_back(L"SHARC_QUERY", L"0");
			}
		}
		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		auto makePipeline = [&](nvrhi::IShader* shader) {
			return device->createComputePipeline(nvrhi::ComputePipelineDesc()
			.setComputeShader(shader)
			.addBindingLayout(m_BindingLayout)
			.addBindingLayout(sceneGraph->GetTriangleDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetVertexDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetMaterialDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetTextureDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetPrevPositionDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetCubemapDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetDynamicVertexDescriptors()->m_Layout));
		};

		if (m_RemakePipeline) {
			m_LocalWeatherPipeline=nullptr;
			auto localDefines=defines;
			localDefines.emplace_back(L"WEATHER_PASS",L"1");
			auto blob=ShaderCache::GetShader(shaderPath,localDefines,ShaderStage::Compute,L"Main");
			if (blob) {
				auto localShader=device->createShader({nvrhi::ShaderType::Compute,"","Main"},blob->GetBufferPointer(),blob->GetBufferSize());
				if (localShader) m_LocalWeatherPipeline=makePipeline(localShader);
			}
			if (m_LocalWeatherPipeline) defines.emplace_back(L"LOCAL_WEATHER",L"1");
			else logger::warn("[LocalWeather] compute unavailable, keeping native precipitation");
		}
		auto rayGenBlob = ShaderCache::GetShader(shaderPath, defines, ShaderStage::Compute, L"Main");
		if (!rayGenBlob)
			return;
		outShader = device->createShader({ nvrhi::ShaderType::Compute, "", "Main" }, rayGenBlob->GetBufferPointer(), rayGenBlob->GetBufferSize());

		if (!outShader)
			return;

		outPipeline = makePipeline(outShader);
	}

	void PathTracing::CreateComputePipeline()
	{
		if (m_RemakePipeline) {
			// [remake] один проход, reference mode
			CreateComputePipelineForMode(0, m_ComputeShader, m_ComputePipeline);
			return;
		}
		if (m_UseStablePlanes) {
			// BUILD mode (mode 1)
			CreateComputePipelineForMode(1, m_BuildComputeShader, m_BuildComputePipeline);
			// FILL mode (mode 2)
			CreateComputePipelineForMode(2, m_FillComputeShader, m_FillComputePipeline);
		}
		else {
			// Reference mode (mode 0)
			CreateComputePipelineForMode(0, m_ComputeShader, m_ComputePipeline);
		}
	}

	void PathTracing::CheckBindings()
	{
		uint32_t currentSlot = GetRenderer()->GetCurrentSlot();
		auto* clusterMgr = ClusterManager::GetSingleton();
		const uint64_t clusterVer = clusterMgr->GetTriMapVersion();
		if (clusterVer != m_ClusterTriMapVersion) {
			m_ClusterTriMapVersion = clusterVer;
			m_BindingSetDirty.fill(true);
		}
		if (!m_BindingSetDirty[currentSlot] && m_BindingSets[currentSlot])
			return;

		auto* renderer = GetRenderer();

		auto* scene = Scene::GetSingleton();

		auto* sceneGraph = scene->GetSceneGraph();

		auto* rts = renderer->GetRenderTargets();

		auto& textureManager = renderer->RenderTargetManager();

		nvrhi::BindingSetDesc bindingSetDesc;
		bindingSetDesc.bindings = {
			nvrhi::BindingSetItem::Sampler(0, m_LinearWrapSampler),
			nvrhi::BindingSetItem::Sampler(1, m_LinearClampSampler),
			nvrhi::BindingSetItem::Sampler(2, m_PointWrapSampler),
			nvrhi::BindingSetItem::Sampler(3, m_Atmosphere->GetSkyViewSampler()),
			nvrhi::BindingSetItem::ConstantBuffer(4, m_Atmosphere->GetAtmosphereBuffer()),
			nvrhi::BindingSetItem::Texture_SRV(14, m_Atmosphere->GetSkyViewLUT()),
			nvrhi::BindingSetItem::Texture_SRV(28, m_Atmosphere->GetBeerMap()), // [remake]
			nvrhi::BindingSetItem::Texture_SRV(15, m_Atmosphere->GetTransmittanceLUT()),
			nvrhi::BindingSetItem::ConstantBuffer(0, scene->GetCameraBuffer()),
			nvrhi::BindingSetItem::ConstantBuffer(1, m_SceneTLAS->GetRaytracingBuffer()),
			nvrhi::BindingSetItem::ConstantBuffer(2, scene->GetFeatureBuffer()),		
			nvrhi::BindingSetItem::RayTracingAccelStruct(0, m_SceneTLAS->GetTopLevelAS().GetHandle()),
			nvrhi::BindingSetItem::Texture_SRV(1, scene->GetSkyHemiTexture()),
			nvrhi::BindingSetItem::Texture_SRV(2, scene->GetFlowMapTexture()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(3, sceneGraph->GetLightBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(4, sceneGraph->GetInstanceBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(5, sceneGraph->GetMeshBuffer()),
			nvrhi::BindingSetItem::Texture_SRV(8, scene->GetSkinDetailNormalTexture()),
			nvrhi::BindingSetItem::Texture_SRV(9, renderer->GetWaterDisplacementTexture()),
			nvrhi::BindingSetItem::Texture_SRV(10, scene->GetProjNoiseTexture()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(11, sceneGraph->GetTransformBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(12, sceneGraph->GetInstanceLightList()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(13, scene->GetSobolBuffer()),
			nvrhi::BindingSetItem::RawBuffer_SRV(19, sceneGraph->GetMeshSlotRemapBuffer()),
			nvrhi::BindingSetItem::RawBuffer_SRV(20, sceneGraph->GetPropertiesBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(23, sceneGraph->GetMeshManager()->GetInstanceTransformBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(29, GrassCoverSpawner::GetSingleton()->GetMetaBuffer(GetRenderer()->GetDevice())),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(16, clusterMgr->GetClusterTriOffsetsBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(17, clusterMgr->GetClusterTriMapBuffer()),
			nvrhi::BindingSetItem::Texture_UAV(0, renderer->GetMainTexture()),
			nvrhi::BindingSetItem::Texture_UAV(1, rts->normalRoughness),
			nvrhi::BindingSetItem::Texture_UAV(2, textureManager.GetTexture(RenderTarget::MotionVectors3D)),
			nvrhi::BindingSetItem::Texture_UAV(3, textureManager.GetTexture(RenderTarget::ClipDepth))
		};

		const auto& settings = scene->m_Settings;

		if (settings.SHaRCSettings.Enabled) {
			bindingSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, m_SHaRC->GetSHaRCConstantBuffer()));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, m_SHaRC->GetResolveBuffer()));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(7, m_SHaRC->GetHashEntriesBuffer()));
		}

		const bool nrd = (settings.GeneralSettings.Denoiser == Denoiser::NRD_Reblur ||
			settings.GeneralSettings.Denoiser == Denoiser::NRD_Relax);
		const bool dlssrr = (settings.GeneralSettings.Denoiser == Denoiser::DLSS_RR);

		if (nrd || dlssrr) {
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(4, textureManager.GetTexture(RenderTarget::DiffuseAlbedo)));

			if (nrd) {
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(5, textureManager.GetTexture(RenderTarget::ViewDepth)));
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(6, textureManager.GetTexture(RenderTarget::DiffuseRadiance)));
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(7, textureManager.GetTexture(RenderTarget::SpecularRadiance)));
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(8, textureManager.GetTexture(RenderTarget::DiffuseFactor)));
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(9, textureManager.GetTexture(RenderTarget::SpecularFactor)));
			}
			else {
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(5, textureManager.GetTexture(RenderTarget::RRSpecularAlbedo)));
				bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(6, textureManager.GetTexture(RenderTarget::RRSpecularHitDist)));
			}
		}

		if (m_UseStablePlanes) {
			auto* sp = renderer->GetStablePlanes();

			// Stable Planes UAVs
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(10, sp->header));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(11, sp->buffer));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(12, sp->stableRadiance));
		}

		if (m_UseRestirGI) {
			auto* rgi = renderer->GetReSTIRGIResources();

			// ReSTIR GI: Secondary G-Buffer UAVs
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(13, rgi->secondaryGBufferPositionNormal));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(14, rgi->secondaryGBufferRadiance));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(15, rgi->secondaryGBufferDiffuseAlbedo));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(16, rgi->secondaryGBufferSpecularF0Roughness));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(17, rgi->surfaceDataBuffer));
		}

		if (m_RemakePipeline) {
			CreateProbeBuffers();
			auto* weatherDevice=renderer->GetDevice();
			if (!m_WeatherCells) {
				m_WeatherCells=Util::CreateStructuredBuffer<float4>(weatherDevice,RemakeWeather::WindGrid::offset+RemakeWeather::WindGrid::entries+2*RemakeWeather::SceneSample::count,"Weather Cells",true);
				m_ClearWeather=true;
			}
			auto grid=renderer->GetDynamicResolution();
			uint32_t count=std::max(1u,grid.x*grid.y);
			if (!m_WeatherPixels || m_WeatherPixels->getDesc().byteSize < sizeof(uint32_t)*count) {
				m_WeatherPixels=Util::CreateStructuredBuffer<uint32_t>(weatherDevice,count,"Weather Pixels",true);
				m_BindingSetDirty.fill(true);
			}
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(18,m_WeatherCells));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(19,m_WeatherPixels));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(10, m_ProbeBuffer));
			// [remake] Camera-only cloud buffers. SHaRC keeps the omnidirectional sky.
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(24, m_Atmosphere->GetCloudView()));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(25, m_Atmosphere->GetCloudDepth()));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(26, m_Atmosphere->GetClearSky()));
			bindingSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(27, m_Atmosphere->GetCloudFront())); // [remake]
		}

#if defined(NVAPI)
		if (!renderer->IsVulkan() && !(m_UseRayQuery || m_RemakePipeline))
			bindingSetDesc.bindings.push_back(nvrhi::BindingSetItem::TypedBuffer_UAV(127, nullptr));
#endif

		m_BindingSets[currentSlot] = renderer->GetDevice()->createBindingSet(bindingSetDesc, m_BindingLayout);

		if (!m_BindingSets[currentSlot]) {

			for (const auto& binding : bindingSetDesc.bindings)
			{
				logger::info("PathTracing::CheckBindings - {}, {}, 0x{:08X}", magic_enum::enum_name(binding.type), binding.slot, reinterpret_cast<uintptr_t>(binding.resourceHandle));
			}
		}

		m_BindingSetDirty[currentSlot] = false;
	}

	void PathTracing::ExecuteDispatch(nvrhi::ICommandList* commandList,
		nvrhi::rt::PipelineHandle rayPipeline, nvrhi::rt::ShaderTableHandle shaderTable,
		nvrhi::ComputePipelineHandle computePipeline)
	{
		uint32_t currentSlot = GetRenderer()->GetCurrentSlot();

		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		nvrhi::BindingSetVector bindings = {
			m_BindingSets[currentSlot],
			sceneGraph->GetTriangleDescriptors()->m_DescriptorTable->GetDescriptorTable(),
			sceneGraph->GetVertexDescriptors()->m_DescriptorTable->GetDescriptorTable(),
			sceneGraph->GetMaterialDescriptors()->m_DescriptorTable,
			sceneGraph->GetTextureDescriptors()->m_DescriptorTable->GetDescriptorTable(),
			sceneGraph->GetPrevPositionDescriptors()->m_DescriptorTable,
			sceneGraph->GetCubemapDescriptors()->m_DescriptorTable->GetDescriptorTable(),
			sceneGraph->GetDynamicVertexDescriptors()->m_DescriptorTable
		};

		auto resolution = Renderer::GetSingleton()->GetDynamicResolution();

		if (rayPipeline)
		{
			nvrhi::rt::State state;
			state.shaderTable = shaderTable;
			state.bindings = bindings;
			commandList->setRayTracingState(state);

			nvrhi::rt::DispatchRaysArguments args;
			args.width = resolution.x;
			args.height = resolution.y;
			commandList->dispatchRays(args);
		}
		else if (computePipeline)
		{
			nvrhi::ComputeState state;
			state.bindings = bindings;
			if (m_RemakePipeline && m_LocalWeatherPipeline && m_Atmosphere->LocalActive()) {
				DredMarkers::Begin(commandList, "LocalWeather");
				if (m_ClearWeather) {
					commandList->clearBufferUInt(m_WeatherCells,0);
					m_ClearWeather=false;
				}
				commandList->clearBufferUInt(m_WeatherPixels,0);
				state.pipeline=m_LocalWeatherPipeline;
				commandList->setComputeState(state);
				commandList->dispatch(16,16,1);
				commandList->setBufferState(m_WeatherCells,nvrhi::ResourceStates::UnorderedAccess);
				commandList->setBufferState(m_WeatherPixels,nvrhi::ResourceStates::UnorderedAccess);
				commandList->commitBarriers();
				DredMarkers::End(commandList);
				RemakeWeather::replacingPrecipitation.store(m_Atmosphere->ReplacesPrecipitation());
			} else m_ClearWeather=true;
			state.pipeline = computePipeline;
			commandList->setComputeState(state);

			// [remake] Marker emitted directly before the MainRender dispatch: if the GPU hangs here,
			// the last GPU breadcrumb is 'RemakePathTracing' state=IN (LocalWeather has already ended).
			DredMarkers::Begin(commandList, "RemakePathTracing");
			auto threadGroupSize = Util::Math::GetDispatchCount(resolution, Constants::PT_DISPATCH_THREADS);
			commandList->dispatch(threadGroupSize.x, threadGroupSize.y);
			DredMarkers::End(commandList);
			// [remake] Pair barrier with the head-of-frame GlobalUavBarrier: makes every
			// TraceRayInline SRV/UAV access of this dispatch complete (and visible) before
			// any subsequent compute/AS build in this or the next submitted command list
			// writes the same bindless/BLAS resources. Pure GPU ordering, no CPU wait.
			GpuBarriers::GlobalUavBarrier(commandList);
		}
	}

	// [remake] Publish shelter samples only once the submitting renderer frame is complete.
	void PathTracing::UpdateWindGrid(nvrhi::ICommandList* commandList)
	{
		using namespace RemakeWeather;
		auto* renderer=GetRenderer();
		auto* device=renderer->GetDevice();
		// [remake] The view samples are independent of precipitation and wind.
        if (m_RemakePipeline && m_LocalWeatherPipeline && m_WeatherCells) {
            if (m_ViewFrame && renderer->GetCompletedFrameIndex()>=m_ViewFrame) {
                if (auto* ptr=device->mapBuffer(m_ViewReadback,nvrhi::CpuAccessMode::Read)) {
                    auto view=std::make_shared<SceneSample>();
                    memcpy(view->rays.data(),ptr,sizeof(SceneSample::Rays));
                    device->unmapBuffer(m_ViewReadback);
                    view->frame=m_ViewFrame;
                    view->publishedMs=Harness::Now();
                    sceneSample.store(view);
                }
                m_ViewFrame=0;
            }
            if (!m_ViewFrame && Harness::Now()>=m_NextView) {
                if (!m_ViewReadback) {
                    nvrhi::BufferDesc desc{};
                    desc.byteSize=sizeof(SceneSample::Rays);
                    desc.setCpuAccess(nvrhi::CpuAccessMode::Read);
                    desc.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
                    desc.debugName="Harness view";
                    m_ViewReadback=device->createBuffer(desc);
                }
                if (m_ViewReadback) {
                    commandList->copyBuffer(m_ViewReadback,0,m_WeatherCells,(WindGrid::offset+WindGrid::entries)*sizeof(float4),sizeof(SceneSample::Rays));
                    m_ViewFrame=renderer->GetFrameIndex();
                    m_NextView=Harness::Now()+125;
                }
            }
        }
        const bool active=m_RemakePipeline && m_LocalWeatherPipeline && !m_ClearWeather && m_WeatherCells;
		const auto world=active ? m_Atmosphere->WindWeather().WeatherWorld : 0u;
		if (auto old=windGrid.load(); old && old->weather.WeatherWorld!=world)
			windGrid.store(nullptr);
		if (m_WindFrame && renderer->GetCompletedFrameIndex()>=m_WindFrame) {
			if (active && m_WindMetadata->WeatherWorld==world) {
				if (auto* ptr=device->mapBuffer(m_WindReadback,nvrhi::CpuAccessMode::Read)) {
					auto grid=std::make_shared<WindGrid>();
					grid->weather=*m_WindMetadata;
					memcpy(&grid->shelter,ptr,sizeof(float4));
					memcpy(grid->cells.data(),static_cast<const char*>(ptr)+sizeof(float4),sizeof(WindGrid::Values));
					memcpy(grid->surface.data(),static_cast<const char*>(ptr)+sizeof(float4)+sizeof(WindGrid::Values),sizeof(WindGrid::Surfaces));
                    grid->frame=m_WindFrame;
                    grid->publishedMs=Harness::Now();
                    device->unmapBuffer(m_WindReadback);
					windGrid.store(grid);
				}
			}
			m_WindFrame=0;
		}
		if (!active || m_WindFrame) return;
		if (!m_WindReadback) {
			nvrhi::BufferDesc desc{};
			desc.byteSize=sizeof(float4)+sizeof(WindGrid::Values)+sizeof(WindGrid::Surfaces);
			desc.setCpuAccess(nvrhi::CpuAccessMode::Read);
			desc.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
			desc.debugName="Local wind readback";
			m_WindReadback=device->createBuffer(desc);
		}
		if (!m_WindReadback) return;
		commandList->copyBuffer(m_WindReadback,0,m_WeatherCells,(WindGrid::offset-1)*sizeof(float4),sizeof(float4)+sizeof(WindGrid::Values));
		commandList->copyBuffer(m_WindReadback,sizeof(float4)+sizeof(WindGrid::Values),m_WeatherCells,0,sizeof(WindGrid::Surfaces));
        *m_WindMetadata=m_Atmosphere->WindWeather();
		m_WindFrame=renderer->GetFrameIndex();
		static unsigned samples=0;
		if (++samples%40==0) {
			logger::info("[SharedWind] grid={} tree={} grass={} fire={} smoke={}",
				windGrid.load()!=nullptr,treeSamples.exchange(0),grassSamples.exchange(0),
				fireSamples.exchange(0),smokeSamples.exchange(0));
		}
	}

	void PathTracing::Execute(nvrhi::ICommandList* commandList)
	{
		RemakeWeather::replacingPrecipitation.store(false);
		if (m_UseStablePlanes) {
			auto* renderer = GetRenderer();
			const auto resolution = renderer->GetDynamicResolution();
			const auto& desc = renderer->GetStablePlanes()->header->getDesc();
			if (desc.width != resolution.x || desc.height != resolution.y) {
				m_BindingSets.fill(nullptr);
				m_BindingSetDirty.fill(true);
				renderer->InitStablePlanes();
			}
		}

		CheckBindings();

		// [remake] arm/disarm the center-pixel probe for this dispatch and consume the
		// previous frame's staging copy (non-blocking: the copy is one frame behind).
		const bool probeActive = m_RemakePipeline && IsProbeActive();
		// [remake][probe] Publish the armed state for SceneTLAS's single per-frame CB write;
		// do NOT write m_RaytracingBuffer again here (torn volatile CB version -> inf/0 reads).
		s_ProbeArmed.store(probeActive);
		if (m_RemakePipeline) {
			ReadProbe(commandList, probeActive);
		}

		if (m_UseStablePlanes)
		{
			// Two-pass stable planes: BUILD then FILL
			ExecuteDispatch(commandList, m_BuildRayPipeline, m_BuildShaderTable, m_BuildComputePipeline);
			ExecuteDispatch(commandList, m_FillRayPipeline, m_FillShaderTable, m_FillComputePipeline);
		}
		else
		{
			// Reference mode: single pass
			ExecuteDispatch(commandList, m_RayPipeline, m_ShaderTable, m_ComputePipeline);
		}

		UpdateWindGrid(commandList);
		// [remake] throttle staging copies to ~4 Hz (about 20 samples per 5 s probe).
		if (probeActive && m_ProbeBuffer && m_ProbeStaging) {
			const auto now = std::chrono::steady_clock::now();
			if (now - m_ProbeLastSample >= std::chrono::milliseconds(250)) {
				commandList->copyBuffer(m_ProbeStaging, 0, m_ProbeBuffer, 0, sizeof(RemakePixelProbe));
				// [remake] The last float4 is the camera-column sample from the same dispatch.
				m_WindSample = m_LocalWeatherPipeline && m_WeatherCells && !m_ClearWeather;
				if (m_WindSample)
					commandList->copyBuffer(m_ProbeStaging, sizeof(RemakePixelProbe),
						m_WeatherCells, 128 * 128 * sizeof(float4), sizeof(float4));
				m_ProbeCopyPending = true;
				// [remake] tag the frame that records this copy so ReadProbe can fence-guard the CPU map
				m_ProbeCopyFrame = GetRenderer()->GetFrameIndex();
				m_ProbeLastSample = now;
			}
		}
	}

	void PathTracing::CreateProbeBuffers()
	{
		if (m_ProbeBuffer && m_ProbeStaging)
			return;
		auto device = GetRenderer()->GetDevice();
		if (!m_ProbeBuffer) {
			m_ProbeBuffer = Util::CreateStructuredBuffer<RemakePixelProbe>(device, 1, "Remake Pixel Probe", true);
		}
		if (!m_ProbeStaging) {
			nvrhi::BufferDesc desc{};
			desc.byteSize = sizeof(RemakePixelProbe) + sizeof(float4);
			desc.setCpuAccess(nvrhi::CpuAccessMode::Read);
			desc.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
			desc.debugName = "Remake Pixel Probe Staging";
			m_ProbeStaging = device->createBuffer(desc);
		}
	}

	void PathTracing::TriggerProbe(float seconds)
	{
		if (!m_RemakePipeline) {
			logger::warn("[Probe] RemakePipeline is off; probe only works with RemakePipeline=1");
			return;
		}
		CreateProbeBuffers();
		s_ProbeArmed.store(true);
		m_ProbeEndTime = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(seconds * 1000.0f));
		m_ProbeLastSample = {};
		m_ProbeSamples = 0;
		logger::info("[Probe] armed for {:.1f}s (center pixel, Remake pipeline)", seconds);
	}

	bool PathTracing::IsProbeActive() const
	{
		return m_RemakePipeline && std::chrono::steady_clock::now() < m_ProbeEndTime;
	}

	bool PathTracing::ProbeArmed()
	{
		return s_ProbeArmed.load();
	}

	void PathTracing::ReadProbe(nvrhi::ICommandList* commandList, bool active)
	{
		(void)commandList;
		// [remake] The staging copy is recorded into a frame command list; never map it until
		// that frame has completed on the GPU (same gate as UpdateWindGrid / OMM readback).
		if (!m_ProbeCopyPending || !m_ProbeStaging)
			return;
		if (GetRenderer()->GetCompletedFrameIndex() < m_ProbeCopyFrame)
			return;
		void* mapped = GetRenderer()->GetDevice()->mapBuffer(m_ProbeStaging, nvrhi::CpuAccessMode::Read);
		if (!mapped)
			return;
		RemakePixelProbe p{};
		memcpy(&p, mapped, sizeof(p));
		if (m_WindSample) {
			float4 wind{};
			memcpy(&wind, static_cast<const char*>(mapped) + sizeof(p), sizeof(wind));
			if (wind.w >= 0)
				logger::info("[WindProbe] camera baseMps={:.2f} localMps={:.2f} shelterFactor={:.3f} roofMeters={:.2f}",
					wind.x, wind.y, wind.z, wind.w);
			else logger::info("[WindProbe] no sample");
		}
		GetRenderer()->GetDevice()->unmapBuffer(m_ProbeStaging);
		m_ProbeCopyPending = false;
		m_ProbeSamples++;

		auto* scene = Scene::GetSingleton();
		const auto tm = Host::D3D11On12::GetToneMapTelemetry();
		const auto perf = Host::Perf::Get();
		const auto& ll = scene->m_FeatureData->LinearLighting;

		logger::info("[Probe] ===== sample {} (frame {}) =====", m_ProbeSamples, perf.frameIndex);
		{
			const auto sp = Host::ShaderPerf::Get();
			logger::info("[Probe] shaderPerf: totalCpuMs={:.3f} frames={}", sp.totalMs, sp.frames);
			for (const auto& r : sp.rows)
				if (r.drawCalls > 0)
					logger::info("[Probe] shader {} draws={} frameMs={:.3f} costUs={:.2f}", r.name, r.drawCalls, r.frameMs, r.costPerCallUs);
		}
		// [remake][probe-diag] Layout of the uploaded struct, logged once per probe run:
		// lets us tell a half3/float3 mismatch apart from a genuinely bad value.
		{
			static bool s_layoutLogged = false;
			if (!s_layoutLogged) {
				s_layoutLogged = true;
				logger::info("[Probe] CPU  layout: sizeof(RaytracingData)={} offsetof(RaytracingData,DirectionalLight)={} "
					"offsetof(RaytracingData,DirectionalLight2)={} sizeof(LightData)={} offsetof(LightData,Color)={} "
					"offsetof(LightData,Radius)={} offsetof(LightData,Direction)={} offsetof(LightData,Fade)={} "
					"offsetof(RaytracingData,RemakeProbeActive)={} sizeof(RemakePixelProbe)={}",
					sizeof(RaytracingData), offsetof(RaytracingData, DirectionalLight), offsetof(RaytracingData, DirectionalLight2),
					sizeof(LightData), offsetof(LightData, Color), offsetof(LightData, Radius), offsetof(LightData, Direction),
					offsetof(LightData, Fade), offsetof(RaytracingData, RemakeProbeActive), sizeof(RemakePixelProbe));
			}
		}
		// [remake][probe] Log the RaytracingData that was ACTUALLY uploaded (real DirectionalLight),
		// not FeatureData.LinearLighting: the shader reads the former.
		const RaytracingData* rd = m_SceneTLAS ? &m_SceneTLAS->GetRaytracingData() : nullptr;
		if (rd) {
			auto fmt3 = [](const float3& v) { return std::format("({:.4f},{:.4f},{:.4f})", v.x, v.y, v.z); };
			logger::info("[Probe] CPU  DirectionalLight: dir={} color={} fade={:.4f} numDir={} dl2.color={} dl2.fade={:.4f} RemakeProbeActive={}",
				fmt3(rd->DirectionalLight.Direction), fmt3(rd->DirectionalLight.Color), rd->DirectionalLight.Fade,
				rd->NumDirectionalLights, fmt3(rd->DirectionalLight2.Color), rd->DirectionalLight2.Fade,
				rd->RemakeProbeActive);
			// [remake][probe-diag] Raw storage bits of the same struct, for byte-level comparison
			// with what the shader read back (GPU Raw* below).
			{
				const auto& dl = rd->DirectionalLight;
				uint16_t cBits[3] = {};
				memcpy(cBits, &dl.Color, sizeof(cBits));
				uint16_t radBits = 0;
				memcpy(&radBits, &dl.Radius, sizeof(radBits));
				uint32_t fadeBits = 0;
				float fadeVal = float(dl.Fade);
				memcpy(&fadeBits, &fadeVal, sizeof(fadeBits));
				logger::info("[Probe] CPU  Raw: color.half=0x{:04X},0x{:04X},0x{:04X} radius.half=0x{:04X} fade.f32=0x{:08X} "
					"fadeVal={:.4f} numDir={} probeActive={}",
					cBits[0], cBits[1], cBits[2], radBits, fadeBits, fadeVal, rd->NumDirectionalLights, rd->RemakeProbeActive);
			}
			logger::info("[Probe] CPU  LinearLighting(drv): directionalLightColor=({:.4f},{:.4f},{:.4f}) fade={:.4f}",
				ll.directionalLightColor.x, ll.directionalLightColor.y, ll.directionalLightColor.z, ll.directionalLightColor.w);
		} else {
			logger::info("[Probe] CPU  DirectionalLight: <SceneTLAS unavailable>; LinearLighting.directionalLightColor=({:.4f},{:.4f},{:.4f}) fade={:.4f}",
				ll.directionalLightColor.x, ll.directionalLightColor.y, ll.directionalLightColor.z, ll.directionalLightColor.w);
		}
		logger::info("[Probe] CPU  LinearLighting: enable={} acescg={} dirMult={:.3f} pointMult={:.3f} glowMult={:.3f} emitMult={:.3f} effectMult={:.3f} ambientMult={:.3f}",
			ll.enableLinearLighting, ll.enableACEScg, ll.directionalLightMult, ll.pointLightMult, ll.glowmapMult, ll.emitColorMult, ll.effectLightingMult, ll.ambientMult);
		logger::info("[Probe] CPU  AutoExposure: avgLuma={:.4f} gain={:.4f} adaptedEV={:.3f} targetEV={:.3f} | denoiser={} lightsWritten={}",
			tm.avgLuminance, tm.appliedExposure, tm.adaptedEV, tm.targetEV, perf.denoiser, perf.lightsWritten);

		logger::info("[Probe] GPU  hit={} hitT={:.2f} pos=({:.1f},{:.1f},{:.1f}) instID={} geomSlot={} meshID={} meshType={} vflags=0x{:X} vcolor=({:.3f},{:.3f},{:.3f},{:.3f})",
			p.Hit, p.HitT, p.PositionWS.x, p.PositionWS.y, p.PositionWS.z, p.InstanceID, p.GeometrySlot, p.MeshID, p.MeshType, p.VertexFlags,
			p.VertexColor.x, p.VertexColor.y, p.VertexColor.z, p.VertexColor.w);
		logger::info("[Probe] GPU  mat: type={} feature={} shaderFlags=0x{:08X} alphaFlags=0x{:X} alphaThreshold={:.4f} diffuseTex={} normalTex={} emissiveColor=({:.3f},{:.3f},{:.3f},{:.3f})",
			p.MatType, p.MatFeature, p.ShaderFlags, p.AlphaFlags, p.AlphaThreshold, p.DiffuseTexID, p.NormalTexID,
			p.EmissiveColor.x, p.EmissiveColor.y, p.EmissiveColor.z, p.EmissiveColor.w);
		logger::info("[Probe] GPU  surface: N=({:.3f},{:.3f},{:.3f}) rough={:.3f} albedo=({:.4f},{:.4f},{:.4f}) metal={:.2f} F0=({:.3f},{:.3f},{:.3f}) specVis={:.2f} emissive=({:.3f},{:.3f},{:.3f})",
			p.NormalWS.x, p.NormalWS.y, p.NormalWS.z, p.Roughness, p.DiffuseAlbedo.x, p.DiffuseAlbedo.y, p.DiffuseAlbedo.z, p.Metallic,
			p.F0.x, p.F0.y, p.F0.z, p.SpecVis, p.Emissive.x, p.Emissive.y, p.Emissive.z);
		logger::info("[Probe] GPU  light: sunNoL={:.4f} sunIrr=({:.4f},{:.4f},{:.4f}) bounceHitDist={:.2f}",
			p.SunNoL, p.SunIrradiance.x, p.SunIrradiance.y, p.SunIrradiance.z, p.BounceHitDist);
		logger::info("[Probe] GPU  directDiff=({:.4f},{:.4f},{:.4f}) directSpec=({:.4f},{:.4f},{:.4f})",
			p.DirectDiff.x, p.DirectDiff.y, p.DirectDiff.z, p.DirectSpec.x, p.DirectSpec.y, p.DirectSpec.z);
		logger::info("[Probe] GPU  indirect=({:.4f},{:.4f},{:.4f}) diffFactor=({:.4f},{:.4f},{:.4f}) demodIndirect=({:.4f},{:.4f},{:.4f})",
			p.Indirect.x, p.Indirect.y, p.Indirect.z, p.DiffFactor.x, p.DiffFactor.y, p.DiffFactor.z, p.DemodIndirect.x, p.DemodIndirect.y, p.DemodIndirect.z);
		logger::info("[Probe] GPU  OutputRGB=({:.4f},{:.4f},{:.4f}) viewZ={:.2f} clipDepth={:.6f}",
			p.OutputRGB.x, p.OutputRGB.y, p.OutputRGB.z, p.ViewZ, p.ClipDepth);
		logger::info("[Probe] GPU  Raw: RawColor=(0x{:08X},0x{:08X}) RawFade=0x{:08X} RawNumDirProbe=0x{:08X}",
			p.RawColorBitsXY, p.RawColorBitsZRad, p.RawFadeBits, p.RawNumDirAndProbe);

		// CPU enrichment: what the engine thinks is under the crosshair.
		if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
			if (auto refPtr = pick->target.get()) {
				auto* ref = refPtr.get();
				std::string nif;
				if (auto* base = ref->GetBaseObject()) {
					if (auto* model = base->As<RE::TESModel>()) {
						if (const char* m = model->GetModel())
							nif = m;
					}
				}
				const char* name = ref->GetDisplayFullName();
				logger::info("[Probe] CPU  crosshair: formID=0x{:08X} editorID={} name={} nif={}",
					ref->GetFormID(), ref->GetFormEditorID() ? ref->GetFormEditorID() : "", name ? name : "", nif);
			} else {
				logger::info("[Probe] CPU  crosshair: <none> (static without collision?)");
			}
		}

		// CPU enrichment: map probe.MeshID back to the scene mesh (name, owner ref, diffuse texture file).
		if (auto* sg = scene->GetSceneGraph()) {
			for (const auto& [tri, mesh] : sg->GetDirectMeshes()) {
				if (!mesh || mesh->GetMeshIndex() != p.MeshID)
					continue;
				std::string ownerStr = "<orphan>";
				if (auto* owner = mesh->GetOwner()) {
					const char* n = owner->GetDisplayFullName();
					ownerStr = std::format("0x{:08X} {}", owner->GetFormID(), n ? n : "");
				}
				std::string texName = "<unknown>";
				if (auto* mat = dynamic_cast<LightingMaterial*>(mesh->GetMaterial().get())) {
					if (mat->m_DiffuseTexture.sourceTexture) {
						if (auto* src = netimmerse_cast<RE::NiSourceTexture*>(mat->m_DiffuseTexture.sourceTexture))
							texName = src->name.c_str() ? src->name.c_str() : "<unnamed>";
					}
				}
				logger::info("[Probe] CPU  sceneMesh[{}]: name={} owner={} diffuseTexFile={}",
					p.MeshID, mesh->GetName().c_str(), ownerStr, texName);
				break;
			}
		}

		if (!active)
			logger::info("[Probe] window closed after {} samples", m_ProbeSamples);
	}
}
