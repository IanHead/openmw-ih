#ifndef ENCHANT_GLSL
#define ENCHANT_GLSL
// The shimmer of an enchanted thing, laid over it: what moves in it tells what
// the enchantment does. at: the place on it, in units of the game; facing: how
// squarely it is seen, 1 to 0 at its rim; school: SceneUtil::enchantmentLook.
vec3 enchantLight(vec3 at, float facing, float time, int school, vec3 hue)
{
    vec3 p = at * 0.125;
    // Too far off to show its pattern: only what it comes to.
    float fine = 1.0 - smoothstep(0.15, 0.6, length(fwidth(p)));
    float rim = pow(1.0 - facing, 2.5);
    vec3 curl = vec3(rollNoise(p * 0.9 + 3.0 + time * 0.05), rollNoise(p * 0.9 + 13.0 - time * 0.06), rollNoise(p * 0.9 + 23.0));
    float breath = 0.8 + 0.2 * sin(time * 1.1 + curl.x * 5.0);
    // The game's own colours are pale.
    hue = clamp(mix(vec3(dot(hue, vec3(0.333))), hue, 1.35), 0.0, 1.0);
    // Of a piece with the spells (SceneUtil::SpellVolume::lookOf).
    const vec3 spells[9] = vec3[9](vec3(1.0, 0.42, 0.12), vec3(0.45, 0.75, 1.0), vec3(0.42, 0.52, 1.0), vec3(0.6, 0.85, 0.12),
        vec3(1.0, 0.75, 0.35), vec3(1.0, 0.7, 0.3), vec3(0.75, 0.35, 1.0), vec3(0.3, 1.0, 0.65), vec3(0.9, 0.07, 0.1));
    hue = mix(hue, spells[clamp(school, 0, 8)], school == 8 || school == 2 ? 0.8 : school == 6 ? 0.25 : 0.6);
    vec3 deep = hue * hue, light;
    float body, mean = 0.12;
    if (school == 0)
    {
        // Embers under the skin: cracks that glow and die down as heat wanders.
        float crack = exp(-abs(rollNoise(p * 1.7 + curl * 1.5 - vec3(0.0, 0.0, time * 0.12))) / 0.035);
        float heat = smoothstep(-0.12, 0.3, rollNoise(p * 0.7 - vec3(time * 0.1, 0.0, time * 0.32)) + 0.12 * sin(time * 2.3 + p.x));
        body = crack * heat;
        light = mix(deep, vec3(1.0, 0.8, 0.45), smoothstep(0.45, 1.0, body)) * body * 1.1 + deep * heat * 0.12;
    }
    else if (school == 1)
    {
        // Rime that creeps over it, and crystals that catch the light in turn.
        float rime = smoothstep(0.0, 0.3, rollNoise(p * 1.1 + curl * 0.8 + time * 0.06));
        vec3 cell = floor(p * 7.0), in_ = fract(p * 7.0) - 0.5;
        float own = fract(sin(dot(cell, vec3(12.99, 78.23, 37.72))) * 43758.5);
        float glint = step(0.86, own) * exp(-dot(in_, in_) * 26.0) * pow(0.5 + 0.5 * sin(time * (0.9 + own) + own * 40.0 + facing * 9.0), 8.0);
        body = rime * 0.22;
        light = hue * body + vec3(0.8, 0.93, 1.0) * glint * 1.8;
    }
    else if (school == 2)
    {
        // Now and then a thread of lightning runs over it.
        float beat = floor(time * 11.0), when = floor(time * 2.6);
        float on = step(0.45, fract(sin(when * 12.7 + 3.0) * 4375.5)) * (1.0 - 0.7 * fract(time * 11.0));
        vec3 q = p * 0.8 + curl * 0.7 + vec3(when * 3.7, 0.0, beat * 0.13);
        float thread = exp(-abs(rollNoise(q) + 0.35 * rollNoise(q * 3.1 + beat) + 0.12 * rollNoise(q * 8.0)) / 0.012);
        float where = smoothstep(0.0, 0.2, rollNoise(p * 0.45 + when * 5.0));
        body = thread * on * where;
        light = mix(hue, vec3(1.0), 0.45) * body * 1.7 + deep * where * on * 0.12;
        mean = 0.05;
    }
    else if (school == 3)
    {
        // Something thick that oozes along it.
        float ooze = rollNoise(p * 1.0 + curl * 1.7 - vec3(0.0, 0.0, time * 0.1));
        body = smoothstep(0.0, 0.25, ooze) * 0.22 + exp(-abs(ooze - 0.05) / 0.025) * 0.4;
        light = mix(deep, hue, body) * body * 1.6;
    }
    else if (school == 4)
    {
        // A soft light that passes from one end to the other.
        float way = dot(p, vec3(0.5, 0.62, 0.6)) + curl.x * 0.6;
        float pass_ = pow(0.5 + 0.5 * sin(way * 0.7 - time * 1.1), 18.0);
        body = pass_ * (0.55 + 0.6 * rollNoise(p * 2.6 + curl)) + 0.05;
        light = mix(hue, vec3(1.0, 0.95, 0.8), 0.35 * pass_) * body * 0.6;
    }
    else if (school == 7)
    {
        // Colours that turn with the eye, as on oil.
        float turn = facing * 1.3 + curl.x * 0.9 + time * 0.09;
        vec3 sheen = 0.5 + 0.5 * cos(6.2831853 * (turn + vec3(0.0, 0.33, 0.67)));
        body = 0.2 * smoothstep(-0.25, 0.3, rollNoise(p * 0.8 + curl + time * 0.07));
        light = mix(hue, sheen, 0.6) * body * 0.7;
    }
    else if (school == 8)
    {
        // Veins that throb.
        float phase = fract(time * 0.75 - dot(p, vec3(0.05)));
        float throb = exp(-phase * 6.0) + 0.6 * exp(-abs(phase - 0.24) * 16.0);
        float vein = exp(-abs(rollNoise(p * 1.3 + curl * 1.3)) / 0.022);
        body = vein * (0.12 + 0.8 * throb);
        light = mix(deep, hue, throb) * body * 0.75;
    }
    else
    {
        // Wisps that drift about it (5 conjuration, 6 the rest).
        float wisp = exp(-abs(rollNoise(p * 0.8 + curl * 2.1 - vec3(0.0, 0.0, time * 0.14))) / 0.07);
        float veil = smoothstep(-0.1, 0.35, rollNoise(p * 0.6 + vec3(time * 0.12, 0.0, 0.0)));
        body = wisp * veil * 0.5;
        light = mix(deep, hue, wisp) * body;
    }
    light = mix(hue * mean, light, fine);
    return (light + mix(deep, hue, 0.4) * rim * 0.3 * breath) * 0.55;
}

// sunDiffuseColor: the place; skyMoon: the time, then the school; skyDiffuse:
// its hue, then less than 1 if the alpha of the thing's texture counts.
vec4 enchantShimmer()
{
    vec3 normal = normalize(viewNormal), away = normalize(viewPosition);
    float solid = skyDiffuse.a < 0.9 ? smoothstep(0.3, 0.6, texture(diffuseMap, uv).a) : 1.0;
    int school = int(skyMoon.w + 0.5);
    if (school == 15)
    {
        // The game's own: a picture mirrored in it.
        vec3 r = reflect(away, normal);
        float m = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0));
        return vec4(texture(blendMap, r.xy / max(m, 1e-4) + 0.5).rgb * skyDiffuse.rgb * solid, 0.0);
    }
    return vec4(enchantLight(sunDiffuseColor, abs(dot(normal, away)), skyMoon.x, school, skyDiffuse.rgb) * solid, 0.0);
}
#endif
