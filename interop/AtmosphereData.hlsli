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
    uint PortalCount;
    float MasserPhase;
    float SecundaPhase;
    float StarAngle;
    uint WindowSide; // 0 disabled, 1 temple, 2 Whiterun, 3/4 Bleak Falls shafts
    float3 WindowCenter;
    float WindowHalfWidth;
    float3 WindowOutward;
    float WindowHalfHeight;
    // [remake] Native Skyrim moon textures (masser_*.dds / secunda_*.dds) bound in the bindless table.
    uint MasserTexID;
    uint SecundaTexID;
    float AuroraIntensity; // [remake] night aurora curtain strength (0 disables it)
    uint AuroraNight; // [remake] Stable noon-to-noon key in the former padding slot.
    // [remake] Weather, camera-relative cloud coordinates and native realm textures.
    float2 WeatherOriginKm;
    float2 FieldCenterKm; // [remake] World-aligned 3D weather window.
    float FieldAge;
    float Thunder;
    float Snow;
    uint CloudType;
    float FieldSpanKm;
    float LocalHumidity;
    float LocalTemperature;
    uint WeatherWorld; // [remake] Worldspace form ID in the former unused slot.
    float3 WeatherTint;
    float HazeExtinction;
    uint Realm;
    float CloudCover;
    float Storm;
    float FogStartKm;
    uint RealmNebula;
    uint RealmEye;
    uint RealmSwirl;
    uint RealmFigures;
    // [remake] XY/Z center and voxel pitch in km. Four packed clip levels.
    float4 DensityGrid[4];
    float4 SliceTimes[4];
    uint RefreshAll;
    uint WeatherFrame;
    float WeatherDt;
    float HistoryValid;
    float3 GroundReflectance;
    float SnowCover;
    float2 FluidShiftKm;
    float FluidDt;
    uint FluidReset;
    // Local weather uses world positions in Skyrim units and velocity in m/s.
    float3 LocalWind;
    float Rain;
    float4 SpawnRates; // rain, snow, dust, insects
    float4 SurfaceRates; // film, snow, leaves, lightning
    uint WeatherEnabled;
    uint ZoneCount;
    float WeatherSeason;
    float WeatherHeat;
    float4 ZoneCenter[16]; // xyz center, yaw in radians
    float4 ZoneExtent[16]; // xyz half-size, outer feather
    float4 ZoneRules[16];  // wind, sky, ground, heat source

};
VALIDATE_CBUFFER(AtmosphereData, 16);
#endif
