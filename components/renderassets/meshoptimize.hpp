#ifndef OPENMW_COMPONENTS_RENDERASSETS_MESHOPTIMIZE_H
#define OPENMW_COMPONENTS_RENDERASSETS_MESHOPTIMIZE_H

#include "osgimporter.hpp"

namespace RenderAssets
{
    // meshopt_optimizeOverdraw may make the vertex cache hit rate up to this
    // factor worse in exchange for fewer overdrawn pixels.
    inline constexpr float MeshOverdrawThreshold = 1.05f;

    // Reorders a converted, indexed triangle list in place for the GPU:
    // triangles for the post-transform vertex cache (meshopt_optimizeVertexCache),
    // then for overdraw (meshopt_optimizeOverdraw), then vertices for fetch
    // locality (meshopt_optimizeVertexFetch). Render::Vertex is one interleaved
    // stream, so the vertex remap moves every attribute together.
    //
    // preserveTriangleOrder keeps the authored triangle order and only
    // reorders vertices. Blended meshes need it: their result depends on the
    // order in which their own triangles are drawn.
    //
    // Deterministic: the same input always produces the same output.
    // Returns false and leaves the mesh untouched if it is not a valid
    // triangle list. Callers must not use it for meshes whose vertices are
    // addressed by source index elsewhere (skins, morph targets, streams).
    bool optimizeMesh(MeshBuffers& mesh, bool preserveTriangleOrder);
}

#endif
