#version 450
#extension GL_GOOGLE_include_directive : require
#ifdef BINDLESS
#extension GL_EXT_nonuniform_qualifier : require
#endif

#include "heightfog.glsl"

layout(constant_id = 0) const uint materialShader = 0u;
#ifdef NATIVE_PBR
const bool receivesShadows = materialShader == 11u || materialShader == 12u;
const uint surfaceShader = materialShader == 10u || materialShader == 12u || materialShader == 13u ? 5u : 0u;
#else
const bool receivesShadows = materialShader == 7u || materialShader == 8u;
const uint surfaceShader = materialShader == 7u ? 0u : materialShader == 8u ? 5u : materialShader;
#endif
layout(constant_id = 1) const bool writeNormals = true;
// Lighting extras compiled into this pipeline (BackendOptions): 1 native
// ambient occlusion, 2 wet surfaces. Zero removes their code entirely.
layout(constant_id = 3) const uint lightingExtras = 0u;

#ifdef BINDLESS
// One global array of every resident texture (descriptor indexing). Slots
// differ between draws merged into one indirect call, so every access must
// index the array directly with nonuniformEXT: glslang drops the qualifier
// when a sampler is passed through a function parameter.
layout(set = 0, binding = 0) uniform sampler2D bindlessTextures[];
layout(location = 17) flat in uvec2 textureSlots;
#define bindlessTexture(slot) bindlessTextures[nonuniformEXT(slot)]
#define diffuseMap bindlessTexture(textureSlots.x)
#define blendMap bindlessTexture(textureSlots.y)
#else
layout(set = 0, binding = 0) uniform sampler2D diffuseMap;
layout(set = 1, binding = 0) uniform sampler2D blendMap;
// Set 4: legacy NiTexturingProperty secondary maps.
layout(set = 4, binding = 0) uniform sampler2D legacyDarkMap;
layout(set = 4, binding = 1) uniform sampler2D legacyDetailMap;
layout(set = 4, binding = 2) uniform sampler2D legacyDecalMap;
layout(set = 4, binding = 3) uniform sampler2D legacyEmissiveMap;
#endif
#ifdef NATIVE_PBR
#include "sceneinstance.glsl"
#else
layout(set = 3, binding = 0) uniform sampler2D opaqueWaterDepth;
// Scene colour before water (screen-space reflections); 1x1 white when absent.
layout(set = 3, binding = 1) uniform sampler2D waterSceneColor;
#include "waterssr.glsl"
#include "rainripples.glsl"
#include "waterwaves.glsl"
#endif

// Opaque scene depth snapshot captured before transparent/particle draws.
layout(set = 5, binding = 0) uniform sampler2D opaqueSceneDepth;
layout(push_constant) uniform SceneState
{
    vec4 color;
    vec4 range;
    vec4 worldUp;
    vec4 hemisphere;
    vec4 heightFog;
    // xyz: unit view-space world up; w: terrain blending distance.
    vec4 viewUp;
    // x: Render::SceneFeature bits; y: point-light shadow count.
    uvec4 features;
    // View distance from depth d: |(y - d*w) / (d*z - x)|.
    vec4 depthProjection;
}
fog;

layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 color;
layout(location = 2) in flat vec3 alphaPolicy;
layout(location = 3) in vec2 maskUV;
layout(location = 4) in flat float materialKind;
layout(location = 5) in vec3 specularColor;
layout(location = 6) in vec4 skyDiffuse;
layout(location = 7) in vec4 skyMoon;
layout(location = 8) in vec4 skyAtmosphere;
layout(location = 9) in flat float opacity;
layout(location = 10) in vec4 screenPosition;
layout(location = 11) in vec3 viewPosition;
layout(location = 12) in vec3 viewNormal;
layout(location = 13) in float clipDistance;
layout(location = 14) in vec3 sunDiffuseColor;
layout(location = 15) in vec3 sunSpecularColor;
#ifdef NATIVE_PBR
layout(location = 16) flat in uint pbrInstance;
#endif
layout(location = 19) in vec2 uv2;
layout(location = 20) in flat uvec4 mapData;
layout(location = 22) in flat vec4 softParams;
#ifdef BINDLESS
layout(location = 21) flat in uvec4 legacySlots;
#endif
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outNormals;

// Fixed sampler bindings avoid requiring descriptor indexing or dynamically
// indexed sampler arrays on low-end Vulkan 1.1 devices.
layout(std140, set = 2, binding = 2) uniform ShadowState
{
    mat4 matrices[8];
    mat4 regions[8];
    vec4 parameters;
    uvec4 flags;
} shadows;
layout(set = 2, binding = 3) uniform sampler2D shadowMap0;
layout(set = 2, binding = 4) uniform sampler2D shadowMap1;
layout(set = 2, binding = 5) uniform sampler2D shadowMap2;
layout(set = 2, binding = 6) uniform sampler2D shadowMap3;
layout(set = 2, binding = 7) uniform sampler2D shadowMap4;
layout(set = 2, binding = 8) uniform sampler2D shadowMap5;
layout(set = 2, binding = 9) uniform sampler2D shadowMap6;
layout(set = 2, binding = 10) uniform sampler2D shadowMap7;

// Bilinear percentage-closer comparison of the 2x2 texels around position, in
// one gather. Gather components: x (i0,j1), y (i1,j1), z (i1,j0), w (i0,j0).
float shadowCompare(sampler2D map, vec3 position)
{
    vec2 size = vec2(textureSize(map, 0));
    vec2 pixel = position.xy * size - .5;
    vec2 blend = fract(pixel);
    vec4 depths = textureGather(map, (floor(pixel) + 1.0) / size, 0);
    vec4 lit = step(vec4(position.z), depths);
    return mix(mix(lit.w, lit.z, blend.x), mix(lit.x, lit.y, blend.x), blend.y);
}

// Vogel (golden-angle) disc: even coverage for any tap count, rotated per pixel.
vec2 vogelDisc(int index, int count, float rotation)
{
    float radius = sqrt((float(index) + 0.5) / float(count));
    float theta = float(index) * 2.39996323 + rotation;
    return radius * vec2(cos(theta), sin(theta));
}

// Sun shadows. flags.y: 0 = single bilinear lookup, 1 = fixed soft filter,
// 2 = contact-hardening (PCSS) sized by the sun's angular diameter, so shadows
// stay crisp where casters touch receivers and soften with distance.
// plane: change of the receiver's shadow depth per unit of shadow-map uv along
// its own (tangent) plane; see receiverPlane().
float filteredShadow(sampler2D map, vec3 position, uint index, vec2 plane)
{
    uint mode = shadows.flags.y;
    if (mode == 0u)
        return shadowCompare(map, position);
    vec2 size = vec2(textureSize(map, 0));
    float texel = 1.0 / size.x;
    float rotation = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(.06711056, .00583715)))) * 6.283185;
    // parameters.w widens the penumbra under cloud cover (1 = clear sky).
    float weather = max(shadows.parameters.w, 1.0);
    if (mode == 1u)
    {
        float radius = 2.0 * weather * texel;
        float result = 0.0;
        for (int i = 0; i < 12; ++i)
            result += shadowCompare(map, position + vec3(vogelDisc(i, 12, rotation) * radius, 0.0));
        return result / 12.0;
    }
    // Map units per world unit across (uv) and along (depth) the light, from
    // this cascade's view-to-shadow matrix rows.
    mat4 m = shadows.matrices[index];
    float uvPerWorld = length(vec3(m[0][0], m[1][0], m[2][0]));
    float depthPerWorld = max(length(vec3(m[0][2], m[1][2], m[2][2])), 1e-9);
    // Sun angular diameter (about 0.53 degrees); cloud enlarges the source.
    float spread = 0.0093 * weather;
    // Blocker search over the largest penumbra a 1024-unit gap could cast.
    float search = clamp(spread * 1024.0 * uvPerWorld, 2.0 * texel, 24.0 * clamp(weather / 5.0, 1.0, 2.2) * texel);
    // Only geometry on the light's side of the receiver's tangent plane can
    // shadow it. Comparing every tap with the receiver's own depth instead
    // counts the uphill half of any sloped, fully lit surface as blockers,
    // which then pays for the whole filter below to arrive at "lit". The
    // slack covers the texels of one gather.
    float slack = 1.5 * texel * (abs(plane.x) + abs(plane.y));
    float blockerSum = 0.0, blockers = 0.0;
    // The odd taps first: four gathers spread over the whole disc. Most lit
    // pixels have no caster anywhere near and stop after them; every other
    // pixel goes on to the even taps and the same eight-tap estimate as ever.
    for (int phase = 0; phase < 2; ++phase)
    {
        for (int i = 1 - phase; i < 8; i += 2)
        {
            vec2 offset = vogelDisc(i, 8, rotation) * search;
            vec4 depths = textureGather(map, position.xy + offset, 0);
            vec4 occluding = vec4(lessThan(depths, vec4(min(position.z + dot(plane, offset) - slack, 1.0))));
            blockerSum += dot(depths, occluding);
            blockers += dot(occluding, vec4(1.0));
        }
        if (blockers < 0.5)
            return 1.0; // Nothing nearby casts: fully lit, no filtering needed.
    }
    float gap = max(position.z - blockerSum / blockers, 0.0) / depthPerWorld;
    // Penumbra: at least one texel (no stair steps at contact), at most 24.
    // At night (weather above 5) more of both.
    float broad = clamp(weather / 5.0, 1.0, 2.2);
    float radius = clamp(gap * spread * uvPerWorld, texel, 24.0 * broad * texel);
    int taps = broad > 1.0 ? 28 : 16;
    if (blockers > 31.5 && radius <= search)
        return 0.0; // Every search tap occluded within the filter: full umbra.
    float result = 0.0;
    for (int i = 0; i < taps; ++i)
        result += shadowCompare(map, position + vec3(vogelDisc(i, taps, rotation) * radius, 0.0));
    return result / float(taps);
}

// Slope of the receiver's tangent plane in a cascade: the change of shadow
// depth per unit of shadow-map uv for movement within the plane. projected is
// the receiver's homogeneous shadow coordinate and normal its unit view-space
// surface normal. Zero when the plane is edge-on to the light.
vec2 receiverPlane(uint index, vec4 projected, vec3 normal)
{
    mat4 m = shadows.matrices[index];
    vec3 shadowUV = projected.xyz / projected.w;
    vec3 rowW = vec3(m[0][3], m[1][3], m[2][3]);
    // View-space gradients of u, v and depth (quotient rule; w scales out).
    vec3 a = cross(vec3(m[0][0], m[1][0], m[2][0]) - shadowUV.x * rowW, normal);
    vec3 b = cross(vec3(m[0][1], m[1][1], m[2][1]) - shadowUV.y * rowW, normal);
    vec3 c = cross(vec3(m[0][2], m[1][2], m[2][2]) - shadowUV.z * rowW, normal);
    float aa = dot(a, a), ab = dot(a, b), bb = dot(b, b);
    float determinant = aa * bb - ab * ab;
    if (determinant <= 1e-6 * aa * bb)
        return vec2(0.0);
    vec2 slope = vec2(bb * dot(a, c) - ab * dot(b, c), aa * dot(b, c) - ab * dot(a, c)) / determinant;
    // A quarter of the cascade's depth range across the map bounds the slope.
    return clamp(slope, vec2(-64.0), vec2(64.0));
}

float sampleCascade(uint index, vec3 position, vec2 plane)
{
    if (index == 0u) return filteredShadow(shadowMap0, position, index, plane);
    else if (index == 1u) return filteredShadow(shadowMap1, position, index, plane);
    else if (index == 2u) return filteredShadow(shadowMap2, position, index, plane);
    else if (index == 3u) return filteredShadow(shadowMap3, position, index, plane);
    else if (index == 4u) return filteredShadow(shadowMap4, position, index, plane);
    else if (index == 5u) return filteredShadow(shadowMap5, position, index, plane);
    else if (index == 6u) return filteredShadow(shadowMap6, position, index, plane);
    else if (index == 7u) return filteredShadow(shadowMap7, position, index, plane);
    return 1.0;
}

#include "distantland.glsl"
#include "caustics.glsl"
// Set once per fragment by main().
DistantLand sceneDistantLand = DistantLand(1.0, 1.0);

float sunVisibility()
{
    // Developer diagnostics (Render::SceneFeature::DebugNoSunShadows).
    if ((fog.features.x & 0x40000000u) != 0u)
        return 1.0;
    float distance = -viewPosition.z;
    float fade = shadows.parameters.x > 0.0
        ? clamp((distance - shadows.parameters.y) / max(shadows.parameters.x - shadows.parameters.y, 1e-5), 0.0, 1.0)
        : 0.0;
    // flags.w carries the weather shadow strength as float bits.
    float strength = clamp(uintBitsToFloat(shadows.flags.w), 0.0, 1.0);
    if (fade >= 1.0)
        return 1.0 - strength * (1.0 - sceneDistantLand.sun);
    vec3 receiverNormal = viewNormal * inversesqrt(max(dot(viewNormal, viewNormal), 1e-12));
    vec4 position = vec4(viewPosition + receiverNormal * shadows.parameters.z, 1.0);
    float result = 1.0;
    for (uint i = 0u; i < shadows.flags.x; ++i)
    {
        vec4 projected = i == 0u ? skyDiffuse : i == 1u ? skyMoon
            : i == 2u ? skyAtmosphere : i == 3u ? screenPosition : shadows.matrices[i] * position;
        if (projected.w <= 0.0)
            continue;
        vec3 uv = projected.xyz / projected.w;
        // Behind everything the map holds. OpenGL's fixed-point maps clamp the
        // compared depth; without that, all beyond the far plane is in shadow.
        vec3 lookup = vec3(uv.xy, min(uv.z, 1.0));
        if (all(greaterThan(uv.xy, vec2(0.0))) && all(lessThan(uv.xy, vec2(1.0))))
        {
            // Only contact-hardening shadows search for blockers.
            vec2 plane = shadows.flags.y == 2u ? receiverPlane(i, projected, receiverNormal) : vec2(0.0);
            result = min(result, sampleCascade(i, lookup, plane));
            bool validRegion = true;
            if ((shadows.flags.z & (1u << i)) != 0u)
            {
                vec4 region = shadows.regions[i] * vec4(viewPosition, 1.0);
                vec3 valid = region.xyz / max(region.w, 1e-8);
                validRegion = all(lessThan(abs(valid.xy), vec2(1.0))) && valid.z < 1.0;
            }
            if (all(greaterThan(uv, vec3(.05,.05,0))) && all(lessThan(uv, vec3(.95,.95,1))) && validRegion)
                break;
        }
    }
    return 1.0 - strength * (1.0 - mix(result, sceneDistantLand.sun, fade));
}

#ifdef NATIVE_PBR
#include "pbr.glsl"
#endif

#ifndef NATIVE_PBR
#include "ambientocclusion.glsl"
#endif
#include "physicalsky.glsl"
#include "skyclouds.glsl"
#include "vaiofog.glsl"

#ifdef BINDLESS
#define legacyDarkMap bindlessTexture(legacySlots.x)
#define legacyDetailMap bindlessTexture(legacySlots.y)
#define legacyDecalMap bindlessTexture(legacySlots.z)
#define legacyEmissiveMap bindlessTexture(legacySlots.w)
#endif

// NiTexturingProperty secondary texture stages (OpenGL compatibility
// objects.frag): x: dark, detail, decal, emissive. Each nibble stores the UV
// channel in bits 0-1 and presence in bit 2.
uint legacyMapInfo(uint index)
{
    return (mapData.x >> (4u * index)) & 15u;
}

bool legacyMapPresent(uint index)
{
    return (legacyMapInfo(index) & 4u) != 0u;
}

vec2 legacyMapUV()
{
    return uv;
}

vec2 legacyMapCoordinates(uint index)
{
    uint info = legacyMapInfo(index);
    uint channel = info & 3u;
    vec2 result = uv;
    if (channel == 1u)
        result = maskUV;
    else if (channel == 2u)
        result = uv2;
    return result;
}

vec4 sampleLegacyMap(uint index)
{
    vec2 coord = legacyMapCoordinates(index);
    if (index == 0u)
        return texture(legacyDarkMap, coord);
    if (index == 1u)
        return texture(legacyDetailMap, coord);
    if (index == 2u)
        return texture(legacyDecalMap, coord);
    return texture(legacyEmissiveMap, coord);
}

#ifdef NATIVE_PBR
// Multiply the base colour by the legacy stages in the same encoding as the
// diffuse sample; shadePbr converts the combined colour to linear light.
vec3 legacyToBaseEncoding(vec3 value, uint index, bool gammaBase)
{
    bool gammaMap = ((mapData.z >> index) & 1u) != 0u;
    if (gammaMap == gammaBase)
        return value;
    return gammaBase ? encodeSrgb(value) : decodeSrgb(value);
}

// Returns the alpha factor of the dark stage (OpenGL multiplies its alpha
// before alpha testing). The caller's sampled value already carries it.
float applyLegacyPbrMaps(inout vec4 sampled, bool gammaBase, float diffuseAlpha)
{
    float alpha = 1.0;
    if (legacyMapPresent(0u))
    {
        vec4 dark = sampleLegacyMap(0u);
        sampled.rgb *= legacyToBaseEncoding(dark.rgb, 0u, gammaBase);
        sampled.a *= dark.a;
        alpha = dark.a;
    }
    if (legacyMapPresent(1u))
    {
        vec4 detail = sampleLegacyMap(1u);
        sampled.rgb *= legacyToBaseEncoding(detail.rgb, 1u, gammaBase) * 2.0;
    }
    if (legacyMapPresent(2u))
    {
        vec4 decal = sampleLegacyMap(2u);
        sampled.rgb = mix(sampled.rgb, legacyToBaseEncoding(decal.rgb, 2u, gammaBase),
            decal.a * diffuseAlpha);
    }
    return alpha;
}
#else
void applyLegacyClassicMaps(inout vec4 sampled, float diffuseAlpha)
{
    if (legacyMapPresent(0u))
        sampled *= sampleLegacyMap(0u);
    if (legacyMapPresent(1u))
        sampled.rgb *= sampleLegacyMap(1u).rgb * 2.0;
    if (legacyMapPresent(2u))
    {
        vec4 decal = sampleLegacyMap(2u);
        sampled.rgb = mix(sampled.rgb, decal.rgb, decal.a * diffuseAlpha);
    }
}
#endif

// Scene view distance from a zero-to-one depth value (fog.depthProjection).
float softSceneDistance(float depth)
{
    vec4 projection = fog.depthProjection;
    float denominator = depth * projection.z - projection.x;
    if (abs(denominator) < 1e-8)
        return 0.0;
    return abs((projection.y - depth * projection.w) / denominator);
}

// OpenGL compatibility shader's calcSoftParticleFade (lib/particle/soft.glsl)
// evaluated against the opaque depth snapshot for the same view.
float softParticleFade(vec3 viewPos, vec3 viewNormal)
{
    uint flags = floatBitsToUint(softParams.w);
    if ((flags & 1u) == 0u)
        return 1.0;
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1);
    float rawDepth = texelFetch(opaqueSceneDepth, pixel, 0).r;
    float particleDepth = viewPos.z;
    float sceneDepth = -softSceneDistance(rawDepth);
    float delta = particleDepth - sceneDepth;
    float falloff = max(softParams.x * 0.33, 1e-6);
    float viewBias = 1.0;
    if ((flags & 2u) != 0u)
    {
        float viewLength = max(length(viewPos), 1e-6);
        vec3 viewDir = viewPos / viewLength;
        vec3 normal = viewNormal * inversesqrt(max(dot(viewNormal, viewNormal), 1e-12));
        float VdotN = dot(viewDir, normal);
        float quick = clamp(viewLength / max(softParams.y, 1e-6), 0.0, 1.0);
        quick = 1.0 - quick * quick;
        quick = 1.0 - quick * quick;
        viewBias = abs(VdotN) * quick * (1.0 - pow(1.0 - abs(VdotN), 1.3));
    }
    float fade = 0.845 * pow(clamp(delta / falloff, 0.0, 1.0), 1.30) * viewBias;
    // The OpenGL shader treats the water plane as a virtual occluder.
    if ((flags & 4u) != 0u && (flags & 8u) == 0u && dot(fog.worldUp.xyz, fog.worldUp.xyz) > 0.5)
    {
        float cameraHeight = fog.worldUp.w;
        float worldHeight = cameraHeight + dot(viewPos, fog.worldUp.xyz);
        float cameraSide = cameraHeight >= softParams.z ? 1.0 : -1.0;
        float waterDistance = cameraSide * (worldHeight - softParams.z);
        fade *= smoothstep(0.0, max(softParams.x, 0.001), waterDistance);
    }
    return fade;
}

#ifndef NATIVE_PBR
#include "rain.glsl"
#include "fireandsmoke.glsl"
#include "spell.glsl"
#include "enchant.glsl"
#include "enchantsurface.glsl"
#include "bloom.glsl"
#endif

void main()
{
#if defined(BINDLESS) && !defined(NATIVE_PBR)
    if (materialShader == 23u) // MaterialShader::DepthCutout
    {
        // A little more than the surface's own test: a pixel kept here and
        // discarded there would show nothing at all.
        if (texture(diffuseMap, uv).a * color.a <= alphaPolicy.x + 0.004)
            discard;
        outColor = vec4(0.0);
        if (writeNormals)
            outNormals = vec4(0.0);
        return;
    }
#endif
#ifndef NATIVE_PBR
    if (materialShader == RainMaterial)
    {
        outColor = rainFragment();
        if (outColor.a <= 0.0)
            discard;
        if (writeNormals)
            outNormals = vec4(0.0);
        return;
    }
    if (materialShader == 22u) // MaterialShader::Bloom
    {
        outColor = bloomFragment();
        if (writeNormals)
            outNormals = vec4(0.0);
        return;
    }
#endif
    // (Derivative taken before any discard.)
    float occlusionSlope
        = (lightingExtras & 1u) != 0u && (fog.features.x & 32u) != 0u ? fwidth(viewPosition.z) : 0.0;
#ifdef NATIVE_PBR
    if (materialShader == 13u)
    {
        outColor = bakePbrTerrain();
        return;
    }
    // Gradients must be evaluated before clip/alpha rejection. The geometric
    // frame and all maps share this derivative footprint.
    mat2 primary = mat2(0.0), secondary = mat2(0.0), tertiary = mat2(0.0);
    vec3 dx = vec3(0.0), dy = vec3(0.0);
    // Exact 32-bit flags; the interpolated float copy only holds 24 bits.
    uint flags = instances[pbrInstance].lighting.z;
    if ((flags & 480u) != 0u)
    {
        primary = mat2(dFdx(uv), dFdy(uv));
    }
    uint pbrChannels = mapData.y;
    if ((pbrChannels & 0x55u) != 0u)
        secondary = mat2(dFdx(maskUV), dFdy(maskUV));
    if ((pbrChannels & 0xAAu) != 0u)
        tertiary = mat2(dFdx(uv2), dFdy(uv2));
    if ((flags & 32u) != 0u)
    {
        dx = dFdx(viewPosition);
        dy = dFdy(viewPosition);
    }
    pbrSurfaceUV = uv;
    // Terrain texture layers are blended by their blend map and cover a chunk
    // whole: outside its own patch a layer has zero weight. Such fragments (and
    // fully transparent texels of other blended surfaces, below) skip parallax,
    // lighting and shadow filtering; the blend turns zeros into the same result.
    bool masked = materialKind > 0.5 && materialKind < 1.5;
    bool skipTransparent = (flags & PbrFlagSkipTransparent) != 0u;
    float maskAlpha = masked ? texture(blendMap, maskUV).a : 1.0;
    if (surfaceShader == 5u && skipTransparent && masked && color.a * maskAlpha <= 0.0)
    {
        outColor = vec4(0.0);
        if (writeNormals)
            outNormals = vec4(0.0);
        return;
    }
    // Both PBR lighting models: only the ParallaxOcclusion scene feature gates it.
    // Developer diagnostics (Render::SceneFeature::DebugUnlit): albedo only.
    bool debugUnlit = (fog.features.x & 0x20000000u) != 0u;
    bool parallax = (fog.features.x & 4u) != 0u && (flags & PbrFlagParallax) != 0u && (flags & 32u) != 0u
        && ((flags >> 19u) & 1u) == 0u;
    if (parallax)
        pbrSurfaceUV = wpbrParallaxOcclusion(pbrNormal, uv, viewPosition, pbrParallaxFrame);
    // Displaced lookups keep the undisplaced footprint, as wareya's POM_GRAD.
    vec4 sampled = parallax ? textureGrad(diffuseMap, pbrSurfaceUV, primary[0], primary[1]) : texture(diffuseMap, uv);
    float legacyAlpha = 1.0;
    if (surfaceShader == 0u || surfaceShader == 5u)
        legacyAlpha = applyLegacyPbrMaps(sampled, (flags & 2048u) != 0u, color.a);
    if (!masked)
        maskAlpha = sampled.a;
    else
        maskAlpha *= legacyAlpha;
    if (surfaceShader != 5u && clipDistance < 0.0)
        discard;
    vec4 result = sampled * color;
    result.a = color.a * maskAlpha;
    vec3 surfaceNormal = pbrUnit(viewNormal);
    // Groundcover is lit from both sides, like OpenMW's vertex-lit grass: its
    // authored normals often point up on both faces of a blade, so they turn
    // toward the sun rather than toward the viewer.
    if ((flags & PbrFlagFoliage) != 0u)
        surfaceNormal = dot(surfaceNormal, instances[pbrInstance].sunPosition.xyz) < 0.0 ? -surfaceNormal
                                                                                         : surfaceNormal;
    else
        surfaceNormal = gl_FrontFacing ? surfaceNormal : -surfaceNormal;
#else
    bool reversedDepth = (uint(alphaPolicy.z) & 8u) != 0u;
    // Solid surfaces have no alpha test or clipping. Specializing away every
    // discard lets the driver reject hidden fragments before running this
    // shader, including the expensive texture and normal attachment work.
    if (surfaceShader != 4u && surfaceShader != 5u && clipDistance < 0.0)
        discard;
    bool waterSurface = surfaceShader == 1u;
    // Waves and foam ported from Rafael's water, on its own normal map.
    bool wavyWater = waterSurface && (fog.features.x & 512u) != 0u && pointShadows.waterSun.z > 0.0;
    vec4 sampled = wavyWater ? vec4(0.0)
                             : texture(diffuseMap, waterSurface ? uv * 3.75 + skyMoon.z * vec2(-.015, -.005) : uv);
    if (surfaceShader == 0u || surfaceShader == 5u)
        applyLegacyClassicMaps(sampled, color.a);
    vec4 result = sampled * color;
    // Light already fogged by its own draws (refracted scene behind water),
    // added after this draw's fog.
    vec3 prefogged = vec3(0.0);
    // The share of the pixel that is not such light, and still needs fog. By colour: clear
    // water lets green through best, and would show green through any fog.
    vec3 unfogged = vec3(1.0);
    vec3 surfaceNormal = vec3(0.0, 0.0, 1.0);
    if (surfaceShader == 1u || (writeNormals && surfaceShader != 2u && surfaceShader != 4u))
        surfaceNormal = viewNormal * inversesqrt(max(dot(viewNormal, viewNormal), 1e-12));
    if (surfaceShader == 1u)
    {
        // The water texture carries normals; reflected color has its own
        // camera target and is projected from the current clip coordinates.
        float time = skyMoon.z;
        vec3 a = sampled.xyz * 2.0 - 1.0;
        vec3 b = wavyWater ? vec3(0.0) : texture(diffuseMap, uv * 18.75 + time * vec2(-.04, -.03) + a.xy * .05).xyz * 2.0 - 1.0;
        vec3 c = wavyWater ? vec3(0.0) : texture(diffuseMap, uv * 75.0 + time * vec2(-.02, .1) + b.xy * .05).xyz * 2.0 - 1.0;
        // Rain ripples (OpenGL water.frag): ring normals added to the waves,
        // rougher waves while it rains, and a highlight on the rings.
        float rainIntensity = float((mapData.w >> 8) & 255u) / 255.0;
        vec4 rainRipple = vec4(0.0);
        if (rainIntensity > .01)
            rainRipple = rainCombined(uv * (8192.0 * 5.0 / 3.0) / 1000.0, time, (mapData.w >> 1) & 3u) * rainIntensity;
        vec3 waves = a + b + c + rainRipple.xyz * 30.0;
        vec3 field = normalize(vec3(-waves.xy * mix(.5, 1.5, rainIntensity), max(waves.z, .01)));
        bool underwater = dot(viewNormal, -viewPosition) < 0.0;
        vec3 dx = dFdx(viewPosition), dy = dFdy(viewPosition);
        vec2 tx = dFdx(uv), ty = dFdy(uv);
        // Screen mapping for reflection tracing; derivatives need uniform control flow.
        WaterSsrFrame ssrFrame = waterSsrFrame(viewPosition, screenPosition);
        float orientation = tx.x * ty.y - tx.y * ty.x < 0.0 ? -1.0 : 1.0;
        vec3 tangent = dx * ty.y - dy * tx.y;
        vec3 bitangent = dy * tx.x - dx * ty.x;
        tangent *= orientation * inversesqrt(max(dot(tangent, tangent), 1e-20));
        bitangent *= orientation * inversesqrt(max(dot(bitangent, bitangent), 1e-20));
        vec3 flatNormal = surfaceNormal;
        vec3 eyeDirection = -viewPosition * inversesqrt(max(dot(viewPosition, viewPosition), 1e-12));
        // Read the opaque depth snapshot at the exact framebuffer pixel. This
        // also handles negative-height window viewports without an extra Y flip.
        ivec2 depthPixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), textureSize(opaqueWaterDepth, 0) - 1);
        float bottom = texelFetch(opaqueWaterDepth, depthPixel, 0).r;
        float denominator = bottom * skyAtmosphere.z - skyAtmosphere.x;
        float thickness = 5000.0;
        bool hasBottom = reversedDepth ? bottom > 0.0 : bottom < 1.0;
        if (hasBottom && abs(denominator) > 1e-8)
        {
            float bottomDistance = abs((skyAtmosphere.y - bottom * skyAtmosphere.w) / denominator);
            // Projection depth measures camera Z. Convert the separation to
            // optical distance along this pixel's viewing ray.
            thickness = max(bottomDistance - abs(viewPosition.z), 0.0) / max(abs(eyeDirection.z), 1e-6);
        }
        WaterRegion region = WaterRegion(vec4(0.0), 0.0, 0.0, 0.0, 0.0, 0.0);
        WaterWaves wavy = WaterWaves(vec3(0.0, 0.0, 1.0), vec3(0.0), 0.0, 0.0);
        float deep = 1e4;
        if (wavyWater)
        {
            float range = length(viewPosition);
            vec3 along = vec3(dot(pointShadows.waterFromView[0].xyz, viewPosition),
                dot(pointShadows.waterFromView[1].xyz, viewPosition), dot(pointShadows.waterFromView[2].xyz, viewPosition));
            vec2 place = along.xy + vec2(pointShadows.waterFromView[0].w, pointShadows.waterFromView[1].w);
            along /= max(range, 1e-3);
            bool interior = (fog.features.x & 1u) != 0u;
            region = waterRegion(place, interior);
            bool bed = hasBottom && !underwater;
            deep = bed ? thickness * abs(along.z) : 1e4;
            wavy = waterWaves(place, along, range, deep, bed, skyMoon.w, rainIntensity, region,
                pointShadows.waterSun.z, underwater ? 0.0 : pointShadows.waterSun.w);
            field = normalize(vec3(wavy.field.xy / wavy.field.z - rainRipple.xy * mix(5.0, 15.0, rainIntensity), 1.0));
        }
        float rippleRelief = 0.0;
        if ((fog.features.x & 1024u) != 0u && pointShadows.waterRipples.w > 0.0)
        {
            // Ripples of whoever moves in the water (ripples.comp).
            vec2 away = vec2(dot(pointShadows.waterFromView[0].xyz, viewPosition), dot(pointShadows.waterFromView[1].xyz, viewPosition));
            vec2 onMap = pointShadows.waterRipples.xy + pointShadows.waterRipples.z * away;
            float fromMiddle = distance(onMap, vec2(0.5));
            if (fromMiddle < 0.4)
            {
                vec2 rise = textureLod(waterRippleMap, onMap, 0.0).ba * smoothstep(0.001, 0.02, fromMiddle)
                    * (1.0 - smoothstep(0.3, 0.4, fromMiddle));
                field = normalize(vec3(field.xy / field.z - rise * 2.5, 1.0));
                // Above 0 on the sides turned to the eye.
                rippleRelief = dot(rise, away) / max(length(away), 1.0);
                rippleRelief *= inversesqrt(rippleRelief * rippleRelief + 0.02);
            }
        }
        surfaceNormal = normalize(tangent * field.x + bitangent * field.y + flatNormal * field.z);
        // The vertex stage calibrates log2 extinction to Water_World_Alpha.
        // Default .75 opacity transmits .25 at 128 units and .0625 at 256,
        // rather than leaving an actor-height column about 90% transparent.
        // Zero optical thickness remains clear, without a hard shoreline edge.
        vec3 transmission = hasBottom ? vec3(exp2(-thickness * opacity)) : vec3(0.0);
        // Clear water takes the red out of light first ([Shaders] vulkan water
        // clarity): shallows show their bed, and turn green with depth.
        if (hasBottom && (fog.features.x & 512u) != 0u)
            transmission = mix(transmission, exp2(-thickness * opacity * (wavyWater ? region.color.a / 0.0036 : 1.0)
                    * mix(vec3(0.78, 0.42, 0.56), vec3(0.45, 0.55, 0.95), region.murk)),
                pointShadows.waterLight.w);
        if (underwater)
            transmission = vec3(1.0); // Underwater fog is applied by the scene path.
        // materialKind: 2, +.25 with a planar reflection texture, +.5 with
        // screen-space reflections (falling back to the planar texture or fog).
        float reflectionKind = materialKind - 2.0;
        bool planarReflection = fract(reflectionKind * 2.0) > .25;
        bool screenReflection = reflectionKind > .375;
        vec3 reflected = fog.color.rgb;
        if (planarReflection)
        {
            vec2 projectedUV = screenPosition.xy / max(abs(screenPosition.w), 1e-6) * 0.5 + 0.5;
            // Reflection rows follow the same bottom-up convention as the
            // scene target. Do not introduce an extra image-space Y flip.
            vec2 reflectedUV = clamp(projectedUV + field.xy * .10 * clamp(thickness / 300.0, 0.0, 1.0),
                vec2(.001), vec2(.999));
            reflected = texture(blendMap, reflectedUV).rgb;
        }
        if (screenReflection && !underwater)
        {
            // Waves bend the traced rays less than the shading normal, and not
            // at all at the shoreline, like the planar refraction offset above.
            float waves = .5 * clamp(thickness / 300.0, .2, 1.0);
            vec3 rayNormal = normalize(mix(flatNormal, surfaceNormal, waves));
            vec3 rayDirection = reflect(-eyeDirection, rayNormal);
            // Keep perturbed rays above the water plane.
            float below = dot(rayDirection, flatNormal);
            if (below < 0.0)
                rayDirection = normalize(rayDirection - 2.0 * below * flatNormal);
            vec4 traced = waterScreenReflection(
                ssrFrame, viewPosition, rayDirection, skyAtmosphere, reversedDepth, !planarReflection);
            reflected = mix(reflected, traced.rgb, traced.a);
        }
        float facing = clamp(abs(dot(surfaceNormal, eyeDirection)), 0.0, 1.0);
        float fresnel = .02037 + .97963 * pow(1.0 - facing, 5.0);
        vec3 bodyColor = (wavyWater ? max(region.color.rgb * 1.35 + wavy.body * 0.6, vec3(0.0))
                                    : vec3(.090195, .115685, .12745)) * length(skyDiffuse.rgb);
        // From above, slopes this small would hardly show: their near sides show
        // more of the water, their far sides more of the sky.
        bodyColor *= 1.0 + 0.8 * rippleRelief;
        fresnel = min(fresnel + 0.2 * max(-rippleRelief, 0.0), 1.0);
        if (wavyWater && !underwater && region.scatter > 0.0 && physicalSkyView())
        {
            // Sunlight shining through the waves, brightest towards the sun.
            vec3 sun = pointShadows.skySun.xyz;
            float lit = smoothstep(0.0, 0.15, sun.z) * clamp(1.0 - 1.5 * pointShadows.skyClouds2.w, 0.0, 1.0);
            vec3 sunView = pointShadows.waterFromView[0].xyz * sun.x + pointShadows.waterFromView[1].xyz * sun.y
                + pointShadows.waterFromView[2].xyz * sun.z;
            float through = exp(2.3441 * (clamp(-dot(sunView, eyeDirection), 0.0, 1.0) - 1.0)) * (1.0 - facing)
                * pow(abs(dot(surfaceNormal, sunView)) * 0.9 + 0.1, 0.125);
            bodyColor += vec3(0.034, 0.080, 0.076)
                * (through * lit * region.scatter * pointShadows.waterSun.z * smoothstep(0.0, 500.0, deep));
        }
        vec3 clearBed = vec3(0.0);
        ivec2 sceneSize = textureSize(waterSceneColor, 0);
        if ((mapData.w & 1u) != 0u && sceneSize.x > 1)
        {
            // Refraction (OpenGL water.frag): the opaque scene behind the
            // surface, displaced by the waves, replaces the framebuffer.
            if (underwater)
            {
                // Water to air: past the critical angle (about 48.6 degrees
                // from the normal) the surface reflects the water below.
                float sinRefracted2 = 1.776889 * (1.0 - facing * facing);
                fresnel = max(fresnel, smoothstep(.8, 1.0, sinRefracted2));
                reflected = fog.color.rgb;
            }
            // Shallow water bends less (OpenGL: BUMP_SUPPRESS_DEPTH 300).
            float bend = underwater ? .05 : .10 * clamp(thickness / 300.0, 0.0, 1.0);
            ivec2 bentPixel = clamp(ivec2(gl_FragCoord.xy - field.xy * bend * vec2(sceneSize)), ivec2(0),
                min(sceneSize, textureSize(opaqueWaterDepth, 0)) - 1);
            if (!underwater)
            {
                // Do not refract what is in front of the surface.
                float bent = texelFetch(opaqueWaterDepth, bentPixel, 0).r;
                float bentDenominator = bent * skyAtmosphere.z - skyAtmosphere.x;
                bool bentBehind = !(reversedDepth ? bent > 0.0 : bent < 1.0)
                    || (abs(bentDenominator) > 1e-8
                        && abs((skyAtmosphere.y - bent * skyAtmosphere.w) / bentDenominator) > abs(viewPosition.z));
                if (!bentBehind)
                    bentPixel = min(depthPixel, sceneSize - 1);
            }
            vec3 refracted = texelFetch(waterSceneColor, bentPixel, 0).rgb;
            if (underwater)
                refracted = min(refracted * 1.5, vec3(1.0)); // OpenGL brightens the view out.
            vec3 bodyWeight = (1.0 - fresnel) * (1.0 - transmission);
            result = vec4((reflected * fresnel + bodyColor * bodyWeight) * color.rgb, 1.0);
            prefogged = refracted * ((1.0 - fresnel) * transmission);
            clearBed = refracted;
            if (!underwater)
                unfogged = 1.0 - (1.0 - fresnel) * transmission;
        }
        else
        {
            float bodyWeight = (1.0 - fresnel) * (1.0 - transmission.g);
            float alpha = fresnel + bodyWeight;
            // Straight-alpha blending reproduces reflection + body absorption +
            // transmitted framebuffer color, without copying the scene color.
            result = vec4((reflected * fresnel + bodyColor * bodyWeight) / max(alpha, 1e-6), alpha);
            result.rgb *= color.rgb;
        }
        // The sun glittering on the waves.
        if (!underwater && (fog.features.x & 512u) != 0u && physicalSkyView())
        {
            vec3 sun = pointShadows.skySun.xyz;
            float shining = smoothstep(-0.02, 0.05, sun.z) * clamp(1.0 - 3.0 * pointShadows.skyClouds2.w, 0.0, 1.0);
            vec3 sunView = pointShadows.waterFromView[0].xyz * sun.x + pointShadows.waterFromView[1].xyz * sun.y
                + pointShadows.waterFromView[2].xyz * sun.z;
            // Where the water mirrors land, trees or ships, they hide the sun.
            const vec3 weights = vec3(0.2126, 0.7152, 0.0722);
            float sky = dot(physicalSkyHaze(physicalSkyAboveHorizon(normalize(vec3(sun.xy, 0.05)))), weights);
            shining *= smoothstep(0.35, 0.7, dot(reflected, weights) / max(sky, 0.02));
            if (shining > 0.0)
            {
                vec3 between = normalize(sunView + eyeDirection);
                float wide = mix(0.07, 0.2, smoothstep(300.0, 9000.0, length(viewPosition)));
                float square = wide * wide;
                float slope = clamp(dot(surfaceNormal, between), 0.0, 1.0);
                float lobe = slope * slope * (square - 1.0) + 1.0;
                float mirror = .02037 + .97963 * pow(1.0 - clamp(dot(eyeDirection, between), 0.0, 1.0), 5.0);
                float glint = min(square / (3.14159 * lobe * lobe) * mirror * 0.5, 3.0) * shining;
                result.rgb = cloudToDisplay(cloudToLinear(result.rgb)
                    + cloudToLinear(pointShadows.skyCloudSun.rgb) * glint);
            }
        }
        if (wavy.foam > 0.0)
        {
            vec3 lit = min(skyDiffuse.rgb + sunDiffuseColor * 0.5, vec3(1.15)) * 0.68;
            result = vec4(mix(result.rgb, lit, wavy.foam), mix(result.a, 1.0, wavy.foam));
            prefogged *= 1.0 - wavy.foam;
            unfogged = mix(unfogged, vec3(1.0), wavy.foam);
        }
        if (wavyWater && deep < 100.0)
        {
            // Lapping shores: the edge of the water wanders with its ripples.
            float range = length(viewPosition);
            float edge = (deep - wavy.wobble * 8.0) * min(1.0, 60.0 / max(range, 1.0));
            edge = clamp(mix(edge, 1.0, clamp(range / 6200.0, 0.0, 1.0)), 0.0, 1.0)
                * smoothstep(0.0, 9.0 + 5.0 * wavy.wobble, deep);
            if ((mapData.w & 1u) != 0u && sceneSize.x > 1)
            {
                result.rgb *= edge;
                unfogged *= edge;
                prefogged = mix(clearBed, prefogged, edge);
            }
            else
                result.a *= edge;
        }
        // Ring highlight, subdued where the surface is see-through.
        vec3 rainSpecular = abs(rainRipple.w) * .5 * mix(vec3(length(skyDiffuse.rgb)), vec3(1.0), .05)
            * clamp(fresnel * 6.0, 0.0, 1.0);
        result.rgb += rainSpecular / max(result.a, 1e-3);
    }
    else if ((surfaceShader == 0u || surfaceShader == 5u) && materialKind > 0.5 && materialKind < 1.5)
        result.a = color.a * texture(blendMap, maskUV).a;
    else if (surfaceShader == 3u)
    {
        if (result.a < 0.1)
            discard;
        vec2 screenUV = screenPosition.xy / screenPosition.w * 0.5 + 0.5;
        float sceneDepth = texture(blendMap, screenUV).r;
        float bias = reversedDepth ? 2e-6 * max(abs(sceneDepth), abs(gl_FragCoord.z)) : 1e-5;
        float occluded = (reversedDepth ? gl_FragCoord.z < sceneDepth - bias
            : gl_FragCoord.z > sceneDepth + 1e-5) ? 1.0 : 0.0;
        result = vec4((result.rg * 2.0 - 1.0) * (1.0 - occluded) * opacity * result.a, occluded, result.a);
    }
    else if (surfaceShader == 2u)
    {
        int pass = int(materialKind) - 4;
        // The physical sky replaces the atmosphere dome (opaque: it is the
        // sky, not a tint over the clear colour); the frame driver drops the
        // vanilla stars, sun, glare and moons it draws itself.
        if (pass == 0 && physicalSkyView())
        {
            // Below the horizon the sky shows only past the end of the drawn
            // world (land and water stop at the view distance, a little below
            // the horizon). Shade it as the sky just above the horizon: full
            // fog there is the bright horizon of the sky table, which drew a
            // light band between the fogged world and the sky above it.
            vec3 skyDirection = physicalSkyAboveHorizon(normalize(physicalSkyWorldDirection(viewPosition)));
            vec3 hazeColor = physicalSkyHaze(skyDirection);
            float haze = vaioFogAmount(skyDirection, 0.0, 0.0, true);
            // The clouds and the sun's rays between them (skyclouds.glsl; the
            // frame driver drops the vanilla cloud meshes). Alpha: how much of
            // the sky they close. The frame driver draws this pass opaque, and
            // glowflare.omwfx looks for the sun through it (omw.physicalSky).
            CloudLight light = cloudLight(skyDirection);
            CloudLayers clouds = physicalSkyClouds(skyDirection, light, hazeColor, haze);
            vec3 clear = hazeColor;
            if (clouds.through > CLOUD_SOLID)
            {
                clear = skyOvercast(physicalSkyColor(skyDirection, gl_FragCoord.xy), skyDirection);
                // VAIO's atmospheric fog: haze towards the horizon.
                clear = mix(clear, hazeColor, haze);
            }
            result = physicalSkyResult(clouds, light, skyDirection, clear, hazeColor);
        }
        else if (pass == 0)
            result = vec4(skyDiffuse.rgb, skyDiffuse.a * color.a);
        else if (pass == 1)
            result = vec4(sampled.rgb, sampled.a * color.a * opacity);
        else if (pass == 2)
        {
            result = vec4(clamp(sampled.rgb * skyDiffuse.rgb, 0.0, 1.0), sampled.a * color.a * opacity);
            // Clouds fade into the sky behind them towards the horizon.
            result.rgb = mix(fog.color.rgb, result.rgb, color.a);
        }
        else if (pass == 3)
        {
            vec4 mask = texture(blendMap, uv);
            result.a = mask.a * skyAtmosphere.a;
            result.rgb
                = mask.rgb * skyAtmosphere.rgb * result.a + sampled.rgb * skyMoon.rgb * sampled.a * skyAtmosphere.a;
        }
        else if (pass == 4)
            result = vec4(sampled.rgb, sampled.a * opacity);
        else if (pass == 6)
            result = skyDiffuse;
    }
    // An enchanted thing that is lit is only drawn plainly.
    bool ownShape = (surfaceShader == 0u || surfaceShader == 5u) && mapData.w != 0u && mapData.w != 30u
        && (mapData.w != 12u || (uint(alphaPolicy.z) & 1u) == 0u);
    if (ownShape)
    {
        if (mapData.w == 1u)
            {
            // Softer where a hearth's sheets of flame meet the ground.
            float hearth = uv2.y < 0.0 && sunDiffuseColor.z < 0.5 ? sunDiffuseColor.z / 0.4 : 0.0;
            result = particleFlame() * wispSoft(uv2.x * mix(0.12, 0.5, hearth * (1.0 - smoothstep(0.05, 0.4, uv.y))));
        }
        else if (mapData.w == 11u)
            result = spellVolume(texelFetch(opaqueSceneDepth,
                clamp(ivec2(gl_FragCoord.xy), ivec2(0), textureSize(opaqueSceneDepth, 0) - 1), 0).r, 28.0);
        else if (mapData.w == 12u)
            result = enchantShimmer();
        else if (mapData.w >= 3u)
        {
            result = particleMagic();
            if (skyMoon.y == 0.0)
                result *= wispSoft(uv2.x * 0.5);
        }
        else
        {
            result = particleSmoke();
            result.a *= wispSoft(uv2.x * 0.7);
        }
    }
    else if (surfaceShader != 4u)
        result.rgb += specularColor;
    if ((surfaceShader == 0u || surfaceShader == 5u) && legacyMapPresent(3u))
        result.rgb += sampleLegacyMap(3u).rgb;
#endif
    bool accepted = true;
    switch (surfaceShader == 4u || surfaceShader == 5u ? 0 : int(alphaPolicy.y))
    {
        case 1:
            accepted = false;
            break;
        case 2:
            accepted = result.a < alphaPolicy.x;
            break;
        case 3:
            accepted = result.a <= alphaPolicy.x;
            break;
        case 4:
            accepted = result.a == alphaPolicy.x;
            break;
        case 5:
            accepted = result.a != alphaPolicy.x;
            break;
        case 6:
            accepted = result.a >= alphaPolicy.x;
            break;
        case 7:
            accepted = result.a > alphaPolicy.x;
            break;
    }
    if (!accepted)
        discard;
#ifdef NATIVE_PBR
    if (skipTransparent && result.a <= 0.0)
    {
        outColor = vec4(0.0);
        if (writeNormals)
            outNormals = vec4(0.0);
        return;
    }
    if (!debugUnlit)
    {
        sceneAmbientOcclusion = screenAmbientOcclusion(viewPosition, occlusionSlope);
        sceneDistantLand = distantLand(viewPosition);
        // Render::SceneFeature::DebugAmbientOcclusion: the occlusion alone.
        if ((fog.features.x & 0x10000000u) != 0u)
        {
            outColor = vec4(vec3(sceneAmbientOcclusion * sceneDistantLand.open), result.a);
            if (writeNormals)
                outNormals = vec4(surfaceNormal * 0.5 + 0.5, result.a);
            return;
        }
        result.rgb = shadePbr(sampled, surfaceNormal, primary, secondary, tertiary, dx, dy);
    }
#else
    if (surfaceShader == 6u)
    {
        if ((uint(alphaPolicy.z) & 16u) != 0u && result.a <= .5)
            discard;
        outColor = vec4(gl_FragCoord.z);
        return;
    }
    // Grass (basic.vert): the light is linear, and so is the sum.
    bool natural = mapData.w == 30u && (surfaceShader == 0u || surfaceShader == 5u);
    if (natural)
    {
        vec3 shade = max(color.rgb - sunDiffuseColor, vec3(0.0));
        if ((lightingExtras & 1u) != 0u && (fog.features.x & 32u) != 0u)
            shade *= screenAmbientOcclusion(viewPosition, occlusionSlope);
        vec3 sunny = min(sunDiffuseColor, color.rgb);
        if (receivesShadows && shadows.flags.x > 0u && any(notEqual(sunny, vec3(0.0))))
            sunny *= sunVisibility();
        if (receivesShadows)
            sunny *= waterCaustics(viewPosition);
        result.rgb = pow(max(pow(max(sampled.rgb, vec3(0.0)), vec3(2.2)) * (shade + sunny), vec3(0.0)), vec3(1.0 / 2.2));
    }
    // Vertex lighting arrives summed: occlude all of it but the sunlight
    // (ambient, lamps and emission; the nearest to "ambient only" here).
    if (!natural && !ownShape && (lightingExtras & 1u) != 0u && (surfaceShader == 0u || surfaceShader == 5u) && (fog.features.x & 32u) != 0u)
    {
        vec3 sunlight = receivesShadows ? sampled.rgb * sunDiffuseColor + sunSpecularColor : vec3(0.0);
        result.rgb = max(result.rgb - sunlight, vec3(0.0)) * screenAmbientOcclusion(viewPosition, occlusionSlope)
            + min(sunlight, result.rgb);
    }
    if (receivesShadows && !natural)
        result.rgb = max(result.rgb + (sampled.rgb * sunDiffuseColor + sunSpecularColor)
            * (waterCaustics(viewPosition) - 1.0), vec3(0.0));
    // Vertices facing away from the sun carry no sunlight to shadow.
    if (!natural && receivesShadows && shadows.flags.x > 0u
        && (any(notEqual(sunDiffuseColor, vec3(0.0))) || any(notEqual(sunSpecularColor, vec3(0.0)))))
        result.rgb = max(result.rgb - (sampled.rgb * sunDiffuseColor + sunSpecularColor) * (1.0 - sunVisibility()), vec3(0.0));
#endif
    bool physicalSky = physicalSkyView();
    if (surfaceShader != 4u && !(surfaceShader == 2u && physicalSky) && fog.range.y > fog.range.x && fog.range.y > 0.0)
    {
        float depth = 1.0 / gl_FragCoord.w;
        float factor = clamp((depth - fog.range.x) / (fog.range.y - fog.range.x), 0.0, 1.0);
        if (physicalSky && surfaceShader != 2u)
        {
            // VAIO's fog (vaiofog.glsl), then all fog just before the fog end
            // so the edge of the drawn world disappears (OpenMW's sky blending).
            float surfaceDistance = length(viewPosition);
            factor = vaioFogAmount(
                normalize(physicalSkyWorldDirection(viewPosition)), surfaceDistance, fog.range.y, false);
            factor = max(factor, smoothstep(0.8 * fog.range.y, fog.range.y, surfaceDistance));
        }
        else if (fog.heightFog.x > 0.0)
        {
            float startHeight = fog.worldUp.w * fog.heightFog.y;
            float endHeight = startHeight + dot(viewPosition, fog.worldUp.xyz) * fog.heightFog.y;
            factor = nativeHeightFogAmount(factor, startHeight, endHeight,
                fog.heightFog.z * fog.heightFog.y, fog.heightFog.w > 0.0, fog.heightFog.x);
        }
        // Additive emitters attenuate without injecting fog light. Terrain
        // retains weighted fog; premultiplied surfaces use alpha coverage.
        vec3 coverage = vec3(fog.range.w > 0.0 ? result.a : 1.0);
#ifndef NATIVE_PBR
        coverage *= unfogged;
#endif
        // With the physical sky, distance fog turns into the sky behind the
        // surface, so the horizon has no seam.
        // Below the horizon, the sky just above it (as the sky pass draws it).
        vec3 fogColor = physicalSky && factor > 0.0
            ? physicalSkyFogBefore(physicalSkyAboveHorizon(normalize(physicalSkyWorldDirection(viewPosition))),
                length(viewPosition), fog.range.y, factor)
            : fog.color.rgb;
        result.rgb = result.rgb * (1.0 - factor) + fogColor * (factor * fog.range.z * coverage);
        // Seen from below, the water surface turns into fog with distance
        // (OpenGL water.frag is opaque and fogged) instead of showing the sky.
        if (surfaceShader == 1u && dot(viewNormal, -viewPosition) < 0.0)
            result.a = mix(result.a, 1.0, factor);
    }
#ifndef NATIVE_PBR
    result.rgb += prefogged;
#endif
#ifdef NATIVE_PBR
    if ((fog.features.x & 8u) != 0u && (flags & PbrFlagTerrainBlend) != 0u)
        result = terrainBlend(result, (uint(alphaPolicy.z) & 8u) != 0u, surfaceNormal); // Reversed depth bit.
#endif
#ifndef NATIVE_PBR
    if (!ownShape)
#endif
    if (surfaceShader == 0u || surfaceShader == 5u)
        result.a *= softParticleFade(viewPosition, viewNormal);
    outColor = result;
    if (writeNormals)
        outNormals = vec4(surfaceShader == 2u ? vec3(0.5) : surfaceNormal * 0.5 + 0.5, result.a);
}
