#ifndef FIREANDSMOKE_GLSL
#define FIREANDSMOKE_GLSL
// [Shaders] vulkan flames and vulkan smoke: the game's own fire, smoke and
// steam particles, each drawn as a moving tongue of flame or a curling wisp
// instead of a still picture. Place, size, age and fading stay the game's; the
// texture only gives the colour.
// mapData.w: Render::Draw::ParticleStyle. maskUV: a number of the particle's
// own and its age, 0 to 1. uv2: its size, the size its kind starts with. skyMoon.x: seconds.
// specularColor: the light that falls on smoke.

float wispHash(vec2 p)
{
    p = fract(p * vec2(0.1031, 0.1030));
    p += dot(p, p.yx + 33.33);
    return fract((p.x + p.y) * p.x);
}

float wispNoise(vec2 p)
{
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(wispHash(i), wispHash(i + vec2(1.0, 0.0)), f.x),
        mix(wispHash(i + vec2(0.0, 1.0)), wispHash(i + vec2(1.0, 1.0)), f.x), f.y);
}

float wispNoise(vec3 p)
{
    vec3 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    vec2 low = i.xy + i.z * vec2(37.0, 17.0), high = low + vec2(37.0, 17.0);
    const vec2 e = vec2(1.0, 0.0);
    vec4 a = vec4(wispHash(low), wispHash(low + e), wispHash(low + e.yx), wispHash(low + e.xx));
    vec4 b = vec4(wispHash(high), wispHash(high + e), wispHash(high + e.yx), wispHash(high + e.xx));
    vec4 c = mix(a, b, f.z);
    return mix(mix(c.x, c.y, f.x), mix(c.z, c.w, f.x), f.y);
}

// Round billows with creases between them.
float billow(vec3 p)
{
    return abs(2.0 * wispNoise(p) - 1.0);
}

// The mean colour of the picture; many come without smaller copies, whose last
// would hold it.
vec3 textureTint()
{
    vec3 sum = textureLod(diffuseMap, vec2(0.5), 12.0).rgb;
    for (int i = 0; i < 6; ++i)
    {
        float turn = 1.0472 * float(i) + 0.3;
        sum += textureLod(diffuseMap, vec2(0.5) + (i % 2 == 0 ? 0.13 : 0.27) * vec2(cos(turn), sin(turn)), 12.0).rgb;
    }
    return sum / 7.0;
}

// Fades out over a distance before what stands behind.
float wispSoft(float reach)
{
    if ((floatBitsToUint(softParams.w) & 1u) == 0u)
        return 1.0;
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    float raw = texelFetch(opaqueSceneDepth, clamp(ivec2(gl_FragCoord.xy), ivec2(0), size - 1), 0).r;
    // Nothing but sky.
    if ((uint(alphaPolicy.z) & 8u) != 0u ? raw <= 1e-7 : raw >= 1.0)
        return 1.0;
    return smoothstep(0.0, 1.0, (softSceneDistance(raw) + viewPosition.z) / max(reach, 0.5));
}

// Burning wood: thin sheets of flame that stretch and tear as they rise.
// Each particle is a soft slice of one fire (sunDiffuseColor: the place in
// it, rising with it), so the sheets run on from one to the next.
vec4 woodFlame(vec3 hue)
{
    float age = maskUV.y, time = skyMoon.x;
    vec2 p = vec2(uv.x * 2.0 - 1.0, uv.y * 2.0 - 1.0);
    // Broad below, drawn together above.
    p.x *= 1.0 + 0.45 * uv.y;
    float body = 1.0 - dot(p, p);
    if (body <= 0.0)
        return vec4(0.0);
    vec3 at = sunDiffuseColor * vec3(1.25, 1.25, 0.5);
    float sway = wispNoise(at * 0.9 + vec3(0.0, 0.0, -0.7 * time)) - 0.5;
    at += vec3(sway, -0.8 * sway, 0.5 * sway) * 1.5;
    // The creases of the noise are the sheets.
    float sheet = 1.0 - billow(at);
    float shred = 1.0 - billow(at * vec3(2.3, 2.3, 1.7) + vec3(1.7, 5.1, -0.9 * time));
    float field = body * 0.95 + 0.75 * sheet * sheet + 0.35 * shred - mix(0.75, 1.45, age);
    float cover = smoothstep(0.0, 0.75, field) * smoothstep(0.0, 0.12, age);
    if (cover <= 0.004)
        return vec4(0.0);
    float heat = cover * (0.45 + 0.4 * sheet + 0.25 * shred) * (1.15 - 0.85 * age);
    // Deep orange, orange, then yellow where it is hottest; other fires keep
    // the colour of their texture.
    vec3 warm = hue * hue;
    vec3 flame = mix(warm * warm * vec3(0.75, 0.6, 0.5), warm * vec3(1.0, 0.95, 0.7), smoothstep(0.05, 0.45, heat));
    flame = mix(flame, mix(hue, vec3(1.0, 0.72, 0.3), 0.6), smoothstep(0.45, 0.95, heat));
    float alpha = cover * (0.16 + 0.42 * heat) * color.a;
    return vec4(flame * mix(vec3(1.0), color.rgb, 0.5) * alpha, 0.9 * alpha);
}

// A better mixed one, for patterns seen large.
float rollHash(vec2 p)
{
    vec3 q = fract(vec3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return fract((q.x + q.y) * q.z);
}
// Gradient noise about 0, smoother than wispNoise: -0.7 to 0.7.
float curlNoise(vec2 p)
{
    vec2 i = floor(p), f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    vec4 a = 6.2831853 * vec4(rollHash(i), rollHash(i + vec2(1.0, 0.0)), rollHash(i + vec2(0.0, 1.0)), rollHash(i + vec2(1.0, 1.0)));
    vec4 g = cos(a) * vec4(f.x, f.x - 1.0, f.x, f.x - 1.0) + sin(a) * vec4(f.y, f.y, f.y - 1.0, f.y - 1.0);
    return mix(mix(g.x, g.y, u.x), mix(g.z, g.w, u.x), u.y);
}

// After photographs of burning logs: flames are thin sheets, brightest where
// they are seen edge on.
// p: x across, y up, both in half widths; tall: height in the same.
// hearth: 1 for a wide fire on the ground, 0 for a torch.
vec4 fireSheet(vec2 p, float tall, float risen, float own, float hearth, vec3 hue)
{
    float y = p.y / tall;
    // Rolls of hot air at the sides pull the sheet about, more the higher.
    vec2 q = p;
    float loose = smoothstep(0.02, 0.55, y);
    q.x += curlNoise(vec2(p.x * 0.5 + own, p.y * 0.5 - risen * 0.6)) * 0.95 * loose;
    q.x += curlNoise(vec2(p.x * 1.1 - own, p.y * 1.0 - risen * 0.95)) * 0.5 * loose;
    q.x += curlNoise(vec2(p.x * 2.6 + own, p.y * 2.4 - risen * 1.5)) * 0.2 * loose;
    q.y += curlNoise(vec2(p.x * 1.3 + own * 2.0, p.y * 1.1 - risen)) * 0.5 * loose;
    // Tongues: tall, narrow, pointed.
    vec2 at = vec2(q.x * 1.55 + own * 3.0, q.y * 0.36 - risen * 0.6);
    float s = curlNoise(at) + 0.42 * curlNoise(at * vec2(2.1, 1.9) + 7.0) + 0.13 * curlNoise(at * vec2(4.4, 3.4) + 3.0);
    float side = abs(p.x) / (0.8 + 0.4 * smoothstep(0.0, 0.18, y) - 0.45 * y);
    float f = s * (0.75 + 0.5 * loose) + 0.5 - 0.88 * y - 0.6 * side * side * side - 0.5 * smoothstep(0.8, 1.0, y);
    if (f <= 0.0)
        return vec4(0.0);
    // Some edges are crisp, others blurred or torn; none is an even line.
    float vary = curlNoise(vec2(q.x * 0.9 + own * 1.7, q.y * 0.7 - risen * 0.7)) + 0.4 * curlNoise(vec2(q.x * 2.7, q.y * 1.7 - risen * 1.1));
    float soft = smoothstep(-0.3, 0.45, vary);
    float inside = smoothstep(0.0, mix(0.05, 0.42, soft) * (0.6 + 0.8 * y), f);
    // A sheet seen edge on, at its outline, glows most; its middle is thin.
    float rim = exp(-f / 0.1) * (1.0 - soft), glow = exp(-f / 0.35);
    // Folds and fine streaks run with the flow.
    float g = curlNoise(vec2(q.x * 2.1 - own, q.y * 0.5 - risen * 0.75)) + 0.3 * curlNoise(vec2(q.x * 4.7, q.y * 1.3 - risen * 1.15));
    float wide = mix(0.05, 0.16, soft);
    float fold = exp(-abs(g) / wide) * smoothstep(0.02, 0.25, f), veil = exp(-abs(g) / 0.22);
    float streak = 0.72 + 0.8 * curlNoise(vec2(q.x * 7.0 + g * 2.0, q.y * 1.1 - risen * 1.0)) + 0.35 * curlNoise(vec2(q.x * 15.0 - own, q.y * 2.0 - risen * 1.5));
    float low = 1.0 - smoothstep(0.0, 0.5, y);
    float power = inside * (0.05 + 0.16 * glow + 0.42 * rim + 0.36 * fold + 0.34 * veil + 0.5 * low * smoothstep(0.1, 0.8, f)) * (1.25 - 0.75 * y);
    power *= mix(1.0, clamp(streak, 0.2, 1.4), 0.75);
    // At its foot the gas has not caught yet.
    power *= smoothstep(0.0, 0.16, y + 0.12 * s);
    // Seen from above, the feet of the sheets must not show as lines on the
    // ground: they thin out below, sooner towards their sides.
    power *= mix(1.0, smoothstep(0.0, 0.34, y + 0.1 * s - 0.16 * p.x * p.x), hearth);
    // Young flame, just off the wood, burns hottest.
    float young = exp(-max(y, 0.0) * 5.5);
    power *= 1.12 + 0.95 * young;
    vec3 warm = max(pow(hue, vec3(2.35)) - 0.06, 0.0) * 1.06, hot = pow(hue, vec3(1.35));
    vec3 light = mix(warm, hot, smoothstep(0.35, 1.2, power)) * power * 1.55;
    light += vec3(1.0, 0.86, 0.55) * hot * smoothstep(0.75, 1.9, power) * 0.9;
    return vec4(light, clamp(power * 0.4, 0.0, 0.75));
}

// One steady flame of a candle or a lamp. p: across from -1 to 1, up from 0
// to 1 its length.
vec4 candleFlame(vec2 p, float time, float own, vec3 hue)
{
    // It quivers about ten times a second, in fits, and stands calmer between.
    float fit = 0.3 + 0.7 * smoothstep(-0.2, 0.35, curlNoise(vec2(time * 0.6, own + 8.3)));
    float y = p.y / (0.87 + 0.04 * curlNoise(vec2(time * 1.7, own)) + 0.14 * fit * curlNoise(vec2(time * 15.0, own + 1.7)));
    float x = p.x + pow(max(y, 0.0), 1.6) * (0.2 * curlNoise(vec2(time * 0.9, own + 3.1)) + 0.34 * fit * curlNoise(vec2(time * 8.0, own + 5.9))
        + (0.12 + 0.24 * fit) * curlNoise(vec2(y * 1.7 - time * 12.0, own)));
    if (y <= 0.0 || y >= 1.0)
        return vec4(0.0);
    // A drop: round below, drawn to a point.
    float wide = 1.35 * pow(y, 0.55) * pow(1.0 - y, 0.95);
    float in_ = 1.0 - abs(x) / max(wide, 1e-3);
    if (in_ <= 0.0)
        return vec4(0.0);
    float body = smoothstep(0.0, 0.3, in_);
    // Dim about the wick, brightest above it, fainter at the tip.
    float bright = smoothstep(0.06, 0.42, y) * (1.0 - 0.45 * smoothstep(0.7, 1.0, y));
    float core = smoothstep(0.05, 0.75, in_);
    vec3 warm = max(pow(hue, vec3(2.35)) - 0.06, 0.0) * 1.06, hot = mix(pow(hue, vec3(0.75)), vec3(1.0, 0.9, 0.7), 0.35);
    vec3 light = mix(warm, hot, core * bright) * body * (0.22 + 1.0 * bright);
    // Blue where it takes its air.
    light += vec3(0.05, 0.12, 0.4) * body * (1.0 - smoothstep(0.05, 0.28, y)) * smoothstep(0.0, 0.05, y);
    light *= 1.0 + 0.3 * fit * curlNoise(vec2(time * 13.0, own + 11.3));
    return vec4(light, body * (0.1 + 0.8 * bright));
}

// One fold of a sheet of smoke at g = 0: a bright edge with a veil to one side.
float smokeFold(float g, float w, float veil)
{
    return exp(-abs(g) / w) + 0.5 * exp(-max(g, 0.0) / veil) * smoothstep(-w, w, g);
}

// The smoke of a candle: a soft thread that rises slowly, opens into thin veils
// and curls over in wisps, brightest along the folds. p: across from -1 to 1, up
// from 0 to 1; the quad is 3.4 half widths high. around: the light on it.
vec4 candleSmoke(vec2 p, float time, float own, vec3 hue, vec3 around)
{
    float y = p.y, fine = fwidth(p.x);
    float loose = smoothstep(0.03, 0.62, y), turn = time * 0.06;
    vec2 q = vec2(p.x, y * 3.4 - time * 0.30);
    q.x -= 0.16 * smoothstep(0.02, 0.3, y) * curlNoise(vec2(own + 5.0, q.y * 0.9))
        + 0.75 * loose * curlNoise(vec2(own, q.y * 0.45));
    // Carried along by eddies within eddies.
    float f = 0.9, a = 0.95;
    for (int i = 0; i < 3; ++i)
    {
        q += a * loose * vec2(curlNoise(q * f + vec2(own, turn)), curlNoise(q * f + vec2(19.3 - own, 7.7 - turn)));
        f *= 2.05;
        a *= i == 0 ? 0.5 : 0.36;
    }
    float m = q.x / (max(0.045, 0.8 * fine) + 0.55 * loose);
    float body = exp(-1.6 * m * m);
    float w = 0.035 + 1.5 * fine;
    float folds = smokeFold(curlNoise(vec2(q.x * 1.7 + own + 3.1, q.y * 0.75 + own)), w, 0.20)
        + 0.6 * smokeFold(-curlNoise(vec2(q.x * 3.3 - own, q.y * 1.3 + 31.0)), 1.3 * w, 0.16) + 0.10;
    folds *= 0.035 / w * 0.5 + 0.5;
    float patches = clamp(0.75 + 1.3 * curlNoise(vec2(q.x * 1.1 + 50.0, q.y * 0.8 + own)), 0.1, 1.4);
    float thick = body * mix(0.75, 0.85 * folds * patches, smoothstep(0.03, 0.22, loose));
    float cover = 0.42 * min(thick, 1.3) * smoothstep(0.0, 0.05, y) * (1.0 - smoothstep(0.4, 1.0, y)) * smoothstep(1.0, 0.7, abs(p.x));
    // By its own flame from below, less the higher.
    vec3 warm = pow(hue, vec3(1.5));
    vec3 light = warm * (0.75 * exp(-4.0 * y) + 0.12) + 0.75 * around;
    return vec4(light * cover, cover);
}

// Smooth noise in space about 0, out of the texture these draws carry as their
// mask (FrameDriver::mAirNoise): its green is its red moved by (37, 17), which
// makes the next layer.
float rollNoise(vec3 p)
{
    vec3 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    vec2 v = textureLod(blendMap, (i.xy + vec2(37.0, 17.0) * i.z + f.xy + 0.5) / 256.0, 0.0).rg;
    return mix(v.x, v.y, f.z) - 0.5;
}

// A level cut through a fire, for looking down into it: several lie over one
// another. p: from its middle, in half widths; y: how high, 0 to 1.
vec4 fireSlice(vec2 p, float y, float tall, float risen, float own, vec3 hue)
{
    // The same rolling air at every height, further on its way the lower.
    float z = y * tall * 0.75 - risen * 0.85;
    vec2 q = p;
    float loose = 0.35 + 0.9 * y;
    q += vec2(rollNoise(vec3(p * 0.8 + own, z * 0.7)), rollNoise(vec3(p * 0.8 - own, z * 0.7 + 9.0))) * 1.5 * loose;
    q += vec2(rollNoise(vec3(p * 2.1 + own, z * 1.3 + 4.0)), rollNoise(vec3(p * 2.1 - own, z * 1.3 + 17.0))) * 0.55 * loose;
    float s = rollNoise(vec3(q * 1.7 + own, z)) + 0.5 * rollNoise(vec3(q * 3.7, z * 1.6 + 5.0));
    float f = s * 1.5 + 0.62 - 0.95 * y - 0.8 * dot(p, p) * (0.7 + 1.1 * y);
    if (f <= 0.0)
        return vec4(0.0);
    float inside = smoothstep(0.0, 0.3, f);
    // Tongues seen along their length: soft licks away from the middle.
    float r = length(q);
    vec2 way = q / (r + 0.3);
    float g = rollNoise(vec3(way * 2.6 + own, r * 0.9 + z)) + 0.4 * rollNoise(vec3(way * 5.5 - own, r * 1.6 + z * 1.4));
    float lick = exp(-abs(g) / 0.07) * smoothstep(0.1, 0.7, r), veil = exp(-abs(g) / 0.2);
    float shred = clamp(0.75 + 1.5 * rollNoise(vec3(q * 4.5, z * 1.8)), 0.25, 1.5);
    float power = inside * (0.1 + 0.16 * exp(-f / 0.2) + 0.3 * lick + 0.3 * veil) * (1.05 - 0.5 * y) * shred;
    // Down to the hot heart.
    float heart = exp(-y * 3.0) * exp(-dot(p, p) * 1.6);
    power += inside * heart * 0.95 * shred;
    vec3 warm = max(pow(hue, vec3(2.35)) - 0.06, 0.0) * 1.06, hot = pow(hue, vec3(1.35));
    vec3 light = mix(warm, hot, smoothstep(0.35, 1.2, power)) * power * 1.1;
    light += vec3(1.0, 0.86, 0.55) * hot * smoothstep(0.75, 1.7, power) * 0.7;
    return vec4(light, clamp(power * 0.35, 0.0, 0.6));
}

// An ember on the wing (RenderAssets::importEmbers): a bright head, a bent and
// fading tail.
vec4 emberStreak()
{
    float back = (1.0 - uv.y) * -uv2.y;
    float tail = max(back - 1.0, 0.0) / max(-uv2.y - 1.0, 0.1);
    float x = (uv.x * 2.0 - 1.0) * 1.6 + 0.45 * sin(tail * 3.5 + maskUV.x * 40.0) * tail;
    float wide = back < 1.0 ? sqrt(max(back * (2.0 - back), 0.0)) : 1.0 - 0.8 * tail;
    float body = 1.0 - smoothstep(0.15, 1.0, abs(x) / max(wide, 1e-3));
    body *= (1.0 - tail) * (1.0 - tail);
    vec3 light = color.rgb * 1.5 * body + vec3(0.5, 0.35, 0.15) * color.r * smoothstep(0.6, 1.0, body);
    return vec4(light, 0.35 * body) * color.a;
}

// One whole fire (RenderAssets::importFire). sunDiffuseColor: how far its
// pattern has risen and a number of the layer's own; -uv2.y: height over half
// the width of its quad. Candles: sunDiffuseColor.z is 1, their smoke 0.8; up to 0.4: a hearth.
vec4 hearthFire(vec3 hue)
{
    if (sunDiffuseColor.z > 2.5)
        return fireSlice((uv * 2.0 - 1.0) * 1.7, maskUV.y, -uv2.y, sunDiffuseColor.x, sunDiffuseColor.y, hue) * color.a;
    if (sunDiffuseColor.z > 1.5)
        return emberStreak();
    if (sunDiffuseColor.z > 0.5 && sunDiffuseColor.z < 0.9)
        return candleSmoke(vec2(uv.x * 2.0 - 1.0, uv.y), skyMoon.x, sunDiffuseColor.y, hue, specularColor) * color.a;
    if (sunDiffuseColor.z > 0.5)
        return candleFlame(vec2((uv.x * 2.0 - 1.0) * 1.15, uv.y), 0.85 * skyMoon.x, sunDiffuseColor.y, hue) * color.a;
    vec2 p = vec2((uv.x * 2.0 - 1.0) * 1.9, uv.y * -uv2.y * 1.9);
    return fireSheet(p, -uv2.y * 1.9, sunDiffuseColor.x, sunDiffuseColor.y, sunDiffuseColor.z / 0.4, hue) * color.a;
}

// Multiplied by its coverage: flames lie over one another, for added up they
// would all turn white.
vec4 particleFlame()
{
    vec3 hue = textureTint();
    hue /= max(max(hue.r, max(hue.g, hue.b)), 0.02);
    // Fires of wood, whose pictures run from red to white, all burn orange;
    // green, blue or purple ones keep their colour.
    hue = mix(hue, vec3(1.0, 0.63, 0.37), step(0.98, hue.r) * smoothstep(-0.05, 0.05, hue.g - hue.b));
    // Cyan ones, as at Castle Karstaag, would be one flat patch: green and blue
    // both at their full.
    hue = mix(hue, vec3(0.2, 0.5, 1.0), 0.9 * smoothstep(0.6, 0.8, min(hue.g, hue.b)) * smoothstep(0.75, 0.55, hue.r));
    if (uv2.y < 0.0)
        return hearthFire(hue);
    // By the size they start with: large flames shrink as they go out.
    if (uv2.y > 6.0)
        return woodFlame(hue);
    // The flame of a candle or a lamp quivers where it stands.
    float seed = maskUV.x * 61.0;
    float time = skyMoon.x * (0.72 + 0.26 * maskUV.x) + seed;
    float x = uv.x * 2.0 - 1.0, y = uv.y;
    x += (wispNoise(vec2(y * 1.6 - time * 9.0, seed)) - 0.5) * pow(y, 1.2) * 0.35;
    float width = 0.62 * sin(3.14159 * pow(clamp(y, 0.0, 1.0), 0.75));
    float inside = 1.0 - abs(x) / max(width, 1e-3);
    if (inside <= 0.0)
        return vec4(0.0);
    float lick = wispNoise(vec2(x * 2.4 + seed, y * 2.2 - time * 7.0));
    float body = smoothstep(0.0, 0.6, inside - lick * y * 0.25 + 0.05) * smoothstep(0.02, 0.35, y);
    float heat = body * min(inside * 1.4, 1.0) * (1.1 - 0.6 * y);
    vec3 flame = mix(hue * hue * hue * 0.7, hue * hue, smoothstep(0.05, 0.5, heat));
    flame = mix(flame, mix(hue, vec3(1.0, 0.78, 0.4), 0.5), smoothstep(0.5, 1.05, heat));
    float alpha = body * (0.2 + 0.5 * heat) * color.a;
    return vec4(flame * mix(vec3(1.0), color.rgb, 0.5) * alpha, alpha);
}

float smokeRolls(vec2 p, int octaves)
{
    float sum = 0.0, part = 0.5;
    p = mat2(0.819, 0.574, -0.574, 0.819) * p;
    for (int i = 0; i < octaves; ++i)
    {
        sum += part * curlNoise(p);
        p = mat2(1.6, 1.2, -1.2, 1.6) * p * 1.03 + 3.7;
        part *= 0.5;
    }
    return sum;
}

// How thick the smoke is at c: across, in half widths of the plume there, and
// how many widths up, so that rolls grow as the plume does. x: with all its
// wisps, y: only its larger rolls, which cast the shadows.
vec2 smokeThick(vec2 c, float risen, float own, int octaves)
{
    vec2 q = vec2(c.x * 1.1 + own, c.y * 1.1 - risen);
    vec2 roll = vec2(smokeRolls(q * 0.9 + 5.0, 3), smokeRolls(q * 0.9 + vec2(17.0, 9.0), 3));
    // Folded twice: billows upon billows, torn at their edges.
    vec2 curl = octaves > 3 ? vec2(smokeRolls(q * 2.6 + roll * 2.6 + 31.0, 2), smokeRolls(q * 2.6 + roll * 2.6 + 47.0, 2)) : vec2(0.0);
    vec2 at = q * 1.5 + roll * 1.7;
    float n = smokeRolls(at + curl * 0.55, octaves);
    float wander = curlNoise(vec2(own + 0.37, c.y * 0.55 - risen * 0.6)) * 0.5;
    float u = c.x + wander + roll.x * 0.8;
    float body = exp(-u * u * 2.2);
    float mass = body * (1.0 + 2.5 * n) - 0.13 + 0.32 * n;
    float wisps = mass > 0.0 ? mass * mass / (mass + 0.16) : 0.0;
    return vec2(wisps + 0.1 * exp(-u * u * 1.1), max(mass, 0.0));
}

// p: x across, y up, from the mouth, in half widths of the mouth; opens: how
// fast it widens; reach: how far it is seen. sun: towards the light, on
// screen. Returns colour (lit) and how much it covers.
vec4 smokePlume(vec2 p, float opens, float reach, float lean, float risen, float own, vec2 sun, vec3 sunlight, vec3 sky, float dense)
{
    float y = max(p.y, 0.0);
    float wide = 1.0 + opens * y;
    vec2 c = vec2((p.x - lean * pow(y, 1.45)) / wide, log(wide) / opens);
    if (abs(c.x) > 2.2 || p.y < 0.0)
        return vec4(0.0);
    vec2 here = smokeThick(c, risen, own, 6);
    float toward = smokeThick(c + sun * 0.3, risen, own, 3).y;
    float far = y / reach;
    // The same smoke over an ever wider plume.
    float thin = dense / pow(wide, 0.75) * (1.0 - smoothstep(0.35, 1.0, far)) * smoothstep(0.0, 2.2, p.y);
    float cover = 0.85 * (1.0 - exp(-here.x * thin));
    // Light wanders far through smoke, so its shadows are soft, and thin
    // wisps have none.
    float shade = exp(-(0.75 * toward + 0.45 * here.x) * min(thin, 2.2) * 0.62);
    vec3 light = sunlight * (0.2 + 0.72 * shade) + sky * (0.6 + 0.4 * shade);
    return vec4(light, cover);
}

// The light on smoke: skyDiffuse.rgb from the sun, specularColor from
// everywhere, sunSpecularColor the way to the sun in view space.
vec3 smokeTint()
{
    vec3 average = textureTint();
    average = mix(average, average / max(max(average.r, max(average.g, average.b)), 0.05), 0.55);
    return average * mix(vec3(1.0), color.rgb, 0.6);
}

// A level cut through a plume, for looking down into it: many lie over one
// another. p: from the middle of the plume there, in half widths of its own;
// y: how high, 0 to 1; wide: its half width over that of the mouth; heads: the
// height of the whole in half widths of the mouth.
vec4 smokeSlice(vec2 p, float y, float wide, float heads, float cuts, float begun, float risen, float own, vec3 sun, vec3 sunlight, vec3 sky, float dense)
{
    float far2 = dot(p, p);
    if (far2 > 2.56 || y > 0.98)
        return vec4(0.0);
    // Higher cuts show what rose through the lower ones before.
    float z = log(wide) / 0.23 * 1.1 - risen;
    vec3 q = vec3(p * 1.15 + own, z);
    vec3 roll = vec3(rollNoise(q * 1.3), rollNoise(q * 1.3 + 7.3), rollNoise(q * 1.3 + 15.1));
    vec3 at = q * 1.7 + roll * 2.0;
    float broad = rollNoise(at);
    vec2 u = p + roll.xy * 0.8;
    float body = exp(-dot(u, u) * 1.7);
    // Nothing here, whatever the smaller rolls add.
    if (body * (1.0 + 2.8 * (broad + 0.4)) + 0.3 * (broad + 0.4) < 0.2)
        return vec4(0.0);
    float n = broad + 0.55 * rollNoise(at * 2.1 + roll.yzx * 1.5 + 3.0) + 0.3 * rollNoise(at * 4.7 + 9.0);
    // To nothing before the rim of its square.
    float mass = body * (1.0 + 2.8 * n) - 0.2 + 0.3 * n - 0.5 * smoothstep(1.6, 2.5, far2);
    if (mass <= 0.0)
        return vec4(0.0);
    mass = mass * mass / (mass + 0.16);
    float thin = dense / pow(wide, 0.75) * (1.0 - smoothstep(0.35, 1.0, y)) * begun;
    // As thick as the way to the next cut, against the width of the plume.
    float cover = 0.8 * (1.0 - exp(-mass * thin * min(2.6 * heads / (cuts * wide), 1.1)));
    // Billows bulge towards the viewer: their crests catch the light.
    vec3 bulge = q + sun * 0.35;
    float toward = rollNoise(bulge * 1.7 + roll * 1.6);
    float lit = clamp(0.62 + 1.1 * (broad - toward) + 0.35 * dot(p, sun.xy), 0.15, 1.0);
    return vec4(sunlight * (0.2 + 0.72 * lit) + sky * (0.65 + 0.35 * lit), cover);
}

// One whole plume (RenderAssets::importFire). sunDiffuseColor: how far its
// pattern has risen, a number of its own, how far the wind takes its top;
// maskUV: how dense it is, its height; -uv2.y half the width of its quad, all in half widths
// of its mouth.
vec4 plumeSmoke()
{
    float tall = maskUV.y;
    bool cut = sunDiffuseColor.z >= 1.0;
    // A puff that a torch on the move left behind: it is seen by its age, or
    // the bearer would be gone before his smoke shows.
    bool trail = sunDiffuseColor.z >= 3.0;
    float y = sunDiffuseColor.z - (trail ? 3.0 : 1.0);
    float begun = trail ? smoothstep(0.02, 0.12, y) : smoothstep(0.0, 1.5, y * tall);
    vec2 p = cut ? vec2(0.0, y * tall) : vec2((uv.x * 2.0 - 1.0) * -uv2.y, uv.y * tall);
    // The sun as the level cut lies.
    vec3 dx = dFdx(viewPosition), dy = dFdy(viewPosition);
    vec2 ux = dFdx(uv), uy = dFdy(uv);
    vec3 sun = skyDiffuse.rgb * mix(0.45, 1.0, smoothstep(0.1, 0.8, dot(skyDiffuse.rgb, vec3(0.3333))));
    vec4 smoke;
    if (cut)
    {
        float turned = ux.x * uy.y - uy.x * ux.y < 0.0 ? -1.0 : 1.0;
        vec3 across = normalize((dx * uy.y - dy * ux.y) * turned + 1e-9), along = normalize((dy * ux.x - dx * uy.x) * turned + 1e-9);
        vec3 way = vec3(dot(across, sunSpecularColor), dot(along, sunSpecularColor), 0.0);
        way.z = sqrt(max(1.0 - dot(way.xy, way.xy), 0.0));
        smoke = smokeSlice((uv * 2.0 - 1.0) * 1.6, y, uv2.y / -1.6, tall, 9.0, begun, sunDiffuseColor.x, sunDiffuseColor.y, way, sun, specularColor, abs(maskUV.x));
    }
    else
        smoke = smokePlume(p, 0.23, tall, 0.0, sunDiffuseColor.x, sunDiffuseColor.y,
        sunSpecularColor.xy, sun, specularColor, abs(maskUV.x));
    // Over a fire (maskUV.x < 0) it starts out aglow, unsteadily, from below.
    vec3 glow = vec3(0.0);
    if (maskUV.x < 0.0)
    {
        float flicker = 0.85 + 0.45 * curlNoise(vec2(sunDiffuseColor.x * 1.7, sunDiffuseColor.y));
        float low = exp(-max(p.y - 1.4, 0.0) / 1.7);
        // Deep in the smoke the light is lost: redder the higher.
        glow = mix(vec3(0.4, 0.09, 0.02), vec3(1.0, 0.4, 0.11), low) * low * flicker;
        // Cuts lie over one another and over the fire itself.
        if (cut)
        {
            glow *= 0.4;
            if (!trail)
                smoke.a *= smoothstep(0.5, 4.0, p.y);
        }
    }
    // Thin smoke before the sun lights up.
    float through = pow(max(dot(normalize(viewPosition), sunSpecularColor), 0.0), 6.0);
    smoke.rgb += sun * through * (1.0 - smoke.a) * 0.8;
    return vec4(smoke.rgb * smokeTint() + glow, smoke.a * color.a);
}

// One puff of a chimney's smoke (RenderAssets::importPuffs). sunDiffuseColor: its
// place in a pattern that stands in the world, 1 from its middle to its rim;
// maskUV: how dense it is, below zero if it is steam; its age from 0 to 1.
vec4 puffSmoke()
{
    vec2 p = uv * 2.0 - 1.0;
    // Before any return: derivatives need every pixel.
    vec3 dx = dFdx(sunDiffuseColor), dy = dFdy(sunDiffuseColor);
    vec2 ux = dFdx(uv), uy = dFdy(uv);
    float r2 = dot(p, p);
    if (r2 >= 1.0)
        return vec4(0.0);
    float turned = ux.x * uy.y - uy.x * ux.y < 0.0 ? -1.0 : 1.0;
    vec3 across = normalize((dx * uy.y - dy * ux.y) * turned + 1e-12), upward = normalize((dy * ux.x - dx * uy.x) * turned + 1e-12);
    vec3 nearer = cross(across, upward);
    float bulge = sqrt(1.0 - r2), age = maskUV.y;
    // On the side of a ball that faces the viewer.
    vec3 q = (sunDiffuseColor + nearer * bulge * 0.5) * 1.45;
    vec3 roll = vec3(rollNoise(q), rollNoise(q + 7.3), rollNoise(q + 15.1));
    vec3 at = q * 1.6 + roll * 1.9;
    float broad = rollNoise(at);
    float n = broad + 0.5 * rollNoise(at * 2.1 + roll.yzx * 1.5 + 3.0) + 0.27 * rollNoise(at * 4.5 + 9.0);
    vec2 u = p + roll.xy * 0.6;
    float body = exp(-dot(u, u) * 2.0) * smoothstep(1.0, 0.45, r2);
    // It dissolves from its thin parts, ever softer, and fades as it does.
    bool steam = maskUV.x < 0.0;
    float gone = smoothstep(steam ? 0.12 : 0.25, steam ? 0.8 : 1.0, age);
    float mass = body * (1.0 + 3.2 * n) - 0.12 - 0.3 * gone * (0.8 - n);
    if (mass <= 0.0)
        return vec4(0.0);
    mass = mass * mass / (mass + mix(0.14, 0.5, gone));
    float cover = 0.85 * (1.0 - exp(-mass * abs(maskUV.x) * 2.2)) * (1.0 - smoothstep(steam ? 0.25 : 0.45, steam ? 0.85 : 1.0, age));
    // Lit as a ball with billows; what is left of it lets the light through.
    vec3 sunward = across * sunSpecularColor.x + upward * sunSpecularColor.y + nearer * sunSpecularColor.z;
    float side = 0.5 + 0.5 * dot(vec3(p, bulge), sunSpecularColor);
    float relief = broad - rollNoise(at + sunward * 0.5);
    float lit = mix(clamp(0.02 + 0.62 * side + 1.1 * relief, 0.05, 0.9), 0.75, 0.6 * gone);
    vec3 sun = skyDiffuse.rgb * mix(0.45, 1.0, smoothstep(0.1, 0.8, dot(skyDiffuse.rgb, vec3(0.3333))));
    vec3 light = sun * (0.2 + 0.76 * lit) + specularColor * (0.62 + 0.38 * lit);
    float through = pow(max(dot(normalize(viewPosition), sunSpecularColor), 0.0), 6.0);
    light += sun * through * (1.0 - cover) * 0.5;
    // Wood smoke is a little darker than steam, most where it is thick.
    return vec4(light * smokeTint() * (steam ? 1.0 : mix(0.74, 0.92, gone)), cover * color.a);
}

// All puffs of a plume cut through one cloud that rises with them, so that
// together they show its shape: sunDiffuseColor is the place in it, in sizes
// of a fresh puff. sunSpecularColor: towards the light, in view space.
// skyDiffuse.rgb: that light; specularColor: light from everywhere.
vec4 particleSmoke()
{
    if (uv2.y < -999.0)
        return puffSmoke();
    if (uv2.y < 0.0)
        return plumeSmoke();
    float age = maskUV.y;
    vec2 p = uv * 2.0 - 1.0;
    float body = 1.0 - dot(p, p);
    // Before any return: derivatives need every pixel.
    vec3 across = dFdx(sunDiffuseColor) / max(abs(dFdx(viewPosition.x)), 1e-4) * sign(dFdx(viewPosition.x));
    vec3 upward = dFdy(sunDiffuseColor) / max(abs(dFdy(viewPosition.y)), 1e-4) * sign(dFdy(viewPosition.y));
    float footprint = length(fwidth(sunDiffuseColor));
    if (body <= 0.0)
        return vec4(0.0);
    // Appears quickly, lingers, then tears apart.
    float life = smoothstep(0.0, 0.13, age) * (1.0 - smoothstep(0.55, 1.0, age));
    float strength = life * sqrt(clamp(color.a, 0.0, 1.0));
    if (strength <= 0.004)
        return vec4(0.0);
    vec3 at = sunDiffuseColor * 0.65;
    float time = skyMoon.x;
    float push = wispNoise(at * 0.6 + vec3(0.0, 0.0, 0.13 * time)) - 0.5;
    at += vec3(push, -push, 0.6 * push) * (1.2 + 1.4 * age);
    float broad = billow(at);
    // Nothing here, whatever the smaller billows add.
    float need = mix(0.75, 1.15, age) - body * 1.15;
    if (0.55 * broad + 0.45 <= need / 1.5)
        return vec4(0.0);
    float middle = footprint < 0.6 ? billow(at * 2.17 + 3.7) : 0.35;
    float fine = footprint < 0.12 ? billow(at * 4.6 + 1.3) : 0.35;
    float cloud = 0.55 * broad + 0.3 * middle + 0.15 * fine;
    float dense = cloud * 1.5 - need;
    float cover = smoothstep(0.0, 0.42, dense);
    if (cover <= 0.004)
        return vec4(0.0);
    // Darker where more cloud lies between here and the light.
    float puff = 0.35 * uv2.x / (1.25 + 1.5 * age);
    vec3 towards = (across * sunSpecularColor.x + upward * sunSpecularColor.y) * puff;
    float lit = clamp(0.55 + 1.1 * (broad - billow(at + towards)) + 0.5 * (middle - 0.35)
            + 0.35 * dot(p, sunSpecularColor.xy), 0.0, 1.0);
    float crease = mix(0.45, 1.0, smoothstep(0.05, 0.6, cloud));
    vec3 average = textureTint();
    average = mix(average, average / max(max(average.r, max(average.g, average.b)), 0.05), 0.55);
    // By the dim light of the night it must not seem to shine by itself.
    vec3 sun = skyDiffuse.rgb * mix(0.45, 1.3, smoothstep(0.1, 0.8, dot(skyDiffuse.rgb, vec3(0.3333))));
    vec3 light = specularColor * crease + sun * lit * lit;
    // Thin edges in front of the sun light up.
    float through = pow(max(dot(normalize(viewPosition), sunSpecularColor), 0.0), 6.0);
    light += sun * through * (1.0 - cover) * 1.2;
    return vec4(average * mix(vec3(1.0), color.rgb, 0.6) * light, cover * strength * 0.8);
}

vec4 magicArt(vec2 st)
{
    return texture(diffuseMap, st);
}

// Spells. Each gives what the picture of a particle or a shell would have held
// at p (-1 to 1) or uv: colour and alpha; the game's own colours, fading and
// blending still apply. seed: the particle's own number; age: 0 to 1.
float magicRolls(vec3 p, int octaves)
{
    float sum = 0.0, part = 1.0;
    for (int i = 0; i < octaves; ++i)
    {
        sum += part * rollNoise(p);
        p = p.yzx * 2.03 + 5.7;
        part *= 0.52;
    }
    return sum;
}

vec3 magicHot(vec3 hue, float heat)
{
    // Its own deep colour, full colour, then white hot.
    vec3 deep = hue * hue * hue, full = hue;
    vec3 light = mix(deep * 0.6, full, smoothstep(0.1, 0.55, heat));
    return mix(light, vec3(1.0) * 0.25 + 0.75 * sqrt(hue), smoothstep(0.55, 1.1, heat)) * heat * 1.5;
}

// A mote of light with sparks flung off it.
vec4 magicMote(vec2 p, float time, float seed, float age, vec3 hue)
{
    float r = length(p);
    if (r >= 1.0)
        return vec4(0.0);
    float edge = 1.0 - r * r;
    edge *= edge;
    float beat = 0.82 + 0.22 * sin(time * (9.0 + 5.0 * seed) + seed * 40.0) * sin(time * 5.3 + seed * 17.0);
    // Light scattered about it, uneven and turning slowly.
    float turn = atan(p.y, p.x);
    float haze = 0.75 + 0.7 * rollNoise(vec3(cos(turn) * 1.6 + seed * 9.0, sin(turn) * 1.6, time * 0.9 + r * 2.0 + seed * 31.0));
    float power = (0.016 / (r * r + 0.0095) + 0.62 * exp(-r * 3.0) * haze) * beat;
    for (int i = 0; i < 5; ++i)
    {
        float own = fract(seed * 7.31 + float(i) * 0.618);
        float life = fract(time * (0.75 + 0.6 * own) + own * 3.7);
        float way = 6.2832 * fract(own * 5.17 + floor(time * (0.75 + 0.6 * own) + own * 3.7) * 0.379);
        vec2 dir = vec2(cos(way), sin(way));
        vec2 at = dir * (0.1 + 0.75 * sqrt(life)) + vec2(0.0, 0.08 * life);
        vec2 d = p - at;
        // Drawn out along its flight.
        float along = dot(d, dir), off = dot(d, vec2(-dir.y, dir.x));
        power += (1.0 - life) * 0.0024 / (off * off * 5.0 + along * along * 0.45 + 0.0011) * smoothstep(0.0, 0.15, life);
    }
    return vec4(magicHot(hue, power * edge), clamp(power * edge * 1.6, 0.0, 1.0));
}

// A ball of flame, white in its heart, curling and cooling outwards.
vec4 magicFire(vec2 p, float time, float seed, float age, vec3 hue)
{
    float r2 = dot(p, p);
    if (r2 >= 1.0)
        return vec4(0.0);
    vec3 q = vec3(p, sqrt(1.0 - r2)) * 1.5 + vec3(seed * 19.0, -time * 1.5, seed * 7.0 + time * 0.5);
    vec3 curl = vec3(rollNoise(q * 1.3 + 3.0), rollNoise(q * 1.3 + 13.0), rollNoise(q * 1.3 + 23.0));
    q += curl * 1.7;
    float n = magicRolls(q * 1.6, 5);
    float sheet = 1.0 - smoothstep(0.0, 0.35, abs(rollNoise(q * 2.1 + 9.0)));
    float body = 1.0 - sqrt(r2);
    float field = body * 1.35 + n * 1.25 - 0.22 - 0.5 * age;
    if (field <= 0.0)
        return vec4(0.0);
    float heat = field * (0.45 + 0.65 * sheet) * (1.15 - 0.6 * age) + 0.5 * body * body * (1.0 - age);
    float cover = smoothstep(0.0, 0.3, field);
    // Its veins stand out of a deeper body.
    vec3 light = magicHot(hue, heat * 0.62) * vec3(1.0, 0.86, 0.72);
    return vec4(light, cover);
}

// Coloured vapour that curls about and glows from inside.
vec4 magicVapour(vec2 p, float time, float seed, float age, vec3 hue)
{
    float r2 = dot(p, p);
    if (r2 >= 1.0)
        return vec4(0.0);
    float turn = (0.5 + 0.5 * seed) * time * 0.5 + 0.8 * (1.0 - r2) + seed * 6.28;
    vec2 s = mat2(cos(turn), sin(turn), -sin(turn), cos(turn)) * p;
    vec3 q = vec3(s * 1.35 + seed * 17.0, time * 0.35 + seed * 5.0);
    vec3 curl = vec3(rollNoise(q * 1.2 + 3.0), rollNoise(q * 1.2 + 13.0), rollNoise(q * 1.2 + 23.0));
    curl += 0.5 * vec3(rollNoise(q * 2.7 + 2.0), rollNoise(q * 2.7 + 12.0), rollNoise(q * 2.7 + 22.0));
    float n = magicRolls(q * 1.4 + curl * 1.9, 5);
    float body = 1.0 - r2;
    float mass = body * (0.7 + 2.1 * n) - 0.05 + 0.2 * n;
    if (mass <= 0.0)
        return vec4(0.0);
    mass = mass * mass / (mass + 0.12);
    float thread = exp(-abs(rollNoise(q * 1.9 + curl * 2.2 + 31.0)) / 0.05);
    float light = mass * (0.85 + 0.9 * thread);
    return vec4(magicHot(hue, light * 0.95), clamp(mass * 1.3, 0.0, 0.9));
}

// One puff of a stream of vapour that glows from inside (RenderAssets::importFume):
// a bright thread at the vent that opens into thin curling veils. sunDiffuseColor:
// its place in the pattern that streams with it. Light and how much it covers.
vec4 magicFume(vec2 p, float age, vec3 hue)
{
    vec3 dx = dFdx(sunDiffuseColor), dy = dFdy(sunDiffuseColor);
    vec2 ux = dFdx(uv), uy = dFdy(uv);
    float r2 = dot(p, p);
    if (r2 >= 1.0)
        return vec4(0.0);
    float turned = ux.x * uy.y - uy.x * ux.y < 0.0 ? -1.0 : 1.0;
    vec3 nearer = cross(normalize((dx * uy.y - dy * ux.y) * turned + 1e-12), normalize((dy * ux.x - dx * uy.x) * turned + 1e-12));
    vec3 q = (sunDiffuseColor + nearer * sqrt(1.0 - r2) * 0.5) * 1.25;
    vec3 roll = vec3(rollNoise(q), rollNoise(q + 7.3), rollNoise(q + 15.1));
    vec3 at = q * 1.5 + roll * 2.1;
    float n = rollNoise(at) + 0.5 * rollNoise(at * 2.1 + roll.yzx * 1.5 + 3.0) + 0.27 * rollNoise(at * 4.5 + 9.0);
    vec2 u = p + roll.xy * 0.5;
    float body = exp(-dot(u, u) * mix(3.2, 2.0, age)) * smoothstep(1.0, 0.4, r2);
    float mass = body * (1.0 + 3.0 * n) - 0.08 - 0.32 * age * (0.8 - n);
    if (mass <= 0.0)
        return vec4(0.0);
    mass = mass * mass / (mass + 0.25);
    float vein = exp(-abs(rollNoise(at * 1.3 + 31.0)) / 0.06);
    float ends = (1.0 - smoothstep(0.35, 1.0, age));
    float cover = (1.0 - exp(-mass * mix(1.5, 0.75, age))) * ends;
    // It cools on its way: pale and bright at first, deep in colour later.
    float hot = exp(-age * 5.0);
    vec3 deep = hue * hue * mix(0.8, 0.45, age);
    vec3 light = mix(deep, mix(hue, vec3(1.0), 0.35), clamp(0.55 * hot + 0.45 * vein * mass, 0.0, 1.0));
    return vec4(light * (0.5 + 0.5 * vein * (1.0 - 0.6 * age)) * (1.0 - 0.3 * hot), cover);
}

// One thin spark that crawls over a storm atronach's stones.
vec4 magicCrawl(vec2 p, float time, float seed, float age, vec3 hue)
{
    float jump = floor(time * 26.0) + seed * 91.0;
    float x = p.x * 2.2 + seed * 40.0;
    float bend = rollNoise(vec3(x, seed * 60.0, 0.5)) * 1.5 + rollNoise(vec3(x * 2.7, jump, 3.0)) * 0.7
        + rollNoise(vec3(x * 7.0, jump, 9.0)) * 0.3;
    // It runs from one end to the other.
    float head = -1.0 + 3.2 * age;
    float ends = smoothstep(1.0, 0.7, abs(p.x)) * smoothstep(head + 0.15, head - 0.1, p.x) * smoothstep(-1.0, -0.3, p.x - head + 1.6);
    float off = abs(p.y - bend * (1.0 - p.x * p.x));
    float fine = max(fwidth(p.y), 0.012);
    float power = ends * (exp(-off * off / (fine * fine * 2.5)) * 1.5 + 0.16 * exp(-off * 9.0)) * smoothstep(1.0, 0.7, abs(p.y));
    return vec4(magicHot(hue, power), clamp(power, 0.0, 1.0));
}

// Sparks that jump from a white core: a few times each second they find
// another way.
vec4 magicArc(vec2 p, float time, float seed, float age, vec3 hue)
{
    float r = length(p);
    if (r >= 1.0)
        return vec4(0.0);
    float power = 0.012 / (r * r + 0.01) + 0.1 * exp(-r * 5.0);
    for (int i = 0; i < 4; ++i)
    {
        float beat = time * (13.0 + 4.0 * float(i)) + seed * 57.0;
        float jump = floor(beat);
        float own = rollHash(vec2(jump + float(i) * 13.0, seed * 91.0 + float(i)));
        float way = 6.2832 * own;
        vec2 dir = vec2(cos(way), sin(way));
        float along = dot(p, dir), off = dot(p, vec2(-dir.y, dir.x));
        if (along <= 0.0)
            continue;
        float reach = 0.5 + 0.5 * fract(own * 7.7);
        off += (rollNoise(vec3(along * 5.0, jump, own * 9.0)) * 0.5 + rollNoise(vec3(along * 14.0, jump, own * 23.0)) * 0.2) * smoothstep(0.0, 0.25, along);
        float glow = 0.0035 / (abs(off) + 0.006) + 0.03 * exp(-abs(off) * 14.0);
        power += glow * smoothstep(reach, reach * 0.4, along) * (1.0 - fract(beat) * 0.75) * 1.7;
    }
    power *= (1.0 - r) * (1.0 - r) * 1.0 + 0.4 * (1.0 - r);
    return vec4(magicHot(hue, power * 1.25), clamp(power * 1.8, 0.0, 1.0));
}

// Freezing mist with ice glinting in it.
vec4 magicFrost(vec2 p, float time, float seed, float age, vec3 hue)
{
    float r = length(p);
    if (r >= 1.0)
        return vec4(0.0);
    vec4 mist = magicVapour(p, time * 1.3, seed, age, hue);
    float turn = seed * 6.28 + time * 0.35;
    vec2 q = mat2(cos(turn), sin(turn), -sin(turn), cos(turn)) * p;
    float glint = 0.0;
    for (int layer = 0; layer < 2; ++layer)
    {
        vec2 at = q * (4.5 + 3.5 * float(layer)) + seed * 31.0 + float(layer) * 7.0;
        vec2 cell = floor(at), in_ = fract(at) - 0.5;
        float own = rollHash(cell + seed * 13.0);
        in_ -= (vec2(rollHash(cell + 3.1), rollHash(cell + 8.7)) - 0.5) * 0.6;
        // Each flashes as it turns its face to the light.
        float flash = pow(max(sin(time * (2.0 + 4.0 * own) + own * 50.0), 0.0), 7.0);
        vec2 a = abs(mat2(0.866, 0.5, -0.5, 0.866) * in_), b = abs(in_), c = abs(mat2(0.866, -0.5, 0.5, 0.866) * in_);
        float ray = 0.0;
        ray += 0.0016 / (a.x * a.x * 14.0 + a.y * a.y * 0.35 + 0.0011);
        ray += 0.0016 / (b.x * b.x * 14.0 + b.y * b.y * 0.35 + 0.0011);
        ray += 0.0016 / (c.x * c.x * 14.0 + c.y * c.y * 0.35 + 0.0011);
        glint += ray * flash * step(0.35, own) * smoothstep(0.5, 0.2, max(b.x, b.y));
    }
    float body = (1.0 - r * r);
    float core = 0.01 / (r * r + 0.012);
    float power = (glint * 0.55 + core) * body;
    return vec4(mist.rgb * 0.9 + magicHot(hue, power), clamp(mist.a * 0.8 + power, 0.0, 1.0));
}

// A bolt along uv.y: a jagged, branching thread of white in its own glow.
vec4 magicBolt(vec2 st, float time, vec3 hue)
{
    float power = 0.0;
    for (int i = 0; i < 3; ++i)
    {
        float beat = time * (11.0 + 3.0 * float(i)), jump = floor(beat) + float(i) * 37.0;
        float path = rollNoise(vec3(st.y * 2.6, jump, 1.0)) * 0.55 + rollNoise(vec3(st.y * 8.0, jump, 5.0)) * 0.24 + rollNoise(vec3(st.y * 23.0, jump, 9.0)) * 0.09;
        float off = abs(st.x - 0.5 - path * (i == 0 ? 0.75 : 1.1));
        float thin = i == 0 ? 1.0 : 0.4 * step(0.35, rollHash(vec2(jump, floor(st.y * 2.0))));
        power += thin * (0.012 / (off + 0.008) + 0.18 * exp(-off * 9.0)) * (1.0 - 0.6 * fract(beat));
    }
    power *= smoothstep(0.5, 0.36, abs(st.x - 0.5));
    return vec4(magicHot(hue, power), clamp(power * 1.4, 0.0, 1.0));
}

// Shells and streams: the picture itself, but its pattern flows, frays and
// burns brighter along its veins. wild: jumps like lightning.
vec4 magicFlow(vec2 st, float time, bool wild)
{
    float beat = wild ? floor(time * 14.0) * 0.37 : time * 0.55;
    vec3 q = vec3(st * 3.0, beat);
    vec2 pull = vec2(rollNoise(q), rollNoise(q + 17.0)) * (wild ? 0.05 : 0.11);
    pull += vec2(rollNoise(q * 2.7 + 5.0), rollNoise(q * 2.7 + 29.0)) * (wild ? 0.035 : 0.045);
    vec4 one = magicArt(st + pull), two = magicArt(st - pull.yx * 0.8);
    vec4 art = mix(one, two, 0.4);
    float bright = max(art.r, max(art.g, art.b));
    float run = 0.5 + rollNoise(vec3(st * 2.2, time * (wild ? 5.0 : 0.9) + 7.0)) + 0.5 * rollNoise(vec3(st * 6.0 + pull * 9.0, time * 1.7));
    float vein = smoothstep(0.35, 0.9, bright);
    float power = 0.55 + 0.95 * clamp(run, 0.0, 1.3) + 0.7 * vein * clamp(run, 0.0, 1.0);
    vec3 light = art.rgb * power;
    light += vec3(0.6) * art.rgb * vein * smoothstep(0.7, 1.2, run);
    return vec4(light, clamp(art.a * (0.75 + 0.35 * run), 0.0, 1.0));
}

// Render::Draw::ParticleStyle from Mote on. skyMoon.y: 0 for particles, else
// a number of the mesh's own. The game's colours, fading and blending apply.
vec4 particleMagic()
{
    bool mesh = skyMoon.y > 0.0;
    float seed = mesh ? skyMoon.y : maskUV.x, age = mesh ? 0.3 : maskUV.y, time = skyMoon.x;
    vec4 tint = vec4(clamp(color.rgb, 0.0, 1.0), clamp(color.a, 0.0, 1.0));
    if (mapData.w >= 9u)
        return magicFlow(uv, time + seed * 20.0, mapData.w == 10u) * tint; // Added.
    vec3 hue = textureTint();
    float bright = max(hue.r, max(hue.g, hue.b));
    hue /= max(bright, 0.02);
    // Pale pictures were bright in the middle; their glow still has a colour.
    hue = pow(hue, vec3(1.6));
    // Faint ones stay faint.
    tint.a *= clamp(bright * 8.0, 0.25, 1.0);
    vec2 p = uv * 2.0 - 1.0;
    if (mapData.w == 5u && uv2.y < -1999.0)
    {
        vec4 fume = magicFume(p, age, hue) * vec4(vec3(1.0), clamp(color.a, 0.0, 1.0));
        return vec4(fume.rgb * fume.a, 0.7 * fume.a);
    }
    vec4 light = vec4(0.0);
    switch (int(mapData.w))
    {
        case 3: light = magicMote(p, time, seed, age, hue); break;
        case 4: light = magicFire(p, time + seed * 9.0, seed, age, hue); break;
        case 5:
        {
            // White ones are cold breath about a creature of ice: thin and
            // faint, as dozens lie over one another.
            float pale = smoothstep(0.45, 0.75, min(hue.r, min(hue.g, hue.b)));
            light = magicVapour(p, time, seed, age, mix(hue, vec3(0.24, 0.52, 0.9), pale));
            light *= mix(vec4(1.0), vec4(vec3(0.42), 0.3), pale);
            break;
        }
        case 6: light = !mesh && uv2.y < 0.0 ? magicCrawl(p, time, seed, age, hue) : magicArc(p, time, seed, age, hue); break;
        case 7: light = magicFrost(p, time, seed, age, hue); break;
        case 8: light = magicBolt(vec2(fract(uv.x), uv.y), time + seed * 9.0, hue); break;
    }
    // Over one another, not added up: many together would only turn white.
    light.rgb = min(light.rgb, 0.35 + hue);
    light *= tint;
    return vec4(light.rgb * light.a, 0.6 * light.a);
}
#endif
