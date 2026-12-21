#ifndef SKY_CLOUDS_GLSL
#define SKY_CLOUDS_GLSL
// Layered cloud deck for the physical sky (prototype). The weather's cloud
// texture is read as coverage only (alpha); its painted shading is ignored and
// the clouds are lit here from the sun and the sky.
//
// The deck is a slab on a shell above a curved earth: the base CLOUD_BASE above
// the eye, CLOUD_THICKNESS deep. A texel of alpha a is a cloud standing from
// the base up to a of the slab's depth (flat bases, heaped tops). Looking up,
// the view ray crosses the slab in a few steps; towards the horizon it runs
// through it sideways, so clouds there show sides and bunch into bands.
//
// Needs physicalsky.glsl, diffuseMap and the cloud pass's varyings from
// basic.vert (skyCloudFrame): sunDiffuseColor and sunSpecularColor carry the
// cloud mesh's x and y axes in world space (the mesh turns with the wind), uv2
// the texture scroll.

// The sky colour at the zenith, constant over the frame: set once per
// fragment by physicalSkyClouds for the layers' ambient light.
vec3 cloudZenith = vec3(0.0);
// Distance (km) to the visible part of the storm deck, set by
// physicalSkyStormDeck for its haze (zero: no storm deck this fragment).
float stormVisibleDistance = 0.0;

#include "vaiofog.glsl"

// Share of VAIO's sky haze the horizon band takes: it lies 20 to 90 km out,
// far nearer than the "top of the fog" the sky haze integrates to, and the
// full haze hid it completely.
const float BAND_HAZE = 0.4;

const float CLOUD_EARTH_RADIUS = 6371.0; // km
const float CLOUD_BASE = 1.5; // km above the eye
const float CLOUD_THICKNESS = 1.0; // km, the tallest cloud
const float CLOUD_UV_PER_KM = 0.25; // texture repeats per km along the deck
const float CLOUD_EXTINCTION = 3.0; // per km at full density
const float CLOUD_MAX_PATH = 8.0; // km of the view ray that counts towards opacity
const float CLOUD_PAINTED_DETAIL = 1.0; // painted brightness as structure under full overcast (0: off)
const int CLOUD_STEPS = 6;
const int CLOUD_LIGHT_STEPS = 3;
const float CLOUD_LIGHT_STEP = 0.4; // km

// Distance along a unit ray with up component mu from the eye (on the ground)
// to the shell h km above it.
float cloudShellDistance(float mu, float h)
{
    float r = CLOUD_EARTH_RADIUS;
    return -r * mu + sqrt(r * r * mu * mu + 2.0 * r * h + h * h);
}

// Cloud density at a deck position and normalized height (0 base, 1 top).
// Explicit gradients: the light march runs in non-uniform control flow.
// Cloud textures differ in where they keep the clouds: some in alpha over
// white (Skies .IV), some in colour over painted blue sky at constant alpha
// (Alternate Skies), vanilla in both. Coverage is alpha times "not painted
// sky": cloud is grey or white, the painted sky is clearly bluer than it is red.
float cloudCoverage(vec4 texel)
{
    float blueExcess = texel.b - 0.5 * (texel.r + texel.g);
    return texel.a * (1.0 - smoothstep(0.05, 0.20, blueExcess));
}

float cloudDensity(vec2 deckUV, float height, vec2 gradX, vec2 gradY)
{
    // Every march step reads the same coverage, thresholded at its height:
    // seen at an angle the steps showed as shifted copies of one sharp
    // outline (a zigzag at jutting edges, layers that did not blend). The
    // lower steps, whose outlines are the widest, read a blurrier coverage
    // (up to 4x the footprint at the base), and their thresholds are soft
    // enough to overlap their neighbours. The topmost step (at 0.92) stays
    // sharp, with a crisp threshold: the cloud edges keep their texture there.
    float low = 1.0 - smoothstep(0.1, 0.9, height);
    float blur = 1.0 + 3.0 * low;
    float a = cloudCoverage(textureGrad(diffuseMap, deckUV, gradX * blur, gradY * blur));
    float inside = step(0.0, height) * step(height, 1.0);
    return inside * a * smoothstep(0.0, mix(0.15, 0.35, low), a - height);
}

// Cirrus: a thin sheet far above the deck. Coverage is procedural (value
// noise stretched along the wind into streaks), so it needs no texture and
// does not depend on the weather's cloud texture.
const float CIRRUS_HEIGHT = 8.0; // km above the eye
const float CIRRUS_UV_PER_KM = 0.6; // noise cells per km: about 5 across the zenith
const float CIRRUS_AMOUNT = 0.45; // peak opacity, times the weather's cirrus strength (photos: faint veils)
const float CIRRUS_COVER = 0.4; // envelope noise level where veils begin

float cirrusHash(vec2 p)
{
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float cirrusNoise(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(cirrusHash(i), cirrusHash(i + vec2(1.0, 0.0)), u.x),
        mix(cirrusHash(i + vec2(0.0, 1.0)), cirrusHash(i + vec2(1.0, 1.0)), u.x), u.y);
}

// Octaves fade out once they get finer than a pixel (footprint: the layer's
// UV change per pixel), so the sheet does not shimmer towards the horizon.
float cirrusFbm(vec2 p, float footprint, int octaves)
{
    float sum = 0.0, amplitude = 0.5, scale = 1.0, norm = 0.0;
    for (int i = 0; i < octaves; ++i)
    {
        float fade = 1.0 - smoothstep(0.15, 0.5, footprint * scale);
        sum += amplitude * fade * cirrusNoise(p * scale + float(i) * 17.31);
        norm += amplitude * fade;
        scale *= 2.03;
        amplitude *= 0.5;
    }
    return norm > 0.0 ? sum / norm : 0.5;
}

// Fibres: ridged noise (rounded crests, 1 - |2n - 1|, squared: cubed crests
// read as hairline scratches, a brushed-metal look) over coordinates already
// stretched along the wind. Octaves are sheared alternately so the strands
// fan out instead of running parallel. Octaves finer than a pixel turn into
// their mean rather than vanishing, so distant cirrus keeps its brightness.
float cirrusFibres(vec2 f, float footprint)
{
    float sum = 0.0, amplitude = 0.5, scale = 1.0, norm = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        float fade = 1.0 - smoothstep(0.2, 0.6, footprint * scale);
        float ridge = 1.0 - abs(2.0 * cirrusNoise(f * scale + float(i) * 31.7) - 1.0);
        sum += amplitude * mix(0.45, ridge * ridge, fade);
        norm += amplitude;
        f.x += f.y * ((i & 1) == 0 ? 0.12 : -0.09);
        scale *= 2.3;
        amplitude *= 0.5;
    }
    return sum / norm;
}

// hidden: opacity of the cloud in front of it.
vec4 physicalSkyCirrus(vec3 direction, vec3 local, vec3 skyLight, vec2 scroll, float hidden)
{
    // No cirrus in this weather (uniform, so the derivatives below stay
    // in uniform control flow).
    if (pointShadows.skyClouds2.y <= 0.0)
        return vec4(0.0);
    float mu = max(local.z, 1e-3);
    vec2 p = local.xy * (cloudShellDistance(mu, CIRRUS_HEIGHT) * CIRRUS_UV_PER_KM);
    float footprint = max(length(dFdx(p)), length(dFdy(p)));
    // (After the derivatives.) Nothing shows through thick cloud.
    if (hidden > 0.98)
        return vec4(0.0);
    // The wind runs along the mesh's y axis (the texture scrolls along it).
    p += scroll * 0.6;
    // A broad, slow bend across the wind sweeps the strands into long
    // curves and hooks; a weaker, smaller warp frays them.
    float bend = (cirrusFbm(p * vec2(0.07, 0.05) + 3.1, footprint * 0.07, 3) - 0.5) * 4.0;
    vec2 q = p + vec2(bend, 0.0);
    vec2 warp = vec2(cirrusNoise(q * 0.35), cirrusNoise(q * 0.35 + 7.3)) - 0.5;
    q += warp * vec2(0.35, 0.4);

    // Where cirrus is at all: soft, broad veils, longer along the wind.
    float envelope = smoothstep(CIRRUS_COVER, CIRRUS_COVER + 0.3,
        cirrusFbm(q * vec2(0.28, 0.14), footprint * 0.28, 5));
    // Tufts: denser heads within the veils.
    float tuft = smoothstep(0.5, 0.85, cirrusFbm(q * vec2(0.9, 0.5) + 5.0, footprint * 0.9, 3));
    // Strands, fine across the wind and long along it, modulate the veil's
    // density rather than define its outline (outlines drawn by the strands
    // read as scratches).
    float fibres = cirrusFibres(q * vec2(5.0, 0.35), footprint * 5.0);
    float streak = smoothstep(0.15, 0.75, fibres);
    float density = envelope * mix(0.15, 1.0, streak) * (0.55 + 0.45 * tuft + 0.35 * tuft * streak);
    // Optical depth to opacity, normalised so density 1 gives the full amount.
    const float CIRRUS_THICKNESS = 2.8;
    float alpha = (1.0 - exp(-density * CIRRUS_THICKNESS)) / (1.0 - exp(-CIRRUS_THICKNESS)) * CIRRUS_AMOUNT
        * pointShadows.skyClouds2.y;
    alpha *= smoothstep(0.0, 0.08, local.z);
    if (alpha <= 0.002)
        return vec4(0.0);

    // Ice crystals: thin, so lit almost only by the sun, strongly forwards.
    vec3 sun = normalize(pointShadows.skySun.xyz);
    float cosTheta = dot(direction, sun);
    float phase = (0.6 * skyHenyeyGreenstein(cosTheta, 0.75) + 0.4 * skyHenyeyGreenstein(cosTheta, 0.0)) * 4.0 * SKY_PI;
    // High cirrus stays sunlit a little after sunset.
    float sunVisible = smoothstep(-0.18, 0.0, sun.z);
    vec3 zenith = cloudZenith;
    // Denser parts catch a little more light; thin edges stay translucent.
    vec3 color = zenith * 0.55 + skyLight * phase * sunVisible * (0.45 + 0.35 * clamp(density, 0.0, 1.0));
    return vec4(clamp(color, 0.0, 1.0), alpha);
}

// Cloud phase: a forward lobe (bright towards the sun) and a little
// back-scatter. Light scattered forwards still has to get out through the
// cloud towards the viewer: the forward peak (above the isotropic level)
// fades with the view's optical depth, so thick cloud in front of the sun is
// grey and only thin edges shine (silver linings), instead of the whole sky
// around the sun turning white. Away from the sun nothing changes.
float cloudPhase(float cosTheta, float viewDepth)
{
    float forward = skyHenyeyGreenstein(cosTheta, 0.6) * 4.0 * SKY_PI;
    forward = min(forward, 1.0) + max(forward - 1.0, 0.0) * exp(-0.6 * viewDepth);
    float phase = 0.75 * forward + 0.25 * skyHenyeyGreenstein(cosTheta, -0.2) * 4.0 * SKY_PI;
    // Towards the sun the viewer sees the cloud's unlit side: thick cloud
    // there is backlit and dark.
    float towards = max(cosTheta, 0.0);
    return phase * mix(1.0, exp(-0.7 * viewDepth), towards);
}

// Horizon band: distant clouds seen side-on, baked offline into a panorama
// with six-way light (enhanced/tools/cloudbake/bake_horizon.py; the
// constants match its ELEVATION_MIN/MAX and ATLAS). Lit here from the sun in
// each column's own frame.
const float BAND_ELEVATION_MIN = -1.0; // degrees
const float BAND_ELEVATION_MAX = 20.0;
const float BAND_ROWS = 4.0;

// Light from the column frame's six directions (a: +t -t up down, b: front
// back), weighted by the squared components of the sun direction in it.
float bandLight(vec4 a, vec4 b, vec3 sunColumn)
{
    vec3 positive = max(sunColumn, 0.0);
    vec3 negative = max(-sunColumn, 0.0);
    positive *= positive;
    negative *= negative;
    return positive.x * a.r + negative.x * a.g + positive.z * a.b + negative.z * a.a + positive.y * b.g
        + negative.y * b.r;
}

vec4 physicalSkyBand(vec3 direction, vec3 skyLight)
{
    float strength = pointShadows.skyClouds.w;
    float elevation = degrees(asin(clamp(direction.z, -1.0, 1.0)));
    if (strength <= 0.0 || elevation > BAND_ELEVATION_MAX)
        return vec4(0.0);
    float azimuth = atan(direction.y, direction.x);
    vec2 uv;
    uv.x = azimuth / SKY_PI_2 + pointShadows.skyClouds2.x;
    // Strips stack top to bottom in the image; image row 0 is at v = 0 (a
    // false-colour run showed the band upside down with v = 1 there).
    float rowHeight = 1.0 / BAND_ROWS;
    float within = clamp((BAND_ELEVATION_MAX - elevation) / (BAND_ELEVATION_MAX - BAND_ELEVATION_MIN), 0.0, 1.0);
    float halfTexel = 0.5 / float(textureSize(skyBandA, 0).y);
    within = clamp(within * rowHeight, halfTexel, rowHeight - halfTexel);
    vec2 uvA = vec2(uv.x, pointShadows.skyClouds.x * rowHeight + within);
    vec2 uvB = vec2(uv.x, pointShadows.skyClouds.y * rowHeight + within);
    float blend = pointShadows.skyClouds.z;
    vec4 a = mix(textureLod(skyBandA, uvA, 0.0), textureLod(skyBandA, uvB, 0.0), blend);
    vec4 b = mix(textureLod(skyBandB, uvA, 0.0), textureLod(skyBandB, uvB, 0.0), blend);
    float alpha = b.b * strength * (1.0 - smoothstep(10.0, BAND_ELEVATION_MAX - 1.0, elevation));
    if (alpha <= 0.002)
        return vec4(0.0);

    // The sun in this column's frame: x along increasing azimuth, y away
    // from the viewer, z up.
    vec3 sun = normalize(pointShadows.skySun.xyz);
    vec2 radial = vec2(cos(azimuth), sin(azimuth));
    vec3 sunColumn = vec3(dot(sun.xy, vec2(-radial.y, radial.x)), dot(sun.xy, radial), sun.z);
    float light = bandLight(a, b, sunColumn);
    float sunVisible = smoothstep(-0.12, 0.02, sun.z);
    float cosTheta = dot(direction, sun);
    float phase = cloudPhase(cosTheta, 4.0 * alpha);
    vec3 zenith = cloudZenith;
    vec3 ambient = mix(zenith, skyLight, 0.6) * b.a;
    vec3 color = ambient * 0.7 + skyLight * light * phase * sunVisible * 0.6;
    return vec4(clamp(color, 0.0, 1.0), alpha);
}

vec4 physicalSkyDeck(vec3 direction, vec3 local, vec3 skyLight, vec2 scroll);
vec4 physicalSkyStormDeck(vec3 direction, vec3 local, vec3 skyLight, vec2 scroll, float strength);

// Moonlight on the clouds from Masser and Secunda, placed as
// physicalSkyColor draws them. Each moon's lit share follows its angle from
// the sun (full opposite it); scattered forwards, so cloud near a moon
// brightens most.
vec3 cloudMoonlight(vec3 direction)
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    float fastDay = pointShadows.skyMoons.x;
    float slowDay = pointShadows.skyMoons.y;
    vec2 orbits[2];
    orbits[0] = vec2(fastDay + SKY_PI + 0.1, sin(fastDay) * 0.8); // Secunda
    orbits[1] = vec2(-slowDay - 0.1, sin(slowDay) * 1.1); // Masser
    const float size[2] = float[2](0.4, 1.0);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 2; ++i)
    {
        vec3 moon = vec3(cos(orbits[i].y) * cos(orbits[i].x), cos(orbits[i].y) * sin(orbits[i].x), sin(orbits[i].y));
        float up = smoothstep(0.0, 0.12, moon.z);
        if (up <= 0.0)
            continue;
        float lit = 0.5 * (1.0 - dot(sun, moon));
        float phase = min((0.7 * skyHenyeyGreenstein(dot(direction, moon), 0.6) + 0.3 * skyHenyeyGreenstein(dot(direction, moon), 0.0))
            * 4.0 * SKY_PI, 6.0);
        sum += vec3(0.11, 0.12, 0.15) * (size[i] * lit * up * phase);
    }
    // Moonlight only matters once the sun has set.
    return sum * smoothstep(0.05, -0.1, sun.z);
}

// Crepuscular rays: sunlight through gaps in the deck lighting the air below
// it. Off (SHAFT_STRENGTH 0): a false-colour run showed the few samples per
// view ray land on unrelated parts of the deck (it repeats every 4 km), so
// they averaged into smooth shading, not beams. The beams come from the
// screen-space rays (glowrays.omwfx) with a cloud-aware sky mask instead. Along the view ray, up to where it meets the deck (at most
// SHAFT_DISTANCE), each sample asks how much of the deck lies between it and
// the sun: the deck's coverage where the sun ray from the sample meets the
// deck base, read blurred so the beams are soft. The beams show from any
// side (they need no sun on screen), strongest towards the sun.
const int SHAFT_SAMPLES = 6;
const float SHAFT_DISTANCE = 25.0; // km
const float SHAFT_STRENGTH = 0.0;
const float SHAFT_BLUR_LOD = 2.0;

// x: how much the sky behind stays (shadowed air darkens it), y: the share
// of sunlight scattered towards the viewer by lit air (times the sun colour).
vec2 physicalSkyShafts(vec3 direction, vec3 local, vec2 scroll, vec2 fragCoord)
{
    vec3 sun = normalize(pointShadows.skySun.xyz);
    if (SHAFT_STRENGTH <= 0.0 || sun.z < 0.03 || local.z <= 0.0)
        return vec2(1.0, 0.0);
    vec3 axisX = sunDiffuseColor;
    vec3 axisY = sunSpecularColor;
    vec3 sunLocal = vec3(dot(sun, axisX), dot(sun, axisY), sun.z);
    float mu = max(local.z, 1e-3);
    float rayEnd = min(cloudShellDistance(mu, CLOUD_BASE), SHAFT_DISTANCE);
    // Interleaved gradient noise jitters the samples against banding.
    float jitter = fract(52.9829189 * fract(0.06711056 * fragCoord.x + 0.00583715 * fragCoord.y));
    float lit = 0.0;
    for (int i = 0; i < SHAFT_SAMPLES; ++i)
    {
        float t = (float(i) + jitter) / float(SHAFT_SAMPLES) * rayEnd;
        vec3 p = local * t;
        // Up the sun ray to the deck base (flat over these distances).
        float climb = max(CLOUD_BASE - p.z, 0.0) / sunLocal.z;
        vec2 deckUV = (p.xy + sunLocal.xy * climb) * CLOUD_UV_PER_KM + scroll;
        float coverage = cloudCoverage(textureLod(diffuseMap, deckUV, SHAFT_BLUR_LOD));
        lit += exp(-coverage * CLOUD_THICKNESS * CLOUD_EXTINCTION * 0.7);
    }
    lit /= float(SHAFT_SAMPLES);
    // Averaging along the ray flattens the beams; steepen the lit share back
    // into distinct lit and shadowed bands.
    lit = smoothstep(0.15, 0.85, lit);
    // Rays are seen against the air they cross: more air, more contrast.
    // Haze (VAIO's fog adjustment: rain, fog, low sun) makes them stronger.
    float air = (1.0 - exp(-rayEnd / 8.0)) * SHAFT_STRENGTH * clamp(pointShadows.skyExtra.y * 0.5, 0.3, 1.0);
    float cosTheta = dot(direction, sun);
    // Moderately forward (g 0.5) and capped: a sharper peak washed the sky
    // around the sun out to white.
    float phase = min((0.6 * skyHenyeyGreenstein(cosTheta, 0.5) + 0.4 * skyHenyeyGreenstein(cosTheta, 0.0)) * 4.0 * SKY_PI, 3.0);
    float sunVisible = smoothstep(0.03, 0.12, sun.z);
    return vec2(1.0 - air * (1.0 - lit) * sunVisible, air * lit * phase * 0.2 * sunVisible);
}

// The cloud pass's colour and opacity, before the weather opacity and the
// horizon fade: the deck in front of the cirrus. direction: unit world view
// direction; skyLight: the colour the weather gives the clouds (the vanilla
// cloud tint).
vec4 physicalSkyClouds(vec3 direction, vec3 skyLight, vec2 fragCoord)
{
    vec3 axisX = sunDiffuseColor;
    vec3 axisY = sunSpecularColor;
    vec2 scroll = uv2;
    // Into the mesh's frame, z still up.
    vec3 local = vec3(dot(direction, axisX), dot(direction, axisY), direction.z);
    cloudZenith = physicalSkyBackground(vec3(0.0, 0.0, 1.0), 1.0);
    // Both layers take derivatives: evaluate them in uniform control flow.
    // Storm weather marches the tall storm slab instead (a uniform branch).
    float storm = pointShadows.skyClouds2.z;
    vec4 deck = storm > 0.0 ? physicalSkyStormDeck(direction, local, skyLight, scroll, storm)
                            : physicalSkyDeck(direction, local, skyLight, scroll);
    vec4 cirrus = physicalSkyCirrus(direction, local, skyLight, scroll, deck.a);
    if (local.z <= 0.0)
        return vec4(0.0);
    vec4 band = physicalSkyBand(direction, skyLight);
    // VAIO's sky haze per layer (the caller passes a direction at or above
    // the horizon): full on the deck and the cirrus, partial on the band.
    // Moonlight: thick deck scatters a little of it, thin cirrus and the
    // band's lit edges more.
    vec3 moonlight = cloudMoonlight(direction);
    deck.rgb += moonlight * 0.35;
    band.rgb += moonlight * 0.4;
    cirrus.rgb += moonlight * 0.6;
    float haze = vaioFogAmount(direction, 0.0, 0.0, true);
    vec3 hazeColor = physicalSkyHaze(direction);
    // The storm deck is hazed by the distance to what it shows, like the
    // land (VAIO units: 22 per metre). VAIO's whole-sky haze hid towers a
    // few km away.
    float deckHaze = stormVisibleDistance > 0.0
        ? vaioFogAmount(direction, stormVisibleDistance * 22000.0, 0.0, false) : haze;
    deck.rgb = mix(deck.rgb, hazeColor, deckHaze);
    cirrus.rgb = mix(cirrus.rgb, hazeColor, haze);
    band.rgb = mix(band.rgb, hazeColor, haze * BAND_HAZE);
    // Front to back: the deck, the distant band, the cirrus high above.
    float alpha = 1.0 - (1.0 - deck.a) * (1.0 - band.a) * (1.0 - cirrus.a);
    if (alpha <= 0.0)
        return vec4(0.0);
    vec3 premultiplied = deck.rgb * deck.a + (1.0 - deck.a) * (band.rgb * band.a + (1.0 - band.a) * cirrus.rgb * cirrus.a);
    return vec4(premultiplied / alpha, alpha);
}

// Storm layer: the base of a thunderstorm seen from below. One continuous,
// undulating ceiling (no march: steps through kilometres of dense cloud are
// each opaque, and showed as hard-edged slices), dark under the cells of a
// tileable storm map (bake_storm_map.py: R tower top, G core density, B
// anvil), lit by its relief. Towers in the distance are the horizon band's.
const float STORM_TILE_KM = 40.0; // must match bake_storm_map.py
const float STORM_BASE = 1.1; // km above the eye
const float STORM_RELIEF = 0.55; // km, depth of the undulation

// Height of the cloud base's relief at a deck position (km), 0 hanging lowest
// to 1. Broad swells, then pouches (rounded downwards) that shrink with scale.
float stormRelief(vec2 km, float footprint)
{
    vec2 warp = vec2(cirrusNoise(km * 0.22 + 3.7), cirrusNoise(km * 0.22 + 19.1)) - 0.5;
    vec2 q = km + warp * 2.4;
    float swell = cirrusFbm(q * 0.28, footprint * 0.28, 3);
    float sum = 0.0, amplitude = 0.5, scale = 0.75;
    for (int i = 0; i < 4; ++i)
    {
        float fade = 1.0 - smoothstep(0.15, 0.5, footprint * scale);
        float n = 2.0 * cirrusNoise(q * scale + float(i) * 13.7) - 1.0;
        sum += amplitude * mix(0.35, n * n, fade);
        q += warp * 0.35;
        scale *= 2.2;
        amplitude *= 0.5;
    }
    return clamp(0.55 * swell + 0.6 * sum, 0.0, 1.0);
}

vec4 physicalSkyStormDeck(vec3 direction, vec3 local, vec3 skyLight, vec2 scroll, float strength)
{
    float mu = max(local.z, 1e-3);
    float t = cloudShellDistance(mu, STORM_BASE);
    vec2 km = local.xy * t;
    float footprint = max(length(dFdx(km)), length(dFdy(km)));
    if (local.z <= 0.0)
        return vec4(0.0);
    vec2 drift = scroll / CLOUD_UV_PER_KM;
    // One relief step: look up the base where the ray meets the undulation
    // (less at grazing angles, where the shift would run away).
    float relief = stormRelief(km + drift, footprint);
    float shift = (relief - 0.5) * STORM_RELIEF / max(mu, 0.25);
    km += local.xy * shift;
    relief = stormRelief(km + drift, footprint);
    stormVisibleDistance = t;

    // How much cloud stands above: the storm's cells, spread over a few km.
    float lod = clamp(log2(max(footprint / STORM_TILE_KM * float(textureSize(skyStormMap, 0).x), 1.0)) + 3.0, 0.0, 8.0);
    vec3 cell = textureLod(skyStormMap, (km + drift) / STORM_TILE_KM, lod).rgb;
    float thickness = clamp(0.3 + 0.75 * max(cell.r * 0.6 + cell.g * 0.4, cell.b * 0.5), 0.0, 1.0);
    // Pouches hang lower and hold more water; hollows are thinner.
    thickness = clamp(thickness + (0.5 - relief) * 0.5, 0.0, 1.0);

    vec3 sun = normalize(pointShadows.skySun.xyz);
    vec3 sunLocal = vec3(dot(sun, sunDiffuseColor), dot(sun, sunSpecularColor), sun.z);
    float sunVisible = smoothstep(-0.12, 0.02, sun.z);
    // Relief light: the slope of the base towards the light, which under a
    // storm comes from the brighter sky low around the sun.
    vec2 toSun = sunLocal.xy / max(length(sunLocal.xy), 0.2);
    float ahead = stormRelief(km + drift + toSun * 0.35, footprint);
    float slope = clamp((ahead - relief) * 2.6, -0.45, 0.45);

    // Light through the cloud: little under the cores, some through thin parts.
    float through = exp(-2.2 * thickness);
    float cosTheta = dot(direction, sun);
    vec3 ambient = mix(cloudZenith, skyLight, 0.6);
    vec3 color = ambient * (0.2 + 1.05 * through) * (1.0 + slope);
    color += skyLight * through * min(cloudPhase(cosTheta, 1.5 + 3.0 * thickness), 2.0) * sunVisible * 0.35;
    float alpha = mix(0.8, 0.98, smoothstep(0.1, 0.45, thickness)) * smoothstep(0.0, 0.5, strength);
    return vec4(clamp(color, 0.0, 1.0), alpha);
}

vec4 physicalSkyDeck(vec3 direction, vec3 local, vec3 skyLight, vec2 scroll)
{
    vec3 axisX = sunDiffuseColor;
    vec3 axisY = sunSpecularColor;
    // Below the horizon there is no deck (returned after the derivatives).
    float mu = max(local.z, 1e-3);
    vec2 horizontal = local.xy * CLOUD_UV_PER_KM;

    float tBase = cloudShellDistance(mu, CLOUD_BASE);
    float tTop = cloudShellDistance(mu, CLOUD_BASE + CLOUD_THICKNESS);
    float segment = (tTop - tBase) / float(CLOUD_STEPS);
    float opticalSegment = min(tTop - tBase, CLOUD_MAX_PATH) / float(CLOUD_STEPS);
    // Steps far apart on the texture would alias: blur them by their spacing.
    vec2 baseUV = horizontal * tBase;
    vec2 gradX = dFdx(baseUV);
    vec2 gradY = dFdy(baseUV);
    float stepUV = segment * length(horizontal);
    float footprint = max(max(length(gradX), length(gradY)), 1e-6);
    float blur = clamp(stepUV / footprint, 1.0, 4.0);
    gradX *= blur;
    gradY *= blur;
    if (local.z <= 0.0)
        return vec4(0.0);

    // March the view ray through the slab.
    float opticalDepth = 0.0;
    float weight = 0.0;
    vec2 centroidUV = vec2(0.0);
    float centroidHeight = 0.0;
    for (int i = 0; i < CLOUD_STEPS; ++i)
    {
        float s = (float(i) + 0.5) / float(CLOUD_STEPS);
        float t = mix(tBase, tTop, s);
        // Height above the base along a curved earth.
        float h = sqrt(CLOUD_EARTH_RADIUS * CLOUD_EARTH_RADIUS + t * t + 2.0 * CLOUD_EARTH_RADIUS * t * mu)
            - CLOUD_EARTH_RADIUS - CLOUD_BASE;
        float height = clamp(h / CLOUD_THICKNESS, 0.0, 1.0);
        vec2 deckUV = horizontal * t + scroll;
        float density = cloudDensity(deckUV, height, gradX, gradY);
        // Nearer steps hide farther ones.
        float w = density * exp(-opticalDepth);
        weight += w;
        centroidUV += deckUV * w;
        centroidHeight += height * w;
        opticalDepth += density * opticalSegment * CLOUD_EXTINCTION;
    }
    float alpha = 1.0 - exp(-opticalDepth);
    if (alpha <= 0.002)
        return vec4(0.0);
    centroidUV /= max(weight, 1e-6);
    centroidHeight /= max(weight, 1e-6);

    // Sunlight reaching the visible part of the cloud: march towards the sun.
    vec3 sun = normalize(pointShadows.skySun.xyz);
    vec3 sunLocal = vec3(dot(sun, axisX), dot(sun, axisY), sun.z);
    float lightDepth = 0.0;
    for (int j = 1; j <= CLOUD_LIGHT_STEPS; ++j)
    {
        float l = float(j) * CLOUD_LIGHT_STEP;
        vec2 lightUV = centroidUV + sunLocal.xy * (l * CLOUD_UV_PER_KM);
        float lightHeight = centroidHeight + sunLocal.z * l / CLOUD_THICKNESS;
        lightDepth += cloudDensity(lightUV, lightHeight, gradX, gradY) * CLOUD_LIGHT_STEP * CLOUD_EXTINCTION;
    }
    // Beer's law, with a weaker second octave standing in for light scattered
    // many times inside the cloud.
    float transmittance = max(exp(-lightDepth), 0.3 * exp(-0.25 * lightDepth));
    float sunVisible = smoothstep(-0.12, 0.02, sun.z);

    // Bright rims towards the sun, a little back-scatter away from it.
    float cosTheta = dot(direction, sun);
    float phase = cloudPhase(cosTheta, opticalDepth);
    // Thin edges scatter less light towards the viewer.
    float powder = 1.0 - exp(-2.0 * opticalDepth);

    vec3 zenith = cloudZenith;
    vec3 ambient = mix(zenith, skyLight, 0.6) * mix(1.0, 0.65, 1.0 - centroidHeight);
    vec3 direct = skyLight * transmittance * phase * powder * sunVisible;
    vec3 color = ambient * 0.7 + direct * 0.55;

    if (CLOUD_PAINTED_DETAIL > 0.0)
    {
        // Under full overcast the coverage is uniform and the deck flat; the
        // texture's painted brightness then stands in for thickness. Only
        // where coverage is near full: broken clouds keep their own light.
        vec4 painted = textureGrad(diffuseMap, centroidUV, gradX, gradY);
        float luma = dot(painted.rgb, vec3(0.2126, 0.7152, 0.0722));
        float overcast = smoothstep(0.75, 0.95, cloudCoverage(painted));
        color *= mix(1.0, clamp(0.55 + luma * 0.7, 0.6, 1.3), CLOUD_PAINTED_DETAIL * overcast);
    }
    return vec4(clamp(color, 0.0, 1.0), alpha);
}
#endif
