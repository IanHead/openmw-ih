// Port of wareya's "OpenMW-PBR" lighting model (https://github.com/wareya/OpenMW-PBR,
// GPLv3, see files/shaders/vulkan/PBR-CREDITS.md) to the native Vulkan renderer.
//
// The original runs in approximately linear light with a 2.2 gamma; this port uses the
// renderer's exact sRGB transfer functions. Light-strength constants that the original
// applies before linearisation (p_to_linear(color * 2.4)) are converted to their linear
// multipliers (2.4^2.2). Defaults follow the original's high quality configuration:
// height-correlated GGX, LazyDiffuse2 diffuse, multiscatter energy compensation, forced
// quadratic point-light falloff, vertex-colour GI hack, ambient horizon guess, specular AO
// hack, edge normal hack, fake SSS from specular-map alpha and automatic roughness/AO
// estimation for albedo-only materials.

const float WPBR_PI = 3.141592653589793;
// pow(2.4, 2.2): LIGHT_STRENGTH_POINT / LIGHT_STRENGTH_SUN applied in gamma space.
const float WPBR_LIGHT_STRENGTH = 6.8556547;
const float WPBR_SUN_SPECULAR = 0.5;
const float WPBR_FALLOFF_CONSTANT = 4.0;
const float WPBR_AUTO_ROUGHNESS_MIN = 0.35;
const float WPBR_AUTO_ROUGHNESS_MAX = 0.9;
const float WPBR_ROUGHNESS_FLOOR = 0.01;

float wpbrP5(float x)
{
    return (x * x) * (x * x) * x;
}

float wpbrFresnelFactor(float incidence)
{
    float t = clamp(1.0 - incidence, 0.0, 1.0);
    float t2 = t * t;
    return t2 * t2 * t;
}

vec3 wpbrFresnel(float incidence, vec3 f0, vec3 f90)
{
    return mix(f0, f90, wpbrFresnelFactor(incidence));
}

// r is statistical roughness (alpha); see specMapToPBR.
float wpbrDistGGX(float halfIncidence, float r)
{
    float t = halfIncidence * halfIncidence;
    float q = r / (r * r * t - t + 1.00001);
    return q * q * (1.0 / WPBR_PI);
}

// Height-correlated Smith visibility with algebraic cancellation.
float wpbrSmithHC(float NdotV, float NdotL, float r)
{
    float r2 = r * r;
    float a = max(0.0, NdotV) * sqrt(mix(NdotL * NdotL, 1.0, r2));
    float b = max(0.0, NdotL) * sqrt(mix(NdotV * NdotV, 1.0, r2));
    return 0.5 / (a + b + 0.0001);
}

float wpbrBRDF(vec3 n, vec3 v, vec3 l, vec3 h, float roughness)
{
    float NdotL = max(dot(n, l), 0.0);
    if (NdotL <= 0.0)
        return 0.0;
    float NdotH = max(dot(n, h), 0.0);
    float NdotV = max(dot(n, v), 0.0);
    return wpbrDistGGX(NdotH, roughness) * wpbrSmithHC(dot(n, v), dot(n, l), roughness);
}

// Hammon-derived, approximately energy preserving diffuse ("LazyDiffuse2").
vec3 wpbrLazyDiffuse2(vec3 c, vec3 l, vec3 n, vec3 v, float lambert, float r_art)
{
    float dotLV = dot(l, v);
    float dotNL = lambert;
    float dotNV = max(0.0, dot(n, v));
    float q = r_art * ((r_art - 3.05) * r_art + 3.35) - 0.424;
    float facing = 0.5 + 0.5 * dotLV;
    vec3 lv = l + v;
    float dotNH = (dotNL + dotNV) * inversesqrt(max(dot(lv, lv), 1e-8));
    float rough = facing * 0.22 * ((2.5 + dotNH) / (dotNH + 0.04));
    float viewTerm = 1.0 - wpbrP5(1.0 - dotNV);
    float lightTerm = 1.0 - wpbrP5(1.0 - dotNL);
    float smoothTerm = 1.05 * lightTerm * viewTerm;
    float single = mix(smoothTerm, rough, q);
    vec3 multi = q * 0.33 * c;
    return (single + multi) * lambert;
}

struct WareyaSurface
{
    vec3 albedo;
    vec3 vertexColor;
    vec3 ambientColor;
    vec3 normal;
    vec3 viewDir;
    vec3 f0;
    vec3 f90;
    float metallicity;
    float roughness;
    float ao;
    float sss;
    bool indoors;
};

// 1 by night, 0 by day: the light of the moons, broad, dim and without
// shadows. A sharp glint from it on every bump, even behind a hill, looks wet
// and gives away that nothing stands in its way; its diffuse light and the
// relief that shows stay as they are.
float wpbrMoonlight = 0.0;

// radius < 0 selects the sun. Returns the contribution; negative lights feed ambientBias.
vec3 wpbrLight(WareyaSurface s, float shadowing, vec3 lightDir, float radius, float falloff, float cutoff,
    vec3 ambientLightColor, vec3 lightColor, inout vec3 ambientBias)
{
    vec3 light = vec3(0.0);
    vec3 n = s.normal;
    vec3 v = s.viewDir;
    vec3 h = normalize(v + lightDir);
    float lightInsolation = dot(n, lightDir);
    float baseIncidence = lightInsolation;

    if (dot(lightColor, vec3(1.0)) < 0.0)
        ambientBias += lightColor * max(0.0, baseIncidence) * falloff;

    ambientLightColor = max(ambientLightColor, vec3(0.0));
    lightColor = max(lightColor, vec3(0.0));
    falloff = max(falloff, 0.0);

    vec3 diffuseColor = s.albedo;
    float ao = s.ao;
    light += diffuseColor * s.ambientColor * falloff * ao * ambientLightColor;

    // Morrowind vertex colours are mostly baked GI: let them shade sunlight and
    // interior lights instead of tinting the albedo; outdoor point lights use them as AO.
    if (radius < 0.0 || s.indoors)
        lightColor *= s.vertexColor;
    else
        ao *= dot(s.vertexColor, vec3(1.0 / 3.0));

    // Physically wrong, but makes non-PBR assets read much better.
    float specularMask = 1.0 - ao * ao;
    specularMask *= 1.0 - max(0.0, dot(v, n) * dot(lightDir, n));
    specularMask = 1.0 - specularMask;
    diffuseColor *= mix(specularMask, 1.0, 0.4);

    vec3 fresnel = wpbrFresnel(max(dot(h, v), 0.0), s.f0, s.f90);
    float moonlit = radius < 0.0 ? wpbrMoonlight * (1.0 - s.metallicity) : 0.0;
    float specular = wpbrBRDF(n, v, lightDir, h, mix(s.roughness, max(s.roughness, 0.6), moonlit));

    baseIncidence = max(baseIncidence, 0.0);

    if (s.sss != 0.0)
    {
        vec3 sssc = min(diffuseColor, 1.5 - diffuseColor) * 1.3333;
        sssc *= sssc * sssc;
        float sssq = 1.0 - abs(lightInsolation);
        sssq = max(0.0, sssq * 3.0 - 2.0);
        light += sssc * falloff * cutoff * sssq * shadowing * lightColor * ao * 0.1 * s.sss;
    }

    if (baseIncidence == 0.0)
        return light;

    // Reduce specularity near the terminator to conserve energy.
    float adjust = clamp((baseIncidence - 0.07) * 4.0, 0.0, baseIncidence);

    // Multiscatter energy compensation from a fitted DFG approximation.
    float vdot = dot(n, v);
    vdot = max(-vdot * 0.25, vdot);
    float r = s.roughness;
    float rArtist = sqrt(r);
    float invVdot = max(0.0, 1.0 - vdot);
    float f0Part = mix(0.6 * (2.0 * rArtist - r), 0.34, 1.0 - invVdot * invVdot);
    f0Part = mix(0.96 + vdot * vdot * 0.2, f0Part, r);
    vec3 specScale = 1.0 + diffuseColor * (1.0 / max(f0Part, 1e-3) - 1.0);

    specular *= adjust * specularMask;

    vec3 diffuseIllum
        = wpbrLazyDiffuse2(diffuseColor, lightDir, n, v, baseIncidence, rArtist) * (falloff * (1.0 / WPBR_PI));
    vec3 diffuseFresnel = (1.0 - s.f0) * (1.0 - s.metallicity);

    vec3 diff = diffuseColor * diffuseIllum * (lightColor * shadowing) * diffuseFresnel;
    vec3 spec = specular * (lightColor * shadowing) * fresnel * specScale;
    if (radius >= 0.0)
        spec *= falloff;
    else
    {
        spec *= mix(WPBR_SUN_SPECULAR, 1.0, s.metallicity);
        // Least where it only grazes the surface: there hills and trees would hide it.
        spec *= mix(1.0, 0.35 * ao * ao * smoothstep(0.05, 0.7, baseIncidence), moonlit);
    }
    return light + diff + spec;
}

// Quasi horizon/sky/ground environment guess. height is the world-up component.
vec3 wpbrAmbientGuess(float height, vec3 ambientTerm, float roughness)
{
    float t = clamp(height / (roughness + 0.01), -1.0, 1.0);
    t = mix(t, 0.0, clamp(roughness * 2.0 - 1.0, 0.0, 1.0));
    float gradient = mix(mix(0.2, 1.8, height * 0.5 + 0.5), 1.0, roughness);
    return mix(ambientTerm * (0.3 + roughness * 0.2), ambientTerm * 1.5, t * 0.5 + 0.5) * gradient;
}

vec3 wpbrAmbient(WareyaSurface s, vec3 ambientBias, vec3 ambientAdjust, vec3 up)
{
    vec3 light = vec3(0.0);
    vec3 origAmbientTerm = max(s.ambientColor + ambientBias, vec3(0.0));
    vec3 reflection = reflect(-s.viewDir, s.normal);
    bool hasUp = dot(up, up) > 0.5;
    float normalHeight = hasUp ? dot(s.normal, up) : 0.0;
    float reflectionHeight = hasUp ? dot(reflection, up) : 0.0;

    vec3 ambientDiffuseTerm = wpbrAmbientGuess(normalHeight, origAmbientTerm, 0.7);
    light += s.albedo * ambientAdjust * ambientDiffuseTerm * s.ao * (1.0 - s.metallicity);

    if (s.metallicity > 0.0)
    {
        vec3 ambientTerm = wpbrAmbientGuess(reflectionHeight, origAmbientTerm, s.roughness);
        // Inventory previews have black scene ambient and arbitrary orientation.
        if (all(equal(ambientAdjust, vec3(0.0))))
        {
            ambientAdjust = vec3(0.5);
            ambientTerm = origAmbientTerm;
        }
        float vdot = max(dot(s.normal, s.viewDir), 0.0);
        float invRoughness = 1.0 - s.roughness;
        float invVdot = max(0.0, 1.0 - vdot * 2.0);
        float badDfg = invRoughness * invRoughness * (invVdot * invVdot);
        float f90Part = badDfg;
        float f0Part = mix(1.0 - badDfg, 0.5, s.roughness);
        // Darken metallic f90 by albedo: dark metals authored for dim interiors.
        vec3 f90 = s.f90 * (sqrt(max(s.albedo, vec3(0.0))) * 0.8 + 0.2);
        light += ambientAdjust * ambientTerm * s.ao * (s.f0 * f0Part + f90 * f90Part) * s.metallicity;
    }
    return light;
}

// Albedo-only materials: guess roughness/AO from the gamma-space colour.
void wpbrEstimate(vec3 gammaColor, out float roughness, out float ao)
{
    float brightness = dot(gammaColor, vec3(1.0 / 3.0));
    float colorV = max(0.0, brightness - 0.4) * 5.0;
    float colorPart = gammaColor.b * 4.0 - 0.5 + gammaColor.g * 0.5 - gammaColor.r * 0.25;
    float f = clamp(colorPart - colorV, 0.0, 1.0);
    roughness = mix(WPBR_AUTO_ROUGHNESS_MAX, WPBR_AUTO_ROUGHNESS_MIN, f);
    ao = min(1.0, brightness * 2.0 + 0.5);
}

// wareya convention for _spec maps: R metal, G roughness, B ambient occlusion, A 1-SSS.
void wpbrSpecMap(vec4 spec, out float metallicity, out float roughness, out float ao, out float sss)
{
    metallicity = clamp(spec.r, 0.0, 1.0);
    roughness = max(spec.g * spec.g, WPBR_ROUGHNESS_FLOOR);
    ao = clamp(spec.b, 0.0, 1.0);
    sss = 1.0 - spec.a;
}

float wpbrFade(float x)
{
    x = clamp(x, 0.0, 1.0);
    x = 1.0 - x * x;
    return 1.0 - x * x;
}

// Point-light shadow visibility; defined by pointshadows.glsl (1.0 when disabled).
float pointLightVisibility(vec3 lightPosition, float radius, vec3 normal);
float pointLightVisibilityIndexed(float slotCode, vec3 normal);

vec3 wpbrShade(WareyaSurface s, InstanceData data, float shadowing)
{
    // Screen-space occlusion joins the material's (ambient terms only).
    s.ao *= sceneAmbientOcclusion;
    vec3 ambientBias = vec3(0.0);
    vec3 olight = vec3(0.0);
    vec3 sunDir = pbrUnit(data.sunPosition.xyz);
    vec3 sunColor = data.sunDiffuse.rgb * WPBR_LIGHT_STRENGTH;
    vec3 ambientAdjust = data.sunAmbient.rgb;
    wpbrMoonlight = clamp(data.sunSpecular.w, 0.0, 1.0);
    if (any(notEqual(sunColor, vec3(0.0))))
        olight += wpbrLight(s, shadowing, sunDir, -1.0, 1.0, 1.0, vec3(0.0), sunColor, ambientBias);

    uvec4 range = pointLightRange(data.lighting, viewPosition);
    for (uint i = 0u; i < range.y; ++i)
    {
        uint index = pointLightIndex(range, i);
        vec4 attenuation = lights[index].attenuation;
        float radius = attenuation.w;
        if (radius <= 0.0)
            continue;
        vec3 delta = lights[index].position.xyz - viewPosition;
        float distanceSquared = dot(delta, delta);
        if (distanceSquared >= radius * radius)
            continue;
        float lightDistance = sqrt(distanceSquared);
        float cutoff = 1.0 - wpbrFade((lightDistance / radius - 0.75) / 0.25);
        if (cutoff <= 0.0)
            continue;
        float falloff;
        if (attenuation.y > 1e-6)
        {
            // Forced quadratic falloff, scaled so the light keeps its authored reach.
            float constantPart = WPBR_FALLOFF_CONSTANT * WPBR_FALLOFF_CONSTANT;
            falloff = 1.0 / ((distanceSquared + constantPart) * attenuation.y * attenuation.y);
        }
        else
        {
            float legacy = 1.0
                / max(attenuation.x + attenuation.y * lightDistance + attenuation.z * distanceSquared, 1e-6);
            falloff = legacy * legacy;
        }
        falloff *= cutoff * pointLightFarFade(data.lighting, viewPosition, radius);
        // Shadowing scales direct light only; the light's ambient term remains.
        float visibility = (data.lighting.z & ClusteredLightsFlag) != 0u
            ? pointLightVisibilityIndexed(lights[index].position.w, s.normal)
            : pointLightVisibility(lights[index].position.xyz, radius, s.normal);
        vec3 lightDir = delta / max(lightDistance, 1e-6);
        olight += wpbrLight(s, visibility, lightDir, radius + 0.0001, falloff, cutoff, lights[index].ambient.rgb,
            lights[index].diffuse.rgb * WPBR_LIGHT_STRENGTH, ambientBias);
    }
    olight += wpbrAmbient(s, ambientBias, ambientAdjust, fog.viewUp.xyz);
    return olight;
}

#ifdef WPBR_PARALLAX
// Derivative-based tangent frame (wareya's POM_MODE_EXT3: triangle normal).
mat3 wpbrTangentFrame(vec3 viewPos, vec2 coords)
{
    vec3 dpdx = dFdx(viewPos);
    vec3 dpdy = dFdy(viewPos);
    vec3 n = normalize(cross(dpdx, dpdy));
    vec2 duvdx = dFdx(coords);
    vec2 duvdy = dFdy(coords);
    duvdx += sign(duvdx) * 0.00003;
    duvdy += sign(duvdy) * 0.00003;
    float determinant = duvdx.x * duvdy.y - duvdx.y * duvdy.x;
    float invDet = 1.0 / (abs(determinant) > 1e-20 ? determinant : 1e-20);
    vec3 t = (dpdx * duvdy.y - dpdy * duvdx.y) * invDet;
    vec3 b = (dpdy * duvdx.x - dpdx * duvdy.x) * invDet;
    float qs = 1.0 / (min(length(t), length(b)) + 0.00001);
    if (qs >= 0.0004 && qs <= 10000.0)
    {
        t *= qs;
        b *= qs;
    }
    return mat3(t, b, n);
}

const float WPBR_PARALLAX_SCALE = 0.04;
const float WPBR_PARALLAX_BIAS = -(WPBR_PARALLAX_SCALE * 0.5);
// Parallax fades out smoothly instead of switching off at a hard cutoff.
// The view-distance fade ends inside the closest terrain composite-map switch
// (one cell at lod factor 1), where layered terrain loses its height maps.
const float WPBR_PARALLAX_FADE_START = 4096.0;
const float WPBR_PARALLAX_FADE_END = 7680.0;
// Squared UV change per pixel: displacement is sub-pixel past this footprint.
const float WPBR_PARALLAX_FOOTPRINT_START = 0.0025;
const float WPBR_PARALLAX_FOOTPRINT_END = 0.01;
// Parallax strength of this fragment (0 = off) and its height-map LOD, shared
// with self-shadowing so both fade together.
float wpbrParallaxFade = 0.0;
float wpbrParallaxLod = 0.0;

// Linear scan plus binary search against the height stored in the normal map alpha.
// Returns the displaced UV; the shading frame keeps the original derivatives.
vec2 wpbrParallaxOcclusion(PbrMap heightMap, vec2 coords, vec3 viewPos, out mat3 frame)
{
    frame = mat3(0.0);
    wpbrParallaxFade = 0.0;
    // All derivatives and implicit LODs before any per-pixel early return.
    vec2 ddx = dFdx(coords);
    vec2 ddy = dFdy(coords);
    mat3 tangentFrame = wpbrTangentFrame(viewPos, coords);
    float lod = max(textureQueryLod(pbrTexture(heightMap), coords).y, 0.0);
    float footprint = max(dot(ddx, ddx), dot(ddy, ddy));
    float fade = (1.0 - smoothstep(WPBR_PARALLAX_FOOTPRINT_START, WPBR_PARALLAX_FOOTPRINT_END, footprint))
        * (1.0 - smoothstep(WPBR_PARALLAX_FADE_START, WPBR_PARALLAX_FADE_END, length(viewPos)));
    if (fade <= 0.0 || abs(determinant(tangentFrame)) < 1e-12)
        return coords;
    frame = tangentFrame;
    wpbrParallaxFade = fade;
    wpbrParallaxLod = lod;
    pbrParallaxInverse = inverse(frame);
    vec3 eye = pbrParallaxInverse * normalize(-viewPos);
    // Scaling the depth scales the displacement continuously down to zero.
    float scale = WPBR_PARALLAX_SCALE * 0.7 * fade;
    vec3 ray = eye * vec3(-scale, scale, -1.0);
    ray.y = -ray.y;
    if (ray.z > -0.15)
        ray.z = -0.15;
    ray /= abs(ray.z);
    float scaleOffset = -WPBR_PARALLAX_BIAS / WPBR_PARALLAX_SCALE;
    vec3 origin = vec3(coords, scaleOffset) - ray * (1.0 - scaleOffset);
    vec3 target = origin + ray;
    const float steps = 5.0;
    const float stepSize = (1.0 / steps) * 0.9999;
    float start = 0.0;
    float end = 1.0;
    // Heights already sampled at the interval's ends and at the ray origin
    // (parameter zero): the final interpolation reads none again.
    float startHeight = 0.0, endHeight = 0.0, originHeight = 0.0;
    for (float i = 0.0; i <= 1.0; i += stepSize)
    {
        vec3 expected = mix(origin, target, i);
        float height = textureLod(pbrTexture(heightMap), expected.xy, lod).a;
        if (i == 0.0)
            originHeight = height;
        start = i - stepSize;
        end = i;
        startHeight = endHeight;
        endHeight = height;
        if (height > expected.z)
            break;
    }
    for (int i = 0; i < 4; ++i)
    {
        float t = (start + end) * 0.5;
        vec3 expected = mix(origin, target, t);
        float height = textureLod(pbrTexture(heightMap), expected.xy, lod).a;
        if (height > expected.z)
        {
            end = t;
            endHeight = height;
        }
        else
        {
            start = t;
            startHeight = height;
        }
    }
    // An interval starting before the origin is clamped to it.
    vec3 a3 = mix(origin, target, max(start, 0.0));
    vec3 b3 = mix(origin, target, end);
    float a = a3.z - (start > 0.0 ? startHeight : originHeight);
    float b = endHeight - b3.z;
    return mix(a3, b3, a / (abs(a + b) + 0.0001)).xy;
}

// Cheap heightfield self-shadowing toward the sun (wareya's selfShadowApprox).
float wpbrSelfShadow(PbrMap heightMap, vec2 coords, vec3 sunDirView)
{
    // A positive fade implies wpbrParallaxOcclusion accepted the frame.
    if (wpbrParallaxFade <= 0.0)
        return 1.0;
    vec3 sunTangent = pbrParallaxInverse * sunDirView;
    sunTangent /= abs(sunTangent.z) + 0.2;
    const float strength = 6.0;
    const float bodge = 0.03;
    // At least the minified footprint: a fixed fine level aliases at distance.
    float lod = max(wpbrParallaxLod, 2.0);
    float h0 = textureLod(pbrTexture(heightMap), coords, lod).a;
    float h1 = textureLod(pbrTexture(heightMap), coords + sunTangent.xy * bodge, lod).a;
    float expected = h0 + length(sunTangent.xy) * abs(bodge * 1.1);
    float shadow = expected < h1 ? clamp(1.0 - (h1 - expected) * strength, 0.0, 1.0) : 1.0;
    return mix(1.0, shadow, wpbrParallaxFade);
}
#endif
