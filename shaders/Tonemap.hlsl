// Tonemap for the host preview window: linear HDR (RGBA16_FLOAT) -> sRGB-encoded LDR.
//
// Community Shaders applied tonemapping in its own present path; with CS removed CERT has to do it,
// otherwise the raw linear image looks either black or blown out.
cbuffer TonemapConstants : register(b0)
{
    float Exposure;
    float3 _padding;
};

Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Destination : register(u0);

static const float3x3 ACESInputMat = float3x3(
    0.59719, 0.07600, 0.02840,
    0.35458, 0.90834, 0.13383,
    0.04823, 0.01566, 0.83777);

static const float3x3 ACESOutputMat = float3x3(
     1.60475, -0.10208, -0.00327,
    -0.53108,  1.10813, -0.07276,
    -0.07367, -0.00605,  1.07602);

float3 RRTAndODTFit(float3 v)
{
    float3 a = v * (v + 0.0245786) - 0.000090537;
    float3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
    return a / b;
}

float3 ACESFitted(float3 color)
{
    color = mul(ACESInputMat, color);
    color = RRTAndODTFit(color);
    color = mul(ACESOutputMat, color);
    return saturate(color);
}

[numthreads(8, 8, 1)]
void main(uint3 a_dispatchThreadID : SV_DispatchThreadID)
{
    uint width, height;
    Destination.GetDimensions(width, height);
    if (a_dispatchThreadID.x >= width || a_dispatchThreadID.y >= height)
        return;

    const float3 hdr = Source.Load(int3(a_dispatchThreadID.xy, 0)).rgb * Exposure;
    float3 ldr = ACESFitted(hdr);
    ldr = pow(max(ldr, 0.0), 1.0 / 2.2);
    Destination[a_dispatchThreadID.xy] = float4(ldr, 1.0);
}
