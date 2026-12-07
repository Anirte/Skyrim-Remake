#include "Atmosphere.h"
#include "AtmosphereData.hlsli"
#include "Renderer.h"
#include "Scene.h"
#include "SharedData.hlsli"
#include "ShaderUtils.h"
#include "Util.h"
#include "Utils/Adapter.h"
#include "Utils/Celestial.h"

namespace Pass::Utility
{
    namespace
    {
        constexpr uint32_t widths[] = { 256, 32, 192, 128 };
        constexpr uint32_t heights[] = { 64, 32, 108, 128 };
        constexpr const char* names[] = { "Transmittance LUT", "Multi-scattering LUT", "Sky View LUT", "Sky Hemisphere" };
        constexpr const wchar_t* sources[] = {
            L"data/shaders/atmosphere/TransmittanceLUT.hlsl", L"data/shaders/atmosphere/MultiScatteringLUT.hlsl",
            L"data/shaders/atmosphere/SkyViewLUT.hlsl", L"data/shaders/atmosphere/SkyHemisphere.hlsl"
        };

        float3 ToLinear(const float3& c)
        {
            return { std::pow(std::max(c.x, 0.0f), 2.2f), std::pow(std::max(c.y, 0.0f), 2.2f), std::pow(std::max(c.z, 0.0f), 2.2f) };
        }
    }

    Atmosphere::Atmosphere(Renderer* renderer) : RenderPass(renderer)
    {
        auto device = renderer->GetDevice();
        for (size_t i = 0; i < Count; ++i) {
            nvrhi::TextureDesc desc;
            desc.setWidth(widths[i]).setHeight(heights[i]).setFormat(nvrhi::Format::RGBA16_FLOAT)
                .setIsUAV(true).setInitialState(nvrhi::ResourceStates::UnorderedAccess).setKeepInitialState(true).setDebugName(names[i]);
            m_Textures[i] = device->createTexture(desc);
        }
        m_AtmosphereBuffer = device->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
            sizeof(AtmosphereData), "Atmosphere Data", Constants::MAX_CB_VERSIONS));
        nvrhi::SamplerDesc sampler;
        sampler.setAllAddressModes(nvrhi::SamplerAddressMode::Clamp).setAllFilters(true);
        m_LinearClampSampler = device->createSampler(sampler);
        sampler.addressU = nvrhi::SamplerAddressMode::Wrap;
        m_SkyViewSampler = device->createSampler(sampler);
    }

    void Atmosphere::CreatePipeline()
    {
        auto device = GetRenderer()->GetDevice();
        for (size_t i = 0; i < Count; ++i) {
            winrt::com_ptr<IDxcBlob> blob;
            ShaderUtils::CompileShader(blob, sources[i], {}, ShaderStage::Compute);
            if (!blob) continue;
            auto shader = device->createShader({ nvrhi::ShaderType::Compute, "", "Main" }, blob->GetBufferPointer(), blob->GetBufferSize());
            if (!shader) continue;

            nvrhi::BindingLayoutDesc layout;
            layout.visibility = nvrhi::ShaderType::Compute;
            nvrhi::BindingSetDesc bindings;
            layout.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
            bindings.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_AtmosphereBuffer));
            layout.addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
            bindings.addItem(nvrhi::BindingSetItem::Texture_UAV(0, m_Textures[i]));
            if (i != Transmittance) {
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(0));
                bindings.addItem(nvrhi::BindingSetItem::Sampler(0, i == Hemisphere ? m_SkyViewSampler : m_LinearClampSampler));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(0));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(0, m_Textures[i == Hemisphere ? SkyView : Transmittance]));
            }
            if (i == SkyView) {
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(1));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(1, m_Textures[MultiScattering]));
            }
            auto bindingLayout = device->createBindingLayout(layout);
            m_BindingSets[i] = device->createBindingSet(bindings, bindingLayout);
            nvrhi::ComputePipelineDesc pipeline;
            pipeline.setComputeShader(shader).addBindingLayout(bindingLayout);
            m_Pipelines[i] = device->createComputePipeline(pipeline);
        }
        m_LastMieScale = -1.0f;
    }

    void Atmosphere::Execute(nvrhi::ICommandList* commandList)
    {
        auto* scene = Scene::GetSingleton();
        const auto* camera = scene->GetCameraData();
        const auto& ll = scene->m_FeatureData->LinearLighting;
        AtmosphereData data{};
        data.OpenSky = scene->GetLightingState().openSky;
        for (size_t i = 0; i < Count; ++i)
            data.OpenSky &= m_Pipelines[i] && m_BindingSets[i] ? 1u : 0u;
        data.EnableACEScg = ll.enableLinearLighting && ll.enableACEScg;
        data.Time = camera->Time;
        data.CameraHeightKm = std::clamp(0.1f + camera->Position.z * (0.001f / 70.0f), 0.05f, 50.0f);
        data.MieScale = data.ClearFactor = 1.0f;
        data.SunDirection = { 0.0f, 0.0f, -1.0f };
        Util::Celestial::NightLights night{};
#if defined(SKYRIM)
        if (auto* sky = RE::Sky::GetSingleton()) {
            if (auto* weather = sky->currentWeather) {
                using WeatherFlag = RE::TESWeather::WeatherDataFlag;
                if (weather->data.flags.any(WeatherFlag::kRainy, WeatherFlag::kSnow)) {
                    data.ClearFactor = 0.30f;
                    data.MieScale = 4.0f;
                } else if (weather->data.flags.any(WeatherFlag::kCloudy)) {
                    data.ClearFactor = 0.55f;
                    data.MieScale = 2.4f;
                }
            }
            if (data.OpenSky) {
                Util::Celestial::GetNightLights(night);
                data.SunDirection = night.SunDirection;
                if (!night.SunBelowHorizon) {
                    const auto& shaderState = Util::Adapter::GetShaderManagerState();
                    if (auto* node = shaderState.shadowSceneNode[0]) {
                        const auto& sun = node->GetRuntimeData().sunLight;
                        if (sun && sun->light) {
                            auto* light = ce_cast<RE::NiDirectionalLight*>(sun->light.get());
                            data.SunDirection = -Util::Math::Normalize(Util::Math::Float3(light->GetWorldDirection()));
                        }
                    }
                }
            }
        }
#endif
        data.SunIlluminance = 3.8f * data.ClearFactor;
        data.MasserDirection = night.Masser.Direction;
        data.MasserIntensity = night.Masser.Intensity;
        data.MasserColor = ToLinear(night.Masser.Color);
        data.MasserAngularRadius = 0.055f;
        data.SecundaDirection = night.Secunda.Direction;
        data.SecundaIntensity = night.Secunda.Intensity;
        data.SecundaColor = ToLinear(night.Secunda.Color);
        data.SecundaAngularRadius = 0.028f;
        data.StarIntensity = data.ClearFactor;
        commandList->writeBuffer(m_AtmosphereBuffer, &data, sizeof(data));
        static int s_LogCounter = 0;
        if (++s_LogCounter >= 120) {
            s_LogCounter = 0;
            float hour = 0.0f;
#if defined(SKYRIM)
            if (auto* skyLog = RE::Sky::GetSingleton())
                hour = skyLog->currentGameHour;
#endif
            logger::info("[Atmosphere] hour={:.2f} openSky={} sunBelow={} sun=({:.2f},{:.2f},{:.2f}) masser=int {:.2f} dir=({:.2f},{:.2f},{:.2f}) secunda=int {:.2f} dir=({:.2f},{:.2f},{:.2f}) mie={} clear={:.2f} stars={:.2f}",
                hour, data.OpenSky, night.SunBelowHorizon, data.SunDirection.x, data.SunDirection.y, data.SunDirection.z,
                data.MasserIntensity, data.MasserDirection.x, data.MasserDirection.y, data.MasserDirection.z,
                data.SecundaIntensity, data.SecundaDirection.x, data.SecundaDirection.y, data.SecundaDirection.z,
                data.MieScale, data.ClearFactor, data.StarIntensity);
        }

        if (!data.OpenSky) {
            if (!m_SkyCleared) {
                for (auto stage : { SkyView, Hemisphere })
                    commandList->clearTextureFloat(m_Textures[stage], nvrhi::AllSubresources, nvrhi::Color(0, 0, 0, 0));
                m_SkyCleared = true;
            }
            return;
        }
        m_SkyCleared = false;
        const size_t first = data.MieScale == m_LastMieScale ? SkyView : Transmittance;
        for (size_t i = first; i < Count; ++i) {
            nvrhi::ComputeState state;
            state.setPipeline(m_Pipelines[i]).addBindingSet(m_BindingSets[i]);
            commandList->setComputeState(state);
            commandList->dispatch((widths[i] + 7) / 8, (heights[i] + 7) / 8);
        }
        m_LastMieScale = data.MieScale;
    }
}
