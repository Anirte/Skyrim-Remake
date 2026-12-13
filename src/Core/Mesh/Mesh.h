#pragma once

#include "Core/Mesh/BaseMesh.h"

class Mesh : public BaseMesh
{
	BufferDescriptor m_IndexBuffer;
protected:
	BufferDescriptor m_VertexBuffer;
public:
	Mesh(RE::BSTriShape* bsTriShape, nvrhi::ICommandList* commandList);

	uint16_t GetIndexID([[maybe_unused]] size_t geometryIndex) const override { return static_cast<uint16_t>(m_IndexBuffer.m_Descriptor.Get()); }

	uint16_t GetVertexID() const override { return static_cast<uint16_t>(m_VertexBuffer.m_Descriptor.Get()); }

	// [remake] Rest-pose vertex buffer the GPU OMM baker samples Texcoord0 from.
	bool GetRestVertexBuffer(nvrhi::IBuffer*& outBuffer, uint64_t& outOffset) const override
	{
		outBuffer = m_VertexBuffer.m_Buffer;
		outOffset = m_VertexBuffer.m_Offset;
		return m_VertexBuffer.m_Buffer != nullptr;
	}
};
