#include "Core/ClusterManager.h"
#include "Renderer.h"
#include "Utils/GpuVaTrace.h"
#include "Utils/AftermathCrashDump.h"

#include <meshoptimizer.h>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

ClusterManager* ClusterManager::GetSingleton()
{
	static ClusterManager instance;
	return &instance;
}

void ClusterManager::Initialize()
{
	if (m_Initialized)
		return;
	m_Initialized = true;

	auto* renderer = Renderer::GetSingleton();
	if (!renderer || !renderer->GetDevice())
		return;

	nvrhi::RayTracingClustersFeatureInfo info{};
	const bool supported = renderer->GetDevice()->queryFeatureSupport(
		nvrhi::Feature::RayTracingClusters, &info, sizeof(info));
	m_Supported = supported && (info.api == nvrhi::ClusterApi::Nv);

	auto createTriBuf = [&](uint64_t byteSize, const char* name) {
		nvrhi::BufferDesc d{};
		d.byteSize = byteSize;
		d.structStride = sizeof(uint32_t);
		d.isAccelStructBuildInput = false;
		d.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource);
		d.debugName = name;
		return renderer->GetDevice()->createBuffer(d);
	};
	m_ClusterTriOffsetsBuf = createTriBuf(sizeof(uint32_t) * 16, "RTXMG ClusterTriOffsets");
	m_ClusterTriMapBuf = createTriBuf(sizeof(uint32_t) * 16, "RTXMG ClusterTriMap");
	m_TriMapVersion = 1;

	logger::info("[RTXMG] RayTracingClusters supported={} api={} (meshoptimizer linked)",
		m_Supported ? 1 : 0, static_cast<int>(info.api));
}

void ClusterManager::Shutdown()
{
	std::scoped_lock lock(m_QueueMutex);
	m_StagingVertices.clear();
	m_StagingIndices.clear();
	m_StagingTriMap.clear();
	m_PendingClusters.clear();
	m_PendingBlas.clear();
	m_CpuTriOffsets.clear();
	m_CpuTriMap.clear();
	m_DagNodes.clear();
	m_ClusterHeaders.clear();
	m_MeshDagIndex.clear();
	m_MeshHeaderBase.clear();
	m_ClusterTriOffsetsBuf = nullptr;
	m_ClusterTriMapBuf = nullptr;
	m_InFlight.clear();
	m_CompletedStorage.clear();

	std::unique_lock mapLock(m_MapMutex);
	m_ClusterBlasMap.clear();
}

void ClusterManager::QueueStaticMesh(
	uint32_t meshID,
	const uint8_t* vertexData,
	uint32_t vertexCount,
	uint32_t vertexStride,
	nvrhi::Format posFormat,
	uint32_t posOffset,
	const uint16_t* indexData,
	uint32_t triangleCount,
	bool isOpaque)
{
	if (!m_Supported || !IsEnabled() || !vertexData || !indexData || vertexCount < 3 || triangleCount == 0)
		return;

	const uint32_t minPosBytes = (posFormat == nvrhi::Format::RGB32_FLOAT || posFormat == nvrhi::Format::RGBA32_FLOAT) ? 12u : 6u;
	if (vertexStride < posOffset + minPosBytes) {
		logger::warn("[RTXMG] meshID={} invalid stride={} posOffset={} fmt={}",
			meshID, vertexStride, posOffset, static_cast<int>(posFormat));
		return;
	}

	const uint32_t indexCount = triangleCount * 3;
	for (uint32_t i = 0; i < indexCount; ++i) {
		if (indexData[i] >= vertexCount) {
			logger::warn("[RTXMG] meshID={} out-of-bounds index {} >= vertexCount {}", meshID, indexData[i], vertexCount);
			return;
		}
	}

	std::vector<float3> positions(vertexCount);
	for (uint32_t i = 0; i < vertexCount; ++i) {
		const uint8_t* src = vertexData + static_cast<size_t>(i) * vertexStride + posOffset;
		if (posFormat == nvrhi::Format::RGB32_FLOAT || posFormat == nvrhi::Format::RGBA32_FLOAT) {
			std::memcpy(&positions[i], src, sizeof(float3));
		} else {
			uint16_t h[3]{};
			std::memcpy(h, src, sizeof(h));
			positions[i] = float3(
				DirectX::PackedVector::XMConvertHalfToFloat(h[0]),
				DirectX::PackedVector::XMConvertHalfToFloat(h[1]),
				DirectX::PackedVector::XMConvertHalfToFloat(h[2]));
		}
		if (!std::isfinite(positions[i].x) || !std::isfinite(positions[i].y) || !std::isfinite(positions[i].z) ||
			std::fabs(positions[i].x) > 1e7f || std::fabs(positions[i].y) > 1e7f || std::fabs(positions[i].z) > 1e7f) {
			logger::warn("[RTXMG] meshID={} non-finite/huge vertex {} ({}, {}, {})",
				meshID, i, positions[i].x, positions[i].y, positions[i].z);
			return;
		}
	}

	uint32_t degenCount = 0;
	for (uint32_t t = 0; t < triangleCount; ++t) {
		const float3& p0 = positions[indexData[t * 3 + 0]];
		const float3& p1 = positions[indexData[t * 3 + 1]];
		const float3& p2 = positions[indexData[t * 3 + 2]];
		const float3 e1 = float3(p1.x - p0.x, p1.y - p0.y, p1.z - p0.z);
		const float3 e2 = float3(p2.x - p0.x, p2.y - p0.y, p2.z - p0.z);
		const float cx = e1.y * e2.z - e1.z * e2.y;
		const float cy = e1.z * e2.x - e1.x * e2.z;
		const float cz = e1.x * e2.y - e1.y * e2.x;
		if (cx * cx + cy * cy + cz * cz <= 1e-12f) {
			++degenCount;
		}
	}
	if (degenCount == triangleCount) {
		logger::warn("[RTXMG] meshID={} all {} triangles degenerate, skipping", meshID, triangleCount);
		return;
	}

	constexpr size_t kMaxVerts = 256;
	constexpr size_t kMaxTris = 256;
	const size_t maxMeshlets = meshopt_buildMeshletsBound(indexCount, kMaxVerts, kMaxTris);
	std::vector<meshopt_Meshlet> meshlets(maxMeshlets);
	std::vector<unsigned int> meshletVertices(indexCount);
	std::vector<unsigned char> meshletTriangles(indexCount);

	const size_t meshletCount = meshopt_buildMeshlets(
		meshlets.data(),
		meshletVertices.data(),
		meshletTriangles.data(),
		indexData,
		indexCount,
		&positions[0].x,
		vertexCount,
		sizeof(float3),
		kMaxVerts,
		kMaxTris,
		0.0f);

	if (meshletCount == 0)
		return;

	auto packTriKey = [](uint16_t a, uint16_t b, uint16_t c) -> uint64_t {
		if (a > b) std::swap(a, b);
		if (b > c) std::swap(b, c);
		if (a > b) std::swap(a, b);
		return (static_cast<uint64_t>(a) << 32) | (static_cast<uint64_t>(b) << 16) | static_cast<uint64_t>(c);
	};

	ankerl::unordered_dense::map<uint64_t, uint32_t> triLookup;
	triLookup.reserve(triangleCount);
	for (uint32_t t = 0; t < triangleCount; ++t) {
		triLookup.emplace(packTriKey(indexData[t * 3 + 0], indexData[t * 3 + 1], indexData[t * 3 + 2]), t);
	}

	// [remake][E3] Real per-meshlet bounds (meshopt) + root DAG node, collected lock-free
	// here and committed under m_QueueMutex together with the staging buffers below.
	std::vector<MeshletClusterHeaderData> newHeaders;
	newHeaders.reserve(meshletCount);
	const meshopt_Bounds meshBounds = meshopt_computeSphereBounds(&positions[0].x, vertexCount, sizeof(float3), nullptr, 0);

	std::scoped_lock lock(m_QueueMutex);
	const uint32_t firstCluster = static_cast<uint32_t>(m_PendingClusters.size());

	for (size_t m = 0; m < meshletCount; ++m) {
		const auto& ml = meshlets[m];
		if (ml.vertex_count == 0 || ml.triangle_count == 0)
			continue;

		const uint32_t vOffset = static_cast<uint32_t>(m_StagingVertices.size());
		m_StagingVertices.resize(vOffset + ml.vertex_count);
		for (uint32_t v = 0; v < ml.vertex_count; ++v) {
			m_StagingVertices[vOffset + v] = positions[meshletVertices[ml.vertex_offset + v]];
		}

		// Align index data to 4 bytes for clean GPU buffer addressing.
		while (m_StagingIndices.size() & 3u)
			m_StagingIndices.push_back(0);
		const uint32_t iOffset = static_cast<uint32_t>(m_StagingIndices.size());
		const uint32_t triBytes = ml.triangle_count * 3;
		m_StagingIndices.resize(iOffset + triBytes);
		std::memcpy(m_StagingIndices.data() + iOffset, meshletTriangles.data() + ml.triangle_offset, triBytes);

		const uint32_t triMapOffset = static_cast<uint32_t>(m_StagingTriMap.size());
		m_StagingTriMap.reserve(triMapOffset + ml.triangle_count);
		for (uint32_t t = 0; t < ml.triangle_count; ++t) {
			const uint8_t li0 = meshletTriangles[ml.triangle_offset + t * 3 + 0];
			const uint8_t li1 = meshletTriangles[ml.triangle_offset + t * 3 + 1];
			const uint8_t li2 = meshletTriangles[ml.triangle_offset + t * 3 + 2];
			const uint16_t ov0 = static_cast<uint16_t>(meshletVertices[ml.vertex_offset + li0]);
			const uint16_t ov1 = static_cast<uint16_t>(meshletVertices[ml.vertex_offset + li1]);
			const uint16_t ov2 = static_cast<uint16_t>(meshletVertices[ml.vertex_offset + li2]);
			auto it = triLookup.find(packTriKey(ov0, ov1, ov2));
			m_StagingTriMap.push_back(it != triLookup.end() ? it->second : 0u);
		}

		m_PendingClusters.push_back({
			vOffset,
			iOffset,
			triMapOffset,
			ml.vertex_count,
			ml.triangle_count,
			meshID,
			isOpaque
		});

		// [remake][E3] Real meshlet bounds from meshoptimizer (positions are the full mesh,
		// meshlet_vertices/triangles address the original arrays).
		const meshopt_Bounds bounds = meshopt_computeMeshletBounds(
			meshletVertices.data() + ml.vertex_offset,
			meshletTriangles.data() + ml.triangle_offset,
			ml.triangle_count,
			&positions[0].x,
			vertexCount,
			sizeof(float3));
		MeshletClusterHeaderData header{};
		header.BoundingSphere = float4(bounds.center[0], bounds.center[1], bounds.center[2], bounds.radius);
		header.NormalCone = float4(bounds.cone_axis[0], bounds.cone_axis[1], bounds.cone_axis[2], bounds.cone_cutoff);
		header.VertexOffset = vOffset;
		header.IndexOffset = iOffset;
		header.VertexCount = ml.vertex_count;
		header.TriangleCount = ml.triangle_count;
		header.ScreenError = bounds.radius * 0.01f;
		header.MaterialOffset = 0;
		header.ResidencyFlags = 0;
		header.Pad0 = 0;
		newHeaders.push_back(header);

	}

	const uint32_t addedClusters = static_cast<uint32_t>(m_PendingClusters.size()) - firstCluster;
	uint32_t sumTris = 0;
	for (uint32_t c = firstCluster; c < m_PendingClusters.size(); ++c) {
		sumTris += m_PendingClusters[c].triangleCount;
	}
	if (sumTris != triangleCount) {
		logger::warn("[RTXMG] meshID={} tri mismatch: input={} clustered={}", meshID, triangleCount, sumTris);
	}
	// [remake][E3] Commit headers + root DAG node for this mesh (re-registration of the
	// same meshID replaces its previous range; old entries are tombstoned by count only,
	// the vectors are append-only within a session and cleared on Shutdown).
	{
		const uint32_t headerBase = static_cast<uint32_t>(m_ClusterHeaders.size());
		m_ClusterHeaders.insert(m_ClusterHeaders.end(), newHeaders.begin(), newHeaders.end());
		DAGNodeData root{};
		root.BoundingSphere = float4(meshBounds.center[0], meshBounds.center[1], meshBounds.center[2], meshBounds.radius);
		root.MaxChildError = meshBounds.radius * 0.01f;
		root.ParentError = 0.0f;
		root.FirstCluster = firstCluster;
		root.ClusterCount = addedClusters;
		root.FirstChild = 0;
		root.ChildCount = 0;
		root.VoxelShortcutOffset = 0xFFFFFFFFu;
		root.HLODProxyOffset = 0xFFFFFFFFu;
		const uint32_t dagIndex = static_cast<uint32_t>(m_DagNodes.size());
		m_DagNodes.push_back(root);
		m_MeshDagIndex[meshID] = dagIndex;
		m_MeshHeaderBase[meshID] = headerBase;
		(void)headerBase;
	}

	if (addedClusters > 0) {
		++m_MeshGenerations[meshID];
		m_PendingBlas.push_back({
			meshID,
			firstCluster,
			addedClusters,
			std::format("id={} fmt={} stride={} off={} v={} t={} deg={} opq={} clus={}",
				meshID, static_cast<int>(posFormat), vertexStride, posOffset,
				vertexCount, triangleCount, degenCount, isOpaque ? 1 : 0, addedClusters)
		});
	}
}

void ClusterManager::UnregisterStaticMesh(uint32_t meshID)
{
	if (!m_Supported)
		return;
	{
		std::unique_lock mapLock(m_MapMutex);
		m_ClusterBlasMap.erase(meshID);
	}
	std::scoped_lock lock(m_QueueMutex);
	++m_MeshGenerations[meshID];
	std::erase_if(m_PendingBlas, [meshID](const PendingBlas& b) { return b.meshID == meshID; });
	// [remake][E3] Drop the mesh's DAG entries (header/vector storage stays append-only;
	// the per-mesh index maps are the authoritative liveness view).
	m_MeshDagIndex.erase(meshID);
	m_MeshHeaderBase.erase(meshID);
}

uint32_t ClusterManager::GetDagNodeCount() const
{
	std::scoped_lock lock(m_QueueMutex);
	return static_cast<uint32_t>(m_MeshDagIndex.size());
}

uint32_t ClusterManager::GetClusterHeaderCount() const
{
	std::scoped_lock lock(m_QueueMutex);
	return static_cast<uint32_t>(m_MeshHeaderBase.size()) == 0 ? 0u :
		static_cast<uint32_t>(m_ClusterHeaders.size());
}

void ClusterManager::Flush(nvrhi::ICommandList* commandList)
{
	if (!m_Supported || !commandList)
		return;

	// [remake][G3.1] Dynamic grass groups are rebuilt first: Flush runs inside the Scene TLAS pass, i.e.
	// after VertexAnimation wrote the wind positions and before TopLevelAS::Update reads the addresses.
	FlushDynamicGrass(commandList);

	auto* renderer = Renderer::GetSingleton();
	auto* device = renderer->GetDevice();
	const uint64_t currentFrame = renderer->GetFrameIndex();
	const uint64_t completed = renderer->GetCompletedFrameIndex();

	// 1. Harvest completed async Cluster BLAS VA readbacks.
	for (auto it = m_InFlight.begin(); it != m_InFlight.end();) {
		if (completed < it->frameIndex) {
			++it;
			continue;
		}
		if (auto* ptr = static_cast<const uint64_t*>(device->mapBuffer(it->blasReadbackBuf, nvrhi::CpuAccessMode::Read))) {
			uint64_t firstVA = 0;
			uint32_t validCount = 0;
			{
				std::scoped_lock queueLock(m_QueueMutex);
				std::unique_lock mapLock(m_MapMutex);
				for (size_t i = 0; i < it->meshIDs.size(); ++i) {
					if (ptr[i] != 0) {
						const uint32_t id = it->meshIDs[i];
						const auto genIt = m_MeshGenerations.find(id);
						if (genIt != m_MeshGenerations.end() && genIt->second == it->meshGenerations[i]) {
							m_ClusterBlasMap[id] = ptr[i];
							if (!firstVA) firstVA = ptr[i];
							++validCount;
						}
					}
				}
			}
			device->unmapBuffer(it->blasReadbackBuf);
			uint32_t zeroClas = 0;
			if (it->clasSizesReadbackBuf) {
				if (auto* sz = static_cast<const uint32_t*>(device->mapBuffer(it->clasSizesReadbackBuf, nvrhi::CpuAccessMode::Read))) {
					for (uint32_t i = 0; i < it->numClas; ++i) {
						if (sz[i] == 0) ++zeroClas;
					}
					device->unmapBuffer(it->clasSizesReadbackBuf);
				}
			}
			logger::info("[RTXMG] batch complete: meshes={}/{} zeroClas={}/{} firstClusterBlasVA=0x{:X} frame={} dagNodes={} clusterHeaders={}",
				validCount, it->meshIDs.size(), zeroClas, it->numClas, firstVA, currentFrame,
				GetDagNodeCount(), GetClusterHeaderCount());
		}
		it->blasReadbackBuf = nullptr;
		it->clasSizesReadbackBuf = nullptr;
		it->clasScratchBuf = nullptr;
		it->blasScratchBuf = nullptr;
		// [remake] VA history: close the batch output buffer entries on completion.
		{
			char clasKey[64]{};
			char blasKey[64]{};
			std::snprintf(clasKey, sizeof(clasKey), "Cluster.ClasOut@%llu", static_cast<unsigned long long>(it->frameIndex));
			std::snprintf(blasKey, sizeof(blasKey), "Cluster.BlasOut@%llu", static_cast<unsigned long long>(it->frameIndex));
			const uint64_t clasId = GpuVaTrace::StableId(clasKey);
			const uint64_t blasId = GpuVaTrace::StableId(blasKey);
			if (it->clasOutBuf) {
				GpuVaTrace::Record(GpuVaTrace::Event::Retire, GpuVaTrace::Kind::ClusterBatch, clasId,
					GpuVaTrace::CurrentGeneration(clasId), "RTXMG ClasOut complete",
					it->clasOutBuf->getGpuVirtualAddress(), it->clasOutBuf->getDesc().byteSize);
			}
			if (it->blasOutBuf) {
				GpuVaTrace::Record(GpuVaTrace::Event::Retire, GpuVaTrace::Kind::ClusterBatch, blasId,
					GpuVaTrace::CurrentGeneration(blasId), "RTXMG BlasOut complete",
					it->blasOutBuf->getGpuVirtualAddress(), it->blasOutBuf->getDesc().byteSize);
			}
		}
		m_CompletedStorage.push_back(std::move(*it));
		it = m_InFlight.erase(it);
	}

	// 2. Submit new pending CLAS + Cluster BLAS batch.
	if (!IsEnabled())
		return;
	std::vector<float3> vertices;
	std::vector<uint8_t> indices;
	std::vector<uint32_t> triMap;
	std::vector<PendingCluster> clusters;
	std::vector<PendingBlas> blases;
	{
		std::scoped_lock lock(m_QueueMutex);
		std::erase_if(m_PendingBlas, [](const PendingBlas& b) { return b.clusterCount == 0; });
		if (m_PendingBlas.empty())
			return;
		vertices.swap(m_StagingVertices);
		indices.swap(m_StagingIndices);
		triMap.swap(m_StagingTriMap);
		clusters.swap(m_PendingClusters);
		blases.swap(m_PendingBlas);
	}

	const uint32_t baseGlobalClusterId = static_cast<uint32_t>(m_CpuTriOffsets.size());
	const uint32_t baseGlobalTri = static_cast<uint32_t>(m_CpuTriMap.size());
	m_CpuTriOffsets.reserve(baseGlobalClusterId + clusters.size());
	for (const auto& c : clusters) {
		m_CpuTriOffsets.push_back(baseGlobalTri + c.triMapOffset);
	}
	m_CpuTriMap.insert(m_CpuTriMap.end(), triMap.begin(), triMap.end());

	auto ensureTriBuf = [&](nvrhi::BufferHandle& buf, size_t count, const char* name) {
		const uint64_t needed = std::max<uint64_t>(count, 16) * sizeof(uint32_t);
		if (!buf || buf->getDesc().byteSize < needed) {
			const uint64_t cur = buf ? buf->getDesc().byteSize : 0;
			nvrhi::BufferDesc d{};
			d.byteSize = std::max(needed, cur * 2);
			d.structStride = sizeof(uint32_t);
			d.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource);
			d.debugName = name;
			if (buf)
				EnqueueBufferRelease(std::move(buf), currentFrame);
			buf = device->createBuffer(d);
			++m_TriMapVersion;
		}
	};
	ensureTriBuf(m_ClusterTriOffsetsBuf, m_CpuTriOffsets.size(), "RTXMG ClusterTriOffsets");
	ensureTriBuf(m_ClusterTriMapBuf, m_CpuTriMap.size(), "RTXMG ClusterTriMap");
	if (!m_CpuTriOffsets.empty()) {
		commandList->writeBuffer(m_ClusterTriOffsetsBuf, m_CpuTriOffsets.data(), m_CpuTriOffsets.size() * sizeof(uint32_t));
	}
	if (!m_CpuTriMap.empty()) {
		commandList->writeBuffer(m_ClusterTriMapBuf, m_CpuTriMap.data(), m_CpuTriMap.size() * sizeof(uint32_t));
	}

	while (indices.size() & 3u)
		indices.push_back(0);

	const uint32_t numClas = static_cast<uint32_t>(clusters.size());
	const uint32_t numBlas = static_cast<uint32_t>(blases.size());

	uint32_t maxClasTris = 0, maxClasVerts = 0, totalTris = 0, totalVerts = 0;
	for (const auto& c : clusters) {
		maxClasTris = std::max(maxClasTris, c.triangleCount);
		maxClasVerts = std::max(maxClasVerts, c.vertexCount);
		totalTris += c.triangleCount;
		totalVerts += c.vertexCount;
	}
	uint32_t maxClasPerBlas = 0;
	for (const auto& b : blases)
		maxClasPerBlas = std::max(maxClasPerBlas, b.clusterCount);

	nvrhi::rt::cluster::OperationParams clasParams{};
	clasParams.maxArgCount = numClas;
	clasParams.type = nvrhi::rt::cluster::OperationType::ClasBuild;
	clasParams.mode = nvrhi::rt::cluster::OperationMode::ImplicitDestinations;
	clasParams.flags = nvrhi::rt::cluster::OperationFlags::FastTrace;
	clasParams.clas.vertexFormat = nvrhi::Format::RGB32_FLOAT;
	clasParams.clas.maxGeometryIndex = baseGlobalClusterId + numClas;
	clasParams.clas.maxUniqueGeometryCount = 1;
	clasParams.clas.maxTriangleCount = maxClasTris;
	clasParams.clas.maxVertexCount = maxClasVerts;
	clasParams.clas.maxTotalTriangleCount = totalTris;
	clasParams.clas.maxTotalVertexCount = totalVerts;
	clasParams.clas.indexFormat = nvrhi::rt::cluster::OperationIndexFormat::IndexFormat8bit;

	const auto clasSizes = device->getClusterOperationSizeInfo(clasParams);

	nvrhi::rt::cluster::OperationParams blasParams{};
	blasParams.maxArgCount = numBlas;
	blasParams.type = nvrhi::rt::cluster::OperationType::BlasBuild;
	blasParams.mode = nvrhi::rt::cluster::OperationMode::ImplicitDestinations;
	blasParams.flags = nvrhi::rt::cluster::OperationFlags::FastTrace;
	blasParams.blas.maxClasPerBlasCount = maxClasPerBlas;
	blasParams.blas.maxTotalClasCount = numClas;

	const auto blasSizes = device->getClusterOperationSizeInfo(blasParams);

	auto makeBuf = [&](uint64_t size, const char* name, bool uav = false, bool accel = false, uint32_t stride = 0) {
		nvrhi::BufferDesc d{};
		d.byteSize = std::max<uint64_t>(size, 16);
		d.structStride = stride;
		d.canHaveUAVs = uav && !accel;
		d.isAccelStructBuildInput = !accel;
		d.isAccelStructStorage = accel;
		const auto initState = accel
			? nvrhi::ResourceStates::AccelStructWrite
			: (uav ? nvrhi::ResourceStates::UnorderedAccess : nvrhi::ResourceStates::ShaderResource);
		d.enableAutomaticStateTracking(initState);
		d.debugName = name;
		return device->createBuffer(d);
	};

	InFlightBatch batch{};
	batch.frameIndex = renderer->GetFrameIndex();
	batch.vertexBuf = makeBuf(vertices.size() * sizeof(float3), "RTXMG Vertices");
	batch.indexBuf = makeBuf(indices.size(), "RTXMG Indices");
	batch.clasArgsBuf = makeBuf(numClas * sizeof(nvrhi::rt::cluster::nv::IndirectTriangleClasArgs), "RTXMG ClasArgs", false, false, sizeof(nvrhi::rt::cluster::nv::IndirectTriangleClasArgs));
	batch.clasCountBuf = makeBuf(sizeof(uint32_t), "RTXMG ClasCount");
	batch.clasAddrsBuf = makeBuf(numClas * sizeof(uint64_t), "RTXMG ClasAddrs", true, false, sizeof(uint64_t));
	batch.clasSizesBuf = makeBuf(numClas * sizeof(uint32_t), "RTXMG ClasSizes", true, false, sizeof(uint32_t));
	batch.clasScratchBuf = makeBuf(clasSizes.scratchSizeInBytes, "RTXMG ClasScratch", true);
	batch.clasOutBuf = makeBuf(clasSizes.resultMaxSizeInBytes, "RTXMG ClasOut", true, true);

	batch.blasArgsBuf = makeBuf(numBlas * sizeof(nvrhi::rt::cluster::IndirectArgs), "RTXMG BlasArgs", false, false, sizeof(nvrhi::rt::cluster::IndirectArgs));
	batch.blasCountBuf = makeBuf(sizeof(uint32_t), "RTXMG BlasCount");
	batch.blasAddrsBuf = makeBuf(numBlas * sizeof(uint64_t), "RTXMG BlasAddrs", true, false, sizeof(uint64_t));
	batch.blasSizesBuf = makeBuf(numBlas * sizeof(uint32_t), "RTXMG BlasSizes", true, false, sizeof(uint32_t));
	batch.blasScratchBuf = makeBuf(blasSizes.scratchSizeInBytes, "RTXMG BlasScratch", true);
	batch.blasOutBuf = makeBuf(blasSizes.resultMaxSizeInBytes, "RTXMG BlasOut", true, true);

	{
		nvrhi::BufferDesc rd{};
		rd.byteSize = numBlas * sizeof(uint64_t);
		rd.setCpuAccess(nvrhi::CpuAccessMode::Read);
		rd.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
		rd.debugName = "RTXMG BlasReadback";
		batch.blasReadbackBuf = device->createBuffer(rd);
	}
	{
		nvrhi::BufferDesc rd{};
		rd.byteSize = numClas * sizeof(uint32_t);
		rd.setCpuAccess(nvrhi::CpuAccessMode::Read);
		rd.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
		rd.debugName = "RTXMG ClasSizesReadback";
		batch.clasSizesReadbackBuf = device->createBuffer(rd);
		batch.numClas = numClas;
	}

	// [remake] Guard against failed buffer creation (e.g. CreateCommittedResource failure):
	// never pass nullptr buffers into setBufferState/requireBufferState (crash in nvrhi).
	if (!batch.vertexBuf || !batch.indexBuf || !batch.clasArgsBuf || !batch.clasCountBuf ||
		!batch.clasAddrsBuf || !batch.clasSizesBuf || !batch.clasScratchBuf || !batch.clasOutBuf ||
		!batch.blasArgsBuf || !batch.blasCountBuf || !batch.blasAddrsBuf || !batch.blasSizesBuf ||
		!batch.blasScratchBuf || !batch.blasOutBuf || !batch.blasReadbackBuf || !batch.clasSizesReadbackBuf) {
		logger::error("[RTXMG] Flush: buffer creation failed for batch (numClas={} numBlas={}, clasOut={} blasOut={}); skipping batch",
			numClas, numBlas, bool(batch.clasOutBuf), bool(batch.blasOutBuf));
		return;
	}

	// [remake] VA history: record the batch output buffer VAs/sizes with the mesh ids they build.
	{
		char clasKey[64]{};
		char blasKey[64]{};
		char clasName[GpuVaTrace::kNameChars]{};
		char blasName[GpuVaTrace::kNameChars]{};
		const uint32_t m0 = numBlas > 0 ? blases[0].meshID : 0u;
		const uint32_t m1 = numBlas > 1 ? blases[1].meshID : 0u;
		std::snprintf(clasKey, sizeof(clasKey), "Cluster.ClasOut@%llu", static_cast<unsigned long long>(batch.frameIndex));
		std::snprintf(blasKey, sizeof(blasKey), "Cluster.BlasOut@%llu", static_cast<unsigned long long>(batch.frameIndex));
		std::snprintf(clasName, sizeof(clasName), "RTXMG ClasOut meshes=%u m0=%u m1=%u", numBlas, m0, m1);
		std::snprintf(blasName, sizeof(blasName), "RTXMG BlasOut meshes=%u m0=%u m1=%u", numBlas, m0, m1);
		const uint64_t clasId = GpuVaTrace::StableId(clasKey);
		const uint64_t blasId = GpuVaTrace::StableId(blasKey);
		AftermathCrashDump::UpdateResourceInfo(batch.clasOutBuf.Get());
		AftermathCrashDump::UpdateResourceInfo(batch.blasOutBuf.Get());
		GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::ClusterBatch, clasId,
			GpuVaTrace::NextGeneration(clasId), clasName,
			batch.clasOutBuf->getGpuVirtualAddress(), batch.clasOutBuf->getDesc().byteSize);
		GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::ClusterBatch, blasId,
			GpuVaTrace::NextGeneration(blasId), blasName,
			batch.blasOutBuf->getGpuVirtualAddress(), batch.blasOutBuf->getDesc().byteSize);
	}

	const uint64_t vBase = batch.vertexBuf->getGpuVirtualAddress();
	const uint64_t iBase = batch.indexBuf->getGpuVirtualAddress();
	const uint64_t cAddrBase = batch.clasAddrsBuf->getGpuVirtualAddress();

	std::vector<nvrhi::rt::cluster::nv::IndirectTriangleClasArgs> clasArgs(numClas);
	for (uint32_t i = 0; i < numClas; ++i) {
		const auto& c = clusters[i];
		auto& a = clasArgs[i];
		a.clusterId = i;
		a.clusterFlags = 0;
		a.triangleCount = c.triangleCount;
		a.vertexCount = c.vertexCount;
		a.positionTruncateBitCount = 0;
		a.indexFormat = static_cast<uint32_t>(nvrhi::rt::cluster::OperationIndexFormat::IndexFormat8bit);
		a.opacityMicromapIndexFormat = 0;
		a.baseGeometryIndexAndFlags.geometryIndex = baseGlobalClusterId + i + 1u;
		a.baseGeometryIndexAndFlags.reserved = 0;
		a.baseGeometryIndexAndFlags.geometryFlags = c.isOpaque
			? static_cast<uint32_t>(nvrhi::rt::cluster::ClusterGeometryFlags::Opaque)
			: 0u;
		a.indexBufferStride = 1;
		a.vertexBufferStride = sizeof(float3);
		a.indexBuffer = iBase + c.indexOffset;
		a.vertexBuffer = vBase + static_cast<uint64_t>(c.vertexOffset) * sizeof(float3);
	}

	std::vector<nvrhi::rt::cluster::IndirectArgs> blasArgs(numBlas);
	batch.meshIDs.reserve(numBlas);
	batch.meshGenerations.reserve(numBlas);
	{
		std::scoped_lock lock(m_QueueMutex);
		for (uint32_t i = 0; i < numBlas; ++i) {
			const auto& b = blases[i];
			batch.meshIDs.push_back(b.meshID);
			const auto genIt = m_MeshGenerations.find(b.meshID);
			batch.meshGenerations.push_back(genIt != m_MeshGenerations.end() ? genIt->second : 0ull);
			auto& a = blasArgs[i];
			a.clusterCount = b.clusterCount;
			a.clusterAddressStride = 0; // must be 0 for NVAPI
			a.clusterAddresses = cAddrBase + static_cast<uint64_t>(b.firstCluster) * sizeof(uint64_t);
		}
	}

	commandList->writeBuffer(batch.vertexBuf, vertices.data(), vertices.size() * sizeof(float3));
	commandList->writeBuffer(batch.indexBuf, indices.data(), indices.size());
	commandList->writeBuffer(batch.clasArgsBuf, clasArgs.data(), clasArgs.size() * sizeof(clasArgs[0]));
	commandList->writeBuffer(batch.clasCountBuf, &numClas, sizeof(numClas));
	commandList->writeBuffer(batch.blasArgsBuf, blasArgs.data(), blasArgs.size() * sizeof(blasArgs[0]));
	commandList->writeBuffer(batch.blasCountBuf, &numBlas, sizeof(numBlas));

	// Transition indirect-VA inputs out of CopyDest before ClasBuild reads them via GPU VA.
	commandList->setBufferState(batch.vertexBuf, nvrhi::ResourceStates::AccelStructBuildInput);
	commandList->setBufferState(batch.indexBuf, nvrhi::ResourceStates::AccelStructBuildInput);
	commandList->setBufferState(batch.clasArgsBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(batch.clasCountBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(batch.blasArgsBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(batch.blasCountBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(m_ClusterTriOffsetsBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(m_ClusterTriMapBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->commitBarriers();

	nvrhi::rt::cluster::OperationDesc clasOp{};
	clasOp.params = clasParams;
	clasOp.scratchSizeInBytes = clasSizes.scratchSizeInBytes;
	clasOp.inIndirectArgCountBuffer = batch.clasCountBuf;
	clasOp.inIndirectArgsBuffer = batch.clasArgsBuf;
	clasOp.inOutAddressesBuffer = batch.clasAddrsBuf;
	clasOp.outSizesBuffer = batch.clasSizesBuf;
	clasOp.outAccelerationStructuresBuffer = batch.clasOutBuf;
	commandList->executeMultiIndirectClusterOperation(clasOp);

	// Ensure ClasBuild writes to clasAddrsBuf & clasOutBuf complete before BlasBuild reads them via GPU VA.
	commandList->setBufferState(batch.clasAddrsBuf, nvrhi::ResourceStates::AccelStructBuildInput);
	commandList->setBufferState(batch.clasOutBuf, nvrhi::ResourceStates::AccelStructRead);
	commandList->commitBarriers();

	nvrhi::rt::cluster::OperationDesc blasOp{};
	blasOp.params = blasParams;
	blasOp.scratchSizeInBytes = blasSizes.scratchSizeInBytes;
	blasOp.inIndirectArgCountBuffer = batch.blasCountBuf;
	blasOp.inIndirectArgsBuffer = batch.blasArgsBuf;
	blasOp.inOutAddressesBuffer = batch.blasAddrsBuf;
	blasOp.outSizesBuffer = batch.blasSizesBuf;
	blasOp.outAccelerationStructuresBuffer = batch.blasOutBuf;
	commandList->executeMultiIndirectClusterOperation(blasOp);

	commandList->setBufferState(batch.blasOutBuf, nvrhi::ResourceStates::AccelStructRead);
	commandList->commitBarriers();

	commandList->copyBuffer(batch.blasReadbackBuf, 0, batch.blasAddrsBuf, 0, numBlas * sizeof(uint64_t));
	commandList->copyBuffer(batch.clasSizesReadbackBuf, 0, batch.clasSizesBuf, 0, numClas * sizeof(uint32_t));

	m_TotalMeshes.fetch_add(numBlas, std::memory_order_relaxed);
	m_TotalClusters.fetch_add(numClas, std::memory_order_relaxed);
	m_TotalClasBytes.fetch_add(clasSizes.resultMaxSizeInBytes, std::memory_order_relaxed);
	m_TotalBlasBytes.fetch_add(blasSizes.resultMaxSizeInBytes, std::memory_order_relaxed);

	logger::info("[RTXMG] queued batch: meshes={} clusters={} clasMB={:.2f} blasMB={:.2f} maxClas=({}v,{}t) maxPerBlas={} scratchMB=({:.2f},{:.2f}) baseCluster={}",
		numBlas, numClas,
		clasSizes.resultMaxSizeInBytes / (1024.0 * 1024.0),
		blasSizes.resultMaxSizeInBytes / (1024.0 * 1024.0),
		maxClasVerts, maxClasTris, maxClasPerBlas,
		clasSizes.scratchSizeInBytes / (1024.0 * 1024.0),
		blasSizes.scratchSizeInBytes / (1024.0 * 1024.0),
		baseGlobalClusterId);
	if (numBlas == 35) {
		for (uint32_t i = 0; i < numBlas; ++i) {
			logger::info("[RTXMG]   batch35[{}]: {}", i, blases[i].debugInfo);
		}
	}

	m_InFlight.push_back(std::move(batch));
}

// ===== [remake][G3.1] Dynamic grass CLAS ==================================================================

void ClusterManager::RegisterGrassMesh(
	uint32_t meshID,
	uint32_t vertexCount,
	uint32_t triangleCount,
	uint32_t instanceCount,
	const uint16_t* indexData,
	nvrhi::BufferHandle windPositionBuffer,
	uint64_t groupVertexCount)
{
	if (!m_Supported || !indexData || vertexCount < 3 || triangleCount == 0 || instanceCount == 0 || !windPositionBuffer)
		return;
	// A cluster may hold at most 256 vertex and 256 triangle references.
	if (vertexCount > 256 || triangleCount > 256)
		return;
	auto* renderer = Renderer::GetSingleton();
	if (!renderer)
		return;
	auto* device = renderer->GetDevice();
	if (!device)
		return;
	const uint64_t frameIndex = renderer->GetFrameIndex();

	const uint32_t tuftsPerCluster = std::max(1u, std::min(256u / vertexCount, 256u / triangleCount));
	const uint32_t numClusters = (instanceCount + tuftsPerCluster - 1) / tuftsPerCluster;
	const uint32_t clusterIndexCount = triangleCount * 3;
	for (uint32_t i = 0; i < clusterIndexCount; ++i) {
		if (indexData[i] >= 256)
			return;
	}

	// One 8-bit local index pattern per tuft slot; every value stays below 256 by construction.
	const uint64_t indexStride = static_cast<uint64_t>(tuftsPerCluster) * clusterIndexCount;
	std::vector<uint8_t> localIndices(static_cast<size_t>(numClusters * indexStride), 0);
	for (uint32_t c = 0; c < numClusters; ++c) {
		const uint32_t k = std::min(tuftsPerCluster, instanceCount - c * tuftsPerCluster);
		uint8_t* dst = localIndices.data() + c * indexStride;
		for (uint32_t t = 0; t < k; ++t) {
			for (uint32_t i = 0; i < clusterIndexCount; ++i)
				dst[t * clusterIndexCount + i] = static_cast<uint8_t>(indexData[i] + static_cast<uint16_t>(t) * vertexCount);
		}
	}

	// Register the cluster ids and their global triangle remap so RemakeClusterPrim keeps working.
	uint32_t baseClusterId = 0;
	{
		std::scoped_lock lock(m_QueueMutex);
		baseClusterId = static_cast<uint32_t>(m_CpuTriOffsets.size());
		for (uint32_t c = 0; c < numClusters; ++c) {
			m_CpuTriOffsets.push_back(static_cast<uint32_t>(m_CpuTriMap.size()));
			const uint32_t k = std::min(tuftsPerCluster, instanceCount - c * tuftsPerCluster);
			const uint32_t firstTuft = c * tuftsPerCluster;
			for (uint32_t t = 0; t < k * triangleCount; ++t)
				m_CpuTriMap.push_back((firstTuft + t / triangleCount) * triangleCount + (t % triangleCount));
		}
		m_GrassTriMapDirty = true;
	}

	nvrhi::rt::cluster::OperationParams clasParams{};
	clasParams.maxArgCount = numClusters;
	clasParams.type = nvrhi::rt::cluster::OperationType::ClasBuild;
	clasParams.mode = nvrhi::rt::cluster::OperationMode::ImplicitDestinations;
	clasParams.flags = nvrhi::rt::cluster::OperationFlags::FastTrace;
	clasParams.clas.vertexFormat = nvrhi::Format::RGB32_FLOAT;
	clasParams.clas.maxGeometryIndex = baseClusterId + numClusters;
	clasParams.clas.maxUniqueGeometryCount = 1;
	clasParams.clas.maxTriangleCount = tuftsPerCluster * triangleCount;
	clasParams.clas.maxVertexCount = tuftsPerCluster * vertexCount;
	clasParams.clas.maxTotalTriangleCount = tuftsPerCluster * triangleCount * numClusters;
	clasParams.clas.maxTotalVertexCount = tuftsPerCluster * vertexCount * numClusters;
	clasParams.clas.indexFormat = nvrhi::rt::cluster::OperationIndexFormat::IndexFormat8bit;
	const auto clasSizes = device->getClusterOperationSizeInfo(clasParams);

	nvrhi::rt::cluster::OperationParams blasParams{};
	blasParams.maxArgCount = 1;
	blasParams.type = nvrhi::rt::cluster::OperationType::BlasBuild;
	blasParams.mode = nvrhi::rt::cluster::OperationMode::ImplicitDestinations;
	blasParams.flags = nvrhi::rt::cluster::OperationFlags::FastTrace;
	blasParams.blas.maxClasPerBlasCount = numClusters;
	blasParams.blas.maxTotalClasCount = numClusters;
	const auto blasSizes = device->getClusterOperationSizeInfo(blasParams);

	auto makeBuf = [&](uint64_t size, const char* name, bool uav = false, bool accel = false, uint32_t stride = 0) {
		nvrhi::BufferDesc d{};
		d.byteSize = std::max<uint64_t>(size, 16);
		d.structStride = stride;
		d.canHaveUAVs = uav && !accel;
		d.isAccelStructBuildInput = !accel;
		d.isAccelStructStorage = accel;
		const auto initState = accel
			? nvrhi::ResourceStates::AccelStructWrite
			: (uav ? nvrhi::ResourceStates::UnorderedAccess : nvrhi::ResourceStates::ShaderResource);
		d.enableAutomaticStateTracking(initState);
		d.debugName = name;
		return device->createBuffer(d);
	};

	GrassGroup group{};
	group.meshID = meshID;
	group.vertexCount = vertexCount;
	group.triangleCount = triangleCount;
	group.instanceCount = instanceCount;
	group.tuftsPerCluster = tuftsPerCluster;
	group.numClusters = numClusters;
	group.baseClusterId = baseClusterId;
	group.groupVertexCount = groupVertexCount;
	group.indexStride = indexStride;
	group.windPositionBuffer = windPositionBuffer;
	group.clasParams = clasParams;
	group.blasParams = blasParams;
	group.clasScratchSize = clasSizes.scratchSizeInBytes;
	group.blasScratchSize = blasSizes.scratchSizeInBytes;

	group.localIndexBuf = makeBuf(numClusters * indexStride, "RTXMG Grass Local Indices");
	group.clasArgsBuf = makeBuf(numClusters * sizeof(nvrhi::rt::cluster::nv::IndirectTriangleClasArgs), "RTXMG Grass ClasArgs", false, false, sizeof(nvrhi::rt::cluster::nv::IndirectTriangleClasArgs));
	group.clasCountBuf = makeBuf(sizeof(uint32_t), "RTXMG Grass ClasCount");
	group.clasAddrsBuf = makeBuf(numClusters * sizeof(uint64_t), "RTXMG Grass ClasAddrs", true, false, sizeof(uint64_t));
	group.clasSizesBuf = makeBuf(numClusters * sizeof(uint32_t), "RTXMG Grass ClasSizes", true, false, sizeof(uint32_t));
	group.clasOutBuf = makeBuf(clasSizes.resultMaxSizeInBytes, "RTXMG Grass ClasOut", true, true);
	group.blasArgsBuf = makeBuf(sizeof(nvrhi::rt::cluster::IndirectArgs), "RTXMG Grass BlasArgs", false, false, sizeof(nvrhi::rt::cluster::IndirectArgs));
	group.blasCountBuf = makeBuf(sizeof(uint32_t), "RTXMG Grass BlasCount");
	group.blasAddrsBuf = makeBuf(sizeof(uint64_t), "RTXMG Grass BlasAddrs", true, false, sizeof(uint64_t));
	group.blasSizesBuf = makeBuf(sizeof(uint32_t), "RTXMG Grass BlasSizes", true, false, sizeof(uint32_t));
	group.blasOutBuf = makeBuf(blasSizes.resultMaxSizeInBytes, "RTXMG Grass BlasOut", true, true);
	// [remake] VA history: record the persistent grass cluster output buffers for this mesh.
	{
		char key[64]{};
		char name[GpuVaTrace::kNameChars]{};
		std::snprintf(key, sizeof(key), "Cluster.GrassClasOut@%u", meshID);
		std::snprintf(name, sizeof(name), "RTXMG Grass ClasOut mesh=%u", meshID);
		const uint64_t id = GpuVaTrace::StableId(key);
		if (group.clasOutBuf) {
			AftermathCrashDump::UpdateResourceInfo(group.clasOutBuf.Get());
			GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::ClusterBatch, id,
				GpuVaTrace::NextGeneration(id), name,
				group.clasOutBuf->getGpuVirtualAddress(), group.clasOutBuf->getDesc().byteSize);
		}
		std::snprintf(key, sizeof(key), "Cluster.GrassBlasOut@%u", meshID);
		std::snprintf(name, sizeof(name), "RTXMG Grass BlasOut mesh=%u", meshID);
		const uint64_t id2 = GpuVaTrace::StableId(key);
		if (group.blasOutBuf) {
			AftermathCrashDump::UpdateResourceInfo(group.blasOutBuf.Get());
			GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::ClusterBatch, id2,
				GpuVaTrace::NextGeneration(id2), name,
				group.blasOutBuf->getGpuVirtualAddress(), group.blasOutBuf->getDesc().byteSize);
		}
	}
	{
		nvrhi::BufferDesc rd{};
		rd.byteSize = sizeof(uint64_t);
		rd.setCpuAccess(nvrhi::CpuAccessMode::Read);
		rd.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
		rd.debugName = "RTXMG Grass BlasReadback";
		group.readbackBuf = device->createBuffer(rd);
	}
	group.pendingLocalIndices = std::move(localIndices);

	std::scoped_lock lock(m_GrassMutex);
	if (auto existing = m_GrassGroups.find(meshID); existing != m_GrassGroups.end()) {
		existing->second.buildFrame = frameIndex + 8;
		existing->second.windPositionBuffer = nullptr;
		existing->second.dirty = false;
		m_GrassTombstones.push_back(std::move(existing->second));
		m_GrassGroups.erase(existing);
	}
	m_GrassGroups[meshID] = std::move(group);

	logger::info("[RTXMG] grass group registered: meshID={} verts={} tris={} instances={} tuftsPerCluster={} clusters={} clasMB={:.2f} blasMB={:.2f}",
		meshID, vertexCount, triangleCount, instanceCount, tuftsPerCluster, numClusters,
		clasSizes.resultMaxSizeInBytes / (1024.0 * 1024.0), blasSizes.resultMaxSizeInBytes / (1024.0 * 1024.0));
}

void ClusterManager::UnregisterGrassMesh(uint32_t meshID)
{
	if (!m_Supported)
		return;
	auto* renderer = Renderer::GetSingleton();
	const uint64_t frame = renderer ? renderer->GetFrameIndex() : 0;
	{
		std::scoped_lock lock(m_GrassMutex);
		auto it = m_GrassGroups.find(meshID);
		if (it == m_GrassGroups.end())
			return;
		// Keep the GPU buffers alive until every frame that could trace them has completed.
		it->second.buildFrame = frame + 8;
		it->second.windPositionBuffer = nullptr;
		it->second.dirty = false;
		m_GrassTombstones.push_back(std::move(it->second));
		m_GrassGroups.erase(it);
	}
	std::unique_lock mapLock(m_MapMutex);
	m_ClusterBlasMap.erase(meshID);
}

void ClusterManager::QueueGrassRebuild(uint32_t meshID, nvrhi::BufferHandle windPositionBuffer, uint64_t groupVertexCount)
{
	if (!m_Supported)
		return;
	std::scoped_lock lock(m_GrassMutex);
	auto it = m_GrassGroups.find(meshID);
	if (it == m_GrassGroups.end())
		return;
	it->second.windPositionBuffer = windPositionBuffer;
	it->second.groupVertexCount = groupVertexCount;
	it->second.dirty = true;
}

void ClusterManager::EnqueueBufferRelease(nvrhi::BufferHandle&& buffer, uint64_t frameIndex)
{
	if (!buffer)
		return;
	auto* renderer = Renderer::GetSingleton();
	const uint64_t fence = renderer ? renderer->GetLastSubmittedFence() : UINT64_MAX;
	m_PendingBufferReleases.push_back({ std::move(buffer), fence, frameIndex });
}

void ClusterManager::ProcessPendingReleases(uint64_t completedFence, uint64_t currentFrame)
{
	m_PendingBufferReleases.erase(
		std::remove_if(m_PendingBufferReleases.begin(), m_PendingBufferReleases.end(),
			[completedFence, currentFrame](const PendingBufferRelease& pending) {
				return pending.fence <= completedFence && currentFrame >= pending.frameIndex &&
					currentFrame - pending.frameIndex >= 4;
			}),
		m_PendingBufferReleases.end());
}

void ClusterManager::UploadClusterTriMap(nvrhi::ICommandList* commandList)
{
	if (!m_GrassTriMapDirty || !commandList)
		return;
	auto* renderer = Renderer::GetSingleton();
	auto* device = renderer ? renderer->GetDevice() : nullptr;
	if (!device)
		return;

	const uint64_t currentFrame = renderer->GetFrameIndex();
	std::scoped_lock lock(m_QueueMutex);
	auto ensureTriBuf = [&](nvrhi::BufferHandle& buf, size_t count, const char* name) {
		const uint64_t needed = std::max<uint64_t>(count, 16) * sizeof(uint32_t);
		if (!buf || buf->getDesc().byteSize < needed) {
			const uint64_t cur = buf ? buf->getDesc().byteSize : 0;
			nvrhi::BufferDesc d{};
			d.byteSize = std::max(needed, cur * 2);
			d.structStride = sizeof(uint32_t);
			d.enableAutomaticStateTracking(nvrhi::ResourceStates::ShaderResource);
			d.debugName = name;
			if (buf)
				EnqueueBufferRelease(std::move(buf), currentFrame);
			buf = device->createBuffer(d);
			++m_TriMapVersion;
		}
	};
	ensureTriBuf(m_ClusterTriOffsetsBuf, m_CpuTriOffsets.size(), "RTXMG ClusterTriOffsets");
	ensureTriBuf(m_ClusterTriMapBuf, m_CpuTriMap.size(), "RTXMG ClusterTriMap");
	if (!m_CpuTriOffsets.empty())
		commandList->writeBuffer(m_ClusterTriOffsetsBuf, m_CpuTriOffsets.data(), m_CpuTriOffsets.size() * sizeof(uint32_t));
	if (!m_CpuTriMap.empty())
		commandList->writeBuffer(m_ClusterTriMapBuf, m_CpuTriMap.data(), m_CpuTriMap.size() * sizeof(uint32_t));
	commandList->setBufferState(m_ClusterTriOffsetsBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->setBufferState(m_ClusterTriMapBuf, nvrhi::ResourceStates::ShaderResource);
	commandList->commitBarriers();
	m_GrassTriMapDirty = false;
}

void ClusterManager::FlushDynamicGrass(nvrhi::ICommandList* commandList)
{
	if (!m_Supported || !commandList)
		return;
	auto* renderer = Renderer::GetSingleton();
	if (!renderer)
		return;
	auto* device = renderer->GetDevice();
	if (!device)
		return;
	const uint64_t completed = renderer->GetCompletedFrameIndex();
	const uint64_t frame = renderer->GetFrameIndex();

	UploadClusterTriMap(commandList);

	std::scoped_lock lock(m_GrassMutex);
	for (auto it = m_GrassTombstones.begin(); it != m_GrassTombstones.end();) {
		if (completed > it->buildFrame)
			it = m_GrassTombstones.erase(it);
		else
			++it;
	}
	if (!IsEnabled())
		return;

	for (auto& [meshID, g] : m_GrassGroups) {
		// Upload the static 8-bit index patterns once per group.
		if (!g.uploaded && !g.pendingLocalIndices.empty()) {
			commandList->writeBuffer(g.localIndexBuf, g.pendingLocalIndices.data(), g.pendingLocalIndices.size());
			commandList->setBufferState(g.localIndexBuf, nvrhi::ResourceStates::AccelStructBuildInput);
			commandList->commitBarriers();
			g.pendingLocalIndices.clear();
			g.pendingLocalIndices.shrink_to_fit();
			g.uploaded = true;
		}

		// Harvest the Cluster BLAS address of the previous build.
		if (g.readbackPending && completed >= g.buildFrame) {
			if (auto* ptr = static_cast<const uint64_t*>(device->mapBuffer(g.readbackBuf, nvrhi::CpuAccessMode::Read))) {
				const uint64_t va = ptr[0];
				device->unmapBuffer(g.readbackBuf);
				if (va != 0) {
					g.blasAddress = va;
					std::unique_lock mapLock(m_MapMutex);
					m_ClusterBlasMap[meshID] = va;
				}
			}
			g.readbackPending = false;
		}

		if (!g.dirty || !g.uploaded || !g.windPositionBuffer)
			continue;
		g.dirty = false;

		const uint64_t windBase = g.windPositionBuffer->getGpuVirtualAddress();
		const uint64_t indexBase = g.localIndexBuf->getGpuVirtualAddress();

		std::vector<nvrhi::rt::cluster::nv::IndirectTriangleClasArgs> clasArgs(g.numClusters);
		for (uint32_t c = 0; c < g.numClusters; ++c) {
			const uint32_t firstTuft = c * g.tuftsPerCluster;
			const uint32_t k = std::min(g.tuftsPerCluster, g.instanceCount - firstTuft);
			auto& a = clasArgs[c];
			a.clusterId = c;
			a.clusterFlags = 0;
			a.triangleCount = k * g.triangleCount;
			a.vertexCount = k * g.vertexCount;
			a.positionTruncateBitCount = 0;
			a.indexFormat = static_cast<uint32_t>(nvrhi::rt::cluster::OperationIndexFormat::IndexFormat8bit);
			a.opacityMicromapIndexFormat = 0;
			a.baseGeometryIndexAndFlags.geometryIndex = g.baseClusterId + c + 1u;
			a.baseGeometryIndexAndFlags.reserved = 0;
			a.baseGeometryIndexAndFlags.geometryFlags = 0u; // grass is always alpha-tested
			a.indexBufferStride = 1;
			a.vertexBufferStride = sizeof(float4); // RGB32_FLOAT reads .xyz of the float4 stream
			a.indexBuffer = indexBase + static_cast<uint64_t>(c) * g.indexStride;
			a.vertexBuffer = windBase + (2ull * g.groupVertexCount + static_cast<uint64_t>(firstTuft) * g.vertexCount) * sizeof(float4);
		}

		nvrhi::rt::cluster::IndirectArgs blasArg{};
		blasArg.clusterCount = g.numClusters;
		blasArg.clusterAddressStride = 0; // must be 0 for NVAPI
		blasArg.clusterAddresses = g.clasAddrsBuf->getGpuVirtualAddress();
		const uint32_t numClas = g.numClusters;
		const uint32_t numBlas = 1;

		commandList->writeBuffer(g.clasArgsBuf, clasArgs.data(), clasArgs.size() * sizeof(clasArgs[0]));
		commandList->writeBuffer(g.clasCountBuf, &numClas, sizeof(numClas));
		commandList->writeBuffer(g.blasArgsBuf, &blasArg, sizeof(blasArg));
		commandList->writeBuffer(g.blasCountBuf, &numBlas, sizeof(numBlas));

		// The wind positions are written by VertexAnimation (earlier in the graph); make them visible as build input.
		commandList->setBufferState(g.windPositionBuffer, nvrhi::ResourceStates::ShaderResource | nvrhi::ResourceStates::AccelStructBuildInput);
		commandList->setBufferState(g.localIndexBuf, nvrhi::ResourceStates::AccelStructBuildInput);
		commandList->commitBarriers();

		nvrhi::rt::cluster::OperationDesc clasOp{};
		clasOp.params = g.clasParams;
		clasOp.scratchSizeInBytes = g.clasScratchSize;
		clasOp.inIndirectArgCountBuffer = g.clasCountBuf;
		clasOp.inIndirectArgsBuffer = g.clasArgsBuf;
		clasOp.inOutAddressesBuffer = g.clasAddrsBuf;
		clasOp.outSizesBuffer = g.clasSizesBuf;
		clasOp.outAccelerationStructuresBuffer = g.clasOutBuf;
		commandList->executeMultiIndirectClusterOperation(clasOp);

		commandList->setBufferState(g.clasAddrsBuf, nvrhi::ResourceStates::AccelStructBuildInput);
		commandList->setBufferState(g.clasOutBuf, nvrhi::ResourceStates::AccelStructRead);
		commandList->commitBarriers();

		nvrhi::rt::cluster::OperationDesc blasOp{};
		blasOp.params = g.blasParams;
		blasOp.scratchSizeInBytes = g.blasScratchSize;
		blasOp.inIndirectArgCountBuffer = g.blasCountBuf;
		blasOp.inIndirectArgsBuffer = g.blasArgsBuf;
		blasOp.inOutAddressesBuffer = g.blasAddrsBuf;
		blasOp.outSizesBuffer = g.blasSizesBuf;
		blasOp.outAccelerationStructuresBuffer = g.blasOutBuf;
		commandList->executeMultiIndirectClusterOperation(blasOp);

		commandList->setBufferState(g.blasOutBuf, nvrhi::ResourceStates::AccelStructRead);
		commandList->commitBarriers();

		commandList->copyBuffer(g.readbackBuf, 0, g.blasAddrsBuf, 0, sizeof(uint64_t));
		g.buildFrame = frame;
		g.readbackPending = true;
	}
}

uint64_t ClusterManager::GetClusterBlasAddress(uint32_t meshID) const
{
	std::shared_lock lock(m_MapMutex);
	auto it = m_ClusterBlasMap.find(meshID);
	return it != m_ClusterBlasMap.end() ? it->second : 0;
}

ClusterManager::Stats ClusterManager::GetStats() const
{
	return {
		m_Supported,
		m_TotalMeshes.load(std::memory_order_relaxed),
		m_TotalClusters.load(std::memory_order_relaxed),
		m_TotalClasBytes.load(std::memory_order_relaxed),
		m_TotalBlasBytes.load(std::memory_order_relaxed)
	};
}
