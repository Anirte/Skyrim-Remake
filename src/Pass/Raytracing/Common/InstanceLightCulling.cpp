#include "InstanceLightCulling.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Util.h"
#include "DeveloperSettings.h"
#include "DeveloperSettings.h"

namespace Pass
{
	namespace
	{
		struct PushConstants
		{
			uint32_t NumInstances;
			uint32_t NumLights;
			uint32_t ListCapacity;
			uint32_t Pad;
		};

		constexpr uint32_t kThreadGroupSize = 64;
	}

	InstanceLightCulling::InstanceLightCulling(Renderer* renderer)
		: RenderPass(renderer)
	{
	}

	void InstanceLightCulling::Initialize()
	{
		CreateBindingLayout();
		CreatePipeline();
	}

	void InstanceLightCulling::CreateBindingLayout()
	{
		nvrhi::BindingLayoutDesc desc;
		desc.visibility = nvrhi::ShaderType::Compute;
		desc.bindings = {
			nvrhi::BindingLayoutItem::PushConstants(0, sizeof(PushConstants)),
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0), // Lights
			nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1), // InstanceBounds
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0), // Instances
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1), // InstanceLightList
			nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2)  // LightCounter
		};

		m_BindingLayout = GetRenderer()->GetDevice()->createBindingLayout(desc);
	}

	void InstanceLightCulling::CreatePipeline()
	{
		auto device = GetRenderer()->GetDevice();

		winrt::com_ptr<IDxcBlob> shaderBlob;
		ShaderUtils::CompileShader(shaderBlob, L"data/shaders/old/InstanceLightCulling.hlsl", {}, ShaderStage::Compute);
		if (!shaderBlob)
			return;

		m_ComputeShader = device->createShader({ nvrhi::ShaderType::Compute, "Instance Light Culling", "Main" }, shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
		if (!m_ComputeShader)
			return;

		m_ComputePipeline = device->createComputePipeline(
			nvrhi::ComputePipelineDesc().setComputeShader(m_ComputeShader).addBindingLayout(m_BindingLayout));
	}

	void InstanceLightCulling::CheckBindings()
	{
		uint32_t currentSlot = GetRenderer()->GetCurrentSlot();
		if (!m_BindingSetDirty[currentSlot] && m_BindingSets[currentSlot])
			return;

		auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();

		nvrhi::BindingSetDesc desc;
		desc.bindings = {
			nvrhi::BindingSetItem::PushConstants(0, sizeof(PushConstants)),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(0, sceneGraph->GetLightBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_SRV(1, sceneGraph->GetInstanceBoundBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_UAV(0, sceneGraph->GetInstanceBuffer()),
			nvrhi::BindingSetItem::StructuredBuffer_UAV(1, sceneGraph->GetInstanceLightList()),
			nvrhi::BindingSetItem::StructuredBuffer_UAV(2, sceneGraph->GetInstanceLightCounter())
		};

		m_BindingSets[currentSlot] = GetRenderer()->GetDevice()->createBindingSet(desc, m_BindingLayout);
		m_BindingSetDirty[currentSlot] = false;
	}

	void InstanceLightCulling::Execute(nvrhi::ICommandList* commandList)
	{
		auto* scene = Scene::GetSingleton();
		auto* sceneGraph = scene->GetSceneGraph();

		// Per-instance lists are ignored by the shaders when all lights are evaluated globally.
		if (scene->m_Settings.ExperimentalSettings.GlobalLights) {
			if (DeveloperSettings::Get().debugCull) {
				static bool loggedGlobal = false;
				if (!loggedGlobal) {
					loggedGlobal = true;
					logger::info("[Cull] skipped: GlobalLights is on (lights={})", sceneGraph->GetLights().size());
				}
			}
			return;
		}

		const bool debugCull = DeveloperSettings::Get().debugCull;
		static bool loggedOnce = false;
		if (debugCull && !loggedOnce) {
			loggedOnce = true;
			logger::info("[Cull] execute: instances={} lights={} pipeline={}",
				sceneGraph->GetNumInstancesFrame(), sceneGraph->GetLights().size(), m_ComputePipeline ? 1 : 0);
		}

		// One-shot readback of the previous frame's counter: proves whether per-instance light
		// lists are built at all (without them point lights contribute nothing).
		if (debugCull && m_ReadbackPending && m_ReadbackBuffer) {
			if (void* mapped = GetRenderer()->GetDevice()->mapBuffer(m_ReadbackBuffer, nvrhi::CpuAccessMode::Read)) {
				const auto total = *static_cast<std::uint32_t*>(mapped);
				GetRenderer()->GetDevice()->unmapBuffer(m_ReadbackBuffer);
				static std::uint32_t probeFrame = 0;
				if ((probeFrame++ % 60) == 0) {
					logger::info("[Cull] totalLightRefs={} lights={}", total, sceneGraph->GetLights().size());
				}
			}
			m_ReadbackPending = false;
		}

		// Dump the first light the shader will see: shows whether colour/fade/radius/position on
		// the GPU are sane, which is where a "no local light" frame usually breaks.
		if (debugCull && m_LightReadbackPending && m_LightReadback) {
			if (void* mapped = GetRenderer()->GetDevice()->mapBuffer(m_LightReadback, nvrhi::CpuAccessMode::Read)) {
				const auto* data = static_cast<const float*>(mapped);
				logger::info("[Cull] light0: pos=({:.1f},{:.1f},{:.1f}) invRadius={:.6f} colorHalf0=0x{:04X} colorHalf1=0x{:04X} radiusHalf=0x{:04X} fade={:.4f} typeFlags=0x{:04X}",
					data[0], data[1], data[2], data[3],
					*reinterpret_cast<const std::uint32_t*>(&data[4]) & 0xFFFF,
					(*reinterpret_cast<const std::uint32_t*>(&data[4]) >> 16) & 0xFFFF,
					*reinterpret_cast<const std::uint32_t*>(&data[8]) & 0xFFFF,
					data[12],
					*reinterpret_cast<const std::uint32_t*>(&data[13]) & 0xFFFF);
				GetRenderer()->GetDevice()->unmapBuffer(m_LightReadback);
			}
			m_LightReadbackPending = false;
		}

		const uint32_t numInstances = sceneGraph->GetNumInstancesFrame();
		if (numInstances == 0 || !m_ComputePipeline)
			return;

		CheckBindings();

		const uint32_t currentSlot = GetRenderer()->GetCurrentSlot();

		nvrhi::ComputeState state;
		state.pipeline = m_ComputePipeline;
		state.bindings = { m_BindingSets[currentSlot] };
		commandList->setComputeState(state);

		const PushConstants pc = {
			numInstances,
			// Must be the number of LightData entries actually written (real lights + synthetic candles).
			// GetLights().size() counts tracked BSLight records only, so the culling shader never put the
			// synthetic candles into InstanceLightList and PathTracing could not see them at all.
			std::min(sceneGraph->GetNumWrittenLights(), Constants::LIGHTS_MAX),
			Constants::INSTANCE_LIGHT_LIST_MAX,
			0
		};
		commandList->setPushConstants(&pc, sizeof(pc));

		// Reset the atomic write cursor before instances reserve ranges.
		commandList->clearBufferUInt(sceneGraph->GetInstanceLightCounter(), 0);

		const uint32_t threadGroups = Util::Math::DivideRoundUp(numInstances, kThreadGroupSize);
		commandList->dispatch(threadGroups, 1, 1);

		if (debugCull) {
			if (!m_ReadbackBuffer) {
				nvrhi::BufferDesc desc{};
				desc.byteSize = 16;
				desc.setCpuAccess(nvrhi::CpuAccessMode::Read);
				desc.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
				desc.debugName = "Instance Light Counter Readback";
				m_ReadbackBuffer = GetRenderer()->GetDevice()->createBuffer(desc);
			}
			if (m_ReadbackBuffer) {
				commandList->copyBuffer(m_ReadbackBuffer, 0, sceneGraph->GetInstanceLightCounter(), 0, 4);
				m_ReadbackPending = true;
			}
			if (!m_LightReadback) {
				nvrhi::BufferDesc desc{};
				desc.byteSize = 256;
				desc.setCpuAccess(nvrhi::CpuAccessMode::Read);
				desc.enableAutomaticStateTracking(nvrhi::ResourceStates::CopyDest);
				desc.debugName = "First Light Readback";
				m_LightReadback = GetRenderer()->GetDevice()->createBuffer(desc);
			}
			if (m_LightReadback) {
				commandList->copyBuffer(m_LightReadback, 0, sceneGraph->GetLightBuffer(), 0, 64);
				m_LightReadbackPending = true;
			}
		}
	}
}
