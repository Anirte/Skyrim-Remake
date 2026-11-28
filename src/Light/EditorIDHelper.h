#pragma once

#include <cstdint>

// Editor ID lookup for records at runtime.
//
// Skyrim does not keep editor IDs for most record types in memory: TESForm::GetFormEditorID()
// returns "" for them. powerofthree's Tweaks exports the missing lookup (GetFormEditorID by
// form ID), which is the same path Community Shaders uses for its light editor. When Tweaks is
// not installed we fall back to the vanilla virtual method, and callers must treat an empty
// result as "unknown" instead of guessing.
namespace LightUtil
{
	using GetFormEditorIDFn = const char* (*)(std::uint32_t);

	inline GetFormEditorIDFn GetTweaksEditorIDLookup()
	{
		static GetFormEditorIDFn lookup = []() -> GetFormEditorIDFn {
			const HMODULE tweaks = ::GetModuleHandleW(L"po3_Tweaks");
			if (!tweaks) {
				return nullptr;
			}
			return reinterpret_cast<GetFormEditorIDFn>(::GetProcAddress(tweaks, "GetFormEditorID"));
		}();
		return lookup;
	}

	inline const char* GetEditorID(const RE::TESForm* a_form)
	{
		if (!a_form) {
			return "";
		}

		if (const auto lookup = GetTweaksEditorIDLookup()) {
			if (const char* editorID = lookup(a_form->GetFormID()); editorID && *editorID) {
				return editorID;
			}
		}

		const char* fallback = a_form->GetFormEditorID();
		return fallback ? fallback : "";
	}
}
