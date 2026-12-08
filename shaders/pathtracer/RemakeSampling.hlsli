// [remake] Э2 — сэмплирование и RNG для своего path tracer.
// Написано с нуля: PCG-хэш RNG, косинусная полусфера, GGX importance sampling.
#ifndef REMAKE_SAMPLING_HLSLI
#define REMAKE_SAMPLING_HLSLI

namespace Remake
{
    static const float PI  = 3.14159265358979323846f;
    static const float TAU = 6.28318530717958647692f;

    // ------------------------------------------------------------------
    // RNG: PCG (hash), состояние — 64-битный счётчик.
    // Один генератор на пиксель + bounce, seed от пикселя/кадра.
    // ------------------------------------------------------------------
    struct Rng
    {
        uint state;
    };

    Rng MakeRng(uint2 pixel, uint frameIndex)
    {
        Rng r;
        // Перемешиваем координаты пикселя и номер кадра (MurmurFinalizer-стиль).
        uint h = pixel.x * 1973u + pixel.y * 9277u + frameIndex * 26699u;
        h ^= h >> 16u; h *= 2246822519u;
        h ^= h >> 13u; h *= 3266489917u;
        h ^= h >> 16u;
        r.state = h | 1u;
        return r;
    }

    uint PcgAdvance(inout Rng r)
    {
        r.state = r.state * 747796405u + 2891336453u;
        uint w = ((r.state >> ((r.state >> 28u) + 4u)) ^ r.state) * 277803737u;
        return (w >> 22u) ^ w;
    }

    float NextFloat(inout Rng r)
    {
        return (float)PcgAdvance(r) * (1.0f / 4294967296.0f); // [0,1)
    }

    float2 NextFloat2(inout Rng r)
    {
        return float2(NextFloat(r), NextFloat(r));
    }

    // ------------------------------------------------------------------
    // Сэмплирование направлений
    // ------------------------------------------------------------------

    // Косинусно-взвешенная полусфера вокруг +Z (локальные координаты).
    float3 SampleCosineHemisphere(float2 u)
    {
        float r   = sqrt(u.x);
        float phi = TAU * u.y;
        float3 d;
        d.x = r * cos(phi);
        d.y = r * sin(phi);
        d.z = sqrt(max(0.0f, 1.0f - u.x));
        return d;
    }
    float CosineHemispherePdf(float cosTheta) { return max(cosTheta, 0.0f) / PI; }

    // GGX (Trowbridge-Reitz) importance sampling, локально вокруг +Z.
    float3 SampleGGX(float2 u, float roughness)
    {
        float a  = max(roughness * roughness, 1e-4f);
        float a2 = a * a;
        float cosTheta2 = (1.0f - u.x) / (1.0f + (a2 - 1.0f) * u.x);
        float cosTheta  = sqrt(max(cosTheta2, 0.0f));
        float sinTheta  = sqrt(max(1.0f - cosTheta2, 0.0f));
        float phi = TAU * u.y;
        return float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
    }
    float GGXPdf(float NoH, float roughness)
    {
        float a  = max(roughness * roughness, 1e-4f);
        float a2 = a * a;
        float d  = (NoH * a2 - NoH) * NoH + 1.0f;
        return a2 * NoH / (PI * d * d + 1e-7f);
    }

    // GGX spherical-cap VNDF sampling (Dupuy & Benyoub 2023), local space (+Z up).
    // Returns the visible normal H; reflect the view around it to get L.
    // Exact weight = G2/G1 * F, no D or VoH division needed on the caller side.
    float3 SampleGGX_VNDF(float3 Ve, float2 u, float roughness)
    {
        float a = max(roughness * roughness, 1e-4f);
        float3 Vh = normalize(float3(a * Ve.x, a * Ve.y, max(Ve.z, 1e-4f)));
        float phi = TAU * u.x;
        float z = mad(1.0f - u.y, 1.0f + Vh.z, -Vh.z);
        float sinTheta = sqrt(saturate(1.0f - z * z));
        float3 Nh = float3(sinTheta * cos(phi), sinTheta * sin(phi), z) + Vh;
        return normalize(float3(a * Nh.x, a * Nh.y, max(0.0f, Nh.z)));
    }

    // Равновеликая проекция сферы (equal-area, Mollweide-подобная по z):
    // равномерная плотность текселей — наш канон для sky LUT (плотность
    // семплов не зависит от широты, в отличие от equirect).
    //   u = (atan2(y,x)/2pi + 0.5),  v = 0.5 + 0.5*sign(z)*sqrt(1-|z|)
    float2 EqualAreaSphereToUV(float3 dir)
    {
        float phi = atan2(dir.y, dir.x);          // [-pi, pi]
        float u = phi / TAU + 0.5f;               // [0,1]
        float v = 0.5f + 0.5f * sign(dir.z) * sqrt(max(0.0f, 1.0f - abs(dir.z)));
        return float2(u, v);
    }

    // Базис для локальной полусферы вокруг нормали N.
    void MakeONB(float3 N, out float3 T, out float3 B)
    {
        float sign_ = N.z >= 0.0f ? 1.0f : -1.0f;
        float a = -1.0f / (sign_ + N.z);
        float b = N.x * N.y * a;
        T = float3(1.0f + sign_ * N.x * N.x * a, sign_ * b, -sign_ * N.x);
        B = float3(b, sign_ + N.y * N.y * a, -N.y);
    }

    float3 LocalToWorld(float3 v, float3 T, float3 B, float3 N)
    {
        return v.x * T + v.y * B + v.z * N;
    }

    // Русская рулетка: выживает с вероятностью pSurvive, усиливается 1/pSurvive.
    bool RussianRoulette(inout float3 throughput, float pSurvive, inout Rng r)
    {
        float p = clamp(pSurvive, 0.05f, 0.95f);
        if (NextFloat(r) >= p)
            return false;
        throughput /= p;
        return true;
    }
}

#endif // REMAKE_SAMPLING_HLSLI
