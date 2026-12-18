#ifndef AMBIENT_OCCLUSION_GLSL
#define AMBIENT_OCCLUSION_GLSL
// [Shaders] vulkan ambient occlusion = native. The frame before left its
// occlusion, traced at half resolution from its finished depth, in
// ambientOcclusionHistory (R: occlusion, G: view depth). A fragment finds its
// own by reprojecting into that frame; history that belongs to another
// surface (disocclusions, moving objects) is rejected by depth and the
// fragment stays unoccluded. Applied to ambient and indirect light only.
#include "framestate.glsl"

layout(set = 2, binding = 17) uniform sampler2D ambientOcclusionHistory;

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
    vec4 clip = pointShadows.aoFromView * vec4(position, 1.0);
    // (Perspective: clip w is the view depth in the history frame.)
    if (clip.w <= 1.0)
        return 1.0;
    vec2 size = vec2(textureSize(ambientOcclusionHistory, 0));
    vec2 pixel = (clip.xy / clip.w * pointShadows.aoMap.xy + pointShadows.aoMap.zw) * size - 0.5;
    if (any(lessThan(pixel, vec2(-0.5))) || any(greaterThan(pixel, size - 0.5)))
        return 1.0;
    vec2 blend = fract(pixel);
    vec2 corner = (floor(pixel) + 1.0) / size;
    // Gather order: (i0,j1), (i1,j1), (i1,j0), (i0,j0).
    vec4 occlusion = textureGather(ambientOcclusionHistory, corner, 0);
    vec4 depths = textureGather(ambientOcclusionHistory, corner, 1);
    vec4 weights = vec4((1.0 - blend.x) * blend.y, blend.x * blend.y, blend.x * (1.0 - blend.y),
        (1.0 - blend.x) * (1.0 - blend.y)) + 0.02;
    // A history texel spans two pixels of a sloped surface.
    float tolerance = 0.02 * clip.w + 3.0 * slope + 1.0;
    weights *= clamp(1.5 - abs(depths - clip.w) / tolerance, 0.0, 1.0);
    float total = weights.x + weights.y + weights.z + weights.w;
    if (total < 1e-3)
        return 1.0;
    float result = clamp(dot(occlusion, weights) / total, 0.0, 1.0);
    return strength <= 1.0 ? mix(1.0, result, strength) : pow(result, strength);
}
#endif
