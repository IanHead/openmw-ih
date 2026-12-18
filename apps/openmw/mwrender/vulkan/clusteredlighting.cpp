#include "clusteredlighting.hpp"

#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>

namespace MWRender::Vulkan
{
    std::optional<ClusterFrame> prepareClusterFrame(
        const Render::ClusteredLightSet& set, std::uint32_t rawFirst, std::uint32_t linearFirst)
    {
        const auto& p = set.mProjection;
        if (!std::all_of(p.begin(), p.end(), [](float value) { return std::isfinite(value); }))
            return {};
        if (!(set.mNear > 0) || !(set.mFar > set.mNear) || !std::isfinite(set.mFar))
            return {};
        const auto [x, y, z] = set.mGrid;
        // One workgroup per cluster: stay within the guaranteed 65535 groups.
        if (!x || !y || !z || x > 256 || y > 256 || z > 256 || x * y * z > 65535)
            return {};
        const std::uint32_t perCluster
            = std::clamp<std::uint32_t>(set.mMaxLightsPerCluster, 1, Render::ClusteredLightSet::MaxLightsPerCluster);
        const auto count = static_cast<std::uint32_t>(set.mPoints.size());
        ClusterFrame frame;
        frame.mClusters = x * y * z;
        auto& header = frame.mHeader;
        // Column-major: row r is (p[r], p[4 + r], p[8 + r], p[12 + r]).
        header.mRowX = { p[0], p[4], p[8], p[12] };
        header.mRowY = { p[1], p[5], p[9], p[13] };
        header.mRowW = { p[3], p[7], p[11], p[15] };
        header.mDepth = { set.mNear, set.mFar, static_cast<float>(z / std::log(set.mFar / set.mNear)), 0 };
        // No cluster can hold more lights than the frame has, which bounds
        // the index list without ever truncating a cluster.
        const std::uint32_t capacity = frame.mClusters * std::max<std::uint32_t>(1, std::min(perCluster, count));
        header.mGrid = { x, y, z, perCluster };
        header.mLights = { rawFirst, linearFirst, count, capacity };
        frame.mGridBytes = sizeof(ClusterHeader) + VkDeviceSize(frame.mClusters) * ClusterCellBytes;
        frame.mIndexBytes = sizeof(std::uint32_t) + VkDeviceSize(capacity) * sizeof(std::uint32_t);
        return frame;
    }

    bool ClusterPipeline::ensure(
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
            check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &mLayout), "Create cluster layout");
            auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            pipelineLayout.setLayoutCount = 1;
            pipelineLayout.pSetLayouts = &mLayout;
            check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &mPipelineLayout),
                "Create cluster pipeline layout");
            const auto words = load();
            auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
            moduleInfo.pCode = words.data();
            VkShaderModule module = VK_NULL_HANDLE;
            check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create cluster shader");
            auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
            compute.stage
                = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            compute.stage.module = module;
            compute.stage.pName = "main";
            compute.layout = mPipelineLayout;
            const auto created = vkCreateComputePipelines(mDevice, cache, 1, &compute, nullptr, &mPipeline);
            vkDestroyShaderModule(mDevice, module, nullptr);
            check(created, "Create cluster pipeline");
            const VkDescriptorPoolSize size{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                static_cast<std::uint32_t>(bindings.size() * frames) };
            auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            pool.maxSets = static_cast<std::uint32_t>(frames);
            pool.poolSizeCount = 1;
            pool.pPoolSizes = &size;
            check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &mPool), "Create cluster descriptor pool");
            std::vector<VkDescriptorSetLayout> layouts(frames, mLayout);
            mSets.assign(frames, VK_NULL_HANDLE);
            auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            allocate.descriptorPool = mPool;
            allocate.descriptorSetCount = static_cast<std::uint32_t>(frames);
            allocate.pSetLayouts = layouts.data();
            check(vkAllocateDescriptorSets(mDevice, &allocate, mSets.data()), "Allocate cluster sets");
            return true;
        }
        catch (const std::exception& error)
        {
            std::fprintf(stderr, "Vulkan clustered lighting disabled: %s\n", error.what());
            destroy();
            mFailed = true;
            return false;
        }
    }

    void ClusterPipeline::destroy() noexcept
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

    void ClusterPipeline::record(VkCommandBuffer commands, std::size_t frame, VkBuffer lights, VkBuffer grid,
        VkBuffer indices, const ClusterFrame& layout)
    {
        const auto set = mSets.at(frame);
        const std::array buffers{ VkDescriptorBufferInfo{ lights, 0, VK_WHOLE_SIZE },
            VkDescriptorBufferInfo{ grid, 0, layout.mGridBytes },
            VkDescriptorBufferInfo{ indices, 0, layout.mIndexBytes } };
        std::array<VkWriteDescriptorSet, 3> writes{};
        for (std::uint32_t i = 0; i < writes.size(); ++i)
        {
            writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &buffers[i];
        }
        vkUpdateDescriptorSets(mDevice, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);

        // The previous frame using these buffers has completed (frame fence),
        // but order against this frame's light upload copy.
        auto before = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        before.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0,
            nullptr, 0, nullptr);
        vkCmdUpdateBuffer(commands, grid, 0, sizeof(ClusterHeader), &layout.mHeader);
        vkCmdFillBuffer(commands, indices, 0, sizeof(std::uint32_t), 0);
        auto toCompute = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        toCompute.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toCompute.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
            &toCompute, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPipelineLayout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(commands, layout.mClusters, 1, 1);
        auto toShading = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        toShading.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toShading.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &toShading, 0, nullptr,
            0, nullptr);
    }
}
