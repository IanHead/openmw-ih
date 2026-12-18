#ifndef OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H
#define OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H

#include <osg/Geometry>
#include <osg/Matrixf>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace SceneUtil
{
    class Skeleton;
    class Bone;

    // TODO: This class has a lot of issues.
    // - We require too many workarounds to ensure safety.
    // - mSourceGeometry should be const, but can not be const because of a use case in shadervisitor.cpp.
    // - We create useless mGeometry clones in template RigGeometries.
    // - We do not support compileGLObjects.
    // - We duplicate some code in MorphGeometry.

    /// @brief Mesh skinning implementation.
    /// @note A RigGeometry may be attached directly to a Skeleton, or somewhere below a Skeleton.
    /// Note though that the RigGeometry ignores any transforms below the Skeleton, so the attachment point is not that
    /// important.
    /// @note The internal Geometry used for rendering is double buffered, this allows updates to be done in a thread
    /// safe way while not compromising rendering performance. This is crucial when using osg's default threading model
    /// of DrawThreadPerContext.
    class RigGeometry : public osg::Drawable
    {
    public:
        RigGeometry();
        RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop);

        META_Object(SceneUtil, RigGeometry)

        /// The internal geometry emitted to cull visitors. It identifies its
        /// rig, so a native renderer can skin the rig's source mesh itself.
        class RenderGeometry : public osg::Geometry
        {
        public:
            RenderGeometry(const osg::Geometry& from, RigGeometry* rig)
                : osg::Geometry(from, osg::CopyOp::SHALLOW_COPY)
                , mRig(rig)
            {
            }
            /// Null after the owning rig is destroyed or replaced this geometry.
            RigGeometry* getRig() const { return mRig; }

        private:
            friend class RigGeometry;
            RigGeometry* mRig;
        };

        // GPU skinning support (native Vulkan renderer).
        /// 3x4 affine matrix rows for column vectors: out[j] = dot(row j, (p, 1)).
        using AffineRows = std::array<float, 12>;
        /// Globally allow rigs accepted by setGpuSkinned to skip CPU vertex skinning.
        static void setGpuSkinningEnabled(bool enabled);
        static bool getGpuSkinningEnabled();
        /// A renderer skins this rig itself; while enabled globally, cull only
        /// computes the pose (bone matrices), never vertices.
        void setGpuSkinned(bool gpu) { mGpuSkinned = gpu; }
        bool getGpuSkinned() const { return mGpuSkinned; }
        /// Changes whenever the pose read by getGpuPose changes.
        std::uint64_t getPoseRevision() const { return mPoseRevision; }
        /// Shared, immutable influence data; identical for all clones of one mesh.
        std::shared_ptr<const void> getInfluenceKey() const { return mData; }
        std::size_t getNumBones() const { return mData ? mData->mBones.size() : 0; }
        /// Influences of source vertex v are influences[offsets[v] .. offsets[v + 1]).
        /// Returns false if the influence data does not match vertexCount.
        bool getInfluences(std::size_t vertexCount, std::vector<std::uint32_t>& offsets,
            std::vector<std::pair<std::uint32_t, float>>& influences) const;
        /// The current pose: per bone (inverse bind * bone in skeleton space)
        /// and the transform applied after blending. Missing bones are zero.
        bool getGpuPose(std::vector<AffineRows>& bones, AffineRows& transform) const;
        /// Bring the CPU vertex arrays up to date with the current pose, if a
        /// GPU-skinned frame left them stale (fallback paths, ray casts).
        void skinOnCpu();

        // Currently empty as this is difficult to implement. Technically we would need to compile both internal
        // geometries in separate frames but this method is only called once. Alternatively we could compile just the
        // static parts of the model.
        void compileGLObjects(osg::RenderInfo& renderInfo) const override {}

        struct BoneInfo
        {
            std::string mName;
            osg::BoundingSpheref mBoundSphere;
            osg::Matrixf mInvBindMatrix;
        };

        using BoneWeight = std::pair<size_t, float>;
        using BoneWeights = std::vector<BoneWeight>;

        void setBoneInfo(std::vector<BoneInfo>&& bones);
        // Convert influences in bone and weight list per vertex format
        void setInfluences(const std::vector<BoneWeights>& influences);

        /// Initialize this geometry from the source geometry.
        /// @note The source geometry will not be modified.
        void setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeom);

        void setTransform(osg::Matrixf&& transform);

        void setRootBone(std::string_view name);

        osg::ref_ptr<osg::Geometry> getSourceGeometry() const;

        void accept(osg::NodeVisitor& nv) override;
        bool supports(const osg::PrimitiveFunctor&) const override { return true; }
        void accept(osg::PrimitiveFunctor&) const override;

        struct CopyBoundingBoxCallback : osg::Drawable::ComputeBoundingBoxCallback
        {
            osg::BoundingBox boundingBox;

            osg::BoundingBox computeBound(const osg::Drawable&) const override { return boundingBox; }
        };

        struct CopyBoundingSphereCallback : osg::Node::ComputeBoundingSphereCallback
        {
            osg::BoundingSphere boundingSphere;

            osg::BoundingSphere computeBound(const osg::Node&) const override { return boundingSphere; }
        };

    protected:
        ~RigGeometry() override;

    private:
        void cull(osg::NodeVisitor* nv);
        void skin(osg::Geometry& geometry);
        void updateBounds(osg::NodeVisitor* nv);

        osg::ref_ptr<osg::Geometry> mGeometry[2];
        osg::Geometry* getGeometry(unsigned int frame) const;

        osg::ref_ptr<osg::Geometry> mSourceGeometry;
        osg::ref_ptr<const osg::Vec4Array> mSourceTangents;
        Skeleton* mSkeleton{ nullptr };

        osg::ref_ptr<osg::RefMatrix> mSkinToSkelMatrix;

        using VertexList = std::vector<unsigned short>;
        struct InfluenceData
        {
            std::vector<BoneInfo> mBones;
            std::vector<std::pair<BoneWeights, VertexList>> mInfluences;
            std::vector<std::size_t> mUsedBones;
            osg::Matrixf mTransform;
            std::string mRootBone;
        };
        std::shared_ptr<InfluenceData> mData;
        std::vector<Bone*> mNodes;

        unsigned int mLastFrameNumber{ 0 };
        std::optional<unsigned int> mLastCullFrame;
        bool mPoseInitialized{ false };
        std::vector<osg::Matrixf> mBoneMatrices;
        osg::Matrixf mPoseTransform;
        std::array<osg::ref_ptr<const osg::Array>, 3> mPoseSources;
        std::array<unsigned int, 3> mPoseSourceRevisions{};
        bool mBoundsFirstFrame{ true };
        bool mGpuSkinned{ false };
        // The pose changed while GPU skinning skipped the CPU vertex arrays.
        bool mCpuPoseStale{ false };
        std::uint64_t mPoseRevision{ 0 };

        bool initFromParentSkeleton(osg::NodeVisitor* nv);

        void updateSkinToSkelMatrix(const osg::NodePath& nodePath);
    };

}

#endif
