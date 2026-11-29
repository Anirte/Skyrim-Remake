// Tonemap + engine overlay composite for the host preview.
//
// The path-traced image is linear HDR and needs ACES tonemapping. Without Community Shaders the
// engine's own frame contains only the culled scene background (black), particles and the UI, because
// CERT's path tracing culls the engine's world passes. That frame is copied into Overlay by the
// D3D11On12 present path; blending it over the tonemapped image keeps the HUD, menus and particle
// effects visible in the preview window.
//
// The optional marker quad paints a solid colour block that encodes which swapchain buffer and which
// frame parity were written (kept from the game-present diagnostics).
cbuffer CompositeConstants : register(b0)
{
    float Exposure;
    float Padding0;
    float2 MarkerOrigin;
    float2 MarkerSize;
    float3 MarkerColor;
    float MarkerEnabled;
    float2 Padding1;
};

Texture2D<float4> Source : register(t0);
Texture2D<float4> Overlay : register(t1);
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

    // The engine frame only holds the UI now (the world and particles are culled; the backbuffer is
    // cleared opaque black, so there is no usable alpha channel). Recover the UI as premultiplied
    // colour over black: bright HUD pixels become opaque, darker ones blend proportionally. The
    // coverage curve is boosted because dark translucent UI (menu panels) carries very little
    // luminance in the premultiplied colour and would look washed out otherwise.
    const float3 premultiplied = saturate(Overlay.Load(int3(a_dispatchThreadID.xy, 0)).rgb);
    const float peak = saturate(max(premultiplied.r, max(premultiplied.g, premultiplied.b)));
    const float coverage = saturate(pow(peak, 0.4));
    if (peak > 0.002) {
        const float3 uiColor = premultiplied / peak;
        ldr = lerp(ldr, uiColor, coverage);
    }

    if (MarkerEnabled > 0.5) {
        const float2 p = float2(a_dispatchThreadID.xy);
        const bool inside = all(p >= MarkerOrigin) && all(p < MarkerOrigin + MarkerSize);
        if (inside)
            ldr = MarkerColor;
    }

    Destination[a_dispatchThreadID.xy] = float4(ldr, 1.0);
}
