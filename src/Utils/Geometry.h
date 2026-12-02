#pragma once

#include "Constants.h"
#include <nvrhi/nvrhi.h>

namespace Util
{
	namespace Geometry
	{
		std::uint16_t GetSkyrimVertexSize(RE::BSGraphics::Vertex::Flags flags);

		uint16_t GetStoredVertexSize(RE::BSGraphics::VertexDesc desc);

		nvrhi::Format GetVertexPositionFormat(RE::BSGraphics::VertexDesc desc);

		// Rest-pose positions (float3 per vertex) copied out of the CPU vertex data. Used to seed
		// prev-position buffers so they start equal to the live geometry.
		void ExtractVertexPositions(const void* a_vertexData, RE::BSGraphics::VertexDesc a_desc, uint32_t a_vertexCount, eastl::vector<float3>& a_out);

		bool IsDismemberSkinInstance(RE::NiObject* skinInstance);

		void GetDismemberPartitionVisibility(RE::NiObject* skinInstance, eastl::vector<bool>& outVisibility);

		bool IsBlocklisted(const char* name);
	}
}