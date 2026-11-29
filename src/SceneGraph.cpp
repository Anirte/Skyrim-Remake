#include "SceneGraph.h"

#include "Scene.h"

#include "Renderer.h"
#include "Util.h"
#include "ShaderUtils.h"

#include "Types/RE/RE.h"
#if defined(SKYRIM)
#include "Types/CommunityShaders/LightLimitFix.h"
#include "Types/CommunityShaders/ISLCommon.h"
#include "Types/WaterFlags.h"
#endif

#include "Pass/Raytracing/Common/Skinning.h"

#include "Core/Mesh/SkinnedMesh.h"
#include "Core/Mesh/DynamicMesh.h"
#include "Core/Mesh/SubIndexMesh.h"
#include "Core/Mesh/SubIndexSegmentMesh.h"
#include "Core/Mesh/InstancedMesh.h"
#include "Core/Mesh/MultiStreamInstanceMesh.h"
#include "Core/Mesh/MergedInstanceMesh.h"
#include "Core/BLASInstanceCluster.h"
#include "Core/ParallelTriShapeWalker.h"

#include <cassert>
#include <chrono>
#include <numbers>

#include "DeveloperSettings.h"
#include "Light/EditorIDHelper.h"
#include "Light/FakeLightRules.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <utility>

void SceneGraph::Initialize()
{
	const auto maxThreads = std::thread::hardware_concurrency() - 1u;
	const auto numWorkerThreads = std::min(maxThreads, Scene::GetSingleton()->m_Settings.AdvancedSettings.NumWorkerThreads);

	m_ThreadPool = eastl::make_unique<ThreadPool>(numWorkerThreads);

	auto device = Renderer::GetSingleton()->GetDevice();

	// Mesh slot remap buffer: one uint2 per mesh (ByteAddress), ring-buffered
	{
		auto remapDesc = nvrhi::BufferDesc()
			.setByteSize(Constants::NUM_MESHES_MAX * 4)
			.setCanHaveRawViews(true)
			.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
			.setDebugName("Mesh Slot Remap Buffer");
		m_MeshSlotRemapBuffer = RingBuffer(device, remapDesc, "Mesh Slot Remap Buffer");
	}


	m_InstanceBuffer = Util::CreateStructuredRingBuffer<InstanceData>(device, Constants::NUM_INSTANCES_MAX, "Instance Buffer", true);
	m_InstanceBoundBuffer = Util::CreateStructuredRingBuffer<float4>(device, Constants::NUM_INSTANCES_MAX, "Instance Bound Buffer");
	m_InstanceLightList = Util::CreateStructuredRingBuffer<uint32_t>(device, Constants::INSTANCE_LIGHT_LIST_MAX, "Instance Light List", true);
	m_InstanceLightCounter = Util::CreateStructuredRingBuffer<uint32_t>(device, 1, "Instance Light Counter", true);
	m_LightBuffer = Util::CreateStructuredRingBuffer<LightData>(device, Constants::LIGHTS_MAX, "Light Buffer");

	m_MeshManager = eastl::make_unique<MeshManager>();
	m_BLASManager = eastl::make_unique<BLASManager>(device);
	m_OmmManager = eastl::make_unique<OmmManager>();

	m_MaterialManager = eastl::make_shared<MaterialManager>();

	// Triangle bindless descriptor table
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::RawBuffer_SRV(1).setSize(UINT_MAX)
		};

		m_TriangleDescriptors = eastl::make_unique<BindlessTableManager>(device, bindlessLayoutDesc, true);
	}

	// Vertex bindless descriptor table
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::RawBuffer_SRV(2).setSize(UINT_MAX)
		};

		m_VertexDescriptors = eastl::make_unique<BindlessTableManager>(device, bindlessLayoutDesc, true);
	}

	// Dynamic Vertex bindless descriptor table
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1).setSize(UINT_MAX)
		};

		m_DynamicVertexReadDescriptors = eastl::make_unique<BindlessTableManager>(device, bindlessLayoutDesc, true);
	}

	// Skinning descriptor table
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3).setSize(UINT_MAX)
		};

		m_SkinningDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Vertex copy descriptor table (original/rest-pose vertices in native packed format; raw views)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::RawBuffer_SRV(2).setSize(UINT_MAX)
		};

		m_VertexCopyDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Vertex write descriptor table (live vertices in native packed format; raw UAV)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::RawBuffer_UAV(0).setSize(UINT_MAX)
		};

		m_VertexWriteDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Dynamic vertex write descriptor table (skinned dynamic float4 positions; UAV)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2).setSize(UINT_MAX)
		};

		m_DynamicVertexDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Dynamic vertex live SRV descriptor table (skinned dynamic float4 positions; SRV read by RT shading)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(8).setSize(UINT_MAX)
		};

		m_DynamicVertexLiveDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Previous position SRV descriptor table (for reading prev positions in RT shaders)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6).setSize(UINT_MAX)
		};

		m_PrevPositionDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Previous position UAV descriptor table (for writing prev positions in skinning shader)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1).setSize(UINT_MAX)
		};

		m_PrevPositionWriteDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Animated position SRV descriptor table (pre-skin float4 positions written by vertex animation; skinning input)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(10).setSize(UINT_MAX)
		};

		m_AnimatedPositionDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	// Animated position UAV descriptor table (pre-skin float4 positions; vertex animation output)
	{
		nvrhi::BindlessLayoutDesc bindlessLayoutDesc;
		bindlessLayoutDesc.visibility = nvrhi::ShaderType::All;
		bindlessLayoutDesc.firstSlot = 0;
		bindlessLayoutDesc.maxCapacity = Constants::NUM_MESHES_MAX;
		bindlessLayoutDesc.registerSpaces = {
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(3).setSize(UINT_MAX)
		};

		m_AnimatedPositionWriteDescriptors = eastl::make_unique<BindlessTable>(device, bindlessLayoutDesc, true);
	}

	m_TextureManager = eastl::make_unique<TextureManager>();
}

void SceneGraph::UpdateCamera()
{
	auto* playerCharacter = RE::PlayerCharacter::GetSingleton();
	auto* playerCamera = RE::PlayerCamera::GetSingleton();

	// Mimics the logic of Main::Draw (kind of)
	m_DrawFirstPerson = Util::Adapter::IsInFirstPerson(playerCharacter, playerCamera)
		&& Scene::GetSingleton()->GetMenuState().none(MenuState::MainMenu);

	// Might not be exactly how the game does it, but the first person node is always at origin, except during first person view rendering
	m_FirstPersonPosition = m_DrawFirstPerson ? Util::Adapter::GetCameraEyePosition() - Util::Adapter::GetFirstPersonNodePosition(playerCamera) : Util::Adapter::GetZeroNiPoint3();


	const auto* tesCamera = playerCamera->currentState->camera;
	m_Camera = tesCamera ? Util::Game::FindNiCamera(tesCamera->cameraRoot.get()) : nullptr;
}

namespace
{
	void WriteLightDumpCsv(std::uint32_t a_cellFormID, const LightFrameStats& a_stats, const eastl::vector<LightDumpRow>& a_rows)
	{
		const auto logDirectory = logger::log_directory();
		if (!logDirectory) {
			logger::warn("[LightStats] log directory unavailable, light dump skipped");
			return;
		}

		const std::filesystem::path path = *logDirectory / std::format("CERT_lights_{:08X}.csv", a_cellFormID);
		std::ofstream out(path, std::ios::trunc);
		if (!out) {
			logger::warn("[LightStats] cannot open light dump file {}", stl::utf16_to_utf8(path.wstring()).value_or("<unicode error>"));
			return;
		}

		out << "bsLight;formID;editorID;model;flags;radius;fade;red;green;blue;shadowLight;maskIndex;spot;"
		       "active;category;keep;rule;x;y;z\n";

		for (const auto& row : a_rows) {
			out << std::format("0x{:X};0x{:08X};{};{};0x{:X};{};{:.3f};{};{};{};{};{};{};{};{};{};{};{:.1f};{:.1f};{:.1f}\n",
				row.bsLight,
				row.formID,
				row.editorID,
				row.model,
				row.lightFlags,
				row.radius,
				row.fade,
				row.rgb[0],
				row.rgb[1],
				row.rgb[2],
				row.shadowLight ? 1 : 0,
				row.maskIndex,
				row.spot ? 1 : 0,
				row.active ? 1 : 0,
				ToString(row.category),
				row.keep ? 1 : 0,
				row.rule,
				row.position[0],
				row.position[1],
				row.position[2]);
		}
		out.close();

		logger::info("[LightStats] cell 0x{:08X}: {} lights ({} active, {} slotless shadow, {} would-filter) dumped to {}",
			a_cellFormID,
			a_rows.size(),
			a_stats.active,
			a_stats.slotlessShadow,
			a_stats.wouldFilter,
			stl::utf16_to_utf8(path.wstring()).value_or("<unicode error>"));
	}
}

void SceneGraph::UpdateLights(nvrhi::ICommandList* commandList)
{
	const auto updateStart = std::chrono::high_resolution_clock::now();
	const auto& dev = DeveloperSettings::Get();

	auto* shadowSceneNode = Util::Adapter::GetShadowSceneNode(0);

#if defined(SKYRIM)
	auto& mainSSNRuntimeData = shadowSceneNode->GetRuntimeData();
	auto& activeLights = mainSSNRuntimeData.activeLights;
	auto& activeShadowLights = mainSSNRuntimeData.activeShadowLights;
#elif defined(FALLOUT4)
	auto& activeLights = shadowSceneNode->activeLights;
	auto& activeShadowLights = shadowSceneNode->activeShadowLights;
#endif

	// ---------------------------------------------------------------------------------------
	// Iteration 1 diagnostics: per-frame counters + optional CSV dump of every live light.
	// Behaviour is unchanged here: the classifier currently only classifies, nothing is dropped.
	// ---------------------------------------------------------------------------------------
	LightFrameStats& stats = m_LightFrameStats;
	stats = LightFrameStats{};
	stats.activeLights = static_cast<std::uint32_t>(activeLights.size());
	stats.activeShadowLights = static_cast<std::uint32_t>(activeShadowLights.size());

	RE::TESObjectCELL* currentCell = nullptr;
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		currentCell = player->GetParentCell();
	}
	const std::uint32_t cellFormID = currentCell ? currentCell->GetFormID() : 0u;
	stats.cellFormID = cellFormID;

	if (cellFormID != m_LastLightCellFormID) {
		m_LastLightCellFormID = cellFormID;
		m_DumpedLightsOnce = false;
		if (dev.lightStatsDumpOnCellChange) {
			m_RequestLightDump = true;
		}
	}
	if (dev.lightStatsDumpOnLoad && !m_DumpedLightsOnce) {
		m_RequestLightDump = true;
	}

	const bool dumpThisFrame = m_RequestLightDump;
	if (dumpThisFrame) {
		m_LightDumpRows.clear();
	}

	// Update Light Vector
	{
		m_TempActiveLights.clear();
		m_TempActiveLights.reserve(activeLights.size() + activeShadowLights.size());

		auto collectLights = [&](const auto& lights) {
			for (const auto& activeLight : lights)
			{
				auto* ptr = activeLight.get();
				if (!ptr)
					continue;

				m_TempActiveLights.insert(ptr);
				m_Lights.try_emplace(ptr, ptr);
			}
		};

		collectLights(activeLights);
		collectLights(activeShadowLights);

		for (auto it = m_Lights.begin(); it != m_Lights.end(); )
		{
			if (!m_TempActiveLights.contains(it->first))
				it = m_Lights.erase(it);
			else
				++it;
		}
	}

	const auto& lightingSettings = Scene::GetSingleton()->m_Settings.LightingSettings;

	uint numLights = 0;

	for (auto& [bsLight, light] : m_Lights)
	{
		light.m_Active = true;
		light.m_Index = static_cast<uint16_t>(numLights);

		auto niLight = bsLight->light.get();
		if (!niLight)
			continue;

		bool isSpotLight = false;
		RE::TESObjectLIGH* ligh = nullptr;

		const auto refr = Util::Adapter::GetUserData(niLight);
		if (refr) {
			if (refr->IsDisabled())
				light.m_Active = false;

			if (auto* objRef = refr->GetObjectReference()) {
				if (objRef->GetFormType() == CESEAdapter::RE::FormType::Light) {
					ligh = objRef->As<RE::TESObjectLIGH>();

					if (ligh)
						isSpotLight = Util::Adapter::IsSpotLight(ligh);
				}
			}
		}

		if (Util::Adapter::IsNiAVObjectHidden(niLight))
			light.m_Active = false;

		// Vanilla shadow-map slot (0..3) or 255 when the engine gave this light no slot.
		// A slotless light still lights the scene in vanilla (see ITERATION_1_PLAN.md 8.1); this
		// check is the "4 shadow lights" cap and will be lifted together with the light filter.
		std::uint32_t shadowMaskIndex = UINT32_MAX;
		if (bsLight->IsShadowLight())
		{
			auto* shadowLight = reinterpret_cast<RE::BSShadowLight*>(bsLight);
			shadowMaskIndex = shadowLight->GetRuntimeData().maskIndex;

			if (shadowMaskIndex == 255) {
				++stats.slotlessShadow;
				// Vanilla gives a shadow map slot to at most four lights; the rest still light
				// the scene in the original engine (without a shadow map). CERT used to drop
				// them entirely - that is the "4 shadow lights" cap this option lifts.
				if (!dev.unlimitedShadowLights) {
					light.m_Active = false;
				}
			}
			++stats.maskIndexHistogram[shadowMaskIndex < 4 ? shadowMaskIndex : 4];
		}

		auto runtimeData = Util::Adapter::GetLightRuntimeData(niLight);

#if defined(SKYRIM)
		// Community Shaders packs its light flags into the ambient red channel and extends the light
		// runtime data layout. Without it those bits are a plain colour, so do not parse them and
		// use our own inverse-square fallback further below instead.
		static const bool shadersAbsent = ::GetModuleHandleW(L"CommunityShaders.dll") == nullptr;
		LightLimitFix::LightFlags flags{};
		if (!shadersAbsent) {
			flags = std::bit_cast<LightLimitFix::LightFlags>(runtimeData.ambient.red);
			if (flags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::EditorDisabled))
				light.m_Active = false;
		}
#endif

		// Update Light Data
		{
			auto& lightData = m_LightData[numLights];

			lightData.Color = Util::Math::Float3(runtimeData.diffuse);

			lightData.Radius = runtimeData.radius;

			if ((lightData.Color.x + lightData.Color.y + lightData.Color.z) <= 1e-4 || lightData.Radius <= 1e-4 || runtimeData.fade <= 0.0f)
				light.m_Active = false;

			// Clear instances
			light.m_Instances.clear();

			if (light.m_Active)
				light.UpdateInstances();

			lightData.Position = Util::Math::Float3(niLight->world.translate);

			lightData.InvRadius = 1.0f / runtimeData.radius;

			lightData.Fade = runtimeData.fade;

			if (lightingSettings.LodDimmer)
				lightData.Fade *= bsLight->lodDimmer;

			if (isSpotLight) {
				lightData.Type = LightType::Spot;
				lightData.Direction = Util::Math::Normalize(Util::Math::GetMatrixColumn(niLight->world.rotate, 0));
				lightData.CosOuterAngle = std::cosf(ligh->data.fov * std::numbers::pi_v<float> / 180.0f);
				lightData.CosInnerAngle = 1.0f;
			} else {
				lightData.Type = LightType::Point;
				lightData.Direction = float3(0.0f, 0.0f, 0.0f);
				lightData.CosOuterAngle = -1.0f;
				lightData.CosInnerAngle = -1.0f;
			}

			lightData.Flags = 0;

#if defined(SKYRIM)
			if (!shadersAbsent && (flags & LightLimitFix::LightFlags::InverseSquare)) {
				lightData.Flags |= LightFlags::ISL;

				auto* extData = ISLCommon::RuntimeLightDataExt::Get(niLight);

				lightData.Fade *= 4.0f;
				lightData.FadeZone = 1.f / (lightData.Radius * std::clamp(ISLCommon::FadeZoneBase * lightData.InvRadius, 0.f, 1.f));
				lightData.SizeBias = ISLCommon::ScaledUnitsSq * extData->size * extData->size * 0.5f;
			} else if (shadersAbsent && DeveloperSettings::Get().fallbackISL) {
				// No Community Shaders: nobody provides inverse-square light data, so give local
				// lights a physical falloff ourselves. Without this interiors are lit only by the
				// ambient sky fallback and look flat.
				lightData.Flags |= LightFlags::ISL;

				constexpr float kDefaultEmitterSize = 1.0f;  // metres
				lightData.Fade *= 4.0f;
				lightData.FadeZone = 1.f / (lightData.Radius * std::clamp(ISLCommon::FadeZoneBase * lightData.InvRadius, 0.f, 1.f));
				lightData.SizeBias = ISLCommon::ScaledUnitsSq * kDefaultEmitterSize * kDefaultEmitterSize * 0.5f;
			}

			if (flags & LightLimitFix::LightFlags::Linear)
				lightData.Flags |= LightFlags::LinearLight;
#endif

			// Diagnostics: what the path tracer actually receives for this light. Comparing these
			// numbers with and without Community Shaders shows whether a missing data provider is
			// what makes the frame dark.
			if (light.m_Active) {
				const float intensity = std::max({ lightData.Color.x, lightData.Color.y, lightData.Color.z }) * lightData.Fade;
				++stats.intensitySamples;
				stats.intensityAvg += intensity;
				stats.intensityMax = std::max(stats.intensityMax, intensity);
				stats.radiusAvg += lightData.Radius;
			}

			if (light.m_Active)
				lightData.Flags |= LightFlags::Active;
		}

		// --- diagnostics: classify the light and, on demand, remember everything about it ------
		LightVerdict verdict;
		if (ligh) {
			const char* editorID = LightUtil::GetEditorID(ligh);
			const char* model = ligh->GetModel();

			LightClassifyInput input;
			input.editorID = editorID ? editorID : "";
			input.model = model ? model : "";
			input.lightFlags = ligh->data.flags.underlying();
			input.radius = static_cast<std::int32_t>(ligh->data.radius);
			input.fade = ligh->fade;
			input.rgb[0] = ligh->data.color.red;
			input.rgb[1] = ligh->data.color.green;
			input.rgb[2] = ligh->data.color.blue;
			input.dynamicForm = ligh->IsDynamicForm();
			input.hasEnableParent = refr && refr->extraList.GetByType<RE::ExtraEnableStateParent>() != nullptr;

			verdict = ClassifyLight(input);
		}

		if (!verdict.keep) {
			++stats.wouldFilter;
			if (dev.filterFakeLights) {
				// Fake ambient/bounce fills are replaced by the path tracer's own GI.
				light.m_Active = false;
				m_LightData[numLights].Flags &= ~LightFlags::Active;
			}
		}
		if (verdict.category == LightCategory::DynamicLight || verdict.category == LightCategory::CarryLight)
			++stats.dynamicLights;

		if (light.m_Active)
			++stats.active;

		if (dumpThisFrame) {
			LightDumpRow row;
			row.bsLight = reinterpret_cast<std::uintptr_t>(bsLight);
			row.shadowLight = bsLight->IsShadowLight();
			row.maskIndex = row.shadowLight ? static_cast<std::int32_t>(shadowMaskIndex) : -1;
			row.spot = isSpotLight;
			row.active = light.m_Active;
			row.category = verdict.category;
			row.keep = verdict.keep;
			row.rule = verdict.rule;
			row.position[0] = niLight->world.translate.x;
			row.position[1] = niLight->world.translate.y;
			row.position[2] = niLight->world.translate.z;

			if (ligh) {
				const char* editorID = LightUtil::GetEditorID(ligh);
				const char* model = ligh->GetModel();

				row.formID = ligh->GetFormID();
				row.editorID = editorID ? editorID : "";
				row.model = model ? model : "";
				row.lightFlags = ligh->data.flags.underlying();
				row.radius = static_cast<std::int32_t>(ligh->data.radius);
				row.fade = ligh->fade;
				row.rgb[0] = ligh->data.color.red;
				row.rgb[1] = ligh->data.color.green;
				row.rgb[2] = ligh->data.color.blue;
			}

			m_LightDumpRows.push_back(std::move(row));
		}
		// --------------------------------------------------------------------------------------

		numLights++;

		if (numLights >= Constants::LIGHTS_MAX) {
			logger::error("SceneGraph::UpdateLights - Number of lights {} exceeds the maximum of {}", numLights, Constants::LIGHTS_MAX);
			stats.truncated = static_cast<std::uint32_t>(m_Lights.size()) - numLights;
			break;
		}
	}

	stats.written = numLights;
	stats.trackedLights = static_cast<std::uint32_t>(m_Lights.size());

	commandList->writeBuffer(GetLightBuffer(), m_LightData.data(), numLights * sizeof(LightData));

	const auto updateEnd = std::chrono::high_resolution_clock::now();
	stats.updateLightsMs = std::chrono::duration<float, std::milli>(updateEnd - updateStart).count();

	if (stats.intensitySamples > 0) {
		stats.intensityAvg /= static_cast<float>(stats.intensitySamples);
		stats.radiusAvg /= static_cast<float>(stats.intensitySamples);
	}

	if (dev.lightStatsEnabled) {
		const std::uint32_t interval = dev.lightStatsLogIntervalFrames > 0 ? dev.lightStatsLogIntervalFrames : 300u;
		if ((m_LightStatsFrameCounter % interval) == 0) {
			logger::info(
				"[LightStats] cell=0x{:08X} activeLights={} shadowLights={} tracked={} written={} active={} "
				"slotlessShadow={} maskSlots={}/{}/{}/{} maskOther={} wouldFilter={} dynamic={} truncated={} "
				"intensityAvg={:.3f} intensityMax={:.3f} radiusAvg={:.0f} updateLights={:.3f} ms",
				stats.cellFormID,
				stats.activeLights,
				stats.activeShadowLights,
				stats.trackedLights,
				stats.written,
				stats.active,
				stats.slotlessShadow,
				stats.maskIndexHistogram[0],
				stats.maskIndexHistogram[1],
				stats.maskIndexHistogram[2],
				stats.maskIndexHistogram[3],
				stats.maskIndexHistogram[4],
				stats.wouldFilter,
				stats.dynamicLights,
				stats.truncated,
				stats.intensityAvg,
				stats.intensityMax,
				stats.radiusAvg,
				stats.updateLightsMs);
		}
		++m_LightStatsFrameCounter;
	}

	if (dumpThisFrame) {
		WriteLightDumpCsv(cellFormID, stats, m_LightDumpRows);
		m_RequestLightDump = false;
		m_DumpedLightsOnce = true;
	}
}

void SceneGraph::OnDestroy(RE::BSTriShape* bsTriShape)
{
	{
		std::scoped_lock lock(m_GrassMutex);
		m_GrassShapes.erase(bsTriShape);
	}
	std::scoped_lock lock(m_MeshDestroyMutex);
	m_DestroyedMeshes.push_back(bsTriShape);
}

void SceneGraph::UpdateDynamicData(RE::BSDynamicTriShape* bsDynamicTriShape)
{
	auto it = m_Meshes.find(bsDynamicTriShape);
	if (it == m_Meshes.end())
		return;

	if (auto dynamicMesh = it->second->AsDynamicMesh()) {
		// Function is called through a hook thats already between lock
		// Acessing without locking here is safe and correct
		Util::Adapter::UpdateDynamicData(dynamicMesh, bsDynamicTriShape);
	}
}

void SceneGraph::Update(nvrhi::ICommandList* commandList)
{
	const auto& settings = Scene::GetSingleton()->m_Settings;
	const auto updateStart = std::chrono::high_resolution_clock::now();
	auto phaseStart = updateStart;

	UpdateLights(commandList);

	const auto timings = settings.DebugSettings.Timings == TimingMode::Extended;
	if (timings) {
		m_UpdateTimings.clear();

		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::UpdateLights", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	{
		std::scoped_lock lock(m_MeshDestroyMutex);
		m_DestroyedMeshesSwap.swap(m_DestroyedMeshes);
	}

	const uint64_t fence = Renderer::GetSingleton()->GetLastSubmittedFence();

	// Defer release until the owning slot's GPU work completes; ProcessPendingMeshDestroys
	// is called from StartExecution() after the per-slot fence resolves.
	for (auto destroyedMesh: m_DestroyedMeshesSwap)
	{
		auto it = m_Meshes.find(destroyedMesh);
		if (it != m_Meshes.end())
		{
			auto* mesh = it->second.get();
			mesh->OnDestroy();

			if (auto* cluster = mesh->GetCluster()) {
				cluster->RemoveMember(mesh);
			}

			m_PendingMeshDestroy.push_back({ eastl::move(it->second), fence });
			m_Meshes.erase(it);
		}

		m_InstancedData.erase(destroyedMesh);
		{
			std::scoped_lock lock(m_GrassMutex);
			m_GrassShapes.erase(destroyedMesh);
		}
	}

	m_DestroyedMeshesSwap.clear();

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::DestroyMeshes", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	m_NumMeshes = 0;
	m_NumInstances = 0;

	m_CurrentVisible.clear();
	m_CurrentVisible.reserve(m_Meshes.size());

	m_UpdateList.clear();
	m_UpdateList.reserve(m_Meshes.size());

	m_CreateList.clear();
	m_CreateCandidates.clear();

	const auto frameIndex = Renderer::GetSingleton()->GetFrameIndex();

	// Phase A: Parallel recursive traversal вЂ” collect into update/create lists, skip heavy processing.
	//
	// Replaces the previous serial walk + the (now-removed) Phase 0 FadeNode collection. Strategy:
	//
	//   1. Serial descent (ParallelTriShapeWalker::walk) walks the tree top-down. Below any wide NiNode
	//      (children.size() >= Constants::ParallelTraversalFanoutThreshold) we do NOT recurse into its
	//      children; instead each child (with its propagated parentRefr) is appended to a flat
	//      `forkedChildren` accumulator. We continue descending through other sub-threshold subtrees to
	//      discover more wide fan-outs.
	//      - Leaves reached during this serial descent are routed directly into per-worker slot 0 (no
	//        concurrent writers since the worker tasks haven't been dispatched yet).
	//   2. After walk returns, ParallelFor claims the accumulated subtrees in blocks (dynamic load
	//      balancing) and calls ProcessSubtree on each, pushing results into the task's own slot.
	//   3. WaitAll (inside ParallelFor), then serial concat into the final flat lists.
	//
	// Why not per-child fork: the wide NiNode in a typical Skyrim frame has ~1,254 BSFadeNode children;
	// each child subtree contains ~2 leaves (the typical fade-pair). Forking 1,254 tasks swamps the pool
	// with mutex-protected Enqueue/TryPop churn and net regresses vs serial. Claiming subtrees in blocks
	// from a few coarse tasks preserves load balance without that churn, and each task owns its output
	// slot, so there is no push_back race.
	//
	// Slot ownership: slot 0 is permanently owned by the serial descent above; ParallelFor tasks use
	// slots taskIdx + 1 (1..numWorkers). One slot == one writer for the whole phase.
	//
	// Safety: Phase A only reads the scene tree and m_Meshes (m_Meshes.find() concurrent-read; the map
	// is mutated before A by DestroyMeshes and after A by Phase C). No SceneGraph registry is mutated
	// during the phase, and the scene tree / ShadowSceneNode portalGraph are stable while Update() runs.
	// The visitor passes child.get() raw pointers (no NiPointer<> copies, so no atomic refcount churn).
	// All per-worker output vectors have a single writer.
	{
		const size_t numWorkers = std::max<size_t>(1, m_ThreadPool->GetThreadCount());
		// One slot per ParallelFor task (slots 1..numWorkers) plus slot 0 reserved for the main-thread
		// serial descent. Total slots = numWorkers + 1.
		const size_t numSlots = numWorkers + 1;

		if (m_PerWorkerUpdateList.size() != numSlots) {
			m_PerWorkerUpdateList.resize(numSlots);
			for (auto& v : m_PerWorkerUpdateList) v.reserve(256);
		}
		if (m_PerWorkerCreateList.size() != numSlots) {
			m_PerWorkerCreateList.resize(numSlots);
			for (auto& v : m_PerWorkerCreateList) v.reserve(64);
		}
		if (m_PerWorkerCurrentVisible.size() != numSlots) {
			m_PerWorkerCurrentVisible.resize(numSlots);
			for (auto& v : m_PerWorkerCurrentVisible) v.reserve(256);
		}

		auto worldRootNode = Util::Adapter::GetWorldRootNode();

		// First person view
		// Why? The first person node is always hidden, except during first person view rendering where it is unhid for culling + rendering
		RE::NiAVObject* firstPersonRoot = m_DrawFirstPerson ? Util::Adapter::GetFirstPerson3D(RE::PlayerCharacter::GetSingleton()) : nullptr;

		// Flat accumulator of wide-NiNode children to be chunked across workers post-descent.
		// Each entry is a (child object, propagated parentRefr) ready to be handed to ProcessSubtree.
		m_ForkedChildren.clear();

		ParallelTriShapeWalker walker{ this, &m_ForkedChildren, firstPersonRoot };
		walker.Walk(worldRootNode);

		// Traversal cost per subtree varies, so use a small grain. Output slot = taskIdx + 1 (slot 0
		// reserved for the serial walk above).
		const size_t totalForked = m_ForkedChildren.size();
		m_ThreadPool->ParallelFor(totalForked, 16, [&](size_t taskIdx, size_t i) {
			auto& [child, refr] = m_ForkedChildren[i];
			walker.ProcessSubtree(child, refr, taskIdx + 1);
		});

		// Serial concat into the final flat lists, preserving within-worker DFS order. Phase B/D/G are all
		// order-independent so worker concatenation order does not affect correctness.
		for (auto& w : m_PerWorkerUpdateList) {
			m_UpdateList.insert(m_UpdateList.end(), w.begin(), w.end());
			w.clear();
		}
		for (auto& w : m_PerWorkerCreateList) {
			m_CreateList.insert(m_CreateList.end(), w.begin(), w.end());
			w.clear();
		}
		for (auto& w : m_PerWorkerCurrentVisible) {
			m_CurrentVisible.insert(m_CurrentVisible.end(), w.begin(), w.end());
			w.clear();
		}
	}

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseA-Traversal", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase B (parallel): update known meshes AND filter new meshes via thread pool (the former C1
	// candidate filtering is folded into this phase)
	{
		const size_t numWorkers = std::max<size_t>(1, m_ThreadPool->GetThreadCount());
		const size_t totalWork = m_UpdateList.size();
		const size_t totalCreate = m_CreateList.size();

		auto doUpdate = [&](auto& entry) {
			auto& [mesh, refr] = entry;
			mesh->SetLastVisitedFrame(frameIndex);

			if (!mesh->AsSubIndexMesh() && !mesh->AsMultiStreamInstanceMesh()) {	
				const bool ownerChanged = mesh->SetOwner(refr);
				auto cluster = mesh->GetCluster();

				if (ownerChanged || !cluster) {
					if (cluster) {
						cluster->RemoveMember(mesh);
					}

					cluster = GetOrCreateCluster(refr, mesh->GetTriShape());
					cluster->AddMember(mesh);
				}
			}

			mesh->Update(commandList);
			mesh->SetHidden(false);
			mesh->CommitDirtyFlags();
		};

		const bool renderTreeLOD = settings.ExperimentalSettings.RenderTreeLOD;
		const bool allowInstancedTriShape = renderTreeLOD || settings.ExperimentalSettings.RenderGrass;

		auto doFilter = [&](size_t start, size_t end, eastl::vector<MeshCreateCandidate>& out) {
			for (size_t i = start; i < end; ++i) {
				auto& [bsTriShape, refr] = m_CreateList[i];

				if (!bsTriShape)
					continue;

				if (!Util::Adapter::IsValidTriShape(bsTriShape, allowInstancedTriShape))
					continue;

				const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(bsTriShape);
				auto* shaderProperty = geometryData.shaderProperty;
				if (!shaderProperty)
					continue;

				const auto materialType = static_cast<RE::BSShaderMaterial::Type>(shaderProperty->GetMaterialType());

				const bool isBase = (materialType == RE::BSShaderMaterial::Type::kBase);
				const bool isLightingShader = (materialType == RE::BSShaderMaterial::Type::kLighting);
				const bool isEffectShader = (materialType == RE::BSShaderMaterial::Type::kEffect);
				const bool isWaterShader = (materialType == RE::BSShaderMaterial::Type::kWater);

				// Skip alpha blended effects (particles and effects)
				auto* alphaProperty = geometryData.alphaProperty;
				const bool isAlphaBlend = alphaProperty && Util::Adapter::GetAlphaBlending(alphaProperty);
				bool validEffect = isEffectShader && !isAlphaBlend;

#if defined(FALLOUT4)
				// Glass
				validEffect |= isEffectShader && shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kEnvMap);
#endif

#if defined(SKYRIM)
				// Exclude procedural and displacement water
				if (isWaterShader) {
					auto waterShaderProperty = reinterpret_cast<RE::BSWaterShaderProperty*>(shaderProperty);
					const auto waterFlags = waterShaderProperty->waterFlags.underlying();

					if (waterFlags & WaterFlags::kProcedural || waterFlags & WaterFlags::kDisplacement)
						continue;
				}
#endif

				// Let base pass, we'll filter below
				if (!isBase && !isLightingShader && !validEffect && !isWaterShader)
					continue;

				if (isBase) {
					// We're only interested in Tree LOD and Grass
					const auto shaderPropertyRTTI = shaderProperty->GetRTTI();
					const bool isDistantTree = renderTreeLOD && (shaderPropertyRTTI == Constants::rtti::BSDistantTreeShaderProperty.get());
					const bool isGrass = settings.ExperimentalSettings.RenderGrass && (shaderPropertyRTTI == Constants::rtti::BSGrassShaderProperty.get());

					if (!isDistantTree && !isGrass)
						continue;
				}

				if (Util::Geometry::IsBlocklisted(bsTriShape->name.c_str()))
					continue;

				const bool skinned = Util::Adapter::IsSkinned(geometryData);
				if (!skinned) {
					const auto& trishapeData = Util::Adapter::GetTrishapeRuntimeData(bsTriShape);
					if (trishapeData.vertexCount == 0 || trishapeData.triangleCount == 0)
						continue;
				}

				const auto rendererData = Util::Adapter::GetRendererData(geometryData);
				if (!rendererData)
					continue;

				out.push_back({ bsTriShape, refr });
			}
		};

		m_PerWorkerCreateCandidates.resize(numWorkers);
		for (auto& candidates : m_PerWorkerCreateCandidates)
			candidates.clear();

		if (totalWork > 0) {
			// Mesh work is roughly uniform per item, so a moderate grain is fine.
			m_ThreadPool->ParallelFor(totalWork, 32, [&](size_t, size_t i) {
				doUpdate(m_UpdateList[i]);
			});
		}

		if (totalCreate > 0) {
			// Each task owns one candidate slot (single writer per slot); taskIdx is a scratch-slot
			// index, not a range of inputs.
			m_ThreadPool->ParallelFor(totalCreate, 32, [&](size_t taskIdx, size_t i) {
				doFilter(i, i + 1, m_PerWorkerCreateCandidates[taskIdx]);
			});
		}

		m_CreateCandidates.reserve(m_CreateList.size());
		for (auto& wc : m_PerWorkerCreateCandidates)
			m_CreateCandidates.insert(m_CreateCandidates.end(), wc.begin(), wc.end());
	}

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseB-Parallel", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase C (serial): GPU resource creation for validated candidates
	for (auto& [bsTriShape, refr] : m_CreateCandidates) {
		if (auto created = BaseMesh::Create(bsTriShape, commandList)) {
			created->SetOwner(refr);
			auto [it2, inserted] = m_Meshes.emplace(bsTriShape, eastl::move(created));
			if (inserted) {
				auto mesh = it2->second.get();

				// SubIndexMesh: not a member of any cluster itself; the K SubIndexSegmentMesh
				// children will be added to their own clusters by SubIndexMesh::Update.
				// MultiStreamInstanceMesh: the per-group children carry the BLASes.
				if (!mesh->AsSubIndexMesh() && !mesh->AsMultiStreamInstanceMesh()) {
					auto* cluster = GetOrCreateCluster(refr, bsTriShape);
					cluster->AddMember(mesh);
				}

				mesh->SetLastVisitedFrame(frameIndex);
				mesh->Update(commandList);
				mesh->CommitDirtyFlags();
				m_CurrentVisible.push_back(mesh);
			}
		}
	}

	// Baked per-group grass meshes (not part of the traversal).
	if (settings.ExperimentalSettings.RenderGrass)
		UpdateGrassMeshes(commandList);

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseC-Create", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase D: Hide meshes whose trishapes were not visited by the traversal this frame
	for (auto& mesh : m_PreviousVisible) {
		if (mesh->GetLastVisitedFrame() != frameIndex) {
			mesh->SetHidden(true);

			if (auto* cluster = mesh->GetCluster()) {
				cluster->RemoveMember(mesh);
			}

			mesh->CommitDirtyFlags();
		}
	}

	m_PreviousVisible.swap(m_CurrentVisible);

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseD-Hide", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase E: Material flush
	m_MaterialManager->Flush(commandList);

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseE-MaterialFlush", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase F: Drop clusters whose meshes were all destroyed this frame.
	auto removeEmptyClusters = [this](auto& clusters) {
		for (auto it = clusters.begin(); it != clusters.end(); ) {
			if (it->second->Empty()) {
				it = clusters.erase(it);
			} else {
				++it;
			}
		}
	};
	removeEmptyClusters(m_OwnerClusters);
	removeEmptyClusters(m_OrphanClusters);
	removeEmptyClusters(m_SubIndexSegmentClusters);
	removeEmptyClusters(m_GrassGroupClusters);

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseF-DropClusters", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	// Phase G (parallel): per-cluster counts, a serial prefix-sum to assign offsets, then a parallel
	// fill of the remap/instance data. No global lock is needed: offsets are assigned on the main
	// thread between two lock-free parallel passes.
	{
		m_AllClusters.clear();
		m_AllClusters.reserve(
			m_OwnerClusters.size() +
			m_OrphanClusters.size() +
			m_SubIndexSegmentClusters.size() +
			m_GrassGroupClusters.size());

		for (auto& [_, cluster] : m_OwnerClusters)
			m_AllClusters.push_back(cluster.get());

		for (auto& [_, cluster] : m_OrphanClusters)
			m_AllClusters.push_back(cluster.get());

		for (auto& [_, cluster] : m_SubIndexSegmentClusters)
			m_AllClusters.push_back(cluster.get());

		for (auto& [_, cluster] : m_GrassGroupClusters)
			m_AllClusters.push_back(cluster.get());

		const size_t totalWork = m_AllClusters.size();
		m_ClusterWork.resize(totalWork);

		if (totalWork > 0) {
			// Pass 1 (parallel): each cluster computes its counts (transform/light data, desc counts).
			// cluster->Update() runs concurrently for distinct clusters; it may only touch cluster-local
			// state and thread-safe managers (see the contract on BLASCluster::Update()).
			m_ThreadPool->ParallelFor(totalWork, 32, [&](size_t, size_t i) {
				auto* cluster = m_AllClusters[i];
				auto& work = m_ClusterWork[i];
				work.meshCount = cluster->Update();
				work.instanceCount = work.meshCount ? cluster->GetInstanceCount() : 0;
			});

			// Pass 2 (serial): prefix-sum assigns each valid cluster its mesh/instance base offsets.
			m_NumMeshes = 0;
			m_NumInstances = 0;
			bool reportedMeshLimit = false;
			bool reportedInstanceLimit = false;

			for (size_t i = 0; i < totalWork; ++i) {
				auto* cluster = m_AllClusters[i];
				auto& work = m_ClusterWork[i];
				const uint32_t meshCount = work.meshCount;
				const uint32_t instCount = work.instanceCount;

				if (meshCount == 0 || instCount == 0) {
					work.firstMesh = UINT32_MAX;
					work.firstInstance = UINT32_MAX;
					continue;
				}

				if (m_NumMeshes + meshCount > Constants::NUM_MESHES_MAX) {
					cluster->SetValid(false);
					if (!reportedMeshLimit) {
						logger::critical("SceneGraph::Update - Mesh capacity ({}) reached; omitting a cluster with {} mesh entries.", Constants::NUM_MESHES_MAX, meshCount);
						reportedMeshLimit = true;
					}
					work.firstMesh = UINT32_MAX;
					work.firstInstance = UINT32_MAX;
					continue;
				}

				if (m_NumInstances + instCount > Constants::NUM_INSTANCES_MAX) {
					cluster->SetValid(false);
					if (!reportedInstanceLimit) {
						logger::critical("SceneGraph::Update - Instance capacity ({}) reached; omitting a cluster with {} instances.", Constants::NUM_INSTANCES_MAX, instCount);
						reportedInstanceLimit = true;
					}
					work.firstMesh = UINT32_MAX;
					work.firstInstance = UINT32_MAX;
					continue;
				}

				work.firstMesh = m_NumMeshes;
				work.firstInstance = m_NumInstances;
				m_NumMeshes += meshCount;
				m_NumInstances += instCount;
			}

#if !defined(NDEBUG)
			// Debug: assigned ranges must be contiguous, non-overlapping, and cover the totals exactly.
			// This is the invariant that replaced the reservation mutex, so make it easy to diagnose.
			{
				uint32_t meshCursor = 0;
				uint32_t instCursor = 0;
				for (const auto& w : m_ClusterWork) {
					if (w.firstMesh == UINT32_MAX)
						continue;
					assert(w.firstMesh == meshCursor);
					assert(w.firstInstance == instCursor);
					meshCursor += w.meshCount;
					instCursor += w.instanceCount;
				}
				assert(meshCursor == m_NumMeshes);
				assert(instCursor == m_NumInstances);
			}
#endif

			// Pass 3 (parallel): write remap entries and instance data into the disjoint assigned ranges.
			m_ThreadPool->ParallelFor(totalWork, 32, [&](size_t, size_t i) {
				auto& work = m_ClusterWork[i];
				if (work.firstMesh == UINT32_MAX)
					return;

				auto* cluster = m_AllClusters[i];
				const uint32_t meshCount = work.meshCount;
				const uint32_t instanceIndex = work.firstInstance;

				// Write remap entries: packed (instanceID << 16) | geometrySlot into the ByteAddress remap buffer
				const auto& geometrySlots = cluster->GetGeometrySlots();
				for (uint32_t j = 0; j < meshCount; j++) {
					const uint32_t remapIdx = work.firstMesh + j;
					m_MeshSlotRemapData[remapIdx] = static_cast<uint32_t>(geometrySlots[j]) | (instanceIndex << 16);
				}

				cluster->SetInstanceIndex(instanceIndex);
				cluster->WriteInstanceData(work.firstMesh, meshCount, &m_InstanceData[instanceIndex], &m_InstanceBounds[instanceIndex]);
			});
		}
	}

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::PhaseG-ClusterUpdate", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});
		phaseStart = nowTp;
	}

	if (m_NumMeshes > 0) {
		// Write remap data: contiguous uint2 entries at the start of the remap buffer
		commandList->writeBuffer(m_MeshSlotRemapBuffer.current(), m_MeshSlotRemapData.data(), m_NumMeshes * 4ull, 0);
	}

	if (m_NumInstances > 0) {
		commandList->writeBuffer(GetInstanceBuffer(), m_InstanceData.data(), m_NumInstances * sizeof(InstanceData));
		commandList->writeBuffer(GetInstanceBoundBuffer(), m_InstanceBounds.data(), m_NumInstances * sizeof(float4));
	}

	m_MeshManager->Flush(commandList);

	if (timings) {
		const auto nowTp = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::BufferWrites", 0.0f, std::chrono::duration<float, std::milli>(nowTp - phaseStart).count()});

		const auto totalEnd = std::chrono::high_resolution_clock::now();
		m_UpdateTimings.push_back({"SG::Total", 0.0f, std::chrono::duration<float, std::milli>(totalEnd - updateStart).count()});
	}

#if defined(FALLOUT4)
	logger::info("Cluster: {}, Orphan Clusters: {}, SubIndexSegment Clusters: {}", m_OwnerClusters.size(), m_OrphanClusters.size(), m_SubIndexSegmentClusters.size());
#endif
}

bool SceneGraph::TryMaintenanceRebuild(uint64_t frameIndex)
{
	if (frameIndex != m_LastMaintenanceFrame) {
		m_LastMaintenanceFrame = frameIndex;
		m_MaintenanceRebuildsThisFrame = 0;
	}

	if (m_MaintenanceRebuildsThisFrame < Constants::MAX_BLAS_MAINTENANCE_REBUILDS_PER_FRAME) {
		m_MaintenanceRebuildsThisFrame++;
		return true;
	}

	return false;
}

template <typename Key, typename Map>
BLASCluster* SceneGraph::GetOrCreateClusterImpl(Map& a_map, std::shared_mutex& a_mutex, Key a_key, RE::TESObjectREFR* a_owner)
{
	{
		std::shared_lock lock(a_mutex);

		auto it = a_map.find(a_key);

		if (it != a_map.end())
			return it->second.get();
	}

	BLASCluster* result = nullptr;
	{
		std::unique_lock lock(a_mutex);

		auto [it, inserted] = a_map.try_emplace(a_key, nullptr);

		if (inserted) {
			if constexpr (std::is_same_v<Key, RE::BSTriShape*>) {
				if (Util::Adapter::AsMultiStreamInstanceTriShape(a_key))
					it->second = eastl::make_unique<BLASInstanceCluster>(a_owner);
				else
					it->second = eastl::make_unique<BLASCluster>(a_owner);
			} else
				it->second = eastl::make_unique<BLASCluster>(a_owner);
		}

		result = it->second.get();
	}

	return result;
}

BLASCluster* SceneGraph::GetOrCreateCluster(RE::TESObjectREFR* owner, RE::BSTriShape* bsTriShape)
{
	return owner
		? GetOrCreateClusterImpl(m_OwnerClusters, m_OwnerClusterMutex, owner, owner)
		: GetOrCreateClusterImpl(m_OrphanClusters, m_OrphanClusterMutex, bsTriShape, nullptr);
}

BLASCluster* SceneGraph::GetOrCreateSegmentCluster(SubIndexSegmentMesh* segment, RE::TESObjectREFR* owner)
{
	{
		std::shared_lock lock(m_SegmentClusterMutex);

		auto it = m_SubIndexSegmentClusters.find(segment);
		if (it != m_SubIndexSegmentClusters.end())
			return it->second.get();
	}

	BLASCluster* result = nullptr;
	{
		std::unique_lock lock(m_SegmentClusterMutex);

		auto [it, inserted] = m_SubIndexSegmentClusters.try_emplace(segment, nullptr);
		if (inserted)
			it->second = eastl::make_unique<BLASCluster>(owner);

		result = it->second.get();
	}

	return result;
}

void SceneGraph::BuildClusters(nvrhi::ICommandList* commandList)
{
	// Visit every cluster with pending dirty flags. Flags are set on membership changes (Mesh) and
	// mesh flag commits, and only cleared inside BuildUpdate - so non-None always means a build is
	// needed. m_AllClusters was rebuilt in Phase G after empty clusters were dropped. The scan runs
	// on the render thread after Phase WaitAll, so flags are not being written.
	for (auto* cluster : m_AllClusters)
		if (cluster->m_DirtyFlags != DirtyFlags::None)
			cluster->BuildUpdate(this);

	// BuildUpdate only queues builds; record them as one batch before the TLAS build reads them.
	m_BLASManager->SubmitBuilds(commandList);
}

void SceneGraph::ReleaseTexture(RE::BSGraphics::Texture* texture)
{
	m_TextureManager->ReleaseTexture(texture);
}

void SceneGraph::ProcessPendingMeshDestroys(uint64_t completedFence)
{
	m_PendingMeshDestroy.erase(
		eastl::remove_if(m_PendingMeshDestroy.begin(), m_PendingMeshDestroy.end(),
			[completedFence](const PendingDestroy& p) { return p.fenceValue <= completedFence; }),
		m_PendingMeshDestroy.end());

	m_BLASManager->ProcessPendingReleases(completedFence, Renderer::GetSingleton()->GetFrameIndex());
}

void SceneGraph::GetPendingMeshMemoryStats(uint32_t& outPendingCount, uint64_t& outPendingBytes) const
{
	outPendingCount = static_cast<uint32_t>(m_PendingMeshDestroy.size());
	outPendingBytes = 0;
	BaseMesh::OwnedBufferStats stats{};
	for (const auto& p : m_PendingMeshDestroy) {
		if (p.mesh) {
			p.mesh->CollectOwnedBuffers(stats);
		}
	}
	outPendingBytes = stats.skinnedLiveVertexBytes + stats.skinnedPrevPositionBytes +
	                  stats.dynamicLiveBytes + stats.dynamicOriginalBytes +
	                  stats.landLODLiveVertexBytes +
	                  stats.treeAnimLiveVertexBytes + stats.treeAnimPrevPositionBytes +
	                  stats.animatedPositionBytes + stats.grassWindPositionBytes;
}

uint32_t SceneGraph::AllocateMeshIndex()
{
	return m_MeshManager->AllocateMeshIndex();
}

uint32_t SceneGraph::AllocateGeometryIndex()
{
	return m_MeshManager->AllocateGeometryIndex();
}

void SceneGraph::WriteTransformData(uint32_t index, const float3x4& transform, const float3x4& prevTransform)
{
	m_MeshManager->WriteTransformData(index, transform, prevTransform);
}

InstancedData* SceneGraph::GetOrCreateInstancedData(RE::BSTriShape* a_geometry)
{
	auto& entry = m_InstancedData[a_geometry];
	if (!entry)
		entry = eastl::make_unique<InstancedData>();
	return entry.get();
}

void SceneGraph::UpdateInstancedData(RE::BSMultiStreamInstanceTriShape* a_geometry, uint32_t a_count, const void* a_data, uint32_t a_strideBytes)
{
	auto* data = GetOrCreateInstancedData(a_geometry);

	eastl::vector<InstancedData::Instance> parsed;
	if (a_data && a_count > 0 && a_strideBytes > 0)
	{
		parsed.reserve(a_count);

		for (uint32_t i = 0; i < a_count; ++i)
		{
			const auto* instance = static_cast<const uint8_t*>(a_data) + static_cast<size_t>(i) * a_strideBytes;

			half3 position;
			std::memcpy(&position, instance + 0, sizeof(half3));

			half scale;
			std::memcpy(&scale, instance + 6, sizeof(half));

			half cosZ;
			std::memcpy(&cosZ, instance + 8, sizeof(half));

			half sinZ;
			std::memcpy(&sinZ, instance + 10, sizeof(half));

			half alpha;
			std::memcpy(&alpha, instance + 12, sizeof(half));

			parsed.push_back({
				float3(static_cast<float>(position.x), static_cast<float>(position.y), static_cast<float>(position.z)),
				static_cast<float>(scale),
				static_cast<float>(cosZ),
				static_cast<float>(sinZ),
				static_cast<float>(alpha)
			});
		}
	}

	if (parsed != data->instances)
	{
		data->instances = eastl::move(parsed);
		data->changed = true;
	}
}

void SceneGraph::ClearInstancedData(RE::BSMultiStreamInstanceTriShape* a_geometry)
{
	auto it = m_InstancedData.find(a_geometry);
	if (it == m_InstancedData.end())
		return;

	// Keep the entry allocated: the owning InstancedMesh holds a raw pointer to it. Clearing the
	// vector and flagging the change lets the mesh rebuild to empty on its next Update.
	it->second->instances.clear();
	it->second->changed = true;
}

void SceneGraph::AddGrassGroup(RE::BSMultiStreamInstanceTriShape* a_geometry, RE::BSMultiStreamInstanceTriShape::InstanceGroup* a_instanceGroup)
{
	if (!a_geometry || !a_instanceGroup || !a_instanceGroup->vertexBuffer)
		return;

	const void* records = a_instanceGroup->vertexBuffer->m_data;
	const uint32_t count = a_instanceGroup->instanceCount;
	// CommonLibSSE-NG declares BSGraphics::VertexBuffer::byteWidth as size_t, but the engine's
	// CreateVertexBuffer (SE 75502, AE 77293) only writes a 32-bit uint32_t at offset +0x10,
	// leaving the upper 32 bits at +0x14 as uninitialized heap bytes.
	const uint32_t byteWidth = static_cast<uint32_t>(a_instanceGroup->vertexBuffer->byteWidth);
	if (!records || count == 0 || byteWidth == 0)
		return;

	const uint32_t recordSize = byteWidth / count;
	if (recordSize == 0)
		return;

	std::scoped_lock lock(m_GrassMutex);

	auto& state = m_GrassShapes[a_geometry];
	auto& group = state.groups[state.nextGroupKey++];

	group.instanceGroup = a_instanceGroup;
	group.count = count;
	group.recordSize = static_cast<uint16_t>(recordSize);
	group.serial = m_NextGrassGroupSerial++;
	group.records.resize(static_cast<size_t>(count) * recordSize);
	std::memcpy(group.records.data(), records, group.records.size());

	++state.version;
}

void SceneGraph::RemoveGrassGroup(RE::BSMultiStreamInstanceTriShape* a_geometry, RE::BSMultiStreamInstanceTriShape::InstanceGroup* a_instanceGroup)
{
	if (!a_geometry || !a_instanceGroup)
		return;

	std::scoped_lock lock(m_GrassMutex);

	auto it = m_GrassShapes.find(a_geometry);
	if (it == m_GrassShapes.end())
		return;

	bool removed = false;
	for (auto groupIt = it->second.groups.begin(); groupIt != it->second.groups.end(); ) {
		if (groupIt->second.instanceGroup == a_instanceGroup) {
			groupIt = it->second.groups.erase(groupIt);
			removed = true;
		}
		else {
			++groupIt;
		}
	}

	if (removed) {
		++it->second.version;
	}
}

BLASCluster* SceneGraph::GetOrCreateGrassCluster(uint64_t a_serial)
{
	auto [it, inserted] = m_GrassGroupClusters.try_emplace(a_serial, nullptr);
	if (inserted)
		it->second = eastl::make_unique<BLASCluster>(nullptr);

	return it->second.get();
}

void SceneGraph::UpdateGrassMeshes(nvrhi::ICommandList* commandList)
{
	struct PendingBuild
	{
		uint64_t serial;
		RE::BSTriShape* shape;
		GrassGroup group;
	};

	eastl::vector<PendingBuild> toBuild;
	eastl::unordered_set<uint64_t> live;

	// Snapshot under the capture mutex; meshes/groups are otherwise render-thread only.
	// Groups are only baked for shapes whose MultiStreamInstanceMesh parent was created by the traversal.
	{
		std::scoped_lock lock(m_GrassMutex);

		for (auto& [shape, state] : m_GrassShapes) {
			const auto parentIt = m_Meshes.find(shape);
			const bool hasVisibleParent = (parentIt != m_Meshes.end()) && parentIt->second->AsMultiStreamInstanceMesh() && !parentIt->second->IsHidden();

			for (auto& [key, group] : state.groups) {
				if (!hasVisibleParent)
					continue;

				live.insert(group.serial);

				if (!m_GrassGroupMeshes.contains(group.serial))
					toBuild.push_back({ group.serial, shape, group });
			}
		}
	}

	// Destroy meshes whose source group no longer exists.
	for (auto it = m_GrassGroupMeshes.begin(); it != m_GrassGroupMeshes.end(); ) {
		if (!live.contains(it->first)) {
			if (auto* cluster = it->second->GetCluster())
				cluster->RemoveMember(it->second.get());

			it->second->OnDestroy();
			m_PendingMeshDestroy.push_back({ eastl::move(it->second), Renderer::GetSingleton()->GetLastSubmittedFence() });
			m_GrassGroupClusters.erase(it->first);
			it = m_GrassGroupMeshes.erase(it);
		}
		else {
			++it;
		}
	}

	// Bake newly captured groups into world-space meshes.
	for (auto& build : toBuild)
	{
		if (!build.shape)
			continue;

		// Only the 32-byte generated layout is decoded for now.
		if (build.group.recordSize != sizeof(RE::GrassInstanceData)) {
			continue;
		}

		const auto* records = reinterpret_cast<const RE::GrassInstanceData*>(build.group.records.data());
		eastl::vector<RE::GrassInstanceData> instances(records, records + build.group.count);

		const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(build.shape);
		auto* shaderProperty = geometryData.shaderProperty;
		const bool uniformScale = shaderProperty && shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);

		auto mesh = eastl::make_unique<MergedInstanceMesh>(build.shape, instances, uniformScale, commandList);
		if (!mesh->IsReady() || mesh->GetGeometryEntries().empty()) {
			logger::warn("[Grass] MergedInstanceMesh empty or not ready for shape={:p}", fmt::ptr(build.shape));
			continue;
		}

		auto* rawMesh = mesh.get();
		auto* cluster = GetOrCreateGrassCluster(build.serial);
		cluster->AddMember(rawMesh);

		rawMesh->Update(commandList);
		rawMesh->CommitDirtyFlags();

		m_GrassGroupMeshes.emplace(build.serial, eastl::move(mesh));
	}

	// Grass wind animates the live groups each frame (VertexAnimation + BLAS refit).
	const auto windFrame = MergedInstanceMesh::GetWindFrame();
	for (auto& [serial, groupMesh] : m_GrassGroupMeshes) {
		static_cast<MergedInstanceMesh*>(groupMesh.get())->UpdateWind(windFrame);
		groupMesh->CommitDirtyFlags();
	}
}

// Temporary diagnostics for the "stray tower / wrong view" investigation: reports the cluster
// bounding spheres closest to the camera and the largest ones, with owner editor IDs, so it is
// possible to tell which objects are actually in front of CERT's view.
void SceneGraph::LogWorldDiagnostics(const float3& a_cameraPos, const float3& a_cameraForward)
{
	struct Entry
	{
		float radius = 0.0f;
		float distance = 0.0f;
		float facing = 0.0f;  // dot(center - camera, forward)
		float3 center{};
		std::string owner;
		std::uint32_t members = 0;
	};

	eastl::vector<Entry> entries;
	entries.reserve(m_AllClusters.size());

	for (auto* cluster : m_AllClusters) {
		if (!cluster) {
			continue;
		}
		const auto& bound = cluster->m_WorldBound;
		const float3 center{ bound.center.x, bound.center.y, bound.center.z };
		const float3 offset = center - a_cameraPos;

		Entry entry;
		entry.radius = bound.radius;
		entry.distance = offset.Length();
		entry.facing = offset.Dot(a_cameraForward);
		entry.center = center;

		if (auto* owner = cluster->m_Owner) {
			if (auto* base = owner->GetBaseObject()) {
				if (const char* editorID = base->GetFormEditorID(); editorID && *editorID) {
					entry.owner = editorID;
				}
			}
			if (entry.owner.empty()) {
				const auto formID = owner->GetFormID();
				entry.owner = std::format("REFR_{:08X}", formID);
			}
		} else {
			entry.owner = "<orphan>";
		}
		entry.members = static_cast<std::uint32_t>(cluster->m_Members.size());
		entries.push_back(std::move(entry));
	}

	if (entries.empty()) {
		logger::info("[SceneDiag] no clusters (camera=({:.1f},{:.1f},{:.1f}))", a_cameraPos.x, a_cameraPos.y, a_cameraPos.z);
		return;
	}

	logger::info("[SceneDiag] clusters={} meshes={} instances={} camera=({:.1f},{:.1f},{:.1f}) forward=({:.2f},{:.2f},{:.2f})",
		entries.size(), m_Meshes.size(), m_NumInstances,
		a_cameraPos.x, a_cameraPos.y, a_cameraPos.z, a_cameraForward.x, a_cameraForward.y, a_cameraForward.z);

	// Largest bounding spheres first: a stray scene (e.g. a menu background) usually shows up here.
	eastl::vector<Entry> largest = entries;
	std::sort(largest.begin(), largest.end(), [](const Entry& a, const Entry& b) { return a.radius > b.radius; });
	for (size_t i = 0; i < std::min<size_t>(largest.size(), 8); ++i) {
		const auto& entry = largest[i];
		logger::info("[SceneDiag] big[{}] r={:.0f} d={:.0f} facing={:.0f} c=({:.0f},{:.0f},{:.0f}) members={} owner={}",
			i, entry.radius, entry.distance, entry.facing, entry.center.x, entry.center.y, entry.center.z, entry.members, entry.owner);
	}

	// Closest clusters in front of the camera: what the path tracer is actually looking at.
	eastl::vector<Entry> nearest;
	nearest.reserve(entries.size());
	for (const auto& entry : entries) {
		if (entry.facing > 0.0f) {
			nearest.push_back(entry);
		}
	}
	std::sort(nearest.begin(), nearest.end(), [](const Entry& a, const Entry& b) { return a.distance < b.distance; });
	for (size_t i = 0; i < std::min<size_t>(nearest.size(), 10); ++i) {
		const auto& entry = nearest[i];
		logger::info("[SceneDiag] near[{}] d={:.0f} r={:.0f} facing={:.0f} c=({:.0f},{:.0f},{:.0f}) members={} owner={}",
			i, entry.distance, entry.radius, entry.facing, entry.center.x, entry.center.y, entry.center.z, entry.members, entry.owner);
	}
}
