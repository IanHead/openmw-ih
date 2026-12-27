#ifndef OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H
#define OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H

#include <osg/Geometry>
#include <osg/Matrixf>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace SceneUtil
{
    class Skeleton;
    class Bone;
    class ClothBody;
    class Skirt;
    class Swing;
    struct SwingWeights;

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

        /// 3x4 affine matrix rows for column vectors: out[j] = dot(row j, (p, 1)).
        using AffineRows = std::array<float, 12>;

        /// State a native renderer shares with a rig. It outlives the rig, so a
        /// render thread still working on an earlier frame never touches a rig
        /// the simulation has meanwhile destroyed.
        struct GpuLink
        {
            /// Unique per rig for the lifetime of the process.
            std::uint64_t mId = 0;
            /// A renderer skins this rig itself; while enabled globally, cull
            /// only computes the pose (bone matrices), never vertices.
            std::atomic<bool> mGpuSkinned{ false };
        };

        struct InfluenceData;

        /// The internal geometry emitted to cull visitors. It identifies its
        /// rig, so a native renderer can skin the rig's source mesh itself.
        /// Everything below getRig() is written only by the cull that switches
        /// to this buffer (the two buffers alternate on pose changes), so a
        /// render thread may read it for the frame whose cull emitted it,
        /// exactly as it may read the skinned vertex arrays.
        class RenderGeometry final : public osg::Geometry
        {
        public:
            RenderGeometry(const osg::Geometry& from, RigGeometry* rig);
            /// Null after the owning rig is destroyed or replaced this geometry.
            /// Simulation thread only.
            RigGeometry* getRig() const { return mRig; }

            const std::shared_ptr<GpuLink>& getLink() const { return mLink; }
            /// The rig's bind-pose mesh (immutable once loaded).
            const osg::Geometry* getSourceGeometry() const { return mSource.get(); }
            /// Shared, immutable influence data; identical for all clones of one mesh.
            std::shared_ptr<const void> getInfluenceKey() const;
            std::size_t getNumBones() const;
            /// Influences of source vertex v are influences[offsets[v] .. offsets[v + 1]).
            /// Returns false if the influence data does not match vertexCount.
            bool getInfluences(std::size_t vertexCount, std::vector<std::uint32_t>& offsets,
                std::vector<std::pair<std::uint32_t, float>>& influences) const;
            /// The pose of the cull that emitted this geometry: per bone
            /// (inverse bind * bone in skeleton space) and the transform applied
            /// after blending. Missing bones are zero. Empty until first posed.
            const std::vector<AffineRows>& getPoseBones() const { return mPoseBones; }
            const AffineRows& getPoseTransform() const { return mPoseTransform; }
            /// Changes whenever the pose changes.
            std::uint64_t getPoseRevision() const { return mPoseRevision; }
            bool hasPose() const { return mPoseValid; }
            /// The rig's bound at that cull (what getBound() returned then).
            const osg::BoundingSphere& getCullBound() const { return mCullBound; }

        private:
            friend class RigGeometry;
            RigGeometry* mRig;
            std::shared_ptr<GpuLink> mLink;
            osg::ref_ptr<const osg::Geometry> mSource;
            std::shared_ptr<const InfluenceData> mData;
            std::vector<AffineRows> mPoseBones;
            AffineRows mPoseTransform{};
            std::uint64_t mPoseRevision = 0;
            bool mPoseValid = false;
            osg::BoundingSphere mCullBound;
        };

        // GPU skinning support (native Vulkan renderer).
        /// Globally allow rigs accepted by a renderer (GpuLink::mGpuSkinned) to
        /// skip CPU vertex skinning.
        static void setGpuSkinningEnabled(bool enabled);
        static bool getGpuSkinningEnabled();
        void setGpuSkinned(bool gpu) { mLink->mGpuSkinned.store(gpu, std::memory_order_relaxed); }
        bool getGpuSkinned() const { return mLink->mGpuSkinned.load(std::memory_order_relaxed); }
        /// Bring the CPU vertex arrays up to date with the current pose, if a
        /// GPU-skinned frame left them stale (ray casts). Simulation thread only.
        void skinOnCpu();
        /// Diagnostics: CPU vertex skins since the last call, as (during cull,
        /// on demand through skinOnCpu). Thread-safe.
        static std::pair<unsigned, unsigned> takeSkinCounts();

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
        using VertexList = std::vector<unsigned short>;
        struct InfluenceData
        {
            std::vector<BoneInfo> mBones;
            std::vector<std::pair<BoneWeights, VertexList>> mInfluences;
            std::vector<std::size_t> mUsedBones;
            osg::Matrixf mTransform;
            std::string mRootBone;
            // Of a flag: where its vertices are, in the space of the skeleton,
            // while the model's own animation has not moved them.
            std::vector<osg::Vec3f> mHanging;
            // Of hair and loose clothes: what hangs free. Its weights follow the bones in the skinning.
            std::shared_ptr<const SwingWeights> mSwing;
            // Hair: one stiff part without a skeleton, but for what swings.
            bool mHair = false;
        };

        void setBoneInfo(std::vector<BoneInfo>&& bones);
        // Convert influences in bone and weight list per vertex format
        void setInfluences(const std::vector<BoneWeights>& influences);

        /// Initialize this geometry from the source geometry.
        /// @note The source geometry will not be modified.
        void setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeom);

        void setTransform(osg::Matrixf&& transform);

        void setRootBone(std::string_view name);

        // This is a flag, which blows in the wind if ClothBody::enabled().
        void setHanging(std::vector<osg::Vec3f>&& vertices);

        // This is a robe or skirt. After its bones and source geometry; influences: those given to setInfluences.
        void setLoose(const std::vector<BoneWeights>& influences);

        // A piece of hair, drawn as it is unless the viewer is close.
        static std::shared_ptr<InfluenceData> makeHairData(
            std::size_t vertices, std::shared_ptr<const SwingWeights> weights);
        void setHair(osg::ref_ptr<osg::Geometry> geometry, std::shared_ptr<InfluenceData> data);

        osg::ref_ptr<osg::Geometry> getSourceGeometry() const;

        void accept(osg::NodeVisitor& nv) override;
        bool supports(const osg::PrimitiveFunctor&) const override { return true; }
        void accept(osg::PrimitiveFunctor&) const override;

        /// For PartList. Whether it is only skinned and drawn: no cloth in the wind, no hair.
        bool isPlain() const;
        /// During cull, with this on top of the node path: brings the pose up to date, returns what to draw.
        osg::Geometry* pose(osg::NodeVisitor& visitor);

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
        bool cullCloth(osg::NodeVisitor* nv);
        void cullHair(osg::NodeVisitor* nv);
        // Whether what hangs free has moved.
        bool swing(osg::NodeVisitor* nv);
        bool swingSkirt(const osg::Matrixd& worldFromLocal, float strength);
        osg::Matrixf skinTransform() const;
        void setBounds(const osg::BoundingBox& box);

        osg::ref_ptr<osg::Geometry> mGeometry[2];
        osg::Geometry* getGeometry(unsigned int frame) const;

        osg::ref_ptr<osg::Geometry> mSourceGeometry;
        osg::ref_ptr<const osg::Vec4Array> mSourceTangents;
        Skeleton* mSkeleton{ nullptr };

        osg::ref_ptr<osg::RefMatrix> mSkinToSkelMatrix;

        std::shared_ptr<InfluenceData> mData;
        std::shared_ptr<GpuLink> mLink;
        // The cull emits this buffer: bring what a renderer reads from it up
        // to date (influence data, bound; the pose too if it changed).
        void publish(RenderGeometry& geometry, bool poseChanged);
        std::vector<Bone*> mNodes;

        unsigned int mLastFrameNumber{ 0 };
        std::optional<unsigned int> mLastCullFrame;
        bool mPoseInitialized{ false };
        std::vector<osg::Matrixf> mBoneMatrices;
        osg::Matrixf mPoseTransform;
        std::array<osg::ref_ptr<const osg::Array>, 3> mPoseSources;
        std::array<unsigned int, 3> mPoseSourceRevisions{};
        bool mBoundsFirstFrame{ true };
        // The pose changed while GPU skinning skipped the CPU vertex arrays.
        bool mCpuPoseStale{ false };
        // Guards the pose and the CPU vertex arrays between cull and skinOnCpu.
        std::mutex mPoseMutex;
        std::uint64_t mPoseRevision{ 0 };
        std::unique_ptr<ClothBody> mCloth;
        bool mNoCloth{ false };
        std::unique_ptr<Swing> mSwing;
        std::shared_ptr<Skirt> mSkirt;
        // Its pieces now, from the model to the skeleton, and how much of them to use.
        std::vector<osg::Matrixf> mSkirtPieces;
        float mSkirtShare{ 0 };
        std::uint64_t mSkirtRevision{ 0 };

        bool initFromParentSkeleton(osg::NodeVisitor* nv);

        void updateSkinToSkelMatrix(const osg::NodePath& nodePath);
    };

}

#endif
