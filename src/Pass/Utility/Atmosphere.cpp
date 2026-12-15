#include "Atmosphere.h"
#include "Weather/LocalState.h"
#if defined(SKYRIM) // [remake] Load the current realm's sky assets through the game.
#include "RE/B/BSShaderManager.h"
#include "RE/P/Precipitation.h"
#include "Weather/PrecipitationProfile.h"
#include "RE/T/TESDataHandler.h"
#endif
#include "AtmosphereData.hlsli"
#include "Renderer.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Light/KynarethWindow.h"
#include "SharedData.hlsli"
#include "ShaderUtils.h"
#include "Util.h"
#include "Utils/Adapter.h"
#include "Utils/Celestial.h"
#include "Weather/LocalWeather.h"
#include "Weather/SharedWind.h"

namespace Pass::Utility
{
    namespace
    {
        // [remake] Keep the expensive clear-air integration at its original resolution.
        // [remake] The sky LUT only feeds the hemisphere, indirect light and
        // reflections; primary sky rays use the cloud view and its resolve.
        // [remake] Native output grid. Each 2x2 Bayer phase traces 1720 x 720 rays.
        constexpr uint32_t widths[] = { 256, 32, 192, 512, 128, 3440, 128, 256, 768, 3440, 128, 128, 64, 96, 96 }; // [remake] Camera volume viewport
        constexpr uint32_t heights[] = { 64, 32, 108, 224, 128, 1440, 128, 256, 384, 1440, 128, 128, 64, 96, 96 }; // [remake]
        constexpr const char* names[] = { "Transmittance LUT", "Multi-scattering LUT", "Clear Sky LUT", "Weather Sky LUT", "Sky Hemisphere", "Cloud View", "Weather Noise", "Weather Density", "Beer Cascades", "Cloud Resolve", "Cloud Light Volume", "Cloud Bounds", "Cloud SDF", "Cloud Thermodynamics A", "Cloud Thermodynamics B" }; // [remake]
        constexpr const wchar_t* sources[] = {
            L"data/shaders/atmosphere/TransmittanceLUT.hlsl", L"data/shaders/atmosphere/MultiScatteringLUT.hlsl",
            L"data/shaders/atmosphere/SkyViewLUT.hlsl", L"data/shaders/atmosphere/WeatherSky.hlsl",
            L"data/shaders/atmosphere/SkyHemisphere.hlsl", L"data/shaders/atmosphere/CloudView.hlsl",
            L"data/shaders/atmosphere/CloudNoiseBake.hlsl", // [remake]
            L"data/shaders/atmosphere/WeatherDensity.hlsl", L"data/shaders/atmosphere/BeerCascades.hlsl",
            L"data/shaders/atmosphere/CloudResolve.hlsl",
            L"data/shaders/atmosphere/CloudLightVolume.hlsl", L"data/shaders/atmosphere/CloudBounds.hlsl", // [remake]
            L"data/shaders/atmosphere/CloudSdf.hlsl",
            L"data/shaders/atmosphere/FluidSim.hlsl", L"data/shaders/atmosphere/FluidSim.hlsl" // [remake]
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
            if (i == NoiseBake) // [remake] One periodic 8 MiB volume, generated once.
                desc.setDimension(nvrhi::TextureDimension::Texture3D).setDepth(128).setFormat(nvrhi::Format::RGBA8_UNORM);
            // [remake] Four 256 x 256 x 128 half-float clipmaps in one volume.
            if (i == Density)
                desc.setDimension(nvrhi::TextureDimension::Texture3D).setDepth(512).setFormat(nvrhi::Format::R16_FLOAT);
            if (i == FluidA || i == FluidB) {
                // Retain small per-frame moisture and buoyancy changes.
                desc.setDimension(nvrhi::TextureDimension::Texture3D).setDepth(48).setFormat(nvrhi::Format::RGBA32_FLOAT);
                auto velocity = desc;
                m_Velocity[i-FluidA] = device->createTexture(velocity.setDebugName(i == FluidA ? "Velocity A" : "Velocity B"));
            }
            if (i == SunVolume)
                desc.setDimension(nvrhi::TextureDimension::Texture3D).setDepth(128).setFormat(nvrhi::Format::RGBA16_FLOAT);
            if (i == Beer || i == CloudBounds) desc.setFormat(nvrhi::Format::R16_FLOAT);
            // [remake] Four 64x64x32 coarse levels stacked in Z, distances in kilometres.
            if (i == CloudSdf) {
                desc.setDimension(nvrhi::TextureDimension::Texture3D).setDepth(128).setFormat(nvrhi::Format::R16_FLOAT);
                m_CloudSdfTemp = device->createTexture(desc.setDebugName("Cloud SDF Temp"));
            }
            m_Textures[i] = device->createTexture(desc);
            if (i == CloudView) { // [remake]
                m_RawDepth = device->createTexture(desc.setDebugName("Raw Cloud Moments"));
                m_RawFront = device->createTexture(desc.setDebugName("Raw Cloud Foreground"));
                m_History = device->createTexture(desc.setDebugName("Cloud History"));
                m_PrevDepth = device->createTexture(desc.setDebugName("Cloud Depth History"));
                desc.setDebugName("Cloud Foreground"); // [remake]
                m_CloudFront = device->createTexture(desc);
                desc.setDebugName("Cloud Depth Km"); // [remake] Front, centroid, sky centroid and opacity.
                m_CloudDepth = device->createTexture(desc);
            }
        }
        // [remake] Air, wind and integrated advection share the same world-space grid.
        using Grid = RemakeWeather::Field;
        constexpr const char* labels[] = { "Weather Air", "Weather Wind", "Weather Transport" };
        for (int j=0; j<Grid::Layers; ++j) {
            nvrhi::TextureDesc desc;
            desc.setDimension(nvrhi::TextureDimension::Texture3D).setWidth(Grid::Side)
                .setHeight(Grid::Side).setDepth(Grid::Levels).setFormat(nvrhi::Format::RGBA32_FLOAT)
                .setInitialState(nvrhi::ResourceStates::ShaderResource).setKeepInitialState(true).setDebugName(labels[j]);
            m_FieldTextures[j] = device->createTexture(desc);
        }
        m_AtmosphereBuffer = device->createBuffer(nvrhi::utils::CreateVolatileConstantBufferDesc(
            sizeof(AtmosphereData), "Atmosphere Data", Constants::MAX_CB_VERSIONS));
        nvrhi::SamplerDesc sampler;
        sampler.setAllAddressModes(nvrhi::SamplerAddressMode::Clamp).setAllFilters(true);
        m_LinearClampSampler = device->createSampler(sampler);
        sampler.addressU = nvrhi::SamplerAddressMode::Wrap;
        m_SkyViewSampler = device->createSampler(sampler);
        sampler.setAllAddressModes(nvrhi::SamplerAddressMode::Wrap); // [remake]
        m_VolumeWrap = device->createSampler(sampler);
    }

    void Atmosphere::CreatePipeline()
    {
        auto device = GetRenderer()->GetDevice();
        for (size_t i = 0; i < Count; ++i) {
            if (i == CloudSdf) continue; // [remake] Built from four entry points below.
            winrt::com_ptr<IDxcBlob> blob;
            eastl::vector<DxcDefine> defines;
            if (i == FluidA) defines.push_back({ L"FIRST_SUBSTEP", L"1" });
            ShaderUtils::CompileShader(blob, sources[i], defines, ShaderStage::Compute);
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
            if (i > Transmittance && i < NoiseBake) { // [remake]
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(0));
                bindings.addItem(nvrhi::BindingSetItem::Sampler(0, i >= SkyView ? m_SkyViewSampler : m_LinearClampSampler));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(0));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(0, m_Textures[i == Hemisphere ? SkyView : ((i == SkyView || i == CloudView) ? ClearSky : Transmittance)]));
            }
            if (i == ClearSky) {
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(1));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(1, m_Textures[MultiScattering]));
            }
            if (i == CloudView || i == Resolve) { // [remake] Use the exact primary ray projection.
                layout.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
                bindings.addItem(nvrhi::BindingSetItem::ConstantBuffer(1, Scene::GetSingleton()->GetCameraBuffer()));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_UAV(2)); // [remake]
                bindings.addItem(nvrhi::BindingSetItem::Texture_UAV(2, i == Resolve ? m_CloudFront : m_RawFront));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
                bindings.addItem(nvrhi::BindingSetItem::Texture_UAV(1, i == Resolve ? m_CloudDepth : m_RawDepth));
            }
            // [remake] Bind only resources consumed by each stage.
            const auto srv = [&](uint32_t slot, nvrhi::ITexture* texture) {
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(slot));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(slot,texture));
            };
            // [remake] Keep lighting and coverage separate from the staggered density atlas.
            if (i == CloudBounds) srv(4,m_Textures[NoiseBake]);
            if (i == CloudView || i == SkyView) srv(6,m_Textures[SunVolume]);
            if (i == CloudView || i == Density) {
                srv(7,m_Textures[CloudBounds]);
                srv(9,m_Textures[FluidB]);
                srv(10,m_Velocity[1]);
            }
            if (i == FluidA || i == FluidB) {
                const size_t dst = i-FluidA;
                srv(0,m_Textures[dst ? FluidA : FluidB]);
                srv(1,m_FieldTextures[RemakeWeather::Field::Air]);
                srv(2,m_FieldTextures[RemakeWeather::Field::Wind]);
                srv(3,m_Velocity[1-dst]);
                srv(4,m_Textures[NoiseBake]);
                srv(5,m_FieldTextures[RemakeWeather::Field::Transport]);
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(1));
                bindings.addItem(nvrhi::BindingSetItem::Sampler(1,m_LinearClampSampler));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
                bindings.addItem(nvrhi::BindingSetItem::Texture_UAV(1,m_Velocity[dst]));
            }
            if (i == Resolve || i == Beer || i == SunVolume) {
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(1));
                bindings.addItem(nvrhi::BindingSetItem::Sampler(1,m_LinearClampSampler));
                srv(2,m_FieldTextures[RemakeWeather::Field::Wind]);
            }
            if (i == Resolve) {
                srv(0,m_Textures[CloudView]); srv(1,m_RawDepth); srv(3,m_RawFront);
                srv(4,m_History); srv(5,m_PrevDepth);
            }
            if (i == SkyView || i == CloudView || i == Beer || i == SunVolume) srv(5,m_Textures[Density]);
            if (i == SkyView || i == CloudView) srv(8,m_Textures[CloudSdf]); // [remake] Empty-space skipping.
            if (i == SkyView || i == CloudView || i == Density) {
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(2)); // [remake]
                bindings.addItem(nvrhi::BindingSetItem::Sampler(2, m_VolumeWrap));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(4));
                bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_Textures[NoiseBake]));
                layout.addItem(nvrhi::BindingLayoutItem::Sampler(1));
                bindings.addItem(nvrhi::BindingSetItem::Sampler(1, m_LinearClampSampler));
                for (uint32_t j=0; j<RemakeWeather::Field::Layers; ++j) {
                    if (!m_FieldTextures[j]) continue; // [remake] keep the other pipelines alive
                    layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(1+j));
                    bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(1+j,m_FieldTextures[j]));
                }
            }
            auto bindingLayout = device->createBindingLayout(layout);
            m_BindingSets[i] = device->createBindingSet(bindings, bindingLayout);
            nvrhi::ComputePipelineDesc pipeline;
            pipeline.setComputeShader(shader).addBindingLayout(bindingLayout);
            // [remake] The weather pass samples the same bindless DDS table as path tracing.
            if (i == SkyView) {
                auto* pipelineGraph = Scene::GetSingleton()->GetSceneGraph();
                if (pipelineGraph && pipelineGraph->GetTextureDescriptors())
                    pipeline.addBindingLayout(pipelineGraph->GetTextureDescriptors()->m_Layout);
            }
            m_Pipelines[i] = device->createComputePipeline(pipeline);
        }
        // [remake] Build the SDF with one init pass and three separable sweeps.
        {
            // [remake] Strict ping-pong with no read-write hazard: INIT fills the temp
            // volume, X and Z write the published volume, Y refills the temp one, so the
            // final distances always land in m_Textures[CloudSdf], which CloudView and
            // SkyView sample at t8.
            const struct { const wchar_t* define; nvrhi::ITexture* target; nvrhi::ITexture* source; } passes[4] = {
                { L"SDF_INIT", m_CloudSdfTemp, m_Textures[Density] },        // temp  <- atlas
                { L"SDF_SWEEP_X", m_Textures[CloudSdf], m_CloudSdfTemp },    // sdf   <- temp
                { L"SDF_SWEEP_Y", m_CloudSdfTemp, m_Textures[CloudSdf] },    // temp  <- sdf
                { L"SDF_SWEEP_Z", m_Textures[CloudSdf], m_CloudSdfTemp },    // sdf   <- temp (final)
            };
            for (int p = 0; p < 4; ++p) {
                winrt::com_ptr<IDxcBlob> blob;
                eastl::vector<DxcDefine> defines{ { passes[p].define, L"1" } };
                ShaderUtils::CompileShader(blob, L"data/shaders/atmosphere/CloudSdf.hlsl", defines, ShaderStage::Compute);
                if (!blob) continue;
                auto shader = device->createShader({ nvrhi::ShaderType::Compute, "", "Main" }, blob->GetBufferPointer(), blob->GetBufferSize());
                if (!shader) continue;
                nvrhi::BindingLayoutDesc layout;
                layout.visibility = nvrhi::ShaderType::Compute;
                nvrhi::BindingSetDesc bindings;
                layout.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
                bindings.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_AtmosphereBuffer));
                layout.addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
                bindings.addItem(nvrhi::BindingSetItem::Texture_UAV(0, passes[p].target));
                if (p == 0) {
                    layout.addItem(nvrhi::BindingLayoutItem::Sampler(1));
                    bindings.addItem(nvrhi::BindingSetItem::Sampler(1, m_LinearClampSampler));
                    layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(5));
                    bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(5, passes[p].source));
                } else {
                    layout.addItem(nvrhi::BindingLayoutItem::Texture_SRV(8));
                    bindings.addItem(nvrhi::BindingSetItem::Texture_SRV(8, passes[p].source));
                }
                auto bindingLayout = device->createBindingLayout(layout);
                m_SdfSets[p] = device->createBindingSet(bindings, bindingLayout);
                nvrhi::ComputePipelineDesc pipeline;
                pipeline.setComputeShader(shader).addBindingLayout(bindingLayout);
                m_SdfPipelines[p] = device->createComputePipeline(pipeline);
            }
            m_Pipelines[CloudSdf] = m_SdfPipelines[0];
            m_BindingSets[CloudSdf] = m_SdfSets[0];
        }
        m_HistoryValid = m_DensityValid = false; // [remake]
        m_NoiseReady = false; // [remake]
        m_LastMieScale = -1.0f;
    }

    void Atmosphere::Execute(nvrhi::ICommandList* commandList)
    {
        auto* scene = Scene::GetSingleton();
        const auto* camera = scene->GetCameraData();
        const auto& ll = scene->m_FeatureData->LinearLighting;
        AtmosphereData data{};
        RemakeWeather::Forcing forcing{}; // [remake]
        data.CloudType = static_cast<uint32_t>(CloudOverride.load());
        data.OpenSky = scene->GetLightingState().openSky;
        bool ready = true;
        for (size_t i = 0; i < Count; ++i)
            ready = ready && m_Pipelines[i] && m_BindingSets[i];
        if (!ready)
            data.OpenSky = 0;
        data.EnableACEScg = ll.enableLinearLighting && ll.enableACEScg;
        data.Time = camera->Time;
        bool freezeSky = false; // [remake] Freeze small corrections, but allow a manual time jump.
        bool auroraWeather = false; // [remake]
        data.CameraHeightKm = std::clamp(0.1f + camera->Position.z * (0.001f / 70.0f), 0.05f, 50.0f);
        data.MieScale = data.ClearFactor = 1.0f;
        data.SunDirection = { 0.0f, 0.0f, -1.0f };
        // [remake] Positions in kilometres, extinction in inverse kilometres.
        data.WeatherOriginKm = { camera->Position.x / 70000.0f, camera->Position.y / 70000.0f };
        static const auto localConfig=RemakeWeather::LocalConfig::Read();
        const bool localEnabled=localConfig.enabled && !RemakeWeather::forceNative.load();
        float precipitationRate=1;
        const char* profileName="native";
        data.CloudCover = 0.32f;
        data.WeatherTint = { 0.45f, 0.60f, 0.88f };
        data.HazeExtinction = 0.10f;
        data.RealmNebula = data.RealmEye = data.RealmSwirl = data.RealmFigures = 0xFFFFu;
        Util::Celestial::NightLights night{};
        // [remake] Celestial smoothing state shared by the star rotation and both moon directions.
        const auto frameNow = std::chrono::steady_clock::now();
        const float frameDt = m_HasSmoothTime
            ? std::min(std::chrono::duration<float>(frameNow - m_LastExecTime).count(), 0.25f)
            : 0.0f;
        m_LastExecTime = frameNow;
#if defined(SKYRIM)
        if (auto* sky = RE::Sky::GetSingleton()) {
            if (auto* weather = sky->currentWeather) {
                using WeatherFlag = RE::TESWeather::WeatherDataFlag;
                // [remake] Respect native aurora weather and allow a clear-night fallback.
                auroraWeather = weather->data.flags.any(WeatherFlag::kPermAurora, WeatherFlag::kAuroraFollowsSun);
                if (weather->data.flags.any(WeatherFlag::kRainy, WeatherFlag::kSnow)) {
                    data.ClearFactor = 0.30f;
                    data.MieScale = 4.0f;
                } else if (weather->data.flags.any(WeatherFlag::kCloudy)) {
                    data.ClearFactor = 0.55f;
                    data.MieScale = 2.4f;
                }
            }
            // [remake] Smooth star rotation: currentGameHour jumps in ticks, the raw product made
            // the sky advance in visible steps ("tick, freeze, tick").
            const float rawHour = sky->currentGameHour;
            float hourDelta = rawHour - m_LastRawGameHour;
            if (hourDelta > 12.0f) hourDelta -= 24.0f;
            if (hourDelta < -12.0f) hourDelta += 24.0f;
            const bool timeJump = !m_HasSmoothTime || std::abs(hourDelta) > 0.02f;
            const bool paused = RE::UI::GetSingleton() && RE::UI::GetSingleton()->GameIsPaused();
            // [remake] Use elapsed seconds, independent of the engine camera timer.
            freezeSky = paused && !timeJump;
            // [remake] Follow weather transitions without teleporting the cloud field.
            const auto cover = [](const RE::TESWeather* w) {
                using F = RE::TESWeather::WeatherDataFlag;
                if (w && w->data.flags.any(F::kRainy, F::kSnow)) return 0.97f;
                if (w && w->data.flags.any(F::kCloudy)) return 0.74f;
                return 0.32f;
            };
            const float blend = sky->lastWeather ? std::clamp(sky->currentWeatherPct, 0.0f, 1.0f) : 1.0f;
            data.CloudCover = std::lerp(cover(sky->lastWeather), cover(sky->currentWeather), blend);
            data.Storm = std::clamp((data.CloudCover - 0.74f) / 0.23f, 0.0f, 1.0f);
            // [remake] Resolve weather forcing and wind in m/s before querying the map.
            const auto precip = [](RE::TESWeather* w, bool snow) {
                if (!w) return 0.0f;
                using F = RE::TESWeather::WeatherDataFlag;
                if (snow) return w->data.flags.any(F::kSnow) ? 1.0f : 0.0f;
                return w->data.flags.any(F::kRainy) && w->data.thunderLightningFrequency != 0 ? 1.0f : 0.0f;
            };
            const auto rain=[](const RE::TESWeather* w) {
                return w && w->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) ? 1.0f : 0.0f;
            };
            data.Rain=std::lerp(rain(sky->lastWeather),rain(sky->currentWeather),blend);
            data.Snow = std::lerp(precip(sky->lastWeather,true),precip(sky->currentWeather,true),blend);
            data.Thunder = std::lerp(precip(sky->lastWeather,false),precip(sky->currentWeather,false),blend);
            const float speed = 4.0f+14.0f*std::clamp(sky->windSpeed,0.0f,1.0f);
            forcing.wind = { speed*std::sin(sky->windAngle), speed*std::cos(sky->windAngle), 0.0f };
            forcing.heating = std::cos((rawHour-14.0f)*DirectX::XM_2PI/24.0f);
            forcing.reset = timeJump;
            auto* viewer = RE::PlayerCharacter::GetSingleton();
            auto* world = viewer && data.OpenSky ? viewer->GetWorldspace() : nullptr;
            if (world) {
                const auto id = world->GetFormID();
                forcing.world = id; // [remake]
                if (id == 0x2EE41u) data.Realm = 1;
                if (auto* files = RE::TESDataHandler::GetSingleton()) {
                    if ((id & 0xFFFFFFu) == 0x1408u && id == files->LookupFormID(0x1408u, "Dawnguard.esm")) data.Realm = 2;
                    if ((id & 0xFFFFFFu) == 0x1C0B2u && id == files->LookupFormID(0x1C0B2u, "Dragonborn.esm")) data.Realm = 3;
                }
            }
            const auto& horizon = sky->skyColor[RE::TESWeather::ColorTypes::kHorizon];
            data.WeatherTint = ToLinear({ horizon.red, horizon.green, horizon.blue });
            const float fogEnd = std::clamp(sky->fogFar / 70000.0f, 0.05f, 10.0f);
            data.FogStartKm = std::clamp(sky->fogNear / 70000.0f, 0.0f, fogEnd * 0.8f);
            const float tau = -std::log(1.0f - std::clamp(sky->fogClamp, 0.1f, 0.98f));
            const float weatherExt = tau / (fogEnd - data.FogStartKm);
            data.HazeExtinction = data.Realm ? std::clamp(weatherExt, 1.0f, 22.0f) :
                std::clamp(weatherExt * 0.25f, 0.06f, 0.85f) + 1.55f * data.Storm;
            if (data.Realm) {
                // [remake] Native paths from SovngardeSky, DLC01SoulCairnSky01 and ApocryphaSky.
                static constexpr const char* maps[3][4] = {
                    { "textures\\sky\\sovngardenebula01.dds", "textures\\sky\\sovngardeeye.dds",
                      "textures\\sky\\sovngardeswirl01.dds", "textures\\sky\\sovngardenebula02.dds" },
                    { "textures\\dlc01\\sky\\soulcairnnebula01.dds", "textures\\dlc01\\sky\\soulcairneye01.dds",
                      "textures\\dlc01\\sky\\soulcairnswirl01.dds", nullptr },
                    { "textures\\dlc02\\effects\\apocryphaeyetile.dds", "textures\\dlc02\\effects\\apocryphaeyetiletrim.dds",
                      nullptr, nullptr }
                };
                const auto index = data.Realm - 1u;
                uint32_t* slots[] = { &data.RealmNebula, &data.RealmEye, &data.RealmSwirl, &data.RealmFigures };
                const auto fallback = GetRenderer()->GetBlackTextureDescriptor();
                for (unsigned j = 0; j < 4; ++j) {
                    if (!maps[index][j]) continue;
                    auto& source = m_RealmSources[index][j];
                    if (!m_RealmLoaded[index]) RE::BSShaderManager::GetTexture(maps[index][j], true, source, false);
                    auto& map = m_RealmMaps[index][j];
                    if (!source) continue;
                    if (map.texture.texture.expired()) map.initialized = false;
                    map.Update(source.get(), fallback);
                    if (!map.texture.texture.expired() && map.texture.width > 1)
                        *slots[j] = map.texture.GetDescriptorIndex();
                }
                m_RealmLoaded[index] = true;
            }
            if (!paused)
                m_NightSeconds += frameDt;
            data.Time = static_cast<float>(m_NightSeconds);
            float springWeight=0.f;
            float timeScale = 20.0f;
            if (auto* calendar = RE::Calendar::GetSingleton()) {
                timeScale = calendar->GetTimescale();
                // [remake] Change the curtain layout at noon, while the aurora is invisible.
                const float day = std::max(0.0f, calendar->GetDaysPassed());
                forcing.gameDays = day; // [remake] Northern seasonal cycle, warmest in July.
                float doy = calendar->GetDay();
                const auto month = std::min(calendar->GetMonth(),11u);
                for (uint32_t m=0;m<month;++m) doy += RE::Calendar::DAYS_IN_MONTH[m];
                forcing.season = std::cos((doy-198.0f)*DirectX::XM_2PI/365.0f);
                springWeight=RemakeWeather::Ramp(0.35f,0.95f,std::cos((doy-106.f)*DirectX::XM_2PI/365.f));
                data.AuroraNight = static_cast<uint32_t>(std::floor(day + 0.5f));
            }
            if (localEnabled && !data.Realm && data.OpenSky && data.Rain+data.Snow>0) {
                // [remake] Slow fronts cross several kilometres. Pausing freezes their phase.
                const float dayLight=RemakeWeather::Ramp(0,1.5f,std::min(rawHour-6.f,18.f-rawHour));
                const float spring=springWeight;
                const float cold=RemakeWeather::Ramp(0,1,0.36f-0.47f*forcing.season-0.20f*forcing.heating
                    +0.16f*data.CameraHeightKm+0.035f*data.WeatherOriginKm.y);
                const float front=0.5f+0.5f*std::sin(data.Time*0.012f+data.WeatherOriginKm.x*0.48f+data.WeatherOriginKm.y*0.31f);
                const int request=RemakeWeather::profile.load();
                const auto a=RemakeWeather::Evaluate(sky->lastWeather,dayLight,spring,cold,front,request);
                const auto b=RemakeWeather::Evaluate(sky->currentWeather,dayLight,spring,cold,front,request);
                const float wet=std::max(0.001f,data.Rain+data.Snow);
                profileName=blend<0.5f ? a.name : b.name;
                precipitationRate=std::lerp(a.rate,b.rate,blend)/wet;
                data.CloudCover=std::lerp(a.cloud,b.cloud,blend);
                data.Storm=std::lerp(a.storm,b.storm,blend);
                data.Thunder=std::lerp(a.thunder,b.thunder,blend);
                data.ClearFactor=std::lerp(a.clear,b.clear,blend);
                data.MieScale=1+3*(1-data.ClearFactor)/0.76f;
                forcing.wetSnow=std::lerp(a.wetSnow,b.wetSnow,blend);
                const float gain=std::lerp(a.wind,b.wind,blend);
                forcing.wind.east*=gain;
                forcing.wind.north*=gain;
                data.HazeExtinction=std::clamp(weatherExt*0.25f,0.06f,0.85f)*(1-0.75f*data.ClearFactor)
                    +1.55f*data.Storm+data.Snow*data.Storm*1.6f;
            }
            if (timeJump) {
                m_SmoothGameHour = rawHour;
            } else if (!paused && frameDt > 0.0f) {
                m_SmoothGameHour += frameDt * (timeScale / 3600.0f);
                double diff = rawHour - m_SmoothGameHour; // [remake]
                if (diff > 12.0f) diff -= 24.0f;
                if (diff < -12.0f) diff += 24.0f;
                m_SmoothGameHour += diff * std::min(frameDt * 1.5f, 1.0f);
            }
            m_HasSmoothTime = true;
            m_LastRawGameHour = rawHour;
            m_SmoothGameHour = std::fmod(m_SmoothGameHour + 48.0, 24.0); // [remake]
            data.StarAngle = static_cast<float>(m_SmoothGameHour * (DirectX::XM_2PI / 24.0)); // [remake]
            if (auto* graph = scene->GetSceneGraph(); ready && graph && !data.OpenSky) {
                data.PortalCount = graph->GetPortalCount();
                if (data.PortalCount)
                    data.SunDirection = graph->GetPortalSun();
            }
            if (auto* graph = scene->GetSceneGraph(); graph && ready) {
                data.WindowSide = graph->GetWindowSide();
                // Bleak Falls shafts are open to the sky only along unobstructed
                // rays through the measured rim. Keep ordinary cave misses black.
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* cell = player ? player->GetParentCell() : nullptr;
                if (cell && !data.OpenSky && scene->m_Settings.GeneralSettings.RemakePipeline) {
                    if (cell->GetFormID() == 0x371DE) data.WindowSide = 3;
                    if (cell->GetFormID() == 0x371DD) data.WindowSide = 4;
                }
                if (data.WindowSide >= 3) {
                    Util::Celestial::GetNightLights(night, true);
                    float north = cell->GetNorthRotation();
                    if (std::abs(north) > 6.5f) north *= DirectX::XM_PI / 180.f;
                    RE::NiMatrix3 rot;
                    rot.MakeZRotation(-north);
                    const auto rotate = [&](float3 v) {
                        return Util::Math::Float3(rot * RE::NiPoint3(v.x,v.y,v.z));
                    };
                    data.SunDirection = rotate(night.SunDirection);
                    night.Masser.Direction = rotate(night.Masser.Direction);
                    night.Secunda.Direction = rotate(night.Secunda.Direction);
                } else if (data.WindowSide) {
                    const bool inside = data.WindowSide == KynarethWindow::Temple;
                    data.WindowCenter = Util::Math::Float3(KynarethWindow::Center(data.WindowSide));
                    data.WindowOutward = inside ? float3(0,-1,0) : float3(-0.70710678f,0.70710678f,0);
                    data.WindowHalfWidth = inside ? 23.5f : 17.5f;
                    data.WindowHalfHeight = inside ? 36.5f : 32.0f;
                    if (inside) {
                        Util::Celestial::GetNightLights(night, true);
                        const auto rot = KynarethWindow::ToOther(KynarethWindow::City).rotate;
                        const auto local = [&](float3 v) {
                            return Util::Math::Float3(rot * RE::NiPoint3(v.x,v.y,v.z));
                        };
                        data.SunDirection = local(night.SunDirection);
                        night.Masser.Direction = local(night.Masser.Direction);
                        night.Secunda.Direction = local(night.Secunda.Direction);
                        data.CameraHeightKm = std::max(0.05f, data.CameraHeightKm - 3041.5f / 70000.0f);
                    }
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
        data.SunIlluminance = 5.5f * data.ClearFactor; // [remake] calibrated sky-to-sun ratio for outdoor shadow fill.
        // [remake] Native moon textures: the authored DDS already carries the crater field, maria
        // and the phase mask, so the path tracer shows the real Masser and Secunda.
#if defined(SKYRIM)
        if (auto* moonSky = RE::Sky::GetSingleton()) {
            const auto moonTexture = [](RE::Moon* a_moon) -> RE::NiSourceTexture* {
                if (!a_moon || !a_moon->moonMesh)
                    return nullptr;
                auto* property = netimmerse_cast<RE::BSSkyShaderProperty*>(
                    Util::Adapter::GetGeometryRuntimeData(a_moon->moonMesh.get()).shaderProperty);
                return property ? property->pBaseTexture : nullptr;
            };
            m_MasserTexture.Update(moonTexture(moonSky->masser), GetRenderer()->GetBlackTextureDescriptor());
            m_SecundaTexture.Update(moonTexture(moonSky->secunda), GetRenderer()->GetBlackTextureDescriptor());
            data.MasserTexID = m_MasserTexture.sourceTexture ? m_MasserTexture.texture.GetDescriptorIndex() : 0xFFFFu;
            data.SecundaTexID = m_SecundaTexture.sourceTexture ? m_SecundaTexture.texture.GetDescriptorIndex() : 0xFFFFu;
        } else {
            data.MasserTexID = data.SecundaTexID = 0xFFFFu;
        }
#else
        data.MasserTexID = data.SecundaTexID = 0xFFFFu;
#endif
        data.MasserDirection = night.Masser.Direction;
        data.MasserIntensity = night.Masser.Intensity;
        data.MasserColor = ToLinear(night.Masser.Color);
        data.MasserAngularRadius = 0.078f; // [remake] Apparent radius only, independent of lunar illumination; Masser stays larger than Secunda.
        data.SecundaDirection = night.Secunda.Direction;
        data.SecundaIntensity = night.Secunda.Intensity;
        data.SecundaColor = ToLinear(night.Secunda.Color);
        data.SecundaAngularRadius = 0.030f; // [remake]
        // [remake] Smooth moon directions so both discs glide instead of hopping per clock tick.
        const auto dot3 = [](const float3& a, const float3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
        const auto smoothMoonDir = [&](float3& state, bool& has, const float3& target) {
            const float cosLimit = std::cos(3.0f * DirectX::XM_PI / 180.0f);
            if (!has || dot3(state, target) < cosLimit) {
                state = target;
                has = true;
                return;
            }
            if (freezeSky) return; // [remake]
            const float k = std::min(frameDt * 4.0f, 1.0f);
            state.x += (target.x - state.x) * k;
            state.y += (target.y - state.y) * k;
            state.z += (target.z - state.z) * k;
            const float len = std::sqrt(state.x * state.x + state.y * state.y + state.z * state.z);
            if (len > 1e-5f) {
                state.x /= len;
                state.y /= len;
                state.z /= len;
            } else {
                state = target;
            }
        };
        smoothMoonDir(m_SmoothMasserDir, m_HasSmoothMasser, night.Masser.Direction);
        smoothMoonDir(m_SmoothSecundaDir, m_HasSmoothSecunda, night.Secunda.Direction);
        data.MasserDirection = m_SmoothMasserDir;
        data.SecundaDirection = m_SmoothSecundaDir;
        if (night.SunBelowHorizon && data.SecundaDirection.z > 0.02f)
            data.SecundaIntensity = std::max(data.SecundaIntensity, 0.35f); // [remake] visible Secunda disc
        // [remake] Suppress the clear-night fallback under cloud, rain and snow.
        const float activity = auroraWeather ? 1.0f : (data.ClearFactor >= 0.8f ? 0.85f : 0.0f);
        data.AuroraIntensity = (!data.Realm && night.SunBelowHorizon && data.OpenSky && !data.PortalCount)
            ? activity * data.ClearFactor : 0.0f;
        s_AuroraActive.store(data.AuroraIntensity > 0.0f, std::memory_order_relaxed); // [remake]
        data.MasserPhase = night.Masser.PhaseAngle;
        data.SecundaPhase = night.Secunda.PhaseAngle;
        data.StarIntensity = data.ClearFactor;
        if (data.Realm) { // [remake] The realm sky supplies its own celestial light.
            data.MasserIntensity = data.SecundaIntensity = 0.0f;
            data.StarIntensity = 0.0f;
        }
        // [remake] Fixed weather cadence, per-frame wind extrapolation in WeatherSky.
        using Grid = RemakeWeather::Field;
        forcing.seconds = m_NightSeconds;
        forcing.eastKm = data.WeatherOriginKm.x;
        forcing.northKm = data.WeatherOriginKm.y;
        forcing.coverage = data.CloudCover;
        forcing.snow = data.Snow;
        forcing.thunder = data.Thunder;
        forcing.storm = data.Storm;
        if (ready && !data.Realm && (data.OpenSky || data.WindowSide || data.PortalCount)) {
            if (m_Field.Update(forcing)) {
                constexpr size_t row = Grid::Side*sizeof(RemakeWeather::Cell);
                for (int j=0;j<Grid::Layers;++j)
                    commandList->writeTexture(m_FieldTextures[j],0,0,m_Field.grid[j].data(),row,row*Grid::Side);
            }
            data.FieldCenterKm = { float(m_Field.centerX)*Grid::StepKm, float(m_Field.centerY)*Grid::StepKm };
            data.FieldSpanKm = Grid::StepKm*Grid::Side;
            data.FieldAge = std::clamp(float(forcing.seconds-m_Field.stamp),0.0f,0.5f);
            const int z = std::clamp(int(4.0f*std::sqrt(data.CameraHeightKm)+0.5f),0,Grid::Levels-1);
            const auto& air = m_Field.grid[Grid::Air][Grid::Index(Grid::Half,Grid::Half,z)];
            data.LocalHumidity = air.y;
            const auto& wind=m_Field.grid[Grid::Wind][Grid::Index(Grid::Half,Grid::Half,z)];
            const int upperZ = std::min(z + 2, static_cast<int>(Grid::Levels) - 1);
            const auto& upperWind = m_Field.grid[Grid::Wind][Grid::Index(Grid::Half, Grid::Half, upperZ)];
            const float mixUpper = 0.12f + 0.28f * wind.w;
            data.LocalWind = {
                std::lerp(wind.x, upperWind.x, mixUpper),
                std::lerp(wind.y, upperWind.y, mixUpper),
                wind.z
            };
            data.WeatherSeason=forcing.season;
            data.WeatherHeat=forcing.heating;
            data.LocalTemperature = air.x;
            data.WeatherWorld = forcing.world; // [remake] Gate the Tamriel summit model.
            data.HazeExtinction *= 0.50f + 1.60f*std::pow(air.y,4.0f);
        }
        // [remake] Reset on world, weather or time discontinuities. Snap each level
        // independently to its lattice. The far level spans 0 to 16.384 km.
        const bool active = ready && !data.Realm && (data.OpenSky || data.WindowSide || data.PortalCount);
        const bool reset = !m_DensityValid || forcing.reset || data.WeatherWorld != m_World ||
            data.CloudType != m_Genus || std::abs(data.CloudCover-m_LastCover)>0.12f ||
            std::abs(data.Storm-m_LastStorm)>0.12f || data.Time<m_LastClock || data.Time-m_LastClock>0.3f;
        bool refill = reset;
        for (int level=0;level<4;++level) {
            const float dx = 0.002f*float(1u<<(2*level));
            const float step = dx*32.0f;
            auto& g = m_Centers[level];
            const float z = level==3 ? 64.0f*dx : std::max(64.0f*dx,data.CameraHeightKm);
            const auto snap = [step](float x) { return std::round(x/step)*step; };
            if (reset || std::abs(data.WeatherOriginKm.x-g.x)>step ||
                std::abs(data.WeatherOriginKm.y-g.y)>step || std::abs(z-g.z)>step) {
                g = {snap(data.WeatherOriginKm.x),snap(data.WeatherOriginKm.y),snap(z),dx};
                refill = true;
            }
            data.DensityGrid[level] = g;
        }
        data.WeatherDt = reset ? 0.0f : std::clamp(data.Time-m_LastClock,0.0f,0.25f);
        data.FluidShiftKm = {data.FieldCenterKm.x-m_FluidCenter.x,data.FieldCenterKm.y-m_FluidCenter.y};
        data.FluidReset = reset;
        const float windFluidScale = std::clamp(0.65f + 0.07f * std::hypot(data.LocalWind.x, data.LocalWind.y), 0.6f, 2.2f);
        data.FluidDt = freezeSky ? 0.0f : data.WeatherDt * 0.5f * windFluidScale;
        if (active) m_FluidCenter = data.FieldCenterKm;
        data.RefreshAll = refill ? 1u : 0u;
        data.WeatherFrame = m_WeatherFrame++;
        // [remake] Ordinary near-clipmap snaps must not discard the temporal history.
        data.HistoryValid = (m_HistoryValid && !reset && data.OpenSky) ? 1.0f : 0.0f;
        for (int j=0;j<16;++j)
            // [remake] 16 slices per frame: two adjacent slabs follow the accelerated cadence.
            if (refill || (!freezeSky && (uint32_t(j) == (data.WeatherFrame & 7u) * 2u ||
                                          uint32_t(j) == (data.WeatherFrame & 7u) * 2u + 1u))) m_SliceTime[j]=data.Time;
        for (int j=0;j<4;++j)
            data.SliceTimes[j]={m_SliceTime[4*j],m_SliceTime[4*j+1],m_SliceTime[4*j+2],m_SliceTime[4*j+3]};
        // [remake] Snow persistence is an estimate based on weather and local temperature.
        if (reset) m_Snow = data.Snow;
        m_Snow = std::clamp(m_Snow+data.WeatherDt*(data.Snow*0.035f-
            (1-data.Snow)*std::max(data.LocalTemperature,0.0f)*0.0007f),0.0f,1.0f);
        data.SnowCover = m_Snow;
        data.GroundReflectance = {0.14f+0.60f*m_Snow,0.17f+0.61f*m_Snow,0.11f+0.73f*m_Snow};
        m_World=data.WeatherWorld; m_Genus=data.CloudType; m_LastClock=data.Time;
        m_LastCover=data.CloudCover; m_LastStorm=data.Storm;
        m_HistoryValid = active && data.OpenSky;
        m_DensityValid = active;
        if (active && refill) // [remake] Distinguish sparse updates from expensive full refreshes.
            logger::info("[WeatherVolume] frame={} world={:08X} full=1 reset={} camera=({:.3f},{:.3f},{:.3f})",
                data.WeatherFrame,data.WeatherWorld,reset,data.WeatherOriginKm.x,data.WeatherOriginKm.y,data.CameraHeightKm);
        if (localEnabled) localConfig.Publish(data);
        RemakeWeather::sunlight.store(data.WeatherEnabled && data.Rain+data.Snow>0 ? data.ClearFactor : -1.f);
        data.SpawnRates.x*=precipitationRate;
        data.SpawnRates.y*=precipitationRate;
        m_LocalActive=data.WeatherEnabled!=0;
        m_ReplacesPrecipitation=m_LocalActive && (data.Rain+data.Snow>0.001f) &&
            (data.Rain<=0 || data.SpawnRates.x>0) && (data.Snow<=0 || data.SpawnRates.y>0);
        // The native renderer owns both emitters during a mixed transition if either is disabled.
        if (!m_ReplacesPrecipitation) data.SpawnRates.x=data.SpawnRates.y=0.0f;
        RemakeWeather::nativePrecipitation.store(data.OpenSky && !data.Realm &&
            data.Rain+data.Snow>0.001f && !m_ReplacesPrecipitation);
        if (data.WeatherDt > 0.0f) {
            const float windSpd = std::hypot(data.LocalWind.x, data.LocalWind.y);
            m_WindPhase += static_cast<double>(data.WeatherDt) * (0.65 + 0.16 * windSpd);
            RemakeWeather::windPhase.store(static_cast<float>(m_WindPhase), std::memory_order_relaxed);
        }
        *m_WindWeather=data;
        commandList->writeBuffer(m_AtmosphereBuffer, &data, sizeof(data));
        static int s_LogCounter = 0;
        if (++s_LogCounter >= 120) {
            s_LogCounter = 0;
            float hour = 0.0f;
#if defined(SKYRIM)
            if (auto* skyLog = RE::Sky::GetSingleton())
                hour = skyLog->currentGameHour;
#endif
            // [remake] Keep enough precision to measure motion across log samples.
            // [remake] Track native asset availability and weather in each world.
#if defined(SKYRIM)
            if (data.Rain+data.Snow>0.001f && !m_ReplacesPrecipitation) {
                auto* sky=RE::Sky::GetSingleton();
                auto* emit=sky ? sky->precip : nullptr;
                logger::info("[NativeWeather] current={} previous={} density={:.3f}/{:.3f}",
                    emit && emit->currentPrecip.get(),emit && emit->lastPrecip.get(),
                    emit ? emit->currentParticleDensity : 0.f,emit ? emit->lastParticleDensity : 0.f);
            }
#endif
            logger::info("[WeatherProfile] mode={} rate={:.2f} sun={:.2f} wetSnow={:.2f}",
                profileName,precipitationRate,data.ClearFactor,forcing.wetSnow);
            logger::info("[LocalWeather] active={} zones={} wind=({:.2f},{:.2f}) rain={:.2f} snow={:.2f} replace={}",
                data.WeatherEnabled,data.ZoneCount,data.LocalWind.x,data.LocalWind.y,data.Rain,data.Snow,m_ReplacesPrecipitation);
            logger::info("[WeatherField] world={:08X} mode={} T={:.1f} RH={:.2f} season={:.2f} map={} thunder={:.2f}",
                forcing.world, data.CloudType, data.LocalTemperature, data.LocalHumidity, forcing.season, m_Field.mapped, data.Thunder);
            logger::info("[WeatherSky] realm={} maps={},{},{},{} cover={:.2f} storm={:.2f} haze={:.3f} startKm={:.3f}",
                data.Realm, data.RealmNebula, data.RealmEye, data.RealmSwirl, data.RealmFigures,
                data.CloudCover, data.Storm, data.HazeExtinction, data.FogStartKm);
            logger::info("[Atmosphere] hour={:.2f} openSky={} sunBelow={} sun=({:.2f},{:.2f},{:.2f}) masser=int {:.2f} dir=({:.6f},{:.6f},{:.6f}) secunda=int {:.2f} dir=({:.6f},{:.6f},{:.6f}) mie={} clear={:.2f} stars={:.2f} portals={} windowSide={} masserTex={} secundaTex={} aurora={:.2f} starAngle={:.8f} seconds={:.4f} phase=({:.2f},{:.2f})",
                hour, data.OpenSky, night.SunBelowHorizon, data.SunDirection.x, data.SunDirection.y, data.SunDirection.z,
                data.MasserIntensity, data.MasserDirection.x, data.MasserDirection.y, data.MasserDirection.z,
                data.SecundaIntensity, data.SecundaDirection.x, data.SecundaDirection.y, data.SecundaDirection.z,
                data.MieScale, data.ClearFactor, data.StarIntensity, data.PortalCount, data.WindowSide,
                data.MasserTexID, data.SecundaTexID, data.AuroraIntensity, data.StarAngle, data.Time,
                data.MasserPhase, data.SecundaPhase);
        }

        if (!ready) return; // [remake] Never dispatch an incomplete pipeline.
        if (!data.OpenSky && !data.PortalCount && !data.WindowSide) {
            if (!m_SkyCleared) {
                for (auto stage : { SkyView, Hemisphere })
                    commandList->clearTextureFloat(m_Textures[stage], nvrhi::AllSubresources, nvrhi::Color(0, 0, 0, 0));
                m_SkyCleared = true;
            }
            return;
        }
        m_SkyCleared = false;
        const size_t first = data.MieScale == m_LastMieScale ? ClearSky : Transmittance;
        if (!m_NoiseReady) { // [remake] Dispatch before the first consumer.
            nvrhi::ComputeState bake;
            bake.setPipeline(m_Pipelines[NoiseBake]).addBindingSet(m_BindingSets[NoiseBake]);
            commandList->setComputeState(bake);
            commandList->dispatch(32,32,32);
            m_NoiseReady = true;
        }
        // [remake] Density precedes direct shadows, environment and camera integration.
        const auto run = [&](size_t stage,uint32_t x,uint32_t y,uint32_t z) {
            nvrhi::ComputeState state;
            state.setPipeline(m_Pipelines[stage]).addBindingSet(m_BindingSets[stage]);
            commandList->setComputeState(state);
            commandList->dispatch(x,y,z);
        };
        if (active) {
            // [remake] Rebuild conservative bounds before density and sunlight before both views.
            if (reset || data.FluidDt > 0 || data.FluidShiftKm.x != 0 || data.FluidShiftKm.y != 0) {
                run(FluidA,12,12,12);
                run(FluidB,12,12,12);
            }
            run(CloudBounds,16,16,1);
            if (refill || !freezeSky) run(Density,32,32,refill ? 128u : 16u); // [remake] full cycle in 8 frames
            // [remake] Rebuild empty-space distances right after every density update.
            for (int s = 0; s < 4; ++s) {
                if (!m_SdfPipelines[s] || !m_SdfSets[s]) continue;
                nvrhi::ComputeState sdf;
                sdf.setPipeline(m_SdfPipelines[s]).addBindingSet(m_SdfSets[s]);
                commandList->setComputeState(sdf);
                commandList->dispatch(16,16,32);
            }
            run(SunVolume,16,16,32);
            run(Beer,96,48,1);
        }
        for (size_t i = first; i < NoiseBake; ++i) {
            if (i == CloudView && (!data.OpenSky || data.Realm)) continue; // [remake]
            // [remake] Refresh the indirect-light environment at half rate in stable weather.
            if (active && !refill && data.HistoryValid && (data.WeatherFrame&1u) &&
                (i==SkyView || i==Hemisphere)) continue;
            nvrhi::ComputeState state;
            state.setPipeline(m_Pipelines[i]).addBindingSet(m_BindingSets[i]);
            if (i == SkyView) { // [remake]
                auto* dispatchGraph = scene->GetSceneGraph();
                if (dispatchGraph && dispatchGraph->GetTextureDescriptors())
                    state.addBindingSet(dispatchGraph->GetTextureDescriptors()->m_DescriptorTable->GetDescriptorTable());
            }
            commandList->setComputeState(state);
            if (i == CloudView && data.HistoryValid) { // One Bayer phase per frame.
                commandList->dispatch((widths[i] / 2 + 7) / 8, (heights[i] / 2 + 7) / 8);
            } else {
                commandList->dispatch((widths[i] + 7) / 8, (heights[i] + 7) / 8);
            }
        }
        if (active && data.OpenSky) { // [remake] Resolve before publishing to PT.
            run(Resolve,(widths[Resolve]+7)/8,(heights[Resolve]+7)/8,1);
            commandList->copyTexture(m_History,{},m_Textures[Resolve],{});
            commandList->copyTexture(m_PrevDepth,{},m_CloudDepth,{});
        }
        m_LastMieScale = data.MieScale;
    }
}
