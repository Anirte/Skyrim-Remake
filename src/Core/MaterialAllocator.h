#pragma once

#include "Core/DirtyRangeTracker.h"

// Fixed-capacity allocator for the material buffer. Materials are placed in the smallest size class
// that fits, and a freed block goes back to its own class.
class MaterialAllocator : public DirtyRangeTracker
{
public:
	using OffsetType = DirtyRangeTracker::OffsetType;
	static constexpr OffsetType INVALID_OFFSET = UINT64_MAX;

	struct Allocation
	{
		OffsetType offset = INVALID_OFFSET;
		size_t size = 0;
	};

	MaterialAllocator(size_t maxMaterialSize, size_t capacityBytes)
		: DirtyRangeTracker(maxMaterialSize, capacityBytes / maxMaterialSize)
	{
		m_Classes[0].size = 48;
		m_Classes[1].size = 72;
		m_Classes[2].size = maxMaterialSize;
	}

	Allocation Allocate(size_t size)
	{
		std::scoped_lock lock(m_Mutex);

		SizeClass* fit = nullptr;
		for (auto& sizeClass : m_Classes) {
			if (sizeClass.size >= size && (!fit || sizeClass.size < fit->size))
				fit = &sizeClass;
		}

		if (fit) {
			if (!fit->freeOffsets.empty())
				return TakeFreeBlock(*fit);

			if (m_NextOffset + fit->size <= m_Size) {
				const OffsetType offset = m_NextOffset;
				m_NextOffset += fit->size;
				fit->allocated++;
				return { offset, fit->size };
			}

			// The unused space ran out, a free block from a larger class still fits.
			for (auto& sizeClass : m_Classes) {
				if (sizeClass.size > fit->size && !sizeClass.freeOffsets.empty())
					return TakeFreeBlock(sizeClass);
			}
		}

		if (!m_CapacityReported) {
			logger::error("MaterialAllocator::Allocate - Capacity exhausted ({} bytes) allocating {} bytes. Allocated blocks: {} x {}, {} x {}, {} x {}",
				m_Size, size,
				m_Classes[0].allocated, m_Classes[0].size,
				m_Classes[1].allocated, m_Classes[1].size,
				m_Classes[2].allocated, m_Classes[2].size);
			m_CapacityReported = true;
		}

		return {};
	}

	// [remake] Deferred slot reuse: a released block stays reserved for kDeferredFrames frames
	// so a GPU frame still in flight cannot observe the new material written over the old one
	// (mirrors BLASManager/ClusterManager deferred releases; ProcessPendingReleases drains it).
	static constexpr uint64_t kDeferredFrames = 4;

	void Release(OffsetType offset, size_t size)
	{
		std::scoped_lock lock(m_Mutex);

		for (auto& sizeClass : m_Classes) {
			if (sizeClass.size == size) {
				m_PendingFree.push_back({ offset, size, m_FrameIndex });
				sizeClass.allocated--;
				return;
			}
		}

		logger::critical("MaterialAllocator::Release - No size class for {} bytes at offset {}", size, offset);
	}

	// [remake] Called once per frame (SceneGraph::ProcessPendingMeshDestroys): returns slots
	// whose deferred lifetime (>= kDeferredFrames frames) has elapsed to their size class.
	void ProcessPendingReleases(uint64_t currentFrame)
	{
		std::scoped_lock lock(m_Mutex);

		m_FrameIndex = currentFrame;
		for (size_t i = 0; i < m_PendingFree.size();) {
			const PendingFree& pending = m_PendingFree[i];
			if (currentFrame >= pending.frameIndex && currentFrame - pending.frameIndex >= kDeferredFrames) {
				for (auto& sizeClass : m_Classes) {
					if (sizeClass.size == pending.size) {
						sizeClass.freeOffsets.push_back(pending.offset);
						break;
					}
				}
				m_PendingFree.erase(m_PendingFree.begin() + static_cast<long long>(i));
			} else {
				++i;
			}
		}
	}

private:
	struct SizeClass
	{
		size_t size = 0;
		size_t allocated = 0;
		eastl::vector<OffsetType> freeOffsets;
	};

	static Allocation TakeFreeBlock(SizeClass& sizeClass)
	{
		const OffsetType offset = sizeClass.freeOffsets.back();
		sizeClass.freeOffsets.pop_back();
		sizeClass.allocated++;
		return { offset, sizeClass.size };
	}

	// [remake] Deferred frees: offset/size held back from Allocate() for kDeferredFrames frames.
	struct PendingFree
	{
		OffsetType offset = INVALID_OFFSET;
		size_t size = 0;
		uint64_t frameIndex = 0;
	};

	SizeClass m_Classes[3];
	OffsetType m_NextOffset = 0;
	bool m_CapacityReported = false;
	eastl::vector<PendingFree> m_PendingFree; // [remake] guarded by m_Mutex (DirtyRangeTracker)
	uint64_t m_FrameIndex = 0; // [remake] last frame seen via ProcessPendingReleases (guarded by m_Mutex)
};
