#include "riggeometry.hpp"

#include <osg/MatrixTransform>

#include <osgUtil/CullVisitor>

#include <components/debug/debuglog.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/shader/removedalphafunc.hpp>

#include "cloth.hpp"
#include "skeleton.hpp"
#include "skirt.hpp"
#include "swing.hpp"
#include "util.hpp"

#include <algorithm>
#include <atomic>

namespace SceneUtil
{
    namespace
    {
        std::atomic<bool> sGpuSkinning{ false };
        std::atomic<unsigned> sCullSkins{ 0 }, sDemandSkins{ 0 };
        std::atomic<std::uint64_t> sNextRigId{ 1 };

        std::shared_ptr<RigGeometry::GpuLink> makeLink()
        {
            auto link = std::make_shared<RigGeometry::GpuLink>();
            link->mId = sNextRigId.fetch_add(1, std::memory_order_relaxed);
            return link;
        }

        RigGeometry::AffineRows affineRows(const osg::Matrixf& matrix)
        {
            // OSG multiplies row vectors (p * M): output j is column j of M.
            RigGeometry::AffineRows rows;
            for (int j = 0; j < 3; ++j)
                for (int k = 0; k < 4; ++k)
                    rows[j * 4 + k] = matrix(k, j);
            return rows;
        }
    }

    void RigGeometry::setGpuSkinningEnabled(bool enabled)
    {
        sGpuSkinning.store(enabled, std::memory_order_relaxed);
    }

    bool RigGeometry::getGpuSkinningEnabled()
    {
        return sGpuSkinning.load(std::memory_order_relaxed);
    }

    std::pair<unsigned, unsigned> RigGeometry::takeSkinCounts()
    {
        return { sCullSkins.exchange(0, std::memory_order_relaxed),
            sDemandSkins.exchange(0, std::memory_order_relaxed) };
    }

    RigGeometry::~RigGeometry()
    {
        // Render leaves can briefly outlive the rig; they must not reach it.
        for (auto& geometry : mGeometry)
            if (geometry)
                static_cast<RenderGeometry&>(*geometry).mRig = nullptr;
    }

    RigGeometry::RenderGeometry::RenderGeometry(const osg::Geometry& from, RigGeometry* rig)
        : osg::Geometry(from, osg::CopyOp::SHALLOW_COPY)
        , mRig(rig)
        , mLink(rig->mLink)
        , mSource(&from)
        , mData(rig->mData)
    {
    }

    std::shared_ptr<const void> RigGeometry::RenderGeometry::getInfluenceKey() const
    {
        return mData;
    }

    std::size_t RigGeometry::RenderGeometry::getNumBones() const
    {
        if (!mData)
            return 0;
        return mData->mBones.size() + (mData->mSwing ? mData->mSwing->all() : 0);
    }

    RigGeometry::RigGeometry()
        : mLink(makeLink())
    {
        setNumChildrenRequiringUpdateTraversal(1);
        // update done in accept(NodeVisitor&)
    }

    RigGeometry::RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop)
        : Drawable(copy, copyop)
        , mData(copy.mData)
        , mLink(makeLink())
    {
        setSourceGeometry(copy.mSourceGeometry);
        setNumChildrenRequiringUpdateTraversal(1);
    }

    void RigGeometry::setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeometry)
    {
        for (unsigned int i = 0; i < 2; ++i)
        {
            if (mGeometry[i])
                static_cast<RenderGeometry&>(*mGeometry[i]).mRig = nullptr;
            mGeometry[i] = nullptr;
        }

        mSourceGeometry = sourceGeometry;
        mPoseInitialized = false;
        mCpuPoseStale = false;
        ++mPoseRevision;
        mLastCullFrame.reset();
        mPoseSources = {};

        for (unsigned int i = 0; i < 2; ++i)
        {
            const osg::Geometry& from = *sourceGeometry;

            // DO NOT COPY AND PASTE THIS CODE. Cloning osg::Geometry without also cloning its contained Arrays is
            // generally unsafe. In this specific case the operation is safe under the following two assumptions:
            // - When Arrays are removed or replaced in the cloned geometry, the original Arrays in their place must
            // outlive the cloned geometry regardless. (ensured by mSourceGeometry)
            // - Arrays that we add or replace in the cloned geometry must be explicitely forbidden from reusing
            // BufferObjects of the original geometry. (ensured by vbo below)
            mGeometry[i] = new RenderGeometry(from, this);
            mGeometry[i]->getOrCreateUserDataContainer()->addUserObject(mSourceGeometry.get());

            osg::Geometry& to = *mGeometry[i];
            to.setSupportsDisplayList(false);
            to.setUseVertexBufferObjects(true);
            to.setCullingActive(false); // make sure to disable culling since that's handled by this class
            to.setComputeBoundingBoxCallback(new CopyBoundingBoxCallback());
            to.setComputeBoundingSphereCallback(new CopyBoundingSphereCallback());

            // vertices and normals are modified every frame, so we need to deep copy them.
            // assign a dedicated VBO to make sure that modifications don't interfere with source geometry's VBO.
            osg::ref_ptr<osg::VertexBufferObject> vbo(new osg::VertexBufferObject);
            vbo->setUsage(GL_DYNAMIC_DRAW_ARB);

            osg::ref_ptr<osg::Array> vertexArray
                = static_cast<osg::Array*>(from.getVertexArray()->clone(osg::CopyOp::DEEP_COPY_ALL));
            if (vertexArray)
            {
                vertexArray->setVertexBufferObject(vbo);
                to.setVertexArray(vertexArray);
            }

            if (const osg::Array* normals = from.getNormalArray())
            {
                osg::ref_ptr<osg::Array> normalArray
                    = static_cast<osg::Array*>(normals->clone(osg::CopyOp::DEEP_COPY_ALL));
                if (normalArray)
                {
                    normalArray->setVertexBufferObject(vbo);
                    to.setNormalArray(normalArray, osg::Array::BIND_PER_VERTEX);
                }
            }

            if (const osg::Vec4Array* tangents = dynamic_cast<const osg::Vec4Array*>(from.getTexCoordArray(7)))
            {
                mSourceTangents = tangents;
                osg::ref_ptr<osg::Array> tangentArray
                    = static_cast<osg::Array*>(tangents->clone(osg::CopyOp::DEEP_COPY_ALL));
                tangentArray->setVertexBufferObject(vbo);
                to.setTexCoordArray(7, tangentArray, osg::Array::BIND_PER_VERTEX);
            }
            else
                mSourceTangents = nullptr;
        }
    }

    osg::ref_ptr<osg::Geometry> RigGeometry::getSourceGeometry() const
    {
        return mSourceGeometry;
    }

    bool RigGeometry::initFromParentSkeleton(osg::NodeVisitor* nv)
    {
        const osg::NodePath& path = nv->getNodePath();
        for (osg::NodePath::const_reverse_iterator it = path.rbegin() + 1; it != path.rend(); ++it)
        {
            osg::Node* node = *it;
            if (node->asTransform())
                continue;
            if (Skeleton* skel = dynamic_cast<Skeleton*>(node))
            {
                mSkeleton = skel;
                break;
            }
        }

        if (!mSkeleton)
        {
            Log(Debug::Error) << "Error: A RigGeometry did not find its parent skeleton";
            return false;
        }

        if (!mData)
        {
            Log(Debug::Error) << "Error: No influence data set on RigGeometry";
            return false;
        }

        mSkirt = mData->mSwing && !mData->mSwing->mPieces.empty() ? mSkeleton->getSkirt() : nullptr;
        mSkirtRevision = 0;
        mSkirtShare = 0;

        mNodes.clear();
        for (const BoneInfo& info : mData->mBones)
        {
            mNodes.push_back(mSkeleton->getBone(info.mName));
            if (!mNodes.back())
                Log(Debug::Error) << "Error: RigGeometry did not find bone " << info.mName;
        }

        return true;
    }

    void RigGeometry::cull(osg::NodeVisitor* nv)
    {
        if (mData && mData->mHair)
        {
            cullHair(nv);
            return;
        }

        if (mSkeleton && mData && !mData->mHanging.empty() && !mNoCloth && ClothBody::enabled() && cullCloth(nv))
            return;

        if (osg::Geometry* const geometry = pose(*nv))
        {
            nv->pushOntoNodePath(geometry);
            nv->apply(*geometry);
            nv->popFromNodePath();
        }
    }

    bool RigGeometry::isPlain() const
    {
        return !mData || (!mData->mHair && (mData->mHanging.empty() || mNoCloth));
    }

    osg::Geometry* RigGeometry::pose(osg::NodeVisitor& visitor)
    {
        osg::NodeVisitor* const nv = &visitor;
        if (!mSkeleton)
        {
            Log(Debug::Error)
                << "Error: RigGeometry rendering with no skeleton, should have been initialized by UpdateVisitor";
            // try to recover anyway, though rendering is likely to be incorrect.
            if (!initFromParentSkeleton(nv))
                return nullptr;
        }

        unsigned int traversalNumber = nv->getTraversalNumber();
        if (mPoseInitialized && (mLastCullFrame == traversalNumber || !mSkeleton->getActive()))
        {
            osg::Geometry& geom = *getGeometry(mLastFrameNumber);
            publish(static_cast<RenderGeometry&>(geom), false);
            return &geom;
        }
        // Other threads (Lua ray casts and bounds) may refresh stale vertex
        // arrays through skinOnCpu meanwhile.
        const std::lock_guard<std::mutex> lock(mPoseMutex);
        mLastCullFrame = traversalNumber;
        mSkeleton->updateBoneMatrices(traversalNumber);

        // skinning
        const osg::Vec3Array* positionSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        const osg::Vec3Array* normalSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getNormalArray());
        const osg::Vec4Array* tangentSrc = mSourceTangents;

        // Compare the actual skinning inputs, not animation time. Unchanged
        // body parts retain their arrays and GPU buffers without quantization
        // or reducing animation frequency. Scratch matrices persist per rig.
        bool changed = !mPoseInitialized || mBoneMatrices.size() != mNodes.size();
        mBoneMatrices.resize(mNodes.size());
        for (const std::size_t i : mData->mUsedBones)
        {
            if (!mNodes[i])
                continue;
            const osg::Matrixf matrix = mData->mBones[i].mInvBindMatrix * mNodes[i]->mMatrixInSkeletonSpace;
            changed |= matrix != mBoneMatrices[i];
            mBoneMatrices[i] = matrix;
        }
        changed |= swing(nv);
        const osg::Matrixf transform = skinTransform();
        changed |= transform != mPoseTransform;
        mPoseTransform = transform;
        const std::array<const osg::Array*, 3> sources{ positionSrc, normalSrc, tangentSrc };
        for (std::size_t i = 0; i < sources.size(); ++i)
        {
            const auto revision = sources[i] ? sources[i]->getModifiedCount() : 0;
            changed |= sources[i] != mPoseSources[i] || revision != mPoseSourceRevisions[i];
            mPoseSources[i] = sources[i];
            mPoseSourceRevisions[i] = revision;
        }
        if (changed)
            ++mPoseRevision;
        // The renderer skins the source mesh from the pose itself: leave the
        // vertex arrays alone; skinOnCpu() refreshes them on demand.
        const bool gpu = getGpuSkinned() && getGpuSkinningEnabled();
        const bool skinVertices = !gpu && (changed || mCpuPoseStale);
        if (!changed && !skinVertices)
        {
            osg::Geometry& previous = *getGeometry(mLastFrameNumber);
            publish(static_cast<RenderGeometry&>(previous), false);
            return &previous;
        }
        // Alternate on pose changes, not traversal parity: after skipped
        // updates the previous pose may still be in use by the draw thread.
        // (The pose a renderer reads lives in the buffer too.)
        if (mPoseInitialized)
            ++mLastFrameNumber;
        mPoseInitialized = true;
        osg::Geometry& geom = *getGeometry(mLastFrameNumber);
        publish(static_cast<RenderGeometry&>(geom), true);
        if (skinVertices)
        {
            sCullSkins.fetch_add(1, std::memory_order_relaxed);
            skin(geom);
        }
        else
            mCpuPoseStale = true;

        return &geom;
    }

    void RigGeometry::skinOnCpu()
    {
        // Serialised with the cull, which owns the pose: callers include the
        // Lua worker while the simulation thread culls.
        const std::lock_guard<std::mutex> lock(mPoseMutex);
        if (!mCpuPoseStale || !mSourceGeometry || !mData)
            return;
        // Only reached with a native renderer, which draws the GPU-skinned
        // mesh rather than these arrays: update the current buffer in place.
        sDemandSkins.fetch_add(1, std::memory_order_relaxed);
        skin(*getGeometry(mLastFrameNumber));
    }

    void RigGeometry::skin(osg::Geometry& geom)
    {
        mCpuPoseStale = false;
        const osg::Vec3Array* positionSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        const osg::Vec3Array* normalSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getNormalArray());
        const osg::Vec4Array* tangentSrc = mSourceTangents;
        const osg::Matrixf& transform = mPoseTransform;
        osg::Vec3Array* positionDst = static_cast<osg::Vec3Array*>(geom.getVertexArray());
        osg::Vec3Array* normalDst = static_cast<osg::Vec3Array*>(geom.getNormalArray());
        osg::Vec4Array* tangentDst = static_cast<osg::Vec4Array*>(geom.getTexCoordArray(7));

        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            osg::Matrixf resultMat(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);

            for (const auto& [index, weight] : influences)
            {
                if (mNodes[index] == nullptr)
                    continue;
                const float* boneMatPtr = mBoneMatrices[index].ptr();
                float* resultMatPtr = resultMat.ptr();
                for (int i = 0; i < 16; ++i, ++resultMatPtr, ++boneMatPtr)
                    if (i % 4 != 3)
                        *resultMatPtr += *boneMatPtr * weight;
            }

            resultMat *= transform;

            for (unsigned short vertex : vertices)
            {
                (*positionDst)[vertex] = resultMat.preMult((*positionSrc)[vertex]);
                if (normalDst)
                    (*normalDst)[vertex] = osg::Matrixf::transform3x3((*normalSrc)[vertex], resultMat);

                if (tangentDst)
                {
                    const osg::Vec4f& srcTangent = (*tangentSrc)[vertex];
                    osg::Vec3f transformedTangent = osg::Matrixf::transform3x3(
                        osg::Vec3f(srcTangent.x(), srcTangent.y(), srcTangent.z()), resultMat);
                    (*tangentDst)[vertex] = osg::Vec4f(transformedTangent, srcTangent.w());
                }
            }
        }

        positionDst->dirty();
        if (normalDst)
            normalDst->dirty();
        if (tangentDst)
            tangentDst->dirty();

        geom.osg::Drawable::dirtyGLObjects();
    }

    bool RigGeometry::RenderGeometry::getInfluences(std::size_t vertexCount, std::vector<std::uint32_t>& offsets,
        std::vector<std::pair<std::uint32_t, float>>& influences) const
    {
        offsets.assign(vertexCount + 1, 0);
        influences.clear();
        if (!mData)
            return false;
        // Count per vertex, prefix-sum into offsets, then scatter.
        for (const auto& [weights, vertices] : mData->mInfluences)
            for (const unsigned short vertex : vertices)
            {
                if (vertex >= vertexCount)
                    return false;
                offsets[vertex + 1] += static_cast<std::uint32_t>(weights.size());
            }
        if (mData->mSwing)
            for (const auto& influence : mData->mSwing->mInfluences)
            {
                if (influence.mVertex >= vertexCount || influence.mWeight >= mData->mSwing->all())
                    return false;
                ++offsets[influence.mVertex + 1];
            }
        for (std::size_t i = 0; i < vertexCount; ++i)
            offsets[i + 1] += offsets[i];
        influences.resize(offsets.back());
        std::vector<std::uint32_t> cursor(offsets.begin(), offsets.end() - 1);
        for (const auto& [weights, vertices] : mData->mInfluences)
            for (const unsigned short vertex : vertices)
                for (const auto& [bone, weight] : weights)
                {
                    if (bone >= mData->mBones.size())
                        return false;
                    influences[cursor[vertex]++] = { static_cast<std::uint32_t>(bone), weight };
                }
        if (mData->mSwing)
            for (const auto& influence : mData->mSwing->mInfluences)
                influences[cursor[influence.mVertex]++]
                    = { static_cast<std::uint32_t>(mData->mBones.size()) + influence.mWeight, influence.mShare };
        return true;
    }

    void RigGeometry::publish(RenderGeometry& geometry, bool poseChanged)
    {
        // Written only when different: an unchanged buffer may be in use by
        // a render thread still preparing the previous frame.
        if (geometry.mData != mData)
            geometry.mData = mData;
        const osg::BoundingSphere& bound = getBound();
        if (geometry.mCullBound.center() != bound.center() || geometry.mCullBound.radius() != bound.radius())
            geometry.mCullBound = bound;
        if (!poseChanged && geometry.mPoseValid)
            return;
        geometry.mPoseValid = false;
        if (!mData || mBoneMatrices.size() != mNodes.size() || (mNodes.size() != mData->mBones.size() && !mData->mHair))
            return;
        geometry.mPoseBones.assign(geometry.getNumBones(), AffineRows{});
        if (mData->mHair)
            geometry.mPoseBones[0] = affineRows(osg::Matrixf());
        if (mSwing)
            for (std::size_t i = 0; i < mSwing->shifts().size(); ++i)
                for (int j = 0; j < 3; ++j)
                    geometry.mPoseBones[mData->mBones.size() + i][j * 4 + 3] = mSwing->shifts()[i][j];
        // The CPU path skips missing bones; zero rows contribute nothing.
        for (const std::size_t i : mData->mUsedBones)
            if (mNodes[i])
                geometry.mPoseBones[i] = affineRows(mBoneMatrices[i]);
        const auto write = [&](std::size_t index, const osg::Matrixf& matrix, float share) {
            AffineRows& rows = geometry.mPoseBones[index];
            rows = affineRows(matrix);
            for (float& value : rows)
                value *= share;
        };
        if (mSwing)
            for (std::size_t i = 0; i < mSwing->sleeves().size(); ++i)
            {
                const Swing::SleevePose& pose = mSwing->sleeves()[i];
                if (pose.mShare <= 0.f)
                    continue;
                const SwingWeights::Sleeve& sleeve = mData->mSwing->mSleeves[i];
                const std::size_t index = mData->mBones.size() + mData->mSwing->firstSleeve()
                    + i * SwingWeights::Sleeve::sInfluences;
                write(index, mBoneMatrices[sleeve.mForearm], -pose.mShare);
                if (sleeve.mHand >= 0 && mNodes[sleeve.mHand])
                    write(index + 1, mBoneMatrices[sleeve.mHand], -pose.mShare);
                write(index + 2, pose.mPieces[0], pose.mShare);
                write(index + 3, pose.mPieces[1], pose.mShare);
            }
        if (mSkirtShare > 0.f)
        {
            std::size_t index = mData->mBones.size() + mData->mSwing->mWeights.size();
            for (const std::uint32_t leg : mData->mSwing->mLegs)
                write(index++, mBoneMatrices[leg], -mSkirtShare);
            for (const osg::Matrixf& piece : mSkirtPieces)
                write(index++, piece, mSkirtShare);
        }
        geometry.mPoseTransform = affineRows(mPoseTransform);
        geometry.mPoseRevision = mPoseRevision;
        geometry.mPoseValid = true;
    }

    void RigGeometry::updateBounds(osg::NodeVisitor* nv)
    {
        if (mData && mData->mHair)
            return;

        if (!mSkeleton)
        {
            if (!initFromParentSkeleton(nv))
                return;
        }

        if (!mSkeleton->getActive() && !mBoundsFirstFrame)
            return;
        mBoundsFirstFrame = false;

        mSkeleton->updateBoneMatrices(nv->getTraversalNumber());

        updateSkinToSkelMatrix(nv->getNodePath());

        if (mCloth && ClothBody::enabled())
        {
            setBounds(mCloth->reach());
            return;
        }

        osg::BoundingBox box;
        const osg::Matrixf transform = skinTransform();

        size_t index = 0;
        for (const BoneInfo& info : mData->mBones)
        {
            const Bone* bone = mNodes[index++];
            if (bone == nullptr)
                continue;

            osg::BoundingSpheref bs = info.mBoundSphere;
            transformBoundingSphere(bone->mMatrixInSkeletonSpace * transform, bs);
            box.expandBy(bs);
        }
        setBounds(box);
    }

    bool RigGeometry::swing(osg::NodeVisitor* nv)
    {
        if (!mData->mSwing)
            return false;
        const osg::Matrixd worldFromLocal = osg::computeLocalToWorld(nv->getNodePath());
        const float strength = Swing::strength(worldFromLocal.getTrans());
        const bool skirt = swingSkirt(worldFromLocal, strength);
        if (strength <= 0.f)
            return (mSwing && mSwing->rest()) || skirt;
        if (!mSwing)
            mSwing = std::make_unique<Swing>(mData->mSwing);
        std::vector<const osg::Matrixf*> bones(mNodes.size());
        for (std::size_t i = 0; i < mNodes.size(); ++i)
            bones[i] = mNodes[i] ? &mNodes[i]->mMatrixInSkeletonSpace : nullptr;
        return mSwing->advance(bones, osg::Matrixd(skinTransform()) * worldFromLocal, strength) || skirt;
    }

    bool RigGeometry::swingSkirt(const osg::Matrixd& worldFromLocal, float strength)
    {
        if (!mSkirt)
            return false;
        const float before = mSkirtShare;
        if (strength <= 0.f)
        {
            mSkirtShare = 0;
            mSkirtRevision = 0;
            return before != 0.f;
        }
        const Skirt::Pose& pose = mSkirt->advance(
            Swing::time(), osg::Matrixd(skinTransform()) * worldFromLocal, Swing::wind(), strength);
        if (pose.mRevision == mSkirtRevision)
            return false;
        mSkirtRevision = pose.mRevision;
        mSkirtShare = pose.mShare;
        const std::vector<osg::Matrixf>& fromModel = mData->mSwing->mPieces;
        mSkirtPieces.resize(fromModel.size());
        for (std::size_t i = 0; i < fromModel.size(); ++i)
            mSkirtPieces[i] = fromModel[i] * pose.mPieces[i];
        return mSkirtShare != 0.f || before != 0.f;
    }

    void RigGeometry::cullHair(osg::NodeVisitor* nv)
    {
        const auto emit = [&](osg::Geometry& geometry) {
            nv->pushOntoNodePath(&geometry);
            nv->apply(geometry);
            nv->popFromNodePath();
        };
        const unsigned int traversalNumber = nv->getTraversalNumber();
        if (mLastCullFrame != traversalNumber)
        {
            mLastCullFrame = traversalNumber;
            const bool moved = swing(nv);
            if (!mSwing || Swing::strength(osg::computeLocalToWorld(nv->getNodePath()).getTrans()) <= 0.f)
                mPoseInitialized = false;
            else if (moved || !mPoseInitialized)
            {
                // As in cull(): the pose before may still be in use.
                ++mLastFrameNumber;
                ++mPoseRevision;
                mPoseInitialized = true;
                publish(static_cast<RenderGeometry&>(*getGeometry(mLastFrameNumber)), true);
            }
        }
        emit(mPoseInitialized ? *getGeometry(mLastFrameNumber) : *mSourceGeometry);
    }

    osg::Matrixf RigGeometry::skinTransform() const
    {
        return mSkinToSkelMatrix ? osg::Matrixf((*mSkinToSkelMatrix) * mData->mTransform) : mData->mTransform;
    }

    bool RigGeometry::cullCloth(osg::NodeVisitor* nv)
    {
        // Most are blended by the alpha of their picture and write their depth
        // where that is clear too, which hid their own folds and any smoke
        // behind torn edges. Cloth is solid up to its edge.
        static const osg::ref_ptr<osg::StateSet> solid = [] {
            osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
            constexpr auto over = osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE;
            state->setMode(GL_BLEND, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            state->setAttribute(new Shader::RemovedAlphaFunc(osg::AlphaFunc::GEQUAL, 0.5f), over);
            state->addUniform(new osg::Uniform("alphaRef", 0.5f), over);
            state->setRenderBinDetails(0, "RenderBin", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
            return state;
        }();
        const auto emit = [&](osg::Geometry& geometry) {
            auto* cv = static_cast<osgUtil::CullVisitor*>(nv);
            cv->pushStateSet(solid);
            nv->pushOntoNodePath(&geometry);
            nv->apply(geometry);
            nv->popFromNodePath();
            cv->popStateSet();
            return true;
        };
        const unsigned int traversalNumber = nv->getTraversalNumber();
        if (mCloth && mLastCullFrame == traversalNumber)
            return emit(mCloth->current());
        const osg::Matrixd worldFromLocal = osg::computeLocalToWorld(nv->getNodePath());
        // It hangs somewhere else now.
        if (mCloth && mCloth->worldFromLocal() != worldFromLocal)
            mCloth.reset();
        if (!mCloth)
        {
            const osg::Matrixd worldFromSkeleton = osg::Matrixd(skinTransform()) * worldFromLocal;
            const osg::Vec3d origin = worldFromLocal.getTrans();
            std::vector<osg::Vec3f> rest;
            rest.reserve(mData->mHanging.size());
            for (const osg::Vec3f& vertex : mData->mHanging)
                rest.emplace_back(osg::Vec3d(vertex) * worldFromSkeleton - origin);
            auto pattern = worldFromLocal.valid() ? ClothPattern::read(*mSourceGeometry, rest,
                                                       osg::Matrixd::transform3x3(osg::Vec3f(0, 0, -1), worldFromSkeleton))
                                                  : nullptr;
            if (!pattern)
            {
                Log(Debug::Verbose) << "No cloth: " << getName() << " is not a rectangle that hangs";
                mNoCloth = true;
                return false;
            }
            mCloth = std::make_unique<ClothBody>(std::move(pattern), origin, worldFromLocal, *mSourceGeometry);
        }
        mLastCullFrame = traversalNumber;
        const auto* stamp = nv->getFrameStamp();
        const osg::Vec3d eye = nv->getViewPoint();
        return emit(mCloth->next(stamp ? stamp->getSimulationTime() : 0.0,
            (osg::Vec3d(mCloth->reach().center()) - eye).length()));
    }

    void RigGeometry::setBounds(const osg::BoundingBox& box)
    {
        if (box != _boundingBox)
        {
            _boundingBox = box;
            _boundingSphere = osg::BoundingSphere(_boundingBox);
            _boundingSphereComputed = true;
            for (unsigned int i = 0; i < getNumParents(); ++i)
                getParent(i)->dirtyBound();

            for (unsigned int i = 0; i < 2; ++i)
            {
                osg::Geometry& geom = *mGeometry[i];
                static_cast<CopyBoundingBoxCallback*>(geom.getComputeBoundingBoxCallback())->boundingBox = _boundingBox;
                static_cast<CopyBoundingSphereCallback*>(geom.getComputeBoundingSphereCallback())->boundingSphere
                    = _boundingSphere;
                geom.dirtyBound();
            }
        }
    }

    void RigGeometry::updateSkinToSkelMatrix(const osg::NodePath& nodePath)
    {
        if (mSkinToSkelMatrix)
            mSkinToSkelMatrix->makeIdentity();
        auto skeletonRoot = std::find(nodePath.begin(), nodePath.end(), mSkeleton);
        if (skeletonRoot == nodePath.end())
            return;
        skeletonRoot++;
        auto skinRoot = nodePath.end();
        if (!mData->mRootBone.empty())
            skinRoot = std::find_if(skeletonRoot, nodePath.end(),
                [&](const osg::Node* node) { return Misc::StringUtils::ciEqual(node->getName(), mData->mRootBone); });
        if (skinRoot == nodePath.end())
        {
            // Failed to find skin root, cancel out everything up till the trishape.
            // Our parent node is the trishape's transform
            skinRoot = nodePath.end() - 2;
            if ((*skinRoot)->getName() != getName()) // but maybe it can get optimized out
                skinRoot++;
        }
        else
            skinRoot++;
        for (auto it = skeletonRoot; it != skinRoot; ++it)
        {
            const osg::Node* node = *it;
            if (const osg::Transform* trans = node->asTransform())
            {
                const osg::MatrixTransform* matrixTrans = trans->asMatrixTransform();
                if (matrixTrans && matrixTrans->getMatrix().isIdentity())
                    continue;
                if (!mSkinToSkelMatrix)
                    mSkinToSkelMatrix = new osg::RefMatrix;
                trans->computeWorldToLocalMatrix(*mSkinToSkelMatrix, nullptr);
            }
        }
    }

    void RigGeometry::setBoneInfo(std::vector<BoneInfo>&& bones)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();

        mData->mBones = std::move(bones);
        mSkeleton = nullptr;
        mBoundsFirstFrame = true;
        mPoseInitialized = false;
        mLastCullFrame.reset();
    }

    void RigGeometry::setInfluences(const std::vector<BoneWeights>& influences)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();

        std::map<BoneWeights, VertexList> influencesToVertices;
        for (size_t i = 0; i < influences.size(); i++)
            influencesToVertices[influences[i]].emplace_back(static_cast<VertexList::value_type>(i));
        influencesToVertices.erase(BoneWeights());

        mData->mInfluences.reserve(influencesToVertices.size());
        mData->mInfluences.assign(influencesToVertices.begin(), influencesToVertices.end());
        // NIF skin palettes can include bones unused by this body part. Their
        // animation must neither invalidate its pose nor cost matrix products.
        auto& used = mData->mUsedBones;
        used.clear();
        for (const auto& entry : mData->mInfluences)
            for (const auto& influence : entry.first)
                used.push_back(influence.first);
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        mPoseInitialized = false;
        mLastCullFrame.reset();
    }

    void RigGeometry::setTransform(osg::Matrixf&& transform)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();
        mData->mTransform = transform;
        mPoseInitialized = false;
        mLastCullFrame.reset();
    }

    void RigGeometry::setHanging(std::vector<osg::Vec3f>&& vertices)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();
        mData->mHanging = std::move(vertices);
    }

    void RigGeometry::setLoose(const std::vector<BoneWeights>& influences)
    {
        if (!mData || !mSourceGeometry)
            return;
        std::vector<SwingBone> bones;
        bones.reserve(mData->mBones.size());
        for (const BoneInfo& bone : mData->mBones)
            bones.push_back({ bone.mName, bone.mInvBindMatrix });
        mData->mSwing = findLooseGarment(*mSourceGeometry, bones, influences);
    }

    std::shared_ptr<RigGeometry::InfluenceData> RigGeometry::makeHairData(
        std::size_t vertices, std::shared_ptr<const SwingWeights> weights)
    {
        auto data = std::make_shared<InfluenceData>();
        data->mBones.resize(1);
        VertexList all(vertices);
        for (std::size_t i = 0; i < vertices; ++i)
            all[i] = static_cast<unsigned short>(i);
        data->mInfluences.emplace_back(BoneWeights{ { 0, 1.f } }, std::move(all));
        data->mSwing = std::move(weights);
        data->mHair = true;
        return data;
    }

    void RigGeometry::setHair(osg::ref_ptr<osg::Geometry> geometry, std::shared_ptr<InfluenceData> data)
    {
        mData = std::move(data);
        osg::BoundingBox box = geometry->getBoundingBox();
        setSourceGeometry(std::move(geometry));
        if (box.valid())
        {
            float reach = 0;
            for (const SwingWeights::Weight& weight : mData->mSwing->mWeights)
                reach = std::max(reach, weight.mReach);
            box.expandBy(box._min - osg::Vec3f(reach, reach, reach));
            box.expandBy(box._max + osg::Vec3f(reach, reach, reach));
        }
        setBounds(box);
        setNumChildrenRequiringUpdateTraversal(0);
    }

    void RigGeometry::setRootBone(std::string_view name)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();
        mData->mRootBone = name;
        mPoseInitialized = false;
        mLastCullFrame.reset();
    }

    void RigGeometry::accept(osg::NodeVisitor& nv)
    {
        if (!nv.validNodeMask(*this))
            return;

        nv.pushOntoNodePath(this);

        if (nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
        {
            // The cull visitor won't be applied to the node itself,
            // but we want to use its state to render the child geometry.
            osg::StateSet* stateset = getStateSet();
            osgUtil::CullVisitor* cv = static_cast<osgUtil::CullVisitor*>(&nv);
            // The internal geometries disable culling because this wrapper
            // owns their animated bounds. Reject hidden parts before skinning.
            if (isCullingActive() && cv->isCulled(_boundingBox))
            {
                nv.popFromNodePath();
                return;
            }
            if (stateset)
                cv->pushStateSet(stateset);

            cull(&nv);
            if (stateset)
                cv->popStateSet();
        }
        else if (nv.getVisitorType() == osg::NodeVisitor::UPDATE_VISITOR)
            updateBounds(&nv);
        else
            nv.apply(*this);

        nv.popFromNodePath();
    }

    void RigGeometry::accept(osg::PrimitiveFunctor& func) const
    {
        // Intersection tests read vertices the GPU path did not update.
        const_cast<RigGeometry*>(this)->skinOnCpu();
        getGeometry(mLastFrameNumber)->accept(func);
    }

    osg::Geometry* RigGeometry::getGeometry(unsigned int frame) const
    {
        return mGeometry[frame % 2].get();
    }

}
