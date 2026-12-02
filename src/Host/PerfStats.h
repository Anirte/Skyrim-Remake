#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Light-related frame timings, published by the render thread and read by the performance
// overlay on the present thread. Both sides only touch this through the accessors below.
namespace Host
{
	namespace Perf
	{
		struct PassEntry
		{
			std::string name;
			float gpuMs = 0.0f;
			float cpuMs = 0.0f;
		};

		struct Snapshot
		{
			std::vector<PassEntry> passes;
			float frameGpuMs = 0.0f;
			float frameCpuMs = 0.0f;

			bool linearLighting = false;
			bool acescg = false;
			bool interior = false;
			bool openSky = false;
			float directional[3] = {};
			float directionalFade = 0.0f;
			float sky[3] = {};

			int bounces = 0;
			int samplesPerPixel = 0;
			int denoiser = 0;

			std::uint32_t lightsActive = 0;
			std::uint32_t lightsWritten = 0;
			std::uint32_t shadowLights = 0;
			float updateLightsMs = 0.0f;

			std::uint64_t frameIndex = 0;
			bool valid = false;
		};

		void Publish(const Snapshot& a_snapshot);

		Snapshot Get();

		// The performance overlay needs per-pass CPU/GPU timings even when the debug TimingMode is
		// disabled, so the present thread flips this flag while the overlay is on and the render thread
		// treats it like TimingMode::Standard.
		void SetStatsEnabled(bool a_enabled);
		bool StatsEnabled();
	}
}
