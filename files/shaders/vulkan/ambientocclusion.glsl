#ifndef AMBIENT_OCCLUSION_GLSL
#define AMBIENT_OCCLUSION_GLSL
// [Shaders] vulkan ambient occlusion = native. Before this pass shaded
// anything, its solid surfaces were laid down depth-only and their occlusion
// was traced at half resolution into ambientOcclusion (R: occlusion, G: view
// depth). A fragment reads the texels around its own pixel: the same frame, so
// nothing lags behind the camera and nothing has to be reprojected.
// Applied to ambient and indirect light only.
#include "framestate.glsl"

layout(set = 2, binding = 17) uniform sampler2D ambientOcclusion;

// [Shaders] vulkan rain wetness: how wet this surface is. Rain collects on
// what faces the sky; walls and undersides take less.
float surfaceWetness(vec3 normal)
{
    // (The per-view feature bit first: a push constant, no buffer read.)
    if ((lightingExtras & 2u) == 0u || (fog.features.x & 64u) == 0u)
        return 0.0;
    return pointShadows.aoParameters.y * mix(0.3, 1.0, clamp(dot(normal, fog.viewUp.xyz) * 0.5 + 0.5, 0.0, 1.0));
}

// Set once per fragment by main(); read by the lighting models.
float sceneAmbientOcclusion = 1.0;

// position: view space. slope: fwidth of its depth (per pixel).
float screenAmbientOcclusion(vec3 position, float slope)
{
    if ((lightingExtras & 1u) == 0u || (fog.features.x & 32u) == 0u)
        return 1.0;
    float strength = pointShadows.aoParameters.x;
    if (strength <= 0.0)
        return 1.0;
    float depth = -position.z;
    // Occlusion texel t was traced at depth texel 2t.
    vec2 size = vec2(textureSize(ambientOcclusion, 0));
    vec2 pixel = (gl_FragCoord.xy - 0.5) * 0.5;
    vec2 blend = fract(pixel);
    vec2 corner = (floor(pixel) + 1.0) / size;
    // Gather order: (i0,j1), (i1,j1), (i1,j0), (i0,j0).
    vec4 occlusion = textureGather(ambientOcclusion, corner, 0);
    vec4 behind = textureGather(ambientOcclusion, corner, 1) - depth;
    vec4 weights = vec4((1.0 - blend.x) * blend.y, blend.x * blend.y, blend.x * (1.0 - blend.y),
        (1.0 - blend.x) * (1.0 - blend.y)) + 0.02;
    // Texels of this surface: an occlusion texel spans two pixels of a slope.
    float tolerance = 0.02 * depth + 3.0 * slope + 1.0;
    vec4 own = weights * clamp(1.5 - abs(behind) / tolerance, 0.0, 1.0);
    float total = own.x + own.y + own.z + own.w;
    float result;
    if (total >= 1e-3)
        result = dot(occlusion, own) / total;
    else
    {
        // This surface is not in the occlusion's depth (alpha-tested,
        // groundcover, blended, first person). It stands in the solid scene:
        // take the occlusion of what lies behind it while that is within the
        // sampling radius, fading out over a second radius.
        float reach = max(pointShadows.aoParameters.z, 1.0);
        vec4 within = clamp(2.0 - behind / reach, 0.0, 1.0) * step(-tolerance, behind);
        vec4 around = weights * within;
        float found = around.x + around.y + around.z + around.w;
        if (found < 1e-3)
            return 1.0;
        result = mix(1.0, dot(occlusion, around) / found, dot(weights, within) / (weights.x + weights.y + weights.z + weights.w));
    }
    result = clamp(result, 0.0, 1.0);
    return strength <= 1.0 ? mix(1.0, result, strength) : pow(result, strength);
}
#endif
