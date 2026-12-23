#ifndef OPENMW_MWRENDER_PARALLELSKELETONS_H
#define OPENMW_MWRENDER_PARALLELSKELETONS_H

#include <vector>

#include <osg/MatrixTransform>
#include <osg/NodeVisitor>
#include <osg/Vec3f>
#include <osg/ref_ptr>

#include <components/sceneutil/nodecallback.hpp>
#include <components/sceneutil/parallelwork.hpp>

namespace MWRender
{
    /// Resets the root bone's movement along the accumulated axes, which moves the actor instead.
    class ResetAccumRootCallback : public SceneUtil::NodeCallback<ResetAccumRootCallback, osg::MatrixTransform*>
    {
    public:
        void operator()(osg::MatrixTransform* transform, osg::NodeVisitor* nv);

        void setAccumulate(const osg::Vec3f& accumulate);

    private:
        osg::Vec3f mResetAxes;
    };

    /// Update callback for the parent of the cells' nodes: moves the skeletons of the actors in them on several
    /// threads. The calling thread takes part, so without a core to spare it does the work it always did.
    ///
    /// Only what is known to touch nothing but its own actor runs there. Everything else attached to one (lights,
    /// particles, materials, effects) follows on the calling thread, once all bones are in place.
    class ParallelSkeletonsCallback : public SceneUtil::NodeCallback<ParallelSkeletonsCallback, osg::Group*>
    {
    public:
        explicit ParallelSkeletonsCallback(std::size_t workers);

        void operator()(osg::Group* node, osg::NodeVisitor* nv);

        struct Item
        {
            osg::NodePath mPath; // without mNode
            osg::ref_ptr<osg::Node> mNode;
        };

        struct Task
        {
            Item mSkeleton;
            std::vector<Item> mRest;
        };

    private:
        SceneUtil::ParallelWork mWork;
        std::vector<Task> mTasks;
    };
}

#endif
