// Opt-in measurement of the Vulkan mesh pre-build workload against real game
// data. Skipped unless OPENMW_MESH_BENCH_DATA names a data directory; every
// *.bsa in it and the directory itself are mounted read-only. Loads every
// NIF under meshes/ (an upper bound of the content-referenced set), then
// converts, optimises and caches its static meshes into a temporary
// directory on the same thread count the pre-build uses. The shader visitor
// and SceneUtil::Optimizer passes of SceneManager are not included.
#include <components/nifosg/nifloader.hpp>
#include <components/renderassets/meshbuild.hpp>
#include <components/renderassets/meshoptimize.hpp>
#include <components/resource/bgsmfilemanager.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/niffilemanager.hpp>
#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/filesystemarchive.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include <gtest/gtest.h>

#include <osg/Geometry>
#include <osg/NodeVisitor>

#include <algorithm>
#include <atomic>
#include <bit>
#include <map>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>

namespace
{
    class Collector : public osg::NodeVisitor
    {
    public:
        Collector()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }
        void apply(osg::Drawable& drawable) override
        {
            if (const auto* geometry = drawable.asGeometry())
                mGeometries.push_back(geometry);
        }
        std::vector<const osg::Geometry*> mGeometries;
    };

    TEST(RenderMeshPrebuildBench, VanillaDataWorkload)
    {
        const char* data = std::getenv("OPENMW_MESH_BENCH_DATA");
        if (!data)
            GTEST_SKIP() << "set OPENMW_MESH_BENCH_DATA to a Morrowind Data Files directory";
        const std::filesystem::path root(data);
        VFS::Manager vfs;
        for (const auto& entry : std::filesystem::directory_iterator(root))
            if (entry.path().extension() == ".bsa" || entry.path().extension() == ".BSA")
                vfs.addArchive(VFS::makeBsaArchive(entry.path(), nullptr));
        vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(root));
        vfs.buildIndex();

        std::vector<VFS::Path::Normalized> models;
        for (const auto& path : vfs.getRecursiveDirectoryIterator("meshes/"))
            if (path.value().ends_with(".nif"))
                models.push_back(path);
        ASSERT_FALSE(models.empty());

        Resource::ImageManager images(&vfs, 0);
        Resource::BgsmFileManager materials(&vfs, 0);
        Resource::NifFileManager nifs(&vfs, nullptr);
        const auto directory = std::filesystem::temp_directory_path() / "openmw-mesh-prebuild-bench";
        std::filesystem::remove_all(directory);
        RenderAssets::StaticMeshBuilder builder;
        builder.setCache(std::make_shared<RenderAssets::MeshDiskCache>(directory, 4096ull << 20));

        std::atomic<std::size_t> next{ 0 }, failed{ 0 }, geometries{ 0 }, eligible{ 0 };
        std::atomic<std::uint64_t> loadNs{ 0 };
        struct Bucket
        {
            std::uint64_t mMeshes = 0, mTriangles = 0, mConvertNs = 0, mOptimiseNs = 0, mLoadNs = 0, mLoads = 0;
        };
        std::mutex histogramMutex;
        std::map<std::size_t, Bucket> histogram;
        const auto worker = [&] {
            while (true)
            {
                const auto index = next++;
                if (index >= models.size())
                    break;
                try
                {
                    const auto start = std::chrono::steady_clock::now();
                    auto node = NifOsg::Loader::load(*nifs.read(models[index]), &images, &materials);
                    loadNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                                  .count();
                    Collector collector;
                    node->accept(collector);
                    for (const auto* geometry : collector.mGeometries)
                    {
                        ++geometries;
                        auto traits = RenderAssets::classifyStaticMesh(*geometry);
                        if (!traits.mAsset || !traits.mOptimizable)
                            continue;
                        traits.mOptimize = true;
                        try
                        {
                            // The runtime converts and optimises every mesh;
                            // the pre-build only writes the large ones.
                            const auto meshStart = std::chrono::steady_clock::now();
                            auto mesh = RenderAssets::OsgImporter::importMeshBuffers(*geometry, traits.mUVUnit);
                            const auto converted = std::chrono::steady_clock::now();
                            RenderAssets::optimizeMesh(mesh, traits.mPreserveTriangleOrder);
                            const auto optimised = std::chrono::steady_clock::now();
                            const std::size_t triangles = mesh.mIndices.size() / 3;
                            std::lock_guard lock(histogramMutex);
                            auto& bucket = histogram[std::min<std::size_t>(std::bit_width(triangles), 20)];
                            ++bucket.mMeshes;
                            bucket.mTriangles += triangles;
                            bucket.mConvertNs += std::chrono::duration_cast<std::chrono::nanoseconds>(converted - meshStart).count();
                            bucket.mOptimiseNs += std::chrono::duration_cast<std::chrono::nanoseconds>(optimised - converted).count();
                        }
                        catch (const std::exception&)
                        {
                        }
                        try
                        {
                            if (builder.prebuild(*geometry, traits.mUVUnit, traits))
                                ++eligible;
                        }
                        catch (const std::exception&)
                        {
                        }
                    }
                }
                catch (const std::exception&)
                {
                    ++failed;
                }
            }
        };
        const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::thread> pool;
        for (unsigned i = 0; i < threads; ++i)
            pool.emplace_back(worker);
        for (auto& thread : pool)
            thread.join();
        builder.cache()->flush();
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto stats = builder.stats();
        const auto disk = builder.cache()->stats();

        // Second pass: everything is cached; measure the hit path.
        RenderAssets::StaticMeshBuilder reader;
        reader.setCache(builder.cache());
        std::size_t hits = 0;
        const auto hitStart = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < models.size(); ++i)
        {
            try
            {
                auto node = NifOsg::Loader::load(*nifs.read(models[i]), &images, &materials);
                Collector collector;
                node->accept(collector);
                for (const auto* geometry : collector.mGeometries)
                {
                    auto traits = RenderAssets::classifyStaticMesh(*geometry);
                    if (!traits.mAsset || !traits.mOptimizable)
                        continue;
                    traits.mOptimize = true;
                    if (RenderAssets::estimatedTriangles(*geometry) < RenderAssets::MinCachedTriangles)
                        continue;
                    try
                    {
                        const auto loadStart = std::chrono::steady_clock::now();
                        const auto mesh = reader.build(*geometry, traits.mUVUnit, traits);
                        const auto loadEnd = std::chrono::steady_clock::now();
                        auto& bucket = histogram[std::min<std::size_t>(std::bit_width(mesh.mIndices.size() / 3), 20)];
                        bucket.mLoadNs
                            += std::chrono::duration_cast<std::chrono::nanoseconds>(loadEnd - loadStart).count();
                        ++bucket.mLoads;
                        ++hits;
                    }
                    catch (const std::exception&)
                    {
                    }
                }
            }
            catch (const std::exception&)
            {
            }
        }
        const auto readerStats = reader.stats();
        std::cout << "triangles<2^k  meshes  triangles  convert_us/mesh  optimise_us/mesh  cacheload_us/mesh\n";
        for (const auto& [bits, bucket] : histogram)
            std::cout << "2^" << bits << "  " << bucket.mMeshes << "  " << bucket.mTriangles << "  "
                      << (bucket.mMeshes ? bucket.mConvertNs / 1e3 / bucket.mMeshes : 0) << "  "
                      << (bucket.mMeshes ? bucket.mOptimiseNs / 1e3 / bucket.mMeshes : 0) << "  "
                      << (bucket.mLoads ? bucket.mLoadNs / 1e3 / bucket.mLoads : 0) << "\n";
        std::cout << "models=" << models.size() << " failed=" << failed << " geometries=" << geometries
                  << " cacheable=" << eligible << " threads=" << threads << "\n"
                  << "wall=" << wall << "s loadCPU=" << loadNs / 1e9 << "s convertCPU="
                  << stats.mConvertNanoseconds / 1e9 << "s optimiseCPU=" << stats.mOptimizeNanoseconds / 1e9
                  << "s optimised=" << stats.mOptimized << " triangles=" << stats.mOptimizedTriangles << "\n"
                  << "ACMR " << double(stats.mAcmrBeforeMilli) / 1000 / std::max<std::uint64_t>(1, stats.mOptimizedTriangles)
                  << " -> " << double(stats.mAcmrAfterMilli) / 1000 / std::max<std::uint64_t>(1, stats.mOptimizedTriangles)
                  << " vertices " << stats.mVerticesBefore << " -> " << stats.mVerticesAfter << "\n"
                  << "cache entries=" << disk.mEntries << " bytes=" << disk.mBytes / 1048576.0
                  << "MiB writes=" << disk.mWrites << " dropped=" << disk.mDropped << "\n"
                  << "hit pass: meshes=" << hits << " cacheHits=" << readerStats.mCacheHits << " loadFromCache="
                  << readerStats.mCacheLoadNanoseconds / 1e6 << "ms converted=" << readerStats.mBuilt
                  << " convertCPU=" << readerStats.mConvertNanoseconds / 1e6 << "ms\n";
        EXPECT_EQ(disk.mDropped, 0u);
        EXPECT_EQ(readerStats.mBuilt, 0u);
        reader.setCache(nullptr);
        builder.setCache(nullptr);
        std::filesystem::remove_all(directory);
    }
}
