// Cache the shared sun path from 80 m onward. The view retains local extinction.
// Every slice is updated together so changing sun angles never produce seams.
#include "interop/AtmosphereData.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture3D<float4> WindField : register(t2);
SamplerState FieldSampler : register(s1);
#include "atmosphere/DensityAtlas.hlsli"
#ifdef LEGACY_CLOUD_SUN
RWTexture3D<float2> SunOutput : register(u0);
#else
RWTexture3D<float4> SunOutput : register(u0);
#endif
// Shared optical path. At night the solar channels are available for two
// independent lunar shadows and a broad northern light source.
float OpticalPath(float3 p,float3 direction)
{
    return 0.09*ExtinctionKm(p+direction*0.08)
          +0.16*ExtinctionKm(p+direction*0.16)
          +0.42*ExtinctionKm(p+direction*0.55)
          +1.15*ExtinctionKm(p+direction*1.45);
}

[numthreads(8,8,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float4 grid=Atmosphere.DensityGrid[2+(id.z>>6)];
    float3 p=grid.xyz+(float3(id.xy,id.z&63u)+0.5-float3(64,64,32))*(2.0*grid.w);
    float3 sun=Atmosphere.SunDirection;
    float tau=0.0;
    if (sun.z > -0.085 && p.z<13.7)
    {
        tau=OpticalPath(p,sun);
    }
    // [remake] Vertical ambient visibility keeps shaded decks equally smooth.
    // [remake] Softer attenuation prevents coal-black cloud undersides.
    float upTau=0.20*ExtinctionKm(p+float3(0,0,0.25))
               +0.45*ExtinctionKm(p+float3(0,0,0.85));
    float skyAccess=exp(-upTau*0.35);
    // Direction-independent transport. Direct phase stays on the camera ray.
    float ambient=lerp(0.56,1.0,skyAccess)*(0.78+0.22*smoothstep(0.4,3.8,p.z));
    float bounce=0.28*exp(-0.18*max(p.z,0)-0.05*tau);
    float multiple=0.58*exp(-0.42*tau)+0.3364*exp(-0.1764*tau);
#ifdef LEGACY_CLOUD_SUN
    SunOutput[id]=float2(tau,skyAccess);
#else
    if (sun.z<=-0.085)
    {
        float masser=0,secunda=0,north=0;
        if (Atmosphere.MasserIntensity>0 && Atmosphere.MasserDirection.z>0)
            masser=OpticalPath(p,Atmosphere.MasserDirection);
        if (Atmosphere.SecundaIntensity>0 && Atmosphere.SecundaDirection.z>0)
            secunda=OpticalPath(p,Atmosphere.SecundaDirection);
        if (Atmosphere.AuroraIntensity>0)
            north=OpticalPath(p,normalize(float3(0,1,0.52)));
        float night=smoothstep(0.085,0.17,-sun.z);
        float access=lerp(ambient,lerp(0.56,1.0,exp(-0.45*upTau)),night);
        SunOutput[id]=float4(masser,access,secunda,north);
    }
    else SunOutput[id]=float4(tau,ambient,bounce,multiple);
#endif
}
