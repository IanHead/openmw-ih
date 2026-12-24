#include "objects.hpp"

#include <components/sceneutil/shadowcasterculling.hpp>

#include <osg/Group>

#include <components/esm3/loaddoor.hpp>
#include <components/esm4/loaddoor.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/unrefqueue.hpp>
#include <components/sceneutil/userdata.hpp>

#include "../mwworld/class.hpp"
#include "../mwworld/ptr.hpp"

#include "animation.hpp"
#include "creatureanimation.hpp"
#include "esm4npcanimation.hpp"
#include "npcanimation.hpp"
#include "occlusionculling.hpp"
#include "restingcasters.hpp"
#include "vismask.hpp"
#include <algorithm>
#include <components/debug/debuglog.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/occlusioncallback.hpp>

namespace MWRender
{

    Objects::Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
        SceneUtil::UnrefQueue& unrefQueue)
        : mRootNode(rootNode)
        , mResourceSystem(resourceSystem)
        , mUnrefQueue(unrefQueue)
    {
    }

    Objects::~Objects()
    {
        mObjects.clear();

        for (CellMap* cells : { &mCellSceneNodes, &mCellActorNodes })
        {
            for (auto& [cell, node] : *cells)
                node->getParent(0)->removeChild(node);
            cells->clear();
        }
    }

    osg::ref_ptr<CellOcclusionCallback> Objects::makeCellOcclusionCallback() const
    {
        return new CellOcclusionCallback(mOcclusionCuller, mOccluderMinRadius, mOccluderMaxRadius, mOccluderMaxDistance,
            mEnableStaticOccluders, mOcclusionStorage);
    }

    osg::Group* Objects::cellRoot(const MWWorld::CellStore* cell, bool actor)
    {
        osg::ref_ptr<osg::Group>& node = (actor ? mCellActorNodes : mCellSceneNodes)[cell];
        if (!node)
        {
            node = new osg::Group;
            node->setName(sCellRootName);
            // Before the others: it does their work for what lies at rest.
            if (!actor && mOcclusionCuller && mOcclusionCuller->gpuMode())
                node->addCullCallback(new RestingObjectsCallback);
            if (mOcclusionCuller)
                node->addCullCallback(makeCellOcclusionCallback());
            else
                node->addCullCallback(new SceneUtil::ShadowCasterCellCallback);
            mRootNode->addChild(node);
        }
        return node;
    }

    void Objects::insertBegin(const MWWorld::Ptr& ptr, bool actor)
    {
        assert(mObjects.find(ptr.mRef) == mObjects.end());

        osg::Group* cellnode = cellRoot(ptr.getCell(), actor);

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> insert(new SceneUtil::PositionAttitudeTransform);
        cellnode->addChild(insert);
        if (auto* resting = dynamic_cast<RestingObjectsCallback*>(cellnode->getCullCallback()))
            resting->added(*insert);

        SceneUtil::addUserData(*insert, ptr);

        // The CPU rasteriser's coarse building occluders hide doors that sit
        // flush in their walls. The GPU depth test compares against the real
        // surface depth (farthest per tile, plus margin), so a door in a
        // visible wall stays visible there and hidden doors can be culled.
        if ((ptr.getType() == ESM::REC_DOOR || ptr.getType() == ESM::REC_DOOR4)
            && !(mOcclusionCuller && mOcclusionCuller->gpuMode()))
            SceneUtil::setSkipOcclusion(*insert, true);

        const float* f = ptr.getRefData().getPosition().pos;

        insert->setPosition(osg::Vec3(f[0], f[1], f[2]));

        const float scale = ptr.getCellRef().getScale();
        osg::Vec3f scaleVec(scale, scale, scale);
        ptr.getClass().adjustScale(ptr, scaleVec, true);
        insert->setScale(scaleVec);

        ptr.getRefData().setBaseNode(std::move(insert));
    }

    void Objects::insertModel(const MWWorld::Ptr& ptr, const std::string& mesh, bool allowLight)
    {
        insertBegin(ptr);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Object);
        bool animated = ptr.getClass().useAnim();
        std::string animationMesh = mesh;
        if (animated && !mesh.empty())
        {
            animationMesh = Misc::ResourceHelpers::correctActorModelPath(
                VFS::Path::toNormalized(mesh), mResourceSystem->getVFS());
            if (animationMesh == mesh && Misc::StringUtils::ciEndsWith(animationMesh, ".nif"))
                animated = false;
        }

        mObjects.emplace(
            ptr.mRef, std::make_unique<ObjectAnimation>(ptr, animationMesh, mResourceSystem, animated, allowLight));

        // Templates are immutable and retained by the job. Never send a live,
        // animated scene instance to the background mesh builder.
        const float radius = ptr.getRefData().getBaseNode()->getBound().radius();
        bool skip = false;
        ptr.getRefData().getBaseNode()->getUserValue("skipOcclusion", skip);
        const bool isStatic = ptr.getType() == ESM::REC_STAT || ptr.getType() == ESM::REC_STAT4;
        if (mOcclusionCuller && isStatic && !animated && !skip)
        {
            // A visible room/building root can contain many hidden drawables.
            // Reject those independently rather than submitting the whole model.
            SceneUtil::InstallOcclusionDrawables install(mOcclusionCuller);
            ptr.getRefData().getBaseNode()->accept(install);
        }
        if (mOcclusionStorage && mEnableStaticOccluders && isStatic && !animated && !skip && !mesh.empty()
            && radius >= mOccluderMinRadius && radius <= mOccluderMaxRadius)
        {
            try
            {
                const auto model = ptr.getClass().getCorrectedModel(ptr);
                const int resolution = std::clamp(
                    static_cast<int>(mOccluderMeshResolution * (radius / std::max(mOccluderMinRadius, 1.f))),
                    mOccluderMeshResolution, mOccluderMaxMeshResolution);
                mOcclusionStorage->prepare(std::string(model.value()),
                    mResourceSystem->getSceneManager()->getTemplate(model, false), resolution, mOccluderShrinkFactor);
                osg::ref_ptr<StaticOccluderData> data = new StaticOccluderData;
                data->mModel = model.value();
                data->mResolution = resolution;
                data->mShrink = OcclusionStorage::makeShrinkKey(mOccluderShrinkFactor);
                data->mVisual = mObjects.at(ptr.mRef)->getObjectRoot();
                auto* base = ptr.getRefData().getBaseNode();
                base->getOrCreateUserDataContainer()->addUserObject(data);
                if (auto* callback = dynamic_cast<CellOcclusionCallback*>(base->getParent(0)->getCullCallback()))
                    callback->registerOccluder(base, data);
            }
            catch (const std::exception& error)
            {
                Log(Debug::Warning) << "Could not queue occluder: " << error.what();
            }
        }
    }

    void Objects::insertCreature(const MWWorld::Ptr& ptr, const std::string& mesh, bool weaponsShields)
    {
        insertBegin(ptr, true);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Actor);

        bool animated = true;
        std::string animationMesh
            = Misc::ResourceHelpers::correctActorModelPath(VFS::Path::toNormalized(mesh), mResourceSystem->getVFS());
        if (animationMesh == mesh && Misc::StringUtils::ciEndsWith(animationMesh, ".nif"))
            animated = false;

        // CreatureAnimation
        std::unique_ptr<ActorAnimation> anim;

        if (weaponsShields)
            anim = std::make_unique<CreatureWeaponAnimation>(ptr, animationMesh, mResourceSystem, animated);
        else
            anim = std::make_unique<CreatureAnimation>(ptr, animationMesh, mResourceSystem, animated);

        ActorAnimation* listener = anim.get();
        if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
            ptr.getClass().getContainerStore(ptr).setContListener(listener);
    }

    void Objects::insertNPC(const MWWorld::Ptr& ptr)
    {
        insertBegin(ptr, true);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_Actor);

        if (ptr.getType() == ESM::REC_NPC_4)
        {
            mObjects.emplace(ptr.mRef,
                std::make_unique<ESM4NpcAnimation>(
                    ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem));
        }
        else
        {
            auto anim = std::make_unique<NpcAnimation>(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem);

            NpcAnimation* listener = anim.get();
            if (mObjects.emplace(ptr.mRef, std::move(anim)).second)
            {
                ptr.getClass().getInventoryStore(ptr).setInvListener(listener);
                ptr.getClass().getInventoryStore(ptr).setContListener(listener);
            }
        }
    }

    bool Objects::removeObject(const MWWorld::Ptr& ptr)
    {
        if (!ptr.getRefData().getBaseNode())
            return true;

        const auto iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
        {
            iter->second->removeFromScene();
            mUnrefQueue.push(std::move(iter->second));
            mObjects.erase(iter);

            if (ptr.getClass().isActor())
            {
                if (ptr.getClass().hasInventoryStore(ptr))
                    ptr.getClass().getInventoryStore(ptr).setInvListener(nullptr);

                ptr.getClass().getContainerStore(ptr).setContListener(nullptr);
            }

            leaveCell(*ptr.getRefData().getBaseNode());

            ptr.getRefData().setBaseNode(nullptr);
            return true;
        }
        return false;
    }

    void Objects::leaveCell(osg::Node& object)
    {
        osg::Group* cell = object.getParent(0);
        if (auto* resting = dynamic_cast<RestingObjectsCallback*>(cell->getCullCallback()))
            resting->removed(object);
        cell->removeChild(&object);
    }

    void Objects::removeCell(const MWWorld::CellStore* store)
    {
        for (PtrAnimationMap::iterator iter = mObjects.begin(); iter != mObjects.end();)
        {
            MWWorld::Ptr ptr = iter->second->getPtr();
            if (ptr.getCell() == store)
            {
                if (ptr.getClass().isActor() && ptr.getRefData().getCustomData())
                {
                    if (ptr.getClass().hasInventoryStore(ptr))
                        ptr.getClass().getInventoryStore(ptr).setInvListener(nullptr);
                    ptr.getClass().getContainerStore(ptr).setContListener(nullptr);
                }

                iter->second->removeFromScene();
                mUnrefQueue.push(std::move(iter->second));
                iter = mObjects.erase(iter);
            }
            else
                ++iter;
        }

        for (CellMap* cells : { &mCellSceneNodes, &mCellActorNodes })
            if (const auto cell = cells->find(store); cell != cells->end())
            {
                cell->second->getParent(0)->removeChild(cell->second);
                cells->erase(cell);
            }
    }

    void Objects::updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur)
    {
        osg::ref_ptr<osg::Node> objectNode = cur.getRefData().getBaseNode();
        if (!objectNode)
            return;

        osg::Group* cellnode = cellRoot(cur.getCell(), cur.getClass().isActor());

        if (MWWorld::Ptr* ptr = SceneUtil::findUserData<MWWorld::Ptr>(*objectNode))
            *ptr = cur;

        if (objectNode->getNumParents())
            leaveCell(*objectNode);
        cellnode->addChild(objectNode);
        if (auto* resting = dynamic_cast<RestingObjectsCallback*>(cellnode->getCullCallback()))
            resting->added(*objectNode);

        if (auto* data = dynamic_cast<StaticOccluderData*>(objectNode->getUserDataContainer()
                    ? objectNode->getUserDataContainer()->getUserObject("OpenMW Static Occluder")
                    : nullptr))
            if (auto* callback = dynamic_cast<CellOcclusionCallback*>(cellnode->getCullCallback()))
                callback->registerOccluder(objectNode, data);

        PtrAnimationMap::iterator iter = mObjects.find(old.mRef);
        if (iter != mObjects.end())
            iter->second->updatePtr(cur);
    }

    Animation* Objects::getAnimation(const MWWorld::Ptr& ptr)
    {
        PtrAnimationMap::const_iterator iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
            return iter->second.get();

        return nullptr;
    }

    const Animation* Objects::getAnimation(const MWWorld::ConstPtr& ptr) const
    {
        PtrAnimationMap::const_iterator iter = mObjects.find(ptr.mRef);
        if (iter != mObjects.end())
            return iter->second.get();

        return nullptr;
    }

    void Objects::setOcclusionCuller(SceneUtil::OcclusionCuller* culler, float occluderMinRadius,
        float occluderMaxRadius, float occluderShrinkFactor, int occluderMeshResolution, int occluderMaxMeshResolution,
        float occluderMaxDistance, bool enableStaticOccluders, OcclusionStorage* storage)
    {
        mOcclusionCuller = culler;
        mOccluderMinRadius = occluderMinRadius;
        mOccluderMaxRadius = occluderMaxRadius;
        mOccluderShrinkFactor = occluderShrinkFactor;
        mOccluderMeshResolution = occluderMeshResolution;
        mOccluderMaxMeshResolution = occluderMaxMeshResolution;
        mOccluderMaxDistance = occluderMaxDistance;
        mEnableStaticOccluders = enableStaticOccluders;
        mOcclusionStorage = storage;
        for (const CellMap* cells : { &mCellSceneNodes, &mCellActorNodes })
            for (const auto& [cell, node] : *cells)
                if (auto* callback = dynamic_cast<CellOcclusionCallback*>(node->getCullCallback()))
                    callback->setStorage(storage);
    }

}
