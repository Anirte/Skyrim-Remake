#pragma once

// Presents CERT's own frame in the game's swapchain, replacing the engine frame that Community
// Shaders used to prepare. The tonemap is recorded into the CERT frame command list (same slot and
// timing as the preview window), so it always reads the image this frame produced.
// Enabled with [Host] GamePresent=1 while running without CS.
namespace Host::GamePresent
{
	// Provided by the swapchain proxy so the frame can be written into the real backbuffer.
	void SetSwapChain(IDXGISwapChain3* a_swapChain);

	// Records tonemap of RenderTarget::Main into the current game swapchain backbuffer.
	void Copy(nvrhi::ICommandList* a_commandList);

	bool IsReady();
	bool HasSwapChain();
	void Shutdown();
}
