#include "effectmanager.hpp"

#include <osg/PositionAttitudeTransform>

#include <osgUtil/CullVisitor>

#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>

#include <components/sceneutil/controller.hpp>
#include <components/sceneutil/nodecallback.hpp>

#include "animation.hpp"
#include "util.hpp"
#include "vismask.hpp"

#include <algorithm>

namespace MWRender
{
    namespace
    {
        /// Updates an effect only while it is in some camera's view. Mods place hundreds around the player. Their
        /// time runs in EffectManager and their particles stand still out of view anyway.
        class VisibleEffectCallback : public SceneUtil::NodeCallback<VisibleEffectCallback>
        {
        public:
            void operator()(osg::Node* node, osg::NodeVisitor* nv)
            {
                const unsigned frame = nv->getTraversalNumber();
                if (nv->getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
                {
                    // Emitters switch off the culling of all they are attached to, so test it here. The visitor is
                    // already in the space of the children, so their bounds count and not the node's own.
                    osgUtil::CullVisitor* cv = static_cast<osgUtil::CullVisitor*>(nv);
                    osg::BoundingSphere bound;
                    const osg::Group* group = node->asGroup();
                    for (unsigned i = 0; i < group->getNumChildren(); ++i)
                        bound.expandBy(group->getChild(i)->getBound());
                    if (!bound.valid() || !cv->getCurrentCullingSet().isCulled(bound))
                        mLastVisible = frame;
                }
                else if (!mFirst && mLastVisible + 3 <= frame)
                    return;
                else
                    mFirst = false;
                traverse(node, nv);
            }

        private:
            unsigned mLastVisible = 0;
            bool mFirst = true;
        };
    }

    EffectManager::EffectManager(osg::ref_ptr<osg::Group> parent, Resource::ResourceSystem* resourceSystem)
        : mParentNode(std::move(parent))
        , mResourceSystem(resourceSystem)
    {
    }

    EffectManager::~EffectManager()
    {
        clear();
    }

    void EffectManager::addEffect(VFS::Path::NormalizedView model, std::string_view textureOverride,
        const osg::Vec3f& worldPosition, float scale, bool isMagicVFX, bool useAmbientLight, std::string_view effectId,
        bool loop)
    {
        osg::ref_ptr<osg::Node> node = mResourceSystem->getSceneManager()->getInstance(model);

        node->setNodeMask(Mask_Effect);

        Effect effect;
        effect.mAnimTime = std::make_shared<EffectAnimationTime>();
        effect.mLoop = loop;
        effect.mEffectId = effectId;

        SceneUtil::FindMaxControllerLengthVisitor findMaxLengthVisitor;
        node->accept(findMaxLengthVisitor);
        effect.mMaxControllerLength = findMaxLengthVisitor.getMaxLength();

        osg::ref_ptr<osg::PositionAttitudeTransform> trans = new osg::PositionAttitudeTransform;
        trans->setPosition(worldPosition);
        trans->setScale(osg::Vec3f(scale, scale, scale));
        trans->addChild(node);

        effect.mTransform = trans;

        osg::ref_ptr<VisibleEffectCallback> visibleCallback = new VisibleEffectCallback;
        trans->setUpdateCallback(visibleCallback);
        trans->setCullCallback(visibleCallback);

        SceneUtil::AssignControllerSourcesVisitor assignVisitor(effect.mAnimTime);
        node->accept(assignVisitor);

        if (isMagicVFX)
            overrideFirstRootTexture(VFS::Path::toNormalized(textureOverride), mResourceSystem, *node);
        else
            overrideTexture(VFS::Path::toNormalized(textureOverride), mResourceSystem, *node);

        mParentNode->addChild(trans);

        if (useAmbientLight)
        {
            // Morrowind has a white ambient light attached to the root VFX node of the scenegraph
            SceneUtil::configureSunAmbientOverride(osg::Vec4f(1, 1, 1, 1), node->getOrCreateStateSet());
        }

        mResourceSystem->getSceneManager()->setUpNormalsRTForStateSet(node->getOrCreateStateSet(), false);

        if (replaceSpellModel(*trans, *node, model.value(), effect.mMaxControllerLength, loop, scale))
        {
            // Its light falls into view though it may be out of it.
            trans->setUpdateCallback(nullptr);
            trans->setCullCallback(nullptr);
        }

        mEffects.push_back(std::move(effect));
    }

    void EffectManager::removeEffect(std::string_view effectId)
    {
        mEffects.erase(std::remove_if(mEffects.begin(), mEffects.end(),
                           [effectId, this](Effect& effect) {
                               if (effectId == effect.mEffectId)
                               {
                                   mParentNode->removeChild(effect.mTransform);
                                   return true;
                               }

                               return false;
                           }),
            mEffects.end());
    }

    void EffectManager::update(float dt)
    {
        mEffects.erase(std::remove_if(mEffects.begin(), mEffects.end(),
                           [dt, this](Effect& effect) {
                               bool remove = false;
                               effect.mAnimTime->addTime(dt);
                               if (effect.mAnimTime->getTime() >= effect.mMaxControllerLength)
                               {
                                   if (effect.mLoop)
                                   {
                                       float remainder = effect.mAnimTime->getTime() - effect.mMaxControllerLength;
                                       effect.mAnimTime->resetTime(remainder);
                                   }
                                   else
                                   {
                                       mParentNode->removeChild(effect.mTransform);
                                       remove = true;
                                   }
                               }

                               return remove;
                           }),
            mEffects.end());
    }

    void EffectManager::clear()
    {
        for (const auto& effect : mEffects)
        {
            mParentNode->removeChild(effect.mTransform);
        }
        mEffects.clear();
    }

}
