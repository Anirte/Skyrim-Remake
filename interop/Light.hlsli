#ifndef LIGHT_HLSL
#define LIGHT_HLSL

#include "Interop.h"

namespace LightType
{
	static const uint16_t Directional = 0;
	static const uint16_t Point = 1;
	static const uint16_t Spot = 2;
}

namespace LightFlags
{
	static const uint16_t ISL = (1 << 0);
	static const uint16_t LinearLight = (1 << 1);
	static const uint16_t Active = (1 << 2);
	static const uint16_t Remote = (1 << 4);
	static const uint16_t SkyPortal = (1 << 3); // Pad stores outward azimuth, or 4 for a skylight.
}

INTEROP_DATA_STRUCT(Light, 16)
{
	float3 Position;
    float InvRadius;
    half3 Color;
	half Radius;
    float CosOuterAngle;
    float CosInnerAngle;
	float3 Direction;
	float FadeZone;
	float SizeBias;
	float Fade;
	uint16_t Type;
	uint16_t Flags;
    float Pad;
};
VALIDATE_CBUFFER(LightData, 16);

#ifndef __cplusplus
// [remake] Guard the inverse radius used by the falloff window: a zero or subnormal Radius
// would otherwise produce Inf/NaN in the shader (1.0f / Radius).
float SafeLightInvRadius(Light l)
{
    return 1.0f / max((float)l.Radius, 1e-3f);
}
#endif

#endif