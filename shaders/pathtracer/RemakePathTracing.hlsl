// [remake] Э2 — свой path tracer: compute + inline RayQuery, 1 SPP, выходы под NRD.
// Написан с нуля. Ключевые решения (современный стек, не перенос старого):
//   * inline RayQuery вместо RayGeneration/payload — тот же вход позже примет
//     visibility buffer от meshlet-растера (Э3) и voxel-трейс (Э4);
//   * небо на промахе = Atmosphere SkyView LUT (Hillaire) — фикс чёрного купола;
//   * NEE солнца + shadow ray, дальше 1 bounce с нашим BSDF (GGX);
//   * alpha-test цикл в шейдере (OMM-ready: FORCE_OPAQUE когда OMM покроют геометрию).
// Ресурсы — те же регистры, что у upstream PathTracing (C++-биндинги не меняются).

#include "interop/CameraData.hlsli"
#include "interop/RaytracingData.hlsli"
#include "interop/SharedData.hlsli"
#include "interop/AtmosphereData.hlsli"
#include "interop/Mesh.hlsli"
#include "interop/Instance.hlsli"
#include "interop/Transform.hlsli"
#include "interop/Light.hlsli"
#include "include/Vulkan.hlsli"

ConstantBuffer<CameraData>      Camera      : register(b0);
ConstantBuffer<RaytracingData>  Raytracing  : register(b1);
ConstantBuffer<FeatureData>     Features    : register(b2);
ConstantBuffer<AtmosphereData>  Atmosphere  : register(b4);

RaytracingAccelerationStructure Scene               : register(t0);
StructuredBuffer<Instance>      Instances           : register(t4);
StructuredBuffer<Mesh>          Meshes              : register(t5);
ByteAddressBuffer               Indices[]           : register(t0, space1);
ByteAddressBuffer               Vertices[]          : register(t0, space2);
ByteAddressBuffer               Materials[]         : register(t0, space3);
Texture2D<float4>               Textures[]          : register(t0, space4);
StructuredBuffer<Transform>     Transforms          : register(t11);
Texture2D<float4>               AtmosphereSkyView   : register(t14);
ByteAddressBuffer               MeshSlotRemap       : register(t19);
ByteAddressBuffer               PropertiesBuffer    : register(t20);
StructuredBuffer<Transform>     InstanceTransforms  : register(t23);

SamplerState DefaultSampler             : register(s0);
SamplerState AtmosphereSkyViewSampler   : register(s3);

// NRD front-end (библиотека NVIDIA — формат упаковки сигналов, не чужая логика).
// REBLUR_FRONTEND выбирает REBLUR-упаковку; для RELAX-варианта соберём отдельный
// пермут с RELAX_FRONTEND на этапе C++-подключения (Э2.2).
#define REBLUR_FRONTEND
#include "include/NRD.hlsli"

// UAV выходы — совместимы с существующим NRDIntegration
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> Output           : register(u0);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> NormalRoughness  : register(u1);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> MotionVectors    : register(u2);
RWTexture2D<float>                             Depth            : register(u3);
RWTexture2D<float3>                            DiffuseAlbedo    : register(u4);
RWTexture2D<float>                             ViewDepth        : register(u5);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> DiffuseRadiance  : register(u6);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> SpecularRadiance : register(u7);
RWTexture2D<float3>                            DiffuseFactor    : register(u8);
RWTexture2D<float3>                            SpecularFactor   : register(u9);

#include "pathtracer/RemakeSampling.hlsli"
#include "pathtracer/RemakeGeometry.hlsli"
#include "pathtracer/RemakeMaterial.hlsli"
#include "pathtracer/RemakeBSDF.hlsli"
#include "atmosphere/AtmosphereCommon.hlsli"

using namespace Remake;

// ---------------------------------------------------------------------------
// Небо: физическая атмосфера из SkyView LUT (написана нашим Atmosphere-проходом).
// Промах больше НЕ чёрный (§3.16 AGENTS.md исправлен архитектурно).
// ---------------------------------------------------------------------------
float3 EvalSky(float3 dir)
{
    return AtmosphereSkyView.SampleLevel(AtmosphereSkyViewSampler, DirToSkyViewUV(dir), 0.0f).rgb;
}

// ---------------------------------------------------------------------------
// Трассировка с alpha-test: цикл по хитам без AnyHit.
// ---------------------------------------------------------------------------
struct TraceResult
{
    bool    hit;
    HitInfo info;
    float   opacity;
};

TraceResult TraceAlphaTested(float3 origin, float3 dir, float tMin, float tMax, inout Rng rng, float mip)
{
    TraceResult res = (TraceResult)0;

    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = tMin; ray.TMax = tMax;

    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
    q.Proceed();

    [loop]
    for (uint iter = 0; iter < 16 && q.CommittedStatus() == COMMITTED_TRIANGLE_HIT; ++iter)
    {
        HitInfo h;
        ResolveHit(q, origin, dir, h);
        const float coverage = HitOpacity(h, mip);

        if ((h.props.AlphaFlags & AlphaFlags::Test) && coverage < h.props.AlphaThreshold)
        {
            // Отбрасываем прозрачный тексель: продолжаем с места хита.
            ray.TMin = q.CommittedRayT() + 1e-3f;
            RayQuery<RAY_FLAG_NONE> q2;
            q2.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
            q2.Proceed();
            q = q2;
            continue;
        }
        res.hit = true;
        res.info = h;
        res.opacity = coverage;
        return res;
    }
    return res;
}

// Теневой луч: первый непрозрачный хит блокирует; альфа-текстели пропускаются.
float TraceShadow(float3 origin, float3 dir, float tMax)
{
    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = 1e-3f; ray.TMax = tMax;

    [loop]
    for (uint iter = 0; iter < 8; ++iter)
    {
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
        q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
        q.Proceed();

        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
            return 1.0f;

        HitInfo h;
        ResolveHit(q, origin, dir, h);
        if ((h.props.AlphaFlags & AlphaFlags::Test) && HitOpacity(h, 0.0f) < h.props.AlphaThreshold)
        {
            ray.TMin = q.CommittedRayT() + 1e-3f;
            continue;
        }
        return 0.0f;
    }
    return 1.0f;
}

// Смещение луча от поверхности (защита от self-intersection), по face-нормали.
float3 OffsetRay(float3 p, float3 gn, float3 dir)
{
    const float offset = max(0.05f, length(p) / 2048.0f);
    return p + gn * (dot(dir, gn) >= 0.0f ? offset : -offset);
}

[numthreads(8, 8, 1)]
void Main(uint3 dtid : SV_DispatchThreadID)
{
    const uint2 size = Camera.RenderSize;
    if (any(dtid.xy >= size))
        return;
    const uint2 idx = dtid.xy;

    Rng rng = MakeRng(idx, Camera.FrameIndex);

    // Первичный луч (лёгкий джиттер внутри пикселя — NRD накопит историю)
    const float2 jitter = NextFloat2(rng) - 0.5f;
    const float2 uv = (float2(idx) + 0.5f + jitter) / float2(size);
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    const float4 view = mul(Camera.ProjInverse, float4(ndc, 1.0f, 1.0f));
    const float3 dir = normalize(mul((float3x3)Camera.ViewInverse, view.xyz / view.w));
    const float3 origin = Camera.Position.xyz;

    TraceResult primary = TraceAlphaTested(origin, dir, 0.1f, 1e10f, rng, 0.0f);

    // ---- промах: небо (ФИКС §3.16) ----
    if (!primary.hit)
    {
        const float3 sky = EvalSky(dir);
        Output[idx]           = float4(sky, 1.0f);
        NormalRoughness[idx]  = NRD_FrontEnd_PackNormalAndRoughness(-dir, 1.0f, 0.0f);
        DiffuseAlbedo[idx]    = sky;
        DiffuseRadiance[idx]  = REBLUR_FrontEnd_PackRadianceAndNormHitDist(0, 0, true);
        SpecularRadiance[idx] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(sky, 0, true);
        DiffuseFactor[idx]    = 1.0f;
        SpecularFactor[idx]   = 0.0f;
        ViewDepth[idx]        = 1e5f;
        Depth[idx]            = 1.0f;
        MotionVectors[idx]    = 0.0f;
        return;
    }

    HitInfo h = primary.info;
    Surface s = DecodeSurface(h);
    if (HasFlag(s, SurfaceFlag::TwoSided) && dot(s.Normal, dir) > 0.0f)
        FlipNormal(s);
    if (dot(s.FaceNormal, dir) > 0.0f)
        s.FaceNormal = -s.FaceNormal;

    const float3 V = -dir;
    const float NoV = max(dot(s.Normal, V), 1e-4f);

    // ---- прямое солнце (NEE) ----
    float3 directDiff = 0, directSpec = 0;
    const float3 sunDir = Atmosphere.SunDirection;
    const float sunNoL = dot(s.Normal, sunDir);
    if (sunNoL > 0.0f && Atmosphere.SunIlluminance > 0.0f)
    {
        const float3 P = OffsetRay(s.Position, s.FaceNormal, sunDir);
        const float vis = TraceShadow(P, sunDir, 1e5f);
        if (vis > 0.0f)
        {
            const float3 H = normalize(V + sunDir);
            const float NoH = max(dot(s.Normal, H), 0.0f);
            const float VoH = max(dot(V, H), 0.0f);

            // Солнечный радианс: физическая величина из Atmosphere-прохода,
            // нейтральный цвет (LUT уже несёт спектральный оттенок рассеяния).
            const float3 sunRadiance = float3(1, 1, 1) *
                (Atmosphere.SunIlluminance * Features.LinearLighting.directionalLightMult);

            const float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);
            directDiff = kd / PI * sunRadiance * sunNoL * vis;

            float3 fs = SpecularGGX(NoV, sunNoL, NoH, VoH, s.F0, s.Roughness);
            // Multiscatter-компенсация (Kulla–Conty): возвращаем потерянную энергию
            fs = MultiscatterCompensation(fs, s.F0, NoV, sunNoL, s.Roughness);
            directSpec = fs * sunRadiance * sunNoL * vis;
        }
    }

    // ---- один непрямой bounce (наш BSDF, русская рулетка) ----
    float3 indirect = 0;
    {
        BsdfSample bs = SampleSurface(s, V, rng);
        if (any(bs.weight > 0.0f))
        {
            float3 throughput = bs.weight;
            const float pSurvive = clamp(max(max(throughput.r, throughput.g), throughput.b), 0.05f, 0.95f);
            if (RussianRoulette(throughput, pSurvive, rng))
            {
                const float3 P = OffsetRay(s.Position, s.FaceNormal, bs.L);
                TraceResult bounce = TraceAlphaTested(P, bs.L, 1e-3f, 1e10f, rng, 0.0f);
                if (bounce.hit)
                {
                    Surface s2 = DecodeSurface(bounce.info);
                    if (HasFlag(s2, SurfaceFlag::TwoSided) && dot(s2.Normal, bs.L) > 0.0f)
                        FlipNormal(s2);
                    // Освещение второй поверхности: небо по нормали + эмиссия
                    // (полный NEE второго хита и SHaRC-lookup — Э2.2).
                    const float3 skyIrr = EvalSky(s2.Normal) * Features.LinearLighting.ambientMult;
                    indirect = throughput * (s2.DiffuseAlbedo * skyIrr + s2.Emissive);
                }
                else
                {
                    indirect = throughput * EvalSky(bs.L);
                }
            }
        }
    }

    // ---- запись сигналов NRD ----
    const float3 albedoDemod = max(s.DiffuseAlbedo * (1.0f - s.Metallic), 1e-4f);
    const float3 diffSignal = directDiff + indirect + s.Emissive;
    const float3 specSignal = directSpec;

    const float4 currClip = mul(Camera.ViewProj, float4(s.Position - Camera.Position, 1.0f));

    Output[idx]           = float4(diffSignal + specSignal, 1.0f);
    NormalRoughness[idx]  = NRD_FrontEnd_PackNormalAndRoughness(s.Normal, s.Roughness, 0.0f);
    DiffuseAlbedo[idx]    = s.DiffuseAlbedo * (1.0f - s.Metallic);
    DiffuseRadiance[idx]  = REBLUR_FrontEnd_PackRadianceAndNormHitDist(diffSignal / albedoDemod, h.hitT, true);
    SpecularRadiance[idx] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(specSignal, h.hitT, true);
    DiffuseFactor[idx]    = albedoDemod;
    SpecularFactor[idx]   = FresnelSchlick(s.F0, NoV);
    ViewDepth[idx]        = currClip.w;
    Depth[idx]            = saturate(currClip.z / max(currClip.w, 1e-4f));

    // Motion vectors: локальная позиция в предыдущем кадре через PrevTransform.
    const float3 localPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
    const float3 prevWorld = mul(h.xform.PrevTransform, float4(localPos, 1.0f));
    const float4 prevClip = mul(Camera.PrevViewProj, float4(prevWorld - Camera.PositionPrev, 1.0f));
    const float2 prevUV = (prevClip.xy / max(prevClip.w, 1e-4f)) * float2(0.5f, -0.5f) + 0.5f;
    const float2 currUV = (currClip.xy / max(currClip.w, 1e-4f)) * float2(0.5f, -0.5f) + 0.5f;
    MotionVectors[idx]    = float4((currUV - prevUV) * float2(size), 0.0f, 0.0f);
}