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
	void Shutdown();
}
