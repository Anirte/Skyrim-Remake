#pragma once

#include "Renderer.h"
#include "Utils/DredMarkers.h"
#include "Utils/GpuVaTrace.h"
#include "Utils/GpuBarriers.h"
#include "Core/Mesh/BaseMesh.h"
#include "Core/BLASCluster.h"
#include "Core/ClusterManager.h"
#include "Core/Mesh/SubIndexSegmentMesh.h"
#include "Remake/Grass/GrassCoverSpawner.h"
#include "Scene.h"
#include "Events/ITLASUpdateListener.h"

class TopLevelAS
{
	eastl::array<nvrhi::rt::AccelStructHandle, Constants::MAX_FRAMES_IN_FLIGHT> m_Handle;
	eastl::array<nvrhi::BufferHandle, Constants::MAX_FRAMES_IN_FLIGHT> m_InstanceBuffer;
	eastl::vector<nvrhi::rt::InstanceDesc> m_InstanceDescs;
	eastl::vector<uint8_t> m_IsClusterBlas;
	uint32_t m_NumInstances[Constants::MAX_FRAMES_IN_FLIGHT] = {0};
	uint32_t m_InstanceBufferCapacity[Constants::MAX_FRAMES_IN_FLIGHT] = {0};

	eastl::vector<ITLASUpdateListener*> m_Listeners;

	void NotifyResized()
	{
		for (auto& listener : m_Listeners)
			listener->OnTLASResized(*this);
	}

public:
	nvrhi::rt::IAccelStruct* GetHandle()
	{
		return m_Handle[Renderer::GetSingleton()->GetCurrentSlot()];
	}

	uint32_t GetCurrentInstanceCount() const { return static_cast<uint32_t>(m_InstanceDescs.size()); }
	uint32_t GetMaxInstances(uint32_t slot) const { return slot < Constants::MAX_FRAMES_IN_FLIGHT ? m_NumInstances[slot] : 0; }
	uint64_t GetTotalBufferSize() const
	{
		uint64_t total = 0;
		for (const auto& handle : m_Handle) {
			if (handle) {
				total += handle->getBufferSize();
			}
		}
		return total;
	}

	void AddListener(ITLASUpdateListener* listener)
	{
		m_Listeners.push_back(listener);
	}

	void RemoveListener(ITLASUpdateListener* listener)
	{
		eastl::erase(m_Listeners, listener);
	}

	void Update(nvrhi::ICommandList* commandList, const eastl::vector<BLASCluster*>& clusters)
	{
		m_InstanceDescs.clear();
		m_InstanceDescs.reserve(clusters.size());
		m_IsClusterBlas.clear();
		m_IsClusterBlas.reserve(clusters.size());

		bool anyClusterBlas = false;
		const bool useClusters = ClusterManager::GetSingleton()->IsSupported() && ClusterManager::GetSingleton()->IsEnabled();

		for (const auto& cluster : clusters) {
			if (!cluster->Valid())
				continue;

			const size_t before = m_InstanceDescs.size();
			cluster->AppendInstanceDescs(m_InstanceDescs);
			const size_t added = m_InstanceDescs.size() - before;
			uint64_t cva = 0;
			if (useClusters && added == 1) {
				cva = cluster->GetClusterBlasAddress();
			}
			for (size_t k = 0; k < added; ++k) {
				if (cva != 0) {
					m_InstanceDescs[before + k].blasDeviceAddress = cva;
					// [remake][RTXMG] Cluster BLAS holds pure local vertices (relTransform baked into
					// standard BLAS is clusterWorld^-1 * meshWorld, so clusterWorld * relTransform == meshWorld).
					// BaseMesh::m_Transform is already meshWorld, so use it directly instead of multiplying twice.
					const auto& meshXf = cluster->GetMembers().front()->GetTransform();
					std::memcpy(m_InstanceDescs[before + k].transform, meshXf.m, sizeof(m_InstanceDescs[before + k].transform));
					m_IsClusterBlas.push_back(1);
					anyClusterBlas = true;
				} else {
					m_IsClusterBlas.push_back(0);
				}
			}
		}

		auto* scene = Scene::GetSingleton();

		const uint32_t numInstances = scene->GetSceneGraph()->GetNumInstancesFrame();
		const uint32_t topLevelInstances = static_cast<uint32_t>(m_InstanceDescs.size());

		if (numInstances != topLevelInstances)
			logger::critical("TopLevelAS::UpdateInstance - Mismatch in number of instances ({}) and TLAS instances ({}).", numInstances, topLevelInstances);

		const auto ringSlot = Renderer::GetSingleton()->GetCurrentSlot();

		// [remake][grasscover] The spawned tufts are appended to the TLAS as well, so the acceleration
		// structure must be sized for scene + grass instances (otherwise the build fails with
		// "TLAS build requires at least N bytes in the data buffer").
		auto* grassCover = GrassCoverSpawner::GetSingleton();
		const bool spawn = grassCover->IsActive() && grassCover->WantsGrassCover() && topLevelInstances > 0;
		const uint32_t grassCoverInstances = spawn ? GrassCoverSpawner::kMaxInstances : 0u;
		const uint32_t totalInstances = topLevelInstances + grassCoverInstances;

		if (!m_Handle[ringSlot] || totalInstances > m_NumInstances[ringSlot] - Constants::TLAS_INSTANCES_THRESHOLD) {
			logger::info("[TopLevelAS] resize slot={} frame={} topLevel={} grass={} total={} prevMax={}",
				ringSlot, Renderer::GetSingleton()->GetFrameIndex(), topLevelInstances, grassCoverInstances, totalInstances, m_NumInstances[ringSlot]);
			float topLevelInstancesRatio = std::ceil(totalInstances / static_cast<float>(Constants::TLAS_INSTANCES_STEP));

			uint32_t topLevelMaxInstances = static_cast<uint32_t>(topLevelInstancesRatio) * Constants::TLAS_INSTANCES_STEP;

			m_NumInstances[ringSlot] = std::max(topLevelMaxInstances + Constants::TLAS_INSTANCES_STEP, Constants::TLAS_INSTANCES_MIN);

			logger::debug("TopLevelAS::UpdateInstance - TLAS Max Instances [{}]: {}", ringSlot, m_NumInstances[ringSlot]);

			nvrhi::rt::AccelStructDesc tlasDesc;
			tlasDesc.isTopLevel = true;
			tlasDesc.topLevelMaxInstances = m_NumInstances[ringSlot];
			tlasDesc.buildFlags = nvrhi::rt::AccelStructBuildFlags::PreferFastTrace;
			// [remake] VA history: capture the old TLAS handle BEFORE overwriting it, then record the new one.
			const uint64_t tlasTraceId = GpuVaTrace::StableIdForSlot("TLAS.handle", ringSlot);
			if (m_Handle[ringSlot]) {
				auto* oldTlas = m_Handle[ringSlot].Get();
				GpuVaTrace::Record(GpuVaTrace::Event::Retire, GpuVaTrace::Kind::TopLevelAS, tlasTraceId,
					GpuVaTrace::CurrentGeneration(tlasTraceId), "TLAS",
					oldTlas->getDeviceAddress(), oldTlas->getBufferSize());
			}
			m_Handle[ringSlot] = Renderer::GetSingleton()->GetDevice()->createAccelStruct(tlasDesc);
			if (m_Handle[ringSlot]) {
				auto* newTlas = m_Handle[ringSlot].Get();
				AftermathCrashDump::UpdateResourceInfo(newTlas);
				GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::TopLevelAS, tlasTraceId,
					GpuVaTrace::NextGeneration(tlasTraceId), "TLAS",
					newTlas->getDeviceAddress(), newTlas->getBufferSize());
			}

			NotifyResized();
		}

		// Unconditional PIX markers: DRED v1.2 breadcrumb contexts are built from these names.
		DredMarkers::Begin(commandList, "TLAS Update");

		// [remake][grasscover] The spawner appends its GPU-written instance descs after the scene ones.
		if ((anyClusterBlas || grassCoverInstances > 0) && !m_InstanceDescs.empty()) {
			for (size_t i = 0; i < m_InstanceDescs.size(); ++i) {
				if (!m_IsClusterBlas[i]) {
					auto* ia = m_InstanceDescs[i].bottomLevelAS;
					m_InstanceDescs[i].blasDeviceAddress = ia ? ia->getDeviceAddress() : 0;
				}
			}
			const uint32_t sceneInstances = static_cast<uint32_t>(m_InstanceDescs.size());
			const uint32_t needed = sceneInstances + grassCoverInstances;
			if (!m_InstanceBuffer[ringSlot] || needed > m_InstanceBufferCapacity[ringSlot]) {
				logger::info("[TopLevelAS] instance buffer resize slot={} frame={} needed={} prevCap={}",
					ringSlot, Renderer::GetSingleton()->GetFrameIndex(), needed, m_InstanceBufferCapacity[ringSlot]);
				m_InstanceBufferCapacity[ringSlot] = std::max(needed + 256u, m_InstanceBufferCapacity[ringSlot] * 2u);
				nvrhi::BufferDesc ibDesc{};
				ibDesc.byteSize = static_cast<uint64_t>(m_InstanceBufferCapacity[ringSlot]) * sizeof(nvrhi::rt::InstanceDesc);
				ibDesc.isAccelStructBuildInput = true;
				ibDesc.enableAutomaticStateTracking(nvrhi::ResourceStates::AccelStructBuildInput);
				ibDesc.debugName = "TLAS Instance Buffer";
				// [remake] VA history: log the old instance buffer VA/size BEFORE replacing the handle.
				const uint64_t ibTraceId = GpuVaTrace::StableIdForSlot("TLAS.instanceBuffer", ringSlot);
				if (m_InstanceBuffer[ringSlot]) {
					auto* oldIb = m_InstanceBuffer[ringSlot].Get();
					GpuVaTrace::Record(GpuVaTrace::Event::Retire, GpuVaTrace::Kind::InstanceBuffer, ibTraceId,
						GpuVaTrace::CurrentGeneration(ibTraceId), "TLAS Instance Buffer",
						oldIb->getGpuVirtualAddress(), oldIb->getDesc().byteSize);
				}
				m_InstanceBuffer[ringSlot] = Renderer::GetSingleton()->GetDevice()->createBuffer(ibDesc);
				if (m_InstanceBuffer[ringSlot]) {
					auto* newIb = m_InstanceBuffer[ringSlot].Get();
					AftermathCrashDump::UpdateResourceInfo(newIb);
					GpuVaTrace::Record(GpuVaTrace::Event::Create, GpuVaTrace::Kind::InstanceBuffer, ibTraceId,
						GpuVaTrace::NextGeneration(ibTraceId), "TLAS Instance Buffer",
						newIb->getGpuVirtualAddress(), newIb->getDesc().byteSize);
				}
			}
			commandList->writeBuffer(m_InstanceBuffer[ringSlot], m_InstanceDescs.data(),
				m_InstanceDescs.size() * sizeof(nvrhi::rt::InstanceDesc));
			static uint64_t s_lastTlasLogFrame = 0;
			const auto logFrame = Renderer::GetSingleton()->GetFrameIndex();
			if (logFrame >= s_lastTlasLogFrame + 120) {
				s_lastTlasLogFrame = logFrame;
				uint32_t zeroAddr = 0;
				for (size_t i = 0; i < m_InstanceDescs.size(); ++i)
					if (m_InstanceDescs[i].blasDeviceAddress == 0) ++zeroAddr;
				logger::info("[TopLevelAS] build frame={} sceneInstances={} clusterBlasInstances={} zeroBlasAddr={} grass={} spawn={} anyClusterBlas={}",
					logFrame, sceneInstances, static_cast<uint32_t>(m_InstanceDescs.size()) - zeroAddr, zeroAddr, grassCoverInstances, spawn ? 1 : 0, anyClusterBlas ? 1 : 0);
			}
			if (spawn) {
				// A recycled frame slot can reference retired BLAS addresses. Probe only live geometry.
				commandList->buildTopLevelAccelStructFromBuffer(
					m_Handle[ringSlot], m_InstanceBuffer[ringSlot], 0, sceneInstances,
					nvrhi::rt::AccelStructBuildFlags::PreferFastBuild);
				// [remake] TLAS build writes must complete before GrassCoverSpawn traces ray queries against it.
				GpuBarriers::TlasBuildToShaderRead(commandList, m_Handle[ringSlot]);
				GpuBarriers::GlobalUavBarrier(commandList);
				grassCover->Execute(commandList, m_Handle[ringSlot]);
				// [remake] GrassCoverSpawn traced the TLAS and wrote its instance buffer as a UAV.
				// The second build below rewrites the SAME TLAS and reads that instance buffer,
				// so order the shader reads/writes before the build: global UAV sync for the
				// instance-buffer writes, then a UAV barrier on the TLAS itself (WAR hazard:
				// ray-query reads -> accel-struct build write) as the DXR spec requires.
				GpuBarriers::GlobalUavBarrier(commandList);
				GpuBarriers::TlasBuildToShaderRead(commandList, m_Handle[ringSlot]);
			}
			const bool appendGrass = spawn && grassCover->GetInstanceCount() && grassCover->GetInstanceBuffer();
			if (appendGrass) {
				commandList->copyBuffer(m_InstanceBuffer[ringSlot],
					static_cast<uint64_t>(sceneInstances) * sizeof(nvrhi::rt::InstanceDesc),
					grassCover->GetInstanceBuffer(), 0,
					static_cast<uint64_t>(grassCoverInstances) * sizeof(nvrhi::rt::InstanceDesc));
				// [remake] The copy writes the tail of the instance buffer that the second TLAS
				// build reads as its build input; make the copy writes visible to the build.
				GpuBarriers::GlobalUavBarrier(commandList);
			}
			commandList->buildTopLevelAccelStructFromBuffer(
				m_Handle[ringSlot], m_InstanceBuffer[ringSlot], 0, appendGrass ? needed : sceneInstances,
				nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
		} else {
			commandList->buildTopLevelAccelStruct(m_Handle[ringSlot], m_InstanceDescs.data(), m_InstanceDescs.size(), nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
		}
		// [remake] TLAS build writes must complete before the ray query passes read it.
		GpuBarriers::TlasBuildToShaderRead(commandList, m_Handle[ringSlot]);
		// [remake] Global UAV sync before SHaRC / RemakePathTracing consume the new TLAS.
		GpuBarriers::GlobalUavBarrier(commandList);

		DredMarkers::End(commandList);
	}
};