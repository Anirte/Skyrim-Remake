#pragma once

namespace nvrhi { class ICommandList; class ITexture; }
struct ID3D12Resource;

namespace Host::Preview
{
	// Own preview window + DX12 swapchain (DROP_CS_PLAN.md step 2).
	//
	// The game window and its present still belong to Community Shaders; this shows CERT's final
	// image in a separate window, which proves we can own a swapchain and copy our output into it.
	// Copy() must be called on the render thread with the frame's command list, Present() after it
	// has been submitted.
	// The PT composite (tonemap into the injection texture) runs every frame; the debug window is
	// optional ([Host] PreviewWindow). Copy() must be called on the render thread.
	bool EnsureInitialized();
	bool IsReady();
	void Copy(nvrhi::ICommandList* a_commandList);

	// True when Copy() recorded this frame's composite into the game swapchain backbuffer.
	bool ConsumeGameWindowCopyWritten();

	// Called by the D3D11On12 present path after the engine frame landed in the overlay texture.
	void NotifyEngineOverlayFilled();

	// Copies the last composited frame into the current game swapchain backbuffer. Needed for
	// presents that did not render a new path-traced frame (frame throttle), otherwise the game
	// window would alternate with the engine's black frame.
	bool BlitToGameBackBuffer();
	void Present();
	void Shutdown();

	// The engine's frame (culled world = black, plus particles and the UI) is copied here by the
	// D3D11On12 present path so Copy() can blend the HUD over the path-traced image.
	ID3D12Resource* GetEngineOverlayResource();

	// The path-traced image (tonemapped LDR, no engine overlay) that the D3D11 side composites into
	// the engine's kMAIN render target. Left in the pixel-shader-resource state by Copy().
	ID3D12Resource* GetPathTracedComposite();
	nvrhi::ITexture* GetEngineOverlayTexture();
}
