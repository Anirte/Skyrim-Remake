#include "atmosphere/AtmosphereCommon.hlsli"
#include "old/include/Vulkan.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture2D<float4> SkyView : register(t0);
SamplerState SkyViewSampler : register(s0);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(128,128))) return;
    if (Atmosphere.OpenSky == 0) { Output[id.xy] = 0; return; }
    float2 disk = ((id.xy+0.5)/128.0)*2.0-1.0;
    float r2 = dot(disk,disk);
    float3 dir = r2 >= 1.0 ? float3(disk*rsqrt(max(r2,1e-30)),0) : float3(disk*sqrt(max(2.0-r2,0.0)),1.0-r2);
    Output[id.xy] = float4(SkyView.SampleLevel(SkyViewSampler,DirToSkyViewUV(dir),0).rgb,0);
}
