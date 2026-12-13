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

// Disk-local terrain stays fixed while the phase and sky orientation change.
float LunarNoise(float2 p)
{
    int2 cell = int2(floor(p));
    float2 f = frac(p);
    f = f*f*(3.0-2.0*f);
    return lerp(lerp(AtmoHash(int3(cell,0),37), AtmoHash(int3(cell+int2(1,0),0),37), f.x),
                lerp(AtmoHash(int3(cell+int2(0,1),0),37), AtmoHash(int3(cell+1,0),37), f.x), f.y);
}

float3 EvalMoonDisk(float3 dir, float3 moon, float radius, float intensity, float3 color,
    float phase, uint texID, float texGain, float3 texTint, out float coverage)
{
    coverage = 0.0;
    if (intensity <= 0.0 || dot(dir, moon) <= cos(radius)) return 0.0;
    float3 axis = abs(moon.z) < 0.9999 ? float3(0,0,1) : float3(1,0,0);
    float3 tangent = normalize(cross(axis, moon));
    float3 bitangent = cross(moon, tangent);
    float2 xy = float2(dot(dir,tangent), dot(dir,bitangent))/sin(radius);
    float r2 = dot(xy,xy);
    // [remake] Crisp but anti-aliased limb instead of a soft 6% fade.
    coverage = 1.0-smoothstep(0.985,1.0,r2);
    float z = sqrt(saturate(1.0-r2));

    // The light intensity already includes phase. Undo it for the visible surface so the
    // crescent area, not a second dimmer, controls the flux.
    const float phaseWeight = max(0.25, 1.0-abs(atan2(sin(phase), cos(phase)))/kAtmoPI);

#if defined(CERT_MOON_TEXTURES)
    // [remake] Native Skyrim moon texture: the authored DDS already contains the crater field,
    // the maria and the phase mask, so the disk is sampled directly instead of synthesised.
    if (texID != 0xFFFFu)
    {
        Texture2D<float4> moonTex = Textures[NonUniformResourceIndex(texID)];
        float2 moonUV = saturate(xy*0.5 + 0.5);
        moonUV.y = 1.0 - moonUV.y; // disk-local Y points down, DDS V points up
        const float4 tap = moonTex.SampleLevel(ClampSampler, moonUV, 0.0f);
        // [remake] Premultiply by the authored alpha: outside the drawn disk the DDS carries
        // compression garbage, and the unlit half must stay black (stars are hidden by coverage,
        // not by a grey fill that read as a flat disc).
        const float3 texColor = pow(max(tap.rgb, 0.0f), 2.2f)*tap.a;
        // [remake] Saturating per-moon tint keeps Masser deep red through AgX instead of bleaching
        // it pink, while Secunda stays silver-ochre.
        float3 disc = texColor*texTint*(texGain*intensity/phaseWeight);
        return disc*coverage*smoothstep(0.0,0.05,dir.z);
    }
#endif
    float ndl = z*cos(phase) - xy.x*sin(phase);
    float lit = smoothstep(-0.035,0.035,ndl) * sqrt(saturate(ndl));
    float2 uv = xy/(1.0+z) + radius*139.0;
    float terrain = 0.52*LunarNoise(uv*6.0)+0.28*LunarNoise(uv*15.0)
                  + 0.14*LunarNoise(uv*39.0)+0.06*LunarNoise(uv*91.0);

    // [remake] Procedural crater field: two Voronoi-style octaves, dark floors with bright rims.
    float craters = 1.0;
    [unroll]
    for (int octave = 0; octave < 2; ++octave)
    {
        const float scale = octave == 0 ? 9.0 : 22.0;
        const float2 p = uv * scale;
        const int2 cell = int2(floor(p));
        const float2 f = frac(p) - 0.5;
        const float2 feature = float2(AtmoHash(int3(cell,0),61u+(uint)octave),
                                      AtmoHash(int3(cell,0),79u+(uint)octave)) - 0.5;
        const float d = length(f - feature*0.7);
        const float floorMask = 1.0 - smoothstep(0.05,0.22,d);
        const float rim = smoothstep(0.02,0.0,abs(d-0.30));
        craters *= (1.0 - 0.35*floorMask + 0.22*rim);
    }
    terrain = saturate(terrain*craters);

    const float maria = lerp(0.38,1.0,smoothstep(0.32,0.62,terrain));
    const float limb = lerp(0.75,1.0,sqrt(z));
    // [remake] No emission on the unlit side, even without the native texture.
    return color * texTint * (5.5*intensity/phaseWeight * lit * maria * limb * coverage
                    * smoothstep(0.0,0.05,dir.z));
}

// [remake] Cube-face parametrisation: stars live on a 2D grid per face, so no 3D voxel
// boundary can ever cull them and the density stays uniform across the whole sky.
void StarCubeFace(float3 ray, out int face, out float2 uv)
{
    const float3 a = abs(ray);
    if (a.x >= a.y && a.x >= a.z)
    {
        face = ray.x > 0.0 ? 0 : 1;
        uv = float2(ray.y,ray.z)/a.x*0.5 + 0.5;
    }
    else if (a.y >= a.z)
    {
        face = ray.y > 0.0 ? 2 : 3;
        uv = float2(ray.x,ray.z)/a.y*0.5 + 0.5;
    }
    else
    {
        face = ray.z > 0.0 ? 4 : 5;
        uv = float2(ray.x,ray.y)/a.z*0.5 + 0.5;
    }
}

float3 StarFaceDir(int face, float2 uv)
{
    const float2 s = uv*2.0 - 1.0;
    float3 d;
    if (face < 2)      d = float3(face == 0 ? 1.0 : -1.0, s.x, s.y);
    else if (face < 4) d = float3(s.x, face == 2 ? 1.0 : -1.0, s.y);
    else               d = float3(s.x, s.y, face == 4 ? 1.0 : -1.0);
    return normalize(d);
}

// [remake] Use chord distance to resolve angles below the precision of acos(dot()).
float3 SampleStarLayer(float3 ray, int face, float2 uvFace, float grid, float occupancy,
    uint seed, float angularRadius, float brightnessPower, float time, float twinkleAmp)
{
    const float2 cellUv = uvFace*grid;
    const int2 cell = int2(floor(cellUv));
    // [remake] Correct the density per solid angle at cube edges. Keep the
    // decision constant over the entire cell as the sky rotates.
    const float2 plane = (float2(cell)+0.5)*(2.0/grid)-1.0;
    const float invLen = rsqrt(1.0+dot(plane,plane));
    const int3 key = int3(cell,face);
    const float h = AtmoHash(key,seed);
    if (h >= occupancy*invLen*invLen*invLen) return 0.0;

    // [remake] Leave room for the point spread inside each cell.
    const float2 jitter = 0.18 + 0.64*float2(AtmoHash(key,seed+7u),AtmoHash(key,seed+13u));
    const float3 starDir = StarFaceDir(face,(float2(cell)+jitter)/grid);
    const float3 delta = ray-starDir;
    const float r = max(angularRadius,0.00020);
    const float d2 = dot(delta,delta)/(r*r);
    const float magnitude = pow(AtmoHash(key,seed+47u),brightnessPower);
    const float halo = angularRadius > 0.0004 ? smoothstep(0.45,0.98,magnitude) : 0.0;
    if (d2 > 14.0+50.0*halo) return 0.0;

    // [remake] Cool white cores, a few warm stars and blue-violet wings
    // confined to the brightest points. No diffuse sky pedestal.
    const float temp = AtmoHash(key,seed+31u);
    const float3 tint = temp < 0.09 ? float3(1.0,0.69,0.47)
        : lerp(float3(0.91,0.96,1.0),float3(0.38,0.62,1.0),temp);
    const float twinkle = 1.0 + twinkleAmp*sin(time*(1.0+temp)+h*2500.0);
    const float3 core = tint*(0.058+1.6*magnitude)*exp2(-d2);
    const float3 wings = float3(0.16,0.095,1.0)*0.12*halo*exp2(-d2*0.14);
    return (core+wings)*twinkle;
}

float3 StarField(float3 dir, float angle, float time)
{
    // Rotate about the celestial pole at 58 degrees north.
    const float3 pole = float3(0,0.529919,0.848048);
    float sn, cs;
    sincos(angle,sn,cs);
    const float3 ray = dir*cs + cross(pole,dir)*sn + pole*dot(pole,dir)*(1.0-cs);

    int face; float2 uvFace;
    StarCubeFace(ray,face,uvFace);

    // [remake] Three populations share the same rotating sky. The galactic
    // plane changes the number of faint stars without adding a grey band.
    const float twinkle = lerp(0.12,0.025,saturate(dir.z));
    const float gal = dot(ray,normalize(float3(0.45,-0.35,0.82)));
    const float band = exp2(-gal*gal*14.0);
    float3 color = SampleStarLayer(ray,face,uvFace,84.0,0.070,17u,0.00053,5.0,time,twinkle);
    color += 0.46*SampleStarLayer(ray,face,uvFace,186.0,0.12,91u,0.00036,6.0,time,twinkle);
    color += 0.16*SampleStarLayer(ray,face,uvFace,360.0,0.16,181u,0.00027,7.0,time,twinkle)
           * lerp(0.52,1.0,band);

    // [remake] A double open cluster. Angular distances keep the group fixed
    // on the celestial sphere, including in reflected views.
    const float3 da = ray-normalize(float3(0.71,0.29,0.68));
    const float3 db = ray-normalize(float3(0.78,0.27,0.56));
    const float dist2 = min(dot(da,da),dot(db,db));
    if (dist2 < 0.16)
    {
        const float envelope = (0.85*exp2(-dist2*1450.0)+0.15*exp2(-dist2*46.0))
                             * (1.0-smoothstep(0.10,0.16,dist2));
        color += float3(0.32,0.48,0.78)*envelope
               * SampleStarLayer(ray,face,uvFace,620.0,0.82,317u,0.00024,4.0,time,twinkle);
    }
    return color;
}

// [remake] Relative Lazarev energy deposition, 80..300 km at 5 km intervals.
// Lawlor & Genetti (2011), section 2.1, with US Standard Atmosphere 1976 densities.
// Columns integrate log-normal weights at 10, 3.2 and 1.25 keV over 1..20 keV.
// They represent energy populations, not RGB or absolute photometric units.
static const float3 kAuroraDeposition[45] = {
    float3(0.0000000,0.0000000,0.0000000),
    float3(0.0000000,0.0000000,0.0000000),
    float3(0.0000223,0.0000000,0.0000000),
    float3(0.1692027,0.0002083,0.0000000),
    float3(0.9861906,0.0174834,0.0000000),
    float3(1.0000000,0.2422071,0.0000096),
    float3(0.4934507,0.7957057,0.0017098),
    float3(0.2015240,1.0000000,0.0327348),
    float3(0.0938928,0.8367643,0.1699467),
    float3(0.0504120,0.5938629,0.4320787),
    float3(0.0301281,0.3963568,0.7207037),
    float3(0.0194747,0.2618701,0.9254424),
    float3(0.0132997,0.1751485,1.0000000),
    float3(0.0094616,0.1199850,0.9613757),
    float3(0.0069502,0.0846101,0.8496932),
    float3(0.0052386,0.0614347,0.7069639),
    float3(0.0040327,0.0458283,0.5651631),
    float3(0.0031579,0.0349891,0.4412024),
    float3(0.0025099,0.0272573,0.3408124),
    float3(0.0020209,0.0216021,0.2629958),
    float3(0.0016458,0.0173701,0.2040683),
    float3(0.0013535,0.0141381,0.1598840),
    float3(0.0011229,0.0116275,0.1267939),
    float3(0.0009388,0.0096481,0.1018673),
    float3(0.0007904,0.0080689,0.0829077),
    float3(0.0006696,0.0067947,0.0682884),
    float3(0.0005706,0.0057578,0.0568594),
    float3(0.0004887,0.0049064,0.0477877),
    float3(0.0004206,0.0042023,0.0404876),
    float3(0.0003635,0.0036155,0.0345342),
    float3(0.0003153,0.0031236,0.0296265),
    float3(0.0002746,0.0027096,0.0255479),
    float3(0.0002400,0.0023592,0.0221297),
    float3(0.0002104,0.0020613,0.0192457),
    float3(0.0001850,0.0018069,0.0167982),
    float3(0.0001631,0.0015886,0.0147096),
    float3(0.0001442,0.0014006,0.0129189),
    float3(0.0001278,0.0012380,0.0113769),
    float3(0.0001135,0.0010969,0.0100441),
    float3(0.0001010,0.0009741,0.0088888),
    float3(0.0000901,0.0008670,0.0078842),
    float3(0.0000805,0.0007732,0.0070080),
    float3(0.0000720,0.0006908,0.0062414),
    float3(0.0000646,0.0006183,0.0055694),
    float3(0.0000580,0.0005543,0.0049781)
};

float3 AuroraDeposit(float heightKm)
{
    const float coord = clamp((heightKm-80.0)*0.2,0.0,44.0);
    const int i = min((int)coord,43);
    const float f = coord-i;
    const float3 a = kAuroraDeposition[max(i-1,0)];
    const float3 b = kAuroraDeposition[i];
    const float3 c = kAuroraDeposition[i+1];
    const float3 d = kAuroraDeposition[min(i+2,44)];
    const float3 v = b+0.5*f*((c-a)+f*((2*a-5*b+4*c-d)+f*(3*(b-c)+d-a)));
    return clamp(v,min(b,c),max(b,c));
}

// [remake] Footprint in a magnetic tangent plane, kilometres east and north.
// Each fold has a fixed physical location independent of the view direction.
// [remake] Each arc has a nightly wavelength, bend amplitude and two fold phases.
// The maximum displacement is 38 + 14 + 4 km, leaving room for the 6 km skirt.
float AuroraOffset(float2 p, float phase, float4 shape)
{
    const float x = p.x*shape.x + 7.0*phase;
    const float bend = sin(0.030*x + phase);
    const float curl = sin(0.078*x - 0.63*phase + 1.7*bend + shape.z);
    return p.y - (shape.y*bend + 14.0*curl + 4.0*sin(0.165*x+curl+phase+shape.w));
}

// [remake] Average a compact parabolic density across a ray segment.
// Clipping before integration prevents thin folds from falling between samples.
float AuroraSegment(float a, float b, out float sampleT)
{
    float lo = clamp(min(a,b),-1.0,1.0);
    float hi = clamp(max(a,b),-1.0,1.0);
    float span = abs(a-b);
    float mid = 0.5*(lo+hi);
    float halfWidth = 0.5*(hi-lo);
    float density = max(0.0,1.0-mid*mid-halfWidth*halfWidth/3.0);
    sampleT = 0.5;
    if (span < 1e-4) return density;
    float mean = mid - (2.0/3.0)*mid*halfWidth*halfWidth/max(density,1e-6);
    sampleT = saturate((mean-a)/(b-a));
    return density*(hi-lo)/span;
}

// [remake] Approximate line integral of optically thin emission in two finite arcs.
// The local field tilts equatorward with height. Map each sample back to 114 km.
float3 EvalAurora(float3 dir, AtmosphereData atmo, float night)
{
    if (night <= 0.0 || atmo.AuroraIntensity <= 0.0 || dir.z <= 0.02) return 0.0;
    const float tilt = 0.16;
    const float northRate = dir.y + tilt*dir.z;
    if (northRate <= 0.0) return 0.0;
    const float2 slope = dir.xz / northRate;
    const float origin = tilt*(114.0-atmo.CameraHeightKm);
    const float time = atmo.Time*0.055;
    float3 sum = 0.0;
    [unroll]
    for (int ribbon = 0; ribbon < 2; ++ribbon)
    {
        const float lane = (float)ribbon;
        // [remake] Independent, deterministic layout per night and arc. No frame or
        // camera coordinates in the key, so reflections see the same folds.
        const int3 key = int3(int(atmo.AuroraNight),ribbon,0);
        const float4 shape = float4(
            lerp(0.82,1.14,AtmoHash(key,401u)),
            lerp(26.0,38.0,AtmoHash(key,409u)),
            2.0*kAtmoPI*AtmoHash(key,419u),
            2.0*kAtmoPI*AtmoHash(key,421u));
        const float axis = 229.0+115.0*lane + 24.0*(AtmoHash(key,431u)-0.5);
        const float east = lerp(84.0,-56.0,lane) + 60.0*(AtmoHash(key,433u)-0.5);
        const float extent = lerp(184.0,156.0,lane)*lerp(0.90,1.08,AtmoHash(key,439u));
        const float phase = lerp(time,5.3-0.60*time,lane) + 2.0*kAtmoPI*AtmoHash(key,443u);
        const float start = axis+origin-64.0;
        const float end = axis+origin+64.0;
        if (start*slope.y+atmo.CameraHeightKm > 300.0 ||
            abs(start*slope.x) > extent+abs(east)) continue;

        // [remake] Thin structured arc plus a wider, weaker precipitation region.
        // Integrate both along the same ray. Skip segments outside the outer sheet.
        const float coreRadius = 0.85+0.25*lane;
        const float skirtRadius = 5.0+lane;
        const int steps = 96; // [remake] finer line integration removes visible breaks in vertical rays
        const float stepKm = (end-start)/steps;
        float prev = AuroraOffset(float2(start*slope.x,-64.0),phase,shape); // [remake]
        float3 column = 0.0;
        [loop]
        for (int i = 0; i < steps; ++i)
        {
            const float edge = start+(i+1)*stepKm;
            const float a = prev;
            const float b = AuroraOffset(float2(edge*slope.x,edge-start-64.0),phase,shape); // [remake]
            prev = b;
            if (min(a,b) >= skirtRadius || max(a,b) <= -skirtRadius) continue;

            float coreT, skirtT;
            const float core = AuroraSegment(a/coreRadius,b/coreRadius,coreT)/coreRadius;
            const float skirt = AuroraSegment(a/skirtRadius,b/skirtRadius,skirtT)/skirtRadius;
            const float dist = (edge-(1.0-coreT)*stepKm)/northRate;
            const float3 p = dir*dist;
            const float radial = kPlanetRadiusKm+atmo.CameraHeightKm+p.z;
            const float h = sqrt(radial*radial+dot(p.xy,p.xy))-kPlanetRadiusKm;
            const float fade = 1.0-smoothstep(0.46,1.0,abs(p.x-east)/extent);
            // [remake] Clip the core and the wide skirt at their own sample heights.
            // The old shared core-height test discarded valid skirt segments and left sticks.
            const float coreWeight = (core > 0.0 && fade > 0.0 && h >= 76.0 && h <= 300.0)
                ? fade*(1.0-smoothstep(240.0,295.0,h)) : 0.0;

            // [remake] A field line keeps the same precipitation pattern over its
            // entire height. Drift and shear act only in the footprint plane.
            const float x = p.x+12.0*phase;
            const float patch = LunarNoise(float2(x*0.025,phase));
            const float warp = LunarNoise(float2(x*0.070,phase*1.6));
            const float u = x+2.6*warp;
            const float coarse = LunarNoise(float2(u*0.29,phase*2.7));
            const float fine = LunarNoise(float2(u*0.76,phase*3.1));
            const float beam = smoothstep(0.18,0.90,0.60*coarse+0.40*fine);
            const float flux = (0.32+1.25*patch*patch)*(0.12+2.85*beam*beam);
            const float3 deposit = AuroraDeposit(h);
            const float skirtDist = (edge-(1.0-skirtT)*stepKm)/northRate;
            const float skirtH = h+(skirtDist-dist)*(dir.z+dist/kPlanetRadiusKm);
            const float3 skirtP = dir*skirtDist;
            const float skirtFade = 1.0-smoothstep(0.46,1.0,abs(skirtP.x-east)/extent);
            const float skirtWeight = (skirt > 0.0 && skirtFade > 0.0 && skirtH >= 76.0 && skirtH <= 300.0)
                ? skirtFade*(1.0-smoothstep(240.0,295.0,skirtH)) : 0.0;
            if (coreWeight <= 0.0 && skirtWeight <= 0.0) continue;
            const float3 base = AuroraDeposit(skirtH);
            // [remake] Use separate linear RGB responses for the energy populations.
            // Vary the spectral mix across folds, keeping each field line coherent.
            const float hard = smoothstep(0.20,0.82,patch);
            const float soft = 1.0-hard;
            const float3 greenO = float3(0.055,1.0,0.205);
            const float3 blueN = float3(0.085,0.24,1.0);
            const float3 violetN = float3(0.78,0.055,1.0);
            const float3 redO = float3(1.0,0.042,0.095);

            // [remake] Green cores and cooler upper rays. Hard precipitation
            // excites a pink-violet lower fringe inside the broader soft foot.
            const float3 middle = greenO + blueN*(0.045+0.12*soft);
            const float3 upper = greenO*0.39 + blueN*(0.22+0.36*soft);
            const float3 fringe = violetN*(0.16+0.34*hard);
            const float3 shafts = middle*deposit.y + upper*deposit.z + fringe*deposit.x;
            const float3 foot = (greenO*0.14+violetN*(0.22+0.34*hard))*base.x
                              + greenO*0.16*base.y;

            // [remake] Approximate the longer-lived oxygen glow with the wide
            // footprint only. Suppress it at low altitude and avoid a hard rim.
            const float high = smoothstep(140.0,205.0,skirtH);
            const float afterglow = high*base.z*(0.68+0.88*soft);
            column += coreWeight*core*flux*shafts
                    + skirtWeight*skirt*((0.45+0.55*patch)*foot+redO*afterglow); // [remake] continuous wide curtain
        }
        sum += column*(stepKm/northRate)*lerp(1.0,0.48,lane);
    }
    return sum*(0.104*atmo.AuroraIntensity*night);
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
    // [remake] Keep red crater contrast under the display transform.
    float masser, secunda;
    color += EvalMoonDisk(dir, atmo.MasserDirection, atmo.MasserAngularRadius, atmo.MasserIntensity, atmo.MasserColor, atmo.MasserPhase, atmo.MasserTexID, 1.32, float3(1.18,0.34,0.25), masser);
    color += EvalMoonDisk(dir, atmo.SecundaDirection, atmo.SecundaAngularRadius, atmo.SecundaIntensity, atmo.SecundaColor, atmo.SecundaPhase, atmo.SecundaTexID, 1.45, float3(1.0,0.98,0.94), secunda);
    float night = saturate((-atmo.SunDirection.z-0.02)/0.15)*atmo.StarIntensity*smoothstep(0.0,0.15,dir.z);
    if (night > 0.0 && max(masser,secunda) < 1.0)
    {
        color += StarField(dir,atmo.StarAngle,atmo.Time)*night*(1.0-masser)*(1.0-secunda);
    }
    // [remake] Atmospheric emission is in front of both moons. Only stars use disc coverage.
    if (night > 0.0 && atmo.AuroraIntensity > 0.0)
        color += EvalAurora(dir,atmo,night);
    return ToWorkingSpace(color * viewT, atmo.EnableACEScg);
}
#endif
