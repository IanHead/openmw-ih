// Clustered point lighting (Render::ClusteredLightSet), the Vulkan port of
// OpenMW's OpenGL clustered lighting: a compute pass (clusterlights.comp)
// bins the frame's view-space lights into screen tiles times logarithmic
// depth slices. Lit draws flagged with ClusteredLightsFlag read their
// cluster's list instead of their per-draw light range.
//
// Layout shared with clusterlights.comp and the backend (96-byte header).
layout(std430, set = 2, binding = 15) readonly buffer ClusterGridBuffer
{
    // View-to-clip rows x, y and w of the grid's projection.
    vec4 clusterRowX;
    vec4 clusterRowY;
    vec4 clusterRowW;
    // x: near, y: far, z: depth slices / log(far / near), w: unused.
    vec4 clusterDepth;
    // xyz: grid size, w: maximum lights per cluster.
    uvec4 clusterGrid;
    // x: first raw (sRGB) light, y: first linear light, z: light count,
    // w: index list capacity.
    uvec4 clusterLights;
    // Per cluster: offset into clusterIndices, light count.
    uvec2 clusterCells[];
};
layout(std430, set = 2, binding = 16) readonly buffer ClusterIndexBuffer
{
    uint clusterIndexCount;
    uint clusterIndices[];
};

// Instance flag (InstanceData::lighting.z), beyond the float-exact range.
const uint ClusteredLightsFlag = 268435456u;

// Returns (offset, count, base, indexed). Light i of the range is
// lights[indexed ? base + clusterIndices[offset + i] : base + offset + i].
uvec4 pointLightRange(uvec4 lighting, vec3 viewPos)
{
    if ((lighting.z & ClusteredLightsFlag) == 0u)
        return uvec4(lighting.x, lighting.y, 0u, 0u);
#ifdef NATIVE_PBR
    uint base = clusterLights.y;
#else
    uint base = clusterLights.x;
#endif
    float depth = -viewPos.z;
    // Point lights fade out completely at the cluster far plane.
    if (depth >= clusterDepth.y)
        return uvec4(0u);
    vec4 position = vec4(viewPos, 1.0);
    float w = dot(clusterRowW, position);
    vec2 ndc = vec2(dot(clusterRowX, position), dot(clusterRowY, position)) / max(w, 1e-6);
    // Off-screen vertices (Gouraud shading) and anything nearer than the
    // first slice lie outside every cluster: test the whole frame list, as
    // per-object lighting would, rather than clamping to an edge cluster.
    if (w <= 1e-6 || depth < clusterDepth.x || any(greaterThan(abs(ndc), vec2(1.0))))
        return uvec4(0u, clusterLights.z, base, 0u);
    uvec3 grid = clusterGrid.xyz;
    uvec2 tile = uvec2(clamp(ivec2((ndc * 0.5 + 0.5) * vec2(grid.xy)), ivec2(0), ivec2(grid.xy) - 1));
    uint slice = uint(clamp(int(log(depth / clusterDepth.x) * clusterDepth.z), 0, int(grid.z) - 1));
    uvec2 cell = clusterCells[tile.x + grid.x * (tile.y + grid.y * slice)];
    return uvec4(cell.x, cell.y, base, 1u);
}

uint pointLightIndex(uvec4 range, uint i)
{
    return range.w != 0u ? range.z + clusterIndices[range.x + i] : range.z + range.x + i;
}

// Clustered lights are bounded by their radius (as with OpenGL clustered
// lighting, classic unbounded falloff is unavailable) and fade out as their
// bounds cross the cluster far plane.
bool pointLightClassic(uvec4 lighting)
{
    return (lighting.z & 2u) != 0u && (lighting.z & ClusteredLightsFlag) == 0u;
}

float pointLightFarFade(uvec4 lighting, vec3 viewPos, float radius)
{
    if ((lighting.z & ClusteredLightsFlag) == 0u || radius <= 0.0)
        return 1.0;
    float x = clamp((-viewPos.z - (clusterDepth.y - radius)) / radius, 0.0, 1.0);
    x = 1.0 - x * x;
    x = 1.0 - x * x;
    return 1.0 - x;
}
