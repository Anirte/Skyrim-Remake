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

	// Copies the cached tonemapped image into the current swapchain backbuffer. Must run on every
	// present: with flip-model buffers, a present without a write shows a stale buffer.
	bool BlitToBackbuffer();

	// True when this frame rendered and already wrote the current backbuffer.
	bool ConsumeFrameWritten();

	// Wrapped swapchain backbuffer that the next Present will show, or null without a swapchain.
	// CERT copies its composited frame here so the game window (and in-game screenshots) show PT.
	nvrhi::ITexture* GetCurrentBackBuffer();

	bool IsReady();
	bool HasSwapChain();
	void Shutdown();
}
