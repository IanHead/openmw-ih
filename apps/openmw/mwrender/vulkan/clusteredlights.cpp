#include "clusteredlights.hpp"

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>

#include <osg/BoundingSphere>
#include <osg/Camera>
#include <osg/Polytope>

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace MWRender::Vulkan
{
    bool ClusteredLights::begin(SceneUtil::LightManager* manager, osg::Camera& camera, bool enabled)
    {
        double left, right, bottom, top, zNear, zFar;
        // The grid needs a perspective view; OpenGL clustered lighting (never
        // active with this renderer) would own the light manager instead.
        const bool usable = enabled && manager && !manager->getClusteredLighting()
            && camera.getProjectionMatrix().getFrustum(left, right, bottom, top, zNear, zFar) && zNear > 0;
        if (auto* previous = mManager.get();
            previous && (previous != manager || !usable) && previous->getFrameWideLightingCamera() == &camera)
            previous->setFrameWideLightingCamera(nullptr);
        if (usable)
        {
            manager->setFrameWideLightingCamera(&camera);
            mManager = manager;
        }
        else
            mManager = nullptr;
        mActive = usable;
        return mActive;
    }

    void ClusteredLights::assignShadowSlots(std::span<const SceneUtil::LightSource* const> shadowSources)
    {
        // position.w: point-shadow slot + 1, or 0 without a shadow. (The
        // constant attenuation it used to repeat is attenuation.x.)
        if (!mSet || mSources.size() != mSet->mPoints.size())
            return;
        for (std::size_t i = 0; i < mSources.size(); ++i)
        {
            float code = 0;
            for (std::size_t slot = 0; slot < shadowSources.size(); ++slot)
                if (shadowSources[slot] && shadowSources[slot] == mSources[i])
                {
                    code = static_cast<float>(slot + 1);
                    break;
                }
            mSet->mPoints[i].mPosition[3] = code;
        }
    }

    std::shared_ptr<const Render::ClusteredLightSet> ClusteredLights::build(
        osg::Camera& camera, unsigned frameNumber, std::span<const SceneUtil::LightSource* const> shadowSources)
    {
        auto* manager = mManager.get();
        if (!mActive || !manager)
            return {};
        const osg::Matrixd& projection = camera.getProjectionMatrix();
        double left, right, bottom, top, zNear, zFar;
        if (!projection.getFrustum(left, right, bottom, top, zNear, zFar) || !(zNear > 0))
            return {};
        // OpenGL clustered lighting's far plane: lights fade out completely
        // at the maximum light distance (one cell when fading is disabled).
        double clusterFar = manager->getPointLightFadeEnd();
        if (clusterFar == 0)
            clusterFar = Constants::CellSizeInUnits;
        clusterFar = std::max(clusterFar, zNear * 2);

        // Lights are gathered (and distance-faded) by the light manager while
        // culling this camera; see LightManager::setFrameWideLightingCamera.
        const auto* lights = manager->getFrameLightsInViewSpace(&camera);
        if (!lights)
        {
            // No list this frame (e.g. the cull didn't rebuild it): reuse the
            // previous frame's lights. Returning an empty set made every point
            // light in the view blink off for one frame.
            if (++mMissedFrames % 600 == 1)
                Log(Debug::Warning) << "Vulkan clustered lighting: no light list for the main view this frame ("
                                    << mMissedFrames << " so far); reusing the previous frame's lights";
            assignShadowSlots(shadowSources);
            return mSet;
        }

        if (!mSet)
            mSet = std::make_shared<Render::ClusteredLightSet>();
        auto& set = *mSet;
        set.mPoints.clear();
        for (std::size_t i = 0; i < 16; ++i)
            set.mProjection[i] = static_cast<float>(projection.ptr()[i]);
        set.mNear = static_cast<float>(zNear);
        set.mFar = static_cast<float>(clusterFar);
        osg::Polytope frustum;
        frustum.setToUnitFrustum();
        frustum.transformProvidingInverse(projection);
        const osg::Matrixd& view = camera.getViewMatrix();
        const double multiplier = manager->getPointLightRadiusMultiplier();
        mSorted.clear();
        for (const auto& bound : *lights)
        {
            auto* source = bound.mLightSource;
            if (!source)
                continue;
            const double radius = source->getRadius() * multiplier;
            if (!(radius > 0) || !std::isfinite(radius))
                continue;
            const auto* light = source->getLight(frameNumber);
            // The same view-space position as per-object light lists, which
            // point-light shadows match against.
            const osg::Vec4d position = osg::Vec4d(light->getPosition()) * view;
            const osg::Vec3d center(position.x(), position.y(), position.z());
            if (!center.valid())
                continue;
            // Twice the radius, as OpenGL clustered lighting culls: Gouraud-
            // shaded triangles crossing the screen edge still reach lights
            // just outside the view through their off-screen vertices.
            if (-center.z() - radius >= clusterFar
                || !frustum.contains(osg::BoundingSphere(osg::Vec3f(center), static_cast<float>(radius * 2))))
                continue;
            const osg::Vec4f ambient = light->getAmbient();
            const osg::Vec4f diffuse = light->getDiffuse();
            const osg::Vec4f specular = light->getSpecular();
            const float c = light->getConstantAttenuation();
            const float l = light->getLinearAttenuation();
            const float q = light->getQuadraticAttenuation();
            const auto r = static_cast<float>(radius);
            // Packed exactly like a decoded LightBuffer entry.
            Render::PointLight packed;
            packed.mPosition = { static_cast<float>(center.x()), static_cast<float>(center.y()),
                static_cast<float>(center.z()), c };
            packed.mAmbient = { ambient.r(), ambient.g(), ambient.b(), l };
            packed.mDiffuse = { diffuse.r(), diffuse.g(), diffuse.b(), q };
            packed.mSpecular = { specular.r(), specular.g(), specular.b(), r };
            packed.mAttenuation = { c, l, q, r };
            const auto values = { packed.mAmbient, packed.mDiffuse, packed.mSpecular, packed.mAttenuation };
            if (!std::all_of(values.begin(), values.end(), [](const auto& value) {
                    return std::all_of(value.begin(), value.end(), [](float v) { return std::isfinite(v); });
                }))
                continue;
            // Nearest light surface first, as OpenGL clustered lighting sorts.
            mSorted.push_back({ center.length2() - radius * radius, packed, source });
        }
        std::stable_sort(mSorted.begin(), mSorted.end(),
            [](const auto& left, const auto& right) { return left.mKey < right.mKey; });
        set.mPoints.reserve(mSorted.size());
        mSources.clear();
        mSources.reserve(mSorted.size());
        for (const auto& entry : mSorted)
        {
            set.mPoints.push_back(entry.mLight);
            mSources.push_back(entry.mSource);
        }
        assignShadowSlots(shadowSources);
        return mSet;
    }
}
