#include "Core/Mesh/Mesh.h"
#include "Core/ClusterManager.h"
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

	if (m_IsReady && !m_OmmResource && ClusterManager::GetSingleton()->IsSupported()) {
		m_Properties.Update(m_BSTriShape, m_Flags.all(Flags::Eyes));
		const uint8_t* vData = Util::Adapter::GetVertexData(rendererData);
		const uint16_t* iData = Util::Adapter::GetIndexData(rendererData);
		// [remake][RTXMG] LOD landscape must stay on the regular BLAS: its vertices are lowered on the
		// GPU by LandLODOccluder after CLAS is queued from raw CPU data, so a cluster BLAS of Land
		// pierces the terrain blocks above it. Excluded until Stage G6.
		const auto* matData = m_Material ? m_Material->GetData() : nullptr;
		const bool isLandLOD = (matData && matData->Feature == 18u) || (m_Name == "Land") ||
			(Util::Adapter::GetIntegersExtraData(bsTriShape, Constants::ExtraData::LandLOD) != nullptr);
		// [remake][G3.1] Animated trees build their own live vertex buffer in TreeAnimMesh, so a static
		// CLAS queued here would only waste CPU/VRAM on geometry the ray tracer never reads.
		const bool isTreeAnim = Util::Adapter::IsTreeAnim(geometryData.shaderProperty, effectiveDesc);
		const bool isOpaque = !m_Properties.IsAlpha();
		if (vData && iData && isOpaque && !isLandLOD && !isTreeAnim) {
			const uint32_t posOffset = effectiveDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
			ClusterManager::GetSingleton()->QueueStaticMesh(
				GetMeshIndex(),
				vData,
				triShapeData.vertexCount,
				vertexStride,
				vertexFormat,
				posOffset,
				iData,
				triShapeData.triangleCount,
				isOpaque);
		}
	}
}
