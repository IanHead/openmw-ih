#ifndef OPENMW_MWRENDER_VULKAN_CLUSTEREDLIGHTING_H
#define OPENMW_MWRENDER_VULKAN_CLUSTEREDLIGHTING_H

#include <components/render/backend.hpp>

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace MWRender::Vulkan
{
    // Header of the cluster grid buffer; matches clusteredlights.glsl and
    // clusterlights.comp. Per-cluster (offset, count) pairs follow it.
    struct ClusterHeader
    {
        std::array<float, 4> mRowX{};
        std::array<float, 4> mRowY{};
        std::array<float, 4> mRowW{ 0, 0, 0, 1 };
        // near, far, slices / log(far / near), unused
        std::array<float, 4> mDepth{ 1, 2, 1, 0 };
        // grid x, y, z, lights per cluster
        std::array<std::uint32_t, 4> mGrid{ 1, 1, 1, 0 };
        // first raw light, first linear light, light count, index capacity
        std::array<std::uint32_t, 4> mLights{};
    };
    static_assert(sizeof(ClusterHeader) == 96);

    inline constexpr VkDeviceSize ClusterCellBytes = 2 * sizeof(std::uint32_t);
    // Buffers bound while no clustered set is active: header plus one cell,
    // counter plus one index.
    inline constexpr VkDeviceSize MinimumClusterGridBytes = sizeof(ClusterHeader) + ClusterCellBytes;
    inline constexpr VkDeviceSize MinimumClusterIndexBytes = 2 * sizeof(std::uint32_t);
    // Instance flag (InstanceData lighting.z) selecting the cluster lists.
    inline constexpr std::uint32_t ClusteredLightsFlag = 268435456u;

    struct ClusterFrame
    {
        ClusterHeader mHeader;
        std::uint32_t mClusters = 0;
        VkDeviceSize mGridBytes = MinimumClusterGridBytes;
        VkDeviceSize mIndexBytes = MinimumClusterIndexBytes;
    };

    // Validates a set and lays out its frame buffers. The set's lights are
    // stored in the frame light buffer from rawFirst (shader colours) and
    // linearFirst (linearized colours for PBR shading).
    std::optional<ClusterFrame> prepareClusterFrame(
        const Render::ClusteredLightSet& set, std::uint32_t rawFirst, std::uint32_t linearFirst);

    // The binning compute pass, created on first use.
    class ClusterPipeline
    {
    public:
        explicit ClusterPipeline(VkDevice device)
            : mDevice(device)
        {
        }
        ~ClusterPipeline() { destroy(); }
        ClusterPipeline(const ClusterPipeline&) = delete;
        ClusterPipeline& operator=(const ClusterPipeline&) = delete;

        // False once creation failed; clustered passes then shade no point lights.
        bool ensure(VkPipelineCache cache, std::size_t frames, const std::function<std::vector<std::uint32_t>()>& load);
        bool ready() const { return mPipeline != VK_NULL_HANDLE; }
        void destroy() noexcept;

        // Outside a render pass, after the frame light buffer upload: writes the
        // header, resets the index counter, bins the lights and makes the grid
        // visible to vertex and fragment shaders.
        void record(VkCommandBuffer commands, std::size_t frame, VkBuffer lights, VkBuffer grid, VkBuffer indices,
            const ClusterFrame& layout);

    private:
        VkDevice mDevice;
        VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
        VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
        VkPipeline mPipeline = VK_NULL_HANDLE;
        VkDescriptorPool mPool = VK_NULL_HANDLE;
        std::vector<VkDescriptorSet> mSets;
        bool mFailed = false;
    };
}

#endif
