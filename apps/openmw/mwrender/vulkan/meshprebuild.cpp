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
#include <components/version/version.hpp>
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
#include <unordered_set>

namespace MWRender
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        constexpr std::string_view ManifestName = "prebuild.manifest";
        constexpr std::string_view ManifestMagic = "omw-vulkan-mesh-prebuild";
        // 2: small meshes are cached too (pack file); older manifests omit them.
        // 3: per-model file identity; format and data fingerprints are separate.
        constexpr std::uint32_t ManifestVersion = 3;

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

        // A data directory's name and whether it belongs to the install.
        // Directories inside the resources directory are named relative to
        // it: an AppImage is mounted at a new random path on every launch
        // (/tmp/.mount_XXXXXX/...), and hashing that path made every launch
        // look like a new data setup.
        struct DirectoryName
        {
            std::string mName;
            bool mBundled = false;
        };

        DirectoryName stableName(const std::filesystem::path& directory, const std::filesystem::path& resources)
        {
            const auto canonical = [](const std::filesystem::path& path) {
                std::error_code error;
                auto result = std::filesystem::weakly_canonical(path, error);
                return error ? path.lexically_normal() : result;
            };
            const auto text = [](const std::filesystem::path& path) {
                const auto value = path.generic_u8string();
                return std::string(value.begin(), value.end());
            };
            const auto full = canonical(directory);
            if (!resources.empty())
            {
                const auto relative = full.lexically_relative(canonical(resources));
                if (!relative.empty() && *relative.begin() != "..")
                    return { "<resources>/" + text(relative), true };
            }
            return { text(full), false };
        }

        void addBuildIdentity(RenderAssets::MeshHasher& hasher)
        {
            addString(hasher, Version::getVersion());
            addString(hasher, Version::getCommitHash());
        }

        // What the keys recorded for a model depend on besides the model file.
        RenderAssets::MeshCacheKey formatFingerprint(bool optimize)
        {
            RenderAssets::MeshHasher hasher;
            hasher.addValue(RenderAssets::staticMeshKeyFormat());
            hasher.addValue(static_cast<std::uint32_t>(optimize));
            return hasher.key();
        }

        // Cheap identity of the loaded data: the names, sizes and times of
        // data directories, archives and content files. Bundled resources are
        // identified by the build instead. While it matches, the manifest is
        // trusted as a whole; loose files replaced deep inside a data
        // directory are then not noticed, and their meshes miss the cache at
        // runtime (content-keyed, so never stale) and convert lazily. When it
        // does not match, every model's own file is compared (modelIdentity).
        RenderAssets::MeshCacheKey dataFingerprint(const VulkanMeshPrebuildInputs& inputs)
        {
            RenderAssets::MeshHasher hasher;
            std::vector<bool> bundled;
            bundled.reserve(inputs.mDataDirectories.size());
            for (const auto& directory : inputs.mDataDirectories)
            {
                const auto name = stableName(directory, inputs.mResourceDirectory);
                bundled.push_back(name.mBundled);
                addString(hasher, name.mName);
                if (name.mBundled)
                    addBuildIdentity(hasher);
                else
                {
                    addFileIdentity(hasher, directory);
                    addFileIdentity(hasher, directory / "meshes");
                }
            }
            const auto addFiles = [&](const std::vector<std::string>& names) {
                for (const auto& name : names)
                {
                    addString(hasher, name);
                    for (std::size_t i = 0; i < inputs.mDataDirectories.size(); ++i)
                    {
                        const auto& directory = inputs.mDataDirectories[i];
                        std::error_code error;
                        if (std::filesystem::exists(directory / name, error))
                        {
                            if (bundled[i])
                                addBuildIdentity(hasher);
                            else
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

        // Identity of the file the VFS resolves a model to: its modification
        // time (the archive's, for a model inside an archive) and its name as
        // stored. A different file under the same name with the same time is
        // not noticed; its meshes then convert lazily, as above.
        RenderAssets::MeshCacheKey modelIdentity(const VFS::Manager& vfs, const VFS::Path::Normalized& path)
        {
            RenderAssets::MeshHasher hasher;
            try
            {
                hasher.addValue(static_cast<std::int64_t>(vfs.getLastModified(path).time_since_epoch().count()));
                addString(hasher, vfs.getStem(path));
            }
            catch (const std::exception&)
            {
                hasher.addValue(std::uint32_t{ 0 });
            }
            return hasher.key();
        }

        struct ManifestEntry
        {
            RenderAssets::MeshCacheKey mIdentity;
            std::vector<RenderAssets::MeshCacheKey> mKeys;
        };

        struct Manifest
        {
            // The data fingerprint matched: entries are trusted without
            // looking at the model files.
            bool mCurrent = false;
            std::unordered_map<std::string, ManifestEntry> mModels;
        };

        // Line format: model <tab> identity <tab> key,key,...
        Manifest readManifest(const std::filesystem::path& path, const RenderAssets::MeshCacheKey& format,
            const RenderAssets::MeshCacheKey& data)
        {
            Manifest result;
            std::ifstream file(path);
            std::string line;
            if (!std::getline(file, line))
                return result;
            std::istringstream header(line);
            std::string magic, formatName, dataName;
            std::uint32_t version = 0;
            header >> magic >> version >> formatName >> dataName;
            if (magic != ManifestMagic || version != ManifestVersion || formatName != format.name())
                return result;
            result.mCurrent = dataName == data.name();
            while (std::getline(file, line))
            {
                const auto tab = line.find('\t');
                const auto second = tab == std::string::npos ? tab : line.find('\t', tab + 1);
                if (second == std::string::npos)
                    continue;
                const auto identity
                    = RenderAssets::MeshCacheKey::parse(std::string_view(line).substr(tab + 1, second - tab - 1));
                if (!identity)
                    continue;
                ManifestEntry entry{ *identity, {} };
                std::string_view rest = std::string_view(line).substr(second + 1);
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
                    entry.mKeys.push_back(*key);
                    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                }
                if (valid)
                    result.mModels.insert_or_assign(line.substr(0, tab), std::move(entry));
            }
            return result;
        }

        void writeManifest(const std::filesystem::path& path, const RenderAssets::MeshCacheKey& format,
            const RenderAssets::MeshCacheKey& data, const Manifest& manifest)
        {
            std::vector<const std::pair<const std::string, ManifestEntry>*> entries;
            entries.reserve(manifest.mModels.size());
            for (const auto& entry : manifest.mModels)
                entries.push_back(&entry);
            std::sort(entries.begin(), entries.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
            auto temporary = path;
            temporary += ".tmp";
            {
                std::ofstream file(temporary, std::ios::trunc);
                file << ManifestMagic << ' ' << ManifestVersion << ' ' << format.name() << ' ' << data.name() << '\n';
                for (const auto* entry : entries)
                {
                    file << entry->first << '\t' << entry->second.mIdentity.name() << '\t';
                    for (std::size_t i = 0; i < entry->second.mKeys.size(); ++i)
                        file << (i ? "," : "") << entry->second.mKeys[i].name();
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

        const auto format = formatFingerprint(optimize);
        const auto data = dataFingerprint(inputs);
        const auto manifestPath = directory / ManifestName;
        Manifest manifest = readManifest(manifestPath, format, data);
        cache->waitIndexed();
        {
            // What earlier builds and replaced mods left behind makes room.
            std::unordered_set<RenderAssets::MeshCacheKey, RenderAssets::MeshCacheKeyHash> live;
            for (const auto& path : models)
                if (const auto found = manifest.mModels.find(path.value()); found != manifest.mModels.end())
                    live.insert(found->second.mKeys.begin(), found->second.mKeys.end());
            cache->compact(std::move(live));
        }
        // A run that filled the cache is not repeated at every launch: it
        // would only push out what the last one stored.
        const std::string fullMark = "#full " + std::to_string(shaders.mVulkanMeshCacheSize.get());
        if (manifest.mCurrent && manifest.mModels.contains(fullMark))
        {
            Log(Debug::Info) << "Vulkan mesh prebuild: skipped, not all meshes fit into vulkan mesh cache size ("
                             << shaders.mVulkanMeshCacheSize.get() << " MiB); the others convert as they are needed";
            return;
        }
        // Per model: done if it is recorded, every mesh recorded for it is
        // still in the cache and, when the data setup has changed since the
        // record was written, its file is still the same one.
        std::vector<std::size_t> work;
        std::vector<char> pending(models.size(), 0);
        for (std::size_t i = 0; i < models.size(); ++i)
        {
            const auto found = manifest.mModels.find(models[i].value());
            bool done = found != manifest.mModels.end()
                && std::all_of(found->second.mKeys.begin(), found->second.mKeys.end(),
                    [&](const auto& key) { return cache->contains(key); });
            if (done && !manifest.mCurrent)
            {
                done = modelIdentity(vfs, models[i]) == found->second.mIdentity;
            }
            if (!done)
            {
                work.push_back(i);
                pending[i] = 1;
            }
        }
        const double checkMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        const std::string_view setup = manifest.mCurrent ? "data setup unchanged"
            : manifest.mModels.empty() ? "no usable record of an earlier run"
                                       : "data setup changed, model files compared";
        if (work.empty())
        {
            if (!manifest.mCurrent)
            {
                // Record the new setup so the next launch takes the short path.
                Manifest updated;
                for (const auto& path : models)
                    if (const auto found = manifest.mModels.find(path.value()); found != manifest.mModels.end())
                        updated.mModels.insert(*found);
                writeManifest(manifestPath, format, data, updated);
            }
            Log(Debug::Info) << "Vulkan mesh prebuild: all " << models.size() << " referenced models are cached ("
                             << setup << ", " << checkMs << "ms)";
            return;
        }

        RenderAssets::StaticMeshBuilder builder;
        builder.setCache(cache);
        Resource::SceneManager& scenes = *inputs.mResources.getSceneManager();
        std::vector<ManifestEntry> results(work.size());
        std::vector<char> completed(work.size(), 0);
        std::atomic<std::size_t> next{ 0 };
        std::atomic<std::size_t> finished{ 0 };
        std::atomic<std::size_t> failed{ 0 };
        std::atomic<bool> cancel{ false };
        std::atomic<bool> outOfSpace{ false };
        const auto worker = [&] {
            while (!cancel)
            {
                const std::size_t index = next++;
                if (index >= work.size())
                    break;
                if (cache->full())
                {
                    outOfSpace = true;
                    ++finished;
                    continue;
                }
                const auto& path = models[work[index]];
                // Before the file is read: a file replaced meanwhile shows up
                // as changed next time.
                results[index].mIdentity = modelIdentity(vfs, path);
                try
                {
                    const auto root = scenes.loadTemplateUncached(path);
                    GeometryCollector collector;
                    const_cast<osg::Node&>(*root).accept(collector);
                    auto& keys = results[index].mKeys;
                    for (const auto* geometry : collector.mGeometries)
                    {
                        auto traits = RenderAssets::classifyStaticMesh(*geometry);
                        if (!traits.mAsset || !traits.mOptimizable)
                            continue;
                        traits.mOptimize = optimize;
                        try
                        {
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

        // Models left unprocessed by a cancelled run keep no record: an old
        // one may describe a file that has since been replaced.
        Manifest updated;
        for (std::size_t i = 0; i < models.size(); ++i)
            if (!pending[i])
                if (const auto found = manifest.mModels.find(models[i].value()); found != manifest.mModels.end())
                    updated.mModels.insert(*found);
        for (std::size_t i = 0; i < work.size(); ++i)
            if (completed[i])
                updated.mModels.insert_or_assign(models[work[i]].value(), std::move(results[i]));
        if (outOfSpace)
        {
            updated.mModels.insert_or_assign(fullMark, ManifestEntry{});
            Log(Debug::Warning) << "Vulkan mesh prebuild: vulkan mesh cache size ("
                                << shaders.mVulkanMeshCacheSize.get()
                                << " MiB) is too small for all meshes; the others convert as they are needed";
        }
        writeManifest(manifestPath, format, data, updated);

        const auto stats = builder.stats();
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        Log(Debug::Info) << "Vulkan mesh prebuild: " << (cancel ? "cancelled, " : "") << finished << " of "
                         << work.size() << " models processed (" << models.size() - work.size()
                         << " already cached; " << setup << "; " << failed << " failed to load), " << stats.mBuilt
                         << " meshes converted, " << stats.mOptimized << " optimised (" << stats.mOptimizeNanoseconds / 1e9
                         << "s CPU), " << stats.mCacheStores << " cached, in " << seconds << "s on " << threads
                         << " threads";
    }
}
