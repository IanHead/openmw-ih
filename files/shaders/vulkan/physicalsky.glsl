#ifndef PHYSICAL_SKY_GLSL
#define PHYSICAL_SKY_GLSL
// Physical sky shading (Render::PhysicalSkyFrame), ported from VAIO in
// Rafael's Shader Pack (GPLv3): the sky colour from the sky-view table that
// skyview.comp computes each frame, the sun disc, the star map and the moons
// Masser and Secunda. Needs framestate.glsl and the scene's push constants
// (fog.features, fog.viewUp).
#ifndef PHYSICAL_SKY_TABLES // (skyrays.comp has bindings of its own.)
layout(set = 2, binding = 18) uniform sampler2D skyViewLut;
layout(set = 2, binding = 19) uniform sampler2D skyStarMap;
layout(set = 2, binding = 20) uniform sampler2D skyMasser;
layout(set = 2, binding = 21) uniform sampler2D skySecunda;
// Clouds from photographs (skyclouds.glsl, bake_photo_sky.py). Whole-sky maps:
// A cumulus shade and opacity, broken shade and opacity; B overcast shade,
// storm shade, cirrus opacity, heavy cloud shade.
layout(set = 2, binding = 22) uniform sampler2D skyCloudMapA;
layout(set = 2, binding = 23) uniform sampler2D skyCloudMapB;
// Single clouds from the side: fair-weather shade and opacity, storm shade and
// opacity.
layout(set = 2, binding = 24) uniform sampler2D skyCloudSprites;
// The sun's rays between the clouds and the colour overhead (skyrays.glsl).
layout(set = 2, binding = 28) uniform sampler2D skyRays;
#endif

const float SKY_PI = 3.14159265358979323846;
const float SKY_PI_2 = 6.28318530717958647692;
const float SKY_INV_PI = 0.31830988618379067154;

#ifndef PHYSICAL_SKY_TABLES
bool physicalSkyView()
{
    return (fog.features.x & 128u) != 0u && pointShadows.skySun.w > 0.0;
}

// World direction (z up) of a view-space direction in this view. The world's
// east and north are packed as an angle around its up (Render::packHeading).
vec3 physicalSkyWorldDirection(vec3 viewDirection)
{
    vec3 up = fog.viewUp.xyz;
    vec3 right = normalize(up.x * up.x < 0.8 ? vec3(0.0, up.z, -up.y) : vec3(-up.z, 0.0, up.x));
    vec2 heading = uintBitsToFloat(fog.features.zw);
    float size = dot(heading, heading);
    bool mirrored = size > 2.0;
    heading *= mirrored ? 0.5 : 1.0;
    vec3 east = right * heading.x + cross(up, right) * heading.y;
    vec3 north = mirrored ? cross(east, up) : cross(up, east);
    return vec3(dot(viewDirection, east), dot(viewDirection, north), dot(viewDirection, up));
}

#endif

// The ACES code here was originally written by Stephen Hill (@self_shadow),
// who deserves all credit for coming up with this fit and implementing it.
vec3 skyAcesFitted(vec3 color)
{
    // sRGB => XYZ => D65_2_D60 => AP1 => RRT_SAT
    const mat3 inputMatrix = mat3(0.59719, 0.07600, 0.02840, 0.35458, 0.90834, 0.13383, 0.04823, 0.01566, 0.83777);
    // ODT_SAT => XYZ => D60_2_D65 => sRGB
    const mat3 outputMatrix
        = mat3(1.60475, -0.10208, -0.00327, -0.53108, 1.10813, -0.07276, -0.07367, -0.00605, 1.07602);
    color = inputMatrix * color;
    vec3 a = color * (color + 0.0245786) - 0.000090537;
    vec3 b = color * (0.983729 * color + 0.4329510) + 0.238081;
    return clamp(outputMatrix * (a / b), 0.0, 1.0);
}

vec3 skyColorFromLut(vec2 uv)
{
    vec3 color = skyAcesFitted(texture(skyViewLut, uv).rgb * pointShadows.skySun.w);
    return clamp(sqrt(color), 0.0, 1.0);
}

float skyAzimuth(vec2 xy)
{
    return atan(xy.y, abs(xy.x) < 0.0001 ? abs(xy.x) + 0.0001 : xy.x);
}

// The sky behind a unit world direction; horizonZ lifts it by the eye height.
vec3 physicalSkyBackground(vec3 direction, float horizonZ)
{
    float u = fract(skyAzimuth(direction.xy) * SKY_INV_PI * 0.5);
    float v = sqrt(asin(clamp(horizonZ, 0.0, 1.0)) * SKY_INV_PI * 2.0);
    return skyColorFromLut(vec2(u, v));
}

vec3 skyHorizonDirection(vec3 direction)
{
    return normalize(vec3(direction.xy, direction.z + pointShadows.skyFloor.w));
}

#ifndef PHYSICAL_SKY_TABLES
// The sky straight overhead: physicalSkyBackground, once a frame (skyrays.comp).
vec3 physicalSkyZenith()
{
    return texelFetch(skyRays, ivec2(0, 32), 0).rgb;
}

// Distance fog colour: the sky behind the fragment, so fogged geometry meets
// the sky without a seam.
vec3 physicalSkyFogColor(vec3 viewPosition)
{
    vec3 direction = normalize(physicalSkyWorldDirection(viewPosition));
    return max(pointShadows.skyFloor.rgb, physicalSkyBackground(direction, skyHorizonDirection(direction).z));
}

#endif

float skyHenyeyGreenstein(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = 1.0 + g2 - 2.0 * g * cosTheta;
    return (1.0 - g2) / (4.0 * SKY_PI * denom * sqrt(denom));
}

float skyPow5(float x)
{
    float x2 = x * x;
    return x2 * x2 * x;
}

float skyOrenNayar(float alpha, float NdotL, float NdotV, float LdotV)
{
    alpha = 0.70710678118 * atan(alpha);
    alpha *= alpha;
    float s = LdotV - NdotL * NdotV;
    float t = (s <= 0.0) ? 1.0 : max(NdotL, NdotV);
    float A = 1.0 - 0.5 * (alpha / (alpha + 0.33)) + 0.17 * (alpha / (alpha + 0.13));
    float B = 0.45 * (alpha / (alpha + 0.09));
    return A + B * s / t;
}

float skyTrowbridgeReitz(float alpha, float NdotH)
{
    float alpha2 = alpha * alpha;
    float denom = (NdotH * NdotH) * (alpha2 - 1.0) + 1.0;
    denom *= denom;
    return alpha2 / denom;
}

#ifndef PHYSICAL_SKY_TABLES
// The sky dome: direction is the world direction of the dome fragment.
vec3 physicalSkyColor(vec3 direction, vec2 fragCoord)
{
    vec3 d = normalize(direction);
    vec3 sunPos = pointShadows.skySun.xyz;
    vec3 horizonDir = skyHorizonDirection(d);
    vec3 skyColor = physicalSkyBackground(d, horizonDir.z);
    vec3 color = skyColor;

    // Sun disc. VAIO measures it on screen in screen widths; skyMoons.w is
    // the window's 1 / (2 tan(half the horizontal field of view)).
    float sunCos = dot(d, sunPos);
    float sunDistance = tan(acos(clamp(sunCos, 0.0, 1.0))) * pointShadows.skyMoons.w;
    float sunFactor = step(0.0, sunCos) * exp2(0.01 - sunDistance);
    sunFactor = clamp((sunFactor - 0.998) * 1700.0, 0.0, 1000.0);
    if (sunFactor > 0.0)
        color = clamp(mix(color, vec3(1.99, 1.45, 1.1), sunFactor * smoothstep(0.0, 0.15, d.z)), 0.0, 1.1);

    vec3 lightDir = sunPos;
    if (lightDir.z < 0.0)
    {
        lightDir.y -= lightDir.z * 0.8;
        lightDir = normalize(lightDir);
    }

    // Stars, turned by the latitude and the time of day.
    float latitudeCos = pointShadows.skyStars.y, latitudeSin = pointShadows.skyStars.z;
    vec3 rotated = vec3(d.x, latitudeCos * d.y - latitudeSin * d.z, latitudeSin * d.y + latitudeCos * d.z);
    vec2 uv;
    uv.x = -(skyAzimuth(rotated.xy) * SKY_INV_PI * 0.5 + pointShadows.skyStars.w);
    uv.y = asin(clamp(rotated.z, -1.0, 1.0)) / SKY_PI + 0.5;
    vec3 floorColor = pointShadows.skyFloor.rgb;
    color = max(floorColor,
        max(color, pointShadows.skyStars.x * texture(skyStarMap, uv).rgb * smoothstep(0.0, 0.15, horizonDir.z)));

    // Secunda (fast) and Masser (slow).
    float fastDay = pointShadows.skyMoons.x;
    float slowDay = pointShadows.skyMoons.y;
    vec2 orbits[2];
    orbits[0] = vec2(fastDay + SKY_PI + 0.1, sin(fastDay) * 0.8);
    orbits[1] = vec2(-slowDay - 0.1, sin(slowDay) * 1.1);
    float horizonFactorBase = clamp(abs(d.z) * 0.6 * SKY_PI, 0.0, 1.0);
    for (int i = 0; i < 2; i++)
    {
        vec3 moonPos = vec3(cos(orbits[i].y) * cos(orbits[i].x), cos(orbits[i].y) * sin(orbits[i].x),
                           sin(orbits[i].y))
            * pointShadows.skyMoons.z;
        float moonDist = length(moonPos);
        if (dot(moonPos, d) <= 0.0)
            continue;
        for (int j = i; j < 2; j++)
        {
            float moonRadius = (j == 0) ? 150.0 : (i == 0) ? 12.0 : 30.0;
            vec3 a = -moonPos;
            float b = dot(a, d);
            float c = dot(a, a) - moonRadius * moonRadius;
            float h = b * b - c;
            if (h < 0.0)
                continue;
            if (j == 0)
            {
                vec3 moonScatter = vec3(0.085, 0.075, 0.065) * skyHenyeyGreenstein(dot(d, moonPos / moonDist), 0.68);
                moonScatter = clamp(moonScatter * sqrt(sqrt(abs(moonPos.z / moonDist))), 0.0, 1.0);
                floorColor = max(moonScatter, floorColor);
                color = max(moonScatter, color);
                continue;
            }
            vec3 projectedPos = (-b - sqrt(h)) * d;
            vec3 moonNormal = normalize(projectedPos - moonPos);
            vec2 moonUv;
            moonUv.x = skyAzimuth(moonNormal.xy) * SKY_INV_PI * 0.5;
            moonUv.y = asin(clamp(moonNormal.z, -1.0, 1.0)) / (SKY_PI * 0.5) * 0.5 + 0.5;
            vec3 surface;
            if (i == 0)
            {
                moonUv.x -= fastDay / SKY_PI_2 - 0.85;
                surface = texture(skySecunda, moonUv).rgb;
            }
            else
            {
                moonUv.x += slowDay / SKY_PI_2 - 0.25;
                surface = texture(skyMasser, moonUv).rgb;
            }

            float NdotL = clamp(dot(lightDir, moonNormal), 0.0, 1.0);
            vec3 H = normalize(lightDir - d);
            const float roughness = 0.775;
            const float alpha = roughness * roughness;
            float NdotV = abs(dot(moonNormal, -d));
            float VdotH = dot(-d, H);
            float NdotH = max(dot(moonNormal, H), 0.0);
            vec3 ks = vec3(0.035) + (vec3(1.0) - vec3(0.035)) * skyPow5(1.0 - VdotH);
            vec3 kd = (1.0 - ks) * skyOrenNayar(alpha, NdotL, NdotV, dot(lightDir, -d));
            float D = skyTrowbridgeReitz(alpha, NdotH);
            float denom = 2.0 * mix(2.0 * NdotL * NdotV, NdotL + NdotV, alpha);
            float specularBRDF = D / max(denom, 1e-4);
            surface = kd * surface + ks * specularBRDF;

            if (horizonFactorBase < 1.0)
            {
                float horizonFactor = horizonFactorBase;
                if (i == 1)
                    horizonFactor = clamp(horizonFactor + 0.5, 0.0, 1.0);
                horizonFactor = 1.0 - horizonFactor;
                horizonFactor *= smoothstep(0.2, -0.1, sunPos.z);
                surface.g -= horizonFactor * horizonFactor;
                surface.b -= horizonFactor * 1.5;
                surface = clamp(surface, 0.0, 1.0);
            }

            surface += skyColor * 0.25; // ambient after scattering

            float edgeFactor = smoothstep(0.0, 0.25, dot(moonNormal, -d));
            surface = mix(color, surface, edgeFactor);
            color = max(floorColor, mix(skyColor * (1.0 - sunFactor), surface, NdotL * smoothstep(0.0, 0.12, horizonDir.z)));
            if (edgeFactor > 0.25)
                i = 2; // don't draw the other moon where they overlap
        }
    }

    // Dithering against banding in the 8-bit scene colour.
    float noise = fract(52.9829189 * fract(0.06711056 * fragCoord.x + 0.00583715 * fragCoord.y)) * 2.0 - 1.0;
    noise *= pointShadows.skyExtra.x;
    return color + vec3(noise, -noise, noise);
}
#endif
#endif
