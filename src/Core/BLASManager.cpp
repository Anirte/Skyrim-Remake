#include "Core/BLASManager.h"
#include "Renderer.h"
#include "Utils/GpuBarriers.h"
#include "Utils/GpuVaTrace.h"
#include "Utils/AftermathCrashDump.h"
#include "Utils/GpuBreadcrumbs.h"
#include "Scene.h"
#include "SceneGraph.h"

#include <nvrhi/utils.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <format>

namespace
{
	// [remake] Diagnostics: per-BLASResource instance counter (distinguishes objects that share a
	// debug name, e.g. rebuilt shared BLASes of one cluster).
	std::atomic<uint64_t> s_NextResourceInstance{ 1 };

	bool IsDiagName(const char* a_name)
	{
		return a_name && std::string(a_name).find("FF00133D") != std::string::npos;
	}

	void InitResourceDiag(BLASResource& a_resource)
	{
		a_resource.m_InstanceId = s_NextResourceInstance.fetch_add(1, std::memory_order_relaxed);
		const std::string key = std::format("{}#res{}", a_resource.m_DebugName.c_str(), a_resource.m_InstanceId);
		a_resource.m_TraceId = GpuVaTrace::StableId(key.c_str());
	}
}

BLASResource::~BLASResource()
{
	// [remake] Diagnostics: catch any BLAS handle released without passing through
	// BLASManager::EnqueueRelease/ProcessPendingReleases.
	if (m_BLAS && IsDiagName(m_DebugName.c_str())) {
		logger::warn("[BlasDiag] BLASResource destroyed DIRECTLY name='{}' res=#{} va=0x{:X} size={} shared={} frame={}",
			m_DebugName.c_str(), m_InstanceId, m_BLAS->getDeviceAddress(), m_BLAS->getBufferSize(),
			m_IsShared ? 1 : 0, GpuBreadcrumbs::FrameCounter().load(std::memory_order_relaxed));
	}
}

void* GetNativeBufferPointer(nvrhi::IBuffer* buffer) noexcept
{
		if (!buffer)
			return nullptr;

		auto* renderer = Renderer::GetSingleton();
		if (renderer && renderer->IsVulkan()) {
			void* p = buffer->getNativeObject(nvrhi::ObjectTypes::VK_Buffer);
			return p ? p : buffer;
		}

		void* p = buffer->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource);
		return p ? p : buffer;
	}

	void BLASResource::SetGeometries(const std::vector<nvrhi::rt::GeometryDesc>& descs)
	{
		m_GeometryDescs = descs;
		for (auto& geometry : m_GeometryDescs) {
			if (geometry.geometryType != nvrhi::rt::GeometryType::Triangles)
				continue;
			auto& tris = geometry.geometryData.triangles;
			if (!tris.opacityMicromap)
				continue;
			m_OmmRefs.emplace_back(tris.opacityMicromap);
			if (tris.numOmmUsageCounts && tris.pOmmUsageCounts) {
				auto& usage = m_OmmUsages.emplace_back(tris.pOmmUsageCounts,
					tris.pOmmUsageCounts + tris.numOmmUsageCounts);
				tris.pOmmUsageCounts = usage.data();
			}
		}
	}

	BLASManager::BLASManager(nvrhi::IDevice* device)
		: m_Device(device)
	{
		m_StagedTransforms.reserve(256);
		m_TransformRefCounts.reserve(256);

		m_TransformBufferCapacity = kInitialSharedTransforms;
		m_SharedTransformBuffer = CreateTransformBuffer(m_TransformBufferCapacity);
	}

	nvrhi::BufferHandle BLASManager::CreateTransformBuffer(uint32_t capacity) const
	{
		auto desc = nvrhi::BufferDesc()
			.setByteSize(static_cast<uint64_t>(capacity) * sizeof(float3x4))
			.setCanHaveRawViews(true)
			.setIsAccelStructBuildInput(true)
			// [remake] Automatic state tracking (NOT keepInitialState): FlushTransforms writeBuffer
			// must transition AccelStructBuildInput -> CopyDest -> AccelStructBuildInput. With
			// keepInitialState the copy was recorded into a build-input-state resource with no
			// transition, racing in-flight BLAS builds of the previous frame (inter-frame hazard).
			.enableAutomaticStateTracking(nvrhi::ResourceStates::AccelStructBuildInput)
			.setDebugName("BLASManager SharedTransforms");

		return m_Device->createBuffer(desc);
	}

	eastl::shared_ptr<BLASResource> BLASManager::GetOrCreateSharedBLAS(
		const BLASKey& key,
		const std::vector<nvrhi::rt::GeometryDesc>& descs,
		nvrhi::rt::AccelStructBuildFlags buildFlags,
		const std::vector<nvrhi::BufferHandle>& bufferRefs,
		const eastl::string& debugName)
	{
		const auto frameIndex = Renderer::GetSingleton()->GetFrameIndex();

		{
			std::shared_lock lock(m_CacheMutex);
			auto it = m_SharedCache.find(key);
			if (it != m_SharedCache.end()) {
				it->second->m_LastUsedFrame = frameIndex;
				if (IsDiagName(debugName.c_str())) {
					logger::warn("[BlasDiag] shared CACHE HIT name='{}' res=#{} key=0x{:X} va=0x{:X} size={} frame={}",
						debugName.c_str(), it->second->m_InstanceId, key.hash,
						it->second->m_BLAS ? it->second->m_BLAS->getDeviceAddress() : 0,
						it->second->m_BLAS ? it->second->m_BLAS->getBufferSize() : 0, frameIndex);
				}
				return it->second;
			}
		}

		std::unique_lock lock(m_CacheMutex);
		auto it = m_SharedCache.find(key);
		if (it != m_SharedCache.end()) {
			it->second->m_LastUsedFrame = frameIndex;
			return it->second;
		}

		auto resource = eastl::make_shared<BLASResource>();
		resource->m_Key = key;
		resource->SetGeometries(descs);
		resource->m_BuildFlags = buildFlags;
		resource->m_BufferRefs = bufferRefs;
		resource->m_DebugName = debugName;
		resource->m_LastUsedFrame = frameIndex;
		resource->m_IsShared = true;
		resource->m_IsDirty = true;
		resource->m_IsUpdatable = false;
		InitResourceDiag(*resource);
		if (IsDiagName(debugName.c_str())) {
			logger::warn("[BlasDiag] shared CACHE MISS name='{}' res=#{} key=0x{:X} baseForm={:08X} geoms={} flags=0x{:X}",
				debugName.c_str(), resource->m_InstanceId, key.hash, key.baseFormID,
				key.geometries.size(), key.buildFlags);
			for (size_t i = 0; i < key.geometries.size(); ++i) {
				const auto& g = key.geometries[i];
				logger::warn("[BlasDiag]   geom[{}] idxBuf={} idxOff={} idxCount={} vtxBuf={} vtxOff={} vtxCount={} stride={} flags=0x{:X} rel={} omm=0x{:X}",
					i, g.nativeIndexBuffer, g.indexOffset, g.indexCount, g.nativeVertexBuffer, g.vertexOffset,
					g.vertexCount, g.vertexStride, g.geometryFlags, g.hasRelativeTransform ? 1 : 0, g.ommHash);
			}
		}

		// Give every transformed geometry a slot in the shared transform buffer. Only the offset is
		// stored here; BuildResource binds the buffer itself, since it can be replaced when it grows.
		if (key.geometries.size() != resource->m_GeometryDescs.size()) {
			// descs[i] must pair with key.geometries[i]. Without that pairing no slot can be assigned
			// safely, so build untransformed rather than bind another geometry's transform.
			logger::error("BLASManager: '{}' has {} geometry descs but {} key geometries; relative transforms dropped",
				debugName.c_str(), resource->m_GeometryDescs.size(), key.geometries.size());

			for (auto& geometryDesc : resource->m_GeometryDescs) {
				geometryDesc.transformBuffer = nullptr;
				geometryDesc.transformBufferOffset = 0;
				geometryDesc.useTransform = false;
			}
		} else {
			const size_t geometryCount = key.geometries.size();

			std::scoped_lock transformLock(m_TransformMutex);
			for (size_t i = 0; i < geometryCount; ++i) {
				const auto& geometryKey = key.geometries[i];
				if (!geometryKey.hasRelativeTransform)
					continue;

				const uint32_t slot = AcquireTransformSlot(geometryKey.relativeTransform);
				resource->m_TransformSlots.push_back(slot);

				auto& geometryDesc = resource->m_GeometryDescs[i];
				geometryDesc.transformBuffer = nullptr;
				geometryDesc.transformBufferOffset = static_cast<uint64_t>(slot) * sizeof(float3x4);
				geometryDesc.useTransform = true;
			}
		}

		m_SharedCache[key] = resource;
		return resource;
	}

	eastl::shared_ptr<BLASResource> BLASManager::CreateDedicatedBLAS(
		const std::vector<nvrhi::rt::GeometryDesc>& descs,
		nvrhi::rt::AccelStructBuildFlags buildFlags,
		const std::vector<nvrhi::BufferHandle>& bufferRefs,
		const eastl::string& debugName)
	{
		const auto frameIndex = Renderer::GetSingleton()->GetFrameIndex();

		auto resource = eastl::make_shared<BLASResource>();
		resource->SetGeometries(descs);
		resource->m_BuildFlags = buildFlags;
		resource->m_BufferRefs = bufferRefs;
		resource->m_DebugName = debugName;
		resource->m_LastUsedFrame = frameIndex;
		resource->m_IsShared = false;
		resource->m_IsDirty = true;
		resource->m_IsUpdatable = true;
		InitResourceDiag(*resource);
		if (IsDiagName(debugName.c_str())) {
			logger::warn("[BlasDiag] dedicated CREATE name='{}' res=#{} geoms={} frame={}",
				debugName.c_str(), resource->m_InstanceId, descs.size(), frameIndex);
		}

		return resource;
	}

	uint32_t BLASManager::AcquireTransformSlot(const float3x4& transform)
	{
		// Identical transforms share one slot.
		auto [it, inserted] = m_TransformSlotLookup.try_emplace(TransformKey{ transform }, 0u);
		if (!inserted) {
			++m_TransformRefCounts[it->second];
			return it->second;
		}

		uint32_t slot;
		if (!m_FreeTransformSlots.empty()) {
			slot = m_FreeTransformSlots.back();
			m_FreeTransformSlots.pop_back();
			m_StagedTransforms[slot] = transform;
		} else {
			// Grows the CPU mirror only; FlushTransforms resizes the GPU buffer on the render thread.
			slot = static_cast<uint32_t>(m_StagedTransforms.size());
			m_StagedTransforms.push_back(transform);
			m_TransformRefCounts.push_back(0);
		}

		it->second = slot;
		m_TransformRefCounts[slot] = 1;

		m_DirtyTransformBegin = std::min(m_DirtyTransformBegin, slot);
		m_DirtyTransformEnd = std::max(m_DirtyTransformEnd, slot + 1);

		return slot;
	}

	void BLASManager::ReleaseTransformSlots(const std::vector<uint32_t>& slots)
	{
		for (const uint32_t slot : slots) {
			assert(slot < m_TransformRefCounts.size() && m_TransformRefCounts[slot] > 0);
			if (--m_TransformRefCounts[slot] == 0) {
				m_TransformSlotLookup.erase(TransformKey{ m_StagedTransforms[slot] });
				m_FreeTransformSlots.push_back(slot);
			}
		}
	}

	void BLASManager::FlushTransforms(nvrhi::ICommandList* commandList)
	{
		std::scoped_lock lock(m_TransformMutex);

		if (m_DirtyTransformBegin >= m_DirtyTransformEnd)
			return;

		// Out of GPU slots: replace the buffer with a larger one and re-upload every slot. Builds
		// already recorded keep the old buffer alive through their command list.
		const uint32_t slotCount = static_cast<uint32_t>(m_StagedTransforms.size());
		if (slotCount > m_TransformBufferCapacity) {
			uint32_t capacity = m_TransformBufferCapacity;
			while (capacity < slotCount)
				capacity *= 2;

			logger::info("BLASManager: Growing shared transform buffer from {} to {} slots", m_TransformBufferCapacity, capacity);

			m_SharedTransformBuffer = CreateTransformBuffer(capacity);
			m_TransformBufferCapacity = capacity;

			m_DirtyTransformBegin = 0;
			m_DirtyTransformEnd = slotCount;
		}

		const size_t byteOffset = static_cast<size_t>(m_DirtyTransformBegin) * sizeof(float3x4);
		const size_t byteSize = static_cast<size_t>(m_DirtyTransformEnd - m_DirtyTransformBegin) * sizeof(float3x4);

		commandList->writeBuffer(m_SharedTransformBuffer, &m_StagedTransforms[m_DirtyTransformBegin], byteSize, byteOffset);

		m_DirtyTransformBegin = UINT32_MAX;
		m_DirtyTransformEnd = 0;
	}

	void BLASManager::BuildResource(
		const eastl::shared_ptr<BLASResource>& resource,
		bool forceRebuild)
	{
		if (!resource || resource->m_GeometryDescs.empty())
			return;

		auto* renderer = Renderer::GetSingleton();
		const auto frameIndex = renderer->GetFrameIndex();

		// Deduplication: if already built on this frame, skip
		if (resource->m_LastBuildFrame == frameIndex)
			return;

		// If resource is already valid and static (not updatable) and not dirty, skip
		if (resource->IsValid() && !resource->m_IsDirty && !resource->m_IsUpdatable) {
			resource->m_LastBuildFrame = frameIndex;
			return;
		}

		auto blasDesc = nvrhi::rt::AccelStructDesc()
			.setIsTopLevel(false)
			.setDebugName(resource->m_DebugName.c_str());

		blasDesc.buildFlags = resource->m_BuildFlags;
		blasDesc.bottomLevelGeometries = resource->m_GeometryDescs;

		// Shared resources store only their slot offset; bind the current buffer. SubmitBuilds binds
		// it again after FlushTransforms, which may replace it.
		if (resource->m_IsShared) {
			for (auto& geometryDesc : blasDesc.bottomLevelGeometries) {
				if (geometryDesc.useTransform)
					geometryDesc.transformBuffer = m_SharedTransformBuffer;
			}
		}

		const bool allocate = !resource->m_BLAS;
		bool needsAllocation = allocate;
		const bool diag = IsDiagName(resource->m_DebugName.c_str());
		const uint64_t diagOldVA = resource->m_BLAS ? resource->m_BLAS->getDeviceAddress() : 0;
		const uint64_t diagOldSize = resource->m_BLAS ? resource->m_BLAS->getBufferSize() : 0;
		if (diag) {
			logger::warn("[BlasDiag] BuildResource ENTER name='{}' res=#{} traceId={} shared={} valid={} dirty={} updatable={} force={} oldVA=0x{:X} oldSize={} geoms={} frame={}",
				resource->m_DebugName.c_str(), resource->m_InstanceId, resource->m_TraceId, resource->m_IsShared ? 1 : 0,
				resource->IsValid() ? 1 : 0, resource->m_IsDirty ? 1 : 0, resource->m_IsUpdatable ? 1 : 0,
				forceRebuild ? 1 : 0, diagOldVA, diagOldSize, resource->m_GeometryDescs.size(), frameIndex);
		}

		// [remake] Diagnostics: split the driver-side prebuild and allocation cost so a slow
		// BLAS resource creation can be traced to the exact call.
		const auto prebuildStart = std::chrono::steady_clock::now();
		uint64_t prebuildResultBytes = 0;
		if (!needsAllocation && (forceRebuild || !resource->m_IsUpdatable)) {
			auto prebuildInfo = m_Device->getAccelStructPreBuildInfo(blasDesc);
			needsAllocation = prebuildInfo.resultBytes > resource->GetAllocatedMemory();
			prebuildResultBytes = prebuildInfo.resultBytes;
			if (diag) {
				logger::warn("[BlasDiag] BuildResource prebuild name='{}' res=#{} resultBytes={} currentAlloc={} needsAllocation={}",
					resource->m_DebugName.c_str(), resource->m_InstanceId, prebuildInfo.resultBytes,
					resource->GetAllocatedMemory(), needsAllocation ? 1 : 0);
			}
		}
		const float prebuildMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - prebuildStart).count();

		float createMs = 0.0f;
		if (needsAllocation) {
			// [remake] Rebuilding a non-empty cluster can grow its BLAS. The previous allocation may
			// still be referenced by an in-flight TLAS, so retire the handle through the same
			// fence + four-frame queue used for whole-resource replacement.
			// [remake] VA history: record the retired BLAS VA/size BEFORE moving the handle away.
			const uint64_t blasTraceId = resource->m_TraceId ? resource->m_TraceId : GpuVaTrace::StableId(resource->m_DebugName.c_str());
			if (resource->m_BLAS) {
				GpuVaTrace::Record(GpuVaTrace::Event::Retire, GpuVaTrace::Kind::BLAS, blasTraceId,
					GpuVaTrace::CurrentGeneration(blasTraceId), resource->m_DebugName.c_str(),
					resource->m_BLAS->getDeviceAddress(), resource->m_BLAS->getBufferSize());
				auto retired = eastl::make_shared<BLASResource>();
				retired->m_BLAS = std::move(resource->m_BLAS);
				retired->m_DebugName = resource->m_DebugName;
				retired->m_InstanceId = resource->m_InstanceId;
				retired->m_TraceId = blasTraceId;
				retired->m_LastTlasFrame = resource->m_LastTlasFrame;
				if (diag) {
					logger::warn("[BlasDiag] BuildResource RETIRE name='{}' res=#{} va=0x{:X} size={} fence={} frame={}",
						resource->m_DebugName.c_str(), resource->m_InstanceId, diagOldVA, diagOldSize,
						renderer->GetLastSubmittedFence(), frameIndex);
				}
				EnqueueRelease(retired, renderer->GetLastSubmittedFence(), frameIndex);
			}
			const auto createStart = std::chrono::steady_clock::now();
			resource->m_BLAS = m_Device->createAccelStruct(blasDesc);
			createMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - createStart).count();
			if (resource->m_BLAS) {
				AftermathCrashDump::UpdateResourceInfo(resource->m_BLAS.Get());
				GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::BLAS, blasTraceId,
					GpuVaTrace::NextGeneration(blasTraceId), resource->m_DebugName.c_str(),
					resource->m_BLAS->getDeviceAddress(), resource->m_BLAS->getBufferSize());
				if (diag) {
					logger::warn("[BlasDiag] BuildResource NEW ALLOC name='{}' res=#{} va=0x{:X} size={} prebuildBytes={} frame={}",
						resource->m_DebugName.c_str(), resource->m_InstanceId, resource->m_BLAS->getDeviceAddress(),
						resource->m_BLAS->getBufferSize(), prebuildResultBytes, frameIndex);
				}
			}
		}
		if (prebuildMs + createMs >= 50.0f) {
			uint64_t tris = 0, ommGeoms = 0;
			for (const auto& gd : resource->m_GeometryDescs) {
				if (gd.geometryType != nvrhi::rt::GeometryType::Triangles)
					continue;
				const auto& t = gd.geometryData.triangles;
				tris += t.indexCount / 3u;
				if (t.opacityMicromap || t.ommIndexBuffer)
					++ommGeoms;
			}
			logger::warn("[Perf] BuildResource slow name='{}' prebuild={:.1f} ms create={:.1f} ms alloc={} geoms={} tris={} ommGeoms={} buildFlags=0x{:X} prebuildBytes={} prevAlloc={}",
				resource->m_DebugName.c_str(), prebuildMs, createMs, needsAllocation ? 1 : 0,
				resource->m_GeometryDescs.size(), tris, ommGeoms,
				static_cast<uint32_t>(blasDesc.buildFlags), prebuildResultBytes, resource->GetAllocatedMemory());
		}

		// [remake] Device loss (DXGI_ERROR_DEVICE_REMOVED) makes every further allocation return null;
		// submitting a null accel struct to ICommandList::buildBottomLevelAccelStructs crashes.
		if (!resource->m_BLAS) {
			static bool s_LoggedNullBlas = false;
			if (!s_LoggedNullBlas) {
				s_LoggedNullBlas = true;
				logger::error("BLASManager: createAccelStruct returned null for '{}' - skipping build", resource->m_DebugName.c_str());
			}
			return;
		}

		if (resource->m_IsUpdatable && resource->IsValid() && !needsAllocation && !forceRebuild) {
			blasDesc.buildFlags |= nvrhi::rt::AccelStructBuildFlags::PerformUpdate;
		}

		PendingBuild& pending = m_PendingBuilds.emplace_back();
		pending.blas = resource->m_BLAS;
		pending.buildFlags = blasDesc.buildFlags;
		pending.firstGeometry = static_cast<uint32_t>(m_PendingGeometries.size());
		pending.geometryCount = static_cast<uint32_t>(blasDesc.bottomLevelGeometries.size());
		pending.usesSharedTransforms = resource->m_IsShared;
		m_PendingGeometries.insert(m_PendingGeometries.end(), blasDesc.bottomLevelGeometries.begin(), blasDesc.bottomLevelGeometries.end());

		resource->m_LastBuildFrame = frameIndex;
		resource->m_IsDirty = false;
	}

	void BLASManager::SubmitBuilds(nvrhi::ICommandList* commandList)
	{
		if (m_PendingBuilds.empty())
			return;

		FlushTransforms(commandList);

		m_BuildBatch.clear();
		m_BuildBatch.reserve(m_PendingBuilds.size());

		for (const auto& pending : m_PendingBuilds) {
			// [remake] Never submit a null accel struct: the build path dereferences it.
			if (!pending.blas) {
				static bool s_LoggedSkipped = false;
				if (!s_LoggedSkipped) {
					s_LoggedSkipped = true;
					logger::error("BLASManager: skipping {} pending BLAS build(s) with a null accel struct", m_PendingBuilds.size());
				}
				continue;
			}

			auto* geometries = m_PendingGeometries.data() + pending.firstGeometry;

			if (pending.usesSharedTransforms) {
				for (uint32_t i = 0; i < pending.geometryCount; i++) {
					if (geometries[i].useTransform)
						geometries[i].transformBuffer = m_SharedTransformBuffer;
				}
			}

			auto& build = m_BuildBatch.emplace_back();
			build.accelStruct = pending.blas;
			build.geometries = geometries;
			build.numGeometries = pending.geometryCount;
			build.buildFlags = pending.buildFlags;
		}

		commandList->buildBottomLevelAccelStructs(m_BuildBatch.data(), m_BuildBatch.size());

		// [remake] BLAS writes must complete before the TLAS build reads them via the instance buffer.
		for (const auto& build : m_BuildBatch) {
			if (build.accelStruct)
				GpuBarriers::BlasBuildToTlasBuild(commandList, build.accelStruct);
		}

		m_BuildBatch.clear();
		m_PendingBuilds.clear();
		m_PendingGeometries.clear();
	}

	void BLASManager::QueueDeferredRelease(const eastl::shared_ptr<BLASResource>& resource)
	{
		auto* renderer = Renderer::GetSingleton();
		if (!renderer)
			return;
		EnqueueRelease(resource, renderer->GetLastSubmittedFence(), renderer->GetFrameIndex());
	}

	void BLASManager::EnqueueRelease(const eastl::shared_ptr<BLASResource>& resource, uint64_t fenceValue, uint64_t frameIndex)
	{
		// [remake] A completed fence alone is insufficient across frame-in-flight resets. Keep the
		// resource alive for at least four frames as well, so no in-flight TLAS can retain its VA.
		if (!resource || !resource->m_BLAS)
			return;

		auto* renderer = Renderer::GetSingleton();
		const uint64_t lastTlasFrame = resource->m_LastTlasFrame;
		const uint64_t lastTlasFence = renderer ? renderer->GetSubmittedFenceForFrame(lastTlasFrame) : 0;
		if (IsDiagName(resource->m_DebugName.c_str())) {
			logger::warn("[BlasDiag] EnqueueRelease name='{}' res=#{} va=0x{:X} size={} fence={} frame={} lastTlasFrame={} lastTlasFence={}",
				resource->m_DebugName.c_str(), resource->m_InstanceId,
				resource->m_BLAS->getDeviceAddress(), resource->m_BLAS->getBufferSize(), fenceValue, frameIndex,
				lastTlasFrame, lastTlasFence);
		}
		std::scoped_lock lock(m_ReleaseMutex);
		m_PendingReleases.push_back({ resource, fenceValue, frameIndex, lastTlasFrame, lastTlasFence });
	}

	void BLASManager::ProcessPendingReleases(uint64_t completedFence, uint64_t currentFrame)
	{
		// 1. Evict unreferenced shared BLASes older than 1200 frames (~20s at 60fps)
		constexpr uint64_t kMaxUnusedFrames = 1200;

		{
			std::unique_lock lock(m_CacheMutex);
			for (auto it = m_SharedCache.begin(); it != m_SharedCache.end(); ) {
				// use_count == 1 means only m_SharedCache holds a reference
				if (it->second.use_count() == 1 &&
					it->second->m_LastUsedFrame != Constants::INVALID_FRAME_INDEX &&
					(currentFrame - it->second->m_LastUsedFrame) > kMaxUnusedFrames) {
					
					if (IsDiagName(it->second->m_DebugName.c_str())) {
						logger::warn("[BlasDiag] shared CACHE EVICT name='{}' res=#{} va=0x{:X} size={} lastUsedFrame={} frame={}",
							it->second->m_DebugName.c_str(), it->second->m_InstanceId,
							it->second->m_BLAS ? it->second->m_BLAS->getDeviceAddress() : 0,
							it->second->m_BLAS ? it->second->m_BLAS->getBufferSize() : 0,
							it->second->m_LastUsedFrame, currentFrame);
					}
					if (it->second->m_BLAS) {
						std::scoped_lock rLock(m_ReleaseMutex);
						auto* renderer = Renderer::GetSingleton();
						m_PendingReleases.push_back({ it->second, renderer->GetLastSubmittedFence(), currentFrame,
							it->second->m_LastTlasFrame,
							renderer->GetSubmittedFenceForFrame(it->second->m_LastTlasFrame) });
					}

					// Only the cache references this resource (use_count == 1), so no cluster - and
					// therefore no TLAS instance, build or hit - can still resolve to its slots.
					if (!it->second->m_TransformSlots.empty()) {
						std::scoped_lock transformLock(m_TransformMutex);
						ReleaseTransformSlots(it->second->m_TransformSlots);
						it->second->m_TransformSlots.clear();
					}

					it = m_SharedCache.erase(it);
				} else {
					++it;
				}
			}
		}

		// 2. Release GPU acceleration structures whose fences have passed
		{
			std::scoped_lock lock(m_ReleaseMutex);
			for (auto it = m_PendingReleases.begin(); it != m_PendingReleases.end();) {
				const PendingRelease& p = *it;
				// [remake] Also require the last submission that could reference this BLAS (its last TLAS
				// publish frame) to have completed, not just the fence recorded at enqueue time.
				if (p.fence <= completedFence && p.lastTlasFence <= completedFence &&
					currentFrame >= p.frameIndex && currentFrame - p.frameIndex >= 4) {
					// [remake] VA history: the BLAS handle is about to be destroyed here.
					if (p.resource && p.resource->m_BLAS) {
						const uint64_t traceId = p.resource->m_TraceId ? p.resource->m_TraceId : GpuVaTrace::StableId(p.resource->m_DebugName.c_str());
						GpuVaTrace::Record(GpuVaTrace::Event::Destroy, GpuVaTrace::Kind::BLAS, traceId,
							GpuVaTrace::CurrentGeneration(traceId), p.resource->m_DebugName.c_str(),
							p.resource->m_BLAS->getDeviceAddress(), p.resource->m_BLAS->getBufferSize());
						if (IsDiagName(p.resource->m_DebugName.c_str())) {
							logger::warn("[BlasDiag] RELEASE DESTROY name='{}' res=#{} va=0x{:X} size={} enqueuedFence={} lastTlasFrame={} lastTlasFence={} completedFence={} queuedFrame={} frame={}",
								p.resource->m_DebugName.c_str(), p.resource->m_InstanceId,
								p.resource->m_BLAS->getDeviceAddress(), p.resource->m_BLAS->getBufferSize(),
								p.fence, p.lastTlasFrame, p.lastTlasFence, completedFence, p.frameIndex, currentFrame);
						}
					}
					it = m_PendingReleases.erase(it);
				} else {
					++it;
				}
			}
		}
	}

	size_t BLASManager::GetCachedBLASCount() const
	{
		std::shared_lock lock(m_CacheMutex);
		return m_SharedCache.size();
	}

	size_t BLASManager::GetDedicatedBLASCount() const
	{
		return 0;
	}

	void BLASManager::GetBLASMemoryStats(uint32_t& outSharedCount, uint64_t& outSharedBytes, uint64_t& outTransformBytes) const
	{
		std::shared_lock lock(m_CacheMutex);
		outSharedCount = static_cast<uint32_t>(m_SharedCache.size());
		outSharedBytes = 0;
		for (const auto& [key, res] : m_SharedCache) {
			if (res && res->m_BLAS) {
				outSharedBytes += res->GetAllocatedMemory();
			}
		}

		// The buffer handle is replaced on the render thread when it grows; read the capacity under
		// its mutex instead of touching the handle.
		std::scoped_lock transformLock(m_TransformMutex);
		outTransformBytes = static_cast<uint64_t>(m_TransformBufferCapacity) * sizeof(float3x4);
	}

	void BLASManager::GetPendingBLASMemoryStats(uint32_t& outPendingCount, uint64_t& outPendingBytes) const
	{
		std::scoped_lock lock(m_ReleaseMutex);
		outPendingCount = static_cast<uint32_t>(m_PendingReleases.size());
		outPendingBytes = 0;
		for (const auto& p : m_PendingReleases) {
			if (p.resource->m_BLAS) {
				outPendingBytes += p.resource->m_BLAS->getBufferSize();
			}
		}
	}
