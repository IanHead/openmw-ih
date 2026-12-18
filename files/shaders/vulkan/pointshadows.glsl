// Omnidirectional point-light shadows. Each shadowed light owns one row of six
// square depth tiles in a shared atlas. Faces follow Render::PointShadowSet and
// the caster matrices built by the frame driver: +X, -X, +Y, -Y, +Z, -Z, each
// with a (right, up, forward) basis where cross(right, up) == -forward.

#include "framestate.glsl"
layout(set = 2, binding = 11) uniform sampler2D pointShadowAtlas;

const vec3 PointFaceForward[6]
    = vec3[6](vec3(1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0), vec3(0, 0, 1), vec3(0, 0, -1));
const vec3 PointFaceUp[6]
    = vec3[6](vec3(0, 0, 1), vec3(0, 0, 1), vec3(0, 0, 1), vec3(0, 0, 1), vec3(0, 1, 0), vec3(0, 1, 0));
const vec3 PointFaceRight[6]
    = vec3[6](vec3(0, -1, 0), vec3(0, 1, 0), vec3(1, 0, 0), vec3(-1, 0, 0), vec3(-1, 0, 0), vec3(1, 0, 0));

// Stored forward zero-to-one depth back to distance along the face axis.
float pointShadowDistance(float depth, float near, float far)
{
    return near / max(1.0 - depth * (far - near) / far, 1e-6);
}

float pointShadowTap(ivec2 texel, ivec2 tileMin, ivec2 tileMax, float near, float far, float reference)
{
    float stored = texelFetch(pointShadowAtlas, clamp(texel, tileMin, tileMax), 0).r;
    return reference <= pointShadowDistance(stored, near, far) ? 1.0 : 0.0;
}

// Visibility of shadow slot i's light at this fragment.
float pointShadowSlot(uint i, vec3 normal)
{
    {
        vec4 light = pointShadows.lights[i];
        float faceSize = pointShadows.parameters.y;
        float near = pointShadows.parameters.z;
        float far = max(light.w, near + 1.0);
        vec3 toFragment = viewPosition - light.xyz;
        float distanceToLight = length(toFragment);
        if (distanceToLight >= far)
            return 1.0;
        // Normal offset of about one and a half texels at this distance.
        float texelWorld = 2.0 * distanceToLight / max(faceSize, 1.0);
        vec3 offset = viewPosition + normal * (1.5 * texelWorld) - light.xyz;
        vec3 d = mat3(pointShadows.viewToWorld) * offset;
        vec3 a = abs(d);
        int face = a.x >= a.y && a.x >= a.z ? (d.x >= 0.0 ? 0 : 1) : a.y >= a.z ? (d.y >= 0.0 ? 2 : 3)
                                                                                : (d.z >= 0.0 ? 4 : 5);
        float axial = dot(d, PointFaceForward[face]);
        if (axial <= near)
            return 1.0;
        vec2 ndc = vec2(dot(d, PointFaceRight[face]), dot(d, PointFaceUp[face])) / axial;
        int size = int(faceSize);
        ivec2 tileMin = ivec2(face * size, int(i) * size);
        ivec2 tileMax = tileMin + ivec2(size - 1);
        vec2 pixel = vec2(tileMin) + clamp(ndc * 0.5 + 0.5, 0.0, 1.0) * faceSize - 0.5;
        float reference = axial * 0.995 - 0.5;
        // Filtered PCF: a rotated 12-tap Vogel disc of bilinear comparisons
        // (one gather each), kept inside this face's tile. Compare in stored
        // depth: invert pointShadowDistance once instead of per texel.
        float referenceDepth = (1.0 - near / max(reference, near)) * far / (far - near);
        float rotation = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(.06711056, .00583715)))) * 6.283185;
        vec2 lo = vec2(tileMin) + 0.5, hi = vec2(tileMax) - 0.5;
        float lit = 0.0;
        for (int tap = 0; tap < 12; ++tap)
        {
            vec2 p = clamp(pixel + vogelDisc(tap, 12, rotation) * 1.75, lo, hi);
            vec2 blend = fract(p);
            vec4 depths = textureGather(pointShadowAtlas, (floor(p) + 1.0) * pointShadows.atlas.xy, 0);
            vec4 visible = step(vec4(referenceDepth), depths);
            lit += mix(mix(visible.w, visible.z, blend.x), mix(visible.x, visible.y, blend.x), blend.y);
        }
        lit /= 12.0;
        return 1.0 - clamp(pointShadows.strength[i >> 2u][i & 3u], 0.0, 1.0) * (1.0 - lit);
    }
}

// Per-draw light lists: find the light's slot by its view-space position.
float pointLightVisibility(vec3 lightPosition, float radius, vec3 normal)
{
    if ((fog.features.x & 16u) == 0u)
        return 1.0;
    uint count = min(min(fog.features.y, uint(pointShadows.parameters.x)), 16u);
    for (uint i = 0u; i < count; ++i)
    {
        vec3 match = lightPosition - pointShadows.lights[i].xyz;
        if (dot(match, match) <= 4.0)
            return pointShadowSlot(i, normal);
    }
    return 1.0;
}

// Clustered lights carry their slot in position.w (slot + 1; 0: unshadowed),
// see Render::ClusteredLightSet: no search of the slots per light and pixel.
float pointLightVisibilityIndexed(float slotCode, vec3 normal)
{
    if ((fog.features.x & 16u) == 0u || slotCode < 0.5)
        return 1.0;
    uint i = uint(slotCode + 0.5) - 1u;
    if (i >= min(min(fog.features.y, uint(pointShadows.parameters.x)), 16u))
        return 1.0;
    return pointShadowSlot(i, normal);
}
