#ifndef SPELL_GLSL
#define SPELL_GLSL
// Whole spells as light in space (SpellVolume). Everything lies in a sphere of
// radius 1 about the middle of the effect, z up; bolts fly along +y with their
// head at the middle and a tail behind.
// school: 0 fire, 1 frost, 2 lightning, 3 poison, 4 restoration, 5 conjuration,
// 6 mysticism and alteration, 7 illusion, 8 what drains and absorbs.
// phase: 0 cast, 1 hit, 2 area, 3 bolt, 4 shield.
// age: seconds since it began; gone: 0 to 1, how much of it is over.
const float spellTurn = 6.2831853;

// Less detail from within: how many sizes of noise.
int spellFine = 5;

float spellHash(float n)
{
    // Without a sine: the loops below ask for hundreds of these.
    n = fract(n * 0.1031 + 0.117);
    n *= n + 33.33;
    return fract(n * (n + n));
}
vec3 spellWay(float n)
{
    float z = spellHash(n) * 2.0 - 1.0, a = spellHash(n + 17.3) * spellTurn;
    return vec3(sqrt(1.0 - z * z) * vec2(cos(a), sin(a)), z);
}
float spellRolls(vec3 p, int octaves)
{
    float sum = 0.0, part = 1.0;
    for (int i = 0; i < octaves; ++i)
    {
        sum += part * rollNoise(p);
        p = p.yzx * 2.07 + 3.1;
        part *= 0.5;
    }
    return sum;
}
// Light of a point or a thin line passing at a distance.
float spellNear(vec3 eye, vec3 dir, vec3 at, float size, float limit)
{
    float t = clamp(dot(at - eye, dir), 0.0, limit);
    vec3 d = eye + dir * t - at;
    return size * size / (dot(d, d) + size * size * 0.35) * smoothstep(0.08, 0.5, t);
}
// x: how near the ray passes the segment, y: how far along it (0 to 1), z: at what range.
vec3 spellLine(vec3 eye, vec3 dir, vec3 a, vec3 b, float limit)
{
    vec3 u = b - a, w = eye - a;
    float uu = dot(u, u), ud = dot(u, dir), uw = dot(u, w), dw = dot(dir, w);
    float s = clamp((uw - ud * dw) / max(uu - ud * ud, 1e-5), 0.0, 1.0);
    float t = clamp(dot(a + u * s - eye, dir), 0.0, limit);
    vec3 d = eye + dir * t - (a + u * s);
    return vec3(length(d), s, t);
}

vec3 spellHeat(vec3 hue, float heat)
{
    // Deep, full, then nearly white.
    vec3 deep = hue * hue;
    return mix(deep * 0.55 * smoothstep(0.0, 0.3, heat), mix(hue, vec3(1.0), 0.75 * smoothstep(0.75, 1.5, heat)), smoothstep(0.15, 0.8, heat)) * heat;
}

// How thick (x) and how hot (y) the stuff of a spell is at p; z: its veins.
vec3 spellStuff(vec3 p, int school, int phase, float age, float gone, float time, float seed)
{
    float r = length(p);
    vec3 q;
    float shape;
    float speed = school == 0 ? 2.6 : school == 3 ? 0.7 : 1.2;
    if (phase == 1 || phase == 2)
    {
        // Bursts and slows as it spreads; rolls outwards.
        float front = 1.02 - 0.85 * exp(-age * (phase == 2 ? 4.5 : 6.0));
        q = p / front * (school == 0 ? 2.7 : school == 3 ? 2.3 : 1.7) * (phase == 2 ? 1.45 : 1.0) - normalize(p + 1e-4) * age * 0.25 + seed;
        q.z -= age * (school == 0 ? 1.3 : 0.2);
        float rel = r / front;
        if (school == 3)
        {
            // It sags, and hangs together badly.
            float sag = 0.35 * age;
            rel = length(vec3(p.xy, (p.z + sag) * (p.z + sag > 0.0 ? 1.35 : 0.95))) / front;
            rel += 0.75 * rollNoise(normalize(p + 1e-4) * 1.7 + seed * 3.0) + 0.12;
        }
        else if (school == 0 || school == 1)
            rel += (school == 0 ? 0.95 : 0.5) * rollNoise(normalize(p + 1e-4) * 1.9 + vec3(seed * 5.0, 0.0, -age * 0.6)) + 0.1;
        // Hollows out as it cools.
        shape = 1.0 - rel - 0.9 * smoothstep(0.15, 0.9, gone) * (1.0 - 0.8 * rel);
        // To nothing before the rim.
        shape += 0.12 - 1.9 * smoothstep(0.66, 0.98, r + (school == 0 ? 0.22 * rollNoise(p * 2.6 + seed) : 0.0));
    }
    else if (phase == 3)
    {
        // A head, and a tail that tears apart behind it.
        float back = max(-p.y, 0.0);
        vec2 off = p.xz;
        float wide = 0.2 + 0.05 * smoothstep(0.0, 0.3, back) - 0.12 * back;
        shape = p.y > 0.0 ? 1.0 - r / 0.2 : 1.0 - length(off) / max(wide, 0.02) - 0.55 * back;
        q = vec3(p.x * 5.0, p.y * 2.2 + time * 4.0, p.z * 5.0) + seed;
    }
    else
    {
        // Winds up about the caster.
        float high = p.z * 0.5 + 0.5, a = atan(p.y, p.x) + time * 2.4 + p.z * 2.6;
        float ring = length(p.xy) - (0.5 + 0.12 * sin(p.z * 3.0));
        float sweep = high - 1.5 * gone;
        shape = 0.75 - abs(ring) * 4.5 - smoothstep(0.0, 0.35, abs(sweep + 0.12)) * 1.1;
        q = vec3(cos(a) * 1.3, sin(a) * 1.3, p.z * 1.6 - time * 1.4) * 1.2 + seed;
    }
    if (shape < -0.75)
        return vec3(0.0);
    vec3 curl = vec3(rollNoise(q * 1.4 + 3.0), rollNoise(q * 1.4 + 13.0), rollNoise(q * 1.4 + 23.0));
    q += curl * (school == 3 ? 1.6 : 1.1);
    q.z -= time * speed * 0.35;
    float n = spellRolls(q * 1.9, min(school == 3 ? 5 : school == 0 ? 4 : 3, spellFine));
    float field = shape * 1.15 + n * (school == 0 ? 2.2 : school == 3 ? 2.0 : 1.5);
    float thick = smoothstep(0.05, school == 3 ? 0.5 : 0.45, field);
    if (school == 0 && phase != 3)
        thick *= smoothstep(-0.3, 0.0, n + 0.25 * shape); // Torn open in places.
    if (thick <= 0.0)
        return vec3(0.0);
    float vein = exp(-abs(rollNoise(q * 2.6 + 7.0)) / (school == 0 ? 0.1 : 0.07));
    float heat = clamp(field, 0.0, 1.4) * (0.55 + 0.5 * vein);
    return vec3(thick, heat, vein);
}

// Threads of light; school 2 and what else crackles. Returns their power.
float spellArcs(vec3 eye, vec3 dir, float limit, int phase, float age, float time, float seed)
{
    float power = 0.0;
    int arcs = phase == 2 ? 14 : phase == 3 ? 6 : 9;
    for (int i = 0; i < arcs; ++i)
    {
        // Each jumps at its own beat and dims until the next.
        float beat = time * (11.0 + 5.0 * spellHash(float(i) + seed)) + seed * 31.0, jump = floor(beat);
        float own = jump * 7.0 + float(i) * 131.0 + seed;
        float bright = (1.0 - 0.7 * fract(beat)) * step(0.2, spellHash(own + 3.0));
        if (bright <= 0.0)
            continue;
        vec3 a, b;
        if (phase == 2)
        {
            vec3 way = spellWay(own);
            way.z = abs(way.z) * 0.8 - 0.1;
            a = vec3(0.0);
            b = normalize(way) * (0.75 + 0.25 * spellHash(own + 5.0)) * (1.0 - 0.7 * exp(-age * 14.0));
        }
        else if (phase == 3)
        {
            a = vec3(0.0, 0.04, 0.0);
            b = i < 2 ? vec3(0.1, -0.95, 0.1) * vec3(spellHash(own) - 0.5, 1.0, spellHash(own + 1.0) - 0.5) : spellWay(own) * 0.3 - vec3(0.0, 0.1, 0.0);
        }
        else
        {
            // Over a body, from place to place.
            float high = spellHash(own) * 1.5 - 0.8, turn = spellHash(own + 2.0) * spellTurn;
            a = vec3(cos(turn) * 0.36, sin(turn) * 0.36, high);
            turn += 1.2 + spellHash(own + 4.0) * 2.0;
            b = vec3(cos(turn) * 0.4, sin(turn) * 0.4, high + spellHash(own + 6.0) * 1.0 - 0.5);
        }
        float size = length(b - a);
        // Far from all of it?
        if (spellLine(eye, dir, a, b, limit).x > size * 0.35 + 0.12)
            continue;
        int bends = phase == 2 ? 11 : 7;
        vec3 last = a;
        for (int j = 1; j <= bends; ++j)
        {
            float part = float(j) / float(bends);
            vec3 next = mix(a, b, part) + spellWay(own + float(j) * 3.7) * size * (phase == 2 ? 0.085 : 0.13) * (j == bends ? 0.0 : 1.0);
            vec3 line = spellLine(eye, dir, last, next, limit);
            // One that passes before the eyes would fill them.
            float clear = smoothstep(0.3, 0.85, line.z);
            float thin = (phase == 2 ? 0.0038 : 0.007) * (1.1 - 0.7 * part);
            power += clear * bright * (thin * thin * 1.6 / (line.x * line.x + thin * thin * 0.3) + (phase == 2 ? 0.0011 : 0.0028) / (line.x + 0.02)) * (1.0 - 0.5 * part);
            // A twig off some of the bends.
            if (j < bends && spellHash(own + float(j) * 9.1) > 0.55)
            {
                vec3 twig = next + (normalize(b - a) * 0.6 + spellWay(own + float(j) * 5.3)) * size * 0.2;
                float off = spellLine(eye, dir, next, twig, limit).x;
                power += clear * bright * 0.4 * thin * thin / (off * off + thin * thin * 0.4);
            }
            last = next;
        }
    }
    return power;
}

// Splinters of ice flung out of the middle. x: how much of one is here, y: its
// light.
vec2 spellIce(vec3 eye, vec3 dir, float limit, int phase, float age, float gone, float seed, float pixel)
{
    vec2 found = vec2(0.0);
    int count = phase == 2 ? (spellFine < 5 ? 15 : 26) : 14;
    float front = 1.0 - exp(-age * 7.0);
    for (int i = 0; i < count; ++i)
    {
        float own = float(i) * 3.1 + seed * 50.0;
        vec3 way = spellWay(own);
        if (phase == 2)
            way = normalize(vec3(way.xy, abs(way.z) * 0.8));
        float reach = (0.45 + 0.5 * spellHash(own + 5.0)) * front;
        vec3 a, b;
        if (phase == 3)
        {
            float back = spellHash(own + 1.0);
            a = vec3(way.xz * 0.05, 0.12 - 0.35 * back).xzy;
            b = a + normalize(way + vec3(0.0, -1.4, 0.0)) * (0.1 + 0.16 * spellHash(own + 7.0));
        }
        else
        {
            a = way * reach * 0.35;
            b = way * reach;
        }
        vec3 line = spellLine(eye, dir, a, b, limit);
        float wide = (0.016 + 0.034 * spellHash(own + 9.0)) * (phase == 3 ? 0.7 : 1.0);
        // Thick near its foot, drawn to a point.
        wide *= smoothstep(0.0, 0.25, line.y) * (1.0 - line.y) * 1.8;
        float in_ = 1.0 - line.x / max(wide, 1e-4);
        if (in_ > 0.0)
        {
            // Facets catch the light in turn.
            vec3 across = cross(dir, normalize(b - a));
            float side = dot(eye + dir * line.z - a, normalize(across + 1e-5)) / wide;
            float facet = 0.3 + 0.35 * smoothstep(-0.12, 0.12, side - 0.25) + 0.75 * exp(-abs(side - 0.25) * 14.0)
                + 0.3 * smoothstep(0.55, 1.0, line.y) + 0.25 * spellHash(own + 2.0);
            float here = smoothstep(0.0, max(0.1, pixel * line.z / max(wide, 1e-4)), in_) * (1.0 - smoothstep(0.55, 1.0, gone));
            found = max(found, vec2(here, here * facet));
        }
    }
    return found;
}

// Lava (fire) or slime (poison) thrown about in gobs that fall. Premultiplied.
vec4 spellGobs(vec3 eye, vec3 dir, float limit, int school, int phase, float age, float gone, float time, float seed, vec3 hue)
{
    vec4 found = vec4(0.0);
    float nearest = 1e6;
    int count = phase == 2 ? (spellFine < 5 ? 14 : 26) : phase == 3 ? 9 : 14;
    for (int i = 0; i < count; ++i)
    {
        float own = float(i) * 4.3 + seed * 70.0, size = (0.014 + 0.045 * pow(spellHash(own + 2.0), 3.0)) * (phase == 2 ? 0.8 : 1.1);
        vec3 at, pace;
        float left = 1.0;
        if (phase == 3)
        {
            // Shed behind the head.
            float beat = time * (1.1 + 0.6 * spellHash(own)) + spellHash(own + 1.0), life = fract(beat);
            vec3 way = spellWay(own + floor(beat) * 2.9);
            at = vec3(way.x * (0.06 + 0.16 * life), 0.02 - 0.85 * life, way.z * (0.06 + 0.12 * life) - 0.3 * life * life);
            pace = vec3(way.x * 0.16, -0.85, way.z * 0.12 - 0.6 * life);
            left = 1.0 - life;
        }
        else if (phase == 0)
        {
            // Drips off what winds about the caster.
            float beat = time * 0.9 + spellHash(own), life = fract(beat), turn = (spellHash(own + floor(beat) * 1.7) + time * 0.25) * spellTurn;
            at = vec3(cos(turn) * 0.5, sin(turn) * 0.5, 0.4 * spellHash(own + 5.0) - 1.1 * life * life);
            pace = vec3(0.0, 0.0, -0.4 - 1.6 * life);
            left = (1.0 - life) * smoothstep(0.0, 0.15, life);
            size *= 0.7;
        }
        else
        {
            vec3 way = spellWay(own);
            way.z = abs(way.z) * 0.9 + 0.15;
            float slow = 1.0 - exp(-age * 3.2), fast = 0.55 + 0.45 * spellHash(own + 5.0);
            at = way * slow * fast * 0.95 - vec3(0.0, 0.0, 0.62 * age * age);
            pace = way * fast * 3.0 * exp(-age * 3.2) - vec3(0.0, 0.0, 1.24 * age);
            left = 1.0 - smoothstep(0.55, 1.0, gone);
        }
        // Passes far from it?
        if (dot(cross(at - eye, dir), cross(at - eye, dir)) > (school == 3 ? 0.32 : 0.06))
            continue;
        size *= (0.4 + 0.6 * left) * (school == 0 ? 0.62 : 1.0);
        // Drawn out along its flight.
        vec3 line = spellLine(eye, dir, at, at - pace * (0.05 + 0.03 * spellHash(own + 8.0)) * (school == 3 ? 2.2 : 0.4), limit);
        // Slime draws strings.
        float wide = size * (school == 3 ? mix(1.0, 0.16, smoothstep(0.0, 0.4, line.y)) : 1.0 - 0.45 * line.y);
        if (line.x < wide * 1.8)
        {
            // Torn and lumpy, not round.
            vec3 lump = (eye + dir * line.z - at) / size;
            wide *= 1.0 + 1.5 * rollNoise(lump * 1.1 + own) + 0.9 * rollNoise(lump * 2.7 + own + 9.0) - 0.35 * line.y;
        }
        if (school == 0)
            found.rgb += vec3(1.0, 0.28, 0.05) * left * 0.18 * size * size / (line.x * line.x + size * size);
        if (line.x >= wide || line.z >= nearest || line.z >= limit)
            continue;
        nearest = line.z;
        float in_ = sqrt(max(1.0 - line.x * line.x / (wide * wide), 0.0));
        vec3 here = eye + dir * line.z, skin = (here - at) / size;
        if (school == 0)
        {
            // A dark skin that cracks over what is molten.
            float heat = 0.1 + 0.75 * left * left - 0.25 * in_ + 1.1 * exp(-abs(rollNoise(skin * 1.5 + own)) * 11.0) * (0.35 + 0.65 * left);
            vec3 melt = mix(vec3(0.03, 0.014, 0.01), vec3(0.95, 0.2, 0.02), smoothstep(0.3, 0.85, heat));
            melt = mix(melt, vec3(1.1, 0.55, 0.13), smoothstep(0.95, 1.6, heat));
            found = vec4(melt, 1.0) * smoothstep(0.0, 0.35, in_) * min(left * 3.0, 1.0);
        }
        else
        {
            // Glistens above, dark within, lit through at its rim.
            float shine = smoothstep(0.55, 0.9, in_) * exp(-dot(skin - vec3(0.0, 0.0, 0.6), skin - vec3(0.0, 0.0, 0.6)) * 2.0);
            vec3 slime = mix(vec3(0.3, 0.3, 0.06), vec3(0.085, 0.075, 0.022), in_) * (0.75 + 0.9 * rollNoise(skin * 2.2 + own)) + vec3(0.42, 0.43, 0.3) * shine * 0.7;
            found = vec4(hue * slime, 0.97) * smoothstep(0.0, 0.3, in_) * min(left * 3.0, 1.0);
        }
    }
    return found;
}

// Ribbons of light that wind upwards (restoration), or a ring that opens on
// the ground with light streaming out of it (conjuration).
vec2 spellRibbon(vec3 p, int school, float age, float gone, float time, float seed)
{
    float r = length(p.xy), a = atan(p.y, p.x);
    if (school == 5)
    {
        float open = 0.52 * (1.0 - exp(-age * 5.0));
        float low = exp(-abs(p.z + 0.82) * 14.0);
        float ring = exp(-abs(r - open) * 26.0) + 0.6 * exp(-abs(r - open * 0.72) * 34.0);
        // Marks around it, turning against one another.
        float marks = step(0.35, fract((a + time * 0.5) * 14.0 / spellTurn)) * exp(-abs(r - open * 0.86) * 24.0);
        float whirl = 0.5 + 0.5 * sin(a * 3.0 + 9.0 * r - time * 6.0 + 2.0 * rollNoise(vec3(p.xy * 3.0, time)));
        float floor_ = low * (ring * 1.5 + 0.8 * marks + 0.5 * whirl * whirl * smoothstep(open, open * 0.2, r));
        // Curtains of light above the ring.
        float streak = pow(clamp(0.5 + rollNoise(vec3(cos(a) * 4.0, sin(a) * 4.0, p.z * 0.6 - time * 1.8) + seed), 0.0, 1.0), 3.0);
        float curtain = exp(-abs(r - open * (0.96 - 0.12 * p.z)) * 12.0) * streak * exp(-(p.z + 0.82) * 1.5) * step(-0.84, p.z);
        return vec2(floor_ * 1.2 + curtain * 2.8, 0.0);
    }
    if (school == 8)
    {
        // Threads of blood drawn inwards, throbbing as they go.
        float power = 0.0;
        for (int i = 0; i < 5; ++i)
        {
            float own = float(i) * 1.257 + seed * 6.0;
            float at = 0.13 + 0.09 * sin(own * 5.0) + 0.55 * smoothstep(0.0, 0.85, abs(p.z + 0.3 * sin(own * 3.0))) + 0.1 * rollNoise(vec3(p.z * 2.3, own, time * 0.6));
            float wind = own + 0.9 * sin(own * 7.0) + p.z * (2.4 + 1.6 * sin(own * 2.0)) + time * 1.3 + 1.6 * rollNoise(vec3(p.z * 1.5, own + 5.0, time * 0.35));
            vec2 d = p.xy - vec2(cos(wind), sin(wind)) * at;
            float phase_ = fract(time * 1.3 - (1.0 - abs(p.z)) * 1.1 + float(i) * 0.37);
            float throb = 0.35 + 1.7 * exp(-phase_ * 5.0) * smoothstep(0.0, 0.22, phase_);
            power += exp(-dot(d, d) * (620.0 - 260.0 * throb)) * throb * smoothstep(0.95, 0.6, abs(p.z));
        }
        return vec2(power * 1.6 * (1.0 - exp(-age * 7.0)), 0.0);
    }
    if (school == 7)
    {
        // Veils that sway like northern lights.
        float light = 0.0;
        for (int i = 0; i < 2; ++i)
        {
            float own = float(i) * 3.7 + seed * 9.0;
            vec2 way = vec2(cos(a), sin(a));
            float at = 0.38 + 0.28 * float(i) + 0.42 * rollNoise(vec3(way * 1.3 + own, time * 0.7 + p.z * 0.6));
            float fold = r - at;
            float strand = pow(clamp(0.55 + rollNoise(vec3(way * 6.0 + own, p.z * 0.35 + time * 0.5)), 0.0, 1.0), 2.5);
            light += exp(-fold * fold * 420.0) * strand * smoothstep(-0.8, -0.35, p.z) * smoothstep(0.85, 0.0, p.z);
        }
        return vec2(light * 0.85 * (1.0 - exp(-age * 5.0)), 0.0);
    }
    float power = 0.0;
    for (int i = 0; i < 3; ++i)
    {
        float up = p.z * 0.5 + 0.5;
        // Drawn like smoke in a draught, no two alike.
        float own = float(i) * 5.3 + seed * 9.0;
        float stray = rollNoise(vec3(p.z * 1.5 - time * 0.5, own, time * 0.25)), fray = rollNoise(vec3(p.z * 4.0 - time * 1.3, own + 7.0, time * 0.4));
        float wind = p.z * (2.3 + 0.8 * float(i)) - time * (1.7 + 0.35 * float(i)) + float(i) * 2.4 + seed + 3.4 * stray + 0.7 * fray;
        float at = 0.42 + 0.42 * rollNoise(vec3(p.z * 1.2 - time * 0.4, own + 3.0, time * 0.3)) + 0.12 * fray + 0.08 * up;
        vec2 c = vec2(cos(wind), sin(wind)) * at;
        vec2 d = p.xy - c;
        // Thin across, wide along the turn.
        float flat_ = dot(d, normalize(c)), along = dot(d, vec2(-c.y, c.x) / at);
        float lead = 1.6 * age * 1.2 - up * 1.0;
        // Bright strands in a wide veil, that thins and gathers as it goes.
        float gather = smoothstep(-0.25, 0.3, rollNoise(vec3(p.z * 2.2 - time * 1.1, own + 11.0, 0.0)));
        float strand = exp(-flat_ * flat_ * 1500.0 - along * along * 220.0) * (0.25 + 1.1 * gather) + 0.16 * exp(-flat_ * flat_ * 260.0 - along * along * 34.0);
        power += strand * smoothstep(0.0, 0.35, lead) * smoothstep(1.0, 0.45, abs(p.z));
    }
    return vec2(power * 4.0, 0.0);
}

// Rings that turn inside one another, with marks along them (mysticism).
float spellRings(vec3 eye, vec3 dir, float limit, float age, float time, float seed)
{
    float light = 0.0, open = 1.0 - exp(-age * 4.0);
    for (int i = 0; i < 3; ++i)
    {
        float own = float(i) * 2.1 + seed * 6.0, a = time * (1.1 + 0.35 * float(i)) + own;
        float b = time * 0.7 * (i == 1 ? -1.0 : 1.0) + own * 1.7;
        vec3 n = vec3(sin(a) * cos(b), sin(a) * sin(b), cos(a));
        float slant = dot(dir, n);
        slant = abs(slant) < 0.02 ? (slant < 0.0 ? -0.02 : 0.02) : slant;
        float t = -dot(eye, n) / slant;
        if (t < 0.0 || t > limit)
            continue;
        vec3 at = eye + dir * t;
        at -= n * dot(at, n);
        vec3 u = normalize(cross(n, vec3(0.31, 0.77, 0.55)));
        // Off the ring as the eye sees it, so that it is a round cord.
        float far_ = length(at), away = (far_ - (0.86 - 0.17 * float(i)) * open);
        vec3 out_ = at / max(far_, 1e-4);
        float shrink = length(out_ - dir * dot(out_, dir));
        float turn = atan(dot(at, cross(n, u)), dot(at, u)), off = away * shrink;
        light += exp(-off * off * 3800.0) * (0.12 + 1.15 * pow(0.5 + 0.5 * sin(turn - time * 3.6 + own), 3.0)) * (0.75 + 0.9 * rollNoise(vec3(turn * 2.0, own, time * 0.8))) + 0.1 * exp(-abs(off) * 22.0);
        float mark = step(0.4, fract(turn * 12.0 / spellTurn + time * 0.4)) * step(0.5, fract(turn * 5.0 / spellTurn));
        light += mark * exp(-pow(away + 0.06, 2.0) * 5000.0) * 0.55;
    }
    return light;
}

float spellMotes(vec3 eye, vec3 dir, float limit, int school, int phase, float age, float time, float seed)
{
    float power = 0.0;
    int count = phase == 3 ? 16 : spellFine < 5 ? 11 : 22;
    for (int i = 0; i < count; ++i)
    {
        float own = float(i) * 5.7 + seed * 90.0;
        float pace = 0.6 + 0.7 * spellHash(own), life = fract(time * pace + spellHash(own + 1.0));
        vec3 way = spellWay(own + floor(time * pace + spellHash(own + 1.0)) * 3.3), at;
        if (phase == 3)
            at = vec3(way.x * (0.05 + 0.22 * life), -0.95 * life, way.z * (0.05 + 0.22 * life) + (school == 0 ? 0.1 * life * life : -0.06 * life * life));
        else if (school == 0 || school == 1)
        {
            float far_ = 1.0 - exp(-age * (2.5 + 2.0 * spellHash(own + 4.0)));
            at = spellWay(own) * far_ * (0.5 + 0.5 * spellHash(own + 6.0));
            at.z += (school == 0 ? 0.12 : -0.25) * age * age;
            life = clamp(age * 1.1, 0.0, 1.0);
        }
        else
        {
            float turn = way.x * 3.0 + time * (1.0 + way.y);
            float out_ = 0.2 + 0.5 * abs(way.z);
            at = vec3(cos(turn) * out_, sin(turn) * out_, -0.85 + 1.7 * life);
        }
        float shine = smoothstep(0.0, 0.12, life) * (1.0 - life) * (0.6 + 0.4 * sin(time * 20.0 + own));
        power += shine * spellNear(eye, dir, at, 0.0075 + 0.008 * spellHash(own + 8.0), limit);
    }
    return power;
}

// eye, dir: the ray in the space of the effect; limit: how far until something
// solid. Premultiplied colour and cover.
vec4 spellLight(vec3 eye, vec3 dir, float limit, int school, int phase, float age, float gone, float time, float seed, vec3 hue, float dither, int steps)
{
    bool sparks = steps > 0; // Fewer than none: without sparks.
    steps = abs(steps);
    float b = dot(eye, dir), c = dot(eye, eye) - 1.0, h = b * b - c;
    if (h <= 0.0)
        return vec4(0.0);
    h = sqrt(h);
    float near = max(-b - h, 0.0), far_ = min(-b + h, limit);
    if (far_ <= near)
        return vec4(0.0);
    float fade = (1.0 - smoothstep(0.6, 1.0, gone));
    vec3 light = vec3(0.0);
    float cover = 0.0;
    vec3 pale = mix(hue, vec3(1.0), 0.55);
    if (phase == 4)
    {
        // A shell: both its sides, brightest at the rim.
        for (int side = 0; side < 2; ++side)
        {
            float t = side == 0 ? -b + h : -b - h;
            if (t < 0.0 || t > limit)
                continue;
            vec3 p = eye + dir * t;
            float rim = pow(1.0 - abs(dot(p, dir)), 2.2);
            vec3 q = p * 2.1 + seed;
            vec3 curl = vec3(rollNoise(q + vec3(0.0, 0.0, -time * 0.8)), rollNoise(q + 11.0 + time * 0.3), rollNoise(q + 23.0));
            float n = rollNoise(q * 1.6 + curl * 2.0 - vec3(0.0, 0.0, time * (school == 0 ? 1.6 : 0.6)));
            float vein = exp(-abs(n) / (school == 2 ? 0.018 : school == 1 ? 0.03 : 0.055));
            float beat = school == 2 ? 0.35 + 1.1 * step(0.45, spellHash(floor(time * 13.0) + floor(p.z * 3.0))) : 1.0;
            float body = 0.5 + rollNoise(q * 2.6 + curl * 2.5 - vec3(0.0, 0.0, time));
            // Waves run over it now and then.
            float wave = exp(-abs(fract(time * 0.45 + seed) * 2.6 - 1.3 - p.z) * 9.0);
            float power = rim * (0.45 + 0.7 * body) + vein * beat * (0.25 + 0.75 * rim) + wave * (0.15 + 0.5 * vein);
            light += spellHeat(hue, power * (side == 0 ? 0.55 : 0.95));
            cover += 0.18 * rim;
        }
        return vec4(light, clamp(cover, 0.0, 0.5)) * fade;
    }
    if (school == 2)
    {
        float power = spellArcs(eye, dir, limit, phase, age, time, seed);
        float core = phase == 3 ? spellNear(eye, dir, vec3(0.0, 0.02, 0.0), 0.055, limit) : phase == 0 ? 0.0 : spellNear(eye, dir, vec3(0.0), phase == 2 ? 0.07 : 0.1, limit) * exp(-age * 9.0);
        core *= 0.75 + 0.35 * spellHash(floor(time * 24.0));
        // The air it lights up.
        float air = exp(-max(length(cross(dir, eye)), 0.0) * 3.2) * (0.1 + 0.22 * spellHash(floor(time * 19.0) + 3.0)) * h * h;
        light = spellHeat(hue, min(power, 2.2)) * 1.2 + spellHeat(hue, core * 0.5) + hue * hue * air;
        light += spellHeat(hue, min(spellMotes(eye, dir, limit, 0, phase, age, time, seed), 1.8));
        return vec4(light, clamp(max(light.r, max(light.g, light.b)) * 0.5, 0.0, 0.9)) * fade;
    }
    // What fills space, from the front.
    if (phase == 3)
    {
        // Only the thread it fills.
        float aa = max(1.0 - dir.y * dir.y, 1e-4), bb = dot(eye.xz, dir.xz), cc = dot(eye.xz, eye.xz) - 0.1, hh = bb * bb - aa * cc;
        if (hh <= 0.0)
            far_ = near;
        else
        {
            near = max(near, (-bb - sqrt(hh)) / aa);
            far_ = max(near, min(far_, (-bb + sqrt(hh)) / aa));
        }
    }
    float step_ = (far_ - near) / float(steps), through = 1.0;
    bool ribbons = school >= 4 && school != 6 && phase != 3;
    float t = near + step_ * dither;
    float dim = school == 0 ? 9.0 : school == 1 ? 1.8 : school == 3 ? 9.0 : school >= 6 ? 0.9 : 1.8;
    if (phase == 3)
        dim *= 2.2;
    for (int i = 0; i < steps && through > 0.05 && step_ > 0.0; ++i, t += step_)
    {
        vec3 p = eye + dir * t;
        vec3 stuff = spellStuff(p, school, phase, age, gone, time, seed);
        if (stuff.x > 0.0)
        {
            float take = 1.0 - exp(-stuff.x * dim * step_);
            vec3 glow;
            if (school == 0)
            {
                // A crust closes over it from outside, split by molten cracks.
                float out_ = phase == 3 ? clamp(-p.y * 1.3, 0.0, 1.0) : min(length(p) / max(1.02 - 0.85 * exp(-age * 5.0), 0.2), 1.0);
                float cooled = phase == 3 ? 0.25 + out_ : out_ * 0.5 + 1.1 * smoothstep(0.05, 0.75, gone);
                // Slabs of it from the first.
                cooled += 1.2 * (0.84 - min(stuff.y, 1.0)) + 1.25 * rollNoise(p * (phase == 2 ? 4.6 : 3.2) + seed);
                float heat = clamp(1.5 - 1.35 * cooled + 0.3 * stuff.y, 0.0, 1.8);
                float crack = stuff.z * smoothstep(1.7, 0.7, cooled);
                float crust = smoothstep(0.35, 0.95, cooled) * (1.0 - crack);
                vec3 deep = hue * hue * vec3(0.9, 0.42, 0.25), hot = mix(hue, vec3(1.0, 0.85, 0.6), 0.75);
                glow = mix(deep * smoothstep(0.0, 0.4, heat), hue * vec3(1.15, 0.95, 0.6), smoothstep(0.35, 0.95, heat));
                glow = mix(glow, hot * 1.2, smoothstep(1.15, 1.75, heat));
                // Brimstone: black, a little yellow where it is thin.
                vec3 stone = mix(vec3(0.075, 0.062, 0.03), vec3(0.018, 0.013, 0.012), clamp(stuff.x, 0.0, 1.0));
                glow = mix(glow, stone, crust) + mix(vec3(1.0, 0.22, 0.03), vec3(1.0, 0.75, 0.3), crack * crack) * crack * crust * 2.2;
                glow += vec3(1.0, 0.3, 0.05) * crack * smoothstep(0.3, 0.9, cooled) * 0.8;
            }
            else if (school == 3)
                {
                // Filth: it does not shine, light falls on its lumps from above.
                vec3 at = p * (phase == 2 ? 5.2 : 3.8) + vec3(seed, 0.0, -time * 0.2);
                at += 0.9 * vec3(rollNoise(at * 0.7), rollNoise(at * 0.7 + 9.0), 0.0);
                float lump = rollNoise(at) + 0.5 * rollNoise(at * 2.6 + 4.0);
                float above = rollNoise(at + vec3(0.12, 0.0, 0.3)) + 0.5 * rollNoise(at * 2.6 + vec3(4.2, 4.0, 4.5));
                float lit = clamp(0.62 + 2.6 * (lump - above) + 0.3 * p.z, 0.12, 1.7);
                float grit = 0.72 + 0.8 * rollNoise(at * 9.0);
                vec3 dirt = mix(vec3(0.07, 0.05, 0.028), vec3(0.17, 0.145, 0.066), smoothstep(-0.3, 0.12, lump));
                dirt = mix(dirt, vec3(0.37, 0.355, 0.15), smoothstep(0.05, 0.4, lump + 0.12 * stuff.z) * 0.85);
                // Paler where it thins out to gas.
                glow = hue * mix(vec3(0.19, 0.18, 0.1), dirt * lit * grit * 1.7, 0.35 + 0.65 * stuff.x);
            }
            else
                // No more than a haze where ribbons or rings carry the look.
                glow = spellHeat(hue, stuff.y * 0.85 + 0.1) * (phase == 3 || school == 1 ? 1.0 : school == 6 ? 0.45 : 0.22);
            light += through * take * glow;
            through *= 1.0 - take * (school == 0 || school == 3 ? 1.0 : school == 1 || phase == 3 ? 0.6 : 0.15);
        }
        if (school == 8 && phase != 3)
        {
            // Blood: thick and dark, and only so much light in it.
            float r = spellRibbon(p, school, age, gone, time, seed).x, take = 1.0 - exp(-r * 13.0 * step_);
            light += through * take * mix(vec3(0.11, 0.003, 0.005), vec3(0.52, 0.03, 0.024), smoothstep(0.35, 1.7, r));
            through *= 1.0 - take * 0.85;
        }
        else if (ribbons)
        {
            float r = spellRibbon(p, school, age, gone, time, seed).x;
            light += through * spellHeat(school == 7 ? mix(hue, 0.5 + 0.5 * cos(spellTurn * (p.z * 0.45 + time * 0.2 + vec3(0.0, 0.33, 0.67))), 0.5) : hue, min(r, school == 4 ? 0.85 : school == 8 ? 0.72 : 1.4)) * step_ * (school == 4 ? 4.4 : school == 8 ? 6.5 : 4.0);
        }
    }
    cover = 1.0 - through;
    if (school == 1)
    {
        vec2 ice = spellIce(eye, dir, limit, phase == 0 ? 1 : phase, age, gone, seed, fwidth(dir.x) + fwidth(dir.y));
        vec3 shine = mix(hue * hue * 0.35, vec3(0.85, 0.95, 1.0), clamp(ice.y, 0.0, 1.2));
        light = mix(light, shine, ice.x * 0.75);
        cover = mix(cover, 1.0, ice.x * 0.7);
    }
    if (phase == 3 && school != 1 && school != 3)
        light += spellHeat(hue, min(spellNear(eye, dir, vec3(0.0, 0.03, 0.0), 0.06, limit), 2.0) * 0.6);
    if (phase != 3 && school == 6)
        light += spellHeat(hue, min(spellRings(eye, dir, limit, age, time, seed) * 1.3, 1.7));
    if (sparks && (school == 0 || school == 3))
    {
        vec4 gobs = spellGobs(eye, dir, limit, school, phase, age, gone, time, seed, hue);
        // Dimmed by what is before them, about half of it.
        gobs *= mix(1.0, through, 0.5);
        light = light * (1.0 - gobs.a) + gobs.rgb;
        cover = mix(cover, 1.0, gobs.a);
    }
    // The flash as it goes off.
    if ((phase == 1 || phase == 2) && school != 3)
        light += pale * spellNear(eye, dir, vec3(0.0), 0.22, limit) * exp(-age * 13.0) * 0.8;
    float motes = sparks ? spellMotes(eye, dir, limit, school, phase, age, time, seed) : 0.0;
    if (school == 3)
    {
        // Specks of dirt.
        float speck = clamp(motes * 1.6, 0.0, 0.9);
        light = light * (1.0 - speck) + vec3(0.03, 0.025, 0.01) * speck;
        cover = mix(cover, 1.0, speck);
    }
    else
        light += spellHeat(school == 1 ? pale : hue, min(motes, 1.8)) * 1.1;
    return vec4(light, clamp(cover, 0.0, 1.0)) * fade;
}

// The box of a SceneUtil::SpellVolume. sunDiffuseColor: the place on its far
// side; skyAtmosphere: the eye in its space; skyMoon: time, age, how much
// is over, then 8 times the school and the phase, plus a number of its own. raw: the scene's depth.
vec4 spellVolume(float raw, float steps)
{
    vec3 way = sunDiffuseColor - skyAtmosphere.xyz;
    float reach = length(way), limit = 1e6;
    vec3 dir = way / max(reach, 1e-5);
    if ((uint(alphaPolicy.z) & 8u) != 0u ? raw > 1e-7 : raw < 1.0)
        limit = reach * softSceneDistance(raw) / max(-viewPosition.z, 1e-3);
    uint kind = uint(skyMoon.w);
    // Fewer steps the more of the view it fills.
    float away = length(skyAtmosphere.xyz);
    spellFine = away < 1.2 ? 3 : 5;
    // The bloom of what one stands in needs no sparks.
    bool sparks = steps > 20.0 || away > 1.6;
    int count = int(steps * mix(0.3, 1.0, smoothstep(0.9, 3.5, away)));
    float dither = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    vec4 light = spellLight(skyAtmosphere.xyz, dir, limit, int(kind >> 3u), int(kind & 7u), skyMoon.y, skyMoon.z, skyMoon.x,
        fract(skyMoon.w), skyDiffuse.rgb, dither, sparks ? count : -count);
    // It would dazzle whoever stands in it.
    return light * mix(0.45, 1.0, smoothstep(0.6, 1.6, away)) * clamp(skyDiffuse.a, 0.0, 1.0);
}
#endif
