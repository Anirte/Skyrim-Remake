#include "HostContext.h"
#include "DeveloperSettings.h"

#include <dxgi1_6.h>
#include <d3d12.h>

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

		HRESULT hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(g_device.put()));
		if (FAILED(hr)) {
			hr = ::D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(g_device.put()));
		}
		if (FAILED(hr)) {
			logger::error("[Host] D3D12CreateDevice failed on adapter \"{}\" (0x{:08X})", ToUtf8(adapterDesc.Description), static_cast<uint32_t>(hr));
			return false;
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

	void Shutdown()
	{
		g_fence = nullptr;
		g_copyQueue = nullptr;
		g_computeQueue = nullptr;
		g_graphicsQueue = nullptr;
		g_device = nullptr;
		g_adapter = nullptr;
		g_gameGraphicsQueue = nullptr;
		g_ready = false;
	}

}
