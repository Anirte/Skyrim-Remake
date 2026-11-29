#pragma once

// Bootstrap: CERT initializes itself on the engine's own D3D11/D3D12 devices (no Community Shaders).
//
// Community Shaders normally calls CERT's InitializeRenderer/Initialize/Execute. Without it, CERT has
// to take over the engine's device and drive its own frames. This module does exactly that when
// [Host] Bootstrap=1: TryStart() (main thread, from the bridge tick) initializes the renderer from
// the engine's D3D11 device, and FrameTick() (render thread, from the render-pass hook) runs the frame.
namespace Host::Bootstrap
{
	void TryStart();
	void FrameTick();

	// Called from the engine's deferred-end hook (after the world, before water/particles/UI): renders a
	// path-traced frame and composites it into the engine's kMAIN render target, so the engine's own
	// particles and interface blend over it natively.
	void CompositeFrameToEngine();
	bool IsActive();
}
