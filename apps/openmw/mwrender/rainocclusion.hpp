#ifndef OPENMW_MWRENDER_RAINOCCLUSION_H
#define OPENMW_MWRENDER_RAINOCCLUSION_H

#include <osg/Camera>
#include <osg/Texture2D>

#include <array>
#include <chrono>

namespace MWRender
{
    // What the native Vulkan renderer needs to know about the rain. Written by
    // the sky manager on the main thread, read there by the frame driver.
    struct RainState
    {
        // 0 dry .. 1 the heaviest vanilla rain (thunderstorm).
        float mIntensity = 0;
        // Velocity of the falling drops, world units per second.
        osg::Vec3f mVelocity{ 0, 0, -1400 };

        // Drops on the lens this frame, 0-1 (set by the frame driver).
        float mLens = 0;
        // Water on the lens from a splash or from surfacing (set by the frame driver): how much, 0-1, its age in
        // seconds, the film that runs off after surfacing, 0-1, and a number that places the drops.
        osg::Vec4f mSplashLens;
        // Blur of the view under water, 0-1 (set by the frame driver).
        float mUnderwaterBlur = 0;
        float mUnderwaterWarp = 0;
        float mUnderwaterTurn = 0;
        // Motion blur (VulkanFrameDriver::prepareMotionBlur, internal_motionblur.omwfx): where the picture was
        // a frame ago, the player and which way is up as the camera sees them. Nothing to do if mMotionUp.w is 0.
        osg::Vec4f mMotionX, mMotionY, mMotionW, mMotionPlayer, mMotionUp;

        // The strongest splash since the last frame: where in the world, and its strength, 0-1. Written by the
        // ripple simulation.
        osg::Vec4f mSplash;

        static RainState& current();
        // [Shaders] vulkan rain: the renderer draws the rain itself.
        static bool nativeRain();
        // Anything needs to know what the rain can reach.
        static bool nativeCover();
    };

    // The world seen from straight above, as a depth map around the camera.
    // Vulkan only (the frame driver finds the camera by name). It is redrawn
    // when the viewer has moved on, and now and then for objects that have
    // loaded since.
    class OverheadMap
    {
    public:
        struct Spec
        {
            const char* mName;
            int mResolution;
            // World units across the map, and that it moves by.
            double mExtent;
            double mStep;
            // Heights it spans: around the viewer, or fixed in the world.
            double mAbove;
            double mBelow;
            bool mFollowHeight;
            // Objects smaller than this many texels are left out.
            float mSmallest;
            // Milliseconds between redraws after a move: at first, then, at last.
            std::array<int, 3> mPatience;
        };

        OverheadMap(const Spec& spec, osg::Group* sceneNode, osg::Group* rootNode, osg::Camera* sceneCamera);
        ~OverheadMap();
        OverheadMap(const OverheadMap&) = delete;
        OverheadMap& operator=(const OverheadMap&) = delete;

        // Before the frame's cull traversal.
        void update(bool wanted);

    private:
        const Spec& mSpec;
        osg::Group* mRootNode;
        osg::Camera* mSceneCamera;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::Vec3d mCentre;
        std::chrono::steady_clock::time_point mDrawn{};
        unsigned mSettled = 0;
        bool mValid = false;
    };

    // What lies below this map's surface is sheltered from the rain.
    struct RainOcclusion
    {
        static constexpr const char* CameraName = "Rain cover";
        static constexpr double Extent = 8192;
        static constexpr double Reach = 8192;
        static constexpr OverheadMap::Spec Map{ CameraName, 2048, Extent, Extent / 16, Reach, Reach, true, 4,
            { 700, 3000, 10000 } };
    };

    // Land and rocks far around, for the shade on them (distantland.comp).
    struct DistantLandMap
    {
        static constexpr const char* CameraName = "Distant land map";
        static constexpr double Extent = 98304;
        static constexpr double Top = 48000;
        static constexpr double Bottom = -8000;
        static constexpr OverheadMap::Spec Map{ CameraName, 2048, Extent, 4096, Top, -Bottom, false, 3,
            { 1500, 5000, 20000 } };

        static bool wanted();
    };
}

#endif
