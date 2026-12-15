#pragma once

#include <nvrhi/nvrhi.h>
#include "Types/RE/RE.h"
#include <vector>
#include <memory>
#include <mutex>
#include <ankerl/unordered_dense.h>

class BaseMesh;
struct MaterialTexture;

// [remake] The OMM GPU baker is only forward declared: including <omm-gpu-nvrhi.h> here would
// drag the whole SDK into every translation unit that touches the manager.
namespace omm
{
	class GpuBakeNvrhi;
}

#pragma pack(push, 1)

// 8 bytes - matches D3D12_RAYTRACING_OPACITY_MICROMAP_DESC and VkMicromapTriangleEXT
struct OmmDescEntry
{
	uint32_t byteOffset = 0;
	uint16_t subdivisionLevel = 0;
	uint16_t format = 0; // 1 = OC1_2_State, 2 = OC1_4_State
};

// 12 bytes - matches nvrhi::rt::OpacityMicromapUsageCount, D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY and VkMicromapUsageEXT
struct OmmUsageEntry
{
	uint32_t count = 0;
	uint32_t subdivisionLevel = 0;
	uint32_t format = 0; // 1 = OC1_2_State, 2 = OC1_4_State
};

struct OmmPayloadHeader
{
	static constexpr uint32_t kMagic = 0x314D4D4F; // 'OMM1'
	static constexpr uint32_t kCurrentVersion = 1;

	uint32_t magic = kMagic;
	uint32_t version = kCurrentVersion;

	uint64_t contentHash = 0;          // 64-bit hash for fast runtime GPU deduplication

	uint16_t format = 1;              // 1 = OC1_2_State (1 bit/micro-tri), 2 = OC1_4_State (2 bits/micro-tri)
	uint16_t maxSubdivisionLevel = 6;

	uint32_t numTriangles = 0;
	uint32_t indexByteSize = 0;        // numTriangles * sizeof(uint16_t)

	uint32_t descArrayCount = 0;       // number of OmmDescEntry elements
	uint32_t descArrayByteSize = 0;    // descArrayCount * sizeof(OmmDescEntry)

	uint32_t descHistogramCount = 0;   // number of OmmUsageEntry elements for OMM array build
	uint32_t descHistogramByteSize = 0;

	uint32_t indexHistogramCount = 0;  // number of OmmUsageEntry elements for BLAS geometry attachment
	uint32_t indexHistogramByteSize = 0;

	uint32_t ommArrayByteSize = 0;     // Raw OMM bitstream size in bytes
	uint32_t reserved = 0;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return magic == kMagic && version == 1 && (format == 1 || format == 2);
	}
};

#pragma pack(pop)

struct OmmResource
{
	nvrhi::BufferHandle bitstreamBuffer;
	nvrhi::BufferHandle perOmmDescsBuffer;
	nvrhi::BufferHandle indexBuffer;
	nvrhi::rt::OpacityMicromapHandle opacityMicromap;
	std::vector<nvrhi::rt::OpacityMicromapUsageCount> indexHistogram;
	uint64_t contentHash = 0;
	// [remake] Format of indexBuffer as emitted by the GPU baker (R16_UINT for small meshes,
	// R32_UINT when the triangle count does not fit into 16 bits).
	nvrhi::Format indexFormat = nvrhi::Format::R16_UINT;
};

class OmmManager
{
public:
	// [remake] One geometry of a mesh that should receive a GPU-baked opacity micromap.
	struct GpuBakeRequest
	{
		nvrhi::IBuffer* indexBuffer = nullptr;
		uint64_t indexOffset = 0;      // byte offset of this geometry inside indexBuffer
		uint32_t indexCount = 0;
		uint32_t vertexCount = 0;
		nvrhi::IBuffer* texCoordBuffer = nullptr;
		uint64_t texCoordOffset = 0;   // byte offset of Texcoord0 inside one vertex
		uint32_t texCoordStride = 0;
		nvrhi::Format texCoordFormat = nvrhi::Format::R16_FLOAT;
		nvrhi::ITexture* alphaTexture = nullptr;
		float alphaCutoff = 0.5f;
		nvrhi::SamplerAddressMode sampleMode = nvrhi::SamplerAddressMode::Wrap;
	};

	OmmManager();
	// [remake] GpuBakeNvrhi is forward declared, so the deleter has to live in the .cpp.
	~OmmManager();

	[[nodiscard]] bool IsSupported() const noexcept { return m_IsSupported; }

	// [remake] [OMM] EnableGpuOmmBake: A/B switch so the same scene can be measured with and
	// without GPU-baked opacity micromaps.
	void SetGpuBakeEnabled(bool enabled) noexcept { m_GpuBakeEnabled = enabled; }
	[[nodiscard]] bool IsGpuBakeEnabled() const noexcept { return m_GpuBakeEnabled; }

	// [remake] Diagnostics accessors: queued / in-flight GPU bakes. Render thread only.
	[[nodiscard]] uint32_t GetPendingBakeCount() const noexcept { return static_cast<uint32_t>(m_PendingQueue.size()); }
	[[nodiscard]] uint32_t GetInFlightBakeCount() const noexcept { return static_cast<uint32_t>(m_InFlightBakes.size()); }

	// Retrieves cached or builds new GPU OMM resources for the given shape.
	// Multiple BSTriShape instances sharing the same baked OMM data reuse the same GPU buffers and OMM array.
	std::shared_ptr<OmmResource> GetOrCreate(RE::BSTriShape* triShape, nvrhi::ICommandList* commandList);

	// [remake] Queues an asynchronous GPU bake. Callers hand over a life token owned by the mesh:
	// the mesh is only touched again if the token still reports alive when the bake completes.
	void EnqueueGpuBake(BaseMesh* mesh, const eastl::shared_ptr<bool>& aliveToken, size_t geometryIndex, const GpuBakeRequest& request);

	// [remake] Finalizes bakes whose dispatching frame completed on the GPU and launches new ones
	// from the pending queue. Must be called with the frame command list open (SceneGraph::Update).
	void ProcessBakes(nvrhi::ICommandList* commandList);

private:
	struct Waiter
	{
		BaseMesh* mesh = nullptr;
		eastl::shared_ptr<bool> aliveToken;
		size_t geometryIndex = 0;
	};

	struct GpuBakeDesc
	{
		uint64_t hash = 0;
		// [remake] Native (D3D12/VK) handles identify the same geometry even when NVRHI wraps it
		// in a fresh per-mesh object, so deduplication survives mesh recreation.
		const void* nativeIndexBuffer = nullptr;
		const void* nativeTexCoordBuffer = nullptr;
		const void* nativeAlphaTexture = nullptr;
		nvrhi::BufferHandle indexBuffer = nullptr;
		uint64_t indexOffset = 0;
		uint32_t indexCount = 0;
		uint32_t vertexCount = 0;
		nvrhi::BufferHandle texCoordBuffer = nullptr;
		uint64_t texCoordOffset = 0;
		uint32_t texCoordStride = 0;
		nvrhi::Format texCoordFormat = nvrhi::Format::R16_FLOAT;
		nvrhi::TextureHandle alphaTexture = nullptr;
		float alphaCutoff = 0.5f;
		nvrhi::SamplerAddressMode sampleMode = nvrhi::SamplerAddressMode::Wrap;
		// Keep the input resources alive through queueing and dispatch.
		nvrhi::BufferHandle validationBuffer;
		uint64_t validationFrame = 0;
		eastl::vector<Waiter> waiters;
	};

	struct InFlightBake
	{
		GpuBakeDesc desc;
		uint64_t dispatchFrame = 0;
		nvrhi::Format indexFormat = nvrhi::Format::R16_UINT;
		nvrhi::BufferHandle ommArrayBuffer;
		nvrhi::BufferHandle ommDescBuffer;
		nvrhi::BufferHandle ommIndexBuffer;
		nvrhi::BufferHandle descHistogramBuffer;
		nvrhi::BufferHandle indexHistogramBuffer;
		nvrhi::BufferHandle postDispatchInfoBuffer;
		nvrhi::BufferHandle postDispatchStaging;
		nvrhi::BufferHandle descHistogramStaging;
		nvrhi::BufferHandle indexHistogramStaging;
		uint32_t postDispatchSize = 0;
		uint32_t descHistogramSize = 0;
		uint32_t indexHistogramSize = 0;
	};

	static uint64_t ComputeBakeHash(const GpuBakeDesc& desc);
	// [remake] Hash equality is not enough: verify the whole key before sharing a bake between meshes.
	static bool SameBakeKey(const GpuBakeDesc& a, const GpuBakeDesc& b) noexcept;
	void FinalizeCompletedBakes(nvrhi::ICommandList* commandList);
	void LaunchPendingBakes(nvrhi::ICommandList* commandList);
	bool QueueValidation(GpuBakeDesc& desc, nvrhi::ICommandList* commandList);
	bool ValidateWorkload(GpuBakeDesc& desc);
	bool StartBake(const GpuBakeDesc& desc, nvrhi::ICommandList* commandList);
	void AttachResult(const GpuBakeDesc& desc, const std::shared_ptr<OmmResource>& resource);
	void LogStats();

	bool m_IsSupported = false;
	bool m_GpuBakeEnabled = true;

	bool m_LoggedUnsupportedBake = false;

	mutable std::mutex m_CacheMutex;
	// [remake] Meshes own GPU resources; the cache does not extend their lifetime.
	ankerl::unordered_dense::map<uint64_t, std::weak_ptr<OmmResource>> m_Cache;
	uint32_t m_CacheInsertionsSinceSweep = 0;

	// [remake] GPU bake pipeline (lazy: compiling the baker pipelines costs ~100 ms once).
	std::unique_ptr<omm::GpuBakeNvrhi> m_GpuBaker;

	// [remake] Deduplicated GPU bakes: pending (waiting for a free budget slot), in flight
	// (dispatched, results read back once the dispatching frame completed on the GPU) and cache.
	eastl::vector<GpuBakeDesc> m_PendingQueue;
	eastl::vector<InFlightBake> m_InFlightBakes;
	ankerl::unordered_dense::map<uint64_t, std::weak_ptr<OmmResource>> m_GpuCache;

	uint32_t m_BakedTotal = 0;
	uint32_t m_CachedHits = 0;
	uint32_t m_SkippedTotal = 0;
	uint32_t m_OverBudget = 0;
	uint32_t m_InvalidInput = 0;
	uint32_t m_Cancelled = 0;

	// [remake] Micro-triangle coverage from the baker's PostDispatchInfo: fully determined
	// (opaque/transparent) micro-tris skip EvaluateCandidateAlpha at ray tracing time.
	uint64_t m_MicroTriOpaque = 0;
	uint64_t m_MicroTriTransparent = 0;
	uint64_t m_MicroTriUnknown = 0;
	uint64_t m_LastStatsFrame = 0;
};
