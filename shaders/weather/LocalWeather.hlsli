#include "weather/LocalWind.hlsli"
RWStructuredBuffer<float4> WeatherCells : register(u18);
RWStructuredBuffer<uint> WeatherPixels : register(u19);

uint WeatherHash(uint v)
{
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    return v ^ (v >> 16);
}
uint WeatherSeed(int2 c)
{
    return WeatherHash(WeatherHash(uint(c.x)) ^ uint(c.y)*123457u ^ Atmosphere.WeatherWorld);
}
uint WeatherSlot(int2 c) { return (uint(c.x)&127u)+128u*(uint(c.y)&127u); }
float WeatherKey(uint seed) { return float(1u+(seed&0x7fffffu)); }
float WeatherRandom(uint seed) { return float(WeatherHash(seed)>>8)*0.000000059604644775390625; }
float WeatherFade(float3 p)
{
    return 1-smoothstep(1400,2100,length(p.xy-Camera.Position.xy));
}

#if defined(WEATHER_PASS)
// [remake] Pack depth (13 bits), coverage (6) and square-root RGB (4/5/4).
// The nearest covered sample wins. Equal-depth ties prefer higher coverage.
uint WeatherColor(float3 radiance)
{
    uint3 c=uint3(round(sqrt(saturate(radiance*0.5))*float3(15,31,15)));
    return (c.r<<9)|(c.g<<4)|c.b;
}

void WeatherPixel(int2 pixel,uint key,float opacity)
{
    if (any(pixel<0) || any(pixel>=int2(Camera.RenderSize))) return;
    uint alpha=uint(round(saturate(opacity)*63));
    if (alpha>0)
        InterlockedMax(WeatherPixels[uint(pixel.y)*uint(Camera.RenderSize.x)+uint(pixel.x)],key|(alpha<<13));
}

float3 ParticleLight(float3 p,float3 viewDir,bool ice)
{
    float day=saturate(Atmosphere.SunDirection.z*2+0.15);
    float3 moon=Atmosphere.MasserColor*Atmosphere.MasserIntensity*saturate(Atmosphere.MasserDirection.z*3)
               +Atmosphere.SecundaColor*Atmosphere.SecundaIntensity*saturate(Atmosphere.SecundaDirection.z*3);
    float3 ambient=float3(0.032,0.043,0.061)*(1+0.25*Atmosphere.StarIntensity)
        +float3(0.012,0.055,0.035)*Atmosphere.AuroraIntensity+0.08*moon;
    float3 sky=lerp(ambient,float3(0.34,0.39,0.47),day);
    float3 strongest=0,axis=0;
    float power=0,reach=0;
    // Use the same light list, falloff, cones and working space as the surfaces.
    Rng rng=MakeRng(uint2(1,1),0u);
    // [remake] Hard upper bound: a corrupt light count can never spin this loop.
    const uint lampCount=min(Raytracing.NumLights,1024u);
    [loop] for (uint j=0;j<lampCount;++j)
    {
        Light lamp=Lights[j];
        if (!(lamp.Flags&LightFlags::Active) || (lamp.Flags&(LightFlags::Remote|LightFlags::SkyPortal))) continue;
        float3 v=lamp.Position-p;
        if (dot(v,v)>=float(lamp.Radius)*float(lamp.Radius)) continue;
        float3 L;
        float d;
        float3 energy=LocalLightIrradiance(lamp,p,v,rng,L,d);
        float score=dot(energy,float3(0.27,0.67,0.06));
        if (score>power)
        {
            power=score;
            reach=d;
            axis=L;
            strongest=energy;
        }
    }
    if (power>0.001 && reach>1)
    {
        float visibility=TraceShadow(p,axis,reach-1);
        float scatter=ice ? 0.32 : 0.26+0.7*pow(saturate(dot(viewDir,axis)),4);
        sky+=visibility*scatter*strongest/(1+0.25*power);
    }
    // Forward scattering brightens only the cone around a backlight.
    float back=pow(saturate(dot(viewDir,Atmosphere.SunDirection)),12)*day;
    return sky*(ice ? 1.12 : 0.82+0.38*back);
}

float2 WeatherScreen(float4 clip)
{
    return (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*Camera.RenderSize;
}

// Rasterize in the major axis so a long near-field streak has no gaps.
void WeatherStreak(float2 center,float2 tail,float radius,uint key,float opacity,float seed)
{
    if (any(!isfinite(center)) || any(!isfinite(tail)) || !isfinite(radius) || !(radius>0.0) || !isfinite(opacity))
        return;
    bool flip=abs(tail.y)>abs(tail.x);
    float2 v=flip ? tail.yx : tail;
    float2 origin=flip ? center.yx : center;
    float inv=rcp(max(dot(v,v),0.01));
    float2 glints=0.16+0.68*frac(seed*float2(7.23,17.41));
    float invRadius=rcp(radius);
    // [remake] Clamp the raster bounds to the screen: an out-of-range span can never
    // turn into a multi-second loop (WeatherPixel rejects off-screen pixels anyway).
    const int screenW=max(int(Camera.RenderSize.x),1);
    int first=max(int(floor(origin.x+min(0,v.x)-radius)),0);
    int last=min(int(ceil(origin.x+max(0,v.x)+radius)),screenW-1);
    [loop] for (int x=first;x<=last;++x)
    {
        float t=saturate((x+0.5-origin.x)*v.x/max(v.x*v.x,0.01));
        // Oscillating drops give several blurred highlights along one exposure.
        float2 offset=(t-glints)*float2(10,17);
        float2 shine=exp2(-offset*offset);
        float profile=(0.45+0.29*t+dot(shine,float2(0.6,0.42)))*
            smoothstep(0,0.19,t)*(1-smoothstep(0.68,1,t));
        int y0=int(floor(origin.y+v.y*t));
        [loop] for (int y=y0-3;y<=y0+3;++y)
        {
            float2 q=float2(x,y)+0.5-origin;
            float u=saturate(dot(q,v)*inv);
            float2 d=(q-v*u)*invRadius;
            float weight=exp2(-1.6*dot(d,d));
            WeatherPixel(flip ? int2(y,x) : int2(x,y),key,opacity*weight*profile);
        }
    }
}

void WeatherDrop(float3 p,float3 velocity,bool ice,float opacity,float size,float spin,float seed)
{
    if (any(!isfinite(p)) || any(!isfinite(velocity)) || !isfinite(opacity) || !isfinite(size) || !isfinite(spin))
        return;
    float3 delta=p-Camera.Position.xyz;
    float dist=length(delta);
    float4 clip=mul(Camera.ViewProj,float4(delta,1));
    if (clip.w<=0 || dist<38 || dist>6000 || any(abs(clip.xy)>clip.w*1.08)) return;
    opacity*=smoothstep(38,120,dist)*(1-smoothstep(1650,2550,dist));
    if (opacity<0.015) return;
    float2 center=WeatherScreen(clip);
    float scale=float(Camera.RenderSize.y)/1440;
    uint key=((8191u-uint(round(dist)))<<19)|WeatherColor(ParticleLight(p,delta/dist,ice));
    if (!ice)
    {
        // Integrate over a short shutter interval in world space.
        float4 prev=mul(Camera.ViewProj,float4(delta-velocity*(70.0/52.0),1));
        if (prev.w<=0) return;
        float2 tail=WeatherScreen(prev)-center;
        float span=length(tail);
        tail*=min(1.0,68*scale/max(0.001,span));
        float blur=1-smoothstep(100,385,dist);
        float radius=clamp(scale*(0.58+0.28*size+1.18*blur),0.57,2.1);
        // Keep subpixel drops translucent and spread energy over defocused streaks.
        float strength=(0.11+0.21*size)*lerp(0.66,1.0,seed)/(1+1.7*blur);
        WeatherStreak(center,tail,radius,key,opacity*strength,seed);
        return;
    }
    // Compact grains and irregular aggregates tumble at different rates.
    float cluster=smoothstep(0.35,0.90,size);
    float blur=1-smoothstep(90,420,dist);
    float radius=clamp(scale*(0.72+(0.25+size*size)*1060/dist+1.8*blur),0.85,7);
    float2 trail=WeatherScreen(mul(Camera.ViewProj,float4(delta-velocity*0.75,1)))-center;
    trail*=min(1,0.64*radius/max(length(trail),0.001));
    float sn,cs;
    sincos(spin,sn,cs);
    float squash=lerp(0.76,0.38,cluster)+lerp(0.18,0.57,cluster)*abs(cos(spin*1.41));
    float scatter=opacity*(0.34+0.45*size)*(0.76+0.24*squash)/(1+1.8*blur);
    int extent=clamp(int(ceil(radius*1.35+0.5)),0,16);
    [loop] for(int y=-extent;y<=extent;++y)
    [loop] for(int x=-extent;x<=extent;++x)
    {
        int2 px=int2(floor(center))+int2(x,y);
        float2 q=float2(px)+0.5-center;
        q-=trail*clamp(dot(q,trail)/max(dot(trail,trail),0.01),-0.5,0.5);
        float2 local=float2(cs*q.x+sn*q.y,(cs*q.y-sn*q.x)/squash)/radius;
        float core=dot(local,local);
        float2 lobe=local-float2(0.48,0.32);
        float2 other=local+float2(0.42,0.23);
        float fringe=min(dot(lobe,lobe),dot(other,other));
        float d=lerp(core,min(core,fringe*2.7),cluster*(1-blur));
        WeatherPixel(px,key,scatter*exp2(-2.75*d));
    }
}

void WeatherPoint(float3 p,uint kind,float opacity)
{
    float3 delta=p-Camera.Position.xyz;
    float dist=length(delta);
    float4 clip=mul(Camera.ViewProj,float4(delta,1));
    if (clip.w<=0 || dist<30 || dist>6000 || any(abs(clip.xy)>=clip.w)) return;
    float3 tint=kind==1 ? float3(0.58,0.68,0.8) : kind==3 ? float3(0.64,0.48,0.33) :
        kind==4 ? float3(0.04,0.03,0.02) : float3(0.4,0.18,0.05);
    float3 color=kind==6 ? float3(1,0.21,0.03) : tint*ParticleLight(p,delta/dist,false);
    uint key=((8191u-uint(round(dist)))<<19)|WeatherColor(color);
    WeatherPixel(int2(WeatherScreen(clip)),key,opacity*smoothstep(30,100,dist));
}

void UpdateWeather(uint2 id)
{
    if (all(id==uint2(64,64))) WeatherCells[16384]=float4(0,0,0,-1);
    if (!Atmosphere.WeatherEnabled || Camera.IsUnderwater) return;
    int2 cell=int2(floor(Camera.Position.xy/35))+int2(id)-64;
    uint seed=WeatherSeed(cell), slot=WeatherSlot(cell);
    bool exportWind=all((uint2(cell)&1u)==0);
    uint windSlot=16385+((uint(cell.x)>>1)&63u)+64*((uint(cell.y)>>1)&63u);
    if (exportWind)
    {
        WeatherCells[windSlot]=float4(0,0,0,-1e9);
        WeatherCells[windSlot+4096]=float4(0,0,0,-1e9);
    }
    float2 xy=(float2(cell)+0.5)*35;
    float3 start=float3(xy,Camera.Position.z+3500);
    gRemoteSide=false;
    Rng rng=MakeRng(uint2(cell),0u);
    TraceResult hit=TraceSegment(start,float3(0,0,-1),0.1,7000,rng,0,false);
    if (!hit.hit) { WeatherCells[slot]=0; return; }
    Surface s=DecodeSurface(hit.info,0.5,false);
    float3 p=s.Position;
    float4 rules=WeatherRules(p);
    // Sample the lower floor separately. Wetness and precipitation stay on the upper surface.
    float3 floorPos=p;
    bool lower=false;
    if (p.z>Camera.Position.z && distance(xy,Camera.Position.xy)<1050)
    {
        TraceResult floorHit=TraceSegment(float3(xy,Camera.Position.z),float3(0,0,-1),1,560,rng,1,false);
        if (floorHit.hit)
        {
            floorPos=float3(xy,Camera.Position.z-floorHit.info.hitT);
            lower=true;
        }
    }
    float3 airPos=floorPos+float3(0,0,70);
    float factor,roofMeters;
    float3 floorWind=ShelteredFlow(airPos,WeatherRules(airPos),rng,factor,roofMeters);
    if (all(id==uint2(64,64)))
    {
        float gain,ceiling;
        float3 eye=Camera.Position.xyz;
        float4 zone=WeatherRules(eye);
        float3 actual=ShelteredFlow(eye,zone,rng,gain,ceiling);
        WeatherCells[16384]=float4(length(LocalFlow(eye,float4(1,1,1,0)).xy),
            length(actual.xy),gain,ceiling);
    }
    float3 wind=floorWind;
    if (lower)
        wind=ShelteredFlow(p+float3(0,0,70),rules,rng,factor,roofMeters);
    if (exportWind)
    {
        WeatherCells[windSlot]=float4(floorWind,airPos.z);
        WeatherCells[windSlot+4096]=float4(wind,p.z+70);
    }
    float speed=length(wind.xy);
    float exposure=saturate(abs(s.FaceNormal.z));
    float rain=saturate(Atmosphere.Rain*Atmosphere.SpawnRates.x*rules.y);
    float snow=saturate(Atmosphere.Snow*Atmosphere.SpawnRates.y*rules.y);
    float4 prev=WeatherCells[slot];
    float2 amount=(prev.w==WeatherKey(seed) && abs(prev.z-p.z)<21) ? prev.xy : 0;
    float dt=Atmosphere.WeatherDt;
    float heat=max(0,Atmosphere.LocalTemperature+rules.w*35);
    float thaw=smoothstep(-1.6,1.4,Atmosphere.LocalTemperature);
    float melt=min(amount.y,dt*(heat*0.0015+rain*0.025+snow*thaw*0.013));
    float drying=(0.003+0.0006*speed+0.001*heat+0.015*saturate(Atmosphere.WeatherHeat))
        *(1-0.8*saturate(Atmosphere.LocalHumidity));
    float sticking=1-0.8*thaw;
    amount.y=saturate(amount.y+dt*snow*exposure*0.047*sticking-melt);
    amount.x=saturate(amount.x+melt+dt*((rain*0.12+snow*(1-sticking)*0.043)*exposure-drying));
    WeatherCells[slot]=float4(amount,p.z,WeatherKey(seed));

    float fade=WeatherFade(p);
    if (fade<=0) return;
    float time=Atmosphere.Time;
    float r=WeatherRandom(seed+1);
    // Stratified trajectories per half-metre column. The hash is stable as the camera moves.
    float precipitation=rain+snow;
    if (precipitation>0.001)
    {
        float intensity=Atmosphere.Rain*Atmosphere.SpawnRates.x+Atmosphere.Snow*Atmosphere.SpawnRates.y;
        float count=lerp(2.5,lerp(4.4,7.8,snow),Atmosphere.Storm)*min(intensity,2.0);
        count*=lerp(1,0.42,smoothstep(700,1900,length(p.xy-Camera.Position.xy)));
        [loop] for (uint k=0;k<min(12u,uint(ceil(count)));++k)
        {
            uint key=WeatherHash(seed+k*7919u);
            bool ice=WeatherRandom(key+1)*precipitation<snow;
            float shape=WeatherRandom(key+7);
            float sampleSize=WeatherRandom(key+2);
            // Warm flakes aggregate. Fine drizzle has less inertia than heavy rain.
            float heavy=smoothstep(0.10,0.89,Atmosphere.Storm);
            float size=ice ? saturate(sampleSize+0.19*thaw-0.13*heavy) :
                sampleSize*sampleSize*lerp(0.39,1.0,heavy);
            // Air density correction (Gunn-Kinzer / Beard): Vt ~ (rho0 / rho_air)^0.45.
            float rhoRatio=(288.15/max(200.0,Atmosphere.LocalTemperature+273.15))*exp(Atmosphere.CameraHeightKm/8.4);
            float densityBoost=pow(clamp(rhoRatio,0.7,1.6),0.45);
            float fall=ice ? (0.65+0.47*shape+0.27*sampleSize+0.28*thaw)*pow(densityBoost,0.35) :
                (4.6+4.8*sampleSize)*densityBoost;
            // Keep a fixed mean trajectory. Multiplying a time-varying gust by the
            // entire flight duration makes the top of a snow column snap sideways.
            float gustPhase=dot(p.xy,float2(0.0012,0.0007))-time*0.81;
            float2 driftMean=wind.xy/(1+0.18*sin(gustPhase));
            float2 lateral=driftMean*(ice ? 0.14+0.055*size : 0.11-0.036*size);
            float height=ice ? 8.0 : 12.0;
            // Only immutable parameters enter the phase clock. Profile changes cannot teleport drops.
            float phase=frac(WeatherRandom(key+3)-time*fall/height);
            // Integrate the shared gust over the remaining flight, ending exactly at p.
            float flight=phase*height/fall;
            float drift=flight+0.18*(cos(gustPhase-0.81*flight)-cos(gustPhase))/0.81;
            float3 velocity=float3(lateral*(1+0.18*sin(gustPhase)),-fall);
            float3 pos=p+float3(-lateral*drift,fall*flight)*70;
            float spin=WeatherRandom(key+4)*6.283185+time*(1.1+shape*2.6);
            float2 jitter=float2(WeatherRandom(key+5),WeatherRandom(key+6))-0.5;
            pos.xy+=jitter*32*smoothstep(0,0.08,phase);
            if (ice)
            {
                float2 eddy=sin(float2(1.17,1.43)*time+dot(p.xy,float2(0.004,0.003))+pos.z*0.006);
                float wobble=spin*(1.1-0.58*size)+shape*11;
                float2 flutter=float2(cos(wobble),sin(1.27*wobble));
                pos.xy+=(eddy*22+flutter*(4+17*size))*smoothstep(0,0.12,phase);
            }
            float opacity=fade*saturate(count-k)*saturate(WeatherRules(pos).y)*(1-smoothstep(0.92,1,phase));
            if (!ice) opacity*=lerp(0.75,1,heavy);
            // Reject slanted trajectories through walls and roofs before drawing a visible flake.
            float4 clip=mul(Camera.ViewProj,float4(pos-Camera.Position.xyz,1));
            if (clip.w<=0 || any(abs(clip.xy)>clip.w*1.08)) continue;
            float3 path=pos-p;
            float len=length(path);
            if (len>4)
            {
                TraceResult obstruction=TraceSegment(p,path/len,2,len,rng,1,true);
                if (obstruction.hit) continue;
            }
            WeatherDrop(pos,velocity,ice,opacity,size,spin,shape);
            if (!ice && phase<0.043)
                WeatherPoint(p+float3(jitter*8,2+sin(phase*70)*4),1,opacity*0.68);
        }
    }
    if (lower)
    {
        p=floorPos;
        rules=WeatherRules(p);
        wind=floorWind;
        speed=length(wind.xy);
        // Keep roof material and moisture out of the sheltered floor spawner.
        TraceResult ground=TraceSegment(p+float3(0,0,8),float3(0,0,-1),0.1,16,rng,1,false);
        if (!ground.hit) return;
        s=DecodeSurface(ground.info,0.5,false);
        exposure=saturate(abs(s.FaceNormal.z));
        amount=0;
    }
    if (HasFlag(s,SurfaceFlag::Water) || exposure<0.4) return;
    bool green=HasFlag(s,SurfaceFlag::Foliage) || s.DiffuseAlbedo.g>s.DiffuseAlbedo.r*1.08;
    float dry=1-max(amount.x,amount.y);
    float warm=smoothstep(4,17,Atmosphere.LocalTemperature);
    float t=frac(time*0.27+WeatherRandom(seed+7));
    float weight=fade*rules.z*sin(t*3.141593);
    float3 drift=wind*70*(t-0.5)*0.42;
    if (rules.w>0)
        WeatherPoint(p+float3(0,0,180*t)+drift*t,6,weight*rules.w);
    if (green && WeatherRandom(seed+8)<Atmosphere.SpawnRates.w*0.12*warm)
        WeatherPoint(p+float3(12*sin(time*3+r*90),8*cos(time*2),28+20*t)+drift,4,weight*dry);
    else if (green && r<Atmosphere.SurfaceRates.z*(0.16-0.09*Atmosphere.WeatherSeason)*smoothstep(1,8,speed))
        WeatherPoint(p+float3(0,0,135*(1-t))+drift,5,weight*dry);
    else if (!green && s.Porosity>0.45 && r<Atmosphere.SpawnRates.z*smoothstep(2,9,speed))
        WeatherPoint(p+float3(0,0,10+30*t)+drift,3,weight*dry*0.38);
}
#else
float3 CompositeWeather(uint2 idx,float distanceToHit,float3 rgb,inout float transmission)
{
    if (!Atmosphere.WeatherEnabled || Camera.IsUnderwater || gRemoteSide) return rgb;
    uint bits=WeatherPixels[idx.y*uint(Camera.RenderSize.x)+idx.x];
    if (!bits || float(8191u-(bits>>19))>=distanceToHit) return rgb;
    float a=float((bits>>13)&63u)/63.0;
    float3 c=float3((bits>>9)&15u,(bits>>4)&31u,bits&15u)/float3(15,31,15);
    transmission*=1-a;
    return lerp(rgb,2*c*c,a);
}

void WeatherSurface(inout Surface s)
{
    if (!Atmosphere.WeatherEnabled || Camera.IsUnderwater || gRemoteSide ||
        HasFlag(s,SurfaceFlag::Water) || s.FaceNormal.z<0.15) return;
    float fade=WeatherFade(s.Position);
    if (fade<=0) return;
    float2 grid=s.Position.xy/35-0.5;
    float2 f=frac(grid), amount=0;
    float basin=0;
    [unroll] for (int i=0;i<4;i++)
    {
        int2 off=int2(i&1,i>>1);
        int2 cell=int2(floor(grid))+off;
        float4 record=WeatherCells[WeatherSlot(cell)];
        float2 w=lerp(1-f,f,float2(off));
        if (record.w==WeatherKey(WeatherSeed(cell)))
        {
            float dz=record.z-s.Position.z;
            float weight=w.x*w.y*(1-smoothstep(12,40,abs(dz)));
            amount+=record.xy*weight;
            basin+=weight*clamp(dz,-4,4);
        }
    }
    amount*=fade*smoothstep(0.15,0.8,s.FaceNormal.z);
    if (amount.x>0)
    {
        s.State.WaterAmount=saturate(amount.x*Atmosphere.SurfaceRates.x);
        s.State.WetFilmIOR=1.333;
        ApplyWetness(s);
        // Shallow hollows fill after the material is saturated.
        float pool=smoothstep(0.65,1,s.State.WaterAmount)*smoothstep(0.3,2,basin)
            *smoothstep(0.93,0.995,s.FaceNormal.z)*(1-amount.y);
        if (pool>0)
        {
            s.CoatWeight=max(s.CoatWeight,pool);
            s.CoatIOR=1.333;
            s.CoatNormal=normalize(lerp(s.GeomNormal,float3(0,0,1),pool));
            s.CoatRoughness=lerp(s.CoatRoughness,0.025,pool);
        }
    }
    float cover=saturate(amount.y*Atmosphere.SurfaceRates.y);
    s.DiffuseAlbedo=lerp(s.DiffuseAlbedo,float3(0.75,0.79,0.82),cover);
    s.Roughness=lerp(s.Roughness,0.81,cover);
}
#endif
