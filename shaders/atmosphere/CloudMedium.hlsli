// [remake] Shared procedural density in world space.
Texture2D<float> CloudBounds : register(t7); // [remake]
float3 FieldUVW(float3 p)
{
    float2 xy = 0.5+(p.xy-Atmosphere.FieldCenterKm)/max(Atmosphere.FieldSpanKm,1.0);
    return saturate(float3(xy,(4.0*sqrt(max(p.z,0.0))+0.5)/17.0));
}

// [remake] Low-frequency gradient noise, sampled from the periodic bake.
float CloudNoise(float3 p)
{
    return saturate(0.5+1.6*(WeatherVolume.SampleLevel(VolumeWrap,p*0.25,0).r-0.5));
}

float Layer(float h,float lo,float hi)
{
    const float u = saturate((h-lo)/max(hi-lo,0.04));
    return smoothstep(0.0,0.14,u)*(1.0-smoothstep(0.64,1.0,u));
}

float Genus(uint id,float amount)
{
    return Atmosphere.CloudType == 0 ? amount : (Atmosphere.CloudType == id ? 1.0 : 0.0);
}

// [remake] Effective extinction in km^-1, plus the ice veil contribution.
// Different populations can coexist at one location. User overrides isolate a genus.
float2 CloudMedium(float3 p, float footprintKm = 0.0f, float fine = 0.0f)
{
    const float3 uvw = FieldUVW(p); // [remake] footprintKm filters detail below the integration resolution
    const float4 air = AirField.SampleLevel(FieldSampler,uvw,0);
    const float4 wind = WindField.SampleLevel(FieldSampler,uvw,0);
    const float4 flow = FlowField.SampleLevel(FieldSampler,uvw,0);
    const float3 q = p-flow.xyz-wind.xyz*(0.001*Atmosphere.FieldAge);
    const float h = p.z;
    const float humid = Atmosphere.CloudType == 0 ? saturate(air.y) : 0.82;
    const float wet = Atmosphere.Storm;
    const float lift = wind.w;
    const float cover = Atmosphere.CloudCover;
    const float base = clamp(flow.w+0.12-0.06*wind.z,0.16,1.95);
    const float cold = 1.0-smoothstep(-28.0,-7.0,air.x);
    const float2 windAxis = wind.xy*rsqrt(max(dot(wind.xy,wind.xy),0.0001));
    float2 along = float2(dot(q.xy,windAxis),dot(q.xy,float2(-windAxis.y,windAxis.x)));
    if (dot(wind.xy,wind.xy)<0.001) along=q.xy;
    // [remake] One horizontal coverage mask per column. Clear air must persist
    // through the stack instead of rolling a new cloud at every altitude.
    const float2 cell = WeatherRotate(q.xy,0.61);
    // [remake] Query after advection. Never reject ice, overrides or overcast decks.
    if (h<=6.0 && cover<=0.54 && Atmosphere.CloudType==0u)
    {
        int2 ix=int2(floor(cell* (0.42*32.0))) & 127;
        if (CloudBounds.Load(int3(ix,0))>0.0) return 0.0;
    }
    const float curl = CloudNoise(q*float3(1.05,1.05,0.78)+21.5)-0.5;
    const float broad = CloudNoise(float3(cell*0.42+float2(0.13,-0.09)*curl,3.8));
    const float threshold = 0.93-0.68*cover;
    const float patch = Atmosphere.CloudType == 0 ?
        smoothstep(threshold-0.055,threshold+0.125,broad) : 1.0;
    // [remake] Skip empty columns before evaluating high frequency density.
    if (patch <= 0.0 && cover <= 0.54 && h <= 6.0) return 0.0;
    if (h >= 10.8 && Atmosphere.CloudType != 10 &&
        (Atmosphere.CloudType != 0 || max(wet,Atmosphere.Thunder) <= 0.001)) return 0.0;
    // [remake] Use large rounded lobes, then carve out their edges with
    // smaller cells. No high-frequency erosion on the shadow estimate.
    float3 form = WeatherVolume.SampleLevel(VolumeWrap,float3(cell*0.48,q.z*0.54)+0.16*curl,0).rgb;
    float body = saturate(0.5+1.52*(0.52*form.r+0.48*form.g-0.50));
    float detailFade = 1.0-smoothstep(0.060,0.158,footprintKm);
    float detail = 0.5;
    float erosion = 0.0;
    if (footprintKm<0.158)
    {
        float3 billows = WeatherVolume.SampleLevel(VolumeWrap,q*float3(1.13,1.13,0.92)+form*0.18,0).rgb;
        detail = dot(billows,float3(0.24,0.53,0.23));
        erosion = detailFade*(0.51*(detail-0.51)+0.18*(form.b-0.5));
    }
    // [remake] Advect fine billows with the same flow as the parent cells.
    // Fade below the projected footprint. Keep stratiform mist and ice veils smooth.
    if (fine > 0.0)
    {
        float3 w = float3(WeatherRotate(q.xy,0.87),q.z);
        float3 fold = WeatherVolume.SampleLevel(VolumeWrap,w*2.7+0.21*form,0).rgb;
        float3 tuft = WeatherVolume.SampleLevel(VolumeWrap,w.yzx*6.4+0.23*fold,0).rgb;
        erosion += fine*(dot(fold-0.5,float3(0.10,0.22,0.10))
                       + dot(tuft-0.5,float3(0.045,0.085,0.05)));
    }
    const float moisture = 0.54*broad+0.46*body+erosion+0.48*(humid-0.72);
    float sigma = 0.0, veil = 0.0;
    if (h < 2.1)
    {
        // [remake] 7 Stratocumulus rolls, 8 stratus deck.
        const float rolls = 0.24*(CloudNoise(float3(along*float2(0.85,3.8)+curl,q.z))-0.5);
        sigma += Genus(7,smoothstep(0.30,0.78,cover)*(1.0-0.52*wet))*5.8
               * Layer(h,0.64,1.92)*smoothstep(0.42,0.67,moisture+rolls);
        sigma += Genus(8,(1.0-lift)*smoothstep(0.65,0.94,humid))*4.3
               * Layer(h,0.17+0.23*broad,0.78+0.35*body)*(0.55+0.65*moisture);
    }
    if (h < 5.9)
    {
        // [remake] 9 Cumulus: the LCL sets the flat base, buoyancy sets the top.
        const float plume = smoothstep(0.22,0.82,broad*0.52+body*0.48);
        const float top = base + (0.95+2.6*lift)*plume;
        const float dome = smoothstep(base,base+0.095,h)*(1.0-smoothstep(top-0.27,top+0.08,h));
        sigma += Genus(9,(0.34+0.66*lift)*(1.0-wet))*11.5*dome
               * smoothstep(0.59-0.10*cover,0.72-0.10*cover,moisture);
        // [remake] 6 Nimbostratus crosses the low and middle levels.
        sigma += Genus(6,wet*(1.0-0.63*Atmosphere.Thunder))*4.6
               * Layer(h,0.33+0.36*body,4.35+0.95*broad)*max(0.12,moisture+0.16);
    }
    if (h > 2.0 && h < 6.0)
    {
        // [remake] 4 Altocumulus waves, 5 optically thicker altostratus.
        const float wave = 0.28*(CloudNoise(float3(along*float2(1.05,3.2)+body,q.z*0.52))-0.5);
        sigma += Genus(4,(0.40+0.35*lift)*smoothstep(0.20,0.61,cover))*2.8*Layer(h,2.4,3.85)
               * smoothstep(0.51,0.73,moisture+wave);
        sigma += Genus(5,smoothstep(0.41,0.90,cover))*1.65*Layer(h,3.45,5.72)
               * smoothstep(0.19,0.65,moisture+0.04);
    }
    if (h > 6.0)
    {
        // [remake] 1 Cirrus, 2 cirrocumulus, 3 cirrostratus ice crystals.
        const float ice = Atmosphere.CloudType == 0 ? cold : 1.0;
        const float strand = CloudNoise(float3(along.x*0.37,along.y*4.1+broad*3.1+1.6*curl,q.z*0.68));
        sigma += Genus(1,ice*(1.0-0.6*wet))*0.85*Layer(h,8.0,10.8)
               * smoothstep(0.55,0.75,0.48*strand+0.52*moisture);
        // [remake] Wind-stretched ice patches with irregular spacing and broken edges.
        // Warp both axes before sampling to avoid a periodic grid across the dome.
        const float2 iceUV = along*float2(2.35,3.8)+float2(1.7*curl,1.35*(body-0.5));
        const float flakes = CloudNoise(float3(WeatherRotate(iceUV,0.47),q.z*0.85));
        const float clusters = 0.53*flakes+0.38*moisture+0.09*lerp(0.5,detail,detailFade);
        sigma += Genus(2,ice*0.68)*1.3*Layer(h,6.35,7.65)
               * smoothstep(0.57,0.70,clusters);
        veil = Genus(3,ice*smoothstep(0.33,0.9,cover))*0.17*Layer(h,7.12,9.1)*(0.5+broad);
        sigma += veil;
    }
    // [remake] 10 Deep convection: a persistent updraft with a spreading, sheared ice cap.
    const float deep = Genus(10,max(Atmosphere.Thunder,wet*lift*lift)*(1.0-Atmosphere.Snow));
    if (deep > 0.001)
    {
        const float2 track = q.xy-0.075*windAxis*max(0.0,h-6.0);
        const float tower = CloudNoise(float3(track*0.25,8.72));
        const float anvil = smoothstep(9.2,12.1,h);
        const float shape = smoothstep(0.57-0.22*anvil,0.74-0.22*anvil,tower+0.20*(body-0.5)+erosion);
        sigma += deep*8.6*shape*smoothstep(base,base+0.22,h)
               * (1.0-smoothstep(12.05+0.9*broad,13.5,h));
    }
    // [remake] Thin ice clouds can extend beyond convective cells.
    float coverage = lerp(patch,1.0,smoothstep(0.54,0.87,cover));
    coverage = lerp(coverage,1.0,0.045*smoothstep(6.0,7.0,h));
    return max(0.0,float2(sigma,veil))*coverage;
}

