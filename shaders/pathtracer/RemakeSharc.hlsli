// [remake] E2 - SHaRC world-space radiance cache wrapper.
// Only the NVIDIA SDK interface is used here (Raytracing/Include/SHARC/SHaRC.hlsli);
// the update/query driving logic lives in RemakePathTracing.hlsl.
// interop/SHaRCData.hlsli provides the SHaRC cbuffer, interop/SharcTypes.h the entry structs.

#if defined(SHARC)

// Query permutations only read the grid, so the SDK must not type the parameter fields as UAVs.
// The SDK header routes every buffer field of SharcParameters through this macro.
// SharcAddVoxelData() / SharcAddRadianceData() accumulate through InterlockedAdd on that field.
// They are unreachable in a query permutation, but HLSL still type-checks their bodies, so the
// atomic is neutralised as well. No query path writes to the cache.
#if !SHARC_UPDATE
#	ifndef RW_STRUCTURED_BUFFER
#		define RW_STRUCTURED_BUFFER(name, type) StructuredBuffer<type> name
#	endif
#	ifndef SHARC_QUERY_NO_ATOMICS
#		define SHARC_QUERY_NO_ATOMICS 1
#		define InterlockedAdd(dest, value) ((void)0)
#	endif
#endif

#include "Raytracing/Include/SHARC/SHaRC.hlsli"

// [remake] Single place that maps our engine data onto the SDK parameter block.
SharcParameters GetRemakeSharcParameters()
{
	SharcParameters p = (SharcParameters)0;

	p.hashGridParameters.cameraPosition = Camera.Position.xyz;
	p.hashGridParameters.logarithmBase = SHARC_GRID_LOGARITHM_BASE;
	p.hashGridParameters.sceneScale = SHaRC.SceneScale;
	p.hashGridParameters.levelBias = SHARC_GRID_LEVEL_BIAS;

	p.hashGridData.capacity = SHARC_CAPACITY;
	p.hashGridData.hashEntriesBuffer = SharcHashEntriesBuffer;

#if !HASH_GRID_ENABLE_64_BIT_ATOMICS && SHARC_UPDATE
	p.hashGridData.lockBuffer = SharcLockBuffer;
#endif

#if SHARC_UPDATE
	p.accumulationBuffer = SharcAccumulationBuffer;
#endif

	p.resolvedBuffer = SharcResolvedBuffer;
	p.radianceScale = SHaRC.RadianceScale;

	return p;
}

#endif // SHARC
