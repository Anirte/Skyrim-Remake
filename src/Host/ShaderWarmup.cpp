#include "ShaderWarmup.h"

#include "Utils/Shader.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>

namespace
{
	using Defines = eastl::vector<ShaderDefine>;

	constexpr const wchar_t* kPathTracing = L"data/shaders/old/raytracing/PathTracing/RayGeneration.hlsl";
	// [remake] Single-permutation entry point of the remake pipeline (see
	// PathTracing::CreateComputePipelineForMode).
	constexpr const wchar_t* kRemakePathTracing = L"data/shaders/pathtracer/RemakePathTracing.hlsl";
	constexpr const wchar_t* kSharcResolve = L"data/shaders/old/SharcResolve.hlsl";
	constexpr const wchar_t* kPostProcess = L"data/shaders/old/PostProcess.hlsl";
	constexpr const wchar_t* kPTComposite = L"data/shaders/old/PTComposite.hlsl";
	constexpr const wchar_t* kRemakeComposite = L"data/shaders/pathtracer/RemakeComposite.hlsl";  // [remake]
	constexpr const wchar_t* kAccumulation = L"data/shaders/old/Accumulation.hlsl";

	constexpr const wchar_t* kReSTIRShaders[] = {
		L"data/shaders/old/raytracing/RTXDI/ReSTIRGI/GITemporalResampling.hlsl",
		L"data/shaders/old/raytracing/RTXDI/ReSTIRGI/GISpatialResampling.hlsl",
		L"data/shaders/old/raytracing/RTXDI/ReSTIRGI/GIFusedResampling.hlsl",
		L"data/shaders/old/raytracing/RTXDI/ReSTIRGI/GIFinalShading.hlsl"
	};

	// Mirrors PathTracing::CreateComputePipelineForMode / SHaRC::CreateUpdateComputePipeline.
	Defines PathTracingDefines(const Settings& a_settings, bool a_sharc, bool a_sharcUpdate, bool a_withMode)
	{
		Defines defines = Util::Shader::GetPathTracingDefines(a_settings, a_sharc, a_sharcUpdate);
		defines.emplace_back(L"USE_RAY_QUERY", L"1");
		if (a_withMode) {
			defines.emplace_back(L"PATH_TRACER_MODE", L"0");
		}
		return defines;
	}

	// Mirrors ReSTIRGIPass::CreatePipeline.
	Defines ReSTIRDefines(const Settings& a_settings)
	{
		Defines defines = Util::Shader::GetRaytracingDefines(a_settings, false, false);
		defines.emplace_back(L"USE_RAY_QUERY", L"1");
		return defines;
	}

	void AddJob(std::vector<Host::ShaderWarmup::Job>& a_jobs, const wchar_t* a_path, ShaderStage a_stage,
		const wchar_t* a_entryPoint, Defines a_defines, const std::string& a_label)
	{
		Host::ShaderWarmup::Job job;
		job.path = a_path;
		job.stage = a_stage;
		job.entryPoint = a_entryPoint;
		job.defines = std::move(a_defines);
		job.label = a_label;
		a_jobs.push_back(std::move(job));
	}

	// Cache key equivalent: the same file, stage, entry point and define set produces the same blob.
	std::string JobKey(const Host::ShaderWarmup::Job& a_job)
	{
		std::string key;
		for (const wchar_t* p = a_job.path; p && *p; ++p) {
			key.push_back(static_cast<char>(*p));
		}
		key += '#';
		key += std::to_string(static_cast<int>(a_job.stage));
		key += '#';
		for (const wchar_t* p = a_job.entryPoint; p && *p; ++p) {
			key.push_back(static_cast<char>(*p));
		}
		for (const auto& define : a_job.defines) {
			key += '|';
			for (const auto c : define.name) {
				key.push_back(static_cast<char>(c));
			}
			key += '=';
			for (const auto c : define.value) {
				key.push_back(static_cast<char>(c));
			}
		}
		return key;
	}

	// Every permutation the in-game menu can produce. Bounces / SPP / Russian roulette are excluded:
	// they are read from RaytracingData and never change the shader key. Debug views
	// (PT_DEBUG_VIEW / AlbedoDebug) are compiled on demand and are not warmed here.
	std::vector<Host::ShaderWarmup::Job> BuildAllJobs(const Settings& a_baseSettings)
	{
		std::vector<Host::ShaderWarmup::Job> jobs;

		char label[128];
		for (int nrd = 0; nrd < 2; ++nrd) {
			for (int restir = 0; restir < 2; ++restir) {
				for (int sharc = 0; sharc < 2; ++sharc) {
					for (int globalLights = 0; globalLights < 2; ++globalLights) {
						Settings s = a_baseSettings;
						s.GeneralSettings.Denoiser = nrd ? Denoiser::NRD_Relax : Denoiser::None;
						s.ReSTIRGI.Enabled = restir != 0;
						s.SHaRCSettings.Enabled = sharc != 0;
						s.ExperimentalSettings.GlobalLights = globalLights != 0;

						std::snprintf(label, sizeof(label), "Path tracing (nrd=%d restir=%d sharc=%d gl=%d)",
							nrd, restir, sharc, globalLights);
						AddJob(jobs, kPathTracing, ShaderStage::Compute, L"Main",
							PathTracingDefines(s, true, false, true), label);

						if (s.AdvancedSettings.StablePlanes) {
							Defines build = PathTracingDefines(s, true, false, false);
							build.emplace_back(L"PATH_TRACER_MODE", L"1");
							AddJob(jobs, kPathTracing, ShaderStage::Compute, L"Main", std::move(build), "Path tracing (stable planes BUILD)");

							Defines fill = PathTracingDefines(s, true, false, false);
							fill.emplace_back(L"PATH_TRACER_MODE", L"2");
							AddJob(jobs, kPathTracing, ShaderStage::Compute, L"Main", std::move(fill), "Path tracing (stable planes FILL)");
						}

						if (sharc) {
							std::snprintf(label, sizeof(label), "SHaRC update (nrd=%d restir=%d gl=%d)", nrd, restir, globalLights);
							AddJob(jobs, kPathTracing, ShaderStage::Compute, L"Main",
								PathTracingDefines(s, true, true, false), label);
						}
					}
				}
			}
		}

		{
			Defines defines = {
				{ L"LINEAR_BLOCK_SIZE", L"256" },
				{ L"SHARC", L"" },
				{ L"SHARC_UPDATE", L"0" },
				{ L"SHARC_RESOLVE", L"1" }
			};
			AddJob(jobs, kSharcResolve, ShaderStage::Compute, L"Main", std::move(defines), "SHaRC resolve");
		}

		// [remake] The remake graph has no upstream ReSTIR GI pass. Keep these
		// variants for the legacy graph even when GI is currently disabled: it can be toggled live.
		if (!a_baseSettings.GeneralSettings.RemakePipeline) {
			for (int globalLights = 0; globalLights < 2; ++globalLights) {
				Settings s = a_baseSettings;
				s.ExperimentalSettings.GlobalLights = globalLights != 0;
				for (const wchar_t* path : kReSTIRShaders) {
					AddJob(jobs, path, ShaderStage::Compute, L"Main", ReSTIRDefines(s), "ReSTIR GI resampling");
				}
			}
		}

		AddJob(jobs, kPostProcess, ShaderStage::Compute, L"main", {}, "Post process (no denoiser)");
		for (int water = 0; water < 2; ++water) {
			Defines defines = { { L"NRD", L"1" } };
			if (water) {
				defines.push_back({ L"WATER_INDIRECT_LIGHTING", L"1" });
			}
			AddJob(jobs, kPostProcess, ShaderStage::Compute, L"main", std::move(defines),
				water ? "Post process (NRD + water)" : "Post process (NRD)");
		}

		AddJob(jobs, kPTComposite, ShaderStage::Compute, L"Main",
			{ { L"NRD", L"1" }, { L"NRD_REBLUR", L"1" } }, "PT composite (Reblur)");
		AddJob(jobs, kPTComposite, ShaderStage::Compute, L"Main",
			{ { L"NRD", L"1" }, { L"NRD_RELAX", L"1" } }, "PT composite (Relax)");

		// [remake] Warm both denoiser variants for the independent composite.
		AddJob(jobs, kRemakeComposite, ShaderStage::Compute, L"Main",
			{ { L"NRD", L"1" }, { L"NRD_REBLUR", L"1" } }, "Remake composite (Reblur)");
		AddJob(jobs, kRemakeComposite, ShaderStage::Compute, L"Main",
			{ { L"NRD", L"1" }, { L"NRD_RELAX", L"1" } }, "Remake composite (Relax)");

		AddJob(jobs, kAccumulation, ShaderStage::Compute, L"Main", {}, "Accumulation");

		return jobs;
	}
}

namespace Host::ShaderWarmup
{
	JobSet BuildJobs(const Settings& a_baseSettings)
	{
		JobSet result;

		std::vector<Job> all = BuildAllJobs(a_baseSettings);

		const Settings& s = a_baseSettings;
		const bool nrd = (s.GeneralSettings.Denoiser == Denoiser::NRD_Reblur ||
		                  s.GeneralSettings.Denoiser == Denoiser::NRD_Relax);
		const bool reblur = s.GeneralSettings.Denoiser == Denoiser::NRD_Reblur;
		const bool accumulation = s.GeneralSettings.Denoiser == Denoiser::Accumulation;
		const bool restir = s.ReSTIRGI.Enabled;
		const bool sharc = s.SHaRCSettings.Enabled;
		const bool remake = s.GeneralSettings.RemakePipeline;

		// Phase 1: exactly the blobs the current preset needs before the first path-traced frame.
		if (remake) {
			// [remake] The remake pipeline compiles exactly one permutation of its own entry point.
			// Warming the 16+ legacy RayGeneration permutations here would only delay first light.
			// The define set has to match PathTracing::CreateComputePipelineForMode exactly, or the
			// warmed blob is not the one the pass ends up asking for.
			Defines remakeDefines;
			if (sharc) {
				remakeDefines = { { L"SHARC", L"1" }, { L"SHARC_UPDATE", L"0" }, { L"SHARC_QUERY", L"1" } };
			} else {
				remakeDefines = { { L"SHARC_UPDATE", L"0" }, { L"SHARC_QUERY", L"0" } };
			}
			auto weatherDefines = remakeDefines;
			weatherDefines.push_back({ L"WEATHER_PASS", L"1" });
			AddJob(result.critical, kRemakePathTracing, ShaderStage::Compute, L"Main",
				std::move(weatherDefines), "Local weather");
			remakeDefines.push_back({ L"LOCAL_WEATHER", L"1" });
			AddJob(result.critical, kRemakePathTracing, ShaderStage::Compute, L"Main",
				std::move(remakeDefines), "Remake path tracing (active preset)");

			if (sharc) {
				// [remake] E2: the SHaRC update pass is the same file in cache-fill mode.
				AddJob(result.critical, kRemakePathTracing, ShaderStage::Compute, L"Main",
					{ { L"SHARC", L"1" }, { L"SHARC_UPDATE", L"1" }, { L"SHARC_QUERY", L"0" } },
					"Remake SHaRC update (active preset)");
			}
		} else {
			AddJob(result.critical, kPathTracing, ShaderStage::Compute, L"Main",
				PathTracingDefines(s, true, false, true), "Path tracing (active preset)");
		}
		if (sharc && !remake) {
			AddJob(result.critical, kPathTracing, ShaderStage::Compute, L"Main",
				PathTracingDefines(s, true, true, false), "SHaRC update (active preset)");
			AddJob(result.critical, kSharcResolve, ShaderStage::Compute, L"Main",
				{
					{ L"LINEAR_BLOCK_SIZE", L"256" },
					{ L"SHARC", L"" },
					{ L"SHARC_UPDATE", L"0" },
					{ L"SHARC_RESOLVE", L"1" }
				},
				"SHaRC resolve");
		}

		if (restir && !remake) { // [remake] No upstream ReSTIR GI pass in the remake graph.
			for (const wchar_t* path : kReSTIRShaders) {
				AddJob(result.critical, path, ShaderStage::Compute, L"Main", ReSTIRDefines(s), "ReSTIR GI (active preset)");
			}
		}

		if (nrd) {
			Defines defines = { { L"NRD", L"1" } };
			if (s.RaytracingSettings.WaterIndirectLighting) {
				defines.push_back({ L"WATER_INDIRECT_LIGHTING", L"1" });
			}
			AddJob(result.critical, kPostProcess, ShaderStage::Compute, L"main", std::move(defines),
				s.RaytracingSettings.WaterIndirectLighting ? "Post process (NRD + water)" : "Post process (NRD)");

			// [remake] Match the composite selected by PTComposite at runtime.
			AddJob(result.critical, remake ? kRemakeComposite : kPTComposite, ShaderStage::Compute, L"Main",
				reblur ? Defines{ { L"NRD", L"1" }, { L"NRD_REBLUR", L"1" } }
				       : Defines{ { L"NRD", L"1" }, { L"NRD_RELAX", L"1" } },
				reblur ? "PT composite (Reblur)" : "PT composite (Relax)");
		} else {
			AddJob(result.critical, kPostProcess, ShaderStage::Compute, L"main", {}, "Post process (no denoiser)");
		}

		if (accumulation) {
			AddJob(result.critical, kAccumulation, ShaderStage::Compute, L"Main", {}, "Accumulation");
		}

		// [remake] With the remake pipeline active the legacy path tracer never runs, so its
		// permutations are dropped from the background warmup as well.
		if (remake) {
			all.erase(
				std::remove_if(all.begin(), all.end(), [](const Job& a_job) {
					return a_job.path && std::wcscmp(a_job.path, kPathTracing) == 0;
				}),
				all.end());
		}

		// Phase 2: everything else that the menu can switch to without a recompile stall.
		std::unordered_set<std::string> criticalKeys;
		criticalKeys.reserve(result.critical.size() * 2);
		for (const auto& job : result.critical) {
			criticalKeys.insert(JobKey(job));
		}
		for (auto& job : all) {
			if (!criticalKeys.contains(JobKey(job))) {
				result.background.push_back(std::move(job));
			}
		}

		return result;
	}
}
