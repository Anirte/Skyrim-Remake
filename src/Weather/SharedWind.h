#pragma once
// [remake] Immutable copy of the last completed weather grid, shared by worker threads.
#include "AtmosphereData.hlsli"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>

namespace RemakeWeather
{
    struct SceneSample {
        static constexpr unsigned width=41,height=23,count=width*height;
        using Rays=std::array<float4,count*2>;
        Rays rays{};
        uint64_t frame{};
        int64_t publishedMs{};
    };
    inline std::atomic<std::shared_ptr<const SceneSample>> sceneSample{};
    struct WindGrid
    {
        static constexpr unsigned side = 64;
        static constexpr unsigned offset = 128*128+1;
        static constexpr unsigned entries = side*side*2;
        using Values = std::array<float4, entries>;
        Values cells{};
        using Surfaces=std::array<float4,128*128>;
        Surfaces surface{};
        float4 shelter{0.f, 0.f, 1.f, -1.f};
        uint64_t frame{};
        int64_t publishedMs{};
        AtmosphereData weather{};

        static float Smooth(float x)
        {
            x=std::clamp(x,0.f,1.f);
            return x*x*(3-2*x);
        }

        // Match LocalWind.hlsli outside the terrain sampling grid.
        float3 Regional(float x,float y,float z) const
        {
            float gain=1;
            for (unsigned i=0;i<weather.ZoneCount;i++) {
                const auto& c=weather.ZoneCenter[i];
                const auto& e=weather.ZoneExtent[i];
                const float cs=std::cos(c.w),sn=std::sin(c.w);
                const float a=std::max(0.f,std::abs(cs*(x-c.x)+sn*(y-c.y))-e.x);
                const float b=std::max(0.f,std::abs(cs*(y-c.y)-sn*(x-c.x))-e.y);
                const float d=std::max(0.f,std::abs(z-c.z)-e.z);
                gain*=std::lerp(weather.ZoneRules[i].x,1.f,Smooth(std::sqrt(a*a+b*b+d*d)/e.w));
            }
            gain=std::min(gain,2.f)*(1.f+0.18f*std::sin(x*0.0012f+y*0.0007f-weather.Time*0.81f));
            return {std::clamp(weather.LocalWind.x*gain,-30.f,30.f),
                    std::clamp(weather.LocalWind.y*gain,-30.f,30.f),0};
        }

        float3 Sample(float x,float y,float z) const
        {
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return {};
            const float dx=std::abs(x-weather.WeatherOriginKm.x*70000.f);
            const float dy=std::abs(y-weather.WeatherOriginKm.y*70000.f);
            const float edge=Smooth((std::max(dx,dy)-1890.f)/245.f);
            const auto background=Regional(x,y,z);
            if (edge>=1) return background;
            // Each even half-metre column contributes one world-anchored sample.
            const float gx=x/70.f-0.25f,gy=y/70.f-0.25f;
            const int ix=int(std::floor(gx)),iy=int(std::floor(gy));
            float3 result{};
            for (int j=0;j<4;j++) {
                int u=ix+(j&1),v=iy+(j>>1);
                unsigned slot=(unsigned(u)&63u)+64*(unsigned(v)&63u);
                const auto& low=cells[slot];
                const auto& high=cells[slot+side*side];
                const float weight=(1-std::abs(gx-u))*(1-std::abs(gy-v));
                const auto& s=(high.w>low.w+35 && z>=high.w-70) ? high : low;
                float mix=s.w < -1e8f ? 1.f : std::max(edge,Smooth((std::abs(z-s.w)-140.f)/420.f));
                result.x+=weight*std::lerp(s.x,background.x,mix);
                result.y+=weight*std::lerp(s.y,background.y,mix);
                result.z+=weight*std::lerp(s.z,0.f,mix);
            }
            return result;
        }
    };
    inline std::atomic<std::shared_ptr<const WindGrid>> windGrid{};
    inline std::atomic<float> windPhase{ 0.0f };
    inline std::atomic<unsigned> treeSamples{}, grassSamples{}, fireSamples{}, smokeSamples{};
}
