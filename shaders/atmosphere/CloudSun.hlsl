// [remake] Optical depth from 200 m onward. Leave local shadows to the view.
// Every slice is updated together so changing sun angles never produce seams.
#include "interop/AtmosphereData.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture3D<float4> WindField : register(t2);
SamplerState FieldSampler : register(s1);
#include "atmosphere/DensityAtlas.hlsli"
RWTexture3D<float> SunOutput : register(u0);
[numthreads(8,8,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float4 grid=Atmosphere.DensityGrid[2+(id.z>>6)];
    float3 p=grid.xyz+(float3(id.xy,id.z&63u)+0.5-float3(64,64,32))*(2.0*grid.w);
    float3 sun=Atmosphere.SunDirection;
    float tau=0.0;
    if (sun.z > -0.085 && p.z<13.7)
    {
        tau=0.32*ExtinctionKm(p+sun*0.36)
           +0.62*ExtinctionKm(p+sun*0.83)
           +1.28*ExtinctionKm(p+sun*1.78);
    }
    SunOutput[id]=tau;
}
