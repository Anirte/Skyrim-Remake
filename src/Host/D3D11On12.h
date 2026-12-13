#pragma once

#include <d3d11on12.h>

namespace Host::D3D11On12
{
	// Official Microsoft D3D11On12 host layer: intercepts the game's D3D11CreateDeviceAndSwapChain
	// call so Skyrim renders through a D3D11On12 device backed by Host's single D3D12 device and
	// graphics queue, eliminating cross-device resource splitting.
	void InstallHooks();
	bool IsActive();

	ID3D11On12Device* GetOn12Device();
	ID3D11On12Device2* GetOn12Device2();
	ID3D11DeviceContext* GetImmediateContext();

	bool CopyTextureToD3D12(ID3D11Resource* a_src11, ID3D12Resource** a_outDst12, const char* a_debugName = nullptr);

	void FlushD3D11();

	// Draws the path-traced frame (a D3D12 texture owned by CERT) into the engine's kMAIN render
	// target from D3D11, using the canonical D3D11On12 interop path: the texture is wrapped once and
	// acquired/released around the draw, and the D3D11 context is flushed afterwards. Must be called
	// on the render thread while the engine's frame is in flight (after the world passes, before
	// particles and UI), so the engine composites its own effects and interface over the result.
	void CompositePathTracedToEngine(ID3D12Resource* a_pathTraced12);

	// Debug: when non-zero the engine composite draws that engine render target instead of the
	// path-traced image (1-based index into the debug target table), so frozen engine buffers can be
	// identified live.
	void SetDebugEngineTarget(int a_index);
	int  GetDebugEngineTarget();

	struct ToneMapSettings
	{
		int tonemapMode = 0;        // 0 = ACES Filmic, 1 = AgX, 2 = Reinhard, 3 = Raw Bypass
		bool autoExposure = true;
		bool convertAP1ToSRGB = true;
		bool applyGamma = false;    // kMAIN still goes through Skyrim's ImageSpace gamma pass
		float exposureBiasEV = 0.0f;
		float keyValue = 0.026f; // [remake] calibrated against sky-aware metering (no sky dominance)
		float minEV = -2.5f;
		float maxEV = 1.35f; // [remake] calibrated ceiling
		float adaptSpeed = 2.0f;

		// [remake] Human-eye metering & edge-preserving local exposure
		bool localExposure = true;
		float shadowContrast = 0.82f;      // [remake] < 1.0 lifts deep shadows while preserving micro-contrast
		float highlightContrast = 0.85f;   // [remake] < 1.0 preserves bright sky and clouds
		float saturation = 0.88f;          // [remake] global saturation trim (lifts orange out of wood/soil)
		float skyMeterWeight = 0.12f;      // relative weight of sky pixels (depth >= 1.0) in auto-exposure
		float histLowPercent = 0.10f;      // trim bottom 10% darkest weighted cells
		float histHighPercent = 0.80f;     // trim top 20% brightest weighted cells (sky/sun glare)
	};

	struct ToneMapTelemetry
	{
		float avgLuminance = 0.0f;
		float targetEV = 0.0f;
		float adaptedEV = 0.0f;
		float appliedExposure = 1.0f;
		int tonemapMode = 0;
		bool autoExposure = true;
		bool acesCgToSrgb = false;
		bool gammaEncoded = false;
	};

	ToneMapSettings GetToneMapSettings();
	void SetToneMapSettings(const ToneMapSettings& a_settings);
	ToneMapTelemetry GetToneMapTelemetry();

	void Shutdown();
}
