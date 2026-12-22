#include "rainocclusion.hpp"

#include <cmath>

#include <osg/Depth>

#include <components/settings/values.hpp>

#include "vismask.hpp"

namespace MWRender
{
    RainState& RainState::current()
    {
        static RainState state;
        return state;
    }

    bool RainState::nativeRain()
    {
        return Settings::video().mRenderer.get() == "vulkan" && Settings::shaders().mVulkanRain;
    }

    bool RainState::nativeCover()
    {
        return Settings::video().mRenderer.get() == "vulkan"
            && (Settings::shaders().mVulkanRain || Settings::shaders().mVulkanWetSurfaces);
    }

    bool DistantLandMap::wanted()
    {
        return Settings::video().mRenderer.get() == "vulkan" && Settings::shaders().mNativePbr
            && (Settings::shaders().mVulkanDistantLandShade || Settings::shaders().mVulkanMist > 0);
    }

    OverheadMap::OverheadMap(
        const Spec& spec, osg::Group* sceneNode, osg::Group* rootNode, osg::Camera* sceneCamera)
        : mSpec(spec)
        , mRootNode(rootNode)
        , mSceneCamera(sceneCamera)
        , mCamera(new osg::Camera)
    {
        osg::ref_ptr<osg::Texture2D> depth = new osg::Texture2D;
        depth->setTextureSize(mSpec.mResolution, mSpec.mResolution);
        depth->setSourceFormat(GL_DEPTH_COMPONENT);
        depth->setInternalFormat(GL_DEPTH_COMPONENT24);
        depth->setSourceType(GL_UNSIGNED_INT);
        // The frame driver takes depth targets with a shadow comparison for
        // shadow maps: forward depth, casters only.
        depth->setShadowComparison(true);
        depth->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        depth->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        depth->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        depth->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);

        mCamera->setName(mSpec.mName);
        mCamera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        mCamera->setRenderOrder(osg::Camera::PRE_RENDER);
        mCamera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        mCamera->setReferenceFrame(osg::Camera::ABSOLUTE_RF_INHERIT_VIEWPOINT);
        mCamera->setClearMask(GL_DEPTH_BUFFER_BIT);
        mCamera->setNodeMask(0);
        mCamera->setCullMask(Mask_Scene | Mask_Object | Mask_Static | Mask_Terrain);
        mCamera->setViewport(0, 0, mSpec.mResolution, mSpec.mResolution);
        mCamera->attach(osg::Camera::DEPTH_BUFFER, depth);
        mCamera->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING | osg::CullSettings::SMALL_FEATURE_CULLING);
        mCamera->setSmallFeatureCullingPixelSize(mSpec.mSmallest);
        // Forward depth, whatever convention the scene's own state follows, and
        // both sides of every surface: roofs are often single-sided.
        auto* state = mCamera->getOrCreateStateSet();
        state->setAttributeAndModes(new osg::Depth(osg::Depth::LEQUAL, 0, 1, true),
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
        state->setMode(GL_CULL_FACE,
            osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
        mCamera->addChild(sceneNode);
        mRootNode->addChild(mCamera);
    }

    OverheadMap::~OverheadMap()
    {
        mRootNode->removeChild(mCamera);
    }

    void OverheadMap::update(bool wanted)
    {
        mCamera->setNodeMask(0);
        if (!wanted)
        {
            mValid = false;
            return;
        }
        const osg::Vec3d eye = mSceneCamera->getInverseViewMatrix().getTrans();
        // Whole steps: the map's texels stay put in the world.
        const double step = mSpec.mStep;
        const osg::Vec3d centre(std::round(eye.x() / step) * step, std::round(eye.y() / step) * step,
            mSpec.mFollowHeight ? std::round(eye.z() / (2 * step)) * 2 * step : 0);
        const auto now = std::chrono::steady_clock::now();
        // Redrawn soon after a move, then ever more rarely.
        const auto age = now - mDrawn;
        const auto patience = std::chrono::milliseconds(mSpec.mPatience[mSettled < 2 ? 0 : mSettled < 5 ? 1 : 2]);
        const bool moved = !mValid || centre != mCentre;
        if (!moved && age < patience)
            return;
        mSettled = moved ? 0 : mSettled + 1;
        mDrawn = now;
        mCentre = centre;
        mValid = true;
        const double half = mSpec.mExtent / 2;
        mCamera->setProjectionMatrixAsOrtho(-half, half, -half, half, 0, mSpec.mAbove + mSpec.mBelow);
        mCamera->setViewMatrixAsLookAt(centre + osg::Vec3d(0, 0, mSpec.mAbove),
            centre - osg::Vec3d(0, 0, mSpec.mBelow), osg::Vec3d(0, 1, 0));
        mCamera->setNodeMask(Mask_RenderToTexture);
    }
}
