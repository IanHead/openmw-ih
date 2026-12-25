#ifndef RAIN_GLSL
#define RAIN_GLSL
// [Shaders] vulkan rain: falling rain (Render::Draw::mRain). The mesh only
// numbers its quads (VulkanFrameDriver::rainMesh); this vertex stage places
// them. inPosition: x number, y kind (0 near drops, 1 far drops, 2 splashes,
// 3 distant sheets); inUV: corner.
// Interpolated to the fragment stage: uv corner, color light and opacity,
// maskUV x kind, y age or gusts, uv2 pattern offset.
const uint RainMaterial = 21u;

#ifdef RAIN_VERTEX
#include "raincover.glsl"

// Lamps, torches and spells near the drop, from every side: drops scatter.
vec3 rainLamps(InstanceData data, vec3 viewPos, uvec4 range, uint most)
{
    vec3 light = vec3(0.0);
    for (uint i = 0u; i < min(range.y, most); ++i)
    {
        uint index = pointLightIndex(range, i);
        float radius = lights[index].attenuation.w;
        vec3 offset = lights[index].position.xyz - viewPos;
        float distanceSquared = dot(offset, offset);
        if (radius <= 0.0 || distanceSquared >= radius * radius)
            continue;
        float reach = distanceSquared / (radius * radius);
        float fade = (1.0 - reach) * (1.0 - reach);
        light += lights[index].diffuse.rgb * (fade / (1.0 + 12.0 * reach));
    }
    return light;
}

#include "mist.glsl"
#include "glowflare.glsl"
#include "ashplume.glsl"
#include "lightrays.glsl"

void rainVertex(InstanceData data)
{
    if (inPosition.y > 9.5)
    {
        rayVertex(data);
        return;
    }
    if (inPosition.y > 8.5)
    {
        ashVertex(data);
        return;
    }
    if (inPosition.y > 7.5)
    {
        glowVertex(data);
        return;
    }
    if (inPosition.y > 3.5)
    {
        mistVertex(data);
        return;
    }
    uint number = uint(inPosition.x);
    uint kind = uint(inPosition.y);
    float time = pointShadows.rainState.w;
    vec3 fall = pointShadows.rainFall.xyz;
    float period = pointShadows.rainFall.w;
    float pixel = 2.0 / max(abs(data.clipFromModel[0][0]) + abs(data.clipFromModel[1][0]) + abs(data.clipFromModel[2][0]), 1e-3)
        / 1600.0; // About a pixel per unit of distance.
    vec3 relative = vec3(0.0);
    float alpha = 0.0;
    vec3 tint = vec3(1.0);
    float extra = 0.0;
    vec2 pattern = vec2(0.0);
    float fromAbove = 0.0;

    if (kind <= 1u)
    {
        // Drops of one box around the viewer, wrapped as the pattern falls.
        vec3 random = rainRandom(uvec3(number, kind, 5u));
        vec3 shape = rainRandom(uvec3(number, kind, 6u));
        float box = kind == 0u ? 1024.0 : period;
        vec3 centre = mod(random * box + pointShadows.rainPattern.xyz, box) - 0.5 * box;
        float distance = length(centre);
        // Drops are seen as short streaks along their path (the eye's
        // exposure), each a little off the common direction.
        vec3 path = fall + vec3(shape.xy - 0.5, 0.0) * 0.10 * length(fall);
        float exposureTime = mix(0.014, 0.027, shape.z) * (kind == 0u ? 1.0 : 1.6);
        vec3 along = path * exposureTime;
        vec3 side = cross(normalize(path), normalize(centre));
        side /= max(length(side), 0.05);
        // Thinner than a pixel, a streak widens to one and fades instead.
        float width = mix(0.28, 0.6, shape.y) * (kind == 0u ? 1.0 : 1.8);
        float drawn = max(width, 0.75 * pixel * distance);
        relative = centre + along * (inUV.y - 0.5) + side * drawn * (inUV.x - 0.5) * 2.0;
        alpha = mix(0.35, 0.8, shape.x) * width / drawn;
        alpha *= smoothstep(20.0, 110.0, distance);
        alpha *= kind == 0u ? 1.0 - smoothstep(380.0, 505.0, distance)
                            : smoothstep(350.0, 520.0, distance) * (1.0 - smoothstep(780.0, 1010.0, distance));
        // Below a roof or the water: no drop.
        if (centre.z < pointShadows.rainCoverHeight.z || rainTopHeight(centre.xy) > centre.z)
            alpha = 0.0;
    }
    else if (kind == 2u)
    {
        // Splashes: each quad lands somewhere else every cycle, on whatever
        // the rain meets first there.
        vec3 first = rainRandom(uvec3(number, 77u, 1u));
        float cycle = time * mix(2.6, 3.6, first.x) + first.y;
        vec3 random = rainRandom(uvec3(number, uint(int(floor(cycle))), 2u));
        float age = fract(cycle);
        // More of them close by.
        const float box = 2048.0;
        float reach = number % 3u == 0u ? 512.0 : number % 3u == 1u ? 1024.0 : box;
        vec2 place = mod(random.xy * reach - rainEye().xy, reach) - 0.5 * reach;
        float ground = rainTopHeight(place);
        // Walls and steep edges are smeared over a texel: no splash there.
        float slope = abs(rainTopHeight(place + vec2(6.0, 0.0)) - ground)
            + abs(rainTopHeight(place + vec2(0.0, 6.0)) - ground);
        float size = mix(5.0, 11.0, random.z * random.z);
        vec3 centre = vec3(place, ground);
        float distance = length(centre);
        // Facing the eye from any side: seen from above, the crown lies around
        // the spot instead of standing on it.
        vec3 towards = centre / max(distance, 1.0);
        mat3 view = mat3(data.viewFromModel);
        vec3 up = vec3(view[0][1], view[1][1], view[2][1]);
        up = normalize(up - towards * dot(up, towards) + vec3(0.0, 0.0, 1e-4));
        vec3 right = cross(towards, up);
        float above = smoothstep(0.35, 0.95, abs(towards.z));
        relative = centre + right * (inUV.x - 0.5) * 2.0 * size + up * (inUV.y - 0.5 * above) * size * mix(1.5, 2.0, above);
        fromAbove = above;
        // Towards the viewer, clear of the ground it would sink into.
        relative *= 1.0 - min((3.0 + above * size) / max(distance, 1.0), 0.25);
        alpha = 0.9 * (1.0 - smoothstep(0.38 * reach, 0.5 * reach, distance)) * smoothstep(0.7, 2.5, size / (pixel * distance));
        alpha *= smoothstep(30.0, 90.0, distance);
        if (ground < pointShadows.rainCoverHeight.z + 1.0 || ground < -5000.0 || slope > 14.0)
            alpha = 0.0;
        extra = age;
        pattern = random.xz;
    }
    else
    {
        // Distant sheets: cylinders of rain around the viewer.
        float radius = number == 0u ? 5200.0 : number == 1u ? 2700.0 : 1450.0;
        float angle = inUV.x * 6.28318531;
        vec2 direction = vec2(cos(angle), sin(angle));
        // Leaning with the wind.
        float height = mix(-0.35, 0.75, inUV.y) * radius;
        relative = vec3(direction * radius, height);
        relative.xy += fall.xy / min(fall.z, -1.0) * height;
        alpha = 1.0;
        extra = radius;
        pattern = vec2(inUV.x, height);
    }

    vec3 viewPos = (data.viewFromModel * vec4(relative, 1.0)).xyz;
    gl_Position = alpha > 0.002 ? data.clipFromModel * vec4(relative, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    uv = inUV;
    maskUV = vec2(float(kind), extra);
    uv2 = pattern;
    color = vec4(kind == 3u ? vec3(0.0) : rainLamps(data, viewPos, pointLightRange(data.lighting, viewPos), 24u), alpha);
    viewPosition = viewPos;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    alphaPolicy = vec3(0.0);
    materialKind = 0.0;
    specularColor = vec3(0.0);
    skyDiffuse = skyMoon = skyAtmosphere = vec4(0.0);
    opacity = kind == 2u ? fromAbove : data.parameters.z;
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = data.mapData;
    softParams = data.softParams;
}
#else
#include "raincover.glsl"
#include "mist.glsl"
#include "glowflare.glsl"
#include "ashplume.glsl"
#include "lightrays.glsl"

float rainValueNoise(vec2 p, uint seed, uint wrap)
{
    vec2 cell = floor(p);
    vec2 f = p - cell;
    f = f * f * (3.0 - 2.0 * f);
    ivec2 c = ivec2(cell);
    uint x0 = uint(c.x) % wrap, x1 = uint(c.x + 1) % wrap;
    float a = float(rainHash(uvec3(x0, c.y, seed)) >> 8u);
    float b = float(rainHash(uvec3(x1, c.y, seed)) >> 8u);
    float d = float(rainHash(uvec3(x0, c.y + 1, seed)) >> 8u);
    float e = float(rainHash(uvec3(x1, c.y + 1, seed)) >> 8u);
    return mix(mix(a, b, f.x), mix(d, e, f.x), f.y) / 16777216.0;
}

// Returns display colour and coverage.
vec4 rainFragment()
{
    int kind = int(maskUV.x + 0.5);
    if (kind > 9)
        return rayFragment();
    if (kind > 8)
        return ashFragment();
    if (kind > 7)
        return glowFragment();
    if (kind > 3)
        return mistFragment();
    vec3 direction = normalize(rainRelative(viewPosition));
    // Drops show the sky around them, brightest low over the horizon.
    vec3 air = physicalSkyView() ? physicalSkyHaze(physicalSkyAboveHorizon(direction)) : pointShadows.rainLight.rgb;
    vec3 light = air * 1.25 + 0.03;
    float alpha = color.a;
    if (kind <= 1)
    {
        float across = 1.0 - abs(uv.x * 2.0 - 1.0);
        float along = uv.y * (1.0 - uv.y) * 4.0;
        alpha *= across * smoothstep(0.0, 0.7, along) * 0.55;
    }
    else if (kind == 2)
    {
        // A crown of droplets thrown up and falling back, over a puff of mist.
        float age = maskUV.y;
        vec2 p = vec2(uv.x * 2.0 - 1.0, uv.y * 1.5);
        if (opacity > 0.5)
            p.y = uv.y * 2.0 - 1.0;
        float drops = 0.0;
        for (uint i = 0u; i < 6u; ++i)
        {
            vec3 random = rainRandom(uvec3(floatBitsToUint(uv2.x), floatBitsToUint(uv2.y), i));
            float spread = (float(i) + random.x) / 6.0 * 2.0 - 1.0;
            vec2 thrown = vec2(spread * 0.95, mix(1.6, 3.1, random.y) * (1.0 - 0.45 * abs(spread)));
            vec2 centre = vec2(thrown.x * age, thrown.y * age - 3.4 * age * age);
            if (opacity > 0.5)
            {
                // Seen from above they fly outwards all around.
                float around = (float(i) + random.x) / 6.0 * 6.2832;
                centre = vec2(cos(around), sin(around)) * (0.25 + 0.6 * random.y) * sqrt(age);
            }
            float radius = mix(0.08, 0.17, random.z);
            drops = max(drops, 1.0 - smoothstep(0.4 * radius, radius, length(p - centre)));
        }
        float mist = (1.0 - smoothstep(0.0, 0.30 + 0.5 * age, length(p * vec2(0.9, opacity > 0.5 ? 0.9 : 1.7)))) * (1.0 - age) * 0.55;
        alpha *= max(drops * (1.0 - age * age), mist);
    }
    else
    {
        // Tall soft threads that slide down, gathered into gusts that drift by.
        float radius = maskUV.y;
        float time = pointShadows.rainState.w;
        // Columns wrap with the turn, a power of two around.
        float columns = radius > 4000.0 ? 512.0 : radius > 2000.0 ? 384.0 : 256.0;
        float speed = length(pointShadows.rainFall.xyz) * 0.8;
        float slide = uv2.y + time * speed;
        uint seed = uint(radius);
        float threads = rainValueNoise(vec2(uv2.x * columns, slide / 900.0), seed, uint(columns));
        threads = 0.5 * threads
            + 0.5 * rainValueNoise(vec2(uv2.x * columns * 3.0, slide / 420.0), seed + 1u, uint(columns) * 3u);
        float gusts = rainValueNoise(vec2(uv2.x * 12.0 + time * 0.11, time * 0.13 + uv2.y / 9000.0), seed + 2u, 12u);
        float gather = smoothstep(0.25, 0.85, gusts);
        alpha = (0.35 + 0.65 * smoothstep(0.35, 0.8, threads)) * mix(0.25, 1.0, gather);
        alpha *= radius > 4000.0 ? 0.30 : radius > 2000.0 ? 0.22 : 0.15;
        // Into the haze above and the ground below.
        alpha *= smoothstep(1.0, 0.55, uv.y) * smoothstep(0.0, 0.12, uv.y);
        alpha *= opacity;
        light = air * 1.04 + 0.01;
        // Soft where the sheet meets the land.
        ivec2 size = textureSize(opaqueSceneDepth, 0);
        if ((floatBitsToUint(softParams.w) & 1u) != 0u)
        {
            float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
            alpha *= clamp((softSceneDistance(raw) + viewPosition.z) / (0.25 * radius), 0.0, 1.0);
        }
    }
    // Lamps light the drops around them.
    light += color.rgb * 0.8;
    return vec4(min(light, vec3(1.0)), alpha);
}
#endif
#endif
