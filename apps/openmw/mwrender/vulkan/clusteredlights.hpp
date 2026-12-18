#ifndef OPENMW_MWRENDER_VULKAN_CLUSTEREDLIGHTS_H
#define OPENMW_MWRENDER_VULKAN_CLUSTEREDLIGHTS_H

#include <components/render/backend.hpp>
#include <components/sceneutil/lightmanager.hpp>

#include <osg/observer_ptr>

#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace osg
{
    class Camera;
}

namespace MWRender::Vulkan
{
    // Feeds [Shaders] vulkan clustered lighting: the main view's point lights
    // as one frame-wide Render::ClusteredLightSet instead of per-object light
    // lists (see SceneUtil::LightManager::setFrameWideLightingCamera).
    class ClusteredLights
    {
    public:
        // Before the main cull. Registers the camera with the light manager
        // while enabled, so its per-object light lists are skipped, and
        // unregisters it otherwise. Returns whether clustered lighting is active.
        bool begin(SceneUtil::LightManager* manager, osg::Camera& camera, bool enabled);

        // After the main cull: the camera's visible lights in view space,
        // nearest first. Valid until the next build; null when inactive.
        // shadowSources[i] is the light of point-shadow slot i (null: free);
        // each light records its slot (see ClusteredLightSet::mPoints).
        std::shared_ptr<const Render::ClusteredLightSet> build(osg::Camera& camera, unsigned frameNumber,
            std::span<const SceneUtil::LightSource* const> shadowSources = {});

        bool active() const { return mActive; }

    private:
        std::shared_ptr<Render::ClusteredLightSet> mSet;
        unsigned mMissedFrames = 0;
        struct Sorted
        {
            double mKey;
            Render::PointLight mLight;
            const SceneUtil::LightSource* mSource;
        };
        std::vector<Sorted> mSorted;
        // The light source of each of mSet's points (compared, never read).
        std::vector<const SceneUtil::LightSource*> mSources;
        void assignShadowSlots(std::span<const SceneUtil::LightSource* const> shadowSources);
        osg::observer_ptr<SceneUtil::LightManager> mManager;
        bool mActive = false;
    };
}

#endif
