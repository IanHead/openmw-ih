#ifndef FRAME_STATE_GLSL
#define FRAME_STATE_GLSL
// Frame-wide state of the data set (binding 12): point-light shadows and the
// ambient occlusion history. Matches PointShadowData in the Vulkan backend.
layout(std140, set = 2, binding = 12) uniform PointShadowState
{
    vec4 lights[16]; // main-view view-space position, radius (= far plane)
    mat4 viewToWorld;
    vec4 parameters; // count, face size (px), near plane, unused
    vec4 atlas; // 1/width, 1/height, width, height
    vec4 strength[4]; // per-light fade (0 = no shadow), four lights per vec4
    // Ambient occlusion history (ambientocclusion.glsl): view space to the
    // clip space of the frame it was computed from; that clip xy to texture
    // coordinates (scale, offset); x: strength, zero without history.
    // aoParameters.y: rain wetness of outdoor surfaces, 0 dry to 1 soaked.
    mat4 aoFromView;
    vec4 aoMap;
    vec4 aoParameters;
}
pointShadows;
#endif
