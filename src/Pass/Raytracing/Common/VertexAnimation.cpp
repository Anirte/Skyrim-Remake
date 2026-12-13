#include "VertexAnimation.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Core/MeshManager.h"
#include "Core/Mesh/SkinnedMesh.h"   // [remake] buffer state transitions around the dispatch
#include "Core/Mesh/TreeAnimMesh.h"  // [remake] same, for the non-skinned TREE_ANIM path

namespace Pass
{
	VertexAnimation::VertexAnimation(Renderer* renderer)
		: RenderPass(renderer)
	{
		m_Buffer = Util::CreateStructuredRingBuffer<VertexAnimationData>(renderer->GetDevice(), MAX_MESHES, "Vertex Animation Buffer");
		m_GrassBuffer = Util::CreateStructuredRingBuffer<GrassWindData>(renderer->GetDevice(), MAX_GRASS_GROUPS, "Grass Wind Buffer");
	}

	void VertexAnimation::Initialize()
	{
		CreateBindingLayout();
		CreatePipeline();
	}

	void VertexAnimation::CreateBindingLayout()
	{
		nvrhi::BindingLayoutDesc globalBindingLayoutDesc;
		globalBindingLayoutDesc.visibility = nvrhi::ShaderType::Compute;
		globalBindingLayoutDesc.bindings = {
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2)
		};

		m_BindingLayout = GetRenderer()->GetDevice()->createBindingLayout(globalBindingLayoutDesc);
	}

	void VertexAnimation::CreatePipeline()
	{
		auto device = GetRenderer()->GetDevice();
		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		auto makePipeline = [&](const wchar_t* entryPointW, const char* entryPoint, nvrhi::ShaderHandle& shader, nvrhi::ComputePipelineHandle& pipeline) {
			winrt::com_ptr<IDxcBlob> shaderBlob;
			ShaderUtils::CompileShader(shaderBlob, L"data/shaders/old/VertexAnimation.hlsl", {}, ShaderStage::Compute, entryPointW);
			if (!shaderBlob) {
				// [remake] pipeline creation used to fail silently
				logger::error("VertexAnimation::CreatePipeline - Failed to compile shader blob for entry point {}", entryPoint);
				return;
			}

			shader = device->createShader({ nvrhi::ShaderType::Compute, "", entryPoint }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
			if (!shader) {
				// [remake]
				logger::error("VertexAnimation::CreatePipeline - Failed to create shader for entry point {}", entryPoint);
				return;
			}

			auto pipelineDesc = nvrhi::ComputePipelineDesc()
				.setComputeShader(shader)
				.addBindingLayout(m_BindingLayout)
				.addBindingLayout(sceneGraph->GetVertexCopyDescriptors()->m_Layout)
				.addBindingLayout(sceneGraph->GetDynamicVertexReadDescriptors()->m_Layout)
				.addBindingLayout(sceneGraph->GetAnimatedPositionWriteDescriptors()->m_Layout)
				.addBindingLayout(sceneGraph->GetVertexWriteDescriptors()->m_Layout)
				.addBindingLayout(sceneGraph->GetPrevPositionWriteDescriptors()->m_Layout)
				.addBindingLayout(sceneGraph->GetDynamicVertexWriteDescriptors()->m_Layout);

			pipeline = device->createComputePipeline(pipelineDesc);
			if (!pipeline)
				logger::error("VertexAnimation::CreatePipeline - Failed to create compute pipeline for entry point {}", entryPoint);  // [remake]
		};

		makePipeline(L"Main", "Main", m_ComputeShader, m_ComputePipeline);
		makePipeline(L"GrassMain", "GrassMain", m_GrassComputeShader, m_GrassComputePipeline);

		// [remake] VertexAnimDiag: pipeline creation used to fail silently.
		logger::info("[VertexAnimDiag] pipelines: main={} grass={}", m_ComputePipeline ? 1 : 0, m_GrassComputePipeline ? 1 : 0);
	}

	void VertexAnimation::QueueUpdate(BaseMesh* mesh, const VertexAnimationData& data)
	{
		std::scoped_lock lock(m_QueueMutex);
		m_QueuedMeshes[mesh] = data;
	}

	void VertexAnimation::QueueGrassUpdate(BaseMesh* mesh, const GrassWindData& data)
	{
		std::scoped_lock lock(m_QueueMutex);
		m_QueuedGrass[mesh] = data;
	}

	bool VertexAnimation::PrepareMeshes(nvrhi::ICommandList* commandList, uint32_t& numMeshes, uint32_t& numVertices)
	{
		m_PreparedMeshes.clear();  // [remake]
		for (auto& [mesh, data] : m_QueuedMeshes) {
			if (numMeshes >= MAX_MESHES) {
				logger::critical("VertexAnimation::PrepareMeshes - Exceeded maximum mesh update limit of {}", MAX_MESHES);
				break;
			}

			m_AnimationData[numMeshes++] = data;
			m_PreparedMeshes.push_back(mesh);  // [remake]
			numVertices = std::max(numVertices, data.VertexCount);
		}
		m_QueuedMeshes.clear();

		if (numMeshes == 0)
			return false;

		commandList->writeBuffer(m_Buffer.current(), m_AnimationData.data(), sizeof(VertexAnimationData) * numMeshes);
		return true;
	}

	bool VertexAnimation::PrepareGrass(nvrhi::ICommandList* commandList, uint32_t& numGroups, uint32_t& numVertices)
	{
		for (auto& [mesh, data] : m_QueuedGrass) {
			if (numGroups >= MAX_GRASS_GROUPS) {
				logger::critical("VertexAnimation::PrepareGrass - Exceeded maximum grass group update limit of {}", MAX_GRASS_GROUPS);
				break;
			}

			m_GrassData[numGroups++] = data;
			numVertices = std::max(numVertices, data.InstanceCount * data.VertexCount);
		}
		m_QueuedGrass.clear();

		if (numGroups == 0)
			return false;

		commandList->writeBuffer(m_GrassBuffer.current(), m_GrassData.data(), sizeof(GrassWindData) * numGroups);
		return true;
	}

	void VertexAnimation::CheckBindings()
	{
		const uint32_t currentSlot = GetRenderer()->GetCurrentSlot();
		if (m_BindingSets[currentSlot])
			return;

		auto* meshManager = Scene::GetSingleton()->GetSceneGraph()->GetMeshManager().get();

		nvrhi::BindingSetDesc bindingSetDesc;
		bindingSetDesc.bindings = {
			nvrhi::BindingSetItem::StructuredBuffer_SRV(0, m_Buffer[currentSlot]),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(1, m_GrassBuffer[currentSlot]),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(2, meshManager->GetInstanceTransformBuffer())
		};

		m_BindingSets[currentSlot] = GetRenderer()->GetDevice()->createBindingSet(bindingSetDesc, m_BindingLayout);
	}

	void VertexAnimation::Execute(nvrhi::ICommandList* commandList)
	{
		if (!m_ComputePipeline || !m_GrassComputePipeline) {
			// [remake] VertexAnimDiag: this early return was silent; log it once.
			static bool s_vaNullLogged = false;
			if (!s_vaNullLogged) {
				s_vaNullLogged = true;
				logger::info("[VertexAnimDiag] skipped: null pipeline");
			}
			return;
		}

		CheckBindings();

		uint32_t numMeshes = 0;
		uint32_t meshVertexCount = 0;
		uint32_t numGroups = 0;
		uint32_t grassVertexCount = 0;

		bool hasMeshes = false;
		bool hasGrass = false;
		{
			std::scoped_lock lock(m_QueueMutex);
			hasMeshes = PrepareMeshes(commandList, numMeshes, meshVertexCount);
			hasGrass = PrepareGrass(commandList, numGroups, grassVertexCount);
		}

		if (!hasMeshes && !hasGrass)
			return;

		// [remake] per-dispatch diagnostic logging retired; the one-shot pipeline
		// status log in CreatePipeline() is the only remaining VertexAnimDiag output.
		static bool s_vaDispatchLogEnabled = false;
		static int s_vaLogs = 0;
		if (s_vaDispatchLogEnabled && hasMeshes && s_vaLogs < 10) {
			s_vaLogs++;
			const auto& d0 = m_AnimationData[0];
			logger::info("[VertexAnimDiag] dispatch numMeshes={} meshVertexCount={} first: Index={} VertexCount={} Flags=0x{:X} Params=({:.3f},{:.3f},{:.3f})",
				numMeshes, meshVertexCount, d0.Index, d0.VertexCount, d0.Flags, d0.Params.x, d0.Params.y, d0.Params.z);
		}

		const uint32_t currentSlot = GetRenderer()->GetCurrentSlot();
		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		nvrhi::BindingSetVector bindings = {
			m_BindingSets[currentSlot],
			sceneGraph->GetVertexCopyDescriptors()->m_DescriptorTable,
			sceneGraph->GetDynamicVertexReadDescriptors()->m_DescriptorTable->GetDescriptorTable(),
			sceneGraph->GetAnimatedPositionWriteDescriptors()->m_DescriptorTable,
			sceneGraph->GetVertexWriteDescriptors()->m_DescriptorTable,
			sceneGraph->GetPrevPositionWriteDescriptors()->m_DescriptorTable,
			sceneGraph->GetDynamicVertexWriteDescriptors()->m_DescriptorTable
		};

		nvrhi::ComputeState state;
		state.bindings = bindings;

		if (hasMeshes) {
			// [remake] Transition the animation outputs (animated positions for SkinnedOutput meshes,
			// [remake] live vertices and prev positions) to UnorderedAccess before the dispatch; these
			// [remake] buffers are read as ShaderResource / AccelStructBuildInput elsewhere in the frame.
			for (auto* preparedMesh : m_PreparedMeshes) {
				if (auto* skinned = preparedMesh ? preparedMesh->AsSkinnedMesh() : nullptr)
					skinned->SetSkinningBufferStates(commandList, true);
				else if (auto* treeAnim = preparedMesh ? preparedMesh->AsTreeAnimMesh() : nullptr)
					treeAnim->SetAnimationBufferStates(commandList, true);  // [remake]
			}
			commandList->commitBarriers();  // [remake]

			state.pipeline = m_ComputePipeline;
			commandList->setComputeState(state);
			commandList->dispatch(numMeshes, Util::Math::DivideRoundUp(meshVertexCount, 32u));

			// [remake] Transition the animation outputs back to ShaderResource after the dispatch.
			for (auto* preparedMesh : m_PreparedMeshes) {
				if (auto* skinned = preparedMesh ? preparedMesh->AsSkinnedMesh() : nullptr)
					skinned->SetSkinningBufferStates(commandList, false);
				else if (auto* treeAnim = preparedMesh ? preparedMesh->AsTreeAnimMesh() : nullptr)
					treeAnim->SetAnimationBufferStates(commandList, false);  // [remake]
			}
			commandList->commitBarriers();  // [remake]
		}

		// Grass groups write disjoint dynamic buffers, so no barrier is needed against the mesh dispatch.
		if (hasGrass) {
			state.pipeline = m_GrassComputePipeline;
			commandList->setComputeState(state);
			commandList->dispatch(Util::Math::DivideRoundUp(grassVertexCount, 64u), numGroups);
		}
	}
}
