#ifndef OPENMW_MWRENDER_RESTINGCASTERS_H
#define OPENMW_MWRENDER_RESTINGCASTERS_H

#include <atomic>
#include <unordered_map>
#include <vector>

#include <osg/BoundingSphere>
#include <osg/Drawable>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Matrixd>
#include <osg/StateSet>
#include <osg/observer_ptr>
#include <osg/ref_ptr>

#include <components/sceneutil/nodecallback.hpp>

namespace osg
{
    class Switch;
}

namespace osgUtil
{
    class CullVisitor;
}

namespace MWRender
{
    /// Things at rest that cast sun shadows, gathered once. The renderer keeps
    /// them on the GPU, which picks those that each shadow map needs. In a cull
    /// result one block stands for all of its members. Never changes once made.
    class RestingBlock final : public osg::Drawable
    {
    public:
        struct Member
        {
            osg::ref_ptr<const osg::Geometry> mGeometry;
            /// To the space of the block.
            osg::Matrixd mPlace;
            osg::BoundingSphere mBound;
            /// Only of those that need more than their shape: the state sets
            /// between the block and the geometry, outermost first.
            std::vector<osg::ref_ptr<const osg::StateSet>> mStates;
        };

        RestingBlock() = default;
        RestingBlock(const RestingBlock& other, const osg::CopyOp& op = {})
            : osg::Drawable(other, op)
            , mMembers(other.mMembers)
            , mOthers(other.mOthers)
            , mWorld(other.mWorld)
        {
        }
        META_Object(MWRender, RestingBlock)

        /// Solid ones.
        const std::vector<Member>& members() const { return mMembers; }
        /// From the space of the block to the world.
        const osg::Matrixd& world() const { return mWorld; }
        /// For the renderer: seen before.
        mutable bool mKnown = false;

        void drawImplementation(osg::RenderInfo&) const override {}

    private:
        friend class RestingObjectsCallback;
        friend class RestingChunkCallback;
        friend class RestingFlattener;

        void submit(const osg::Vec3d& middle, osgUtil::CullVisitor& visitor);

        std::vector<Member> mMembers;
        /// Those whose texture decides what casts: drawn one by one.
        std::vector<Member> mOthers;
        osg::Matrixd mWorld;
    };

    class RestingCasters
    {
    public:
        /// Set by a renderer that knows what to do with a RestingBlock.
        static void setEnabled(bool enabled) { sEnabled.store(enabled, std::memory_order_relaxed); }
        static bool enabled() { return sEnabled.load(std::memory_order_relaxed); }

        /// An object of a cell moves, is animated or gets something attached.
        static void disturb(const osg::Node& object, bool forGood);

    private:
        static inline std::atomic<bool> sEnabled{ false };
    };

    /// Outermost cull callback of the group of a cell's objects. For sun
    /// shadows, blocks take the place of the objects that have come to rest.
    class RestingObjectsCallback
        : public SceneUtil::NodeCallback<RestingObjectsCallback, osg::Group*, osgUtil::CullVisitor*>
    {
    public:
        void operator()(osg::Group* group, osgUtil::CullVisitor* visitor);

        void added(osg::Node& object);
        void removed(const osg::Node& object);
        void disturbed(const osg::Node& object, bool forGood);

    private:
        struct Gate
        {
            osg::observer_ptr<const osg::Switch> mSwitch;
            std::vector<bool> mValues;
        };
        struct Block
        {
            osg::ref_ptr<RestingBlock> mBlock;
            std::vector<osg::Node*> mObjects;
            std::vector<Gate> mGates;
            osg::BoundingSphere mBound;
            osg::Vec3d mMiddle;
            /// Lost an object: made again before it is next used.
            bool mStale = false;
        };
        struct Object
        {
            /// The frame it was last placed or changed in; walked for a while after.
            unsigned mSince = 0;
            int mBlock = -1;
            bool mNever = false;
        };

        void update(osg::Group& group, const osg::Matrixd& world);
        void build(Block& block, const osg::Matrixd& world);
        unsigned mMask = ~0u;
        friend class RestingFlattener;

        std::unordered_map<const osg::Node*, Object> mObjects;
        std::vector<Block> mBlocks;
        std::vector<osg::Node*> mWalked;
        unsigned mFrame = 0;
        unsigned mTraversal = 0;
        bool mSeen = false;
    };

    /// Outermost cull callback of a chunk of paged objects, which never changes.
    class RestingChunkCallback
        : public SceneUtil::NodeCallback<RestingChunkCallback, osg::Group*, osgUtil::CullVisitor*>
    {
    public:
        void operator()(osg::Group* group, osgUtil::CullVisitor* visitor);

    private:
        osg::ref_ptr<RestingBlock> mBlock;
        bool mRefused = false;
    };
}

#endif
