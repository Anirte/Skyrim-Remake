#include "Remake/Grass/GrassCoverSpawner.h"
#include "Utils/DredMarkers.h"

#include "Core/MeshManager.h"
#include "Core/ClusterManager.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "ShaderUtils.h"
#include "Types.h"
#include "Util.h"
#include "Weather/SharedWind.h"

#include "Mesh.hlsli"
#include "Properties.hlsli"
#include "Remake/GrassCoverData.hlsli"
#include "Remake/Terrain/HeightfieldClipmap.h"

#include "nvrhi/utils.h"

#include <algorithm>
#include <cstddef>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace
{
	constexpr uint16_t kGrassVertexStride = 28;
	constexpr uint32_t kVerticesPerThread = 64;

	uint32_t HashU32(uint32_t x)
	{
		x ^= x >> 16;
		x *= 0x7feb352du;
		x ^= x >> 15;
		x *= 0x846ca68bu;
		x ^= x >> 16;
		return x;
	}

	float Hash01(uint32_t h)
	{
		return static_cast<float>(HashU32(h) & 0xFFFFFFu) / 16777215.0f;
	}

	float3 Normalize3(const float3& a_v)
	{
		const float len = std::sqrt(a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z);
		return len > 1e-8f ? float3(a_v.x / len, a_v.y / len, a_v.z / len) : float3(0.0f, 0.0f, 1.0f);
	}

	float3 SoftNormal(const float3& a_n)
	{
		return Normalize3(float3(a_n.x * 0.28f, a_n.y * 0.28f, 1.0f));
	}

	float3 Cross3(const float3& a_a, const float3& a_b)
	{
		return float3(
			a_a.y * a_b.z - a_a.z * a_b.y,
			a_a.z * a_b.x - a_a.x * a_b.z,
			a_a.x * a_b.y - a_a.y * a_b.x);
	}

	struct alignas(16) GrassCoverConstants
	{
		float4 CameraPos;
		float4 CameraForward; // xyz = normalized camera forward (+first column of NiCamera world.rotate), w = Ring-1 cosine margin (0.28)
		float4 Ring2Params;    // x = Ring-2 cosine margin (0.32), y = water height, z = water valid flag, w = pad
		float4 SeasonWeights;  // [remake][grasscover] x=spring, y=summer, z=autumn, w=winter (sum=1, cyclic day-of-year)
		float4 SeasonParams;   // x=frostBase, y=snowFlatten, z=heightScaleMul, w=dayOfYear/365
		float4 WindDir;
		float4 PrevWindDir; // xy = prev wind dir, z = prev wind strength, w = prev timeSeconds
		float4 GridParams;
		HeightfieldClipmapParamsData ClipmapParams;
		float4 Palette[GrassCoverSpawner::kPaletteSlots];
		// Packed as uint4 per template so C++ and HLSL cbuffer array stride (16 bytes) match exactly.
		uint4 TemplateData[GrassCoverSpawner::kTemplateCount]; // x=BlasAddressLo, y=BlasAddressHi, z=TemplateSlot, w=0
		uint32_t PaletteCount;
		uint32_t MaxInstances;
		uint32_t FrameIndex;
		uint32_t Pad0;
		int32_t ExclusionOriginX;
		int32_t ExclusionOriginY;
		float ExclusionCellStep;
		uint32_t ExclusionGridSize;
		float4 TrampleActors[GrassCoverSpawner::kMaxTrampleActors];
		float4 PrevTrampleActors[GrassCoverSpawner::kMaxTrampleActors];
		uint32_t TrampleActorCount;
		uint32_t TramplePad0;
		uint32_t TramplePad1;
		uint32_t TramplePad2;
	};
	static_assert(sizeof(GrassCoverConstants) % 16 == 0, "constant buffer must be 16-byte aligned");
	static_assert(offsetof(GrassCoverConstants, CameraForward) == 16, "GrassCoverConstants layout mismatch with HLSL cbuffer");
	static_assert(offsetof(GrassCoverConstants, SeasonWeights) == 48, "GrassCoverConstants SeasonWeights alignment mismatch");
	static_assert(offsetof(GrassCoverConstants, SeasonParams) == 64, "GrassCoverConstants SeasonParams alignment mismatch");

	uint8_t ToByte(float a_value)
	{
		return static_cast<uint8_t>(std::clamp(static_cast<int>(a_value * 255.0f + 0.5f), 0, 255));
	}

	uint8_t ToSNormByte(float a_value)
	{
		return static_cast<uint8_t>(std::clamp(static_cast<int>((a_value * 0.5f + 0.5f) * 255.0f + 0.5f), 0, 255));
	}

	struct TemplateGeometry
	{
		std::vector<uint8_t> vertices;
		std::vector<uint16_t> indices;
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
	};

	// Writes one vertex of the procedural blade layout shared with the grass3d path:
	// float4 position | half2 uv | ubyte4 snorm normal | ubyte4 colour.
	void PushVertex(TemplateGeometry& a_geo, const float3& a_pos, const float3& a_normal, float a_shade, float a_alpha, const float3& a_tintMul = float3(1.0f, 1.0f, 1.0f))
	{
		uint8_t v[kGrassVertexStride] = {};
		const float w = 1.0f;
		std::memcpy(v + 0, &a_pos.x, sizeof(float));
		std::memcpy(v + 4, &a_pos.y, sizeof(float));
		std::memcpy(v + 8, &a_pos.z, sizeof(float));
		std::memcpy(v + 12, &w, sizeof(float));
		const uint32_t uv = 0x38003800u; // half2(0.5, 0.5)
		std::memcpy(v + 16, &uv, sizeof(uint32_t));
		v[20] = ToSNormByte(a_normal.x);
		v[21] = ToSNormByte(a_normal.y);
		v[22] = ToSNormByte(a_normal.z);
		v[23] = 255;
		// [remake][grasscover] Soft root-to-tip AO gradient (Ghost of Tsushima style) replaces harsh 1-SPP self-shadowing.
		// [remake][grasscover] Root-to-tip gradient: root ~0.34x of tip (CWD-like self-shadowing), tip = 1.0x.
		const float shade = std::clamp(0.34f + a_shade * 0.66f, 0.34f, 1.0f);
		v[24] = ToByte(std::clamp(shade * a_tintMul.x, 0.0f, 1.0f));
		v[25] = ToByte(std::clamp(shade * a_tintMul.y, 0.0f, 1.0f));
		v[26] = ToByte(std::clamp(shade * a_tintMul.z, 0.0f, 1.0f));
		v[27] = ToByte(std::clamp(a_alpha, 0.0f, 1.0f));
		a_geo.vertices.insert(a_geo.vertices.end(), v, v + kGrassVertexStride);
	}

	float3 BendPhase(const float3& a_p, float a_bendAmp, float a_bladeHeight, float a_t)
	{
		return float3(a_p.x + a_bendAmp * a_bladeHeight * std::pow(std::clamp(a_t, 0.0f, 1.0f), 1.8f), a_p.y, a_p.z);
	}
}

nvrhi::IBuffer* GrassCoverSpawner::GetMetaBuffer(nvrhi::IDevice* /*a_device*/)
{
	if (!m_MetaBuffer)
		CreateBuffers();
	return m_MetaBuffer;
}

GrassCoverSpawner* GrassCoverSpawner::GetSingleton()
{
	static GrassCoverSpawner singleton;
	return &singleton;
}

bool GrassCoverSpawner::WantsGrassCover()
{
#if defined(SKYRIM)
	if (auto* scene = Scene::GetSingleton())
		return scene->m_Settings.ExperimentalSettings.GrassCover;
#endif
	return false;
}

void GrassCoverSpawner::RegisterGrassMaterial(uint32_t a_materialOffset, const char* a_name)
{
	std::scoped_lock lock(m_PaletteMutex);
	if (m_PaletteMaterial == 0)
		m_PaletteMaterial = a_materialOffset;

	const char* safeName = a_name ? a_name : "";
	for (uint32_t i = 0; i < m_PaletteCount; ++i) {
		if (m_PaletteOffsets[i] == a_materialOffset || m_PaletteNames[i] == safeName)
			return;
	}
	if (m_PaletteCount >= kPaletteSlots)
		return;

	// [remake][grasscover] Tundra ochre-olive in ACEScg (linear). The palette must never be near zero
	// or blue: a sparse / mis-parsed material used to turn the whole carpet into blue-black soot.
	const float3 tundra = float3(0.24f, 0.20f, 0.09f);
	const uint32_t h = HashU32(static_cast<uint32_t>(std::hash<std::string>{}(safeName)));
	const float warm = Hash01(h ^ 0x27d4eb2fu) * 2.0f - 1.0f;
	const float bright = 0.88f + 0.28f * Hash01(h ^ 0xc2b2ae35u);
	m_PaletteColors[m_PaletteCount] = float4(
		std::max(tundra.x * bright * (1.0f + 0.12f * warm), 0.06f),
		std::max(tundra.y * bright, 0.05f),
		std::max(tundra.z * bright * (1.0f - 0.12f * warm), 0.025f),
		1.0f);
	m_PaletteOffsets[m_PaletteCount] = a_materialOffset;
	m_PaletteNames[m_PaletteCount] = safeName;
	m_PaletteCount++;
}

uint32_t GrassCoverSpawner::PickPaletteSlot(const char* /*a_name*/)
{
	return 0;
}

bool GrassCoverSpawner::CreateBuffers()
{
	auto* device = Renderer::GetSingleton()->GetDevice();

	// Keep the metadata buffer already bound by the path tracer.
	if (m_InstanceBuffer && m_MetaBuffer && m_ConstantBuffer && m_ExclusionBuffer)
		return true;

	// Raw D3D12_RAYTRACING_INSTANCE_DESC array written by the compute shader.
	nvrhi::BufferDesc instanceDesc;
	instanceDesc.byteSize = static_cast<uint64_t>(kMaxInstances) * 64ull;
	instanceDesc.canHaveRawViews = true;
	instanceDesc.canHaveUAVs = true;
	instanceDesc.isAccelStructBuildInput = true;
	instanceDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::AccelStructBuildInput);
	instanceDesc.debugName = "Grass Cover Instances";
	m_InstanceBuffer = device->createBuffer(instanceDesc);

	nvrhi::BufferDesc metaDesc;
	metaDesc.byteSize = static_cast<uint64_t>(kMaxInstances) * sizeof(GrassCoverMetaData);
	metaDesc.structStride = sizeof(GrassCoverMetaData);
	metaDesc.canHaveUAVs = true;
	metaDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource);
	metaDesc.debugName = "Grass Cover Meta";
	m_MetaBuffer = device->createBuffer(metaDesc);

	m_ConstantBuffer = device->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
		sizeof(GrassCoverConstants), "Grass Cover Constants", Constants::MAX_CB_VERSIONS));

	nvrhi::BufferDesc exclDesc;
	exclDesc.byteSize = static_cast<uint64_t>(kExclusionCellCount) * sizeof(float);
	exclDesc.structStride = sizeof(float);
	exclDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource);
	exclDesc.debugName = "Grass Cover Exclusion Map";
	m_ExclusionBuffer = device->createBuffer(exclDesc);

	m_StaticExclusion.assign(kExclusionCellCount, 0.0f);

	return m_InstanceBuffer && m_MetaBuffer && m_ConstantBuffer && m_ExclusionBuffer;
}

void GrassCoverSpawner::BuildTemplates(nvrhi::ICommandList* a_commandList)
{
	auto* device = Renderer::GetSingleton()->GetDevice();
	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	auto* meshManager = sceneGraph->GetMeshManager().get();

	// Vertex layout descriptor shared by every template (same as the grass3d tuft).
	uint64_t rawDesc = 0;
	rawDesc |= static_cast<uint64_t>(kGrassVertexStride / 4) & 0xFull;
	rawDesc |= static_cast<uint64_t>(RE::BSGraphics::Vertex::VF_VERTEX | RE::BSGraphics::Vertex::VF_UV |
		RE::BSGraphics::Vertex::VF_NORMAL | RE::BSGraphics::Vertex::VF_COLORS)
		<< 44;
	const auto setAttributeOffset = [&rawDesc](uint32_t a_attribute, uint32_t a_offset) {
		const uint64_t lhs = static_cast<uint64_t>(a_offset) << (4 * a_attribute + 2);
		const uint64_t rhs = rawDesc & ~(static_cast<uint64_t>(15) << (4 * a_attribute + 4));
		rawDesc = lhs | rhs;
	};
	setAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0, 16);
	setAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL, 20);
	setAttributeOffset(RE::BSGraphics::Vertex::VA_COLOR, 24);
	const VertexDesc vertexDesc(rawDesc);

	const float twoPi = 6.28318530718f;

	static constexpr float kArchetypeHeights[kTemplateCount] = { 26.0f, 22.0f, 30.0f, 18.0f, 30.0f, 36.0f };
	static constexpr float kArchetypeRadii[kTemplateCount]  = { 11.0f, 13.0f, 10.0f, 14.0f, 52.0f, 58.0f };
	static constexpr uint32_t kFeltCounts[kTemplateCount]     = { 48u, 48u, 48u, 48u, 0u, 0u };
	static constexpr uint32_t kBezierCounts[kTemplateCount]   = { 38u, 38u, 38u, 38u, 0u, 0u };
	static constexpr uint32_t kTallCounts[kTemplateCount]     = { 5u,  5u,  5u,  5u,  0u, 0u };

	for (uint32_t t = 0; t < kTemplateCount; ++t) {
		// 4 static 3D archetypes with zero baked wind bend; wind is applied smoothly per-instance via shear.
		const float bendAmp = 0.0f;

		const float tuftHeight = kArchetypeHeights[t];
		const float tuftRadius = kArchetypeRadii[t];
		const uint32_t feltCount = kFeltCounts[t];
		const uint32_t bezierCount = kBezierCounts[t];
		const uint32_t tallCount = kTallCounts[t];

		TemplateGeometry geo;
		const uint32_t seed = HashU32(0x9E3779B9u ^ (t * 0x85EBCA6Bu));

		// ---- tier 1: narrow basal blades (sunken roots, upward-growing) ----------------------
		for (uint32_t b = 0; b < feltCount; ++b) {
			const uint32_t h = HashU32(seed ^ (b * 0x2545F491u) ^ 0x51ED270Bu);
			const float az = twoPi * Hash01(h ^ 0x68bc21ebu);
			const float rr = tuftRadius * std::sqrt(Hash01(h ^ 0x02e5be93u));
			const float3 base(std::cos(az) * rr, std::sin(az) * rr, -1.5f);
			const float bladeHeight = tuftHeight * (0.35f + 0.20f * Hash01(h ^ 0x9e3779b9u));
			const float tilt = (22.0f + 23.0f * Hash01(h ^ 0x27d4eb2fu)) * 0.0174533f;
			const float width = 1.2f + 0.6f * Hash01(h ^ 0xc2b2ae35u);
			const float bladeBright = 0.90f + 0.20f * Hash01(h ^ 0x85ebca6bu);
			const float bladeWarm = 0.90f + 0.20f * Hash01(h ^ 0xc2b2ae35u);
			const float3 bladeTint(bladeBright * bladeWarm, bladeBright, bladeBright / bladeWarm);
			const float3 dir(std::cos(az), std::sin(az), 0.0f);
			const float3 side(-dir.y, dir.x, 0.0f);
			const float3 tip = BendPhase(float3(
				base.x + dir.x * bladeHeight * std::sin(tilt),
				base.y + dir.y * bladeHeight * std::sin(tilt),
				base.z + bladeHeight * std::cos(tilt)), bendAmp, bladeHeight, 1.0f);
			const uint32_t vbase = geo.vertexCount;
			const float3 sn = SoftNormal(Normalize3(float3(dir.x * 0.25f, dir.y * 0.25f, 1.0f)));
			const float3 nLeft = Normalize3(float3(sn.x + side.x * 0.30f, sn.y + side.y * 0.30f, sn.z));
			const float3 nRight = Normalize3(float3(sn.x - side.x * 0.30f, sn.y - side.y * 0.30f, sn.z));
			PushVertex(geo, float3(base.x + side.x * width * 0.5f, base.y + side.y * width * 0.5f, base.z), nLeft, 0.26f, 0.0f, bladeTint);
			PushVertex(geo, float3(base.x - side.x * width * 0.5f, base.y - side.y * width * 0.5f, base.z), nRight, 0.26f, 0.0f, bladeTint);
			PushVertex(geo, tip, sn, 0.52f, 0.25f, bladeTint);
			geo.vertexCount += 3;
			geo.indices.push_back(static_cast<uint16_t>(vbase));
			geo.indices.push_back(static_cast<uint16_t>(vbase + 1));
			geo.indices.push_back(static_cast<uint16_t>(vbase + 2));
			geo.triangleCount += 1;
		}

		// ---- tier 2: quadratic Bezier blades with twist ---------------------------------------
		for (uint32_t b = 0; b < bezierCount; ++b) {
			const uint32_t h = HashU32(seed ^ (b * 0x7FEB352Du) ^ 0x2545F491u);
			const float az = twoPi * Hash01(h ^ 0xd3a2646cu);
			const float rr = tuftRadius * std::sqrt(Hash01(h ^ 0x165667b1u));
			const float3 base(std::cos(az) * rr, std::sin(az) * rr, -1.5f);
			const float bladeHeight = tuftHeight * (0.60f + 0.45f * Hash01(h ^ 0x9e3779b9u));
			const float w0 = 1.15f + 0.60f * Hash01(h ^ 0xb55a4f09u);
			const float bladeBright = 0.90f + 0.20f * Hash01(h ^ 0x51ed270bu);
			const float bladeWarm = 0.90f + 0.20f * Hash01(h ^ 0x2f3d5a17u);
			const float3 bladeTint(bladeBright * bladeWarm, bladeBright, bladeBright / bladeWarm);
			const float3 dir(std::cos(az), std::sin(az), 0.0f);

			const float reach = 0.25f + 0.27f * Hash01(h ^ 0xfd7046c5u);
			const float apex = 0.92f + 0.13f * Hash01(h ^ 0x846ca68bu);
			const float3 p0 = base;
			const float3 p1 = float3(
				base.x + dir.x * (0.5f * reach) * bladeHeight,
				base.y + dir.y * (0.5f * reach) * bladeHeight,
				base.z + 0.62f * bladeHeight);
			const float3 p2 = float3(
				base.x + dir.x * reach * bladeHeight,
				base.y + dir.y * reach * bladeHeight,
				base.z + apex * bladeHeight);

			const float theta0 = twoPi * Hash01(h ^ 0x7feb352du);
			float dTheta = (40.0f + 35.0f * Hash01(h ^ 0x2f3d5a17u)) * 0.0174533f;
			if ((h & 1u) != 0u)
				dTheta = -dTheta;

			const float levels[4] = { 0.0f, 0.38f, 0.72f, 1.0f };
			const float widths[3] = { 1.0f, 0.68f, 0.32f };
			const uint32_t vbase = geo.vertexCount;

			const auto bezier = [&](float a_t) {
				const float it = 1.0f - a_t;
				return float3(
					it * it * p0.x + 2.0f * it * a_t * p1.x + a_t * a_t * p2.x,
					it * it * p0.y + 2.0f * it * a_t * p1.y + a_t * a_t * p2.y,
					it * it * p0.z + 2.0f * it * a_t * p1.z + a_t * a_t * p2.z);
			};

			for (int j = 0; j < 3; ++j) {
				const float levelT = levels[j];
				const float3 p = BendPhase(bezier(levelT), bendAmp, bladeHeight, levelT);
				const float3 pn = bezier(std::min(levelT + 0.02f, 1.0f));
				const float3 tangent = Normalize3(float3(pn.x - p.x, pn.y - p.y, pn.z - p.z));
				const float theta = theta0 + levelT * dTheta;
				const float3 side(std::cos(theta), std::sin(theta), 0.0f);
				float3 n = Normalize3(Cross3(side, tangent));
				if (n.z < -0.2f)
					n = float3(-n.x, -n.y, -n.z);
				const float3 sn = SoftNormal(n);
				const float3 nLeft = Normalize3(float3(sn.x + side.x * 0.30f, sn.y + side.y * 0.30f, sn.z));
				const float3 nRight = Normalize3(float3(sn.x - side.x * 0.30f, sn.y - side.y * 0.30f, sn.z));
				const float halfWidth = 0.5f * w0 * widths[j];
				const float shade = 0.30f + (0.98f - 0.30f) * levelT;
				PushVertex(geo, float3(p.x + side.x * halfWidth, p.y + side.y * halfWidth, p.z), nLeft, shade, levelT, bladeTint);
				PushVertex(geo, float3(p.x - side.x * halfWidth, p.y - side.y * halfWidth, p.z), nRight, shade, levelT, bladeTint);
			}

			const float3 tipCurve = bezier(1.0f);
			const float3 tipPrev = bezier(0.72f);
			const float3 tipTangent = Normalize3(float3(tipCurve.x - tipPrev.x, tipCurve.y - tipPrev.y, tipCurve.z - tipPrev.z));
			const float thetaTip = theta0 + dTheta;
			const float3 tipSide(std::cos(thetaTip), std::sin(thetaTip), 0.0f);
			float3 tipNormal = Normalize3(Cross3(tipSide, tipTangent));
			if (tipNormal.z < -0.2f)
				tipNormal = float3(-tipNormal.x, -tipNormal.y, -tipNormal.z);
			PushVertex(geo, BendPhase(tipCurve, bendAmp, bladeHeight, 1.0f), SoftNormal(tipNormal), 0.98f, 1.0f, bladeTint);

			geo.vertexCount += 7;
			static const uint16_t kTriangles[15] = { 0, 1, 2, 1, 3, 2, 2, 3, 4, 3, 5, 4, 4, 5, 6 };
			for (uint16_t idx : kTriangles)
				geo.indices.push_back(static_cast<uint16_t>(vbase + idx));
			geo.triangleCount += 5;
		}

		// ---- tier 3: rare tall stalks ----------------------------------------------------------
		for (uint32_t b = 0; b < tallCount; ++b) {
			const uint32_t h = HashU32(seed ^ (b * 0x9E3779B9u) ^ 0x27d4eb2fu);
			const float az = twoPi * Hash01(h ^ 0x68bc21ebu);
			const float rr = tuftRadius * 0.6f * std::sqrt(Hash01(h ^ 0x02e5be93u));
			const float3 base(std::cos(az) * rr, std::sin(az) * rr, -1.5f);
			const float bladeHeight = tuftHeight * (1.15f + 0.30f * Hash01(h ^ 0x9e3779b9u));
			const float w0 = 0.9f + 0.4f * Hash01(h ^ 0xb55a4f09u);
			const float3 dir(std::cos(az), std::sin(az), 0.0f);
			const float3 side(-dir.y, dir.x, 0.0f);

			const uint32_t vbase = geo.vertexCount;
			const float levels[2] = { 0.0f, 0.58f };
			const float widths[2] = { 1.0f, 0.45f };
			for (int j = 0; j < 2; ++j) {
				const float levelT = levels[j];
				const float droop = 0.08f + 0.32f * levelT * levelT;
				const float3 p = BendPhase(float3(
					base.x + dir.x * droop * bladeHeight,
					base.y + dir.y * droop * bladeHeight,
					base.z + bladeHeight * levelT * 0.98f), bendAmp, bladeHeight, levelT);
				const float3 sn = SoftNormal(Normalize3(float3(dir.x * 0.25f, dir.y * 0.25f, 1.0f)));
				const float3 nLeft = Normalize3(float3(sn.x + side.x * 0.30f, sn.y + side.y * 0.30f, sn.z));
				const float3 nRight = Normalize3(float3(sn.x - side.x * 0.30f, sn.y - side.y * 0.30f, sn.z));
				const float halfWidth = 0.5f * w0 * widths[j];
				const float shade = 0.34f + (1.0f - 0.34f) * levelT;
				PushVertex(geo, float3(p.x + side.x * halfWidth, p.y + side.y * halfWidth, p.z), nLeft, shade, levelT);
				PushVertex(geo, float3(p.x - side.x * halfWidth, p.y - side.y * halfWidth, p.z), nRight, shade, levelT);
			}
			const float3 tip = BendPhase(float3(
				base.x + dir.x * 0.42f * bladeHeight,
				base.y + dir.y * 0.42f * bladeHeight,
				base.z + bladeHeight * 0.96f), bendAmp, bladeHeight, 1.0f);
			PushVertex(geo, tip, SoftNormal(Normalize3(float3(dir.x * 0.25f, dir.y * 0.25f, 1.0f))), 1.0f, 1.0f);

			geo.vertexCount += 5;
			static const uint16_t kTriangles[9] = { 0, 1, 2, 1, 3, 2, 2, 3, 4 };
			for (uint16_t idx : kTriangles)
				geo.indices.push_back(static_cast<uint16_t>(vbase + idx));
			geo.triangleCount += 3;
		}

		// ---- mid LOD ring (templates 4..5): 60 wide single-triangle blades = 60 tris, sunk roots ----
		if (t >= 4) {
			for (uint32_t b = 0; b < 60u; ++b) {
				const uint32_t h = HashU32(seed ^ (b * 0x2545F491u) ^ 0x7F4A7C15u);
				const float az = twoPi * Hash01(h ^ 0x68bc21ebu);
				const float rr = tuftRadius * std::sqrt(Hash01(h ^ 0x02e5be93u));
				const float3 base(std::cos(az) * rr, std::sin(az) * rr, -4.0f);
				const float bladeHeight = tuftHeight * (0.55f + 0.45f * Hash01(h ^ 0x9e3779b9u));
				const float tilt = (20.0f + 26.0f * Hash01(h ^ 0x27d4eb2fu)) * 0.0174533f;
				const float width = 6.5f + 3.0f * Hash01(h ^ 0xc2b2ae35u);
				const float bladeBright = 0.90f + 0.20f * Hash01(h ^ 0x85ebca6bu);
				const float bladeWarm = 0.90f + 0.20f * Hash01(h ^ 0xc2b2ae35u);
				const float3 bladeTint(bladeBright * bladeWarm, bladeBright, bladeBright / bladeWarm);
				const float3 dir(std::cos(az), std::sin(az), 0.0f);
				const float3 side(-dir.y, dir.x, 0.0f);
				const float3 tip(
					base.x + dir.x * bladeHeight * std::sin(tilt),
					base.y + dir.y * bladeHeight * std::sin(tilt),
					base.z + bladeHeight * std::cos(tilt));
				const float3 sn = SoftNormal(Normalize3(float3(dir.x * 0.25f, dir.y * 0.25f, 1.0f)));
				const float3 nLeft = Normalize3(float3(sn.x + side.x * 0.25f, sn.y + side.y * 0.25f, sn.z));
				const float3 nRight = Normalize3(float3(sn.x - side.x * 0.25f, sn.y - side.y * 0.25f, sn.z));
				const float halfRoot = width * 0.5f;
				const uint32_t vbase = geo.vertexCount;
				PushVertex(geo, float3(base.x + side.x * halfRoot, base.y + side.y * halfRoot, base.z), nLeft, 0.25f, 0.0f, bladeTint);
				PushVertex(geo, float3(base.x - side.x * halfRoot, base.y - side.y * halfRoot, base.z), nRight, 0.25f, 0.0f, bladeTint);
				PushVertex(geo, tip, sn, 0.92f, 1.0f, bladeTint);
				geo.vertexCount += 3;
				geo.indices.push_back(static_cast<uint16_t>(vbase));
				geo.indices.push_back(static_cast<uint16_t>(vbase + 1));
				geo.indices.push_back(static_cast<uint16_t>(vbase + 2));
				geo.triangleCount += 1;
			}
		}

		// ---- GPU buffers -----------------------------------------------------------------------
		auto vertexBuffer = device->createBuffer(nvrhi::BufferDesc()
				.setByteSize(geo.vertices.size())
				.setCanHaveRawViews(true)
				.setIsAccelStructBuildInput(true)
				.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
				.setDebugName(std::format("Grass Cover Template {} Vertices", t)));
		auto indexBuffer = device->createBuffer(nvrhi::BufferDesc()
				.setByteSize(geo.indices.size() * sizeof(uint16_t))
				.setCanHaveRawViews(true)
				.setIsAccelStructBuildInput(true)
				.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
				.setDebugName(std::format("Grass Cover Template {} Indices", t)));
		if (!vertexBuffer || !indexBuffer)
			return;

		a_commandList->writeBuffer(vertexBuffer, geo.vertices.data(), geo.vertices.size());
		a_commandList->writeBuffer(indexBuffer, geo.indices.data(), geo.indices.size() * sizeof(uint16_t));

		// Descriptor slots: the shading path reads these buffers through the bindless tables.
		auto* vertexTable = sceneGraph->GetVertexDescriptors()->m_DescriptorTable.get();
		auto* triangleTable = sceneGraph->GetTriangleDescriptors()->m_DescriptorTable.get();
		auto vertexHandle = vertexTable->CreateDescriptorHandle(
			nvrhi::BindingSetItem::RawBuffer_SRV(0, vertexBuffer));
		auto indexHandle = triangleTable->CreateDescriptorHandle(
			nvrhi::BindingSetItem::RawBuffer_SRV(0, indexBuffer));
		if (!vertexHandle.IsValid() || !indexHandle.IsValid()) {
			logger::error("[grasscover] template {}: failed to allocate descriptor slots (vertex={}, index={})",
				t, vertexHandle.Get(), indexHandle.Get());
			return;
		}
		// [remake] Read the indices BEFORE moving the handles into the member arrays: reading a
		// moved-from DescriptorHandle returns -1, which truncated to uint16_t as 65535.
		const DescriptorIndex vertexSlot = vertexHandle.Get();
		const DescriptorIndex indexSlot = indexHandle.Get();
		if (vertexSlot < 0 || indexSlot < 0 ||
			vertexSlot >= UINT16_MAX || indexSlot >= UINT16_MAX ||
			static_cast<uint32_t>(vertexSlot) >= vertexTable->GetCapacity() ||
			static_cast<uint32_t>(indexSlot) >= triangleTable->GetCapacity()) {
			logger::error("[grasscover] template {}: invalid descriptor slot vertex={} (cap {}) index={} (cap {})",
				t, vertexSlot, vertexTable->GetCapacity(), indexSlot, triangleTable->GetCapacity());
			return;
		}

		device->writeDescriptorTable(vertexTable->GetDescriptorTable(),
			nvrhi::BindingSetItem::RawBuffer_SRV(vertexSlot, vertexBuffer));
		device->writeDescriptorTable(triangleTable->GetDescriptorTable(),
			nvrhi::BindingSetItem::RawBuffer_SRV(indexSlot, indexBuffer));

		m_TemplateVertexBuffers[t] = vertexBuffer;
		m_TemplateIndexBuffers[t] = indexBuffer;
		m_TemplateVertexSlot[t] = static_cast<uint32_t>(vertexSlot);
		m_TemplateIndexSlot[t] = static_cast<uint32_t>(indexSlot);
		m_TemplateVertexHandles[t] = std::move(vertexHandle);
		m_TemplateIndexHandles[t] = std::move(indexHandle);

		// ---- BLAS ------------------------------------------------------------------------------
		nvrhi::rt::GeometryDesc geometry;
		geometry.geometryType = nvrhi::rt::GeometryType::Triangles;
		geometry.flags = nvrhi::rt::GeometryFlags::Opaque;
		geometry.geometryData.triangles = nvrhi::rt::GeometryTriangles()
			.setIndexBuffer(indexBuffer)
			.setVertexBuffer(vertexBuffer)
			.setIndexFormat(nvrhi::Format::R16_UINT)
			.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
			.setIndexCount(static_cast<uint32_t>(geo.indices.size()))
			.setVertexCount(geo.vertexCount)
			.setVertexStride(kGrassVertexStride);

		nvrhi::rt::AccelStructDesc blasDesc;
		blasDesc.setIsTopLevel(false)
			.setDebugName(std::format("Grass Cover Template {}", t));
		blasDesc.buildFlags = nvrhi::rt::AccelStructBuildFlags::PreferFastTrace;
		blasDesc.bottomLevelGeometries = { geometry };

		m_Templates[t] = device->createAccelStruct(blasDesc);
		if (!m_Templates[t])
			return;

		a_commandList->buildBottomLevelAccelStruct(m_Templates[t], &geometry, 1, nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);

		// ---- mesh registration (shading reads vertex/index buffers + properties through the slot) --
		const uint32_t geometryIndex = meshManager->AllocateGeometryIndex();
		const uint32_t meshIndex = meshManager->AllocateMeshIndex();
		if (geometryIndex == UINT32_MAX || meshIndex == UINT32_MAX)
			return;

		m_TemplateSlot[t] = geometryIndex;

		PropertiesData props{};
		// kTwoSided | kVertexColors | kBackLighting (namespaces are HLSL-only).
		props.ShaderFlags = (1u << 16) | (1u << 12) | (1u << 18);
		props.AlphaFlags = 0;
		props.WaterFlags = 0;
		props.AlphaThreshold = 0;
		props.Alpha = 0;
		meshManager->WritePropertiesData(meshIndex, props);

		MeshData meshData(
			static_cast<uint16_t>(indexSlot),
			static_cast<uint16_t>(vertexSlot),
			vertexDesc,
			static_cast<uint16_t>(geo.vertexCount),
			static_cast<uint16_t>(geo.triangleCount),
			static_cast<uint16_t>(8), // MeshType::GrassCover
			0,
			static_cast<uint16_t>(meshIndex),
			0,
			0,
			0,
			m_PaletteMaterial,
			UINT32_MAX,
			0,
			0);
		meshManager->WriteMeshData(geometryIndex, meshData);

		logger::info("[grasscover] template {} (static archetype, {}): {} verts, {} tris, height={:.2f} radius={:.2f}", t, t >= 4 ? "mid LOD" : "near", geo.vertexCount, geo.triangleCount, tuftHeight, tuftRadius);

	}

	m_Initialized = true;
}

void GrassCoverSpawner::BuildPipeline()
{
	auto* device = Renderer::GetSingleton()->GetDevice();

	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

	nvrhi::BindingLayoutDesc layoutDesc;
	layoutDesc.visibility = nvrhi::ShaderType::Compute;
	layoutDesc.bindings = {
		nvrhi::BindingLayoutItem::VolatileConstantBuffer(0),
		nvrhi::BindingLayoutItem::RayTracingAccelStruct(0),
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1),
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2),
		nvrhi::BindingLayoutItem::RawBuffer_SRV(3),
		nvrhi::BindingLayoutItem::RawBuffer_SRV(4),
		nvrhi::BindingLayoutItem::RawBuffer_SRV(5),
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6), // ClusterTriOffsets
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(7), // ClusterTriMap
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(8), // ExclusionMap
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(9), // Heightfield Clipmap 0
		nvrhi::BindingLayoutItem::StructuredBuffer_SRV(10), // Heightfield Clipmap 1
		nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0),
		nvrhi::BindingLayoutItem::RawBuffer_UAV(1)
	};
	m_BindingLayout = device->createBindingLayout(layoutDesc);
	if (!m_BindingLayout) {
		logger::error("[grasscover] failed to create binding layout");
		return;
	}

	// [remake][grasscover] A compute pipeline needs a cs_6_x shader object, not a lib_6_x shader library:
	// submitting a library entry to ID3D12Device::CreateComputePipelineState crashes inside nvapi64_impl.dll.
	winrt::com_ptr<IDxcBlob> shaderBlob;
	ShaderUtils::CompileShader(shaderBlob, L"data/shaders/pathtracer/GrassCoverSpawn.cs.hlsl", {}, ShaderStage::Compute, L"Main");
	if (!shaderBlob) {
		logger::error("[grasscover] failed to compile GrassCoverSpawn.cs.hlsl");
		return;
	}
	// No NVAPI shader-extension slot is registered, so NVRHI uses the plain D3D12 compute pipeline path.
	m_ComputeShader = device->createShader({ nvrhi::ShaderType::Compute, "", "Main" }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
	if (!m_ComputeShader) {
		logger::error("[grasscover] Main compute entry point missing");
		return;
	}

	nvrhi::ComputePipelineDesc pipelineDesc;
	pipelineDesc.setComputeShader(m_ComputeShader);
	pipelineDesc.addBindingLayout(m_BindingLayout);
	pipelineDesc.addBindingLayout(sceneGraph->GetTriangleDescriptors()->m_Layout);
	pipelineDesc.addBindingLayout(sceneGraph->GetVertexDescriptors()->m_Layout);
	m_ComputePipeline = device->createComputePipeline(pipelineDesc);
	if (!m_ComputePipeline)
		logger::error("[grasscover] failed to create compute pipeline");
}

void GrassCoverSpawner::EnsureInitialized(nvrhi::ICommandList* a_commandList)
{
	if (m_Initialized || m_Active)
		return;
	if (!WantsGrassCover())
		return;
	if (!CreateBuffers())
		return;

	BuildTemplates(a_commandList);
	BuildPipeline();

	m_Active = m_Initialized && m_ComputePipeline != nullptr;
	logger::info("[grasscover] spawner {} ({} templates, {} instances max)",
		m_Active ? "ready" : "INACTIVE", kTemplateCount, kMaxInstances);
}

void GrassCoverSpawner::RebuildStaticExclusion(int32_t a_originX, int32_t a_originY, uint32_t& a_outPreferredTriCount)
{
	std::fill(m_StaticExclusion.begin(), m_StaticExclusion.end(), 0.0f);
	a_outPreferredTriCount = 0;

	// [remake] One-shot diagnostic for the user-marked WhiterunExterior15 bald spot.
	static constexpr float kProbeX = 15340.7f;
	static constexpr float kProbeY = -14318.1f;
	const int32_t probeX = static_cast<int32_t>(std::floor(kProbeX / kExclusionCellStep)) - a_originX;
	const int32_t probeY = static_cast<int32_t>(std::floor(kProbeY / kExclusionCellStep)) - a_originY;
	const bool probeInside = probeX >= 0 && probeY >= 0 && probeX < static_cast<int32_t>(kExclusionGridSize) && probeY < static_cast<int32_t>(kExclusionGridSize);
	const size_t probeIndex = probeInside ? static_cast<size_t>(probeY) * kExclusionGridSize + probeX : 0u;
	std::string probeSource = "none";
	const auto noteProbeSource = [&](size_t a_index, const std::string& a_source) {
		if (probeInside && a_index == probeIndex)
			probeSource = a_source;
	};

	const auto stampCircle = [&](float a_wx, float a_wy, float a_radius, float a_value, const std::string& a_probeSource) {
		const float minX = a_wx - a_radius;
		const float maxX = a_wx + a_radius;
		const float minY = a_wy - a_radius;
		const float maxY = a_wy + a_radius;
		const int32_t gx0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minX / kExclusionCellStep)) - a_originX);
		const int32_t gx1 = std::min<int32_t>(static_cast<int32_t>(kExclusionGridSize) - 1, static_cast<int32_t>(std::floor(maxX / kExclusionCellStep)) - a_originX);
		const int32_t gy0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minY / kExclusionCellStep)) - a_originY);
		const int32_t gy1 = std::min<int32_t>(static_cast<int32_t>(kExclusionGridSize) - 1, static_cast<int32_t>(std::floor(maxY / kExclusionCellStep)) - a_originY);
		const float r2 = a_radius * a_radius;
		for (int32_t gy = gy0; gy <= gy1; ++gy) {
			const float cy = (static_cast<float>(a_originY + gy) + 0.5f) * kExclusionCellStep;
			const float dy = cy - a_wy;
			for (int32_t gx = gx0; gx <= gx1; ++gx) {
				const float cx = (static_cast<float>(a_originX + gx) + 0.5f) * kExclusionCellStep;
				const float dx = cx - a_wx;
				if (dx * dx + dy * dy <= r2) {
					const size_t idx = static_cast<size_t>(gy) * kExclusionGridSize + static_cast<size_t>(gx);
					m_StaticExclusion[idx] = std::max(m_StaticExclusion[idx], a_value);
					noteProbeSource(idx, a_probeSource);
				}
			}
		}
	};

	const auto pointInTri2D = [](float px, float py, float ax, float ay, float bx, float by, float cx, float cy) -> bool {
		const float d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
		const float d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
		const float d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
		const bool hasNeg = (d1 < 0.0f) || (d2 < 0.0f) || (d3 < 0.0f);
		const bool hasPos = (d1 > 0.0f) || (d2 > 0.0f) || (d3 > 0.0f);
		return !(hasNeg && hasPos);
	};

	const auto distSegSq2D = [](float px, float py, float ax, float ay, float bx, float by) -> float {
		const float abx = bx - ax;
		const float aby = by - ay;
		const float lenSq = abx * abx + aby * aby;
		float t = lenSq > 1e-6f ? ((px - ax) * abx + (py - ay) * aby) / lenSq : 0.0f;
		t = std::clamp(t, 0.0f, 1.0f);
		const float dx = px - (ax + t * abx);
		const float dy = py - (ay + t * aby);
		return dx * dx + dy * dy;
	};

	const auto stampExclusionTri = [&](const RE::NiPoint3& v0, const RE::NiPoint3& v1, const RE::NiPoint3& v2, float core = 36.0f, float halo = 48.0f, const std::string& a_probeSource = "NavMesh kPreferred") {
		const float area = (v1.x - v0.x) * (v2.y - v0.y) - (v1.y - v0.y) * (v2.x - v0.x);
		if (!std::isfinite(area) || std::abs(area) < 0.001f)
			return;
		const float minX = std::min({ v0.x, v1.x, v2.x }) - halo;
		const float maxX = std::max({ v0.x, v1.x, v2.x }) + halo;
		const float minY = std::min({ v0.y, v1.y, v2.y }) - halo;
		const float maxY = std::max({ v0.y, v1.y, v2.y }) + halo;
		const int32_t gx0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minX / kExclusionCellStep)) - a_originX);
		const int32_t gx1 = std::min<int32_t>(static_cast<int32_t>(kExclusionGridSize) - 1, static_cast<int32_t>(std::floor(maxX / kExclusionCellStep)) - a_originX);
		const int32_t gy0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minY / kExclusionCellStep)) - a_originY);
		const int32_t gy1 = std::min<int32_t>(static_cast<int32_t>(kExclusionGridSize) - 1, static_cast<int32_t>(std::floor(maxY / kExclusionCellStep)) - a_originY);
		const float kCoreSq = core * core;
		const float kHaloSq = halo * halo;
		for (int32_t gy = gy0; gy <= gy1; ++gy) {
			const float cy = (static_cast<float>(a_originY + gy) + 0.5f) * kExclusionCellStep;
			for (int32_t gx = gx0; gx <= gx1; ++gx) {
				const float cx = (static_cast<float>(a_originX + gx) + 0.5f) * kExclusionCellStep;
				const size_t idx = static_cast<size_t>(gy) * kExclusionGridSize + static_cast<size_t>(gx);
				if (pointInTri2D(cx, cy, v0.x, v0.y, v1.x, v1.y, v2.x, v2.y)) {
					m_StaticExclusion[idx] = 1.0f;
					noteProbeSource(idx, a_probeSource);
				} else {
					const float d0 = distSegSq2D(cx, cy, v0.x, v0.y, v1.x, v1.y);
					const float d1 = distSegSq2D(cx, cy, v1.x, v1.y, v2.x, v2.y);
					const float d2 = distSegSq2D(cx, cy, v2.x, v2.y, v0.x, v0.y);
					const float minDistSq = std::min({ d0, d1, d2 });
					if (minDistSq <= kCoreSq) {
						m_StaticExclusion[idx] = 1.0f;
						noteProbeSource(idx, a_probeSource);
					} else if (minDistSq <= kHaloSq) {
						m_StaticExclusion[idx] = std::max(m_StaticExclusion[idx], 0.45f);
						noteProbeSource(idx, a_probeSource);
					}
				}
			}
		}
	};

	auto* tes = RE::TES::GetSingleton();
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player)
		return;

	// 1. NavMesh preferred paths & door portals in nearby cells.
	tes->ForEachCellInRange(player, 3200.0f, [&](RE::TESObjectCELL* a_cell) {
		if (!a_cell)
			return;
		auto* navArray = a_cell->GetRuntimeData().navMeshes;
		if (!navArray)
			return;
		for (const auto& navPtr : navArray->navMeshes) {
			auto* nav = navPtr.get();
			if (!nav || nav->vertices.empty() || nav->triangles.empty())
				continue;
			const uint32_t vCount = nav->vertices.size();
			const uint32_t tCount = nav->triangles.size();
			for (uint32_t ti = 0; ti < tCount; ++ti) {
				const auto& tri = nav->triangles[ti];
				if (tri.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted))
					continue;
				if (!tri.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kPreferred))
					continue;
				if (tri.vertices[0] < vCount && tri.vertices[1] < vCount && tri.vertices[2] < vCount) {
					++a_outPreferredTriCount;
					stampExclusionTri(
						nav->vertices[tri.vertices[0]].location,
						nav->vertices[tri.vertices[1]].location,
						nav->vertices[tri.vertices[2]].location, 36.0f, 48.0f, "NavMesh kPreferred");
				}
			}
			for (const auto& dp : nav->doorPortals) {
				const uint16_t ti = dp.owningTriangleIndex;
				if (ti >= tCount)
					continue;
				const auto& tri = nav->triangles[ti];
				if (tri.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted))
					continue;
				if (tri.vertices[0] < vCount && tri.vertices[1] < vCount && tri.vertices[2] < vCount) {
					++a_outPreferredTriCount;
					stampExclusionTri(
						nav->vertices[tri.vertices[0]].location,
						nav->vertices[tri.vertices[1]].location,
						nav->vertices[tri.vertices[2]].location, 36.0f, 48.0f, "NavMesh doorPortal");
				}
			}
		}
	});

	uint32_t roadRefCount = 0;
	uint32_t cropRefCount = 0;

	// Project the six faces of the scaled, rotated model box. A buried section of
	// a road still blocks grass even when the terrain is the first ray hit.
	const auto stampRoad = [&](RE::TESObjectREFR* ref, const RE::TESBoundObject& base, const char* path) {
		const char* edid = base.GetFormEditorID();
		const auto hasWord = [](const std::string& s, const char* w) {
			return s.find(w) != std::string::npos;
		};
		auto toLower = [](const char* s) {
			std::string out(s ? s : "");
			for (auto& c : out)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return out;
		};
		const std::string lowEdid = toLower(edid);
		const std::string lowPath = toLower(path);
		const auto anyContains = [&](const char* w) {
			return hasWord(lowEdid, w) || hasWord(lowPath, w);
		};
		if (anyContains("sign") || anyContains("post") || anyContains("lamp") || anyContains("lantern") ||
			anyContains("marker") || anyContains("cart") || anyContains("wagon") || anyContains("fence") ||
			anyContains("wall") || anyContains("ruin"))
			return;
		if (!anyContains("road") && !anyContains("bridge") && !anyContains("cobble") &&
			!anyContains("walkway") && !anyContains("dock") && !anyContains("pier"))
			return;
		// [remake] A curved road's model OBB includes its empty outside corner and can erase
		// tens of metres of meadow. Curved roads are rejected by their landscape layer mask
		// and NavMesh preferred triangles instead of the rectangular model bound.
		if (anyContains("roadcurve"))
			return;

		const auto* root = ref->Get3D();
		const auto& lo = base.boundData.boundMin;
		const auto& hi = base.boundData.boundMax;
		const float scale = root ? root->world.scale : ref->GetScale();
		const float w = (hi.x - lo.x) * scale;
		const float l = (hi.y - lo.y) * scale;
		if (!root || hi.x <= lo.x || hi.y <= lo.y || w >= 4000.0f || l >= 4000.0f)
			return;

		RE::NiPoint3 corners[8];
		for (unsigned i = 0; i < 8; ++i)
			corners[i] = root->world * RE::NiPoint3{float(i & 1 ? hi.x : lo.x),
				float(i & 2 ? hi.y : lo.y), float(i & 4 ? hi.z : lo.z)};
		static constexpr unsigned faces[6][4] = {
			{0,1,3,2}, {4,5,7,6}, {0,1,5,4}, {2,3,7,6}, {0,2,6,4}, {1,3,7,5}
		};
		const float maxDimension = std::max(w, l);
		const float padHard = maxDimension > 1024.0f ? 20.0f : 28.0f;
		const float padSoft = maxDimension > 1024.0f ? 40.0f : 64.0f;
		const std::string roadSource = std::format("roadRef EditorID='{}' name='{}' model='{}' formID=0x{:08X} OBB=({:.1f}x{:.1f}) padHard={:.1f} padSoft={:.1f}",
			edid ? edid : "", base.GetName() ? base.GetName() : "", path ? path : "", ref->formID, w, l, padHard, padSoft);
		for (const auto& f : faces) {
			stampExclusionTri(corners[f[0]], corners[f[1]], corners[f[2]], padHard, padSoft, roadSource);
			stampExclusionTri(corners[f[0]], corners[f[2]], corners[f[3]], padHard, padSoft, roadSource);
		}
		++roadRefCount;
	};

	// 2. Farm crops/planters/soil and doors/furniture/idle markers.
	static constexpr const char* kCropSubstrings[] = {
		"cabbage", "leek", "potato", "wheat", "gourd", "carrot", "tomato", "planter", "soil"
	};
	const auto containsCrop = [](const char* a_str) -> bool {
		if (!a_str || !a_str[0])
			return false;
		std::string lower(a_str);
		for (auto& c : lower)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		for (const char* sub : kCropSubstrings) {
			if (lower.find(sub) != std::string::npos)
				return true;
		}
		return false;
	};

	tes->ForEachReferenceInRange(player, 3200.0f, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref || a_ref->IsDeleted() || a_ref->IsDisabled())
			return RE::BSContainer::ForEachResult::kContinue;
		auto* base = a_ref->GetBaseObject();
		if (!base)
			return RE::BSContainer::ForEachResult::kContinue;

		const auto pos = a_ref->GetPosition();
		const auto ft = base->GetFormType();
		if (ft == RE::FormType::Door || ft == RE::FormType::Furniture || ft == RE::FormType::IdleMarker) {
			const bool oversized = ft == RE::FormType::Furniture || ft == RE::FormType::IdleMarker;
			const float radius = oversized ? 65.0f : 110.0f;
			const char* kind = ft == RE::FormType::Door ? "Door" : (ft == RE::FormType::Furniture ? "Furniture" : "IdleMarker");
			const float distance = std::sqrt((pos.x - kProbeX) * (pos.x - kProbeX) + (pos.y - kProbeY) * (pos.y - kProbeY));
			stampCircle(pos.x, pos.y, radius, 1.0f, std::format("{} EditorID='{}' distance={:.1f} radius={:.1f}",
				kind, base->GetFormEditorID() ? base->GetFormEditorID() : "", distance, radius));
			return RE::BSContainer::ForEachResult::kContinue;
		}
		if (ft == RE::FormType::Static || ft == RE::FormType::MovableStatic) {
			if (auto* model = base->As<RE::TESModel>())
				stampRoad(a_ref, *base, model->GetModel());
		}
		bool isCrop = containsCrop(base->GetName()) || containsCrop(base->GetFormEditorID());
		if (!isCrop) {
			if (auto* model = base->As<RE::TESModel>())
				isCrop = containsCrop(model->GetModel());
		}
		if (isCrop) {
			const float distance = std::sqrt((pos.x - kProbeX) * (pos.x - kProbeX) + (pos.y - kProbeY) * (pos.y - kProbeY));
			stampCircle(pos.x, pos.y, 105.0f, 1.0f, std::format("cropRef EditorID='{}' distance={:.1f} radius=105.0",
				base->GetFormEditorID() ? base->GetFormEditorID() : "", distance));
			++cropRefCount;
		}

		return RE::BSContainer::ForEachResult::kContinue;
	});

	if (probeInside)
		logger::info("[grasscover] BaldSpotProbe x={} y={} origin=({},{}) cell=({},{}) ExclusionMap={:.6f} source={}",
			kProbeX, kProbeY, a_originX, a_originY, probeX, probeY, m_StaticExclusion[probeIndex], probeSource);

	static uint32_t s_lastNav = UINT32_MAX;
	static uint32_t s_lastRoad = UINT32_MAX;
	static uint32_t s_lastCrop = UINT32_MAX;
	if (a_outPreferredTriCount != s_lastNav || roadRefCount != s_lastRoad || cropRefCount != s_lastCrop) {
		s_lastNav = a_outPreferredTriCount;
		s_lastRoad = roadRefCount;
		s_lastCrop = cropRefCount;
		logger::info("[grasscover] ExclusionMap rebuilt: navTris={}, roadRefs={}, cropRefs={}",
			a_outPreferredTriCount, roadRefCount, cropRefCount);
	}
}

void GrassCoverSpawner::UpdateExclusionMap(nvrhi::ICommandList* a_commandList, const float3& a_eye)
{
	if (!m_ExclusionBuffer)
		return;
	if (a_eye.x * a_eye.x + a_eye.y * a_eye.y < 1.0f)
		return;

	const int32_t camCellX = static_cast<int32_t>(std::floor(a_eye.x / kExclusionCellStep));
	const int32_t camCellY = static_cast<int32_t>(std::floor(a_eye.y / kExclusionCellStep));
	const int32_t originX = camCellX - static_cast<int32_t>(kExclusionGridSize / 2);
	const int32_t originY = camCellY - static_cast<int32_t>(kExclusionGridSize / 2);

	auto* player = RE::PlayerCharacter::GetSingleton();
	RE::TESObjectCELL* curCell = player ? player->GetParentCell() : nullptr;

	const bool periodicRecheck = (++m_ExclusionCheckCounter % 60u) == 0u;
	if (!m_HasExclusionOrigin ||
		std::abs(originX - m_ExclusionOriginX) > 1 ||
		std::abs(originY - m_ExclusionOriginY) > 1 ||
		curCell != m_ExclusionLastCell ||
		periodicRecheck) {
		m_ExclusionOriginX = originX;
		m_ExclusionOriginY = originY;
		m_ExclusionLastCell = curCell;
		m_HasExclusionOrigin = true;
		uint32_t preferredTriCount = 0;
		RebuildStaticExclusion(m_ExclusionOriginX, m_ExclusionOriginY, preferredTriCount);
		m_LastPreferredTriCount = preferredTriCount;
		a_commandList->writeBuffer(m_ExclusionBuffer, m_StaticExclusion.data(), kExclusionCellCount * sizeof(float));
	}
}

void GrassCoverSpawner::Execute(nvrhi::ICommandList* a_commandList, nvrhi::rt::IAccelStruct* a_sceneTlas)
{
	m_HasSpawned = false;
	EnsureInitialized(a_commandList);
	if (!m_Active || !a_sceneTlas || !m_ComputePipeline) {
		return;
	}

	auto* device = Renderer::GetSingleton()->GetDevice();

	GrassCoverConstants constants{};
	const auto eye = Util::Adapter::GetCameraEyePosition();
	static const auto s_startTime = std::chrono::steady_clock::now();
	const double elapsed = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - s_startTime).count();
	const float timeSeconds = static_cast<float>(std::fmod(elapsed, 6283.18530718));

	float windStrength = 0.0f, timerScale = 0.0f;
	Util::Adapter::GetGrassWindParams(windStrength, timerScale);
	float2 windDirXY(1.0f, 0.0f);
	if (auto grid = RemakeWeather::windGrid.load()) {
		const auto flow = grid->Sample(eye.x, eye.y, eye.z);
		const float len = std::sqrt(flow.x * flow.x + flow.y * flow.y);
		if (len > 1e-4f)
			windDirXY = float2(flow.x / len, flow.y / len);
	}

	// [remake] Ring-1 frustum culling direction: the columns of NiCamera::world.rotate are
	// [forward, up, right] (see McpNpcTools::CameraForward, the same vector skyrim_look_at
	// uses), so forward is the POSITIVE first column. Negating it culled Ring 1 in front of
	// the camera and spawned it behind (e3_step3 screenshots). Cosine margin 0.0 keeps the
	// whole front hemisphere, so ultrawide edges and fast turns never pop Ring 1 in/out.
	float3 camPos(eye.x, eye.y, eye.z);
	float3 camForward(0.0f, 1.0f, 0.0f);
	if (auto* worldCamera = RE::Main::WorldRootCamera()) {
		// Eye position (world.translate of the render camera), not the player's feet, so the
		// shader terrain-occlusion segment starts at eye height.
		camPos = float3(worldCamera->world.translate.x, worldCamera->world.translate.y, worldCamera->world.translate.z);
		const auto& rot = worldCamera->world.rotate;
		camForward = float3(rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]);
		const float len = std::sqrt(camForward.x * camForward.x + camForward.y * camForward.y + camForward.z * camForward.z);
		camForward = len > 1e-6f ? float3(camForward.x / len, camForward.y / len, camForward.z / len) : float3(0.0f, 1.0f, 0.0f);
	}
	constants.CameraPos = float4(camPos.x, camPos.y, camPos.z, timeSeconds);
	constants.CameraForward = float4(camForward.x, camForward.y, camForward.z, 0.28f);
	float waterZ = 0.0f;
	float waterValid = 0.0f;
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		if (auto* cell = player->GetParentCell()) {
			float wz = 0.0f;
			if (cell->GetWaterHeight(RE::NiPoint3(camPos.x, camPos.y, camPos.z), wz)) {
				waterZ = wz;
				waterValid = 1.0f;
			}
		}
	}
	constants.Ring2Params = float4(0.32f, waterZ, waterValid, 0.0f);
	// [remake][grasscover] Calendar-driven season: continuous day-of-year -> smooth cyclic 4-weight blend.
	int seasonMode = 0;
	if (auto* scene = Scene::GetSingleton())
		seasonMode = std::clamp(scene->m_Settings.ExperimentalSettings.GrassSeasonMode, 0, 4);
	float dayOfYear = 265.0f;
	int calMonth = -1;
	int calDay = 0;
	if (seasonMode == 0) {
		if (auto* cal = RE::Calendar::GetSingleton()) {
			const uint32_t month = std::min<uint32_t>(cal->GetMonth(), 11u);
			const float rawDay = cal->GetDay();
			const int day = std::clamp(static_cast<int>(std::floor(rawDay)), 1, static_cast<int>(RE::Calendar::DAYS_IN_MONTH[month]));
			const float frac = std::clamp(rawDay - std::floor(rawDay), 0.0f, 1.0f);
			int doy = day - 1;
			for (uint32_t m = 0; m < month; ++m)
				doy += RE::Calendar::DAYS_IN_MONTH[m];
			dayOfYear = static_cast<float>(doy) + frac;
			calMonth = static_cast<int>(month);
			calDay = day;
		}
	} else {
		static constexpr float kManualDoy[4] = { 100.0f, 185.0f, 265.0f, 15.0f };
		dayOfYear = kManualDoy[std::clamp(seasonMode, 1, 4) - 1];
	}
	const float doyWrapped = std::fmod(std::fmod(dayOfYear, 365.0f) + 365.0f, 365.0f);
	static constexpr float kSeasonCenters[4] = { 90.0f, 180.0f, 270.0f, 0.0f }; // spring, summer, autumn, winter
	float sw[4] = {};
	float swSum = 0.0f;
	for (int k = 0; k < 4; ++k) {
		float d = std::fabs(doyWrapped - kSeasonCenters[k]);
		d = std::min(d, 365.0f - d);
		sw[k] = std::clamp(1.0f - d / 90.0f, 0.0f, 1.0f);
		swSum += sw[k];
	}
	if (swSum <= 1e-5f) { sw[2] = 1.0f; swSum = 1.0f; }
	for (int k = 0; k < 4; ++k)
		sw[k] /= swSum;
	const float frostBase = std::clamp(sw[3] * 1.0f + sw[2] * 0.20f + sw[0] * 0.08f, 0.0f, 1.0f);
	const float snowFlatten = std::clamp(sw[3] + sw[2] * 0.15f, 0.0f, 1.0f);
	const float heightScaleMul = 0.95f * sw[0] + 1.10f * sw[1] + 1.05f * sw[2] + 0.74f * sw[3];
	constants.SeasonWeights = float4(sw[0], sw[1], sw[2], sw[3]);
	constants.SeasonParams = float4(frostBase, snowFlatten, heightScaleMul, doyWrapped / 365.0f);
	if ((Renderer::GetSingleton()->GetFrameIndex() % 300) == 0) {
		logger::info("[GrassCover] camPos=({:.1f},{:.1f},{:.1f}) camFwd=({:.3f},{:.3f},{:.3f})",
			camPos.x, camPos.y, camPos.z, camForward.x, camForward.y, camForward.z);
		logger::info("[GrassCover] seasonMode={} month={} day={} doy={:.1f} weights=({:.2f},{:.2f},{:.2f},{:.2f}) frost={:.2f} flat={:.2f}",
			seasonMode, calMonth, calDay, doyWrapped, sw[0], sw[1], sw[2], sw[3], frostBase, snowFlatten);
	}
	UpdateExclusionMap(a_commandList, float3(eye.x, eye.y, eye.z));
	constants.WindDir = float4(windDirXY.x, windDirXY.y, std::max(windStrength, 0.0f), 110.0f + 90.0f * timerScale);
	constants.PrevWindDir = m_HasPrevWind
		? m_PrevWindDir
		: float4(windDirXY.x, windDirXY.y, std::max(windStrength, 0.0f), timeSeconds);
	m_PrevWindDir = float4(windDirXY.x, windDirXY.y, std::max(windStrength, 0.0f), timeSeconds);
	m_HasPrevWind = true;
	// x = world radius, y = cell step, z/w = fade ring. 256 cells x 20 units = 5120 u across (~36.5 m radius).
	constants.GridParams = float4(2560.0f, 20.0f, 1850.0f, 2560.0f);
	constants.ClipmapParams = HeightfieldClipmap::GetSingleton()->GetParams();
	constants.PaletteCount = std::max(m_PaletteCount, 1u);
	constants.MaxInstances = kMaxInstances;
	constants.FrameIndex = static_cast<uint32_t>(Renderer::GetSingleton()->GetFrameIndex());
	constants.ExclusionOriginX = m_ExclusionOriginX;
	constants.ExclusionOriginY = m_ExclusionOriginY;
	constants.ExclusionCellStep = kExclusionCellStep;
	constants.ExclusionGridSize = kExclusionGridSize;

	// Gather up to 16 nearest living actors (slot 0 = player) with previous-frame positions for NRD.
	struct TrampleEntry {
		uint32_t formID;
		float4 posRad;
		float distSq;
	};
	std::vector<TrampleEntry> candidates;
	candidates.reserve(32);

	const auto getActorRadius = [](RE::Actor* a_actor) -> float {
		if (!a_actor)
			return 48.0f;
		if (a_actor->IsOnMount() || a_actor->GetScale() >= 1.25f)
			return 72.0f;
		if (auto* race = a_actor->GetRace()) {
			const char* edid = race->GetFormEditorID();
			if (edid && edid[0]) {
				std::string lower(edid);
				for (auto& c : lower)
					c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				if (lower.find("horse") != std::string::npos ||
					lower.find("mammoth") != std::string::npos ||
					lower.find("giant") != std::string::npos ||
					lower.find("dragon") != std::string::npos ||
					lower.find("bear") != std::string::npos ||
					lower.find("troll") != std::string::npos) {
					return 72.0f;
				}
			}
		}
		return 48.0f;
	};

	auto* player = RE::PlayerCharacter::GetSingleton();
	if (player && !player->IsDead()) {
		const auto p = player->GetPosition();
		candidates.push_back({ player->GetFormID(), float4(p.x, p.y, p.z, getActorRadius(player)), 0.0f });
	}
	if (auto* procLists = RE::ProcessLists::GetSingleton()) {
		constexpr float kMaxRangeSq = 2600.0f * 2600.0f;
		const auto addList = [&](const RE::BSTArray<RE::ActorHandle>& a_handles) {
			for (const auto& handle : a_handles) {
				if (auto actor = handle.get()) {
					if (actor.get() == player || actor->IsDeleted() || actor->IsDisabled() || actor->IsDead())
						continue;
					const auto p = actor->GetPosition();
					const float dx = p.x - eye.x;
					const float dy = p.y - eye.y;
					const float dz = p.z - eye.z;
					const float d2 = dx * dx + dy * dy + dz * dz;
					if (d2 <= kMaxRangeSq)
						candidates.push_back({ actor->GetFormID(), float4(p.x, p.y, p.z, getActorRadius(actor.get())), d2 });
				}
			}
		};
		addList(procLists->highActorHandles);
		addList(procLists->middleHighActorHandles);
	}
	if (candidates.size() > 1) {
		const size_t startIdx = (player && !player->IsDead()) ? 1u : 0u;
		std::sort(candidates.begin() + startIdx, candidates.end(),
			[](const TrampleEntry& a, const TrampleEntry& b) { return a.distSq < b.distSq; });
	}

	const uint32_t trampleCount = static_cast<uint32_t>(std::min<size_t>(candidates.size(), kMaxTrampleActors));
	std::unordered_map<uint32_t, float4> nextPrevMap;
	nextPrevMap.reserve(trampleCount);
	for (uint32_t i = 0; i < trampleCount; ++i) {
		const auto& c = candidates[i];
		constants.TrampleActors[i] = c.posRad;
		if (auto it = m_PrevTrampleActorMap.find(c.formID); it != m_PrevTrampleActorMap.end())
			constants.PrevTrampleActors[i] = it->second;
		else
			constants.PrevTrampleActors[i] = c.posRad;
		nextPrevMap[c.formID] = c.posRad;
	}
	m_PrevTrampleActorMap = std::move(nextPrevMap);
	constants.TrampleActorCount = trampleCount;
	for (uint32_t i = 0; i < kPaletteSlots; ++i)
		constants.Palette[i] = i < m_PaletteCount ? m_PaletteColors[i] : float4(0.24f, 0.20f, 0.09f, 1.0f);

	for (uint32_t i = 0; i < kTemplateCount; ++i) {
		const uint64_t address = m_Templates[i] ? m_Templates[i]->getDeviceAddress() : 0ull;
		constants.TemplateData[i] = uint4(
			static_cast<uint32_t>(address & 0xFFFFFFFFull),
			static_cast<uint32_t>(address >> 32),
			m_TemplateSlot[i],
			0u);
	}
	{
		static bool s_loggedBlas = false;
		if (!s_loggedBlas) {
			s_loggedBlas = true;
			logger::info("[grasscover] template BLAS VAs: [0]=0x{:X} [1]=0x{:X} [2]=0x{:X} [3]=0x{:X}",
				m_Templates[0] ? m_Templates[0]->getDeviceAddress() : 0ull,
				m_Templates[1] ? m_Templates[1]->getDeviceAddress() : 0ull,
				m_Templates[2] ? m_Templates[2]->getDeviceAddress() : 0ull,
				m_Templates[3] ? m_Templates[3]->getDeviceAddress() : 0ull);
		}
	}

	a_commandList->writeBuffer(m_ConstantBuffer, &constants, sizeof(constants));

	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	auto* clusterMgr = ClusterManager::GetSingleton();
	const uint64_t triMapVer = clusterMgr->GetTriMapVersion();
		auto* clipmap = HeightfieldClipmap::GetSingleton();
		auto* cascade0 = clipmap->GetCascadeBuffer(0);
		auto* cascade1 = clipmap->GetCascadeBuffer(1);
		if (!cascade0 || !cascade1)
			return;
		if (m_BoundTlas != a_sceneTlas || triMapVer != m_ClusterTriMapVersion || !m_BindingSet ||
			m_BoundCascade0 != cascade0 || m_BoundCascade1 != cascade1) {
		nvrhi::BindingSetDesc setDesc;
		setDesc.bindings = {
			nvrhi::BindingSetItem::ConstantBuffer(0, m_ConstantBuffer),
			nvrhi::BindingSetItem::RayTracingAccelStruct(0, a_sceneTlas),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(1, sceneGraph->GetInstanceBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(2, sceneGraph->GetMeshBuffer()),
			nvrhi::BindingSetItem::RawBuffer_SRV(3, sceneGraph->GetMeshSlotRemapBuffer()),
			nvrhi::BindingSetItem::RawBuffer_SRV(4, sceneGraph->GetPropertiesBuffer()),
			nvrhi::BindingSetItem::RawBuffer_SRV(5, sceneGraph->GetMaterialBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(6, clusterMgr->GetClusterTriOffsetsBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(7, clusterMgr->GetClusterTriMapBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(8, m_ExclusionBuffer),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(9, cascade0),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(10, cascade1),
			nvrhi::BindingSetItem::StructuredBuffer_UAV(0, m_MetaBuffer),
			nvrhi::BindingSetItem::RawBuffer_UAV(1, m_InstanceBuffer)
		};
		m_BindingSet = device->createBindingSet(setDesc, m_BindingLayout);
		m_BoundTlas = a_sceneTlas;
		m_ClusterTriMapVersion = triMapVer;
		m_BoundCascade0 = cascade0;
		m_BoundCascade1 = cascade1;
	}
	if (!m_BindingSet)
		return;

	DredMarkers::Begin(a_commandList, "Grass Cover Spawn");
	a_commandList->setComputeState(nvrhi::ComputeState()
		.setPipeline(m_ComputePipeline)
		.addBindingSet(m_BindingSet)
		.addBindingSet(sceneGraph->GetTriangleDescriptors()->m_DescriptorTable->GetDescriptorTable())
		.addBindingSet(sceneGraph->GetVertexDescriptors()->m_DescriptorTable->GetDescriptorTable()));
	a_commandList->dispatch(kMaxInstances / kVerticesPerThread, 1, 1);
	DredMarkers::End(a_commandList);
	m_HasSpawned = true;
}
