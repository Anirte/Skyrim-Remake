// [remake] Periodic gradient noise, cellular billows and Tamriel ridge envelopes.
// RGB wrap in XYZ. Alpha is sampled with clamp only and varies in XY.
RWTexture3D<float4> NoiseVolume : register(u0);

float3 RandomCell(int3 i, int period)
{
    uint3 u = uint3(i & (period-1));
    uint3 h = (u.x*1973u + u.y*9277u + u.z*26699u) ^ uint3(15731,789221,1376312589);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return float3(h >> 8)/16777216.0;
}

float Gradient(float3 uv,int period)
{
    float3 p = uv*period;
    float3 f = frac(p);
    float3 w = f*f*f*(f*(6*f-15)+10);
    float n = 0;
    [unroll] for (int i=0;i<8;i++)
    {
        int3 offset = (i >> int3(0,1,2)) & 1;
        float3 v = RandomCell(int3(floor(p))+offset,period)*2-1;
        float3 weight = lerp(1-w,w,float3(offset));
        n += weight.x*weight.y*weight.z*dot(v,f-offset)*rsqrt(max(dot(v,v),0.0001));
    }
    return saturate(0.5+0.97*n);
}

float Billow(float3 uv,int period)
{
    float3 p = uv*period;
    float3 f = frac(p);
    float d = 2;
    [loop] for (uint k=0;k<27;k++)
    {
        int3 offset = int3(k%3u,(k/3u)%3u,k/9u)-1;
        float3 delta = offset+0.1+0.8*RandomCell(int3(floor(p))+offset,period)-f;
        d = min(d,dot(delta,delta));
    }
    return saturate(1.05-sqrt(d));
}

// [remake] Approximate crest locations from separated Tamriel LAND maxima.
// XY are cell coordinates. Z is in game units. This is not a collision map.
static const float3 Peaks[] = {
    float3(13.3125,-12.7812,39392),
    float3(25.2812,-26.7812,34960),
    float3(13.9375,-29.9062,32912),
    float3(18.6562,-28.125,31112),
    float3(-4.34375,-30,26920),
    float3(12.5,-21.5625,26568),
    float3(1.90625,-29.875,26248),
    float3(-24.6875,-18.7812,25976),
    float3(29.6875,-29.4062,25336),
    float3(-33.8438,-15.0312,24528),
    float3(7.78125,-27.75,24064),
    float3(17.5938,-22.875,20664),
    float3(-31.8125,-25.125,20144),
    float3(-25.4062,-27.4375,20080),
    float3(1.84375,-24.7812,19672),
    float3(-37,-11,19656),
    float3(17.25,-17.7812,18680),
    float3(36.125,-29.4062,18584),
    float3(-30,-30,18224)
};

[numthreads(4,4,4)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float3 uv = (id+0.5)/128.0;
    float g = 0.62*Gradient(uv,4)+0.27*Gradient(uv,8)+0.11*Gradient(uv,16);
    // Distort a periodic domain with three independent gradient fields.
    // Keep the red channel unchanged for the coverage and bounds passes.
    float3 warp=float3(g,Gradient(uv.zxy+0.37,4),Gradient(uv.yzx+0.63,8))-0.5;
    float3 q=uv+0.115*warp;
    float large=Gradient(q.zxy+0.137,4);
    float medium=Gradient(q.yzx+0.473,8);
    float small=Gradient(q+0.831,16);
    float wisps=Gradient(q.xzy+0.292,32);
    // Keep cells as a weak erosion term, never as the main density field.
    float cell=Billow(q,8);
    float plume=0.51+1.24*dot(float3(large,medium,small)-0.5,float3(0.52,0.31,0.17));
    float filament=0.51+1.16*dot(float3(medium,small,wisps)-0.5,float3(0.38,0.40,0.22));
    float ridge = 0;
    [unroll] for (int i=0;i<19;++i)
    {
        float2 offset = (uv.xy-0.5)*6.4-Peaks[i].xy*(4096.0/70000.0);
        float summit = 0.10+Peaks[i].z/70000.0;
        ridge = max(ridge,summit-1.01*length(offset));
    }
    NoiseVolume[id] = float4(g,plume,lerp(filament,cell,0.16),ridge);
}