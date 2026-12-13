#include "D3D11On12.h"
#include "Pass/Utility/Atmosphere.h" // [remake]

#include <d3dcompiler.h>
#include <cstring>

#include "RE/B/BSShaderRenderTargets.h"
#include "RE/R/Renderer.h"
#include "Bootstrap.h"
#include "GamePresent.h"
#include "PerfMenu.h"
#include "Preview.h"
#include "HostContext.h"
#include "Renderer.h"
#include "../Renderer/RenderTargetManager.h"
#include "DeveloperSettings.h"

#include <dxgi1_6.h>
#include <d3d12.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace Host::D3D11On12
{
	namespace
	{
		constexpr UINT kCommandSlotCount = 3;
		constexpr UINT kCopySlotCount = 16;

		struct CopySlot
		{
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			UINT64 fenceValue = 0;
		};

		struct PendingCopySource
		{
			UINT64 fenceValue = 0;
			winrt::com_ptr<ID3D12Resource> resource;
		};

		std::atomic<bool> g_hooksInstalled = false;
		std::atomic<bool> g_active = false;
		std::atomic<bool> g_interceptedFirstDevice = false;

		decltype(&CreateDXGIFactory) g_origCreateDXGIFactory = nullptr;
		decltype(&D3D11CreateDeviceAndSwapChain) g_origD3D11CreateDeviceAndSwapChain = nullptr;

		winrt::com_ptr<ID3D11Device> g_d3d11Device;
		winrt::com_ptr<ID3D11DeviceContext> g_d3d11Context;
		winrt::com_ptr<ID3D11On12Device> g_on12Device;
		winrt::com_ptr<ID3D11On12Device2> g_on12Device2;

		std::mutex g_copyMutex;
		std::array<CopySlot, kCopySlotCount> g_copySlots{};
		UINT g_copySlotIndex = 0;
		winrt::com_ptr<ID3D12GraphicsCommandList> g_copyCmdList;
		winrt::com_ptr<ID3D12Fence> g_copyFence;
		HANDLE g_copyFenceEvent = nullptr;
		UINT64 g_copyFenceValue = 0;
		std::vector<PendingCopySource> g_pendingCopySources;

		void WaitForCopyFenceValue(UINT64 a_value)
		{
			if (!g_copyFence || a_value == 0) {
				return;
			}
			if (g_copyFence->GetCompletedValue() < a_value) {
				g_copyFence->SetEventOnCompletion(a_value, g_copyFenceEvent);
				::WaitForSingleObject(g_copyFenceEvent, INFINITE);
			}
		}

		bool InitCopyInfrastructure(ID3D12Device* a_device)
		{
			if (!a_device) {
				return false;
			}
			if (FAILED(a_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(g_copyFence.put())))) {
				logger::warn("[Host] D3D11On12: copy CreateFence failed");
				return false;
			}
			g_copyFenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!g_copyFenceEvent) {
				logger::warn("[Host] D3D11On12: copy CreateEventW failed");
				g_copyFence = nullptr;
				return false;
			}
			for (UINT i = 0; i < kCopySlotCount; ++i) {
				if (FAILED(a_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(g_copySlots[i].allocator.put())))) {
					logger::warn("[Host] D3D11On12: copy CreateCommandAllocator failed");
					return false;
				}
				g_copySlots[i].fenceValue = 0;
			}
			if (FAILED(a_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_copySlots[0].allocator.get(), nullptr, IID_PPV_ARGS(g_copyCmdList.put())))) {
				logger::warn("[Host] D3D11On12: copy CreateCommandList failed");
				return false;
			}
			g_copyCmdList->Close();
			g_copySlotIndex = 0;
			g_copyFenceValue = 0;
			return true;
		}

		void ShutdownCopyInfrastructure()
		{
			std::scoped_lock lock(g_copyMutex);
			if (g_copyFence && Host::GetGraphicsQueue() && g_copyFenceValue > 0) {
				WaitForCopyFenceValue(g_copyFenceValue);
			}
			g_pendingCopySources.clear();
			g_copyCmdList = nullptr;
			for (auto& slot : g_copySlots) {
				slot.allocator = nullptr;
				slot.fenceValue = 0;
			}
			g_copyFence = nullptr;
			if (g_copyFenceEvent) {
				::CloseHandle(g_copyFenceEvent);
				g_copyFenceEvent = nullptr;
			}
			g_copySlotIndex = 0;
			g_copyFenceValue = 0;
		}

		DXGI_FORMAT StripSrgb(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8X8_UNORM;
			default:
				return a_format;
			}
		}

		bool CheckTearingSupport(IDXGIFactory4* a_factory)
		{
			winrt::com_ptr<IDXGIFactory5> factory5;
			if (!a_factory || FAILED(a_factory->QueryInterface(IID_PPV_ARGS(factory5.put())))) {
				return false;
			}
			BOOL allowTearing = FALSE;
			if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
				return false;
			}
			return allowTearing == TRUE;
		}

		void TransitionResource(ID3D12GraphicsCommandList* a_cmdList, ID3D12Resource* a_resource, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
		{
			if (a_before == a_after) {
				return;
			}
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
			barrier.Transition.pResource = a_resource;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = a_before;
			barrier.Transition.StateAfter = a_after;
			a_cmdList->ResourceBarrier(1, &barrier);
		}

		// ---- UI alpha coverage ------------------------------------------------------------------
		// The engine clears its backbuffer to opaque black and its UI blend states never touch the
		// alpha channel, so the UI layer has no coverage information and compositing it over the
		// path-traced image has to guess (translucent HUD/menus). Rewriting every alpha-blended state's
		// alpha channel to accumulate coverage (`dst.a = src.a + dst.a * (1 - src.a)`) and clearing the
		// backbuffer alpha to zero gives the compositor a real UI alpha channel.
		using CreateBlendState_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BLEND_DESC*, ID3D11BlendState**);
		using CreateRenderTargetView_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
		using ClearRenderTargetView_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*);

		CreateBlendState_t g_origCreateBlendState = nullptr;
		ClearRenderTargetView_t g_origClearRenderTargetView = nullptr;
		ID3D11Texture2D* g_alphaBackbuffer = nullptr;
		bool g_loggedAlphaClear = false;

		void* PatchVtableSlot(void* a_object, size_t a_slotCount, int a_slot, void* a_newFunction, void** a_original)
		{
			auto* originalVtable = *reinterpret_cast<void***>(a_object);
			auto* copy = new void*[a_slotCount];
			for (size_t i = 0; i < a_slotCount; ++i) {
				copy[i] = originalVtable[i];
			}
			*a_original = copy[a_slot];
			copy[a_slot] = a_newFunction;
			*reinterpret_cast<void***>(a_object) = copy;
			return copy;
		}

		HRESULT STDMETHODCALLTYPE Hook_CreateBlendState(ID3D11Device* a_device, const D3D11_BLEND_DESC* a_desc, ID3D11BlendState** a_out)
		{
			if (!a_desc) {
				return g_origCreateBlendState(a_device, a_desc, a_out);
			}
			D3D11_BLEND_DESC desc = *a_desc;
			bool changed = false;
			for (auto& target : desc.RenderTarget) {
				if (!target.BlendEnable) {
					continue;
				}
				if (target.BlendOpAlpha == D3D11_BLEND_OP_ADD &&
					target.SrcBlendAlpha == D3D11_BLEND_ONE &&
					target.DestBlendAlpha == D3D11_BLEND_INV_SRC_ALPHA) {
					continue;
				}
				target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				target.SrcBlendAlpha = D3D11_BLEND_ONE;
				target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
				changed = true;
			}
			return g_origCreateBlendState(a_device, changed ? &desc : a_desc, a_out);
		}

		void STDMETHODCALLTYPE Hook_ClearRenderTargetView(ID3D11DeviceContext* a_context, ID3D11RenderTargetView* a_rtv, const FLOAT* a_color)
		{
			FLOAT color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			if (a_color) {
				color[0] = a_color[0];
				color[1] = a_color[1];
				color[2] = a_color[2];
				color[3] = a_color[3];
			}
			if (a_rtv && g_alphaBackbuffer) {
				winrt::com_ptr<ID3D11Resource> resource;
				a_rtv->GetResource(resource.put());
				if (resource && resource.get() == static_cast<ID3D11Resource*>(g_alphaBackbuffer)) {
					color[3] = 0.0f;
					if (!g_loggedAlphaClear) {
						g_loggedAlphaClear = true;
						logger::info("[Host] D3D11On12: backbuffer clear detected, alpha reset for UI coverage");
					}
					static std::uint64_t s_backbufferClears = 0;
					++s_backbufferClears;
					if ((s_backbufferClears % 600) == 0) {
						logger::info("[Host] D3D11On12: backbuffer clears={}", s_backbufferClears);
					}
				}
			}
			g_origClearRenderTargetView(a_context, a_rtv, color);
		}

		void SetAlphaBackbuffer(ID3D11Texture2D* a_backbuffer)
		{
			g_alphaBackbuffer = a_backbuffer;
		}

		void InstallAlphaHooks()
		{
			static bool installed = false;
			if (installed || !g_d3d11Device || !g_d3d11Context) {
				return;
			}
			installed = true;
			// Slots from the Windows SDK header: ID3D11Device::CreateBlendState = 24,
			// ID3D11DeviceContext::ClearRenderTargetView = 50 (IUnknown + ID3D11DeviceChild included).
			PatchVtableSlot(g_d3d11Device.get(), 64, 24, reinterpret_cast<void*>(&Hook_CreateBlendState),
				reinterpret_cast<void**>(&g_origCreateBlendState));
			PatchVtableSlot(g_d3d11Context.get(), 128, 50, reinterpret_cast<void*>(&Hook_ClearRenderTargetView),
				reinterpret_cast<void**>(&g_origClearRenderTargetView));
			logger::info("[Host] D3D11On12: UI alpha coverage hooks installed (blend states + backbuffer clear)");
		}

		class SwapChainProxy final : public IDXGISwapChain4
		{
		public:
			SwapChainProxy(
				IDXGISwapChain3* a_realSwapChain,
				IDXGISwapChain4* a_realSwapChain4,
				ID3D12Device* a_d3d12Device,
				ID3D12CommandQueue* a_graphicsQueue,
				ID3D11Device* a_d3d11Device,
				ID3D11DeviceContext* a_d3d11Context,
				ID3D11On12Device* a_on12Device,
				bool a_tearingEnabled)
				: m_tearingEnabled(a_tearingEnabled)
			{
				m_realSwapChain.copy_from(a_realSwapChain);
				if (a_realSwapChain4) {
					m_realSwapChain4.copy_from(a_realSwapChain4);
				}
				m_d3d12Device.copy_from(a_d3d12Device);
				m_graphicsQueue.copy_from(a_graphicsQueue);
				m_d3d11Device.copy_from(a_d3d11Device);
				m_d3d11Context.copy_from(a_d3d11Context);
				m_on12Device.copy_from(a_on12Device);
			}

			~SwapChainProxy()
			{
				WaitForGpuIdle();
				Host::PerfMenu::Shutdown();
				ReleaseBackbuffers();
				if (m_fenceEvent) {
					::CloseHandle(m_fenceEvent);
					m_fenceEvent = nullptr;
				}
			}

			bool Initialize()
			{
				if (FAILED(m_d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(m_fence.put())))) {
					logger::error("[Host] D3D11On12: CreateFence failed");
					return false;
				}
				m_fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (!m_fenceEvent) {
					logger::error("[Host] D3D11On12: CreateEventW failed");
					return false;
				}

				for (UINT i = 0; i < kCommandSlotCount; ++i) {
					if (FAILED(m_d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(m_slots[i].allocator.put())))) {
						logger::error("[Host] D3D11On12: CreateCommandAllocator failed");
						return false;
					}
				}
				if (FAILED(m_d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_slots[0].allocator.get(), nullptr, IID_PPV_ARGS(m_cmdList.put())))) {
					logger::error("[Host] D3D11On12: CreateCommandList failed");
					return false;
				}
				m_cmdList->Close();

				DXGI_SWAP_CHAIN_DESC1 desc1{};
				if (FAILED(m_realSwapChain->GetDesc1(&desc1))) {
					logger::error("[Host] D3D11On12: GetDesc1 failed");
					return false;
				}

				return CreateBackbuffers(desc1.Width, desc1.Height, desc1.Format, desc1.BufferCount);
			}

			// IUnknown
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_ppvObj) override
			{
				if (!a_ppvObj) {
					return E_POINTER;
				}
				*a_ppvObj = nullptr;

				if (a_riid == __uuidof(IUnknown) ||
					a_riid == __uuidof(IDXGIObject) ||
					a_riid == __uuidof(IDXGIDeviceSubObject) ||
					a_riid == __uuidof(IDXGISwapChain) ||
					a_riid == __uuidof(IDXGISwapChain1) ||
					a_riid == __uuidof(IDXGISwapChain2) ||
					a_riid == __uuidof(IDXGISwapChain3) ||
					(a_riid == __uuidof(IDXGISwapChain4) && m_realSwapChain4)) {
					AddRef();
					*a_ppvObj = static_cast<IDXGISwapChain4*>(this);
					return S_OK;
				}

				return E_NOINTERFACE;
			}

			ULONG STDMETHODCALLTYPE AddRef() override
			{
				return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
			}

			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG refs = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
				if (refs == 0) {
					delete this;
				}
				return refs;
			}

			// IDXGIObject
			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a_name, UINT a_dataSize, const void* a_data) override
			{
				return m_realSwapChain->SetPrivateData(a_name, a_dataSize, a_data);
			}

			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a_name, const IUnknown* a_unknown) override
			{
				return m_realSwapChain->SetPrivateDataInterface(a_name, a_unknown);
			}

			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a_name, UINT* a_dataSize, void* a_data) override
			{
				return m_realSwapChain->GetPrivateData(a_name, a_dataSize, a_data);
			}

			HRESULT STDMETHODCALLTYPE GetParent(REFIID a_riid, void** a_parent) override
			{
				return m_realSwapChain->GetParent(a_riid, a_parent);
			}

			// IDXGIDeviceSubObject
			HRESULT STDMETHODCALLTYPE GetDevice(REFIID a_riid, void** a_device) override
			{
				if (a_riid == __uuidof(ID3D11Device) ||
					a_riid == __uuidof(ID3D11Device1) ||
					a_riid == __uuidof(ID3D11Device2) ||
					a_riid == __uuidof(ID3D11Device3) ||
					a_riid == __uuidof(ID3D11Device4) ||
					a_riid == __uuidof(ID3D11Device5) ||
					a_riid == __uuidof(ID3D11On12Device) ||
					a_riid == __uuidof(ID3D11On12Device1) ||
					a_riid == __uuidof(ID3D11On12Device2)) {
					return m_d3d11Device->QueryInterface(a_riid, a_device);
				}
				return m_realSwapChain->GetDevice(a_riid, a_device);
			}

			// IDXGISwapChain
			HRESULT STDMETHODCALLTYPE Present(UINT a_syncInterval, UINT a_flags) override
			{
				return PresentInternal(a_syncInterval, a_flags, nullptr);
			}

			HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID a_riid, void** a_surface) override
			{
				if (!m_wrappedBackbuffer11) {
					return E_FAIL;
				}
				return m_wrappedBackbuffer11->QueryInterface(a_riid, a_surface);
			}

			HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL a_fullscreen, IDXGIOutput* a_target) override
			{
				return m_realSwapChain->SetFullscreenState(a_fullscreen, a_target);
			}

			HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* a_fullscreen, IDXGIOutput** a_target) override
			{
				return m_realSwapChain->GetFullscreenState(a_fullscreen, a_target);
			}

			HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* a_desc) override
			{
				return m_realSwapChain->GetDesc(a_desc);
			}

			HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT a_bufferCount, UINT a_width, UINT a_height, DXGI_FORMAT a_newFormat, UINT a_flags) override
			{
				std::scoped_lock lock(m_mutex);
				WaitForGpuIdle();
				ReleaseBackbuffers();

				const DXGI_FORMAT sanitizedFormat = a_newFormat == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_UNKNOWN : StripSrgb(a_newFormat);
				const UINT adjustedFlags = SanitizeSwapChainFlags(a_flags);
				const HRESULT hr = m_realSwapChain->ResizeBuffers(a_bufferCount, a_width, a_height, sanitizedFormat, adjustedFlags);
				if (FAILED(hr)) {
					logger::error("[Host] D3D11On12: ResizeBuffers failed: 0x{:08X}", static_cast<uint32_t>(hr));
					return hr;
				}

				return FinalizeResize();
			}

			HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* a_newTargetParameters) override
			{
				return m_realSwapChain->ResizeTarget(a_newTargetParameters);
			}

			HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** a_output) override
			{
				return m_realSwapChain->GetContainingOutput(a_output);
			}

			HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* a_stats) override
			{
				return m_realSwapChain->GetFrameStatistics(a_stats);
			}

			HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* a_lastPresentCount) override
			{
				return m_realSwapChain->GetLastPresentCount(a_lastPresentCount);
			}

			// IDXGISwapChain1
			HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* a_desc) override
			{
				return m_realSwapChain->GetDesc1(a_desc);
			}

			HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* a_desc) override
			{
				return m_realSwapChain->GetFullscreenDesc(a_desc);
			}

			HRESULT STDMETHODCALLTYPE GetHwnd(HWND* a_hwnd) override
			{
				return m_realSwapChain->GetHwnd(a_hwnd);
			}

			HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID a_riid, void** a_unk) override
			{
				return m_realSwapChain->GetCoreWindow(a_riid, a_unk);
			}

			HRESULT STDMETHODCALLTYPE Present1(UINT a_syncInterval, UINT a_presentFlags, const DXGI_PRESENT_PARAMETERS* a_presentParameters) override
			{
				return PresentInternal(a_syncInterval, a_presentFlags, a_presentParameters);
			}

			BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
			{
				return m_realSwapChain->IsTemporaryMonoSupported();
			}

			HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** a_restrictToOutput) override
			{
				return m_realSwapChain->GetRestrictToOutput(a_restrictToOutput);
			}

			HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* a_color) override
			{
				return m_realSwapChain->SetBackgroundColor(a_color);
			}

			HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* a_color) override
			{
				return m_realSwapChain->GetBackgroundColor(a_color);
			}

			HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION a_rotation) override
			{
				return m_realSwapChain->SetRotation(a_rotation);
			}

			HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* a_rotation) override
			{
				return m_realSwapChain->GetRotation(a_rotation);
			}

			// IDXGISwapChain2
			HRESULT STDMETHODCALLTYPE SetSourceSize(UINT a_width, UINT a_height) override
			{
				return m_realSwapChain->SetSourceSize(a_width, a_height);
			}

			HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* a_width, UINT* a_height) override
			{
				return m_realSwapChain->GetSourceSize(a_width, a_height);
			}

			HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT a_maxLatency) override
			{
				return m_realSwapChain->SetMaximumFrameLatency(a_maxLatency);
			}

			HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* a_maxLatency) override
			{
				return m_realSwapChain->GetMaximumFrameLatency(a_maxLatency);
			}

			HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
			{
				return m_realSwapChain->GetFrameLatencyWaitableObject();
			}

			HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* a_matrix) override
			{
				return m_realSwapChain->SetMatrixTransform(a_matrix);
			}

			HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* a_matrix) override
			{
				return m_realSwapChain->GetMatrixTransform(a_matrix);
			}

			// IDXGISwapChain3
			UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
			{
				return m_realSwapChain->GetCurrentBackBufferIndex();
			}

			HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE a_colorSpace, UINT* a_colorSpaceSupport) override
			{
				return m_realSwapChain->CheckColorSpaceSupport(a_colorSpace, a_colorSpaceSupport);
			}

			HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE a_colorSpace) override
			{
				return m_realSwapChain->SetColorSpace1(a_colorSpace);
			}

			HRESULT STDMETHODCALLTYPE ResizeBuffers1(
				UINT a_bufferCount,
				UINT a_width,
				UINT a_height,
				DXGI_FORMAT a_format,
				UINT a_swapChainFlags,
				const UINT* a_creationNodeMask,
				IUnknown* const* a_presentQueue) override
			{
				std::scoped_lock lock(m_mutex);
				WaitForGpuIdle();
				ReleaseBackbuffers();

				const DXGI_FORMAT sanitizedFormat = a_format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_UNKNOWN : StripSrgb(a_format);
				const UINT adjustedFlags = SanitizeSwapChainFlags(a_swapChainFlags);
				const HRESULT hr = m_realSwapChain->ResizeBuffers1(
					a_bufferCount,
					a_width,
					a_height,
					sanitizedFormat,
					adjustedFlags,
					a_creationNodeMask,
					a_presentQueue);
				if (FAILED(hr)) {
					logger::error("[Host] D3D11On12: ResizeBuffers1 failed: 0x{:08X}", static_cast<uint32_t>(hr));
					return hr;
				}

				return FinalizeResize();
			}

			// IDXGISwapChain4
			HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE a_type, UINT a_size, void* a_metaData) override
			{
				if (!m_realSwapChain4) {
					return E_NOINTERFACE;
				}
				return m_realSwapChain4->SetHDRMetaData(a_type, a_size, a_metaData);
			}

		private:
			struct CommandSlot
			{
				winrt::com_ptr<ID3D12CommandAllocator> allocator;
				UINT64 fenceValue = 0;
			};

			UINT SanitizeSwapChainFlags(UINT a_flags) const
			{
				UINT result = a_flags;
				if (!m_tearingEnabled) {
					result &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
				} else {
					result |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
				}
				return result;
			}

			bool CreateBackbuffers(UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_bufferCount)
			{
				m_swapChainBuffers.clear();
				m_swapChainBuffers.reserve(a_bufferCount);
				for (UINT i = 0; i < a_bufferCount; ++i) {
					winrt::com_ptr<ID3D12Resource> buffer;
					const HRESULT hr = m_realSwapChain->GetBuffer(i, IID_PPV_ARGS(buffer.put()));
					if (FAILED(hr)) {
						logger::error("[Host] D3D11On12: swapChain->GetBuffer({}) failed: 0x{:08X}", i, static_cast<uint32_t>(hr));
						return false;
					}
					m_swapChainBuffers.push_back(std::move(buffer));
				}

				D3D12_HEAP_PROPERTIES heapProps{};
				heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

				D3D12_RESOURCE_DESC resourceDesc{};
				resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				resourceDesc.Width = a_width;
				resourceDesc.Height = a_height;
				resourceDesc.DepthOrArraySize = 1;
				resourceDesc.MipLevels = 1;
				resourceDesc.Format = a_format;
				resourceDesc.SampleDesc.Count = 1;
				resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
				resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

				HRESULT hr = m_d3d12Device->CreateCommittedResource(
					&heapProps,
					D3D12_HEAP_FLAG_NONE,
					&resourceDesc,
					D3D12_RESOURCE_STATE_COPY_SOURCE,
					nullptr,
					IID_PPV_ARGS(m_backbuffer12.put()));
				if (FAILED(hr)) {
					logger::error("[Host] D3D11On12: CreateCommittedResource backbuffer ({}x{}, fmt={}) failed: 0x{:08X}",
						a_width, a_height, static_cast<int>(a_format), static_cast<uint32_t>(hr));
					return false;
				}

				// Skyrim binds the swapchain backbuffer both as RTV and SRV (verified in FUN_141012480).
				D3D11_RESOURCE_FLAGS flags11{};
				flags11.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

				hr = m_on12Device->CreateWrappedResource(
					m_backbuffer12.get(),
					&flags11,
					D3D12_RESOURCE_STATE_COPY_SOURCE,
					D3D12_RESOURCE_STATE_COPY_SOURCE,
					IID_PPV_ARGS(m_wrappedBackbuffer11.put()));
				if (FAILED(hr)) {
					logger::error("[Host] D3D11On12: CreateWrappedResource for backbuffer failed: 0x{:08X}", static_cast<uint32_t>(hr));
					return false;
				}

				SetAlphaBackbuffer(m_wrappedBackbuffer11.get());
				if (FAILED(m_d3d11Device->CreateRenderTargetView(m_wrappedBackbuffer11.get(), nullptr, m_backbufferRtv.put()))) {
					logger::warn("[Host] D3D11On12: could not create the backbuffer RTV for the frame reset");
					m_backbufferRtv = nullptr;
				}

				// Note: per Microsoft docs, CreateWrappedResource leaves the resource in the acquired state.
				return true;
			}

			void ReleaseBackbuffers()
			{
				if (m_wrappedBackbuffer11) {
					m_wrappedBackbuffer11 = nullptr;
				}
				if (m_d3d11Context) {
					m_d3d11Context->ClearState();
					m_d3d11Context->Flush();
				}
				m_backbuffer12 = nullptr;
				m_swapChainBuffers.clear();
			}

			HRESULT FinalizeResize()
			{
				DXGI_SWAP_CHAIN_DESC1 desc1{};
				const HRESULT hr = m_realSwapChain->GetDesc1(&desc1);
				if (FAILED(hr)) {
					return hr;
				}

				if (!CreateBackbuffers(desc1.Width, desc1.Height, desc1.Format, desc1.BufferCount)) {
					return E_FAIL;
				}

				if (auto* renderer = Renderer::GetSingleton(); renderer && renderer->IsInitialized() && desc1.Width && desc1.Height) {
					renderer->SetResolution({ desc1.Width, desc1.Height });
				}
				return S_OK;
			}

			void WaitForFenceValue(UINT64 a_value)
			{
				if (!m_fence || a_value == 0) {
					return;
				}
				if (m_fence->GetCompletedValue() < a_value) {
					m_fence->SetEventOnCompletion(a_value, m_fenceEvent);
					::WaitForSingleObject(m_fenceEvent, INFINITE);
				}
			}

			void WaitForGpuIdle()
			{
				if (!m_graphicsQueue || !m_fence) {
					return;
				}
				const UINT64 value = ++m_fenceValue;
				if (SUCCEEDED(m_graphicsQueue->Signal(m_fence.get(), value))) {
					WaitForFenceValue(value);
				}
			}

			HRESULT PresentInternal(UINT a_syncInterval, UINT a_flags, const DXGI_PRESENT_PARAMETERS* a_params)
			{
				std::scoped_lock lock(m_mutex);

				static std::atomic<int> s_presentCalls{ 0 };
				static std::atomic<int> s_certPresents{ 0 };
				static std::atomic<int> s_enginePresents{ 0 };
				const int presentCall = ++s_presentCalls;
				static std::atomic<int> s_proxyPresents{ 0 };
				const int proxyPresent = ++s_proxyPresents;
				if ((proxyPresent % 200) == 0) {
					logger::info("[Host] proxy presents: count={} cert={} engine={}", proxyPresent, s_certPresents.load(), s_enginePresents.load());
				}
				if (presentCall <= 3) {
					DXGI_SWAP_CHAIN_DESC1 desc1{};
					m_realSwapChain->GetDesc1(&desc1);
					logger::info("[Host] present args: sync={} flags=0x{:X} tearing={} buffers={} effect={} fmt={}",
						a_syncInterval, a_flags, m_tearingEnabled ? 1 : 0, desc1.BufferCount, static_cast<int>(desc1.SwapEffect), static_cast<int>(desc1.Format));
				}
				if ((presentCall % 60) == 0) {
					logger::info("[Host] presents: total={} cert={} engine={}",
						presentCall, s_certPresents.load(), s_enginePresents.load());
				}

				if (!m_wrappedBackbuffer11 || !m_backbuffer12 || m_swapChainBuffers.empty()) {
					return m_realSwapChain->Present(a_syncInterval, a_flags);
				}

				ID3D11Resource* wrappedRes = m_wrappedBackbuffer11.get();

				// Light performance overlay (End) draws into the finished engine frame before it is
				// released to D3D12 and copied to the real swapchain.
				if (m_backbufferRtv) {
					HWND gameWindow = nullptr;
					if (auto* main = RE::Main::GetSingleton()) {
						gameWindow = reinterpret_cast<HWND>(main->wnd);
					}
					Host::PerfMenu::Initialize(m_d3d11Device.get(), m_d3d11Context.get(), gameWindow);
					D3D11_TEXTURE2D_DESC backbufferDesc{};
					m_wrappedBackbuffer11->GetDesc(&backbufferDesc);
					Host::PerfMenu::Render(m_backbufferRtv.get(), backbufferDesc.Width, backbufferDesc.Height);
				}

				m_on12Device->ReleaseWrappedResources(&wrappedRes, 1);
				m_d3d11Context->Flush();

				// CERT composites its path-traced frame into the engine's own render targets inside the
				// frame (see CompositePathTracedToEngine), so the wrapped backbuffer already holds the
				// finished image: forward it to the current swapchain buffer and present it.
				const UINT bbIndex = m_realSwapChain->GetCurrentBackBufferIndex();
				ID3D12Resource* target = m_swapChainBuffers[bbIndex].get();

				auto& slot = m_slots[m_slotIndex];
				m_slotIndex = (m_slotIndex + 1) % kCommandSlotCount;
				WaitForFenceValue(slot.fenceValue);

				HRESULT hr = slot.allocator->Reset();
				if (SUCCEEDED(hr)) {
					hr = m_cmdList->Reset(slot.allocator.get(), nullptr);
				}
				if (SUCCEEDED(hr)) {
					TransitionResource(m_cmdList.get(), target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
					m_cmdList->CopyResource(target, m_backbuffer12.get());
					TransitionResource(m_cmdList.get(), target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
					hr = m_cmdList->Close();
					if (SUCCEEDED(hr)) {
						ID3D12CommandList* lists[] = { m_cmdList.get() };
						m_graphicsQueue->ExecuteCommandLists(1, lists);
						const UINT64 signalVal = ++m_fenceValue;
						if (SUCCEEDED(m_graphicsQueue->Signal(m_fence.get(), signalVal))) {
							slot.fenceValue = signalVal;
						}
					}
				}

				UINT presentFlags = a_flags;
				if (!m_tearingEnabled || a_syncInterval != 0) {
					presentFlags &= ~DXGI_PRESENT_ALLOW_TEARING;
				}

				HRESULT presentHr = S_OK;
				if (a_params) {
					presentHr = m_realSwapChain->Present1(a_syncInterval, presentFlags, a_params);
				} else {
					presentHr = m_realSwapChain->Present(a_syncInterval, presentFlags);
				}
				++s_certPresents;

				static bool loggedFirst = false;
				if (!loggedFirst) {
					loggedFirst = true;
					logger::info("[Host] D3D11On12: first Present() hr=0x{:08X} removed12=0x{:08X}",
						static_cast<uint32_t>(presentHr),
						static_cast<uint32_t>(m_d3d12Device->GetDeviceRemovedReason()));
				}

				m_on12Device->AcquireWrappedResources(&wrappedRes, 1);

				return presentHr;
			}

			std::atomic<ULONG> m_refCount{ 1 };
			std::mutex m_mutex;

			winrt::com_ptr<IDXGISwapChain3> m_realSwapChain;
			winrt::com_ptr<IDXGISwapChain4> m_realSwapChain4;
			winrt::com_ptr<ID3D12Device> m_d3d12Device;
			winrt::com_ptr<ID3D12CommandQueue> m_graphicsQueue;
			winrt::com_ptr<ID3D11Device> m_d3d11Device;
			winrt::com_ptr<ID3D11DeviceContext> m_d3d11Context;
			winrt::com_ptr<ID3D11On12Device> m_on12Device;

			std::vector<winrt::com_ptr<ID3D12Resource>> m_swapChainBuffers;
			winrt::com_ptr<ID3D12Resource> m_backbuffer12;
			winrt::com_ptr<ID3D11Texture2D> m_wrappedBackbuffer11;
			winrt::com_ptr<ID3D11RenderTargetView> m_backbufferRtv;

			std::array<CommandSlot, kCommandSlotCount> m_slots{};
			UINT m_slotIndex = 0;
			winrt::com_ptr<ID3D12GraphicsCommandList> m_cmdList;
			winrt::com_ptr<ID3D12Fence> m_fence;
			HANDLE m_fenceEvent = nullptr;
			UINT64 m_fenceValue = 0;

			bool m_tearingEnabled = false;
		};

		HRESULT WINAPI hk_CreateDXGIFactory(REFIID a_riid, void** a_ppFactory)
		{
			if (g_origCreateDXGIFactory) {
				const HRESULT hr = g_origCreateDXGIFactory(__uuidof(IDXGIFactory4), a_ppFactory);
				if (SUCCEEDED(hr)) {
					return hr;
				}
				return g_origCreateDXGIFactory(a_riid, a_ppFactory);
			}
			return ::CreateDXGIFactory(a_riid, a_ppFactory);
		}

		HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
			IDXGIAdapter* a_pAdapter,
			D3D_DRIVER_TYPE a_driverType,
			HMODULE a_software,
			UINT a_flags,
			const D3D_FEATURE_LEVEL* a_pFeatureLevels,
			UINT a_featureLevels,
			UINT a_sdkVersion,
			const DXGI_SWAP_CHAIN_DESC* a_pSwapChainDesc,
			IDXGISwapChain** a_ppSwapChain,
			ID3D11Device** a_ppDevice,
			D3D_FEATURE_LEVEL* a_pFeatureLevel,
			ID3D11DeviceContext** a_ppImmediateContext)
		{
			// Only intercept the primary engine device+swapchain creation.
			if (!a_pSwapChainDesc || !a_ppSwapChain || !a_ppDevice || !a_ppImmediateContext || g_interceptedFirstDevice.exchange(true)) {
				return g_origD3D11CreateDeviceAndSwapChain(
					a_pAdapter, a_driverType, a_software, a_flags,
					a_pFeatureLevels, a_featureLevels, a_sdkVersion,
					a_pSwapChainDesc, a_ppSwapChain, a_ppDevice, a_pFeatureLevel, a_ppImmediateContext);
			}

			auto fallbackToOriginal = [&](const char* a_reason, HRESULT a_hr = S_OK) {
				logger::error("[Host] D3D11On12: {} (hr=0x{:08X}), falling back to native D3D11", a_reason, static_cast<uint32_t>(a_hr));
				Shutdown();
				return g_origD3D11CreateDeviceAndSwapChain(
					a_pAdapter, a_driverType, a_software, a_flags,
					a_pFeatureLevels, a_featureLevels, a_sdkVersion,
					a_pSwapChainDesc, a_ppSwapChain, a_ppDevice, a_pFeatureLevel, a_ppImmediateContext);
			};

			if (!Host::CreateOwnDevice(a_pAdapter)) {
				return fallbackToOriginal("Host::CreateOwnDevice failed");
			}

			HMODULE d3d11Module = ::GetModuleHandleW(L"d3d11.dll");
			if (!d3d11Module) {
				d3d11Module = ::LoadLibraryW(L"d3d11.dll");
			}
			auto pfnD3D11On12CreateDevice = d3d11Module
				? reinterpret_cast<PFN_D3D11ON12_CREATE_DEVICE>(::GetProcAddress(d3d11Module, "D3D11On12CreateDevice"))
				: nullptr;
			if (!pfnD3D11On12CreateDevice) {
				return fallbackToOriginal("D3D11On12CreateDevice export not found");
			}

			IUnknown* queues[] = { Host::GetGraphicsQueue() };
			const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			const UINT on12Flags = (a_flags & ~D3D11_CREATE_DEVICE_DEBUG) | D3D11_CREATE_DEVICE_BGRA_SUPPORT;

			D3D_FEATURE_LEVEL createdLevel = D3D_FEATURE_LEVEL_11_1;
			winrt::com_ptr<ID3D11Device> d3d11Device;
			winrt::com_ptr<ID3D11DeviceContext> d3d11Context;
			HRESULT hr = pfnD3D11On12CreateDevice(
				Host::GetDevice(),
				on12Flags,
				levels,
				static_cast<UINT>(std::size(levels)),
				queues,
				1,
				0,
				d3d11Device.put(),
				d3d11Context.put(),
				&createdLevel);
			if (FAILED(hr)) {
				return fallbackToOriginal("D3D11On12CreateDevice failed", hr);
			}

			winrt::com_ptr<ID3D11On12Device> on12Device;
			hr = d3d11Device->QueryInterface(IID_PPV_ARGS(on12Device.put()));
			if (FAILED(hr)) {
				return fallbackToOriginal("QueryInterface ID3D11On12Device failed", hr);
			}

			winrt::com_ptr<ID3D11On12Device2> on12Device2;
			d3d11Device->QueryInterface(IID_PPV_ARGS(on12Device2.put()));

			winrt::com_ptr<ID3D11Device5> d3d11Device5;
			hr = d3d11Device->QueryInterface(IID_PPV_ARGS(d3d11Device5.put()));
			if (FAILED(hr)) {
				return fallbackToOriginal("QueryInterface ID3D11Device5 failed", hr);
			}

			winrt::com_ptr<IDXGIFactory4> factory4;
			if (a_pAdapter) {
				a_pAdapter->GetParent(IID_PPV_ARGS(factory4.put()));
			}
			if (!factory4) {
				hr = ::CreateDXGIFactory2(0, IID_PPV_ARGS(factory4.put()));
				if (FAILED(hr)) {
					return fallbackToOriginal("CreateDXGIFactory2 failed", hr);
				}
			}

			DXGI_SWAP_CHAIN_DESC1 desc1{};
			desc1.Width = a_pSwapChainDesc->BufferDesc.Width;
			desc1.Height = a_pSwapChainDesc->BufferDesc.Height;
			desc1.Format = StripSrgb(a_pSwapChainDesc->BufferDesc.Format);
			desc1.Stereo = FALSE;
			desc1.SampleDesc.Count = 1;
			desc1.SampleDesc.Quality = 0;
			desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc1.BufferCount = std::max<UINT>(2u, a_pSwapChainDesc->BufferCount);
			desc1.Scaling = DXGI_SCALING_STRETCH;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

			UINT scFlags = 0;
			if (a_pSwapChainDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) {
				scFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
			}
			if (a_pSwapChainDesc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
				scFlags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
			}
			const bool tearingSupported = CheckTearingSupport(factory4.get());
			const bool enableTearing = (a_pSwapChainDesc->Windowed != FALSE) && tearingSupported &&
				((a_pSwapChainDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0);
			if (enableTearing) {
				scFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
			}
			desc1.Flags = scFlags;

			DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc{};
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenPtr = nullptr;
			if (!a_pSwapChainDesc->Windowed) {
				fullscreenDesc.RefreshRate = a_pSwapChainDesc->BufferDesc.RefreshRate;
				fullscreenDesc.ScanlineOrdering = a_pSwapChainDesc->BufferDesc.ScanlineOrdering;
				fullscreenDesc.Scaling = a_pSwapChainDesc->BufferDesc.Scaling;
				fullscreenDesc.Windowed = FALSE;
				fullscreenPtr = &fullscreenDesc;
			}

			winrt::com_ptr<IDXGISwapChain1> swapChain1;
			hr = factory4->CreateSwapChainForHwnd(
				Host::GetGraphicsQueue(),
				a_pSwapChainDesc->OutputWindow,
				&desc1,
				fullscreenPtr,
				nullptr,
				swapChain1.put());
			if (FAILED(hr)) {
				return fallbackToOriginal("CreateSwapChainForHwnd failed", hr);
			}

			winrt::com_ptr<IDXGISwapChain3> swapChain3 = swapChain1.try_as<IDXGISwapChain3>();
			if (!swapChain3) {
				return fallbackToOriginal("SwapChain is not IDXGISwapChain3");
			}
			winrt::com_ptr<IDXGISwapChain4> swapChain4 = swapChain1.try_as<IDXGISwapChain4>();

			// Keep DXGI from hijacking Alt+Enter unexpectedly while we wrap the swapchain.
			factory4->MakeWindowAssociation(a_pSwapChainDesc->OutputWindow, DXGI_MWA_NO_ALT_ENTER);

			static std::atomic<int> s_proxyCount{ 0 };
			logger::info("[Host] swapchain proxy #{} created (real swapchain {})", ++s_proxyCount,
				static_cast<const void*>(swapChain3.get()));
			auto* proxy = new SwapChainProxy(
				swapChain3.get(),
				swapChain4.get(),
				Host::GetDevice(),
				Host::GetGraphicsQueue(),
				d3d11Device.get(),
				d3d11Context.get(),
				on12Device.get(),
				enableTearing);
			if (!proxy->Initialize()) {
				proxy->Release();
				return fallbackToOriginal("SwapChainProxy::Initialize failed");
			}

			g_d3d11Device = d3d11Device;
			g_d3d11Context = d3d11Context;
			g_on12Device = on12Device;
			g_on12Device2 = on12Device2;

			if (a_pFeatureLevel) {
				*a_pFeatureLevel = createdLevel;
			}
			*a_ppDevice = d3d11Device.detach();
			*a_ppImmediateContext = d3d11Context.detach();
			*a_ppSwapChain = proxy;

			// Initialize CERT's Renderer immediately before returning to Skyrim's InitD3D so that
			// Hooks::InstallD3D11 is active for every engine render target, texture, and buffer!
			Host::SetGraphicsQueue(Host::GetGraphicsQueue());
			RendererSettings rendererSettings{};
			if (!Renderer::GetSingleton()->Initialize(
					&rendererSettings,
					d3d11Device5.get(),
					Host::GetDevice(),
					Host::GetGraphicsQueue(),
					Host::GetComputeQueue(),
					Host::GetCopyQueue())) {
				logger::error("[Host] D3D11On12: CERT Renderer::Initialize failed");
				return S_OK;
			}

			if (!InitCopyInfrastructure(Host::GetDevice())) {
				logger::warn("[Host] D3D11On12: copy infrastructure unavailable");
			}

			g_active = true;
			logger::info("[Host] D3D11On12 initialized: {}x{}, format={}, tearing={}, on12Device2={}, CERT Renderer initialized early",
				desc1.Width, desc1.Height, static_cast<int>(desc1.Format), enableTearing, g_on12Device2 != nullptr);

			return S_OK;
		}
	}

	void InstallHooks()
	{
		if (g_hooksInstalled.exchange(true)) {
			return;
		}

		const auto origFactory = SKSE::PatchIAT(hk_CreateDXGIFactory, "dxgi.dll", "CreateDXGIFactory");
		const auto origD3D11 = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");

		g_origCreateDXGIFactory = reinterpret_cast<decltype(&CreateDXGIFactory)>(origFactory);
		g_origD3D11CreateDeviceAndSwapChain = reinterpret_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(origD3D11);

		Host::PerfMenu::InstallInputHook();

		logger::info("[Host] D3D11On12 IAT hooks installed: CreateDXGIFactory={}, D3D11CreateDeviceAndSwapChain={}",
			g_origCreateDXGIFactory != nullptr, g_origD3D11CreateDeviceAndSwapChain != nullptr);
	}

	bool IsActive()
	{
		return g_active.load(std::memory_order_acquire);
	}

	ID3D11On12Device* GetOn12Device()
	{
		return g_on12Device.get();
	}

	ID3D11On12Device2* GetOn12Device2()
	{
		return g_on12Device2.get();
	}

	ID3D11DeviceContext* GetImmediateContext()
	{
		return g_d3d11Context.get();
	}

	bool CopyTextureToD3D12(ID3D11Resource* a_src11, ID3D12Resource** a_outDst12, const char* a_debugName)
	{
		if (!a_outDst12) {
			return false;
		}
		*a_outDst12 = nullptr;

		auto* d3d12Device = Host::GetDevice();
		auto* graphicsQueue = Host::GetGraphicsQueue();
		if (!g_active.load(std::memory_order_acquire) || !g_on12Device2 || !a_src11 || !d3d12Device || !graphicsQueue || !g_copyCmdList || !g_copyFence) {
			return false;
		}

		const char* label = a_debugName ? a_debugName : "Texture";
		std::scoped_lock lock(g_copyMutex);

		const UINT64 completedFence = g_copyFence->GetCompletedValue();
		std::erase_if(g_pendingCopySources, [completedFence](const PendingCopySource& entry) {
			return entry.fenceValue <= completedFence;
		});

		winrt::com_ptr<ID3D12Resource> src12;
		HRESULT hr = g_on12Device2->UnwrapUnderlyingResource(a_src11, graphicsQueue, IID_PPV_ARGS(src12.put()));
		if (FAILED(hr) || !src12) {
			static std::atomic<int> s_unwrapErrCount{ 0 };
			if (s_unwrapErrCount.fetch_add(1) < 10) {
				const HRESULT d3d12Removed = d3d12Device->GetDeviceRemovedReason();
				logger::error("[Host] D3D11On12: UnwrapUnderlyingResource failed for {} (hr=0x{:08X}, d3d12Removed=0x{:08X})",
					label, static_cast<uint32_t>(hr), static_cast<uint32_t>(d3d12Removed));
			}
			return false;
		}

		const D3D12_RESOURCE_DESC srcDesc = src12->GetDesc();
		if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || srcDesc.SampleDesc.Count > 1) {
			g_on12Device2->ReturnUnderlyingResource(a_src11, 0, nullptr, nullptr);
			return false;
		}

		D3D12_HEAP_PROPERTIES heapProps{};
		heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

		D3D12_RESOURCE_DESC dstDesc = srcDesc;
		dstDesc.Alignment = 0;
		dstDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		dstDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		winrt::com_ptr<ID3D12Resource> dst12;
		hr = d3d12Device->CreateCommittedResource(
			&heapProps,
			D3D12_HEAP_FLAG_NONE,
			&dstDesc,
			D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr,
			IID_PPV_ARGS(dst12.put()));
		if (FAILED(hr) || !dst12) {
			static std::atomic<int> s_allocErrCount{ 0 };
			if (s_allocErrCount.fetch_add(1) < 10) {
				logger::error("[Host] D3D11On12: CreateCommittedResource copy target failed for {} (hr=0x{:08X}, {}x{}, fmt={})",
					label, static_cast<uint32_t>(hr), dstDesc.Width, dstDesc.Height, static_cast<int>(dstDesc.Format));
			}
			g_on12Device2->ReturnUnderlyingResource(a_src11, 0, nullptr, nullptr);
			return false;
		}

		auto& slot = g_copySlots[g_copySlotIndex];
		g_copySlotIndex = (g_copySlotIndex + 1) % kCopySlotCount;
		WaitForCopyFenceValue(slot.fenceValue);

		hr = slot.allocator->Reset();
		if (SUCCEEDED(hr)) {
			hr = g_copyCmdList->Reset(slot.allocator.get(), nullptr);
		}
		if (FAILED(hr)) {
			logger::error("[Host] D3D11On12: failed to reset copy command list for {} (hr=0x{:08X})", label, static_cast<uint32_t>(hr));
			g_on12Device2->ReturnUnderlyingResource(a_src11, 0, nullptr, nullptr);
			return false;
		}

		TransitionResource(g_copyCmdList.get(), src12.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		g_copyCmdList->CopyResource(dst12.get(), src12.get());
		TransitionResource(g_copyCmdList.get(), src12.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		TransitionResource(
			g_copyCmdList.get(),
			dst12.get(),
			D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		hr = g_copyCmdList->Close();
		if (FAILED(hr)) {
			logger::error("[Host] D3D11On12: copy command list Close failed for {} (hr=0x{:08X})", label, static_cast<uint32_t>(hr));
			g_on12Device2->ReturnUnderlyingResource(a_src11, 0, nullptr, nullptr);
			return false;
		}

		ID3D12CommandList* lists[] = { g_copyCmdList.get() };
		graphicsQueue->ExecuteCommandLists(1, lists);

		UINT64 fenceVal = ++g_copyFenceValue;
		hr = graphicsQueue->Signal(g_copyFence.get(), fenceVal);
		if (FAILED(hr)) {
			logger::error("[Host] D3D11On12: copy queue Signal failed for {} (hr=0x{:08X})", label, static_cast<uint32_t>(hr));
			g_on12Device2->ReturnUnderlyingResource(a_src11, 0, nullptr, nullptr);
			return false;
		}
		slot.fenceValue = fenceVal;

		ID3D12Fence* fencePtr = g_copyFence.get();
		hr = g_on12Device2->ReturnUnderlyingResource(a_src11, 1, &fenceVal, &fencePtr);
		if (FAILED(hr)) {
			logger::warn("[Host] D3D11On12: ReturnUnderlyingResource failed for {} (hr=0x{:08X})", label, static_cast<uint32_t>(hr));
		}

		g_pendingCopySources.push_back({ fenceVal, std::move(src12) });
		*a_outDst12 = dst12.detach();
		return true;
	}

	// ---- Path-traced frame -> engine render target (canonical D3D11On12 interop) ---------------
	struct alignas(16) CompositeParamsCB
	{
		float exposure;
		int tonemapMode;
		int convertAP1ToSRGB;
		int applyGamma;
		// [remake] local exposure parameters
		float keyValue;
		float shadowContrast;
		float highlightContrast;
		int localExposureEnabled;
		float fullWidth;
		float fullHeight;
		float localWidth;
		float localHeight;
		// [remake] saturation control + explicit padding keeps the block a multiple of 16 bytes
		float saturation;
		float auroraActive; // [remake]
		float pad1;
		float pad2;
	};

	// [remake] sky-aware luminance metering parameters
	struct alignas(16) LumaParamsCB
	{
		float skyMeterWeight;
		int hasDepth;
		float pad0;
		float pad1;
	};

	constexpr UINT kLumaGridSize = 16;
	constexpr UINT kLumaStagingSlots = 6;

	winrt::com_ptr<ID3D11Resource> g_ptWrapped;
	winrt::com_ptr<ID3D11ShaderResourceView> g_ptWrappedSrv;
	ID3D12Resource* g_ptWrappedSource = nullptr;
	winrt::com_ptr<ID3D11Resource> g_ptDepthWrapped;
	winrt::com_ptr<ID3D11ShaderResourceView> g_ptDepthWrappedSrv;
	ID3D12Resource* g_ptDepthWrappedSource = nullptr;
	winrt::com_ptr<ID3D11VertexShader> g_compositeVS;
	winrt::com_ptr<ID3D11PixelShader> g_compositePS;
	winrt::com_ptr<ID3D11PixelShader> g_depthPS;
	winrt::com_ptr<ID3D11PixelShader> g_lumaPS;
	winrt::com_ptr<ID3D11Buffer> g_compositeCB;
	winrt::com_ptr<ID3D11Buffer> g_lumaCB;
	winrt::com_ptr<ID3D11Texture2D> g_lumaRT;
	winrt::com_ptr<ID3D11RenderTargetView> g_lumaRtv;
	// [remake] local exposure: 1/8 resolution log-luminance targets and shaders
	winrt::com_ptr<ID3D11PixelShader> g_localDownsamplePS;
	winrt::com_ptr<ID3D11PixelShader> g_bilateralHPS;
	winrt::com_ptr<ID3D11PixelShader> g_bilateralVPS;
	winrt::com_ptr<ID3D11Texture2D> g_localLumaA;
	winrt::com_ptr<ID3D11Texture2D> g_localLumaB;
	winrt::com_ptr<ID3D11RenderTargetView> g_localLumaArtv;
	winrt::com_ptr<ID3D11RenderTargetView> g_localLumaBrtv;
	winrt::com_ptr<ID3D11ShaderResourceView> g_localLumaAsrv;
	winrt::com_ptr<ID3D11ShaderResourceView> g_localLumaBsrv;
	UINT g_localWidth = 0;
	UINT g_localHeight = 0;
	std::array<winrt::com_ptr<ID3D11Texture2D>, kLumaStagingSlots> g_lumaStaging{};
	std::array<bool, kLumaStagingSlots> g_lumaSlotWritten{};
	UINT g_lumaSlotIndex = 0;
	winrt::com_ptr<ID3D11RasterizerState> g_compositeRaster;
	winrt::com_ptr<ID3D11DepthStencilState> g_depthWriteState;
	bool g_compositeReady = false;

	std::mutex g_tonemapMutex;
	ToneMapSettings g_tonemapSettings{};
	ToneMapTelemetry g_tonemapTelemetry{};
	float g_adaptedEV = 0.0f;
	float g_lastAvgLuma = 0.0f;
	float g_lastTargetEV = 0.0f;
	bool g_hasAdaptedEV = false;
	std::chrono::steady_clock::time_point g_lastAdaptTime{};

	ToneMapSettings GetToneMapSettings()
	{
		std::scoped_lock lock(g_tonemapMutex);
		return g_tonemapSettings;
	}

	void SetToneMapSettings(const ToneMapSettings& a_settings)
	{
		std::scoped_lock lock(g_tonemapMutex);
		g_tonemapSettings = a_settings;
	}

	ToneMapTelemetry GetToneMapTelemetry()
	{
		std::scoped_lock lock(g_tonemapMutex);
		return g_tonemapTelemetry;
	}

	// [remake] 1/8 resolution log-luminance targets for the edge-preserving local exposure chain.
	bool EnsureLocalExposureTargets(UINT a_fullWidth, UINT a_fullHeight)
	{
		const UINT localW = std::max(1u, a_fullWidth / 8u);
		const UINT localH = std::max(1u, a_fullHeight / 8u);
		if (!g_d3d11Device) {
			return false;
		}
		if (g_localLumaA && g_localLumaB && g_localWidth == localW && g_localHeight == localH) {
			return true;
		}
		g_localLumaAsrv = nullptr;
		g_localLumaBsrv = nullptr;
		g_localLumaArtv = nullptr;
		g_localLumaBrtv = nullptr;
		g_localLumaA = nullptr;
		g_localLumaB = nullptr;
		g_localWidth = 0;
		g_localHeight = 0;

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = localW;
		desc.Height = localH;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(g_d3d11Device->CreateTexture2D(&desc, nullptr, g_localLumaA.put())) ||
			FAILED(g_d3d11Device->CreateTexture2D(&desc, nullptr, g_localLumaB.put())) ||
			FAILED(g_d3d11Device->CreateRenderTargetView(g_localLumaA.get(), nullptr, g_localLumaArtv.put())) ||
			FAILED(g_d3d11Device->CreateRenderTargetView(g_localLumaB.get(), nullptr, g_localLumaBrtv.put())) ||
			FAILED(g_d3d11Device->CreateShaderResourceView(g_localLumaA.get(), nullptr, g_localLumaAsrv.put())) ||
			FAILED(g_d3d11Device->CreateShaderResourceView(g_localLumaB.get(), nullptr, g_localLumaBsrv.put()))) {
			logger::warn("[Host] D3D11On12: local exposure target creation failed ({}x{})", localW, localH);
			return false;
		}
		g_localWidth = localW;
		g_localHeight = localH;
		return true;
	}

	bool EnsureCompositePipeline()
	{
		if (g_compositeReady) {
			return true;
		}
		if (!g_d3d11Device) {
			return false;
		}
		static const char* kVertexShader = R"(
struct VSOutput { float4 position : SV_Position; };
VSOutput main(uint vertexID : SV_VertexID)
{
	float2 uv = float2((vertexID << 1) & 2, vertexID & 2);
	VSOutput output;
	output.position = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
	return output;
})";
		static const char* kPixelShader = R"(
cbuffer CompositeParams : register(b0)
{
	float Exposure;
	int TonemapMode;
	int ConvertAP1ToSRGB;
	int ApplyGamma;
	float KeyValue;
	float ShadowContrast;
	float HighlightContrast;
	int LocalExposureEnabled;
	float FullWidth;
	float FullHeight;
	float LocalWidth;
	float LocalHeight;
	float Saturation;
	float AuroraActive; // [remake]
	float Pad1;
	float Pad2;
};
Texture2D<float4> PathTraced : register(t0);
Texture2D<float> LocalLuma : register(t1);
Texture2D<float> SkyDepth : register(t2);

float3 AP1ToLinearSRGB(float3 c)
{
	return float3(
		 1.705051f * c.r - 0.621792f * c.g - 0.083259f * c.b,
		-0.130256f * c.r + 1.140805f * c.g - 0.010548f * c.b,
		-0.024003f * c.r - 0.128969f * c.g + 1.152972f * c.b
	);
}

float3 TonemapACES(float3 x)
{
	const float a = 2.51f;
	const float b = 0.03f;
	const float c = 2.43f;
	const float d = 0.59f;
	const float e = 0.14f;
	return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float3 TonemapAgX(float3 color)
{
	const float3x3 agxInset = float3x3(
		0.842479062253094f, 0.0784335999999992f, 0.0792237451477643f,
		0.0423282422610123f, 0.878468636469772f, 0.0791661274605434f,
		0.0423756549057051f, 0.0784336f, 0.879142973793104f);
	const float3x3 agxOutset = float3x3(
		1.19687900512017f, -0.0980208811401368f, -0.0990297440797205f,
		-0.0528968517574562f, 1.15190312990417f, -0.0989611768448433f,
		-0.0529716355144438f, -0.0980434501171241f, 1.15107367264116f);
	float3 v = mul(agxInset, max(color, 0.0f));
	v = clamp(log2(max(v, 1e-6f)), -12.47393f, 4.026069f);
	v = (v + 12.47393f) / (4.026069f + 12.47393f);
	float3 v2 = v * v;
	float3 v4 = v2 * v2;
	v = 15.5f * v4 * v2 - 40.14f * v4 * v + 31.96f * v4 - 6.868f * v2 * v + 0.4298f * v2 + 0.1191f * v - 0.00232f;
	v = mul(agxOutset, v);
	return pow(saturate(v), 2.2f);
}

float3 TonemapReinhard(float3 x)
{
	return x / (1.0f + x);
}

float4 main(float4 position : SV_Position) : SV_Target
{
	float3 color = PathTraced.Load(int3(int2(position.xy), 0)).rgb;
	if (TonemapMode == 3) {
		return float4(color, 1.0f);
	}
	color = max(color, 0.0f);

	// [remake] Edge-preserving local exposure (UE5 style) evaluated in AP1 log-luminance space,
	// the same space the 1/8 downsampled base was built in.
	float localGain = 1.0f;
	float localAdjEV = 0.0f; // [remake] kept in scope for the saturation block below
	if (LocalExposureEnabled != 0 && LocalWidth > 0.0f && LocalHeight > 0.0f) {
		const float3 kLumaWeights = float3(0.2722287f, 0.6740818f, 0.0536895f);
		const float sigmaRange2 = 1.35f * 1.35f;
		float pixelLogL = log2(max(dot(color, kLumaWeights), 1e-4f));

		float2 lc = (position.xy / float2(FullWidth, FullHeight)) * float2(LocalWidth, LocalHeight) - 0.5f;
		int2 base = int2(floor(lc));
		float2 f = frac(lc);
		int2 maxCoord = int2(int(LocalWidth) - 1, int(LocalHeight) - 1);

		int2 c00 = clamp(base + int2(0, 0), int2(0, 0), maxCoord);
		int2 c10 = clamp(base + int2(1, 0), int2(0, 0), maxCoord);
		int2 c01 = clamp(base + int2(0, 1), int2(0, 0), maxCoord);
		int2 c11 = clamp(base + int2(1, 1), int2(0, 0), maxCoord);

		float b00 = LocalLuma.Load(int3(c00, 0));
		float b10 = LocalLuma.Load(int3(c10, 0));
		float b01 = LocalLuma.Load(int3(c01, 0));
		float b11 = LocalLuma.Load(int3(c11, 0));

		float w00 = (1.0f - f.x) * (1.0f - f.y) * exp(-0.5f * (b00 - pixelLogL) * (b00 - pixelLogL) / sigmaRange2);
		float w10 = f.x * (1.0f - f.y) * exp(-0.5f * (b10 - pixelLogL) * (b10 - pixelLogL) / sigmaRange2);
		float w01 = (1.0f - f.x) * f.y * exp(-0.5f * (b01 - pixelLogL) * (b01 - pixelLogL) / sigmaRange2);
		float w11 = f.x * f.y * exp(-0.5f * (b11 - pixelLogL) * (b11 - pixelLogL) / sigmaRange2);

		float sumW = w00 + w10 + w01 + w11;
		float localBase = pixelLogL;
		// [remake] Weak bilateral support must not draw an exposure contour
		// across dim auroral gradients. Preserve the normal path for geometry.
		if (AuroraActive > 0.0f && SkyDepth.Load(int3(int2(position.xy),0)) == 1.0f && sumW < 0.0625f) {
			float guide = (b00*w00 + b10*w10 + b01*w01 + b11*w11) / max(sumW,1e-12f);
			float confidence = smoothstep(-22.0f,-4.0f,log2(max(sumW,1e-12f)));
			localBase = lerp(pixelLogL,guide,confidence);
		} else if (sumW > 1e-5f) {
			localBase = (b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11) / sumW;
		}

		float targetMidLog = log2(max(KeyValue / max(Exposure, 1e-4f), 1e-4f));
		float deltaEV = localBase - targetMidLog;
		float compressedDelta = (deltaEV < 0.0f) ? (deltaEV * ShadowContrast) : (deltaEV * HighlightContrast);
		// [remake] tighter positive ceiling: shadows must stay deep instead of turning grey-flat
		localAdjEV = clamp(compressedDelta - deltaEV, -1.25f, 1.15f);
		localGain = exp2(localAdjEV);
	}

	if (ConvertAP1ToSRGB != 0) {
		color = max(AP1ToLinearSRGB(color), 0.0f);
	}
	color *= Exposure * localGain;

	// [remake] Natural saturation control + subtle shadow desaturation (human scotopic/mesopic response)
	// so lifted dark wood and soil do not turn overly orange.
	if (Saturation != 1.0f || localAdjEV > 0.0f) {
		float lumaSRGB = dot(color, float3(0.2126f, 0.7152f, 0.0722f));
		float shadowDesat = (localAdjEV > 0.0f) ? saturate(1.0f - localAdjEV * 0.18f) : 1.0f;
		color = max(lerp(lumaSRGB.xxx, color, Saturation * shadowDesat), 0.0f);
	}

	if (TonemapMode == 0) {
		color = TonemapACES(color);
	} else if (TonemapMode == 1) {
		color = TonemapAgX(color);
	} else {
		color = TonemapReinhard(color);
	}
	if (ApplyGamma != 0) {
		color = pow(saturate(color), 1.0f / 2.2f);
	}
	// Static interleaved gradient noise, one display code peak-to-peak.
	// Keep it out of HDR lighting, exposure, geometry and the raw debug path.
	if (SkyDepth.Load(int3(int2(position.xy), 0)) == 1.0f) {
		float noise = frac(52.9829189f * frac(dot(position.xy, float2(0.06711056f, 0.00583715f)))) - 0.5f;
		float3 stepSize = 1.0f / 255.0f;
		if (ApplyGamma == 0)
			stepSize *= 2.2f * pow(max(saturate(color), 1e-6f), 1.2f / 2.2f);
		color = saturate(color + noise * stepSize);
	}
	return float4(color, 1.0f);
})";
		static const char* kLumaPixelShader = R"(
cbuffer LumaParams : register(b0)
{
	float SkyMeterWeight;
	int HasDepth;
	float2 Pad;
};
Texture2D<float4> PathTraced : register(t0);
Texture2D<float> PathTracedDepth : register(t1);
float2 main(float4 position : SV_Position) : SV_Target
{
	uint width, height;
	PathTraced.GetDimensions(width, height);
	int2 cell = int2(position.xy);
	float sumLogW = 0.0f;
	float sumW = 0.0f;
	[unroll]
	for (int dy = 0; dy < 4; ++dy) {
		[unroll]
		for (int dx = 0; dx < 4; ++dx) {
			float2 uv = (float2(cell * 4 + int2(dx, dy)) + 0.5f) / 64.0f;
			int2 px = clamp(int2(uv * float2(width, height)), int2(0, 0), int2(int(width) - 1, int(height) - 1));
			float3 rgb = max(PathTraced.Load(int3(px, 0)).rgb, 0.0f);
			// ACEScg (AP1) luminance weights
			float luma = dot(rgb, float3(0.2722287f, 0.6740818f, 0.0536895f));
			float logL = log2(max(luma, 1e-4f));

			// [remake] centre/foreground weighted metering
			float2 d = (uv - float2(0.5f, 0.56f)) * float2(1.25f, 1.35f);
			float w = lerp(1.0f, 0.35f, saturate(dot(d, d)));

			if (HasDepth != 0) {
				float depth = PathTracedDepth.Load(int3(px, 0));
				if (depth <= 0.0f || depth >= 0.9999f) {
					w *= SkyMeterWeight;
				}
			}

			sumLogW += logL * w;
			sumW += w;
		}
	}
	return float2(sumLogW / max(sumW, 1e-5f), sumW);
})";
		static const char* kLocalDownsamplePS = R"(
Texture2D<float4> PathTraced : register(t0);
float main(float4 position : SV_Position) : SV_Target
{
	uint width, height;
	PathTraced.GetDimensions(width, height);
	int2 maxCoord = int2(int(width) - 1, int(height) - 1);
	// [remake] each 1/8 texel averages an 8x8 block with a uniform 4x4 grid
	float2 blockOrigin = position.xy * 8.0f;
	float sumLog = 0.0f;
	[unroll]
	for (int dy = 0; dy < 4; ++dy) {
		[unroll]
		for (int dx = 0; dx < 4; ++dx) {
			int2 px = clamp(int2(blockOrigin + (float2(dx, dy) + 0.5f) * 2.0f), int2(0, 0), maxCoord);
			float3 rgb = max(PathTraced.Load(int3(px, 0)).rgb, 0.0f);
			float luma = dot(rgb, float3(0.2722287f, 0.6740818f, 0.0536895f));
			sumLog += log2(max(luma, 1e-4f));
		}
	}
	return sumLog * (1.0f / 16.0f);
})";
		static const char* kLocalBilateralShader = R"(
Texture2D<float> Source : register(t0);
float main(float4 position : SV_Position) : SV_Target
{
	uint width, height;
	Source.GetDimensions(width, height);
	int2 p = int2(position.xy);
	int2 maxCoord = int2(int(width) - 1, int(height) - 1);
	float center = Source.Load(int3(p, 0));
	const float sigmaSpatial = 3.0f;
	const float sigmaRange2 = 1.35f * 1.35f;
	float sum = 0.0f;
	float wsum = 0.0f;
	[unroll]
	for (int k = -6; k <= 6; ++k) {
		// OFFSET_X / OFFSET_Y are injected per pass (horizontal / vertical)
		int2 offset = int2(k * 2 * OFFSET_X, k * 2 * OFFSET_Y);
		int2 q = clamp(p + offset, int2(0, 0), maxCoord);
		float v = Source.Load(int3(q, 0));
		float d = float(k);
		float ws = exp(-0.5f * d * d / (sigmaSpatial * sigmaSpatial));
		float dr = v - center;
		float wr = exp(-0.5f * dr * dr / sigmaRange2);
		sum += v * ws * wr;
		wsum += ws * wr;
	}
	return sum / max(wsum, 1e-5f);
})";
		static const char* kDepthPixelShader = R"(
Texture2D<float> PathTracedDepth : register(t0);
float main(float4 position : SV_Position) : SV_Depth
{
	float depth = PathTracedDepth.Load(int3(int2(position.xy), 0));
	return (depth > 0.0f && depth < 1.0f) ? depth : 1.0f;
})";
		winrt::com_ptr<ID3DBlob> vsBlob;
		winrt::com_ptr<ID3DBlob> psBlob;
		winrt::com_ptr<ID3DBlob> lumaPsBlob;
		winrt::com_ptr<ID3DBlob> depthPsBlob;
		winrt::com_ptr<ID3DBlob> localDownsampleBlob;
		winrt::com_ptr<ID3DBlob> bilateralHBlob;
		winrt::com_ptr<ID3DBlob> bilateralVBlob;
		winrt::com_ptr<ID3DBlob> errorBlob;
		const auto compile = [](const char* a_source, const char* a_target, ID3DBlob** a_blob, ID3DBlob** a_error) {
			return D3DCompile(a_source, std::strlen(a_source), "cert-engine-composite", nullptr, nullptr, "main",
				a_target, 0, 0, a_blob, a_error);
		};
		// [remake] the bilateral kernel is compiled twice with an injected axis
		const std::string bilateralHorizontal = std::string("#define OFFSET_X 1\n#define OFFSET_Y 0\n") + kLocalBilateralShader;
		const std::string bilateralVertical = std::string("#define OFFSET_X 0\n#define OFFSET_Y 1\n") + kLocalBilateralShader;
		if (FAILED(compile(kVertexShader, "vs_5_0", vsBlob.put(), errorBlob.put())) ||
			FAILED(compile(kPixelShader, "ps_5_0", psBlob.put(), errorBlob.put())) ||
			FAILED(compile(kLumaPixelShader, "ps_5_0", lumaPsBlob.put(), errorBlob.put())) ||
			FAILED(compile(kLocalDownsamplePS, "ps_5_0", localDownsampleBlob.put(), errorBlob.put())) ||
			FAILED(compile(bilateralHorizontal.c_str(), "ps_5_0", bilateralHBlob.put(), errorBlob.put())) ||
			FAILED(compile(bilateralVertical.c_str(), "ps_5_0", bilateralVBlob.put(), errorBlob.put())) ||
			FAILED(compile(kDepthPixelShader, "ps_5_0", depthPsBlob.put(), errorBlob.put()))) {
			logger::warn("[Host] D3D11On12: engine composite shader compilation failed ({})",
				errorBlob ? static_cast<const char*>(errorBlob->GetBufferPointer()) : "?");
			return false;
		}
		if (FAILED(g_d3d11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, g_compositeVS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, g_compositePS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(lumaPsBlob->GetBufferPointer(), lumaPsBlob->GetBufferSize(), nullptr, g_lumaPS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(localDownsampleBlob->GetBufferPointer(), localDownsampleBlob->GetBufferSize(), nullptr, g_localDownsamplePS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(bilateralHBlob->GetBufferPointer(), bilateralHBlob->GetBufferSize(), nullptr, g_bilateralHPS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(bilateralVBlob->GetBufferPointer(), bilateralVBlob->GetBufferSize(), nullptr, g_bilateralVPS.put())) ||
			FAILED(g_d3d11Device->CreatePixelShader(depthPsBlob->GetBufferPointer(), depthPsBlob->GetBufferSize(), nullptr, g_depthPS.put()))) {
			logger::warn("[Host] D3D11On12: engine composite shader creation failed");
			return false;
		}

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(CompositeParamsCB);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(g_d3d11Device->CreateBuffer(&cbDesc, nullptr, g_compositeCB.put()))) {
			return false;
		}
		// [remake] sky-aware metering constant buffer
		D3D11_BUFFER_DESC lumaCbDesc = cbDesc;
		lumaCbDesc.ByteWidth = sizeof(LumaParamsCB);
		if (FAILED(g_d3d11Device->CreateBuffer(&lumaCbDesc, nullptr, g_lumaCB.put()))) {
			return false;
		}

		D3D11_TEXTURE2D_DESC lumaDesc{};
		lumaDesc.Width = kLumaGridSize;
		lumaDesc.Height = kLumaGridSize;
		lumaDesc.MipLevels = 1;
		lumaDesc.ArraySize = 1;
		lumaDesc.Format = DXGI_FORMAT_R32G32_FLOAT; // [remake] (weighted log2 luma, weight)
		lumaDesc.SampleDesc.Count = 1;
		lumaDesc.Usage = D3D11_USAGE_DEFAULT;
		lumaDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
		if (FAILED(g_d3d11Device->CreateTexture2D(&lumaDesc, nullptr, g_lumaRT.put())) ||
			FAILED(g_d3d11Device->CreateRenderTargetView(g_lumaRT.get(), nullptr, g_lumaRtv.put()))) {
			return false;
		}

		D3D11_TEXTURE2D_DESC stagingDesc = lumaDesc;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.BindFlags = 0;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (UINT i = 0; i < kLumaStagingSlots; ++i) {
			if (FAILED(g_d3d11Device->CreateTexture2D(&stagingDesc, nullptr, g_lumaStaging[i].put()))) {
				return false;
			}
			g_lumaSlotWritten[i] = false;
		}

		D3D11_RASTERIZER_DESC rasterizerDesc{};
		rasterizerDesc.FillMode = D3D11_FILL_SOLID;
		rasterizerDesc.CullMode = D3D11_CULL_NONE;
		rasterizerDesc.ScissorEnable = FALSE;
		rasterizerDesc.MultisampleEnable = FALSE;
		if (FAILED(g_d3d11Device->CreateRasterizerState(&rasterizerDesc, g_compositeRaster.put()))) {
			return false;
		}
		// SV_Depth is only written when the depth test is enabled; ALWAYS + write mask ALL writes it.
		D3D11_DEPTH_STENCIL_DESC depthDesc{};
		depthDesc.DepthEnable = TRUE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		depthDesc.StencilEnable = FALSE;
		if (FAILED(g_d3d11Device->CreateDepthStencilState(&depthDesc, g_depthWriteState.put()))) {
			return false;
		}
		g_compositeReady = true;
		return true;
	}

	bool EnsureWrappedPathTraced(ID3D12Resource* a_source)
	{
		if (g_ptWrapped && g_ptWrappedSource == a_source) {
			return true;
		}
		g_ptWrapped = nullptr;
		g_ptWrappedSrv = nullptr;
		g_ptWrappedSource = nullptr;
		if (!g_on12Device || !g_d3d11Device || !a_source) {
			return false;
		}
		// The D3D12 renderer leaves the composite in the pixel-shader-resource state and uses it as an
		// unordered-access target on the next frame; nvrhi declares the same states on its side.
		D3D11_RESOURCE_FLAGS flags{};
		flags.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		winrt::com_ptr<ID3D11Resource> wrapped;
		const HRESULT hr = g_on12Device->CreateWrappedResource(a_source, &flags,
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
			IID_PPV_ARGS(wrapped.put()));
		if (FAILED(hr)) {
			logger::warn("[Host] D3D11On12: CreateWrappedResource for the path-traced frame failed (0x{:08X})",
				static_cast<uint32_t>(hr));
			return false;
		}
		if (FAILED(g_d3d11Device->CreateShaderResourceView(wrapped.get(), nullptr, g_ptWrappedSrv.put()))) {
			logger::warn("[Host] D3D11On12: path-traced frame SRV creation failed");
			return false;
		}
		g_ptWrapped = wrapped;
		g_ptWrappedSource = a_source;
		logger::info("[Host] D3D11On12: wrapped the path-traced frame for the engine composite");
		return true;
	}

	std::atomic<int> g_debugEngineTarget{ 0 };

	void SetDebugEngineTarget(int a_index)
	{
		g_debugEngineTarget.store(a_index, std::memory_order_release);
	}

	int GetDebugEngineTarget()
	{
		return g_debugEngineTarget.load(std::memory_order_acquire);
	}

	bool EnsureWrappedPathTracedDepth(ID3D12Resource* a_source)
	{
		if (g_ptDepthWrapped && g_ptDepthWrappedSource == a_source) {
			return true;
		}
		g_ptDepthWrapped = nullptr;
		g_ptDepthWrappedSrv = nullptr;
		g_ptDepthWrappedSource = nullptr;
		if (!g_on12Device || !g_d3d11Device || !a_source) {
			return false;
		}
		// The CERT render target manager creates ClipDepth with an unordered-access initial state and keeps it,
		// so D3D11On12 must be told the same in/out states.
		D3D11_RESOURCE_FLAGS flags{};
		flags.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		winrt::com_ptr<ID3D11Resource> wrapped;
		const HRESULT hr = g_on12Device->CreateWrappedResource(a_source, &flags,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			IID_PPV_ARGS(wrapped.put()));
		if (FAILED(hr)) {
			logger::warn("[Host] D3D11On12: CreateWrappedResource for path-traced depth failed (0x{:08X})",
				static_cast<uint32_t>(hr));
			return false;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		srvDesc.Texture2D.MostDetailedMip = 0;
		if (FAILED(g_d3d11Device->CreateShaderResourceView(wrapped.get(), &srvDesc, g_ptDepthWrappedSrv.put()))) {
			logger::warn("[Host] D3D11On12: path-traced depth SRV creation failed");
			return false;
		}
		g_ptDepthWrapped = wrapped;
		g_ptDepthWrappedSource = a_source;
		logger::info("[Host] D3D11On12: wrapped path-traced depth for engine particle occlusion");
		return true;
	}

	void CompositePathTracedToEngine(ID3D12Resource* a_pathTraced12)
	{
		if (!g_d3d11Context || !g_on12Device) {
			return;
		}
		if (!EnsureCompositePipeline()) {
			return;
		}
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		if (!renderer) {
			return;
		}
		auto& renderTargets = renderer->GetRuntimeData().renderTargets;
		auto& main = renderTargets[RE::RENDER_TARGETS::kMAIN];
		if (!main.RTV || !main.texture) {
			return;
		}

		// Debug: draw an engine render target instead of the path-traced image.
		ID3D11ShaderResourceView* debugSource = nullptr;
		ID3D11Resource* debugResource = nullptr;
		const int debugTarget = GetDebugEngineTarget();
		if (debugTarget > 0) {
			using RT = RE::RENDER_TARGETS::RENDER_TARGET;
			static const RT kDebugTargets[] = {
				RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA,
				RE::RENDER_TARGETS::kUNDERWATER_MASK,
				RE::RENDER_TARGETS::kGETHIT_BUFFER,
				RE::RENDER_TARGETS::kIMAGESPACE_VOLUMETRIC_LIGHTING,
				RE::RENDER_TARGETS::kLDR_DOWNSAMPLE0,
				RE::RENDER_TARGETS::kHDR_BLOOM,
				RE::RENDER_TARGETS::kSAO,
				RE::RENDER_TARGETS::kSHADOW_MASK,
				RE::RENDER_TARGETS::kMAIN,
			};
			constexpr int kDebugTargetCount = static_cast<int>(std::size(kDebugTargets));
			if (debugTarget > kDebugTargetCount) {
				return;
			}
			auto& target = renderTargets[kDebugTargets[debugTarget - 1]];
			debugSource = reinterpret_cast<ID3D11ShaderResourceView*>(target.SRV);
			debugResource = reinterpret_cast<ID3D11Resource*>(target.texture);
			if (!debugSource || !debugResource) {
				return;
			}
			static std::atomic<int> loggedDebug{ -1 };
			if (loggedDebug.exchange(debugTarget) != debugTarget) {
				logger::info("[Host] debug engine target {} drawn instead of path tracing", debugTarget);
			}
		} else if (!a_pathTraced12 || !EnsureWrappedPathTraced(a_pathTraced12) || !g_ptWrappedSrv) {
			return;
		}
		auto* context = g_d3d11Context.get();

		ID3D11RenderTargetView* savedRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* savedDsv = nullptr;
		context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, &savedDsv);
		ID3D11BlendState* savedBlend = nullptr;
		FLOAT savedBlendFactor[4]{};
		UINT savedSampleMask = 0;
		context->OMGetBlendState(&savedBlend, savedBlendFactor, &savedSampleMask);
		ID3D11DepthStencilState* savedDepth = nullptr;
		UINT savedStencilRef = 0;
		context->OMGetDepthStencilState(&savedDepth, &savedStencilRef);
		ID3D11RasterizerState* savedRaster = nullptr;
		context->RSGetState(&savedRaster);
		D3D11_VIEWPORT savedViewport{};
		UINT viewportCount = 1;
		context->RSGetViewports(&viewportCount, &savedViewport);

		D3D11_TEXTURE2D_DESC mainDesc{};
		reinterpret_cast<ID3D11Texture2D*>(main.texture)->GetDesc(&mainDesc);
		D3D11_VIEWPORT viewport{};
		viewport.Width = static_cast<float>(mainDesc.Width);
		viewport.Height = static_cast<float>(mainDesc.Height);
		viewport.MinDepth = 0.0f;
		viewport.MaxDepth = 1.0f;

		ID3D11RenderTargetView* target = reinterpret_cast<ID3D11RenderTargetView*>(main.RTV);
		ID3D11ShaderResourceView* source = debugTarget > 0 ? debugSource : g_ptWrappedSrv.get();
		ID3D11Resource* wrappedResource = debugTarget > 0 ? nullptr : g_ptWrapped.get();

		ID3D11Buffer* savedPsCb = nullptr;
		context->PSGetConstantBuffers(0, 1, &savedPsCb);

		if (wrappedResource) {
			g_on12Device->AcquireWrappedResources(&wrappedResource, 1);
		}

		// Compute average log-luminance on a 16x16 target and read it back two frames later (no GPU stall).
		const ToneMapSettings tmSettings = GetToneMapSettings();
		static const bool s_noCommunityShaders = (::GetModuleHandleW(L"CommunityShaders.dll") == nullptr);
		const bool convertAP1 = s_noCommunityShaders && (debugTarget <= 0) && tmSettings.convertAP1ToSRGB;
		const bool applyGamma = s_noCommunityShaders && (debugTarget <= 0) && tmSettings.applyGamma;

		// [remake] Wrap the path-traced depth once per frame: both the sky-aware metering (t1 of the
		// luma pass) and the particle depth injection read it, so it is acquired before the luma pass
		// and released once after both passes.
		ID3D12Resource* ptDepth12 = nullptr;
		bool depthInjectionReady = false;
		if (debugTarget <= 0) {
			auto* certRenderer = Renderer::GetSingleton();
			auto* depthTexture = certRenderer ? certRenderer->RenderTargetManager().GetTexture(RenderTarget::ClipDepth) : nullptr;
			ptDepth12 = depthTexture ? static_cast<ID3D12Resource*>(
				depthTexture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)) : nullptr;
			if (ptDepth12 && EnsureWrappedPathTracedDepth(ptDepth12) && g_ptDepthWrappedSrv) {
				depthInjectionReady = true;
				ID3D11Resource* wrappedDepthResource = g_ptDepthWrapped.get();
				g_on12Device->AcquireWrappedResources(&wrappedDepthResource, 1);
			}
		}

		if (debugTarget <= 0 && g_lumaRtv && g_lumaPS) {
			D3D11_VIEWPORT lumaViewport{};
			lumaViewport.Width = static_cast<float>(kLumaGridSize);
			lumaViewport.Height = static_cast<float>(kLumaGridSize);
			lumaViewport.MinDepth = 0.0f;
			lumaViewport.MaxDepth = 1.0f;

			ID3D11RenderTargetView* lumaRtv = g_lumaRtv.get();
			context->OMSetRenderTargets(1, &lumaRtv, nullptr);
			context->RSSetViewports(1, &lumaViewport);
			context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
			context->OMSetDepthStencilState(nullptr, 0);
			context->RSSetState(g_compositeRaster.get());
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShader(g_compositeVS.get(), nullptr, 0);
			context->PSSetShader(g_lumaPS.get(), nullptr, 0);
			if (g_lumaCB) {
				LumaParamsCB lumaParams{};
				lumaParams.skyMeterWeight = tmSettings.skyMeterWeight;
				lumaParams.hasDepth = depthInjectionReady ? 1 : 0;
				D3D11_MAPPED_SUBRESOURCE lumaMapped{};
				if (SUCCEEDED(context->Map(g_lumaCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &lumaMapped))) {
					std::memcpy(lumaMapped.pData, &lumaParams, sizeof(lumaParams));
					context->Unmap(g_lumaCB.get(), 0);
				}
				ID3D11Buffer* lumaCbPtr = g_lumaCB.get();
				context->PSSetConstantBuffers(0, 1, &lumaCbPtr);
			}
			context->PSSetShaderResources(0, 1, &source);
			ID3D11ShaderResourceView* lumaDepthSrv = depthInjectionReady ? g_ptDepthWrappedSrv.get() : nullptr;
			context->PSSetShaderResources(1, 1, &lumaDepthSrv);
			context->Draw(3, 0);
			ID3D11ShaderResourceView* nullLumaSrvs[2] = { nullptr, nullptr };
			context->PSSetShaderResources(0, 2, nullLumaSrvs);

			const UINT writeSlot = g_lumaSlotIndex;
			const UINT readSlot = (g_lumaSlotIndex + 1) % kLumaStagingSlots;
			g_lumaSlotIndex = (g_lumaSlotIndex + 1) % kLumaStagingSlots;

			context->CopyResource(g_lumaStaging[writeSlot].get(), g_lumaRT.get());
			g_lumaSlotWritten[writeSlot] = true;

			static int s_lumaMapFailures = 0;
			if (g_lumaSlotWritten[readSlot]) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				// DO_NOT_WAIT keeps the present thread from stalling, but with a 3 slot ring the copy was
				// often still in flight and Map kept failing, so avgLuma froze at the first value it ever
				// read (0.0083 in every hour). The ring is deeper now; if the non-blocking Map still fails
				// for a while, one blocking Map resynchronises the readback instead of freezing it.
				const bool forceBlocking = s_lumaMapFailures > 120;
				HRESULT mapResult = forceBlocking
					? context->Map(g_lumaStaging[readSlot].get(), 0, D3D11_MAP_READ, 0, &mapped)
					: context->Map(g_lumaStaging[readSlot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (FAILED(mapResult)) {
					++s_lumaMapFailures;
				} else {
					s_lumaMapFailures = 0;
				}
				if (SUCCEEDED(mapResult)) {
					// [remake] each cell is (weighted average log2 luma, total weight)
					std::array<std::pair<float, float>, kLumaGridSize * kLumaGridSize> cells{};
					size_t cellCount = 0;
					for (UINT y = 0; y < kLumaGridSize; ++y) {
						const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
						for (UINT x = 0; x < kLumaGridSize; ++x) {
							cells[cellCount++] = { row[x * 2 + 0], std::max(row[x * 2 + 1], 0.0f) };
						}
					}
					context->Unmap(g_lumaStaging[readSlot].get(), 0);

					std::sort(cells.begin(), cells.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

					double totalWeight = 0.0;
					double totalLogWeighted = 0.0;
					for (const auto& cell : cells) {
						totalWeight += static_cast<double>(cell.second);
						totalLogWeighted += static_cast<double>(cell.first) * static_cast<double>(cell.second);
					}

					// Trim the darkest and brightest tails by accumulated weight.
					const double lowPct = std::clamp(static_cast<double>(tmSettings.histLowPercent), 0.0, 0.95);
					const double highPct = std::clamp(static_cast<double>(tmSettings.histHighPercent), lowPct + 0.01, 1.0);
					const double lowWeight = totalWeight * lowPct;
					const double highWeight = totalWeight * highPct;

					double acc = 0.0;
					double accLogWeighted = 0.0;
					double accWeight = 0.0;
					for (const auto& cell : cells) {
						const double weight = static_cast<double>(cell.second);
						const double start = acc;
						const double end = acc + weight;
						acc = end;
						const double overlap = std::min(end, highWeight) - std::max(start, lowWeight);
						if (overlap > 0.0) {
							accLogWeighted += static_cast<double>(cell.first) * overlap;
							accWeight += overlap;
						}
						if (end >= highWeight) {
							break;
						}
					}

					double avgLog2 = (accWeight > 1e-6) ? (accLogWeighted / accWeight) : 0.0;
					if (accWeight <= 1e-6) {
						avgLog2 = (totalWeight > 1e-6) ? (totalLogWeighted / totalWeight) : std::log2(1e-4);
					}
					g_lastAvgLuma = static_cast<float>(std::exp2(avgLog2));
					const float rawExposure = tmSettings.keyValue / std::max(g_lastAvgLuma, 1e-4f);
					g_lastTargetEV = std::clamp(std::log2(std::max(rawExposure, 1e-4f)), tmSettings.minEV, tmSettings.maxEV);

					const auto now = std::chrono::steady_clock::now();
					if (!g_hasAdaptedEV) {
						g_adaptedEV = g_lastTargetEV;
						g_hasAdaptedEV = true;
					} else {
						const float dt = std::clamp(std::chrono::duration<float>(now - g_lastAdaptTime).count(), 0.0f, 0.25f);
						// [remake] asymmetric adaptation: closing the iris (brighter scene) is faster than opening
						const float baseSpeed = std::max(tmSettings.adaptSpeed, 0.1f);
						const float speed = (g_lastTargetEV < g_adaptedEV) ? (baseSpeed * 1.5f) : baseSpeed;
						const float alpha = 1.0f - std::exp(-dt * speed);
						g_adaptedEV += (g_lastTargetEV - g_adaptedEV) * alpha;
					}
					g_lastAdaptTime = now;
					g_lumaSlotWritten[readSlot] = false;
				}
			}
		}

		const float totalEV = (tmSettings.autoExposure ? g_adaptedEV : 0.0f) + tmSettings.exposureBiasEV;
		const float appliedExposure = std::exp2(totalEV);

		// [remake] Edge-preserving local exposure chain at 1/8 resolution: downsample, bilateral H, bilateral V.
		const bool localExposureActive = tmSettings.localExposure && debugTarget <= 0 &&
			EnsureLocalExposureTargets(mainDesc.Width, mainDesc.Height) &&
			g_localDownsamplePS && g_bilateralHPS && g_bilateralVPS;
		if (localExposureActive) {
			D3D11_VIEWPORT localViewport{};
			localViewport.Width = static_cast<float>(g_localWidth);
			localViewport.Height = static_cast<float>(g_localHeight);
			localViewport.MinDepth = 0.0f;
			localViewport.MaxDepth = 1.0f;
			context->RSSetViewports(1, &localViewport);
			context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
			context->OMSetDepthStencilState(nullptr, 0);
			context->RSSetState(g_compositeRaster.get());
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShader(g_compositeVS.get(), nullptr, 0);
			ID3D11Buffer* nullCb = nullptr;
			context->PSSetConstantBuffers(0, 1, &nullCb);

			ID3D11RenderTargetView* localARtv = g_localLumaArtv.get();
			ID3D11RenderTargetView* localBRtv = g_localLumaBrtv.get();
			ID3D11ShaderResourceView* localASrv = g_localLumaAsrv.get();
			ID3D11ShaderResourceView* localBSrv = g_localLumaBsrv.get();

			context->PSSetShader(g_localDownsamplePS.get(), nullptr, 0);
			context->PSSetShaderResources(0, 1, &source);
			context->OMSetRenderTargets(1, &localARtv, nullptr);
			context->Draw(3, 0);

			context->PSSetShader(g_bilateralHPS.get(), nullptr, 0);
			context->PSSetShaderResources(0, 1, &localASrv);
			context->OMSetRenderTargets(1, &localBRtv, nullptr);
			context->Draw(3, 0);

			context->PSSetShader(g_bilateralVPS.get(), nullptr, 0);
			context->PSSetShaderResources(0, 1, &localBSrv);
			context->OMSetRenderTargets(1, &localARtv, nullptr);
			context->Draw(3, 0);

			ID3D11ShaderResourceView* nullLocalSrv = nullptr;
			context->PSSetShaderResources(0, 1, &nullLocalSrv);
		}

		if (g_compositeCB) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(context->Map(g_compositeCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				auto* cb = static_cast<CompositeParamsCB*>(mapped.pData);
				cb->exposure = appliedExposure;
				cb->tonemapMode = (debugTarget > 0) ? 3 : tmSettings.tonemapMode;
				cb->convertAP1ToSRGB = convertAP1 ? 1 : 0;
				cb->applyGamma = applyGamma ? 1 : 0;
				cb->keyValue = tmSettings.keyValue;
				cb->shadowContrast = tmSettings.shadowContrast;
				cb->highlightContrast = tmSettings.highlightContrast;
				cb->localExposureEnabled = localExposureActive ? 1 : 0;
				cb->fullWidth = static_cast<float>(mainDesc.Width);
				cb->fullHeight = static_cast<float>(mainDesc.Height);
				cb->localWidth = static_cast<float>(g_localWidth);
				cb->localHeight = static_cast<float>(g_localHeight);
				cb->saturation = tmSettings.saturation;
				cb->auroraActive = ::Pass::Utility::Atmosphere::AuroraActive() ? 1.0f : 0.0f; // [remake]
				cb->pad1 = 0.0f;
				cb->pad2 = 0.0f;
				context->Unmap(g_compositeCB.get(), 0);
			}
		}

		{
			std::scoped_lock lock(g_tonemapMutex);
			g_tonemapTelemetry.avgLuminance = g_lastAvgLuma;
			g_tonemapTelemetry.targetEV = g_lastTargetEV;
			g_tonemapTelemetry.adaptedEV = g_adaptedEV;
			g_tonemapTelemetry.appliedExposure = appliedExposure;
			g_tonemapTelemetry.tonemapMode = tmSettings.tonemapMode;
			g_tonemapTelemetry.autoExposure = tmSettings.autoExposure;
			g_tonemapTelemetry.acesCgToSrgb = convertAP1;
			g_tonemapTelemetry.gammaEncoded = applyGamma;
		}

		context->OMSetRenderTargets(1, &target, nullptr);
		context->RSSetViewports(1, &viewport);
		context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		context->OMSetDepthStencilState(nullptr, 0);
		context->RSSetState(g_compositeRaster.get());
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetShader(g_compositeVS.get(), nullptr, 0);
		context->PSSetShader(g_compositePS.get(), nullptr, 0);
		ID3D11Buffer* cbPtr = g_compositeCB.get();
		context->PSSetConstantBuffers(0, 1, &cbPtr);
		context->PSSetShaderResources(0, 1, &source);
		ID3D11ShaderResourceView* localLumaSrv = localExposureActive ? g_localLumaAsrv.get() : nullptr;
		context->PSSetShaderResources(1, 1, &localLumaSrv);
		ID3D11ShaderResourceView* previousSlot2 = nullptr;
		context->PSGetShaderResources(2, 1, &previousSlot2);
		ID3D11ShaderResourceView* skyDepth = depthInjectionReady ? g_ptDepthWrappedSrv.get() : nullptr;
		context->PSSetShaderResources(2, 1, &skyDepth);
		context->Draw(3, 0);
		context->PSSetShaderResources(2, 1, &previousSlot2);
		if (previousSlot2)
			previousSlot2->Release();
		ID3D11ShaderResourceView* nullSources[2] = { nullptr, nullptr };
		context->PSSetShaderResources(0, 2, nullSources);
		context->PSSetConstantBuffers(0, 1, &savedPsCb);
		if (savedPsCb) {
			savedPsCb->Release();
		}
		if (debugTarget <= 0 && g_ptWrapped) {
			ID3D11Resource* releasedResource = g_ptWrapped.get();
			g_on12Device->ReleaseWrappedResources(&releasedResource, 1);
		}

		// The engine's post chain (TAA-style passes, bloom/DOF helpers) reads the previous frame from
		// kMAIN_COPY, and the world pass that normally refreshes it is culled together with the rest of
		// the world. Without this copy the copy target stays frozen at the first path-traced frame and
		// the composite shows it as a snapshot ghost glued to the screen.

		// Screen-space occlusion/shadow masks are produced by the same culled world passes, so they hold
		// the first frame's content while the engine still multiplies them into the final image (a
		// frozen "shadow negative" glued to the screen). White means "no occlusion / fully lit".
		const FLOAT neutralWhite[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		const FLOAT neutralBlack[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const RE::RENDER_TARGETS::RENDER_TARGET neutralTargets[] = {
			RE::RENDER_TARGETS::kSAO,
			RE::RENDER_TARGETS::kSAO_DOWNSCALED,
			RE::RENDER_TARGETS::kSAO_CAMERAZ,
			RE::RENDER_TARGETS::kSAO_CAMERAZ_MIP_LEVEL_0,
			RE::RENDER_TARGETS::kSHADOW_MASK,
			RE::RENDER_TARGETS::kUNDERWATER_MASK,
			RE::RENDER_TARGETS::kGETHIT_BUFFER,
			RE::RENDER_TARGETS::kIMAGESPACE_VOLUMETRIC_LIGHTING,
			RE::RENDER_TARGETS::kHDR_BLOOM,
			RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA,
		};
		for (const auto neutralTarget : neutralTargets) {
				if (neutralTarget == RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA) {
					continue;
				}
				auto& renderTarget = renderTargets[neutralTarget];
				if (renderTarget.RTV) {
					const FLOAT* neutralValue = (neutralTarget == RE::RENDER_TARGETS::kSAO ||
						neutralTarget == RE::RENDER_TARGETS::kSAO_DOWNSCALED ||
						neutralTarget == RE::RENDER_TARGETS::kSAO_CAMERAZ ||
						neutralTarget == RE::RENDER_TARGETS::kSAO_CAMERAZ_MIP_LEVEL_0 ||
						neutralTarget == RE::RENDER_TARGETS::kSHADOW_MASK)
						? neutralWhite
						: neutralBlack;
					context->ClearRenderTargetView(
						reinterpret_cast<ID3D11RenderTargetView*>(renderTarget.RTV), neutralValue);
				}
				}

		// Clear the engine's depth buffers to the far plane after the PT injection: post-processing passes
		// that run after BlendedDecals still read them, and with the world culled they keep the last frame
		// the engine actually rendered, so any pass reconstructing geometry from depth painted a stale room
		// silhouette over the path-traced image (visible while standing still, gone once you move).
		if (savedDsv) {
			context->ClearDepthStencilView(savedDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
		}
		auto& depthStencils = renderer->GetDepthStencilData().depthStencils;
		const RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL neutralDepthTargets[] = {
			RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN,
			RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY,
			RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY,
		};
		for (const auto neutralDepthTarget : neutralDepthTargets) {
			auto& depthStencil = depthStencils[neutralDepthTarget];
			if (depthStencil.views[0]) {
				context->ClearDepthStencilView(
					reinterpret_cast<ID3D11DepthStencilView*>(depthStencil.views[0]),
					D3D11_CLEAR_DEPTH, 1.0f, 0);
			}
		}

		// With particles enabled, put the path-traced clip-space depth into the engine's kMAIN depth buffer
		// (and its copies) so flames and effects are occluded by walls and props instead of bleeding
		// through them. The engine draws particles after this hook, with a normal depth test.
		if (!DeveloperSettings::Get().cullParticles && debugTarget <= 0) {
			auto& mainDepth = depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
			auto* mainDsv = reinterpret_cast<ID3D11DepthStencilView*>(mainDepth.views[0]);
			{
				// Diagnostic: confirm what the depth injection actually sees each frame (once).
				static bool s_depthLog = false;
				if (!s_depthLog) {
					s_depthLog = true;
					logger::info(
						"[Host] PTDepth: depth12={} mainDsv={} savedDsv={} viewport={}x{} wrapped={}",
						(void*)ptDepth12, (void*)mainDsv, (void*)savedDsv,
						viewport.Width, viewport.Height,
						(bool)(g_ptDepthWrapped && g_ptDepthWrappedSrv));
				}
			}
			if (depthInjectionReady && mainDsv) {
				context->OMSetRenderTargets(0, nullptr, mainDsv);
				context->RSSetViewports(1, &viewport);
				context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
				context->OMSetDepthStencilState(g_depthWriteState.get(), 0);
				context->RSSetState(g_compositeRaster.get());
				context->IASetInputLayout(nullptr);
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				context->VSSetShader(g_compositeVS.get(), nullptr, 0);
				context->PSSetShader(g_depthPS.get(), nullptr, 0);
				ID3D11ShaderResourceView* depthSource = g_ptDepthWrappedSrv.get();
				context->PSSetShaderResources(0, 1, &depthSource);
				context->Draw(3, 0);

				if (savedDsv && savedDsv != mainDsv) {
					context->OMSetRenderTargets(0, nullptr, savedDsv);
					context->Draw(3, 0);
				}

				ID3D11ShaderResourceView* nullDepthSrv = nullptr;
				context->PSSetShaderResources(0, 1, &nullDepthSrv);

				// kMAIN_COPY and kPOST_ZPREPASS_COPY stay cleared to 1.0f: only kMAIN needs the path-traced
				// depth (particle occlusion). Copying it into the spare buffers let hidden post passes
				// rebuild blotchy screen-space ambient occlusion over the path-traced image.
			}
		}

		// [remake] The depth wrap was acquired once before the luma pass; release it once here, after
		// both the metering read and the particle depth injection are done.
		if (depthInjectionReady && g_ptDepthWrapped) {
			ID3D11Resource* wrappedDepthResource = g_ptDepthWrapped.get();
			g_on12Device->ReleaseWrappedResources(&wrappedDepthResource, 1);
		}

		auto& mainCopy = renderTargets[RE::RENDER_TARGETS::kMAIN_COPY];
		if (mainCopy.texture) {
			context->CopyResource(reinterpret_cast<ID3D11Resource*>(mainCopy.texture),
				reinterpret_cast<ID3D11Resource*>(main.texture));
		}

		context->Flush();

		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, savedDsv);
		context->OMSetBlendState(savedBlend, savedBlendFactor, savedSampleMask);
		context->OMSetDepthStencilState(savedDepth, savedStencilRef);
		context->RSSetState(savedRaster);
		context->RSSetViewports(1, &savedViewport);
		for (auto*& saved : savedRtvs) {
			if (saved) {
				saved->Release();
				saved = nullptr;
			}
		}
		if (savedDsv) {
			savedDsv->Release();
		}
		if (savedBlend) {
			savedBlend->Release();
		}
		if (savedDepth) {
			savedDepth->Release();
		}
		if (savedRaster) {
			savedRaster->Release();
		}

		static bool logged = false;
		if (!logged) {
			logged = true;
			logger::info("[Host] D3D11On12: path-traced frame composited into kMAIN ({}x{})",
				mainDesc.Width, mainDesc.Height);
		}
	}

	void FlushD3D11()
	{
		if (g_active.load(std::memory_order_acquire) && g_d3d11Context) {
			g_d3d11Context->Flush();
		}
	}

	void Shutdown()
	{
		Host::Bootstrap::StopShaderWarmup();
		g_active = false;
		g_compositeReady = false;
		g_compositeCB = nullptr;
		g_lumaCB = nullptr;
		g_lumaPS = nullptr;
		g_lumaRtv = nullptr;
		g_lumaRT = nullptr;
		// [remake] local exposure resources
		g_localDownsamplePS = nullptr;
		g_bilateralHPS = nullptr;
		g_bilateralVPS = nullptr;
		g_localLumaAsrv = nullptr;
		g_localLumaBsrv = nullptr;
		g_localLumaArtv = nullptr;
		g_localLumaBrtv = nullptr;
		g_localLumaA = nullptr;
		g_localLumaB = nullptr;
		g_localWidth = 0;
		g_localHeight = 0;
		for (auto& s : g_lumaStaging) {
			s = nullptr;
		}
		g_ptDepthWrappedSrv = nullptr;
		g_ptDepthWrapped = nullptr;
		g_ptDepthWrappedSource = nullptr;
		g_ptWrappedSrv = nullptr;
		g_ptWrapped = nullptr;
		g_ptWrappedSource = nullptr;
		g_compositeVS = nullptr;
		g_compositePS = nullptr;
		g_depthPS = nullptr;
		g_compositeRaster = nullptr;
		g_depthWriteState = nullptr;
		ShutdownCopyInfrastructure();
		g_on12Device2 = nullptr;
		g_on12Device = nullptr;
		g_d3d11Context = nullptr;
		g_d3d11Device = nullptr;
	}
}
