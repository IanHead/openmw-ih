#ifndef OPENMW_MWRENDER_VULKAN_INSTANCECULLING_H
#define OPENMW_MWRENDER_VULKAN_INSTANCECULLING_H

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <vulkan/vulkan.h>

#include <components/render/backend.hpp>

namespace MWRender::Vulkan
{
    // Push constants of cullinstances.comp.
    struct InstanceCullJob
    {
        std::array<float, 16> mClipFromModel;
        std::array<float, 4> mSphere;
        std::array<float, 4> mEye;
        std::array<std::uint32_t, 4> mRange;
        float mMargin = 0;
    };
    static_assert(sizeof(InstanceCullJob) == 116);

    // The part of a job that depends on the draw. Nothing where its matrices
    // cannot be used: it is then drawn whole.
    std::optional<InstanceCullJob> prepareInstanceCull(const Render::Draw& draw, const Render::InstanceBounds& bounds);

    // Compute pass that leaves only the visible placements of instanced draws
    // and writes their indirect commands. Created on first use.
    class InstanceCullPipeline
    {
    public:
        // Geometry pages the placements of one frame may lie in.
        static constexpr std::uint32_t MaxPages = 64;

        explicit InstanceCullPipeline(VkDevice device)
            : mDevice(device)
        {
        }
        ~InstanceCullPipeline() { destroy(); }
        InstanceCullPipeline(const InstanceCullPipeline&) = delete;
        InstanceCullPipeline& operator=(const InstanceCullPipeline&) = delete;

        // False once creation failed; instanced draws are then drawn whole.
        bool ensure(VkPipelineCache cache, std::size_t frames, const std::function<std::vector<std::uint32_t>()>& load);
        bool ready() const { return mPipeline != VK_NULL_HANDLE; }
        void destroy() noexcept;

        struct Item
        {
            InstanceCullJob mJob;
            VkBuffer mPlacements = VK_NULL_HANDLE;
        };

        // Outside a render pass, after uploads. The commands start with no
        // instances; the results are ready for drawing afterwards.
        void record(VkCommandBuffer commands, std::size_t frame, std::span<const Item> items,
            std::span<const VkDrawIndexedIndirectCommand> draws, VkBuffer visible, VkBuffer indirect);

    private:
        VkDevice mDevice;
        VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
        VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
        VkPipeline mPipeline = VK_NULL_HANDLE;
        VkDescriptorPool mPool = VK_NULL_HANDLE;
        // MaxPages for each frame in flight.
        std::vector<VkDescriptorSet> mSets;
        std::vector<VkBuffer> mPages;
        bool mFailed = false;
    };
}

#endif
