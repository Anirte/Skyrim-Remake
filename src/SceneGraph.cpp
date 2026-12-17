#include "SceneGraph.h"
#include "Utils/DredMarkers.h"
#include "Weather/LocalState.h"
#include "Light/KynarethWindow.h"

#include "Scene.h"
#include "Core/ClusterManager.h"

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
#include "Core/Material/Skyrim/LightingMaterial.h"  // [remake] TreeDiag: read LightingMaterialData
#include "Core/BLASInstanceCluster.h"
#include "Core/ParallelTriShapeWalker.h"
#include "Pass/Raytracing/PathTracing.h"  // [remake] TreeSteady: ProbeArmed trigger
#include "Core/Mesh/BaseMesh.h"  // [remake] TreeSteady: GeometryEntry
#include "Remake/Terrain/HeightfieldClipmap.h"  // [remake][E4] CPU terrain occlusion for far clusters

#include <algorithm>
#include <atomic>
#include <cassert>
#include <bit>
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

void SceneGraph::CaptureWindowScene()
{
#if defined(SKYRIM)
	if (!m_WindowRegion || m_WindowFrames < 60 || m_WindowFrames % 60 != 0)
		return;
	auto& snapshot = m_WindowScenes[m_WindowRegion - 1];
	if (!snapshot.shapes.empty())
		return;
	const bool inside = m_WindowRegion == KynarethWindow::Temple;
	const auto center = KynarethWindow::Center(m_WindowRegion);
	const auto mapping = KynarethWindow::ToOther(m_WindowRegion);

	// [remake][SkyPortal][diag] One-shot dump of every architectural mesh around the portal centre,
	// so the exact window sub-shapes are known before the glass flag is pinned to mesh names.
	{
		static bool s_diagDone[2] = { false, false };
		const size_t diagSlot = inside ? 0u : 1u;
		if (!s_diagDone[diagSlot]) {
			s_diagDone[diagSlot] = true;
			for (auto* mesh : m_CurrentVisible) {
				if (!mesh || mesh->GetType() != BaseMesh::Type::Default || IsWindowCopy(mesh->GetTriShape()))
					continue;
				auto* shape = mesh->GetTriShape();
				const std::string_view name(shape->name.c_str() ? shape->name.c_str() : "");
				if (!name.starts_with("WRTempIntStr01") && !name.starts_with("WRTempleOfK01") &&
					!name.starts_with("L2_TempleParts"))
					continue;
				const auto& bound = mesh->GetWorldBound();
				const auto delta = bound.center - center;
				if (delta.Length() > 600.f + bound.radius)
					continue;
				const auto material = mesh->GetMaterial();
				const auto* materialData = material ? material->GetData() : nullptr;
				logger::info("[SkyPortal][diag] side={} name='{}' c=({:.1f},{:.1f},{:.1f}) r={:.1f} type={} feature={}",
					m_WindowRegion, name, bound.center.x, bound.center.y, bound.center.z, bound.radius,
					materialData ? materialData->Type : 0xFFFF, materialData ? materialData->Feature : 0xFFFF);
			}
		}
	}
	std::vector<BaseMesh*> candidates;
	bool hasWindow = false;
	for (auto* mesh : m_CurrentVisible) {
		if (!mesh || mesh->GetType() != BaseMesh::Type::Default || IsWindowCopy(mesh->GetTriShape()))
			continue;
		const std::string_view name(mesh->GetTriShape()->name.c_str() ? mesh->GetTriShape()->name.c_str() : "");
		// Architectural statics only. Never clone actors, animated objects or controllers.
		if (!name.starts_with("WR") && !name.starts_with("Whiterun") && !name.starts_with("L2_TempleParts"))
			continue;
		const auto& bound = mesh->GetWorldBound();
		const auto delta = bound.center - center;
		if (delta.Length() > (inside ? 2200.f : 4200.f) + bound.radius)
			continue;
		if (inside) {
			hasWindow |= name.starts_with("WRTempIntStr01:7") && delta.Length() < 150.f;
		} else {
			hasWindow |= name.starts_with("WRTempleOfK01:");
			if (name.starts_with("WRTempleOfK01:") || name.starts_with("L2_TempleParts"))
				continue; // The local frame already supplies the aperture.
			if ((delta.y - delta.x) * 0.707107f + bound.radius < 0.f)
				continue;
		}
		candidates.push_back(mesh);
	}
	if (!hasWindow || candidates.size() < 8)
		return;
	std::sort(candidates.begin(), candidates.end(), [&](BaseMesh* a, BaseMesh* b) {
		return (a->GetWorldBound().center - center).Length() < (b->GetWorldBound().center - center).Length();
	});
	for (auto* mesh : candidates) {
		if (snapshot.shapes.size() >= 640) break;
		auto* source = mesh->GetTriShape();
		RE::NiPointer<RE::NiObject> copy{ source->Clone() };
		if (!copy || copy.get() == source) continue;
		auto* shape = static_cast<RE::BSTriShape*>(copy.get());
		if (!Util::Adapter::GetGeometryRuntimeData(shape).rendererData) continue;
		shape->world = mapping * mesh->GetWorld();
		shape->worldBound = mesh->GetWorldBound();
		shape->worldBound.center = mapping * shape->worldBound.center;
		snapshot.shapes.emplace_back(shape);
		m_WindowCopies.insert(shape);
	}
	for (std::uint32_t i = 0; i < m_NumWrittenLights; ++i) {
		LightData light = m_LightData[i];
		if (!(light.Flags & LightFlags::Active) || (light.Flags & (LightFlags::Remote | LightFlags::SkyPortal)) || m_LightFillFlags[i])
			continue;
		const RE::NiPoint3 pos(light.Position.x, light.Position.y, light.Position.z);
		if ((pos - center).Length() > 2000.f) continue;
		light.Position = Util::Math::Float3(mapping * pos);
		light.Direction = Util::Math::Float3(mapping.rotate * RE::NiPoint3(light.Direction.x, light.Direction.y, light.Direction.z));
		light.Flags |= LightFlags::Remote;
		snapshot.lights.push_back(light);
	}
	logger::info("[SkyPortal] captured side={} shapes={} lights={}", m_WindowRegion, snapshot.shapes.size(), snapshot.lights.size());
#endif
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
	m_LightFillFlags.fill(0);
	m_PortalCount = 0;

	// Geometric centre of the cell's lights: window portals aim at it (and slightly down) so they
	// light the hall instead of washing the columns standing right next to them.
	float3 cellLightCentroid = float3(0.0f, 0.0f, 0.0f);
	std::uint32_t cellLightCount = 0;
	{
		float3 sum = float3(0.0f, 0.0f, 0.0f);
		std::uint32_t count = 0;
		for (const auto& [bsLight, light] : m_Lights) {
			const auto* niLight = bsLight->light.get();
			if (!niLight) {
				continue;
			}
			const float3 position = Util::Math::Float3(niLight->world.translate);
			sum.x += position.x;
			sum.y += position.y;
			sum.z += position.z;
			++count;
		}
		if (count >= 2) {
			const float inv = 1.0f / static_cast<float>(count);
			cellLightCentroid = float3(sum.x * inv, sum.y * inv, sum.z * inv);
			cellLightCount = count;
		}
	}

	// --- Solar window model -------------------------------------------------------------
	// Sun direction in world space from the game hour, then rotated into the cell's local frame by
	// NorthRotation. Window portals aim along this direction so the lit side tracks the real sun.
	const float pi = std::numbers::pi_v<float>;

	float sunHour = 12.0f;
	RE::Moon* masserMoon = nullptr;
	RE::Moon* secundaMoon = nullptr;
	RE::TESWeather* currentWeather = nullptr;
	if (auto* sky = RE::Sky::GetSingleton()) {
		sunHour = sky->currentGameHour;
		masserMoon = sky->masser;
		secundaMoon = sky->secunda;
		currentWeather = sky->currentWeather;
	}

	// --- Season: Skyrim is ~58 deg N, so sunrise/sunset and the noon elevation follow the solar
	// declination instead of a fixed summer arc (14 deg winter .. 57 deg summer at noon).
	float month = 7.0f;
	float day = 17.0f;
	if (auto* calendar = RE::Calendar::GetSingleton()) {
		month = static_cast<float>(calendar->GetMonth());
		day = calendar->GetDay();
	}
	const float doy = month * 30.4f + day;
	const float decl = 0.4091f * std::sin(2.0f * pi * (doy - 80.0f) / 365.0f);
	const float lat = 1.012f;
	const float maxElev = std::clamp(pi * 0.5f - std::abs(lat - decl), 0.24f, 1.00f);
	const float cosH0 = std::clamp(-std::tan(lat) * std::tan(decl), -0.78f, 0.78f);
	const float halfDay = (std::acos(cosH0) * 180.0f / pi) / 15.0f;
	const float sunrise = 12.5f - halfDay;
	const float sunset = 12.5f + halfDay;
	const float dayLength = std::max(sunset - sunrise, 1.0f);
	const float dayFrac = (sunHour - sunrise) / dayLength;
	const bool isDay = dayFrac > 0.0f && dayFrac < 1.0f;

	// Weather: clear skies keep the full solar beam, clouds/rain/snow diffuse and dim it.
	float clearFactor = 1.0f;
	if (currentWeather) {
		const auto& weatherFlags = currentWeather->data.flags;
		if (weatherFlags.any(RE::TESWeather::WeatherDataFlag::kRainy) ||
			weatherFlags.any(RE::TESWeather::WeatherDataFlag::kSnow)) {
			clearFactor = 0.30f;
		} else if (weatherFlags.any(RE::TESWeather::WeatherDataFlag::kCloudy)) {
			clearFactor = 0.55f;
		}
	}

	// [remake] Keep the direct beam consistent with the last published cloud cover.
	const float sunThroughClouds=RemakeWeather::sunlight.load();
	if (sunThroughClouds>=0 && currentWeather && currentWeather->data.flags.any(
		RE::TESWeather::WeatherDataFlag::kRainy,RE::TESWeather::WeatherDataFlag::kSnow))
		clearFactor=sunThroughClouds;
	float3 worldSunDir = float3(0.0f, 0.0f, 1.0f);
	if (isDay) {
		const float sunElevation = std::sin(dayFrac * pi) * maxElev;
		worldSunDir = float3(
			std::cos(dayFrac * pi) * std::cos(sunElevation),
			-std::sin(dayFrac * pi) * std::cos(sunElevation),
			std::sin(sunElevation));
	}

	float northRot = currentCell ? currentCell->GetNorthRotation() : 0.0f;
	// Some cells store the rotation in degrees; normalise to radians.
	if (std::abs(northRot) > 6.5f) {
		northRot = northRot * std::numbers::pi_v<float> / 180.0f;
	}
	const float northCos = std::cos(northRot);
	const float northSin = std::sin(northRot);
	auto toInterior = [northCos, northSin](const float3& a_worldDir) {
		return float3(
			a_worldDir.x * northCos - a_worldDir.y * northSin,
			a_worldDir.x * northSin + a_worldDir.y * northCos,
			a_worldDir.z);
	};
	const float3 sunDirInterior = toInterior(worldSunDir);
	// Continue the sky below the horizon without enabling exterior misses indoors.
	const float nightHours = std::max(24.0f - dayLength, 1.0f);
	const float nightT = std::fmod(sunHour - sunset + 24.0f, 24.0f) / nightHours;
	const float depression = 0.65f * std::sin(pi * nightT);
	m_PortalSun = isDay ? sunDirInterior : toInterior(float3(
		-std::cos(pi * nightT) * std::cos(depression),
		std::sin(pi * nightT) * std::cos(depression), -std::sin(depression)));

	// --- Two moons -----------------------------------------------------------------------
	// CommonLibSSE-NG exposes Sky::masser / Sky::secunda but no Moon::currentPhase member, so the
	// phase is derived from the calendar day and the moon's 24 day cycle (0 = full, 4 = new).
	auto moonPhaseFactor = [](RE::Moon* a_moon, float a_dayOffset) {
		if (!a_moon) {
			return 0.75f;
		}
		const auto* calendar = RE::Calendar::GetSingleton();
		if (!calendar) {
			return 0.75f;
		}
		const float days = calendar->GetDaysPassed() + a_dayOffset;
		int phase = static_cast<int>(std::fmod(std::max(days, 0.0f), 24.0f) / 3.0f) % 8;
		if (phase < 0) {
			phase += 8;
		}
		static constexpr float kPhaseFactor[8] = { 1.00f, 0.78f, 0.48f, 0.22f, 0.00f, 0.22f, 0.48f, 0.78f };
		return kPhaseFactor[phase];
	};

	const float masserPhaseFactor = moonPhaseFactor(masserMoon, 0.0f);
	const float secundaPhaseFactor = moonPhaseFactor(secundaMoon, 9.0f);

	// Night arc 19:00 -> 06:00. Masser runs east -> south -> west; Secunda is offset by ~105 deg so
	// at 23:30 the two moons light different walls of the temple and mix in the middle of the hall.
	const float nightHour = (sunHour >= 19.0f) ? (sunHour - 19.0f) : (sunHour + 5.0f);
	const float nightFrac = std::clamp(nightHour / 11.0f, 0.0f, 1.0f);
	const float azM = nightFrac * pi;
	const float elevM = std::sin(nightFrac * pi) * 0.78f;
	const float3 worldMasserDir = float3(std::cos(azM) * std::cos(elevM), -std::sin(azM) * std::cos(elevM), std::sin(elevM));

	const float azS = azM - 1.8326f;
	const float elevS = std::sin(std::clamp(nightFrac * 0.9f + 0.1f, 0.0f, 1.0f) * pi) * 0.62f;
	const float3 worldSecundaDir = float3(std::cos(azS) * std::cos(elevS), -std::sin(azS) * std::cos(elevS), std::sin(elevS));

	const float3 masserDirInterior = toInterior(worldMasserDir);
	const float3 secundaDirInterior = toInterior(worldSecundaDir);

	// Hard budget for synthetic candle clusters per cell.
	constexpr std::size_t kMaxSyntheticCandles = 32;

	int solarWindowCount = 0;
	int masserOnlyCount = 0;
	int secundaOnlyCount = 0;
	int bothMoonCount = 0;
	int shadowWindowCount = 0;

	// --- Synthetic candle lights -----------------------------------------------------------
	// Vanilla candles/sconces are often just a mesh plus flame particles, with no TESObjectLIGH, so
	// the path tracer would never light the altar around them. Scan the cell once and remember the
	// clusters; they are packed after the real lights so they can be skipped where real ones exist.
	if (currentCell && (!m_SyntheticCandlesScanned || m_SyntheticCandleCellFormID != cellFormID)) {
		m_SyntheticCandleLights.clear();
		m_SyntheticCandleCellFormID = cellFormID;
		m_SyntheticCandlesScanned = true;

		auto toLower = [](std::string a_text) {
			for (char& c : a_text) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return a_text;
		};

		std::uint32_t refsScanned = 0;
		std::uint32_t candleRefs = 0;
		currentCell->ForEachReference([&](RE::TESObjectREFR* refr) {
			if (!refr || refr->IsDisabled()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto* base = refr->GetBaseObject();
			if (!base) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto formType = base->GetFormType();
			if (formType == RE::FormType::Light || formType == RE::FormType::ActorCharacter) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* ni3D = refr->Get3D();
			if (!ni3D) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			++refsScanned;

			const char* editorID = base->GetFormEditorID();
			std::string identity = toLower(editorID ? editorID : "");
			if (auto* model = base->As<RE::TESModelTextureSwap>()) {
				if (const char* path = model->GetModel()) {
					identity += " ";
					identity += toLower(path);
				}
			} else if (auto* simpleModel = base->As<RE::TESModel>()) {
				if (const char* path = simpleModel->GetModel()) {
					identity += " ";
					identity += toLower(path);
				}
			}

			const bool looksCandle = identity.find("candle") != std::string::npos ||
				identity.find("candelabra") != std::string::npos ||
				identity.find("chandelier") != std::string::npos ||
				identity.find("sconce") != std::string::npos;
			if (!looksCandle) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const bool looksUnlit = identity.find("off") != std::string::npos ||
				identity.find("unlit") != std::string::npos ||
				identity.find("extinguished") != std::string::npos ||
				identity.find("burnt") != std::string::npos ||
				identity.find("empty") != std::string::npos; // [remake] empty sconces/candlesticks are unlit
			if (looksUnlit) {
				return RE::BSContainer::ForEachResult::kContinue;
			}

			// Flame position: a child node named flame/fire/mps/addon if the mesh has one, otherwise
			// the top of the bounding sphere (keeps the light above the candle, never inside the altar).
			// Collect EVERY flame node under this reference (depth 4): a candelabra or an enchanting
			// table can hold many separate flames, and a candle can be baked into an altar mesh.
			eastl::vector<RE::NiPoint3> flamePoints;
			std::function<void(RE::NiAVObject*, int)> collectFlames = [&](RE::NiAVObject* a_object, int a_depth) {
				if (!a_object || a_depth > 4 || flamePoints.size() >= 64) {
					return;
				}
				if (Util::Adapter::IsNiAVObjectHidden(a_object)) {
					return; // [remake] skip hidden/extinguished flame nodes
				}
				const char* name = a_object->name.c_str();
				if (name) {
					const std::string nodeName = toLower(name);
					// [remake] real flame/particle nodes only ("candle" still matches empty
					// candlesticks); vanilla candles attach their flame via AddOnNode, and the
					// hidden-node guard above filters the extinguished ones.
					if (nodeName.find("flame") != std::string::npos ||
						nodeName.find("fire") != std::string::npos || nodeName.find("mps") != std::string::npos ||
						nodeName.find("addon") != std::string::npos) {
						flamePoints.push_back(a_object->world.translate);
					}
				}
				if (auto* node = a_object->AsNode()) {
					for (auto& child : node->GetChildren()) {
						collectFlames(child.get(), a_depth + 1);
					}
				}
			};
			collectFlames(ni3D, 0);

			// [remake] do not fabricate candle lights on empty/unlit sconces without real flame nodes
			if (flamePoints.empty()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}

			++candleRefs;

			// Cluster with a 28 unit radius (~40 cm): single sconces stay separate, a triple candle
			// becomes one source, a dense row on the enchanting table becomes two.
			constexpr float kClusterRadius = 28.0f;
			for (const auto& flame : flamePoints) {
				bool merged = false;
				for (auto& cluster : m_SyntheticCandleLights) {
					const float dx = cluster.x - flame.x;
					const float dy = cluster.y - flame.y;
					const float dz = cluster.z - flame.z;
					if (dx * dx + dy * dy + dz * dz <= kClusterRadius * kClusterRadius) {
						const float n = static_cast<float>(cluster.candleCount);
						cluster.x = (cluster.x * n + flame.x) / (n + 1.0f);
						cluster.y = (cluster.y * n + flame.y) / (n + 1.0f);
						cluster.minX = std::min(cluster.minX, flame.x);
						cluster.minY = std::min(cluster.minY, flame.y);
						cluster.minZ = std::min(cluster.minZ, flame.z);
						cluster.maxX = std::max(cluster.maxX, flame.x);
						cluster.maxY = std::max(cluster.maxY, flame.y);
						cluster.maxZ = std::max(cluster.maxZ, flame.z);
						++cluster.candleCount;
						merged = true;
						break;
					}
				}
				if (merged || m_SyntheticCandleLights.size() >= kMaxSyntheticCandles) {
					continue;
				}

				SyntheticCandleCluster cluster{};
				cluster.x = flame.x;
				cluster.y = flame.y;
				cluster.z = flame.z;
				cluster.minX = cluster.maxX = flame.x;
				cluster.minY = cluster.maxY = flame.y;
				cluster.minZ = cluster.maxZ = flame.z;
				cluster.candleCount = 1;
				cluster.editorID = editorID ? editorID : "";
				cluster.model = identity;
				m_SyntheticCandleLights.push_back(std::move(cluster));
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});

		for (auto& cluster : m_SyntheticCandleLights) {
			const float dx = cluster.maxX - cluster.minX;
			const float dy = cluster.maxY - cluster.minY;
			const float dz = cluster.maxZ - cluster.minZ;
			cluster.spreadUnits = std::sqrt(dx * dx + dy * dy + dz * dz);
			// Light sits above the TALLEST wick so the highest candle never shadows the others.
			cluster.z = cluster.maxZ + 4.0f;
		}

		logger::info("[CandleLights] cell=0x{:08X} refs={} candleRefs={} clusters={}",
			cellFormID, refsScanned, candleRefs, m_SyntheticCandleLights.size());
		for (const auto& cluster : m_SyntheticCandleLights) {
			const float emitterMeters = std::clamp(0.03f + 0.5f * (cluster.spreadUnits / 70.0f), 0.03f, 0.14f);
			logger::info("[CandleLights]   cluster ({:.1f}, {:.1f}, z={:.1f}) candles={} spread={:.1f} emitter={:.3f} m id='{}'",
				cluster.x, cluster.y, cluster.z, cluster.candleCount, cluster.spreadUnits, emitterMeters,
				cluster.editorID.c_str());
		}
	}

	float3 firstPortalInputColor = float3(-1.0f, -1.0f, -1.0f);
	float3 firstLargeInputColor = float3(-1.0f, -1.0f, -1.0f);

	// Diagnostic: log the sun frame once per cell/hour change so the orientation can be verified.
	{
		static std::uint32_t lastSolarCell = 0;
		static float lastSolarHour = -100.0f;
		if (lastSolarCell != cellFormID || std::abs(lastSolarHour - sunHour) >= 0.25f) {
			lastSolarCell = cellFormID;
			lastSolarHour = sunHour;
			logger::info(
				"[SolarWindows] cell=0x{:08X} hour={:.2f} month={:.0f} day={:.0f} maxElev={:.1f} deg "
				"sunrise={:.2f} sunset={:.2f} clear={:.2f} northRot={:.4f} rad ({:.1f} deg) day={} "
				"worldSunDir=({:.3f},{:.3f},{:.3f}) sunDirInterior=({:.3f},{:.3f},{:.3f})",
				cellFormID, sunHour, month, day, maxElev * 180.0f / std::numbers::pi_v<float>,
				sunrise, sunset, clearFactor,
				northRot, northRot * 180.0f / std::numbers::pi_v<float>, isDay ? 1 : 0,
				worldSunDir.x, worldSunDir.y, worldSunDir.z,
				sunDirInterior.x, sunDirInterior.y, sunDirInterior.z);
		}
	}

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

		// Classify the light first so physical emitter profiles can be applied consistently.
		LightClassifyInput classifyInput;
		LightVerdict verdict;
		if (ligh) {
			const char* editorID = LightUtil::GetEditorID(ligh);
			const char* model = ligh->GetModel();

			classifyInput.editorID = editorID ? editorID : "";
			classifyInput.model = model ? model : "";
			classifyInput.lightFlags = ligh->data.flags.underlying();
			classifyInput.radius = static_cast<std::int32_t>(ligh->data.radius);
			classifyInput.fade = ligh->fade;
			classifyInput.rgb[0] = ligh->data.color.red;
			classifyInput.rgb[1] = ligh->data.color.green;
			classifyInput.rgb[2] = ligh->data.color.blue;
			classifyInput.dynamicForm = ligh->IsDynamicForm();
			classifyInput.hasEnableParent = refr && refr->extraList.GetByType<RE::ExtraEnableStateParent>() != nullptr;

			verdict = ClassifyLight(classifyInput);
		}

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

			// [remake] Guard the division: zero-radius lights (engine placeholders, disabled
			// references) produced InvRadius = inf and NaN-ed every light evaluation.
			if (runtimeData.radius > 1e-4f)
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
			} else if (shadersAbsent) {
				// No Community Shaders: drop known vanilla ambient/bounce fills (e.g. DefaultGreen01NS)
				// so they cannot tint path-traced interiors, and apply physical ISL profiles to real emitters.
				// [remake] Respect lights_filter 0: when fake-light filtering is disabled every
				// classified light is kept, so the shadersAbsent branch must not drop it.
				if (!verdict.keep && dev.filterFakeLights) {
					light.m_Active = false;
				} else {
					const PhysicalLightProfile profile = GetPhysicalLightProfile(classifyInput, verdict);
					if (std::strcmp(profile.name, "portal-window") == 0 || std::strcmp(profile.name, "large-interior") == 0) {
						m_LightFillFlags[numLights] = 1;
					}

					lightData.Flags |= LightFlags::ISL;
					// For ISL the physical falloff is 1/(d^2 + SizeBias), so Radius is only a soft
					// culling cutoff and must not choke a big source in mid-air. Native radius x2,
					// floored by the profile, capped at 1600 game units.
					const float physicalRadius = std::clamp(
						std::max(runtimeData.radius * 2.0f, profile.minRadiusUnits),
						profile.minRadiusUnits, 1600.0f);
					lightData.Radius = physicalRadius;
					lightData.InvRadius = 1.0f / physicalRadius;
					lightData.Fade *= 4.0f * profile.fadeScale;
					lightData.FadeZone = 4.0f * lightData.InvRadius;
					lightData.SizeBias = ISLCommon::ScaledUnitsSq * profile.emitterSizeMeters * profile.emitterSizeMeters * 0.5f;

					if (std::strcmp(profile.name, "portal-window") == 0 && !isSpotLight) {
						// Window portals follow the real sun: the window whose outward normal faces the sun
						// becomes a warm, tight, strong beam along the sun direction; windows on the shaded
						// side only receive a dim cool skylight and never blow out the near columns.
						if (firstPortalInputColor.x < 0.0f) {
							firstPortalInputColor = float3(lightData.Color.x, lightData.Color.y, lightData.Color.z);
						}
						const float ox = lightData.Position.x - cellLightCentroid.x;
						const float oy = lightData.Position.y - cellLightCentroid.y;
						const float horizontal = std::sqrt(ox * ox + oy * oy);
						const float3 outward = (cellLightCount >= 2 && horizontal >= 64.0f)
							? float3(ox / horizontal, oy / horizontal, 0.0f)
							: float3(0.0f, 0.0f, 1.0f);

						if (currentCell && currentCell->IsInteriorCell() && Scene::GetSingleton()->m_Settings.GeneralSettings.RemakePipeline) {
							lightData.Flags |= LightFlags::SkyPortal;
							lightData.Pad = outward.z > 0.5f ? 4.0f : std::atan2(outward.y, outward.x);
						}

						const float sunAlign = isDay
							? std::clamp(outward.x * sunDirInterior.x + outward.y * sunDirInterior.y + outward.z * sunDirInterior.z, 0.0f, 1.0f)
							: 0.0f;

						// Lunar contribution of this window (night only).
						const float masserAlign = (!isDay && masserDirInterior.z > 0.05f)
							? std::clamp(outward.x * masserDirInterior.x + outward.y * masserDirInterior.y + outward.z * masserDirInterior.z, 0.0f, 1.0f)
							: 0.0f;
						const float secundaAlign = (!isDay && secundaDirInterior.z > 0.05f)
							? std::clamp(outward.x * secundaDirInterior.x + outward.y * secundaDirInterior.y + outward.z * secundaDirInterior.z, 0.0f, 1.0f)
							: 0.0f;
						const float masserContrib = (masserAlign > 0.25f) ? (masserAlign * masserPhaseFactor * 1.54f) : 0.0f;
						const float secundaContrib = (secundaAlign > 0.25f) ? (secundaAlign * secundaPhaseFactor * 1.00f) : 0.0f;
						const float totalLunar = masserContrib + secundaContrib;

						float powerMult = 1.0f;
						float3 tint = float3(1.0f, 1.0f, 1.0f);
						float windowRadius = 420.0f;

						if (isDay && sunAlign > 0.28f) {
							++solarWindowCount;

							// Focused sun shaft: tight cone so the floor, columns and water get visible spots.
							const float3 beam = float3(-sunDirInterior.x, -sunDirInterior.y, std::min(-sunDirInterior.z, -0.45f));
							lightData.Direction = Util::Math::Normalize(beam);

							lightData.CosOuterAngle = 0.45f + (0.72f - 0.45f) * sunAlign;
							lightData.CosInnerAngle = 0.75f + (0.92f - 0.75f) * sunAlign;

							powerMult = 1.2f + 3.2f * sunAlign;
							windowRadius = std::clamp(std::max(runtimeData.radius * 3.0f, 750.0f), 750.0f, 1400.0f);

							// Colour temperature from the solar elevation (air mass) and the weather.
							const float sinElev = std::clamp(sunDirInterior.z, 0.0f, 1.0f);
							const float3 lowSunTint(1.22f, 0.96f, 0.70f);    // ~3200 K
							const float3 highSunTint(1.02f, 1.00f, 0.96f);   // ~5800 K
							const float3 overcastTint(0.90f, 0.96f, 1.08f);
							float3 solarTint = float3(
								lowSunTint.x + (highSunTint.x - lowSunTint.x) * std::clamp((sinElev - 0.12f) / 0.58f, 0.0f, 1.0f),
								lowSunTint.y + (highSunTint.y - lowSunTint.y) * std::clamp((sinElev - 0.12f) / 0.58f, 0.0f, 1.0f),
								lowSunTint.z + (highSunTint.z - lowSunTint.z) * std::clamp((sinElev - 0.12f) / 0.58f, 0.0f, 1.0f));
							tint = float3(
								overcastTint.x + (solarTint.x - overcastTint.x) * clearFactor,
								overcastTint.y + (solarTint.y - overcastTint.y) * clearFactor,
								overcastTint.z + (solarTint.z - overcastTint.z) * clearFactor);

							// Overcast: wider, dimmer beam.
							lightData.CosOuterAngle = 0.18f + (lightData.CosOuterAngle - 0.18f) * clearFactor;
							lightData.CosInnerAngle = 0.65f + (lightData.CosInnerAngle - 0.65f) * clearFactor;
							powerMult *= (0.65f + 0.35f * clearFactor);
						} else if (!isDay && totalLunar > 0.15f) {
							// Moon-lit window: beam along the (weighted) moon direction, guaranteed downward.
							++solarWindowCount;
							if (masserContrib > 0.0f && secundaContrib > 0.0f) {
								++bothMoonCount;
							} else if (masserContrib > 0.0f) {
								++masserOnlyCount;
							} else {
								++secundaOnlyCount;
							}

							const float wx = -masserDirInterior.x * masserContrib + -secundaDirInterior.x * secundaContrib;
							const float wy = -masserDirInterior.y * masserContrib + -secundaDirInterior.y * secundaContrib;
							const float wz = -masserDirInterior.z * masserContrib + -secundaDirInterior.z * secundaContrib;
							const float3 lunarBeam = float3(wx / totalLunar, wy / totalLunar, std::min(wz / totalLunar, -0.45f));
							lightData.Direction = Util::Math::Normalize(lunarBeam);

							const float alignNorm = std::clamp(totalLunar / 1.3f, 0.0f, 1.0f);
							lightData.CosOuterAngle = 0.32f + (0.62f - 0.32f) * alignNorm;
							lightData.CosInnerAngle = 0.68f + (0.86f - 0.68f) * alignNorm;

							// The engine already hands us a strongly blue night colour, so a tint multiply
							// can never bring the rusty Masser back: build a luminance-normalised moon
							// colour and only keep 15% of the original to retain some natural variation.
							const float baseLuma = std::max(
								0.2126f * lightData.Color.x + 0.7152f * lightData.Color.y + 0.0722f * lightData.Color.z, 0.32f);
							// Physically derived disc albedo x solar spectrum x 40 deg atmosphere, then
							// mesopic (Purkinje) night vision; normalised to luma 1.
							const float3 masserColor(1.30f, 0.92f, 0.88f);
							const float3 secundaColor(0.959f, 1.013f, 0.991f);
							const float3 pureLunar = float3(
								(masserColor.x * masserContrib + secundaColor.x * secundaContrib) / totalLunar,
								(masserColor.y * masserContrib + secundaColor.y * secundaContrib) / totalLunar,
								(masserColor.z * masserContrib + secundaColor.z * secundaContrib) / totalLunar);

							lightData.Color = half3(
								std::clamp((pureLunar.x * baseLuma) * 0.85f + static_cast<float>(lightData.Color.x) * 0.15f, 0.0f, 1.0f),
								std::clamp((pureLunar.y * baseLuma) * 0.85f + static_cast<float>(lightData.Color.y) * 0.15f, 0.0f, 1.0f),
								std::clamp((pureLunar.z * baseLuma) * 0.85f + static_cast<float>(lightData.Color.z) * 0.15f, 0.0f, 1.0f));
							tint = float3(1.0f, 1.0f, 1.0f);  // already applied above

							powerMult = 0.65f + 1.85f * std::min(totalLunar, 1.5f);
							windowRadius = std::clamp(std::max(runtimeData.radius * 3.0f, 800.0f), 800.0f, 1200.0f);
						} else {
							// Shaded side (day: sky light) or unlit side (night: stars only).
							if (!isDay) {
								++shadowWindowCount;
							}
							const float3 inward = float3(-outward.x * 0.35f, -outward.y * 0.35f, -0.94f);
							lightData.Direction = Util::Math::Normalize(inward);
							lightData.CosOuterAngle = 0.15f;
							lightData.CosInnerAngle = 0.65f;
							powerMult = isDay ? 0.50f : 0.18f;
							windowRadius = isDay ? 420.0f : 380.0f;
							if (isDay) {
								tint = float3(0.76f, 0.90f, 1.22f);
							} else {
								// Stars only: luminance-normalised cool colour, again keeping 30% of the input.
								const float baseLuma = std::max(
									0.2126f * lightData.Color.x + 0.7152f * lightData.Color.y + 0.0722f * lightData.Color.z, 0.25f);
								const float3 starColor(0.92f, 0.98f, 1.08f);
								lightData.Color = half3(
									std::clamp((starColor.x * baseLuma) * 0.70f + static_cast<float>(lightData.Color.x) * 0.30f, 0.0f, 1.0f),
									std::clamp((starColor.y * baseLuma) * 0.70f + static_cast<float>(lightData.Color.y) * 0.30f, 0.0f, 1.0f),
									std::clamp((starColor.z * baseLuma) * 0.70f + static_cast<float>(lightData.Color.z) * 0.30f, 0.0f, 1.0f));
								tint = float3(1.0f, 1.0f, 1.0f);
							}
						}

						lightData.Type = LightType::Spot;
						lightData.Radius = windowRadius;
						lightData.InvRadius = 1.0f / windowRadius;
						lightData.FadeZone = 4.0f * lightData.InvRadius;
						lightData.Fade *= powerMult;
						lightData.Color = half3(
							std::clamp(static_cast<float>(lightData.Color.x) * tint.x, 0.0f, 1.0f),
							std::clamp(static_cast<float>(lightData.Color.y) * tint.y, 0.0f, 1.0f),
							std::clamp(static_cast<float>(lightData.Color.z) * tint.z, 0.0f, 1.0f));
					} else {
						if (firstLargeInputColor.x < 0.0f && std::strcmp(profile.name, "large-interior") == 0) {
							firstLargeInputColor = float3(lightData.Color.x, lightData.Color.y, lightData.Color.z);
						}
						// Physical power scaling: bigger native radius = bigger bulb/flame = more light.
						const float radiusPowerScale = std::clamp(
							std::pow(std::max(static_cast<float>(runtimeData.radius), 64.0f) / 256.0f, 1.5f), 0.5f, 3.0f);
						lightData.Fade *= radiusPowerScale;

						// At night the big interior fill would wash the moon light out and paint the basin
						// blue, so dim it and pull its colour towards neutral.
						if (!isDay && std::strcmp(profile.name, "large-interior") == 0) {
							lightData.Fade *= 0.25f;
							const float luma = std::max(
								0.2126f * lightData.Color.x + 0.7152f * lightData.Color.y + 0.0722f * lightData.Color.z, 0.42f);
							lightData.Color = half3(
								std::clamp(static_cast<float>(lightData.Color.x) * 0.40f + luma * 0.60f, 0.0f, 1.0f),
								std::clamp(static_cast<float>(lightData.Color.y) * 0.40f + luma * 0.60f, 0.0f, 1.0f),
								std::clamp(static_cast<float>(lightData.Color.z) * 0.40f + luma * 0.60f, 0.0f, 1.0f));
						}
					}
				}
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


		if (!verdict.keep) {
			++stats.wouldFilter;
			if (dev.filterFakeLights) {
				// Fake ambient/bounce fills are replaced by the path tracer's own GI.
				light.m_Active = false;
				m_LightData[numLights].Flags &= ~LightFlags::Active;
			}
		}
		if (light.m_Active && (m_LightData[numLights].Flags & LightFlags::SkyPortal))
			++m_PortalCount;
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
			break;
		}
	}

	{
		static int lastSolarWindowCount = -1;
		static int lastMasserOnly = -1;
		static int lastSecundaOnly = -1;
		static int lastBothMoons = -1;
		static int lastShadow = -1;
		const bool countChanged = lastSolarWindowCount != solarWindowCount || lastMasserOnly != masserOnlyCount ||
			lastSecundaOnly != secundaOnlyCount || lastBothMoons != bothMoonCount || lastShadow != shadowWindowCount;
		if (countChanged) {
			lastSolarWindowCount = solarWindowCount;
			lastMasserOnly = masserOnlyCount;
			lastSecundaOnly = secundaOnlyCount;
			lastBothMoons = bothMoonCount;
			lastShadow = shadowWindowCount;
			if (isDay) {
				logger::info("[SolarWindows] hour={:.2f} solar-side windows: {}", sunHour, solarWindowCount);
			} else {
				logger::info(
					"[SolarWindows] hour={:.2f} night phases masser={:.2f} secunda={:.2f} "
					"masserDirInterior=({:.3f},{:.3f},{:.3f}) secundaDirInterior=({:.3f},{:.3f},{:.3f}) "
					"masserOnly={} secundaOnly={} both={} shadow={} "
					"vanillaPortalRGB=({:.3f},{:.3f},{:.3f}) vanillaLargeRGB=({:.3f},{:.3f},{:.3f})",
					sunHour, masserPhaseFactor, secundaPhaseFactor,
					masserDirInterior.x, masserDirInterior.y, masserDirInterior.z,
					secundaDirInterior.x, secundaDirInterior.y, secundaDirInterior.z,
					masserOnlyCount, secundaOnlyCount, bothMoonCount, shadowWindowCount,
					firstPortalInputColor.x, firstPortalInputColor.y, firstPortalInputColor.z,
					firstLargeInputColor.x, firstLargeInputColor.y, firstLargeInputColor.z);
			}
		}
	}

	stats.truncated = 0;
	stats.trackedLights = static_cast<std::uint32_t>(m_Lights.size());

	// Synthetic candle clusters: skip any cluster that a real light already covers (Lux or vanilla
	// lamps), then pack the rest as warm point lights with the ISL falloff.
	std::uint32_t candlesEmitted = 0;
	// Only real lights take part in the duplicate check: comparing candles against candles would make
	// dense clusters (a candelabra with flames at several heights) cancel each other out.
	const std::uint32_t realLightCount = numLights;
	for (const auto& cluster : m_SyntheticCandleLights) {
		if (numLights >= Constants::LIGHTS_MAX) {
			break;
		}
		bool covered = false;
		for (std::uint32_t i = 0; i < realLightCount; ++i) {
			// Window / large-interior fills are not candles: a candle cluster next to one must survive,
			// otherwise the altar candles were dropped just because a window fill happened to be near.
			if (m_LightFillFlags[i] != 0) {
				continue;
			}
			const auto& position = m_LightData[i].Position;
			const float dx = position.x - cluster.x;
			const float dy = position.y - cluster.y;
			const float dz = position.z - cluster.z;
			if (dx * dx + dy * dy + dz * dz < 95.0f * 95.0f) {
				covered = true;
				break;
			}
		}
		if (covered) {
			continue;
		}

		auto& lightData = m_LightData[numLights];

		// Smooth, individual flicker per cluster: two non-harmonic sines plus a tiny positional sway so
		// the cast shadows breathe. NRD ReBLUR friendly because everything is continuous and slow.
		static const auto s_flickerStart = std::chrono::steady_clock::now();
		const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - s_flickerStart).count();
		const float phase = cluster.x * 0.137f + cluster.y * 0.293f + cluster.z * 0.071f;
		const float wave = 0.65f * std::sin(t * 5.2f + phase) + 0.35f * std::sin(t * 11.7f + phase * 1.7f);
		const float flickerMult = 1.0f + 0.09f * wave;

		lightData.Position = float3(
			cluster.x + 0.35f * std::sin(t * 4.3f + phase),
			cluster.y + 0.35f * std::cos(t * 5.1f + phase * 1.3f),
			cluster.z + 0.25f * std::sin(t * 7.4f + phase * 0.8f));

		const float emitterMeters = std::clamp(0.03f + 0.5f * (cluster.spreadUnits / 70.0f), 0.03f, 0.14f);
		lightData.SizeBias = ISLCommon::ScaledUnitsSq * emitterMeters * emitterMeters * 0.5f;

		const float clusterBoost = std::min(std::sqrt(static_cast<float>(cluster.candleCount)), 1.8f);
		lightData.Fade = 0.36f * clusterBoost * flickerMult;

		// Dimmer moments read a touch warmer, brighter moments a touch paler (~2300 K).
		lightData.Color = half3(1.0f, 0.64f + 0.03f * wave, 0.28f + 0.02f * wave);

		lightData.Radius = 175.0f;
		lightData.InvRadius = 1.0f / 175.0f;
		lightData.FadeZone = 4.0f / 175.0f;
		lightData.Type = LightType::Point;
		lightData.Flags = LightFlags::Active | LightFlags::ISL;
		lightData.Direction = float3(0.0f, 0.0f, 0.0f);
		lightData.CosOuterAngle = -1.0f;
		lightData.CosInnerAngle = -1.0f;
		++numLights;
		++candlesEmitted;
	}

	if (m_WindowSide) {
		for (const auto& light : m_WindowScenes[2 - m_WindowSide].lights) {
			if (numLights >= Constants::LIGHTS_MAX) break;
			m_LightData[numLights++] = light;
		}
	}
	m_NumWrittenLights = numLights;
	stats.written = numLights;
	{
		static std::uint32_t lastEmitted = 0xFFFFFFFFu;
		static std::uint32_t lastTotal = 0xFFFFFFFFu;
		if (lastEmitted != candlesEmitted || lastTotal != numLights) {
			lastEmitted = candlesEmitted;
			lastTotal = numLights;
			logger::info("[CandleLights] emitted={} / totalLights={} (clusters={})",
				candlesEmitted, numLights, m_SyntheticCandleLights.size());
		}
	}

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

#if defined(SKYRIM)
	const auto region = settings.GeneralSettings.RemakePipeline ? KynarethWindow::Region(RE::PlayerCharacter::GetSingleton()) : 0u;
	if (region != m_WindowRegion) {
		m_WindowRegion = region;
		m_WindowFrames = 0;

		// [remake] Leaving both window regions: drop the stale portal snapshots so their clones
		// and the GPU buffers behind them do not stay alive in another part of the world.
		if (region == 0 && (!m_WindowScenes[0].shapes.empty() || !m_WindowScenes[1].shapes.empty())) {
			for (auto& windowScene : m_WindowScenes) {
				windowScene.lights.clear();
				for (const auto& copy : windowScene.shapes) {
					auto it = m_Meshes.find(copy.get());
					if (it == m_Meshes.end())
						continue;
					auto* mesh = it->second.get();
					RemoveVisibleMeshReferences(mesh); // [remake]
					mesh->OnDestroy();
					if (auto* cluster = mesh->GetCluster())
						cluster->RemoveMember(mesh);
					m_PendingMeshDestroy.push_back({ eastl::move(it->second),
						Renderer::GetSingleton()->GetLastSubmittedFence(), Renderer::GetSingleton()->GetFrameIndex() });
					m_Meshes.erase(it);
				}
				windowScene.shapes.clear();
			}
			m_WindowCopies.clear();
		}
	}
	++m_WindowFrames;
	m_WindowSide = region && m_WindowFrames > 60 && !m_WindowScenes[region - 1].shapes.empty()
		&& !m_WindowScenes[2 - region].shapes.empty() ? region : 0u;
#endif
	DredMarkers::Begin(commandList, "SG::UpdateLights");
	UpdateLights(commandList);
	DredMarkers::End(commandList);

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
			RemoveVisibleMeshReferences(mesh); // [remake]
			mesh->OnDestroy();

			if (auto* cluster = mesh->GetCluster()) {
				cluster->RemoveMember(mesh);
			}

			m_PendingMeshDestroy.push_back({ eastl::move(it->second), fence,
				Renderer::GetSingleton()->GetFrameIndex() });
			m_Meshes.erase(it);
		}

		{
			// [remake] Same mutex the engine callbacks use: a group update may land while a mesh dies.
			std::scoped_lock lock(m_InstancedDataMutex);
			m_InstancedData.erase(destroyedMesh);
		}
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

	// Detached copies never enter the engine scene or its save data.
	if (m_WindowSide) {
		for (const auto& copy : m_WindowScenes[2 - m_WindowSide].shapes) {
			auto it = m_Meshes.find(copy.get());
			if (it == m_Meshes.end()) {
				m_CreateList.push_back({ copy.get(), nullptr });
			} else {
				m_UpdateList.push_back({ it->second.get(), nullptr });
				m_CurrentVisible.push_back(it->second.get());
			}
		}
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

				// [remake] TreeDiag: per-candidate logger shared with the walker. Reads the
				// runtime data again only for pines, so the hot path stays untouched.
				const bool diagTarget = g_treeDiagEnabled.load(std::memory_order_relaxed) && bsTriShape && IsTreePineDiagTarget(refr, bsTriShape);
				auto treeDiag = [&](bool passed, const char* reason) {
					if (!diagTarget || g_treeDiagCount.fetch_add(1) >= 12)
						return;

					const auto gd = Util::Adapter::GetGeometryRuntimeData(bsTriShape);
					auto* sp = gd.shaderProperty;
					const auto matType = sp ? static_cast<int>(sp->GetMaterialType()) : -1;
					int feature = -1;
					if (sp && matType == static_cast<int>(RE::BSShaderMaterial::Type::kLighting)) {
						auto* lp = reinterpret_cast<RE::BSLightingShaderProperty*>(sp);
						if (lp->material)
							feature = static_cast<int>(lp->material->GetFeature());
					}
					const bool alphaTest = gd.alphaProperty && gd.alphaProperty->GetAlphaTesting();
					const bool alphaBlend = gd.alphaProperty && Util::Adapter::GetAlphaBlending(gd.alphaProperty);
					const float threshold = alphaTest ? gd.alphaProperty->alphaThreshold / 255.0f : 0.0f;
					// [remake] TreeDiag: compare BSGeometry::vertexDesc against rendererData->vertexDesc
					const uint64_t geomFlags = static_cast<uint64_t>(gd.vertexDesc.GetFlags());
					const uint64_t rndFlags = gd.rendererData ?
						static_cast<uint64_t>(gd.rendererData->vertexDesc.GetFlags()) : 0ull;
					const uint64_t geomRaw = std::bit_cast<uint64_t>(gd.vertexDesc);
					const uint64_t rndRaw = gd.rendererData ?
						std::bit_cast<uint64_t>(gd.rendererData->vertexDesc) : 0ull;
					const uint64_t vflags = rndFlags;

					logger::info(
						"[TreeDiag] shape='{}' type={} matType={} feature={} alpha={:.3f} alphaTest={} "
						"alphaBlend={} threshold={:.4f} rawFlags=0x{:X} vflags=0x{:X} passed={} reason='{}' renderTreeLOD={} "
						"geomFlags=0x{:X} rndFlags=0x{:X} geomRaw=0x{:016X} rndRaw=0x{:016X}",
						bsTriShape->name.c_str(), static_cast<int>(bsTriShape->GetType().underlying()),
						matType, feature,
						sp ? sp->alpha : 1.0f, alphaTest ? 1 : 0, alphaBlend ? 1 : 0, threshold,
						sp ? sp->flags.underlying() : 0ull, vflags, passed ? 1 : 0,
						passed ? "" : reason, renderTreeLOD ? 1 : 0,
						geomFlags, rndFlags, geomRaw, rndRaw);
				};

				if (!bsTriShape)
					continue;

				if (!Util::Adapter::IsValidTriShape(bsTriShape, allowInstancedTriShape)) {
					treeDiag(false, "invalid trishape type");
					continue;
				}

				const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(bsTriShape);
				auto* shaderProperty = geometryData.shaderProperty;
				if (!shaderProperty) {
					treeDiag(false, "no shader property");
					continue;
				}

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

					if (waterFlags & WaterFlags::kProcedural || waterFlags & WaterFlags::kDisplacement) {
						treeDiag(false, "procedural/displacement water");
						continue;
					}
				}
#endif

				// Let base pass, we'll filter below
				if (!isBase && !isLightingShader && !validEffect && !isWaterShader) {
					treeDiag(false, "material type not supported");
					continue;
				}

				if (isBase) {
					// We're only interested in Tree LOD and Grass
					const auto shaderPropertyRTTI = shaderProperty->GetRTTI();
					const bool isDistantTree = renderTreeLOD && (shaderPropertyRTTI == Constants::rtti::BSDistantTreeShaderProperty.get());
					const bool isGrass = settings.ExperimentalSettings.RenderGrass && (shaderPropertyRTTI == Constants::rtti::BSGrassShaderProperty.get());

					if (!isDistantTree && !isGrass) {
						treeDiag(false, "base shader: tree LOD/grass disabled");
						continue;
					}
				}

				if (Util::Geometry::IsBlocklisted(bsTriShape->name.c_str())) {
					treeDiag(false, "name blocklisted");
					continue;
				}

				const bool skinned = Util::Adapter::IsSkinned(geometryData);
				if (!skinned) {
					const auto& trishapeData = Util::Adapter::GetTrishapeRuntimeData(bsTriShape);
					if (trishapeData.vertexCount == 0 || trishapeData.triangleCount == 0) {
						treeDiag(false, "empty geometry");
						continue;
					}
				}

				const auto rendererData = Util::Adapter::GetRendererData(geometryData);
				if (!rendererData) {
					treeDiag(false, "no renderer data");
					continue;
				}

				treeDiag(true, "");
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

				// [remake] TreeDiag: dump the GPU-visible state of the pine mesh after update.
				if (g_treeDiagEnabled.load(std::memory_order_relaxed) && IsTreePineDiagTarget(refr, bsTriShape) && g_treeDiagCount.fetch_add(1) < 12) {
					auto* mat = mesh->GetMaterial().get();
					const auto& pdata = mesh->GetProperties().GetData();
					logger::info(
						"[TreeDiag] created shape='{}' meshType={} meshIndex={} geomEntries={} hasOMM={} "
						"shaderFlags=0x{:X} alphaFlags=0x{:X} propsAlpha={:.3f} threshold={:.4f}",
						bsTriShape->name.c_str(), static_cast<int>(mesh->GetType()),
						mesh->GetMeshIndex(), mesh->GetGeometryEntries().size(),
						mesh->GetOmmHash() != 0 ? 1 : 0, pdata.ShaderFlags, pdata.AlphaFlags,
						float(pdata.Alpha), float(pdata.AlphaThreshold));

					if (mat && mat->GetData() && mat->GetData()->Type == MaterialBase::Type::Lighting) {
						auto* lm = static_cast<LightingMaterial*>(mat);
						auto* ldata = static_cast<LightingMaterialData*>(lm->GetData());
						if (ldata)
							logger::info(
								"[TreeDiag] created shape='{}' diffuseTex={} matAlpha={:.3f}",
								bsTriShape->name.c_str(), ldata->DiffuseTexture, float(ldata->MaterialAlpha));
					}
				}
			}
		}
		else if (g_treeDiagEnabled.load(std::memory_order_relaxed) && IsTreePineDiagTarget(refr, bsTriShape) && g_treeDiagCount.fetch_add(1) < 12) {
			// [remake] TreeDiag: pine passed filtering but the factory refused it.
			logger::info("[TreeDiag] BaseMesh::Create returned nullptr shape='{}'", bsTriShape->name.c_str());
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

	// Phase D: Hide meshes whose trishapes were not visited by the traversal this frame.
	// [remake] Static geometry stays resident for 180 frames after a missed traversal. This covers
	// camera turns as well as landscape chunks, preventing BLAS teardown/rebuild waves.
	static constexpr uint64_t kStaticClusterTtlFrames = 180;
	int landHeldCount = 0;
	int landDroppedThisFrame = 0;
	int staticEvictedThisFrame = 0;
	uint32_t evictedByType[16]{};
	eastl::hash_set<BLASCluster*> heldClusters;
	eastl::hash_set<BLASCluster*> evictedClusters;
	for (auto* mesh : m_PreviousVisible) {
		// [remake] Deferred destruction may have completed since the previous frame.
		if (!mesh || mesh->IsMarkedForDestruction())
			continue;
		auto registryIt = m_Meshes.find(mesh->GetTriShape());
		if (registryIt == m_Meshes.end() || registryIt->second.get() != mesh)
			continue;
		if (mesh->GetLastVisitedFrame() != frameIndex) {
			const uint64_t lastVisited = mesh->GetLastVisitedFrame();
			const bool isLandChunk = mesh->IsLandscape(); // [remake]
			const auto type = mesh->GetType();
			// [remake] Only immutable, built-in static meshes and landscape may outlive traversal.
				const bool isStatic = type == BaseMesh::Type::Base || type == BaseMesh::Type::Default;
				auto* cluster = mesh->GetCluster();
				auto* blas = cluster ? cluster->GetBLAS() : nullptr;
				const bool hasValidBlas = cluster && cluster->Valid() && blas && blas->getDeviceAddress() != 0;
			if (isStatic && hasValidBlas && frameIndex >= lastVisited && (frameIndex - lastVisited) < kStaticClusterTtlFrames) {
				m_CurrentVisible.push_back(mesh);
				heldClusters.insert(cluster);
				if (isLandChunk)
					++landHeldCount;
				continue;
			}
			if (isStatic) {
				++staticEvictedThisFrame;
				if (static_cast<size_t>(type) < eastl::size(evictedByType))
					evictedByType[static_cast<size_t>(type)]++;
				if (cluster)
					evictedClusters.insert(cluster);
			}
			if (isLandChunk)
				++landDroppedThisFrame;
			mesh->SetHidden(true);

			if (cluster) {
				cluster->RemoveMember(mesh);
			}

			mesh->CommitDirtyFlags();
		}
	}
	int activeLandscapeBlocks = 0;
	for (auto* mesh : m_CurrentVisible) {
		if (mesh && mesh->IsLandscape()) // [remake]
			++activeLandscapeBlocks;
	}
	static int lastActiveLandscapeBlocks = -1;
	if ((frameIndex % 300) == 0 || activeLandscapeBlocks != lastActiveLandscapeBlocks || landDroppedThisFrame > 0) {
		lastActiveLandscapeBlocks = activeLandscapeBlocks;
		logger::info("[SceneGraph] activeLandscapeBlocks={}, heldByGrace={}, dropped={}", activeLandscapeBlocks, landHeldCount, landDroppedThisFrame);
	}
	const size_t totalClusters = m_OwnerClusters.size() + m_OrphanClusters.size() +
		m_SubIndexSegmentClusters.size() + m_GrassGroupClusters.size();
	static auto lastEvictionLog = std::chrono::steady_clock::time_point{};
	const auto now = std::chrono::steady_clock::now();
	const bool logEviction = staticEvictedThisFrame > 0 &&
		(now - lastEvictionLog >= std::chrono::seconds(1));
	if ((frameIndex % 300) == 0 || logEviction) {
		if (logEviction)
			lastEvictionLog = now;
		const char* typeNames[] = { "Base", "Default", "Skinned", "Dynamic", "SubIndex", "Instanced", "MergedInstance", "TreeAnim" };
		eastl::string typeSummary;
		for (size_t i = 0; i < eastl::size(typeNames); ++i) {
			if (evictedByType[i] != 0)
				typeSummary += std::format("{}={},", typeNames[i], evictedByType[i]).c_str();
		}
		logger::info("[SceneGraph] clusters: total={}, heldByTTL={}, evicted={}, clustersQueuedForRebuild={}, types={} terrainOccluded={}",
			totalClusters, heldClusters.size(), staticEvictedThisFrame, evictedClusters.size(), typeSummary,
			m_TerrainOccludedLastFrame.load(std::memory_order_relaxed));
	}

	CaptureWindowScene();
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
	// [remake] Keep empty clusters for at least four frames before releasing dedicated BLAS handles.
	auto removeEmptyClusters = [this, &frameIndex](auto& clusters) {
		for (auto it = clusters.begin(); it != clusters.end(); ) {
			if (it->second->Empty()) {
				auto emptyIt = m_EmptyClusterFrames.find(it->second.get());
				if (emptyIt == m_EmptyClusterFrames.end()) {
					m_EmptyClusterFrames.emplace(it->second.get(), frameIndex);
				} else if (frameIndex >= emptyIt->second && frameIndex - emptyIt->second >= 4) {
					m_EmptyClusterFrames.erase(emptyIt);
					it = clusters.erase(it);
					continue;
				}
			} else {
				m_EmptyClusterFrames.erase(it->second.get());
			}
			++it;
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

	// [remake] GPU OMM bakes: attach finished ones (flagging their BLAS for rebuild) and start new
	// ones for meshes created in Phase C, all before clusters rebuild in Phase G.
	if (m_OmmManager) {
		DredMarkers::Begin(commandList, "OmmManager::ProcessBakes");
		m_OmmManager->ProcessBakes(commandList);
		DredMarkers::End(commandList);
	}

	// Phase G (parallel): per-cluster counts, a serial prefix-sum to assign offsets, then a parallel
	// fill of the remap/instance data. No global lock is needed: offsets are assigned on the main
	// thread between two lock-free parallel passes.
	const auto phaseGStart = std::chrono::steady_clock::now();
	DredMarkers::Begin(commandList, "SG::PhaseG-ClusterUpdate");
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

		// [remake] TreeDiag: drive the pine live-buffer readbacks serially, before the clusters
		// are touched by the parallel phase below (BLASCluster::Update queues new entries there).
		for (auto* cluster : m_AllClusters)
			cluster->UpdateTreeDiagReadbacks(commandList);

		const size_t totalWork = m_AllClusters.size();
		m_ClusterWork.resize(totalWork);

		float pass1Ms = 0.0f;
		float pass2Ms = 0.0f;
		float pass3Ms = 0.0f;
		std::atomic<uint32_t> rebuiltClusters{ 0 };
		std::atomic<uint32_t> createdBlas{ 0 };
		std::atomic<uint64_t> totalClusterTris{ 0 };
		std::atomic<uint64_t> totalClusterMeshes{ 0 };
		std::mutex slowClusterMutex;
		struct SlowCluster
		{
			float ms = 0.0f;
			uint32_t tris = 0;
			eastl::string name;
		};
		eastl::vector<SlowCluster> slowClusters;

		if (totalWork > 0) {
			// Pass 1 (parallel): each cluster computes its counts (transform/light data, desc counts).
			// cluster->Update() runs concurrently for distinct clusters; it may only touch cluster-local
			// state and thread-safe managers (see the contract on BLASCluster::Update()).
			const auto pass1Start = std::chrono::steady_clock::now();
			m_ThreadPool->ParallelFor(totalWork, 32, [&](size_t, size_t i) {
				auto* cluster = m_AllClusters[i];
				auto& work = m_ClusterWork[i];
				cluster->m_BuildDeferredThisFrame = false;
				const bool wasDirty = cluster->m_DirtyFlags != DirtyFlags::None;
				auto* blasBefore = cluster->GetBLAS();
				const auto clusterStart = std::chrono::steady_clock::now();
				work.meshCount = cluster->Update();
				const float updateMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - clusterStart).count();
				if (!cluster->HasFiniteTransform()) {
					cluster->SetValid(false);
					logger::error("[SceneGraph] non-finite transform in cluster '{}', excluded from TLAS", cluster->m_Name.c_str());
				}
				work.instanceCount = work.meshCount ? cluster->GetInstanceCount() : 0;

				if (wasDirty) {
					rebuiltClusters.fetch_add(1, std::memory_order_relaxed);
					uint32_t tris = 0;
					for (const auto& gd : cluster->m_GeometryDescs) {
						if (gd.geometryType == nvrhi::rt::GeometryType::Triangles)
							tris += gd.geometryData.triangles.indexCount / 3u;
					}
					totalClusterTris.fetch_add(tris, std::memory_order_relaxed);
					if (updateMs >= 2.0f) {
						std::scoped_lock lock(slowClusterMutex);
						slowClusters.push_back({ updateMs, tris, cluster->m_Name });
					}
				}
				totalClusterMeshes.fetch_add(work.meshCount, std::memory_order_relaxed);
				auto* blasAfter = cluster->GetBLAS();
				if (blasAfter && blasAfter != blasBefore)
					createdBlas.fetch_add(1, std::memory_order_relaxed);
			});
				pass1Ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - pass1Start).count();

			// [remake] Plan the per-frame BLAS Rebuild budget here (before instance counting)
			// so that the publish predicate and TopLevelAS describe the same set of clusters.
			// Applies to every full Rebuild, both static and dynamic (new allocation or mesh
			// change); pure refits (Update) and skips are never deferred.
			{
				constexpr uint32_t kMaxBlasRebuildsPerFrame = 32;
				constexpr uint64_t kMaxBlasRebuildTrisPerFrame = 250000;
				uint32_t plannedRebuilds = 0;
				uint64_t plannedTris = 0;
				for (auto* cluster : m_AllClusters) {
					if (cluster->m_DirtyFlags == DirtyFlags::None)
						continue;
					if (!cluster->NeedsFullBlasRebuild())
						continue;
					uint64_t tris = 0;
					for (const auto& gd : cluster->m_GeometryDescs)
						if (gd.geometryType == nvrhi::rt::GeometryType::Triangles)
							tris += gd.geometryData.triangles.indexCount / 3u;
					const bool overBudget = plannedRebuilds >= kMaxBlasRebuildsPerFrame ||
						(plannedRebuilds >= 1 && plannedTris + tris > kMaxBlasRebuildTrisPerFrame);
					if (overBudget) {
						cluster->m_BuildDeferredThisFrame = true;
						// [remake] A deferred cluster without any built BLAS must not be counted or
						// published this frame; Valid() feeds both GetInstanceCount and AppendInstanceDescs.
						if (!cluster->HasPublishableBlas())
							cluster->SetValid(false);
						continue;
					}
					++plannedRebuilds;
					plannedTris += tris;
				}
			}

			const auto pass2Start = std::chrono::steady_clock::now();

			// [remake][E4] CPU coarse terrain occlusion for far static clusters: decide the
			// publish predicate here (before Pass 2 prefix-sum), so the Instances buffer and the
			// TLAS (TopLevelAS::Update reads the same m_NumInstances/Valid) stay in sync and
			// UpdateInstance - Mismatch stays 0. Skipped clusters keep TTL/member state untouched.
			{
				uint32_t occluded = 0;
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					const auto pos = player->GetPosition();
					const float3 eye(pos.x, pos.y, pos.z);
					auto* clipmap = HeightfieldClipmap::GetSingleton();
					for (auto* cluster : m_AllClusters) {
						if (!cluster->Valid())
							continue;
						bool eligible = true;
						float3 center = eye;
						float radius = 0.0f;
						for (auto* mesh : cluster->GetMembers()) {
							if (!mesh || mesh->IsLandscape()) {
								eligible = false;
								break;
							}
							const auto type = mesh->GetType();
							if (type != BaseMesh::Type::Base && type != BaseMesh::Type::Default) {
								eligible = false;
								break;
							}
							// Water is never a Base/Default static mesh in this codebase; the
							// shared material type check below covers any water-flagged member.
							const auto& wb = mesh->GetWorldBound();
							center = float3(wb.center.x, wb.center.y, wb.center.z);
							radius = std::max(radius, wb.radius);
						}
						if (!eligible || radius <= 0.0f || radius >= 1500.0f || !std::isfinite(radius))
							continue;
						const float dx = center.x - eye.x;
						const float dy = center.y - eye.y;
						const float dz = center.z - eye.z;
						const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
						if (!std::isfinite(dist) || dist <= 4500.0f)
							continue;
						if (clipmap->IsSphereOccludedByTerrain(eye, center, radius)) {
							cluster->SetValid(false);
							++occluded;
						}
					}
				}
				m_TerrainOccludedLastFrame.store(occluded, std::memory_order_relaxed);
			}

			// Pass 2 (serial): prefix-sum assigns each valid cluster its mesh/instance base offsets.
			m_NumMeshes = 0;
			m_NumInstances = 0;
			bool reportedMeshLimit = false;
			bool reportedInstanceLimit = false;

			for (size_t i = 0; i < totalWork; ++i) {
				auto* cluster = m_AllClusters[i];
				auto& work = m_ClusterWork[i];
				const uint32_t meshCount = work.meshCount;
				// [remake] Recompute after the budget planner may have invalidated a deferred cluster.
				const uint32_t instCount = meshCount ? cluster->GetInstanceCount() : 0;
				work.instanceCount = instCount;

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

			pass2Ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - pass2Start).count();
			// Pass 3 (parallel): write remap entries and instance data into the disjoint assigned ranges.
			const auto pass3Start = std::chrono::steady_clock::now();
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
			pass3Ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - pass3Start).count();
		}
		// [remake] TreeSteady: one-shot steady-state capture of the pine :0/:1 pairs while the
		// center-pixel probe is armed. Runs after population so instance indices are final and
		// VertexAnimation / Skinning / TLAS have all executed for this frame.
		// [remake] heavy steady-state capture (GPU readbacks) now sits behind the
		// global tree-diag gate so probes no longer trigger readback stalls.
		static bool s_steadyDone = false;
		if (!s_steadyDone && Pass::PathTracing::ProbeArmed() && g_treeDiagEnabled.load(std::memory_order_relaxed)) {

			struct SteadyPair { BLASCluster* cluster = nullptr; BaseMesh* mesh = nullptr; };
			eastl::vector<SteadyPair> crowns, trunks;
			for (auto* cluster : m_AllClusters) {
				for (auto* mesh : cluster->GetMembers()) {
					const auto& name = mesh->GetName();
					if (name.find("TreePineForest") == eastl::string::npos)
						continue;
					if (name.size() >= 2 && name[name.size() - 2] == ':' && name[name.size() - 1] == '1')
						crowns.push_back({ cluster, mesh });
					else if (name.size() >= 2 && name[name.size() - 2] == ':' && name[name.size() - 1] == '0')
						trunks.push_back({ cluster, mesh });
				}
			}

			auto logSteady = [&](BLASCluster* cluster, BaseMesh* mesh) {
				uint32_t tris = 0;
				for (const auto& entry : mesh->GetGeometryEntries())
					tris += entry.desc.geometryData.triangles.indexCount / 3u;

				const auto inst = cluster->MakeInstanceDesc();
				const auto& world = mesh->GetWorld().translate;
				const auto& xform = mesh->GetTransform();
				auto* sm = mesh->AsSkinnedMesh();
				logger::info(
					"[TreeSteady] name='{}' meshIndex={} hidden={} valid={} instID={} mask=0x{:X} tris={} "
					"meshWorldPos=({:.1f},{:.1f},{:.1f}) instPos=({:.1f},{:.1f},{:.1f}) "
					"meshTransformOffset=({:.1f},{:.1f},{:.1f}) isTreeAnim={} bones={}",
					mesh->GetName(), mesh->GetMeshIndex(), mesh->IsHidden() ? 1 : 0,
					cluster->Valid() ? 1 : 0, cluster->GetInstanceIndex(), inst.instanceMask, tris,
					world.x, world.y, world.z,
					inst.transform[3], inst.transform[7], inst.transform[11],
					xform.m[0][3], xform.m[1][3], xform.m[2][3],
					sm && sm->HasAnimatedPositions() ? 1 : 0, sm ? sm->GetBoneCount() : 0u);
			};

			// [remake] TreeSteady: pair crown and trunk by shape-name stem (same tree). Owner
			// clusters do NOT work here: live pines are orphans (owner=<orphan>), each in its own
			// degenerate cluster, so crown and trunk never share a cluster pointer.
			eastl::vector<SteadyPair> pairedCrowns, pairedTrunks;
			for (const auto& c : crowns) {
				const auto& cn = c.mesh->GetName();
				const eastl::string stem(cn.c_str(), cn.size() >= 2 ? cn.size() - 2 : 0);
				for (const auto& t : trunks) {
					const auto& tn = t.mesh->GetName();
					if (tn.size() == stem.size() + 2 && std::strncmp(tn.c_str(), stem.c_str(), stem.size()) == 0) {
						pairedCrowns.push_back(c);
						pairedTrunks.push_back(t);
						break;
					}
				}
				if (pairedCrowns.size() >= 4)
					break;
			}
			const size_t pairs = pairedCrowns.size();
			for (size_t i = 0; i < pairs; i++) {
				logSteady(pairedCrowns[i].cluster, pairedCrowns[i].mesh);
				logSteady(pairedTrunks[i].cluster, pairedTrunks[i].mesh);
			}
			logger::info("[TreeSteady] capture crowns={} trunks={} pairs={}", crowns.size(), trunks.size(), pairs);
			if (pairs > 0)
				s_steadyDone = true;

			// [remake] TreeSteady: GPU readbacks for the first pair - live vertices, animated
			// positions (crown only) and the first index buffer of each mesh.
			if (pairs > 0) {
				auto queueBuffers = [&](BLASCluster* cluster, BaseMesh* mesh, bool wantAnim) {
					auto* sm = mesh->AsSkinnedMesh();
					if (!sm)
						return;
					uint32_t tris = 0;
					for (const auto& entry : mesh->GetGeometryEntries())
						tris += entry.desc.geometryData.triangles.indexCount / 3u;
					const uint32_t entries = static_cast<uint32_t>(sm->GetGeometryEntries().size());
					const std::string base = sm->GetName().c_str();

					if (sm->GetLiveVertexBuffer())
						cluster->QueueTreeDiagReadback((base + "|live").c_str(), sm->GetMeshIndex(),
							sm->GetVertexCount(), sm->GetVertexDescRaw(), entries, tris,
							sm->GetLiveVertexBuffer(), 0, 0);
					if (wantAnim && sm->GetAnimatedPositionBuffer())
						cluster->QueueTreeDiagReadback((base + "|anim").c_str(), sm->GetMeshIndex(),
							sm->GetVertexCount(), sm->GetVertexDescRaw(), entries, tris,
							sm->GetAnimatedPositionBuffer(), 1, 0);

					const auto& ge = sm->GetGeometryEntries();
					if (!ge.empty()) {
						const auto& tri = ge[0].desc.geometryData.triangles;
						if (tri.indexBuffer)
							cluster->QueueTreeDiagReadback((base + "|idx").c_str(), sm->GetMeshIndex(),
								tri.indexCount, sm->GetVertexDescRaw(), entries, tris,
								tri.indexBuffer, 2, tri.indexOffset);
					}
				};
				queueBuffers(pairedCrowns[0].cluster, pairedCrowns[0].mesh, true);
				queueBuffers(pairedTrunks[0].cluster, pairedTrunks[0].mesh, false);
			}
		}
		DredMarkers::End(commandList);
		const float phaseGMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - phaseGStart).count();
		if (phaseGMs >= 50.0f) {
			std::sort(slowClusters.begin(), slowClusters.end(), [](const SlowCluster& a, const SlowCluster& b) { return a.ms > b.ms; });
			const size_t topCount = std::min<size_t>(slowClusters.size(), 8);
			logger::warn("[SceneGraph] PhaseG slow: {:.1f} ms clusters={} rebuilt={} newBlas={} meshes={} tris={} pass1={:.1f} pass2={:.1f} pass3={:.1f}",
				phaseGMs, totalWork, rebuiltClusters.load(), createdBlas.load(),
				totalClusterMeshes.load(), totalClusterTris.load(), pass1Ms, pass2Ms, pass3Ms);
			for (size_t i = 0; i < topCount; ++i) {
				logger::warn("[SceneGraph]   slowCluster[{}] '{}' {:.1f} ms tris={}",
					i, slowClusters[i].name.c_str(), slowClusters[i].ms, slowClusters[i].tris);
			}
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
	//
	// [remake] Per-frame budget for static BLAS builds: a cell load can dirty dozens of clusters at
	// once, and rebuilding all of them in one command list pushed the GPU past the TDR limit. Static
	// rebuilds are throttled by count, triangle count and CPU time; dynamic/skinned/merged clusters
	// are never deferred, and at least one static cluster is always built per frame.
	const auto buildStart = std::chrono::steady_clock::now();
	const size_t pendingBefore = m_BLASManager->GetPendingBuildCount();
	const uint32_t ommPending = m_OmmManager ? m_OmmManager->GetPendingBakeCount() : 0u;
	const uint32_t ommInFlight = m_OmmManager ? m_OmmManager->GetInFlightBakeCount() : 0u;

	struct SlowClusterInfo
	{
		float ms = 0.0f;
		uint64_t tris = 0;
		eastl::string name;
	};
	eastl::vector<SlowClusterInfo> slowClusters;

	uint32_t dirtyClusters = 0;
	uint32_t builtStatic = 0;
	uint32_t builtDynamic = 0;
	uint32_t deferredStatic = 0;
	uint64_t builtStaticTris = 0;

	for (auto* cluster : m_AllClusters) {
		if (cluster->m_DirtyFlags == DirtyFlags::None)
			continue;
		++dirtyClusters;

		uint64_t tris = 0;
		for (const auto& gd : cluster->m_GeometryDescs) {
			if (gd.geometryType == nvrhi::rt::GeometryType::Triangles)
				tris += gd.geometryData.triangles.indexCount / 3u;
		}

		const bool isDynamic = cluster->m_Flags.any(BLASCluster::Flags::Updatable, BLASCluster::Flags::Dynamic, BLASCluster::Flags::MergedInstance);
		const bool allowBuild = !cluster->m_BuildDeferredThisFrame;

		const auto clusterStart = std::chrono::steady_clock::now();
		const bool processed = cluster->BuildUpdate(this, allowBuild);
		const float clusterMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - clusterStart).count();
		if (!processed) {
			++deferredStatic;
			continue;
		}
		if (isDynamic) {
			++builtDynamic;
		} else {
			++builtStatic;
			builtStaticTris += tris;
		}
		if (clusterMs >= 2.0f)
			slowClusters.push_back({ clusterMs, tris, cluster->m_Name });
	}

	// BuildUpdate only queues builds; record them as one batch before the TLAS build reads them.
	m_BLASManager->SubmitBuilds(commandList);

	const float totalMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - buildStart).count();
	if (totalMs >= 30.0f) {
		std::sort(slowClusters.begin(), slowClusters.end(), [](const SlowClusterInfo& a, const SlowClusterInfo& b) { return a.ms > b.ms; });
		const size_t pendingAfter = m_BLASManager->GetPendingBuildCount();
		eastl::string slowSummary;
		const size_t slowCount = std::min<size_t>(slowClusters.size(), 5);
		for (size_t i = 0; i < slowCount; ++i) {
			slowSummary += std::format("{}'{}({}tris,{:.1f}ms)", i ? ", " : "", slowClusters[i].name.c_str(), slowClusters[i].tris, slowClusters[i].ms).c_str();
		}
		logger::warn(
			"[Perf] BuildClusters slow: total={:.1f} ms dirty={} builtStatic={} builtDynamic={} deferred={} staticTris={} buildClusters={} blasPendingBefore={} blasQueued={} ommPending={} ommInFlight={} slow=[{}]",
			totalMs, dirtyClusters, builtStatic, builtDynamic, deferredStatic, builtStaticTris, m_AllClusters.size(),
			pendingBefore, pendingAfter, ommPending, ommInFlight, slowSummary.c_str());
	}
}

void SceneGraph::ReleaseTexture(RE::BSGraphics::Texture* texture)
{
	m_TextureManager->ReleaseTexture(texture);
}

void SceneGraph::RemoveVisibleMeshReferences(BaseMesh* a_mesh)
{
	// [remake] Both lists contain non-owning pointers and are consumed after deferred destruction.
	if (!a_mesh)
		return;
	m_CurrentVisible.erase(eastl::remove(m_CurrentVisible.begin(), m_CurrentVisible.end(), a_mesh), m_CurrentVisible.end());
	m_PreviousVisible.erase(eastl::remove(m_PreviousVisible.begin(), m_PreviousVisible.end(), a_mesh), m_PreviousVisible.end());
}

void SceneGraph::ProcessPendingMeshDestroys(uint64_t completedFence)
{
	m_PendingMeshDestroy.erase(
		eastl::remove_if(m_PendingMeshDestroy.begin(), m_PendingMeshDestroy.end(),
			[completedFence](const PendingDestroy& p) {
				// [remake] Fence completion alone is insufficient across frame-in-flight resets.
				const uint64_t frameIndex = Renderer::GetSingleton()->GetFrameIndex();
				return p.fenceValue <= completedFence && frameIndex >= p.frameIndex &&
					frameIndex - p.frameIndex >= 4;
			}),
		m_PendingMeshDestroy.end());

	m_BLASManager->ProcessPendingReleases(completedFence, Renderer::GetSingleton()->GetFrameIndex());
	ClusterManager::GetSingleton()->ProcessPendingReleases(completedFence, Renderer::GetSingleton()->GetFrameIndex());
	// [remake] Return deferred material slots once their >=4-frame lifetime has elapsed.
	m_MaterialManager->ProcessPendingReleases(Renderer::GetSingleton()->GetFrameIndex());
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

namespace
{
	// [remake] Caller must hold SceneGraph::m_InstancedDataMutex.
	InstancedData* GetOrCreateInstancedDataNoLock(
		eastl::unordered_map<RE::BSTriShape*, eastl::unique_ptr<InstancedData>>& a_map,
		RE::BSTriShape* a_geometry)
	{
		auto& entry = a_map[a_geometry];
		if (!entry)
			entry = eastl::make_unique<InstancedData>();
		return entry.get();
	}
}

InstancedData* SceneGraph::GetOrCreateInstancedData(RE::BSTriShape* a_geometry)
{
	// [remake] Serialized against the engine group callbacks and the mesh-side readers.
	std::scoped_lock lock(m_InstancedDataMutex);
	return GetOrCreateInstancedDataNoLock(m_InstancedData, a_geometry);
}

void SceneGraph::ConsumeLandLODUpdates(eastl::vector<LandLODUpdate>& a_out, eastl::vector<LandLODMesh*>* a_meshesOut)
{
	std::scoped_lock lock(m_LandLODUpdateMutex);  // [remake]
	a_out.reserve(a_out.size() + m_LandLODMeshUpdates.size());
	if (a_meshesOut)
		a_meshesOut->reserve(a_meshesOut->size() + m_LandLODMeshUpdates.size());
	for (auto& [mesh, update] : m_LandLODMeshUpdates) {
		a_out.push_back(update);
		if (a_meshesOut)
			a_meshesOut->push_back(mesh);
	}
	m_LandLODMeshUpdates.clear();
}

void SceneGraph::QueueLandLODUpdate(LandLODMesh* mesh, const LandLODUpdate& update)
{
	if (!mesh)
		return;

	// [remake] Called from LandLODMesh::UpdateOcclusion inside the Phase B ParallelFor, while the
	// render thread may be reading the same map.
	std::scoped_lock lock(m_LandLODUpdateMutex);
	m_LandLODMeshUpdates[mesh] = update;
}

void SceneGraph::UpdateInstancedData(RE::BSMultiStreamInstanceTriShape* a_geometry, uint32_t a_count, const void* a_data, uint32_t a_strideBytes)
{
	// [remake] Parse into a local vector first, then publish under the mutex: InstancedMesh may be
	// reading the payload from a worker thread.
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

	std::scoped_lock lock(m_InstancedDataMutex);  // [remake]
	auto* data = GetOrCreateInstancedDataNoLock(m_InstancedData, a_geometry);
	if (parsed != data->instances)
	{
		data->instances = eastl::move(parsed);
		data->changed = true;
	}
}

void SceneGraph::ClearInstancedData(RE::BSMultiStreamInstanceTriShape* a_geometry)
{
	std::scoped_lock lock(m_InstancedDataMutex);  // [remake]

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

	static eastl::unordered_set<uint64_t> s_skippedGrassSerials;
	const bool wantsGrassCover = GrassCoverSpawner::WantsGrassCover();
	if (!wantsGrassCover && !s_skippedGrassSerials.empty())
		s_skippedGrassSerials.clear();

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

				if (!m_GrassGroupMeshes.contains(group.serial) && !s_skippedGrassSerials.contains(group.serial))
					toBuild.push_back({ group.serial, shape, group });
			}
		}
	}

	for (auto it = s_skippedGrassSerials.begin(); it != s_skippedGrassSerials.end(); ) {
		if (!live.contains(*it))
			it = s_skippedGrassSerials.erase(it);
		else
			++it;
	}

	// Destroy meshes whose source group no longer exists.
	for (auto it = m_GrassGroupMeshes.begin(); it != m_GrassGroupMeshes.end(); ) {
		if (!live.contains(it->first)) {
			RemoveVisibleMeshReferences(it->second.get()); // [remake]
			if (auto* cluster = it->second->GetCluster())
				cluster->RemoveMember(it->second.get());

			it->second->OnDestroy();
			m_PendingMeshDestroy.push_back({ eastl::move(it->second),
				Renderer::GetSingleton()->GetLastSubmittedFence(),
				Renderer::GetSingleton()->GetFrameIndex() });
			// [remake] Phase F retains the empty cluster (and its BLAS) for four frames.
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
			if (wantsGrassCover && mesh->IsReady()) {
				s_skippedGrassSerials.insert(build.serial);
			} else {
				logger::warn("[Grass] MergedInstanceMesh empty or not ready for shape={:p}", fmt::ptr(build.shape));
			}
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

		// [remake] Resolve the owner through the engine handle: a destroyed refr yields nullptr.
		if (auto ownerPtr = cluster->m_OwnerHandle.get()) {
			auto* owner = ownerPtr.get();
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
