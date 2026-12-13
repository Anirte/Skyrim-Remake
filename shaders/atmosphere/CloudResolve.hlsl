#include "atmosphere/CloudMotion.hlsli"
// [remake] Checkerboard reconstruction with wind-aware history validation.
#include "interop/AtmosphereData.hlsli"
#include "interop/CameraData.hlsli"
#include "atmosphere/CloudBayer.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
ConstantBuffer<CameraData> Camera : register(b1);
Texture2D<float4> Raw : register(t0);
Texture2D<float4> Moments : register(t1);
Texture3D<float4> Wind : register(t2);
Texture2D<float4> Front : register(t3);
Texture2D<float4> History : register(t4);
Texture2D<float4> PreviousDepth : register(t5);
SamplerState LinearClamp : register(s1);
RWTexture2D<float4> Output : register(u0);
RWTexture2D<float4> Depth : register(u1);
RWTexture2D<float4> NearVolume : register(u2);

// [remake] Decorrelated luma/chroma space keeps variance clipping away from RGB fringes.
float3 RGBToYCoCg(float3 c)
{
    return float3(0.25f*c.r+0.5f*c.g+0.25f*c.b,
                  0.5f*c.r-0.5f*c.b,
                 -0.25f*c.r+0.5f*c.g-0.25f*c.b);
}

float3 YCoCgToRGB(float3 c)
{
    return float3(c.x+c.y-c.z,c.x+c.z,c.x-c.y-c.z);
}

[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    uint w,h;
    Output.GetDimensions(w,h);
    int2 pixel = int2(id.xy);
    if (any(id.xy>=uint2(w,h))) return;
    if (Atmosphere.HistoryValid==0)
    {
        Output[pixel]=Raw[pixel];
        Depth[pixel]=Moments[pixel];
        NearVolume[pixel]=Front[pixel];
        return;
    }
    // All reads stay on the freshly traced lattice, including viewport borders.
    int2 phase=int2(CloudPhase(Atmosphere.WeatherFrame));
    int2 last=(int2(w,h)-1-phase)/2;
    int2 center=(pixel-phase+1)/2;
    bool missing=any(pixel!=center*2+phase);
    float4 m1=0,m2=0,lo=1e10,hi=-1e10;
    float4 color=0,depth=0,nearVolume=0;
    float total=0;
    [unroll] for (int j=-1;j<=1;j++)
    [unroll] for (int i=-1;i<=1;i++)
    {
        int2 lattice=center+int2(i,j);
        int2 q=clamp(lattice,0,last)*2+phase;
        float4 sampleColor=Raw[q];
        float4 yc=float4(RGBToYCoCg(sampleColor.rgb),sampleColor.a);
        m1+=yc;
        m2+=yc*yc;
        lo=min(lo,yc);
        hi=max(hi,yc);
        float2 kernel=saturate(1-0.5*abs(float2(lattice*2+phase-pixel)));
        float weight=kernel.x*kernel.y;
        if (weight>0)
        {
            color+=weight*sampleColor;
            depth+=weight*Moments[q];
            nearVolume+=weight*Front[q];
            total+=weight;
        }
    }
    color/=total;
    depth/=total;
    nearVolume/=total;
    m1/=9;
    float4 sigma=sqrt(max(0,m2/9-m1*m1));
    float4 lower=max(lo,m1-1.6*sigma);
    float4 upper=min(hi,m1+1.6*sigma);
    float2 uv=(pixel+0.5)/float2(w,h);
    float4 view=mul(Camera.ProjInverse,float4(uv*float2(2,-2)+float2(-1,1),1,1));
    float3 dir=normalize(mul((float3x3)Camera.ViewInverse,view.xyz/view.w));
    float3 ray=dir*depth.z;
    float3 location=float3(Atmosphere.WeatherOriginKm,Atmosphere.CameraHeightKm)+ray;
    float3 field=float3(0.5+(location.xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1.0),
                        (4*sqrt(max(location.z,0.0))+0.5)/17.0);
    float3 wind=Wind.SampleLevel(LinearClamp,saturate(field),0).xyz;
    float3 prev=Camera.Position-Camera.PositionPrev+ray*70000-wind*(70*CloudDriftRate*Atmosphere.WeatherDt);
    float4 clip=mul(Camera.PrevViewProj,float4(prev,1));
    float2 oldUV=clip.xy/max(clip.w,1e-5)*float2(0.5,-0.5)+0.5;
    if (clip.w>0 && all(oldUV>0) && all(oldUV<1))
    {
        // Do not mix stale screen-space samples with current samples on
        // moving edges. Only an actually frozen view can retain an exact sample.
        float motion=length((oldUV-uv)*float2(w,h));
        if (Atmosphere.WeatherDt==0 && motion<0.02)
        {
            Output[pixel]=missing ? History[pixel] : color;
            Depth[pixel]=missing ? PreviousDepth[pixel] : depth;
            NearVolume[pixel]=nearVolume;
            return;
        }
        float4 prior=PreviousDepth.SampleLevel(LinearClamp,oldUV,0);
        float dz=abs(prior.z-length(prev)/70000)/max(0.12,depth.z);
        float valid=(1-smoothstep(0.04,0.19,dz))*(1-smoothstep(0.04,0.22,abs(prior.w-depth.w)));
        float4 old=History.SampleLevel(LinearClamp,oldUV,0);
        // [remake] React only to luma and opacity change so chroma noise does not pump.
        const float3 centerY=RGBToYCoCg(color.rgb);
        const float3 oldY=RGBToYCoCg(old.rgb);
        const float lumChange=abs(oldY.x-centerY.x)/(0.003f+max(abs(oldY.x),abs(centerY.x)));
        const float alphaChange=abs(old.a-color.a)/(0.02f+max(old.a,color.a));
        const float reactive=smoothstep(0.35f,0.85f,max(lumChange,alphaChange));
        // A depth jump between adjacent taps is common on narrow wisps.
        // Only a traced pixel can reject history with high confidence.
        float edge=smoothstep(0.025,0.25,hi.a-lo.a);
        // An empty neighbour is not evidence that a thin wisp has vanished.
        // Wait for this pixel's next Bayer phase at low screen velocities.
        float slow=1-smoothstep(0.10,1.5,motion);
        float confidence=missing ? lerp(0.84,1.0,valid) : lerp(valid,1,edge*0.35);
        float weight=confidence*(missing ? lerp(0.975,0.68,reactive) : lerp(0.58,0.12,reactive));
        if (missing) weight=lerp(weight,0.997,slow);
        float4 clipped=float4(YCoCgToRGB(clamp(oldY,lower.rgb,upper.rgb)),clamp(old.a,lower.a,upper.a));
        float clipStrength=missing ? (1-slow)*lerp(0.22,0.8,smoothstep(0.5,8,motion)) : 1;
        color=lerp(color,lerp(old,clipped,clipStrength),weight);
        depth.z=lerp(depth.z,prior.z,weight);
        depth.w=1-color.a;
    }
    Output[pixel]=max(color,0);
    Depth[pixel]=depth;
    NearVolume[pixel]=nearVolume;
}
