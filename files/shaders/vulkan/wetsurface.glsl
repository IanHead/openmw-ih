#ifndef WET_SURFACE_GLSL
#define WET_SURFACE_GLSL
// [Shaders] vulkan wet surfaces: rain on PBR surfaces. After the features of
// Skyrim Community Shaders' Wetness Effects, written for this renderer: wet
// surfaces are darker and shinier, puddles gather on level ground and ripple,
// and what a roof shelters stays dry. The water film lies over the material as
// a second, smooth layer that reflects the sky.
#include "raincover.glsl"

// Defined by the sky shading (physicalsky.glsl, vaiofog.glsl).
bool physicalSkyView();
vec3 physicalSkyHaze(vec3 direction);

float wetNoise(vec2 p, uint seed)
{
    vec2 cell = floor(p);
    vec2 f = p - cell;
    f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    uvec2 c = uvec2(ivec2(cell));
    float a = float(rainHash(uvec3(c, seed)) >> 8u);
    float b = float(rainHash(uvec3(c + uvec2(1u, 0u), seed)) >> 8u);
    float d = float(rainHash(uvec3(c + uvec2(0u, 1u), seed)) >> 8u);
    float e = float(rainHash(uvec3(c + uvec2(1u, 1u), seed)) >> 8u);
    return mix(mix(a, b, f.x), mix(d, e, f.x), f.y) / 16777216.0;
}

// Slope of the rings that drops leave on a puddle. Each cell of a layer holds
// one drop per cycle, kept clear of the cell's edge; three layers turned
// against each other hide the grid.
vec2 wetRipples(vec2 world, float time, float intensity)
{
    vec2 slope = vec2(0.0);
    const mat2 turn = mat2(0.8, 0.6, -0.6, 0.8);
    vec2 p = world / 30.0;
    for (uint layer = 0u; layer < 3u; ++layer)
    {
        vec2 cell = floor(p);
        uvec2 c = uvec2(ivec2(cell));
        float phase = float(rainHash(uvec3(c, 91u + layer)) >> 16u) / 65536.0;
        float cycle = time * 1.3 + phase;
        vec3 random = rainRandom(uvec3(c, uint(int(floor(cycle))) * 7u + layer));
        if (random.z < 0.25 + 0.75 * intensity)
        {
            float age = fract(cycle);
            vec2 offset = p - cell - (0.34 + 0.32 * random.xy);
            float reach = length(offset);
            float ring = (reach - 0.32 * age) / 0.05;
            float envelope = exp(-ring * ring) * (1.0 - age) * (1.0 - age) * smoothstep(0.34, 0.26, reach);
            slope += transpose(turn) * (offset / max(reach, 1e-4)) * (sin(ring * 2.6) * envelope);
        }
        p = turn * p * 1.27 + vec2(17.3, 5.1);
    }
    return slope;
}

// What a mirror direction meets among the roofs and walls of the cover map:
// 0 open sky to 1 blocked.
float wetReflectionBlocked(vec3 relative, vec3 direction, float dither, int steps)
{
    if (pointShadows.rainCoverMap.w < 0.5)
        return 0.0;
    float blocked = 0.0;
    float travelled = 24.0 + 24.0 * dither;
    for (int i = 0; i < steps; ++i)
    {
        vec3 position = relative + direction * travelled;
        float above = rainTopHeight(position.xy) - position.z;
        // Grazing rays over uneven ground are not blocked by its bumps.
        blocked = max(blocked, smoothstep(6.0, 30.0 + 0.04 * travelled, above));
        if (blocked >= 1.0)
            break;
        travelled *= 1.55;
    }
    return blocked;
}

layout(set = 2, binding = 26) uniform sampler2D rainHistoryDepthMap;
layout(set = 2, binding = 27) uniform sampler2D rainHistoryColorMap;

// The last frame's picture where the reflected ray meets it (linear rgb; a:
// how far to trust it).
vec4 wetScreenReflection(vec3 relative, vec3 direction, float dither)
{
    if (pointShadows.rainHistoryEye.w < 0.5)
        return vec4(0.0);
    vec4 origin = pointShadows.rainHistoryClip * vec4(relative + pointShadows.rainHistoryEye.xyz, 1.0);
    vec4 step_ = pointShadows.rainHistoryClip * vec4(direction, 0.0);
    vec4 window = pointShadows.rainHistoryWindow;
    vec2 depth = pointShadows.rainHistoryDepth.xy;
    float before = 0.0;
    float travelled = 5.0 + 3.0 * dither;
    float slack = 2.0 + 0.004 * origin.w;
    for (int i = 0; i < 26; ++i)
    {
        vec4 clip = origin + step_ * travelled;
        vec2 uv = clip.xy / clip.w * window.xy + window.zw;
        if (clip.w <= 1.0 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
            return vec4(0.0);
        float scene = depth.y / (textureLod(rainHistoryDepthMap, uv, 0.0).r + depth.x);
        float behind = clip.w - abs(scene);
        if (behind > slack && behind < (travelled - before) * 1.5 + 25.0)
        {
            float near = before;
            float far = travelled;
            for (int j = 0; j < 5; ++j)
            {
                float middle = 0.5 * (near + far);
                clip = origin + step_ * middle;
                uv = clip.xy / clip.w * window.xy + window.zw;
                scene = depth.y / (textureLod(rainHistoryDepthMap, uv, 0.0).r + depth.x);
                if (clip.w - abs(scene) > slack)
                    far = middle;
                else
                    near = middle;
            }
            vec2 edge = smoothstep(vec2(0.0), vec2(0.08), min(uv, 1.0 - uv));
            return vec4(decodeSrgb(textureLod(rainHistoryColorMap, uv, 0.0).rgb), edge.x * edge.y);
        }
        before = travelled;
        travelled *= 1.29;
    }
    return vec4(0.0);
}

struct WetLayer
{
    // Light the film adds, and the share of the material's light it holds back.
    vec3 reflected;
    float held;
};

// geometric: view-space normal without the normal map.
WetLayer wetSurface(inout WareyaSurface s, vec3 geometric, vec3 ambient, bool foliage)
{
    WetLayer layer;
    layer.reflected = vec3(0.0);
    layer.held = 0.0;
    // (The per-view feature bit first: a push constant, no buffer read.)
    // The triangle's own normal: some meshes have vertex normals that point up
    // on their sides, or inwards.
    vec3 face = cross(dFdx(viewPosition), dFdy(viewPosition));
    if ((lightingExtras & 2u) == 0u || (fog.features.x & 64u) == 0u)
        return layer;
    vec4 rain = pointShadows.rainState;
    vec3 relative = rainRelative(viewPosition);
    if (relative.z < pointShadows.rainCoverHeight.z)
        return layer; // Under water.
    vec3 worldGeometric = rainRelative(geometric);
    vec3 worldNormal = rainRelative(s.normal);
    face *= (dot(face, s.viewDir) < 0.0 ? -1.0 : 1.0) / max(length(face), 1e-12);
    float faceUp = rainRelative(face).z;
    // A little off the surface: walls take the rain in front of them.
    float distance = length(relative);
    float exposure = rainExposure(relative + worldGeometric * 14.0 + vec3(0.0, 0.0, 14.0 + 0.004 * distance));
    if (exposure <= 0.0)
        return layer;

    vec3 world = relative + rainEye();
    float facing = clamp(worldNormal.z * 0.5 + 0.5, 0.0, 1.0);
    // Uneven soaking keeps large surfaces from turning evenly dark.
    float patches = mix(0.75, 1.0, wetNoise(world.xy / 170.0 + world.z / 300.0, 3u));
    float film = rain.x * exposure * mix(0.35, 1.0, smoothstep(0.2, 0.75, facing)) * patches;
    if (foliage)
        film *= 0.6;

    // Puddles: hollows of a noise field on level ground, filling up from the
    // deepest. Seen from far away only their average remains.
    float puddle = 0.0;
    float level = smoothstep(0.955, 0.99, min(worldGeometric.z, faceUp + 0.01));
    if (level > 0.0 && rain.y > 0.0 && !foliage)
    {
        float shore = mix(0.88, 0.61, rain.y);
        float hollows = 0.62 * wetNoise(world.xy / 310.0, 11u);
        // The finer octaves only where they can still decide.
        if (hollows > shore - 0.12 - 0.78)
            hollows += 0.27 * wetNoise(world.xy / 97.0, 12u);
        if (hollows > shore - 0.12 - 0.51 && distance < 3000.0)
            hollows += 0.11 * wetNoise(world.xy / 31.0, 13u);
        else
            hollows += 0.055;
        // The material's own relief: water sits in the joints first.
        float relief = 1.0 - clamp(worldNormal.z, 0.0, 1.0);
        float tone = dot(s.albedo, vec3(0.2126, 0.7152, 0.0722));
        hollows += (0.30 * relief + 0.10 * (0.5 - sqrt(clamp(tone, 0.0, 1.0))))
            * (1.0 - smoothstep(900.0, 2500.0, distance));
        puddle = smoothstep(shore, shore + 0.05, hollows) * level * smoothstep(0.5, 0.95, exposure);
        // Damp margin around the water.
        film = max(film, rain.x * exposure * smoothstep(shore - 0.12, shore, hollows) * level);
    }

    // Water in the pores darkens and saturates rough materials, not metal or
    // polished stone.
    float porous = clamp((sqrt(s.roughness) - 0.25) * 1.8, 0.0, 1.0) * (1.0 - s.metallicity);
    float soaked = max(film, puddle) * porous;
    s.albedo = pow(max(s.albedo, vec3(0.0)), vec3(1.0 + 0.15 * soaked)) * mix(1.0, 0.72, soaked);
    s.albedo *= mix(vec3(1.0), vec3(0.60, 0.61, 0.60), puddle);

    vec3 up = fog.viewUp.xyz;
    vec3 filmNormal = s.normal; // Its relief breaks the shine up.
    float glint = 0.0;
    if (puddle > 0.0)
    {
        float near = 1.0 - smoothstep(500.0, 1600.0, distance);
        vec2 slope = vec2(0.0);
        if (near > 0.0)
        {
            slope = wetRipples(world.xy, rain.w, rain.z) * (0.8 * near * min(rain.z * 3.0, 1.0));
            // An even grey sky hides ripples in a mirror; real ones show by the
            // darker and brighter parts of the sky, which the haze lacks.
            glint = clamp(dot(slope, normalize(relative.xy + vec2(1e-3))) * 3.0, -0.6, 1.5) * puddle;
            // Wind roughens the water between the drops.
            float time = rain.w;
            slope += (vec2(wetNoise(world.xy / 9.0 + time * vec2(1.3, 0.7), 21u),
                          wetNoise(world.xy / 9.0 - time * vec2(0.6, 1.1), 22u))
                         - 0.5)
                * (0.035 * near);
        }
        vec3 rippled = normalize(vec3(-slope, 1.0));
        // World to view: the transposed rows.
        vec3 water = rippled.x * pointShadows.rainWorldFromView[0].xyz
            + rippled.y * pointShadows.rainWorldFromView[1].xyz + rippled.z * pointShadows.rainWorldFromView[2].xyz;
        filmNormal = normalize(mix(filmNormal, water, puddle));
        s.normal = normalize(mix(s.normal, water, 0.85 * puddle));
        s.ao = mix(s.ao, 1.0, 0.7 * puddle);
    }
    float shine = max(film * film, puddle);
    s.roughness = mix(s.roughness, min(s.roughness, mix(0.16, 0.03, puddle)), shine);

    // The film's reflection of its surroundings: Schlick's curve, raised well
    // above water's own at steep angles. In the dim light of a rainy day the
    // true few percent vanish on 8-bit displays, and puddles read as stains.
    // Strong normal maps turn away from the viewer, which is no mirror seen
    // edge on.
    float cosine = clamp(max(dot(filmNormal, s.viewDir), 0.7 * dot(face, s.viewDir)), 0.0, 1.0);
    float grazing = 1.0 - cosine;
    float fresnel = mix(0.02, 0.14, puddle)
        + mix(0.98, 0.86, puddle) * grazing * grazing * grazing * mix(grazing, 1.0, puddle);
    // A broken film mirrors less than standing water.
    float strength = mix(0.4 * film, 1.0, puddle) * (foliage ? 0.3 : 1.0) * (1.0 - s.metallicity);
    float mirror = fresnel * strength;
    if (mirror < 0.012)
        return layer;
    vec3 direction = rainRelative(reflect(-s.viewDir, filmNormal));
    if (direction.z < 0.02)
        direction = normalize(vec3(direction.xy, 0.02));
    float dither = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    // Rough film gathers light from around the mirror direction.
    vec3 sky = physicalSkyView() ? physicalSkyHaze(normalize(direction + vec3(0.0, 0.0, 0.25 * (1.0 - puddle))))
                                 : fog.color.rgb;
    vec3 surroundings = ambient * 0.10;
    vec4 screen = vec4(0.0);
    if (mirror > mix(0.07, 0.03, puddle))
    {
        screen = wetScreenReflection(relative, direction, dither);
        screen.a *= max(puddle, 0.7 * film);
    }
    float blocked = 1.0;
    if (screen.a < 0.95)
        blocked = wetReflectionBlocked(relative, direction, dither, puddle > 0.05 ? 11 : 6);
    vec3 seen = mix(decodeSrgb(sky) * mix(1.0, 1.35, puddle), surroundings, blocked);
    seen = mix(seen, screen.rgb * mix(1.0, 1.2, puddle), screen.a);
    layer.reflected = seen * mirror * mix(0.5, 1.0, s.ao)
        * (1.0 + glint);
    layer.held = mirror;
    return layer;
}
#endif
