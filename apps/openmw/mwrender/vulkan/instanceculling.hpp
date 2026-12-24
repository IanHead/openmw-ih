#ifndef OPENMW_MWRENDER_VULKAN_INSTANCECULLING_H
#define OPENMW_MWRENDER_VULKAN_INSTANCECULLING_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

    // Push constants of cullcasters.comp.
    struct CasterCullJob
    {
        std::array<float, 16> mClipFromSet;
        std::array<std::uint32_t, 4> mRange;
        float mMinimum = 0;
    };

    // One caster of a set, as cullcasters.comp reads it.
    struct CasterRecord
    {
        std::array<float, 12> mPlace;
        std::array<float, 4> mBound;
        std::uint32_t mIndexCount;
        std::uint32_t mFirstIndex;
        std::int32_t mBaseVertex;
        std::uint32_t mUnused = 0;
    };
    static_assert(sizeof(CasterRecord) == 80);

    // Compute pass that picks what of a list in a geometry page is visible and
    // writes the indirect commands: placements of instanced draws, or shadow
    // casters at rest. Created on first use.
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
            Item(const InstanceCullJob& job, VkBuffer list)
                : mList(list)
                , mCount(job.mRange[1])
            {
                store(job);
            }
            Item(const CasterCullJob& job, VkBuffer list)
                : mList(list)
                , mCount(job.mRange[1])
            {
                store(job);
            }

            // Every device takes 128 bytes of push constants.
            std::array<std::byte, 128> mConstants;
            std::uint32_t mSize = 0;
            VkBuffer mList;
            std::uint32_t mCount;

        private:
            template <class Job>
            void store(const Job& job)
            {
                static_assert(sizeof(Job) <= 128 && sizeof(Job) % 4 == 0);
                std::memcpy(mConstants.data(), &job, sizeof(Job));
                mSize = sizeof(Job);
            }
        };

        // Outside a render pass, after uploads. The commands start as given;
        // the results are ready for drawing afterwards.
        void record(VkCommandBuffer commands, std::size_t frame, std::span<const Item> items,
            std::span<const VkDrawIndexedIndirectCommand> draws, VkBuffer output, VkBuffer indirect);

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
