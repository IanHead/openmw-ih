#ifndef FRAME_STATE_GLSL
#define FRAME_STATE_GLSL
// Frame-wide state of the data set (binding 12): point-light shadows, ambient
// occlusion and wetness. Matches PointShadowData in the Vulkan backend.
layout(std140, set = 2, binding = 12) uniform PointShadowState
{
    vec4 lights[16]; // main-view view-space position, radius (= far plane)
    mat4 viewToWorld;
    vec4 parameters; // count, face size (px), near plane, unused
    vec4 atlas; // 1/width, 1/height, width, height
    vec4 strength[4]; // per-light fade (0 = no shadow), four lights per vec4
    // x: ambient occlusion strength (ambientocclusion.glsl), zero when the
    // frame has none; z: its sampling radius in world units.
    // y: rain wetness of outdoor surfaces, 0 dry to 1 soaked.
    vec4 aoParameters;
    // Physical sky (Render::PhysicalSkyFrame, physicalsky.glsl); zero skySun.w
    // when the frame has none. skySun: world sun direction, exposure.
    // skyStars: brightness, latitude cosine and sine, map rotation (turns).
    // skyMoons: Secunda and Masser orbit angles, moon distance, sun disc
    // scale (1 / (2 tan(half the window's horizontal field of view))).
    // skyFloor: night sky floor colour, horizon dip.
    // skyExtra: x dither amplitude; y VAIO fog adjustment factor, z atmospheric
    // fog density, w eye height in world units (vaiofog.glsl).
    vec4 skySun;
    vec4 skyStars;
    vec4 skyMoons;
    vec4 skyFloor;
    vec4 skyExtra;
    // Cloud layers (skyclouds.glsl). skyClouds: horizon band formation rows of
    // the current and next weather, their blend, band strength. skyClouds2:
    // x band drift (turns), y cirrus strength, z storm layer strength, w
    // overcast dimming of the sky and haze (vaiofog.glsl skyOvercast).
    vec4 skyClouds;
    vec4 skyClouds2;
}
pointShadows;
#endif
