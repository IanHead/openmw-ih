#include "framedriver.hpp"
#include "../pingpongcanvas.hpp"
#include "../rainocclusion.hpp"
#include "../postprocessor.hpp"
#include "../renderbin.hpp"
#include "../restingcasters.hpp"
#include "../ripplewaves.hpp"
#include "../vismask.hpp"
#include "../../mwbase/environment.hpp"
#include "../../mwbase/statemanager.hpp"
#include "../../mwbase/world.hpp"
#include "../../mwphysics/collisiontype.hpp"
#include "../../mwphysics/raycasting.hpp"
#include "../../mwworld/cellstore.hpp"
#include "../../mwworld/esmstore.hpp"
#include "../../mwworld/timestamp.hpp"
#include "../../mwworld/worldmodel.hpp"
#include "clusteredlights.hpp"
#include "effects.hpp"
#include "gpuskinning.hpp"
#include "statsoverlay.hpp"

#include <components/debug/debuglog.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esm3/loadpgrd.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/fallback/fallback.hpp>
#include <components/misc/constants.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/myguiplatform/myguirendermanager.hpp>
#include <components/nifosg/particle.hpp>
#include <components/render/cachesweep.hpp>
#include <components/render/drawranges.hpp>
#include <components/render/environment.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/render/framecache.hpp>
#include <components/render/math.hpp>
#include <components/render/meshindices.hpp>
#include <components/render/module.hpp>
#include <components/render/presentation.hpp>
#include <components/render/reserve.hpp>
#include <components/render/residency.hpp>
#include <components/render/texture.hpp>
#include <components/renderassets/imagebinding.hpp>
#include <components/renderassets/imagevariants.hpp>
#include <components/renderassets/meshbuild.hpp>
#include <components/renderassets/meshkey.hpp>
#include <components/renderassets/osgimporter.hpp>
#include <components/renderassets/osgstate.hpp>
#include <components/renderassets/particles.hpp>
#include <components/renderassets/pbrmaterial.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/enhancedsettings.hpp>
#include <components/sceneutil/occlusionculling.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/parallelwork.hpp>
#include <components/sceneutil/partlist.hpp>
#include <components/sceneutil/cloth.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/swing.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/settings/values.hpp>
#include <components/shader/removedalphafunc.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/terrain/terraindrawable.hpp>

#include <iterator>

#include <MyGUI_VertexData.h>

#include <osg/BlendFunc>
#include <osg/Camera>
#include <osg/ClipPlane>
#include <osg/ColorMask>
#include <osg/CullFace>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/Geometry>
#include <osg/Material>
#include <osg/TexMat>
#include <osg/Texture2D>
#include <osg/Polytope>
#include <osg/Viewport>
#include <osg/io_utils>
#include <osg/observer_ptr>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderLeaf>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgUtil/StateGraph>
#include <osgViewer/Renderer>
#include <osgViewer/Viewer>

#include <SDL.h>

#include <algorithm>
#ifdef __linux__
#include <pthread.h>
#endif
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <cstring>
#include <functional>
#include <limits>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <sstream>

#include <components/sceneutil/shadow.hpp>
#include <components/sceneutil/spellvolume.hpp>
#include <components/sceneutil/shadowcasterculling.hpp>
#include <thread>
#include <tuple>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>

namespace MWRender
{
    using RenderAssets::NativeUniform;
    namespace
    {
        // Keep the viewer's rendering entry point: loading screens, videos and
        // modal dialogs also call renderingTraversals() outside the game loop.
        // osgUtil's looks for a free render leaf among those of all earlier
        // frames, and words a message about each it finds in use: thousands,
        // as stages hold theirs until they are drawn again. By turns, those
        // of the frame before the last are nearly all free.
        class LeafPoolCullVisitor final : public osgUtil::CullVisitor
        {
        public:
            osgUtil::CullVisitor* clone() const override { return new LeafPoolCullVisitor(*this); }

            void reset() override
            {
                osgUtil::CullVisitor::reset();
                _reuseRenderLeafList.swap(mLastFrame);
            }

        private:
            RenderLeafList mLastFrame;
        };

        class NativeRenderer final : public osgViewer::Renderer, public Render::Presentation
        {
        public:
            std::function<void()> mRender;
            const Render::DeviceInfo* mDevice = nullptr;
            const Render::DeviceInfo* nativeDeviceInfo() const override { return mDevice; }
            void operator()(osg::Object*) override { cull_draw(); }
            void operator()(osg::GraphicsContext*) override { cull_draw(); }
            void releaseGLObjects(osg::State* = nullptr) const override {}
            std::function<void(int)> mStats;
            void setStatsLevel(int level) override
            {
                if (mStats)
                    mStats(level);
            }
            std::function<void()> mFinishFrame;
            void finishFrame() override
            {
                if (mFinishFrame)
                    mFinishFrame();
            }
            std::function<void(Render::PresentMode)> mPresentMode;
            std::function<Render::CapturedImage(bool)> mCapture;
            void setPresentMode(Render::PresentMode mode) override { mPresentMode(mode); }
            Render::CapturedImage capture(bool includeGui) override { return mCapture(includeGui); }
            explicit NativeRenderer(osg::Camera* camera)
                : Renderer(camera)
            {
                setCompileOnNextDraw(false);
            }
            void cull() override {}
            void draw() override { cull_draw(); }
            void cull_draw() override
            {
                if (mRender)
                    mRender();
            }
        };

        std::filesystem::path modulePath()
        {
            char* base = SDL_GetBasePath();
            if (!base)
                throw std::runtime_error("Cannot locate the Vulkan renderer: " + std::string(SDL_GetError()));
            const std::filesystem::path directory(base);
            SDL_free(base);
#ifdef _WIN32
            return directory / "openmw-renderer-vulkan.dll";
#elif defined(__APPLE__)
            return directory / "openmw-renderer-vulkan.so";
#else
            return directory / "openmw-renderer-vulkan.so";
#endif
        }

        // Exact dynamic type test for final classes. A failing dynamic_cast
        // walks the class hierarchy comparing type names at every level, and
        // most leaves are neither terrain nor rigs.
        template <class T, class S>
        const T* exactCast(const S* object)
        {
            static_assert(std::is_final_v<T>);
            return object && typeid(*object) == typeid(T) ? static_cast<const T*>(object) : nullptr;
        }

        // Developer switches for comparing builds without rebuilding:
        // NAME=0 or NAME=1 in the environment, read once at startup.
        bool environmentSwitch(const char* name, bool fallback)
        {
            const char* value = std::getenv(name);
            if (!value || !*value)
                return fallback;
            return *value != '0';
        }

        constexpr bool AsyncSubmitDefault =
#if defined(__linux__)
            true;
#else
            // Swapchain work off the window's thread is unsafe on some platforms.
            false;
#endif
        struct Switches
        {
            // Depth pre-pass of the main view's solid opaque draws.
            bool mDepthPrepass = environmentSwitch("OPENMW_VULKAN_DEPTH_PREPASS", true);
            // Record and submit frames on a second thread.
            bool mAsyncSubmit = environmentSwitch("OPENMW_VULKAN_ASYNC_SUBMIT", AsyncSubmitDefault);
            // Finish view draws on worker threads.
            bool mParallelAssemble = environmentSwitch("OPENMW_VULKAN_PARALLEL_ASSEMBLE", false);
            // Depth-only occluder shell ahead of terrain shading (terrain blending).
            bool mTerrainOccluders = environmentSwitch("OPENMW_VULKAN_TERRAIN_OCCLUDERS", true);
            // Shadow casters without alpha test or clip plane skip the fragment stage.
            bool mSolidShadowCasters = environmentSwitch("OPENMW_VULKAN_SOLID_SHADOW_CASTERS", true);
            // Exterior point-light casters gathered from the main and sun
            // shadow views instead of a traversal per light.
            bool mPointCastersFromViews = environmentSwitch("OPENMW_VULKAN_POINT_CASTERS_FROM_VIEWS", true);
            // Prepare draws on the frame thread as well: the owner thread only
            // simulates and culls (needs the frame thread).
            bool mThreadedPrepare
                = mAsyncSubmit && environmentSwitch("OPENMW_VULKAN_THREADED_PREPARE", AsyncSubmitDefault);

            void log() const
            {
                const auto report = [](const char* name, bool value, bool fallback) {
                    if (value != fallback)
                        Log(Debug::Info) << "Vulkan: " << name << "=" << (value ? 1 : 0) << " (default "
                                         << (fallback ? 1 : 0) << ")";
                };
                report("OPENMW_VULKAN_DEPTH_PREPASS", mDepthPrepass, true);
                report("OPENMW_VULKAN_ASYNC_SUBMIT", mAsyncSubmit, AsyncSubmitDefault);
                report("OPENMW_VULKAN_PARALLEL_ASSEMBLE", mParallelAssemble, false);
                report("OPENMW_VULKAN_TERRAIN_OCCLUDERS", mTerrainOccluders, true);
                report("OPENMW_VULKAN_THREADED_PREPARE", mThreadedPrepare, AsyncSubmitDefault);
                report("OPENMW_VULKAN_SOLID_SHADOW_CASTERS", mSolidShadowCasters, true);
                report("OPENMW_VULKAN_POINT_CASTERS_FROM_VIEWS", mPointCastersFromViews, true);
            }
        };

        // Developer aid for cost breakdowns. A feature set overrides the user's
        // settings for the frames it is active (-1 keeps the setting).
        struct FeatureSet
        {
            const char* mName = "baseline";
            // 0 hard, 1 pcf, 2 pcss.
            int mShadowFilter = -1;
            int mParallax = -1;
            // 0: every surface takes the classic (vertex-lit) material path.
            int mPbr = -1;
            int mClustered = -1;
            int mScreenReflections = -1;
            int mTerrainBlend = -1;
            int mPointShadows = -1;
            // 0: draw every sun-shadow caster (no screen-size or hidden-shadow culling).
            int mCasterCull = -1;
            // 0: render the far sun cascade every frame.
            int mFarCascadeReuse = -1;
            // 0: draw every placement of a grass chunk in view.
            int mGrassCull = -1;
            // 0: shadow casters at rest are walked and drawn one by one.
            int mRestingCasters = -1;
            // Actors: parts gathered once a frame, not walked in each view.
            int mPartLists = -1;
            // 0: the frame thread reads all states and materials itself.
            int mParallelStates = -1;
            // 0: leaves are shaded without a depth pre-pass.
            int mCutoutPrepass = -1;
            // Grass nearer than this has a depth pre-pass. Farther off it
            // covers few pixels: no gain was measured beyond 1500 units.
            float mGrassPrepass = 2000;
            // Kinds of things (vismask.hpp) left out of the scene and its sun shadows.
            unsigned mLeftOut = 0;
            // Render::SceneFeature debug bits.
            std::uint32_t mDebug = 0;
        };

        // OPENMW_VULKAN_FEATURE_CYCLE=<hold seconds>[,<start delay>[,<settle>]]:
        // once the scene has been drawing for the start delay, step through
        // FeatureSets, holding each for the given time after a short settle,
        // and log the averaged frame time and GPU timings of each.
        // OPENMW_VULKAN_FEATURE_SET=<name> instead holds one set for the run.
        struct FeatureCycle
        {
            using Clock = std::chrono::steady_clock;
            static std::span<const FeatureSet> sets()
            {
                constexpr std::uint32_t NoSun = Render::SceneFeature::DebugNoSunShadows;
                constexpr std::uint32_t Unlit = Render::SceneFeature::DebugUnlit;
                static const std::array<FeatureSet, 27> all{ {
                    { "baseline" },
                    { .mName = "shadows-pcf", .mShadowFilter = 1 },
                    { .mName = "shadows-hard", .mShadowFilter = 0 },
                    { .mName = "shadows-none", .mDebug = NoSun },
                    { .mName = "parallax-off", .mParallax = 0 },
                    { .mName = "pbr-off", .mPbr = 0 },
                    { .mName = "clustered-off", .mClustered = 0 },
                    { .mName = "ssr-off", .mScreenReflections = 0 },
                    { .mName = "terrain-blend-off", .mTerrainBlend = 0 },
                    { .mName = "point-shadows-off", .mPointShadows = 0 },
                    { .mName = "caster-cull-off", .mCasterCull = 0 },
                    { .mName = "far-cascade-every-frame", .mFarCascadeReuse = 0 },
                    { .mName = "grass-cull-off", .mGrassCull = 0 },
                    { .mName = "resting-casters-off", .mRestingCasters = 0 },
                    { .mName = "part-lists-off", .mPartLists = 0 },
                    { .mName = "serial-states", .mParallelStates = 0 },
                    { .mName = "cutout-prepass-off", .mCutoutPrepass = 0 },
                    { .mName = "grass-prepass-off", .mGrassPrepass = 0 },
                    { .mName = "no-chunks", .mLeftOut = Mask_Static },
                    { .mName = "no-objects", .mLeftOut = Mask_Object },
                    { .mName = "no-actors", .mLeftOut = Mask_Actor },
                    { .mName = "no-terrain", .mLeftOut = Mask_Terrain },
                    { .mName = "unlit", .mParallax = 0, .mDebug = Unlit | NoSun },
                    { .mName = "gl-equivalent-classic", .mShadowFilter = 1, .mParallax = 0, .mPbr = 0,
                        .mTerrainBlend = 0, .mPointShadows = 0 },
                    { .mName = "full-no-parallax-pcf", .mShadowFilter = 1, .mParallax = 0 },
                    { "baseline-again" },
                    // Not part of a cycle's comparison: a picture of the occlusion itself.
                    { .mName = "ambient-occlusion-only", .mDebug = Render::SceneFeature::DebugAmbientOcclusion },
                } };
                return all;
            }

            bool mEnabled = false;
            double mHold = 6, mStartDelay = 15, mSettle = 1.5;
            // Cycle position: mOrder.size() when finished.
            std::size_t mIndex = 0;
            bool mStarted = false;
            Clock::time_point mSceneSince{}, mPhaseStart{}, mHoldStart{};
            bool mSceneSeen = false, mHolding = false;
            std::uint64_t mFrames = 0;
            std::uint64_t mDraws = 0, mCalls = 0, mPrepass = 0;
            double mCull = 0, mPrepare = 0, mSubmit = 0, mReady = 0, mWait = 0, mOutside = 0, mExclusive = 0, mHeld = 0;
            struct Sum
            {
                std::string mName;
                double mTotal = 0;
                std::uint64_t mCount = 0;
            };
            std::vector<Sum> mGpu;
            // Fixed set (OPENMW_VULKAN_FEATURE_SET).
            const FeatureSet* mFixed = nullptr;
            // The sets cycled through, in order: all of them, or those named
            // (comma separated) by OPENMW_VULKAN_FEATURE_CYCLE_SETS.
            std::vector<const FeatureSet*> mOrder;

            FeatureCycle()
            {
                if (const char* name = std::getenv("OPENMW_VULKAN_FEATURE_SET"); name && *name)
                {
                    for (const auto& set : sets())
                        if (std::string_view(set.mName) == name)
                            mFixed = &set;
                    if (!mFixed)
                        Log(Debug::Warning) << "Vulkan: unknown OPENMW_VULKAN_FEATURE_SET " << name;
                }
                const char* value = std::getenv("OPENMW_VULKAN_FEATURE_CYCLE");
                if (!value || !*value)
                    return;
                char* end = nullptr;
                const double hold = std::strtod(value, &end);
                if (end == value || !(hold > 0))
                    return;
                mEnabled = true;
                mHold = hold;
                if (const char* names = std::getenv("OPENMW_VULKAN_FEATURE_CYCLE_SETS"); names && *names)
                {
                    std::string_view rest(names);
                    while (!rest.empty())
                    {
                        const auto comma = rest.find(',');
                        const auto name = rest.substr(0, comma);
                        for (const auto& set : sets())
                            if (name == set.mName)
                                mOrder.push_back(&set);
                        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                    }
                }
                if (mOrder.empty())
                    for (const auto& set : sets())
                        if (!(set.mDebug & Render::SceneFeature::DebugAmbientOcclusion))
                            mOrder.push_back(&set);
                for (double* next : { &mStartDelay, &mSettle })
                {
                    if (*end != ',')
                        break;
                    const char* cursor = end + 1;
                    const double parsed = std::strtod(cursor, &end);
                    if (end == cursor)
                        break;
                    *next = std::max(parsed, 0.0);
                }
            }

            bool active() const { return mEnabled || mFixed; }

            const FeatureSet& current() const
            {
                static const FeatureSet baseline;
                if (mEnabled && mStarted && mIndex < mOrder.size())
                    return *mOrder[mIndex];
                return mFixed ? *mFixed : baseline;
            }

            // Once per frame, before the frame reads its settings. The
            // timings are those of the most recently completed frames.
            void frame(std::size_t sceneDraws, const Render::EffectDiagnostics& gpu,
                const Render::DrawDiagnostics& draws, const std::array<double, 5>& phases,
                const std::array<double, 4>& owner)
            {
                if (!mEnabled || mIndex >= mOrder.size())
                    return;
                const auto now = Clock::now();
                const auto seconds
                    = [&](Clock::time_point since) { return std::chrono::duration<double>(now - since).count(); };
                if (!mStarted)
                {
                    // Loading screens and menus draw only a handful of quads.
                    if (sceneDraws < 200)
                    {
                        mSceneSeen = false;
                        return;
                    }
                    if (!mSceneSeen)
                    {
                        mSceneSeen = true;
                        mSceneSince = now;
                    }
                    if (seconds(mSceneSince) < mStartDelay)
                        return;
                    mStarted = true;
                    mPhaseStart = now;
                    mHolding = false;
                    Log(Debug::Warning) << "Vulkan feature cycle: start, " << mOrder.size() << " sets, hold "
                                        << mHold << " s, settle " << mSettle << " s";
                    return;
                }
                if (!mHolding)
                {
                    if (seconds(mPhaseStart) < mSettle)
                        return;
                    mHolding = true;
                    mHoldStart = now;
                    mFrames = mDraws = mCalls = mPrepass = 0;
                    mCull = mPrepare = mSubmit = mReady = mWait = mOutside = mExclusive = mHeld = 0;
                    mGpu.clear();
                    return;
                }
                ++mFrames;
                mDraws += draws.mLogicalDraws;
                mCalls += draws.mDrawCalls;
                mPrepass += draws.mPrepassDraws;
                mCull += phases[1];
                mPrepare += phases[2];
                mSubmit += phases[3];
                mReady += phases[0];
                mWait += owner[0];
                mOutside += owner[1];
                mExclusive += owner[2];
                mHeld += owner[3];
                if (gpu.mGpuAvailable)
                    for (const auto& region : gpu.mGpu)
                    {
                        auto entry = std::find_if(
                            mGpu.begin(), mGpu.end(), [&](const Sum& sum) { return sum.mName == region.mName; });
                        if (entry == mGpu.end())
                            entry = mGpu.insert(mGpu.end(), Sum{ region.mName });
                        entry->mTotal += region.mMilliseconds;
                        ++entry->mCount;
                    }
                const double held = seconds(mHoldStart);
                if (held < mHold)
                    return;
                {
                    const double frames = static_cast<double>(std::max<std::uint64_t>(mFrames, 1));
                    Log line(Debug::Warning);
                    line << "Vulkan feature cycle [" << mIndex + 1 << "/" << mOrder.size() << "] "
                         << mOrder[mIndex]->mName << ": frames=" << mFrames << " frame=" << held * 1000 / frames
                         << "ms fps=" << frames / held << " draws=" << mDraws / frames << " calls=" << mCalls / frames
                         << " prepass=" << mPrepass / frames << " cull=" << mCull / frames
                         << "ms prepare=" << mPrepare / frames << "ms submit=" << mSubmit / frames
                         << "ms ready=" << mReady / frames << "ms owner-wait=" << mWait / frames
                         << "ms outside=" << mOutside / frames << "ms exclusive=" << mExclusive / frames
                         << "ms held-frames=" << mHeld << " | GPU:";
                    // Averaged over every sampled frame: a region absent from
                    // some frames counts as zero there.
                    for (const auto& sum : mGpu)
                        line << " [" << sum.mName << "]=" << sum.mTotal / frames;
                }
                ++mIndex;
                mPhaseStart = now;
                mHolding = false;
                if (mIndex >= mOrder.size())
                    Log(Debug::Warning) << "Vulkan feature cycle: complete";
            }
        };

        // Runs one frame job at a time on a second thread, so the owner
        // thread can go on with the next simulation step meanwhile. The job
        // is either the frame's submission (Backend::renderPasses) or, with
        // OPENMW_VULKAN_THREADED_PREPARE, its whole preparation as well.
        // The backend has a single producer: between kick() and join() the
        // owner must make no backend call and must leave everything the
        // job uses untouched.
        class FrameThread
        {
        public:
            using Job = std::function<bool()>;

            FrameThread() = default;
            FrameThread(const FrameThread&) = delete;
            FrameThread& operator=(const FrameThread&) = delete;
            ~FrameThread() { shutdown(); }

            void kick(Job job)
            {
                {
                    const std::lock_guard lock(mMutex);
                    if (mPhase != Phase::Idle || mStop)
                        throw std::logic_error("Vulkan frame thread is busy");
                    if (!mThread.joinable())
                    {
                        mThread = std::thread([this] { run(); });
#ifdef __linux__
                        pthread_setname_np(mThread.native_handle(), "vulkan frame"); // for profilers
#endif
                    }
                    mJob = std::move(job);
                    mPhase = Phase::Queued;
                }
                mWake.notify_one();
            }

            // Wait for the kicked job: its result, or its exception.
            // milliseconds is the time the job took. Work the job passes to
            // serviceOnOwner runs here meanwhile; idle() is called a few times
            // per second while waiting.
            template <class Idle>
            bool join(double& milliseconds, Idle&& idle)
            {
                std::unique_lock lock(mMutex);
                for (;;)
                {
                    const bool signalled = mDone.wait_for(lock, std::chrono::milliseconds(200),
                        [&] { return mPhase == Phase::Finished || mService; });
                    if (!signalled)
                    {
                        lock.unlock();
                        idle();
                        lock.lock();
                        continue;
                    }
                    if (mPhase == Phase::Finished)
                        break;
                    const auto* service = mService;
                    lock.unlock();
                    std::exception_ptr error;
                    try
                    {
                        (*service)();
                    }
                    catch (...)
                    {
                        error = std::current_exception();
                    }
                    lock.lock();
                    mService = nullptr;
                    mServiceError = error;
                    mServiced.notify_all();
                }
                mPhase = Phase::Idle;
                milliseconds = mMilliseconds;
                if (auto error = std::exchange(mError, nullptr))
                    std::rethrow_exception(error);
                return mResult;
            }

            // From inside the job: run `service` on the owner thread, which
            // does so when it next joins, and wait for it. The owner may be
            // anywhere in its simulation step until then, so the job must not
            // hold anything the owner needs to get there.
            void serviceOnOwner(const std::function<void()>& service)
            {
                std::unique_lock lock(mMutex);
                mService = &service;
                mDone.notify_all();
                mServiced.wait(lock, [&] { return !mService; });
                if (auto error = std::exchange(mServiceError, nullptr))
                    std::rethrow_exception(error);
            }

            // A queued job still completes. No kick may follow.
            void shutdown()
            {
                {
                    const std::lock_guard lock(mMutex);
                    mStop = true;
                }
                mWake.notify_one();
                if (mThread.joinable())
                    mThread.join();
            }

        private:
            enum class Phase
            {
                Idle,
                Queued,
                Running,
                Finished
            };

            void run()
            {
                std::unique_lock lock(mMutex);
                for (;;)
                {
                    mWake.wait(lock, [&] { return mStop || mPhase == Phase::Queued; });
                    if (mPhase != Phase::Queued)
                        return;
                    mPhase = Phase::Running;
                    const Job job = std::move(mJob);
                    lock.unlock();
                    bool result = false;
                    std::exception_ptr error;
                    const auto start = std::chrono::steady_clock::now();
                    try
                    {
                        result = job();
                    }
                    catch (...)
                    {
                        error = std::current_exception();
                    }
                    const double milliseconds
                        = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                    lock.lock();
                    mResult = result;
                    mError = error;
                    mMilliseconds = milliseconds;
                    mPhase = Phase::Finished;
                    mDone.notify_all();
                }
            }

            std::mutex mMutex;
            std::condition_variable mWake, mDone, mServiced;
            Phase mPhase = Phase::Idle;
            Job mJob;
            const std::function<void()>* mService = nullptr;
            std::exception_ptr mServiceError;
            bool mResult = false;
            std::exception_ptr mError;
            double mMilliseconds = 0;
            bool mStop = false;
            std::thread mThread;
        };

        // The settings as the renderer started with them: surface shaders are
        // compiled with or without these features.
        bool startupAmbientOcclusion()
        {
            static const bool enabled = Settings::shaders().mVulkanAmbientOcclusion.get() == "native";
            return enabled;
        }

        bool startupWetSurfaces()
        {
            static const bool enabled = Settings::shaders().mVulkanWetSurfaces.get();
            return enabled;
        }

        Render::BackendOptions withSwitches(Render::BackendOptions options, const Switches& switches)
        {
            options.mDepthPrepass = switches.mDepthPrepass;
            options.mTerrainOccluders = switches.mTerrainOccluders;
            options.mSolidShadowCasters = switches.mSolidShadowCasters;
            // Compiled into the surface pipelines (BackendOptions).
            options.mAmbientOcclusion = startupAmbientOcclusion();
            options.mWetSurfaces = startupWetSurfaces();
            return options;
        }

        Render::Matrix matrix(const osg::Matrixd& source)
        {
            Render::Matrix result;
            std::copy_n(source.ptr(), 16, result.begin());
            return result;
        }

        struct PrepareTimer
        {
            using Clock = std::chrono::steady_clock;
            double& mMilliseconds;
            Clock::time_point mStart = Clock::now();
            ~PrepareTimer()
            {
                mMilliseconds += std::chrono::duration<double, std::milli>(Clock::now() - mStart).count();
            }
        };

        struct MeshStorage
        {
            Render::Backend& mBackend;
            Render::Residency& mBudget;
            Render::Residency::Charge mResidency;
            Render::MeshHandle mHandle;
            std::size_t mVertices = 0, mIndices = 0;
            bool mCanonical = false;
            std::uint64_t mSeen = 0;
            MeshStorage(Render::Backend& backend, Render::Residency& budget)
                : mBackend(backend)
                , mBudget(budget)
                , mResidency(&budget)
            {
            }
            ~MeshStorage()
            {
                if (mHandle)
                    mBackend.releaseMesh(mHandle);
            }
        };

        // Per-instance placements of a hardware-instanced geometry (groundcover).
        struct GpuInstances
        {
            Render::Backend& mBackend;
            Render::Residency::Charge mResidency;
            // Empty when the source's instancing is unsupported.
            Render::InstanceHandle mHandle;
            std::size_t mRevision = 0;
            GpuInstances(Render::Backend& backend, Render::Residency& budget)
                : mBackend(backend)
                , mResidency(&budget)
            {
            }
            ~GpuInstances()
            {
                if (mHandle)
                    mBackend.releaseInstances(mHandle);
            }
        };

        struct GpuMesh;
        struct SharedMesh
        {
            RenderAssets::MeshKey mKey;
            std::shared_ptr<MeshStorage> mStorage;
            // Cleared before retirement, including unused/failed frame plans.
            std::uint64_t mPendingFrame = 0;
            GpuMesh* mPendingOwner = nullptr;
        };

        enum class MeshWork
        {
            None,
            Static,
            BuildStream,
            UpdateStream,
            Alias,
            // Waiting for the owner thread to classify the source drawable
            // (see classifyOnOwner). Not drawn until the frame after.
            Deferred
        };

        // Static-mesh classification for geometries currently in view, or
        // classified on the owner for an earlier frame. The map is populated on
        // the owner thread before a frame is handed to the frame thread (and
        // after it joins), and only read while that frame is prepared; the
        // observer pointer rejects a reused address after a geometry is freed.
        struct ClassifiedGeometry
        {
            osg::observer_ptr<const osg::Geometry> mSource;
            RenderAssets::StaticMeshTraits mTraits;
            bool mStaticSurface = false;
        };

        struct GpuMesh
        {
            Render::Backend& mBackend;
            std::shared_ptr<MeshStorage> mStorage;
            Render::MeshHandle mHandle;
            Render::MeshHandle mCheckedHandle;
            std::uint64_t mCheckedFrame = 0;
            osg::observer_ptr<const osg::Object> mSource;
            std::size_t mRevision = 0;
            std::optional<std::size_t> mRejectedRevision;
            std::size_t mVertices = 0;
            std::size_t mIndices = 0;
            std::size_t mTopologyRevision = 0;
            std::unique_ptr<RenderAssets::MeshStream> mStream;
            std::uint64_t mSeen = 0;
            std::uint64_t mPreparedFrame = 0;
            std::size_t mPreparedRevision = 0, mPreparedTopology = 0;
            std::size_t mWorkSize = 0;
            unsigned mPreparedUV = 0;
            MeshWork mWork = MeshWork::None;
            bool mWorkDone = false;
            osg::ref_ptr<const osg::Geometry> mPreparedSource;
            RenderAssets::MeshBuffers mPreparedBuffers;
            RenderAssets::StaticMeshTraits mTraits;
            RenderAssets::StaticMeshBuilder* mBuilder = nullptr;
            std::exception_ptr mPreparationError;
            GpuMesh* mPreparedOwner = nullptr;
            SharedMesh* mCanonical = nullptr;
            std::unique_ptr<GpuInstances> mInstances;
            // Terrain blending eligibility of the source drawable (-1: not yet
            // determined). The record is recreated with its drawable, so the
            // flag cannot outlive it the way a raw-pointer map entry could.
            std::int8_t mStaticSurface = -1;
            // mTraits holds the source's classification (it needs the scene
            // graph above the drawable, like mStaticSurface).
            bool mClassified = false;
            // Queued for the owner thread this frame.
            bool mClassifyQueued = false;
            explicit GpuMesh(Render::Backend& backend, Render::Residency& residency)
                : mBackend(backend)
                , mStorage(std::make_shared<MeshStorage>(backend, residency))
            {
            }
            void upload(std::span<const Render::Vertex> vertices, std::span<const std::uint32_t> indices,
                bool verticesOnly = false, std::size_t liveVertices = 0)
            {
                if (mStorage.use_count() > 1 || mStorage->mCanonical)
                {
                    mStorage = std::make_shared<MeshStorage>(mBackend, mStorage->mBudget);
                    mHandle = {};
                }
                if (mHandle && mVertices == vertices.size() && mIndices == indices.size())
                    mBackend.updateMesh(mHandle, verticesOnly && liveVertices ? vertices.first(liveVertices) : vertices,
                        verticesOnly ? std::span<const std::uint32_t>{} : indices);
                else
                {
                    const auto replacement = mBackend.createMesh(vertices, indices);
                    if (mHandle)
                        mBackend.releaseMesh(mHandle);
                    mHandle = replacement;
                }
                mStorage->mHandle = mHandle;
                mStorage->mVertices = vertices.size();
                mStorage->mIndices = indices.size();
                mStorage->mResidency.set(vertices.size_bytes()
                    + Render::meshIndexBytes(indices.size(), Render::narrowMeshIndices(vertices.size())));
                mStorage->mResidency.touch();
                mVertices = vertices.size();
                mIndices = indices.size();
            }
        };

        struct GpuTexture
        {
            Render::Backend& mBackend;
            Render::Residency::Charge mResidency;
            // Alias bindings retain the one charged, immutable image upload.
            std::shared_ptr<GpuTexture> mStorage;
            Render::TextureHandle mHandle;
            osg::observer_ptr<const osg::Image> mImage;
            unsigned mRevision = 0;
            Render::TextureFormat mFormat = Render::TextureFormat::RGBA8;
            bool mSrgb = false;
            bool mPreview = false;
            std::uint64_t mSeen = 0;
            std::uint64_t mUpgradeRetry = 0;
            explicit GpuTexture(Render::Backend& backend, Render::Residency* residency = nullptr)
                : mBackend(backend)
                , mResidency(residency)
            {
            }
            ~GpuTexture()
            {
                if (mHandle)
                    mBackend.releaseTexture(mHandle);
            }
        };

        std::size_t geometryRevision(const osg::Geometry& geometry, unsigned uvUnit)
        {
            std::size_t result = 0;
            const auto add = [&](const osg::BufferData* data) {
                const auto value = reinterpret_cast<std::uintptr_t>(data)
                    ^ (data ? std::size_t(data->getModifiedCount()) * 0x9e3779b9u : 0);
                result ^= value + 0x9e3779b9u + (result << 6) + (result >> 2);
            };
            add(geometry.getVertexArray());
            result ^= geometry.getVertexArray() ? geometry.getVertexArray()->getNumElements() : 0;
            for (const auto* uv : RenderAssets::uvChannelArrays(geometry, uvUnit))
                add(uv);
            add(geometry.getColorArray());
            add(geometry.getNormalArray());
            for (const auto* channel : { geometry.getColorArray(), geometry.getNormalArray() })
                result = result * 31 + (channel ? static_cast<unsigned>(channel->getBinding()) : 0);
            for (const auto& primitive : geometry.getPrimitiveSetList())
            {
                add(primitive);
                result = result * 31 + (primitive ? primitive->getMode() : 0);
                result = result * 31 + (primitive ? primitive->getNumIndices() : 0);
                result = result * 31 + (primitive ? primitive->getNumInstances() : 0);
            }
            return result;
        }

        std::size_t topologyRevision(const osg::Geometry& geometry)
        {
            std::size_t result = geometry.getVertexArray() ? geometry.getVertexArray()->getNumElements() : 0;
            for (const auto* channel : { geometry.getColorArray(), geometry.getNormalArray() })
                result = result * 31 + (channel ? static_cast<unsigned>(channel->getBinding()) : 0);
            for (const auto& primitive : geometry.getPrimitiveSetList())
            {
                result ^= reinterpret_cast<std::uintptr_t>(primitive.get())
                    + (primitive ? std::size_t(primitive->getModifiedCount()) << 1 : 0) + (result << 6) + (result >> 2);
                result = result * 31 + (primitive ? primitive->getMode() : 0);
                result = result * 31 + (primitive ? primitive->getNumIndices() : 0);
                result = result * 31 + (primitive ? primitive->getNumInstances() : 0);
            }
            return result;
        }

        Render::AlphaCompare alphaComparison(GLenum function)
        {
            switch (function)
            {
                case GL_NEVER:
                    return Render::AlphaCompare::Never;
                case GL_LESS:
                    return Render::AlphaCompare::Less;
                case GL_LEQUAL:
                    return Render::AlphaCompare::LessEqual;
                case GL_EQUAL:
                    return Render::AlphaCompare::Equal;
                case GL_NOTEQUAL:
                    return Render::AlphaCompare::NotEqual;
                case GL_GEQUAL:
                    return Render::AlphaCompare::GreaterEqual;
                case GL_GREATER:
                    return Render::AlphaCompare::Greater;
                default:
                    return Render::AlphaCompare::Always;
            }
        }
    }

    class VulkanFrameDriver::Impl final : public MyGUIPlatform::DrawSink
    {
    public:
        struct TextureBinding
        {
            osg::observer_ptr<const osg::Texture2D> mSource;
            std::array<std::uint64_t, 3> mFrame{};
            std::array<Render::TextureHandle, 3> mHandles{};
            RenderAssets::ImageBinding<GpuTexture> mResident;
        };

        Impl(osgViewer::Viewer& viewer, const Render::BackendOptions& options)
            : mViewer(viewer)
            , mWindow(options.mWindow)
            , mPbrEnabled(options.mPbr)
            , mModule(Render::BackendModule::load(modulePath(), withSwitches(options, mSwitches)))
            , mAssetWorkers(SceneUtil::ParallelWork::workersFor(std::thread::hardware_concurrency()))
        {
            // CPU scene callbacks (including skinning and terrain selection)
            // run once on the owner thread; they never submit a GL world frame.
            constexpr std::uint64_t MiB = 1024 * 1024;
            mStates.reserve(8192);
            mMeshes.reserve(4096);
            mTextureBindings.reserve(2048);
            mImageVariants.reserve(2048);
            mLightSets.reserve(1024);
            mGuiMeshes.reserve(128);
            const auto& device = backend().deviceInfo();
            const auto localMemory = device.mLocalMemoryBudgetBytes
                ? std::min(device.mLocalMemoryBytes, device.mLocalMemoryBudgetBytes)
                : device.mLocalMemoryBytes;
            mMeshResidency.setLimit(Render::Residency::limit(localMemory, 16, 32 * MiB, 512 * MiB, 64 * MiB),
                Render::Residency::limit(localMemory, 4, 64 * MiB, 2048 * MiB, 256 * MiB));
            mTextureResidency.setLimit(Render::Residency::limit(localMemory, 8, 64 * MiB, 2048 * MiB, 256 * MiB),
                Render::Residency::limit(localMemory, 2, 128 * MiB, 4096 * MiB, 1024 * MiB));
            viewer.setThreadingModel(osgViewer::Viewer::SingleThreaded);
            viewer.setIncrementalCompileOperation(nullptr);
            osg::ref_ptr<osg::DisplaySettings> display = new osg::DisplaySettings;
            display->setStereo(false);
            // Two, as osgViewer::Renderer keeps for its draw thread: each
            // owns a cull visitor, state graph and render stage. Without
            // threaded preparation only the first is used.
            for (auto& view : mSceneViews)
            {
                view = new osgUtil::SceneView;
                view->setDefaults(osgUtil::SceneView::NO_SCENEVIEW_LIGHT);
                {
                    osg::ref_ptr<LeafPoolCullVisitor> cull = new LeafPoolCullVisitor;
                    const auto* defaults = view->getCullVisitor();
                    cull->setStateGraph(view->getStateGraph());
                    cull->setRenderStage(view->getRenderStage());
                    cull->setIdentifier(const_cast<osgUtil::CullVisitor*>(defaults)->getIdentifier());
                    view->setCullVisitor(cull);
                }
                view->setDisplaySettings(display);
                view->setCamera(viewer.getCamera(), false);
                view->setState(viewer.getCamera()->getGraphicsContext()->getState());
            }
            mRenderer = new NativeRenderer(viewer.getCamera());
            mRenderer->mDevice = &device;
            mRenderer->mRender = [this] { render(); };
            mRenderer->mStats = [this](int level) {
                syncBackend();
                if (!mStats)
                    mStats = std::make_unique<Vulkan::StatsOverlay>(backend());
                mStats->setLevel(level);
            };
            mRenderer->mFinishFrame = [this] { syncBackend(); };
            mRenderer->mPresentMode = [this](Render::PresentMode mode) {
                syncBackend();
                backend().setPresentMode(mode);
            };
            mRenderer->mCapture = [this](bool includeGui) {
                syncBackend();
                backend().requestCapture(includeGui);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                do
                {
                    render();
                    syncBackend();
                    auto pixels = backend().takeCapture();
                    if (pixels.mWidth)
                        return pixels;
                    SDL_PumpEvents();
                } while (std::chrono::steady_clock::now() < deadline);
                throw std::runtime_error("Vulkan screenshot could not acquire a frame within two seconds");
            };
            const std::array<std::byte, 4> transparent{};
            mTransparent = backend().createTexture(1, 1, transparent, false, false);
            {
                // rollNoise (fireandsmoke.glsl).
                constexpr unsigned side = 256;
                std::vector<std::byte> own(side * side), texels(side * side * 4, std::byte{ 255 });
                std::minstd_rand random(7);
                for (auto& value : own)
                    value = static_cast<std::byte>(random() >> 8);
                for (unsigned y = 0; y < side; ++y)
                    for (unsigned x = 0; x < side; ++x)
                    {
                        texels[(y * side + x) * 4] = own[y * side + x];
                        texels[(y * side + x) * 4 + 1] = own[(y + 17) % side * side + (x + 37) % side];
                    }
                mAirNoise = backend().createTexture(side, side, texels, false, false);
            }
            mSkinning = std::make_unique<Vulkan::GpuSkinning>(backend());
            // Developer aid: per-pass GPU timestamps without the stats overlay
            // (reported with "Vulkan slow frame" warnings).
            // 2 also times the window scene's draws by kind of content; 3 does
            // so too and reports every two seconds, slow frame or not.
            if (const char* timings = std::getenv("OPENMW_VULKAN_GPU_TIMINGS");
                timings && *timings >= '1' && *timings <= '3')
            {
                backend().setEffectDiagnostics(true);
                mCategoryTimings = *timings != '1';
                mPeriodicTimings = *timings == '3';
            }
            if (mFeatureCycle.mEnabled)
            {
                backend().setEffectDiagnostics(true);
                mCategoryTimings = true;
            }
            if (mFeatureCycle.mFixed)
                Log(Debug::Info) << "Vulkan: OPENMW_VULKAN_FEATURE_SET=" << mFeatureCycle.mFixed->mName;
            // Developer aid: OPENMW_VULKAN_AUTO_SCREENSHOT="<seconds>[,<seconds>...]"
            // saves the presented window that long after startup, as binary
            // PPM files named by OPENMW_VULKAN_AUTO_SCREENSHOT_PREFIX plus an
            // index (default "vulkan-auto-"). For headless visual checks.
            if (const char* times = std::getenv("OPENMW_VULKAN_AUTO_SCREENSHOT"); times && *times)
            {
                for (const char* cursor = times; *cursor;)
                {
                    char* end = nullptr;
                    const double seconds = std::strtod(cursor, &end);
                    if (end == cursor)
                        break;
                    mAutoScreenshotTimes.push_back(seconds);
                    cursor = *end == ',' ? end + 1 : end;
                }
                std::sort(mAutoScreenshotTimes.begin(), mAutoScreenshotTimes.end());
                if (const char* prefix = std::getenv("OPENMW_VULKAN_AUTO_SCREENSHOT_PREFIX"); prefix && *prefix)
                    mAutoScreenshotPrefix = prefix;
            }
            if (Settings::shaders().mVulkanMeshCache && !options.mPipelineCachePath.empty())
                mMeshBuilder.setCache(RenderAssets::MeshDiskCache::open(
                    options.mPipelineCachePath.parent_path() / RenderAssets::MeshCacheDirectoryName,
                    std::uint64_t(Settings::shaders().mVulkanMeshCacheSize) * MiB));
            Log(Debug::Info) << "Vulkan Renderer: " << backend().deviceInfo().mName;
            mSwitches.log();
            SDL_SetWindowTitle(options.mWindow, "OpenMW — Vulkan");
            // Publish the callback only after construction can no longer fail
            // while allocating renderer resources.
            viewer.getCamera()->setRenderer(mRenderer);
        }

        ~Impl() override
        {
            // No frame may still be recording when resources go away.
            try
            {
                finishSubmittedFrame();
            }
            catch (...)
            {
            }
            mSubmit.shutdown();
            releaseBloom();
            releaseSmokeMap();
            mRenderer->mDevice = nullptr;
            mRenderer->mRender = {};
            mRenderer->mStats = {};
            mRenderer->mFinishFrame = {};
            mRenderer->mPresentMode = {};
            mRenderer->mCapture = {};
            mSkinning.reset();
            mBlockCasters.clear();
            mMeshes.clear();
            mGuiMeshes.clear();
            mParticleMeshes.clear();
            mPlumes.clear();
            mTextures.clear();
            mTargets.clear();
            backend().releaseTexture(mTransparent);
            backend().releaseTexture(mAirNoise);
            logMeshConversion(Debug::Info, false);
        }

        // "Mesh builds" counts conversions planned per frame; this adds what
        // they cost: importer conversion, meshoptimizer and disk cache use.
        void logMeshConversion(Debug::Level level, bool sinceLastReport)
        {
            const auto now = mMeshBuilder.stats();
            const auto& base = sinceLastReport ? mReportedMeshStats : RenderAssets::StaticMeshBuildStats{};
            const auto ms = [](std::uint64_t ns) { return ns / 1e6; };
            // Before the log line takes the log's lock: the cache's writer
            // thread logs while holding the cache's.
            const auto& cache = mMeshBuilder.cache();
            const auto disk = cache ? cache->stats() : RenderAssets::MeshCacheStats{};
            Log log(level);
            log << "Vulkan mesh conversion (" << (sinceLastReport ? "since last report" : "session total")
                << "): converted=" << now.mBuilt - base.mBuilt << " in "
                << ms(now.mConvertNanoseconds - base.mConvertNanoseconds)
                << "ms, optimised=" << now.mOptimized - base.mOptimized << " in "
                << ms(now.mOptimizeNanoseconds - base.mOptimizeNanoseconds)
                << "ms, cache hits=" << now.mCacheHits - base.mCacheHits << " in "
                << ms(now.mCacheLoadNanoseconds - base.mCacheLoadNanoseconds)
                << "ms, cache stores=" << now.mCacheStores - base.mCacheStores;
            if (const auto triangles = now.mOptimizedTriangles - base.mOptimizedTriangles)
            {
                // Post-transform cache misses per triangle over all optimised
                // triangles: proportional to vertex shader invocations.
                const double before = double(now.mAcmrBeforeMilli - base.mAcmrBeforeMilli) / 1000 / triangles;
                const double after = double(now.mAcmrAfterMilli - base.mAcmrAfterMilli) / 1000 / triangles;
                log << ", ACMR " << before << " -> " << after << " over " << triangles << " triangles";
            }
            if (cache)
            {
                log << "; disk cache " << disk.mEntries << " entries, " << disk.mBytes / 1048576.0
                    << " MiB, hits=" << disk.mHits << " misses=" << disk.mMisses << " corrupt=" << disk.mCorrupt
                    << " written=" << disk.mWrites << " (" << disk.mWriteBytes / 1048576.0
                    << " MiB) dropped=" << disk.mDropped << " evicted=" << disk.mEvictions;
            }
            if (sinceLastReport)
                mReportedMeshStats = now;
        }

        bool mShadowCasting = false;
        std::vector<std::pair<const osg::Uniform*, std::shared_ptr<Render::ShadowSet>>> mShadowSets;
        std::size_t mShadowSetsUsed = 0;

        Render::Backend& backend() { return mModule->backend(); }

        struct TargetRecord
        {
            osg::observer_ptr<const osg::Texture2D> mSource;
            std::unique_ptr<GpuTexture> mTexture;
            std::unique_ptr<GpuTexture> mShadowDepth;
            unsigned mWidth = 0;
            unsigned mHeight = 0;
            Render::TargetFormat mFormat = Render::TargetFormat::RGBA8;
        };

        Render::TextureHandle target(
            const osg::Texture2D& source, unsigned fallbackWidth = 0, unsigned fallbackHeight = 0)
        {
            const auto found = mTargets.find(&source);
            if (found != mTargets.end() && found->second.mSource.get() == &source)
            {
                if (!fallbackWidth)
                    fallbackWidth = found->second.mWidth;
                if (!fallbackHeight)
                    fallbackHeight = found->second.mHeight;
            }
            const auto width
                = source.getTextureWidth() > 0 ? static_cast<unsigned>(source.getTextureWidth()) : fallbackWidth;
            const auto height
                = source.getTextureHeight() > 0 ? static_cast<unsigned>(source.getTextureHeight()) : fallbackHeight;
            if (!width || !height)
                return mTransparent;
            const auto format = source.getInternalFormat() == GL_DEPTH_COMPONENT
                    || source.getInternalFormat() == GL_DEPTH_COMPONENT16
                    || source.getInternalFormat() == GL_DEPTH_COMPONENT24
                    || source.getInternalFormat() == GL_DEPTH_COMPONENT32F
                ? Render::TargetFormat::ShadowMap
                : source.getInternalFormat() == GL_RGBA16F || source.getInternalFormat() == GL_RGB16F
                ? Render::TargetFormat::RGBA16F
                : Render::TargetFormat::RGBA8;
            auto& record = mTargets[&source];
            if (record.mSource.get() != &source || record.mWidth != width || record.mHeight != height
                || record.mFormat != format)
            {
                if (const auto binding = mTextureBindings.find(&source); binding != mTextureBindings.end())
                    binding->second.mResident = {};
                PrepareTimer timer{ mPrepare.mTargets };
                auto replacement = std::make_unique<GpuTexture>(backend());
                auto sampling = RenderAssets::OsgImporter::importSampler(source);
                if (format == Render::TargetFormat::ShadowMap)
                {
                    sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
                    sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
                }
                replacement->mHandle = backend().createRenderTarget(width, height, sampling, format);
                record.mSource = &source;
                // Earlier passes can already reference these handles. Keep
                // ownership through submission, just like replaced textures.
                if (record.mTexture)
                    mReplacedTextures.emplace_back(std::move(record.mTexture));
                if (record.mShadowDepth)
                    mReplacedTextures.emplace_back(std::move(record.mShadowDepth));
                record.mTexture = std::move(replacement);
                record.mWidth = width;
                record.mHeight = height;
                record.mFormat = format;
            }
            return record.mTexture->mHandle;
        }

        // What a depth-only target (a shadow map or OverheadMap) holds. Solid
        // casters write no colour, so its colour image says nothing.
        Render::TextureHandle shadowDepth(const osg::Texture2D& source)
        {
            const auto shadowTarget = target(source);
            auto& record = mTargets.at(&source);
            if (!record.mShadowDepth)
            {
                record.mShadowDepth = std::make_unique<GpuTexture>(backend());
                record.mShadowDepth->mHandle = backend().depthTexture(shadowTarget);
            }
            return record.mShadowDepth->mHandle;
        }

        Render::TextureHandle texture(const osg::Texture2D* source, bool gui, bool allowPreview = false)
        {
            if (!source)
                return {};
            auto& binding = mTextureBindings[source];
            if (binding.mSource.get() != source)
            {
                binding = {};
                binding.mSource = source;
            }
            const unsigned slot = gui ? 1 : allowPreview ? 2 : 0;
            if (binding.mFrame[slot] != mSerial)
            {
                const auto* image = source->getImage();
                const auto sampling = RenderAssets::OsgImporter::importSampler(*source);
                auto resident = image ? binding.mResident.find(*image, sampling) : nullptr;
                const bool useResident = resident && resident->mHandle
                    && (!resident->mPreview || (allowPreview && sampling.mUseMipmaps && !imageStorage(*image, sampling)));
                if (useResident)
                {
                    touchTexture(*resident);
                    ++mPrepare.mTextureBindingHits;
                    binding.mHandles[slot] = resident->mHandle;
                }
                else
                    binding.mHandles[slot] = importTexture(source, gui, allowPreview, binding);
                binding.mFrame[slot] = mSerial;
            }
            return binding.mHandles[slot];
        }

        struct ImagePreparation
        {
            osg::ref_ptr<const osg::Image> mSource;
            unsigned mRevision;
            unsigned mNeededVariants;
            std::size_t mWorkSize;
            std::shared_ptr<const Render::ImageAsset> mConverted;
            std::exception_ptr mError;
        };

        std::shared_ptr<GpuTexture> imageStorage(
            const osg::Image& image, const Render::SamplerState& sampling, bool allowPreview = false)
        {
            return mImageVariants.find(image, sampling.mUseMipmaps, [&](const auto& storage) {
                if (storage.mPreview && !allowPreview)
                    return false;
                const Render::TextureLevel level{ static_cast<std::uint32_t>(image.s()),
                    static_cast<std::uint32_t>(image.t()), {} };
                return backend().supportsTexture({ storage.mFormat, storage.mSrgb, false, { &level, 1 } }, sampling);
            });
        }

        void planTexture(const osg::Texture2D* source, bool allowPreview = false)
        {
            if (!source)
                return;
            auto [planned, inserted] = mPlannedTextures.getOrCreate(source);
            const unsigned char policy = allowPreview ? 2 : 1;
            if (inserted)
                planned = 0;
            if (planned & policy)
                return;
            planned |= policy;
            const auto* image = source->getImage();
            if (!image || !image->data() || !RenderAssets::OsgImporter::canImportImageInParallel(*image))
                return;
            const auto sampling = RenderAssets::OsgImporter::importSampler(*source);
            allowPreview = allowPreview && sampling.mUseMipmaps;
            if (const auto binding = mTextureBindings.find(source); binding != mTextureBindings.end())
                if (const auto resident = binding->second.mResident.find(*image, sampling))
                {
                    const auto& storage = resident->mStorage ? *resident->mStorage : *resident;
                    if (allowPreview && storage.mPreview && storage.mUpgradeRetry <= mSerial
                        && !imageStorage(*image, sampling))
                    {
                        if (mTextureUpgrades.getOrCreate(image).second)
                            mUpgradeRequests.emplace_back(image, sampling);
                    }
                    if (!resident->mPreview || allowPreview)
                        return;
                }
            if (imageStorage(*image, sampling, allowPreview))
                return;
            try
            {
                const auto data = RenderAssets::OsgImporter::borrowTexture(*image, mLevels, sampling.mUseMipmaps);
                if (data && backend().supportsTexture(*data, sampling))
                    return;
            }
            catch (const std::invalid_argument&)
            {
                return; // The ordinary import publishes the existing diagnostic.
            }
            const auto needed = sampling.mUseMipmaps ? 2u : 1u;
            if (const auto* index = mImagePlanIndices.find(image))
            {
                mImagePlans[*index].mNeededVariants |= needed;
                return;
            }
            // Do not materialize an entire high-resolution mod pack at once.
            // The owner still imports oversized/overflow jobs on demand; this
            // bounds additional batch storage independently of texture residency.
            constexpr std::size_t ConversionBudget = 64 * 1024 * 1024;
            std::size_t bytes = 0;
            auto width = static_cast<std::uint32_t>(image->s());
            auto height = static_cast<std::uint32_t>(image->t());
            for (unsigned level = 0; level < image->getNumMipmapLevels(); ++level)
            {
                const auto size = Render::textureLevelSize(image->getDataType() == GL_UNSIGNED_BYTE
                        ? Render::TextureFormat::RGBA8
                        : Render::TextureFormat::RGBA32F,
                    width, height);
                if (size > ConversionBudget - mPlannedImageBytes - bytes)
                    return;
                bytes += size;
                width = std::max(1u, width / 2);
                height = std::max(1u, height / 2);
            }
            const auto index = mImagePlans.size();
            Render::reserveFor(mImagePlans, index + 1);
            mImagePlans.push_back({ image, image->getModifiedCount(), needed, bytes, {}, {} });
            mImagePlanIndices.getOrCreate(image).first = index;
            Render::reserveFor(mImageJobs, mImageJobs.size() + 1);
            mImageJobs.push_back(index);
            mPlannedImageBytes += bytes;
        }

        struct MaterialTextures
        {
            bool mWater = false;
            std::optional<unsigned> mDiffuse, mMask;
            // Legacy secondary stages: dark, detail, decal, emissive.
            std::array<std::optional<unsigned>, 4> mLegacy;
        };

        // Rocks and cliffs, by the names Morrowind and its mods give their
        // textures (tx_ac_rock_01, tx_bm_rock_snow_02, ...).
        static bool rockTexture(std::string_view path)
        {
            const auto name = path.substr(path.find_last_of("/\\") + 1);
            const auto has = [&](std::string_view word) {
                return std::search(name.begin(), name.end(), word.begin(), word.end(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) == b;
                }) != name.end();
            };
            return (has("rock") || has("cliff") || has("boulder")) && !has("ingred") && !has("atronach");
        }

        // What the texture of a particle or another transparent effect says it
        // is, by its file name. Only names that leave no doubt; anything else
        // is Unknown and drawn as ever, without bloom.
        enum class EffectKind : std::uint8_t
        {
            Unknown,
            Flame,
            Spark,
            // Lightning, flares and glows of spells and the like.
            Glow,
            // Smoke and steam: no light of their own.
            Smoke,
            // Sheets of specks above a fire, left out with its new flames.
            FireAsh,
        };

        static EffectKind effectKind(std::string_view path)
        {
            std::string name(path.substr(path.find_last_of("/\\") + 1));
            name.resize(std::min(name.size(), name.find_last_of('.')));
            Misc::StringUtils::lowerCaseInPlace(name);
            const auto any = [&](std::initializer_list<std::string_view> words) {
                return std::ranges::any_of(
                    words, [&](std::string_view word) { return name.find(word) != std::string::npos; });
            };
            const bool spell = name.starts_with("vfx_");
            if (name.starts_with("tx_fireash"))
                return EffectKind::FireAsh;
            if (!spell && any({ "smoke", "steam" }) && !any({ "centurion", "gem_", "glass", "smokey" }))
                return EffectKind::Smoke;
            if (any({ "smoke", "steam", "ash", "dust", "cloud", "mist", "fog", "water", "splash", "spray", "foam",
                    "bubble", "rain", "snow", "blood", "leaf", "leaves", "menu_", "sky", "place", "brick", "pit",
                    "fern", "salt", "flower", "atronach", "crust", "rock", "noglow" }))
                return EffectKind::Unknown;
            if (any({ "spark", "ember" }))
                return spell ? EffectKind::Glow : EffectKind::Spark;
            if (any({ "lightning", "electric", "flare", "glow", "firelight", "fireball", "energy" }))
                return EffectKind::Glow;
            if (any({ "firealpha", "bluealpha", "flame", "lava", "vfx_fire", "werefire", "innerfire" }) || name == "fire"
                || name.starts_with("fire_"))
                return spell ? EffectKind::Glow : EffectKind::Flame;
            return EffectKind::Unknown;
        }

        // Remembered by image: names never change.
        EffectKind effectKind(const osg::Texture2D* texture)
        {
            const osg::Image* image = texture ? texture->getImage() : nullptr;
            if (!image || image->getFileName().empty())
                return EffectKind::Unknown;
            const auto found = mEffectKinds.find(image->getFileName());
            if (found != mEffectKinds.end())
                return found->second;
            return mEffectKinds.emplace(image->getFileName(), effectKind(image->getFileName())).first->second;
        }
        std::unordered_map<std::string, EffectKind> mEffectKinds;

        // What a shader draws in place of the picture of a spell, by the name
        // of that picture; Texture leaves it as it is.
        using MagicForm = Render::Draw::ParticleStyle;
        static MagicForm magicForm(std::string_view path)
        {
            std::string name(path.substr(path.find_last_of("/\\") + 1));
            name.resize(std::min(name.size(), name.find_last_of('.')));
            Misc::StringUtils::lowerCaseInPlace(name);
            const auto any = [&](std::initializer_list<std::string_view> words) {
                return std::ranges::any_of(
                    words, [&](std::string_view word) { return name.find(word) != std::string::npos; });
            };
            // Creatures and the like with clouds of light about them.
            if (any({ "tx_death_blight01", "tx_alpha_bolt", "tx_alpha_heart", "tx_alpha_firehrt" })
                || name == "tx_flare")
                return MagicForm::Mote;
            if (any({ "tx_dremora_bluecloud", "tx_dagoth_cloud", "tx_death_blight", "tx_bonewalker_greenglow",
                    "tx_greenglow", "tx_fireglow", "tx_frostalpha" }))
                return MagicForm::Vapour;
            if (any({ "tx_stormalpha" }))
                return MagicForm::Arc;
            if (!name.starts_with("vfx_"))
                return MagicForm::Texture;
            if (any({ "crystal", "letter", "drain", "pattern", "smokey", "blood" }))
                return MagicForm::Texture;
            if (any({ "lightningrod" }))
                return MagicForm::Bolt;
            if (any({ "lightning_shield" }))
                return MagicForm::WildFlow;
            if (any({ "lightning", "electric", "liteglow" }))
                return MagicForm::Arc;
            if (any({ "frostflare" }))
                return MagicForm::Frost;
            if (any({ "firealpha01", "frost_shield", "greenalpha", "levitate", "purplehaze", "conjure", "restbolt",
                    "frostblast", "blulite", "myst_glow" }))
                return MagicForm::Flow;
            if (any({ "fireball", "firecloud", "redglow", "firealpha" }))
                return MagicForm::Blast;
            if (any({ "poison", "alt_glow", "ill_glow", "map02", "particle064", "smokegreen", "steam", "blight",
                    "corprus" })
                && !any({ "alt_glow02" }))
                return MagicForm::Vapour;
            if (any({ "flare", "star", "hilite", "firelight", "glow", "summon", "greenball", "map39" }))
                return MagicForm::Mote;
            return name == "vfx_shield" ? MagicForm::Vapour : MagicForm::Texture;
        }

        MagicForm magicForm(const osg::Texture2D* texture)
        {
            const osg::Image* image = texture ? texture->getImage() : nullptr;
            if (!image || image->getFileName().empty())
                return MagicForm::Texture;
            const auto found = mMagicForms.find(image->getFileName());
            if (found != mMagicForms.end())
                return found->second;
            return mMagicForms.emplace(image->getFileName(), magicForm(image->getFileName())).first->second;
        }
        std::unordered_map<std::string, MagicForm> mMagicForms;

        // One picture on one flat square, from edge to edge.
        static bool showsOnePicture(const osg::Geometry& geometry, unsigned unit)
        {
            const auto* uv = dynamic_cast<const osg::Vec2Array*>(geometry.getTexCoordArray(unit));
            if (!uv || uv->empty() || uv->size() > 6)
                return false;
            osg::Vec2f low((*uv)[0]), high((*uv)[0]);
            for (const auto& at : *uv)
                for (unsigned i = 0; i < 2; ++i)
                {
                    low[i] = std::min(low[i], at[i]);
                    high[i] = std::max(high[i], at[i]);
                }
            return std::abs(low.x()) < 0.03f && std::abs(low.y()) < 0.03f && std::abs(high.x() - 1) < 0.03f
                && std::abs(high.y() - 1) < 0.03f;
        }

        // Draws a spell's picture as light in motion instead.
        // fume: a stream of vapour (RenderAssets::importFume), whose picture is blended by its alpha.
        void magicDraw(
            Render::Draw& draw, MagicForm form, const osg::Geometry* geometry, unsigned unit, bool fume = false)
        {
            if (form == MagicForm::Texture || (draw.mBlend != Render::BlendMode::Additive && !fume))
                return;
            const bool flows = form == MagicForm::Flow || form == MagicForm::WildFlow;
            float own = 0;
            if (geometry)
            {
                if (!flows && form != MagicForm::Bolt && !showsOnePicture(*geometry, unit))
                {
                    if (form == MagicForm::Mote)
                        return;
                    form = form == MagicForm::Arc ? MagicForm::WildFlow : MagicForm::Flow;
                }
                own = 0.01f + 0.98f * static_cast<float>((reinterpret_cast<std::uintptr_t>(geometry) >> 5) % 1021) / 1021;
                // They shine by themselves.
                if (draw.mLighting)
                    for (unsigned i = 0; i < 3; ++i)
                        draw.mDiffuse[i] = std::clamp(
                            draw.mEmission[i] * draw.mEmissiveMult + std::max(draw.mDiffuse[i], draw.mAmbient[i]), 0.f, 1.f);
                draw.mLighting = false;
                draw.mLights.reset();
                draw.mShadows.reset();
            }
            else if (flows)
                form = MagicForm::Vapour;
            if (form != MagicForm::Flow && form != MagicForm::WildFlow)
            {
                draw.mUVTransform = { 1, 0, 0, 0, 1, 0 };
                draw.mBlend = Render::BlendMode::PremultipliedAlpha;
            }
            draw.mParticleStyle = form;
            draw.mMaskTexture = mAirNoise;
            draw.mEmission = { static_cast<float>(std::fmod(mFrame.mSimulationTime, 3600.0)), own, 0, 1 };
            if (!geometry)
                draw.mSoftParticles = true;
        }

        template <class StateSet>
        static MaterialTextures resolveMaterialTextures(const StateSet& resolved)
        {
            MaterialTextures result;
            if (const auto* uniform = RenderAssets::nativeUniform(resolved, NativeUniform::WaterSurface))
                uniform->get(result.mWater);
            // The plain water ([Water] shader = false, the map) says it is water
            // too, but has only the animated picture to show: any other surface.
            result.mWater = result.mWater && RenderAssets::textureUnit(resolved, "normalMap");
            result.mDiffuse = RenderAssets::textureUnit(resolved, result.mWater ? "normalMap" : "diffuseMap");
            result.mMask = RenderAssets::textureUnit(resolved, result.mWater ? "reflectionMap" : "blendMap");
            if (!result.mWater)
            {
                result.mLegacy[0] = RenderAssets::textureUnit(resolved, "darkMap");
                result.mLegacy[1] = RenderAssets::textureUnit(resolved, "detailMap");
                result.mLegacy[2] = RenderAssets::textureUnit(resolved, "decalMap");
                result.mLegacy[3] = RenderAssets::textureUnit(resolved, "emissiveMap");
            }
            return result;
        }

        template <class StateSet>
        void planMaterialImages(const StateSet& resolved, bool sky, const MaterialTextures* prepared = nullptr,
            bool allowPreview = false)
        {
            const auto textures = prepared ? *prepared : resolveMaterialTextures(resolved);
            const auto plan = [&](std::optional<unsigned> unit, bool preview = false) {
                if (unit)
                    planTexture(dynamic_cast<const osg::Texture2D*>(
                        resolved.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE)), preview);
            };
            plan(textures.mDiffuse, allowPreview && !sky && !textures.mWater);
            plan(textures.mMask);
            if (!textures.mWater)
                for (const auto& unit : textures.mLegacy)
                    plan(unit);
            int pass = 0;
            if (sky)
                if (const auto* uniform = RenderAssets::nativeUniform(resolved, NativeUniform::Pass))
                    uniform->get(pass);
            if (pass == 3)
                plan(RenderAssets::textureUnit(resolved, "maskMap"));
        }

        ImagePreparation* preparedImage(const osg::Image& source)
        {
            const auto* index = mImagePlanIndices.find(&source);
            if (!index || *index >= mImagePlans.size())
                return nullptr;
            auto& image = mImagePlans[*index];
            return image.mSource.get() == &source && image.mRevision == source.getModifiedCount() ? &image : nullptr;
        }

        void consumedImage(const osg::Image& source, bool mipmaps)
        {
            if (auto* image = preparedImage(source))
            {
                image->mNeededVariants &= mipmaps ? 0u : ~1u;
                if (!image->mNeededVariants)
                    image->mConverted.reset();
            }
        }

        Render::TextureData convertedData(const Render::ImageAsset& image, bool mipmaps)
        {
            mLevels.clear();
            for (const auto& level : image.mLevels)
            {
                mLevels.push_back({ level.mWidth, level.mHeight, level.mBytes });
                if (!mipmaps)
                    break;
            }
            return { image.mFormat, image.mSrgb, image.mGenerateMipmaps && mipmaps, mLevels };
        }

        void touchTexture(GpuTexture& texture)
        {
            texture.mSeen = mSerial;
            auto& storage = texture.mStorage ? *texture.mStorage : texture;
            storage.mSeen = mSerial;
            storage.mResidency.touch();
        }

        void stageTextureUpgrades()
        {
            osg::ref_ptr<const osg::Image> source;
            if (mUpgrade.mStorage && (!mUpgrade.mImage.lock(source) || mUpgrade.mSeen + 8 < mSerial
                    || source->getModifiedCount() != mUpgrade.mStorage->mRevision
                    || imageStorage(*source, mUpgrade.mSampling)))
                mUpgrade = {};
            if (!mUpgrade.mStorage && mUpgradeRequests.empty())
                return;

            const auto* image = mUpgrade.mStorage ? source.get() : mUpgradeRequests.front().first.get();
            const auto sampling = mUpgrade.mStorage ? mUpgrade.mSampling : mUpgradeRequests.front().second;
            try
            {
                const auto data = RenderAssets::OsgImporter::borrowTexture(*image, mLevels, true);
                if (!data || !backend().supportsTexture(*data, sampling))
                    throw std::invalid_argument("Vulkan texture upgrade lost its source mip chain");
                if (!mUpgrade.mStorage)
                {
                    auto storage = std::make_shared<GpuTexture>(backend(), &mTextureResidency);
                    storage->mImage = image;
                    storage->mRevision = image->getModifiedCount();
                    storage->mFormat = data->mFormat;
                    storage->mSrgb = data->mSrgb;
                    storage->mHandle = backend().createDeferredTexture(*data, sampling);
                    if (!storage->mHandle)
                        return;
                    std::size_t bytes = 0;
                    for (const auto& level : data->mLevels)
                        bytes += level.mBytes.size();
                    storage->mResidency.set(bytes);
                    mUpgrade = { image, sampling, std::move(storage), mSerial };
                }
                if (mTextureUpgrades.find(image))
                    mUpgrade.mSeen = mSerial;
                auto budget = TextureUploadBytesPerFrame;
                const bool complete = backend().stageTexture(mUpgrade.mStorage->mHandle, *data, budget);
                mPrepare.mTextureStagedBytes += TextureUploadBytesPerFrame - budget;
                if (!complete)
                    return;
                const auto key = std::tuple{ reinterpret_cast<std::uintptr_t>(image), sampling };
                replaceTexture(key, mUpgrade.mStorage);
                mImageVariants.store(*image, true, mUpgrade.mStorage);
                ++mImageChanges;
                mUpgrade = {};
            }
            catch (const std::exception& error)
            {
                if (mWarnings.insert(error.what()).second)
                    Log(Debug::Warning) << "Vulkan texture upgrade: " << error.what();
                mUpgrade = {};
                if (const auto preview = imageStorage(*image, sampling, true); preview && preview->mPreview)
                    preview->mUpgradeRetry = mSerial + 120;
            }
        }

        using TextureKey = std::tuple<std::uintptr_t, Render::SamplerState>;
        std::map<TextureKey, std::shared_ptr<GpuTexture>>::iterator replaceTexture(
            const TextureKey& key, std::shared_ptr<GpuTexture> replacement)
        {
            if (const auto found = mTextures.find(key); found != mTextures.end() && found->second)
                mReplacedTextures.emplace_back(found->second);
            return mTextures.insert_or_assign(key, std::move(replacement)).first;
        }

        Render::TextureHandle importTexture(
            const osg::Texture2D* source, bool gui, bool allowPreview, TextureBinding& binding)
        {
            if (!source)
                return {};
            const auto existing = mTargets.find(source);
            if (existing != mTargets.end() && existing->second.mSource.get() == source)
                return target(*source);
            const auto* sourceImage = source->getImage();
            if (!sourceImage || !sourceImage->data())
                return source->getTextureWidth() > 0 && source->getTextureHeight() > 0 ? target(*source)
                    : gui                                                              ? mTransparent
                                                                                       : Render::TextureHandle{};
            const auto sampling = RenderAssets::OsgImporter::importSampler(*source);
            allowPreview = allowPreview && sampling.mUseMipmaps;
            const auto key = std::tuple{ reinterpret_cast<std::uintptr_t>(sourceImage), sampling };
            auto found = mTextures.find(key);
            const bool preview = found != mTextures.end() && found->second && found->second->mPreview;
            auto full = preview ? imageStorage(*sourceImage, sampling) : nullptr;
            if (found == mTextures.end() || !found->second || found->second->mImage.get() != sourceImage
                || !found->second->mHandle || found->second->mRevision != sourceImage->getModifiedCount()
                || (preview && (!allowPreview || full)))
            {
                PrepareTimer timer{ mPrepare.mTextures };
                // Publish only a complete upload. A conversion/device failure
                // must not leave a null cache entry for retirement to dereference.
                std::shared_ptr<GpuTexture> replacement;
                if (auto existingStorage = full ? std::move(full) : imageStorage(*sourceImage, sampling, allowPreview))
                {
                    auto view = std::make_shared<GpuTexture>(backend());
                    view->mImage = sourceImage;
                    view->mRevision = sourceImage->getModifiedCount();
                    view->mStorage = std::move(existingStorage);
                    view->mFormat = view->mStorage->mFormat;
                    view->mSrgb = view->mStorage->mSrgb;
                    view->mPreview = view->mStorage->mPreview;
                    {
                        PrepareTimer creation{ mPrepare.mTextureCreate };
                        view->mHandle = backend().createTextureSamplerView(view->mStorage->mHandle, sampling);
                    }
                    consumedImage(*sourceImage, sampling.mUseMipmaps);
                    replacement = std::move(view);
                }
                else
                {
                    auto data = RenderAssets::OsgImporter::borrowTexture(*sourceImage, mLevels, sampling.mUseMipmaps);
                    std::shared_ptr<const Render::ImageAsset> converted;
                    if (!data || !backend().supportsTexture(*data, sampling))
                    {
                        if (auto* prepared = preparedImage(*sourceImage))
                        {
                            if (prepared->mError)
                                std::rethrow_exception(prepared->mError);
                            converted = prepared->mConverted;
                        }
                        if (!converted)
                        {
                            PrepareTimer conversion{ mPrepare.mTextureCpu };
                            converted = mImporter.importImage(*sourceImage, true);
                            ++mPrepare.mImageConversions;
                        }
                        data = convertedData(*converted, sampling.mUseMipmaps);
                        if (!backend().supportsTexture(*data, sampling))
                        {
                            PrepareTimer conversion{ mPrepare.mTextureCpu };
                            converted = converted->mDecode ? converted->mDecode() : converted->mUncompressed;
                            if (!converted)
                                throw std::invalid_argument("Live texture has no supported device format");
                            data = convertedData(*converted, sampling.mUseMipmaps);
                        }
                    }
                    // Keep uploaded image generations immutable. Animated images
                    // replace their storage; already recorded views retain the old
                    // generation until their GPU frames finish.
                    auto storage = std::make_shared<GpuTexture>(backend(), &mTextureResidency);
                    storage->mImage = sourceImage;
                    storage->mRevision = sourceImage->getModifiedCount();
                    storage->mFormat = data->mFormat;
                    storage->mSrgb = data->mSrgb;
                    if (allowPreview && !converted && sourceImage->getDataVariance() != osg::Object::DYNAMIC
                        && !sourceImage->getFileName().empty() && data->mLevels.size() > 1
                        && data->mLevels.front().mBytes.size()
                            > (mSmallTextures ? TexturePreviewBytes : TextureUploadBytesPerFrame))
                    {
                        // A first appearance uses a complete authored mip tail.
                        // The full image is staged across later frames.
                        do
                            data->mLevels = data->mLevels.subspan(1);
                        while (data->mLevels.size() > 1 && data->mLevels.front().mBytes.size() > TexturePreviewBytes);
                        storage->mPreview = true;
                    }
                    double createMs = 0;
                    {
                        PrepareTimer creation{ mPrepare.mTextureCreate };
                        storage->mHandle = backend().createTexture(*data, sampling);
                        createMs
                            = std::chrono::duration<double, std::milli>(PrepareTimer::Clock::now() - creation.mStart)
                                  .count();
                    }
                    consumedImage(*sourceImage, sampling.mUseMipmaps);
                    std::uint64_t bytes = 0;
                    for (const auto& level : data->mLevels)
                        bytes += level.mBytes.size();
                    mPrepare.mTextureStagedBytes += bytes;
                    if (createMs > mPrepare.mSlowestTextureMs)
                    {
                        mPrepare.mSlowestTextureMs = createMs;
                        mPrepare.mSlowestTextureBytes = bytes;
                        mPrepare.mSlowestTextureWidth = data->mLevels.front().mWidth;
                        mPrepare.mSlowestTextureHeight = data->mLevels.front().mHeight;
                    }
                    if (data->mGenerateMipmaps && data->mLevels.size() == 1)
                    {
                        auto width = mLevels.front().mWidth, height = mLevels.front().mHeight;
                        while (width > 1 || height > 1)
                        {
                            width = std::max(1u, width / 2);
                            height = std::max(1u, height / 2);
                            bytes += Render::textureLevelSize(data->mFormat, width, height);
                        }
                    }
                    storage->mResidency.set(bytes);
                    mImageVariants.store(*sourceImage, sampling.mUseMipmaps, storage);
                    replacement = std::move(storage);
                    ++mImageChanges;
                }
                found = replaceTexture(key, std::move(replacement));
            }
            auto& cached = *found->second;
            touchTexture(cached);
            binding.mResident.store(*sourceImage, sampling, found->second);
            return cached.mHandle;
        }

        void resident(GpuMesh& mesh)
        {
            mesh.mStorage->mSeen = mSerial;
            mesh.mStorage->mResidency.touch();
            mesh.mCheckedFrame = mSerial;
            mesh.mCheckedHandle = mesh.mHandle;
        }

        GpuMesh& planMesh(const osg::Geometry& geometry, unsigned uvUnit)
        {
            auto& slot = mMeshes[{ &geometry, uvUnit }];
            if (!slot || slot->mSource.get() != &geometry)
            {
                slot = std::make_unique<GpuMesh>(backend(), mMeshResidency);
                slot->mSource = &geometry;
            }
            auto& mesh = *slot;
            mesh.mSeen = mSerial;
            if (mesh.mCheckedFrame == mSerial || mesh.mPreparedFrame == mSerial)
                return mesh;
            mesh.mPreparedFrame = mSerial;
            mesh.mPreparedRevision = geometryRevision(geometry, uvUnit);
            if (mesh.mRejectedRevision == mesh.mPreparedRevision)
            {
                mesh.mCheckedFrame = mSerial;
                mesh.mCheckedHandle = {};
                return mesh;
            }
            if (mesh.mHandle && mesh.mRevision == mesh.mPreparedRevision)
            {
                resident(mesh);
                return mesh;
            }
            mesh.mPreparedTopology = topologyRevision(geometry);
            mesh.mPreparedUV = uvUnit;
            mesh.mPreparedSource = &geometry;
            mesh.mPreparationError = nullptr;
            mesh.mWorkDone = false;
            mesh.mPreparedOwner = nullptr;
            mesh.mCanonical = nullptr;
            Render::reserveFor(mMeshPlans, mMeshPlans.size() + 1);
            mMeshPlans.push_back(&mesh);
            if (mesh.mHandle)
                mesh.mWork = !mesh.mStream || mesh.mTopologyRevision != mesh.mPreparedTopology ? MeshWork::BuildStream
                                                                                               : MeshWork::UpdateStream;
            else if (const auto* vbo = geometry.getVertexArray()->getVertexBufferObject();
                vbo && (vbo->getUsage() == GL_DYNAMIC_DRAW_ARB || vbo->getUsage() == GL_STREAM_DRAW_ARB))
                mesh.mWork = MeshWork::BuildStream;
            else
            {
                if (mOnFrameThread && !mesh.mClassified && RenderAssets::staticMeshNeedsScene(geometry))
                {
                    if (const auto* cached = classifiedGeometry(&geometry))
                    {
                        mesh.mTraits = cached->mTraits;
                        mesh.mClassified = true;
                    }
                    else
                    {
                        // The classification walks the scene graph above the
                        // drawable, which the simulation may be changing. The
                        // owner normally classifies every culled geometry
                        // before handing the frame over; leave an unseen one
                        // pending rather than make the frame thread wait.
                        mesh.mWork = MeshWork::Deferred;
                        queueClassification(mesh);
                        return mesh;
                    }
                }
                if (!planStaticMesh(mesh, geometry, uvUnit))
                    return mesh;
            }
            queueMeshWork(mesh, geometry, uvUnit);
            return mesh;
        }

        // A mesh without GPU storage and without streamed vertices: share an
        // identical mesh, or plan its conversion. False: nothing to convert.
        bool planStaticMesh(GpuMesh& mesh, const osg::Geometry& geometry, unsigned uvUnit)
        {
            if (!mesh.mClassified)
            {
                mesh.mTraits = RenderAssets::classifyStaticMesh(geometry);
                mesh.mClassified = true;
            }
            auto traits = mesh.mTraits;
            traits.mOptimize = traits.mOptimizable && traits.mAsset && Settings::shaders().mVulkanMeshOptimization;
            auto key = RenderAssets::meshKey(geometry, uvUnit);
            key.mWords.push_back(traits.bits());
            auto& shared = mSharedMeshes[key.mWords];
            if (shared.mKey.current() && shared.mStorage)
            {
                mesh.mStorage = shared.mStorage;
                mesh.mHandle = mesh.mStorage->mHandle;
                mesh.mVertices = mesh.mStorage->mVertices;
                mesh.mIndices = mesh.mStorage->mIndices;
                mesh.mRevision = mesh.mPreparedRevision;
                mesh.mTopologyRevision = mesh.mPreparedTopology;
                mesh.mWork = MeshWork::None;
                resident(mesh);
                return false;
            }
            if (shared.mPendingFrame == mSerial && shared.mKey.current())
            {
                mesh.mWork = MeshWork::Alias;
                mesh.mPreparedOwner = shared.mPendingOwner;
                return false;
            }
            shared.mKey = std::move(key);
            shared.mStorage.reset();
            shared.mPendingFrame = mSerial;
            shared.mPendingOwner = &mesh;
            mesh.mCanonical = &shared;
            mesh.mTraits = traits;
            mesh.mBuilder = &mMeshBuilder;
            mesh.mWork = MeshWork::Static;
            return true;
        }

        void queueMeshWork(GpuMesh& mesh, const osg::Geometry& geometry, unsigned uvUnit)
        {
            if (mesh.mWork == MeshWork::UpdateStream)
                ++mPrepare.mMeshUpdates;
            else
            {
                ++mPrepare.mMeshBuilds;
                pumpWhilePreparing(); // A fresh cell can build thousands.
            }
            mesh.mWorkSize = mesh.mWork == MeshWork::UpdateStream ? mesh.mStream->mVertices.size()
                                                                  : geometry.getVertexArray()->getNumElements();
            if (RenderAssets::OsgImporter::canImportInParallel(geometry, uvUnit))
            {
                Render::reserveFor(mMeshJobs, mMeshJobs.size() + 1);
                mMeshJobs.push_back(&mesh);
            }
        }

        // ---- Scene-graph classification from the frame thread --------------
        // Two facts about a drawable come from the scene graph above it, not
        // from the frame's cull result: whether it is a static (terrain
        // blending) and its place in its model file (mesh cache traits). Only
        // the simulation thread may walk that graph.
        //
        // The owner classifies every culled geometry before handing a frame to
        // the frame thread, so a newly seen drawable is drawn in its first
        // frame instead of disappearing for one frame while it waits for
        // classification. Anything not reached there (for example a composite
        // whose drawable was just generated) still falls back to a request
        // serviced after the join.
        const ClassifiedGeometry* classifiedGeometry(const osg::Geometry* geometry) const
        {
            if (!geometry)
                return nullptr;
            const auto found = mClassifiedGeometries.find(geometry);
            if (found == mClassifiedGeometries.end() || found->second.mSource.get() != geometry)
                return nullptr;
            return &found->second;
        }

        void rememberClassifiedGeometry(const osg::Geometry& geometry, const RenderAssets::StaticMeshTraits& traits,
            bool staticSurface)
        {
            auto& entry = mClassifiedGeometries[&geometry];
            entry.mSource = &geometry;
            entry.mTraits = traits;
            entry.mStaticSurface = staticSurface;
        }

        void preclassifyGeometry(const osg::Drawable& drawable)
        {
            const auto* geometry = drawable.asGeometry();
            if (!geometry)
                if (const auto* block = exactCast<RestingBlock>(&drawable); block && !block->mKnown)
                {
                    block->mKnown = true;
                    for (const auto& member : block->members())
                        preclassifyGeometry(*member.mGeometry);
                }
            if (!geometry || !RenderAssets::staticMeshNeedsScene(*geometry))
                return;
            if (classifiedGeometry(geometry))
                return;
            rememberClassifiedGeometry(
                *geometry, RenderAssets::classifyStaticMesh(*geometry), computeStaticSurface(drawable));
        }

        void preclassifyBin(const osgUtil::RenderBin& bin)
        {
            const auto add = [&](const osgUtil::RenderLeaf& leaf) {
                if (const auto* drawable = leaf._drawable.get())
                    preclassifyGeometry(*drawable);
            };
            for (const auto* entry : bin.getRenderLeafList())
                if (entry)
                    add(*entry);
            for (const auto& graph : bin.getStateGraphList())
                if (graph)
                    for (const auto& entry : graph->_leaves)
                        if (entry)
                            add(*entry);
            for (const auto& [order, child] : bin.getRenderBinList())
                if (child)
                    preclassifyBin(*child);
        }

        // Owner thread, in the exclusive section before the frame thread is
        // handed this frame's cull result.
        void preclassifyFrameGeometries()
        {
            if (mSerial % 600 == 0)
            {
                for (auto it = mClassifiedGeometries.begin(); it != mClassifiedGeometries.end();)
                {
                    if (it->second.mSource.get() == nullptr)
                        it = mClassifiedGeometries.erase(it);
                    else
                        ++it;
                }
            }
            for (std::size_t i = 0; i < mViewCount; ++i)
                if (mViews[i].mStage)
                    preclassifyBin(*const_cast<osgUtil::RenderStage*>(mViews[i].mStage));
            for (unsigned i = 0; i < mPointShadowCount; ++i)
                if (mPointSlots[i].mCulled && mPointSlots[i].mStage)
                    preclassifyBin(*mPointSlots[i].mStage);
        }

        void queueClassification(GpuMesh& mesh)
        {
            if (mesh.mClassifyQueued)
                return;
            mesh.mClassifyQueued = true;
            mClassifyRequests.push_back(&mesh);
        }

        // Owner thread, after joining the frame (the frame thread is idle).
        void classifyOnOwner()
        {
            for (GpuMesh* mesh : mClassifyRequests)
            {
                osg::ref_ptr<const osg::Object> source;
                if (!mesh->mSource.lock(source))
                    continue;
                const auto* drawable = dynamic_cast<const osg::Drawable*>(source.get());
                if (!drawable)
                    continue;
                if (mesh->mStaticSurface < 0)
                    mesh->mStaticSurface = computeStaticSurface(*drawable) ? 1 : 0;
                if (const auto* geometry = dynamic_cast<const osg::Geometry*>(drawable);
                    geometry && RenderAssets::staticMeshNeedsScene(*geometry))
                {
                    if (!mesh->mClassified)
                    {
                        mesh->mTraits = RenderAssets::classifyStaticMesh(*geometry);
                        mesh->mClassified = true;
                    }
                    rememberClassifiedGeometry(*geometry, mesh->mTraits, mesh->mStaticSurface != 0);
                }
            }
            for (GpuMesh* mesh : mClassifyRequests)
                mesh->mClassifyQueued = false;
            mClassifyRequests.clear();
        }

        static void prepareMesh(GpuMesh& mesh) noexcept
        {
            try
            {
                switch (mesh.mWork)
                {
                    case MeshWork::Static:
                        mesh.mPreparedBuffers
                            = mesh.mBuilder->build(*mesh.mPreparedSource, mesh.mPreparedUV, mesh.mTraits);
                        break;
                    case MeshWork::BuildStream:
                        mesh.mStream = std::make_unique<RenderAssets::MeshStream>(
                            RenderAssets::OsgImporter::importMeshStream(*mesh.mPreparedSource, mesh.mPreparedUV));
                        break;
                    case MeshWork::UpdateStream:
                        RenderAssets::OsgImporter::updateMeshStream(*mesh.mPreparedSource, *mesh.mStream);
                        break;
                    default:
                        break;
                }
            }
            catch (...)
            {
                mesh.mPreparationError = std::current_exception();
            }
            mesh.mWorkDone = true;
        }

        Render::MeshHandle finishMesh(GpuMesh& mesh)
        {
            if (mesh.mCheckedFrame == mSerial)
                return mesh.mCheckedHandle;
            mesh.mCheckedFrame = mSerial;
            mesh.mCheckedHandle = {};
            try
            {
                if (mesh.mWork == MeshWork::Deferred)
                    return {}; // The owner classifies it after this frame.
                if (mesh.mWork == MeshWork::Alias)
                {
                    if (!finishMesh(*mesh.mPreparedOwner))
                    {
                        mesh.mRejectedRevision = mesh.mPreparedRevision;
                        return {};
                    }
                    mesh.mStorage = mesh.mPreparedOwner->mStorage;
                    mesh.mHandle = mesh.mStorage->mHandle;
                    mesh.mVertices = mesh.mStorage->mVertices;
                    mesh.mIndices = mesh.mStorage->mIndices;
                }
                else
                {
                    if (!mesh.mWorkDone)
                        prepareMesh(mesh); // Late composite/other uncaptured geometry.
                    if (mesh.mPreparationError)
                        std::rethrow_exception(mesh.mPreparationError);
                    if (mesh.mWork == MeshWork::Static)
                    {
                        mesh.upload(mesh.mPreparedBuffers.mVertices, mesh.mPreparedBuffers.mIndices);
                        mesh.mStorage->mCanonical = true;
                        if (mesh.mCanonical && mesh.mCanonical->mPendingOwner == &mesh)
                            mesh.mCanonical->mStorage = mesh.mStorage;
                        mesh.mPreparedBuffers = {};
                    }
                    else
                        mesh.upload(mesh.mStream->mVertices, mesh.mStream->mIndices,
                            mesh.mHandle && mesh.mPreparedTopology == mesh.mTopologyRevision);
                    ++mMeshChanges;
                }
                mesh.mRevision = mesh.mPreparedRevision;
                mesh.mTopologyRevision = mesh.mPreparedTopology;
            }
            catch (const std::invalid_argument& error)
            {
                mesh.mStream.reset();
                mesh.mRejectedRevision = mesh.mPreparedRevision;
                if (mWarnings.insert(error.what()).second)
                    Log(Debug::Warning) << "Vulkan geometry: " << error.what();
                return {};
            }
            resident(mesh);
            return mesh.mCheckedHandle;
        }

        Render::MeshHandle mesh(GpuMesh& prepared)
        {
            if (prepared.mCheckedFrame == mSerial)
                return prepared.mCheckedHandle;
            PrepareTimer timer{ mPrepare.mMeshes };
            return finishMesh(prepared);
        }

        Render::MeshHandle mesh(const osg::Geometry& geometry, unsigned uvUnit)
        {
            return mesh(planMesh(geometry, uvUnit));
        }

        // Placements of a hardware-instanced geometry, uploaded once.
        // Of the vertices themselves: the bound of the geometry holds all placements.
        static Render::InstanceBounds instanceBounds(const osg::Geometry& geometry)
        {
            const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
            if (!vertices || vertices->empty())
                return {};
            osg::BoundingBox box;
            for (const auto& vertex : *vertices)
                box.expandBy(vertex);
            const osg::Vec3f center = box.center();
            float radius2 = 0;
            for (const auto& vertex : *vertices)
                radius2 = std::max(radius2, (vertex - center).length2());
            return { { center.x(), center.y(), center.z() }, std::sqrt(radius2) * 1.001f + 0.01f, box.zMax() };
        }

        Render::InstanceHandle instances(GpuMesh& mesh, const osg::Geometry& geometry)
        {
            std::size_t revision = geometry.getNumPrimitiveSets() && geometry.getPrimitiveSet(0)
                ? static_cast<std::size_t>(geometry.getPrimitiveSet(0)->getNumInstances())
                : 0;
            for (const unsigned index : { 6u, 7u })
            {
                const auto* array = geometry.getVertexAttribArray(index);
                revision = revision * 31 + (reinterpret_cast<std::uintptr_t>(array) >> 4);
                revision = revision * 31 + (array ? array->getModifiedCount() : 0);
            }
            auto& set = mesh.mInstances;
            if (!set || set->mRevision != revision)
            {
                set = std::make_unique<GpuInstances>(backend(), mMeshResidency);
                set->mRevision = revision;
                try
                {
                    const auto placements = RenderAssets::OsgImporter::importInstances(geometry);
                    set->mHandle = backend().createInstances(placements, instanceBounds(geometry));
                    set->mResidency.set(placements.size() * sizeof(Render::MeshInstance));
                    ++mMeshChanges;
                }
                catch (const std::invalid_argument& error)
                {
                    if (mWarnings.insert(error.what()).second)
                        Log(Debug::Warning) << "Vulkan geometry: " << error.what();
                }
            }
            if (set->mHandle)
                set->mResidency.touch();
            return set->mHandle;
        }

        // See OPENMW_VULKAN_AUTO_SCREENSHOT. Called once per presented frame.
        void autoScreenshot()
        {
            if (mAutoScreenshotNext >= mAutoScreenshotTimes.size())
                return;
            if (!mAutoScreenshotPending)
            {
                const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - mAutoScreenshotStart;
                if (elapsed.count() >= mAutoScreenshotTimes[mAutoScreenshotNext])
                {
                    backend().requestCapture(true);
                    mAutoScreenshotPending = true;
                }
                return;
            }
            const auto pixels = backend().takeCapture();
            if (!pixels.mWidth)
                return;
            mAutoScreenshotPending = false;
            const std::string path = mAutoScreenshotPrefix + std::to_string(mAutoScreenshotNext++) + ".ppm";
            std::ofstream file(path, std::ios::binary);
            file << "P6\n" << pixels.mWidth << ' ' << pixels.mHeight << "\n255\n";
            std::vector<char> row(std::size_t{ pixels.mWidth } * 3);
            for (std::uint32_t y = 0; y < pixels.mHeight; ++y)
            {
                const auto* source = pixels.mRgba.data() + std::size_t{ y } * pixels.mWidth * 4;
                for (std::uint32_t x = 0; x < pixels.mWidth; ++x)
                    std::memcpy(row.data() + std::size_t{ x } * 3, source + std::size_t{ x } * 4, 3);
                file.write(row.data(), static_cast<std::streamsize>(row.size()));
            }
            Log(file ? Debug::Info : Debug::Warning) << "Vulkan auto screenshot: " << path;
        }

        // Inverse view matrix of the view being assembled, shared by its
        // groundcover draws. Null when the view has no view matrix.
        const osg::Matrixd* groundcoverWorldFromView()
        {
            if (mWorldFromViewStage != mCurrentStage || mWorldFromViewFrame != mSerial)
            {
                mWorldFromViewStage = mCurrentStage;
                mWorldFromViewFrame = mSerial;
                // (RenderStage's accessor is not const-qualified.)
                const auto* view = mCurrentStage
                    ? const_cast<osgUtil::RenderStage*>(mCurrentStage)->getInitialViewMatrix()
                    : nullptr;
                mWorldFromViewValid = view && mWorldFromView.invert(*view);
            }
            return mWorldFromViewValid ? &mWorldFromView : nullptr;
        }

        // Wind, trampling and fade distances of this frame's groundcover.
        const std::shared_ptr<const Render::GroundcoverState>& groundcoverState(
            const RenderAssets::OsgStateView& state)
        {
            if (mGroundcoverFrame != mSerial || !mGroundcoverState)
            {
                auto value = std::make_shared<Render::GroundcoverState>();
                // SharedUniformStateUpdater's uniforms, as the OpenGL groundcover shader reads them.
                if (const auto* uniform = state.getUniform("windSpeed"))
                    uniform->get(value->mWindSpeed);
                osg::Vec3f player;
                if (const auto* uniform = state.getUniform("playerPos"); uniform && uniform->get(player))
                    value->mPlayerPosition = { player.x(), player.y(), player.z() };
                // Every harmonic has a whole angular frequency: wrapping keeps
                // the animation exact and precise over long sessions.
                value->mTime
                    = static_cast<float>(std::fmod(mFrame.mSimulationTime, 2.0 * osg::PI));
                // RenderingManager's groundcoverFadeStart/End shader defines.
                const float distance = Settings::groundcover().mRenderingDistance;
                value->mFadeStart = distance * 0.9f;
                value->mFadeEnd = distance;
                value->mStompMode = static_cast<std::uint8_t>(Settings::groundcover().mStompMode.get());
                value->mStompIntensity = static_cast<std::uint8_t>(Settings::groundcover().mStompIntensity.get());
                value->mCullInstances = mFeatures.mGrassCull != 0 && Settings::groundcover().mVulkanGpuCulling;
                value->mNaturalLight = mPbrActive && Settings::groundcover().mVulkanNaturalLighting;
                mGroundcoverState = std::move(value);
                mGroundcoverFrame = mSerial;
            }
            return mGroundcoverState;
        }

        void clearAssetPlans()
        {
            for (auto* mesh : mMeshPlans)
            {
                mesh->mPreparedSource = nullptr;
                mesh->mPreparedBuffers = {};
                mesh->mPreparationError = nullptr;
                mesh->mPreparedOwner = nullptr;
                if (mesh->mCanonical && mesh->mCanonical->mPendingOwner == mesh)
                {
                    mesh->mCanonical->mPendingFrame = 0;
                    mesh->mCanonical->mPendingOwner = nullptr;
                }
                mesh->mCanonical = nullptr;
                mesh->mPreparedFrame = 0;
                mesh->mWork = MeshWork::None;
            }
            mMeshPlans.clear();
            mMeshJobs.clear();
            mImagePlans.clear();
            mImageJobs.clear();
            mPlannedImageBytes = 0;
            mImagePlanIndices.beginFrame();
            mPlannedTextures.beginFrame();
            mTextureUpgrades.beginFrame();
            mUpgradeRequests.clear();
            mPlannedComposites.clear();
        }

        // One MyGUI batch of the frame being culled. MyGUI double-buffers its
        // vertex arrays for a draw thread one frame behind, and the references
        // keep everything alive until the frame has been prepared.
        struct GuiBatch
        {
            osg::ref_ptr<const osg::Array> mVertices;
            std::size_t mCount = 0;
            osg::ref_ptr<osg::Texture2D> mTexture;
            osg::ref_ptr<osg::StateSet> mState;
        };

        // MyGUI renders during the cull traversal (owner thread). Only record
        // the batch: the frame before may still be in preparation.
        void drawGui(
            const osg::Array& source, std::size_t count, osg::Texture2D* sourceTexture, osg::StateSet* state) override
        {
            if (!count)
                return;
            if (count % 3 || count > source.getTotalDataSize() / sizeof(MyGUI::Vertex))
                throw std::invalid_argument("Invalid native GUI vertex range");
            // Images rewritten in place every frame (video): see mCullDynamic.
            if (sourceTexture && sourceTexture->getDataVariance() == osg::Object::DYNAMIC)
                mCullDynamic = true;
            mGuiCulled.push_back({ &source, count, sourceTexture, state });
        }

        void emitGui(const GuiBatch& batch)
        {
            const osg::Array& source = *batch.mVertices;
            const std::size_t count = batch.mCount;
            osg::Texture2D* const sourceTexture = batch.mTexture.get();
            osg::StateSet* const state = batch.mState.get();
            auto& slot = mGuiMeshes[&source];
            if (!slot || slot->mSource.get() != &source)
            {
                slot = std::make_unique<GpuMesh>(backend(), mMeshResidency);
                slot->mSource = &source;
            }
            slot->mSeen = mSerial;
            if (!slot->mHandle || slot->mRevision != source.getModifiedCount() || slot->mVertices != count)
            {
                mGuiVertices.resize(count);
                mGuiIndices.resize(count);
                if (!slot->mHandle || slot->mIndices != count)
                    std::iota(mGuiIndices.begin(), mGuiIndices.end(), 0u);
                for (std::size_t i = 0; i < count; ++i)
                {
                    MyGUI::Vertex vertex;
                    std::memcpy(&vertex, static_cast<const std::byte*>(source.getDataPointer()) + i * sizeof(vertex),
                        sizeof(vertex));
                    auto& target = mGuiVertices[i];
                    target.mPosition = { vertex.x, vertex.y, vertex.z };
                    target.mUV = { vertex.u, vertex.v };
                    std::memcpy(target.mColor.data(), &vertex.colour, 4);
                    target.mAlpha = -1;
                }
                slot->upload(mGuiVertices, mGuiIndices, true);
                slot->mRevision = source.getModifiedCount();
                ++mMeshChanges;
            }
            slot->mStorage->mResidency.touch();
            Render::Draw draw{};
            draw.mMesh = slot->mHandle;
            draw.mTexture = texture(sourceTexture, true);
            draw.mClipFromModel = Render::IdentityMatrix;
            draw.mBlend = Render::BlendMode::Alpha;
            draw.mDoubleSided = true;
            draw.mDepthTest = false;
            draw.mDepthWrite = false;
            if (state)
                applyState(draw, *state);
            mGuiDraws.push_back(draw);
        }

        template <class StateType>
        std::shared_ptr<const Render::LightSet> lights(const StateType& state)
        {
            const auto* values = RenderAssets::nativeUniform(state, NativeUniform::LightBuffer);
            const auto* countUniform = RenderAssets::nativeUniform(state, NativeUniform::PointLightCount);
            int count = 0;
            if (!values || !countUniform || !countUniform->get(count) || count <= 0)
                return {};
            count = std::min(count, static_cast<int>(values->getNumElements()));
            if (!mPbrEnabled)
                count = std::min(count, 40);
            auto& entry = mLightSets[values];
            if (entry.mSource.get() != values || entry.mRevision != values->getModifiedCount() || entry.mCount != count
                || !entry.mLights)
            {
                // Draws borrow these CPU light sets only through renderPasses;
                // the backend packs their bytes before returning. Reuse the
                // decoded buffer on the next frame instead of allocating a new
                // shared owner and vector for every changing light state.
                if (!entry.mLights || entry.mSource.get() != values)
                    entry.mLights = std::make_shared<Render::LightSet>();
                auto& points = entry.mLights->mPoints;
                points.clear();
                points.reserve(count);
                for (int i = 0; i < count; ++i)
                {
                    osg::Matrixf packed;
                    if (!values->getElement(i, packed))
                        continue;
                    if (!std::all_of(packed.ptr(), packed.ptr() + 16, [](float v) { return std::isfinite(v); }))
                        continue;
                    Render::PointLight light;
                    std::copy_n(packed.ptr(), 4, light.mPosition.begin());
                    std::copy_n(packed.ptr() + 4, 4, light.mAmbient.begin());
                    std::copy_n(packed.ptr() + 8, 4, light.mDiffuse.begin());
                    std::copy_n(packed.ptr() + 12, 4, light.mSpecular.begin());
                    light.mAttenuation = { packed.ptr()[3], packed.ptr()[7], packed.ptr()[11], packed.ptr()[15] };
                    points.push_back(light);
                }
                entry.mSource = values;
                entry.mRevision = values->getModifiedCount();
                entry.mCount = count;
            }
            entry.mSeen = mSerial;
            return entry.mLights;
        }

        std::shared_ptr<const Render::ShadowSet> shadows(const RenderAssets::OsgStateView& state)
        {
            if (!Settings::shadows().mEnableShadows)
                return {};
            const auto* source = state.getUniform(NativeUniform::ShadowSpaceMatrix0);
            if (!source)
                return {};
            float maximum = Settings::shadows().mMaximumShadowMapDistance;
            if (const auto* uniform = state.getUniform(NativeUniform::MaximumShadowMapDistance))
                uniform->get(maximum);
            if (maximum > 0 && maximum <= .0001f)
                return {}; // OpenMW's protected, explicitly unshadowed state.
            for (std::size_t i = 0; i < mShadowSetsUsed; ++i)
                if (mShadowSets[i].first == source)
                    return mShadowSets[i].second->mCount ? mShadowSets[i].second : nullptr;
            if (mShadowSetsUsed == mShadowSets.size())
                mShadowSets.emplace_back(nullptr, std::make_shared<Render::ShadowSet>());
            auto& [key, owner] = mShadowSets[mShadowSetsUsed++];
            key = source;
            auto& result = *owner;
            result = {};
            result.mMaximumDistance = maximum;
            result.mFadeStart = maximum * Settings::shadows().mShadowFadeStart;
            if (const auto* uniform = state.getUniform(NativeUniform::ShadowFadeStart))
                uniform->get(result.mFadeStart);
            result.mNormalOffset = Settings::shadows().mNormalOffsetDistance;
            // Cloud cover scatters sunlight: widen the penumbra and lower the
            // contrast smoothly with the current weather blend.
            result.mSoft = Settings::shadows().mSoftShadows || mWeatherShadowDiffusion > 0.05f;
            // PCSS by default; "hard" still softens under cloud or with the
            // classic soft-shadows switch, as before.
            const std::string& filtering = mShadowFiltering;
            result.mFilter = filtering == "pcss" ? 2u : filtering == "pcf" || result.mSoft ? 1u : 0u;
            if (mFeatures.mShadowFilter >= 0)
                result.mFilter = static_cast<std::uint32_t>(mFeatures.mShadowFilter);
            result.mPenumbra = 1 + 4 * mWeatherShadowDiffusion;
            result.mStrength = 1 - 0.65f * mWeatherShadowDiffusion;
            if (mFrameExterior)
            {
                // By day the sun's, at night those of the moons: broad light, soft edges.
                const auto& manager = SceneUtil::ShadowManager::instance();
                const float moonlit = manager.getNightShadows();
                result.mStrength *= std::max(manager.getSunShadowFade(), 0.75f * moonlit);
                result.mPenumbra += 10 * moonlit;
                if (moonlit > 0)
                    result.mFilter = std::max(result.mFilter, 1u);
            }
            static constexpr std::array<std::array<std::string_view, 3>, 8> bindings{ {
                { "shadowSpaceMatrix0", "shadowTexture0", "validRegionMatrix0" },
                { "shadowSpaceMatrix1", "shadowTexture1", "validRegionMatrix1" },
                { "shadowSpaceMatrix2", "shadowTexture2", "validRegionMatrix2" },
                { "shadowSpaceMatrix3", "shadowTexture3", "validRegionMatrix3" },
                { "shadowSpaceMatrix4", "shadowTexture4", "validRegionMatrix4" },
                { "shadowSpaceMatrix5", "shadowTexture5", "validRegionMatrix5" },
                { "shadowSpaceMatrix6", "shadowTexture6", "validRegionMatrix6" },
                { "shadowSpaceMatrix7", "shadowTexture7", "validRegionMatrix7" },
            } };
            for (unsigned i = 0; i < Render::ShadowSet::MaxMaps; ++i)
            {
                const auto* transform = state.getUniform(bindings[i][0]);
                const auto unit = RenderAssets::textureUnit(state, bindings[i][1]);
                if (!transform || !unit)
                    break;
                const auto* image = dynamic_cast<const osg::Texture2D*>(
                    state.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE));
                if (!image || image->getImage())
                    break; // Dummy maps disable shadows, they are not depth targets.
                osg::Matrixf matrix;
                if (!transform->get(matrix))
                    break;
                result.mTextures[i] = shadowDepth(*image);
                std::copy_n(matrix.ptr(), 16, result.mViewToShadow[i].begin());
                if (const auto* region = state.getUniform(bindings[i][2]); region && region->get(matrix))
                {
                    std::copy_n(matrix.ptr(), 16, result.mValidRegions[i].begin());
                    result.mRegionMask |= 1u << i;
                }
                ++result.mCount;
            }
            return result.mCount ? owner : nullptr;
        }

        template <class StateType>
        void applyState(Render::Draw& draw, const StateType& state)
        {
            if (const auto* strength = RenderAssets::nativeUniform(state, NativeUniform::DistortionStrength))
                strength->get(draw.mDistortionStrength);
            if (const auto* material
                = dynamic_cast<const SceneUtil::Material*>(state.getAttribute(osg::StateAttribute::MATERIAL)))
            {
                std::copy_n(material->getDiffuse().ptr(), 4, draw.mDiffuse.begin());
                std::copy_n(material->getAmbient().ptr(), 4, draw.mAmbient.begin());
                std::copy_n(material->getEmission().ptr(), 4, draw.mEmission.begin());
                std::copy_n(material->getSpecular().ptr(), 4, draw.mSpecular.begin());
                draw.mShininess = material->getShininess();
                draw.mVertexColorMode = static_cast<std::uint32_t>(material->getVertexColorMode());
                draw.mUseVertexColor = draw.mVertexColorMode != 0;
            }
            else if (const auto* osgMaterial
                = dynamic_cast<const osg::Material*>(state.getAttribute(osg::StateAttribute::MATERIAL)))
            {
                std::copy_n(osgMaterial->getDiffuse(osg::Material::FRONT).ptr(), 4, draw.mDiffuse.begin());
                std::copy_n(osgMaterial->getAmbient(osg::Material::FRONT).ptr(), 4, draw.mAmbient.begin());
                std::copy_n(osgMaterial->getEmission(osg::Material::FRONT).ptr(), 4, draw.mEmission.begin());
                std::copy_n(osgMaterial->getSpecular(osg::Material::FRONT).ptr(), 4, draw.mSpecular.begin());
                draw.mShininess = osgMaterial->getShininess(osg::Material::FRONT);
                switch (osgMaterial->getColorMode())
                {
                    case osg::Material::EMISSION:
                        draw.mVertexColorMode = 1;
                        break;
                    case osg::Material::AMBIENT_AND_DIFFUSE:
                        draw.mVertexColorMode = 2;
                        break;
                    case osg::Material::AMBIENT:
                        draw.mVertexColorMode = 3;
                        break;
                    case osg::Material::DIFFUSE:
                        draw.mVertexColorMode = 4;
                        break;
                    case osg::Material::SPECULAR:
                        draw.mVertexColorMode = 5;
                        break;
                    default:
                        draw.mVertexColorMode = 0;
                        break;
                }
                draw.mUseVertexColor = draw.mVertexColorMode != 0;
            }
            const auto vectorUniform = [&](NativeUniform name, std::array<float, 4>& value) {
                if (const auto* uniform = RenderAssets::nativeUniform(state, name))
                {
                    osg::Vec4f data;
                    if (uniform->get(data))
                        std::copy_n(data.ptr(), 4, value.begin());
                }
            };
            vectorUniform(NativeUniform::MaterialDiffuse, draw.mDiffuse);
            vectorUniform(NativeUniform::MaterialAmbient, draw.mAmbient);
            vectorUniform(NativeUniform::MaterialEmission, draw.mEmission);
            vectorUniform(NativeUniform::MaterialSpecular, draw.mSpecular);
            vectorUniform(NativeUniform::SunPosition, draw.mSunPosition);
            vectorUniform(NativeUniform::SunAmbient, draw.mSunAmbient);
            vectorUniform(NativeUniform::SunDiffuse, draw.mSunDiffuse);
            vectorUniform(NativeUniform::SunSpecular, draw.mSunSpecular);
            // How far the sunlight is moonlight, which casts no shadows (wpbrLight).
            draw.mSunSpecular[3] = mFrameExterior ? 1.f - SceneUtil::ShadowManager::instance().getSunShadowFade() : 0.f;
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::MaterialShininess))
                uniform->get(draw.mShininess);
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::MaterialVertexColorMode))
            {
                int mode = 0;
                if (uniform->get(mode) && mode >= 0 && mode <= 5)
                {
                    draw.mVertexColorMode = mode;
                    draw.mUseVertexColor = mode != 0;
                }
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::MaterialEmissiveMult))
                uniform->get(draw.mEmissiveMult);
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::MaterialSpecStrength))
                uniform->get(draw.mSpecStrength);
            draw.mClassicFalloff = Settings::shaders().mClassicFalloff;
            if (state.getMode(GL_BLEND) & osg::StateAttribute::ON)
            {
                const auto* blend
                    = dynamic_cast<const osg::BlendFunc*>(state.getAttribute(osg::StateAttribute::BLENDFUNC));
                draw.mBlend = blend && blend->getDestinationRGB() == GL_ONE ? Render::BlendMode::Additive
                                                                            : Render::BlendMode::Alpha;
                if (blend && blend->getSourceRGB() == GL_ONE && blend->getDestinationRGB() == GL_ONE_MINUS_SRC_ALPHA)
                    draw.mBlend = Render::BlendMode::PremultipliedAlpha;
                if (blend && blend->getDestinationRGB() == GL_ZERO)
                    draw.mBlend = Render::BlendMode::WeightedReplace;
                draw.mDepthWrite = false;
            }
            if (const auto* depth = dynamic_cast<const osg::Depth*>(state.getAttribute(osg::StateAttribute::DEPTH)))
            {
                draw.mDepthWrite = depth->getWriteMask();
                draw.mDepthCompare = alphaComparison(depth->getFunction());
            }
            if (const auto mode = state.getMode(GL_DEPTH_TEST); !(mode & osg::StateAttribute::INHERIT))
                draw.mDepthTest = (mode & osg::StateAttribute::ON) != 0;
            if (const auto* alpha
                = dynamic_cast<const osg::AlphaFunc*>(state.getAttribute(osg::StateAttribute::ALPHAFUNC));
                alpha
                && ((state.getMode(GL_ALPHA_TEST) & osg::StateAttribute::ON)
                    || dynamic_cast<const Shader::RemovedAlphaFunc*>(alpha)))
            {
                draw.mAlphaCompare = alphaComparison(alpha->getFunction());
                draw.mAlphaCutoff = alpha->getReferenceValue();
                if (const auto* threshold = RenderAssets::nativeUniform(state, NativeUniform::AlphaRef))
                    threshold->get(draw.mAlphaCutoff);
            }
            for (const auto name : { NativeUniform::Alpha, NativeUniform::ActorFade })
                if (const auto* uniform = RenderAssets::nativeUniform(state, name))
                {
                    float value = 1;
                    if (uniform->get(value))
                        draw.mTint[3] *= value;
                }
            if (const auto* start = RenderAssets::nativeUniform(state, NativeUniform::FogStart))
                start->get(draw.mFogStart);
            if (const auto* end = RenderAssets::nativeUniform(state, NativeUniform::FogEnd))
                end->get(draw.mFogEnd);
            if (const auto* color = RenderAssets::nativeUniform(state, NativeUniform::FogColor))
            {
                osg::Vec4f fog;
                if (color->get(fog))
                    std::copy_n(fog.ptr(), 4, draw.mFogColor.begin());
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::ParticleSize))
            {
                float value = 0;
                if (uniform->get(value))
                {
                    draw.mParticleSize = value;
                    draw.mSoftParticles = true;
                }
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::ParticleFade))
            {
                bool value = false;
                if (uniform->get(value))
                    draw.mParticleFade = value;
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::SoftFalloffDepth))
            {
                float value = 0;
                if (uniform->get(value))
                    draw.mSoftFalloffDepth = value;
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::WaterEnabled))
            {
                bool value = false;
                if (uniform->get(value))
                    draw.mWaterEnabled = value;
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::WaterHeight))
            {
                float value = 0;
                if (uniform->get(value))
                    draw.mWaterHeight = value - Settings::fog().mNativeHeightFogBaseHeight;
            }
            if (const auto* uniform = RenderAssets::nativeUniform(state, NativeUniform::IsReflection))
            {
                bool value = false;
                if (uniform->get(value))
                    draw.mIsReflection = value;
            }
            // Underwater, OpenGL's fog.glsl swaps in the short underwater fog
            // for every fogged draw except reflection passes. Draws that turn
            // fog off (sky, GUI, composites) zero mFogEnd after this.
            if (mFrameUnderwater && draw.mWaterEnabled && !draw.mIsReflection && draw.mFogEnd > 0)
            {
                if (const auto* start = state.getUniform("fog.underwaterStart"))
                    start->get(draw.mFogStart);
                if (const auto* end = state.getUniform("fog.underwaterEnd"))
                    end->get(draw.mFogEnd);
                if (const auto* color = state.getUniform("fog.underwaterColor"))
                {
                    osg::Vec4f fog;
                    if (color->get(fog))
                        std::copy_n(fog.ptr(), 4, draw.mFogColor.begin());
                }
            }
        }

        struct State
        {
            RenderAssets::OsgStateView mState;
            Render::Draw mDraw;
            MaterialTextures mTextures;
            EffectKind mEffectKind = EffectKind::Unknown;
            MagicForm mMagicForm = MagicForm::Texture;
            // What is mirrored in it, or shimmers over it; none if its alpha is 0.
            std::array<float, 4> mShimmer{};
            bool mUnlit = false; // A lamp that is off.
            Render::TextureHandle mShimmerTexture;
            std::shared_ptr<const Render::LightSet> mLights;
            unsigned mUVUnit = 0;
            bool mLightsPrepared = false;
            bool mShadowsPrepared = false;
            bool mStreamedDraw = false;
            std::uint64_t mDrawFrame = 0;
            // Its applyState is done for this frame (applyStates).
            std::uint64_t mAppliedFrame = 0;
            // The texture that rockTexture was last asked about.
            std::string mRockName;
            bool mRock = false;
            std::array<std::uint64_t, 2> mImagesPlannedFrame{};
            std::uint64_t mTexturesFrame = 0;
            // All colour channels masked off (GL occlusion-query proxies).
            bool mInvisible = false;
            std::uint64_t mInvisibleFrame = 0;
            std::uint64_t mFrame = 0;
            std::uint64_t mLocalRevision = 0, mParentRevision = 0, mPathRevision = 0;
            // Shadow-caster fast path: 0 unknown, 1 solid (no alpha test,
            // blend, clip plane), 2 full. Cached per state per frame.
            std::uint64_t mShadowFrame = 0;
            std::uint8_t mShadowClass = 0;
            bool mShadowDoubleSided = false;
            bool mShadowFlipWinding = false;
            struct PbrInputs
            {
                std::array<const osg::Texture2D*, 4> mMaps{};
                std::array<std::optional<unsigned>, 4> mUnits{};
                std::array<std::array<float, 6>, 4> mTransforms{};
                const RenderAssets::PbrMaterial* mAuthored = nullptr;
                bool mTerrainSpecularAlpha = false;
                // Normal map alpha holds height (normalHeightMap / _nh pattern).
                bool mParallax = false;

                bool hasInputs() const
                {
                    return mTerrainSpecularAlpha
                        || (mAuthored && (mAuthored->mRoughness >= 0 || mAuthored->mMetalness > 0))
                        || std::any_of(mMaps.begin(), mMaps.end(), [](const auto* map) { return map != nullptr; });
                }
            } mPbr;
            std::uint64_t mPbrFrame = 0;
            // Legacy secondary texture stages resolved per frame: dark, detail,
            // decal, emissive.
            std::array<std::optional<unsigned>, 4> mLegacyUnits;
            std::array<std::array<float, 6>, 4> mLegacyTransforms{};
            // What preparePbr derives for this state, per terrain-layer flag.
            struct PbrResolved
            {
                std::uint64_t mFrame = 0;
                bool mTerrainLayer = false;
                bool mTerrainSpecularAlpha = false;
                bool mNormalXY = false;
                bool mParallax = false;
                float mRoughness = -1;
                float mMetalness = 0;
                std::array<Render::TextureHandle, 4> mPbrMaps{};
            };
            std::array<PbrResolved, 2> mPbrResolved{};
            // Resolved secondary-map UV channels for a geometry channel layout.
            struct SecondaryResolved
            {
                std::uint64_t mFrame = 0;
                std::uint32_t mLayout = 0xffffffffu;
                std::array<std::uint8_t, 4> mLegacyUV{};
                std::array<std::uint8_t, 4> mPbrUV{};
                std::array<float, 6> mMaskUVTransform{};
                std::array<float, 6> mUV2Transform{};
            };
            std::array<SecondaryResolved, 4> mSecondaryResolved{};
        };

        const MaterialTextures& materialTextures(State& cached)
        {
            if (cached.mTexturesFrame != mSerial)
            {
                cached.mTextures = resolveMaterialTextures(cached.mState);
                cached.mTexturesFrame = mSerial;
            }
            return cached.mTextures;
        }

        bool invisible(State& cached)
        {
            if (cached.mInvisibleFrame != mSerial)
            {
                // A COLORMASK attribute is an osg::ColorMask by its type id.
                const auto* mask = static_cast<const osg::ColorMask*>(
                    cached.mState.getAttribute(osg::StateAttribute::COLORMASK));
                cached.mInvisible = mask && !mask->getRedMask() && !mask->getGreenMask() && !mask->getBlueMask()
                    && !mask->getAlphaMask();
                cached.mInvisibleFrame = mSerial;
            }
            return cached.mInvisible;
        }

        // Shadow views only need depth: a caster without blending, alpha test,
        // alpha-test-shadows or a clip plane can skip draw-state material,
        // texture and PBR resolution entirely (the backend selects its
        // vertex-only ShadowSolid pipeline for it).
        bool shadowCasterSolid(State& cached)
        {
            if (cached.mShadowFrame != mSerial)
            {
                cached.mShadowFrame = mSerial;
                cached.mShadowClass = 2;
                if (mSwitches.mSolidShadowCasters && !materialTextures(cached).mWater)
                {
                    const auto& resolved = cached.mState;
                    const bool blend = (resolved.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
                    bool alphaFunc = false;
                    if (const auto* alpha
                        = dynamic_cast<const osg::AlphaFunc*>(resolved.getAttribute(osg::StateAttribute::ALPHAFUNC));
                        alpha
                        && ((resolved.getMode(GL_ALPHA_TEST) & osg::StateAttribute::ON)
                            || dynamic_cast<const Shader::RemovedAlphaFunc*>(alpha)))
                        alphaFunc = true;
                    bool alphaTestShadows = false;
                    if (const auto* uniform = RenderAssets::nativeUniform(resolved, NativeUniform::AlphaTestShadows))
                        uniform->get(alphaTestShadows);
                    const bool clip = (resolved.getMode(GL_CLIP_PLANE0) & osg::StateAttribute::ON) != 0;
                    if (!blend && !alphaFunc && !alphaTestShadows && !clip)
                    {
                        cached.mShadowClass = 1;
                        cached.mShadowDoubleSided = !(resolved.getMode(GL_CULL_FACE) & osg::StateAttribute::ON);
                        bool flip = false;
                        if (const auto* face
                            = dynamic_cast<const osg::FrontFace*>(resolved.getAttribute(osg::StateAttribute::FRONTFACE)))
                            flip = face->getMode() == osg::FrontFace::CLOCKWISE;
                        if (const auto* cull
                            = dynamic_cast<const osg::CullFace*>(resolved.getAttribute(osg::StateAttribute::CULLFACE));
                            cull && cull->getMode() == osg::CullFace::FRONT)
                            flip = !flip;
                        cached.mShadowFlipWinding = flip;
                    }
                }
            }
            return cached.mShadowClass == 1;
        }

        const State::PbrInputs& pbrInputs(State& cached)
        {
            if (cached.mPbrFrame != mSerial)
            {
                cached.mPbr = resolvePbrInputs(cached.mState, materialTextures(cached).mDiffuse);
                cached.mPbrFrame = mSerial;
            }
            return cached.mPbr;
        }

        State::PbrInputs resolvePbrInputs(
            const RenderAssets::OsgStateView& resolved, std::optional<unsigned> diffuse) const
        {
            State::PbrInputs prepared;
            const auto read = [&](std::string_view semantic, std::size_t slot) {
                prepared.mTransforms[slot] = { 1, 0, 0, 0, 1, 0 };
                if (const auto unit = RenderAssets::textureUnit(resolved, semantic))
                {
                    prepared.mUnits[slot] = unit;
                    prepared.mMaps[slot] = dynamic_cast<const osg::Texture2D*>(
                        resolved.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE));
                    prepared.mTransforms[slot] = RenderAssets::textureTransform(resolved, *unit);
                }
            };
            read("normalMap", 0);
            if (!prepared.mMaps[0])
            {
                read("normalHeightMap", 0);
                prepared.mParallax = prepared.mMaps[0] != nullptr;
            }
            else if (const auto* image = prepared.mMaps[0]->getImage())
            {
                // Terrain layers bind height maps under the ordinary semantic.
                const std::string& pattern = mNormalHeightMapPattern;
                const std::string& name = image->getFileName();
                const auto dot = name.rfind('.');
                prepared.mParallax = !pattern.empty() && dot != std::string::npos && dot >= pattern.size()
                    && name.compare(dot - pattern.size(), pattern.size(), pattern) == 0;
            }
            read("specularMap", 1);
            read("emissiveMap", 3);
            if (const auto* specular = resolved.getUniform(NativeUniform::TerrainSpecularAlpha))
                specular->get(prepared.mTerrainSpecularAlpha);
            if (const auto* authored = static_cast<const RenderAssets::PbrMaterial*>(
                    resolved.getAttribute(RenderAssets::PbrMaterial::AttributeType)))
                if (diffuse)
                    if (const auto* base = dynamic_cast<const osg::Texture2D*>(
                            resolved.getTextureAttribute(*diffuse, osg::StateAttribute::TEXTURE));
                        base && base->getImage() && base->getImage()->getFileName() == authored->mSource)
                    {
                        prepared.mAuthored = authored;
                        prepared.mMaps[2] = authored->mProperties.get();
                    }
            return prepared;
        }

        void preparePbr(Render::Draw& draw, const State::PbrInputs& inputs, const RenderAssets::OsgStateView& state,
            unsigned uvUnit, const osg::Geometry& geometry)
        {
            if (inputs.mAuthored)
            {
                draw.mRoughness = inputs.mAuthored->mRoughness;
                draw.mMetalness = inputs.mAuthored->mMetalness;
            }
            draw.mTerrainSpecularAlpha = draw.mTerrainLayer && inputs.mTerrainSpecularAlpha;
            for (std::size_t i = 0; i < inputs.mMaps.size(); ++i)
            {
                const auto* map = inputs.mMaps[i];
                if (!map || !map->getImage() || !map->getImage()->data())
                    continue;
                try
                {
                    draw.mPbrMaps[i] = texture(map, false, mSmallTextures || (mStreamMaterialTextures && draw.mLighting));
                }
                catch (const std::invalid_argument& error)
                {
                    if (mWarnings.insert(error.what()).second)
                        Log(Debug::Warning) << "Vulkan PBR material map: " << error.what();
                    continue;
                }
                if (i == 0)
                {
                    const auto format = map->getImage()->getPixelFormat();
                    draw.mNormalXY = format == GL_RG || format == GL_RG8 || format == GL_COMPRESSED_RG_RGTC2;
                    // Two-channel normal maps carry no height channel.
                    draw.mParallax = inputs.mParallax && !draw.mNormalXY;
                }
            }
        }

        void resolvePbr(Render::Draw& draw, State& cached, const State::PbrInputs& inputs, unsigned uvUnit,
            const osg::Geometry& geometry)
        {
            State::PbrResolved* slot = nullptr;
            for (auto& entry : cached.mPbrResolved)
            {
                if (entry.mFrame == mSerial && entry.mTerrainLayer == draw.mTerrainLayer)
                {
                    draw.mRoughness = entry.mRoughness;
                    draw.mMetalness = entry.mMetalness;
                    draw.mTerrainSpecularAlpha = entry.mTerrainSpecularAlpha;
                    draw.mPbrMaps = entry.mPbrMaps;
                    draw.mNormalXY = entry.mNormalXY;
                    draw.mParallax = entry.mParallax;
                    return;
                }
                if (!slot && entry.mFrame != mSerial)
                    slot = &entry;
            }
            preparePbr(draw, inputs, cached.mState, uvUnit, geometry);
            auto& entry = slot ? *slot : cached.mPbrResolved.back();
            entry.mFrame = mSerial;
            entry.mTerrainLayer = draw.mTerrainLayer;
            entry.mRoughness = draw.mRoughness;
            entry.mMetalness = draw.mMetalness;
            entry.mTerrainSpecularAlpha = draw.mTerrainSpecularAlpha;
            entry.mPbrMaps = draw.mPbrMaps;
            entry.mNormalXY = draw.mNormalXY;
            entry.mParallax = draw.mParallax;
        }

        // Assign every secondary texture stage to one of the three vertex UV
        // streams and resolve the per-channel texture transforms. Stages whose
        // coordinates are not among the imported streams (or that disagree with
        // an already used transform) are dropped, as the previous two-stream
        // implementation did for PBR alternate maps.
        void resolveSecondaryMaps(Render::Draw& draw, State& cached, const osg::Geometry& geometry, unsigned uvUnit)
        {
            bool anyLegacy = false, anyPbr = false;
            for (std::size_t i = 0; i < 4; ++i)
            {
                anyLegacy |= static_cast<bool>(draw.mLegacyMaps[i]);
                anyPbr |= static_cast<bool>(draw.mPbrMaps[i]);
            }
            if (!anyLegacy && !anyPbr)
                return;

            const auto arrays = RenderAssets::uvChannelArrays(geometry, uvUnit);
            const auto channelForUnit = [&](std::optional<unsigned> unit) -> int {
                const osg::Array* coords = unit ? geometry.getTexCoordArray(*unit) : nullptr;
                if (!coords)
                    coords = geometry.getTexCoordArray(0);
                if (!coords)
                    return 0;
                for (unsigned i = 0; i < arrays.size(); ++i)
                    if (arrays[i] == coords)
                        return static_cast<int>(i);
                return -1;
            };

            const State::PbrInputs* pbr = anyPbr ? &pbrInputs(cached) : nullptr;
            // Terrain layer PBR maps (normal/specular on their own units without
            // a texture matrix) always follow the diffuse layer UVs and tiling.
            const bool terrainLayer = draw.mTerrainLayer;
            std::array<int, 4> legacyChannel{ 3, 3, 3, 3 }, pbrChannel{ 3, 3, 3, 3 };
            std::uint32_t layout = terrainLayer ? 1u << 16 : 0u;
            for (std::size_t i = 0; i < 4; ++i)
            {
                if (draw.mLegacyMaps[i])
                {
                    const int channel = channelForUnit(cached.mLegacyUnits[i]);
                    legacyChannel[i] = channel < 0 ? 3 : channel;
                }
                layout |= static_cast<std::uint32_t>(legacyChannel[i] & 3) << (2 * i);
                if (draw.mPbrMaps[i])
                {
                    const int channel
                        = !terrainLayer && pbr && pbr->mUnits[i] ? channelForUnit(pbr->mUnits[i]) : 0;
                    pbrChannel[i] = channel < 0 ? 3 : channel;
                }
                layout |= static_cast<std::uint32_t>(pbrChannel[i] & 3) << (2 * (4 + i));
            }

            State::SecondaryResolved* slot = nullptr;
            for (auto& entry : cached.mSecondaryResolved)
                if (entry.mFrame == mSerial && entry.mLayout == layout)
                {
                    draw.mMaskUVTransform = entry.mMaskUVTransform;
                    draw.mUV2Transform = entry.mUV2Transform;
                    for (std::size_t i = 0; i < 4; ++i)
                    {
                        if (entry.mLegacyUV[i] < 3)
                            draw.mLegacyUVChannels[i] = entry.mLegacyUV[i];
                        else
                        {
                            draw.mLegacyMaps[i] = {};
                            draw.mLegacyUVChannels[i] = 0;
                        }
                        if (entry.mPbrUV[i] < 3)
                            draw.mPbrUVChannels[i] = entry.mPbrUV[i];
                        else
                        {
                            draw.mPbrMaps[i] = {};
                            draw.mPbrUVChannels[i] = 0;
                        }
                    }
                    return;
                }
                else if (!slot && entry.mFrame != mSerial)
                    slot = &entry;

            std::array<std::array<float, 6>, 3> transforms{ draw.mUVTransform,
                draw.mMaskUVTransform, draw.mUV2Transform };
            std::array<bool, 3> claimed{ true, static_cast<bool>(draw.mMaskTexture), false };
            const auto assign = [&](int desired, bool present, const std::array<float, 6>& transform) -> std::uint8_t {
                if (!present || desired < 0 || desired >= 3)
                    return 0xff;
                if (desired == 0)
                    return transform == transforms[0] ? std::uint8_t{ 0 } : std::uint8_t{ 0xff };
                if (!claimed[desired])
                {
                    claimed[desired] = true;
                    transforms[desired] = transform;
                }
                return transform == transforms[desired] ? static_cast<std::uint8_t>(desired)
                                                        : std::uint8_t{ 0xff };
            };
            auto& entry = slot ? *slot : cached.mSecondaryResolved.back();
            entry.mFrame = mSerial;
            entry.mLayout = layout;
            for (std::size_t i = 0; i < 4; ++i)
            {
                entry.mLegacyUV[i]
                    = assign(legacyChannel[i], static_cast<bool>(draw.mLegacyMaps[i]), cached.mLegacyTransforms[i]);
                const std::array<float, 6> pbrTransform
                    = !terrainLayer && pbr && pbr->mUnits[i] ? pbr->mTransforms[i] : transforms[0];
                entry.mPbrUV[i] = assign(pbrChannel[i], static_cast<bool>(draw.mPbrMaps[i]), pbrTransform);
            }
            entry.mMaskUVTransform = transforms[1];
            entry.mUV2Transform = transforms[2];

            draw.mMaskUVTransform = entry.mMaskUVTransform;
            draw.mUV2Transform = entry.mUV2Transform;
            for (std::size_t i = 0; i < 4; ++i)
            {
                if (entry.mLegacyUV[i] < 3)
                    draw.mLegacyUVChannels[i] = entry.mLegacyUV[i];
                else
                {
                    draw.mLegacyMaps[i] = {};
                    draw.mLegacyUVChannels[i] = 0;
                }
                if (entry.mPbrUV[i] < 3)
                    draw.mPbrUVChannels[i] = entry.mPbrUV[i];
                else
                {
                    draw.mPbrMaps[i] = {};
                    draw.mPbrUVChannels[i] = 0;
                }
            }
        }

        void prepareDraw(State& cached)
        {
            PrepareTimer timer{ mPrepare.mMaterials };
            const auto& resolved = cached.mState;
            const auto& textures = materialTextures(cached);
            auto& draw = cached.mDraw;
            // Once only: what follows changes it.
            if (std::exchange(cached.mAppliedFrame, 0) != mSerial)
            {
                draw = {};
                applyState(draw, resolved);
            }
            cached.mLightsPrepared = false;
            cached.mShadowsPrepared = false;
            cached.mLights.reset();
            cached.mUVUnit = 0;
            const bool water = textures.mWater;
            draw.mWater = water;
            if (water)
            {
                draw.mOpacity = std::clamp(Fallback::Map::getFloat("Water_World_Alpha"), 0.f, 1.f);
                if (const auto unit = textures.mMask)
                {
                    draw.mMaskTexture = texture(dynamic_cast<const osg::Texture2D*>(
                                                    resolved.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE)),
                        false);
                    draw.mReflection = static_cast<bool>(draw.mMaskTexture);
                }
                // "ssr" has no reflection camera (water.cpp), so mReflection stays
                // false; "hybrid" traces first and falls back to the planar image.
                draw.mScreenSpaceReflection = mFeatures.mScreenReflections >= 0
                    ? mFeatures.mScreenReflections != 0
                    : !mPlanarReflections;
                draw.mRefraction = Settings::water().mRefraction;
                if (const auto* rain = resolved.getUniform("rainIntensity"))
                    rain->get(draw.mRainIntensity);
                draw.mRainRippleDetail
                    = static_cast<std::uint8_t>(std::clamp(Settings::water().mRainRippleDetail.get(), 0, 2));
            }
            cached.mShimmer = {};
            cached.mUnlit = RenderAssets::nativeUniform(resolved, NativeUniform::Unlit) != nullptr;
            cached.mShimmerTexture = {};
            if (const auto* uniform = RenderAssets::nativeUniform(resolved, NativeUniform::EnvMapColor); uniform && !water)
                if (const auto unit = RenderAssets::textureUnit(resolved, "envMap"))
                {
                    osg::Vec4f color;
                    if (uniform->get(color))
                        std::copy_n(color.ptr(), 4, cached.mShimmer.begin());
                    if (cached.mShimmer[3] < 2 || !Settings::shaders().mVulkanMagic)
                        cached.mShimmerTexture = texture(dynamic_cast<const osg::Texture2D*>(
                            resolved.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE)), false);
                }
            const auto diffuseUnit = textures.mDiffuse;
            if (diffuseUnit)
            {
                auto* image = dynamic_cast<const osg::Texture2D*>(
                    resolved.getTextureAttribute(*diffuseUnit, osg::StateAttribute::TEXTURE));
                draw.mTexture = texture(image, false, mStreamMaterialTextures && !water);
                if (image && image->getImage())
                {
                    if (const auto& name = image->getImage()->getFileName(); cached.mRockName != name)
                    {
                        cached.mRockName = name;
                        cached.mRock = rockTexture(name);
                    }
                    draw.mCraggy = cached.mRock;
                }
                else
                    draw.mCraggy = false;
                cached.mEffectKind
                    = draw.mBlend != Render::BlendMode::Opaque && !water ? effectKind(image) : EffectKind::Unknown;
                cached.mMagicForm
                    = draw.mBlend != Render::BlendMode::Opaque && !water ? magicForm(image) : MagicForm::Texture;
                cached.mUVUnit = *diffuseUnit;
                draw.mUVTransform = RenderAssets::textureTransform(resolved, cached.mUVUnit);
                if (water)
                {
                    const auto time = mFrame.mSimulationTime;
                    osg::Vec3f position;
                    if (const auto* node = RenderAssets::nativeUniform(resolved, NativeUniform::NodePosition))
                        node->get(position);
                    // Water uses world-space wave coordinates, not the
                    // simple-water texture coordinates on the huge grid.
                    draw.mEmission = { position.x(), position.y(), static_cast<float>(std::fmod(time, 200.0)),
                        static_cast<float>(std::fmod(time, 7200.0)) };
                    // Rafael's water brings its own normal map.
                    if (mWaterLight && mWaterLight->mWaves > 0)
                        if (const auto waves = texture(mWaterWaves.get(), false))
                            draw.mTexture = waves;
                    draw.mBlend = Render::BlendMode::Alpha;
                    draw.mDepthWrite = false;
                    // The legacy shader outputs alpha=1 after its own
                    // reflection/refraction mix. Our Fresnel blend weight
                    // is not an authored alpha-test value.
                    draw.mAlphaCompare = Render::AlphaCompare::Always;
                }
            }
            if (const auto blendUnit = water ? std::optional<unsigned>{} : textures.mMask)
            {
                auto* mask = dynamic_cast<const osg::Texture2D*>(
                    resolved.getTextureAttribute(*blendUnit, osg::StateAttribute::TEXTURE));
                draw.mMaskTexture = texture(mask, false);
                draw.mMaskUVTransform = RenderAssets::textureTransform(resolved, *blendUnit);
            }
            for (std::size_t i = 0; i < 4; ++i)
            {
                cached.mLegacyUnits[i] = water ? std::nullopt : textures.mLegacy[i];
                cached.mLegacyTransforms[i] = { 1, 0, 0, 0, 1, 0 };
                if (cached.mLegacyUnits[i])
                {
                    cached.mLegacyTransforms[i] = RenderAssets::textureTransform(resolved, *cached.mLegacyUnits[i]);
                    if (const auto* source = dynamic_cast<const osg::Texture2D*>(resolved.getTextureAttribute(
                            *cached.mLegacyUnits[i], osg::StateAttribute::TEXTURE));
                        source && source->getImage())
                    {
                        try
                        {
                            draw.mLegacyMaps[i] = texture(source, false, mStreamMaterialTextures && draw.mLighting);
                        }
                        catch (const std::invalid_argument& error)
                        {
                            if (mWarnings.insert(error.what()).second)
                                Log(Debug::Warning) << "Vulkan legacy material map: " << error.what();
                        }
                    }
                }
            }
            draw.mDoubleSided = !(resolved.getMode(GL_CULL_FACE) & osg::StateAttribute::ON);
            // The cull result already contains the complete transform.
            // Match its effective GL face convention; do not compensate
            // for the determinant again on this live-scene bridge.
            if (const auto* face
                = dynamic_cast<const osg::FrontFace*>(resolved.getAttribute(osg::StateAttribute::FRONTFACE)))
                draw.mFlipWinding = face->getMode() == osg::FrontFace::CLOCKWISE;
            if (const auto* cull
                = dynamic_cast<const osg::CullFace*>(resolved.getAttribute(osg::StateAttribute::CULLFACE));
                cull && cull->getMode() == osg::CullFace::FRONT)
                draw.mFlipWinding = !draw.mFlipWinding;
        }

        struct MeshLookupHash
        {
            std::size_t operator()(const std::pair<const osg::Geometry*, unsigned>& key) const
            {
                auto value = reinterpret_cast<std::uintptr_t>(key.first) >> 4;
                value ^= value >> 17;
                return value ^ (std::size_t(key.second) * 0x9e3779b9u);
            }
        };

        // Source projection, effective projection uniform, shadow casting, FSR jitter.
        using ProjectionKey = std::tuple<const osg::Matrixd*, const osg::Uniform*, bool, bool>;
        struct ProjectionHash
        {
            std::size_t operator()(const ProjectionKey& key) const
            {
                return (reinterpret_cast<std::uintptr_t>(std::get<0>(key)) >> 4)
                    ^ reinterpret_cast<std::uintptr_t>(std::get<1>(key)) ^ static_cast<std::size_t>(std::get<2>(key))
                    ^ (static_cast<std::size_t>(std::get<3>(key)) << 1);
            }
        };
        struct Projection
        {
            osg::Matrixd mMatrix;
            // mMatrix followed by the frame's subpixel jitter (identity if none).
            osg::Matrixd mJittered;
            std::array<float, 4> mDepth;
        };
        using TransformKey = std::pair<const osg::Matrixd*, ProjectionKey>;
        struct TransformHash
        {
            std::size_t operator()(const TransformKey& key) const
            {
                const std::size_t projection = ProjectionHash{}(key.second);
                return (reinterpret_cast<std::uintptr_t>(key.first) >> 4)
                    ^ (projection + 0x9e3779b9u + (projection << 6));
            }
        };
        struct Transform
        {
            osg::Matrixd mProjection;
            osg::Matrixd mJitteredProjection;
            Render::Matrix mClip{}, mView{}, mNormal = Render::IdentityMatrix;
            std::array<float, 4> mDepthProjection{};
            bool mInvertible = false;
        };
        const Projection& projection(
            const osgUtil::RenderLeaf& leaf, const RenderAssets::OsgStateView& state, const ProjectionKey& key)
        {
            auto [projection, newProjection] = mProjections.getOrCreate(key);
            if (newProjection)
            {
                if (mShadowCasting)
                {
                    osg::Matrixd depth;
                    depth(2, 2) = .5;
                    depth(3, 2) = .5;
                    projection.mMatrix = *leaf._projection * depth;
                }
                else
                    projection.mMatrix = RenderAssets::clipProjection(
                        state, *leaf._projection, SceneUtil::AutoDepth::isReversed(), true);
                projection.mDepth = RenderAssets::depthCoefficients(projection.mMatrix, true);
                // Clip-space translation by the jitter (row vectors: x += dx * w).
                osg::Matrixd jitter;
                if (mJitterActive)
                {
                    jitter(3, 0) = mJitterClip[0];
                    jitter(3, 1) = mJitterClip[1];
                }
                projection.mJittered = projection.mMatrix * jitter;
            }
            return projection;
        }

        // A pure function of its arguments (run on worker threads too).
        static void computeTransform(Transform& entry, const osg::Matrixd& modelView, const Projection& projection)
        {
            entry.mProjection = projection.mMatrix;
            entry.mJitteredProjection = projection.mJittered;
            entry.mDepthProjection = projection.mDepth;
            entry.mClip = matrix(modelView * projection.mJittered);
            entry.mView = matrix(modelView);
            entry.mNormal = Render::IdentityMatrix;
            osg::Matrixd inverse;
            entry.mInvertible = inverse.invert(modelView);
            if (entry.mInvertible)
            {
                osg::Matrixd normal;
                normal.transpose(inverse);
                entry.mNormal = matrix(normal);
            }
        }

        const Transform& transform(const osgUtil::RenderLeaf& leaf, const RenderAssets::OsgStateView& state)
        {
            const ProjectionKey projectionKey{ leaf._projection.get(),
                state.getUniform(NativeUniform::ProjectionMatrix), mShadowCasting, mJitterActive };
            auto [entry, inserted] = mTransforms.getOrCreate({ leaf._modelview.get(), projectionKey });
            if (inserted)
            {
                PrepareTimer timer{ mPrepare.mTransformWork };
                ++mPrepare.mTransforms;
                computeTransform(entry, *leaf._modelview, projection(leaf, state, projectionKey));
            }
            return entry;
        }

        std::uint64_t bindingRevision(const osg::StateSet* local)
        {
            if (!local)
                return 0;
            auto& entry = mBindings[local];
            if (entry.mSource.get() != local || entry.mFrame != mSerial)
            {
                const bool collected = entry.mCollectedFrame == mSerial && entry.mSource.get() == local;
                auto& bindings = collected ? entry.mCollected : mBindingScratch;
                if (!collected)
                    RenderAssets::collectNativeBindings(*local, bindings);
                if (collected ? entry.mChanged : entry.mSource.get() != local || entry.mBindings != bindings)
                {
                    entry.mBindings.swap(bindings);
                    entry.mSource = local;
                    entry.mRevision = ++mBindingRevision;
                }
                entry.mFrame = mSerial;
                mBindingsNow.push_back(&entry);
            }
            return entry.mRevision;
        }

        // Most state sets are those of the last frame: compare their bindings
        // on the worker threads before bindingRevision asks for them.
        void collectBindings()
        {
            constexpr std::size_t Chunk = 32;
            mBindingsBefore.swap(mBindingsNow);
            mBindingsNow.clear();
            // Records are kept for longer than one unused frame.
            if (mFeatures.mParallelStates == 0 || !mAssetWorkers.workerCount()
                || std::exchange(mBindingsSerial, mSerial) + 1 != mSerial)
                return;
            mAssetWorkers.run(
                (mBindingsBefore.size() + Chunk - 1) / Chunk,
                [](void* context, std::size_t chunk) {
                    auto& owner = *static_cast<Impl*>(context);
                    const auto end = std::min(owner.mBindingsBefore.size(), (chunk + 1) * Chunk);
                    for (std::size_t i = chunk * Chunk; i < end; ++i)
                    {
                        auto& entry = *owner.mBindingsBefore[i];
                        osg::ref_ptr<const osg::StateSet> source;
                        if (!entry.mSource.lock(source))
                            continue;
                        RenderAssets::collectNativeBindings(*source, entry.mCollected);
                        entry.mChanged = entry.mCollected != entry.mBindings;
                        entry.mCollectedFrame = owner.mSerial;
                    }
                },
                this);
        }

        // Resolved state is keyed by the chain of state sets, not by the cull
        // graph node: OSG rebuilds its state graph whenever a branch goes
        // unused for a frame (the scene root alternates between two state
        // sets by frame parity), which would rebind every state every frame.
        // Cull graphs reaching the same chain share one record.
        struct StatePath
        {
            const State* mParent;
            const osg::StateSet* mLocal;
            bool operator==(const StatePath&) const = default;
        };
        struct StatePathHash
        {
            std::size_t operator()(const StatePath& key) const
            {
                const auto parent = reinterpret_cast<std::uintptr_t>(key.mParent) >> 4;
                const auto local = reinterpret_cast<std::uintptr_t>(key.mLocal) >> 4;
                return static_cast<std::size_t>((parent * 0x9e3779b97f4a7c15ull) ^ (local + 0x9e3779b9u + (parent << 6)
                    + (parent >> 2)));
            }
        };

        State& state(osgUtil::StateGraph* graph)
        {
            if (!graph)
                return mDefaultState;
            if (State* const* resolved = mGraphStates.find(graph))
                return **resolved;
            // Parents first: the recursion may grow the frame cache.
            State& parent = state(graph->_parent);
            const auto* local = graph->getStateSet();
            // Node addresses are stable. A record outliving its parent or its
            // state set cannot be mistaken for current: path revisions are
            // never reused, and bindingRevision notices a replaced state set.
            State& entry = mStates[StatePath{ &parent, local }];
            mGraphStates.getOrCreate(graph).first = &entry;
            if (entry.mFrame != mSerial)
            {
                const auto revision = bindingRevision(local);
                if (entry.mState.parent() != &parent.mState || entry.mLocalRevision != revision
                    || entry.mParentRevision != parent.mPathRevision)
                {
                    entry.mState.bind(&parent.mState, local);
                    entry.mState.prepareNativeState();
                    entry.mLocalRevision = revision;
                    entry.mParentRevision = parent.mPathRevision;
                    entry.mPathRevision = ++mBindingRevision;
                    ++mPrepare.mStateBindings;
                }
                entry.mFrame = mSerial;
            }
            return entry;
        }

        struct ParticleRecord
        {
            std::unique_ptr<GpuMesh> mMesh;
            std::vector<Render::Vertex> mVertices;
            std::vector<std::uint32_t> mIndices;
            RenderAssets::ParticleOrder mOrder;
        };

        // What is too small on the screen is culled at once, and some torches
        // lose their smoke beyond a distance that their model sets (NiLODNode).
        // It is gone from sight before that.
        float farFade(const RenderAssets::Plume& flow, const osg::Matrixd& viewFromModel, double scale,
            const NifOsg::ParticleSystem* native) const
        {
            const auto smooth = [](double part) {
                part = std::clamp(part, 0.0, 1.0);
                return static_cast<float>(part * part * (3 - 2 * part));
            };
            const double away = (flow.mBase * viewFromModel).length();
            float seen = 1;
            if (native && native->farthest() < std::numeric_limits<float>::max())
            {
                const double gone = 0.93 * native->farthest() * scale;
                seen = smooth((gone - away) / std::max(0.35 * gone, 1.0));
            }
            const auto& camera = Settings::camera();
            const auto* viewport = mViewer.getCamera()->getViewport();
            if (!camera.mSmallFeatureCulling || !viewport)
                return seen;
            const double pixels = 2 * (flow.mHeight + flow.mHalf) * scale * mFrame.mProjection(1, 1) * 0.5
                * viewport->height() / std::max(away, 1.0);
            const double least = camera.mSmallFeatureCullingPixelSize;
            return seen * smooth((pixels / std::max(least, 1e-3) - 1.15) / 0.95);
        }

        // True for a stream of glowing vapour.
        bool particles(const osgParticle::ParticleSystem& source, const osgUtil::RenderLeaf& leaf, Render::Draw& draw,
            EffectKind kind, MagicForm form)
        {
            PrepareTimer timer{ mPrepare.mParticles };
            if (kind == EffectKind::FireAsh && Settings::shaders().mVulkanFlames)
            {
                draw.mIndexCount = 0;
                return false;
            }
            const unsigned occurrence = mParticleOccurrences[&source]++;
            auto& record = mParticleMeshes[{ &source, mCurrentStage, occurrence }];
            // One fire for all views, and for both stages of a view, which
            // take turns: each with its own would be two fires in one place.
            auto& plumeRecord = mPlumes[{ &source, occurrence }];
            if (plumeRecord.first + 16 < mSerial)
                plumeRecord.second = {};
            plumeRecord.first = mSerial;
            auto& flow = plumeRecord.second;
            if (mPlumes.size() > 256 && mSerial > mPlumesSwept + 512)
            {
                mPlumesSwept = mSerial;
                std::erase_if(mPlumes, [&](const auto& item) { return item.second.first + 16 < mSerial; });
            }
            if (!record.mMesh || record.mMesh->mSource.get() != &source)
            {
                record = {};
                record.mMesh = std::make_unique<GpuMesh>(backend(), mMeshResidency);
                record.mMesh->mSource = &source;
            }
            record.mMesh->mSeen = mSerial;
            if (const auto* nif = dynamic_cast<const NifOsg::ParticleSystem*>(&source))
                nif->markRendered(mFrame.mFrameNumber);
            NifOsg::ParticleSystem::drawSmokeFar(Settings::shaders().mVulkanSmoke);
            const bool smoke = kind == EffectKind::Smoke && Settings::shaders().mVulkanSmoke;
            const bool embers = kind == EffectKind::Spark && Settings::shaders().mVulkanFlames;
            using Body = RenderAssets::Plume::Body;
            const auto* native = dynamic_cast<const NifOsg::ParticleSystem*>(&source);
            const bool magic = Settings::shaders().mVulkanMagic && draw.mBlend == Render::BlendMode::Additive;
            flow.mBody = !native || !native->isAtronach()                         ? Body::None
                : kind == EffectKind::Flame && Settings::shaders().mVulkanFlames ? Body::Fire
                : form == MagicForm::Vapour && magic                             ? Body::Frost
                : form == MagicForm::Arc && magic                                ? Body::Storm
                                                                                 : Body::None;
            // Censers and the like, whose pictures are blended by their alpha.
            flow.mFume = form == MagicForm::Vapour && Settings::shaders().mVulkanMagic && native
                && !native->isAllOverBody() && draw.mBlend == Render::BlendMode::Alpha;
            const bool plume = smoke || embers || flow.mBody != Body::None || flow.mFume
                || (kind == EffectKind::Flame && Settings::shaders().mVulkanFlames);
            flow.mGrow = smoke;
            flow.mWind = mFrameExterior
                ? osg::Matrixd::transform3x3(mFrameWindWay * (0.25 + 0.75 * mWindPath.strength()), mFrame.mView)
                : osg::Vec3d();
            flow.mWindPath = mFrameExterior ? &mWindPath : nullptr;
            flow.mUp = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), mFrame.mView);
            flow.mEmbers = embers;
            flow.mFire = kind == EffectKind::Flame;
            flow.mThread = Settings::shaders().mVulkanSmoke;
            // The fires drawn in the last frame tell its smoke how wide it is.
            if (mFiresSerial != mSerial)
            {
                mFires.swap(mFiresBefore);
                mFires.clear();
                mFiresSerial = mSerial;
            }
            const osg::Matrixd worldFromModel = osg::Matrixd(*leaf._modelview) * osg::Matrixd::inverse(mFrame.mView);
            const double scale = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), worldFromModel).length();
            flow.mWorldFromModel = worldFromModel;
            if (smoke && scale > 0)
            {
                flow.mOverFire = 0;
                if (flow.mBurning)
                {
                    const osg::Vec3d base = flow.mBase * worldFromModel;
                    for (const auto& [at, half] : mFiresBefore)
                    {
                        const osg::Vec3d off = base - at;
                        if (std::hypot(off.x(), off.y()) < 1.5 * half && off.z() > -2 * half && off.z() < 6 * half)
                            if (half / scale > flow.mOverFire)
                            {
                                flow.mOverFire = half / scale;
                                flow.mFireBase = at * osg::Matrixd::inverse(worldFromModel);
                            }
                    }
                }
            }
            draw.mIndexCount = RenderAssets::importParticles(
                source, *leaf._modelview, record.mVertices, record.mIndices, record.mOrder,
                plume ? &flow : nullptr, mFrame.mSimulationTime);
            mPrepare.mParticleWait += record.mOrder.mLockWaitMs;
            if (plume && flow.mFire && flow.mBurning && draw.mIndexCount)
                mFires.emplace_back(flow.mBase * worldFromModel, flow.mHalf * scale);
            if (smoke && draw.mIndexCount && flow.mBurning)
            {
                const float seen = farFade(flow, *leaf._modelview, scale, native);
                if (seen <= 0.004f)
                    draw.mIndexCount = 0;
                else if (seen < 1)
                    for (std::size_t i = 0; i < std::size_t(draw.mIndexCount / 6) * 4; ++i)
                    {
                        auto& vertex = record.mVertices[i];
                        if (vertex.mAlpha < 0)
                            vertex.mAlpha = vertex.mColor[3] / 255.f;
                        vertex.mAlpha *= seen;
                    }
            }
            if (!draw.mIndexCount)
                return false;
            record.mMesh->upload(record.mVertices, record.mIndices, true, std::size_t(draw.mIndexCount / 6) * 4);
            ++mMeshChanges;
            draw.mMesh = record.mMesh->mHandle;
            draw.mDoubleSided = true;
            return flow.mFume;
        }

        struct CompositeRecord
        {
            std::weak_ptr<Terrain::CompositeMap> mSource;
            std::uint64_t mQueued = 0;
            bool mReady = false;
            std::uint64_t mPreparedFrame = 0;
            std::array<std::unique_ptr<GpuTexture>, 2> mPbrTextures{};
            bool mPbrReady = false;
            std::uint64_t mPreparedPbrFrame = 0;
        };

        void planComposite(const std::shared_ptr<Terrain::CompositeMap>& source)
        {
            if (!source || !source->mTexture)
                return;
            auto& record = mComposites[source.get()];
            if (record.mSource.lock() != source)
                record = { source, 0, false, 0 };
            if ((record.mReady && (!mPbrEnabled || record.mPbrReady)) || record.mPreparedFrame == mSerial)
                return;
            record.mPreparedFrame = mSerial;
            const bool preparePbr = mPbrEnabled && !record.mPbrReady && mPbrCompositeBudget > 0;
            if (preparePbr)
            {
                --mPbrCompositeBudget;
                record.mPreparedPbrFrame = mSerial;
            }
            if (record.mReady && !preparePbr)
                return;
            mPlannedComposites.push_back(source);
            for (const auto& drawable : source->mDrawables)
            {
                if (!drawable)
                    continue;
                const auto* geometry = drawable->asGeometry();
                const auto* state = drawable->getStateSet();
                if (geometry && geometry->getVertexArray() && state)
                {
                    planMaterialImages(*state, false, nullptr, true);
                    const auto diffuse = RenderAssets::textureUnit(*state, "diffuseMap");
                    if (preparePbr)
                        for (const auto* map : resolvePbrInputs({ nullptr, state }, diffuse).mMaps)
                            planTexture(map, true);
                    planMesh(*geometry, diffuse.value_or(0));
                }
            }
        }

        void bakeComposite(const std::shared_ptr<Terrain::CompositeMap>& source)
        {
            if (!source || !source->mTexture)
                return;
            auto& record = mComposites[source.get()];
            if (record.mSource.lock() != source)
                record = { source, 0, false, 0 };
            const bool bakePbr = record.mPreparedPbrFrame == mSerial;
            if ((record.mReady && !bakePbr) || record.mQueued == mSerial)
                return;
            struct PendingViews
            {
                std::size_t& mCount;
                std::size_t mStart;
                bool mPublished = false;
                ~PendingViews()
                {
                    if (!mPublished)
                        mCount = mStart;
                }
            } pending{ mCompositeViewCount, mCompositeViewCount };
            auto& layers = mCompositeLayers;
            layers.clear();
            // A layer repeats many times over the composite: a pixel of it covers far more than one of the smaller
            // levels that a texture first appears with. Uploading all of a set of large ones held up the frame.
            struct SmallTextures
            {
                bool& mValue;
                explicit SmallTextures(bool& value)
                    : mValue(value)
                {
                    mValue = true;
                }
                ~SmallTextures() { mValue = false; }
            } small(mSmallTextures);
            for (const auto& drawable : source->mDrawables)
            {
                if (!drawable)
                    continue;
                const auto* geometry = drawable->asGeometry();
                const auto* state = drawable->getStateSet();
                if (!geometry || !state)
                    throw std::invalid_argument("Terrain composite requires textured geometry");
                Render::Draw draw{};
                applyState(draw, *state);
                const auto diffuseUnit = RenderAssets::textureUnit(*state, "diffuseMap");
                const auto unit = diffuseUnit.value_or(0);
                draw.mTexture = texture(
                    dynamic_cast<const osg::Texture2D*>(state->getTextureAttribute(unit, osg::StateAttribute::TEXTURE)),
                    false, true);
                draw.mUVTransform = RenderAssets::textureTransform(*state, unit);
                if (const auto blendUnit = RenderAssets::textureUnit(*state, "blendMap"))
                {
                    draw.mMaskTexture = texture(dynamic_cast<const osg::Texture2D*>(state->getTextureAttribute(
                                                    *blendUnit, osg::StateAttribute::TEXTURE)),
                        false);
                    draw.mMaskUVTransform = RenderAssets::textureTransform(*state, *blendUnit);
                }
                draw.mMesh = mesh(*geometry, unit);
                if (!draw.mMesh)
                    throw std::invalid_argument("Terrain composite mesh could not be imported");
                // Composite quads are already in clip space. They bake only
                // authored albedo/weights; world lighting is applied later.
                draw.mClipFromModel = Render::IdentityMatrix;
                draw.mDepthTest = false;
                draw.mDepthWrite = false;
                draw.mDoubleSided = true;
                draw.mLighting = false;
                draw.mFogEnd = 0;
                if (bakePbr)
                {
                    const RenderAssets::OsgStateView resolved(nullptr, state);
                    draw.mTerrainLayer = true;
                    preparePbr(draw, resolvePbrInputs(resolved, diffuseUnit), resolved, unit, *geometry);
                }
                layers.push_back(std::move(draw));
            }
            if (!record.mReady)
            {
                auto& albedo = newCompositeView(mCompositeViewCount++);
                albedo.mTarget = target(*source->mTexture);
                albedo.mDraws = layers;
            }
            if (bakePbr)
            {
                const bool bakeProperties = std::any_of(layers.begin(), layers.end(), [](const auto& draw) {
                    return draw.mTerrainSpecularAlpha || draw.mRoughness >= 0 || draw.mMetalness > 0
                        || draw.mPbrMaps[2];
                });
                // Each packed properties bake needs the blended specular weights,
                // even if no layer supplies a normal map.
                const bool bakeNormalAndWeight = bakeProperties
                    || std::any_of(layers.begin(), layers.end(),
                        [](const auto& draw) { return static_cast<bool>(draw.mPbrMaps[0]); });
                for (unsigned i = 0; i < record.mPbrTextures.size(); ++i)
                {
                    const bool normal = i == 0;
                    if (!(normal ? bakeNormalAndWeight : bakeProperties))
                        continue;
                    if (!record.mPbrTextures[i])
                    {
                        auto result = std::make_unique<GpuTexture>(backend());
                        Render::SamplerState sampling;
                        sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
                        const auto width = std::max(source->mTexture->getTextureWidth() / 2, 1);
                        const auto height = std::max(source->mTexture->getTextureHeight() / 2, 1);
                        result->mHandle = backend().createRenderTarget(
                            width, height, sampling, Render::TargetFormat::ColorRGBA8, true);
                        record.mPbrTextures[i] = std::move(result);
                    }
                    auto& bake = newCompositeView(mCompositeViewCount++);
                    bake.mTarget = record.mPbrTextures[i]->mHandle;
                    bake.mPbrComposite = true;
                    bake.mDraws = layers;
                    for (auto& draw : bake.mDraws)
                        draw.mPbrBake = normal ? Render::Draw::PbrBake::Normal : Render::Draw::PbrBake::Properties;
                }
            }
            mSubmittedComposites.push_back(source);
            record.mQueued = mSerial;
            pending.mPublished = true;
        }

        // A block of shadow casters at rest (restingcasters.hpp) on the GPU.
        struct BlockCasters
        {
            Render::Backend& mBackend;
            osg::ref_ptr<const RestingBlock> mBlock;
            // Empty until all of its meshes are there: drawn one by one then.
            Render::CasterHandle mHandle;
            Render::MeshHandle mAnyMesh;
            // While mHandle is empty, one for each member.
            std::vector<GpuMesh*> mMeshes;
            // Shared with the main view, which finds them here.
            std::vector<std::shared_ptr<MeshStorage>> mStorage;
            std::uint64_t mPlanned = 0;
            explicit BlockCasters(Render::Backend& backend, const RestingBlock& block)
                : mBackend(backend)
                , mBlock(&block)
            {
            }
            ~BlockCasters()
            {
                if (mHandle)
                    mBackend.releaseCasters(mHandle);
            }
        };

        struct LeafRequest
        {
            const osgUtil::RenderLeaf* mLeaf;
            const osg::Geometry* mGeometry;
            const Terrain::TerrainDrawable* mTerrain;
            const osgParticle::ParticleSystem* mParticles;
            State* mState;
            GpuMesh* mMesh;
            bool mSky, mProjection, mDistortion = false;
            bool mHands = false; // First person.
            // Static surface eligible for terrain blending in the main view.
            bool mTerrainBlend = false;
            // mGeometry is a SceneUtil::RigGeometry::RenderGeometry.
            bool mRig = false;
            // Solid shadow caster (see shadowCasterSolid): depth-only fast path.
            bool mShadowSolid = false;
            // Leaf of the transparent (depth-sorted) bin, eligible for the
            // post-processing depth replay.
            bool mDepthSorted = false;
            // Diagnostics (category timings): a static surface.
            bool mStatic = false;
            // Point-shadow caster: world transform before the light-relative
            // view, so its cache signature is independent of flame wander.
            const osg::Matrixd* mPointWorld = nullptr;
            // A caster whose transform moved even though its data variance is
            // static: throttle its shadow refresh on the dynamic cadence.
            bool mPointDynamic = false;
            // Shadow casters at rest, in place of a geometry.
            BlockCasters* mBlock = nullptr;
        };

        // Statics (rocks, flora, architecture, paged chunks) blend into terrain;
        // actors, loose items and effects do not. Masks sit on object roots.
        // Remembered on the drawable's mesh record. Without one (rigs skinned
        // on the GPU, rejected geometry) the surface is never a static.
        bool isStaticSurface(GpuMesh* mesh, const osg::Drawable& drawable)
        {
            if (!mesh)
                return false;
            if (mesh->mStaticSurface < 0)
            {
                if (const auto* cached = classifiedGeometry(drawable.asGeometry()))
                    mesh->mStaticSurface = cached->mStaticSurface ? 1 : 0;
                else if (mOnFrameThread)
                {
                    // Known from the next frame on (see classifyOnOwner).
                    queueClassification(*mesh);
                    return false;
                }
                else
                    mesh->mStaticSurface = computeStaticSurface(drawable) ? 1 : 0;
            }
            return mesh->mStaticSurface != 0;
        }

        static bool computeStaticSurface(const osg::Drawable& drawable)
        {
            constexpr unsigned excluded = Mask_Actor | Mask_Player | Mask_FirstPerson | Mask_Object | Mask_Effect
                | Mask_Groundcover | Mask_ParticleSystem | Mask_Sky | Mask_Water | Mask_SimpleWater | Mask_Terrain;
            const osg::Node* node = &drawable;
            for (unsigned depth = 0; node && depth < 64; ++depth)
            {
                const auto mask = node->getNodeMask();
                if (mask != ~0u && (mask & excluded))
                    break;
                if (mask != ~0u && (mask & Mask_Static))
                    return true;
                node = node->getNumParents() ? node->getParent(0) : nullptr;
            }
            return false;
        }

        enum class LeafResult
        {
            Emitted,
            // Nothing drawable yet (mesh or composite still preparing) or an
            // unsupported primitive: a later frame may emit it.
            Pending,
            // Deliberately not drawn in this view.
            Dropped
        };

        static bool viewStatsEnabled()
        {
            static const bool enabled = std::getenv("OPENMW_VULKAN_VIEW_STATS") != nullptr;
            return enabled;
        }

        LeafResult leaf(const LeafRequest& request, std::vector<Render::Draw>& draws)
        {
            const auto& leaf = *request.mLeaf;
            auto& cached = *request.mState;
            const auto* geometry = request.mGeometry;
            const auto* terrain = request.mTerrain;
            const auto* particleSystem = request.mParticles;
            auto* preparedMesh = request.mMesh;
            const bool sky = request.mSky;
            const auto& resolved = cached.mState;
            const bool shadowSolid = mShadowCasting && request.mShadowSolid && mSwitches.mSolidShadowCasters;
            try
            {
                if (!mShadowCasting && terrain && terrain->getCompositeMap())
                {
                    const auto record = mComposites.find(terrain->getCompositeMap().get());
                    if (record == mComposites.end() || (!record->second.mReady && record->second.mQueued != mSerial))
                        return LeafResult::Pending;
                }
                if (!shadowSolid && (cached.mDrawFrame != mSerial || cached.mStreamedDraw != mStreamMaterialTextures))
                {
                    prepareDraw(cached);
                    cached.mDrawFrame = mSerial;
                    cached.mStreamedDraw = mStreamMaterialTextures;
                    for (auto& resolvedPbr : cached.mPbrResolved)
                        resolvedPbr.mFrame = 0;
                }
                // Build the draw in its final place: one copy of the state's
                // prepared draw instead of a copy and a move of ~700 bytes.
                // Nothing else appends to `draws` during this call, so the
                // reference stays valid; a leaf that emits nothing removes it.
                struct Emit
                {
                    std::vector<Render::Draw>& mDraws;
                    bool mKeep = false;
                    ~Emit()
                    {
                        if (!mKeep)
                            mDraws.pop_back();
                    }
                };
                if (shadowSolid)
                    draws.emplace_back(); // Minimal depth-only caster draw.
                else
                    draws.emplace_back(cached.mDraw);
                auto& draw = draws.back();
                Emit emit{ draws };
                draw.mTerrainLayer = terrain != nullptr;
                draw.mCraggy |= terrain != nullptr;
                if (mCategoryTimings || viewStatsEnabled())
                    draw.mCategory = terrain ? Render::DrawCategory::Terrain
                        : particleSystem     ? Render::DrawCategory::Particles
                        : request.mRig       ? Render::DrawCategory::Actor
                        : request.mStatic    ? Render::DrawCategory::Static
                                             : Render::DrawCategory::Object;
                const unsigned uvUnit
                    = shadowSolid ? materialTextures(cached).mDiffuse.value_or(0) : cached.mUVUnit;
                const bool water = draw.mWater;
                if (mClipPlane && (resolved.getMode(GL_CLIP_PLANE0) & osg::StateAttribute::ON))
                {
                    draw.mClipPlane = *mClipPlane;
                    draw.mClip = true;
                }
                bool fume = false;
                const bool instanced = !particleSystem && RenderAssets::OsgImporter::instanceCount(*geometry) != 0;
                if (instanced)
                {
                    // Groundcover casts no shadows, as in OpenGL, where it is
                    // outside every shadow casting mask.
                    if (mShadowCasting || mPointShadowCapture || sky)
                        return LeafResult::Dropped;
                    if (!backend().deviceInfo().mInstancing)
                        throw std::invalid_argument("This Vulkan device cannot draw instanced groundcover");
                    auto& planned
                        = preparedMesh && preparedMesh->mSource.get() == geometry && preparedMesh->mPreparedUV == uvUnit
                        ? *preparedMesh
                        : planMesh(*geometry, uvUnit);
                    draw.mMesh = mesh(planned);
                    if (draw.mMesh)
                        draw.mInstances = instances(planned, *geometry);
                    if (!draw.mInstances)
                        return LeafResult::Pending;
                }
                else if (particleSystem)
                    fume = particles(*particleSystem, leaf, draw,
                        mShadowCasting || sky ? EffectKind::Unknown : cached.mEffectKind,
                        mShadowCasting || sky ? MagicForm::Texture : cached.mMagicForm);
                else if (const auto skinned = request.mRig
                        ? mSkinning->mesh(static_cast<const SceneUtil::RigGeometry::RenderGeometry&>(*geometry), uvUnit)
                        : Render::MeshHandle{})
                    draw.mMesh = skinned;
                else if (preparedMesh && preparedMesh->mSource.get() == geometry && preparedMesh->mPreparedUV == uvUnit)
                    draw.mMesh = mesh(*preparedMesh);
                else
                    draw.mMesh = mesh(*geometry, uvUnit);
                if (!draw.mMesh)
                    return LeafResult::Pending;
                if (shadowSolid)
                {
                    solidCaster(draw, draw.mMesh, *leaf._modelview, leaf, cached, cached.mShadowDoubleSided,
                        cached.mShadowFlipWinding);
                    emit.mKeep = true;
                    return LeafResult::Emitted;
                }
                // OSG uses row vectors. Transposing its product is exactly the
                // column-major matrix consumed by the native vertex pipeline.
                const auto& transforms = transform(leaf, resolved);
                const auto& projection = transforms.mProjection;
                if (water)
                    draw.mWaterProjection = transforms.mDepthProjection;
                if (mProjectionOutput && !mProjectionOutput->has_value() && !sky)
                {
                    // The native effect API uses reverse, zero-to-one depth.
                    *mProjectionOutput = projection;
                }
                else if (mProjectionOutput && sky)
                    mSkyProjection = projection;
                draw.mClipFromModel = particleSystem ? matrix(transforms.mJitteredProjection) : transforms.mClip;
                draw.mViewFromModel = particleSystem ? Render::IdentityMatrix : transforms.mView;
                draw.mNormalFromModel = transforms.mNormal;
                draw.mDepthProjection = transforms.mDepthProjection;
                if (transforms.mInvertible)
                {
                    if (geometry && geometry->getNormalArray() && !sky && !water)
                    {
                        // Clustered views shade from the frame-wide light list.
                        if (!cached.mLightsPrepared && !mClusteredView)
                        {
                            cached.mLights = lights(resolved);
                            cached.mLightsPrepared = true;
                        }
                        draw.mLights = mClusteredView ? nullptr : cached.mLights;
                        draw.mLighting
                            = RenderAssets::nativeUniform(resolved, NativeUniform::SunDiffuse) || draw.mLights;
                    }
                }
                if (instanced)
                {
                    draw.mGroundcover = groundcoverState(resolved);
                    // Model to world, for wind and trampling by world position.
                    // OSG uses row vectors: its columns are our rows.
                    if (const auto* worldFromView = groundcoverWorldFromView())
                    {
                        const osg::Matrixd world = *leaf._modelview * *worldFromView;
                        for (unsigned row = 0; row < 3; ++row)
                            for (unsigned column = 0; column < 4; ++column)
                                draw.mWorldFromModel[row * 4 + column] = static_cast<float>(world(column, row));
                    }
                    if (!Settings::groundcover().mPointLighting)
                    {
                        draw.mLights.reset();
                        draw.mClusteredLights = false;
                    }
                }
                if (geometry && typeid(*geometry) == typeid(SceneUtil::SpellVolume))
                    if (mShadowCasting || sky
                        || !spellDraw(draw, static_cast<const SceneUtil::SpellVolume&>(*geometry), *leaf._modelview))
                        return LeafResult::Dropped;
                if (mPbrActive && !mShadowCasting && !particleSystem && geometry && draw.mLighting
                    && (draw.mTerrainLayer || draw.mBlend == Render::BlendMode::Opaque
                        || draw.mBlend == Render::BlendMode::Alpha))
                {
                    const auto& inputs = pbrInputs(cached);
                    if (inputs.hasInputs())
                        resolvePbr(draw, cached, inputs, uvUnit, *geometry);
                    if (terrain && terrain->getCompositeMap())
                        if (const auto record = mComposites.find(terrain->getCompositeMap().get());
                            record != mComposites.end() && (record->second.mPbrReady
                                || (record->second.mQueued == mSerial && record->second.mPreparedPbrFrame == mSerial)))
                            for (unsigned i = 0; i < record->second.mPbrTextures.size(); ++i)
                                if (const auto& image = record->second.mPbrTextures[i])
                                {
                                    draw.mPbrMaps[i * 2] = image->mHandle;
                                    if (i == 0)
                                        draw.mNormalXY = draw.mPbrBakedTerrain = true;
                                }
                    // wareya's model shades every lit surface per pixel, with
                    // roughness/AO estimated from albedo when no maps exist.
                    // Groundcover stays vertex-lit unless it has maps, as in
                    // OpenGL (legacy grass is authored for vertex lighting):
                    // per-pixel shading of dense grass costs several times more.
                    draw.mPbr = !instanced || draw.mTerrainSpecularAlpha || draw.mRoughness >= 0
                        || draw.mMetalness > 0
                        || std::any_of(draw.mPbrMaps.begin(), draw.mPbrMaps.end(),
                            [](auto map) { return static_cast<bool>(map); });
                }
                if (request.mTerrainBlend && mPbrActive && !mShadowCasting && !water && draw.mLighting
                    && draw.mBlend == Render::BlendMode::Opaque && draw.mDepthWrite)
                {
                    draw.mTerrainBlend = true;
                    draw.mPbr = true;
                }
                if (particleSystem)
                {
                    draw.mDoubleSided = true;
                    draw.mLighting = false;
                    draw.mDepthWrite = false;
                    draw.mVertexColorMode = 4;
                    draw.mUseVertexColor = true;
                    const bool flame = Settings::shaders().mVulkanFlames
                        && (cached.mEffectKind == EffectKind::Spark
                            || (cached.mEffectKind == EffectKind::Flame
                                // The red candles of the Sixth House are blended by their alpha.
                                && (draw.mBlend == Render::BlendMode::Additive
                                    || draw.mBlend == Render::BlendMode::Alpha)));
                    const bool smoke = cached.mEffectKind == EffectKind::Smoke && Settings::shaders().mVulkanSmoke;
                    if ((flame || smoke) && !mShadowCasting && !sky)
                    {
                        draw.mParticleStyle
                            = flame ? Render::Draw::ParticleStyle::Flame : Render::Draw::ParticleStyle::Smoke;
                        draw.mUVTransform = draw.mMaskUVTransform = draw.mUV2Transform = { 1, 0, 0, 0, 1, 0 };
                        draw.mEmission = { static_cast<float>(std::fmod(mFrame.mSimulationTime, 3600.0)), 0, 0, 1 };
                        draw.mSoftParticles = true;
                        draw.mBlend = flame ? Render::BlendMode::PremultipliedAlpha : Render::BlendMode::Alpha;
                        draw.mMaskTexture = mAirNoise;
                        // Light falls on smoke (basic.vert).
                        draw.mLighting = smoke;
                        if (smoke)
                        {
                            // The cut the picture needed would show as an outline.
                            draw.mAlphaCompare = Render::AlphaCompare::Always;
                            draw.mAlphaCutoff = 0;
                        }
                    }
                }
                if (!mShadowCasting && !sky && !water && !particleSystem && geometry)
                    resolveSecondaryMaps(draw, cached, *geometry, uvUnit);
                if (cached.mMagicForm != MagicForm::Texture && !mShadowCasting && !sky && !water
                    && !request.mDistortion && draw.mParticleStyle == Render::Draw::ParticleStyle::Texture
                    && Settings::shaders().mVulkanMagic)
                    magicDraw(draw, cached.mMagicForm, particleSystem ? nullptr : geometry, uvUnit, fume);
                draw.mSky = sky;
                draw.mShadows.reset();
                if (!mShadowCasting && !sky && !water && !particleSystem && draw.mLighting)
                {
                    if (!cached.mShadowsPrepared)
                    {
                        cached.mDraw.mShadows = shadows(resolved);
                        cached.mShadowsPrepared = true;
                    }
                    draw.mShadows = cached.mDraw.mShadows;
                    if (draw.mShadows && draw.mShadows->mMaximumDistance > 0)
                    {
                        // Receiver geometry wholly beyond the fade range uses
                        // the unshadowed variant, without shadow varyings/work.
                        const auto& bound = culledBound(*geometry, request.mRig);
                        const auto& view = *leaf._modelview;
                        const auto center = osg::Vec3d(bound.center()) * view;
                        const double radius = bound.radius()
                            * std::sqrt(view(0, 2) * view(0, 2) + view(1, 2) * view(1, 2) + view(2, 2) * view(2, 2));
                        if (bound.valid() && -center.z() - radius >= draw.mShadows->mMaximumDistance)
                            draw.mShadows.reset();
                    }
                }
                if (sky)
                {
                    draw.mDepthWrite = false;
                    draw.mFogEnd = 0;
                    draw.mLighting = false;
                    if (const auto* pass = RenderAssets::nativeUniform(resolved, NativeUniform::Pass))
                        pass->get(draw.mSkyPass);
                    if (draw.mSkyPass == 5)
                        return LeafResult::Dropped; // An occlusion query proxy has no visible color.
                    // The physical sky draws its own clouds, stars, sun, glare
                    // and moons in the atmosphere pass. That pass is opaque
                    // and leaves how much of the sky the clouds close in the
                    // scene's alpha, for glowflare.omwfx.
                    if (mPhysicalSky)
                    {
                        if (draw.mSkyPass != 0)
                            return LeafResult::Dropped;
                        draw.mBlend = Render::BlendMode::Opaque;
                        // Drawn after the solid world (skyBehindWorld).
                        draw.mDepthTest = true;
                        draw.mDepthCompare = Render::AlphaCompare::LessEqual;
                    }
                    if (const auto* opacity = RenderAssets::nativeUniform(resolved, NativeUniform::Opacity))
                        opacity->get(draw.mOpacity);
                    const auto skyVector = [&](NativeUniform name, std::array<float, 4>& output) {
                        if (const auto* uniform = resolved.getUniform(name))
                        {
                            osg::Vec4f value;
                            if (uniform->get(value))
                                std::copy_n(value.ptr(), 4, output.begin());
                        }
                    };
                    skyVector(NativeUniform::DiffuseColor, draw.mDiffuse);
                    skyVector(NativeUniform::MoonBlend, draw.mEmission);
                    skyVector(NativeUniform::AtmosphereFade, draw.mAmbient);
                    if (draw.mSkyPass == 3)
                        if (const auto unit = RenderAssets::textureUnit(resolved, "maskMap"))
                            draw.mMaskTexture
                                = texture(dynamic_cast<const osg::Texture2D*>(
                                              resolved.getTextureAttribute(*unit, osg::StateAttribute::TEXTURE)),
                                    false);
                }
                if (mShadowCasting)
                {
                    // Which casters test alpha follows OpenGL (SceneUtil::ShadowsBin
                    // and shadowcasting.frag), for sun cascades and point lights
                    // alike. A material's own alpha function always applies. A
                    // blended material also casts only where its alpha (diffuse
                    // map times material or vertex alpha, times fades) exceeds
                    // one half: masked foliage authored with blending, and
                    // translucent or fading objects. The shadows bin marks its
                    // blended casters with the alphaTestShadows uniform and
                    // turns their blending off; point-light casters keep the
                    // material's blend state. Solid casters test nothing.
                    bool alphaTest = draw.mBlend != Render::BlendMode::Opaque;
                    if (!alphaTest)
                        if (const auto* uniform = resolved.getUniform(NativeUniform::AlphaTestShadows))
                            uniform->get(alphaTest);
                    // The shadows bin drops casters that can never pass.
                    if (draw.mAlphaCompare == Render::AlphaCompare::Never)
                        return LeafResult::Dropped;
                    // Without per-vertex alpha, a blended material at or below
                    // half opacity fails the test everywhere.
                    if (alphaTest && !(draw.mUseVertexColor && draw.mVertexColorMode == 2)
                        && draw.mDiffuse[3] * draw.mTint[3] <= 0.5f)
                        return LeafResult::Dropped;
                    draw.mShadowCasting = true;
                    draw.mDepthBiasConstant = Settings::shadows().mPolygonOffsetUnits;
                    draw.mDepthBiasSlope = Settings::shadows().mPolygonOffsetFactor;
                    draw.mLighting = false;
                    draw.mLights.reset();
                    draw.mShadows.reset();
                    draw.mSky = draw.mWater = draw.mDistortion = false;
                    draw.mDepthTest = draw.mDepthWrite = true;
                    draw.mDepthCompare = Render::AlphaCompare::LessEqual;
                    draw.mBlend = Render::BlendMode::Opaque;
                    draw.mFogEnd = 0;
                    draw.mShadowAlphaTest = alphaTest;
                    draw.mLegacyMaps = {};
                    draw.mLegacyUVChannels = {};
                    draw.mPbrUVChannels = {};
                }
                if (mDepthReplay && request.mDepthSorted && !mShadowCasting && !request.mDistortion && !sky && !water
                    && !particleSystem && !draw.mInstances && draw.mDiffuse[3] >= 0.5f
                    // The box of a spell would hide the world behind it from the culling.
                    && draw.mParticleStyle == Render::Draw::ParticleStyle::Texture
                    && leaf.getDrawable()->getNodeMask() != Mask_ParticleSystem
                    && (draw.mBlend != Render::BlendMode::Opaque
                        || draw.mAlphaCompare != Render::AlphaCompare::Always || !draw.mDepthWrite))
                {
                    // OpenGL's transparent depth postpass: replay alpha-clipped
                    // transparent geometry into the scene depth read by post
                    // effects, without touching colour or ordering. The shadow
                    // material's fragment stage already clips at 0.5 and writes
                    // no colour; it reads the draw's diffuse map and alpha.
                    Render::Draw replay = draw;
                    replay.mEffectDepthReplay = true;
                    replay.mShadowCasting = true;
                    replay.mShadowAlphaTest = true;
                    replay.mAlphaCompare = Render::AlphaCompare::Always;
                    replay.mAlphaCutoff = 0;
                    replay.mBlend = Render::BlendMode::Opaque;
                    replay.mDepthTest = true;
                    replay.mDepthWrite = true;
                    replay.mDepthCompare = Render::AlphaCompare::LessEqual;
                    replay.mDepthBiasConstant = 0;
                    replay.mDepthBiasSlope = 0;
                    replay.mClearDepthBefore = false;
                    replay.mTerrainBlend = false;
                    replay.mTerrainLayer = false;
                    replay.mPbr = false;
                    replay.mPbrBake = Render::Draw::PbrBake::None;
                    replay.mLighting = false;
                    replay.mLights.reset();
                    replay.mShadows.reset();
                    replay.mSky = replay.mWater = replay.mDistortion = false;
                    replay.mInstances = {};
                    replay.mGroundcover.reset();
                    replay.mMaskTexture = {};
                    replay.mLegacyMaps = {};
                    replay.mLegacyUVChannels = {};
                    replay.mPbrMaps = {};
                    replay.mPbrUVChannels = {};
                    replay.mFogEnd = 0;
                    mDepthReplay->push_back(std::move(replay));
                }
                if (mBloomOutput && !sky && !water && !terrain && !instanced && !request.mDistortion && !cached.mUnlit)
                    bloomSource(draw, cached.mEffectKind, particleSystem != nullptr);
                emit.mKeep = true;
                if (cached.mShimmer[3] > 0 && !mShadowCasting && !sky && !water && !terrain && !instanced
                    && !particleSystem && geometry && !request.mDistortion && draw.mDepthTest)
                {
                    if (draw.mPbr && draw.mLighting && cached.mShimmer[3] >= 2 && Settings::shaders().mVulkanMagic)
                    {
                        // Worked into its surface.
                        const auto byte = [&](unsigned i) {
                            return static_cast<unsigned>(std::lround(std::clamp(cached.mShimmer[i], 0.f, 1.f) * 255));
                        };
                        draw.mParticleStyle = Render::Draw::ParticleStyle::Enchantment;
                        draw.mEnchantment = { static_cast<float>(std::fmod(mFrame.mSimulationTime, 3600.0)),
                            cached.mShimmer[3] - 2 + (request.mRig ? 16.f : 0.f),
                            static_cast<float>(byte(0) | byte(1) << 8 | byte(2) << 16) };
                        if (mBloomOutput)
                        {
                            Render::Draw glow(draw);
                            glow.mEmissiveMult = 16; // bloom.glsl: not laid over it.
                            bloomSource(glow, EffectKind::Unknown, false);
                        }
                    }
                    else
                        shimmer(Render::Draw(draw), cached, draws);
                }
                return LeafResult::Emitted;
            }
            catch (const std::invalid_argument& error)
            {
                // Unsupported diagnostic primitives must not abort a loaded
                // game. Record each reason once, without spamming every frame.
                if (mWarnings.insert(error.what()).second)
                    Log(Debug::Warning) << "Vulkan geometry: " << error.what();
            }
            return LeafResult::Pending;
        }

        // Draws the thing once more, only what shimmers over it.
        void shimmer(Render::Draw over, const State& cached, std::vector<Render::Draw>& draws)
        {
            const bool own = cached.mShimmer[3] >= 2 && Settings::shaders().mVulkanMagic;
            if (!own && !cached.mShimmerTexture)
                return;
            const bool solid = over.mBlend == Render::BlendMode::Opaque
                && over.mAlphaCompare == Render::AlphaCompare::Always;
            over.mParticleStyle = Render::Draw::ParticleStyle::Enchantment;
            over.mMaskTexture = own ? mAirNoise : cached.mShimmerTexture;
            over.mBlend = Render::BlendMode::PremultipliedAlpha;
            over.mAlphaCompare = Render::AlphaCompare::Always;
            over.mAlphaCutoff = 0;
            over.mDepthWrite = over.mLighting = over.mUseVertexColor = false;
            over.mDepthCompare = Render::AlphaCompare::LessEqual;
            over.mVertexColorMode = 0;
            over.mPbr = over.mTerrainBlend = over.mClusteredLights = over.mSoftParticles = false;
            over.mClearDepthBefore = false;
            over.mLights.reset();
            over.mShadows.reset();
            over.mLegacyMaps = {};
            over.mLegacyUVChannels = {};
            over.mPbrMaps = {};
            over.mPbrUVChannels = {};
            over.mTint = { 1, 1, 1, 1 };
            over.mDiffuse = { cached.mShimmer[0], cached.mShimmer[1], cached.mShimmer[2], solid ? 1.f : 0.5f };
            over.mEmission = { static_cast<float>(std::fmod(mFrame.mSimulationTime, 3600.0)), 0, 0, 1 };
            over.mEmissiveMult = own ? cached.mShimmer[3] - 2 : 15;
            if (mBloomOutput && own)
                bloomSource(over, EffectKind::Unknown, false);
            draws.push_back(std::move(over));
        }

        // False once it is over.
        bool spellDraw(Render::Draw& draw, const SceneUtil::SpellVolume& spell, const osg::Matrixd& viewFromModel)
        {
            const double now = mFrame.mSimulationTime, start = spell.getStart() < 0 ? now : spell.getStart();
            const auto& look = spell.getLook();
            double age = std::max(0.0, now - start), gone = 0;
            const bool lasting = spell.getDuration() <= 0;
            if (!lasting)
                gone = age / spell.getDuration();
            else if (look.mPhase != SceneUtil::SpellVolume::Phase::Shield
                && look.mPhase != SceneUtil::SpellVolume::Phase::Bolt)
            {
                // Lasting ones begin anew.
                age = std::fmod(age, 2.2);
                gone = age / 2.2;
            }
            const auto modelFromView = osg::Matrixd::inverse(viewFromModel);
            if (gone >= 1 || !modelFromView.valid())
                return false;
            const osg::Vec3d eye = modelFromView.getTrans();
            draw.mParticleStyle = Render::Draw::ParticleStyle::Volume;
            draw.mMaskTexture = mAirNoise;
            draw.mBlend = Render::BlendMode::PremultipliedAlpha;
            draw.mSoftParticles = true;
            draw.mLighting = draw.mUseVertexColor = false;
            draw.mVertexColorMode = 0;
            draw.mLights.reset();
            draw.mShadows.reset();
            draw.mAlphaCompare = Render::AlphaCompare::Always;
            // The shader ends its rays where the scene begins.
            draw.mDepthTest = draw.mDepthWrite = draw.mDoubleSided = false;
            draw.mDiffuse = { look.mHue[0], look.mHue[1], look.mHue[2],
                spell.getStrength() * static_cast<float>(lasting ? std::min(1.0, (now - start) * 3) : 1.0) };
            // Filth has no light of its own: that of the scene instead of a hue.
            if (look.mSchool == SceneUtil::SpellVolume::School::Poison
                && look.mPhase != SceneUtil::SpellVolume::Phase::Shield)
                for (unsigned i = 0; i < 3; ++i)
                    draw.mDiffuse[i] = std::clamp(draw.mSunAmbient[i] + 0.45f * draw.mSunDiffuse[i], 0.22f, 1.1f);
            draw.mAmbient = { static_cast<float>(eye.x()), static_cast<float>(eye.y()), static_cast<float>(eye.z()),
                0 };
            const float own
                = 0.02f + 0.95f * static_cast<float>((reinterpret_cast<std::uintptr_t>(&spell) >> 5) % 1021) / 1021;
            draw.mEmission = { static_cast<float>(std::fmod(now, 600.0)), static_cast<float>(age),
                static_cast<float>(gone), 1 };
            draw.mEmissiveMult
                = static_cast<float>(static_cast<unsigned>(look.mSchool) * 8 + static_cast<unsigned>(look.mPhase)) + own;
            return true;
        }

        // Whatever emits light is drawn again into the bloom's own image.
        void bloomSource(const Render::Draw& draw, EffectKind kind, bool particles)
        {
            if (draw.mParticleStyle == Render::Draw::ParticleStyle::Smoke)
            {
                // No light of its own; but the upscaler must know where it is.
                if (!mUpscaleActive)
                    return;
                auto& smoke = mSmokeOutput->emplace_back(draw);
                smoke.mBloom = Render::Draw::Bloom::Source;
                smoke.mSoftParticles = smoke.mClip = smoke.mClearDepthBefore = false;
                smoke.mShadows.reset();
                smoke.mDepthTest = smoke.mDepthWrite = false;
                smoke.mBlend = Render::BlendMode::PremultipliedAlpha;
                return;
            }
            if (Settings::shaders().mVulkanBloom <= 0)
                return;
            const bool map = !particles && (draw.mLegacyMaps[3] || (draw.mPbr && draw.mPbrMaps[3]));
            // Materials that shine at full strength: lantern paper, lit windows,
            // lava. Many ordinary ones are only brightened a little.
            const bool shining = !particles && draw.mLighting && draw.mVertexColorMode != 1
                && std::max({ draw.mEmission[0], draw.mEmission[1], draw.mEmission[2] }) * draw.mEmissiveMult >= 0.9f;
            const bool named = kind != EffectKind::Unknown && kind != EffectKind::Smoke && kind != EffectKind::FireAsh
                && (particles || draw.mBlend == Render::BlendMode::Additive);
            const bool magic = draw.mParticleStyle > Render::Draw::ParticleStyle::Smoke;
            if (!map && !shining && !named && !magic)
                return;
            auto& source = mBloomOutput->emplace_back(draw);
            source.mBloom = Render::Draw::Bloom::Source;
            // Dark and detail maps shape the light of the surface itself: the
            // windows of Glow in the Dahrk are a plain gradient without theirs.
            if (map)
            {
                source.mLegacyMaps = {};
                source.mLegacyUVChannels = {};
                const bool pbr = draw.mPbr && draw.mPbrMaps[3];
                source.mLegacyMaps[3] = pbr ? draw.mPbrMaps[3] : draw.mLegacyMaps[3];
                source.mLegacyUVChannels[3] = pbr ? draw.mPbrUVChannels[3] : draw.mLegacyUVChannels[3];
            }
            else if (shining)
            {
                // Less than full, or the paper of a lantern washes out.
                constexpr float part = 0.55f;
                source.mDiffuse = { part * draw.mEmission[0], part * draw.mEmission[1], part * draw.mEmission[2],
                    draw.mDiffuse[3] };
                source.mUseVertexColor = false;
            }
            // The alpha of a solid surface may hold anything.
            if (!particles && draw.mBlend == Render::BlendMode::Opaque)
                source.mTint[3] = 64;
            source.mPbrMaps = {};
            source.mPbrUVChannels = {};
            if (draw.mParticleStyle == Render::Draw::ParticleStyle::Texture)
                source.mMaskTexture = {}; // Else the noise its shape is made of.
            source.mPbr = source.mLighting = source.mTerrainBlend = source.mSoftParticles = false;
            source.mLights.reset();
            source.mShadows.reset();
            source.mClip = source.mClearDepthBefore = false;
            // The shader looks at the scene's depth; the image has none.
            source.mDepthTest = source.mDepthWrite = false;
            source.mBlend = draw.mParticleStyle != Render::Draw::ParticleStyle::Texture
                    && draw.mBlend == Render::BlendMode::PremultipliedAlpha
                ? Render::BlendMode::PremultipliedAlpha
                : Render::BlendMode::Additive;
            source.mAlphaCompare = Render::AlphaCompare::Always;
        }

        // The drawable's bound as its cull saw it. A rig's is rewritten by
        // the simulation's update traversal; its render geometry holds the
        // copy that belongs to the frame.
        static const osg::BoundingSphere& culledBound(const osg::Geometry& geometry, bool rig)
        {
            return rig ? static_cast<const SceneUtil::RigGeometry::RenderGeometry&>(geometry).getCullBound()
                       : geometry.getBound();
        }

        struct DrawPlan
        {
            std::vector<LeafRequest> mLeaves;
            Render::DrawRanges mRanges;
            void clear()
            {
                mLeaves.clear();
                mRanges.clear();
            }
        };

        void queueBlock(const RestingBlock& block, const osgUtil::RenderLeaf& leaf, DrawPlan& plan)
        {
            auto& slot = mBlockCasters[&block];
            if (!slot)
                slot = std::make_unique<BlockCasters>(backend(), block);
            if (!slot->mHandle && slot->mPlanned != mSerial)
            {
                slot->mPlanned = mSerial;
                slot->mMeshes.clear();
                for (const auto& member : block.members())
                    slot->mMeshes.push_back(&planMesh(*member.mGeometry, 0));
            }
            LeafRequest request{};
            request.mLeaf = &leaf;
            request.mState = &state(leaf._parent);
            request.mBlock = slot.get();
            // Its only effect on it: the faces that cast.
            request.mShadowSolid = shadowCasterSolid(*request.mState);
            Render::reserveFor(plan.mLeaves, plan.mLeaves.size() + 1);
            plan.mLeaves.push_back(request);
        }

        void blockCasters(const LeafRequest& request, std::vector<Render::Draw>& draws)
        {
            auto& block = *request.mBlock;
            const auto& members = block.mBlock->members();
            auto& cached = *request.mState;
            const auto& leaf = *request.mLeaf;
            const bool doubleSided = !request.mShadowSolid || cached.mShadowDoubleSided;
            const bool flip = request.mShadowSolid && cached.mShadowFlipWinding;
            if (!block.mHandle)
            {
                bool complete = true;
                std::vector<Render::Caster> casters;
                for (std::size_t i = 0; i < members.size(); ++i)
                {
                    auto& planned = *block.mMeshes[i];
                    Render::Caster caster;
                    try
                    {
                        caster.mMesh = mesh(planned);
                    }
                    catch (const std::invalid_argument&)
                    {
                        // Its geometry cannot be drawn, here or anywhere.
                        continue;
                    }
                    if (!caster.mMesh)
                    {
                        complete = complete && planned.mRejectedRevision == planned.mPreparedRevision;
                        continue;
                    }
                    const auto& member = members[i];
                    for (unsigned row = 0; row < 3; ++row)
                        for (unsigned column = 0; column < 4; ++column)
                            caster.mPlace[row * 4 + column] = static_cast<float>(member.mPlace(column, row));
                    caster.mBound = { member.mBound.center().x(), member.mBound.center().y(),
                        member.mBound.center().z(), member.mBound.radius() };
                    caster.mDoubleSided = doubleSided;
                    caster.mFlipWinding = flip;
                    casters.push_back(caster);
                }
                if (casters.empty())
                    return;
                if (complete)
                {
                    block.mHandle = backend().createCasters(casters);
                    block.mAnyMesh = casters.front().mMesh;
                    for (const auto* planned : block.mMeshes)
                        block.mStorage.push_back(planned->mStorage);
                    block.mMeshes = {};
                    ++mMeshChanges;
                }
                else
                {
                    for (std::size_t i = 0; i < members.size(); ++i)
                        if (block.mMeshes[i]->mCheckedFrame == mSerial && block.mMeshes[i]->mCheckedHandle)
                            solidCaster(draws.emplace_back(), block.mMeshes[i]->mCheckedHandle,
                                members[i].mPlace * *leaf._modelview, leaf, cached, doubleSided, flip);
                    return;
                }
            }
            auto& draw = draws.emplace_back();
            solidCaster(draw, block.mAnyMesh, *leaf._modelview, leaf, cached, doubleSided, flip);
            draw.mCasters = block.mHandle;
            draw.mCasterMinimum = static_cast<float>(mSmallCasterPixels / mShadowMapPixels);
        }

        // Only the clip matrix is read by the vertex-only shadow pipeline; no
        // material, inverse or normal matrices, or textures for solid casters.
        void solidCaster(Render::Draw& draw, Render::MeshHandle mesh, const osg::Matrixd& modelView,
            const osgUtil::RenderLeaf& leaf, State& cached, bool doubleSided, bool flip)
        {
            const ProjectionKey projectionKey{ leaf._projection.get(),
                cached.mState.getUniform(NativeUniform::ProjectionMatrix), true, false };
            const auto& shadowProjection = projection(leaf, cached.mState, projectionKey);
            draw.mMesh = mesh;
            draw.mClipFromModel = matrix(modelView * shadowProjection.mJittered);
            draw.mViewFromModel = matrix(modelView);
            draw.mDoubleSided = doubleSided;
            draw.mFlipWinding = flip;
            draw.mShadowCasting = true;
            draw.mDepthBiasConstant = Settings::shadows().mPolygonOffsetUnits;
            draw.mDepthBiasSlope = Settings::shadows().mPolygonOffsetFactor;
            draw.mLighting = false;
            draw.mLights.reset();
            draw.mShadows.reset();
            draw.mSky = draw.mWater = draw.mDistortion = false;
            draw.mDepthTest = draw.mDepthWrite = true;
            draw.mDepthCompare = Render::AlphaCompare::LessEqual;
            draw.mAlphaCompare = Render::AlphaCompare::Always;
            draw.mAlphaCutoff = 0;
            draw.mBlend = Render::BlendMode::Opaque;
            draw.mFogEnd = 0;
            draw.mShadowAlphaTest = false;
        }

        void queueLeaf(const osgUtil::RenderLeaf& leaf, DrawPlan& plan, bool sky, State* resolvedState = nullptr,
            bool depthSorted = false, const osg::Matrixd* pointWorld = nullptr, bool pointDynamic = false)
        {
            const auto* geometry = leaf.getDrawable()->asGeometry();
            const auto* particle = geometry ? nullptr : dynamic_cast<const osgParticle::ParticleSystem*>(leaf.getDrawable());
            if (!geometry && !particle && mShadowCasting && !mPointShadowCapture)
                if (const auto* block = exactCast<RestingBlock>(leaf.getDrawable()))
                    return queueBlock(*block, leaf, plan);
            if ((!geometry || !geometry->getVertexArray()) && !particle)
                return;
            State& cached = resolvedState ? *resolvedState : state(leaf._parent);
            const auto& resolved = cached.mState;
            if (!mShadowCasting && invisible(cached))
                return; // GL occlusion-query proxies have no visible output.
            const bool shadowSolid = mShadowCasting && !particle && !sky && shadowCasterSolid(cached);
            if (!shadowSolid)
            {
                auto& imagesPlanned = cached.mImagesPlannedFrame[mStreamMaterialTextures];
                if (imagesPlanned != mSerial)
                {
                    try
                    {
                        planMaterialImages(resolved, sky, &materialTextures(cached), mStreamMaterialTextures);
                    }
                    catch (const std::invalid_argument&)
                    {
                        // Preserve the owner-thread draw diagnostic.
                    }
                    imagesPlanned = mSerial;
                }
            }
            GpuMesh* mesh = nullptr;
            const auto* terrain = exactCast<Terrain::TerrainDrawable>(geometry);
            const auto* rig = exactCast<SceneUtil::RigGeometry::RenderGeometry>(geometry);
            // Before any decision not to draw the leaf: a rig that is culled
            // but never drawn must not go back to skinning on the CPU.
            const bool gpuSkinned = rig && mSkinning->handles(*rig);
            if (mShadowCasting && !mPointShadowCapture && geometry && !terrain && mSmallCasterPixels > 0
                && leaf._projection)
            {
                // Sun cascades: skip casters covering only a texel or two of
                // their map. The leaf holds the final (perspective-warped)
                // projection, so the estimate matches what would rasterize.
                const auto& bound = culledBound(*geometry, rig != nullptr);
                if (bound.valid())
                {
                    const auto& m = *leaf._modelview;
                    const auto& p = *leaf._projection;
                    const double scale = std::sqrt(m(0, 0) * m(0, 0) + m(0, 1) * m(0, 1) + m(0, 2) * m(0, 2));
                    const osg::Vec4d clip = osg::Vec4d(osg::Vec3d(bound.center()) * m, 1.0) * p;
                    const double w = std::abs(clip.w());
                    const double axis = std::sqrt(p(0, 0) * p(0, 0) + p(1, 0) * p(1, 0) + p(2, 0) * p(2, 0));
                    if (w > 1e-9 && bound.radius() * scale * axis / w * mShadowMapPixels < mSmallCasterPixels)
                        return;
                }
            }
            if (mPointShadowCapture)
            {
                // Terrain receives point shadows but rarely casts them; it is
                // traversed only to reach paged statics.
                if (terrain || particle)
                    return;
                // A light's own fixture (lantern, torch, candle) would enclose
                // and fully shadow it. Skip small casters around the light.
                const auto& bound = culledBound(*geometry, rig != nullptr);
                if (bound.valid())
                {
                    const auto& m = *leaf._modelview;
                    const double scale = std::sqrt(m(0, 0) * m(0, 0) + m(0, 1) * m(0, 1) + m(0, 2) * m(0, 2));
                    const double radius = bound.radius() * scale;
                    const auto center = osg::Vec3d(bound.center()) * m;
                    if (radius < 96 && center.length() < radius + 8)
                        return;
                }
            }
            if (geometry && !particle)
            {
                try
                {
                    if (terrain && !mShadowCasting)
                        planComposite(terrain->getCompositeMap());
                    if (mPbrEnabled && !mShadowCasting && !sky && !materialTextures(cached).mWater
                        && cached.mPbrFrame != mSerial && geometry->getNormalArray())
                        for (const auto* map : pbrInputs(cached).mMaps)
                            planTexture(map, mStreamMaterialTextures);
                    const auto uv = materialTextures(cached).mDiffuse.value_or(0);
                    // GPU-skinned rigs need no CPU vertex stream.
                    if (!gpuSkinned)
                        mesh = &planMesh(*geometry, uv);
                }
                catch (const std::invalid_argument&)
                {
                    // The ordinary leaf path publishes the existing diagnostic.
                }
            }
            Render::reserveFor(plan.mLeaves, plan.mLeaves.size() + 1);
            plan.mLeaves.push_back({ &leaf, geometry, terrain, particle, &cached, mesh, sky, mProjectionOutput != nullptr });
            plan.mLeaves.back().mRig = rig != nullptr;
            plan.mLeaves.back().mShadowSolid = shadowSolid;
            plan.mLeaves.back().mDepthSorted = depthSorted;
            plan.mLeaves.back().mTerrainBlend = mTerrainBlendCapture && geometry && !terrain && !particle && !sky
                && isStaticSurface(mesh, *geometry);
            plan.mLeaves.back().mStatic = (mCategoryTimings && !mShadowCasting || viewStatsEnabled()) && geometry
                && !terrain && !particle && !sky && isStaticSurface(mesh, *geometry);
            plan.mLeaves.back().mPointWorld = pointWorld;
            plan.mLeaves.back().mPointDynamic = pointDynamic;
        }

        // Sorted by the middle of their particles, a fire, its smoke and its
        // embers change places all the time, and the embers would go out and
        // light up again behind the others. They come after them.
        static void embersLast(DrawPlan& plan, std::size_t first)
        {
            const auto center = [](const LeafRequest& leaf) {
                return osg::Vec3d(leaf.mParticles->getBoundingBox().center()) * *leaf.mLeaf->_modelview;
            };
            auto& leaves = plan.mLeaves;
            for (std::size_t i = leaves.size(); i-- > first;)
            {
                if (!leaves[i].mParticles || leaves[i].mState->mEffectKind != EffectKind::Spark)
                    continue;
                const osg::Vec3d here = center(leaves[i]);
                std::size_t last = i;
                for (std::size_t j = i + 1; j < leaves.size(); ++j)
                    if (leaves[j].mParticles
                        && (leaves[j].mState->mEffectKind == EffectKind::Flame
                            || leaves[j].mState->mEffectKind == EffectKind::Smoke)
                        && (center(leaves[j]) - here).length2() < 200 * 200)
                        last = j;
                std::rotate(leaves.begin() + i, leaves.begin() + i + 1, leaves.begin() + last + 1);
            }
        }

        void bin(osgUtil::RenderBin& bin, DrawPlan& plan, bool parentSky = false, bool parentDepthSorted = false)
        {
            if (bin.getBinNum() == RenderBin_Distortion && mDistortionOutput)
            {
                auto* output = mDistortionOutput;
                mDistortionOutput = nullptr;
                auto* projection = mProjectionOutput;
                mProjectionOutput = nullptr;
                const auto begin = output->mLeaves.size();
                this->bin(bin, *output, parentSky, parentDepthSorted);
                for (std::size_t i = begin; i < output->mLeaves.size(); ++i)
                    output->mLeaves[i].mDistortion = true;
                mDistortionOutput = output;
                mProjectionOutput = projection;
                return;
            }
            auto* projection = mProjectionOutput;
            if (bin.getBinNum() == RenderBin_FirstPerson)
                mProjectionOutput = nullptr;
            const bool sky = parentSky || bin.getBinNum() == RenderBin_Sky;
            const bool depthSorted = parentDepthSorted || bin.getBinNum() == RenderBin_DepthSorted;
            const auto first = plan.mLeaves.size();
            auto next = bin.getRenderBinList().begin();
            for (; next != bin.getRenderBinList().end() && next->first < 0; ++next)
                this->bin(*next->second, plan, sky, depthSorted);
            const auto own = plan.mLeaves.size();
            for (const auto& entry : bin.getRenderLeafList())
                queueLeaf(*entry, plan, sky, nullptr, depthSorted);
            for (const auto& graph : bin.getStateGraphList())
            {
                if (!graph)
                    continue;
                // Leaves in one state graph share a resolved state.
                const osgUtil::StateGraph* stateGraph = nullptr;
                State* graphState = nullptr;
                for (const auto& entry : graph->_leaves)
                {
                    if (!entry)
                        continue;
                    if (stateGraph != entry->_parent)
                    {
                        graphState = &state(entry->_parent);
                        stateGraph = entry->_parent;
                    }
                    queueLeaf(*entry, plan, sky, graphState, depthSorted);
                }
            }
            if (depthSorted && !mShadowCasting && !sky)
                embersLast(plan, own);
            if (mTerrainBlendCapture && !sky && bin.getBinNum() == RenderBin_Default && plan.mLeaves.size() != own)
            {
                // Terrain blending samples complete terrain: draw the base
                // terrain passes, then the additive layer bins (1..8), then
                // blend-eligible statics, then the remaining opaque objects.
                const auto begin = plan.mLeaves.begin() + static_cast<std::ptrdiff_t>(own);
                const auto split = std::stable_partition(
                    begin, plan.mLeaves.end(), [](const LeafRequest& request) { return request.mTerrain != nullptr; });
                std::stable_partition(
                    split, plan.mLeaves.end(), [](const LeafRequest& request) { return request.mTerrainBlend; });
                // Terrain's first layer lives in a nested bin 0 (and shadow
                // receivers in ShadowsBin, also 0), which re-enters this path:
                // every level must own its deferred leaves, or the nested call
                // discards the outer level's statics.
                std::vector<LeafRequest> deferred(split, plan.mLeaves.end());
                plan.mLeaves.erase(split, plan.mLeaves.end());
                for (; next != bin.getRenderBinList().end() && next->first < RenderBin_OpaqueResolve; ++next)
                    this->bin(*next->second, plan, sky, depthSorted);
                Render::reserveFor(plan.mLeaves, plan.mLeaves.size() + deferred.size());
                plan.mLeaves.insert(plan.mLeaves.end(), deferred.begin(), deferred.end());
            }
            for (; next != bin.getRenderBinList().end(); ++next)
                this->bin(*next->second, plan, sky, depthSorted);
            if (!mShadowCasting && bin.getBinNum() == RenderBin_FirstPerson && plan.mLeaves.size() != first)
            {
                plan.mRanges.clearDepth(first, plan.mLeaves.size());
                for (auto i = first; i < plan.mLeaves.size(); ++i)
                    plan.mLeaves[i].mHands = true;
            }
            mProjectionOutput = projection;
        }

        struct CapturedView
        {
            std::vector<Render::Draw> mDraws;
            std::vector<Render::Draw> mDistortion;
            // Depth-only replay draws for post-processing depth (window view).
            std::vector<Render::Draw> mDepthReplay;
            // What emits light in the window view (bloomSource).
            std::vector<Render::Draw> mBloom;
            std::vector<Render::Draw> mSmoke; // For the upscaler (appendSmokeMap).
            // Where in them those of the hands in first person begin.
            std::optional<std::size_t> mBloomHands;
            DrawPlan mScenePlan, mDistortionPlan;
            const osgUtil::RenderStage* mStage = nullptr;
            std::optional<std::array<float, 4>> mClip;
            std::optional<osg::Matrixd> mProjection;
            Render::TextureHandle mTarget;
            std::array<float, 4> mColor{};
            std::array<std::uint32_t, 4> mViewport{};
            bool mClear = true;
            bool mReversedDepth = true;
            // The map of what the rain reaches (RainOcclusion).
            bool mRainCover = false;
            // Any map of the world from above (OverheadMap).
            bool mOverhead = false;
            bool mPbrComposite = false;
            bool mStreamTextures = false;
            bool mWindow = false;
            // The water reflection camera's view (diagnostics; the stage and
            // its camera are not dereferenced after the frame's cull).
            bool mReflection = false;
            // GPU timing label for views that are not the window scene.
            const char* mLabel = "";
            Render::SceneEnvironment mEnvironment;
        };

        // Every world view (interiors and previews too) gets the view-space up
        // axis and the per-frame shading features; shadow views get neither.
        void decorateEnvironment(
            Render::SceneEnvironment& environment, osgUtil::RenderStage& stage, bool window, bool sky) const
        {
            const auto* viewMatrix = stage.getInitialViewMatrix();
            if (!viewMatrix)
                return;
            osg::Vec3d up = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), *viewMatrix);
            if (!(up.normalize() > 1e-12))
                return;
            environment.mViewUp = { static_cast<float>(up.x()), static_cast<float>(up.y()),
                static_cast<float>(up.z()), mTerrainBlendDistance };
            environment.mFeatures[0]
                = mFrameFeatures | (window && mTerrainBlendActive ? Render::SceneFeature::TerrainBlending : 0u);
            if (sky && mPhysicalSky)
            {
                // The world east and north axes in view space: the sky shading
                // turns view rays back into world directions with them.
                const auto axis = [&](const osg::Vec3d& world) {
                    osg::Vec3d view = osg::Matrixd::transform3x3(world, *viewMatrix);
                    view.normalize();
                    return std::array<double, 3>{ view.x(), view.y(), view.z() };
                };
                environment.mFeatures[0] |= Render::SceneFeature::PhysicalSky;
                const auto heading = Render::packHeading(
                    environment.mViewUp, axis(osg::Vec3d(1, 0, 0)), axis(osg::Vec3d(0, 1, 0)));
                environment.mFeatures[2] = heading[0];
                environment.mFeatures[3] = heading[1];
            }
        }

        // VAIO's per-weather tables (index: ESM weather id), as in its omwfx.
        static float skyWeatherBlend(const std::array<float, 10>& table, int current, int next, float transition)
        {
            const float value = table[std::clamp(current, 0, 9)];
            return next >= 0 ? value + (table[std::clamp(next, 0, 9)] - value) * transition : value;
        }

        osg::ref_ptr<osg::Texture2D> loadSkyTexture(std::string_view path, bool nearest)
        {
            auto* images = MWBase::Environment::get().getResourceSystem()->getImageManager();
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(images->getImage(VFS::Path::Normalized(path)));
            texture->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
            texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
            const auto filter = nearest ? osg::Texture::NEAREST : osg::Texture::LINEAR;
            texture->setFilter(osg::Texture::MIN_FILTER, filter);
            texture->setFilter(osg::Texture::MAG_FILTER, filter);
            texture->setResizeNonPowerOfTwoHint(false);
            return texture;
        }

        // The physical sky's clouds (skyclouds.glsl) for the weather and the
        // hour. Everything follows the game's clock, so the sky is the same
        // whenever the same moment is shown. blend: a per-weather table's value
        // for this frame (index: ESM weather id).
        template <class Blend>
        static void placeClouds(
            Render::PhysicalSkyFrame& frame, const Blend& blend, const osg::Vec4f& fogColor, const osg::Vec4f& sunColor)
        {
            using Table = std::array<float, 10>;
            // Clear, cloudy, foggy, overcast, rain, thunder, ash, blight, snow, blizzard.
            static constexpr Table heaps{ 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
            static constexpr Table overcast{ 0, 0, 1, 1, 0, 0, 0, 0, 1, 0 };
            static constexpr Table storm{ 0, 0, 0, 0, 1, 1, 1, 1, 0, 1 };
            static constexpr Table cirrus{ 1, 0.7f, 0, 0, 0, 0, 0, 0, 0, 0 };
            static constexpr Table drifting{ 0.4f, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
            static constexpr Table towers{ 0, 0, 0, 0, 0.8f, 1, 0.35f, 0.35f, 0, 0.4f };
            // The sky and its haze behind a closed deck are grey, not the
            // clear-sky table (VAIO darkens its atmosphere by cloudiness too).
            static constexpr Table overcastDim{ 0, 0, 0.55f, 0.45f, 0.55f, 0.75f, 0.45f, 0.45f, 0.4f, 0.65f };
            static constexpr Table rays{ 1, 1, 0, 0, 0.25f, 0.45f, 0.2f, 0.2f, 0, 0 };

            const MWWorld::TimeStamp now = MWBase::Environment::get().getWorld()->getTimeStamp();
            const double hours = now.getDay() * 24.0 + now.getHour();
            const auto random = [](std::uint32_t seed) {
                seed = (seed ^ 61u ^ (seed >> 16)) * 9u;
                seed = (seed ^ (seed >> 4)) * 0x27d4eb2du;
                return static_cast<float>((seed ^ (seed >> 15)) & 0xffffu) / 65535.f;
            };
            const auto part = [](double value) { return static_cast<float>(value - std::floor(value)); };

            // Cloudy weather is one of two skies for eight hours at a time.
            const double spell = hours / 8;
            const auto kind = [&](double index) {
                return random(static_cast<std::uint32_t>(static_cast<std::int64_t>(index)) + 77u) < 0.5f ? 0.f : 1.f;
            };
            const float change = std::clamp((part(spell) - 0.88f) / 0.12f, 0.f, 1.f);
            const float broken = kind(std::floor(spell)) * (1 - change) + kind(std::floor(spell) + 1) * change;
            const float heaped = blend(heaps);
            frame.mClouds = { heaped * (1 - broken), heaped * broken, blend(overcast), blend(storm) };
            // From one closed deck to the other: the nearer grows over the
            // whole of the other, or clear sky would show between their pieces.
            if (frame.mClouds[2] > 0 && frame.mClouds[3] > 0)
                frame.mClouds[2] = std::min(frame.mClouds[2] + frame.mClouds[3], 1.f);
            frame.mCloudMotion = { part(hours / 24), part(hours / 15), part(hours * 1.5), blend(rays) };
            for (int i = 0; i < 3; ++i)
            {
                frame.mCloudTint[i] = std::min(fogColor[i] + 0.13f, 1.f);
                frame.mCloudSun[i] = sunColor[i];
            }

            struct Sprite
            {
                osg::Vec3f mPlace;
                float mWidth, mCell, mMirror, mOpacity;
            };
            std::vector<Sprite> sprites;
            const auto smooth = [](float from, float to, float x) {
                const float t = std::clamp((x - from) / (to - from), 0.f, 1.f);
                return t * t * (3 - 2 * t);
            };
            // Clouds passing with the wind: a field that repeats, seen as far as
            // its clouds fade out. They have sides but no underside, so they also
            // fade before they are overhead.
            constexpr float field = 21; // km
            const auto pass = [&](int index, float amount, int cell, float base, float width, float kmPerHour,
                                  float fade) {
                const auto seed = static_cast<std::uint32_t>(index) * 16u + 1u;
                osg::Vec3f place(part(random(seed) + hours * kmPerHour * 0.6 / field) * field - field / 2,
                    part(random(seed + 1) + hours * kmPerHour * 0.8 / field) * field - field / 2, base);
                const float distance = std::hypot(place.x(), place.y());
                const float opacity = amount * smooth(field / 2, field / 2 - 2.5f, distance)
                    * smooth(0.45f, 0.9f, distance / (base + 0.25f * width)) * fade;
                sprites.push_back({ place, width, static_cast<float>(cell), random(seed + 2) < 0.5f ? 1.f : -1.f, opacity });
            };
            constexpr int passing = 14;
            const float shown = blend(drifting) * passing;
            for (int i = 0; i < passing; ++i)
                pass(i, std::clamp(shown - static_cast<float>(i), 0.f, 1.f), i % 8,
                    1.05f + 0.3f * random(i * 16u + 5u), 2.1f + 1.7f * random(i * 16u + 6u), 2.6f, 1);

            if (const float amount = blend(towers); amount > 0)
            {
                // Round the horizon: azimuth (turns), distance, width (km), cell.
                static constexpr std::array<std::array<float, 4>, 6> horizon{ { { 0.05f, 27, 30, 8 },
                    { 0.17f, 28, 17, 12 }, { 0.375f, 28, 30, 10 }, { 0.56f, 28, 32, 9 }, { 0.73f, 28, 34, 11 },
                    { 0.86f, 25, 34, 13 } } };
                for (const auto& [turn, distance, width, cell] : horizon)
                {
                    const float azimuth = (turn + frame.mCloudMotion[0]) * 2 * osg::PIf;
                    sprites.push_back({ { distance * std::cos(azimuth), distance * std::sin(azimuth), -0.3f }, width, cell,
                        cell == 9 || cell == 10 ? -1.f : 1.f, 0.92f * amount });
                }
                // Dark scud passing low under the storm.
                for (int i = 0; i < 4; ++i)
                    pass(40 + i, amount, 15, 0.8f, 5, 5, 0.7f);
            }
            std::erase_if(sprites, [](const Sprite& sprite) { return sprite.mOpacity <= 0.004f; });
            std::sort(sprites.begin(), sprites.end(),
                [](const Sprite& a, const Sprite& b) { return a.mPlace.length2() > b.mPlace.length2(); });
            // More than fit: the farthest go first.
            if (sprites.size() > Render::PhysicalSkyFrame::MaxSprites)
                sprites.erase(sprites.begin(), sprites.end() - Render::PhysicalSkyFrame::MaxSprites);
            const osg::Vec3f sun(frame.mSun[0], frame.mSun[1], frame.mSun[2]);
            for (std::size_t i = 0; i < sprites.size(); ++i)
            {
                const Sprite& sprite = sprites[i];
                osg::Vec3f direction = sprite.mPlace + osg::Vec3f(0, 0, 0.25f * sprite.mWidth);
                const float reach = std::atan(0.55f * sprite.mWidth / direction.normalize());
                const float angle = std::acos(std::clamp(direction * sun, -1.f, 1.f));
                frame.mSprites[2 * i] = { sprite.mPlace.x(), sprite.mPlace.y(), sprite.mPlace.z(), sprite.mWidth };
                frame.mSprites[2 * i + 1]
                    = { sprite.mCell, sprite.mMirror, sprite.mOpacity, angle - reach < 0.42f ? 1.f : 0.f };
                // As cloudSpriteUV (skyrays.glsl) stands it up: half as high as wide.
                osg::Vec3f facing = sprite.mPlace + osg::Vec3f(0, 0, 0.2f * sprite.mWidth);
                facing.normalize();
                osg::Vec3f right(sprite.mPlace.y(), -sprite.mPlace.x(), 0);
                right.normalize();
                osg::Vec3f middle = sprite.mPlace + (right ^ facing) * (0.25f * sprite.mWidth);
                const float sine = 0.57f * sprite.mWidth / middle.normalize();
                frame.mSpriteBounds[i] = { middle.x(), middle.y(), middle.z(),
                    sine < 1 ? std::sqrt(1 - sine * sine) : -1.f };
            }
            frame.mClouds2 = { 0, blend(cirrus), static_cast<float>(sprites.size()), blend(overcastDim) };
        }

        // Owner thread (beginFrame): this frame's physical sky, from the
        // post-processing state (VAIO reads the same omw.* values), or null.
        void preparePhysicalSky(PostProcessor* post)
        {
            mPhysicalSky.reset();
            // Effects read the sky's openness from the scene's alpha only
            // under the physical sky (glowflare.omwfx).
            if (post)
                post->getStateUpdater()->setPhysicalSky(false);
            if (!post || !mFrameExterior || mFrameUnderwater || !Settings::shaders().mVulkanPhysicalSky)
                return;
            if (!mSkyStarMap)
            {
                mSkyStarMap = loadSkyTexture("textures/omw/sky/starmap.png", true);
                mSkyMasser = loadSkyTexture("textures/omw/sky/masser.jpg", false);
                mSkySecunda = loadSkyTexture("textures/omw/sky/secunda.jpg", false);
                // Clouds from photographs (enhanced/tools/cloudbake).
                const auto loadClouds = [&](std::string_view path) {
                    auto texture = loadSkyTexture(path, false);
                    texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
                    texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
                    return texture;
                };
                mSkyCloudMapA = loadClouds("textures/omw/sky/photo_sky_a.png");
                mSkyCloudMapB = loadClouds("textures/omw/sky/photo_sky_b.png");
                mSkyCloudSprites = loadClouds("textures/omw/sky/cloud_sprites.png");
            }
            const auto updater = post->getStateUpdater();
            const osg::Vec4f sun = updater->getSunPos();
            const osg::Vec4f eye = updater->getEyePos();
            const float hour = updater->getGameHour();
            const int weather = updater->getWeatherId();
            const int next = updater->getNextWeatherId();
            const float transition = std::clamp(updater->getWeatherTransition(), 0.f, 1.f);
            const auto blend = [&](const std::array<float, 10>& table) {
                return skyWeatherBlend(table, weather, next, transition);
            };
            const auto smoothstep = [](float edge0, float edge1, float x) {
                const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.f, 1.f);
                return t * t * (3 - 2 * t);
            };
            const float pi = osg::PIf;
            auto frame = std::make_shared<Render::PhysicalSkyFrame>();

            static constexpr std::array<float, 10> exposure{ 0.0637f, 0.0617f, 0.0557f, 0.0477f, 0.0358f, 0.0348f,
                0.0368f, 0.0148f, 0.0477f, 0.0258f };
            frame->mSun = { sun.x(), sun.y(), sun.z(), blend(exposure) };

            // The atmosphere scatters for a sun that sets more slowly.
            osg::Vec3f scattering(sun.x(), sun.y(), sun.z() < 0 ? sun.z() * 0.666f : sun.z());
            scattering.normalize();
            constexpr float toddiesToMeters = 0.04545454545f;
            frame->mScatteringSun
                = { scattering.x(), scattering.y(), scattering.z(), std::max(0.f, eye.z() * toddiesToMeters * 0.001f) };

            static constexpr std::array<std::array<float, 4>, 10> irradiance{ { { 2.679f, 2.828f, 2.986f, 2.307f },
                { 2.679f, 2.828f, 2.986f, 2.307f }, { 2.679f, 2.828f, 2.986f, 2.307f },
                { 2.579f, 2.788f, 2.986f, 1.807f }, { 2.379f, 2.728f, 2.986f, 1.707f },
                { 2.379f, 2.628f, 2.886f, 1.707f }, { 0.979f, 0.528f, 0.086f, 0.157f },
                { 2.679f, 0.628f, 0.086f, 0.157f }, { 1.679f, 1.828f, 2.486f, 1.507f },
                { 1.879f, 2.428f, 2.986f, 1.807f } } };
            static constexpr std::array<std::array<float, 2>, 10> aerosol{ { { 1.3681e20f, 0.73f },
                { 1.3681e20f, 0.73f }, { 5.0266e21f, 2.00f }, { 1.3681e20f, 1.23f }, { 5.0266e21f, 2.20f },
                { 5.0266e21f, 2.40f }, { 1.0266e20f, 2.00f }, { 2.0266e17f, 2.00f }, { 2.0266e21f, 1.00f },
                { 6.0266e20f, 2.00f } } };
            const int from = std::clamp(weather, 0, 9);
            const int to = next >= 0 ? std::clamp(next, 0, 9) : from;
            const float mix = next >= 0 ? transition : 0.f;
            for (int i = 0; i < 4; ++i)
                frame->mIrradiance[i] = irradiance[from][i] + (irradiance[to][i] - irradiance[from][i]) * mix;
            for (int i = 0; i < 2; ++i)
                frame->mAerosol[i] = aerosol[from][i] + (aerosol[to][i] - aerosol[from][i]) * mix;

            // Stars: Tamriel's map spans 332 cells either side and from 65 cells
            // north to 162 south; the sky turns with latitude and the hour.
            constexpr float longitudeW = -332, longitudeE = 332, latitudeN = 65, latitudeS = -162;
            const float latitude
                = std::clamp((eye.y() / 8192.f - latitudeN) / (latitudeS - latitudeN), 0.f, 1.f) * pi;
            const float longitude = std::clamp((eye.x() / 8192.f - longitudeW) / (longitudeE - longitudeW), 0.f, 1.f);
            const float rotation = hour * 0.0416666f + longitude + 0.9f;
            frame->mStars = { 0.5f, std::cos(latitude), std::sin(latitude), rotation - std::floor(rotation) };

            const auto turn = [](float value) { return (value - std::floor(value)) * 2 * osg::PIf; };
            const double projectionScale = mViewer.getCamera()->getProjectionMatrix()(0, 0);
            frame->mMoons = { turn(hour * 0.0833333f + 0.07f), turn(hour * 0.0416666f + 0.15f), 400.f,
                static_cast<float>(0.5 * std::abs(projectionScale)) };

            // Night floor of the sky: greyer in fog, the fog colour in blight.
            static constexpr std::array<float, 10> fogWeather{ 0.60f, 0.90f, 3.30f, 1.15f, 2.50f, 2.70f, 3.00f, 2.50f,
                1.15f, 5.00f };
            static constexpr std::array<float, 10> cloudsWeather{ 0.33f, 0.43f, 0.46f, 0.52f, 0.60f, 0.61f, 0.48f,
                0.50f, 0.60f, 0.61f };
            float fog = fogWeather[from];
            if (next >= 0)
            {
                // VAIO's PowerInterpolate: fog eases in slowly and out quickly.
                const float target = fogWeather[to];
                const float lf = fog > target ? 1 - (1 - transition) * (1 - transition) : transition * transition;
                fog += (target - fog) * lf;
            }
            const float clouds = std::max(0.33f, blend(cloudsWeather));
            if (sun.x() > 0)
                fog *= (1 - std::clamp(std::abs(sun.z() - 0.25f) * 4, 0.f, 1.f)) * 0.75f
                        * smoothstep(0.65f, 0.45f, clouds)
                    + 1;
            const float fogginess = smoothstep(1.15f, 2.5f, std::min(5.f, fog));
            float blightness = from == 7 ? 1.f : 0.f;
            if (next >= 0)
                blightness += ((to == 7 ? 1.f : 0.f) - blightness) * transition;
            const osg::Vec4f fogColor = updater->getFogColor();
            std::array<float, 3> floor{ 0.015f, 0.03f, 0.045f };
            const std::array<float, 3> foggy{ 0.11f, 0.12f, 0.15f };
            for (int i = 0; i < 3; ++i)
            {
                floor[i] += (foggy[i] - floor[i]) * fogginess;
                floor[i] += (fogColor[i] * 0.7f - floor[i]) * blightness;
            }
            // The horizon dips with the eye height on a planet of Tamriel's size.
            const float planetRadius = (332.f + 332.f) * 8192.f / (2 * osg::PIf);
            frame->mFloor = { floor[0], floor[1], floor[2], std::sqrt(2 * std::max(0.f, eye.z()) / planetRadius) };
            // VAIO's fog (vaiofog.glsl): its dynamic fog adjustment (the weather
            // and low-sun factor above, at most 5), the atmospheric fog density
            // of the weather, and the eye height.
            static constexpr std::array<float, 10> atmosphericFog{ 1.0f, 1.1f, 1.3f, 1.3f, 1.0f, 1.0f, 1.5f, 1.5f,
                1.2f, 1.2f };
            frame->mExtra = { 0.7f * (1 + fogginess + 1.5f * smoothstep(0.f, -0.1f, sun.z())) / 255.f,
                std::min(5.f, fog), blend(atmosphericFog), eye.z() };

            placeClouds(*frame, blend, updater->getFogColor(), updater->getSunColor());
            frame->mCloudMapA = texture(mSkyCloudMapA.get(), false);
            frame->mCloudMapB = texture(mSkyCloudMapB.get(), false);
            frame->mCloudSprites = texture(mSkyCloudSprites.get(), false);

            frame->mStarMap = texture(mSkyStarMap.get(), false);
            frame->mMasser = texture(mSkyMasser.get(), false);
            frame->mSecunda = texture(mSkySecunda.get(), false);
            if (!frame->mStarMap || !frame->mMasser || !frame->mSecunda)
                return;
            post->getStateUpdater()->setPhysicalSky(true);
            mPhysicalSky = std::move(frame);
        }

        CapturedView& newCompositeView(std::size_t index)
        {
            if (index == mCompositeViews.size())
                mCompositeViews.emplace_back();
            auto& view = mCompositeViews[index];
            view.mDraws.clear();
            view.mColor = { 0, 0, 0, 1 };
            view.mViewport = {};
            view.mClear = true;
            view.mPbrComposite = false;
            return view;
        }

        // OPENMW_VULKAN_PARALLEL_ASSEMBLE: compute a view's transforms (clip
        // and normal matrices, a matrix inverse each) on the worker threads
        // before its leaves are assembled; transform() then finds them ready.
        // Keys and projections are entered serially first, so no cache grows
        // while the workers write their entries; every job owns its entry.
        void precomputeTransforms(const DrawPlan& plan)
        {
            constexpr std::size_t Chunk = 128;
            if (!mSwitches.mParallelAssemble || !mAssetWorkers.workerCount() || plan.mLeaves.size() < 4 * Chunk)
                return;
            PrepareTimer timer{ mPrepare.mTransformWork };
            mTransformKeys.clear();
            for (const auto& request : plan.mLeaves)
            {
                if (request.mShadowSolid)
                    continue; // Solid shadow casters compute only their clip matrix.
                const auto& leaf = *request.mLeaf;
                if (!leaf._modelview || !leaf._projection)
                    continue;
                const auto& state = request.mState->mState;
                const ProjectionKey projectionKey{ leaf._projection.get(),
                    state.getUniform(NativeUniform::ProjectionMatrix), mShadowCasting, mJitterActive };
                const TransformKey key{ leaf._modelview.get(), projectionKey };
                if (!mTransforms.getOrCreate(key).second)
                    continue;
                ++mPrepare.mTransforms;
                projection(leaf, state, projectionKey);
                mTransformKeys.push_back(key);
            }
            mTransformJobs.clear();
            for (const auto& key : mTransformKeys)
                mTransformJobs.push_back({ const_cast<Transform*>(mTransforms.find(key)), key.first,
                    mProjections.find(key.second) });
            mAssetWorkers.run(
                (mTransformJobs.size() + Chunk - 1) / Chunk,
                [](void* context, std::size_t chunk) {
                    const auto& jobs = static_cast<Impl*>(context)->mTransformJobs;
                    const auto end = std::min(jobs.size(), (chunk + 1) * Chunk);
                    for (std::size_t i = chunk * Chunk; i < end; ++i)
                        computeTransform(*jobs[i].mEntry, *jobs[i].mModelView, *jobs[i].mProjection);
                },
                this);
        }

        void assemble(DrawPlan& plan, std::vector<Render::Draw>& draws, CapturedView& view)
        {
            PrepareTimer timer{ mPrepare.mAssembly };
            precomputeTransforms(plan);
            Render::reserveFor(draws, plan.mLeaves.size());
            plan.mRanges.begin(plan.mLeaves.size(), draws.size());
            mBloomStarts.clear();
            mSkyProjection.reset();
            mDepthReplay = view.mWindow && !mShadowCasting ? &view.mDepthReplay : nullptr;
            for (std::size_t i = 0; i < plan.mLeaves.size(); ++i)
            {
                const auto& request = plan.mLeaves[i];
                mProjectionOutput = request.mProjection ? &view.mProjection : nullptr;
                const auto begin = draws.size();
                if (mBloomOutput)
                    mBloomStarts.emplace_back(begin, mBloomOutput->size());
                if (request.mBlock)
                    blockCasters(request, draws);
                else
                    leaf(request, draws);
                if (request.mHands)
                    for (auto j = begin; j < draws.size(); ++j)
                        draws[j].mHands = true;
                if (request.mDistortion)
                    for (auto j = begin; j < draws.size(); ++j)
                    {
                        draws[j].mDistortion = true;
                        draws[j].mLighting = false;
                        draws[j].mPbr = false;
                        draws[j].mTerrainBlend = false;
                        draws[j].mFogEnd = 0;
                        draws[j].mDepthWrite = false;
                    }
                plan.mRanges.emitted(i, draws.size());
            }
            mDepthReplay = nullptr;
            // Nothing but sky in sight: rain, mist and the flare still need one.
            if (view.mWindow && !view.mProjection)
                view.mProjection = mSkyProjection;
            plan.mRanges.apply([&](std::size_t draw) {
                draws[draw].mClearDepthBefore = true;
                // The last leaf that began at or before this draw.
                const auto after = std::upper_bound(mBloomStarts.begin(), mBloomStarts.end(), draw,
                    [](std::size_t value, const auto& start) { return value < start.first; });
                if (after != mBloomStarts.begin() && !view.mBloomHands)
                    view.mBloomHands = std::prev(after)->second;
            });
            if (mPhysicalSky && !mShadowCasting)
                skyBehindWorld(draws);
            if (!mShadowCasting && !mFrameUnderwater)
                effectsOverWater(draws);
        }

        // Water is sorted by the middle of its plane, wherever that is, so it
        // often covered fires and smoke before it. Above the surface nothing
        // of these lies behind it.
        static void effectsOverWater(std::vector<Render::Draw>& draws)
        {
            const auto world = std::find_if(
                draws.begin(), draws.end(), [](const auto& draw) { return draw.mClearDepthBefore; });
            const auto water = std::find_if(std::make_reverse_iterator(world), draws.rend(),
                [](const auto& draw) { return draw.mWater; });
            if (water == draws.rend())
                return;
            const auto effect = [](const Render::Draw& draw) {
                return draw.mParticleStyle != Render::Draw::ParticleStyle::Texture;
            };
            const auto first = std::find_if(draws.begin(), water.base(), effect);
            if (first != water.base())
                std::stable_partition(first, water.base(), [&](const auto& draw) { return !effect(draw); });
        }

        // The physical sky costs too much to shade where the world covers it:
        // draw it after the solid surfaces, at the far end of the depth range,
        // and before anything that blends with what is behind it.
        static void skyBehindWorld(std::vector<Render::Draw>& draws)
        {
            const auto isSky = [](const Render::Draw& draw) { return draw.mSky; };
            const auto sky = std::find_if(draws.begin(), draws.end(), isSky);
            const auto world = std::find_if_not(sky, draws.end(), isSky);
            if (sky == world || std::any_of(sky, world, [](const auto& draw) { return draw.mClearDepthBefore; }))
                return;
            const auto end = std::find_if(world, draws.end(), [](const Render::Draw& draw) {
                // Terrain layers blend with the solid terrain under them.
                return draw.mClearDepthBefore || draw.mWater || draw.mDistortion || draw.mSoftParticles || draw.mSky
                    || !draw.mDepthTest || (!draw.mDepthWrite && !draw.mTerrainLayer)
                    || (draw.mBlend != Render::BlendMode::Opaque && !draw.mTerrainLayer);
            });
            std::rotate(sky, world, end);
        }

        // The values of the materials of this frame, on the worker threads.
        void applyStates()
        {
            constexpr std::size_t Chunk = 16;
            if (mFeatures.mParallelStates == 0 || !mAssetWorkers.workerCount())
                return;
            mStateJobs.clear();
            for (std::size_t i = 0; i < mViewCount; ++i)
                for (const auto& request : mViews[i].mScenePlan.mLeaves)
                    if (auto& cached = *request.mState;
                        !request.mShadowSolid && !request.mBlock && cached.mAppliedFrame != mSerial)
                    {
                        cached.mAppliedFrame = mSerial;
                        // Fills what the states below share, before they do.
                        cached.mState.prepareNativeUniforms();
                        mStateJobs.push_back(&cached);
                    }
            mAssetWorkers.run(
                (mStateJobs.size() + Chunk - 1) / Chunk,
                [](void* context, std::size_t chunk) {
                    auto& owner = *static_cast<Impl*>(context);
                    const auto end = std::min(owner.mStateJobs.size(), (chunk + 1) * Chunk);
                    for (std::size_t i = chunk * Chunk; i < end; ++i)
                    {
                        auto& cached = *owner.mStateJobs[i];
                        try
                        {
                            cached.mDraw = {};
                            owner.applyState(cached.mDraw, cached.mState);
                        }
                        catch (...)
                        {
                            // Again in prepareDraw, which knows whose it is.
                            cached.mAppliedFrame = 0;
                        }
                    }
                },
                this);
        }

        void prepareViews()
        {
            {
                PrepareTimer timer{ mPrepare.mMeshes };
                // Start large mod meshes early instead of leaving one large
                // conversion on a worker after every other task has finished.
                if (mAssetWorkers.workerCount() && mMeshJobs.size() >= 8)
                    std::sort(mMeshJobs.begin(), mMeshJobs.end(),
                        [](const auto* left, const auto* right) { return left->mWorkSize > right->mWorkSize; });
                mAssetWorkers.run(
                    mMeshJobs.size(),
                    [](void* context, std::size_t index) {
                        auto& owner = *static_cast<Impl*>(context);
                        prepareMesh(*owner.mMeshJobs[index]);
                    },
                    this);
            }
            {
                PrepareTimer textures{ mPrepare.mTextures };
                PrepareTimer conversion{ mPrepare.mTextureCpu };
                if (mAssetWorkers.workerCount() && mImageJobs.size() >= 8)
                    std::sort(mImageJobs.begin(), mImageJobs.end(), [&](auto left, auto right) {
                        return mImagePlans[left].mWorkSize > mImagePlans[right].mWorkSize;
                    });
                mAssetWorkers.run(
                    mImageJobs.size(),
                    [](void* context, std::size_t index) {
                        auto& owner = *static_cast<Impl*>(context);
                        auto& image = owner.mImagePlans[owner.mImageJobs[index]];
                        try
                        {
                            image.mConverted = owner.mImporter.importImage(*image.mSource, true);
                        }
                        catch (...)
                        {
                            image.mError = std::current_exception();
                        }
                    },
                    this);
                mPrepare.mImageConversions += mImageJobs.size();
                pumpWhilePreparing();
            }
            {
                PrepareTimer timer{ mPrepare.mTextures };
                stageTextureUpgrades();
            }
            for (const auto& composite : mPlannedComposites)
            {
                try
                {
                    bakeComposite(composite);
                }
                catch (const std::invalid_argument& error)
                {
                    if (mWarnings.insert(error.what()).second)
                        Log(Debug::Warning) << "Vulkan terrain composite: " << error.what();
                }
            }
            applyStates();
            for (std::size_t i = 0; i < mViewCount; ++i)
            {
                auto& view = mViews[i];
                mCurrentStage = view.mStage;
                mParticleOccurrences.clear();
                mClipPlane = view.mClip;
                mShadowCasting = !view.mReversedDepth;
                mStreamMaterialTextures = view.mStreamTextures;
                mJitterActive = view.mWindow && mUpscaleActive;
                mClusteredView = view.mWindow && mFrame.mClustered;
                view.mBloom.clear();
                view.mSmoke.clear();
                mSmokeOutput = &view.mSmoke;
                view.mBloomHands.reset();
                mBloomOutput = view.mWindow && (mUpscaleActive || Settings::shaders().mVulkanBloom > 0) ? &view.mBloom
                                                                                                    : nullptr;
                assemble(view.mScenePlan, view.mDraws, view);
                mBloomOutput = mSmokeOutput = nullptr;
                assemble(view.mDistortionPlan, view.mDistortion, view);
                mJitterActive = false;
                mClusteredView = false;
                std::erase_if(view.mDraws, [&](const auto& draw) {
                    return view.mTarget && (draw.mTexture == view.mTarget || draw.mMaskTexture == view.mTarget);
                });
                mShadowCasting = false;
                mProjectionOutput = nullptr;
            }
            mStreamMaterialTextures = false;
            mClipPlane.reset();
        }

        void captureEffects(osgUtil::RenderBin& bin)
        {
            const auto capture = [&](const osgUtil::RenderLeaf& leaf) {
                if (auto* canvas = dynamic_cast<MWRender::PingPongCanvas*>(leaf._drawable.get()))
                {
                    mEffectCanvas = canvas;
                    mEffectState = state(leaf._parent).mState;
                }
            };
            for (const auto& entry : bin.getRenderLeafList())
                capture(*entry);
            for (const auto& graph : bin.getStateGraphList())
                for (const auto& entry : graph->_leaves)
                    capture(*entry);
            for (auto& [order, child] : bin.getRenderBinList())
                captureEffects(*child);
        }

        Render::SceneEnvironment prepareEnvironment(osgUtil::RenderStage& stage, bool window, bool shadow) const
        {
            // The initial view includes relative reflection transforms.
            // Inventory/map/composite views retain their own lighting.
            const auto* camera = stage.getCamera();
            const bool reflection = camera && camera->getName() == Constants::WaterReflectionCamera;
            if (shadow || (!window && !reflection))
                return {};
            auto* post = dynamic_cast<PostProcessor*>(mViewer.getCamera()->getUserData());
            if (!post || !post->isExterior() || post->isUnderwater())
                return {};
            const float hemisphere = Settings::shaders().mNativeHemisphereLightingStrength;
            const float heightFog = Settings::fog().mNativeHeightFogStrength;
            if (hemisphere <= 0 && heightFog <= 0)
                return {};
            const auto* viewMatrix = stage.getInitialViewMatrix();
            osg::Matrixd inverse;
            if (!viewMatrix || !inverse.invert(*viewMatrix))
                return {};
            const auto updater = post->getStateUpdater();
            const auto& sky = updater->getSkyColor();
            return Render::makeOutdoorEnvironment({ inverse(0, 2), inverse(1, 2), inverse(2, 2), inverse(3, 2) },
                { sky.r(), sky.g(), sky.b() }, hemisphere, heightFog, Settings::fog().mNativeHeightFogHalfHeight,
                Settings::fog().mNativeHeightFogBaseHeight,
                reflection ? std::optional<double>(updater->getWaterHeight()) : std::nullopt);
        }

        void captureStage(osgUtil::RenderStage& stage, bool window = false)
        {
            // OSG also guards RenderStage::draw against repeated references.
            // Keep legitimate terrain material passes; deduplicate only cameras.
            if (std::find(mCapturedStages.begin(), mCapturedStages.end(), &stage) != mCapturedStages.end())
                return;
            mCapturedStages.push_back(&stage);
            for (const auto& [order, child] : stage.getPreRenderList())
                captureStage(*child);
            auto* camera = stage.getCamera();
            osg::Texture2D* colorTarget = nullptr;
            bool shadow = false;
            if (camera && !window)
            {
                const auto& attachments = camera->getBufferAttachmentMap();
                auto color = attachments.find(osg::Camera::COLOR_BUFFER);
                if (color == attachments.end())
                    color = attachments.find(osg::Camera::COLOR_BUFFER0);
                if (color != attachments.end())
                    colorTarget = dynamic_cast<osg::Texture2D*>(color->second._texture.get());
                if (!colorTarget)
                    if (const auto depth = attachments.find(osg::Camera::DEPTH_BUFFER); depth != attachments.end())
                    {
                        colorTarget = dynamic_cast<osg::Texture2D*>(depth->second._texture.get());
                        shadow = colorTarget && colorTarget->getShadowComparison();
                        if (!shadow)
                            colorTarget = nullptr;
                    }
            }
            if (!window && !colorTarget)
                captureEffects(stage);
            if (window || colorTarget)
            {
                if (mViewCount == mViews.size())
                    mViews.emplace_back();
                auto& view = mViews[mViewCount++];
                view.mDraws.clear();
                view.mTarget = {};
                view.mViewport = {};
                const auto color = stage.getClearColor();
                view.mColor = { color.r(), color.g(), color.b(), color.a() };
                view.mReversedDepth = !shadow;
                view.mRainCover = shadow && camera->getName() == RainOcclusion::CameraName;
                const bool distantLand = shadow && camera->getName() == DistantLandMap::CameraName;
                view.mOverhead = view.mRainCover || distantLand;
                view.mClear = shadow || (stage.getClearMask() & GL_COLOR_BUFFER_BIT) != 0;
                if (shadow)
                    view.mColor = { 1, 1, 1, 1 };
                const auto* viewport = stage.getViewport();
                if (viewport)
                    view.mViewport = { static_cast<unsigned>(std::max(0., viewport->x())),
                        static_cast<unsigned>(std::max(0., viewport->y())),
                        static_cast<unsigned>(std::max(0., viewport->width())),
                        static_cast<unsigned>(std::max(0., viewport->height())) };
                if (colorTarget)
                    view.mTarget = target(
                        *colorTarget, view.mViewport[0] + view.mViewport[2], view.mViewport[1] + view.mViewport[3]);
                view.mStage = &stage;
                if (view.mRainCover)
                {
                    mRainCover = colorTarget;
                    mRainCoverEye = camera->getInverseViewMatrix().getTrans();
                }
                if (distantLand)
                {
                    mDistantLandMap = colorTarget;
                    mDistantLandEye = camera->getInverseViewMatrix().getTrans();
                    ++mDistantLandSerial;
                }
                view.mReflection = camera && camera->getName() == Constants::WaterReflectionCamera;
                view.mStreamTextures = window || view.mReflection;
                static constexpr const char* sunShadowLabels[] = { "Sun shadows 0", "Sun shadows 1",
                    "Sun shadows 2", "Sun shadows 3", "Sun shadows 4+" };
                std::size_t shadowIndex = 0;
                for (std::size_t i = 0; i + 1 < mViewCount; ++i)
                    shadowIndex += !mViews[i].mReversedDepth && !mViews[i].mWindow && !mViews[i].mOverhead ? 1 : 0;
                view.mLabel = window ? ""
                    : view.mRainCover ? RainOcclusion::CameraName
                    : distantLand    ? DistantLandMap::CameraName
                    : shadow         ? sunShadowLabels[std::min<std::size_t>(shadowIndex, 4)]
                    : view.mReflection ? "Water reflection"
                                       : "Render target view";
                mClipPlane.reset();
                for (const auto& [attribute, transform] : stage.getPositionalStateContainer()->getAttrMatrixList())
                    if (const auto* clip = dynamic_cast<const osg::ClipPlane*>(attribute.get());
                        clip && clip->getClipPlaneNum() == 0)
                    {
                        osg::Plane plane(clip->getClipPlane());
                        if (transform)
                            plane.transform(*transform);
                        std::array<float, 4> value;
                        std::copy_n(plane.ptr(), 4, value.begin());
                        mClipPlane = value;
                    }
                view.mClip = mClipPlane;
                view.mWindow = window;
                view.mEnvironment = prepareEnvironment(stage, window, shadow);
                if (!shadow)
                    decorateEnvironment(view.mEnvironment, stage, window, window || view.mReflection);
                view.mScenePlan.clear();
                view.mDistortionPlan.clear();
                view.mDistortion.clear();
                view.mDepthReplay.clear();
                view.mProjection.reset();
                // Its leaves are queued by planView.
            }
            for (const auto& [order, child] : stage.getPostRenderList())
                captureStage(*child);
        }

        // Queue a captured view's leaves: resolve their state and plan their
        // meshes and images. Reads only the frame's cull result.
        void planView(CapturedView& view)
        {
            const bool shadow = !view.mReversedDepth;
            view.mScenePlan.clear();
            view.mDistortionPlan.clear();
            mProjectionOutput = shadow ? nullptr : &view.mProjection;
            mDistortionOutput = shadow ? nullptr : &view.mDistortionPlan;
            mShadowCasting = shadow;
            mStreamMaterialTextures = view.mStreamTextures;
            mTerrainBlendCapture = view.mWindow && mTerrainBlendActive;
            // (RenderBin's accessors are not const-qualified.)
            bin(*const_cast<osgUtil::RenderStage*>(view.mStage), view.mScenePlan);
            mTerrainBlendCapture = false;
            mShadowCasting = false;
            mStreamMaterialTextures = false;
            mDistortionOutput = nullptr;
            mProjectionOutput = nullptr;
        }

        // ---- Point-light shadows -------------------------------------------
        // Right, up and forward world axes of the six cube faces. cross(right,
        // up) == -forward, matching pointshadows.glsl exactly.
        static constexpr double PointFaces[6][3][3] = {
            { { 0, -1, 0 }, { 0, 0, 1 }, { 1, 0, 0 } },
            { { 0, 1, 0 }, { 0, 0, 1 }, { -1, 0, 0 } },
            { { 1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 } },
            { { -1, 0, 0 }, { 0, 0, 1 }, { 0, -1, 0 } },
            { { -1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } },
            { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, -1 } },
        };
        static constexpr double PointShadowNear = 1.0;
        // Frames between updates of a shadow slot containing casters that can
        // change (animating actors, morphs). Staggered per slot; static slots
        // refresh every 8 frames to notice new casters.
        static constexpr unsigned kPointShadowDynamicInterval = 4;

        // Light-relative world position to forward zero-to-one clip space.
        static osg::Matrixd pointFaceProjection(unsigned face, double n, double f)
        {
            const auto& b = PointFaces[face];
            const osg::Matrixd view(b[0][0], b[1][0], -b[2][0], 0, b[0][1], b[1][1], -b[2][1], 0, b[0][2], b[1][2],
                -b[2][2], 0, 0, 0, 0, 1);
            const osg::Matrixd projection(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, f / (n - f), -1, 0, 0, n * f / (n - f), 0);
            return view * projection;
        }

        // Conservative sphere test against a 90 degree face pyramid.
        static bool pointFaceVisible(unsigned face, const osg::Vec3d& center, double radius)
        {
            const auto& b = PointFaces[face];
            const osg::Vec3d right(b[0][0], b[0][1], b[0][2]), up(b[1][0], b[1][1], b[1][2]),
                forward(b[2][0], b[2][1], b[2][2]);
            const double reach = radius * 1.41421356 + 1;
            const double along = center * forward;
            return along > -radius && along + reach >= std::abs(center * right)
                && along + reach >= std::abs(center * up);
        }

        struct PointShadowSlot
        {
            osg::ref_ptr<osg::Camera> mCamera;
            osg::ref_ptr<osgUtil::CullVisitor> mCull;
            osg::ref_ptr<osgUtil::StateGraph> mGraph;
            osg::ref_ptr<osgUtil::RenderStage> mStage;
            osg::ref_ptr<osg::Viewport> mViewport;
            DrawPlan mPlan;
            std::vector<Render::Draw> mDraws;
            std::vector<std::pair<const osg::RefMatrix*, osg::BoundingSphere>> mCasters;
            std::array<std::vector<Render::Draw>, 6> mFaces;
            const SceneUtil::LightSource* mSource = nullptr;
            osg::Vec3d mWorld;
            double mRadius = 0;
            float mHollow = 0;
            float mStrength = 0;
            // Shadow caching per cube face: a face stays valid while the light,
            // the casters it sees and their transforms are unchanged. A moving
            // actor only invalidates the faces that can see it.
            std::array<std::uint64_t, 6> mSignature{};
            std::array<std::uint64_t, 6> mRenderedSignature{};
            std::array<bool, 6> mFaceReuse{};
            bool mReuse = false; // Every face reused: no caster work at all.
            // A caster produced no draw yet (e.g. mesh still streaming): never
            // cache that row, or it would freeze without the missing shadow.
            bool mIncomplete = false;
            // Cull skipping: the light's state at its last caster cull, whether
            // that cull saw deforming casters, and whether every face matched.
            osg::Vec3d mCulledWorld;
            double mCulledRadius = 0;
            std::uint64_t mCulledGeneration = 0;
            bool mDynamic = true;
            bool mClean = false;
            // This frame's caster cull ran: its leaves are to be planned.
            bool mCulled = false;
            // Casters are synthesized from the already-culled main and sun
            // shadow views (exterior), not culled by a traversal per light.
            bool mFromViews = false;
            std::vector<osg::ref_ptr<osgUtil::RenderLeaf>> mSyntheticLeaves;
        };

        struct PointCasterCandidate
        {
            const osgUtil::RenderLeaf* mLeaf = nullptr;
            const osg::Drawable* mDrawable = nullptr;
            osg::Matrixd mWorld;
            osg::Vec3d mCenter;
            double mRadius = 0;
            bool mBound = false;
            bool mDuplicate = false;
            bool mPointDynamic = false;
        };

        // Static exterior point-shadow casters are reused across gathers: the
        // same drawable and world transform keeps its cached bounds and is
        // identified without hashing/sorting every view's leaves. Entries hold
        // a reference only until the next gather prunes what was not seen, so
        // a paged-out drawable is released promptly and its address is never
        // reused while cached.
        struct StaticPointCaster
        {
            osg::ref_ptr<const osg::Drawable> mDrawable;
            osg::Matrixd mWorld;
            osg::Vec3d mCenter;
            double mRadius = 0;
            bool mBound = false;
            std::uint64_t mGather = 0;
        };
        struct DynamicPointCaster
        {
            osg::Matrixd mWorld;
            const osgUtil::RenderLeaf* mLeaf = nullptr;
            std::uint64_t mGather = 0;
        };

        static std::uint64_t mixSignature(std::uint64_t hash, std::uint64_t value)
        {
            // splitmix64-style combine; collisions only cost a skipped refresh.
            hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
            hash ^= hash >> 31;
            hash *= 0xbf58476d1ce4e5b9ull;
            return hash ^ (hash >> 29);
        }

        // Mask path check matching a traversal limited to `allowed`: every
        // node above the drawable must intersect that mask.
        static bool pointCandidateAllowed(
            const osg::Drawable& drawable, unsigned allowed, const osg::Node* root)
        {
            const osg::Node* node = &drawable;
            for (unsigned depth = 0; node && depth < 256; ++depth)
            {
                if ((node->getNodeMask() & allowed) == 0)
                    return false;
                if (node == root)
                    return true;
                node = node->getNumParents() ? node->getParent(0) : nullptr;
            }
            return true;
        }

        static bool samePointCandidateTransform(const osg::Matrixd& a, const osg::Matrixd& b)
        {
            for (int i = 0; i < 16; ++i)
            {
                const double av = a.ptr()[i], bv = b.ptr()[i];
                if (std::abs(av - bv) > 1e-6 * std::max({ 1.0, std::abs(av), std::abs(bv) }))
                    return false;
            }
            return true;
        }

        // Add one source leaf as a point-shadow caster. Statics keep their
        // bounds in mStaticPointCasters across gathers while their world
        // transform matches; dynamic casters (rigs, morphs) recompute bounds
        // every gather from the frame's cull bound and pose.
        void addPointCasterLeaf(const osgUtil::RenderLeaf& leaf, const osg::Matrixd& inverseView,
            unsigned allowed, const osg::Node* root)
        {
            const auto* drawable = leaf._drawable.get();
            if (!drawable || !leaf._modelview || !leaf._projection)
                return;
            const auto* geometry = drawable->asGeometry();
            if (!geometry)
                if (const auto* block = exactCast<RestingBlock>(drawable);
                    block && std::none_of(mPointBlocks.begin(), mPointBlocks.end(),
                        [&](const auto* known) { return known->_drawable == block; }))
                    mPointBlocks.push_back(&leaf);
            if (!geometry || !geometry->getVertexArray())
                return;
            if (!pointCandidateAllowed(*drawable, allowed, root))
                return;
            // Source leaf modelview is model * sourceView; strip the view to
            // recover the model transform used relative to the light.
            const osg::Matrixd world = *leaf._modelview * inverseView;
            const bool rig = exactCast<SceneUtil::RigGeometry::RenderGeometry>(geometry) != nullptr;
            // Armour and props attached to animated actor nodes are updated by
            // the skeleton while keeping STATIC drawable variance.
            bool actor = false;
            for (const osg::Node* node = drawable; node && !actor; node = node->getNumParents() ? node->getParent(0) : nullptr)
            {
                const unsigned mask = node->getNodeMask();
                actor = mask != ~0u && (mask & (Mask_Actor | Mask_Player)) != 0;
            }
            const bool dynamic = rig || actor || drawable->getDataVariance() == osg::Object::DYNAMIC;
            const auto computeBound = [&](osg::Vec3d& center, double& radius) {
                center = {};
                radius = 0;
                const auto& source = culledBound(*geometry, rig);
                if (!source.valid())
                    return false;
                const double scale = std::sqrt(
                    world(0, 0) * world(0, 0) + world(0, 1) * world(0, 1) + world(0, 2) * world(0, 2));
                center = osg::Vec3d(source.center()) * world;
                radius = source.radius() * scale;
                return true;
            };
            PointCasterCandidate candidate;
            candidate.mLeaf = &leaf;
            candidate.mDrawable = drawable;
            candidate.mWorld = world;
            candidate.mPointDynamic = dynamic;
            if (dynamic)
            {
                auto& entries = mDynamicPointCasters[drawable];
                for (auto& entry : entries)
                {
                    if (!samePointCandidateTransform(entry.mWorld, world))
                        continue;
                    if (entry.mGather == mPointGatherSerial)
                        return; // Same drawable already collected this gather.
                    entry.mGather = mPointGatherSerial;
                    entry.mLeaf = &leaf;
                    candidate.mBound = computeBound(candidate.mCenter, candidate.mRadius);
                    mPointCasterCandidates.push_back(candidate);
                    return;
                }
                DynamicPointCaster entry;
                entry.mWorld = world;
                entry.mLeaf = &leaf;
                entry.mGather = mPointGatherSerial;
                entries.push_back(std::move(entry));
                candidate.mBound = computeBound(candidate.mCenter, candidate.mRadius);
                mPointCasterCandidates.push_back(candidate);
                return;
            }
            auto& entries = mStaticPointCasters[drawable];
            StaticPointCaster* matched = nullptr;
            for (auto& entry : entries)
                if (entry.mDrawable.get() == drawable && samePointCandidateTransform(entry.mWorld, world))
                {
                    matched = &entry;
                    break;
                }
            if (matched)
            {
                if (matched->mGather == mPointGatherSerial)
                    return; // Duplicate across views: already queued.
                matched->mGather = mPointGatherSerial;
                // Use the stored transform, not the freshly recovered one:
                // tiny view-matrix rounding changes would otherwise defeat
                // point-shadow face caching every frame.
                candidate.mWorld = matched->mWorld;
                candidate.mCenter = matched->mCenter;
                candidate.mRadius = matched->mRadius;
                candidate.mBound = matched->mBound;
                mPointCasterCandidates.push_back(candidate);
                return;
            }
            StaticPointCaster entry;
            entry.mDrawable = drawable;
            entry.mWorld = world;
            entry.mBound = computeBound(entry.mCenter, entry.mRadius);
            entry.mGather = mPointGatherSerial;
            entries.push_back(entry);
            candidate.mWorld = entry.mWorld;
            candidate.mCenter = entry.mCenter;
            candidate.mRadius = entry.mRadius;
            candidate.mBound = entry.mBound;
            mPointCasterCandidates.push_back(candidate);
        }

        // Walk one already-culled stage's bins collecting caster candidates.
        void collectPointCasterLeaves(const osgUtil::RenderBin& bin, const osg::Matrixd& inverseView,
            unsigned allowed, const osg::Node* root)
        {
            const int number = bin.getBinNum();
            // Sky and first-person bins hold nothing the point caster mask
            // admits; skipping them avoids walking their leaves.
            if (number == RenderBin_Sky || number == RenderBin_FirstPerson || number == RenderBin_OcclusionQuery
                || number == RenderBin_SunGlare)
                return;
            const auto add = [&](const osgUtil::RenderLeaf& leaf) { addPointCasterLeaf(leaf, inverseView, allowed, root); };
            for (const auto* entry : bin.getRenderLeafList())
                if (entry)
                    add(*entry);
            for (const auto& graph : bin.getStateGraphList())
                if (graph)
                    for (const auto& entry : graph->_leaves)
                        if (entry)
                            add(*entry);
            for (const auto& [order, child] : bin.getRenderBinList())
                if (child)
                    collectPointCasterLeaves(*child, inverseView, allowed, root);
        }

        // Exterior point shadows: the main scene cull and the sun cascade
        // culls have already collected the casters near the view. Gather them
        // instead of traversing the scene graph once per light. Static
        // candidates reuse their cached identity and bounds across frames;
        // dynamic ones are refreshed from this frame's leaves.
        void gatherPointCasters()
        {
            ++mPointGatherSerial;
            mPointCasterCandidates.clear();
            mPointBlocks.clear();
            auto* root = lightManager();
            if (!root)
                return;
            // cullPointCasters' exterior traversal mask.
            const unsigned allowed
                = Mask_Scene | Mask_Object | Mask_Static | Mask_Actor | Mask_Player | Mask_Terrain;
            for (std::size_t i = 0; i < mViewCount; ++i)
            {
                const auto& view = mViews[i];
                if (!view.mStage || view.mOverhead || !(view.mWindow || !view.mReversedDepth))
                    continue;
                const auto* viewMatrix
                    = const_cast<osgUtil::RenderStage*>(view.mStage)->getInitialViewMatrix();
                if (!viewMatrix)
                    continue;
                osg::Matrixd inverse;
                if (!inverse.invert(*viewMatrix))
                    continue;
                collectPointCasterLeaves(*view.mStage, inverse, allowed, root);
            }
            // Drop cached records not seen this gather: a paged-out or
            // off-view caster must not linger (nor keep its drawable alive).
            const auto prune = [&](auto& cache) {
                for (auto it = cache.begin(); it != cache.end();)
                {
                    auto& entries = it->second;
                    std::erase_if(entries, [&](const auto& entry) { return entry.mGather != mPointGatherSerial; });
                    if (entries.empty())
                        it = cache.erase(it);
                    else
                        ++it;
                }
            };
            prune(mStaticPointCasters);
            prune(mDynamicPointCasters);
        }

        void clearPointCasterCaches()
        {
            mPointCasterCandidates.clear();
            mPointBlocks.clear();
            mStaticPointCasters.clear();
            mDynamicPointCasters.clear();
        }

        // Plan one light's casters from the gathered source leaves: filter to
        // its box, synthesize light-relative leaves, and queue them like a
        // traversal's cull result.
        void planPointCastersFromViews(PointShadowSlot& slot)
        {
            const double r = std::max(slot.mRadius, 1.0);
            osg::ref_ptr<osg::RefMatrix> projection
                = new osg::RefMatrix(osg::Matrixd::ortho(-r, r, -r, r, -r, r));
            const osg::Matrixd toLight = osg::Matrixd::translate(-slot.mWorld);
            const auto near = [&](const osg::Vec3d& center, double radius) {
                return std::abs(center.x()) <= r + radius && std::abs(center.y()) <= r + radius
                    && std::abs(center.z()) <= r + radius;
            };
            for (const auto* source : mPointBlocks)
            {
                const auto& block = static_cast<const RestingBlock&>(*source->_drawable);
                for (const auto& member : block.members())
                {
                    if (!near(osg::Vec3d(member.mBound.center()) * block.world() - slot.mWorld, member.mBound.radius()))
                        continue;
                    const osg::Drawable* drawable = member.mGeometry.get();
                    const osg::Matrixd world = member.mPlace * block.world();
                    // The scene may show it too.
                    if (const auto found = mStaticPointCasters.find(drawable); found != mStaticPointCasters.end()
                        && std::any_of(found->second.begin(), found->second.end(), [&](const auto& entry) {
                               return entry.mGather == mPointGatherSerial
                                   && samePointCandidateTransform(entry.mWorld, world);
                           }))
                        continue;
                    osg::ref_ptr<osgUtil::RenderLeaf> leaf
                        = new osgUtil::RenderLeaf(const_cast<osg::Drawable*>(drawable), projection.get(),
                            new osg::RefMatrix(world * toLight), 0.0f, source->_traversalOrderNumber);
                    leaf->_parent = source->_parent;
                    slot.mSyntheticLeaves.emplace_back(leaf);
                    queueLeaf(*leaf, slot.mPlan, false);
                }
            }
            for (const auto& candidate : mPointCasterCandidates)
            {
                if (candidate.mBound)
                {
                    const osg::Vec3d center = candidate.mCenter - slot.mWorld;
                    if (std::abs(center.x()) > r + candidate.mRadius
                        || std::abs(center.y()) > r + candidate.mRadius
                        || std::abs(center.z()) > r + candidate.mRadius)
                        continue;
                }
                osg::ref_ptr<osg::RefMatrix> modelView = new osg::RefMatrix(candidate.mWorld * toLight);
                osg::ref_ptr<osgUtil::RenderLeaf> leaf = new osgUtil::RenderLeaf(
                    const_cast<osg::Drawable*>(candidate.mDrawable), projection.get(), modelView.get(), 0.0f,
                    candidate.mLeaf->_traversalOrderNumber);
                leaf->_parent = candidate.mLeaf->_parent;
                slot.mSyntheticLeaves.emplace_back(leaf);
                queueLeaf(*leaf, slot.mPlan, false, nullptr, false, &candidate.mWorld, candidate.mPointDynamic);
            }
        }

        // Everything that can change each of a light's six shadow faces. Anything
        // that may deform without changing its transform (skinning, morphs,
        // particles) makes the faces that see it unique to this frame.
        std::array<std::uint64_t, 6> pointShadowSignature(
            const PointShadowSlot& slot, unsigned index, unsigned faceSize, bool& anyDynamic) const
        {
            anyDynamic = false;
            std::uint64_t base = mixSignature(reinterpret_cast<std::uintptr_t>(slot.mSource), faceSize);
            base = mixSignature(base, mPointAtlasGeneration);
            {
                const float narrowed = static_cast<float>(slot.mRadius);
                std::uint32_t bits;
                std::memcpy(&bits, &narrowed, sizeof(bits));
                base = mixSignature(base, bits);
            }
            // Safety refresh roughly every two seconds, staggered per slot.
            base = mixSignature(base, (mSerial + index * 37) / 120);
            std::array<std::uint64_t, 6> faceCasters{};
            for (const auto& request : slot.mPlan.mLeaves)
            {
                const osg::Drawable* drawable = request.mLeaf ? request.mLeaf->_drawable.get() : nullptr;
                const auto* modelView = request.mLeaf ? request.mLeaf->_modelview.get() : nullptr;
                if (!drawable || !modelView)
                    continue;
                std::uint64_t caster = mixSignature(0, reinterpret_cast<std::uintptr_t>(drawable));
                // A rig changes only with its transform (hashed below) or its
                // pose; an idle actor whose pose repeats stays cached. Other
                // DYNAMIC data (morphs, scripts) has no revision to read, so
                // it keeps refreshing while a slot contains it. Cull callbacks
                // are not a signal: occlusion culling attaches them to ordinary
                // static drawables.
                const auto* renderGeometry = exactCast<SceneUtil::RigGeometry::RenderGeometry>(request.mGeometry);
                const bool dynamic = request.mParticles || !request.mGeometry || request.mPointDynamic
                    || drawable->getDataVariance() == osg::Object::DYNAMIC || renderGeometry;
                if (renderGeometry)
                    caster = mixSignature(caster, renderGeometry->getPoseRevision());
                else if (dynamic)
                    caster = mixSignature(caster, mSerial);
                anyDynamic = anyDynamic || dynamic;
                // Hash the world transform, not the light-relative one: a
                // flickering light's sub-texel wander must not invalidate every
                // face while its casters are unchanged. Large light movement
                // invalidates the faces explicitly (cullPointShadows).
                const osg::Matrixd world = request.mPointWorld
                    ? *request.mPointWorld
                    : osg::Matrixd(*modelView) * osg::Matrixd::translate(slot.mWorld);
                for (unsigned i = 0; i < 16; ++i)
                {
                    const float element = static_cast<float>(world.ptr()[i]);
                    std::uint32_t bits;
                    std::memcpy(&bits, &element, sizeof(bits));
                    caster = mixSignature(caster, bits);
                }
                // Same light-relative bound the face draw lists use.
                osg::BoundingSphere bound;
                if (request.mGeometry)
                {
                    const auto& source = culledBound(*request.mGeometry, request.mRig);
                    const auto& m = *modelView;
                    const double scale = std::sqrt(m(0, 0) * m(0, 0) + m(0, 1) * m(0, 1) + m(0, 2) * m(0, 2));
                    bound.set(osg::Vec3d(source.center()) * m, source.radius() * scale);
                }
                // Order-independent per-face accumulation: the candidate order
                // can vary between the main and sun-shadow views without any
                // caster having changed.
                for (unsigned face = 0; face < 6; ++face)
                    if (!bound.valid() || pointFaceVisible(face, bound.center(), bound.radius()))
                        faceCasters[face] += mixSignature(caster, 0x9e3779b97f4a7c15ull ^ face);
            }
            std::array<std::uint64_t, 6> faces;
            for (unsigned face = 0; face < 6; ++face)
                faces[face] = mixSignature(mixSignature(base, face), faceCasters[face]);
            return faces;
        }

        SceneUtil::LightManager* lightManager()
        {
            if (auto* found = mLightManager.get())
                return found;
            std::vector<std::pair<osg::Node*, unsigned>> pending{ { mViewer.getSceneData(), 0u } };
            while (!pending.empty())
            {
                auto [node, depth] = pending.back();
                pending.pop_back();
                if (!node)
                    continue;
                if (auto* manager = dynamic_cast<SceneUtil::LightManager*>(node))
                {
                    mLightManager = manager;
                    return manager;
                }
                if (auto* group = node->asGroup(); group && depth < 6)
                    for (unsigned i = 0; i < group->getNumChildren(); ++i)
                        pending.emplace_back(group->getChild(i), depth + 1);
            }
            return nullptr;
        }

        void selectPointLights(const osg::Vec3d& eye, bool exterior)
        {
            mPointShadowCount = 0;
            const auto& settings = Settings::shadows();
            auto* manager = lightManager();
            if (!mPbrActive || !manager || mFeatures.mPointShadows == 0
                || !(exterior ? settings.mPointLightShadowsExterior : settings.mPointLightShadowsInterior))
            {
                for (auto& slot : mPointSlots)
                {
                    slot.mSource = nullptr;
                    slot.mStrength = 0;
                    slot.mRenderedSignature = {};
                    slot.mFaceReuse = {};
                    slot.mReuse = false;
                    slot.mIncomplete = false;
                    slot.mClean = false;
                    slot.mCulledGeneration = 0;
                }
                return;
            }
            // Fade shadows in and out over about a third of a second.
            const double now = mViewer.getFrameStamp()->getReferenceTime();
            const double elapsed = mPointFadeTime > 0 ? std::clamp(now - mPointFadeTime, 0.0, 0.25) : 0.0;
            mPointFadeTime = now;
            const float step = static_cast<float>(elapsed / 0.3);
            // A light only deserves a slot if its influence can reach the view.
            osg::Polytope frustum;
            frustum.setToUnitFrustum();
            frustum.transformProvidingInverse(mViewer.getCamera()->getViewMatrix()
                * mViewer.getCamera()->getProjectionMatrix());
            // Spells have slots of their own after those of lasting lights.
            const unsigned limit = pointShadowLimit(), rows = pointShadowRows();
            // Lowering the count frees slots beyond it (their atlas rows go away).
            for (unsigned i = rows; i < mPointSlots.size(); ++i)
            {
                mPointSlots[i].mSource = nullptr;
                mPointSlots[i].mStrength = 0;
                mPointSlots[i].mRenderedSignature = {};
                mPointSlots[i].mFaceReuse = {};
                mPointSlots[i].mReuse = false;
                mPointSlots[i].mIncomplete = false;
                mPointSlots[i].mClean = false;
                mPointSlots[i].mCulledGeneration = 0;
            }
            const double multiplier = manager->getPointLightRadiusMultiplier();
            const double reach = Settings::shaders().mMaximumLightDistance > 0
                ? std::min<double>(Settings::shaders().mMaximumLightDistance, 4096)
                : 4096;
            const auto frame = mViewer.getFrameStamp()->getFrameNumber();
            mPointCandidates.clear();
            for (const auto& transform : manager->getLights())
            {
                auto* source = transform.mLightSource;
                if (!source || source->getEmpty() || !source->getCastsShadows() || !(source->getRadius() > 0))
                    continue;
                const auto& diffuse = source->getLight(frame)->getDiffuse();
                // Negative (darkening) lights and nearly black lights cast nothing.
                const double brightness = std::max({ diffuse.r(), diffuse.g(), diffuse.b() });
                if (!(brightness > 0.02))
                    continue;
                const osg::Vec3d position = transform.mWorldMatrix.getTrans();
                const double radius = source->getRadius() * multiplier;
                const double distance = (position - eye).length();
                if (!std::isfinite(distance) || distance - radius > reach)
                    continue;
                const bool visible = frustum.contains(osg::BoundingSphere(osg::Vec3f(position), radius));
                double score = radius * std::min(brightness, 2.0) / std::max(distance, radius * 0.25 + 16);
                // Hysteresis: keep the current set stable while walking past lights.
                if (std::any_of(mPointSlots.begin(), mPointSlots.end(),
                        [&](const auto& slot) { return slot.mSource == source; }))
                    score *= 1.5;
                mPointCandidates.push_back({ source, position, radius, visible ? score : 0.0 });
            }
            std::sort(mPointCandidates.begin(), mPointCandidates.end(), [](const auto& a, const auto& b) {
                return a.mSource->isSpell() != b.mSource->isSpell() ? b.mSource->isSpell() : a.mScore > b.mScore;
            });
            // The best of each kind first.
            const std::size_t lasting = std::count_if(mPointCandidates.begin(), mPointCandidates.end(),
                [](const auto& candidate) { return !candidate.mSource->isSpell(); });
            if (lasting > limit)
                mPointCandidates.erase(mPointCandidates.begin() + limit, mPointCandidates.begin() + lasting);
            const std::size_t wanted
                = std::min<std::size_t>(std::min<std::size_t>(lasting, limit) + rows - limit, mPointCandidates.size());
            const auto desired = [&](const SceneUtil::LightSource* source) {
                for (std::size_t i = 0; i < wanted; ++i)
                    if (mPointCandidates[i].mSource == source && mPointCandidates[i].mScore > 0)
                        return true;
                return false;
            };
            // Slots keep their atlas row while active. A light leaving the set
            // fades out before its slot is reused; newcomers fade in.
            for (auto& slot : mPointSlots)
            {
                if (!slot.mSource)
                    continue;
                const auto found = std::find_if(mPointCandidates.begin(), mPointCandidates.end(),
                    [&](const auto& candidate) { return candidate.mSource == slot.mSource; });
                if (found == mPointCandidates.end())
                {
                    slot.mSource = nullptr; // Removed or out of range: never dereference it again.
                    slot.mStrength = 0;
                    slot.mRenderedSignature = {};
                    slot.mFaceReuse = {};
                    slot.mReuse = false;
                    slot.mIncomplete = false;
                    slot.mClean = false;
                    slot.mCulledGeneration = 0;
                    continue;
                }
                slot.mWorld = found->mPosition;
                slot.mRadius = found->mRadius;
                slot.mStrength = std::clamp(slot.mStrength + (desired(slot.mSource) ? step : -step), 0.f, 1.f);
                if (slot.mStrength <= 0 && !desired(slot.mSource))
                {
                    slot.mSource = nullptr;
                    slot.mRenderedSignature = {};
                    slot.mFaceReuse = {};
                    slot.mReuse = false;
                    slot.mIncomplete = false;
                    slot.mClean = false;
                    slot.mCulledGeneration = 0;
                }
            }
            for (std::size_t i = 0; i < wanted; ++i)
            {
                const auto& candidate = mPointCandidates[i];
                if (candidate.mScore <= 0
                    || std::any_of(mPointSlots.begin(), mPointSlots.end(),
                        [&](const auto& slot) { return slot.mSource == candidate.mSource; }))
                    continue;
                const bool spell = candidate.mSource->isSpell();
                const auto begin = mPointSlots.begin() + (spell ? limit : 0);
                const auto end = mPointSlots.begin() + (spell ? rows : limit);
                const auto free = std::find_if(begin, end, [](const auto& slot) { return !slot.mSource; });
                if (free == end)
                    continue; // Waits for an outgoing light to finish fading.
                free->mSource = candidate.mSource;
                free->mClean = false;
                free->mWorld = candidate.mPosition;
                free->mRadius = candidate.mRadius;
                free->mStrength = elapsed > 0 && !spell ? 0.f : 1.f;
                free->mHollow = spell ? candidate.mSource->getSpellHollow() : 0.f;
                // A reassigned row must render every face for the new light
                // before any tile can be reused.
                free->mRenderedSignature = {};
                free->mFaceReuse = {};
                free->mReuse = false;
                free->mIncomplete = false;
                free->mCulledGeneration = 0;
            }
            for (unsigned i = 0; i < mPointSlots.size(); ++i)
                if (mPointSlots[i].mSource)
                    mPointShadowCount = i + 1;
        }

        // One box cull per light around its sphere of influence; every cube
        // face reuses the result with its own projection.
        void cullPointCasters(PointShadowSlot& slot, bool exterior, unsigned faceSize)
        {
            auto* root = lightManager();
            if (!root)
                return;
            if (!slot.mCull)
            {
                slot.mCamera = new osg::Camera;
                slot.mCamera->setName("PointShadowCamera");
                slot.mCamera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
                slot.mCull = new osgUtil::CullVisitor;
                slot.mGraph = new osgUtil::StateGraph;
                slot.mStage = new osgUtil::RenderStage;
                slot.mStage->setCamera(slot.mCamera);
                slot.mViewport = new osg::Viewport;
            }
            const double r = std::max(slot.mRadius, 1.0);
            const osg::Matrixd view = osg::Matrixd::translate(-slot.mWorld);
            const osg::Matrixd box = osg::Matrixd::ortho(-r, r, -r, r, -r, r);
            slot.mCamera->setViewMatrix(view);
            slot.mCamera->setProjectionMatrix(box);
            slot.mViewport->setViewport(0, 0, faceSize, faceSize);
            unsigned mask = Mask_Scene | Mask_Object | Mask_Static | Mask_Actor | Mask_Player;
            if (exterior)
                mask |= Mask_Terrain; // Paged statics live under the terrain quadtree.
            auto* cv = slot.mCull.get();
            cv->reset();
            slot.mGraph->clean();
            slot.mStage->reset();
            cv->setFrameStamp(mViewer.getFrameStamp());
            // Like SceneView::cull: skeletons record the cull traversal number
            // to decide whether SemiActive actors (NPCs) animate. Left at
            // UNINITIALIZED_FRAME_NUMBER it overflows that check and freezes them.
            cv->setTraversalNumber(mViewer.getFrameStamp()->getFrameNumber());
            cv->setTraversalMask(mask);
            cv->setCullMask(mask);
            cv->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING);
            cv->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
            cv->setRenderInfo(mSceneViews[mScene]->getRenderInfo());
            cv->setStateGraph(slot.mGraph.get());
            cv->setRenderStage(slot.mStage.get());
            slot.mStage->setViewport(slot.mViewport.get());
            slot.mStage->setInitialViewMatrix(new osg::RefMatrix(view));
            cv->pushViewport(slot.mViewport.get());
            cv->pushProjectionMatrix(new osg::RefMatrix(box));
            cv->pushModelViewMatrix(new osg::RefMatrix(view), osg::Transform::ABSOLUTE_RF);
            root->accept(*cv);
            cv->popModelViewMatrix();
            cv->popProjectionMatrix();
            cv->popViewport();
            slot.mStage->sort();
            slot.mGraph->prune();
        }

        // Atlas rows follow the configured light count, not the maximum: 16
        // rows of 512-pixel faces would be a ~100 MiB depth image.
        void ensurePointAtlas(unsigned faceSize)
        {
            const unsigned rows = pointShadowRows();
            if (mPointAtlas && mPointAtlasFace == faceSize && mPointAtlasRows == rows)
                return;
            if (mPointAtlasDepth)
                mReplacedTextures.emplace_back(std::move(mPointAtlasDepth));
            if (mPointAtlas)
                mReplacedTextures.emplace_back(std::move(mPointAtlas));
            Render::SamplerState sampling;
            sampling.mWrapS = sampling.mWrapT = Render::TextureWrap::Clamp;
            sampling.mMinFilter = sampling.mMagFilter = Render::TextureFilter::Nearest;
            sampling.mUseMipmaps = false;
            mPointAtlas = std::make_unique<GpuTexture>(backend());
            mPointAtlas->mHandle = backend().createRenderTarget(
                6 * faceSize, rows * faceSize, sampling, Render::TargetFormat::ShadowMap);
            mPointAtlasDepth = std::make_unique<GpuTexture>(backend());
            mPointAtlasDepth->mHandle = backend().depthTexture(mPointAtlas->mHandle);
            mPointAtlasFace = faceSize;
            mPointAtlasRows = rows;
            ++mPointAtlasGeneration; // A new atlas holds no cached rows.
            for (auto& slot : mPointSlots)
            {
                slot.mRenderedSignature = {};
                slot.mFaceReuse = {};
                slot.mReuse = false;
                slot.mClean = false;
            }
        }

        // Long first-frame preparation (cold caches, a fresh cell) must keep the
        // window's message queue alive, or Windows and OpenMW's crash monitor
        // report the game as frozen after 5 s.
        // (With threaded preparation the owner thread keeps pumping itself.)
        void pumpWhilePreparing() const
        {
            if (!mOnFrameThread)
                keepWindowResponsive();
        }

        static void keepWindowResponsive()
        {
            static auto last = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(200))
                return;
            last = now;
            SDL_PumpEvents();
        }

        static unsigned spellShadows() { return Settings::shaders().mVulkanMagic ? 2 : 0; }

        static unsigned pointShadowLimit()
        {
            return static_cast<unsigned>(std::clamp<int>(Settings::shadows().mPointLightShadowCount, 1,
                static_cast<int>(Render::PointShadowSet::MaxLights - spellShadows())));
        }

        static unsigned pointShadowRows() { return pointShadowLimit() + spellShadows(); }

        unsigned pointFaceSize() const
        {
            return static_cast<unsigned>(std::clamp<int>(Settings::shadows().mPointLightShadowResolution, 128, 1024));
        }

        // Owner thread, after the main cull and with no frame in preparation:
        // choose lights and cull their casters.
        void cullPointShadows(const osg::Vec3d& eye, bool exterior)
        {
            selectPointLights(eye, exterior);
            const bool fromViews = exterior && mSwitches.mPointCastersFromViews;
            if (!mPointShadowCount || !fromViews)
                clearPointCasterCaches();
            const auto faceSize = pointFaceSize();
            // Settle the atlas before planning: a new atlas invalidates every
            // tile, which cull skipping below must know about.
            if (mPointShadowCount)
                ensurePointAtlas(faceSize);
            mPointShadowCaching = Settings::shadows().mPointLightShadowCaching;
            for (unsigned i = 0; i < mPointShadowCount; ++i)
            {
                auto& slot = mPointSlots[i];
                slot.mCulled = false;
                slot.mFromViews = false;
                slot.mPlan.clear();
                slot.mSyntheticLeaves.clear();
                if (!slot.mSource)
                    continue;
                // A light that has not moved and whose faces all matched last
                // time only needs an occasional caster cull to notice new or
                // moved casters. A slot whose casters can change (actors,
                // morphs) refreshes on a shorter staggered cadence; reusing
                // the cached faces between updates keeps a room with many
                // static lights cheap even while actors animate.
                // Flames that wander redraw on that cadence too, in turns, so
                // that their shadows waver at an even cost; other lights once
                // they have moved by half a shadow-map texel.
                const bool cacheReady = mPointShadowCaching && !slot.mIncomplete
                    && slot.mCulledGeneration == mPointAtlasGeneration && slot.mCulledRadius == slot.mRadius;
                bool refresh = !cacheReady;
                if (cacheReady)
                {
                    const double texel = 2.0 * std::max(slot.mRadius, 1.0) / static_cast<double>(faceSize);
                    const bool flame = slot.mSource->getFlickerOffset().length2() > 0;
                    // The shader matches lights within 2 units.
                    const double tolerance = flame ? 1.5 : std::min(0.5 * texel, 1.9);
                    const double moved = (slot.mWorld - slot.mCulledWorld).length();
                    const bool wanders = flame && moved > 0.02;
                    if (moved > tolerance || (wanders && (mSerial + i) % kPointShadowDynamicInterval == 0))
                        refresh = true;
                    else
                    {
                        // The shadows are looked up from where they were drawn
                        // from: from anywhere else, walls close by would lie
                        // behind their own image, in patches that come and go.
                        slot.mWorld = slot.mCulledWorld;
                        // Static slots need every face to have matched before
                        // they may skip; a dynamic slot always refreshes on its
                        // cadence even when the last cull redrew some faces.
                        const unsigned interval = slot.mDynamic ? kPointShadowDynamicInterval : 8;
                        const bool maySkip = slot.mDynamic || slot.mClean || wanders;
                        if (maySkip && (mSerial + i) % interval != 0)
                        {
                            slot.mFaceReuse.fill(true);
                            slot.mReuse = true;
                            continue;
                        }
                    }
                }
                if (refresh && mPointShadowCaching)
                {
                    slot.mRenderedSignature = {};
                    slot.mFaceReuse.fill(false);
                    slot.mReuse = false;
                    slot.mClean = false;
                    slot.mCulledWorld = slot.mWorld;
                    slot.mCulledRadius = slot.mRadius;
                    slot.mCulledGeneration = mPointAtlasGeneration;
                }
                if (fromViews)
                {
                    // Take casters from the main and sun shadow views later.
                    if (!slot.mStage)
                        slot.mStage = new osgUtil::RenderStage;
                    slot.mStage->reset();
                    if (slot.mGraph)
                        slot.mGraph->clean();
                    slot.mFromViews = true;
                }
                else
                    cullPointCasters(slot, exterior, faceSize);
                slot.mCulled = true;
            }
        }

        // Planning phase: queue the culled casters with the main batch, so
        // caster meshes and images prepare alongside the scene.
        void planPointShadows()
        {
            const auto faceSize = pointFaceSize();
            bool gather = false;
            for (unsigned i = 0; i < mPointShadowCount && !gather; ++i)
            {
                const auto& slot = mPointSlots[i];
                gather = slot.mSource && slot.mCulled && slot.mFromViews;
            }
            if (gather)
                gatherPointCasters();
            for (unsigned i = 0; i < mPointShadowCount; ++i)
            {
                auto& slot = mPointSlots[i];
                if (!slot.mSource || !slot.mCulled)
                    continue;
                slot.mPlan.clear();
                mShadowCasting = true;
                mPointShadowCapture = true;
                mProjectionOutput = nullptr;
                mDistortionOutput = nullptr;
                mStreamMaterialTextures = false;
                mCurrentStage = slot.mStage.get();
                if (slot.mFromViews)
                    planPointCastersFromViews(slot);
                else
                    bin(*slot.mStage, slot.mPlan);
                mPointShadowCapture = false;
                mShadowCasting = false;
                // Unchanged since its last render: keep the atlas row as is.
                bool dynamic = false;
                slot.mSignature = pointShadowSignature(slot, i, faceSize, dynamic);
                slot.mReuse = true;
                unsigned changedFaces = 0;
                for (unsigned face = 0; face < 6; ++face)
                {
                    const bool hadSignature = slot.mRenderedSignature[face] != 0;
                    const bool changed = hadSignature && slot.mSignature[face] != slot.mRenderedSignature[face];
                    if (changed)
                        ++changedFaces;
                    slot.mFaceReuse[face] = mPointShadowCaching && hadSignature && !changed;
                    slot.mReuse = slot.mReuse && slot.mFaceReuse[face];
                }
                // Casters whose transform changes while their variance is static
                // (armour on actors, animated props, re-culled shared geometry)
                // keep the dynamic cadence so they do not redraw every frame.
                slot.mDynamic = dynamic || changedFaces > 0;
                slot.mClean = slot.mReuse;
            }
        }

        // After asset preparation: build caster draws and the six face lists.
        void assemblePointShadows()
        {
            if (!mPointShadowCount)
                return;
            const auto faceSize = pointFaceSize();
            ensurePointAtlas(faceSize);
            for (unsigned i = 0; i < mPointShadowCount; ++i)
            {
                auto& slot = mPointSlots[i];
                slot.mDraws.clear();
                slot.mCasters.clear();
                for (auto& face : slot.mFaces)
                    face.clear();
                if (!slot.mSource || slot.mReuse)
                    continue; // Cached rows need no caster draws this frame.
                mCurrentStage = slot.mStage.get();
                mParticleOccurrences.clear();
                mClipPlane.reset();
                mProjectionOutput = nullptr;
                mShadowCasting = true;
                Render::reserveFor(slot.mDraws, slot.mPlan.mLeaves.size());
                slot.mIncomplete = false;
                for (const auto& request : slot.mPlan.mLeaves)
                {
                    const auto before = slot.mDraws.size();
                    const auto result = leaf(request, slot.mDraws);
                    if (slot.mDraws.size() == before)
                    {
                        // Casters that never cast (see leaf) do not hold the
                        // row back from being cached.
                        slot.mIncomplete
                            = slot.mIncomplete || (result == LeafResult::Pending && request.mGeometry != nullptr);
                        continue;
                    }
                    osg::BoundingSphere bound;
                    if (request.mGeometry)
                    {
                        const auto& source = culledBound(*request.mGeometry, request.mRig);
                        const auto& m = *request.mLeaf->_modelview;
                        const double scale
                            = std::sqrt(m(0, 0) * m(0, 0) + m(0, 1) * m(0, 1) + m(0, 2) * m(0, 2));
                        bound.set(osg::Vec3d(source.center()) * m, source.radius() * scale);
                    }
                    // One leaf may emit several draws: keep caster data per draw.
                    for (auto k = before; k < slot.mDraws.size(); ++k)
                        slot.mCasters.emplace_back(request.mLeaf->_modelview.get(), bound);
                }
                mShadowCasting = false;
                for (unsigned face = 0; face < 6; ++face)
                    if (!slot.mFaceReuse[face]) // A cached face keeps its atlas tile.
                        mPointFaceJobs.emplace_back(&slot, face);
            }
            // Each face list is a pure function of its slot's caster draws
            // and owns its output: with OPENMW_VULKAN_PARALLEL_ASSEMBLE the
            // worker threads build them side by side.
            if (mSwitches.mParallelAssemble && mAssetWorkers.workerCount() && mPointFaceJobs.size() > 1)
                mAssetWorkers.run(
                    mPointFaceJobs.size(),
                    [](void* context, std::size_t index) {
                        const auto& [slot, face] = static_cast<Impl*>(context)->mPointFaceJobs[index];
                        buildPointFace(*slot, face);
                    },
                    this);
            else
                for (const auto& [slot, face] : mPointFaceJobs)
                    buildPointFace(*slot, face);
            mPointFaceJobs.clear();
        }

        // One cube face's draws: the casters its pyramid can see, projected
        // for that face. Reads the slot's caster draws; writes only mFaces[face].
        static void buildPointFace(PointShadowSlot& slot, unsigned face)
        {
            auto& draws = slot.mFaces[face];
            draws.clear();
            const double far = std::max(slot.mRadius, PointShadowNear + 1);
            const auto projection = pointFaceProjection(face, PointShadowNear, far);
            for (std::size_t j = 0; j < slot.mDraws.size(); ++j)
            {
                const auto& [modelView, bound] = slot.mCasters[j];
                if (bound.valid() && !pointFaceVisible(face, bound.center(), bound.radius()))
                    continue;
                // Whoever a spell is around does not stand in its light.
                if (slot.mHollow > 0 && bound.valid() && bound.center().length() < slot.mHollow && bound.radius() < 120)
                    continue;
                auto& draw = draws.emplace_back(slot.mDraws[j]);
                draw.mClipFromModel = matrix(*modelView * projection);
                draw.mDoubleSided = true;
                draw.mFlipWinding = false;
            }
        }

        std::shared_ptr<Render::PointShadowSet> pointShadowSet(const osg::Matrixd& viewMatrix)
        {
            if (!mPointShadowCount || !mPointAtlasDepth)
                return {};
            if (!mPointShadowSet)
                mPointShadowSet = std::make_shared<Render::PointShadowSet>();
            auto& set = *mPointShadowSet;
            set = {};
            const auto faceSize = static_cast<float>(mPointAtlasFace);
            set.mAtlas = mPointAtlasDepth->mHandle;
            set.mCount = mPointShadowCount;
            set.mFaceSize = faceSize;
            set.mNear = static_cast<float>(PointShadowNear);
            set.mAtlasSize = { 6 * faceSize, static_cast<float>(mPointAtlasRows) * faceSize };
            osg::Matrixd inverse;
            if (!inverse.invert(viewMatrix))
                return {};
            set.mViewToWorld = matrix(inverse);
            for (unsigned i = 0; i < mPointShadowCount; ++i)
            {
                const auto& slot = mPointSlots[i];
                // Free slots keep their row but can never match a light.
                const auto position = slot.mSource ? slot.mWorld * viewMatrix : osg::Vec3d(1e30, 1e30, 1e30);
                set.mLights[i] = { static_cast<float>(position.x()), static_cast<float>(position.y()),
                    static_cast<float>(position.z()), static_cast<float>(slot.mRadius) };
                set.mStrength[i] = slot.mSource ? slot.mStrength : 0.f;
            }
            static const bool pointLog = std::getenv("OPENMW_DEBUG_POINT_LOG") != nullptr;
            if (pointLog && mSerial % 300 == 0)
                logPointShadows(set);
            return mPointShadowSet;
        }

        // Diagnostics: compare each shadow slot with the light positions the
        // window draws actually carry; the shader matches them within 2 units.
        void logPointShadows(const Render::PointShadowSet& set) const
        {
            Log(Debug::Info) << "Point shadows: count " << set.mCount << ", face " << set.mFaceSize << ", candidates "
                             << mPointCandidates.size();
            for (unsigned i = 0; i < set.mCount; ++i)
            {
                const auto& slot = mPointSlots[i];
                const osg::Vec3f position(set.mLights[i][0], set.mLights[i][1], set.mLights[i][2]);
                float nearest = std::numeric_limits<float>::max();
                std::size_t draws = 0;
                for (std::size_t v = 0; v < mViewCount; ++v)
                {
                    if (!mViews[v].mWindow)
                        continue;
                    for (const auto& draw : mViews[v].mDraws)
                    {
                        if (!draw.mLights)
                            continue;
                        ++draws;
                        for (const auto& light : draw.mLights->mPoints)
                            nearest = std::min(nearest,
                                (osg::Vec3f(light.mPosition[0], light.mPosition[1], light.mPosition[2]) - position)
                                    .length());
                    }
                }
                std::size_t faceDraws = 0;
                for (const auto& face : slot.mFaces)
                    faceDraws += face.size();
                Log(Debug::Info) << "  slot " << i << ": " << (slot.mSource ? "light" : "empty") << " world "
                                 << slot.mWorld << " view " << position << " radius " << slot.mRadius << " strength "
                                 << set.mStrength[i] << (slot.mReuse ? " cached" : " rendered") << ", caster leaves "
                                 << slot.mPlan.mLeaves.size() << ", face draws " << faceDraws
                                 << ", nearest scene light " << nearest << " over " << draws << " lit draws";
            }
        }

        void appendPointShadowPasses()
        {
            for (unsigned i = 0; i < mPointShadowCount; ++i)
            {
                auto& slot = mPointSlots[i];
                if (!slot.mSource)
                {
                    slot.mRenderedSignature = {};
                    continue;
                }
                for (unsigned face = 0; face < 6; ++face)
                {
                    if (slot.mFaceReuse[face])
                    {
                        ++mPointShadowRowsCached; // Counts faces.
                        continue;
                    }
                    mPasses.push_back({ slot.mFaces[face], mPointAtlas->mHandle, { 1, 1, 1, 1 }, true,
                        { face * mPointAtlasFace, i * mPointAtlasFace, mPointAtlasFace, mPointAtlasFace } });
                    mPasses.back().mLabel = "Point light shadows";
                    slot.mRenderedSignature[face] = slot.mIncomplete ? 0 : slot.mSignature[face];
                    ++mPointShadowRowsRendered;
                }
            }
        }

        struct FrameTiming
        {
            using Clock = std::chrono::steady_clock;
            Clock::time_point mStart = Clock::now();
            Clock::time_point mPhase = mStart;
            std::array<double, 5> mMilliseconds{};
            // Time since the previous frame left the renderer.
            double mOutside = 0;
            // Submitted on the submission thread: mMilliseconds[3] is that
            // thread's time, mEnd when the owner thread left the renderer and
            // mJoinWait how long it later waited for the submission.
            bool mAsync = false;
            Clock::time_point mEnd{};
            double mJoinWait = 0;
            // Prepared and submitted on the frame thread.
            bool mPipelined = false;
            double mExclusive = 0;
            bool mHeld = false;
            void finish(unsigned index)
            {
                const auto now = Clock::now();
                mMilliseconds[index] = std::chrono::duration<double, std::milli>(now - mPhase).count();
                mPhase = now;
            }
        };

        void reportSlowFrame(const FrameTiming& timing)
        {
            const auto now = FrameTiming::Clock::now();
            // Owner-thread time. An asynchronously submitted frame is reported
            // when the next one starts; the simulation in between is not its.
            const double total = timing.mAsync
                ? std::chrono::duration<double, std::milli>(timing.mEnd - timing.mStart).count() + timing.mJoinWait
                    + (timing.mPipelined ? 0 : timing.mMilliseconds[4])
                : std::chrono::duration<double, std::milli>(now - timing.mStart).count();
            const double outside = timing.mOutside;
            const double sinceSubmit = mLastSubmit == FrameTiming::Clock::time_point{}
                ? 0
                : std::chrono::duration<double, std::milli>(now - mLastSubmit).count();
            const bool waiting
                = !mFrameSubmitted && sinceSubmit >= 250 && !(SDL_GetWindowFlags(mWindow) & SDL_WINDOW_MINIMIZED);
            if ((total >= 20 || timing.mMilliseconds[2] >= 16 || outside >= 250 || waiting || mPeriodicTimings)
                && now >= mNextSlowFrameReport)
            {
                mNextSlowFrameReport = now + std::chrono::seconds(mPeriodicTimings ? 2 : 5);
                const auto& phases = timing.mMilliseconds;
                std::size_t pbrDraws = 0, reflectionDraws = 0;
                if (mFrameSubmitted)
                    for (std::size_t index = 0; index < mViewCount; ++index)
                    {
                        const auto& view = mViews[index];
                        if (view.mReflection)
                            reflectionDraws += view.mDraws.size();
                        pbrDraws += std::count_if(
                            view.mDraws.begin(), view.mDraws.end(), [](const auto& draw) { return draw.mPbr; });
                    }
                Log(Debug::Warning) << "Vulkan slow frame: renderer=" << total << "ms, outside=" << outside
                                    << "ms, ready=" << phases[0] << "ms, cull=" << phases[1]
                                    << "ms, prepare=" << phases[2] << "ms, submit=" << phases[3]
                                    << (timing.mPipelined ? "ms (prepared and submitted on the frame thread; owner waited "
                                           : timing.mAsync ? "ms (submission thread; owner waited " : "ms (")
                                    << timing.mJoinWait << "ms), retire=" << phases[4]
                                    << "ms, since submit=" << sinceSubmit
                                    << "ms, last submitted draws=" << mLastSubmittedDraws << ", views=" << mViewCount
                                    << ", PBR scene draws=" << pbrDraws << ", reflection draws=" << reflectionDraws
                                    << ", point shadow faces rendered/cached=" << mPointShadowRowsRendered << "/"
                                    << mPointShadowRowsCached
                                    << ", composites=" << mCompositeViewCount << ", mesh uploads=" << mMeshChanges
                                    << ", image uploads=" << mImageChanges << ", retirement cache=" << mRetireName
                                    << ", retired=" << mRetired << ", prepare scene=" << mPrepare.mScene
                                    << "ms effects=" << mPrepare.mEffects << "ms overlay=" << mPrepare.mOverlay
                                    << "ms (nested mesh=" << mPrepare.mMeshes << "ms texture=" << mPrepare.mTextures
                                    << "ms target=" << mPrepare.mTargets << "ms; texture CPU=" << mPrepare.mTextureCpu
                                    << "ms create/stage=" << mPrepare.mTextureCreate
                                    << "ms conversions=" << mPrepare.mImageConversions
                                    << " staged=" << mPrepare.mTextureStagedBytes / 1048576.0
                                    << "MiB, resident bindings=" << mPrepare.mTextureBindingHits
                                    << ", slowest texture=" << mPrepare.mSlowestTextureMs << "ms ("
                                    << mPrepare.mSlowestTextureWidth << "x" << mPrepare.mSlowestTextureHeight << ", "
                                    << mPrepare.mSlowestTextureBytes / 1048576.0 << "MiB)"
                                    << "), mesh builds=" << mPrepare.mMeshBuilds
                                    << ", stream updates=" << mPrepare.mMeshUpdates
                                    << ", particles=" << mPrepare.mParticles << "ms (lock=" << mPrepare.mParticleWait
                                    << "ms), native states=" << mPrepare.mStateBindings
                                    << ", transforms=" << mPrepare.mTransforms;
                Log(Debug::Warning) << "Vulkan scene CPU detail (nested): plan=" << mPrepare.mPlan
                                    << "ms assembly=" << mPrepare.mAssembly << "ms material=" << mPrepare.mMaterials
                                    << "ms transform=" << mPrepare.mTransformWork << "ms";
                logMeshConversion(Debug::Warning, true);
                const auto submission = backend().drawDiagnostics();
                const auto [cullSkins, demandSkins] = SceneUtil::RigGeometry::takeSkinCounts();
                Log(Debug::Warning) << "Vulkan draw submission: logical draws=" << submission.mLogicalDraws
                                    << ", draw calls=" << submission.mDrawCalls
                                    << " (indirect=" << submission.mIndirectCalls << " covering "
                                    << submission.mIndirectCommands << " commands), state binds="
                                    << submission.mStateBinds << ", prepass draws=" << submission.mPrepassDraws
                                    << ", bindless=" << submission.mBindless
                                    << ", indirect=" << submission.mIndirect
                                    << "; CPU skins since last report: cull=" << cullSkins
                                    << " demand=" << demandSkins;
                mPointShadowRowsRendered = mPointShadowRowsCached = 0;
                const auto diagnostics = backend().effectDiagnostics();
                if (diagnostics.mGpuAvailable)
                {
                    Log gpu(Debug::Warning);
                    gpu << "Vulkan completed GPU timings (delayed): ";
                    for (const auto& region : diagnostics.mGpu)
                        gpu << region.mName << "=" << region.mMilliseconds << "ms ";
                }
            }
            // (An asynchronous frame left the renderer when it was kicked.)
            if (!timing.mAsync)
                mLastFrameEnd = FrameTiming::Clock::now();
        }

        // ---- Frame flow --------------------------------------------------
        // The owner (simulation) thread culls. Turning the cull result into
        // draws ("prepare") and submitting them runs either on the owner
        // thread too, with only submission on the frame thread, or, with
        // OPENMW_VULKAN_THREADED_PREPARE, wholly on the frame thread while the
        // owner simulates and culls the next frame.
        //
        // The threaded mode follows OSG's DrawThreadPerContext, which the
        // scene graph is built for (double-buffered state sets, rig and morph
        // geometry, GUI vertex buffers; particle systems lock):
        //  - Two scene views alternate by frame parity. The frame thread reads
        //    one frame's cull result (render stages, state graphs, leaves and
        //    what they reference) while the owner culls into the other.
        //  - The owner hands a frame over only once the frame before is
        //    complete, so a cull result is never reused while still read, and
        //    data written every second frame is not written under a reader.
        //  - A frame with DYNAMIC objects (data rewritten in place every
        //    frame, such as video) is completed before the owner goes on.
        //  - Between that wait and the hand-over nothing else runs: the owner
        //    may use the backend and every cache (beginFrame). Everything that
        //    needs both the live scene and renderer state happens there:
        //    point-light caster culls, the frame's light list, the camera and
        //    settings snapshot. What the frame thread still needs from the
        //    live scene graph it asks the owner for (classifyOnOwner).
        // Members are therefore written either by the owner inside that
        // exclusive section, or by whoever prepares the frame; mCull* and the
        // scene views belong to the owner alone.

        // Wait for a frame still on the frame thread and complete it. Required
        // before any backend call and before changing anything a frame job
        // uses; the exclusive section of render() starts with it.
        void syncBackend() { finishSubmittedFrame(); }

        void finishSubmittedFrame()
        {
            if (!mSubmitPending)
                return;
            mSubmitPending = false;
            const bool pipelined = mPendingPipelined;
            struct Release
            {
                Impl& mOwner;
                bool mActive;
                // Replaced textures stayed alive for the passes recorded.
                ~Release()
                {
                    if (mActive)
                        mOwner.mReplacedTextures.clear();
                }
            } release{ *this, !pipelined };
            auto& timing = mPendingTiming;
            const auto waitStart = FrameTiming::Clock::now();
            double milliseconds = 0;
            // May rethrow the job's exception. A long first frame (cold caches)
            // must not let the window appear frozen meanwhile.
            bool submitted = false;
            try
            {
                submitted = mSubmit.join(milliseconds, [] { keepWindowResponsive(); });
            }
            catch (...)
            {
                classifyOnOwner();
                throw;
            }
            classifyOnOwner();
            const auto joined = FrameTiming::Clock::now();
            timing.mJoinWait = std::chrono::duration<double, std::milli>(joined - waitStart).count();
            mLastOwner = { timing.mJoinWait, timing.mOutside, timing.mExclusive, timing.mHeld ? 1.0 : 0.0 };
            if (!pipelined)
            {
                timing.mMilliseconds[3] = milliseconds;
                timing.mPhase = joined;
                finishFrame(timing, submitted);
            }
            reportSlowFrame(timing);
        }

        void resetFrame()
        {
            mFrameSubmitted = false;
            mMeshChanges = 0;
            mImageChanges = 0;
            mPrepare = {};
            mViewCount = 0;
            mCompositeViewCount = 0;
            mPbrCompositeBudget = 4;
        }

        // Owner thread, before the cull that shows them: what moves the flags.
        void prepareCloth()
        {
            // Hair and robes: less wind than flags get, as people shelter each other and themselves.
            SceneUtil::Swing::beginFrame(Settings::shaders().mVulkanSwing && Settings::shaders().mGpuSkinning,
                mViewer.getFrameStamp()->getSimulationTime(), mViewer.getCamera()->getInverseViewMatrix().getTrans(),
                mFrameExterior ? osg::Vec3f(mFrameWindWay * (70 * 3.5 * mFrameWind)) : osg::Vec3f());
            SceneUtil::ClothBody::setEnabled(Settings::shaders().mVulkanCloth);
            if (!Settings::shaders().mVulkanCloth)
                return;
            // Metres a second: a breath of air at the least, 8 in a blight storm.
            const double speed = mFrameExterior ? 70 * (0.9 + 7.5 * mFrameWind) : 8;
            SceneUtil::ClothBody::wind().advance(mViewer.getFrameStamp()->getSimulationTime(), mFrameWindWay, speed);
            SceneUtil::ClothBody::setProbe([](const osg::Vec3f& from, const osg::Vec3f& to) {
                const auto hit = MWBase::Environment::get().getWorld()->getRayCasting()->castRay(from, to,
                    MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Door);
                return hit.mHit ? (hit.mHitPos - from).length() / std::max((to - from).length(), 1e-3f) : 1.f;
            });
        }

        // Owner thread: cull the scene into one of the scene views. Touches
        // nothing a frame in preparation uses.
        void cullScene(unsigned scene)
        {
            mScene = scene;
            auto* camera = mViewer.getCamera();
            if (auto* manager = lightManager())
            {
                // Open flames move only near the main view (keeps distant
                // point-light shadows cacheable).
                osg::Vec3d eye, center, up;
                camera->getViewMatrixAsLookAt(eye, center, up);
                manager->setFlickerEye(osg::Vec3f(eye));
            }
            mGuiCulled.clear();
            mCullDynamic = false;
            auto* gui = MyGUIPlatform::RenderManager::getInstancePtr();
            struct ResetSink
            {
                MyGUIPlatform::RenderManager* mGui;
                ~ResetSink()
                {
                    if (mGui)
                        mGui->setDrawSink(nullptr);
                }
            } reset{ gui };
            if (gui)
                gui->setDrawSink(this);
            auto& view = *mSceneViews[scene];
            view.setFrameStamp(mViewer.getFrameStamp());
            view.setGlobalStateSet(camera->getStateSet());
            view.inheritCullSettings(*camera);
            view.setCullMask(camera->getCullMask() & ~mFeatures.mLeftOut);
            view.getCullVisitor()->setDatabaseRequestHandler(mViewer.getDatabasePager());
            view.getCullVisitor()->setImageRequestHandler(mViewer.getImagePager());
            mClusteredLights.begin(lightManager(), *camera,
                mFeatures.mClustered >= 0 ? mFeatures.mClustered != 0
                                          : Settings::shaders().mVulkanClusteredLighting.get());
            prepareCloth();
            view.cull();
            // SceneView::cull has already sorted the stage and its children.
        }

        // Owner thread, no frame in preparation (the exclusive section): start
        // the frame culled into `scene` and capture what its preparation needs
        // beyond the cull result.
        void beginFrame(unsigned scene)
        {
            ++mSerial;
            mSkinning->beginFrame(mSerial);
            auto* camera = mViewer.getCamera();
            {
                // In-game settings apply on the next frame without a restart.
                auto* post = dynamic_cast<PostProcessor*>(camera->getUserData());
                mFrameExterior = post && post->isExterior();
                if (mFrameExterior)
                    mFrameWind = std::clamp(
                        static_cast<double>(MWBase::Environment::get().getWorld()->getWindSpeed()), 0.0, 1.0);
                if (mFrameExterior)
                {
                    // The way ash and blight storms blow, in any weather: away from
                    // Red Mountain (scripts/omw/weather.lua).
                    const auto* at
                        = MWBase::Environment::get().getWorld()->getPlayerPtr().getRefData().getPosition().pos;
                    osg::Vec3d way(at[0] - 25000.0, at[1] - 70000.0, 0);
                    if (way.normalize() > 1e-3)
                        mFrameWindWay = way;
                }
                mFrameUnderwater = post && post->isUnderwater();
                if (mFeatureCycle.active())
                {
                    mFeatureCycle.frame(mLastSubmittedDraws, backend().effectDiagnostics(),
                        backend().drawDiagnostics(), mLastPhases, mLastOwner);
                    mFeatures = mFeatureCycle.current();
                    SceneUtil::ShadowCasterCulling::setEnabled(mFeatures.mCasterCull != 0);
                    SceneUtil::ShadowCasterCulling::setFarCascadeReuseEnabled(mFeatures.mFarCascadeReuse != 0);
                }
                SceneUtil::PartList::setEnabled(mFeatures.mPartLists != 0);
                RestingCasters::setEnabled(backend().deviceInfo().mCasterSets && mFeatures.mRestingCasters != 0);
                mPbrActive = mPbrEnabled && mFeatures.mPbr != 0;
                // wareya's model is the only PBR lighting model. Old
                // configurations may still name the removed one.
                if (Settings::shaders().mPbrLightingModel.get() != "wareya" && !std::exchange(mLightingModelLogged, true))
                    Log(Debug::Info) << "Vulkan: [Shaders] pbr lighting model = "
                                     << Settings::shaders().mPbrLightingModel.get()
                                     << " is no longer available; using wareya, the only PBR lighting model";
                mTerrainBlendActive = mPbrActive && mFrameExterior
                    && (mFeatures.mTerrainBlend >= 0 ? mFeatures.mTerrainBlend != 0
                                                     : Settings::terrain().mTerrainBlending.get());
                mTerrainBlendDistance = Settings::terrain().mTerrainBlendingDistance;
                mSmallCasterPixels = Settings::shadows().mShadowSmallCasterPixels;
                mShadowMapPixels = std::max(1, Settings::shadows().mShadowMapResolution.get());
                mWeatherShadowDiffusion
                    = mFrameExterior && Settings::shadows().mWeatherShadowDiffusion ? weatherShadowDiffusion() : 0.f;
                // Text settings are copied: the frame thread must not read a
                // string the settings window may be replacing.
                const auto copy = [](std::string& target, const std::string& source) {
                    if (target != source)
                        target = source;
                };
                copy(mShadowFiltering, Settings::shadows().mShadowFiltering.get());
                copy(mNormalHeightMapPattern, Settings::shaders().mNormalHeightMapPattern.get());
                mPlanarReflections = Settings::water().mReflectionMethod.get() == "planar";
                const bool wantAo = Settings::shaders().mVulkanAmbientOcclusion.get() == "native";
                const bool wantWetness = Settings::shaders().mVulkanWetSurfaces;
                if (((wantAo && !startupAmbientOcclusion()) || (wantWetness && !startupWetSurfaces()))
                    && !std::exchange(mRestartLogged, true))
                    Log(Debug::Warning) << "Vulkan: native ambient occlusion and wet surfaces take effect after a "
                                           "restart (the surface shaders are compiled with them)";
                mNativeAo = wantAo && startupAmbientOcclusion();
                mNativeAoRadius = Settings::shaders().mVulkanAmbientOcclusionRadius;
                mNativeAoIntensity = Settings::shaders().mVulkanAmbientOcclusionIntensity;
                beginUpscaleFrame();
                mFrameFeatures = (mFrameExterior ? 0u : Render::SceneFeature::Interior)
                    | (mPbrActive
                                && (mFeatures.mParallax >= 0 ? mFeatures.mParallax != 0
                                                             : Settings::shaders().mPbrParallaxOcclusion.get())
                            ? Render::SceneFeature::ParallaxOcclusion
                            : 0u)
                    | mFeatures.mDebug;
                preparePhysicalSky(post);
                prepareRain(post, *camera);
                prepareDistantLand(post, *camera);
                prepareWaterLight(post, *camera);
                prepareRipples(*camera);
                // The glow and the flare of glowflare.omwfx, drawn in the scene.
                mNativeGlow = post && mPbrActive && Settings::shaders().mVulkanClusteredLighting
                    && (!mFrameExterior || Settings::shaders().mVulkanPhysicalSky);
                if (mNativeGlow)
                {
                    const osg::Vec4f sun = post->getStateUpdater()->getSunColor();
                    mSunColor = { sun.x(), sun.y(), sun.z(), 1 };
                }
            }
            mProjections.beginFrame();
            mTransforms.beginFrame();
            mGraphStates.beginFrame();
            mShadowSetsUsed = 0;
            mMeshResidency.beginFrame();
            mTextureResidency.beginFrame();
            mSubmittedComposites.clear();
            mCapturedStages.clear();
            mEffectCanvas = nullptr;
            mEffectState = {};
            mPasses.clear();
            mGuiDraws.clear();
            mGuiBatches.clear();
            mGuiBatches.swap(mGuiCulled);
            if (mStats)
                mStats->update(*mViewer.getViewerStats(), mMeshes.size(), mTextures.size(), mMeshResidency.bytes(),
                    mTextureResidency.bytes());
            // The simulation moves the camera on while the frame is prepared.
            const auto* stamp = mViewer.getFrameStamp();
            mFrame.mView = camera->getViewMatrix();
            mFrame.mFigure.reset();
            if (const auto world = MWBase::Environment::get().getWorld();
                MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_Running
                && !world->isFirstPerson())
                mFrame.mFigure = osg::Vec3d(world->getPlayerConstPtr().getRefData().getPosition().asVec3());
            mFrame.mProjection = camera->getProjectionMatrix();
            osg::Vec3d center, up;
            camera->getViewMatrixAsLookAt(mFrame.mEye, center, up);
            mFrame.mFrameNumber = stamp->getFrameNumber();
            mFrame.mReferenceTime = stamp->getReferenceTime();
            mFrame.mSimulationTime = stamp->getSimulationTime();
            mWindPath.advance(mFrame.mSimulationTime, mFrameWind);
            auto& view = *mSceneViews[scene];
            captureStage(*view.getRenderStage(), true);
            cullPointShadows(mFrame.mEye, mFrameExterior);
            preclassifyFrameGeometries();
            // Clustered lights name their shadow slot, sparing each lit
            // pixel a search of the slots for every light.
            std::array<const SceneUtil::LightSource*, Render::PointShadowSet::MaxLights> shadowSources{};
            const unsigned shadowSlots = mPointShadowCount && mPointAtlasDepth ? mPointShadowCount : 0;
            for (unsigned i = 0; i < shadowSlots; ++i)
                shadowSources[i] = mPointSlots[i].mSource;
            mFrame.mClustered = mClusteredLights.active();
            mFrame.mClusteredLights = mClusteredLights.build(
                *camera, mFrame.mFrameNumber, std::span(shadowSources).first(shadowSlots));
            // OSG's rule for objects whose data is rewritten in place every
            // frame: the simulation waits until the frame has used them.
            mFrameDynamic = mCullDynamic || view.getDynamicObjectCount() > 0;
            mCullDynamic = false;
        }

        // Turn the frame's cull result into passes. Reads the frame's scene
        // view (through the captured stages), mFrame and what beginFrame set.
        void prepareFrame()
        {
            mPrepare = {};
            std::size_t windowViewIndex = mViewCount;
            std::size_t windowPassIndex = mPasses.size();
            {
                PrepareTimer timer{ mPrepare.mScene };
                {
                    PrepareTimer planning{ mPrepare.mPlan };
                    collectBindings();
                    for (std::size_t i = 0; i < mViewCount; ++i)
                        planView(mViews[i]);
                    planPointShadows();
                }
                prepareViews();
                assemblePointShadows();
                const auto pointShadows = pointShadowSet(mFrame.mView);
                const auto& clusteredLights = mFrame.mClusteredLights;
                Render::reserveFor(mPasses, mCompositeViewCount + mViewCount + 6 * mPointShadowCount);
                for (std::size_t i = 0; i < mCompositeViewCount; ++i)
                {
                    const auto& view = mCompositeViews[i];
                    mPasses.push_back({ view.mDraws, view.mTarget, view.mColor, view.mClear, view.mViewport });
                    if (view.mPbrComposite)
                    {
                        mPasses.back().mGenerateMipmaps = true;
                        mPasses.back().mLabel = "Terrain material bake";
                    }
                }
                if (pointShadows)
                    appendPointShadowPasses();
                // Developer aid: OPENMW_VULKAN_VIEW_STATS=1 logs each view's draw count every 5 s.
                static const bool viewStatsEnabled = [] {
                    const char* value = std::getenv("OPENMW_VULKAN_VIEW_STATS");
                    return value && *value == '1';
                }();
                const auto statsNow = std::chrono::steady_clock::now();
                const bool viewStatsDue = viewStatsEnabled && statsNow >= mNextViewStats;
                std::ostringstream viewStats;
                for (std::size_t i = 0; i < mViewCount; ++i)
                {
                    if (mViews[i].mWindow)
                    {
                        appendMist(mViews[i]);
                        appendRain(mViews[i]);
                        appendRays(mViews[i]);
                        appendGlow(mViews[i]);
                    }
                    const auto& view = mViews[i];
                    const bool smoky = view.mWindow && mUpscaleActive && !view.mSmoke.empty();
                    if (smoky)
                        appendSmokeMap(view);
                    if (view.mWindow)
                    {
                        windowViewIndex = i;
                        windowPassIndex = mPasses.size();
                    }
                    mPasses.push_back({ view.mDraws, view.mTarget, view.mColor, view.mClear, view.mViewport });
                    mPasses.back().mReversedDepth = view.mReversedDepth;
                    mPasses.back().mEnvironment = view.mEnvironment;
                    if (view.mEnvironment.mFeatures[0] & Render::SceneFeature::PhysicalSky)
                        mPasses.back().mPhysicalSky = mPhysicalSky;
                    if (*view.mLabel)
                        mPasses.back().mLabel = view.mLabel;
                    if (viewStatsDue)
                    {
                        viewStats << " " << (*view.mLabel ? view.mLabel : "Scene") << "=" << view.mDraws.size();
                        std::array<unsigned, std::size_t(Render::DrawCategory::Count)> kinds{};
                        for (const auto& draw : view.mDraws)
                            ++kinds[std::size_t(draw.mCategory)];
                        viewStats << "(t" << kinds[std::size_t(Render::DrawCategory::Terrain)] << " s"
                                  << kinds[std::size_t(Render::DrawCategory::Static)] << " o"
                                  << kinds[std::size_t(Render::DrawCategory::Object)] << " a"
                                  << kinds[std::size_t(Render::DrawCategory::Actor)] << " p"
                                  << kinds[std::size_t(Render::DrawCategory::Particles)] << ")";
                    }
                    if (view.mProjection)
                        mPasses.back().mEnvironment.mDepthProjection
                            = RenderAssets::depthCoefficients(*view.mProjection, true);
                    if (mDistantLand && view.mWindow)
                    {
                        mPasses.back().mDistantLand = mDistantLand;
                        if (Settings::shaders().mVulkanDistantLandShade)
                            mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::DistantLand;
                    }
                    if (mWaterLight && view.mWindow)
                    {
                        mPasses.back().mWaterLight = mWaterLight;
                        mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::Caustics;
                    }
                    if (mRipples && view.mWindow)
                    {
                        mPasses.back().mRipples = mRipples;
                        mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::Ripples;
                    }
                    if (mRain && view.mWindow)
                    {
                        mPasses.back().mRain = mRain;
                        if (mWetSurfaces && (mRain->mState[0] > 0 || mRain->mState[1] > 0))
                            mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::Wetness;
                    }
                    if (view.mWindow)
                    {
                        if (auto upscale = finishUpscaleFrame(view, smoky ? mSmokeMap : Render::TextureHandle{}))
                        {
                            // The scene fills the bottom-left render-size region;
                            // the backend upscales it before interface passes.
                            mPasses.back().mViewport = { 0, 0, mRenderWidth, mRenderHeight };
                            mPasses.back().mUpscale = std::move(upscale);
                        }
                        mPasses.back().mTerrainSnapshot = mTerrainBlendActive;
                        // The main view has by far the most opaque overdraw.
                        mPasses.back().mDepthPrepass = true;
                        mPasses.back().mCutoutPrepass = mFeatures.mCutoutPrepass != 0;
                        mPasses.back().mGrassPrepass = mFeatures.mGrassPrepass;
                        mPasses.back().mCategoryTimings = mCategoryTimings;
                        mPasses.back().mClusteredLights = clusteredLights;
                        if (auto occlusion = ambientOcclusionFrame(view))
                        {
                            mPasses.back().mAmbientOcclusion = std::move(occlusion);
                            mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::AmbientOcclusion;
                        }
                        if (mGpuOcclusion && view.mProjection)
                        {
                            // Remember the unjittered view that produced this
                            // depth so cull tests project bounds identically.
                            auto& record = mOcclusionViews[mSerial % mOcclusionViews.size()];
                            record.mTag = mSerial;
                            record.mViewProjection = mFrame.mView * *view.mProjection;
                            record.mEye = mFrame.mEye;
                            mPasses.back().mOcclusionTag = mSerial;
                        }
                        if (pointShadows)
                        {
                            mPasses.back().mPointShadows = pointShadows;
                            mPasses.back().mEnvironment.mFeatures[0] |= Render::SceneFeature::PointShadows;
                            mPasses.back().mEnvironment.mFeatures[1] = mPointShadowCount;
                        }
                    }
                }
                if (viewStatsDue)
                {
                    mNextViewStats = statsNow + std::chrono::seconds(5);
                    auto& casters = SceneUtil::ShadowCasterCulling::stats();
                    Log(Debug::Info) << "Vulkan view draws:" << viewStats.str() << " | sun casters tested "
                                     << casters.mTested.exchange(0) << " small " << casters.mSmall.exchange(0)
                                     << " hidden " << casters.mHidden.exchange(0) << " no-depth "
                                     << casters.mNoDepth.exchange(0) << " unbounded "
                                     << casters.mUnbounded.exchange(0) << " below " << casters.mBelow.exchange(0)
                                     << " out-of-view " << casters.mOutsideView.exchange(0) << " inner-covered "
                                     << casters.mInnerCovered.exchange(0) << " (5 s)";
                }
            }
            if (mEffectCanvas.valid())
            {
                PrepareTimer timer{ mPrepare.mEffects };
                if (!mEffects)
                    mEffects = std::make_unique<Vulkan::Effects>(
                        backend(), [this](const osg::Texture2D* source) { return texture(source, false); });
                std::span<const Render::Draw> distortion;
                // Sky-only views have no opaque leaf from which to capture a
                // projection. Their fallback must use the same native depth
                // convention as ordinary scene and effect passes.
                osg::Matrixd projection
                    = RenderAssets::clipProjection(RenderAssets::OsgState{}, mFrame.mProjection, false, true);
                for (std::size_t i = 0; i < mViewCount; ++i)
                    if (!mViews[i].mTarget)
                    {
                        distortion = mViews[i].mDistortion;
                        projection = mViews[i].mProjection.value_or(projection);
                        break;
                    }
                mEffects->setNativeGlow(mNativeGlow);
                mEffects->append(mPasses, *mEffectCanvas, mEffectState, projection, mFrame.mView, distortion);
                mPrepare.mShaderCompilations = mEffects->shaderCompilations();
                if (mEffects->needsSceneDepth() && Settings::postProcessing().mTransparentPostpass
                    && windowViewIndex < mViewCount && windowPassIndex < mPasses.size()
                    && !mViews[windowViewIndex].mDepthReplay.empty())
                {
                    auto& view = mViews[windowViewIndex];
                    auto& draws = view.mDraws;
                    // The post-processing depth covers the world before the
                    // first-person depth clear (OpenGL replays the transparent
                    // bin likewise before that bin).
                    std::size_t insertAt = draws.size();
                    for (std::size_t d = 0; d < draws.size(); ++d)
                        if (draws[d].mClearDepthBefore)
                        {
                            insertAt = d;
                            break;
                        }
                    Render::reserveFor(draws, draws.size() + view.mDepthReplay.size());
                    draws.insert(draws.begin() + insertAt, std::make_move_iterator(view.mDepthReplay.begin()),
                        std::make_move_iterator(view.mDepthReplay.end()));
                    view.mDepthReplay.clear();
                    mPasses[windowPassIndex].mDraws = draws;
                }
            }
            if (windowViewIndex < mViewCount && windowPassIndex < mPasses.size())
                appendBloom(mViews[windowViewIndex], windowPassIndex);
            // Interface colors and text remain outside the scene effects.
            {
                PrepareTimer timer{ mPrepare.mOverlay };
                for (const auto& batch : mGuiBatches)
                    emitGui(batch);
                mGuiBatches.clear();
                if (!mGuiDraws.empty())
                {
                    mPasses.push_back({ mGuiDraws, {}, {}, false });
                    mPasses.back().mGui = true;
                }
                if (mStats)
                {
                    const auto graph = mStats->graph();
                    if (!graph.empty())
                    {
                        mPasses.push_back({ graph, {}, {}, false });
                        mPasses.back().mGui = true;
                    }
                }
            }
            // Release CPU references held by views that disappeared this frame.
            {
                PrepareTimer timer{ mPrepare.mScene };
                for (std::size_t i = mViewCount; i < mViews.size(); ++i)
                {
                    mViews[i].mDraws.clear();
                    mViews[i].mDepthReplay.clear();
                }
                for (std::size_t i = mCompositeViewCount; i < mCompositeViews.size(); ++i)
                    mCompositeViews[i].mDraws.clear();
                clearAssetPlans();
            }
        }

        // The frame thread's job with OPENMW_VULKAN_THREADED_PREPARE.
        bool frameJob()
        {
            auto& timing = mPendingTiming;
            struct Scope
            {
                Impl& mOwner;
                explicit Scope(Impl& owner)
                    : mOwner(owner)
                {
                    mOwner.mOnFrameThread = true;
                }
                ~Scope()
                {
                    mOwner.clearAssetPlans();
                    mOwner.mReplacedTextures.clear();
                    mOwner.mOnFrameThread = false;
                }
            } scope{ *this };
            timing.mPhase = FrameTiming::Clock::now();
            const bool ready = backend().ready();
            timing.finish(0);
            if (!ready)
                return false;
            publishOcclusionDepth();
            prepareFrame();
            timing.finish(2);
            if (mStats)
                mStats->prepared(timing.mMilliseconds[2], mPrepare);
            const bool submitted = backend().renderPasses(mPasses);
            timing.finish(3);
            finishFrame(timing, submitted);
            // What completed meanwhile serves the cull already under way.
            publishOcclusionDepth();
            return submitted;
        }

        void render()
        {
            if (mStopped)
                return;
            const auto entered = FrameTiming::Clock::now();
            const double outside = mLastFrameEnd == FrameTiming::Clock::time_point{}
                ? 0
                : std::chrono::duration<double, std::milli>(entered - mLastFrameEnd).count();
            // Frames rendered from inside a backend call (precompile progress)
            // stay on this thread.
            const bool pipelined = mSwitches.mThreadedPrepare && !mSynchronousSubmit;
            const unsigned scene = pipelined ? mViewer.getFrameStamp()->getFrameNumber() % 2 : 0;
            // The frame before may still be on the frame thread. If it is
            // being prepared there from the other scene view, this frame's
            // cull may run beside it; anything else waits for it first.
            if (mSubmitPending && (!pipelined || !mPendingPipelined || mPendingScene == scene))
                finishSubmittedFrame();
            FrameTiming timing;
            timing.mOutside = outside;
            if (pipelined)
            {
                cullScene(scene);
                timing.finish(1);
                // The exclusive section: no frame is in preparation from here
                // to the hand-over.
                finishSubmittedFrame();
                const auto exclusive = FrameTiming::Clock::now();
                resetFrame();
                beginFrame(scene);
                timing.mAsync = true;
                timing.mPipelined = true;
                timing.mEnd = FrameTiming::Clock::now();
                timing.mExclusive = std::chrono::duration<double, std::milli>(timing.mEnd - exclusive).count();
                timing.mHeld = mFrameDynamic;
                mPendingTiming = timing;
                mLastFrameEnd = timing.mEnd;
                mPendingPipelined = true;
                mPendingScene = scene;
                mSubmitPending = true;
                mSubmit.kick([this] { return frameJob(); });
                if (mFrameDynamic)
                {
                    if (!std::exchange(mDynamicLogged, true))
                        Log(Debug::Info) << "Vulkan: frames holding DYNAMIC objects are completed before the "
                                            "simulation continues";
                    finishSubmittedFrame();
                }
                return;
            }
            struct Report
            {
                Impl& mOwner;
                const FrameTiming& mTiming;
                ~Report()
                {
                    // A frame handed to the frame thread reports when joined.
                    if (!mOwner.mSubmitPending)
                        mOwner.reportSlowFrame(mTiming);
                }
            } report{ *this, timing };
            struct EndFrame
            {
                Impl& mOwner;
                ~EndFrame()
                {
                    mOwner.clearAssetPlans();
                    // CPU preparation is cleared before renderPasses, but draw
                    // handles must remain valid until the backend retains them
                    // (when the frame thread has finished, if it has the
                    // frame).
                    if (!mOwner.mSubmitPending)
                        mOwner.mReplacedTextures.clear();
                }
            } endFrame{ *this };
            resetFrame();
            const bool ready = backend().ready();
            timing.finish(0);
            if (!ready)
                return;
            publishOcclusionDepth();
            cullScene(scene);
            timing.finish(1);
            beginFrame(scene);
            prepareFrame();
            timing.finish(2);
            if (mStats)
                mStats->prepared(timing.mMilliseconds[2], mPrepare);
            if (mSwitches.mAsyncSubmit && !mSynchronousSubmit)
            {
                // The rest of this frame runs in finishSubmittedFrame.
                timing.mAsync = true;
                timing.mEnd = FrameTiming::Clock::now();
                mPendingTiming = timing;
                mLastFrameEnd = timing.mEnd;
                mPendingPipelined = false;
                mSubmit.kick([this] { return backend().renderPasses(mPasses); });
                mSubmitPending = true;
                return;
            }
            const bool submitted = backend().renderPasses(mPasses);
            timing.finish(3);
            finishFrame(timing, submitted);
        }

        // After submission: publish what the frame completed and retire
        // unused resources. Uses the frame's passes, counters and serial.
        void finishFrame(FrameTiming& timing, bool submitted)
        {
            mLastPhases = timing.mMilliseconds;
            if (submitted)
            {
                mFrameSubmitted = true;
                if (mEffects)
                    mEffects->submitted();
                mLastSubmit = FrameTiming::Clock::now();
                mLastSubmittedDraws = 0;
                for (const auto& pass : mPasses)
                    mLastSubmittedDraws += pass.mDraws.size();
                for (const auto& composite : mSubmittedComposites)
                {
                    auto& record = mComposites.at(composite.get());
                    record.mReady = true;
                    record.mPbrReady |= record.mPreparedPbrFrame == mSerial;
                    if (record.mPbrReady || !mPbrEnabled)
                    {
                        composite->mCompiled = composite->mDrawables.size();
                        composite->mDrawables.clear();
                    }
                }
            }
            autoScreenshot();
            // Nobody else has these any more: their cell or chunk is gone, or
            // the block was made anew.
            if (mSerial % 32 == 0)
                std::erase_if(mBlockCasters, [](const auto& item) { return item.second->mBlock->referenceCount() == 1; });
            mSkinning->collect();
            const auto deadline = FrameTiming::Clock::now() + std::chrono::milliseconds(1);
            const auto stop = [&] { return FrameTiming::Clock::now() >= deadline; };
            const auto expired = [&](const auto& item) { return item.second->mSeen + 16 < mSerial; };
            switch (mRetireCategory++ % 12)
            {
                case 11:
                    mRetireName = "state bindings";
                    mRetired = mNativeBindingSweep.sweep(mBindings, [&](const auto& item) {
                        return !item.second.mSource.valid()
                            || item.second.mFrame + (mBindings.size() > 8192 ? 16 : 600) < mSerial;
                    }, stop);
                    break;
                case 10:
                    mRetireName = "image variants";
                    mRetired = mImageVariants.sweep(stop);
                    break;
                case 0:
                    mRetireName = "meshes";
                    mRetired = mMeshSweep.sweep(
                        mMeshes,
                        [&](const auto& item) {
                            return mMeshResidency.evict(item.second->mSource.valid(), mSerial, item.second->mSeen);
                        },
                        stop);
                    break;
                case 1:
                    mRetireName = "gui";
                    mRetired = mGuiSweep.sweep(mGuiMeshes, expired, stop);
                    break;
                case 2:
                    mRetireName = "particles";
                    mRetired = mParticleSweep.sweep(
                        mParticleMeshes, [&](const auto& item) { return item.second.mMesh->mSeen + 16 < mSerial; },
                        stop);
                    break;
                case 3:
                    mRetireName = "textures";
                    mRetired = mTextureSweep.sweep(
                        mTextures,
                        [&](const auto& item) {
                            if (!item.second)
                                return true;
                            const auto& texture = *item.second;
                            osg::ref_ptr<const osg::Image> source;
                            if (!texture.mImage.lock(source) || texture.mRevision != source->getModifiedCount())
                                return true; // Stale animated-image generations cannot be reused.
                            return mTextureResidency.evict(true, mSerial, texture.mSeen)
                                || (texture.mStorage
                                    && texture.mSeen + (mTextures.size() > 16384 ? 32 : 600) < mSerial);
                        },
                        stop);
                    break;
                case 4:
                    mRetireName = "targets";
                    mRetired = mTargetSweep.sweep(
                        mTargets, [](const auto& item) { return !item.second.mSource.valid(); }, stop);
                    break;
                case 5:
                    mRetireName = "lights";
                    mRetired = mLightSweep.sweep(
                        mLightSets,
                        [&](const auto& item) {
                            return !item.second.mSource.valid()
                                || item.second.mSeen + (mLightSets.size() > 2048 ? 16 : 600) < mSerial;
                        },
                        stop);
                    break;
                case 6:
                    mRetireName = "states";
                    mRetired = mStateSweep.sweep(
                        mStates,
                        [&](const auto& item) {
                            // Returning to the same direction should reuse the
                            // CPU state records too, not only GPU resources.
                            constexpr auto limit = 32 * 1024 * 1024 / sizeof(State);
                            return item.second.mFrame + (mStates.size() > limit ? 16 : 600) < mSerial;
                        },
                        stop);
                    break;
                case 9:
                    mRetireName = "shared meshes";
                    mRetired = mSharedMeshSweep.sweep(
                        mSharedMeshes,
                        [&](const auto& item) {
                            const auto& storage = item.second.mStorage;
                            return !storage || !item.second.mKey.current()
                                || (storage.use_count() == 1 && mMeshResidency.evict(true, mSerial, storage->mSeen));
                        },
                        stop);
                    break;
                case 8:
                    mRetireName = "texture bindings";
                    mRetired = mBindingSweep.sweep(
                        mTextureBindings,
                        [&](const auto& item) {
                            return !item.second.mSource.valid()
                                || *std::max_element(item.second.mFrame.begin(), item.second.mFrame.end())
                                    + (mTextureBindings.size() > 8192 ? 16 : 600)
                                < mSerial;
                        },
                        stop);
                    break;
                case 7:
                    mRetireName = "composites";
                    mRetired = mCompositeSweep.sweep(
                        mComposites, [](const auto& item) { return item.second.mSource.expired(); }, stop);
                    break;
            }
            timing.finish(4);
            if (mFrameSubmitted && mStats)
            {
                const auto now = FrameTiming::Clock::now();
                const double interval = mStatsLastSubmit.time_since_epoch().count()
                    ? std::chrono::duration<double, std::milli>(now - mStatsLastSubmit).count()
                    : 0;
                mStats->submitted(interval, timing.mMilliseconds, mLastSubmittedDraws, mMeshChanges, mImageChanges);
                mStatsLastSubmit = now;
            }
        }

        osgViewer::Viewer& mViewer;
        SDL_Window* mWindow;
        const bool mPbrEnabled;
        // mPbrEnabled unless the active FeatureSet switches PBR materials off.
        bool mPbrActive = false;
        // Developer aids: feature overrides and per-category GPU timings.
        FeatureCycle mFeatureCycle;
        FeatureSet mFeatures;
        bool mCategoryTimings = false;
        bool mPeriodicTimings = false;
        std::array<double, 5> mLastPhases{};
        // Of the last frame joined: how long the owner waited for it, and the
        // time it spent outside the renderer before it (simulation).
        // Then the owner's time in the exclusive section, and whether the
        // owner held on until the frame was complete (DYNAMIC objects).
        std::array<double, 4> mLastOwner{};
        // Before mModule: the backend's options depend on them.
        const Switches mSwitches;
        // Module outlives every cache containing its resource handles.
        std::unique_ptr<Render::BackendModule> mModule;
        // After mModule: joined before the backend is destroyed.
        FrameThread mSubmit;
        // A frame is on the submission thread, or its result not yet taken.
        bool mSubmitPending = false;
        // Nonzero while the backend calls back into rendering (precompile
        // progress): such frames are submitted on the owner thread.
        unsigned mSynchronousSubmit = 0;
        osg::ref_ptr<NativeRenderer> mRenderer;
        std::array<osg::ref_ptr<osgUtil::SceneView>, 2> mSceneViews;
        // Owner thread: the scene view of the frame being culled.
        unsigned mScene = 0;
        // The frame thread prepares the pending frame, from this scene view.
        bool mPendingPipelined = false;
        unsigned mPendingScene = 0;
        // True while frameJob runs: the scene graph beyond the frame's cull
        // result, the viewer and the window belong to another thread.
        bool mOnFrameThread = false;
        // The frame's camera and time, and what the owner built from the live
        // scene for it (beginFrame).
        struct FrameView
        {
            osg::Matrixd mView, mProjection;
            osg::Vec3d mEye;
            unsigned mFrameNumber = 0;
            double mReferenceTime = 0, mSimulationTime = 0;
            // Where the player stands, in third person.
            std::optional<osg::Vec3d> mFigure;
            bool mClustered = false;
            std::shared_ptr<const Render::ClusteredLightSet> mClusteredLights;
        } mFrame;
        // Owner thread, during cull: this frame's GUI batches, and whether it
        // draws data that is rewritten in place every frame.
        std::vector<GuiBatch> mGuiCulled;
        bool mCullDynamic = false;
        // The frame handed over.
        std::vector<GuiBatch> mGuiBatches;
        bool mFrameDynamic = false;
        bool mDynamicLogged = false;
        std::vector<GpuMesh*> mClassifyRequests;
        bool mPointShadowCaching = false;
        std::string mShadowFiltering, mNormalHeightMapPattern;
        bool mPlanarReflections = false;
        SceneUtil::ParallelWork mAssetWorkers;
        std::vector<GpuMesh*> mMeshPlans, mMeshJobs;
        std::vector<ImagePreparation> mImagePlans;
        std::vector<std::size_t> mImageJobs;
        std::size_t mPlannedImageBytes = 0;
        Render::FrameCache<const osg::Image*, std::size_t> mImagePlanIndices;
        Render::FrameCache<const osg::Texture2D*, unsigned char> mPlannedTextures;
        Render::Residency mMeshResidency{ 64 * 1024 * 1024 };
        Render::Residency mTextureResidency{ 256 * 1024 * 1024 };
        RenderAssets::OsgImporter mImporter;
        std::unique_ptr<Vulkan::Effects> mEffects;
        std::unique_ptr<Vulkan::StatsOverlay> mStats;
        std::unique_ptr<Vulkan::GpuSkinning> mSkinning;
        // Static mesh conversion: meshoptimizer and the converted-mesh disk cache.
        RenderAssets::StaticMeshBuilder mMeshBuilder;
        RenderAssets::StaticMeshBuildStats mReportedMeshStats;
        std::chrono::steady_clock::time_point mStatsLastSubmit{};
        osg::observer_ptr<MWRender::PingPongCanvas> mEffectCanvas;
        RenderAssets::OsgStateView mEffectState;
        std::map<std::vector<std::uintptr_t>, SharedMesh> mSharedMeshes;
        std::unordered_map<std::pair<const osg::Geometry*, unsigned>, std::unique_ptr<GpuMesh>, MeshLookupHash> mMeshes;
        std::unordered_map<const RestingBlock*, std::unique_ptr<BlockCasters>> mBlockCasters;
        std::unordered_map<const osg::Geometry*, ClassifiedGeometry> mClassifiedGeometries;
        std::unordered_map<const osg::Array*, std::unique_ptr<GpuMesh>> mGuiMeshes;
        std::map<std::tuple<const osgParticle::ParticleSystem*, const osgUtil::RenderStage*, unsigned>, ParticleRecord>
            mParticleMeshes;
        std::map<const osgParticle::ParticleSystem*, unsigned> mParticleOccurrences;
        std::map<std::pair<const osgParticle::ParticleSystem*, unsigned>, std::pair<std::uint64_t, RenderAssets::Plume>> mPlumes;
        std::uint64_t mPlumesSwept = 0;
        const osgUtil::RenderStage* mCurrentStage = nullptr;
        std::shared_ptr<const Render::GroundcoverState> mGroundcoverState;
        std::uint64_t mGroundcoverFrame = 0;
        const osgUtil::RenderStage* mWorldFromViewStage = nullptr;
        std::uint64_t mWorldFromViewFrame = 0;
        osg::Matrixd mWorldFromView;
        bool mWorldFromViewValid = false;
        std::vector<double> mAutoScreenshotTimes;
        std::size_t mAutoScreenshotNext = 0;
        bool mAutoScreenshotPending = false;
        std::string mAutoScreenshotPrefix = "vulkan-auto-";
        const std::chrono::steady_clock::time_point mAutoScreenshotStart = std::chrono::steady_clock::now();
        std::map<TextureKey, std::shared_ptr<GpuTexture>> mTextures;
        RenderAssets::ImageVariants<GpuTexture> mImageVariants;
        static constexpr std::size_t TextureUploadBytesPerFrame = 4 * 1024 * 1024;
        static constexpr std::size_t TexturePreviewBytes = 256 * 1024;
        // Textures first seen now appear with their smaller levels, whatever their size.
        bool mSmallTextures = false;
        bool mStreamMaterialTextures = false;
        struct TextureUpgrade
        {
            osg::observer_ptr<const osg::Image> mImage;
            Render::SamplerState mSampling;
            std::shared_ptr<GpuTexture> mStorage;
            std::uint64_t mSeen = 0;
        } mUpgrade;
        Render::FrameCache<const osg::Image*, bool> mTextureUpgrades;
        std::vector<std::pair<osg::ref_ptr<const osg::Image>, Render::SamplerState>> mUpgradeRequests;
        std::vector<std::shared_ptr<GpuTexture>> mReplacedTextures;
        std::unordered_map<const osg::Texture2D*, TextureBinding> mTextureBindings;
        std::unordered_map<StatePath, State, StatePathHash> mStates;
        // This frame's cull graph nodes, already resolved.
        Render::FrameCache<const osgUtil::StateGraph*, State*> mGraphStates;
        struct BindingRecord
        {
            osg::observer_ptr<const osg::StateSet> mSource;
            RenderAssets::NativeBindings mBindings;
            std::uint64_t mFrame = 0, mRevision = 0;
            // Read again by collectBindings: for which frame, and what of it is new.
            RenderAssets::NativeBindings mCollected;
            std::uint64_t mCollectedFrame = 0;
            bool mChanged = false;
        };
        std::unordered_map<const osg::StateSet*, BindingRecord> mBindings;
        RenderAssets::NativeBindings mBindingScratch;
        // Records the last frame used, and this one.
        std::vector<BindingRecord*> mBindingsBefore, mBindingsNow;
        std::vector<State*> mStateJobs;
        std::uint64_t mBindingRevision = 0;
        std::uint64_t mBindingsSerial = 0;
        Render::FrameCache<ProjectionKey, Projection, ProjectionHash> mProjections;
        Render::FrameCache<TransformKey, Transform, TransformHash> mTransforms;
        // precomputeTransforms scratch.
        struct TransformJob
        {
            Transform* mEntry;
            const osg::Matrixd* mModelView;
            const Projection* mProjection;
        };
        std::vector<TransformKey> mTransformKeys;
        std::vector<TransformJob> mTransformJobs;
        struct LightRecord
        {
            osg::observer_ptr<const osg::Uniform> mSource;
            unsigned mRevision = 0;
            int mCount = 0;
            std::shared_ptr<Render::LightSet> mLights;
            std::uint64_t mSeen = 0;
        };
        std::unordered_map<const osg::Uniform*, LightRecord> mLightSets;
        State mDefaultState;
        Render::TextureHandle mTransparent;
        Render::TextureHandle mAirNoise{};
        std::vector<CapturedView> mViews;
        // Destination for transparent-bin depth replay draws while assembling
        // the window view (null elsewhere).
        std::vector<Render::Draw>* mDepthReplay = nullptr;
        std::vector<CapturedView> mCompositeViews;
        std::vector<Render::Draw> mCompositeLayers;
        unsigned mPbrCompositeBudget = 0;
        std::vector<std::shared_ptr<Terrain::CompositeMap>> mPlannedComposites;
        std::size_t mCompositeViewCount = 0;
        std::map<const Terrain::CompositeMap*, CompositeRecord> mComposites;
        std::vector<std::shared_ptr<Terrain::CompositeMap>> mSubmittedComposites;
        std::vector<const osgUtil::RenderStage*> mCapturedStages;
        std::size_t mViewCount = 0;
        std::vector<Render::Pass> mPasses;
        std::map<const osg::Texture2D*, TargetRecord> mTargets;
        std::vector<Render::Draw> mGuiDraws;
        DrawPlan* mDistortionOutput = nullptr;
        std::vector<Render::Draw>* mBloomOutput = nullptr;
        std::vector<Render::Draw>* mSmokeOutput = nullptr;
        // Of each leaf: how many draws and sources of bloom came before it.
        std::vector<std::pair<std::size_t, std::size_t>> mBloomStarts;
        std::optional<osg::Matrixd>* mProjectionOutput = nullptr;
        std::optional<osg::Matrixd> mSkyProjection;
        std::vector<Render::TextureLevel> mLevels;
        std::vector<Render::Vertex> mGuiVertices;
        std::vector<std::uint32_t> mGuiIndices;
        std::set<std::string> mWarnings;
        std::uint64_t mSerial = 0;
        std::size_t mMeshChanges = 0;
        std::size_t mImageChanges = 0;
        Vulkan::PrepareStats mPrepare;
        bool mFrameSubmitted = false;
        std::size_t mLastSubmittedDraws = 0;
        FrameTiming::Clock::time_point mLastSubmit{};
        FrameTiming::Clock::time_point mLastFrameEnd{};
        FrameTiming::Clock::time_point mNextSlowFrameReport{};
        FrameTiming mPendingTiming;
        Render::CacheSweep<decltype(mMeshes)> mMeshSweep;
        Render::CacheSweep<decltype(mSharedMeshes)> mSharedMeshSweep;
        Render::CacheSweep<decltype(mGuiMeshes)> mGuiSweep;
        Render::CacheSweep<decltype(mParticleMeshes)> mParticleSweep;
        Render::CacheSweep<decltype(mTextures)> mTextureSweep;
        Render::CacheSweep<decltype(mTextureBindings)> mBindingSweep;
        Render::CacheSweep<decltype(mTargets)> mTargetSweep;
        Render::CacheSweep<decltype(mLightSets)> mLightSweep;
        Render::CacheSweep<decltype(mStates)> mStateSweep;
        Render::CacheSweep<decltype(mBindings)> mNativeBindingSweep;
        Render::CacheSweep<decltype(mComposites)> mCompositeSweep;
        unsigned mRetireCategory = 0;
        const char* mRetireName = "none";
        std::size_t mRetired = 0;
        bool mStopped = false;
        std::optional<std::array<float, 4>> mClipPlane;

        // ---- AMD FSR 3.1 -----------------------------------------------------
        static float halton(unsigned index, unsigned base)
        {
            float fraction = 1, result = 0;
            while (index > 0)
            {
                fraction /= static_cast<float>(base);
                result += fraction * static_cast<float>(index % base);
                index /= base;
            }
            return result;
        }

        // FSR render size for a display size, from the quality setting.
        static std::pair<unsigned, unsigned> upscaleRenderSize(unsigned displayWidth, unsigned displayHeight)
        {
            const std::string& quality = Settings::video().mFsrQuality.get();
            const double ratio = quality == "native aa" ? 1.0
                : quality == "balanced"                 ? 1.7
                : quality == "performance"              ? 2.0
                : quality == "ultra performance"        ? 3.0
                                                        : 1.5;
            return { std::max(1u, static_cast<unsigned>(std::lround(displayWidth / ratio))),
                std::max(1u, static_cast<unsigned>(std::lround(displayHeight / ratio))) };
        }

        // Everything the current settings can render, compiled before the
        // first frame needs it. Formats not listed still compile on first use.
        Render::PrecompileResult precompile(const Render::PrecompileProgress& progress)
        {
            Render::PrecompileRequest request;
            // Reflection, refraction, local map and preview targets; shadow
            // maps (directional and point lights).
            request.mTargets = { Render::TargetFormat::RGBA8, Render::TargetFormat::ShadowMap };
            if (Settings::postProcessing().mEnabled)
            {
                // HDR render-to-texture, the effect scene with normals and the
                // distortion field (effects.cpp).
                for (const auto format : { Render::TargetFormat::RGBA16F, Render::TargetFormat::SceneRGBA8,
                         Render::TargetFormat::SceneRGBA16F, Render::TargetFormat::ColorRGBA16F })
                    request.mTargets.push_back(format);
            }
            request.mSkinning = Settings::shaders().mGpuSkinning;
            request.mGroundcover = Settings::groundcover().mEnabled;
            request.mClusteredLights = Settings::shaders().mVulkanClusteredLighting;
            request.mOcclusion = SceneUtil::Enhanced::occlusionCulling();
            const auto& info = backend().deviceInfo();
            if (Settings::video().mFsrUpscaling && info.mUpscaling)
            {
                // The window viewport the first frame will use (beginUpscaleFrame).
                int width = 0, height = 0;
                if (const auto* viewport = mViewer.getCamera()->getViewport())
                {
                    width = static_cast<int>(std::max(0., viewport->width()));
                    height = static_cast<int>(std::max(0., viewport->height()));
                }
                if (width > 0 && height > 0)
                {
                    const auto [renderWidth, renderHeight]
                        = upscaleRenderSize(static_cast<unsigned>(width), static_cast<unsigned>(height));
                    request.mUpscaleWidth = renderWidth;
                    request.mUpscaleHeight = renderHeight;
                    request.mFrameGeneration = Settings::video().mFsrFrameGeneration && info.mFrameGeneration;
                }
            }
            syncBackend();
            // The backend renders loading frames from inside precompile (the
            // progress callback): they must not move to another thread.
            struct Synchronous
            {
                unsigned& mDepth;
                explicit Synchronous(unsigned& depth)
                    : mDepth(depth)
                {
                    ++mDepth;
                }
                ~Synchronous() { --mDepth; }
            } synchronous{ mSynchronousSubmit };
            return backend().precompile(request, progress);
        }

        // Decide render size and this frame's jitter before any view is assembled.
        void beginUpscaleFrame()
        {
            mUpscaleActive = false;
            mJitterClip = {};
            const auto* viewport = mViewer.getCamera()->getViewport();
            if (!Settings::video().mFsrUpscaling || !backend().deviceInfo().mUpscaling || !viewport)
            {
                mUpscaleHistory = false;
                return;
            }
            const auto displayWidth = static_cast<unsigned>(std::max(0., viewport->width()));
            const auto displayHeight = static_cast<unsigned>(std::max(0., viewport->height()));
            if (!displayWidth || !displayHeight)
                return;
            const auto [width, height] = upscaleRenderSize(displayWidth, displayHeight);
            if (width != mRenderWidth || height != mRenderHeight)
                mUpscaleHistory = false;
            mRenderWidth = width;
            mRenderHeight = height;
            // FidelityFX's phase count: 8 * (display / render)^2, Halton(2, 3).
            const double scale = static_cast<double>(displayWidth) / width;
            const auto phases = std::max(1u, static_cast<unsigned>(std::ceil(8.0 * scale * scale)));
            const auto index = static_cast<unsigned>(mSerial % phases) + 1;
            mJitter = { halton(index, 2) - 0.5f, halton(index, 3) - 0.5f };
            // Pixels to clip space: image y runs down, clip y up.
            mJitterClip = { 2.0 * mJitter[0] / width, -2.0 * mJitter[1] / height };
            mUpscaleActive = true;
        }

        std::shared_ptr<const Render::UpscaleFrame> finishUpscaleFrame(
            const CapturedView& window, Render::TextureHandle smoke)
        {
            if (!mUpscaleActive || !window.mProjection)
                return {};
            const osg::Matrixd viewProjection = mFrame.mView * *window.mProjection;
            const osg::Vec3d eye = mFrame.mEye;
            const double time = mFrame.mReferenceTime;
            auto frame = std::make_shared<Render::UpscaleFrame>();
            frame->mRenderWidth = mRenderWidth;
            frame->mRenderHeight = mRenderHeight;
            frame->mJitter = mJitter;
            frame->mSharpness = Settings::video().mFsrSharpness;
            frame->mFrameGeneration = Settings::video().mFsrFrameGeneration && backend().deviceInfo().mFrameGeneration;
            double fovy = 60, aspect = 1, zNear = 1, zFar = 100000;
            mFrame.mProjection.getPerspective(fovy, aspect, zNear, zFar);
            frame->mFovY = static_cast<float>(osg::DegreesToRadians(fovy));
            frame->mNear = static_cast<float>(std::max(zNear, 0.01));
            frame->mFar = static_cast<float>(std::max(zFar, zNear + 1));
            frame->mFrameTimeMs = mUpscaleTime > 0 ? static_cast<float>((time - mUpscaleTime) * 1000) : 16.6f;
            // Teleports, loads and window changes invalidate the history.
            frame->mSmoke = smoke;
            frame->mReset = !mUpscaleHistory || (eye - mUpscaleEye).length() > 400;
            osg::Matrixd inverse;
            if (!frame->mReset && inverse.invert(viewProjection))
            {
                frame->mClipToPrevious = matrix(inverse * mPreviousViewProjection);
                const osg::Matrixd& projection = *window.mProjection;
                if (mFrame.mFigure && mUpscaleFigure && projection(0, 0) != 0 && projection(1, 1) != 0)
                {
                    const osg::Vec3d feet = *mFrame.mFigure * mFrame.mView;
                    const osg::Vec3d up = osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), mFrame.mView);
                    const osg::Vec4d way = osg::Vec4d(*mFrame.mFigure - *mUpscaleFigure, 0) * mPreviousViewProjection;
                    frame->mHasFigure = true;
                    for (int i = 0; i < 3; ++i)
                    {
                        frame->mFigure[i] = static_cast<float>(feet[i]);
                        frame->mFigureUp[i] = static_cast<float>(up[i]);
                    }
                    for (int i = 0; i < 4; ++i)
                        frame->mFigureMotion[i] = static_cast<float>(way[i]);
                    frame->mViewExtent = { static_cast<float>(1 / std::abs(projection(0, 0))),
                        static_cast<float>(1 / std::abs(projection(1, 1))) };
                }
            }
            else
                frame->mReset = true;
            mPreviousViewProjection = viewProjection;
            mUpscaleFigure = mFrame.mFigure;
            mUpscaleEye = eye;
            mUpscaleTime = time;
            mUpscaleHistory = true;
            return frame;
        }

        // [Shaders] vulkan ambient occlusion: this frame's view, for the
        // occlusion the backend computes from the scene's depth before shading it.
        std::shared_ptr<const Render::AmbientOcclusionFrame> ambientOcclusionFrame(const CapturedView& window)
        {
            if (!mNativeAo || !window.mProjection || !(mNativeAoIntensity > 0))
                return {};
            osg::Matrixd viewFromClip;
            if (!viewFromClip.invert(*window.mProjection))
                return {};
            auto frame = std::make_shared<Render::AmbientOcclusionFrame>();
            frame->mRadius = mNativeAoRadius;
            frame->mIntensity = mNativeAoIntensity;
            frame->mViewFromClip = matrix(viewFromClip);
            return frame;
        }
        bool mNativeAo = false;
        bool mRestartLogged = false;
        float mNativeAoRadius = 96, mNativeAoIntensity = 1;

        // GPU occlusion: hand the newest completed depth tiles to cull callbacks.
        void publishOcclusionDepth()
        {
            mGpuOcclusion = SceneUtil::Enhanced::occlusionCulling();
            Render::OcclusionDepth depth;
            if (!backend().takeOcclusionDepth(depth) || !mGpuOcclusion)
                return;
            const auto& record = mOcclusionViews[depth.mTag % mOcclusionViews.size()];
            if (record.mTag != depth.mTag || depth.mFarthest.size() != std::size_t(depth.mWidth) * depth.mHeight)
                return;
            if (!mOcclusionLogged)
            {
                mOcclusionLogged = true;
                Log(Debug::Info) << "Vulkan GPU occlusion culling active: " << depth.mWidth << "x" << depth.mHeight
                                 << " depth tiles";
            }
            // Diagnostics: OPENMW_OCCLUSION_DUMP=<path.pgm> logs tile statistics
            // every 300 frames and writes the grid (log-scaled, white = empty).
            if (const char* dump = std::getenv("OPENMW_OCCLUSION_DUMP"); dump && mSerial % 300 == 0)
            {
                std::vector<float> finite;
                for (float value : depth.mFarthest)
                    if (std::isfinite(value))
                        finite.push_back(value);
                std::sort(finite.begin(), finite.end());
                const auto at = [&](double q) {
                    return finite.empty() ? 0.f : finite[static_cast<std::size_t>(q * (finite.size() - 1))];
                };
                Log(Debug::Info) << "Occlusion tiles " << depth.mWidth << "x" << depth.mHeight << ": empty "
                                 << depth.mFarthest.size() - finite.size() << ", min " << at(0) << ", median "
                                 << at(0.5) << ", max " << at(1) << " (frame " << mSerial << ", tag " << depth.mTag
                                 << ")";
                if (std::FILE* file = std::fopen(dump, "wb"))
                {
                    std::fprintf(file, "P5\n%u %u\n255\n", depth.mWidth, depth.mHeight);
                    // PGM rows run top-down; tile row 0 is the bottom of the screen.
                    for (unsigned y = depth.mHeight; y-- > 0;)
                        for (unsigned x = 0; x < depth.mWidth; ++x)
                        {
                            const float value = depth.mFarthest[std::size_t(y) * depth.mWidth + x];
                            const float scaled = std::isfinite(value)
                                ? std::clamp(std::log2(std::max(value, 1.f)) / 16.f, 0.f, 0.95f)
                                : 1.f;
                            std::fputc(static_cast<int>(scaled * 255), file);
                        }
                    std::fclose(file);
                }
            }
            auto published = std::make_shared<SceneUtil::GpuOcclusionDepth>();
            published->mWidth = depth.mWidth;
            published->mHeight = depth.mHeight;
            published->mFarthest = std::move(depth.mFarthest);
            published->mViewProjection = record.mViewProjection;
            published->mEye = record.mEye;
            SceneUtil::GpuOcclusionFeed::publish(std::move(published));
        }

        struct OcclusionView
        {
            std::uint64_t mTag = 0;
            osg::Matrixd mViewProjection;
            osg::Vec3d mEye;
        };
        std::array<OcclusionView, 8> mOcclusionViews{};
        bool mGpuOcclusion = false;
        bool mOcclusionLogged = false;

        bool mUpscaleActive = false;
        bool mJitterActive = false;
        bool mUpscaleHistory = false;
        unsigned mRenderWidth = 0, mRenderHeight = 0;
        std::array<float, 2> mJitter{};
        std::array<double, 2> mJitterClip{};
        osg::Matrixd mPreviousViewProjection;
        std::optional<osg::Vec3d> mUpscaleFigure;
        osg::Vec3d mUpscaleEye;
        double mUpscaleTime = 0;

        // 0 = clear sky (crisp sun shadows) .. 1 = fully overcast/stormy.
        static float weatherShadowDiffusion()
        {
            // Only called for exterior frames, after the world exists.
            MWBase::World* world = MWBase::Environment::get().getWorld();
            // Script ids: clear, cloudy, foggy, overcast, rain, thunder, ash,
            // blight, snow, blizzard.
            constexpr std::array<float, 10> diffusion{ 0, .5f, .85f, .9f, .9f, 1, .8f, .8f, .9f, 1 };
            const auto value = [&](int id) {
                return id >= 0 && id < static_cast<int>(diffusion.size()) ? diffusion[id] : .5f;
            };
            float result = value(world->getCurrentWeatherScriptId());
            if (const int next = world->getNextWeatherScriptId(); next >= 0)
            {
                // The transition factor runs from 1 (current) to 0 (next).
                const float toNext = std::clamp(1 - world->getWeatherTransition(), 0.f, 1.f);
                result += (value(next) - result) * toNext;
            }
            // Weather records with a hidden sun disc also scatter strongly.
            result = std::max(result, 1 - std::clamp(world->getSunVisibility(), 0.f, 1.f));
            return std::isfinite(result) ? std::clamp(result, 0.f, 1.f) : 0.f;
        }
        float mWeatherShadowDiffusion = 0;

        // ---- Rain ---------------------------------------------------------
        // How wet the world is: soaks while it rains and dries in game time,
        // puddles more slowly than surfaces. Main thread, exterior frames.
        void updateWetness(float intensity)
        {
            MWBase::World* world = MWBase::Environment::get().getWorld();
            const auto stamp = world->getTimeStamp();
            const double hours = stamp.getDay() * 24.0 + stamp.getHour();
            const double seconds = mViewer.getFrameStamp()->getSimulationTime();
            // A loaded game (or a clock set back) starts in balance with its weather.
            const bool restart = mWetHours < 0 || hours < mWetHours;
            // At least the default time scale: a stopped clock still gets wet.
            const double elapsed = restart
                ? 0
                : std::max(hours - mWetHours, std::clamp(seconds - mWetSeconds, 0.0, 1.0) * 30 / 3600);
            mWetHours = hours;
            mWetSeconds = seconds;
            const float surface = intensity > 0.02f ? std::min(1.f, 0.55f + 0.45f * intensity) : 0.f;
            const float puddles = intensity > 0.02f ? std::min(1.f, 0.35f + 0.65f * intensity) : 0.f;
            if (restart)
            {
                mSurfaceWetness = surface;
                mPuddleLevel = puddles;
                return;
            }
            const auto approach = [&](float& value, float target, double fill, double dry) {
                const auto step = static_cast<float>(elapsed / (target > value ? fill : dry));
                value = target > value ? std::min(target, value + step) : std::max(target, value - step);
            };
            // Hours to soak and to dry.
            approach(mSurfaceWetness, surface, 0.12, 1.0);
            approach(mPuddleLevel, puddles, 0.5, 2.5);
        }

        // Whether something above the viewer keeps the rain off the lens.
        void updateRainShelter(const osg::Vec3d& eye, double now)
        {
            if (now - mShelterTested > 0.25 || now < mShelterTested)
            {
                mShelterTested = now;
                const auto* rays = MWBase::Environment::get().getWorld()->getRayCasting();
                const osg::Vec3f from(eye);
                mSheltered = rays
                    && rays->castRay(from, from + osg::Vec3f(0, 0, 4000),
                               MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap)
                           .mHit;
            }
            const float target = mSheltered ? 1.f : 0.f;
            const auto step = static_cast<float>(std::clamp(now - mShelterEased, 0.0, 0.1) * 3);
            mShelterEased = now;
            mShelter = std::clamp(target, mShelter - step, mShelter + step);
        }

        // Developer aid: OPENMW_VULKAN_CRAGS=<strength>.
        static float cragStrength()
        {
            static const float strength = [] {
                const char* value = std::getenv("OPENMW_VULKAN_CRAGS");
                return value && *value ? std::clamp(std::strtof(value, nullptr), 0.f, 4.f) : 1.f;
            }();
            return strength;
        }

        // Runs before this frame's views are captured: the map described here
        // is the one earlier frames have drawn.
        void prepareDistantLand(PostProcessor* post, const osg::Camera& camera)
        {
            mDistantLand.reset();
            mRayAmount = 0;
            if (post && mFrameExterior && !mFrameUnderwater && Settings::shaders().mVulkanLightRays
                && Settings::shaders().mVulkanPhysicalSky)
                prepareRays(*post->getStateUpdater());
            if (post && !mFrameExterior)
            {
                prepareIndoorMist(camera);
                return;
            }
            if (!post || !mFrameExterior || mFrameUnderwater || !mPbrActive || !mDistantLandMap
                || !DistantLandMap::wanted())
                return;
            auto frame = std::make_shared<Render::DistantLandFrame>();
            frame->mOverhead = shadowDepth(*mDistantLandMap);
            frame->mExtent = DistantLandMap::Extent;
            frame->mCentre = { mDistantLandEye.x(), mDistantLandEye.y() };
            frame->mTop = static_cast<float>(DistantLandMap::Top);
            frame->mSpan = static_cast<float>(DistantLandMap::Top - DistantLandMap::Bottom);
            frame->mSerial = mDistantLandSerial;
            const osg::Vec4f sun = post->getStateUpdater()->getSunPos();
            // By night it lies mirrored below the ground; the light comes from above all the same.
            frame->mSun = { sun.x(), sun.y(), std::abs(sun.z()) };
            osg::Matrixd inverse;
            inverse.invert(camera.getViewMatrix());
            const osg::Vec3d eye = inverse.getTrans();
            frame->mEye = { eye.x(), eye.y(), eye.z() };
            for (int row = 0; row < 3; ++row)
                frame->mWorldFromView[row] = { static_cast<float>(inverse(0, row)), static_cast<float>(inverse(1, row)),
                    static_cast<float>(inverse(2, row)), 0 };
            frame->mStart = 1500;
            frame->mWaterHeight = static_cast<float>(post->getStateUpdater()->getWaterHeight());
            if (!mDistantCrags)
            {
                mDistantCrags = loadSkyTexture("textures/omw/land/crags.png", false);
                mDistantCrags->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
                mDistantCrags->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
                mDistantCrags->setMaxAnisotropy(8);
            }
            frame->mCrags = texture(mDistantCrags.get(), false);
            frame->mCragStrength = frame->mCrags ? cragStrength() : 0.f;
            if (!Settings::shaders().mVulkanDistantLandShade)
                frame->mStrength = frame->mCragStrength = 0;
            prepareMist(*frame, *post->getStateUpdater());
            frame->mSeconds = mViewer.getFrameStamp()->getReferenceTime();
            mDistantLand = std::move(frame);
        }

        void prepareRipples(const osg::Camera& camera)
        {
            mRipples.reset();
            if (!RippleWaves::current())
                return;
            auto frame = std::make_shared<Render::RippleFrame>(*RippleWaves::current());
            osg::Matrixd inverse;
            inverse.invert(camera.getViewMatrix());
            for (int row = 0; row < 3; ++row)
                frame->mWorldFromView[row] = { static_cast<float>(inverse(0, row)), static_cast<float>(inverse(1, row)),
                    static_cast<float>(inverse(2, row)), static_cast<float>(inverse(3, row)) };
            mRipples = std::move(frame);
        }
        void prepareWaterLight(PostProcessor* post, const osg::Camera& camera)
        {
            mWaterLight.reset();
            const float strength = Settings::shaders().mVulkanCaustics;
            const float clarity = Settings::shaders().mVulkanWaterClarity;
            const float waves = mPbrActive ? Settings::shaders().mVulkanWaterWaves.get() : 0.f;
            if (!post || (strength <= 0 && clarity <= 0 && waves <= 0) || !post->getStateUpdater()->getIsWaterEnabled())
                return;
            const auto& updater = *post->getStateUpdater();
            auto frame = std::make_shared<Render::WaterLightFrame>();
            osg::Vec3f sun(0, 0, 1);
            if (mFrameExterior)
            {
                const osg::Vec4f direction = updater.getSunPos();
                sun.set(direction.x(), direction.y(), std::abs(direction.z()));
                // Clouds spread the light; by night there is hardly any.
                static constexpr std::array<float, 10> clear{ 1, 0.8f, 0.12f, 0.2f, 0.12f, 0.1f, 0.15f, 0.12f, 0.25f,
                    0.1f };
                frame->mStrength = skyWeatherBlend(clear, updater.getWeatherId(), updater.getNextWeatherId(),
                                       std::clamp(updater.getWeatherTransition(), 0.f, 1.f))
                    * (0.25f + 0.75f * std::clamp(direction.z() * 4, 0.f, 1.f));
            }
            else
                frame->mStrength = 0.6f;
            frame->mStrength *= strength;
            frame->mClarity = clarity;
            frame->mWaves = waves;
            frame->mFoam = Settings::shaders().mVulkanWaterFoam;
            if (waves > 0 && !mWaterWaves)
            {
                mWaterWaves = loadSkyTexture("textures/omw/water/waves_nm.png", false);
                mWaterWaves->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
                mWaterWaves->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
                mWaterWaves->setMaxAnisotropy(8);
            }
            sun.normalize();
            // Water bends it towards straight down.
            const osg::Vec2f across(sun.x() / 1.333f, sun.y() / 1.333f);
            const float down = std::sqrt(std::max(1 - across.length2(), 0.1f));
            frame->mShift = { across.x() / down, across.y() / down };
            if (!mCaustics)
            {
                mCaustics = loadSkyTexture("textures/omw/water/caustics.png", false);
                mCaustics->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
                mCaustics->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
            }
            frame->mCaustics = texture(mCaustics.get(), false);
            if (!frame->mCaustics)
                return;
            osg::Matrixd inverse;
            inverse.invert(camera.getViewMatrix());
            for (int row = 0; row < 3; ++row)
                frame->mWorldFromView[row] = { static_cast<float>(inverse(0, row)), static_cast<float>(inverse(1, row)),
                    static_cast<float>(inverse(2, row)), static_cast<float>(inverse(3, row)) };
            frame->mHeight = updater.getWaterHeight();
            frame->mSeconds
                = static_cast<float>(std::fmod(mViewer.getFrameStamp()->getSimulationTime(), 1000.0));
            mWaterLight = std::move(frame);
        }

        // [Shaders] vulkan motion blur: where the last frame showed what this one shows
        // (internal_motionblur.omwfx).
        void prepareMotionBlur(const osg::Camera& camera)
        {
            auto& state = RainState::current();
            state.mMotionUp = {};
            const osg::Matrixd& view = camera.getViewMatrix();
            const osg::Matrixd& projection = camera.getProjectionMatrix();
            osg::Matrixd inverse;
            inverse.invert(view);
            const double now = mViewer.getFrameStamp()->getSimulationTime();
            const double elapsed = now - mMotionTime;
            const osg::Matrixd before = std::exchange(mMotionView, view);
            mMotionTime = now;
            const double strength = Settings::shaders().mVulkanMotionBlur;
            if (strength <= 0 || elapsed <= 1e-4 || elapsed > 0.25 || projection(0, 0) <= 0 || projection(1, 1) <= 0)
                return;
            osg::Matrixd motion = inverse * before;
            // A door, a spell or another point of view, not a move.
            if (motion.getTrans().length() > 60 + 3000 * elapsed || motion(2, 2) < 0.5)
                return;
            const double movement = Settings::shaders().mVulkanMotionBlurMovement;
            motion.setTrans(motion.getTrans() * movement);
            const double wide = 1 / projection(0, 0), high = 1 / projection(1, 1);
            // For the place on the screen, 0 to 1, and one over the distance.
            const auto row = [&](int axis, double scale) {
                return osg::Vec4f(2 * wide * motion(0, axis) * scale, 2 * high * motion(1, axis) * scale,
                    (-wide * motion(0, axis) - high * motion(1, axis) - motion(2, axis)) * scale,
                    motion(3, axis) * scale);
            };
            state.mMotionX = row(0, projection(0, 0));
            state.mMotionY = row(1, projection(1, 1));
            state.mMotionW = row(2, -1);
            // The shutter is open for as long at any frame rate: 5 ms at a strength of 1.
            const double shutter = strength * 0.16 / (60 * elapsed);
            // Anywhere on the screen, near or far: is there anything to see?
            double most = 0;
            for (const double x : { 0.0, 0.5, 1.0 })
                for (const double y : { 0.0, 0.5, 1.0 })
                    for (const double near : { 0.0, 1.0 / 60 })
                    {
                        const osg::Vec4d at(x, y, 1, near);
                        const double w = osg::Vec4d(state.mMotionW) * at;
                        if (w <= 1e-4)
                            continue;
                        most = std::max({ most, std::abs(x - 0.5 - 0.5 * (osg::Vec4d(state.mMotionX) * at) / w),
                            std::abs(y - 0.5 - 0.5 * (osg::Vec4d(state.mMotionY) * at) / w) });
                    }
            if (2 * most * shutter * 3000 < 0.7)
                return;
            const auto world = MWBase::Environment::get().getWorld();
            if (!world->isFirstPerson())
            {
                const auto player = world->getPlayerPtr();
                const osg::Vec3d middle = player.getRefData().getPosition().asVec3() + osg::Vec3f(0, 0, 65);
                state.mMotionPlayer = osg::Vec4f(osg::Vec3f(middle * view), 1);
            }
            else
                state.mMotionPlayer = {};
            state.mMotionUp
                = osg::Vec4f(osg::Vec3f(osg::Matrixd::transform3x3(osg::Vec3d(0, 0, 1), view)), static_cast<float>(shutter));
        }

        // Water on the lens after a splash close by or on coming up for air. Going under washes it off.
        void prepareSplashLens(const osg::Camera& camera)
        {
            auto& state = RainState::current();
            const osg::Vec4f splash = std::exchange(state.mSplash, osg::Vec4f());
            const double now = mViewer.getFrameStamp()->getSimulationTime();
            const double elapsed = std::clamp(now - mSplashLensTime, 0.0, 0.25);
            mSplashLensTime = now;
            state.mUnderwaterBlur = mFrameUnderwater ? Settings::shaders().mVulkanUnderwaterBlur.get() : 0.f;
            state.mUnderwaterTurn = static_cast<float>(std::fmod(now, 6.4) / 6.4);
            state.mUnderwaterWarp = mFrameUnderwater ? Settings::shaders().mVulkanUnderwaterDistortion.get() : 0.f;
            osg::Vec4f& lens = state.mSplashLens;
            osg::Matrixd inverse;
            inverse.invert(camera.getViewMatrix());
            const osg::Vec3d eye = inverse.getTrans();
            // Nobody swims this far in a frame: a door or a spell.
            const bool carried = (eye - mSplashLensEye).length() > 300 + 3000 * elapsed;
            mSplashLensEye = eye;
            if (mFrameUnderwater || !Settings::shaders().mVulkanRainLensDrops)
            {
                lens = osg::Vec4f();
                mSecondsUnder = mFrameUnderwater ? mSecondsUnder + static_cast<float>(elapsed) : 0.f;
                return;
            }
            constexpr float dry = 6;
            const float under = std::exchange(mSecondsUnder, 0.f);
            lens.y() += static_cast<float>(elapsed);
            if (carried || lens.y() >= dry)
                lens = osg::Vec4f();
            if (carried)
                return;
            const auto wet = [&](float amount, float film) {
                // What is there already may be wetter.
                if (amount <= lens.x() * (1 - lens.y() / dry))
                    return;
                mSplashLensCount = (mSplashLensCount + 1) % 64;
                lens = osg::Vec4f(amount, 0.f, film, static_cast<float>(mSplashLensCount));
            };
            if (under > 0)
                wet(std::min(0.4f + under, 1.f), std::clamp(under * 2 - 0.2f, 0.f, 1.f));
            constexpr double reach = 450;
            const double distance = (osg::Vec3d(splash.x(), splash.y(), splash.z()) - eye).length();
            if (splash.w() > 0 && distance < reach)
                wet(std::min(1.3f * splash.w(), 1.f) * static_cast<float>(1 - distance / reach), 0.f);
        }

        void prepareRain(PostProcessor* post, const osg::Camera& camera)
        {
            prepareSplashLens(camera);
            prepareMotionBlur(camera);
            mRain.reset();
            const auto& state = RainState::current();
            const bool drawn = RainState::nativeRain();
            mWetSurfaces = mPbrActive && startupWetSurfaces() && Settings::shaders().mVulkanWetSurfaces;
            RainState::current().mLens = 0;
            if (!mFrameExterior || (!drawn && !mWetSurfaces))
                return;
            // Developer aid: OPENMW_VULKAN_FORCE_WETNESS=<surface>[,<puddles>]
            // wets the world whatever the weather (for screenshots).
            static const char* const forced = std::getenv("OPENMW_VULKAN_FORCE_WETNESS");
            updateWetness(state.mIntensity);
            if (forced && *forced)
            {
                char* end = nullptr;
                mSurfaceWetness = std::clamp(std::strtof(forced, &end), 0.f, 1.f);
                mPuddleLevel = *end == ',' ? std::clamp(std::strtof(end + 1, nullptr), 0.f, 1.f) : mSurfaceWetness;
            }
            const float falling = drawn && !mFrameUnderwater ? state.mIntensity : 0.f;
            if (state.mIntensity <= 0 && mSurfaceWetness <= 0 && mPuddleLevel <= 0)
                return;

            auto frame = std::make_shared<Render::RainFrame>();
            const osg::Matrixd view = camera.getViewMatrix();
            osg::Matrixd inverse;
            inverse.invert(view);
            const osg::Vec3d eye = inverse.getTrans();
            for (int row = 0; row < 3; ++row)
                frame->mWorldFromView[row] = { static_cast<float>(inverse(0, row)), static_cast<float>(inverse(1, row)),
                    static_cast<float>(inverse(2, row)), static_cast<float>(eye[row]) };

            const double now = mViewer.getFrameStamp()->getSimulationTime();
            const float waterHeight = post && post->getStateUpdater()
                ? static_cast<float>(post->getStateUpdater()->getWaterHeight() - eye.z())
                : -1e6f;
            if (falling > 0)
                updateRainShelter(eye, now);
            else
                mShelter = 0;
            if (mRainCover)
            {
                frame->mCover = shadowDepth(*mRainCover);
                // Depth zero lies at the map camera, Reach above its centre.
                frame->mCoverMap = { static_cast<float>((eye.x() - mRainCoverEye.x()) / RainOcclusion::Extent + 0.5),
                    static_cast<float>((eye.y() - mRainCoverEye.y()) / RainOcclusion::Extent + 0.5),
                    static_cast<float>(1 / RainOcclusion::Extent), 1.f };
            }
            frame->mCoverHeight = { static_cast<float>(mRainCoverEye.z() - eye.z()),
                static_cast<float>(2 * RainOcclusion::Reach), waterHeight, mShelter };
            frame->mState = { mSurfaceWetness, mPuddleLevel, state.mIntensity,
                static_cast<float>(std::fmod(now, 4096.0)) };

            // The falling pattern repeats over a cube; its drift past the eye
            // is integrated here in double precision, so a change of wind or
            // speed never makes the drops jump.
            constexpr double period = 2048;
            const double elapsed = std::clamp(now - mRainPatternTime, 0.0, 0.25);
            mRainPatternTime = now;
            for (int i = 0; i < 3; ++i)
            {
                mRainPattern[i] += state.mVelocity[i] * elapsed;
                mRainPattern[i] -= std::floor(mRainPattern[i] / period) * period;
                const double offset = mRainPattern[i] - eye[i];
                frame->mPattern[i] = static_cast<float>(offset - std::floor(offset / period) * period);
            }
            frame->mFall = { state.mVelocity.x(), state.mVelocity.y(), state.mVelocity.z(), static_cast<float>(period) };
            const osg::Vec4f fog = post && post->getStateUpdater() ? post->getStateUpdater()->getFogColor()
                                                                   : osg::Vec4f(0.5f, 0.5f, 0.5f, 1.f);
            frame->mLight = { fog.r(), fog.g(), fog.b(), 1.f };
            mRainFalling = falling;
            if (falling > 0 && Settings::shaders().mVulkanRainLensDrops)
                RainState::current().mLens = falling * (1 - mShelter);
            mRain = std::move(frame);
        }

        // Quads for the rain's vertex stage to place (rain.glsl). Position x:
        // the quad's number within its kind, y: kind (0 drops near, 1 drops
        // farther away, 2 splashes, 3 distant sheets), UV: its corner.
        Render::MeshHandle rainMesh(unsigned kind)
        {
            static constexpr std::array<unsigned, 4> counts{ 16000, 14000, 4500, 3 };
            auto& slot = mRainMeshes[kind];
            if (slot)
                return slot->mHandle;
            // A sheet is a cylinder of this many quads around the viewer.
            constexpr unsigned segments = 48;
            const unsigned quads = kind == 3 ? counts[3] * segments : counts[kind];
            std::vector<Render::Vertex> vertices(quads * 4);
            std::vector<std::uint32_t> indices;
            indices.reserve(quads * 6);
            for (unsigned quad = 0; quad < quads; ++quad)
            {
                for (unsigned corner = 0; corner < 4; ++corner)
                {
                    auto& vertex = vertices[quad * 4 + corner];
                    const float u = corner == 1 || corner == 2 ? 1.f : 0.f;
                    const float v = corner >= 2 ? 1.f : 0.f;
                    if (kind == 3)
                    {
                        vertex.mPosition = { static_cast<float>(quad / segments), 3.f, 0.f };
                        vertex.mUV = { (quad % segments + u) / segments, v };
                    }
                    else
                    {
                        vertex.mPosition = { static_cast<float>(quad), static_cast<float>(kind), 0.f };
                        vertex.mUV = { u, v };
                    }
                }
                const auto first = quad * 4;
                indices.insert(indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
            }
            auto created = std::make_unique<GpuRainMesh>(backend());
            created->mHandle = backend().createMesh(vertices, indices);
            created->mIndices = static_cast<std::uint32_t>(indices.size());
            slot = std::move(created);
            return slot->mHandle;
        }

        // Shafts of light in thick air (lightrays.glsl), by the weather.
        template <class Updater>
        void prepareRays(const Updater& updater)
        {
            // Clear, cloudy, foggy, overcast, rain, thunder, ash, blight, snow, blizzard.
            // No sun comes through thunderclouds and the storms of ash and blight. The mist of a cloudy morning is gone before noon.
            const float hour = MWBase::Environment::get().getWorld()->getTimeStamp().getHour();
            const float early = std::clamp((hour - 5) / 1.f, 0.f, 1.f) * std::clamp((11 - hour) / 2.5f, 0.f, 1.f);
            const std::array<float, 10> amounts{ 0, 0.65f * early, 1, 0.6f, 0.6f, 0, 0, 0, 0.6f, 0.6f };
            // How far one sees in it.
            static constexpr std::array<float, 10> depths{ 6000, 5000, 3500, 5000, 5000, 6000, 3000, 3000, 5000, 5000 };
            const auto blend = [&](const std::array<float, 10>& table) {
                return skyWeatherBlend(table, updater.getWeatherId(), updater.getNextWeatherId(),
                    std::clamp(updater.getWeatherTransition(), 0.f, 1.f));
            };
            mRayAmount = blend(amounts);
            mRayDepth = blend(depths);
            // By day the shade in fog is the most of it.
            static constexpr std::array<float, 10> shades{ 0, 0, 1, 0, 0, 0, 0, 0, 0, 0 };
            mRayShade = blend(shades);
        }

        void appendRays(CapturedView& view)
        {
            if (mRayAmount <= 0.01f || !view.mProjection)
                return;
            const auto shadowed = std::find_if(
                view.mDraws.begin(), view.mDraws.end(), [](const Render::Draw& draw) { return draw.mShadows != nullptr; });
            if (shadowed == view.mDraws.end())
                return;
            const auto shadows = shadowed->mShadows;
            if (!mRayMesh)
            {
                constexpr unsigned columns = 430, rows = 180;
                std::vector<Render::Vertex> vertices;
                std::vector<std::uint32_t> indices;
                for (unsigned row = 0; row <= rows; ++row)
                    for (unsigned column = 0; column <= columns; ++column)
                    {
                        auto& vertex = vertices.emplace_back();
                        vertex.mPosition = { static_cast<float>(column), 10, static_cast<float>(row) };
                        vertex.mUV = { static_cast<float>(column) / columns, static_cast<float>(row) / rows };
                    }
                // In small tiles: whole rows would have the card work out most points twice, and each is costly.
                constexpr unsigned tile = 8;
                for (unsigned block = 0; block < rows; block += tile)
                    for (unsigned left = 0; left < columns; left += tile)
                        for (unsigned row = block; row < std::min(block + tile, rows); ++row)
                            for (unsigned column = left; column < std::min(left + tile, columns); ++column)
                            {
                                const std::uint32_t first = row * (columns + 1) + column, above = first + columns + 1;
                                indices.insert(indices.end(), { first, first + 1, above + 1, first, above + 1, above });
                            }
                mRayMesh = std::make_unique<GpuRainMesh>(backend());
                mRayMesh->mHandle = backend().createMesh(vertices, indices);
                mRayMesh->mIndices = static_cast<std::uint32_t>(indices.size());
            }
            osg::Matrixd rotation = mFrame.mView;
            rotation.setTrans(0, 0, 0);
            Render::Draw draw;
            draw.mMesh = mRayMesh->mHandle;
            draw.mClipFromModel = matrix(rotation * *view.mProjection);
            draw.mViewFromModel = matrix(rotation);
            draw.mRain = true;
            draw.mShadows = shadows;
            draw.mBlend = Render::BlendMode::PremultipliedAlpha;
            draw.mDoubleSided = true;
            draw.mDepthTest = draw.mDepthWrite = false;
            draw.mSoftParticles = true;
            draw.mCategory = Render::DrawCategory::Particles;
            const float reach = std::min(
                shadows->mMaximumDistance > 0 ? shadows->mMaximumDistance : 8192.f, 2.2f * mRayDepth);
            draw.mTint = { mRayAmount, 1 / mRayDepth, reach, mRayShade };
            draw.mEmission = mSunColor;
            const auto hands = std::find_if(view.mDraws.begin(), view.mDraws.end(),
                [](const Render::Draw& other) { return other.mClearDepthBefore; });
            view.mDraws.insert(hands, std::move(draw));
        }

        // The column of ash over Red Mountain (ashplume.glsl), where the game has a cloud that shows only in its own
        // cell. Mods move that one, and the end of the main quest disables it.
        template <class Updater>
        void prepareAshPlume(const Render::DistantLandFrame& frame, const Updater& updater)
        {
            mAshPlumeAmount = 0;
            if (!Settings::shaders().mVulkanAshPlume)
                return;
            // The loading screen draws frames while the world is empty and the player is nowhere.
            const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            if (MWBase::Environment::get().getStateManager()->getState() != MWBase::StateManager::State_Running
                || player.isEmpty() || !player.isInCell())
            {
                mAshPlumeShown = false;
                mAshPlumeRef = {};
                mAshPlumeLook = {};
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= mAshPlumeLook)
            {
                mAshPlumeLook = now + std::chrono::seconds(2);
                mAshPlumeShown = false;
                static const ESM::RefId cloud = ESM::RefId::stringRefId("blight cloud");
                const auto& environment = MWBase::Environment::get();
                MWWorld::Ptr found;
                if (mAshPlumeRef.isSet())
                    found = environment.getWorldModel()->getPtr(mAshPlumeRef);
                if (found.isEmpty() && environment.getESMStore()->get<ESM::Activator>().search(cloud) != nullptr)
                {
                    found = environment.getWorldModel()->getPtrByRefId(cloud);
                    mAshPlumeRef = found.isEmpty() ? ESM::RefNum() : found.getCellRef().getRefNum();
                    if (found.isEmpty()) // It will not turn up soon, and looking for it takes a while.
                        mAshPlumeLook = now + std::chrono::minutes(10);
                }
                if (!found.isEmpty() && found.isInCell() && found.getCell()->isExterior()
                    && found.getRefData().isEnabled() && found.getCellRef().getCount() > 0)
                {
                    const osg::Vec3f place = found.getRefData().getPosition().asVec3();
                    mAshPlumeShown = true;
                    if (!mAshPlumeMesh || place != mAshPlumePlace)
                    {
                        mAshPlumePlace = place;
                        std::vector<Render::Vertex> vertices;
                        // What the wind has carried off lies behind the column: 96 puffs (AshPuffs).
                        // Then 30 that rise out of the crater (AshRisers), for looking along the wind.
                        for (unsigned puff = 1; puff <= 126; ++puff)
                            for (unsigned corner = 0; corner < 4; ++corner)
                            {
                                auto& vertex = vertices.emplace_back();
                                vertex.mPosition = { 50000, 9, 500 };
                                vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                                vertex.mMaskUV = { 0, puff / 100.f };
                                vertex.mNormal = { place.x(), place.y(), place.z() };
                            }
                        // The quad, then the discs above whoever stands below it, the highest first.
                        for (const float height : { 0.f, 0.42f, 0.33f, 0.25f, 0.18f, 0.12f, 0.07f, 0.035f })
                            for (unsigned corner = 0; corner < 4; ++corner)
                            {
                                auto& vertex = vertices.emplace_back();
                                vertex.mPosition = { 50000, 9, 500 };
                                vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                                vertex.mMaskUV = { height, 0 };
                                vertex.mNormal = { place.x(), place.y(), place.z() };
                            }
                        mAshPlumeMesh = quadMesh(vertices);
                        Log(Debug::Info) << "Ash plume at " << place.x() << ", " << place.y() << ", " << place.z();
                    }
                }
            }
            if (!mAshPlumeShown || !mAshPlumeMesh
                || player.getCell()->getCell()->getWorldSpace()
                    != ESM::Cell::sDefaultWorldspaceId)
                return;
            // Clear, cloudy, foggy, overcast, rain, thunder, ash, blight, snow, blizzard: how far one sees.
            static constexpr std::array<float, 10> seen{ 1, 1, 0.75f, 1, 0.75f, 0.75f, 0.05f, 0.05f, 0.65f, 0.15f };
            static constexpr std::array<float, 10> near{ 1, 1, 0.9f, 1, 0.9f, 0.9f, 0.45f, 0.4f, 0.85f, 0.4f };
            const float range = static_cast<float>(
                std::hypot(mAshPlumePlace.x() - frame.mEye[0], mAshPlumePlace.y() - frame.mEye[1]));
            const auto blend = [&](const std::array<float, 10>& table) {
                return skyWeatherBlend(table, updater.getWeatherId(), updater.getNextWeatherId(),
                    std::clamp(updater.getWeatherTransition(), 0.f, 1.f));
            };
            const float away = std::clamp((range - 15000) / 35000, 0.f, 1.f);
            // Not without the mountain below it.
            const float reach = Settings::camera().mViewingDistance;
            const float land = std::clamp((reach * 1.02f - range) / (0.12f * reach), 0.f, 1.f);
            mAshPlumeAmount = land * (blend(near) * (1 - away) + blend(seen) * away);
        }

        // How much mist there is, by the weather and the hour (mist.glsl).
        template <class Updater>
        void prepareMist(Render::DistantLandFrame& frame, const Updater& updater)
        {
            const float strength = Settings::shaders().mVulkanMist;
            prepareAshPlume(frame, updater);
            if (strength <= 0 && mAshPlumeAmount <= 0)
                return;
            using Table = std::array<float, 10>;
            // Clear, cloudy, foggy, overcast, rain, thunder, ash, blight, snow, blizzard.
            static constexpr Table valleys{ 0.7f, 0.7f, 1, 0.8f, 0.9f, 0.75f, 0, 0, 0.7f, 0.3f };
            static constexpr Table peaks{ 0.75f, 0.9f, 1, 1, 1, 0.9f, 0.25f, 0.15f, 1, 0.6f };
            // Of clear weather's mist, what the sun leaves by the hour.
            static constexpr std::array<std::array<float, 2>, 7> hours{ { { 0, 0.9f }, { 4, 1 }, { 7.5f, 1 },
                { 11, 0.45f }, { 16, 0.45f }, { 19, 0.9f }, { 24, 0.9f } } };
            const float hour = updater.getGameHour();
            float left = hours.back()[1];
            for (std::size_t i = 1; i < hours.size(); ++i)
                if (hour < hours[i][0])
                {
                    const float t = std::clamp((hour - hours[i - 1][0]) / (hours[i][0] - hours[i - 1][0]), 0.f, 1.f);
                    left = hours[i - 1][1] + (hours[i][1] - hours[i - 1][1]) * t;
                    break;
                }
            const auto blend = [&](const Table& table) {
                return skyWeatherBlend(table, updater.getWeatherId(), updater.getNextWeatherId(),
                    std::clamp(updater.getWeatherTransition(), 0.f, 1.f));
            };
            // Under closed cloud the hour matters little.
            const float open = blend(Table{ 1, 0.7f, 0, 0, 0, 0, 0, 0, 0, 0 });
            frame.mMist = mistBillows();
            if (!frame.mMist)
                return;
            frame.mMistAmount = { strength * blend(valleys) * (1 + (left - 1) * open), strength * blend(peaks) };
            const double seconds = mViewer.getFrameStamp()->getSimulationTime();
            // Repeats after a day of play; a whole number of either field's steps.
            constexpr double period = 1900.0 * 41 * 64;
            frame.mMistDrift = { static_cast<float>(std::fmod(seconds * 26, period)),
                static_cast<float>(std::fmod(seconds * 35, period)) };
            frame.mMistSeconds = static_cast<float>(std::fmod(seconds, 86400.0));
        }

        Render::TextureHandle mistBillows()
        {
            if (!mMistBillows)
            {
                mMistBillows = loadSkyTexture("textures/omw/land/mist.png", false);
                mMistBillows->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);
                mMistBillows->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR_MIPMAP_LINEAR);
            }
            return texture(mMistBillows.get(), false);
        }

        // Mist on the floors of caves, tombs and ruins (mist.glsl, kind 7).
        void prepareIndoorMist(const osg::Camera& camera)
        {
            if (mFrameUnderwater || !mPbrActive || Settings::shaders().mVulkanInteriorMist <= 0)
                return;
            const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            if (player.isEmpty() || !player.isInCell() || player.getCell()->isExterior())
                return;
            const auto& store = *player.getCell();
            const float strength = Settings::shaders().mVulkanInteriorMist;
            if (mIndoorMistCell != store.getCell()->getId() || mIndoorMistStrength != strength)
            {
                mIndoorMistCell = store.getCell()->getId();
                mIndoorMistStrength = strength;
                mIndoorMistMesh.reset();
                if (mistyInterior(store))
                    findIndoorMist(store, strength);
            }
            if (!mIndoorMistMesh)
                return;
            auto frame = std::make_shared<Render::DistantLandFrame>();
            frame->mIndoors = true;
            frame->mMist = mistBillows();
            if (!frame->mMist)
                return;
            osg::Matrixd inverse;
            inverse.invert(camera.getViewMatrix());
            const osg::Vec3d eye = inverse.getTrans();
            frame->mEye = { eye.x(), eye.y(), eye.z() };
            frame->mMistSeconds
                = static_cast<float>(std::fmod(mViewer.getFrameStamp()->getSimulationTime(), 86400.0));
            mDistantLand = std::move(frame);
        }

        // Caves, tombs, sewers and ruins, as told by the pieces they are built
        // of; not homes, shops and the like, where mist would pass for smoke.
        static bool mistyInterior(const MWWorld::CellStore& store)
        {
            const auto& cell = *store.getCell();
            if (cell.isQuasiExterior())
                return false;
            const auto any = [](std::string_view name, std::span<const std::string_view> parts) {
                return std::ranges::any_of(
                    parts, [&](std::string_view part) { return name.find(part) != std::string_view::npos; });
            };
            static constexpr std::string_view names[] = { "tomb", "catacomb", "sewer", "crypt", "barrow", "cavern",
                "grotto", "burial", "underworks" };
            static constexpr std::string_view wild[] = { "cave", "cavern", "grotto", "_mold", "_mud", "_py", "dae_",
                "dwrv", "_dwe", "strongruin", "sewer", "_sw_", "_swl_", "_swr", "_bm_", "_om_", "barr", "crypt",
                "crpt", "tomb", "burial", "altar", "ashpit", "_rock", "_stal_", "boulder", "bldr", "_cvr_", "_cvn_",
                "_ice", "kwama" };
            static constexpr std::string_view lived[] = { "hlaalu", "redoran", "_de_", "in_t_", "nord_", "common",
                "_com_", "ashl", "in_r_", "in_c_", "_mh_", "house", "imp", "_v_", "velothi", "shack" };
            if (any(Misc::StringUtils::lowerCase(cell.getNameId()), names))
                return true;
            int ruins = 0, homes = 0, others = 0;
            for (const auto& ref : store.getReadOnlyStatics().mList)
            {
                const std::string_view model = ref.mBase->mModel.getNormalized().value();
                const std::string_view file = model.substr(model.rfind('/') + 1);
                // Black squares behind windows and doors, not lava.
                if (file.starts_with("in_lava") && file.find("cave") == std::string_view::npos)
                    continue;
                if (any(file, wild))
                    ++ruins;
                else if (file.find("in_") != std::string_view::npos && any(file, lived))
                    ++homes;
                else
                    ++others;
            }
            // Nobody may sleep in towns; there it takes more to be a ruin.
            if (cell.noSleep())
                return ruins >= 4 && ruins > homes && ruins * 3 > homes + others;
            return ruins >= 4 && ruins * 8 > homes;
        }

        // Lays banks along the paths people walk by and between the pieces of the
        // place, as wide as the room there.
        void findIndoorMist(const MWWorld::CellStore& store, float strength)
        {
            const auto* rays = MWBase::Environment::get().getWorld()->getRayCasting();
            if (!rays)
                return;
            constexpr int walls = MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap;
            const auto started = std::chrono::steady_clock::now();
            std::vector<osg::Vec3f> places;
            const auto* paths = MWBase::Environment::get().getESMStore()->get<ESM::Pathgrid>().search(*store.getCell());
            if (paths && paths->mPoints.size() > 3)
            {
                const auto at = [&](std::size_t i) {
                    const auto& point = paths->mPoints[i];
                    return osg::Vec3f(point.mX, point.mY, point.mZ);
                };
                for (std::size_t i = 0; i < paths->mPoints.size(); ++i)
                    places.push_back(at(i));
                for (const auto& edge : paths->mEdges)
                {
                    if (edge.mV0 >= edge.mV1 || edge.mV1 >= paths->mPoints.size())
                        continue;
                    const osg::Vec3f from = at(edge.mV0), way = at(edge.mV1) - from;
                    const int steps = std::min(static_cast<int>(way.length() / 260), 12);
                    for (int i = 1; i < steps; ++i)
                        places.push_back(from + way * (static_cast<float>(i) / steps));
                }
            }
            const std::size_t walked = places.size();
            // Then wherever a piece of the place stands on a floor.
            for (const auto& ref : store.getReadOnlyStatics().mList)
            {
                const auto& position = ref.mData.getPosition().pos;
                places.emplace_back(position[0], position[1], position[2] + 40);
            }

            struct Bank
            {
                osg::Vec3f mFloor;
                float mWidth;
                bool mWater;
            };
            std::vector<Bank> banks;
            const bool water = store.getCell()->hasWater();
            for (std::size_t number = 0; number < places.size(); ++number)
            {
                const osg::Vec3f& place = places[number];
                constexpr std::size_t most = 600;
                if (banks.size() >= most)
                    break;
                const auto crowded = [&](const osg::Vec3f& spot) {
                    return std::ranges::any_of(banks, [&](const Bank& bank) {
                        const osg::Vec3f apart = bank.mFloor - spot;
                        const float least = std::max(212.f, 0.255f * bank.mWidth);
                        return std::abs(apart.z()) < 110
                            && apart.x() * apart.x() + apart.y() * apart.y() < least * least;
                    });
                };
                if (crowded(place))
                    continue;
                const auto down = rays->castRay(place + osg::Vec3f(0, 0, 50), place - osg::Vec3f(0, 0, 500), walls);
                if (!down.mHit || down.mHitNormal.z() < 0.5f)
                    continue;
                osg::Vec3f floor = down.mHitPos;
                const bool wet = water && floor.z() < store.getWaterLevel();
                if (wet)
                    floor.z() = store.getWaterLevel();
                // Not on ledges and roofs: at the height of a path close by.
                else if (walked > 0 && number >= walked
                    && std::none_of(places.begin(), places.begin() + walked, [&](const osg::Vec3f& path) {
                           const osg::Vec3f apart = path - floor;
                           return std::abs(apart.z()) < 130
                               && apart.x() * apart.x() + apart.y() * apart.y() < 900.f * 900.f;
                       }))
                    continue;
                // How far the walls are, and which way there is more room.
                const osg::Vec3f from = floor + osg::Vec3f(0, 0, 45);
                std::array<float, 8> free{};
                osg::Vec3f open;
                for (std::size_t i = 0; i < free.size(); ++i)
                {
                    constexpr float reach = 520;
                    const float angle = i * osg::PIf / 4;
                    const osg::Vec3f way(std::cos(angle), std::sin(angle), 0);
                    const auto wall = rays->castRay(from, from + way * reach, walls);
                    free[i] = wall.mHit ? (wall.mHitPos - from).length() : reach;
                    open += way * (free[i] / free.size());
                }
                std::ranges::sort(free);
                floor += open * 0.5f;
                banks.push_back({ floor, std::clamp(2.6f * (free[3] + free[4]), 520.f, 2000.f), wet });
            }
            if (banks.empty())
                return;
            float lowest = banks[0].mFloor.z(), highest = lowest;
            for (const auto& bank : banks)
            {
                lowest = std::min(lowest, bank.mFloor.z());
                highest = std::max(highest, bank.mFloor.z());
            }
            std::vector<Render::Vertex> vertices;
            for (std::size_t i = 0; i < banks.size(); ++i)
            {
                const auto& bank = banks[i];
                const float height = std::clamp(0.26f * bank.mWidth, 140.f, 340.f);
                // Mist sinks: less of it high up in the place.
                const float up = (bank.mFloor.z() - lowest) / std::max(highest - lowest, 600.f);
                const float amount = strength * (bank.mWater ? 1.f : 1 - 0.55f * up);
                for (unsigned corner = 0; corner < 4; ++corner)
                {
                    auto& vertex = vertices.emplace_back();
                    vertex.mPosition = { bank.mWidth, 7, static_cast<float>(i) };
                    vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                    vertex.mMaskUV = { amount, height / bank.mWidth };
                    vertex.mNormal = { bank.mFloor.x(), bank.mFloor.y(), bank.mFloor.z() + 0.3f * height };
                }
            }
            mIndoorMistMesh = quadMesh(vertices);
            Log(Debug::Info) << "Interior mist: " << banks.size() << " banks from " << places.size() << " places in "
                             << std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started)
                                    .count()
                             << " ms";
        }

        // Banks of mist for the vertex stage to place around the viewer.
        // kind: 4 near, 5 far (mist.glsl).
        Render::MeshHandle mistMesh(unsigned kind)
        {
            auto& slot = mMistMeshes[kind - 4];
            if (slot)
                return slot->mHandle;
            const unsigned side = kind == 4 ? 16 : 22;
            std::vector<Render::Vertex> vertices;
            for (unsigned quad = 0; quad < side * side; ++quad)
                for (unsigned corner = 0; corner < 4; ++corner)
                {
                    auto& vertex = vertices.emplace_back();
                    vertex.mPosition
                        = { static_cast<float>(quad), static_cast<float>(kind), static_cast<float>(side) };
                    vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                }
            slot = quadMesh(vertices);
            return slot->mHandle;
        }

        struct GpuRainMesh;
        std::unique_ptr<GpuRainMesh> quadMesh(const std::vector<Render::Vertex>& vertices)
        {
            std::vector<std::uint32_t> indices;
            for (std::uint32_t first = 0; first < vertices.size(); first += 4)
                indices.insert(indices.end(), { first, first + 1, first + 2, first, first + 2, first + 3 });
            auto created = std::make_unique<GpuRainMesh>(backend());
            created->mHandle = backend().createMesh(vertices, indices);
            created->mIndices = static_cast<std::uint32_t>(indices.size());
            return created;
        }

        // Clouds around the mountains of Morrowind's exterior, from the coarse
        // heights (WNAM) every land record holds in memory. Mountains are what
        // stands out from the land around it, however high that land is.
        void findPeaks()
        {
            const auto& lands = MWBase::Environment::get().getESMStore()->get<ESM::Land>();
            // Eight samples a cell; the ninth is the next cell's first.
            constexpr int cellSamples = 8;
            constexpr float spacing = 8192.f / cellSamples;
            int minX = 0, minY = 0, maxX = 0, maxY = 0;
            for (auto it = lands.begin(); it != lands.end(); ++it)
            {
                minX = std::min(minX, it->mX);
                minY = std::min(minY, it->mY);
                maxX = std::max(maxX, it->mX);
                maxY = std::max(maxY, it->mY);
            }
            const int width = (maxX - minX + 1) * cellSamples, height = (maxY - minY + 1) * cellSamples;
            if (width > 20000 || height > 20000)
                return;
            std::vector<float> heights(static_cast<std::size_t>(width) * height, 0.f);
            for (auto it = lands.begin(); it != lands.end(); ++it)
            {
                // The coarse heights end at 16256: above it, the real ones.
                constexpr std::int8_t clipped = 127;
                std::unique_ptr<ESM::LandRecordData> full;
                if (std::find(it->mWnam.begin(), it->mWnam.end(), clipped) != it->mWnam.end())
                {
                    full = std::make_unique<ESM::LandRecordData>();
                    it->loadData(ESM::Land::DATA_VHGT, *full);
                }
                for (int y = 0; y < cellSamples; ++y)
                    for (int x = 0; x < cellSamples; ++x)
                    {
                        constexpr int step = (ESM::LandRecordData::sLandSize - 1) / cellSamples;
                        const float value = full && it->mWnam[y * 9 + x] == clipped
                            ? full->mHeights[(y * ESM::LandRecordData::sLandSize + x) * step] / 128
                            : it->mWnam[y * 9 + x];
                        heights[static_cast<std::size_t>((it->mY - minY) * cellSamples + y) * width
                            + (it->mX - minX) * cellSamples + x]
                            = std::max(value, 0.f) * 128;
                    }
            }
            const auto at = [&](int x, int y) {
                return x < 0 || y < 0 || x >= width || y >= height ? 0.f
                                                                   : heights[static_cast<std::size_t>(y) * width + x];
            };
            const auto smooth = [&](float x, float y) {
                const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
                const float fx = x - ix, fy = y - iy;
                return (at(ix, iy) * (1 - fx) + at(ix + 1, iy) * fx) * (1 - fy)
                    + (at(ix, iy + 1) * (1 - fx) + at(ix + 1, iy + 1) * fx) * fy;
            };
            struct Peak
            {
                int mX, mY;
                float mHeight, mRise;
            };
            std::vector<Peak> peaks;
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x)
                {
                    const float own = at(x, y);
                    if (own < 1500)
                        continue;
                    bool highest = true;
                    for (int j = -4; highest && j <= 4; ++j)
                        for (int i = -4; highest && i <= 4; ++i)
                            highest = at(x + i, y + j) < own || (at(x + i, y + j) == own && (j > 0 || (j == 0 && i >= 0)));
                    if (!highest)
                        continue;
                    // Above the land around it, on most sides: close by for a
                    // steep hill, far out for a wide mountain.
                    float rise = 0;
                    for (const float reach : { 10.f, 18.f, 32.f, 50.f })
                    {
                        std::array<float, 16> around;
                        for (std::size_t i = 0; i < around.size(); ++i)
                        {
                            const float angle = i * 2 * osg::PIf / around.size();
                            around[i] = smooth(x + reach * std::cos(angle), y + reach * std::sin(angle));
                        }
                        std::sort(around.begin(), around.end());
                        const float above = own - around[around.size() * 2 / 3];
                        // Rising farther out must be worth the distance.
                        if (above > rise * 1.15f)
                            rise = above;
                    }
                    peaks.push_back({ x, y, own, rise });
                }
            std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.mRise > b.mRise; });
            // What counts as a mountain here follows from the land itself.
            constexpr std::size_t most = 160;
            if (peaks.empty())
                return;
            const float least = std::max(1200.f, 0.3f * peaks[std::min<std::size_t>(peaks.size() - 1, 9)].mRise);
            std::vector<Render::Vertex> vertices;
            unsigned number = 0, used = 0;
            std::vector<Peak> taken;
            for (const Peak& peak : peaks)
            {
                if (used >= most || peak.mRise < least)
                    break;
                // One wreath a mountain, not one for each of its tops.
                if (std::any_of(taken.begin(), taken.end(), [&](const Peak& other) {
                        const float apart = std::hypot(other.mX - peak.mX, other.mY - peak.mY);
                        return apart < 7 || apart * spacing < 1.2f * other.mRise;
                    }))
                    continue;
                taken.push_back(peak);
                ++used;
                const float amount = std::clamp(0.45f + 0.55f * (peak.mRise - least) / least, 0.f, 1.f);
                const float level = peak.mHeight - 0.42f * peak.mRise;
                // Out from the top to where the land falls below the clouds.
                const auto reach = [&](float angle, float to) {
                    float r = 0.5f;
                    while (r < 45 && smooth(peak.mX + r * std::cos(angle), peak.mY + r * std::sin(angle)) > to)
                        r += 0.25f;
                    return r;
                };
                float mean = 0;
                for (int i = 0; i < 12; ++i)
                    mean += reach(i * osg::PIf / 6, level) * spacing / 12;
                const float wide = std::clamp(1.25f * mean, 3200.f, 15000.f);
                const int count = std::clamp(static_cast<int>(2 * osg::PIf * mean / (0.27f * wide)), 9, 30);
                const auto random = [&](unsigned salt) {
                    std::uint32_t seed = (number * 7919u + salt * 104729u + 17u) * 2654435761u;
                    seed ^= seed >> 15;
                    seed *= 2246822519u;
                    return static_cast<float>((seed ^ (seed >> 13)) & 0xffffu) / 65535.f;
                };
                for (int i = 0; i < count; ++i, ++number)
                {
                    const float angle = (i + 0.7f * random(1)) * 2 * osg::PIf / count;
                    const float z = level + (random(2) - 0.5f) * 0.3f * peak.mRise;
                    const float size = wide * (0.5f + 0.6f * random(3));
                    // Clear of the slope: rocks make mountains wider than their land.
                    const float r = reach(angle, z) * 1.06f + 0.14f * size / spacing;
                    for (unsigned corner = 0; corner < 4; ++corner)
                    {
                        auto& vertex = vertices.emplace_back();
                        vertex.mPosition = { size, 6, static_cast<float>(number) };
                        vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                        vertex.mMaskUV = { amount * (0.6f + 0.4f * random(4)), angle };
                        vertex.mNormal = { (minX * cellSamples + peak.mX + r * std::cos(angle)) * spacing,
                            (minY * cellSamples + peak.mY + r * std::sin(angle)) * spacing, z };
                    }
                }
                if (used <= 12)
                    Log(Debug::Info) << "Mountain clouds at " << (minX * cellSamples + peak.mX) * spacing << ", "
                                     << (minY * cellSamples + peak.mY) * spacing << ": height " << peak.mHeight
                                     << ", rises " << peak.mRise << ", " << count << " of " << wide;
            }
            Log(Debug::Info) << "Mountain clouds: " << used << " mountains rising at least " << least;
            if (!vertices.empty())
                mMistMeshes[2] = quadMesh(vertices);
        }

        // Mist lies in the window's scene, over water and before the rain.
        void appendMist(CapturedView& view)
        {
            if (!mDistantLand || !mDistantLand->mMist || !view.mProjection)
                return;
            if (!mPeaksFound && !mDistantLand->mIndoors)
            {
                mPeaksFound = true;
                findPeaks();
            }
            osg::Matrixd rotation = mFrame.mView;
            rotation.setTrans(0, 0, 0);
            std::size_t at = view.mDraws.size();
            for (std::size_t i = 0; i < view.mDraws.size(); ++i)
                if (view.mDraws[i].mClearDepthBefore)
                {
                    at = i;
                    break;
                }
            Render::Draw base;
            base.mClipFromModel = matrix(rotation * *view.mProjection);
            base.mViewFromModel = matrix(rotation);
            base.mRain = true;
            base.mBlend = Render::BlendMode::Alpha;
            base.mDoubleSided = true;
            base.mDepthWrite = false;
            base.mSoftParticles = true;
            base.mCategory = Render::DrawCategory::Particles;
            std::vector<Render::Draw> mist;
            const auto& amount = mDistantLand->mMistAmount;
            if (mDistantLand->mIndoors)
            {
                // For the frame's clustered lights and the room's own light.
                base.mLighting = true;
                base.mClassicFalloff = false;
                for (const auto& draw : view.mDraws)
                    if (draw.mLighting)
                    {
                        base.mSunAmbient = draw.mSunAmbient;
                        for (int i = 0; i < 3; ++i)
                            base.mSunAmbient[i] += 0.3f * draw.mSunDiffuse[i];
                        break;
                    }
                mist.emplace_back(base).mMesh = mIndoorMistMesh->mHandle;
            }
            if (!mDistantLand->mIndoors && mAshPlumeAmount > 0)
            {
                auto& draw = mist.emplace_back(base);
                draw.mMesh = mAshPlumeMesh->mHandle;
                draw.mOpacity = mAshPlumeAmount;
                // It goes into the fog where the mountain does.
                for (const auto& other : view.mDraws)
                    if (other.mFogEnd > draw.mFogEnd)
                    {
                        draw.mFogStart = other.mFogStart;
                        draw.mFogEnd = other.mFogEnd;
                    }
            }
            if (amount[1] > 0 && mMistMeshes[2] && MWBase::Environment::get().getWorld()->isCellExterior())
                mist.emplace_back(base).mMesh = mMistMeshes[2]->mHandle;
            if (amount[0] > 0)
                for (const unsigned kind : { 5u, 4u })
                    mist.emplace_back(base).mMesh = mistMesh(kind);
            view.mDraws.insert(view.mDraws.begin() + at, std::make_move_iterator(mist.begin()),
                std::make_move_iterator(mist.end()));
        }

        // The rain falls in the window's scene, before the first-person depth
        // clear: the player's hands stay in front of it.
        void appendRain(CapturedView& view)
        {
            if (!mRain || !view.mProjection)
                return;
            osg::Matrixd rotation = mFrame.mView;
            rotation.setTrans(0, 0, 0);
            mRain->mClipFromRelative = matrix(rotation * *view.mProjection);
            mRain->mDepthProjection = RenderAssets::depthCoefficients(*view.mProjection, true);
            if (mRainFalling <= 0)
                return;
            std::size_t at = view.mDraws.size();
            for (std::size_t i = 0; i < view.mDraws.size(); ++i)
                if (view.mDraws[i].mClearDepthBefore)
                {
                    at = i;
                    break;
                }
            Render::Draw base;
            base.mClipFromModel = mRain->mClipFromRelative;
            base.mViewFromModel = matrix(rotation);
            base.mRain = true;
            base.mBlend = Render::BlendMode::Alpha;
            base.mDoubleSided = true;
            base.mDepthWrite = false;
            // For the frame's clustered lights.
            base.mLighting = true;
            base.mClassicFalloff = false;
            base.mSoftParticles = true;
            base.mCategory = Render::DrawCategory::Particles;
            std::vector<Render::Draw> rain;
            // Far to near.
            for (const unsigned kind : { 3u, 1u, 2u, 0u })
            {
                auto& draw = rain.emplace_back(base);
                draw.mMesh = rainMesh(kind);
                if (kind != 3)
                {
                    // Lighter rain has fewer drops, not fainter ones.
                    const auto quads = mRainMeshes[kind]->mIndices / 6;
                    draw.mIndexCount = 6 * std::clamp(static_cast<std::uint32_t>(quads * mRainFalling), 1u, quads);
                }
                draw.mOpacity = mRainFalling;
            }
            view.mDraws.insert(view.mDraws.begin() + at, std::make_move_iterator(rain.begin()),
                std::make_move_iterator(rain.end()));
        }

        // Where smoke is, for the upscaler (Render::UpscaleFrame::mSmoke).
        void appendSmokeMap(const CapturedView& view)
        {
            const std::array size{ std::max(mRenderWidth / 4, 2u), std::max(mRenderHeight / 4, 2u) };
            if (mSmokeMapSize != size)
            {
                releaseSmokeMap();
                Render::SamplerState sampler;
                sampler.mWrapS = sampler.mWrapT = Render::TextureWrap::Clamp;
                sampler.mUseMipmaps = false;
                mSmokeMap = backend().createRenderTarget(
                    size[0], size[1], sampler, Render::TargetFormat::ColorRGBA16F, false);
                mSmokeMapSize = size;
            }
            mPasses.push_back({ view.mSmoke, mSmokeMap, { 0, 0, 0, 0 }, true });
            mPasses.back().mReversedDepth = view.mReversedDepth;
            mPasses.back().mLabel = "Smoke map";
        }

        void releaseSmokeMap()
        {
            if (mSmokeMap)
                backend().releaseTexture(std::exchange(mSmokeMap, {}));
            mSmokeMapSize = {};
        }

        // [Shaders] vulkan bloom (bloom.glsl): what emits light, drawn into an
        // image of half the window's size, blurred ever wider in smaller ones
        // and laid over the finished scene.
        void appendBloom(CapturedView& view, std::size_t scenePass)
        {
            if (view.mBloom.empty() || view.mViewport[2] < 64 || view.mViewport[3] < 64)
                return;
            // Before an upscaler: over the part of the window that it takes, so
            // that the light is a part of the scene to it.
            const std::uint32_t width = mUpscaleActive ? mRenderWidth : view.mViewport[2],
                                height = mUpscaleActive ? mRenderHeight : view.mViewport[3];
            if (width < 64 || height < 64)
                return;
            if (mBloomSize != std::array{ width, height })
            {
                releaseBloom();
                Render::SamplerState sampler;
                sampler.mWrapS = sampler.mWrapT = Render::TextureWrap::Clamp;
                sampler.mUseMipmaps = false;
                for (unsigned i = 0; i < mBloomImages.size(); ++i)
                    mBloomImages[i] = backend().createRenderTarget(std::max(width >> (i + 1), 2u),
                        std::max(height >> (i + 1), 2u), sampler, Render::TargetFormat::ColorRGBA16F, false);
                mBloomSize = { width, height };
            }
            if (!mBloomQuad)
            {
                std::vector<Render::Vertex> vertices(4);
                for (unsigned corner = 0; corner < 4; ++corner)
                {
                    const float x = corner == 1 || corner == 2 ? 1.f : 0.f, y = corner >= 2 ? 1.f : 0.f;
                    vertices[corner].mPosition = { 2 * x - 1, 2 * y - 1, 0 };
                    vertices[corner].mUV = { x, y };
                }
                mBloomQuad = quadMesh(vertices);
            }
            constexpr std::size_t levels = std::tuple_size_v<decltype(mBloomImages)>;
            mBloomSteps.clear();
            const auto step = [&](Render::Draw::Bloom kind, Render::TextureHandle from, float strength) {
                auto& draw = mBloomSteps.emplace_back();
                draw.mMesh = mBloomQuad->mHandle;
                draw.mTexture = from;
                draw.mBloom = kind;
                draw.mTint = { strength, strength, strength, 1 };
                draw.mUseVertexColor = false;
                draw.mDoubleSided = true;
                draw.mDepthTest = draw.mDepthWrite = false;
                draw.mBlend
                    = kind == Render::Draw::Bloom::Shrink ? Render::BlendMode::Opaque : Render::BlendMode::Additive;
            };
            for (std::size_t i = 1; i < levels; ++i)
                step(Render::Draw::Bloom::Shrink, mBloomImages[i - 1], 1);
            for (std::size_t i = levels - 1; i > 1; --i)
                step(Render::Draw::Bloom::Grow, mBloomImages[i], 0.9f);
            step(Render::Draw::Bloom::Show, mBloomImages[1], 0.75f * Settings::shaders().mVulkanBloom);

            if (view.mBloomHands
                && std::any_of(view.mDraws.begin(), view.mDraws.end(),
                    [](const Render::Draw& draw) { return draw.mClearDepthBefore; }))
            {
                Render::Draw hands;
                hands.mMesh = mBloomQuad->mHandle;
                hands.mBloom = Render::Draw::Bloom::Hands;
                hands.mClearDepthBefore = true;
                hands.mUseVertexColor = false;
                hands.mDoubleSided = true;
                hands.mDepthTest = hands.mDepthWrite = false;
                hands.mBlend = Render::BlendMode::PremultipliedAlpha;
                const auto at = std::min(*view.mBloomHands, view.mBloom.size());
                view.mBloom.insert(view.mBloom.begin() + static_cast<std::ptrdiff_t>(at), std::move(hands));
            }
            mPasses[scenePass].mBloomDepth = true;
            auto environment = mPasses[scenePass].mEnvironment;
            // The scene's other features need the scene's own data.
            environment.mFeatures[0] = (environment.mFeatures[0] & Render::SceneFeature::PhysicalSky)
                | (mPasses[scenePass].mTarget ? 0u : Render::SceneFeature::BloomWindow);
            // bloomPlace(): how much of the scene's depth the view fills.
            const auto filled = [](std::uint32_t part, std::uint32_t whole) {
                return static_cast<std::uint32_t>(std::lround(65535.0 * std::min(part, whole) / whole));
            };
            // A target of its own (post-processing) is no larger than the view.
            environment.mFeatures[1] = mPasses[scenePass].mTarget
                ? 0u
                : filled(width, view.mViewport[2]) | filled(height, view.mViewport[3]) << 16;
            mPasses.push_back({ view.mBloom, mBloomImages[0], { 0, 0, 0, 0 }, true });
            mPasses.back().mReversedDepth = view.mReversedDepth;
            mPasses.back().mEnvironment = environment;
            mPasses.back().mBloomSources = true;
            mPasses.back().mLabel = "Bloom sources";
            std::span<const Render::Draw> steps(mBloomSteps);
            const auto pass = [&](Render::TextureHandle target, bool overwrite) {
                mPasses.push_back({ steps.first(1), target, { 0, 0, 0, 0 }, overwrite });
                mPasses.back().mLabel = "Bloom blur";
                steps = steps.subspan(1);
            };
            for (std::size_t i = 1; i < levels; ++i)
                pass(mBloomImages[i], true);
            for (std::size_t i = levels - 1; i > 1; --i)
                pass(mBloomImages[i - 1], false);
            pass({}, false);
            mPasses.back().mLabel = "Bloom";
            if (mUpscaleActive)
                mPasses.back().mViewport = { 0, 0, mRenderWidth, mRenderHeight };
        }

        void releaseBloom()
        {
            for (auto& image : mBloomImages)
                if (image)
                    backend().releaseTexture(std::exchange(image, {}));
            mBloomSize = {};
        }

        // After all else in the window's scene but the player's hands.
        void appendGlow(CapturedView& view)
        {
            if (!mNativeGlow || !view.mProjection
                || (Settings::shaders().mVulkanLightGlow <= 0 && Settings::shaders().mVulkanLensFlare <= 0
                    && Settings::shaders().mVulkanSunGlare <= 0))
                return;
            if (!mGlowMesh)
            {
                constexpr unsigned columns = 48;
                std::vector<Render::Vertex> vertices;
                for (unsigned tile = 0; tile < columns * columns / 2; ++tile)
                    for (unsigned corner = 0; corner < 4; ++corner)
                    {
                        auto& vertex = vertices.emplace_back();
                        vertex.mPosition = { static_cast<float>(tile), 8, static_cast<float>(columns) };
                        vertex.mUV = { corner == 1 || corner == 2 ? 1.f : 0.f, corner >= 2 ? 1.f : 0.f };
                    }
                mGlowMesh = quadMesh(vertices);
            }
            osg::Matrixd rotation = mFrame.mView;
            rotation.setTrans(0, 0, 0);
            Render::Draw draw;
            draw.mMesh = mGlowMesh->mHandle;
            draw.mClipFromModel = matrix(rotation * *view.mProjection);
            draw.mViewFromModel = matrix(rotation);
            draw.mRain = true;
            draw.mBlend = Render::BlendMode::Additive;
            draw.mDoubleSided = true;
            draw.mDepthTest = draw.mDepthWrite = false;
            draw.mSoftParticles = true;
            draw.mLighting = true;
            draw.mClassicFalloff = false;
            draw.mCategory = Render::DrawCategory::Particles;
            draw.mTint = { Settings::shaders().mVulkanLightGlow, mFrameUnderwater ? 0.f : Settings::shaders().mVulkanLensFlare.get(),
                1.f, Settings::shaders().mVulkanLightGlowShadows ? 1.f : 0.f };
            draw.mEmission = mSunColor;
            draw.mDiffuse = { mFrameUnderwater ? 0.f : Settings::shaders().mVulkanSunGlare.get(), 0, 0, 0 };
            // Hair and other surfaces that blend with what is behind them are not in the depth, and lamps would glow
            // through them. All else that reads it has been drawn by now.
            std::vector<Render::Draw> last;
            if (Settings::postProcessing().mTransparentPostpass)
                last.swap(view.mDepthReplay);
            draw.mFreshSoftDepth = !last.empty();
            last.push_back(std::move(draw));
            const auto hands = std::find_if(view.mDraws.begin(), view.mDraws.end(),
                [](const Render::Draw& other) { return other.mClearDepthBefore; });
            view.mDraws.insert(hands, std::make_move_iterator(last.begin()), std::make_move_iterator(last.end()));
        }

        struct GpuRainMesh
        {
            explicit GpuRainMesh(Render::Backend& backend)
                : mBackend(backend)
            {
            }
            ~GpuRainMesh()
            {
                if (mHandle)
                    mBackend.releaseMesh(mHandle);
            }
            Render::Backend& mBackend;
            Render::MeshHandle mHandle{};
            std::uint32_t mIndices = 0;
        };
        std::array<std::unique_ptr<GpuRainMesh>, 4> mRainMeshes;
        // Banks near and far, clouds around mountains.
        std::array<std::unique_ptr<GpuRainMesh>, 3> mMistMeshes;
        std::unique_ptr<GpuRainMesh> mAshPlumeMesh;
        std::unique_ptr<GpuRainMesh> mRayMesh;
        float mRayAmount = 0, mRayDepth = 1, mRayShade = 0;
        osg::Vec3f mAshPlumePlace;
        ESM::RefNum mAshPlumeRef;
        std::chrono::steady_clock::time_point mAshPlumeLook{};
        bool mAshPlumeShown = false;
        float mAshPlumeAmount = 0;
        bool mPeaksFound = false;
        // Banks on the floors of the interior mIndoorMistCell, if it has any.
        std::unique_ptr<GpuRainMesh> mIndoorMistMesh;
        ESM::RefId mIndoorMistCell;
        float mIndoorMistStrength = 0;
        osg::ref_ptr<osg::Texture2D> mMistBillows;
        std::shared_ptr<const Render::DistantLandFrame> mDistantLand;
        std::shared_ptr<const Render::WaterLightFrame> mWaterLight;
        std::shared_ptr<const Render::RippleFrame> mRipples;
        osg::ref_ptr<osg::Texture2D> mCaustics, mWaterWaves;
        // The bloom's images, each half as wide as the one before.
        std::array<Render::TextureHandle, 6> mBloomImages{};
        std::array<std::uint32_t, 2> mBloomSize{};
        Render::TextureHandle mSmokeMap{};
        std::array<std::uint32_t, 2> mSmokeMapSize{};
        std::unique_ptr<GpuRainMesh> mBloomQuad;
        std::vector<Render::Draw> mBloomSteps;
        // Tiles of the window for the glow of lamps and the lens flare.
        std::unique_ptr<GpuRainMesh> mGlowMesh;
        bool mNativeGlow = false;
        std::array<float, 4> mSunColor{};
        osg::ref_ptr<osg::Texture2D> mDistantLandMap, mDistantCrags;
        osg::Vec3d mDistantLandEye;
        std::uint64_t mDistantLandSerial = 0;
        std::shared_ptr<Render::RainFrame> mRain;
        osg::ref_ptr<osg::Texture2D> mRainCover;
        osg::Vec3d mRainCoverEye;
        osg::Vec3d mRainPattern;
        double mRainPatternTime = 0;
        float mRainFalling = 0;
        bool mWetSurfaces = false;
        double mWetHours = -1, mWetSeconds = 0;
        float mSurfaceWetness = 0, mPuddleLevel = 0;
        double mShelterTested = 0, mShelterEased = 0;
        float mShelter = 0;
        bool mSheltered = false;
        double mSmallCasterPixels = 0;
        double mShadowMapPixels = 1024;

        // Per-frame settings snapshot (wareya PBR, parallax, terrain blending).
        bool mFrameExterior = false;
        double mFrameWind = 0;
        osg::Vec3d mFrameWindWay{ 0, 1, 0 };
        RenderAssets::WindPath mWindPath;
        // Where fires burn, in the world, and half their width.
        std::vector<std::pair<osg::Vec3d, double>> mFires, mFiresBefore;
        std::uint64_t mFiresSerial = 0;
        // The camera is below the water surface this frame (fog.glsl's rule).
        bool mFrameUnderwater = false;
        // Water on the lens (prepareSplashLens).
        double mSplashLensTime = 0;
        osg::Matrixd mMotionView;
        double mMotionTime = 0;
        osg::Vec3d mSplashLensEye;
        float mSecondsUnder = 0;
        unsigned mSplashLensCount = 0;
        std::chrono::steady_clock::time_point mNextViewStats{};
        bool mLightingModelLogged = false;
        bool mTerrainBlendActive = false;
        bool mTerrainBlendCapture = false;
        float mTerrainBlendDistance = 40;
        std::uint32_t mFrameFeatures = 0;
        // This frame's physical sky (preparePhysicalSky), null when off, and
        // its textures (files/data/textures/omw/sky).
        std::shared_ptr<const Render::PhysicalSkyFrame> mPhysicalSky;
        osg::ref_ptr<osg::Texture2D> mSkyStarMap, mSkyMasser, mSkySecunda;
        osg::ref_ptr<osg::Texture2D> mSkyCloudMapA, mSkyCloudMapB, mSkyCloudSprites;

        // Point-light shadows.
        struct PointCandidate
        {
            const SceneUtil::LightSource* mSource;
            osg::Vec3d mPosition;
            double mRadius;
            double mScore;
        };
        bool mPointShadowCapture = false;
        std::array<PointShadowSlot, Render::PointShadowSet::MaxLights> mPointSlots;
        unsigned mPointShadowCount = 0;
        std::vector<PointCasterCandidate> mPointCasterCandidates;
        // Leaves of RestingBlocks that stand for more of them.
        std::vector<const osgUtil::RenderLeaf*> mPointBlocks;
        std::unordered_map<const osg::Drawable*, std::vector<StaticPointCaster>> mStaticPointCasters;
        std::unordered_map<const osg::Drawable*, std::vector<DynamicPointCaster>> mDynamicPointCasters;
        std::uint64_t mPointGatherSerial = 0;
        std::vector<PointCandidate> mPointCandidates;
        // (slot, face) lists to build this frame.
        std::vector<std::pair<PointShadowSlot*, unsigned>> mPointFaceJobs;
        double mPointFadeTime = 0;
        std::unique_ptr<GpuTexture> mPointAtlas, mPointAtlasDepth;
        unsigned mPointAtlasFace = 0;
        std::shared_ptr<Render::PointShadowSet> mPointShadowSet;
        std::uint64_t mPointAtlasGeneration = 1;
        unsigned mPointAtlasRows = 0;
        // Lights redrawn / reused from cache since the last diagnostics report.
        unsigned mPointShadowRowsRendered = 0, mPointShadowRowsCached = 0;
        osg::observer_ptr<SceneUtil::LightManager> mLightManager;
        // [Shaders] vulkan clustered lighting: frame-wide main-view lights.
        Vulkan::ClusteredLights mClusteredLights;
        bool mClusteredView = false;
    };

    VulkanFrameDriver::VulkanFrameDriver(osgViewer::Viewer& viewer, const Render::BackendOptions& options)
        : mImpl(std::make_unique<Impl>(viewer, options))
    {
    }
    VulkanFrameDriver::~VulkanFrameDriver() = default;
    bool VulkanFrameDriver::isDone() const
    {
        return mImpl->mViewer.done();
    }
    void VulkanFrameDriver::advance(double time)
    {
        mImpl->mViewer.advance(time);
    }
    unsigned VulkanFrameDriver::frameNumber() const
    {
        return mImpl->mViewer.getFrameStamp()->getFrameNumber();
    }
    void VulkanFrameDriver::processEvents()
    {
        mImpl->mViewer.eventTraversal();
    }
    void VulkanFrameDriver::updateScene()
    {
        mImpl->mViewer.updateTraversal();
    }
    void VulkanFrameDriver::renderFrame()
    {
        mImpl->mViewer.renderingTraversals();
    }
    Render::PrecompileResult VulkanFrameDriver::precompile(const Render::PrecompileProgress& progress)
    {
        return mImpl->precompile(progress);
    }
    void VulkanFrameDriver::stop()
    {
        if (mImpl->mStopped)
            return;
        mImpl->mStopped = true;
        try
        {
            mImpl->syncBackend();
        }
        catch (const std::exception& error)
        {
            Log(Debug::Error) << "Vulkan: the last frame failed: " << error.what();
        }
        mImpl->mSubmit.shutdown();
        if (mImpl->mEffects)
            mImpl->mEffects->stop();
        if (mImpl->mStats)
            mImpl->mStats->shutdown();
        mImpl->mViewer.stopThreading();
    }
}
