// [remake] E2 - path tracing composite pass (written from scratch).
#include "include/NRD.hlsli"

Texture2D<float4> DiffuseAlbedo : register(t0);
Texture2D<float4> DiffuseRadiance : register(t1);
Texture2D<float4> SpecularRadiance : register(t2);
Texture2D<float4> DiffuseFactor : register(t3);
Texture2D<float4> SpecularFactor : register(t4);
RWTexture2D<float4> Output : register(u0);

float3 DecodeRadiance(float4 signal)
{
#if defined(NRD_REBLUR)
    return REBLUR_BackEnd_UnpackRadianceAndNormHitDist(signal).rgb;
#else
    return RELAX_BackEnd_UnpackRadiance(signal).rgb;
#endif
}

[numthreads(8, 8, 1)]
void Main(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint width, height;
    Output.GetDimensions(width, height);
    uint2 pixel = dispatchThreadID.xy;
    if (pixel.x >= width || pixel.y >= height)
        return;

    float4 direct = Output[pixel];
    float3 diffRadiance = DecodeRadiance(DiffuseRadiance[pixel]);
    float3 specRadiance = DecodeRadiance(SpecularRadiance[pixel]);
    float3 diffFactor = DiffuseFactor[pixel].rgb;
    float3 specFactor = SpecularFactor[pixel].rgb;
    diffRadiance = all(isfinite(diffRadiance)) ? max(diffRadiance, 0.0f) : 0.0f;
    specRadiance = all(isfinite(specRadiance)) ? max(specRadiance, 0.0f) : 0.0f;
    diffFactor = all(isfinite(diffFactor)) ? max(diffFactor, 0.0f) : 0.0f;
    specFactor = all(isfinite(specFactor)) ? max(specFactor, 0.0f) : 0.0f;
    float3 indirect = diffRadiance * diffFactor + specRadiance * specFactor;
    indirect = all(isfinite(indirect)) ? indirect : 0.0f;
#if PT_DEBUG_VIEW == 1
    Output[pixel] = float4(DiffuseAlbedo[pixel].rgb, direct.a);
#elif PT_DEBUG_VIEW == 2
    Output[pixel] = direct;
#elif PT_DEBUG_VIEW == 3
    Output[pixel] = float4(indirect, direct.a);
#else
    Output[pixel] = float4(direct.rgb + indirect, direct.a);
#endif
}
