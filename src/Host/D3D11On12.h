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
	void Shutdown();
}
