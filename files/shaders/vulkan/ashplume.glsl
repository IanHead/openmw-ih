#ifndef ASH_PLUME_GLSL
#define ASH_PLUME_GLSL
// [Shaders] vulkan ash plume: the column of ash over the crater of Red
// Mountain, drawn by the rain's pipeline as kind 9 (VulkanFrameDriver::
// appendMist). One quad that turns about the vertical to face the viewer, and
// level discs for looking up into it from below or inside the crater. Where the
// column has bent over with the wind it breaks up into puffs, each a quad of its
// own that drifts, grows and frays. Looking along the wind the bend does not
// show and the quad would stand there like a board: from there puffs rise out of
// the crater in its stead (ashEndOn).
// inPosition x: the unit of its shape (it rises to two thirds of that and drifts
// off 5 of them), z: seconds of its pattern to begin with; inMaskUV.x: height
// of a disc, 0 for the quad, y: number of a puff from 1, over 100; inNormal: the crater in the world.
// data.parameters.z: how much of it shows.
// Interpolated to the fragment stage: uv place on the quad or disc, maskUV.y
// unit; uv2 x how far across the view the wind takes it, y height of the disc, or below zero how far a puff has
// come (0 to 1), whose own number is in uv2 x;
// color x opacity, y how much nearer it comes with each unit of its
// drift, over its distance, z haze, w seconds; specularColor: the sun along the quad's right, up and
// towards the viewer.

// Its middle at 0 to 1 of its way: downwind and up. Straight up at first,
// then ever more with the wind.
vec2 ashWay(float t)
{
    return vec2(5.0 * pow(t, 2.6), 0.66 * (1.0 - pow(1.0 - t, 2.2)));
}

// Half as wide as this, after so long a way.
float ashWide(float way)
{
    return 0.044 + 0.42 * (1.0 - exp(-0.60 * way));
}

#ifdef RAIN_VERTEX
// How far the mountain has gone into the fog at the end of the view distance, as basic.frag does it.
float ashGone(vec3 foot)
{
    return fog.range.y > 0.0 ? smoothstep(0.8 * fog.range.y, fog.range.y, length(foot)) : 0.0;
}

// The haze before it. Near the mountain it stands out a little; from far away, where the mountain is faint, it is no
// clearer than the mountain is.
float ashHaze(vec3 foot, vec3 place, float near)
{
    float share = mix(near, 1.0, smoothstep(60000.0, 130000.0, length(foot)));
    return max(share * mistHaze(place), ashGone(foot));
}

const float AshPuffs = 96.0;
// Those above this number rise out of the crater.
const float AshRisers = 30.0;

// How far one looks along the wind, up it or down.
float ashEndOn(vec2 wind, vec2 towards)
{
    return 1.0 - smoothstep(0.20, 0.55, abs(wind.x * towards.y - wind.y * towards.x));
}

void ashPuffVertex(InstanceData data, vec2 wind, vec3 foot, float unit)
{
    float number = floor(inMaskUV.y * 100.0 + 0.5);
    bool riser = number > AshPuffs + 0.5;
    float along = riser ? ashEndOn(wind, normalize(foot.xy + vec2(1e-3, 0.0))) : 1.0;
    // Half an hour from the column to where the last of it is gone.
    float cycle = (pointShadows.mistState.z + inPosition.z) / (riser ? 420.0 : 1800.0)
        + (riser ? (number - AshPuffs) / AshRisers : number / AshPuffs);
    float age = fract(cycle);
    uint turn = uint(max(floor(cycle), 0.0));
    vec3 random = rainRandom(uvec3(uint(number), turn, 401u));
    vec3 more = rainRandom(uvec3(uint(number), turn, 402u));
    // Blown along evenly, it wanders off to the sides and up and down.
    vec2 way = ashWay(pow(mix(0.030, 1.0, age), 1.0 / 2.6));
    way.x *= 1.0 + 0.6 * age;
    float wander = 2.0 * random.x - 1.0;
    wander *= 0.6 + 0.4 * abs(wander);
    float aside = wander * (0.03 + 1.9 * pow(age, 0.8));
    float high = (random.y - 0.42) * (0.05 + 0.95 * pow(age, 0.8));
    float size = (0.13 + 0.68 * pow(age, 0.75)) * mix(0.7, 1.35, random.z);
    float shows = smoothstep(0.0, 0.17, age) * pow(max(1.0 - age / mix(0.68, 1.0, more.z), 0.0), 0.65);
    if (riser)
    {
        // Up the column to where the others have taken over.
        way = ashWay(0.56 * age);
        // Uneven at its sides, and the wider the higher.
        float wide = ashWide(length(way)) * (0.72 + 1.0 * age);
        aside = wander * 1.3 * wide;
        high = (random.y - 0.5) * 1.1 * wide;
        size = (1.05 * wide + 0.05 * age) * mix(0.55, 1.6, random.z);
        shows = along * smoothstep(0.0, 0.06, age) * smoothstep(1.0, 0.55, age) * smoothstep(4500.0, 9000.0, length(foot.xy));
        age *= 0.12;
    }
    vec3 centre = foot + vec3(wind * way.x + vec2(-wind.y, wind.x) * aside, way.y + high) * unit;
    vec3 towards = normalize(centre);
    vec3 right = normalize(vec3(towards.y, -towards.x, 1e-5));
    vec3 up = cross(right, towards);
    vec2 corner = inUV * 2.0 - 1.0;
    // Flatter from the side than from below.
    float shape = mix(0.62, 1.0, smoothstep(0.3, 0.9, abs(towards.z)));
    vec3 relative = centre + (right * corner.x + up * corner.y * shape) * (size * unit);

    float amount = data.parameters.z * shows * mix(0.75, 1.0, more.x) * (1.0 - smoothstep(0.4, 1.0, ashGone(foot)));
    // Not one that fills the view.
    amount *= smoothstep(0.35, 0.9, length(centre) / (size * unit));
    gl_Position = amount > 0.004 ? data.clipFromModel * vec4(relative, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    if (gl_Position.w > 0.0)
        gl_Position.z = (data.lighting.z & 8u) != 0u ? max(gl_Position.z, 1e-6 * gl_Position.w) : min(gl_Position.z, 0.999999 * gl_Position.w);
    uv = corner;
    maskUV = vec2(9.0, shape);
    uv2 = vec2(7.0 * more.y + 0.31 * number, -max(age, 0.001));
    color = vec4(amount, length(way), ashHaze(foot, centre, mix(0.85, 0.55, min(pointShadows.skyClouds2.w, 1.0))), inPosition.z);
    viewPosition = (data.viewFromModel * vec4(relative, 1.0)).xyz;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    alphaPolicy = vec3(0.0);
    materialKind = 0.0;
    vec3 sun = pointShadows.skySun.xyz;
    specularColor = vec3(dot(sun, right), dot(sun, up), -dot(sun, towards));
    skyDiffuse = skyMoon = skyAtmosphere = vec4(0.0);
    opacity = 1.0;
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = data.mapData;
    softParams = data.softParams;
}

void ashVertex(InstanceData data)
{
    // The wind over the island, high up.
    const vec2 wind = vec2(-0.86, -0.51);
    vec3 eye = pointShadows.distantEye.xyz;
    float unit = inPosition.x, disc = inMaskUV.x;
    vec3 foot = inNormal - eye;
    float range = length(foot.xy);
    vec3 towards = vec3(foot.xy / max(range, 1.0), 0.0);
    vec3 right = vec3(towards.y, -towards.x, 0.0);
    vec3 relative;
    // What is left of it in the fog would hide the sky and the clouds behind it.
    float amount = data.parameters.z * (1.0 - smoothstep(0.4, 1.0, ashGone(foot)));
    float drift = 0.0, nearer = 0.0;
    if (inMaskUV.y > 0.0)
    {
        ashPuffVertex(data, wind, foot, unit);
        return;
    }
    if (disc > 0.0)
    {
        // Where the column is at that height.
        float t = 1.0 - pow(1.0 - disc / 0.66, 1.0 / 2.2);
        vec2 middle = ashWay(t);
        vec2 corner = (inUV * 2.0 - 1.0) * 1.5;
        relative = foot + vec3(wind * middle.x + corner * ashWide(length(middle)), disc) * unit;
        uv = corner;
        amount *= (1.0 - smoothstep(4500.0, 10000.0, range)) * smoothstep(300.0, 1500.0, foot.z + disc * unit);
        right = vec3(1.0, 0.0, 0.0);
        towards = vec3(0.0, 0.0, 1.0);
    }
    else
    {
        drift = dot(wind, right.xy);
        drift = (drift < 0.0 ? -1.0 : 1.0) * max(abs(drift), 0.15);
        // What drifts towards the viewer looms larger and higher up, what drifts
        // away sinks to the horizon.
        nearer = clamp(-dot(wind, towards.xy) * unit / max(range, 1.0), -3.0, 3.0);
        float most = 1.0 / max(1.0 - 2.6 * nearer, 0.3);
        float reach = (nearer > 0.269 ? 0.7 / nearer : 2.6) * most * drift;
        float edge = 0.45 * max(most, 1.0);
        float across = mix(min(reach, 0.0) - edge, max(reach, 0.0) + edge, inUV.x);
        float above = inUV.y * 1.2 * max(most, 1.0);
        relative = foot + (right * across + vec3(0.0, 0.0, above)) * unit;
        uv = vec2(across, above);
        // Flat as it is, not for those who stand in it.
        amount *= smoothstep(4500.0, 9000.0, range) * (1.0 - ashEndOn(wind, towards.xy));
    }

    vec3 viewPos = (data.viewFromModel * vec4(relative, 1.0)).xyz;
    gl_Position = amount > 0.004 ? data.clipFromModel * vec4(relative, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    // It reaches beyond the far plane, but must not be cut off there.
    if (gl_Position.w > 0.0)
        gl_Position.z = (data.lighting.z & 8u) != 0u ? max(gl_Position.z, 1e-6 * gl_Position.w) : min(gl_Position.z, 0.999999 * gl_Position.w);
    maskUV = vec2(9.0, unit);
    uv2 = vec2(drift, disc);
    color = vec4(amount, nearer, ashHaze(foot, foot + vec3(0.0, 0.0, 0.3 * unit), mix(0.8, 0.5, min(pointShadows.skyClouds2.w, 1.0))), inPosition.z);
    viewPosition = viewPos;
    viewNormal = vec3(0.0, 0.0, 1.0);
    clipDistance = 1.0;
    alphaPolicy = vec3(0.0);
    materialKind = 0.0;
    vec3 sun = pointShadows.skySun.xyz;
    specularColor = vec3(dot(sun, right), sun.z, -dot(sun, towards));
    skyDiffuse = skyMoon = skyAtmosphere = vec4(0.0);
    opacity = 1.0;
    screenPosition = gl_Position;
    sunDiffuseColor = sunSpecularColor = vec3(0.0);
    mapData = data.mapData;
    softParams = data.softParams;
}
#else
// How many of its own widths it has come after so long a way: billows grow as
// it does.
float ashRise(float way)
{
    return log(1.0 + 4.1 * way) / 0.18;
}

// The fire in the crater on ash above it. way: how far from it.
vec3 ashFire(float way, float under, float crack, float pulse)
{
    float low = exp(-7.5 * way);
    vec3 fire = mix(vec3(0.55, 0.045, 0.008), vec3(1.0, 0.24, 0.035), low * crack);
    return fire * (pulse * low * (0.10 + 0.55 * under * under + 0.55 * crack));
}

// A level cut, seen from below: its billows turn about slowly, and glow.
vec4 ashDisc()
{
    float time = pointShadows.mistState.z + color.w, y = uv2.y;
    float turn = 0.012 * time * (1.0 - y) + 9.0 * y;
    vec2 p = mat2(cos(turn), sin(turn), -sin(turn), cos(turn)) * uv;
    // It wells up from the middle.
    vec2 at = p * 0.21 + vec2(0.37, 0.61) * (7.0 * y) + time * vec2(0.0016, -0.0011);
    vec4 broad = texture(mistBillows, at);
    vec2 push = (broad.ba - 0.5) * 0.12;
    vec4 middle = texture(mistBillows, at * 2.3 + push + time * vec2(-0.003, 0.002));
    vec4 fine = texture(mistBillows, at * 5.6 + 1.6 * push);
    float r = length(uv);
    if (r >= 1.45 || color.x <= 0.0)
        return vec4(0.0);
    float thick = 0.50 * broad.r + 0.32 * middle.r + 0.18 * fine.g;
    float density = smoothstep(0.0, 0.55, 1.25 * (1.0 - r) + 0.9 * (thick - 0.55));
    float alpha = density * mix(0.55, 0.92, smoothstep(0.02, 0.25, y)) * color.x;
    if (alpha <= 0.004)
        return vec4(0.0);
    vec2 slope = (broad.ba * 2.0 - 1.0) + 0.8 * (middle.ba * 2.0 - 1.0) + 0.45 * (fine.ba * 2.0 - 1.0);
    float under = clamp(0.62 + 0.45 * dot(slope, vec2(0.6, 0.8)), 0.0, 1.0);
    float crack = smoothstep(0.66, 0.30, thick);
    float pulse = 0.82 + 0.18 * sin(0.7 * time + 5.0 * broad.r) * sin(0.23 * time);
    vec3 around = cloudToLinear(fog.color.rgb);
    float glowing = 1.0;
    if (physicalSkyView())
    {
        CloudLight light = cloudLight(vec3(0.0, 0.0, 1.0));
        // Little daylight comes down through it.
        around = light.ambient * 0.35 + light.direct * 0.05;
        glowing = mix(2.4, 1.2, smoothstep(-0.12, 0.10, light.sun.z));
    }
    vec3 lit = vec3(0.215, 0.175, 0.160) * around * (0.35 + 0.9 * under * smoothstep(0.35, 0.85, thick));
    lit += ashFire(0.55 * y, under, crack, pulse) * glowing;
    return vec4(cloudToDisplay(lit), alpha);
}

// One puff of what the wind carries off.
vec4 ashPuff()
{
    float time = pointShadows.mistState.z + color.w, age = -uv2.y;
    vec2 at = vec2(uv.x, uv.y * maskUV.y) * mix(0.17, 0.30, age) + vec2(uv2.x, 1.7 * uv2.x);
    // Its billows turn over slowly.
    vec4 broad = texture(mistBillows, at + time * vec2(0.0011, -0.0007));
    vec2 push = (broad.ba - 0.5) * 0.10;
    vec4 middle = texture(mistBillows, at * 2.2 + push + time * vec2(-0.0016, 0.0012));
    vec4 fine = texture(mistBillows, at * 5.1 + 1.6 * push);
    float r2 = dot(uv, uv);
    if (r2 >= 1.0 || color.x <= 0.0)
        return vec4(0.0);
    float thick = 0.48 * broad.r + 0.32 * middle.r + 0.20 * fine.g;
    // It frays into wisps, and those thin out.
    float mass = 1.15 * (1.0 - sqrt(r2)) + mix(1.1, 2.0, age) * (thick - mix(0.56, 0.61, age));
    float alpha = smoothstep(0.0, mix(0.55, 1.1, age), mass) * smoothstep(1.0, 0.7, r2) * 0.88 * color.x;
    if (alpha <= 0.004)
        return vec4(0.0);
    vec3 direction = physicalSkyView() ? normalize(physicalSkyWorldDirection(viewPosition)) : vec3(0.0, 0.0, 1.0);
    // It pales as it thins.
    vec3 ash = mix(vec3(0.215, 0.175, 0.160), vec3(0.30, 0.27, 0.26), age);
    vec3 haze = fog.color.rgb, lit = ash * cloudToLinear(fog.color.rgb) * (0.5 + thick);
    if (physicalSkyView())
    {
        CloudLight light = cloudLight(direction);
        haze = physicalSkyHaze(physicalSkyAboveHorizon(direction));
        vec2 slope = (broad.ba * 2.0 - 1.0) + 0.8 * (middle.ba * 2.0 - 1.0) + 0.45 * (fine.ba * 2.0 - 1.0);
        vec3 normal = normalize(vec3(0.7 * uv - 0.9 * slope, sqrt(1.0 - r2) + 0.35));
        float hollow = smoothstep(0.35, 0.85, thick);
        float facing = clamp(0.5 + 0.55 * dot(normal, specularColor), 0.0, 1.0);
        float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.65) * 4.0 * SKY_PI, 5.0);
        vec3 direct = light.direct * (facing * facing * mix(0.35, 1.1, hollow) + 0.30 * forward * (1.0 - alpha));
        lit = ash * (light.ambient * (0.28 + 0.60 * hollow) + 1.25 * direct);
        lit = mix(lit, ash * light.grey * (0.45 + 0.75 * hollow), min(1.3 * pointShadows.skyClouds2.w, 1.0));
    }
    // The fire in the crater, on those just above it.
    float glowing = physicalSkyView() ? mix(2.6, 1.0, smoothstep(-0.12, 0.10, pointShadows.skySun.z)) : 1.0;
    float pulse = 0.82 + 0.18 * sin(0.7 * time + 5.0 * broad.r) * sin(0.23 * time);
    float under = clamp(0.45 - 0.5 * uv.y + 0.5 * (middle.b - 0.5), 0.0, 1.0);
    lit += ashFire(color.y, under, smoothstep(0.66, 0.30, thick), pulse) * glowing;
    return vec4(mix(cloudToDisplay(lit), haze, clamp(color.z, 0.0, 1.0)), alpha);
}

// Its way as it is seen from here, how much larger it seems there (z), and
// which way it goes on screen.
vec3 ashSeen(float t, out vec2 along)
{
    vec2 way = ashWay(t);
    vec2 step_ = vec2(13.0 * pow(t, 1.6), 1.452 * pow(1.0 - t, 1.2));
    float depth = 1.0 - color.y * way.x;
    float larger = 1.0 / max(depth, 0.3);
    float turns = depth > 0.3 ? color.y * step_.x * larger : 0.0;
    vec2 stretch = vec2(uv2.x, 1.0);
    along = (step_ + way * turns) * stretch * larger;
    return vec3(way * stretch * larger, larger);
}

vec4 ashFragment()
{
    if (uv2.y > 0.0)
        return ashDisc();
    if (uv2.y < 0.0)
        return ashPuff();
    float time = pointShadows.mistState.z + color.w;
    // The nearest place on its way: a look along it, then closer.
    vec2 along = vec2(0.0, 1.0);
    float t = 0.0, nearest = 1e9;
    for (int i = 0; i <= 10; ++i)
    {
        vec2 off = ashSeen(float(i) / 10.0, along).xy - uv;
        float square = dot(off, off);
        if (square < nearest)
        {
            nearest = square;
            t = float(i) / 10.0;
        }
    }
    for (int i = 0; i < 4; ++i)
    {
        vec2 off = ashSeen(clamp(t, 0.0, 0.999), along).xy - uv;
        t = clamp(t - clamp(dot(off, along) / max(dot(along, along), 1e-3), -0.1, 0.1), 0.0, 1.0);
    }
    vec3 seen = ashSeen(clamp(t, 0.0, 0.999), along);
    vec2 middleWay = ashWay(t), up2 = normalize(along + vec2(0.0, 1e-4));
    vec2 out2 = vec2(up2.y, -up2.x);
    float y = length(middleWay);
    // Blown along, it is flatter than wide.
    float wide = ashWide(y) * mix(1.0, 0.55, smoothstep(0.35, 0.85, t)) * seen.z;
    vec2 offset = uv - seen.xy;
    float u = dot(offset, out2) / wide;
    // Beyond its two ends.
    float past = abs(dot(offset, up2)) / wide;
    // Before any return: derivatives need every pixel.
    float side = clamp(u, -0.98, 0.98);
    // Around the column rather than across it.
    float turned = asin(side) * 0.6366;
    float rise = time * 0.010;
    vec2 at = vec2(0.78 * turned, 0.29 * ashRise(y) - rise) + vec2(0.13, 0.0);
    vec4 broad = texture(mistBillows, at * 0.62);
    vec2 push = (broad.ba - 0.5) * 0.10;
    vec4 middle = texture(mistBillows, at * 1.45 + push + vec2(0.31, -0.30 * rise));
    vec4 fine = texture(mistBillows, at * 3.7 + 1.6 * push + vec2(0.71, -0.55 * rise));
    if (abs(u) >= 1.45 || past > 0.6 || color.x <= 0.0)
        return vec4(0.0);

    float thick = 0.50 * broad.r + 0.32 * middle.r + 0.18 * fine.g;
    // Torn at its edges, more so the higher.
    float torn = mix(0.55, 1.5, t);
    float body = 1.0 - sqrt(u * u + past * past);
    float mass = 1.25 * body + torn * (thick - 0.62);
    float density = smoothstep(0.0, mix(0.18, 1.05, t), mass);
    // It thins out as it spreads.
    // Little by little: its puffs take over all along this stretch.
    float gone = clamp((t + 0.20 * (0.6 - thick) - 0.24) / 0.52, 0.0, 1.0);
    density *= 1.0 - gone * gone * gone * (gone * (gone * 6.0 - 15.0) + 10.0);
    // Overhead the quad ends.
    density *= smoothstep(0.3, 0.55, 1.0 / seen.z);
    density *= smoothstep(0.0, 0.03, uv.y);
    float alpha = density * mix(0.98, 0.80, t) * color.x;
    if ((floatBitsToUint(softParams.w) & 1u) != 0u)
    {
        ivec2 size = textureSize(opaqueSceneDepth, 0);
        float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
        alpha *= smoothstep(0.0, 1.0, (softSceneDistance(raw) + viewPosition.z) / 900.0);
    }
    if (alpha <= 0.004)
        return vec4(0.0);

    vec3 sun = specularColor;
    vec2 slope = (broad.ba * 2.0 - 1.0) * 0.9 + 0.8 * (middle.ba * 2.0 - 1.0) + 0.45 * (fine.ba * 2.0 - 1.0);
    // The side of a round column, with billows on it.
    vec3 normal = normalize(vec3(out2 * (side - 1.15 * slope.x) + up2 * (0.15 - 1.15 * slope.y), sqrt(1.0 - side * side) + 0.25));
    float hollow = smoothstep(0.35, 0.85, thick);
    float facing = clamp(0.5 + 0.62 * dot(normal, sun), 0.0, 1.0);
    vec3 direction = physicalSkyView() ? normalize(physicalSkyWorldDirection(viewPosition)) : vec3(0.0, 0.0, 1.0);
    vec3 lit;
    vec3 haze = fog.color.rgb;
    // Ash, reddened by the blight.
    const vec3 ash = vec3(0.215, 0.175, 0.160);
    float glowing = 1.0;
    if (physicalSkyView())
    {
        CloudLight light = cloudLight(direction);
        haze = physicalSkyHaze(physicalSkyAboveHorizon(direction));
        // Thin parts before the sun light up, more and more of it on the way to its puffs.
        float loose = smoothstep(0.12, 0.42, t);
        float forward = min(skyHenyeyGreenstein(light.cosTheta, 0.65) * 4.0 * SKY_PI, 5.0);
        vec3 direct = light.direct * (facing * facing * mix(0.30, 1.15, hollow) + 0.30 * forward * (1.0 - density * mix(1.0, 0.62, loose)));
        lit = ash * (light.ambient * (mix(0.22, 0.28, loose) + 0.68 * hollow) * (0.8 + 0.2 * mix(normal.y, 1.0, loose)) + 1.25 * direct);
        lit = mix(lit, ash * light.grey * (0.45 + 0.75 * hollow), min(1.3 * pointShadows.skyClouds2.w, 1.0));
        glowing = mix(2.6, 1.0, smoothstep(-0.12, 0.10, light.sun.z));
    }
    else
        lit = ash * cloudToLinear(fog.color.rgb) * (0.5 + hollow);
    // The fire in the crater from below: deep between the billows, and on
    // whatever bulges downwards. It pulses slowly.
    float pulse = 0.82 + 0.18 * sin(0.7 * time + 5.0 * broad.r) * sin(0.23 * time);
    float under = clamp(0.45 - 0.75 * normal.y, 0.0, 1.0);
    lit += ashFire(y, under, smoothstep(0.66, 0.30, thick), pulse) * glowing;
    return vec4(mix(cloudToDisplay(lit), haze, clamp(color.z, 0.0, 1.0)), alpha);
}
#endif
#endif
