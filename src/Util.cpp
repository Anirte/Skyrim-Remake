#pragma once

#include "Util.h"
#include "Constants.h"
#include "Host/D3D11On12.h"
#include "Renderer.h"

namespace Util
{
	bool IsPlayerFormID(RE::FormID formID)
	{
		return formID == Constants::PLAYER_REFR_FORMID;
	};

	bool IsPlayer(RE::TESForm* form)
	{
		return IsPlayerFormID(form->GetFormID());
	};

	std::string WStringToString(const std::wstring& wideString)
	{
		std::string result;
		std::transform(wideString.begin(), wideString.end(), std::back_inserter(result), [](wchar_t c) {
			return (char)c;
			});
		return result;
	}

	std::wstring StringToWString(const std::string& str)
	{
		if (str.empty())
			return std::wstring();

		int size_needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(),
			(int)str.size(), nullptr, 0);
		std::wstring wstr(size_needed, 0);
		MultiByteToWideChar(CP_UTF8, 0, str.c_str(),
			(int)str.size(), &wstr[0], size_needed);
		return wstr;
	}

	eastl::wstring StringToWString(const eastl::string& str)
	{
		if (str.empty())
			return eastl::wstring();

		int size_needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(),
			(int)str.size(), nullptr, 0);
		eastl::wstring wstr(size_needed, 0);
		MultiByteToWideChar(CP_UTF8, 0, str.c_str(),
			(int)str.size(), &wstr[0], size_needed);
		return wstr;
	}


	int32_t GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth)
	{
		const float basePhaseCount = 8.0f;
		const int32_t jitterPhaseCount = int32_t(basePhaseCount * pow((float(displayWidth) / renderWidth), 2.0f));
		return jitterPhaseCount;
	}

	// Calculate halton number for index and base.
	float Halton(int32_t index, int32_t base)
	{
		float f = 1.0f, result = 0.0f;

		for (int32_t currentIndex = index; currentIndex > 0;) {
			f /= (float)base;
			result = result + f * (float)(currentIndex % base);
			currentIndex = (uint32_t)(floorf((float)(currentIndex) / (float)(base)));
		}

		return result;
	}

	void GetJitterOffset(float* outX, float* outY, int32_t index, int32_t phaseCount)
	{
		const float x = Halton((index % phaseCount) + 1, 2) - 0.5f;
		const float y = Halton((index % phaseCount) + 1, 3) - 0.5f;

		*outX = x;
		*outY = y;
	}

	std::string Format(float3x4 matrix)
	{
		return std::format("{}, {}, {}", matrix.m[0], matrix.m[1], matrix.m[2]);
	}

	std::string Format(float4x4 matrix)
	{
		return std::format("{}, {}, {}, {}", matrix.m[0], matrix.m[1], matrix.m[2], matrix.m[3]);
	}

	static void LogBufferDesc(ID3D11Buffer* d3d11Buffer)
	{
		D3D11_BUFFER_DESC desc;
		d3d11Buffer->GetDesc(&desc);
		logger::info("{} - Buffer Desc - ByteWidth: {}, Usage: {}, BindFlags: 0x{:08X}, CPUAccessFlags: 0x{:08X}, MiscFlags: 0x{:08X}, StructureByteStride: {}", 
			fmt::ptr(d3d11Buffer), desc.ByteWidth, magic_enum::enum_name(desc.Usage), desc.BindFlags, desc.CPUAccessFlags, desc.MiscFlags, desc.StructureByteStride);
	}

	bool OpenSharedD3D12Resource(ID3D11Resource* d3d11Resource, ID3D12Resource** outD3D12Resource, const char* debugName)
	{
		if (!d3d11Resource || !outD3D12Resource) {
			return false;
		}
		*outD3D12Resource = nullptr;

		auto* nativeDevice = Renderer::GetNativeD3D12Device();
		if (!nativeDevice) {
			return false;
		}

		winrt::com_ptr<IDXGIResource1> dxgiResource;
		HRESULT hr = d3d11Resource->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
		if (FAILED(hr)) {
			logger::error("OpenSharedD3D12Resource - QueryInterface IDXGIResource1 failed for {}. HR: 0x{:08X}", debugName, static_cast<uint32_t>(hr));
			return false;
		}

		bool hasNtHandle = false;
		D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		d3d11Resource->GetType(&dim);
		if (Host::D3D11On12::IsActive() && dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
			return Host::D3D11On12::CopyTextureToD3D12(d3d11Resource, outD3D12Resource, debugName);
		}
		if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
			winrt::com_ptr<ID3D11Buffer> buf;
			if (SUCCEEDED(d3d11Resource->QueryInterface(IID_PPV_ARGS(buf.put())))) {
				D3D11_BUFFER_DESC desc{};
				buf->GetDesc(&desc);
				hasNtHandle = (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0;
			}
		} else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
			winrt::com_ptr<ID3D11Texture2D> tex;
			if (SUCCEEDED(d3d11Resource->QueryInterface(IID_PPV_ARGS(tex.put())))) {
				D3D11_TEXTURE2D_DESC desc{};
				tex->GetDesc(&desc);
				hasNtHandle = (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0;
			}
		}

		if (hasNtHandle) {
			HANDLE ntHandle = nullptr;
			hr = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &ntHandle);
			if (SUCCEEDED(hr) && ntHandle) {
				hr = nativeDevice->OpenSharedHandle(ntHandle, IID_PPV_ARGS(outD3D12Resource));
				::CloseHandle(ntHandle);
				if (SUCCEEDED(hr) && *outD3D12Resource) {
					return true;
				}
				logger::error("OpenSharedD3D12Resource - OpenSharedHandle (NT) failed for {}. HR: 0x{:08X}", debugName, static_cast<uint32_t>(hr));
				return false;
			}
			logger::debug("OpenSharedD3D12Resource - CreateSharedHandle failed for {}. HR: 0x{:08X}, trying legacy GetSharedHandle", debugName, static_cast<uint32_t>(hr));
		}

		HANDLE sharedHandle = nullptr;
		hr = dxgiResource->GetSharedHandle(&sharedHandle);
		if (FAILED(hr) || !sharedHandle) {
			logger::error("OpenSharedD3D12Resource - GetSharedHandle failed for {}. HR: 0x{:08X}", debugName, static_cast<uint32_t>(hr));
			return false;
		}

		hr = nativeDevice->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(outD3D12Resource));
		if (FAILED(hr) || !*outD3D12Resource) {
			logger::error("OpenSharedD3D12Resource - OpenSharedHandle failed for {}. HR: 0x{:08X}", debugName, static_cast<uint32_t>(hr));
			return false;
		}

		return true;
	}

	void CreateSharedBuffer(ID3D11Buffer* d3d11Buffer, ID3D12Resource** d3d12Buffer)
	{
		if (d3d12Buffer) {
			*d3d12Buffer = nullptr;
		}
		if (!d3d11Buffer) {
			logger::error("CreateSharedBuffer - D3D11 buffer is nullptr");
			return;
		}

		if (!OpenSharedD3D12Resource(d3d11Buffer, d3d12Buffer, "Buffer")) {
			LogBufferDesc(d3d11Buffer);
		}
	};

#if defined(SKYRIM)
	void CreateSharedBuffer(REX::W32::ID3D11Buffer* d3d11Buffer, ID3D12Resource** d3d12Buffer)
	{		
		CreateSharedBuffer(reinterpret_cast<ID3D11Buffer*>(d3d11Buffer), d3d12Buffer);
	};
#endif
}