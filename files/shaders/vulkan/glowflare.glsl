#ifndef GLOWFLARE_GLSL
#define GLOWFLARE_GLSL
// [Shaders] vulkan light glow and vulkan lens flare: light scattered by the air
// around lamps, and reflections of the sun in the lens. One draw in the scene
// after everything transparent (VulkanFrameDriver::appendGlow), through the
// rain's pipeline as kind 8. Replaces glowflare.omwfx, whose looks it keeps;
// inside the scene it knows the lamps' shadows and the true depth behind
// foliage and cloth.
// The mesh is a grid of tiles over the window. inPosition x: number, z:
// columns. The vertex stage finds the lamps whose glow can reach each tile
// (mapData: one bit each), so a pixel only works through those.
// data.tint: strength of glow, of flare, scale of the lamps' radius, lamp
// shadows (0 or 1); data.emission: colour of the sun; data.diffuse.x: strength
// of the glare.
// Interpolated to the fragment stage: viewPosition the view ray at depth 1, uv
// place in the window, uv2 the sun's, skyMoon sun's colour and flare strength;
// skyDiffuse.x the glare; flat: alphaPolicy first lamp, glow, radius scale; opacity lamp shadows;
// materialKind reversed depth.
#ifdef RAIN_VERTEX
void glowVertex(InstanceData data)
{
    int columns = int(inPosition.z + 0.5), rows = columns / 2;
    int number = int(inPosition.x + 0.5);
    vec2 size = 2.0 / vec2(columns, rows);
    vec2 low = vec2(number % columns, number / columns) * size - 1.0;
    vec2 at = low + inUV * size;
    mat4 clip = data.clipFromModel;
    mat3 viewFromClip = mat3(data.viewFromModel) * inverse(mat3(clip[0].xyw, clip[1].xyw, clip[2].xyw));

    // The cone around the tile.
    vec3 middle = normalize(viewFromClip * vec3(low + 0.5 * size, 1.0));
    float cosTile = 1.0;
    for (int i = 0; i < 4; ++i)
        cosTile = min(cosTile, dot(middle, normalize(viewFromClip * vec3(low + size * vec2(i & 1, i >> 1), 1.0))));
    float sinTile = sqrt(max(1.0 - cosTile * cosTile, 0.0));
    uvec4 lamps = uvec4(0u);
    uint base = clusterLights.x;
    if (data.tint.x > 0.0)
        for (uint i = 0u; i < min(clusterLights.z, 128u); ++i)
        {
            vec3 position = lights[base + i].position.xyz;
            float radius = lights[base + i].attenuation.w * data.tint.z;
            float range = length(position);
            // (Negative lights darken; they have no glow.)
            if (range - radius > 5000.0 || lights[base + i].diffuse.r < 0.0)
                continue;
            float sinLamp = min(radius / max(range, 1e-3), 1.0);
            float cosLamp = sqrt(1.0 - sinLamp * sinLamp);
            if (range <= radius || dot(middle, position) >= range * (cosTile * cosLamp - sinTile * sinLamp))
                lamps[i >> 5u] |= 1u << (i & 31u);
        }

    float flare = 0.0;
    vec2 sunAt = vec2(-1.0);
    if (data.tint.y + data.diffuse.x > 0.0 && (fog.features.x & 128u) != 0u && pointShadows.skySun.w > 0.0 && pointShadows.skySun.z > 0.0)
    {
        vec3 sun = clip[0].xyw * pointShadows.skySun.x + clip[1].xyw * pointShadows.skySun.y
            + clip[2].xyw * pointShadows.skySun.z;
        if (sun.z > 0.0)
        {
            sunAt = sun.xy / sun.z * 0.5 + 0.5;
            vec2 inside = min(sunAt, 1.0 - sunAt);
            flare = data.tint.y * smoothstep(-0.02, 0.04, min(inside.x, inside.y))
                * smoothstep(0.0, 0.15, pointShadows.skySun.z);
        }
    }
    bool drawn = flare > 0.0 || data.diffuse.x > 0.0 && sunAt.x > -1.0 || any(notEqual(lamps, uvec4(0u)));
    gl_Position = drawn ? vec4(at, 0.5, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    viewPosition = viewFromClip * vec3(at, 1.0);
    uv = at * 0.5 + 0.5;
    uv2 = sunAt;
    maskUV = vec2(8.0, 0.0);
    color = vec4(1.0);
    skyMoon = vec4(data.emission.rgb, flare);
    // Looking into the sun: from 30 degrees away, as in the original game.
    vec3 sunView = normalize(mat3(data.viewFromModel) * pointShadows.skySun.xyz);
    float facing = 1.0 - min(acos(clamp(-sunView.z, -1.0, 1.0)) / 0.5236, 1.0);
    skyDiffuse = vec4(data.diffuse.x * facing * smoothstep(-0.02, 0.10, pointShadows.skySun.z), 0.0, 0.0, 0.0);
    skyAtmosphere = vec4(0.0);
    alphaPolicy = vec3(float(base), data.tint.x, data.tint.z);
    opacity = data.tint.w;
    materialKind = (data.lighting.z & 8u) != 0u ? 1.0 : 0.0;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    specularColor = vec3(0.0);
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = lamps;
    softParams = data.softParams;
}
#else
struct GlowLamp
{
    vec4 position;
    vec4 ambient;
    vec4 diffuse;
    vec4 specular;
    vec4 attenuation;
};
layout(std430, set = 2, binding = 1) readonly buffer GlowLampBuffer
{
    GlowLamp glowLamps[];
};
#include "pointshadows.glsl"

// Whether a lamp's light reaches a place in the air (view space).
float glowLit(uint slot, vec3 place)
{
    vec4 light = pointShadows.lights[slot];
    float near = pointShadows.parameters.z;
    vec3 d = mat3(pointShadows.viewToWorld) * (place - light.xyz);
    vec3 a = abs(d);
    int face = a.x >= a.y && a.x >= a.z ? (d.x >= 0.0 ? 0 : 1)
        : a.y >= a.z                    ? (d.y >= 0.0 ? 2 : 3)
                                        : (d.z >= 0.0 ? 4 : 5);
    float axial = dot(d, PointFaceForward[face]);
    float far = max(light.w, near + 1.0);
    if (axial <= near || axial >= far)
        return 1.0;
    float size = pointShadows.parameters.y;
    vec2 at = vec2(dot(d, PointFaceRight[face]), dot(d, PointFaceUp[face])) / axial * 0.5 + 0.5;
    ivec2 texel = ivec2(face, slot) * int(size) + ivec2(clamp(at * size, vec2(0.0), vec2(size - 1.0)));
    float stored = pointShadowDistance(texelFetch(pointShadowAtlas, texel, 0).r, near, far);
    return clamp((stored - axial) * 0.15 + 1.0, 0.0, 1.0);
}

vec3 lampGlow(vec3 direction, float reach, float noise)
{
    // Two parts. A wide and faint one around the view ray's closest approach to
    // the lamp, and the light that the air close to the lamp scatters along the
    // ray, as it falls with the square of the distance. That one has a soft core
    // rather than a bright spot: many lights of the game have nothing to be
    // seen in their place.
    const float core = 110.0, falloff = 1.175, amount = 120.0, wide = 0.6, tight = 0.9;
    uint base = uint(alphaPolicy.x + 0.5);
    bool shadowed = opacity > 0.5 && (fog.features.x & 16u) != 0u;
    uint shadowCount = min(min(fog.features.y, uint(pointShadows.parameters.x)), 16u);
    vec3 sum = vec3(0.0);
    for (uint word = 0u; word < 4u; ++word)
        for (uint bits = mapData[word]; bits != 0u; bits &= bits - 1u)
        {
            uint index = base + 32u * word + uint(findLSB(bits));
            vec4 position = glowLamps[index].position;
            float radius = glowLamps[index].attenuation.w * alphaPolicy.z;
            float middle = dot(position.xyz, direction);
            float along = max(middle, 0.0);
            // The glow follows the view ray's closest approach to the lamp.
            vec3 offset = position.xyz - direction * min(along, reach);
            float square = dot(offset, offset);
            float inside = 1.0 - square / (radius * radius);
            float strength = max(1.0 - along * 0.0002, 0.0);
            if (inside <= 0.0 || strength <= 0.0)
                continue;
            vec3 apart = position.xyz - direction * middle;
            float nearest = dot(apart, apart);
            float soft = clamp(0.1 * radius, 20.0, 50.0);
            float width = sqrt(nearest + soft * soft);
            // How much of the lit air lies before what the ray meets: 0 to 1.
            float through = (atan((min(reach, 1e5) - middle) / width) + atan(middle / width)) * 0.3183099;
            float lit = pow(soft / width, 1.8) * max(through, 0.0) * inside;
            strength *= wide * pow(core * core + pow(square, falloff), -0.6) + tight / amount * lit;
            // A lamp carried by the viewer glows less.
            strength *= clamp(0.2 + 0.8 * (length(position.xyz) - 50.0) / 50.0, 0.2, 1.0);
            uint slot = uint(position.w + 0.5);
            // Shadows wherever the glow can be seen at all, with fewer places
            // looked at in its faint tail.
            vec3 tint = glowLamps[index].diffuse.rgb;
            float seen = amount * strength * inside * alphaPolicy.y * max(tint.r, max(tint.g, tint.b));
            float visible = smoothstep(0.006, 0.018, seen);
            if (shadowed && visible > 0.0 && slot > 0u && slot <= shadowCount)
            {
                --slot;
                int steps = seen > 0.05 ? 12 : seen > 0.02 ? 8 : 5;
                // Places along the ray, spread as the light that they scatter.
                vec3 away = position.xyz - direction * along;
                float closest = sqrt(max(dot(away, away), 16.0));
                float half_ = sqrt(max(radius * radius - closest * closest, 1.0));
                float from = atan(max(along - half_, 0.0) - along, closest);
                float to = atan(min(along + half_, reach) - along, closest);
                if (to > from)
                {
                    float open = 0.0;
                    for (int i = 0; i < steps; ++i)
                    {
                        float angle = mix(from, to, (float(i) + noise) / float(steps));
                        open += glowLit(slot, direction * (along + closest * tan(angle)));
                    }
                    float shade = visible * clamp(pointShadows.strength[slot >> 2u][slot & 3u], 0.0, 1.0);
                    strength *= 1.0 - shade * (1.0 - open / float(steps));
                }
            }
            sum += glowLamps[index].diffuse.rgb * (amount * strength * inside);
        }
    return sum * alphaPolicy.y;
}

// A glare around the sun, and ghosts (reflections between the elements of the
// lens) along the line from it through the middle of the window.
vec3 lensFlare(vec2 at, vec2 sun, float aspect)
{
    vec2 scale = vec2(aspect, 1.0);
    vec2 axis = vec2(0.5) - sun;
    float d = length((at - sun) * scale);
    vec3 sum = vec3(1.0, 0.92, 0.8) * (exp(-d * 9.0) * 0.35 + exp(-d * 2.5) * 0.06);
    const vec2 ghosts[5]
        = vec2[5](vec2(0.45, 0.035), vec2(0.8, 0.07), vec2(1.25, 0.025), vec2(1.7, 0.11), vec2(2.15, 0.05));
    const vec3 tints[5] = vec3[5](vec3(0.9, 0.75, 0.5), vec3(0.45, 0.7, 0.9), vec3(0.95, 0.6, 0.85),
        vec3(0.5, 0.85, 0.6), vec3(0.85, 0.8, 0.95));
    for (int i = 0; i < 5; ++i)
    {
        float radius = ghosts[i].y;
        float g = length((at - (sun + axis * ghosts[i].x)) * scale);
        float disc = 1.0 - smoothstep(radius * 0.55, radius, g);
        sum += tints[i] * disc * (0.22 + 0.18 * smoothstep(radius * 0.6, radius, g));
    }
    float ring = 1.0 - smoothstep(0.0, 0.012, abs(length((at - 0.5) * scale) - 0.28));
    return sum + vec3(0.6, 0.75, 1.0) * ring * 0.05;
}

// Dazzle around the sun as it nears the middle of the view, after the
// original's sun glare: a hot core with faint streaks, a wide halo and a veil
// over everything. amount: 0 to 1 with the sun dead ahead.
vec3 sunGlare(vec2 at, vec2 sun, float aspect, float amount)
{
    vec2 away = (at - sun) * vec2(aspect, 1.0);
    float d = length(away);
    float angle = atan(away.y, away.x);
    float streaks = 0.5 + 0.5 * sin(angle * 7.0 + 0.6) * sin(angle * 11.0 + 1.9);
    float core = exp(-d * 14.0) * 0.45 + exp(-d * 5.0) * 0.16 * mix(0.75, 1.25, streaks);
    float halo = exp(-d * 1.7) * 0.17;
    float veil = 0.05;
    return amount * (vec3(1.0, 0.96, 0.88) * core + vec3(1.0, 0.86, 0.62) * halo + vec3(1.0, 0.80, 0.50) * veil);
}

vec4 glowFragment()
{
    // Interleaved gradient noise: places along the rays, and dithering.
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
    bool reversed = materialKind > 0.5;
    float stretch = length(viewPosition);
    bool sky = reversed ? raw <= 0.0 : raw >= 1.0;
    vec3 light = lampGlow(viewPosition / stretch, sky ? 1e6 : softSceneDistance(raw) * stretch, noise);

    vec2 perPixel = vec2(dFdx(uv.x), dFdy(uv.y));
    if (skyMoon.w > 0.0 || skyDiffuse.x > 0.0)
    {
        // As much of the sun as shows between land, leaves and clouds.
        vec2 sun = gl_FragCoord.xy + (uv2 - uv) / perPixel;
        float reach = 0.012 / abs(perPixel.y);
        float open = 0.0;
        for (int i = 0; i < 5; ++i)
        {
            vec2 aside = i == 0 ? vec2(0.0) : reach * vec2((i & 2) == 0 ? 1.0 : -1.0, (i & 1) == 0 ? 1.0 : -1.0) * 0.7;
            float depth = texelFetch(opaqueSceneDepth, clamp(ivec2(sun + aside), ivec2(0), size - 1), 0).r;
            open += (reversed ? depth <= 0.0 : depth >= 1.0) ? 0.2 : 0.0;
        }
        // And between the clouds (skyrays.glsl).
        open *= smoothstep(0.05, 0.6, texelFetch(skyRays, ivec2(1, 32), 0).r)
            * clamp(1.0 - 1.5 * pointShadows.skyClouds2.w, 0.0, 1.0);
        if (open > 0.0)
        {
            float aspect = abs(perPixel.y / perPixel.x);
            light += lensFlare(uv, uv2, aspect) * skyMoon.rgb * (skyMoon.w * open);
            // Eyes take longer to be dazzled than a lens: squared.
            light += sunGlare(uv, uv2, aspect, skyDiffuse.x * skyDiffuse.x) * skyMoon.rgb * open;
        }
    }
    // Half a step of an 8-bit image either way: no bands.
    vec3 dither = fract(noise + vec3(0.0, 0.3333, 0.6667)) - 0.5;
    return vec4(max(light + dither / 255.0, vec3(0.0)), 1.0);
}
#endif
#endif
