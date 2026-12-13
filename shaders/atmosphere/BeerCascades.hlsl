// [remake] Two cascades in solar projection. Optical depth before exponentiation.
#include "interop/AtmosphereData.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture3D<float4> WindField : register(t2);
SamplerState FieldSampler : register(s1);
#include "atmosphere/DensityAtlas.hlsli"
RWTexture2D<float> BeerOutput : register(u0);
[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float3 sun = Atmosphere.SunDirection;
    if (sun.z<=0.01) { BeerOutput[id.xy]=0.0; return; }
    float2 uv = (float2(id.x%384,id.y)+0.5)/384.0-0.5;
    // [remake] Start above ground mist so the deck itself (1..4 km) casts terrain shadows.
    float3 o = float3(Atmosphere.WeatherOriginKm+uv*(id.x<384?2.4:12.0),0.45);
    const float spanKm = 6.8;
    float tau=0.0;
    [loop] for (uint i=0;i<64;i++)
    {
        // [remake] Gentle quadratic distribution keeps crisp edges on low cumulus decks.
        float a=i/64.0, b=(i+1)/64.0;
        float sa=lerp(a,a*a,0.45);
        float sb=lerp(b,b*b,0.45);
        float3 p=o+sun*(spanKm*0.5*(sa+sb));
        float ds=spanKm*(sb-sa);
        tau+=ExtinctionKm(p)*ds;
        if (tau>10.0) break;
    }
    BeerOutput[id.xy]=min(10.0,tau);
}