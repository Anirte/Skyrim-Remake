// [remake] Conservative, truncated distance in periodic coverage texels.
// Test both slices surrounding 3.8 * 0.25 * 128 - 0.5. Trilinear filtering
// cannot exceed the largest corner. Reserve a half-cell for the query,
// one for interpolation and 2.08 for the maximum horizontal curl.
#include "interop/AtmosphereData.hlsli"
ConstantBuffer<AtmosphereData> Atmosphere : register(b0);
Texture3D<float4> Noise : register(t4);
RWTexture2D<float> Bounds : register(u0);

[numthreads(8,8,1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    float distanceCells = 8.0;
    float cutoff = 0.5+(0.375-0.68*Atmosphere.CloudCover-0.004)/1.6;
    [loop] for (uint y=0;y<15;y++)
    {
        [loop] for (uint x=0;x<15;x++)
        {
            int2 delta=int2(x,y)-7;
            int2 ij=(int2(id.xy)+delta) & 127;
            float peak=max(Noise.Load(int4(ij,121,0)).r,Noise.Load(int4(ij,122,0)).r);
            if (peak>=cutoff) distanceCells=min(distanceCells,max(abs(float(delta.x)),abs(float(delta.y))));
        }
    }
    Bounds[id.xy]=max(0.0,distanceCells-3.65);
}
