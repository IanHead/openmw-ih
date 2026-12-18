#version 450
#extension GL_GOOGLE_include_directive : require

// Surface, water, sky, distortion, overlay, solid surface. Fixed when creating a pipeline,
// allowing the driver to eliminate unrelated work and varyings.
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
layout(location = 5) in vec3 inNormal;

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
#ifdef BINDLESS
// Indices into the global texture array, constant per draw.
layout(location = 17) flat out uvec2 textureSlots;
#ifdef NATIVE_PBR
layout(location = 18) flat out uvec4 pbrSlots;
#endif
#endif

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

void main()
{
    InstanceData data = instances[gl_InstanceIndex];
#ifdef BINDLESS
    textureSlots = data.textureSlots.xy;
#ifdef NATIVE_PBR
    pbrSlots = data.pbrSlots;
#endif
#endif
    gl_Position = data.clipFromModel * vec4(inPosition, 1.0);
    bool reversedDepth = (data.lighting.z & 8u) != 0u;
    if (surfaceShader == 6u && !hardwareDepthClamp)
        gl_Position.z = clamp(gl_Position.z, 0.0, max(gl_Position.w, 0.0));
    if (surfaceShader == 2u)
        gl_Position.z = reversedDepth ? 0.0 : gl_Position.w;
    else if (surfaceShader == 1u)
        gl_Position.z = reversedDepth ? max(gl_Position.z, 0.0) : min(gl_Position.z, gl_Position.w);
    uv = vec2(dot(data.uvRow0.xyz, vec3(inUV, 1.0)), dot(data.uvRow1.xyz, vec3(inUV, 1.0)));
    maskUV = vec2(dot(data.maskRow0.xyz, vec3(inMaskUV, 1.0)), dot(data.maskRow1.xyz, vec3(inMaskUV, 1.0)));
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
    vec4 diffuse = (mode == 2u || mode == 4u) ? lightingColor : data.diffuse;
    vec3 ambient = (mode == 2u || mode == 3u) ? lightingColor.rgb : data.ambient.rgb;
    vec3 emission = (mode == 1u ? lightingColor.rgb : data.emission.rgb) * data.emission.a;
    vec3 specular = (mode == 5u ? vertexColor.rgb : data.specular.rgb) * data.ambient.a;
    skyDiffuse = data.diffuse;
    skyMoon = data.emission;
    skyAtmosphere = data.ambient;
    opacity = data.parameters.z;
    color = surfaceShader == 2u ? vertexColor * data.tint : diffuse * data.tint;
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
    viewPosition = litSurface || clipping || surfaceShader == 1u || fog.heightFog.x > 0.0
        ? (data.viewFromModel * vec4(inPosition, 1.0)).xyz : vec3(0.0);
    viewNormal = litSurface || surfaceShader == 1u || (writeNormals && surfaceShader != 2u)
        ? safeNormal(mat3(data.normalFromModel) * inNormal) : vec3(0.0, 0.0, 1.0);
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
    pbrInstance = uint(gl_InstanceIndex);
    sunDiffuseColor = ambient;
    sunSpecularColor = emission;
    specularColor = specular;
#else
    if (surfaceShader == 1u || surfaceShader == 2u || (data.lighting.z & 1u) == 0u)
        return;

    vec3 position = viewPosition;
    vec3 normal = viewNormal;
    bool hasSpecular = data.specular.w > 0.0 && any(notEqual(specular, vec3(0.0)));
    vec3 eye = hasSpecular ? safeNormal(-position) : vec3(0.0);
    vec3 direction = safeNormal(data.sunPosition.xyz);
    float facingSky = clamp(dot(normal, fog.worldUp.xyz) * fog.hemisphere.w, -1.0, 1.0);
    // Opposing hemispheres average to authored ambient, channel by channel.
    vec3 ambientLight = data.sunAmbient.rgb * (vec3(1.0) + fog.hemisphere.rgb * facingSky);
    vec3 lit = ambient * ambientLight + emission;
    lit += diffuse.rgb * data.sunDiffuse.rgb * max(dot(normal, direction), 0.0);
    if (receivesShadows)
        sunDiffuseColor = diffuse.rgb * data.sunDiffuse.rgb * max(dot(normal, direction), 0.0) * data.tint.rgb;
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
                + diffuse.rgb * lights[lightIndex].diffuse.rgb * max(dot(normal, toLight), 0.0));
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
