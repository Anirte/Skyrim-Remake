// [remake] Checkerboard reconstruction with wind-aware history validation.
#include "interop/AtmosphereData.hlsli"
#include "interop/CameraData.hlsli"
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
    bool missing = ((id.x+id.y+Atmosphere.WeatherFrame)&1u)!=0u;
    int2 bounds=int2(w,h)-1;
    float4 color=0, depth=0, nearVolume=0;
    float4 lower=1e8, upper=-1e8;
    float n=0;
    [unroll] for (int j=0;j<4;j++)
    {
        int2 delta = int2(j<2?1:-1,(j&1)?1:-1);
        if (missing) delta = j<2 ? int2(0,delta.y) : int2((j&1)?1:-1,0);
        int2 p=pixel+delta;
        if (any(p<0) || any(p>bounds)) continue;
        float4 c=Raw[p];
        lower=min(lower,c); upper=max(upper,c);
        color+=c; depth+=Moments[p]; nearVolume+=Front[p]; n+=1;
    }
    color/=n; depth/=n; nearVolume/=n;
    if (!missing)
    {
        color=Raw[pixel]; depth=Moments[pixel]; nearVolume=Front[pixel];
        lower=min(lower,color); upper=max(upper,color);
    }
    float2 uv=(pixel+0.5)/float2(w,h);
    float4 view=mul(Camera.ProjInverse,float4(uv*float2(2,-2)+float2(-1,1),1,1));
    float3 dir=normalize(mul((float3x3)Camera.ViewInverse,view.xyz/view.w));
    float3 ray=dir*depth.z;
    float3 location=float3(Atmosphere.WeatherOriginKm,Atmosphere.CameraHeightKm)+ray;
    float3 field=float3(0.5+(location.xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1.0),
                        (4*sqrt(max(location.z,0.0))+0.5)/17.0);
    float3 wind=Wind.SampleLevel(LinearClamp,saturate(field),0).xyz;
    float3 prev=Camera.Position-Camera.PositionPrev+ray*70000-wind*(70*Atmosphere.WeatherDt);
    float4 clip=mul(Camera.PrevViewProj,float4(prev,1));
    float2 oldUV=clip.xy/max(clip.w,1e-5)*float2(0.5,-0.5)+0.5;
    if (clip.w>0 && all(oldUV>0) && all(oldUV<1))
    {
        float4 prior=PreviousDepth.SampleLevel(LinearClamp,oldUV,0);
        float dz=abs(prior.z-length(prev)/70000)/max(0.12,depth.z);
        float valid=(1-smoothstep(0.04,0.19,dz))*(1-smoothstep(0.04,0.22,abs(prior.w-depth.w)));
        float4 old=History.SampleLevel(LinearClamp,oldUV,0);
        // [remake] Reject stale illumination even if opacity stays constant.
        float3 change=abs(old.rgb-color.rgb)/(0.003+max(old.rgb,color.rgb));
        float reactive=smoothstep(0.10,0.42,max(change.r,max(change.g,change.b)));
        float weight=lerp(missing?0.80:0.48,missing?0.28:0.08,reactive);
        color=lerp(color,clamp(old,lower,upper),valid*weight);
    }
    Output[pixel]=color;
    Depth[pixel]=depth;
    NearVolume[pixel]=nearVolume;
}