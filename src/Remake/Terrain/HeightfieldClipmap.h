#pragma once

#include "Remake/ClusterDAG.hlsli"

#include "nvrhi/nvrhi.h"
#include "Types/RE/RE.h"

#include <array>
#include <cstdint>

// [remake] Two camera-centred heightfield clipmaps sampled from loaded TESObjectLAND data.
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional 16-byte interop alignment.
class alignas(16) HeightfieldClipmap
{
public:
	static constexpr uint32_t kCascadeCount = 2;
	static constexpr uint32_t kGridSize = 128;
	static constexpr uint32_t kCellCount = kGridSize * kGridSize;
	static constexpr float kInvalidHeight = -1.0e6f;
	// [remake] Cascade 1 widened 256 -> 288 u (128 cells x 288 = 36864 u span, >= 18000 u around the player)
	// so Ring 2 (88..228 m) samples valid heights and the terrain occlusion stays inside the grid.
	static constexpr std::array<float, kCascadeCount> kSteps{ 64.0f, 288.0f };

	static HeightfieldClipmap* GetSingleton();

	void Update(nvrhi::ICommandList* a_commandList, const float3& a_eye);

	// [remake] CPU coarse terrain occlusion over the CPU cascade copies (read-only after Update()).
	bool IsSphereOccludedByTerrain(const float3& a_eye, const float3& a_center, float a_radius) const;

	nvrhi::IBuffer* GetCascadeBuffer(uint32_t a_cascade) const
	{
		return a_cascade < kCascadeCount ? m_CascadeBuffer[a_cascade] : nullptr;
	}

	const HeightfieldClipmapParamsData& GetParams() const { return m_Params; }

private:
	bool m_Initialized = false;
	bool m_HasLastCell = false;
	RE::TESObjectCELL* m_LastCell = nullptr;
	int32_t m_LastCellX = 0;
	int32_t m_LastCellY = 0;
	std::array<int64_t, kCascadeCount> m_LastCenterX{};
	std::array<int64_t, kCascadeCount> m_LastCenterY{};
	std::array<std::array<float, kCellCount>, kCascadeCount> m_CascadeData{};
	std::array<nvrhi::BufferHandle, kCascadeCount> m_CascadeBuffer{};
	HeightfieldClipmapParamsData m_Params{};
	uint64_t m_FrameIndex = 0;
	uint64_t m_LastCellCountCheckFrame = 0;
	size_t m_LastLoadedCellCount = 0;
	bool m_HasInvalidCascade0 = false;
};
#pragma warning(pop)
