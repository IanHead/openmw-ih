#ifndef DISTANT_LAND_GLSL
#define DISTANT_LAND_GLSL
// Shade on distant land (Render::DistantLandFrame), where the sun's shadow maps
// have ended: which parts of hills and rocks the sun reaches, and how open they
// are to the sky. From maps of the world seen from above (distantland.comp), so
// it stays put when the camera turns and counts what is off screen.
#include "framestate.glsl"

layout(set = 2, binding = 29) uniform sampler2D distantLandA;
layout(set = 2, binding = 30) uniform sampler2D distantLandB;

// Relief for ground and rocks (enhanced/tools/cragbake): slopes, exposure.
layout(set = 2, binding = 31) uniform sampler2D distantCrags;

struct DistantLand
{
    float sun; // 0 in shadow .. 1 lit
    float open; // factor on ambient light, and in part on sunlight
};

// Once per fragment.
DistantLand distantLand(vec3 viewPos)
{
    DistantLand land = DistantLand(1.0, 1.0);
    if ((lightingExtras & 1u) == 0u || (fog.features.x & 256u) == 0u)
        return land;
    float start = pointShadows.distantState.y;
    float range = length(viewPos);
    if (range <= start)
        return land;
    vec3 relative = vec3(dot(pointShadows.distantFromView[0].xyz, viewPos),
        dot(pointShadows.distantFromView[1].xyz, viewPos), dot(pointShadows.distantFromView[2].xyz, viewPos));
    float height = relative.z + pointShadows.distantState.x;
    // Two maps: the last one fades into the next.
    vec4 value = vec4(0.0);
    float weight = 0.0;
    float edge = 1.0;
    for (int i = 0; i < 2; ++i)
    {
        vec4 map = pointShadows.distantMap[i];
        if (map.w <= 0.0)
            continue;
        vec2 uv = map.xy + relative.xy * map.z;
        vec4 texel = i == 0 ? textureLod(distantLandA, uv, 0.0) : textureLod(distantLandB, uv, 0.0);
        float penumbra = max(texel.y, 1.0);
        value += map.w
            * vec4(smoothstep(-penumbra, penumbra, height - texel.x + 0.5 * penumbra), (texel.zw - height), 0.0);
        weight += map.w;
        vec2 inside = min(uv, 1.0 - uv);
        edge = min(edge, smoothstep(0.0, 0.08, min(inside.x, inside.y)));
    }
    if (weight <= 0.0 || edge <= 0.0)
        return land;
    value /= weight;
    land.sun = mix(1.0, value.x, edge);
    // Hollows and the feet of rocks lie below the ground around them, crests
    // above it.
    float near = value.y / 420.0;
    float wide = value.z / 2200.0;
    float open = 1.0 / (1.0 + 4.0 * max(near, 0.0) + 3.0 * max(wide, 0.0));
    open *= 1.0 + 0.2 * clamp(-near, 0.0, 1.0) + 0.2 * clamp(-wide, 0.0, 1.0);
    land.open = mix(1.0, max(open, 0.2), edge * pointShadows.distantState.w * smoothstep(start, 2.5 * start, range));
    return land;
}

// Wrinkles and crags on ground and rocks too far away for their own maps to
// show any. position, normal: view space; dx, dy: derivatives of position.
// Returns how exposed the place is (a factor on light).
float distantCragRelief(vec3 viewPos, vec3 dx, vec3 dy, inout vec3 normal, inout float roughness)
{
    float strength = pointShadows.distantEye.w * smoothstep(1500.0, 7000.0, length(viewPos));
    if ((fog.features.x & 256u) == 0u || strength <= 0.0)
        return 1.0;
    mat3 worldFromView = transpose(mat3(pointShadows.distantFromView[0].xyz, pointShadows.distantFromView[1].xyz,
        pointShadows.distantFromView[2].xyz));
    vec3 place = worldFromView * viewPos + pointShadows.distantEye.xyz;
    vec3 along = worldFromView * dx;
    vec3 across = worldFromView * dy;
    vec3 n = worldFromView * normal;
    // Beaches and flats by the water stay smooth; rocks there do not.
    strength *= mix(1.0, smoothstep(60.0, 700.0, place.z - pointShadows.distantState.z), smoothstep(0.75, 0.93, n.z));
    if (strength <= 0.01)
        return 1.0;
    // Laid on from three sides; two sizes, turned against each other and in no
    // simple ratio, so that no repeat shows across a wide view.
    vec3 side = n * n;
    side *= side;
    side = max(side / (side.x + side.y + side.z) - 0.1, 0.0);
    side /= side.x + side.y + side.z;
    const float turnCos = 0.8253, turnSin = 0.5646;
    const vec2 scales = vec2(1.0 / 7300.0, 1.0 / 26900.0);
    vec3 slope = vec3(0.0);
    float exposure = 0.0;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (side[axis] <= 0.0)
            continue;
        vec2 at = axis == 0 ? place.yz : axis == 1 ? place.xz : place.xy;
        vec2 atX = axis == 0 ? along.yz : axis == 1 ? along.xz : along.xy;
        vec2 atY = axis == 0 ? across.yz : axis == 1 ? across.xz : across.xy;
        vec3 small = textureGrad(distantCrags, at * scales.x, atX * scales.x, atY * scales.x).xyz;
        const mat2 turn = mat2(turnCos, -turnSin, turnSin, turnCos);
        vec3 large = textureGrad(distantCrags, turn * at * scales.y, turn * atX * scales.y, turn * atY * scales.y).xyz;
        vec2 rise = (small.xy * 2.0 - 1.0) + (large.xy * 2.0 - 1.0) * turn;
        slope += side[axis]
            * (axis == 0 ? vec3(0.0, rise) : axis == 1 ? vec3(rise.x, 0.0, rise.y) : vec3(rise, 0.0));
        exposure += side[axis] * (small.z + large.z - 1.0);
    }
    slope -= n * dot(slope, n);
    n = normalize(n - 1.15 * strength * slope);
    normal = n * worldFromView;
    // Broken ground scatters: no mirror-like glints on far hillsides.
    roughness = mix(roughness, max(roughness, 0.5), min(strength, 1.0));
    return clamp(1.0 + 0.9 * strength * exposure, 0.35, 1.35);
}
#endif
