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

struct PbrSurface
{
    vec3 normal;
    vec3 eye;
    vec3 albedo;
    vec3 reflectance;
    vec3 grazingReflectance;
    float roughness;
    float alphaSquared;
    float smithView;
    float ndotv;
    bool hasSpecular;
};

vec3 pbrFresnel(PbrSurface surface, float cosine)
{
    float x = 1.0 - clamp(cosine, 0.0, 1.0);
    float x2 = x * x;
    return mix(surface.reflectance, surface.grazingReflectance, x2 * x2 * x);
}

vec3 pbrDirect(PbrSurface surface, vec3 direction, vec3 diffuse, vec3 specular)
{
    float ndotl = dot(surface.normal, direction);
    if (ndotl <= 0.0)
        return vec3(0.0);
    vec3 lambert = ndotl * diffuse * surface.albedo;
    if (!surface.hasSpecular)
        return lambert;
    vec3 halfway = pbrUnit(direction + surface.eye);
    float ndoth = clamp(dot(surface.normal, halfway), 0.0, 1.0);
    vec3 fresnel = pbrFresnel(surface, dot(direction, halfway));
    float h2 = ndoth * ndoth;
    float denominator = (1.0 - h2) + h2 * surface.alphaSquared;
    float distribution = surface.alphaSquared / (denominator * denominator);
    // Fast height-correlated Smith visibility. Light colors use OpenMW's
    // familiar Lambert normalization, so the common 1/pi cancels out.
    float visibility = 0.5 / max(ndotl * surface.smithView
        + surface.ndotv * mix(ndotl, 1.0, surface.roughness), 1e-5);
    return lambert * (1.0 - fresnel) + specular * fresnel * (ndotl * distribution * visibility);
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
    // Concentrated at the contact line (squared falloff) and never a full
    // replacement: the object keeps at least a quarter of its own colour, so
    // the seam softens without the base turning into terrain.
    float weight = 1.0 - smoothstep(0.0, range, max(height, 0.0));
    weight *= weight;
    weight *= 1.0 - smoothstep(0.25 * range, range, rayGap);
    weight *= 1.0 - smoothstep(4.0 * range, 8.0 * range, horizontal);
    weight *= slope * 0.75;
    // A little ordered noise breaks up the iso-height contour on flat ground.
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    weight = clamp(weight + (noise - 0.5) * 0.08 * weight * (1.0 - weight) * 4.0, 0.0, 1.0);
    // Also where the snapshot holds no terrain: behind the occluder shell the
    // stored depth lies beyond the blending range and the weight is zero.
    if (weight <= 0.0)
        return result;
    result.rgb = mix(result.rgb, texelFetch(terrainSnapshotColor, pixel, 0).rgb, weight);
    return result;
}

vec4 samplePbr(PbrMap map, mat2 primary, mat2 secondary, uint alternate)
{
    return alternate != 0u ? textureGrad(pbrTexture(map), maskUV, secondary[0], secondary[1])
                          : textureGrad(pbrTexture(map), pbrSurfaceUV, primary[0], primary[1]);
}

#define WPBR_PARALLAX
#include "pbrwareya.glsl"
#include "pointshadows.glsl"

vec3 shadeWareya(vec4 base, inout vec3 normal, mat2 primary, mat2 secondary, vec3 dx, vec3 dy)
{
    InstanceData data = instances[pbrInstance];
    uint flags = data.lighting.z;
    uint alternate = (flags >> 19u) & 15u;
    // Unconverted 8-bit albedo is gamma encoded; sRGB images were decoded by the sampler.
    bool gammaAlbedo = (flags & 2048u) != 0u;
    vec3 albedo = gammaAlbedo ? decodeSrgb(base.rgb) : base.rgb;
    if ((flags & 32u) != 0u)
    {
        bool useSecondary = (alternate & 1u) != 0u;
        vec2 coordinates = useSecondary ? maskUV : pbrSurfaceUV;
        mat2 gradient = useSecondary ? secondary : primary;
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
        vec4 spec = samplePbr(pbrSpecular, primary, secondary, alternate & 2u);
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
        vec3 packed = textureGrad(pbrTexture(pbrProperties), pbrSurfaceUV, primary[0], primary[1]).rgb;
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

    s.albedo = albedo;
    s.vertexColor = color.rgb;
    s.ambientColor = sunDiffuseColor * data.tint.rgb;
    s.normal = normal;
    s.viewDir = pbrUnit(-viewPosition);
    s.indoors = (fog.features.x & 1u) != 0u;
    s.f90 = vec3(1.0) + specularTint;
    s.f0 = mix(vec3(0.04) * s.f90, max(vec3(0.01), albedo), s.metallicity);

    // Sun visibility (cascade filtering, parallax self-shadowing) is only read
    // where the sun contributes: wpbrLight returns before using it on surfaces
    // facing away from the sun, except for the subsurface term.
    float shadowing = 1.0;
    vec3 sunDirection = pbrUnit(data.sunPosition.xyz);
    if (any(notEqual(data.sunDiffuse.rgb, vec3(0.0))) && (dot(normal, sunDirection) > 0.0 || s.sss != 0.0))
    {
        if (receivesShadows && shadows.flags.x > 0u)
            shadowing = sunVisibility();
        if (shadowing > 0.0 && (flags & PbrFlagParallax) != 0u && (flags & 32u) != 0u)
            shadowing *= wpbrSelfShadow(pbrNormal, pbrSurfaceUV, sunDirection);
    }

    vec3 result = wpbrShade(s, data, shadowing);
    // Emission is modulated by albedo, as in the original.
    result += albedo * sunSpecularColor * data.tint.rgb;
    if ((flags & 256u) != 0u)
    {
        vec3 glow = samplePbr(pbrEmissive, primary, secondary, alternate & 8u).rgb;
        result += (flags & 8192u) != 0u ? glow : decodeSrgb(glow);
    }
    result = max(result, vec3(0.0));
    return (flags & 4096u) != 0u ? encodeSrgb(result) : result;
}

vec3 shadePbr(vec4 base, inout vec3 normal, mat2 primary, mat2 secondary, vec3 dx, vec3 dy)
{
    if ((fog.features.x & 2u) != 0u)
        return shadeWareya(base, normal, primary, secondary, dx, dy);
    InstanceData data = instances[pbrInstance];
    uint flags = data.lighting.z;
    uint alternate = (flags >> 19u) & 15u;
    vec3 baseColor = (flags & 2048u) != 0u ? decodeSrgb(base.rgb) : base.rgb;
    vec3 albedo = baseColor * color.rgb;
    float bakedStrength = -1.0;
    float normalVariance = 0.0;
    if ((flags & 32u) != 0u)
    {
        bool useSecondary = (alternate & 1u) != 0u;
        vec2 coordinates = useSecondary ? maskUV : pbrSurfaceUV;
        mat2 gradient = useSecondary ? secondary : primary;
        vec3 texel = textureGrad(pbrTexture(pbrNormal), coordinates, gradient[0], gradient[1]).xyz;
        if ((flags & 32768u) != 0u)
            texel = encodeSrgb(texel);
        if ((flags & 262144u) != 0u)
            bakedStrength = texel.b;
        vec3 mapped = normalFromMap(texel, flags);
        float lengthSquared = dot(mapped, mapped);
        if ((flags & 512u) == 0u && lengthSquared > 1e-10)
            normalVariance = 0.25 * max(1.0 - lengthSquared, 0.0);
        normal = mappedNormal(normal, gradient[0], gradient[1], dx, dy, mapped);
    }
    float shininess = data.specular.w;
    bool hasPropertiesMap = (flags & 128u) != 0u;
    float defaultWeight = pbrDefaultDielectricWeight(data.uvRow0.w, data.uvRow1.w, hasPropertiesMap);
    // The terrain composite carries a weight for each texel. Its packed
    // roughness texture alone cannot distinguish glossy layers from matte ones.
    vec3 dielectricWeight = vec3(pbrTerrainDielectricWeight(defaultWeight, bakedStrength));
    if (bakedStrength < 0.0 && defaultWeight == 0.0 && shininess > 0.0)
        dielectricWeight = clamp(specularColor, 0.0, 1.0);
    if ((flags & 64u) != 0u)
    {
        vec4 legacy = samplePbr(pbrSpecular, primary, secondary, alternate & 2u);
        if ((flags & 65536u) != 0u)
            legacy.rgb = encodeSrgb(legacy.rgb);
        shininess = 255.0 * legacy.a;
        dielectricWeight = clamp(legacy.rgb * data.ambient.a, 0.0, 1.0);
    }
    else if ((flags & 1024u) != 0u)
    {
        shininess = 128.0;
        dielectricWeight = vec3(base.a);
    }
    float roughness = data.uvRow0.w;
    float metalness = data.uvRow1.w;
    float occlusion = 1.0;
    if (hasPropertiesMap)
    {
        vec3 packed = textureGrad(pbrTexture(pbrProperties), pbrSurfaceUV, primary[0], primary[1]).rgb;
        if ((flags & 131072u) != 0u)
            packed = encodeSrgb(packed);
        packed = materialProperties(packed);
        occlusion = packed.r;
        roughness = packed.g;
        metalness = packed.b;
    }
    occlusion *= sceneAmbientOcclusion;
    // Wet surfaces: water in the pores darkens the diffuse colour, and a thin
    // film reflects like a smooth dielectric.
    float wet = surfaceWetness(normal);
    if (wet > 0.0)
    {
        baseColor *= mix(1.0, 0.62, wet);
        albedo *= mix(1.0, 0.62, wet);
        roughness = roughness < 0.0 ? mix(0.85, 0.3, wet) : mix(roughness, min(roughness, 0.3), wet);
        dielectricWeight = max(dielectricWeight, vec3(wet));
    }
    // Analytically filtered hemispherical environment. Its first directional
    // band fades with lobe width, with uniform ambient in unprobed interiors.
    vec3 up = fog.worldUp.xyz * fog.hemisphere.w;
    float skyDiffuse = clamp(dot(normal, up), -1.0, 1.0);
    vec3 ambientAlbedo = baseColor * data.tint.rgb * sunDiffuseColor * (1.0 - metalness);
    vec3 indirect = ambientAlbedo * (1.0 + fog.hemisphere.rgb * skyDiffuse);
    bool hasSpecular = metalness > 0.0 || any(greaterThan(dielectricWeight, vec3(0.0)));
    PbrSurface surface = PbrSurface(normal, vec3(0.0), albedo * (1.0 - metalness),
        vec3(0.0), vec3(0.0), 0.0, 0.0, 0.0, 0.0, hasSpecular);
    if (hasSpecular)
    {
        if (roughness < 0.0)
            roughness = roughnessFromShininess(shininess);
        // Broaden the lobe as averaged RGB normals shorten in coarse mips.
        float alpha = clamp(roughness * roughness + normalVariance, 0.18 * 0.18, 1.0);
        surface.eye = pbrUnit(-viewPosition);
        surface.reflectance = mix(0.04 * dielectricWeight, albedo, metalness);
        surface.grazingReflectance = mix(dielectricWeight, vec3(1.0), metalness);
        surface.roughness = alpha;
        surface.alphaSquared = alpha * alpha;
        surface.ndotv = clamp(dot(normal, surface.eye), 0.0, 1.0);
        surface.smithView = mix(surface.ndotv, 1.0, alpha);
        float skySpecular = clamp(dot(reflect(-surface.eye, normal), up), -1.0, 1.0) * (1.0 - alpha);
        PbrEnvironmentBrdf dfg = pbrEnvironmentBrdf(sqrt(alpha), surface.ndotv);
        vec3 indirectF = clamp(surface.reflectance * dfg.scale + surface.grazingReflectance * dfg.bias, 0.0, 1.0);
        indirect = indirect * (1.0 - indirectF) + indirectF * (1.0 + fog.hemisphere.rgb * skySpecular);
    }
    vec3 result = occlusion * data.sunAmbient.rgb * indirect + sunSpecularColor * data.tint.rgb;

    vec3 direction = pbrUnit(data.sunPosition.xyz);
    // pbrDirect is zero on surfaces facing away from the sun: no shadow lookups there.
    if ((any(notEqual(data.sunDiffuse.rgb, vec3(0))) || any(notEqual(data.sunSpecular.rgb, vec3(0))))
        && dot(surface.normal, direction) > 0.0)
    {
        float visibility = receivesShadows && shadows.flags.x > 0u ? sunVisibility() : 1.0;
        // Parallax self-shadowing (1.0 unless main() ran parallax for this fragment).
        if (visibility > 0.0 && (flags & PbrFlagParallax) != 0u && (flags & 32u) != 0u)
            visibility *= wpbrSelfShadow(pbrNormal, pbrSurfaceUV, direction);
        result += visibility * pbrDirect(surface, direction, data.sunDiffuse.rgb, data.sunSpecular.rgb);
    }
    bool classic = pointLightClassic(data.lighting);
    uvec4 range = pointLightRange(data.lighting, viewPosition);
    for (uint i = 0u; i < range.y; ++i)
    {
        uint index = pointLightIndex(range, i);
        vec4 falloff = lights[index].attenuation;
        vec3 delta = lights[index].position.xyz - viewPosition;
        float distanceSquared = dot(delta, delta);
        if (!classic && (falloff.w <= 0.0 || distanceSquared >= falloff.w * falloff.w))
            continue;
        float distance = sqrt(distanceSquared);
        float attenuation = 1.0 / max(dot(falloff.xyz, vec3(1.0, distance, distanceSquared)), 1e-6);
        if (!classic)
        {
            float fade = clamp(4.0 * distance / falloff.w - 3.0, 0.0, 1.0);
            fade = 1.0 - fade * fade;
            attenuation *= fade * fade;
        }
        attenuation *= pointLightFarFade(data.lighting, viewPosition, falloff.w);
        result += attenuation * (occlusion * ambientAlbedo * lights[index].ambient.rgb
            + ((data.lighting.z & ClusteredLightsFlag) != 0u
                    ? pointLightVisibilityIndexed(lights[index].position.w, surface.normal)
                    : pointLightVisibility(lights[index].position.xyz, falloff.w, surface.normal))
                * pbrDirect(surface, delta / max(distance, 1e-6), lights[index].diffuse.rgb, lights[index].specular.rgb));
    }
    if ((flags & 256u) != 0u)
    {
        vec3 glow = samplePbr(pbrEmissive, primary, secondary, alternate & 8u).rgb;
        result += (flags & 8192u) != 0u ? glow : decodeSrgb(glow);
    }
    result = max(result, vec3(0.0));
    return (flags & 4096u) != 0u ? encodeSrgb(result) : result;
}
