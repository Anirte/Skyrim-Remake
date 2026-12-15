#include "Core/Mesh/MergedInstanceMesh.h"
#include "Weather/SharedWind.h"
#include "Core/MeshManager.h"
#include "Core/ClusterManager.h"
#include "Core/MaterialTexture.h" // [remake][grass3d] diffuse texture path for the archetype filter
#include "Remake/Grass/GrassCoverSpawner.h" // [remake][grasscover] biome palette + card replacement
#include "Pass/Raytracing/Common/VertexAnimation.h"
#include "Renderer/RenderNode.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Util.h"
#include "Types.h"
#include "Types/RE/RE.h"

using namespace DirectX;

namespace
{
	// [remake][grass3d] Smooth 2D field noise (wavelengths ~300 and ~950 units, non-multiple) used for the
	// macro height/bend modulation of the grass instances.
	float MacroField(float a_x, float a_y)
	{
		constexpr float kShort = 0.020944f; // 2 * pi / 300
		constexpr float kLong = 0.006613f;  // 2 * pi / 950
		const float n0 = std::sin((a_x * 0.82f + a_y * 0.57f) * kShort);
		const float n1 = std::cos((a_x * -0.42f + a_y * 0.91f) * kLong + 1.7f);
		return std::clamp(0.6f * n0 + 0.4f * n1, -1.0f, 1.0f);
	}

	DirectX::XMMATRIX BuildInstanceMatrix(const DirectX::XMMATRIX& a_shapeLocal, const RE::GrassInstanceData& a_record, bool a_uniformScale, bool a_macroNoise)
	{
		const float heightScale = static_cast<float>(a_record.heightScale);
		const float3 scaleMask = a_uniformScale ? float3(1.0f, 1.0f, 1.0f) : float3(0.0f, 0.0f, 1.0f);
		float3 axisScale = heightScale * scaleMask + float3(1.0f, 1.0f, 1.0f);

		const float3 row0(a_record.rot1.x, a_record.rot1.y, a_record.rot1.z);
		const float3 row1(a_record.rot2.y, a_record.rot2.z, a_record.rot3.x);
		const float3 row2(a_record.rot3.z, a_record.rot2.x, a_record.rot3.y);
		const float3 translation(a_record.position.x, a_record.position.y, a_record.position.z);

		float3x4 instanceTransform(
			row0.x * axisScale.x, row0.y * axisScale.y, row0.z * axisScale.z, translation.x,
			row1.x * axisScale.x, row1.y * axisScale.y, row1.z * axisScale.z, translation.y,
			row2.x * axisScale.x, row2.y * axisScale.y, row2.z * axisScale.z, translation.z);

		// XMLoadFloat3x4 and GetXMFromNiTransform load transposed affine matrices (translation in r[3]),
		// so applying instanceTransform first and a_shapeLocal second is XMMatrixMultiply(instance, shapeLocal).
		auto world = XMMatrixMultiply(XMLoadFloat3x4(&instanceTransform), a_shapeLocal);

		// [remake][grass3d] Macro modulation: the same matrix feeds the TLAS and the VertexAnimation pass,
		// so a field-wide wave of tall/short tufts and one shared lean is baked in here once.
		if (a_macroNoise) {
			const float field = MacroField(translation.x, translation.y);
			const float normalized = field * 0.5f + 0.5f;

			// Height wave: 0.75x .. 1.28x on the tuft axis.
			axisScale.z *= 0.75f + 0.53f * normalized;
			instanceTransform.m[2][0] = row2.x * axisScale.x;
			instanceTransform.m[2][1] = row2.y * axisScale.y;
			instanceTransform.m[2][2] = row2.z * axisScale.z;
			world = XMMatrixMultiply(XMLoadFloat3x4(&instanceTransform), a_shapeLocal);

			// Z -> XY shear (0.06 .. 0.16) along the prevailing wind so neighbouring tufts lean together.
			const float shear = 0.06f + 0.10f * normalized;
			world.r[2] = XMVectorSet(
				XMVectorGetX(world.r[2]) + 0.692f * shear,
				XMVectorGetY(world.r[2]) + 0.722f * shear,
				XMVectorGetZ(world.r[2]),
				XMVectorGetW(world.r[2]));
		}

		return world;
	}

	// Defined below: decides whether a vegetation group keeps its vanilla alpha cards.
	bool IsAlphaOnlyVegetation(const eastl::string& a_name, const char* a_texturePath);
}

MergedInstanceMesh::MergedInstanceMesh(
	RE::BSTriShape* a_sourceShape,
	const eastl::vector<RE::GrassInstanceData>& a_instances,
	bool a_uniformScale,
	[[maybe_unused]] nvrhi::ICommandList* a_commandList)
{
	m_Name = MakeDebugName(a_sourceShape);
	m_BSTriShape = a_sourceShape;
	m_Type = Type::MergedInstance;

	const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(a_sourceShape);
	auto* rendererData = geometryData.rendererData;
	if (!rendererData) {
		logger::warn("MergedInstanceMesh - No renderer data for {}", m_Name);
		return;
	}

	const auto& triShapeData = Util::Adapter::GetTrishapeRuntimeData(a_sourceShape);
	if (!ValidateCounts(triShapeData.triangleCount, triShapeData.vertexCount))
		return;

	if (a_instances.empty())
		return;

	// [remake][grasscover] When GPU grass cover replaces vanilla grass, register its material for
	// the biome palette and skip building geometry/BLAS for non-alpha-only grass groups.
	if (GrassCoverSpawner::WantsGrassCover() && !IsAlphaOnlyVegetation(m_Name, nullptr)) {
		CreateMaterial();
		if (m_Material)
			GrassCoverSpawner::GetSingleton()->RegisterGrassMaterial(static_cast<uint32_t>(m_Material->GetOffset()), m_Name.c_str());
		SetHidden(true);
		m_IsReady = true;
		static uint32_t s_skippedLog = 0;
		if (s_skippedLog < 5) {
			++s_skippedLog;
			logger::info("[grasscover] skipped vanilla grass geometry/BLAS for '{}'", m_Name);
		}
		return;
	}

	m_VertexDesc = rendererData->vertexDesc;

	m_IndexBuffer = CreateIndexBuffer(rendererData);
	m_VertexBuffer = CreateVertexBuffer(rendererData);
	if (!m_IndexBuffer.m_Buffer || !m_VertexBuffer.m_Buffer) {
		logger::warn("MergedInstanceMesh - No GPU index/vertex buffer for {}", m_Name);
		return;
	}

	const uint16_t stride = Util::Geometry::GetStoredVertexSize(m_VertexDesc);

	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	auto* meshManager = sceneGraph->GetMeshManager().get();

	const uint32_t count = static_cast<uint32_t>(a_instances.size());
	const uint32_t transformBase = meshManager->AllocateInstanceTransforms(count);
	if (transformBase == UINT32_MAX) {
		logger::warn("MergedInstanceMesh - Instance transform pool exhausted for {} ({} instances)", m_Name, count);
		return;
	}

	const auto shapeLocal = Util::Math::GetXMFromNiTransform(a_sourceShape->local);

	float3 boundMin(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	float3 boundMax(-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max());

	// [remake][grass3d] Instance matrices are the single source for both the TLAS and the wind
	// animation, so the macro field modulation is applied only when this group becomes a 3D tuft.
	const bool grass3DMacro = Scene::GetSingleton()->m_Settings.ExperimentalSettings.Grass3D &&
		!IsAlphaOnlyVegetation(m_Name, nullptr);

	for (uint32_t i = 0; i < count; ++i)
	{
		const auto world = BuildInstanceMatrix(shapeLocal, a_instances[i], a_uniformScale, grass3DMacro);

		float3x4 xf;
		XMStoreFloat3x4(&xf, world);
		meshManager->WriteInstanceTransform(transformBase + i, xf, xf);

		const float3 fp(xf._14, xf._24, xf._34);
		boundMin = float3(std::min(boundMin.x, fp.x), std::min(boundMin.y, fp.y), std::min(boundMin.z, fp.z));
		boundMax = float3(std::max(boundMax.x, fp.x), std::max(boundMax.y, fp.y), std::max(boundMax.z, fp.z));
	}

	m_InstanceTransformBase = transformBase;
	m_InstanceCount = count;
	m_VertexCount = triShapeData.vertexCount;
	m_TriangleCount = triShapeData.triangleCount;

	if (!AllocateMeshIndex()) {
		logger::warn("MergedInstanceMesh - Mesh slot pool exhausted for {}", m_Name);
		return;
	}

	if (!CreateGroupGeometry(a_sourceShape, stride, a_commandList)) {
		logger::warn("MergedInstanceMesh - Failed to create grass group geometry for {}", m_Name);
		return;
	}

	CreateMaterial();

	// [remake][grasscover] Feed the biome palette and drop the alpha cards when the GPU cover replaces them.
	if (m_Grass3D) {
		auto* spawner = GrassCoverSpawner::GetSingleton();
		if (m_Material)
			spawner->RegisterGrassMaterial(static_cast<uint32_t>(m_Material->GetOffset()), m_Name.c_str());
		if (GrassCoverSpawner::WantsGrassCover())
			SetHidden(true);
	}

	// Pad the bounds by the blade radius (the group AABB is only used for culling).
	const float bladeRadius = Util::Adapter::GetNiBoundRadius(a_sourceShape->worldBound);
	m_WorldBound.center = RE::NiPoint3(
		(boundMin.x + boundMax.x) * 0.5f,
		(boundMin.y + boundMax.y) * 0.5f,
		(boundMin.z + boundMax.z) * 0.5f);
	const float3 extent = boundMax - boundMin;
	m_WorldBound.radius = std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z) * 0.5f + bladeRadius;

	m_Transform = Constants::kIdentityTransform;
	m_PrevTransform = Constants::kIdentityTransform;
	m_World = RE::NiTransform();
	m_NeedsPrevInit = false;
	m_IsReady = m_Material != nullptr;

	// [remake][G3.2] Dynamic per-frame grass CLAS is disabled: the wind positions are consumed by the
	// regular BLAS refit, which is an order of magnitude cheaper than a cluster rebuild every frame.
}

MergedInstanceMesh::~MergedInstanceMesh()
{
	if (m_InstanceTransformBase != UINT32_MAX)
		Scene::GetSingleton()->GetSceneGraph()->GetMeshManager()->ReleaseInstanceTransforms(m_InstanceTransformBase, m_InstanceCount);
}

namespace
{
	// [remake][grass3d] Deterministic hash: a tuft must be identical on every load of the cell.
	uint32_t HashU32(uint32_t a_x)
	{
		a_x ^= a_x >> 16;
		a_x *= 0x7feb352du;
		a_x ^= a_x >> 15;
		a_x *= 0x846ca68bu;
		a_x ^= a_x >> 16;
		return a_x;
	}

	float HashUnit(uint32_t a_h)
	{
		return static_cast<float>(a_h & 0xFFFFFFu) * (1.0f / 16777215.0f);
	}

	float3 Normalize3(const float3& a_v)
	{
		const float len = std::sqrt(a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z);
		if (!(len > 1e-8f))
			return float3(0.0f, 0.0f, 1.0f);
		return float3(a_v.x / len, a_v.y / len, a_v.z / len);
	}

	float3 Cross3(const float3& a_a, const float3& a_b)
	{
		return float3(
			a_a.y * a_b.z - a_a.z * a_b.y,
			a_a.z * a_b.x - a_a.x * a_b.z,
			a_a.x * a_b.y - a_a.y * a_b.x);
	}

	// [remake][grass3d] Blade vertex: float4 position | half2 uv | ubyte4 snorm normal | ubyte4 colour.
	constexpr uint16_t kGrass3DStride = 28;
	// Three-tier tuft: 55 felt blades (3 verts / 1 tri) + 28 bezier blades (7 verts / 5 tris) +
	// 6 tall stalks (5 verts / 3 tris) = 89 blades, 391 vertices, 213 triangles.
	constexpr uint32_t kGrass3DFeltBlades = 55;
	constexpr uint32_t kGrass3DBezierBlades = 28;
	constexpr uint32_t kGrass3DTallBlades = 6;
	constexpr uint32_t kGrass3DBlades = kGrass3DFeltBlades + kGrass3DBezierBlades + kGrass3DTallBlades;
	constexpr uint32_t kGrass3DVertices = kGrass3DFeltBlades * 3u + kGrass3DBezierBlades * 7u + kGrass3DTallBlades * 5u;
	constexpr uint32_t kGrass3DTriangles = kGrass3DFeltBlades * 1u + kGrass3DBezierBlades * 5u + kGrass3DTallBlades * 3u;

	// Vegetation whose silhouette is not a grass blade keeps its alpha cards.
	bool IsAlphaOnlyVegetation(const eastl::string& a_name, const char* a_texturePath)
	{
		std::string haystack(a_name.c_str() ? a_name.c_str() : "");
		if (a_texturePath)
			haystack += a_texturePath;
		std::transform(haystack.begin(), haystack.end(), haystack.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

		static const char* kAlphaOnly[] = { "fern", "flower", "lavender", "kelp", "underwater", "coral", "shrub", "mushroom" };
		for (const char* keyword : kAlphaOnly) {
			if (haystack.find(keyword) != std::string::npos)
				return true;
		}
		return false;
	}
}

bool MergedInstanceMesh::Wants3DGrass(RE::BSTriShape* a_sourceShape) const
{
	if (!a_sourceShape)
		return false;

	auto* scene = Scene::GetSingleton();
	if (!scene->m_Settings.ExperimentalSettings.Grass3D)
		return false;

	const char* texturePath = nullptr;
#if defined(SKYRIM)
	if (m_Material) {
		if (const auto* alphaTexture = m_Material->GetPrimaryAlphaTexture(); alphaTexture && alphaTexture->sourceTexture)
			texturePath = alphaTexture->sourceTexture->name.c_str();
	}
#endif

	if (IsAlphaOnlyVegetation(m_Name, texturePath)) {
		logger::info("[grass3d] {} keeps the alpha cards (archetype filter)", m_Name.c_str());
		return false;
	}
	return true;
}

// [remake][grass3d] Builds a fully opaque procedural tuft that fits the source blade card: the same
// instance transform, but a three-tier clump (ground felt, bezier grass body, tall seed stalks) of
// 89 blades instead of one alpha quad.
bool MergedInstanceMesh::Build3DGrassGeometry(RE::BSTriShape* a_sourceShape, nvrhi::ICommandList* a_commandList, uint16_t& a_vertexStride)
{
	if (!Wants3DGrass(a_sourceShape) || !m_VertexBuffer.m_Buffer || !m_IndexBuffer.m_Buffer)
		return false;

	const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(a_sourceShape);
	auto* rendererData = geometryData.rendererData;
	if (!rendererData || a_vertexStride == 0 || m_VertexCount == 0)
		return false;

	const uint8_t* sourceVertices = Util::Adapter::GetVertexData(rendererData);
	if (!sourceVertices)
		return false;

	const uint32_t sourcePosOffset = m_VertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
	const auto readSource = [&](uint32_t a_index) -> const float* {
		return reinterpret_cast<const float*>(sourceVertices + static_cast<size_t>(a_index) * a_vertexStride + sourcePosOffset);
	};

	// Real local bounds of the blade card in shape-local model space (instances are applied later).
	float minX = FLT_MAX, minY = FLT_MAX, minZ = FLT_MAX;
	float maxX = -FLT_MAX, maxY = -FLT_MAX, maxZ = -FLT_MAX;
	for (uint32_t i = 0; i < m_VertexCount; ++i) {
		const float* p = readSource(i);
		minX = std::min(minX, p[0]);
		maxX = std::max(maxX, p[0]);
		minY = std::min(minY, p[1]);
		maxY = std::max(maxY, p[1]);
		minZ = std::min(minZ, p[2]);
		maxZ = std::max(maxZ, p[2]);
	}

	const float rawHeight = maxZ - minZ;
	const float centerX = (minX + maxX) * 0.5f;
	const float centerY = (minY + maxY) * 0.5f;
	float rawRadius = 0.0f;
	for (uint32_t i = 0; i < m_VertexCount; ++i) {
		const float* p = readSource(i);
		const float dx = p[0] - centerX;
		const float dy = p[1] - centerY;
		rawRadius = std::max(rawRadius, std::sqrt(dx * dx + dy * dy));
	}
	if (!(rawHeight > 1e-3f) || !(rawRadius > 1e-3f))
		return false;

	// [remake][grass3d] The alpha card bbox includes transparent padding, so the raw height is 3-4x the
	// visible blade: scale it down to a plausible tuft (~0.18-0.44 m in engine units) and widen the
	// footprint so neighbouring instances overlap and actually cover the ground.
	const float targetHeight = std::clamp(rawHeight * 0.62f, 18.0f, 44.0f);
	const float targetRadius = std::clamp(rawRadius * 1.05f, 28.0f, 56.0f);

	const uint32_t totalVertices = kGrass3DVertices;
	const uint32_t totalTriangles = kGrass3DTriangles;

	eastl::vector<uint8_t> vertexBytes(static_cast<size_t>(totalVertices) * kGrass3DStride, 0);
	eastl::vector<uint16_t> indexData(static_cast<size_t>(totalTriangles) * 3u, 0);

	const auto toByte = [](float a_value) {
		return static_cast<uint8_t>(std::clamp(static_cast<int>(a_value * 255.0f + 0.5f), 0, 255));
	};
	const auto toSNormByte = [](float a_value) {
		return static_cast<uint8_t>(std::clamp(static_cast<int>((a_value * 0.5f + 0.5f) * 255.0f + 0.5f), 0, 255));
	};

	const auto writeVertex = [&](uint32_t a_index, const float3& a_position, const float3& a_normal, float a_t,
		float a_rootShade, float a_tipShade, float a_alpha, float a_bright, float a_warm) {
		uint8_t* v = vertexBytes.data() + static_cast<size_t>(a_index) * kGrass3DStride;
		const float w = 1.0f;
		std::memcpy(v + 0, &a_position.x, sizeof(float));
		std::memcpy(v + 4, &a_position.y, sizeof(float));
		std::memcpy(v + 8, &a_position.z, sizeof(float));
		std::memcpy(v + 12, &w, sizeof(float));
		// Constant uv: the opaque grass colour comes from a coarse mip of the diffuse map.
		const uint32_t uv = 0x38003800u; // half2(0.5, 0.5)
		std::memcpy(v + 16, &uv, sizeof(uint32_t));
		v[20] = toSNormByte(a_normal.x);
		v[21] = toSNormByte(a_normal.y);
		v[22] = toSNormByte(a_normal.z);
		v[23] = 255;
		// Root -> tip gradient plus per-blade brightness/warmth variation; alpha carries the wind weight.
		const float shade = std::clamp((a_rootShade + (a_tipShade - a_rootShade) * a_t) * a_bright, 0.0f, 1.0f);
		v[24] = toByte(std::clamp(shade * (1.0f + 0.10f * a_warm), 0.0f, 1.0f));
		v[25] = toByte(shade);
		v[26] = toByte(std::clamp(shade * (1.0f - 0.10f * a_warm), 0.0f, 1.0f));
		v[27] = toByte(std::clamp(a_alpha, 0.0f, 1.0f));
	};

	const float twoPi = 6.28318530718f;
	const uint32_t nameHash = HashU32(static_cast<uint32_t>(std::hash<std::string>{}(m_Name.c_str())) + 0x9E3779B9u);

	// Wind-combed tuft: all blades share one prevailing azimuth so the clump reads as combed grass
	// instead of a radial fan.
	const float groupCombAngle = twoPi * HashUnit(HashU32(nameHash ^ 0x2545F491u));

	// Four micro-clumps: blades gather around these centres (not a flat disc) and inherit the local
	// height multiplier so the tuft has visible bumps.
	float3 subClumpOffset[4];
	float subClumpHeight[4];
	for (uint32_t c = 0; c < 4; ++c) {
		const uint32_t ch = HashU32(nameHash ^ ((c + 1u) * 0x9E3779B9u));
		const float clumpAngle = twoPi * (static_cast<float>(c) / 4.0f + 0.17f * HashUnit(HashU32(ch ^ 0x68bc21ebu)));
		const float clumpRadius = targetRadius * (0.25f + 0.30f * HashUnit(HashU32(ch ^ 0x02e5be93u)));
		subClumpOffset[c] = float3(std::cos(clumpAngle) * clumpRadius, std::sin(clumpAngle) * clumpRadius, 0.0f);
		subClumpHeight[c] = 0.78f + 0.44f * HashUnit(HashU32(ch ^ 0x27d4eb2fu));
	}

	const uint16_t kBezierTriangles[15] = { 0, 1, 2, 1, 3, 2, 2, 3, 4, 3, 5, 4, 4, 5, 6 };
	const uint16_t kTallTriangles[9] = { 0, 1, 2, 1, 3, 2, 2, 3, 4 };
	const uint16_t kFeltTriangles[3] = { 0, 1, 2 };

	uint32_t vertexCursor = 0;
	uint32_t indexCursor = 0;
	const auto writeIndices = [&](uint32_t a_vertexBase, const uint16_t* a_indices, uint32_t a_count) {
		for (uint32_t i = 0; i < a_count; ++i)
			indexData[indexCursor++] = static_cast<uint16_t>(a_vertexBase + a_indices[i]);
	};

	// Every blade is attached to one micro-clump plus a small jitter around its centre.
	const auto clumpBase = [&](uint32_t a_hash, float& a_baseX, float& a_baseY, float& a_localHeight) {
		const uint32_t clump = HashU32(a_hash ^ 0x51ED270Bu) & 3u;
		const float jitterAngle = twoPi * HashUnit(HashU32(a_hash ^ 0x7FEB352Du));
		const float jitterRadius = targetRadius * 0.30f * std::sqrt(HashUnit(HashU32(a_hash ^ 0x846CA68Bu)));
		a_baseX = centerX + subClumpOffset[clump].x + std::cos(jitterAngle) * jitterRadius;
		a_baseY = centerY + subClumpOffset[clump].y + std::sin(jitterAngle) * jitterRadius;
		a_localHeight = targetHeight * subClumpHeight[clump];
	};

	// ---- Tier 1: creeping ground felt (3 vertices / 1 triangle per blade) ----
	for (uint32_t b = 0; b < kGrass3DFeltBlades; ++b) {
		const uint32_t h = HashU32(nameHash ^ ((b + 1u) * 0x85EBCA6Bu) ^ 0x1B56C4E9u);
		float baseX = centerX;
		float baseY = centerY;
		float localHeight = targetHeight;
		clumpBase(h, baseX, baseY, localHeight);

		const float length = localHeight * (0.22f + 0.20f * HashUnit(HashU32(h ^ 0x9e3779b9u)));
		// 55..82 degrees away from vertical: the felt lies on the ground and closes the gaps.
		const float tilt = (55.0f + 27.0f * HashUnit(HashU32(h ^ 0x165667b1u))) * 0.01745329252f;
		const float azimuth = groupCombAngle + (HashUnit(HashU32(h ^ 0x27d4eb2fu)) * 2.0f - 1.0f) * 1.05f;
		const float dirX = std::cos(azimuth) * std::sin(tilt);
		const float dirY = std::sin(azimuth) * std::sin(tilt);
		const float dirZ = std::cos(tilt);

		const float halfWidth = 0.5f * (2.4f + 1.4f * HashUnit(HashU32(h ^ 0xc2b2ae35u)));
		const float3 stemDir = Normalize3(float3(dirX, dirY, dirZ));
		const float3 side = Normalize3(Cross3(float3(0.0f, 0.0f, 1.0f), stemDir));
		const float3 normal = Normalize3(float3(dirX * 0.25f, dirY * 0.25f, 1.0f));
		const float bright = 0.90f + 0.20f * HashUnit(HashU32(h ^ 0xfd7046c5u));
		const float warm = HashUnit(HashU32(h ^ 0xb55a4f09u)) * 2.0f - 1.0f;

		const uint32_t vertexBase = vertexCursor;
		writeVertex(vertexCursor++, float3(baseX + side.x * halfWidth, baseY + side.y * halfWidth, minZ), normal, 0.0f, 0.22f, 0.48f, 0.0f, bright, warm);
		writeVertex(vertexCursor++, float3(baseX - side.x * halfWidth, baseY - side.y * halfWidth, minZ), normal, 0.0f, 0.22f, 0.48f, 0.0f, bright, warm);
		writeVertex(vertexCursor++, float3(baseX + dirX * length, baseY + dirY * length, minZ + dirZ * length), normal, 1.0f, 0.22f, 0.48f, 0.25f, bright, warm);
		writeIndices(vertexBase, kFeltTriangles, 3);
	}

	// ---- Tier 2: main grass body on a quadratic Bezier with a twisting cross-section ----
	for (uint32_t b = 0; b < kGrass3DBezierBlades; ++b) {
		const uint32_t h = HashU32(nameHash ^ ((b + 1u) * 0x27220A95u) ^ 0x5BD1E995u);
		float baseX = centerX;
		float baseY = centerY;
		float localHeight = targetHeight;
		clumpBase(h, baseX, baseY, localHeight);

		const float bladeHeight = localHeight * (0.60f + 0.45f * HashUnit(HashU32(h ^ 0x9e3779b9u)));
		// 75 % of the blades follow the comb azimuth, the rest interleave freely.
		const float azimuth = HashUnit(HashU32(h ^ 0x68bc21ebu)) < 0.75f
			? groupCombAngle + (HashUnit(HashU32(h ^ 0xd3a2646cu)) * 2.0f - 1.0f) * 0.6109f
			: twoPi * HashUnit(HashU32(h ^ 0xd3a2646cu));
		const float dirX = std::cos(azimuth);
		const float dirY = std::sin(azimuth);

		const float halfWidth = 0.5f * (1.5f + 0.8f * HashUnit(HashU32(h ^ 0xc2b2ae35u)));
		// Twist: +-40..75 degrees over the blade length, sign alternating per blade.
		const float twistDelta = (0.70f + 0.61f * HashUnit(HashU32(h ^ 0xb55a4f09u))) * ((h & 1u) ? 1.0f : -1.0f);
		const float twistBase = twoPi * HashUnit(HashU32(h ^ 0x7FEB352Du));
		const float bright = 0.90f + 0.20f * HashUnit(HashU32(h ^ 0xfd7046c5u));
		const float warm = HashUnit(HashU32(h ^ 0x165667b1u)) * 2.0f - 1.0f;

		const float leanOut = (0.65f + 0.40f * HashUnit(HashU32(h ^ 0x2545F491u))) * bladeHeight;
		const float apexZ = (0.72f + 0.20f * HashUnit(HashU32(h ^ 0x846CA68Bu))) * bladeHeight;
		const float3 p0(baseX, baseY, minZ);
		const float3 p1(baseX + dirX * 0.30f * bladeHeight, baseY + dirY * 0.30f * bladeHeight, minZ + 0.62f * bladeHeight);
		const float3 p2(baseX + dirX * leanOut, baseY + dirY * leanOut, minZ + apexZ);

		const auto bezier = [&](float a_t) -> float3 {
			const float u = 1.0f - a_t;
			return float3(
				u * u * p0.x + 2.0f * u * a_t * p1.x + a_t * a_t * p2.x,
				u * u * p0.y + 2.0f * u * a_t * p1.y + a_t * a_t * p2.y,
				u * u * p0.z + 2.0f * u * a_t * p1.z + a_t * a_t * p2.z);
		};
		const auto bezierTangent = [&](float a_t) -> float3 {
			const float u = 1.0f - a_t;
			return Normalize3(float3(
				2.0f * u * (p1.x - p0.x) + 2.0f * a_t * (p2.x - p1.x),
				2.0f * u * (p1.y - p0.y) + 2.0f * a_t * (p2.y - p1.y),
				2.0f * u * (p1.z - p0.z) + 2.0f * a_t * (p2.z - p1.z)));
		};

		const uint32_t vertexBase = vertexCursor;
		const float levelT[3] = { 0.0f, 0.38f, 0.72f };
		const float levelWidth[3] = { 1.0f, 0.68f, 0.32f };
		for (int j = 0; j < 3; ++j) {
			const float t = levelT[j];
			const float3 p = bezier(t);
			const float3 tangent = bezierTangent(t);
			const float theta = twistBase + twistDelta * t;
			const float3 side(std::cos(theta), std::sin(theta), 0.0f);
			float3 normal = Normalize3(Cross3(side, tangent));
			if (normal.z < -0.2f)
				normal = float3(-normal.x, -normal.y, -normal.z);

			const float width = halfWidth * levelWidth[j];
			writeVertex(vertexCursor++, float3(p.x + side.x * width, p.y + side.y * width, p.z), normal, t, 0.30f, 0.98f, t, bright, warm);
			writeVertex(vertexCursor++, float3(p.x - side.x * width, p.y - side.y * width, p.z), normal, t, 0.30f, 0.98f, t, bright, warm);
		}
		{
			const float3 tip = bezier(1.0f);
			const float3 tangent = bezierTangent(1.0f);
			const float theta = twistBase + twistDelta;
			const float3 side(std::cos(theta), std::sin(theta), 0.0f);
			float3 normal = Normalize3(Cross3(side, tangent));
			if (normal.z < -0.2f)
				normal = float3(-normal.x, -normal.y, -normal.z);
			writeVertex(vertexCursor++, tip, normal, 1.0f, 0.30f, 0.98f, 1.0f, bright, warm);
		}
		writeIndices(vertexBase, kBezierTriangles, 15);
	}

	// ---- Tier 3: rare tall seed stalks (5 vertices / 3 triangles per blade) ----
	for (uint32_t b = 0; b < kGrass3DTallBlades; ++b) {
		const uint32_t h = HashU32(nameHash ^ ((b + 1u) * 0xC2B2AE35u) ^ 0x27D4EB2Fu);
		float baseX = centerX;
		float baseY = centerY;
		float localHeight = targetHeight;
		clumpBase(h, baseX, baseY, localHeight);

		const float bladeHeight = localHeight * (1.15f + 0.30f * HashUnit(HashU32(h ^ 0x9e3779b9u)));
		const float azimuth = groupCombAngle + (HashUnit(HashU32(h ^ 0x68bc21ebu)) * 2.0f - 1.0f) * 0.30f;
		const float dirX = std::cos(azimuth);
		const float dirY = std::sin(azimuth);
		const float halfWidth = 0.5f * (0.9f + 0.4f * HashUnit(HashU32(h ^ 0xc2b2ae35u)));
		const float bright = 0.90f + 0.20f * HashUnit(HashU32(h ^ 0xfd7046c5u));
		const float warm = HashUnit(HashU32(h ^ 0xb55a4f09u)) * 2.0f - 1.0f;

		// Strong droop: the stalk rises, then the seed head falls over into the comb direction.
		const auto centerline = [&](float a_t) -> float3 {
			const float out = bladeHeight * (0.30f * a_t + 0.62f * a_t * a_t);
			const float up = bladeHeight * (a_t - 0.18f * a_t * a_t);
			return float3(baseX + dirX * out, baseY + dirY * out, minZ + up);
		};
		const float sideX = -dirY;
		const float sideY = dirX;
		const float3 side(sideX, sideY, 0.0f);

		const uint32_t vertexBase = vertexCursor;
		const float segmentT[2] = { 0.0f, 0.58f };
		const float segmentWidth[2] = { 1.0f, 0.45f };
		for (int j = 0; j < 2; ++j) {
			const float t = segmentT[j];
			const float3 p0 = centerline(t);
			const float3 p1 = centerline(std::min(t + 0.02f, 1.0f));
			const float3 tangent = Normalize3(float3(p1.x - p0.x, p1.y - p0.y, p1.z - p0.z));
			float3 normal = Normalize3(Cross3(tangent, side));
			if (normal.z < 0.0f)
				normal = float3(-normal.x, -normal.y, -normal.z);

			const float width = halfWidth * segmentWidth[j];
			writeVertex(vertexCursor++, float3(p0.x + sideX * width, p0.y + sideY * width, p0.z), normal, t, 0.34f, 1.08f, t, bright, warm);
			writeVertex(vertexCursor++, float3(p0.x - sideX * width, p0.y - sideY * width, p0.z), normal, t, 0.34f, 1.08f, t, bright, warm);
		}

		const float3 tip = centerline(1.0f);
		const float3 tipPrev = centerline(0.58f);
		const float3 tipTangent = Normalize3(float3(tip.x - tipPrev.x, tip.y - tipPrev.y, tip.z - tipPrev.z));
		float3 tipNormal = Normalize3(Cross3(tipTangent, side) + float3(dirX * 0.25f, dirY * 0.25f, 0.60f));
		if (tipNormal.z < 0.0f)
			tipNormal = float3(-tipNormal.x, -tipNormal.y, -tipNormal.z);
		writeVertex(vertexCursor++, tip, tipNormal, 1.0f, 0.34f, 1.08f, 1.0f, bright, warm);

		writeIndices(vertexBase, kTallTriangles, 9);
	}

	auto device = Renderer::GetSingleton()->GetDevice();
	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

	auto vertexBuffer = device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(vertexBytes.size())
			.setCanHaveRawViews(true)
			.setCanHaveUAVs(true)
			.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
			.setDebugName(std::format("{} - Grass 3D Vertices", m_Name.c_str())));
	auto indexBuffer = device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(indexData.size() * sizeof(uint16_t))
			.setCanHaveRawViews(true)
			.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
			.setDebugName(std::format("{} - Grass 3D Indices", m_Name.c_str())));
	if (!vertexBuffer || !indexBuffer)
		return false;

	a_commandList->writeBuffer(vertexBuffer, vertexBytes.data(), vertexBytes.size());
	a_commandList->writeBuffer(indexBuffer, indexData.data(), indexData.size() * sizeof(uint16_t));

	// Reuse the native table slots so no descriptor is leaked when the cards are replaced.
	device->writeDescriptorTable(sceneGraph->GetVertexDescriptors()->m_DescriptorTable->GetDescriptorTable(),
		nvrhi::BindingSetItem::RawBuffer_SRV(m_VertexBuffer.m_Descriptor.Get(), vertexBuffer));
	device->writeDescriptorTable(sceneGraph->GetTriangleDescriptors()->m_DescriptorTable->GetDescriptorTable(),
		nvrhi::BindingSetItem::RawBuffer_SRV(m_IndexBuffer.m_Descriptor.Get(), indexBuffer));

	m_VertexBuffer.m_Buffer = vertexBuffer;
	m_VertexBuffer.m_Offset = 0;
	m_IndexBuffer.m_Buffer = indexBuffer;
	m_IndexBuffer.m_Offset = 0;
	m_VertexCount = totalVertices;
	m_TriangleCount = totalTriangles;
	a_vertexStride = kGrass3DStride;

	// Own vertex layout ($stride/4 in the low nibble, attribute offsets in 4-bit fields).
	uint64_t raw = 0;
	raw |= static_cast<uint64_t>(kGrass3DStride / 4) & 0xFull;
	raw |= static_cast<uint64_t>(RE::BSGraphics::Vertex::VF_VERTEX | RE::BSGraphics::Vertex::VF_UV |
		RE::BSGraphics::Vertex::VF_NORMAL | RE::BSGraphics::Vertex::VF_COLORS)
		<< 44;
	const auto setAttributeOffset = [&raw](uint32_t a_attribute, uint32_t a_offset) {
		const uint64_t lhs = static_cast<uint64_t>(a_offset) << (4 * a_attribute + 2);
		const uint64_t rhs = raw & ~(static_cast<uint64_t>(15) << (4 * a_attribute + 4));
		raw = lhs | rhs;
	};
	setAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0, 16);
	setAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL, 20);
	setAttributeOffset(RE::BSGraphics::Vertex::VA_COLOR, 24);
	std::memcpy(&m_VertexDesc, &raw, sizeof(raw));

	m_Grass3D = true;
	logger::info("[grass3d] {} -> {} blades ({} felt + {} bezier + {} tall), {} verts, {} tris, height={:.2f} radius={:.2f} rawHeight={:.2f} rawRadius={:.2f}",
		m_Name.c_str(), kGrass3DBlades, kGrass3DFeltBlades, kGrass3DBezierBlades, kGrass3DTallBlades, totalVertices, totalTriangles, targetHeight, targetRadius, rawHeight, rawRadius);
	return true;
}

bool MergedInstanceMesh::CreateGroupGeometry(RE::BSTriShape* a_sourceShape, uint16_t a_vertexStride, nvrhi::ICommandList* a_commandList)
{
	auto device = Renderer::GetSingleton()->GetDevice();
	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

	// [remake][grass3d] Swap the vanilla alpha cards for a generated 3D tuft before any group-sized
	// buffer or count is derived from the source geometry.
	if (a_commandList)
		Build3DGrassGeometry(a_sourceShape, a_commandList, a_vertexStride);

	const uint64_t groupVertexCount = static_cast<uint64_t>(m_InstanceCount) * m_VertexCount;
	const uint64_t groupIndexCount = static_cast<uint64_t>(m_InstanceCount) * m_TriangleCount * 3;
	if (groupVertexCount > UINT32_MAX || groupIndexCount > UINT32_MAX)
		return false;

	// Swayed positions: blade-space current and previous blocks (shading, motion vectors), then a
	// group-space block the BLAS traces without per-instance transforms.
	auto windBufferDesc = nvrhi::BufferDesc()
		.setByteSize(3ull * groupVertexCount * sizeof(float4))
		.setStructStride(sizeof(float4))
		.setCanHaveUAVs(true)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
		.setIsAccelStructBuildInput(true)
		.setDebugName(std::format("{} - Grass Wind Positions", m_Name.c_str()));

	m_WindPositionBuffer = device->createBuffer(windBufferDesc);
	if (!m_WindPositionBuffer)
		return false;

	// Blade indices replicated per instance (offset by instance * V), written once on the GPU.
	auto indexBufferDesc = nvrhi::BufferDesc()
		.setByteSize(groupIndexCount * sizeof(uint32_t))
		.setCanHaveRawViews(true)
		.setCanHaveUAVs(true)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
		.setIsAccelStructBuildInput(true)
		.setDebugName(std::format("{} - Grass Group Indices", m_Name.c_str()));

	m_GroupIndexBuffer = device->createBuffer(indexBufferDesc);
	if (!m_GroupIndexBuffer)
		return false;

	// Dynamic slot: the read entry is unused for grass, the live SRV feeds shading, the UAV feeds VertexAnimation.
	m_DynamicDescriptor = sceneGraph->GetDynamicVertexReadDescriptors()->m_DescriptorTable->CreateDescriptorHandle(
		nvrhi::BindingSetItem::StructuredBuffer_SRV(0, m_WindPositionBuffer));
	if (!m_DynamicDescriptor.IsValid())
		return false;

	device->writeDescriptorTable(sceneGraph->GetDynamicVertexWriteDescriptors()->m_DescriptorTable,
		nvrhi::BindingSetItem::StructuredBuffer_UAV(m_DynamicDescriptor.Get(), m_WindPositionBuffer));
	device->writeDescriptorTable(sceneGraph->GetDynamicVertexDescriptors()->m_DescriptorTable,
		nvrhi::BindingSetItem::StructuredBuffer_SRV(m_DynamicDescriptor.Get(), m_WindPositionBuffer));

	// VertexAnimation reads the native blade vertices (position + color) through the copy table and writes the
	// expanded indices through the (otherwise unused) vertex write slot.
	const uint32_t vertexSlot = m_VertexBuffer.m_Descriptor.Get();
	const uint64_t nativeBytes = static_cast<uint64_t>(m_VertexCount) * a_vertexStride;
	device->writeDescriptorTable(sceneGraph->GetVertexCopyDescriptors()->m_DescriptorTable,
		nvrhi::BindingSetItem::RawBuffer_SRV(vertexSlot, m_VertexBuffer.m_Buffer, nvrhi::BufferRange(m_VertexBuffer.m_Offset, nativeBytes)));
	device->writeDescriptorTable(sceneGraph->GetVertexWriteDescriptors()->m_DescriptorTable,
		nvrhi::BindingSetItem::RawBuffer_UAV(vertexSlot, m_GroupIndexBuffer));

	// The native blade indices get their own vertex-table slot so the copy table can expose them as well.
	m_IndexCopyDescriptor = sceneGraph->GetVertexDescriptors()->m_DescriptorTable->CreateDescriptorHandle(
		nvrhi::BindingSetItem::RawBuffer_SRV(0, m_IndexBuffer.m_Buffer));
	if (!m_IndexCopyDescriptor.IsValid())
		return false;

	device->writeDescriptorTable(sceneGraph->GetVertexCopyDescriptors()->m_DescriptorTable,
		nvrhi::BindingSetItem::RawBuffer_SRV(m_IndexCopyDescriptor.Get(), m_IndexBuffer.m_Buffer));

	// One geometry for the whole group: group-space positions, no per-instance transforms.
	const uint16_t geometryIndex = AllocateGeometryIndex();
	if (geometryIndex == UINT16_MAX)
		return false;

	GeometryEntry entry;
	entry.desc = MakeGeometryDesc(
		m_GroupIndexBuffer, 0, static_cast<uint32_t>(groupIndexCount),
		m_WindPositionBuffer, 2ull * groupVertexCount * sizeof(float4), static_cast<uint16_t>(sizeof(float4)),
		static_cast<uint32_t>(groupVertexCount),
		nullptr, 0,
		nvrhi::Format::RGB32_FLOAT);
	entry.desc.geometryData.triangles.indexFormat = nvrhi::Format::R32_UINT;
	entry.desc.transformBuffer = nullptr;
	entry.desc.useTransform = false;
	entry.geometryIndex = geometryIndex;
	// [remake][grass3d] Solid blades: the ray tracer never evaluates alpha for this geometry.
	if (m_Grass3D)
		entry.desc.flags = nvrhi::rt::GeometryFlags::Opaque;
	m_GeometryEntries.push_back(entry);

	XMStoreFloat3x4(&m_InverseShapeLocal, Util::Math::GetXMFromNiTransform(a_sourceShape->local.Invert()));

	// Wind inputs that depend on the source shape are fixed for the group's lifetime; cache them so the
	// per-frame update never dereferences the shape (it can be destroyed before the group is retired).
#if defined(SKYRIM)
	m_WavePeriod = Util::Adapter::GetGrassWavePeriod(Util::Adapter::GetGeometryRuntimeData(a_sourceShape).shaderProperty);

	// Vanilla WindVector.xy: world +Y in the shape's model space (inverse world rotation), z dropped.
	const auto& world = a_sourceShape->world;
	RE::NiPoint3 windDirection = world.rotate.Transpose() * RE::NiPoint3(0.0f, 1.0f, 0.0f);
	windDirection.Unitize();
	windDirection.z = 0.0f;

	// Displacement happens before the shape-local transform; express it in the instance pool's output space.
	const auto& local = a_sourceShape->local;
	const RE::NiPoint3 windPool = (local.rotate * windDirection) * local.scale;
	m_WindDirection = float3(windPool.x, windPool.y, windPool.z);
#endif
	return true;
}

BaseMesh::ShadingGeometry MergedInstanceMesh::GetShadingGeometry() const
{
	return {
		m_VertexCount,
		m_TriangleCount,
		static_cast<uint32_t>(m_IndexBuffer.m_Offset),
		static_cast<uint32_t>(m_VertexBuffer.m_Offset)
	};
}

uint16_t MergedInstanceMesh::GetMeshDataFlags() const
{
	return m_WindPositionBuffer ? static_cast<uint16_t>(MeshDataFlags::WindPositions) : 0;
}

MergedInstanceMesh::WindFrame MergedInstanceMesh::GetWindFrame()
{
	WindFrame frame{};
#if defined(SKYRIM)
	Util::Adapter::GetGrassWindParams(frame.strength, frame.timerScale);
	frame.cameraPosition = Util::Adapter::GetCameraEyePosition();

	// Raster fades grass out past fGrassStartFadeDistance + fGrassFadeRange.
	const auto& iniSettings = Scene::GetSingleton()->m_INISettings;
	frame.maxDistance = iniSettings.grassStartFadeDistance + iniSettings.grassFadeRange;
#endif
	return frame;
}

void MergedInstanceMesh::UpdateWind([[maybe_unused]] const WindFrame& a_frame)
{
#if defined(SKYRIM)
	if (!m_WindPositionBuffer)
		return;

	auto* animationPass = Renderer::GetSingleton()->GetRenderGraph()->GetPass<Pass::VertexAnimation>();
	if (!animationPass)
		return;

	const auto grid=RemakeWeather::windGrid.load();
	const float windStrength = a_frame.strength;
	const float windTimer = a_frame.timerScale * m_WavePeriod;

	// Skip the wind (and the refit) beyond the grass fade distance.
	const float boundDistance = a_frame.cameraPosition.GetDistance(m_WorldBound.center) - m_WorldBound.radius;
	const bool inRange = (grid || windStrength > 0.0f) && boundDistance < a_frame.maxDistance;

	// [remake][G3.1] Distance throttling (mirrors TreeAnimMesh::Update): far groups re-evaluate the wind
	// every 2nd/4th frame. Initialisation and leaving the range always run immediately.
	if (!m_NeedsWindInit && inRange) {
		const uint32_t frame = static_cast<uint32_t>(Renderer::GetSingleton()->GetFrameIndex());
		const uint32_t slotHash = static_cast<uint32_t>(GetMeshIndex());
		if (boundDistance >= 3150.0f) {
			if (((frame + slotHash) & 3u) != 0u)
				return;
		} else if (boundDistance >= 1750.0f) {
			if (((frame + slotHash) & 1u) != 0u)
				return;
		}
	}

	// Leaving range still needs one evaluation (zero wind) so the positions settle back to the rest pose.
	if (!inRange && !m_WindActive && !m_NeedsWindInit)
		return;

	const float prevTimer = m_NeedsWindInit ? windTimer : m_PrevWindTimer;
	m_PrevWindTimer = windTimer;
	m_WindActive = inRange;
	m_NeedsWindInit = false;

	GrassWindData data{};
	data.Index = m_VertexBuffer.m_Descriptor.Get();
	data.DynamicIndex = m_DynamicDescriptor.Get();
	data.VertexCount = m_VertexCount;
	data.InstanceCount = m_InstanceCount;
	data.InstanceTransformBase = m_InstanceTransformBase;
	data.TriangleCount = m_TriangleCount;
	data.IndexSlot = m_IndexCopyDescriptor.Get();
	data.IndexByteOffset = static_cast<uint32_t>(m_IndexBuffer.m_Offset);
	data.Flags = m_NeedsIndexInit ? GrassWind::Flags::WriteIndices : 0u;
	m_NeedsIndexInit = false;

	const uint64_t vertexDescRaw = GetVertexDescRaw();
	std::memcpy(&data.VertexDesc, &vertexDescRaw, sizeof(uint64_t));

	data.Wind = float4(m_WindDirection.x, m_WindDirection.y, m_WindDirection.z, inRange ? windStrength : 0.0f);
	data.Timers = float4(windTimer, inRange ? prevTimer : windTimer, 0.0f, 0.0f);
	if (grid) {
		const auto& c=m_WorldBound.center;
		auto flow=grid->Sample(c.x,c.y,c.z);
		const float fade=inRange ? std::clamp((a_frame.maxDistance-boundDistance)/350.f,0.f,1.f) : 0.f;
		// The transform pool outputs world space. Keep the actual previous vector for motion.
		const float phase = RemakeWeather::windPhase.load(std::memory_order_relaxed);
		const float dtPhase = m_HasSharedWind ? std::clamp(phase - m_LastSharedWindPhase, 0.0f, 0.5f) : 0.0f;
		const float3 current{flow.x*1.4f*fade,flow.y*1.4f*fade,0.f};
		const auto& prev=m_HasSharedWind ? m_LastSharedWind : current;
		data.Wind=float4(current.x,current.y,current.z,phase);
		data.Timers=float4(prev.x,prev.y,prev.z,1.0f + dtPhase);
		m_LastSharedWind=current;
		m_LastSharedWindPhase=phase;
		RemakeWeather::grassSamples.fetch_add(1,std::memory_order_relaxed);
		if (inRange)
			Harness::PublishGrass(std::max(0.f, boundDistance) / 70.f, std::hypot(current.x, current.y));
	}
	m_HasSharedWind=grid && inRange;
	data.InverseShapeLocal = m_InverseShapeLocal;

	animationPass->QueueGrassUpdate(this, data);

	MarkDirty(DirtyFlags::Vertex);
#endif
}

void MergedInstanceMesh::CollectOwnedBuffers(OwnedBufferStats& stats) const
{
	if (!m_WindPositionBuffer)
		return;

	stats.grassWindMeshCount++;
	stats.grassWindPositionBytes += m_WindPositionBuffer->getDesc().byteSize;
	if (m_GroupIndexBuffer)
		stats.grassWindPositionBytes += m_GroupIndexBuffer->getDesc().byteSize;
}

void MergedInstanceMesh::Update([[maybe_unused]] nvrhi::ICommandList* a_commandList)
{
	if (!m_BSTriShape)
		return;

	m_Properties.Update(m_BSTriShape, m_Flags.all(Flags::Eyes));
	// [remake][grass3d] Generated 3D blades are solid geometry: clearing Test/Blend keeps the two-sided
	// translucency path while removing every EvaluateCandidateAlpha call for grass.
	if (m_Grass3D)
		m_Properties.m_Data.AlphaFlags &= ~static_cast<uint16_t>(Properties::Test | Properties::Blend);
	WriteProperties();

	// Per-blade transforms live in the grass transform pool; the mesh transform stays identity.
	m_World = RE::NiTransform();
	m_Transform = Constants::kIdentityTransform;
	m_PrevTransform = Constants::kIdentityTransform;
	m_NeedsPrevInit = false;

	WriteTransform();

	const bool prevAlpha = m_Flags.all(Flags::Alpha);
	const bool alpha = m_Properties.IsAlpha();
	if (prevAlpha != alpha)
	{
		m_Flags.set(alpha, Flags::Alpha);

		for (auto& entry : m_GeometryEntries)
			entry.desc.flags = alpha ? nvrhi::rt::GeometryFlags::None : nvrhi::rt::GeometryFlags::Opaque;

		MarkDirty(DirtyFlags::Alpha);
	}

	UpdateMaterial();
}
