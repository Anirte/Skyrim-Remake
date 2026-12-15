// [remake] Authored realm skies and the weather-dependent environment shared by PT rays.
#include "atmosphere/AtmosphereCommon.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture2D<float4> ClearSky : register(t0);
Texture3D<float4> AirField : register(t1);
Texture3D<float4> WindField : register(t2);
Texture3D<float4> FlowField : register(t3);
// [remake] Shared periodic gradient and cellular volume. Alpha carries relief.
Texture3D<float4> WeatherVolume : register(t4);
SamplerState VolumeWrap : register(s2);
SamplerState SkySampler : register(s0);
SamplerState FieldSampler : register(s1);
// [remake] Camera and environment share the same world-space medium.
#ifndef CLOUD_VIEW
#define CLOUD_VIEW 0
#endif
#if CLOUD_VIEW
#include "interop/CameraData.hlsli"
#include "atmosphere/CloudBayer.hlsli"
ConstantBuffer<CameraData> CloudCamera : register(b1);
RWTexture2D<float4> DepthKm : register(u1);
RWTexture2D<float4> FrontVolume : register(u2); // [remake]
#else
Texture2D<float4> RealmMaps[] : register(t0,space4);
#endif
RWTexture2D<float4> Output : register(u0);

float2 WeatherRotate(float2 p, float angle)
{
    float s,c;
    sincos(angle,s,c);
    return float2(c*p.x-s*p.y,s*p.x+c*p.y);
}

#if !CLOUD_VIEW
float4 RealmTap(uint slot, float2 uv, float lod, float4 fallback)
{
    if (slot == 0xffffu) return fallback;
    return RealmMaps[NonUniformResourceIndex(slot)].SampleLevel(SkySampler,uv,lod);
}

float3 RealmRadiance(float3 dir)
{
    // [remake] The sky NIFs use different imagery. Project the eye on the zenith
    // and the panorama around the horizon, never pin either to the screen.
    const uint realm = Atmosphere.Realm;
    const float t = Atmosphere.Time;
    const float z = saturate(dir.z);
    const float r = sqrt(max(0.0,1.0-z));
    const float a = atan2(dir.y,dir.x)/(2.0*kAtmoPI);
    const float2 disk = dir.xy*rsqrt(1.0+z);
    const float2 swirlUV = 0.5+0.48*WeatherRotate(disk,2.4*r+0.018*t);
    const float2 eyeUV = 0.5+0.49*WeatherRotate(disk,-1.7*r-0.012*t);
    const float2 pano = float2(a+0.002*t,1.0-0.94*z);
    const float n = LunarNoise(swirlUV*11.0)*0.66+LunarNoise(eyeUV*39.0)*0.34;
    const float4 mist = RealmTap(Atmosphere.RealmSwirl,swirlUV,0.6,n.xxxx);
    const float ring = smoothstep(0.095,0.35,r)*(1.0-smoothstep(0.72,1.0,r));
    const float focus = exp2(-r*r*240.0)+0.13*exp2(-r*r*28.0);
    const float veil = smoothstep(0.01,0.48,z);
    float3 horizon, color;
    if (realm == 1u)
    {
        const float4 fog = RealmTap(Atmosphere.RealmNebula,pano+float2(0.044*mist.a,0),0.7,
            float4(0.15,0.32,0.8,0.65)*n);
        const float4 eye = RealmTap(Atmosphere.RealmEye,eyeUV,0.25,float4(1,0.34,0.14,0.6)*n);
        const float4 figures = RealmTap(Atmosphere.RealmFigures,
            float2(a+0.13,1.0-saturate((z-0.17)/0.67)),0.9,0.0);
        const float wisps = saturate(mist.a*1.6);
        color = float3(0.006,0.012,0.043) + (0.25+wisps)*fog.rgb*fog.rgb*fog.a*ring;
        color += 0.34*figures.rgb*figures.a*ring*smoothstep(0.17,0.29,z);
        color += float3(0.038,0.14,0.56)*ring*wisps*wisps;
        color += eye.rgb*(0.15+1.6*eye.a)*smoothstep(0.56,0.93,z);
        color += float3(1.0,0.83,1.45)*focus*3.2;
        horizon = float3(0.040,0.10,0.20);
    }
    else if (realm == 2u)
    {
        const float4 fog = RealmTap(Atmosphere.RealmNebula,pano+float2(mist.a*0.12,0),0.65,n.xxxx);
        const float4 eye = RealmTap(Atmosphere.RealmEye,eyeUV,0.4,float4(0.60,0.3,1,1)*n);
        color = float3(0.009,0.005,0.021)+float3(0.16,0.060,0.31)*fog.a*fog.b*(0.4+mist.a)*ring;
        color += float3(0.16,0.085,0.28)*mist.a*mist.a;
        color += (eye.rgb+eye.a*float3(0.24,0.10,0.46))*smoothstep(0.42,0.89,z);
        color += float3(0.46,0.33,1.0)*focus*0.45;
        horizon = float3(0.080,0.043,0.112);
    }
    else
    {
        const float4 iris = RealmTap(Atmosphere.RealmNebula,swirlUV,0.3,n.xxxx);
        const float4 trim = RealmTap(Atmosphere.RealmEye,float2(a*2.0-t*0.001,r),0.4,n.xxxx);
        const float filaments = (iris.a*0.85+trim.a*0.38)*(0.5+0.85*n);
        color = float3(0.011,0.020,0.002)+float3(0.26,0.37,0.045)*filaments*ring;
        color += float3(1.20,0.40,0.055)*filaments*filaments*smoothstep(0.4,0.8,z);
        color += float3(0.82,1.0,0.38)*focus*2.1;
        horizon = float3(0.18,0.32,0.012);
    }
    horizon = lerp(horizon,Atmosphere.WeatherTint,0.15);
    return ToWorkingSpace(lerp(horizon,color,veil),Atmosphere.EnableACEScg);
}

#endif

// [remake] Air fields use km and SI velocities. The nonlinear Z lattice resolves
// the boundary layer more finely than the tropopause.
#include "atmosphere/DensityAtlas.hlsli"
// [remake] Full-resolution procedural silhouettes inside the cloud view.
#if CLOUD_VIEW
#include "atmosphere/CloudMedium.hlsli"
#endif
// [remake] Conservative empty-space distances over the density clipmaps.
Texture3D<float> CloudSdf : register(t8);

float SampleCloudSdfKm(float3 p,out float4 localWind)
{
    float3 uvw = float3(0.5+(p.xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1.0),
                       (4.0*sqrt(max(p.z,0.0))+0.5)/17.0);
    localWind = WindField.SampleLevel(FieldSampler,saturate(uvw),0);
    [unroll] for (uint level=0;level<4;level++)
    {
        float4 grid = Atmosphere.DensityGrid[level];
        // [remake] Same clipmap selection as ExtinctionKm().
        float3 r = abs(p-grid.xyz)/(grid.w*float3(128,128,64));
        float edge = max(r.x,max(r.y,r.z));
        if (edge >= 1.0) continue;
        // [remake] The SDF is four times coarser than the atlas: 64x64x32 per level.
        float3 cell = (p-grid.xyz)/(4.0*grid.w)+float3(32,32,16);
        uint slab=min(15u,(uint)max(0.0,cell.z*0.5));
        float stamp=Atmosphere.SliceTimes[slab/4][slab%4];
        // [remake] Identical wind advection, expressed in coarse cells.
        cell -= localWind.xyz*(0.001*CloudDriftRate*clamp(Atmosphere.Time-stamp,0.0,0.5)/(4.0*grid.w));
        // [remake] Near a clipmap border the padded distance is not trustworthy:
        // report no empty space instead of skipping into the neighbouring level.
        float margin=max(0.0,1.0-edge)*32.0*grid.w;
        float2 xy = clamp(cell.xy,0.5,63.5);
        float z = clamp(cell.z,0.5,31.5)+32.0*level;
        return min(margin,max(CloudSdf.SampleLevel(FieldSampler,float3(xy,z)/float3(64,64,128),0),0.0));
    }
    // [remake] Outside every clipmap there is no distance field: never skip.
    return 0.0f;
}

// [remake] Intersection with an altitude shell, using the stable quadratic root.
// [remake] Blend the two light volumes before the near grid ends. Never
// extrapolate a border texel beyond the cache into an unbounded sky.
Texture3D<float4> CloudLightVolume : register(t6);
float4 SunLevel(float3 relative,uint level)
{
    float3 cell=clamp(relative+float3(64,64,32),0.5,float3(127.5,127.5,63.5));
    cell.z+=64.0*level;
    return CloudLightVolume.SampleLevel(FieldSampler,cell/128.0,0);
}

// [remake] Distant light volume: solar depth, ambient, ground bounce and multiple scattering.
float4 DistantLight(float3 p)
{
    float4 g=Atmosphere.DensityGrid[2];
    float3 local=(p-g.xyz)/(2*g.w);
    float3 r=abs(local)/float3(64,64,32);
    float edge=max(r.x,max(r.y,r.z));
    if (edge<0.76) return SunLevel(local,0);
    g=Atmosphere.DensityGrid[3];
    float3 outer=(p-g.xyz)/(2*g.w);
    float3 border=abs(outer)/float3(64,64,32);
    float4 clearLight=Atmosphere.SunDirection.z<=-0.085 ? float4(0,1,0,0) :
        float4(0,1,0.28*exp(-0.18*max(p.z,0)),0.9164);
    float4 vol=lerp(SunLevel(outer,1),clearLight,smoothstep(0.85,1,max(max(border.x,border.y),border.z)));
    if (edge>=1.0) return vol;
    return lerp(SunLevel(local,0),vol,smoothstep(0.76,1.0,edge));
}

// Beyond the detailed volume, integrate horizontal decks at fixed world
// heights. Their perspective is determined by the camera ray, not a dome.
void ExtendCloudDeck(float3 dir,float height,float opticalDepth,
    float3 sky,float3 source,inout float3 light,inout float T,inout float moment)
{
    float distanceKm=(height-Atmosphere.CameraHeightKm)/max(dir.z,1e-5);
    float fade=smoothstep(9,16,distanceKm)*(1-smoothstep(48,96,distanceKm));
    if (fade<=0 || opticalDepth<=0 || T<0.012) return;
    float2 xy=Atmosphere.WeatherOriginKm+dir.xy*distanceKm;
    float3 uvw=float3(saturate(0.5+(xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1)),
                      (4*sqrt(height)+0.5)/17);
    float2 drift=FlowField.SampleLevel(FieldSampler,uvw,0).xy+
        WindField.SampleLevel(FieldSampler,uvw,0).xy*(0.001*Atmosphere.FieldAge);
    float fair=FairDeckWeight(Atmosphere.Storm,Atmosphere.Thunder,Atmosphere.CloudCover);
    float2 q=CloudDeckCoordinates(WeatherRotate(xy-CloudDriftRate*drift,0.61),height,fair);
    float broad=saturate(0.5+1.6*(WeatherVolume.SampleLevel(VolumeWrap,float3(q*0.105,0.95),0).r-0.5));
    float3 noise=WeatherVolume.SampleLevel(VolumeWrap,float3(q*0.24,height*0.31),0).rgb;
    float cover=Atmosphere.CloudCover;
    float threshold=0.93-0.68*cover;
    float patch=smoothstep(threshold-0.055,threshold+0.125,broad);
    float shape=smoothstep(0.65-0.35*cover,0.89-0.35*cover,dot(noise,float3(0.48,0.34,0.18)));
    float density=lerp(patch,1,smoothstep(0.54,0.87,cover))*(0.12+0.88*shape);
    // Complement the near volume and fade with distance through the air.
    float air=exp(-distanceKm*(0.037+0.055*Atmosphere.Storm));
    float opacity=fade*(1-exp(-density*opticalDepth/max(dir.z,0.08)));
    float contribution=T*opacity;
    light+=contribution*lerp(sky,source*(1-0.25*density),air);
    moment+=contribution*distanceKm;
    T-=contribution;
}

float CloudHG(float mu,float g)
{
    const float d = max(1.0+g*g-2.0*g*mu,0.001);
    return (1.0-g*g)/(4.0*kAtmoPI*d*sqrt(d));
}



float3 AuroraIncident(float3 dir)
{
    if (Atmosphere.AuroraIntensity<=0 || dir.y < -0.61) return 0;
    float u=atan2(dir.y,dir.x)/(2*kAtmoPI)+0.5;
    float row=clamp(asin(saturate(dir.z))*(36/kAtmoPI),0.5,17.5);
    float3 glow=float3(
        ClearSky.SampleLevel(SkySampler,float2(u,row/108),0).a,
        ClearSky.SampleLevel(SkySampler,float2(u,(row+18)/108),0).a,
        ClearSky.SampleLevel(SkySampler,float2(u,(row+36)/108),0).a);
    return glow*smoothstep(-0.6,0.25,dir.y)*0.32;
}

float3 MoonScatter(float3 dir,float3 moon,float3 color,float intensity)
{
    float mu=clamp(dot(dir,moon),-1,1);
    float phase=0.70*CloudHG(mu,0.65)+0.30*CloudHG(mu,-0.23);
    return ToWorkingSpace(color,Atmosphere.EnableACEScg)*
        (0.12*intensity*smoothstep(0,0.12,moon.z)*(phase+0.035));
}

float4 WeatherRadiance(float3 dir,float3 sky,uint2 pixelCoord,out float4 depths,out float4 foreground) // [remake]
{
    depths = float4(36.0,0.0,0.0,0.0);
    foreground = float4(0,0,0,1); // [remake]
    const float eye = Atmosphere.CameraHeightKm;
    if (dir.z < -0.02 && eye < 0.16) return float4(CLOUD_VIEW ? float3(0,0,0) : sky,1.0);
    const bool down = dir.z < 0.0;
    const float3 sun = Atmosphere.SunDirection;
    const float mu = clamp(dot(dir,sun),-1.0,1.0);
    const float daylight = smoothstep(-0.085,0.12,sun.z);
    const float phase=lerp(max(CloudHG(mu,0.78),0.35*CloudHG(mu,0.94)),CloudHG(mu,-0.22),0.24);
    const float diffusePhase=lerp(CloudHG(mu,0.39),CloudHG(mu,-0.11),0.24);
    const float3 solar = ToWorkingSpace(lerp(float3(1.0,0.39,0.14),float3(1.0,0.97,0.92),
        smoothstep(0.0,0.45,sun.z)),Atmosphere.EnableACEScg)*Atmosphere.SunIlluminance*daylight;
    const float3 zenith = ClearSky.SampleLevel(SkySampler,float2(0.5,0.995),0).rgb;
    // [remake] Balanced zenith plus mid-sky ambient keeps shaded cloud bases silver-grey.
    const float3 midSky = ClearSky.SampleLevel(SkySampler,float2(0.5,0.72),0).rgb;
    const bool lunarVolume=sun.z<=-0.085;
    const float night=smoothstep(0.085,0.17,-sun.z);
    const float3 stellar=ToWorkingSpace(float3(0.00028,0.00042,0.00078),
        Atmosphere.EnableACEScg)*Atmosphere.StarIntensity;
    const float3 ambient=0.48*zenith+0.34*midSky+
        lerp(float3(0.0020,0.0024,0.0032),stellar,night);
    float3 masser=0,secunda=0,aurora=0;
    if (lunarVolume)
    {
        masser=night*MoonScatter(dir,Atmosphere.MasserDirection,Atmosphere.MasserColor,Atmosphere.MasserIntensity);
        // The host gives Secunda a minimum disc brightness, even at new moon.
        float phaseLimit=0.4*sqrt(saturate(0.5+0.5*cos(Atmosphere.SecundaPhase)));
        secunda=night*MoonScatter(dir,Atmosphere.SecundaDirection,Atmosphere.SecundaColor,
            min(phaseLimit,Atmosphere.SecundaIntensity));
        aurora=night*Atmosphere.StarIntensity*AuroraIncident(dir);
    }
    // [remake] Neutral ground bounce: green grass must not tint cloud undersides olive.
    const float gLuma = dot(Atmosphere.GroundReflectance,float3(0.333f,0.333f,0.333f));
    const float3 ground = lerp(gLuma.xxx,Atmosphere.GroundReflectance,0.35f)*solar*saturate(sun.z)/kAtmoPI;
    float3 light = 0.0;
    float T = 1.0;
    float iceTau = 0.0;
    float2 localDepth = float2(36,0); // [remake] Exclude remote layers from the surface integral.
    // [remake] Non-overlapping ray intervals resolve nearby terrain and
    // progressively coarsen at distance. All consumers use the same density.
    const float rangeKm=Atmosphere.CloudType==0 ? 16.0 : 21.0;
    const float limit = down ? min(rangeKm,max(0.0,(eye-0.01)/max(0.0001,-dir.z))) :
                        min(rangeKm,max(0.0,(13.5-eye)/max(dir.z,0.0001)));
    // [remake] Adaptive raymarch with empty-space skipping over the SDF clipmaps.
    // Anchor every sample to the same logarithmic distance lattice. A skip
    // removes whole intervals without shifting the remaining samples.
    const float step0=CLOUD_VIEW ? 0.009 : 0.045;
    const float growth=CLOUD_VIEW ? 0.0075 : 0.025;
    const float invLog=1.0/log2(1.0+growth);
    const int maxSteps=CLOUD_VIEW ? 144 : 56;
    float startKm=0;
    [loop] for (int i=0;i<maxSteps;++i)
    {
        if (startKm>=limit || T<0.012) break;
        float ds=min(limit-startKm,step0+growth*startKm);
        float distanceKm=startKm+0.5*ds;
        const float2 xy = dir.xy*distanceKm;
        const float height = eye+dir.z*distanceKm;
        const float3 p = float3(Atmosphere.WeatherOriginKm+xy,height);
        float4 localWind;
        float sdf=SampleCloudSdfKm(p,localWind);
        if (sdf>2.8*ds)
        {
            float count=floor(log2(1+growth*(0.68*sdf/ds))*invLog);
            startKm+=ds*(exp2(max(1,count)/invLog)-1)/growth;
            continue;
        }
        startKm+=ds;
        float sigma = 0;
#if CLOUD_VIEW
        if (p.z<1.05) sigma=ExtinctionWithWind(p,localWind.xyz);
#else
        sigma=ExtinctionWithWind(p,localWind.xyz);
#endif
#if CLOUD_VIEW
        // [remake] Full-resolution procedural silhouette above the boundary layer.
        // [remake] Blend 0.70..1.05 km so ground fog and precipitation stay seamless.
        if (p.z > 0.70f)
        {
            const float procedural = CloudMedium(p,localWind,0.00125f*distanceKm,
                1.0f-smoothstep(0.022,0.058,ds)).x;
            sigma = lerp(sigma,procedural,smoothstep(0.70f,1.05f,p.z));
        }
#endif
        // Avoid a hard cut if a long, optically thin path exhausts its budget.
        sigma*=1-smoothstep(0.82,1,float(i)/maxSteps);
        if (Atmosphere.CloudType==0) sigma*=1-smoothstep(9,16,distanceKm);
        if (sigma<0.001) continue;
        const float dT = exp(-sigma*ds);
        if (T*dT < 0.985) depths.x = min(depths.x,distanceKm-0.5*ds);
        depths.y += T*(1.0-dT)*distanceKm;
        float4 lighting=DistantLight(p);
        float localTau=0.035*sigma;
        float powder=lerp(1.0,1.0-exp(-sigma*0.45),saturate(1.0-mu)*0.55);
        float3 source;
        if (lunarVolume)
        {
            float3 visibility=exp(-float3(0.78,0.78,0.48)*(lighting.xzw+localTau));
            source=ambient*lighting.y+masser*visibility.x+secunda*visibility.y+aurora*visibility.z;
        }
        else
        {
            float scatter=phase*exp(-lighting.x-localTau)+lighting.w*diffusePhase*exp(-0.3*localTau);
            source=solar*scatter*powder+ambient*lighting.y+ground*lighting.z;
        }
        const float airT = exp(-distanceKm*(0.037+0.055*Atmosphere.Storm));
        light += T*(1.0-dT)*lerp(sky,source,airT);
        if ((Atmosphere.CloudType==0 || Atmosphere.CloudType==3) && height>7.12 && height<9.1)
            iceTau += T*min(0.17,sigma)*ds;
        T *= dT;
        if (distanceKm<=2.1) { foreground=float4(light,T); localDepth=depths.xy; }

    }
    if (Atmosphere.CloudType==0 && dir.z>0 && T>=0.012)
    {
        float3 deckLight=ambient+ground*0.20+solar*(phase*0.28+diffusePhase*0.55)
            +0.65*(masser+secunda+aurora);
        ExtendCloudDeck(dir,1.65,0.78,sky,deckLight,light,T,depths.y);
        ExtendCloudDeck(dir,3.8,0.34,sky,deckLight,light,T,depths.y);
        ExtendCloudDeck(dir,7.8,0.11,sky,deckLight,light,T,depths.y);
    }
    // [remake] Approximate the narrow 22 degree ice-crystal scattering lobe.
    const float halo = (mu-0.92718)/0.0065;
    light += solar*0.13*iceTau*exp(-0.5*halo*halo);
    // Broad intra-cloud flashes, shared by the sky and indirect lighting.
    if (Atmosphere.WeatherEnabled && Atmosphere.Thunder>0)
    {
        float cycle=Atmosphere.Time/18;
        float seed=frac(sin(floor(cycle)*73.7+17)*873.3);
        float age=18*(frac(cycle)-0.25-0.5*seed);
        float flash=smoothstep(-0.09,0,age)*exp(-max(0,age)*5);
        float3 axis=float3(cos(seed*6.283),sin(seed*6.283),0.42);
        float lobe=pow(saturate(dot(dir,normalize(axis))),8);
        light+=float3(0.28,0.36,0.52)*flash*lobe*(1-T)*Atmosphere.Thunder*Atmosphere.SurfaceRates.w;
    }
    // [remake] Keep separate distance moments for visible sky and terrain.
    depths.z = T<0.995 ? depths.y/max(1.0-T,1e-5) : 14.0;
    depths.w = 1.0-T;
    depths.xy = float2(localDepth.x,localDepth.y/max(1.0-foreground.a,1e-5));
    return float4(CLOUD_VIEW ? light : light+T*sky,T);
}

[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    uint width,height;
    Output.GetDimensions(width,height);
    if (any(id.xy>=uint2(width,height))) return;
#if CLOUD_VIEW
    uint2 pixel = Atmosphere.HistoryValid ? id.xy*2u+CloudPhase(Atmosphere.WeatherFrame) : id.xy;
    if (any(pixel>=uint2(width,height))) return;
    const float2 uv = (pixel+0.5f)/float2(width,height);
    // [remake] Trace the camera frustum rather than stretching an angular panorama.
    const float2 ndc = uv*float2(2,-2)+float2(-1,1);
    const float4 view = mul(CloudCamera.ProjInverse,float4(ndc,1,1));
    const float3 dir = normalize(mul((float3x3)CloudCamera.ViewInverse,view.xyz/view.w));
    const float3 sky = ClearSky.SampleLevel(SkySampler,DirToSkyViewUV(dir),0).rgb;
    float4 depths;
    float4 foreground;
    const float4 color = WeatherRadiance(dir,sky,pixel,depths,foreground); // [remake]
    Output[pixel] = color;
    FrontVolume[pixel] = foreground;
    DepthKm[pixel] = depths;
#else
    const float2 uv = (id.xy+0.5)/float2(width,height);
    const float3 dir = SkyViewUVToDir(uv);
    if (Atmosphere.Realm != 0u)
    {
        Output[id.xy] = float4(RealmRadiance(dir),1.0);
        return;
    }
    const float3 sky = ClearSky.SampleLevel(SkySampler,uv,0).rgb;
    float4 unusedDepth;
    float4 unusedFront;
    Output[id.xy] = WeatherRadiance(dir,sky,id.xy,unusedDepth,unusedFront); // [remake]
#endif
}
