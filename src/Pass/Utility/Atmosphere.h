#pragma once
#include <PCH.h>
#include "Pass/RenderPass.h"

namespace Pass::Utility
{
    class Atmosphere : public RenderPass
    {
    public:
        explicit Atmosphere(Renderer* renderer);
        void CreatePipeline() override;
        void Execute(nvrhi::ICommandList* commandList) override;
        nvrhi::ITexture* GetSkyHemisphere() const { return m_Textures[Hemisphere]; }
        nvrhi::ITexture* GetSkyViewLUT() const { return m_Textures[SkyView]; }
        nvrhi::ITexture* GetTransmittanceLUT() const { return m_Textures[Transmittance]; }
        nvrhi::IBuffer* GetAtmosphereBuffer() const { return m_AtmosphereBuffer; }
        nvrhi::ISampler* GetSkyViewSampler() const { return m_SkyViewSampler; }

    private:
        enum Stage { Transmittance, MultiScattering, SkyView, Hemisphere, Count };
        eastl::array<nvrhi::TextureHandle, Count> m_Textures;
        eastl::array<nvrhi::ComputePipelineHandle, Count> m_Pipelines;
        eastl::array<nvrhi::BindingSetHandle, Count> m_BindingSets;
        nvrhi::BufferHandle m_AtmosphereBuffer;
        nvrhi::SamplerHandle m_LinearClampSampler, m_SkyViewSampler;
        float m_LastMieScale = -1.0f;
        bool m_SkyCleared = false;
    };
}
