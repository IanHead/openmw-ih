#ifndef ENCHANT_SURFACE_GLSL
#define ENCHANT_SURFACE_GLSL
// Enchanted things: the enchantment is worked into what they are made of, so
// that the light of the scene falls on it. (enchant.glsl does without this
// lighting, laid over the thing.)
float enchantHash(vec3 q)
{
    q = fract(q * 0.1031);
    q += dot(q, q.zyx + 31.32);
    return fract((q.x + q.y) * q.z);
}
// Smooth, about 0.
float enchantNoise(vec3 p)
{
    vec3 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    vec4 low = vec4(enchantHash(i), enchantHash(i + vec3(1, 0, 0)), enchantHash(i + vec3(0, 1, 0)), enchantHash(i + vec3(1, 1, 0)));
    vec4 high = vec4(enchantHash(i + vec3(0, 0, 1)), enchantHash(i + vec3(1, 0, 1)), enchantHash(i + vec3(0, 1, 1)), enchantHash(i + vec3(1, 1, 1)));
    vec4 v = mix(low, high, f.z);
    return mix(mix(v.x, v.y, f.x), mix(v.z, v.w, f.x), f.y) - 0.5;
}

// How far p is from where the noise n is 0, so that lines are as wide where it
// changes slowly.
float enchantOff(float n, vec3 p)
{
    float pace = length(vec2(dFdx(n), dFdy(n))) / max(length(vec2(length(dFdx(p)), length(dFdy(p)))), 1e-6);
    return abs(n) / clamp(pace, 0.3, 3.0);
}

// Changes the surface; returns the light it gives off itself (linear).
// film: how much of it mirrors in the colours of a thin film.
vec3 enchantSurface(inout WareyaSurface s, inout vec3 albedo, inout vec3 normal, out vec3 film)
{
    film = vec3(0.0);
    InstanceData data = instances[pbrInstance];
    float time = softParams.x;
    int school = int(softParams.y + 0.5);
    bool skinned = school >= 16;
    school &= 15;
    // On the thing: in its own space, or in that of its texture if it bends.
    mat3 turn = mat3(data.viewFromModel);
    vec3 p = skinned ? vec3(pbrSurfaceUV * 7.0, 0.0)
                     : transpose(turn) * (viewPosition - data.viewFromModel[3].xyz) / max(dot(turn[0], turn[0]), 1e-6) * 0.14;
    vec3 dx = dFdx(viewPosition), dy = dFdy(viewPosition);
    float fine = 1.0 - smoothstep(0.12, 0.5, length(fwidth(p)));
    if (fine <= 0.0)
        return vec3(0.0);
    // What the texture has there, against what is around it: patterns keep to
    // its grooves.
    vec3 grey = vec3(0.3, 0.59, 0.11);
    float around = dot(textureLod(diffuseMap, pbrSurfaceUV, 5.0).rgb, grey), here = dot(textureLod(diffuseMap, pbrSurfaceUV, 1.0).rgb, grey);
    float groove = clamp((around - here) / (around + 0.05), -1.0, 1.0);
    vec3 curl = vec3(enchantNoise(p * 0.9 + 3.0), enchantNoise(p * 0.9 + 13.0), enchantNoise(p * 0.9 + 23.0));
    vec3 light = vec3(0.0);
    float height = 0.0;
    if (school == 0)
    {
        // Burnt cracks, and heat that runs through the depth of them.
        float n = enchantNoise(p * 1.25 + curl * 1.6) + 0.35 * enchantNoise(p * 3.4 + curl) + 0.1 * groove;
        float where = smoothstep(-0.3, 0.02, enchantNoise(p * 0.45 + 7.0) + 0.15 * groove);
        float off = enchantOff(n, p);
        float char_ = exp(-off / 0.1) * where, crack = smoothstep(0.05, 0.012, off) * where;
        float heat = smoothstep(-0.2, 0.28, enchantNoise(p * 0.55 - vec3(time * 0.12, time * 0.07, time * 0.3)) + 0.05 * sin(time * 2.7 + p.y * 2.0));
        heat = 0.12 + 0.88 * heat;
        albedo *= mix(vec3(1.0), vec3(0.09, 0.07, 0.06), char_ * 0.92);
        s.roughness = mix(s.roughness, 0.85, char_);
        s.metallicity *= 1.0 - char_;
        height = -crack * 0.5 - char_ * 0.25;
        light = mix(vec3(0.55, 0.035, 0.004), vec3(1.5, 0.42, 0.06), crack * heat) * crack * heat * 1.5;
        light += vec3(0.3, 0.022, 0.002) * char_ * char_ * heat * heat * 0.35;
    }
    else if (school == 1)
    {
        // Rime out of the grooves; its needles stand every way and glint.
        float grow = enchantNoise(p * 0.8 + curl * 0.8 + time * 0.02) + 0.45 * groove + 0.25 * enchantNoise(p * 4.5);
        float rime = smoothstep(-0.05, 0.28, grow);
        float needles = abs(enchantNoise(vec3(p.xy * 9.0 + curl.xy * 5.0, p.z * 9.0))) * 2.0;
        rime *= 0.55 + 0.45 * smoothstep(0.1, 0.5, needles);
        albedo = mix(albedo, vec3(0.62, 0.75, 0.86), rime * 0.72);
        s.roughness = mix(s.roughness, 0.42, rime);
        s.metallicity *= 1.0 - 0.8 * rime;
        height = rime * 0.3 + needles * rime * 0.25;
        vec3 cell = floor(p * 16.0);
        vec3 lean = vec3(enchantHash(cell), enchantHash(cell + 7.0), enchantHash(cell + 19.0)) - 0.5;
        if (enchantHash(cell + 31.0) > 0.7)
        {
            normal = normalize(normal + lean * 0.9 * rime * fine);
            s.roughness = mix(s.roughness, 0.12, rime * fine);
        }
        light = vec3(0.012, 0.024, 0.036) * rime;
    }
    else if (school == 2)
    {
        // Etched where lightning went through it; now and then it does again.
        float n = enchantNoise(p * 1.1 + curl * 1.3) + 0.4 * enchantNoise(p * 2.9 + 5.0) + 0.18 * enchantNoise(p * 7.0);
        float where = smoothstep(-0.15, 0.15, enchantNoise(p * 0.5 + 3.0));
        float off = enchantOff(n, p);
        float etch = smoothstep(0.045, 0.015, off) * where, singe = exp(-off / 0.08) * where;
        albedo *= 1.0 - 0.6 * singe;
        s.roughness = mix(s.roughness, 0.3, etch);
        height = -etch * 0.35;
        float run = fract(time * 0.55 + enchantNoise(p * 0.35) * 2.2 + p.y * 0.05);
        float beat = 0.6 + 0.4 * step(0.4, enchantHash(vec3(floor(time * 17.0), 3.0, 1.0)));
        float now = exp(-run * 13.0) * beat * step(0.35, enchantHash(vec3(floor(time * 0.55 + 0.2), 9.0, 4.0)));
        light = vec3(0.32, 0.5, 1.5) * etch * (0.03 + 1.7 * now) + vec3(0.05, 0.07, 0.3) * singe * now * 0.5;
    }
    else if (school == 3)
    {
        // Eaten into, and wet with what did it.
        float ooze = enchantNoise(p * 1.0 + curl * 1.5 - vec3(0.0, 0.0, time * 0.035)) + 0.3 * groove + 0.2 * enchantNoise(p * 3.3);
        float slime = smoothstep(0.04, 0.14, ooze), edge = exp(-abs(ooze - 0.05) / 0.04);
        float pits = smoothstep(0.08, 0.26, enchantNoise(p * 7.0 + 3.0)), lump = enchantNoise(p * 2.4 - vec3(0.0, 0.0, time * 0.05));
        // Rot about it, muck in it.
        albedo = mix(albedo, albedo * vec3(0.42, 0.36, 0.2), edge * 0.85) * (1.0 - 0.7 * pits * edge);
        vec3 muck = mix(vec3(0.012, 0.009, 0.003), vec3(0.05, 0.062, 0.01), smoothstep(-0.2, 0.3, lump + 0.3 * enchantNoise(p * 9.0)));
        albedo = mix(albedo, muck, slime * 0.93);
        s.roughness = mix(mix(s.roughness, 0.9, edge), 0.2, slime);
        s.metallicity *= 1.0 - max(slime, edge * 0.8);
        height = slime * 0.4 + slime * 0.35 * lump - pits * edge * 0.35;
        light = vec3(0.002, 0.003, 0.0004) * slime;
    }
    else if (school == 4)
    {
        // Gold let into it, along which a light goes.
        float n = enchantNoise(p * 1.0 + curl * 2.0);
        float line = smoothstep(0.05, 0.022, enchantOff(n, p)) + 0.8 * smoothstep(0.028, 0.012, enchantOff(n - 0.1, p));
        line = min(line, 1.0) * smoothstep(-0.2, 0.05, enchantNoise(p * 0.5 + 5.0));
        albedo = mix(albedo, vec3(1.0, 0.66, 0.24), line * 0.9);
        s.roughness = mix(s.roughness, 0.24, line);
        s.metallicity = mix(s.metallicity, 1.0, line);
        height = -line * 0.15;
        float pass_ = pow(0.5 + 0.5 * sin(dot(p, vec3(0.4, 0.5, 0.45)) - time * 0.9 + curl.x), 10.0);
        light = vec3(1.0, 0.55, 0.16) * line * (0.03 + 0.55 * pass_);
    }
    else if (school == 7)
    {
        // Its own sheen, thinned to a film.
        float facing = abs(dot(normal, pbrUnit(-viewPosition)));
        float thick = facing * 1.4 + curl.x * 1.3 + 0.35 * groove + time * 0.03;
        vec3 sheen = 0.5 + 0.5 * cos(6.2831853 * (thick + vec3(0.0, 0.33, 0.67)));
        float much = 0.35 + 0.5 * smoothstep(-0.2, 0.25, enchantNoise(p * 0.7 + time * 0.03));
        sheen = mix(vec3(dot(sheen, vec3(0.333))), sheen, 0.55);
        film = sheen * 0.16 * much;
        s.roughness = mix(s.roughness, min(s.roughness, 0.35), much * 0.7);
        albedo = mix(albedo, albedo * (0.55 + 0.9 * sheen), much * 0.6);
        light = sheen * sheen * vec3(0.004, 0.012, 0.008) * much;
    }
    else if (school == 8)
    {
        // Veins under its skin, that beat.
        float n = enchantNoise(p * 1.15 + curl * 1.5) + 0.12 * groove;
        float where = smoothstep(-0.2, 0.1, enchantNoise(p * 0.5 + 11.0));
        float vein = smoothstep(0.085, 0.0, enchantOff(n, p)) * where;
        float phase = fract(time * 0.7 - dot(p, vec3(0.06)));
        float throb = exp(-phase * 6.0) + 0.6 * exp(-abs(phase - 0.24) * 16.0);
        albedo = mix(albedo, vec3(0.1, 0.006, 0.009), min(vein * 1.6, 0.95));
        s.roughness = mix(s.roughness, 0.28, vein);
        s.metallicity *= 1.0 - vein;
        height = vein * (0.2 + 0.1 * throb);
        light = vec3(0.42, 0.008, 0.012) * vein * vein * (0.05 + 0.5 * throb);
    }
    else
    {
        // Folded like old steel, and something flows between the folds.
        float n = enchantNoise(p * 0.75 + curl * 1.7) * 7.0 + 0.6 * groove;
        float fold = abs(fract(n) - 0.5) * 2.0, line = smoothstep(0.2, 0.05, fold / max(1.0, fwidth(n) * 3.0));
        albedo *= mix(0.8, 1.12, smoothstep(0.2, 0.9, fold));
        s.roughness *= mix(0.75, 1.1, fold);
        height = -line * 0.18;
        float flow = smoothstep(0.05, 0.35, enchantNoise(p * 0.6 - vec3(time * 0.1, 0.0, time * 0.16)));
        uint packed = uint(softParams.z);
        vec3 hue = vec3(packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u) / 255.0;
        hue = mix(hue, vec3(0.75, 0.35, 1.0), 0.35);
        light = hue * hue * line * (0.025 + 0.4 * flow);
    }
    // Bent by its relief.
    height *= fine;
    vec3 r1 = cross(dy, normal), r2 = cross(normal, dx);
    float det = dot(dx, r1);
    vec3 slope = sign(det) * (dFdx(height) * r1 + dFdy(height) * r2);
    normal = pbrUnit(abs(det) * normal - slope * 1.6);
    s.roughness = clamp(s.roughness, WPBR_ROUGHNESS_FLOOR, 1.0);
    return light * fine;
}
#endif
