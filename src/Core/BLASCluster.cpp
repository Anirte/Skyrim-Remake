#include "Core/BLASCluster.h"
#include "Core/ClusterManager.h"
#include "Core/BLASManager.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Renderer.h"
#include "Util.h"
#include "Types/RE/RE.h"
#include "Types/InstanceMask.h"
#include "Core/ParallelTriShapeWalker.h"  // [remake] TreeDiag
#include "Core/Mesh/SkinnedMesh.h"        // [remake] TreeDiag

#include <eastl/algorithm.h>

#include <cmath>    // [remake] TreeDiag
#include <cfloat>   // [remake] TreeSteady
#include <string>   // [remake] TreeDiag
#include <algorithm>  // [remake] TreeDiag
#include <chrono>

void BLASCluster::DeferReleaseDedicatedBLAS()
{
	// [remake] Only dedicated (unshared) resources are owned solely by this cluster, so dropping the
	// [remake] shared_ptr here would free the GPU structure immediately while in-flight TLAS builds or
	// [remake] traces may still reference it. Route it through the manager's fence-backed queue.
	if (!m_BLASResource || m_BLASResource->m_IsShared || !m_BLASResource->m_BLAS)
		return;

	auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
	if (!sceneGraph)
		return;

	auto* renderer = Renderer::GetSingleton();
	if (auto* blasManager = sceneGraph->GetBLASManager().get(); blasManager && renderer)
		blasManager->EnqueueRelease(m_BLASResource, renderer->GetLastSubmittedFence(), renderer->GetFrameIndex());
}

BLASCluster::~BLASCluster()
{
	DeferReleaseDedicatedBLAS();  // [remake]
}

BLASCluster::BLASCluster(RE::TESObjectREFR* owner)
{
	// [remake] Store a safe engine handle to the owner instead of a raw pointer (see BLASCluster.h).
	m_HasOwner = owner != nullptr;
	if (owner) {
		m_OwnerHandle = owner->GetHandle();
		m_Name = { std::format("Cluster {:08X}", owner->GetFormID()).c_str() };
	}
	else {
		m_Name = { "Cluster (orphan)" };
	}

	m_Flags.set(owner && Util::IsPlayer(owner), Flags::Player);
}

void BLASCluster::AddMember(BaseMesh* mesh)
{
	{
		std::scoped_lock lock(m_MemberMutex);
		auto [it, inserted] = m_MemberSet.emplace(mesh);
		if (!inserted)
			return;

		m_Members.push_back(mesh);
	}

	mesh->SetCluster(this);

	{
		std::scoped_lock lock(m_DirtyMutex);		
		m_DirtyFlags.set(DirtyFlags::Mesh);
	}
}

void BLASCluster::RemoveMember(BaseMesh* mesh)
{
	{
		std::scoped_lock lock(m_MemberMutex);
		const bool removed = m_MemberSet.erase(mesh);
		if (!removed)
			return;

		m_Members.erase_last(mesh);
	}

	mesh->SetCluster(nullptr);

	{
		std::scoped_lock lock(m_DirtyMutex);
		m_DirtyFlags.set(DirtyFlags::Mesh);
	}
}

void BLASCluster::UpdateTransform() {

	// [remake] TTL can retain a cluster after Skyrim detaches its 3D node or destroys the refr
	// [remake] (cell unload / quit). Resolve the owner via the engine handle: if the object is
	// [remake] gone, keep the last valid transform until the TTL expires or the owner is removed.
	if (m_HasOwner) {
		auto ownerPtr = m_OwnerHandle.get();
		if (!ownerPtr)
			return;
		auto* object = ownerPtr->Get3D(false);
		if (!object)
			return;
		auto world = object->world;

		// Mental gymnastics here because the first person node is placed at origin and only properly translated during first person view rendering
		if (IsPlayer()) {
			const auto sceneGraph = Scene::GetSingleton()->GetSceneGraph();
			if (sceneGraph->GetDrawFirstPerson()) {
				object = Util::Adapter::GetFirstPerson3D(RE::PlayerCharacter::GetSingleton());
				if (!object)
					return;
				world = object->world;
				world.translate += sceneGraph->GetFirstPersonPosition();
			}
		}

		float3x4 transform;
		XMStoreFloat3x4(&transform, Util::Math::GetXMFromNiTransform(world));

		if (m_NeedsPrevInit) {
			m_PrevTransform = transform;
			m_NeedsPrevInit = false;
		} else {
			m_PrevTransform = m_Transform;
		}

		m_Transform = transform;

		m_WorldBound = object->worldBound;
	}
	else {
		if (m_Members.empty()) {
			m_Transform = Constants::kIdentityTransform;
			m_PrevTransform = Constants::kIdentityTransform;
			m_NeedsPrevInit = false;
		}
		else {
			const auto& mesh = m_Members.front();
			if (!mesh || mesh->IsMarkedForDestruction())
				return;
			m_Transform = mesh->GetTransform();

			if (m_NeedsPrevInit) {
				m_PrevTransform = m_Transform;
				m_NeedsPrevInit = false;
			} else {
				m_PrevTransform = mesh->GetPrevTransform();
			}

			m_WorldBound = mesh->GetWorldBound();
		}
	}
}

// [remake] TreeSteady: enqueue a one-shot GPU readback; copy runs on the next driver call,
// map on the frame after that (no blocking during scene load).
void BLASCluster::QueueTreeDiagReadback(const char* name, uint16_t meshIndex, uint32_t vertexCount,
	uint64_t vertexDescRaw, uint32_t entries, uint32_t triangles,
	nvrhi::IBuffer* src, uint32_t kind, uint64_t srcOffset)
{
	if (!src)
		return;
	for (const auto& k : m_TreeDiagReadbackKeys)
		if (k == name)
			return;
	m_TreeDiagReadbackKeys.push_back(name);

	TreeDiagReadback rb;
	rb.name = name;
	rb.meshIndex = meshIndex;
	rb.vertexCount = vertexCount;
	rb.vertexDescRaw = vertexDescRaw;
	rb.geometryEntries = entries;
	rb.triangles = triangles;
	rb.live = src;
	rb.kind = kind;
	rb.srcOffset = srcOffset;
	m_TreeDiagReadbacks.push_back(eastl::move(rb));
}

// [remake] TreeSteady: two-phase readback driver for live vertices (interleaved), animated
// positions (float4) and index buffers (uint16). Copy on frame N, map on frame N+1.
void BLASCluster::UpdateTreeDiagReadbacks(nvrhi::ICommandList* commandList)
{
	if (m_TreeDiagReadbacks.empty())
		return;

	auto* renderer = Renderer::GetSingleton();
	auto device = renderer->GetDevice();

	for (auto& rb : m_TreeDiagReadbacks) {
		if (rb.stage == TreeDiagReadback::Stage::Copy) {
			if (!rb.live) {
				rb.name = {};
				continue;
			}

			size_t elemSize = 16;
			if (rb.kind == 0) {
				VertexDesc desc(rb.vertexDescRaw);
				elemSize = desc.GetVertexSize();
			} else if (rb.kind == 2) {
				elemSize = 2;
			}
			if (elemSize == 0 || rb.vertexCount == 0) {
				logger::info("[TreeSteady] readback name='{}' SKIPPED elemSize=0 count={}", rb.name, rb.vertexCount);
				rb.name.clear();
				continue;
			}

			const uint32_t sample = std::min<uint32_t>(rb.vertexCount, 96u);
			const size_t bytes = static_cast<size_t>(sample) * elemSize;
			rb.staging = device->createBuffer(nvrhi::BufferDesc()
				.setByteSize(bytes)
				.setCpuAccess(nvrhi::CpuAccessMode::Read)
				.setDebugName(std::format("TreeSteady readback {}", rb.name).c_str()));
			if (!rb.staging) {
				rb.name.clear();
				continue;
			}

			rb.copyBytes = bytes;
			commandList->copyBuffer(rb.staging, 0, rb.live, rb.srcOffset, bytes);
			rb.stage = TreeDiagReadback::Stage::Read;
			continue;
		}

		void* mapped = device->mapBuffer(rb.staging, nvrhi::CpuAccessMode::Read);
		if (!mapped) {
			logger::info("[TreeSteady] readback name='{}' FAILED to map staging buffer", rb.name);
			rb.name.clear();
			continue;
		}

		const auto* bytes = static_cast<const uint8_t*>(mapped);
		size_t elemSize = 16;
		if (rb.kind == 0)
			elemSize = std::max<size_t>(VertexDesc(rb.vertexDescRaw).GetVertexSize(), 1);
		else if (rb.kind == 2)
			elemSize = 2;
		const uint32_t sample = static_cast<uint32_t>(rb.copyBytes / elemSize);

		if (rb.kind == 2) {
			// [remake] TreeSteady: first 6 uint16 indices (tri0 / tri1).
			std::string dump;
			const uint32_t n = std::min<uint32_t>(sample, 6u);
			for (uint32_t i = 0; i < n; i++) {
				uint16_t idx = 0;
				std::memcpy(&idx, bytes + static_cast<size_t>(i) * 2, sizeof(uint16_t));
				dump += std::format("{}i{}={} ", i < 3 ? "tri0" : "tri1", i % 3, idx);
			}
			logger::info("[TreeSteady] index name='{}' meshIndex={} copied={} {}", rb.name, rb.meshIndex, rb.copyBytes, dump);
		} else {
			uint32_t stride = 16;
			uint32_t posOffset = 0;
			if (rb.kind == 0) {
				VertexDesc desc(rb.vertexDescRaw);
				stride = desc.GetVertexSize();
				posOffset = desc.GetAttributeOffset(VertexAttribute::Position);
			}

			uint32_t zeroCount = 0;
			uint32_t nanCount = 0;
			float3 mn{ FLT_MAX, FLT_MAX, FLT_MAX };
			float3 mx{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			std::string dump;
			for (uint32_t i = 0; i < sample; i++) {
				float3 p{};
				std::memcpy(&p, bytes + static_cast<size_t>(i) * stride + posOffset, sizeof(float3));
				if (p.x == 0.0f && p.y == 0.0f && p.z == 0.0f)
					zeroCount++;
				if (!(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))) {
					nanCount++;
				} else {
					mn.x = std::min(mn.x, p.x); mn.y = std::min(mn.y, p.y); mn.z = std::min(mn.z, p.z);
					mx.x = std::max(mx.x, p.x); mx.y = std::max(mx.y, p.y); mx.z = std::max(mx.z, p.z);
				}
				if (i < 3)
					dump += std::format("{}{}=({:.2f},{:.2f},{:.2f}) ", rb.kind == 1 ? "a" : "v", i, p.x, p.y, p.z);
			}

			logger::info(
				"[TreeSteady] {} name='{}' meshIndex={} sampled={} stride={} posOffset={} zeros={} nans={} "
				"min=({:.2f},{:.2f},{:.2f}) max=({:.2f},{:.2f},{:.2f}) {}",
				rb.kind == 1 ? "anim" : "live", rb.name, rb.meshIndex, sample, stride, posOffset,
				zeroCount, nanCount, mn.x, mn.y, mn.z, mx.x, mx.y, mx.z, dump);
		}

		device->unmapBuffer(rb.staging);
		rb.staging = nullptr;
		rb.live = nullptr;
		rb.name.clear();
	}

	m_TreeDiagReadbacks.erase(
		std::remove_if(m_TreeDiagReadbacks.begin(), m_TreeDiagReadbacks.end(),
			[](const TreeDiagReadback& rb) { return rb.name.empty(); }),
		m_TreeDiagReadbacks.end());
}bool BLASCluster::Empty() const
{
	return m_Members.empty();
}

bool BLASCluster::Valid() const
{
	return m_IsValid;
}

nvrhi::rt::IAccelStruct* BLASCluster::GetBLAS() const
{
	if (m_BLASResource && m_BLASResource->m_BLAS)
		return m_BLASResource->m_BLAS.Get();
	return m_BLAS.Get();
}

void BLASCluster::UpdateDirtyFlags(const DirtyFlags& meshDirtyFlags)
{
	std::scoped_lock lock(m_DirtyMutex);
	m_DirtyFlags.set(meshDirtyFlags);
}

uint32_t BLASCluster::Update()
{
	// [remake] Empty clusters retained for GPU draining must not dereference a stale owner.
	if (m_Members.empty()) {
		m_IsValid = false;
		return 0;
	}
	const auto updateStart = std::chrono::steady_clock::now();
	const bool diag = m_Name.find("FF00133D") != std::string::npos;
	if (diag && m_DirtyFlags != DirtyFlags::None) {
		logger::warn("[BlasDiag] Update name='{}' frame={} dirty(mesh={} vis={} alpha={} vtx={} skin={} xform={}) members={} res=#{} va=0x{:X} size={}",
			m_Name.c_str(), Scene::GetSingleton()->GetSceneGraph() && Renderer::GetSingleton() ? Renderer::GetSingleton()->GetFrameIndex() : 0,
			m_DirtyFlags.any(DirtyFlags::Mesh) ? 1 : 0, m_DirtyFlags.any(DirtyFlags::Visibility) ? 1 : 0,
			m_DirtyFlags.any(DirtyFlags::Alpha) ? 1 : 0, m_DirtyFlags.any(DirtyFlags::Vertex) ? 1 : 0,
			m_DirtyFlags.any(DirtyFlags::Skin) ? 1 : 0, m_DirtyFlags.any(DirtyFlags::Transform) ? 1 : 0,
			m_Members.size(), m_BLASResource ? m_BLASResource->m_InstanceId : 0,
			(m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0,
			(m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getBufferSize() : 0);
		if (m_Members.size() > 0) {
			for (size_t mi = 0; mi < m_Members.size() && mi < 6; ++mi) {
				const auto* mm = m_Members[mi];
				if (!mm) { logger::warn("[BlasDiag]   member[{}]=null", mi); continue; }
				logger::warn("[BlasDiag]   member[{}]='{}' type={} hidden={} destroy={} entries={}",
					mi, mm->GetName().c_str(), static_cast<uint32_t>(mm->GetType()), mm->IsHidden() ? 1 : 0,
					mm->IsMarkedForDestruction() ? 1 : 0, mm->GetGeometryEntries().size());
			}
		}
	}
	UpdateTransform();
	const float transformMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - updateStart).count();
	uint32_t diagEntries = 0;
	float diagWriteMs = 0.0f;

	auto sceneGraph = Scene::GetSingleton()->GetSceneGraph();

	// Only those who affect geometry count or its flags
	if (m_DirtyFlags.any(DirtyFlags::Visibility, DirtyFlags::Mesh, DirtyFlags::Alpha)) {
		m_Flags.reset(Flags::Updatable, Flags::TwoSided, Flags::Dynamic, Flags::Water, Flags::MergedInstance);

		m_GeometryDescs.clear();
		m_GeometrySlots.clear();

		auto* meshManager = sceneGraph->GetMeshManager().get();

		for (const auto& mesh : m_Members) {
			if (!mesh || mesh->IsMarkedForDestruction() || mesh->IsHidden())
				continue;

			const auto& entries = mesh->GetGeometryEntries();
			if (entries.empty())
				continue;

			if (mesh->IsUpdatable())
				m_Flags.set(Flags::Updatable);

			if (mesh->IsMergedInstance())
				m_Flags.set(Flags::MergedInstance);

			if (mesh->IsTwoSided())
				m_Flags.set(Flags::TwoSided);

			if (mesh->GetMaterial() && mesh->GetMaterial()->GetData()->Type == MaterialBase::Type::Water)
				m_Flags.set(Flags::Water);

			const uint16_t vertexID = mesh->GetVertexID();
			const auto vertexDesc = VertexDesc(mesh->GetVertexDescRaw());
			const auto meshType = static_cast<uint16_t>(mesh->GetType());
			const auto dynamicIndex = static_cast<uint16_t>(mesh->GetDynamicIndex());
			const auto meshIndex = mesh->GetMeshIndex();
			const auto materialIndex = static_cast<uint32_t>(mesh->GetMaterial()->GetOffset());

			if (mesh->IsMergedInstance()) {
				// N geometry descs share a single mesh slot (one remap entry / TLAS span per group);
				// the per-instance transform is resolved at hit time from the instance transform pool.
				const auto& entry = entries[0];
				for (const auto& geometryEntry : entries)
					m_GeometryDescs.push_back(geometryEntry.desc);
				m_GeometrySlots.push_back(entry.geometryIndex);

				// Shading reads the native per-instance blade geometry; the BLAS geometry spans every instance.
				const auto shading = mesh->GetShadingGeometry();
				MeshData md(
					mesh->GetIndexID(0),
					vertexID,
					vertexDesc,
					static_cast<uint16_t>(shading.vertexCount),
					static_cast<uint16_t>(shading.triangleCount),
					meshType,
					dynamicIndex,
					meshIndex,
					mesh->GetMeshDataFlags(),
					shading.indexOffset,
					shading.vertexOffset,
					materialIndex,
					mesh->GetInstanceTransformBase(),
					mesh->GetInstanceCount(),
					0);

				const auto w0 = std::chrono::steady_clock::now();
				meshManager->WriteMeshData(entry.geometryIndex, md);
				diagWriteMs += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - w0).count();
				++diagEntries;
			}
			else {
				for (size_t i = 0; i < entries.size(); i++) {
					const auto& entry = entries[i];
					m_GeometryDescs.push_back(entry.desc);
					m_GeometrySlots.push_back(entry.geometryIndex);

					auto& geomTris = entry.desc.geometryData.triangles;
					MeshData md(
						mesh->GetIndexID(i),
						vertexID,
						vertexDesc,
						static_cast<uint16_t>(geomTris.vertexCount),
						static_cast<uint16_t>(geomTris.indexCount / 3),
						meshType,
						dynamicIndex,
						meshIndex,
						0,
						static_cast<uint32_t>(geomTris.indexOffset),
						static_cast<uint32_t>(geomTris.vertexOffset),
						materialIndex
					);

					const auto w0 = std::chrono::steady_clock::now();
					meshManager->WriteMeshData(entry.geometryIndex, md);
					diagWriteMs += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - w0).count();
					++diagEntries;
				}
			}
		}

		auto* blasManager = sceneGraph->GetBLASManager().get();
		if (m_GeometryDescs.empty()) {
			DeferReleaseDedicatedBLAS();  // [remake] release behind the GPU fence, not immediately
			m_BLASResource = nullptr;
			m_BLAS = nullptr;
		}
		else if (m_Flags.all(Flags::Updatable) || m_Flags.all(Flags::MergedInstance)) {
			std::vector<nvrhi::BufferHandle> bufferRefs;
			const size_t refCount = m_Flags.all(Flags::MergedInstance) ? 1 : m_GeometryDescs.size();
			bufferRefs.reserve(refCount * 4);
			for (size_t i = 0; i < refCount; ++i) {
				const auto& d = m_GeometryDescs[i];
				if (d.geometryType == nvrhi::rt::GeometryType::Triangles) {
					if (d.geometryData.triangles.vertexBuffer)
						bufferRefs.push_back(d.geometryData.triangles.vertexBuffer);

					if (d.geometryData.triangles.indexBuffer)
						bufferRefs.push_back(d.geometryData.triangles.indexBuffer);

					if (d.geometryData.triangles.ommIndexBuffer)
						bufferRefs.push_back(d.geometryData.triangles.ommIndexBuffer);

					if (d.transformBuffer)
						bufferRefs.push_back(d.transformBuffer);
				}
			}
			auto buildFlags = MakeDesc(BuildMode::Rebuild).buildFlags;
			DeferReleaseDedicatedBLAS();  // [remake] the replaced dedicated BLAS goes behind the GPU fence
			m_BLASResource = blasManager->CreateDedicatedBLAS(m_GeometryDescs, buildFlags, bufferRefs, m_Name);

			m_BLAS = m_BLASResource->m_BLAS;
		}
		else {
			// [remake] Resolve the owner through the handle (never dereference a raw refr pointer).
			RE::FormID baseFormID = 0;
			RE::NiTransform rootWorldInv;
			bool hasRootWorldInv = false;
			if (const auto ownerPtr = m_OwnerHandle.get()) {
				if (auto* base = ownerPtr->GetObjectReference())
					baseFormID = base->GetFormID();
				auto* object = ownerPtr->Get3D(false);
				if (object) {
					rootWorldInv = object->world.Invert();
					hasRootWorldInv = true;
				}
			}

			BLASKey key;
			key.baseFormID = baseFormID;
			key.buildFlags = static_cast<uint32_t>(MakeDesc(BuildMode::Rebuild).buildFlags);

			std::vector<nvrhi::BufferHandle> bufferRefs;
			std::vector<nvrhi::rt::GeometryDesc> sharedDescs;
			sharedDescs.reserve(m_GeometryDescs.size());
			
			// (owner lookup above replaced the raw-pointer dereferences)

			for (const auto& mesh : m_Members) {
				if (!mesh || mesh->IsMarkedForDestruction() || mesh->IsHidden())
					continue;

				float3x4 relTransform = Constants::kIdentityTransform;
				bool hasRelTransform = false;

				if (hasRootWorldInv) {
					relTransform = Util::Math::ComputeLocalToRoot(rootWorldInv, mesh->GetWorld());
					hasRelTransform = !Util::Math::MatrixNearEqual(relTransform, Constants::kIdentityTransform);
				}

				const auto& entries = mesh->GetGeometryEntries();
				for (const auto& entry : entries) {
					auto geomDesc = entry.desc;
					const auto& geomTris = geomDesc.geometryData.triangles;

					if (geomTris.vertexBuffer)
						bufferRefs.push_back(geomTris.vertexBuffer);
					if (geomTris.indexBuffer)
						bufferRefs.push_back(geomTris.indexBuffer);
					if (geomTris.ommIndexBuffer)
						bufferRefs.push_back(geomTris.ommIndexBuffer);

					// The shared transform buffer slot is assigned by BLASManager, and only when this
					// key misses the cache; the relative transform itself travels in the key.
					geomDesc.transformBuffer = nullptr;
					geomDesc.transformBufferOffset = 0;
					geomDesc.useTransform = hasRelTransform;

					sharedDescs.push_back(geomDesc);

					BLASGeometryKey geomKey;
					geomKey.nativeIndexBuffer = GetNativeBufferPointer(geomTris.indexBuffer);
					geomKey.indexOffset = geomTris.indexOffset;
					geomKey.indexCount = geomTris.indexCount;
					geomKey.nativeVertexBuffer = GetNativeBufferPointer(geomTris.vertexBuffer);
					geomKey.vertexOffset = geomTris.vertexOffset;
					geomKey.vertexCount = geomTris.vertexCount;
					geomKey.vertexStride = geomTris.vertexStride;
					geomKey.geometryFlags = static_cast<uint32_t>(geomDesc.flags);
					geomKey.hasRelativeTransform = hasRelTransform;
					geomKey.relativeTransform = hasRelTransform ? relTransform : Constants::kIdentityTransform;
					geomKey.ommHash = mesh->GetOmmHash();

					key.geometries.push_back(geomKey);
				}
			}

			key.ComputeHash();

			const uint64_t diagOldInst = m_BLASResource ? m_BLASResource->m_InstanceId : 0;
			const uint64_t diagOldVA = (m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0;
			const uint64_t diagOldSize = (m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getBufferSize() : 0;
			const bool diagOldShared = m_BLASResource && m_BLASResource->m_IsShared;
			auto buildFlags = MakeDesc(BuildMode::Rebuild).buildFlags;
			// [remake] Replacing a dedicated (updatable/skinned) BLAS with a shared one must retire the
			// old handle behind the GPU fence: in-flight TLAS slots can still reference its VA.
			DeferReleaseDedicatedBLAS();
			m_BLASResource = blasManager->GetOrCreateSharedBLAS(key, sharedDescs, buildFlags, bufferRefs, m_Name);
			if (diag) {
				logger::warn("[BlasDiag] shared LOOKUP name='{}' key=0x{:X} baseForm={:08X} keyGeoms={} sharedDescs={} oldRes=#{} oldShared={} oldVA=0x{:X} oldSize={} newRes=#{} newVA=0x{:X} newSize={} sameRes={}",
					m_Name.c_str(), key.hash, key.baseFormID, key.geometries.size(), sharedDescs.size(),
					diagOldInst, diagOldShared ? 1 : 0, diagOldVA, diagOldSize, m_BLASResource ? m_BLASResource->m_InstanceId : 0,
					(m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0,
					(m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getBufferSize() : 0,
					diagOldInst == (m_BLASResource ? m_BLASResource->m_InstanceId : 0) ? 1 : 0);
				for (size_t i = 0; i < key.geometries.size(); ++i) {
					const auto& g = key.geometries[i];
					logger::warn("[BlasDiag]   keyGeom[{}] idxBuf={} idxCount={} vtxBuf={} vtxCount={} stride={} flags=0x{:X} rel={} omm=0x{:X}",
						i, g.nativeIndexBuffer, g.indexCount, g.nativeVertexBuffer, g.vertexCount, g.vertexStride,
						g.geometryFlags, g.hasRelativeTransform ? 1 : 0, g.ommHash);
				}
			}

			m_BLAS = m_BLASResource->m_BLAS;
			m_GeometryDescs = m_BLASResource->m_GeometryDescs;
		}
	}
	else if (m_DirtyFlags.any(DirtyFlags::Transform) && m_BLASResource && m_BLASResource->m_IsShared) {
		PromoteToDynamic(sceneGraph);
	}

	const uint32_t meshCount = static_cast<uint32_t>(m_GeometrySlots.size());

	// [remake] TreeDiag stage 3: does the pine crown (:1) / trunk (:0) reach the BLAS, and
	// therefore the TLAS instance, with a non-zero triangle count?
	if (g_treeDiagEnabled.load(std::memory_order_relaxed) && g_treeDiagTlas.load(std::memory_order_relaxed) < 24) {
		for (auto* mesh : m_Members) {
			if (!mesh || mesh->IsMarkedForDestruction() || !IsTreePineDiagName(mesh->GetName().c_str()) || mesh->IsHidden())
				continue;

			if (g_treeDiagTlas.fetch_add(1, std::memory_order_relaxed) >= 24)
				break;

			uint32_t tris = 0;
			uint32_t geoms = 0;
			for (const auto& entry : mesh->GetGeometryEntries()) {
				++geoms;
				tris += entry.desc.geometryData.triangles.indexCount / 3u;
			}

			auto* sm = mesh->AsSkinnedMesh();
			logger::info(
				"[TreeDiag] blas name='{}' meshIndex={} clusterGeoms={} numGeometry={} entries={} "
				"triangles={} valid={} liveBuf={} animBuf={} vertexDesc=0x{:016X}",
				mesh->GetName(), mesh->GetMeshIndex(), m_GeometryDescs.size(), meshCount, geoms,
				tris, meshCount > 0 ? 1 : 0,
				sm && sm->GetLiveVertexBuffer() ? 1 : 0,
				sm && sm->HasAnimatedPositions() ? 1 : 0,
				mesh->GetVertexDescRaw());

					}
	}

	{
		const float updateMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - updateStart).count();
		if (updateMs >= 20.0f) {
			logger::warn("[Perf] Cluster::Update slow name='{}' total={:.1f} ms transform={:.2f} write={:.2f} members={} entries={}",
				m_Name.c_str(), updateMs, transformMs, diagWriteMs, m_Members.size(), diagEntries);
		}
	}

	m_IsValid = meshCount > 0;
	if (m_IsValid) {
		// Hardware RT BVH already culls rays that miss a BLAS AABB; software sphere-frustum
		// tagging against Skyrim's NiAVObject::worldBound falsely hides chandeliers and
		// overhead fixtures on ultrawide while rasterized flame effects stay visible.
		m_Flags.reset(Flags::FrustumCulled);
	}

	return meshCount;
}

bool BLASCluster::HasPublishableBlas() const
{
	auto* blas = GetBLAS();
	return blas && blas->getDeviceAddress() != 0;
}

bool BLASCluster::HasFiniteTransform() const
{
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 4; ++c)
			if (!std::isfinite(m_Transform.m[r][c]))
				return false;
	return true;
}

void BLASCluster::AppendInstanceDescs(eastl::vector<nvrhi::rt::InstanceDesc>& outDescs) const
{
	// [remake] Single publish filter: never publish an empty or address-less BLAS to the D3D12 TLAS.
	// SceneGraph gates the matching instance count on the same predicate (Valid + BLAS address).
	if (m_Members.empty() || !Valid())
		return;
	auto* blas = GetBLAS();
	if (!blas || blas->getDeviceAddress() == 0)
		return;
	if (!HasFiniteTransform()) {
		static auto s_lastLog = std::chrono::steady_clock::time_point{};
		const auto now = std::chrono::steady_clock::now();
		if (now - s_lastLog >= std::chrono::seconds(1)) {
			s_lastLog = now;
			logger::error("[BLAS] non-finite instance transform, cluster '{}' not published", m_Name.c_str());
		}
		return;
	}
	if (m_Name.find("FF00133D") != std::string::npos) {
		const uint64_t va = blas->getDeviceAddress();
		static uint64_t s_lastDiagVA = 0;
		static uint64_t s_lastDiagFrame = 0;
		const uint64_t frame = Renderer::GetSingleton() ? Renderer::GetSingleton()->GetFrameIndex() : 0;
		if (va != s_lastDiagVA || frame != s_lastDiagFrame) {
			logger::warn("[BlasDiag] TLAS APPEND name='{}' frame={} instanceIndex={} blasVA=0x{:X} res=#{} sameAsPrev={} fence={}",
				m_Name.c_str(), frame, m_InstanceIndex, va, m_BLASResource ? m_BLASResource->m_InstanceId : 0,
				va == s_lastDiagVA ? 1 : 0,
				Renderer::GetSingleton() ? Renderer::GetSingleton()->GetLastSubmittedFence() : 0);
			s_lastDiagVA = va;
			s_lastDiagFrame = frame;
		}
	}
	// [remake] Diagnostics: remember the last frame this BLAS was published into a TLAS instance.
	if (m_BLASResource && Renderer::GetSingleton())
		m_BLASResource->m_LastTlasFrame = Renderer::GetSingleton()->GetFrameIndex();
	outDescs.push_back(MakeInstanceDesc());
}

void BLASCluster::WriteInstanceData(uint32_t firstMesh, uint32_t meshCount, InstanceData* outInstances, float4* outBounds) const
{
	InstanceData& instanceData = outInstances[0];
	instanceData.Transform = m_Transform;
	instanceData.PrevTransform = m_PrevTransform;
	instanceData.LightData = {};
	instanceData.FirstGeometryID = firstMesh;
	instanceData.NumGeometry = meshCount;
	instanceData.Alpha = 1.0f;

	const float3 center = Util::Math::Float3(m_WorldBound.center);
	outBounds[0] = float4(center.x, center.y, center.z, Util::Adapter::GetNiBoundRadius(m_WorldBound));
}

nvrhi::rt::AccelStructDesc BLASCluster::MakeDesc(BuildMode mode) const
{
	auto blasDesc = nvrhi::rt::AccelStructDesc()
		.setIsTopLevel(false)
		.setDebugName(m_Name.c_str());

	// Updatable/dynamic clusters favour fast builds (frequent refits) unless forced to fast trace;
	// static clusters always favour fast traversal. Refits must reuse the original build flags, which holds
	// since both are derived from the cluster flags here.
	if (m_Flags.any(Flags::Updatable, Flags::Dynamic)) {
		blasDesc.buildFlags = Constants::BLAS_FORCE_FAST_TRACE
			? nvrhi::rt::AccelStructBuildFlags::PreferFastTrace
			: nvrhi::rt::AccelStructBuildFlags::PreferFastBuild;
		blasDesc.buildFlags |= (mode == BuildMode::Update
			? nvrhi::rt::AccelStructBuildFlags::PerformUpdate
			: nvrhi::rt::AccelStructBuildFlags::AllowUpdate);
	} else {
		blasDesc.buildFlags = nvrhi::rt::AccelStructBuildFlags::PreferFastTrace;
	}

	return blasDesc;
}

void BLASCluster::PromoteToDynamic(SceneGraph* sceneGraph)
{
	m_Flags.set(Flags::Updatable, Flags::Dynamic);

	m_GeometryDescs.clear();
	std::vector<nvrhi::BufferHandle> bufferRefs;

	for (const auto& mesh : m_Members) {
		if (mesh->IsHidden())
			continue;

		for (const auto& entry : mesh->GetGeometryEntries()) {
			m_GeometryDescs.push_back(entry.desc);

			if (entry.desc.transformBuffer)
				bufferRefs.push_back(entry.desc.transformBuffer);

			if (entry.desc.geometryType == nvrhi::rt::GeometryType::Triangles) {
				const auto& tris = entry.desc.geometryData.triangles;
				if (tris.vertexBuffer)
					bufferRefs.push_back(tris.vertexBuffer);
				if (tris.indexBuffer)
					bufferRefs.push_back(tris.indexBuffer);
				if (tris.ommIndexBuffer)
					bufferRefs.push_back(tris.ommIndexBuffer);
			}
		}
	}

	auto* blasManager = sceneGraph->GetBLASManager().get();
	auto buildFlags = MakeDesc(BuildMode::Rebuild).buildFlags;

	const bool diag = m_Name.find("FF00133D") != std::string::npos;
	const uint64_t diagOldInst = m_BLASResource ? m_BLASResource->m_InstanceId : 0;
	const uint64_t diagOldVA = (m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0;
	DeferReleaseDedicatedBLAS();  // [remake] release the replaced dedicated BLAS behind the GPU fence
	m_BLASResource = blasManager->CreateDedicatedBLAS(m_GeometryDescs, buildFlags, bufferRefs, m_Name);
	if (diag) {
		logger::warn("[BlasDiag] PromoteToDynamic name='{}' oldRes=#{} oldVA=0x{:X} newRes=#{} geoms={}",
			m_Name.c_str(), diagOldInst, diagOldVA, m_BLASResource ? m_BLASResource->m_InstanceId : 0, m_GeometryDescs.size());
	}

	m_BLAS = m_BLASResource->m_BLAS;
	m_UpdateCount = 0;
}

bool BLASCluster::NeedsFullBlasRebuild() const
{
	if (m_DirtyFlags == DirtyFlags::None || m_GeometryDescs.empty() || !m_BLASResource)
		return false;

	// Mirrors the early bail-out in BuildUpdate: a mesh already served by the ClusterManager
	// BLAS does not rebuild the regular BLAS.
	if (GetClusterBlasAddress() != 0 && m_BLASResource->IsValid() &&
		m_BLASResource->m_BLAS && m_BLASResource->m_BLAS->getDeviceAddress() != 0)
		return false;

	const bool firstBuild = (m_LastBuildFrame == Constants::INVALID_FRAME_INDEX);
	const bool hasMesh = m_DirtyFlags.any(DirtyFlags::Mesh);
	const bool hasVisibility = m_DirtyFlags.any(DirtyFlags::Visibility);
	const bool hasAlpha = m_DirtyFlags.any(DirtyFlags::Alpha);
	const bool isOrphan = !m_HasOwner;
	const bool isSharedAndBuilt = m_BLASResource->m_IsShared && m_BLASResource->IsValid() && !m_BLASResource->m_IsDirty;

	if (!isSharedAndBuilt) {
		if (firstBuild || !GetBLAS() || hasMesh || hasAlpha || (!isOrphan && hasVisibility))
			return true;
	} else if (!GetBLAS() || hasAlpha) {
		return true;
	}
	return false;
}

BLASCluster::BuildMode BLASCluster::DetermineBuildMode(SceneGraph* sceneGraph, uint64_t frameIndex)
{
	const bool firstBuild = (m_LastBuildFrame == Constants::INVALID_FRAME_INDEX);
	const bool hasMesh = m_DirtyFlags.any(DirtyFlags::Mesh);
	const bool hasVisibility = m_DirtyFlags.any(DirtyFlags::Visibility);
	const bool hasAlpha = m_DirtyFlags.any(DirtyFlags::Alpha);
	const bool hasUpdate = m_DirtyFlags.any(DirtyFlags::Vertex, DirtyFlags::Skin, DirtyFlags::Transform);
	const bool isOrphan = !m_HasOwner;

	const bool isSharedAndBuilt = m_BLASResource && m_BLASResource->m_IsShared && m_BLASResource->IsValid() && !m_BLASResource->m_IsDirty;

	if (!isSharedAndBuilt) {
		if (firstBuild || !GetBLAS() || hasMesh || hasAlpha || (!isOrphan && hasVisibility))
			return BuildMode::Rebuild;
	} else if (!GetBLAS() || hasAlpha) {
		return BuildMode::Rebuild;
	}

	if (hasUpdate) {
		if (m_Flags.any(Flags::Updatable, Flags::Dynamic)) {
			if (m_UpdateCount >= Constants::MAX_BLAS_UPDATES_BEFORE_MAINTENANCE &&
				sceneGraph->TryMaintenanceRebuild(frameIndex))
				return BuildMode::Rebuild;

			return BuildMode::Update;
		}

		return BuildMode::Skip;
	}

	return BuildMode::Skip;
}

nvrhi::rt::InstanceDesc BLASCluster::MakeInstanceDesc() const
{
	uint8_t instanceMask = m_Flags.all(Flags::Water) ? InstanceMask::Water : InstanceMask::Default;
	if (m_Flags.all(Flags::FrustumCulled))
		instanceMask |= InstanceMask::FrustumCulled;

	for (const auto* member : m_Members) {
		if (member && (member->GetType() == BaseMesh::Type::MergedInstance || member->GetType() == BaseMesh::Type::TreeAnim)) {
			instanceMask = InstanceMask::Foliage;
			break;
		}
	}

	if (!m_HasOwner && !m_Members.empty() && Scene::GetSingleton()->GetSceneGraph()->IsWindowCopy(m_Members.front()->GetTriShape()))
		instanceMask = InstanceMask::WindowCopy;

	auto instanceDesc = nvrhi::rt::InstanceDesc()
		.setInstanceID(m_InstanceIndex)
		.setInstanceMask(instanceMask)
		.setTransform(m_Transform.f)
		.setFlags(m_Flags.all(Flags::TwoSided) ? nvrhi::rt::InstanceFlags::TriangleCullDisable : nvrhi::rt::InstanceFlags::None)
		.setBLAS(GetBLAS());

	return instanceDesc;
}

uint64_t BLASCluster::GetClusterBlasAddress() const
{
	auto* cm = ClusterManager::GetSingleton();
	if (!cm->IsSupported() || !cm->IsEnabled() || m_Members.size() != 1)
		return 0;
	const auto* mesh = m_Members.front();
	// [remake][G3.2] Merged grass groups are excluded again: their wind positions are refitted through the
	// regular BLAS path (~0.6 ms) instead of rebuilding clusters every frame.
	if (!mesh || mesh->GetType() != BaseMesh::Type::Default)
		return 0;
	return cm->GetClusterBlasAddress(mesh->GetMeshIndex());
}

bool BLASCluster::BuildUpdate(SceneGraph* sceneGraph, bool allowDefer)
{
	auto* renderer = Renderer::GetSingleton();
	const auto frameIndex = renderer->GetFrameIndex();

	if (frameIndex == m_LastBuildFrame) {
		return true;
	}

	const auto buildMode = DetermineBuildMode(sceneGraph, frameIndex);
	if (buildMode == BuildMode::Skip) {
		if (m_BLASResource && m_BLASResource->IsValid()) {
			m_BLAS = m_BLASResource->m_BLAS;
		}
		m_DirtyFlags.reset();
		m_LastBuildFrame = frameIndex;
		return true;
	}

	// [remake] Per-frame BLAS Rebuild budget: deferred rebuilds (static AND dynamic) keep their
	// dirty flags so the next frame retries; they are not published to the TLAS until their BLAS
	// is actually built. Refits (Update) are never deferred.
	if (buildMode == BuildMode::Rebuild && !allowDefer)
		return false;

	const auto buildStart = std::chrono::steady_clock::now();
	float sharedLookupMs = 0.0f;
	float buildResourceMs = 0.0f;

	// [remake][G3.1] A mesh that already owns a dynamic Cluster BLAS must not rebuild the regular one:
	// ClusterManager rebuilds CLAS + Cluster BLAS every frame the geometry changed. However, the
	// regular BLAS must still exist and be valid: SceneGraph counts this cluster's instance before
	// this point and TopLevelAS requires a non-null, address-bearing BLAS to publish it, otherwise
	// instanced geometry silently desyncs from the TLAS instance count.
	if (GetClusterBlasAddress() != 0 && m_BLASResource && m_BLASResource->IsValid() &&
		m_BLASResource->m_BLAS && m_BLASResource->m_BLAS->getDeviceAddress() != 0) {
		m_BLAS = m_BLASResource->m_BLAS;
		m_DirtyFlags.reset();
		m_LastBuildFrame = frameIndex;
		return true;
	}

	if (buildMode == BuildMode::Rebuild)
		m_UpdateCount = 0;
	else
		m_UpdateCount++;

	if (m_GeometryDescs.empty() || !m_BLASResource) {
		m_BLAS = nullptr;
		m_LastBuildFrame = frameIndex;
		m_DirtyFlags.reset();
		return true;
	}

	// [remake] Validate geometry descriptors before submitting a DXR BLAS build: null buffers,
	// zero counts or out-of-range offsets produce degenerate BLAS data and can hang the GPU.
	{
		bool valid = true;
		const char* reason = "";
		for (size_t gi = 0; gi < m_GeometryDescs.size() && valid; ++gi) {
			const auto& gd = m_GeometryDescs[gi];
			if (gd.geometryType != nvrhi::rt::GeometryType::Triangles)
				continue;
			const auto& tris = gd.geometryData.triangles;
			if (!tris.vertexBuffer) { valid = false; reason = "null vertexBuffer"; break; }
			if (!tris.indexBuffer) { valid = false; reason = "null indexBuffer"; break; }
			if (tris.vertexCount == 0) { valid = false; reason = "zero vertexCount"; break; }
			if (tris.indexCount == 0) { valid = false; reason = "zero indexCount"; break; }
			uint64_t indexElemSize = 0;
			if (tris.indexFormat == nvrhi::Format::R16_UINT)
				indexElemSize = 2;
			else if (tris.indexFormat == nvrhi::Format::R32_UINT)
				indexElemSize = 4;
			else { valid = false; reason = "unsupported indexFormat"; break; }
			const uint64_t ibBytes = tris.indexBuffer->getDesc().byteSize;
			if (tris.indexOffset + static_cast<uint64_t>(tris.indexCount) * indexElemSize > ibBytes) {
				valid = false; reason = "index range exceeds buffer"; break;
			}
			if (tris.vertexStride > 0) {
				const uint64_t vbBytes = tris.vertexBuffer->getDesc().byteSize;
				if (tris.vertexOffset + static_cast<uint64_t>(tris.vertexStride) * tris.vertexCount > vbBytes) {
					valid = false; reason = "vertex range exceeds buffer"; break;
				}
			}
		}
		if (!valid) {
			static auto s_lastInvalidLog = std::chrono::steady_clock::time_point{};
			const auto now = std::chrono::steady_clock::now();
			if (now - s_lastInvalidLog >= std::chrono::seconds(1)) {
				s_lastInvalidLog = now;
				logger::error("[BLAS] invalid geometry in cluster '{}': {} - build skipped", m_Name.c_str(), reason);
			}
			m_DirtyFlags.reset();
			m_LastBuildFrame = frameIndex;
			return true;
		}
	}

	auto* blasManager = sceneGraph->GetBLASManager().get();
	const auto buildResStart = std::chrono::steady_clock::now();
	const uint64_t diagPreVA = (m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0;
	blasManager->BuildResource(m_BLASResource, buildMode == BuildMode::Rebuild);
	buildResourceMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - buildResStart).count();
	if (m_Name.find("FF00133D") != std::string::npos) {
		uint64_t diagTris = 0;
		for (const auto& gd : m_GeometryDescs) {
			if (gd.geometryType == nvrhi::rt::GeometryType::Triangles)
				diagTris += gd.geometryData.triangles.indexCount / 3u;
		}
		logger::warn("[BlasDiag] BuildUpdate name='{}' frame={} mode={} res=#{} shared={} preVA=0x{:X} postVA=0x{:X} size={} geoms={} tris={} ms={:.1f}",
			m_Name.c_str(), frameIndex, buildMode == BuildMode::Rebuild ? "Rebuild" : "Update",
			m_BLASResource ? m_BLASResource->m_InstanceId : 0, (m_BLASResource && m_BLASResource->m_IsShared) ? 1 : 0,
			diagPreVA, (m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getDeviceAddress() : 0,
			(m_BLASResource && m_BLASResource->m_BLAS) ? m_BLASResource->m_BLAS->getBufferSize() : 0,
			m_GeometryDescs.size(), diagTris, buildResourceMs);
	}
	m_BLAS = m_BLASResource->m_BLAS;

	m_DirtyFlags.reset();
	m_LastBuildFrame = frameIndex;
	{
		const float totalMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - buildStart).count();
		if (totalMs >= 20.0f) {
			uint64_t tris = 0, ommGeoms = 0, idxCount = 0, vtxCount = 0;
			for (const auto& gd : m_GeometryDescs) {
				if (gd.geometryType != nvrhi::rt::GeometryType::Triangles)
					continue;
				const auto& t = gd.geometryData.triangles;
				tris += t.indexCount / 3u;
				idxCount += t.indexCount;
				vtxCount += t.vertexCount;
				if (t.opacityMicromap || t.ommIndexBuffer)
					++ommGeoms;
			}
			const char* firstMember = "<none>";
			uint32_t firstType = 0xFFFFFFFFu;
			if (!m_Members.empty() && m_Members.front()) {
				firstMember = m_Members.front()->GetName().c_str();
				firstType = static_cast<uint32_t>(m_Members.front()->GetType());
			}
			logger::warn("[Perf] BuildUpdate slow name='{}' total={:.1f} ms lookup={:.1f} buildResource={:.1f} mode={} geoms={} tris={} idx={} vtx={} ommGeoms={} shared={} members={} member0='{}' type0={} orphan={}",
				m_Name.c_str(), totalMs, sharedLookupMs, buildResourceMs, buildMode == BuildMode::Rebuild ? "Rebuild" : "Update",
				m_GeometryDescs.size(), tris, idxCount, vtxCount, ommGeoms,
				(m_BLASResource && m_BLASResource->m_IsShared) ? 1 : 0,
				m_Members.size(), firstMember, firstType, m_HasOwner ? 0 : 1);
		}
	}
	return true;
}
