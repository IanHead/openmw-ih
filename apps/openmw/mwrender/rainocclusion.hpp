#ifndef OPENMW_MWRENDER_RAINOCCLUSION_H
#define OPENMW_MWRENDER_RAINOCCLUSION_H

#include <osg/Camera>
#include <osg/Texture2D>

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

        static RainState& current();
        // [Shaders] vulkan rain: the renderer draws the rain itself.
        static bool nativeRain();
        // Anything needs to know what the rain can reach.
        static bool nativeCover();
    };

    // The world seen from straight above, as a depth map around the camera:
    // what lies below its surface is sheltered from the rain. Vulkan only (the
    // frame driver finds the camera by name). It is redrawn when the viewer
    // has moved on, and now and then for objects that have loaded since.
    class RainOcclusion
    {
    public:
        static constexpr const char* CameraName = "Rain cover";
        static constexpr int Resolution = 2048;
        // World units across the map, and above and below the viewer.
        static constexpr double Extent = 8192;
        static constexpr double Reach = 8192;

        RainOcclusion(osg::Group* sceneNode, osg::Group* rootNode, osg::Camera* sceneCamera);
        ~RainOcclusion();
        RainOcclusion(const RainOcclusion&) = delete;
        RainOcclusion& operator=(const RainOcclusion&) = delete;

        // Before the frame's cull traversal.
        void update(bool wanted);

    private:
        osg::Group* mRootNode;
        osg::Camera* mSceneCamera;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::Vec3d mCentre;
        std::chrono::steady_clock::time_point mDrawn{};
        unsigned mSettled = 0;
        bool mValid = false;
    };
}

#endif
