#pragma once

#include <cstdint>
#include <string>

// Developer/debug switches read from CreationEngineRaytracing.ini next to the plugin DLL.
// Kept out of the renderer Settings on purpose: Settings crosses the CS <-> CERT C API and
// must stay in sync with the host copy, while these switches are CERT-only diagnostics.
class DeveloperSettings
{
public:
	static DeveloperSettings& Get();

	void Load();

	// [LightStats]
	bool lightStatsEnabled = false;
	std::uint32_t lightStatsLogIntervalFrames = 300;
	bool lightStatsDumpOnCellChange = false;
	bool lightStatsDumpOnLoad = false;

	// [Debug]
	bool runRuleSelfTest = true;
	bool perfMenu = true;  // in-game ray tracing menu (End toggles it)
	bool perfMenuStartOpen = false;  // open the ray tracing menu at startup (useful for screenshots)

	// [Shaders] optional output directory for generated (compiled) shader binaries: absolute path,
	// or a path relative to the game root. Shader sources always load from "Data/shaders".
	// Empty = "Data/SKSE/Plugins/CreationEngineRaytracing/ShaderCache" (MO2 VFS: lands in overwrite).
	std::wstring shaderCacheRoot;

	// [OMM] asymptotic opacity micromap GPU baking (A/B switch for perf measurements)
	bool enableGpuOmmBake = true;

	// [Diagnostics] NVIDIA Nsight Aftermath GPU crash dumps (.nv-gpudmp + event markers).
	bool aftermath = true;
	// Separate switch for DXC shader debug info (-Zi -Qembed_debug) and .nvdbg saving.
	bool aftermathShaderSymbols = false;
	// Dump output directory; empty = "CERT_Aftermath" next to CreationEngineRaytracing.log.
	std::wstring aftermathDumpDir;
	// [remake] GPU VA/allocation history ring ([VaTrace] log lines + va_history_<frame>.txt).
	bool gpuVaTrace = true;

	// [Mcp] file-based remote control used by the external test tooling
	bool mcpEnabled = true;
	std::uint32_t mcpPollIntervalMs = 100;
	bool mcpAutoAnswerSurvival = true;  // refuse the "survival mode?" dialog so unattended runs are not blocked

	// [Lights] iteration 1 light pipeline behaviour
	bool filterFakeLights = true;       // drop vanilla fake ambient/bounce fills from the renderer
	bool unlimitedShadowLights = true;  // do not drop shadow lights that got no vanilla shadow slot
	bool fallbackISL = false;           // CS-style ISL needs physical units; vanilla quadratic falloff works
	bool debugCull = false;             // log per-frame instance light culling results

	// [Window] keep the game "active" while its window is not focused (see Window/WindowActive.h)
	bool forceWindowActive = false;

	// [Sync] wait-before-submit guard in Renderer::EndExecution: serialize GPU submission so
	// frame N+1 command list never executes while frame N is still dispatching (TDR fix)
	bool preSubmitWait = true;

	bool hostPreview = false;   // step 2: show CERT's image in our own window/swapchain
	bool hostBootstrap = false; // step 3: CERT initializes and drives frames without Community Shaders
	int hostDenoiser = 1;       // 0=None, 1=NRD_Relax, 2=NRD_Reblur (bootstrap mode)
	int hostAmbientPermille = 80;  // fallback sky ambient when Community Shaders is absent (per mille)
	int hostExposurePermille = 1000;  // tonemap exposure for the host preview (per mille)
	bool gamePresent = false;          // present CERT's frame in the game window instead of the engine frame
	int dumpFrames = 0;                // dump every Nth presented frame to shots/dump (0 = off)
	int frameThrottleMs = 8;           // minimum ms between CERT frames in bootstrap (0 = every present)
	int dumpCount = 0;                 // stop dumping after this many frames (0 = unlimited)
	bool debugMarker = false;          // paint a marker quad encoding buffer index and frame parity
	bool dumpEngineOverlay = false;    // dump one full-resolution engine frame (UI/particles) for compositing analysis
	bool cullParticles = true;
	bool previewWindow = false;
	bool skipImagespace = false;     // bootstrap: skip the engine imagespace compute passes        // show the debug preview window; the PT composite runs either way         // bootstrap: skip engine particle/effect passes (they are drawn without PT depth
	                                   // and shine through walls); disable to get engine flames back at the cost of bleed
	bool previewFullscreen = false;    // borderless topmost fullscreen preview window

private:
	static std::wstring GetINIPath();
};
