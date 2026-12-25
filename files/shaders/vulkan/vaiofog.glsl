#ifndef VAIO_FOG_GLSL
#define VAIO_FOG_GLSL
// Distance and atmospheric fog of the physical sky, ported from VAIO's
// CalculateFog (Rafael's Shader Pack, GPLv3). Height fog falling off
// exponentially above the eye, scaled by the weather (VAIO's dynamic fog
// adjustment: Foggy, Rain, Ashstorm and Blizzard thicken it, low sun adds
// haze), with VAIO's distance response (optical depth grows as distance^0.6).
//
// VAIO marches 16 steps through 3D noise for drifting wisps and then varies
// the result with a 2D "stamp". This port integrates the same density with the
// mean noise VAIO itself uses past its 8192-unit march (0.333), so it needs no
// textures; the wisps are a later step.
//
// Needs physicalsky.glsl (framestate.glsl). pointShadows.skyExtra: y weather
// fog adjustment factor, z atmospheric fog density, w eye height (world units).

// A sky direction at or below the (eye-height dipped) horizon, lifted to just
// above it, so the sky stays continuous where nothing is drawn below it.
vec3 physicalSkyAboveHorizon(vec3 direction)
{
    const float lowest = 0.01; // sine of the lowest elevation above the horizon
    float dip = pointShadows.skyFloor.w;
    float horizontal = max(length(direction.xy), 1e-4);
    float z = max(direction.z + dip, lowest * horizontal) - dip;
    return normalize(vec3(direction.xy, z));
}

// Under a full cloud cover the sky behind the clouds is grey and darker
// than the clear-sky table: greyed and dimmed by the weather's overcast
// dimming (pointShadows.skyClouds2.w). Less so towards the sun: the bright
// day sky still glows behind and around the clouds there.
vec3 skyOvercast(vec3 color, vec3 direction)
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    // (A wide, strong glow read as a white disc filling fog and storms.)
    float glow = smoothstep(0.8, 0.995, dot(direction, sun)) * smoothstep(-0.05, 0.1, sun.z);
    float dim = pointShadows.skyClouds2.w * (1.0 - 0.4 * glow);
    float luminance = dot(color, vec3(0.2126, 0.7152, 0.0722));
    vec3 result = mix(color, vec3(luminance) * 0.6, dim);
    // Greying keeps the clear sky's brightness, and a low sun's glow is many
    // times the rest of the sky: under cloud it read as a white disc. Above
    // 1.4 times the greyed zenith, brightness is compressed softly, so the glow
    // stays but cannot blow out.
    float overcast = pointShadows.skyClouds2.w;
    if (overcast > 0.0)
    {
        float zenith = dot(physicalSkyZenith(), vec3(0.2126, 0.7152, 0.0722));
        float knee = max(1.4 * zenith * mix(1.0, 0.6, overcast), 0.05);
        float level = dot(result, vec3(0.2126, 0.7152, 0.0722));
        float excess = max(level - knee, 0.0);
        float capped = level - excess + excess / (1.0 + 4.0 * excess);
        result *= mix(1.0, capped / max(level, 1e-4), smoothstep(0.0, 0.3, overcast));
    }
    return result;
}

// The sky's haze colour in a unit world direction (physicalSkyFogColor for a
// direction rather than a view position).
vec3 physicalSkyHaze(vec3 direction)
{
    return skyOvercast(max(pointShadows.skyFloor.rgb, physicalSkyBackground(direction, skyHorizonDirection(direction).z)),
        direction);
}

// The same haze without the glow around the sun: the sky at the same height, no
// nearer to the sun than some 75 degrees.
vec3 physicalSkyCalmHaze(vec3 direction)
{
    const float nearest = 0.26;
    vec2 sun = pointShadows.skySun.xy, heading = direction.xy;
    float level = length(heading);
    sun /= max(length(sun), 1e-4);
    heading /= max(level, 1e-4);
    vec2 aside = vec2(-sun.y, sun.x);
    if (dot(heading, sun) > nearest)
        heading = nearest * sun + sqrt(1.0 - nearest * nearest) * (dot(heading, aside) < 0.0 ? -aside : aside);
    return physicalSkyHaze(vec3(heading * level, direction.z));
}

// The colour of the fog before a surface. The air glows around the sun only
// where much of it lies before the surface, or else the glow would show through
// near houses and hills that hide the sun. fogged: how much fog there is.
vec3 physicalSkyFogBefore(vec3 direction, float surfaceDistance, float fogEnd, float fogged)
{
    float open = max(1.0 - exp(-surfaceDistance / 25000.0), smoothstep(0.8, 1.0, fogged));
    if (fogEnd > 0.0)
        open = max(open, smoothstep(0.8 * fogEnd, fogEnd, surfaceDistance));
    return mix(physicalSkyCalmHaze(direction), physicalSkyHaze(direction), open);
}

const float VAIO_FOG_INTENSITY = 0.5; // VAIO FogIntensity
const float VAIO_FOG_EXPONENT = 0.6;
const float VAIO_FOG_FALLOFF = 0.00025; // per world unit of height
const float VAIO_FOG_MEAN_NOISE = 0.333;
const int VAIO_FOG_STEPS = 8;

// direction: unit world view direction. surfaceDistance: world units to the surface,
// ignored for the sky. fogEnd: the draw's fog end (VAIO's omw.fogFar), zero
// when unknown. Returns the fog amount, 0 clear to 1 opaque.
float vaioFogAmount(vec3 direction, float surfaceDistance, float fogEnd, bool sky)
{
    float eyeHeight = pointShadows.skyExtra.w;
    float adjustment = pointShadows.skyExtra.y;
    float fogDist = fogEnd > 0.0 ? min(fogEnd, 32768.0) : 32768.0;

    // The horizon dips with the eye height on a planet of Tamriel's size.
    vec3 horizonDir = normalize(vec3(direction.xy, direction.z + pointShadows.skyFloor.w));
    float rayLength = surfaceDistance;
    float intensity2 = VAIO_FOG_INTENSITY * VAIO_FOG_INTENSITY;
    float extinction = 1.77 * intensity2 * 9.7 / pow(fogDist, VAIO_FOG_EXPONENT) * adjustment;
    vec3 rayDir = direction;
    if (sky)
    {
        // Below the horizon nothing is drawn behind the sky: all fog.
        if (horizonDir.z <= 0.001)
            return 1.0;
        rayDir = horizonDir;
        // Up to where the fog density has fallen to 1/1000.
        float fogTop = -log(0.001) / VAIO_FOG_FALLOFF;
        rayLength = max((fogTop - eyeHeight) / max(rayDir.z, 1e-5), 0.0);
        extinction *= pointShadows.skyExtra.z * intensity2 * 4.0;
    }
    if (rayLength <= 0.0 || extinction <= 0.0)
        return 0.0;
    float eyeFactor = exp(-VAIO_FOG_FALLOFF * eyeHeight * VAIO_FOG_EXPONENT);
    if (sky)
    {
        // Closed form: up to the fog top (density 1/1000), the integral of
        // exp(-k s) d(s^p) is k^-p times the lower incomplete gamma
        // function of (p + 1) at ln 1000, which is within 0.2% of
        // Gamma(1.6) = 0.8935. One pow instead of a loop with a pow per step.
        float k = VAIO_FOG_FALLOFF * max(rayDir.z, 1e-5);
        float opticalDepth = extinction * VAIO_FOG_MEAN_NOISE * eyeFactor * 0.8935 * pow(k, -VAIO_FOG_EXPONENT);
        return clamp(1.0 - exp(-opticalDepth), 0.0, 1.0);
    }

    // Integrate density * d(s^0.6) with the midpoint rule in u = s^0.6, which
    // puts more steps near the eye where the integrand changes fastest.
    float eyeDensity = eyeFactor;
    float uEnd = pow(rayLength, VAIO_FOG_EXPONENT);
    float du = uEnd / float(VAIO_FOG_STEPS);
    float sum = 0.0;
    for (int i = 0; i < VAIO_FOG_STEPS; ++i)
    {
        float s = pow((float(i) + 0.5) * du, 1.0 / VAIO_FOG_EXPONENT);
        // Clamped: looking down from a height the density grows towards the
        // ground, and very long rays must not overflow.
        sum += exp(clamp(-VAIO_FOG_FALLOFF * rayDir.z * s, -30.0, 30.0));
    }
    float opticalDepth = extinction * VAIO_FOG_MEAN_NOISE * eyeDensity * sum * du;
    return clamp(1.0 - exp(-opticalDepth), 0.0, 1.0);
}
#endif
