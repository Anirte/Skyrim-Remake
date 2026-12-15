// World positions are in Skyrim units. Wind is in metres per second.
float4 WeatherRules(float3 p)
{
    float4 rules=float4(1,1,1,0);
    [loop] for (uint i=0;i<min(16u,Atmosphere.ZoneCount);++i)
    {
        float4 zone=Atmosphere.ZoneCenter[i], bounds=Atmosphere.ZoneExtent[i];
        float3 v=p-zone.xyz;
        float sn,cs;
        sincos(zone.w,sn,cs);
        v.xy=float2(cs*v.x+sn*v.y,cs*v.y-sn*v.x);
        float3 d=abs(v)-bounds.xyz;
        float sd=length(max(d,0))+min(0.0,max(d.x,max(d.y,d.z)));
        float weight=1-smoothstep(0,bounds.w,sd);
        rules.xyz*=lerp(1,Atmosphere.ZoneRules[i].xyz,weight);
        rules.w=max(rules.w,Atmosphere.ZoneRules[i].w*weight);
    }
    return min(rules,2);
}

float3 LocalFlow(float3 p,float4 rules)
{
    float gust=sin(dot(p.xy,float2(0.0012,0.0007))-Atmosphere.Time*0.81);
    float3 wind=Atmosphere.LocalWind*(1+0.18*gust)*rules.x;
    wind.z+=rules.w*1.6;
    return clamp(wind,-30,30);
}

// [remake] Measure wind at the requested height, including below overhangs.
#if defined(WEATHER_PASS)
float3 ShelteredFlow(float3 samplePos,float4 rules,inout Rng rng,out float factor,out float roofMeters)
{
    float3 wind=LocalFlow(samplePos,rules);
    float speed=length(wind.xy);
    factor=1;
    roofMeters=0;
    TraceResult roof=TraceSegment(samplePos,float3(0,0,1),1,840,rng,1,true);
    if (roof.hit)
    {
        roofMeters=roof.info.hitT/70;
        factor=lerp(0.32,1,smoothstep(0.4,6,roofMeters));
    }
    if (speed>0.1)
    {
        TraceResult wall=TraceSegment(samplePos,float3(-wind.xy/speed,0),1,420,rng,1,true);
        if (wall.hit) factor*=smoothstep(0,420,wall.info.hitT);
    }
    wind.xy*=factor;
    return wind;
}
#endif
