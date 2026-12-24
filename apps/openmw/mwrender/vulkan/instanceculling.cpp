#include "instanceculling.hpp"

#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>

namespace MWRender::Vulkan
{
    std::optional<InstanceCullJob> prepareInstanceCull(const Render::Draw& draw, const Render::InstanceBounds& bounds)
    {
        if (!(bounds.mRadius > 0) || !std::isfinite(bounds.mRadius))
            return {};
        InstanceCullJob job{};
        job.mClipFromModel = draw.mClipFromModel;
        job.mSphere = { bounds.mCenter[0], bounds.mCenter[1], bounds.mCenter[2], bounds.mRadius };
        // Column-major, a rotation times a uniform scale: the eye is where the view position is zero.
        const auto& view = draw.mViewFromModel;
        const float scale2 = view[0] * view[0] + view[1] * view[1] + view[2] * view[2];
        if (!(scale2 > 1e-12f) || !std::isfinite(scale2))
            return {};
        for (std::size_t axis = 0; axis < 3; ++axis)
            job.mEye[axis] = -(view[axis * 4] * view[12] + view[axis * 4 + 1] * view[13] + view[axis * 4 + 2] * view[14])
                / scale2;
        for (const float value : job.mClipFromModel)
            if (!std::isfinite(value))
                return {};
        if (const auto* state = draw.mGroundcover.get())
        {
            const float scale = std::sqrt(scale2);
            job.mEye[3] = std::max(state->mFadeEnd, 0.f) / scale;
            // The most that groundcoverDisplacement() of basic.vert can give.
            const float wind = std::abs(state->mWindSpeed);
            const float v = std::sqrt(2 * wind * wind + 1);
            const float harmonics
                = std::abs(1 - 0.10f * v) + std::abs(1 - 0.04f * v) + (1 + 0.14f * v) + (1 + 0.28f * v);
            const float push = state->mStompMode == 0 ? 0.f
                : state->mStompIntensity == 0         ? 20.f
                : state->mStompIntensity == 1         ? 40.f
                                                      : 60.f;
            job.mMargin = std::clamp(0.02f * bounds.mTop, 0.f, 1.f)
                * (harmonics * (2 * wind + 0.1f) * 1.415f + push) / scale;
        }
        return job;
    }

    bool InstanceCullPipeline::ensure(
        VkPipelineCache cache, std::size_t frames, const std::function<std::vector<std::uint32_t>()>& load)
    {
        if (mPipeline)
            return true;
        if (mFailed)
            return false;
        try
        {
            std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
            for (std::uint32_t i = 0; i < bindings.size(); ++i)
            {
                bindings[i].binding = i;
                bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            auto layoutInfo
                = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
            layoutInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
            layoutInfo.pBindings = bindings.data();
            check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &mLayout), "Create instance culling layout");
            auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            pipelineLayout.setLayoutCount = 1;
            pipelineLayout.pSetLayouts = &mLayout;
            const VkPushConstantRange constants{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Item::mConstants) };
            pipelineLayout.pushConstantRangeCount = 1;
            pipelineLayout.pPushConstantRanges = &constants;
            check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &mPipelineLayout),
                "Create instance culling pipeline layout");
            const auto words = load();
            auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
            moduleInfo.pCode = words.data();
            VkShaderModule module = VK_NULL_HANDLE;
            check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create instance culling shader");
            auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
            compute.stage
                = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            compute.stage.module = module;
            compute.stage.pName = "main";
            compute.layout = mPipelineLayout;
            const auto created = vkCreateComputePipelines(mDevice, cache, 1, &compute, nullptr, &mPipeline);
            vkDestroyShaderModule(mDevice, module, nullptr);
            check(created, "Create instance culling pipeline");
            const std::size_t sets = frames * MaxPages;
            const VkDescriptorPoolSize size{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                static_cast<std::uint32_t>(bindings.size() * sets) };
            auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            pool.maxSets = static_cast<std::uint32_t>(sets);
            pool.poolSizeCount = 1;
            pool.pPoolSizes = &size;
            check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &mPool), "Create instance culling descriptor pool");
            std::vector<VkDescriptorSetLayout> layouts(sets, mLayout);
            mSets.assign(sets, VK_NULL_HANDLE);
            auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            allocate.descriptorPool = mPool;
            allocate.descriptorSetCount = static_cast<std::uint32_t>(sets);
            allocate.pSetLayouts = layouts.data();
            check(vkAllocateDescriptorSets(mDevice, &allocate, mSets.data()), "Allocate instance culling sets");
            return true;
        }
        catch (const std::exception& error)
        {
            std::fprintf(stderr, "Vulkan instance culling disabled: %s\n", error.what());
            destroy();
            mFailed = true;
            return false;
        }
    }

    void InstanceCullPipeline::destroy() noexcept
    {
        vkDestroyPipeline(mDevice, mPipeline, nullptr);
        vkDestroyPipelineLayout(mDevice, mPipelineLayout, nullptr);
        vkDestroyDescriptorPool(mDevice, mPool, nullptr);
        vkDestroyDescriptorSetLayout(mDevice, mLayout, nullptr);
        mPipeline = VK_NULL_HANDLE;
        mPipelineLayout = VK_NULL_HANDLE;
        mPool = VK_NULL_HANDLE;
        mLayout = VK_NULL_HANDLE;
        mSets.clear();
    }

    void InstanceCullPipeline::record(VkCommandBuffer commands, std::size_t frame, std::span<const Item> items,
        std::span<const VkDrawIndexedIndirectCommand> draws, VkBuffer output, VkBuffer indirect)
    {
        // vkCmdUpdateBuffer takes at most 65536 bytes.
        constexpr std::size_t chunk = 65536 / sizeof(VkDrawIndexedIndirectCommand);
        for (std::size_t first = 0; first < draws.size(); first += chunk)
        {
            const auto part = draws.subspan(first, std::min(chunk, draws.size() - first));
            vkCmdUpdateBuffer(commands, indirect, first * sizeof(VkDrawIndexedIndirectCommand), part.size_bytes(),
                part.data());
        }
        auto barrier = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
            &barrier, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipeline);
        mPages.clear();
        std::size_t bound = MaxPages;
        for (const auto& item : items)
        {
            const auto found = std::find(mPages.begin(), mPages.end(), item.mList);
            const auto page = static_cast<std::size_t>(found - mPages.begin());
            const auto set = mSets.at(frame * MaxPages + page);
            if (found == mPages.end())
            {
                mPages.push_back(item.mList);
                const std::array buffers{ VkDescriptorBufferInfo{ item.mList, 0, VK_WHOLE_SIZE },
                    VkDescriptorBufferInfo{ output, 0, VK_WHOLE_SIZE },
                    VkDescriptorBufferInfo{ indirect, 0, VK_WHOLE_SIZE } };
                auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                write.dstSet = set;
                write.descriptorCount = static_cast<std::uint32_t>(buffers.size());
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                write.pBufferInfo = buffers.data();
                vkUpdateDescriptorSets(mDevice, 1, &write, 0, nullptr);
            }
            if (bound != page)
            {
                bound = page;
                vkCmdBindDescriptorSets(
                    commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipelineLayout, 0, 1, &set, 0, nullptr);
            }
            vkCmdPushConstants(
                commands, mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, item.mSize, item.mConstants.data());
            vkCmdDispatch(commands, (item.mCount + 63) / 64, 1, 1);
        }
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT
            | VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
            0, 1, &barrier, 0, nullptr, 0,
            nullptr);
    }
}
