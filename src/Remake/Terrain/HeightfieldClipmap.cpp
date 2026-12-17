#include "Remake/Terrain/HeightfieldClipmap.h"

#include "Renderer.h"
#include "Types/RE/RE.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace
{
	constexpr float kLandCellSize = 4096.0f;
	constexpr float kLandQuadrantSize = 2048.0f;
	constexpr float kLandVertexStep = 128.0f;
	constexpr uint32_t kLandGridSize = 17;

	struct CellHeightData
	{
		const RE::TESObjectLAND::LoadedLandData* Data = nullptr;
		float OriginX = 0.0f;
		float OriginY = 0.0f;
		float OriginZ = 0.0f;
	};

	uint64_t MakeCellKey(int32_t a_x, int32_t a_y)
	{
		return (static_cast<uint64_t>(static_cast<uint16_t>(a_x)) << 16) |
			static_cast<uint16_t>(a_y);
	}

	float SampleLandData(const CellHeightData& a_cell, float a_worldX, float a_worldY)
	{
		if (!a_cell.Data)
			return HeightfieldClipmap::kInvalidHeight;

		float localX = a_worldX - a_cell.OriginX;
		float localY = a_worldY - a_cell.OriginY;
		localX = std::clamp(localX, 0.0f, kLandCellSize);
		localY = std::clamp(localY, 0.0f, kLandCellSize);

		// [remake] LoadedLandData quadrants are BL, BR, TL, TR; each is a 17 x 17 vertex grid.
		// [remake] heights are terrain-local Z floats. The midpoint of heightExtents is the
		// [remake] cell base height; add it to recover absolute world-space Z.
		const uint32_t quadrantX = localX >= kLandQuadrantSize ? 1u : 0u;
		const uint32_t quadrantY = localY >= kLandQuadrantSize ? 1u : 0u;
		const uint32_t quadrant = quadrantY * 2u + quadrantX;
		const float quadrantXPos = localX - static_cast<float>(quadrantX) * kLandQuadrantSize;
		const float quadrantYPos = localY - static_cast<float>(quadrantY) * kLandQuadrantSize;
		const float gridXPos = std::clamp(quadrantXPos / kLandVertexStep, 0.0f, 16.0f);
		const float gridYPos = std::clamp(quadrantYPos / kLandVertexStep, 0.0f, 16.0f);
		const uint32_t x0 = std::min<uint32_t>(static_cast<uint32_t>(gridXPos), 16u);
		const uint32_t y0 = std::min<uint32_t>(static_cast<uint32_t>(gridYPos), 16u);
		const uint32_t x1 = std::min(x0 + 1u, 16u);
		const uint32_t y1 = std::min(y0 + 1u, 16u);
		const float tx = gridXPos - static_cast<float>(x0);
		const float ty = gridYPos - static_cast<float>(y0);
		const auto& heights = a_cell.Data->heights[quadrant];
		const float h00 = heights[y0 * kLandGridSize + x0];
		const float h10 = heights[y0 * kLandGridSize + x1];
		const float h01 = heights[y1 * kLandGridSize + x0];
		const float h11 = heights[y1 * kLandGridSize + x1];
		const float h0 = h00 + (h10 - h00) * tx;
		const float h1 = h01 + (h11 - h01) * tx;
		return a_cell.OriginZ + h0 + (h1 - h0) * ty;
	}

	float SampleCascade(const std::array<float, HeightfieldClipmap::kCellCount>& a_data,
		float a_originX, float a_originY, float a_step, float a_worldX, float a_worldY)
	{
		const float gx = (a_worldX - a_originX) / a_step;
		const float gy = (a_worldY - a_originY) / a_step;
		if (gx < 0.0f || gy < 0.0f || gx > 127.0f || gy > 127.0f)
			return HeightfieldClipmap::kInvalidHeight;
		const uint32_t x0 = std::min<uint32_t>(static_cast<uint32_t>(gx), 127u);
		const uint32_t y0 = std::min<uint32_t>(static_cast<uint32_t>(gy), 127u);
		const uint32_t x1 = std::min(x0 + 1u, 127u);
		const uint32_t y1 = std::min(y0 + 1u, 127u);
		const float tx = gx - static_cast<float>(x0);
		const float ty = gy - static_cast<float>(y0);
		const float h00 = a_data[y0 * HeightfieldClipmap::kGridSize + x0];
		const float h10 = a_data[y0 * HeightfieldClipmap::kGridSize + x1];
		const float h01 = a_data[y1 * HeightfieldClipmap::kGridSize + x0];
		const float h11 = a_data[y1 * HeightfieldClipmap::kGridSize + x1];
		const float h0 = h00 + (h10 - h00) * tx;
		const float h1 = h01 + (h11 - h01) * tx;
		return h0 + (h1 - h0) * ty;
	}
}

HeightfieldClipmap* HeightfieldClipmap::GetSingleton()
{
	static HeightfieldClipmap instance;
	return &instance;
}

void HeightfieldClipmap::Update(nvrhi::ICommandList* a_commandList, const float3& a_eye)
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* tes = RE::TES::GetSingleton();
	if (!a_commandList || !player || !tes)
		return;
	++m_FrameIndex;
	if (!std::isfinite(a_eye.x) || !std::isfinite(a_eye.y) || !std::isfinite(a_eye.z) ||
		(std::abs(a_eye.x) < 1.0f && std::abs(a_eye.y) < 1.0f && std::abs(a_eye.z) < 1.0f))
		return;

	auto* playerCell = player->GetParentCell();
	auto* playerCoordinates = playerCell ? playerCell->GetCoordinates() : nullptr;
	const int32_t playerCellX = playerCoordinates ? playerCoordinates->cellX : std::numeric_limits<int32_t>::min();
	const int32_t playerCellY = playerCoordinates ? playerCoordinates->cellY : std::numeric_limits<int32_t>::min();
	std::array<int64_t, kCascadeCount> centerX{};
	std::array<int64_t, kCascadeCount> centerY{};
	for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade) {
		centerX[cascade] = static_cast<int64_t>(std::floor(static_cast<double>(a_eye.x) / kSteps[cascade]));
		centerY[cascade] = static_cast<int64_t>(std::floor(static_cast<double>(a_eye.y) / kSteps[cascade]));
	}

	const bool cellChanged = !m_HasLastCell || m_LastCell != playerCell ||
		m_LastCellX != playerCellX || m_LastCellY != playerCellY;
	bool centerChanged = false;
	if (m_Initialized) {
		for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade) {
			if (std::abs(centerX[cascade] - m_LastCenterX[cascade]) > 2 ||
				std::abs(centerY[cascade] - m_LastCenterY[cascade]) > 2) {
				centerChanged = true;
				break;
			}
		}
	}
	if (m_Initialized && !cellChanged && !centerChanged) {
		const bool cellCountCheckDue = m_FrameIndex - m_LastCellCountCheckFrame >= 60;
		if (!cellCountCheckDue && !m_HasInvalidCascade0)
			return;
		m_LastCellCountCheckFrame = m_FrameIndex;
	}

	auto* device = Renderer::GetSingleton()->GetDevice();
	if (!device)
		return;
	if (!m_Initialized) {
		for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade) {
			m_CascadeBuffer[cascade] = Util::CreateStructuredBuffer<float>(
				device, kCellCount, cascade == 0 ? "Heightfield Clipmap 0" : "Heightfield Clipmap 1");
			if (!m_CascadeBuffer[cascade])
				return;
		}
		m_Initialized = true;
	}

	std::unordered_map<uint64_t, CellHeightData> loadedCells;
	loadedCells.reserve(128);
	auto* grid = tes->gridCells;
	if (grid) {
		for (uint32_t gx = 0; gx < grid->length; ++gx) {
			for (uint32_t gy = 0; gy < grid->length; ++gy) {
				auto* cell = grid->GetCell(gx, gy);
				if (!cell || !cell->IsAttached())
					continue;
				auto* coordinates = cell->GetCoordinates();
				if (!coordinates || !coordinates->worldX || !coordinates->worldY)
					continue;
				auto* land = cell->GetRuntimeData().cellLand;
				if (!land || !land->loadedData)
					continue;
				loadedCells.emplace(MakeCellKey(coordinates->cellX, coordinates->cellY),
					CellHeightData{ land->loadedData,
						static_cast<float>(coordinates->cellX) * kLandCellSize,
						static_cast<float>(coordinates->cellY) * kLandCellSize,
						(land->loadedData->heightExtents.x + land->loadedData->heightExtents.y) * 0.5f });
			}
		}
	}
	if (m_Initialized && !cellChanged && !centerChanged && loadedCells.size() <= m_LastLoadedCellCount)
		return;
	m_LastLoadedCellCount = loadedCells.size();

	std::array<uint32_t, kCascadeCount> validCounts{};
	std::array<float, kCascadeCount> minHeights{};
	std::array<float, kCascadeCount> maxHeights{};
	for (uint32_t cascade = 0; cascade < kCascadeCount; ++cascade) {
		auto& data = m_CascadeData[cascade];
		data.fill(HeightfieldClipmap::kInvalidHeight);
		minHeights[cascade] = std::numeric_limits<float>::max();
		maxHeights[cascade] = std::numeric_limits<float>::lowest();
		const int64_t originX = centerX[cascade] - static_cast<int64_t>(HeightfieldClipmap::kGridSize / 2);
		const int64_t originY = centerY[cascade] - static_cast<int64_t>(HeightfieldClipmap::kGridSize / 2);
		const float step = kSteps[cascade];
		for (uint32_t y = 0; y < HeightfieldClipmap::kGridSize; ++y) {
			for (uint32_t x = 0; x < HeightfieldClipmap::kGridSize; ++x) {
				const float worldX = static_cast<float>(originX + static_cast<int64_t>(x)) * step;
				const float worldY = static_cast<float>(originY + static_cast<int64_t>(y)) * step;
				const auto cellX = static_cast<int32_t>(std::floor(static_cast<double>(worldX) / kLandCellSize));
				const auto cellY = static_cast<int32_t>(std::floor(static_cast<double>(worldY) / kLandCellSize));
				const auto it = loadedCells.find(MakeCellKey(cellX, cellY));
				if (it == loadedCells.end())
					continue;
				const float height = SampleLandData(it->second, worldX, worldY);
				if (!std::isfinite(height) || height <= HeightfieldClipmap::kInvalidHeight * 0.5f)
					continue;
				data[y * HeightfieldClipmap::kGridSize + x] = height;
				++validCounts[cascade];
				minHeights[cascade] = std::min(minHeights[cascade], height);
				maxHeights[cascade] = std::max(maxHeights[cascade], height);
			}
		}

		m_Params.CascadeOriginStep[cascade] = float4(
			static_cast<float>(originX) * step,
			static_cast<float>(originY) * step,
			step,
			static_cast<float>(HeightfieldClipmap::kGridSize));
		if (validCounts[cascade] != 0) {
			m_Params.HeightBounds[cascade] = float4(minHeights[cascade], maxHeights[cascade], 0.0f, 0.0f);
		} else {
			m_Params.HeightBounds[cascade] = float4(0.0f, 0.0f, 0.0f, 0.0f);
			minHeights[cascade] = 0.0f;
			maxHeights[cascade] = 0.0f;
		}
		const uint64_t writeBytes = static_cast<uint64_t>(data.size()) * sizeof(float);
		if (m_CascadeBuffer[cascade]->getDesc().byteSize >= writeBytes)
			a_commandList->writeBuffer(m_CascadeBuffer[cascade], data.data(), writeBytes);
	}

	const float sampleAtPlayer = SampleCascade(m_CascadeData[0],
		m_Params.CascadeOriginStep[0].x, m_Params.CascadeOriginStep[0].y,
		m_Params.CascadeOriginStep[0].z, a_eye.x, a_eye.y);
	const auto playerPosition = player->GetPosition();
	float engineLandZ = HeightfieldClipmap::kInvalidHeight;
	tes->GetLandHeight(playerPosition, engineLandZ);
	logger::info(
		"[HeightfieldClipmap] rebuilt: cells={}, c0Valid={}/{} minZ={:.1f} maxZ={:.1f}, c1Valid={}/{} sampleAtPlayer={:.1f} vs playerZ={:.1f}, engineLandZ={:.1f}, eye=({:.1f},{:.1f}), c0Origin=({:.1f},{:.1f})",
		loadedCells.size(), validCounts[0], HeightfieldClipmap::kCellCount,
		minHeights[0], maxHeights[0], validCounts[1], HeightfieldClipmap::kCellCount,
		sampleAtPlayer, playerPosition.z, engineLandZ, a_eye.x, a_eye.y,
		m_Params.CascadeOriginStep[0].x, m_Params.CascadeOriginStep[0].y);

	m_HasLastCell = true;
	m_LastCell = playerCell;
	m_LastCellX = playerCellX;
	m_LastCellY = playerCellY;
	m_LastCenterX = centerX;
	m_LastCenterY = centerY;
	m_LastCellCountCheckFrame = m_FrameIndex;
	m_HasInvalidCascade0 = validCounts[0] == 0;
}

bool HeightfieldClipmap::IsSphereOccludedByTerrain(const float3& a_eye, const float3& a_center, float a_radius) const
{
	if (!std::isfinite(a_eye.x) || !std::isfinite(a_eye.y) || !std::isfinite(a_eye.z) ||
		!std::isfinite(a_center.x) || !std::isfinite(a_center.y) || !std::isfinite(a_center.z) ||
		!std::isfinite(a_radius) || a_radius < 0.0f)
		return false;

	const float3 target(a_center.x, a_center.y, a_center.z + a_radius);
	static constexpr float kStepsT[6] = { 0.20f, 0.34f, 0.48f, 0.62f, 0.76f, 0.88f };
	for (uint32_t i = 0; i < 6; ++i) {
		const float t = kStepsT[i];
		const float px = a_eye.x + (target.x - a_eye.x) * t;
		const float py = a_eye.y + (target.y - a_eye.y) * t;
		const float pz = a_eye.z + (target.z - a_eye.z) * t;
		float landZ = SampleCascade(m_CascadeData[0],
			m_Params.CascadeOriginStep[0].x, m_Params.CascadeOriginStep[0].y,
			m_Params.CascadeOriginStep[0].z, px, py);
		if (!std::isfinite(landZ) || landZ <= kInvalidHeight * 0.5f) {
			landZ = SampleCascade(m_CascadeData[1],
				m_Params.CascadeOriginStep[1].x, m_Params.CascadeOriginStep[1].y,
				m_Params.CascadeOriginStep[1].z, px, py);
		}
		// [remake] Conservative +140u margin: never cull geometry sitting on a ridge crest.
		if (std::isfinite(landZ) && landZ > kInvalidHeight * 0.5f && landZ > pz + 140.0f)
			return true;
	}
	return false;
}
