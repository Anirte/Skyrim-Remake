#ifndef CLUSTERDAG_HLSL
#define CLUSTERDAG_HLSL

#include "../Interop.h"

// [remake] Cluster DAG contracts shared by CPU scene extraction and future GPU culling passes.
INTEROP_DATA_STRUCT(MeshletClusterHeader, 16)
{
	float4 BoundingSphere;
	float4 NormalCone;
	uint VertexOffset;
	uint IndexOffset;
	uint VertexCount;
	uint TriangleCount;
	float ScreenError;
	uint MaterialOffset;
	uint ResidencyFlags;
	uint Pad0;
};
#ifdef __cplusplus
static_assert(sizeof(MeshletClusterHeaderData) == 64, "MeshletClusterHeaderData size mismatch");
#endif

INTEROP_DATA_STRUCT(DAGNode, 16)
{
	float4 BoundingSphere;
	float MaxChildError;
	float ParentError;
	uint FirstCluster;
	uint ClusterCount;
	uint FirstChild;
	uint ChildCount;
	uint VoxelShortcutOffset;
	uint HLODProxyOffset;
};
#ifdef __cplusplus
static_assert(sizeof(DAGNodeData) == 48, "DAGNodeData size mismatch");
#endif

INTEROP_DATA_STRUCT(HeightfieldClipmapParams, 16)
{
	float4 CascadeOriginStep[2];
	float4 HeightBounds[2];
};
#ifdef __cplusplus
static_assert(sizeof(HeightfieldClipmapParamsData) == 64, "HeightfieldClipmapParamsData size mismatch");
#endif

#endif // CLUSTERDAG_HLSL
