#ifndef WATER_WAVES_GLSL
#define WATER_WAVES_GLSL
// [Shaders] vulkan water waves, vulkan water foam: rolling waves under five
// layers of ripples, foam, lapping shores and waters of different regions.
// Ported from Rafael's Shader Pack (water.frag, water_data.glsl, lighting.glsl;
// GPLv3) with its normal map (textures/omw/water/waves_nm.png). Different here:
// one evaluation of the waves gives height and slope together, instead of three
// for the slope and a march of 24 steps for the height; foam also laps at
// shores.
#include "framestate.glsl"
layout(set = 2, binding = 34) uniform sampler2D waterRippleMap; // ripples.comp

float waveHash(ivec2 p)
{
    uint h = uint(p.x) * 374761393u + uint(p.y) * 668265263u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return float((h ^ (h >> 16u)) >> 8u) / 16777216.0;
}

// Value noise and its gradient.
vec3 waveNoise(vec2 p)
{
    vec2 cell = floor(p);
    vec2 f = p - cell;
    ivec2 i = ivec2(cell);
    vec2 df = 6.0 * f * (1.0 - f);
    f = f * f * (3.0 - 2.0 * f);
    float a = waveHash(i), b = waveHash(i + ivec2(1, 0));
    float c = waveHash(i + ivec2(0, 1)), d = waveHash(i + ivec2(1, 1));
    return vec3(mix(mix(a, b, f.x), mix(c, d, f.x), f.y), mix(b - a, d - c, f.y) * df.x,
        (mix(c, d, f.x) - mix(a, b, f.x)) * df.y);
}

// Height of the waves above the water's level, and its slope. strength: as
// Rafael's waveStrengthFBM. octaves: 2 for the swell alone.
vec3 waterSwell(vec2 place, float time, float range, vec4 strength, int octaves)
{
    const vec2 directions[3] = vec2[3](vec2(-0.6739, 0.7388), vec2(0.3876, -0.9218), vec2(0.6391, 0.7692));
    // Base: 0.003 per unit, turned by 0.6, stretched.
    const mat2 base = mat2(0.0028970, 0.0016939, -0.0019819, 0.0024760);
    const mat2 turn1 = mat2(0.8253, 0.5646, -0.5646, 0.8253);
    const mat2 turn2 = mat2(0.3624, 0.9320, -0.9320, 0.3624);
    const float scales[5] = float[5](0.8963, 2.3238, 5.4814, 8.8689, 14.3499);
    const float speeds[5] = float[5](1.0, 1.6141, 2.6053, 3.5076, 4.7223);
    const float heights[5] = float[5](22.5, 6.525, 3.0015, 1.3507, 0.6078);
    const int way[5] = int[5](0, 1, 2, 0, 2);
    vec2 at = base * place;
    float warp = 0.0055 * strength.x;
    float middle = 1.0 - smoothstep(2000.0, 10000.0, range), close = 1.0 - smoothstep(700.0, 2000.0, range);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < octaves; ++i)
    {
        float amount = i < 2 ? strength.x : i < 4 ? middle * strength.y : close * strength.z;
        if (amount <= 0.0)
            break;
        mat2 turned = (i < 2 || i == 4 ? turn1 : turn2) * scales[i];
        vec3 n = waveNoise(turned * at + directions[way[i]] * time * speeds[i]);
        if (i >= 2)
        {
            // Calm water keeps narrow crests.
            float crest = exp(n.x * 2.0 - 1.8);
            float narrow = i == 4 ? 1.0 : strength.w;
            n = mix(n * 0.7, vec3(crest, 2.0 * crest * n.yz), narrow);
        }
        n *= heights[i] * amount;
        sum += vec3(n.x, transpose(turned * base) * n.yz);
        at -= n.yz * warp;
        warp *= 1.3;
    }
    return vec3(sum.x * 2.7 - 27.0, sum.yz * 2.7);
}

vec2 waveLayer(vec2 at, float scale, float speed, float time, vec2 drift, vec3 before)
{
    time *= 0.25;
    return at * (125.0 * scale) + vec2(0.1, -0.16) * time * speed - before.xy / max(before.z, 0.1) * 0.005 + time * drift;
}

struct WaterRegion
{
    vec4 color; // Colour and absorption per unit.
    float waves, tints, foam, scatter, murk;
};

// How far a place lies inside a box, from 0 at its edge to 1 blend units in.
float waterBox(vec2 place, vec4 box, float blend)
{
    vec2 d = min(place - box.xy, box.zw - place);
    return smoothstep(0.0, blend, min(d.x, d.y));
}

WaterRegion waterRegion(vec2 place, bool interior)
{
    if (interior)
        return WaterRegion(vec4(0.060, 0.104, 0.112, 0.0022), 0.5, 0.5, 0.0, 0.0, 0.0);
    // A cold northern sea, green and grey rather than blue.
    WaterRegion sea = WaterRegion(vec4(0.037, 0.066, 0.079, 0.0036), 1.0, 1.0, 1.0, 1.0, 0.0);
    const int count = 14;
    // Rivers and sheltered coasts: minimum, maximum; the width of their edge.
    const vec4 calmBoxes[count] = vec4[count](vec4(-50000, -58000, -3500, 0), vec4(-41000, -76000, 136000, 5200),
        vec4(-103000, 85000, -54500, 125000), vec4(-78900, 51900, -56100, 71500), vec4(82000, -67000, 154000, 69000),
        vec4(-17000, 126000, 78000, 174500), vec4(-930000, -672000, 221000, -145000),
        vec4(-1081500, -295000, -418000, 230000), vec4(188000, 94500, 233500, 152000),
        vec4(190000, -270000, 310000, -10000), vec4(208500, -20000, 291000, 116500),
        vec4(-117000, -157000, -53000, -104500), vec4(297000, -143000, 352000, -75000),
        vec4(-13000, -159000, 29500, -126600));
    const float edges[count] = float[count](3000.0, 6000.0, 2500.0, 2500.0, 3000.0, 3000.0, 10000.0, 5000.0, 5000.0,
        8000.0, 9000.0, 7000.0, 8000.0, 5000.0);
    float calm = 0.0;
    for (int i = 0; i < count; ++i)
        calm = max(calm, waterBox(place, calmBoxes[i], edges[i]));
    // Bitter Coast, but for its open sea and Hla Oad's channel.
    float swamp = waterBox(place, vec4(-70500, -39000, -30500, 56500), 9000.0);
    swamp = max(swamp - waterBox(place, vec4(-72000, -37200, -55000, -10500), 5000.0), 0.0);
    swamp = max(swamp - waterBox(place, vec4(-63000, -23000, -47500, -13000), 1000.0), 0.0);
    float tropical = waterBox(place, vec4(-2090000, -1065000, -920000, -140000), 10000.0);
    float total = calm + swamp + tropical;
    if (total > 0.0)
    {
        vec3 share = vec3(calm, swamp, tropical) / total;
        float amount = min(total, 1.0);
        sea.color = mix(sea.color, vec4(0.061, 0.081, 0.073, 0.0023) * share.x + vec4(0.233, 0.211, 0.131, 0.0053) * share.y
                + vec4(0.200, 0.379, 0.424, 0.0027) * share.z, amount);
        sea.waves = mix(1.0, dot(share, vec3(0.65, 0.65, 0.80)), amount);
        sea.tints = mix(1.0, dot(share, vec3(0.5, 0.0, 1.0)), amount);
        sea.foam = mix(1.0, dot(share, vec3(0.65, 0.65, 1.0)), amount);
        sea.scatter = mix(1.0, dot(share, vec3(0.5, 0.0, 0.9)), amount);
        sea.murk = share.y * amount;
    }
    // Lake Nabia, full of sulphur.
    float sulphur = 1.0 - smoothstep(6200.0, 15000.0, distance(place, vec2(43565.0, -16194.0)));
    if (sulphur > 0.0)
    {
        sea.color = mix(sea.color, vec4(0.093, 0.131, 0.181, 0.0023), sulphur);
        sea.waves = mix(sea.waves, 0.4, sulphur);
        sea.scatter = mix(sea.scatter, 0.2, sulphur);
    }
    return sea;
}

struct WaterWaves
{
    vec3 field; // World-space normal.
    vec3 body; // Tints of the water itself.
    float foam;
    float wobble; // Moves the shoreline, about -1 to 1.
};

// place, height: where the view ray meets the still water. direction: unit view
// direction in the world. deep: depth of the water below, along z.
WaterWaves waterWaves(vec2 place, vec3 direction, float range, float deep, bool bottom, float time, float rain,
    WaterRegion region, float strength, float foaminess)
{
    WaterWaves result;
    // The waves flatten towards the shore.
    float open = bottom ? smoothstep(-200.0, 300.0, deep) : 1.0;
    float power = region.waves * strength * mix(0.35, 1.0, open);
    vec4 swell = vec4(power, sqrt(power), 0.0, 1.0 - smoothstep(0.65, 0.80, power));
    swell.z = sqrt(swell.y);
    swell.x *= swell.z;
    float slow = time * 0.64;
    // Meet the swell instead of the level: crests hide what is behind them.
    if (range > 80.0 && range < 12000.0 && open > 0.0)
    {
        float height = waterSwell(place, slow, range, swell, 2).x * smoothstep(80.0, 500.0, range) * open;
        float along = height / (direction.z < 0.0 ? min(direction.z, -0.08) : max(direction.z, 0.08));
        place += direction.xy * along * smoothstep(0.02, 0.08, abs(direction.z));
    }
    vec2 slope = waterSwell(place, slow, range, swell, 5).yz;
    vec3 n0 = normalize(vec3(-slope, 1.0));

    vec2 at = place / 163840.0;
    vec3 n1 = texture(diffuseMap, waveLayer(at, 0.05, 0.04, slow, vec2(-0.015, -0.005), n0)).xyz * 2.0 - 1.0;
    at *= 1.73;
    vec3 n2 = texture(diffuseMap, waveLayer(at.yx, 0.1, 0.08, slow * 1.1, vec2(0.02, 0.015), n1)).xyz * 2.0 - 1.0;
    at *= 1.73 * -4.7;
    at = mat2(0.4976, 0.8674, -0.8674, 0.4976) * at;
    vec3 n3 = texture(diffuseMap, waveLayer(at, 0.25, 0.07, slow * -1.5, vec2(-0.04, -0.06), n2)).xyz * 2.0 - 1.0;
    at *= 2.1;
    slow *= 7.0;
    vec3 n4 = texture(diffuseMap, waveLayer(at, 0.5, 0.09, slow * -1.7, vec2(0.03, 0.07), n3)).xyz * 2.0 - 1.0;
    at *= 2.3;
    slow *= 1.5;
    vec3 n5 = texture(diffuseMap, waveLayer(at.yx, 1.0, 0.4, slow * -2.5, vec2(-0.02, 0.1), n4)).xyz * 2.0 - 1.0;

    vec3 ripples = (n1 + n2) * 3.3 * mix(0.4, 1.0, open) + (n3 + n4) * mix(1.3, 1.4, rain) + n5 * mix(0.5, 0.7, rain);
    vec2 tilt = -ripples.xy / max(ripples.z, 0.5) * mix(0.55, 0.95, rain);
    // Ripples too small to see would only flicker.
    tilt *= 1.0 - 0.65 * smoothstep(2000.0, 20000.0, range);
    result.field = normalize(vec3(tilt * mix(0.5, 1.0, strength) - slope * 0.8, 1.0));
    result.body = (max(n1, n3) * vec3(0.0, 0.04, -0.015) + max(n2, n4) * vec3(0.03, 0.04, -0.01)) * region.tints;
    result.wobble = n1.x * 0.6 + n2.y * 0.3 + n4.z * 0.2 + 0.15;

    result.foam = 0.0;
    if (foaminess > 0.0 && region.foam > 0.0)
    {
        // Patches on steep water, broken up by the ripples.
        float grain = n5.z * min(n4.z, n3.z);
        float steep = region.foam * length(n4.xy * 0.3 + n0.xy + n2.xy * 0.4);
        steep = smoothstep(0.0, 1.0, 0.1 * (1.0 - open * 1.5) + steep);
        float patches = grain * grain * grain * grain * smoothstep(0.3 * smoothstep(-1.0, 1.0, open), 0.4, steep);
        patches = smoothstep(0.2, 0.5, patches);
        if (bottom)
        {
            // Lines of foam running up to whatever stands in the water.
            float wander = 2.5 * n1.x + 1.6 * n3.x + 0.8 * n4.y;
            float near = 1.0 - smoothstep(0.0, 65.0, deep);
            float lines = smoothstep(0.75, 1.0, 0.5 + 0.5 * sin(deep * 0.16 + time * 0.9 + 1.7 * wander));
            float touch = (1.0 - smoothstep(3.0, 9.0, deep + 3.0 * wander)) * smoothstep(0.5, 3.0, deep);
            float shore = max(0.8 * lines * near * near, 0.6 * touch) * smoothstep(0.45, 0.85, grain + 0.1 * touch);
            patches = max(patches, region.foam * shore * (1.0 - smoothstep(5000.0, 12000.0, range)));
        }
        result.foam = clamp(patches * foaminess, 0.0, 1.0) * smoothstep(15.0, 50.0, range);
    }
    return result;
}
#endif
