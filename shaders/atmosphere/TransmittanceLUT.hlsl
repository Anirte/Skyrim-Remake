#include "atmosphere/AtmosphereCommon.hlsli"
#include "old/include/Vulkan.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(256,64))) return;
    float r, mu;
    UvToTransmittanceParams((id.xy+0.5)/float2(256,64), r, mu);
    float3 p = float3(0,0,r);
    float3 ray = float3(sqrt(saturate(1.0-mu*mu)),0,mu);
    // At the top boundary an outward ray has zero optical depth.
    float ds = max(0.0, RaySphereIntersectNearest(p,ray,kAtmosphereRadiusKm))/40.0;
    float3 opticalDepth = 0;
    for (uint i=0; i<40; ++i) {
        float3 scatR, scatM, ext;
        SampleMedium(length(p+ray*((i+0.5)*ds))-kPlanetRadiusKm, Atmosphere.MieScale, scatR, scatM, ext);
        opticalDepth += ext*ds;
    }
    Output[id.xy] = float4(exp(-opticalDepth),1);
}
