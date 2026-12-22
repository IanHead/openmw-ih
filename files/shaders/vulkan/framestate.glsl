#ifndef FRAME_STATE_GLSL
#define FRAME_STATE_GLSL
// Frame-wide state of the data set (binding 12): point-light shadows, ambient
// occlusion, physical sky and rain. Matches PointShadowData in the Vulkan backend.
layout(std140, set = 2, binding = 12) uniform PointShadowState
{
    vec4 lights[16]; // main-view view-space position, radius (= far plane)
    mat4 viewToWorld;
    vec4 parameters; // count, face size (px), near plane, unused
    vec4 atlas; // 1/width, 1/height, width, height
    vec4 strength[4]; // per-light fade (0 = no shadow), four lights per vec4
    // x: ambient occlusion strength (ambientocclusion.glsl), zero when the
    // frame has none; z: its sampling radius in world units.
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
    // Rain (Render::RainFrame, raincover.glsl). rainWorldFromView: rows of the
    // window view's rotation to world axes; w: the eye in the world.
    // rainCoverMap: the eye's place on the map, its scale, whether it is valid.
    // rainCoverHeight: relative height of depth zero, height spanned, relative
    // water height, camera sheltered. rainState: surface wetness, puddle
    // level, rain intensity, seconds. rainFall: velocity, pattern period.
    // rainPattern: the falling pattern's offset. rainLight: light on drops
    // without a physical sky.
    // rainHistory: the last frame's snapshot (Clip: from positions relative to
    // its eye; Window: clip to texture coordinates; Depth: its projection's
    // depth coefficients; Eye: the eye's movement since, w whether it exists).
    vec4 rainWorldFromView[3];
    vec4 rainCoverMap;
    vec4 rainCoverHeight;
    vec4 rainState;
    vec4 rainFall;
    vec4 rainPattern;
    vec4 rainLight;
    mat4 rainHistoryClip;
    vec4 rainHistoryWindow;
    vec4 rainHistoryDepth;
    vec4 rainHistoryEye;
}
pointShadows;
#endif
