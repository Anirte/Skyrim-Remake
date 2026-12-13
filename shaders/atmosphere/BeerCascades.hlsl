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
    float3 o = float3(Atmosphere.WeatherOriginKm+uv*(id.x<384?2.4:12.0),0.10);
    float tau=0.0;
    [loop] for (uint i=0;i<80;i++)
    {
        float a=i/80.0, b=(i+1)/80.0;
        float endKm=min(18.0,13.4/sun.z);
        float ds=endKm*(b*b-a*a);
        float3 p=o+sun*(endKm*0.5*(a*a+b*b));
        tau+=ExtinctionKm(p)*ds;
        if (tau>10.0) break;
    }
    BeerOutput[id.xy]=min(10.0,tau);
}