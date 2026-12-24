#include "pbrenvironment.glsl"
#include "srgb.glsl"
#include "ambientocclusion.glsl"

#ifdef BINDLESS
// Maps are bindless slots; helpers take the slot and index the array
// themselves so the nonuniform qualifier reaches every sample.
layout(location = 18) flat in uvec4 pbrSlots;
#define PbrMap uint
#define pbrTexture(map) bindlessTexture(map)
#define pbrNormal pbrSlots.x
#define pbrSpecular pbrSlots.y
#define pbrProperties pbrSlots.z
#define pbrEmissive pbrSlots.w
#else
#define PbrMap sampler2D
#define pbrTexture(map) map
layout(set = 3, binding = 0) uniform sampler2D pbrNormal;
layout(set = 3, binding = 1) uniform sampler2D pbrSpecular;
layout(set = 3, binding = 2) uniform sampler2D pbrProperties;
layout(set = 3, binding = 3) uniform sampler2D pbrEmissive;
#endif

vec3 pbrUnit(vec3 value)
{
    return value * inversesqrt(max(dot(value, value), 1e-12));
}

// The frame comes from the actual transformed UVs and skinned view-space
// position. Its sign follows mirrored UVs independently of viewport winding.
vec3 mappedNormal(vec3 normal, vec2 du, vec2 dv, vec3 dx, vec3 dy, vec3 sampleNormal)
{
    float determinant = du.x * dv.y - du.y * dv.x;
    float orientation = determinant < 0.0 ? -1.0 : 1.0;
    vec3 tangent = orientation * (dx * dv.y - dy * du.y);
    tangent -= normal * dot(normal, tangent);
    vec3 referenceBitangent = orientation * (dy * du.x - dx * dv.x);
    if (abs(determinant) <= 1e-20 || dot(tangent, tangent) <= 1e-20)
        return normal;
    tangent *= inversesqrt(dot(tangent, tangent));
    vec3 bitangent = cross(normal, tangent);
    bitangent *= dot(bitangent, referenceBitangent) < 0.0 ? -1.0 : 1.0;
    vec3 result = tangent * sampleNormal.x + bitangent * sampleNormal.y + normal * sampleNormal.z;
    return dot(result, result) > 1e-10 ? pbrUnit(result) : normal;
}

float roughnessFromShininess(float shininess)
{
    // Legacy Blinn-Phong exponent to a perceptual microfacet roughness.
    return sqrt(sqrt(2.0 / (clamp(isnan(shininess) ? 0.0 : shininess, 0.0, 2048.0) + 2.0)));
}

vec3 normalFromMap(vec3 texel, uint flags)
{
    vec3 value = texel * 2.0 - 1.0;
    if ((flags & 512u) != 0u)
        value.z = sqrt(max(1.0 - dot(value.xy, value.xy), 0.0));
    return value;
}

vec3 materialProperties(vec3 values)
{
    return clamp(mix(values, vec3(1.0, 1.0, 0.0), isnan(values)), 0.0, 1.0);
}

vec4 bakePbrTerrain()
{
    InstanceData data = instances[pbrInstance];
    uint flags = data.lighting.z;
    bool hasTerrainGloss = (flags & 1024u) != 0u;
    float coverage = materialKind > 0.5 ? texture(blendMap, maskUV).a : 1.0;
    if ((flags & 16384u) != 0u)
    {
        vec2 slope = vec2(0.5);
        if ((flags & 32u) != 0u)
        {
            vec3 texel = texture(pbrTexture(pbrNormal), uv).rgb;
            if ((flags & 32768u) != 0u)
                texel = encodeSrgb(texel);
            vec3 normal = normalFromMap(texel, flags);
            if (dot(normal, normal) > 1e-10)
                slope = pbrUnit(normal).xy * 0.5 + 0.5;
        }
        // Terrain's diffuse alpha is a specular coefficient only when the
        // layer has opted into the legacy terrain specular convention.
        float strength = hasTerrainGloss ? texture(diffuseMap, uv).a
            : pbrDefaultDielectricWeight(data.uvRow0.w, data.uvRow1.w, (flags & 128u) != 0u);
        return vec4(slope, strength, coverage);
    }
    float shininess = hasTerrainGloss ? 128.0 : data.specular.w;
    float roughness = data.uvRow0.w >= 0.0 ? data.uvRow0.w : roughnessFromShininess(shininess);
    vec3 properties = vec3(1.0, roughness, data.uvRow1.w);
    if ((flags & 128u) != 0u)
    {
        properties = texture(pbrTexture(pbrProperties), uv).rgb;
        if ((flags & 131072u) != 0u)
            properties = encodeSrgb(properties);
    }
    return vec4(materialProperties(properties), coverage);
}

// Primary map coordinates after optional parallax displacement (set by main()).
vec2 pbrSurfaceUV;
// Tangent frame used for parallax; zero when parallax is inactive.
mat3 pbrParallaxFrame = mat3(0.0);
// Its inverse (view to tangent space), valid while wpbrParallaxFade > 0.
mat3 pbrParallaxInverse = mat3(0.0);
const uint PbrFlagParallax = 8388608u;
const uint PbrFlagTerrainBlend = 16777216u;
// Groundcover: lit from both sides, without the back-face normal flip.
const uint PbrFlagFoliage = 33554432u;
// The draw's blending weights colour and alpha by source alpha: a fragment
// with zero alpha contributes exactly what an all-zero output does.
const uint PbrFlagSkipTransparent = 67108864u;
// Ground or rock: far away, it takes the relief of distantland.glsl.
const uint PbrFlagCraggy = 134217728u;

// Terrain-only colour and depth captured by the backend before blended statics.
layout(set = 2, binding = 13) uniform sampler2D terrainSnapshotColor;
layout(set = 2, binding = 14) uniform sampler2D terrainSnapshotDepth;

// Fade a static surface into the terrain where it meets the ground. The terrain
// point behind this fragment lies on the same view ray, so view positions scale
// with their view depths. Height above that point (along world up) drives the
// blend; a horizontal gate rejects distant terrain seen past object silhouettes.
vec4 terrainBlend(vec4 result, bool reversedDepth, vec3 normal)
{
    // Blending is for surfaces that meet the ground at an angle (rock sides,
    // wall bases). Upward-facing tops of thin slabs (paving, plinths) sit just
    // above the terrain they cover and must not let it show through.
    vec3 dx = dFdx(viewPosition), dy = dFdy(viewPosition);
    vec3 flatNormal = normalize(cross(dx, dy) + vec3(0.0, 0.0, 1e-9));
    flatNormal *= dot(flatNormal, normal) < 0.0 ? -1.0 : 1.0;
    float facingUp = dot(normal, fog.viewUp.xyz);
    float slope = 1.0 - smoothstep(0.5, 0.85, facingUp);
    if (slope <= 0.0)
        return result;
    ivec2 limit = textureSize(terrainSnapshotDepth, 0) - 1;
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), limit);
    float depth = texelFetch(terrainSnapshotDepth, pixel, 0).r;
    if (reversedDepth ? depth <= 0.0 : depth >= 1.0)
        return result;
    vec4 p = fog.depthProjection;
    float denominator = depth * p.z - p.x;
    if (abs(denominator) < 1e-8)
        return result;
    float terrainDistance = abs((p.y - depth * p.w) / denominator);
    float objectDistance = max(-viewPosition.z, 1e-3);
    vec3 terrainPoint = viewPosition * (terrainDistance / objectDistance);
    vec3 up = fog.viewUp.xyz;
    vec3 delta = viewPosition - terrainPoint;
    float height = dot(delta, up);
    float horizontal = length(delta - up * height);
    float range = max(fog.viewUp.w, 1.0);
    if (height < -0.25 * range || horizontal > 8.0 * range)
        return result;
    // Height alone treats any flat surface lying low over terrain (platforms,
    // floors, slabs) as touching it. Also require the terrain to be close behind
    // the fragment along the view ray: near true contact lines that gap shrinks
    // to zero, while a slab's top keeps a gap of thickness / sin(view angle).
    float rayGap = length(delta);
    if (height >= range || rayGap >= range || horizontal >= 8.0 * range)
        return result;
    // Not an even fade: the ground climbs the object in its own shapes. Where
    // its relief stands out (grass, stones, clods, which catch the light its
    // normal map gives them) it reaches higher than in the hollows between;
    // and it lies on what sticks out of the object rather than below.
    vec3 ground = texelFetch(terrainSnapshotColor, pixel, 0).rgb;
    const vec3 luminance = vec3(0.2126, 0.7152, 0.0722);
    // Some two units of ground to each side, whatever the distance.
    vec2 perUnit = 1.0 / max(vec2(length(dx), length(dy)), vec2(1e-3));
    ivec2 reach = ivec2(clamp(perUnit * 2.0, vec2(1.0), vec2(24.0)));
    float around = 0.0, held = 0.0;
    for (int k = 0; k < 4; ++k)
    {
        ivec2 aside = k < 2 ? ivec2(k * 2 - 1, 0) : ivec2(0, k * 2 - 5);
        ivec2 at = clamp(pixel + aside * reach, ivec2(0), limit);
        float there = texelFetch(terrainSnapshotDepth, at, 0).r;
        float away = abs((p.y - there * p.w) / max(abs(there * p.z - p.x), 1e-8));
        // Only the same piece of ground.
        float same = abs(away - terrainDistance) < 2.0 * range ? 1.0 : 0.0;
        around += same * dot(texelFetch(terrainSnapshotColor, at, 0).rgb, luminance);
        held += same;
    }
    float here = dot(ground, luminance);
    float relief = held > 0.0 ? clamp(1.6 * log2((here + 0.004) / (around / held + 0.004)), -1.0, 1.0) : 0.0;
    float ledge = clamp(2.5 * (facingUp - dot(flatNormal, up)), -1.0, 1.0);
    // Far away the shapes are smaller than a pixel: an even fade again.
    float seen = clamp(min(perUnit.x, perUnit.y) * 1.5 - 0.5, 0.0, 1.0);
    float rough = (0.32 * relief + 0.2 * ledge) * seen;
    float climb = 1.0 - max(height, 0.0) / range;
    float crisp = mix(0.42, 0.2, seen);
    float weight = smoothstep(0.55 - crisp, 0.55 + crisp, climb + rough * smoothstep(0.0, 0.25, climb));
    weight *= smoothstep(0.0, 0.2, climb);
    weight *= 1.0 - smoothstep(0.35 * range, range, rayGap);
    weight *= 1.0 - smoothstep(4.0 * range, 8.0 * range, horizontal);
    weight *= slope * 0.9;
    // Also where the snapshot holds no terrain: behind the occluder shell the
    // stored depth lies beyond the blending range and the weight is zero.
    if (weight <= 0.0)
        return result;
    result.rgb = mix(result.rgb, ground, weight);
    return result;
}

vec4 samplePbr(PbrMap map, mat2 primary, mat2 secondary, mat2 tertiary, uint channel)
{
    if (channel == 2u)
        return textureGrad(pbrTexture(map), uv2, tertiary[0], tertiary[1]);
    if (channel == 1u)
        return textureGrad(pbrTexture(map), maskUV, secondary[0], secondary[1]);
    return textureGrad(pbrTexture(map), pbrSurfaceUV, primary[0], primary[1]);
}

// Selected vertex UV channel for each PBR map (normal, specular, properties,
// emissive), packed two bits each in mapData.y.
uint pbrMapUVChannel(uint index)
{
    return (instances[pbrInstance].mapData.y >> (2u * index)) & 3u;
}

#define WPBR_PARALLAX
#include "pbrwareya.glsl"
#include "pointshadows.glsl"

// The PBR lighting model: the port of wareya's OpenMW-PBR (pbrwareya.glsl).
#include "wetsurface.glsl"
#include "enchantsurface.glsl"

vec3 shadePbr(vec4 base, inout vec3 normal, mat2 primary, mat2 secondary, mat2 tertiary, vec3 dx, vec3 dy)
{
    InstanceData data = instances[pbrInstance];
    uint flags = data.lighting.z;
    vec3 geometric = normal;
    // Unconverted 8-bit albedo is gamma encoded; sRGB images were decoded by the sampler.
    bool gammaAlbedo = (flags & 2048u) != 0u;
    vec3 albedo = gammaAlbedo ? decodeSrgb(base.rgb) : base.rgb;
    if ((flags & 32u) != 0u)
    {
        uint channel = pbrMapUVChannel(0u);
        vec2 coordinates = channel == 2u ? uv2 : channel == 1u ? maskUV : pbrSurfaceUV;
        mat2 gradient = channel == 2u ? tertiary : channel == 1u ? secondary : primary;
        vec3 texel = textureGrad(pbrTexture(pbrNormal), coordinates, gradient[0], gradient[1]).xyz;
        if ((flags & 32768u) != 0u)
            texel = encodeSrgb(texel);
        normal = mappedNormal(normal, gradient[0], gradient[1], dx, dy, normalFromMap(texel, flags));
    }

    WareyaSurface s;
    s.metallicity = 0.0;
    s.roughness = 1.0;
    s.ao = 1.0;
    s.sss = 0.0;
    vec3 specularTint = vec3(0.0);
    if ((flags & 64u) != 0u)
    {
        vec4 spec = samplePbr(pbrSpecular, primary, secondary, tertiary, pbrMapUVChannel(1u));
        if ((flags & 65536u) != 0u)
            spec.rgb = encodeSrgb(spec.rgb);
        wpbrSpecMap(spec, s.metallicity, s.roughness, s.ao, s.sss);
    }
    else if ((flags & 1024u) != 0u)
    {
        // Terrain layer specular convention: diffuse alpha is the roughness channel.
        s.roughness = max(base.a * base.a, WPBR_ROUGHNESS_FLOOR);
    }
    else if ((flags & 128u) != 0u)
    {
        // Packed occlusion/roughness/metalness (authored materials and terrain bakes).
        uint channel = pbrMapUVChannel(2u);
        vec2 coordinates = channel == 2u ? uv2 : channel == 1u ? maskUV : pbrSurfaceUV;
        mat2 gradient = channel == 2u ? tertiary : channel == 1u ? secondary : primary;
        vec3 packed = textureGrad(pbrTexture(pbrProperties), coordinates, gradient[0], gradient[1]).rgb;
        if ((flags & 131072u) != 0u)
            packed = encodeSrgb(packed);
        packed = materialProperties(packed);
        s.ao = packed.r;
        s.roughness = max(packed.g * packed.g, WPBR_ROUGHNESS_FLOOR);
        s.metallicity = packed.b;
    }
    else
    {
        // Only albedo-only materials need the gamma-space colour (three pows).
        vec3 gammaColor = gammaAlbedo ? base.rgb : encodeSrgb(base.rgb);
        if (data.uvRow0.w >= 0.0 || data.uvRow1.w > 0.0)
        {
            float estimatedAo;
            wpbrEstimate(gammaColor, s.roughness, estimatedAo);
            if (data.uvRow0.w >= 0.0)
                s.roughness = max(data.uvRow0.w * data.uvRow0.w, WPBR_ROUGHNESS_FLOOR);
            s.metallicity = clamp(data.uvRow1.w, 0.0, 1.0);
        }
        else
        {
            wpbrEstimate(gammaColor, s.roughness, s.ao);
            specularTint = clamp(specularColor, vec3(0.0), vec3(1.0));
        }
    }

    if ((flags & PbrFlagCraggy) != 0u)
        sceneDistantLand.open *= distantCragRelief(viewPosition, dx, dy, normal, s.roughness);
    sceneAmbientOcclusion *= sceneDistantLand.open;

    vec3 enchantment = vec3(0.0), film = vec3(0.0);
    if (mapData.w == 12u)
    {
        mat3 turn = mat3(data.viewFromModel);
        vec3 model = transpose(turn) * (viewPosition - data.viewFromModel[3].xyz) / max(dot(turn[0], turn[0]), 1e-6);
        enchantment = enchantSurface(enchantPlace(model, pbrSurfaceUV), pbrSurfaceUV, s, albedo, normal, film);
    }
    s.albedo = albedo;
    s.vertexColor = color.rgb;
    s.ambientColor = sunDiffuseColor * data.tint.rgb;
    s.normal = normal;
    s.viewDir = pbrUnit(-viewPosition);
    s.indoors = (fog.features.x & 1u) != 0u;
    s.f90 = vec3(1.0) + specularTint;
    s.f0 = mix(vec3(0.04) * s.f90, max(vec3(0.01), albedo), s.metallicity);
    s.f0 = max(s.f0, film);

    // Sun visibility (cascade filtering, parallax self-shadowing) is only read
    // where the sun contributes: wpbrLight returns before using it on surfaces
    // facing away from the sun, except for the subsurface term.
    float shadowing = 1.0;
    vec3 sunDirection = pbrUnit(data.sunPosition.xyz);
    if (any(notEqual(data.sunDiffuse.rgb, vec3(0.0))) && (dot(normal, sunDirection) > 0.0 || s.sss != 0.0))
    {
        if (receivesShadows && shadows.flags.x > 0u)
            shadowing = sunVisibility();
        // Not physical, but land lit from the front has little ambient light
        // to shade: without this its rocks and hills run together.
        shadowing *= mix(1.0, sceneDistantLand.open, 0.7);
        if (shadowing > 0.0 && (flags & PbrFlagParallax) != 0u && (flags & 32u) != 0u)
            shadowing *= wpbrSelfShadow(pbrNormal, pbrSurfaceUV, sunDirection);
    }

    data.sunDiffuse.rgb *= waterCaustics(viewPosition);

    WetLayer wet = wetSurface(s, geometric, data.sunAmbient.rgb, (flags & PbrFlagFoliage) != 0u);
    vec3 result = wpbrShade(s, data, shadowing) * (1.0 - wet.held) + wet.reflected;
    // Emission is modulated by albedo, as in the original.
    result += albedo * sunSpecularColor * data.tint.rgb;
    if ((flags & 256u) != 0u)
    {
        vec3 glow = samplePbr(pbrEmissive, primary, secondary, tertiary, pbrMapUVChannel(3u)).rgb;
        result += (flags & 8192u) != 0u ? glow : decodeSrgb(glow);
    }
    result = max(result + enchantment, vec3(0.0));
    return (flags & 4096u) != 0u ? encodeSrgb(result) : result;
}
