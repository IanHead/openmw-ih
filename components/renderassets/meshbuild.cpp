#include "meshbuild.hpp"

#include "meshoptimize.hpp"
#include "osgstate.hpp"

#include <components/misc/osguservalues.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/terrain/terraindrawable.hpp>

#include <meshoptimizer.h>

#include <osg/BufferObject>
#include <osg/Geometry>
#include <osg/PrimitiveSet>
#include <osg/UserDataContainer>

#include <array>
#include <chrono>
#include <vector>

namespace RenderAssets
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        std::uint64_t elapsed(Clock::time_point start)
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
        }

        bool dynamicVertices(const osg::Geometry& geometry)
        {
            if (geometry.getDataVariance() == osg::Object::DYNAMIC)
                return true;
            const auto* vertices = geometry.getVertexArray();
            const auto* vbo = vertices ? vertices->getVertexBufferObject() : nullptr;
            return vbo && (vbo->getUsage() == GL_DYNAMIC_DRAW_ARB || vbo->getUsage() == GL_STREAM_DRAW_ARB);
        }

        bool hasFileHash(const osg::Node& node)
        {
            const auto* container = node.getUserDataContainer();
            return container && container->getUserObject(Misc::OsgUserValues::sFileHash) != nullptr;
        }

        void hashArray(MeshHasher& hasher, const osg::Array* array)
        {
            if (!array)
            {
                hasher.addValue(std::uint32_t{ 0 });
                return;
            }
            const std::array<std::uint32_t, 7> layout{ 1, static_cast<std::uint32_t>(array->getType()),
                static_cast<std::uint32_t>(array->getDataSize()), static_cast<std::uint32_t>(array->getDataType()),
                static_cast<std::uint32_t>(array->getBinding()), array->getNormalize() ? 1u : 0u,
                static_cast<std::uint32_t>(array->getNumElements()) };
            hasher.addValue(layout);
            if (array->getTotalDataSize() > 0)
                hasher.add(array->getDataPointer(), array->getTotalDataSize());
        }

        template <class Container>
        void hashVector(MeshHasher& hasher, const Container& values)
        {
            hasher.addValue(static_cast<std::uint64_t>(values.size()));
            if (!values.empty())
                hasher.add(values.data(), values.size() * sizeof(values[0]));
        }
    }

    bool staticMeshNeedsScene(const osg::Geometry& geometry)
    {
        // Skinned and morphed render geometries and streamed vertex data
        // keep their source vertex correspondence. Terrain chunks are
        // regenerated procedurally on LOD changes; never reorder or cache them.
        return !(dynamic_cast<const SceneUtil::RigGeometry::RenderGeometry*>(&geometry)
            || dynamic_cast<const Terrain::TerrainDrawable*>(&geometry) || dynamicVertices(geometry));
    }

    StaticMeshTraits classifyStaticMesh(const osg::Geometry& geometry)
    {
        StaticMeshTraits traits;
        if (!staticMeshNeedsScene(geometry))
            return traits;
        traits.mOptimizable = true;

        // Model root (the node carrying the loader's file hash) down to the geometry.
        std::vector<const osg::Node*> path;
        const osg::Node* node = &geometry;
        for (unsigned depth = 0; node && depth < 256; ++depth)
        {
            path.push_back(node);
            if (hasFileHash(*node))
            {
                traits.mAsset = true;
                break;
            }
            node = node->getNumParents() ? node->getParent(0) : nullptr;
        }
        if (!traits.mAsset)
            return traits;

        std::vector<OsgStateView> views;
        views.reserve(path.size());
        const OsgStateView* parent = nullptr;
        for (auto it = path.rbegin(); it != path.rend(); ++it)
        {
            views.emplace_back(parent, (*it)->getStateSet());
            parent = &views.back();
        }
        traits.mPreserveTriangleOrder = (views.back().getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
        traits.mUVUnit = textureUnit(views.back(), "diffuseMap").value_or(0);
        return traits;
    }

    std::array<std::uint32_t, 4> staticMeshKeyFormat()
    {
        return { MeshCacheFormatVersion, MESHOPTIMIZER_VERSION, static_cast<std::uint32_t>(MeshOverdrawThreshold * 1000),
            static_cast<std::uint32_t>(sizeof(Render::Vertex)) };
    }

    std::optional<MeshCacheKey> staticMeshKey(const osg::Geometry& geometry, unsigned uvUnit, std::uint32_t traitBits)
    {
        if (!geometry.getVertexArray() || !OsgImporter::canImportInParallel(geometry, uvUnit))
            return std::nullopt;
        MeshHasher hasher;
        const std::array<std::uint32_t, 6> parameters{ MeshCacheFormatVersion, MESHOPTIMIZER_VERSION,
            static_cast<std::uint32_t>(MeshOverdrawThreshold * 1000), traitBits, uvUnit,
            static_cast<std::uint32_t>(sizeof(Render::Vertex)) };
        hasher.addValue(parameters);
        hashArray(hasher, geometry.getVertexArray());
        hashArray(hasher, geometry.getNormalArray());
        hashArray(hasher, geometry.getColorArray());
        hashArray(hasher, geometry.getTexCoordArray(uvUnit));
        hashArray(hasher, geometry.getTexCoordArray(0));
        hasher.addValue(static_cast<std::uint32_t>(geometry.getNumPrimitiveSets()));
        for (const auto& primitive : geometry.getPrimitiveSetList())
        {
            // The third word was the primitive's instance count, zero for every
            // mesh cached so far. Instance placement is not part of the mesh:
            // each groundcover chunk reuses the entry of its source model.
            const std::array<std::uint32_t, 4> header{ static_cast<std::uint32_t>(primitive->getType()),
                primitive->getMode(), 0u, primitive->getNumIndices() };
            hasher.addValue(header);
            if (const auto* elements = primitive->getDrawElements())
            {
                if (elements->getTotalDataSize() > 0)
                    hasher.add(elements->getDataPointer(), elements->getTotalDataSize());
            }
            else if (const auto* multi = dynamic_cast<const osg::MultiDrawArrays*>(primitive.get()))
            {
                hashVector(hasher, multi->getFirsts());
                hashVector(hasher, multi->getCounts());
            }
            else if (const auto* lengths = dynamic_cast<const osg::DrawArrayLengths*>(primitive.get()))
            {
                hasher.addValue(static_cast<std::int64_t>(lengths->getFirst()));
                hashVector(hasher, lengths->asVector());
            }
            else if (const auto* range = dynamic_cast<const osg::DrawArrays*>(primitive.get()))
            {
                const std::array<std::int64_t, 2> extent{ range->getFirst(), range->getCount() };
                hasher.addValue(extent);
            }
            else
                return std::nullopt;
        }
        return hasher.key();
    }

    std::size_t estimatedTriangles(const osg::Geometry& geometry)
    {
        std::size_t result = 0;
        for (const auto& primitive : geometry.getPrimitiveSetList())
        {
            if (!primitive)
                continue;
            const std::size_t count = primitive->getNumIndices();
            switch (primitive->getMode())
            {
                case GL_TRIANGLES:
                    result += count / 3;
                    break;
                case GL_TRIANGLE_STRIP:
                case GL_TRIANGLE_FAN:
                case GL_POLYGON:
                    result += count > 2 ? count - 2 : 0;
                    break;
                case GL_QUADS:
                    result += count / 2;
                    break;
                case GL_QUAD_STRIP:
                    result += count > 2 ? count - 2 : 0;
                    break;
                default:
                    break;
            }
        }
        return result;
    }

    namespace
    {
        bool worthCaching(const osg::Geometry& geometry, const StaticMeshTraits& traits)
        {
            return traits.mAsset && estimatedTriangles(geometry) >= MinCachedTriangles;
        }
    }

    MeshBuffers StaticMeshBuilder::convert(
        const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits)
    {
        auto start = Clock::now();
        auto mesh = OsgImporter::importMeshBuffers(geometry, uvUnit);
        mCounters.mConvertNanoseconds += elapsed(start);
        ++mCounters.mBuilt;
        if (!traits.mOptimize || mesh.mIndices.empty())
            return mesh;
        const auto vertexCount = mesh.mVertices.size();
        const auto triangles = mesh.mIndices.size() / 3;
        const auto acmrBefore
            = meshopt_analyzeVertexCache(mesh.mIndices.data(), mesh.mIndices.size(), vertexCount, 16, 0, 0).acmr;
        start = Clock::now();
        if (!optimizeMesh(mesh, traits.mPreserveTriangleOrder))
            return mesh;
        mCounters.mOptimizeNanoseconds += elapsed(start);
        ++mCounters.mOptimized;
        const auto acmrAfter = meshopt_analyzeVertexCache(
            mesh.mIndices.data(), mesh.mIndices.size(), mesh.mVertices.size(), 16, 0, 0)
                                   .acmr;
        mCounters.mVerticesBefore += vertexCount;
        mCounters.mVerticesAfter += mesh.mVertices.size();
        mCounters.mOptimizedTriangles += triangles;
        // Weighted by triangle count, so the ratio of sums is the overall ACMR.
        mCounters.mAcmrBeforeMilli += static_cast<std::uint64_t>(acmrBefore * triangles * 1000.0);
        mCounters.mAcmrAfterMilli += static_cast<std::uint64_t>(acmrAfter * triangles * 1000.0);
        return mesh;
    }

    MeshBuffers StaticMeshBuilder::build(const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits)
    {
        std::optional<MeshCacheKey> key;
        if (mCache && worthCaching(geometry, traits))
            key = staticMeshKey(geometry, uvUnit, traits.bits());
        if (key)
        {
            const auto start = Clock::now();
            auto hit = mCache->load(*key);
            mCounters.mCacheLoadNanoseconds += elapsed(start);
            if (hit)
            {
                ++mCounters.mCacheHits;
                return std::move(*hit);
            }
        }
        auto mesh = convert(geometry, uvUnit, traits);
        if (key)
        {
            mCache->store(*key, mesh);
            ++mCounters.mCacheStores;
        }
        return mesh;
    }

    bool StaticMeshBuilder::cached(const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits) const
    {
        if (!mCache || !worthCaching(geometry, traits))
            return true;
        const auto key = staticMeshKey(geometry, uvUnit, traits.bits());
        return !key || mCache->contains(*key);
    }

    std::optional<MeshCacheKey> StaticMeshBuilder::prebuild(
        const osg::Geometry& geometry, unsigned uvUnit, const StaticMeshTraits& traits)
    {
        if (!mCache || !worthCaching(geometry, traits))
            return std::nullopt;
        const auto key = staticMeshKey(geometry, uvUnit, traits.bits());
        if (!key || mCache->contains(*key))
            return key;
        const auto mesh = convert(geometry, uvUnit, traits);
        mCache->store(*key, mesh, true);
        ++mCounters.mCacheStores;
        return key;
    }

    StaticMeshBuildStats StaticMeshBuilder::stats() const
    {
        StaticMeshBuildStats result;
        result.mBuilt = mCounters.mBuilt;
        result.mOptimized = mCounters.mOptimized;
        result.mOptimizeNanoseconds = mCounters.mOptimizeNanoseconds;
        result.mConvertNanoseconds = mCounters.mConvertNanoseconds;
        result.mCacheHits = mCounters.mCacheHits;
        result.mCacheLoadNanoseconds = mCounters.mCacheLoadNanoseconds;
        result.mCacheStores = mCounters.mCacheStores;
        result.mVerticesBefore = mCounters.mVerticesBefore;
        result.mVerticesAfter = mCounters.mVerticesAfter;
        result.mOptimizedTriangles = mCounters.mOptimizedTriangles;
        result.mAcmrBeforeMilli = mCounters.mAcmrBeforeMilli;
        result.mAcmrAfterMilli = mCounters.mAcmrAfterMilli;
        return result;
    }
}
