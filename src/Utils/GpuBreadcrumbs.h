#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <d3d12.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <nvrhi/nvrhi.h>

// [remake] Hardware GPU progress tracker. Every tracked scope writes a marker id into a small
// persistently mapped READBACK buffer through ID3D12GraphicsCommandList2::WriteBufferImmediate.
// After a device hang the CPU can read slot [0] to learn the last pass the GPU actually reached,
// independent of DRED auto-breadcrumb contexts (which can be empty for CERT's command list).
namespace GpuBreadcrumbs
{
	// slot 0/1 = last marker + frame, slots 2.. = rolling history (raw, frame) pairs.
	static constexpr uint32_t kRingSlots = 30;
	// [remake] Fixed buffer layout: 2 header words + 2 words per ring slot. The old buffer size
	// (kRingSlots * 2 words) was 2 words short, so the last ring slot wrote indices 60/61 out of bounds.
	static constexpr uint32_t kHeaderWords = 2;
	static constexpr uint32_t kRingWords = kRingSlots * 2u;
	static constexpr uint32_t kTotalWords = kHeaderWords + kRingWords;
	static_assert(kTotalWords == 62u, "GpuBreadcrumbs buffer layout changed");

	struct State
	{
		std::mutex mutex;
		ID3D12Resource* readback = nullptr;
		volatile uint32_t* mapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpuVA = 0;
		uint32_t nextId = 1;
		std::atomic<uint32_t> ring{ 0 };
		std::unordered_map<std::string, uint32_t> ids;
		std::vector<std::pair<uint32_t, std::string>> names;
	};

	inline State& GetState()
	{
		static State s;
		return s;
	}

	inline std::atomic<uint64_t>& FrameCounter()
	{
		static std::atomic<uint64_t> frame{ 0 };
		return frame;
	}

	inline void SetFrame(uint64_t a_frame)
	{
		FrameCounter().store(a_frame, std::memory_order_relaxed);
	}

	inline uint32_t IdForName(const char* a_name)
	{
		if (!a_name || !*a_name)
			return 0;
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		auto it = s.ids.find(a_name);
		if (it != s.ids.end())
			return it->second;
		if (s.nextId >= 63)
			return 0;
		const uint32_t id = s.nextId++;
		s.ids.emplace(a_name, id);
		s.names.emplace_back(id, a_name);
		return id;
	}

	inline const char* NameForId(uint32_t a_id)
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		for (const auto& [id, name] : s.names) {
			if (id == a_id)
				return name.c_str();
		}
		return "<unknown>";
	}

	inline void EnsureInitialized(ID3D12GraphicsCommandList* a_native)
	{
		auto& s = GetState();
		if (s.mapped)
			return;
		std::scoped_lock lock(s.mutex);
		if (s.mapped)
			return;
		ID3D12Device* device = nullptr;
		if (FAILED(a_native->GetDevice(IID_PPV_ARGS(&device))) || !device)
			return;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = GpuBreadcrumbs::kTotalWords * sizeof(uint32_t);
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ID3D12Resource* resource = nullptr;
		const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource));
		device->Release();
		if (FAILED(hr) || !resource)
			return;
		void* mapped = nullptr;
		if (FAILED(resource->Map(0, nullptr, &mapped)) || !mapped) {
			resource->Release();
			return;
		}
		s.readback = resource;
		s.gpuVA = resource->GetGPUVirtualAddress();
		s.mapped = static_cast<volatile uint32_t*>(mapped);
		for (uint32_t i = 0; i < GpuBreadcrumbs::kTotalWords; ++i)
			s.mapped[i] = 0;
	}

	// Writes value = (id << 1) | isEnd into slot [0] and the frame index into slot [1].
	inline void WriteGpuBreadcrumb(nvrhi::ICommandList* a_commandList, uint32_t a_id, bool a_isEnd)
	{
		if (!a_commandList || a_id == 0)
			return;
		auto* native = static_cast<ID3D12GraphicsCommandList*>(
			a_commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
		if (!native)
			return;
		EnsureInitialized(native);
		auto& s = GetState();
		if (!s.mapped)
			return;
		ID3D12GraphicsCommandList2* list2 = nullptr;
		if (FAILED(native->QueryInterface(IID_PPV_ARGS(&list2))) || !list2)
			return;

		const uint32_t frame = static_cast<uint32_t>(FrameCounter().load(std::memory_order_relaxed));
		const uint32_t raw = (a_id << 1) | (a_isEnd ? 1u : 0u);
		const uint32_t k = s.ring.fetch_add(1, std::memory_order_relaxed);
		const uint32_t ringSlot = kHeaderWords + 2u * (k % kRingSlots);
		static_assert(kHeaderWords + 2u * (kRingSlots - 1u) + 1u == kTotalWords - 1u, "ring slot must fit the buffer");
		if (ringSlot + 1u >= kTotalWords)
			return; // [remake] unreachable by the static_assert above; hard guard against OOB writes

		D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[4];
		params[0].Dest = s.gpuVA;
		params[0].Value = raw;
		params[1].Dest = s.gpuVA + sizeof(uint32_t);
		params[1].Value = frame;
		params[2].Dest = s.gpuVA + ringSlot * sizeof(uint32_t);
		params[2].Value = raw;
		params[3].Dest = s.gpuVA + (ringSlot + 1u) * sizeof(uint32_t);
		params[3].Value = frame;

		D3D12_WRITEBUFFERIMMEDIATE_MODE modes[4];
		modes[0] = a_isEnd ? D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT : D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN;
		modes[1] = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
		modes[2] = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
		modes[3] = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;

		list2->WriteBufferImmediate(4, params, modes);
		list2->Release();
	}

	inline std::vector<std::pair<nvrhi::ICommandList*, uint32_t>>& MarkerStack()
	{
		thread_local std::vector<std::pair<nvrhi::ICommandList*, uint32_t>> stack;
		return stack;
	}

	inline void Begin(nvrhi::ICommandList* a_commandList, const char* a_name)
	{
		const uint32_t id = IdForName(a_name);
		if (!id)
			return;
		WriteGpuBreadcrumb(a_commandList, id, false);
		MarkerStack().emplace_back(a_commandList, id);
	}

	inline void End(nvrhi::ICommandList* a_commandList)
	{
		auto& stack = MarkerStack();
		for (size_t i = stack.size(); i-- > 0;) {
			if (stack[i].first == a_commandList) {
				const uint32_t id = stack[i].second;
				stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(i));
				WriteGpuBreadcrumb(a_commandList, id, true);
				return;
			}
		}
	}

	struct MarkerStatus
	{
		uint32_t raw = 0;
		uint32_t id = 0;
		bool isEnd = false;
		uint32_t frame = 0;
		const char* name = "<none>";
	};

	// [remake] Chronological tail of the marker ring: the last entries show exactly which pass
	// the GPU entered and never left (a single-slot marker cannot tell a stale open marker from
	// the real hang).
	inline void ReadRing(std::vector<MarkerStatus>& out, uint32_t maxCount = kRingSlots)
	{
		auto& s = GetState();
		out.clear();
		if (!s.mapped)
			return;
		maxCount = maxCount < kRingSlots ? maxCount : kRingSlots;
		const uint32_t head = s.ring.load(std::memory_order_relaxed);
		const uint32_t count = head < maxCount ? head : maxCount;
		for (uint32_t i = 0; i < count; ++i) {
			const uint32_t k = head - count + i;
			const uint32_t slot = kHeaderWords + 2u * (k % kRingSlots);
			if (slot + 1u >= kTotalWords)
				continue;
			MarkerStatus st{};
			st.raw = s.mapped[slot];
			st.frame = s.mapped[slot + 1u];
			st.id = st.raw >> 1;
			st.isEnd = (st.raw & 1u) != 0;
			st.name = st.id ? NameForId(st.id) : "<none>";
			out.push_back(st);
		}
	}

	inline MarkerStatus ReadLast()
	{
		auto& s = GetState();
		MarkerStatus out{};
		if (s.mapped) {
			out.raw = s.mapped[0];
			out.frame = s.mapped[kHeaderWords > 1u ? 1u : 0u];
			out.id = out.raw >> 1;
			out.isEnd = (out.raw & 1u) != 0;
			if (out.id)
				out.name = NameForId(out.id);
		}
		return out;
	}
}
