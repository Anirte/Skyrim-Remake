#include "atmosphere/CloudMotion.hlsli"
#include "interop/AtmosphereData.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
#include "atmosphere/FluidGrid.hlsli"
Texture3D<float4> Water : register(t0);
Texture3D<float4> Air : register(t1);
Texture3D<float4> Wind : register(t2);
Texture3D<float4> Velocity : register(t3);
Texture3D<float4> Relief : register(t4);
Texture3D<float4> Transport : register(t5);
SamplerState ClampField : register(s1);
RWTexture3D<float4> NextWater : register(u0);
RWTexture3D<float4> NextVelocity : register(u1);

float Terrain(float2 xy)
{
    if (Atmosphere.WeatherWorld!=0x3cu || any(abs(xy)>3.2)) return 0;
    return Relief.SampleLevel(ClampField,float3(0.5+xy/6.4,0.5),0).a;
}

[numthreads(8,8,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float3 uv=(id+0.5)/float3(96,96,48);
    float3 p=(uv-float3(0.5,0.5,0))*FluidSpan+float3(Atmosphere.FieldCenterKm,0);
    float3 field=float3(0.5+(p.xy-Atmosphere.FieldCenterKm)/Atmosphere.FieldSpanKm,
                        (4*sqrt(p.z)+0.5)/17);
    float4 air=Air.SampleLevel(ClampField,field,0);
    float4 wind=Wind.SampleLevel(ClampField,field,0);
    float base=Transport.SampleLevel(ClampField,field,0).w;
    float dt=Atmosphere.FluidDt*CloudDriftRate;
    float exner=pow(max(air.w,100)/1000,0.286);
    // Potential temperature relative to 300 K. Water is in g/kg.
    float theta=(air.x+273.15)/exner-300;
    float wet=smoothstep(base-0.18,base+0.25,p.z)*(1-smoothstep(3,5.8,p.z));
    float forcing=wet*Atmosphere.CloudCover*(0.55+0.65*wind.w)+0.35*Atmosphere.Storm;
    float4 initial=float4(theta,air.z*1000+forcing,0,0);
    float4 state=initial;
    float3 v=wind.xyz;
#ifdef FIRST_SUBSTEP
    uv.xy+=Atmosphere.FluidShiftKm/FluidSpan.xy;
#endif
    if (!Atmosphere.FluidReset && all(uv>0) && all(uv<1))
    {
        float3 old=uv-Velocity.SampleLevel(ClampField,uv,0).xyz*(0.001*dt)/FluidSpan;
        v=lerp(Velocity.SampleLevel(ClampField,old,0).xyz,v,1-exp(-dt*0.25));
        state=Water.SampleLevel(ClampField,old,0);
        state.w=old.z+dt*0.007/FluidSpan.z>=1 ? 0 :
            Water.SampleLevel(ClampField,old+float3(0,0,dt*0.007/FluidSpan.z),0).w;
        state.xy=lerp(state.xy,initial.xy,1-exp(-dt*0.055));
    }
    // Warm rain saturation adjustment with latent heating and evaporation.
    float temp=clamp((state.x+300)*exner-273.15,-70,45);
    float es=6.112*exp(17.67*temp/(temp+243.5));
    float sat=622*es/max(1,air.w-es);
    float excess=state.y-sat;
    float cond=max(-state.z,excess/(1+2.49*sat*4302/((temp+243.5)*(temp+243.5))));
    float evap=min(state.w,max(0,-excess+cond)*(1-exp(-dt*0.1)));
    state.x+=2.49*(cond-evap)/exner;
    state.y+=evap-cond;
    state.z+=cond;
    // Kessler autoconversion and accretion, bounded by available liquid.
    float rain=min(state.z,dt*(0.001*max(state.z-0.5,0)+0.0022*state.z*pow(max(state.w,0),0.875)));
    state.z-=rain;
    state.w+=rain-evap;
    v.z+=dt*9.81*((state.x-theta)/(theta+300)-0.001*(state.z+state.w));
    float ridge=Terrain(p.xy);
    if (p.z<1.6 && Atmosphere.WeatherWorld==0x3cu)
    {
        float2 d=float2(0.15,0);
        float2 slope=float2(Terrain(p.xy+d.xy)-Terrain(p.xy-d.xy),
                            Terrain(p.xy+d.yx)-Terrain(p.xy-d.yx))/0.30;
        float climb=max(0,dot(v.xy,slope)-v.z)/(1+dot(slope,slope));
        v+=float3(-slope,1)*climb*(1-smoothstep(0,0.42,p.z-ridge));
    }
    if (p.z<ridge) { v=0; state= float4(theta,air.z*1000,0,0); }
    NextWater[id]=float4(clamp(state.x,-100,100),max(0,state.yzw));
    NextVelocity[id]=float4(clamp(v,-60,60),0);
}
