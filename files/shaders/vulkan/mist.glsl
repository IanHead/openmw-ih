#ifndef MIST_GLSL
#define MIST_GLSL
// [Shaders] vulkan mist: banks of mist rolling through low land, and clouds
// around the mountains. Soft quads, drawn by the rain's pipeline (rain.glsl)
// as two more kinds. inPosition y:
//   4, 5  banks around the viewer, near and far; x: number, z: banks a side.
//         Placed here, on the maps of the world from above (distantland.comp).
//   6     cloud at a mountain (VulkanFrameDriver::peakMesh); inNormal: its
//         middle in the world, inPosition x: width, z: a number of its own,
//         inMaskUV: how much of it there is, its bearing from the summit.
//   7     bank on the floor of a cave or ruin (VulkanFrameDriver::
//         findIndoorMist); as 6, but inMaskUV y: height over width.
// Interpolated to the fragment stage: uv corner, maskUV x kind, y height over
// width; uv2 place in the texture; color x opacity, y sunlit, z haze.
// specularColor: the sun along the quad's right, up and towards the viewer;
// indoors, the light of the lamps.
#include "framestate.glsl"

#ifdef RAIN_VERTEX
layout(set = 2, binding = 29) uniform sampler2D distantLandA;
layout(set = 2, binding = 30) uniform sampler2D distantLandB;

// distantland.comp's map at a place relative to the eye; w < 0: off the map.
vec4 mistLand(vec2 relative)
{
    vec4 map = pointShadows.distantMap[0];
    bool first = map.w >= pointShadows.distantMap[1].w;
    if (!first)
        map = pointShadows.distantMap[1];
    vec2 at = map.xy + relative * map.z;
    if (map.w <= 0.0 || any(lessThan(at, vec2(0.01))) || any(greaterThan(at, vec2(0.99))))
        return vec4(0.0, 1.0, 0.0, -1e6);
    return first ? textureLod(distantLandA, at, 0.0) : textureLod(distantLandB, at, 0.0);
}

// How much haze lies before a place: vaioFogAmount's (vaiofog.glsl), with the
// density at the middle of the way instead of eight steps along it.
float mistHaze(vec3 relative)
{
    float distance = length(relative);
    float extinction = 1.77 * 0.0625 * 9.7 / pow(32768.0, 0.6) * pointShadows.skyExtra.y;
    float density = exp(clamp(-0.00025 * (0.6 * pointShadows.skyExtra.w + 0.45 * relative.z), -8.0, 2.0));
    return 1.0 - exp(-extinction * 0.333 * density * pow(distance, 0.6));
}

void mistVertex(InstanceData data)
{
    vec3 eye = pointShadows.distantEye.xyz;
    float water = pointShadows.distantState.z;
    int kind = int(inPosition.y + 0.5);
    vec3 centre;
    vec3 random;
    float width, shape, amount, lit = 1.0;
    if (kind == 7)
    {
        random = rainRandom(uvec3(uint(inPosition.z), 9u, 301u));
        width = inPosition.x;
        shape = inMaskUV.y;
        float slow = pointShadows.mistState.z * mix(0.05, 0.11, random.x) + random.y * 6.2832;
        // They wander about their place, form and thin out.
        centre = inNormal - eye + vec3(sin(slow), cos(0.8 * slow + random.z * 6.2832), 0.0) * 0.10 * width;
        amount = inMaskUV.x * (0.72 + 0.28 * sin(1.3 * slow + 2.0));
        float range = length(centre);
        amount *= smoothstep(0.15 * width + 40.0, 0.55 * width + 120.0, range) * (1.0 - smoothstep(4500.0, 7000.0, range));
    }
    else if (kind == 6)
    {
        centre = inNormal - eye;
        width = inPosition.x;
        random = rainRandom(uvec3(uint(inPosition.z), 5u, 201u));
        shape = mix(0.30, 0.46, random.x);
        float slow = pointShadows.mistState.z * mix(0.010, 0.022, random.y) + random.z * 6.2832;
        amount = pointShadows.mistState.y * inMaskUV.x * (0.75 + 0.25 * sin(slow));
        // They breathe along the slope a little.
        centre.z += 0.05 * width * sin(0.7 * slow + 2.0);
        float range = length(centre);
        amount *= smoothstep(7500.0, 23500.0, range);
        // On the near side, before the rocks that stand out from the slope.
        vec2 outward = vec2(cos(inMaskUV.y), sin(inMaskUV.y));
        float before = smoothstep(-0.1, 0.5, -dot(outward, centre.xy) / range);
        centre *= 1.0 - before * min(0.55 * width / range, 0.3);
    }
    else
    {
        // A field of places that drifts with the wind; each bank keeps to the
        // ground below it.
        float spacing = kind == 4 ? 1900.0 : 4100.0;
        int side = int(inPosition.z + 0.5);
        int number = int(inPosition.x + 0.5);
        vec2 drift = pointShadows.mistWind.xy;
        ivec2 cell = ivec2(floor((eye.xy - drift) / spacing)) + ivec2(number % side, number / side) - side / 2;
        random = rainRandom(uvec3(uvec2(cell + 65536), 91u + uint(kind)));
        vec3 more = rainRandom(uvec3(uvec2(cell + 65536), 191u + uint(kind)));
        vec2 place = (vec2(cell) + 0.1 + 0.8 * random.xy) * spacing + drift - eye.xy;
        vec4 land = mistLand(place);
        float ground = max(land.z, water);
        // It gathers where the land around is higher, and low down.
        float hollow = smoothstep(-0.12, 0.10, (land.w - land.z) / 2200.0);
        float low = 1.0 - smoothstep(600.0, 4200.0, land.z - water);
        amount = pointShadows.mistState.x * hollow * mix(0.35, 1.0, low);
        // Banks form and thin out.
        amount *= smoothstep(-0.7, 0.6, sin(pointShadows.mistState.z * mix(0.015, 0.035, more.x) + more.y * 6.2832));
        width = spacing * mix(1.5, 2.4, random.z);
        shape = mix(0.20, 0.32, more.z);
        centre = vec3(place, ground + (0.22 * shape + 0.03) * width - eye.z);
        float range = length(centre);
        float reach = 0.5 * float(side) * spacing;
        amount *= kind == 4 ? smoothstep(2700.0, 9100.0, range) * (1.0 - smoothstep(0.6 * reach, 0.95 * reach, range))
                            : smoothstep(8000.0, 13000.0, range) * (1.0 - smoothstep(0.75 * reach, 0.97 * reach, range));
        lit = smoothstep(-300.0, 300.0, centre.z + eye.z + 0.1 * width - land.x);
        if (land.w <= -1e5)
            amount = 0.0;
    }
    vec3 towards = normalize(centre);
    vec3 right = normalize(vec3(towards.y, -towards.x, 1e-5));
    vec3 up = cross(right, towards);
    vec2 corner = inUV * 2.0 - 1.0;
    vec3 relative = centre + 0.5 * width * (right * corner.x + up * corner.y * shape);
    vec3 sun = pointShadows.skySun.xyz;

    vec3 viewPos = (data.viewFromModel * vec4(relative, 1.0)).xyz;
    gl_Position = amount > 0.004 ? data.clipFromModel * vec4(relative, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    uv = inUV;
    maskUV = vec2(float(kind), shape);
    uv2 = random.xy * 7.0;
    color = vec4(amount, lit, kind == 7 ? 0.0 : mistHaze(centre), 0.16 * width);
    viewPosition = viewPos;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    alphaPolicy = vec3(0.0);
    materialKind = 0.0;
    specularColor = vec3(dot(sun, right), dot(sun, up), -dot(sun, towards));
    if (kind == 7 && amount > 0.004)
    {
        // Every lamp of the frame: corners off the screen lie in no cluster.
        uvec4 range = uvec4(data.lighting.x, data.lighting.y, 0u, 0u);
        if ((data.lighting.z & ClusteredLightsFlag) != 0u)
            range = uvec4(0u, clusterLights.z, clusterLights.x, 0u);
        vec3 lamps = 1.4 * rainLamps(data, viewPos, range, 192u);
        // Banks right by a lamp would outshine the walls behind them.
        lamps /= 1.0 + 3.0 * max(lamps.r, max(lamps.g, lamps.b));
        specularColor = data.sunAmbient.rgb + lamps;
    }
    skyDiffuse = skyMoon = skyAtmosphere = vec4(0.0);
    opacity = 1.0;
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = data.mapData;
    softParams = data.softParams;
}
#else
layout(set = 2, binding = 32) uniform sampler2D mistBillows;

// Returns display colour and coverage.
vec4 mistFragment()
{
    float time = pointShadows.mistState.z;
    bool indoors = maskUV.x > 6.5;
    bool peak = maskUV.x > 5.5 && !indoors;
    vec2 p = uv * 2.0 - 1.0;
    // Fuller below than above.
    float body = 1.0 - length(vec2(p.x, p.y > 0.0 ? p.y : p.y * 0.9));
    if (body <= 0.0)
        return vec4(0.0);
    // Two layers sliding past each other: the billows roll.
    vec2 at = vec2(uv.x, uv.y * maskUV.y * 1.5) * (peak ? 0.75 : 0.6) + uv2;
    float speed = peak ? 0.0035 : indoors ? 0.012 : 0.007;
    vec4 broad = texture(mistBillows, at + time * vec2(-speed, 0.25 * speed));
    vec4 fine = texture(mistBillows, at * 2.3 + uv2.yx + time * vec2(-1.9 * speed, -0.7 * speed));
    float thick = 0.62 * broad.r + 0.38 * fine.g;
    float density = smoothstep(0.0, peak ? 0.75 : 0.9, body * 1.7 + (thick - 0.72) * 1.25);
    float alpha = density * color.x;

    // Soft where it meets the land and the water.
    if ((floatBitsToUint(softParams.w) & 1u) != 0u)
    {
        ivec2 size = textureSize(opaqueSceneDepth, 0);
        float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
        alpha *= smoothstep(0.0, 1.0, (softSceneDistance(raw) + viewPosition.z) / max(color.w, 1.0));
    }
    if (indoors)
    {
        // Thins out before the eye passes through it, and with distance: down
        // a tunnel twenty banks lie one behind the other, and must not add up
        // to a wall.
        float range = length(viewPosition);
        alpha *= 0.40 * smoothstep(100.0, 520.0, range) / (1.0 + range * range / (900.0 * 900.0));
        if (alpha <= 0.004)
            return vec4(0.0);
        vec3 light = specularColor * (0.45 + 0.75 * thick + 0.12 * p.y);
        return vec4(min(mix(light, fog.color.rgb, 0.12), vec3(1.0)), alpha);
    }
    float height = dot(pointShadows.distantFromView[2].xyz, viewPosition) + pointShadows.distantState.x;
    alpha *= smoothstep(0.0, 0.25 * color.w, height - pointShadows.distantState.z);
    if (alpha <= 0.004)
        return vec4(0.0);

    if (!physicalSkyView())
        return vec4(mix(fog.color.rgb, vec3(dot(fog.color.rgb, vec3(0.333))), 0.4) * 1.05, alpha);
    vec3 direction = normalize(physicalSkyWorldDirection(viewPosition));
    CloudLight light = cloudLight(direction);
    vec3 sun = specularColor;
    vec2 slope = (broad.ba * 2.0 - 1.0) + 0.6 * (fine.ba * 2.0 - 1.0);
    // Thicker billows bulge towards the viewer; crests catch the light.
    float facing = 0.55 + 0.30 * sun.z - 0.45 * dot(slope, sun.xy) + 0.25 * p.y * max(sun.y, 0.0);
    float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.6) * 4.0 * SKY_PI, 4.0);
    float direct = clamp(facing, 0.12, 1.2) * 0.34 + 0.10 * forward * (1.0 - 0.6 * density);
    vec3 lit = light.ambient * (0.42 + 0.22 * thick + 0.08 * p.y) + light.direct * (direct * color.y);
    vec3 haze = physicalSkyHaze(physicalSkyAboveHorizon(direction));
    // Under closed cloud it hardly differs from the haze around it.
    vec3 dull = mix(light.grey * (0.42 + 0.36 * thick), cloudToLinear(haze) * (1.0 + 0.35 * thick), 0.6);
    lit = mix(lit, dull, min(1.3 * pointShadows.skyClouds2.w, 1.0));
    return vec4(mix(cloudToDisplay(lit), haze, color.z), alpha);
}
#endif
#endif
