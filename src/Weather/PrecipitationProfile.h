#pragma once
// [remake] Authored phase and density drive continuous local weather.
#include "Weather/LocalState.h"
#include "RE/B/BGSShaderParticleGeometryData.h"

namespace RemakeWeather
{
    struct Profile
    {
        float rate=0, cloud=0.32f, storm=0, clear=1, thunder=0, wind=1, wetSnow=0;
        const char* name="dry";
    };

    inline float Ramp(float a,float b,float value)
    {
        const float t=std::clamp((value-a)/(b-a),0.f,1.f);
        return t*t*(3-2*t);
    }

    inline Profile Evaluate(const RE::TESWeather* weather,float dayLight,float spring,float cold,float front,int request)
    {
        using Flag=RE::TESWeather::WeatherDataFlag;
        if (!weather) return {};
        const bool snow=weather->data.flags.any(Flag::kSnow);
        if (!snow && !weather->data.flags.any(Flag::kRainy)) {
            if (weather->data.flags.any(Flag::kCloudy)) return {0,0.74f,0,0.55f,0,1,0,"overcast"};
            return {};
        }
        // Skyrim's overcast rain uses -1 for no lightning. The storm record uses -10.
        const int frequency=static_cast<int>(weather->data.thunderLightningFrequency);
        const bool thunder=frequency!=0 && frequency!=-1;
        float density=snow ? 3.f : (thunder ? 2.f : 1.f);
        using Id=RE::BGSShaderParticleGeometryData::DataID;
        if (auto* sp=weather->precipitationData; sp && !REL::Module::IsVR() &&
            sp->GetRuntimeData().data.size()>static_cast<unsigned>(Id::kParticleDensity)) {
            float value=sp->GetSettingValue(Id::kParticleDensity).f;
            if (std::isfinite(value) && value>0) density=value;
        }
        if (snow) {
            float gale=Ramp(3,6,density)*Ramp(60,160,float(weather->data.windSpeed));
            float thaw=std::clamp(0.65f*spring+0.35f*(1-cold),0.f,1.f);
            float light=std::max(thaw,1-Ramp(1,3,density))*(1-gale);
            if (request>=6 && request<=8) {
                gale=request==8 ? 1.f : 0.f;
                light=request==6 ? 1.f : 0.f;
                thaw=light;
            }
            return {0.62f-0.39f*light+0.58f*gale,0.84f-0.21f*light+0.14f*gale,
                0.44f-0.35f*light+0.56f*gale,0.45f+0.25f*light-0.21f*gale,
                0,0.85f-0.37f*light+0.37f*gale,thaw*(1-gale),
                gale>0.5f ? "blizzard" : light>0.5f ? "light_snow" : "snow"};
        }
        float heavy=Ramp(1,2,density);
        float sun=dayLight*Ramp(0.68f,0.91f,front)*(1-heavy);
        float mist=(1-Ramp(0.14f,0.44f,front))*(1-heavy);
        float flash=thunder ? Ramp(0.08f,0.32f,front) : 0.f;
        if (request>=1 && request<=5) {
            heavy=(request==3 || request==4) ? 1.f : 0.f;
            mist=request==1 ? 1.f : 0.f;
            sun=request==5 ? dayLight : 0.f;
            flash=request==4 ? 1.f : 0.f;
        }
        return {0.53f+0.47f*heavy-0.31f*mist-0.19f*sun,
            0.83f+0.14f*heavy-0.08f*mist-0.39f*sun,
            0.38f+0.62f*heavy-0.26f*mist-0.37f*sun,
            0.47f-0.17f*heavy+0.10f*mist+0.47f*sun,
            flash,0.88f+0.12f*heavy-0.36f*mist-0.17f*sun,0,
            sun>0.5f ? "sunshower" : mist>0.5f ? "drizzle" :
            flash>0.5f ? "thunder" : heavy>0.5f ? "downpour" : "rain"};
    }
}
