#ifndef CERT_CLOUD_MOTION
#define CERT_CLOUD_MOTION
// The celestial clock and weather transitions stay in real time.
static const float CloudDriftRate = 0.462;
static const float CloudEvolutionRate = 0.21;

// Shared world-space coordinates for density, light and the distant decks.
// Separate fair-weather layers in the clear gaps between their height ranges.
float2 CloudDeckCoordinates(float2 rotatedKm,float heightKm,float fair)
{
    // Widen the transition as storm clouds fill the gaps between decks.
    float band=lerp(0.85,0.07,fair);
    float2 offset=float2(3.21,-1.73)*smoothstep(2.5-band,2.5+band,heightKm);
    offset=lerp(offset,float2(-2.15,3.54),smoothstep(6.0-band,6.0+band,heightKm));
    return lerp(rotatedKm,rotatedKm*float2(0.67,0.78)+offset,fair);
}

float FairDeckWeight(float storm,float thunder,float cover)
{
    return (1-smoothstep(0.0,0.42,max(storm,thunder)))*(1-smoothstep(0.54,0.85,cover));
}
#endif
