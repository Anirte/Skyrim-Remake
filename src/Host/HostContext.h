#pragma once

// Thin host context: the part Community Shaders currently provides to CERT.
//
// Step 1 of DROP_CS_PLAN.md: CERT creates and owns its own D3D12 device/queues. Step 3 (bootstrap)
// creates it on the engine's adapter so the D3D11/D3D12 resources can be shared.
namespace Host
{
	void Shutdown();

	// Create the host D3D12 device and its queues. When a_adapter is null the best adapter is picked.
	bool CreateOwnDevice(IDXGIAdapter* a_adapter);

	// [remake] Drain the D3D12 info queue into the CERT log (unique message IDs only). No-op unless
	// the device was created with CERT_D3D12_DEBUG=1. Called from Bootstrap::DeviceLost.
	void PumpDebugLayerMessages();

	ID3D12Device5* GetDevice();
	ID3D12CommandQueue* GetGraphicsQueue();
	ID3D12CommandQueue* GetComputeQueue();
	ID3D12CommandQueue* GetCopyQueue();

	// The renderer's graphics queue (borrowed from InitializeRenderer), used by the preview swapchain.
	void SetGraphicsQueue(ID3D12CommandQueue* a_queue);
	ID3D12CommandQueue* GetGameGraphicsQueue();
}
