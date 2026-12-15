#pragma once
// [remake] World-space atmospheric forcing. No engine or renderer dependencies.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace RemakeWeather
{
    struct Vector { float east, north, up; };
    struct Query {
        uint32_t world;
        Vector km;                // Local world axes, height above the sea-level datum.
        double gameDays;
        double seconds;           // Unpaused simulation clock, independent of game timescale.
    };
    struct WindSource {
        virtual ~WindSource() = default;
        // [remake] Read an immutable snapshot. Return false outside the wind map.
        virtual bool Sample(const Query& query, Vector& metresPerSecond) const noexcept = 0;
    };
    inline std::atomic<std::shared_ptr<const WindSource>> windMap{};
    inline void SetWindSource(std::shared_ptr<const WindSource> source)
    {
        windMap.store(std::move(source));
    }

    struct Forcing {
        uint32_t world = 0;
        double gameDays = 0.0, seconds = 0.0;
        float eastKm = 0, northKm = 0, season = 0, heating = 0;
        float coverage = 0.32f, storm = 0, snow = 0, thunder = 0, wetSnow = 0;
        Vector wind = {};
        bool reset = false;
    };
    struct Cell { float x,y,z,w; };
    static_assert(sizeof(Cell) == 16);
    class Field {
    public:
        static constexpr int Side = 33, Levels = 17, Half = Side / 2;
        static constexpr float StepKm = 1.5f;
        static constexpr int Count = Side * Side * Levels;
        enum Layer { Air, Wind, Transport, Layers };
        std::vector<Cell> grid[Layers];
        int centerX = 0, centerY = 0;
        double stamp = -1;
        uint32_t world = 0;
        bool mapped = false;
        Field() { for (auto& g : grid) g.resize(Count); }
        static constexpr int Index(int x, int y, int z) { return x+Side*(y+Side*z); }
        static constexpr float Height(int z) { return float(z*z)/16.0f; }

        // [remake] Spatially varying lapse rate, water vapour and lifting condensation level.
        // Skyrim provides weather classes but no radiosonde profiles. These are estimates.
        static Cell AirAt(float surfaceC, float humidity, float lapse, float height, float uplift)
        {
            const float temperature = std::max(-72.0f,surfaceC-lapse*std::min(height,11.0f));
            const float pressure = 1013.25f*std::pow(1.0f-0.0225577f*std::min(height,11.0f),5.25588f)
                * std::exp(-std::max(0.0f,height-11.0f)/6.342f);
            const float rh = std::clamp(humidity+uplift-0.018f*height,0.07f,1.0f);
            const float es = temperature < 0.0f ?
                6.112f*std::exp(22.46f*temperature/(272.62f+temperature)) :
                6.112f*std::exp(17.62f*temperature/(243.12f+temperature));
            const float vapour = rh*es;
            return {temperature,rh,0.622f*vapour/(pressure-vapour),pressure};
        }

        bool Update(const Forcing& f)
        {
            const int cx = static_cast<int>(std::round(f.eastKm/StepKm));
            const int cy = static_cast<int>(std::round(f.northKm/StepKm));
            const auto source = windMap.load();
            const bool reset = stamp < 0 || f.reset || f.world != world || f.seconds < stamp;
            // [remake] Smooth advection cadence: wind drifts continuously instead of
            // snapping twice per second.
            if (!reset && cx==centerX && cy==centerY && f.seconds-stamp < 0.08 && source==previousSource)
                return false;
            const float dt = reset ? 0.0f : std::min(float(f.seconds-stamp),2.0f);
            auto& dst = grid[Transport];
            if (scratch.empty()) scratch.resize(Count);
            mapped = false;
            for (int y=0;y<Side;++y) for (int x=0;x<Side;++x) {
                const float east = float(cx+x-Half)*StepKm;
                const float north = float(cy+y-Half)*StepKm;
                const float phase = float(std::fmod(f.gameDays,32.0))*0.19634954f;
                const float a1 = 0.53f*east + 0.27f*north + phase;
                const float a2 = 0.41f*north - 0.23f*east;
                const float s1 = std::sin(a1), c1 = std::cos(a1);
                const float s2 = std::sin(a2), c2 = std::cos(a2);
                const float wave = s1 * c2;
                const float dWaveDx = 0.53f*c1*c2 + 0.23f*s1*s2;
                const float dWaveDy = 0.27f*c1*c2 - 0.41f*s1*s2;
                const float warmth = 7.0f+11.5f*f.season+7.0f*f.heating-0.85f*std::clamp(north,-7.0f,9.0f)
                    +2.5f*wave-4.0f*f.coverage;
                const float temp = std::lerp(warmth,std::min(warmth,-1.0f+2.2f*f.wetSnow),f.snow);
                const float dTdx = 2.5f * dWaveDx * (1.0f - 0.6f * f.snow);
                const float dTdy = (2.5f * dWaveDy - (std::abs(north) < 9.0f ? 0.85f : 0.0f)) * (1.0f - 0.6f * f.snow);
                const float humidity = std::clamp(0.52f+0.40f*f.coverage+0.085f*wave+
                    0.075f*f.storm-0.045f*f.heating,0.26f,0.995f);
                const float gamma = std::log(humidity)+17.62f*temp/(243.12f+temp);
                const float dew = 243.12f*gamma/(17.62f-gamma);
                const float base = std::clamp(0.125f*(temp-dew),0.065f,1.9f);
                const float convection = std::clamp(0.23f+0.028f*temp+0.26f*f.heating+0.55f*f.thunder,0.0f,1.0f);
                const float thermalUp = std::clamp(0.45f*wave + 0.35f*f.heating + 0.60f*f.storm, -0.8f, 1.8f);
                for (int z=0;z<Levels;++z) {
                    const int i=Index(x,y,z);
                    const float h=Height(z);
                    const float shear = 1.0f+0.12f*std::min(h,10.0f);
                    // Ekman spiral at the surface + baroclinic thermal wind shear (g / (f * T) ~ 0.28 m/s per (K/km) per km).
                    const float ekman = 0.30f * std::exp(-h / 0.85f);
                    const float cs = std::cos(ekman), sn = std::sin(ekman);
                    const float baseE = f.wind.east*cs - f.wind.north*sn;
                    const float baseN = f.wind.east*sn + f.wind.north*cs;
                    const float thermalShear = 0.28f * std::min(h, 8.0f);
                    const float surfaceConverge = (h < 1.2f) ? (0.35f * (1.0f - h / 1.2f)) : (-0.18f * std::min((h - 1.2f) / 4.0f, 1.0f));
                    const float upperMix = (h < 1.0f) ? (0.18f * convection * (1.0f - h)) : 0.0f;
                    Vector v = {
                        baseE*shear - dTdy*thermalShear + dTdx*surfaceConverge + (-dTdy*0.8f)*upperMix,
                        baseN*shear + dTdx*thermalShear + dTdy*surfaceConverge + (dTdx*0.8f)*upperMix,
                        thermalUp * std::sin(std::min(h / 6.0f, 1.0f) * 3.14159265f)
                    };
                    Vector candidate{};
                    if (source && source->Sample({f.world,{east,north,h},f.gameDays,f.seconds},candidate)
                        && std::abs(candidate.east)<=200.0f && std::abs(candidate.north)<=200.0f
                        && std::abs(candidate.up)<=100.0f) {
                        v=candidate;
                        mapped=true;
                    }
                    const float lift = std::clamp(0.09f*wave*std::sin(h*1.6f)+0.025f*v.up,-0.18f,0.24f);
                    grid[Air][i]=AirAt(temp,humidity,5.6f+1.55f*convection,h,lift);
                    grid[Wind][i]={v.east,v.north,v.up,std::clamp(convection+0.035f*v.up,0.0f,1.0f)};
                    // [remake] Preserve the flow integral at overlapping world nodes when the window scrolls.
                    const int ox=x+cx-centerX, oy=y+cy-centerY;
                    Cell prev{};
                    if (!reset) {
                        prev=dst[Index(std::clamp(ox,0,Side-1),std::clamp(oy,0,Side-1),z)];
                    }
                    scratch[i]={prev.x+v.east*dt*0.001f,prev.y+v.north*dt*0.001f,
                        std::clamp(prev.z+v.up*dt*0.001f,-0.6f,0.6f),base};
                }
            }
            dst.swap(scratch);
            centerX=cx; centerY=cy; stamp=f.seconds; world=f.world; previousSource=source;
            return true;
        }
    private:
        std::vector<Cell> scratch;
        std::shared_ptr<const WindSource> previousSource;
    };
}
