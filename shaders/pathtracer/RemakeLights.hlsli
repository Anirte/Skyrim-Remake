#ifndef REMAKE_LIGHTS_HLSLI
#define REMAKE_LIGHTS_HLSLI

// [remake] E2 - local lights (point, spot, ISL, RIS sampling)
// Requires: Lights (t3), InstanceLightList (t12), Raytracing, Features,
// TraceShadow / OffsetRayOut / Surface from the parent shader,
// SpecularGGX / MultiscatterCompensation from RemakeBSDF.hlsli.

// ISLCommon::ScaledUnitsSq = Scale(0.8) * MetresToUnits(70)^2
static const float kISLScaledUnitsSq = 3920.0f;

// Irradiance (already includes NoL-free light emission; caller multiplies NoL).
// Returns 0 for inactive/out-of-range/backfacing lights.
float3 LocalLightIrradiance(Light l, float3 posWS, float3 N, inout Rng rng, out float3 L, out float dist)
{
    L = float3(0.0f, 0.0f, 1.0f);
    dist = 0.0f;

    if ((l.Flags & LightFlags::Active) == 0u)
        return 0.0f;

    float3 toLight = l.Position - posWS;
    const bool portal = Atmosphere.PortalCount > 0u && (l.Flags & LightFlags::SkyPortal) != 0u;
    float3 outward = 0.0;
    float aperture = 0.0;
    if (portal)
    {
        // A window marker has no mesh extents. Approximate a one-sided disk
        // in the wall plane. Both light paths reuse this visibility sample.
        outward = l.Pad > 3.5 ? float3(0,0,1) : float3(cos(l.Pad),sin(l.Pad),0);
        float planeDist = dot(toLight, outward);
        if (planeDist <= 0.0) return 0.0;
        aperture = clamp(float(l.Radius)*0.065, 24.0, 48.0);
        float3 T, B;
        MakeONB(outward,T,B);
        float2 xi = NextFloat2(rng);
        float sn, cs;
        sincos(2.0*PI*xi.y,sn,cs);
        toLight += aperture*sqrt(xi.x)*(T*cs+B*sn);
    }
    const float distSq = dot(toLight, toLight);
    dist = sqrt(distSq);
    const float radius = max((float)l.Radius, 1e-3f);
    if (distSq <= 1e-6f || dist >= radius)
        return 0.0f;

    L = toLight / dist;
    if (dot(N, L) <= 0.0f)
        return 0.0f;

    if (Atmosphere.WindowSide != 0u)
    {
        // A light in the other cell is reachable only through the aperture.
        bool crosses = WindowInterval(posWS,L,dist).y > 0.0;
        bool remoteLight = (l.Flags & LightFlags::Remote) != 0u;
        if ((remoteLight != gRemoteSide) != crosses) return 0.0;
    }

    // Cone falloff for spot lights.
    float spot = 1.0f;
    if (l.Type == LightType::Spot)
    {
        const float cosAngle = dot(-L, l.Direction);
        if (!portal && cosAngle <= l.CosOuterAngle)
            return 0.0f;
        spot = smoothstep(l.CosOuterAngle, max(l.CosInnerAngle, l.CosOuterAngle + 1e-4f), cosAngle);
    }

    // Distance attenuation.
    float atten;
    if ((l.Flags & LightFlags::ISL) != 0u)
    {
        // Synthetic lights (LLF-style candles): inverse-square in scaled units
        // plus a smooth window fade so the light dies before its radius edge.
        const float invSq = kISLScaledUnitsSq / max(distSq + l.SizeBias, 1.0f);
        const float win = saturate((radius - dist) * l.FadeZone);
        atten = invSq * win * win * (3.0f - 2.0f * win);
    }
    else
    {
        // Classic engine falloff: quadratic window over InvRadius ([remake] SafeLightInvRadius
        // guards zero/subnormal Radius so the window cannot become Inf/NaN).
        const float u = saturate(1.0f - dist * SafeLightInvRadius(l));
        atten = u * u;
    }

    float3 col = max((float3)l.Color, 0.0f);
    if ((l.Flags & LightFlags::LinearLight) == 0u)
        col = TransferFunctions::SRGBToLinear(col);
    col = ToWorking(col);

    float3 irr = col * max(l.Fade, 0.0f) * Raytracing.Point * Features.LinearLighting.pointLightMult * atten * spot;
    if (portal)
    {
        // The daylight fill is replaced by projected sky radiance. Keep the
        // directional sun and lunar beams, with the same shadow ray as the sky.
        if (Atmosphere.SunDirection.z > 0.0 && dot(outward,Atmosphere.SunDirection) <= 0.28)
            irr = 0.0;
        float window = smoothstep(0.0,1.0,(radius-dist)*l.FadeZone);
        float solidAngle = min(2.0*PI, PI*aperture*aperture*max(dot(outward,L),0.0)/distSq);
        float3 sky = AtmosphereSkyView.SampleLevel(AtmosphereSkyViewSampler,DirToSkyViewUV(L),0).rgb;
        irr += sky * (Raytracing.Sky * solidAngle * window);
    }
    if (any(!isfinite(irr)))
        return 0.0f;
    return irr;
}

// RIS over the per-instance light list: one weighted-reservoir sample, then a
// single shadow ray for the chosen light. Adds diffuse + specular contribution.
void SampleLocalLightsRIS(in Surface s, in Instance inst, float3 V, inout Rng rng,
                          out float3 outDiff, out float3 outSpec, out float outHitDist)
{
    outDiff = 0.0f;
    outSpec = 0.0f;
    outHitDist = 1e-6f;

    const uint count = min((uint)inst.LightData.LightCount, 64u);
    if (count == 0u)
        return;

    const uint base = (uint)inst.LightData.LightOffset;

    float wSum = 0.0f;
    float chosenW = 0.0f;
    float3 chosenDir = float3(0.0f, 0.0f, 1.0f);
    float3 chosenIrr = 0.0f;
    float chosenDist = 0.0f;

    [loop]
    for (uint i = 0u; i < count; ++i)
    {
        const uint lightIdx = InstanceLightList[base + i];
        if (lightIdx >= Raytracing.NumLights)
            continue;

        const Light l = Lights[NonUniformResourceIndex(lightIdx)];
        float3 L;
        float dist;
        const float3 irr = LocalLightIrradiance(l, s.Position, s.Normal, rng, L, dist);
        if (!any(irr > 0.0f))
            continue;

        const float NoL = dot(s.Normal, L);
        if (NoL <= 0.0f)
            continue;

        // Luminance-weighted target pdf for the reservoir.
        const float pHat = dot(irr * NoL, float3(0.2126f, 0.7152f, 0.0722f));
        if (pHat <= 0.0f)
            continue;

        // Streaming reservoir: accept with probability pHat / wSum.
        wSum += pHat;
        if (pHat > NextFloat(rng) * wSum)
        {
            chosenW = pHat;
            chosenDir = L;
            chosenIrr = irr;
            chosenDist = dist;
        }
    }

    if (chosenW <= 0.0f || wSum <= 0.0f)
        return;

    // One shadow ray for the selected light only (1 ray per pixel budget).
    const float tMax = max(chosenDist - 2.0f, 0.1f);
    const float vis = TraceShadow(OffsetRayOut(s.Position, s.FaceNormal), chosenDir, tMax);
    if (vis <= 0.0f)
        return;

    const float risWeight = wSum / max(chosenW, 1e-7f);
    const float NoL = max(dot(s.Normal, chosenDir), 0.0f);

    // [remake] E2 same BSDF entry point as the analytic lights, so coat/fuzz show
    // up in lamp highlights too.
    float3 fDiff, fSpec;
    EvalSurfaceDirect(s, V, chosenDir, fDiff, fSpec);
    outDiff = fDiff * chosenIrr * NoL * vis * risWeight;
    outSpec = fSpec * chosenIrr * NoL * vis * risWeight;
    outHitDist = chosenDist;
}

// Lightweight RIS for secondary hits (bounce / water reflection / underwater bed):
// diffuse-only, one shadow ray. Returns radiance to add to the hit's lighting.
float3 EvalBounceLocalLightsRIS(in Surface s2, in Instance inst2, inout Rng rng)
{
    const uint count = min((uint)inst2.LightData.LightCount, 64u);
    if (count == 0u)
        return 0.0f;

    const uint base = (uint)inst2.LightData.LightOffset;

    float wSum = 0.0f;
    float chosenW = 0.0f;
    float3 chosenDir = float3(0.0f, 0.0f, 1.0f);
    float3 chosenIrr = 0.0f;
    float chosenDist = 0.0f;

    [loop]
    for (uint i = 0u; i < count; ++i)
    {
        const uint lightIdx = InstanceLightList[base + i];
        if (lightIdx >= Raytracing.NumLights)
            continue;

        const Light l = Lights[NonUniformResourceIndex(lightIdx)];
        float3 L;
        float dist;
        const float3 irr = LocalLightIrradiance(l, s2.Position, s2.Normal, rng, L, dist);
        if (!any(irr > 0.0f))
            continue;

        const float NoL = dot(s2.Normal, L);
        if (NoL <= 0.0f)
            continue;

        const float pHat = dot(irr * NoL, float3(0.2126f, 0.7152f, 0.0722f));
        if (pHat <= 0.0f)
            continue;

        wSum += pHat;
        if (pHat > NextFloat(rng) * wSum)
        {
            chosenW = pHat;
            chosenDir = L;
            chosenIrr = irr;
            chosenDist = dist;
        }
    }

    if (chosenW <= 0.0f || wSum <= 0.0f)
        return 0.0f;

    const float tMax = max(chosenDist - 2.0f, 0.1f);
    const float vis = TraceShadow(OffsetRayOut(s2.Position, s2.FaceNormal), chosenDir, tMax);
    if (vis <= 0.0f)
        return 0.0f;

    const float NoL = max(dot(s2.Normal, chosenDir), 0.0f);
    const float risWeight = wSum / max(chosenW, 1e-7f);
    float3 out3 = chosenIrr * NoL * vis * risWeight / PI;
    return any(!isfinite(out3)) ? 0.0f : out3;
}

#endif // REMAKE_LIGHTS_HLSLI
