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
#include "interop/Material/Skyrim/DistantTreeMaterialData.hlsli"

#include "pathtracer/RemakeSampling.hlsli"

namespace Remake
{
    // ---- доступ к слотам сцены (формат индирекции CERT: slot | instanceID<<16) ----
    uint RemakeMeshSlot(uint instanceIdx, uint geometryIdx)
    {
        // [remake] instanceIdx приходит из RayQuery и может быть больше NumInstances
        // (BUY-слот BLAS'а) — обязан быть зажат, иначе чтение мусора -> «белая» геометрия.
        const Instance inst = Instances[NonUniformResourceIndex(min(instanceIdx, Raytracing.NumInstances))];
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
        else
        {
            // [remake] нет цвета вершин — нейтральный БЕЛЫЙ (255), иначе модуляция
            // альбедо нулём гасит материал целиком.
            v.Color.x = 255u;
            v.Color.y = 255u;
            v.Color.z = 255u;
            v.Color.w = 255u;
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
        uint      instanceID;    // [probe] clamped CommittedInstanceID
        uint      geometrySlot;  // [probe] index into Meshes[] after remap
        Vertex    v0, v1, v2;
        float3    bary;
        float3    positionWS;
        float3    faceNormalWS;
        float2    uv;
        float3    normalWS;
        float3    tangentWS;
        float3    bitangentWS;
        float4    color;      // [0..1] RGBA (vertex paint, unpack())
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
        // [remake] CommittedInstanceID, а не Index: Index — это слот в BLAS-буфере
        // инстансов TLAS, а наши данные (Instances/MeshSlotRemap) индексуются именно ID.
        const uint instIdx = min(q.CommittedInstanceID(), Raytracing.NumInstances);
        const uint geomIdx = q.CommittedGeometryIndex();
        uint primIdx = q.CommittedPrimitiveIndex();

        h.instance = Instances[NonUniformResourceIndex(instIdx)];
        // [remake] geometrySlot — индекс в Meshes[], meshSlot (MeshID) — индекс в
        // PropertiesBuffer/Transforms. Раньше одно использовалось для другого.
        const uint geometrySlot = RemakeMeshSlot(instIdx, geomIdx);
        h.mesh = Meshes[NonUniformResourceIndex(geometrySlot)];
        h.meshSlot = h.mesh.MeshID;
        h.instanceID = instIdx;
        h.geometrySlot = geometrySlot;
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

        // [remake] полная цепочка: mesh-трансформ, поверх — instance-трансформ.
        const float3x3 objectToWorld3x3 = mul((float3x3)h.instance.Transform, (float3x3)h.xform.Transform);

        const float3 p0 = mul(h.instance.Transform, float4(mul(h.xform.Transform, float4(h.v0.Position, 1.0f)), 1.0f));
        const float3 p1 = mul(h.instance.Transform, float4(mul(h.xform.Transform, float4(h.v1.Position, 1.0f)), 1.0f));
        const float3 p2 = mul(h.instance.Transform, float4(mul(h.xform.Transform, float4(h.v2.Position, 1.0f)), 1.0f));
        h.positionWS = Interp3(p0, p1, p2, h.bary);

        const float3 faceN = cross(p1 - p0, p2 - p0);
        const float faceLenSq = dot(faceN, faceN);
        h.faceNormalWS = faceLenSq > 1e-12f ? faceN * rsqrt(faceLenSq) : float3(0.0f, 0.0f, 1.0f);

        h.uv = Interp2(h.v0.Texcoord0, h.v1.Texcoord0, h.v2.Texcoord0, h.bary);

        // Нормали/тангенги: только если они реально есть в вершинном формате,
        // с безопасной нормализацией (иначе NaN -> белые/чёрные полигоны).
        const bool hasNormal = h.mesh.VertexDesc.HasFlag(VertexFlags::Normal);
        if (hasNormal)
        {
            const float3 n0 = mul(objectToWorld3x3, (float3)h.v0.Normal);
            const float3 n1 = mul(objectToWorld3x3, (float3)h.v1.Normal);
            const float3 n2 = mul(objectToWorld3x3, (float3)h.v2.Normal);
            const float3 n = Interp3(n0, n1, n2, h.bary);
            const float nLenSq = dot(n, n);
            h.normalWS = nLenSq > 1e-12f ? n * rsqrt(nLenSq) : h.faceNormalWS;
        }
        else
        {
            h.normalWS = h.faceNormalWS;
        }

        const bool hasTangent = hasNormal && h.mesh.VertexDesc.HasFlag(VertexFlags::Tangent);
        if (hasTangent)
        {
            const float3 t = Interp3(mul(objectToWorld3x3, (float3)h.v0.Tangent),
                                     mul(objectToWorld3x3, (float3)h.v1.Tangent),
                                     mul(objectToWorld3x3, (float3)h.v2.Tangent), h.bary);
            const float3 b = Interp3(mul(objectToWorld3x3, (float3)h.v0.Bitangent),
                                     mul(objectToWorld3x3, (float3)h.v1.Bitangent),
                                     mul(objectToWorld3x3, (float3)h.v2.Bitangent), h.bary);

            float3 T = t - h.normalWS * dot(t, h.normalWS);
            const float tLenSq = dot(T, T);
            if (tLenSq > 1e-12f)
            {
                T *= rsqrt(tLenSq);
                float3 B = b - h.normalWS * dot(b, h.normalWS);
                const float bLenSq = dot(B, B);
                B = bLenSq > 1e-12f ? B * rsqrt(bLenSq) : cross(h.normalWS, T);
                h.tangentWS = T;
                h.bitangentWS = B;
            }
            else
            {
                MakeONB(h.normalWS, h.tangentWS, h.bitangentWS);
            }
        }
        else
        {
            MakeONB(h.normalWS, h.tangentWS, h.bitangentWS);
        }

        // [remake][probe-fix] ubyte4f — это битовые поля (uint x:8); каст (float4) читал
        // их как ОДИН uint (0xFFFFFFFF/255 = 16843010.0), отсюда albedo ~4e16 и
        // выжженный Output=65504. unpack() возвращает нормализованный [0..1] float4.
        if (h.mesh.VertexDesc.HasFlag(VertexFlags::Colors))
            h.color = Interp4((float4)h.v0.Color.unpack(), (float4)h.v1.Color.unpack(), (float4)h.v2.Color.unpack(), h.bary);
        else
            h.color = float4(1.0f, 1.0f, 1.0f, 1.0f);

        h.land0 = Interp4((float4)h.v0.LandBlend0.unpack(), (float4)h.v1.LandBlend0.unpack(), (float4)h.v2.LandBlend0.unpack(), h.bary);
        h.land1 = Interp4((float4)h.v0.LandBlend1.unpack(), (float4)h.v1.LandBlend1.unpack(), (float4)h.v2.LandBlend1.unpack(), h.bary);

        h.hitT = q.CommittedRayT();
        return true;
    }

    // Face normal (геометрическая) — для backface и ray offset.
    float3 FaceNormal(in HitInfo h)
    {
        // [remake] уже посчитана в ResolveHit с учётом instance.Transform.
        return h.faceNormalWS;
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

    // ---- лёгкие читалки для кандидата RayQuery (без полного декода вершины) ----
    float2 RemakeVertexUV(in Mesh mesh, uint vertexIdx)
    {
        const VertexDesc desc = mesh.VertexDesc;
        if (!desc.HasFlag(VertexFlags::UV))
            return float2(0.0f, 0.0f);
        const uint base = mesh.VertexOffset + min(vertexIdx, (uint)mesh.NumVertices - 1u) * (uint)desc.GetVertexSize();
        const uint p = Vertices[NonUniformResourceIndex(mesh.VertexID)].Load(base + desc.GetAttributeOffset(VertexAttribute::Texcoord0));
        return float2(f16tof32(p & 0xFFFF), f16tof32(p >> 16));
    }

    float RemakeVertexAlpha(in Mesh mesh, uint vertexIdx)
    {
        const VertexDesc desc = mesh.VertexDesc;
        if (!desc.HasFlag(VertexFlags::Colors))
            return 1.0f;
        const uint base = mesh.VertexOffset + min(vertexIdx, (uint)mesh.NumVertices - 1u) * (uint)desc.GetVertexSize();
        const uint p = Vertices[NonUniformResourceIndex(mesh.VertexID)].Load(base + desc.GetAttributeOffset(VertexAttribute::Color));
        return (float)((p >> 24) & 0xFF) * (1.0f / 255.0f);
    }

    // [remake] Проверка альфы КАНДИДАТА RayQuery: вызывается ДО коммита хита, чтобы
    // не требовался ручной перезапуск трея (старый путь терял следующие пересечения).
    // Возвращает true — поверхность непрозрачна в этой точке (хит принимаем).
    // skipWater: refracted rays and shadow rays pass THROUGH water surfaces
    // (otherwise waterfalls block the sun and the refracted ray re-hits water).
    bool EvaluateCandidateAlpha(uint instID, uint geomIdx, uint primIdx, float2 bary, float mipLevel, bool skipWater)
    {
        const uint safeInst = min(instID, Raytracing.NumInstances);
        const Instance inst = Instances[NonUniformResourceIndex(safeInst)];
        const Mesh mesh = Meshes[NonUniformResourceIndex(RemakeMeshSlot(safeInst, geomIdx))];

        uint localPrim = primIdx;
        if (mesh.Type == MeshType::MergedInstance)
            localPrim = localPrim % max((uint)mesh.NumTriangles, 1u);

        const Properties props = RemakeProperties(mesh.MeshID);
        const MaterialBaseData baseMat = Materials[0].Load<MaterialBaseData>(mesh.GetMaterialOffset());

        if (baseMat.Type == Type::Water)
            return !skipWater;

        if ((props.AlphaFlags & AlphaFlags::Test) == 0)
            return true;

        const Triangle tri = RemakeTriangle(mesh, localPrim);
        const float3 w = RemakeBary(bary);
        const float2 uv = baseMat.TexCoord(Interp2(
            RemakeVertexUV(mesh, tri.x),
            RemakeVertexUV(mesh, tri.y),
            RemakeVertexUV(mesh, tri.z), w));

        float alpha = 1.0f;
        uint16_t alphaTex = 0xFFFFu;
        if (baseMat.Type == Type::DistantTree)
        {
            const DistantTreeMaterialData tree = Materials[0].Load<DistantTreeMaterialData>(mesh.GetMaterialOffset());
            alphaTex = tree.TreeLODAtlas;
        }
        else
        {
            const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(mesh.GetMaterialOffset());
            alphaTex = mat.DiffuseTexture;
            alpha *= mat.MaterialAlpha;
        }

        if (alphaTex != 0xFFFFu)
            alpha *= Textures[NonUniformResourceIndex(alphaTex)].SampleLevel(DefaultSampler, uv, mipLevel).a;

        alpha *= props.Alpha * inst.Alpha;

        if ((props.ShaderFlags & ShaderFlags::kVertexAlpha) && !(props.ShaderFlags & ShaderFlags::kTreeAnim))
        {
            const float a0 = RemakeVertexAlpha(mesh, tri.x);
            const float a1 = RemakeVertexAlpha(mesh, tri.y);
            const float a2 = RemakeVertexAlpha(mesh, tri.z);
            const float vertexAlpha = a0 * w.x + a1 * w.y + a2 * w.z;
            alpha *= vertexAlpha;
        }

        return alpha >= (float)props.AlphaThreshold;
    }
}

#endif // REMAKE_GEOMETRY_HLSLI