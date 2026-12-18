#include "meshoptimize.hpp"

#include <meshoptimizer.h>

#include <algorithm>
#include <cstddef>
#include <vector>

namespace RenderAssets
{
    bool optimizeMesh(MeshBuffers& mesh, bool preserveTriangleOrder)
    {
        const std::size_t indexCount = mesh.mIndices.size();
        const std::size_t vertexCount = mesh.mVertices.size();
        if (indexCount < 3 || indexCount % 3 != 0 || vertexCount == 0)
            return false;
        // meshoptimizer asserts on out-of-range indices; never hand it any.
        if (*std::max_element(mesh.mIndices.begin(), mesh.mIndices.end()) >= vertexCount)
            return false;

        if (!preserveTriangleOrder)
        {
            std::vector<std::uint32_t> cacheOrder(indexCount);
            meshopt_optimizeVertexCache(cacheOrder.data(), mesh.mIndices.data(), indexCount, vertexCount);
            static_assert(offsetof(Render::Vertex, mPosition) == 0);
            meshopt_optimizeOverdraw(mesh.mIndices.data(), cacheOrder.data(), indexCount,
                mesh.mVertices.front().mPosition.data(), vertexCount, sizeof(Render::Vertex), MeshOverdrawThreshold);
        }

        std::vector<Render::Vertex> fetchOrder(vertexCount);
        const std::size_t used = meshopt_optimizeVertexFetch(
            fetchOrder.data(), mesh.mIndices.data(), indexCount, mesh.mVertices.data(), vertexCount, sizeof(Render::Vertex));
        // Unreferenced vertices are dropped; the importer never emits any.
        fetchOrder.resize(used);
        mesh.mVertices = std::move(fetchOrder);
        return true;
    }
}
