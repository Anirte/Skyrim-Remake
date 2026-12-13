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
#if CLOUD_VIEW
#include "atmosphere/CloudMedium.hlsli"
#endif

// [remake] Intersection with an altitude shell, using the stable quadratic root.
// [remake] Blend the two light volumes before the near grid ends. Never
// extrapolate a border texel beyond the cache into an unbounded sky.
Texture3D<float> CloudSun : register(t6);
float SunLevel(float3 relative,uint level)
{
    float3 cell=clamp(relative+float3(64,64,32),0.5,float3(127.5,127.5,63.5));
    cell.z+=64.0*level;
    return CloudSun.SampleLevel(FieldSampler,cell/128.0,0);
}

float DistantTau(float3 p)
{
    float4 g=Atmosphere.DensityGrid[2];
    float3 local=(p-g.xyz)/(2*g.w);
    float3 r=abs(local)/float3(64,64,32);
    float edge=max(r.x,max(r.y,r.z));
    if (edge<0.76) return SunLevel(local,0);
    g=Atmosphere.DensityGrid[3];
    float3 outer=(p-g.xyz)/(2*g.w);
    float tau=SunLevel(outer,1)*(1.0-smoothstep(58.0,64.0,max(abs(outer.x),abs(outer.y))));
    if (edge>=1.0) return tau;
    return lerp(SunLevel(local,0),tau,smoothstep(0.76,1.0,edge));
}

float ShellDistance(float cameraKm,float mu,float heightKm)
{
    const float d = heightKm-cameraKm;
    const float b = (kPlanetRadiusKm+cameraKm)*mu;
    const float c = d*(2.0*kPlanetRadiusKm+heightKm+cameraKm);
    const float root = sqrt(max(0.0,b*b+c));
    if (mu < 0.0 && d < 0.0) return -b-root;
    return c/max(b+root,1e-5);
}

float CloudHG(float mu,float g)
{
    const float d = max(1.0+g*g-2.0*g*mu,0.001);
    return (1.0-g*g)/(4.0*kAtmoPI*d*sqrt(d));
}

float4 WeatherRadiance(float3 dir,float3 sky,out float4 depths,out float4 foreground) // [remake]
{
    depths = float4(36.0,0.0,0.0,0.0);
    foreground = float4(0,0,0,1); // [remake]
    const float eye = Atmosphere.CameraHeightKm;
    if (dir.z < -0.02 && eye < 0.16) return float4(CLOUD_VIEW ? float3(0,0,0) : sky,1.0);
    const bool down = dir.z < 0.0;
    const float3 sun = Atmosphere.SunDirection;
    const float mu = clamp(dot(dir,sun),-1.0,1.0);
    const float daylight = smoothstep(-0.085,0.12,sun.z);
    const float phase = lerp(CloudHG(mu,0.75),CloudHG(mu,-0.23),0.24);
    const float3 solar = ToWorkingSpace(lerp(float3(1.0,0.39,0.14),float3(1.0,0.97,0.92),
        smoothstep(0.0,0.45,sun.z)),Atmosphere.EnableACEScg)*Atmosphere.SunIlluminance*daylight;
    const float3 zenith = ClearSky.SampleLevel(SkySampler,float2(0.5,0.995),0).rgb;
    const float3 ambient = 0.72*zenith+float3(0.0012,0.0016,0.0024) // [remake] keep shaded cloud away from dirty black
                        + 0.004*(Atmosphere.MasserIntensity+Atmosphere.SecundaIntensity);
    // [remake] Ground bounce responds to estimated snow cover.
    const float3 ground = Atmosphere.GroundReflectance*solar*saturate(sun.z)/kAtmoPI;
    float3 light = 0.0;
    float T = 1.0;
    float iceTau = 0.0;
    float2 localDepth = float2(36,0); // [remake] Exclude remote layers from the surface integral.
    // [remake] Non-overlapping ray intervals resolve nearby terrain and
    // progressively coarsen at distance. All consumers use the same density.
    float limit = down ? min(21.0,max(0.0,(eye-0.01)/max(0.0001,-dir.z))) :
                        min(21.0,ShellDistance(eye,dir.z,13.5));
    [loop] for (int band=0;band<4;band++)
    {
        float start = band==0?0.0:(band==1?0.25:(band==2?1.15:4.0));
        float end = min(limit,band==0?0.25:(band==1?1.15:(band==2?4.0:21.0)));
        if (end<=start || T<0.008) break;
        int count = band==0?20:(band==1?38:(band==2?64:112));
        if (!CLOUD_VIEW) count=band==2?21:(band==3?39:(count+1)/2); // [remake] Preserve sky capture cost.
        float ds = (end-start)/count;
        [loop] for (int i=0;i<count;++i)
        {
            float distanceKm = start+(i+0.5)*ds;
            const float2 xy = dir.xy*distanceKm;
            const float height = eye+dir.z*distanceKm+dot(xy,xy)/(2.0*kPlanetRadiusKm);
#if CLOUD_VIEW
            // [remake] Advance over analytic gaps on the original quadrature lattice.
            // Bound dz/ds including planet curvature. Towers can cross every gap.
            if (height>=5.9 && Atmosphere.CloudType==0u &&
                max(Atmosphere.Thunder,Atmosphere.Storm)<=0.0)
            {
                if (height>=10.8 && dir.z>=0.0) break;
                float gap=min(height-5.9,6.35-height);
                if (Atmosphere.CloudCover<=0.33) gap=max(gap,min(height-7.65,8.0-height));
                gap=max(gap,height-10.8);
                if (gap>0.0)
                {
                    i+=min(count-i-1,(int)floor(gap/(ds*(abs(dir.z)+0.004))));
                    continue;
                }
            }
#endif
            const float3 p = float3(Atmosphere.WeatherOriginKm+xy,height);
            // [remake] Evaluate the visible silhouette before voxel filtering.
            // Retain fog, precipitation and terrain caps in the boundary layer.
            float sigma;
#if CLOUD_VIEW
            float blend = smoothstep(0.79,1.08+0.52*Atmosphere.Storm,height);
            if (blend>0.0)
            {
                float fine = 1.0-smoothstep(3.2,9.0,distanceKm);
                sigma = CloudMedium(p,0.003*distanceKm,fine).x;
                if (blend<1.0) sigma=lerp(ExtinctionKm(p),sigma,blend);
            }
            else
#endif
                sigma = ExtinctionKm(p);
            if (sigma < 0.001) continue;
            const float dT = exp(-sigma*ds);
            if (T*dT < 0.985) depths.x = min(depths.x,distanceKm-0.5*ds);
            depths.y += T*(1.0-dT)*distanceKm;
            float sunTau = 0.0;
            if (daylight > 0.0)
            {
                // [remake] Reuse the resolved local density for the first 40 m.
                // Preserve fine shadow transitions where the atlas becomes coarse.
                float sigmaLocal=sigma;
                float middle=ExtinctionKm(p+sun*0.12);
#if CLOUD_VIEW
                if (height>0.82 && distanceKm<8.0)
                {
                    float weight=smoothstep(0.82,1.6,height)*(1.0-smoothstep(5.0,8.0,distanceKm));
                    float micro=CloudMedium(p+sun*0.02,0.003*distanceKm,1.0-smoothstep(3.2,9.0,distanceKm)).x;
                    sigmaLocal=lerp(sigmaLocal,micro,weight);
                }
#endif
                sunTau=0.04*sigmaLocal+0.16*middle+DistantTau(p);
            }
            // [remake] Two approximate multiple-scattering orders progressively
            // broaden the forward lobe and shorten the effective optical path.
            float direct = phase*exp(-sunTau);
            float indirect = 0.61*CloudHG(mu,0.36)*exp(-0.45*sunTau)
                           + 0.37*CloudHG(mu,0.14)*exp(-0.18*sunTau);
            float skyAccess = 0.44+0.36*exp(-0.2*sigma)+0.2*smoothstep(0.4,3.8,height);
            float3 source = solar*(direct+indirect)+ambient*skyAccess
                          + ground*0.24*exp(-0.23*height-0.12*sunTau);
            const float airT = exp(-distanceKm*(0.037+0.055*Atmosphere.Storm));
            light += T*(1.0-dT)*lerp(sky,source,airT);
            if ((Atmosphere.CloudType==0 || Atmosphere.CloudType==3) && height>7.12 && height<9.1)
                iceTau += T*min(0.17,sigma)*ds;
            T *= dT;
            if (distanceKm<=2.1) { foreground=float4(light,T); localDepth=depths.xy; }
            if (T < 0.008) break;
        }
    }
    // [remake] Approximate the narrow 22 degree ice-crystal scattering lobe.
    const float halo = (mu-0.92718)/0.0065;
    light += solar*0.13*iceTau*exp(-0.5*halo*halo);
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
    const float2 uv = (id.xy+0.5)/float2(width,height);
#if CLOUD_VIEW
    // [remake] Alternate checkerboard phases only with valid history.
    if (Atmosphere.HistoryValid>0 && ((id.x+id.y+Atmosphere.WeatherFrame)&1u)!=0u) return;
    // [remake] Trace the camera frustum rather than stretching an angular panorama.
    const float2 ndc = uv*float2(2,-2)+float2(-1,1);
    const float4 view = mul(CloudCamera.ProjInverse,float4(ndc,1,1));
    const float3 dir = normalize(mul((float3x3)CloudCamera.ViewInverse,view.xyz/view.w));
    const float3 sky = ClearSky.SampleLevel(SkySampler,DirToSkyViewUV(dir),0).rgb;
    float4 depths;
    float4 foreground;
    Output[id.xy] = WeatherRadiance(dir,sky,depths,foreground);
    FrontVolume[id.xy] = foreground; // [remake]
    DepthKm[id.xy] = depths;
#else
    const float3 dir = SkyViewUVToDir(uv);
    if (Atmosphere.Realm != 0u)
    {
        Output[id.xy] = float4(RealmRadiance(dir),1.0);
        return;
    }
    const float3 sky = ClearSky.SampleLevel(SkySampler,uv,0).rgb;
    float4 unusedDepth;
    float4 unusedFront;
    Output[id.xy] = WeatherRadiance(dir,sky,unusedDepth,unusedFront);
#endif
}
