// [remake] Э1 — единый контракт поверхности Remake.
//
// Назначение: ОДИН формат поверхности для всех источников геометрии — сейчас DXR,
// позже meshlet-растер (Nanite-lite, Э3) и воксели (Voxel-Nanite, Э4). Шейдинг
// полностью отвязан от того, как попала точка в кадр: заполняй RemakeSurface и
// работай с ним.
//
// Написан с нуля, ничего не копирует из upstream CERT / CS. Допускается
// использовать только КОНТРАКТЫ ДАННЫХ (interop/*), чтобы сцена могла нас кормить:
//   - `Surface` / `BRDFContext` (shaders/include/Surface.hlsli) — формат GBuffer;
//   - `PackedSurfaceData` (interop/PackedSurfaceData.hlsli) — ReSTIR/SHaRC payload.
//
// Ключевое отличие от upstream `Surface`: у нас есть каналы, которых там нет и
// которые нужны погоде/деформации (Э6–Э9):
//   - Porosity / WaterAmount   — модель мокрой поверхности Lagarde (лужи, высыхание);
//   - HeightLayers / BlendW    — height-blend по vertex paint (AC BF Resynced, Э8);
//   - DeformHeight / DeformN   — деформация снега/грязи (GDC Arkham Origins, Э7).
#ifndef REMAKE_SURFACE_HLSLI
#define REMAKE_SURFACE_HLSLI

#include "include/RemakeConfig.hlsli"

namespace Remake
{
    // Максимум слоёв материала для height-blend (Э8). Ванильный ландшафт Skyrim
    // даёт до 6 квад-текстур на блок (BSLightingShaderMaterialLandscape), поэтому 6.
    #define REMAKE_MAX_MATERIAL_LAYERS 6u

    // Флаги поверхности — компактная маска для быстрой ветвистости в PT/GBuffer.
    // Держим в uint32, чтобы влезть в PackedSurfaceData.materialData без потерь.
    namespace SurfaceFlag
    {
        static const uint None            = 0u;
        static const uint TwoSided        = 1u << 0;  // двусторонняя (листва, ткань)
        static const uint AlphaTested     = 1u << 1;  // cut-out (листва, решётки)
        static const uint AlphaBlended    = 1u << 2;  // прозрачность со смешиванием
        static const uint Emissive        = 1u << 3;  // есть эмиссия
        static const uint Subsurface      = 1u << 4;  // подповерхностное рассеяние
        static const uint Water           = 1u << 5;  // поверхность воды
        static const uint Foliage         = 1u << 6;  // трава/листва (translucency)
        static const uint HasVertexPaint  = 1u << 7;  // пришли веса vertex paint (Э8)
        static const uint HasDeformation  = 1u << 8;  // есть канал деформации (Э7)
        static const uint Porous          = 1u << 9;  // пористый материал (Э6, вода впитывается)
    }

    // Данные одного слоя материала для height-blend (Э8).
    struct MaterialLayer
    {
        float3 Albedo;     // базовый цвет слоя (линейный, ACEScg)
        float  Roughness;  // шероховатость [0,1]
        float3 Normal;     // нормаль слоя в tangent space
        float  Height;     // height-карта слоя [0,1] — ядро height-blend
        float  Porosity;   // пористость [0,1] — 0 = непористый (плёнка), 1 = губка
        float  Metallic;   // металличность [0,1]
        float2 Pad;
    };

    // Каналы состояния поверхности, которые заполняет Surface State System (Э6+).
    // До появления SSS остаются нулевыми и НЕ влияют на базовый PBR-шейдинг.
    struct SurfaceState
    {
        float WaterAmount;    // [0,1] количество воды на поверхности (лужи/мокрость, Э6)
        float SnowAmount;     // [0,1] количество снега (Э7)
        float DeformHeight;   // смещение высоты деформацией (следы), мир. ед. (Э7)
        float3 DeformNormal;  // пересчитанная нормаль после деформации (Э7)
        float WetFilmIOR;     // IOR водяной плёнки (по умолч. 1.33)
        float3 Pad;
    };

    SurfaceState MakeEmptyState()
    {
        SurfaceState s = (SurfaceState)0;
        s.DeformNormal = float3(0.0, 0.0, 1.0);
        s.WetFilmIOR   = 1.33;
        return s;
    }

    // -----------------------------------------------------------------------
    // Основной контракт поверхности Remake.
    // Заполняется источником геометрии (сейчас — адаптер из upstream Surface).
    // -----------------------------------------------------------------------
    struct Surface
    {
        // --- геометрия и базис ---
        float3 Position;          // мировая позиция
        float3 GeomNormal;        // геометрическая нормаль (интерполяция вершин)
        float3 GeomTangent;       // геометрический тангенс
        float3 Normal;            // shading-нормаль (после normal map)
        float3 Tangent;           // shading-тангенс
        float3 Bitangent;         // shading-битангенс
        float3 FaceNormal;        // нормаль треугольника (для backface/offset)

        // --- базовый PBR ---
        float3 DiffuseAlbedo;     // линейный альбедо (ACEScg)
        float3 F0;                // зеркальный F0
        float  Roughness;
        float  Metallic;
        float  IOR;
        float3 Emissive;
        float  AO;                // ambient occlusion [0,1]
        float  FoliageTranslucency;
        float3 TransmissionColor; // tint of light passing through (water, glass)

        // --- расширение Remake ---
        float  Porosity;          // [0,1] пористость активного материала (Э6)
        uint   Flags;             // маска SurfaceFlag
        float  MipLevel;          // уровень мипмаппинга для roughness-префилтра

        // --- слои для height-blend (Э8) ---
        // Заполняются только при Flags & HasVertexPaint. Вес каждого слоя
        // (BlendWeights) приходит из vertex color движка через RemakeExtract.
        MaterialLayer Layers[REMAKE_MAX_MATERIAL_LAYERS];
        float BlendWeights[REMAKE_MAX_MATERIAL_LAYERS];
        uint  LayerCount;

        // --- состояние поверхности (Э6+) ---
        SurfaceState State;
    };

    // Создаёт «пустую», но валидную поверхность с разумными дефолтами.
    Surface MakeDefault()
    {
        Surface s = (Surface)0;
        s.Normal      = float3(0.0, 0.0, 1.0);
        s.GeomNormal  = float3(0.0, 0.0, 1.0);
        s.FaceNormal  = float3(0.0, 0.0, 1.0);
        s.Tangent     = float3(1.0, 0.0, 0.0);
        s.Bitangent   = float3(0.0, 1.0, 0.0);
        s.GeomTangent = float3(1.0, 0.0, 0.0);
        s.F0          = float3(0.04, 0.04, 0.04);
        s.Roughness   = 0.5;
        s.AO          = 1.0;
        s.IOR         = 1.5;
        s.TransmissionColor = float3(1.0f, 1.0f, 1.0f);
        s.LayerCount  = 0;
        s.State       = MakeEmptyState();
        return s;
    }

    // -----------------------------------------------------------------------
    // Базис: локальное <-> мировое (аналог Surface::Mul/ToLocal, но наш).
    // -----------------------------------------------------------------------
    float3 ToWorld(in Surface s, float3 tangentSample)
    {
        return s.Tangent * tangentSample.x +
               s.Bitangent * tangentSample.y +
               s.Normal * tangentSample.z;
    }

    float3 ToLocal(in Surface s, float3 v)
    {
        return float3(dot(v, s.Tangent), dot(v, s.Bitangent), dot(v, s.Normal));
    }

    bool HasFlag(in Surface s, uint flag)
    {
        return (s.Flags & flag) != 0u;
    }

    void FlipNormal(inout Surface s)
    {
        s.Normal     = -s.Normal;
        s.GeomNormal = -s.GeomNormal;
        s.FaceNormal = -s.FaceNormal;
    }
}

#endif // REMAKE_SURFACE_HLSLI
