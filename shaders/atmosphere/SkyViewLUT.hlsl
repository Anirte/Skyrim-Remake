#include "atmosphere/AtmosphereCommon.hlsli"
#include "old/include/Vulkan.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture2D<float4> Transmittance : register(t0);
Texture2D<float4> MultiScattering : register(t1);
SamplerState LinearClampSampler : register(s0);
VK_STORAGE_FORMAT("rgba16f") RWTexture2D<float4> Output : register(u0);

float3 LightSource(float3 p, float r, float3 dir, float2 phase, float3 scatR, float3 scatM)
{
    float2 msUV = saturate(float2(0.5+0.5*dot(p,dir)/r, (r-(kPlanetRadiusKm+0.01))/(kAtmosphereRadiusKm-kPlanetRadiusKm-0.02)));
    float3 ms = MultiScattering.SampleLevel(LinearClampSampler, msUV, 0).rgb;
    return AtmoDirectTransmission(Transmittance,LinearClampSampler,p,dir)*(scatR*phase.x+scatM*phase.y) + ms*(scatR+scatM);
}

float2 Phase(float cosTheta) { return float2(RayleighPhase(cosTheta),MiePhaseCornetteShanks(cosTheta)); }

// Use the spare alpha channel for a low-frequency incident light map.
// Three 192x18 strips store R/G/B. Average over a cone so cloud lighting
// follows the moving curtains without projecting a sharp duplicate onto them.
float AuroraChannel(uint2 pixel)
{
    if (pixel.y>=54 || Atmosphere.AuroraIntensity<=0 || Atmosphere.SunDirection.z>=-0.085) return 0;
    float azimuth=((pixel.x+0.5)/192.0-0.5)*2*kAtmoPI;
    float elevation=(pixel.y%18+0.5)*(0.5*kAtmoPI/18.0);
    float3 axis=float3(cos(azimuth),sin(azimuth),0);
    float3 direction=axis*cos(elevation)+float3(0,0,sin(elevation));
    if (direction.y < -0.6) return 0;
    float3 right=float3(-axis.y,axis.x,0);
    float3 up=cross(direction,right);
    float3 sum=0;
    [loop] for (int i=0;i<8;i++)
    {
        float angle=i*2.399963;
        float3 d=normalize(direction+0.135*sqrt(i+0.5)*(right*cos(angle)+up*sin(angle)));
        sum+=EvalAurora(d,Atmosphere,1.0);
    }
    return ToWorkingSpace(sum/8,Atmosphere.EnableACEScg)[pixel.y/18];
}

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(192,108))) return;
    if (Atmosphere.OpenSky == 0 && Atmosphere.PortalCount == 0 && Atmosphere.WindowSide == 0) { Output[id.xy] = float4(0,0,0,1); return; }
    float3 dir = SkyViewUVToDir((id.xy+0.5)/float2(192,108));
    float3 origin = float3(0,0,kPlanetRadiusKm+Atmosphere.CameraHeightKm);
    bool ground;
    float distance = AtmoDistance(origin,dir,ground);
    float2 solarPhase = Phase(dot(dir,Atmosphere.SunDirection));
    float2 masserPhase = Phase(dot(dir,Atmosphere.MasserDirection));
    float2 secundaPhase = Phase(dot(dir,Atmosphere.SecundaDirection));
    float3 T = 1.0, radiance = 0.0;
    for (uint i=0; i<32; ++i) {
        float a = i/32.0, b = (i+1)/32.0;
        float ds = distance*(b*b-a*a);
        float3 p = origin+dir*(0.5*distance*(a*a+b*b));
        float r = length(p);
        float3 scatR, scatM, ext;
        SampleMedium(r-kPlanetRadiusKm,Atmosphere.MieScale,scatR,scatM,ext);
        float3 source = LightSource(p,r,Atmosphere.SunDirection,solarPhase,scatR,scatM);
        if (Atmosphere.MasserIntensity > 0 && Atmosphere.MasserDirection.z > -0.05)
            source += Atmosphere.MasserColor*(0.018*Atmosphere.MasserIntensity)*LightSource(p,r,Atmosphere.MasserDirection,masserPhase,scatR,scatM); // [remake] visible lunar halo
        if (Atmosphere.SecundaIntensity > 0 && Atmosphere.SecundaDirection.z > -0.05)
            source += Atmosphere.SecundaColor*(0.018*Atmosphere.SecundaIntensity)*LightSource(p,r,Atmosphere.SecundaDirection,secundaPhase,scatR,scatM); // [remake] visible lunar halo
        float3 stepT = exp(-ext*ds);
        radiance += T*AtmoSegment(ext,ds,stepT)*source;
        T *= stepT;
    }
    // When the ray meets the ground, include its Lambertian solar bounce.
    if (ground) {
        float3 up = normalize(origin+dir*distance);
        radiance += T*kGroundAlbedo/kAtmoPI*saturate(dot(up,Atmosphere.SunDirection))*
            AtmoDirectTransmission(Transmittance,LinearClampSampler,up*(kPlanetRadiusKm+0.002),Atmosphere.SunDirection);
    }
    float3 airglow = float3(0.0005,0.0007,0.0010)*saturate(0.4+0.6*max(dir.z,0.0));
    airglow *= 1.0-smoothstep(-0.12,0.02,Atmosphere.SunDirection.z);
    Output[id.xy] = float4(ToWorkingSpace(radiance*Atmosphere.SunIlluminance+airglow,Atmosphere.EnableACEScg),AuroraChannel(id.xy));
}
