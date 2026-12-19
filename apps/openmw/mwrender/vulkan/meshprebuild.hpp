#ifndef OPENMW_MWRENDER_VULKAN_MESHPREBUILD_H
#define OPENMW_MWRENDER_VULKAN_MESHPREBUILD_H

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Loading
{
    class Listener;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWWorld
{
    class ESMStore;
}

namespace MWRender
{
    struct VulkanMeshPrebuildInputs
    {
        const MWWorld::ESMStore& mStore;
        Resource::ResourceSystem& mResources;
        Loading::Listener& mListener;
        // The user cache directory (the parent of vulkan-pipelines.bin).
        std::filesystem::path mCachePath;
        // Data directories, archives and content files: after a change to
        // any of them each model's own file is checked against the record of
        // which models are already done.
        std::vector<std::filesystem::path> mDataDirectories;
        // The install's resources directory. Data directories inside it are
        // identified by the build, not by their path: an AppImage is mounted
        // at a different random path on every launch.
        std::filesystem::path mResourceDirectory;
        std::vector<std::string> mArchives;
        std::vector<std::string> mContentFiles;
        // Expires unused resource cache entries (main thread, about once a
        // second) so loaded textures do not accumulate while models stream by.
        std::function<void()> mTrimCaches;
    };

    // Startup step inside the existing loading screen, after the content
    // files are loaded: converts and optimises the static meshes of every
    // model the content references that the Vulkan converted-mesh disk cache
    // does not hold yet, on worker threads, while the main thread advances the
    // "Optimizing Meshes" progress bar. Escape stops it; the rest is then
    // converted lazily on first use, as without the pre-build. GPU uploads
    // always stay lazy. A run with nothing missing reads one manifest file
    // and the cache index and returns without showing a bar. When the data
    // setup has changed, only models whose own file changed are loaded again.
    // No-op unless [Shaders] vulkan mesh cache and vulkan mesh prebuild are on.
    void prebuildVulkanMeshes(const VulkanMeshPrebuildInputs& inputs);
}

#endif
