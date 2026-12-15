#include "RenderNode.h"
#include "Utils/DredMarkers.h"
#include "Scene.h"
#include "Renderer.h"
#include "Host/PerfStats.h"

#include <chrono>
#include <mutex>
#include <string>

namespace
{
	std::mutex g_lastPassMutex;
	eastl::string g_lastPassName;
	uint64_t g_lastPassFrame = 0;
}

eastl::string GetLastExecutedPassName()
{
	std::scoped_lock lock(g_lastPassMutex);
	return g_lastPassName;
}

uint64_t GetLastExecutedPassFrame()
{
	std::scoped_lock lock(g_lastPassMutex);
	return g_lastPassFrame;
}

void RenderNode::ResolutionChanged(uint2 resolution)
{
	if (!m_Enabled)
		return;

	if (m_RenderPass)
		m_RenderPass->ResolutionChanged(resolution);
}

void RenderNode::SettingsChanged(const Settings& settings)
{
	if (m_RenderPass)
		m_RenderPass->SettingsChanged(settings);
}

void RenderNode::Execute(nvrhi::ICommandList* commandList)
{
	auto currentSlot = Renderer::GetSingleton()->GetCurrentSlot();

	if (!IsActive()) {
		m_ExecutedThisFrame[currentSlot] = false;
		return;
	}

	m_ExecutedThisFrame[currentSlot] = true;

	if (m_RenderPass) {
		m_RenderPass->EnsureInitialized();

		// Unconditional PIX markers: DRED v1.2 breadcrumb contexts are built from these names.
		const std::string passMarker = std::format("{} - Pass", m_Name.c_str());
		DredMarkers::Begin(commandList, passMarker.c_str());

		{
			std::scoped_lock lock(g_lastPassMutex);
			g_lastPassName = m_Name;
			g_lastPassFrame = Renderer::GetSingleton()->GetFrameIndex();
		}

		// The MCP bridge (skyrim_perf_stats) and the overlay both read per-pass timings, so queries are
		// recorded whenever the perf stats are enabled, even with TimingMode::Disabled.
		const auto& debugSettings = Scene::GetSingleton()->m_Settings.DebugSettings;
		if (debugSettings.Timings != TimingMode::Disabled || Host::Perf::StatsEnabled()) {
			if (!m_TimerQueries[currentSlot])
				m_TimerQueries[currentSlot] = Renderer::GetSingleton()->GetDevice()->createTimerQuery();

			commandList->beginTimerQuery(m_TimerQueries[currentSlot]);

			auto cpuStart = std::chrono::high_resolution_clock::now();

			m_RenderPass->Execute(commandList);

			auto cpuEnd = std::chrono::high_resolution_clock::now();

			commandList->endTimerQuery(m_TimerQueries[currentSlot]);

			m_CpuTimes[currentSlot] = std::chrono::duration<float, std::milli>(cpuEnd - cpuStart).count();
		} else {
			m_RenderPass->Execute(commandList);
		}

		DredMarkers::End(commandList);
	}
}
