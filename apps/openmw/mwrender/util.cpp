#include "util.hpp"

#include <algorithm>
#include <cmath>

#include <osg/MatrixTransform>
#include <osg/Node>
#include <osg/ValueObject>

#include <components/misc/resourcehelpers.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>
#include <components/sceneutil/nodecallback.hpp>
#include <components/sceneutil/spellvolume.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/sceneutil/visitor.hpp>
#include <components/settings/values.hpp>

#include "vismask.hpp"

namespace MWRender
{
    namespace
    {
        // The light a spell throws on what is around it: flares up, trembles and dies away with it.
        class SpellLight : public SceneUtil::NodeCallback<SpellLight, SceneUtil::LightSource*>
        {
        public:
            SpellLight(const SceneUtil::SpellVolume& spell, float power)
                : mLook(spell.getLook())
                , mDuration(spell.getDuration())
                , mPower(power)
            {
            }

            void operator()(SceneUtil::LightSource* node, osg::NodeVisitor* nv)
            {
                using School = SceneUtil::SpellVolume::School;
                using Phase = SceneUtil::SpellVolume::Phase;
                const double now = nv->getFrameStamp()->getSimulationTime();
                if (mStart < 0)
                    mStart = now;
                const double age = now - mStart;
                float power = mPower * static_cast<float>(std::min(1.0, age * 14));
                if (mDuration > 0)
                {
                    const float left = static_cast<float>(std::clamp(1 - age / mDuration, 0.0, 1.0));
                    // Bursts are brightest as they go off.
                    if (mLook.mPhase == Phase::Cast)
                        power *= std::min(1.f, left * 2.5f);
                    else
                        power *= left * (0.6f + 0.8f * static_cast<float>(std::exp(-age * 5)));
                }
                if (mLook.mSchool == School::Fire)
                    power *= static_cast<float>(0.88 + 0.08 * std::sin(age * 23) + 0.06 * std::sin(age * 37 + 1));
                else if (mLook.mSchool == School::Shock)
                    power *= static_cast<float>(0.72 + 0.2 * std::sin(age * 41) * std::sin(age * 17 + 2)
                        + 0.12 * std::sin(age * 71));
                osg::Vec4f color(mLook.mHue[0] * power, mLook.mHue[1] * power, mLook.mHue[2] * power, 1);
                SceneUtil::Light* light = node->getLight(nv->getTraversalNumber());
                light->setDiffuse(color);
                light->setSpecular(color);
                traverse(node, nv);
            }

        private:
            SceneUtil::SpellVolume::Look mLook;
            double mDuration, mStart = -1;
            float mPower;
        };

        struct TextureOverrideVisitor : osg::NodeVisitor
        {
            explicit TextureOverrideVisitor(VFS::Path::NormalizedView texture, Resource::ResourceSystem* resourcesystem)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mTexture(texture)
                , mResourcesystem(resourcesystem)
            {
            }

            void apply(osg::Node& node) override
            {
                int index = 0;
                if (node.getUserValue("overrideFx", index))
                {
                    if (index == 1)
                        overrideTexture(mTexture, mResourcesystem, node);
                }
                traverse(node);
            }

            VFS::Path::NormalizedView mTexture;
            Resource::ResourceSystem* mResourcesystem;
        };
    }

    void overrideFirstRootTexture(
        VFS::Path::NormalizedView texture, Resource::ResourceSystem* resourceSystem, osg::Node& node)
    {
        TextureOverrideVisitor overrideVisitor(texture, resourceSystem);
        node.accept(overrideVisitor);
    }

    void overrideTexture(VFS::Path::NormalizedView texture, Resource::ResourceSystem* resourceSystem, osg::Node& node)
    {
        if (texture.empty())
            return;
        const VFS::Path::Normalized correctedTexture
            = Misc::ResourceHelpers::correctTexturePath(texture, *resourceSystem->getVFS());
        // Not sure if wrap settings should be pulled from the overridden texture?
        osg::ref_ptr<osg::Texture2D> tex
            = new osg::Texture2D(resourceSystem->getImageManager()->getImage(correctedTexture));
        tex->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        tex->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        resourceSystem->getSceneManager()->applyFilterSettings(tex);

        osg::ref_ptr<osg::StateSet> stateset;
        if (const osg::StateSet* const src = node.getStateSet())
            stateset = new osg::StateSet(*src, osg::CopyOp::SHALLOW_COPY);
        else
            stateset = new osg::StateSet;

        stateset->setTextureAttribute(0, tex, osg::StateAttribute::OVERRIDE);
        stateset->setTextureAttribute(0, new SceneUtil::TextureType("diffuseMap"), osg::StateAttribute::OVERRIDE);

        node.setStateSet(stateset);
    }

    bool shouldAddMSAAIntermediateTarget()
    {
        return Settings::shaders().mAntialiasAlphaTest && Settings::video().mAntialiasing > 1;
    }

    bool replaceSpellModel(
        osg::Group& parent, osg::Node& original, std::string_view model, double length, bool loop, float scale, bool worn)
    {
        if (!Settings::shaders().mVulkanMagic || Settings::video().mRenderer.get() != "vulkan")
            return false;
        const auto look = SceneUtil::SpellVolume::lookOf(model);
        using Phase = SceneUtil::SpellVolume::Phase;
        if (!look || (!loop && look->mPhase != Phase::Bolt && length <= 0.1))
            return false;
        const bool lasting = loop || look->mPhase == Phase::Bolt || look->mPhase == Phase::Shield;
        // Nobody wants to stand in fireworks all day.
        const float strength = worn && look->mPhase != Phase::Shield ? 0.045f : worn ? 0.6f : 1.f;
        osg::ref_ptr<SceneUtil::SpellVolume> volume = new SceneUtil::SpellVolume(
            *look, lasting ? 0 : std::min(length, look->mPhase == Phase::Area ? 1.7 : 1.4), strength);
        osg::Matrixf place;
        // How far its light reaches and how strong it is.
        float reach = 380, power = 1.1f, high = 80, hollow = 90;
        switch (look->mPhase)
        {
            case Phase::Cast:
            case Phase::Hit:
                // About a body that stands 128 high.
                place = osg::Matrixf::scale(78, 78, 78) * osg::Matrixf::translate(0, 0, 64);
                break;
            case Phase::Shield:
                place = osg::Matrixf::scale(48, 48, 78) * osg::Matrixf::translate(0, 0, 66);
                reach = 230;
                power = 0.45f;
                break;
            case Phase::Area:
            {
                // Its parent is scaled by twice the radius in feet.
                const float radius = std::max(11.f * 1.15f, 60.f / std::max(scale, 0.01f));
                place = osg::Matrixf::scale(radius, radius, radius);
                reach = std::clamp(radius * scale * 3.5f, 400.f, 1100.f);
                power = 1.6f;
                // Off the ground, or it would only graze it.
                high = radius * 0.45f;
                hollow = 30;
                break;
            }
            case Phase::Bolt:
                place = osg::Matrixf::scale(95, 95, 95);
                reach = 420;
                high = 0;
                hollow = 45;
                break;
        }
        osg::ref_ptr<osg::MatrixTransform> stand = new osg::MatrixTransform(place);
        stand->setNodeMask(Mask_Effect);
        stand->addChild(volume);
        parent.addChild(stand);
        original.setNodeMask(0);

        SceneUtil::Light light;
        SceneUtil::configureLight(light, reach, false);
        light.setDiffuse(osg::Vec4f(0, 0, 0, 1));
        light.setAmbient(osg::Vec4f(0, 0, 0, 1));
        light.setSpecular(osg::Vec4f(0, 0, 0, 1));
        osg::ref_ptr<SceneUtil::LightSource> source = new SceneUtil::LightSource;
        source->setNodeMask(Mask_Lighting);
        source->setRadius(reach);
        source->setCastsShadows(!worn);
        source->setSpell(hollow);
        source->setLight(light);
        source->addUpdateCallback(new SpellLight(
            *volume, power * strength * (look->mSchool == SceneUtil::SpellVolume::School::Poison ? 0.18f
                    : look->mSchool == SceneUtil::SpellVolume::School::Drain ? 0.45f
                                                                          : 1.f)));
        osg::ref_ptr<osg::MatrixTransform> lamp = new osg::MatrixTransform(osg::Matrixf::translate(0, 0, high));
        lamp->addChild(source);
        parent.addChild(lamp);
        return true;
    }
}
