#pragma once
#include "AtmosphereData.hlsli"
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>

namespace RemakeWeather
{
    // One immutable configuration, loaded once per game session.
    struct LocalConfig
    {
        struct Zone {
            uint32_t world;
            float4 center, extent, rules;
        };
        bool enabled = true;
        float4 spawn{1,1,0.12f,0.24f};
        float4 surface{1,1,0.16f,1};
        std::vector<Zone> zones;

        static float Number(const nlohmann::json& j, const char* key, float fallback, float low, float high)
        {
            const float value=j.value(key,fallback);
            if (!std::isfinite(value) || value<low || value>high)
                throw std::invalid_argument(key);
            return value;
        }

        static LocalConfig Read()
        {
            LocalConfig cfg;
            try {
                std::ifstream in("Data/SKSE/Plugins/CERT_Weather.json");
                if (!in) in.open("Data/Shaders/weather/LocalWeather.json");
                if (!in) return cfg;
                const auto j=nlohmann::json::parse(in);
                cfg.enabled=j.value("enabled",true);
                auto rate=[&](const char* name,float def) { return Number(j,name,def,0,2); };
                cfg.spawn={rate("rain",1),rate("snow",1),rate("dust",0.12f),rate("insects",0.24f)};
                cfg.surface={rate("wetness",1),rate("snowCover",1),rate("leaves",0.16f),rate("lightning",1)};
                if (j.contains("zones")) {
                    if (!j.at("zones").is_array()) throw std::invalid_argument("zones");
                    for (const auto& z:j.at("zones")) {
                        auto xyz=z.at("centerUnits").get<std::array<float,3>>();
                        auto half=z.at("halfSizeMeters").get<std::array<float,3>>();
                        for (int i=0;i<3;i++)
                            if (!std::isfinite(xyz[i]) || !(half[i]>0 && half[i]<=5000))
                                throw std::invalid_argument("zone dimensions");
                        const auto world=z.at("world").get<int64_t>();
                        if (world<=0 || world>0xffffffffLL) throw std::invalid_argument("world");
                        cfg.zones.push_back({static_cast<uint32_t>(world),
                            {xyz[0],xyz[1],xyz[2],Number(z,"yawDegrees",0,-360,360)*0.01745329252f},
                            {70*half[0],70*half[1],70*half[2],70*Number(z,"featherMeters",1,0.01f,100)},
                            {Number(z,"wind",1,0,2),Number(z,"sky",1,0,2),
                             Number(z,"ground",1,0,2),Number(z,"heat",0,0,1)}});
                    }
                }
                logger::info("[LocalWeather] enabled={} zones={}",cfg.enabled,cfg.zones.size());
            } catch (const std::exception& e) {
                logger::warn("[LocalWeather] invalid JSON: {}. Keeping native precipitation.",e.what());
                cfg.enabled=false;
            }
            return cfg;
        }

        void Publish(AtmosphereData& data) const
        {
            data.WeatherEnabled=enabled && data.OpenSky && !data.Realm && data.WeatherWorld!=0;
            if (!data.WeatherEnabled) return;
            data.SpawnRates=spawn;
            data.SurfaceRates=surface;
            for (const auto& z:zones) {
                if (data.ZoneCount>=16) break;
                if (z.world!=data.WeatherWorld) continue;
                float dx=std::abs(z.center.x-data.WeatherOriginKm.x*70000);
                float dy=std::abs(z.center.y-data.WeatherOriginKm.y*70000);
                if (std::max(dx,dy)>z.extent.x+z.extent.y+z.extent.w+5000) continue;
                auto i=data.ZoneCount++;
                data.ZoneCenter[i]=z.center;
                data.ZoneExtent[i]=z.extent;
                data.ZoneRules[i]=z.rules;
            }
        }
    };
}
