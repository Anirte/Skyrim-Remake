#include "DeveloperSettings.h"

#include <format>

namespace
{
	std::wstring GetPluginPath()
	{
		wchar_t buffer[MAX_PATH]{};
		const HMODULE module = ::GetModuleHandleW(L"CreationEngineRaytracing.dll");
		if (module && ::GetModuleFileNameW(module, buffer, MAX_PATH) != 0) {
			return buffer;
		}
		return {};
	}
}

DeveloperSettings& DeveloperSettings::Get()
{
	static DeveloperSettings instance;
	return instance;
}

std::wstring DeveloperSettings::GetINIPath()
{
	const std::wstring pluginPath = GetPluginPath();
	if (pluginPath.empty()) {
		return {};
	}

	const auto slash = pluginPath.find_last_of(L"\\/");
	if (slash == std::wstring::npos) {
		return {};
	}

	return pluginPath.substr(0, slash + 1) + L"CreationEngineRaytracing.ini";
}

void DeveloperSettings::Load()
{
	const std::wstring iniPath = GetINIPath();
	if (iniPath.empty()) {
		logger::warn("[DeveloperSettings] plugin path unknown, diagnostics use defaults");
		return;
	}

	const wchar_t* path = iniPath.c_str();
	const auto getInt = [path](const wchar_t* a_section, const wchar_t* a_key, int a_fallback) {
		return static_cast<std::uint32_t>(::GetPrivateProfileIntW(a_section, a_key, a_fallback, path));
	};

	lightStatsEnabled = getInt(L"LightStats", L"Enabled", 0) != 0;
	lightStatsLogIntervalFrames = getInt(L"LightStats", L"LogIntervalFrames", 300);
	lightStatsDumpOnCellChange = getInt(L"LightStats", L"DumpOnCellChange", 0) != 0;
	lightStatsDumpOnLoad = getInt(L"LightStats", L"DumpOnLoad", 0) != 0;
	runRuleSelfTest = getInt(L"Debug", L"RuleSelfTest", 1) != 0;
	perfMenu = getInt(L"Debug", L"PerfMenu", 1) != 0;
	perfMenuStartOpen = getInt(L"Debug", L"PerfMenuOpen", 0) != 0;

	// [Shaders] output directory for generated (compiled) shader binaries.
	// The key lives in the ini next to the DLL and only affects where CERT writes its shader cache.
	{
		wchar_t buffer[1024]{};
		::GetPrivateProfileStringW(L"Shaders", L"Root", L"", buffer, static_cast<DWORD>(1024), path);
		std::wstring value(buffer);
		const auto isNotQuote = [](wchar_t c) { return c != L' ' && c != L'\t' && c != L'"'; };
		while (!value.empty() && !isNotQuote(value.front()))
			value.erase(value.begin());
		while (!value.empty() && !isNotQuote(value.back()))
			value.pop_back();
		while (!value.empty() && (value.back() == L'\\' || value.back() == L'/'))
			value.pop_back();
		shaderCacheRoot = value;
	}

	enableGpuOmmBake = getInt(L"OMM", L"EnableGpuOmmBake", 1) != 0;

	aftermath = getInt(L"Diagnostics", L"Aftermath", 1) != 0;
	aftermathShaderSymbols = getInt(L"Diagnostics", L"AftermathShaderSymbols", 0) != 0;
	gpuVaTrace = getInt(L"Diagnostics", L"GpuVaTrace", 1) != 0;
	{
		wchar_t buffer[1024]{};
		::GetPrivateProfileStringW(L"Diagnostics", L"AftermathDumpDir", L"", buffer, static_cast<DWORD>(1024), path);
		std::wstring value(buffer);
		while (!value.empty() && (value.front() == L' ' || value.front() == L'\t' || value.front() == L'"'))
			value.erase(value.begin());
		while (!value.empty() && (value.back() == L' ' || value.back() == L'\t' || value.back() == L'"'))
			value.pop_back();
		aftermathDumpDir = value;
	}
	logger::info("[DeveloperSettings] [Diagnostics] Aftermath={} AftermathShaderSymbols={} GpuVaTrace={} AftermathDumpDir='{}'",
		aftermath, aftermathShaderSymbols, gpuVaTrace,
		aftermathDumpDir.empty() ? std::string("<default: SKSE/CERT_Aftermath>") : stl::utf16_to_utf8(aftermathDumpDir).value_or("<unicode error>"));

	mcpEnabled = getInt(L"Mcp", L"Enabled", 1) != 0;
	mcpPollIntervalMs = getInt(L"Mcp", L"PollIntervalMs", 100);
	mcpAutoAnswerSurvival = getInt(L"Mcp", L"AutoAnswerSurvival", 1) != 0;

	filterFakeLights = getInt(L"Lights", L"FilterFakeLights", 1) != 0;
	unlimitedShadowLights = getInt(L"Lights", L"UnlimitedShadowLights", 1) != 0;
	fallbackISL = getInt(L"Lights", L"FallbackISL", 1) != 0;
	debugCull = getInt(L"Lights", L"DebugCull", 0) != 0;

	forceWindowActive = getInt(L"Window", L"ForceActive", 0) != 0;

	preSubmitWait = getInt(L"Sync", L"PreSubmitWait", 1) != 0;

	hostPreview = getInt(L"Host", L"Preview", 0) != 0;
	hostBootstrap = getInt(L"Host", L"Bootstrap", 0) != 0;
	hostDenoiser = getInt(L"Host", L"Denoiser", 1);
	hostAmbientPermille = getInt(L"Host", L"AmbientFallback", 80);
	hostExposurePermille = getInt(L"Host", L"Exposure", 1000);
	gamePresent = getInt(L"Host", L"GamePresent", 0) != 0;
	dumpFrames = getInt(L"Host", L"DumpFrames", 0);
	frameThrottleMs = getInt(L"Host", L"FrameThrottleMs", 8);
	dumpCount = getInt(L"Host", L"DumpCount", 0);
	debugMarker = getInt(L"Host", L"DebugMarker", 0) != 0;
	dumpEngineOverlay = getInt(L"Host", L"DumpEngineOverlay", 0) != 0;
	cullParticles = getInt(L"Host", L"CullParticles", 1) != 0;
	previewWindow = getInt(L"Host", L"PreviewWindow", 0) != 0;
	skipImagespace = getInt(L"Host", L"SkipImagespace", 1) != 0;
	previewFullscreen = getInt(L"Host", L"PreviewFullscreen", 0) != 0;

	if (!shaderCacheRoot.empty())
		logger::info("[DeveloperSettings] shader cache dir override: {}", stl::utf16_to_utf8(shaderCacheRoot).value_or("<unicode error>"));

	logger::info(
		"[DeveloperSettings] ini={} LightStats={} interval={} dumpOnCellChange={} dumpOnLoad={} ruleSelfTest={} perfMenu={} mcp={} pollMs={} "
		"autoAnswerSurvival={} filterFake={} fallbackISL={} debugCull={} ambientPermille={} exposurePermille={} gamePresent={} cullParticles={} previewFullscreen={}",
		stl::utf16_to_utf8(iniPath).value_or("<unicode error>"),
		lightStatsEnabled,
		lightStatsLogIntervalFrames,
		lightStatsDumpOnCellChange,
		lightStatsDumpOnLoad,
		runRuleSelfTest,
		perfMenu,
		mcpEnabled,
		mcpPollIntervalMs,
		mcpAutoAnswerSurvival,
		filterFakeLights,
		fallbackISL,
		debugCull,
		hostAmbientPermille,
		hostExposurePermille,
		gamePresent,
		cullParticles,
		previewWindow,
		previewFullscreen);
}
