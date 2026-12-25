#ifndef LIGHT_RAYS_GLSL
#define LIGHT_RAYS_GLSL
// [Shaders] vulkan light rays: sunlight and shade in misty air, by the
// sun's shadow maps. One draw over the scene through the rain's
// pipeline as kind 10 (VulkanFrameDriver::appendRays).
// The mesh is a fine grid over the window. At each of its points the vertex
// stage walks out along the view ray and adds up how much lit and how much
// shaded air there is up to each of eight distances; a pixel takes what lies
// before its own surface. So edges stay sharp, and the walks are few.
// inPosition x, z: column and row. data.tint: amount, how thick the air is per
// unit, how far the rays reach, how much darker its shade is by day.
// Interpolated to the fragment stage: viewPosition the view ray at depth 1;
// skyDiffuse, skyMoon: lit air up to each distance; skyAtmosphere, color: shaded
// air; maskUV.y the reach.
const float RaySpread = 1.7;
#ifdef RAIN_VERTEX
layout(set = 2, binding = 3) uniform sampler2D rayShadow0;
layout(set = 2, binding = 4) uniform sampler2D rayShadow1;
layout(set = 2, binding = 5) uniform sampler2D rayShadow2;
layout(set = 2, binding = 6) uniform sampler2D rayShadow3;

float rayCompare(sampler2D map, vec3 at)
{
    return dot(step(vec4(at.z), textureGather(map, at.xy, 0)), vec4(0.25));
}

// Whether the sun reaches a place in the air (view space).
float rayLit(vec3 place)
{
    for (uint i = 0u; i < min(shadows.flags.x, 4u); ++i)
    {
        vec4 projected = shadows.matrices[i] * vec4(place, 1.0);
        if (projected.w <= 0.0)
            continue;
        vec3 at = projected.xyz / projected.w;
        if (any(lessThan(at.xy, vec2(0.02))) || any(greaterThan(at.xy, vec2(0.98))) || at.z <= 0.0)
            continue;
        if ((shadows.flags.z & (1u << i)) != 0u)
        {
            vec4 region = shadows.regions[i] * vec4(place, 1.0);
            vec3 valid = region.xyz / max(region.w, 1e-8);
            if (any(greaterThanEqual(abs(valid.xy), vec2(1.0))) || valid.z >= 1.0)
                continue;
        }
        at.z = min(at.z, 1.0);
        return i == 0u ? rayCompare(rayShadow0, at) : i == 1u ? rayCompare(rayShadow1, at)
            : i == 2u ? rayCompare(rayShadow2, at) : rayCompare(rayShadow3, at);
    }
    return 1.0;
}

void rayVertex(InstanceData data)
{
    vec2 at = inUV * 2.0 - 1.0;
    mat4 clip = data.clipFromModel;
    vec3 ray = mat3(data.viewFromModel) * inverse(mat3(clip[0].xyw, clip[1].xyw, clip[2].xyw)) * vec3(at, 1.0);
    float stretch = length(ray), reach = data.tint.z, thick = data.tint.y;
    // Neighbours look at places between each other's.
    int column = int(inPosition.x + 0.5), row = int(inPosition.z + 0.5);
    float offset = (float((column & 1) * 2 + ((column ^ row) & 1)) + 0.5) * 0.125 + 0.25;
    float lit = 0.0, shade = 0.0, from = 0.0;
    float litTo[8], shadeTo[8];
    const int steps = 14;
    for (int slice = 0; slice < 8; ++slice)
    {
        float to = reach * pow(float(slice + 1) / 8.0, RaySpread);
        float part = (to - from) / float(steps);
        for (int i = 0; i < steps; ++i)
        {
            float d = from + part * (float(i) + offset);
            float weight = thick * part * stretch * exp(-thick * d * stretch);
            float open = mix(rayLit(ray * d), 1.0, smoothstep(0.75, 1.0, d / reach));
            lit += weight * open;
            shade += weight * (1.0 - open);
        }
        litTo[slice] = lit;
        shadeTo[slice] = shade;
        from = to;
    }
    gl_Position = vec4(at, 0.5, 1.0);
    uv = inUV;
    maskUV = vec2(10.0, reach);
    uv2 = vec2(0.0);
    viewPosition = ray;
    skyDiffuse = vec4(litTo[0], litTo[1], litTo[2], litTo[3]);
    skyMoon = vec4(litTo[4], litTo[5], litTo[6], litTo[7]);
    skyAtmosphere = vec4(shadeTo[0], shadeTo[1], shadeTo[2], shadeTo[3]);
    color = vec4(shadeTo[4], shadeTo[5], shadeTo[6], shadeTo[7]);
    alphaPolicy = vec3(data.tint.x, data.tint.w, 0.0);
    materialKind = (data.lighting.z & 8u) != 0u ? 1.0 : 0.0;
    opacity = 1.0;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    specularColor = data.emission.rgb;
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = data.mapData;
    softParams = data.softParams;
}
#else
vec4 rayFragment()
{
    if (!physicalSkyView())
        return vec4(0.0);
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
    bool sky = materialKind > 0.5 ? raw <= 0.0 : raw >= 1.0;
    float to = 8.0 * pow(sky ? 1.0 : clamp(softSceneDistance(raw) / maskUV.y, 0.0, 1.0), 1.0 / RaySpread);
    float before[9] = float[9](0.0, skyDiffuse.x, skyDiffuse.y, skyDiffuse.z, skyDiffuse.w, skyMoon.x, skyMoon.y, skyMoon.z, skyMoon.w);
    float dark[9] = float[9](0.0, skyAtmosphere.x, skyAtmosphere.y, skyAtmosphere.z, skyAtmosphere.w, color.x, color.y, color.z, color.w);
    int slice = min(int(to), 7);
    float part = to - float(slice);
    float lit = mix(before[slice], before[slice + 1], part), shade = mix(dark[slice], dark[slice + 1], part);

    vec3 direction = normalize(physicalSkyWorldDirection(viewPosition));
    vec3 sun = pointShadows.skySun.xyz;
    float high = smoothstep(0.0, 0.10, sun.z);
    // Fog and dust throw most of the light onwards.
    float forward = min(skyHenyeyGreenstein(dot(direction, sun), 0.55) * 4.0 * SKY_PI, 5.0);
    vec3 haze = physicalSkyCalmHaze(physicalSkyAboveHorizon(direction));
    // Open air is the brightest, and glows towards the sun. Whatever stands in
    // the sun's way draws a darker shaft through it, which is what sets off the
    // light between.
    float amount = alphaPolicy.x * high;
    vec3 warm = mix(vec3(1.0), specularColor / max(max(specularColor.r, max(specularColor.g, specularColor.b)), 1e-3), 0.6);
    float glow = max(forward - 0.6, 0.0);
    float grey = dot(haze, vec3(0.2126, 0.7152, 0.0722));
    // Bright fog has little room above it: it must not burn out.
    glow *= clamp(1.35 - 1.5 * grey, 0.12, 1.0);
    vec3 light = mix(haze, vec3(grey), 0.5) * warm * (lit * amount * 0.27 * glow / (1.0 + 0.35 * glow));
    float deep = alphaPolicy.y * smoothstep(0.08, 0.30, sun.z);
    float cover = clamp(shade * amount * (mix(0.36, 0.72, deep) + 0.05 * forward), 0.0, mix(0.52, 0.80, deep));
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    light += (fract(noise + vec3(0.0, 0.3333, 0.6667)) - 0.5) / 255.0;
    return vec4(max(light + haze * mix(0.45, 0.34, deep) * cover, vec3(0.0)), max(cover, 0.002));
}
#endif
#endif
