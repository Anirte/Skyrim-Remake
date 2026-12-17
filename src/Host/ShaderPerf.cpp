#include "ShaderPerf.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>

namespace Host::ShaderPerf
{
	namespace
	{
		constexpr int kTypeCount = 16;
		constexpr double kSmoothing = 0.15; // EMA weight of the newest frame

		std::array<std::atomic<std::uint32_t>, kTypeCount> g_drawCalls{};
		std::array<std::atomic<std::uint64_t>, kTypeCount> g_cpuNs{};

		struct Smoothed
		{
			double draws = 0.0;
			double ms = 0.0;
		};
		std::array<Smoothed, kTypeCount> g_smoothed{};
		std::uint64_t g_frames = 0;

		std::mutex g_mutex;
		Snapshot g_snapshot;

		const char* TypeName(int a_type)
		{
			// RE::BSShader::Type (CommonLibSSE-NG)
			switch (a_type) {
			case 0: return "None";
			case 1: return "Grass";
			case 2: return "Sky";
			case 3: return "Water";
			case 4: return "BloodSplatter";
			case 5: return "ImageSpace";
			case 6: return "Lighting";
			case 7: return "Effect";
			case 8: return "Utility";
			case 9: return "DistantTree";
			case 10: return "Particle";
			default: return nullptr;
			}
		}

		std::string NameFor(int a_type)
		{
			if (const char* n = TypeName(a_type))
				return n;
			return "Type" + std::to_string(a_type);
		}
	}

	void RecordPass(int a_shaderType, double a_cpuMs)
	{
		if (a_shaderType < 0 || a_shaderType >= kTypeCount)
			return;
		const auto idx = static_cast<std::size_t>(a_shaderType);
		g_drawCalls[idx].fetch_add(1, std::memory_order_relaxed);
		if (a_cpuMs > 0.0)
			g_cpuNs[idx].fetch_add(static_cast<std::uint64_t>(a_cpuMs * 1.0e6), std::memory_order_relaxed);
	}

	void EndFrame()
	{
		std::array<std::uint32_t, kTypeCount> frameDraws{};
		std::array<std::uint64_t, kTypeCount> frameNs{};
		for (int i = 0; i < kTypeCount; ++i) {
			const auto idx = static_cast<std::size_t>(i);
			frameDraws[idx] = g_drawCalls[idx].exchange(0, std::memory_order_relaxed);
			frameNs[idx] = g_cpuNs[idx].exchange(0, std::memory_order_relaxed);
		}

		Snapshot next;
		next.frames = ++g_frames;
		for (int i = 0; i < kTypeCount; ++i) {
			const auto idx = static_cast<std::size_t>(i);
			const double curMs = static_cast<double>(frameNs[idx]) / 1.0e6;
			auto& sm = g_smoothed[idx];
			if (sm.draws == 0.0 && frameDraws[idx] == 0 && curMs == 0.0)
				continue;
			sm.draws += (static_cast<double>(frameDraws[idx]) - sm.draws) * kSmoothing;
			sm.ms += (curMs - sm.ms) * kSmoothing;
			if (sm.draws < 0.5 && sm.ms < 0.005)
				continue;
			Row row;
			row.type = i;
			row.name = NameFor(i);
			row.drawCalls = static_cast<std::uint32_t>(std::lround(sm.draws));
			row.frameMs = static_cast<float>(sm.ms);
			row.costPerCallUs = sm.draws > 0.0 ? static_cast<float>(sm.ms * 1000.0 / sm.draws) : 0.0f;
			next.totalMs += row.frameMs;
			next.rows.push_back(std::move(row));
		}
		std::sort(next.rows.begin(), next.rows.end(), [](const Row& a, const Row& b) {
			return a.name < b.name;
		});

		std::lock_guard lock(g_mutex);
		g_snapshot = std::move(next);
	}

	Snapshot Get()
	{
		std::lock_guard lock(g_mutex);
		return g_snapshot;
	}
}
