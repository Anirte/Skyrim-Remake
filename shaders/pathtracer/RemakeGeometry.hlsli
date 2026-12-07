// [remake] Э2 — декод геометрии хита (inline RayQuery, без payload/AnyHit).
//
// Написано с нуля. Читает ТОЛЬКО контракты данных interop/* (формат буферов сцены,
// которые наполняет src/Core), а не upstream-функции шейдинга/трейсинга.
// Требует объявленных ресурсов (см. RemakePathTracing.hlsl): Instances, Meshes,
// MeshSlotRemap, Indices[], Vertices[], PropertiesBuffer, Transforms, InstanceTransforms.
#ifndef REMAKE_GEOMETRY_HLSLI
#define REMAKE_GEOMETRY_HLSLI

#include "interop/Mesh.hlsli"
#include "interop/Instance.hlsli"
#include "interop/Transform.hlsli"
#include "interop/Triangle.hlsli"
#include "interop/Vertex.hlsli"
#include "interop/VertexDesc.hlsli"
#include "interop/Properties.hlsli"
#include "interop/Material/Skyrim/LightingMaterialData.hlsli"

#include "pathtracer/RemakeSampling.hlsli"

namespace Remake
{
    // ---- доступ к слотам сцены (формат индирекции CERT: slot | instanceID<<16) ----
    uint RemakeMeshSlot(uint instanceIdx, uint geometryIdx)
    {
        const Instance inst = Instances[NonUniformResourceIndex(instanceIdx)];
        uint safeGeom = (inst.NumGeometry > 1u) ? min(geometryIdx, inst.NumGeometry - 1u) : 0u;
        uint slot = min(inst.FirstGeometryID + safeGeom, Raytracing.NumMeshes);
        return MeshSlotRemap.Load(slot * 4) & 0xFFFF;
    }

    Properties RemakeProperties(uint meshSlot)
    {
        return PropertiesBuffer.Load<Properties>(meshSlot * sizeof(Properties));
    }

    // ---- индексы (16-бит, произвольное выравнивание) ----
    Triangle RemakeTriangle(in Mesh mesh, uint primIdx)
    {
        const uint addr = mesh.IndexOffset + min(primIdx, (uint)mesh.NumTriangles - 1u) * 6u;
        const uint aligned = addr & ~3u;
        const uint d0 = Indices[NonUniformResourceIndex(mesh.IndexID)].Load(aligned);
        const uint d1 = Indices[NonUniformResourceIndex(mesh.IndexID)].Load(aligned + 4u);

        Triangle tri;
        if ((addr & 2u) == 0)
        {
            tri.x = (uint16_t)(d0 & 0xFFFF);
            tri.y = (uint16_t)(d0 >> 16);
            tri.z = (uint16_t)(d1 & 0xFFFF);
        }
        else
        {
            tri.x = (uint16_t)(d0 >> 16);
            tri.y = (uint16_t)(d1 & 0xFFFF);
            tri.z = (uint16_t)(d1 >> 16);
        }
        return tri;
    }

    // ---- вершины (half/full precision, packed byte4 snorm) ----
    float4 DecodeSNorm4(uint packed)
    {
        const float4 v = float4(
            (float)((packed >>  0) & 0xFF),
            (float)((packed >>  8) & 0xFF),
            (float)((packed >> 16) & 0xFF),
            (float)((packed >> 24) & 0xFF));
        return v * (1.0f / 255.0f) * 2.0f - 1.0f;
    }

    Vertex RemakeVertex(in Mesh mesh, uint vertexIdx)
    {
        Vertex v = (Vertex)0;
        const VertexDesc desc = mesh.VertexDesc;
        const uint stride = (uint)desc.GetVertexSize();
        const uint base = mesh.VertexOffset + min(vertexIdx, (uint)mesh.NumVertices - 1u) * stride;
        ByteAddressBuffer vb = Vertices[NonUniformResourceIndex(mesh.VertexID)];

        float4 nrm4 = 0, bin4 = 0;

        if (desc.HasFlag(VertexFlags::Vertex))
        {
            const uint off = base + desc.GetAttributeOffset(VertexAttribute::Position);
            float4 pos;
            if (desc.HasFlag(VertexFlags::FullPrec))
            {
                pos = asfloat(vb.Load4(off));
            }
            else
            {
                const uint2 p = vb.Load2(off);
                pos = float4(f16tof32(p.x & 0xFFFF), f16tof32(p.x >> 16),
                             f16tof32(p.y & 0xFFFF), f16tof32(p.y >> 16));
            }
            v.Position = pos.xyz;

            if (desc.HasFlag(VertexFlags::Normal))
            {
                nrm4 = DecodeSNorm4(vb.Load(base + desc.GetAttributeOffset(VertexAttribute::Normal)));
                const float3 N = normalize(nrm4.xyz);
                v.Normal = (half3)N;

                if (desc.HasFlag(VertexFlags::Tangent))
                {
                    bin4 = DecodeSNorm4(vb.Load(base + desc.GetAttributeOffset(VertexAttribute::Binormal)));
                    float3 B = normalize(bin4.xyz - N * dot(N, bin4.xyz));
                    v.Bitangent = (half3)B;
                    // w-компоненты position/normal/binormal хранят тангенс
                    float3 T = float3(pos.w, nrm4.w, bin4.w);
                    v.Tangent = (half3)normalize(T - N * dot(N, T));
                }
            }
        }

        if (desc.HasFlag(VertexFlags::UV))
        {
            const uint p = vb.Load(base + desc.GetAttributeOffset(VertexAttribute::Texcoord0));
            v.Texcoord0 = half2(f16tof32(p & 0xFFFF), f16tof32(p >> 16));
        }

        if (desc.HasFlag(VertexFlags::Colors))
        {
            const uint p = vb.Load(base + desc.GetAttributeOffset(VertexAttribute::Color));
            v.Color.x = (p >>  0) & 0xFF;
            v.Color.y = (p >>  8) & 0xFF;
            v.Color.z = (p >> 16) & 0xFF;
            v.Color.w = (p >> 24) & 0xFF;
        }

        if (desc.HasFlag(VertexFlags::LandData))
        {
            const uint off = base + desc.GetAttributeOffset(VertexAttribute::LandData);
            const uint p0 = vb.Load(off);
            const uint p1 = vb.Load(off + 4);
            v.LandBlend0.x = (p0 >>  0) & 0xFF;
            v.LandBlend0.y = (p0 >>  8) & 0xFF;
            v.LandBlend0.z = (p0 >> 16) & 0xFF;
            v.LandBlend0.w = (p0 >> 24) & 0xFF;
            v.LandBlend1.x = (p1 >>  0) & 0xFF;
            v.LandBlend1.y = (p1 >>  8) & 0xFF;
            v.LandBlend1.z = (p1 >> 16) & 0xFF;
            v.LandBlend1.w = (p1 >> 24) & 0xFF;
        }
        return v;
    }

    // ---- интерполяция по барицентрике ----
    float3 RemakeBary(float2 bary)
    {
        return float3(1.0f - bary.x - bary.y, bary.x, bary.y);
    }

    float3 Interp3(float3 a, float3 b, float3 c, float3 w)
    {
        return a * w.x + b * w.y + c * w.z;
    }
    float2 Interp2(float2 a, float2 b, float2 c, float3 w)
    {
        return a * w.x + b * w.y + c * w.z;
    }
    float4 Interp4(float4 a, float4 b, float4 c, float3 w)
    {
        return a * w.x + b * w.y + c * w.z;
    }

    // Полная информация о хите: меши, трансформы, интерполированные вершины.
    struct HitInfo
    {
        Mesh      mesh;
        Instance  instance;
        Transform xform;
        Properties props;
        uint      meshSlot;
        Vertex    v0, v1, v2;
        float3    bary;
        float3    positionWS;
        float2    uv;
        float3    normalWS;
        float3    tangentWS;
        float3    bitangentWS;
        float4    color;      // /255, RGBA (vertex paint)
        float4    land0, land1;
        float     hitT;
    };

    // Разрешает хит RayQuery в world-space данные. Мировая позиция берётся из
    // интерполяции вершин (точнее, чем origin + T*D при T-precision).
    // Шаблон по флагам: принимает любой RayQuery<FLAGS> (primary/shadow/т.д.).
    template<uint FLAGS>
    bool ResolveHit(RayQuery<FLAGS> q, float3 rayOrigin, float3 rayDir, out HitInfo h)
    {
        h = (HitInfo)0;
        uint instIdx = q.CommittedInstanceIndex();
        uint geomIdx = q.CommittedGeometryIndex();
        uint primIdx = q.CommittedPrimitiveIndex();

        h.instance = Instances[NonUniformResourceIndex(instIdx)];
        h.meshSlot = RemakeMeshSlot(instIdx, geomIdx);
        h.mesh = Meshes[NonUniformResourceIndex(h.meshSlot)];
        h.props = RemakeProperties(h.meshSlot);

        if (h.mesh.Type == MeshType::MergedInstance)
        {
            const uint perInst = max((uint)h.mesh.NumTriangles, 1u);
            uint inst = primIdx / perInst;
            primIdx -= inst * perInst;
            h.xform = InstanceTransforms[NonUniformResourceIndex(h.mesh.InstanceTransformBase + inst)];
        }
        else
        {
            h.xform = Transforms[NonUniformResourceIndex(h.mesh.MeshID)];
        }

        Triangle tri = RemakeTriangle(h.mesh, primIdx);
        h.v0 = RemakeVertex(h.mesh, tri.x);
        h.v1 = RemakeVertex(h.mesh, tri.y);
        h.v2 = RemakeVertex(h.mesh, tri.z);

        h.bary = RemakeBary(q.CommittedTriangleBarycentrics());

        const float3 p0 = mul(h.xform.Transform, float4(h.v0.Position, 1.0));
        const float3 p1 = mul(h.xform.Transform, float4(h.v1.Position, 1.0));
        const float3 p2 = mul(h.xform.Transform, float4(h.v2.Position, 1.0));
        h.positionWS = Interp3(p0, p1, p2, h.bary);

        h.uv = Interp2(h.v0.Texcoord0, h.v1.Texcoord0, h.v2.Texcoord0, h.bary);

        const float3 n0 = mul((float3x3)h.xform.Transform, (float3)h.v0.Normal);
        const float3 n1 = mul((float3x3)h.xform.Transform, (float3)h.v1.Normal);
        const float3 n2 = mul((float3x3)h.xform.Transform, (float3)h.v2.Normal);
        h.normalWS = normalize(Interp3(n0, n1, n2, h.bary));

        const float3 t0 = mul((float3x3)h.xform.Transform, (float3)h.v0.Tangent);
        const float3 t1 = mul((float3x3)h.xform.Transform, (float3)h.v1.Tangent);
        const float3 t2 = mul((float3x3)h.xform.Transform, (float3)h.v2.Tangent);
        h.tangentWS = normalize(Interp3(t0, t1, t2, h.bary));

        const float3 b0 = mul((float3x3)h.xform.Transform, (float3)h.v0.Bitangent);
        const float3 b1 = mul((float3x3)h.xform.Transform, (float3)h.v1.Bitangent);
        const float3 b2 = mul((float3x3)h.xform.Transform, (float3)h.v2.Bitangent);
        h.bitangentWS = normalize(Interp3(b0, b1, b2, h.bary));

        h.color = Interp4((float4)h.v0.Color, (float4)h.v1.Color, (float4)h.v2.Color, h.bary) / 255.0f;
        h.land0 = Interp4((float4)h.v0.LandBlend0, (float4)h.v1.LandBlend0, (float4)h.v2.LandBlend0, h.bary);
        h.land1 = Interp4((float4)h.v0.LandBlend1, (float4)h.v1.LandBlend1, (float4)h.v2.LandBlend1, h.bary);

        h.hitT = q.CommittedRayT();
        // Нормаль треугольника из мировых позиций (устойчиво к вырожденным vertex normals)
        h.normalWS = length(h.normalWS) > 0.5f ? h.normalWS : normalize(cross(p1 - p0, p2 - p0));
        return true;
    }

    // Face normal (геометрическая) — для backface и ray offset.
    float3 FaceNormal(in HitInfo h)
    {
        const float3 p0 = mul(h.xform.Transform, float4(h.v0.Position, 1.0));
        const float3 p1 = mul(h.xform.Transform, float4(h.v1.Position, 1.0));
        const float3 p2 = mul(h.xform.Transform, float4(h.v2.Position, 1.0));
        return normalize(cross(p1 - p0, p2 - p0));
    }

    // Alpha-test: возвращает покрытие [0,1] (1 = непрозрачно).
    // OMM-ready: когда аппаратные opacity micromaps покрывают геометрию (OmmManager),
    // этот путь будет пропускаться флагом RAY_FLAG_FORCE_OPAQUE — без изменений логики.
    float HitOpacity(in HitInfo h, float mipLevel)
    {
        float alpha = 1.0f;
        if ((h.props.AlphaFlags & (AlphaFlags::Test | AlphaFlags::Blend)) == 0)
            return alpha;

        const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(h.mesh.GetMaterialOffset());
        if (mat.DiffuseTexture != 0xFFFFu)
        {
            Texture2D tex = Textures[NonUniformResourceIndex(mat.DiffuseTexture)];
            alpha = tex.SampleLevel(DefaultSampler, mat.TexCoord(h.uv), mipLevel).a;
        }
        alpha *= mat.MaterialAlpha * h.props.Alpha;
        if ((h.props.ShaderFlags & ShaderFlags::kVertexAlpha) && !(h.props.ShaderFlags & ShaderFlags::kTreeAnim))
            alpha *= h.color.a;
        return alpha;
    }
}

#endif // REMAKE_GEOMETRY_HLSLI