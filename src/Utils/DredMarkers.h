#pragma once

#include <cstring>
#include <d3d12.h>
#include <nvrhi/nvrhi.h>
#include <string>
#include "Utils/GpuBreadcrumbs.h"
#include "Utils/AftermathCrashDump.h"
#include <string>
#include <vector>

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

	// [remake] Pass names of the markers currently open on each thread, so the matching
	// Aftermath end marker carries the same pass name as the begin marker.
	inline std::vector<std::pair<nvrhi::ICommandList*, std::string>>& AftermathNameStack()
	{
		thread_local std::vector<std::pair<nvrhi::ICommandList*, std::string>> stack;
		return stack;
	}

	inline void Begin(nvrhi::ICommandList* a_commandList, const char* a_name)
	{
		if (!a_name)
			return;
		GpuBreadcrumbs::Begin(a_commandList, a_name);
		AftermathCrashDump::SetMarker(a_commandList, a_name, false);
		AftermathNameStack().emplace_back(a_commandList, std::string(a_name));
		if (auto* native = NativeCommandList(a_commandList)) {
			const std::wstring wide(a_name, a_name + std::strlen(a_name));
			// Metadata 0 == PIX_EVENT_UNICODE_VERSION.
			native->BeginEvent(0, wide.c_str(), static_cast<UINT>((wide.size() + 1) * sizeof(wchar_t)));
		}
	}

	inline void End(nvrhi::ICommandList* a_commandList)
	{
		GpuBreadcrumbs::End(a_commandList);
		{
			auto& stack = AftermathNameStack();
			for (size_t i = stack.size(); i-- > 0;) {
				if (stack[i].first == a_commandList) {
					AftermathCrashDump::SetMarker(a_commandList, stack[i].second.c_str(), true);
					stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(i));
					break;
				}
			}
		}
		if (auto* native = NativeCommandList(a_commandList))
			native->EndEvent();
	}
}
