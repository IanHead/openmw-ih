#version 450
#extension GL_GOOGLE_include_directive : require

// Surface, water, sky, distortion, overlay, solid surface. Fixed when creating a pipeline,
// allowing the driver to eliminate unrelated work and varyings.
// 14 (MaterialShader::DepthOnly): the depth pre-pass, this stage alone, position only.
// 23 (MaterialShader::DepthCutout): the depth pre-pass of alpha-tested surfaces.
// 19 (MaterialShader::DepthShell): the same, pushed away from the viewer.
layout(constant_id = 0) const uint materialShader = 0u;
#ifdef NATIVE_PBR
const bool receivesShadows = materialShader == 11u || materialShader == 12u;
const uint surfaceShader = materialShader == 10u || materialShader == 12u || materialShader == 13u ? 5u : 0u;
#else
const bool receivesShadows = materialShader == 7u || materialShader == 8u;
const uint surfaceShader = materialShader == 7u ? 0u : materialShader == 8u ? 5u : materialShader;
#endif
layout(constant_id = 1) const bool writeNormals = true;
layout(constant_id = 2) const bool hardwareDepthClamp = true;

layout(push_constant) uniform SceneState
{
    vec4 color;
    vec4 range;
    vec4 worldUp;
    vec4 hemisphere;
    vec4 heightFog;
    vec4 viewUp;
    uvec4 features;
    vec4 depthProjection;
} fog;

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;
layout(location = 3) in float inAlpha;
layout(location = 4) in vec2 inMaskUV;
layout(location = 16) in vec2 inUV2;
layout(location = 5) in vec3 inNormal;
#ifdef INSTANCED
// Hardware-instanced surfaces (groundcover). Instance rate: the rows of this
// placement's affine instance-to-model matrix (rotation times uniform scale).
layout(location = 6) in vec4 inInstanceRow0;
layout(location = 7) in vec4 inInstanceRow1;
layout(location = 8) in vec4 inInstanceRow2;
// The draw's own record, constant over its instances (instance rate, zero
// stride). gl_InstanceIndex counts placements here, so inDraw.x names the
// draw's InstanceData. inDraw.y: 1 groundcover animation and fade, 2 stomp,
// 4 height-sensitive stomp, bits 3-4 stomp intensity, 32 grassLight; z, w: fade start and
// end view distances (float bits).
layout(location = 9) in uvec4 inDraw;
layout(location = 10) in vec4 inWorldRow0;
layout(location = 11) in vec4 inWorldRow1;
layout(location = 12) in vec4 inWorldRow2;
// xyz: world X and Y axes in model space; w: time and wind speed.
layout(location = 13) in vec4 inModelX;
layout(location = 14) in vec4 inModelY;
// World-space position of the player's feet.
layout(location = 15) in vec4 inPlayer;
#define DRAW_INDEX inDraw.x
#else
#define DRAW_INDEX uint(gl_InstanceIndex)
#endif

#include "sceneinstance.glsl"
#ifdef NATIVE_PBR
#include "srgb.glsl"
#endif

layout(std140, set = 2, binding = 2) uniform ShadowState
{
    mat4 matrices[8];
    mat4 regions[8];
    vec4 parameters;
    uvec4 flags;
} shadows;

layout(location = 0) out vec2 uv;
layout(location = 1) out vec4 color;
layout(location = 2) out flat vec3 alphaPolicy;
layout(location = 3) out vec2 maskUV;
layout(location = 4) out flat float materialKind;
layout(location = 5) out vec3 specularColor;
layout(location = 6) out vec4 skyDiffuse;
layout(location = 7) out vec4 skyMoon;
layout(location = 8) out vec4 skyAtmosphere;
layout(location = 9) out flat float opacity;
layout(location = 10) out vec4 screenPosition;
layout(location = 11) out vec3 viewPosition;
layout(location = 12) out vec3 viewNormal;
layout(location = 13) out float clipDistance;
layout(location = 14) out vec3 sunDiffuseColor;
layout(location = 15) out vec3 sunSpecularColor;
#ifdef NATIVE_PBR
layout(location = 16) flat out uint pbrInstance;
#endif
layout(location = 19) out vec2 uv2;
layout(location = 20) flat out uvec4 mapData;
layout(location = 22) flat out vec4 softParams;
#ifdef BINDLESS
// Indices into the global texture array, constant per draw.
layout(location = 17) flat out uvec2 textureSlots;
layout(location = 21) flat out uvec4 legacySlots;
#ifdef NATIVE_PBR
layout(location = 18) flat out uvec4 pbrSlots;
#endif
#endif

// The depth pre-pass draws surfaces once with the DepthOnly pipeline and then
// with their shading pipeline, compiled from this file with other constants
// and defines. Both must rasterize exactly the same depth and coverage.
invariant gl_Position;

vec3 safeNormal(vec3 value)
{
    return value * inversesqrt(max(dot(value, value), 1e-12));
}
float specularTerm(vec3 normal, vec3 direction, vec3 eye, float shininess)
{
    if (dot(normal, direction) <= 0.0 || shininess <= 0.0)
        return 0.0;
    return pow(max(dot(normal, safeNormal(direction + eye)), 0.0), max(shininess, 1e-4));
}

#ifdef INSTANCED
// OpenMW's groundcover animation (compatibility/groundcover.vert): wind
// harmonics by world position, plus bending away from the player's feet.
vec2 groundcoverDisplacement(vec3 worldPosition, float height)
{
    // The whole displacement scales with height; rooted vertices stay put.
    if (height <= 0.0)
        return vec2(0.0);
    float time = inModelX.w;
    vec3 windVec = vec3(vec2(inModelY.w), 1.0);
    float v = length(windVec);
    vec2 displace = 2.0 * windVec.xy + 0.1;
    vec2 harmonics = (1.0 - 0.10 * v) * sin(1.0 * time + worldPosition.xy / 1100.0);
    harmonics += (1.0 - 0.04 * v) * cos(2.0 * time + worldPosition.xy / 750.0);
    harmonics += (1.0 + 0.14 * v) * sin(3.0 * time + worldPosition.xy / 500.0);
    harmonics += (1.0 + 0.28 * v) * sin(5.0 * time + worldPosition.xy / 200.0);
    vec2 stomp = vec2(0.0);
    if ((inDraw.y & 2u) != 0u)
    {
        // Maximum distance from the player that grass is affected by
        // stomping, and the maximum distance stomping can move it: gentle,
        // reduced and MGE XE intensity.
        uint level = (inDraw.y >> 3u) & 3u;
        float range = level == 0u ? 50.0 : level == 1u ? 80.0 : 150.0;
        float push = level == 0u ? 20.0 : level == 1u ? 40.0 : 60.0;
        vec2 away = worldPosition.xy - inPlayer.xy;
        float d = length(away);
        if (d < range && d > 0.0)
            stomp = (push / d - push / range) * away;
        if ((inDraw.y & 4u) != 0u)
            stomp *= clamp((worldPosition.z - inPlayer.z) / height, 0.0, 1.0);
    }
    return clamp(0.02 * height, 0.0, 1.0) * (harmonics * displace + stomp);
}
#endif

// Lambert term toward a light. Groundcover is lit from both sides, dimmed
// where the lit side faces away from the viewer (OpenMW's GROUNDCOVER lambert).
float diffuseTerm(vec3 normal, vec3 toLight, vec3 position)
{
    float lambert = dot(normal, toLight);
#ifdef INSTANCED
    if ((inDraw.y & 1u) != 0u)
    {
        float eyeCosine = dot(normal, safeNormal(position));
        if (lambert < 0.0)
        {
            lambert = -lambert;
            eyeCosine = -eyeCosine;
        }
        return lambert * clamp(-8.0 * (1.0 - 0.3) * eyeCosine + 1.0, 0.3, 1.0);
    }
#endif
    return max(lambert, 0.0);
}

#if !defined(NATIVE_PBR) && !defined(INSTANCED)
#define RAIN_VERTEX
#include "rain.glsl"
#endif

void main()
{
    InstanceData data = instances[DRAW_INDEX];
#if !defined(NATIVE_PBR) && !defined(INSTANCED)
    if (materialShader == RainMaterial)
    {
#ifdef BINDLESS
        textureSlots = uvec2(0u);
        legacySlots = uvec4(0u);
#endif
        rainVertex(data);
        return;
    }
#endif
#ifdef BINDLESS
    textureSlots = data.textureSlots.xy;
    legacySlots = data.legacySlots;
#ifdef NATIVE_PBR
    pbrSlots = data.pbrSlots;
#endif
#endif
#ifdef INSTANCED
    vec4 instancePosition = vec4(inPosition, 1.0);
    vec3 modelPosition = vec3(dot(inInstanceRow0, instancePosition), dot(inInstanceRow1, instancePosition),
        dot(inInstanceRow2, instancePosition));
    vec3 modelNormal = vec3(dot(inInstanceRow0.xyz, inNormal), dot(inInstanceRow1.xyz, inNormal),
        dot(inInstanceRow2.xyz, inNormal));
    bool groundcover = (inDraw.y & 1u) != 0u;
    float groundcoverFade = 1.0;
    bool groundcoverCulled = false;
    if (groundcover)
    {
        vec4 placed = vec4(modelPosition, 1.0);
        vec3 worldPosition = vec3(dot(inWorldRow0, placed), dot(inWorldRow1, placed), dot(inWorldRow2, placed));
        vec2 displacement = groundcoverDisplacement(worldPosition, inPosition.z);
        modelPosition += inModelX.xyz * displacement.x + inModelY.xyz * displacement.y;
        float fadeStart = uintBitsToFloat(inDraw.z);
        float fadeEnd = uintBitsToFloat(inDraw.w);
        if (fadeEnd > 0.0)
        {
            // Whole instances vanish past the rendering distance; nearer
            // ones fade out by their own view distance.
            vec4 origin = vec4(inInstanceRow0.w, inInstanceRow1.w, inInstanceRow2.w, 1.0);
            groundcoverCulled = length((data.viewFromModel * origin).xyz) > fadeEnd;
            float viewDistance = length((data.viewFromModel * vec4(modelPosition, 1.0)).xyz);
            groundcoverFade = 1.0 - smoothstep(fadeStart, fadeEnd, viewDistance);
        }
    }
#else
    vec3 modelPosition = inPosition;
    vec3 modelNormal = inNormal;
#endif
#ifndef INSTANCED
    // The atmosphere dome's lowest row (vertex alpha 0) lies at the horizon,
    // while the drawn world ends a little below it; under the physical sky the
    // clear colour must not show between them.
    if (surfaceShader == 2u && (fog.features.x & 128u) != 0u && int(data.parameters.w) == 4 && inColor.a < 0.5)
        modelPosition.z -= 0.25 * length(modelPosition.xy);
#endif
    gl_Position = data.clipFromModel * vec4(modelPosition, 1.0);
#ifdef INSTANCED
    if (groundcoverCulled)
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
#if defined(BINDLESS) && !defined(NATIVE_PBR)
    if (materialShader == 23u)
    {
        uv = vec2(dot(data.uvRow0.xyz, vec3(inUV, 1.0)), dot(data.uvRow1.xyz, vec3(inUV, 1.0)));
        float vertexAlpha = inAlpha < 0.0 ? inColor.a : inAlpha;
        color = vec4(groundcover ? groundcoverFade
                                 : (data.lighting.w == 2u || data.lighting.w == 4u ? vertexAlpha : data.diffuse.a) * data.tint.a);
        alphaPolicy = vec3(data.parameters.x, 0.0, 0.0);
        return;
    }
#endif
#else
    // Depth pre-pass: no fragment stage reads the outputs.
    if (materialShader == 14u)
        return;
#ifdef BINDLESS
    // MaterialShader::DepthCutout: what basic.frag tells its holes by.
    if (materialShader == 23u)
    {
        uv = vec2(dot(data.uvRow0.xyz, vec3(inUV, 1.0)), dot(data.uvRow1.xyz, vec3(inUV, 1.0)));
        float vertexAlpha = inAlpha < 0.0 ? inColor.a : inAlpha;
        color = vec4((data.lighting.w == 2u || data.lighting.w == 4u ? vertexAlpha : data.diffuse.a) * data.tint.a);
        alphaPolicy = vec3(data.parameters.x, 0.0, 0.0);
        return;
    }
#endif
    // Terrain occluder shell (MaterialShader::DepthShell): the same surface
    // pushed fog.color.x units away from the viewer along view depth. Each
    // vertex keeps its pixel; fog.depthProjection holds the projection's
    // depth and w rows (clip z = x * view z + y, clip w = z * view z + w).
    //
    // The pushed depth is set per vertex and interpolated like any clip z.
    // With h(w) = clip z' as a function of the vertex's clip w, the
    // interpolated shell lies at least the push distance behind the real
    // surface wherever h is concave (Jensen). w / (w + d) is concave only on
    // w > -d: a vertex farther than d behind the eye lands on the other
    // branch of the hyperbola, and the shell of a triangle that runs past
    // the camera (a long wall beside the viewer) then came out in front of
    // the wall near the screen edge and hid it. Vertices behind the eye plane
    // therefore take the depth of a point d in front of the eye, which
    // continues h along its tangent at w = 0 and keeps it concave everywhere.
    if (materialShader == 19u)
    {
        vec4 p = fog.depthProjection;
        float viewZ = min((gl_Position.w - p.w) / p.z - fog.color.x, -fog.color.x);
        gl_Position.z = (p.x * viewZ + p.y) / (p.z * viewZ + p.w) * gl_Position.w;
        return;
    }
#endif
    bool reversedDepth = (data.lighting.z & 8u) != 0u;
    if (surfaceShader == 6u && !hardwareDepthClamp)
        gl_Position.z = clamp(gl_Position.z, 0.0, max(gl_Position.w, 0.0));
    if (surfaceShader == 2u)
        gl_Position.z = reversedDepth ? 0.0 : gl_Position.w;
    else if (surfaceShader == 1u)
        gl_Position.z = reversedDepth ? max(gl_Position.z, 0.0) : min(gl_Position.z, gl_Position.w);
    uv = vec2(dot(data.uvRow0.xyz, vec3(inUV, 1.0)), dot(data.uvRow1.xyz, vec3(inUV, 1.0)));
    maskUV = vec2(dot(data.maskRow0.xyz, vec3(inMaskUV, 1.0)), dot(data.maskRow1.xyz, vec3(inMaskUV, 1.0)));
    uv2 = vec2(dot(data.uv2Row0.xyz, vec3(inUV2, 1.0)), dot(data.uv2Row1.xyz, vec3(inUV2, 1.0)));
    mapData = data.mapData;
#ifdef INSTANCED
    // basic.frag: this one's light comes in linear space.
    if ((inDraw.y & 33u) == 33u && (surfaceShader == 0u || surfaceShader == 5u))
        mapData.w = 30u;
#endif
    softParams = data.softParams;
    bool softSurface = (floatBitsToUint(softParams.w) & 1u) != 0u;
    // The clustered-lights bit would round away the low flags read from this float.
    alphaPolicy = vec3(data.parameters.xy, float(data.lighting.z & ~ClusteredLightsFlag));
    materialKind = data.parameters.w;
    if (surfaceShader == 1u)
        uv = (inPosition.xy + data.emission.xy) * (3.0 / (8192.0 * 5.0));

    vec4 vertexColor = vec4(inColor.rgb, inAlpha < 0.0 ? inColor.a : inAlpha);
    uint mode = data.lighting.w;
    vec4 lightingColor = vertexColor;
#ifdef NATIVE_PBR
    if (mode >= 1u && mode <= 4u)
        lightingColor.rgb = decodeSrgb(lightingColor.rgb);
#endif
    // Shadow casters (6) take per-vertex alpha in ambient-and-diffuse mode
    // only, as OpenGL's shadow casting shader does.
    vec4 diffuse = (mode == 2u || (mode == 4u && surfaceShader != 6u)) ? lightingColor : data.diffuse;
    vec3 ambient = (mode == 2u || mode == 3u) ? lightingColor.rgb : data.ambient.rgb;
    vec3 emission = (mode == 1u ? lightingColor.rgb : data.emission.rgb) * data.emission.a;
    vec3 specular = (mode == 5u ? vertexColor.rgb : data.specular.rgb) * data.ambient.a;
#ifdef INSTANCED
    // OpenMW's groundcover takes no material or vertex colours: some grass mods have stones whose
    // vertex colours are all black.
    if (groundcover)
    {
        diffuse = vec4(1.0);
        ambient = vec3(1.0);
        emission = vec3(0.0);
        specular = vec3(0.0);
    }
#endif
    skyDiffuse = data.diffuse;
    skyMoon = data.emission;
    skyAtmosphere = data.ambient;
    opacity = data.parameters.z;
    color = surfaceShader == 2u ? vertexColor * data.tint : diffuse * data.tint;
#ifdef INSTANCED
    // OpenMW's groundcover takes alpha from the texture and the distance fade
    // alone; material and vertex alpha do not take part.
    if (groundcover)
        color.a = groundcoverFade;
#endif
    if (surfaceShader == 1u)
    {
        // Water computes its own optical opacity, independent of mesh alpha.
        color = data.tint;
        skyDiffuse = data.sunAmbient;
        // Water_World_Alpha describes opacity through an actor-height column
        // of water. Convert it to log2 extinction here, rather than adding a
        // logarithm to every water fragment. The flat varying stays constant.
        const float referenceDepth = 128.0;
        opacity = -log2(max(1.0 - clamp(data.parameters.z, 0.0, 1.0), 1e-6)) / referenceDepth;
    }
    specularColor = vec3(0.0);
    sunDiffuseColor = vec3(0.0);
    sunSpecularColor = vec3(0.0);
    if (surfaceShader == 1u)
        sunDiffuseColor = data.sunDiffuse.rgb; // Lights its foam.
    screenPosition = gl_Position;
    if (surfaceShader == 4u)
    {
        viewPosition = vec3(0.0);
        viewNormal = vec3(0.0, 0.0, 1.0);
        clipDistance = 1.0;
        return;
    }
    bool clipping = (data.lighting.z & 4u) != 0u;
    bool litSurface = (surfaceShader == 0u || surfaceShader == 5u) && (data.lighting.z & 1u) != 0u;
    // Window and reflection passes do not write normal attachments. Unlit
    // surfaces in those passes need neither a view transform nor normalized
    // normals; fog already uses reciprocal clip W in the fragment shader.
    // The physical sky's fog (vaiofog.glsl) needs every surface's position.
    bool shimmer = data.mapData.w == 12u && (surfaceShader == 0u || surfaceShader == 5u || surfaceShader == 22u);
    viewPosition = litSurface || shimmer || clipping || softSurface || surfaceShader == 1u || surfaceShader == 2u || surfaceShader == 22u
            || fog.heightFog.x > 0.0 || (fog.features.x & 128u) != 0u
        ? (data.viewFromModel * vec4(modelPosition, 1.0)).xyz : vec3(0.0);
    viewNormal = litSurface || shimmer || softSurface || surfaceShader == 1u || (writeNormals && surfaceShader != 2u)
        ? safeNormal(mat3(data.normalFromModel) * modelNormal) : vec3(0.0, 0.0, 1.0);
    if (receivesShadows)
    {
        vec4 receiver = vec4(viewPosition + viewNormal * shadows.parameters.z, 1.0);
        skyDiffuse = shadows.matrices[0] * receiver;
        skyMoon = shadows.flags.x > 1u ? shadows.matrices[1] * receiver : vec4(0.0);
        skyAtmosphere = shadows.flags.x > 2u ? shadows.matrices[2] * receiver : vec4(0.0);
        screenPosition = shadows.flags.x > 3u ? shadows.matrices[3] * receiver : vec4(0.0);
    }
    clipDistance = clipping ? dot(vec4(viewPosition, 1.0), data.clipPlane) : 1.0;
#ifdef NATIVE_PBR
    pbrInstance = DRAW_INDEX;
    sunDiffuseColor = ambient;
    sunSpecularColor = emission;
    specularColor = specular;
#else
#ifndef INSTANCED
    if ((surfaceShader == 0u || surfaceShader == 5u || surfaceShader == 22u) && data.mapData.w == 1u)
    {
        sunDiffuseColor = inNormal; // Its place in the fire (fireandsmoke.glsl).
        if (inNormal.z > 0.7 && inNormal.z < 0.9) // A candle's smoke.
            specularColor = min(data.sunAmbient.rgb + 0.4 * data.sunDiffuse.rgb, vec3(1.0));
    }
    if ((surfaceShader == 0u || surfaceShader == 5u || surfaceShader == 22u) && data.mapData.w == 5u)
        sunDiffuseColor = inNormal; // Its place in a stream of vapour.
    if ((surfaceShader == 0u || surfaceShader == 5u || surfaceShader == 22u) && data.mapData.w >= 11u)
        sunDiffuseColor = modelPosition; // spell.glsl, enchant.glsl
#endif
    if (surfaceShader == 1u || surfaceShader == 2u || (data.lighting.z & 1u) == 0u)
        return;

#ifndef INSTANCED
    // Smoke (fireandsmoke.glsl) takes light from every side.
    if ((surfaceShader == 0u || surfaceShader == 5u) && data.mapData.w == 2u)
    {
        // A whole plume: by the light in its middle, not at its quad's rim.
        vec3 lit = viewPosition;
        if (inUV2.y < 0.0)
            lit.x += (inUV.x * 2.0 - 1.0) * inUV2.y * inUV2.x;
        vec3 lamps = rainLamps(data, lit, pointLightRange(data.lighting, lit), 24u);
        specularColor = min(data.sunAmbient.rgb + 0.15 * data.sunDiffuse.rgb + 0.7 * lamps, vec3(1.2));
        skyDiffuse = vec4(min(data.sunDiffuse.rgb, vec3(1.2)), 0.0);
        // Its place in the cloud, and the way to the sun or, without one, up.
        sunDiffuseColor = inNormal;
        sunSpecularColor = dot(data.sunDiffuse.rgb, vec3(1.0)) > 0.03 ? safeNormal(data.sunPosition.xyz) : fog.worldUp.xyz;
        return;
    }
#endif
    vec3 position = viewPosition;
    vec3 normal = viewNormal;
#ifdef INSTANCED
    if (mapData.w == 30u)
    {
        // Grass beside ground lit by pbrwareya.glsl: the same light by the same
        // rules, or it stands out from it, most of all by night. Blades are
        // thin and lie every way: they take light much as the ground does
        // (their normals lean up), some passes through them, and little
        // reaches down between them. After an idea from the grass lighting of
        // Skyrim's Community Shaders.
        vec3 up = dot(fog.worldUp.xyz, fog.worldUp.xyz) > 0.5 ? fog.worldUp.xyz : normal;
        vec3 leaning = safeNormal((dot(normal, up) < 0.0 ? -normal : normal) + 1.2 * up);
        float open = mix(0.3, 1.0, smoothstep(0.0, 36.0, inPosition.z));
        vec3 look = safeNormal(position);
        const vec3 gamma = vec3(2.2);
        // wpbrAmbientGuess for rough ground that looks up, 1.6, less what the blades hide.
        vec3 sum = pow(max(ambient * data.sunAmbient.rgb, vec3(0.0)), gamma) * mix(0.8, 1.5, dot(leaning, up) * 0.5 + 0.5) * open;
        vec3 sunward = safeNormal(data.sunPosition.xyz);
        float through = max(dot(look, sunward), 0.0);
        float direct = max(dot(leaning, sunward), 0.0) * 0.85 + 0.45 * through * through * through * open;
        vec3 sunlight = pow(max(diffuse.rgb * data.sunDiffuse.rgb, vec3(0.0)), gamma) * direct * mix(0.55, 1.0, open);
        sum += sunlight;
        uvec4 lamps = pointLightRange(data.lighting, position);
        bool endless = pointLightClassic(data.lighting);
        for (uint i = 0u; i < lamps.y; ++i)
        {
            uint lamp = pointLightIndex(lamps, i);
            vec4 falloff = lights[lamp].attenuation;
            vec3 delta = lights[lamp].position.xyz - position;
            float distance = length(delta);
            if (!endless && (falloff.w <= 0.0 || distance >= falloff.w))
                continue;
            float reach = 1.0 / max(dot(falloff.xyz, vec3(1.0, distance, distance * distance)), 1e-6);
            if (!endless)
            {
                float fade = clamp((distance / falloff.w - 0.75) / 0.25, 0.0, 1.0);
                fade = 1.0 - fade * fade;
                reach *= fade * fade;
            }
            reach *= pointLightFarFade(data.lighting, position, falloff.w);
            vec3 toLamp = delta / max(distance, 1e-6);
            float past = max(dot(look, toLamp), 0.0);
            float lambert = 0.75 * clamp((dot(leaning, toLamp) + 0.3) / 1.3, 0.0, 1.0) + 0.3 * past * past * past;
            sum += pow(max(reach * ambient * lights[lamp].ambient.rgb, vec3(0.0)), gamma) * open
                + pow(max(reach * diffuse.rgb * lights[lamp].diffuse.rgb, vec3(0.0)), gamma) * lambert * mix(0.5, 1.0, open);
        }
        vec3 tint = pow(max(data.tint.rgb, vec3(0.0)), gamma);
        color.rgb = (sum + pow(max(emission, vec3(0.0)), gamma)) * tint;
        sunDiffuseColor = receivesShadows ? sunlight * tint : vec3(0.0);
        specularColor = vec3(0.0);
        return;
    }
#endif
    bool hasSpecular = data.specular.w > 0.0 && any(notEqual(specular, vec3(0.0)));
    vec3 eye = hasSpecular ? safeNormal(-position) : vec3(0.0);
    vec3 direction = safeNormal(data.sunPosition.xyz);
    float facingSky = clamp(dot(normal, fog.worldUp.xyz) * fog.hemisphere.w, -1.0, 1.0);
    // Opposing hemispheres average to authored ambient, channel by channel.
    vec3 ambientLight = data.sunAmbient.rgb * (vec3(1.0) + fog.hemisphere.rgb * facingSky);
    vec3 lit = ambient * ambientLight + emission;
    float sunLambert = diffuseTerm(normal, direction, position);
    lit += diffuse.rgb * data.sunDiffuse.rgb * sunLambert;
    if (receivesShadows)
        sunDiffuseColor = diffuse.rgb * data.sunDiffuse.rgb * sunLambert * data.tint.rgb;
    vec3 highlights = vec3(0.0);
    if (hasSpecular && any(notEqual(data.sunSpecular.rgb, vec3(0.0))))
        highlights = specular * data.sunSpecular.rgb * specularTerm(normal, direction, eye, data.specular.w);
    if (receivesShadows)
        sunSpecularColor = highlights * data.tint.rgb;
    bool classic = pointLightClassic(data.lighting);
    uvec4 range = pointLightRange(data.lighting, position);
    for (uint i = 0u; i < range.y; ++i)
    {
        uint lightIndex = pointLightIndex(range, i);
        vec4 falloff = lights[lightIndex].attenuation;
        vec3 delta = lights[lightIndex].position.xyz - position;
        float distanceSquared = dot(delta, delta);
        // Reject lights outside their radius before computing a square root
        // and reading the rest of their shading data. Classic falloff has no
        // finite radius and must retain its original attenuation behavior.
        if (!classic && (falloff.w <= 0.0 || distanceSquared >= falloff.w * falloff.w))
            continue;
        float distance = sqrt(distanceSquared);
        vec3 toLight = delta / max(distance, 1e-6);
        float attenuation = 1.0 / max(dot(falloff.xyz, vec3(1.0, distance, distance * distance)), 1e-6);
        if (!classic)
        {
            float fade = clamp((distance / max(falloff.w, 1e-6) - 0.75) / 0.25, 0.0, 1.0);
            fade = 1.0 - fade * fade;
            attenuation *= fade * fade;
        }
        attenuation *= pointLightFarFade(data.lighting, position, falloff.w);
        lit += attenuation
            * (ambient * lights[lightIndex].ambient.rgb
                + diffuse.rgb * lights[lightIndex].diffuse.rgb * diffuseTerm(normal, toLight, position));
        if (hasSpecular)
        {
            vec3 lightSpecular = lights[lightIndex].specular.rgb;
            if (any(notEqual(lightSpecular, vec3(0.0))))
                highlights += attenuation * specular * lightSpecular
                    * specularTerm(normal, toLight, eye, data.specular.w);
        }
    }
    color.rgb = max(lit, vec3(0.0)) * data.tint.rgb;
    specularColor = max(highlights, vec3(0.0)) * data.tint.rgb;
#endif
}
