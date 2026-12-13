// [remake] Asynchronous GPU opacity-micromap baking (NVIDIA OMM SDK + omm-gpu-nvrhi).
//
// A bake is dispatched into the frame command list, then read back only after the frame that
// recorded it completed on the GPU (Renderer::GetCompletedFrameIndex). That keeps mapBuffer()
// off the critical path and avoids stalling while a new cell streams in.

#include "Core/OmmManager.h"
#include "Core/Mesh/BaseMesh.h"
#include "Core/BLASManager.h"
#include "Renderer.h"
#include "DeveloperSettings.h"

#include <algorithm>
#include <cmath>
#include <DirectXPackedVector.h>
#include <bit>
#include <cstring>
#include <format>

#include <omm-gpu-nvrhi.h>

namespace
{
	// Upper bound on bakes started in one frame: bounds the CPU cost of the pre-dispatch queries
	// while a new cell streams in. [remake] Lowered from 8: every dispatch allocates a binding set
	// with the OMM static samplers, so a smaller batch keeps the descriptor heaps stable.
	// [remake] One bake per frame: the pre-dispatch + dispatch chain of a large mesh is the only
	// remaining source of long GPU stalls (observed 2428 ms -> Device Removed).
	constexpr uint32_t kMaxGpuBakesPerFrame = 1;

	// [remake] Upper bound on unfinished bakes: 3 in-flight x 8 static samplers stays far below the
	// D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE limit (2048) even before Clear() releases them.
	constexpr uint32_t kMaxInFlightBakes = 3;

	// [remake] 4 levels: same silhouette quality with 4x smaller OMM arrays (better L2 residency).
	constexpr uint32_t kMaxSubdivisionLevel = 4;

	// Minimal buffer size accepted by the baker.
	constexpr size_t kMinBufferSize = 16;

	// omm_rasterize_cs loops over the texel bounding box of every micro triangle.
	// Triangle count alone does not bound that work for tiled or malformed UVs.
	enum class OmmWork { Accept, Invalid, OverBudget };

	OmmWork CheckOmmWork(const uint8_t* indices, const uint8_t* uv, uint32_t indexCount,
		uint32_t vertexCount, uint32_t stride, uint32_t width, uint32_t height)
	{
		constexpr uint64_t budget = 16ull * 1024 * 1024;
		constexpr uint64_t subdivisions = 1ull << kMaxSubdivisionLevel;
		uint64_t total = 0;
		for (uint32_t i = 0; i < indexCount; i += 3) {
			float u[3], v[3];
			for (uint32_t j = 0; j < 3; ++j) {
				uint16_t index, pair[2];
				std::memcpy(&index, indices + 2 * (i + j), sizeof(index));
				if (index >= vertexCount)
					return OmmWork::Invalid;
				std::memcpy(pair, uv + size_t(index) * stride, sizeof(pair));
				if ((pair[0] & 0x7c00u) == 0x7c00u || (pair[1] & 0x7c00u) == 0x7c00u)
					return OmmWork::Invalid;
				u[j] = DirectX::PackedVector::XMConvertHalfToFloat(pair[0]) * width;
				v[j] = DirectX::PackedVector::XMConvertHalfToFloat(pair[1]) * height;
				if (std::abs(u[j]) > 4194304.f || std::abs(v[j]) > 4194304.f)
					return OmmWork::OverBudget;
			}
			const auto span = [](const float (&a)[3]) {
				return uint64_t(std::ceil(std::max({a[0], a[1], a[2]}) - std::min({a[0], a[1], a[2]})));
			};
			const uint64_t w = span(u), h = span(v);
			// Each subdivision halves both spans. Two extra texels per axis
			// cover floor/ceil rounding at the worst supported subdivision.
			total += (w + 2 * subdivisions) * (h + 2 * subdivisions);
			if (total > budget || w > 8192 || h > 8192 || w * h > 4194304)
				return OmmWork::OverBudget;
		}
		return OmmWork::Accept;
	}

	uint64_t HashCombine(uint64_t seed, uint64_t value)
	{
		seed ^= value + 0x9E3779B97F4A7C15ull + (seed << 6) + (seed >> 2);
		return seed;
	}

	uint64_t HashFloat(uint64_t seed, float value)
	{
		return HashCombine(seed, static_cast<uint64_t>(std::bit_cast<uint32_t>(value)));
	}

}

namespace
{
	// [remake] Native API pointers: NVRHI re-creates per-mesh wrapper objects for the same D3D12/VK
	// resource, so hashing the wrappers produced a fresh bake for every mesh (cached=0).
	const void* GetNativeTexturePointer(nvrhi::ITexture* texture)
	{
		if (!texture)
			return nullptr;

		// [remake] D3D12 resource pointer; the CERT renderer path is D3D12-only.
		const nvrhi::ObjectType objectType = nvrhi::ObjectTypes::D3D12_Resource;
		const void* native = texture->getNativeObject(objectType);
		return native ? native : texture;
	}
}

uint64_t OmmManager::ComputeBakeHash(const GpuBakeDesc& desc)
{
	uint64_t h = 14695981039346656037ull;
	h = HashCombine(h, reinterpret_cast<uintptr_t>(desc.nativeIndexBuffer));
	h = HashCombine(h, desc.indexOffset);
	h = HashCombine(h, desc.indexCount);
	h = HashCombine(h, desc.vertexCount);
	h = HashCombine(h, reinterpret_cast<uintptr_t>(desc.nativeTexCoordBuffer));
	h = HashCombine(h, desc.texCoordOffset);
	h = HashCombine(h, desc.texCoordStride);
	h = HashCombine(h, static_cast<uint64_t>(desc.texCoordFormat));
	h = HashCombine(h, reinterpret_cast<uintptr_t>(desc.nativeAlphaTexture));
	h = HashFloat(h, desc.alphaCutoff);
	h = HashCombine(h, static_cast<uint64_t>(desc.sampleMode));
	h = HashCombine(h, static_cast<uint64_t>(kMaxSubdivisionLevel));
	return h;
}

bool OmmManager::SameBakeKey(const GpuBakeDesc& a, const GpuBakeDesc& b) noexcept
{
	return a.nativeIndexBuffer == b.nativeIndexBuffer &&
	       a.indexOffset == b.indexOffset &&
	       a.indexCount == b.indexCount &&
	       a.vertexCount == b.vertexCount &&
	       a.nativeTexCoordBuffer == b.nativeTexCoordBuffer &&
	       a.texCoordOffset == b.texCoordOffset &&
	       a.texCoordStride == b.texCoordStride &&
	       a.texCoordFormat == b.texCoordFormat &&
	       a.nativeAlphaTexture == b.nativeAlphaTexture &&
	       a.alphaCutoff == b.alphaCutoff &&
	       a.sampleMode == b.sampleMode;
}

void OmmManager::EnqueueGpuBake(BaseMesh* mesh, const eastl::shared_ptr<bool>& aliveToken, size_t geometryIndex, const GpuBakeRequest& request)
{
	if (!m_IsSupported || !m_GpuBakeEnabled || !mesh || !aliveToken ||
		!request.indexBuffer || !request.texCoordBuffer || !request.alphaTexture ||
		request.indexCount < 3 || request.texCoordStride == 0) {
		++m_SkippedTotal;
		return;
	}

	GpuBakeDesc desc;
	desc.nativeIndexBuffer = GetNativeBufferPointer(request.indexBuffer);
	desc.nativeTexCoordBuffer = GetNativeBufferPointer(request.texCoordBuffer);
	desc.nativeAlphaTexture = GetNativeTexturePointer(request.alphaTexture);
	desc.indexBuffer = request.indexBuffer;
	desc.indexOffset = request.indexOffset;
	desc.indexCount = request.indexCount;
	desc.vertexCount = request.vertexCount;
	desc.texCoordBuffer = request.texCoordBuffer;
	desc.texCoordOffset = request.texCoordOffset;
	desc.texCoordStride = request.texCoordStride;
	desc.texCoordFormat = request.texCoordFormat;
	desc.alphaTexture = request.alphaTexture;
	desc.alphaCutoff = request.alphaCutoff;
	desc.sampleMode = request.sampleMode;
	desc.hash = ComputeBakeHash(desc);

	if (desc.hash == 0)
		desc.hash = 1; // zero is reserved for "no hash" in the payload path

	Waiter waiter;
	waiter.mesh = mesh;
	waiter.aliveToken = aliveToken;
	waiter.geometryIndex = geometryIndex;

	// Already baked: attach immediately and ask the owner to rebuild its BLAS this frame.
	{
		auto it = m_GpuCache.find(desc.hash);
		if (it != m_GpuCache.end()) {
			if (auto resource = it->second.lock()) {
				++m_CachedHits;
				mesh->AttachOmmResource(geometryIndex, resource);
				mesh->MarkDirty(DirtyFlags::Mesh);
				mesh->CommitDirtyFlags();
				return;
			}
			m_GpuCache.erase(it);
		}
	}

	// Same geometry already queued or in flight: only register another waiter.
	for (auto& pending : m_PendingQueue) {
		if (pending.hash == desc.hash && SameBakeKey(pending, desc)) {
			pending.waiters.push_back(waiter);
			return;
		}
	}
	for (auto& inFlight : m_InFlightBakes) {
		if (inFlight.desc.hash == desc.hash && SameBakeKey(inFlight.desc, desc)) {
			inFlight.desc.waiters.push_back(waiter);
			return;
		}
	}

	// [remake] Log the first unique bake keys so it is visible from the log whether tree
	// instances really share native buffers (deduplication) or every mesh bakes separately.
	{
		static uint32_t s_loggedKeys = 0;
		if (s_loggedKeys < 5) {
			++s_loggedKeys;
			logger::debug("[OMM] bake key nativeIB={} nativeVB={} nativeTex={} tris={} hash=0x{:016X}",
				desc.nativeIndexBuffer, desc.nativeTexCoordBuffer, desc.nativeAlphaTexture,
				desc.indexCount / 3, desc.hash);
		}
	}

	desc.waiters.push_back(waiter);
	m_PendingQueue.push_back(std::move(desc));
}

void OmmManager::ProcessBakes(nvrhi::ICommandList* commandList)
{
	if (!m_IsSupported || !commandList)
		return;

	FinalizeCompletedBakes(commandList);

	if (m_GpuBakeEnabled)
		LaunchPendingBakes(commandList);

	const uint64_t frame = Renderer::GetSingleton()->GetFrameIndex();
	if (frame - m_LastStatsFrame >= 240) {
		m_LastStatsFrame = frame;
		LogStats();
	}
}

void OmmManager::LogStats()
{
	if (m_BakedTotal == 0 && m_CachedHits == 0 && m_SkippedTotal == 0 && m_PendingQueue.empty() && m_InFlightBakes.empty())
		return;

	// [remake] knownPct: share of micro-triangles the baker resolved as fully opaque/transparent,
	// i.e. triangles that no longer need EvaluateCandidateAlpha at trace time.
	const uint64_t covered = m_MicroTriOpaque + m_MicroTriTransparent;
	const uint64_t microTotal = covered + m_MicroTriUnknown;
	const double knownPct = microTotal > 0 ? 100.0 * static_cast<double>(covered) / static_cast<double>(microTotal) : 0.0;

	logger::info("[OMM] baked={} cached={} pending={} inFlight={} skipped={} overBudget={} invalid={} cancelled={} knownPct={:.1f}%",
		m_BakedTotal, m_CachedHits, m_PendingQueue.size(), m_InFlightBakes.size(), m_SkippedTotal, m_OverBudget, m_InvalidInput, m_Cancelled, knownPct);
}

bool OmmManager::QueueValidation(GpuBakeDesc& desc, nvrhi::ICommandList* commandList)
{
	// The SDK reads R16 indices and one aligned DWORD per half2 UV. Validate
	// ranges before issuing even the staging copies, including the last raw load.
	const auto& ib = desc.indexBuffer->getDesc();
	const auto& vb = desc.texCoordBuffer->getDesc();
	const uint64_t indexBytes = uint64_t(desc.indexCount) * sizeof(uint16_t);
	const uint64_t stride = desc.texCoordStride;
	if (!desc.vertexCount || desc.vertexCount > 65536 || desc.indexCount % 3 ||
		ib.format != nvrhi::Format::R16_UINT || desc.texCoordFormat != nvrhi::Format::R16_FLOAT ||
		stride < 4 || stride > 256 || stride % 4 || desc.indexOffset % 2 || desc.texCoordOffset % 4 ||
		desc.indexOffset > UINT32_MAX || desc.texCoordOffset > UINT32_MAX ||
		!std::isfinite(desc.alphaCutoff))
		return false;
	const uint64_t uvBytes = (desc.vertexCount - 1) * stride + 4;
	if (desc.indexOffset + indexBytes > std::min<uint64_t>(ib.byteSize & ~3ull, UINT32_MAX) ||
		desc.texCoordOffset + uvBytes > std::min<uint64_t>(vb.byteSize, UINT32_MAX))
		return false;

	const uint64_t uvStart = (indexBytes + 3) & ~3ull;
	desc.validationBuffer = Renderer::GetSingleton()->GetDevice()->createBuffer(nvrhi::BufferDesc()
		.setByteSize(uvStart + uvBytes)
		.setCpuAccess(nvrhi::CpuAccessMode::Read)
		.enableAutomaticStateTracking(nvrhi::ResourceStates::Common)
		.setDebugName("OMM input validation"));
	if (!desc.validationBuffer)
		return false;
	commandList->copyBuffer(desc.validationBuffer, 0, desc.indexBuffer, desc.indexOffset, indexBytes);
	commandList->copyBuffer(desc.validationBuffer, uvStart, desc.texCoordBuffer, desc.texCoordOffset, uvBytes);
	desc.validationFrame = Renderer::GetSingleton()->GetFrameIndex();
	return true;
}

bool OmmManager::ValidateWorkload(GpuBakeDesc& desc)
{
	auto* device = Renderer::GetSingleton()->GetDevice();
	auto* data = static_cast<const uint8_t*>(device->mapBuffer(desc.validationBuffer, nvrhi::CpuAccessMode::Read));
	if (!data) {
		++m_InvalidInput;
		return false;
	}
	const auto& tex = desc.alphaTexture->getDesc();
	const auto uvStart = (size_t(desc.indexCount) * 2 + 3) & ~size_t(3);
	const auto result = CheckOmmWork(data, data + uvStart, desc.indexCount, desc.vertexCount,
		desc.texCoordStride, tex.width, tex.height);
	device->unmapBuffer(desc.validationBuffer);
	desc.validationBuffer = nullptr;
	if (result == OmmWork::Accept)
		return true;
	if (result == OmmWork::OverBudget)
		++m_OverBudget;
	else
		++m_InvalidInput;
	if (m_OverBudget + m_InvalidInput <= 12)
		logger::info("[OMM] fallback={} tris={} texture={}x{} hash=0x{:016X}",
			result == OmmWork::OverBudget ? "texel-budget" : "invalid-index-or-uv",
			desc.indexCount / 3, tex.width, tex.height, desc.hash);
	return false;
}

void OmmManager::LaunchPendingBakes(nvrhi::ICommandList* commandList)
{
	if (m_PendingQueue.empty())
		return;

	const auto completed = Renderer::GetSingleton()->GetCompletedFrameIndex();
	uint32_t checked = 0, staged = 0, outstanding = 0, launched = 0;
	for (size_t i = 0; i < m_PendingQueue.size();) {
		auto& desc = m_PendingQueue[i];
		const bool live = std::any_of(desc.waiters.begin(), desc.waiters.end(), [](const Waiter& w) {
			return w.mesh && w.aliveToken && *w.aliveToken;
		});
		if (!live) {
			++m_Cancelled;
		} else if (!desc.validationBuffer) {
			if (staged || outstanding >= kMaxInFlightBakes)
				break;
			++staged;
			if (QueueValidation(desc, commandList)) {
				++i;
				continue;
			}
			++m_InvalidInput;
		} else if (desc.validationFrame > completed || checked >= kMaxGpuBakesPerFrame ||
			m_InFlightBakes.size() >= kMaxInFlightBakes) {
			++outstanding;
			++i;
			continue;
		} else {
			++checked;
			if (ValidateWorkload(desc) && StartBake(desc, commandList))
				++launched;
		}
		m_PendingQueue.erase(m_PendingQueue.begin() + static_cast<ptrdiff_t>(i));
	}
	m_SkippedTotal += checked - launched;
	if (launched && m_GpuBaker)
		m_GpuBaker->Clear();
}

void OmmManager::AttachResult(const GpuBakeDesc& desc, const std::shared_ptr<OmmResource>& resource)
{
	uint32_t attached = 0;
	for (const auto& waiter : desc.waiters) {
		if (!waiter.mesh || !waiter.aliveToken || !*waiter.aliveToken)
			continue;

		waiter.mesh->AttachOmmResource(waiter.geometryIndex, resource);
		waiter.mesh->MarkDirty(DirtyFlags::Mesh);
		waiter.mesh->CommitDirtyFlags();
		++attached;
	}

	logger::debug("[OMM] baked hash=0x{:016X} indexFormat={} waiters={} attached={}",
		desc.hash, static_cast<uint32_t>(resource->indexFormat), desc.waiters.size(), attached);
}

void OmmManager::FinalizeCompletedBakes(nvrhi::ICommandList* commandList)
{
	if (m_InFlightBakes.empty())
		return;

	auto* renderer = Renderer::GetSingleton();
	auto* device = renderer->GetDevice();
	if (!device)
		return;

	const uint64_t completed = renderer->GetCompletedFrameIndex();

	for (size_t i = 0; i < m_InFlightBakes.size();) {
		auto& bake = m_InFlightBakes[i];
		if (bake.dispatchFrame > completed) {
			++i;
			continue;
		}

		// Readback is non-blocking: the dispatching frame already completed on the GPU.
		void* postInfoData = device->mapBuffer(bake.postDispatchStaging, nvrhi::CpuAccessMode::Read);
		void* descHistoData = device->mapBuffer(bake.descHistogramStaging, nvrhi::CpuAccessMode::Read);
		void* indexHistoData = device->mapBuffer(bake.indexHistogramStaging, nvrhi::CpuAccessMode::Read);

		if (!postInfoData || !descHistoData || !indexHistoData) {
			if (postInfoData)
				device->unmapBuffer(bake.postDispatchStaging);
			if (descHistoData)
				device->unmapBuffer(bake.descHistogramStaging);
			if (indexHistoData)
				device->unmapBuffer(bake.indexHistogramStaging);
			++i; // retry next frame
			continue;
		}

		omm::GpuBakeNvrhi::PostDispatchInfo postInfo{};
		omm::GpuBakeNvrhi::ReadPostDispatchInfo(postInfoData, bake.postDispatchSize, postInfo);

		std::vector<nvrhi::rt::OpacityMicromapUsageCount> descHistogram;
		std::vector<nvrhi::rt::OpacityMicromapUsageCount> indexHistogram;
		omm::GpuBakeNvrhi::ReadUsageDescBuffer(descHistoData, bake.descHistogramSize, descHistogram);
		omm::GpuBakeNvrhi::ReadUsageDescBuffer(indexHistoData, bake.indexHistogramSize, indexHistogram);

		device->unmapBuffer(bake.postDispatchStaging);
		device->unmapBuffer(bake.descHistogramStaging);
		device->unmapBuffer(bake.indexHistogramStaging);

		// [remake] Coverage telemetry: accumulate micro-triangle classification of every finalized bake.
		m_MicroTriOpaque += postInfo.ommTotalOpaqueCount;
		m_MicroTriTransparent += postInfo.ommTotalTransparentCount;
		m_MicroTriUnknown += postInfo.ommTotalUnknownCount;

		GpuBakeDesc desc = std::move(bake.desc);
		const nvrhi::Format indexFormat = bake.indexFormat;
		nvrhi::BufferHandle ommArrayBuffer = bake.ommArrayBuffer;
		nvrhi::BufferHandle ommDescBuffer = bake.ommDescBuffer;
		nvrhi::BufferHandle ommIndexBuffer = bake.ommIndexBuffer;

		m_InFlightBakes.erase(m_InFlightBakes.begin() + static_cast<ptrdiff_t>(i));

		const bool hasLiveWaiter = std::any_of(desc.waiters.begin(), desc.waiters.end(), [](const Waiter& waiter) {
			return waiter.mesh && waiter.aliveToken && *waiter.aliveToken;
		});
		if (!hasLiveWaiter) {
			++m_SkippedTotal;
			continue;
		}

		// Everything opaque/transparent: the baker produced only special indices, so there is no
		// micromap array to attach. The BLAS keeps testing alpha through the index buffer.
		if (postInfo.ommArrayBufferSize == 0 || descHistogram.empty()) {
			++m_SkippedTotal;
			logger::debug("[OMM] bake hash=0x{:016X} produced no micromap array (opaque={} transparent={})",
				desc.hash, postInfo.ommTotalFullyOpaqueCount, postInfo.ommTotalFullyTransparentCount);
			continue;
		}

		nvrhi::rt::OpacityMicromapDesc ommDesc;
		ommDesc.debugName = std::format("OMM_GPU_{:016X}", desc.hash);
		ommDesc.flags = nvrhi::rt::OpacityMicromapBuildFlags::FastTrace;
		ommDesc.inputBuffer = ommArrayBuffer;
		ommDesc.inputBufferOffset = 0;
		ommDesc.perOmmDescs = ommDescBuffer;
		ommDesc.perOmmDescsOffset = 0;
		ommDesc.counts = descHistogram;

		auto opacityMicromap = device->createOpacityMicromap(ommDesc);
		if (!opacityMicromap) {
			++m_SkippedTotal;
			logger::error("[OMM] createOpacityMicromap failed for GPU bake 0x{:016X}", desc.hash);
			continue;
		}

		commandList->buildOpacityMicromap(opacityMicromap, ommDesc);

		auto resource = std::make_shared<OmmResource>();
		resource->bitstreamBuffer = ommArrayBuffer;
		resource->perOmmDescsBuffer = ommDescBuffer;
		resource->indexBuffer = ommIndexBuffer;
		resource->opacityMicromap = opacityMicromap;
		resource->indexHistogram = std::move(indexHistogram);
		resource->contentHash = desc.hash;
		resource->indexFormat = indexFormat;

		m_GpuCache[desc.hash] = resource;
		++m_BakedTotal;

		AttachResult(desc, resource);
	}
}

bool OmmManager::StartBake(const GpuBakeDesc& desc, nvrhi::ICommandList* commandList)
{
	auto* renderer = Renderer::GetSingleton();
	auto* device = renderer->GetDevice();
	if (!device)
		return false;

	if (!m_GpuBaker) {
		const omm::GpuBakeNvrhi::MessageCallback callback = [](omm::MessageSeverity severity, const char* message) {
			const char* text = message ? message : "";
			switch (severity) {
			case omm::MessageSeverity::Error:
			case omm::MessageSeverity::Fatal:
				logger::error("[OMM] {}", text);
				break;
			case omm::MessageSeverity::PerfWarning:
				logger::warn("[OMM] {}", text);
				break;
			default:
				logger::info("[OMM] {}", text);
				break;
			}
		};

		m_GpuBaker = omm::GpuBakeNvrhi::Create(device, nvrhi::CommandListHandle(commandList), false, nullptr, callback);
		if (!m_GpuBaker) {
			logger::error("[OMM] failed to create the GPU bake pipeline");
			return false;
		}
		logger::info("[OMM] GPU bake pipeline initialized");
	}

	omm::GpuBakeNvrhi::Input input;
	input.operation = omm::GpuBakeNvrhi::Operation::SetupAndBake;
	input.alphaTexture = nvrhi::TextureHandle(desc.alphaTexture);
	input.alphaTextureChannel = 3;
	input.alphaCutoff = desc.alphaCutoff;
	input.bilinearFilter = true;
	input.sampleMode = desc.sampleMode;
	input.texCoordFormat = desc.texCoordFormat;
	input.texCoordBuffer = nvrhi::BufferHandle(desc.texCoordBuffer);
	input.texCoordBufferOffsetInBytes = static_cast<uint32_t>(desc.texCoordOffset);
	input.texCoordStrideInBytes = desc.texCoordStride;
	input.indexBuffer = nvrhi::BufferHandle(desc.indexBuffer);
	// Keep the raw SRV DWORD-aligned, including submeshes that start on an odd index.
	input.indexOffset = static_cast<uint32_t>(desc.indexOffset / sizeof(uint16_t));
	input.indexBufferOffsetInBytes = 0;
	input.numIndices = desc.indexCount;
	input.maxSubdivisionLevel = kMaxSubdivisionLevel;
	input.dynamicSubdivisionScale = 0.5f;
	input.format = nvrhi::rt::OpacityMicromapFormat::OC1_4_State;
	input.enableStats = true;
	input.enableSpecialIndices = true;
	// [remake] Compute-only dispatch chain: no indirect/AS work per bake, which keeps each
	// frame's GPU submission short enough to avoid a TDR while streaming a forest cell.
	input.computeOnly = true;
	// MB_256 scratch: one pass instead of hundreds of batched dispatches per mesh.
	input.minimalMemoryMode = false;

	omm::GpuBakeNvrhi::PreDispatchInfo info{};
	m_GpuBaker->GetPreDispatchInfo(input, info);

	// NVRHI derives a 2-byte stride for every non-32-bit OMM index format, so request 32-bit
	// indices whenever the baker would pick the 8-bit format.
	if (info.ommIndexFormat == nvrhi::Format::R8_UINT) {
		input.force32BitIndices = true;
		m_GpuBaker->GetPreDispatchInfo(input, info);
	}

	if (info.ommIndexBufferSize == 0 || info.ommPostDispatchInfoBufferSize < sizeof(omm::GpuBakeNvrhi::PostDispatchInfo)) {
		logger::warn("[OMM] baker returned an empty dispatch for hash=0x{:016X}", desc.hash);
		return false;
	}

	InFlightBake bake;
	bake.desc = desc;
	bake.indexFormat = info.ommIndexFormat;
	bake.postDispatchSize = static_cast<uint32_t>(info.ommPostDispatchInfoBufferSize);
	bake.descHistogramSize = static_cast<uint32_t>(info.ommDescArrayHistogramSize);
	bake.indexHistogramSize = static_cast<uint32_t>(info.ommIndexHistogramSize);

	auto makeUav = [device](size_t byteSize, const char* name) {
		return device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(std::max(byteSize, kMinBufferSize))
			.setCanHaveUAVs(true)
			.setCanHaveRawViews(true)
			.enableAutomaticStateTracking(nvrhi::ResourceStates::Common)
			.setDebugName(name));
	};
	auto makeReadback = [device](size_t byteSize, const char* name) {
		return device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(std::max(byteSize, kMinBufferSize))
			.setCpuAccess(nvrhi::CpuAccessMode::Read)
			.enableAutomaticStateTracking(nvrhi::ResourceStates::Common)
			.setDebugName(name));
	};

	bake.ommArrayBuffer = makeUav(info.ommArrayBufferSize, "OMM GPU Array");
	bake.ommDescBuffer = makeUav(info.ommDescBufferSize, "OMM GPU Descs");
	bake.ommIndexBuffer = makeUav(info.ommIndexBufferSize, "OMM GPU Indices");
	bake.descHistogramBuffer = makeUav(info.ommDescArrayHistogramSize, "OMM GPU Desc Histogram");
	bake.indexHistogramBuffer = makeUav(info.ommIndexHistogramSize, "OMM GPU Index Histogram");
	bake.postDispatchInfoBuffer = makeUav(info.ommPostDispatchInfoBufferSize, "OMM GPU Post Dispatch Info");

	bake.postDispatchStaging = makeReadback(info.ommPostDispatchInfoBufferSize, "OMM GPU Post Dispatch Info (readback)");
	bake.descHistogramStaging = makeReadback(info.ommDescArrayHistogramSize, "OMM GPU Desc Histogram (readback)");
	bake.indexHistogramStaging = makeReadback(info.ommIndexHistogramSize, "OMM GPU Index Histogram (readback)");

	if (!bake.ommArrayBuffer || !bake.ommDescBuffer || !bake.ommIndexBuffer ||
		!bake.descHistogramBuffer || !bake.indexHistogramBuffer || !bake.postDispatchInfoBuffer ||
		!bake.postDispatchStaging || !bake.descHistogramStaging || !bake.indexHistogramStaging) {
		logger::error("[OMM] failed to allocate bake buffers for hash=0x{:016X}", desc.hash);
		return false;
	}

	omm::GpuBakeNvrhi::Buffers buffers;
	buffers.ommArrayBuffer = bake.ommArrayBuffer;
	buffers.ommDescBuffer = bake.ommDescBuffer;
	buffers.ommIndexBuffer = bake.ommIndexBuffer;
	buffers.ommDescArrayHistogramBuffer = bake.descHistogramBuffer;
	buffers.ommIndexHistogramBuffer = bake.indexHistogramBuffer;
	buffers.ommPostDispatchInfoBuffer = bake.postDispatchInfoBuffer;

	m_GpuBaker->Dispatch(nvrhi::CommandListHandle(commandList), input, buffers);

	commandList->copyBuffer(bake.postDispatchStaging, 0, bake.postDispatchInfoBuffer, 0, bake.postDispatchSize);
	commandList->copyBuffer(bake.descHistogramStaging, 0, bake.descHistogramBuffer, 0, bake.descHistogramSize);
	commandList->copyBuffer(bake.indexHistogramStaging, 0, bake.indexHistogramBuffer, 0, bake.indexHistogramSize);

	bake.dispatchFrame = renderer->GetFrameIndex();
	m_InFlightBakes.push_back(std::move(bake));
	return true;
}
