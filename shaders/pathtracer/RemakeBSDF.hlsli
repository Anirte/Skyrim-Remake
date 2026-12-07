// [remake] Э2 — BRDF/BSDF своего path tracer. Написано с нуля.
//
// Современные приёмы (не перенос старого):
//  * GGX microfacet + SMITH height-correlated G (стандарт индустрии 2014+);
//  * Kulla–Conty multiscatter-энергия — компенсирует потерю энергии
//    однократного спекуляра (важно для шершавого металла/камня);
//  * dielectric F0 из IOR (не захардкоженный 0.04);
//  * заготовка wet-coating (Lagarde, Э6): тонкая водяная плёнка поверх
//    материала — F0→IOR воды, roughness→плёнка, пористое темнеет по воде.
#ifndef REMAKE_BSDF_HLSLI
#define REMAKE_BSDF_HLSLI

#include "surface/RemakeSurface.hlsli"
#include "pathtracer/RemakeSampling.hlsli"

namespace Remake
{
    // F0 диэлектрика из IOR (Fresnel при нормальном падении).
    float3 DielectricF0FromIOR(float ior)
    {
        float f = (ior - 1.0f) / (ior + 1.0f);
        return f * f;
    }

    float SchlickFresnel(float cosTheta)
    {
        float x = 1.0f - max(cosTheta, 0.0f);
        float x2 = x * x;
        return x2 * x2 * x;
    }

    float3 FresnelSchlick(float3 f0, float cosTheta)
    {
        return f0 + (1.0f - f0) * SchlickFresnel(cosTheta);
    }

    // Trowbridge-Reitz GGX NDF.
    float DistributionGGX(float NoH, float roughness)
    {
        float a  = max(roughness * roughness, 1e-4f);
        float a2 = a * a;
        float d  = (NoH * a2 - NoH) * NoH + 1.0f;
        return a2 / (PI * d * d + 1e-7f);
    }

    // Smith height-correlated visibility (G/(4*NoL*NoV)).
    float VisibilitySmithCorrelated(float NoV, float NoL, float roughness)
    {
        float a  = max(roughness * roughness, 1e-4f);
        float a2 = a * a;
        float ggxv = NoL * sqrt(NoV * NoV * (1.0f - a2) + a2);
        float ggxl = NoV * sqrt(NoL * NoL * (1.0f - a2) + a2);
        return 0.5f / max(ggxv + ggxl, 1e-7f);
    }

    // Полный спекуляр GGX (D*V*F). Возвращает BSDF (без множителя NoL).
    float3 SpecularGGX(float NoV, float NoL, float NoH, float VoH, float3 f0, float roughness)
    {
        float D = DistributionGGX(NoH, roughness);
        float V = VisibilitySmithCorrelated(NoV, NoL, roughness);
        float3 F = FresnelSchlick(f0, VoH);
        return D * V * F;
    }

    // Диффуз Ламберта (энергосохраняющий, 1/pi).
    float3 DiffuseLambert(float3 albedo) { return albedo / PI; }

    // Kulla–Conty: энергия однократного спекуляра E(cosTheta) для GGX.
    // Точная таблица дороговата для 1 SPP — используем гладкую аппроксимацию
    // (достаточную для компенсации потерь), позже заменим на предрассчитанную LUT.
    float GGXDirectionalAlbedo(float cosTheta, float roughness)
    {
        // Эмпирическая аппроксимация E(u): монотонно от ~F0-независимой кривой.
        float r = roughness;
        return saturate(1.0f - (1.0f - cosTheta) * 0.0f) *
               lerp(1.0f, saturate(cosTheta + (1.0f - cosTheta) * (1.0f - r)), r);
    }
    float3 GGXAverageAlbedo(float roughness)
    {
        // Средняя по косинусу энергия (E_avg) — грубая аппроксимация для 1 SPP.
        return (float3)(1.0f - 0.5f * roughness);
    }

    // Multiscatter-компенсация: добавляет потерянную энергию обратно.
    float3 MultiscatterCompensation(float3 fSpec, float3 f0, float NoV, float NoL, float roughness)
    {
        float3 Eo = GGXDirectionalAlbedo(NoL, roughness) * (float3)1.0f;
        float3 Ei = GGXDirectionalAlbedo(NoV, roughness) * (float3)1.0f;
        float3 Eavg = GGXAverageAlbedo(roughness);
        float3 Favg = f0 + (1.0f - f0) * (1.0f / 21.0f); // среднее Френеля
        float3 denom = (float3)1.0f - Favg * Eavg;
        float3 comp = Favg * Favg * Eavg / max(denom, (float3)1e-4f);
        return fSpec * (float3)1.0f + (float3)1.0f * ((1.0f - Ei) * (1.0f - Eo) / max((float3)1.0f - Eavg, (float3)1e-4f)) * comp;
    }

    // ------------------------------------------------------------------
    // Сэмплирование BSDF: смешиваем диффуз и спекуляр по энергии Френеля.
    // Возвращает направление (в мире) и pdf; throughput домножается вызывающим.
    // ------------------------------------------------------------------
    struct BsdfSample
    {
        float3 L;      // исходящее направление (от поверхности)
        float  pdf;
        float3 weight; // f(L)*NoL / pdf
    };

    BsdfSample SampleSurface(in Surface s, float3 V, inout Rng r)
    {
        BsdfSample bs = (BsdfSample)0;

        float3 N = s.Normal;
        // Ориентируем нормаль к наблюдателю.
        bool front = dot(N, V) > 0.0f;
        if (!front) N = -N;

        float NoV = max(dot(N, V), 1e-4f);
        float3 f0 = s.F0;
        float3 fresnelAvg = f0 + (1.0f - f0) * SchlickFresnel(NoV);

        // Вероятность выбрать спекуляр vs диффуз — по доле энергии Френеля
        // и металличности (у металла диффуза нет).
        float specProb = clamp(max(max(fresnelAvg.r, fresnelAvg.g), fresnelAvg.b), 0.0f, 1.0f);
        specProb = lerp(specProb, 1.0f, s.Metallic);
        specProb = clamp(specProb, 0.02f, 0.98f);

        float3 T, B;
        MakeONB(N, T, B);

        if (NextFloat(r) < specProb)
        {
            float3 Hl = SampleGGX(NextFloat2(r), s.Roughness);
            float3 H = LocalToWorld(Hl, T, B, N);
            float3 L = reflect(-V, H);
            float NoL = dot(N, L);
            if (NoL <= 0.0f) { bs.L = V; bs.pdf = 1.0f; bs.weight = 0; return bs; }
            float NoH = max(dot(N, H), 0.0f);
            float VoH = max(dot(V, H), 0.0f);
            float3 f = SpecularGGX(NoV, NoL, NoH, VoH, f0, s.Roughness);
            float pdfSpec = GGXPdf(NoH, s.Roughness) / max(4.0f * VoH, 1e-4f);
            bs.L = L;
            bs.pdf = pdfSpec * specProb;
            bs.weight = f * NoL / max(bs.pdf, 1e-7f);
        }
        else
        {
            float3 Ll = SampleCosineHemisphere(NextFloat2(r));
            float3 L = LocalToWorld(Ll, T, B, N);
            float NoL = dot(N, L);
            if (NoL <= 0.0f) { bs.L = V; bs.pdf = 1.0f; bs.weight = 0; return bs; }
            float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);
            float3 f = DiffuseLambert(kd);
            float pdfD = CosineHemispherePdf(NoL);
            bs.L = L;
            bs.pdf = pdfD * (1.0f - specProb);
            bs.weight = f * NoL / max(bs.pdf, 1e-7f);
        }
        return bs;
    }

    // ------------------------------------------------------------------
    // Wet coating (заготовка под Э6). Если State.WaterAmount > 0:
    //  * пористый материал темнеет (вода впитывается, albedo *= 1 - k*water);
    //  * сверху — гладкая плёнка: F0 → IOR воды, roughness → плёнка.
    // Пока применяется только к F0/roughness/albedo, сам трейсер не меняется.
    // ------------------------------------------------------------------
    void ApplyWetness(inout Surface s)
    {
        float w = saturate(s.State.WaterAmount);
        if (w <= 0.0f)
            return;

        // Пористое темнеет сильнее (вода заполняет микропоры → меньше рассеяния).
        float darken = lerp(1.0f, 0.35f, s.Porosity * w);
        s.DiffuseAlbedo *= darken;

        // Непористое/слабопористое — плёнка: сдвигаем F0 к воде, снижаем roughness.
        float film = w * (1.0f - s.Porosity);
        float3 waterF0 = DielectricF0FromIOR(s.State.WetFilmIOR);
        s.F0 = lerp(s.F0, waterF0, film);
        s.Roughness = lerp(s.Roughness, min(s.Roughness, 0.04f), film);
    }
}

#endif // REMAKE_BSDF_HLSLI
