#ifndef FRAME_STATE_GLSL
#define FRAME_STATE_GLSL
// Frame-wide state of the data set (binding 12): point-light shadows, ambient
// occlusion, physical sky and rain. Matches PointShadowData in the Vulkan backend.
#ifndef FRAME_STATE_BINDING
#define FRAME_STATE_BINDING set = 2, binding = 12
#endif
layout(std140, FRAME_STATE_BINDING) uniform PointShadowState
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
    // Clouds (skyclouds.glsl). skyClouds: how much of the cumulus, broken,
    // overcast and storm decks shows. skyClouds2: y cirrus, z number of
    // sprites, w overcast dimming of the sky and haze (vaiofog.glsl
    // skyOvercast). More at the end.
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
    // Clouds, continued. skyCloudMotion: turns of the decks and of the cirrus,
    // phase of the decks' drift, strength of the sun's rays. skyCloudTint and
    // skyCloudSun: the weather's cloud and sun colours. skySprites, two per
    // sprite, far to near: place (km east, north, up of its base) and width;
    // cell (8 and up: storm), mirroring (1 or -1), opacity, whether it can
    // shape the sun's rays. skySpriteBounds: the direction of each sprite's
    // middle, and the cosine of the angle around it that holds all of it.
    vec4 skyCloudMotion;
    vec4 skyCloudTint;
    vec4 skyCloudSun;
    vec4 skySprites[48];
    vec4 skySpriteBounds[24];
    // Shade on distant land (Render::DistantLandFrame, distantland.glsl).
    // distantFromView: rows of the window view's rotation to world axes.
    // distantMap: the eye's place on each of two maps, map widths per world
    // unit, weight. distantState: eye height, distance the shade begins at,
    // height of the water, strength of the ambient shade.
    vec4 distantFromView[3];
    vec4 distantMap[2];
    // distantEye: the eye's place in the world; w: strength of the crags.
    vec4 distantState;
    vec4 distantEye;
    // Mist (mist.glsl). mistState: how much lies in low land and around
    // mountains, seconds. mistWind: how far it has drifted.
    vec4 mistState;
    vec4 mistWind;
    // Light under water (Render::WaterLightFrame, caustics.glsl).
    // waterFromView: rows of the window view's rotation to world axes, w: the
    // eye. waterLight: height of the surface, strength, seconds,
    // clarity (basic.frag, water). waterSun: how
    // far sunlight is carried sideways per unit of depth; z: strength of the
    // waves, w: of the foam (waterwaves.glsl).
    vec4 waterFromView[3];
    vec4 waterLight;
    vec4 waterSun;
    // Ripples (Render::RippleFrame): xy: the eye's place on their map, z: the
    // map's widths per world unit, w: whether there are any.
    vec4 waterRipples;
}
pointShadows;
#endif
