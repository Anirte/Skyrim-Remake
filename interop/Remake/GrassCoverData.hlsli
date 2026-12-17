#ifndef GRASSCOVERDATA_HLSL
#define GRASSCOVERDATA_HLSL

#include "../Interop.h"

// [remake][grasscover] GPU-spawned grass cover: fixed instance pool around the camera, each instance
// traces one of 16 pre-bent BLAS templates. Instance IDs start at this base so the path tracer can tell
// a spawned tuft from a normal scene instance without an extra lookup table.
#define GRASS_COVER_INSTANCE_ID_BASE 0x800000u
#define GRASS_COVER_MAX_INSTANCES 107520u
#define GRASS_COVER_TEMPLATE_COUNT 6u
#define GRASS_COVER_MESH_TYPE 8u

// Per-spawned-tuft payload. Transform / PrevTransform are world-space affine matrices matching
// D3D12_RAYTRACING_INSTANCE_DESC (rows of float4, translation in .w), Tint is the biome colour,
// TemplateSlot is the geometry slot in Meshes[] of the BLAS template this instance uses.
INTEROP_DATA_STRUCT(GrassCoverMeta, 16)
{
	INTEROP_ROW_MAJOR(float3x4) Transform;
	INTEROP_ROW_MAJOR(float3x4) PrevTransform;
	float4 Tint;
	uint TemplateSlot;
	uint Flags;
	uint Pad0;
	uint Pad1;
};
#ifdef __cplusplus
static_assert(sizeof(GrassCoverMetaData) == 128, "GrassCoverMetaData size mismatch");
#endif

#endif // GRASSCOVERDATA_HLSL
