// GPU (compute) skinning for VulkanBackend. Included by backend.cpp inside its
// anonymous namespace, directly after the VulkanBackend class definition.
//
// A skin owns its bind-pose vertices and influences in a storage buffer, plus
// a triangle index buffer shared with every skinned instance. Each instance
// (createSkinnedMesh) owns a vertex buffer that only the skinning shader
// writes. skinMesh queues one dispatch per instance; recordSkinning runs the
// queue after uploads and before the first pass of the frame, so the main
// view, shadow maps and reflections all draw the same skinned vertices.

struct SkinResource
{
    // Vertex version: bind vertices, influence offsets and influences (a
    // storage slice). Index version: triangle indices shared by instances.
    std::shared_ptr<Mesh> mBind;
    std::uint32_t mVertexCount = 0;
    std::uint32_t mBoneCount = 0;
    // Word offsets inside the storage slice.
    std::uint32_t mHeaderWord = 0;
    std::uint32_t mInfluenceWord = 0;
};

struct VulkanBackend::Skinning
{
    static constexpr VkDeviceSize SourcePageBytes = 8 * 1024 * 1024;
    static constexpr VkDeviceSize OutputPageBytes = 16 * 1024 * 1024;
    static constexpr std::uint32_t SetsPerPool = 64;

    VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
    VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
    VkPipeline mPipeline = VK_NULL_HANDLE;
    bool mFailed = false;

    Render::ResourcePool<SkinResource, Render::SkinTag> mSkins;
    Render::BufferArena<Buffer> mSourcePages{ SourcePageBytes };
    Render::BufferArena<Buffer> mOutputPages{ OutputPageBytes };

    struct Job
    {
        std::shared_ptr<SkinResource> mSkin;
        std::shared_ptr<Mesh> mOutput;
        // First vec4 of this job's matrices in mBones: transform, then bones.
        std::uint32_t mBones = 0;
    };
    std::vector<Job> mJobs;
    std::vector<std::array<float, 4>> mBones;
    std::unordered_map<const Mesh*, std::size_t> mJobIndex;

    struct FrameData
    {
        std::unique_ptr<Buffer> mUpload;
        std::unique_ptr<Buffer> mBones;
        VkDeviceSize mCapacity = 0;
        std::vector<VkDescriptorPool> mPools;
    };
    std::array<FrameData, FramesInFlight> mFrames;
};

bool VulkanBackend::supportsSkinning()
{
    if (!mSkinning)
        mSkinning = std::make_unique<Skinning>();
    auto& s = *mSkinning;
    if (s.mPipeline)
        return true;
    if (s.mFailed)
        return false;
    try
    {
        if (mProperties.limits.maxStorageBufferRange < Skinning::OutputPageBytes)
            throw std::runtime_error("storage buffer range is too small");
        std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i)
        {
            bindings[i].binding = i;
            bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        auto layoutInfo = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layoutInfo.bindingCount = bindings.size();
        layoutInfo.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &s.mLayout), "Create skinning layout");
        const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
        auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        pipelineLayout.setLayoutCount = 1;
        pipelineLayout.pSetLayouts = &s.mLayout;
        pipelineLayout.pushConstantRangeCount = 1;
        pipelineLayout.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &s.mPipelineLayout),
            "Create skinning pipeline layout");
        const auto words = readShader(mOptions.mShaderPath / "skinning.comp.spv");
        auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = words.data();
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create skinning shader");
        auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        compute.stage = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = module;
        compute.stage.pName = "main";
        compute.layout = s.mPipelineLayout;
        const auto created = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &s.mPipeline);
        vkDestroyShaderModule(mDevice, module, nullptr);
        check(created, "Create skinning pipeline");
        return true;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Vulkan GPU skinning disabled: %s\n", error.what());
        vkDestroyPipeline(mDevice, s.mPipeline, nullptr);
        vkDestroyPipelineLayout(mDevice, s.mPipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(mDevice, s.mLayout, nullptr);
        s.mPipeline = VK_NULL_HANDLE;
        s.mPipelineLayout = VK_NULL_HANDLE;
        s.mLayout = VK_NULL_HANDLE;
        s.mFailed = true;
        return false;
    }
}

Render::SkinHandle VulkanBackend::createSkin(const Render::SkinData& data)
{
    if (!supportsSkinning())
        throw std::runtime_error("Vulkan GPU skinning is unavailable");
    auto& s = *mSkinning;
    const auto vertexCount = data.mVertices.size();
    const auto& offsets = data.mInfluenceOffsets;
    if (vertexCount == 0 || data.mIndices.empty() || data.mIndices.size() % 3 != 0
        || data.mIndices.size() > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("Vulkan skin requires nonempty triangle-list vertices and indices");
    if (std::any_of(data.mIndices.begin(), data.mIndices.end(), [&](auto index) { return index >= vertexCount; }))
        throw std::invalid_argument("Vulkan skin index exceeds its vertex count");
    if (offsets.size() != vertexCount + 1 || offsets.front() != 0 || offsets.back() != data.mInfluences.size()
        || !std::is_sorted(offsets.begin(), offsets.end()))
        throw std::invalid_argument("Vulkan skin influence ranges are invalid");
    if (std::any_of(data.mInfluences.begin(), data.mInfluences.end(),
            [&](const auto& influence) { return influence.mBone >= data.mBoneCount || !std::isfinite(influence.mWeight); }))
        throw std::invalid_argument("Vulkan skin influence names an invalid bone or weight");
    const VkDeviceSize vertexBytes = data.mVertices.size_bytes();
    const VkDeviceSize headerBytes = offsets.size_bytes();
    const VkDeviceSize influenceBytes = data.mInfluences.size_bytes();
    const VkDeviceSize total = vertexBytes + headerBytes + influenceBytes;
    if (total > mProperties.limits.maxStorageBufferRange || total / 4 > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("Vulkan skin exceeds the storage buffer range");

    auto bind = std::make_shared<Mesh>();
    bind->mIndexCount = static_cast<std::uint32_t>(data.mIndices.size());
    const bool narrow = Render::narrowMeshIndices(vertexCount);
    bind->mIndexType = narrow ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    bind->mVertexBytes = total;
    bind->mIndexBytes = Render::meshIndexBytes(data.mIndices.size(), narrow);
    bind->mVertices.writable([&] {
        auto buffer = std::make_shared<GeometryBuffer>();
        buffer->mRange = s.mSourcePages.allocate(total, 16, [&](VkDeviceSize capacity) {
            return createBuffer(capacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                MemoryKind::Geometry);
        });
        return buffer;
    });
    bind->mIndices.writable([&] { return allocateGeometry(bind->mIndexBytes, 4); });

    auto staging = allocateStaging(total);
    auto* bytes = staging.mPage->mMemory.mapped() + staging.mOffset;
    std::memcpy(bytes, data.mVertices.data(), vertexBytes);
    std::memcpy(bytes + vertexBytes, offsets.data(), headerBytes);
    if (influenceBytes)
        std::memcpy(bytes + vertexBytes + headerBytes, data.mInfluences.data(), influenceBytes);
    auto indexStaging = allocateStaging(bind->mIndexBytes);
    Render::writeMeshIndices({ indexStaging.mPage->mMemory.mapped() + indexStaging.mOffset, bind->mIndexBytes },
        data.mIndices, narrow);
    Render::reserveFor(mPendingUploads, mPendingUploads.size() + 2);
    bind->mVertexUpload = mPendingUploads.size();
    mPendingUploads.push_back({ std::move(staging), bind, {}, total, false, {}, false });
    bind->mIndexUpload = mPendingUploads.size();
    mPendingUploads.push_back({ std::move(indexStaging), bind, {}, bind->mIndexBytes, true, {}, false });

    auto skin = std::make_shared<SkinResource>();
    skin->mBind = std::move(bind);
    skin->mVertexCount = static_cast<std::uint32_t>(vertexCount);
    skin->mBoneCount = data.mBoneCount;
    skin->mHeaderWord = static_cast<std::uint32_t>(vertexBytes / 4);
    skin->mInfluenceWord = static_cast<std::uint32_t>((vertexBytes + headerBytes) / 4);
    return s.mSkins.insert(std::move(skin));
}

void VulkanBackend::releaseSkin(Render::SkinHandle handle)
{
    if (!mSkinning)
        throw std::invalid_argument("Invalid or expired Vulkan skin handle");
    // Pending uploads, queued jobs and skinned meshes keep the storage alive.
    mSkinning->mSkins.erase(handle);
}

Render::MeshHandle VulkanBackend::createSkinnedMesh(Render::SkinHandle handle)
{
    if (!mSkinning)
        throw std::invalid_argument("Invalid or expired Vulkan skin handle");
    auto& s = *mSkinning;
    const auto& skin = s.mSkins.get(handle, "Invalid or expired Vulkan skin handle");
    auto mesh = std::make_shared<Mesh>();
    mesh->mIndexCount = skin->mBind->mIndexCount;
    mesh->mIndexType = skin->mBind->mIndexType;
    mesh->mIndexBytes = skin->mBind->mIndexBytes;
    mesh->mVertexBytes = std::size_t{ skin->mVertexCount } * sizeof(Render::Vertex);
    mesh->mVertices.writable([&] {
        auto buffer = std::make_shared<GeometryBuffer>();
        // Whole-vertex offsets: draws bind pages with a base vertex.
        buffer->mRange = s.mOutputPages.allocate(
            mesh->mVertexBytes, std::lcm(std::size_t{ 16 }, sizeof(Render::Vertex)), [&](VkDeviceSize capacity) {
                if (capacity > mProperties.limits.maxStorageBufferRange)
                    throw std::invalid_argument("Vulkan skinned mesh exceeds the storage buffer range");
                return createBuffer(capacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    MemoryKind::Geometry);
            });
        return buffer;
    });
    mesh->mIndices.writable([&] { return skin->mBind->mIndices.current(); });
    return mMeshes.insert(std::move(mesh));
}

void VulkanBackend::skinMesh(Render::MeshHandle outputHandle, Render::SkinHandle skinHandle,
    std::span<const Render::SkinMatrix> bones, const Render::SkinMatrix& transform)
{
    if (!mSkinning)
        throw std::invalid_argument("Invalid or expired Vulkan skin handle");
    auto& s = *mSkinning;
    const auto& skin = s.mSkins.get(skinHandle, "Invalid or expired Vulkan skin handle");
    const auto& output = mMeshes.get(outputHandle, "Invalid or expired Vulkan skinned mesh handle");
    if (bones.size() != skin->mBoneCount
        || output->mVertexBytes != std::size_t{ skin->mVertexCount } * sizeof(Render::Vertex)
        || output->mIndices.current() != skin->mBind->mIndices.current())
        throw std::invalid_argument("Vulkan skinning request does not match its skin");
    std::uint32_t first = 0;
    const auto [found, inserted] = s.mJobIndex.try_emplace(output.get(), s.mJobs.size());
    if (inserted)
    {
        const auto rows = 3 * (bones.size() + 1);
        if (s.mBones.size() + rows > std::numeric_limits<std::uint32_t>::max())
            throw std::length_error("Too many Vulkan skinning matrices in one frame");
        first = static_cast<std::uint32_t>(s.mBones.size());
        Render::reserveFor(s.mBones, s.mBones.size() + rows);
        s.mBones.resize(s.mBones.size() + rows);
        Render::reserveFor(s.mJobs, s.mJobs.size() + 1);
        s.mJobs.push_back({ skin, output, first });
    }
    else
        first = s.mJobs[found->second].mBones;
    const auto store = [&](std::size_t matrix, const Render::SkinMatrix& rows) {
        for (std::size_t row = 0; row < 3; ++row)
            std::copy_n(rows.begin() + row * 4, 4, s.mBones[first + 3 * matrix + row].begin());
    };
    store(0, transform);
    for (std::size_t i = 0; i < bones.size(); ++i)
        store(i + 1, bones[i]);
}

void VulkanBackend::recordSkinning(Frame& frame)
{
    if (!mSkinning)
        return;
    auto& s = *mSkinning;
    if (mSubmission % 16 == 0)
    {
        s.mSourcePages.trim(8 * 1024 * 1024, 8);
        s.mOutputPages.trim(16 * 1024 * 1024, 8);
    }
    if (s.mJobs.empty() || !s.mPipeline)
        return;
    const auto commands = frame.mCommands;
    auto& data = s.mFrames[static_cast<std::size_t>(&frame - mFrames.data())];
    // This frame slot's previous submission has completed: its descriptor
    // pools and matrix buffers are free for reuse.
    for (const auto pool : data.mPools)
        check(vkResetDescriptorPool(mDevice, pool, 0), "Recycle skinning descriptors");
    const VkDeviceSize matrixBytes = s.mBones.size() * sizeof(s.mBones.front());
    if (data.mCapacity < matrixBytes)
    {
        const auto capacity = std::max({ matrixBytes, data.mCapacity * 2, VkDeviceSize{ 64 * 1024 } });
        data.mUpload = createBuffer(capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryKind::Upload);
        data.mBones = createBuffer(
            capacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryKind::Geometry);
        data.mCapacity = capacity;
    }
    std::memcpy(data.mUpload->mMemory.mapped(), s.mBones.data(), matrixBytes);
    const auto timing = beginTiming(frame, "GPU skinning");
    const VkBufferCopy copy{ 0, 0, matrixBytes };
    vkCmdCopyBuffer(commands, data.mUpload->mBuffer, data.mBones->mBuffer, 1, &copy);
    // Uploaded matrices, bind data and indices become readable; earlier
    // frames finish reading and writing reused skinned vertex buffers.
    auto before = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    before.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(commands,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, s.mPipeline);

    std::size_t poolIndex = 0;
    const auto allocateSet = [&]() -> VkDescriptorSet {
        auto info = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        info.descriptorSetCount = 1;
        info.pSetLayouts = &s.mLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        for (; poolIndex < data.mPools.size(); ++poolIndex)
        {
            info.descriptorPool = data.mPools[poolIndex];
            const auto result = vkAllocateDescriptorSets(mDevice, &info, &set);
            if (result == VK_SUCCESS)
                return set;
            if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                check(result, "Allocate skinning descriptor");
        }
        const VkDescriptorPoolSize size{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * Skinning::SetsPerPool };
        auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.maxSets = Skinning::SetsPerPool;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        VkDescriptorPool created = VK_NULL_HANDLE;
        check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &created), "Create skinning descriptor pool");
        data.mPools.push_back(created);
        poolIndex = data.mPools.size() - 1;
        info.descriptorPool = created;
        check(vkAllocateDescriptorSets(mDevice, &info, &set), "Allocate skinning descriptor");
        return set;
    };

    VkBuffer boundSource = VK_NULL_HANDLE, boundOutput = VK_NULL_HANDLE;
    Render::reserveFor(frame.mResources, frame.mResources.size() + s.mJobs.size() * 2);
    for (const auto& job : s.mJobs)
    {
        const auto& skin = *job.mSkin;
        const auto& source = skin.mBind->mVertices.current()->mRange;
        const auto& output = job.mOutput->mVertices.current()->mRange;
        if (source.page().mBuffer != boundSource || output.page().mBuffer != boundOutput)
        {
            boundSource = source.page().mBuffer;
            boundOutput = output.page().mBuffer;
            const auto set = allocateSet();
            const std::array buffers{ VkDescriptorBufferInfo{ boundSource, 0, VK_WHOLE_SIZE },
                VkDescriptorBufferInfo{ boundOutput, 0, VK_WHOLE_SIZE },
                VkDescriptorBufferInfo{ data.mBones->mBuffer, 0, matrixBytes } };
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
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            vkCmdBindDescriptorSets(
                commands, VK_PIPELINE_BIND_POINT_COMPUTE, s.mPipelineLayout, 0, 1, &set, 0, nullptr);
        }
        const auto sourceWord = static_cast<std::uint32_t>(source.offset() / 4);
        const std::array<std::uint32_t, 8> parameters{ sourceWord, sourceWord + skin.mHeaderWord,
            sourceWord + skin.mInfluenceWord, static_cast<std::uint32_t>(output.offset() / 4), job.mBones,
            skin.mVertexCount, skin.mBoneCount, 0 };
        vkCmdPushConstants(commands, s.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters),
            parameters.data());
        vkCmdDispatch(commands, (skin.mVertexCount + 63) / 64, 1, 1);
        frame.mResources.push_back(job.mSkin);
        if (job.mOutput->mLastSubmission != mSubmission)
        {
            frame.mResources.push_back(job.mOutput);
            retainGeometry(frame, job.mOutput->mVertices.current());
            retainGeometry(frame, job.mOutput->mIndices.current());
            job.mOutput->mLastSubmission = mSubmission;
        }
    }
    auto after = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    after.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1,
        &after, 0, nullptr, 0, nullptr);
    endTiming(frame, timing);
    s.mJobs.clear();
    s.mBones.clear();
    s.mJobIndex.clear();
}

void VulkanBackend::destroySkinning() noexcept
{
    if (!mSkinning)
        return;
    auto& s = *mSkinning;
    for (auto& data : s.mFrames)
    {
        for (const auto pool : data.mPools)
            vkDestroyDescriptorPool(mDevice, pool, nullptr);
        data = {};
    }
    vkDestroyPipeline(mDevice, s.mPipeline, nullptr);
    vkDestroyPipelineLayout(mDevice, s.mPipelineLayout, nullptr);
    vkDestroyDescriptorSetLayout(mDevice, s.mLayout, nullptr);
    s.mJobs.clear();
    s.mJobIndex.clear();
    s.mSkins = {};
    s.mSourcePages.clear();
    s.mOutputPages.clear();
    mSkinning.reset();
}
