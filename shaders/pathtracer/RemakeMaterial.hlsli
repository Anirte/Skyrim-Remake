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
#include "include/ColorConversions.hlsli"

namespace Remake
{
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

    // Строит поверхность из хита. alphaTest coverage уже проверен вызывающим.
    Surface DecodeSurface(in HitInfo h)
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

        // Двусторонние материалы: разворачиваем базис к лучу позже (FlipNormal).
        if (h.props.ShaderFlags & ShaderFlags::kTwoSided)
            s.Flags |= SurfaceFlag::TwoSided;
        if (h.props.AlphaFlags & AlphaFlags::Test)
            s.Flags |= SurfaceFlag::AlphaTested;
        if (h.props.AlphaFlags & AlphaFlags::Blend)
            s.Flags |= SurfaceFlag::AlphaBlended;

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

        // Основной путь: Lighting (включая glow/face/hair/parallax — пока единый
        // базовый декод; фичи добавляются инкрементально на Э2.x).
        const LightingMaterialData mat = Materials[0].Load<LightingMaterialData>(h.mesh.GetMaterialOffset());

        float4 diffuse = float4(1, 1, 1, 1);
        if (mat.DiffuseTexture != 0xFFFFu)
            diffuse = SampleTexture4(mat.DiffuseTexture, uv, s.MipLevel);

        float3 albedoLinear = TransferFunctions::SRGBToLinear(diffuse.rgb);
        // vertex color модулирует альбедо (ванильный рендер так делает при kVertexColors)
        if (h.props.ShaderFlags & ShaderFlags::kVertexColors)
            albedoLinear *= h.color.rgb;

        s.DiffuseAlbedo = ToWorking(albedoLinear);

        // Normal map
        if (mat.NormalTexture != 0xFFFFu && (h.props.ShaderFlags & ShaderFlags::kModelSpaceNormals) == 0)
        {
            float3 nTS = SampleTexture(mat.NormalTexture, uv, s.MipLevel) * 2.0f - 1.0f;
            nTS = normalize(nTS);
            float3 N = normalize(h.tangentWS * nTS.x + h.bitangentWS * nTS.y + h.normalWS * nTS.z);
            // Ориентация shading-нормали к геометрической (защита от артефактов)
            if (dot(N, h.normalWS) > 0.0f)
                s.Normal = N;
            s.Tangent = normalize(h.tangentWS - s.Normal * dot(h.tangentWS, s.Normal));
            s.Bitangent = cross(s.Normal, s.Tangent);
        }

        // Specular: ваниль хранит цвет+power в материале, маска — в normal.a.
        float specMask = 1.0f;
        if (mat.NormalTexture != 0xFFFFu)
            specMask = SampleTexture4(mat.NormalTexture, uv, s.MipLevel).a;

        const bool hasSpec = (h.props.ShaderFlags & ShaderFlags::kSpecular) != 0;
        s.Roughness = hasSpec ? VanillaRoughness(mat.SpecularPower, mat.SpecularColorScale * specMask) : 0.9f;

        // Диэлектрический F0: ванильный specularColor — это tint блика; физически
        // для не-металлов F0 ~ 0.04 * tint (умеренный, не «выжженный» металл).
        float3 specTint = TransferFunctions::SRGBToLinear(mat.SpecularColor);
        s.F0 = hasSpec ? 0.08f * specTint * saturate(mat.SpecularColorScale) : float3(0.02f, 0.02f, 0.02f);
        s.Metallic = 0.0f; // ваниль почти не имеет настоящих металлов; TruePBR придёт на Э2.x

        // Glowmap -> эмиссия
        if (mat.Feature == Feature::kGlowMap)
        {
            const GlowmapMaterialData glow = Materials[0].Load<GlowmapMaterialData>(h.mesh.GetMaterialOffset());
            if (glow.GlowTexture != 0xFFFFu)
            {
                float3 g = TransferFunctions::SRGBToLinear(SampleTexture(glow.GlowTexture, uv, s.MipLevel));
                s.Emissive = ToWorking(g * h.props.EmissiveColor.rgb) * Features.LinearLighting.glowmapMult;
                if (any(s.Emissive > 0.0f))
                    s.Flags |= SurfaceFlag::Emissive;
            }
        }
        else if (h.props.EmissiveColor.a > 0.0f && (h.props.ShaderFlags & ShaderFlags::kOwnEmit))
        {
            s.Emissive = ToWorking(h.props.EmissiveColor.rgb * albedoLinear);
            s.Flags |= SurfaceFlag::Emissive;
        }

        // Листва: двусторонняя альфа-тестируемая — translucency-заготовка (Э2.x)
        if ((h.props.ShaderFlags & ShaderFlags::kTwoSided) && (h.props.AlphaFlags & AlphaFlags::Test))
        {
            s.Flags |= SurfaceFlag::Foliage;
            s.FoliageTranslucency = 0.35f;
        }

        // Пористость (Э6): таблица по классу фичи, позже per-TextureSet через RemakeExtract.
        s.Porosity = (mat.Feature == Feature::kMultiTexLand || mat.Feature == Feature::kLODLand) ? 0.6f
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