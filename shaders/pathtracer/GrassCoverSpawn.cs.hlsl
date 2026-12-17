// [remake][grasscover] GPU grass cover spawner.
// One thread per instance slot. Slots are bound to WORLD CELLS, not to the camera ray grid: the low
// 8 bits of the integer world cell map onto the 256 x 256 slot pool, so a tuft standing in one place
// always keeps the same slot, the same InstanceID and the same NRD history while the player walks.
// Uses 4 static 3D BLAS archetypes (strictly keyed by worldCell) and applies smooth continuous wind
// via shear on the instance Z axis, avoiding per-frame BLAS switching.

#include "interop/Remake/GrassCoverData.hlsli"
#include "interop/Instance.hlsli"
#include "interop/Mesh.hlsli"
#include "interop/Properties.hlsli"
#include "interop/Triangle.hlsli"
#include "interop/VertexDesc.hlsli"
#include "interop/Material/MaterialBaseData.hlsli"
#include "interop/Material/Skyrim/LandscapeMaterialData.hlsli"
#include "interop/Material/Skyrim/PBRLandscapeMaterialData.hlsli"
#include "interop/Remake/ClusterDAG.hlsli"

cbuffer GrassCover : register(b0)
{
    float4 CameraPos;        // xyz = eye, w = time (seconds)
    float4 CameraForward;    // xyz = normalized camera forward (+first column of NiCamera world.rotate), w = Ring-1 cosine margin (0.28)
    float4 Ring2Params;      // x = Ring-2 cosine margin (0.32), y = water height, z = water valid flag, w = pad
    float4 SeasonWeights;    // x=spring, y=summer, z=autumn, w=winter (sum = 1, cyclic day-of-year)
    float4 SeasonParams;     // x=frostBase, y=snowFlatten, z=heightScaleMul, w=dayOfYear/365
    float4 WindDir;          // xy = unit wind direction, z = strength, w = wave frequency
    float4 PrevWindDir;      // xy = prev wind dir, z = prev wind strength, w = prev time (seconds)
    float4 GridParams;       // x = radius max, y = world cell step, z = fade start, w = fade end
    HeightfieldClipmapParams ClipmapParams;
    float4 Palette[8];
    uint4  TemplateData[6];  // x = BlasAddressLo, y = BlasAddressHi, z = TemplateSlot, w = 0
    uint   PaletteCount;
    uint   MaxInstances;
    uint   FrameIndex;
    uint   Pad0;
    int2   ExclusionOrigin;
    float  ExclusionCellStep;
    uint   ExclusionGridSize;
    float4 TrampleActors[16];
    float4 PrevTrampleActors[16];
    uint   TrampleActorCount;
    uint   TramplePad0;
    uint   TramplePad1;
    uint   TramplePad2;
};

RaytracingAccelerationStructure Scene : register(t0);
StructuredBuffer<Instance>      Instances         : register(t1);
StructuredBuffer<Mesh>          Meshes            : register(t2);
ByteAddressBuffer               MeshSlotRemap     : register(t3);
ByteAddressBuffer               PropertiesBuffer  : register(t4);
ByteAddressBuffer               MaterialBuffer    : register(t5);
StructuredBuffer<uint>          ClusterTriOffsets : register(t6);
StructuredBuffer<uint>          ClusterTriMap     : register(t7);
StructuredBuffer<float>         ExclusionMap      : register(t8);
StructuredBuffer<float>         Clipmap0          : register(t9);
StructuredBuffer<float>         Clipmap1          : register(t10);
ByteAddressBuffer               Indices[]         : register(t0, space1);
ByteAddressBuffer               Vertices[]        : register(t0, space2);
RWStructuredBuffer<GrassCoverMeta> Metas          : register(u0);
RWByteAddressBuffer             InstanceDescs     : register(u1);

// Default (0x01) | FrustumCulled (0x04). Water (0x02) and the previously spawned GrassCover instances
// (0x10) are excluded, so the height probe can never hit last frame's tufts or the water surface.
#define GRASS_COVER_RAY_MASK 0x05u
#define GRASS_COVER_GRID_SIDE 256u

uint HashU32(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float Hash01(uint h)
{
    return float(HashU32(h) & 0xFFFFFFu) / 16777215.0;
}

float FieldNoise(float2 p)
{
    const float a = sin((p.x * 0.82f + p.y * 0.57f) * 0.020944f);
    const float b = cos((p.x * -0.42f + p.y * 0.91f) * 0.006613f + 1.7f);
    return clamp(0.6f * a + 0.4f * b, -1.0f, 1.0f);
}

void EvalVoronoiClump(float2 worldXY, out uint outClumpHash)
{
    const float voronoiStep = 220.0f;
    const int2 baseCell = int2(floor(worldXY / voronoiStep));
    float minDistSq = 1e30f;
    outClumpHash = 0u;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 c = baseCell + int2(dx, dy);
            const uint ch = HashU32(HashU32(uint(c.x) * 0x9E3779B9u) ^ uint(c.y));
            const float2 site = (float2(c) + 0.15f + 0.70f * float2(Hash01(ch), Hash01(ch ^ 0x68bc21ebu))) * voronoiStep;
            const float2 diff = worldXY - site;
            const float dSq = dot(diff, diff);
            if (dSq < minDistSq)
            {
                minDistSq = dSq;
                outClumpHash = ch;
            }
        }
    }
}

// Mesh slot of a TLAS hit. Spawned tufts (id >= GRASS_COVER_INSTANCE_ID_BASE) have no scene mesh.
uint MeshSlotOf(uint instanceIdx, uint geometryIdx, out Instance outInst)
{
    outInst = (Instance)0;
    if (instanceIdx >= GRASS_COVER_INSTANCE_ID_BASE)
        return 0xFFFFFFFFu;
    outInst = Instances[instanceIdx];
    const uint geomCount = max(outInst.NumGeometry, 1u);
    const uint geom = min(geometryIdx, geomCount - 1u);
    const uint slot = outInst.FirstGeometryID + geom;
    return MeshSlotRemap.Load(slot * 4u) & 0xFFFFu;
}

// True when the hit geometry is a landscape chunk (multi-texture land material).
bool IsLandMesh(Mesh mesh)
{
    const Properties props = PropertiesBuffer.Load<Properties>((uint)mesh.MeshID * (uint)sizeof(Properties));
    return (props.ShaderFlags & ShaderFlags::kMultiTextureLandscape) != 0u;
}

Triangle LoadMeshTriangle(Mesh mesh, uint primIdx)
{
    const uint addr = mesh.IndexOffset + min(primIdx, max((uint)mesh.NumTriangles, 1u) - 1u) * 6u;
    const uint aligned = addr & ~3u;
    const uint d0 = Indices[NonUniformResourceIndex(mesh.IndexID)].Load(aligned);
    const uint d1 = Indices[NonUniformResourceIndex(mesh.IndexID)].Load(aligned + 4u);

    Triangle tri;
    if ((addr & 2u) == 0u)
    {
        tri.x = (uint16_t)(d0 & 0xFFFFu);
        tri.y = (uint16_t)(d0 >> 16);
        tri.z = (uint16_t)(d1 & 0xFFFFu);
    }
    else
    {
        tri.x = (uint16_t)(d0 >> 16);
        tri.y = (uint16_t)(d1 & 0xFFFFu);
        tri.z = (uint16_t)(d1 >> 16);
    }
    return tri;
}

void LoadLandWeights(Mesh mesh, uint vIdx, out float w0[4], out float w1[2])
{
    w0[0] = 1.0f; w0[1] = 0.0f; w0[2] = 0.0f; w0[3] = 0.0f;
    w1[0] = 0.0f; w1[1] = 0.0f;
    if (!mesh.VertexDesc.HasFlag(VertexFlags::LandData))
        return;

    const uint base = mesh.VertexOffset + vIdx * mesh.VertexDesc.GetVertexSize();
    const uint off = base + mesh.VertexDesc.GetAttributeOffset(VertexAttribute::LandData);
    const uint p0 = Vertices[NonUniformResourceIndex(mesh.VertexID)].Load(off);
    const uint p1 = Vertices[NonUniformResourceIndex(mesh.VertexID)].Load(off + 4u);

    w0[0] = float((p0 >>  0) & 0xFFu) / 255.0f;
    w0[1] = float((p0 >>  8) & 0xFFu) / 255.0f;
    w0[2] = float((p0 >> 16) & 0xFFu) / 255.0f;
    w0[3] = float((p0 >> 24) & 0xFFu) / 255.0f;
    w1[0] = float((p1 >>  0) & 0xFFu) / 255.0f;
    w1[1] = float((p1 >>  8) & 0xFFu) / 255.0f;
}

float EvalNoGrassWeight(Instance inst, Mesh mesh, uint geomIdx, uint primIdx, float2 bary)
{
    const MaterialBaseData baseMat = MaterialBuffer.Load<MaterialBaseData>(mesh.GetMaterialOffset());
    uint mask = 0u;
    if (baseMat.Type == Type::TruePBR)
    {
        const PBRLandscapeMaterialData pbrLand = MaterialBuffer.Load<PBRLandscapeMaterialData>(mesh.GetMaterialOffset());
        mask = pbrLand.NoGrassLayerMask;
    }
    else
    {
        const LandscapeMaterialData land = MaterialBuffer.Load<LandscapeMaterialData>(mesh.GetMaterialOffset());
        mask = land.NoGrassLayerMask;
    }
    if ((mask & 0x3Fu) == 0u)
        return 0.0f;

    if (inst.NumGeometry == 1u && geomIdx > 0u)
    {
        const uint triOffset = ClusterTriOffsets[geomIdx - 1u];
        primIdx = ClusterTriMap[triOffset + primIdx];
    }

    const Triangle tri = LoadMeshTriangle(mesh, primIdx);
    const float3 b = float3(1.0f - bary.x - bary.y, bary.x, bary.y);

    float a0[4], b0[4], c0[4];
    float a1[2], b1[2], c1[2];
    LoadLandWeights(mesh, tri.x, a0, a1);
    LoadLandWeights(mesh, tri.y, b0, b1);
    LoadLandWeights(mesh, tri.z, c0, c1);

    float w[6];
    w[0] = a0[0] * b.x + b0[0] * b.y + c0[0] * b.z;
    w[1] = a0[1] * b.x + b0[1] * b.y + c0[1] * b.z;
    w[2] = a0[2] * b.x + b0[2] * b.y + c0[2] * b.z;
    w[3] = a0[3] * b.x + b0[3] * b.y + c0[3] * b.z;
    w[4] = a1[0] * b.x + b1[0] * b.y + c1[0] * b.z;
    w[5] = a1[1] * b.x + b1[1] * b.y + c1[1] * b.z;

    float noGrass = 0.0f;
    [unroll]
    for (uint i = 0u; i < 6u; ++i)
    {
        if ((mask & (1u << i)) != 0u)
            noGrass += max(w[i], 0.0f);
    }
    return noGrass;
}

// Terrain height probe. Lands only on landscape, so stones, boulders, bridges, ruins, buildings and
// every other prop are rejected instead of growing grass on top of them.
bool ProbeHeight(float2 xy, out float outZ, out Instance outInst, out Mesh outMesh, out uint outGeomIdx, out uint outPrimIdx, out float2 outBary)
{
    outZ = 0.0f;
    outInst = (Instance)0;
    outMesh = (Mesh)0;
    outGeomIdx = 0u;
    outPrimIdx = 0u;
    outBary = float2(0.0f, 0.0f);

    RayDesc rd;
    rd.Origin = float3(xy.x, xy.y, floor(CameraPos.z / 64.0f) * 64.0f + 1232.0f);
    rd.Direction = float3(0.0f, 0.0f, -1.0f);
    rd.TMin = 0.0f;
    rd.TMax = 3000.0f;

    // Skip non-land hits (tree branches, shrubs, fences, NPCs) so foliage canopies
    // and dynamic objects above terrain never cause grass beneath them to flicker/vanish.
    [loop]
    for (uint attempt = 0u; attempt < 4u; ++attempt)
    {
        if (any(!isfinite(rd.Origin)) || any(!isfinite(rd.Direction)) || !(rd.TMax > rd.TMin))
            return false;
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(Scene, RAY_FLAG_NONE, GRASS_COVER_RAY_MASK, rd);
        uint iter = 0u;
        while (q.Proceed() && iter++ < 64u) {}

        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
            return false;

        outGeomIdx = q.CommittedGeometryIndex();
        outPrimIdx = q.CommittedPrimitiveIndex();
        outBary = q.CommittedTriangleBarycentrics();
        const uint meshSlot = MeshSlotOf(q.CommittedInstanceID(), outGeomIdx, outInst);
        if (meshSlot == 0xFFFFFFFFu)
            return false;
        outMesh = Meshes[NonUniformResourceIndex(meshSlot)];
        if (IsLandMesh(outMesh))
        {
            outZ = rd.Origin.z - q.CommittedRayT();
            return true;
        }
        rd.TMin = q.CommittedRayT() + 0.5f;
        if (rd.TMin >= rd.TMax)
            return false;
    }
    return false;
}

bool ProbeHeightSimple(float2 xy, out float outZ)
{
    Instance inst;
    Mesh mesh;
    uint geomIdx, primIdx;
    float2 bary;
    return ProbeHeight(xy, outZ, inst, mesh, geomIdx, primIdx, bary);
}

float SampleClipmapCascade(uint cascade, float2 worldXY, out bool valid)
{
    valid = false;
    const float4 originStep = ClipmapParams.CascadeOriginStep[cascade];
    const float gx = (worldXY.x - originStep.x) / originStep.z;
    const float gy = (worldXY.y - originStep.y) / originStep.z;
    if (gx < 0.0f || gy < 0.0f || gx > 127.0f || gy > 127.0f)
        return -1000000.0f;
    const uint x0 = min(uint(gx), 127u);
    const uint y0 = min(uint(gy), 127u);
    const uint x1 = min(x0 + 1u, 127u);
    const uint y1 = min(y0 + 1u, 127u);
    const float tx = gx - float(x0);
    const float ty = gy - float(y0);
    float h00, h10, h01, h11;
    if (cascade == 0u)
    {
        h00 = Clipmap0[y0 * 128u + x0];
        h10 = Clipmap0[y0 * 128u + x1];
        h01 = Clipmap0[y1 * 128u + x0];
        h11 = Clipmap0[y1 * 128u + x1];
    }
    else
    {
        h00 = Clipmap1[y0 * 128u + x0];
        h10 = Clipmap1[y0 * 128u + x1];
        h01 = Clipmap1[y1 * 128u + x0];
        h11 = Clipmap1[y1 * 128u + x1];
    }
    if (h00 <= -1.0e5f || h10 <= -1.0e5f || h01 <= -1.0e5f || h11 <= -1.0e5f)
        return -1000000.0f;
    const float h0 = h00 + (h10 - h00) * tx;
    const float h1 = h01 + (h11 - h01) * tx;
    valid = true;
    return h0 + (h1 - h0) * ty;
}

bool SampleClipmapHeight(float2 worldXY, out float outZ)
{
    bool valid;
    float z = SampleClipmapCascade(0u, worldXY, valid);
    if (valid)
    {
        outZ = z;
        return true;
    }
    z = SampleClipmapCascade(1u, worldXY, valid);
    if (valid)
    {
        outZ = z;
        return true;
    }
    outZ = 0.0f;
    return false;
}

// [remake] Coarse terrain occlusion along the eye->target segment: 6 clipmap samples,
// occluded only when a valid land sample rises more than margin above the segment.
bool IsOccludedByTerrainMargin(float3 eyePos, float3 targetPos, float margin)
{
    const float steps[6] = { 0.20f, 0.34f, 0.48f, 0.62f, 0.76f, 0.88f };
    [unroll]
    for (uint i = 0u; i < 6u; ++i)
    {
        const float3 p = lerp(eyePos, targetPos, steps[i]);
        float landZ;
        if (SampleClipmapHeight(p.xy, landZ) && landZ > p.z + margin)
            return true;
    }
    return false;
}

bool IsOccludedByTerrain(float3 eyePos, float3 targetPos)
{
    return IsOccludedByTerrainMargin(eyePos, targetPos, 95.0f);
}

float SampleExclusionMap(float2 worldXY)
{
    if (ExclusionGridSize == 0u || ExclusionCellStep <= 0.0f)
        return 0.0f;

    const float2 gridCoord = worldXY / ExclusionCellStep - float2(ExclusionOrigin) - 0.5f;
    const int2 i0 = int2(floor(gridCoord));
    const float2 t = gridCoord - float2(i0);
    const int maxIdx = int(ExclusionGridSize) - 1;
    if (i0.x < 0 || i0.y < 0 || i0.x >= maxIdx || i0.y >= maxIdx)
        return 0.0f;

    const uint stride = ExclusionGridSize;
    const float e00 = ExclusionMap[uint(i0.y) * stride + uint(i0.x)];
    const float e10 = ExclusionMap[uint(i0.y) * stride + uint(i0.x + 1)];
    const float e01 = ExclusionMap[uint(i0.y + 1) * stride + uint(i0.x)];
    const float e11 = ExclusionMap[uint(i0.y + 1) * stride + uint(i0.x + 1)];
    return lerp(lerp(e00, e10, t.x), lerp(e01, e11, t.x), t.y);
}

void EvalTrample(float3 hitPos, float fallbackAngle, float4 actors[16], uint count, out float2 outDir, out float outStrength)
{
    float2 dirAccum = float2(0.0f, 0.0f);
    float maxPush = 0.0f;
    const uint safeCount = min(count, 16u);

    for (uint i = 0u; i < safeCount; ++i)
    {
        const float dz = abs(hitPos.z - actors[i].z);
        if (dz > 110.0f)
            continue;
        const float2 delta = hitPos.xy - actors[i].xy;
        const float dist = length(delta);
        const float r = max(actors[i].w, 1.0f);
        if (dist < r)
        {
            const float push = smoothstep(r, r * 0.18f, dist);
            const float2 dir = (dist > 1e-3f) ? (delta / dist) : float2(cos(fallbackAngle), sin(fallbackAngle));
            dirAccum += dir * push;
            maxPush = max(maxPush, push);
        }
    }

    if (maxPush > 0.0f)
    {
        outDir = (length(dirAccum) > 1e-4f) ? normalize(dirAccum) : float2(cos(fallbackAngle), sin(fallbackAngle));
        outStrength = saturate(maxPush);
    }
    else
    {
        outDir = float2(cos(fallbackAngle), sin(fallbackAngle));
        outStrength = 0.0f;
    }
}

bool IsDynamicOrFoliageMesh(Mesh mesh)
{
    return mesh.Type == MeshType::Skinned || mesh.Type == MeshType::Dynamic || mesh.Type == MeshType::TreeAnim;
}

bool BlockedAbove(float3 p)
{
    RayDesc rd;
    rd.Origin = p + float3(0.0f, 0.0f, 5.0f);
    rd.Direction = float3(0.0f, 0.0f, 1.0f);
    rd.TMin = 0.0f;
    rd.TMax = 1800.0f;

    [unroll]
    for (uint attempt = 0u; attempt < 4u; ++attempt)
    {
        if (any(!isfinite(rd.Origin)) || any(!isfinite(rd.Direction)) || !(rd.TMax > rd.TMin))
            return false;
        RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(Scene, RAY_FLAG_NONE, GRASS_COVER_RAY_MASK, rd);
        uint iter = 0u;
        while (q.Proceed() && iter++ < 64u) {}
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
            return false;

        Instance inst;
        const uint meshSlot = MeshSlotOf(q.CommittedInstanceID(), q.CommittedGeometryIndex(), inst);
        if (meshSlot != 0xFFFFFFFFu && IsDynamicOrFoliageMesh(Meshes[NonUniformResourceIndex(meshSlot)]))
        {
            rd.TMin = q.CommittedRayT() + 0.5f;
            if (rd.TMin >= rd.TMax)
                return false;
            continue;
        }
        return true;
    }
    return false;
}

// Two-tier 8-ray tangent-plane clearance check around boulders, low rocks, walls, and buildings.
// Landscape hits (hillside slopes) are ignored so sloped terrain never self-occludes grass.
float ComputeRockClearance(float3 hitPos, float3 groundNormal, float baseAngle)
{
    const float clearanceRadius = 46.0f;
    float minClearance = clearanceRadius;

    float3 tangentX = float3(cos(baseAngle), sin(baseAngle), 0.0f);
    tangentX = normalize(tangentX - groundNormal * dot(tangentX, groundNormal));
    const float3 tangentY = normalize(cross(groundNormal, tangentX));
    const float3 diag0 = normalize(tangentX + tangentY);
    const float3 diag1 = normalize(tangentX - tangentY);

    const float3 dirs[8] = { tangentX, diag0, tangentY, diag1, -tangentX, -diag0, -tangentY, -diag1 };
    const float tierOffsets[2] = { 5.0f, 16.0f };

    [unroll]
    for (uint tier = 0u; tier < 2u; ++tier)
    {
        const float3 origin = hitPos + groundNormal * tierOffsets[tier];
        [unroll]
        for (uint r = 0u; r < 8u; ++r)
        {
            RayDesc rd;
            rd.Origin = origin;
            rd.Direction = dirs[r];
            rd.TMin = 0.0f;
            rd.TMax = clearanceRadius;

            if (any(!isfinite(rd.Origin)) || any(!isfinite(rd.Direction)) || !(rd.TMax > rd.TMin))
                continue;
            RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
            q.TraceRayInline(Scene, RAY_FLAG_NONE, GRASS_COVER_RAY_MASK, rd);
            uint iter = 0u;
            while (q.Proceed() && iter++ < 64u) {}

            if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                Instance inst;
                const uint meshSlot = MeshSlotOf(q.CommittedInstanceID(), q.CommittedGeometryIndex(), inst);
                if (meshSlot == 0xFFFFFFFFu)
                {
                    minClearance = min(minClearance, q.CommittedRayT());
                }
                else
                {
                    const Mesh hitMesh = Meshes[NonUniformResourceIndex(meshSlot)];
                    if (!IsLandMesh(hitMesh) && !IsDynamicOrFoliageMesh(hitMesh))
                        minClearance = min(minClearance, q.CommittedRayT());
                }
            }
        }
    }
    return minClearance;
}

// [remake][grasscover] World-space value noise (smooth, non-tiling) for biological mottling.
float ValueNoise2D(float2 p)
{
    const int2 i = (int2)floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    const uint2 c = (uint2)i;
    const float n00 = Hash01(HashU32(c.x * 374761393u + c.y * 668265263u));
    const float n10 = Hash01(HashU32((c.x + 1u) * 374761393u + c.y * 668265263u));
    const float n01 = Hash01(HashU32(c.x * 374761393u + (c.y + 1u) * 668265263u));
    const float n11 = Hash01(HashU32((c.x + 1u) * 374761393u + (c.y + 1u) * 668265263u));
    return lerp(lerp(n00, n10, f.x), lerp(n01, n11, f.x), f.y);
}

// [remake][grasscover] Safe normalize: falls back on zero-length / non-finite input instead of NaN.
float3 SafeNormalize3(float3 v, float3 fallback)
{
    const float len2 = dot(v, v);
    if (!isfinite(len2) || len2 <= 1e-10f)
        return fallback;
    return v * rsqrt(len2);
}

// [remake][grasscover] sRGB -> Linear once (tundra palette is authored in sRGB).
float3 TundraLinear(float3 srgb01)
{
    if (any(!isfinite(srgb01)))
        srgb01 = float3(0.0f, 0.0f, 0.0f);
    return pow(max(srgb01, 0.0f), 2.2f);
}

// [remake][grasscover] Season-blended sRGB colour from four reference values.
float3 BlendSeason(float3 sp, float3 su, float3 au, float3 wi)
{
    return sp * SeasonWeights.x + su * SeasonWeights.y + au * SeasonWeights.z + wi * SeasonWeights.w;
}

void WriteRejected(uint slot)
{
    const uint off = slot * 64u;
    // Zero transform + InstanceMask 0: present in the build input but never traversed. The acceleration
    // structure address must still be a valid BLAS: D3D12 reads it during the build even for mask-0
    // instances, and a null address faults the GPU (device removed).
    InstanceDescs.Store4(off + 0u, uint4(0u, 0u, 0u, 0u));
    InstanceDescs.Store4(off + 16u, uint4(0u, 0u, 0u, 0u));
    InstanceDescs.Store4(off + 32u, uint4(0u, 0u, 0u, 0u));
    InstanceDescs.Store(off + 48u, 0u);   // InstanceID 0 | InstanceMask 0
    InstanceDescs.Store(off + 52u, 0u);   // InstanceContributionToHitGroupIndex 0 | Flags 0
    InstanceDescs.Store2(off + 56u, TemplateData[0].xy);

    GrassCoverMeta meta = (GrassCoverMeta)0;
    Metas[slot] = meta;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void Main(uint3 tid : SV_DispatchThreadID)
{
    const uint slot = tid.x;
    if (slot >= MaxInstances)
        return;

    WriteRejected(slot);

    // Three world-hashed ring grids: slots 0..65535 -> Ring 0 (256x256, step 20 u), slots
    // 65536..91135 -> Ring 1 (160x160, step 80 u, mid LOD 33..92 m), slots 91136..107519 ->
    // Ring 2 (128x128, step 250 u, far LOD 88..228 m, clipmap-only, no RayQuery).
    const bool isFarRing = slot >= 91136u;
    const bool isMidRing = !isFarRing && slot >= 65536u;
    const uint kMidSide = 160u;
    const uint kFarSide = 128u;
    const uint localSlot = isFarRing ? (slot - 91136u) : (isMidRing ? (slot - 65536u) : slot);
    const float cellStep = isFarRing ? 250.0f : (isMidRing ? 80.0f : max(GridParams.y, 1.0f));
    const int2 cameraCell = int2(floor(CameraPos.xy / cellStep));
    int2 slotCell;
    int2 camMod;
    int2 d;
    if (isFarRing)
    {
        const int side = int(kFarSide);
        slotCell = int2(int(localSlot % kFarSide), int(localSlot / kFarSide));
        camMod = int2(((cameraCell.x % side) + side) % side, ((cameraCell.y % side) + side) % side);
        d = int2((slotCell.x - camMod.x + side) % side, (slotCell.y - camMod.y + side) % side);
        d = int2(d.x > side / 2 ? d.x - side : d.x,
                 d.y > side / 2 ? d.y - side : d.y);
    }
    else if (isMidRing)
    {
        const int side = int(kMidSide);
        slotCell = int2(int(localSlot % kMidSide), int(localSlot / kMidSide));
        camMod = int2(((cameraCell.x % side) + side) % side, ((cameraCell.y % side) + side) % side);
        d = int2((slotCell.x - camMod.x + side) % side, (slotCell.y - camMod.y + side) % side);
        d = int2(d.x > side / 2 ? d.x - side : d.x,
                 d.y > side / 2 ? d.y - side : d.y);
    }
    else
    {
        slotCell = int2(int(localSlot & (GRASS_COVER_GRID_SIDE - 1u)), int(localSlot / GRASS_COVER_GRID_SIDE));
        camMod = cameraCell & int2(GRASS_COVER_GRID_SIDE - 1, GRASS_COVER_GRID_SIDE - 1);
        d = (slotCell - camMod) & int2(GRASS_COVER_GRID_SIDE - 1, GRASS_COVER_GRID_SIDE - 1);
        d = int2(d.x > int(GRASS_COVER_GRID_SIDE / 2u) ? d.x - int(GRASS_COVER_GRID_SIDE) : d.x,
                 d.y > int(GRASS_COVER_GRID_SIDE / 2u) ? d.y - int(GRASS_COVER_GRID_SIDE) : d.y);
    }
    const int2 worldCell = cameraCell + d;

    // Jitter, yaw, archetype and base scale depend strictly on worldCell.
    const uint h = HashU32(HashU32(uint(worldCell.x) * 0x9E3779B9u) ^ uint(worldCell.y));
    const float hashCell = Hash01(h ^ 0x9E3779B9u);
    const float2 jitter = float2(Hash01(h ^ 0x68bc21ebu), Hash01(h ^ 0x02e5be93u)) - 0.5f;
    const float2 xy = (float2(worldCell) + 0.5f + jitter) * cellStep;

    const float distanceToEye = length(xy - CameraPos.xy);
    if (!isMidRing && !isFarRing)
    {
        if (distanceToEye > GridParams.x + cellStep)
            return;
    }
    else if (isFarRing)
    {
        // Ring 2: 6200..16000 u (~88..228 m) far carpet.
        if (distanceToEye < 6200.0f || distanceToEye > 16000.0f)
            return;
        if (dot(CameraForward.xy, CameraForward.xy) > 1e-4f)
        {
            const float2 toTuft = xy - CameraPos.xy;
            if (distanceToEye > 1e-3f)
            {
                const float2 dirXY = toTuft / distanceToEye;
                const float2 fwdXY = normalize(CameraForward.xy);
                if (dot(dirXY, fwdXY) < Ring2Params.x)
                    return; // WriteRejected(slot) already ran at thread start.
            }
        }
    }
    else
    {
        if (distanceToEye < 2150.0f || distanceToEye > 6350.0f)
            return;

        // [remake] Narrowed frustum cone for Ring 1 (> 45 m): cosine 0.28 (~147 deg full cone)
        // still covers ultrawide 21:9 with margin while dropping tufts far off the screen sides.
        if (distanceToEye > 3200.0f && dot(CameraForward.xy, CameraForward.xy) > 1e-4f)
        {
            const float2 toTuft = xy - CameraPos.xy;
            const float toLen = length(toTuft);
            if (toLen > 1e-3f)
            {
                const float2 dirXY = toTuft / toLen;
                const float2 fwdXY = normalize(CameraForward.xy);
                if (dot(dirXY, fwdXY) < CameraForward.w)
                    return; // WriteRejected(slot) already ran at thread start.
            }
        }
    }

    const float excl = SampleExclusionMap(xy);
    if (!isMidRing && !isFarRing && excl > 0.65f)
        return;
    if (isMidRing && excl > 0.55f)
        return;
    if (isFarRing && excl > 0.75f)
        return;

    float surfaceZ = 0.0f;
    float noGrassWeight = 0.0f;
    float3 slopeNormal = float3(0.0f, 0.0f, 1.0f);

    if (!isMidRing && !isFarRing)
    {
        Instance landInst;
        Mesh landMesh;
        uint landGeomIdx, landPrimIdx;
        float2 landBary;
        if (!ProbeHeight(xy, surfaceZ, landInst, landMesh, landGeomIdx, landPrimIdx, landBary))
            return;

        // 5-point road/cobble/farm/cliff landscape layer exclusion (center + +/-20 units).
        noGrassWeight = EvalNoGrassWeight(landInst, landMesh, landGeomIdx, landPrimIdx, landBary);
        const float2 sampleOffsets[4] = {
            float2(20.0f, 0.0f), float2(-20.0f, 0.0f), float2(0.0f, 20.0f), float2(0.0f, -20.0f)
        };
        [unroll]
        for (uint si = 0u; si < 4u; ++si)
        {
            float sz;
            Instance sInst;
            Mesh sMesh;
            uint sGeom, sPrim;
            float2 sBary;
            if (ProbeHeight(xy + sampleOffsets[si], sz, sInst, sMesh, sGeom, sPrim, sBary))
                noGrassWeight = max(noGrassWeight, EvalNoGrassWeight(sInst, sMesh, sGeom, sPrim, sBary));
        }
        if (noGrassWeight > 0.38f)
            return;

        // Slope from two extra height probes.
        const float probeStep = 12.0f;
        float zx, zy;
        if (!ProbeHeightSimple(xy + float2(probeStep, 0.0f), zx) || !ProbeHeightSimple(xy + float2(0.0f, probeStep), zy))
            return;

        slopeNormal = normalize(float3((surfaceZ - zx) / probeStep, (surfaceZ - zy) / probeStep, 1.0f));
        if (slopeNormal.z < 0.56f)
            return;
    }
    else if (isFarRing)
    {
        // Ring 2: heightfield clipmap cascade 1 only (no RayQuery): central differences for slope.
        bool cValid = false;
        const float clipZ = SampleClipmapCascade(1u, xy, cValid);
        if (!cValid)
            return; // WriteRejected(slot) already ran at thread start.
        if (IsOccludedByTerrainMargin(CameraPos.xyz, float3(xy, clipZ + 24.0f), 130.0f))
            return;
        bool v0, v1, v2, v3;
        const float hxp = SampleClipmapCascade(1u, xy + float2(288.0f, 0.0f), v0);
        const float hxm = SampleClipmapCascade(1u, xy - float2(288.0f, 0.0f), v1);
        const float hyp = SampleClipmapCascade(1u, xy + float2(0.0f, 288.0f), v2);
        const float hym = SampleClipmapCascade(1u, xy - float2(0.0f, 288.0f), v3);
        if (!v0 || !v1 || !v2 || !v3)
            return;
        const float inv2Step = 1.0f / 576.0f;
        slopeNormal = normalize(float3(-(hxp - hxm) * inv2Step, -(hyp - hym) * inv2Step, 1.0f));
        if (slopeNormal.z < 0.65f)
            return;
        if (Ring2Params.z > 0.5f && clipZ < Ring2Params.y + 12.0f)
            return;
        surfaceZ = clipZ;
    }
    else
    {
        // Ring 1: heightfield clipmap first, then one short vertical verification ray.
        float clipZ;
        if (!SampleClipmapHeight(xy, clipZ))
            return;
        // [remake] Coarse terrain occlusion before the verification ray (Ring 1 only).
        if (IsOccludedByTerrain(CameraPos.xyz, float3(xy, clipZ + 36.0f)))
            return; // WriteRejected(slot) already ran at thread start.
        float zx, zy;
        if (!SampleClipmapHeight(xy + float2(64.0f, 0.0f), zx) || !SampleClipmapHeight(xy + float2(0.0f, 64.0f), zy))
            return;
        slopeNormal = normalize(float3((clipZ - zx) / 64.0f, (clipZ - zy) / 64.0f, 1.0f));
        if (slopeNormal.z < 0.58f)
            return;

        RayDesc rd;
        rd.Origin = float3(xy.x, xy.y, clipZ + 240.0f);
        rd.Direction = float3(0.0f, 0.0f, -1.0f);
        rd.TMin = 0.0f;
        rd.TMax = 480.0f;

        bool foundLand = false;
        Instance hitInst;
        Mesh hitMesh;
        uint hitGeomIdx = 0u;
        uint hitPrimIdx = 0u;
        float2 hitBary = float2(0.0f, 0.0f);
        float hitT = 0.0f;

        [unroll]
        for (uint attempt = 0u; attempt < 4u; ++attempt)
        {
            if (any(!isfinite(rd.Origin)) || any(!isfinite(rd.Direction)) || !(rd.TMax > rd.TMin))
                break;
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
            q.TraceRayInline(Scene, RAY_FLAG_NONE, GRASS_COVER_RAY_MASK, rd);
            uint iter = 0u;
            while (q.Proceed() && iter++ < 64u) {}
            if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
                break;

            const uint meshSlot = MeshSlotOf(q.CommittedInstanceID(), q.CommittedGeometryIndex(), hitInst);
            if (meshSlot == 0xFFFFFFFFu)
                break;
            hitMesh = Meshes[NonUniformResourceIndex(meshSlot)];
            if (IsLandMesh(hitMesh))
            {
                hitGeomIdx = q.CommittedGeometryIndex();
                hitPrimIdx = q.CommittedPrimitiveIndex();
                hitBary = q.CommittedTriangleBarycentrics();
                hitT = q.CommittedRayT();
                foundLand = true;
                break;
            }
            if (!IsDynamicOrFoliageMesh(hitMesh))
                break;
            rd.TMin = q.CommittedRayT() + 0.5f;
            if (rd.TMin >= rd.TMax)
                break;
        }
        if (!foundLand)
            return;
        noGrassWeight = EvalNoGrassWeight(hitInst, hitMesh, hitGeomIdx, hitPrimIdx, hitBary);
        if (noGrassWeight > 0.35f)
            return;
        surfaceZ = rd.Origin.z - hitT;
    }

    const float3 hitPos = float3(xy, surfaceZ);
    const float cellAngle = Hash01(h ^ 0xc2b2ae35u) * 6.2831853f;

    float2 trampleDir;
    float trampleAmt;
    EvalTrample(hitPos, cellAngle, TrampleActors, TrampleActorCount, trampleDir, trampleAmt);

    float minClearance = 46.0f;
    if (!isMidRing && !isFarRing && trampleAmt <= 0.05f)
    {
        if (BlockedAbove(hitPos))
            return;

        minClearance = ComputeRockClearance(hitPos, slopeNormal, cellAngle);
        if (minClearance < 30.0f)
            return;
    }

    // Macro scale field + Voronoi clumping + stochastic edge thinning on roads, farm beds, and rocks.
    uint clumpHash = 0u;
    EvalVoronoiClump(hitPos.xy, clumpHash);

    const float field = FieldNoise(hitPos.xy) * 0.5f + 0.5f;
    float scale = (0.75f + 0.55f * field) * (0.90f + 0.20f * Hash01(h ^ 0xfd7046c5u));
    scale *= lerp(0.78f, 1.26f, Hash01(clumpHash ^ 0x9e3779b9u));
    float scaleXY = scale;
    float scaleZ = scale;
    if (!isMidRing && !isFarRing)
    {
        const float fadeT = saturate((distanceToEye - GridParams.z) / max(GridParams.w - GridParams.z, 1.0f));
        scale *= lerp(1.0f, 0.72f, fadeT);
        scaleXY = scale;
        scaleZ = scale;
    }
    else if (isFarRing)
    {
        // Ring 2: wider clumps (1.45..1.85 x), taller (1.1..1.3 x), smooth fade-in 82..95 m / fade-out 200..228 m.
        const float fadeIn = smoothstep(4100.0f, 4750.0f, distanceToEye);
        const float fadeOut = 1.0f - smoothstep(10000.0f, 11400.0f, distanceToEye);
        const float ringFade = saturate(fadeIn * fadeOut);
        scaleXY *= lerp(1.45f, 1.85f, Hash01(h ^ 0x3c6ef372u)) * ringFade;
        scaleZ *= lerp(1.10f, 1.30f, Hash01(h ^ 0xa54ff53au)) * ringFade;
        if (ringFade < 0.999f && Hash01(h ^ 0x510e527fu) > ringFade)
            return;
    }
    else
    {
        scale *= 1.25f * smoothstep(2150.0f, 2550.0f, distanceToEye) * (1.0f - smoothstep(5300.0f, 6350.0f, distanceToEye));
        scaleXY = scale;
        scaleZ = scale;
    }

    // [remake][grasscover] Biological distribution (all rings, world-space, no extra RayQuery):
    // slope response, curvature (concave vs convex), two-level mottling, seasonal ecotype palette.
    const float nzSlope = slopeNormal.z;
    if (nzSlope < 0.819f)
    {
        WriteRejected(slot);
        return;
    }
    float slopeScaleZ = 1.0f;
    float slopeDensity = 1.0f;
    if (nzSlope < 0.978f)
    {
        if (nzSlope >= 0.906f)
        {
            const float t = saturate((0.978f - nzSlope) / 0.072f);
            slopeScaleZ = lerp(1.0f, 0.55f, t);
            slopeDensity = lerp(1.0f, 0.60f, t);
        }
        else
        {
            const float t = saturate((0.906f - nzSlope) / 0.087f);
            slopeScaleZ = lerp(0.55f, 0.30f, t);
            slopeDensity = lerp(0.60f, 0.16f, t);
        }
    }
    // Curvature (Laplacian of the clipmap): > 0 = wet hollow, < 0 = dry wind-swept ridge.
    float curv = 0.0f;
    if (isFarRing)
    {
        bool vL, vR, vD, vU;
        const float hL = SampleClipmapCascade(1u, xy + float2(-288.0f, 0.0f), vL);
        const float hR = SampleClipmapCascade(1u, xy + float2(288.0f, 0.0f), vR);
        const float hD = SampleClipmapCascade(1u, xy + float2(0.0f, -288.0f), vD);
        const float hU = SampleClipmapCascade(1u, xy + float2(0.0f, 288.0f), vU);
        if (vL && vR && vD && vU)
            curv = 0.25f * (hL + hR + hD + hU) - surfaceZ;
        curv /= 90.0f;
    }
    else
    {
        float hL, hR, hD, hU;
        if (SampleClipmapHeight(xy + float2(-160.0f, 0.0f), hL) &&
            SampleClipmapHeight(xy + float2(160.0f, 0.0f), hR) &&
            SampleClipmapHeight(xy + float2(0.0f, -160.0f), hD) &&
            SampleClipmapHeight(xy + float2(0.0f, 160.0f), hU))
            curv = 0.25f * (hL + hR + hD + hU) - surfaceZ;
        curv /= 45.0f;
    }
    const float curvN = clamp(curv, -1.0f, 1.0f);
    const float concave = saturate(curvN);
    const float convex = saturate(-curvN);

    // Two-level world-space mottling: macro biome patches (~18-28 m) + clump micro noise (~2-4 m).
    const float macro = saturate(ValueNoise2D(hitPos.xy / 1600.0f) * 0.65f + ValueNoise2D(hitPos.xy / 820.0f + 17.3f) * 0.35f);
    const float micro = ValueNoise2D(hitPos.xy / 220.0f + 3.1f);
    const float microOpen = lerp(0.55f, 1.0f, smoothstep(0.10f, 0.55f, micro));
    const float macroOpen = lerp(0.55f, 1.0f, smoothstep(0.12f, 0.72f, macro));
    float bioDensity = slopeDensity * microOpen * macroOpen * (1.0f + 0.30f * concave - 0.45f * convex);
    bioDensity = saturate(bioDensity);
    if (Hash01(h ^ 0x6a09e667u) > bioDensity)
    {
        WriteRejected(slot);
        return;
    }
    scaleXY *= lerp(1.0f, 1.14f, concave);
    const float seasonHeightMul = clamp(SeasonParams.z, 0.25f, 2.0f);
    scaleZ *= slopeScaleZ * (1.0f + 0.22f * concave - (0.28f + 0.12f * macro) * convex) * seasonHeightMul;

    float openness = 1.0f;
    if (noGrassWeight > 0.18f)
        openness = min(openness, saturate((0.38f - noGrassWeight) / 0.20f));
    if (excl > 0.15f)
        openness = min(openness, saturate((0.65f - excl) / 0.50f));
    if (minClearance < 46.0f)
        openness = min(openness, saturate((minClearance - 30.0f) / 16.0f));
    if (slopeNormal.z < 0.74f)
        openness = min(openness, saturate((slopeNormal.z - 0.56f) / 0.18f));
    if (openness < 1.0f)
    {
        if (Hash01(h ^ 0x91E10DA5u) > sqrt(openness))
            return;
        scale *= lerp(0.60f, 1.0f, openness);
    }

    const float clumpAz = Hash01(clumpHash ^ 0x27d4eb2fu) * 6.2831853f;
    const float clumpLean = (Hash01(clumpHash ^ 0xc2b2ae35u) * 2.0f - 1.0f) * 0.14f;
    const float3 groundUp = SafeNormalize3(lerp(float3(0.0f, 0.0f, 1.0f), slopeNormal, 0.45f) + float3(cos(clumpAz), sin(clumpAz), 0.0f) * clumpLean, float3(0.0f, 0.0f, 1.0f));
    float3 sideAxis = float3(cos(cellAngle), sin(cellAngle), 0.0f);
    sideAxis = SafeNormalize3(sideAxis - groundUp * dot(sideAxis, groundUp), float3(1.0f, 0.0f, 0.0f));
    const float3 fwdAxis = cross(sideAxis, groundUp);

    // Smooth continuous wind via shear on the vertical Z axis + honest PrevTransform for NRD ReBLUR.
    const float2 windDir = WindDir.xy;
    const float time = CameraPos.w;
    // Keep phase fixed in world space when the local wind direction changes.
    const float phase1 = dot(hitPos.xy, float2(0.8f, 0.6f)) * 0.015f;
    const float phase2 = dot(hitPos.xy, float2(0.6f, -0.8f)) * 0.037f + hashCell * 6.2831f;
    const float2 times = float2(time, PrevWindDir.w);
    const float2 gusts = 0.65f * sin(phase1 - times * 1.4f) + 0.35f * sin(phase2 - times * 2.5f);
    const float2 bends = saturate(float2(WindDir.z, PrevWindDir.z)) * (0.025f + 0.035f * gusts);
    const float bend = bends.x;
    const float prevBend = bends.y;
    const float2 prevWindDir = PrevWindDir.xy;

    const float3 windUp = SafeNormalize3(groundUp + float3(windDir * bend, 0.0f), groundUp);
    const float3 flatTarget = SafeNormalize3(float3(trampleDir.x, trampleDir.y, 0.16f), float3(0.0f, 0.0f, 1.0f));
    float3 finalUp = SafeNormalize3(lerp(windUp, flatTarget, trampleAmt * 0.92f), groundUp);
    // [remake][grasscover] Winter: slight snow/wind lean, never buried under the terrain.
    const float winterFlatten = saturate(SeasonParams.y);
    if (winterFlatten > 0.001f)
    {
        const float3 winterUp = SafeNormalize3(groundUp + float3(windDir * (0.14f * winterFlatten), -0.10f * winterFlatten), groundUp);
        finalUp = SafeNormalize3(lerp(finalUp, winterUp, 0.65f * winterFlatten), groundUp);
        scaleZ *= 1.0f - 0.22f * winterFlatten;
    }
    const float squashZ = lerp(1.0f, 0.38f, trampleAmt);

    float2 prevTrampleDir;
    float prevTrampleAmt;
    EvalTrample(hitPos, cellAngle, PrevTrampleActors, TrampleActorCount, prevTrampleDir, prevTrampleAmt);
    const float3 prevWindUp = SafeNormalize3(groundUp + float3(prevWindDir * prevBend, 0.0f), groundUp);
    const float3 prevFlatTarget = SafeNormalize3(float3(prevTrampleDir.x, prevTrampleDir.y, 0.16f), float3(0.0f, 0.0f, 1.0f));
    const float3 prevFinalUp = SafeNormalize3(lerp(prevWindUp, prevFlatTarget, prevTrampleAmt * 0.92f), groundUp);
    const float prevSquashZ = lerp(1.0f, 0.38f, prevTrampleAmt);
    // [remake] Reject non-finite or degenerate transforms instead of emitting NaN instance matrices.
    if (!isfinite(scaleXY) || !isfinite(scaleZ) || scaleXY <= 0.0f || scaleZ <= 0.0f)
    {
        WriteRejected(slot);
        return;
    }

    const float3 axisX = sideAxis * scaleXY;
    const float3 axisY = fwdAxis * scaleXY;
    const float3 axisZ = finalUp * (scaleZ * squashZ);
    const float3 prevAxisZ = prevFinalUp * (scaleZ * prevSquashZ);

    const float3 row0 = float3(axisX.x, axisY.x, axisZ.x);
    const float3 row1 = float3(axisX.y, axisY.y, axisZ.y);
    const float3 row2 = float3(axisX.z, axisY.z, axisZ.z);

    // Static 3D archetype strictly from worldCell: 0..3 near ring, 4..5 mid/far LOD rings.
    const uint templateIdx = (isMidRing || isFarRing)
        ? (4u + (HashU32(h ^ 0x27d4eb2fu) & 1u))
        : (HashU32(h ^ 0x27d4eb2fu) & 3u);

    const uint off = slot * 64u;
    InstanceDescs.Store4(off + 0u, uint4(asuint(row0.x), asuint(row0.y), asuint(row0.z), asuint(hitPos.x)));
    InstanceDescs.Store4(off + 16u, uint4(asuint(row1.x), asuint(row1.y), asuint(row1.z), asuint(hitPos.y)));
    InstanceDescs.Store4(off + 32u, uint4(asuint(row2.x), asuint(row2.y), asuint(row2.z), asuint(hitPos.z)));
    // D3D12_RAYTRACING_INSTANCE_DESC: offset 48 = InstanceID (24 bit) | InstanceMask (8 bit),
    // offset 52 = InstanceContributionToHitGroupIndex (24 bit) | Flags (8 bit), offset 56 = BLAS address.
    const uint instanceId = (GRASS_COVER_INSTANCE_ID_BASE + slot) & 0xFFFFFFu;
    InstanceDescs.Store(off + 48u, instanceId | (0x10u << 24));
    // [remake] Ring 2 (> 88 m): FORCE_OPAQUE (0x4) skips the alpha-test loop on the far carpet.
    const uint instanceFlags = isFarRing ? 0x4u : 0u;
    InstanceDescs.Store(off + 52u, instanceFlags << 24);
    InstanceDescs.Store2(off + 56u, TemplateData[templateIdx].xy);

    GrassCoverMeta meta = (GrassCoverMeta)0;
    meta.Transform[0] = float4(row0, hitPos.x);
    meta.Transform[1] = float4(row1, hitPos.y);
    meta.Transform[2] = float4(row2, hitPos.z);
    meta.PrevTransform[0] = float4(axisX.x, axisY.x, prevAxisZ.x, hitPos.x);
    meta.PrevTransform[1] = float4(axisX.y, axisY.y, prevAxisZ.y, hitPos.y);
    meta.PrevTransform[2] = float4(axisX.z, axisY.z, prevAxisZ.z, hitPos.z);
    // [remake][grasscover] Seasonal north-tundra palette: 3 ecotypes blended by curvature + macro noise,
    // authored in sRGB and converted to Linear exactly once. Tint.rgb = linear tip albedo.
    const float3 cSedge = TundraLinear(BlendSeason(float3(0.435f, 0.463f, 0.282f), float3(0.369f, 0.427f, 0.231f), float3(0.596f, 0.533f, 0.267f), float3(0.482f, 0.459f, 0.384f)));
    const float3 cStraw = TundraLinear(BlendSeason(float3(0.588f, 0.514f, 0.357f), float3(0.573f, 0.537f, 0.361f), float3(0.647f, 0.541f, 0.322f), float3(0.553f, 0.525f, 0.455f)));
    const float3 cShrub = TundraLinear(BlendSeason(float3(0.494f, 0.424f, 0.329f), float3(0.400f, 0.416f, 0.263f), float3(0.557f, 0.267f, 0.165f), float3(0.416f, 0.376f, 0.345f)));
    const float3 cLichen = TundraLinear(BlendSeason(float3(0.659f, 0.659f, 0.604f), float3(0.745f, 0.749f, 0.659f), float3(0.714f, 0.698f, 0.612f), float3(0.749f, 0.761f, 0.745f)));
    const float lichenNoise = ValueNoise2D(hitPos.xy / 310.0f + float2(5.1f, 9.3f));
    const float shrubNoise = ValueNoise2D(hitPos.xy / 430.0f + float2(11.7f, 2.9f));
    float wLichen = saturate(convex * 0.85f + saturate(lichenNoise - 0.68f) * 0.70f);
    wLichen *= 1.0f - 0.40f * SeasonWeights.w;
    float wShrub = saturate(convex * 0.65f + (shrubNoise - 0.52f) * 0.80f + 0.15f * convex * (SeasonWeights.z + SeasonWeights.x));
    wShrub *= 1.0f - wLichen;
    float wSedge = saturate(concave * 0.75f + (0.50f - macro) * 1.10f + 0.30f * (SeasonWeights.x + SeasonWeights.z));
    const float ecSum = wSedge + wShrub + wLichen;
    const float wStraw = max(0.0f, 1.0f - ecSum);
    float3 tuftColor = cSedge * wSedge + cStraw * wStraw + cShrub * wShrub + cLichen * wLichen;
    float tintNorm = wSedge + wStraw + wShrub + wLichen;
    if (tintNorm < 1e-3f)
        tuftColor = cStraw;
    else
        tuftColor /= tintNorm;
    const float tintVar = 0.92f + 0.16f * Hash01(h ^ 0xb55a4f09u);
    tuftColor *= tintVar;
    // Lichen patches are low and flat; shrub cushions slightly lower than grass.
    scaleZ *= lerp(1.0f, lerp(0.35f, 0.50f, Hash01(h ^ 0x7f4a7c15u)), saturate(wLichen * 1.6f));
    scaleZ *= lerp(1.0f, 0.78f, saturate(wShrub * 1.2f));
    // [remake][grasscover] Local frost: base by season + altitude above the eye (higher ground freezes earlier).
    const float frostLocal = saturate(SeasonParams.x + saturate((hitPos.z - CameraPos.z) / 3000.0f) * 0.45f);
    const float3 frostColor = TundraLinear(float3(0.784f, 0.812f, 0.831f));
    tuftColor = lerp(tuftColor, frostColor, saturate(frostLocal * 0.55f));
    meta.Tint = float4(max(tuftColor, float3(0.045f, 0.04f, 0.02f)), 1.0f);
    meta.TemplateSlot = TemplateData[templateIdx].z;
    Metas[slot] = meta;
}
