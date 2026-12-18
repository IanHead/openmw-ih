#include <components/misc/osguservalues.hpp>
#include <components/renderassets/meshbuild.hpp>
#include <components/renderassets/meshcache.hpp>
#include <components/renderassets/meshoptimize.hpp>

#include <gtest/gtest.h>

#include <meshoptimizer.h>

#include <osg/BlendFunc>
#include <osg/BufferObject>
#include <osg/Geometry>
#include <osg/Group>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <tuple>

namespace
{
    using Triangle = std::array<std::array<float, 3>, 3>;

    // A grid whose triangles are emitted in shuffled order: a poor vertex
    // cache and fetch order the optimiser must improve.
    RenderAssets::MeshBuffers shuffledGrid(unsigned size, unsigned seed)
    {
        RenderAssets::MeshBuffers mesh;
        for (unsigned y = 0; y <= size; ++y)
            for (unsigned x = 0; x <= size; ++x)
            {
                Render::Vertex vertex;
                vertex.mPosition = { float(x), float(y), float((x * 7 + y * 3) % 5) };
                vertex.mUV = { x / float(size), y / float(size) };
                vertex.mColor = { std::uint8_t(x), std::uint8_t(y), 7, 255 };
                vertex.mMaskUV = { float(y), float(x) };
                vertex.mNormal = { 0, 0, 1 };
                mesh.mVertices.push_back(vertex);
            }
        std::vector<std::array<std::uint32_t, 3>> triangles;
        for (unsigned y = 0; y < size; ++y)
            for (unsigned x = 0; x < size; ++x)
            {
                const std::uint32_t a = y * (size + 1) + x, b = a + 1, c = a + size + 1, d = c + 1;
                triangles.push_back({ a, b, d });
                triangles.push_back({ a, d, c });
            }
        std::mt19937 random(seed);
        std::shuffle(triangles.begin(), triangles.end(), random);
        for (const auto& triangle : triangles)
            mesh.mIndices.insert(mesh.mIndices.end(), triangle.begin(), triangle.end());
        return mesh;
    }

    // Triangles as full vertex records, so a remap that moved one attribute
    // stream without the others would be visible.
    std::vector<std::vector<std::byte>> triangleRecords(const RenderAssets::MeshBuffers& mesh)
    {
        std::vector<std::vector<std::byte>> result;
        for (std::size_t i = 0; i < mesh.mIndices.size(); i += 3)
        {
            std::vector<std::byte> record(3 * sizeof(Render::Vertex));
            for (std::size_t corner = 0; corner < 3; ++corner)
                std::memcpy(record.data() + corner * sizeof(Render::Vertex), &mesh.mVertices[mesh.mIndices[i + corner]],
                    sizeof(Render::Vertex));
            result.push_back(std::move(record));
        }
        return result;
    }

    // Rotation-invariant triangle identity (winding kept).
    std::vector<std::vector<std::byte>> canonicalTriangles(const RenderAssets::MeshBuffers& mesh)
    {
        auto result = triangleRecords(mesh);
        for (auto& record : result)
        {
            std::vector<std::byte> best = record;
            for (int rotation = 1; rotation < 3; ++rotation)
            {
                std::rotate(record.begin(), record.begin() + sizeof(Render::Vertex), record.end());
                best = std::min(best, record);
            }
            record = best;
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    float acmr(const RenderAssets::MeshBuffers& mesh)
    {
        return meshopt_analyzeVertexCache(mesh.mIndices.data(), mesh.mIndices.size(), mesh.mVertices.size(), 16, 0, 0)
            .acmr;
    }

    std::filesystem::path temporaryDirectory(std::string_view name)
    {
        auto path = std::filesystem::temp_directory_path() / ("openmw-meshcache-test-" + std::string(name));
        std::filesystem::remove_all(path);
        return path;
    }

    osg::ref_ptr<osg::Geometry> assetGeometry(osg::ref_ptr<osg::Group>& root, unsigned seed = 1, unsigned size = 8)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec2Array> uvs = new osg::Vec2Array;
        osg::ref_ptr<osg::DrawElementsUShort> indices = new osg::DrawElementsUShort(GL_TRIANGLES);
        const auto grid = shuffledGrid(size, seed);
        for (const auto& vertex : grid.mVertices)
        {
            positions->push_back({ vertex.mPosition[0], vertex.mPosition[1], vertex.mPosition[2] });
            uvs->push_back({ vertex.mUV[0], vertex.mUV[1] });
        }
        for (const auto index : grid.mIndices)
            indices->push_back(static_cast<unsigned short>(index));
        geometry->setVertexArray(positions);
        geometry->setTexCoordArray(0, uvs);
        geometry->addPrimitiveSet(indices);
        root = new osg::Group;
        root->setUserValue(Misc::OsgUserValues::sFileHash, std::string("hash"));
        osg::ref_ptr<osg::Group> child = new osg::Group;
        root->addChild(child);
        child->addChild(geometry);
        return geometry;
    }

    TEST(RenderMeshOptimize, ImprovesVertexCacheAndKeepsEveryTriangleWithAllAttributes)
    {
        auto mesh = shuffledGrid(32, 3);
        const auto before = canonicalTriangles(mesh);
        const float acmrBefore = acmr(mesh);
        ASSERT_TRUE(RenderAssets::optimizeMesh(mesh, false));
        EXPECT_EQ(canonicalTriangles(mesh), before);
        EXPECT_LT(acmr(mesh), acmrBefore * 0.75f);
        // Vertex fetch order: first use order of the index buffer.
        std::uint32_t next = 0;
        for (const auto index : mesh.mIndices)
        {
            ASSERT_LE(index, next);
            if (index == next)
                ++next;
        }
        EXPECT_EQ(next, mesh.mVertices.size());
    }

    TEST(RenderMeshOptimize, IsDeterministic)
    {
        auto a = shuffledGrid(24, 9);
        auto b = shuffledGrid(24, 9);
        ASSERT_TRUE(RenderAssets::optimizeMesh(a, false));
        ASSERT_TRUE(RenderAssets::optimizeMesh(b, false));
        EXPECT_EQ(a.mIndices, b.mIndices);
        ASSERT_EQ(a.mVertices.size(), b.mVertices.size());
        EXPECT_EQ(std::memcmp(a.mVertices.data(), b.mVertices.data(), a.mVertices.size() * sizeof(Render::Vertex)), 0);
    }

    TEST(RenderMeshOptimize, PreservedTriangleOrderOnlyReordersVertices)
    {
        auto mesh = shuffledGrid(16, 5);
        const auto before = triangleRecords(mesh);
        ASSERT_TRUE(RenderAssets::optimizeMesh(mesh, true));
        EXPECT_EQ(triangleRecords(mesh), before);
    }

    TEST(RenderMeshOptimize, RejectsInvalidTriangleLists)
    {
        RenderAssets::MeshBuffers mesh = shuffledGrid(2, 1);
        mesh.mIndices.pop_back();
        const auto copy = mesh.mIndices;
        EXPECT_FALSE(RenderAssets::optimizeMesh(mesh, false));
        EXPECT_EQ(mesh.mIndices, copy);
        mesh.mIndices = { 0, 1, 999 };
        EXPECT_FALSE(RenderAssets::optimizeMesh(mesh, false));
    }

    TEST(RenderMeshCache, EntriesRoundTripAndRejectCorruptionAndForeignKeys)
    {
        const auto mesh = shuffledGrid(4, 2);
        const RenderAssets::MeshCacheKey key{ { 1, 2 } };
        auto bytes = RenderAssets::MeshDiskCache::encode(key, mesh);
        const auto decoded = RenderAssets::MeshDiskCache::decode(key, bytes);
        ASSERT_TRUE(decoded);
        EXPECT_EQ(decoded->mIndices, mesh.mIndices);
        EXPECT_EQ(std::memcmp(decoded->mVertices.data(), mesh.mVertices.data(),
                      mesh.mVertices.size() * sizeof(Render::Vertex)),
            0);
        EXPECT_FALSE(RenderAssets::MeshDiskCache::decode({ { 1, 3 } }, bytes));
        for (const std::size_t offset : { std::size_t{ 3 }, std::size_t{ 70 }, bytes.size() - 1 })
        {
            auto damaged = bytes;
            damaged[offset] ^= std::byte{ 0x10 };
            EXPECT_FALSE(RenderAssets::MeshDiskCache::decode(key, damaged)) << offset;
        }
        bytes.pop_back();
        EXPECT_FALSE(RenderAssets::MeshDiskCache::decode(key, bytes));
        EXPECT_EQ(RenderAssets::MeshCacheKey::parse(key.name()), key);
    }

    TEST(RenderMeshCache, StoresLoadsAndDropsCorruptFiles)
    {
        const auto directory = temporaryDirectory("store");
        const auto mesh = shuffledGrid(4, 2);
        const RenderAssets::MeshCacheKey key{ { 0xabcdef, 42 } };
        {
            // Single-file storage (no pack): exercises per-file corruption handling.
            RenderAssets::MeshDiskCache cache(directory, 1 << 20, 0);
            EXPECT_FALSE(cache.load(key));
            cache.store(key, mesh);
            cache.flush();
            EXPECT_TRUE(cache.contains(key));
            const auto loaded = cache.load(key);
            ASSERT_TRUE(loaded);
            EXPECT_EQ(loaded->mIndices, mesh.mIndices);
            const auto stats = cache.stats();
            EXPECT_EQ(stats.mWrites, 1u);
            EXPECT_EQ(stats.mHits, 1u);
            EXPECT_EQ(stats.mMisses, 1u);
        }
        {
            // A new session indexes the existing entry, then sees it damaged.
            const auto file = directory / (key.name() + RenderAssets::MeshDiskCache::Extension);
            ASSERT_TRUE(std::filesystem::exists(file));
            {
                std::fstream stream(file, std::ios::in | std::ios::out | std::ios::binary);
                stream.seekp(100);
                stream.put('\x7f');
            }
            RenderAssets::MeshDiskCache cache(directory, 1 << 20, 0);
            cache.waitIndexed();
            EXPECT_EQ(cache.stats().mEntries, 1u);
            EXPECT_FALSE(cache.load(key));
            cache.flush();
            EXPECT_EQ(cache.stats().mCorrupt, 1u);
            EXPECT_FALSE(std::filesystem::exists(file));
            EXPECT_EQ(cache.stats().mEntries, 0u);
        }
        std::filesystem::remove_all(directory);
    }

    TEST(RenderMeshCache, EvictsLeastRecentlyUsedEntriesOverCapacity)
    {
        const auto directory = temporaryDirectory("evict");
        const auto mesh = shuffledGrid(16, 2);
        const auto entrySize = RenderAssets::MeshDiskCache::encode({}, mesh).size();
        // Single-file storage (no pack): LRU eviction applies to single files.
        RenderAssets::MeshDiskCache cache(directory, entrySize * 4 + entrySize / 2, 0);
        for (std::uint64_t i = 0; i < 4; ++i)
        {
            cache.store({ { i, 0 } }, mesh);
            cache.flush();
        }
        // Touch the oldest entry so it becomes the most recent.
        ASSERT_TRUE(cache.load({ { 0, 0 } }));
        cache.flush();
        cache.store({ { 4, 0 } }, mesh);
        cache.flush();
        const auto stats = cache.stats();
        EXPECT_GE(stats.mEvictions, 1u);
        EXPECT_LE(stats.mBytes, entrySize * 4 + entrySize / 2);
        EXPECT_TRUE(cache.contains({ { 0, 0 } }));
        EXPECT_TRUE(cache.contains({ { 4, 0 } }));
        EXPECT_FALSE(cache.contains({ { 1, 0 } }));
        std::filesystem::remove_all(directory);
    }

    TEST(RenderMeshBuild, ClassifiesAssetDynamicAndBlendedGeometry)
    {
        osg::ref_ptr<osg::Group> root;
        auto geometry = assetGeometry(root);
        auto traits = RenderAssets::classifyStaticMesh(*geometry);
        EXPECT_TRUE(traits.mOptimizable);
        EXPECT_TRUE(traits.mAsset);
        EXPECT_FALSE(traits.mPreserveTriangleOrder);

        root->getChild(0)->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
        EXPECT_TRUE(RenderAssets::classifyStaticMesh(*geometry).mPreserveTriangleOrder);

        osg::ref_ptr<osg::Geometry> loose = new osg::Geometry(*geometry, osg::CopyOp::SHALLOW_COPY);
        EXPECT_FALSE(RenderAssets::classifyStaticMesh(*loose).mAsset);

        geometry->setDataVariance(osg::Object::DYNAMIC);
        EXPECT_FALSE(RenderAssets::classifyStaticMesh(*geometry).mOptimizable);
    }

    TEST(RenderMeshBuild, ContentKeysFollowSourceDataAndParameters)
    {
        osg::ref_ptr<osg::Group> rootA, rootB;
        auto a = assetGeometry(rootA, 1);
        auto b = assetGeometry(rootB, 1);
        const auto keyA = RenderAssets::staticMeshKey(*a, 0, 1);
        ASSERT_TRUE(keyA);
        EXPECT_EQ(RenderAssets::staticMeshKey(*b, 0, 1), keyA);
        EXPECT_NE(RenderAssets::staticMeshKey(*a, 0, 0), keyA);
        EXPECT_NE(RenderAssets::staticMeshKey(*a, 1, 1), keyA);
        auto& positions = static_cast<osg::Vec3Array&>(*b->getVertexArray());
        positions[0].x() += 0.5f;
        EXPECT_NE(RenderAssets::staticMeshKey(*b, 0, 1), keyA);
    }

    TEST(RenderMeshBuild, SecondBuildComesFromTheDiskCache)
    {
        const auto directory = temporaryDirectory("build");
        osg::ref_ptr<osg::Group> root;
        // 48 x 48 quads: 4608 triangles, above MinCachedTriangles.
        auto geometry = assetGeometry(root, 1, 48);
        ASSERT_GE(RenderAssets::estimatedTriangles(*geometry), RenderAssets::MinCachedTriangles);
        auto traits = RenderAssets::classifyStaticMesh(*geometry);
        traits.mOptimize = true;
        RenderAssets::MeshBuffers first;
        {
            RenderAssets::StaticMeshBuilder builder;
            builder.setCache(std::make_shared<RenderAssets::MeshDiskCache>(directory, 1 << 20));
            first = builder.build(*geometry, 0, traits);
            builder.cache()->flush();
            EXPECT_EQ(builder.stats().mOptimized, 1u);
            EXPECT_EQ(builder.stats().mCacheStores, 1u);
            EXPECT_TRUE(builder.cached(*geometry, 0, traits));
        }
        RenderAssets::StaticMeshBuilder builder;
        builder.setCache(std::make_shared<RenderAssets::MeshDiskCache>(directory, 1 << 20));
        const auto second = builder.build(*geometry, 0, traits);
        EXPECT_EQ(builder.stats().mCacheHits, 1u);
        EXPECT_EQ(builder.stats().mBuilt, 0u);
        EXPECT_EQ(second.mIndices, first.mIndices);
        ASSERT_EQ(second.mVertices.size(), first.mVertices.size());
        EXPECT_EQ(std::memcmp(second.mVertices.data(), first.mVertices.data(),
                      first.mVertices.size() * sizeof(Render::Vertex)),
            0);
        // The optimised conversion keeps the importer's triangles.
        const auto plain = RenderAssets::OsgImporter::importMeshBuffers(*geometry, 0);
        EXPECT_EQ(canonicalTriangles(second), canonicalTriangles(plain));
        builder.cache()->flush();
        std::filesystem::remove_all(directory);
    }

    TEST(RenderMeshBuild, SmallMeshesGoToThePack)
    {
        const auto directory = temporaryDirectory("small");
        osg::ref_ptr<osg::Group> root;
        auto geometry = assetGeometry(root);
        auto traits = RenderAssets::classifyStaticMesh(*geometry);
        traits.mOptimize = true;
        RenderAssets::MeshBuffers first;
        {
            RenderAssets::StaticMeshBuilder builder;
            builder.setCache(std::make_shared<RenderAssets::MeshDiskCache>(directory, 1 << 20));
            first = builder.build(*geometry, 0, traits);
            builder.cache()->flush();
            EXPECT_EQ(builder.stats().mOptimized, 1u);
            EXPECT_EQ(builder.stats().mCacheStores, 1u);
            EXPECT_EQ(builder.cache()->stats().mWrites, 1u);
            EXPECT_TRUE(builder.cached(*geometry, 0, traits));
        }
        EXPECT_TRUE(std::filesystem::is_regular_file(directory / RenderAssets::MeshDiskCache::PackName));
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            EXPECT_NE(entry.path().extension(), RenderAssets::MeshDiskCache::Extension);
        RenderAssets::StaticMeshBuilder builder;
        builder.setCache(std::make_shared<RenderAssets::MeshDiskCache>(directory, 1 << 20));
        builder.cache()->waitIndexed();
        const auto second = builder.build(*geometry, 0, traits);
        EXPECT_EQ(builder.stats().mCacheHits, 1u);
        EXPECT_EQ(builder.stats().mBuilt, 0u);
        EXPECT_EQ(second.mIndices, first.mIndices);
        builder.cache()->flush();
        builder.setCache(nullptr);
        std::filesystem::remove_all(directory);
    }
}