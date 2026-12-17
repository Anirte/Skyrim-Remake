#pragma once

#include <dxcapi.h>

#include <cstdint>

#include "Types/ShaderDefine.h"
#include "Types/ShaderStage.h"

namespace ShaderCache
{
	struct ShaderKey
	{
		eastl::wstring filePath;
		eastl::wstring target;
		eastl::wstring entryPoint;
		bool isVulkan;
		// [remake] Aftermath shader symbols (-Zi -Qembed_debug) change the compiled bytecode,
		// so cached binaries without debug info must never be served for symbol builds.
		bool aftermathSymbols;
		eastl::vector<ShaderDefine> defines;

		ShaderKey(const wchar_t* fp, const eastl::vector<DxcDefine>& a_defines, const wchar_t* tgt, const wchar_t* ep, bool vk, bool a_aftermathSymbols = false)
			: filePath(fp), target(tgt), entryPoint(ep), isVulkan(vk), aftermathSymbols(a_aftermathSymbols)
		{
			defines.reserve(a_defines.size());
			for (auto& define : a_defines) {
				defines.emplace_back(define.Name ? define.Name : L"", define.Value ? define.Value : L"");
			}
			eastl::sort(defines.begin(), defines.end(), [](const auto& a, const auto& b) {
				return a.name < b.name;
			});
		}

		bool operator==(const ShaderKey& other) const
		{
			return filePath == other.filePath &&
				target == other.target &&
				entryPoint == other.entryPoint &&
				isVulkan == other.isVulkan &&
				aftermathSymbols == other.aftermathSymbols &&
				defines == other.defines;
		}
	};

	inline void HashCombine(size_t& h, size_t v)
	{
		h ^= v + 0x9e3779b9 + (h << 6) + (h >> 2);
	}

	struct ShaderKeyHash
	{
		size_t operator()(const ShaderKey& key) const
		{
			size_t h = eastl::hash<eastl::wstring>{}(key.filePath);

			HashCombine(h, eastl::hash<eastl::wstring>{}(key.target));
			HashCombine(h, eastl::hash<eastl::wstring>{}(key.entryPoint));
			HashCombine(h, static_cast<size_t>(key.isVulkan ? 1 : 0));
			HashCombine(h, static_cast<size_t>(key.aftermathSymbols ? 1 : 0));

			for (auto& d : key.defines)
			{
				HashCombine(h, eastl::hash<eastl::wstring>{}(d.name));
				HashCombine(h, eastl::hash<eastl::wstring>{}(d.value));
			}

			return h;
		}
	};

	winrt::com_ptr<IDxcBlob> GetShader(const wchar_t* FilePath, eastl::vector<DxcDefine> defines = {}, ShaderStage stage = ShaderStage::Library, const wchar_t* EntryPoint = L"Main");
	winrt::com_ptr<IDxcBlob> GetShader(const wchar_t* FilePath, eastl::vector<DxcDefine> defines, const wchar_t* Target, const wchar_t* EntryPoint = L"Main");

	// Diagnostics for performance work: how often shaders came from memory / disk and how long
	// preprocessing + compilation actually took in this session.
	struct Stats
	{
		std::uint64_t memoryHits = 0;
		std::uint64_t diskHits = 0;
		std::uint64_t preprocessRuns = 0;
		std::uint64_t compiles = 0;
		double preprocessMs = 0.0;
		double compileMs = 0.0;
	};

	void GetStats(Stats& a_stats);
	void LogStats();
};