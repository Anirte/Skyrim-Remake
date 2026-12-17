#pragma once

#include "nvrhi/nvrhi.h"
#include "nvrhi/nvrhiHLSL.h"
#include "Utils/Math.h"
#include "Remake/ClusterDAG.hlsli"

#include <ankerl/unordered_dense.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <vector>

// [remake][RTXMG] Builds NVIDIA Cluster Acceleration Structures (CLAS) and Cluster BLAS
// for static meshes via NVRHI's NVAPI cluster operation API + meshoptimizer.
class ClusterManager
{
public:
	struct Stats
	{
		bool supported = false;
		uint32_t totalMeshes = 0;
		uint32_t totalClusters = 0;
		uint64_t clasBytes = 0;
		uint64_t blasBytes = 0;
	};

	static ClusterManager* GetSingleton();

	void Initialize();
	void Shutdown();

	bool IsSupported() const { return m_Supported; }
	bool IsEnabled() const { return m_Enabled.load(std::memory_order_relaxed); }
	void SetEnabled(bool enabled) { m_Enabled.store(enabled, std::memory_order_relaxed); }

	// Partition a static mesh into <=256-tri / <=256-vert spatial clusters and queue GPU CLAS+BLAS build.
	void QueueStaticMesh(
		uint32_t meshID,
		const uint8_t* vertexData,
		uint32_t vertexCount,
		uint32_t vertexStride,
		nvrhi::Format posFormat,
		uint32_t posOffset,
		const uint16_t* indexData,
		uint32_t triangleCount,
		bool isOpaque);
	void UnregisterStaticMesh(uint32_t meshID);

	// Flush pending cluster batches on the GPU and collect completed async BLAS addresses.
	void Flush(nvrhi::ICommandList* commandList);

	// [remake][G3.1] Dynamic grass CLAS: one registered group per MergedInstanceMesh grass group.
	// The group's CLAS + Cluster BLAS are rebuilt on the GPU whenever its wind animation ran.
	void RegisterGrassMesh(
		uint32_t meshID,
		uint32_t vertexCount,
		uint32_t triangleCount,
		uint32_t instanceCount,
		const uint16_t* indexData,
		nvrhi::BufferHandle windPositionBuffer,
		uint64_t groupVertexCount);
	void UnregisterGrassMesh(uint32_t meshID);
	void QueueGrassRebuild(uint32_t meshID, nvrhi::BufferHandle windPositionBuffer, uint64_t groupVertexCount);
	void FlushDynamicGrass(nvrhi::ICommandList* commandList);

	// Returns the GPU VA of the Cluster BLAS for a meshID, or 0 if not yet ready.
	uint64_t GetClusterBlasAddress(uint32_t meshID) const;

	// [remake] Real meshopt bounds per static mesh (E3): one root DAGNode + one
	// MeshletClusterHeader per meshlet, indexed by meshID.
	uint32_t GetDagNodeCount() const;
	uint32_t GetClusterHeaderCount() const;

	nvrhi::IBuffer* GetClusterTriOffsetsBuffer() const { return m_ClusterTriOffsetsBuf.Get(); }
	nvrhi::IBuffer* GetClusterTriMapBuffer() const { return m_ClusterTriMapBuf.Get(); }
	uint64_t GetTriMapVersion() const { return m_TriMapVersion; }

	Stats GetStats() const;

	// [remake] Cluster input/output buffers are retained until both the GPU fence completes and
	// at least four frames have elapsed after replacement.
	void ProcessPendingReleases(uint64_t completedFence, uint64_t currentFrame);
	void EnqueueBufferRelease(nvrhi::BufferHandle&& buffer, uint64_t frameIndex);

private:
	struct PendingCluster
	{
		uint32_t vertexOffset = 0; // in floats (float3 count)
		uint32_t indexOffset = 0;  // in bytes (4-byte aligned)
		uint32_t triMapOffset = 0; // in uint32_t elements into m_StagingTriMap
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint32_t meshID = 0;
		bool isOpaque = true;
	};

	struct PendingBlas
	{
		uint32_t meshID = 0;
		uint32_t firstCluster = 0;
		uint32_t clusterCount = 0;
		std::string debugInfo;
	};

	// [remake][G3.1] Persistent per-group resources of a dynamic grass CLAS.
	struct GrassGroup
	{
		uint32_t meshID = 0;
		uint32_t vertexCount = 0;   // per blade
		uint32_t triangleCount = 0; // per blade
		uint32_t instanceCount = 0;
		uint32_t tuftsPerCluster = 0;
		uint32_t numClusters = 0;
		uint32_t baseClusterId = 0; // first global cluster id (index into ClusterTriOffsets)
		uint64_t groupVertexCount = 0;
		uint64_t indexStride = 0;   // bytes between cluster index blocks

		nvrhi::BufferHandle localIndexBuf;
		nvrhi::BufferHandle clasArgsBuf;
		nvrhi::BufferHandle clasCountBuf;
		nvrhi::BufferHandle clasAddrsBuf;
		nvrhi::BufferHandle clasSizesBuf;
		nvrhi::BufferHandle clasOutBuf;
		nvrhi::BufferHandle blasArgsBuf;
		nvrhi::BufferHandle blasCountBuf;
		nvrhi::BufferHandle blasAddrsBuf;
		nvrhi::BufferHandle blasSizesBuf;
		nvrhi::BufferHandle blasOutBuf;
		nvrhi::BufferHandle readbackBuf;

		nvrhi::BufferHandle windPositionBuffer;
		std::vector<uint8_t> pendingLocalIndices;
		bool uploaded = false;
		bool dirty = false;
		bool readbackPending = false;
		uint64_t buildFrame = 0;
		uint64_t blasAddress = 0;

		nvrhi::rt::cluster::OperationParams clasParams{};
		nvrhi::rt::cluster::OperationParams blasParams{};
		uint64_t clasScratchSize = 0;
		uint64_t blasScratchSize = 0;
	};

	void UploadClusterTriMap(nvrhi::ICommandList* commandList);

	struct InFlightBatch
	{
		uint64_t frameIndex = 0;
		std::vector<uint32_t> meshIDs;
		std::vector<uint64_t> meshGenerations;
		nvrhi::BufferHandle vertexBuf;
		nvrhi::BufferHandle indexBuf;
		nvrhi::BufferHandle clasArgsBuf;
		nvrhi::BufferHandle clasCountBuf;
		nvrhi::BufferHandle clasAddrsBuf;
		nvrhi::BufferHandle clasSizesBuf;
		nvrhi::BufferHandle clasScratchBuf;
		nvrhi::BufferHandle clasOutBuf;
		nvrhi::BufferHandle blasArgsBuf;
		nvrhi::BufferHandle blasCountBuf;
		nvrhi::BufferHandle blasAddrsBuf;
		nvrhi::BufferHandle blasSizesBuf;
		nvrhi::BufferHandle blasScratchBuf;
		nvrhi::BufferHandle blasOutBuf;
		nvrhi::BufferHandle blasReadbackBuf;
		nvrhi::BufferHandle clasSizesReadbackBuf;
		uint32_t numClas = 0;
	};

	bool m_Initialized = false;
	bool m_Supported = false;
	std::atomic<bool> m_Enabled{ true };

	mutable std::mutex m_QueueMutex;
	std::vector<float3> m_StagingVertices;
	std::vector<uint8_t> m_StagingIndices;
	std::vector<uint32_t> m_StagingTriMap;
	std::vector<PendingCluster> m_PendingClusters;
	std::vector<PendingBlas> m_PendingBlas;

	// [remake][E3] CPU-side DAG storage guarded by m_QueueMutex (same lock as staging).
	std::vector<DAGNodeData> m_DagNodes;
	std::vector<MeshletClusterHeaderData> m_ClusterHeaders;
	ankerl::unordered_dense::map<uint32_t, uint32_t> m_MeshDagIndex;    // meshID -> DAGNode index
	ankerl::unordered_dense::map<uint32_t, uint32_t> m_MeshHeaderBase;  // meshID -> first header index

	std::vector<uint32_t> m_CpuTriOffsets;
	std::vector<uint32_t> m_CpuTriMap;
	nvrhi::BufferHandle m_ClusterTriOffsetsBuf;
	nvrhi::BufferHandle m_ClusterTriMapBuf;
	uint64_t m_TriMapVersion = 0;

	struct PendingBufferRelease
	{
		nvrhi::BufferHandle buffer;
		uint64_t fence = UINT64_MAX;
		uint64_t frameIndex = 0;
	};
	std::vector<PendingBufferRelease> m_PendingBufferReleases;

	std::vector<InFlightBatch> m_InFlight;
	std::vector<InFlightBatch> m_CompletedStorage; // keeps Cluster BLAS & CLAS buffers alive

	mutable std::shared_mutex m_MapMutex;
	ankerl::unordered_dense::map<uint32_t, uint64_t> m_ClusterBlasMap;
	ankerl::unordered_dense::map<uint32_t, uint64_t> m_MeshGenerations;

	// [remake][G3.1] Dynamic grass groups; m_GrassTombstones keeps the GPU buffers of retired groups
	// alive until the frame they were last built in has completed.
	mutable std::mutex m_GrassMutex;
	ankerl::unordered_dense::map<uint32_t, GrassGroup> m_GrassGroups;
	std::vector<GrassGroup> m_GrassTombstones;
	bool m_GrassTriMapDirty = false;

	std::atomic<uint32_t> m_TotalMeshes{ 0 };
	std::atomic<uint32_t> m_TotalClusters{ 0 };
	std::atomic<uint64_t> m_TotalClasBytes{ 0 };
	std::atomic<uint64_t> m_TotalBlasBytes{ 0 };
};
