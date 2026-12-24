#ifndef SKY_RAYS_GLSL
#define SKY_RAYS_GLSL
// Where the clouds lie (whole-sky maps and sprites), and the table of the sun's
// rays between them, which skyrays.comp fills once a frame and skyclouds.glsl
// reads. Needs framestate.glsl, the cloud textures and the SKY_ constants of
// physicalsky.glsl.
//
// The table: across, the direction around the sun; up, the distance from it up
// to CLOUD_RAY_GAPS. Each texel is how open the sky is on average between the
// sun and there. One more row holds the colour of the sky overhead (its first
// texel; physicalSkyZenith) and how much of the sun shows between the clouds
// (its second; glowflare.glsl).
const ivec2 SKY_RAY_TABLE = ivec2(1024, 32);
// Looks at the sky for each row of the table.
const int CLOUD_RAY_STEPS = 3;
// How softly: blurred clouds make blurred rays.
const float CLOUD_RAY_LOD = 3.0;
// Gaps within this angle of the sun (radians) shape the rays.
const float CLOUD_RAY_GAPS = 0.42;
const vec2 CLOUD_SHEET = vec2(4.0, 2.0);

// Where a direction lies on a whole-sky map: the zenith in the middle, the
// horizon on the circle that touches its sides.
vec2 cloudMapUV(vec3 direction, float turns)
{
    float radius = min(acos(clamp(direction.z, 0.0, 1.0)) * SKY_INV_PI, 0.4995);
    vec2 heading = direction.xy / max(length(direction.xy), 1e-5);
    float angle = turns * SKY_PI_2;
    float c = cos(angle), s = sin(angle);
    return vec2(c * heading.x - s * heading.y, s * heading.x + c * heading.y) * radius + 0.5;
}

// Whether a view direction may meet a sprite at all.
bool cloudSpriteNear(int index, vec3 direction)
{
    vec4 bounds = pointShadows.skySpriteBounds[index];
    return dot(direction, bounds.xyz) > bounds.w;
}

// Where a view direction meets a sprite. xy: its texture coordinates, z:
// whether it does. The sprite stands upright on its base, tilted to face the
// eye.
vec3 cloudSpriteUV(int index, vec3 direction, out vec3 right, out vec3 up)
{
    vec4 place = pointShadows.skySprites[2 * index];
    vec4 look = pointShadows.skySprites[2 * index + 1];
    float ground = max(length(place.xy), 1e-3);
    vec3 facing = normalize(vec3(place.xy, place.z + 0.2 * place.w));
    right = vec3(place.y, -place.x, 0.0) / ground;
    up = cross(right, facing);
    right *= look.y;
    float along = dot(direction, facing);
    if (along < 0.2)
        return vec3(0.0);
    vec3 at = direction * (dot(place.xyz, facing) / along) - place.xyz;
    vec2 uv = vec2(dot(at, right) / place.w + 0.5, 1.0 - dot(at, up) / (place.w * 0.5));
    bool inside = all(greaterThan(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)));
    return vec3(uv, inside ? 1.0 : 0.0);
}

vec4 cloudSpriteTexel(float cell, vec2 uv, float lod)
{
    // Keep out of the neighbouring cells.
    float border = min(exp2(lod) * 0.75 / 512.0, 0.4);
    uv = clamp(uv, vec2(0.5 * border, border), vec2(1.0 - 0.5 * border, 1.0 - border));
    float index = mod(cell, 8.0);
    return textureLod(skyCloudSprites, (vec2(mod(index, 4.0), floor(index / 4.0)) + uv) / CLOUD_SHEET, lod);
}

// Clouds come and go by growing and wasting away: a point of a cloud is there
// once the amount of its layer passes a threshold of its own. The less there is
// of the layer, the softer its edges, and its last pieces fade.
// The pattern breaks the outlines up: the structure of a photographed deck,
// from another part of the sky (at: on skyCloudMapB; 0 to 1).
float cloudPattern(vec2 at, float lod)
{
    vec4 deck = textureLod(skyCloudMapB, at, lod);
    return clamp((0.65 * deck.w + 0.35 * deck.y - 0.26) * 2.0, 0.0, 1.0);
}

// opacity: of the whole cloud here; amount: 0 none of the layer, 1 all of it;
// core: 0 what goes first to 1 what stays longest; width: how soft edges are.
float cloudGrown(float opacity, float amount, float core, float width)
{
    width = mix(0.9, width, smoothstep(0.3, 1.0, amount));
    float edge = (1.0 - amount) * (1.0 + width);
    return opacity * smoothstep(edge - width, edge, core) * smoothstep(0.0, 0.6, amount);
}

// Billows for the outlines of what is left of a cloud, 0 to 1. Not from the
// photographs: their fine structure is light and dark, and bright rims would
// outlast the clouds they belong to.
float cloudBillows(vec2 at)
{
    float sum = 0.0;
    float weight = 0.5;
    for (int octave = 0; octave < 4; ++octave)
    {
        vec2 cell = floor(at);
        vec2 f = at - cell;
        f = f * f * (3.0 - 2.0 * f);
        vec4 corners = fract(sin(vec4(dot(cell, vec2(127.1, 311.7)), dot(cell + vec2(1.0, 0.0), vec2(127.1, 311.7)),
                                 dot(cell + vec2(0.0, 1.0), vec2(127.1, 311.7)), dot(cell + vec2(1.0), vec2(127.1, 311.7))))
            * 43758.5453);
        sum += weight * mix(mix(corners.x, corners.y, f.x), mix(corners.z, corners.w, f.x), f.y);
        weight *= 0.55;
        at = mat2(1.6, 1.2, -1.2, 1.6) * at + 17.3;
    }
    return clamp(sum * 1.7 - 0.38, 0.0, 1.0);
}

// core for a heaped cloud: its thickest parts stay longest. wide: shade and
// opacity over a wide area, highest in the middle of its mass. Its base is dark
// because the cloud is deepest there, whatever its opacity in the photograph,
// where dark bases pass for sky.
const float CLOUD_CORE_LOD = 5.0;
const float CLOUD_MAP_BILLOWS = 70.0;
float cloudCore(vec2 wide, float pattern, float billows)
{
    float deep = clamp((0.62 - wide.x) * 3.5, 0.0, 1.0);
    return smoothstep(0.2, 0.95, wide.y) * (0.05 + 0.25 * pattern + 0.30 * deep + 0.40 * billows);
}

// The same for closed decks, which have no shape of their own. at: the pattern's
// place, from cloudMapUV with the turns below.
const float CLOUD_DECK_PATTERN = 0.31;
const float CLOUD_HEAP_PATTERN = 0.57;
float cloudDeckGrown(float amount, float pattern)
{
    return cloudGrown(1.0, amount, pattern, 0.35);
}

// Where a sprite's pattern lies: it moves with the cloud.
vec2 cloudSpritePattern(float cell, vec2 uv)
{
    return vec2(0.26, 0.36) + 0.3 * uv * vec2(1.0, 0.5) + 0.06 * vec2(mod(cell, 4.0), mod(cell, 3.0));
}

float cloudSpriteCore(float cell, vec2 uv, float lod)
{
    vec4 wide = cloudSpriteTexel(cell, uv, max(lod, CLOUD_CORE_LOD));
    return cloudCore(wide.xy, cloudPattern(cloudSpritePattern(cell, uv), lod),
        cloudBillows(uv * vec2(12.0, 6.0) + 31.0 * cell));
}

// How much sky is open in a direction, as softly as lod says.
float cloudOpenness(vec3 direction, float lod)
{
    if (direction.z < 0.0)
        return 0.0;
    vec4 amount = pointShadows.skyClouds;
    float open = 1.0;
    if (amount.x + amount.y > 0.0)
    {
        vec4 maps = textureLod(skyCloudMapA, cloudMapUV(direction, pointShadows.skyCloudMotion.x), lod);
        vec2 heaps = smoothstep(vec2(0.3), vec2(0.8), maps.yw);
        if (max(amount.x * (1.0 - amount.x), amount.y * (1.0 - amount.y)) > 0.0)
        {
            float pattern = cloudPattern(
                cloudMapUV(direction, pointShadows.skyCloudMotion.x + CLOUD_HEAP_PATTERN), lod);
            vec2 at = cloudMapUV(direction, pointShadows.skyCloudMotion.x);
            vec4 wide = textureLod(skyCloudMapA, at, max(lod, CLOUD_CORE_LOD));
            float billows = cloudBillows(at * CLOUD_MAP_BILLOWS);
            heaps.x = cloudGrown(heaps.x, amount.x, cloudCore(wide.xy, pattern, billows), 0.2);
            heaps.y = cloudGrown(heaps.y, amount.y, cloudCore(wide.zw, pattern, billows), 0.2);
        }
        else
            heaps *= amount.xy;
        open *= (1.0 - heaps.x) * (1.0 - heaps.y);
    }
    if (amount.w > 0.0)
    {
        float heavy = textureLod(skyCloudMapB, cloudMapUV(direction, pointShadows.skyCloudMotion.x + 0.16), lod).w;
        float shown = amount.w < 1.0 ? cloudDeckGrown(amount.w,
                          cloudPattern(cloudMapUV(direction, pointShadows.skyCloudMotion.x + CLOUD_DECK_PATTERN), lod))
                                     : 1.0;
        open *= mix(1.0, smoothstep(0.42, 0.75, heavy), shown);
    }
    int count = int(pointShadows.skyClouds2.z);
    for (int i = 0; i < count; ++i)
    {
        vec4 look = pointShadows.skySprites[2 * i + 1];
        if (look.w <= 0.0)
            continue;
        if (!cloudSpriteNear(i, direction))
            continue;
        vec3 right, up;
        vec3 uv = cloudSpriteUV(i, direction, right, up);
        if (uv.z > 0.0)
        {
            vec4 texel = cloudSpriteTexel(look.x, uv.xy, lod);
            float cloud = smoothstep(0.3, 0.8, look.x < 8.0 ? texel.y : texel.w);
            open *= 1.0 - (look.x < 8.0 && look.z < 1.0
                    ? cloudGrown(cloud, look.z, cloudSpriteCore(look.x, uv.xy, lod), 0.2)
                    : look.z * cloud);
        }
    }
    return open;
}

// Two axes across the direction of the sun.
void skyRayAxes(vec3 sun, out vec3 right, out vec3 up)
{
    right = normalize(cross(sun, abs(sun.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0)));
    up = cross(right, sun);
}

// Whether there are any rays.
bool skyRaysShine()
{
    return pointShadows.skyCloudMotion.w > 0.0 && normalize(pointShadows.skySun.xyz).z >= -0.06;
}

// How open the sky is on the way from one row of the table to the next, at a
// column of it.
float skyRayOpenness(int column, int row)
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    vec3 right, up;
    skyRayAxes(sun, right, up);
    float around = (float(column) + 0.5) / float(SKY_RAY_TABLE.x) * SKY_PI_2;
    vec3 axis = right * cos(around) + up * sin(around);
    float open = 0.0;
    for (int i = 0; i < CLOUD_RAY_STEPS; ++i)
    {
        float angle = CLOUD_RAY_GAPS / float(SKY_RAY_TABLE.y - 1) * (float(row) + (float(i) + 0.5) / float(CLOUD_RAY_STEPS));
        open += cloudOpenness(sun * cos(angle) + axis * sin(angle), CLOUD_RAY_LOD);
    }
    return open / float(CLOUD_RAY_STEPS);
}

// How much of the sun itself shows: finer than the rays need.
float skySunOpenness()
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    if (pointShadows.skyCloudMotion.w <= 0.0 || sun.z < -0.06)
        return 0.0;
    vec3 right, up;
    skyRayAxes(sun, right, up);
    float open = 0.0;
    for (int i = 0; i < 9; ++i)
    {
        float around = float(i) * 0.7854;
        vec3 aside = i == 8 ? vec3(0.0) : (right * cos(around) + up * sin(around)) * ((i & 1) == 0 ? 0.012 : 0.024);
        open += cloudOpenness(normalize(sun + aside), 1.0);
    }
    float deck = pointShadows.skyClouds.z;
    if (deck > 0.0 && deck < 1.0)
        deck = cloudDeckGrown(
            deck, cloudPattern(cloudMapUV(sun, pointShadows.skyCloudMotion.x + CLOUD_DECK_PATTERN), 2.0));
    return open / 9.0 * (1.0 - deck);
}

// Where the table holds a direction, away radians from the sun.
vec2 skyRayUV(vec3 sun, vec3 direction, float away)
{
    vec3 right, up;
    skyRayAxes(sun, right, up);
    vec2 across = vec2(dot(direction, right), dot(direction, up));
    float around = dot(across, across) > 1e-12 ? atan(across.y, across.x) / SKY_PI_2 : 0.0;
    float row = min(away / CLOUD_RAY_GAPS, 1.0) * float(SKY_RAY_TABLE.y - 1) + 0.5;
    return vec2(fract(around), row / float(SKY_RAY_TABLE.y + 1));
}
#endif
