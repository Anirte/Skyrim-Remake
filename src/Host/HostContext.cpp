#include "HostContext.h"
#include "DeveloperSettings.h"

#include <dxgi1_6.h>
#include <d3d12.h>

#include <mutex>
#include <unordered_map>
#include <vector>

namespace Host
{
	namespace
	{
		winrt::com_ptr<IDXGIAdapter4> g_adapter;
		winrt::com_ptr<ID3D12Device5> g_device;
		winrt::com_ptr<ID3D12CommandQueue> g_graphicsQueue;
		winrt::com_ptr<ID3D12CommandQueue> g_computeQueue;
		winrt::com_ptr<ID3D12CommandQueue> g_copyQueue;
		winrt::com_ptr<ID3D12Fence> g_fence;
		// Borrowed from InitializeRenderer: the queue the renderer submits to (owned by the host).
		winrt::com_ptr<ID3D12CommandQueue> g_gameGraphicsQueue;
		std::atomic<bool> g_ready = false;

		// [remake] Opt-in D3D12 Debug Layer diagnostics (CERT_D3D12_DEBUG=1). Off by default:
		// the debug layer slows the game down and is only used to capture ERROR/CORRUPTION
		// messages before a device loss.
		winrt::com_ptr<ID3D12Debug> g_debugController;
		winrt::com_ptr<ID3D12InfoQueue> g_infoQueue;
		// [remake] Agility SDK device factory. Must outlive the device: releases in Shutdown()
		// before the device is cleared.
		winrt::com_ptr<ID3D12DeviceFactory> g_deviceFactory;
		std::mutex g_debugMutex;
		std::unordered_map<D3D12_MESSAGE_ID, int> g_debugLoggedCounts; // [remake] per-ID counter; log first 5 instances

		bool DebugLayerRequested()
		{
			char value[8] = {};
			const DWORD len = ::GetEnvironmentVariableA("CERT_D3D12_DEBUG", value, static_cast<DWORD>(sizeof(value)));
			if (len > 0 && value[0] == '1')
			return true;
		// MO2-launched games do not inherit the caller's environment, so also treat the
		// presence of a trigger file in the SKSE docs folder as an opt-in signal.
		if (::GetFileAttributesA("C:\\\\Users\\\\Nirte\\\\Documents\\\\My Games\\\\Skyrim Special Edition\\\\SKSE\\\\CERT_D3D12_DEBUG") != INVALID_FILE_ATTRIBUTES)
			return true;
		return false;
	}

		// [remake] Directory of this SKSE plugin DLL (Data\SKSE\Plugins under MO2 VFS root).
		// GetModuleHandleEx with FROM_ADDRESS resolves the module that contains this code.
		std::string GetPluginDirectoryA()
		{
			HMODULE module = nullptr;
			if (!::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&GetPluginDirectoryA), &module) || !module)
				return {};
			char path[MAX_PATH] = {};
			const DWORD len = ::GetModuleFileNameA(module, path, static_cast<DWORD>(sizeof(path)));
			if (len == 0 || len >= sizeof(path))
				return {};
			const std::string full(path, len);
			const size_t slash = full.find_last_of("\\/");
			return slash == std::string::npos ? std::string{} : full.substr(0, slash);
		}

		std::string ToUtf8(const wchar_t* a_text)
		{
			if (!a_text || !*a_text) {
				return {};
			}
			const int size = ::WideCharToMultiByte(CP_UTF8, 0, a_text, -1, nullptr, 0, nullptr, nullptr);
			if (size <= 1) {
				return {};
			}
			std::string result(static_cast<std::size_t>(size - 1), '\0');
			::WideCharToMultiByte(CP_UTF8, 0, a_text, -1, result.data(), size, nullptr, nullptr);
			return result;
		}

		winrt::com_ptr<IDXGIAdapter4> PickAdapter(IDXGIFactory6* a_factory)
		{
			winrt::com_ptr<IDXGIAdapter4> best;
			std::uint64_t bestVRAM = 0;

			auto consider = [&best, &bestVRAM](IDXGIAdapter4* a_adapter) {
				DXGI_ADAPTER_DESC3 desc{};
				if (FAILED(a_adapter->GetDesc3(&desc))) {
					return;
				}
				// Skip the software renderer (Basic Render Driver) and the integrated GPU.
				if (desc.Flags & DXGI_ADAPTER_FLAG3_SOFTWARE) {
					return;
				}
				if (desc.DedicatedVideoMemory <= bestVRAM) {
					return;
				}
				bestVRAM = desc.DedicatedVideoMemory;
				best.copy_from(a_adapter);
			};

			for (UINT i = 0;; ++i) {
				winrt::com_ptr<IDXGIAdapter4> adapter;
				if (a_factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.put())) != S_OK) {
					break;
				}
				consider(adapter.get());
			}

			if (!best) {
				for (UINT i = 0;; ++i) {
					winrt::com_ptr<IDXGIAdapter1> adapter;
					if (a_factory->EnumAdapters1(i, adapter.put()) != S_OK) {
						break;
					}
					winrt::com_ptr<IDXGIAdapter4> adapter4;
					if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(adapter4.put())))) {
						consider(adapter4.get());
					}
				}
			}

			return best;
		}

		winrt::com_ptr<ID3D12CommandQueue> CreateQueue(ID3D12Device* a_device, D3D12_COMMAND_LIST_TYPE a_type)
		{
			D3D12_COMMAND_QUEUE_DESC desc{};
			desc.Type = a_type;
			desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
			desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

			winrt::com_ptr<ID3D12CommandQueue> queue;
			if (FAILED(a_device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put())))) {
				return nullptr;
			}
			return queue;
		}
	}

	bool CreateOwnDevice(IDXGIAdapter* a_adapter)
	{
		if (g_ready) {
			return true;
		}

		winrt::com_ptr<IDXGIAdapter4> adapter;
		if (a_adapter) {
			a_adapter->QueryInterface(IID_PPV_ARGS(adapter.put()));
		} else {
			winrt::com_ptr<IDXGIFactory6> factory;
			if (FAILED(::CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())))) {
				logger::error("[Host] CreateDXGIFactory2 failed");
				return false;
			}
			adapter = PickAdapter(factory.get());
		}

		if (!adapter) {
			logger::error("[Host] no suitable DXGI adapter found");
			return false;
		}

		DXGI_ADAPTER_DESC3 adapterDesc{};
		adapter->GetDesc3(&adapterDesc);

		// [remake] Agility SDK 619 via CreateDeviceFactory: SkyrimSE.exe does not export
		// D3D12SDKVersion/D3D12SDKPath, so the paired D3D12Core.dll/d3d12SDKLayers.dll next to
		// this plugin are only reached through a device factory. Falls back to system D3D12.
		const bool debugRequested = DebugLayerRequested();
		{
			const std::string pluginDir = GetPluginDirectoryA();
			const std::string sdkPath = pluginDir.empty() ? std::string{} : pluginDir + "\\";
			const std::string corePath = sdkPath + "D3D12Core.dll";
			const DWORD coreAttr = corePath.empty() ? INVALID_FILE_ATTRIBUTES : ::GetFileAttributesA(corePath.c_str());
			if (!pluginDir.empty() && coreAttr != INVALID_FILE_ATTRIBUTES) {
				winrt::com_ptr<ID3D12SDKConfiguration1> sdkConfig;
				const HRESULT cfgHr = ::D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(sdkConfig.put()));
				if (SUCCEEDED(cfgHr) && sdkConfig) {
					const HRESULT facHr = sdkConfig->CreateDeviceFactory(619, sdkPath.c_str(), IID_PPV_ARGS(g_deviceFactory.put()));
					if (SUCCEEDED(facHr) && g_deviceFactory) {
						logger::info("[Host] Agility SDK 619 DeviceFactory active from '{}'", sdkPath);
					} else {
						logger::warn("[Host] Agility CreateDeviceFactory(619, '{}') failed hr=0x{:08X}; falling back to system D3D12", sdkPath, static_cast<uint32_t>(facHr));
						g_deviceFactory = nullptr;
					}
				} else {
					logger::warn("[Host] D3D12GetInterface(CLSID_D3D12SDKConfiguration) failed hr=0x{:08X}; falling back to system D3D12", static_cast<uint32_t>(cfgHr));
				}
			} else {
				logger::warn("[Host] Agility D3D12Core.dll not found next to plugin DLL (dir='{}'); falling back to system D3D12", pluginDir);
			}
		}

		// [remake] Enable DRED before device creation so device-hung diagnostics are captured.
		// Prefer the device factory's configuration interface; fall back to the global one.
		{
			winrt::com_ptr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
			HRESULT dredHr = E_NOINTERFACE;
			if (g_deviceFactory) {
				dredHr = g_deviceFactory->GetConfigurationInterface(CLSID_D3D12DeviceRemovedExtendedData, IID_PPV_ARGS(dredSettings.put()));
			}
			if (FAILED(dredHr) || !dredSettings) {
				dredHr = ::D3D12GetDebugInterface(IID_PPV_ARGS(dredSettings.put()));
			}
			if (SUCCEEDED(dredHr) && dredSettings) {
				dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				// [remake] DRED v1.2: capture PIX marker/event strings into auto-breadcrumb contexts.
				winrt::com_ptr<ID3D12DeviceRemovedExtendedDataSettings1> dredSettings1;
				if (SUCCEEDED(dredSettings->QueryInterface(IID_PPV_ARGS(dredSettings1.put())))) {
					dredSettings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
					logger::info("[DRED] AutoBreadcrumbs + PageFault + BreadcrumbContexts enabled");
				}
				else {
					logger::warn("[DRED] ID3D12DeviceRemovedExtendedDataSettings1 unavailable; breadcrumb contexts disabled");
				}
			}
			else {
				logger::warn("[DRED] DRED settings unavailable hr=0x{:08X}", static_cast<uint32_t>(dredHr));
			}
		}

		// [remake] Enable the debug layer strictly before device creation when requested.
		if (debugRequested) {
			HRESULT dbgHr = E_NOINTERFACE;
			if (g_deviceFactory) {
				dbgHr = g_deviceFactory->GetConfigurationInterface(CLSID_D3D12Debug, IID_PPV_ARGS(g_debugController.put()));
			}
			if ((FAILED(dbgHr) || !g_debugController) && !g_deviceFactory) {
				dbgHr = ::D3D12GetDebugInterface(IID_PPV_ARGS(g_debugController.put()));
			}
			if (SUCCEEDED(dbgHr) && g_debugController) {
				g_debugController->EnableDebugLayer();
				if (g_deviceFactory) {
					logger::info("[D3D12Debug] Debug layer ENABLED via DeviceFactory");
				} else {
					logger::info("[D3D12Debug] Debug layer ENABLED via D3D12GetDebugInterface");
				}
			} else {
				logger::warn("[D3D12Debug] debug interface unavailable hr=0x{:08X}; debug layer unavailable", static_cast<uint32_t>(dbgHr));
			}
		}

		HRESULT hr = E_FAIL;
		if (g_deviceFactory) {
			// [remake] Allow the factory to return a device with an incompatible feature level
			// so the 12_1 -> 12_0 fallback below works through the factory as well.
			g_deviceFactory->SetFlags(D3D12_DEVICE_FACTORY_FLAG_ALLOW_RETURNING_INCOMPATIBLE_EXISTING_DEVICE);
			hr = g_deviceFactory->CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(g_device.put()));
			if (FAILED(hr) || !g_device) {
				g_device = nullptr;
				hr = g_deviceFactory->CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(g_device.put()));
			}
			if (FAILED(hr) || !g_device) {
				logger::warn("[Host] DeviceFactory CreateDevice failed hr=0x{:08X}; falling back to D3D12CreateDevice", static_cast<uint32_t>(hr));
				g_device = nullptr;
				hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(g_device.put()));
				if (FAILED(hr)) {
					hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(g_device.put()));
				}
			}
		} else {
			hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(g_device.put()));
			if (FAILED(hr)) {
				hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(g_device.put()));
			}
		}
		if (FAILED(hr) || !g_device) {
			logger::error("[Host] D3D12CreateDevice failed on adapter \"{}\" (0x{:08X})", ToUtf8(adapterDesc.Description), static_cast<uint32_t>(hr));
			return false;
		}

		if (g_debugController) {
			if (SUCCEEDED(g_device->QueryInterface(IID_PPV_ARGS(g_infoQueue.put())))) {
				g_infoQueue->SetMuteDebugOutput(FALSE);
				logger::info("[D3D12Debug] ID3D12InfoQueue attached; ERROR/CORRUPTION + important WARNING messages will be logged (first 5 per ID)");
			} else {
				logger::warn("[D3D12Debug] ID3D12InfoQueue unavailable on the host device");
			}
		}

		g_graphicsQueue = CreateQueue(g_device.get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		g_computeQueue = CreateQueue(g_device.get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
		g_copyQueue = CreateQueue(g_device.get(), D3D12_COMMAND_LIST_TYPE_COPY);
		if (!g_graphicsQueue || !g_computeQueue || !g_copyQueue) {
			logger::error("[Host] failed to create command queues");
			return false;
		}

		if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(g_fence.put())))) {
			logger::error("[Host] failed to create fence");
			return false;
		}

		g_adapter = adapter;
		g_ready = true;

		logger::info("[Host] D3D12 device ready: adapter=\"{}\" vendor=0x{:04X} device=0x{:04X} vram={} MiB luid={:08X}:{:08X}",
			ToUtf8(adapterDesc.Description),
			adapterDesc.VendorId, adapterDesc.DeviceId,
			adapterDesc.DedicatedVideoMemory / (1024ull * 1024ull),
			adapterDesc.AdapterLuid.HighPart, adapterDesc.AdapterLuid.LowPart);
		return true;
	}

	ID3D12Device5* GetDevice()
	{
		return g_device.get();
	}

	ID3D12CommandQueue* GetGraphicsQueue()
	{
		return g_graphicsQueue.get();
	}

	ID3D12CommandQueue* GetComputeQueue()
	{
		return g_computeQueue.get();
	}

	ID3D12CommandQueue* GetCopyQueue()
	{
		return g_copyQueue.get();
	}

	void SetGraphicsQueue(ID3D12CommandQueue* a_queue)
	{
		g_gameGraphicsQueue.copy_from(a_queue);
	}

	ID3D12CommandQueue* GetGameGraphicsQueue()
	{
		return g_gameGraphicsQueue.get();
	}

	void PumpDebugLayerMessages()
	{
		if (!g_infoQueue)
			return;

		std::scoped_lock lock(g_debugMutex);
		const UINT64 count = g_infoQueue->GetNumStoredMessages();
		for (UINT64 i = 0; i < count; ++i) {
			SIZE_T messageBytes = 0;
			if (FAILED(g_infoQueue->GetMessage(i, nullptr, &messageBytes)) || messageBytes == 0)
				continue;
			std::vector<std::byte> storage(messageBytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(g_infoQueue->GetMessage(i, message, &messageBytes)))
				continue;
			// [remake] CORRUPTION/ERROR always; WARNING only for resource/execution/state categories
			// (descriptor/heap/AS/state issues). Dedup: log first 5 instances of each unique ID.
			const bool isError = message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
			const bool isImportantWarning = message->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
				(message->Category == D3D12_MESSAGE_CATEGORY_RESOURCE_MANIPULATION ||
					message->Category == D3D12_MESSAGE_CATEGORY_EXECUTION ||
					message->Category == D3D12_MESSAGE_CATEGORY_STATE_SETTING ||
					message->Category == D3D12_MESSAGE_CATEGORY_STATE_CREATION);
			if (!isError && !isImportantWarning)
				continue;
			int& seen = g_debugLoggedCounts[message->ID];
			if (++seen > 5)
				continue;
			const std::string description = ToUtf8(reinterpret_cast<const wchar_t*>(message->pDescription));
			if (isError) {
				logger::error("[D3D12Debug] id={} severity={} category={} n={}: {}",
					static_cast<uint32_t>(message->ID), static_cast<int>(message->Severity),
					static_cast<int>(message->Category), seen, description);
			} else {
				logger::warn("[D3D12Debug] id={} severity={} category={} n={}: {}",
					static_cast<uint32_t>(message->ID), static_cast<int>(message->Severity),
					static_cast<int>(message->Category), seen, description);
			}
		}
		g_infoQueue->ClearStoredMessages();
	}

	void Shutdown()
	{
		PumpDebugLayerMessages();
		g_infoQueue = nullptr;
		g_debugController = nullptr;
		g_fence = nullptr;
		g_copyQueue = nullptr;
		g_computeQueue = nullptr;
		g_graphicsQueue = nullptr;
		g_device = nullptr;
		// [remake] The device factory must outlive the device; release it last.
		g_deviceFactory = nullptr;
		g_adapter = nullptr;
		g_gameGraphicsQueue = nullptr;
		g_ready = false;
	}

}
