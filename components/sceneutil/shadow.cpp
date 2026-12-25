#include "shadow.hpp"

#include <algorithm>

#include <limits>

#include <osgShadow/ShadowSettings>
#include <osgShadow/ShadowedScene>

#include <components/misc/strings/algorithm.hpp>
#include <components/settings/categories/shadows.hpp>
#include <components/settings/categories/video.hpp>
#include <components/settings/values.hpp>
#include <components/stereo/stereomanager.hpp>

#include "mwshadowtechnique.hpp"

namespace SceneUtil
{
    using namespace osgShadow;

    ShadowManager* ShadowManager::sInstance = nullptr;

    const ShadowManager& ShadowManager::instance()
    {
        if (sInstance)
            return *sInstance;
        else
            throw std::logic_error("No ShadowManager exists yet");
    }

    void ShadowManager::setupShadowSettings(
        const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager)
    {
        mEnableShadows = settings.mEnableShadows;

        if (mEnableShadows)
            mShadowTechnique->enableShadows();
        else
            mShadowTechnique->disableShadows();

        mShadowSettings->setReceivesShadowTraversalMask(~0u);

        const int numberOfShadowMapsPerLight = settings.mNumberOfShadowMaps;

        mShadowSettings->setNumShadowMapsPerLight(numberOfShadowMapsPerLight);
        mShadowSettings->setBaseShadowTextureUnit(shaderManager.reserveGlobalTextureUnits(
            Shader::ShaderManager::Slot::ShadowMaps, numberOfShadowMapsPerLight));

        const float maximumShadowMapDistance = settings.mMaximumShadowMapDistance;
        if (maximumShadowMapDistance > 0)
        {
            const float shadowFadeStart = settings.mShadowFadeStart;
            mShadowTechnique->setMaximumShadowMapDistance(maximumShadowMapDistance);
            mShadowTechnique->setShadowFadeStart(maximumShadowMapDistance * shadowFadeStart);
        }
        else
        {
            mShadowTechnique->setMaximumShadowMapDistance(std::numeric_limits<float>::max());
            mShadowTechnique->setShadowFadeStart(std::numeric_limits<float>::max());
        }

        mShadowSettings->setMinimumShadowMapNearFarRatio(settings.mMinimumLispsmNearFarRatio);

        const std::string& computeSceneBounds = settings.mComputeSceneBounds;
        if (Misc::StringUtils::ciEqual(computeSceneBounds, "primitives"))
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::COMPUTE_NEAR_FAR_USING_PRIMITIVES);
        else if (Misc::StringUtils::ciEqual(computeSceneBounds, "bounds"))
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::COMPUTE_NEAR_FAR_USING_BOUNDING_VOLUMES);
        else
            mShadowSettings->setComputeNearFarModeOverride(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);

        const short mapres = static_cast<short>(settings.mShadowMapResolution);
        mShadowSettings->setTextureSize(osg::Vec2s(mapres, mapres));

        mShadowTechnique->setSplitPointUniformLogarithmicRatio(settings.mSplitPointUniformLogarithmicRatio);
        mShadowTechnique->setSplitPointDeltaBias(settings.mSplitPointBias);

        mShadowTechnique->setCasterExtrusionLimit(settings.mShadowCasterExtrusionLimit);
        mShadowTechnique->setDistributionFitting(settings.mShadowDistributionFitting);
        mShadowTechnique->setCasterMinScreenRadius(settings.mShadowSmallCasterScreenPixels);
        mShadowTechnique->setFarCascadeInterval(static_cast<unsigned>(settings.mFarShadowCascadeInterval.get()));

        mShadowTechnique->setPolygonOffset(settings.mPolygonOffsetFactor, settings.mPolygonOffsetUnits);

        if (settings.mUseFrontFaceCulling)
            mShadowTechnique->enableFrontFaceCulling();
        else
            mShadowTechnique->disableFrontFaceCulling();

        mShadowSettings->setMultipleShadowMapHint(osgShadow::ShadowSettings::CASCADED);

        // OSG's debug HUD substitutes color textures for depth shadow maps;
        // the native receiver must keep sampling real depth attachments.
        if (mEnableShadows && settings.mEnableDebugHud && !mNativeRendering)
            mShadowTechnique->enableDebugHUD();
        else
            mShadowTechnique->disableDebugHUD();
    }

    void ShadowManager::setOutdoorShadowCastingMask(unsigned int mask)
    {
        mOutdoorShadowCastingMask = mask;
    }

    void ShadowManager::setIndoorShadowCastingMask(unsigned int mask)
    {
        mIndoorShadowCastingMask = mask;
    }

    void ShadowManager::setupShaders(Shader::ShaderManager& shaderManager) const
    {
        mShadowTechnique->setupCastingShader(shaderManager);
    }

    void ShadowManager::disableShadowsForStateSet(osg::StateSet& stateset) const
    {
        osg::ref_ptr<osg::Image> fakeShadowMapImage = new osg::Image();
        fakeShadowMapImage->allocateImage(1, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT);
        *(float*)fakeShadowMapImage->data() = std::numeric_limits<float>::infinity();
        osg::ref_ptr<osg::Texture> fakeShadowMapTexture = new osg::Texture2D(fakeShadowMapImage);
        fakeShadowMapTexture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        fakeShadowMapTexture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        fakeShadowMapTexture->setShadowComparison(true);
        fakeShadowMapTexture->setShadowCompareFunc(osg::Texture::ShadowCompareFunc::ALWAYS);
        for (unsigned int i = mShadowSettings->getBaseShadowTextureUnit();
            i < mShadowSettings->getBaseShadowTextureUnit() + mShadowSettings->getNumShadowMapsPerLight(); ++i)
        {
            stateset.setTextureAttribute(i, fakeShadowMapTexture,
                osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
            stateset.addUniform(new osg::Uniform(
                ("shadowTexture" + std::to_string(i - mShadowSettings->getBaseShadowTextureUnit())).c_str(),
                static_cast<int>(i)));
        }
        stateset.addUniform(new osg::Uniform("maximumShadowMapDistance", 0.00001f));
        stateset.addUniform(new osg::Uniform("shadowFadeStart", 0.0f));
    }

    ShadowManager::ShadowManager(osg::ref_ptr<osg::Group> sceneRoot, osg::ref_ptr<osg::Group> rootNode,
        unsigned int outdoorShadowCastingMask, unsigned int indoorShadowCastingMask, unsigned int worldMask,
        const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager, bool nativeRendering)
        : mNativeRendering(nativeRendering)
        , mShadowedScene(new osgShadow::ShadowedScene)
        , mShadowTechnique(new MWShadowTechnique)
        , mOutdoorShadowCastingMask(outdoorShadowCastingMask)
        , mIndoorShadowCastingMask(indoorShadowCastingMask)
    {
        if (sInstance)
            throw std::logic_error("A ShadowManager already exists");

        mShadowedScene->setShadowTechnique(mShadowTechnique);

        if (Stereo::getStereo())
            Stereo::Manager::instance().setShadowTechnique(mShadowTechnique);

        mShadowedScene->addChild(sceneRoot);
        rootNode->addChild(mShadowedScene);
        mShadowedScene->setNodeMask(sceneRoot->getNodeMask());

        mShadowSettings = mShadowedScene->getShadowSettings();
        setupShadowSettings(settings, shaderManager);

        mShadowTechnique->setWorldMask(worldMask);

        enableOutdoorMode();

        sInstance = this;
    }

    ShadowManager::~ShadowManager()
    {
        if (Stereo::getStereo())
            Stereo::Manager::instance().setShadowTechnique(nullptr);
    }

    Shader::ShaderManager::DefineMap ShadowManager::getShadowDefines(const Settings::ShadowsCategory& settings) const
    {
        // The native bridge consumes the technique's cameras and uniforms;
        // it does not execute the generated OpenGL receiving shaders.
        if (!settings.mEnableShadows || mNativeRendering)
            return getShadowsDisabledDefines();

        Shader::ShaderManager::DefineMap definesWithShadows;

        definesWithShadows["shadows_enabled"] = "1";

        for (unsigned int i = 0; i < mShadowSettings->getNumShadowMapsPerLight(); ++i)
            definesWithShadows["shadow_texture_unit_list"] += std::to_string(i) + ",";
        // remove extra comma
        definesWithShadows["shadow_texture_unit_list"] = definesWithShadows["shadow_texture_unit_list"].substr(
            0, definesWithShadows["shadow_texture_unit_list"].length() - 1);

        definesWithShadows["useShadowDebugOverlay"] = settings.mEnableDebugOverlay ? "1" : "0";

        // switch this to reading settings if it's ever exposed to the user
        definesWithShadows["perspectiveShadowMaps"]
            = mShadowSettings->getShadowMapProjectionHint() == ShadowSettings::PERSPECTIVE_SHADOW_MAP ? "1" : "0";

        definesWithShadows["disableNormalOffsetShadows"] = settings.mNormalOffsetDistance == 0.0 ? "1" : "0";

        definesWithShadows["shadowNormalOffset"] = std::to_string(settings.mNormalOffsetDistance);

        definesWithShadows["limitShadowMapDistance"] = settings.mMaximumShadowMapDistance > 0 ? "1" : "0";

        definesWithShadows["softShadows"] = settings.mSoftShadows ? "1" : "0";
        definesWithShadows["shadowMapResolution"] = std::to_string(settings.mShadowMapResolution) + ".0";

        return definesWithShadows;
    }

    Shader::ShaderManager::DefineMap ShadowManager::getShadowsDisabledDefines()
    {
        Shader::ShaderManager::DefineMap definesWithoutShadows;

        definesWithoutShadows["shadows_enabled"] = "0";

        definesWithoutShadows["shadow_texture_unit_list"] = "";

        definesWithoutShadows["useShadowDebugOverlay"] = "0";

        definesWithoutShadows["perspectiveShadowMaps"] = "0";

        definesWithoutShadows["disableNormalOffsetShadows"] = "0";

        definesWithoutShadows["shadowNormalOffset"] = "0.0";

        definesWithoutShadows["limitShadowMapDistance"] = "0";

        definesWithoutShadows["softShadows"] = "0";
        definesWithoutShadows["shadowMapResolution"] = "1024.0";

        return definesWithoutShadows;
    }

    void ShadowManager::enableIndoorMode(const Settings::ShadowsCategory& settings)
    {
        mOutdoor = false;
        // Indoor "sun" shadows come from a fixed fake direction and ignore
        // ceilings (upper floors shadow the rooms below). With Vulkan point-light
        // shadows, the room's real lights cast instead.
        const bool pointShadowsReplace
            = Settings::video().mRenderer.get() == "vulkan" && settings.mPointLightShadowsInterior;
        if (settings.mEnableIndoorShadows && !pointShadowsReplace)
            mShadowSettings->setCastsShadowTraversalMask(mIndoorShadowCastingMask);
        else
            mShadowTechnique->disableShadows(true);
    }

    void ShadowManager::setCasterOcclusion(const OcclusionCuller* culler)
    {
        mShadowTechnique->setCasterOcclusion(culler);
    }

    void ShadowManager::setSunShadowFade(float fade, float moonlit)
    {
        fade = std::clamp(fade, 0.f, 1.f);
        moonlit = std::clamp(moonlit, 0.f, 1.f);
        if (fade == mSunShadowFade && moonlit == mNightShadows)
            return;
        const bool wasOff = mSunShadowFade <= 0.f && mNightShadows <= 0.f;
        const bool off = fade <= 0.f && moonlit <= 0.f;
        mSunShadowFade = fade;
        mNightShadows = moonlit;
        if (mOutdoor && mEnableShadows && wasOff != off)
        {
            if (off)
                mShadowTechnique->disableShadows(true);
            else
                mShadowTechnique->enableShadows();
        }
    }

    void ShadowManager::enableOutdoorMode()
    {
        mOutdoor = true;
        if (mEnableShadows && (mSunShadowFade > 0.f || mNightShadows > 0.f))
            mShadowTechnique->enableShadows();
        else if (mEnableShadows)
            mShadowTechnique->disableShadows(true);
        mShadowSettings->setCastsShadowTraversalMask(mOutdoorShadowCastingMask);
    }

}
