#ifndef CAUSTICS_GLSL
#define CAUSTICS_GLSL
// [Shaders] vulkan caustics: sunlight gathered into bright lines by the waves
// (Render::WaterLightFrame). Part of the light itself, so it falls on whatever
// is under water, keeps out of shadow, and shows from above and below alike.
// The pattern was baked from light refracted through waves
// (enhanced/tools/causticbake); the darker of two sliding layers looks like
// one that changes shape.
#include "framestate.glsl"

layout(set = 2, binding = 33) uniform sampler2D causticLight;

// Factor on the sunlight reaching a place in view space.
vec3 waterCaustics(vec3 viewPos)
{
    if ((fog.features.x & 512u) == 0u)
        return vec3(1.0);
    float strength = pointShadows.waterLight.y;
    float depth = pointShadows.waterLight.x
        - (dot(pointShadows.waterFromView[2].xyz, viewPos) + pointShadows.waterFromView[2].w);
    float range = length(viewPos);
    strength *= smoothstep(2.0, 30.0, depth) * exp(-depth / 1100.0) * (1.0 - smoothstep(4000.0, 7000.0, range));
    if (strength <= 0.01)
        return vec3(1.0);
    vec2 place = vec2(dot(pointShadows.waterFromView[0].xyz, viewPos) + pointShadows.waterFromView[0].w,
        dot(pointShadows.waterFromView[1].xyz, viewPos) + pointShadows.waterFromView[1].w);
    // Back up the refracted ray to where it entered the water.
    place += pointShadows.waterSun.xy * depth;
    float time = pointShadows.waterLight.z;
    // Out of focus right below the surface and far down.
    float blur = 2.6 * (1.0 - smoothstep(10.0, 110.0, depth)) + 2.5 * smoothstep(250.0, 1400.0, depth);
    const float width = 230.0;
    float lod = max(log2(range * 0.0009 * 512.0 / width), blur);
    vec2 at = place / width;
    vec2 other = mat2(0.7986, 0.6018, -0.6018, 0.7986) * place / (width * 1.31);
    vec3 a = textureLod(causticLight, at + time * vec2(0.055, 0.031) + 0.012 * sin(time * 0.9 + at.yx * 6.2832), lod).rgb;
    vec3 b = textureLod(causticLight, other - time * vec2(0.043, -0.049), lod).rgb;
    // Stored as square roots over a range of 9; the mean of the darker is 0.5
    // in focus and nears 1 as the layers blur.
    vec3 light = min(a * a, b * b) * 9.0 * mix(1.0 / 0.52, 1.0, smoothstep(1.5, 5.5, lod));
    return max(mix(vec3(1.0), light, strength), 0.0);
}
#endif
