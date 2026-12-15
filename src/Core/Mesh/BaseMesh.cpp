#include "Core/Mesh/BaseMesh.h"
#include "Core/ClusterManager.h"
#include "Core/Mesh/Mesh.h"
#include "Core/Mesh/LandLODMesh.h"
#include "Core/Mesh/TreeAnimMesh.h"
#include "Core/Mesh/SkinnedMesh.h"
#include "Core/Mesh/DynamicMesh.h"
#include "Core/Mesh/SubIndexMesh.h"
#include "Core/Mesh/InstancedMesh.h"
#include "Core/Mesh/MultiStreamInstanceMesh.h"
#include "Renderer.h"
#include "Utils/DXVKInterop.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Core/OmmManager.h"
#include "Types/RE/RE.h"
#include "interop/Triangle.hlsli"
#include "Core/TextureManager.h"
#include "Core/MaterialTexture.h"
#include "Core/Material/Skyrim/LightingMaterial.h" // [remake] material payloads for the alpha-coverage filters
#include "Core/Material/Skyrim/PBRMaterial.h"
#include "Core/Material/Skyrim/EffectMaterial.h"

#include <algorithm>

BaseMesh::~BaseMesh()
{
	auto& meshManager = Scene::GetSingleton()->GetSceneGraph()->GetMeshManager();

	for (const auto& entry : m_GeometryEntries)
		if (entry.geometryIndex != UINT16_MAX)
			meshManager->ReleaseGeometryIndex(entry.geometryIndex);

	if (m_MeshIndex != UINT16_MAX) {
		ClusterManager::GetSingleton()->UnregisterStaticMesh(m_MeshIndex);
		meshManager->ReleaseMeshIndex(m_MeshIndex);
	}

	// [remake] Pending GPU OMM bakes must never touch a destroyed mesh.
	if (m_AliveToken)
		*m_AliveToken = false;
}

eastl::unique_ptr<BaseMesh> BaseMesh::Create(RE::BSTriShape* bsTriShape, nvrhi::ICommandList* commandList)
{
	auto validate = [](eastl::unique_ptr<BaseMesh> mesh) -> eastl::unique_ptr<BaseMesh> {
		if (!mesh->IsReady())
			return nullptr;
		mesh->RefreshLandscapeFlag(); // [remake]
		return mesh;
	};

	const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(bsTriShape);

	if (geometryData.rendererData) {
		if (auto* extra = Util::Adapter::GetIntegersExtraData(bsTriShape, Constants::ExtraData::LandLOD)) {
			if (extra->size > 0 && extra->value[0] == 4)
				return validate(eastl::make_unique<LandLODMesh>(bsTriShape, commandList));
		}

		if (auto* subIndexTriShape = Util::Adapter::AsSubIndexTriShape(bsTriShape))
			return validate(eastl::make_unique<SubIndexMesh>(subIndexTriShape));

		if (auto* multiStreamTriShape = Util::Adapter::AsMultiStreamInstanceTriShape(bsTriShape))
		{
#if defined(SKYRIM)
			// Grass is a multi-stream shape like tree LOD; it carries an owned parent so its
			// per-group merged meshes follow the normal mesh lifecycle.
			auto* shaderProperty = geometryData.shaderProperty;
			if (shaderProperty && shaderProperty->GetRTTI() == Constants::rtti::BSGrassShaderProperty.get())
				return validate(eastl::make_unique<MultiStreamInstanceMesh>(bsTriShape, commandList));
#endif
			return validate(eastl::make_unique<InstancedMesh>(multiStreamTriShape, commandList));
		}

#if defined(FALLOUT4)
		// Does this mean DynamicMesh has rendererData in Fallout4?
		// It would also apply for SkinnedMesh
		if (!geometryData.rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_VERTEX)) {
			logger::warn("BaseMesh::Create - Mesh {} has no vertex position.", MakeDebugName(bsTriShape).c_str());
			return nullptr;
		}
#endif

#if defined(SKYRIM)
		// [remake] some meshes (e.g. TreePineForest) keep full vertex flags on BSGeometry::vertexDesc
		// while rendererData->vertexDesc has zeroed flag bits; fall back when flags are missing.
		const auto treeAnimDesc = (geometryData.rendererData->vertexDesc.GetFlags() != 0) ?
			geometryData.rendererData->vertexDesc :
			geometryData.vertexDesc;
		if (Util::Adapter::IsTreeAnim(geometryData.shaderProperty, treeAnimDesc))
			return validate(eastl::make_unique<TreeAnimMesh>(bsTriShape, commandList));
#endif

		return validate(eastl::make_unique<Mesh>(bsTriShape, commandList));
	}

#if !defined(FALLOUT4)
	if (auto bsDynamicTriShape = Util::Adapter::AsDynamicTriShape(bsTriShape))
		return validate(eastl::make_unique<DynamicMesh>(bsDynamicTriShape, commandList));
#endif

	if (geometryData.skinInstance)
		return validate(eastl::make_unique<SkinnedMesh>(bsTriShape, commandList));

	logger::warn("BaseMesh::Create - No renderer data or skin instance for {}", MakeDebugName(bsTriShape));
	return nullptr;
}

eastl::string BaseMesh::MakeDebugName(RE::BSTriShape* bsTriShape)
{
	if (bsTriShape->name.empty())
		return { std::format("{}", fmt::ptr(bsTriShape)).c_str() };

	return { bsTriShape->name.c_str() };
}

void BaseMesh::MarkDirty(DirtyFlags flag) {
	if (flag == DirtyFlags::None)
		return;

	// Mesh-local flags reach the cluster via CommitDirtyFlags(), which BuildClusters scans.
	m_DirtyFlags.set(flag);
}

bool BaseMesh::ValidateCounts(uint32_t numTriangles, uint32_t numVertices)
{
	if (numTriangles == 0) {
		logger::warn("BaseMesh::ValidateCounts - Num triangles equals 0, skipping.");
		return false;
	}

	if (numVertices == 0) {
		logger::warn("BaseMesh::ValidateCounts - Num vertices equals 0, skipping.");
		return false;
	}

	return true;
}

BaseMesh::BufferDescriptor BaseMesh::CreateVulkanBuffer(
	ID3D11Buffer* buffer11,
	const char* debugName,
	const char* logContext,
	const char* resourceKind,
	DescriptorTableManager* descriptorTable)
{
	BufferDescriptor buffer{};

	if (!buffer11) {
		logger::error("{} - D3D11 {} buffer is null", logContext, resourceKind);
		return buffer;
	}

	winrt::com_ptr<IDXGIVkInteropBuffer> interopBuffer;
	auto hr = buffer11->QueryInterface(IID_PPV_ARGS(interopBuffer.put()));
	if (FAILED(hr)) {
		logger::error("{} - Failed to query IDXGIVkInteropBuffer: 0x{:08X}", logContext, static_cast<uint32_t>(hr));
		return buffer;
	}

	VkBuffer vkBuffer = VK_NULL_HANDLE;
	VkDeviceSize sliceOffset = 0;
	VkDeviceSize sliceLength = 0;
	VkDeviceAddress gpuAddress = 0;
	hr = interopBuffer->GetVulkanBufferInfo(&vkBuffer, &sliceOffset, &sliceLength, &gpuAddress);
	if (FAILED(hr) || !vkBuffer) {
		logger::error("{} - GetVulkanBufferInfo failed: 0x{:08X}", logContext, static_cast<uint32_t>(hr));
		return buffer;
	}

	auto bufferDesc = nvrhi::BufferDesc()
		.setByteSize(sliceOffset + sliceLength)
		.setCanHaveRawViews(true)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
		.setIsAccelStructBuildInput(true)
		.setDebugName(debugName);

	auto device = Renderer::GetSingleton()->GetDevice();
	buffer.m_Buffer = device->createHandleForNativeBuffer(
		nvrhi::ObjectTypes::VK_Buffer,
		nvrhi::Object(vkBuffer),
		bufferDesc);

	if (buffer.m_Buffer) {
		buffer.m_SourceBuffer.copy_from(buffer11);

		buffer.m_Descriptor = descriptorTable->CreateDescriptorHandle(nvrhi::BindingSetItem::RawBuffer_SRV(0, buffer.m_Buffer));
		if (!buffer.m_Descriptor.IsValid())
			return {};
	}
	else {
		logger::error("{} - Failed to create handle for native Vulkan buffer", logContext);
	}

	buffer.m_Offset = sliceOffset;
	return buffer;
}

BaseMesh::BufferDescriptor BaseMesh::CreateDX12Buffer(
	ID3D12Resource* resourceDX12,
	ID3D11Buffer* buffer11,
	const char* debugName,
	const char* logContext,
	const char* resourceKind,
	DescriptorTableManager* descriptorTable,
	uint64_t offset,
	nvrhi::Format format)
{
	BufferDescriptor buffer{};

	if (!resourceDX12 || !buffer11) {
		logger::debug("{} - Null D3D12 ({:p}) or D3D11 ({:p}) {} buffer.",
			logContext, static_cast<const void*>(resourceDX12), static_cast<const void*>(buffer11), resourceKind);
		return buffer;
	}

	auto resourceDesc = resourceDX12->GetDesc();

	D3D11_BUFFER_DESC resourceDesc11;
	buffer11->GetDesc(&resourceDesc11);

	if (resourceDesc.Width != resourceDesc11.ByteWidth) {
		logger::error("D3D11 ({}) and D3D12 ({}) {} buffer size mismatch.", resourceDesc11.ByteWidth, resourceDesc.Width, resourceKind);
		return buffer;
	}

	auto bufferDesc = nvrhi::BufferDesc()
		.setByteSize(resourceDesc.Width)
		.setCanHaveRawViews(true)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource)
		.setIsAccelStructBuildInput(true)
		.setDebugName(debugName);

	// [remake] Optional typed format (index buffers) read by the GPU OMM baker.
	if (format != nvrhi::Format::UNKNOWN)
		bufferDesc.setFormat(format);

	auto device = Renderer::GetSingleton()->GetDevice();
	buffer.m_Buffer = device->createHandleForNativeBuffer(
		nvrhi::ObjectTypes::D3D12_Resource,
		nvrhi::Object(resourceDX12),
		bufferDesc);

	if (buffer.m_Buffer) {
		buffer.m_SourceBuffer.copy_from(buffer11);

		buffer.m_Descriptor = descriptorTable->CreateDescriptorHandle(nvrhi::BindingSetItem::RawBuffer_SRV(0, buffer.m_Buffer));
		if (!buffer.m_Descriptor.IsValid())
			return {};
	}
	else {
		logger::error("{} - Failed to create handle for native buffer;", logContext);
	}

	buffer.m_Offset = offset;
	return buffer;
}

BaseMesh::BufferDescriptor BaseMesh::CreateIndexBuffer(RE::BSGraphics::TriShape* triShape)
{
	auto* descriptorTable = Scene::GetSingleton()->GetSceneGraph()->GetTriangleDescriptors()->m_DescriptorTable.get();

	if (Renderer::GetSingleton()->IsVulkan()) {
		return CreateVulkanBuffer(
			Util::Adapter::GetD3D11IndexBuffer(triShape),
			"Index Buffer (VK)",
			"BaseMesh::CreateIndexBuffer",
			"index",
			descriptorTable);
	}

#if defined(FALLOUT4)
	const uint64_t offset = triShape->indexBuffer->dataOffset;
#else
	const uint64_t offset = 0;
#endif

	return CreateDX12Buffer(
		Util::Adapter::GetIndexBufferDX12(triShape),
		Util::Adapter::GetD3D11IndexBuffer(triShape),
		"Index Buffer",
		"BaseMesh::CreateIndexBuffer",
		"index",
		descriptorTable,
		offset,
		// [remake] nvrhi's OMM baker reads indexBuffer->getDesc().format; Skyrim index buffers are 16-bit.
		nvrhi::Format::R16_UINT);
}

BaseMesh::BufferDescriptor BaseMesh::CreateVertexBuffer(RE::BSGraphics::TriShape* triShape)
{
	auto* descriptorTable = Scene::GetSingleton()->GetSceneGraph()->GetVertexDescriptors()->m_DescriptorTable.get();

	if (Renderer::GetSingleton()->IsVulkan()) {
		return CreateVulkanBuffer(
			Util::Adapter::GetD3D11VertexBuffer(triShape),
			"Vertex Buffer (VK)",
			"BaseMesh::CreateVertexBuffer",
			"vertex",
			descriptorTable);
	}

#if defined(FALLOUT4)
	const uint64_t offset = triShape->vertexBuffer->dataOffset;
#else
	const uint64_t offset = 0;
#endif

	return CreateDX12Buffer(
		Util::Adapter::GetVertexBufferDX12(triShape),
		Util::Adapter::GetD3D11VertexBuffer(triShape),
		"Vertex Buffer",
		"BaseMesh::CreateVertexBuffer",
		"vertex",
		descriptorTable,
		offset);
}

void BaseMesh::Update([[ maybe_unused ]] nvrhi::ICommandList* commandList)
{ 
	m_Properties.Update(m_BSTriShape, m_Flags.all(Flags::Eyes));
	WriteProperties();

	m_WorldBound = m_BSTriShape->worldBound;

	// Update Transform
	{
		m_World = m_BSTriShape->world;

		const bool isPlayer = m_Cluster ? m_Cluster->IsPlayer() : false;
		bool drawFirstPerson = false;
		if (isPlayer) {
			const auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
			if ((drawFirstPerson = sceneGraph->GetDrawFirstPerson()))
				m_World.translate += sceneGraph->GetFirstPersonPosition();
		}

		m_Flags.set(drawFirstPerson, Flags::FirstPerson);

		float3x4 transform;
		XMStoreFloat3x4(&transform, Util::Math::GetXMFromNiTransform(m_World));

		if (m_NeedsPrevInit)
			MarkDirty(DirtyFlags::Transform);
		else if (!Util::Math::MatrixNearEqual(transform, m_Transform))
			MarkDirty(DirtyFlags::Transform);
		else if (!Util::Math::MatrixNearEqual(m_Transform, m_PrevTransform))
			MarkDirty(DirtyFlags::Transform);

		if (m_NeedsPrevInit) {
			m_PrevTransform = transform;
			m_NeedsPrevInit = false;
		}
		else {
			m_PrevTransform = m_Transform;
		}

		m_Transform = transform;

		WriteTransform();
	}

	// Update Geometry Desc opaque flag
	{
		const bool prevAlpha = m_Flags.all(Flags::Alpha);
		// [remake] Portal window glass must stay a non-opaque BLAS geometry so the lattice can be
		// resolved per texel instead of blocking the whole aperture.
		const bool portalGlass =
			(m_Properties.GetData().ShaderFlags & Properties::kPortalWindowGlass) != 0u;
		const bool alpha = m_Properties.IsAlpha() || portalGlass;
		if (prevAlpha != alpha)
		{
			m_Flags.set(alpha, Flags::Alpha);

			for (auto& entry: m_GeometryEntries)
			{
				entry.desc.flags = alpha ? nvrhi::rt::GeometryFlags::None : nvrhi::rt::GeometryFlags::Opaque;
			}

			MarkDirty(DirtyFlags::Alpha);
		}
	}

	UpdateMaterial();
}

void BaseMesh::CommitDirtyFlags()
{
	// SubIndexMesh has no cluster
	if (m_Cluster)
		m_Cluster->UpdateDirtyFlags(m_DirtyFlags.get());

	// Clear dirty flags after they've been "consumed" by the cluster
	ClearDirtyFlags();
}

nvrhi::rt::GeometryDesc BaseMesh::MakeGeometryDesc(nvrhi::IBuffer* indexBuffer, uint64_t indexOffset, uint32_t indexCount, nvrhi::IBuffer* vertexBuffer, uint64_t vertexOffset, uint16_t vertexStride, uint32_t vertexCount, uint32_t transformIndex, nvrhi::Format vertexFormat)
{
	if (transformIndex == UINT32_MAX)
		logger::critical("Mesh has unitialized transform index");

	return MakeGeometryDesc(
		indexBuffer, indexOffset, indexCount,
		vertexBuffer, vertexOffset, vertexStride, vertexCount,
		Scene::GetSingleton()->GetSceneGraph()->GetTransformBuffer(),
		static_cast<uint64_t>(transformIndex) * sizeof(TransformData),
		vertexFormat);
}

nvrhi::rt::GeometryDesc BaseMesh::MakeGeometryDesc(nvrhi::IBuffer* indexBuffer, uint64_t indexOffset, uint32_t indexCount, nvrhi::IBuffer* vertexBuffer, uint64_t vertexOffset, uint16_t vertexStride, uint32_t vertexCount, nvrhi::IBuffer* transformBuffer, uint64_t transformOffset, nvrhi::Format vertexFormat)
{
	nvrhi::rt::GeometryDesc geometryDesc;

	auto& geometryTriangles = geometryDesc.geometryData.triangles;

	geometryTriangles.indexBuffer = indexBuffer;
	geometryTriangles.indexOffset = indexOffset; // Byte offset into index buffer GPU VA
	geometryTriangles.indexFormat = nvrhi::Format::R16_UINT;
	geometryTriangles.indexCount = indexCount;

	geometryTriangles.vertexBuffer = vertexBuffer;
	geometryTriangles.vertexOffset = vertexOffset; // Byte offset into vertex buffer GPU VA
	geometryTriangles.vertexFormat = vertexFormat;
	geometryTriangles.vertexStride = vertexStride;
	geometryTriangles.vertexCount = vertexCount;

	geometryDesc.setTransformBuffer(transformBuffer, transformOffset);

	geometryDesc.flags = nvrhi::rt::GeometryFlags::Opaque;

	return geometryDesc;
}

void BaseMesh::SetHidden(bool hidden)
{
	const bool wasHidden = m_State.any(State::Hidden);

	m_State.set(hidden, State::Hidden);

	if (wasHidden != hidden)
		MarkDirty(DirtyFlags::Visibility);
}

void BaseMesh::RefreshLandscapeFlag()
{
	// [remake] Properties and the debug name are complete when mesh creation is validated.
	m_IsLandscape = (m_Properties.GetData().ShaderFlags & Properties::ShaderFlags::kMultiTextureLandscape) != 0u ||
		m_Name.find("Block (") == 0;
}

bool BaseMesh::IsTwoSided()
{
	return m_Properties.GetData().ShaderFlags & Properties::ShaderFlags::kTwoSided;
}

bool BaseMesh::IsHidden() const
{
	return m_State.any(State::Hidden, State::SubIndexHidden);
}

void BaseMesh::OnDestroy() {
	std::scoped_lock lock(m_BSTriShapeMutex);
	m_State.set(State::Destroyed); // [remake] Exclude immediately from TTL retention.
	m_BSTriShape = nullptr;

	// [remake] Pending GPU OMM bakes must never touch a destroyed mesh.
	if (m_AliveToken)
		*m_AliveToken = false;
}

bool BaseMesh::SetOwner(RE::TESObjectREFR* owner)
{
	if (m_Owner == owner)
		return false;

	m_PrevOwner = m_Owner;
	m_Owner = owner;
	
	// Owner change re-buckets the mesh into another cluster -> both clusters rebuild.
	MarkDirty(DirtyFlags::Visibility);
	
	SetEyeFlag();

	return true;
}

void BaseMesh::SetEyeFlag()
{
	if (!m_Owner)
		return;

	// Once an eye, always an eye.
	if (!m_Flags.none(Flags::Eyes))
		return;

#if defined(SKYRIM)
	auto baseObj = Util::Adapter::GetBaseObject(m_Owner);
	if (!baseObj)
		return;

	auto npc = baseObj->As<RE::TESNPC>();
	if (!npc)
		return;

	auto eyePart = npc->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kEyes);
	if (!eyePart)
		return;

	const bool isEye = (strcmp(eyePart->formEditorID.c_str(), m_Name.c_str()) == 0);
	m_Flags.set(isEye, Flags::Eyes);
#endif
}

void BaseMesh::CreateMaterial()
{
	auto shaderProperty = Util::Adapter::GetGeometryRuntimeData(m_BSTriShape).shaderProperty;
	m_Material = Scene::GetSingleton()->GetSceneGraph()->GetMaterial(shaderProperty);
}

void BaseMesh::UpdateMaterial()
{
	if (!m_Material)
		return;

	// Only update water for now, saves some precious CPU time which we cannot afford (yet)
	if (m_Material->GetData()->Type != MaterialBase::Type::Water)
		return;

	m_Material->Update(Util::Adapter::GetGeometryRuntimeData(m_BSTriShape).shaderProperty->material);
}

bool BaseMesh::AllocateMeshIndex()
{
	m_MeshIndex = static_cast<uint16_t>(Scene::GetSingleton()->GetSceneGraph()->AllocateMeshIndex());
	return m_MeshIndex != UINT16_MAX;
}

uint16_t BaseMesh::AllocateGeometryIndex()
{
	return static_cast<uint16_t>(Scene::GetSingleton()->GetSceneGraph()->AllocateGeometryIndex());
}


void BaseMesh::WriteProperties() const
{
	const auto& sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	sceneGraph->GetMeshManager()->WritePropertiesData(m_MeshIndex, m_Properties.GetData());
}

void BaseMesh::WriteTransform() const
{
	const auto& sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	sceneGraph->WriteTransformData(m_MeshIndex, m_Transform, m_PrevTransform);
}

void BaseMesh::AttachOmmResource(size_t geometryIndex, const std::shared_ptr<OmmResource>& resource)
{
	if (!resource)
		return;

	if (m_OmmResources.size() < m_GeometryEntries.size())
		m_OmmResources.resize(m_GeometryEntries.size());

	if (geometryIndex < m_OmmResources.size())
		m_OmmResources[geometryIndex] = resource;

	m_OmmResource = resource;

	// [remake] One mesh-level hash drives BLAS sharing; mix every attached geometry resource.
	uint64_t hash = 14695981039346656037ull;
	for (const auto& entryResource : m_OmmResources) {
		const uint64_t value = entryResource ? entryResource->contentHash : 0;
		hash = (hash ^ value) * 1099511628211ull;
	}
	m_OmmHash = hash;

	if (geometryIndex >= m_GeometryEntries.size())
		return;

	auto& entry = m_GeometryEntries[geometryIndex];
	if (entry.desc.geometryType != nvrhi::rt::GeometryType::Triangles)
		return;

	auto& tris = entry.desc.geometryData.triangles;
	tris.opacityMicromap = resource->opacityMicromap;
	tris.ommIndexBuffer = resource->indexBuffer;
	// Each geometry entry owns its own micromap array, so its triangle list starts at 0.
	tris.ommIndexBufferOffset = 0;
	tris.ommIndexFormat = resource->indexFormat;
	tris.pOmmUsageCounts = resource->indexHistogram.data();
	tris.numOmmUsageCounts = static_cast<uint32_t>(resource->indexHistogram.size());

	OnOmmAttached();
}

void BaseMesh::SetupOpacityMicromap(nvrhi::ICommandList* commandList)
{
	if (!Util::Adapter::GetAlphaProperty(m_BSTriShape))
		return;

	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	const auto& ommManager = sceneGraph->GetOmmManager();
	if (!ommManager || !ommManager->IsSupported())
		return;

	// 1. Pre-baked payload shipped in the mesh extra data (shared triangle offsets inside one array).
	m_OmmResource = ommManager->GetOrCreate(m_BSTriShape, commandList);
	if (m_OmmResource) {
		m_OmmHash = m_OmmResource->contentHash;

		uint64_t triangleOffset = 0;
		for (auto& entry : m_GeometryEntries) {
			if (entry.desc.geometryType == nvrhi::rt::GeometryType::Triangles) {
				auto& tris = entry.desc.geometryData.triangles;
				tris.opacityMicromap = m_OmmResource->opacityMicromap;
				tris.ommIndexBuffer = m_OmmResource->indexBuffer;
				tris.ommIndexBufferOffset = triangleOffset * sizeof(uint16_t);
				tris.ommIndexFormat = m_OmmResource->indexFormat;
				tris.pOmmUsageCounts = m_OmmResource->indexHistogram.data();
				tris.numOmmUsageCounts = static_cast<uint32_t>(m_OmmResource->indexHistogram.size());

				triangleOffset += tris.indexCount / 3;
			}
		}
		return;
	}

	// 2. Asynchronous GPU bake ([OMM] EnableGpuOmmBake).
	if (!ommManager->IsGpuBakeEnabled() || !commandList || !m_Material)
		return;

	EnqueueGpuOmmBakes(*ommManager);
}

void BaseMesh::EnqueueGpuOmmBakes(OmmManager& ommManager)
{
	if (!m_BSTriShape)
		return;

	// [remake] Refresh the property block first: the constructor leaves m_Properties at defaults,
	// so ShaderFlags/Alpha would otherwise be stale when the bake filters are evaluated.
	m_Properties.Update(m_BSTriShape, m_Flags.all(Flags::Eyes));

	auto* alphaProperty = Util::Adapter::GetAlphaProperty(m_BSTriShape);
	if (!alphaProperty)
		return;

	// Alpha-test only: blending/additive cutouts are not binary and cannot be baked as an OMM.
	if (!alphaProperty->GetAlphaTesting() || alphaProperty->GetAlphaBlending())
		return;

	auto* shaderProperty = Util::Adapter::GetGeometryRuntimeData(m_BSTriShape).shaderProperty;
	if (!shaderProperty)
		return;

	const auto& properties = m_Properties.GetData();
	const uint32_t shaderFlags = properties.ShaderFlags;

	// Vertex-alpha foliage uses per-vertex alpha, not the texture alpha channel.
	if ((shaderFlags & Properties::kVertexAlpha) && !(shaderFlags & Properties::kTreeAnim))
		return;
	if (shaderFlags & (Properties::kGrayscaleToPaletteAlpha | Properties::kRefraction))
		return;
	if (properties.Alpha < 0.999f)
		return;

	const auto* materialData = m_Material->GetData();
	if (!materialData)
		return;

	// [remake] Distant tree atlases and very large geometries are skipped: their bake dominates a
	// frame's GPU submission and triggers a TDR (Device Removed) while a cell streams in.
	if (materialData->Type == MaterialBase::Type::DistantTree)
		return;

	// [remake] The shader multiplies the sampled alpha by the material alpha (RemakeGeometry.hlsli),
	// so a non-unit value would make the baked cutout diverge from the traced silhouette.
	MaterialBase* material = m_Material.get();
	if (dynamic_cast<LightingMaterial*>(material)) {
		const auto* lightingData = static_cast<const LightingMaterialData*>(materialData);
		if (static_cast<float>(lightingData->MaterialAlpha) < 0.999f)
			return;
	} else if (dynamic_cast<PBRMaterial*>(material)) {
		const auto* pbrData = static_cast<const PBRMaterialData*>(materialData);
		if (static_cast<float>(pbrData->MaterialAlpha) < 0.999f)
			return;
	} else if (dynamic_cast<EffectMaterial*>(material)) {
		const auto* effectData = static_cast<const EffectMaterialData*>(materialData);
		if (static_cast<float>(effectData->BaseColor.w) < 0.999f)
			return;
	}

	// Non-unit UV transforms are applied in the shader; the baker only sees raw UVs.
	const float offsetU = static_cast<float>(materialData->TexCoordOffset.x);
	const float offsetV = static_cast<float>(materialData->TexCoordOffset.y);
	const float scaleU = static_cast<float>(materialData->TexCoordScale.x);
	const float scaleV = static_cast<float>(materialData->TexCoordScale.y);
	if (offsetU != 0.0f || offsetV != 0.0f || scaleU != 1.0f || scaleV != 1.0f)
		return;

	const uint32_t vertexFlags = m_VertexDesc.GetFlags();
	if (vertexFlags == 0 || (vertexFlags & RE::BSGraphics::Vertex::Flags::VF_UV) == 0)
		return;

	const uint16_t vertexStride = Util::Geometry::GetStoredVertexSize(m_VertexDesc);
	if (vertexStride == 0)
		return;

	nvrhi::IBuffer* restVertexBuffer = nullptr;
	uint64_t restVertexOffset = 0;
	if (!GetRestVertexBuffer(restVertexBuffer, restVertexOffset) || !restVertexBuffer)
		return;

	const auto* alphaMaterialTexture = m_Material->GetPrimaryAlphaTexture();
	if (!alphaMaterialTexture || !alphaMaterialTexture->sourceTexture)
		return;

	const uint16_t descriptorIndex = alphaMaterialTexture->texture.GetDescriptorIndex();
	if (descriptorIndex == UINT16_MAX)
		return;

	auto* alphaTexture = Scene::GetSingleton()->GetSceneGraph()->GetTextureManager()->GetTextureByDescriptor(descriptorIndex);
	if (!alphaTexture)
		return;

	const auto& textureDesc = alphaTexture->getDesc();
	if (textureDesc.dimension != nvrhi::TextureDimension::Texture2D || textureDesc.width <= 1 || textureDesc.height <= 1)
		return;

	const uint64_t texCoordOffset = restVertexOffset +
		m_VertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0);
	float alphaCutoff = std::clamp(alphaProperty->alphaThreshold / 255.0f, 0.0f, 1.0f);

	// [remake] Two-sided foliage uses a softened cutout in the shader so 1-2px twigs stay connected;
	// the bake must sample with the same threshold.
	if ((shaderFlags & Properties::kTwoSided) != 0)
		alphaCutoff = std::min(alphaCutoff, 0.35f);

	// [remake] Vanilla lighting materials with kClampSClampT sample the diffuse map with clamped UVs;
	// the baker has to match or the cutout silhouette shifts at the texture border.
	nvrhi::SamplerAddressMode sampleMode = nvrhi::SamplerAddressMode::Wrap; // [remake]
	if (shaderProperty->GetMaterialType() == RE::BSShaderMaterial::Type::kLighting) {
		if (auto* lightingMaterial = static_cast<RE::BSLightingShaderMaterialBase*>(shaderProperty->material)) {
			if (lightingMaterial->textureClampMode ==
				static_cast<std::int32_t>(RE::BSGraphics::TextureAddressMode::kClampSClampT)) {
				sampleMode = nvrhi::SamplerAddressMode::Clamp;
			}
		}
	}

	const auto& aliveToken = m_AliveToken;

	for (size_t i = 0; i < m_GeometryEntries.size(); ++i) {
		const auto& entry = m_GeometryEntries[i];
		if (entry.desc.geometryType != nvrhi::rt::GeometryType::Triangles)
			continue;

		const auto& tris = entry.desc.geometryData.triangles;
		if (!tris.indexBuffer || tris.indexCount < 3)
			continue;
		// [remake] Bound the per-bake triangle count: oversized meshes are the TDR risk.
		if (tris.indexCount / 3u > 30000u)
			continue;

		OmmManager::GpuBakeRequest request;
		request.indexBuffer = tris.indexBuffer;
		request.indexOffset = tris.indexOffset;
		request.indexCount = tris.indexCount;
		request.vertexCount = tris.vertexCount;
		request.texCoordBuffer = restVertexBuffer;
		request.texCoordOffset = texCoordOffset;
		request.texCoordStride = vertexStride;
		request.texCoordFormat = nvrhi::Format::R16_FLOAT;
		request.alphaTexture = alphaTexture;
		request.alphaCutoff = alphaCutoff;
		request.sampleMode = sampleMode; // [remake] Clamp when the vanilla material clamps

		ommManager.EnqueueGpuBake(this, aliveToken, i, request);
	}
}