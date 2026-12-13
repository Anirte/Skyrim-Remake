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

    float3 BaseF90(in Surface s)
    {
        // A cutout represents many differently oriented needles. Approximate
        // their reduced coherent glint while preserving normal-incidence F0.
        const float smoothness = 1.0f - saturate(s.Roughness);
        return HasFlag(s, SurfaceFlag::Foliage) ? max(s.F0, smoothness * smoothness) : 1.0f;
    }

    float3 FresnelSchlick(float3 f0, float cosTheta, float3 f90 = 1.0f)
    {
        return f0 + (f90 - f0) * SchlickFresnel(cosTheta);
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
    float3 SpecularGGX(float NoV, float NoL, float NoH, float VoH, float3 f0, float roughness, float3 f90 = 1.0f)
    {
        float D = DistributionGGX(NoH, roughness);
        float V = VisibilitySmithCorrelated(NoV, NoL, roughness);
        float3 F = FresnelSchlick(f0, VoH, f90);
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
    float3 MultiscatterCompensation(float3 fSpec, float3 f0, float NoV, float NoL, float roughness, float3 f90)
    {
        float3 Eo = GGXDirectionalAlbedo(NoL, roughness) * (float3)1.0f;
        float3 Ei = GGXDirectionalAlbedo(NoV, roughness) * (float3)1.0f;
        float3 Eavg = GGXAverageAlbedo(roughness);
        float3 Favg = f0 + (f90 - f0) * (1.0f / 21.0f); // среднее Френеля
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
        float3 L;          // исходящее направление (от поверхности)
        float  pdf;
        float3 weight;     // f(L)*NoL / pdf
        bool   isSpecular; // [remake][probe] какой лепесток выбран — для Diffuse/Specular NRD
        bool   isTransmission; // diffuse sample crosses the thin surface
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
        const float roughDamp = 1.0f - 0.75f * s.Roughness;
        const float3 f90 = BaseF90(s);
        const float3 fresnelVis = f0 + (f90 - f0) * (SchlickFresnel(NoV) * roughDamp);
        const float specLuma = max(max(fresnelVis.r, fresnelVis.g), fresnelVis.b) * lerp(1.0f, 0.25f, s.Roughness);
        float3 kdFull = s.DiffuseAlbedo * (1.0f - s.Metallic);
        float diffLuma = max(max(kdFull.r, kdFull.g), kdFull.b);
        float totalLuma = specLuma + diffLuma;
        float specProb = (totalLuma > 1e-6f) ? (specLuma / totalLuma) : 1.0f;
        float maxSpecProb = (s.Roughness > 0.6f && s.Metallic < 0.5f) ? 0.35f : 0.85f;
        specProb = (diffLuma > 1e-6f) ? clamp(specProb, 0.02f, maxSpecProb) : 1.0f;

        // Local basis from the shading tangent: VNDF needs V in the SAME basis the
        // half-vector is built in. Falls back to an arbitrary ONB if the tangent
        // degenerated (water without vertex tangents, flipped normals).
        float3 T, B;
        T = s.Tangent - N * dot(s.Tangent, N);
        const float tLen2 = dot(T, T);
        if (tLen2 > 1e-8f && isfinite(tLen2))
        {
            T *= rsqrt(tLen2);
            B = cross(N, T);
        }
        else
        {
            MakeONB(N, T, B);
        }

        if (NextFloat(r) < specProb)
        {
            // GGX spherical-cap VNDF (Dupuy & Benyoub 2023). Sampling the visible
            // normals makes the estimator exactly G2/G1 * F: no D, no VoH division,
            // and no fireflies from grazing angles the way SampleGGX produced.
            const float3 Ve = float3(dot(V, T), dot(V, B), NoV);
            const float3 Hl = SampleGGX_VNDF(Ve, NextFloat2(r), s.Roughness);
            const float3 H = LocalToWorld(Hl, T, B, N);
            const float3 L = reflect(-V, H);
            const float NoL = dot(N, L);
            bs.isSpecular = true;
            if (NoL <= 0.0f) { bs.L = V; bs.pdf = 1.0f; bs.weight = 0; return bs; }
            const float NoH = max(dot(N, H), 0.0f);
            const float VoH = max(dot(V, H), 0.0f);

            const float a  = max(s.Roughness * s.Roughness, 1e-4f);
            const float a2 = a * a;
            const float sV = sqrt(NoV * NoV * (1.0f - a2) + a2);
            const float sL = sqrt(NoL * NoL * (1.0f - a2) + a2);
            // Smith height-correlated: G2/G1 (VNDF exact weight) and G1 for the pdf.
            const float g2OverG1 = (NoL * (NoV + sV)) / max(NoL * sV + NoV * sL, 1e-7f);
            const float3 F = FresnelSchlick(f0, VoH, f90);
            const float G1 = (2.0f * NoV) / max(NoV + sV, 1e-7f);
            const float pdfSpec = (DistributionGGX(NoH, s.Roughness) * G1) / max(4.0f * NoV, 1e-7f);

            bs.L = L;
            bs.pdf = max(pdfSpec * specProb, 1e-7f);
            bs.weight = g2OverG1 * F / max(specProb, 1e-6f);
        }
        else
        {
            const float tFrac = HasFlag(s, SurfaceFlag::Foliage) ? clamp(s.FoliageTranslucency, 0.0f, 0.55f) : 0.0f; // [remake] more diffuse energy leaves the leaf towards the sky
            const bool transmit = tFrac > 0.0f && NextFloat(r) < tFrac;
            float3 Ll = SampleCosineHemisphere(NextFloat2(r));
            float3 sampleN = transmit ? -N : N;
            float3 L = LocalToWorld(Ll, T, transmit ? -B : B, sampleN);
            float NoL = dot(sampleN, L);
            bs.isSpecular = false;
            bs.isTransmission = transmit;
            if (NoL <= 0.0f) { bs.L = V; bs.pdf = 1.0f; bs.weight = 0; return bs; }
            float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);
            float fraction = transmit ? tFrac : (1.0f - tFrac);
            float pdfD = CosineHemispherePdf(NoL);
            bs.L = L;
            bs.pdf = pdfD * (1.0f - specProb) * fraction;
            bs.weight = DiffuseLambert(kd) * fraction * NoL / max(bs.pdf, 1e-7f);
        }
        return bs;
    }

    // ------------------------------------------------------------------
    // [remake] E2 OpenPBR sheen layer (Estevez & Kulla 2017, Charlie NDF).
    // Models micro-fibres standing off the surface (cloth, snow, peach fuzz).
    // Written from the published formulation, not from upstream CERT code.
    // Returns the BSDF (no NoL factor).
    // ------------------------------------------------------------------
    float3 EvalFuzzSheen(float NoV, float NoL, float NoH, float3 fuzzColor, float fuzzRoughness)
    {
        const float r = max(fuzzRoughness, 1e-3f);
        const float invR = 1.0f / (r * r);
        // Charlie: D = (2 + 1/a) * sin(theta_h)^(1/a) / TAU, with a = r^2.
        const float sin2H = max(1.0f - NoH * NoH, 1e-4f);
        const float D = (2.0f + invR) * pow(sin2H, invR * 0.5f) / TAU;
        // Smith G for the inverse-square-ish Charlie profile.
        const float V = 1.0f / max(4.0f * (NoL + NoV - NoL * NoV), 1e-4f);
        return fuzzColor * (D * V);
    }

    // ------------------------------------------------------------------
    // [remake] E2 OpenPBR clearcoat: a thin smooth dielectric slab above the
    // base BSDF. coatAtten tells the caller how much of the base layer's
    // energy is absorbed by the film (1.0 when there is no coat).
    // Evaluated against the coat's own (flat) normal.
    // ------------------------------------------------------------------
    float3 EvalCoatSpecular(in Surface s, float3 V, float3 L, out float coatAtten)
    {
        coatAtten = 1.0f;
        if (s.CoatWeight <= 1e-4f)
            return float3(0.0f, 0.0f, 0.0f);

        const float3 cN = s.CoatNormal;
        const float cNoV = dot(cN, V);
        if (cNoV <= 0.0f)
            return float3(0.0f, 0.0f, 0.0f);

        const float3 coatF0 = DielectricF0FromIOR(s.CoatIOR);
        // Base layer seen through the film: Fresnel reflectance of the coat at
        // the exit direction removes that fraction from what reaches the base.
        coatAtten = 1.0f - s.CoatWeight * FresnelSchlick(coatF0, cNoV).x;

        const float cNoL = dot(cN, L);
        if (cNoL <= 0.0f)
            return float3(0.0f, 0.0f, 0.0f);

        const float3 cH = normalize(V + L);
        const float cNoH = max(dot(cN, cH), 0.0f);
        const float cVoH = max(dot(V, cH), 0.0f);
        return s.CoatWeight * SpecularGGX(cNoV, cNoL, cNoH, cVoH, coatF0, s.CoatRoughness);
    }

    // ------------------------------------------------------------------
    // [remake] E2 single entry point for ALL analytic direct-light evaluation
    // (sun, lamps, ISL): diffuse + multiscatter-compensated GGX + fuzz sheen,
    // budgeted through the clearcoat. outDiff/outSpec are BSDF values; the
    // caller multiplies irradiance, NoL and visibility.
    // ------------------------------------------------------------------
    void EvalSurfaceDirect(in Surface s, float3 V, float3 L, out float3 outDiff, out float3 outSpec)
    {
        outDiff = float3(0.0f, 0.0f, 0.0f);
        outSpec = float3(0.0f, 0.0f, 0.0f);

        const float NoL = dot(s.Normal, L);
        if (NoL <= 0.0f)
            return;

        const float NoV = max(dot(s.Normal, V), 1e-4f);
        const float3 H = normalize(V + L);
        const float NoH = max(dot(s.Normal, H), 0.0f);
        const float VoH = max(dot(V, H), 0.0f);

        const float3 kd = s.DiffuseAlbedo * (1.0f - s.Metallic);

        float coatAtten = 1.0f;
        const float3 coat = EvalCoatSpecular(s, V, L, coatAtten);

        float3 fDiff = DiffuseLambert(kd);

        const float3 f90 = BaseF90(s);
        float3 fSpec = SpecularGGX(NoV, NoL, NoH, VoH, s.F0, s.Roughness, f90);
        fSpec = MultiscatterCompensation(fSpec, s.F0, NoV, NoL, s.Roughness, f90);

        // Fuzz rides on the base slab and dims the diffuse a little (fibres
        // scatter light back out instead of letting it reach the base).
        if (s.FuzzWeight > 1e-4f)
        {
            const float fuzzAtten = 1.0f - s.FuzzWeight * 0.25f;
            fDiff *= fuzzAtten;
            fSpec *= fuzzAtten;
            fSpec += s.FuzzWeight * EvalFuzzSheen(NoV, NoL, NoH, s.FuzzColor, s.FuzzRoughness);
        }

        outDiff = fDiff * coatAtten;
        outSpec = fSpec * coatAtten + coat;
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

        // [remake] E2 a water film is a real dielectric slab, not a hacked F0:
        // it rides on top of the base BSDF as a coat layer with the film IOR and
        // its own (flat) normal, so the base keeps its material identity and the
        // reflection gets the correct grazing-angle Fresnel curve.
        const float film = w * (1.0f - s.Porosity);
        if (film > 1e-4f)
        {
            s.CoatWeight = max(s.CoatWeight, film);
            s.CoatIOR = s.State.WetFilmIOR;
            s.CoatRoughness = lerp(s.CoatRoughness, 0.03f, film);
            s.CoatNormal = s.GeomNormal;
        }
    }
}

#endif // REMAKE_BSDF_HLSLI
