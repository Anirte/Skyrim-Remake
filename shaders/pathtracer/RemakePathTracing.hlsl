// [remake] Э2 — свой path tracer: compute + inline RayQuery, 1 SPP, выходы под NRD.
// Написан с нуля. Ключевые решения (современный стек, не перенос старого):
//   * inline RayQuery вместо RayGeneration/payload — тот же вход позже примет
//     visibility buffer от meshlet-растера (Э3) и voxel-трейс (Э4);
//   * небо на промахе = Atmosphere SkyView LUT (Hillaire) — фикс чёрного купола;
//   * NEE солнца + shadow ray, дальше 1 bounce с нашим BSDF (GGX);
//   * alpha-test цикл в шейдере (OMM-ready: FORCE_OPAQUE когда OMM покроют геометрию).
// Ресурсы — те же регистры, что у upstream PathTracing (C++-биндинги не меняются).

// [remake] E2 - SHaRC permutations: SHARC_UPDATE fills the cache, SHARC_QUERY consumes it.
#ifndef SHARC_UPDATE
#define SHARC_UPDATE 0
#endif
#ifndef SHARC_QUERY
#define SHARC_QUERY 0
#endif

#include "interop/CameraData.hlsli"
#include "interop/RaytracingData.hlsli"
#include "interop/SharedData.hlsli"
#include "interop/AtmosphereData.hlsli"
#include "interop/Mesh.hlsli"
#include "interop/Instance.hlsli"
#include "interop/Transform.hlsli"
#include "interop/Light.hlsli"
#include "interop/RemakeProbeData.hlsli"
#include "interop/Remake/GrassCoverData.hlsli"
#include "interop/SHaRCData.hlsli"
#include "interop/SharcTypes.h"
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
StructuredBuffer<float4>        DynamicPositions[]  : register(t0, space8); // [remake] live morphed positions for MeshType::Dynamic (NPC faces)
StructuredBuffer<float3>        PrevPositions[]     : register(t0, space6); // [remake] last-frame positions for MeshType::Skinned / TreeAnim motion vectors
ByteAddressBuffer               Materials[]         : register(t0, space3);
Texture2D<float4>               Textures[]          : register(t0, space4);
StructuredBuffer<Transform>     Transforms          : register(t11);
StructuredBuffer<Light>         Lights              : register(t3);
StructuredBuffer<uint>          InstanceLightList   : register(t12);
#if !SHARC_UPDATE
// [remake] Frustum volume, optical depths in km and unobscured sky.
Texture2D<float4> CameraClouds : register(t24);
Texture2D<float4> CloudDepthKm : register(t25);
Texture2D<float4> ClearBackground : register(t26);
Texture2D<float4> CloudFront : register(t27); // [remake] Local cap without the distant sky.
#endif
Texture2D<float> SolarOpticalDepth : register(t28); // [remake]
Texture2D<float4>               AtmosphereSkyView   : register(t14);
Texture2D<float4>               AtmosphereTransmittance : register(t15);
Texture2D<float4>               SkyHemisphere       : register(t1);
ByteAddressBuffer               MeshSlotRemap       : register(t19);
ByteAddressBuffer               PropertiesBuffer    : register(t20);
StructuredBuffer<Transform>     InstanceTransforms  : register(t23);
StructuredBuffer<uint>          ClusterTriOffsets   : register(t16); // [remake][RTXMG]
StructuredBuffer<uint>          ClusterTriMap       : register(t17); // [remake][RTXMG]
StructuredBuffer<GrassCoverMeta> GrassCoverMetas  : register(t29); // [remake][grasscover] spawned tuft payloads

SamplerState DefaultSampler             : register(s0);
SamplerState AtmosphereSkyViewSampler   : register(s3);
SamplerState ClampSampler               : register(s1);
#if !SHARC_UPDATE
// [remake] E2 river/canal flow map. Bound by PathTracing::CheckBindings at t2;
// deliberately absent from the SHaRC update permutation so its own binding
// layout (SHaRC.cpp) stays untouched.
Texture2D<float4>               WaterFlowMap        : register(t2);
#endif

// [remake] E2 - SHaRC cache view (see pathtracer/RemakeSharc.hlsli).
#if defined(SHARC)
ConstantBuffer<SHaRCData>          SHaRC                : register(b3);
StructuredBuffer<SharcPackedData>  SharcResolvedBuffer  : register(t6);
#if SHARC_UPDATE
RWStructuredBuffer<uint64_t>                SharcHashEntriesBuffer : register(u0);
RWStructuredBuffer<uint>                    SharcLockBuffer        : register(u1);
RWStructuredBuffer<SharcAccumulationData>   SharcAccumulationBuffer: register(u2);
#else
StructuredBuffer<uint64_t>         SharcHashEntriesBuffer : register(t7);
#endif
#endif

// NRD front-end (библиотека NVIDIA — формат упаковки сигналов, не чужая логика).
// REBLUR_FRONTEND выбирает REBLUR-упаковку; для RELAX-варианта соберём отдельный
// пермут с RELAX_FRONTEND на этапе C++-подключения (Э2.2).
#define REBLUR_FRONTEND
#include "include/NRD.hlsli"

// UAV выходы — совместимы с существующим NRDIntegration
// [remake] E2 - the update permutation reuses u0..u2 for the SHaRC cache, so every
// render-target UAV below is compiled out of it.
#if !SHARC_UPDATE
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
#endif // !SHARC_UPDATE

#include "pathtracer/RemakeSampling.hlsli"
#include "pathtracer/RemakeGeometry.hlsli"
#include "pathtracer/RemakeMaterial.hlsli"
#include "pathtracer/RemakeBSDF.hlsli"
// [remake] AtmosphereCommon samples the bindless Textures[] table for the native moon DDS files;
// define the guard here — SkyViewLUT.hlsl includes the same header without that table.
#define CERT_MOON_TEXTURES 1
#include "atmosphere/AtmosphereCommon.hlsli"
#include "pathtracer/RemakeSharc.hlsli"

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

// Each invocation starts in the camera cell. Both sides use camera-space
// aligned world transforms but live in disjoint instance masks.
static bool gRemoteSide = false;
// [remake] When true, GrassCover instances (bit 16) are excluded from the tracing mask: used for
// SHaRC probes and secondary bounces; primary rays and their direct-light shadows still see grass.
static bool gExcludeGrass = false;
bool OutsideWindow() { return (Atmosphere.OpenSky != 0u) != gRemoteSide; }
// [remake] 51 = Default(1) | Water(2) | GrassCover(16) | Foliage(32); FrustumCulled(4) is excluded
// exactly like the upstream primary ray (TraceRayStandard: INSTANCE_MASK & ~FRUSTUM_CULLED_MASK).
uint WorldMask(bool remote) { return remote ? 8u : 51u; }

bool CrossesRim(float3 origin, float3 dir, float3 center, float radius)
{
    if (dir.z <= 0.0001 || origin.z >= center.z) return false;
    float2 offset = origin.xy + dir.xy*((center.z-origin.z)/dir.z) - center.xy;
    return dot(offset,offset) < radius*radius;
}

bool CaveSky(float3 origin, float3 dir)
{
    // Ref 38CDB, the stacked Nordic shaft ending at 46CFC, and ref 37972.
    if (Atmosphere.WindowSide == 3u)
        return CrossesRim(origin,dir,float3(-448,-5056,-1154),390.0) ||
               CrossesRim(origin,dir,float3(3200,-3328,864),218.0);
    if (Atmosphere.WindowSide == 4u)
        return CrossesRim(origin,dir,float3(-3424,242,1852),430.0);
    return false;
}

float2 WindowInterval(float3 origin, float3 dir, float tMax)
{
    if (Atmosphere.WindowSide == 0u || Atmosphere.WindowSide >= 3u) return 0.0;
    float3 n = Atmosphere.WindowOutward;
    float cosine = dot(n,dir);
    if ((OutsideWindow() ? -cosine : cosine) <= 0.015) return 0.0;
    float3 p = origin - Atmosphere.WindowCenter;
    float t = -dot(p,n)/cosine;
    if (t <= 0.0 || t >= tMax) return 0.0;
    float3 hit = p+t*dir;
    float x = dot(hit.xy,float2(n.y,-n.x))/Atmosphere.WindowHalfWidth;
    float y = hit.z/Atmosphere.WindowHalfHeight;
    float arch = max(0.0,(y-0.60)/0.40);
    if (y < -1.0 || x*x+arch*arch >= 1.0) return 0.0;
    // Skip only the measured backing thickness inside the arched opening.
    float skin = rcp(abs(cosine));
    return float2(max(0.001,t-(OutsideWindow()?19.0:8.5)*skin),
                  t+(OutsideWindow()?8.5:19.0)*skin);
}

float3 VisibleBodies(float3 dir)
{
    if (!OutsideWindow() || Atmosphere.Realm != 0u) return 0.0; // [remake] realm skies supply their own visuals
    // [remake] Attenuate sun, moons, stars and aurora by cloud transmittance stored in SkyView.a.
    const float cloudT = saturate(AtmosphereSkyView.SampleLevel(AtmosphereSkyViewSampler, DirToSkyViewUV(dir), 0.0f).a);
    // [remake] Keep the transition continuous; a hard transmittance cutoff clips faint rays.
    AtmosphereData sky = Atmosphere;
    sky.OpenSky = 1u;
    return EvalCelestialBodies(dir, sky, AtmosphereTransmittance, ClampSampler) * (Raytracing.Sky * cloudT);
}

float3 EvalSky(float3 dir)
{
    // × Raytracing.Sky — тот же пользовательский множитель неба, что в old-пути.
    // [remake] E2 A closed interior has no line of sight to the sky. The old
    // SkyHemisphere fallback painted the outdoor average through every crack in
    // the cell geometry (blue veins on the dwemer ceiling); interiors are lit by
    // lamps, bounce and emissives now, so the sky term is gated on OpenSky.
    if (!OutsideWindow())
        return float3(0.0f, 0.0f, 0.0f);
    return AtmosphereSkyView.SampleLevel(AtmosphereSkyViewSampler, DirToSkyViewUV(dir), 0.0f).rgb * Raytracing.Sky;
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
TraceResult TraceSegment(float3 origin, float3 dir, float tMin, float tMax, inout Rng rng, float mip, bool skipWater)
{
    TraceResult res = (TraceResult)0;
    // [remake] Reject non-finite / inverted / zero-length rays before touching the acceleration structure.
    if (any(!isfinite(origin)) || any(!isfinite(dir)) || any(!isfinite(float2(tMin, tMax))) || !(tMax > tMin) || !(dot(dir, dir) > 1e-12f))
        return res;

    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = tMin; ray.TMax = tMax;

    // [remake] Стандартный цикл RayQuery: альфа-тестируемый кандидат отбрасывается
    // БЕЗ коммита, и тот же query находит следующее пересечение. Перезапуск нового
    // RayQuery с tMin = hit+eps терял пересечения между ними — отсюда «дырявая» вода
    // и листва, просвечивающая сквозь дома.
    // [remake] Same ray flags as upstream TraceRayStandard (Rays.hlsli):
    // RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_BACK_FACING_TRIANGLES.
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, WorldMask(gRemoteSide) & (gExcludeGrass ? ~16u : ~0u), ray);

    uint iter = 0u;
    [loop]
    while (q.Proceed() && iter++ < 64u)
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlpha(
                q.CandidateInstanceID(),
                q.CandidateGeometryIndex(),
                q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),
                mip,
                skipWater,
                NextFloat(rng)))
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
TraceResult TraceAlphaTested(float3 origin, float3 dir, float tMin, float tMax, inout Rng rng, float mip, bool skipWater = false)
{
    float2 gate = WindowInterval(origin,dir,tMax);
    if (gate.y <= 0.0)
    {
        TraceResult localHit = TraceSegment(origin,dir,tMin,tMax,rng,mip,skipWater);
        if (!localHit.hit && CaveSky(origin,dir))
            gRemoteSide = true;
        return localHit;
    }
    TraceResult nearHit = (TraceResult)0;
    if (gate.x > tMin)
        nearHit = TraceSegment(origin,dir,tMin,gate.x,rng,mip,skipWater);
    if (nearHit.hit || gate.y >= tMax) return nearHit;
    gRemoteSide = !gRemoteSide;
    return TraceSegment(origin,dir,max(gate.y,tMin),tMax,rng,mip,skipWater);
}

float ShadowSegment(float3 origin, float3 dir, float tMin, float tMax, bool remote)
{
    // [remake] Reject non-finite / inverted / zero-length shadow rays; treat as unshadowed.
    if (any(!isfinite(origin)) || any(!isfinite(dir)) || any(!isfinite(float2(tMin, tMax))) || !(tMax > tMin) || !(dot(dir, dir) > 1e-12f))
        return 1.0f;

    RayDesc ray;
    ray.Origin = origin; ray.Direction = dir; ray.TMin = tMin; ray.TMax = tMax;

    // [remake] ACCEPT_FIRST_HIT не мешает кандидатам приходить: альфа-тест живёт здесь,
    // иначе водопад/трава целиком экранируют солнце.
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(Scene, RAY_FLAG_NONE, WorldMask(remote) & ~16u, ray);

    uint iter = 0u;
    [loop]
    while (q.Proceed() && iter++ < 64u)
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (EvaluateCandidateAlpha(
                q.CandidateInstanceID(),
                q.CandidateGeometryIndex(),
                q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),
                0.0f,
                true,
                0.5f))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }

    return (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? 0.0f : 1.0f;
}

float TraceShadow(float3 origin, float3 dir, float tMax)
{
    float2 gate = WindowInterval(origin,dir,tMax);
    // A directional ray must end outdoors, even if a closed shell has cracks.
    if (Atmosphere.WindowSide >= 3u && tMax >= 1e5 && !CaveSky(origin,dir))
        return 0.0;
    if (Atmosphere.WindowSide > 0u && Atmosphere.WindowSide < 3u && tMax >= 1e5 && (OutsideWindow() == (gate.y > 0.0)))
        return 0.0;
    // [remake] All callers offset the shadow origin by safeEps, so TMin is exactly 0.
    if (gate.y <= 0.0)
        return ShadowSegment(origin,dir,0.0,tMax,gRemoteSide);
    if (gate.x > 0.0 && ShadowSegment(origin,dir,0.0,gate.x,gRemoteSide) == 0.0)
        return 0.0;
    return gate.y < tMax ? ShadowSegment(origin,dir,gate.y,tMax,!gRemoteSide) : 1.0;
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
float3 LightDirection(uint li, float3 nativeDir)
{
    if (Atmosphere.WindowSide == 0u || Atmosphere.WindowSide == 2u) return nativeDir;
    if (Atmosphere.SunDirection.z > 0) return Atmosphere.SunDirection;
    return li == 0 ? Atmosphere.MasserDirection : Atmosphere.SecundaDirection;
}

// [remake] Project to the common datum along the sun ray. Fade the
// outer footprint and blend optical depths across the cascade boundary.
float CloudSunVisibility(float3 position)
{
    float3 sun=Atmosphere.SunDirection;
    if (sun.z<=0.01 || Atmosphere.Realm!=0 || !Atmosphere.OpenSky || gRemoteSide) return 1.0;
    float2 xy=(position.xy-position.z*sun.xy/sun.z)/70000.0-Atmosphere.WeatherOriginKm;
    float radius=max(abs(xy.x),abs(xy.y));
    if (radius>=6.0) return 1.0;
    float2 coarse=float2(0.75,0.5)+xy*float2(0.5,1.0)/12.0;
    float tau=SolarOpticalDepth.SampleLevel(ClampSampler,coarse,0);
    if (radius<1.17)
    {
        float2 fine=float2(0.25,0.5)+xy*float2(0.5,1.0)/2.4;
        float inner=SolarOpticalDepth.SampleLevel(ClampSampler,fine,0);
        tau=lerp(inner,tau,smoothstep(0.96,1.17,radius));
    }
    // [remake] Soft transmittance floor keeps dappled cloud shadows readable on terrain.
    float shadow = lerp(0.18f,1.0f,exp(-tau*0.72f));
    return lerp(1.0f,shadow,smoothstep(0.01f,0.08f,sun.z)*(1.0f-smoothstep(5.3f,5.95f,radius)));
}

float3 EvalDirectionalIrradianceIdx(uint li,float3 position)
{
    // Closed cells have no engine sun. Evaluate the linked sky once in the
    // common coordinate system. TraceShadow gates the interior contribution.
    if ((Atmosphere.WindowSide == 1u || Atmosphere.WindowSide >= 3u))
    {
        if (Atmosphere.SunDirection.z > 0)
        {
            if (li != 0u) return 0.0;
            float3 T = AtmoDirectTransmission(AtmosphereTransmittance,ClampSampler,
                float3(0,0,kPlanetRadiusKm+Atmosphere.CameraHeightKm),Atmosphere.SunDirection);
            return ToWorkingSpace(T,Atmosphere.EnableACEScg)*Raytracing.Directional*(0.32*Atmosphere.SunIlluminance);
        }
        float3 moon = li == 0 ? Atmosphere.MasserColor*Atmosphere.MasserIntensity :
                                 Atmosphere.SecundaColor*Atmosphere.SecundaIntensity;
        return ToWorkingSpace(moon,Atmosphere.EnableACEScg)*Raytracing.Directional*0.045;
    }
    const float4 cf = (li == 0u) ? Raytracing.RemakeDirLight0ColorFade : Raytracing.RemakeDirLight1ColorFade;
    return cf.rgb * cf.w * PI * (li==0u ? CloudSunVisibility(position) : 1.0); // [remake]
}

// Offset a ray from the surface along the face normal (self-intersection guard).
// [remake] The offset scales with the coordinate magnitude: at |p| ~ 16000 one FP32
// ULP is ~0.002 units, so a fixed millimetre-sized shift rounds away and the ray
// re-hits the same triangle.
float3 OffsetRay(float3 p, float3 gn, float3 dir)
{
    const float posScale = max(max(abs(p.x), abs(p.y)), max(abs(p.z), 1.0f));
    const float offset = max(0.05f, posScale * 1e-5f);
    return p + gn * (dot(dir, gn) >= 0.0f ? offset : -offset);
}

float3 OffsetRayOut(float3 p, float3 gn)
{
    const float posScale = max(max(abs(p.x), abs(p.y)), max(abs(p.z), 1.0f));
    const float offset = max(0.05f, posScale * 1e-5f);
    return p + gn * offset;
}

#include "pathtracer/RemakeLights.hlsli"
#if !SHARC_UPDATE && (defined(WEATHER_PASS) || defined(LOCAL_WEATHER))
#include "weather/LocalWeather.hlsli"
#endif

#if !SHARC_UPDATE
// [remake] E2 - reference frame renderer (every NRD signal and the probe live here).
[numthreads(8, 8, 1)]
void MainRender(uint3 dtid : SV_DispatchThreadID)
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

    gRemoteSide = false;

    TraceResult primary = TraceAlphaTested(origin, dir, 0.1f, 1e10f, rng, 0.0f);
#if defined(LOCAL_WEATHER)
    // [remake] One representative primary ray per tile, including the exact center.
    const uint2 tiles=uint2(41,23);
    const uint2 tile=(idx*tiles)/size;
    const bool observe=all(idx==((tile*2+1)*size)/(tiles*2));
    const uint sampleSlot=24577u+2u*(tile.x+41u*tile.y);
    float cloudOpacity=0, hazeOpacity=0;
#endif

    // ---- промах: небо (ФИКС §3.16) ----
    if (!primary.hit)
    {
        // [remake] EvalSky уже умножает на Raytracing.Sky — повторное умножение
        // завышало небо в Sky^2 раз; множитель применяем только к дискам.
        // [remake] Keep celestial bodies at native resolution behind the volume.
        float3 sky;
        if (Atmosphere.OpenSky && !gRemoteSide && Atmosphere.Realm == 0u)
        {
            // Cancel alternating Bayer rows and columns with a one-texel tent.
            // Filter radiance and transmission together, before adding sky bodies.
            uint cw,ch;
            CameraClouds.GetDimensions(cw,ch);
            float2 halfTexel=0.5/float2(cw,ch);
            float2 diagonal=halfTexel*float2(1,-1);
            const float4 cloud=0.25*(
                CameraClouds.SampleLevel(ClampSampler,uv+halfTexel,0)+
                CameraClouds.SampleLevel(ClampSampler,uv-halfTexel,0)+
                CameraClouds.SampleLevel(ClampSampler,uv+diagonal,0)+
                CameraClouds.SampleLevel(ClampSampler,uv-diagonal,0));
            const float3 background = ClearBackground.SampleLevel(AtmosphereSkyViewSampler,DirToSkyViewUV(dir),0).rgb;
            const float3 bodies = EvalCelestialBodies(dir,Atmosphere,AtmosphereTransmittance,ClampSampler);
            sky = (cloud.rgb+saturate(cloud.a)*(background+bodies))*Raytracing.Sky;
#if defined(LOCAL_WEATHER)
            cloudOpacity=1-saturate(cloud.a);
#endif
        }
        else sky = EvalSky(dir)+VisibleBodies(dir);
#if defined(LOCAL_WEATHER)
        if (observe) {
            WeatherCells[sampleSlot]=float4(-1,0,0,cloudOpacity);
            WeatherCells[sampleSlot+1]=float4(dir,-1);
        }
        float skyTransmission=1;
        sky=CompositeWeather(idx,65536,sky,skyTransmission);
#endif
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
    // [remake] Approximate the partial integral with the front and absorption centroid.
    // Nearby geometry sees no background cloud. Apply transmittance to NRD factors once.
    float4 volume = float4(0,0,0,1);
    if (Atmosphere.OpenSky && !gRemoteSide && Atmosphere.Realm == 0u && h.hitT > 35.0)
    {
        const float2 depth = CloudDepthKm.SampleLevel(ClampSampler,uv,0).xy;
        const float travel = h.hitT/70000.0-depth.x;
        if (travel > 0.0)
        {
            const float4 cloud = CloudFront.SampleLevel(ClampSampler,uv,0); // [remake]
            const float fraction = 1.0-exp(-travel/max(depth.y-depth.x,0.025));
            volume = float4(cloud.rgb*(fraction*Raytracing.Sky),lerp(1.0,saturate(cloud.a),fraction));
        }
    }
    // [remake] Integrate the weather aerosol profile to the opaque hit.
    // Cloud and precipitation extinction already reside in the foreground integral.
    if (Atmosphere.OpenSky && !gRemoteSide && h.hitT>35.0 && !Camera.IsUnderwater)
    {
        float distanceKm=max(0.0,h.hitT/70000.0-Atmosphere.FogStartKm);
        float H=lerp(0.64,0.24,saturate(Atmosphere.LocalHumidity));
        float z0=max(0.0,Atmosphere.CameraHeightKm+dir.z*Atmosphere.FogStartKm-0.1);
        float z1=max(0.0,z0+distanceKm*dir.z);
        float dz=(z1-z0)/H;
        float column=abs(dz)<0.001 ? exp(-z0/H) : (exp(-z0/H)-exp(-z1/H))/dz;
        float trans=exp(-Atmosphere.HazeExtinction*distanceKm*column);
        float3 horizon=normalize(float3(dir.xy,0.06));
        float3 air=EvalSky(horizon);
        volume.rgb=lerp(air,volume.rgb,trans);
        volume.a*=trans;
#if defined(LOCAL_WEATHER)
        hazeOpacity=1-trans;
#endif
    }
    Surface s = DecodeSurface(h, NextFloat(rng), false);
    if (HasFlag(s, SurfaceFlag::TwoSided) && dot(s.Normal, dir) > 0.0f)
        FlipNormal(s);
    if (dot(s.FaceNormal, dir) > 0.0f)
        s.FaceNormal = -s.FaceNormal;

#if defined(LOCAL_WEATHER)
    if (observe) {
        WeatherCells[sampleSlot]=float4(h.hitT/70,HasFlag(s,SurfaceFlag::Water)?1:0,hazeOpacity,1-volume.a);
        WeatherCells[sampleSlot+1]=float4(h.positionWS,float(h.mesh.MeshID));
    }
    WeatherSurface(s);
    volume.rgb=CompositeWeather(idx,h.hitT,volume.rgb,volume.a);
#endif
    const float3 V = -dir;
    const float NoV = max(dot(s.Normal, V), 1e-4f);

    // ---- прямое солнце (NEE) ----
    // [remake] Источник света — движковый directional light (Raytracing.DirectionalLight:
    // цвет/интенсивность из RE::Sky, заполняет SceneTLAS), как в old-пути.
    // Atmosphere.SunIlluminance (3.8) — калибровка НЕБА, не солнца: он давал ~26x
    // пересвет直射 (белые здания) при недосвеченном небе.
    float3 directDiff = 0, directSpec = 0;
    float specVis = 0.0f;  // [probe] sun shadow-ray visibility
    const float3 sunDir = LightDirection(0,Raytracing.DirectionalLight.Direction);
    // [probe] Сырое значение ДО любой защиты: по нему видно, пропали ли inf / 0.0.
    const float3 sunIrradiance = EvalDirectionalIrradianceIdx(0u,s.Position);
    const float sunNoL = dot(s.Normal, sunDir);

    // [remake][2light] Прямой свет: DirectionalLight + (если есть) DirectionalLight2.
    const uint numDir = (Atmosphere.WindowSide == 1u || Atmosphere.WindowSide >= 3u) && Atmosphere.SunDirection.z <= 0 ? 2u : max(Raytracing.NumDirectionalLights, 1u);
    const float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);
    [loop]
    for (uint li = 0u; li < numDir && li < 2u; ++li)
    {
        Light l;
        if (li == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
        const float3 lDir = LightDirection(li,l.Direction);
        const float3 lIrr = EvalDirectionalIrradianceIdx(li,s.Position);
        const float lNoL = dot(s.Normal, lDir);
        if (!any(lIrr > 0.0f))
            continue;

        // [remake] E2 back-lit foliage: light through the leaf is a separate lobe,
        // sampled with its own shadow ray (single-sided translucency term).
        if (lNoL < 0.0f)
        {
            if (!HasFlag(s, SurfaceFlag::Foliage) || s.FoliageTranslucency <= 0.0f)
                continue;

            const float3 Pt = OffsetRay(s.Position, s.FaceNormal, lDir);
            const float visT = TraceShadow(Pt, lDir, 1e5f);
            if (visT <= 0.0f)
                continue;
            // [remake] Pine needles and woody twigs are thick: attenuate direct-sun backlit transmission
            // and apply pigment filtering so sunlit outer branches do not glow pale tan.
            const float3 transTint = kd * saturate(kd * 3.5f + 0.25f);
            directDiff += (transTint / PI) * lIrr * (-lNoL) * visT * (s.FoliageTranslucency * 0.35f);
            continue;
        }
        if (lNoL <= 0.0f)
            continue;

        const float3 P = OffsetRayOut(s.Position, s.FaceNormal);
        const float vis = TraceShadow(P, lDir, 1e5f);
        if (li == 0u)
            specVis = vis;  // [probe] видимость главного направленного света
        if (vis <= 0.0f)
            continue;

        // [remake] E2 one BSDF entry point for diffuse + GGX + fuzz + coat.
        float3 fDiff, fSpec;
        EvalSurfaceDirect(s, V, lDir, fDiff, fSpec);
        directDiff += fDiff * lIrr * lNoL * vis;
        directSpec += fSpec * lIrr * lNoL * vis;
    }

    if (OutsideWindow() && HasFlag(s, SurfaceFlag::Foliage) && s.FoliageTranslucency > 0.0f)
    {
        // [remake] Sample zenith + sun-side sky so underside needles get natural warm-green canopy fill.
        const float3 skyDirSunSide = normalize(float3(sunDir.x, sunDir.y, 0.35f));
        const float3 canopySky = 0.50f * SafeRadiance(EvalSky(float3(0.0f, 0.0f, 1.0f)))
                               + 0.50f * SafeRadiance(EvalSky(skyDirSunSide));
        float downWeight = saturate(-s.Normal.z) * 0.45f + 0.25f;
        // [remake] GrassCover tufts (mesh Type 8u) are two-sided blades: a flipped underside
        // normal would push downWeight toward 0.7 and flood shadowed grass with blue sky.
        // Keep the grass canopy fill a flat warm-neutral 0.25 instead.
        if (h.mesh.Type == 8u)
            downWeight = 0.25f;
        directDiff += kd * canopySky * s.FoliageTranslucency * downWeight * Features.LinearLighting.ambientMult;
    }

    // ---- [remake] E2: local lights (point/spot/ISL) via RIS, 1 shadow ray ----
    float3 localDiff = 0, localSpec = 0;
    float localHitDist = 1e-6f;
    SampleLocalLightsRIS(s, h.instance, V, rng, localDiff, localSpec, localHitDist);
    const bool waterSide = gRemoteSide;

    // ---- [remake] Water: reflect + refract + Beer-Lambert absorption ----
    if (HasFlag(s, SurfaceFlag::Water))
    {
        const float NoV_w = max(dot(s.Normal, V), 1e-3f);
        const float F = FresnelSchlick(s.F0.xxx, NoV_w).x;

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
            gExcludeGrass = true;  // [remake] secondary bounce: skip GrassCover
            TraceResult bounce = TraceAlphaTested(Po, R, 0.0f, 1e10f, rng, 0.0f, false);
            if (bounce.hit)
            {
                bounceHitDist = bounce.info.hitT;

                {
                    Surface sR = DecodeSurface(bounce.info, NextFloat(rng), true);
                    if (HasFlag(sR, SurfaceFlag::TwoSided) && dot(sR.Normal, R) > 0.0f)
                        FlipNormal(sR);
                    if (dot(sR.FaceNormal, R) > 0.0f)
                        sR.FaceNormal = -sR.FaceNormal;
                    const float3 reflDiffuse = sR.DiffuseAlbedo * (1.0f - sR.Metallic);
                    float3 reflBounce = reflDiffuse * (EvalSky(sR.Normal) * Features.LinearLighting.ambientMult);
                    [loop]
                    for (uint li = 0u; li < numDir && li < 2u; ++li)
                    {
                        Light l;
                        if (li == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
                        const float3 lDir = LightDirection(li,l.Direction);
                        const float3 lIrr = EvalDirectionalIrradianceIdx(li,sR.Position);
                        const float lNoL = dot(sR.Normal, lDir);
                        if (lNoL <= 0.0f || !any(lIrr > 0.0f))
                            continue;
                        const float3 P = OffsetRayOut(sR.Position, sR.FaceNormal);
                        reflBounce += sR.DiffuseAlbedo * (lIrr * lNoL * TraceShadow(P, lDir, 1e5f) / PI);
                    }
                    // [remake] E2: local lights on the reflected surface.
                    reflBounce += reflDiffuse * EvalBounceLocalLightsRIS(sR, bounce.info.instance, rng);
                    reflRadiance = reflBounce + sR.Emissive;
                }
            }
            else
            {
                reflRadiance = EvalSky(R) + VisibleBodies(R);
            }
        }

        gRemoteSide = waterSide;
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
            // [remake] skipWater=true already ignores water sheets; the offset scales with
            // world coordinates so it stays above FP32 ULP at |x|, |y| ~ 16000.
            const float underScale = max(max(abs(s.Position.x), abs(s.Position.y)), max(abs(s.Position.z), 1.0f));
            const float3 Pu = s.Position - s.FaceNormal * max(0.05f, underScale * 1e-5f);
            TraceResult underHit = TraceAlphaTested(Pu, T_dir, 0.0f, 1e10f, rng, 0.0f, true);
            if (underHit.hit)
            {
                waterDist = underHit.info.hitT;

                {
                    // [remake] Deterministic decode (isBounce = false): with the stochastic
                    // single-layer landscape pick the un-denoised Output selected a random
                    // of the 6 riverbed layers per pixel per frame, which shimmered as
                    // underwater jitter. Blending all active layers is stable here.
                    Surface sU = DecodeSurface(underHit.info, 0.5f, false);
                    if (HasFlag(sU, SurfaceFlag::TwoSided) && dot(sU.Normal, T_dir) > 0.0f)
                        FlipNormal(sU);
                    if (dot(sU.FaceNormal, T_dir) > 0.0f)
                        sU.FaceNormal = -sU.FaceNormal;
                    const float3 underDiffuse = sU.DiffuseAlbedo * (1.0f - sU.Metallic);
                    float3 underBounce = underDiffuse * (EvalSky(sU.Normal) * Features.LinearLighting.ambientMult);
                    [loop]
                    for (uint liU = 0u; liU < numDir && liU < 2u; ++liU)
                    {
                        Light l;
                        if (liU == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
                        const float3 lDir = LightDirection(liU,l.Direction);
                        const float3 lIrr = EvalDirectionalIrradianceIdx(liU,sU.Position);
                        const float lNoL = dot(sU.Normal, lDir);
                        if (lNoL <= 0.0f || !any(lIrr > 0.0f))
                            continue;
                        const float3 P = OffsetRayOut(sU.Position, sU.FaceNormal);
                        underBounce += sU.DiffuseAlbedo * (lIrr * lNoL * TraceShadow(P, lDir, 1e5f) / PI);
                    }
                    // [remake] E2: local lights on the underwater bed.
                    underBounce += underDiffuse * EvalBounceLocalLightsRIS(sU, underHit.info.instance, rng);
                    underRadiance = underBounce + sU.Emissive;
                }
            }
        }

        // Beer-Lambert absorption over the water distance; deep water converges
        // to the tinted ambient term instead of black.
        const float3 shallowTint = clamp(s.TransmissionColor, 0.02f, 0.95f);
        const float3 sigmaA = (-log(shallowTint) / 600.0f) * max(Raytracing.WaterAbsorptionScale, 0.0f);
        const float3 transmittance = exp(-sigmaA * waterDist);
        gRemoteSide = waterSide;
        const float3 waterAmbient = shallowTint * (EvalSky(float3(0.0f, 0.0f, 1.0f)) * Features.LinearLighting.ambientMult * 0.25f);
        const float3 refractedRadiance = (1.0f - F) * (underRadiance * transmittance + waterAmbient * (1.0f - transmittance));

        // Depth / viewZ / motion vectors come from the water surface position.
        const float4 currClip = mul(Camera.ViewProj, float4(s.Position - Camera.Position.xyz, 1.0f));
        const float clipDepth = currClip.z / max(currClip.w, 1e-4f);
        const float viewZ = Camera.CameraData.w / (-clipDepth * Camera.CameraData.z + Camera.CameraData.x);

        Output[idx]          = float4(volume.rgb + volume.a*(SafeRadiance(directSpec) + SafeRadiance(refractedRadiance) + SafeRadiance(s.Emissive)), 1.0f); // [remake]
        NormalRoughness[idx] = NRD_FrontEnd_PackNormalAndRoughness(normalize(lerp(s.FaceNormal, s.Normal, 0.30f)), 0.06f, 0.0f);
        DiffuseAlbedo[idx]   = 0;
        DiffuseFactor[idx]   = 0;
        DiffuseRadiance[idx] = PackNRD(0, 1e-6f, true);
        SpecularFactor[idx]  = float3(F, F, F) * volume.a; // [remake]
        const float normHitDist = (Raytracing.UseReblur != 0)
            ? REBLUR_FrontEnd_GetNormHitDist(bounceHitDist, viewZ, Raytracing.HitDistSettings.xyz, s.Roughness)
            : NRD_FrontEnd_TrimHitDistance(bounceHitDist, 0.05f);
        SpecularRadiance[idx] = PackNRD(SafeRadiance(reflRadiance), max(normHitDist, 1e-6f), true);
        Depth[idx]            = clipDepth;
        ViewDepth[idx]        = viewZ;

        const float3 wLocalPos = Interp3(h.v0.Position, h.v1.Position, h.v2.Position, h.bary);
        const float3 wPrevRoot = mul(h.xform.PrevTransform, float4(wLocalPos, 1.0f));
        const float3 wPrevWorld = mul(h.instance.PrevTransform, float4(wPrevRoot, 1.0f));
        const float4 wPrevClip = mul(Camera.PrevViewProj, float4(wPrevWorld - Camera.PositionPrev.xyz, 1.0f));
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
        const float3 rayFaceNormal = bs.isTransmission ? -s.FaceNormal : s.FaceNormal;
        const float fDot = dot(bs.L, rayFaceNormal);
        if (fDot < 0.02f)
            bs.L = normalize(bs.L + rayFaceNormal * (0.02f - fDot));
        bounceIsSpecular = bs.isSpecular;
        gExcludeGrass = true;  // [remake] secondary bounce: skip GrassCover (primary still sees it)
        if (any(bs.weight > 0.0f))
        {
            float3 throughput = bs.weight;
            // [remake][probe-fix] Русская рулетка на ЕДИНСТВЕННОМ отскоке убрана: она не
            // экономит лучи (больше одного не будет), но для воды с pSurvive=0.05 резала
            // 95% specular-отражений неба -> чёрная дрожащая вода.
            {
                const float3 P = OffsetRayOut(s.Position, rayFaceNormal);
                TraceResult bounce = TraceAlphaTested(P, bs.L, 0.0f, 1e10f, rng, 0.0f);
                if (bounce.hit)
                {
                    bounceHitDist = bounce.info.hitT;
                    // [remake] E2 early SHaRC query: resolve the secondary hit straight from
                    // the cache and skip DecodeSurface, the shadow rays and the local-light
                    // RIS whenever the voxel is already warm. On a miss the 1-bounce estimate
                    // below runs unchanged, so a cold cache is never worse than before.
                    bool bounceCached = false;
#if SHARC_QUERY
                    float3 bounceFaceN = FaceNormal(bounce.info);
                    if (dot(bounceFaceN, bs.L) > 0.0f)
                        bounceFaceN = -bounceFaceN;
                    {
                        const MaterialBaseData bBase = Materials[0].Load<MaterialBaseData>(bounce.info.mesh.GetMaterialOffset());
                        // Water is handled by the explicit mirror path above.
                        if (bBase.Type != Type::Water)
                        {
                            SharcHitData qHit = (SharcHitData)0;
                            qHit.positionWorld = bounce.info.positionWS;
                            qHit.normalWorld = bounceFaceN;
                            qHit.emissive = SafeRadiance(DecodeEmissiveFast(bounce.info));
                            float3 cachedRad = 0;
                            if (SharcGetCachedRadiance(GetRemakeSharcParameters(), qHit, cachedRad, false))
                            {
                                indirect = throughput * min(SafeRadiance(cachedRad), 50.0f);
                                bounceCached = true;
                            }
                        }
                    }
#endif
                    if (!bounceCached)
                    {
                        Surface s2 = DecodeSurface(bounce.info, NextFloat(rng), true);
                        if (HasFlag(s2, SurfaceFlag::TwoSided) && dot(s2.Normal, bs.L) > 0.0f)
                            FlipNormal(s2);
                        // Face-normal back to the ray side, otherwise the offset walks into
                        // the second surface -> self-shadowing and black patches.
                        if (dot(s2.FaceNormal, bs.L) > 0.0f)
                            s2.FaceNormal = -s2.FaceNormal;
                        // Secondary surface: sun NEE + sky + emissive.
                        // [remake] Two-tap sky hemisphere estimate: prevents horizontal ground/bark bounces
                        // from seeing only the dark zenith pixel.
                        const float3 skySampleDir2 = normalize(float3(s2.Normal.xy * 0.40f + sunDir.xy * 0.60f, 0.35f));
                        const float3 skyIrr = (0.50f * SafeRadiance(EvalSky(s2.Normal)) + 0.50f * SafeRadiance(EvalSky(skySampleDir2))) * Features.LinearLighting.ambientMult;
                        float3 bounceSun = 0;
                        float3 bounceLocal = 0;
                        [loop]
                        for (uint li2 = 0u; li2 < numDir && li2 < 2u; ++li2)
                        {
                            Light l2;
                            if (li2 == 0u) l2 = Raytracing.DirectionalLight; else l2 = Raytracing.DirectionalLight2;
                            const float3 l2Dir = LightDirection(li2,l2.Direction);
                            const float3 l2Irr = EvalDirectionalIrradianceIdx(li2,s2.Position);
                            const float l2NoL = dot(s2.Normal, l2Dir);
                            if (l2NoL <= 0.0f || !any(l2Irr > 0.0f))
                                continue;
                            const float3 P2 = OffsetRayOut(s2.Position, s2.FaceNormal);
                            bounceSun += l2Irr * l2NoL * TraceShadow(P2, l2Dir, 1e5f) / PI;
                        }
                        // [remake] E2: local lights on the secondary hit.
                        bounceLocal = EvalBounceLocalLightsRIS(s2, bounce.info.instance, rng);
                        indirect = throughput * (s2.DiffuseAlbedo * (skyIrr + bounceSun + bounceLocal) + s2.Emissive);
                        if (OutsideWindow() && HasFlag(s2, SurfaceFlag::Foliage) && s2.FoliageTranslucency > 0.0f)
                        {
                            // [remake] Foliage bounce fill from the weighted canopy sky, not the zenith only.
                            const float3 skyDirSunSide2 = normalize(float3(sunDir.x, sunDir.y, 0.35f));
                            const float3 canopySky2 = 0.45f * SafeRadiance(EvalSky(float3(0.0f, 0.0f, 1.0f)))
                                                    + 0.55f * SafeRadiance(EvalSky(skyDirSunSide2));
                            indirect += throughput * s2.DiffuseAlbedo * (1.0f - s2.Metallic) * canopySky2 * s2.FoliageTranslucency * 0.6f * Features.LinearLighting.ambientMult;
                        }
                    }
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

    // [remake][grasscover] Demodulate direct diffuse of grass tufts into NRD so 1-SPP wind
    // flicker is smoothed while the full wind animation stays on every distance.
    const bool isGrassCover = (h.mesh.Type == 8u);
    const bool grassDirect = isGrassCover && any(directDiff > 0.0f);
    if (grassDirect)
    {
        float3 dd = directDiff / max(diffFactor, 1e-5f);
        if (any(!isfinite(dd)))
            dd = float3(0.0f, 0.0f, 0.0f);
        const float ddPeak = max(max(dd.r, dd.g), dd.b);
        if (ddPeak > 15.0f)
            dd *= 15.0f / ddPeak;
        demodDiff += dd;
    }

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

    const float4 currClip = mul(Camera.ViewProj, float4(s.Position - Camera.Position.xyz, 1.0f));
    const float clipDepth = currClip.z / max(currClip.w, 1e-4f);
    const float viewZ = Camera.CameraData.w / (-clipDepth * Camera.CameraData.z + Camera.CameraData.x);

    // [remake] Output = прямой свет + эмиссия (PTComposite добавляет к нему
    // денойзенные Diffuse/Specular). Непрямое НЕ пишем в Output — иначе удвоение.
    // [remake][grasscover] Grass tufts route directDiff through NRD; keep only directSpec+emission here.
    Output[idx]           = isGrassCover
        ? float4(volume.rgb + volume.a * SafeRadiance(directSpec + s.Emissive), 1.0f)
        : float4(volume.rgb + volume.a * SafeRadiance(directDiff + directSpec + s.Emissive), 1.0f);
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
    if (grassDirect)
        effDiffDist = min(effDiffDist, max(h.hitT, 200.0f));
    if (!bounceIsSpecular || any(localDiff > 0.0f) || grassDirect)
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
    DiffuseFactor[idx]    = diffFactor * volume.a; // [remake]
    SpecularFactor[idx]   = specFactor * volume.a; // [remake]
    Depth[idx]            = clipDepth;
    // [remake] ViewDepth — линейная view-Z через ScreenToViewDepth (формат NRD),
    // а не clip.w: неверная глубина ломает репроекцию/accumulate → шум и мигание.
    ViewDepth[idx]        = viewZ;

    // Motion vectors: формат NRD — UV-дельта (prev-curr), НЕ пиксели;
    // плюс дельты глубины в .zw (репроекция NRD).
    // [remake] предыдущая позиция — по обеим матрицам цепочки (mesh + instance),
    // иначе motion vector у инстансов с неединичным трансформом неверен.
    // [remake] use prevLocalPos resolved by ResolveHit (dynamic meshes read the
    // previous-frame block of their position buffer, not the live vertices).
    const float3 prevRoot = mul(h.xform.PrevTransform, float4(h.prevLocalPos, 1.0f));
    const float3 prevWorld = mul(h.instance.PrevTransform, float4(prevRoot, 1.0f));
    const float4 prevClip = mul(Camera.PrevViewProj, float4(prevWorld - Camera.PositionPrev.xyz, 1.0f));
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

#endif // !SHARC_UPDATE

#if SHARC_UPDATE
// [remake] E2 - SHaRC update pass. One probe path per 5x5 screen block; the pixel inside the
// block rotates with the frame index so consecutive frames cover the whole cache volume.
// Only the cache write happens here: NRD signals and the probe belong to the query permutation.
void RunSharcUpdate(uint2 sharcIdx)
{
    const uint2 sharcSize = (Camera.RenderSize + 4u) / 5u;
    if (any(sharcIdx >= sharcSize))
        return;

    const uint phase = (Camera.FrameIndex + sharcIdx.x * 7u + sharcIdx.y * 13u) % 25u;
    const uint2 fullIdx = min(sharcIdx * 5u + uint2(phase % 5u, phase / 5u), Camera.RenderSize - 1u);

    Rng rng = MakeRng(fullIdx, Camera.FrameIndex);

    const float2 uv = (float2(fullIdx) + 0.5f) / float2(Camera.RenderSize);
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    const float4 view = mul(Camera.ProjInverse, float4(ndc, 1.0f, 1.0f));
    float3 dir = normalize(mul((float3x3)Camera.ViewInverse, view.xyz / view.w));
    float3 origin = Camera.Position.xyz;

    gRemoteSide = false;
    gExcludeGrass = true;  // [remake] SHaRC probes skip GrassCover: terrain/buildings/trees are enough
    SharcParameters sp = GetRemakeSharcParameters();
    SharcState state = (SharcState)0;
    SharcInit(state);

    // [remake] 3 bounces on open sky: real inter-canopy and shadow-side trunk light transport.
    const uint maxDepth = (Atmosphere.OpenSky != 0u) ? 3u : clamp(max(Raytracing.MaxBounces, 4u), 4u, 6u);
    const uint numDir = (Atmosphere.WindowSide == 1u || Atmosphere.WindowSide >= 3u) && Atmosphere.SunDirection.z <= 0 ? 2u : max(Raytracing.NumDirectionalLights, 1u);

    [loop]
    for (uint depth = 0u; depth < maxDepth; ++depth)
    {
        // [remake] Bounce origins are offset by OffsetRayOut, so TMin is exactly 0.
        const float tMin = (depth == 0u) ? 0.1f : 0.0f;
        TraceResult tr = TraceAlphaTested(origin, dir, tMin, 1e10f, rng, 0.0f, false);
        if (!tr.hit)
        {
            SharcUpdateMiss(sp, state, SafeRadiance(EvalSky(dir)));
            break;
        }

        const HitInfo h = tr.info;
        Surface s = DecodeSurface(h, NextFloat(rng), depth > 0u);
        if (HasFlag(s, SurfaceFlag::TwoSided) && dot(s.Normal, dir) > 0.0f)
            FlipNormal(s);
        if (dot(s.FaceNormal, dir) > 0.0f)
            s.FaceNormal = -s.FaceNormal;

        // Mirror water would smear its specular lobe over the diffuse voxel grid.
        if (HasFlag(s, SurfaceFlag::Water))
            break;

        const float3 V = -dir;
        float3 directDiff = 0, directSpec = 0;

        [loop]
        for (uint li = 0u; li < numDir && li < 2u; ++li)
        {
            Light l;
            if (li == 0u) l = Raytracing.DirectionalLight; else l = Raytracing.DirectionalLight2;
            const float3 lDir = LightDirection(li,l.Direction);
            const float3 lIrr = EvalDirectionalIrradianceIdx(li,s.Position);
            const float lNoL = dot(s.Normal, lDir);
            if (!any(lIrr > 0.0f))
                continue;

            if (lNoL < 0.0f)
            {
                if (!HasFlag(s, SurfaceFlag::Foliage) || s.FoliageTranslucency <= 0.0f)
                    continue;

                const float3 Pt = OffsetRay(s.Position, s.FaceNormal, lDir);
                const float visT = TraceShadow(Pt, lDir, 1e5f);
                if (visT <= 0.0f)
                    continue;
                // [remake] Same pigment-filtered, attenuated direct-sun transmission as MainRender.
                const float3 sharcKd = s.DiffuseAlbedo * (1.0f - s.Metallic);
                const float3 sharcTransTint = sharcKd * saturate(sharcKd * 3.5f + 0.25f);
                directDiff += (sharcTransTint / PI) * lIrr * (-lNoL) * visT * (s.FoliageTranslucency * 0.35f);
                continue;
            }
            if (lNoL <= 0.0f)
                continue;

            float3 lobeDiff = 0, lobeSpec = 0;
            EvalSurfaceDirect(s, V, lDir, lobeDiff, lobeSpec);
            const float3 P = OffsetRayOut(s.Position, s.FaceNormal);
            const float vis = TraceShadow(P, lDir, 1e5f);
            directDiff += lobeDiff * lIrr * lNoL * vis;
            directSpec += lobeSpec * lIrr * lNoL * vis;
        }

        // Local lights use the same RIS estimator as the reference pass.
        float3 localDiff = 0, localSpec = 0;
        float localHitDist = 1e-6f;
        SampleLocalLightsRIS(s, h.instance, V, rng, localDiff, localSpec, localHitDist);

        float3 directNonEmissive = SafeRadiance(directDiff + directSpec + localDiff + localSpec);
        if (OutsideWindow() && depth == 1u)
        {
            float3 skyT, skyB;
            MakeONB(s.Normal, skyT, skyB);
            const float3 skyDir = LocalToWorld(SampleCosineHemisphere(NextFloat2(rng)), skyT, skyB, s.Normal);
            if (TraceShadow(OffsetRayOut(s.Position, s.FaceNormal), skyDir, 1e5f) > 0.5f)
                directNonEmissive += s.DiffuseAlbedo * (1.0f - s.Metallic) * SafeRadiance(EvalSky(skyDir)) * Features.LinearLighting.ambientMult;
            if (HasFlag(s, SurfaceFlag::Foliage) && s.FoliageTranslucency > 0.0f)
            {
                // [remake] Same weighted canopy sky as MainRender.
                const float3 sharcSunDir = LightDirection(0,Raytracing.DirectionalLight.Direction);
                const float3 sharcSkyDirSunSide = normalize(float3(sharcSunDir.x, sharcSunDir.y, 0.35f));
                const float3 sharcCanopySky = 0.45f * SafeRadiance(EvalSky(float3(0.0f, 0.0f, 1.0f)))
                                           + 0.55f * SafeRadiance(EvalSky(sharcSkyDirSunSide));
                directNonEmissive += s.DiffuseAlbedo * (1.0f - s.Metallic) * sharcCanopySky * s.FoliageTranslucency * 0.6f * Features.LinearLighting.ambientMult;
            }
        }

        SharcHitData hd = (SharcHitData)0;
        hd.positionWorld = s.Position;
        hd.normalWorld = s.FaceNormal;
        hd.emissive = SafeRadiance(s.Emissive);

        if (!SharcUpdateHit(sp, state, hd, directNonEmissive, NextFloat(rng)))
            break;

        if (depth + 1u == maxDepth)
            break;

        BsdfSample bs = SampleSurface(s, V, rng);
        const float3 rayFaceNormal = bs.isTransmission ? -s.FaceNormal : s.FaceNormal;
        const float fDot = dot(bs.L, rayFaceNormal);
        if (fDot < 0.02f)
            bs.L = normalize(bs.L + rayFaceNormal * (0.02f - fDot));
        if (all(bs.weight <= 0.0f) || any(!isfinite(bs.weight)))
            break;
        SharcSetThroughput(state, bs.weight);
        origin = OffsetRayOut(s.Position, rayFaceNormal);
        dir = bs.L;
    }
}
#endif // SHARC_UPDATE

// [remake] E2 - single entry point shared by the query and update permutations.
[numthreads(8, 8, 1)]
void Main(uint3 dtid : SV_DispatchThreadID)
{
#if SHARC_UPDATE
    RunSharcUpdate(dtid.xy);
#elif defined(WEATHER_PASS)
    UpdateWeather(dtid.xy);
#else
    MainRender(dtid);
#endif
}
