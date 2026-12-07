#include "atmosphere/AtmosphereCommon.hlsli"
#include "old/include/Vulkan.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture2D<float4> Transmittance : register(t0);
SamplerState LinearClampSampler : register(s0);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(32,32))) return;
    float2 uv = (id.xy+0.5)/32.0;
    float mu = uv.x*2.0-1.0;
    float3 sun = float3(sqrt(saturate(1.0-mu*mu)),0,mu);
    float3 origin = float3(0,0,lerp(kPlanetRadiusKm+0.01,kAtmosphereRadiusKm-0.01,uv.y));
    float3 radiance = 0, feedback = 0;
    for (uint i=0; i<64; ++i) {
        float z = 1.0-2.0*(i+0.5)/64.0;
        float phi = i*2.39996323;
        float s = sqrt(saturate(1.0-z*z));
        float3 ray = float3(s*cos(phi),s*sin(phi),z);
        bool ground;
        float distance = AtmoDistance(origin,ray,ground);
        float3 T = 1;
        for (uint j=0; j<20; ++j) {
            float a = j/20.0, b = (j+1)/20.0;
            float ds = distance*(b*b-a*a);
            float3 p = origin + ray*(0.5*distance*(a*a+b*b));
            float3 scatR, scatM, ext;
            SampleMedium(length(p)-kPlanetRadiusKm, Atmosphere.MieScale, scatR, scatM, ext);
            float3 stepT = exp(-ext*ds);
            float3 scattering = scatR+scatM;
            float3 weight = T*AtmoSegment(ext,ds,stepT)*scattering;
            radiance += weight*AtmoDirectTransmission(Transmittance,LinearClampSampler,p,sun)/(4.0*kAtmoPI);
            feedback += weight;
            T *= stepT;
        }
        if (ground) {
            float3 up = normalize(origin+ray*distance);
            float3 p = up*(kPlanetRadiusKm+0.002);
            radiance += T*kGroundAlbedo/kAtmoPI*saturate(dot(up,sun))*AtmoDirectTransmission(Transmittance,LinearClampSampler,p,sun);
        }
    }
    Output[id.xy] = float4((radiance/64.0)/max(1.0-feedback/64.0,1e-4),1);
}
