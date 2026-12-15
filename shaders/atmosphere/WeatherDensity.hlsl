// [remake] Authored realm skies and the weather-dependent environment shared by PT rays.
#include "atmosphere/AtmosphereCommon.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
#include "weather/LocalWind.hlsli"
Texture2D<float4> ClearSky : register(t0);
Texture3D<float4> AirField : register(t1);
Texture3D<float4> WindField : register(t2);
Texture3D<float4> FlowField : register(t3);
// [remake] Shared periodic gradient and cellular volume. Alpha carries relief.
Texture3D<float4> WeatherVolume : register(t4);
SamplerState VolumeWrap : register(s2);
SamplerState FieldSampler : register(s1);
float2 WeatherRotate(float2 p, float angle)
{
    float s,c;
    sincos(angle,s,c);
    return float2(c*p.x-s*p.y,s*p.x+c*p.y);
}

// [remake] Shared with the primary ray integrator.
#include "atmosphere/CloudMedium.hlsli"

// [remake] A local cap forms where moist flow rises over a ridge. The
// terrain envelope is fixed in world space while eddies move through it.
float SummitHeight(float2 xy)
{
    return WeatherVolume.SampleLevel(FieldSampler,float3(0.5+xy/6.4,0.5),0).a;
}

float MountainDensity(float3 p)
{
        float ridge = SummitHeight(p.xy);
        if (ridge<0.285 || p.z>ridge+0.18 || p.z<ridge-0.18) return 0.0;
        float3 uvw = FieldUVW(p);
        float4 wind = WindField.SampleLevel(FieldSampler,uvw,0);
        float4 flow = FlowField.SampleLevel(FieldSampler,uvw,0);
        float rh = AirField.SampleLevel(FieldSampler,uvw,0).y;
        float2 axis = wind.xy*rsqrt(max(dot(wind.xy,wind.xy),0.001));
        float rise = ridge-SummitHeight(p.xy-0.09*axis);
        float lift = saturate(0.5+rise*8.0+wind.z*0.035);
        float wet = smoothstep(0.49,0.82,rh+lift*0.085);
        float3 q = p-CloudDriftRate*(flow.xyz+wind.xyz*(0.001*Atmosphere.FieldAge));
        float3 shape = WeatherVolume.SampleLevel(VolumeWrap,q*float3(1.6,1.6,2.1),0).rgb;
        float3 small = WeatherVolume.SampleLevel(VolumeWrap,q*4.6+shape*0.12,0).rgb;
        float center = 0.79*ridge+0.116+0.079*(shape.r-0.5);
        float width = 0.030+0.030*wet;
        float profile = 1.0-smoothstep(0.24,1.0,abs(p.z-center)/width);
        float cells = dot(shape,float3(0.44,0.35,0.21))+0.36*(small.g-0.5);
        float cloud = smoothstep(0.64-0.17*wet-0.065*lift,0.81-0.17*wet-0.065*lift,cells);
        // [remake] Leave the summit visible through fair-weather wisps.
        float extinction = lerp(4.5,15.0,smoothstep(0.33,0.88,Atmosphere.CloudCover));
        float sigma = extinction*wet*profile*cloud*smoothstep(0.315,0.56,ridge);
        return sigma;
}
// [remake] Pack all media as inverse-km extinction, independent of lighting.
RWTexture3D<float> DensityOutput : register(u0);
[numthreads(8,8,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    // [remake] Match the doubled cadence: 16 slabs refresh per frame, full cycle in 8 frames.
    uint level = id.z / (Atmosphere.RefreshAll ? 128u : 16u);
    uint z = Atmosphere.RefreshAll ? id.z%128u : (Atmosphere.WeatherFrame&7u)*16u+id.z%16u;
    float4 grid = Atmosphere.DensityGrid[level];
    float3 p = grid.xyz+(float3(id.xy,z)+0.5-float3(128,128,64))*grid.w;
    float density = 0.0;
    if (p.z>0.0 && p.z<13.5)
    {
        if (p.z>0.16) density = CloudMedium(p,WindField.SampleLevel(FieldSampler,FieldUVW(p),0),grid.w).x;
        if (Atmosphere.CloudType==0u && p.z<1.6)
        {
            if (Atmosphere.WeatherWorld==0x3cu && p.z>0.24 && p.z<0.79)
                density += MountainDensity(p);
            // [remake] Local saturation forms low mist. Fall streaks follow wind shear.
            float3 uvw = FieldUVW(p);
            float4 air = AirField.SampleLevel(FieldSampler,uvw,0);
            float4 flow = FlowField.SampleLevel(FieldSampler,uvw,0);
            float3 wind = WindField.SampleLevel(FieldSampler,uvw,0).xyz;
            float2 q = p.xy-CloudDriftRate*(flow.xy+wind.xy*(Atmosphere.FieldAge*0.001));
            float3 fluid=FluidUV(p);
            float4 water=FluidWater.SampleLevel(FieldSampler,fluid,0)*FluidWeight(fluid);
            density+=min(2.0,water.z*3)*exp(-p.z*5)+min(1.2,water.w*2);
            float humid = smoothstep(0.76,0.99,air.y);
            float dispersion=1;
            if (Atmosphere.WeatherEnabled && distance(p.xy,Atmosphere.WeatherOriginKm)<0.12 && p.z<0.7)
            {
                float3 pos=(p-float3(0,0,0.10))*70000;
                float3 flowLocal=LocalFlow(pos,WeatherRules(pos));
                dispersion-=0.32*smoothstep(2,15,length(flowLocal.xy))*
                    (1-smoothstep(0.04,0.12,distance(p.xy,Atmosphere.WeatherOriginKm)));
            }
            float bank = CloudNoise(float3(q*3.1,p.z*4.2))*dispersion;
            density += humid*1.6*bank*exp(-max(0.0,p.z-0.09)*7.5)*(1.0-smoothstep(0.5,0.7,p.z));
            if (Atmosphere.Storm>0.001)
            {
                float ice = 1.0-smoothstep(-1.5,1.5,air.x);
                float2 trail = q+wind.xy*(p.z*0.001)*lerp(90.0,220.0,ice);
                float fall = smoothstep(0.27,0.76,CloudNoise(float3(trail*1.8,8.5)));
                density += Atmosphere.Storm*fall*(0.28+0.48*ice)*(1.0-smoothstep(0.42,1.6,p.z));
            }
        }
    }
    DensityOutput[uint3(id.xy,z+128u*level)] = clamp(density,0.0,80.0);
}