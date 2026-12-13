#include "atmosphere/CloudMotion.hlsli"
// [remake] Common extinction lookup for camera, incident light and environment.
Texture3D<float> DensityAtlas : register(t5);

float ReadLevel(float3 p, uint level, float3 velocity)
{
    float4 grid = Atmosphere.DensityGrid[level];
    float3 cell = (p-grid.xyz)/grid.w+float3(128,128,64);
    uint slab = min(15u,(uint)max(0.0,cell.z*0.125));
    float stamp = Atmosphere.SliceTimes[slab/4][slab%4];
    cell -= velocity*(0.001*CloudDriftRate*clamp(Atmosphere.Time-stamp,0.0,0.5)/grid.w);
    cell = clamp(cell,0.5,float3(255.5,255.5,127.5));
    cell.z += level*128;
    return DensityAtlas.SampleLevel(FieldSampler,cell/float3(256,256,512),0);
}

float ExtinctionWithWind(float3 p,float3 velocity)
{
    [unroll] for (uint level=0;level<4;level++)
    {
        float4 grid = Atmosphere.DensityGrid[level];
        float3 r = abs(p-grid.xyz)/(grid.w*float3(128,128,64));
        float edge = max(r.x,max(r.y,r.z));
        if (edge >= 1.0) continue;
        float density = ReadLevel(p,level,velocity);
        if (level==3) return density*(1.0-smoothstep(0.84,1.0,max(r.x,r.y)));
        if (edge<0.82) return density;
        return lerp(density,ReadLevel(p,min(3u,level+1),velocity),smoothstep(0.82,1.0,edge));
    }
    return 0.0;
}
float ExtinctionKm(float3 p)
{
    float3 uvw = float3(0.5+(p.xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1.0),
                       (4.0*sqrt(max(p.z,0.0))+0.5)/17.0);
    float3 velocity = WindField.SampleLevel(FieldSampler,saturate(uvw),0).xyz;
    return ExtinctionWithWind(p,velocity);
}
