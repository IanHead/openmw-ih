#ifndef SKY_CLOUDS_GLSL
#define SKY_CLOUDS_GLSL
// Clouds of the physical sky, from photographs. Offline, each photograph was
// separated into how opaque its clouds are and how bright they are within
// themselves (enhanced/tools/cloudbake/bake_photo_sky.py); here they are lit
// again by the game's sun, sky and moons. From far to near:
//
//   cirrus    a whole-sky map of thin, high cloud
//   decks     whole-sky maps: cumulus, broken, overcast and storm
//   sprites   single clouds seen from the side: fair-weather clouds drifting
//             with the wind, storm towers and shelves on the horizon
//   rays      sunlight through the gaps, scattered by the air below
//
// They are part of the sky's own pass, so everything in the world stands in
// front of them. The frame driver places the sprites and decides how much of
// each layer the weather shows (Render::PhysicalSkyFrame).
//
// Needs physicalsky.glsl. Light is added up in linear colour; the sky itself is
// in display colour.
#include "vaiofog.glsl"

// Shades are stored divided by this (SHADE_RANGE in bake_photo_sky.py).
const float CLOUD_SHADE_RANGE = 2.2;
// Radians per texel of the whole-sky maps, and texels across a sprite.
const float CLOUD_MAP_TEXEL = SKY_PI / 3072.0;
const float CLOUD_SPRITE_TEXELS = 1024.0;
const vec2 CLOUD_SHEET = vec2(4.0, 2.0);
const vec3 CLOUD_LUMINANCE = vec3(0.2126, 0.7152, 0.0722);
const float CLOUD_STORM_LIGHT = 0.55;
// How much the haze covers the clouds at the very horizon; it is down to about
// half where distant hills end.
const float CLOUD_HORIZON_VEIL = 0.72;
const int CLOUD_RAY_STEPS = 16;
// Gaps within this angle of the sun (radians) shape the rays.
const float CLOUD_RAY_GAPS = 0.42;

vec3 cloudToLinear(vec3 color)
{
    return pow(max(color, vec3(0.0)), vec3(2.2));
}

vec3 cloudToDisplay(vec3 color)
{
    return pow(max(color, vec3(0.0)), vec3(1.0 / 2.2));
}

// Light on this frame's clouds, set once per fragment.
struct CloudLight
{
    vec3 sun; // direction
    vec3 direct; // sunlight, coloured by the hour
    vec3 ambient; // from the sky above
    vec3 grey; // on closed cloud decks: the weather's own colour
    float low; // how low the sun is: 1 at the horizon
    float cosTheta; // between the view and the sun
};

// Where a direction lies on a whole-sky map: the zenith in the middle, the
// horizon on the circle that touches its sides.
vec2 cloudMapUV(vec3 direction, float turns)
{
    float radius = min(acos(clamp(direction.z, 0.0, 1.0)) * SKY_INV_PI, 0.4995);
    vec2 heading = direction.xy / max(length(direction.xy), 1e-5);
    float angle = turns * SKY_PI_2;
    float c = cos(angle), s = sin(angle);
    return vec2(c * heading.x - s * heading.y, s * heading.x + c * heading.y) * radius + 0.5;
}

// Moonlight on the clouds from Masser and Secunda, placed as physicalSkyColor
// draws them. Each moon's lit share follows its angle from the sun; scattered
// forwards, so cloud near a moon brightens most.
vec3 cloudMoonlight(vec3 direction)
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    float night = smoothstep(0.05, -0.1, sun.z);
    if (night <= 0.0)
        return vec3(0.0);
    float fastDay = pointShadows.skyMoons.x;
    float slowDay = pointShadows.skyMoons.y;
    vec2 orbits[2];
    orbits[0] = vec2(fastDay + SKY_PI + 0.1, sin(fastDay) * 0.8); // Secunda
    orbits[1] = vec2(-slowDay - 0.1, sin(slowDay) * 1.1); // Masser
    const float size[2] = float[2](0.4, 1.0);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 2; ++i)
    {
        vec3 moon = vec3(cos(orbits[i].y) * cos(orbits[i].x), cos(orbits[i].y) * sin(orbits[i].x), sin(orbits[i].y));
        float up = smoothstep(0.0, 0.12, moon.z);
        if (up <= 0.0)
            continue;
        float lit = 0.5 * (1.0 - dot(sun, moon));
        float cosTheta = dot(direction, moon);
        float phase = min((0.7 * skyHenyeyGreenstein(cosTheta, 0.6) + 0.3 * skyHenyeyGreenstein(cosTheta, 0.0)) * 4.0
                * SKY_PI, 6.0);
        sum += vec3(0.030, 0.036, 0.050) * (size[i] * lit * up * phase);
    }
    return sum * night;
}

CloudLight cloudLight(vec3 direction)
{
    CloudLight light;
    light.sun = normalize(pointShadows.skySun.xyz);
    light.cosTheta = dot(direction, light.sun);
    light.low = clamp(1.0 - light.sun.z * 3.0, 0.0, 1.0);
    // Clouds stay sunlit a little after the sun has set on the ground.
    float day = smoothstep(-0.14, 0.04, light.sun.z);
    vec3 zenith = physicalSkyBackground(vec3(0.0, 0.0, 1.0), 1.0);
    vec3 moon = cloudMoonlight(direction);
    light.direct = cloudToLinear(pointShadows.skyCloudSun.rgb) * day + moon;
    light.ambient = cloudToLinear(max(zenith, pointShadows.skyFloor.rgb)) * 0.75
        + vec3(0.10, 0.11, 0.13) * (0.08 + 0.92 * day) + moon * 0.3;
    // Behind a closed deck the sky above is grey (skyOvercast).
    zenith = mix(zenith, vec3(dot(zenith, CLOUD_LUMINANCE)), min(1.3 * pointShadows.skyClouds2.w, 1.0));
    light.grey = cloudToLinear(mix(zenith, pointShadows.skyCloudTint.rgb, 0.7)) + moon * 0.3;
    return light;
}

// A heaped cloud. shade: its own light and dark; soft: the opacity around it;
// relief: how much more cloud there is here than towards the sun (sides
// facing the sun are brighter).
vec3 cloudHeapColor(CloudLight light, float shade, float opacity, float soft, float relief)
{
    // The photographs were lit from above. A low sun reaches under the clouds:
    // their dark bases take its colour.
    float under = clamp(1.9 - shade, 0.35, 1.5);
    float lit = mix(shade, under, 0.42 * light.low);
    float towards = clamp(light.cosTheta, 0.0, 1.0);
    // Thin cloud before the sun glows; judged from the softened opacity too, or
    // the glow draws a line along every outline.
    float thin = exp(-4.5 * max(0.5 * opacity, soft)) * smoothstep(0.0, 0.5, opacity);
    float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.65) * 4.0 * SKY_PI, 5.0);
    float direct = pow(lit, 2.1) * (0.50 - 0.25 * towards * opacity) * clamp(1.0 + relief, 0.35, 1.6)
        + thin * forward * 0.28;
    float ambient = 0.20 + 0.36 * shade - 0.05 * light.low;
    // Before a low sun the clouds are lit from behind: thick parts stand dark
    // against the glow and what is thin (bright in the photographs) burns.
    float behind = light.low * smoothstep(0.1, 0.85, light.cosTheta);
    float burning = pow(min(shade, 1.8), 3.2) * (0.16 + 0.07 * forward) * (1.0 - 0.45 * soft)
        + thin * forward * 0.34;
    direct = mix(direct, burning, 0.85 * behind);
    ambient *= 1.0 - behind * opacity * (0.62 - 0.30 * min(shade, 1.0));
    return light.ambient * ambient + light.direct * direct * (1.0 + 0.2 * light.low);
}

// Under closed cloud nothing is as bright as the photographs' sunlit parts:
// the brightest shades are eased towards 1.8.
float cloudEaseShade(float shade)
{
    return shade < 1.35 ? shade : 1.35 + 0.45 * (1.0 - exp((1.35 - shade) / 0.45));
}

// The underside of a closed deck.
vec3 cloudDeckColor(CloudLight light, float shade, float contrast)
{
    float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.65) * 4.0 * SKY_PI, 5.0);
    float through = pow(cloudEaseShade(shade), contrast);
    return light.grey * (0.12 + 0.72 * through) * (1.0 + 0.10 * forward * smoothstep(-0.1, 0.1, light.sun.z));
}

// A whole-sky map's texels pushed along the wind: two copies half a period
// apart take turns, so the push never runs away.
vec4 cloudDriftingMap(sampler2D map, vec3 direction, float turns, float lod)
{
    float phase = pointShadows.skyCloudMotion.z;
    vec2 wind = vec2(0.6, 0.8);
    vec2 plane = direction.xy / (direction.z + 0.35);
    vec4 sum = vec4(0.0);
    for (int i = 0; i < 2; ++i)
    {
        float t = fract(phase + 0.5 * float(i));
        vec2 at = plane + wind * (t - 0.5) * 0.35;
        // Back to a direction: |xy| = |at| (z + 0.35) with |xy|^2 + z^2 = 1.
        float q = dot(at, at);
        float z = (-0.35 * q + sqrt(max(1.0 + q - 0.1225 * q, 0.0))) / (1.0 + q);
        vec3 moved = vec3(at * (z + 0.35), max(z, 0.0));
        sum += textureLod(map, cloudMapUV(moved, turns), lod) * (1.0 - abs(2.0 * t - 1.0));
    }
    return sum;
}

// Where a view direction meets a sprite. xy: its texture coordinates, z:
// whether it does. The sprite stands upright on its base, tilted to face the
// eye.
vec3 cloudSpriteUV(int index, vec3 direction, out vec3 right, out vec3 up)
{
    vec4 place = pointShadows.skySprites[2 * index];
    vec4 look = pointShadows.skySprites[2 * index + 1];
    float ground = max(length(place.xy), 1e-3);
    vec3 facing = normalize(vec3(place.xy, place.z + 0.2 * place.w));
    right = vec3(place.y, -place.x, 0.0) / ground;
    up = cross(right, facing);
    right *= look.y;
    float along = dot(direction, facing);
    if (along < 0.2)
        return vec3(0.0);
    vec3 at = direction * (dot(place.xyz, facing) / along) - place.xyz;
    vec2 uv = vec2(dot(at, right) / place.w + 0.5, 1.0 - dot(at, up) / (place.w * 0.5));
    bool inside = all(greaterThan(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)));
    return vec3(uv, inside ? 1.0 : 0.0);
}

vec4 cloudSpriteTexel(float cell, vec2 uv, float lod)
{
    // Keep out of the neighbouring cells.
    float border = min(exp2(lod) * 0.75 / 512.0, 0.4);
    uv = clamp(uv, vec2(0.5 * border, border), vec2(1.0 - 0.5 * border, 1.0 - border));
    float index = mod(cell, 8.0);
    return textureLod(skyCloudSprites, (vec2(mod(index, 4.0), floor(index / 4.0)) + uv) / CLOUD_SHEET, lod);
}

// How much sky is open in a direction, softly (for the rays).
float cloudOpenness(vec3 direction)
{
    if (direction.z < 0.0)
        return 0.0;
    vec4 amount = pointShadows.skyClouds;
    float open = 1.0;
    const float lod = 5.0;
    if (amount.x + amount.y > 0.0)
    {
        vec4 maps = textureLod(skyCloudMapA, cloudMapUV(direction, pointShadows.skyCloudMotion.x), lod);
        open *= (1.0 - amount.x * smoothstep(0.3, 0.8, maps.y)) * (1.0 - amount.y * smoothstep(0.3, 0.8, maps.w));
    }
    if (amount.w > 0.0)
    {
        float heavy = textureLod(skyCloudMapB, cloudMapUV(direction, pointShadows.skyCloudMotion.x + 0.16), lod).w;
        open *= mix(1.0, smoothstep(0.42, 0.75, heavy), amount.w);
    }
    int count = int(pointShadows.skyClouds2.z);
    for (int i = 0; i < count; ++i)
    {
        vec4 look = pointShadows.skySprites[2 * i + 1];
        if (look.w <= 0.0)
            continue;
        vec3 right, up;
        vec3 uv = cloudSpriteUV(i, direction, right, up);
        if (uv.z > 0.0)
        {
            vec4 texel = cloudSpriteTexel(look.x, uv.xy, lod);
            open *= 1.0 - look.z * smoothstep(0.3, 0.8, look.x < 8.0 ? texel.y : texel.w);
        }
    }
    return open;
}

// Crepuscular rays: how open the sky is between a direction and the sun,
// carried outwards past the clouds that shape it. x: lit air, y: shadowed air.
vec2 cloudRays(CloudLight light, vec3 direction, vec2 fragCoord)
{
    float strength = pointShadows.skyCloudMotion.w * smoothstep(-0.06, 0.03, light.sun.z);
    float away = acos(clamp(light.cosTheta, -1.0, 1.0));
    if (strength <= 0.0 || away > 1.4)
        return vec2(0.0);
    vec3 axis = direction - light.cosTheta * light.sun;
    axis /= max(length(axis), 1e-5);
    float jitter = fract(52.9829189 * fract(0.06711056 * fragCoord.x + 0.00583715 * fragCoord.y));
    float reach = min(away, CLOUD_RAY_GAPS);
    float open = 0.0;
    for (int i = 0; i < CLOUD_RAY_STEPS; ++i)
    {
        float angle = reach * (float(i) + jitter) / float(CLOUD_RAY_STEPS);
        open += cloudOpenness(light.sun * cos(angle) + axis * sin(angle));
    }
    float beam = smoothstep(0.05, 0.85, open / float(CLOUD_RAY_STEPS));
    float fall = exp(-2.2 * away) * (1.0 - exp(-14.0 * away)) * (1.0 - smoothstep(1.0, 1.4, away));
    // The air scatters more of a low sun's long way through it; a high sun's
    // rays would only bleach the sky.
    return vec2(beam * (0.35 + 0.65 * light.low), 1.0 - beam) * (fall * strength);
}

// The sky with its clouds. sky: the clear sky in this direction. Returns the
// colour and how much of the sky the clouds close (lens flare looks for the
// sun through it).
vec4 physicalSkyClouds(vec3 direction, vec3 sky, vec2 fragCoord)
{
    vec4 amount = pointShadows.skyClouds;
    float cirrusAmount = pointShadows.skyClouds2.y;
    vec4 motion = pointShadows.skyCloudMotion;
    CloudLight light = cloudLight(direction);
    float pixel = max(length(fwidth(direction)) * 0.7, 1e-5);
    float lod = max(log2(pixel / CLOUD_MAP_TEXEL), 0.0);
    vec3 hazeColor = cloudToLinear(physicalSkyHaze(direction));
    float haze = vaioFogAmount(direction, 0.0, 0.0, true);
    vec3 towards = normalize(direction + 0.10 * light.sun);
    vec3 color = cloudToLinear(sky);
    float closed = 0.0;

    if (cirrusAmount > 0.0)
    {
        float opacity = textureLod(skyCloudMapB, cloudMapUV(direction, motion.y), lod).z;
        float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.7) * 4.0 * SKY_PI, 6.0);
        vec3 lit = light.ambient * 0.6 + light.direct * (0.34 + (0.05 + 0.05 * light.low) * forward + 0.2 * light.low);
        color = mix(color, mix(lit, hazeColor, haze * 0.8), opacity * 0.75 * cirrusAmount);
        // Thin ice hardly dims the sun.
        closed = 0.35 * opacity * cirrusAmount;
    }
    if (amount.x + amount.y > 0.0)
    {
        vec2 at = cloudMapUV(direction, motion.x);
        vec4 maps = textureLod(skyCloudMapA, at, lod);
        vec4 around = textureLod(skyCloudMapA, at, lod + 4.0);
        vec4 ahead = textureLod(skyCloudMapA, cloudMapUV(towards, motion.x), lod + 4.0);
        for (int i = 0; i < 2; ++i)
        {
            vec2 cloud = i == 0 ? maps.xy : maps.zw;
            vec2 soft = i == 0 ? vec2(around.y, ahead.y) : vec2(around.w, ahead.w);
            float opacity = cloud.y * (i == 0 ? amount.x : amount.y);
            vec3 lit = cloudHeapColor(light, cloud.x * CLOUD_SHADE_RANGE, cloud.y, soft.x, 0.55 * (soft.x - soft.y));
            color = mix(color, mix(lit, hazeColor, haze * 0.7), opacity);
            closed = 1.0 - (1.0 - closed) * (1.0 - opacity);
        }
    }
    if (amount.z + amount.w > 0.0)
    {
        vec4 maps = cloudDriftingMap(skyCloudMapB, direction, motion.x, lod);
        vec3 lit = cloudDeckColor(light, maps.x * CLOUD_SHADE_RANGE, 1.7);
        color = mix(color, mix(lit, hazeColor, haze * 0.8), amount.z);
        if (amount.w > 0.0)
        {
            float heavy = cloudDriftingMap(skyCloudMapB, direction, motion.x + 0.16, lod).w;
            float shade = (maps.y * 0.55 + heavy * 0.62) * CLOUD_SHADE_RANGE;
            // Rain-heavy cloud: darker than an overcast.
            lit = cloudDeckColor(light, shade, 2.6) * CLOUD_STORM_LIGHT;
            color = mix(color, mix(lit, hazeColor, haze * 0.55), amount.w);
        }
        closed = 1.0 - (1.0 - closed) * (1.0 - amount.z) * (1.0 - amount.w);
    }

    int count = int(pointShadows.skyClouds2.z);
    for (int i = 0; i < count; ++i)
    {
        vec3 right, up;
        vec3 uv = cloudSpriteUV(i, direction, right, up);
        if (uv.z <= 0.0)
            continue;
        vec4 place = pointShadows.skySprites[2 * i];
        vec4 look = pointShadows.skySprites[2 * i + 1];
        float range = length(place.xyz);
        float spriteLod = max(log2(pixel * range / place.w * CLOUD_SPRITE_TEXELS), 0.0);
        bool storm = look.x >= 8.0;
        vec4 texel = cloudSpriteTexel(look.x, uv.xy, spriteLod);
        vec2 cloud = storm ? texel.zw : texel.xy;
        if (cloud.y <= 0.002)
            continue;
        vec4 around = cloudSpriteTexel(look.x, uv.xy, spriteLod + 4.0);
        vec2 toSun = vec2(0.07 * dot(light.sun, right), -0.14 * dot(light.sun, up));
        vec4 ahead = cloudSpriteTexel(look.x, uv.xy + toSun, spriteLod + 4.0);
        vec2 soft = storm ? vec2(around.w, ahead.w) : vec2(around.y, ahead.y);
        float relief = 0.75 * (soft.x - soft.y);
        float shade = cloud.x * CLOUD_SHADE_RANGE;
        vec3 lit;
        float spriteHaze;
        if (storm)
        {
            // Under a storm the light comes from all of the brighter sky.
            lit = light.grey * (0.06 + 0.88 * pow(cloudEaseShade(shade), 3.0)) * (1.0 + 0.35 * relief)
                * CLOUD_STORM_LIGHT;
            spriteHaze = haze * (1.0 - exp(-range / 30.0));
            // Its outline melts into the deck behind, and its top into the
            // deck above.
            float high = smoothstep(0.08, 0.35, direction.z);
            cloud.y *= mix(1.0, smoothstep(0.35, 0.98, soft.x), 0.55 + 0.45 * high)
                * (1.0 - smoothstep(0.25, 0.6, direction.z));
        }
        else
        {
            lit = cloudHeapColor(light, shade, cloud.y, soft.x, relief);
            spriteHaze = haze * (1.0 - exp(-range / 9.0));
        }
        float opacity = cloud.y * look.z;
        color = mix(color, mix(lit, hazeColor, spriteHaze), opacity);
        closed = 1.0 - (1.0 - closed) * (1.0 - opacity);
    }

    vec2 rays = cloudRays(light, direction, fragCoord);
    color = color * (1.0 - 0.5 * rays.y - 0.3 * rays.x) + light.direct * rays.x;
    color = cloudToDisplay(color);
    // Low clouds stand behind the farthest land: veil them with the colour that
    // land fades to (basic.frag's fog, mixed in display colour like it). Clear
    // sky has that haze already, and the sun's disc stays clean.
    float rise = direction.z + pointShadows.skyFloor.w;
    float veil = CLOUD_HORIZON_VEIL * (1.0 - smoothstep(0.0, 0.32, rise)) * smoothstep(0.0, 0.35, closed);
    color = mix(color, physicalSkyHaze(direction), veil);
    return vec4(color, closed);
}
#endif
