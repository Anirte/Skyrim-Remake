#pragma once

#include <Windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Per-shader-type engine draw-call stats for the Performance overlay and the MCP backend.
// Fed from the BSBatchRenderer::RenderPassImmediately hook: every forwarded engine draw call
// increments its shader type's counter and adds the measured CPU cost of the call.
namespace Host::ShaderPerf
{
	struct Row
	{
		int type = 0;
		std::string name;
		std::uint32_t drawCalls = 0;   // smoothed per-frame draw calls
		float frameMs = 0.0f;          // smoothed per-frame CPU time inside the pass hook
		float costPerCallUs = 0.0f;    // frameMs / drawCalls, microseconds
	};

	struct Snapshot
	{
		std::vector<Row> rows;         // sorted by shader type name (ascending)
		float totalMs = 0.0f;          // sum of rows[].frameMs
		std::uint64_t frames = 0;      // rolled frames since start
	};

	// Counts one engine draw call of a_shaderType (RE::BSShader::Type as int) and adds a_cpuMs.
	// Allocation-free and lock-free; safe to call from the engine render thread on every pass.
	void RecordPass(int a_shaderType, double a_cpuMs);

	// Call once per frame (start of the world draw): rolls the finished frame into the smoothed
	// snapshot that Get() serves to the overlay and the MCP bridge.
	void EndFrame();

	// Snapshot for the present thread / MCP bridge (locks only around a short copy).
	Snapshot Get();

	// Times a_fn() around the engine draw and records it under a_shaderType (-1 skips counting).
	template <class Fn>
	inline void TimePassMs(int a_shaderType, Fn&& a_fn)
	{
		static const double freq = [] {
			LARGE_INTEGER f{};
			QueryPerformanceFrequency(&f);
			return static_cast<double>(f.QuadPart);
		}();
		LARGE_INTEGER t0{}, t1{};
		QueryPerformanceCounter(&t0);
		a_fn();
		QueryPerformanceCounter(&t1);
		if (a_shaderType >= 0) {
			RecordPass(a_shaderType, static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / freq);
		}
	}
}
