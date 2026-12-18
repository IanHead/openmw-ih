// Screen-space reflections for the water surface (basic.frag, surfaceShader 1).
//
// Rays are traced through the opaque depth snapshot taken just before the
// first water draw and shade from the matching colour snapshot. Both are
// full-size images of the pass's attachments, addressed with texelFetch in
// framebuffer pixels exactly like the existing gl_FragCoord depth lookup, so
// negative-height window viewports and FSR's bottom-left render region need
// no special cases.
//
// No projection matrix is needed: for any perspective projection both
// view.xy / -view.z and clip.xy / clip.w are exactly affine in framebuffer
// pixels, so their screen derivatives recover the mapping (including the
// viewport flip, offset and FSR jitter) at every fragment.
//
// Requires before inclusion: opaqueWaterDepth and waterSceneColor samplers.

const int WaterSsrSteps = 32;
const int WaterSsrRefinements = 5;
// Rays longer than this (world units) are treated as misses.
const float WaterSsrMaxDistance = 40000.0;

struct WaterSsrFrame
{
    // pixel = viewXY / -viewZ * scale + offset
    vec2 scale;
    vec2 offset;
    // Framebuffer pixels covered by this view's viewport (clip -1..1).
    vec2 low;
    vec2 high;
    bool valid;
};

// Must run in uniform control flow (screen derivatives).
WaterSsrFrame waterSsrFrame(vec3 viewPosition, vec4 clipPosition)
{
    WaterSsrFrame frame;
    vec2 projected = viewPosition.xy / max(-viewPosition.z, 1e-6);
    vec2 ndc = clipPosition.xy / clipPosition.w;
    vec2 projectedStep = vec2(dFdx(projected.x), dFdy(projected.y));
    vec2 ndcStep = vec2(dFdx(ndc.x), dFdy(ndc.y));
    frame.valid = all(greaterThan(abs(projectedStep), vec2(1e-9))) && all(greaterThan(abs(ndcStep), vec2(1e-9)))
        && viewPosition.z < 0.0 && clipPosition.w > 0.0;
    projectedStep = frame.valid ? projectedStep : vec2(1.0);
    ndcStep = frame.valid ? ndcStep : vec2(1.0);
    frame.scale = 1.0 / projectedStep;
    frame.offset = gl_FragCoord.xy - projected * frame.scale;
    vec2 first = gl_FragCoord.xy + (vec2(-1.0) - ndc) / ndcStep;
    vec2 last = gl_FragCoord.xy + (vec2(1.0) - ndc) / ndcStep;
    vec2 size = vec2(textureSize(opaqueWaterDepth, 0));
    frame.low = clamp(min(first, last), vec2(0.0), size);
    frame.high = clamp(max(first, last), vec2(0.0), size);
    return frame;
}

float waterSsrDistance(float depth, vec4 coefficients, bool reversedDepth)
{
    bool geometry = reversedDepth ? depth > 0.0 : depth < 1.0;
    float denominator = depth * coefficients.z - coefficients.x;
    if (!geometry || abs(denominator) < 1e-8)
        return 1e30;
    return abs((coefficients.y - depth * coefficients.w) / denominator);
}

float waterSsrNoise(vec2 pixel)
{
    // Interleaved gradient noise: hides step banding, resolved by FSR/TAA.
    return fract(52.9829189 * fract(dot(pixel, vec2(.06711056, .00583715))));
}

// rgb: reflected colour; a: confidence (0 = use the fallback).
// depthCoefficients: rational view-distance coefficients of this draw's depth.
// allowSky: rays that leave through sky pixels reflect that sky colour.
vec4 waterScreenReflection(WaterSsrFrame frame, vec3 origin, vec3 direction, vec4 depthCoefficients,
    bool reversedDepth, bool allowSky)
{
    // A 1x1 colour binding means no snapshot could be taken for this pass.
    if (!frame.valid || textureSize(waterSceneColor, 0).x <= 1)
        return vec4(0.0);
    // Rays toward the camera leave the snapshot's view quickly and have no
    // information behind the visible surfaces; fade them out early.
    float towardCamera = 1.0 - smoothstep(0.15, 0.55, direction.z);
    if (towardCamera <= 0.0)
        return vec4(0.0);

    // Stop the ray just in front of the near plane.
    float rayLength = WaterSsrMaxDistance;
    const float nearLimit = 4.0;
    if (direction.z > 1e-5)
        rayLength = min(rayLength, (-nearLimit - origin.z) / direction.z);
    if (rayLength <= 1.0)
        return vec4(0.0);
    vec3 end = origin + direction * rayLength;

    float startInverse = 1.0 / -origin.z;
    float endInverse = 1.0 / -end.z;
    vec2 startPixel = gl_FragCoord.xy;
    vec2 endPixel = end.xy * endInverse * frame.scale + frame.offset;

    // Clip the screen-space segment to the viewport rectangle.
    vec2 delta = endPixel - startPixel;
    float exitParameter = 1.0;
    for (int axis = 0; axis < 2; ++axis)
    {
        if (delta[axis] > 1e-4)
            exitParameter = min(exitParameter, (frame.high[axis] - 0.5 - startPixel[axis]) / delta[axis]);
        else if (delta[axis] < -1e-4)
            exitParameter = min(exitParameter, (frame.low[axis] + 0.5 - startPixel[axis]) / delta[axis]);
    }
    exitParameter = clamp(exitParameter, 0.0, 1.0);
    if (length(delta) * exitParameter < 2.0)
        return vec4(0.0);

    float jitter = waterSsrNoise(gl_FragCoord.xy);
    float previous = 0.0;
    float previousDistance = -origin.z;
    bool hit = false;
    bool behind = false;
    float lastDepth = 0.0;
    vec2 lastPixel = startPixel;
    float hitParameter = 0.0;
    for (int i = 0; i < WaterSsrSteps; ++i)
    {
        // Growing stride: dense near the origin, where contacts matter most.
        float fraction = (float(i) + jitter) / float(WaterSsrSteps);
        float parameter = max(exitParameter * fraction * fraction, previous + 1e-4);
        parameter = min(parameter, exitParameter);
        vec2 pixel = startPixel + delta * parameter;
        float rayDistance = 1.0 / mix(startInverse, endInverse, parameter);
        float depth = texelFetch(opaqueWaterDepth, ivec2(pixel), 0).r;
        float sceneDistance = waterSsrDistance(depth, depthCoefficients, reversedDepth);
        lastDepth = depth;
        lastPixel = pixel;
        if (rayDistance > sceneDistance)
        {
            // Accept only hits within a thickness that covers this step's
            // depth range; anything deeper is the ray passing behind a thin
            // object, which is not a reflection of its front face.
            float thickness = max(abs(rayDistance - previousDistance) * 1.5, 24.0 + rayDistance * 0.02);
            if (rayDistance - sceneDistance < thickness)
            {
                hit = true;
                hitParameter = parameter;
                break;
            }
            behind = true;
        }
        previous = parameter;
        previousDistance = rayDistance;
    }

    if (!hit)
    {
        // Rays leaving through the sky (no geometry at the last sample) can
        // still reflect the sky drawn there when no planar fallback exists.
        bool sky = reversedDepth ? lastDepth <= 0.0 : lastDepth >= 1.0;
        if (allowSky && sky && !behind)
            return vec4(texelFetch(waterSceneColor, ivec2(lastPixel), 0).rgb, towardCamera);
        return vec4(0.0);
    }

    // Binary refinement between the last miss and the first hit.
    float low = previous;
    float high = hitParameter;
    for (int i = 0; i < WaterSsrRefinements; ++i)
    {
        float middle = 0.5 * (low + high);
        vec2 pixel = startPixel + delta * middle;
        float rayDistance = 1.0 / mix(startInverse, endInverse, middle);
        float depth = texelFetch(opaqueWaterDepth, ivec2(pixel), 0).r;
        if (rayDistance > waterSsrDistance(depth, depthCoefficients, reversedDepth))
            high = middle;
        else
            low = middle;
    }
    vec2 hitPixel = startPixel + delta * high;
    vec3 color = texelFetch(waterSceneColor, ivec2(hitPixel), 0).rgb;

    // Fade near the viewport edges, where the trace runs out of information.
    vec2 extent = max(frame.high - frame.low, vec2(1.0));
    vec2 border = min(hitPixel - frame.low, frame.high - hitPixel) / extent;
    float edge = smoothstep(0.0, 0.08, min(border.x, border.y));
    // Fade towards the maximum ray length (not the screen exit).
    float travelled = high;
    float lengthFade = 1.0 - smoothstep(0.7, 1.0, travelled);
    return vec4(color, edge * lengthFade * towardCamera);
}
