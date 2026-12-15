#pragma once

#include <PCH.h>

#include "Pass/RenderPass.h"
#include "CameraData.hlsli"
#include "framework/DescriptorTableManager.h"
#include "Util.h"

#include "Pass/Raytracing/Common/SceneTLAS.h"
#include "Pass/Raytracing/Common/LightTLAS.h"
#include "Pass/Raytracing/Common/SHaRC.h"

#include "Types/ShaderDefine.h"

#include "Events/ITLASUpdateListener.h"

#include "RemakeProbeData.hlsli"
#include "Weather/SharedWind.h"

#include <atomic>
#include <chrono>

namespace Pass::Utility { class Atmosphere; }

namespace Pass
{
	class PathTracing : public RenderPass, ITLASUpdateListener
	{
		// Reference mode (original single-pass) pipeline
		nvrhi::ShaderLibraryHandle m_ShaderLibrary;
		nvrhi::rt::PipelineHandle m_RayPipeline;
		nvrhi::rt::ShaderTableHandle m_ShaderTable;
		nvrhi::ShaderHandle m_ComputeShader;
		nvrhi::ComputePipelineHandle m_ComputePipeline;

		// Stable Planes BUILD pass pipeline
		nvrhi::ShaderHandle m_BuildComputeShader;
		nvrhi::ComputePipelineHandle m_BuildComputePipeline;
		nvrhi::rt::PipelineHandle m_BuildRayPipeline;
		nvrhi::rt::ShaderTableHandle m_BuildShaderTable;

		// Stable Planes FILL pass pipeline
		nvrhi::ShaderHandle m_FillComputeShader;
		nvrhi::ComputePipelineHandle m_FillComputePipeline;
		nvrhi::rt::PipelineHandle m_FillRayPipeline;
		nvrhi::rt::ShaderTableHandle m_FillShaderTable;

		nvrhi::BindingLayoutHandle m_BindingLayout;
		eastl::array<nvrhi::BindingSetHandle, Constants::MAX_FRAMES_IN_FLIGHT> m_BindingSets;

		nvrhi::SamplerHandle m_LinearWrapSampler;
		nvrhi::SamplerHandle m_LinearClampSampler;
		nvrhi::SamplerHandle m_PointWrapSampler;

		SceneTLAS* m_SceneTLAS;

		// [remake] center-pixel probe: GPU record + staging readback, armed for N seconds.
		nvrhi::BufferHandle m_ProbeBuffer;
		nvrhi::BufferHandle m_WeatherCells, m_WeatherPixels;
		nvrhi::ComputePipelineHandle m_LocalWeatherPipeline;
		bool m_ClearWeather=true;
		bool m_WindSample=false;
		nvrhi::BufferHandle m_WindReadback,m_ViewReadback;
        uint64_t m_ViewFrame{};
        int64_t m_NextView{};
		std::unique_ptr<AtmosphereData> m_WindMetadata=std::make_unique<AtmosphereData>();
		uint64_t m_WindFrame=0;
		void UpdateWindGrid(nvrhi::ICommandList* commandList);
		nvrhi::BufferHandle m_ProbeStaging;
		std::chrono::steady_clock::time_point m_ProbeEndTime{};
		std::chrono::steady_clock::time_point m_ProbeLastSample{};
		bool m_ProbeCopyPending = false;
		// [remake] frame that recorded the pending staging copy (must complete before mapBuffer)
		uint64_t m_ProbeCopyFrame = 0;
		std::uint32_t m_ProbeSamples = 0;
		void CreateProbeBuffers();
		void ReadProbe(nvrhi::ICommandList* commandList, bool active);

		SHaRC* m_SHaRC;
		Utility::Atmosphere* m_Atmosphere;

		eastl::vector<ShaderDefine> m_Defines;

		eastl::array<bool, Constants::MAX_FRAMES_IN_FLIGHT> m_BindingSetDirty {};
		uint64_t m_ClusterTriMapVersion = 0;
		bool m_UseStablePlanes = false;  // Toggle for stable planes vs reference mode
		bool m_UseRestirGI = false;
	bool m_RemakePipeline = false;  // [remake] Э2: свой трейсер (shaders/pathtracer/RemakePathTracing.hlsl)
		bool m_UseRayQuery = true;  // Backend snapshot used by the current layout/pipeline (see Renderer::UseRayQuery)
	public:
		void SceneTexturesChanged() override { m_BindingSetDirty.fill(true); }
		PathTracing(Renderer* renderer, SceneTLAS* m_SceneTLAS, SHaRC* sharc, Utility::Atmosphere* atmosphere);

		virtual void Initialize() override;

		void OnTLASResized([[maybe_unused]] TopLevelAS& tlas) override
		{
			m_BindingSetDirty.fill(true);
		}

		virtual void ResolutionChanged(uint2 resolution) override;

		virtual void SettingsChanged(const Settings& settings) override;

		void CreateBindingLayout();

		virtual void CreatePipeline() override;

		void CreateRayTracingPipeline();
		void CreateRayTracingPipelineForMode(int mode, nvrhi::rt::PipelineHandle& outPipeline, nvrhi::rt::ShaderTableHandle& outShaderTable);

		void CreateComputePipeline();
		void CreateComputePipelineForMode(int mode, nvrhi::ShaderHandle& outShader, nvrhi::ComputePipelineHandle& outPipeline);

		void CheckBindings();

		virtual void Execute(nvrhi::ICommandList* commandList) override;

		void ExecuteDispatch(nvrhi::ICommandList* commandList, nvrhi::rt::PipelineHandle rayPipeline, nvrhi::rt::ShaderTableHandle shaderTable, nvrhi::ComputePipelineHandle computePipeline);

		// [remake] arm the center-pixel probe (only meaningful with RemakePipeline).
		~PathTracing() override { RemakeWeather::sceneSample.store(nullptr); RemakeWeather::windGrid.store(nullptr); }
		void TriggerProbe(float seconds = 5.0f);
		bool IsProbeActive() const;

		// [remake][probe] SceneTLAS folds RemakeProbeActive into its ONE per-frame CB write.
		// SceneTLAS::Execute runs before PathTracing::Execute, so the flag must be published
		// when the probe is armed (time-based), not when the PT pass notices it one frame later.
		static bool ProbeArmed();

		inline static std::atomic<bool> s_ProbeArmed{ false };
	};
}