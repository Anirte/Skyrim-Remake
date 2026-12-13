#include "Core/Mesh/Mesh.h"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Util.h"
#include "Types/RE/RE.h"

Mesh::Mesh(RE::BSTriShape* bsTriShape, nvrhi::ICommandList* commandList)
{
	m_Name = MakeDebugName(bsTriShape);
	m_BSTriShape = bsTriShape;
	m_Type = Type::Default;

	const auto& geometryData = Util::Adapter::GetGeometryRuntimeData(bsTriShape);

	auto* rendererData = geometryData.rendererData;
	if (!rendererData) {
		logger::warn("Mesh::Mesh - No renderer data for {}", m_Name);
		return;
	}

	const auto& triShapeData = Util::Adapter::GetTrishapeRuntimeData(bsTriShape);

	if (!ValidateCounts(triShapeData.triangleCount, triShapeData.vertexCount))
		return;

	// [remake] fall back to BSGeometry::vertexDesc if rendererData->vertexDesc lacks vertex flags
	const auto effectiveDesc = (rendererData->vertexDesc.GetFlags() != 0) ?
		rendererData->vertexDesc :
		geometryData.vertexDesc;
	const auto strideDesc = (Util::Geometry::GetStoredVertexSize(effectiveDesc) != 0) ?
		effectiveDesc :
		rendererData->vertexDesc;

	m_VertexDesc = effectiveDesc;

	m_IndexBuffer = CreateIndexBuffer(rendererData);
	if (!m_IndexBuffer.m_Buffer)
		return;

	m_VertexBuffer = CreateVertexBuffer(rendererData);
	if (!m_VertexBuffer.m_Buffer)
		return;

	if (!AllocateMeshIndex())
		return;

	const uint32_t indexCount = static_cast<uint32_t>(triShapeData.triangleCount) * 3;
	// [remake] stride follows the effective desc (with the non-zero-stride guard above)
	const uint16_t vertexStride = Util::Geometry::GetStoredVertexSize(strideDesc);
	// [remake] position format follows the effective desc
	const nvrhi::Format vertexFormat = Util::Geometry::GetVertexPositionFormat(effectiveDesc);

	const auto geometryIndex = AllocateGeometryIndex();
	if (geometryIndex == UINT16_MAX)
		return;

	m_GeometryEntries.push_back({ MakeGeometryDesc(m_IndexBuffer.m_Buffer, m_IndexBuffer.m_Offset, indexCount, m_VertexBuffer.m_Buffer, m_VertexBuffer.m_Offset, vertexStride, triShapeData.vertexCount, GetMeshIndex(), vertexFormat), geometryIndex });

	// [remake] the GPU OMM bake reads the material's alpha texture, so build it first.
	CreateMaterial();

	SetupOpacityMicromap(commandList);
	m_IsReady = m_Material != nullptr;
}
