#pragma once

#include "Types/Settings.h"
#include "Types/ShaderDefine.h"
#include "Types/ShaderStage.h"

#include <dxcapi.h>

#include <string>
#include <vector>

// Builds the shader blobs CERT can compile when settings change in the in-game menu, split into two
// queues: "critical" (only what the current menu preset needs, blocking startup) and "background"
// (every other useful permutation, compiled slowly once the game is already playable).
namespace Host::ShaderWarmup
{
	struct Job
	{
		const wchar_t* path = nullptr;
		ShaderStage stage = ShaderStage::Compute;
		const wchar_t* entryPoint = L"Main";
		// Owned names/values: DxcDefine only stores pointers, so the Job must outlive the compile call.
		eastl::vector<ShaderDefine> defines;
		std::string label;
	};

	struct JobSet
	{
		std::vector<Job> critical;
		std::vector<Job> background;
	};

	JobSet BuildJobs(const Settings& a_baseSettings);
}
