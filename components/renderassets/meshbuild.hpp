#ifndef OPENMW_COMPONENTS_RENDERASSETS_MESHBUILD_H
#define OPENMW_COMPONENTS_RENDERASSETS_MESHBUILD_H

#include "meshcache.hpp"
#include "osgimporter.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>

namespace osg
{
    class Geometry;
    class Node;
}

namespace RenderAssets
{
    // How the Vulkan renderer may treat one static osg::Geometry. Callers only
    // ask for geometry that already takes the static (non-streamed) path.
    struct StaticMeshTraits
    {
        // Vertex order is private to the GPU mesh: not skinned, not morphed,
        // not dynamic. meshoptimizer may reorder it.
        bool mOptimizable = false;
        // Loaded from an asset file (a node above it carries the file hash),
        // not procedural, merged or generated: eligible for the disk cache.
        bool mAsset = false;
        // Blending is enabled somewhere between the model root and the
        // geometry; triangle order must be kept.
        bool mPreserveTriangleOrder = false;
        // Diffuse texture unit resolved within the model (pre-build only; the
        // renderer passes the unit it resolved from the full render state).
        unsigned mUVUnit = 0;
        // Resolved by the caller: mOptimizable and the optimisation setting.
        bool mOptimize = false;

        // Folded into in-memory sharing keys and disk cache keys.
        std::uint32_t bits() const { return (mOptimize ? 1u : 0u) | (mPreserveTriangleOrder ? 2u : 0u); }
    };

    // Walks the geometry's first-parent chain up to the model root (owner
    // thread; the scene graph must not be modified concurrently). Geometry
    // without a file-hash ancestor (object paging merges, water, debug and
    // other generated meshes) is not an asset: neither optimised nor cached.
    StaticMeshTraits classifyStaticMesh(const osg::Geometry& geometry);
    // False: classifyStaticMesh decides from the geometry alone. True: it
    // walks the scene graph above the geometry (parents and their state
    // sets), which only the thread that owns the scene may do.
    bool staticMeshNeedsScene(const osg::Geometry& geometry);

    // Content hash of everything importMeshBuffers() reads (positions,
    // normals, colours, both UV channels, bindings and primitive sets), plus
    // the conversion parameters and format versions. No value for custom
    // array/primitive types, whose bytes cannot be read generically.
    std::optional<MeshCacheKey> staticMeshKey(const osg::Geometry& geometry, unsigned uvUnit, std::uint32_t traitBits);
    // The build-wide inputs of staticMeshKey(): entry format, optimiser
    // version and threshold, vertex layout. Records of which keys a model
    // produces (the pre-build manifest) are only valid for the same values.
    std::array<std::uint32_t, 4> staticMeshKeyFormat();

    // Every optimised asset mesh is kept, so a mesh is only ever optimised
    // once. Large meshes get their own file; small ones go to the cache's
    // single pack file, where a hit is one read from an open file.
    inline constexpr std::size_t MinCachedTriangles = 1;
    // Triangle count implied by the primitive sets, before degenerate
    // triangles are dropped; deterministic for the same source geometry.
    std::size_t estimatedTriangles(const osg::Geometry& geometry);

    struct StaticMeshBuildStats
    {
        std::uint64_t mBuilt = 0;
        std::uint64_t mOptimized = 0;
        std::uint64_t mOptimizeNanoseconds = 0;
        std::uint64_t mConvertNanoseconds = 0;
        std::uint64_t mCacheHits = 0;
        std::uint64_t mCacheLoadNanoseconds = 0;
        std::uint64_t mCacheStores = 0;
        std::uint64_t mVerticesBefore = 0;
        std::uint64_t mVerticesAfter = 0;
        std::uint64_t mOptimizedTriangles = 0;
        // Post-transform vertex cache misses (16-entry FIFO model) over all
        // optimised meshes, times 1000; divide by mOptimizedTriangles for ACMR.
        std::uint64_t mAcmrBeforeMilli = 0;
        std::uint64_t mAcmrAfterMilli = 0;
    };

    // Converts static geometry into Vulkan mesh buffers: disk cache lookup,
    // else importMeshBuffers() + optimizeMesh() + queued cache write.
    // build() is thread-safe for independent geometries; it performs no GPU
    // or backend calls, so the startup pre-build can run it without a device.
    class StaticMeshBuilder
    {
    public:
        StaticMeshBuilder() = default;
        void setCache(std::shared_ptr<MeshDiskCache> cache) { mCache = std::move(cache); }
        const std::shared_ptr<MeshDiskCache>& cache() const { return mCache; }

        MeshBuffers build(const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits);
        // Pre-build: whether build() would hit the cache (or the mesh is not cacheable).
        bool cached(const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits) const;
        // Pre-build: if the mesh is cacheable and missing, convert, optimise
        // and queue its write (waiting for queue space instead of dropping).
        // Returns the entry key, or nothing if the mesh is not cacheable.
        std::optional<MeshCacheKey> prebuild(
            const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits);

        StaticMeshBuildStats stats() const;

    private:
        MeshBuffers convert(const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits);

        std::shared_ptr<MeshDiskCache> mCache;
        struct Counters
        {
            std::atomic<std::uint64_t> mBuilt{ 0 }, mOptimized{ 0 }, mOptimizeNanoseconds{ 0 },
                mConvertNanoseconds{ 0 }, mCacheHits{ 0 }, mCacheLoadNanoseconds{ 0 }, mCacheStores{ 0 },
                mVerticesBefore{ 0 }, mVerticesAfter{ 0 }, mOptimizedTriangles{ 0 }, mAcmrBeforeMilli{ 0 },
                mAcmrAfterMilli{ 0 };
        } mCounters;
    };
}

#endif
