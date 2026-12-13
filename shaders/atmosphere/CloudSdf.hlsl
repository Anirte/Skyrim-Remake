// [remake] Empty-space skipping structure over the four stacked density clipmaps.
// Each 64x64x32 Z slice belongs to one clipmap level and holds the conservative
// Euclidean distance, in kilometres, to the nearest occupied coarse cell.
#include "atmosphere/AtmosphereCommon.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
RWTexture3D<float> Output : register(u0);
Texture3D<float> DensityAtlas : register(t5);
SamplerState FieldSampler : register(s1);

static const uint kCellSide = 64u;   // [remake] Coarse cells per level axis.
static const uint kLevelDepth = 32u; // [remake] Coarse cells per level in Z.
static const uint kRadius = 8u;      // [remake] Sweep window in coarse cells.

// [remake] Conservative empty distance for one coarse level, in kilometres.
float MaxDistanceKm(uint level)
{
    float4 grid = Atmosphere.DensityGrid[level];
    return 8.0f * (4.0f * grid.w);
}

#if defined(SDF_INIT)
[numthreads(4,4,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kCellSide,kCellSide)) || id.z >= 4u * kLevelDepth) return;
    const uint level = id.z / kLevelDepth;
    float maxDensity = 0.0f;
    // [remake] Every SDF voxel maps directly onto its 4x4x4 block of the density
    // atlas: the stacked atlas Z already equals id.z * 4 for every level. Eight
    // trilinear taps at the centres of the eight 2x2x2 sub-blocks are conservative,
    // because a trilinear tap is non-zero when any of its eight corner texels is.
    [unroll] for (uint sub = 0; sub < 8u; ++sub)
    {
        const float3 offset = float3(float(sub & 1u), float((sub >> 1u) & 1u), float((sub >> 2u) & 1u));
        const float3 tapTexel = float3(id) * 4.0f + 1.0f + offset * 2.0f;
        const float density = DensityAtlas.SampleLevel(FieldSampler, tapTexel / float3(256.0f, 256.0f, 512.0f), 0.0f);
        maxDensity = max(maxDensity, density);
    }
    // [remake] Keep thin cirrus layers: only clearly empty blocks become skippable.
    Output[id] = maxDensity > 1e-4f ? 0.0f : MaxDistanceKm(level);
}
#else
Texture3D<float> Source : register(t8); // [remake] Previous sweep result on the ping-pong target.

// [remake] Fetch with a clamp that never leaves the owning level's Z slice.
float FetchClamped(int3 cell, uint level)
{
    cell.xy = clamp(cell.xy, int2(0, 0), int2(kCellSide - 1u, kCellSide - 1u));
    cell.z = clamp(cell.z, int(level * kLevelDepth), int(level * kLevelDepth + kLevelDepth - 1u));
    return Source.Load(int4(cell, 0));
}

[numthreads(4,4,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kCellSide,kCellSide)) || id.z >= 4u * kLevelDepth) return;
    const uint level = id.z / kLevelDepth;
    const int3 cell = int3(id);
    const float coarseDx = 4.0f * Atmosphere.DensityGrid[level].w;
    // Compare squared distances and take one square root per sweep.
    float d = MaxDistanceKm(level);
    d *= d;
#if defined(SDF_SWEEP_X) || defined(SDF_SWEEP_Y)
    [unroll] for (int k = -int(kRadius); k <= int(kRadius); ++k)
    {
#if defined(SDF_SWEEP_X)
        const float neighbour = FetchClamped(cell + int3(k, 0, 0), level);
#else
        const float neighbour = FetchClamped(cell + int3(0, k, 0), level);
#endif
        d = min(d, neighbour * neighbour + (k * coarseDx) * (k * coarseDx));
    }
#else
    [unroll] for (int k = -int(kRadius); k <= int(kRadius); ++k)
    {
        const float neighbour = FetchClamped(cell + int3(0, 0, k), level);
        d = min(d, neighbour * neighbour + (k * coarseDx) * (k * coarseDx));
    }
#endif
    d = sqrt(d);
#if defined(SDF_SWEEP_Z)
    // [remake] Conservative margin so advection and trilinear borders are never skipped.
    d = max(0.0f, d - 0.75f * coarseDx);
#endif
    Output[id] = d;
}
#endif
