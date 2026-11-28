#pragma once

// Presents CERT's own frame into the game's swapchain, replacing the engine frame that Community
// Shaders used to prepare. Enabled with [Host] GamePresent=1 while running without CS.
namespace Host::GamePresent
{
	bool TonemapToBackbuffer(IDXGISwapChain3* a_swapChain, ID3D12Device* a_device, ID3D12CommandQueue* a_queue);
	void Shutdown();
}
