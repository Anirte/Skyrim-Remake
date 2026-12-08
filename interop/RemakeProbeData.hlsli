#ifndef REMAKE_PROBE_DATA_HLSL
#define REMAKE_PROBE_DATA_HLSL

#include "Interop.h"

// [remake] Center-pixel probe: one GPU record per sampled frame, written by
// RemakePathTracing.hlsl only while Raytracing.RemakeProbeActive != 0 and only for
// the center pixel (idx == RenderSize / 2). The CPU side copies it into a staging
// buffer and logs it together with the engine-side light/exposure state, so a
// "aim -> fire -> read the log" workflow replaces guessing from screenshots.
//
// Layout notes: fields are grouped into clean 16-byte rows (float3 + scalar, or
// 4 scalars / one float4). HLSL structured buffers never let a vector cross a
// 16-byte boundary, so this ordering keeps the HLSL stride identical to the C++
// sizeof byte for byte. Total size is 272 bytes (17 x 16), validated below.
// C4324 (alignas tail padding) is suppressed locally: padding is intentional.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
INTEROP_STRUCT(RemakePixelProbe, 16)
{
    // ---- geometry / model ----
    uint Hit;              // 0 = sky miss, 1 = surface hit
    float HitT;            // committed ray T (game units)
    uint InstanceID;       // RayQuery CommittedInstanceID (clamped)
    uint GeometrySlot;     // index into Meshes[] after MeshSlotRemap

    float3 PositionWS;     // interpolated world-space hit position
    uint MeshID;           // Mesh.MeshID (PropertiesBuffer / Transforms index)

    uint MeshType;         // MeshType::*
    uint VertexFlags;      // raw vertex descriptor flags (VertexFlags::*)
    uint MatType;          // Type::* (MaterialBaseData)
    uint MatFeature;       // Feature::*

    float4 VertexColor;    // interpolated vertex paint / 255 (white when absent)

    // ---- material / textures ----
    uint ShaderFlags;      // ShaderFlags::* (Properties)
    uint AlphaFlags;       // AlphaFlags::*
    float AlphaThreshold;  // Properties.AlphaThreshold
    uint DiffuseTexID;     // bindless diffuse texture slot (0xFFFF = none)

    float4 EmissiveColor;  // raw Properties.EmissiveColor (sRGB rgb, alpha = strength)

    // ---- surface & lighting actually used by the shader ----
    float3 NormalWS;       // shading normal after normal map / flips
    float Roughness;

    float3 DiffuseAlbedo;  // linear working-space albedo (ACEScg when enabled)
    float Metallic;

    float3 F0;
    float SpecVis;         // TraceShadow visibility for the sun NEE ray

    float3 Emissive;       // surface emissive radiance (working space)
    float SunNoL;          // raw dot(N, sunDir), can be negative

    float3 SunIrradiance;  // DirectionalLight.Color * Fade * PI (as used)
    float BounceHitDist;   // indirect bounce distance (NRD_FP16_MAX = sky/none)

    float3 DirectDiff;     // direct diffuse written to Output
    float ViewZ;           // linear view depth (NRD format)

    float3 DirectSpec;     // direct specular written to Output
    float ClipDepth;       // clip-space depth written to Depth[idx]

    float3 Indirect;       // raw indirect radiance before demodulation
    uint NormalTexID;      // bindless normal texture slot (0xFFFF = none)

    float3 DiffFactor;     // NRD_MaterialFactors diffuse factor
    float Pad0;

    float3 DemodIndirect;  // indirect / DiffFactor after the peak clamp
    float Pad1;

    float3 OutputRGB;      // exact value stored into Output[idx] (post SafeRadiance)
    float Pad2;

    // ---- [remake][probe-diag] raw bytes of the uploaded directional light ----
    // f32tof16() bit patterns (inf -> 0x7C00), so a half3/float3 layout mismatch or a
    // frozen sunLight is visible even when the float rendering of the field is garbage.
    uint RawColorBitsXY;   // f32tof16(Color.x) | f32tof16(Color.y) << 16
    uint RawColorBitsZRad; // f32tof16(Color.z) | f32tof16(Radius) << 16
    uint RawFadeBits;      // asuint(Fade)
    uint RawNumDirAndProbe;// NumDirectionalLights | RemakeProbeActive << 16
};
VALIDATE_ALIGNMENT(RemakePixelProbe, 16);
VALIDATE_SIZE(RemakePixelProbe, 288);
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#endif // REMAKE_PROBE_DATA_HLSL