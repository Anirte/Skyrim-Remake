#pragma once

#include <cstring>
#include <d3d12.h>
#include <nvrhi/nvrhi.h>
#include <string>
#include "Utils/GpuBreadcrumbs.h"

// [remake] DRED v1.2 breadcrumb contexts only capture Unicode PIX BeginEvent strings, while
// NVRHI's beginMarker()/endMarker() emit the ANSI variant (PIX_EVENT_ANSI_VERSION). These
// helpers emit wide BeginEvent/EndEvent directly on the native D3D12 command list so the
// pass names show up in pBreadcrumbContexts after a device hang.
namespace DredMarkers
{
	inline ID3D12GraphicsCommandList* NativeCommandList(nvrhi::ICommandList* a_commandList)
	{
		if (!a_commandList)
			return nullptr;
		return static_cast<ID3D12GraphicsCommandList*>(
			a_commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
	}

	inline void Begin(nvrhi::ICommandList* a_commandList, const char* a_name)
	{
		if (!a_name)
			return;
		GpuBreadcrumbs::Begin(a_commandList, a_name);
		if (auto* native = NativeCommandList(a_commandList)) {
			const std::wstring wide(a_name, a_name + std::strlen(a_name));
			// Metadata 0 == PIX_EVENT_UNICODE_VERSION.
			native->BeginEvent(0, wide.c_str(), static_cast<UINT>((wide.size() + 1) * sizeof(wchar_t)));
		}
	}

	inline void End(nvrhi::ICommandList* a_commandList)
	{
		GpuBreadcrumbs::End(a_commandList);
		if (auto* native = NativeCommandList(a_commandList))
			native->EndEvent();
	}
}
