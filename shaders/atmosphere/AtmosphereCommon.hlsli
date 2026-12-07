#ifndef CERT_ATMOSPHERE_COMMON
#define CERT_ATMOSPHERE_COMMON
#include "interop/AtmosphereData.hlsli"
#include "old/include/Common/ColorSpaces.hlsli"

static const float kPlanetRadiusKm = 6360.0;
static const float kAtmosphereRadiusKm = 6460.0;
static const float kAtmoPI = 3.14159265359;
static const float3 kGroundAlbedo = float3(0.18, 0.16, 0.14);

void SampleMedium(float altitude, float mieScale, out float3 scatR, out float3 scatM, out float3 ext)
{
    float dR = exp(-max(altitude, 0.0) / 8.0);
    float dM = exp(-max(altitude, 0.0) / 1.2) * mieScale;
    float dO = max(0.0, 1.0 - abs(altitude - 25.0) / 15.0);
    scatR = float3(5.802e-3, 13.558e-3, 33.100e-3) * dR;
    scatM = 3.996e-3 * dM;
    ext = scatR + scatM + 0.440e-3 * dM + float3(0.650e-3, 1.881e-3, 0.085e-3) * dO;
}

float RayleighPhase(float c) { return (3.0 / (16.0 * kAtmoPI)) * (1.0 + c * c); }
float MiePhaseCornetteShanks(float c)
{
    const float g = 0.8;
    return 3.0 / (8.0 * kAtmoPI) * (1.0 - g*g) / (2.0 + g*g) *
        (1.0 + c*c) / pow(max(1.0 + g*g - 2.0*g*c, 1e-4), 1.5);
}

float RaySphereIntersectNearest(float3 p, float3 dir, float radius)
{
    float b = dot(p, dir);
    float r = length(p);
    float c = (r - radius) * (r + radius);
    float discriminant = b*b - c;
    if (discriminant < 0.0) return -1.0;
    float q = sqrt(discriminant);
    // Use the product of the roots to avoid cancellation near the ground.
    float t = (b < 0.0) ? c / max(q - b, 1e-8) : -b - q;
    return t > 0.0 ? t : ((q > b) ? q - b : -1.0);
}

float AtmoDistance(float3 p, float3 dir, out bool ground)
{
    float tGround = RaySphereIntersectNearest(p, dir, kPlanetRadiusKm);
    ground = tGround > 0.0;
    return ground ? tGround : max(0.0, RaySphereIntersectNearest(p, dir, kAtmosphereRadiusKm));
}

float2 TransmittanceParamsToUv(float r, float mu)
{
    const float H = sqrt((kAtmosphereRadiusKm-kPlanetRadiusKm)*(kAtmosphereRadiusKm+kPlanetRadiusKm));
    float rho = sqrt(max(0.0, (r-kPlanetRadiusKm)*(r+kPlanetRadiusKm)));
    float b = r*mu;
    float d = -b + sqrt(max(0.0, b*b + (kAtmosphereRadiusKm-r)*(kAtmosphereRadiusKm+r)));
    float dMin = kAtmosphereRadiusKm-r;
    float2 param = saturate(float2((d-dMin)/(rho+H-dMin), rho/H));
    return (param * float2(255.0, 63.0) + 0.5) / float2(256.0, 64.0);
}

void UvToTransmittanceParams(float2 uv, out float r, out float mu)
{
    const float H = sqrt((kAtmosphereRadiusKm-kPlanetRadiusKm)*(kAtmosphereRadiusKm+kPlanetRadiusKm));
    uv = saturate((uv * float2(256.0, 64.0) - 0.5) / float2(255.0, 63.0));
    float rho = H*uv.y;
    r = sqrt(rho*rho + kPlanetRadiusKm*kPlanetRadiusKm);
    float d = lerp(kAtmosphereRadiusKm-r, rho+H, uv.x);
    mu = d > 0.0 ? clamp(((kAtmosphereRadiusKm-r)*(kAtmosphereRadiusKm+r)-d*d)/(2.0*r*d), -1.0, 1.0) : 1.0;
}

float2 DirToSkyViewUV(float3 dir)
{
    float elev = asin(clamp(dir.z, -1.0, 1.0));
    float v = 0.5 + 0.5 * sign(elev) * sqrt(abs(elev)/(0.5*kAtmoPI));
    return float2(atan2(dir.y, dir.x)/(2.0*kAtmoPI)+0.5, clamp(v, 0.5/108.0, 1.0-0.5/108.0));
}

float3 SkyViewUVToDir(float2 uv)
{
    float azimuth = (2.0*uv.x-1.0)*kAtmoPI;
    float coord = 2.0*uv.y-1.0;
    float elev = coord*abs(coord)*(0.5*kAtmoPI);
    return float3(cos(elev)*cos(azimuth), cos(elev)*sin(azimuth), sin(elev));
}

float3 ToWorkingSpace(float3 color, uint enableACEScg)
{
    return max(enableACEScg != 0 ? sRGBToAP1(color) : color, 0.0);
}

float3 AtmoDirectTransmission(Texture2D<float4> lut, SamplerState samplerState, float3 p, float3 lightDir)
{
    if (RaySphereIntersectNearest(p, lightDir, kPlanetRadiusKm) > 0.0) return 0.0;
    float r = length(p);
    return lut.SampleLevel(samplerState, TransmittanceParamsToUv(r, dot(p, lightDir)/r), 0).rgb;
}

// Exact integration for a constant source coefficient and extinction over ds.
float3 AtmoSegment(float3 ext, float ds, float3 trans)
{
    float3 x = ext * ds;
    return lerp(ds * (1.0-0.5*x), (1.0-trans)/max(ext, 1e-20), step(1e-3, x));
}

float AtmoHash(int3 cell, uint seed)
{
    uint3 u = asuint(cell);
    uint h = u.x*73856093u ^ u.y*19349663u ^ u.z*83492791u ^ seed;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return float(h >> 8) * (1.0/16777216.0);
}

float3 EvalMoonDisk(float3 dir, float3 moon, float radius, float intensity, float3 color,
    float3 sun, out float coverage)
{
    coverage = 0.0;
    if (intensity <= 0.0 || dot(dir, moon) <= cos(radius)) return 0.0;
    float3 axis = abs(moon.z) < 0.99 ? float3(0,0,1) : float3(1,0,0);
    float3 tangent = normalize(cross(axis, moon));
    float3 bitangent = cross(moon, tangent);
    float2 xy = float2(dot(dir,tangent), dot(dir,bitangent))/sin(radius);
    float r2 = dot(xy,xy);
    coverage = 1.0-smoothstep(0.92,1.0,r2);
    float3 normal = xy.x*tangent + xy.y*bitangent - sqrt(saturate(1.0-r2))*moon;
    float ndl = dot(normal,sun);
    float light = smoothstep(-0.02,0.07,ndl)*max(ndl,0.015);
    float maria = 0.84 + 0.12*sin(dot(normal,float3(8,13,5)))*sin(dot(normal,float3(12,-5,9)))
                       + 0.04*sin(dot(normal,float3(37,13,-21)));
    return color * (1.2*intensity*light*maria*coverage*smoothstep(-0.02,0.05,dir.z));
}

float3 EvalCelestialBodies(float3 dir, AtmosphereData atmo, Texture2D<float4> transLUT, SamplerState clampSampler)
{
    if (atmo.OpenSky == 0 || dir.z <= -0.02) return 0.0;
    float r = kPlanetRadiusKm + atmo.CameraHeightKm;
    float3 viewT = AtmoDirectTransmission(transLUT, clampSampler, float3(0,0,r), dir);
    float3 color = 0.0;
    if (atmo.SunDirection.z > -0.02) {
        const float radius = 0.00465;
        // Squared chord distance has better precision than 1-dot() for the solar disk.
        float3 delta = dir-atmo.SunDirection;
        float r2 = dot(delta,delta)/(radius*radius);
        color += 25.0*atmo.ClearFactor*(1.0-smoothstep(0.82,1.0,r2))*(0.65+0.35*sqrt(saturate(1.0-r2)));
    }
    float masser, secunda;
    color += EvalMoonDisk(dir, atmo.MasserDirection, atmo.MasserAngularRadius, atmo.MasserIntensity, atmo.MasserColor, atmo.SunDirection, masser);
    color += EvalMoonDisk(dir, atmo.SecundaDirection, atmo.SecundaAngularRadius, atmo.SecundaIntensity, atmo.SecundaColor, atmo.SunDirection, secunda);
    float night = saturate((-atmo.SunDirection.z-0.02)/0.15)*atmo.StarIntensity*smoothstep(0.0,0.15,dir.z);
    if (night > 0.0 && max(masser,secunda) < 1.0) {
        float3 grid = dir*260.0;
        int3 cell = int3(floor(grid));
        float h = AtmoHash(cell, 17);
        if (h > 0.996) {
            float temperature = AtmoHash(cell, 1049);
            float3 starTint = lerp(float3(1,0.77,0.49), float3(0.74,0.85,1), temperature);
            float twinkle = 0.9 + 0.1*sin(atmo.Time*(1.0+2.0*temperature)+h*2500.0);
            float profile = 1.0-smoothstep(0.22,0.5,length(frac(grid)-0.5));
            // Max norm keeps a nonempty footprint where the sphere just clips a lattice cell.
            float3 f = abs(frac(grid)-0.5);
            profile = max(profile, 0.35*(1.0-smoothstep(0.32,0.5,max(f.x,max(f.y,f.z)))));
            color += starTint*(lerp(0.15,0.6,saturate((h-0.996)/0.004))*twinkle*profile*night*(1.0-max(masser,secunda)));
        }
    }
    return ToWorkingSpace(color * viewT, atmo.EnableACEScg);
}
#endif
