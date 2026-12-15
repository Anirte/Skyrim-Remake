#pragma once
#include <PCH.h>
#include "AtmosphereData.hlsli"
#include <atomic> // [remake]
#include "Pass/RenderPass.h"
#include "Weather/WeatherField.h" // [remake]
#include "Core/MaterialTexture.h" // [remake] native moon textures

namespace Pass::Utility
{
    class Atmosphere : public RenderPass
    {
    public:
        // [remake] Share only the night-sky flag with the display pass.
        const AtmosphereData& WindWeather() const { return *m_WindWeather; }
        bool LocalActive() const { return m_LocalActive; }
        bool ReplacesPrecipitation() const { return m_ReplacesPrecipitation; }
        static bool AuroraActive() { return s_AuroraActive.load(std::memory_order_relaxed); }
        inline static std::atomic<int> CloudOverride{0}; // [remake] Diagnostic only, 0 follows weather.
        explicit Atmosphere(Renderer* renderer);
        void CreatePipeline() override;
        void Execute(nvrhi::ICommandList* commandList) override;
        nvrhi::ITexture* GetSkyHemisphere() const { return m_Textures[Hemisphere]; }
        // [remake] Camera rays use a separate volume integral and front/mean depth in km.
        nvrhi::ITexture* GetCloudView() const { return m_Textures[Resolve]; }
        nvrhi::ITexture* GetBeerMap() const { return m_Textures[Beer]; } // [remake]
        nvrhi::ITexture* GetCloudFront() const { return m_CloudFront; } // [remake]
        nvrhi::ITexture* GetCloudDepth() const { return m_CloudDepth; }
        nvrhi::ITexture* GetClearSky() const { return m_Textures[ClearSky]; }
        nvrhi::ITexture* GetSkyViewLUT() const { return m_Textures[SkyView]; }
        nvrhi::ITexture* GetTransmittanceLUT() const { return m_Textures[Transmittance]; }
        nvrhi::IBuffer* GetAtmosphereBuffer() const { return m_AtmosphereBuffer; }
        nvrhi::ISampler* GetSkyViewSampler() const { return m_SkyViewSampler; }

    private:
        inline static std::atomic<bool> s_AuroraActive{false}; // [remake]
        // [remake] Retain the native sky images while their descriptors are in use.
        // [remake] Field data is published to the GPU only when the snapshot changes.
        RemakeWeather::Field m_Field;
        nvrhi::TextureHandle m_FieldTextures[RemakeWeather::Field::Layers];
#if defined(SKYRIM)
        RE::NiPointer<RE::NiTexture> m_RealmSources[3][4]{};
        MaterialTexture m_RealmMaps[3][4]{};
        bool m_RealmLoaded[3]{};
#endif
        enum Stage { Transmittance, MultiScattering, ClearSky, SkyView, Hemisphere, CloudView, NoiseBake, Density, Beer, Resolve, SunVolume, CloudBounds, CloudSdf, FluidA, FluidB, Count }; // [remake]
        nvrhi::TextureHandle m_CloudDepth, m_CloudFront; // [remake]
        // [remake] SDF ping-pong target and the four separable build pipelines.
        nvrhi::TextureHandle m_CloudSdfTemp;
        nvrhi::ComputePipelineHandle m_SdfPipelines[4];
        nvrhi::BindingSetHandle m_SdfSets[4];
        nvrhi::SamplerHandle m_VolumeWrap;
        std::unique_ptr<AtmosphereData> m_WindWeather=std::make_unique<AtmosphereData>();
        bool m_LocalActive=false, m_ReplacesPrecipitation=false;
        bool m_NoiseReady = false;
        // [remake] Camera reconstruction history and world-space clipmap state.
        nvrhi::TextureHandle m_RawDepth, m_RawFront, m_History, m_PrevDepth;
        float4 m_Centers[4]{};
        nvrhi::TextureHandle m_Velocity[2];
        float2 m_FluidCenter{};
        float m_SliceTime[16]{};
        uint32_t m_WeatherFrame = 0, m_World = 0, m_Genus = 0;
        float m_LastCover = -1, m_LastClock = -1, m_LastStorm = -1;
        float m_Snow = 0;
        bool m_HistoryValid = false, m_DensityValid = false; // [remake]
        eastl::array<nvrhi::TextureHandle, Count> m_Textures;
        eastl::array<nvrhi::ComputePipelineHandle, Count> m_Pipelines;
        eastl::array<nvrhi::BindingSetHandle, Count> m_BindingSets;
        nvrhi::BufferHandle m_AtmosphereBuffer;
        nvrhi::SamplerHandle m_LinearClampSampler, m_SkyViewSampler;
        // [remake] Skyrim-authored moon textures (crater fields, maria, phase mask).
        MaterialTexture m_MasserTexture;
        MaterialTexture m_SecundaTexture;
        float m_LastMieScale = -1.0f;
        bool m_SkyCleared = false;
        // [remake] Celestial smoothing: currentGameHour advances in discrete ticks, so the raw
        // value made the whole sky and both moons hop like a clock hand.
        std::chrono::steady_clock::time_point m_LastExecTime{};
        bool m_HasSmoothTime = false;
        float m_LastRawGameHour = 0.0f;
        double m_SmoothGameHour = 0.0; // [remake] Preserve sub-frame increments near midnight.
        double m_NightSeconds = 0.0; // [remake] Stop scintillation and aurora during pause.
        double m_WindPhase = 0.0;
        float3 m_SmoothMasserDir{};
        float3 m_SmoothSecundaDir{};
        bool m_HasSmoothMasser = false;
        bool m_HasSmoothSecunda = false;
    };
}
