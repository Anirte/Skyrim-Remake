#include "SceneTLAS.h"
#include "Utils/DredMarkers.h"
#include "Utils/GpuBarriers.h"
#include "Core/ClusterManager.h"
#include "Renderer.h"
#include "Scene.h"
#include "Utils/Celestial.h"
#include "Pass/Raytracing/PathTracing.h"
#include "Remake/Grass/GrassCoverSpawner.h"
#include "Remake/Terrain/HeightfieldClipmap.h"
#include "Types/RE/RE.h"

#include <chrono>

namespace Pass
{
	SceneTLAS::SceneTLAS(Renderer* renderer)
		: RenderPass(renderer)
	{
		m_RaytracingData = eastl::make_unique<RaytracingData>();

		m_RaytracingBuffer = renderer->GetDevice()->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
			sizeof(RaytracingData), "Raytracing Data", Constants::MAX_CB_VERSIONS));
	}

	nvrhi::IBuffer* SceneTLAS::GetRaytracingBuffer()
	{
		return m_RaytracingBuffer;
	}

	

	TopLevelAS& SceneTLAS::GetTopLevelAS()
	{
		return m_TopLevelAS;
	}

	void SceneTLAS::Execute(nvrhi::ICommandList* commandList)
	{
		auto* scene = Scene::GetSingleton();
		auto* sceneGraph = scene->GetSceneGraph();

		const auto stageStart = std::chrono::steady_clock::now();
		float stageHeightfieldMs = 0.0f;
		float stageBuildClustersMs = 0.0f;
		float stageFlushMs = 0.0f;
		float stageGrassInitMs = 0.0f;
		float stageTlasMs = 0.0f;

		// [remake] Refresh the terrain clipmaps from the player position before GPU culling/spawning.
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			const auto position = player->GetPosition();
			DredMarkers::Begin(commandList, "HeightfieldClipmap");
			HeightfieldClipmap::GetSingleton()->Update(commandList, float3{ position.x, position.y, position.z });
			DredMarkers::End(commandList);
			stageHeightfieldMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - stageStart).count();
		}

		auto& settings = scene->m_Settings;

		const float projY = std::max(std::abs(scene->GetCameraRuntimeData().projMat.m[1][1]), 1e-4f);
		m_RaytracingData->PixelConeSpreadAngle = std::atan((2.0f / projY) / GetRenderer()->GetDynamicResolution().y);
		m_RaytracingData->TexLODBias = settings.AdvancedSettings.TexLODBias;

		// Must be the number of LightData entries actually written (real lights + synthetic candles);
	// GetLights().size() only counts tracked BSLight records and silently hid the candles.
	m_RaytracingData->NumLights = sceneGraph->GetNumWrittenLights();
		m_RaytracingData->Roughness = settings.MaterialSettings.Roughness;
		m_RaytracingData->Metalness = settings.MaterialSettings.Metalness;

		m_RaytracingData->Directional = settings.LightingSettings.Directional;
		m_RaytracingData->Point = settings.LightingSettings.Point;
		m_RaytracingData->Emissive = settings.LightingSettings.Emissive;
		m_RaytracingData->Effect = settings.LightingSettings.Effect;
		m_RaytracingData->Sky = settings.LightingSettings.Sky;
		m_RaytracingData->WaterAbsorptionScale = settings.WaterSettings.AbsorptionScale;
		m_RaytracingData->EnableReSTIRGI = settings.ReSTIRGI.Enabled ? 1 : 0;
		m_RaytracingData->ResolutionScale = scene->GetResolutionScale();
		m_RaytracingData->MaxBounces = static_cast<uint32_t>(std::max(1, settings.RaytracingSettings.Bounces));
		m_RaytracingData->MaxSamples = static_cast<uint32_t>(std::max(1, settings.RaytracingSettings.SamplesPerPixel));
		m_RaytracingData->RussianRoulette = static_cast<uint32_t>(settings.RaytracingSettings.RussianRoulette);
		m_RaytracingData->UseReblur = (settings.GeneralSettings.Denoiser == Denoiser::NRD_Reblur) ? 1u : 0u;

		m_RaytracingData->NumMeshes = sceneGraph->GetNumMeshesFrame();
		m_RaytracingData->NumInstances = sceneGraph->GetNumInstancesFrame();

		// Water ObjectUV
		{
			if (scene->g_FlowMapSize && scene->g_DisplacementMeshFlowCellOffset) {
				int32_t flowMapSize = *scene->g_FlowMapSize;

				m_RaytracingData->WaterObjectUV = {
					static_cast<float>(flowMapSize),
					scene->g_DisplacementMeshFlowCellOffset->x,
					1.0f - scene->g_DisplacementMeshFlowCellOffset->y
				};
			}

			if (scene->g_DisplacementMeshPos)
				m_RaytracingData->WaterDisplacementPosition = Util::Math::Float2(*scene->g_DisplacementMeshPos);
		}

		m_RaytracingData->HitDistSettings = float4(
			3.0f * Util::Units::M_TO_GAME_UNIT,  // (units > 0) - constant value
			0.1f * Util::Units::M_TO_GAME_UNIT,  // (> 0) - viewZ based linear scale (1 m - 10 cm, 10 m - 1 m, 100 m - 10 m)
			20.0f,								 // (>= 1) - roughness based scale, use values > 1 to clamp hit distance to a larger value for low roughness
			0.0f);

		// Directional Light
		{
#if defined(SKYRIM)
			// [remake] shadowSceneNode[0] / sunLight / sunLight->light can be null during cell
			// transitions and in interior cells without a sun; dereferencing them crashed.
			auto* shadowSceneNode0 = Util::Adapter::GetShaderManagerState().shadowSceneNode[0];
			auto* sunLightRef = shadowSceneNode0 ? shadowSceneNode0->GetRuntimeData().sunLight : nullptr;
			auto* dirLight = (sunLightRef && sunLightRef->light)
				? ce_cast<RE::NiDirectionalLight*>(sunLightRef->light.get())
				: nullptr;
			if (dirLight)
				m_RaytracingData->DirectionalLight.Direction = -Util::Math::Normalize(Util::Math::Float3(dirLight->GetWorldDirection()));
			// Colour comes from CS linear lighting (SkySync sets it per sun/moon). Alpha stays in Fade because the
			// non-LL path in DirLightToLinear applies the sRGB transfer to Color before the alpha is applied.
			const auto& llColor = scene->m_FeatureData->LinearLighting.directionalLightColor;
			m_RaytracingData->DirectionalLight.Color = float3(llColor.x, llColor.y, llColor.z);
			m_RaytracingData->DirectionalLight.Fade = llColor.w;
#elif defined(FALLOUT4)
			auto ssn = Util::Adapter::GetShadowSceneNode(0);
			if (ssn && ssn->sunLight && ssn->sunLight->light) {
				auto* dirLight = static_cast<RE::NiDirectionalLight*>(ssn->sunLight->light.get());
				if (dirLight) {
					auto runtimeData = Util::Adapter::GetLightRuntimeData(dirLight);
					m_RaytracingData->DirectionalLight.Direction = -Util::Math::Normalize(Util::Math::GetMatrixColumn(dirLight->world.rotate, 0));
					m_RaytracingData->DirectionalLight.Color = Util::Math::Float3(runtimeData.diffuse);
					m_RaytracingData->DirectionalLight.Fade = 1.0f;
				}
			}
#endif

			m_RaytracingData->NumDirectionalLights = 1;
			m_RaytracingData->DirectionalLight2 = m_RaytracingData->DirectionalLight;

#if defined(SKYRIM)
			// Night: one directional light per moon, coloured according to LightingSettings::CelestialColors.
			//  Default:  the brighter moon keeps the CS linear lighting colour and energy, the other moon's colour is that
			//            scaled by its base colour and intensity relative to the brighter moon.
			//  Hue:      moon base colours, brightness from the CS linear lighting colour.
			//  Absolute: moon base colours and intensities only.
			Util::Celestial::NightLights night;
			if (Util::Celestial::GetNightLights(night) && night.SunBelowHorizon) {
				const auto* primary = &night.Masser;
				const auto* secondary = &night.Secunda;
				if (secondary->Intensity > primary->Intensity)
					std::swap(primary, secondary);

				if (primary->IsLit()) {
					const auto& ll = scene->m_FeatureData->LinearLighting;
					const auto mode = settings.LightingSettings.CelestialColors;
					const bool hasSecondary = secondary->IsLit();

					const float3 gameColor(llColor.x, llColor.y, llColor.z);
					const float3 primaryColor = Util::Celestial::ToLightInputSpace(primary->Color, ll);
					const float3 secondaryColor = Util::Celestial::ToLightInputSpace(secondary->Color, ll);
					// [remake][probe] Guard the division: a near-zero primary intensity used to make
					// intensityRatio (and later gameColor * secondary/primary) explode to inf.
					const float intensityRatio = secondary->Intensity / std::max(primary->Intensity, 1e-3f);

					auto& light0 = m_RaytracingData->DirectionalLight;
					auto& light1 = m_RaytracingData->DirectionalLight2;

					light0.Direction = primary->Direction;
					light1.Direction = secondary->Direction;

					switch (mode) {
					case CelestialColorMode::Hue:
						{
							// Split the game light's luminance between the moons by their intensities, so the second
							// moon doesn't add energy on top of what the game/CS intended for the night.
							const float primaryWeight = Util::Celestial::WorkingLuminance(primaryColor, ll);
							const float secondaryWeight = hasSecondary ? Util::Celestial::WorkingLuminance(secondaryColor, ll) * intensityRatio : 0.0f;
							const float totalWeight = primaryWeight + secondaryWeight;
							const float scale = totalWeight > 0.0f ? Util::Celestial::WorkingLuminance(gameColor, ll) / totalWeight : 0.0f;
							light0.Color = primaryColor * scale;
							light1.Color = secondaryColor * (scale * intensityRatio);
							light0.Fade = light1.Fade = llColor.w;
						}
						break;
					case CelestialColorMode::Absolute:
						light0.Color = primaryColor;
						light0.Fade = primary->Intensity;
						light1.Color = secondaryColor;
						light1.Fade = secondary->Intensity;
						break;
					default:
						// [remake][probe] Default used to (a) leave light0.Color at the frozen daytime
						// sunLight colour and (b) divide by primary->Color channel-wise (inf on black
						// base colours). Keep the game luminance but tint each moon by its own base
						// colour, energy-split by intensity, with zero-division protection.
						{
							const float primaryWeight = Util::Celestial::WorkingLuminance(primaryColor, ll);
							const float secondaryWeight = hasSecondary ? Util::Celestial::WorkingLuminance(secondaryColor, ll) * intensityRatio : 0.0f;
							const float totalWeight = primaryWeight + secondaryWeight;
							const float scale = totalWeight > 1e-4f ? Util::Celestial::WorkingLuminance(gameColor, ll) / totalWeight : 0.0f;
							light0.Color = primaryColor * scale;
							light1.Color = secondaryColor * (scale * intensityRatio);
							light0.Fade = light1.Fade = llColor.w;
						}
						break;
					}

					if (hasSecondary)
						m_RaytracingData->NumDirectionalLights = 2;
				} else {
					// No visible moon: don't let the frozen daytime sunLight stand in for one —
					// kill both directionals in EVERY celestial colour mode (Default included).
					m_RaytracingData->DirectionalLight.Fade = 0.0f;
					m_RaytracingData->DirectionalLight2.Fade = 0.0f;
				}
			}
#endif
		}

		// [remake][probe] Fold the probe flag into THIS single per-frame upload. PathTracing
		// publishes s_ProbeArmed in its Execute; SceneTLAS runs earlier, so the flag reaches
		// the GPU one frame later — still before the dispatch that reads it.
		m_RaytracingData->RemakeProbeActive = PathTracing::ProbeArmed() ? 1u : 0u;

		// [remake][probe] The game can hand us a frozen/garbage sunLight at night transitions;
		// inf in Light.Color (half3 max 65504) turns every sun-lit pixel into NaN -> black flash.
		{
			auto sanitize = [](LightData& l, const char* name) {
				const bool badColor = !std::isfinite(l.Color.x) || !std::isfinite(l.Color.y) || !std::isfinite(l.Color.z) ||
					std::abs(l.Color.x) > 100.0f || std::abs(l.Color.y) > 100.0f || std::abs(l.Color.z) > 100.0f;
				const bool badFade = !std::isfinite(l.Fade) || l.Fade < 0.0f || l.Fade > 100.0f;
				if (badColor || badFade) {
					static std::chrono::steady_clock::time_point s_lastWarn{};
					const auto now = std::chrono::steady_clock::now();
					if (now - s_lastWarn >= std::chrono::seconds(1)) {
						s_lastWarn = now;
						logger::warn("[SceneTLAS] {} out of range: color=({:.4f},{:.4f},{:.4f}) fade={:.4f} - clamping",
							name, float(l.Color.x), float(l.Color.y), float(l.Color.z), float(l.Fade));
					}
				}
				const auto clamp1 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 60.0f) : 0.0f; };
				l.Color = half3(clamp1(l.Color.x), clamp1(l.Color.y), clamp1(l.Color.z));
				l.Fade = std::isfinite(l.Fade) ? std::clamp(l.Fade, 0.0f, 4.0f) : 0.0f;
				const float dirLen2 = l.Direction.x * l.Direction.x + l.Direction.y * l.Direction.y + l.Direction.z * l.Direction.z;
				if (!std::isfinite(dirLen2) || dirLen2 <= 1e-6f) {
					l.Direction = float3(0.0f, 0.0f, -1.0f);
				}
				else {
					l.Direction = Util::Math::Normalize(l.Direction);
				}
			};
			sanitize(m_RaytracingData->DirectionalLight, "DirectionalLight");
			sanitize(m_RaytracingData->DirectionalLight2, "DirectionalLight2");

			// [remake] 32-bit float copies of sanitized directional lights
			const auto& dl0 = m_RaytracingData->DirectionalLight;
			const auto& dl1 = m_RaytracingData->DirectionalLight2;
			m_RaytracingData->RemakeDirLight0ColorFade = float4(float(dl0.Color.x), float(dl0.Color.y), float(dl0.Color.z), dl0.Fade);
			m_RaytracingData->RemakeDirLight1ColorFade = float4(float(dl1.Color.x), float(dl1.Color.y), float(dl1.Color.z), dl1.Fade);
		}

		// SSS
		{
			auto& sssSettings = settings.AdvancedSettings.SSSSettings;
			auto& sssData = m_RaytracingData->SubSurfaceScattering;

			sssData.SampleCount = sssSettings.SampleCount;
			sssData.MaxSampleRadius = sssSettings.MaxSampleRadius;
			sssData.EnableTransmission = sssSettings.EnableTransmission;
			sssData.MaterialOverride = sssSettings.MaterialOverride;
			sssData.TransmissionColorOverride = sssSettings.OverrideTransmissionColor;
			sssData.ScatteringColorOverride = sssSettings.OverrideScatteringColor;
			sssData.ScaleOverride = sssSettings.OverrideScale;
			sssData.AnisotropyOverride = sssSettings.OverrideAnisotropy;
		}

		commandList->writeBuffer(m_RaytracingBuffer, m_RaytracingData.get(), sizeof(RaytracingData));

		// [remake] VertexAnimation / Skinning / LandLOD write bindless buffers via compute; make all
		// those UAV writes visible before the BLAS rebuilds read the new vertex data.
		GpuBarriers::GlobalUavBarrier(commandList);
		const auto buildStart = std::chrono::steady_clock::now();
		DredMarkers::Begin(commandList, "SceneGraph::BuildClusters");
		sceneGraph->BuildClusters(commandList);
		DredMarkers::End(commandList);
		stageBuildClustersMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - buildStart).count();

		const auto flushStart = std::chrono::steady_clock::now();
		DredMarkers::Begin(commandList, "ClusterManager::Flush");
		ClusterManager::GetSingleton()->Flush(commandList);
		DredMarkers::End(commandList);
		stageFlushMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - flushStart).count();

		const auto grassInitStart = std::chrono::steady_clock::now();
		DredMarkers::Begin(commandList, "GrassCoverSpawner");
		GrassCoverSpawner::GetSingleton()->EnsureInitialized(commandList);
		DredMarkers::End(commandList);
		stageGrassInitMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - grassInitStart).count();

		// [remake] Flush all BLAS builds and cluster builds before the TLAS build reads them.
		GpuBarriers::GlobalUavBarrier(commandList);
		const auto tlasStart = std::chrono::steady_clock::now();
		m_TopLevelAS.Update(commandList, sceneGraph->GetAllClusters());
		stageTlasMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tlasStart).count();

		const float stageTotalMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - stageStart).count();
		if (stageTotalMs >= 100.0f) {
			logger::warn("[Perf] SceneTLAS slow: total={:.1f} heightfield={:.1f} buildClusters={:.1f} flush={:.1f} grassInit={:.1f} tlasUpdate={:.1f} sceneInstances={} tlasMax={}",
				stageTotalMs, stageHeightfieldMs, stageBuildClustersMs, stageFlushMs, stageGrassInitMs, stageTlasMs,
				sceneGraph->GetNumInstancesFrame(), m_TopLevelAS.GetMaxInstances(GetRenderer()->GetCurrentSlot()));
		}
	}
}