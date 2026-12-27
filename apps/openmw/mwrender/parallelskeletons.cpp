#include "parallelskeletons.hpp"

#include <typeinfo>

#include <osgUtil/UpdateVisitor>

#include <components/debug/frametrace.hpp>
#include <components/nifosg/controller.hpp>
#include <components/sceneutil/skeleton.hpp>

#include "animblendcontroller.hpp"
#include "objects.hpp"
#include "rotatecontroller.hpp"

namespace MWRender
{
    namespace
    {
        void copyState(const osg::NodeVisitor& from, osg::NodeVisitor& to)
        {
            to.setFrameStamp(const_cast<osg::FrameStamp*>(from.getFrameStamp()));
            to.setTraversalNumber(from.getTraversalNumber());
            to.setTraversalMask(from.getTraversalMask());
            to.setNodeMaskOverride(from.getNodeMaskOverride());
        }

        void update(const ParallelSkeletonsCallback::Item& item, osg::NodeVisitor& visitor)
        {
            visitor.getNodePath() = item.mPath;
            item.mNode->accept(visitor);
            visitor.getNodePath().clear();
        }

        /// Sets the skeletons in the cells aside and updates everything else.
        class CollectVisitor : public osgUtil::UpdateVisitor
        {
        public:
            CollectVisitor(std::vector<ParallelSkeletonsCallback::Task>& tasks, std::size_t& count)
                : mTasks(tasks)
                , mCount(count)
            {
            }

            using osgUtil::UpdateVisitor::apply;

            void apply(osg::Group& node) override
            {
                if (mInCell && typeid(node) == typeid(SceneUtil::Skeleton))
                {
                    // Marks all above it as well, so that the threads have nothing to write there.
                    node.dirtyBound();
                    if (mCount == mTasks.size())
                        mTasks.emplace_back();
                    ParallelSkeletonsCallback::Task& task = mTasks[mCount++];
                    task.mSkeleton.mPath.assign(getNodePath().begin(), getNodePath().end() - 1);
                    task.mSkeleton.mNode = &node;
                    return;
                }
                if (!mInCell && node.getName() == Objects::sCellRootName)
                {
                    mInCell = true;
                    osgUtil::UpdateVisitor::apply(node);
                    mInCell = false;
                    return;
                }
                osgUtil::UpdateVisitor::apply(node);
            }

        private:
            std::vector<ParallelSkeletonsCallback::Task>& mTasks;
            std::size_t& mCount;
            bool mInCell = false;
        };

        /// Updates the bones and skins of one skeleton and sets the rest aside.
        class SkeletonVisitor : public osgUtil::UpdateVisitor
        {
        public:
            explicit SkeletonVisitor(std::vector<ParallelSkeletonsCallback::Item>& rest)
                : mRest(rest)
            {
            }

            void apply(osg::Node& node) override { applyNode(node); }
            void apply(osg::Drawable& node) override { applyNode(node); }
            void apply(osg::Geode& node) override { applyNode(node); }
            void apply(osg::Billboard& node) override { applyNode(node); }
            void apply(osg::LightSource& node) override { applyNode(node); }
            void apply(osg::Group& node) override { applyNode(node); }
            void apply(osg::Transform& node) override { applyNode(node); }
            void apply(osg::Projection& node) override { applyNode(node); }
            void apply(osg::Switch& node) override { applyNode(node); }
            void apply(osg::LOD& node) override { applyNode(node); }
            void apply(osg::OccluderNode& node) override { applyNode(node); }

        private:
            static bool isConfined(const osg::Callback& callback)
            {
                const std::type_info& type = typeid(callback);
                return type == typeid(NifAnimBlendController) || type == typeid(NifOsg::KeyframeController)
                    || type == typeid(RotateController) || type == typeid(ResetAccumRootCallback);
            }

            static bool isConfined(const osg::Node& node)
            {
                if (node.getStateSet() != nullptr && node.getStateSet()->requiresUpdateTraversal())
                    return false;
                for (const osg::Callback* callback = node.getUpdateCallback(); callback != nullptr;
                     callback = callback->getNestedCallback())
                    if (!isConfined(*callback))
                        return false;
                return true;
            }

            template <class Node>
            void applyNode(Node& node)
            {
                if (isConfined(node))
                    osgUtil::UpdateVisitor::apply(node);
                else
                    mRest.push_back({ osg::NodePath(getNodePath().begin(), getNodePath().end() - 1), &node });
            }

            std::vector<ParallelSkeletonsCallback::Item>& mRest;
        };
    }

    void ResetAccumRootCallback::operator()(osg::MatrixTransform* transform, osg::NodeVisitor* nv)
    {
        osg::Matrix mat = transform->getMatrix();
        osg::Vec3f position = mat.getTrans();
        position = osg::componentMultiply(mResetAxes, position);
        mat.setTrans(position);
        transform->setMatrix(mat);

        traverse(transform, nv);
    }

    void ResetAccumRootCallback::setAccumulate(const osg::Vec3f& accumulate)
    {
        // anything that accumulates (1.f) should be reset in the callback to (0.f)
        mResetAxes.x() = accumulate.x() != 0.f ? 0.f : 1.f;
        mResetAxes.y() = accumulate.y() != 0.f ? 0.f : 1.f;
        mResetAxes.z() = accumulate.z() != 0.f ? 0.f : 1.f;
    }

    ParallelSkeletonsCallback::ParallelSkeletonsCallback(std::size_t workers)
        : mWork(workers)
    {
    }

    void ParallelSkeletonsCallback::operator()(osg::Group* node, osg::NodeVisitor* nv)
    {
        std::size_t count = 0;
        {
            Debug::Trace::Scope trace("Update: scene");
            CollectVisitor collect(mTasks, count);
            copyState(*nv, collect);
            collect.getNodePath() = nv->getNodePath();
            traverse(node, &collect);
        }

        struct Context
        {
            std::vector<Task>& mTasks;
            const osg::NodeVisitor& mVisitor;
        } context{ mTasks, *nv };
        {
            Debug::Trace::Scope trace("Update: skeletons");
            mWork.run(
                count,
                [](void* data, std::size_t index) {
                    const Context& context = *static_cast<const Context*>(data);
                    Task& task = context.mTasks[index];
                    SkeletonVisitor visitor(task.mRest);
                    copyState(context.mVisitor, visitor);
                    update(task.mSkeleton, visitor);
                },
                &context);
        }
        {
            Debug::Trace::Scope trace("Update: attached to skeletons");
            osgUtil::UpdateVisitor visitor;
            copyState(*nv, visitor);
            for (std::size_t i = 0; i < count; ++i)
            {
                for (const Item& item : mTasks[i].mRest)
                    update(item, visitor);
                mTasks[i].mRest.clear();
            }
        }
        {
            Debug::Trace::Scope trace("Update: parts of skeletons");
            mWork.run(
                count,
                [](void* data, std::size_t index) {
                    const Context& context = *static_cast<const Context*>(data);
                    static_cast<SceneUtil::Skeleton&>(*context.mTasks[index].mSkeleton.mNode)
                        .prepareParts(context.mVisitor.getTraversalNumber());
                },
                &context);
            for (std::size_t i = 0; i < count; ++i)
            {
                mTasks[i].mSkeleton.mNode = nullptr;
            }
        }
    }
}
