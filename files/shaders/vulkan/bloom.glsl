#ifndef BLOOM_GLSL
#define BLOOM_GLSL
// [Shaders] vulkan bloom: light that spills over around flames, lightning and
// glow maps (VulkanFrameDriver::appendBloom). Only what emits light is drawn
// into a small image of its own, which is shrunk, spread and laid over the
// scene; the sky and lit surfaces never enter it.
// opacity: Render::Draw::Bloom. 1 a source, 2 shrink, 3 grow, 4 show, 5 hands.
// color: 3 and 4 strength.

// Solid sources have the scene's own depth; flames float (color.a over one).
bool opacitySolid()
{
    return color.a > 1.5;
}

// Where this is in the depth of the scene. Before an upscaler the view fills only
// the lower left of that: fog.features.y, two shares of 65535.
vec2 bloomPlace()
{
    vec2 place = screenPosition.xy / screenPosition.w * 0.5 + 0.5;
    if (fog.features.y != 0u)
        place *= unpackUnorm2x16(fog.features.y);
    // Render::SceneFeature::BloomWindow: the window's rows run downwards.
    if ((fog.features.x & 2048u) != 0u)
        place.y = 1.0 - place.y;
    return place;
}

// How much of a source shows past the world in front of it.
float bloomVisible()
{
    vec2 place = bloomPlace();
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    ivec2 texel = clamp(ivec2(place * vec2(size)), ivec2(0), size - 1);
    float raw = texelFetch(opaqueSceneDepth, texel, 0).r;
    float range = -viewPosition.z;
    // How far this surface is at the middle of that texel. One over the
    // distance runs evenly across the screen.
    float inverse = 1.0 / max(range, 1e-3), slope = fwidth(range);
    vec2 across = vec2(dFdx(place.x), dFdy(place.y));
    vec2 aside = ((vec2(texel) + 0.5) / vec2(size) - place) / mix(vec2(1.0), across, notEqual(across, vec2(0.0)));
    float there = 1.0 / max(inverse + dot(aside, vec2(dFdx(inverse), dFdy(inverse))), 0.5 * inverse);
    if ((uint(alphaPolicy.z) & 8u) != 0u ? raw <= 0.0 : raw >= 1.0)
        return 1.0;
    // A solid surface shines only where the scene shows it: the lit pane deep
    // in an arrow slit must not shine through the stone, nor the one behind
    // closed shutters through those, a hand's breadth before it.
    if (opacitySolid())
    {
        float close = 0.25 + 0.0002 * range + 0.15 * slope;
        return 1.0 - smoothstep(close, 1.6 * close, there - softSceneDistance(raw));
    }
    float slack = 3.0 + 0.004 * range;
    return 1.0 - smoothstep(slack, 2.0 * slack, range - softSceneDistance(raw));
}

vec4 bloomSource()
{
    if (mapData.w == 2u) // Not for the bloom: Render::UpscaleFrame::mSmoke.
    {
        float hidden = particleSmoke().a;
        return vec4(-viewPosition.z * hidden, 0.0, 0.0, hidden);
    }
    float visible = bloomVisible();
    if (mapData.w == 1u)
    {
        // Many lie over one another: only a part of each.
        vec4 flame = particleFlame() * visible;
        return vec4(flame.rgb * (uv2.y < 0.0 && (sunDiffuseColor.z < 0.5 || sunDiffuseColor.z > 2.5) ? 0.13 : 0.35), flame.a);
    }
    if (mapData.w == 11u)
    {
        vec2 place = bloomPlace();
        ivec2 size = textureSize(opaqueSceneDepth, 0);
        vec4 spell = spellVolume(texelFetch(opaqueSceneDepth, clamp(ivec2(place * vec2(size)), ivec2(0), size - 1), 0).r, 14.0);
        return vec4(spell.rgb * (uint(skyMoon.w) >> 3u == 3u ? 0.0 : uint(skyMoon.w) >> 3u == 8u ? 0.15 : 0.45), spell.a); // Poison is dirt.
    }
    if (mapData.w == 12u && skyMoon.w > 15.5)
    {
        // Worked into a surface: the light it gives off, and nothing else of it.
        WareyaSurface s;
        s.metallicity = 0.0;
        s.roughness = 1.0;
        vec3 albedo = vec3(0.0), film, normal = normalize(viewNormal);
        vec3 light = enchantSurface(enchantPlace(sunDiffuseColor, uv), uv, s, albedo, normal, film);
        return vec4(min(light * 2.2, vec3(2.0)) * visible, 0.0); // Thin lines: little of the image.
    }
    if (mapData.w == 12u)
        return vec4(enchantShimmer().rgb * visible * (skyMoon.w > 14.5 ? 0.0 : 0.5), 0.0);
    if (mapData.w >= 3u)
    {
        vec4 magic = particleMagic();
        if (mapData.w >= 9u)
            return vec4(min(magic.rgb, vec3(1.5)) * magic.a * visible * 0.4, 1.0);
        return vec4(magic.rgb * 0.45, magic.a) * visible;
    }
    vec4 texel = texture(diffuseMap, uv);
    if (legacyMapPresent(0u))
        texel *= sampleLegacyMap(0u);
    if (legacyMapPresent(1u))
        texel.rgb *= sampleLegacyMap(1u).rgb * 2.0;
    float alpha = clamp(texel.a * color.a, 0.0, 1.0);
    vec3 light = legacyMapPresent(3u) ? sampleLegacyMap(3u).rgb * step(0.1, alpha) : texel.rgb * color.rgb * alpha;
    // Faint glow maps only keep something from going black, such as eyes: no lamps, and no light around them.
    if (legacyMapPresent(3u))
        light *= smoothstep(0.08, 0.3, max(light.r, max(light.g, light.b)));
    if (max(light.r, max(light.g, light.b)) <= 0.004)
        return vec4(0.0);
    float range = length(viewPosition);
    if (fog.range.y > fog.range.x && fog.range.y > 0.0)
    {
        float haze = clamp((1.0 / gl_FragCoord.w - fog.range.x) / (fog.range.y - fog.range.x), 0.0, 1.0);
        if (physicalSkyView())
            haze = max(vaioFogAmount(normalize(physicalSkyWorldDirection(viewPosition)), range, fog.range.y, false),
                smoothstep(0.8 * fog.range.y, fog.range.y, range));
        light *= 1.0 - haze;
    }
    return vec4(light * visible, 1.0);
}

// Thirteen taps, weighted so that small bright spots do not flicker as they
// move (after Jimenez, "Next Generation Post Processing in Call of Duty").
vec3 bloomShrink()
{
    vec2 texel = 1.0 / vec2(textureSize(diffuseMap, 0));
    vec3 sum = 0.125 * textureLod(diffuseMap, uv, 0.0).rgb;
    for (int y = -1; y <= 1; y += 2)
        for (int x = -1; x <= 1; x += 2)
        {
            vec2 way = vec2(x, y) * texel;
            sum += 0.125 * textureLod(diffuseMap, uv + way, 0.0).rgb;
            sum += 0.03125 * textureLod(diffuseMap, uv + 2.0 * way, 0.0).rgb;
        }
    sum += 0.0625 * (textureLod(diffuseMap, uv + vec2(2.0 * texel.x, 0.0), 0.0).rgb
        + textureLod(diffuseMap, uv - vec2(2.0 * texel.x, 0.0), 0.0).rgb
        + textureLod(diffuseMap, uv + vec2(0.0, 2.0 * texel.y), 0.0).rgb
        + textureLod(diffuseMap, uv - vec2(0.0, 2.0 * texel.y), 0.0).rgb);
    return sum;
}

vec3 bloomGrow()
{
    vec2 texel = 1.0 / vec2(textureSize(diffuseMap, 0));
    vec3 sum = vec3(0.0);
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
            sum += float((2 - abs(x)) * (2 - abs(y))) * textureLod(diffuseMap, uv + vec2(x, y) * texel, 0.0).rgb;
    return sum / 16.0;
}

// Black where hands and weapon hide the world, whose depth is not in theirs.
vec4 bloomHands()
{
    vec2 place = bloomPlace();
    ivec2 size = textureSize(opaqueSceneDepth, 0);
    ivec2 corner = ivec2(floor(place * vec2(size) - 0.5));
    bool reversed = (uint(alphaPolicy.z) & 8u) != 0u;
    float hidden = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        float raw = texelFetch(opaqueSceneDepth, clamp(corner + ivec2(i & 1, i >> 1), ivec2(0), size - 1), 0).r;
        hidden += (reversed ? raw > 0.0 : raw < 1.0) ? 0.25 : 0.0;
    }
    return vec4(0.0, 0.0, 0.0, hidden);
}

vec4 bloomFragment()
{
    int step_ = int(opacity + 0.5);
    if (step_ == 1)
        return bloomSource();
    if (step_ == 5)
        return bloomHands();
    if (step_ == 2)
        return vec4(bloomShrink(), 1.0);
    vec3 light = bloomGrow() * color.rgb;
    if (step_ == 4)
    {
        light = 1.0 - exp(-light);
        // Half a step of an 8-bit image either way: no bands.
        float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
        light = max(light + (fract(noise + vec3(0.0, 0.3333, 0.6667)) - 0.5) / 255.0 * step(0.001, light), vec3(0.0));
    }
    return vec4(light, 1.0);
}
#endif
