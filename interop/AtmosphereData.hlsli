#ifndef ATMOSPHEREDATA_HLSLI
#define ATMOSPHEREDATA_HLSLI
#include "Interop.h"
INTEROP_STRUCT(AtmosphereData, 16)
{
    float3 SunDirection;
    float SunIlluminance;
    float3 MasserDirection;
    float MasserIntensity;
    float3 MasserColor;
    float MasserAngularRadius;
    float3 SecundaDirection;
    float SecundaIntensity;
    float3 SecundaColor;
    float SecundaAngularRadius;
    float CameraHeightKm;
    float MieScale;
    float ClearFactor;
    uint OpenSky;
    uint EnableACEScg;
    float Time;
    float StarIntensity;
    float Pad0;
};
VALIDATE_CBUFFER(AtmosphereData, 16);
#endif
