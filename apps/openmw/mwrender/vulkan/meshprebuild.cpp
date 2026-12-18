#include "meshprebuild.hpp"

#include "../../mwworld/esmstore.hpp"

#include <components/debug/debuglog.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadalch.hpp>
#include <components/esm3/loadappa.hpp>
#include <components/esm3/loadarmo.hpp>
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadbook.hpp>
#include <components/esm3/loadclot.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loaddoor.hpp>
#include <components/esm3/loadingr.hpp>
#include <components/esm3/loadligh.hpp>
#include <components/esm3/loadlock.hpp>
#include <components/esm3/loadmisc.hpp>
#include <components/esm3/loadprob.hpp>
#include <components/esm3/loadrepa.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/renderassets/meshbuild.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include <osg/Geometry>
#include <osg/NodeVisitor>

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace MWRender
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        constexpr std::string_view ManifestName = "prebuild.manifest";
        constexpr std::string_view ManifestMagic = "omw-vulkan-mesh-prebuild";

        class GeometryCollector : public osg::NodeVisitor
        {
        public:
            GeometryCollector()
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

        template <class T>
        void addModels(const MWWorld::ESMStore& store, std::vector<VFS::Path::Normalized>& models)
        {
            for (const T& record : store.get<T>())
                if (!record.mModel.empty())
                    models.push_back(Misc::ResourceHelpers::correctMeshPath(record.mModel.getNormalized()));
        }

        void addFileIdentity(RenderAssets::MeshHasher& hasher, const std::filesystem::path& path)
        {
            std::error_code error;
            const auto time = std::filesystem::last_write_time(path, error);
            hasher.addValue(static_cast<std::int64_t>(error ? 0 : time.time_since_epoch().count()));
            const auto size = std::filesystem::is_regular_file(path, error) ? std::filesystem::file_size(path, error) : 0;
            hasher.addValue(static_cast<std::uint64_t>(error ? 0 : size));
        }

        void addString(RenderAssets::MeshHasher& hasher, std::string_view value)
        {
            hasher.addValue(static_cast<std::uint64_t>(value.size()));
            hasher.add(value.data(), value.size());
        }

        // Cheap identity of the loaded data: format version, conversion
        // settings, and the names, sizes and times of data directories,
        // archives and content files. Loose files replaced deep inside a data
        // directory are not noticed; their meshes then miss the cache at
        // runtime (content-keyed, so never stale) and convert lazily.
        RenderAssets::MeshCacheKey fingerprint(const VulkanMeshPrebuildInputs& inputs, bool optimize)
        {
            RenderAssets::MeshHasher hasher;
            hasher.addValue(RenderAssets::MeshCacheFormatVersion);
            hasher.addValue(static_cast<std::uint32_t>(optimize));
            for (const auto& directory : inputs.mDataDirectories)
            {
                const auto name = directory.generic_u8string();
                hasher.addValue(static_cast<std::uint64_t>(name.size()));
                hasher.add(name.data(), name.size());
                addFileIdentity(hasher, directory);
                addFileIdentity(hasher, directory / "meshes");
            }
            const auto addFiles = [&](const std::vector<std::string>& names) {
                for (const auto& name : names)
                {
                    addString(hasher, name);
                    for (const auto& directory : inputs.mDataDirectories)
                    {
                        std::error_code error;
                        if (std::filesystem::exists(directory / name, error))
                        {
                            addFileIdentity(hasher, directory / name);
                            break;
                        }
                    }
                }
            };
            addFiles(inputs.mArchives);
            addFiles(inputs.mContentFiles);
            return hasher.key();
        }

        using Manifest = std::unordered_map<std::string, std::vector<RenderAssets::MeshCacheKey>>;

        Manifest readManifest(const std::filesystem::path& path, const RenderAssets::MeshCacheKey& expected)
        {
            Manifest result;
            std::ifstream file(path);
            std::string line;
            if (!std::getline(file, line))
                return result;
            std::istringstream header(line);
            std::string magic, digest;
            std::uint32_t version = 0;
            header >> magic >> version >> digest;
            if (magic != ManifestMagic || version != RenderAssets::MeshCacheFormatVersion || digest != expected.name())
                return result;
            while (std::getline(file, line))
            {
                const auto tab = line.find('\t');
                if (tab == std::string::npos)
                    continue;
                auto& keys = result[line.substr(0, tab)];
                std::string_view rest = std::string_view(line).substr(tab + 1);
                bool valid = true;
                while (!rest.empty())
                {
                    const auto comma = rest.find(',');
                    const auto key = RenderAssets::MeshCacheKey::parse(rest.substr(0, comma));
                    if (!key)
                    {
                        valid = false;
                        break;
                    }
                    keys.push_back(*key);
                    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                }
                if (!valid)
                    result.erase(line.substr(0, tab));
            }
            return result;
        }

        void writeManifest(
            const std::filesystem::path& path, const RenderAssets::MeshCacheKey& digest, const Manifest& manifest)
        {
            std::vector<const Manifest::value_type*> entries;
            entries.reserve(manifest.size());
            for (const auto& entry : manifest)
                entries.push_back(&entry);
            std::sort(entries.begin(), entries.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
            auto temporary = path;
            temporary += ".tmp";
            {
                std::ofstream file(temporary, std::ios::trunc);
                file << ManifestMagic << ' ' << RenderAssets::MeshCacheFormatVersion << ' ' << digest.name() << '\n';
                for (const auto* entry : entries)
                {
                    file << entry->first << '\t';
                    for (std::size_t i = 0; i < entry->second.size(); ++i)
                        file << (i ? "," : "") << entry->second[i].name();
                    file << '\n';
                }
                if (!file)
                    return;
            }
            std::error_code error;
            std::filesystem::rename(temporary, path, error);
            if (error)
                std::filesystem::remove(temporary, error);
        }
    }

    void prebuildVulkanMeshes(const VulkanMeshPrebuildInputs& inputs)
    {
        const auto& shaders = Settings::shaders();
        if (!shaders.mVulkanMeshCache || !shaders.mVulkanMeshPrebuild)
            return;
        const auto start = Clock::now();
        const bool optimize = shaders.mVulkanMeshOptimization;
        const auto directory = inputs.mCachePath / RenderAssets::MeshCacheDirectoryName;
        auto cache = RenderAssets::MeshDiskCache::open(
            directory, std::uint64_t(shaders.mVulkanMeshCacheSize) * 1024 * 1024);

        std::vector<VFS::Path::Normalized> models;
        const auto& store = inputs.mStore;
        addModels<ESM::Static>(store, models);
        addModels<ESM::Activator>(store, models);
        addModels<ESM::Container>(store, models);
        addModels<ESM::Door>(store, models);
        addModels<ESM::Light>(store, models);
        addModels<ESM::Miscellaneous>(store, models);
        addModels<ESM::Weapon>(store, models);
        addModels<ESM::Armor>(store, models);
        addModels<ESM::Clothing>(store, models);
        addModels<ESM::Book>(store, models);
        addModels<ESM::Ingredient>(store, models);
        addModels<ESM::Apparatus>(store, models);
        addModels<ESM::Lockpick>(store, models);
        addModels<ESM::Probe>(store, models);
        addModels<ESM::Repair>(store, models);
        addModels<ESM::Potion>(store, models);
        // Rigid body parts (heads, hair, armour pieces) are static meshes;
        // skinned parts and creature skins are skipped per geometry below.
        addModels<ESM::BodyPart>(store, models);
        addModels<ESM::Creature>(store, models);
        std::sort(models.begin(), models.end());
        models.erase(std::unique(models.begin(), models.end()), models.end());
        const VFS::Manager& vfs = *inputs.mResources.getVFS();
        std::erase_if(models, [&](const auto& path) { return !vfs.exists(path); });

        const auto digest = fingerprint(inputs, optimize);
        const auto manifestPath = directory / ManifestName;
        Manifest manifest = readManifest(manifestPath, digest);
        cache->waitIndexed();
        std::vector<std::size_t> work;
        for (std::size_t i = 0; i < models.size(); ++i)
        {
            const auto found = manifest.find(models[i].value());
            if (found == manifest.end()
                || !std::all_of(found->second.begin(), found->second.end(),
                    [&](const auto& key) { return cache->contains(key); }))
                work.push_back(i);
        }
        const double checkMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (work.empty())
        {
            Log(Debug::Info) << "Vulkan mesh prebuild: all " << models.size() << " referenced models are cached ("
                             << checkMs << "ms)";
            return;
        }

        RenderAssets::StaticMeshBuilder builder;
        builder.setCache(cache);
        Resource::SceneManager& scenes = *inputs.mResources.getSceneManager();
        std::vector<std::vector<RenderAssets::MeshCacheKey>> results(work.size());
        std::vector<char> completed(work.size(), 0);
        std::atomic<std::size_t> next{ 0 };
        std::atomic<std::size_t> finished{ 0 };
        std::atomic<std::size_t> failed{ 0 };
        std::atomic<bool> cancel{ false };
        const auto worker = [&] {
            while (!cancel)
            {
                const std::size_t index = next++;
                if (index >= work.size())
                    break;
                const auto& path = models[work[index]];
                try
                {
                    const auto root = scenes.loadTemplateUncached(path);
                    GeometryCollector collector;
                    const_cast<osg::Node&>(*root).accept(collector);
                    auto& keys = results[index];
                    for (const auto* geometry : collector.mGeometries)
                    {
                        auto traits = RenderAssets::classifyStaticMesh(*geometry);
                        if (!traits.mAsset || !traits.mOptimizable)
                            continue;
                        traits.mOptimize = optimize;
                        try
                        {
                            // Meshes below MinCachedTriangles are not cached:
                            // rebuilding them is faster than loading them.
                            if (const auto key = builder.prebuild(*geometry, traits.mUVUnit, traits))
                                keys.push_back(*key);
                        }
                        catch (const std::exception&)
                        {
                            // Geometry the renderer rejects (points, lines, instancing) is not cached.
                        }
                    }
                    std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.mHash < b.mHash; });
                    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
                }
                catch (const std::exception& error)
                {
                    ++failed;
                    Log(Debug::Verbose) << "Vulkan mesh prebuild: skipped " << path << ": " << error.what();
                }
                completed[index] = 1;
                ++finished;
            }
        };

        const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (unsigned i = 0; i < threads; ++i)
            pool.emplace_back(worker);

        Loading::Listener& listener = inputs.mListener;
        // Only shown when there is work; an up-to-date cache never opens it.
        Loading::ScopedLoad load(&listener);
        listener.setLabel("#{OMWEngine:OptimizingMeshes}");
        listener.setProgressRange(work.size());
        listener.setProgress(0);
        std::size_t shown = 0;
        auto lastTrim = Clock::now();
        while (finished < work.size())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            const std::size_t now = finished;
            // increaseProgress always reaches the (throttled) loading screen
            // draw, which also pumps window events.
            listener.increaseProgress(now - shown);
            shown = now;
            SDL_PumpEvents();
            if (SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_ESCAPE])
            {
                cancel = true;
                break;
            }
            if (inputs.mTrimCaches && Clock::now() - lastTrim > std::chrono::seconds(1))
            {
                inputs.mTrimCaches();
                lastTrim = Clock::now();
            }
        }
        for (auto& thread : pool)
            thread.join();
        cache->flush();
        if (inputs.mTrimCaches)
            inputs.mTrimCaches();

        Manifest updated;
        for (const auto& path : models)
            if (const auto found = manifest.find(path.value()); found != manifest.end())
                updated.insert(*found);
        for (std::size_t i = 0; i < work.size(); ++i)
            if (completed[i])
                updated[models[work[i]].value()] = std::move(results[i]);
        writeManifest(manifestPath, digest, updated);

        const auto stats = builder.stats();
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        Log(Debug::Info) << "Vulkan mesh prebuild: " << (cancel ? "cancelled, " : "") << finished << " of "
                         << work.size() << " models processed (" << models.size() - work.size()
                         << " already cached, " << failed << " failed to load), " << stats.mBuilt
                         << " meshes converted, " << stats.mOptimized << " optimised (" << stats.mOptimizeNanoseconds / 1e9
                         << "s CPU), " << stats.mCacheStores << " cached, in " << seconds << "s on " << threads
                         << " threads";
    }
}
