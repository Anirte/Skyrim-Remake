// [remake] Э2 — декод материала Skyrim -> Remake::Surface. Написано с нуля.
//
// Читает interop-контракты (LightingMaterialData/EffectMaterialData/...) и
// текстуры bindless-массива; выдаёт ЕДИНЫЙ Remake::Surface с каналами remаке
// (пористость, слои). Vanilla-значения переводим в физический PBR по своим
// правилам (не копируем upstream-эвристики).
#ifndef REMAKE_MATERIAL_HLSLI
#define REMAKE_MATERIAL_HLSLI

#include "surface/RemakeSurface.hlsli"
#include "pathtracer/RemakeGeometry.hlsli"
#include "pathtracer/RemakeSampling.hlsli"

#include "interop/Material/Skyrim/EffectMaterialData.hlsli"
#include "interop/Material/Skyrim/GlowmapMaterialData.hlsli"
#include "interop/Material/Skyrim/WaterMaterialData.hlsli"
// [remake] E2 extra material contracts (landscape layers, tints, facegen).
#include "interop/Material/Skyrim/LandscapeMaterialData.hlsli"
#include "interop/Material/Skyrim/HairTintMaterialData.hlsli"
#include "interop/Material/Skyrim/FacegenMaterialData.hlsli"
#include "interop/Material/Skyrim/FacegenTintMaterialData.hlsli"
#include "include/ColorConversions.hlsli"

namespace Remake
{
    float3 VanillaDiffuseToLinear(float3 srgb)
    {
        return pow(max(srgb, 0.0f), 1.85f);
    }

    // Ванильный specular (specColor * power) -> roughness.
    // Собственная калибровка: power [0..~1000] логарифмически в roughness.
    float VanillaRoughness(float specPower, float specScale)
    {
        const float p = max(specPower * specScale, 1.0f);
        // Beckmann-эквивалент: roughness = sqrt(2 / (power + 2)) — стандартный
        // физический перевод Blinn-Phong -> GGX (Karis 2013, формула, не код).
        return saturate(sqrt(2.0f / (p + 2.0f)));
    }

    float3 SampleTexture(uint16_t idx, float2 uv, float mip)
    {
        Texture2D tex = Textures[NonUniformResourceIndex(idx)];
        return tex.SampleLevel(DefaultSampler, uv, mip).rgb;
    }
    float4 SampleTexture4(uint16_t idx, float2 uv, float mip)
    {
        Texture2D tex = Textures[NonUniformResourceIndex(idx)];
        return tex.SampleLevel(DefaultSampler, uv, mip);
    }

    // Переводит линейный sRGB текстурный цвет в рабочее пространство кадра
    // (ACEScg при Features.LinearLighting.enableACEScg, иначе остаётся sRGB-linear).
    float3 ToWorking(float3 srgbLinear)
    {
        return Features.LinearLighting.enableACEScg ? sRGBToAP1(srgbLinear) : srgbLinear;
    }

    // [remake] E2 shared tangent-space normal application with degenerate guards:
    // a zero/NaN normal map sample must never leak into the shading basis.
    void ApplyTangentNormal(inout Surface s, in HitInfo h, float3 nTS)
    {
        const float l2 = dot(nTS, nTS);
        if (!(l2 > 1e-6f) || !isfinite(l2))
            return;
        nTS *= rsqrt(l2);
        float3 N = h.tangentWS * nTS.x + h.bitangentWS * nTS.y + h.normalWS * nTS.z;
        const float nl2 = dot(N, N);
        if (!(nl2 > 1e-6f) || !isfinite(nl2))
            return;
        N *= rsqrt(nl2);
        // Keep the shading normal on the same side as the geometric one.
        if (dot(N, h.normalWS) > 0.0f)
            s.Normal = N;

        const float3 tOrtho = h.tangentWS - s.Normal * dot(h.tangentWS, s.Normal);
        const float tl2 = dot(tOrtho, tOrtho);
        if (tl2 > 1e-6f)
        {
            s.Tangent = tOrtho * rsqrt(tl2);
            s.Bitangent = cross(s.Normal, s.Tangent);
        }
        else
        {
            MakeONB(s.Normal, s.Tangent, s.Bitangent);
        }
    }

    // [remake] E2 model-space normal map: the texture already stores normals in the
    // mesh's object space, so it must go through the object->world rotation instead
    // of the tangent basis (vanilla LightingOverlayModelSpatialNormals).
    void ApplyModelSpaceNormal(inout Surface s, in HitInfo h, uint16_t texIdx, float2 uv, float mip)
    {
        float3 nMS = SampleTexture(texIdx, uv, mip).xzy * 2.0f - 1.0f;
        const float nMSLengthSq = dot(nMS, nMS);
        if (!(nMSLengthSq > 1e-6f) || !isfinite(nMSLengthSq))
            return;
        nMS *= rsqrt(nMSLengthSq);
        // [remake] the map normal lives in bone space: rotate it by the interpolated bone
        // quaternion before object->world, otherwise an animated face keeps a stale
        // model-space normal and shading pops while the actor moves.
        if (dot(h.boneQuat.xyz, h.boneQuat.xyz) > 1e-6f)
            nMS = nMS + 2.0f * cross(h.boneQuat.xyz, cross(h.boneQuat.xyz, nMS) + h.boneQuat.w * nMS);
        const float3x3 objectToWorld = mul((float3x3)h.instance.Transform, (float3x3)h.xform.Transform);
        float3 N = mul(objectToWorld, nMS);
        const float l2 = dot(N, N);
        if (!(l2 > 1e-6f) || !isfinite(l2))
            return;
        N *= rsqrt(l2);
        // [remake] soft projection into the geometric front hemisphere instead of a hard
        // 180-degree flip: on cheek/nose silhouette the flip used to be discontinuous.
        if (dot(N, h.normalWS) < 0.0f)
            N = normalize(N - h.normalWS * dot(N, h.normalWS) + h.normalWS * 0.05f);
        s.Normal = N;
        MakeONB(s.Normal, s.Tangent, s.Bitangent);
    }

    // [remake] E2 approximate ray-cone mip level (reduces normal-map aliasing on terrain/cobbles)
    float ComputeRayConeMip(uint16_t texIdx, float hitT)
    {
        if (texIdx == 0xFFFFu)
            return 0.0f;
        uint w = 1024u, h = 1024u, mips = 1u;
        Textures[NonUniformResourceIndex(texIdx)].GetDimensions(0u, w, h, mips);
        const float worldCone = max(Raytracing.PixelConeSpreadAngle * hitT, 1e-4f);
        const float texelsPerHit = worldCone * (float(max(w, h)) / 256.0f);
        const float mip = 0.5f * log2(max(texelsPerHit * texelsPerHit, 1.0f)) + Raytracing.TexLODBias;
        return clamp(mip, 0.0f, float(max((int)mips - 1, 0)));
    }

    // [remake] E2 fast emissive decode: SHaRC stores emissive separately from the
    // bounced radiance and the early cache query runs BEFORE DecodeSurface, so the
    // emissive term has to be recovered without paying for albedo/normal/layer
    // fetches. Water returns 0: its mirror lobe is not diffuse cache content.
    float3 DecodeEmissiveFast(in HitInfo h)
    {
        if (h.mesh.Type == 8u)
            return 0.0f;

        const MaterialBaseData base = Materials[0].Load<MaterialBaseData>(h.mesh.GetMaterialOffset());
        if (base.Type == Type::Water)
            return 0.0f;

        const float2 uv = base.TexCoord(h.uv);

        [branch]
        if (base.Type == Type::Effect)
        {
            const EffectMaterialData fx = Materials[0].Load<EffectMaterialData>(h.mesh.GetMaterialOffset());
            float4 src = float4(1, 1, 1, 1);
            if (fx.SourceTexture != 0xFFFFu)
                src = SampleTexture4(fx.SourceTexture, uv, ComputeRayConeMip(fx.SourceTexture, h.hitT));
            return ToWorking(h.props.EmissiveColor.rgb * src.rgb * src.a) * Features.LinearLighting.effectLightingMult;
        }

        const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(h.mesh.GetMaterialOffset());

        [branch]
        if (mat.Feature == Feature::kGlowMap)
        {
            const GlowmapMaterialData glow = Materials[0].Load<GlowmapMaterialData>(h.mesh.GetMaterialOffset());
            if (glow.GlowTexture == 0xFFFFu)
                return 0.0f;
            const float3 g = TransferFunctions::SRGBToLinear(SampleTexture(glow.GlowTexture, uv, ComputeRayConeMip(glow.GlowTexture, h.hitT)));
            const float3 emitColor = TransferFunctions::SRGBToLinear(h.props.EmissiveColor.rgb) * h.props.EmissiveColor.a;
            return ToWorking(g * emitColor) * Features.LinearLighting.glowmapMult;
        }

        if (h.props.EmissiveColor.a > 0.0f && (h.props.ShaderFlags & ShaderFlags::kOwnEmit))
        {
            if (mat.DiffuseTexture == 0xFFFFu)
                return 0.0f;
            const float3 emitColor = TransferFunctions::SRGBToLinear(h.props.EmissiveColor.rgb) * h.props.EmissiveColor.a;
            return ToWorking(emitColor * TransferFunctions::SRGBToLinear(
                SampleTexture(mat.DiffuseTexture, uv, ComputeRayConeMip(mat.DiffuseTexture, h.hitT))));
        }

        // [remake] Not emissive at all: not a single texture fetch was paid for it.
        return 0.0f;
    }

    // Строит поверхность из хита. alphaTest coverage уже проверен вызывающим.
    Surface DecodeSurface(in HitInfo h, float landRand = 0.5f, bool isBounce = false)
    {
        Surface s = MakeDefault();
        s.Position    = h.positionWS;
        s.GeomNormal  = h.normalWS;
        s.GeomTangent = h.tangentWS;
        s.FaceNormal  = FaceNormal(h);
        s.Tangent     = h.tangentWS;
        s.Bitangent   = h.bitangentWS;
        s.Normal      = h.normalWS;
        s.MipLevel    = 0.0f; // TODO: ray cone -> mip (Э2.1)
        // [remake] E2 the coat film starts flat on the geometric surface; normal maps
        // below refine the base layer only (a clearcoat is microscopically smooth).
        s.CoatNormal  = h.normalWS;

        // Двусторонние материалы: разворачиваем базис к лучу позже (FlipNormal).
        if (h.props.ShaderFlags & ShaderFlags::kTwoSided)
            s.Flags |= SurfaceFlag::TwoSided;
        if (h.props.AlphaFlags & AlphaFlags::Test)
            s.Flags |= SurfaceFlag::AlphaTested;
        if (h.props.AlphaFlags & AlphaFlags::Blend)
            s.Flags |= SurfaceFlag::AlphaBlended;

        [branch]
        if (h.mesh.Type == 8u)
        {
            // [remake][grasscover] Dedicated shading path: h.color.rgb already holds
            // vertex shade [0.68..1.0] * linear ACEScg biome tint (avoids material slot 0).
            const float3 bladeShade = saturate(h.color.rgb);
            s.DiffuseAlbedo = max(bladeShade, float3(0.05f, 0.04f, 0.02f));
            s.Flags |= SurfaceFlag::TwoSided | SurfaceFlag::Foliage;
            s.FoliageTranslucency = 0.42f;
            s.F0 = float3(0.008f, 0.008f, 0.008f);
            s.Metallic = 0.0f;
            s.Porosity = 0.0f;
            s.Emissive = 0.0f;

            const float distSmooth = saturate((h.hitT - 450.0f) / 1200.0f);
            s.Normal = normalize(lerp(s.Normal, float3(0.0f, 0.0f, 1.0f), distSmooth * 0.88f));
            MakeONB(s.Normal, s.Tangent, s.Bitangent);
            s.Roughness = lerp(0.92f, 0.99f, distSmooth);
            return s;
        }

        const MaterialBaseData base = Materials[0].Load<MaterialBaseData>(h.mesh.GetMaterialOffset());
        const float2 uv = base.TexCoord(h.uv);

        [branch]
        if (base.Type == Type::Effect)
        {
            // Effect-материалы: эмиссивные (огонь, магия). Без диффуза.
            const EffectMaterialData fx = Materials[0].Load<EffectMaterialData>(h.mesh.GetMaterialOffset());
            float4 src = float4(1, 1, 1, 1);
            if (fx.SourceTexture != 0xFFFFu)
                src = SampleTexture4(fx.SourceTexture, uv, s.MipLevel);
            float3 emit = h.props.EmissiveColor.rgb * src.rgb * src.a;
            s.DiffuseAlbedo = 0;
            s.Emissive = ToWorking(emit) * Features.LinearLighting.effectLightingMult;
            s.Flags |= SurfaceFlag::Emissive;
            s.Roughness = 1.0f;
            s.Porosity = 0.0f;
            return s;
        }

        [branch]
        if (base.Type == Type::Water)
        {
            // [remake][probe] Вода: диэлектрик с IOR 1.333, почти гладкий. Раньше вода
            // попадала в Lighting-путь (rough=0.9, albedo=0) и была чёрной.
            const WaterMaterialData water = Materials[0].Load<WaterMaterialData>(h.mesh.GetMaterialOffset());

            s.Flags |= SurfaceFlag::Water;
            s.DiffuseAlbedo = float3(0.0f, 0.0f, 0.0f);
            s.Roughness     = 0.02f;
            s.Metallic      = 0.0f;
            s.IOR           = 1.333f;
            s.F0            = float3(0.0204f, 0.0204f, 0.0204f);  // ((1.333-1)/(1.333+1))^2
            s.Porosity      = 0.0f;
            s.Emissive      = 0;

            // ShallowColor is stored as encoded sRGB in the engine material: decode
            // to linear, then convert to the working space (ACEScg when enabled).
            s.TransmissionColor = ToWorking(TransferFunctions::SRGBToLinear(saturate((float3)water.ShallowColor)));

            // [remake] Calm wave normals. NormalScrollN is ALREADY the per-frame accumulated
            // UV offset written by the engine for BSWaterShader, so it must NOT be scaled by
            // Camera.Time again: the old code scrolled at Camera.Time^2 speed and stood still
            // on the very first frames (Time == 0), which read as frozen water.
            float2 nXY = 0.0f;
            const float worldCone = max(Raytracing.PixelConeSpreadAngle * h.hitT, 1e-4f);  // [remake]
            const uint waveLayers[3] = { water.NormalsTexture1, water.NormalsTexture2, water.NormalsTexture3 };
            const float uvScales[3]  = { water.UVScale1, water.UVScale2, water.UVScale3 };
            const float2 scrolls[3]  = { (float2)water.NormalScroll1, (float2)water.NormalScroll2, (float2)water.NormalScroll3 };
            const float amps[3]      = { water.Amplitude1, water.Amplitude2, water.Amplitude3 };

            bool usedFlowmap = false;
#if !SHARC_UPDATE
            // [remake] Rivers additionally carry a flow map: NormalsTexture4 is a detail
            // layer advected by it. The flow map itself is a screen-independent object-space
            // lookup owned by the water shader, so it lives only in the frame permutation.
            if ((h.props.WaterFlags & WaterFlags::kEnableFlowmap) != 0u &&
                water.NormalsTexture4 != 0xFFFFu &&
                Raytracing.WaterObjectUV.x > 0.5f)
            {
                const float2 flowUV = (float2(h.props.ProjectedUVParams.xy) + h.uv) / Raytracing.WaterObjectUV.x;
                const float2 flowDir = WaterFlowMap.SampleLevel(DefaultSampler, flowUV, 0.0f).xy * 2.0f - 1.0f;

                if (dot(flowDir, flowDir) > 1e-4f)
                {
                    usedFlowmap = true;
                    // Dual-phase advection: two copies of the same tile half a period apart,
                    // cross-faded by the sawtooth weight so the wrap seam is invisible.
                    const float flowSpeed = 0.25f;
                    const float phase0 = frac(Camera.Time * flowSpeed);
                    const float phase1 = frac(Camera.Time * flowSpeed + 0.5f);
                    const float flowBlend = abs(2.0f * phase0 - 1.0f);

                    const float2 tileUV = h.positionWS.xy / 256.0f;
                    const float uvScalePerUnit4 = 1.0f / 256.0f;
                    uint tw4 = 512u, th4 = 512u, tmips4 = 1u;
                    Textures[NonUniformResourceIndex(water.NormalsTexture4)].GetDimensions(0u, tw4, th4, tmips4);
                    const float texelsPerHit4 = worldCone * uvScalePerUnit4 * float(max(tw4, th4));
                    const float flowMip = clamp(0.5f * log2(max(texelsPerHit4 * texelsPerHit4, 1.0f)) + 0.75f,
                                                0.5f, float(max((int)tmips4 - 1, 0)));
                    const float2 n4a = SampleTexture(water.NormalsTexture4, tileUV - flowDir * phase0 * 0.6f, flowMip).xy * 2.0f - 1.0f;
                    const float2 n4b = SampleTexture(water.NormalsTexture4, tileUV - flowDir * phase1 * 0.6f, flowMip).xy * 2.0f - 1.0f;
                    nXY += lerp(n4a, n4b, flowBlend) * 0.10f;
                }
            }
#endif
            if (!usedFlowmap)
            {
                const float2 kWaveDrift[3] = { float2(0.08f, 0.04f), float2(-0.06f, 0.09f), float2(0.11f, -0.07f) }; // [remake]
                [loop]
                for (uint wi = 0u; wi < 3u; ++wi)
                {
                    if (waveLayers[wi] == 0xFFFFu)
                        continue;

                    // [remake] Two tiling conventions exist: lake/pond/canal sheets tile the
                    // normal map in metres of world space (UVScaleN), while flowing water
                    // samples it with the mesh UV (kWaterVertexUV).
                    const bool useVertexUV = (h.props.WaterFlags & WaterFlags::kVertexUV) != 0u;
                    const float uvScalePerUnit = 1.0f / max(abs(uvScales[wi]), 1.0f);
                    const float2 scrollOffset = kWaveDrift[wi] * Camera.Time; // [remake]
                    float2 wuv;
                    if (useVertexUV)
                    {
                        const float denom = max(abs(uvScales[wi]) * 0.001f, 1e-4f);
                        wuv = h.uv / denom + scrollOffset;
                    }
                    else
                    {
                        const float denom = max(abs(uvScales[wi]), 1.0f);
                        wuv = h.positionWS.xy / denom + scrollOffset;
                    }

                    // [remake] ray-cone footprint of this layer in texels -> mip level
                    uint tw = 512u, th = 512u, tmips = 1u;
                    Textures[NonUniformResourceIndex(waveLayers[wi])].GetDimensions(0u, tw, th, tmips);
                    const float texelsPerHit = worldCone * uvScalePerUnit * float(max(tw, th));
                    const float waveMip = clamp(0.5f * log2(max(texelsPerHit * texelsPerHit, 1.0f)) + 0.25f,
                                                0.25f, float(max((int)tmips - 1, 0)));
                    const float2 texN = SampleTexture((uint16_t)waveLayers[wi], wuv, waveMip).xy * 2.0f - 1.0f;
                    nXY += texN * (0.18f * clamp(amps[wi], 0.0f, 1.5f));
                }
                if (waveLayers[0] == 0xFFFFu && waveLayers[1] == 0xFFFFu &&
                    waveLayers[2] == 0xFFFFu && water.NormalsTexture4 != 0xFFFFu)
                {
                    const float2 tileUV = h.positionWS.xy / 256.0f;
                    uint tw4 = 512u, th4 = 512u, tmips4 = 1u;
                    Textures[NonUniformResourceIndex(water.NormalsTexture4)].GetDimensions(0u, tw4, th4, tmips4);
                    const float texelsPerHit4 = worldCone / 256.0f * float(max(tw4, th4));
                    const float mip4 = clamp(0.5f * log2(max(texelsPerHit4 * texelsPerHit4, 1.0f)) + 0.75f,
                                             0.5f, float(max((int)tmips4 - 1, 0)));
                    const float2 n4a = SampleTexture(water.NormalsTexture4, tileUV + Camera.Time * float2(0.09f, 0.05f), mip4).xy * 2.0f - 1.0f;
                    const float2 n4b = SampleTexture(water.NormalsTexture4, tileUV + Camera.Time * float2(-0.07f, 0.08f), mip4).xy * 2.0f - 1.0f;
                    nXY += (n4a + n4b) * 0.16f;
                }
            }
            float3 nTS = float3(nXY, 1.0f);
            // Degenerate guard (NaN / near-zero -> keep geometric normal).
            const float l2 = dot(nTS, nTS);
            if (l2 > 1e-6f && isfinite(l2))
            {
                nTS *= rsqrt(l2);
                float3 N = h.tangentWS * nTS.x + h.bitangentWS * nTS.y + h.normalWS * nTS.z;
                const float nl2 = dot(N, N);
                if (nl2 > 1e-6f && isfinite(nl2))
                {
                    N *= rsqrt(nl2);
                    s.Normal = dot(N, h.normalWS) >= 0.0f ? N : -N;
                    float3 T = h.tangentWS - s.Normal * dot(h.tangentWS, s.Normal);
                    const float tl2 = dot(T, T);
                    if (tl2 > 1e-6f)
                    {
                        s.Tangent = T * rsqrt(tl2);
                        s.Bitangent = cross(s.Normal, s.Tangent);
                    }
                    else
                    {
                        MakeONB(s.Normal, s.Tangent, s.Bitangent);
                    }
                }
            }
            return s;
        }

        // Основной путь: Lighting (включая glow/face/hair/parallax — пока единый
        // базовый декод; фичи добавляются инкрементально на Э2.x).
        const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(h.mesh.GetMaterialOffset());

        // [remake] E2 ray-cone mip estimate for every quad sampled below.
        s.MipLevel = ComputeRayConeMip(mat.DiffuseTexture, h.hitT);

        // [remake] E2 landscape gate. Vanilla terrain chunks reach the tracer either
        // as kMultiTexLand (8) or kMultiTexLandLODBlend (19), and the shader property
        // carries kMultiTextureLandscape regardless of the feature id, so all three
        // signals are accepted here.
        const bool isLand = ((h.props.ShaderFlags & ShaderFlags::kMultiTextureLandscape) != 0u)
            || (mat.Feature == Feature::kMultiTexLand)
            || (mat.Feature == Feature::kMultiTexLandLODBlend);

        // [remake] E2 Layer decode. Vanilla landscape packs up to 6 quads weighted by
        // vertex paint; every other lighting material is a single quad. Both paths
        // leave the same three outputs: albedoLinear / tangent normal / spec mask.
        float3 albedoLinear = 0.0f;
        float  specMask = 1.0f;
        bool   applyTangentNormal = false;
        float3 nTS = float3(0.0f, 0.0f, 1.0f);
        float3 nTSAccum = float3(0.0f, 0.0f, 0.0f);

        [branch]
        if (isLand)
        {
            const LandscapeMaterialData land = Materials[0].Load<LandscapeMaterialData>(h.mesh.GetMaterialOffset());

            // Layer 0 reuses the inherited lighting material textures.
            const uint16_t diffTex[6] = { mat.DiffuseTexture, land.DiffuseTexture1, land.DiffuseTexture2,
                                          land.DiffuseTexture3, land.DiffuseTexture4, land.DiffuseTexture5 };
            const uint16_t normTex[6] = { mat.NormalTexture, land.NormalTexture1, land.NormalTexture2,
                                          land.NormalTexture3, land.NormalTexture4, land.NormalTexture5 };

            float w[6] = { h.land0.x, h.land0.y, h.land0.z, h.land0.w, h.land1.x, h.land1.y };
            float wSum = 0.0f;
            [unroll]
            for (uint li = 0u; li < 6u; ++li)
                w[li] = max(w[li], 0.0f);

            if (isBounce)
            {
                // [remake] E2 bounce path: keep the full weight mass, the single layer is
                // picked proportionally below, so the estimator stays unbiased.
                [unroll]
                for (uint lb = 0u; lb < 6u; ++lb)
                    wSum += w[lb];
            }
            else
            {
                // [remake] E2 perf: on a primary hit drop micro layers (<3% paint weight)
                // before sampling anything, then renormalise over what is left so the
                // albedo keeps its energy and no noise appears in Output.
                [unroll]
                for (uint lp = 0u; lp < 6u; ++lp)
                {
                    if (w[lp] <= 0.03f)
                        w[lp] = 0.0f;
                    wSum += w[lp];
                }
            }
            // No vertex paint weights on this triangle -> fall back to layer 0.
            if (wSum <= 1e-4f)
            {
                w[0] = 1.0f;
                wSum = 1.0f;
            }

            float specWeight = 0.0f;
            float specAlpha = 0.0f;
            uint  layersUsed = 0u;

            if (isBounce)
            {
                // [remake] E2 perf: a secondary hit needs one albedo sample, so exactly one
                // layer is chosen with probability w_i / wSum and sampled without a normal
                // map or specular mask - the geometric normal is enough at bounce depth.
                const float pick = landRand * wSum;
                uint chosen = 0u;
                float acc = 0.0f;
                [unroll]
                for (uint lc = 0u; lc < 6u; ++lc)
                {
                    acc += w[lc];
                    if (pick < acc)
                    {
                        chosen = lc;
                        break;
                    }
                }
                albedoLinear = (diffTex[chosen] != 0xFFFFu)
                    ? VanillaDiffuseToLinear(SampleTexture(diffTex[chosen], uv, s.MipLevel))
                    : float3(1.0f, 1.0f, 1.0f);
                layersUsed = 1u;
            }
            else
            {
                [loop]
                for (uint i = 0u; i < 6u; ++i)
                {
                    if (w[i] <= 1e-3f)
                        continue;
                    const float lw = w[i] / wSum;
                    ++layersUsed;

                    if (diffTex[i] != 0xFFFFu)
                        albedoLinear += lw * VanillaDiffuseToLinear(SampleTexture(diffTex[i], uv, s.MipLevel));
                    else
                        albedoLinear += lw;

                    if (normTex[i] != 0xFFFFu)
                    {
                        const float4 lt = SampleTexture4(normTex[i], uv, s.MipLevel);
                        nTSAccum += lw * (lt.xyz * 2.0f - 1.0f);
                        specAlpha += lw * lt.a;
                        specWeight += lw;
                        applyTangentNormal = true;
                    }
                }
            }

            // Only a fully degenerate blend (no layer passed the weight gate) falls
            // back to white; a genuinely dark quad must stay dark.
            if (layersUsed == 0u)
                albedoLinear = float3(1.0f, 1.0f, 1.0f);

            // Landscape quad textures have no packed specular mask; the material's
            // own specularColorScale drives the highlight instead.
            if (specWeight > 1e-4f)
                specMask = saturate(specAlpha / specWeight);

            float noGrassSum = 0.0f;
            [unroll]
            for (uint ngi = 0u; ngi < 6u; ++ngi)
            {
                if ((land.NoGrassLayerMask & (1u << ngi)) != 0u)
                    noGrassSum += w[ngi] / wSum;
            }
            // [remake] Far tundra HLOD beyond Ring 1 (75..105 m+) with a running wind wave to the horizon.
            if (h.hitT > 5200.0f && noGrassSum < 0.20f && (h.props.ShaderFlags & ShaderFlags::kSnow) == 0u && h.normalWS.z > 0.72f)
            {
                const float farTime = float(Camera.FrameIndex) * 0.016f;
                const float farWave = sin(dot(h.positionWS.xy, float2(0.82f, 0.57f)) * 0.012f - farTime * 1.4f);
                const float3 farTundraWave = float3(0.16f, 0.14f, 0.06f) * (1.0f + 0.14f * farWave);
                const float farGrassBlend = saturate((h.hitT - 5200.0f) / 2000.0f) * 0.48f * saturate((0.20f - noGrassSum) / 0.20f);
                albedoLinear = lerp(albedoLinear, farTundraWave, farGrassBlend);
            }

            nTS = nTSAccum;
        }
        else
        {
            // [remake][grass3d] Procedural opaque grass carries no alpha card: take the biome colour
            // from the centre of a coarse mip instead of a sharp alpha-cut point sample.
            const bool grassOpaque3D = base.Type == Type::Grass
                && (h.props.AlphaFlags & (AlphaFlags::Test | AlphaFlags::Blend)) == 0u;
            float2 sampleUv = uv;
            float sampleMip = s.MipLevel;
            if (grassOpaque3D)
            {
                sampleUv = float2(0.5f, 0.5f);
                sampleMip = 6.0f;
            }

            float4 diffuse = float4(1, 1, 1, 1);
            if (mat.DiffuseTexture != 0xFFFFu)
            {
                diffuse = SampleTexture4(mat.DiffuseTexture, sampleUv, sampleMip);

                // [remake] Alpha-weighted edge fetch: mip filtering bleeds the white RGB of texels with
                // alpha = 0 into the needle silhouette. Gather the four bilinear texels, drop those below
                // the cutout and renormalize, so cutout edges keep foliage colour instead of turning white.
                const bool edgeCutout = !grassOpaque3D && (h.props.AlphaFlags & AlphaFlags::Test) != 0u && diffuse.a < 0.98f;
                if (edgeCutout)
                {
                    const float cutoff = ((h.props.ShaderFlags & ShaderFlags::kTwoSided) != 0u)
                        ? min((float)h.props.AlphaThreshold, 0.35f)
                        : (float)h.props.AlphaThreshold;

                    Texture2D edgeTex = Textures[NonUniformResourceIndex(mat.DiffuseTexture)];
                    uint edgeW = 1, edgeH = 1;
                    edgeTex.GetDimensions(edgeW, edgeH);
                    const float2 ef = frac(uv * float2(edgeW, edgeH) - 0.5f);
                    const float4 bw = float4((1.0f - ef.x) * ef.y, ef.x * ef.y, ef.x * (1.0f - ef.y), (1.0f - ef.x) * (1.0f - ef.y));

                    float4 gA, gR, gG, gB;
                    if (base.Type == Type::Grass)
                    {
                        gA = edgeTex.GatherAlpha(ClampSampler, uv);
                        gR = edgeTex.GatherRed(ClampSampler, uv);
                        gG = edgeTex.GatherGreen(ClampSampler, uv);
                        gB = edgeTex.GatherBlue(ClampSampler, uv);
                    }
                    else
                    {
                        gA = edgeTex.GatherAlpha(DefaultSampler, uv);
                        gR = edgeTex.GatherRed(DefaultSampler, uv);
                        gG = edgeTex.GatherGreen(DefaultSampler, uv);
                        gB = edgeTex.GatherBlue(DefaultSampler, uv);
                    }

                    const float4 weights = bw * step(cutoff, gA);
                    const float wsum = dot(weights, 1.0f);
                    if (wsum > 1e-4f)
                    {
                        diffuse.rgb = float3(dot(gR, weights), dot(gG, weights), dot(gB, weights)) / wsum;
                    }
                    else
                    {
                        // All four corners sit just below the cutout: keep the most opaque corner colour.
                        const float maxA = max(max(gA.x, gA.y), max(gA.z, gA.w));
                        diffuse.rgb = (maxA == gA.x) ? float3(gR.x, gG.x, gB.x)
                                    : (maxA == gA.y) ? float3(gR.y, gG.y, gB.y)
                                    : (maxA == gA.z) ? float3(gR.z, gG.z, gB.z)
                                                     : float3(gR.w, gG.w, gB.w);
                    }
                }
            }

            // [remake][grass3d] Root->tip gradient from the generated vertex colour (the generic
            // kVertexColors path below would otherwise apply it twice when the flag is present).
            if (grassOpaque3D && (h.props.ShaderFlags & ShaderFlags::kVertexColors) == 0u)
                diffuse.rgb *= h.color.rgb;

            albedoLinear = (base.Type == Type::Lighting && mat.Feature != Feature::kEye)
                ? VanillaDiffuseToLinear(diffuse.rgb)
                : TransferFunctions::SRGBToLinear(diffuse.rgb);

            // [remake] E2 a secondary hit skips the normal map: one fetch less per bounce
            // and the geometric normal carries the diffuse lobe well enough.
            if (!isBounce)
            {
                // Normal map (tangent space). Model-space maps are handled below.
                if (mat.NormalTexture != 0xFFFFu && (h.props.ShaderFlags & ShaderFlags::kModelSpaceNormals) == 0)
                {
                    nTS = SampleTexture(mat.NormalTexture, uv, s.MipLevel) * 2.0f - 1.0f;
                    applyTangentNormal = true;
                }

                // Specular mask lives in the normal map alpha.
                specMask = 1.0f;
                if (mat.NormalTexture != 0xFFFFu)
                    specMask = SampleTexture4(mat.NormalTexture, uv, s.MipLevel).a;
            }
        }

        // [remake] Vertex colors modulate albedo (vanilla does the same under
        // kVertexColors); they are stored sRGB-encoded, so decode to linear first.
        if (h.props.ShaderFlags & ShaderFlags::kVertexColors)
        {
            float3 vertexLinear = TransferFunctions::SRGBToLinear(h.color.rgb);
            const float peak = max(vertexLinear.r, max(vertexLinear.g, vertexLinear.b));
            if (peak > 1e-4f)
                vertexLinear /= peak;
            albedoLinear *= vertexLinear;
        }

        // [remake] E2 per-feature tints. The interop Feature namespace keeps the
        // legacy name kSkinTint for value 5, which in the Skyrim engine enum is
        // BSShaderMaterial::Feature::kFaceGenRGBTint (same number), so the branch
        // below is the FaceGenRGBTint path.
        [branch]
        if (mat.Feature == Feature::kHairTint)
        {
            const HairTintMaterialData hair = Materials[0].Load<HairTintMaterialData>(h.mesh.GetMaterialOffset());
            albedoLinear *= saturate(TransferFunctions::SRGBToLinear((float3)hair.TintColor) * 2.0f);
        }
        else if (mat.Feature == Feature::kFaceGen)
        {
            const FacegenMaterialData fg = Materials[0].Load<FacegenMaterialData>(h.mesh.GetMaterialOffset());
            if (fg.TintTexture != 0xFFFFu)
            {
                const float3 tint = TransferFunctions::SRGBToLinear(SampleTexture(fg.TintTexture, uv, s.MipLevel));
                albedoLinear *= lerp(1.0f, tint * 2.0f, 0.5f);
            }
            if (fg.SubsurfaceTexture != 0xFFFFu)
                s.Flags |= SurfaceFlag::Subsurface;
        }
        else if (mat.Feature == Feature::kSkinTint)
        {
            const FacegenTintMaterialData fgt = Materials[0].Load<FacegenTintMaterialData>(h.mesh.GetMaterialOffset());
            const float3 skinTint = TransferFunctions::SRGBToLinear((float3)fgt.TintColor);
            if (any(skinTint > 1e-4f))
                albedoLinear *= lerp(1.0f, skinTint * 2.0f, 0.5f);
        }

        s.DiffuseAlbedo = ToWorking(albedoLinear);

        if (mat.Feature == Feature::kFaceGen || mat.Feature == Feature::kSkinTint)
        {
            s.FuzzWeight = 0.12f;
            s.FuzzColor = s.DiffuseAlbedo * 1.25f;
            s.FuzzRoughness = 0.55f;
        }

        // [remake] a zero/NaN normal map sample would turn normalize() into NaN and
        // produce black/white polygons; the guard lives inside ApplyTangentNormal.
        if (applyTangentNormal)
            ApplyTangentNormal(s, h, nTS);

        // [remake] E2 model-space normal maps (vanilla kModelSpaceNormals props).
        if (!isLand && !isBounce && mat.NormalTexture != 0xFFFFu
            && (h.props.ShaderFlags & ShaderFlags::kModelSpaceNormals) != 0)
            ApplyModelSpaceNormal(s, h, mat.NormalTexture, uv, s.MipLevel);

        // [remake] E2 snow gets a real micro-fibre sheen layer instead of a flat
        // albedo tweak: multi-scattering between ice crystals adds the frost rim.
        if (h.props.ShaderFlags & ShaderFlags::kSnow)
        {
            s.FuzzWeight = 0.25f;
            s.FuzzColor = ToWorking(float3(0.85f, 0.92f, 1.0f));
            s.FuzzRoughness = 0.45f;
        }

        // [remake] E2 landscape quads always carry a specular response (their alpha
        // mask drives it), independent of the prop-level kSpecular flag.
        const bool hasSpec = isLand || (h.props.ShaderFlags & ShaderFlags::kSpecular) != 0;

        s.Roughness = hasSpec ? VanillaRoughness(mat.SpecularPower, mat.SpecularColorScale * specMask) : 0.9f;

        // [remake] E2 natural skin roughness range
        if (mat.Feature == Feature::kFaceGen || mat.Feature == Feature::kSkinTint)
            s.Roughness = clamp(s.Roughness, 0.55f, 0.85f);

        if (mat.Feature == Feature::kEye)
        {
            s.Roughness = clamp(s.Roughness, 0.15f, 0.45f);
            s.CoatWeight = 1.0f;
            s.CoatIOR = 1.376f;
            s.CoatRoughness = 0.03f;
            s.CoatNormal = s.Normal;
        }

        // Диэлектрический F0: ванильный specularColor — это tint блика; физически
        // для не-металлов F0 ~ 0.04 * tint (умеренный, не «выжженный» металл).
        float3 specTint = TransferFunctions::SRGBToLinear(mat.SpecularColor);
        // [remake] physical dielectric F0 = 0.04 (IOR ~1.5) avoids glassy glare on stone
        s.F0 = hasSpec ? 0.04f * specTint * saturate(mat.SpecularColorScale) : float3(0.02f, 0.02f, 0.02f);
        s.Metallic = 0.0f; // ваниль почти не имеет настоящих металлов; TruePBR придёт на Э2.x

        // Glowmap -> эмиссия
        if (mat.Feature == Feature::kGlowMap)
        {
            const GlowmapMaterialData glow = Materials[0].Load<GlowmapMaterialData>(h.mesh.GetMaterialOffset());
            if (glow.GlowTexture != 0xFFFFu)
            {
                // [remake] EmissiveColor — sRGB-цвет с альфой-яркостью: без .a тусклые
                // лампы светят на 100% и выжигают геометрию.
                float3 g = TransferFunctions::SRGBToLinear(SampleTexture(glow.GlowTexture, uv, s.MipLevel));
                float3 emitColor = TransferFunctions::SRGBToLinear(h.props.EmissiveColor.rgb) * h.props.EmissiveColor.a;
                s.Emissive = ToWorking(g * emitColor) * Features.LinearLighting.glowmapMult;
                if (any(s.Emissive > 0.0f))
                    s.Flags |= SurfaceFlag::Emissive;
            }
        }
        else if (h.props.EmissiveColor.a > 0.0f && (h.props.ShaderFlags & ShaderFlags::kOwnEmit))
        {
            const float3 emitColor = TransferFunctions::SRGBToLinear(h.props.EmissiveColor.rgb) * h.props.EmissiveColor.a;
            s.Emissive = ToWorking(emitColor * albedoLinear);
            s.Flags |= SurfaceFlag::Emissive;
        }

        // Листва: двусторонняя альфа-тестируемая — translucency-заготовка (Э2.x)
        // [remake][grass3d] Opaque 3D grass has no alpha test, but keeps foliage translucency.
        const bool grassOpaqueFoliage = (base.Type == Type::Grass || h.mesh.Type == 8u)
            && (h.props.AlphaFlags & (AlphaFlags::Test | AlphaFlags::Blend)) == 0u;
        if ((h.props.ShaderFlags & ShaderFlags::kTwoSided) && ((h.props.AlphaFlags & AlphaFlags::Test) || grassOpaqueFoliage))
        {
            s.Flags |= SurfaceFlag::Foliage;
            s.FoliageTranslucency = 0.42f; // [remake] read the underside of canopies instead of black shadow
            s.Roughness = max(s.Roughness, 0.80f); // [remake] E2 prevent glossy plastic specular on pine needles and leaves
            s.F0 = min(s.F0, float3(0.015f, 0.015f, 0.015f)); // [remake] limit foliage specular
            if (base.Type == Type::Grass || h.mesh.Type == 8u)
            {
                const float distSmooth = saturate((h.hitT - 550.0f) / 1400.0f);
                const float3 upWS = float3(0.0f, 0.0f, 1.0f);
                s.Normal = normalize(lerp(s.Normal, upWS, distSmooth * 0.85f));
                s.Roughness = lerp(s.Roughness, 0.98f, distSmooth);
            }
        }

        // Пористость (Э6): таблица по классу фичи, позже per-TextureSet через RemakeExtract.
        s.Porosity = (isLand || mat.Feature == Feature::kLODLand) ? 0.6f
                   : (s.Flags & SurfaceFlag::Foliage) ? 0.75f
                   : (mat.Feature == Feature::kEye) ? 0.0f
                   : 0.3f;
        if (s.Porosity > 0.0f)
            s.Flags |= SurfaceFlag::Porous;

        // Vertex paint (Э8): веса слоёв едут в Surface, сам height-blend включится
        // когда RemakeExtract начнёт заполнять слои (ландшафт: land0/land1 уже в h).
        if (h.props.ShaderFlags & ShaderFlags::kVertexColors)
            s.Flags |= SurfaceFlag::HasVertexPaint;

        return s;
    }
}

#endif // REMAKE_MATERIAL_HLSLI