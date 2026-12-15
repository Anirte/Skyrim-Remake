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
#include "interop/Material/Skyrim/EffectMaterialData.hlsli" // [remake] E2 effect (sprite) alpha for blend/additive planes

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

    // [remake][RTXMG] Cluster BLAS reorders triangles inside <=256-tri CLAS clusters
    // and tags each cluster with geometryIndex = globalClusterId + 1. Remap local
    // cluster triangle index back to the original mesh triangle index.
    uint RemakeClusterPrim(Instance inst, uint geomIdx, uint primIdx)
    {
        if (inst.NumGeometry == 1u && geomIdx > 0u)
        {
            const uint triOffset = ClusterTriOffsets[geomIdx - 1u];
            return ClusterTriMap[triOffset + primIdx];
        }
        return primIdx;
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

    // [remake] unpack a packed half2 pair into float4 (bone quaternion stream)
    float4 UnpackHalf4(uint2 packed)
    {
        return float4(f16tof32(packed.x & 0xFFFF), f16tof32(packed.x >> 16),
                      f16tof32(packed.y & 0xFFFF), f16tof32(packed.y >> 16));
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
        const uint safeVtx = min(vertexIdx, (uint)mesh.NumVertices - 1u); // [remake] shared clamp for static + dynamic position reads
        const uint base = mesh.VertexOffset + safeVtx * stride;
        ByteAddressBuffer vb = Vertices[NonUniformResourceIndex(mesh.VertexID)];

        float4 nrm4 = 0, bin4 = 0;

        float4 pos = 0;
        const bool hasPosition = desc.HasFlag(VertexFlags::Vertex); // [remake]
        if (hasPosition)
        {
            const uint off = base + desc.GetAttributeOffset(VertexAttribute::Position);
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
        }

        // Dynamic positions are independent of the static vertex-position attribute.
        if (mesh.Type == MeshType::Dynamic)
            v.Position = DynamicPositions[NonUniformResourceIndex(mesh.DynamicID)][safeVtx].xyz;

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
                // [remake] Recover tangent handedness when the position stream is absent.
                float3 T = float3(pos.w, nrm4.w, bin4.w);
                if (!hasPosition)
                {
                    const float3 Tapprox = float3(0.0f, nrm4.w, bin4.w);
                    const float3 Tortho = cross(B, N);
                    T = Tortho * ((dot(Tapprox, Tortho) < 0.0f) ? -1.0f : 1.0f);
                }
                T = T - N * dot(N, T);
                v.Tangent = (half3)((dot(T, T) > 1e-8f) ? normalize(T) : normalize(cross(B, N)));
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
        float3    tint;       // [remake][grasscover] biome tint of a spawned tuft (1,1,1 otherwise)
        float4    land0, land1;
        float     hitT;
        float3    prevLocalPos; // [remake] previous-frame local position for motion vectors
        float4    boneQuat;     // [remake] interpolated skin bone rotation for model-space normal maps
    };

    // Разрешает хит RayQuery в world-space данные. Мировая позиция берётся из
    // интерполяции вершин (точнее, чем origin + T*D при T-precision).
    // Шаблон по флагам: принимает любой RayQuery<FLAGS> (primary/shadow/т.д.).
    template<uint FLAGS>
    bool ResolveHit(RayQuery<FLAGS> q, float3 rayOrigin, float3 rayDir, out HitInfo h)
    {
        h = (HitInfo)0;
        h.tint = float3(1.0f, 1.0f, 1.0f);
        uint primIdx = q.CommittedPrimitiveIndex();

        // [remake][grasscover] GPU-spawned tufts carry their own world transform and template slot.
        const uint committedId = q.CommittedInstanceID();
        if (committedId >= GRASS_COVER_INSTANCE_ID_BASE)
        {
            const GrassCoverMeta gm = GrassCoverMetas[min(committedId - GRASS_COVER_INSTANCE_ID_BASE, GRASS_COVER_MAX_INSTANCES - 1u)];
            const uint slot = min(gm.TemplateSlot, Raytracing.NumMeshes);
            h.mesh = Meshes[NonUniformResourceIndex(slot)];
            h.instance = (Instance)0;
            h.instance.Transform = float3x4(1.0f, 0.0f, 0.0f, 0.0f,
                                            0.0f, 1.0f, 0.0f, 0.0f,
                                            0.0f, 0.0f, 1.0f, 0.0f);
            h.instance.PrevTransform = h.instance.Transform;
            h.xform = (Transform)0;
            h.xform.Transform = gm.Transform;
            h.xform.PrevTransform = gm.PrevTransform;
            h.meshSlot = h.mesh.MeshID;
            h.instanceID = committedId;
            h.geometrySlot = slot;
            h.props = RemakeProperties(h.meshSlot);
            // [remake][grasscover] Physical floor: unlit tufts under the sky must not read blue-black.
            h.tint = max(gm.Tint.rgb, float3(0.06f, 0.05f, 0.025f));
        }
        else
        {
        // [remake] CommittedInstanceID, а не Index: Index — это слот в BLAS-буфере
        // инстансов TLAS, а наши данные (Instances/MeshSlotRemap) индексируются именно ID.
        const uint instIdx = min(q.CommittedInstanceID(), Raytracing.NumInstances);
        const uint geomIdx = q.CommittedGeometryIndex();
        primIdx = q.CommittedPrimitiveIndex();

        h.instance = Instances[NonUniformResourceIndex(instIdx)];
        // [remake] geometrySlot — индекс в Meshes[], meshSlot (MeshID) — индекс в
        // PropertiesBuffer/Transforms. Раньше одно использовалось для другого.
        const uint geometrySlot = RemakeMeshSlot(instIdx, geomIdx);
        h.mesh = Meshes[NonUniformResourceIndex(geometrySlot)];
        primIdx = RemakeClusterPrim(h.instance, geomIdx, primIdx);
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
        } // [remake][grasscover] end of the scene-instance path

        Triangle tri = RemakeTriangle(h.mesh, primIdx);
        h.v0 = RemakeVertex(h.mesh, tri.x);
        h.v1 = RemakeVertex(h.mesh, tri.y);
        h.v2 = RemakeVertex(h.mesh, tri.z);

        h.bary = RemakeBary(q.CommittedTriangleBarycentrics());

        // [remake] previous-frame positions: DynamicMesh keeps [current | previous] halves
        // in the same DynamicPositions buffer; other meshes reuse the live vertices.
        if (h.mesh.Type == MeshType::Dynamic)
        {
            StructuredBuffer<float4> dynPos = DynamicPositions[NonUniformResourceIndex(h.mesh.DynamicID)];
            const uint basePrev = (uint)h.mesh.NumVertices;
            const float3 pp0 = dynPos[basePrev + min((uint)tri.x, basePrev - 1u)].xyz;
            const float3 pp1 = dynPos[basePrev + min((uint)tri.y, basePrev - 1u)].xyz;
            const float3 pp2 = dynPos[basePrev + min((uint)tri.z, basePrev - 1u)].xyz;
            h.prevLocalPos = Interp3(pp0, pp1, pp2, h.bary);
        }
        else if (h.mesh.Type == MeshType::Skinned || h.mesh.Type == MeshType::TreeAnim)
        {
            // [remake] skinned/tree-animated meshes publish last-frame positions into PrevPositions
            StructuredBuffer<float3> prevVertices = PrevPositions[NonUniformResourceIndex(h.mesh.VertexID)];
            const uint maxVtx = max((uint)h.mesh.NumVertices, 1u) - 1u;
            const float3 pp0 = prevVertices[min((uint)tri.x, maxVtx)];
            const float3 pp1 = prevVertices[min((uint)tri.y, maxVtx)];
            const float3 pp2 = prevVertices[min((uint)tri.z, maxVtx)];
            // Zero-filled buffer (first frame / unskinned slot) must not produce garbage motion.
            const float prevValid = dot(pp0, pp0) + dot(pp1, pp1) + dot(pp2, pp2);
            if (prevValid > 1e-4f && isfinite(prevValid))
                h.prevLocalPos = Interp3(pp0, pp1, pp2, h.bary);
            else
                h.prevLocalPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
        }
        else
        {
            h.prevLocalPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
        }

        // [remake] model-space normal maps on skinned/dynamic meshes need the bone
        // rotation: the map normal lives in bone space, Vertices[] carries a packed
        // half4 quaternion per vertex right after the vertex data (stride 8 bytes).
        if ((h.props.ShaderFlags & ShaderFlags::kModelSpaceNormals) != 0u &&
            (h.mesh.Type == MeshType::Skinned || h.mesh.Type == MeshType::Dynamic))
        {
            const uint baseQuat = h.mesh.VertexOffset +
                (uint)h.mesh.VertexDesc.GetVertexSize() * (uint)h.mesh.NumVertices;
            const ByteAddressBuffer qvb = Vertices[NonUniformResourceIndex(h.mesh.VertexID)];
            const uint maxIdx = max((uint)h.mesh.NumVertices, 1u) - 1u;

            float4 q0 = UnpackHalf4(qvb.Load2(baseQuat + min((uint)tri.x, maxIdx) * 8u));
            float4 q1 = UnpackHalf4(qvb.Load2(baseQuat + min((uint)tri.y, maxIdx) * 8u));
            float4 q2 = UnpackHalf4(qvb.Load2(baseQuat + min((uint)tri.z, maxIdx) * 8u));

            // Align quaternion hemispheres using the full 4D dot product before blending.
            // A quaternion and its negation encode the same rotation, but blending
            // opposite signs can cancel their contributions.
            if (dot(q1, q0) < 0.0f) q1 = -q1;
            if (dot(q2, q0) < 0.0f) q2 = -q2;

            const float4 q = Interp4(q0, q1, q2, h.bary);
            // [remake] Normalize with the full 4D length squared; the xyz-only length
            // underestimates |q| and left the quaternion unnormalized (scale drift).
            const float qLen2 = dot(q, q);
            if (qLen2 > 0.25f && isfinite(qLen2))
            {
                h.boneQuat = q * rsqrt(qLen2);
            }
            else
            {
                h.boneQuat = float4(0.0f, 0.0f, 0.0f, 1.0f);
            }
        }
        else
        {
            h.boneQuat = float4(0.0f, 0.0f, 0.0f, 1.0f);
        }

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
        h.color.rgb *= h.tint;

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
    // [remake] E2 candidate alpha for EVERY translucent Skyrim material, not only
    // AlphaFlags::Test. Skyrim encodes four different transparency styles and each one
    // must resolve differently inside a path tracer:
    //   Test        - binary cutout, no path through the texel (leaves, fences, hair).
    //   Blend       - stochastic cutout against a per-sample threshold (glass, cloth).
    //   Transmission- stochastic cutout as well, unless the shader is a true refraction
    //                 surface (kRefraction): that pane must be resolved, not stochastically
    //                 dropped, otherwise window glass flickers between frames.
    //   Additive    - glow/mist/spray planes add light; they are NOT occluders, so a ray
    //                 must never commit on them (a committed quad produced the solid
    //                 colored squares over water and river banks).
    // stochasticU is a uniform random number in [0,1): NextFloat(rng) for camera and
    // bounce rays, a fixed 0.5 for shadow rays (temporally stable, noise-free shadows).
    bool EvaluateCandidateAlpha(uint instID, uint geomIdx, uint primIdx, float2 bary, float mipLevel, bool skipWater, float stochasticU)
    {
        if (instID >= GRASS_COVER_INSTANCE_ID_BASE)
            return true;
        const uint safeInst = min(instID, Raytracing.NumInstances);
        const Instance inst = Instances[NonUniformResourceIndex(safeInst)];
        const Mesh mesh = Meshes[NonUniformResourceIndex(RemakeMeshSlot(safeInst, geomIdx))];

        const Properties props = RemakeProperties(mesh.MeshID);
        const MaterialBaseData baseMat = Materials[0].Load<MaterialBaseData>(mesh.GetMaterialOffset());

        if (baseMat.Type == Type::Water)
            return !skipWater;

        // [remake] Blend-only eye alpha is not geometric coverage.
        if (baseMat.Type == Type::Lighting && baseMat.Feature == Feature::kEye &&
            (props.AlphaFlags & AlphaFlags::Test) == 0u)
            return true;

        const uint16_t aFlags = props.AlphaFlags;

        // [remake] Additive planes (glow, mist, spray, fake volume walls) never block a
        // path-traced ray: committing them turned water/shore geometry into flat quads.
        if ((aFlags & AlphaFlags::Additive) != 0u)
            return false;

        const bool hasTest  = (aFlags & AlphaFlags::Test) != 0u;
        const bool hasBlend = (aFlags & AlphaFlags::Blend) != 0u;
        const bool hasTrans = (aFlags & AlphaFlags::Transmission) != 0u;
        const bool isRefract = (props.ShaderFlags & ShaderFlags::kRefraction) != 0u;
        const bool needAlpha = hasTest || hasBlend || (hasTrans && !isRefract);
        if (!needAlpha)
            return true;

        uint localPrim = RemakeClusterPrim(inst, geomIdx, primIdx);
        if (mesh.Type == MeshType::MergedInstance)
            localPrim = localPrim % max((uint)mesh.NumTriangles, 1u);

        const Triangle tri = RemakeTriangle(mesh, localPrim);
        const float3 w = RemakeBary(bary);
        const float2 uv = baseMat.TexCoord(Interp2(
            RemakeVertexUV(mesh, tri.x),
            RemakeVertexUV(mesh, tri.y),
            RemakeVertexUV(mesh, tri.z), w));

        float alpha = 1.0f;

        if (baseMat.Type == Type::DistantTree)
        {
            // Tree LOD is a single atlas slice; its alpha channel is the cutout.
            const DistantTreeMaterialData tree = Materials[0].Load<DistantTreeMaterialData>(mesh.GetMaterialOffset());
            if (tree.TreeLODAtlas != 0xFFFFu)
                alpha *= Textures[NonUniformResourceIndex(tree.TreeLODAtlas)].SampleLevel(DefaultSampler, uv, mipLevel).a;
        }
        else if (baseMat.Type == Type::Effect)
        {
            // EffectMaterialData derives from MaterialBaseData, NOT from LightingMaterialData:
            // reading it as lighting pulled garbage into alpha (and vice versa).
            const EffectMaterialData fx = Materials[0].Load<EffectMaterialData>(mesh.GetMaterialOffset());
            alpha *= (float)fx.BaseColor.a;
            if (fx.SourceTexture != 0xFFFFu)
                alpha *= Textures[NonUniformResourceIndex(fx.SourceTexture)].SampleLevel(DefaultSampler, uv, mipLevel).a;
        }
        else
        {
            // Lighting / Grass / everything else that carries a diffuse texture.
            const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(mesh.GetMaterialOffset());
            alpha *= (float)mat.MaterialAlpha;
            if (mat.DiffuseTexture != 0xFFFFu)
            {
                // [remake] Grass billboards tile across the whole cell: a wrap sampler
                // smears the neighbouring blades into the cutout, so clamp them. The
                // sampler must be a literal per call site (a local SamplerState selected
                // at runtime is rejected by DXC: "local resource not guaranteed to map
                // to unique global resource").
                if (baseMat.Type == Type::Grass)
                    alpha *= Textures[NonUniformResourceIndex(mat.DiffuseTexture)].SampleLevel(ClampSampler, uv, mipLevel).a;
                else
                    alpha *= Textures[NonUniformResourceIndex(mat.DiffuseTexture)].SampleLevel(DefaultSampler, uv, mipLevel).a;
            }
        }

        alpha *= (float)props.Alpha * (float)inst.Alpha;

        if ((props.ShaderFlags & ShaderFlags::kVertexAlpha) && !(props.ShaderFlags & ShaderFlags::kTreeAnim))
        {
            const float a0 = RemakeVertexAlpha(mesh, tri.x);
            const float a1 = RemakeVertexAlpha(mesh, tri.y);
            const float a2 = RemakeVertexAlpha(mesh, tri.z);
            alpha *= a0 * w.x + a1 * w.y + a2 * w.z;
        }

        // [remake] Soften cutout threshold on two-sided foliage so thin 1-2px twigs stay connected
        // (matches the OmmManager GPU bake cutoff).
        const float effectiveThreshold = ((props.ShaderFlags & ShaderFlags::kTwoSided) != 0u)
            ? min((float)props.AlphaThreshold, 0.35f)
            : (float)props.AlphaThreshold;
        if (hasTest && alpha < effectiveThreshold)
            return false;

        // [remake] Stochastic cutout for blended/transmissive surfaces: no blending
        // hardware exists in a ray tracer, so the coverage becomes a random decision
        // that the denoiser integrates over frames.
        if ((hasBlend || (hasTrans && !isRefract)) && alpha <= stochasticU)
            return false;

        return true;
    }
}

#endif // REMAKE_GEOMETRY_HLSLI