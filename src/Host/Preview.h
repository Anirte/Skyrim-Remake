#pragma once

namespace Host::Preview
{
	// Own preview window + DX12 swapchain (DROP_CS_PLAN.md step 2).
	//
	// The game window and its present still belong to Community Shaders; this shows CERT's final
	// image in a separate window, which proves we can own a swapchain and copy our output into it.
	// Copy() must be called on the render thread with the frame's command list, Present() after it
	// has been submitted.
	bool EnsureInitialized();
	void Copy(nvrhi::ICommandList* a_commandList);
	void Present();
	void Shutdown();
}
