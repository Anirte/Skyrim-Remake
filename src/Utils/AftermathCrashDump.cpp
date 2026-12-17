// [remake] Nsight Aftermath SDK wrapper (dynamically loaded GFSDK_Aftermath_Lib.x64.dll).
// API signatures and enums follow GFSDK_Aftermath.h / GFSDK_Aftermath_GpuCrashDump.h from the
// SDK in extern/Aftermath (API version 0x21B, SDK 2026.3.0.26197).

#include "Utils/AftermathCrashDump.h"

#include "DeveloperSettings.h"
#include "Utils/GpuBreadcrumbs.h"

#include <GFSDK_Aftermath.h>
#include <GFSDK_Aftermath_GpuCrashDump.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
	using namespace AftermathCrashDump;

	struct State
	{
		std::mutex mutex;

		bool enabled = false;
		bool deviceInitialized = false;
		bool shaderSymbols = false;
		HMODULE module = nullptr;

		PFN_GFSDK_Aftermath_EnableGpuCrashDumps enableGpuCrashDumps = nullptr;
		PFN_GFSDK_Aftermath_DisableGpuCrashDumps disableGpuCrashDumps = nullptr;
		PFN_GFSDK_Aftermath_GetCrashDumpStatus getCrashDumpStatus = nullptr;
		PFN_GFSDK_Aftermath_DX12_Initialize dx12Initialize = nullptr;
		PFN_GFSDK_Aftermath_DX12_CreateContextHandle createContextHandle = nullptr;
		PFN_GFSDK_Aftermath_ReleaseContextHandle releaseContextHandle = nullptr;
		PFN_GFSDK_Aftermath_SetEventMarker setEventMarker = nullptr;
		PFN_GFSDK_Aftermath_DX12_UpdateResourceInfo updateResourceInfo = nullptr;

		std::filesystem::path dumpDir;
		std::filesystem::path shaderDebugDir;

		// ID3D12GraphicsCommandList* -> Aftermath context handle (created lazily on first marker).
		std::unordered_map<void*, GFSDK_Aftermath_ContextHandle> contextHandles;

		std::string lastDumpPath;
		uint64_t shaderDebugFiles = 0;
		uint32_t shaderDebugLogged = 0;

		// Per-frame snapshot for the description callback.
		std::atomic<uint64_t> frame{ 0 };
		std::atomic<uint32_t> flags{ 0 };
	};

	State& GetState()
	{
		static State s;
		return s;
	}

	std::wstring PluginDirectory()
	{
		wchar_t buffer[MAX_PATH]{};
		const HMODULE module = ::GetModuleHandleW(L"CreationEngineRaytracing.dll");
		if (!module || ::GetModuleFileNameW(module, buffer, MAX_PATH) == 0)
			return {};
		std::wstring path(buffer);
		const auto slash = path.find_last_of(L"\\/");
		return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash + 1);
	}

	std::string Timestamp()
	{
		const std::time_t now = std::time(nullptr);
		std::tm tm{};
		localtime_s(&tm, &now);
		char buffer[32]{};
		std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d_%02d%02d%02d",
			tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			tm.tm_hour, tm.tm_min, tm.tm_sec);
		return buffer;
	}

	uint64_t Fnv1a64(const void* a_data, size_t a_size)
	{
		const auto* bytes = static_cast<const uint8_t*>(a_data);
		uint64_t hash = 14695981039346656037ULL;
		for (size_t i = 0; i < a_size; ++i) {
			hash ^= static_cast<uint64_t>(bytes[i]);
			hash *= 1099511628211ULL;
		}
		return hash;
	}

	const char* StatusName(GFSDK_Aftermath_CrashDump_Status a_status)
	{
		switch (a_status) {
		case GFSDK_Aftermath_CrashDump_Status_NotStarted: return "NotStarted";
		case GFSDK_Aftermath_CrashDump_Status_CollectingData: return "CollectingData";
		case GFSDK_Aftermath_CrashDump_Status_CollectingDataFailed: return "CollectingDataFailed";
		case GFSDK_Aftermath_CrashDump_Status_InvokingCallback: return "InvokingCallback";
		case GFSDK_Aftermath_CrashDump_Status_Finished: return "Finished";
		default: return "Unknown";
		}
	}

	bool IsFinalStatus(GFSDK_Aftermath_CrashDump_Status a_status)
	{
		return a_status == GFSDK_Aftermath_CrashDump_Status_Finished ||
			a_status == GFSDK_Aftermath_CrashDump_Status_CollectingDataFailed ||
			a_status == GFSDK_Aftermath_CrashDump_Status_NotStarted;
	}

	// --- SDK callbacks (free-threaded, must be thread-safe) ----------------------------------

	void GFSDK_AFTERMATH_CALL OnGpuCrashDump(const void* a_dump, const uint32_t a_size, void* /*a_userData*/)
	{
		if (!a_dump || a_size == 0)
			return;
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		if (s.dumpDir.empty())
			return;

		const uint64_t frame = s.frame.load(std::memory_order_relaxed);
		const std::string name = "CERT_aftermath_" + Timestamp() + "_f" + std::to_string(frame) + ".nv-gpudmp";
		const std::filesystem::path path = s.dumpDir / name;

		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		if (!file.is_open()) {
			logger::error("[Aftermath] failed to open GPU crash dump file '{}' for writing", path.string());
			return;
		}
		file.write(static_cast<const char*>(a_dump), static_cast<std::streamsize>(a_size));
		file.close();
		if (!file) {
			logger::error("[Aftermath] failed to write GPU crash dump '{}' ({} bytes)", path.string(), a_size);
			return;
		}
		s.lastDumpPath = path.string();
		logger::info("[Aftermath] GPU crash dump saved: '{}' ({} bytes)", s.lastDumpPath, a_size);
	}

	void GFSDK_AFTERMATH_CALL OnShaderDebugInfo(const void* a_debugInfo, const uint32_t a_size, void* /*a_userData*/)
	{
		if (!a_debugInfo || a_size == 0)
			return;
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		if (!s.shaderSymbols || s.shaderDebugDir.empty())
			return;

		const uint64_t hash = Fnv1a64(a_debugInfo, a_size);
		char name[64]{};
		std::snprintf(name, sizeof(name), "%016llx.nvdbg", static_cast<unsigned long long>(hash));
		const std::filesystem::path path = s.shaderDebugDir / name;

		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		if (!file.is_open()) {
			if (s.shaderDebugLogged < 3) {
				++s.shaderDebugLogged;
				logger::warn("[Aftermath] failed to open shader debug info file '{}'", path.string());
			}
			return;
		}
		file.write(static_cast<const char*>(a_debugInfo), static_cast<std::streamsize>(a_size));
		file.close();
		if (!file) {
			if (s.shaderDebugLogged < 3) {
				++s.shaderDebugLogged;
				logger::warn("[Aftermath] failed to write shader debug info '{}'", path.string());
			}
			return;
		}
		++s.shaderDebugFiles;
		if (s.shaderDebugFiles == 1) {
			logger::info("[Aftermath] shader debug info saved to '{}' ({} bytes)", path.string(), a_size);
		} else {
			logger::debug("[Aftermath] shader debug info saved to '{}' ({} bytes)", path.string(), a_size);
		}
	}

	void GFSDK_AFTERMATH_CALL OnCrashDumpDescription(PFN_GFSDK_Aftermath_AddGpuCrashDumpDescription a_addValue, void* /*a_userData*/)
	{
		if (!a_addValue)
			return;
		auto& s = GetState();
		a_addValue(GFSDK_Aftermath_GpuCrashDumpDescriptionKey_ApplicationName, "CreationEngineRaytracing (Skyrim SE)");
		a_addValue(GFSDK_Aftermath_GpuCrashDumpDescriptionKey_ApplicationVersion, "0.0.1");

		uint32_t key = GFSDK_Aftermath_GpuCrashDumpDescriptionKey_UserDefined;
		auto add = [&a_addValue, &key](const std::string& a_value) {
			a_addValue(key++, a_value.c_str());
		};

#ifdef CERT_GIT_HEAD
		add(std::string("gitHead=") + CERT_GIT_HEAD
#ifdef CERT_GIT_DIRTY
			+ (CERT_GIT_DIRTY ? "+dirty" : "")
#endif
		);
#endif
		add("frame=" + std::to_string(s.frame.load(std::memory_order_relaxed)));

		const auto marker = GpuBreadcrumbs::ReadLast();
		add(std::string("lastGpuMarker=") + marker.name + (marker.isEnd ? " (OUT)" : " (IN)") +
			" frame=" + std::to_string(marker.frame));

		const uint32_t flags = s.flags.load(std::memory_order_relaxed);
		add(std::string("remakepipeline=") + ((flags & 1u) ? "1" : "0") +
			" rendergrass=" + ((flags & 2u) ? "1" : "0") +
			" grasscover=" + ((flags & 4u) ? "1" : "0") +
			" sharc=" + ((flags & 8u) ? "1" : "0") +
			" omm=" + ((flags & 16u) ? "1" : "0"));

		const auto& ds = DeveloperSettings::Get();
		add(std::string("PreSubmitWait=") + (ds.preSubmitWait ? "1" : "0") + " PostSubmitWait=0");
	}
}

namespace AftermathCrashDump
{
	bool Enable()
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		if (s.enabled)
			return true;

		const auto& ds = DeveloperSettings::Get();
		if (!ds.aftermath) {
			logger::info("[Aftermath] disabled by [Diagnostics] Aftermath=0");
			return false;
		}

		s.shaderSymbols = ds.aftermathShaderSymbols;

		if (!ds.aftermathDumpDir.empty()) {
			s.dumpDir = ds.aftermathDumpDir;
		} else if (const auto logDir = logger::log_directory(); logDir && !logDir->empty()) {
			s.dumpDir = *logDir / "CERT_Aftermath";
		} else {
			s.dumpDir = std::filesystem::path(PLUGIN_FOLDER) / "CreationEngineRaytracing" / "CERT_Aftermath";
		}

		std::error_code ec;
		std::filesystem::create_directories(s.dumpDir, ec);
		if (ec) {
			logger::warn("[Aftermath] cannot create dump directory '{}': {}", s.dumpDir.string(), ec.message());
		}
		if (s.shaderSymbols) {
			s.shaderDebugDir = s.dumpDir / "ShaderDebug";
			std::filesystem::create_directories(s.shaderDebugDir, ec);
			if (ec) {
				logger::warn("[Aftermath] cannot create shader debug directory '{}': {}", s.shaderDebugDir.string(), ec.message());
			}
		}

		const std::wstring pluginDir = PluginDirectory();
		if (!pluginDir.empty()) {
			s.module = ::LoadLibraryW((pluginDir + L"GFSDK_Aftermath_Lib.x64.dll").c_str());
		}
		if (!s.module) {
			s.module = ::LoadLibraryW(L"GFSDK_Aftermath_Lib.x64.dll");
		}
		if (!s.module) {
			logger::warn("[Aftermath] DLL not found (GFSDK_Aftermath_Lib.x64.dll); disabled");
			return false;
		}

		const auto load = [&s](const char* a_name) -> FARPROC {
			FARPROC proc = ::GetProcAddress(s.module, a_name);
			if (!proc) {
				logger::warn("[Aftermath] missing export '{}' in GFSDK_Aftermath_Lib.x64.dll", a_name);
			}
			return proc;
		};
		s.enableGpuCrashDumps = reinterpret_cast<PFN_GFSDK_Aftermath_EnableGpuCrashDumps>(load("GFSDK_Aftermath_EnableGpuCrashDumps"));
		s.disableGpuCrashDumps = reinterpret_cast<PFN_GFSDK_Aftermath_DisableGpuCrashDumps>(load("GFSDK_Aftermath_DisableGpuCrashDumps"));
		s.getCrashDumpStatus = reinterpret_cast<PFN_GFSDK_Aftermath_GetCrashDumpStatus>(load("GFSDK_Aftermath_GetCrashDumpStatus"));
		s.dx12Initialize = reinterpret_cast<PFN_GFSDK_Aftermath_DX12_Initialize>(load("GFSDK_Aftermath_DX12_Initialize"));
		s.createContextHandle = reinterpret_cast<PFN_GFSDK_Aftermath_DX12_CreateContextHandle>(load("GFSDK_Aftermath_DX12_CreateContextHandle"));
		s.releaseContextHandle = reinterpret_cast<PFN_GFSDK_Aftermath_ReleaseContextHandle>(load("GFSDK_Aftermath_ReleaseContextHandle"));
		s.setEventMarker = reinterpret_cast<PFN_GFSDK_Aftermath_SetEventMarker>(load("GFSDK_Aftermath_SetEventMarker"));
		// [remake] Optional export: refreshes Aftermath's tracked name for a resource after SetName.
		s.updateResourceInfo = reinterpret_cast<PFN_GFSDK_Aftermath_DX12_UpdateResourceInfo>(
			::GetProcAddress(s.module, "GFSDK_Aftermath_DX12_UpdateResourceInfo"));

		if (!s.enableGpuCrashDumps || !s.disableGpuCrashDumps || !s.getCrashDumpStatus || !s.dx12Initialize ||
			!s.createContextHandle || !s.releaseContextHandle || !s.setEventMarker) {
			logger::warn("[Aftermath] GFSDK_Aftermath_Lib.x64.dll is missing required exports; disabled");
			::FreeLibrary(s.module);
			s.module = nullptr;
			return false;
		}

		// Marker strings are passed directly as marker payload (short ASCII pass names), so the
		// resolveMarker callback is not needed.
		const GFSDK_Aftermath_Result result = s.enableGpuCrashDumps(
			GFSDK_Aftermath_Version_API,
			GFSDK_Aftermath_GpuCrashDumpWatchedApiFlags_DX,
			GFSDK_Aftermath_GpuCrashDumpFeatureFlags_Default,
			OnGpuCrashDump,
			s.shaderSymbols ? OnShaderDebugInfo : nullptr,
			OnCrashDumpDescription,
			nullptr,
			nullptr);
		if (result != GFSDK_Aftermath_Result_Success) {
			logger::error("[Aftermath] GFSDK_Aftermath_EnableGpuCrashDumps failed: 0x{:08X}", static_cast<uint32_t>(result));
			::FreeLibrary(s.module);
			s.module = nullptr;
			return false;
		}

		s.enabled = true;
		logger::info("[Aftermath] GPU crash dumps enabled before device creation (dumpDir='{}', shaderSymbols={})",
			s.dumpDir.string(), s.shaderSymbols ? 1 : 0);
		return true;
	}

	bool InitializeDevice(ID3D12Device* a_device)
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		if (!s.enabled || !s.dx12Initialize) {
			logger::warn("[Aftermath] InitializeDevice called while not enabled");
			return false;
		}
		if (!a_device) {
			logger::warn("[Aftermath] InitializeDevice: device is null");
			return false;
		}

		uint32_t flags = GFSDK_Aftermath_FeatureFlags_EnableMarkers | GFSDK_Aftermath_FeatureFlags_EnableResourceTracking;
		if (s.shaderSymbols) {
			flags |= GFSDK_Aftermath_FeatureFlags_GenerateShaderDebugInfo;
			flags |= GFSDK_Aftermath_FeatureFlags_EnableShaderErrorReporting;
		}

		const GFSDK_Aftermath_Result result = s.dx12Initialize(GFSDK_Aftermath_Version_API, flags, a_device);
		if (result != GFSDK_Aftermath_Result_Success) {
			logger::error("[Aftermath] GFSDK_Aftermath_DX12_Initialize failed: 0x{:08X} (api=0x{:X}, flags=0x{:X})",
				static_cast<uint32_t>(result), static_cast<uint32_t>(GFSDK_Aftermath_Version_API), flags);
			return false;
		}

		s.deviceInitialized = true;
		logger::info("[Aftermath] initialized (api=0x{:X} [{}.{}], flags=0x{:X}, dumpDir='{}', shaderSymbols={})",
			static_cast<uint32_t>(GFSDK_Aftermath_Version_API),
			static_cast<uint32_t>(GFSDK_Aftermath_Version_API) >> 8,
			static_cast<uint32_t>(GFSDK_Aftermath_Version_API) & 0xFFu,
			flags, s.dumpDir.string(), s.shaderSymbols ? 1 : 0);
		return true;
	}

	bool IsActive()
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		return s.enabled && s.deviceInitialized;
	}

	std::filesystem::path GetDumpDir()
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		if (!s.dumpDir.empty())
			return s.dumpDir;
		const auto& ds = DeveloperSettings::Get();
		if (!ds.aftermathDumpDir.empty())
			return ds.aftermathDumpDir;
		if (const auto logDir = logger::log_directory(); logDir && !logDir->empty())
			return *logDir / "CERT_Aftermath";
		return std::filesystem::path(PLUGIN_FOLDER) / "CreationEngineRaytracing" / "CERT_Aftermath";
	}

	void UpdateResourceInfoNative(ID3D12Resource* a_resource)
	{
		if (!a_resource)
			return;
		auto& s = GetState();
		PFN_GFSDK_Aftermath_DX12_UpdateResourceInfo fn = nullptr;
		{
			std::scoped_lock lock(s.mutex);
			if (!s.enabled || !s.deviceInitialized || !s.updateResourceInfo)
				return;
			fn = s.updateResourceInfo;
		}
		fn(a_resource);
	}

	void SetMarker(nvrhi::ICommandList* a_commandList, const char* a_name, bool a_isEnd)
	{
		if (!a_commandList || !a_name || !*a_name)
			return;
		auto& s = GetState();
		if (!s.enabled || !s.deviceInitialized)
			return;

		auto* native = static_cast<ID3D12GraphicsCommandList*>(
			a_commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
		if (!native)
			return;

		GFSDK_Aftermath_ContextHandle handle = nullptr;
		PFN_GFSDK_Aftermath_SetEventMarker setMarker = nullptr;
		{
			std::scoped_lock lock(s.mutex);
			if (!s.deviceInitialized || !s.createContextHandle || !s.setEventMarker)
				return;
			auto it = s.contextHandles.find(native);
			if (it != s.contextHandles.end()) {
				handle = it->second;
			} else {
				const GFSDK_Aftermath_Result result = s.createContextHandle(native, &handle);
				if (result != GFSDK_Aftermath_Result_Success || !handle) {
					// Cache a null entry so a failing list does not retry every marker.
					logger::warn("[Aftermath] DX12_CreateContextHandle failed: 0x{:08X} (list={})",
						static_cast<uint32_t>(result), static_cast<const void*>(native));
					s.contextHandles.emplace(native, nullptr);
					return;
				}
				s.contextHandles.emplace(native, handle);
			}
			setMarker = s.setEventMarker;
		}
		if (handle && setMarker) {
			// [remake] Encode the begin/end direction in the marker text. The SDK copies the payload
			// when markerDataSize > 0, so a stack buffer is safe.
			char marker[160]{};
			std::snprintf(marker, sizeof(marker), "%s %s", a_name, a_isEnd ? "OUT" : "IN");
			setMarker(handle, marker, static_cast<uint32_t>(std::strlen(marker)) + 1u);
		}
	}

	void SetFrameState(uint64_t a_frame, bool a_remakePipeline, bool a_renderGrass, bool a_grassCover,
		bool a_sharc, bool a_omm)
	{
		auto& s = GetState();
		s.frame.store(a_frame, std::memory_order_relaxed);
		uint32_t flags = 0;
		if (a_remakePipeline) flags |= 1u;
		if (a_renderGrass) flags |= 2u;
		if (a_grassCover) flags |= 4u;
		if (a_sharc) flags |= 8u;
		if (a_omm) flags |= 16u;
		s.flags.store(flags, std::memory_order_relaxed);
	}

	void WaitForCrashDump(uint32_t a_timeoutMs)
	{
		auto& s = GetState();
		PFN_GFSDK_Aftermath_GetCrashDumpStatus getStatus = nullptr;
		{
			std::scoped_lock lock(s.mutex);
			if (!s.enabled || !s.deviceInitialized) {
				logger::warn("[Aftermath] device lost but Aftermath is not active; no .nv-gpudmp expected");
				return;
			}
			getStatus = s.getCrashDumpStatus;
		}
		if (!getStatus)
			return;

		const auto start = std::chrono::steady_clock::now();
		GFSDK_Aftermath_CrashDump_Status status = GFSDK_Aftermath_CrashDump_Status_NotStarted;
		for (;;) {
			const GFSDK_Aftermath_Result result = getStatus(&status);
			if (result != GFSDK_Aftermath_Result_Success) {
				logger::warn("[Aftermath] GFSDK_Aftermath_GetCrashDumpStatus failed: 0x{:08X}", static_cast<uint32_t>(result));
				break;
			}
			if (IsFinalStatus(status))
				break;
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			if (elapsed >= a_timeoutMs)
				break;
			::Sleep(100);
		}

		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		{
			std::scoped_lock lock(s.mutex);
			logger::info("[Aftermath] crash dump status={} after {} ms, dumps={}, shaderDebugFiles={}, dumpDir='{}'",
				StatusName(status), elapsed, s.lastDumpPath.empty() ? 0 : 1, s.shaderDebugFiles, s.dumpDir.string());
			if (!s.lastDumpPath.empty()) {
				logger::info("[Aftermath] crash dump file: '{}'", s.lastDumpPath);
			} else {
				logger::warn("[Aftermath] no .nv-gpudmp file was written");
			}
		}
	}

	void Shutdown()
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);

		for (auto& [list, handle] : s.contextHandles) {
			if (handle && s.releaseContextHandle)
				s.releaseContextHandle(handle);
		}
		s.contextHandles.clear();

		if (s.enabled && s.disableGpuCrashDumps)
			s.disableGpuCrashDumps();

		s.enabled = false;
		s.deviceInitialized = false;

		s.enableGpuCrashDumps = nullptr;
		s.disableGpuCrashDumps = nullptr;
		s.getCrashDumpStatus = nullptr;
		s.dx12Initialize = nullptr;
		s.createContextHandle = nullptr;
		s.releaseContextHandle = nullptr;
		s.setEventMarker = nullptr;

		if (s.module) {
			::FreeLibrary(s.module);
			s.module = nullptr;
		}
	}
}
