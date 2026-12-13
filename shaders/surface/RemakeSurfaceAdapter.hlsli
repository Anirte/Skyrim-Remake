// [remake] Э1 — адаптер границы: upstream-данные <-> Remake::Surface.
//
// Зачем: пока наш стек работает «лесами» рядом с upstream (этапы Э1–Э2),
// первичные данные приходят из GBuffer CERT (struct Surface, shaders/include/Surface.hlsli)
// и из ReSTIR/SHaRC payload (PackedSurfaceData). Адаптер переводит их в наш
// контракт, ДОЗАПОЛНЯЯ каналы, которых в upstream нет (пористость, слои,
// деформация) — из данных нашего extraction-слоя (src/Remake/Extract).
//
// Логика написана с нуля. Из чужого кода используются только сами структуры
// (формат данных) — никакие функции upstream не вызываются.
#ifndef REMAKE_SURFACE_ADAPTER_HLSLI
#define REMAKE_SURFACE_ADAPTER_HLSLI

#include "surface/RemakeSurface.hlsli"
#include "include/Surface.hlsli"               // upstream struct Surface (формат)
#include "interop/PackedSurfaceData.hlsli"     // ReSTIR/SHaRC payload (формат)

namespace Remake
{
    // Дефолтная пористость по классу материала, пока нет таблицы per-TextureSet
    // (Э6). Значения — физическая оценка по Lagarde (Remember Me):
    //   камень/бетон/штукатурка ~0.4-0.6, дерево ~0.5-0.7, ткань ~0.8,
    //   металл/стекло/глазурь ~0.0-0.1.
    // Ключуется по upstream materialFeature (PSD_GetMaterialFeature) до появления
    // нашей таблицы PorosityKey(FormID) из RemakeExtract.
    float DefaultPorosity(uint materialFeature)
    {
        // feature ids совпадают с RE::BSShaderMaterial::Feature:
        // 0 Default, 1 EnvironmentMap, 2 GlowMap, 3 Parallax, 4 FaceGen,
        // 5 FaceGenRGBTint, 6 HairTint, 7 ParallaxOcc, 8 MultilayerParallax,
        // 9 TreeAnim, 10 LODObjects, 11 MultiIndexSnow, 12 Landscape,
        // 13 LODLandscape, 14 Dismemberment, 15 Grass
        switch (materialFeature)
        {
        case 1:  return 0.05;  // EnvironmentMap — глазурь/лак
        case 9:  return 0.70;  // TreeAnim — листва/кора
        case 11: return 0.55;  // MultiIndexSnow — снег (пористый)
        case 12: return 0.50;  // Landscape — грунт/камень, среднее
        case 13: return 0.50;  // LODLandscape
        case 15: return 0.75;  // Grass — трава (очень пористая)
        default: return 0.35;  // камень/дерево/ткань ванильных мешей
        }
    }

    // -----------------------------------------------------------------------
    // upstream Surface -> Remake::Surface (граница GBuffer)
    // -----------------------------------------------------------------------
    Surface FromUpstream(in ::Surface src, uint materialFeature)
    {
        Surface s = MakeDefault();

        s.Position          = src.Position;
        s.GeomNormal        = src.GeomNormal;
        s.GeomTangent       = src.GeomTangent;
        s.Normal            = src.Normal;
        s.Tangent           = src.Tangent;
        s.Bitangent         = src.Bitangent;
        s.FaceNormal        = src.FaceNormal;

        s.DiffuseAlbedo     = src.DiffuseAlbedo;
        s.F0                = src.F0;
        s.Roughness         = src.Roughness;
        s.Metallic          = src.Metallic;
        s.IOR               = src.IOR;
        s.Emissive          = src.Emissive;
        s.AO                = src.AO;
        s.FoliageTranslucency = src.FoliageTranslucency;
        s.MipLevel          = src.MipLevel;

        // Наши каналы: до появления SSS-таблиц — дефолт по классу материала.
        s.Porosity = DefaultPorosity(materialFeature);

        uint flags = SurfaceFlag::None;
        if (any(src.Emissive > 0.0))
            flags |= SurfaceFlag::Emissive;
        if (materialFeature == 15 || materialFeature == 9)
            flags |= SurfaceFlag::Foliage;
        if (s.Porosity > 0.2)
            flags |= SurfaceFlag::Porous;
        s.Flags = flags;

        s.State = MakeEmptyState();
        return s;
    }

    // -----------------------------------------------------------------------
    // PackedSurfaceData -> Remake::Surface (граница ReSTIR/SHaRC payload)
    // -----------------------------------------------------------------------
    Surface FromPacked(PackedSurfaceData d)
    {
        Surface s = MakeDefault();

        s.Position   = d.posW;
        s.Normal     = PSD_UnpackOct(d.packedNormal);
        s.Tangent    = PSD_UnpackOct(d.packedTangent);
        s.Bitangent  = PSD_UnpackOct(d.packedBitangent);
        s.FaceNormal = PSD_UnpackOct(d.packedFaceNormal);
        s.GeomNormal = s.FaceNormal;
        s.GeomTangent = s.Tangent;

        s.DiffuseAlbedo = PSD_UnpackColor(d.diffuseAlbedo);
        s.F0            = PSD_UnpackColor(d.specularF0);
        s.Roughness     = f16tof32(d.roughMetallic & 0xFFFFu);
        s.Metallic      = f16tof32((d.roughMetallic >> 16) & 0xFFFFu);

        uint feature = PSD_GetMaterialFeature(d);
        s.Porosity = DefaultPorosity(feature);
        s.MipLevel = 0.0;

        uint flags = SurfaceFlag::None;
        if (PSD_SurfaceHasSpecularTransmission(d))
            flags |= SurfaceFlag::AlphaBlended;
        if (s.Porosity > 0.2)
            flags |= SurfaceFlag::Porous;
        s.Flags = flags;

        s.State = MakeEmptyState();
        return s;
    }

    // -----------------------------------------------------------------------
    // Remake::Surface -> PackedSurfaceData (обратно в payload для NRD/SHaRC).
    // Паковщики PSD_* — из interop (контракт данных), не логика.
    // -----------------------------------------------------------------------
    PackedSurfaceData ToPacked(in Surface s, float3 viewDir, float viewDepth)
    {
        return PSD_Pack(
            s.Position, s.Normal, s.Tangent, s.Bitangent,
            s.FaceNormal, viewDir,
            s.DiffuseAlbedo, s.F0,
            s.Roughness, s.Metallic,
            0u /* materialFeature: свой стек не использует ванильные feature id */,
            HasFlag(s, SurfaceFlag::AlphaBlended),
            viewDepth);
    }

    // -----------------------------------------------------------------------
    // height-blend (Э8): смесь слоёв по весам vertex paint + height-картам.
    // Алгоритм — стандартный UE LB Height Blend (см. план, §«Источники»):
    //   hMax = max(Layer.Height + weight); w_i = saturate((H_i + weight_i - hMax)/blendWidth)
    // с последующей нормализацией. Написан с нуля, без кода Epic/Ubisoft.
    // Вызывается только при Flags & HasVertexPaint и LayerCount >= 2.
    // -----------------------------------------------------------------------
    void BlendLayers(in MaterialLayer layers[REMAKE_MAX_MATERIAL_LAYERS],
                     in float weights[REMAKE_MAX_MATERIAL_LAYERS], uint layerCount, float blendWidth,
                     out float3 albedo, out float3 normalTS,
                     out float roughness, out float metallic, out float porosity)
    {
        // [remake] E2 weights live in a caller-owned array, not in the live Surface.
        float h[REMAKE_MAX_MATERIAL_LAYERS];
        float w = 1e-4; // эпсилон нормализации
        float hMax = -1e9;

        uint n = min(layerCount, REMAKE_MAX_MATERIAL_LAYERS);
        [loop]
        for (uint i = 0; i < n; ++i)
        {
            h[i] = layers[i].Height + weights[i];
            hMax = max(hMax, h[i]);
        }

        albedo    = float3(0, 0, 0);
        normalTS  = float3(0, 0, 0);
        roughness = 0;
        metallic  = 0;
        porosity  = 0;

        [loop]
        for (uint j = 0; j < n; ++j)
        {
            float wj = saturate((h[j] - hMax) / max(blendWidth, 1e-5));
            w += wj;

            albedo    += layers[j].Albedo * wj;
            normalTS  += layers[j].Normal * wj;
            roughness += layers[j].Roughness * wj;
            metallic  += layers[j].Metallic * wj;
            porosity  += layers[j].Porosity * wj;
        }

        float invW = 1.0 / w;
        albedo    *= invW;
        normalTS   = normalize(normalTS * invW + float3(0, 0, 1e-4));
        roughness *= invW;
        metallic  *= invW;
        porosity  *= invW;
    }

    // Применение смешанных слоёв к активной поверхности (Э8).
    void ApplyBlended(inout Surface s, in MaterialLayer layers[REMAKE_MAX_MATERIAL_LAYERS],
                      in float weights[REMAKE_MAX_MATERIAL_LAYERS], uint layerCount, float blendWidth)
    {
        if (!HasFlag(s, SurfaceFlag::HasVertexPaint) || layerCount < 2)
            return;

        float3 albedo, normalTS;
        float rough, metal, por;
        BlendLayers(layers, weights, layerCount, blendWidth, albedo, normalTS, rough, metal, por);

        s.DiffuseAlbedo = albedo;
        s.Roughness     = rough;
        s.Metallic      = metal;
        s.Porosity      = por;
        // normalTS — в tangent space слоёв; переводим в мировой базис
        float3 n = ToWorld(s, normalTS);
        s.Normal    = normalize(n);
        s.Tangent   = normalize(s.Tangent - s.Normal * dot(s.Tangent, s.Normal));
        s.Bitangent = cross(s.Normal, s.Tangent);
    }
}

#endif // REMAKE_SURFACE_ADAPTER_HLSLI
