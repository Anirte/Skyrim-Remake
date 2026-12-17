#pragma once

#include <cstdint>
#include <filesystem>
#include <d3d12.h>
#include <nvrhi/nvrhi.h>

// [remake] NVIDIA Nsight Aftermath integration: GPU crash dumps (.nv-gpudmp), per-pass event
// markers, optional shader debug info (.nvdbg) and human readable dump descriptions.
// The SDK runtime DLL (GFSDK_Aftermath_Lib.x64.dll) is loaded dynamically so a missing DLL only
// disables the feature instead of breaking the plugin load.
namespace AftermathCrashDump
{
	// Enables GPU crash dump collection. MUST be called before the first D3D12 device is created.
	// Returns true when the library was loaded and GFSDK_Aftermath_EnableGpuCrashDumps succeeded.
	bool Enable();

	// Initializes Aftermath for the given D3D12 device (GFSDK_Aftermath_DX12_Initialize).
	// Call right after D3D12CreateDevice succeeded.
	bool InitializeDevice(ID3D12Device* a_device);

	// True when Enable() and InitializeDevice() both succeeded.
	bool IsActive();

	// Emits an Aftermath event marker (pass name) on the given command list. The direction
	// (begin/end) is encoded in the marker text as a " IN"/" OUT" suffix.
	void SetMarker(nvrhi::ICommandList* a_commandList, const char* a_name, bool a_isEnd);

	// [remake] Resolved directory where crash dumps are written (valid even before Enable()).
	std::filesystem::path GetDumpDir();

	// [remake] Refreshes Aftermath's tracked debug name for a native D3D12 resource via
	// GFSDK_Aftermath_DX12_UpdateResourceInfo (deprecated but exported by the installed SDK).
	// No-op when Aftermath is inactive.
	void UpdateResourceInfoNative(ID3D12Resource* a_resource);

	// [remake] Convenience overload for nvrhi resources (buffers, accel structs).
	inline void UpdateResourceInfo(nvrhi::IResource* a_resource)
	{
		if (!a_resource)
			return;
		UpdateResourceInfoNative(static_cast<ID3D12Resource*>(
			a_resource->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)));
	}

	// Per-frame snapshot used by the crash dump description callback.
	void SetFrameState(uint64_t a_frame, bool a_remakePipeline, bool a_renderGrass, bool a_grassCover,
		bool a_sharc, bool a_omm);

	// Polls GFSDK_Aftermath_GetCrashDumpStatus until the dump is finished (or a_timeoutMs elapsed)
	// and logs the final status and the saved dump path.
	void WaitForCrashDump(uint32_t a_timeoutMs);

	// Releases Aftermath context handles, disables crash dump collection and unloads the DLL.
	void Shutdown();
}
