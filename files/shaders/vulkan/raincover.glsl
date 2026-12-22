#ifndef RAIN_COVER_GLSL
#define RAIN_COVER_GLSL
// What the rain reaches (Render::RainFrame): the world seen from straight
// above as a depth map around the viewer. "Relative" positions have world axes
// (z up) and the eye at the origin.
#include "framestate.glsl"

layout(set = 2, binding = 25) uniform sampler2D rainCoverMap;

vec3 rainRelative(vec3 viewPos)
{
    return vec3(dot(pointShadows.rainWorldFromView[0].xyz, viewPos), dot(pointShadows.rainWorldFromView[1].xyz, viewPos),
        dot(pointShadows.rainWorldFromView[2].xyz, viewPos));
}
vec3 rainEye()
{
    return vec3(pointShadows.rainWorldFromView[0].w, pointShadows.rainWorldFromView[1].w,
        pointShadows.rainWorldFromView[2].w);
}

vec2 rainCoverUV(vec2 relative)
{
    return pointShadows.rainCoverMap.xy + relative * pointShadows.rainCoverMap.z;
}

bool rainCoverKnown(vec2 uv)
{
    return pointShadows.rainCoverMap.w > 0.5 && all(greaterThan(uv, vec2(0.002))) && all(lessThan(uv, vec2(0.998)));
}

// Relative height of the highest surface at a place; far below where nothing
// is, or where the map ends.
float rainTopHeight(vec2 relative)
{
    vec2 uv = rainCoverUV(relative);
    if (!rainCoverKnown(uv))
        return -1e6;
    return pointShadows.rainCoverHeight.x - textureLod(rainCoverMap, uv, 0.0).r * pointShadows.rainCoverHeight.y;
}

// How open to the rain a point is, 0 sheltered to 1 open. The slightly soft
// edge stands for wind and drips.
float rainExposure(vec3 relative)
{
    vec2 uv = rainCoverUV(relative.xy);
    if (!rainCoverKnown(uv))
        return 1.0;
    float reference = (pointShadows.rainCoverHeight.x - relative.z) / pointShadows.rainCoverHeight.y;
    vec2 size = vec2(textureSize(rainCoverMap, 0));
    const vec2 taps[5] = vec2[](vec2(0.0), vec2(2.6, 1.1), vec2(-1.1, 2.6), vec2(-2.6, -1.1), vec2(1.1, -2.6));
    float open = 0.0;
    // One filtered lookup is as soft as can be seen from farther away.
    int count = dot(relative, relative) < 700.0 * 700.0 ? 5 : 1;
    for (int i = 0; i < count; ++i)
    {
        vec2 pixel = uv * size + taps[i] - 0.5;
        vec2 blend = fract(pixel);
        // Gather order: (i0,j1), (i1,j1), (i1,j0), (i0,j0).
        vec4 lit = step(vec4(reference), textureGather(rainCoverMap, (floor(pixel) + 1.0) / size, 0));
        open += mix(mix(lit.w, lit.z, blend.x), mix(lit.x, lit.y, blend.x), blend.y);
    }
    // Everything past the map is taken as open.
    vec2 edge = min(uv, 1.0 - uv);
    return mix(1.0, open / float(count), smoothstep(0.0, 0.03, min(edge.x, edge.y)));
}

uint rainHash(uvec3 p)
{
    uint h = p.x * 0x9E3779B1u ^ p.y * 0x85EBCA77u ^ p.z * 0xC2B2AE3Du;
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    h *= 0x297A2D39u;
    return h ^ (h >> 15u);
}
// Three values in [0, 1).
vec3 rainRandom(uvec3 p)
{
    uint h = rainHash(p);
    uint k = h * 0x9E3779B1u + 0x7F4A7C15u;
    k ^= k >> 16u;
    return vec3(h & 0xFFFFu, h >> 16u, k & 0xFFFFu) / 65536.0;
}
#endif
