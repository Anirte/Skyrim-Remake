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
#include "interop/RemakeProbeData.hlsli"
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
StructuredBuffer<Light>         Lights              : register(t3);
StructuredBuffer<uint>          InstanceLightList   : register(t12);
Texture2D<float4>               AtmosphereSkyView   : register(t14);
Texture2D<float4>               AtmosphereTransmittance : register(t15);
Texture2D<float4>               SkyHemisphere       : register(t1);
ByteAddressBuffer               MeshSlotRemap       : register(t19);
ByteAddressBuffer               PropertiesBuffer    : register(t20);
StructuredBuffer<Transform>     InstanceTransforms  : register(t23);

SamplerState DefaultSampler             : register(s0);
SamplerState AtmosphereSkyViewSampler   : register(s3);
SamplerState ClampSampler               : register(s1);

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
// [remake] center-pixel probe record (only written while RemakeProbeActive != 0).
RWStructuredBuffer<RemakePixelProbe>           PixelProbe       : register(u10);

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
// [remake] Упаковка сигнала под активный денойзер: ReBLUR хочет нормализованную
// hit-dist, RELAX — обычную. Выбор по Raytracing.UseReblur (ставится с C++).
float4 PackNRD(float3 radiance, float hitDist, bool sanitize)
{
    if (Raytracing.UseReblur != 0)
        return REBLUR_FrontEnd_PackRadianceAndNormHitDist(radiance, hitDist, sanitize);
    return RELAX_FrontEnd_PackRadianceAndHitDist(radiance, hitDist, sanitize);
}

// [remake][probe-fix] Равновеликая дисковая проекция неба (как old/EvalHemiUV):
// f(x)=sqrt(1-z), d_xy=(x,y)*f/rho, uv=d*0.5+0.5; rho<=eps -> центр (зенит).
float2 EvalHemiUV(float3 dir)
{
    dir.z = max(dir.z, 0.0f);
    const float r = sqrt(max(1.0f - dir.z, 0.0f));
    const float rho2 = max(dot(dir.xy, dir.xy), 1e-30f);
    float2 disk = dir.xy * (r * rsqrt(rho2));
    if (rho2 <= 1e-30f) disk = float2(0.0f, 0.0f);
    return disk * 0.5f + 0.5f;
}

float3 EvalSky(float3 dir)
{
    // × Raytracing.Sky — тот же пользовательский множитель неба, что в old-пути.
    // Atmosphere LUT живёт только при OpenSky; иначе — фоллбэк SkyHemisphere
    // (1×1 RGBA32, средний цвет неба из RE::Sky в ACEScg-линейном).
    if (Atmosphere.OpenSky != 0)
        return AtmosphereSkyView.SampleLevel(AtmosphereSkyViewSampler, DirToSkyViewUV(dir), 0.0f).rgb * Raytracing.Sky;
    return SkyHemisphere.SampleLevel(DefaultSampler, EvalHemiUV(dir), 0.0f).rgb * Raytracing.Sky;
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

// skipWater=true: water candidates are rejected (refracted rays looking for the
// bottom, shadow rays). Default false keeps primary/bounce behaviour.
TraceResult TraceAlphaTested(float3 origin, float3 dir, float tMin, float tMax, inout Rng rng, float mip, bool skipWater = false)
{
    TraceResult res = (TraceResult)0;

    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = tMin; ray.TMax = tMax;

    // [remake] Стандартный цикл RayQuery: альфа-тестируемый кандидат отбрасывается
    // БЕЗ коммита, и тот же query находит следующее пересечение. Перезапуск нового
    // RayQuery с tMin = hit+eps терял пересечения между ними — отсюда «дырявая» вода
    // и листва, просвечивающая сквозь дома.
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);

    [loop]
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlpha(
                q.CandidateInstanceID(),
                q.CandidateGeometryIndex(),
                q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),
                mip,
                skipWater))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }

    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        HitInfo h;
        ResolveHit(q, origin, dir, h);
        res.hit = true;
        res.info = h;
        res.opacity = HitOpacity(h, mip);
    }
    return res;
}

// Теневой луч: первый непрозрачный хит блокирует; альфа-тексели пропускаются.
float TraceShadow(float3 origin, float3 dir, float tMax)
{
    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = 1e-3f; ray.TMax = tMax;

    // [remake] ACCEPT_FIRST_HIT не мешает кандидатам приходить: альфа-тест живёт здесь,
    // иначе водопад/трава целиком экранируют солнце.
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);

    [loop]
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlpha(
                q.CandidateInstanceID(),
                q.CandidateGeometryIndex(),
                q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),
                0.0f,
                true))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }

    return (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? 0.0f : 1.0f;
}

// [remake] NaN/Inf в канале превращают пиксель в белое пятно после тонмапа.
float3 SafeRadiance(float3 v)
{
    return any(!isfinite(v)) ? float3(0.0f, 0.0f, 0.0f) : max(v, 0.0f);
}

// [remake][2light] Один направленный свет (солнце/луна) -> (diffuse, specular) NEE.
// Вызывается для Raytracing.DirectionalLight и, когда NumDirectionalLights > 1, для
// DirectionalLight2 (вторая луна), чтобы одно-/двухлунная ночь давала мягкий свет от обеих.
// [remake][probe-diag] Сырые bit-pattern'ы загруженного направленного света: по ним
// видно, лежат ли в буфере half3-паттерны (inf = 0x7C00) или мусор из-за layout.
void FillProbeRawBits(inout RemakePixelProbe pr)
{
    const Light l = Raytracing.DirectionalLight;
    pr.RawColorBitsXY   = f32tof16(l.Color.x) | (f32tof16(l.Color.y) << 16);
    pr.RawColorBitsZRad = f32tof16(l.Color.z) | (f32tof16(l.Radius) << 16);
    pr.RawFadeBits      = asuint(l.Fade);
    pr.RawNumDirAndProbe = (Raytracing.NumDirectionalLights & 0xFFFFu) |
                           ((Raytracing.RemakeProbeActive & 0xFFFFu) << 16);
}

float3 EvalDirectionalIrradiance(Light l)
{
    // LL-путь: Color уже линейный ACEScg, Fade — интенсивность; π-компенсация 1/pi BRDF.
    return l.Color * l.Fade * PI;
}

// [remake] 32-bit float copy of the sanitized directional light (rgb=color, w=fade).
float3 EvalDirectionalIrradianceIdx(uint li)
{
    const float4 cf = (li == 0u) ? Raytracing.RemakeDirLight0ColorFade : Raytracing.RemakeDirLight1ColorFade;
    return cf.rgb * cf.w * PI;
}

// Offset a ray from the surface along the face normal (self-intersection guard).
float3 OffsetRay(float3 p, float3 gn, float3 dir)
{
    // [remake] keep world-space ray offset ~0.25 units at 25k coords instead of 12.5
    const float offset = max(0.05f, length(p) * 1e-5f);
    return p + gn * (dot(dir, gn) >= 0.0f ? offset : -offset);
}

#include "pathtracer/RemakeLights.hlsli"

[numthreads(8, 8, 1)]
void Main(uint3 dtid : SV_DispatchThreadID)
{
    const uint2 size = Camera.RenderSize;
    if (any(dtid.xy >= size))
        return;
    const uint2 idx = dtid.xy;

    Rng rng = MakeRng(idx, Camera.FrameIndex);

    // [remake] Первичный луч — БЕЗ джиттера: при 1 SPP и накоплении в NRD смещённый
    // пиксель не совпадает со своей историей/глубиной, денойзер размазывает энергию
    // по краям геометрии (белые ореолы на небе). Джиттер вернётся только вместе
    // с собственным накоплением (temporal accumulation в PT-проходе).
    const float2 uv = (float2(idx) + 0.5f) / float2(size);
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    const float4 view = mul(Camera.ProjInverse, float4(ndc, 1.0f, 1.0f));
    const float3 dir = normalize(mul((float3x3)Camera.ViewInverse, view.xyz / view.w));
    const float3 origin = Camera.Position.xyz;

    TraceResult primary = TraceAlphaTested(origin, dir, 0.1f, 1e10f, rng, 0.0f);

    // ---- промах: небо (ФИКС §3.16) ----
    if (!primary.hit)
    {
        // [remake] EvalSky уже умножает на Raytracing.Sky — повторное умножение
        // завышало небо в Sky^2 раз; множитель применяем только к дискам.
        const float3 sky = EvalSky(dir) +
            EvalCelestialBodies(dir, Atmosphere, AtmosphereTransmittance, ClampSampler) * Raytracing.Sky;
        Output[idx]           = float4(sky, 1.0f);
        // [remake] формат неба как в old: albedo=0, normal=0, оба NRD-сигнала пустые
        // (небо целиком в Output; иначе NRD «денойзит» небо и плодит мигание)
        NormalRoughness[idx]  = float4(0, 0, 0, 1);
        DiffuseAlbedo[idx]    = 0;
        DiffuseRadiance[idx]  = PackNRD(0, 1e-6f, true);
        SpecularRadiance[idx] = PackNRD(0, 1e-6f, true);
        // [remake] factor=1 на невидимом небо-пикселе = NRD демодулирует и разливает
        // белую энергию соседних поверхностей на купол (белые ореолы вокруг крыш).
        DiffuseFactor[idx]    = 0.0f;
        SpecularFactor[idx]   = 0.0f;
        Depth[idx]            = 1.0f;
        ViewDepth[idx]        = Camera.CameraData.w / (-1.0f * Camera.CameraData.z + Camera.CameraData.x);
        MotionVectors[idx]    = 0.0f;

        // [probe] sky miss record for the center pixel.
        if (Raytracing.RemakeProbeActive != 0 && all(idx == size / 2))
        {
            RemakePixelProbe pr = (RemakePixelProbe)0;
            pr.Hit = 0;
            pr.OutputRGB = sky;
            pr.ViewZ = ViewDepth[idx];
            pr.ClipDepth = 1.0f;
            pr.BounceHitDist = NRD_FP16_MAX;
            FillProbeRawBits(pr);
            PixelProbe[0] = pr;
        }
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
    // [remake] Источник света — движковый directional light (Raytracing.DirectionalLight:
    // цвет/интенсивность из RE::Sky, заполняет SceneTLAS), как в old-пути.
    // Atmosphere.SunIlluminance (3.8) — калибровка НЕБА, не солнца: он давал ~26x
    // пересвет直射 (белые здания) при недосвеченном небе.
    float3 directDiff = 0, directSpec = 0;
    float specVis = 0.0f;  // [probe] sun shadow-ray visibility
    const float3 sunDir = Raytracing.DirectionalLight.Direction;
    // [probe] Сырое значение ДО любой защиты: по нему видно, пропали ли inf / 0.0.
    const float3 sunIrradiance = EvalDirectionalIrradianceIdx(0u);
    const float sunNoL = dot(s.Normal, sunDir);

    // [remake][2light] Прямой свет: DirectionalLight + (если есть) DirectionalLight2.
    const uint numDir = max(Raytracing.NumDirectionalLights, 1u);
    const float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);
    [loop]
    for (uint li = 0u; li < numDir && li < 2u; ++li)
    {
        Light l;
        if (li == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
        const float3 lDir = l.Direction;
        const float3 lIrr = EvalDirectionalIrradianceIdx(li);
        const float lNoL = dot(s.Normal, lDir);
        if (lNoL <= 0.0f || !any(lIrr > 0.0f))
            continue;

        const float3 P = OffsetRay(s.Position, s.FaceNormal, lDir);
        const float vis = TraceShadow(P, lDir, 1e5f);
        if (li == 0u)
            specVis = vis;  // [probe] видимость главного направленного света
        if (vis <= 0.0f)
            continue;

        const float3 H = normalize(V + lDir);
        const float NoH = max(dot(s.Normal, H), 0.0f);
        const float VoH = max(dot(V, H), 0.0f);

        directDiff += kd / PI * lIrr * lNoL * vis;

        float3 fs = SpecularGGX(NoV, lNoL, NoH, VoH, s.F0, s.Roughness);
        // Multiscatter-компенсация (Kulla–Conty): возвращаем потерянную энергию
        fs = MultiscatterCompensation(fs, s.F0, NoV, lNoL, s.Roughness);
        directSpec += fs * lIrr * lNoL * vis;
    }

    // ---- [remake] E2: local lights (point/spot/ISL) via RIS, 1 shadow ray ----
    float3 localDiff = 0, localSpec = 0;
    float localHitDist = 1e-6f;
    SampleLocalLightsRIS(s, h.instance, V, rng, localDiff, localSpec, localHitDist);

    // ---- [remake] Water: reflect + refract + Beer-Lambert absorption ----
    if (HasFlag(s, SurfaceFlag::Water))
    {
        const float NoV_w = max(dot(s.Normal, V), 1e-3f);
        const float F = FresnelSchlick(s.F0.x, NoV_w);

        // Reflected ray above the surface; lift it off the plane if rough waves
        // pushed it below the geometric normal.
        float3 R = reflect(dir, s.Normal);
        if (dot(R, s.FaceNormal) < 0.01f)
        {
            R = R + s.FaceNormal * (0.01f - dot(R, s.FaceNormal));
            const float rl2 = dot(R, R);
            R = (rl2 > 1e-8f && isfinite(rl2)) ? R * rsqrt(rl2) : s.FaceNormal;
        }

        float3 reflRadiance = 0;
        float bounceHitDist = NRD_FP16_MAX;
        {
            const float3 Po = OffsetRay(s.Position, s.FaceNormal, R);
            TraceResult bounce = TraceAlphaTested(Po, R, 1e-3f, 1e10f, rng, 0.0f, false);
            if (bounce.hit)
            {
                bounceHitDist = bounce.info.hitT;
                Surface sR = DecodeSurface(bounce.info);
                if (HasFlag(sR, SurfaceFlag::TwoSided) && dot(sR.Normal, R) > 0.0f)
                    FlipNormal(sR);
                if (dot(sR.FaceNormal, R) > 0.0f)
                    sR.FaceNormal = -sR.FaceNormal;
                reflRadiance = sR.DiffuseAlbedo * (1.0f - sR.Metallic) * (EvalSky(sR.Normal) * Features.LinearLighting.ambientMult) + sR.Emissive;
                [loop]
                for (uint li = 0u; li < numDir && li < 2u; ++li)
                {
                    Light l;
                    if (li == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
                    const float3 lDir = l.Direction;
                    const float3 lIrr = EvalDirectionalIrradianceIdx(li);
                    const float lNoL = dot(sR.Normal, lDir);
                    if (lNoL <= 0.0f || !any(lIrr > 0.0f))
                        continue;
                    const float3 P = OffsetRay(sR.Position, sR.FaceNormal, lDir);
                    reflRadiance += sR.DiffuseAlbedo * (lIrr * lNoL * TraceShadow(P, lDir, 1e5f) / PI);
                }
                // [remake] E2: local lights on the reflected surface.
                reflRadiance += sR.DiffuseAlbedo * (1.0f - sR.Metallic) *
                    EvalBounceLocalLightsRIS(sR, bounce.info.instance, rng);
            }
            else
            {
                reflRadiance = EvalSky(R);
            }
        }

        // Refracted ray: degenerate (TIR) fallback slides along the surface; the
        // direction is forced below FaceNormal so it cannot re-hit the sheet.
        float3 T_dir = refract(dir, s.Normal, 1.0f / max(s.IOR, 1.0001f));
        if (!(dot(T_dir, T_dir) > 1e-8f) || any(!isfinite(T_dir)))
            T_dir = dir - s.Normal * dot(dir, s.Normal);
        if (dot(T_dir, s.FaceNormal) > -0.01f)
        {
            T_dir -= s.FaceNormal * (dot(T_dir, s.FaceNormal) + 0.01f);
            const float tl2 = dot(T_dir, T_dir);
            T_dir = (tl2 > 1e-8f && isfinite(tl2)) ? T_dir * rsqrt(tl2) : -s.FaceNormal;
        }

        float waterDist = 2000.0f;
        float3 underRadiance = 0;
        {
            // [remake] skipWater=true already ignores water sheets; keep offset tiny so shallow beds are not punched through
            const float3 Pu = s.Position - s.FaceNormal * 0.05f;
            TraceResult underHit = TraceAlphaTested(Pu, T_dir, 1e-3f, 1e10f, rng, 0.0f, true);
            if (underHit.hit)
            {
                waterDist = underHit.info.hitT;
                Surface sU = DecodeSurface(underHit.info);
                if (HasFlag(sU, SurfaceFlag::TwoSided) && dot(sU.Normal, T_dir) > 0.0f)
                    FlipNormal(sU);
                if (dot(sU.FaceNormal, T_dir) > 0.0f)
                    sU.FaceNormal = -sU.FaceNormal;
                underRadiance = sU.DiffuseAlbedo * (1.0f - sU.Metallic) * (EvalSky(sU.Normal) * Features.LinearLighting.ambientMult) + sU.Emissive;
                [loop]
                for (uint liU = 0u; liU < numDir && liU < 2u; ++liU)
                {
                    Light l;
                    if (liU == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
                    const float3 lDir = l.Direction;
                    const float3 lIrr = EvalDirectionalIrradianceIdx(liU);
                    const float lNoL = dot(sU.Normal, lDir);
                    if (lNoL <= 0.0f || !any(lIrr > 0.0f))
                        continue;
                    const float3 P = OffsetRay(sU.Position, sU.FaceNormal, lDir);
                    underRadiance += sU.DiffuseAlbedo * (lIrr * lNoL * TraceShadow(P, lDir, 1e5f) / PI);
                }
                // [remake] E2: local lights on the underwater bed.
                underRadiance += sU.DiffuseAlbedo * (1.0f - sU.Metallic) *
                    EvalBounceLocalLightsRIS(sU, underHit.info.instance, rng);
            }
        }

        // Beer-Lambert absorption over the water distance; deep water converges
        // to the tinted ambient term instead of black.
        const float3 shallowTint = clamp(s.TransmissionColor, 0.02f, 0.95f);
        const float3 sigmaA = (-log(shallowTint) / 600.0f) * max(Raytracing.WaterAbsorptionScale, 0.0f);
        const float3 transmittance = exp(-sigmaA * waterDist);
        const float3 waterAmbient = shallowTint * (EvalSky(float3(0.0f, 0.0f, 1.0f)) * Features.LinearLighting.ambientMult * 0.25f);
        const float3 refractedRadiance = (1.0f - F) * (underRadiance * transmittance + waterAmbient * (1.0f - transmittance));

        // Depth / viewZ / motion vectors come from the water surface position.
        const float4 currClip = mul(Camera.ViewProj, float4(s.Position - Camera.Position, 1.0f));
        const float clipDepth = currClip.z / max(currClip.w, 1e-4f);
        const float viewZ = Camera.CameraData.w / (-clipDepth * Camera.CameraData.z + Camera.CameraData.x);

        Output[idx]          = float4(SafeRadiance(directSpec) + SafeRadiance(refractedRadiance) + SafeRadiance(s.Emissive), 1.0f);
        NormalRoughness[idx] = NRD_FrontEnd_PackNormalAndRoughness(s.Normal, s.Roughness, 0.0f);
        DiffuseAlbedo[idx]   = 0;
        DiffuseFactor[idx]   = 0;
        DiffuseRadiance[idx] = PackNRD(0, 1e-6f, true);
        SpecularFactor[idx]  = float3(F, F, F);
        const float normHitDist = (Raytracing.UseReblur != 0)
            ? REBLUR_FrontEnd_GetNormHitDist(bounceHitDist, viewZ, Raytracing.HitDistSettings.xyz, s.Roughness)
            : NRD_FrontEnd_TrimHitDistance(bounceHitDist, 0.05f);
        SpecularRadiance[idx] = PackNRD(SafeRadiance(reflRadiance), max(normHitDist, 1e-6f), true);
        Depth[idx]            = clipDepth;
        ViewDepth[idx]        = viewZ;

        const float3 wLocalPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
        const float3 wPrevRoot = mul(h.xform.PrevTransform, float4(wLocalPos, 1.0f));
        const float3 wPrevWorld = mul(h.instance.PrevTransform, float4(wPrevRoot, 1.0f));
        const float4 wPrevClip = mul(Camera.PrevViewProj, float4(wPrevWorld - Camera.PositionPrev, 1.0f));
        const float3 wCurrNDC = currClip.xyz / max(currClip.w, 1e-4f);
        const float3 wPrevNDC = wPrevClip.xyz / max(wPrevClip.w, 1e-4f);
        const float2 wMotionUV = (wPrevNDC.xy - wCurrNDC.xy) * float2(0.5f, -0.5f);
        const float wCurrViewZ = Camera.CameraData.w / (-wCurrNDC.z * Camera.CameraData.z + Camera.CameraData.x);
        const float wPrevViewZ = Camera.CameraData.w / (-wPrevNDC.z * Camera.CameraData.z + Camera.CameraData.x);
        MotionVectors[idx]   = float4(wMotionUV, wPrevViewZ - wCurrViewZ, wPrevNDC.z - wCurrNDC.z);

        if (Raytracing.RemakeProbeActive != 0 && all(idx == size / 2))
        {
            RemakePixelProbe pr = (RemakePixelProbe)0;
            pr.Hit = 1;
            pr.HitT = h.hitT;
            pr.PositionWS = h.positionWS;
            pr.InstanceID = h.instanceID;
            pr.GeometrySlot = h.geometrySlot;
            pr.MeshID = h.mesh.MeshID;
            pr.MeshType = h.mesh.Type;
            pr.VertexFlags = h.mesh.VertexDesc.GetFlags();
            pr.VertexColor = h.color;
            const MaterialBaseData probeBase = Materials[0].Load<MaterialBaseData>(h.mesh.GetMaterialOffset());
            pr.MatType = probeBase.Type;
            pr.MatFeature = probeBase.Feature;
            pr.ShaderFlags = h.props.ShaderFlags;
            pr.AlphaFlags = h.props.AlphaFlags;
            pr.AlphaThreshold = h.props.AlphaThreshold;
            pr.DiffuseTexID = 0xFFFFu;
            pr.NormalTexID = 0xFFFFu;
            pr.EmissiveColor = h.props.EmissiveColor;
            pr.NormalWS = s.Normal;
            pr.Roughness = s.Roughness;
            pr.DiffuseAlbedo = s.DiffuseAlbedo;
            pr.Metallic = s.Metallic;
            pr.F0 = s.F0;
            pr.SpecVis = specVis;
            pr.Emissive = s.Emissive;
            pr.SunNoL = sunNoL;
            pr.SunIrradiance = sunIrradiance;
            pr.BounceHitDist = bounceHitDist;
            pr.DirectDiff = directDiff;
            pr.DirectSpec = directSpec;
            pr.Indirect = reflRadiance * F + refractedRadiance;
            pr.DiffFactor = 0;
            pr.DemodIndirect = reflRadiance;
            pr.OutputRGB = Output[idx].xyz;
            pr.ViewZ = viewZ;
            pr.ClipDepth = clipDepth;
            FillProbeRawBits(pr);
            PixelProbe[0] = pr;
        }
        return;
    }

    // ---- один непрямой bounce (наш BSDF, русская рулетка) ----
    float3 indirect = 0;
    // [remake][probe-fix] какой лепесток BSDF выбрал bounce — для разделения
    // DiffuseRadiance / SpecularRadiance в NRD (иначе весь specular-шум идёт в диффуз).
    bool bounceIsSpecular = false;
    // [remake] дистанция отскока для NRD (не hitT первичного хита!): при 0/первичной
    // дистанции ReBLUR считает, что окклюдер вплотную, и усиливает накопление.
    float bounceHitDist = NRD_FP16_MAX;
    {
        BsdfSample bs = SampleSurface(s, V, rng);
        bounceIsSpecular = bs.isSpecular;
        if (any(bs.weight > 0.0f))
        {
            float3 throughput = bs.weight;
            // [remake][probe-fix] Русская рулетка на ЕДИНСТВЕННОМ отскоке убрана: она не
            // экономит лучи (больше одного не будет), но для воды с pSurvive=0.05 резала
            // 95% specular-отражений неба -> чёрная дрожащая вода.
            {
                const float3 P = OffsetRay(s.Position, s.FaceNormal, bs.L);
                TraceResult bounce = TraceAlphaTested(P, bs.L, 1e-3f, 1e10f, rng, 0.0f);
                if (bounce.hit)
                {
                    bounceHitDist = bounce.info.hitT;
                    Surface s2 = DecodeSurface(bounce.info);
                    if (HasFlag(s2, SurfaceFlag::TwoSided) && dot(s2.Normal, bs.L) > 0.0f)
                        FlipNormal(s2);
                    // Face-нормаль разворачиваем к лучу, иначе OffsetRay уходит внутрь
                    // второй поверхности -> самоэкранирование и чёрные пятна.
                    if (dot(s2.FaceNormal, bs.L) > 0.0f)
                        s2.FaceNormal = -s2.FaceNormal;
                    // Освещение второй поверхности: NEE солнца + небо + эмиссия.
                    // Без солнца непрямой свет был ~26x тусклее直射 → контраст «белое/синее».
                    const float3 skyIrr = EvalSky(s2.Normal) * Features.LinearLighting.ambientMult;
                    // [remake][2light] NEE обеих направленных ламп на второй поверхности.
                    float3 bounceSun = 0;
                    [loop]
                    for (uint li2 = 0u; li2 < numDir && li2 < 2u; ++li2)
                    {
                        Light l2;
                        if (li2 == 0u) l2 = Raytracing.DirectionalLight; else l2 = Raytracing.DirectionalLight2;
                        const float3 l2Dir = l2.Direction;
                        const float3 l2Irr = EvalDirectionalIrradianceIdx(li2);
                        const float l2NoL = dot(s2.Normal, l2Dir);
                        if (l2NoL <= 0.0f || !any(l2Irr > 0.0f))
                            continue;
                        const float3 P2 = OffsetRay(s2.Position, s2.FaceNormal, l2Dir);
                        bounceSun += l2Irr * l2NoL * TraceShadow(P2, l2Dir, 1e5f) / PI;
                    }
                    // [remake] E2: local lights on the secondary hit.
                    const float3 bounceLocal = EvalBounceLocalLightsRIS(s2, bounce.info.instance, rng);
                    indirect = throughput * (s2.DiffuseAlbedo * (skyIrr + bounceSun + bounceLocal) + s2.Emissive);
                }
                else
                {
                    indirect = throughput * EvalSky(bs.L);
                }
            }
        }
    }

    // ---- запись сигналов NRD ----
    // [remake] Демодуляция через канонические факторы NRD: albedo как factor давал
    // почти нулевой знаменатель на тёмных материалах (indirect / 1e-4 -> белые).
    float3 diffFactor, specFactor;
    NRD_MaterialFactors(s.Normal, V, s.DiffuseAlbedo * (1.0f - s.Metallic), s.F0, s.Roughness, diffFactor, specFactor);

    // [remake][probe-fix] Демодуляция и clamp: сначала делим на фактор ТОГО лепестка,
    // который выбрал BSDF, потом режем пики уже делёного значения.
    float3 demodDiff = 0, demodSpec = 0;
    float diffNormHitDist = 1e-6f, specNormHitDist = 1e-6f;
    float3 demod = bounceIsSpecular ? (indirect / max(specFactor, 1e-5f))
                                    : (indirect / diffFactor);
    {
        // [remake][probe-fix] Сначала выбрасываем inf/NaN (15.0f / inf = NaN и обнуляло
        // весь непрямой свет), только потом режем пики.
        if (any(!isfinite(demod)))
            demod = float3(0.0f, 0.0f, 0.0f);
        const float peak = max(max(demod.r, demod.g), demod.b);
        if (peak > 15.0f)
            demod *= 15.0f / peak;
    }
    if (bounceIsSpecular) demodSpec = demod; else demodDiff = demod;

    // [remake] E2: demodulated local-light NRD signals (same peak clamp as indirect).
    {
        float3 ld = localDiff / max(diffFactor, 1e-5f);
        if (any(!isfinite(ld)))
            ld = float3(0.0f, 0.0f, 0.0f);
        const float ldPeak = max(max(ld.r, ld.g), ld.b);
        if (ldPeak > 15.0f)
            ld *= 15.0f / ldPeak;
        demodDiff += ld;

        float3 ls = localSpec / max(specFactor, 1e-5f);
        if (any(!isfinite(ls)))
            ls = float3(0.0f, 0.0f, 0.0f);
        const float lsPeak = max(max(ls.r, ls.g), ls.b);
        if (lsPeak > 15.0f)
            ls *= 15.0f / lsPeak;
        demodSpec += ls;
    }

    const float4 currClip = mul(Camera.ViewProj, float4(s.Position - Camera.Position, 1.0f));
    const float clipDepth = currClip.z / max(currClip.w, 1e-4f);
    const float viewZ = Camera.CameraData.w / (-clipDepth * Camera.CameraData.z + Camera.CameraData.x);

    // [remake] Output = прямой свет + эмиссия (PTComposite добавляет к нему
    // денойзенные Diffuse/Specular). Непрямое НЕ пишем в Output — иначе удвоение.
    Output[idx]           = float4(SafeRadiance(directDiff + directSpec + s.Emissive), 1.0f);
    NormalRoughness[idx]  = NRD_FrontEnd_PackNormalAndRoughness(s.Normal, s.Roughness, 0.0f);
    DiffuseAlbedo[idx]    = s.DiffuseAlbedo * (1.0f - s.Metallic);
    // В NRD-сигналы — только НЕПРЯМОЕ (прямое идёт через Output), разнесённое по
    // лепесткам: specular-bounce -> SpecularRadiance (ReBLUR roughness), диффуз -> DiffuseRadiance.
    // [remake] E2 polish: tighten NRD hit distances with the local-light hit distance.
    // Each lobe starts from its own bounce distance (FP16_MAX when the lobe has no
    // bounce contribution), then is clamped by the RIS local-light hit distance.
    float effDiffDist = bounceIsSpecular ? NRD_FP16_MAX : bounceHitDist;
    if (any(localDiff > 0.0f))
        effDiffDist = min(effDiffDist, localHitDist);
    if (!bounceIsSpecular || any(localDiff > 0.0f))
    {
        diffNormHitDist = (Raytracing.UseReblur != 0)
            ? REBLUR_FrontEnd_GetNormHitDist(effDiffDist, viewZ, Raytracing.HitDistSettings.xyz, 1.0f)
            : NRD_FrontEnd_TrimHitDistance(effDiffDist, 0.05f);
    }
    else
    {
        diffNormHitDist = 1e-6f;
    }

    float effSpecDist = bounceIsSpecular ? bounceHitDist : NRD_FP16_MAX;
    if (any(localSpec > 0.0f))
        effSpecDist = min(effSpecDist, localHitDist);
    if (bounceIsSpecular || any(localSpec > 0.0f))
    {
        specNormHitDist = (Raytracing.UseReblur != 0)
            ? REBLUR_FrontEnd_GetNormHitDist(effSpecDist, viewZ, Raytracing.HitDistSettings.xyz, s.Roughness)
            : NRD_FrontEnd_TrimHitDistance(effSpecDist, 0.05f);
    }
    else
    {
        specNormHitDist = 1e-6f;
    }
    DiffuseRadiance[idx]  = PackNRD(demodDiff, max(diffNormHitDist, 1e-6f), true);
    SpecularRadiance[idx] = PackNRD(demodSpec, max(specNormHitDist, 1e-6f), true);
    DiffuseFactor[idx]    = diffFactor;
    SpecularFactor[idx]   = specFactor;
    Depth[idx]            = clipDepth;
    // [remake] ViewDepth — линейная view-Z через ScreenToViewDepth (формат NRD),
    // а не clip.w: неверная глубина ломает репроекцию/accumulate → шум и мигание.
    ViewDepth[idx]        = viewZ;

    // Motion vectors: формат NRD — UV-дельта (prev-curr), НЕ пиксели;
    // плюс дельты глубины в .zw (репроекция NRD).
    // [remake] предыдущая позиция — по обеим матрицам цепочки (mesh + instance),
    // иначе motion vector у инстансов с неединичным трансформом неверен.
    const float3 localPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
    const float3 prevRoot = mul(h.xform.PrevTransform, float4(localPos, 1.0f));
    const float3 prevWorld = mul(h.instance.PrevTransform, float4(prevRoot, 1.0f));
    const float4 prevClip = mul(Camera.PrevViewProj, float4(prevWorld - Camera.PositionPrev, 1.0f));
    const float3 currNDC = currClip.xyz / max(currClip.w, 1e-4f);
    const float3 prevNDC = prevClip.xyz / max(prevClip.w, 1e-4f);
    const float2 motionUV = (prevNDC.xy - currNDC.xy) * float2(0.5f, -0.5f);
    const float currViewZ = Camera.CameraData.w / (-currNDC.z * Camera.CameraData.z + Camera.CameraData.x);
    const float prevViewZ = Camera.CameraData.w / (-prevNDC.z * Camera.CameraData.z + Camera.CameraData.x);
    MotionVectors[idx]    = float4(motionUV, prevViewZ - currViewZ, prevNDC.z - currNDC.z);

    // [probe] full center-pixel record: geometry, material, and every lighting term.
    if (Raytracing.RemakeProbeActive != 0 && all(idx == size / 2))
    {
        RemakePixelProbe pr = (RemakePixelProbe)0;
        pr.Hit = 1;
        pr.HitT = h.hitT;
        pr.PositionWS = h.positionWS;
        pr.InstanceID = h.instanceID;
        pr.GeometrySlot = h.geometrySlot;
        pr.MeshID = h.mesh.MeshID;
        pr.MeshType = h.mesh.Type;
        pr.VertexFlags = h.mesh.VertexDesc.GetFlags();
        pr.VertexColor = h.color;

        const MaterialBaseData probeBase = Materials[0].Load<MaterialBaseData>(h.mesh.GetMaterialOffset());
        pr.MatType = probeBase.Type;
        pr.MatFeature = probeBase.Feature;
        pr.ShaderFlags = h.props.ShaderFlags;
        pr.AlphaFlags = h.props.AlphaFlags;
        pr.AlphaThreshold = h.props.AlphaThreshold;
        pr.DiffuseTexID = 0xFFFFu;
        pr.NormalTexID = 0xFFFFu;
        if (probeBase.Type != Type::Effect && probeBase.Type != Type::Water)
        {
            const LightingMaterialData probeMat = Materials[0].Load<LightingMaterialData>(h.mesh.GetMaterialOffset());
            pr.DiffuseTexID = probeMat.DiffuseTexture;
            pr.NormalTexID = probeMat.NormalTexture;
        }
        pr.EmissiveColor = h.props.EmissiveColor;

        pr.NormalWS = s.Normal;
        pr.Roughness = s.Roughness;
        pr.DiffuseAlbedo = s.DiffuseAlbedo;
        pr.Metallic = s.Metallic;
        pr.F0 = s.F0;
        pr.SpecVis = specVis;
        pr.Emissive = s.Emissive;
        pr.SunNoL = sunNoL;
        pr.SunIrradiance = sunIrradiance;
        pr.BounceHitDist = bounceHitDist;
        pr.DirectDiff = directDiff + localDiff;   // [remake] E2 diagnostic: include local lights
        pr.DirectSpec = directSpec + localSpec;   // [remake] E2 diagnostic: include local lights
        pr.Indirect = indirect;
        pr.DiffFactor = diffFactor;
        pr.DemodIndirect = bounceIsSpecular ? demodSpec : demodDiff;
        pr.OutputRGB = Output[idx].xyz;
        pr.ViewZ = viewZ;
        pr.ClipDepth = clipDepth;
        FillProbeRawBits(pr);
        PixelProbe[0] = pr;
    }
}