#include "partlist.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <typeinfo>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/PositionAttitudeTransform>
#include <osgUtil/CullVisitor>

#include <components/nifosg/matrixtransform.hpp>

#include "positionattitudetransform.hpp"
#include "riggeometry.hpp"

namespace SceneUtil
{
    namespace
    {
        std::atomic<bool> sEnabled{ false };

        osg::BoundingSphere placed(const osg::BoundingSphere& bound, const osg::Matrixd& place)
        {
            if (!bound.valid())
                return {};
            double scale = 0;
            for (int row = 0; row < 3; ++row)
                scale = std::max(scale, osg::Vec3d(place(row, 0), place(row, 1), place(row, 2)).length2());
            return { osg::Vec3d(bound.center()) * place, static_cast<float>(bound.radius() * std::sqrt(scale)) };
        }
    }

    void PartList::setEnabled(bool enabled)
    {
        sEnabled.store(enabled, std::memory_order_relaxed);
    }

    bool PartList::enabled()
    {
        return sEnabled.load(std::memory_order_relaxed);
    }

    void PartList::addPart(Part part, osg::Node& node, unsigned joint)
    {
        part.mNode = &node;
        part.mJoint = joint;
        part.mFirstState = static_cast<unsigned>(mStates.size());
        part.mStates = static_cast<unsigned>(mStateStack.size());
        mStates.insert(mStates.end(), mStateStack.begin(), mStateStack.end());
        part.mFirstNode = static_cast<unsigned>(mNodes.size());
        part.mNodes = static_cast<unsigned>(mPath.size());
        mNodes.insert(mNodes.end(), mPath.begin(), mPath.end());
        part.mFirstMask = static_cast<unsigned>(mMasks.size());
        part.mMasks = static_cast<unsigned>(mMaskStack.size());
        mMasks.insert(mMasks.end(), mMaskStack.begin(), mMaskStack.end());
        mParts.push_back(part);
    }

    void PartList::add(osg::Node& node, unsigned joint)
    {
        const osg::Node::NodeMask mask = node.getNodeMask();
        if (mask == 0)
            return;
        const auto& type = typeid(node);
        const bool transform = type == typeid(NifOsg::MatrixTransform) || type == typeid(osg::MatrixTransform)
            || type == typeid(PositionAttitudeTransform) || type == typeid(osg::PositionAttitudeTransform);
        const bool group = transform || type == typeid(osg::Group);
        const bool simple = !node.getCullCallback();
        if (group)
        {
            auto& parent = static_cast<osg::Group&>(node);
            if (parent.getNumChildren() == 0)
                return;
            if (!simple
                || (transform
                    && static_cast<osg::Transform&>(node).getReferenceFrame() != osg::Transform::RELATIVE_RF))
            {
                addPart({}, node, joint);
                return;
            }
            if (transform)
            {
                Joint own;
                own.mPlace = mJoints[joint].mPlace;
                static_cast<osg::Transform&>(node).computeLocalToWorldMatrix(own.mPlace, nullptr);
                joint = static_cast<unsigned>(mJoints.size());
                mJoints.push_back(std::move(own));
            }
            auto* const state = node.getStateSet();
            if (state)
                mStateStack.push_back(state);
            if (mask != ~0u)
                mMaskStack.push_back(mask);
            mPath.push_back(&node);
            for (unsigned i = 0; i < parent.getNumChildren(); ++i)
                add(*parent.getChild(i), joint);
            mPath.pop_back();
            if (mask != ~0u)
                mMaskStack.pop_back();
            if (state)
                mStateStack.pop_back();
            return;
        }

        Part part;
        if (type == typeid(osg::Geometry) && simple)
            part.mDrawable = static_cast<osg::Geometry*>(&node);
        else if (type == typeid(RigGeometry) && simple && static_cast<RigGeometry&>(node).isPlain())
            part.mRig = static_cast<RigGeometry*>(&node);
        if (!part.mDrawable && !part.mRig)
        {
            addPart(part, node, joint);
            return;
        }
        auto* const state = node.getStateSet();
        if (state)
            mStateStack.push_back(state);
        if (mask != ~0u)
            mMaskStack.push_back(mask);
        addPart(part, node, joint);
        if (mask != ~0u)
            mMaskStack.pop_back();
        if (state)
            mStateStack.pop_back();
    }

    void PartList::gather(osg::Group& root, unsigned traversal)
    {
        mJoints.clear();
        mParts.clear();
        mStates.clear();
        mNodes.clear();
        mMasks.clear();
        mJoints.emplace_back();
        for (unsigned i = 0; i < root.getNumChildren(); ++i)
            add(*root.getChild(i), 0);
        mTraversal = traversal;
        mGathered = true;
    }

    osg::RefMatrix* PartList::modelView(Joint& joint, const osg::RefMatrix& root)
    {
        if (joint.mView != mView)
        {
            // A new one each time: the renderer still reads those of the frame before.
            joint.mModelView = new osg::RefMatrix(joint.mPlace * root);
            joint.mView = mView;
        }
        return joint.mModelView.get();
    }

    void PartList::cull(osg::Group& root, osgUtil::CullVisitor& visitor)
    {
        if (!mGathered || mTraversal != visitor.getTraversalNumber())
            gather(root, visitor.getTraversalNumber());
        ++mView;
        const osg::ref_ptr<osg::RefMatrix> whole = visitor.getModelViewMatrix();
        const auto seen = visitor.getTraversalMask();
        const auto anyway = visitor.getNodeMaskOverride();
        for (Part& part : mParts)
        {
            if (std::any_of(mMasks.begin() + part.mFirstMask, mMasks.begin() + part.mFirstMask + part.mMasks,
                    [&](const auto mask) { return (seen & (anyway | mask)) == 0; }))
                continue;
            if (!part.mBounded)
            {
                if ((part.mDrawable || part.mRig) && part.mNode->isCullingActive())
                    part.mBound = placed(part.mNode->getBound(), mJoints[part.mJoint].mPlace);
                part.mBounded = true;
            }
            if (part.mBound.valid() && visitor.getCurrentCullingSet().isCulled(part.mBound))
                continue;
            auto* const matrix = modelView(mJoints[part.mJoint], *whole);
            for (unsigned i = 0; i < part.mStates; ++i)
                visitor.pushStateSet(mStates[part.mFirstState + i]);
            const auto emit = [&](osg::Drawable& drawable) {
                const osg::Vec3d center = part.mBound.valid() ? osg::Vec3d(part.mBound.center()) * *whole : matrix->getTrans();
                visitor.addDrawableAndDepth(&drawable, matrix, static_cast<float>(-center.z()));
            };
            if (part.mDrawable)
                emit(*part.mDrawable);
            else
            {
                for (unsigned i = 0; i < part.mNodes; ++i)
                    visitor.pushOntoNodePath(mNodes[part.mFirstNode + i]);
                if (part.mRig)
                {
                    visitor.pushOntoNodePath(part.mRig);
                    osg::Geometry* const geometry = part.mRig->pose(visitor);
                    visitor.popFromNodePath();
                    if (geometry)
                    {
                        auto* const state = geometry->getStateSet();
                        if (state)
                            visitor.pushStateSet(state);
                        emit(*geometry);
                        if (state)
                            visitor.popStateSet();
                    }
                }
                else
                {
                    visitor.pushModelViewMatrix(matrix, osg::Transform::RELATIVE_RF);
                    part.mNode->accept(visitor);
                    visitor.popModelViewMatrix();
                }
                for (unsigned i = 0; i < part.mNodes; ++i)
                    visitor.popFromNodePath();
            }
            for (unsigned i = 0; i < part.mStates; ++i)
                visitor.popStateSet();
        }
    }
}
