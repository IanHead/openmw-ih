#ifndef GAME_RENDER_OBJECTS_H
#define GAME_RENDER_OBJECTS_H

#include <map>
#include <memory>
#include <string>

#include <osg/ref_ptr>

#include "../mwworld/ptr.hpp"
#include "occlusionculling.hpp"

namespace osg
{
    class Group;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWWorld
{
    class CellStore;
}

namespace SceneUtil
{
    class OcclusionCuller;
    class UnrefQueue;
}

namespace MWRender
{

    class Animation;

    class Objects
    {
        using PtrAnimationMap = std::map<const MWWorld::LiveCellRefBase*, std::unique_ptr<Animation>>;

        typedef std::map<const MWWorld::CellStore*, osg::ref_ptr<osg::Group>> CellMap;
        CellMap mCellSceneNodes;
        // People and creatures of each cell. Apart from its objects: whoever moves
        // has the bounds of all beside them worked out again, thousands in a city.
        CellMap mCellActorNodes;
        PtrAnimationMap mObjects;
        osg::ref_ptr<osg::Group> mRootNode;
        Resource::ResourceSystem* mResourceSystem;
        SceneUtil::UnrefQueue& mUnrefQueue;

        osg::ref_ptr<CellOcclusionCallback> makeCellOcclusionCallback() const;
        osg::Group* cellRoot(const MWWorld::CellStore* cell, bool actor);
        void insertBegin(const MWWorld::Ptr& ptr, bool actor = false);
        void leaveCell(osg::Node& object);

    public:
        static constexpr const char* sCellRootName = "Cell Root";

        Objects(Resource::ResourceSystem* resourceSystem, const osg::ref_ptr<osg::Group>& rootNode,
            SceneUtil::UnrefQueue& unrefQueue);
        ~Objects();

        /// @param allowLight If false, no lights will be created, and particles systems will be removed.
        void insertModel(const MWWorld::Ptr& ptr, const std::string& model, bool allowLight = true);

        void insertNPC(const MWWorld::Ptr& ptr);
        void insertCreature(const MWWorld::Ptr& ptr, const std::string& model, bool weaponsShields);

        Animation* getAnimation(const MWWorld::Ptr& ptr);
        const Animation* getAnimation(const MWWorld::ConstPtr& ptr) const;

        bool removeObject(const MWWorld::Ptr& ptr);
        ///< \return found?

        void removeCell(const MWWorld::CellStore* store);

        /// Updates containing cell for object rendering data
        void updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& cur);

        void setOcclusionCuller(SceneUtil::OcclusionCuller* culler, float occluderMinRadius, float occluderMaxRadius,
            float occluderShrinkFactor, int occluderMeshResolution, int occluderMaxMeshResolution,
            float occluderMaxDistance, bool enableStaticOccluders, OcclusionStorage* storage = nullptr);

    private:
        SceneUtil::OcclusionCuller* mOcclusionCuller = nullptr;
        float mOccluderMinRadius = 300.0f;
        float mOccluderMaxRadius = 5000.0f;
        float mOccluderShrinkFactor = 0.5f;
        int mOccluderMeshResolution = 8;
        int mOccluderMaxMeshResolution = 24;
        float mOccluderMaxDistance = 6144.0f;
        bool mEnableStaticOccluders = true;
        OcclusionStorage* mOcclusionStorage = nullptr;

        void operator=(const Objects&);
        Objects(const Objects&);
    };
}
#endif
