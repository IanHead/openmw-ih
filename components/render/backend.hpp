#ifndef OPENMW_COMPONENTS_RENDER_BACKEND_H
#define OPENMW_COMPONENTS_RENDER_BACKEND_H

#include <array>
#include <cmath>
#include <bit>
#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct SDL_Window;

namespace Render
{
    // OSG texture units are dense indices in per-state arrays, not Vulkan
    // descriptor capacities. Keep the scene bridge's address space compact;
    // effect descriptor limits are checked separately by the native backend.
    constexpr std::uint32_t sceneTextureUnitCount(std::uint32_t descriptorLimit)
    {
        constexpr std::uint32_t SceneTextureUnits = 32;
        return descriptorLimit < SceneTextureUnits ? descriptorLimit : SceneTextureUnits;
    }

    inline constexpr std::array<float, 16> IdentityTransform{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    enum class Api
    {
        OpenGL,
        Vulkan,
    };

    constexpr std::string_view getApiName(Api api)
    {
        return api == Api::OpenGL ? "opengl" : "vulkan";
    }

    // Called on the precompiling (rendering owner) thread between completions:
    // pipelines done so far and the bounded total. It may render a frame.
    using PrecompileProgress = std::function<void(std::size_t done, std::size_t total)>;

    struct PrecompileResult
    {
        // Pipelines the request covered, and how many of them were compiled
        // now (the rest already existed). FSR contexts count as one each.
        std::size_t mTotal = 0;
        std::size_t mCreated = 0;
        std::size_t mGraphics = 0;
        std::size_t mCompute = 0;
        std::size_t mUpscaler = 0;
        unsigned mThreads = 0;
    };

    // These operations preserve the engine's ordering of scene updates, focus
    // queries, Lua work and submission. Scene services migrate separately.
    class FrameDriver
    {
    public:
        virtual ~FrameDriver() = default;
        virtual Api api() const = 0;
        virtual bool isDone() const = 0;
        virtual void advance(double simulationTime) = 0;
        virtual unsigned int frameNumber() const = 0;
        virtual void processEvents() = 0;
        virtual void updateScene() = 0;
        virtual void renderFrame() = 0;
        // Join rendering work before destroying the world or asset services.
        virtual void stop() = 0;
        // Compile every pipeline the current settings can use (see
        // Backend::precompile). Blocks; progress runs on the calling thread.
        virtual PrecompileResult precompile(const PrecompileProgress&) { return {}; }
    };

    template <class Tag>
    struct Handle
    {
        std::uint32_t mIndex = ~std::uint32_t{ 0 };
        std::uint32_t mGeneration = 0;
        explicit operator bool() const { return mGeneration != 0; }
        bool operator==(const Handle&) const = default;
    };

    using MeshHandle = Handle<struct MeshTag>;
    using TextureHandle = Handle<struct TextureTag>;
    using EffectHandle = Handle<struct EffectTag>;
    using SkinHandle = Handle<struct SkinTag>;
    using InstanceHandle = Handle<struct InstanceTag>;
    using CasterHandle = Handle<struct CasterTag>;

    enum class TargetFormat : std::uint8_t
    {
        RGBA8,
        RGBA16F,
        R8,
        R16F,
        RG16F,
        RGBA32F,
        RG32F,
        R32F,
        RG8,
        SceneRGBA8,
        SceneRGBA16F,
        // Fullscreen effects do not need depth storage or depth clears.
        ColorRGBA8,
        ColorRGBA16F,
        ShadowMap,
        Count
    };

    constexpr bool targetHasDepth(TargetFormat format)
    {
        return format == TargetFormat::RGBA8 || format == TargetFormat::RGBA16F || format == TargetFormat::SceneRGBA8
            || format == TargetFormat::SceneRGBA16F || format == TargetFormat::ShadowMap;
    }

    enum class EffectBindingKind
    {
        Texture,
        UniformBuffer
    };
    struct EffectBinding
    {
        std::uint32_t mBinding = 0;
        EffectBindingKind mKind = EffectBindingKind::Texture;
        std::uint32_t mSize = 0;
        // Bit 0: vertex, bit 1: fragment. Defaults preserve older callers.
        std::uint8_t mStages = 3;
    };
    struct EffectProgram
    {
        std::span<const std::uint32_t> mVertex;
        std::span<const std::uint32_t> mFragment;
        std::span<const EffectBinding> mBindings;
        // Conservative default for callers without shader reflection.
        bool mVertexTextureReads = true;
    };
    struct EffectInput
    {
        std::uint32_t mBinding = 0;
        TextureHandle mTexture;
        std::span<const std::byte> mData{};
    };

    struct GpuTiming
    {
        std::string mName;
        double mMilliseconds = 0;
    };

    struct EffectDiagnostics
    {
        std::span<const GpuTiming> mGpu;
        std::uint64_t mPipelineMisses = 0;
        std::uint64_t mTargetCreations = 0;
        std::uint64_t mDescriptorUpdates = 0;
        bool mGpuAvailable = false;
    };

    // CPU submission cost of the most recently recorded frame.
    struct DrawDiagnostics
    {
        // Render::Draw entries submitted by the caller.
        std::uint64_t mLogicalDraws = 0;
        // Draw API calls recorded (direct plus indirect), excluding effects.
        std::uint64_t mDrawCalls = 0;
        // Indirect draw calls and the draw commands they executed.
        std::uint64_t mIndirectCalls = 0;
        std::uint64_t mIndirectCommands = 0;
        // Pipeline, descriptor-set and vertex/index buffer bindings.
        std::uint64_t mStateBinds = 0;
        // Draws repeated depth-only ahead of shading (Pass::mDepthPrepass);
        // their calls and commands are included in the counts above.
        std::uint64_t mPrepassDraws = 0;
        bool mBindless = false;
        bool mIndirect = false;
    };

    enum class TextureFormat : std::uint8_t
    {
        RGBA8,
        BC1RGB,
        BC1RGBA,
        BC2,
        BC3,
        BC4,
        BC5,
        BGRA8,
        RGB8,
        BGR8,
        R8,
        RG8,
        Luminance8,
        LuminanceAlpha8,
        Alpha8,
        RGBA32F,
        BC6Unsigned,
        BC6Signed,
        BC7RGBA,
        Count,
    };

    enum class TextureWrap : std::uint8_t
    {
        Repeat,
        Mirror,
        Clamp,
        Border,
    };

    enum class TextureFilter : std::uint8_t
    {
        Nearest,
        Linear,
    };

    enum class BorderColor : std::uint8_t
    {
        TransparentBlack,
        Black,
        White,
    };

    struct SamplerState
    {
        TextureWrap mWrapS = TextureWrap::Repeat;
        TextureWrap mWrapT = TextureWrap::Repeat;
        TextureWrap mWrapR = TextureWrap::Repeat;
        TextureFilter mMinFilter = TextureFilter::Linear;
        TextureFilter mMagFilter = TextureFilter::Linear;
        TextureFilter mMipFilter = TextureFilter::Linear;
        BorderColor mBorderColor = BorderColor::TransparentBlack;
        float mAnisotropy = 1;
        bool mUseMipmaps = true;
        auto operator<=>(const SamplerState&) const = default;
    };

    struct TextureLevel
    {
        std::uint32_t mWidth;
        std::uint32_t mHeight;
        std::span<const std::byte> mBytes;
    };

    struct TextureData
    {
        TextureFormat mFormat = TextureFormat::RGBA8;
        bool mSrgb = false;
        // Only RGBA8 data can request generated mips. Explicit authored levels
        // are retained exactly and take precedence over generation.
        bool mGenerateMipmaps = false;
        std::span<const TextureLevel> mLevels;
    };

    enum class AlphaCompare : std::uint8_t
    {
        Always,
        Never,
        Less,
        LessEqual,
        Equal,
        NotEqual,
        GreaterEqual,
        Greater,
    };

    // The initial raster pipeline consumes packed vertex color and RGBA8
    // textures. Additional material pipelines can use separate vertex layouts.
    struct Vertex
    {
        std::array<float, 3> mPosition;
        std::array<float, 2> mUV;
        std::array<std::uint8_t, 4> mColor{ 255, 255, 255, 255 };
        // Keep authored floating-point alpha exact for EQUAL/NOTEQUAL tests.
        // A negative value selects the packed alpha for ordinary callers.
        float mAlpha = -1;
        std::array<float, 2> mMaskUV{};
        // Third distinct texture-coordinate set (legacy detail/decal maps).
        std::array<float, 2> mUV2{};
        std::array<float, 3> mNormal{ 0, 0, 1 };
    };
    static_assert(sizeof(Vertex) == 56);

    // GPU skinning. A skin is the immutable bind pose, topology and bone
    // influences shared by every instance of one skinned mesh.
    struct SkinInfluence
    {
        std::uint32_t mBone = 0;
        float mWeight = 0;
    };
    static_assert(sizeof(SkinInfluence) == 8);
    struct SkinData
    {
        // Bind-pose vertices; skinning replaces positions and normals only.
        std::span<const Vertex> mVertices;
        std::span<const std::uint32_t> mIndices;
        // Vertex i uses mInfluences[mInfluenceOffsets[i] .. mInfluenceOffsets[i + 1]).
        // A vertex without influences keeps its bind position and normal.
        std::span<const std::uint32_t> mInfluenceOffsets;
        std::span<const SkinInfluence> mInfluences;
        std::uint32_t mBoneCount = 0;
    };
    // First three rows of an affine matrix acting on column vectors:
    // out[j] = dot(row j, (x, y, z, 1)).
    using SkinMatrix = std::array<float, 12>;

    // Hardware instancing. One placement of an instanced mesh: the first three
    // rows of an affine instance-to-model matrix acting on column vectors
    // (model[j] = dot(row j, (x, y, z, 1))). Its linear part, a rotation times
    // a positive uniform scale, also transforms normals.
    struct MeshInstance
    {
        std::array<float, 12> mModelFromInstance{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
    };
    static_assert(sizeof(MeshInstance) == 48);

    // Of the instanced mesh itself, before it is placed: bounding sphere and
    // highest vertex. No radius: unknown, and its placements are never culled.
    struct InstanceBounds
    {
        std::array<float, 3> mCenter{};
        float mRadius = 0;
        float mTop = 0;
    };

    // Animation and distance fade shared by a frame's groundcover (grass),
    // following OpenMW's groundcover shader: wind harmonics by world position
    // and time, bending away from the player, and a fade to nothing at the
    // rendering distance.
    struct GroundcoverState
    {
        // World-space position of the player's feet.
        std::array<float, 3> mPlayerPosition{};
        float mWindSpeed = 0;
        // Simulation seconds; any offset by a multiple of 2 pi is equivalent.
        float mTime = 0;
        // View distances. Alpha fades out between them; instances whose origin
        // lies beyond mFadeEnd are not drawn. A nonpositive end disables both.
        float mFadeStart = 0;
        float mFadeEnd = 0;
        // 0: none, 1: by horizontal distance, 2: also by height above the feet.
        std::uint8_t mStompMode = 0;
        // 0: gentle (range 50, push 20), 1: reduced (80, 40), 2: MGE XE (150, 60).
        std::uint8_t mStompIntensity = 0;
        // Light it in linear space, like the surfaces around it.
        bool mNaturalLight = false;
        // A compute pass leaves out the placements that cannot be seen.
        bool mCullInstances = false;
    };

    enum class BlendMode : std::uint8_t
    {
        Opaque,
        Alpha,
        Additive,
        WeightedReplace,
        PremultipliedAlpha,
    };

    struct PointLight
    {
        std::array<float, 4> mPosition{};
        std::array<float, 4> mAmbient{};
        std::array<float, 4> mDiffuse{};
        std::array<float, 4> mSpecular{};
        std::array<float, 4> mAttenuation{ 1, 0, 0, 0 };
    };
    static_assert(sizeof(PointLight) == 80);
    struct LightSet
    {
        std::vector<PointLight> mPoints;
    };

    struct ShadowSet
    {
        static constexpr unsigned MaxMaps = 8;
        std::array<TextureHandle, MaxMaps> mTextures{};
        std::array<std::array<float, 16>, MaxMaps> mViewToShadow{};
        std::array<std::array<float, 16>, MaxMaps> mValidRegions{};
        unsigned mCount = 0;
        unsigned mRegionMask = 0;
        float mMaximumDistance = 0;
        float mFadeStart = 0;
        float mNormalOffset = 0;
        bool mSoft = false;
        // Sampling: 0 = single bilinear comparison, 1 = fixed soft filter,
        // 2 = contact-hardening (PCSS) from the sun's angular size.
        std::uint32_t mFilter = 0;
        // Weather-driven diffusion: filter radius scale (>= 1) and shadow
        // contrast (1 = full, 0 = no visible sun shadow).
        float mPenumbra = 1;
        float mStrength = 1;
    };

    // Frame-wide point lights for clustered forward shading of one view,
    // following OpenMW's OpenGL clustered lighting (cull.comp/cluster.comp).
    // Lit draws in the passes carrying this set ignore their per-draw LightSet:
    // a compute pass bins the lights into a view-frustum grid (screen tiles
    // times logarithmic depth slices) and each pixel shades from its cluster.
    struct ClusteredLightSet
    {
        static constexpr std::uint32_t MaxLightsPerCluster = 512;
        // View-space lights packed exactly like LightSet entries, nearest
        // first: a full cluster keeps the nearest lights. Except
        // mPosition[3]: the light's PointShadowSet slot plus one, or zero
        // when it casts no point-light shadow.
        std::vector<PointLight> mPoints;
        // Column-major view-to-clip projection that defines the screen tiles.
        // Only its x, y and w rows matter; any depth convention is accepted.
        std::array<float, 16> mProjection = IdentityTransform;
        // Logarithmic depth slices span [mNear, mFar] view distance; point
        // light contributions fade to zero at mFar.
        float mNear = 1;
        float mFar = 8192;
        std::array<std::uint32_t, 3> mGrid{ 16, 8, 24 };
        std::uint32_t mMaxLightsPerCluster = MaxLightsPerCluster;
    };

    // Omnidirectional shadows for a few point lights. Each light owns one row
    // of six square cube-face tiles in a single depth atlas (+X,-X,+Y,-Y,+Z,-Z).
    struct PointShadowSet
    {
        // Must match pointshadows.glsl (lights[16], strength[4] as packed vec4s).
        static constexpr unsigned MaxLights = 16;
        TextureHandle mAtlas;
        // Main-view view-space light position (matching LightSet positions) and radius.
        std::array<std::array<float, 4>, MaxLights> mLights{};
        // Column-major main-view view-to-world transform.
        std::array<float, 16> mViewToWorld = IdentityTransform;
        // Per-light shadow strength (0..1), fading shadows in and out on swaps.
        std::array<float, MaxLights> mStrength{};
        unsigned mCount = 0;
        float mFaceSize = 0;
        float mNear = 1;
        std::array<float, 2> mAtlasSize{};
    };

    // Temporal upscaling (AMD FSR 3.1) for the window scene. The caller renders
    // the scene into the bottom-left render-size region of the window with the
    // given subpixel jitter applied to clip matrices; the backend upscales it to
    // the full window before GUI passes, optionally generating an extra frame.
    struct UpscaleFrame
    {
        std::uint32_t mRenderWidth = 0;
        std::uint32_t mRenderHeight = 0;
        // Jitter in render pixels (x right, y down), exactly as applied.
        std::array<float, 2> mJitter{};
        // Column-major unjittered current clip to previous-frame clip.
        std::array<float, 16> mClipToPrevious = IdentityTransform;
        float mNear = 1;
        float mFar = 100000;
        float mFovY = 1;
        float mFrameTimeMs = 16.6f;
        float mSharpness = 0.5f;
        // Pixels closer than this view distance are treated as camera-locked
        // (first-person hands and weapon have no reprojected motion).
        float mCameraLockedDistance = 48;
        // In third person the player's figure goes along with the camera, unlike the ground it stands on.
        // Its feet and the way up as the camera sees them, and how far it went since the previous frame, in
        // that frame's clip space.
        bool mHasFigure = false;
        std::array<float, 3> mFigure{};
        std::array<float, 3> mFigureUp{ 0, 1, 0 };
        std::array<float, 4> mFigureMotion{};
        // One over the projection's scale: half the view's width and height at a distance of one.
        std::array<float, 2> mViewExtent{ 1, 1 };
        bool mReset = false;
        bool mFrameGeneration = false;
        // Smoke in this frame, or none: alpha how much it hides, red its
        // distance from the viewer times that. Rows run bottom-up.
        TextureHandle mSmoke{};
    };

    // Scene content kinds for per-category GPU timings of a pass.
    enum class DrawCategory : std::uint8_t
    {
        Other,
        Terrain,
        Static,
        Object,
        Actor,
        Groundcover,
        Particles,
        Count
    };

    struct Draw
    {
        MeshHandle mMesh;
        // Zero uses all indices; dynamic streams may retain spare mesh capacity.
        std::uint32_t mIndexCount = 0;
        // An empty texture selects the renderer's resident white texture.
        TextureHandle mTexture;
        // Column-major, zero-to-one clip depth, following Pass::mReversedDepth.
        // View orientation is handled by
        // the backend viewport; the world remains right handed and Y-up in clip.
        std::array<float, 16> mClipFromModel = IdentityTransform;
        std::array<float, 4> mTint{ 1, 1, 1, 1 };
        float mAlphaCutoff = 0;
        AlphaCompare mAlphaCompare = AlphaCompare::Always;
        BlendMode mBlend = BlendMode::Opaque;
        bool mDoubleSided = false;
        bool mFlipWinding = false;
        bool mUseVertexColor = true;
        bool mDepthTest = true;
        bool mDepthWrite = true;
        // Two affine rows (u and v), applied to the mesh's primary UVs.
        std::array<float, 6> mUVTransform{ 1, 0, 0, 0, 1, 0 };
        bool mClearDepthBefore = false;
        TextureHandle mMaskTexture;
        std::array<float, 6> mMaskUVTransform{ 1, 0, 0, 0, 1, 0 };
        // Legacy NiTexturingProperty secondary stages: dark, detail, decal,
        // emissive. Each selects one of the three vertex UV channels (0-2).
        std::array<TextureHandle, 4> mLegacyMaps{};
        std::array<std::uint8_t, 4> mLegacyUVChannels{};
        std::array<float, 6> mUV2Transform{ 1, 0, 0, 0, 1, 0 };
        AlphaCompare mDepthCompare = AlphaCompare::LessEqual;
        bool mDistortion = false;
        float mDistortionStrength = 1;
        bool mWater = false;
        // Additive terrain layers contribute weighted fog color; additive
        // light/particle surfaces only attenuate their emitted contribution.
        bool mTerrainLayer = false;
        // Rational depth coefficients for the water draw's zero-to-one projection.
        std::array<float, 4> mWaterProjection{};
        bool mSky = false;
        int mSkyPass = -1;
        // Falling rain: the vertex stage places the mesh's quads itself
        // (rain.glsl) from the pass's RainFrame. Or mist, from its
        // DistantLandFrame (mist.glsl).
        bool mRain = false;
        // Steps of the bloom (bloom.glsl): what emits light, tested against the
        // scene's depth in the shader, and the blur of the image they leave.
        enum class Bloom : std::uint8_t
        {
            None,
            Source,
            Shrink,
            Grow,
            Show,
            // Takes away what the hands and the weapon in first person cover.
            // Sources after it are theirs (mClearDepthBefore is set as well).
            Hands
        };
        Bloom mBloom = Bloom::None;
        // Particles whose shapes the shader draws (fireandsmoke.glsl).
        // mEmission[0] holds the time in seconds.
        enum class ParticleStyle : std::uint8_t
        {
            Texture,
            Flame,
            Smoke,
            // Spells (particleMagic).
            Mote,
            Blast,
            Vapour,
            Arc,
            Frost,
            Bolt,
            Flow,
            WildFlow,
            // A whole spell in a box (SceneUtil::SpellVolume, spell.glsl).
            Volume,
            // The shimmer of an enchanted thing (enchant.glsl).
            Enchantment
        };
        ParticleStyle mParticleStyle = ParticleStyle::Texture;
        std::array<float, 3> mEnchantment{};
        // Water interprets opacity at an optical depth of 128 world units;
        // it fades continuously to clear at the shoreline and opaque at depth.
        float mOpacity = 1;
        bool mReflection = false;
        // Water traces reflected rays through the pass's opaque colour/depth
        // snapshot first; misses use mMaskTexture when mReflection, else fog.
        bool mScreenSpaceReflection = false;
        // Water shows the pass's opaque colour snapshot through the surface,
        // displaced by its waves ([Water] refraction), instead of blending
        // over the undistorted framebuffer.
        bool mRefraction = false;
        // Water rain ripples (OpenGL lib/water/rain_ripples.glsl): weather
        // rain intensity 0-1 and [Water] rain ripple detail 0-2.
        float mRainIntensity = 0;
        std::uint8_t mRainRippleDetail = 0;
        std::array<float, 4> mClipPlane{};
        bool mClip = false;
        std::array<float, 4> mFogColor{};
        float mFogStart = 0;
        float mFogEnd = 0;
        std::array<float, 16> mViewFromModel = IdentityTransform;
        std::array<float, 16> mNormalFromModel = IdentityTransform;
        std::array<float, 4> mDiffuse{ 1, 1, 1, 1 };
        std::array<float, 4> mAmbient{ 1, 1, 1, 1 };
        std::array<float, 4> mEmission{ 0, 0, 0, 1 };
        std::array<float, 4> mSpecular{};
        std::array<float, 4> mSunPosition{ 0, 0, 1, 0 };
        std::array<float, 4> mSunAmbient{};
        std::array<float, 4> mSunDiffuse{};
        std::array<float, 4> mSunSpecular{};
        std::shared_ptr<const LightSet> mLights;
        float mShininess = 0;
        float mEmissiveMult = 1;
        float mSpecStrength = 1;
        std::uint32_t mVertexColorMode = 4;
        bool mLighting = false;
        bool mClassicFalloff = true;
        bool mShadowCasting = false;
        bool mShadowAlphaTest = false;
        // Depth-only replay of alpha-blended/masked geometry for post-processing
        // depth (the Vulkan equivalent of OpenGL's transparent depth postpass).
        bool mEffectDepthReplay = false;
        // With soft particles: reads the depth as it is at this draw, with the replays before it, and not the one
        // that was saved for the pass before its first soft particle.
        bool mFreshSoftDepth = false;
        float mDepthBiasConstant = 0;
        float mDepthBiasSlope = 0;
        std::shared_ptr<const ShadowSet> mShadows;
        // Preserve projection coefficients before model/view multiplication;
        // post-processing must not recover them from rounded world matrices.
        std::array<float, 4> mDepthProjection{};
        // Normal, legacy specular, packed occlusion/roughness/metalness, emission.
        std::array<TextureHandle, 4> mPbrMaps{};
        float mRoughness = -1;
        float mMetalness = 0;
        // Selected vertex UV channel (0-2) for each PBR map (normal, specular,
        // properties, emissive).
        std::array<std::uint8_t, 4> mPbrUVChannels{};
        bool mPbr = false;
        bool mNormalXY = false;
        bool mTerrainSpecularAlpha = false;
        bool mPbrBakedTerrain = false;
        // Ground or rock, which has relief far away (Pass::mDistantLand).
        bool mCraggy = false;
        // The normal map carries a height field in alpha (parallax occlusion).
        bool mParallax = false;
        // Static surface that fades into the terrain snapshot near the ground.
        bool mTerrainBlend = false;
        // Soft particle intersection fade (SceneUtil::setupSoftEffect): uses the
        // opaque depth snapshot taken before transparent draws in the same view.
        bool mSoftParticles = false;
        // In first person: stands before the world, and takes no occlusion from it.
        bool mHands = false;
        float mParticleSize = 45;
        bool mParticleFade = false;
        float mSoftFalloffDepth = 300;
        bool mWaterEnabled = false;
        // World height of the water plane relative to the height-fog base.
        float mWaterHeight = 0;
        bool mIsReflection = false;
        enum class PbrBake : std::uint8_t
        {
            None,
            Properties,
            Normal
        };
        PbrBake mPbrBake = PbrBake::None;
        // Shade point lights from the pass's clustered set, when it has one.
        bool mClusteredLights = true;
        // Hardware instancing: draw the mesh once per MeshInstance of this
        // set, in a single draw. Each vertex is placed by its instance before
        // the draw's model transforms apply. Instanced draws are ordinary
        // surfaces: never shadow casters, water, sky, distortion or PBR bakes.
        InstanceHandle mInstances;
        // A set of shadow casters at rest (Backend::createCasters) in one draw:
        // the GPU picks those that reach the view. For sun shadow maps, with
        // mShadowCasting. Only mMesh (any valid one), mClipFromModel (from the
        // space of the set) and the depth bias matter besides.
        CasterHandle mCasters;
        // Those smaller than this in clip space are left out.
        float mCasterMinimum = 0;
        // First three rows of the affine model-to-world matrix (see
        // MeshInstance), locating world-space groundcover animation.
        std::array<float, 12> mWorldFromModel{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
        // Animates and fades an instanced draw as groundcover; alpha is then
        // the texture's alpha times the fade. Null: rigid instances.
        std::shared_ptr<const GroundcoverState> mGroundcover;
        // Diagnostics only (Pass::mCategoryTimings): what kind of scene
        // content this draw is. Never affects rendering.
        DrawCategory mCategory = DrawCategory::Other;
    };

    // A solid mesh that casts a shadow from a fixed place (Draw::mCasters).
    struct Caster
    {
        MeshHandle mMesh;
        // Three rows of an affine matrix to the space of the set.
        std::array<float, 12> mPlace{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
        // Centre and radius in the space of the set.
        std::array<float, 4> mBound{};
        bool mDoubleSided = false;
        bool mFlipWinding = false;
    };

    enum class EffectBlendFactor : std::uint8_t
    {
        Zero,
        One,
        SourceColor,
        OneMinusSourceColor,
        DestinationColor,
        OneMinusDestinationColor,
        SourceAlpha,
        OneMinusSourceAlpha,
        DestinationAlpha,
        OneMinusDestinationAlpha,
        ConstantColor,
        OneMinusConstantColor,
        ConstantAlpha,
        OneMinusConstantAlpha,
        SourceAlphaSaturate,
    };
    enum class EffectBlendOp : std::uint8_t
    {
        Add,
        Subtract,
        ReverseSubtract,
        Min,
        Max
    };
    struct EffectBlend
    {
        bool mEnabled = false;
        std::array<EffectBlendFactor, 4> mFactors{ EffectBlendFactor::One, EffectBlendFactor::Zero,
            EffectBlendFactor::One, EffectBlendFactor::Zero };
        std::array<EffectBlendOp, 2> mOperations{ EffectBlendOp::Add, EffectBlendOp::Add };
        std::array<float, 4> mConstant{};
        auto operator<=>(const EffectBlend&) const = default;
    };

    // [Shaders] vulkan ambient occlusion = native. The scene pass that carries
    // this starts with a depth-only pass of its solid opaque world surfaces
    // (the depth pre-pass members: no alpha test, no blending, not
    // hardware-instanced, before the first-person depth clear). Half-resolution
    // ambient occlusion is traced from that depth and filtered, the depth is
    // cleared, and the pass is then drawn as without it; its surface shaders
    // attenuate ambient and indirect light (never direct light) by the
    // occlusion of their own pixel in the same frame. Nothing is carried from
    // one frame to the next, so there is no latency and nothing to reject.
    // First person takes none. Other surfaces that are not in that depth
    // (alpha-tested, groundcover, blended) cast no occlusion and take the occlusion of the solid
    // surface behind them while it is within the sampling radius.
    struct AmbientOcclusionFrame
    {
        // Sampling radius in world units, and the strength of the result
        // (1: as computed).
        float mRadius = 96;
        float mIntensity = 1;
        // This view: clip space (as rendered) to view space.
        std::array<float, 16> mViewFromClip = IdentityTransform;
    };

    // Physical sky: a port of VAIO's sky (Rafael's Shader Pack, GPLv3). The
    // backend computes the atmosphere's transmittance and sky-view tables each
    // frame from these values; views with SceneFeature::PhysicalSky shade the
    // sky dome (stars, sun disc, Masser and Secunda) and blend distance fog into
    // the sky behind it. Frame-wide: the first pass carrying it wins.
    struct PhysicalSkyFrame
    {
        // xyz: unit world direction of the sun (mirrored below the horizon at
        // night, as the post-processing sunPos); w: exposure.
        std::array<float, 4> mSun{};
        // xyz: sun direction the atmosphere is scattered for (flattened below
        // the horizon); w: eye altitude in kilometres.
        std::array<float, 4> mScatteringSun{};
        // Sun spectral irradiance at four wavelengths.
        std::array<float, 4> mIrradiance{};
        // x: aerosol base density, y: aerosol height scale (km).
        std::array<float, 4> mAerosol{};
        // x: star brightness, y/z: cosine/sine of the latitude rotation,
        // w: star map rotation in turns.
        std::array<float, 4> mStars{};
        // x/y: Secunda's and Masser's orbit angles, z: moon distance,
        // w: sun disc scale, 1 / (2 tan(half the window's horizontal FOV)).
        std::array<float, 4> mMoons{};
        // rgb: night sky floor colour; w: horizon dip from the eye height.
        std::array<float, 4> mFloor{};
        // x: dither amplitude; y: VAIO fog adjustment factor; z: atmospheric
        // fog density; w: eye height in world units.
        std::array<float, 4> mExtra{};
        // Clouds (skyclouds.glsl). mClouds: how much of the cumulus, broken,
        // overcast and storm decks shows. mClouds2: y cirrus, z number of
        // sprites, w overcast dimming of the sky and haze. mCloudMotion: turns
        // of the decks and of the cirrus, phase of the decks' drift, strength
        // of the sun's rays.
        std::array<float, 4> mClouds{};
        std::array<float, 4> mClouds2{};
        std::array<float, 4> mCloudMotion{};
        // The weather's cloud and sun colours.
        std::array<float, 4> mCloudTint{};
        std::array<float, 4> mCloudSun{};
        // Single clouds, far to near: place (km east, north and up of the
        // base) and width; cell (8 and up: storm clouds), mirroring (1 or -1),
        // opacity, whether it can shape the sun's rays.
        static constexpr std::size_t MaxSprites = 24;
        std::array<std::array<float, 4>, 2 * MaxSprites> mSprites{};
        // The direction of each one's middle, and the cosine of the angle
        // around it that holds all of it.
        std::array<std::array<float, 4>, MaxSprites> mSpriteBounds{};
        TextureHandle mStarMap{};
        TextureHandle mMasser{};
        TextureHandle mSecunda{};
        // Clouds from photographs: two whole-sky maps and the sprite sheet.
        TextureHandle mCloudMapA{};
        TextureHandle mCloudMapB{};
        TextureHandle mCloudSprites{};
    };

    // Rain: what it reaches, how wet it has left the world and how it falls
    // (rain.glsl, wetsurface.glsl). "Relative" positions are world axes from
    // the eye, exact near the viewer wherever in the world that is.
    struct RainFrame
    {
        // Rows of the window view's view-space to relative transform; w: the
        // eye's world position.
        std::array<std::array<float, 4>, 3> mWorldFromView{};
        // The world from above (mCover): xy the eye's place on the map, z map
        // widths per world unit, w one when the map holds anything.
        std::array<float, 4> mCoverMap{};
        // x: relative height of map depth zero, y: height the map's depth
        // spans, z: relative height of the water, w: camera under cover (0-1).
        std::array<float, 4> mCoverHeight{};
        // x: surface wetness, y: puddle level, z: rain intensity (all 0-1),
        // w: seconds, wrapped.
        std::array<float, 4> mState{};
        // xyz: velocity of the drops, w: distance their pattern repeats over.
        std::array<float, 4> mFall{};
        // xyz: how far the falling pattern has moved past the eye, wrapped to
        // mFall w. w: unused.
        std::array<float, 4> mPattern{};
        // Ambient light on the drops (display values).
        std::array<float, 4> mLight{};
        TextureHandle mCover{};
        // Relative position to the window view's clip space, and that
        // projection's depth coefficients (RenderAssets::depthCoefficients).
        // Zero coefficients: unknown, no screen-space reflections.
        std::array<float, 16> mClipFromRelative = IdentityTransform;
        std::array<float, 4> mDepthProjection{};
    };

    // Shade on land beyond the sun's shadow maps (distantland.glsl). The
    // backend turns a depth map of the world from above into maps of what the
    // sun and the sky reach, a few rows a frame, when it or the sun has moved.
    struct DistantLandFrame
    {
        // The depth map: its width in world units, the world place of its
        // middle, the heights of depth zero and of the span below it.
        TextureHandle mOverhead{};
        double mExtent = 0;
        std::array<double, 2> mCentre{};
        float mTop = 0, mSpan = 1;
        // Changes whenever the depth map has been drawn again.
        std::uint64_t mSerial = 0;
        // Unit world direction towards the light.
        std::array<float, 3> mSun{ 0, 0, 1 };
        std::array<double, 3> mEye{};
        // Rows of the window view's view-space to world rotation.
        std::array<std::array<float, 4>, 3> mWorldFromView{};
        // Distance the shade begins at, and its strength on ambient light.
        float mStart = 0, mStrength = 1;
        double mSeconds = 0;
        // Relief laid over distant ground and rocks, and its strength.
        TextureHandle mCrags{};
        float mCragStrength = 1;
        float mWaterHeight = 0;
        // Mist (mist.glsl): its texture, how much of it lies in low land and
        // around mountains, and how far the wind has carried it.
        TextureHandle mMist{};
        std::array<float, 2> mMistAmount{};
        std::array<float, 2> mMistDrift{};
        float mMistSeconds = 0;
        // Indoors only the eye and the mist's texture and seconds count:
        // there is no map from above.
        bool mIndoors = false;
    };

    // Ripples of actors and splashes in the water around the player: what a
    // wave simulation (ripples.comp) goes on from. The window's view of it.
    struct RippleFrame
    {
        // The map's width in texels, and a texel's in world units.
        static constexpr std::uint32_t Size = 1024;
        static constexpr double TexelSize = 2.5;
        // Changes whenever the water starts out still.
        std::uint64_t mSerial = 0;
        // Steps of 1/60 s so far; the backend catches up with them.
        std::uint64_t mSteps = 0;
        // The world place of the map's middle, in texels.
        std::array<std::int64_t, 2> mCentre{};
        // What moves the water: places on the map, and a radius, in texels.
        std::array<std::array<float, 2>, 12> mSources{};
        std::uint32_t mSourceCount = 0;
        float mRadius = 1;
        float mSeconds = 0;
        // Rows of the view-space to world rotation, w: the eye.
        std::array<std::array<float, 4>, 3> mWorldFromView{};
    };

    // Sunlight under water, seen from the window (caustics.glsl).
    struct WaterLightFrame
    {
        TextureHandle mCaustics{};
        // Rows of the view-space to world rotation, w: the eye.
        std::array<std::array<float, 4>, 3> mWorldFromView{};
        float mHeight = 0, mStrength = 0, mSeconds = 0, mClarity = 0;
        // Strength of the waves and the foam (waterwaves.glsl).
        float mWaves = 0, mFoam = 0;
        // Sideways shift of the refracted sunlight per unit of depth.
        std::array<float, 2> mShift{};
    };

    struct SceneEnvironment
    {
        // View-space position dotted with xyz gives a world-Z displacement.
        // w is eye height relative to the configured fog base, in world units.
        std::array<float, 4> mWorldUp{};
        // RGB is the signed hemisphere modulation; w normalizes mWorldUp.xyz.
        std::array<float, 4> mHemisphere{};
        // Strength, inverse half-height, mirror plane relative to fog base,
        // and a reflection flag. Zero strength preserves ordinary distance fog.
        std::array<float, 4> mHeightFog{};
        // Unit view-space world-up vector for every world view, including
        // interiors and offscreen previews. w: terrain blending distance.
        std::array<float, 4> mViewUp{};
        // x: SceneFeature bits; y: active point-light shadow casters;
        // z/w: with SceneFeature::PhysicalSky, where the world's east and
        // north lie in the view (Render::packHeading).
        std::array<std::uint32_t, 4> mFeatures{};
        // Rational coefficients (x,y,z,w) recovering view distance from this
        // view's zero-to-one depth: |(y - d*w) / (d*z - x)| (see RenderAssets::depthCoefficients).
        std::array<float, 4> mDepthProjection{};
    };
    static_assert(sizeof(SceneEnvironment) == 96);
    static_assert(offsetof(SceneEnvironment, mHemisphere) == 16);
    static_assert(offsetof(SceneEnvironment, mHeightFog) == 32);
    static_assert(offsetof(SceneEnvironment, mViewUp) == 48);
    static_assert(offsetof(SceneEnvironment, mFeatures) == 64);

    // Must match the feature bits read by files/shaders/vulkan.
    namespace SceneFeature
    {
        inline constexpr std::uint32_t Interior = 1;
        // (2 selected between two PBR lighting models; wareya's is the only one now.)
        inline constexpr std::uint32_t ParallaxOcclusion = 4;
        inline constexpr std::uint32_t TerrainBlending = 8;
        inline constexpr std::uint32_t PointShadows = 16;
        // The view's lit surfaces take the ambient occlusion computed at the
        // start of their pass (Pass::mAmbientOcclusion; the window scene only).
        inline constexpr std::uint32_t AmbientOcclusion = 32;
        // The view's PBR surfaces are wet as the frame's Pass::mRain says.
        inline constexpr std::uint32_t Wetness = 64;
        // The view's sky dome and distance fog take the frame's physical sky
        // (Pass::mPhysicalSky); mFeatures z/w hold its world axes.
        inline constexpr std::uint32_t PhysicalSky = 128;
        // The view's distant surfaces take the frame's Pass::mDistantLand.
        inline constexpr std::uint32_t DistantLand = 256;
        // Sunlight under water takes the frame's Pass::mWaterLight.
        inline constexpr std::uint32_t Caustics = 512;
        // The view's water takes the frame's Pass::mRipples.
        inline constexpr std::uint32_t Ripples = 1024;
        // Bloom sources: the scene's depth is the window's own.
        inline constexpr std::uint32_t BloomWindow = 2048;
        // Developer diagnostics (OPENMW_VULKAN_FEATURE_CYCLE): skip sun shadow
        // sampling; shade lit surfaces as plain albedo.
        inline constexpr std::uint32_t DebugNoSunShadows = 1u << 30;
        inline constexpr std::uint32_t DebugUnlit = 1u << 29;
        // Developer diagnostics (OPENMW_VULKAN_FEATURE_SET=ambient-occlusion-only):
        // PBR surfaces show the ambient occlusion they sampled as grey, unfogged.
        inline constexpr std::uint32_t DebugAmbientOcclusion = 1u << 28;
    }

    // Where a view's world east and north lie, in 64 bits beside its world up:
    // up and east at full precision (ten bits a component made the clouds hop
    // by a pixel or two as the camera turned). East is an angle around up, as
    // its cosine and sine; twice their length in mirrored views, where north
    // lies the other way. physicalsky.glsl unpacks it.
    inline std::array<std::uint32_t, 2> packHeading(const std::array<float, 4>& up, const std::array<double, 3>& east,
        const std::array<double, 3>& north)
    {
        using Vector = std::array<double, 3>;
        const auto cross = [](const Vector& a, const Vector& b) {
            return Vector{ a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
        };
        const auto dot = [](const Vector& a, const Vector& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const Vector u{ up[0], up[1], up[2] };
        Vector right = cross(u, up[0] * up[0] < 0.8f ? Vector{ 1, 0, 0 } : Vector{ 0, 1, 0 });
        const double length = std::sqrt(dot(right, right));
        for (double& component : right)
            component /= length;
        const double c = dot(east, right), s = dot(east, cross(u, right));
        const double scale = (dot(cross(u, east), north) < 0 ? 2.0 : 1.0) / std::max(std::sqrt(c * c + s * s), 1e-12);
        return { std::bit_cast<std::uint32_t>(static_cast<float>(c * scale)),
            std::bit_cast<std::uint32_t>(static_cast<float>(s * scale)) };
    }

    struct Pass
    {
        std::span<const Draw> mDraws;
        // An empty target selects the game swapchain.
        TextureHandle mTarget;
        std::array<float, 4> mClearColor{ 0, 0, 0, 0 };
        bool mClear = true;
        // Bottom-left viewport coordinates; zero extent selects the full target.
        std::array<std::uint32_t, 4> mViewport{};
        EffectHandle mEffect{};
        std::span<const EffectInput> mEffectInputs{};
        bool mPreserveWorldDepth = false;
        // The caller guarantees every pixel in the viewport is replaced,
        // without blending, discard, sample masking, or clipped geometry.
        // Contents outside the viewport remain untouched.
        bool mOverwrite = false;
        // Draw clip matrices and sampled depth follow this pass convention.
        // Comparison functions retain their logical forward-depth meaning.
        bool mReversedDepth = false;
        // Refresh lower levels following this level-zero write. The backend may
        // defer until sampling, or until a base-only write needs the old pyramid.
        bool mGenerateMipmaps = false;
        EffectBlend mEffectBlend{};
        // No later consumer needs this pass's depth contents. The backend
        // retains depth when an internal water/world-depth copy still needs it.
        bool mDiscardDepthAfter = false;
        // Save thumbnails read scene color before these overlay passes, while
        // presentation still draws the interface and fade-to-black normally.
        bool mGui = false;
        std::string_view mLabel{};
        SceneEnvironment mEnvironment{};
        // Frame-wide point-light shadow data; the first pass carrying it wins.
        std::shared_ptr<const PointShadowSet> mPointShadows{};
        // Capture colour and depth before the first mTerrainBlend draw. The
        // caller orders terrain ahead of blended statics within this pass.
        bool mTerrainSnapshot = false;
        // Set on the scene pass (possibly redirected by effects) to upscale it.
        std::shared_ptr<const UpscaleFrame> mUpscale{};
        // Nonzero: reduce this scene pass's depth to an occlusion tile grid,
        // returned later by Backend::takeOcclusionDepth with the same tag.
        std::uint64_t mOcclusionTag = 0;
        // The frame's rain and wet surfaces (see RainFrame); the first set wins.
        std::shared_ptr<const RainFrame> mRain{};
        // Native ambient occlusion for this scene pass (see AmbientOcclusionFrame).
        std::shared_ptr<const AmbientOcclusionFrame> mAmbientOcclusion{};
        // The frame's physical sky (see PhysicalSkyFrame); the first set wins.
        std::shared_ptr<const PhysicalSkyFrame> mPhysicalSky{};
        std::shared_ptr<const DistantLandFrame> mDistantLand{};
        std::shared_ptr<const WaterLightFrame> mWaterLight{};
        std::shared_ptr<const RippleFrame> mRipples{};
        // Clustered point lighting for this pass's lit draws. The first set in
        // the frame is used; passes carrying it share one grid. Other passes
        // keep per-draw light lists.
        std::shared_ptr<const ClusteredLightSet> mClusteredLights{};
        // Allow a depth pre-pass: before shading a run of reorderable opaque
        // draws the backend may first draw its solid surfaces depth-only, so
        // that hidden fragments are rejected instead of shaded. The pass's
        // final colour and depth are unchanged. For passes with heavy opaque
        // overdraw (the main scene view).
        bool mDepthPrepass = false;
        // The depth pre-pass also takes alpha-tested surfaces (needs bindless
        // textures; ignored otherwise).
        bool mCutoutPrepass = false;
        // With it, also instanced draws whose origin is this near the viewer.
        float mGrassPrepass = 0;
        // With GPU timings on, also time this pass's draws by content kind
        // (Draw::mCategory and material), reported as "<label>: <kind>".
        bool mCategoryTimings = false;
        // Bloom sources: draws sample the opaque depth of the frame's scene
        // pass (the last before this one with mBloomDepth).
        bool mBloomSources = false;
        bool mBloomDepth = false;
    };

    // GPU occlusion input: farthest view distance per screen tile (row 0 at the
    // bottom; +infinity where nothing was drawn) of a completed earlier frame.
    struct OcclusionDepth
    {
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::vector<float> mFarthest;
        std::uint64_t mTag = 0;
    };

    struct DeviceInfo
    {
        std::string mName;
        std::uint32_t mApiVersion = 0;
        std::uint32_t mDriverVersion = 0;
        std::uint32_t mVendorId = 0;
        std::uint32_t mDeviceId = 0;
        std::uint64_t mLocalMemoryBytes = 0;
        std::uint64_t mLocalMemoryBudgetBytes = 0;
        bool mFloatNormals = false;
        // Hardware descriptor capacity, distinct from OSG texture-unit indices.
        std::uint32_t mMaxSampledImageDescriptors = 0;
        // AMD FSR 3.1 upscaling / frame generation are available on this device.
        bool mUpscaling = false;
        bool mFrameGeneration = false;
        // Draw submission fast path actually in use (requested and supported):
        // one global descriptor-indexed texture array (capacity in slots) and
        // merged multi-draw indirect calls.
        bool mBindless = false;
        std::uint32_t mBindlessCapacity = 0;
        bool mIndirectDraws = false;
        // Draw::mCasters is supported.
        bool mCasterSets = false;
        // Draw::mInstances (hardware-instanced groundcover) is supported.
        bool mInstancing = false;
    };

    enum class PresentMode
    {
        Immediate,
        Fifo,
        Adaptive,
    };

    struct BackendOptions
    {
        SDL_Window* mWindow = nullptr;
        std::filesystem::path mShaderPath;
        std::filesystem::path mPipelineCachePath;
        // Optional stable device UUID, encoded as 32 hexadecimal digits.
        std::string mDeviceUuid;
        // Optional launcher-selected PCI address (dddd:bb:dd.f).
        std::string mDevicePciAddress;
        PresentMode mPresentMode = PresentMode::Fifo;
        bool mPbr = false;
        // Optional draw submission fast path; each falls back when unsupported.
        // Bindless: sample textures through one descriptor-indexed array.
        bool mBindless = true;
        // Merge consecutive compatible draws into multi-draw indirect calls.
        bool mIndirectDraws = true;
        // Within runs of opaque depth-tested draws, group draws by pipeline
        // and binding state before merging (never across ordering boundaries).
        bool mSortOpaqueDraws = true;
        // The caller will call Backend::precompile at startup: skip the
        // serial warm-up compiles when targets appear until it has run.
        bool mPrecompile = false;
        // Honour Pass::mDepthPrepass (needs dynamic raster state, draw
        // grouping and mSortOpaqueDraws; ignored otherwise).
        bool mDepthPrepass = true;
        // With a depth pre-pass and Pass::mTerrainSnapshot: before the terrain
        // is shaded, lay down the later solid surfaces depth-only, pushed
        // back beyond the terrain blending distance, so terrain hidden well
        // behind them is not shaded. The final image is unchanged.
        bool mTerrainOccluders = true;
        // Compile the surface shaders with native ambient occlusion
        // (AmbientOcclusionFrame) and rain on surfaces (RainFrame). Surface
        // pipelines are specialised on these, so that a disabled feature
        // costs nothing; enabling one takes a restart.
        bool mAmbientOcclusion = false;
        bool mWetSurfaces = false;
        // Draw shadow casters that test neither alpha nor a clip plane
        // without a fragment stage (same depth, no texture work).
        bool mSolidShadowCasters = true;
    };

    // What the caller's settings can render, for Backend::precompile. The
    // backend adds the variants its own options and device select (PBR,
    // bindless shaders, dynamic or baked raster state).
    struct PrecompileRequest
    {
        // Offscreen formats that receive material draws. Empty selects every
        // depth target the device supports (the startup warm-up set).
        std::vector<TargetFormat> mTargets;
        bool mSkinning = false;
        bool mClusteredLights = false;
        bool mOcclusion = false;
        // Hardware-instanced groundcover surfaces (Draw::mInstances).
        bool mGroundcover = false;
        // FSR 3.1 render size for the current window size; zero for none.
        std::uint32_t mUpscaleWidth = 0;
        std::uint32_t mUpscaleHeight = 0;
        bool mFrameGeneration = false;
    };

    // Single producer contract: resource changes and rendering are called on
    // the rendering owner thread. Decoding workers publish immutable input.
    // Handles belong to this backend instance. GPU work retains its resources
    // independently of handle removal; clients need not wait before release.
    struct CapturedImage
    {
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        std::vector<std::byte> mRgba;
    };

    class Backend
    {
    public:
        virtual ~Backend() = default;
        virtual const DeviceInfo& deviceInfo() const = 0;
        virtual bool ready() { return true; }
        virtual void requestCapture(bool = true) {}
        virtual CapturedImage takeCapture() { return {}; }
        virtual void setPresentMode(PresentMode) {}
        // Latest completed occlusion depth (see Pass::mOcclusionTag), if new.
        virtual bool takeOcclusionDepth(OcclusionDepth&) { return false; }
        // Create every pipeline the request and the backend's options can
        // need, on worker threads; a bounded, deterministic list. Blocks the
        // calling (rendering owner) thread, which runs progress between
        // completions and may render from it: rendering that needs a pipeline
        // still being compiled waits for it instead of compiling it again.
        // Saves the pipeline cache when done.
        virtual PrecompileResult precompile(const PrecompileRequest&, const PrecompileProgress&) { return {}; }
        virtual MeshHandle createMesh(std::span<const Vertex> vertices, std::span<const std::uint32_t> indices) = 0;
        // Update resident geometry in submission order. Earlier frames retain
        // their data until the queue reaches this upload. Empty indices retain
        // the existing topology (the usual skinning and UI update case).
        // With retained topology, a shorter nonempty vertex span replaces its
        // prefix only; the caller limits draws to initialized vertices.
        virtual void updateMesh(MeshHandle, std::span<const Vertex>, std::span<const std::uint32_t>)
        {
            throw std::runtime_error("This renderer does not support mesh updates");
        }
        virtual bool supportsTextureFormat(TextureFormat format, bool srgb) const = 0;
        // Query metadata capabilities without inspecting pixel spans: format,
        // dimensions, authored/generated mip levels and requested filtering.
        virtual bool supportsTexture(const TextureData& data, const SamplerState&) const
        {
            return supportsTextureFormat(data.mFormat, data.mSrgb);
        }
        virtual TextureHandle createTexture(const TextureData& data, const SamplerState& sampler = {}) = 0;
        // Deferred handles remain private until stageTexture reports completion.
        // The caller owns the source levels and can cancel via releaseTexture.
        virtual TextureHandle createDeferredTexture(const TextureData&, const SamplerState&) { return {}; }
        virtual bool stageTexture(TextureHandle, const TextureData&, std::size_t&) { return false; }
        // Share immutable 2D image storage with another sampler. Releasing the
        // original handle does not invalidate a view or cancel its upload.
        virtual TextureHandle createTextureSamplerView(TextureHandle, const SamplerState&)
        {
            throw std::runtime_error("This renderer does not support shared texture samplers");
        }
        virtual TextureHandle createVolume(
            std::uint32_t, std::uint32_t, std::uint32_t, std::span<const std::byte>, const SamplerState&)
        {
            throw std::runtime_error("Volume textures are unavailable");
        }
        virtual TextureHandle createRenderTarget(
            std::uint32_t, std::uint32_t, const SamplerState& = {}, TargetFormat = TargetFormat::RGBA8, bool = false)
        {
            throw std::runtime_error("This renderer does not support offscreen targets");
        }
        virtual TextureHandle depthTexture(TextureHandle) { throw std::runtime_error("Depth targets are unavailable"); }
        virtual TextureHandle normalTexture(TextureHandle)
        {
            throw std::runtime_error("Normal targets are unavailable");
        }
        virtual TextureHandle worldDepthTexture(TextureHandle)
        {
            throw std::runtime_error("World depth targets are unavailable");
        }
        virtual EffectHandle createEffect(const EffectProgram&)
        {
            throw std::runtime_error("Native effects are unavailable");
        }
        // Queue output-specific pipeline preparation without blocking rendering.
        // Call before publishing a technique; false means it is still preparing.
        virtual bool prepareEffect(EffectHandle, TextureHandle, const EffectBlend&) { return true; }
        virtual void setEffectDiagnostics(bool) {}
        virtual EffectDiagnostics effectDiagnostics() const { return {}; }
        virtual DrawDiagnostics drawDiagnostics() const { return {}; }
        virtual void releaseEffect(EffectHandle) { throw std::runtime_error("Native effects are unavailable"); }
        TextureHandle createTexture(
            std::uint32_t width, std::uint32_t height, std::span<const std::byte> rgba, bool srgb, bool mipmaps = true)
        {
            const TextureLevel level{ width, height, rgba };
            return createTexture({ TextureFormat::RGBA8, srgb, mipmaps, { &level, 1 } });
        }
        virtual void releaseMesh(MeshHandle mesh) = 0;
        virtual void releaseTexture(TextureHandle texture) = 0;
        // Immutable per-instance placements for Draw::mInstances; available
        // when DeviceInfo::mInstancing is set. Submitted frames retain their
        // storage after release.
        // Shadow casters that stay where they are (Draw::mCasters). The set
        // keeps their meshes; those must not be updated any more.
        virtual CasterHandle createCasters(std::span<const Caster>)
        {
            throw std::runtime_error("This renderer has no sets of shadow casters");
        }
        virtual void releaseCasters(CasterHandle) {}
        virtual InstanceHandle createInstances(std::span<const MeshInstance>, const InstanceBounds& = {})
        {
            throw std::runtime_error("This renderer does not support hardware instancing");
        }
        virtual void releaseInstances(InstanceHandle)
        {
            throw std::runtime_error("This renderer does not support hardware instancing");
        }
        // GPU skinning. Without support, callers keep skinning on the CPU.
        virtual bool supportsSkinning() { return false; }
        virtual SkinHandle createSkin(const SkinData&)
        {
            throw std::runtime_error("This renderer does not support GPU skinning");
        }
        // Live skinned meshes retain their skin's storage after release.
        virtual void releaseSkin(SkinHandle) { throw std::runtime_error("This renderer does not support GPU skinning"); }
        // A mesh sharing the skin's topology whose vertices only skinMesh writes.
        // Draw it like any mesh; release it with releaseMesh, never update it.
        virtual MeshHandle createSkinnedMesh(SkinHandle)
        {
            throw std::runtime_error("This renderer does not support GPU skinning");
        }
        // Queue skinning of output for the next submitted frame. It runs once,
        // before that frame's first pass; every pass then reads the result,
        // which persists until the next skinMesh of the same output. A newer
        // request for one output replaces an unsubmitted one. Position:
        // transform * (sum of weight * bones[bone]) * bind; normals use the
        // same linear parts and are renormalized. bones.size() must be the
        // skin's bone count. The first submission after createSkinnedMesh
        // must include a request before drawing the output.
        virtual void skinMesh(MeshHandle, SkinHandle, std::span<const SkinMatrix>, const SkinMatrix&)
        {
            throw std::runtime_error("This renderer does not support GPU skinning");
        }
        // Preserve the caller's draw ordering, including transparent objects.
        // False means the surface is temporarily unavailable (for example,
        // minimized). No normal frame performs a device-wide idle wait.
        virtual bool render(std::span<const Draw> draws, const std::array<float, 4>& clearColor) = 0;
        virtual bool renderPasses(std::span<const Pass> passes)
        {
            if (passes.size() != 1 || passes.front().mTarget)
                throw std::runtime_error("This renderer does not support multiple render views");
            return render(passes.front().mDraws, passes.front().mClearColor);
        }
    };

    // Private, same-build module ABI. Creation and destruction stay paired in
    // the module; errors are copied into caller-owned memory, never thrown
    // through the exported entry point. No graphics API types cross it.
    inline constexpr std::uint32_t BackendAbi = 56;
    using CreateBackend = Backend* (*)(std::uint32_t abi, const BackendOptions*, char* error, std::size_t errorSize);
    using DestroyBackend = void (*)(Backend*);
}

#endif
