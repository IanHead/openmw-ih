#include "restingcasters.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <typeinfo>

#include <osg/Geode>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/PositionAttitudeTransform>
#include <osg/Switch>
#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>
#include <osgUtil/CullVisitor>

#include "vismask.hpp"

#include <components/nifosg/matrixtransform.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/occlusioncallback.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/shadowcasterculling.hpp>
#include <components/sceneutil/shadowsbin.hpp>
#include <components/settings/values.hpp>

namespace MWRender
{
    namespace
    {
        // Objects a block is made of, and how long they are walked beforehand.
        constexpr std::size_t BlockObjects = 64;
        constexpr unsigned SettleFrames = 90;

        float scaleOf(const osg::Matrixd& matrix)
        {
            float scale = 0;
            for (int row = 0; row < 3; ++row)
                scale = std::max(scale,
                    static_cast<float>(
                        osg::Vec3d(matrix(row, 0), matrix(row, 1), matrix(row, 2)).length()));
            return scale;
        }
    }

    void RestingBlock::submit(const osg::Vec3d& middle, osgUtil::CullVisitor& visitor)
    {
        osg::ref_ptr<osg::RefMatrix> modelView = new osg::RefMatrix(
            osg::Matrixd::translate(middle) * *visitor.getModelViewMatrix());
        if (!mMembers.empty())
            visitor.addDrawableAndDepth(this, modelView.get(), 0.f);
        if (mOthers.empty())
            return;
        visitor.pushModelViewMatrix(modelView.get(), osg::Transform::RELATIVE_RF);
        for (const auto& member : mOthers)
        {
            if (visitor.isCulled(member.mBound))
                continue;
            for (const auto& state : member.mStates)
                visitor.pushStateSet(state.get());
            visitor.addDrawableAndDepth(const_cast<osg::Geometry*>(member.mGeometry.get()),
                new osg::RefMatrix(member.mPlace * *modelView), 0.f);
            for (std::size_t i = 0; i < member.mStates.size(); ++i)
                visitor.popStateSet();
        }
        visitor.popModelViewMatrix();
    }

    // Collects the geometry under a node, if all that can cast a shadow there
    // is rigid and only changes through switches.
    class RestingFlattener
    {
    public:
        using Gates = std::vector<RestingObjectsCallback::Gate>;

        /// Without a block: only whether it can be done.
        RestingFlattener(RestingBlock* block, Gates* gates, unsigned mask)
            : mBlock(block)
            , mGates(gates)
            , mMask(mask)
        {
        }

        bool add(const osg::Node& node, const osg::Matrixd& parent)
        {
            if ((node.getNodeMask() & mMask) == 0)
                return true;
            const auto& type = typeid(node);
            // These cast no shadow, whatever they do.
            if (type == typeid(SceneUtil::LightSource) || dynamic_cast<const osgParticle::ParticleSystem*>(&node)
                || dynamic_cast<const osgParticle::ParticleProcessor*>(&node)
                || dynamic_cast<const osgParticle::ParticleSystemUpdater*>(&node))
                return true;
            const bool gate = type == typeid(osg::Switch);
            if ((node.getUpdateCallback() && !gate) || node.getEventCallback() || !harmlessCull(node))
                return false;
            const auto* state = node.getStateSet();
            if (state && (state->getUpdateCallback() || state->getDataVariance() == osg::Object::DYNAMIC))
                return false;
            if (state)
                mStates.emplace_back(state);
            const bool added = inside(node, type, parent);
            if (state)
                mStates.pop_back();
            return added;
        }

    private:
        static bool harmlessCull(const osg::Node& node)
        {
            for (const osg::Callback* callback = node.getCullCallback(); callback;
                 callback = callback->getNestedCallback())
                if (!dynamic_cast<const SceneUtil::LightListCallback*>(callback)
                    && !dynamic_cast<const SceneUtil::OcclusionDrawableCallback*>(callback))
                    return false;
            return true;
        }

        bool children(const osg::Group& group, const osg::Matrixd& matrix)
        {
            for (unsigned int i = 0; i < group.getNumChildren(); ++i)
                if (!add(*group.getChild(i), matrix))
                    return false;
            return true;
        }

        bool inside(const osg::Node& node, const std::type_info& type, const osg::Matrixd& parent)
        {
            if (type == typeid(osg::Geometry))
            {
                const auto& geometry = static_cast<const osg::Geometry&>(node);
                if (geometry.getDataVariance() == osg::Object::DYNAMIC)
                    return false;
                const auto& bound = geometry.getBound();
                if (!mBlock || !geometry.getVertexArray() || !bound.valid())
                    return true;
                const auto kind = SceneUtil::ShadowsBin::classify(mStates, !Settings::shadows().mUseFrontFaceCulling);
                if (kind == SceneUtil::ShadowsBin::Caster::None)
                    return true;
                const osg::BoundingSphere placed(
                    osg::Vec3d(bound.center()) * parent, bound.radius() * scaleOf(parent));
                if (kind == SceneUtil::ShadowsBin::Caster::Solid)
                    mBlock->mMembers.push_back({ &geometry, parent, placed, {} });
                else
                    mBlock->mOthers.push_back({ &geometry, parent, placed, mStates });
                return true;
            }
            if (type == typeid(osg::MatrixTransform) || type == typeid(NifOsg::MatrixTransform)
                || type == typeid(osg::PositionAttitudeTransform)
                || type == typeid(SceneUtil::PositionAttitudeTransform))
            {
                const auto& transform = static_cast<const osg::Transform&>(node);
                if (transform.getReferenceFrame() != osg::Transform::RELATIVE_RF)
                    return false;
                osg::Matrixd matrix = parent;
                transform.computeLocalToWorldMatrix(matrix, nullptr);
                return children(transform, matrix);
            }
            if (type == typeid(osg::Switch))
            {
                const auto& choice = static_cast<const osg::Switch&>(node);
                if (mGates)
                {
                    RestingObjectsCallback::Gate gate;
                    gate.mSwitch = &choice;
                    for (unsigned int i = 0; i < choice.getNumChildren(); ++i)
                        gate.mValues.push_back(choice.getValue(i));
                    mGates->push_back(std::move(gate));
                }
                for (unsigned int i = 0; i < choice.getNumChildren(); ++i)
                    if (choice.getValue(i) && !add(*choice.getChild(i), parent))
                        return false;
                return true;
            }
            if (type == typeid(osg::LOD))
            {
                // The finest level, from any distance.
                const auto& levels = static_cast<const osg::LOD&>(node);
                float nearest = std::numeric_limits<float>::max();
                for (unsigned int i = 0; i < levels.getNumRanges(); ++i)
                    nearest = std::min(nearest, levels.getMinRange(i));
                for (unsigned int i = 0; i < std::min(levels.getNumChildren(), levels.getNumRanges()); ++i)
                    if (levels.getMinRange(i) == nearest && !add(*levels.getChild(i), parent))
                        return false;
                return levels.getRangeMode() == osg::LOD::DISTANCE_FROM_EYE_POINT;
            }
            if (type == typeid(osg::Group) || type == typeid(osg::Geode))
                return children(static_cast<const osg::Group&>(node), parent);
            return false;
        }

        RestingBlock* mBlock;
        Gates* mGates;
        unsigned mMask;
        std::vector<osg::ref_ptr<const osg::StateSet>> mStates;
    };

    void RestingCasters::disturb(const osg::Node& object, bool forGood)
    {
        for (unsigned int i = 0; i < object.getNumParents(); ++i)
            if (auto* resting = dynamic_cast<RestingObjectsCallback*>(
                    const_cast<osg::Group*>(object.getParent(i))->getCullCallback()))
                resting->disturbed(object, forGood);
    }

    void RestingObjectsCallback::added(osg::Node& object)
    {
        if (mObjects.try_emplace(&object, Object{ mFrame, -1, false }).second)
            mWalked.push_back(&object);
    }

    void RestingObjectsCallback::removed(const osg::Node& object)
    {
        const auto found = mObjects.find(&object);
        if (found == mObjects.end())
            return;
        if (found->second.mBlock >= 0)
        {
            auto& block = mBlocks[found->second.mBlock];
            std::erase(block.mObjects, &object);
            block.mStale = true;
        }
        else
            std::erase(mWalked, &object);
        mObjects.erase(found);
    }

    void RestingObjectsCallback::disturbed(const osg::Node& object, bool forGood)
    {
        const auto found = mObjects.find(&object);
        if (found == mObjects.end())
            return;
        found->second.mSince = mFrame;
        found->second.mNever |= forGood;
        if (found->second.mBlock < 0)
            return;
        auto& block = mBlocks[found->second.mBlock];
        std::erase(block.mObjects, &object);
        block.mStale = true;
        found->second.mBlock = -1;
        mWalked.push_back(const_cast<osg::Node*>(&object));
    }

    void RestingObjectsCallback::build(Block& block, const osg::Matrixd& world)
    {
        block.mStale = false;
        block.mBlock = nullptr;
        block.mGates.clear();
        block.mBound.init();
        osg::ref_ptr<RestingBlock> made = new RestingBlock;
        std::erase_if(block.mObjects, [&](osg::Node* object) {
            const auto members = made->mMembers.size(), others = made->mOthers.size();
            if (RestingFlattener(made.get(), &block.mGates, mMask).add(*object, osg::Matrixd()))
                return false;
            // What a switch shows now is not at rest.
            made->mMembers.erase(made->mMembers.begin() + members, made->mMembers.end());
            made->mOthers.erase(made->mOthers.begin() + others, made->mOthers.end());
            auto& entry = mObjects.at(object);
            entry.mBlock = -1;
            entry.mNever = true;
            mWalked.push_back(object);
            return true;
        });
        if (made->mMembers.empty() && made->mOthers.empty())
            return;
        // Relative to its middle: single precision serves the GPU well there.
        osg::BoundingBox box;
        for (const auto* members : { &made->mMembers, &made->mOthers })
            for (const auto& member : *members)
                box.expandBy(member.mBound);
        const osg::Vec3d middle(box.center());
        for (auto* members : { &made->mMembers, &made->mOthers })
            for (auto& member : *members)
            {
                member.mPlace.postMultTranslate(-middle);
                member.mBound.center() = osg::Vec3d(member.mBound.center()) - middle;
            }
        made->mWorld = osg::Matrixd::translate(middle) * world;
        block.mBound = osg::BoundingSphere(box);
        block.mMiddle = middle;
        block.mBlock = std::move(made);
    }

    void RestingObjectsCallback::update(osg::Group& group, const osg::Matrixd& world)
    {
        if (!mSeen)
        {
            mSeen = true;
            for (unsigned int i = 0; i < group.getNumChildren(); ++i)
                added(*group.getChild(i));
        }
        ++mFrame;
        bool one = false;
        for (auto& block : mBlocks)
        {
            if (!block.mStale && !one)
                for (const auto& gate : block.mGates)
                {
                    osg::ref_ptr<const osg::Switch> choice;
                    if (!gate.mSwitch.lock(choice) || choice->getNumChildren() != gate.mValues.size())
                        block.mStale = true;
                    else
                        for (unsigned int i = 0; i < gate.mValues.size(); ++i)
                            block.mStale |= choice->getValue(i) != gate.mValues[i];
                    if (block.mStale)
                    {
                        // Many change at once at dusk: one block a frame then.
                        one = true;
                        break;
                    }
                }
            if (block.mStale)
                build(block, world);
        }
        if (one || mFrame % 8 != 0 || mWalked.empty())
            return;
        // One new block at a time, of objects that have been left alone.
        std::vector<osg::Node*> ready;
        for (auto* object : mWalked)
        {
            auto& entry = mObjects.at(object);
            if (entry.mNever || mFrame - entry.mSince < SettleFrames)
                continue;
            if (!RestingFlattener(nullptr, nullptr, mMask).add(*object, osg::Matrixd()))
            {
                entry.mNever = true;
                continue;
            }
            ready.push_back(object);
            if (ready.size() == BlockObjects)
                break;
        }
        if (ready.empty())
            return;
        auto free = std::find_if(mBlocks.begin(), mBlocks.end(),
            [&](const Block& block) { return block.mObjects.size() + ready.size() <= BlockObjects; });
        if (free == mBlocks.end())
            free = mBlocks.emplace(mBlocks.end());
        for (auto* object : ready)
        {
            mObjects.at(object).mBlock = static_cast<int>(free - mBlocks.begin());
            free->mObjects.push_back(object);
        }
        std::erase_if(mWalked, [&](const osg::Node* object) { return mObjects.at(object).mBlock >= 0; });
        build(*free, world);
    }

    void RestingObjectsCallback::operator()(osg::Group* group, osgUtil::CullVisitor* visitor)
    {
        const auto* context = SceneUtil::ShadowCasterCulling::active(*visitor);
        if (!context || !RestingCasters::enabled() || !(visitor->getTraversalMask() & Mask_Object))
        {
            traverse(group, visitor);
            return;
        }
        const osg::Matrixd world = *visitor->getModelViewMatrix() * context->mViewInverse;
        // Once a frame; the shadow maps of a frame share its blocks.
        if (!mSeen || mTraversal != visitor->getTraversalNumber())
        {
            mTraversal = visitor->getTraversalNumber();
            mMask = visitor->getTraversalMask();
            // The root of a cell is where the world is: no rounding of the view.
            update(*group, osg::Matrixd());
        }
        for (auto& block : mBlocks)
            if (block.mBlock && !visitor->isCulled(block.mBound))
                block.mBlock->submit(block.mMiddle, *visitor);
        for (auto* object : mWalked)
            SceneUtil::ShadowCasterCulling::traverseChild(*object, *visitor, *context, world);
    }

    void RestingChunkCallback::operator()(osg::Group* group, osgUtil::CullVisitor* visitor)
    {
        const auto* context = mRefused ? nullptr : SceneUtil::ShadowCasterCulling::active(*visitor);
        if (!context || !RestingCasters::enabled())
        {
            traverse(group, visitor);
            return;
        }
        if (!mBlock)
        {
            osg::ref_ptr<RestingBlock> made = new RestingBlock;
            RestingFlattener flattener(made.get(), nullptr, visitor->getTraversalMask());
            for (unsigned int i = 0; i < group->getNumChildren() && !mRefused; ++i)
                mRefused = !flattener.add(*group->getChild(i), osg::Matrixd());
            if (mRefused)
            {
                traverse(group, visitor);
                return;
            }
            made->mWorld = *visitor->getModelViewMatrix() * context->mViewInverse;
            mBlock = std::move(made);
        }
        mBlock->submit(osg::Vec3d(), *visitor);
    }
}
