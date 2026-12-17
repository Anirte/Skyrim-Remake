#include "LandLODOccluder.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Core/Mesh/LandLODMesh.h"  // [remake] SetOcclusionBufferStates

namespace Pass
{
	LandLODOccluder::LandLODOccluder(Renderer* renderer)
		: RenderPass(renderer)
	{
		m_Buffer = Util::CreateStructuredRingBuffer<LandLODUpdate>(renderer->GetDevice(), MAX_MESHES, "Land LOD Update Buffer");
	}

	void LandLODOccluder::Initialize()
	{
		CreateBindingLayout();
		CreatePipeline();
	}

	void LandLODOccluder::CreateBindingLayout()
	{
		nvrhi::BindingLayoutDesc globalBindingLayoutDesc;
		globalBindingLayoutDesc.visibility = nvrhi::ShaderType::Compute;
		globalBindingLayoutDesc.bindings = {
			nvrhi::BindingLayoutItem::PushConstants(0, sizeof(float4)),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0)
		};

		m_BindingLayout = GetRenderer()->GetDevice()->createBindingLayout(globalBindingLayoutDesc);
	}

	void LandLODOccluder::CreatePipeline()
	{
		auto device = GetRenderer()->GetDevice();

		winrt::com_ptr<IDxcBlob> shaderBlob;
		ShaderUtils::CompileShader(shaderBlob, L"data/shaders/old/LandLODOccluder.hlsl", {}, ShaderStage::Compute);
		if (!shaderBlob) {
			// [remake] pipeline creation used to fail silently
			logger::error("LandLODOccluder::CreatePipeline - failed to compile 'shaderBlob'");
			return;
		}
		m_ComputeShader = device->createShader({ nvrhi::ShaderType::Compute, "", "Main" }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());

		if (!m_ComputeShader)
			return;

		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		auto pipelineDesc = nvrhi::ComputePipelineDesc()
			.setComputeShader(m_ComputeShader)
			.addBindingLayout(m_BindingLayout)
			.addBindingLayout(sceneGraph->GetVertexCopyDescriptors()->m_Layout)
			.addBindingLayout(sceneGraph->GetVertexWriteDescriptors()->m_Layout);

		m_ComputePipeline = device->createComputePipeline(pipelineDesc);
		if (!m_ComputePipeline)
			logger::error("LandLODOccluder::CreatePipeline - failed to create the compute pipeline");  // [remake]
	}

	bool LandLODOccluder::PrepareResources(nvrhi::ICommandList* commandList, uint32_t& numMeshes, uint32_t& numVertices)
	{
		// [remake] Drain the pending updates under SceneGraph's lock: the writers run inside the
		// Phase B ParallelFor, this pass runs on the render thread.
		eastl::vector<LandLODUpdate> updates;
		m_UpdateMeshes.clear();
		Scene::GetSingleton()->GetSceneGraph()->ConsumeLandLODUpdates(updates, &m_UpdateMeshes);

		for (const auto& update : updates) {
			m_VertexUpdateData[numMeshes++] = update;

			numVertices = std::max(numVertices, update.VertexCount);

			if (numMeshes >= MAX_MESHES) {
				logger::critical("LandLODOccluder::PrepareResources - Exceeded maximum geometry update limit of {}", MAX_MESHES);
				break;
			}
		}

		if (numMeshes == 0)
			return false;

		commandList->writeBuffer(m_Buffer.current(), m_VertexUpdateData.data(), sizeof(LandLODUpdate) * numMeshes);

		return true;
	}

	void LandLODOccluder::CheckBindings()
	{
		uint32_t currentSlot = GetRenderer()->GetCurrentSlot();
		if (!m_BindingSetDirty[currentSlot] && m_BindingSets[currentSlot])
			return;

		nvrhi::BindingSetDesc bindingSetDesc;
		bindingSetDesc.bindings = {
			nvrhi::BindingSetItem::PushConstants(0, sizeof(float4)),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(0, m_Buffer[currentSlot])
		};

		m_BindingSets[currentSlot] = GetRenderer()->GetDevice()->createBindingSet(bindingSetDesc, m_BindingLayout);

		m_BindingSetDirty[currentSlot] = false;
	}

	void LandLODOccluder::Execute(nvrhi::ICommandList* commandList)
	{

		// [remake] CreatePipeline() logs and bails out when the pipeline is missing.
		if (!m_ComputePipeline)
			return;
		CheckBindings();

		uint32_t numMeshes = 0;
		uint32_t vertexCount = 0;

		if (!PrepareResources(commandList, numMeshes, vertexCount))
			return;

		// [remake] The dispatch writes m_LiveVertexBuffer through the bindless write table: move the
		// landing buffers to UnorderedAccess and flush the barriers before the compute state is set.
		for (auto* mesh : m_UpdateMeshes) {
			if (mesh)
				mesh->SetOcclusionBufferStates(commandList, true);
		}
		commandList->commitBarriers();

		uint32_t currentSlot = GetRenderer()->GetCurrentSlot();

		auto* scene = Scene::GetSingleton();
		auto* sceneGraph = scene->GetSceneGraph();

		nvrhi::BindingSetVector bindings = {
			m_BindingSets[currentSlot],
			sceneGraph->GetVertexCopyDescriptors()->m_DescriptorTable,
			sceneGraph->GetVertexWriteDescriptors()->m_DescriptorTable
		};

		nvrhi::ComputeState state;
		state.pipeline = m_ComputePipeline;
		state.bindings = bindings;
		commandList->setComputeState(state);

#if defined(SKYRIM)
		float4 loadedRange = *reinterpret_cast<float4*>(&RE::BSShaderManager::State::GetSingleton().loadedRange);
#else
		float4 loadedRange = { 0, 0, 0, 0 };
#endif

		// The original code subtracts posAdjust.x/y but the world matrix used in the original shader does not contain translation (posAdjust)
		float4 highDetailRange = loadedRange - float4(0, 0, 15.0f, 15.0f);
		commandList->setPushConstants(&highDetailRange, sizeof(float4));

		auto vertexGroups = Util::Math::DivideRoundUp(vertexCount, 32u);
		commandList->dispatch(numMeshes, vertexGroups);

		// [remake] Hand the buffers back to the trace/BLAS readers once the occluder has finished.
		for (auto* mesh : m_UpdateMeshes) {
			if (mesh)
				mesh->SetOcclusionBufferStates(commandList, false);
		}
		commandList->commitBarriers();
	}
}
