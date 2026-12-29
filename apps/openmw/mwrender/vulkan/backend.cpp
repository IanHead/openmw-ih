#include "backend.hpp"

#include "check.hpp"
#include "clusteredlighting.hpp"
#include "instanceculling.hpp"
#include "memory.hpp"
#include "pipelineworker.hpp"

#include <components/render/bindlessslots.hpp>
#include <components/render/bufferarena.hpp>
#include <components/render/bufferversions.hpp>
#include <components/render/cachesweep.hpp>
#include <components/render/capture.hpp>
#include <components/render/colorspace.hpp>
#include <components/render/framecache.hpp>
#include <components/render/memorypolicy.hpp>
#include <components/render/meshindices.hpp>
#include <components/render/pipelinecache.hpp>
#include <components/render/raster.hpp>
#include <components/render/reserve.hpp>
#include <components/render/resourcepool.hpp>
#include <components/render/texture.hpp>
#include <components/render/uploadpages.hpp>

#include <SDL_events.h>
#include <SDL_vulkan.h>

#ifdef OPENMW_VULKAN_FSR
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MWRender::Vulkan
{
    namespace
    {
        constexpr std::size_t FramesInFlight = 2;
        // Once a frame has been culled and prepared (often 10-30 ms of CPU work),
        // block until it can be submitted instead of discarding it after a short
        // poll: under FIFO/vsync the swapchain image routinely arrives a few ms
        // later, and a discarded frame repeats all of that work. Still bounded,
        // so a lost device or hung compositor cannot freeze the game forever.
        constexpr std::uint64_t PreparedFrameWaitNs = 1'000'000'000;
        // Bindless texture array size: bounded by device limits and by this cap
        // (descriptor memory grows with capacity); smaller devices fall back.
        constexpr std::uint32_t MaxBindlessSlots = 1u << 17;
        constexpr std::uint32_t MinBindlessSlots = 4096;

        constexpr VkFormat textureFormat(Render::TextureFormat format, bool srgb)
        {
            switch (format)
            {
                case Render::TextureFormat::RGBA8:
                    return srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
                case Render::TextureFormat::BGRA8:
                    return srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
                case Render::TextureFormat::RGB8:
                    return srgb ? VK_FORMAT_R8G8B8_SRGB : VK_FORMAT_R8G8B8_UNORM;
                case Render::TextureFormat::BGR8:
                    return srgb ? VK_FORMAT_B8G8R8_SRGB : VK_FORMAT_B8G8R8_UNORM;
                case Render::TextureFormat::R8:
                case Render::TextureFormat::Luminance8:
                    return srgb ? VK_FORMAT_R8_SRGB : VK_FORMAT_R8_UNORM;
                case Render::TextureFormat::RG8:
                    return srgb ? VK_FORMAT_R8G8_SRGB : VK_FORMAT_R8G8_UNORM;
                case Render::TextureFormat::LuminanceAlpha8:
                    // Alpha must stay linear; decoding both channels as sRGB is incorrect.
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8_UNORM;
                case Render::TextureFormat::Alpha8:
                    return VK_FORMAT_R8_UNORM;
                case Render::TextureFormat::RGBA32F:
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_R32G32B32A32_SFLOAT;
                case Render::TextureFormat::BC6Unsigned:
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_BC6H_UFLOAT_BLOCK;
                case Render::TextureFormat::BC6Signed:
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_BC6H_SFLOAT_BLOCK;
                case Render::TextureFormat::BC7RGBA:
                    return srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
                case Render::TextureFormat::Count:
                    return VK_FORMAT_UNDEFINED;
                case Render::TextureFormat::BC1RGB:
                    return srgb ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK;
                case Render::TextureFormat::BC1RGBA:
                    return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
                case Render::TextureFormat::BC2:
                    return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
                case Render::TextureFormat::BC3:
                    return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
                case Render::TextureFormat::BC4:
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_BC4_UNORM_BLOCK;
                case Render::TextureFormat::BC5:
                    return srgb ? VK_FORMAT_UNDEFINED : VK_FORMAT_BC5_UNORM_BLOCK;
            }
            return VK_FORMAT_UNDEFINED;
        }

        constexpr VkComponentMapping textureComponents(Render::TextureFormat format)
        {
            constexpr std::array components{ VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ZERO,
                VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                VK_COMPONENT_SWIZZLE_A };
            const auto channels = Render::textureSwizzle(format);
            return { components[static_cast<unsigned>(channels[0])], components[static_cast<unsigned>(channels[1])],
                components[static_cast<unsigned>(channels[2])], components[static_cast<unsigned>(channels[3])] };
        }
        static_assert(textureFormat(Render::TextureFormat::LuminanceAlpha8, true) == VK_FORMAT_UNDEFINED);
        static_assert(textureFormat(Render::TextureFormat::Alpha8, true) == VK_FORMAT_R8_UNORM);
        static_assert(textureComponents(Render::TextureFormat::Alpha8).a == VK_COMPONENT_SWIZZLE_R);

        VkSamplerAddressMode textureWrap(Render::TextureWrap wrap)
        {
            switch (wrap)
            {
                case Render::TextureWrap::Repeat:
                    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
                case Render::TextureWrap::Mirror:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                case Render::TextureWrap::Clamp:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case Render::TextureWrap::Border:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            }
            throw std::invalid_argument("Unknown Vulkan texture wrapping mode");
        }

        constexpr std::size_t TargetFormats = static_cast<std::size_t>(Render::TargetFormat::Count);
        constexpr std::size_t TextureFormats = static_cast<std::size_t>(Render::TextureFormat::Count);
        constexpr std::array TargetVkFormats{ VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_R8_UNORM, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
            VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_R8_UNORM };
        static_assert(TargetVkFormats.size() == TargetFormats);
        bool hasNormals(Render::TargetFormat format)
        {
            return format == Render::TargetFormat::SceneRGBA8 || format == Render::TargetFormat::SceneRGBA16F;
        }
        struct TargetPasses
        {
            VkRenderPass mClear = VK_NULL_HANDLE;
            VkRenderPass mLoad = VK_NULL_HANDLE;
            VkRenderPass mOverwrite = VK_NULL_HANDLE;
            VkRenderPass mResume = VK_NULL_HANDLE;
            VkRenderPass mDiscardDepthClear = VK_NULL_HANDLE;
            VkRenderPass mDiscardDepthLoad = VK_NULL_HANDLE;
        };

        struct Sampler
        {
            VkDevice mDevice;
            VkSampler mSampler = VK_NULL_HANDLE;
            Render::SamplerState mState;
            explicit Sampler(VkDevice device, const Render::SamplerState& state)
                : mDevice(device)
                , mState(state)
            {
            }
            ~Sampler() { vkDestroySampler(mDevice, mSampler, nullptr); }
        };

        struct Buffer
        {
            VkDevice mDevice;
            VkBuffer mBuffer = VK_NULL_HANDLE;
            Allocation mMemory;
            VkDeviceSize mSize = 0;
            std::uint64_t mLastUploadSubmission = 0;
            // Buffers alive: every one must be gone before its device is
            // destroyed (checked by ~VulkanBackend), or its destructor aborts
            // in the Vulkan loader.
            static inline std::atomic<int> sLive{ 0 };
            explicit Buffer(VkDevice device)
                : mDevice(device)
            {
                sLive.fetch_add(1, std::memory_order_relaxed);
            }
            Buffer(const Buffer&) = delete;
            Buffer& operator=(const Buffer&) = delete;
            ~Buffer()
            {
                vkDestroyBuffer(mDevice, mBuffer, nullptr);
                sLive.fetch_sub(1, std::memory_order_relaxed);
            }
        };

        struct GeometryBuffer
        {
            Render::BufferArena<Buffer>::Slice mRange;
            std::uint64_t mLastSubmission = 0;
        };

        struct Mesh
        {
            Render::BufferVersions<GeometryBuffer> mVertices;
            Render::BufferVersions<GeometryBuffer> mIndices;
            std::uint32_t mIndexCount = 0;
            VkIndexType mIndexType = VK_INDEX_TYPE_UINT32;
            std::size_t mVertexBytes = 0;
            std::size_t mIndexBytes = 0;
            std::optional<std::size_t> mVertexUpload;
            std::optional<std::size_t> mIndexUpload;
            std::uint64_t mLastSubmission = 0;
        };

        // Immutable per-instance placements (Render::MeshInstance array) of
        // hardware-instanced draws, resident in the geometry pages.
        struct InstanceSet
        {
            std::shared_ptr<GeometryBuffer> mBuffer;
            std::uint32_t mCount = 0;
            std::optional<std::size_t> mUpload;
            Render::InstanceBounds mBounds;
        };

        // Shadow casters at rest (Render::Caster): one CasterRecord each,
        // sorted so that those of a batch are drawn by one command.
        struct CasterSet
        {
            struct Batch
            {
                VkBuffer mVertices, mIndices;
                VkIndexType mIndexType;
                bool mDoubleSided, mFlipWinding;
                std::uint32_t mFirst = 0, mCount = 0;
            };
            std::shared_ptr<InstanceSet> mRecords;
            std::vector<Batch> mBatches;
            std::vector<std::shared_ptr<GeometryBuffer>> mGeometry;
            std::uint64_t mLastSubmission = 0;
        };

        struct DescriptorPage
        {
            VkDevice mDevice;
            VkDescriptorPool mPool = VK_NULL_HANDLE;
            std::uint32_t mLive = 0;
            bool mShuttingDown = false;
            explicit DescriptorPage(VkDevice device)
                : mDevice(device)
            {
            }
            ~DescriptorPage() { vkDestroyDescriptorPool(mDevice, mPool, nullptr); }
        };

        // Bindless texture array: one update-after-bind, partially bound set of
        // combined image samplers holding every resident 2D texture. Slot zero
        // is the white fallback; images own their slot until destruction.
        struct BindlessTable
        {
            VkDevice mDevice;
            VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
            VkDescriptorPool mPool = VK_NULL_HANDLE;
            VkDescriptorSet mSet = VK_NULL_HANDLE;
            Render::BindlessSlots mSlots;
            // Written into released slots so no descriptor names a destroyed view.
            VkDescriptorImageInfo mFallback{};
            // Latest recorded submission; releases wait for it to retire.
            std::uint64_t mSubmission = 0;
            bool mShuttingDown = false;
            bool mExhaustedReported = false;
            BindlessTable(VkDevice device, std::uint32_t capacity, std::uint64_t reuseDelay)
                : mDevice(device)
                , mSlots(capacity, 1, reuseDelay)
            {
            }
            BindlessTable(const BindlessTable&) = delete;
            BindlessTable& operator=(const BindlessTable&) = delete;
            void write(std::uint32_t slot, const VkDescriptorImageInfo& image) const
            {
                auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                write.dstSet = mSet;
                write.dstBinding = 0;
                write.dstArrayElement = slot;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &image;
                vkUpdateDescriptorSets(mDevice, 1, &write, 0, nullptr);
            }
            void release(std::uint32_t slot) noexcept
            {
                if (mShuttingDown || !slot)
                    return;
                try
                {
                    // Frames that sampled this image have retired (they retain it),
                    // so the slot is unused by pending work and may be rewritten.
                    if (mFallback.imageView)
                        write(slot, mFallback);
                    mSlots.release(slot, mSubmission);
                }
                catch (...)
                {
                    // Leak the slot rather than throw from a destructor.
                }
            }
        };

        struct Image
        {
            VkDevice mDevice;
            VkImage mImage = VK_NULL_HANDLE;
            VkImageView mView = VK_NULL_HANDLE;
            VkImageView mAttachmentView = VK_NULL_HANDLE;
            std::shared_ptr<DescriptorPage> mPool;
            VkDescriptorSet mDescriptor = VK_NULL_HANDLE;
            // Bindless array slot for mView/mSampler (zero: none, white fallback).
            std::shared_ptr<BindlessTable> mBindless;
            std::uint32_t mBindlessSlot = 0;
            Allocation mMemory;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            std::uint32_t mMipLevels = 1;
            // Only immutable uploaded 2D textures may share image/sampler views.
            std::optional<Render::TextureFormat> mTextureFormat;
            bool mSrgb = false;
            std::shared_ptr<Image> mStorage;
            std::size_t mSamplerViews = 0;
            VkSampler mSampler = VK_NULL_HANDLE;
            bool mTarget = false;
            bool mUsesMipmaps = false, mMipsDirty = false, mDepthReadOnly = false;
            VkImageAspectFlags mAspect = VK_IMAGE_ASPECT_COLOR_BIT;
            VkPipelineStageFlags mReaders = 0, mWriter = 0;
            VkPipelineStageFlags mVisible = 0;
            Render::TargetFormat mTargetFormat = Render::TargetFormat::RGBA8;
            VkFramebuffer mFramebuffer = VK_NULL_HANDLE;
            std::shared_ptr<Image> mDepth;
            std::shared_ptr<Image> mNormals;
            std::shared_ptr<Image> mWorldDepth;
            bool mWorldDepthInitialized = false;
            std::shared_ptr<Image> mWaterDepth;
            bool mWaterDepthInitialized = false;
            // Water snapshots only (createWaterSnapshot): the scene colour copied
            // with the depth for screen-space reflections. mDescriptor is a
            // water set binding this depth (0) and the colour or white (1).
            std::shared_ptr<Image> mWaterColor;
            VkFormat mWaterColorFormat = VK_FORMAT_UNDEFINED;
            bool mWaterColorInitialized = false;
            std::optional<std::size_t> mUpload;
            std::uint64_t mLastSubmission = 0;
            // As Buffer::sLive.
            static inline std::atomic<int> sLive{ 0 };
            explicit Image(VkDevice device)
                : mDevice(device)
            {
                sLive.fetch_add(1, std::memory_order_relaxed);
            }
            Image(const Image&) = delete;
            Image& operator=(const Image&) = delete;
            ~Image()
            {
                sLive.fetch_sub(1, std::memory_order_relaxed);
                if (mBindless)
                    mBindless->release(mBindlessSlot);
                if (mDescriptor)
                {
                    if (!mPool->mShuttingDown)
                        vkFreeDescriptorSets(mDevice, mPool->mPool, 1, &mDescriptor);
                    --mPool->mLive;
                }
                vkDestroyFramebuffer(mDevice, mFramebuffer, nullptr);
                if (mStorage)
                    --mStorage->mSamplerViews;
                else
                {
                    vkDestroyImageView(mDevice, mAttachmentView, nullptr);
                    vkDestroyImageView(mDevice, mView, nullptr);
                    vkDestroyImage(mDevice, mImage, nullptr);
                }
            }
        };

        struct EffectObjects
        {
            VkDevice mDevice;
            VkDescriptorSetLayout mDescriptorLayout = VK_NULL_HANDLE;
            VkPipelineLayout mLayout = VK_NULL_HANDLE;
            std::array<VkShaderModule, 2> mModules{};
            explicit EffectObjects(VkDevice device)
                : mDevice(device)
            {
            }
            ~EffectObjects()
            {
                for (auto module : mModules)
                    vkDestroyShaderModule(mDevice, module, nullptr);
                vkDestroyPipelineLayout(mDevice, mLayout, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mDescriptorLayout, nullptr);
            }
        };
        struct Effect
        {
            struct PipelineEntry
            {
                PipelineWorker::Value mReady;
                std::future<PipelineWorker::Value> mPending;
                std::exception_ptr mError;
            };
            std::shared_ptr<EffectObjects> mObjects;
            std::future<PipelineWorker::Value> mObjectsPending;
            bool mObjectsReady = false;
            std::exception_ptr mObjectsError;
            std::map<std::tuple<std::size_t, VkFormat, Render::EffectBlend>, PipelineEntry> mPipelines;
            bool mVertexTextureReads = true;
            std::vector<Render::EffectBinding> mBindings;
            explicit Effect(VkDevice device)
                : mObjects(std::make_shared<EffectObjects>(device))
            {
            }
        };

        using Staging = Render::UploadPages<Buffer>::Slice;

        struct Upload
        {
            Staging mStaging;
            std::shared_ptr<Mesh> mMesh;
            std::shared_ptr<Image> mImage;
            VkDeviceSize mSize = 0;
            bool mIndices = false;
            std::vector<VkBufferImageCopy> mImageCopies;
            bool mGenerateMipmaps = false;
            std::shared_ptr<GeometryBuffer> mPreserve{};
            std::shared_ptr<InstanceSet> mInstances{};
        };

        struct Frame
        {
            VkCommandPool mPool = VK_NULL_HANDLE;
            VkCommandBuffer mCommands = VK_NULL_HANDLE;
            VkFence mFence = VK_NULL_HANDLE;
            VkSemaphore mAcquired = VK_NULL_HANDLE;
            // Second image for an FSR-generated frame.
            VkSemaphore mAcquired2 = VK_NULL_HANDLE;
            std::vector<std::shared_ptr<Buffer>> mUploads;
            std::vector<std::shared_ptr<void>> mResources;
            std::unique_ptr<Buffer> mInstanceUpload;
            std::unique_ptr<Buffer> mInstances;
            std::size_t mInstanceCapacity = 0;
            // Host-visible VkDrawIndexedIndirectCommand array for merged draws,
            // filled while recording; at most one command per logical draw,
            // plus one per depth pre-pass member.
            std::unique_ptr<Buffer> mIndirect;
            std::size_t mIndirectCapacity = 0;
            // Host-visible InstancedDrawRecord array, bound as a zero-stride
            // instance-rate vertex stream by hardware-instanced draws.
            std::unique_ptr<Buffer> mInstancedDraws;
            std::size_t mInstancedDrawCapacity = 0;
            // What InstanceCullPipeline leaves of the placements, and one
            // indirect command for each instanced draw it handles.
            std::unique_ptr<Buffer> mVisibleInstances;
            std::size_t mVisibleInstanceCapacity = 0;
            std::unique_ptr<Buffer> mInstanceCommands;
            std::size_t mInstanceCommandCapacity = 0;
            // One command for each caster of each draw of a CasterSet.
            std::unique_ptr<Buffer> mCasterCommands;
            std::size_t mCasterCommandCapacity = 0;
            std::unique_ptr<Buffer> mLightUpload;
            std::unique_ptr<Buffer> mLights;
            std::size_t mLightCapacity = 0;
            // Clustered lighting grid (header + cells) and index list.
            std::unique_ptr<Buffer> mClusterGrid, mClusterIndices;
            VkDescriptorSet mDataDescriptor = VK_NULL_HANDLE;
            std::vector<VkDescriptorPool> mEffectPools;
            std::size_t mEffectPoolIndex = 0;
            std::vector<VkDescriptorPool> mPersistentEffectPools;
            struct EffectDescriptor
            {
                VkDescriptorSet mSet = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                std::shared_ptr<EffectObjects> mObjects;
                std::vector<VkDescriptorBufferInfo> mBuffers;
                std::vector<VkDescriptorImageInfo> mImages;
                std::vector<std::shared_ptr<Image>> mRetainedImages;
            };
            std::vector<EffectDescriptor> mEffectDescriptors;
            std::size_t mEffectDescriptorsUsed = 0;
            std::vector<std::shared_ptr<Buffer>> mUniformPages;
            std::size_t mUniformPage = 0;
            VkDeviceSize mUniformOffset = 0;
            struct UniformSlice
            {
                std::size_t mSize = 0, mInputSize = 0;
                VkDescriptorBufferInfo mBuffer{};
            };
            // Inputs are immutable for renderPasses(). Shared engine spans need
            // one staging copy, even when many effects bind the same block.
            Render::FrameCache<const std::byte*, UniformSlice> mEffectUniforms;
            std::optional<std::uint32_t> mAcquiredImage;
            std::shared_ptr<Image> mWaterDepth;
            bool mWaterDepthInitialized = false;
            // Terrain-only colour/depth captured before blended objects draw.
            std::shared_ptr<Image> mTerrainColor, mTerrainDepth;
            bool mTerrainColorInitialized = false, mTerrainDepthInitialized = false;
            VkFormat mTerrainColorFormat = VK_FORMAT_UNDEFINED;
            // Per-pass opaque depth snapshots for soft particles, reused across frames.
            std::vector<std::shared_ptr<Image>> mSoftDepths;
            // Depth of the hands in first person alone, for the bloom.
            std::shared_ptr<Image> mHandDepth;
            // GPU occlusion tiles written by this frame, read after its fence.
            std::unique_ptr<Buffer> mOcclusionBuffer;
            std::uint64_t mOcclusionTag = 0;
            std::uint32_t mOcclusionWidth = 0, mOcclusionHeight = 0;
            // Frame-wide point-light shadow inputs written into every data set.
            std::shared_ptr<Image> mPointShadowAtlas;
            VkDescriptorBufferInfo mPointShadowBuffer{};
            VkQueryPool mQueries = VK_NULL_HANDLE;
            struct Region
            {
                std::string mName;
                unsigned mStart, mEnd;
            };
            std::vector<Region> mRegions;
            unsigned mQueryCount = 0;
        };

        // Timestamp queries per frame: two per timed pass, plus one per change
        // of content kind inside a pass with category timings.
        constexpr unsigned TimingQueries = 4096;
        // Content kinds timed inside a pass (Render::Pass::mCategoryTimings).
        enum class TimingCategory : std::uint8_t
        {
            Terrain,
            Statics,
            Objects,
            Actors,
            AlphaTested,
            Groundcover,
            Water,
            Transparent,
            Particles,
            Sky,
            Distortion,
            Other,
            DepthPrepass,
            TerrainSnapshot,
            WaterSnapshot,
            TerrainOccluders,
            AmbientOcclusionDepth,
            Count
        };
        constexpr std::array<std::string_view, static_cast<std::size_t>(TimingCategory::Count)> TimingCategoryNames{
            "terrain", "statics", "objects", "actors", "alpha-tested", "groundcover", "water", "transparent",
            "particles", "sky", "distortion", "other", "depth pre-pass", "terrain snapshot", "water snapshot",
            "terrain occluders", "ambient occlusion depth"
        };

        // 15-16: clustered lighting grid and index list (clusteredlighting.hpp).
        // 18-21: physical sky view table, star map, Masser and Secunda.
        // 28: the sun's rays between the clouds (skyrays.comp).
        // 29-30: shade on distant land (distantland.comp), 31 its relief, 32 mist, 33 caustics,
        // 34 ripples in the water (ripples.comp).
        constexpr unsigned DataBindingCount = 35;
        constexpr bool isDataStorageBinding(unsigned binding)
        {
            return binding < 2 || binding == 15 || binding == 16;
        }
        constexpr std::size_t BlendCount = 5;
        constexpr std::size_t DepthStride = BlendCount * 4;
        constexpr std::size_t CompareStride = DepthStride * 3;
        constexpr std::size_t RasterKeys = CompareStride * 8;
        // Must match the specialization constant in basic.vert/basic.frag.
        enum class MaterialShader : std::uint32_t
        {
            Surface,
            Water,
            Sky,
            Distortion,
            Overlay,
            SolidSurface,
            Shadow,
            SurfaceShadowed,
            SolidSurfaceShadowed,
            PbrSurface,
            PbrSolidSurface,
            PbrSurfaceShadowed,
            PbrSolidSurfaceShadowed,
            PbrBake,
            // Depth pre-pass of solid opaque surfaces: the basic vertex
            // module alone (position only), no fragment stage, no colour
            // writes. Placed here so it is neither PBR nor instanced.
            DepthOnly,
            // Hardware-instanced (groundcover) surfaces. These use the
            // instanced vertex modules and input layout with the fragment
            // module and specialization constant of their base material.
            InstancedSurface,
            InstancedSurfaceShadowed,
            PbrInstancedSurface,
            PbrInstancedSurfaceShadowed,
            // Terrain occluders: DepthOnly, with the surface pushed away from
            // the viewer by the distance in the draw's push constants (see
            // the terrain occluder shell in renderFrame). basic.vert tests
            // this value.
            DepthShell,
            // Shadow casters that test neither alpha nor a clip plane: the
            // Shadow material's vertex stage and raster state without its
            // fragment stage, which would only sample a texture to discard
            // nothing. Depth is all a shadow map keeps.
            ShadowSolid,
            // Falling rain (Render::Draw::mRain); rain.glsl tests this value.
            Rain,
            // Steps of the bloom (Render::Draw::mBloom); bloom.glsl tests this value.
            Bloom,
            // Depth pre-pass of alpha-tested surfaces: DepthOnly with a
            // fragment stage that discards. basic.vert and basic.frag test
            // this value.
            DepthCutout,
            // The same for hardware-instanced (groundcover) surfaces.
            InstancedDepthCutout,
            Count
        };
        constexpr bool isInstanced(MaterialShader shader)
        {
            return (shader >= MaterialShader::InstancedSurface && shader <= MaterialShader::PbrInstancedSurfaceShadowed)
                || shader == MaterialShader::InstancedDepthCutout;
        }
        constexpr bool isPbr(MaterialShader shader)
        {
            return (shader >= MaterialShader::PbrSurface && shader <= MaterialShader::PbrBake)
                || shader == MaterialShader::PbrInstancedSurface
                || shader == MaterialShader::PbrInstancedSurfaceShadowed;
        }
        // The material the shaders are specialized for.
        constexpr MaterialShader baseMaterial(MaterialShader shader)
        {
            switch (shader)
            {
                case MaterialShader::InstancedSurface:
                    return MaterialShader::Surface;
                case MaterialShader::InstancedSurfaceShadowed:
                    return MaterialShader::SurfaceShadowed;
                case MaterialShader::PbrInstancedSurface:
                    return MaterialShader::PbrSurface;
                case MaterialShader::PbrInstancedSurfaceShadowed:
                    return MaterialShader::PbrSurfaceShadowed;
                case MaterialShader::ShadowSolid:
                    return MaterialShader::Shadow;
                case MaterialShader::InstancedDepthCutout:
                    return MaterialShader::DepthCutout;
                default:
                    return shader;
            }
        }
        static_assert(static_cast<unsigned>(MaterialShader::PbrSurface) == 9
            && static_cast<unsigned>(MaterialShader::PbrBake) == 13);
        // basic.vert tests this value.
        static_assert(static_cast<unsigned>(MaterialShader::DepthOnly) == 14);
        static_assert(static_cast<unsigned>(MaterialShader::DepthShell) == 19);
        static_assert(static_cast<unsigned>(MaterialShader::Rain) == 21);
        static_assert(static_cast<unsigned>(MaterialShader::Bloom) == 22);
        static_assert(static_cast<unsigned>(MaterialShader::DepthCutout) == 23);
        constexpr bool isSolidSurface(MaterialShader shader)
        {
            return shader == MaterialShader::SolidSurface || shader == MaterialShader::SolidSurfaceShadowed
                || shader == MaterialShader::PbrSolidSurface || shader == MaterialShader::PbrSolidSurfaceShadowed;
        }
        // Depth pre-pass bias, in units of the depth format's resolution
        // (constant) and of the primitive's depth slope: pre-pass depth must
        // never be nearer than the depth the shading draw produces, also for
        // strict depth comparisons.
        constexpr float PrepassDepthBias = 4;
        constexpr float PrepassDepthSlopeBias = 1;
        // Smallest number of solid draws worth a pre-pass of their group.
        constexpr std::size_t PrepassMinimumDraws = 8;

        // Total order of finite floats as unsigned integers.
        constexpr std::uint32_t sortableDepth(float value)
        {
            const auto bits = std::bit_cast<std::uint32_t>(value);
            return bits & 0x80000000u ? ~bits : bits | 0x80000000u;
        }
        constexpr std::size_t PipelinesPerTarget = RasterKeys * static_cast<std::size_t>(MaterialShader::Count);

        template <class T>
        std::uint64_t handleBits(T handle)
        {
            if constexpr (std::is_pointer_v<T>)
                return reinterpret_cast<std::uintptr_t>(handle);
            else
                return static_cast<std::uint64_t>(handle);
        }

        struct PreparedDraw
        {
            Mesh* mMesh;
            Image* mTexture;
            Image* mMask;
            std::size_t mPipeline;
            std::size_t mRasterKey;
            bool mClearDepthBefore;
            std::uint32_t mIndexCount;
            std::array<float, 8> mFog;
            bool mWater = false;
            VkDescriptorSet mDataDescriptor = VK_NULL_HANDLE;
            bool mReversedDepth = false;
            std::array<float, 2> mDepthBias{};
            VkDescriptorSet mPbrDescriptor = VK_NULL_HANDLE;
            std::uint32_t mPbrFlags = 0;
            std::array<Image*, 2> mPbrTargets{};
            // Set 4: legacy material maps (dark, detail, decal, emissive).
            VkDescriptorSet mLegacyDescriptor = VK_NULL_HANDLE;
            std::array<std::uint32_t, 4> mLegacySlots{};
            bool mTerrainBlend = false;
            bool mSoftParticles = false;
            bool mFreshSoftDepth = false;
            // PBR material (also with bindless maps, where mPbrDescriptor is null).
            bool mPbr = false;
            // Geometry bindings resolved once per frame: page buffers bound at
            // these offsets, with the mesh's first index and base vertex.
            VkBuffer mVertexBuffer = VK_NULL_HANDLE;
            VkBuffer mIndexBuffer = VK_NULL_HANDLE;
            VkDeviceSize mVertexBinding = 0;
            VkDeviceSize mIndexBinding = 0;
            std::int32_t mBaseVertex = 0;
            std::uint32_t mFirstIndex = 0;
            VkIndexType mIndexType = VK_INDEX_TYPE_UINT32;
            // Bindless slots: diffuse, mask; PBR normal, specular, properties, emissive.
            std::array<std::uint32_t, 2> mTextureSlots{};
            std::array<std::uint32_t, 4> mPbrSlots{};
            // Shades point lights from the frame's cluster grid.
            bool mClusteredLights = false;
            // Hardware instancing (zero count: an ordinary draw): placements
            // bound at vertex binding 1, and this draw's record in the frame's
            // instanced-draw stream, bound at binding 2.
            VkBuffer mInstanceBuffer = VK_NULL_HANDLE;
            VkDeviceSize mInstanceBinding = 0;
            std::uint32_t mInstanceCount = 0;
            std::uint32_t mInstancedRecord = 0;
            const InstanceSet* mInstanceSet = nullptr;
            // Drawn with this command of the frame's mInstanceCommands, from
            // the placements left at mVisibleFirst.
            std::optional<std::uint32_t> mInstanceCommand;
            std::uint32_t mVisibleFirst = 0;
            // A set of shadow casters: its commands start here, and its
            // InstanceData this far behind those of the frame's draws.
            const CasterSet* mCasters = nullptr;
            std::uint32_t mCasterFirst = 0;
            // Merges with no other draw.
            bool alone() const { return mInstanceCount || mCasters; }
            // View distance of the model origin (sortableDepth), ordering
            // reorderable opaque draws front to back.
            std::uint32_t mSortDepth = 0;
            // Member of its group's depth pre-pass, drawn with this pipeline.
            bool mPrepass = false;
            std::size_t mPrepassPipeline = 0;
            // Member of the pass's ambient occlusion depth (the same pipeline).
            bool mOcclusionDepth = false;
            // Its DepthShell pipeline, in passes with a terrain snapshot.
            std::size_t mShellPipeline = 0;
            // Terrain material layer (its first opaque layer writes depth).
            bool mTerrainLayer = false;
            // Transparent depth replay for post-processing.
            bool mEffectDepthReplay = false;
            // Diagnostics: content kind for per-category GPU timings.
            TimingCategory mTimingCategory = TimingCategory::Other;
        };
        // Instance flag bits beyond the 24-bit float-exact range; PBR shaders
        // read them from the instance buffer, never from interpolated floats.
        constexpr std::uint32_t PbrFlagParallax = 8388608u;
        constexpr std::uint32_t PbrFlagTerrainBlend = 16777216u;
        // Groundcover: lit from both sides, with no back-face normal flip.
        constexpr std::uint32_t PbrFlagFoliage = 33554432u;
        // Blended so that a fragment with zero alpha leaves the target as
        // it is, or writes zeros whatever its colour: the shader then skips
        // shading it (terrain texture layers outside their blend map).
        constexpr std::uint32_t PbrFlagSkipTransparent = 67108864u;
        // Ground or rock (distantland.glsl).
        constexpr std::uint32_t PbrFlagCraggy = 134217728u;

        // Per-draw data of a hardware-instanced draw; must match the
        // INSTANCED inputs of basic.vert. An instanced draw cannot find its
        // InstanceData through gl_InstanceIndex, which counts its placements.
        struct InstancedDrawRecord
        {
            // x: InstanceData index; y: flags (1 groundcover animation and
            // fade, 2 stomp, 4 height-sensitive stomp, bits 3-4 stomp
            // intensity); z, w: fade start and end distances (float bits).
            std::array<std::uint32_t, 4> mDraw;
            std::array<std::array<float, 4>, 3> mWorldFromModel;
            // xyz: the world X/Y axes in model space; w: time, wind speed.
            std::array<float, 4> mModelX;
            std::array<float, 4> mModelY;
            std::array<float, 4> mPlayer;
        };
        static_assert(sizeof(InstancedDrawRecord) == 112);

        struct PbrDescriptor
        {
            std::shared_ptr<DescriptorPage> mPage;
            VkDescriptorSet mSet = VK_NULL_HANDLE;
            std::uint64_t mSubmission = 0;
            std::array<Image*, 2> mTargets{};
            std::uint32_t mMapFlags = 0;
            // Bindless slots of the four maps; the set stays null in bindless mode.
            std::array<std::uint32_t, 4> mSlots{};
            ~PbrDescriptor()
            {
                if (mSet)
                {
                    if (!mPage->mShuttingDown)
                        vkFreeDescriptorSets(mPage->mDevice, mPage->mPool, 1, &mSet);
                    --mPage->mLive;
                }
            }
        };
        using PbrDescriptorKey = std::array<std::uint64_t, 4>;
        struct PbrDescriptorHash
        {
            std::size_t operator()(const PbrDescriptorKey& key) const
            {
                std::uint64_t hash = 0;
                for (auto handle : key)
                    hash = std::rotl(hash, 17) ^ handle;
                return static_cast<std::size_t>(hash ^ (hash >> 32));
            }
        };

        struct PreparedPass
        {
            std::size_t mFirst = 0;
            std::size_t mCount = 0;
            std::shared_ptr<Image> mTarget;
            std::array<float, 4> mClearColor;
            bool mClear = true;
            std::array<std::uint32_t, 4> mViewport;
            std::shared_ptr<Effect> mEffect{};
            VkDescriptorSet mEffectDescriptor = VK_NULL_HANDLE;
            VkPipeline mEffectPipeline = VK_NULL_HANDLE;
            bool mReversedDepth = false;
            bool mPreserveWorldDepth = false;
            bool mGenerateMipmaps = false;
            Render::EffectBlend mEffectBlend{};
            bool mDiscardDepthAfter = false;
            bool mGui = false;
            bool mOverwrite = false;
            bool mWater = false;
            // Some water draw traces screen-space reflections: snapshot colour too.
            bool mWaterColor = false;
            std::shared_ptr<Image> mWaterDepth{};
            bool mTerrainSnapshot = false;
            // Samples the frame's rain cover map.
            bool mRain = false;
            bool mBloomSources = false, mBloomDepth = false;
            // Soft particles in this pass sample its opaque depth snapshot.
            bool mSoftParticles = false;
            std::shared_ptr<Image> mSoftDepth{};
            std::shared_ptr<Image> mHandDepth{};
            // The upscaler reads this pass's depth after it ends.
            bool mUpscaleDepth = false;
            std::uint64_t mOcclusionTag = 0;
            bool mClusteredLights = false;
            // Solid opaque draws of this pass get a depth pre-pass.
            bool mDepthPrepass = false;
            bool mCutoutPrepass = false;
            float mGrassPrepass = 0;
            // Time this pass's draws by content kind (diagnostics).
            bool mCategoryTimings = false;
            struct Sample
            {
                Image* mImage;
                VkPipelineStageFlags mStages;
            };
            std::span<const Sample> mSamples{};
            // Sun shadows that a draw's vertex stage reads (lightrays.glsl).
            const Render::ShadowSet* mRays = nullptr;
            std::string_view mLabel{};
            Render::SceneEnvironment mEnvironment{};
            // Set for the one pass of the frame that computes ambient
            // occlusion from its solid surfaces before shading them.
            std::shared_ptr<const Render::AmbientOcclusionFrame> mAmbientOcclusion;
        };

        struct InstanceData
        {
            std::array<float, 16> mClipFromModel;
            std::array<float, 4> mTint;
            std::array<float, 4> mParameters;
            std::array<float, 4> mUVRow0;
            std::array<float, 4> mUVRow1;
            std::array<float, 4> mMaskRow0;
            std::array<float, 4> mMaskRow1;
            std::array<float, 16> mViewFromModel;
            std::array<float, 16> mNormalFromModel;
            std::array<float, 4> mDiffuse;
            std::array<float, 4> mAmbient;
            std::array<float, 4> mEmission;
            std::array<float, 4> mSpecular;
            std::array<float, 4> mSunPosition;
            std::array<float, 4> mSunAmbient;
            std::array<float, 4> mSunDiffuse;
            std::array<float, 4> mSunSpecular;
            std::array<std::uint32_t, 4> mLighting;
            std::array<float, 4> mClipPlane;
            // Must match sceneinstance.glsl; zero outside bindless mode.
            std::array<std::uint32_t, 4> mTextureSlots;
            std::array<std::uint32_t, 4> mPbrSlots;
            std::array<float, 4> mUV2Row0;
            std::array<float, 4> mUV2Row1;
            std::array<std::uint32_t, 4> mLegacySlots;
            // x: legacy map nibbles (channel + valid bit), y: PBR map UV
            // channels (two bits each), z: legacy map gamma flags.
            std::array<std::uint32_t, 4> mMapData;
            // x: particle size, y: soft falloff depth, z: water height relative
            // to the height-fog base, w: bit-cast soft-particle flags.
            std::array<float, 4> mSoftParams;
        };
        static_assert(sizeof(InstanceData) == 560);

        std::vector<std::uint32_t> readShader(const std::filesystem::path& path)
        {
            std::ifstream stream(path, std::ios::binary | std::ios::ate);
            if (!stream)
                throw std::runtime_error("Cannot open Vulkan shader: " + path.string());
            const auto bytes = stream.tellg();
            if (bytes < 20 || bytes > 16 * 1024 * 1024 || bytes % 4 != 0)
                throw std::runtime_error("Invalid Vulkan shader size: " + path.string());
            std::vector<std::uint32_t> words(static_cast<std::size_t>(bytes) / 4);
            stream.seekg(0);
            if (!stream.read(reinterpret_cast<char*>(words.data()), bytes) || words.front() != 0x07230203)
                throw std::runtime_error("Invalid SPIR-V shader: " + path.string());
            return words;
        }

        std::string deviceUuid(const VkPhysicalDeviceIDProperties& properties)
        {
            constexpr char hex[] = "0123456789abcdef";
            std::string result;
            result.reserve(2 * VK_UUID_SIZE);
            for (const auto byte : properties.deviceUUID)
            {
                result.push_back(hex[byte >> 4]);
                result.push_back(hex[byte & 15]);
            }
            return result;
        }

        // Material pipelines being compiled by VulkanBackend::precompile. The
        // job list is immutable while workers run. Workers own a job only
        // between claiming it (Pending -> Compiling) and publishing its
        // result (Compiled, under mMutex); they never touch mPipelines. Only
        // the rendering owner thread moves results into mPipelines, either
        // while precompile waits or when it needs one of these pipelines
        // earlier: it then takes a pending job itself (Pending -> Taken) or
        // waits for the worker compiling it. A slot is created exactly once.
        struct PrecompileJobs
        {
            enum State : std::uint8_t
            {
                Pending,
                Compiling,
                Compiled,
                Taken,
            };
            std::vector<std::size_t> mIndices;
            // Render pass for each job, chosen before workers start.
            std::vector<VkRenderPass> mPasses;
            std::vector<VkPipeline> mResults;
            std::vector<VkResult> mCodes;
            std::unique_ptr<std::atomic<std::uint8_t>[]> mStates;
            std::unordered_map<std::size_t, std::size_t> mJobOf;
            std::atomic<std::size_t> mNext{ 0 };
            std::mutex mMutex;
            std::condition_variable mChanged;
            // Jobs in the Compiled or Taken state; guarded by mMutex.
            std::size_t mFinished = 0;
            // Rendering owner thread only.
            std::vector<bool> mPublished;
            std::size_t mCreated = 0;
            std::size_t mFailed = 0;
        };

        class VulkanBackend final : public Render::Backend
        {
        public:
            explicit VulkanBackend(const Render::BackendOptions& options)
                : mOptions(options)
            {
            }
            ~VulkanBackend() override;
            void initialize();

            const Render::DeviceInfo& deviceInfo() const override { return mInfo; }
            void requestCapture(bool includeGui) override
            {
                if (mCaptureFrame)
                    takeCapture();
                mCaptureRequested = true;
                mCaptureIncludesGui = includeGui;
            }
            Render::CapturedImage takeCapture() override;
            bool ready() override
            {
                if (SDL_GetWindowFlags(mOptions.mWindow) & SDL_WINDOW_MINIMIZED)
                    return false;
                auto& frame = mFrames[mFrameIndex];
                // With two frames in flight this only waits while the GPU is more
                // than a frame behind. A short poll here made the engine run a
                // whole extra simulation step without rendering, leaving the GPU
                // idle for that step instead of overlapping the two.
                const auto result = vkWaitForFences(mDevice, 1, &frame.mFence, VK_TRUE, PreparedFrameWaitNs);
                if (result == VK_TIMEOUT)
                    return false;
                check(result, "Check Vulkan frame completion");
                if (frame.mAcquiredImage && mImageFences[*frame.mAcquiredImage])
                {
                    const auto image
                        = vkWaitForFences(mDevice, 1, &mImageFences[*frame.mAcquiredImage], VK_TRUE, PreparedFrameWaitNs);
                    if (image == VK_TIMEOUT)
                        return false;
                    check(image, "Check acquired Vulkan image completion");
                }
                harvestOcclusion(frame);
                // Release completed leases before preparation requests writable
                // geometry and staging slices, rather than after those requests.
                frame.mResources.clear();
                frame.mUploads.clear();
                return true;
            }
            void setPresentMode(Render::PresentMode mode) override
            {
                if (mOptions.mPresentMode != mode)
                {
                    mOptions.mPresentMode = mode;
                    mResize = true;
                }
            }
            Render::MeshHandle createMesh(
                std::span<const Render::Vertex> vertices, std::span<const std::uint32_t> indices) override;
            void updateMesh(Render::MeshHandle handle, std::span<const Render::Vertex> vertices,
                std::span<const std::uint32_t> indices) override;
            using Render::Backend::createTexture;
            Render::TextureHandle createTextureSamplerView(
                Render::TextureHandle texture, const Render::SamplerState& state) override;
            bool supportsTextureFormat(Render::TextureFormat format, bool srgb) const override;
            bool supportsTexture(const Render::TextureData& data, const Render::SamplerState& state) const override;
            Render::TextureHandle createTexture(
                const Render::TextureData& data, const Render::SamplerState& sampler = {}) override;
            Render::TextureHandle createDeferredTexture(
                const Render::TextureData& data, const Render::SamplerState& sampler) override;
            bool stageTexture(Render::TextureHandle texture, const Render::TextureData& data, std::size_t& bytes) override;
            Render::TextureHandle createRenderTarget(std::uint32_t width, std::uint32_t height,
                const Render::SamplerState& sampler, Render::TargetFormat format, bool mipmaps) override;
            Render::TextureHandle createVolume(std::uint32_t width, std::uint32_t height, std::uint32_t depth,
                std::span<const std::byte> rgba, const Render::SamplerState& sampling) override;
            Render::TextureHandle depthTexture(Render::TextureHandle target) override;
            Render::TextureHandle normalTexture(Render::TextureHandle target) override;
            Render::TextureHandle worldDepthTexture(Render::TextureHandle target) override;
            Render::EffectHandle createEffect(const Render::EffectProgram& program) override;
            void releaseEffect(Render::EffectHandle handle) override { mEffects.erase(handle); }
            void setEffectDiagnostics(bool enabled) override { mDiagnostics = enabled; }
            Render::EffectDiagnostics effectDiagnostics() const override
            {
                return { mGpuTimings, mPipelineMisses, mTargetCreations, mDescriptorUpdates, mGpuAvailable };
            }
            Render::DrawDiagnostics drawDiagnostics() const override { return mLastDrawStats; }
            bool prepareEffect(
                Render::EffectHandle handle, Render::TextureHandle target, const Render::EffectBlend& blend) override
            {
                if (!target && !mRenderPass)
                    return false;
                return effectPipeline(*mEffects.get(handle), target ? mTextures.get(target).get() : nullptr, blend)
                    != VK_NULL_HANDLE;
            }
            void releaseMesh(Render::MeshHandle mesh) override;
            void releaseTexture(Render::TextureHandle texture) override;
            Render::InstanceHandle createInstances(
                std::span<const Render::MeshInstance> instances, const Render::InstanceBounds& bounds) override;
            void releaseInstances(Render::InstanceHandle instances) override;
            Render::CasterHandle createCasters(std::span<const Render::Caster> casters) override;
            void releaseCasters(Render::CasterHandle casters) override;
            bool render(std::span<const Render::Draw> draws, const std::array<float, 4>& clearColor) override;
            bool renderPasses(std::span<const Render::Pass> passes) override;
            // GPU skinning, implemented in skinning.inl.
            bool supportsSkinning() override;
            Render::SkinHandle createSkin(const Render::SkinData& data) override;
            void releaseSkin(Render::SkinHandle skin) override;
            Render::MeshHandle createSkinnedMesh(Render::SkinHandle skin) override;
            void skinMesh(Render::MeshHandle output, Render::SkinHandle skin, std::span<const Render::SkinMatrix> bones,
                const Render::SkinMatrix& transform) override;

        private:
            struct Skinning;
            std::unique_ptr<Skinning> mSkinning;
            void recordSkinning(Frame& frame);
            void destroySkinning() noexcept;

            void selectDevice();
            void createDevice();
            void createLayouts();
            void createFrames();
            bool createSwapchain();
            void destroySwapchain();
            void destroyWindowPipelines();
            void refreshSurface();
            VkRenderPass createRenderPass(VkFormat format, bool offscreen, bool clear, bool normals = false,
                bool depth = true, bool overwrite = false, bool preserveDepth = false, bool storeDepth = false,
                bool discardDepth = false);
            void copyWorldDepth(VkCommandBuffer commands, Image& target, const VkRect2D* region = nullptr);
            void generateTargetMips(VkCommandBuffer commands, const Image& target);
            void sampleImage(Frame& frame, Image& image, VkPipelineStageFlags stages);
            unsigned beginTiming(Frame& frame, std::string_view label);
            void endTiming(Frame& frame, unsigned index);
            void collectTimings(Frame& frame);
            std::shared_ptr<Image> createDepthSnapshot(std::uint32_t width, std::uint32_t height);
            // Opaque depth (and, unless colorFormat is undefined, colour) seen by water draws.
            std::shared_ptr<Image> createWaterSnapshot(std::uint32_t width, std::uint32_t height, VkFormat colorFormat);
            void writeWaterSet(VkDescriptorSet set, const Image& depth, const Image& color);
            // Snapshot copies. A region (the pass rectangle) limits the copy
            // once the destination holds a complete image: readers address
            // snapshots by framebuffer pixel, inside that rectangle.
            void copyDepth(VkCommandBuffer commands, const Image& source, Image& destination, bool& initialized,
                const VkRect2D* region = nullptr);
            void createPipeline(std::size_t index);
            // Shader modules must exist; thread-safe otherwise (reads only
            // state fixed after initialization).
            VkResult compileMaterialPipeline(std::size_t index, VkRenderPass pass, VkPipeline& result) const noexcept;
            void ensureMaterialModules(bool pbr);
            void ensureInstancedModule(bool pbr);
            VkRenderPass materialPass(std::size_t index) const;
            std::vector<std::size_t> precompileList(const Render::PrecompileRequest& request) const;
            bool takePrecompiled(std::size_t index);
            bool awaitPrecompiled(PrecompileJobs& jobs, std::size_t job);
            bool publishPrecompiled(PrecompileJobs& jobs, std::size_t job);
            void settleWindowPrecompile();
            std::shared_ptr<PrecompileJobs> mPrecompileJobs;
            bool mPrecompiled = false;

        public:
            Render::PrecompileResult precompile(
                const Render::PrecompileRequest& request, const Render::PrecompileProgress& progress) override;

        private:
            void warmPipelines(std::size_t target);
            void loadPipelineCache();
            void keepResponsive() noexcept;
            void notePipelineCreated() noexcept;
            // Runs a long, self-contained compile (e.g. an FFX context creation
            // that builds dozens of pipelines) on a helper thread while the
            // main thread keeps the window's message queue alive.
            template <class Function>
            auto responsive(Function&& function)
            {
                auto result = std::async(std::launch::async, std::forward<Function>(function));
                while (result.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
                    keepResponsive();
                return result.get();
            }
            bool mFsrHalfPrecision = false; // shaderFloat16 + shaderInt16 enabled for FSR.
            std::chrono::steady_clock::time_point mLastPump{};
            std::chrono::steady_clock::time_point mLastCacheSave = std::chrono::steady_clock::now();
            unsigned mPipelinesSinceSave = 0;
            void savePipelineCache() noexcept;
            VkPipeline effectPipeline(Effect& effect, const Image* target, const Render::EffectBlend& blending);
            VkDescriptorSet allocateFrameDescriptor(
                Frame& frame, VkDescriptorSetLayout layout, VkDescriptorPool* persistentPool = nullptr);
            VkDescriptorSet dataDescriptor(Frame& frame, const Render::ShadowSet* shadows);
            void preparePointShadows(Frame& frame, std::span<const Render::Pass> passes);
            void prepareTerrainSnapshot(Frame& frame);
            void prepareSoftParticleSnapshots(Frame& frame);
            void initializeSnapshots(Frame& frame);
            void copyColor(VkCommandBuffer commands, VkImage source, VkImageLayout layout,
                VkPipelineStageFlags sourceStages, Image& destination, bool& initialized,
                const VkRect2D* region = nullptr);
            void transition(VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
                VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess, VkPipelineStageFlags srcStages,
                VkPipelineStageFlags dstStages);
#ifdef OPENMW_VULKAN_FSR
            struct UpscalerState
            {
                bool mInterfaceReady = false;
                std::vector<std::byte> mScratch;
                VkDeviceContext mDeviceContext{};
                FfxInterface mInterface{};
                FfxUInt32 mSharedId = 0;
                bool mShared = false;
                std::unique_ptr<FfxFsr3UpscalerContext> mContext;
                std::unique_ptr<FfxOpticalflowContext> mOpticalFlow;
                std::unique_ptr<FfxFrameInterpolationContext> mInterpolation;
                std::array<FfxResourceInternal, 5> mSharedResources{};
                unsigned mSharedCount = 0;
                VkExtent2D mRender{}, mDisplay{};
                std::shared_ptr<Image> mInput, mDepth, mMotion, mReactive, mOutput, mWithInterface, mInterpolated;
                std::uint64_t mFrameId = 0;
                // Submission that last ran frame interpolation. Interpolation keeps
                // the previous frame internally; after a frame presented without
                // it, that history is stale and would show an older frame.
                std::uint64_t mLastInterpolated = 0;
                bool mHasHistory = false;
                VkDescriptorSetLayout mPrepareLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPreparePipelineLayout = VK_NULL_HANDLE;
                VkPipeline mPreparePipeline = VK_NULL_HANDLE;
                VkDescriptorPool mPreparePool = VK_NULL_HANDLE;
                std::array<VkDescriptorSet, FramesInFlight> mPrepareSets{};
                VkSampler mDepthSampler = VK_NULL_HANDLE;
                bool mFailed = false;
            } mUpscaler;
            bool ensureUpscaler(VkExtent2D render, VkExtent2D display, bool frameGeneration);
            void releaseUpscalerContexts() noexcept;
            void destroyUpscaler() noexcept;
            void recordUpscale(Frame& frame, std::uint32_t imageIndex, const Render::UpscaleFrame& upscale,
                const Image& depth, bool windowDepth, bool depthReadable, const std::array<float, 4>& depthProjection);
            bool recordInterpolation(Frame& frame, std::uint32_t imageIndex, std::uint32_t interpolatedIndex,
                const Render::UpscaleFrame& upscale);
#endif
            bool mSwapchainBlit = false;
            // GPU occlusion depth: compute reduction and asynchronous readback.
            struct OcclusionPipeline
            {
                VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mPipeline = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                std::array<VkDescriptorSet, FramesInFlight> mSets{};
                VkSampler mSampler = VK_NULL_HANDLE;
                bool mFailed = false;
            } mOcclusion;
            // Native ambient occlusion (Render::AmbientOcclusionFrame): traced at
            // half resolution from the depth of the scene's solid surfaces,
            // filtered, and sampled by the same pass's surface shaders (data
            // binding 17). One result image serves every frame in flight: each
            // frame's commands write it before they read it.
            struct AmbientOcclusionState
            {
                VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mTrace = VK_NULL_HANDLE, mFilter = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                // Per frame in flight: trace, filter.
                std::array<VkDescriptorSet, 2 * FramesInFlight> mSets{};
                VkSampler mNearest = VK_NULL_HANDLE;
                // R: occlusion, G: view depth.
                std::shared_ptr<Image> mRaw, mResult;
                // False: never written (undefined layout).
                bool mRawWritten = false, mResultWritten = false;
                // This frame's surface shaders sample mResult.
                bool mSampled = false;
                bool mFailed = false;
            } mAo;
            bool ensureAmbientOcclusion(std::uint32_t width, std::uint32_t height);
            void destroyAmbientOcclusion() noexcept;
            // Physical sky (Render::PhysicalSkyFrame, ported from VAIO): each
            // frame computes the atmosphere's transmittance and sky-view tables
            // before the scene passes, which sample the latter (data binding 18).
            // One pair of images serves every frame in flight, as with mAo.
            struct PhysicalSkyState
            {
                VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mTransmittance = VK_NULL_HANDLE, mView = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                // Transmittance pass, sky-view pass.
                std::array<VkDescriptorSet, 2> mSets{};
                VkSampler mClamp = VK_NULL_HANDLE, mAzimuthRepeat = VK_NULL_HANDLE;
                std::shared_ptr<Image> mTransmittanceLut, mViewLut;
                // The sun's rays between the clouds (skyrays.comp), which read
                // the frame's state and cloud textures: a set for each frame.
                VkDescriptorSetLayout mRaysLayout = VK_NULL_HANDLE;
                VkPipelineLayout mRaysPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mRays = VK_NULL_HANDLE;
                std::array<VkDescriptorSet, FramesInFlight> mRaysSets{};
                std::shared_ptr<Image> mRaysTable;
                bool mWritten = false;
                bool mFailed = false;
                // This frame's sky; null when no pass carries one (or setup failed).
                std::shared_ptr<const Render::PhysicalSkyFrame> mFrame;
            } mSky;
            // This frame's rain; null without any.
            std::shared_ptr<const Render::RainFrame> mRainFrame;
            // The world as the last frame drew it (a water snapshot), which wet
            // surfaces trace for reflections. The images are written after all
            // that read them in a frame, so one is enough.
            struct RainHistory
            {
                std::shared_ptr<Image> mSnapshot;
                std::shared_ptr<const Render::RainFrame> mFrame;
                std::uint64_t mSubmission = 0;
                // Clip xy to texture coordinates: scale, offset.
                std::array<float, 4> mWindow{};
            } mRainHistory;
            bool mRainHistoryUsed = false;
            // Shade on distant land (Render::DistantLandFrame): one map in
            // use, the other being worked out for a later sun or place.
            struct DistantLandState
            {
                static constexpr std::uint32_t Size = 2048;
                struct Map
                {
                    std::array<double, 2> mCentre{};
                    double mExtent = 1;
                    std::array<float, 3> mSun{};
                    std::uint64_t mSerial = 0;
                };
                // What changes from frame to frame; planned while the frame's
                // state is filled in, kept once its commands are recorded.
                struct Progress
                {
                    std::array<Map, 2> mMaps;
                    unsigned mFront = 0;
                    bool mValid = false;
                    bool mWorking = false;
                    bool mFading = false;
                    double mFadeStart = 0;
                    std::uint32_t mRow = 0;
                };
                VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mPipeline = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                std::array<VkDescriptorSet, FramesInFlight> mSets{};
                std::array<std::shared_ptr<Image>, 2> mImages;
                std::array<bool, 2> mWritten{};
                bool mFailed = false;
                Progress mNow, mNext;
                // This frame's work: rows of one of the maps.
                std::uint32_t mFirstRow = 0, mRows = 0;
                unsigned mTarget = 0;
                std::array<float, 2> mWeights{};
                std::shared_ptr<const Render::DistantLandFrame> mFrame;
            } mDistantLand;
            std::shared_ptr<const Render::WaterLightFrame> mWaterLight;
            // Ripples in the water around the player (Render::RippleFrame): a
            // step of the simulation reads one image and writes the other.
            struct RippleState
            {
                struct Progress
                {
                    bool mValid = false;
                    std::uint64_t mSerial = 0, mSteps = 0;
                    std::array<std::int64_t, 2> mCentre{};
                    unsigned mFront = 0;
                };
                VkDescriptorSetLayout mLayout = VK_NULL_HANDLE;
                VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
                VkPipeline mPipeline = VK_NULL_HANDLE;
                VkDescriptorPool mPool = VK_NULL_HANDLE;
                // By the image read.
                std::array<VkDescriptorSet, 2> mSets{};
                std::array<std::shared_ptr<Image>, 2> mImages;
                bool mWritten = false;
                bool mFailed = false;
                Progress mNow, mNext;
                // This frame's work.
                unsigned mCount = 0;
                bool mStill = false;
                std::array<std::int32_t, 2> mShift{};
                std::shared_ptr<const Render::RippleFrame> mFrame;
            } mRipples;
            bool ensureRipples();
            void destroyRipples() noexcept;
            void planRipples();
            void recordRipples(Frame& frame);
            bool ensureDistantLand();
            void destroyDistantLand() noexcept;
            void planDistantLand();
            void recordDistantLand(Frame& frame);
            bool ensurePhysicalSky();
            void destroyPhysicalSky() noexcept;
            void recordPhysicalSky(Frame& frame);
            // Between two parts of the scene's render pass: depth is in its
            // attachment layout before and after.
            void recordAmbientOcclusion(
                Frame& frame, const Image& depth, const PreparedPass& scene, const VkViewport& viewport);
            Render::OcclusionDepth mOcclusionResult;
            bool mOcclusionReady = false;
            bool ensureOcclusionPipeline();
            void destroyOcclusionPipeline() noexcept;
            void harvestOcclusion(Frame& frame);
            void recordOcclusionDepth(Frame& frame, const Image& depth, bool windowDepth, bool depthReadable,
                const PreparedPass& scene, std::uint64_t tag);

        public:
            bool takeOcclusionDepth(Render::OcclusionDepth& result) override
            {
                if (!mOcclusionReady)
                    return false;
                result = std::move(mOcclusionResult);
                mOcclusionResult = {};
                mOcclusionReady = false;
                return true;
            }

        private:
            VkDescriptorSet effectDescriptor(Frame& frame, Effect& effect, std::span<const Render::EffectInput> inputs);
            void retainGeometry(Frame& frame, const std::shared_ptr<GeometryBuffer>& buffer);
            void recordCapture(VkCommandBuffer commands, std::uint32_t imageIndex);
            void recordUploads(Frame& frame, VkDeviceSize instanceBytes, VkDeviceSize lightBytes);
            void cancelUpload(std::optional<std::size_t>& index);
            bool renderFrame(std::span<const Render::Pass> passes);
            std::unique_ptr<Buffer> createBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, MemoryKind kind);
            std::shared_ptr<Image> createImage(std::uint32_t width, std::uint32_t height, VkFormat format,
                VkImageUsageFlags usage, VkImageAspectFlags aspect, std::uint32_t mipLevels = 1,
                std::uint32_t depth = 1, VkComponentMapping components = {});
            Staging allocateStaging(VkDeviceSize size, VkDeviceSize alignment = 16);
            Staging stage(std::span<const std::byte> bytes);
            std::shared_ptr<GeometryBuffer> allocateGeometry(VkDeviceSize size, VkDeviceSize alignment);
            void allocateDescriptor(Image& image, bool bindless = true);
            void sortOpaqueRuns(std::span<std::uint32_t> order, bool depthAttachment);
            bool groupCompatible(const PreparedDraw& first, const PreparedDraw& next) const;
            void groupPrepasses(std::span<const std::uint32_t> order);
            Render::TextureHandle createTexture(const Render::TextureData&, const Render::SamplerState&, bool deferred);
            std::pair<std::shared_ptr<DescriptorPage>, VkDescriptorSet> allocateMaterialSet(
                VkDescriptorSetLayout layout, std::uint32_t bindings,
                std::vector<std::shared_ptr<DescriptorPage>>& pages);
            const PbrDescriptor& pbrDescriptor(Frame& frame, const Render::Draw& draw);
            const PbrDescriptor& legacyDescriptor(Frame& frame, const Render::Draw& draw);
            VkSampler sampler(Render::SamplerState state);

            Render::BackendOptions mOptions;
            Render::DeviceInfo mInfo;
            VkInstance mInstance = VK_NULL_HANDLE;
            std::uint32_t mInstanceVersion = VK_API_VERSION_1_1;
            VkSurfaceKHR mSurface = VK_NULL_HANDLE;
            VkPhysicalDevice mPhysicalDevice = VK_NULL_HANDLE;
            VkPhysicalDeviceProperties mProperties{};
            VkPhysicalDeviceFeatures mFeatures{};
            std::array<std::array<VkFormatProperties, 2>, TextureFormats> mTextureProperties{};
            std::array<std::array<std::array<VkImageFormatProperties, 2>, 2>, TextureFormats> mTextureLimits{};
            std::array<VkFormatProperties, TargetFormats> mTargetProperties{};
            VkDevice mDevice = VK_NULL_HANDLE;
            bool mDynamicRaster = false;
            PFN_vkCmdSetCullModeEXT mSetCullMode = nullptr;
            PFN_vkCmdSetFrontFaceEXT mSetFrontFace = nullptr;
            PFN_vkCmdSetDepthTestEnableEXT mSetDepthTest = nullptr;
            PFN_vkCmdSetDepthWriteEnableEXT mSetDepthWrite = nullptr;
            PFN_vkCmdSetDepthCompareOpEXT mSetDepthCompare = nullptr;
            std::uint32_t mGraphicsFamily = 0;
            std::uint32_t mPresentFamily = 0;
            VkQueue mGraphicsQueue = VK_NULL_HANDLE;
            VkQueue mPresentQueue = VK_NULL_HANDLE;
            std::unique_ptr<MemoryAllocator> mAllocator;
            VkDescriptorSetLayout mDescriptorLayout = VK_NULL_HANDLE;
            // Set 3 of mPipelineLayout: water depth (0) and scene colour (1) snapshots.
            VkDescriptorSetLayout mWaterLayout = VK_NULL_HANDLE;
            std::vector<std::shared_ptr<DescriptorPage>> mWaterPools;
            // White in both bindings, for every draw before the water snapshot.
            std::shared_ptr<DescriptorPage> mEmptyWaterPage;
            VkDescriptorSet mEmptyWaterSet = VK_NULL_HANDLE;
            // Set 5 default: white texture until the pass's opaque depth copy.
            VkDescriptorSet mEmptySoftDepthSet = VK_NULL_HANDLE;
            VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
            VkPipelineLayout mPbrPipelineLayout = VK_NULL_HANDLE;
            VkDescriptorSetLayout mPbrLayout = VK_NULL_HANDLE;
            VkDescriptorSetLayout mDataLayout = VK_NULL_HANDLE;
            VkDescriptorPool mDataPool = VK_NULL_HANDLE;
            std::vector<Render::PointLight> mLightData;
            struct LightOffset
            {
                const Render::LightSet* mSet = nullptr;
                std::uint32_t mOffset = 0;
                bool mLinear = false;
            };
            std::vector<LightOffset> mLightOffsets;
            std::vector<std::uint32_t> mDrawLightOffsets;
            // Clustered lighting (Render::ClusteredLightSet) for this frame.
            std::unique_ptr<ClusterPipeline> mClusterPipeline;
            std::unique_ptr<InstanceCullPipeline> mInstanceCull;
            std::vector<InstanceCullPipeline::Item> mInstanceCullItems;
            std::vector<VkDrawIndexedIndirectCommand> mInstanceCullCommands;
            void prepareInstanceCulling(Frame& frame);
            std::unique_ptr<InstanceCullPipeline> mCasterCull;
            std::vector<InstanceCullPipeline::Item> mCasterCullItems;
            void prepareCasterCulling(Frame& frame, std::size_t casters);
            const Render::ClusteredLightSet* mClusterSet = nullptr;
            std::optional<ClusterFrame> mClusterFrame;
            void ensureClusterBuffers(Frame& frame);
            VkPipelineCache mPipelineCache = VK_NULL_HANDLE;
            std::unique_ptr<PipelineWorker> mPipelineWorker;
            std::uint64_t mPipelineMisses = 0, mTargetCreations = 0, mDescriptorUpdates = 0;
            bool mDiagnostics = false, mGpuAvailable = false;
            unsigned mTimestampBits = 0;
            std::vector<Render::GpuTiming> mGpuTimings;
            struct TimingQuery
            {
                std::uint64_t value, available;
            };
            std::vector<TimingQuery> mTimingResults;
            std::array<VkShaderModule, 2> mShaderModules{};
            std::array<VkShaderModule, 2> mPbrShaderModules{};
            // Vertex modules of hardware-instanced surfaces: basic, PBR.
            std::array<VkShaderModule, 2> mInstancedShaderModules{};
            std::vector<std::unique_ptr<Sampler>> mSamplers;
            std::vector<std::shared_ptr<DescriptorPage>> mDescriptorPools;
            std::vector<std::shared_ptr<DescriptorPage>> mPbrPools;
            std::map<PbrDescriptorKey, std::shared_ptr<PbrDescriptor>> mPbrDescriptors;
            Render::CacheSweep<decltype(mPbrDescriptors)> mPbrDescriptorSweep;
            Render::FrameCache<PbrDescriptorKey, const PbrDescriptor*, PbrDescriptorHash> mFramePbrDescriptors;
            // Set 4 legacy material maps.
            VkDescriptorSetLayout mExtraLayout = VK_NULL_HANDLE;
            std::vector<std::shared_ptr<DescriptorPage>> mLegacyPools;
            std::shared_ptr<DescriptorPage> mEmptyLegacyPage;
            VkDescriptorSet mEmptyLegacySet = VK_NULL_HANDLE;
            PbrDescriptor mEmptyLegacyDescriptor;
            std::map<PbrDescriptorKey, std::shared_ptr<PbrDescriptor>> mLegacyDescriptors;
            Render::CacheSweep<decltype(mLegacyDescriptors)> mLegacyDescriptorSweep;
            Render::FrameCache<PbrDescriptorKey, const PbrDescriptor*, PbrDescriptorHash> mFrameLegacyDescriptors;
            std::array<Frame, FramesInFlight> mFrames;
            std::size_t mFrameIndex = 0;
            std::uint64_t mSubmission = 0;
            VkSwapchainKHR mSwapchain = VK_NULL_HANDLE;
            VkFormat mColorFormat = VK_FORMAT_UNDEFINED;
            VkFormat mDepthFormat = VK_FORMAT_UNDEFINED;
            VkFormat mNormalFormat = VK_FORMAT_UNDEFINED;
            VkExtent2D mExtent{};
            VkExtent2D mDrawableExtent{};
            VkRenderPass mRenderPass = VK_NULL_HANDLE;
            VkRenderPass mMainLoadPass = VK_NULL_HANDLE;
            VkRenderPass mMainResumePass = VK_NULL_HANDLE;
            VkRenderPass mMainWaterClearPass = VK_NULL_HANDLE;
            VkRenderPass mMainWaterLoadPass = VK_NULL_HANDLE;
            std::array<TargetPasses, TargetFormats> mTargetPasses{};
            std::array<VkPipeline, PipelinesPerTarget*(TargetFormats + 1)> mPipelines{};
            std::vector<const Render::Draw*> mFrameDraws;
            std::vector<PreparedPass> mPreparedPasses;
            std::vector<std::vector<PreparedPass::Sample>> mPassSamples;
            std::vector<VkImage> mSwapchainImages;
            std::vector<bool> mSwapchainInitialized;
            std::vector<VkImageView> mSwapchainViews;
            std::vector<std::shared_ptr<Image>> mDepthImages;
            std::vector<VkFramebuffer> mFramebuffers;
            // Presentation waits are associated with images, not CPU frame
            // slots. Reacquisition establishes that the old wait completed.
            std::vector<VkSemaphore> mPresented;
            std::vector<VkFence> mImageFences;
            Render::ResourcePool<Mesh, Render::MeshTag> mMeshes;
            Render::ResourcePool<InstanceSet, Render::InstanceTag> mInstanceSets;
            Render::ResourcePool<CasterSet, Render::CasterTag> mCasterSets;
            Render::ResourcePool<Image, Render::TextureTag> mTextures;
            Render::TextureHandle mWhiteTexture;
            Render::MeshHandle mFullscreenMesh;
            Render::ResourcePool<Effect, Render::EffectTag> mEffects;
            std::vector<Upload> mPendingUploads;
            struct DeferredTexture
            {
                Render::TextureHandle mHandle;
                Upload mUpload;
                Render::TextureStagingProgress mProgress;
            };
            std::optional<DeferredTexture> mDeferredTexture;
            Render::UploadPages<Buffer> mStagingPages{ MemoryAllocator::blockSize(MemoryKind::Upload) };
            Render::BufferArena<Buffer> mGeometryPages{ MemoryAllocator::blockSize(MemoryKind::Geometry) };
            std::vector<PreparedDraw> mPrepared;
            Render::FrameCache<const Render::ShadowSet*, VkDescriptorSet> mShadowDescriptors;
            std::vector<VkWriteDescriptorSet> mEffectWrites;
            std::vector<VkDescriptorBufferInfo> mEffectBuffers;
            std::vector<VkDescriptorImageInfo> mEffectImages;
            bool mResize = true;
            bool mWantFrameGenerationImages = false;
            bool mSwapchainForFrameGeneration = false;
            bool mSurfaceRefresh = false;
            VkColorSpaceKHR mColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            VkSurfaceTransformFlagBitsKHR mSurfaceTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
            VkCompositeAlphaFlagBitsKHR mCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            std::chrono::steady_clock::time_point mNextSurfaceRefresh{};
            bool mFailed = false;
            bool mCaptureRequested = false;
            bool mCaptureIncludesGui = true;
            std::optional<std::size_t> mCaptureFrame;
            std::unique_ptr<Buffer> mReadback;
            VkExtent2D mCaptureExtent{};
            VkFormat mCaptureFormat = VK_FORMAT_UNDEFINED;
            bool mCaptureSupported = false;
            // Draw submission fast path (see BackendOptions); null/false when
            // disabled or unsupported, selecting the per-draw descriptor path.
            std::shared_ptr<BindlessTable> mBindless;
            bool mGroupDraws = false;
            bool mMultiDrawIndirect = false;
            std::uint32_t mMaxDrawIndirectCount = 1;
            std::vector<std::uint32_t> mDrawOrder;
            // Opaque sort (sortOpaqueRuns): 16-byte records instead of wide
            // state keys. mKey: (group rank << 32) | view depth.
            struct SortRecord
            {
                std::uint64_t mKey;
                std::uint32_t mIndex;
                std::uint32_t mGroup;
            };
            static_assert(sizeof(SortRecord) == 16);
            struct SortGroup
            {
                std::uint32_t mRepresentative;
                std::uint32_t mNearest;
            };
            // Positions in mDrawOrder of a run of reorderable opaque draws.
            struct OpaqueRun
            {
                std::uint32_t mBegin, mEnd;
                bool mTerrainBlend;
            };
            std::vector<SortRecord> mSortRecords;
            std::vector<SortGroup> mSortGroups;
            std::vector<std::uint32_t> mSortTable, mSortRank;
            std::vector<OpaqueRun> mOpaqueRuns;
            // Depth pre-pass (OPENMW_VULKAN_DEPTH_PREPASS): position ranges of
            // mDrawOrder whose solid members are drawn depth-only first.
            bool mDepthPrepassEnabled = true;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> mPrepassGroups;
            std::vector<std::uint32_t> mPrepassOrder;
            // The thread that created the backend. Rendering may run on a
            // submission thread, which must not pump window events.
            std::thread::id mOwnerThread = std::this_thread::get_id();
            std::vector<VkDrawIndexedIndirectCommand> mGroupCommands;
            Render::DrawDiagnostics mDrawStats, mLastDrawStats;
        };

#include "skinning.inl"

        VulkanBackend::~VulkanBackend()
        {
            if (mDevice)
            {
                // Destruction and swapchain recreation may drain the device;
                // ordinary rendering only waits for a reused frame/image.
                if (mPipelineWorker)
                {
                    try
                    {
                        mPipelineWorker->stopAndMerge(mPipelineCache);
                    }
                    catch (...)
                    {
                    }
                    mPipelineWorker.reset();
                }
                vkDeviceWaitIdle(mDevice);
#ifdef OPENMW_VULKAN_FSR
                destroyUpscaler();
#endif
                destroyOcclusionPipeline();
                destroyAmbientOcclusion();
                destroyDistantLand();
                destroyRipples();
                destroyPhysicalSky();
                mClusterPipeline.reset();
                mInstanceCull.reset();
                mCasterCull.reset();
                savePipelineCache();
                // All submissions are complete and these pools/blocks are
                // about to be destroyed in bulk. Avoid thousands of individual
                // descriptor frees and quadratic suballocation coalescing.
                if (mAllocator)
                    mAllocator->beginShutdown();
                mGeometryPages.beginShutdown();
                for (const auto& page : mDescriptorPools)
                    page->mShuttingDown = true;
                for (const auto& page : mPbrPools)
                    page->mShuttingDown = true;
                for (const auto& page : mWaterPools)
                    page->mShuttingDown = true;
                for (const auto& page : mLegacyPools)
                    page->mShuttingDown = true;
                if (mBindless)
                    mBindless->mShuttingDown = true;
                for (auto& frame : mFrames)
                {
                    for (auto pool : frame.mPersistentEffectPools)
                        vkDestroyDescriptorPool(mDevice, pool, nullptr);
                    for (auto pool : frame.mEffectPools)
                        vkDestroyDescriptorPool(mDevice, pool, nullptr);
                    vkDestroyQueryPool(mDevice, frame.mQueries, nullptr);
                    vkDestroySemaphore(mDevice, frame.mAcquired, nullptr);
                    vkDestroySemaphore(mDevice, frame.mAcquired2, nullptr);
                    vkDestroyFence(mDevice, frame.mFence, nullptr);
                    vkDestroyCommandPool(mDevice, frame.mPool, nullptr);
                    // Everything else a frame owns, whatever is added to it
                    // later: a buffer or image left to the member destructors
                    // would be destroyed after the device (the hardware-
                    // instancing record buffer was, on every exit that had
                    // drawn groundcover).
                    frame = Frame{};
                }
                mPendingUploads.clear();
                mDeferredTexture.reset();
                mStagingPages.clear();
                mPreparedPasses.clear();
                // Shares a water snapshot with the frames.
                mRainHistory = {};
                mReadback.reset();
                // Draws and instance sets hold geometry slices too.
                mPrepared.clear();
                mMeshes = {};
                mInstanceSets = {};
                mCasterSets = {};
                mGeometryPages.clear();
                destroySkinning();
                mTextures = {};
                mEffects = {};
                destroySwapchain();
                destroyWindowPipelines();
                for (std::size_t i = PipelinesPerTarget; i < mPipelines.size(); ++i)
                    vkDestroyPipeline(mDevice, mPipelines[i], nullptr);
                for (const auto& passes : mTargetPasses)
                {
                    vkDestroyRenderPass(mDevice, passes.mClear, nullptr);
                    vkDestroyRenderPass(mDevice, passes.mLoad, nullptr);
                    vkDestroyRenderPass(mDevice, passes.mOverwrite, nullptr);
                    vkDestroyRenderPass(mDevice, passes.mResume, nullptr);
                    vkDestroyRenderPass(mDevice, passes.mDiscardDepthClear, nullptr);
                    vkDestroyRenderPass(mDevice, passes.mDiscardDepthLoad, nullptr);
                }
                mDescriptorPools.clear();
                mPbrDescriptors.clear();
                mPbrPools.clear();
                mEmptyWaterSet = VK_NULL_HANDLE;
                mEmptyWaterPage.reset();
                mWaterPools.clear();
                mEmptySoftDepthSet = VK_NULL_HANDLE;
                mLegacyDescriptors.clear();
                mEmptyLegacySet = VK_NULL_HANDLE;
                mEmptyLegacyPage.reset();
                mLegacyPools.clear();
                mSamplers.clear();
                for (const auto shader : mShaderModules)
                    vkDestroyShaderModule(mDevice, shader, nullptr);
                for (const auto shader : mPbrShaderModules)
                    vkDestroyShaderModule(mDevice, shader, nullptr);
                for (const auto shader : mInstancedShaderModules)
                    vkDestroyShaderModule(mDevice, shader, nullptr);
                vkDestroyPipelineCache(mDevice, mPipelineCache, nullptr);
                vkDestroyPipelineLayout(mDevice, mPipelineLayout, nullptr);
                vkDestroyPipelineLayout(mDevice, mPbrPipelineLayout, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mPbrLayout, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mDescriptorLayout, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mWaterLayout, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mExtraLayout, nullptr);
                vkDestroyDescriptorPool(mDevice, mDataPool, nullptr);
                vkDestroyDescriptorSetLayout(mDevice, mDataLayout, nullptr);
                if (mBindless)
                {
                    // Images that outlive this point skip their slot release.
                    vkDestroyDescriptorPool(mDevice, mBindless->mPool, nullptr);
                    vkDestroyDescriptorSetLayout(mDevice, mBindless->mLayout, nullptr);
                    mBindless->mPool = VK_NULL_HANDLE;
                    mBindless->mLayout = VK_NULL_HANDLE;
                    mBindless->mSet = VK_NULL_HANDLE;
                }
                mAllocator.reset();
                if (const int buffers = Buffer::sLive.load(std::memory_order_relaxed),
                    images = Image::sLive.load(std::memory_order_relaxed);
                    buffers || images)
                    std::fprintf(stderr,
                        "Vulkan shutdown: %d buffer(s) and %d image(s) still alive at device destruction; their "
                        "owners must be released in ~VulkanBackend\n",
                        buffers, images);
                vkDestroyDevice(mDevice, nullptr);
            }
            if (mSurface)
                vkDestroySurfaceKHR(mInstance, mSurface, nullptr);
            if (mInstance)
                vkDestroyInstance(mInstance, nullptr);
        }

        void VulkanBackend::initialize()
        {
            if (!mOptions.mWindow || !(SDL_GetWindowFlags(mOptions.mWindow) & SDL_WINDOW_VULKAN))
                throw std::invalid_argument("Vulkan renderer requires an SDL Vulkan window");
            if (!mOptions.mDeviceUuid.empty()
                && (mOptions.mDeviceUuid.size() != 2 * VK_UUID_SIZE
                    || mOptions.mDeviceUuid.find_first_not_of("0123456789abcdef") != std::string::npos))
                throw std::invalid_argument("Vulkan device UUID must contain 32 lowercase hexadecimal digits");

            unsigned extensionCount = 0;
            if (!SDL_Vulkan_GetInstanceExtensions(mOptions.mWindow, &extensionCount, nullptr))
                throw std::runtime_error(SDL_GetError());
            std::vector<const char*> extensions(extensionCount);
            if (!SDL_Vulkan_GetInstanceExtensions(mOptions.mWindow, &extensionCount, extensions.data()))
                throw std::runtime_error(SDL_GetError());
            auto application = vkInfo<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
            application.pApplicationName = "OpenMW";
            application.pEngineName = "OpenMW";
            // Vulkan 1.1 stays the baseline; 1.2 enables FSR's SPIR-V 1.5 shaders.
            std::uint32_t loaderVersion = VK_API_VERSION_1_0;
            if (const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                    vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")))
                enumerate(&loaderVersion);
            application.apiVersion = loaderVersion >= VK_API_VERSION_1_2 ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1;
            mInstanceVersion = application.apiVersion;
            auto info = vkInfo<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
            info.pApplicationInfo = &application;
            info.enabledExtensionCount = extensionCount;
            info.ppEnabledExtensionNames = extensions.data();
            check(vkCreateInstance(&info, nullptr, &mInstance), "Create Vulkan instance");
            if (!SDL_Vulkan_CreateSurface(mOptions.mWindow, mInstance, &mSurface))
                throw std::runtime_error(SDL_GetError());
            selectDevice();
            createDevice();
            createLayouts();
            // Attachment formats are known at startup. First-use compilation
            // during an effect change would stall the preparation phase.
            for (std::size_t slot = 0; slot < TargetFormats; ++slot)
                if (mTargetPasses[slot].mClear
                    && (Render::targetHasDepth(static_cast<Render::TargetFormat>(slot))
                        || (mOptions.mPbr
                            && static_cast<Render::TargetFormat>(slot) == Render::TargetFormat::ColorRGBA8)))
                    warmPipelines(slot + 1);
            createFrames();
            const std::array<std::byte, 4> white{ std::byte{ 255 }, std::byte{ 255 }, std::byte{ 255 },
                std::byte{ 255 } };
            mWhiteTexture = createTexture(1, 1, white, false);
            if (mBindless)
            {
                // Slot zero (and every released slot) names the white texture:
                // absent maps and slotless textures sample white, as before.
                const auto& image = *mTextures.get(mWhiteTexture);
                mBindless->mFallback = { image.mSampler, image.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                mBindless->write(0, mBindless->mFallback);
            }
            {
                const auto& whiteImage = *mTextures.get(mWhiteTexture);
                std::tie(mEmptyWaterPage, mEmptyWaterSet) = allocateMaterialSet(mWaterLayout, 2, mWaterPools);
                writeWaterSet(mEmptyWaterSet, whiteImage, whiteImage);
                std::tie(mEmptyLegacyPage, mEmptyLegacySet) = allocateMaterialSet(mExtraLayout, 4, mLegacyPools);
                const VkDescriptorImageInfo legacyInfo{ whiteImage.mSampler, whiteImage.mView,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                std::array<VkWriteDescriptorSet, 4> writes{};
                for (std::uint32_t i = 0; i < writes.size(); ++i)
                {
                    auto& write = writes[i];
                    write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                    write.dstSet = mEmptyLegacySet;
                    write.dstBinding = i;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &legacyInfo;
                }
                vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                mEmptyLegacyDescriptor.mSlots = { whiteImage.mBindlessSlot, whiteImage.mBindlessSlot,
                    whiteImage.mBindlessSlot, whiteImage.mBindlessSlot };
                mEmptySoftDepthSet = whiteImage.mDescriptor;
            }
            std::array<Render::Vertex, 3> vertices{};
            vertices[0].mPosition = { -1, -1, 0 };
            vertices[1].mPosition = { 3, -1, 0 };
            vertices[2].mPosition = { -1, 3, 0 };
            const std::array<std::uint32_t, 3> indices{ 0, 1, 2 };
            mFullscreenMesh = createMesh(vertices, indices);
        }

        void VulkanBackend::selectDevice()
        {
            std::uint32_t count = 0;
            check(vkEnumeratePhysicalDevices(mInstance, &count, nullptr), "Enumerate Vulkan devices");
            std::vector<VkPhysicalDevice> devices(count);
            check(vkEnumeratePhysicalDevices(mInstance, &count, devices.data()), "Read Vulkan devices");
            // Software rasterizers are only for explicit testing (CI, validation runs).
            const char* allowCpu = std::getenv("OPENMW_VULKAN_ALLOW_CPU");
            const bool cpuAllowed = allowCpu && std::string_view(allowCpu) == "1";
            for (const auto candidate : devices)
            {
                auto identity = vkInfo<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
                auto properties
                    = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity);
                vkGetPhysicalDeviceProperties2(candidate, &properties);
                if (properties.properties.apiVersion < VK_API_VERSION_1_1
                    || (properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && mOptions.mDeviceUuid.empty()
                        && !cpuAllowed)
                    || (!mOptions.mDeviceUuid.empty() && deviceUuid(identity) != mOptions.mDeviceUuid))
                    continue;
                std::uint32_t extensionCount = 0;
                check(vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr),
                    "Enumerate Vulkan device extensions");
                std::vector<VkExtensionProperties> extensions(extensionCount);
                check(vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, extensions.data()),
                    "Read Vulkan device extensions");
                if (std::none_of(extensions.begin(), extensions.end(), [](const auto& extension) {
                        return std::strcmp(extension.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
                    }))
                    continue;
                if (!mOptions.mDevicePciAddress.empty())
                {
                    const bool pciSupported
                        = std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
                              return std::strcmp(extension.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0;
                          });
                    if (!pciSupported)
                        continue;
                    auto pci = vkInfo<VkPhysicalDevicePCIBusInfoPropertiesEXT>(
                        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT);
                    auto busProperties
                        = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pci);
                    vkGetPhysicalDeviceProperties2(candidate, &busProperties);
                    std::array<char, 64> address{};
                    std::snprintf(address.data(), address.size(), "%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus,
                        pci.pciDevice, pci.pciFunction);
                    if (mOptions.mDevicePciAddress != address.data())
                        continue;
                }
                std::uint32_t familyCount = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
                std::vector<VkQueueFamilyProperties> families(familyCount);
                vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
                std::optional<std::uint32_t> graphics;
                std::optional<std::uint32_t> present;
                for (std::uint32_t i = 0; i < familyCount; ++i)
                {
                    VkBool32 supported = VK_FALSE;
                    check(vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, mSurface, &supported),
                        "Check presentation queue");
                    if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && !graphics)
                        graphics = i;
                    if (families[i].queueCount && supported && !present)
                        present = i;
                    if (families[i].queueCount && supported && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    {
                        graphics = i;
                        present = i;
                        break;
                    }
                }
                if (!graphics || !present)
                    continue;
                std::uint32_t formats = 0;
                std::uint32_t modes = 0;
                check(vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, mSurface, &formats, nullptr),
                    "Check surface formats");
                check(vkGetPhysicalDeviceSurfacePresentModesKHR(candidate, mSurface, &modes, nullptr),
                    "Check present modes");
                if (!formats || !modes)
                    continue;
                mPhysicalDevice = candidate;
                mProperties = properties.properties;
                mGraphicsFamily = *graphics;
                mPresentFamily = *present;
                mInfo = { mProperties.deviceName, mProperties.apiVersion, mProperties.driverVersion,
                    mProperties.vendorID, mProperties.deviceID };
                // Respect the loader/environment's device ordering instead of
                // silently preferring a discrete GPU over the selected one.
                return;
            }
            throw std::runtime_error("No selected hardware Vulkan 1.1 device can present to this SDL window");
        }

        void VulkanBackend::createDevice()
        {
            const float priority = 1;
            std::array<VkDeviceQueueCreateInfo, 2> queues{};
            queues[0] = vkInfo<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
            queues[0].queueFamilyIndex = mGraphicsFamily;
            queues[0].queueCount = 1;
            queues[0].pQueuePriorities = &priority;
            queues[1] = queues[0];
            queues[1].queueFamilyIndex = mPresentFamily;
            std::uint32_t extensionCount = 0;
            check(vkEnumerateDeviceExtensionProperties(mPhysicalDevice, nullptr, &extensionCount, nullptr),
                "Count device extensions");
            std::vector<VkExtensionProperties> available(extensionCount);
            check(vkEnumerateDeviceExtensionProperties(mPhysicalDevice, nullptr, &extensionCount, available.data()),
                "Read device extensions");
            std::vector<const char*> extensions{ VK_KHR_SWAPCHAIN_EXTENSION_NAME };
            const bool memoryBudget = std::any_of(available.begin(), available.end(), [](const auto& extension) {
                return std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
            });
            if (memoryBudget)
                extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            auto dynamicRaster = vkInfo<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT>(
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
            if (std::any_of(available.begin(), available.end(), [](const auto& extension) {
                    return std::strcmp(extension.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) == 0;
                }))
            {
                auto features
                    = vkInfo<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dynamicRaster);
                vkGetPhysicalDeviceFeatures2(mPhysicalDevice, &features);
                if (dynamicRaster.extendedDynamicState)
                {
                    extensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
                    mDynamicRaster = true;
                }
            }
            auto info = vkInfo<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
            info.queueCreateInfoCount = mGraphicsFamily == mPresentFamily ? 1 : 2;
            info.pQueueCreateInfos = queues.data();
            info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
            info.ppEnabledExtensionNames = extensions.data();
            if (mDynamicRaster)
                info.pNext = &dynamicRaster;
            VkPhysicalDeviceFeatures supported{};
            vkGetPhysicalDeviceFeatures(mPhysicalDevice, &supported);
            mFeatures.textureCompressionBC = supported.textureCompressionBC;
            mFeatures.samplerAnisotropy = supported.samplerAnisotropy;
            mFeatures.depthClamp = supported.depthClamp;
            // Optional draw submission fast path. Bindless textures need Vulkan
            // 1.2 descriptor indexing (SPIR-V 1.5 shaders with nonuniform
            // sampler-array indexing) and update-after-bind limits for a large
            // array; merged draws need multi-draw indirect with firstInstance.
            auto indexing = vkInfo<VkPhysicalDeviceDescriptorIndexingFeatures>(
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES);
            std::uint32_t bindlessCapacity = 0;
            if (mOptions.mBindless && mInstanceVersion >= VK_API_VERSION_1_2
                && mProperties.apiVersion >= VK_API_VERSION_1_2)
            {
                auto query = vkInfo<VkPhysicalDeviceDescriptorIndexingFeatures>(
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES);
                auto features = vkInfo<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &query);
                vkGetPhysicalDeviceFeatures2(mPhysicalDevice, &features);
                auto limits = vkInfo<VkPhysicalDeviceDescriptorIndexingProperties>(
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES);
                auto properties
                    = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits);
                vkGetPhysicalDeviceProperties2(mPhysicalDevice, &properties);
                const std::uint32_t limit = std::min({ limits.maxDescriptorSetUpdateAfterBindSampledImages,
                    limits.maxDescriptorSetUpdateAfterBindSamplers,
                    limits.maxPerStageDescriptorUpdateAfterBindSampledImages,
                    limits.maxPerStageDescriptorUpdateAfterBindSamplers, limits.maxPerStageUpdateAfterBindResources });
                // Headroom for the scene layout's other sets (data, mask, extra).
                constexpr std::uint32_t otherDescriptors = 64;
                if (limit > otherDescriptors)
                    bindlessCapacity = std::min(limit - otherDescriptors, MaxBindlessSlots);
                // Bindless shaders pass slots as extra flat varyings (19 vec4
                // locations with PBR), above the 64-component guaranteed minimum.
                constexpr std::uint32_t varyingComponents = 19 * 4;
                const bool supportedIndexing = query.runtimeDescriptorArray
                    && query.shaderSampledImageArrayNonUniformIndexing && query.descriptorBindingPartiallyBound
                    && query.descriptorBindingSampledImageUpdateAfterBind
                    && query.descriptorBindingUpdateUnusedWhilePending
                    && mProperties.limits.maxVertexOutputComponents >= varyingComponents
                    && mProperties.limits.maxFragmentInputComponents >= varyingComponents;
                if (supportedIndexing && bindlessCapacity >= MinBindlessSlots)
                {
                    indexing.runtimeDescriptorArray = VK_TRUE;
                    indexing.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
                    indexing.descriptorBindingPartiallyBound = VK_TRUE;
                    indexing.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
                    indexing.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
                    indexing.pNext = const_cast<void*>(info.pNext);
                    info.pNext = &indexing;
                }
                else
                {
                    std::fprintf(stderr, "Vulkan bindless textures unsupported (descriptor indexing %s, %u slots)\n",
                        supportedIndexing ? "available" : "incomplete", bindlessCapacity);
                    bindlessCapacity = 0;
                }
            }
            if (mOptions.mIndirectDraws)
            {
                // Grouping still saves binds when draws must stay direct.
                mGroupDraws = true;
                if (supported.multiDrawIndirect && supported.drawIndirectFirstInstance
                    && mProperties.limits.maxDrawIndirectCount > 1)
                {
                    mFeatures.multiDrawIndirect = VK_TRUE;
                    mFeatures.drawIndirectFirstInstance = VK_TRUE;
                    mMultiDrawIndirect = true;
                    mMaxDrawIndirectCount = mProperties.limits.maxDrawIndirectCount;
                }
            }
#ifdef OPENMW_VULKAN_FSR
            // FSR's 16-bit shader variants (much faster ALU on Intel Xe and
            // others) need shaderFloat16 + shaderInt16 enabled on the device.
            auto float16 = vkInfo<VkPhysicalDeviceShaderFloat16Int8Features>(
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES);
            {
                // FSR 3.1 compute shaders: SPIR-V 1.5 (Vulkan 1.2), formatless
                // storage image access and subgroup basic/ballot/arithmetic/quad/shuffle.
                auto subgroup = vkInfo<VkPhysicalDeviceSubgroupProperties>(
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
                auto properties2
                    = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup);
                vkGetPhysicalDeviceProperties2(mPhysicalDevice, &properties2);
                constexpr VkSubgroupFeatureFlags operations = VK_SUBGROUP_FEATURE_BASIC_BIT
                    | VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT
                    | VK_SUBGROUP_FEATURE_QUAD_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
                const bool upscaling = mInstanceVersion >= VK_API_VERSION_1_2
                    && mProperties.apiVersion >= VK_API_VERSION_1_2 && supported.shaderStorageImageReadWithoutFormat
                    && supported.shaderStorageImageWriteWithoutFormat && supported.shaderStorageImageExtendedFormats
                    && (subgroup.supportedOperations & operations) == operations
                    && (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
                if (upscaling)
                {
                    mFeatures.shaderStorageImageReadWithoutFormat = VK_TRUE;
                    mFeatures.shaderStorageImageWriteWithoutFormat = VK_TRUE;
                    mFeatures.shaderStorageImageExtendedFormats = VK_TRUE;
                    auto query = vkInfo<VkPhysicalDeviceShaderFloat16Int8Features>(
                        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES);
                    auto features = vkInfo<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &query);
                    vkGetPhysicalDeviceFeatures2(mPhysicalDevice, &features);
                    if (query.shaderFloat16 && supported.shaderInt16)
                    {
                        float16.shaderFloat16 = VK_TRUE;
                        float16.pNext = const_cast<void*>(info.pNext);
                        info.pNext = &float16;
                        mFeatures.shaderInt16 = VK_TRUE;
                        mFsrHalfPrecision = true;
                    }
                }
                mInfo.mUpscaling = mInfo.mFrameGeneration = upscaling;
                std::fprintf(stderr, "Vulkan FSR 3.1 %s (API %u.%u, subgroup ops 0x%x, fp16 %s)\n",
                    upscaling ? "supported" : "unsupported on this device", VK_API_VERSION_MAJOR(mProperties.apiVersion),
                    VK_API_VERSION_MINOR(mProperties.apiVersion), subgroup.supportedOperations,
                    mFsrHalfPrecision ? "on" : "off");
            }
#endif
            info.pEnabledFeatures = &mFeatures;
            check(vkCreateDevice(mPhysicalDevice, &info, nullptr, &mDevice), "Create Vulkan device");
            // Released slots wait for every frame that could still sample them.
            if (bindlessCapacity)
                mBindless = std::make_shared<BindlessTable>(mDevice, bindlessCapacity, FramesInFlight + 1);
            mInfo.mBindless = mBindless != nullptr;
            mInfo.mBindlessCapacity = bindlessCapacity;
            mInfo.mIndirectDraws = mGroupDraws && mMultiDrawIndirect;
            mInfo.mCasterSets = mInfo.mIndirectDraws && mDynamicRaster && mOptions.mSolidShadowCasters;
            mDepthPrepassEnabled = mOptions.mDepthPrepass;
            // Instanced surfaces use every guaranteed vertex input location.
            mInfo.mInstancing = mProperties.limits.maxVertexInputAttributes >= 16
                && mProperties.limits.maxVertexInputBindings >= 3;
            if (mDynamicRaster)
            {
                mSetCullMode
                    = reinterpret_cast<PFN_vkCmdSetCullModeEXT>(vkGetDeviceProcAddr(mDevice, "vkCmdSetCullModeEXT"));
                mSetFrontFace
                    = reinterpret_cast<PFN_vkCmdSetFrontFaceEXT>(vkGetDeviceProcAddr(mDevice, "vkCmdSetFrontFaceEXT"));
                mSetDepthTest = reinterpret_cast<PFN_vkCmdSetDepthTestEnableEXT>(
                    vkGetDeviceProcAddr(mDevice, "vkCmdSetDepthTestEnableEXT"));
                mSetDepthWrite = reinterpret_cast<PFN_vkCmdSetDepthWriteEnableEXT>(
                    vkGetDeviceProcAddr(mDevice, "vkCmdSetDepthWriteEnableEXT"));
                mSetDepthCompare = reinterpret_cast<PFN_vkCmdSetDepthCompareOpEXT>(
                    vkGetDeviceProcAddr(mDevice, "vkCmdSetDepthCompareOpEXT"));
                mDynamicRaster = mSetCullMode && mSetFrontFace && mSetDepthTest && mSetDepthWrite && mSetDepthCompare;
            }
            std::uint32_t familyCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(mPhysicalDevice, &familyCount, nullptr);
            std::vector<VkQueueFamilyProperties> queueProperties(familyCount);
            vkGetPhysicalDeviceQueueFamilyProperties(mPhysicalDevice, &familyCount, queueProperties.data());
            mTimestampBits = queueProperties.at(mGraphicsFamily).timestampValidBits;
            vkGetDeviceQueue(mDevice, mGraphicsFamily, 0, &mGraphicsQueue);
            vkGetDeviceQueue(mDevice, mPresentFamily, 0, &mPresentQueue);
            auto budget = vkInfo<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
            auto memoryProperties = vkInfo<VkPhysicalDeviceMemoryProperties2>(
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, memoryBudget ? &budget : nullptr);
            vkGetPhysicalDeviceMemoryProperties2(mPhysicalDevice, &memoryProperties);
            const auto& memory = memoryProperties.memoryProperties;
            for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i)
                if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                {
                    mInfo.mLocalMemoryBytes = std::max(mInfo.mLocalMemoryBytes, memory.memoryHeaps[i].size);
                    mInfo.mLocalMemoryBudgetBytes = std::max(
                        mInfo.mLocalMemoryBudgetBytes, std::min(memory.memoryHeaps[i].size, budget.heapBudget[i]));
                }
            mAllocator = std::make_unique<MemoryAllocator>(mDevice, memory);
            if (mBindless || mGroupDraws)
            {
                // Unified geometry: meshes already share suballocated vertex/index
                // pages; fewer, larger pages let consecutive draws keep the same
                // bindings and merge. 1/32 of local memory, 16-128 MiB.
                constexpr VkDeviceSize minimum = MemoryAllocator::blockSize(MemoryKind::Geometry);
                constexpr VkDeviceSize maximum = 128 * 1024 * 1024;
                mGeometryPages.setPageSize(std::clamp(mInfo.mLocalMemoryBytes / 32, minimum, maximum));
            }
            // Format capabilities are immutable for the selected device.
            // Texture preparation must not query the driver repeatedly for
            // every material, conversion decision and upload.
            for (std::size_t i = 0; i < TextureFormats; ++i)
                for (unsigned srgb = 0; srgb < 2; ++srgb)
                {
                    const auto format = textureFormat(static_cast<Render::TextureFormat>(i), srgb != 0);
                    if (format == VK_FORMAT_UNDEFINED)
                        continue;
                    vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, format, &mTextureProperties[i][srgb]);
                    for (unsigned generate = 0; generate < 2; ++generate)
                    {
                        const auto status = vkGetPhysicalDeviceImageFormatProperties(mPhysicalDevice, format,
                            VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                | (generate ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                            0, &mTextureLimits[i][srgb][generate]);
                        if (status == VK_ERROR_FORMAT_NOT_SUPPORTED)
                            mTextureLimits[i][srgb][generate] = {};
                        else
                            check(status, "Query Vulkan texture limits");
                    }
                }
            mDepthFormat = VK_FORMAT_UNDEFINED;
            for (const auto candidate : { VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM, VK_FORMAT_D24_UNORM_S8_UINT })
            {
                VkFormatProperties properties;
                vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, candidate, &properties);
                if ((properties.optimalTilingFeatures
                        & (VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                            | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
                    == (VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                        | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
                {
                    mDepthFormat = candidate;
                    break;
                }
            }
            if (mDepthFormat == VK_FORMAT_UNDEFINED)
                throw std::runtime_error("Vulkan device has no supported depth attachment format");
            // Match OpenMW's floating-point normal target. Additive terrain
            // passes may exceed [0,1] before their final weighted result; UNORM
            // clamping destroys that information and corrupts AO inputs.
            for (const auto candidate : { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT })
            {
                VkFormatProperties properties{};
                vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, candidate, &properties);
                constexpr auto required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                    | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                    | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
                if ((properties.optimalTilingFeatures & required) == required)
                {
                    mNormalFormat = candidate;
                    break;
                }
            }
            mInfo.mFloatNormals = mNormalFormat != VK_FORMAT_UNDEFINED;
            mInfo.mMaxSampledImageDescriptors = std::min(mProperties.limits.maxPerStageDescriptorSamplers,
                mProperties.limits.maxPerStageDescriptorSampledImages);
            for (std::size_t i = 0; i < TargetFormats; ++i)
            {
                auto& properties = mTargetProperties[i];
                vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, TargetVkFormats[i], &properties);
                constexpr auto required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                    | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
                if ((properties.optimalTilingFeatures & required) != required)
                    continue;
                if (hasNormals(static_cast<Render::TargetFormat>(i)) && mNormalFormat == VK_FORMAT_UNDEFINED)
                    continue;
                const auto targetFormat = static_cast<Render::TargetFormat>(i);
                mTargetPasses[i] = { createRenderPass(TargetVkFormats[i], true, true, hasNormals(targetFormat),
                                         Render::targetHasDepth(targetFormat)),
                    createRenderPass(TargetVkFormats[i], true, false, hasNormals(targetFormat),
                        Render::targetHasDepth(targetFormat)),
                    Render::targetHasDepth(targetFormat)
                        ? VK_NULL_HANDLE
                        : createRenderPass(TargetVkFormats[i], true, false, false, false, true),
                    Render::targetHasDepth(targetFormat)
                        ? createRenderPass(TargetVkFormats[i], true, false, hasNormals(targetFormat), true, false, true)
                        : VK_NULL_HANDLE };
                if (Render::targetHasDepth(targetFormat))
                {
                    mTargetPasses[i].mDiscardDepthClear = createRenderPass(
                        TargetVkFormats[i], true, true, hasNormals(targetFormat), true, false, false, false, true);
                    mTargetPasses[i].mDiscardDepthLoad = createRenderPass(
                        TargetVkFormats[i], true, false, hasNormals(targetFormat), true, false, false, false, true);
                }
            }
        }

        void VulkanBackend::createLayouts()
        {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            auto descriptor
                = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
            descriptor.bindingCount = 1;
            descriptor.pBindings = &binding;
            check(vkCreateDescriptorSetLayout(mDevice, &descriptor, nullptr, &mDescriptorLayout),
                "Create texture layout");
            {
                std::array<VkDescriptorSetLayoutBinding, 2> water{ binding, binding };
                water[1].binding = 1;
                descriptor.bindingCount = static_cast<std::uint32_t>(water.size());
                descriptor.pBindings = water.data();
                check(vkCreateDescriptorSetLayout(mDevice, &descriptor, nullptr, &mWaterLayout),
                    "Create water snapshot layout");
            }
            auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            // 0-1 instance/light buffers, 2 cascade UBO, 3-10 cascade maps,
            // 11 point-shadow atlas, 12 point-shadow UBO, 13-14 terrain snapshot,
            // 15-16 light clusters, 17 ambient occlusion, 18-24 physical sky,
            // 25 rain cover map (the rain's vertex stage reads 12 and 25 too),
            // 26-27 the previous frame's depth and colour for wet ground,
            // 28 the sun's rays between the clouds, 29-31 distant land (mist's
            // vertex stage reads its maps), 32 mist, 33 caustics.
            std::array<VkDescriptorSetLayoutBinding, DataBindingCount> dataBindings{};
            for (unsigned i = 0; i < dataBindings.size(); ++i)
            {
                dataBindings[i].binding = i;
                dataBindings[i].descriptorType = isDataStorageBinding(i) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                    : i == 2 || i == 12                                  ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                                         : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                dataBindings[i].descriptorCount = 1;
                dataBindings[i].stageFlags = i <= 6 || i == 12 || i == 25 || i == 29 || i == 30 || isDataStorageBinding(i) ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                                                        : VK_SHADER_STAGE_FRAGMENT_BIT;
            }
            descriptor.bindingCount = dataBindings.size();
            descriptor.pBindings = dataBindings.data();
            check(vkCreateDescriptorSetLayout(mDevice, &descriptor, nullptr, &mDataLayout), "Create frame data layout");
            const std::array dataSizes{ VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * FramesInFlight },
                VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * FramesInFlight },
                VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (DataBindingCount - 6) * FramesInFlight } };
            auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            pool.maxSets = FramesInFlight;
            pool.poolSizeCount = dataSizes.size();
            pool.pPoolSizes = dataSizes.data();
            check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &mDataPool), "Create frame data descriptor pool");
            {
                std::array<VkDescriptorSetLayoutBinding, 4> extra{};
                for (std::uint32_t i = 0; i < extra.size(); ++i)
                {
                    extra[i] = binding;
                    extra[i].binding = i;
                }
                descriptor.bindingCount = static_cast<std::uint32_t>(extra.size());
                descriptor.pBindings = extra.data();
                check(vkCreateDescriptorSetLayout(mDevice, &descriptor, nullptr, &mExtraLayout),
                    "Create Vulkan legacy material texture layout");
            }
            std::array<VkDescriptorSetLayout, 6> materialLayouts6{ mDescriptorLayout, mDescriptorLayout,
                mDataLayout, mWaterLayout, mExtraLayout, mDescriptorLayout };
            if (mBindless)
            {
                // Set 0 becomes the global texture array (bound once per pass).
                // Set 1 keeps its layout but bindless shaders never read it; set 3
                // carries only the water snapshots, also for PBR pipelines.
                VkDescriptorSetLayoutBinding array{};
                array.binding = 0;
                array.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                array.descriptorCount = mBindless->mSlots.capacity();
                array.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                const VkDescriptorBindingFlags arrayFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
                    | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
                    | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
                auto bindingFlags = vkInfo<VkDescriptorSetLayoutBindingFlagsCreateInfo>(
                    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
                bindingFlags.bindingCount = 1;
                bindingFlags.pBindingFlags = &arrayFlags;
                auto arrayLayout = vkInfo<VkDescriptorSetLayoutCreateInfo>(
                    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &bindingFlags);
                arrayLayout.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
                arrayLayout.bindingCount = 1;
                arrayLayout.pBindings = &array;
                check(vkCreateDescriptorSetLayout(mDevice, &arrayLayout, nullptr, &mBindless->mLayout),
                    "Create bindless texture layout");
                const VkDescriptorPoolSize arraySize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    mBindless->mSlots.capacity() };
                auto arrayPool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                arrayPool.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
                arrayPool.maxSets = 1;
                arrayPool.poolSizeCount = 1;
                arrayPool.pPoolSizes = &arraySize;
                check(vkCreateDescriptorPool(mDevice, &arrayPool, nullptr, &mBindless->mPool),
                    "Create bindless texture pool");
                auto arraySet = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                arraySet.descriptorPool = mBindless->mPool;
                arraySet.descriptorSetCount = 1;
                arraySet.pSetLayouts = &mBindless->mLayout;
                check(vkAllocateDescriptorSets(mDevice, &arraySet, &mBindless->mSet), "Allocate bindless textures");
                materialLayouts6[0] = mBindless->mLayout;
            }
            layout.setLayoutCount = materialLayouts6.size();
            layout.pSetLayouts = materialLayouts6.data();
            const VkPushConstantRange sceneConstants{ VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                32 + sizeof(Render::SceneEnvironment) };
            static_assert(32 + sizeof(Render::SceneEnvironment) <= 128);
            layout.pushConstantRangeCount = 1;
            layout.pPushConstantRanges = &sceneConstants;
            check(vkCreatePipelineLayout(mDevice, &layout, nullptr, &mPipelineLayout), "Create Vulkan pipeline layout");
            if (mOptions.mPbr && !mBindless)
            {
                std::array<VkDescriptorSetLayoutBinding, 4> maps{};
                for (std::uint32_t i = 0; i < maps.size(); ++i)
                {
                    maps[i] = binding;
                    maps[i].binding = i;
                }
                descriptor.bindingCount = maps.size();
                descriptor.pBindings = maps.data();
                check(vkCreateDescriptorSetLayout(mDevice, &descriptor, nullptr, &mPbrLayout),
                    "Create Vulkan PBR texture layout");
                materialLayouts6[3] = mPbrLayout;
                layout.setLayoutCount = materialLayouts6.size();
                layout.pSetLayouts = materialLayouts6.data();
                check(vkCreatePipelineLayout(mDevice, &layout, nullptr, &mPbrPipelineLayout),
                    "Create Vulkan PBR pipeline layout");
            }
            loadPipelineCache();
            // Cache seeding and worker initialization belong to startup, not
            // the first in-game effect whose shader compilation completes.
            mPipelineWorker = std::make_unique<PipelineWorker>(mDevice, mPipelineCache);
        }

        void VulkanBackend::loadPipelineCache()
        {
            std::vector<std::byte> bytes;
            if (!mOptions.mPipelineCachePath.empty())
            {
                std::ifstream input(mOptions.mPipelineCachePath, std::ios::binary | std::ios::ate);
                const auto size = input.tellg();
                if (size >= 32 && size <= 64 * 1024 * 1024)
                {
                    bytes.resize(static_cast<std::size_t>(size));
                    input.seekg(0);
                    if (!input.read(reinterpret_cast<char*>(bytes.data()), size)
                        || !Render::compatiblePipelineCache(
                            bytes, mProperties.vendorID, mProperties.deviceID, mProperties.pipelineCacheUUID))
                        bytes.clear();
                }
            }
            auto info = vkInfo<VkPipelineCacheCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
            info.initialDataSize = bytes.size();
            info.pInitialData = bytes.empty() ? nullptr : bytes.data();
            auto result = vkCreatePipelineCache(mDevice, &info, nullptr, &mPipelineCache);
            if (result != VK_SUCCESS && !bytes.empty())
            {
                info.initialDataSize = 0;
                info.pInitialData = nullptr;
                result = vkCreatePipelineCache(mDevice, &info, nullptr, &mPipelineCache);
            }
            check(result, "Create Vulkan pipeline cache");
        }

        // Long compiles (cold pipeline caches on slow driver compilers) must not
        // starve the window's message queue: Windows marks the window hung after
        // 5 s and OpenMW's crash monitor then reports a freeze.
        void VulkanBackend::keepResponsive() noexcept
        {
            // Window events belong to the thread that owns the window; a
            // frame recorded on the caller's submission thread leaves them to
            // it (that thread keeps running the game loop meanwhile).
            if (std::this_thread::get_id() != mOwnerThread)
                return;
            const auto now = std::chrono::steady_clock::now();
            if (now - mLastPump < std::chrono::milliseconds(200))
                return;
            mLastPump = now;
            SDL_PumpEvents();
        }

        void VulkanBackend::notePipelineCreated() noexcept
        {
            // Persist new pipelines during play too, not only at a clean exit.
            const auto now = std::chrono::steady_clock::now();
            if (++mPipelinesSinceSave >= 16 && now - mLastCacheSave > std::chrono::seconds(20))
            {
                savePipelineCache();
                mPipelinesSinceSave = 0;
                mLastCacheSave = now;
            }
        }

        void VulkanBackend::savePipelineCache() noexcept
        {
            if (!mPipelineCache || mOptions.mPipelineCachePath.empty())
                return;
            std::filesystem::path temporary;
            try
            {
                std::size_t size = 0;
                if (vkGetPipelineCacheData(mDevice, mPipelineCache, &size, nullptr) != VK_SUCCESS || !size
                    || size > 64 * 1024 * 1024)
                    return;
                std::vector<std::byte> bytes(size);
                if (vkGetPipelineCacheData(mDevice, mPipelineCache, &size, bytes.data()) != VK_SUCCESS)
                    return;
                std::error_code error;
                std::filesystem::create_directories(mOptions.mPipelineCachePath.parent_path(), error);
                if (error)
                    return;
                temporary = mOptions.mPipelineCachePath;
                temporary += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(size));
                output.close();
                if (output)
                    std::filesystem::rename(temporary, mOptions.mPipelineCachePath, error);
                std::filesystem::remove(temporary, error);
            }
            catch (...)
            {
                std::error_code error;
                if (!temporary.empty())
                    std::filesystem::remove(temporary, error);
            }
        }

        VkSampler VulkanBackend::sampler(Render::SamplerState state)
        {
            Render::validateSampler(state);
            state.mAnisotropy = mFeatures.samplerAnisotropy
                ? std::min(state.mAnisotropy, mProperties.limits.maxSamplerAnisotropy)
                : 1;
            for (const auto& existing : mSamplers)
                if (existing->mState == state)
                    return existing->mSampler;
            auto result = std::make_unique<Sampler>(mDevice, state);
            auto info = vkInfo<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
            info.magFilter = state.mMagFilter == Render::TextureFilter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            info.minFilter = state.mMinFilter == Render::TextureFilter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            info.mipmapMode = state.mMipFilter == Render::TextureFilter::Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                                : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            info.addressModeU = textureWrap(state.mWrapS);
            info.addressModeV = textureWrap(state.mWrapT);
            info.addressModeW = textureWrap(state.mWrapR);
            info.maxLod = state.mUseMipmaps ? VK_LOD_CLAMP_NONE : 0;
            info.anisotropyEnable = state.mAnisotropy > 1;
            info.maxAnisotropy = state.mAnisotropy;
            switch (state.mBorderColor)
            {
                case Render::BorderColor::TransparentBlack:
                    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
                    break;
                case Render::BorderColor::Black:
                    info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                    break;
                case Render::BorderColor::White:
                    info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
                    break;
                default:
                    throw std::invalid_argument("Unknown Vulkan texture border color");
            }
            check(vkCreateSampler(mDevice, &info, nullptr, &result->mSampler), "Create Vulkan texture sampler");
            const auto handle = result->mSampler;
            mSamplers.push_back(std::move(result));
            return handle;
        }

        void VulkanBackend::createFrames()
        {
            for (auto& frame : mFrames)
            {
                auto pool = vkInfo<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
                pool.queueFamilyIndex = mGraphicsFamily;
                check(vkCreateCommandPool(mDevice, &pool, nullptr, &frame.mPool), "Create frame command pool");
                auto commands = vkInfo<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
                commands.commandPool = frame.mPool;
                commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                commands.commandBufferCount = 1;
                check(vkAllocateCommandBuffers(mDevice, &commands, &frame.mCommands), "Allocate frame commands");
                auto fence = vkInfo<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
                fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
                check(vkCreateFence(mDevice, &fence, nullptr, &frame.mFence), "Create frame fence");
                auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
                check(vkCreateSemaphore(mDevice, &semaphore, nullptr, &frame.mAcquired), "Create acquire semaphore");
                check(vkCreateSemaphore(mDevice, &semaphore, nullptr, &frame.mAcquired2), "Create acquire semaphore");
                auto dataSet = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                dataSet.descriptorPool = mDataPool;
                dataSet.descriptorSetCount = 1;
                dataSet.pSetLayouts = &mDataLayout;
                check(vkAllocateDescriptorSets(mDevice, &dataSet, &frame.mDataDescriptor), "Allocate frame data set");
            }
        }

        std::unique_ptr<Buffer> VulkanBackend::createBuffer(
            VkDeviceSize bytes, VkBufferUsageFlags usage, MemoryKind kind)
        {
            auto buffer = std::make_unique<Buffer>(mDevice);
            auto info = vkInfo<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
            info.size = bytes;
            buffer->mSize = bytes;
            info.usage = usage;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            check(vkCreateBuffer(mDevice, &info, nullptr, &buffer->mBuffer), "Create Vulkan buffer");
            auto request = vkInfo<VkBufferMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2);
            request.buffer = buffer->mBuffer;
            auto dedicated = vkInfo<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
            auto requirements = vkInfo<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated);
            vkGetBufferMemoryRequirements2(mDevice, &request, &requirements);
            auto allocation = vkInfo<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
            allocation.buffer = buffer->mBuffer;
            buffer->mMemory = mAllocator->allocate(requirements.memoryRequirements, kind,
                dedicated.requiresDedicatedAllocation
                        || (dedicated.prefersDedicatedAllocation
                            && requirements.memoryRequirements.size >= MemoryAllocator::blockSize(kind))
                    ? &allocation
                    : nullptr);
            check(vkBindBufferMemory(mDevice, buffer->mBuffer, buffer->mMemory.memory(), buffer->mMemory.offset()),
                "Bind Vulkan buffer memory");
            return buffer;
        }

        std::shared_ptr<Image> VulkanBackend::createImage(std::uint32_t width, std::uint32_t height, VkFormat format,
            VkImageUsageFlags usage, VkImageAspectFlags aspect, std::uint32_t mipLevels, std::uint32_t depth,
            VkComponentMapping components)
        {
            auto image = std::make_shared<Image>(mDevice);
            image->mWidth = width;
            image->mHeight = height;
            image->mMipLevels = mipLevels;
            image->mAspect = aspect;
            auto info = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
            info.imageType = depth == 1 ? VK_IMAGE_TYPE_2D : VK_IMAGE_TYPE_3D;
            info.format = format;
            info.extent = { width, height, depth };
            info.mipLevels = mipLevels;
            info.arrayLayers = 1;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = usage;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            check(vkCreateImage(mDevice, &info, nullptr, &image->mImage), "Create Vulkan image");
            auto request = vkInfo<VkImageMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
            request.image = image->mImage;
            auto dedicated = vkInfo<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
            auto requirements = vkInfo<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated);
            vkGetImageMemoryRequirements2(mDevice, &request, &requirements);
            auto allocation = vkInfo<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
            allocation.image = image->mImage;
            image->mMemory = mAllocator->allocate(requirements.memoryRequirements, MemoryKind::Image,
                dedicated.requiresDedicatedAllocation
                        || (dedicated.prefersDedicatedAllocation
                            && requirements.memoryRequirements.size
                                >= mAllocator->preferredBlockSize(MemoryKind::Image))
                    ? &allocation
                    : nullptr);
            check(vkBindImageMemory(mDevice, image->mImage, image->mMemory.memory(), image->mMemory.offset()),
                "Bind Vulkan image memory");
            auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            view.image = image->mImage;
            view.viewType = depth == 1 ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_3D;
            view.format = format;
            view.components = components;
            view.subresourceRange = { aspect, 0, mipLevels, 0, 1 };
            check(vkCreateImageView(mDevice, &view, nullptr, &image->mView), "Create Vulkan image view");
            return image;
        }

        Staging VulkanBackend::allocateStaging(VkDeviceSize size, VkDeviceSize alignment)
        {
            const auto minimum = std::max(size, MemoryAllocator::blockSize(MemoryKind::Upload));
            const auto preferred = size > MemoryAllocator::blockSize(MemoryKind::Upload)
                ? mAllocator->preferredBlockSize(MemoryKind::Image)
                : minimum;
            return mStagingPages.allocate(
                size, alignment,
                [&](VkDeviceSize capacity) -> std::shared_ptr<Buffer> {
                    try
                    {
                        return createBuffer(capacity,
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, MemoryKind::Upload);
                    }
                    catch (const AllocationFailure& error)
                    {
                        if (capacity > minimum && error.retryable())
                            return {}; // Retry the requested size, with accurate page metadata.
                        throw;
                    }
                },
                preferred);
        }

        Staging VulkanBackend::stage(std::span<const std::byte> bytes)
        {
            auto staging = allocateStaging(bytes.size());
            std::memcpy(staging.mPage->mMemory.mapped() + staging.mOffset, bytes.data(), bytes.size());
            return staging;
        }

        std::shared_ptr<GeometryBuffer> VulkanBackend::allocateGeometry(VkDeviceSize size, VkDeviceSize alignment)
        {
            auto buffer = std::make_shared<GeometryBuffer>();
            // Whole-vertex offsets allow shared page bindings with baseVertex.
            buffer->mRange = mGeometryPages.allocate(size, alignment, [&](VkDeviceSize capacity) {
                return createBuffer(capacity,
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                        | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    MemoryKind::Geometry);
            });
            return buffer;
        }

        Render::MeshHandle VulkanBackend::createMesh(
            std::span<const Render::Vertex> vertices, std::span<const std::uint32_t> indices)
        {
            if (vertices.empty() || indices.empty() || indices.size() % 3 != 0
                || indices.size() > std::numeric_limits<std::uint32_t>::max())
                throw std::invalid_argument("Vulkan mesh requires nonempty triangle-list vertices and indices");
            if (std::any_of(indices.begin(), indices.end(), [&](auto index) { return index >= vertices.size(); }))
                throw std::invalid_argument("Vulkan mesh index exceeds its vertex count");
            auto mesh = std::make_shared<Mesh>();
            mesh->mIndexCount = static_cast<std::uint32_t>(indices.size());
            const bool narrow = Render::narrowMeshIndices(vertices.size());
            mesh->mIndexType = narrow ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            mesh->mVertexBytes = vertices.size_bytes();
            mesh->mIndexBytes = Render::meshIndexBytes(indices.size(), narrow);
            mesh->mVertices.writable([&] {
                return allocateGeometry(vertices.size_bytes(), std::lcm(std::size_t{ 16 }, sizeof(Render::Vertex)));
            });
            mesh->mIndices.writable([&] { return allocateGeometry(mesh->mIndexBytes, 4); });
            auto vertexStaging = stage(std::as_bytes(vertices));
            auto indexStaging = allocateStaging(mesh->mIndexBytes);
            Render::writeMeshIndices(
                { indexStaging.mPage->mMemory.mapped() + indexStaging.mOffset, mesh->mIndexBytes }, indices, narrow);
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 2);
            const auto handle = mMeshes.insert(mesh);
            mesh->mVertexUpload = mPendingUploads.size();
            mPendingUploads.push_back({ std::move(vertexStaging), mesh, {}, vertices.size_bytes(), false, {}, false });
            mesh->mIndexUpload = mPendingUploads.size();
            mPendingUploads.push_back({ std::move(indexStaging), mesh, {}, mesh->mIndexBytes, true, {}, false });
            return handle;
        }

        void VulkanBackend::updateMesh(
            Render::MeshHandle handle, std::span<const Render::Vertex> vertices, std::span<const std::uint32_t> indices)
        {
            const auto& mesh = mMeshes.get(handle);
            if (vertices.empty() || vertices.size_bytes() > mesh->mVertexBytes
                || (!indices.empty() && vertices.size_bytes() != mesh->mVertexBytes)
                || (!indices.empty() && indices.size() != mesh->mIndexCount)
                || std::any_of(indices.begin(), indices.end(), [&](auto index) { return index >= vertices.size(); }))
                throw std::invalid_argument("Resident mesh updates require valid dimensions and indices");
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 2);
            // Coalesce repeated CPU updates before the next submission.
            for (bool index : { false, true })
            {
                if (index && indices.empty())
                    continue;
                const auto size = index ? mesh->mIndexBytes : vertices.size_bytes();
                const auto write = [&](Staging& staging) {
                    auto* destination = staging.mPage->mMemory.mapped() + staging.mOffset;
                    if (index)
                        Render::writeMeshIndices(
                            { destination, size }, indices, mesh->mIndexType == VK_INDEX_TYPE_UINT16);
                    else
                        std::memcpy(destination, vertices.data(), size);
                };
                auto& pending = index ? mesh->mIndexUpload : mesh->mVertexUpload;
                if (pending)
                {
                    auto& upload = mPendingUploads[*pending];
                    if (size <= upload.mSize)
                    {
                        // This slice has not been recorded/submitted. Reuse
                        // its host bytes, preserving a longer pending tail
                        // when a newer update replaces only the live prefix.
                        write(upload.mStaging);
                    }
                    else
                    {
                        upload.mStaging = allocateStaging(size);
                        write(upload.mStaging);
                        upload.mSize = size;
                    }
                }
                else
                {
                    auto staging = allocateStaging(size);
                    write(staging);
                    auto& versions = index ? mesh->mIndices : mesh->mVertices;
                    const auto capacity = index ? mesh->mIndexBytes : mesh->mVertexBytes;
                    std::shared_ptr<GeometryBuffer> preserve;
                    // A prefix update must retain the previous tail when the
                    // current range is still leased by an unfinished GPU frame.
                    if (size < capacity && versions.current().use_count() > 1)
                        preserve = versions.current();
                    versions.writable([&] {
                        return allocateGeometry(
                            capacity, index ? 4 : std::lcm(std::size_t{ 16 }, sizeof(Render::Vertex)));
                    });
                    pending = mPendingUploads.size();
                    mPendingUploads.push_back(
                        { std::move(staging), mesh, {}, size, index, {}, false, std::move(preserve) });
                }
            }
        }

        std::pair<std::shared_ptr<DescriptorPage>, VkDescriptorSet> VulkanBackend::allocateMaterialSet(
            VkDescriptorSetLayout layout, std::uint32_t bindings, std::vector<std::shared_ptr<DescriptorPage>>& pages)
        {
            auto info = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            info.descriptorSetCount = 1;
            info.pSetLayouts = &layout;
            VkResult result = VK_ERROR_OUT_OF_POOL_MEMORY;
            VkDescriptorSet descriptor = VK_NULL_HANDLE;
            std::shared_ptr<DescriptorPage> selected;
            for (const auto& page : pages)
            {
                if (page->mLive >= 1024)
                    continue;
                info.descriptorPool = page->mPool;
                result = vkAllocateDescriptorSets(mDevice, &info, &descriptor);
                if (result == VK_SUCCESS)
                {
                    selected = page;
                    break;
                }
                if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                    check(result, "Allocate texture descriptor");
            }
            if (result == VK_ERROR_OUT_OF_POOL_MEMORY || result == VK_ERROR_FRAGMENTED_POOL)
            {
                VkDescriptorPoolSize size{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024 * bindings };
                auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
                pool.maxSets = 1024;
                pool.poolSizeCount = 1;
                pool.pPoolSizes = &size;
                selected = std::make_shared<DescriptorPage>(mDevice);
                check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &selected->mPool),
                    "Create material descriptor pool");
                // Register the page before allocating a set so exceptions do
                // not strand an allocated set outside its page owner.
                pages.push_back(selected);
                info.descriptorPool = selected->mPool;
                result = vkAllocateDescriptorSets(mDevice, &info, &descriptor);
            }
            check(result, "Allocate texture descriptor");
            ++selected->mLive;
            return { std::move(selected), descriptor };
        }

        void VulkanBackend::allocateDescriptor(Image& image, bool bindless)
        {
            auto [page, descriptor] = allocateMaterialSet(mDescriptorLayout, 1, mDescriptorPools);
            image.mPool = std::move(page);
            image.mDescriptor = descriptor;
            VkDescriptorImageInfo binding{ image.mSampler, image.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            std::array<VkWriteDescriptorSet, 2> writes{};
            auto& write = writes[0];
            write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            write.dstSet = image.mDescriptor;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &binding;
            std::uint32_t count = 1;
            // The same view/sampler pair, at a stable slot in the global array.
            // Volumes are not 2D and keep only their set (effects bind those).
            if (mBindless && bindless && !image.mBindless)
            {
                if (const auto slot = mBindless->mSlots.allocate(mSubmission))
                {
                    image.mBindless = mBindless;
                    image.mBindlessSlot = *slot;
                    writes[1] = write;
                    writes[1].dstSet = mBindless->mSet;
                    writes[1].dstArrayElement = *slot;
                    count = 2;
                }
                else if (!mBindless->mExhaustedReported)
                {
                    // Draws with slotless textures sample the white fallback.
                    mBindless->mExhaustedReported = true;
                    std::fprintf(stderr, "Vulkan bindless texture array is full (%u slots)\n",
                        mBindless->mSlots.capacity());
                }
            }
            vkUpdateDescriptorSets(mDevice, count, writes.data(), 0, nullptr);
        }

        const PbrDescriptor& VulkanBackend::pbrDescriptor(Frame& frame, const Render::Draw& draw)
        {
            PbrDescriptorKey key{};
            for (std::size_t i = 0; i < key.size(); ++i)
                if (const auto handle = draw.mPbrMaps[i])
                    key[i] = (std::uint64_t{ handle.mGeneration } << 32) | handle.mIndex;
            auto [prepared, inserted] = mFramePbrDescriptors.getOrCreate(key);
            if (!inserted)
                return *prepared;
            auto& entry = mPbrDescriptors[key];
            std::array<VkDescriptorImageInfo, 4> images{};
            std::array<Image*, 2> targets{};
            std::array<std::uint32_t, 4> slots{};
            std::uint32_t flags = 0;
            for (std::size_t i = 0; i < images.size(); ++i)
            {
                const auto& image = mTextures.get(draw.mPbrMaps[i] ? draw.mPbrMaps[i] : mWhiteTexture,
                    "Invalid or expired Vulkan PBR texture handle");
                if (image->mAspect != VK_IMAGE_ASPECT_COLOR_BIT || (image->mTarget && i != 0 && i != 2))
                    throw std::invalid_argument("Invalid PBR color texture binding");
                if (image->mTarget)
                    targets[i / 2] = image.get();
                if (key[i])
                {
                    flags |= 32u << i;
                    if (image->mSrgb)
                        flags |= i == 3 ? 8192u : 32768u << i;
                }
                if (!entry)
                    images[i] = { image->mSampler, image->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                slots[i] = image->mBindlessSlot;
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
            }
            if (!entry && mBindless)
                entry = std::make_shared<PbrDescriptor>(); // Maps are sampled by slot.
            if (!entry)
            {
                auto descriptor = std::make_shared<PbrDescriptor>();
                auto [page, set] = allocateMaterialSet(mPbrLayout, images.size(), mPbrPools);
                descriptor->mPage = std::move(page);
                descriptor->mSet = set;
                std::array<VkWriteDescriptorSet, 4> writes{};
                for (std::uint32_t i = 0; i < writes.size(); ++i)
                {
                    auto& write = writes[i];
                    write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                    write.dstSet = set;
                    write.dstBinding = i;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[i];
                }
                vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                entry = std::move(descriptor);
            }
            frame.mResources.push_back(entry);
            entry->mSubmission = mSubmission;
            entry->mMapFlags = flags;
            entry->mTargets = targets;
            entry->mSlots = slots;
            prepared = entry.get();
            return *prepared;
        }

        const PbrDescriptor& VulkanBackend::legacyDescriptor(Frame& frame, const Render::Draw& draw)
        {
            PbrDescriptorKey key{};
            bool any = false;
            for (std::size_t i = 0; i < key.size(); ++i)
                if (const auto handle = draw.mLegacyMaps[i])
                {
                    key[i] = (std::uint64_t{ handle.mGeneration } << 32) | handle.mIndex;
                    any = true;
                }
            if (!any)
                return mEmptyLegacyDescriptor;
            auto [prepared, inserted] = mFrameLegacyDescriptors.getOrCreate(key);
            if (!inserted)
                return *prepared;
            auto& entry = mLegacyDescriptors[key];
            std::array<VkDescriptorImageInfo, 4> images{};
            std::array<std::uint32_t, 4> slots{};
            for (std::size_t i = 0; i < images.size(); ++i)
            {
                const auto image = mTextures.get(
                    key[i] ? draw.mLegacyMaps[i] : mWhiteTexture, "Invalid or expired Vulkan material texture handle");
                if (image->mAspect != VK_IMAGE_ASPECT_COLOR_BIT)
                    throw std::invalid_argument("Legacy material map must be a colour texture");
                slots[i] = image->mBindlessSlot;
                if (!entry)
                    images[i] = { image->mSampler, image->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
            }
            if (!entry && mBindless)
                entry = std::make_shared<PbrDescriptor>();
            if (!entry)
            {
                auto descriptor = std::make_shared<PbrDescriptor>();
                auto [page, set] = allocateMaterialSet(mExtraLayout, images.size(), mLegacyPools);
                descriptor->mPage = std::move(page);
                descriptor->mSet = set;
                std::array<VkWriteDescriptorSet, 4> writes{};
                for (std::uint32_t i = 0; i < writes.size(); ++i)
                {
                    auto& write = writes[i];
                    write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                    write.dstSet = set;
                    write.dstBinding = i;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[i];
                }
                vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                entry = std::move(descriptor);
            }
            frame.mResources.push_back(entry);
            entry->mSubmission = mSubmission;
            entry->mSlots = slots;
            prepared = entry.get();
            return *prepared;
        }

        bool VulkanBackend::supportsTextureFormat(Render::TextureFormat format, bool srgb) const
        {
            if (Render::compressedTexture(format) && !mFeatures.textureCompressionBC)
                return false;
            const auto slot = static_cast<std::size_t>(format);
            if (slot >= TextureFormats)
                return false;
            const auto& properties = mTextureProperties[slot][srgb];
            constexpr auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            return (properties.optimalTilingFeatures & required) == required;
        }

        bool VulkanBackend::supportsTexture(const Render::TextureData& data, const Render::SamplerState& state) const
        {
            if (data.mLevels.empty() || !supportsTextureFormat(data.mFormat, data.mSrgb))
                return false;
            const auto width = data.mLevels.front().mWidth;
            const auto height = data.mLevels.front().mHeight;
            const bool generate = data.mGenerateMipmaps && data.mLevels.size() == 1 && std::max(width, height) > 1;
            const auto levels = generate ? std::bit_width(std::max(width, height)) : data.mLevels.size();
            const auto slot = static_cast<std::size_t>(data.mFormat);
            const auto& limits = mTextureLimits[slot][data.mSrgb][generate];
            if (!width || !height || width > limits.maxExtent.width || height > limits.maxExtent.height
                || levels > limits.maxMipLevels || !(limits.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
                return false;
            VkFormatFeatureFlags required = 0;
            if (state.mMinFilter == Render::TextureFilter::Linear || state.mMagFilter == Render::TextureFilter::Linear
                || (state.mAnisotropy > 1 && mFeatures.samplerAnisotropy) || generate)
                required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if (generate)
                required |= VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
                    | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
            return (mTextureProperties[slot][data.mSrgb].optimalTilingFeatures & required) == required;
        }

        Render::TextureHandle VulkanBackend::createTexture(
            const Render::TextureData& data, const Render::SamplerState& state)
        {
            return createTexture(data, state, false);
        }

        Render::TextureHandle VulkanBackend::createDeferredTexture(
            const Render::TextureData& data, const Render::SamplerState& state)
        {
            if (mDeferredTexture)
                throw std::logic_error("A Vulkan texture upload is already being staged");
            return createTexture(data, state, true);
        }

        Render::TextureHandle VulkanBackend::createTexture(
            const Render::TextureData& data, const Render::SamplerState& state, bool deferred)
        {
            Render::validateTexture(data);
            const auto width = data.mLevels.front().mWidth;
            const auto height = data.mLevels.front().mHeight;
            if (!supportsTexture(data, state))
                throw std::runtime_error("Vulkan device does not support the texture layout, dimensions or filtering");
            const VkFormat format = textureFormat(data.mFormat, data.mSrgb);
            const bool generate = data.mGenerateMipmaps && data.mLevels.size() == 1 && std::max(width, height) > 1;
            const auto levels = generate ? static_cast<std::uint32_t>(std::bit_width(std::max(width, height)))
                                         : static_cast<std::uint32_t>(data.mLevels.size());
            auto image = createImage(width, height, format,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | (generate && levels > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                VK_IMAGE_ASPECT_COLOR_BIT, levels, 1, textureComponents(data.mFormat));
            image->mTextureFormat = data.mFormat;
            image->mSrgb = data.mSrgb;
            image->mSampler = sampler(state);
            allocateDescriptor(*image);
            std::size_t bytes = 0;
            for (const auto& level : data.mLevels)
            {
                bytes = Render::textureUploadOffset(bytes, data.mFormat);
                if (level.mBytes.size() > std::numeric_limits<std::size_t>::max() - bytes)
                    throw std::length_error("Texture upload size overflows the host address space");
                bytes += level.mBytes.size();
            }
            Upload upload;
            upload.mStaging
                = allocateStaging(bytes, std::lcm<std::size_t>(16, Render::textureCopyAlignment(data.mFormat)));
            upload.mImage = image;
            upload.mGenerateMipmaps = generate;
            upload.mImageCopies.reserve(data.mLevels.size());
            std::size_t offset = 0;
            for (std::size_t i = 0; i < data.mLevels.size(); ++i)
            {
                offset = Render::textureUploadOffset(offset, data.mFormat);
                const auto& level = data.mLevels[i];
                if (!deferred)
                    std::memcpy(upload.mStaging.mPage->mMemory.mapped() + upload.mStaging.mOffset + offset,
                        level.mBytes.data(), level.mBytes.size());
                VkBufferImageCopy copy{};
                copy.bufferOffset = upload.mStaging.mOffset + offset;
                copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, static_cast<std::uint32_t>(i), 0, 1 };
                copy.imageExtent = { level.mWidth, level.mHeight, 1 };
                upload.mImageCopies.push_back(copy);
                offset += level.mBytes.size();
            }
            if (!deferred)
                Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            const auto handle = mTextures.insert(image);
            if (deferred)
                mDeferredTexture.emplace(DeferredTexture{ handle, std::move(upload), {} });
            else
            {
                image->mUpload = mPendingUploads.size();
                mPendingUploads.push_back(std::move(upload));
            }
            return handle;
        }

        bool VulkanBackend::stageTexture(
            Render::TextureHandle texture, const Render::TextureData& data, std::size_t& bytes)
        {
            if (!mDeferredTexture || mDeferredTexture->mHandle != texture)
                throw std::invalid_argument("Vulkan texture does not have a deferred upload");
            auto& pending = *mDeferredTexture;
            const auto& copies = pending.mUpload.mImageCopies;
            const auto& image = *pending.mUpload.mImage;
            if (data.mFormat != image.mTextureFormat || data.mSrgb != image.mSrgb || data.mLevels.size() != copies.size())
                throw std::invalid_argument("Vulkan texture upload source changed");
            auto* mapped = pending.mUpload.mStaging.mPage->mMemory.mapped();
            const bool complete = pending.mProgress.copy(data.mLevels, bytes,
                [&](std::size_t index, std::size_t offset, std::span<const std::byte> chunk) {
                const auto& copy = copies[index];
                const auto& level = data.mLevels[index];
                if (level.mWidth != copy.imageExtent.width || level.mHeight != copy.imageExtent.height
                    || level.mBytes.size() != Render::textureLevelSize(data.mFormat, level.mWidth, level.mHeight))
                    throw std::invalid_argument("Vulkan texture mip changed during upload");
                std::memcpy(mapped + copy.bufferOffset + offset, chunk.data(), chunk.size());
            });
            if (!complete)
                return false;
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            pending.mUpload.mImage->mUpload = mPendingUploads.size();
            mPendingUploads.push_back(std::move(pending.mUpload));
            mDeferredTexture.reset();
            return true;
        }

        Render::TextureHandle VulkanBackend::createTextureSamplerView(
            Render::TextureHandle texture, const Render::SamplerState& state)
        {
            const auto& source = mTextures.get(texture);
            const auto& storage = source->mStorage ? source->mStorage : source;
            if (!storage->mTextureFormat)
                throw std::invalid_argument("Sampler views require an immutable uploaded 2D texture");
            const auto& properties
                = mTextureProperties[static_cast<std::size_t>(*storage->mTextureFormat)][storage->mSrgb];
            if ((state.mMinFilter == Render::TextureFilter::Linear || state.mMagFilter == Render::TextureFilter::Linear
                    || (state.mAnisotropy > 1 && mFeatures.samplerAnisotropy))
                && !(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                throw std::invalid_argument("Texture format does not support linear filtering");
            auto view = std::make_shared<Image>(mDevice);
            view->mStorage = storage;
            ++storage->mSamplerViews;
            view->mImage = storage->mImage;
            view->mView = storage->mView;
            view->mWidth = storage->mWidth;
            view->mHeight = storage->mHeight;
            view->mMipLevels = storage->mMipLevels;
            view->mTextureFormat = storage->mTextureFormat;
            view->mSrgb = storage->mSrgb;
            view->mUsesMipmaps = state.mUseMipmaps;
            view->mSampler = sampler(state);
            allocateDescriptor(*view);
            return mTextures.insert(std::move(view));
        }

        Render::TextureHandle VulkanBackend::createRenderTarget(std::uint32_t width, std::uint32_t height,
            const Render::SamplerState& requestedSampling, Render::TargetFormat format, bool mipmaps)
        {
            auto sampling = requestedSampling;
            if (!width || !height || width > mProperties.limits.maxFramebufferWidth
                || height > mProperties.limits.maxFramebufferHeight || width > mProperties.limits.maxImageDimension2D
                || height > mProperties.limits.maxImageDimension2D)
                throw std::invalid_argument("Invalid Vulkan render target dimensions");
            const auto slot = static_cast<std::size_t>(format);
            if (slot >= TargetFormats || !mTargetPasses[slot].mClear)
                throw std::invalid_argument("Unsupported native target format");
            const auto& properties = mTargetProperties[slot];
            if ((sampling.mMinFilter == Render::TextureFilter::Linear
                    || sampling.mMagFilter == Render::TextureFilter::Linear)
                && !(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                throw std::invalid_argument("Render-target format does not support linear filtering");
            const auto levels = mipmaps ? std::bit_width(std::max(width, height)) : 1u;
            constexpr auto mipFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
                | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if (mipmaps
                && (Render::targetHasDepth(format) || (properties.optimalTilingFeatures & mipFeatures) != mipFeatures))
                throw std::invalid_argument("Render-target format does not support color mip generation");
            auto image = createImage(width, height, TargetVkFormats[slot],
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, levels);
            image->mTarget = true;
            image->mUsesMipmaps = sampling.mUseMipmaps && mipmaps;
            ++mTargetCreations;
            image->mTargetFormat = format;
            sampling.mUseMipmaps = sampling.mUseMipmaps && mipmaps;
            if (levels > 1)
            {
                // Sampling sees the full chain; framebuffer attachments expose
                // only level zero as required by Vulkan.
                auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
                view.image = image->mImage;
                view.viewType = VK_IMAGE_VIEW_TYPE_2D;
                view.format = TargetVkFormats[slot];
                view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                check(vkCreateImageView(mDevice, &view, nullptr, &image->mAttachmentView),
                    "Create mipmapped framebuffer attachment");
            }
            image->mSampler = sampler(sampling);
            allocateDescriptor(*image);
            if (Render::targetHasDepth(format))
                image->mDepth = createImage(width, height, mDepthFormat,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT);
            if (hasNormals(format))
            {
                image->mNormals = createImage(width, height, mNormalFormat,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT);
                image->mNormals->mSampler = image->mSampler;
                allocateDescriptor(*image->mNormals);
                image->mNormals->mUpload = mPendingUploads.size();
                mPendingUploads.push_back({ {}, {}, image->mNormals, 0, false, {}, false });
            }
            const std::array attachments{ image->mAttachmentView ? image->mAttachmentView : image->mView,
                image->mDepth ? image->mDepth->mView : VK_NULL_HANDLE,
                image->mNormals ? image->mNormals->mView : VK_NULL_HANDLE };
            auto info = vkInfo<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
            info.renderPass = mTargetPasses[slot].mClear;
            info.attachmentCount = image->mNormals ? 3 : image->mDepth ? 2 : 1;
            info.pAttachments = attachments.data();
            info.width = width;
            info.height = height;
            info.layers = 1;
            check(vkCreateFramebuffer(mDevice, &info, nullptr, &image->mFramebuffer), "Create Vulkan render target");
            if (Render::targetHasDepth(format))
                warmPipelines(slot + 1);
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            const auto handle = mTextures.insert(image);
            image->mUpload = mPendingUploads.size();
            // Initialize even targets sampled before their first camera render.
            mPendingUploads.push_back({ {}, {}, image, 0, false, {}, false });
            return handle;
        }

        Render::TextureHandle VulkanBackend::createVolume(std::uint32_t width, std::uint32_t height,
            std::uint32_t depth, std::span<const std::byte> rgba, const Render::SamplerState& requestedSampling)
        {
            const auto limit = mProperties.limits.maxImageDimension3D;
            if (!width || !height || depth < 2 || width > limit || height > limit || depth > limit
                || VkDeviceSize(width) * height * depth * 4 != rgba.size())
                throw std::invalid_argument("Invalid volume texture dimensions");
            auto image = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, depth);
            auto sampling = requestedSampling;
            sampling.mUseMipmaps = false;
            image->mSampler = sampler(sampling);
            allocateDescriptor(*image, false);
            Upload upload;
            upload.mImage = image;
            upload.mStaging = stage(rgba);
            upload.mSize = rgba.size();
            VkBufferImageCopy copy{};
            copy.bufferOffset = upload.mStaging.mOffset;
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.imageExtent = { width, height, depth };
            upload.mImageCopies.push_back(copy);
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            const auto handle = mTextures.insert(image);
            image->mUpload = mPendingUploads.size();
            mPendingUploads.push_back(std::move(upload));
            return handle;
        }

        Render::TextureHandle VulkanBackend::depthTexture(Render::TextureHandle target)
        {
            auto image = mTextures.get(target);
            if (!image->mTarget || !image->mDepth)
                throw std::invalid_argument("Depth sampling requires a render target");
            auto depth = image->mDepth;
            if (!depth->mDescriptor)
            {
                Render::SamplerState sampling;
                sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
                sampling.mUseMipmaps = false;
                sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
                depth->mSampler = sampler(sampling);
                allocateDescriptor(*depth);
            }
            return mTextures.insert(std::move(depth));
        }

        Render::TextureHandle VulkanBackend::normalTexture(Render::TextureHandle target)
        {
            const auto image = mTextures.get(target);
            if (!image->mNormals)
                throw std::invalid_argument("Render target has no normal attachment");
            return mTextures.insert(image->mNormals);
        }
        Render::TextureHandle VulkanBackend::worldDepthTexture(Render::TextureHandle target)
        {
            auto image = mTextures.get(target);
            if (!image->mTarget || !image->mDepth)
                throw std::invalid_argument("World depth requires a render target");
            if (!image->mWorldDepth)
                image->mWorldDepth = createDepthSnapshot(image->mWidth, image->mHeight);
            return mTextures.insert(image->mWorldDepth);
        }
        std::shared_ptr<Image> VulkanBackend::createDepthSnapshot(std::uint32_t width, std::uint32_t height)
        {
            auto depth = createImage(width, height, mDepthFormat,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
            Render::SamplerState sampling;
            sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
            sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
            sampling.mUseMipmaps = false;
            depth->mSampler = sampler(sampling);
            allocateDescriptor(*depth);
            return depth;
        }

        void VulkanBackend::writeWaterSet(VkDescriptorSet set, const Image& depth, const Image& color)
        {
            const std::array images{
                VkDescriptorImageInfo{ depth.mSampler, depth.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                VkDescriptorImageInfo{ color.mSampler, color.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            };
            auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            write.dstSet = set;
            write.dstBinding = 0;
            write.descriptorCount = static_cast<std::uint32_t>(images.size());
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = images.data();
            vkUpdateDescriptorSets(mDevice, 1, &write, 0, nullptr);
        }

        std::shared_ptr<Image> VulkanBackend::createWaterSnapshot(
            std::uint32_t width, std::uint32_t height, VkFormat colorFormat)
        {
            Render::SamplerState sampling;
            sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
            sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
            sampling.mUseMipmaps = false;
            auto depth = createImage(width, height, mDepthFormat,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
            depth->mSampler = sampler(sampling);
            if (colorFormat != VK_FORMAT_UNDEFINED)
            {
                // Same format as the pass's colour attachment, for vkCmdCopyImage.
                depth->mWaterColor = createImage(width, height, colorFormat,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                depth->mWaterColor->mSampler = sampler(sampling);
                depth->mWaterColorFormat = colorFormat;
            }
            // The shader treats a 1x1 colour binding as "no colour snapshot".
            auto [page, set] = allocateMaterialSet(mWaterLayout, 2, mWaterPools);
            depth->mPool = std::move(page);
            depth->mDescriptor = set;
            writeWaterSet(set, *depth, depth->mWaterColor ? *depth->mWaterColor : *mTextures.get(mWhiteTexture));
            return depth;
        }

        unsigned VulkanBackend::beginTiming(Frame& frame, std::string_view label)
        {
            if (!mDiagnostics || !frame.mQueries || frame.mQueryCount + 2 > TimingQueries)
                return std::numeric_limits<unsigned>::max();
            const auto index = static_cast<unsigned>(frame.mRegions.size());
            frame.mRegions.push_back({ std::string(label), frame.mQueryCount, frame.mQueryCount + 1 });
            frame.mQueryCount += 2;
            vkCmdWriteTimestamp(
                frame.mCommands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, frame.mQueries, frame.mRegions.back().mStart);
            return index;
        }
        void VulkanBackend::endTiming(Frame& frame, unsigned index)
        {
            if (index < frame.mRegions.size())
                vkCmdWriteTimestamp(
                    frame.mCommands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, frame.mQueries, frame.mRegions[index].mEnd);
        }
        void VulkanBackend::collectTimings(Frame& frame)
        {
            if (!mDiagnostics)
            {
                mGpuTimings.clear();
                mGpuAvailable = false;
                return;
            }
            if (!frame.mQueryCount)
                return;
            using Query = TimingQuery;
            auto& results = mTimingResults;
            results.resize(TimingQueries);
            const auto status = vkGetQueryPoolResults(mDevice, frame.mQueries, 0, frame.mQueryCount,
                frame.mQueryCount * sizeof(Query), results.data(), sizeof(Query),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (status == VK_NOT_READY)
                return;
            check(status, "Read completed GPU timings");
            for (unsigned i = 0; i < frame.mQueryCount; ++i)
                if (!results[i].available)
                    return;
            mGpuTimings.clear();
            const auto mask = mTimestampBits >= 64 ? ~std::uint64_t{ 0 } : (std::uint64_t{ 1 } << mTimestampBits) - 1;
            for (const auto& region : frame.mRegions)
            {
                const auto ticks = (results[region.mEnd].value - results[region.mStart].value) & mask;
                const auto milliseconds = ticks * double(mProperties.limits.timestampPeriod) / 1e6;
                auto entry = std::find_if(
                    mGpuTimings.begin(), mGpuTimings.end(), [&](const auto& t) { return t.mName == region.mName; });
                if (entry == mGpuTimings.end())
                    mGpuTimings.push_back({ region.mName, milliseconds });
                else
                    entry->mMilliseconds += milliseconds;
            }
            mGpuAvailable = true;
        }

        void VulkanBackend::sampleImage(Frame& frame, Image& image, VkPipelineStageFlags stages)
        {
            const auto commands = frame.mCommands;
            if (image.mStorage)
            {
                sampleImage(frame, *image.mStorage, stages);
                return;
            }
            if (image.mMipsDirty && image.mUsesMipmaps)
            {
                const auto timing = beginTiming(frame, "Mip generation");
                generateTargetMips(commands, image);
                endTiming(frame, timing);
                image.mMipsDirty = false;
                image.mWriter = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                image.mReaders = VK_PIPELINE_STAGE_TRANSFER_BIT;
                image.mVisible = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            }
            const auto missing = stages & ~image.mVisible;
            if (image.mWriter && missing)
            {
                auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                barrier.srcAccessMask
                    = (image.mWriter & VK_PIPELINE_STAGE_TRANSFER_BIT ? VK_ACCESS_TRANSFER_WRITE_BIT : 0)
                    | (image.mWriter & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                            ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                            : 0)
                    | (image.mWriter
                                & (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                                    | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                            ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                            : 0);
                barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.image = image.mImage;
                barrier.subresourceRange = { image.mAspect, 0, image.mMipLevels, 0, 1 };
                if ((image.mAspect & VK_IMAGE_ASPECT_DEPTH_BIT) && mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                    barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                vkCmdPipelineBarrier(commands, image.mWriter, missing, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                image.mVisible |= stages;
            }
            image.mReaders |= stages;
        }

        void VulkanBackend::generateTargetMips(VkCommandBuffer commands, const Image& target)
        {
            if (target.mMipLevels < 2)
                return;
            constexpr auto shaders = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            std::array<VkImageMemoryBarrier, 2> barriers{};
            for (auto& barrier : barriers)
            {
                barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                barrier.image = target.mImage;
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            barriers[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 1, target.mMipLevels - 1, 0, 1 };
            barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT
                | (target.mReaders & (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
                        ? VK_ACCESS_SHADER_READ_BIT
                        : 0);
            barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(commands,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | target.mReaders | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers.data());
            auto width = static_cast<std::int32_t>(target.mWidth);
            auto height = static_cast<std::int32_t>(target.mHeight);
            for (std::uint32_t level = 1; level < target.mMipLevels; ++level)
            {
                VkImageBlit blit{};
                blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
                blit.srcOffsets[1] = { width, height, 1 };
                width = std::max(1, width / 2);
                height = std::max(1, height / 2);
                blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
                blit.dstOffsets[1] = { width, height, 1 };
                vkCmdBlitImage(commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.mImage,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                auto& finished = barriers[0];
                finished.subresourceRange.baseMipLevel = level - 1;
                finished.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                finished.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                finished.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                finished.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(
                    commands, VK_PIPELINE_STAGE_TRANSFER_BIT, shaders, 0, 0, nullptr, 0, nullptr, 1, &finished);
                auto& next = barriers[1];
                next.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1 };
                next.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                const bool last = level + 1 == target.mMipLevels;
                next.newLayout = last ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                next.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                next.dstAccessMask = last ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    last ? shaders : VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &next);
            }
        }

        void VulkanBackend::copyWorldDepth(VkCommandBuffer commands, Image& target, const VkRect2D* region)
        {
            copyDepth(commands, *target.mDepth, *target.mWorldDepth, target.mWorldDepthInitialized, region);
        }

        namespace
        {
            // Limit a whole-image copy to a rectangle. The first copy into an
            // image stays complete, so no texel is ever left undefined.
            void restrictCopy(VkImageCopy& copy, const VkRect2D* region, bool initialized)
            {
                if (!region || !initialized || region->offset.x < 0 || region->offset.y < 0)
                    return;
                const auto x = static_cast<std::uint32_t>(region->offset.x);
                const auto y = static_cast<std::uint32_t>(region->offset.y);
                if (x >= copy.extent.width || y >= copy.extent.height)
                    return;
                const auto width = std::min(region->extent.width, copy.extent.width - x);
                const auto height = std::min(region->extent.height, copy.extent.height - y);
                if (!width || !height)
                    return;
                copy.srcOffset = copy.dstOffset = { region->offset.x, region->offset.y, 0 };
                copy.extent = { width, height, 1 };
            }
        }

        void VulkanBackend::copyDepth(VkCommandBuffer commands, const Image& source, Image& destination,
            bool& initialized, const VkRect2D* region)
        {
            std::array<VkImageMemoryBarrier, 2> barriers{};
            for (auto& barrier : barriers)
            {
                barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
                if (mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                    barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            }
            barriers[0].image = source.mImage;
            barriers[0].oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[1].image = destination.mImage;
            barriers[1].oldLayout = initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].srcAccessMask = initialized ? VK_ACCESS_SHADER_READ_BIT : 0;
            barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(commands,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers.data());
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
            copy.extent = { std::min(source.mWidth, destination.mWidth), std::min(source.mHeight, destination.mHeight),
                1 };
            restrictCopy(copy, region, initialized);
            vkCmdCopyImage(commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[0].dstAccessMask
                = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 0, nullptr, 2, barriers.data());
            destination.mDepthReadOnly = true;
            destination.mWriter = VK_PIPELINE_STAGE_TRANSFER_BIT;
            destination.mReaders = 0;
            destination.mVisible = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            initialized = true;
        }

        void VulkanBackend::copyColor(VkCommandBuffer commands, VkImage source, VkImageLayout layout,
            VkPipelineStageFlags sourceStages, Image& destination, bool& initialized, const VkRect2D* region)
        {
            std::array<VkImageMemoryBarrier, 2> barriers{};
            for (auto& barrier : barriers)
            {
                barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            }
            barriers[0].image = source;
            barriers[0].oldLayout = layout;
            barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[1].image = destination.mImage;
            barriers[1].oldLayout = initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].srcAccessMask = initialized ? VK_ACCESS_SHADER_READ_BIT : 0;
            barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(commands,
                sourceStages | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers.data());
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.extent = { destination.mWidth, destination.mHeight, 1 };
            restrictCopy(copy, region, initialized);
            vkCmdCopyImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].newLayout = layout;
            barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barriers[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                nullptr, 2, barriers.data());
            destination.mWriter = VK_PIPELINE_STAGE_TRANSFER_BIT;
            destination.mReaders = 0;
            destination.mVisible = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            initialized = true;
        }

        void VulkanBackend::preparePointShadows(Frame& frame, std::span<const Render::Pass> passes)
        {
            const Render::PointShadowSet* set = nullptr;
            for (const auto& pass : passes)
                if (pass.mPointShadows)
                {
                    set = pass.mPointShadows.get();
                    break;
                }
            struct PointShadowData
            {
                std::array<std::array<float, 4>, Render::PointShadowSet::MaxLights> mLights{};
                std::array<float, 16> mViewToWorld = Render::IdentityTransform;
                std::array<float, 4> mParameters{};
                std::array<float, 4> mAtlas{};
                // std140 vec4 strength[MaxLights / 4]: tightly packed floats.
                std::array<float, Render::PointShadowSet::MaxLights> mStrength{};
                // x: ambient occlusion strength (zero: none this frame),
                // y: unused, z: occlusion sampling radius (world units).
                std::array<float, 4> mAoParameters{};
                // Physical sky (framestate.glsl): zero mSkySun[3] without one.
                std::array<float, 4> mSkySun{};
                std::array<float, 4> mSkyStars{};
                std::array<float, 4> mSkyMoons{};
                std::array<float, 4> mSkyFloor{};
                std::array<float, 4> mSkyExtra{};
                std::array<float, 4> mSkyClouds{};
                std::array<float, 4> mSkyClouds2{};
                // Rain (Render::RainFrame): zero mRainState without any.
                std::array<std::array<float, 4>, 3> mRainWorldFromView{};
                std::array<float, 4> mRainCoverMap{};
                std::array<float, 4> mRainCoverHeight{};
                std::array<float, 4> mRainState{};
                std::array<float, 4> mRainFall{};
                std::array<float, 4> mRainPattern{};
                std::array<float, 4> mRainLight{};
                std::array<float, 16> mRainHistoryClip{};
                std::array<float, 4> mRainHistoryWindow{};
                std::array<float, 4> mRainHistoryDepth{};
                std::array<float, 4> mRainHistoryEye{};
                std::array<float, 4> mSkyCloudMotion{};
                std::array<float, 4> mSkyCloudTint{};
                std::array<float, 4> mSkyCloudSun{};
                std::array<std::array<float, 4>, 2 * Render::PhysicalSkyFrame::MaxSprites> mSkySprites{};
                std::array<std::array<float, 4>, Render::PhysicalSkyFrame::MaxSprites> mSkySpriteBounds{};
                // Distant land (Render::DistantLandFrame): zero weights without.
                std::array<std::array<float, 4>, 3> mDistantFromView{};
                std::array<std::array<float, 4>, 2> mDistantMap{};
                std::array<float, 4> mDistantState{};
                std::array<float, 4> mDistantEye{};
                std::array<float, 4> mMistState{};
                std::array<float, 4> mMistWind{};
                // Light under water (Render::WaterLightFrame).
                std::array<std::array<float, 4>, 3> mWaterFromView{};
                std::array<float, 4> mWaterLight{};
                std::array<float, 4> mWaterSun{};
                // Ripples (Render::RippleFrame): zero w without any.
                std::array<float, 4> mWaterRipples{};
            } data;
            static_assert(Render::PointShadowSet::MaxLights % 4 == 0);
            static_assert(sizeof(PointShadowData)
                == 16 * Render::PointShadowSet::MaxLights + 64 + 16 + 16 + 4 * Render::PointShadowSet::MaxLights + 16
                    + 7 * 16 + 9 * 16 + 64 + 3 * 16 + 3 * 16 + 3 * 16 * Render::PhysicalSkyFrame::MaxSprites
                    + 15 * 16);
            mSky.mFrame.reset();
            for (const auto& pass : passes)
                if (pass.mPhysicalSky)
                {
                    if (ensurePhysicalSky())
                    {
                        mSky.mFrame = pass.mPhysicalSky;
                        const auto& sky = *mSky.mFrame;
                        data.mSkySun = sky.mSun;
                        data.mSkySun[3] = std::max(sky.mSun[3], 1e-6f);
                        data.mSkyStars = sky.mStars;
                        data.mSkyMoons = sky.mMoons;
                        data.mSkyFloor = sky.mFloor;
                        data.mSkyExtra = sky.mExtra;
                        data.mSkyClouds = sky.mClouds;
                        data.mSkyClouds2 = sky.mClouds2;
                        data.mSkyCloudMotion = sky.mCloudMotion;
                        data.mSkyCloudTint = sky.mCloudTint;
                        data.mSkyCloudSun = sky.mCloudSun;
                        data.mSkySprites = sky.mSprites;
                        data.mSkySpriteBounds = sky.mSpriteBounds;
                    }
                    break;
                }
            mWaterLight.reset();
            for (const auto& pass : passes)
                if (pass.mWaterLight)
                {
                    mWaterLight = pass.mWaterLight;
                    data.mWaterFromView = mWaterLight->mWorldFromView;
                    data.mWaterLight = { mWaterLight->mHeight, mWaterLight->mStrength, mWaterLight->mSeconds,
                        mWaterLight->mClarity };
                    data.mWaterSun = { mWaterLight->mShift[0], mWaterLight->mShift[1], mWaterLight->mWaves, mWaterLight->mFoam };
                    break;
                }
            mRipples.mFrame.reset();
            for (const auto& pass : passes)
                if (pass.mRipples)
                {
                    if (!ensureRipples())
                        break;
                    mRipples.mFrame = pass.mRipples;
                    planRipples();
                    constexpr double texel = Render::RippleFrame::TexelSize, size = Render::RippleFrame::Size;
                    data.mWaterFromView = mRipples.mFrame->mWorldFromView;
                    const auto onMap = [&](int axis) {
                        return static_cast<float>((data.mWaterFromView[axis][3] / texel
                                                      - static_cast<double>(mRipples.mNext.mCentre[axis]) + 0.5)
                                / size
                            + 0.5);
                    };
                    data.mWaterRipples = { onMap(0), onMap(1), static_cast<float>(1 / (texel * size)), 1 };
                    break;
                }
            if (!mRipples.mFrame)
                mRipples.mNow.mValid = false;
            mDistantLand.mFrame.reset();
            for (const auto& pass : passes)
                if (pass.mDistantLand && pass.mDistantLand->mIndoors)
                {
                    mDistantLand.mFrame = pass.mDistantLand;
                    mDistantLand.mWeights = {};
                    const auto& eye = pass.mDistantLand->mEye;
                    data.mDistantEye = { static_cast<float>(eye[0]), static_cast<float>(eye[1]),
                        static_cast<float>(eye[2]), 0 };
                    data.mMistState = { 0, 0, pass.mDistantLand->mMistSeconds, 0 };
                    break;
                }
                else if (pass.mDistantLand)
                {
                    if (!ensureDistantLand())
                        break;
                    mDistantLand.mFrame = pass.mDistantLand;
                    planDistantLand();
                    const auto& land = *mDistantLand.mFrame;
                    data.mDistantFromView = land.mWorldFromView;
                    for (unsigned i = 0; i < 2; ++i)
                    {
                        const auto& map = mDistantLand.mNext.mMaps[i];
                        data.mDistantMap[i]
                            = { static_cast<float>((land.mEye[0] - map.mCentre[0]) / map.mExtent + 0.5),
                                  static_cast<float>((land.mEye[1] - map.mCentre[1]) / map.mExtent + 0.5),
                                  static_cast<float>(1 / map.mExtent), mDistantLand.mWeights[i] };
                    }
                    data.mDistantState = { static_cast<float>(land.mEye[2]), land.mStart, land.mWaterHeight,
                        land.mStrength };
                    data.mDistantEye = { static_cast<float>(land.mEye[0]), static_cast<float>(land.mEye[1]),
                        static_cast<float>(land.mEye[2]), land.mCragStrength };
                    data.mMistState = { land.mMistAmount[0], land.mMistAmount[1], land.mMistSeconds, 0 };
                    data.mMistWind = { land.mMistDrift[0], land.mMistDrift[1], 0, 0 };
                    break;
                }
            // The pass that computes this frame's occlusion (renderFrame chose it).
            mAo.mSampled = false;
            for (const auto& pass : mPreparedPasses)
                if (pass.mAmbientOcclusion)
                {
                    // A result image never written yet is not bound; that one
                    // frame goes unoccluded.
                    mAo.mSampled = mAo.mResult && mAo.mResultWritten;
                    if (mAo.mSampled)
                        data.mAoParameters = { pass.mAmbientOcclusion->mIntensity, 0, pass.mAmbientOcclusion->mRadius, 0 };
                    break;
                }
            mRainFrame.reset();
            mRainHistoryUsed = false;
            for (const auto& pass : passes)
                if (pass.mRain)
                {
                    mRainFrame = pass.mRain;
                    data.mRainWorldFromView = mRainFrame->mWorldFromView;
                    data.mRainCoverMap = mRainFrame->mCoverMap;
                    if (!mRainFrame->mCover)
                        data.mRainCoverMap[3] = 0;
                    data.mRainCoverHeight = mRainFrame->mCoverHeight;
                    data.mRainState = mRainFrame->mState;
                    data.mRainFall = mRainFrame->mFall;
                    data.mRainPattern = mRainFrame->mPattern;
                    data.mRainLight = mRainFrame->mLight;
                    if (mRainHistory.mSnapshot && mRainHistory.mSubmission + 1 == mSubmission)
                    {
                        mRainHistoryUsed = true;
                        const auto& last = *mRainHistory.mFrame;
                        std::copy(last.mClipFromRelative.begin(), last.mClipFromRelative.end(),
                            data.mRainHistoryClip.begin());
                        data.mRainHistoryWindow = mRainHistory.mWindow;
                        data.mRainHistoryDepth = last.mDepthProjection;
                        for (std::size_t i = 0; i < 3; ++i)
                            data.mRainHistoryEye[i] = mRainFrame->mWorldFromView[i][3] - last.mWorldFromView[i][3];
                        data.mRainHistoryEye[3] = 1;
                    }
                    break;
                }
            frame.mPointShadowAtlas.reset();
            if (set && set->mCount && set->mAtlas && set->mAtlasSize[0] > 0 && set->mAtlasSize[1] > 0)
            {
                auto atlas = mTextures.get(set->mAtlas, "Invalid or expired Vulkan point shadow atlas");
                if (!(atlas->mAspect & VK_IMAGE_ASPECT_DEPTH_BIT))
                    throw std::invalid_argument("Point shadow atlas must be a depth texture");
                frame.mPointShadowAtlas = std::move(atlas);
                data.mLights = set->mLights;
                data.mViewToWorld = set->mViewToWorld;
                data.mParameters = { static_cast<float>(std::min(set->mCount, Render::PointShadowSet::MaxLights)),
                    set->mFaceSize, set->mNear, 0 };
                data.mAtlas = { 1 / set->mAtlasSize[0], 1 / set->mAtlasSize[1], set->mAtlasSize[0], set->mAtlasSize[1] };
                data.mStrength = set->mStrength;
            }
            auto staging = allocateStaging(
                sizeof(data), std::max(VkDeviceSize{ 16 }, mProperties.limits.minUniformBufferOffsetAlignment));
            std::memcpy(staging.mPage->mMemory.mapped() + staging.mOffset, &data, sizeof(data));
            if (staging.mPage->mLastUploadSubmission != mSubmission)
            {
                frame.mUploads.push_back(staging.mPage);
                staging.mPage->mLastUploadSubmission = mSubmission;
            }
            frame.mPointShadowBuffer = { staging.mPage->mBuffer, staging.mOffset, sizeof(data) };
        }

        void VulkanBackend::ensureClusterBuffers(Frame& frame)
        {
            // Data descriptors always bind both buffers; without a grid this
            // frame they keep their previous (or minimal) contents unread.
            const auto gridBytes = mClusterFrame ? mClusterFrame->mGridBytes : MinimumClusterGridBytes;
            const auto indexBytes = mClusterFrame ? mClusterFrame->mIndexBytes : MinimumClusterIndexBytes;
            constexpr VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (!frame.mClusterGrid || frame.mClusterGrid->mSize < gridBytes)
                frame.mClusterGrid = createBuffer(gridBytes, usage, MemoryKind::Geometry);
            if (!frame.mClusterIndices || frame.mClusterIndices->mSize < indexBytes)
                frame.mClusterIndices = createBuffer(
                    std::max(indexBytes, frame.mClusterIndices ? frame.mClusterIndices->mSize * 2 : 0),
                    usage, MemoryKind::Geometry);
        }

        void VulkanBackend::prepareTerrainSnapshot(Frame& frame)
        {
            PreparedPass* snapshot = nullptr;
            for (auto& pass : mPreparedPasses)
                if (pass.mTerrainSnapshot)
                {
                    // Only one capture per frame; later requests keep ordinary shading.
                    if (snapshot || (!pass.mTarget && !mCaptureSupported) || (pass.mTarget && !pass.mTarget->mDepth))
                        pass.mTerrainSnapshot = false;
                    else
                        snapshot = &pass;
                }
            if (!snapshot)
            {
                for (auto& draw : mPrepared)
                    draw.mTerrainBlend = false;
                return;
            }
            const auto width = snapshot->mTarget ? snapshot->mTarget->mWidth : mExtent.width;
            const auto height = snapshot->mTarget ? snapshot->mTarget->mHeight : mExtent.height;
            const auto format
                = snapshot->mTarget ? TargetVkFormats[static_cast<std::size_t>(snapshot->mTarget->mTargetFormat)]
                                    : mColorFormat;
            Render::SamplerState sampling;
            sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
            sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
            sampling.mUseMipmaps = false;
            if (!frame.mTerrainColor || frame.mTerrainColor->mWidth != width || frame.mTerrainColor->mHeight != height
                || frame.mTerrainColorFormat != format)
            {
                frame.mTerrainColor = createImage(width, height, format,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                frame.mTerrainColor->mSampler = sampler(sampling);
                frame.mTerrainColorFormat = format;
                frame.mTerrainColorInitialized = false;
            }
            if (!frame.mTerrainDepth || frame.mTerrainDepth->mWidth != width
                || frame.mTerrainDepth->mHeight != height)
            {
                frame.mTerrainDepth = createDepthSnapshot(width, height);
                frame.mTerrainDepthInitialized = false;
            }
            frame.mResources.push_back(frame.mTerrainColor);
            frame.mResources.push_back(frame.mTerrainDepth);
        }

        void VulkanBackend::prepareSoftParticleSnapshots(Frame& frame)
        {
            if (frame.mSoftDepths.size() < mPreparedPasses.size())
                frame.mSoftDepths.resize(mPreparedPasses.size());
            for (std::size_t i = 0; i < mPreparedPasses.size(); ++i)
            {
                auto& pass = mPreparedPasses[i];
                pass.mSoftParticles |= pass.mBloomDepth;
                if (!pass.mSoftParticles)
                    continue;
                if (pass.mTarget && !pass.mTarget->mDepth)
                {
                    pass.mSoftParticles = false;
                    continue;
                }
                const auto width = pass.mTarget ? pass.mTarget->mWidth : mExtent.width;
                const auto height = pass.mTarget ? pass.mTarget->mHeight : mExtent.height;
                auto& snapshot = frame.mSoftDepths[i];
                if (!snapshot || snapshot->mWidth != width || snapshot->mHeight != height)
                    snapshot = createDepthSnapshot(width, height);
                pass.mSoftDepth = snapshot;
                frame.mResources.push_back(snapshot);
                const auto draws = mPrepared.begin() + static_cast<std::ptrdiff_t>(pass.mFirst);
                if (pass.mBloomDepth
                    && std::any_of(draws, draws + static_cast<std::ptrdiff_t>(pass.mCount),
                        [](const auto& draw) { return draw.mClearDepthBefore; }))
                {
                    auto& hands = frame.mHandDepth;
                    if (!hands || hands->mWidth != width || hands->mHeight != height)
                        hands = createDepthSnapshot(width, height);
                    pass.mHandDepth = hands;
                    frame.mResources.push_back(hands);
                }
            }
        }

        void VulkanBackend::initializeSnapshots(Frame& frame)
        {
            // Data sets bind the snapshots for every draw. Give newly created
            // images a valid sampled layout before any draw can reference them.
            std::array<VkImageMemoryBarrier, 2> barriers{};
            std::uint32_t count = 0;
            const auto initialize = [&](const std::shared_ptr<Image>& image, bool& initialized, bool depth) {
                if (!image || initialized)
                    return;
                auto& barrier = barriers[count++];
                barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.image = image->mImage;
                barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                barrier.subresourceRange
                    = { VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1 };
                if (depth && mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                    barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                // Content is undefined until the first capture; the shader
                // only reads it behind the per-pass terrain blending flag.
                initialized = true;
            };
            initialize(frame.mTerrainColor, frame.mTerrainColorInitialized, false);
            initialize(frame.mTerrainDepth, frame.mTerrainDepthInitialized, true);
            if (count)
                vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, count, barriers.data());
        }

        void VulkanBackend::transition(VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspect,
            VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
            VkPipelineStageFlags srcStages, VkPipelineStageFlags dstStages)
        {
            auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
            barrier.srcAccessMask = srcAccess;
            barrier.dstAccessMask = dstAccess;
            barrier.oldLayout = from;
            barrier.newLayout = to;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = { aspect, 0, 1, 0, 1 };
            if ((aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdPipelineBarrier(commands, srcStages, dstStages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }

#ifdef OPENMW_VULKAN_FSR
        namespace
        {
            constexpr VkFormat UpscaleColorFormat = VK_FORMAT_R8G8B8A8_UNORM;

            void checkFfx(FfxErrorCode code, const char* what)
            {
                if (code != FFX_OK)
                    throw std::runtime_error(std::string("FidelityFX: ") + what + " failed (" + std::to_string(code) + ")");
            }

            FfxResource ffxImage(const Image& image, VkFormat format, VkImageUsageFlags usage, const wchar_t* name,
                FfxResourceStates state, bool storage)
            {
                auto info = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
                info.imageType = VK_IMAGE_TYPE_2D;
                info.format = format;
                info.extent = { image.mWidth, image.mHeight, 1 };
                info.mipLevels = 1;
                info.arrayLayers = 1;
                info.samples = VK_SAMPLE_COUNT_1_BIT;
                info.tiling = VK_IMAGE_TILING_OPTIMAL;
                info.usage = usage;
                return ffxGetResourceVK(reinterpret_cast<void*>(image.mImage),
                    ffxGetImageResourceDescriptionVK(
                        image.mImage, info, storage ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY),
                    name, state);
            }

            constexpr VkImageUsageFlags ColorUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            constexpr VkImageUsageFlags DataUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        }

        void VulkanBackend::releaseUpscalerContexts() noexcept
        {
            auto& u = mUpscaler;
            if (u.mInterpolation)
                ffxFrameInterpolationContextDestroy(u.mInterpolation.get());
            if (u.mOpticalFlow)
                ffxOpticalflowContextDestroy(u.mOpticalFlow.get());
            if (u.mContext)
                ffxFsr3UpscalerContextDestroy(u.mContext.get());
            u.mInterpolation.reset();
            u.mOpticalFlow.reset();
            u.mContext.reset();
            if (u.mShared)
                for (unsigned i = 0; i < u.mSharedCount; ++i)
                    u.mInterface.fpDestroyResource(&u.mInterface, u.mSharedResources[i], u.mSharedId);
            u.mSharedCount = 0;
            u.mInput.reset();
            u.mDepth.reset();
            u.mMotion.reset();
            u.mReactive.reset();
            u.mOutput.reset();
            u.mWithInterface.reset();
            u.mInterpolated.reset();
            u.mRender = u.mDisplay = {};
            u.mHasHistory = false;
        }

        void VulkanBackend::destroyUpscaler() noexcept
        {
            auto& u = mUpscaler;
            releaseUpscalerContexts();
            if (u.mShared)
                u.mInterface.fpDestroyBackendContext(&u.mInterface, u.mSharedId);
            u.mShared = false;
            vkDestroyPipeline(mDevice, u.mPreparePipeline, nullptr);
            vkDestroyPipelineLayout(mDevice, u.mPreparePipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, u.mPreparePool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, u.mPrepareLayout, nullptr);
            u.mPreparePipeline = VK_NULL_HANDLE;
            u.mPreparePipelineLayout = VK_NULL_HANDLE;
            u.mPreparePool = VK_NULL_HANDLE;
            u.mPrepareLayout = VK_NULL_HANDLE;
            u.mScratch.clear();
            u.mInterfaceReady = false;
            // The process-global FFX cache must not outlive mPipelineCache.
            ffxSetPipelineCacheVKOMW(VK_NULL_HANDLE);
        }

        bool VulkanBackend::ensureUpscaler(VkExtent2D render, VkExtent2D display, bool frameGeneration)
        {
            auto& u = mUpscaler;
            if (!mInfo.mUpscaling || !mSwapchainBlit || u.mFailed)
                return false;
            frameGeneration = frameGeneration && mInfo.mFrameGeneration;
            if (u.mContext && u.mRender.width == render.width && u.mRender.height == render.height
                && u.mDisplay.width == display.width && u.mDisplay.height == display.height
                && static_cast<bool>(u.mInterpolation) == frameGeneration)
                return true;
            try
            {
                // Only on settings or window-size changes: contexts own GPU memory
                // still referenced by in-flight frames.
                check(vkDeviceWaitIdle(mDevice), "Wait before recreating the upscaler");
                releaseUpscalerContexts();
                if (!u.mInterfaceReady)
                {
                    FfxVkEnabledFeaturesOMW features{};
                    features.shaderFloat16AndInt16 = mFsrHalfPrecision;
                    ffxSetEnabledFeaturesVKOMW(&features);
                    // FFX pipelines persist with ours (extern/fidelityfx PATCHES.md #13).
                    ffxSetPipelineCacheVKOMW(mPipelineCache);
                    const std::size_t maxContexts = FFX_FSR3UPSCALER_CONTEXT_COUNT + FFX_OPTICALFLOW_CONTEXT_COUNT
                        + FFX_FRAMEINTERPOLATION_CONTEXT_COUNT + 1;
                    const auto size = ffxGetScratchMemorySizeVK(mPhysicalDevice, maxContexts);
                    u.mScratch.assign(size, std::byte{ 0 });
                    u.mDeviceContext = { mDevice, mPhysicalDevice, vkGetDeviceProcAddr };
                    checkFfx(ffxGetInterfaceVK(&u.mInterface, ffxGetDeviceVK(&u.mDeviceContext), u.mScratch.data(),
                                 size, maxContexts),
                        "backend interface");
                    u.mInterfaceReady = true;
                    checkFfx(u.mInterface.fpCreateBackendContext(
                                 &u.mInterface, FFX_EFFECT_SHAREDRESOURCES, nullptr, &u.mSharedId),
                        "shared resource context");
                    u.mShared = true;

                    // Depth copy + camera motion vector compute pipeline.
                    std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
                    for (std::uint32_t i = 0; i < bindings.size(); ++i)
                    {
                        bindings[i].binding = i;
                        bindings[i].descriptorType
                            = i == 0 || i == 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                        bindings[i].descriptorCount = 1;
                        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                    }
                    auto layoutInfo
                        = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                    layoutInfo.bindingCount = bindings.size();
                    layoutInfo.pBindings = bindings.data();
                    check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &u.mPrepareLayout),
                        "Create upscale preparation layout");
                    const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 160 };
                    auto pipelineLayout
                        = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                    pipelineLayout.setLayoutCount = 1;
                    pipelineLayout.pSetLayouts = &u.mPrepareLayout;
                    pipelineLayout.pushConstantRangeCount = 1;
                    pipelineLayout.pPushConstantRanges = &push;
                    check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &u.mPreparePipelineLayout),
                        "Create upscale preparation pipeline layout");
                    const auto words = readShader(mOptions.mShaderPath / "fsrprepare.comp.spv");
                    auto moduleInfo
                        = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                    moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                    moduleInfo.pCode = words.data();
                    VkShaderModule module = VK_NULL_HANDLE;
                    check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module),
                        "Create upscale preparation shader");
                    auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                    compute.stage
                        = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    compute.stage.module = module;
                    compute.stage.pName = "main";
                    compute.layout = u.mPreparePipelineLayout;
                    const auto created = vkCreateComputePipelines(
                        mDevice, mPipelineCache, 1, &compute, nullptr, &u.mPreparePipeline);
                    vkDestroyShaderModule(mDevice, module, nullptr);
                    check(created, "Create upscale preparation pipeline");
                    const std::array sizes{ VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                2 * FramesInFlight },
                        VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * FramesInFlight } };
                    auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                    pool.maxSets = FramesInFlight;
                    pool.poolSizeCount = sizes.size();
                    pool.pPoolSizes = sizes.data();
                    check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &u.mPreparePool),
                        "Create upscale preparation pool");
                    std::array<VkDescriptorSetLayout, FramesInFlight> layouts;
                    layouts.fill(u.mPrepareLayout);
                    auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                    allocate.descriptorPool = u.mPreparePool;
                    allocate.descriptorSetCount = FramesInFlight;
                    allocate.pSetLayouts = layouts.data();
                    check(vkAllocateDescriptorSets(mDevice, &allocate, u.mPrepareSets.data()),
                        "Allocate upscale preparation sets");
                    Render::SamplerState nearest;
                    nearest.mWrapS = nearest.mWrapT = Render::TextureWrap::Clamp;
                    nearest.mMinFilter = nearest.mMagFilter = Render::TextureFilter::Nearest;
                    nearest.mUseMipmaps = false;
                    u.mDepthSampler = sampler(nearest);
                }

                FfxFsr3UpscalerContextDescription description{};
                // Native reverse-Z with a finite far plane; LDR display-referred input.
                description.flags = FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
                description.maxRenderSize = { render.width, render.height };
                description.maxUpscaleSize = { display.width, display.height };
                description.backendInterface = u.mInterface;
                u.mContext = std::make_unique<FfxFsr3UpscalerContext>();
                checkFfx(responsive([&] { return ffxFsr3UpscalerContextCreate(u.mContext.get(), &description); }),
                    "upscaler context");
                FfxFsr3UpscalerSharedResourceDescriptions shared{};
                checkFfx(ffxFsr3UpscalerGetSharedResourceDescriptions(u.mContext.get(), &shared),
                    "shared resource descriptions");
                for (const auto* resource :
                    { &shared.dilatedDepth, &shared.dilatedMotionVectors, &shared.reconstructedPrevNearestDepth })
                    checkFfx(u.mInterface.fpCreateResource(
                                 &u.mInterface, resource, u.mSharedId, &u.mSharedResources[u.mSharedCount++]),
                        "shared resource");

                const auto image = [&](VkExtent2D size, VkFormat format, VkImageUsageFlags usage) {
                    auto result = createImage(size.width, size.height, format, usage, VK_IMAGE_ASPECT_COLOR_BIT);
                    result->mSampler = u.mDepthSampler;
                    return result;
                };
                u.mInput = image(render, UpscaleColorFormat, ColorUsage);
                u.mDepth = image(render, VK_FORMAT_R32_SFLOAT, DataUsage);
                u.mMotion = image(render, VK_FORMAT_R16G16_SFLOAT, DataUsage);
                u.mReactive = image(render, VK_FORMAT_R8_UNORM, DataUsage);
                u.mOutput = image(display, UpscaleColorFormat, ColorUsage);

                if (frameGeneration)
                {
                    FfxOpticalflowContextDescription flow{};
                    flow.backendInterface = u.mInterface;
                    flow.resolution = { display.width, display.height };
                    u.mOpticalFlow = std::make_unique<FfxOpticalflowContext>();
                    checkFfx(responsive([&] { return ffxOpticalflowContextCreate(u.mOpticalFlow.get(), &flow); }),
                        "optical flow context");
                    FfxOpticalflowSharedResourceDescriptions flowShared{};
                    checkFfx(ffxOpticalflowGetSharedResourceDescriptions(u.mOpticalFlow.get(), &flowShared),
                        "optical flow resources");
                    for (const auto* resource : { &flowShared.opticalFlowVector, &flowShared.opticalFlowSCD })
                        checkFfx(u.mInterface.fpCreateResource(
                                     &u.mInterface, resource, u.mSharedId, &u.mSharedResources[u.mSharedCount++]),
                            "optical flow resource");
                    FfxFrameInterpolationContextDescription interpolation{};
                    interpolation.flags = FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
                    interpolation.maxRenderSize = { render.width, render.height };
                    interpolation.displaySize = { display.width, display.height };
                    interpolation.backBufferFormat = ffxGetSurfaceFormatVK(UpscaleColorFormat);
                    interpolation.previousInterpolationSourceFormat = interpolation.backBufferFormat;
                    interpolation.backendInterface = u.mInterface;
                    u.mInterpolation = std::make_unique<FfxFrameInterpolationContext>();
                    checkFfx(responsive([&] {
                        return ffxFrameInterpolationContextCreate(u.mInterpolation.get(), &interpolation);
                    }),
                        "frame interpolation context");
                    u.mWithInterface = image(display, UpscaleColorFormat, ColorUsage);
                    u.mInterpolated = image(display, UpscaleColorFormat, ColorUsage);
                }
                u.mRender = render;
                u.mDisplay = display;
                u.mHasHistory = false;
                u.mFrameId = 0;
                std::fprintf(stderr, "Vulkan FSR 3.1 active: %ux%u -> %ux%u, frame generation %s\n", render.width,
                    render.height, display.width, display.height, u.mInterpolation ? "on" : "off");
                return true;
            }
            catch (const std::exception& error)
            {
                // Keep rendering at native resolution rather than failing the frame.
                std::fprintf(stderr, "Vulkan FSR disabled: %s\n", error.what());
                releaseUpscalerContexts();
                u.mFailed = true;
                // The frame driver reads this and renders at native resolution.
                mInfo.mUpscaling = mInfo.mFrameGeneration = false;
                return false;
            }
        }

        void VulkanBackend::recordUpscale(Frame& frame, std::uint32_t imageIndex, const Render::UpscaleFrame& upscale,
            const Image& depth, bool windowDepth, bool depthReadable, const std::array<float, 4>& depthProjection)
        {
            auto& u = mUpscaler;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "FSR 3.1 upscale");
            const auto rw = u.mRender.width, rh = u.mRender.height;
            const auto dw = u.mDisplay.width, dh = u.mDisplay.height;
            constexpr auto tests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;

            // 1. Scene depth readable by the preparation pass.
            transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                windowDepth && !depthReadable ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                              : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, tests | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, compute);

            const auto smoke = upscale.mSmoke ? mTextures.get(upscale.mSmoke) : nullptr;
            if (smoke)
                transition(commands, smoke->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, compute);

            // 2. Top-down render-size depth and camera motion vectors.
            for (const auto& image : { u.mDepth, u.mMotion, u.mReactive })
                transition(commands, image->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
            const auto set = u.mPrepareSets[mFrameIndex];
            const std::array images{ VkDescriptorImageInfo{ u.mDepthSampler, depth.mView,
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                VkDescriptorImageInfo{ VK_NULL_HANDLE, u.mDepth->mView, VK_IMAGE_LAYOUT_GENERAL },
                VkDescriptorImageInfo{ VK_NULL_HANDLE, u.mMotion->mView, VK_IMAGE_LAYOUT_GENERAL },
                // Without smoke nothing is read from it (mSize).
                VkDescriptorImageInfo{ smoke ? smoke->mSampler : u.mDepthSampler, smoke ? smoke->mView : depth.mView,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                VkDescriptorImageInfo{ VK_NULL_HANDLE, u.mReactive->mView, VK_IMAGE_LAYOUT_GENERAL } };
            std::array<VkWriteDescriptorSet, 5> writes{};
            for (std::uint32_t i = 0; i < writes.size(); ++i)
            {
                writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType
                    = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[i].pImageInfo = &images[i];
            }
            writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            struct Parameters
            {
                std::array<float, 16> mClipToPrevious;
                std::array<float, 4> mDepthProjection;
                std::array<std::int32_t, 4> mSource;
                std::array<float, 4> mSize;
                std::array<float, 4> mFigure;
                std::array<float, 4> mFigureUp;
                std::array<float, 4> mFigureMotion;
            } parameters{ upscale.mClipToPrevious, depthProjection,
                { 0, windowDepth ? static_cast<std::int32_t>(mExtent.height - rh) : 0, windowDepth ? 0 : 1, 0 },
                { static_cast<float>(rw), static_cast<float>(rh), upscale.mCameraLockedDistance, smoke ? 1.f : 0.f },
                { upscale.mFigure[0], upscale.mFigure[1], upscale.mFigure[2], upscale.mHasFigure ? 1.f : 0.f },
                { upscale.mFigureUp[0], upscale.mFigureUp[1], upscale.mFigureUp[2], upscale.mViewExtent[0] },
                { upscale.mFigureMotion[0], upscale.mFigureMotion[1], upscale.mViewExtent[1],
                    upscale.mFigureMotion[3] } };
            static_assert(sizeof(Parameters) == 160);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, u.mPreparePipeline);
            vkCmdBindDescriptorSets(
                commands, VK_PIPELINE_BIND_POINT_COMPUTE, u.mPreparePipelineLayout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(commands, u.mPreparePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters),
                &parameters);
            vkCmdDispatch(commands, (rw + 7) / 8, (rh + 7) / 8, 1);
            for (const auto& image : { u.mDepth, u.mMotion, u.mReactive })
                transition(commands, image->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    compute, compute);
            // FFX reads the copy; interface passes may load the window depth again.
            if (windowDepth && !depthReadable)
                transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, compute,
                    tests);

            // 3. Render-size colour from the bottom-left window region.
            const auto swapchain = mSwapchainImages[imageIndex];
            transition(commands, swapchain, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, transfer);
            transition(commands, u.mInput->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                transfer);
            VkImageBlit region{};
            region.srcSubresource = region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.srcOffsets[0] = { 0, static_cast<std::int32_t>(mExtent.height - rh), 0 };
            region.srcOffsets[1]
                = { static_cast<std::int32_t>(rw), static_cast<std::int32_t>(mExtent.height), 1 };
            region.dstOffsets[1] = { static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), 1 };
            vkCmdBlitImage(commands, swapchain, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.mInput->mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
            transition(commands, u.mInput->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                transfer, compute);
            transition(commands, u.mOutput->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);

            // 4. FSR 3.1 temporal upscale.
            FfxFsr3UpscalerDispatchDescription dispatch{};
            dispatch.commandList = ffxGetCommandListVK(commands);
            dispatch.color = ffxImage(
                *u.mInput, UpscaleColorFormat, ColorUsage, L"OpenMW scene", FFX_RESOURCE_STATE_COMPUTE_READ, false);
            dispatch.depth = ffxImage(
                *u.mDepth, VK_FORMAT_R32_SFLOAT, DataUsage, L"OpenMW depth", FFX_RESOURCE_STATE_COMPUTE_READ, false);
            dispatch.motionVectors = ffxImage(*u.mMotion, VK_FORMAT_R16G16_SFLOAT, DataUsage, L"OpenMW motion",
                FFX_RESOURCE_STATE_COMPUTE_READ, false);
            dispatch.reactive = ffxImage(*u.mReactive, VK_FORMAT_R8_UNORM, DataUsage, L"OpenMW reactive",
                FFX_RESOURCE_STATE_COMPUTE_READ, false);
            dispatch.dilatedDepth = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[0]);
            dispatch.dilatedMotionVectors = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[1]);
            dispatch.reconstructedPrevNearestDepth = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[2]);
            dispatch.output = ffxImage(*u.mOutput, UpscaleColorFormat, ColorUsage, L"OpenMW upscaled",
                FFX_RESOURCE_STATE_UNORDERED_ACCESS, true);
            dispatch.jitterOffset = { upscale.mJitter[0], upscale.mJitter[1] };
            dispatch.motionVectorScale = { static_cast<float>(rw), static_cast<float>(rh) };
            dispatch.renderSize = { rw, rh };
            dispatch.upscaleSize = { dw, dh };
            dispatch.enableSharpening = upscale.mSharpness > 0;
            dispatch.sharpness = std::clamp(upscale.mSharpness, 0.f, 1.f);
            dispatch.frameTimeDelta = std::clamp(upscale.mFrameTimeMs, 0.1f, 1000.f);
            dispatch.preExposure = 1;
            dispatch.reset = upscale.mReset || !u.mHasHistory;
            // Inverted depth: FidelityFX expects the near and far planes swapped.
            dispatch.cameraNear = upscale.mFar;
            dispatch.cameraFar = upscale.mNear;
            dispatch.cameraFovAngleVertical = upscale.mFovY;
            dispatch.viewSpaceToMetersFactor = 0.01428f; // 1 Morrowind unit is about 1.43 cm.
            checkFfx(ffxFsr3UpscalerContextDispatch(u.mContext.get(), &dispatch), "upscale dispatch");
            u.mHasHistory = true;

            // 5. Display-size result into the swapchain image for GUI passes.
            transition(commands, u.mOutput->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, compute,
                transfer);
            transition(commands, swapchain, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                transfer, transfer);
            VkImageBlit full{};
            full.srcSubresource = full.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            full.srcOffsets[1] = { static_cast<std::int32_t>(dw), static_cast<std::int32_t>(dh), 1 };
            full.dstOffsets[1]
                = { static_cast<std::int32_t>(mExtent.width), static_cast<std::int32_t>(mExtent.height), 1 };
            vkCmdBlitImage(commands, u.mOutput->mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swapchain,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &full, VK_FILTER_LINEAR);
            transition(commands, swapchain, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, transfer,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            // The HUD-less upscaled frame feeds frame interpolation later.
            transition(commands, u.mOutput->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT, transfer, compute);
            for (const auto& image : { u.mInput, u.mDepth, u.mMotion, u.mReactive, u.mOutput })
                frame.mResources.push_back(image);
            endTiming(frame, timing);
        }

        bool VulkanBackend::recordInterpolation(Frame& frame, std::uint32_t imageIndex, std::uint32_t interpolatedIndex,
            const Render::UpscaleFrame& upscale)
        {
            auto& u = mUpscaler;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "FSR 3.1 frame generation");
            const auto dw = u.mDisplay.width, dh = u.mDisplay.height;
            constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
            const auto swapchain = mSwapchainImages[imageIndex];
            VkImageBlit full{};
            full.srcSubresource = full.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            full.srcOffsets[1] = { static_cast<std::int32_t>(dw), static_cast<std::int32_t>(dh), 1 };
            full.dstOffsets[1] = full.srcOffsets[1];

            // The real frame with its interface, for FidelityFX's UI handling.
            transition(commands, swapchain, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, transfer);
            transition(commands, u.mWithInterface->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                transfer);
            vkCmdBlitImage(commands, swapchain, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.mWithInterface->mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &full, VK_FILTER_NEAREST);
            transition(commands, swapchain, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, transfer,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            transition(commands, u.mWithInterface->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, transfer, compute);

            const bool reset = upscale.mReset || u.mFrameId == 0 || u.mLastInterpolated + 1 != mSubmission;
            u.mLastInterpolated = mSubmission;
            FfxOpticalflowDispatchDescription flow{};
            flow.commandList = ffxGetCommandListVK(commands);
            flow.color = ffxImage(*u.mOutput, UpscaleColorFormat, ColorUsage, L"OpenMW HUD-less",
                FFX_RESOURCE_STATE_COMPUTE_READ, false);
            flow.opticalFlowVector = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[3]);
            flow.opticalFlowSCD = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[4]);
            flow.reset = reset;
            flow.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            flow.minMaxLuminance = { 0.f, 1.f };
            checkFfx(ffxOpticalflowContextDispatch(u.mOpticalFlow.get(), &flow), "optical flow");

            transition(commands, u.mInterpolated->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
            FfxFrameInterpolationDispatchDescription interpolation{};
            interpolation.commandList = flow.commandList;
            interpolation.displaySize = { dw, dh };
            interpolation.renderSize = { u.mRender.width, u.mRender.height };
            interpolation.currentBackBuffer = ffxImage(*u.mWithInterface, UpscaleColorFormat, ColorUsage,
                L"OpenMW frame", FFX_RESOURCE_STATE_COMPUTE_READ, false);
            interpolation.currentBackBuffer_HUDLess = flow.color;
            interpolation.output = ffxImage(*u.mInterpolated, UpscaleColorFormat, ColorUsage, L"OpenMW interpolated",
                FFX_RESOURCE_STATE_UNORDERED_ACCESS, true);
            interpolation.interpolationRect = { 0, 0, static_cast<int>(dw), static_cast<int>(dh) };
            interpolation.opticalFlowVector = flow.opticalFlowVector;
            interpolation.opticalFlowSceneChangeDetection = flow.opticalFlowSCD;
            interpolation.opticalFlowScale = { 1.f / dw, 1.f / dh };
            interpolation.opticalFlowBlockSize = 8;
            interpolation.cameraNear = upscale.mFar;
            interpolation.cameraFar = upscale.mNear;
            interpolation.cameraFovAngleVertical = upscale.mFovY;
            interpolation.viewSpaceToMetersFactor = 0.01428f;
            interpolation.frameTimeDelta = std::clamp(upscale.mFrameTimeMs, 0.1f, 1000.f);
            interpolation.reset = reset;
            interpolation.backBufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            interpolation.minMaxLuminance[0] = 0.f;
            interpolation.minMaxLuminance[1] = 1.f;
            interpolation.dilatedDepth = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[0]);
            interpolation.dilatedMotionVectors = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[1]);
            interpolation.reconstructedPrevDepth = u.mInterface.fpGetResource(&u.mInterface, u.mSharedResources[2]);
            interpolation.frameID = ++u.mFrameId;
            checkFfx(ffxFrameInterpolationDispatch(u.mInterpolation.get(), &interpolation), "frame interpolation");

            // The first frame after a reset has no predecessor: show it twice.
            const auto& shown = reset ? u.mWithInterface : u.mInterpolated;
            transition(commands, u.mInterpolated->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, compute,
                transfer);
            if (reset)
                transition(commands, u.mWithInterface->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, compute, transfer);
            const auto target = mSwapchainImages[interpolatedIndex];
            transition(commands, target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, transfer);
            full.dstOffsets[1]
                = { static_cast<std::int32_t>(mExtent.width), static_cast<std::int32_t>(mExtent.height), 1 };
            vkCmdBlitImage(commands, shown->mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &full, VK_FILTER_LINEAR);
            transition(commands, target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0, transfer,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            frame.mResources.push_back(u.mWithInterface);
            frame.mResources.push_back(u.mInterpolated);
            endTiming(frame, timing);
            return true;
        }
#endif

        bool VulkanBackend::ensureOcclusionPipeline()
        {
            auto& o = mOcclusion;
            if (o.mPipeline)
                return true;
            if (o.mFailed)
                return false;
            try
            {
                std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
                for (std::uint32_t i = 0; i < bindings.size(); ++i)
                {
                    bindings[i].binding = i;
                    bindings[i].descriptorType
                        = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    bindings[i].descriptorCount = 1;
                    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                auto layoutInfo
                    = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                layoutInfo.bindingCount = bindings.size();
                layoutInfo.pBindings = bindings.data();
                check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &o.mLayout),
                    "Create occlusion layout");
                const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
                auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                pipelineLayout.setLayoutCount = 1;
                pipelineLayout.pSetLayouts = &o.mLayout;
                pipelineLayout.pushConstantRangeCount = 1;
                pipelineLayout.pPushConstantRanges = &push;
                check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &o.mPipelineLayout),
                    "Create occlusion pipeline layout");
                const auto words = readShader(mOptions.mShaderPath / "occlusiondepth.comp.spv");
                auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                moduleInfo.pCode = words.data();
                VkShaderModule module = VK_NULL_HANDLE;
                check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create occlusion shader");
                auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                compute.stage
                    = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                compute.stage.module = module;
                compute.stage.pName = "main";
                compute.layout = o.mPipelineLayout;
                const auto created
                    = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &o.mPipeline);
                vkDestroyShaderModule(mDevice, module, nullptr);
                check(created, "Create occlusion pipeline");
                const std::array sizes{
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, FramesInFlight },
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, FramesInFlight },
                };
                auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                pool.maxSets = FramesInFlight;
                pool.poolSizeCount = sizes.size();
                pool.pPoolSizes = sizes.data();
                check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &o.mPool), "Create occlusion descriptor pool");
                std::array<VkDescriptorSetLayout, FramesInFlight> layouts;
                layouts.fill(o.mLayout);
                auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                allocate.descriptorPool = o.mPool;
                allocate.descriptorSetCount = FramesInFlight;
                allocate.pSetLayouts = layouts.data();
                check(vkAllocateDescriptorSets(mDevice, &allocate, o.mSets.data()), "Allocate occlusion sets");
                Render::SamplerState nearest;
                nearest.mWrapS = nearest.mWrapT = Render::TextureWrap::Clamp;
                nearest.mMinFilter = nearest.mMagFilter = Render::TextureFilter::Nearest;
                nearest.mUseMipmaps = false;
                o.mSampler = sampler(nearest);
                return true;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Vulkan GPU occlusion disabled: %s\n", error.what());
                destroyOcclusionPipeline();
                o.mFailed = true;
                return false;
            }
        }

        void VulkanBackend::destroyOcclusionPipeline() noexcept
        {
            auto& o = mOcclusion;
            vkDestroyPipeline(mDevice, o.mPipeline, nullptr);
            vkDestroyPipelineLayout(mDevice, o.mPipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, o.mPool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, o.mLayout, nullptr);
            o.mPipeline = VK_NULL_HANDLE;
            o.mPipelineLayout = VK_NULL_HANDLE;
            o.mPool = VK_NULL_HANDLE;
            o.mLayout = VK_NULL_HANDLE;
        }

        bool VulkanBackend::ensureAmbientOcclusion(std::uint32_t width, std::uint32_t height)
        {
            auto& a = mAo;
            if (a.mFailed)
                return false;
            try
            {
                if (!a.mTrace)
                {
                    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
                    for (std::uint32_t i = 0; i < bindings.size(); ++i)
                    {
                        bindings[i].binding = i;
                        bindings[i].descriptorType
                            = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                        bindings[i].descriptorCount = 1;
                        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                    }
                    auto layoutInfo
                        = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                    layoutInfo.bindingCount = bindings.size();
                    layoutInfo.pBindings = bindings.data();
                    check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &a.mLayout),
                        "Create ambient occlusion layout");
                    const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 112 };
                    auto pipelineLayout
                        = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                    pipelineLayout.setLayoutCount = 1;
                    pipelineLayout.pSetLayouts = &a.mLayout;
                    pipelineLayout.pushConstantRangeCount = 1;
                    pipelineLayout.pPushConstantRanges = &push;
                    check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &a.mPipelineLayout),
                        "Create ambient occlusion pipeline layout");
                    const auto create = [&](const char* file, VkPipeline& pipeline) {
                        const auto words = readShader(mOptions.mShaderPath / file);
                        auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                        moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                        moduleInfo.pCode = words.data();
                        VkShaderModule module = VK_NULL_HANDLE;
                        check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module),
                            "Create ambient occlusion shader");
                        auto compute
                            = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                        compute.stage = vkInfo<VkPipelineShaderStageCreateInfo>(
                            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                        compute.stage.module = module;
                        compute.stage.pName = "main";
                        compute.layout = a.mPipelineLayout;
                        const auto created
                            = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &pipeline);
                        vkDestroyShaderModule(mDevice, module, nullptr);
                        check(created, "Create ambient occlusion pipeline");
                    };
                    create("ambientocclusion.comp.spv", a.mTrace);
                    create("ambientocclusionfilter.comp.spv", a.mFilter);
                    const std::array sizes{
                        VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * FramesInFlight },
                        VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * FramesInFlight },
                    };
                    auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                    pool.maxSets = 2 * FramesInFlight;
                    pool.poolSizeCount = sizes.size();
                    pool.pPoolSizes = sizes.data();
                    check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &a.mPool),
                        "Create ambient occlusion descriptor pool");
                    std::array<VkDescriptorSetLayout, 2 * FramesInFlight> layouts;
                    layouts.fill(a.mLayout);
                    auto allocate
                        = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                    allocate.descriptorPool = a.mPool;
                    allocate.descriptorSetCount = layouts.size();
                    allocate.pSetLayouts = layouts.data();
                    check(vkAllocateDescriptorSets(mDevice, &allocate, a.mSets.data()),
                        "Allocate ambient occlusion sets");
                    Render::SamplerState nearest;
                    nearest.mWrapS = nearest.mWrapT = Render::TextureWrap::Clamp;
                    nearest.mMinFilter = nearest.mMagFilter = Render::TextureFilter::Nearest;
                    nearest.mUseMipmaps = false;
                    a.mNearest = sampler(nearest);
                }
                if (!a.mResult || a.mResult->mWidth != width || a.mResult->mHeight != height)
                {
                    // RGBA16F: a storage format every implementation supports.
                    const auto create = [&] {
                        auto image = createImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                        image->mSampler = a.mNearest;
                        return image;
                    };
                    a.mRaw = create();
                    a.mResult = create();
                    a.mRawWritten = a.mResultWritten = a.mSampled = false;
                }
                return true;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Vulkan native ambient occlusion disabled: %s\n", error.what());
                destroyAmbientOcclusion();
                a.mFailed = true;
                return false;
            }
        }

        void VulkanBackend::destroyAmbientOcclusion() noexcept
        {
            auto& a = mAo;
            vkDestroyPipeline(mDevice, a.mTrace, nullptr);
            vkDestroyPipeline(mDevice, a.mFilter, nullptr);
            vkDestroyPipelineLayout(mDevice, a.mPipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, a.mPool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, a.mLayout, nullptr);
            a.mTrace = a.mFilter = VK_NULL_HANDLE;
            a.mPipelineLayout = VK_NULL_HANDLE;
            a.mPool = VK_NULL_HANDLE;
            a.mLayout = VK_NULL_HANDLE;
            a.mRaw.reset();
            a.mResult.reset();
            a.mSampled = false;
        }

        bool VulkanBackend::ensureDistantLand()
        {
            auto& k = mDistantLand;
            if (k.mFailed)
                return false;
            if (k.mPipeline)
                return true;
            try
            {
                std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
                for (std::uint32_t i = 0; i < bindings.size(); ++i)
                    bindings[i] = { i,
                        i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
                auto layoutInfo
                    = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                layoutInfo.bindingCount = bindings.size();
                layoutInfo.pBindings = bindings.data();
                check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &k.mLayout),
                    "Create distant land layout");
                const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
                auto pipelineLayout
                    = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                pipelineLayout.setLayoutCount = 1;
                pipelineLayout.pSetLayouts = &k.mLayout;
                pipelineLayout.pushConstantRangeCount = 1;
                pipelineLayout.pPushConstantRanges = &push;
                check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &k.mPipelineLayout),
                    "Create distant land pipeline layout");
                const std::array sizes{
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, FramesInFlight },
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, FramesInFlight },
                };
                auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                pool.maxSets = FramesInFlight;
                pool.poolSizeCount = sizes.size();
                pool.pPoolSizes = sizes.data();
                check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &k.mPool), "Create distant land descriptor pool");
                std::array<VkDescriptorSetLayout, FramesInFlight> layouts;
                layouts.fill(k.mLayout);
                auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                allocate.descriptorPool = k.mPool;
                allocate.descriptorSetCount = layouts.size();
                allocate.pSetLayouts = layouts.data();
                check(vkAllocateDescriptorSets(mDevice, &allocate, k.mSets.data()), "Allocate distant land sets");
                Render::SamplerState clamp;
                clamp.mWrapS = clamp.mWrapT = Render::TextureWrap::Clamp;
                clamp.mMinFilter = clamp.mMagFilter = Render::TextureFilter::Linear;
                clamp.mUseMipmaps = false;
                for (auto& image : k.mImages)
                {
                    image = createImage(DistantLandState::Size, DistantLandState::Size, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                    image->mSampler = sampler(clamp);
                }
                const auto words = readShader(mOptions.mShaderPath / "distantland.comp.spv");
                auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                moduleInfo.pCode = words.data();
                VkShaderModule module = VK_NULL_HANDLE;
                check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create distant land shader");
                auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                compute.stage
                    = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                compute.stage.module = module;
                compute.stage.pName = "main";
                compute.layout = k.mPipelineLayout;
                // Last: a non-null pipeline marks the state complete.
                const auto created
                    = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &k.mPipeline);
                vkDestroyShaderModule(mDevice, module, nullptr);
                check(created, "Create distant land pipeline");
                return true;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Vulkan distant land shade disabled: %s\n", error.what());
                destroyDistantLand();
                k.mFailed = true;
                return false;
            }
        }

        void VulkanBackend::destroyDistantLand() noexcept
        {
            auto& k = mDistantLand;
            vkDestroyPipeline(mDevice, k.mPipeline, nullptr);
            vkDestroyPipelineLayout(mDevice, k.mPipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, k.mPool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, k.mLayout, nullptr);
            k = {};
        }

        void VulkanBackend::planDistantLand()
        {
            auto& k = mDistantLand;
            const auto& land = *k.mFrame;
            auto next = k.mNow;
            k.mRows = 0;
            constexpr double fade = 1.0;
            if (next.mFading && (land.mSeconds < next.mFadeStart || land.mSeconds - next.mFadeStart >= fade))
            {
                next.mFront ^= 1;
                next.mFading = false;
            }
            if (!next.mFading)
            {
                const unsigned back = next.mFront ^ 1;
                // Drawn again meanwhile: what is done so far no longer fits.
                if (next.mWorking && next.mMaps[back].mSerial != land.mSerial)
                    next.mWorking = false;
                const auto& front = next.mMaps[next.mFront];
                const auto angle = [&](const std::array<float, 3>& sun) {
                    return std::hypot(sun[0] - land.mSun[0], sun[1] - land.mSun[1], sun[2] - land.mSun[2]);
                };
                const auto moved = next.mValid ? angle(front.mSun) : 2.f;
                // At once after a load, a teleport or a jump in time.
                const bool jump = moved > 0.06f
                    || std::hypot(front.mCentre[0] - land.mCentre[0], front.mCentre[1] - land.mCentre[1])
                        > land.mExtent / 4;
                if (!next.mWorking)
                {
                    // Low light moves shadows farther.
                    const float patience = std::clamp(0.03f * std::abs(land.mSun[2]), 0.002f, 0.006f);
                    if (jump || front.mSerial != land.mSerial || moved > patience)
                    {
                        next.mWorking = true;
                        next.mRow = 0;
                        next.mMaps[back] = { land.mCentre, land.mExtent, land.mSun, land.mSerial };
                    }
                }
                if (next.mWorking)
                {
                    if (jump && angle(next.mMaps[back].mSun) > 0.06f)
                    {
                        next.mRow = 0;
                        next.mMaps[back].mSun = land.mSun;
                    }
                    constexpr std::uint32_t slice = 64;
                    k.mTarget = back;
                    k.mFirstRow = next.mRow;
                    k.mRows = jump ? DistantLandState::Size - next.mRow
                                   : std::min(slice, DistantLandState::Size - next.mRow);
                    next.mRow += k.mRows;
                    if (next.mRow >= DistantLandState::Size)
                    {
                        next.mWorking = false;
                        if (jump)
                            next.mFront = back;
                        else
                        {
                            next.mFading = true;
                            next.mFadeStart = land.mSeconds;
                        }
                        next.mValid = true;
                    }
                }
            }
            const float blend
                = next.mFading ? static_cast<float>(std::clamp((land.mSeconds - next.mFadeStart) / fade, 0.0, 1.0)) : 0.f;
            k.mWeights = {};
            if (next.mValid)
            {
                k.mWeights[next.mFront] = 1 - blend;
                k.mWeights[next.mFront ^ 1] = blend;
            }
            k.mNext = next;
        }

        void VulkanBackend::recordDistantLand(Frame& frame)
        {
            auto& k = mDistantLand;
            const auto& land = *k.mFrame;
            for (auto& image : k.mImages)
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
            k.mNow = k.mNext;
            if (!k.mRows)
                return;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "Distant land");
            constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            constexpr VkPipelineStageFlags readers
                = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute;
            const auto& overhead = mTextures.get(land.mOverhead);
            sampleImage(frame, *overhead, compute);
            const auto& image = *k.mImages[k.mTarget];
            bool& written = k.mWritten[k.mTarget];
            transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                written ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                written ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT,
                written ? readers : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
            const auto set = k.mSets[mFrameIndex];
            const VkDescriptorImageInfo output{ VK_NULL_HANDLE, image.mView, VK_IMAGE_LAYOUT_GENERAL };
            const VkDescriptorImageInfo input{ overhead->mSampler, overhead->mView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            std::array<VkWriteDescriptorSet, 2> writes{};
            for (std::uint32_t i = 0; i < writes.size(); ++i)
            {
                writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType
                    = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = i == 0 ? &output : &input;
            }
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            const auto& map = k.mNext.mMaps[k.mTarget];
            const float across = std::max(std::hypot(map.mSun[0], map.mSun[1]), 1e-4f);
            const std::array<float, 8> parameters{ map.mSun[0] / across, map.mSun[1] / across,
                std::clamp(map.mSun[2] / across, 0.04f, 50.f), static_cast<float>(map.mExtent / DistantLandState::Size),
                land.mTop, land.mSpan, static_cast<float>(k.mFirstRow), 0 };
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mPipeline);
            vkCmdBindDescriptorSets(
                commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mPipelineLayout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(
                commands, k.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
            vkCmdDispatch(commands, (DistantLandState::Size + 7) / 8, (k.mRows + 7) / 8, 1);
            transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, compute,
                readers);
            written = true;
            endTiming(frame, timing);
        }

        bool VulkanBackend::ensureRipples()
        {
            auto& k = mRipples;
            if (k.mFailed)
                return false;
            if (k.mPipeline)
                return true;
            try
            {
                std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
                for (std::uint32_t i = 0; i < bindings.size(); ++i)
                {
                    bindings[i].binding = i;
                    bindings[i].descriptorType
                        = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    bindings[i].descriptorCount = 1;
                    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                auto layoutInfo
                    = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                layoutInfo.bindingCount = bindings.size();
                layoutInfo.pBindings = bindings.data();
                check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &k.mLayout), "Create ripple layout");
                const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 128 };
                auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                pipelineLayout.setLayoutCount = 1;
                pipelineLayout.pSetLayouts = &k.mLayout;
                pipelineLayout.pushConstantRangeCount = 1;
                pipelineLayout.pPushConstantRanges = &push;
                check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &k.mPipelineLayout),
                    "Create ripple pipeline layout");
                const std::array sizes{
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 },
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 },
                };
                auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                pool.maxSets = 2;
                pool.poolSizeCount = sizes.size();
                pool.pPoolSizes = sizes.data();
                check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &k.mPool), "Create ripple descriptor pool");
                const std::array layouts{ k.mLayout, k.mLayout };
                auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                allocate.descriptorPool = k.mPool;
                allocate.descriptorSetCount = layouts.size();
                allocate.pSetLayouts = layouts.data();
                check(vkAllocateDescriptorSets(mDevice, &allocate, k.mSets.data()), "Allocate ripple sets");
                Render::SamplerState clamp;
                clamp.mWrapS = clamp.mWrapT = Render::TextureWrap::Clamp;
                clamp.mMinFilter = clamp.mMagFilter = Render::TextureFilter::Linear;
                clamp.mUseMipmaps = false;
                for (auto& image : k.mImages)
                {
                    image = createImage(Render::RippleFrame::Size, Render::RippleFrame::Size,
                        VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT);
                    image->mSampler = sampler(clamp);
                }
                for (std::uint32_t set = 0; set < 2; ++set)
                {
                    const auto& from = *k.mImages[set];
                    const VkDescriptorImageInfo output{ VK_NULL_HANDLE, k.mImages[set ^ 1]->mView,
                        VK_IMAGE_LAYOUT_GENERAL };
                    const VkDescriptorImageInfo input{ from.mSampler, from.mView,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    std::array<VkWriteDescriptorSet, 2> writes{};
                    for (std::uint32_t i = 0; i < writes.size(); ++i)
                    {
                        writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                        writes[i].dstSet = k.mSets[set];
                        writes[i].dstBinding = i;
                        writes[i].descriptorCount = 1;
                        writes[i].descriptorType = bindings[i].descriptorType;
                        writes[i].pImageInfo = i == 0 ? &output : &input;
                    }
                    vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                }
                const auto words = readShader(mOptions.mShaderPath / "ripples.comp.spv");
                auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                moduleInfo.pCode = words.data();
                VkShaderModule module = VK_NULL_HANDLE;
                check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create ripple shader");
                auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                compute.stage
                    = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                compute.stage.module = module;
                compute.stage.pName = "main";
                compute.layout = k.mPipelineLayout;
                // Last: a non-null pipeline marks the state complete.
                const auto created
                    = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &k.mPipeline);
                vkDestroyShaderModule(mDevice, module, nullptr);
                check(created, "Create ripple pipeline");
                return true;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Vulkan water ripples disabled: %s\n", error.what());
                destroyRipples();
                k.mFailed = true;
                return false;
            }
        }

        void VulkanBackend::destroyRipples() noexcept
        {
            auto& k = mRipples;
            vkDestroyPipeline(mDevice, k.mPipeline, nullptr);
            vkDestroyPipelineLayout(mDevice, k.mPipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, k.mPool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, k.mLayout, nullptr);
            k = {};
        }

        void VulkanBackend::planRipples()
        {
            // Below 15 frames a second the waves slow down.
            constexpr std::uint64_t most = 4;
            auto& k = mRipples;
            const auto& ripples = *k.mFrame;
            auto next = k.mNow;
            std::array<std::int64_t, 2> shift{};
            for (int i = 0; i < 2; ++i)
                shift[i] = ripples.mCentre[i] - next.mCentre[i];
            k.mStill = !next.mValid || next.mSerial != ripples.mSerial || next.mSteps > ripples.mSteps
                || std::max(std::abs(shift[0]), std::abs(shift[1])) >= std::int64_t(Render::RippleFrame::Size);
            k.mCount = static_cast<unsigned>(k.mStill ? 1 : std::min(ripples.mSteps - next.mSteps, most));
            k.mShift = k.mStill ? std::array<std::int32_t, 2>{}
                                : std::array{ static_cast<std::int32_t>(shift[0]), static_cast<std::int32_t>(shift[1]) };
            if (k.mCount > 0)
                next = { true, ripples.mSerial, ripples.mSteps, ripples.mCentre, next.mFront ^ (k.mCount & 1) };
            k.mNext = next;
        }

        void VulkanBackend::recordRipples(Frame& frame)
        {
            auto& k = mRipples;
            const auto& ripples = *k.mFrame;
            for (auto& image : k.mImages)
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
            unsigned from = k.mNow.mFront;
            k.mNow = k.mNext;
            if (!k.mCount)
                return;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "Water ripples");
            constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            constexpr VkPipelineStageFlags readers = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute;
            if (!k.mWritten)
                for (const auto& image : k.mImages)
                    transition(commands, image->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, compute);
            k.mWritten = true;
            struct Parameters
            {
                std::array<std::int32_t, 2> mShift;
                std::int32_t mCount;
                float mRadius;
                std::array<std::int32_t, 4> mStill;
                std::array<std::array<float, 2>, 12> mSources;
            } parameters{ k.mShift, static_cast<std::int32_t>(ripples.mSourceCount), 1, { k.mStill ? 1 : 0, 0, 0, 0 },
                ripples.mSources };
            static_assert(sizeof(Parameters) == 128);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mPipeline);
            for (unsigned step = 0; step < k.mCount; ++step)
            {
                const auto& image = *k.mImages[from ^ 1];
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, readers, compute);
                // The size of the source trembles, as in lib/water/ripples.glsl.
                const float seconds = ripples.mSeconds - static_cast<float>(k.mCount - 1 - step) / 60.f;
                parameters.mRadius = ripples.mRadius
                    * (1 + 0.055f * std::sin(16 * seconds) + 0.065f * std::sin(12.87645f * seconds));
                vkCmdBindDescriptorSets(
                    commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mPipelineLayout, 0, 1, &k.mSets[from], 0, nullptr);
                vkCmdPushConstants(
                    commands, k.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
                vkCmdDispatch(commands, Render::RippleFrame::Size / 8, Render::RippleFrame::Size / 8, 1);
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    compute, readers);
                from ^= 1;
                parameters.mShift = {};
                parameters.mStill = {};
            }
            endTiming(frame, timing);
        }

        bool VulkanBackend::ensurePhysicalSky()
        {
            auto& k = mSky;
            if (k.mFailed)
                return false;
            if (k.mView)
                return true;
            try
            {
                std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
                for (std::uint32_t i = 0; i < bindings.size(); ++i)
                {
                    bindings[i].binding = i;
                    bindings[i].descriptorType
                        = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    bindings[i].descriptorCount = 1;
                    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                auto layoutInfo
                    = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                layoutInfo.bindingCount = bindings.size();
                layoutInfo.pBindings = bindings.data();
                check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &k.mLayout),
                    "Create physical sky layout");
                // skyatmosphere.glsl: irradiance, aerosol, sun.
                const VkPushConstantRange push{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 48 };
                auto pipelineLayout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                pipelineLayout.setLayoutCount = 1;
                pipelineLayout.pSetLayouts = &k.mLayout;
                pipelineLayout.pushConstantRangeCount = 1;
                pipelineLayout.pPushConstantRanges = &push;
                check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &k.mPipelineLayout),
                    "Create physical sky pipeline layout");
                // skyrays.comp: its table, the frame's state, the sky-view
                // table and the three cloud textures.
                std::array<VkDescriptorSetLayoutBinding, 6> rayBindings{};
                for (std::uint32_t i = 0; i < rayBindings.size(); ++i)
                {
                    rayBindings[i].binding = i;
                    rayBindings[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                        : i == 1                           ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                           : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    rayBindings[i].descriptorCount = 1;
                    rayBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                layoutInfo.bindingCount = rayBindings.size();
                layoutInfo.pBindings = rayBindings.data();
                check(vkCreateDescriptorSetLayout(mDevice, &layoutInfo, nullptr, &k.mRaysLayout),
                    "Create sky rays layout");
                pipelineLayout.pSetLayouts = &k.mRaysLayout;
                pipelineLayout.pushConstantRangeCount = 0;
                check(vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &k.mRaysPipelineLayout),
                    "Create sky rays pipeline layout");
                const auto create = [&](const char* file, VkPipeline& pipeline, VkPipelineLayout layout) {
                    const auto words = readShader(mOptions.mShaderPath / file);
                    auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                    moduleInfo.codeSize = words.size() * sizeof(std::uint32_t);
                    moduleInfo.pCode = words.data();
                    VkShaderModule module = VK_NULL_HANDLE;
                    check(vkCreateShaderModule(mDevice, &moduleInfo, nullptr, &module), "Create physical sky shader");
                    auto compute = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
                    compute.stage
                        = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    compute.stage.module = module;
                    compute.stage.pName = "main";
                    compute.layout = layout;
                    const auto created
                        = vkCreateComputePipelines(mDevice, mPipelineCache, 1, &compute, nullptr, &pipeline);
                    vkDestroyShaderModule(mDevice, module, nullptr);
                    check(created, "Create physical sky pipeline");
                };
                create("skytransmittance.comp.spv", k.mTransmittance, k.mPipelineLayout);
                create("skyrays.comp.spv", k.mRays, k.mRaysPipelineLayout);
                const std::array sizes{
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 + 4 * FramesInFlight },
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 + FramesInFlight },
                    VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, FramesInFlight },
                };
                auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                pool.maxSets = 2 + FramesInFlight;
                pool.poolSizeCount = sizes.size();
                pool.pPoolSizes = sizes.data();
                check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &k.mPool), "Create physical sky descriptor pool");
                const std::array layouts{ k.mLayout, k.mLayout };
                auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                allocate.descriptorPool = k.mPool;
                allocate.descriptorSetCount = layouts.size();
                allocate.pSetLayouts = layouts.data();
                check(vkAllocateDescriptorSets(mDevice, &allocate, k.mSets.data()), "Allocate physical sky sets");
                std::array<VkDescriptorSetLayout, FramesInFlight> rayLayouts;
                rayLayouts.fill(k.mRaysLayout);
                allocate.descriptorSetCount = rayLayouts.size();
                allocate.pSetLayouts = rayLayouts.data();
                check(vkAllocateDescriptorSets(mDevice, &allocate, k.mRaysSets.data()), "Allocate sky rays sets");
                Render::SamplerState clamp;
                clamp.mWrapS = clamp.mWrapT = Render::TextureWrap::Clamp;
                clamp.mMinFilter = clamp.mMagFilter = Render::TextureFilter::Linear;
                clamp.mUseMipmaps = false;
                k.mClamp = sampler(clamp);
                Render::SamplerState azimuth = clamp;
                azimuth.mWrapS = Render::TextureWrap::Repeat;
                k.mAzimuthRepeat = sampler(azimuth);
                // RGBA16F: a storage format every implementation supports.
                k.mTransmittanceLut = createImage(256, 64, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                k.mTransmittanceLut->mSampler = k.mClamp;
                k.mViewLut = createImage(256, 256, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                k.mViewLut->mSampler = k.mAzimuthRepeat;
                // SKY_RAY_TABLE in skyrays.glsl, and a row for the zenith.
                k.mRaysTable = createImage(1024, 33, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                k.mRaysTable->mSampler = k.mAzimuthRepeat;
                k.mWritten = false;
                const auto& white = mTextures.get(mWhiteTexture);
                const std::array inputs{
                    VkDescriptorImageInfo{ white->mSampler, white->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                    VkDescriptorImageInfo{
                        k.mClamp, k.mTransmittanceLut->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                };
                const std::array outputs{
                    VkDescriptorImageInfo{ VK_NULL_HANDLE, k.mTransmittanceLut->mView, VK_IMAGE_LAYOUT_GENERAL },
                    VkDescriptorImageInfo{ VK_NULL_HANDLE, k.mViewLut->mView, VK_IMAGE_LAYOUT_GENERAL },
                };
                std::array<VkWriteDescriptorSet, 4> writes{};
                for (std::uint32_t i = 0; i < writes.size(); ++i)
                {
                    writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                    writes[i].dstSet = k.mSets[i / 2];
                    writes[i].dstBinding = i % 2;
                    writes[i].descriptorCount = 1;
                    writes[i].descriptorType
                        = i % 2 == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    writes[i].pImageInfo = i % 2 == 0 ? &inputs[i / 2] : &outputs[i / 2];
                }
                vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                // Last: a non-null mView marks the state complete.
                create("skyview.comp.spv", k.mView, k.mPipelineLayout);
                return true;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Vulkan physical sky disabled: %s\n", error.what());
                destroyPhysicalSky();
                k.mFailed = true;
                return false;
            }
        }

        void VulkanBackend::destroyPhysicalSky() noexcept
        {
            auto& k = mSky;
            vkDestroyPipeline(mDevice, k.mTransmittance, nullptr);
            vkDestroyPipeline(mDevice, k.mView, nullptr);
            vkDestroyPipeline(mDevice, k.mRays, nullptr);
            vkDestroyPipelineLayout(mDevice, k.mPipelineLayout, nullptr);
            vkDestroyPipelineLayout(mDevice, k.mRaysPipelineLayout, nullptr);
            vkDestroyDescriptorPool(mDevice, k.mPool, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, k.mLayout, nullptr);
            vkDestroyDescriptorSetLayout(mDevice, k.mRaysLayout, nullptr);
            k.mTransmittance = k.mView = k.mRays = VK_NULL_HANDLE;
            k.mRaysPipelineLayout = VK_NULL_HANDLE;
            k.mRaysLayout = VK_NULL_HANDLE;
            k.mRaysSets = {};
            k.mRaysTable.reset();
            k.mPipelineLayout = VK_NULL_HANDLE;
            k.mPool = VK_NULL_HANDLE;
            k.mLayout = VK_NULL_HANDLE;
            k.mSets = {};
            k.mTransmittanceLut.reset();
            k.mViewLut.reset();
            k.mFrame.reset();
            k.mWritten = false;
        }

        void VulkanBackend::recordPhysicalSky(Frame& frame)
        {
            auto& k = mSky;
            const auto& sky = *k.mFrame;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "Physical sky");
            constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            for (auto* image : { &k.mTransmittanceLut, &k.mViewLut, &k.mRaysTable })
                if ((*image)->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(*image);
                    (*image)->mLastSubmission = mSubmission;
                }
            const auto writable = [&](const Image& image) {
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                    k.mWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_GENERAL, k.mWritten ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT,
                    k.mWritten ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    compute);
            };
            const auto readable = [&](const Image& image) {
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    compute, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute);
            };
            struct Parameters
            {
                std::array<float, 4> mIrradiance;
                std::array<float, 4> mAerosol;
                std::array<float, 4> mSun;
            } parameters{ sky.mIrradiance, sky.mAerosol, sky.mScatteringSun };
            static_assert(sizeof(Parameters) == 48);
            const auto dispatch = [&](VkPipeline pipeline, VkDescriptorSet set, const Image& target) {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
                vkCmdBindDescriptorSets(
                    commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mPipelineLayout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(
                    commands, k.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
                vkCmdDispatch(commands, (target.mWidth + 7) / 8, (target.mHeight + 7) / 8, 1);
            };
            writable(*k.mTransmittanceLut);
            writable(*k.mViewLut);
            dispatch(k.mTransmittance, k.mSets[0], *k.mTransmittanceLut);
            readable(*k.mTransmittanceLut);
            dispatch(k.mView, k.mSets[1], *k.mViewLut);
            readable(*k.mViewLut);

            const auto set = k.mRaysSets[mFrameIndex];
            const VkDescriptorImageInfo table{ VK_NULL_HANDLE, k.mRaysTable->mView, VK_IMAGE_LAYOUT_GENERAL };
            std::array<VkDescriptorImageInfo, 4> sampled{};
            sampled[0] = { k.mAzimuthRepeat, k.mViewLut->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            for (std::size_t i = 0; i < 3; ++i)
            {
                const auto handle = i == 0 ? sky.mCloudMapA : i == 1 ? sky.mCloudMapB : sky.mCloudSprites;
                const auto& image = mTextures.get(handle ? handle : mWhiteTexture);
                sampleImage(frame, *image, compute | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                sampled[i + 1] = { image->mSampler, image->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            }
            std::array<VkWriteDescriptorSet, 6> writes{};
            for (std::uint32_t i = 0; i < writes.size(); ++i)
            {
                writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                    : i == 1                      ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                  : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                if (i == 1)
                    writes[i].pBufferInfo = &frame.mPointShadowBuffer;
                else
                    writes[i].pImageInfo = i == 0 ? &table : &sampled[i - 2];
            }
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            writable(*k.mRaysTable);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mRays);
            vkCmdBindDescriptorSets(
                commands, VK_PIPELINE_BIND_POINT_COMPUTE, k.mRaysPipelineLayout, 0, 1, &set, 0, nullptr);
            vkCmdDispatch(commands, (k.mRaysTable->mWidth + 7) / 8, 2, 1);
            readable(*k.mRaysTable);
            k.mWritten = true;
            endTiming(frame, timing);
        }

        void VulkanBackend::recordAmbientOcclusion(
            Frame& frame, const Image& depth, const PreparedPass& scene, const VkViewport& viewport)
        {
            // The pass rectangle in depth texels (rows as stored).
            const float top = viewport.height < 0 ? viewport.y + viewport.height : viewport.y;
            const auto x = static_cast<std::int32_t>(std::max(viewport.x, 0.f));
            const auto y = static_cast<std::int32_t>(std::max(top, 0.f));
            const auto width = static_cast<std::int32_t>(
                std::min(viewport.width, static_cast<float>(depth.mWidth) - static_cast<float>(x)));
            const auto height = static_cast<std::int32_t>(
                std::min(std::abs(viewport.height), static_cast<float>(depth.mHeight) - static_cast<float>(y)));
            if (width < 16 || height < 16)
                return;
            const std::uint32_t halfWidth = (depth.mWidth + 1) / 2, halfHeight = (depth.mHeight + 1) / 2;
            if (!ensureAmbientOcclusion(halfWidth, halfHeight))
                return;
            auto& a = mAo;
            const auto commands = frame.mCommands;
            const auto timing = beginTiming(frame, "Ambient occlusion");
            constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, compute);
            const auto writable = [&](const Image& image, bool written) {
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                    written ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_GENERAL, written ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT,
                    written ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    compute);
            };
            const auto readable = [&](const Image& image) {
                transition(commands, image.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    compute, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute);
            };
            const auto bind = [&](VkDescriptorSet set, VkImageView source, const Image& target) {
                const VkDescriptorImageInfo input{ a.mNearest, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                const VkDescriptorImageInfo output{ VK_NULL_HANDLE, target.mView, VK_IMAGE_LAYOUT_GENERAL };
                std::array<VkWriteDescriptorSet, 2> writes{};
                for (std::uint32_t i = 0; i < writes.size(); ++i)
                {
                    writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                    writes[i].dstSet = set;
                    writes[i].dstBinding = i;
                    writes[i].descriptorCount = 1;
                }
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[0].pImageInfo = &input;
                writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[1].pImageInfo = &output;
                vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, a.mPipelineLayout, 0, 1, &set, 0,
                    nullptr);
            };
            const auto& occlusion = *scene.mAmbientOcclusion;
            struct Parameters
            {
                std::array<float, 16> mViewFromClip;
                // Depth texel centre to clip xy: scale, offset.
                std::array<float, 4> mClipFromTexel;
                // The pass rectangle in depth texels: x, y, width, height.
                std::array<std::int32_t, 4> mRegion;
                // World radius, depth texels per world unit at unit distance,
                // the depth of empty sky, unused.
                std::array<float, 4> mSettings;
            } parameters{ occlusion.mViewFromClip,
                { 2 / viewport.width, 2 / viewport.height, -2 * viewport.x / viewport.width - 1,
                    -2 * viewport.y / viewport.height - 1 },
                { x, y, width, height },
                { occlusion.mRadius,
                    0.5f * std::abs(viewport.height) / std::max(std::abs(occlusion.mViewFromClip[5]), 1e-6f),
                    scene.mReversedDepth ? 0.f : 1.f, 0 } };
            static_assert(sizeof(Parameters) == 112);
            // Half-resolution texels covering the rectangle.
            const std::uint32_t groupsX = (static_cast<std::uint32_t>(x + width + 1) / 2 - x / 2 + 7) / 8;
            const std::uint32_t groupsY = (static_cast<std::uint32_t>(y + height + 1) / 2 - y / 2 + 7) / 8;
            writable(*a.mRaw, a.mRawWritten);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, a.mTrace);
            bind(a.mSets[2 * mFrameIndex], depth.mView, *a.mRaw);
            vkCmdPushConstants(
                commands, a.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
            vkCmdDispatch(commands, groupsX, groupsY, 1);
            readable(*a.mRaw);
            a.mRawWritten = true;
            writable(*a.mResult, a.mResultWritten);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, a.mFilter);
            bind(a.mSets[2 * mFrameIndex + 1], a.mRaw->mView, *a.mResult);
            vkCmdPushConstants(
                commands, a.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
            vkCmdDispatch(commands, groupsX, groupsY, 1);
            readable(*a.mResult);
            a.mResultWritten = true;
            for (const auto& image : { a.mRaw, a.mResult })
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
            // The pass resumes with this depth as its attachment.
            transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, compute,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
            endTiming(frame, timing);
        }

        void VulkanBackend::harvestOcclusion(Frame& frame)
        {
            // Called once the frame's fence has signalled: the tiles are final.
            if (!frame.mOcclusionTag || !frame.mOcclusionBuffer)
                return;
            const auto count = std::size_t(frame.mOcclusionWidth) * frame.mOcclusionHeight;
            mOcclusionResult.mWidth = frame.mOcclusionWidth;
            mOcclusionResult.mHeight = frame.mOcclusionHeight;
            mOcclusionResult.mTag = frame.mOcclusionTag;
            mOcclusionResult.mFarthest.resize(count);
            std::memcpy(mOcclusionResult.mFarthest.data(), frame.mOcclusionBuffer->mMemory.mapped(), count * sizeof(float));
            mOcclusionReady = true;
            frame.mOcclusionTag = 0;
        }

        void VulkanBackend::recordOcclusionDepth(Frame& frame, const Image& depth, bool windowDepth, bool depthReadable,
            const PreparedPass& scene, std::uint64_t tag)
        {
            if (!ensureOcclusionPipeline())
                return;
            auto& o = mOcclusion;
            const auto commands = frame.mCommands;
            const VkExtent2D extent = scene.mTarget ? VkExtent2D{ scene.mTarget->mWidth, scene.mTarget->mHeight } : mExtent;
            const auto x = std::min(scene.mViewport[0], extent.width);
            const auto y = std::min(scene.mViewport[1], extent.height);
            const auto width = std::min(scene.mViewport[2] ? scene.mViewport[2] : extent.width, extent.width - x);
            const auto height = std::min(scene.mViewport[3] ? scene.mViewport[3] : extent.height, extent.height - y);
            if (!width || !height)
                return;
            // About 240 tiles across: enough resolution, a tiny readback.
            const std::uint32_t tileSize = std::max(4u, (width + 239) / 240);
            const std::uint32_t tilesX = (width + tileSize - 1) / tileSize;
            const std::uint32_t tilesY = (height + tileSize - 1) / tileSize;
            const VkDeviceSize bytes = VkDeviceSize(tilesX) * tilesY * sizeof(float);
            if (!frame.mOcclusionBuffer || frame.mOcclusionBuffer->mSize < bytes)
                frame.mOcclusionBuffer = createBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryKind::Upload);
            const auto timing = beginTiming(frame, "GPU occlusion depth");
            transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                windowDepth && !depthReadable ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                              : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            const auto set = o.mSets[mFrameIndex];
            const VkDescriptorImageInfo image{ o.mSampler, depth.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            const VkDescriptorBufferInfo buffer{ frame.mOcclusionBuffer->mBuffer, 0, bytes };
            std::array<VkWriteDescriptorSet, 2> writes{};
            for (std::uint32_t i = 0; i < writes.size(); ++i)
            {
                writes[i] = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
            }
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[0].pImageInfo = &image;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[1].pBufferInfo = &buffer;
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            // Depth of the nearest view distance that may occlude (48 units;
            // nearer texels are camera-attached geometry). Clip z and w are
            // affine in view z (see RenderAssets::depthCoefficients).
            const auto& projection = scene.mEnvironment.mDepthProjection;
            constexpr float nearestViewZ = -48;
            const float clipW = projection[2] * nearestViewZ + projection[3];
            const float nearestDepth = std::abs(clipW) > 1e-12f
                ? std::clamp((projection[0] * nearestViewZ + projection[1]) / clipW, 0.f, 1.f)
                : (scene.mReversedDepth ? 1.f : 0.f);
            struct Parameters
            {
                std::array<float, 4> mDepthProjection;
                std::array<std::int32_t, 4> mRegion;
                std::array<std::int32_t, 4> mTiles;
                std::array<std::int32_t, 4> mFlags;
            } parameters{ scene.mEnvironment.mDepthProjection,
                // Window rows run top-down: the region's top row in the image.
                { static_cast<std::int32_t>(x),
                    static_cast<std::int32_t>(windowDepth ? extent.height - y - height : y),
                    static_cast<std::int32_t>(width), static_cast<std::int32_t>(height) },
                { static_cast<std::int32_t>(tileSize), static_cast<std::int32_t>(tileSize),
                    static_cast<std::int32_t>(tilesX), static_cast<std::int32_t>(tilesY) },
                { windowDepth ? 0 : 1, scene.mReversedDepth ? 1 : 0, 0, std::bit_cast<std::int32_t>(nearestDepth) } };
            static_assert(sizeof(Parameters) == 64);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, o.mPipeline);
            vkCmdBindDescriptorSets(
                commands, VK_PIPELINE_BIND_POINT_COMPUTE, o.mPipelineLayout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(
                commands, o.mPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(parameters), &parameters);
            vkCmdDispatch(commands, (tilesX + 7) / 8, (tilesY + 7) / 8, 1);
            // Later window passes load this depth as an attachment; restore it.
            if (windowDepth && !depthReadable)
                transition(commands, depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
            auto host = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            host.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                &host, 0, nullptr, 0, nullptr);
            frame.mOcclusionTag = tag;
            frame.mOcclusionWidth = tilesX;
            frame.mOcclusionHeight = tilesY;
            endTiming(frame, timing);
        }

        Render::EffectHandle VulkanBackend::createEffect(const Render::EffectProgram& program)
        {
            auto effect = std::make_shared<Effect>(mDevice);
            effect->mVertexTextureReads = program.mVertexTextureReads;
            effect->mBindings.assign(program.mBindings.begin(), program.mBindings.end());
            std::vector<VkDescriptorSetLayoutBinding> bindings;
            std::uint32_t textures = 0, buffers = 0;
            for (const auto& binding : effect->mBindings)
            {
                if (std::any_of(
                        bindings.begin(), bindings.end(), [&](const auto& b) { return b.binding == binding.mBinding; }))
                    throw std::invalid_argument("Duplicate effect descriptor binding");
                if (!binding.mStages || (binding.mStages & ~3u))
                    throw std::invalid_argument("Invalid effect descriptor shader stages");
                const bool texture = binding.mKind == Render::EffectBindingKind::Texture;
                if (texture)
                    ++textures;
                else
                {
                    ++buffers;
                    if (!binding.mSize || binding.mSize > mProperties.limits.maxUniformBufferRange)
                        throw std::invalid_argument("Effect uniform buffer exceeds device limits");
                }
                bindings.push_back({ binding.mBinding,
                    texture ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                    static_cast<VkShaderStageFlags>((binding.mStages & 1 ? VK_SHADER_STAGE_VERTEX_BIT : 0)
                        | (binding.mStages & 2 ? VK_SHADER_STAGE_FRAGMENT_BIT : 0)),
                    nullptr });
            }
            const auto& limits = mProperties.limits;
            if (textures > std::min({ limits.maxPerStageDescriptorSamplers, limits.maxPerStageDescriptorSampledImages,
                    limits.maxDescriptorSetSamplers, limits.maxDescriptorSetSampledImages })
                || buffers > std::min(limits.maxPerStageDescriptorUniformBuffers, limits.maxDescriptorSetUniformBuffers)
                || textures + buffers > limits.maxPerStageResources)
                throw std::invalid_argument("Effect descriptor count exceeds device limits");
            std::array<std::vector<std::uint32_t>, 2> code{ std::vector<std::uint32_t>(
                                                                program.mVertex.begin(), program.mVertex.end()),
                std::vector<std::uint32_t>(program.mFragment.begin(), program.mFragment.end()) };
            if (!mPipelineWorker)
                mPipelineWorker = std::make_unique<PipelineWorker>(mDevice, mPipelineCache);
            effect->mObjectsPending = mPipelineWorker->submit(
                [device = mDevice, objects = effect->mObjects, bindings = std::move(bindings), code = std::move(code)](
                    VkPipelineCache) {
                    auto descriptor
                        = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
                    descriptor.bindingCount = static_cast<std::uint32_t>(bindings.size());
                    descriptor.pBindings = bindings.data();
                    check(vkCreateDescriptorSetLayout(device, &descriptor, nullptr, &objects->mDescriptorLayout),
                        "Create effect descriptors");
                    auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
                    layout.setLayoutCount = 1;
                    layout.pSetLayouts = &objects->mDescriptorLayout;
                    check(vkCreatePipelineLayout(device, &layout, nullptr, &objects->mLayout), "Create effect layout");
                    for (std::size_t i = 0; i < code.size(); ++i)
                    {
                        if (code[i].size() < 5 || code[i][0] != 0x07230203)
                            throw std::invalid_argument("Invalid effect SPIR-V");
                        auto module = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                        module.codeSize = code[i].size() * sizeof(std::uint32_t);
                        module.pCode = code[i].data();
                        check(vkCreateShaderModule(device, &module, nullptr, &objects->mModules[i]),
                            "Create effect shader");
                    }
                    return PipelineWorker::Value{};
                });
            return mEffects.insert(std::move(effect));
        }

        PipelineWorker::Value compileEffectPipeline(VkDevice device, VkPipelineCache cache, const EffectObjects& effect,
            VkRenderPass renderPass, const Render::EffectBlend& blending)
        {
            auto pipeline = std::make_shared<CompiledEffectPipeline>(device);
            std::array<VkPipelineShaderStageCreateInfo, 2> shaders{};
            for (std::size_t i = 0; i < shaders.size(); ++i)
            {
                shaders[i]
                    = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                shaders[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                shaders[i].module = effect.mModules[i];
                shaders[i].pName = "main";
            }
            const VkVertexInputBindingDescription binding{ 0, sizeof(Render::Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
            const VkVertexInputAttributeDescription attribute{ 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 };
            auto vertex = vkInfo<VkPipelineVertexInputStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
            vertex.vertexBindingDescriptionCount = vertex.vertexAttributeDescriptionCount = 1;
            vertex.pVertexBindingDescriptions = &binding;
            vertex.pVertexAttributeDescriptions = &attribute;
            auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            auto viewport
                = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
            viewport.viewportCount = viewport.scissorCount = 1;
            auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.lineWidth = 1;
            auto samples = vkInfo<VkPipelineMultisampleStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
            samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            auto depth = vkInfo<VkPipelineDepthStencilStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
            VkPipelineColorBlendAttachmentState attachment{};
            attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
                | VK_COLOR_COMPONENT_A_BIT;
            constexpr std::array factors{ VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
                VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
                VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR,
                VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_CONSTANT_ALPHA,
                VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE };
            constexpr std::array operations{ VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
            attachment.blendEnable = blending.mEnabled;
            attachment.srcColorBlendFactor = factors.at(static_cast<unsigned>(blending.mFactors[0]));
            attachment.dstColorBlendFactor = factors.at(static_cast<unsigned>(blending.mFactors[1]));
            attachment.srcAlphaBlendFactor = factors.at(static_cast<unsigned>(blending.mFactors[2]));
            attachment.dstAlphaBlendFactor = factors.at(static_cast<unsigned>(blending.mFactors[3]));
            attachment.colorBlendOp = operations.at(static_cast<unsigned>(blending.mOperations[0]));
            attachment.alphaBlendOp = operations.at(static_cast<unsigned>(blending.mOperations[1]));
            auto blend
                = vkInfo<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
            std::copy(blending.mConstant.begin(), blending.mConstant.end(), blend.blendConstants);
            blend.attachmentCount = 1;
            blend.pAttachments = &attachment;
            const std::array states{ VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
            auto dynamic
                = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
            dynamic.dynamicStateCount = states.size();
            dynamic.pDynamicStates = states.data();
            auto info = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
            info.stageCount = shaders.size();
            info.pStages = shaders.data();
            info.pVertexInputState = &vertex;
            info.pInputAssemblyState = &assembly;
            info.pViewportState = &viewport;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &samples;
            info.pDepthStencilState = &depth;
            info.pColorBlendState = &blend;
            info.pDynamicState = &dynamic;
            info.layout = effect.mLayout;
            info.renderPass = renderPass;
            check(vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, &pipeline->mPipeline),
                "Create native effect pipeline");
            return pipeline;
        }

        VkPipeline VulkanBackend::effectPipeline(
            Effect& effect, const Image* target, const Render::EffectBlend& blending)
        {
            if (effect.mObjectsError)
                std::rethrow_exception(effect.mObjectsError);
            if (!effect.mObjectsReady)
            {
                if (effect.mObjectsPending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    return VK_NULL_HANDLE;
                try
                {
                    effect.mObjectsPending.get();
                }
                catch (...)
                {
                    effect.mObjectsError = std::current_exception();
                    throw;
                }
                effect.mObjectsReady = true;
            }
            const auto slot = target ? static_cast<std::size_t>(target->mTargetFormat) + 1 : 0;
            if (slot > TargetFormats || (target && !mTargetPasses[slot - 1].mClear))
                throw std::invalid_argument("Unsupported effect output format");
            auto& entry = effect.mPipelines[{ slot, target ? VK_FORMAT_UNDEFINED : mColorFormat, blending }];
            if (entry.mError)
                std::rethrow_exception(entry.mError);
            if (entry.mReady)
                return entry.mReady->mPipeline;
            if (entry.mPending.valid())
            {
                if (entry.mPending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    return VK_NULL_HANDLE;
                try
                {
                    entry.mReady = entry.mPending.get();
                }
                catch (...)
                {
                    entry.mError = std::current_exception();
                    throw;
                }
                return entry.mReady->mPipeline;
            }
            if (blending.mEnabled && target
                && !(mTargetProperties[slot - 1].optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
                throw std::invalid_argument("Effect target format does not support attachment blending");
            if (!mPipelineWorker)
                mPipelineWorker = std::make_unique<PipelineWorker>(mDevice, mPipelineCache);
            const auto renderPass = target ? mTargetPasses[slot - 1].mClear : mRenderPass;
            // Hold shader modules/layout alive until the worker finishes. The
            // result owns its pipeline even if its requesting handle disappears.
            auto retained = effect.mObjects;
            entry.mPending
                = mPipelineWorker->submit([device = mDevice, retained, renderPass, blending](VkPipelineCache cache) {
                      return compileEffectPipeline(device, cache, *retained, renderPass, blending);
                  });
            ++mPipelineMisses;
            return VK_NULL_HANDLE;
        }

        VkDescriptorSet VulkanBackend::allocateFrameDescriptor(
            Frame& frame, VkDescriptorSetLayout layout, VkDescriptorPool* persistentPool)
        {
            auto& pools = persistentPool ? frame.mPersistentEffectPools : frame.mEffectPools;
            std::size_t persistentIndex = 0;
            auto& index = persistentPool ? persistentIndex : frame.mEffectPoolIndex;
            VkDescriptorSet descriptor = VK_NULL_HANDLE;
            for (;;)
            {
                if (index == pools.size())
                {
                    const std::array sizes{ VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024 },
                        VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256 },
                        VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256 } };
                    auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
                    pool.flags = persistentPool ? VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT : 0;
                    pool.maxSets = 64;
                    pool.poolSizeCount = sizes.size();
                    pool.pPoolSizes = sizes.data();
                    VkDescriptorPool value = VK_NULL_HANDLE;
                    check(vkCreateDescriptorPool(mDevice, &pool, nullptr, &value), "Create effect descriptor page");
                    pools.push_back(value);
                }
                auto info = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
                info.descriptorPool = pools[index];
                info.descriptorSetCount = 1;
                info.pSetLayouts = &layout;
                const auto result = vkAllocateDescriptorSets(mDevice, &info, &descriptor);
                if (result == VK_ERROR_OUT_OF_POOL_MEMORY || result == VK_ERROR_FRAGMENTED_POOL)
                {
                    ++index;
                    continue;
                }
                check(result, "Allocate effect descriptor");
                break;
            }
            if (persistentPool)
                *persistentPool = pools[index];
            return descriptor;
        }

        VkDescriptorSet VulkanBackend::dataDescriptor(Frame& frame, const Render::ShadowSet* shadows)
        {
            auto [cached, inserted] = mShadowDescriptors.getOrCreate(shadows);
            if (!inserted)
                return cached;
            if (shadows && shadows->mCount > Render::ShadowSet::MaxMaps)
                throw std::invalid_argument("Invalid native shadow cascade count");
            const auto descriptor = shadows ? allocateFrameDescriptor(frame, mDataLayout) : frame.mDataDescriptor;
            struct ShadowData
            {
                std::array<std::array<float, 16>, 8> mMatrices{};
                std::array<std::array<float, 16>, 8> mRegions{};
                std::array<float, 4> mParameters{};
                std::array<unsigned, 4> mFlags{};
            } data;
            static_assert(sizeof(ShadowData) == 1056);
            if (shadows)
            {
                data.mMatrices = shadows->mViewToShadow;
                data.mRegions = shadows->mValidRegions;
                data.mParameters = { shadows->mMaximumDistance, shadows->mFadeStart, shadows->mNormalOffset,
                    std::max(shadows->mPenumbra, 1.f) };
                data.mFlags = { shadows->mCount, shadows->mFilter, shadows->mRegionMask,
                    std::bit_cast<std::uint32_t>(std::clamp(shadows->mStrength, 0.f, 1.f)) };
            }
            auto staging = allocateStaging(
                sizeof(data), std::max(VkDeviceSize{ 16 }, mProperties.limits.minUniformBufferOffsetAlignment));
            std::memcpy(staging.mPage->mMemory.mapped() + staging.mOffset, &data, sizeof(data));
            if (staging.mPage->mLastUploadSubmission != mSubmission)
            {
                frame.mUploads.push_back(staging.mPage);
                staging.mPage->mLastUploadSubmission = mSubmission;
            }
            const std::array buffers{ VkDescriptorBufferInfo{ frame.mInstances->mBuffer, 0, VK_WHOLE_SIZE },
                VkDescriptorBufferInfo{ frame.mLights->mBuffer, 0, VK_WHOLE_SIZE },
                VkDescriptorBufferInfo{ staging.mPage->mBuffer, staging.mOffset, sizeof(data) } };
            const std::array clusterBuffers{ VkDescriptorBufferInfo{ frame.mClusterGrid->mBuffer, 0, VK_WHOLE_SIZE },
                VkDescriptorBufferInfo{ frame.mClusterIndices->mBuffer, 0, VK_WHOLE_SIZE } };
            std::array<VkDescriptorImageInfo, DataBindingCount> images{};
            std::array<VkWriteDescriptorSet, DataBindingCount> writes{};
            const auto& white = mTextures.get(mWhiteTexture);
            const auto bindImage = [&](unsigned binding, const std::shared_ptr<Image>& source) {
                const auto& image = source ? source : white;
                images[binding] = { image->mSampler, image->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                if (image->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(image);
                    image->mLastSubmission = mSubmission;
                }
                return &images[binding];
            };
            for (unsigned i = 0; i < writes.size(); ++i)
            {
                auto& write = writes[i];
                write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                write.dstSet = descriptor;
                write.dstBinding = i;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                if (i < buffers.size())
                {
                    write.descriptorType
                        = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    write.pBufferInfo = &buffers[i];
                }
                else if (i <= 10)
                {
                    const auto map = i - 3;
                    write.pImageInfo = bindImage(
                        i, mTextures.get(shadows && map < shadows->mCount ? shadows->mTextures[map] : mWhiteTexture));
                }
                else if (i == 15 || i == 16)
                {
                    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    write.pBufferInfo = &clusterBuffers[i - 15];
                }
                else if (i == 11)
                    write.pImageInfo = bindImage(i, frame.mPointShadowAtlas);
                else if (i == 12)
                {
                    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    write.pBufferInfo = &frame.mPointShadowBuffer;
                }
                else if (i == 17)
                    write.pImageInfo = bindImage(i, mAo.mSampled ? mAo.mResult : nullptr);
                else if (i == 18)
                    write.pImageInfo = bindImage(i, mSky.mFrame ? mSky.mViewLut : nullptr);
                else if (i == 28)
                    write.pImageInfo = bindImage(i, mSky.mFrame ? mSky.mRaysTable : nullptr);
                else if (i == 31)
                    write.pImageInfo = bindImage(i,
                        mDistantLand.mFrame && mDistantLand.mFrame->mCrags
                            ? mTextures.get(mDistantLand.mFrame->mCrags)
                            : nullptr);
                else if (i == 33)
                    write.pImageInfo = bindImage(
                        i, mWaterLight && mWaterLight->mCaustics ? mTextures.get(mWaterLight->mCaustics) : nullptr);
                else if (i == 34)
                    write.pImageInfo = bindImage(i, mRipples.mFrame ? mRipples.mImages[mRipples.mNext.mFront] : nullptr);
                else if (i == 32)
                    write.pImageInfo = bindImage(i,
                        mDistantLand.mFrame && mDistantLand.mFrame->mMist ? mTextures.get(mDistantLand.mFrame->mMist)
                                                                          : nullptr);
                else if (i == 29 || i == 30)
                    write.pImageInfo = bindImage(i,
                        mDistantLand.mFrame && mDistantLand.mWeights[i - 29] > 0 ? mDistantLand.mImages[i - 29]
                                                                                : nullptr);
                else if (i == 25)
                    write.pImageInfo = bindImage(
                        i, mRainFrame && mRainFrame->mCover ? mTextures.get(mRainFrame->mCover) : nullptr);
                else if (i == 26)
                    write.pImageInfo = bindImage(i, mRainHistoryUsed ? mRainHistory.mSnapshot : nullptr);
                else if (i == 27)
                    write.pImageInfo = bindImage(i, mRainHistoryUsed ? mRainHistory.mSnapshot->mWaterColor : nullptr);
                else if (i >= 19)
                {
                    Render::TextureHandle texture;
                    if (mSky.mFrame)
                        texture = i == 19 ? mSky.mFrame->mStarMap
                            : i == 20     ? mSky.mFrame->mMasser
                            : i == 21     ? mSky.mFrame->mSecunda
                            : i == 22     ? mSky.mFrame->mCloudMapA
                            : i == 23     ? mSky.mFrame->mCloudMapB
                                          : mSky.mFrame->mCloudSprites;
                    write.pImageInfo = bindImage(i, texture ? mTextures.get(texture) : nullptr);
                }
                else
                    write.pImageInfo = bindImage(i, i == 13 ? frame.mTerrainColor : frame.mTerrainDepth);
            }
            vkUpdateDescriptorSets(mDevice, writes.size(), writes.data(), 0, nullptr);
            cached = descriptor;
            return descriptor;
        }

        VkDescriptorSet VulkanBackend::effectDescriptor(
            Frame& frame, Effect& effect, std::span<const Render::EffectInput> inputs)
        {
            if (frame.mEffectDescriptorsUsed == frame.mEffectDescriptors.size())
                frame.mEffectDescriptors.emplace_back();
            auto& cachedSet = frame.mEffectDescriptors[frame.mEffectDescriptorsUsed++];
            if (cachedSet.mObjects != effect.mObjects)
            {
                if (cachedSet.mSet)
                    check(vkFreeDescriptorSets(mDevice, cachedSet.mPool, 1, &cachedSet.mSet),
                        "Release effect descriptor");
                cachedSet = {};
                cachedSet.mSet = allocateFrameDescriptor(frame, effect.mObjects->mDescriptorLayout, &cachedSet.mPool);
                cachedSet.mObjects = effect.mObjects;
            }
            const auto descriptor = cachedSet.mSet;
            auto& writes = mEffectWrites;
            auto& buffers = mEffectBuffers;
            auto& images = mEffectImages;
            writes.clear();
            buffers.clear();
            images.clear();
            writes.reserve(effect.mBindings.size());
            buffers.reserve(effect.mBindings.size());
            images.reserve(effect.mBindings.size());
            auto retained = std::move(cachedSet.mRetainedImages);
            retained.clear();
            retained.reserve(effect.mBindings.size());
            for (const auto& binding : effect.mBindings)
            {
                const auto input = std::find_if(
                    inputs.begin(), inputs.end(), [&](const auto& i) { return i.mBinding == binding.mBinding; });
                auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
                write.dstSet = descriptor;
                write.dstBinding = binding.mBinding;
                write.descriptorCount = 1;
                if (binding.mKind == Render::EffectBindingKind::Texture)
                {
                    if (input == inputs.end() || !input->mTexture)
                        throw std::invalid_argument("Missing native effect texture");
                    auto image = mTextures.get(input->mTexture);
                    retained.push_back(image);
                    images.push_back({ image->mSampler, image->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images.back();
                }
                else
                {
                    const auto data = input == inputs.end() ? std::span<const std::byte>{} : input->mData;
                    if (data.size() > binding.mSize)
                        throw std::invalid_argument("Effect uniform data exceeds reflected block");
                    auto [cached, inserted] = frame.mEffectUniforms.getOrCreate(data.data());
                    if (inserted || cached.mSize != binding.mSize || cached.mInputSize != data.size())
                    {
                        const auto alignment
                            = std::max(VkDeviceSize{ 16 }, mProperties.limits.minUniformBufferOffsetAlignment);
                        const auto offset = (frame.mUniformOffset + alignment - 1) / alignment * alignment;
                        auto at = offset;
                        while (frame.mUniformPage < frame.mUniformPages.size()
                            && (at > frame.mUniformPages[frame.mUniformPage]->mSize
                                || binding.mSize > frame.mUniformPages[frame.mUniformPage]->mSize - at))
                        {
                            ++frame.mUniformPage;
                            frame.mUniformOffset = at = 0;
                        }
                        if (frame.mUniformPage == frame.mUniformPages.size())
                            frame.mUniformPages.push_back(createBuffer(std::max<VkDeviceSize>(65536, binding.mSize),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, MemoryKind::Upload));
                        const auto& page = frame.mUniformPages[frame.mUniformPage];
                        auto* destination = page->mMemory.mapped() + at;
                        if (!data.empty())
                            std::memcpy(destination, data.data(), data.size());
                        std::memset(destination + data.size(), 0, binding.mSize - data.size());
                        cached = { binding.mSize, data.size(), { page->mBuffer, at, binding.mSize } };
                        frame.mUniformOffset = at + binding.mSize;
                    }
                    buffers.push_back(cached.mBuffer);
                    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    write.pBufferInfo = &buffers.back();
                }
                writes.push_back(write);
            }
            const auto sameBuffer = [](const auto& a, const auto& b) {
                return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range;
            };
            const auto sameImage = [](const auto& a, const auto& b) {
                return a.sampler == b.sampler && a.imageView == b.imageView && a.imageLayout == b.imageLayout;
            };
            if (!std::equal(
                    buffers.begin(), buffers.end(), cachedSet.mBuffers.begin(), cachedSet.mBuffers.end(), sameBuffer)
                || !std::equal(
                    images.begin(), images.end(), cachedSet.mImages.begin(), cachedSet.mImages.end(), sameImage))
            {
                vkUpdateDescriptorSets(mDevice, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
                cachedSet.mBuffers.assign(buffers.begin(), buffers.end());
                cachedSet.mImages.assign(images.begin(), images.end());
                ++mDescriptorUpdates;
            }
            cachedSet.mRetainedImages = std::move(retained);
            return descriptor;
        }

        void VulkanBackend::cancelUpload(std::optional<std::size_t>& index)
        {
            if (!index)
                return;
            const auto position = *index;
            index.reset();
            mPendingUploads[position] = {};
            // Reclaim cancelled tails without shifting indices of live uploads.
            while (!mPendingUploads.empty() && !mPendingUploads.back().mStaging && !mPendingUploads.back().mImage)
                mPendingUploads.pop_back();
        }

        void VulkanBackend::releaseMesh(Render::MeshHandle handle)
        {
            const auto resource = mMeshes.get(handle);
            mMeshes.erase(handle);
            cancelUpload(resource->mVertexUpload);
            cancelUpload(resource->mIndexUpload);
        }

        Render::InstanceHandle VulkanBackend::createInstances(
            std::span<const Render::MeshInstance> instances, const Render::InstanceBounds& bounds)
        {
            if (!mInfo.mInstancing)
                throw std::runtime_error("This Vulkan device does not support hardware instancing");
            if (instances.empty() || instances.size() > std::numeric_limits<std::uint32_t>::max())
                throw std::invalid_argument("Vulkan instance set requires a nonempty 32-bit instance count");
            auto set = std::make_shared<InstanceSet>();
            set->mCount = static_cast<std::uint32_t>(instances.size());
            set->mBounds = bounds;
            set->mBuffer = allocateGeometry(instances.size_bytes(), 16);
            auto staging = stage(std::as_bytes(instances));
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            const auto handle = mInstanceSets.insert(set);
            set->mUpload = mPendingUploads.size();
            Upload upload{};
            upload.mStaging = std::move(staging);
            upload.mSize = instances.size_bytes();
            upload.mInstances = set;
            mPendingUploads.push_back(std::move(upload));
            return handle;
        }

        void VulkanBackend::releaseInstances(Render::InstanceHandle handle)
        {
            const auto resource = mInstanceSets.get(handle);
            mInstanceSets.erase(handle);
            cancelUpload(resource->mUpload);
        }

        Render::CasterHandle VulkanBackend::createCasters(std::span<const Render::Caster> casters)
        {
            if (!mInfo.mCasterSets)
                throw std::runtime_error("This Vulkan device does not support sets of shadow casters");
            if (casters.empty() || casters.size() > std::numeric_limits<std::uint32_t>::max())
                throw std::invalid_argument("Vulkan caster set requires a nonempty 32-bit count");
            auto set = std::make_shared<CasterSet>();
            std::vector<std::pair<CasterSet::Batch, CasterRecord>> entries;
            entries.reserve(casters.size());
            for (const auto& caster : casters)
            {
                const auto& mesh = mMeshes.get(caster.mMesh, "Invalid or expired Vulkan caster mesh handle");
                const auto& vertices = mesh->mVertices.current();
                const auto& indices = mesh->mIndices.current();
                const auto vertex = vertices->mRange.offset() / sizeof(Render::Vertex);
                const auto index = indices->mRange.offset() / (mesh->mIndexType == VK_INDEX_TYPE_UINT16 ? 2 : 4);
                if (vertex > std::numeric_limits<std::int32_t>::max() || index > std::numeric_limits<std::uint32_t>::max())
                    throw std::invalid_argument("Vulkan caster mesh lies too far into its page");
                entries.push_back({ { vertices->mRange.page().mBuffer, indices->mRange.page().mBuffer, mesh->mIndexType,
                                        caster.mDoubleSided, caster.mFlipWinding },
                    { caster.mPlace, caster.mBound, mesh->mIndexCount, static_cast<std::uint32_t>(index),
                        static_cast<std::int32_t>(vertex) } });
                set->mGeometry.push_back(vertices);
                set->mGeometry.push_back(indices);
            }
            const auto key = [](const CasterSet::Batch& batch) {
                return std::tuple{ handleBits(batch.mVertices), handleBits(batch.mIndices),
                    static_cast<std::uint32_t>(batch.mIndexType), batch.mDoubleSided, batch.mFlipWinding };
            };
            std::stable_sort(entries.begin(), entries.end(),
                [&](const auto& left, const auto& right) { return key(left.first) < key(right.first); });
            std::vector<CasterRecord> records;
            records.reserve(entries.size());
            for (const auto& [batch, record] : entries)
            {
                if (set->mBatches.empty() || key(set->mBatches.back()) != key(batch))
                {
                    set->mBatches.push_back(batch);
                    set->mBatches.back().mFirst = static_cast<std::uint32_t>(records.size());
                }
                ++set->mBatches.back().mCount;
                records.push_back(record);
            }
            set->mRecords = std::make_shared<InstanceSet>();
            set->mRecords->mCount = static_cast<std::uint32_t>(records.size());
            const std::span<const CasterRecord> data(records);
            set->mRecords->mBuffer = allocateGeometry(data.size_bytes(), 16);
            auto staging = stage(std::as_bytes(data));
            Render::reserveFor(mPendingUploads, mPendingUploads.size() + 1);
            const auto handle = mCasterSets.insert(set);
            set->mRecords->mUpload = mPendingUploads.size();
            Upload upload{};
            upload.mStaging = std::move(staging);
            upload.mSize = data.size_bytes();
            upload.mInstances = set->mRecords;
            mPendingUploads.push_back(std::move(upload));
            return handle;
        }

        void VulkanBackend::releaseCasters(Render::CasterHandle handle)
        {
            const auto resource = mCasterSets.get(handle);
            mCasterSets.erase(handle);
            cancelUpload(resource->mRecords->mUpload);
        }

        void VulkanBackend::releaseTexture(Render::TextureHandle texture)
        {
            if (texture == mWhiteTexture)
                throw std::invalid_argument("Cannot release the backend's default texture");
            const auto resource = mTextures.get(texture);
            mTextures.erase(texture);
            if (mDeferredTexture && mDeferredTexture->mHandle == texture)
                mDeferredTexture.reset();
            if (resource->mSamplerViews == 0)
                cancelUpload(resource->mUpload);
        }

        void VulkanBackend::destroySwapchain()
        {
            for (const auto framebuffer : mFramebuffers)
                vkDestroyFramebuffer(mDevice, framebuffer, nullptr);
            mFramebuffers.clear();
            mDepthImages.clear();
            for (const auto view : mSwapchainViews)
                vkDestroyImageView(mDevice, view, nullptr);
            mSwapchainViews.clear();
            for (const auto semaphore : mPresented)
                vkDestroySemaphore(mDevice, semaphore, nullptr);
            mPresented.clear();
            vkDestroySwapchainKHR(mDevice, mSwapchain, nullptr);
            mSwapchain = VK_NULL_HANDLE;
            mSwapchainImages.clear();
            mSwapchainInitialized.clear();
            mImageFences.clear();
        }

        void VulkanBackend::destroyWindowPipelines()
        {
            if (mPipelineWorker)
                mPipelineWorker->finish();
            settleWindowPrecompile();
            for (auto& pipeline : std::span(mPipelines).first(PipelinesPerTarget))
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
                pipeline = VK_NULL_HANDLE;
            }
            vkDestroyRenderPass(mDevice, mRenderPass, nullptr);
            vkDestroyRenderPass(mDevice, mMainLoadPass, nullptr);
            vkDestroyRenderPass(mDevice, mMainResumePass, nullptr);
            vkDestroyRenderPass(mDevice, mMainWaterClearPass, nullptr);
            vkDestroyRenderPass(mDevice, mMainWaterLoadPass, nullptr);
            mRenderPass = VK_NULL_HANDLE;
            mMainLoadPass = VK_NULL_HANDLE;
            mMainResumePass = VK_NULL_HANDLE;
            mMainWaterClearPass = VK_NULL_HANDLE;
            mMainWaterLoadPass = VK_NULL_HANDLE;
        }

        void VulkanBackend::refreshSurface()
        {
            const auto now = std::chrono::steady_clock::now();
            if (!mSurfaceRefresh || !mSwapchain || now < mNextSurfaceRefresh)
                return;
            mSurfaceRefresh = false;
            mNextSurfaceRefresh = now + std::chrono::seconds(1);
            VkSurfaceCapabilitiesKHR capabilities{};
            check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mPhysicalDevice, mSurface, &capabilities),
                "Refresh surface capabilities");
            auto expected = capabilities.currentExtent;
            if (expected.width == std::numeric_limits<std::uint32_t>::max())
                expected = { std::clamp(mDrawableExtent.width, capabilities.minImageExtent.width,
                                 capabilities.maxImageExtent.width),
                    std::clamp(mDrawableExtent.height, capabilities.minImageExtent.height,
                        capabilities.maxImageExtent.height) };
            if (expected.width != mExtent.width || expected.height != mExtent.height
                || capabilities.currentTransform != mSurfaceTransform
                || !(capabilities.supportedCompositeAlpha & mCompositeAlpha)
                || capabilities.minImageCount > mSwapchainImages.size()
                || (capabilities.maxImageCount && capabilities.maxImageCount < mSwapchainImages.size()))
                mResize = true;
            std::uint32_t count = 0;
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(mPhysicalDevice, mSurface, &count, nullptr),
                "Refresh surface format count");
            std::vector<VkSurfaceFormatKHR> formats(count);
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(mPhysicalDevice, mSurface, &count, formats.data()),
                "Refresh surface formats");
            if (std::none_of(formats.begin(), formats.end(), [&](const auto& format) {
                    return (format.format == mColorFormat || format.format == VK_FORMAT_UNDEFINED)
                        && format.colorSpace == mColorSpace;
                }))
                mResize = true;
        }

        bool VulkanBackend::createSwapchain()
        {
            int width = 0;
            int height = 0;
            SDL_Vulkan_GetDrawableSize(mOptions.mWindow, &width, &height);
            if (width <= 0 || height <= 0)
                return false;
            mDrawableExtent = { static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height) };
            if (mSwapchain)
            {
                for (const auto& frame : mFrames)
                {
                    const auto status = vkGetFenceStatus(mDevice, frame.mFence);
                    if (status == VK_NOT_READY)
                        return false;
                    check(status, "Check frames before swapchain recreation");
                }
                check(vkDeviceWaitIdle(mDevice), "Wait for swapchain recreation");
                destroySwapchain();
                for (auto& frame : mFrames)
                {
                    frame.mResources.clear();
                    frame.mUploads.clear();
                }
                mStagingPages.trim();
                mAllocator->trim();
            }
            VkSurfaceCapabilitiesKHR capabilities;
            check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mPhysicalDevice, mSurface, &capabilities),
                "Read surface capabilities");
            if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
                throw std::runtime_error("Vulkan surface does not support color attachment rendering");
            std::uint32_t count = 0;
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(mPhysicalDevice, mSurface, &count, nullptr),
                "Count surface formats");
            std::vector<VkSurfaceFormatKHR> formats(count);
            check(vkGetPhysicalDeviceSurfaceFormatsKHR(mPhysicalDevice, mSurface, &count, formats.data()),
                "Read surface formats");
            if (formats.empty())
                throw std::runtime_error("Vulkan surface has no color format");
            auto format = formats.front();
            if (formats.size() == 1 && format.format == VK_FORMAT_UNDEFINED)
                format = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
            else
                for (const auto candidate : formats)
                    if (candidate.format == VK_FORMAT_B8G8R8A8_UNORM
                        && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                    {
                        format = candidate;
                        break;
                    }
            if (mRenderPass && mColorFormat != format.format)
                destroyWindowPipelines();
            mColorFormat = format.format;
            mColorSpace = format.colorSpace;
            mExtent = capabilities.currentExtent;
            if (mExtent.width == std::numeric_limits<std::uint32_t>::max())
                mExtent = { std::clamp(static_cast<std::uint32_t>(width), capabilities.minImageExtent.width,
                                capabilities.maxImageExtent.width),
                    std::clamp(static_cast<std::uint32_t>(height), capabilities.minImageExtent.height,
                        capabilities.maxImageExtent.height) };
            if (!mExtent.width || !mExtent.height)
                return false;
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(mPhysicalDevice, mSurface, &count, nullptr),
                "Count present modes");
            std::vector<VkPresentModeKHR> modes(count);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(mPhysicalDevice, mSurface, &count, modes.data()),
                "Read present modes");
            VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
            const auto supports
                = [&](auto value) { return std::find(modes.begin(), modes.end(), value) != modes.end(); };
            if (mOptions.mPresentMode == Render::PresentMode::Immediate)
            {
                if (supports(VK_PRESENT_MODE_IMMEDIATE_KHR))
                    mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                else if (supports(VK_PRESENT_MODE_MAILBOX_KHR))
                    mode = VK_PRESENT_MODE_MAILBOX_KHR;
            }
            else if (mOptions.mPresentMode == Render::PresentMode::Adaptive
                && supports(VK_PRESENT_MODE_FIFO_RELAXED_KHR))
                mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
            // Frame generation presents two images per frame: one more image
            // keeps its second acquire from failing (which drops the generated
            // frame and restarts interpolation history).
            mSwapchainForFrameGeneration = mWantFrameGenerationImages;
            std::uint32_t imageCount = capabilities.minImageCount + (mSwapchainForFrameGeneration ? 2 : 1);
            if (capabilities.maxImageCount)
                imageCount = std::min(imageCount, capabilities.maxImageCount);
            VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            for (const auto candidate : { VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                     VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR })
                if (capabilities.supportedCompositeAlpha & candidate)
                {
                    alpha = candidate;
                    break;
                }
            const std::array families{ mGraphicsFamily, mPresentFamily };
            auto info = vkInfo<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
            info.surface = mSurface;
            info.minImageCount = imageCount;
            info.imageFormat = format.format;
            info.imageColorSpace = format.colorSpace;
            info.imageExtent = mExtent;
            info.imageArrayLayers = 1;
            info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            mCaptureSupported = (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                && (mColorFormat == VK_FORMAT_B8G8R8A8_UNORM || mColorFormat == VK_FORMAT_B8G8R8A8_SRGB
                    || mColorFormat == VK_FORMAT_R8G8B8A8_UNORM || mColorFormat == VK_FORMAT_R8G8B8A8_SRGB);
            if (mCaptureSupported)
                info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            {
                // Upscaling blits the render-size scene out of, and the upscaled
                // (or interpolated) image back into, swapchain images.
                VkFormatProperties properties{};
                vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, mColorFormat, &properties);
                constexpr VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
                mSwapchainBlit = mCaptureSupported
                    && (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                    && (properties.optimalTilingFeatures & blit) == blit;
                if (mSwapchainBlit)
                    info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            }
            info.imageSharingMode
                = mGraphicsFamily == mPresentFamily ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
            if (info.imageSharingMode == VK_SHARING_MODE_CONCURRENT)
            {
                info.queueFamilyIndexCount = 2;
                info.pQueueFamilyIndices = families.data();
            }
            mSurfaceTransform = capabilities.currentTransform;
            mCompositeAlpha = alpha;
            info.preTransform = mSurfaceTransform;
            info.compositeAlpha = alpha;
            info.presentMode = mode;
            info.clipped = VK_TRUE;
            check(vkCreateSwapchainKHR(mDevice, &info, nullptr, &mSwapchain), "Create Vulkan swapchain");
            check(vkGetSwapchainImagesKHR(mDevice, mSwapchain, &imageCount, nullptr), "Count swapchain images");
            mSwapchainImages.resize(imageCount);
            check(vkGetSwapchainImagesKHR(mDevice, mSwapchain, &imageCount, mSwapchainImages.data()),
                "Read swapchain images");
            mSwapchainImages.resize(imageCount);
            mSwapchainInitialized.assign(imageCount, false);
            mSwapchainViews.resize(imageCount);
            mPresented.resize(imageCount);
            mImageFences.assign(imageCount, VK_NULL_HANDLE);
            for (std::uint32_t i = 0; i < imageCount; ++i)
            {
                auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
                view.image = mSwapchainImages[i];
                view.viewType = VK_IMAGE_VIEW_TYPE_2D;
                view.format = mColorFormat;
                view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                check(vkCreateImageView(mDevice, &view, nullptr, &mSwapchainViews[i]), "Create swapchain image view");
                auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
                check(vkCreateSemaphore(mDevice, &semaphore, nullptr, &mPresented[i]), "Create presentation semaphore");
            }
            // Viewport/scissor are dynamic. A resize does not invalidate
            // pipelines or compatible render passes, including offscreen ones.
            if (!mRenderPass)
            {
                mRenderPass = createRenderPass(mColorFormat, false, true);
                mMainLoadPass = createRenderPass(mColorFormat, false, false);
                mMainResumePass = createRenderPass(mColorFormat, false, false, false, true, false, true);
                mMainWaterClearPass = createRenderPass(mColorFormat, false, true, false, true, false, false, true);
                mMainWaterLoadPass = createRenderPass(mColorFormat, false, false, false, true, false, false, true);
                warmPipelines(0);
            }
            mDepthImages.reserve(FramesInFlight);
            for (std::size_t i = 0; i < FramesInFlight; ++i)
                mDepthImages.push_back(createImage(mExtent.width, mExtent.height, mDepthFormat,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                        | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT));
            mFramebuffers.resize(imageCount * FramesInFlight);
            for (std::size_t i = 0; i < mFramebuffers.size(); ++i)
            {
                const std::array attachments{ mSwapchainViews[i / FramesInFlight],
                    mDepthImages[i % FramesInFlight]->mView };
                auto framebuffer = vkInfo<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
                framebuffer.renderPass = mRenderPass;
                framebuffer.attachmentCount = static_cast<std::uint32_t>(attachments.size());
                framebuffer.pAttachments = attachments.data();
                framebuffer.width = mExtent.width;
                framebuffer.height = mExtent.height;
                framebuffer.layers = 1;
                check(vkCreateFramebuffer(mDevice, &framebuffer, nullptr, &mFramebuffers[i]),
                    "Create Vulkan framebuffer");
            }
            mResize = false;
            mSurfaceRefresh = false;
            mNextSurfaceRefresh = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            return true;
        }

        VkRenderPass VulkanBackend::createRenderPass(VkFormat format, bool offscreen, bool clear, bool normals,
            bool hasDepth, bool overwrite, bool preserveDepth, bool storeDepth, bool discardDepth)
        {
            std::array<VkAttachmentDescription, 3> attachments{};
            attachments[0].format = format;
            attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
            attachments[0].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
                : overwrite               ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                                          : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachments[0].initialLayout = offscreen ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                : clear                              ? VK_IMAGE_LAYOUT_UNDEFINED
                                                     : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            attachments[0].finalLayout
                = offscreen ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            attachments[1].format = mDepthFormat;
            attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
            attachments[1].loadOp = preserveDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachments[1].storeOp = !discardDepth && (offscreen || preserveDepth || storeDepth)
                ? VK_ATTACHMENT_STORE_OP_STORE
                : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachments[1].initialLayout
                = preserveDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachments[2] = attachments[0];
            attachments[2].format = mNormalFormat;
            const std::array colors{ VkAttachmentReference{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
                VkAttachmentReference{ 2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } };
            VkAttachmentReference depth{ 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
            VkSubpassDescription subpass{};
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = normals ? 2 : 1;
            subpass.pColorAttachments = colors.data();
            subpass.pDepthStencilAttachment = hasDepth ? &depth : nullptr;
            // Keep color and depth dependencies separate. Combining their
            // masks makes early depth tests wait for unrelated color stores.
            std::array<VkSubpassDependency, 3> dependencies{};
            for (auto& dependency : dependencies)
            {
                dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
                dependency.dstSubpass = 0;
            }
            auto& colorDependency = dependencies[0];
            colorDependency.srcStageMask = colorDependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            colorDependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            colorDependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
            auto& depthDependency = dependencies[1];
            depthDependency.srcStageMask = depthDependency.dstStageMask
                = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            depthDependency.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            depthDependency.dstAccessMask
                = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            auto& outputDependency = dependencies[2];
            outputDependency.srcSubpass = 0;
            outputDependency.dstSubpass = VK_SUBPASS_EXTERNAL;
            outputDependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            outputDependency.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            outputDependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            outputDependency.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            auto info = vkInfo<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
            info.attachmentCount = normals ? 3 : hasDepth ? 2 : 1;
            info.pAttachments = attachments.data();
            info.subpassCount = 1;
            info.pSubpasses = &subpass;
            // Scope output visibility to this producer subpass. Color-only
            // passes need no duplicate global incoming dependency or separate
            // post-pass barrier command; initial transitions remain explicit.
            info.dependencyCount = hasDepth ? 2 : 1;
            info.pDependencies = dependencies.data() + (offscreen ? (hasDepth ? 1 : 2) : 0);
            VkRenderPass result = VK_NULL_HANDLE;
            check(vkCreateRenderPass(mDevice, &info, nullptr, &result), "Create Vulkan render pass");
            return result;
        }

        void VulkanBackend::warmPipelines(std::size_t target)
        {
            if (!mDynamicRaster)
                return; // The Vulkan 1.1 fallback has many baked raster states.
            if (mOptions.mPrecompile && !mPrecompiled)
                return; // precompile() covers these, in parallel.
            // Prepare common scene variants when their render target appears,
            // instead of compiling them on a later camera rotation. Persistent
            // driver pipeline-cache data is shared with ordinary creation.
            const auto warm = [&](MaterialShader shader, Render::BlendMode blend) {
                const auto index = target * PipelinesPerTarget + static_cast<std::size_t>(shader) * RasterKeys
                    + 4 * static_cast<std::size_t>(blend);
                if (!mPipelines[index])
                    createPipeline(index);
            };
            if (target && static_cast<Render::TargetFormat>(target - 1) == Render::TargetFormat::ShadowMap)
            {
                warm(MaterialShader::Shadow, Render::BlendMode::Opaque);
                warm(MaterialShader::ShadowSolid, Render::BlendMode::Opaque);
                return;
            }
            if (target && !Render::targetHasDepth(static_cast<Render::TargetFormat>(target - 1)))
            {
                warm(MaterialShader::Distortion, Render::BlendMode::Alpha);
                warm(MaterialShader::Distortion, Render::BlendMode::Additive);
                if (mOptions.mPbr && static_cast<Render::TargetFormat>(target - 1) == Render::TargetFormat::ColorRGBA8)
                    for (const auto blend : { Render::BlendMode::Opaque, Render::BlendMode::Alpha,
                             Render::BlendMode::Additive, Render::BlendMode::WeightedReplace })
                        warm(MaterialShader::PbrBake, blend);
                return;
            }
            for (const auto blend : { Render::BlendMode::Opaque, Render::BlendMode::Alpha, Render::BlendMode::Additive,
                     Render::BlendMode::WeightedReplace, Render::BlendMode::PremultipliedAlpha })
            {
                warm(MaterialShader::Surface, blend);
                warm(MaterialShader::SolidSurface, blend);
            }
            warm(MaterialShader::Water, Render::BlendMode::Alpha);
            warm(MaterialShader::Rain, Render::BlendMode::Alpha);
            warm(MaterialShader::Rain, Render::BlendMode::Additive);
            if (mDepthPrepassEnabled && mGroupDraws && mOptions.mSortOpaqueDraws)
            {
                warm(MaterialShader::DepthOnly, Render::BlendMode::Opaque);
                warm(MaterialShader::DepthOnly, Render::BlendMode::WeightedReplace);
                if (mBindless)
                    warm(MaterialShader::DepthCutout, Render::BlendMode::Opaque);
                if (mOptions.mPbr && mOptions.mTerrainOccluders)
                    warm(MaterialShader::DepthShell, Render::BlendMode::Opaque);
            }
            else if (mOptions.mAmbientOcclusion && mDynamicRaster)
                warm(MaterialShader::DepthOnly, Render::BlendMode::Opaque);
            for (const auto blend : { Render::BlendMode::Opaque, Render::BlendMode::Alpha })
            {
                warm(MaterialShader::SurfaceShadowed, blend);
                warm(MaterialShader::SolidSurfaceShadowed, blend);
            }
            if (mOptions.mPbr)
                for (const auto blend : { Render::BlendMode::Opaque, Render::BlendMode::Alpha,
                         Render::BlendMode::Additive, Render::BlendMode::WeightedReplace })
                {
                    warm(MaterialShader::PbrSurface, blend);
                    warm(MaterialShader::PbrSolidSurface, blend);
                    warm(MaterialShader::PbrSurfaceShadowed, blend);
                    warm(MaterialShader::PbrSolidSurfaceShadowed, blend);
                }
            warm(MaterialShader::Sky, Render::BlendMode::Opaque);
            warm(MaterialShader::Sky, Render::BlendMode::Alpha);
            warm(MaterialShader::Sky, Render::BlendMode::Additive);
            if (!target)
            {
                warm(MaterialShader::Overlay, Render::BlendMode::Opaque);
                warm(MaterialShader::Overlay, Render::BlendMode::Alpha);
                warm(MaterialShader::Overlay, Render::BlendMode::PremultipliedAlpha);
            }
        }

        void VulkanBackend::ensureMaterialModules(bool pbr)
        {
            auto& modules = pbr ? mPbrShaderModules : mShaderModules;
            const auto names = mBindless
                ? (pbr ? std::array{ "pbr_bindless.vert.spv", "pbr_bindless.frag.spv" }
                       : std::array{ "basic_bindless.vert.spv", "basic_bindless.frag.spv" })
                : (pbr ? std::array{ "pbr.vert.spv", "pbr.frag.spv" } : std::array{ "basic.vert.spv", "basic.frag.spv" });
            for (std::size_t i = 0; i < modules.size(); ++i)
            {
                if (modules[i])
                    continue;
                const auto words = readShader(mOptions.mShaderPath / names[i]);
                auto module = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                module.codeSize = words.size() * sizeof(std::uint32_t);
                module.pCode = words.data();
                check(vkCreateShaderModule(mDevice, &module, nullptr, &modules[i]), "Create Vulkan shader module");
            }
        }

        void VulkanBackend::ensureInstancedModule(bool pbr)
        {
            auto& module = mInstancedShaderModules[pbr ? 1 : 0];
            if (module)
                return;
            const char* name = mBindless ? (pbr ? "pbr_bindless_instanced.vert.spv" : "basic_bindless_instanced.vert.spv")
                                         : (pbr ? "pbr_instanced.vert.spv" : "basic_instanced.vert.spv");
            const auto words = readShader(mOptions.mShaderPath / name);
            auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            info.codeSize = words.size() * sizeof(std::uint32_t);
            info.pCode = words.data();
            check(vkCreateShaderModule(mDevice, &info, nullptr, &module), "Create Vulkan shader module");
        }

        VkRenderPass VulkanBackend::materialPass(std::size_t pipelineIndex) const
        {
            return pipelineIndex >= PipelinesPerTarget ? mTargetPasses[pipelineIndex / PipelinesPerTarget - 1].mClear
                                                       : mRenderPass;
        }

        void VulkanBackend::createPipeline(std::size_t pipelineIndex)
        {
            // A precompile job for this slot: take it over, or wait for it.
            if (mPrecompileJobs && takePrecompiled(pipelineIndex))
                return;
            const auto material = static_cast<MaterialShader>((pipelineIndex % PipelinesPerTarget) / RasterKeys);
            ensureMaterialModules(isPbr(material));
            if (isInstanced(material))
                ensureInstancedModule(isPbr(material));
            keepResponsive();
            VkPipeline pipeline = VK_NULL_HANDLE;
            check(compileMaterialPipeline(pipelineIndex, materialPass(pipelineIndex), pipeline),
                "Create Vulkan material pipeline");
            mPipelines[pipelineIndex] = pipeline;
            notePipelineCreated();
        }

        VkResult VulkanBackend::compileMaterialPipeline(
            std::size_t pipelineIndex, VkRenderPass renderPass, VkPipeline& result) const noexcept
        {
            const auto rasterKey = pipelineIndex % RasterKeys;
            const auto variant = static_cast<MaterialShader>((pipelineIndex % PipelinesPerTarget) / RasterKeys);
            const bool instanced = isInstanced(variant);
            const auto material = static_cast<std::uint32_t>(baseMaterial(variant));
            const auto targetGroup = pipelineIndex / PipelinesPerTarget;
            // 3: lighting extras compiled in (1 ambient occlusion, 2 wet surfaces).
            const std::array<std::uint32_t, 4> constants{ material,
                targetGroup && hasNormals(static_cast<Render::TargetFormat>(targetGroup - 1)) ? VK_TRUE : VK_FALSE,
                mFeatures.depthClamp, (mOptions.mAmbientOcclusion ? 1u : 0u) | (mOptions.mWetSurfaces ? 2u : 0u) };
            const std::array<VkSpecializationMapEntry, 4> entries{ {
                { 0, 0, sizeof(std::uint32_t) },
                { 1, sizeof(std::uint32_t), sizeof(std::uint32_t) },
                { 2, 2 * sizeof(std::uint32_t), sizeof(std::uint32_t) },
                { 3, 3 * sizeof(std::uint32_t), sizeof(std::uint32_t) },
            } };
            const VkSpecializationInfo specialization{ static_cast<std::uint32_t>(entries.size()), entries.data(),
                sizeof(constants), constants.data() };
            const bool pbr = isPbr(variant);
            const auto& modules = pbr ? mPbrShaderModules : mShaderModules;
            const auto vertexModule = instanced ? mInstancedShaderModules[pbr ? 1 : 0] : modules[0];
            if (!vertexModule || !modules[1] || !renderPass)
                return VK_ERROR_INITIALIZATION_FAILED;
            std::array<VkPipelineShaderStageCreateInfo, 2> shaders{};
            for (std::size_t i = 0; i < modules.size(); ++i)
            {
                shaders[i]
                    = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                shaders[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
                shaders[i].module = i == 0 ? vertexModule : modules[i];
                shaders[i].pName = "main";
                shaders[i].pSpecializationInfo = &specialization;
            }
            // Instanced surfaces add per-instance placements (binding 1) and
            // the draw's own record (binding 2): an instance-rate stream with
            // zero stride yields the same record for every instance.
            const std::array<VkVertexInputBindingDescription, 3> bindings{ {
                { 0, sizeof(Render::Vertex), VK_VERTEX_INPUT_RATE_VERTEX },
                { 1, sizeof(Render::MeshInstance), VK_VERTEX_INPUT_RATE_INSTANCE },
                { 2, 0, VK_VERTEX_INPUT_RATE_INSTANCE },
            } };
            constexpr std::uint32_t row = 4 * sizeof(float);
            const std::array<VkVertexInputAttributeDescription, 17> attributes{ {
                { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Render::Vertex, mPosition) },
                { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Render::Vertex, mUV) },
                { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Render::Vertex, mColor) },
                { 3, 0, VK_FORMAT_R32_SFLOAT, offsetof(Render::Vertex, mAlpha) },
                { 4, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Render::Vertex, mMaskUV) },
                { 5, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Render::Vertex, mNormal) },
                { 16, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Render::Vertex, mUV2) },
                { 6, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },
                { 7, 1, VK_FORMAT_R32G32B32A32_SFLOAT, row },
                { 8, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 2 * row },
                { 9, 2, VK_FORMAT_R32G32B32A32_UINT, offsetof(InstancedDrawRecord, mDraw) },
                { 10, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mWorldFromModel) },
                { 11, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mWorldFromModel) + row },
                { 12, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mWorldFromModel) + 2 * row },
                { 13, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mModelX) },
                { 14, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mModelY) },
                { 15, 2, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(InstancedDrawRecord, mPlayer) },
            } };
            auto vertex = vkInfo<VkPipelineVertexInputStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
            vertex.vertexBindingDescriptionCount = instanced ? 3 : 1;
            vertex.pVertexBindingDescriptions = bindings.data();
            vertex.vertexAttributeDescriptionCount = instanced ? 17 : 7;
            vertex.pVertexAttributeDescriptions = attributes.data();
            auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            auto viewport
                = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
            viewport.viewportCount = 1;
            viewport.scissorCount = 1;
            auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.lineWidth = 1;
            raster.depthClampEnable = material == static_cast<unsigned>(MaterialShader::Shadow) && mFeatures.depthClamp;
            // Depth pre-pass: the vertex stage alone, no colour writes, and a
            // bias (set while recording) away from the viewer.
            const bool depthOnly = variant == MaterialShader::DepthOnly || variant == MaterialShader::DepthShell
                || material == static_cast<unsigned>(MaterialShader::DepthCutout);
            raster.depthBiasEnable = material == static_cast<unsigned>(MaterialShader::Shadow) || depthOnly;
            auto samples = vkInfo<VkPipelineMultisampleStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
            samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            auto depth = vkInfo<VkPipelineDepthStencilStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
            depth.depthTestEnable = VK_TRUE;
            depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
            VkPipelineColorBlendAttachmentState blend{};
            blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
                | VK_COLOR_COMPONENT_A_BIT;
            blend.colorBlendOp = VK_BLEND_OP_ADD;
            blend.alphaBlendOp = VK_BLEND_OP_ADD;
            blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            auto blending
                = vkInfo<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
            blending.attachmentCount = 1;
            blending.pAttachments = &blend;
            const std::array dynamicStates{ VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT,
                VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
                VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT };
            auto dynamic
                = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
            dynamic.dynamicStateCount = mDynamicRaster ? static_cast<std::uint32_t>(dynamicStates.size()) : 3;
            dynamic.pDynamicStates = dynamicStates.data();
            auto pipeline = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
            pipeline.stageCount
                = (depthOnly && material != static_cast<unsigned>(MaterialShader::DepthCutout)) || variant == MaterialShader::ShadowSolid
                ? 1
                : static_cast<std::uint32_t>(shaders.size());
            pipeline.pStages = shaders.data();
            pipeline.pVertexInputState = &vertex;
            pipeline.pInputAssemblyState = &assembly;
            pipeline.pViewportState = &viewport;
            pipeline.pRasterizationState = &raster;
            pipeline.pMultisampleState = &samples;
            pipeline.pDepthStencilState = &depth;
            pipeline.pColorBlendState = &blending;
            pipeline.pDynamicState = &dynamic;
            // Bindless PBR maps need no set 3 layout of their own.
            pipeline.layout = pbr && !mBindless ? mPbrPipelineLayout : mPipelineLayout;
            pipeline.renderPass = renderPass;
            const std::size_t mode = (rasterKey / 4) % BlendCount;
            raster.cullMode = (rasterKey / 2) % 2 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
            // Vulkan's signed-area definition already accounts for framebuffer
            // Y-down coordinates. With our negative-height viewport, the
            // source CCW convention remains CCW; flipping it culls the terrain
            // surface and renders the inside of closed meshes instead.
            raster.frontFace = Render::counterClockwiseFrontFace(pipelineIndex < PipelinesPerTarget, rasterKey % 2 != 0)
                ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                : VK_FRONT_FACE_CLOCKWISE;
            const auto depthMode = (rasterKey / DepthStride) % 3;
            const bool hasDepth = pipelineIndex < PipelinesPerTarget
                || Render::targetHasDepth(static_cast<Render::TargetFormat>(pipelineIndex / PipelinesPerTarget - 1));
            depth.depthTestEnable = hasDepth && depthMode != 0;
            depth.depthWriteEnable = hasDepth && depthMode == 2;
            constexpr std::array comparisons{ VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS,
                VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
                VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER };
            depth.depthCompareOp = comparisons[rasterKey / CompareStride];
            if (material == static_cast<unsigned>(MaterialShader::Shadow) || depthOnly)
                blend.colorWriteMask = 0;
            blend.blendEnable = mode != 0;
            blend.srcColorBlendFactor = mode == static_cast<std::size_t>(Render::BlendMode::PremultipliedAlpha)
                ? VK_BLEND_FACTOR_ONE
                : VK_BLEND_FACTOR_SRC_ALPHA;
            blend.dstColorBlendFactor = mode == 3 ? VK_BLEND_FACTOR_ZERO
                : mode == 2                       ? VK_BLEND_FACTOR_ONE
                                                  : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.dstAlphaBlendFactor = blend.dstColorBlendFactor;
            const std::array blendAttachments{ blend, blend };
            if (pipelineIndex >= PipelinesPerTarget
                && hasNormals(static_cast<Render::TargetFormat>(pipelineIndex / PipelinesPerTarget - 1)))
            {
                blending.attachmentCount = 2;
                blending.pAttachments = blendAttachments.data();
            }
            result = VK_NULL_HANDLE;
            // mPipelineCache is internally synchronized (created without
            // VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT).
            return vkCreateGraphicsPipelines(mDevice, mPipelineCache, 1, &pipeline, nullptr, &result);
        }

        // Deterministic and bounded: the material/blend variants renderFrame
        // can select for each requested target (see its material choice and
        // warmPipelines), times the raster keys bakedRasterKey keeps.
        std::vector<std::size_t> VulkanBackend::precompileList(const Render::PrecompileRequest& request) const
        {
            using Render::BlendMode;
            constexpr std::array allBlends{ BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive,
                BlendMode::WeightedReplace, BlendMode::PremultipliedAlpha };
            // Matches the warm list: PBR materials never premultiply.
            constexpr std::array pbrBlends{ BlendMode::Opaque, BlendMode::Alpha, BlendMode::Additive,
                BlendMode::WeightedReplace };
            std::vector<std::size_t> result;
            const auto add = [&](std::size_t target, MaterialShader shader, BlendMode blend) {
                const auto base = target * PipelinesPerTarget + static_cast<std::size_t>(shader) * RasterKeys
                    + 4 * static_cast<std::size_t>(blend);
                if (mDynamicRaster)
                {
                    result.push_back(base);
                    return;
                }
                // Vulkan 1.1 fallback: cull, winding, depth test/write and
                // compare are baked in. Take the common subset: either cull
                // mode, source winding, opaque draws testing and writing depth,
                // blended ones testing (with or without writing), sky and
                // overlay without depth writes, and both depth directions.
                const bool opaque = blend == BlendMode::Opaque || blend == BlendMode::WeightedReplace;
                for (const std::size_t cull : { 0, 2 })
                    for (const std::size_t depth : { 0, 1, 2 })
                    {
                        const bool wanted
                            = shader == MaterialShader::Shadow || shader == MaterialShader::ShadowSolid ? depth == 2
                            : shader == MaterialShader::Overlay              ? depth == 0
                            : shader == MaterialShader::Sky                  ? depth != 2
                            : opaque                                         ? depth == 2
                                                                             : depth != 0;
                        if (!wanted)
                            continue;
                        for (const auto compare : { Render::AlphaCompare::LessEqual, Render::AlphaCompare::GreaterEqual })
                            result.push_back(
                                base + cull + DepthStride * depth + CompareStride * static_cast<std::size_t>(compare));
                    }
            };

            std::vector<Render::TargetFormat> formats = request.mTargets;
            if (formats.empty())
                for (std::size_t slot = 0; slot < TargetFormats; ++slot)
                    if (Render::targetHasDepth(static_cast<Render::TargetFormat>(slot)))
                        formats.push_back(static_cast<Render::TargetFormat>(slot));
            if (mOptions.mPbr)
                formats.push_back(Render::TargetFormat::ColorRGBA8); // PBR map baking
            formats.push_back(Render::TargetFormat::ColorRGBA16F); // Bloom
            std::sort(formats.begin(), formats.end());
            formats.erase(std::unique(formats.begin(), formats.end()), formats.end());
            std::vector<std::size_t> targets;
            if (mRenderPass)
                targets.push_back(0);
            for (const auto format : formats)
            {
                const auto slot = static_cast<std::size_t>(format);
                if (slot < TargetFormats && mTargetPasses[slot].mClear)
                    targets.push_back(slot + 1);
            }

            for (const auto target : targets)
            {
                const auto format = target ? static_cast<Render::TargetFormat>(target - 1) : Render::TargetFormat::Count;
                if (target && format == Render::TargetFormat::ShadowMap)
                {
                    // Every shadow-view draw is an opaque caster.
                    add(target, MaterialShader::Shadow, BlendMode::Opaque);
                    add(target, MaterialShader::ShadowSolid, BlendMode::Opaque);
                    continue;
                }
                if (target && !Render::targetHasDepth(format))
                {
                    for (const auto blend : allBlends)
                        add(target, MaterialShader::Distortion, blend);
                    if (format == Render::TargetFormat::ColorRGBA16F)
                        for (const auto blend :
                            { BlendMode::Opaque, BlendMode::Additive, BlendMode::PremultipliedAlpha })
                            add(target, MaterialShader::Bloom, blend);
                    if (mOptions.mPbr && format == Render::TargetFormat::ColorRGBA8)
                        for (const auto blend : pbrBlends)
                            add(target, MaterialShader::PbrBake, blend);
                    continue;
                }
                for (const auto shader : { MaterialShader::Surface, MaterialShader::SolidSurface,
                         MaterialShader::SurfaceShadowed, MaterialShader::SolidSurfaceShadowed, MaterialShader::Sky })
                    for (const auto blend : allBlends)
                        add(target, shader, blend);
                add(target, MaterialShader::Water, BlendMode::Alpha);
                add(target, MaterialShader::Rain, BlendMode::Alpha);
                add(target, MaterialShader::Rain, BlendMode::Additive);
                // The scene's depth pre-pass, in whichever of these targets hosts it.
                if (mDynamicRaster && mDepthPrepassEnabled && mGroupDraws && mOptions.mSortOpaqueDraws)
                {
                    add(target, MaterialShader::DepthOnly, BlendMode::Opaque);
                    add(target, MaterialShader::DepthOnly, BlendMode::WeightedReplace);
                    if (mBindless)
                        add(target, MaterialShader::DepthCutout, BlendMode::Opaque);
                    if (mOptions.mPbr && mOptions.mTerrainOccluders)
                        add(target, MaterialShader::DepthShell, BlendMode::Opaque);
                }
                else if (mDynamicRaster && mOptions.mAmbientOcclusion)
                    add(target, MaterialShader::DepthOnly, BlendMode::Opaque);
                if (mOptions.mPbr)
                    for (const auto shader : { MaterialShader::PbrSurface, MaterialShader::PbrSolidSurface,
                             MaterialShader::PbrSurfaceShadowed, MaterialShader::PbrSolidSurfaceShadowed })
                        for (const auto blend : pbrBlends)
                            add(target, shader, blend);
                // Groundcover: opaque, alpha-tested instanced surfaces.
                if (request.mGroundcover && mInfo.mInstancing)
                {
                    add(target, MaterialShader::InstancedSurface, BlendMode::Opaque);
                    add(target, MaterialShader::InstancedSurfaceShadowed, BlendMode::Opaque);
                    if (mBindless && mDynamicRaster && mDepthPrepassEnabled)
                        add(target, MaterialShader::InstancedDepthCutout, BlendMode::Opaque);
                    if (mOptions.mPbr)
                    {
                        add(target, MaterialShader::PbrInstancedSurface, BlendMode::Opaque);
                        add(target, MaterialShader::PbrInstancedSurfaceShadowed, BlendMode::Opaque);
                    }
                }
                // Overlay (interface) draws are window-only.
                if (!target)
                {
                    for (const auto blend : allBlends)
                        add(target, MaterialShader::Overlay, blend);
                    add(target, MaterialShader::Bloom, BlendMode::Additive);
                }
            }
            return result;
        }

        // Rendering owner thread. True once the job's pipeline is compiled
        // and can be published; false if this thread has taken the job over
        // (now or before), in which case the caller compiles it itself.
        bool VulkanBackend::awaitPrecompiled(PrecompileJobs& jobs, std::size_t job)
        {
            std::uint8_t state = PrecompileJobs::Pending;
            if (jobs.mStates[job].compare_exchange_strong(state, PrecompileJobs::Taken))
            {
                {
                    const std::lock_guard lock(jobs.mMutex);
                    ++jobs.mFinished;
                }
                jobs.mChanged.notify_all();
                jobs.mPublished[job] = true;
                return false;
            }
            if (state == PrecompileJobs::Taken)
                return false;
            std::unique_lock lock(jobs.mMutex);
            while (!jobs.mChanged.wait_for(lock, std::chrono::milliseconds(50),
                [&] { return jobs.mStates[job].load() == PrecompileJobs::Compiled; }))
            {
                lock.unlock();
                keepResponsive();
                lock.lock();
            }
            return true;
        }

        // Rendering owner thread, for a Compiled job.
        bool VulkanBackend::publishPrecompiled(PrecompileJobs& jobs, std::size_t job)
        {
            if (jobs.mPublished[job])
                return false;
            jobs.mPublished[job] = true;
            const auto pipeline = std::exchange(jobs.mResults[job], VK_NULL_HANDLE);
            auto& slot = mPipelines[jobs.mIndices[job]];
            if (jobs.mCodes[job] != VK_SUCCESS || !pipeline || slot)
            {
                jobs.mFailed += jobs.mCodes[job] != VK_SUCCESS || !pipeline;
                vkDestroyPipeline(mDevice, pipeline, nullptr);
                return false;
            }
            slot = pipeline;
            ++jobs.mCreated;
            return true;
        }

        bool VulkanBackend::takePrecompiled(std::size_t index)
        {
            auto& jobs = *mPrecompileJobs;
            const auto found = jobs.mJobOf.find(index);
            if (found == jobs.mJobOf.end() || !awaitPrecompiled(jobs, found->second))
                return false;
            // A failed job falls back to compiling here, which reports the error.
            return publishPrecompiled(jobs, found->second);
        }

        // Before window pipelines and render passes are destroyed: no worker
        // may still use the old window render pass.
        void VulkanBackend::settleWindowPrecompile()
        {
            if (!mPrecompileJobs)
                return;
            auto& jobs = *mPrecompileJobs;
            for (std::size_t job = 0; job < jobs.mIndices.size(); ++job)
                if (jobs.mIndices[job] < PipelinesPerTarget && awaitPrecompiled(jobs, job))
                    publishPrecompiled(jobs, job); // destroyed with the other window pipelines
        }

        Render::PrecompileResult VulkanBackend::precompile(
            const Render::PrecompileRequest& request, const Render::PrecompileProgress& progress)
        {
            Render::PrecompileResult result;
            if (mPrecompileJobs || mFailed || !mDevice)
                return result;
            // Warm-ups resume afterwards, even after a failure.
            struct Finish
            {
                bool& mDone;
                ~Finish() { mDone = true; }
            } finish{ mPrecompiled };
            const auto start = std::chrono::steady_clock::now();
            // Window pipelines need the surface format.
            if (!mSwapchain)
                createSwapchain();
            ensureMaterialModules(false);
            if (mOptions.mPbr)
                ensureMaterialModules(true);
            if (request.mGroundcover && mInfo.mInstancing)
            {
                ensureInstancedModule(false);
                if (mOptions.mPbr)
                    ensureInstancedModule(true);
                if (!mInstanceCull)
                    mInstanceCull = std::make_unique<InstanceCullPipeline>(mDevice);
                mInstanceCull->ensure(mPipelineCache, FramesInFlight,
                    [&] { return readShader(mOptions.mShaderPath / "cullinstances.comp.spv"); });
            }

            auto jobs = std::make_shared<PrecompileJobs>();
            const auto list = precompileList(request);
            for (const auto index : list)
                if (!mPipelines[index])
                    jobs->mIndices.push_back(index);
            const std::size_t count = jobs->mIndices.size();
            jobs->mPasses.reserve(count);
            for (std::size_t job = 0; job < count; ++job)
            {
                jobs->mPasses.push_back(materialPass(jobs->mIndices[job]));
                jobs->mJobOf.emplace(jobs->mIndices[job], job);
            }
            jobs->mResults.assign(count, VK_NULL_HANDLE);
            jobs->mCodes.assign(count, VK_SUCCESS);
            jobs->mStates = std::make_unique<std::atomic<std::uint8_t>[]>(count);
            for (std::size_t job = 0; job < count; ++job)
                jobs->mStates[job].store(PrecompileJobs::Pending);
            jobs->mPublished.assign(count, false);

            const std::size_t computeTotal = std::size_t{ request.mOcclusion } + std::size_t{ request.mSkinning }
                + std::size_t{ request.mClusteredLights };
            std::size_t upscalerTotal = 0;
#ifdef OPENMW_VULKAN_FSR
            const VkExtent2D upscaleRender{ request.mUpscaleWidth, request.mUpscaleHeight };
            const bool frameGeneration = request.mFrameGeneration && mInfo.mFrameGeneration;
            if (upscaleRender.width && upscaleRender.height && mInfo.mUpscaling && mSwapchain
                && upscaleRender.width <= mExtent.width && upscaleRender.height <= mExtent.height)
                upscalerTotal = frameGeneration ? 3 : 1; // upscaler, optical flow, interpolation
#endif
            const std::size_t existing = list.size() - count;
            const std::size_t total = list.size() + computeTotal + upscalerTotal;
            std::size_t computeDone = 0, upscalerDone = 0, computeCreated = 0, upscalerCreated = 0;

            const unsigned hardware = std::thread::hardware_concurrency();
            const auto threads = static_cast<unsigned>(
                std::min<std::size_t>(count, std::clamp(hardware > 1 ? hardware - 1 : 1u, 1u, 8u)));
            std::vector<std::jthread> workers;
            mPrecompileJobs = jobs;
            // Also on exceptions (including from progress): stop handing out
            // jobs, join, and keep whatever compiled.
            struct Stop
            {
                VulkanBackend& mBackend;
                PrecompileJobs& mJobs;
                std::vector<std::jthread>& mWorkers;
                ~Stop()
                {
                    mJobs.mNext.store(mJobs.mIndices.size());
                    mWorkers.clear();
                    for (std::size_t job = 0; job < mJobs.mIndices.size(); ++job)
                        if (mJobs.mStates[job].load() == PrecompileJobs::Compiled)
                            mBackend.publishPrecompiled(mJobs, job);
                    mBackend.mPrecompileJobs.reset();
                }
            } stop{ *this, *jobs, workers };
            workers.reserve(threads);
            for (unsigned i = 0; i < threads; ++i)
                workers.emplace_back([this, jobs] {
                    const auto size = jobs->mIndices.size();
                    for (;;)
                    {
                        const auto job = jobs->mNext.fetch_add(1);
                        if (job >= size)
                            return;
                        std::uint8_t state = PrecompileJobs::Pending;
                        if (!jobs->mStates[job].compare_exchange_strong(state, PrecompileJobs::Compiling))
                            continue; // taken over by the rendering thread
                        VkPipeline pipeline = VK_NULL_HANDLE;
                        const auto code = compileMaterialPipeline(jobs->mIndices[job], jobs->mPasses[job], pipeline);
                        {
                            const std::lock_guard lock(jobs->mMutex);
                            jobs->mResults[job] = pipeline;
                            jobs->mCodes[job] = code;
                            jobs->mStates[job].store(PrecompileJobs::Compiled);
                            ++jobs->mFinished;
                        }
                        jobs->mChanged.notify_all();
                    }
                });

            const auto publishReady = [&] {
                for (std::size_t job = 0; job < count; ++job)
                    if (!jobs->mPublished[job] && jobs->mStates[job].load() == PrecompileJobs::Compiled)
                        publishPrecompiled(*jobs, job);
            };
            const auto report = [&] {
                publishReady();
                keepResponsive();
                if (!progress)
                    return;
                std::size_t finished = 0;
                {
                    const std::lock_guard lock(jobs->mMutex);
                    finished = jobs->mFinished;
                }
                progress(existing + finished + computeDone + upscalerDone, total);
            };
            report();

            // Compute pipelines on this thread meanwhile; they share the
            // internally synchronized pipeline cache with the workers.
            if (request.mOcclusion)
            {
                const bool had = mOcclusion.mPipeline;
                ensureOcclusionPipeline();
                computeCreated += !had && mOcclusion.mPipeline;
                ++computeDone;
                report();
            }
            if (request.mSkinning)
            {
                const bool had = mSkinning && mSkinning->mPipeline;
                supportsSkinning();
                computeCreated += !had && mSkinning && mSkinning->mPipeline;
                ++computeDone;
                report();
            }
            if (request.mClusteredLights)
            {
                if (!mClusterPipeline)
                    mClusterPipeline = std::make_unique<ClusterPipeline>(mDevice);
                const bool had = mClusterPipeline->ready();
                mClusterPipeline->ensure(mPipelineCache, FramesInFlight,
                    [&] { return readShader(mOptions.mShaderPath / "clusterlights.comp.spv"); });
                computeCreated += !had && mClusterPipeline->ready();
                ++computeDone;
                report();
            }

            for (;;)
            {
                {
                    std::unique_lock lock(jobs->mMutex);
                    if (jobs->mFinished == count)
                        break;
                    const auto seen = jobs->mFinished;
                    jobs->mChanged.wait_for(
                        lock, std::chrono::milliseconds(50), [&] { return jobs->mFinished != seen; });
                }
                report();
            }
            jobs->mNext.store(count);
            workers.clear();
            publishReady();

#ifdef OPENMW_VULKAN_FSR
            if (upscalerTotal)
            {
                // The first frame's contexts: ensureUpscaler then finds them.
                report();
                const auto& u = mUpscaler;
                const bool had = u.mContext && u.mRender.width == upscaleRender.width
                    && u.mRender.height == upscaleRender.height && u.mDisplay.width == mExtent.width
                    && u.mDisplay.height == mExtent.height && static_cast<bool>(u.mInterpolation) == frameGeneration;
                if (ensureUpscaler(upscaleRender, mExtent, frameGeneration) && !had)
                    upscalerCreated = upscalerTotal;
                upscalerDone = upscalerTotal;
            }
#endif
            report();

            // Persist now: the next start is fast even if this session crashes.
            savePipelineCache();
            mLastCacheSave = std::chrono::steady_clock::now();
            mPipelinesSinceSave = 0;

            result.mTotal = total;
            result.mGraphics = list.size();
            result.mCompute = computeTotal;
            result.mUpscaler = upscalerTotal;
            result.mCreated = jobs->mCreated + computeCreated + upscalerCreated;
            result.mThreads = threads;
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            std::fprintf(stderr,
                "Vulkan precompile: %zu graphics (%zu new, %zu failed), %zu compute, %zu FSR, %u threads, %lld ms\n",
                list.size(), jobs->mCreated, jobs->mFailed, computeTotal, upscalerTotal, threads,
                static_cast<long long>(elapsed.count()));
            return result;
        }

        bool VulkanBackend::groupCompatible(const PreparedDraw& first, const PreparedDraw& next) const
        {
            // Everything bound or pushed once per group must match. A depth
            // clear, the first water draw (depth snapshot, set 3 change) and the
            // first terrain-blended draw (terrain snapshot) start a new group.
            // A hardware-instanced draw is always a command of its own: its
            // instance count and vertex streams belong to that draw alone.
            return !first.alone() && !next.alone() && next.mPipeline == first.mPipeline
                && next.mRasterKey == first.mRasterKey
                && next.mDepthBias == first.mDepthBias && next.mFog == first.mFog
                && next.mDataDescriptor == first.mDataDescriptor && next.mPbrDescriptor == first.mPbrDescriptor
                && next.mLegacyDescriptor == first.mLegacyDescriptor
                && next.mTerrainBlend == first.mTerrainBlend && next.mWater == first.mWater
                && !next.mClearDepthBefore && next.mVertexBuffer == first.mVertexBuffer
                && next.mVertexBinding == first.mVertexBinding && next.mIndexBuffer == first.mIndexBuffer
                && next.mIndexBinding == first.mIndexBinding && next.mIndexType == first.mIndexType
                && (mBindless || (next.mTexture == first.mTexture && next.mMask == first.mMask));
        }

        void VulkanBackend::sortOpaqueRuns(std::span<std::uint32_t> order, bool depthAttachment)
        {
            mOpaqueRuns.clear();
            // Without depth testing, draw order decides visibility.
            if (!depthAttachment)
                return;
            // Opaque, depth-tested and depth-writing ordinary surfaces resolve
            // visibility by depth alone (up to exact depth ties), so they may
            // be reordered among themselves. Every other draw is a boundary.
            const auto reorderable = [](const PreparedDraw& draw) {
                const auto blend = (draw.mRasterKey / 4) % BlendCount;
                const auto depthMode = (draw.mRasterKey / DepthStride) % 3;
                const auto compare = static_cast<Render::AlphaCompare>(draw.mRasterKey / CompareStride);
                const auto material = static_cast<MaterialShader>((draw.mPipeline % PipelinesPerTarget) / RasterKeys);
                const bool ordered = compare == Render::AlphaCompare::Less
                    || compare == Render::AlphaCompare::LessEqual || compare == Render::AlphaCompare::Greater
                    || compare == Render::AlphaCompare::GreaterEqual;
                // The first terrain layer uses a destination-zero blend and
                // writes opaque depth/colour: it is reorderable like other
                // solid surfaces, which also lets its early depth pass and the
                // terrain occluder shell precede the terrain run.
                const bool terrainBase = draw.mTerrainLayer
                    && blend == static_cast<std::size_t>(Render::BlendMode::WeightedReplace) && isSolidSurface(material);
                return (blend == static_cast<std::size_t>(Render::BlendMode::Opaque) || terrainBase) && depthMode == 2
                    && ordered && !draw.mClearDepthBefore && !draw.mWater && !draw.mEffectDepthReplay
                    && material != MaterialShader::Water
                    && material != MaterialShader::Sky && material != MaterialShader::Distortion
                    && material != MaterialShader::Overlay && material != MaterialShader::PbrBake;
            };
            const auto mix = [](std::uint64_t hash, std::uint64_t value) {
                hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
                return hash;
            };
            for (std::size_t begin = 0; begin < order.size();)
            {
                const auto& head = mPrepared[order[begin]];
                if (!reorderable(head))
                {
                    ++begin;
                    continue;
                }
                // Runs also end where terrain blending starts, so the terrain
                // snapshot still sees exactly the draws that preceded it.
                std::size_t end = begin + 1;
                while (end < order.size() && reorderable(mPrepared[order[end]])
                    && mPrepared[order[end]].mTerrainBlend == head.mTerrainBlend)
                    ++end;
                mOpaqueRuns.push_back(
                    { static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(end), head.mTerrainBlend });
                if (end - begin > 2)
                {
                    // Draws that groupCompatible would merge form a group. It
                    // is an equivalence on a run (no member clears depth), so
                    // dense group numbers replace wide state keys: the sort
                    // can never disagree with merging. Instanced draws merge
                    // with nothing; each is a group of its own.
                    const std::size_t count = end - begin;
                    mSortRecords.clear();
                    mSortGroups.clear();
                    mSortTable.assign(std::bit_ceil(count * 2), 0u);
                    const std::size_t mask = mSortTable.size() - 1;
                    std::uint32_t last = ~std::uint32_t{ 0 };
                    for (std::size_t i = begin; i < end; ++i)
                    {
                        const auto index = order[i];
                        const auto& draw = mPrepared[index];
                        std::uint32_t group = last;
                        if (draw.alone())
                        {
                            group = static_cast<std::uint32_t>(mSortGroups.size());
                            mSortGroups.push_back({ index, draw.mSortDepth });
                        }
                        // Consecutive draws usually share a group.
                        else if (last == ~std::uint32_t{ 0 }
                            || !groupCompatible(mPrepared[mSortGroups[last].mRepresentative], draw))
                        {
                            std::uint64_t hash = mix(draw.mPipeline, draw.mRasterKey);
                            hash = mix(hash, handleBits(draw.mDataDescriptor));
                            hash = mix(hash, handleBits(draw.mPbrDescriptor));
                            hash = mix(hash, handleBits(draw.mLegacyDescriptor));
                            hash = mix(hash, handleBits(draw.mVertexBuffer));
                            hash = mix(hash, handleBits(draw.mIndexBuffer));
                            if (!mBindless)
                                hash = mix(hash, handleBits(draw.mTexture));
                            hash ^= hash >> 29;
                            hash *= 0xbf58476d1ce4e5b9ull;
                            hash ^= hash >> 32;
                            std::size_t slot = hash & mask;
                            for (;; slot = (slot + 1) & mask)
                            {
                                if (!mSortTable[slot])
                                {
                                    group = static_cast<std::uint32_t>(mSortGroups.size());
                                    mSortGroups.push_back({ index, draw.mSortDepth });
                                    mSortTable[slot] = group + 1;
                                    break;
                                }
                                const auto candidate = mSortTable[slot] - 1;
                                if (groupCompatible(mPrepared[mSortGroups[candidate].mRepresentative], draw))
                                {
                                    group = candidate;
                                    break;
                                }
                            }
                        }
                        if (!draw.alone())
                            last = group;
                        auto& entry = mSortGroups[group];
                        entry.mNearest = std::min(entry.mNearest, draw.mSortDepth);
                        mSortRecords.push_back({ draw.mSortDepth, index, group });
                    }
                    // Groups nearest first, and each group's draws front to
                    // back: hidden fragments then fail the depth test instead
                    // of being shaded. First appearance breaks ties.
                    mSortRank.resize(mSortGroups.size());
                    std::iota(mSortRank.begin(), mSortRank.end(), 0u);
                    std::sort(mSortRank.begin(), mSortRank.end(), [&](std::uint32_t left, std::uint32_t right) {
                        const auto& a = mSortGroups[left];
                        const auto& b = mSortGroups[right];
                        return a.mNearest != b.mNearest ? a.mNearest < b.mNearest
                                                        : a.mRepresentative < b.mRepresentative;
                    });
                    // mNearest is done with: reuse it as the group's rank.
                    for (std::uint32_t rank = 0; rank < mSortRank.size(); ++rank)
                        mSortGroups[mSortRank[rank]].mNearest = rank;
                    for (auto& record : mSortRecords)
                        record.mKey |= std::uint64_t{ mSortGroups[record.mGroup].mNearest } << 32;
                    std::sort(mSortRecords.begin(), mSortRecords.end(),
                        [](const SortRecord& left, const SortRecord& right) {
                            return left.mKey != right.mKey ? left.mKey < right.mKey : left.mIndex < right.mIndex;
                        });
                    for (std::size_t i = begin; i < end; ++i)
                        order[i] = mSortRecords[i - begin].mIndex;
                }
                begin = end;
            }
        }

        // Depth pre-pass groups of the pass whose order was just sorted: each
        // covers adjacent reorderable runs and is drawn depth-only before its
        // first member is shaded. A run that starts terrain blending starts a
        // new group: the terrain snapshot taken before its first draw must not
        // contain depth of the statics that blend into it.
        void VulkanBackend::groupPrepasses(std::span<const std::uint32_t> order)
        {
            mPrepassGroups.clear();
            for (std::size_t run = 0; run < mOpaqueRuns.size();)
            {
                const auto begin = mOpaqueRuns[run].mBegin;
                auto end = mOpaqueRuns[run].mEnd;
                ++run;
                while (run < mOpaqueRuns.size() && mOpaqueRuns[run].mBegin == end && !mOpaqueRuns[run].mTerrainBlend)
                    end = mOpaqueRuns[run++].mEnd;
                std::size_t members = 0;
                for (auto position = begin; position < end && members < PrepassMinimumDraws; ++position)
                    members += mPrepared[order[position]].mPrepass;
                if (members >= PrepassMinimumDraws)
                    mPrepassGroups.emplace_back(begin, end);
            }
        }

        void VulkanBackend::retainGeometry(Frame& frame, const std::shared_ptr<GeometryBuffer>& buffer)
        {
            if (buffer->mLastSubmission != mSubmission)
            {
                frame.mResources.push_back(buffer);
                buffer->mLastSubmission = mSubmission;
            }
        }

        // Chooses the instanced draws whose placements the GPU sorts out, and
        // makes room for what is left of them.
        void VulkanBackend::prepareInstanceCulling(Frame& frame)
        {
            mInstanceCullItems.clear();
            mInstanceCullCommands.clear();
            std::size_t visible = 0;
            std::vector<VkBuffer> pages;
            for (std::size_t i = 0; i < mFrameDraws.size(); ++i)
            {
                const auto& draw = *mFrameDraws[i];
                auto& prepared = mPrepared[i];
                if (!prepared.mInstanceCount || !draw.mGroundcover || !draw.mGroundcover->mCullInstances)
                    continue;
                if (!mInstanceCull)
                    mInstanceCull = std::make_unique<InstanceCullPipeline>(mDevice);
                if (!mInstanceCull->ensure(mPipelineCache, FramesInFlight,
                        [&] { return readShader(mOptions.mShaderPath / "cullinstances.comp.spv"); }))
                    return;
                auto job = prepareInstanceCull(draw, prepared.mInstanceSet->mBounds);
                const auto row = prepared.mInstanceBinding / 16;
                // All of a page is bound: it must not be larger than a binding may be.
                if (!job || (visible + prepared.mInstanceCount) * sizeof(Render::MeshInstance)
                        > mProperties.limits.maxStorageBufferRange
                    || prepared.mInstanceBinding + VkDeviceSize{ prepared.mInstanceCount } * sizeof(Render::MeshInstance)
                        > mProperties.limits.maxStorageBufferRange
                    || prepared.mInstanceBinding % 16 != 0
                    || (prepared.mInstanceCount + 63) / 64 > mProperties.limits.maxComputeWorkGroupCount[0])
                    continue;
                if (std::find(pages.begin(), pages.end(), prepared.mInstanceBuffer) == pages.end())
                {
                    if (pages.size() == InstanceCullPipeline::MaxPages)
                        continue;
                    pages.push_back(prepared.mInstanceBuffer);
                }
                prepared.mInstanceCommand = static_cast<std::uint32_t>(mInstanceCullCommands.size());
                prepared.mVisibleFirst = static_cast<std::uint32_t>(visible);
                job->mRange = { static_cast<std::uint32_t>(row), prepared.mInstanceCount,
                    static_cast<std::uint32_t>(visible * 3), *prepared.mInstanceCommand };
                mInstanceCullItems.push_back({ *job, prepared.mInstanceBuffer });
                mInstanceCullCommands.push_back(
                    { prepared.mIndexCount, 0, prepared.mFirstIndex, prepared.mBaseVertex, 0 });
                visible += prepared.mInstanceCount;
            }
            if (visible > frame.mVisibleInstanceCapacity)
            {
                const auto capacity
                    = std::max(visible, std::max(std::size_t{ 4096 }, frame.mVisibleInstanceCapacity * 3 / 2));
                frame.mVisibleInstances = createBuffer(capacity * sizeof(Render::MeshInstance),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, MemoryKind::Geometry);
                frame.mVisibleInstanceCapacity = capacity;
            }
            if (mInstanceCullCommands.size() > frame.mInstanceCommandCapacity)
            {
                const auto capacity = std::max(
                    mInstanceCullCommands.size(), std::max(std::size_t{ 256 }, frame.mInstanceCommandCapacity * 2));
                frame.mInstanceCommands = createBuffer(capacity * sizeof(VkDrawIndexedIndirectCommand),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
                        | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    MemoryKind::Geometry);
                frame.mInstanceCommandCapacity = capacity;
            }
        }

        // The commands of the frame's sets of shadow casters, one for each caster
        // and draw: those left out get no instances.
        void VulkanBackend::prepareCasterCulling(Frame& frame, std::size_t casters)
        {
            mCasterCullItems.clear();
            if (!casters)
                return;
            if (!mCasterCull)
                mCasterCull = std::make_unique<InstanceCullPipeline>(mDevice);
            const bool ready = mCasterCull->ensure(mPipelineCache, FramesInFlight,
                [&] { return readShader(mOptions.mShaderPath / "cullcasters.comp.spv"); });
            std::vector<VkBuffer> pages;
            for (std::size_t i = 0; i < mFrameDraws.size(); ++i)
            {
                auto& prepared = mPrepared[i];
                if (!prepared.mCasters)
                    continue;
                const auto& records = *prepared.mCasters->mRecords;
                const auto buffer = records.mBuffer->mRange.page().mBuffer;
                if (std::find(pages.begin(), pages.end(), buffer) == pages.end())
                    pages.push_back(buffer);
                if (!ready || pages.size() > InstanceCullPipeline::MaxPages)
                    throw std::runtime_error("Vulkan shadow caster sets cannot be drawn");
                CasterCullJob job;
                job.mClipFromSet = mFrameDraws[i]->mClipFromModel;
                job.mRange = { static_cast<std::uint32_t>(records.mBuffer->mRange.offset() / 16), records.mCount,
                    static_cast<std::uint32_t>(mFrameDraws.size() + prepared.mCasterFirst), prepared.mCasterFirst };
                job.mMinimum = mFrameDraws[i]->mCasterMinimum;
                mCasterCullItems.emplace_back(job, buffer);
            }
            if (casters > frame.mCasterCommandCapacity)
            {
                const auto capacity
                    = std::max(casters, std::max(std::size_t{ 4096 }, frame.mCasterCommandCapacity * 3 / 2));
                frame.mCasterCommands = createBuffer(capacity * sizeof(VkDrawIndexedIndirectCommand),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, MemoryKind::Geometry);
                frame.mCasterCommandCapacity = capacity;
            }
        }

        void VulkanBackend::recordUploads(Frame& frame, VkDeviceSize instanceBytes, VkDeviceSize lightBytes)
        {
            bool copiedBuffers = instanceBytes != 0 || lightBytes != 0;
            // Writable geometry versions have no outstanding GPU readers.
            // Only order transfer writes before copies (including preserved tails),
            // allowing uploads to overlap unrelated vertex/index reads.
            auto before = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            before.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                &before, 0, nullptr, 0, nullptr);
            if (instanceBytes)
            {
                const VkBufferCopy copy{ 0, 0, instanceBytes };
                vkCmdCopyBuffer(frame.mCommands, frame.mInstanceUpload->mBuffer, frame.mInstances->mBuffer, 1, &copy);
            }
            if (lightBytes)
            {
                const VkBufferCopy copy{ 0, 0, lightBytes };
                vkCmdCopyBuffer(frame.mCommands, frame.mLightUpload->mBuffer, frame.mLights->mBuffer, 1, &copy);
            }
            Render::reserveFor(frame.mUploads, frame.mUploads.size() + mPendingUploads.size());
            Render::reserveFor(frame.mResources, frame.mResources.size() + mPendingUploads.size() * 3);
            for (auto& upload : mPendingUploads)
            {
                if (!upload.mStaging && !upload.mImage)
                    continue;
                if (upload.mMesh)
                {
                    (upload.mIndices ? upload.mMesh->mIndexUpload : upload.mMesh->mVertexUpload).reset();
                    const auto& version
                        = (upload.mIndices ? upload.mMesh->mIndices : upload.mMesh->mVertices).current();
                    const auto& destination = version->mRange;
                    if (upload.mPreserve)
                    {
                        const auto& source = upload.mPreserve->mRange;
                        const auto capacity = upload.mIndices ? upload.mMesh->mIndexBytes : upload.mMesh->mVertexBytes;
                        if (upload.mSize < capacity)
                        {
                            const VkBufferCopy tail{ source.offset() + upload.mSize,
                                destination.offset() + upload.mSize, capacity - upload.mSize };
                            vkCmdCopyBuffer(
                                frame.mCommands, source.page().mBuffer, destination.page().mBuffer, 1, &tail);
                        }
                        retainGeometry(frame, upload.mPreserve);
                    }
                    retainGeometry(frame, version);
                    const VkBufferCopy copy{ upload.mStaging.mOffset, destination.offset(), upload.mSize };
                    vkCmdCopyBuffer(
                        frame.mCommands, upload.mStaging.mPage->mBuffer, destination.page().mBuffer, 1, &copy);
                    if (upload.mMesh->mLastSubmission != mSubmission)
                    {
                        frame.mResources.push_back(upload.mMesh);
                        upload.mMesh->mLastSubmission = mSubmission;
                    }
                    copiedBuffers = true;
                }
                else if (upload.mInstances)
                {
                    upload.mInstances->mUpload.reset();
                    const auto& destination = upload.mInstances->mBuffer->mRange;
                    retainGeometry(frame, upload.mInstances->mBuffer);
                    const VkBufferCopy copy{ upload.mStaging.mOffset, destination.offset(), upload.mSize };
                    vkCmdCopyBuffer(
                        frame.mCommands, upload.mStaging.mPage->mBuffer, destination.page().mBuffer, 1, &copy);
                    copiedBuffers = true;
                }
                else
                {
                    upload.mImage->mUpload.reset();
                    auto& image = *upload.mImage;
                    image.mWriter = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    image.mVisible = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                    auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.image = image.mImage;
                    barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, image.mMipLevels, 0, 1 };
                    vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                    if (image.mTarget || !upload.mStaging)
                    {
                        const VkClearColorValue clear{};
                        vkCmdClearColorImage(frame.mCommands, image.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            &clear, 1, &barrier.subresourceRange);
                    }
                    else
                        vkCmdCopyBufferToImage(frame.mCommands, upload.mStaging.mPage->mBuffer, image.mImage,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            static_cast<std::uint32_t>(upload.mImageCopies.size()), upload.mImageCopies.data());
                    std::int32_t mipWidth = static_cast<std::int32_t>(image.mWidth);
                    std::int32_t mipHeight = static_cast<std::int32_t>(image.mHeight);
                    for (std::uint32_t level = 1; upload.mGenerateMipmaps && level < image.mMipLevels; ++level)
                    {
                        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        barrier.subresourceRange.baseMipLevel = level - 1;
                        barrier.subresourceRange.levelCount = 1;
                        vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                        VkImageBlit blit{};
                        blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
                        blit.srcOffsets[1] = { mipWidth, mipHeight, 1 };
                        mipWidth = std::max(1, mipWidth / 2);
                        mipHeight = std::max(1, mipHeight / 2);
                        blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
                        blit.dstOffsets[1] = { mipWidth, mipHeight, 1 };
                        vkCmdBlitImage(frame.mCommands, image.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            image.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                    }
                    if (upload.mGenerateMipmaps && image.mMipLevels > 1)
                    {
                        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        barrier.subresourceRange.baseMipLevel = 0;
                        barrier.subresourceRange.levelCount = image.mMipLevels - 1;
                        vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT), 0, 0,
                            nullptr, 0, nullptr, 1, &barrier);
                    }
                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    barrier.subresourceRange.baseMipLevel = upload.mGenerateMipmaps ? image.mMipLevels - 1 : 0;
                    barrier.subresourceRange.levelCount = upload.mGenerateMipmaps ? 1 : image.mMipLevels;
                    vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT), 0, 0, nullptr, 0,
                        nullptr, 1, &barrier);
                    frame.mResources.push_back(upload.mImage);
                }
                if (upload.mStaging && upload.mStaging.mPage->mLastUploadSubmission != mSubmission)
                {
                    frame.mUploads.push_back(upload.mStaging.mPage);
                    upload.mStaging.mPage->mLastUploadSubmission = mSubmission;
                }
            }
            mPendingUploads.clear();
            if (copiedBuffers)
            {
                auto barrier = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
                barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                barrier.dstAccessMask
                    = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
                        | (mOptions.mPbr ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0),
                    0, 1, &barrier, 0, nullptr, 0, nullptr);
            }
        }

        void VulkanBackend::recordCapture(VkCommandBuffer commands, std::uint32_t imageIndex)
        {
            if (!mCaptureSupported)
                throw std::runtime_error("This Vulkan surface does not support screenshot readback");
            mReadback = createBuffer(
                VkDeviceSize(mExtent.width) * mExtent.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryKind::Upload);
            auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = mSwapchainImages[imageIndex];
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
            VkBufferImageCopy region{};
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { mExtent.width, mExtent.height, 1 };
            vkCmdCopyImageToBuffer(
                commands, barrier.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mReadback->mBuffer, 1, &region);
            // GUI rendering follows scene-only capture in the same submission.
            // Its color load/writes must wait for the transfer read to finish.
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            vkCmdPipelineBarrier(commands,
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
            auto host = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0,
                nullptr, 0, nullptr);
        }

        Render::CapturedImage VulkanBackend::takeCapture()
        {
            if (!mCaptureFrame)
                return {};
            const auto result = vkWaitForFences(mDevice, 1, &mFrames[*mCaptureFrame].mFence, VK_TRUE, 2'000'000'000);
            check(result, "Wait for Vulkan screenshot readback");
            Render::CapturedImage image;
            image.mWidth = mCaptureExtent.width;
            image.mHeight = mCaptureExtent.height;
            image.mRgba.resize(std::size_t(image.mWidth) * image.mHeight * 4);
            std::memcpy(image.mRgba.data(), mReadback->mMemory.mapped(), image.mRgba.size());
            if (mCaptureFormat == VK_FORMAT_B8G8R8A8_UNORM || mCaptureFormat == VK_FORMAT_B8G8R8A8_SRGB)
                for (std::size_t i = 0; i < image.mRgba.size(); i += 4)
                    std::swap(image.mRgba[i], image.mRgba[i + 2]);
            // The window is opaque; its alpha carries no picture (over the
            // physical sky it is the sky's openness), so screenshots are too.
            for (std::size_t i = 3; i < image.mRgba.size(); i += 4)
                image.mRgba[i] = std::byte{ 255 };
            mCaptureFrame.reset();
            mReadback.reset();
            return image;
        }

        bool VulkanBackend::render(std::span<const Render::Draw> draws, const std::array<float, 4>& clearColor)
        {
            const Render::Pass pass{ draws, {}, clearColor, true, {} };
            return renderPasses({ &pass, 1 });
        }

        bool VulkanBackend::renderPasses(std::span<const Render::Pass> passes)
        {
            if (mFailed)
                throw std::runtime_error("Vulkan renderer cannot continue after submission failure");
            try
            {
                return renderFrame(passes);
            }
            catch (...)
            {
                // A failure after acquisition/recording may have consumed
                // upload work or left binary semaphores signaled. Require
                // orderly backend destruction instead of retrying that state.
                mFailed = true;
                throw;
            }
        }

        namespace
        {
            // Lit PBR draws convert up to seven colours each from sRGB (three
            // powf per colour); most are frame-wide (sun) or shared by many
            // draws. A small direct-mapped memo of exact inputs gives
            // bit-identical results without repeating the powf calls.
            struct SrgbMemo
            {
                struct Entry
                {
                    std::array<float, 4> mInput{};
                    std::array<float, 4> mOutput{};
                    bool mValid = false;
                };
                std::array<Entry, 64> mEntries{};
                std::array<float, 4> operator()(const std::array<float, 4>& color)
                {
                    std::array<std::uint32_t, 4> bits;
                    std::memcpy(bits.data(), color.data(), sizeof(bits));
                    std::uint32_t hash = bits[0] * 0x9e3779b1u ^ bits[1] * 0x85ebca77u ^ bits[2] * 0xc2b2ae3du;
                    auto& entry = mEntries[(hash ^ (hash >> 15)) & 63];
                    if (!entry.mValid || std::memcmp(entry.mInput.data(), color.data(), sizeof(bits)) != 0)
                    {
                        entry.mInput = color;
                        entry.mOutput = Render::linearRgbFromSrgb(color);
                        entry.mValid = true;
                    }
                    return entry.mOutput;
                }
            };
        }

        bool VulkanBackend::renderFrame(std::span<const Render::Pass> passes)
        {
            SrgbMemo srgbMemo;
            mFrameDraws.clear();
            mShadowDescriptors.beginFrame();
            mFramePbrDescriptors.beginFrame();
            mFrameLegacyDescriptors.beginFrame();
            mPreparedPasses.clear();
            for (const auto& pass : passes)
            {
                std::shared_ptr<Image> target;
                if (pass.mTarget)
                {
                    target = mTextures.get(pass.mTarget, "Invalid or expired Vulkan render target handle");
                    if (!target->mTarget)
                        throw std::invalid_argument("Render pass texture is not a framebuffer target");
                }
                mPreparedPasses.push_back(
                    { mFrameDraws.size(), pass.mDraws.size(), target, pass.mClearColor, pass.mClear, pass.mViewport });
                mPreparedPasses.back().mPreserveWorldDepth = pass.mPreserveWorldDepth;
                mPreparedPasses.back().mGenerateMipmaps = pass.mGenerateMipmaps;
                mPreparedPasses.back().mEffectBlend = pass.mEffectBlend;
                mPreparedPasses.back().mDiscardDepthAfter = pass.mDiscardDepthAfter;
                mPreparedPasses.back().mGui = pass.mGui;
                if (pass.mGenerateMipmaps && (!target || target->mDepth))
                    throw std::invalid_argument("Mip generation requires a color-only render target");
                mPreparedPasses.back().mOverwrite = pass.mOverwrite;
                mPreparedPasses.back().mReversedDepth = pass.mReversedDepth;
                mPreparedPasses.back().mRain = pass.mRain != nullptr;
                mPreparedPasses.back().mTerrainSnapshot = pass.mTerrainSnapshot && !pass.mEffect;
                // The pre-pass draws through the dynamic raster state of one
                // pipeline, and follows the opaque sort's runs.
                mPreparedPasses.back().mDepthPrepass = pass.mDepthPrepass && !pass.mEffect && mDepthPrepassEnabled
                    && mDynamicRaster && mGroupDraws && mOptions.mSortOpaqueDraws && (!target || target->mDepth);
                mPreparedPasses.back().mCutoutPrepass
                    = mPreparedPasses.back().mDepthPrepass && pass.mCutoutPrepass && mBindless;
                mPreparedPasses.back().mGrassPrepass = pass.mGrassPrepass;
                mPreparedPasses.back().mOcclusionTag = pass.mEffect ? 0 : pass.mOcclusionTag;
                mPreparedPasses.back().mCategoryTimings = pass.mCategoryTimings && !pass.mEffect && mDiagnostics;
                mPreparedPasses.back().mBloomSources = pass.mBloomSources;
                mPreparedPasses.back().mBloomDepth = pass.mBloomDepth;
                if (pass.mOverwrite && (!pass.mEffect || pass.mEffectBlend.mEnabled || (target && target->mDepth)))
                    throw std::invalid_argument("Only color-only fullscreen effects can overwrite a target");
                Render::reserveFor(mFrameDraws, mFrameDraws.size() + pass.mDraws.size());
                for (const auto& draw : pass.mDraws)
                {
                    mFrameDraws.push_back(&draw);
                    mPreparedPasses.back().mWater |= draw.mWater;
                    mPreparedPasses.back().mWaterColor
                        |= draw.mWater && (draw.mScreenSpaceReflection || draw.mRefraction);
                }
            }
            if (passes.empty()
                || std::none_of(passes.begin(), passes.end(), [](const auto& pass) { return !pass.mTarget; }))
                throw std::invalid_argument("A presented Vulkan frame requires a window pass");
            // Clustered lighting: the first set wins; passes sharing it use the grid.
            mClusterSet = nullptr;
            mClusterFrame.reset();
            // Frame light buffers only exist for frames with draws.
            for (const auto& pass : passes)
                if (pass.mClusteredLights && !pass.mEffect && !mFrameDraws.empty())
                {
                    mClusterSet = pass.mClusteredLights.get();
                    break;
                }
            if (mClusterSet)
            {
                if (!mClusterPipeline)
                    mClusterPipeline = std::make_unique<ClusterPipeline>(mDevice);
                mClusterFrame = prepareClusterFrame(*mClusterSet, 0, 0);
                if (!mClusterFrame
                    || !mClusterPipeline->ensure(mPipelineCache, FramesInFlight,
                        [&] { return readShader(mOptions.mShaderPath / "clusterlights.comp.spv"); }))
                {
                    mClusterSet = nullptr;
                    mClusterFrame.reset();
                }
            }
            for (std::size_t i = 0; i < passes.size(); ++i)
                mPreparedPasses[i].mClusteredLights
                    = mClusterSet && passes[i].mClusteredLights.get() == mClusterSet && !passes[i].mEffect;
            const auto& draws = mFrameDraws;
            const auto maxInstances
                = std::min<std::size_t>(mProperties.limits.maxStorageBufferRange / sizeof(InstanceData),
                    std::numeric_limits<std::size_t>::max() / sizeof(InstanceData));
            if (draws.size() > maxInstances)
                throw std::length_error("Vulkan frame exceeds the supported instance count");
            int width = 0;
            int height = 0;
            SDL_Vulkan_GetDrawableSize(mOptions.mWindow, &width, &height);
            if (width <= 0 || height <= 0)
                return false;
            Frame& frame = mFrames[mFrameIndex];
            if (!frame.mAcquiredImage)
                refreshSurface();
            if (!frame.mAcquiredImage
                && (mResize || !mSwapchain || static_cast<unsigned>(width) != mDrawableExtent.width
                    || static_cast<unsigned>(height) != mDrawableExtent.height))
                if (!createSwapchain())
                    return false;

            const auto reusable = vkWaitForFences(mDevice, 1, &frame.mFence, VK_TRUE, PreparedFrameWaitNs);
            if (reusable == VK_TIMEOUT)
                return false;
            check(reusable, "Wait for reusable frame");
            harvestOcclusion(frame);
#ifdef OPENMW_VULKAN_FSR
            // The caller rendered the window scene at render resolution. Upscale
            // after the last window pass that precedes the interface.
            const Render::UpscaleFrame* upscale = nullptr;
            std::size_t upscaleScene = 0, upscaleAfter = 0;
            for (std::size_t i = 0; i < passes.size(); ++i)
                if (passes[i].mUpscale)
                {
                    upscale = passes[i].mUpscale.get();
                    upscaleScene = i;
                    break;
                }
            if (upscale)
            {
                bool found = false;
                for (std::size_t i = upscaleScene; i < passes.size() && !passes[i].mGui; ++i)
                    if (!passes[i].mTarget)
                    {
                        upscaleAfter = i;
                        found = true;
                    }
                const VkExtent2D render{ upscale->mRenderWidth, upscale->mRenderHeight };
                const auto& sceneTarget = mPreparedPasses[upscaleScene].mTarget;
                if (!found || !render.width || !render.height || render.width > mExtent.width
                    || render.height > mExtent.height || (sceneTarget && !sceneTarget->mDepth)
                    || !ensureUpscaler(render, mExtent, upscale->mFrameGeneration))
                    upscale = nullptr;
                else
                    mPreparedPasses[upscaleScene].mUpscaleDepth = true;
            }
#endif
            collectTimings(frame);
            frame.mRegions.clear();
            frame.mQueryCount = 0;
            if (mDiagnostics && mTimestampBits && !frame.mQueries)
            {
                auto queries = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
                queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
                queries.queryCount = TimingQueries;
                check(vkCreateQueryPool(mDevice, &queries, nullptr, &frame.mQueries), "Create GPU timing queries");
            }
            for (auto& fence : mImageFences)
                if (fence == frame.mFence)
                    fence = VK_NULL_HANDLE;
            frame.mResources.clear();
            frame.mUploads.clear();
            mPrepared.clear();
            for (auto pool : frame.mEffectPools)
                check(vkResetDescriptorPool(mDevice, pool, 0), "Recycle effect descriptors");
            frame.mEffectPoolIndex = 0;
            frame.mEffectUniforms.beginFrame();
            frame.mUniformPage = frame.mUniformOffset = 0;
            frame.mEffectDescriptorsUsed = 0;
            if (mSubmission % 16 == 0)
            {
                mStagingPages.trim(Render::uploadMemoryRetentionBytes(mInfo.mLocalMemoryBytes), 32);
                mGeometryPages.trim(32 * 1024 * 1024, 8);
                mAllocator->trim();
                if (!mPbrDescriptors.empty())
                {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
                    mPbrDescriptorSweep.sweep(
                        mPbrDescriptors,
                        [&](const auto& item) { return !item.second || item.second->mSubmission + 300 < mSubmission; },
                        [&] { return std::chrono::steady_clock::now() >= deadline; });
                }
                if (!mLegacyDescriptors.empty())
                {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
                    mLegacyDescriptorSweep.sweep(
                        mLegacyDescriptors,
                        [&](const auto& item) { return !item.second || item.second->mSubmission + 300 < mSubmission; },
                        [&] { return std::chrono::steady_clock::now() >= deadline; });
                }
            }
            Render::reserveFor(mPrepared, draws.size());
            Render::reserveFor(frame.mResources, draws.size() * 6 + mPendingUploads.size() * 3 + passes.size() * 4);
            ++mSubmission;
            if (mBindless)
                mBindless->mSubmission = mSubmission;
            mDrawStats = {};
            mDrawStats.mLogicalDraws = draws.size();
            mDrawStats.mBindless = mBindless != nullptr;
            mDrawStats.mIndirect = mGroupDraws && mMultiDrawIndirect;
            if (mPassSamples.size() < mPreparedPasses.size())
                mPassSamples.resize(mPreparedPasses.size());
            // Ambient occlusion: the first pass that asks for it and can lay
            // down its solid surfaces depth-only first (dynamic raster state,
            // as the depth pre-pass) into a depth attachment it clears.
            bool occlusionPass = false;
            for (std::size_t i = 0; i < mPreparedPasses.size(); ++i)
            {
                auto& pass = mPreparedPasses[i];
                pass.mLabel = passes[i].mLabel;
                pass.mEnvironment = passes[i].mEnvironment;
                pass.mAmbientOcclusion = nullptr;
                if (!occlusionPass && passes[i].mAmbientOcclusion && !passes[i].mEffect && mOptions.mAmbientOcclusion
                    && mDynamicRaster && pass.mClear && (!pass.mTarget || pass.mTarget->mDepth))
                {
                    const Image& depth = pass.mTarget ? *pass.mTarget->mDepth : *mDepthImages[mFrameIndex];
                    if (ensureAmbientOcclusion((depth.mWidth + 1) / 2, (depth.mHeight + 1) / 2))
                    {
                        pass.mAmbientOcclusion = passes[i].mAmbientOcclusion;
                        occlusionPass = true;
                    }
                }
                auto& samples = mPassSamples[i];
                samples.clear();
                if (pass.mTarget)
                    frame.mResources.push_back(pass.mTarget);
                // Wet ground reflects the last frame's snapshot.
                const bool wetHistory = pass.mRain && mOptions.mWetSurfaces && (!pass.mTarget || pass.mTarget->mDepth)
                    && (passes[i].mEnvironment.mFeatures[0] & Render::SceneFeature::Wetness);
                pass.mWaterColor |= wetHistory;
                if (pass.mWater || wetHistory)
                {
                    if (pass.mTarget && !pass.mTarget->mDepth)
                        throw std::invalid_argument("Water requires a depth attachment");
                    auto& snapshot = pass.mTarget ? pass.mTarget->mWaterDepth : frame.mWaterDepth;
                    const auto w = pass.mTarget ? pass.mTarget->mWidth : mExtent.width;
                    const auto h = pass.mTarget ? pass.mTarget->mHeight : mExtent.height;
                    // Screen-space reflections also need the scene colour. The
                    // window can only be copied when the swapchain allows it;
                    // otherwise the shader sees white (1x1) and skips tracing.
                    pass.mWaterColor = pass.mWaterColor && (pass.mTarget || mCaptureSupported);
                    const VkFormat colorFormat = !pass.mWaterColor ? VK_FORMAT_UNDEFINED
                        : pass.mTarget ? TargetVkFormats[static_cast<std::size_t>(pass.mTarget->mTargetFormat)]
                                       : mColorFormat;
                    if (!snapshot || snapshot->mWidth != w || snapshot->mHeight != h
                        || (pass.mWaterColor && snapshot->mWaterColorFormat != colorFormat))
                    {
                        snapshot = createWaterSnapshot(w, h, colorFormat);
                        (pass.mTarget ? pass.mTarget->mWaterDepthInitialized : frame.mWaterDepthInitialized) = false;
                    }
                    pass.mWaterDepth = snapshot;
                    frame.mResources.push_back(snapshot);
                }
                if (passes[i].mEffect)
                {
                    if (pass.mCount || (pass.mTarget && pass.mTarget->mDepth))
                        throw std::invalid_argument("Effects require a color-only output");
                    pass.mEffect = mEffects.get(passes[i].mEffect);
                    frame.mResources.push_back(pass.mEffect);
                    for (const auto& input : passes[i].mEffectInputs)
                    {
                        if (input.mTexture)
                        {
                            const auto binding
                                = std::find_if(pass.mEffect->mBindings.begin(), pass.mEffect->mBindings.end(),
                                    [&](const auto& b) { return b.mBinding == input.mBinding; });
                            if (binding == pass.mEffect->mBindings.end())
                                throw std::invalid_argument("Unknown effect texture binding");
                            const VkPipelineStageFlags stages
                                = (binding->mStages & 1 ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : 0)
                                | (binding->mStages & 2 ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0);
                            samples.push_back({ mTextures.get(input.mTexture).get(), stages });
                        }
                        if (pass.mTarget && input.mTexture
                            && (mTextures.get(input.mTexture) == pass.mTarget
                                || mTextures.get(input.mTexture) == pass.mTarget->mDepth
                                || mTextures.get(input.mTexture) == pass.mTarget->mNormals))
                            throw std::invalid_argument("An effect cannot sample its own framebuffer attachment");
                    }
                    pass.mSamples = samples;
                    pass.mEffectDescriptor = effectDescriptor(frame, *pass.mEffect, passes[i].mEffectInputs);
                    pass.mEffectPipeline = effectPipeline(*pass.mEffect, pass.mTarget.get(), pass.mEffectBlend);
                    if (!pass.mEffectPipeline)
                        return false;
                    frame.mResources.push_back(mMeshes.get(mFullscreenMesh));
                }
            }
            for (std::size_t i = frame.mEffectDescriptorsUsed; i < frame.mEffectDescriptors.size(); ++i)
            {
                auto& unused = frame.mEffectDescriptors[i];
                if (unused.mSet)
                    check(vkFreeDescriptorSets(mDevice, unused.mPool, 1, &unused.mSet),
                        "Release unused effect descriptor");
                unused = {};
            }
            std::size_t drawPass = 0;
            std::size_t drawNumber = 0;
            // Hardware-instanced draws, each with one InstancedDrawRecord.
            std::uint32_t instancedDraws = 0;
            // Draws repeated in a depth pre-pass (one extra command each).
            std::size_t prepassDraws = 0;
            // Shadow casters in sets, counted once for each draw of their set.
            std::size_t casters = 0;
            for (const auto* source : draws)
            {
                const auto& draw = *source;
                const auto& mesh = mMeshes.get(draw.mMesh, "Invalid or expired Vulkan draw mesh handle");
                const auto& texture = mTextures.get(draw.mTexture ? draw.mTexture : mWhiteTexture,
                    "Invalid or expired Vulkan draw texture handle");
                const auto& mask = mTextures.get(draw.mMaskTexture ? draw.mMaskTexture : mWhiteTexture,
                    "Invalid or expired Vulkan blend or reflection texture handle");
                while (drawPass < mPreparedPasses.size()
                    && drawNumber >= mPreparedPasses[drawPass].mFirst + mPreparedPasses[drawPass].mCount)
                    ++drawPass;
                const auto& destination = mPreparedPasses[drawPass].mTarget;
                if (destination && (texture == destination || mask == destination))
                    throw std::invalid_argument("A render target cannot sample its own attachment");
                const bool offscreen = destination != nullptr;
                ++drawNumber;
                const bool reversedDepth = mPreparedPasses[drawPass].mReversedDepth;
                const auto comparison
                    = reversedDepth ? Render::reverseDepthComparison(draw.mDepthCompare) : draw.mDepthCompare;
                const std::size_t rasterKey = 4 * static_cast<std::size_t>(draw.mBlend) + (draw.mDoubleSided ? 2 : 0)
                    + (draw.mFlipWinding ? 1 : 0)
                    + (draw.mDepthTest ? draw.mDepthWrite ? DepthStride * 2 : DepthStride : 0)
                    + CompareStride * static_cast<std::size_t>(comparison);
                auto material = draw.mShadowCasting
                    ? (!mOptions.mSolidShadowCasters || draw.mShadowAlphaTest || draw.mClip
                                || draw.mAlphaCompare != Render::AlphaCompare::Always
                            ? MaterialShader::Shadow
                            : MaterialShader::ShadowSolid)
                    : draw.mBloom != Render::Draw::Bloom::None ? MaterialShader::Bloom
                    : draw.mDistortion ? MaterialShader::Distortion
                    : draw.mSky                     ? MaterialShader::Sky
                    : draw.mWater                   ? MaterialShader::Water
                    : draw.mRain                    ? MaterialShader::Rain
                    : !offscreen && !draw.mLighting && !draw.mDepthTest && !draw.mDepthWrite && !draw.mClip
                        && !draw.mMaskTexture && draw.mAlphaCompare == Render::AlphaCompare::Always
                        && (draw.mFogEnd <= draw.mFogStart || draw.mFogEnd <= 0)
                    ? MaterialShader::Overlay
                    : draw.mAlphaCompare == Render::AlphaCompare::Always && !draw.mClip ? MaterialShader::SolidSurface
                                                                                        : MaterialShader::Surface;
                if (draw.mRain && draw.mShadows)
                    mPreparedPasses[drawPass].mRays = draw.mShadows.get();
                if (mOptions.mPbr && draw.mPbrBake != Render::Draw::PbrBake::None)
                    material = MaterialShader::PbrBake;
                else if (mOptions.mPbr && draw.mPbr
                    && (material == MaterialShader::Surface || material == MaterialShader::SolidSurface))
                {
                    const bool solid = material == MaterialShader::SolidSurface;
                    material = draw.mShadows
                        ? (solid ? MaterialShader::PbrSolidSurfaceShadowed : MaterialShader::PbrSurfaceShadowed)
                        : (solid ? MaterialShader::PbrSolidSurface : MaterialShader::PbrSurface);
                }
                else if (draw.mShadows && material == MaterialShader::Surface)
                    material = MaterialShader::SurfaceShadowed;
                else if (draw.mShadows && material == MaterialShader::SolidSurface)
                    material = MaterialShader::SolidSurfaceShadowed;
                const std::shared_ptr<InstanceSet>* instanceSet = nullptr;
                if (draw.mInstances)
                {
                    instanceSet
                        = &mInstanceSets.get(draw.mInstances, "Invalid or expired Vulkan draw instance handle");
                    if (!mInfo.mInstancing || draw.mShadowCasting || draw.mSky || draw.mWater || draw.mDistortion
                        || draw.mPbrBake != Render::Draw::PbrBake::None || material == MaterialShader::Overlay)
                        throw std::invalid_argument("Hardware-instanced Vulkan draws must be ordinary surfaces");
                    material = isPbr(material)
                        ? (draw.mShadows ? MaterialShader::PbrInstancedSurfaceShadowed
                                         : MaterialShader::PbrInstancedSurface)
                        : (draw.mShadows ? MaterialShader::InstancedSurfaceShadowed
                                         : MaterialShader::InstancedSurface);
                }
                const std::size_t pipeline
                    = (offscreen ? PipelinesPerTarget * (static_cast<std::size_t>(destination->mTargetFormat) + 1) : 0)
                    + RasterKeys * static_cast<std::size_t>(material)
                    + Render::bakedRasterKey(rasterKey, mDynamicRaster);
                if (draw.mBlend > Render::BlendMode::PremultipliedAlpha
                    || draw.mDepthCompare > Render::AlphaCompare::Greater || pipeline >= mPipelines.size())
                    throw std::invalid_argument("Invalid Vulkan blend mode");
                if (!mPipelines[pipeline])
                    createPipeline(pipeline);
                if (static_cast<unsigned>(draw.mAlphaCompare) > static_cast<unsigned>(Render::AlphaCompare::Greater)
                    || !std::isfinite(draw.mAlphaCutoff))
                    throw std::invalid_argument("Invalid Vulkan alpha comparison");
                if (mesh->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(mesh);
                    retainGeometry(frame, mesh->mVertices.current());
                    retainGeometry(frame, mesh->mIndices.current());
                    mesh->mLastSubmission = mSubmission;
                }
                if (texture->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(texture);
                    texture->mLastSubmission = mSubmission;
                }
                if (mask->mLastSubmission != mSubmission)
                {
                    frame.mResources.push_back(mask);
                    mask->mLastSubmission = mSubmission;
                }
                if (draw.mIndexCount > mesh->mIndexCount || draw.mIndexCount % 3)
                    throw std::invalid_argument("Invalid dynamic mesh index count");
                mPrepared.push_back({ mesh.get(), texture.get(), mask.get(), pipeline, rasterKey,
                    draw.mClearDepthBefore, draw.mIndexCount ? draw.mIndexCount : mesh->mIndexCount,
                    { draw.mFogColor[0], draw.mFogColor[1], draw.mFogColor[2], draw.mFogColor[3], draw.mFogStart,
                        draw.mFogEnd, draw.mBlend == Render::BlendMode::Additive && !draw.mTerrainLayer ? 0.f : 1.f,
                        draw.mBlend == Render::BlendMode::PremultipliedAlpha ? 1.f : 0.f },
                    draw.mWater });
                mPrepared.back().mReversedDepth = reversedDepth;
                mPrepared.back().mDepthBias = { draw.mDepthBiasConstant, draw.mDepthBiasSlope };
                if (mPreparedPasses[drawPass].mCategoryTimings)
                    mPrepared.back().mTimingCategory = material == MaterialShader::Water ? TimingCategory::Water
                        : material == MaterialShader::Sky                               ? TimingCategory::Sky
                        : material == MaterialShader::Distortion                        ? TimingCategory::Distortion
                        : material == MaterialShader::Rain                              ? TimingCategory::Particles
                        : draw.mInstances                                               ? TimingCategory::Groundcover
                        : draw.mCategory == Render::DrawCategory::Particles             ? TimingCategory::Particles
                        : draw.mBlend != Render::BlendMode::Opaque && !draw.mTerrainLayer ? TimingCategory::Transparent
                        : draw.mCategory == Render::DrawCategory::Terrain               ? TimingCategory::Terrain
                        : !isSolidSurface(material)                                     ? TimingCategory::AlphaTested
                        : draw.mCategory == Render::DrawCategory::Static                ? TimingCategory::Statics
                        : draw.mCategory == Render::DrawCategory::Object                ? TimingCategory::Objects
                        : draw.mCategory == Render::DrawCategory::Actor                 ? TimingCategory::Actors
                                                                                        : TimingCategory::Other;
                // Element 14 is the view-space Z of the model origin (the view
                // looks down -Z; shadow passes carry the light's view).
                mPrepared.back().mSortDepth = sortableDepth(-draw.mViewFromModel[14]);
                // Depth pre-pass members: solid surfaces only. Their fragment
                // shaders never discard (no alpha test, no clip plane) and
                // their vertex stage leaves the projected depth alone.
                // The same surfaces, laid down once more at the start of the
                // pass, are the depth its ambient occlusion is traced from.
                const bool occlusionDepth = mPreparedPasses[drawPass].mAmbientOcclusion != nullptr;
                const bool terrainBase = draw.mTerrainLayer
                    && draw.mBlend == Render::BlendMode::WeightedReplace && isSolidSurface(material);
                if ((mPreparedPasses[drawPass].mDepthPrepass || occlusionDepth) && isSolidSurface(material)
                    && (draw.mBlend == Render::BlendMode::Opaque || terrainBase) && draw.mDepthTest && draw.mDepthWrite
                    && !draw.mClearDepthBefore && !draw.mInstances && !draw.mEffectDepthReplay
                    && (comparison == Render::AlphaCompare::Less || comparison == Render::AlphaCompare::LessEqual
                        || comparison == Render::AlphaCompare::Greater
                        || comparison == Render::AlphaCompare::GreaterEqual))
                {
                    auto& prepared = mPrepared.back();
                    prepared.mPrepass = mPreparedPasses[drawPass].mDepthPrepass;
                    prepared.mOcclusionDepth = occlusionDepth;
                    prepared.mPrepassPipeline
                        = (offscreen ? PipelinesPerTarget * (static_cast<std::size_t>(destination->mTargetFormat) + 1)
                                     : 0)
                        + RasterKeys * static_cast<std::size_t>(MaterialShader::DepthOnly)
                        + Render::bakedRasterKey(rasterKey, mDynamicRaster);
                    if (!mPipelines[prepared.mPrepassPipeline])
                        createPipeline(prepared.mPrepassPipeline);
                    prepassDraws += (prepared.mPrepass ? 1 : 0) + (prepared.mOcclusionDepth ? 1 : 0);
                    if (prepared.mPrepass && mPreparedPasses[drawPass].mTerrainSnapshot && mOptions.mPbr
                        && mOptions.mTerrainOccluders)
                    {
                        prepared.mShellPipeline = prepared.mPrepassPipeline
                            + RasterKeys * (static_cast<std::size_t>(MaterialShader::DepthShell)
                                               - static_cast<std::size_t>(MaterialShader::DepthOnly));
                        if (!mPipelines[prepared.mShellPipeline])
                            createPipeline(prepared.mShellPipeline);
                        ++prepassDraws;
                    }
                }
                // Leaves and the like: their pre-pass discards what the shading
                // draw would, by the same texture. Not where that takes more
                // than the texture's alpha to tell.
                else if (mPreparedPasses[drawPass].mCutoutPrepass
                    && (material == MaterialShader::Surface || material == MaterialShader::SurfaceShadowed
                        || material == MaterialShader::PbrSurface || material == MaterialShader::PbrSurfaceShadowed
                        || (isInstanced(material)
                            && std::hypot(draw.mViewFromModel[12], draw.mViewFromModel[13], draw.mViewFromModel[14])
                                < mPreparedPasses[drawPass].mGrassPrepass))
                    && (draw.mAlphaCompare == Render::AlphaCompare::Greater
                        || draw.mAlphaCompare == Render::AlphaCompare::GreaterEqual)
                    && draw.mBlend == Render::BlendMode::Opaque && draw.mDepthTest && draw.mDepthWrite && !draw.mClip
                    && !draw.mClearDepthBefore && !draw.mCasters && !draw.mEffectDepthReplay
                    && !draw.mMaskTexture && !draw.mParallax && !draw.mTerrainLayer && !draw.mSoftParticles
                    && draw.mParticleStyle == Render::Draw::ParticleStyle::Texture
                    && std::none_of(draw.mLegacyMaps.begin(), draw.mLegacyMaps.end(),
                        [](const auto& map) { return static_cast<bool>(map); })
                    && (comparison == Render::AlphaCompare::LessEqual
                        || comparison == Render::AlphaCompare::GreaterEqual))
                {
                    auto& prepared = mPrepared.back();
                    prepared.mPrepass = true;
                    prepared.mPrepassPipeline
                        = (offscreen ? PipelinesPerTarget * (static_cast<std::size_t>(destination->mTargetFormat) + 1)
                                     : 0)
                        + RasterKeys * static_cast<std::size_t>(draw.mInstances ? MaterialShader::InstancedDepthCutout
                                                                                : MaterialShader::DepthCutout)
                        + Render::bakedRasterKey(rasterKey, mDynamicRaster);
                    if (!mPipelines[prepared.mPrepassPipeline])
                        createPipeline(prepared.mPrepassPipeline);
                    ++prepassDraws;
                }
                {
                    // Whole-vertex/index offsets into the shared geometry pages:
                    // draws from the same pages keep their bindings and can merge.
                    auto& prepared = mPrepared.back();
                    const auto& vertices = mesh->mVertices.current()->mRange;
                    const auto vertexNumber = vertices.offset() / sizeof(Render::Vertex);
                    const bool vertexFits = vertexNumber <= std::numeric_limits<std::int32_t>::max();
                    prepared.mVertexBuffer = vertices.page().mBuffer;
                    prepared.mVertexBinding = vertexFits ? 0 : vertices.offset();
                    prepared.mBaseVertex = vertexFits ? static_cast<std::int32_t>(vertexNumber) : 0;
                    const auto& indices = mesh->mIndices.current()->mRange;
                    const auto indexNumber = indices.offset() / (mesh->mIndexType == VK_INDEX_TYPE_UINT16 ? 2 : 4);
                    const bool indexFits = indexNumber <= std::numeric_limits<std::uint32_t>::max();
                    prepared.mIndexBuffer = indices.page().mBuffer;
                    prepared.mIndexBinding = indexFits ? 0 : indices.offset();
                    prepared.mFirstIndex = indexFits ? static_cast<std::uint32_t>(indexNumber) : 0;
                    prepared.mIndexType = mesh->mIndexType;
                    prepared.mTextureSlots = { texture->mBindlessSlot, mask->mBindlessSlot };
                    if (instanceSet)
                    {
                        const auto& placements = (*instanceSet)->mBuffer;
                        retainGeometry(frame, placements);
                        prepared.mInstanceBuffer = placements->mRange.page().mBuffer;
                        prepared.mInstanceBinding = placements->mRange.offset();
                        prepared.mInstanceCount = (*instanceSet)->mCount;
                        prepared.mInstancedRecord = instancedDraws++;
                        prepared.mInstanceSet = instanceSet->get();
                    }
                }
                if (draw.mCasters)
                {
                    const auto& set
                        = mCasterSets.get(draw.mCasters, "Invalid or expired Vulkan draw caster set handle");
                    if (material != MaterialShader::ShadowSolid)
                        throw std::invalid_argument("Vulkan caster sets are for solid shadows");
                    if (set->mLastSubmission != mSubmission)
                    {
                        frame.mResources.push_back(set);
                        set->mLastSubmission = mSubmission;
                    }
                    mPrepared.back().mCasters = set.get();
                    mPrepared.back().mCasterFirst = static_cast<std::uint32_t>(casters);
                    casters += set->mRecords->mCount;
                }
                mPrepared.back().mTerrainLayer = draw.mTerrainLayer;
                mPrepared.back().mEffectDepthReplay = draw.mEffectDepthReplay;
                {
                    const bool surfaceMaterial = material == MaterialShader::Surface
                        || material == MaterialShader::SolidSurface || material == MaterialShader::SurfaceShadowed
                        || material == MaterialShader::SolidSurfaceShadowed
                        || (isPbr(material) && material != MaterialShader::PbrBake) || material == MaterialShader::Rain;
                    mPrepared.back().mSoftParticles = draw.mSoftParticles && surfaceMaterial
                        && !draw.mEffectDepthReplay && (!destination || destination->mDepth);
                    mPrepared.back().mFreshSoftDepth = mPrepared.back().mSoftParticles && draw.mFreshSoftDepth;
                    if (mPrepared.back().mSoftParticles)
                        mPreparedPasses[drawPass].mSoftParticles = true;
                }
                // Blending reads PBR instance flags; it never applies to the terrain itself.
                mPrepared.back().mTerrainBlend = draw.mTerrainBlend && isPbr(material) && !draw.mTerrainLayer
                    && mPreparedPasses[drawPass].mTerrainSnapshot && material != MaterialShader::PbrBake;
                mPrepared.back().mClusteredLights = mPreparedPasses[drawPass].mClusteredLights && draw.mLighting
                    && draw.mClusteredLights && !draw.mSky && !draw.mWater && !draw.mDistortion
                    && !draw.mShadowCasting;
                if (isPbr(material))
                {
                    auto& prepared = mPrepared.back();
                    const auto& binding = pbrDescriptor(frame, draw);
                    prepared.mPbr = true;
                    prepared.mPbrDescriptor = binding.mSet;
                    prepared.mPbrSlots = binding.mSlots;
                    prepared.mPbrTargets = binding.mTargets;
                    if (destination
                        && (binding.mTargets[0] == destination.get() || binding.mTargets[1] == destination.get()))
                        throw std::invalid_argument("PBR material cannot sample its own render target");
                    auto flags = binding.mMapFlags;
                    if (draw.mNormalXY)
                        flags |= 512u;
                    if (draw.mTerrainSpecularAlpha)
                        flags |= 1024u;
                    if (!texture->mSrgb)
                        flags |= 2048u;
                    if (offscreen
                        || (mColorFormat != VK_FORMAT_B8G8R8A8_SRGB && mColorFormat != VK_FORMAT_R8G8B8A8_SRGB))
                        flags |= 4096u;
                    if (draw.mPbrBake == Render::Draw::PbrBake::Normal)
                        flags |= 16384u;
                    if (draw.mPbrBakedTerrain)
                        flags |= 262144u;
                    if (draw.mParallax)
                        flags |= PbrFlagParallax;
                    if (draw.mCraggy)
                        flags |= PbrFlagCraggy;
                    // Colour and alpha are both weighted by source alpha.
                    if (draw.mBlend == Render::BlendMode::Alpha || draw.mBlend == Render::BlendMode::Additive
                        || draw.mBlend == Render::BlendMode::WeightedReplace)
                        flags |= PbrFlagSkipTransparent;
                    prepared.mPbrFlags = flags;
                }
                const auto& legacyBinding = legacyDescriptor(frame, draw);
                auto& legacyPrepared = mPrepared.back();
                legacyPrepared.mLegacyDescriptor
                    = mBindless ? VK_NULL_HANDLE : (legacyBinding.mSet ? legacyBinding.mSet : mEmptyLegacySet);
                legacyPrepared.mLegacySlots = legacyBinding.mSlots;
            }
            // Theirs follow the instances of the draws, written by the GPU.
            const auto instances = draws.size() + casters;
            if (instances > maxInstances)
                throw std::length_error("Vulkan instance data exceeds the device buffer limit");
            if (instances > frame.mInstanceCapacity)
            {
                const auto grown
                    = frame.mInstanceCapacity > maxInstances / 2 ? maxInstances : frame.mInstanceCapacity * 2;
                const auto capacity
                    = std::max(instances, std::min(maxInstances, std::max(std::size_t{ 256 }, grown)));
                auto upload = createBuffer(
                    capacity * sizeof(InstanceData), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryKind::Upload);
                auto data = createBuffer(capacity * sizeof(InstanceData),
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryKind::Geometry);
                frame.mInstanceUpload = std::move(upload);
                frame.mInstances = std::move(data);
                frame.mInstanceCapacity = capacity;
            }
            if (instancedDraws > frame.mInstancedDrawCapacity)
            {
                const auto capacity = std::max<std::size_t>(
                    instancedDraws, std::max(std::size_t{ 64 }, frame.mInstancedDrawCapacity * 2));
                frame.mInstancedDraws = createBuffer(capacity * sizeof(InstancedDrawRecord),
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, MemoryKind::Upload);
                frame.mInstancedDrawCapacity = capacity;
            }
            prepareInstanceCulling(frame);
            prepareCasterCulling(frame, casters);
            if (mGroupDraws && mMultiDrawIndirect && draws.size() + prepassDraws > frame.mIndirectCapacity)
            {
                // Every logical draw is covered by exactly one command, and
                // every depth pre-pass member by one more: together they bound
                // this frame's indirect commands.
                const auto capacity = std::max(
                    draws.size() + prepassDraws, std::max(std::size_t{ 256 }, frame.mIndirectCapacity * 2));
                frame.mIndirect = createBuffer(capacity * sizeof(VkDrawIndexedIndirectCommand),
                    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, MemoryKind::Upload);
                frame.mIndirectCapacity = capacity;
            }
            mLightData.clear();
            // At most one entry per draw, with a load factor <= 1/2. A flat
            // frame-local table reuses its backing allocation instead of
            // destroying/reallocating an unordered_map node per light set.
            mLightOffsets.assign(std::bit_ceil(std::max(std::size_t{ 2 }, draws.size() * 2)), {});
            mDrawLightOffsets.resize(draws.size());
            for (std::size_t i = 0; i < draws.size(); ++i)
            {
                const auto& set = draws[i]->mLights;
                if (!draws[i]->mLighting || draws[i]->mSky || draws[i]->mWater || draws[i]->mDistortion || !set
                    || set->mPoints.empty() || mPrepared[i].mClusteredLights)
                {
                    mDrawLightOffsets[i] = 0;
                    continue;
                }
                const bool linear = mPrepared[i].mPbr;
                auto slot = (reinterpret_cast<std::uintptr_t>(set.get()) >> 3) ^ static_cast<unsigned>(linear);
                slot ^= slot >> 17;
                slot *= 0xed5ad4bbu;
                slot ^= slot >> 11;
                const auto mask = mLightOffsets.size() - 1;
                slot &= mask;
                while (mLightOffsets[slot].mSet
                    && (mLightOffsets[slot].mSet != set.get() || mLightOffsets[slot].mLinear != linear))
                    slot = (slot + 1) & mask;
                auto& entry = mLightOffsets[slot];
                if (!entry.mSet)
                {
                    if ((mLightData.size() + set->mPoints.size()) * sizeof(Render::PointLight)
                        > mProperties.limits.maxStorageBufferRange)
                        throw std::length_error("Vulkan point light data exceeds the device buffer limit");
                    entry = { set.get(), static_cast<std::uint32_t>(mLightData.size()), linear };
                    mLightData.insert(mLightData.end(), set->mPoints.begin(), set->mPoints.end());
                    if (linear)
                        for (std::size_t index = entry.mOffset; index < mLightData.size(); ++index)
                        {
                            auto& light = mLightData[index];
                            light.mAmbient = Render::linearRgbFromSrgb(light.mAmbient);
                            light.mDiffuse = Render::linearRgbFromSrgb(light.mDiffuse);
                            light.mSpecular = Render::linearRgbFromSrgb(light.mSpecular);
                        }
                }
                mDrawLightOffsets[i] = entry.mOffset;
            }
            if (mClusterFrame)
            {
                // Frame-wide lights follow the per-draw lists: shader colours,
                // then linearized colours for PBR shading.
                const auto& points = mClusterSet->mPoints;
                if ((mLightData.size() + 2 * points.size()) * sizeof(Render::PointLight)
                    > mProperties.limits.maxStorageBufferRange)
                    throw std::length_error("Vulkan point light data exceeds the device buffer limit");
                const auto raw = static_cast<std::uint32_t>(mLightData.size());
                mLightData.insert(mLightData.end(), points.begin(), points.end());
                auto linear = raw;
                if (mOptions.mPbr)
                {
                    linear = static_cast<std::uint32_t>(mLightData.size());
                    for (auto light : points)
                    {
                        light.mAmbient = Render::linearRgbFromSrgb(light.mAmbient);
                        light.mDiffuse = Render::linearRgbFromSrgb(light.mDiffuse);
                        light.mSpecular = Render::linearRgbFromSrgb(light.mSpecular);
                        mLightData.push_back(light);
                    }
                }
                mClusterFrame->mHeader.mLights[0] = raw;
                mClusterFrame->mHeader.mLights[1] = linear;
            }
            ensureClusterBuffers(frame);
            if (!draws.empty() && (!frame.mLights || mLightData.size() > frame.mLightCapacity))
            {
                const auto maximum = mProperties.limits.maxStorageBufferRange / sizeof(Render::PointLight);
                const auto grown = frame.mLightCapacity > maximum / 2 ? maximum : frame.mLightCapacity * 2;
                const auto capacity
                    = std::max(mLightData.size(), std::min(maximum, std::max(std::size_t{ 64 }, grown)));
                auto upload = createBuffer(
                    capacity * sizeof(Render::PointLight), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryKind::Upload);
                auto data = createBuffer(capacity * sizeof(Render::PointLight),
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryKind::Geometry);
                frame.mLightUpload = std::move(upload);
                frame.mLights = std::move(data);
                frame.mLightCapacity = capacity;
            }
            if (!mLightData.empty())
                std::memcpy(frame.mLightUpload->mMemory.mapped(), mLightData.data(),
                    mLightData.size() * sizeof(Render::PointLight));
            preparePointShadows(frame, passes);
            prepareTerrainSnapshot(frame);
            prepareSoftParticleSnapshots(frame);
            for (std::size_t i = 0; i < draws.size(); ++i)
                mPrepared[i].mDataDescriptor = dataDescriptor(frame, draws[i]->mShadows.get());
            // Instance records are written straight into the mapped upload
            // buffer (never read back: it may be write-combined memory).
            static_assert(alignof(InstanceData) <= 16);
            auto* const instanceRecords = draws.empty()
                ? nullptr
                : reinterpret_cast<InstanceData*>(frame.mInstanceUpload->mMemory.mapped());
            for (std::size_t i = 0; i < draws.size(); ++i)
            {
                const auto& draw = *draws[i];
                const auto& prepared = mPrepared[i];
                auto& instance = instanceRecords[i];
                const bool linear = draw.mLighting && prepared.mPbr;
                const auto toLinear = [&](const std::array<float, 4>& color) { return srgbMemo(color); };
                instance.mClipFromModel = draw.mClipFromModel;
                instance.mTint = linear ? toLinear(draw.mTint) : draw.mTint;
                instance.mParameters = { draw.mAlphaCutoff, static_cast<float>(draw.mAlphaCompare),
                    draw.mBloom != Render::Draw::Bloom::None ? static_cast<float>(draw.mBloom)
                        : draw.mDistortion                   ? draw.mDistortionStrength
                                                             : draw.mOpacity,
                    draw.mDistortion        ? 3.f
                        : draw.mSky         ? (draw.mSkyPass >= 0 ? 4.f + draw.mSkyPass : 11.f)
                        // Water: +.25 planar reflection, +.5 screen-space reflection.
                        : draw.mWater ? 2.f + (draw.mReflection ? .25f : 0.f)
                            + (draw.mScreenSpaceReflection ? .5f : 0.f)
                        : draw.mMaskTexture ? 1.f
                                            : 0.f };
                const auto& uvTransform = draw.mUVTransform;
                instance.mUVRow0 = { uvTransform[0], uvTransform[1], uvTransform[2], draw.mRoughness };
                instance.mUVRow1 = { uvTransform[3], uvTransform[4], uvTransform[5], draw.mMetalness };
                instance.mDiffuse = linear ? toLinear(draw.mDiffuse) : draw.mDiffuse;
                instance.mLighting = { mDrawLightOffsets[i],
                    draw.mLighting && !draw.mSky && !draw.mWater && !draw.mDistortion && draw.mLights
                            && !prepared.mClusteredLights
                        ? static_cast<std::uint32_t>(draw.mLights->mPoints.size())
                        : 0,
                    (draw.mLighting && !draw.mWater && !draw.mSky ? 1u : 0u) | (draw.mClassicFalloff ? 2u : 0u)
                        | (draw.mClip ? 4u : 0u) | (prepared.mReversedDepth ? 8u : 0u)
                        | (draw.mShadowAlphaTest ? 16u : 0u) | prepared.mPbrFlags
                        | (prepared.mPbr && prepared.mInstanceCount && draw.mGroundcover ? PbrFlagFoliage : 0u)
                        | (prepared.mTerrainBlend ? PbrFlagTerrainBlend : 0u)
                        | (prepared.mClusteredLights ? ClusteredLightsFlag : 0u),
                    draw.mUseVertexColor ? draw.mVertexColorMode : 0u };
                instance.mTextureSlots = { prepared.mTextureSlots[0], prepared.mTextureSlots[1], 0u, 0u };
                instance.mUV2Row0 = { draw.mUV2Transform[0], draw.mUV2Transform[1], draw.mUV2Transform[2], 0.f };
                instance.mUV2Row1 = { draw.mUV2Transform[3], draw.mUV2Transform[4], draw.mUV2Transform[5], 0.f };
                instance.mLegacySlots
                    = { prepared.mLegacySlots[0], prepared.mLegacySlots[1], prepared.mLegacySlots[2],
                          prepared.mLegacySlots[3] };
                {
                    std::uint32_t legacyInfo = 0, pbrChannels = 0, legacyGamma = draw.mHands ? 16u : 0u;
                    for (std::size_t map = 0; map < 4; ++map)
                    {
                        if (draw.mLegacyMaps[map])
                        {
                            legacyInfo |= (4u | (static_cast<std::uint32_t>(draw.mLegacyUVChannels[map]) & 3u))
                                << (4 * map);
                            const auto image = mTextures.get(draw.mLegacyMaps[map]);
                            if (image && !image->mSrgb)
                                legacyGamma |= 1u << map;
                        }
                        pbrChannels
                            |= (static_cast<std::uint32_t>(draw.mPbrUVChannels[map]) & 3u) << (2 * map);
                    }
                    // Water w: bit 0 refraction, bits 1-2 rain ripple detail,
                    // bits 8-15 rain intensity.
                    // Particles w: their style.
                    std::uint32_t water = static_cast<std::uint32_t>(draw.mParticleStyle);
                    if (draw.mWater)
                        water = (draw.mRefraction ? 1u : 0u) | (std::uint32_t(draw.mRainRippleDetail & 3u) << 1)
                            | (static_cast<std::uint32_t>(std::lround(std::clamp(draw.mRainIntensity, 0.f, 1.f) * 255.f))
                                << 8);
                    instance.mMapData = { legacyInfo, pbrChannels, legacyGamma, water };
                }
                {
                    std::uint32_t flags = 0;
                    if (prepared.mSoftParticles)
                        flags = 1u | (draw.mParticleFade ? 2u : 0u) | (draw.mWaterEnabled ? 4u : 0u)
                            | (draw.mIsReflection ? 8u : 0u);
                    instance.mSoftParams
                        = { prepared.mSoftParticles ? draw.mParticleSize : 0.f,
                              prepared.mSoftParticles ? draw.mSoftFalloffDepth : 0.f,
                              prepared.mSoftParticles ? draw.mWaterHeight : 0.f, std::bit_cast<float>(flags) };
                    // enchantsurface.glsl: the time, what kind, its colour.
                    if (draw.mParticleStyle == Render::Draw::ParticleStyle::Enchantment && !prepared.mSoftParticles)
                        instance.mSoftParams = { draw.mEnchantment[0], draw.mEnchantment[1], draw.mEnchantment[2],
                            std::bit_cast<float>(flags) };
                }
                if (const auto shader
                    = static_cast<MaterialShader>((prepared.mPipeline % PipelinesPerTarget) / RasterKeys);
                    shader == MaterialShader::Shadow || shader == MaterialShader::ShadowSolid)
                {
                    // Shadow casters (most draws of a frame with several
                    // cascades and point lights): the shadow material reads the
                    // fields above (clip matrix, alpha inputs, flags, texture
                    // slots) and the clip-plane inputs when clipping. The other
                    // half of the record stays unwritten; nothing reads it.
                    if (draw.mClip)
                    {
                        instance.mViewFromModel = draw.mViewFromModel;
                        instance.mClipPlane = draw.mClipPlane;
                    }
                    continue;
                }
                auto ambient = draw.mAmbient;
                auto emission = draw.mEmission;
                if (!draw.mSky)
                {
                    // Ambient/emission alpha do not contribute to surface alpha;
                    // these slots carry multipliers for either material or vertex colors.
                    ambient[3] = draw.mSpecStrength;
                    emission[3] = draw.mEmissiveMult;
                }
                auto specular = draw.mSpecular;
                if (draw.mWater)
                    ambient = draw.mWaterProjection;
                specular[3] = draw.mShininess;
                const auto& maskTransform = draw.mMaskUVTransform;
                instance.mMaskRow0 = { maskTransform[0], maskTransform[1], maskTransform[2], 0 };
                instance.mMaskRow1 = { maskTransform[3], maskTransform[4], maskTransform[5], 0 };
                instance.mViewFromModel = draw.mViewFromModel;
                instance.mNormalFromModel = draw.mNormalFromModel;
                instance.mAmbient = linear ? toLinear(ambient) : ambient;
                // Water keeps its place and its two clocks there, not a colour.
                instance.mEmission = draw.mWater ? draw.mEmission : linear ? toLinear(emission) : emission;
                instance.mSpecular = specular;
                instance.mSunPosition = draw.mSunPosition;
                instance.mSunAmbient = linear ? toLinear(draw.mSunAmbient) : draw.mSunAmbient;
                instance.mSunDiffuse = linear ? toLinear(draw.mSunDiffuse) : draw.mSunDiffuse;
                instance.mSunSpecular = linear ? toLinear(draw.mSunSpecular) : draw.mSunSpecular;
                instance.mClipPlane = draw.mClipPlane;
                instance.mPbrSlots = prepared.mPbrSlots;
                if (mPrepared[i].mInstanceCount)
                {
                    InstancedDrawRecord record{};
                    record.mDraw[0] = static_cast<std::uint32_t>(i);
                    const auto& world = draw.mWorldFromModel;
                    for (std::size_t row = 0; row < 3; ++row)
                        std::copy_n(world.begin() + row * 4, 4, record.mWorldFromModel[row].begin());
                    // World-space displacement moves model-space vertices by the
                    // first two columns of the inverse linear model matrix.
                    const std::array<double, 3> r0{ world[0], world[1], world[2] };
                    const std::array<double, 3> r1{ world[4], world[5], world[6] };
                    const std::array<double, 3> r2{ world[8], world[9], world[10] };
                    const auto cross = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
                        return std::array<double, 3>{ a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
                            a[0] * b[1] - a[1] * b[0] };
                    };
                    const auto x = cross(r1, r2);
                    const auto y = cross(r2, r0);
                    const double determinant = r0[0] * x[0] + r0[1] * x[1] + r0[2] * x[2];
                    const bool invertible = std::isfinite(determinant) && std::abs(determinant) > 1e-12;
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        record.mModelX[axis] = invertible ? static_cast<float>(x[axis] / determinant) : 0.f;
                        record.mModelY[axis] = invertible ? static_cast<float>(y[axis] / determinant) : 0.f;
                    }
                    if (const auto* groundcover = draw.mGroundcover.get())
                    {
                        record.mDraw[1] = 1u | (groundcover->mStompMode ? 2u : 0u) | (groundcover->mNaturalLight ? 32u : 0u)
                            | (groundcover->mStompMode >= 2 ? 4u : 0u)
                            | (std::min<std::uint32_t>(groundcover->mStompIntensity, 2u) << 3);
                        record.mDraw[2] = std::bit_cast<std::uint32_t>(groundcover->mFadeStart);
                        record.mDraw[3] = std::bit_cast<std::uint32_t>(groundcover->mFadeEnd);
                        record.mModelX[3] = groundcover->mTime;
                        record.mModelY[3] = groundcover->mWindSpeed;
                        std::copy_n(groundcover->mPlayerPosition.begin(), 3, record.mPlayer.begin());
                    }
                    std::memcpy(frame.mInstancedDraws->mMemory.mapped()
                            + mPrepared[i].mInstancedRecord * sizeof(InstancedDrawRecord),
                        &record, sizeof(record));
                }
            }
            std::uint32_t imageIndex = frame.mAcquiredImage.value_or(0);
            const auto acquired = frame.mAcquiredImage
                ? VK_SUCCESS
                : vkAcquireNextImageKHR(
                    mDevice, mSwapchain, PreparedFrameWaitNs, frame.mAcquired, VK_NULL_HANDLE, &imageIndex);
            if (acquired == VK_TIMEOUT || acquired == VK_NOT_READY)
                return false;
            if (acquired == VK_ERROR_OUT_OF_DATE_KHR)
            {
                mResize = true;
                return false;
            }
            if (acquired != VK_SUBOPTIMAL_KHR)
                check(acquired, "Acquire Vulkan swapchain image");
            frame.mAcquiredImage = imageIndex;
            if (mImageFences[imageIndex])
            {
                const auto imageReady
                    = vkWaitForFences(mDevice, 1, &mImageFences[imageIndex], VK_TRUE, PreparedFrameWaitNs);
                if (imageReady == VK_TIMEOUT)
                    return false;
                check(imageReady, "Wait for swapchain image");
            }
            check(vkResetCommandPool(mDevice, frame.mPool, 0), "Recycle Vulkan command pool");
            auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            check(vkBeginCommandBuffer(frame.mCommands, &begin), "Begin Vulkan frame");
            if (mDiagnostics && frame.mQueries)
                vkCmdResetQueryPool(frame.mCommands, frame.mQueries, 0, TimingQueries);
            recordUploads(frame, draws.size() * sizeof(InstanceData), mLightData.size() * sizeof(Render::PointLight));
            recordSkinning(frame);
            if (!mInstanceCullItems.empty())
            {
                const auto timing = beginTiming(frame, "Grass culling");
                mInstanceCull->record(frame.mCommands, mFrameIndex, mInstanceCullItems, mInstanceCullCommands,
                    frame.mVisibleInstances->mBuffer, frame.mInstanceCommands->mBuffer);
                endTiming(frame, timing);
            }
            if (!mCasterCullItems.empty())
            {
                const auto timing = beginTiming(frame, "Shadow caster culling");
                mCasterCull->record(frame.mCommands, mFrameIndex, mCasterCullItems, {}, frame.mInstances->mBuffer,
                    frame.mCasterCommands->mBuffer);
                endTiming(frame, timing);
            }
            if (mClusterFrame && frame.mLights)
            {
                const auto timing = beginTiming(frame, "Clustered lights");
                mClusterPipeline->record(frame.mCommands, mFrameIndex, frame.mLights->mBuffer,
                    frame.mClusterGrid->mBuffer, frame.mClusterIndices->mBuffer, *mClusterFrame);
                endTiming(frame, timing);
            }
            if (mSky.mFrame)
                recordPhysicalSky(frame);
            if (mDistantLand.mFrame && !mDistantLand.mFrame->mIndoors)
                recordDistantLand(frame);
            if (mRipples.mFrame)
                recordRipples(frame);
            initializeSnapshots(frame);
            const Image* bloomDepth = nullptr;
            const Image* handDepth = nullptr;
            bool windowWritten = mSwapchainInitialized[imageIndex];
            // The window depth image is left sampled once a compute pass reads it.
            bool windowDepthReadable = false;
            Render::CaptureBoundary capture(mCaptureRequested, mCaptureIncludesGui);
            // Commands written to frame.mIndirect so far this frame.
            std::size_t indirectCommands = 0;
            for (const auto& view : mPreparedPasses)
            {
                if (capture.before(view.mGui, static_cast<bool>(view.mTarget)))
                    recordCapture(frame.mCommands, imageIndex);
                for (const auto& sample : view.mSamples)
                    sampleImage(frame, *sample.mImage, sample.mStages);
                if (view.mRays)
                    for (unsigned map = 0; map < view.mRays->mCount; ++map)
                        sampleImage(frame, *mTextures.get(view.mRays->mTextures[map]),
                            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                // The rain cover map: surfaces and the rain's vertex stage.
                if (view.mRain && mRainFrame && mRainFrame->mCover)
                    sampleImage(frame, *mTextures.get(mRainFrame->mCover),
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                for (std::size_t drawIndex = view.mFirst; drawIndex < view.mFirst + view.mCount; ++drawIndex)
                {
                    sampleImage(frame, *mPrepared[drawIndex].mTexture, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                    sampleImage(frame, *mPrepared[drawIndex].mMask, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                    for (auto* map : mPrepared[drawIndex].mPbrTargets)
                        if (map)
                            sampleImage(frame, *map, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                }
                const auto timing = beginTiming(frame,
                    !view.mLabel.empty() ? view.mLabel
                        : view.mGui      ? "GUI"
                        : view.mEffect   ? "Effect"
                                         : "Scene / camera");
                const VkExtent2D extent
                    = view.mTarget ? VkExtent2D{ view.mTarget->mWidth, view.mTarget->mHeight } : mExtent;
                const auto x = std::min(view.mViewport[0], extent.width);
                const auto y = std::min(view.mViewport[1], extent.height);
                const auto viewWidth = std::min(view.mViewport[2] ? view.mViewport[2] : extent.width, extent.width - x);
                const auto viewHeight
                    = std::min(view.mViewport[3] ? view.mViewport[3] : extent.height, extent.height - y);
                if (!viewWidth || !viewHeight)
                {
                    endTiming(frame, timing);
                    continue;
                }
                // Texture rows retain the source GL bottom-up convention. Only
                // the displayed window uses a negative-height viewport.
                const VkViewport viewport{ float(x), float(view.mTarget ? y : extent.height - y), float(viewWidth),
                    view.mTarget ? float(viewHeight) : -float(viewHeight), 0, 1 };
                const VkRect2D scissor{ { static_cast<std::int32_t>(x),
                                            static_cast<std::int32_t>(
                                                view.mTarget ? y : extent.height - y - viewHeight) },
                    { viewWidth, viewHeight } };
                // A base-only write may intentionally preserve the previous
                // pyramid. Finish that requested generation before replacing
                // level zero, even if no sampler has consumed it yet.
                if (view.mTarget && view.mTarget->mMipsDirty && !view.mGenerateMipmaps)
                    sampleImage(frame, *view.mTarget, 0);
                if (view.mTarget)
                    for (const auto& attachment : { view.mTarget, view.mTarget->mNormals })
                    {
                        if (!attachment)
                            continue;
                        auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                        // Also cover LOAD after a prior attachment write or
                        // initial transfer clear, even if no shader sampled it.
                        barrier.srcAccessMask = (attachment->mReaders
                                                            & (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
                                                                | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
                                                        ? VK_ACCESS_SHADER_READ_BIT
                                                        : 0)
                            | (attachment->mWriter & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                    ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                    : 0)
                            | (attachment->mWriter & VK_PIPELINE_STAGE_TRANSFER_BIT ? VK_ACCESS_TRANSFER_WRITE_BIT : 0);
                        barrier.dstAccessMask
                            = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
                        barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.image = attachment->mImage;
                        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                        vkCmdPipelineBarrier(frame.mCommands,
                            attachment->mReaders | attachment->mWriter | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                        attachment->mReaders = 0;
                    }
                // Depth that already holds rendered content (left read-only by an
                // earlier pass). Sub-rectangle passes must load it: a CLEAR pass
                // starts from UNDEFINED, letting drivers discard the whole image,
                // e.g. every other face of the point-shadow atlas.
                const bool depthHasContent
                    = view.mTarget && view.mTarget->mDepth && view.mTarget->mDepth->mDepthReadOnly;
                if (view.mTarget && view.mTarget->mDepth && view.mTarget->mDepth->mDepthReadOnly)
                {
                    auto& depthImage = *view.mTarget->mDepth;
                    auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                    barrier.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                        | (depthImage.mReaders ? VK_ACCESS_SHADER_READ_BIT : 0);
                    barrier.dstAccessMask
                        = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.image = depthImage.mImage;
                    barrier.subresourceRange = { depthImage.mAspect, 0, 1, 0, 1 };
                    if (mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                        barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                    constexpr auto tests
                        = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    vkCmdPipelineBarrier(frame.mCommands, depthImage.mWriter | depthImage.mReaders, tests, 0, 0,
                        nullptr, 0, nullptr, 1, &barrier);
                    depthImage.mReaders = 0;
                    depthImage.mDepthReadOnly = false;
                }
                std::array<VkClearValue, 3> clear{};
                clear[2].color = { { .5f, .5f, .5f, 0.f } };
                std::copy(view.mClearColor.begin(), view.mClearColor.end(), clear[0].color.float32);
                clear[1].depthStencil = { view.mReversedDepth ? 0.f : 1.f, 0 };
                auto pass = vkInfo<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
                const auto targetSlot = view.mTarget ? static_cast<std::size_t>(view.mTarget->mTargetFormat) : 0;
                // Water and terrain snapshots copy depth mid-pass; keep it stored.
                const bool storeDepth = view.mWater || view.mRain || view.mTerrainSnapshot || view.mUpscaleDepth
                    || view.mOcclusionTag != 0 || view.mAmbientOcclusion || view.mSoftParticles;
                const bool discardDepth = view.mDiscardDepthAfter && view.mTarget && view.mTarget->mDepth
                    && !storeDepth && !view.mPreserveWorldDepth;
                const bool partialTarget = depthHasContent && !discardDepth && mTargetPasses[targetSlot].mResume
                    && (x != 0 || y != 0 || viewWidth != extent.width || viewHeight != extent.height);
                pass.renderPass = partialTarget ? mTargetPasses[targetSlot].mResume
                    : discardDepth ? (view.mClear ? mTargetPasses[targetSlot].mDiscardDepthClear
                                                              : mTargetPasses[targetSlot].mDiscardDepthLoad)
                    : view.mTarget
                    ? (view.mClear              ? mTargetPasses[targetSlot].mClear
                              : view.mOverwrite ? mTargetPasses[targetSlot].mOverwrite
                                                : mTargetPasses[targetSlot].mLoad)
                    : (view.mClear || !windowWritten ? (storeDepth ? mMainWaterClearPass : mRenderPass)
                                                     : (storeDepth ? mMainWaterLoadPass : mMainLoadPass));
                if (!view.mTarget)
                    windowWritten = true;
                pass.framebuffer = view.mTarget ? view.mTarget->mFramebuffer
                                                : mFramebuffers[imageIndex * FramesInFlight + mFrameIndex];
                pass.renderArea = scissor;
                pass.clearValueCount = view.mTarget && view.mTarget->mNormals ? 3
                    : view.mTarget && !view.mTarget->mDepth                   ? 1
                                                                              : 2;
                pass.pClearValues = clear.data();
                vkCmdBeginRenderPass(frame.mCommands, &pass, VK_SUBPASS_CONTENTS_INLINE);
                if (partialTarget && view.mClear)
                {
                    // The loading pass keeps the rest of the image; clear only
                    // this pass's rectangle.
                    std::array<VkClearAttachment, 3> clears{};
                    std::uint32_t count = 0;
                    clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    clears[count].colorAttachment = 0;
                    clears[count++].clearValue = clear[0];
                    if (view.mTarget->mNormals)
                    {
                        clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        clears[count].colorAttachment = 1;
                        clears[count++].clearValue = clear[2];
                    }
                    clears[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                    clears[count++].clearValue = clear[1];
                    const VkClearRect rect{ scissor, 0, 1 };
                    vkCmdClearAttachments(frame.mCommands, count, clears.data(), 1, &rect);
                }
                vkCmdSetViewport(frame.mCommands, 0, 1, &viewport);
                vkCmdSetScissor(frame.mCommands, 0, 1, &scissor);
                VkPipeline boundPipeline = VK_NULL_HANDLE;
                std::size_t boundRaster = std::numeric_limits<std::size_t>::max();
                VkDescriptorSet boundTexture = VK_NULL_HANDLE;
                VkDescriptorSet boundMask = VK_NULL_HANDLE;
                VkDescriptorSet boundData = VK_NULL_HANDLE;
                VkBuffer boundVertices = VK_NULL_HANDLE;
                VkBuffer boundIndices = VK_NULL_HANDLE;
                VkIndexType boundIndexType = VK_INDEX_TYPE_UINT32;
                VkDeviceSize boundVertexOffset = 0, boundIndexOffset = 0;
                std::optional<std::array<float, 8>> boundFog;
                vkCmdPushConstants(frame.mCommands, mPipelineLayout,
                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof(Render::SceneEnvironment),
                    &view.mEnvironment);
                std::optional<std::array<float, 2>> boundDepthBias;
                const auto emptyDepth = mEmptyWaterSet;
                VkDescriptorSet boundExtra = VK_NULL_HANDLE;
                VkDescriptorSet boundLegacy = VK_NULL_HANDLE;
                bool boundLegacyPbr = false;
                VkDescriptorSet boundSoftDepth = VK_NULL_HANDLE;
                bool boundSoftDepthPbr = false;
                if (!mPrepared.empty())
                {
                    vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipelineLayout, 3, 1,
                        &emptyDepth, 0, nullptr);
                    boundExtra = emptyDepth;
                    ++mDrawStats.mStateBinds;
                }
                if (mBindless && view.mCount)
                {
                    // Every texture of every draw in this pass, bound once.
                    vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipelineLayout, 0, 1,
                        &mBindless->mSet, 0, nullptr);
                    ++mDrawStats.mStateBinds;
                }
                // Recording order: submission order, except that grouping may
                // reorder runs of opaque depth-tested draws (sortOpaqueRuns).
                // Instance indices (firstInstance) always stay the original ones.
                mDrawOrder.resize(view.mCount);
                std::iota(mDrawOrder.begin(), mDrawOrder.end(), static_cast<std::uint32_t>(view.mFirst));
                if (mGroupDraws && mOptions.mSortOpaqueDraws)
                    sortOpaqueRuns(mDrawOrder, !view.mTarget || view.mTarget->mDepth);
                else
                    mOpaqueRuns.clear();
                mPrepassGroups.clear();
                if (view.mDepthPrepass)
                    groupPrepasses(mDrawOrder);
                std::size_t nextPrepass = 0;
                bool savedWorldDepth = false;
                bool savedWaterDepth = false;
                bool savedTerrain = false;
                bool savedSoftDepth = false;
                bool softDepthInitialized = false;
                // Per-category GPU timings: consecutive bottom-of-pipe
                // timestamps delimit the regions; one is written whenever the
                // kind of content being recorded changes.
                bool categoryTimings = view.mCategoryTimings && mDiagnostics && frame.mQueries;
                const std::string_view categoryLabel = view.mLabel.empty() ? std::string_view("Scene") : view.mLabel;
                int openCategory = -1;
                std::size_t openRegion = 0;
                const auto markCategory = [&](int category) {
                    if (!categoryTimings || category == openCategory)
                        return;
                    if (frame.mQueryCount + 64 > TimingQueries)
                    {
                        // Out of queries: close the open region and stop.
                        category = -1;
                        categoryTimings = false;
                        if (openCategory < 0)
                            return;
                    }
                    const auto query = frame.mQueryCount++;
                    vkCmdWriteTimestamp(
                        frame.mCommands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, frame.mQueries, query);
                    if (openCategory >= 0)
                        frame.mRegions[openRegion].mEnd = query;
                    openCategory = category;
                    if (category >= 0)
                    {
                        openRegion = frame.mRegions.size();
                        std::string name(categoryLabel);
                        name += ": ";
                        name += TimingCategoryNames[static_cast<std::size_t>(category)];
                        frame.mRegions.push_back({ std::move(name), query, query });
                    }
                };
                const auto resume = [&](VkRenderPass renderPass) {
                    if (view.mTarget)
                        for (const auto& image : { view.mTarget, view.mTarget->mNormals })
                        {
                            if (!image)
                                continue;
                            auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                            barrier.image = image->mImage;
                            barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            barrier.dstAccessMask
                                = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                            vkCmdPipelineBarrier(frame.mCommands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                        }
                    pass.renderPass = renderPass;
                    vkCmdBeginRenderPass(frame.mCommands, &pass, VK_SUBPASS_CONTENTS_INLINE);
                };
                // Terrain occluder shell. With terrain blending the terrain (and
                // the groundcover drawn with it) is shaded before any static,
                // so that the snapshot holds terrain colour under the statics
                // that fade into it: without help every terrain pixel later
                // covered by a building, rock or actor is shaded in full and
                // then overdrawn. Before the terrain run, the solid surfaces
                // drawn after the snapshot are therefore laid down depth-only,
                // pushed away from the viewer by more than the blending
                // distance. Terrain farther behind a solid than that fails the
                // depth test; terrain within the blending range of a surface
                // still passes and reaches the snapshot. Where the shell
                // survives in the snapshot's depth, the blend sees terrain
                // farther away than its range and leaves the surface alone,
                // which is what the terrain hidden there would have produced.
                // The real surfaces are nearer than their shell and replace it.
                std::size_t shellAt = std::numeric_limits<std::size_t>::max();
                std::size_t shellFrom = shellAt;
                const float shellDistance = 1.25f * std::max(view.mEnvironment.mViewUp[3], 1.f) + 2.f;
                if (view.mDepthPrepass && view.mTerrainSnapshot && mOptions.mPbr && mOptions.mTerrainOccluders
                    && frame.mTerrainColor && frame.mTerrainDepth && view.mEnvironment.mDepthProjection[2] != 0)
                {
                    for (std::size_t i = 0; i < mDrawOrder.size() && shellFrom == shellAt; ++i)
                        if (mPrepared[mDrawOrder[i]].mTerrainBlend)
                            shellFrom = i;
                    // From the first opaque run on: the terrain, its blended
                    // layers and the groundcover. Whatever is drawn in between
                    // and fails against the shell would be covered anyway by
                    // the solid surface drawn later.
                    if (shellFrom != shellAt && !mOpaqueRuns.empty() && mOpaqueRuns.front().mBegin < shellFrom)
                        shellAt = mOpaqueRuns.front().mBegin;
                }
                const auto drawInstances = [&](const PreparedDraw& draw) {
                    // One draw for every placement. gl_InstanceIndex counts
                    // placements, so the draw's record names its InstanceData.
                    const std::array buffers{ draw.mInstanceCommand ? frame.mVisibleInstances->mBuffer
                                                                    : draw.mInstanceBuffer,
                        frame.mInstancedDraws->mBuffer };
                    const std::array<VkDeviceSize, 2> offsets{ draw.mInstanceCommand
                            ? VkDeviceSize{ draw.mVisibleFirst } * sizeof(Render::MeshInstance)
                            : draw.mInstanceBinding,
                        VkDeviceSize{ draw.mInstancedRecord } * sizeof(InstancedDrawRecord) };
                    vkCmdBindVertexBuffers(frame.mCommands, 1, 2, buffers.data(), offsets.data());
                    if (draw.mInstanceCommand)
                        vkCmdDrawIndexedIndirect(frame.mCommands, frame.mInstanceCommands->mBuffer,
                            VkDeviceSize{ *draw.mInstanceCommand } * sizeof(VkDrawIndexedIndirectCommand), 1,
                            sizeof(VkDrawIndexedIndirectCommand));
                    else
                        vkCmdDrawIndexed(frame.mCommands, draw.mIndexCount, draw.mInstanceCount, draw.mFirstIndex,
                            draw.mBaseVertex, 0);
                    ++mDrawStats.mStateBinds;
                    ++mDrawStats.mDrawCalls;
                };
                // Draws mPrepassOrder depth-only: a group's depth pre-pass, or
                // (shell) the terrain occluder shell, pushed away from the
                // viewer by shellDistance.
                const auto recordDepthOnly = [&](bool shell, float shellDistance) {
                    // Fewest state changes, and original order within a
                    // state so runs of one mesh still merge into a command.
                    const auto prepassState = [&](std::uint32_t index) {
                        const auto& member = mPrepared[index];
                        return std::tuple{ (shell ? member.mShellPipeline : member.mPrepassPipeline), member.mRasterKey,
                            handleBits(member.mVertexBuffer), member.mVertexBinding,
                            handleBits(member.mIndexBuffer), member.mIndexBinding,
                            static_cast<std::uint32_t>(member.mIndexType) };
                    };
                    std::sort(mPrepassOrder.begin(), mPrepassOrder.end(),
                        [&](std::uint32_t left, std::uint32_t right) {
                            const auto a = prepassState(left), b = prepassState(right);
                            return a != b ? a < b : left < right;
                        });
                    const bool hasDepth = !view.mTarget || view.mTarget->mDepth;
                    vkCmdSetDepthBias(frame.mCommands, view.mReversedDepth ? -PrepassDepthBias : PrepassDepthBias,
                        0, view.mReversedDepth ? -PrepassDepthSlopeBias : PrepassDepthSlopeBias);
                    {
                        // Every data set of the frame binds the same instance
                        // buffer; the vertex stage reads nothing else.
                        const auto& head = mPrepared[mPrepassOrder.front()];
                        vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipelineLayout,
                            2, 1, &head.mDataDescriptor, 0, nullptr);
                        // No fragment stage reads the per-draw fog block; the
                        // occluder shell's vertex stage finds its distance there.
                        const std::array<float, 8> constants{ shellDistance };
                        vkCmdPushConstants(frame.mCommands, mPipelineLayout,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, constants.data());
                        ++mDrawStats.mStateBinds;
                    }
                    VkPipeline prepassPipeline = VK_NULL_HANDLE;
                    for (std::size_t i = 0; i < mPrepassOrder.size();)
                    {
                        const auto& member = mPrepared[mPrepassOrder[i]];
                        const auto state = prepassState(mPrepassOrder[i]);
                        std::size_t stateEnd = i + 1;
                        while (!member.mInstanceCount && stateEnd < mPrepassOrder.size()
                            && prepassState(mPrepassOrder[stateEnd]) == state)
                            ++stateEnd;
                        if (prepassPipeline != mPipelines[(shell ? member.mShellPipeline : member.mPrepassPipeline)])
                        {
                            prepassPipeline = mPipelines[(shell ? member.mShellPipeline : member.mPrepassPipeline)];
                            vkCmdBindPipeline(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, prepassPipeline);
                            ++mDrawStats.mStateBinds;
                        }
                        // Exactly the member's own face culling and depth
                        // comparison: depth laid down by faces the shading
                        // draw culls would never be shaded.
                        mSetCullMode(frame.mCommands,
                            (member.mRasterKey / 2) % 2 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
                        mSetFrontFace(frame.mCommands,
                            Render::counterClockwiseFrontFace(!view.mTarget, member.mRasterKey % 2 != 0)
                                ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                : VK_FRONT_FACE_CLOCKWISE);
                        mSetDepthTest(frame.mCommands, hasDepth);
                        mSetDepthWrite(frame.mCommands, hasDepth);
                        constexpr std::array compare{ VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_NEVER,
                            VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_EQUAL,
                            VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER };
                        mSetDepthCompare(frame.mCommands, compare[member.mRasterKey / CompareStride]);
                        vkCmdBindVertexBuffers(
                            frame.mCommands, 0, 1, &member.mVertexBuffer, &member.mVertexBinding);
                        vkCmdBindIndexBuffer(
                            frame.mCommands, member.mIndexBuffer, member.mIndexBinding, member.mIndexType);
                        mDrawStats.mStateBinds += 2;
                        if (member.mInstanceCount)
                        {
                            drawInstances(member);
                            i = stateEnd;
                            continue;
                        }
                        mGroupCommands.clear();
                        for (std::size_t j = i; j < stateEnd;)
                        {
                            const auto index = mPrepassOrder[j];
                            const auto& command = mPrepared[index];
                            std::size_t k = j + 1;
                            while (k < stateEnd && mPrepassOrder[k] == mPrepassOrder[k - 1] + 1
                                && mPrepared[mPrepassOrder[k]].mMesh == command.mMesh
                                && mPrepared[mPrepassOrder[k]].mIndexCount == command.mIndexCount)
                                ++k;
                            mGroupCommands.push_back({ command.mIndexCount, static_cast<std::uint32_t>(k - j),
                                command.mFirstIndex, command.mBaseVertex, index });
                            j = k;
                        }
                        if (mGroupCommands.size() == 1 || !mMultiDrawIndirect)
                        {
                            for (const auto& command : mGroupCommands)
                                vkCmdDrawIndexed(frame.mCommands, command.indexCount, command.instanceCount,
                                    command.firstIndex, command.vertexOffset, command.firstInstance);
                            mDrawStats.mDrawCalls += mGroupCommands.size();
                        }
                        else
                        {
                            if (indirectCommands + mGroupCommands.size() > frame.mIndirectCapacity)
                                throw std::logic_error(
                                    "Vulkan indirect commands exceed the frame's command capacity");
                            std::memcpy(frame.mIndirect->mMemory.mapped()
                                    + indirectCommands * sizeof(VkDrawIndexedIndirectCommand),
                                mGroupCommands.data(),
                                mGroupCommands.size() * sizeof(VkDrawIndexedIndirectCommand));
                            for (std::size_t done = 0; done < mGroupCommands.size();)
                            {
                                const auto count = static_cast<std::uint32_t>(
                                    std::min<std::size_t>(mGroupCommands.size() - done, mMaxDrawIndirectCount));
                                vkCmdDrawIndexedIndirect(frame.mCommands, frame.mIndirect->mBuffer,
                                    (indirectCommands + done) * sizeof(VkDrawIndexedIndirectCommand), count,
                                    sizeof(VkDrawIndexedIndirectCommand));
                                ++mDrawStats.mDrawCalls;
                                ++mDrawStats.mIndirectCalls;
                                done += count;
                            }
                            mDrawStats.mIndirectCommands += mGroupCommands.size();
                            indirectCommands += mGroupCommands.size();
                        }
                        i = stateEnd;
                    }
                    mDrawStats.mPrepassDraws += mPrepassOrder.size();
                    // The shading draws rebind everything changed here.
                    boundPipeline = VK_NULL_HANDLE;
                    boundRaster = std::numeric_limits<std::size_t>::max();
                    boundDepthBias.reset();
                    boundData = VK_NULL_HANDLE;
                    boundLegacy = VK_NULL_HANDLE;
                    boundLegacyPbr = false;
                    boundSoftDepth = VK_NULL_HANDLE;
                    boundSoftDepthPbr = false;
                    boundVertices = VK_NULL_HANDLE;
                    boundIndices = VK_NULL_HANDLE;
                    boundFog.reset();
                };
                // Ambient occlusion (Render::AmbientOcclusionFrame), before
                // anything is shaded: the world's solid surfaces depth-only,
                // the occlusion traced from that depth, then the depth cleared
                // so that the pass itself draws exactly as it would without
                // (the terrain snapshot needs terrain-only depth, which a
                // pre-pass kept in place would not leave). The surface
                // shaders sample the result at their own pixel.
                if (view.mAmbientOcclusion)
                {
                    mPrepassOrder.clear();
                    for (const auto index : mDrawOrder)
                    {
                        // World surfaces only: a depth clear (the first-person
                        // view) starts another depth range and projection.
                        if (mPrepared[index].mClearDepthBefore)
                            break;
                        if (mPrepared[index].mOcclusionDepth)
                            mPrepassOrder.push_back(index);
                    }
                    if (!mPrepassOrder.empty())
                    {
                        markCategory(static_cast<int>(TimingCategory::AmbientOcclusionDepth));
                        recordDepthOnly(false, 0.f);
                        markCategory(-1);
                    }
                    vkCmdEndRenderPass(frame.mCommands);
                    recordAmbientOcclusion(
                        frame, view.mTarget ? *view.mTarget->mDepth : *mDepthImages[mFrameIndex], view, viewport);
                    resume(view.mTarget ? mTargetPasses[targetSlot].mResume : mMainResumePass);
                    VkClearAttachment depth{};
                    depth.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                    depth.clearValue.depthStencil = { view.mReversedDepth ? 0.f : 1.f, 0 };
                    const VkClearRect rect{ scissor, 0, 1 };
                    vkCmdClearAttachments(frame.mCommands, 1, &depth, 1, &rect);
                    vkCmdSetViewport(frame.mCommands, 0, 1, &viewport);
                    vkCmdSetScissor(frame.mCommands, 0, 1, &scissor);
                    // The compute passes pushed their own constants over the
                    // scene's: the view's environment again (the draws push
                    // their fog block themselves).
                    vkCmdPushConstants(frame.mCommands, mPipelineLayout,
                        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 32,
                        sizeof(Render::SceneEnvironment), &view.mEnvironment);
                    boundFog.reset();
                    boundPipeline = VK_NULL_HANDLE;
                    boundRaster = std::numeric_limits<std::size_t>::max();
                    boundDepthBias.reset();
                    boundLegacy = VK_NULL_HANDLE;
                    boundLegacyPbr = false;
                    boundSoftDepth = VK_NULL_HANDLE;
                    boundSoftDepthPbr = false;
                }
                for (std::size_t position = 0; position < mDrawOrder.size();)
                {
                    const std::size_t first = mDrawOrder[position];
                    const auto& draw = mPrepared[first];
                    if (view.mBloomSources && draw.mClearDepthBefore)
                    {
                        // Render::Draw::Bloom::Hands
                        if (!handDepth)
                        {
                            ++position;
                            continue;
                        }
                        bloomDepth = handDepth;
                    }
                    if (view.mSoftParticles && view.mSoftDepth
                        && (draw.mFreshSoftDepth
                            || (!savedSoftDepth && (draw.mSoftParticles || draw.mClearDepthBefore))))
                    {
                        // Opaque scene depth before blended/particle draws, for
                        // soft particle intersection fades (OpenGL opaqueDepthTex).
                        markCategory(static_cast<int>(TimingCategory::Transparent));
                        vkCmdEndRenderPass(frame.mCommands);
                        const auto& depthSource = view.mTarget ? view.mTarget->mDepth : mDepthImages[mFrameIndex];
                        copyDepth(frame.mCommands, *depthSource, *view.mSoftDepth, softDepthInitialized, &scissor);
                        resume(view.mTarget ? mTargetPasses[targetSlot].mResume : mMainResumePass);
                        savedSoftDepth = true;
                        vkCmdSetViewport(frame.mCommands, 0, 1, &viewport);
                        vkCmdSetScissor(frame.mCommands, 0, 1, &scissor);
                        boundPipeline = VK_NULL_HANDLE;
                        boundRaster = std::numeric_limits<std::size_t>::max();
                        boundDepthBias.reset();
                        boundLegacy = VK_NULL_HANDLE;
                        boundLegacyPbr = false;
                        boundSoftDepth = VK_NULL_HANDLE;
                        boundSoftDepthPbr = false;
                    }
                    // For water, and for the wet ground of the next frame
                    // (mRainHistory): the world, before rain and hands.
                    const bool snapshotForRain = view.mRain && view.mWaterDepth
                        && (draw.mClearDepthBefore || (!view.mWater && draw.mSoftParticles));
                    if ((draw.mWater || snapshotForRain) && !savedWaterDepth)
                    {
                        markCategory(static_cast<int>(TimingCategory::WaterSnapshot));
                        vkCmdEndRenderPass(frame.mCommands);
                        const auto& source = view.mTarget ? view.mTarget->mDepth : mDepthImages[mFrameIndex];
                        auto& initialized
                            = view.mTarget ? view.mTarget->mWaterDepthInitialized : frame.mWaterDepthInitialized;
                        copyDepth(frame.mCommands, *source, *view.mWaterDepth, initialized, &scissor);
                        if (view.mWaterColor && view.mWaterDepth->mWaterColor)
                        {
                            // Scene colour before water, traced by screen-space reflections.
                            if (view.mTarget)
                                copyColor(frame.mCommands, view.mTarget->mImage,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, *view.mWaterDepth->mWaterColor,
                                    view.mWaterDepth->mWaterColorInitialized, &scissor);
                            else
                                copyColor(frame.mCommands, mSwapchainImages[imageIndex],
                                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                    *view.mWaterDepth->mWaterColor, view.mWaterDepth->mWaterColorInitialized,
                                    &scissor);
                        }
                        // LOAD both color and depth. Clearing depth here would
                        // let later transparent draws show through the terrain.
                        resume(view.mTarget ? mTargetPasses[targetSlot].mResume : mMainResumePass);
                        savedWaterDepth = true;
                        if (view.mRain && mRainFrame && view.mWaterColor && view.mWaterDepth->mWaterColor
                            && mRainFrame->mDepthProjection[1] != 0)
                        {
                            const auto& image = *view.mWaterDepth;
                            mRainHistory = { view.mWaterDepth, mRainFrame, mSubmission,
                                { .5f * viewport.width / image.mWidth, .5f * viewport.height / image.mHeight,
                                    (viewport.x + .5f * viewport.width) / image.mWidth,
                                    (viewport.y + .5f * viewport.height) / image.mHeight } };
                        }
                    }
                    if (draw.mClearDepthBefore && view.mPreserveWorldDepth && view.mTarget && view.mTarget->mWorldDepth
                        && !savedWorldDepth)
                    {
                        vkCmdEndRenderPass(frame.mCommands);
                        copyWorldDepth(frame.mCommands, *view.mTarget, &scissor);
                        savedWorldDepth = true;
                        // Preserve color/normals and clear depth for the weapon.
                        resume(mTargetPasses[targetSlot].mLoad);
                    }
                    else if (draw.mClearDepthBefore && (!view.mTarget || view.mTarget->mDepth))
                    {
                        VkClearAttachment depth{};
                        depth.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                        depth.clearValue.depthStencil = { view.mReversedDepth ? 0.f : 1.f, 0 };
                        const VkClearRect rect{ scissor, 0, 1 };
                        vkCmdClearAttachments(frame.mCommands, 1, &depth, 1, &rect);
                    }
                    if (draw.mTerrainBlend && !savedTerrain && frame.mTerrainColor && frame.mTerrainDepth)
                    {
                        // Terrain is ordered first, so this captures terrain-only
                        // colour and depth for every blended static that follows.
                        markCategory(static_cast<int>(TimingCategory::TerrainSnapshot));
                        vkCmdEndRenderPass(frame.mCommands);
                        const auto& depthSource = view.mTarget ? view.mTarget->mDepth : mDepthImages[mFrameIndex];
                        copyDepth(frame.mCommands, *depthSource, *frame.mTerrainDepth, frame.mTerrainDepthInitialized,
                            &scissor);
                        if (view.mTarget)
                            copyColor(frame.mCommands, view.mTarget->mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, *frame.mTerrainColor,
                                frame.mTerrainColorInitialized, &scissor);
                        else
                            copyColor(frame.mCommands, mSwapchainImages[imageIndex], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, *frame.mTerrainColor,
                                frame.mTerrainColorInitialized, &scissor);
                        resume(view.mTarget ? mTargetPasses[targetSlot].mResume : mMainResumePass);
                        savedTerrain = true;
                        // The resumed pass restarts dynamic state.
                        vkCmdSetViewport(frame.mCommands, 0, 1, &viewport);
                        vkCmdSetScissor(frame.mCommands, 0, 1, &scissor);
                        boundPipeline = VK_NULL_HANDLE;
                        boundRaster = std::numeric_limits<std::size_t>::max();
                        boundDepthBias.reset();
                    }
                    if (position >= shellAt && position < shellFrom)
                    {
                        shellAt = std::numeric_limits<std::size_t>::max();
                        // World surfaces only: a depth clear (the first-person
                        // view) starts another depth range and projection.
                        mPrepassOrder.clear();
                        for (auto member = shellFrom; member < mDrawOrder.size(); ++member)
                        {
                            const auto& occluder = mPrepared[mDrawOrder[member]];
                            if (occluder.mClearDepthBefore)
                                break;
                            if (occluder.mPrepass && occluder.mShellPipeline)
                                mPrepassOrder.push_back(mDrawOrder[member]);
                        }
                        if (!mPrepassOrder.empty())
                        {
                            markCategory(static_cast<int>(TimingCategory::TerrainOccluders));
                            recordDepthOnly(true, shellDistance);
                        }
                    }
                    // A group whose first draw was merged into an earlier
                    // command (after a depth clear) goes without a pre-pass.
                    while (nextPrepass < mPrepassGroups.size() && mPrepassGroups[nextPrepass].first < position)
                        ++nextPrepass;
                    if (nextPrepass < mPrepassGroups.size() && mPrepassGroups[nextPrepass].first == position)
                    {
                        // Depth pre-pass: this group's solid surfaces once more,
                        // depth only and biased away from the viewer, before any
                        // of the group is shaded. The shading draws that follow
                        // are unchanged (same pipelines, depth comparison and
                        // depth writes), so the nearest surface still passes and
                        // the final depth and colour are exactly what they would
                        // be without the pre-pass; hidden fragments now fail the
                        // early depth test instead of being shaded. Any snapshot
                        // this position needs was taken above.
                        const auto [groupBegin, groupEnd] = mPrepassGroups[nextPrepass++];
                        markCategory(static_cast<int>(TimingCategory::DepthPrepass));
                        mPrepassOrder.clear();
                        for (auto member = groupBegin; member < groupEnd; ++member)
                            if (mPrepared[mDrawOrder[member]].mPrepass)
                                mPrepassOrder.push_back(mDrawOrder[member]);
                        recordDepthOnly(false, 0.f);
                    }
                    // [position, end) shares every bound state. Grouped: any mesh
                    // and (bindless) any texture, drawn by indirect commands.
                    // Otherwise the original run of instances of one mesh.
                    std::size_t end = position + 1;
                    markCategory(static_cast<int>(draw.mTimingCategory));
                    if (mGroupDraws)
                        while (end < mDrawOrder.size() && groupCompatible(draw, mPrepared[mDrawOrder[end]])
                            && (!categoryTimings || mPrepared[mDrawOrder[end]].mTimingCategory == draw.mTimingCategory))
                            ++end;
                    else
                        while (end < mDrawOrder.size())
                        {
                            const auto& next = mPrepared[mDrawOrder[end]];
                            if (draw.alone() || next.alone() || next.mMesh != draw.mMesh
                                || next.mPipeline != draw.mPipeline
                                || next.mRasterKey != draw.mRasterKey || next.mIndexCount != draw.mIndexCount
                                || next.mFog != draw.mFog || next.mDepthBias != draw.mDepthBias
                                || next.mDataDescriptor != draw.mDataDescriptor
                                || next.mPbrDescriptor != draw.mPbrDescriptor
                                || next.mLegacyDescriptor != draw.mLegacyDescriptor || next.mClearDepthBefore
                                || next.mTerrainBlend != draw.mTerrainBlend
                                || (!mBindless && (next.mTexture != draw.mTexture || next.mMask != draw.mMask)))
                                break;
                            ++end;
                        }
                    if (boundPipeline != mPipelines[draw.mPipeline])
                    {
                        boundPipeline = mPipelines[draw.mPipeline];
                        vkCmdBindPipeline(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, boundPipeline);
                        ++mDrawStats.mStateBinds;
                    }
                    if (mDynamicRaster && boundRaster != draw.mRasterKey)
                    {
                        boundRaster = draw.mRasterKey;
                        mSetCullMode(
                            frame.mCommands, (boundRaster / 2) % 2 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
                        mSetFrontFace(frame.mCommands,
                            Render::counterClockwiseFrontFace(!view.mTarget, boundRaster % 2 != 0)
                                ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                : VK_FRONT_FACE_CLOCKWISE);
                        const auto depthMode = (boundRaster / DepthStride) % 3;
                        const bool hasDepth = !view.mTarget || view.mTarget->mDepth;
                        mSetDepthTest(frame.mCommands, hasDepth && depthMode != 0);
                        mSetDepthWrite(frame.mCommands, hasDepth && depthMode == 2);
                        constexpr std::array compare{ VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS,
                            VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
                            VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER };
                        mSetDepthCompare(frame.mCommands, compare[boundRaster / CompareStride]);
                    }
                    if (!boundDepthBias || *boundDepthBias != draw.mDepthBias)
                    {
                        vkCmdSetDepthBias(frame.mCommands, draw.mDepthBias[0], 0, draw.mDepthBias[1]);
                        boundDepthBias = draw.mDepthBias;
                    }
                    if (boundData != draw.mDataDescriptor)
                    {
                        boundData = draw.mDataDescriptor;
                        vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipelineLayout, 2, 1,
                            &boundData, 0, nullptr);
                        ++mDrawStats.mStateBinds;
                    }
                    if (!boundFog || *boundFog != draw.mFog)
                    {
                        vkCmdPushConstants(frame.mCommands, mPipelineLayout,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, draw.mFog.data());
                        boundFog = draw.mFog;
                    }
                    // Bindless draws read their texture slots from instance data.
                    if (!mBindless
                        && (boundTexture != draw.mTexture->mDescriptor || boundMask != draw.mMask->mDescriptor))
                    {
                        boundTexture = draw.mTexture->mDescriptor;
                        boundMask = draw.mMask->mDescriptor;
                        const std::array descriptors{ boundTexture, boundMask };
                        vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipelineLayout, 0, 2,
                            descriptors.data(), 0, nullptr);
                        ++mDrawStats.mStateBinds;
                    }
                    const auto extra = draw.mPbrDescriptor ? draw.mPbrDescriptor
                        : savedWaterDepth                  ? view.mWaterDepth->mDescriptor
                                                           : emptyDepth;
                    if (boundExtra != extra)
                    {
                        boundExtra = extra;
                        vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            draw.mPbrDescriptor ? mPbrPipelineLayout : mPipelineLayout, 3, 1, &boundExtra, 0, nullptr);
                        ++mDrawStats.mStateBinds;
                    }
                    if (!mBindless)
                    {
                        const bool pbrLayout = draw.mPbrDescriptor != VK_NULL_HANDLE;
                        if (boundLegacy != draw.mLegacyDescriptor || boundLegacyPbr != pbrLayout)
                        {
                            boundLegacy = draw.mLegacyDescriptor;
                            boundLegacyPbr = pbrLayout;
                            vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pbrLayout ? mPbrPipelineLayout : mPipelineLayout, 4, 1, &boundLegacy, 0, nullptr);
                            ++mDrawStats.mStateBinds;
                        }
                    }
                    {
                        const VkDescriptorSet softDepthSet
                            = savedSoftDepth && view.mSoftDepth ? view.mSoftDepth->mDescriptor
                            : view.mBloomSources && bloomDepth  ? bloomDepth->mDescriptor
                                                                : mEmptySoftDepthSet;
                        const bool pbrLayout = draw.mPbrDescriptor != VK_NULL_HANDLE;
                        if (boundSoftDepth != softDepthSet || boundSoftDepthPbr != pbrLayout)
                        {
                            boundSoftDepth = softDepthSet;
                            boundSoftDepthPbr = pbrLayout;
                            vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pbrLayout ? mPbrPipelineLayout : mPipelineLayout, 5, 1, &boundSoftDepth, 0, nullptr);
                            ++mDrawStats.mStateBinds;
                        }
                    }
                    if (draw.mCasters)
                    {
                        for (const auto& batch : draw.mCasters->mBatches)
                        {
                            const VkDeviceSize start = 0;
                            vkCmdBindVertexBuffers(frame.mCommands, 0, 1, &batch.mVertices, &start);
                            vkCmdBindIndexBuffer(frame.mCommands, batch.mIndices, 0, batch.mIndexType);
                            mSetCullMode(
                                frame.mCommands, batch.mDoubleSided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
                            mSetFrontFace(frame.mCommands,
                                Render::counterClockwiseFrontFace(!view.mTarget, batch.mFlipWinding)
                                    ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                    : VK_FRONT_FACE_CLOCKWISE);
                            mDrawStats.mStateBinds += 2;
                            for (std::uint32_t done = 0; done < batch.mCount;)
                            {
                                const auto count = std::min(batch.mCount - done, mMaxDrawIndirectCount);
                                vkCmdDrawIndexedIndirect(frame.mCommands, frame.mCasterCommands->mBuffer,
                                    VkDeviceSize{ draw.mCasterFirst + batch.mFirst + done }
                                        * sizeof(VkDrawIndexedIndirectCommand),
                                    count, sizeof(VkDrawIndexedIndirectCommand));
                                ++mDrawStats.mDrawCalls;
                                ++mDrawStats.mIndirectCalls;
                                done += count;
                            }
                            mDrawStats.mIndirectCommands += batch.mCount;
                        }
                        boundVertices = VK_NULL_HANDLE;
                        boundIndices = VK_NULL_HANDLE;
                        boundRaster = std::numeric_limits<std::size_t>::max();
                        position = end;
                        continue;
                    }
                    if (boundVertices != draw.mVertexBuffer || boundVertexOffset != draw.mVertexBinding)
                    {
                        boundVertices = draw.mVertexBuffer;
                        boundVertexOffset = draw.mVertexBinding;
                        vkCmdBindVertexBuffers(frame.mCommands, 0, 1, &boundVertices, &boundVertexOffset);
                        ++mDrawStats.mStateBinds;
                    }
                    if (boundIndices != draw.mIndexBuffer || boundIndexOffset != draw.mIndexBinding
                        || boundIndexType != draw.mIndexType)
                    {
                        boundIndices = draw.mIndexBuffer;
                        boundIndexOffset = draw.mIndexBinding;
                        boundIndexType = draw.mIndexType;
                        vkCmdBindIndexBuffer(frame.mCommands, boundIndices, boundIndexOffset, boundIndexType);
                        ++mDrawStats.mStateBinds;
                    }
                    if (draw.mInstanceCount)
                    {
                        drawInstances(draw);
                        position = end;
                        continue;
                    }
                    if (!mGroupDraws)
                    {
                        vkCmdDrawIndexed(frame.mCommands, draw.mIndexCount, static_cast<std::uint32_t>(end - position),
                            draw.mFirstIndex, draw.mBaseVertex, static_cast<std::uint32_t>(first));
                        ++mDrawStats.mDrawCalls;
                        position = end;
                        continue;
                    }
                    // One command per run of consecutive instances of one mesh;
                    // instance ranges must be contiguous in the instance buffer.
                    mGroupCommands.clear();
                    for (std::size_t i = position; i < end;)
                    {
                        const auto index = mDrawOrder[i];
                        const auto& command = mPrepared[index];
                        std::size_t j = i + 1;
                        while (j < end && mDrawOrder[j] == mDrawOrder[j - 1] + 1
                            && mPrepared[mDrawOrder[j]].mMesh == command.mMesh
                            && mPrepared[mDrawOrder[j]].mIndexCount == command.mIndexCount)
                            ++j;
                        mGroupCommands.push_back({ command.mIndexCount, static_cast<std::uint32_t>(j - i),
                            command.mFirstIndex, command.mBaseVertex, index });
                        i = j;
                    }
                    if (mGroupCommands.size() == 1 || !mMultiDrawIndirect)
                    {
                        // Without multi-draw indirect, grouping still skips rebinding.
                        for (const auto& command : mGroupCommands)
                            vkCmdDrawIndexed(frame.mCommands, command.indexCount, command.instanceCount,
                                command.firstIndex, command.vertexOffset, command.firstInstance);
                        mDrawStats.mDrawCalls += mGroupCommands.size();
                    }
                    else
                    {
                        if (indirectCommands + mGroupCommands.size() > frame.mIndirectCapacity)
                            throw std::logic_error("Vulkan indirect commands exceed the frame's command capacity");
                        std::memcpy(frame.mIndirect->mMemory.mapped()
                                + indirectCommands * sizeof(VkDrawIndexedIndirectCommand),
                            mGroupCommands.data(), mGroupCommands.size() * sizeof(VkDrawIndexedIndirectCommand));
                        for (std::size_t done = 0; done < mGroupCommands.size();)
                        {
                            const auto count = static_cast<std::uint32_t>(
                                std::min<std::size_t>(mGroupCommands.size() - done, mMaxDrawIndirectCount));
                            vkCmdDrawIndexedIndirect(frame.mCommands, frame.mIndirect->mBuffer,
                                (indirectCommands + done) * sizeof(VkDrawIndexedIndirectCommand), count,
                                sizeof(VkDrawIndexedIndirectCommand));
                            ++mDrawStats.mDrawCalls;
                            ++mDrawStats.mIndirectCalls;
                            done += count;
                        }
                        mDrawStats.mIndirectCommands += mGroupCommands.size();
                        indirectCommands += mGroupCommands.size();
                    }
                    position = end;
                }
                markCategory(-1);
                if (view.mEffect)
                {
                    const auto& fullscreen = *mMeshes.get(mFullscreenMesh);
                    const VkDeviceSize offset = fullscreen.mVertices.current()->mRange.offset();
                    vkCmdBindPipeline(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS, view.mEffectPipeline);
                    vkCmdBindDescriptorSets(frame.mCommands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        view.mEffect->mObjects->mLayout, 0, 1, &view.mEffectDescriptor, 0, nullptr);
                    vkCmdBindVertexBuffers(
                        frame.mCommands, 0, 1, &fullscreen.mVertices.current()->mRange.page().mBuffer, &offset);
                    vkCmdBindIndexBuffer(frame.mCommands, fullscreen.mIndices.current()->mRange.page().mBuffer,
                        fullscreen.mIndices.current()->mRange.offset(), fullscreen.mIndexType);
                    vkCmdDrawIndexed(frame.mCommands, 3, 1, 0, 0, 0);
                }
                vkCmdEndRenderPass(frame.mCommands);
                if (view.mBloomDepth && view.mSoftDepth)
                {
                    // Nothing in this pass needed its depth before.
                    if (!savedSoftDepth)
                        copyDepth(frame.mCommands, view.mTarget ? *view.mTarget->mDepth : *mDepthImages[mFrameIndex],
                            *view.mSoftDepth, softDepthInitialized, &scissor);
                    bloomDepth = view.mSoftDepth.get();
                    handDepth = view.mHandDepth.get();
                    if (handDepth)
                    {
                        // What was drawn since the depth was cleared for them.
                        bool initialized = false;
                        copyDepth(frame.mCommands, view.mTarget ? *view.mTarget->mDepth : *mDepthImages[mFrameIndex],
                            *view.mHandDepth, initialized, &scissor);
                    }
                }
                if (view.mPreserveWorldDepth && view.mTarget && view.mTarget->mWorldDepth && !savedWorldDepth)
                    copyWorldDepth(frame.mCommands, *view.mTarget, &scissor);
                if (view.mTarget)
                    for (const auto& attachment : { view.mTarget, view.mTarget->mNormals })
                        if (attachment)
                        {
                            attachment->mWriter = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                            attachment->mVisible = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                        }
                if (view.mGenerateMipmaps)
                    view.mTarget->mMipsDirty = true;
                if (view.mTarget && view.mTarget->mDepth)
                {
                    view.mTarget->mDepth->mWriter
                        = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    view.mTarget->mDepth->mReaders = 0;
                }
                if (view.mTarget && view.mTarget->mDepth && !discardDepth)
                {
                    view.mTarget->mDepth->mDepthReadOnly = true;
                    auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
                    view.mTarget->mDepth->mWriter
                        = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    view.mTarget->mDepth->mVisible = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                    barrier.image = view.mTarget->mDepth->mImage;
                    barrier.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    barrier.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                    if (mDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT)
                        barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
                    vkCmdPipelineBarrier(frame.mCommands,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                }
                endTiming(frame, timing);
                if (view.mOcclusionTag && (!view.mTarget || view.mTarget->mDepth))
                {
                    const Image& depth = view.mTarget ? *view.mTarget->mDepth : *mDepthImages[mFrameIndex];
                    recordOcclusionDepth(frame, depth, !view.mTarget, windowDepthReadable, view, view.mOcclusionTag);
                    if (view.mTarget)
                        view.mTarget->mDepth->mReaders |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                }
#ifdef OPENMW_VULKAN_FSR
                if (upscale && &view == &mPreparedPasses[upscaleAfter])
                {
                    const auto& scene = mPreparedPasses[upscaleScene];
                    const Image& depth = scene.mTarget ? *scene.mTarget->mDepth : *mDepthImages[mFrameIndex];
                    recordUpscale(frame, imageIndex, *upscale, depth, !scene.mTarget, windowDepthReadable,
                        scene.mEnvironment.mDepthProjection);
                    if (scene.mTarget)
                        scene.mTarget->mDepth->mReaders |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                }
#endif
            }
            if (capture.atEnd())
                recordCapture(frame.mCommands, imageIndex);
            std::optional<std::uint32_t> interpolatedImage;
#ifdef OPENMW_VULKAN_FSR
            if (upscale && upscale->mFrameGeneration && mUpscaler.mInterpolation)
            {
                if (!mSwapchainForFrameGeneration)
                {
                    mWantFrameGenerationImages = true;
                    mResize = true; // Recreate with an extra image before the next frame.
                }
                // A second image for the generated frame. Without one available
                // right now this frame is presented without interpolation.
                std::uint32_t second = 0;
                const auto status
                    = vkAcquireNextImageKHR(mDevice, mSwapchain, 0, frame.mAcquired2, VK_NULL_HANDLE, &second);
                if ((status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) && second != imageIndex)
                {
                    recordInterpolation(frame, imageIndex, second, *upscale);
                    interpolatedImage = second;
                }
            }
#endif
            check(vkEndCommandBuffer(frame.mCommands), "Finish Vulkan frame");
            mLastDrawStats = mDrawStats;
            // Blits as well as attachment writes touch acquired images.
            constexpr std::array<VkPipelineStageFlags, 2> waitStages{
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT
            };
            const std::array waitSemaphores{ frame.mAcquired, frame.mAcquired2 };
            const std::array signalSemaphores{ mPresented[imageIndex],
                interpolatedImage ? mPresented[*interpolatedImage] : VK_NULL_HANDLE };
            auto submit = vkInfo<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            submit.waitSemaphoreCount = interpolatedImage ? 2 : 1;
            submit.pWaitSemaphores = waitSemaphores.data();
            submit.pWaitDstStageMask = waitStages.data();
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &frame.mCommands;
            submit.signalSemaphoreCount = interpolatedImage ? 2 : 1;
            submit.pSignalSemaphores = signalSemaphores.data();
            check(vkResetFences(mDevice, 1, &frame.mFence), "Reset frame fence");
            const auto submitted = vkQueueSubmit(mGraphicsQueue, 1, &submit, frame.mFence);
            if (submitted != VK_SUCCESS)
            {
                mFailed = true;
                check(submitted, "Submit Vulkan frame");
            }
            mImageFences[imageIndex] = frame.mFence;
            mSwapchainInitialized[imageIndex] = windowWritten;
            if (interpolatedImage)
            {
                mImageFences[*interpolatedImage] = frame.mFence;
                mSwapchainInitialized[*interpolatedImage] = true;
            }
            frame.mAcquiredImage.reset();
            if (mCaptureRequested)
            {
                mCaptureFrame = mFrameIndex;
                mCaptureExtent = mExtent;
                mCaptureFormat = mColorFormat;
                mCaptureRequested = false;
            }
            if (interpolatedImage)
            {
                // The generated frame sits between the previous and this frame;
                // FIFO presentation then shows each for one refresh interval.
                auto generated = vkInfo<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
                generated.waitSemaphoreCount = 1;
                generated.pWaitSemaphores = &mPresented[*interpolatedImage];
                generated.swapchainCount = 1;
                generated.pSwapchains = &mSwapchain;
                generated.pImageIndices = &*interpolatedImage;
                const auto result = vkQueuePresentKHR(mPresentQueue, &generated);
                if (result == VK_ERROR_OUT_OF_DATE_KHR)
                    mResize = true;
                else if (result != VK_SUBOPTIMAL_KHR)
                    check(result, "Present generated Vulkan frame");
            }
            auto present = vkInfo<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores = &mPresented[imageIndex];
            present.swapchainCount = 1;
            present.pSwapchains = &mSwapchain;
            present.pImageIndices = &imageIndex;
            const auto presented = vkQueuePresentKHR(mPresentQueue, &present);
            mFrameIndex = (mFrameIndex + 1) % FramesInFlight;
            if (presented == VK_ERROR_OUT_OF_DATE_KHR)
                mResize = true;
            if (presented == VK_SUBOPTIMAL_KHR || acquired == VK_SUBOPTIMAL_KHR)
                mSurfaceRefresh = true;
            if (presented != VK_ERROR_OUT_OF_DATE_KHR && presented != VK_SUBOPTIMAL_KHR)
                check(presented, "Present Vulkan frame");
            return true;
        }
    }

    std::unique_ptr<Render::Backend> createBackend(const Render::BackendOptions& options)
    {
        auto backend = std::make_unique<VulkanBackend>(options);
        backend->initialize();
        return backend;
    }
}
