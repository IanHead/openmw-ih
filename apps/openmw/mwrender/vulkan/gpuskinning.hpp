#ifndef OPENMW_MWRENDER_VULKAN_GPUSKINNING_H
#define OPENMW_MWRENDER_VULKAN_GPUSKINNING_H

#include <components/render/backend.hpp>
#include <components/sceneutil/riggeometry.hpp>

#include <osg/observer_ptr>
#include <osg/ref_ptr>

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace MWRender::Vulkan
{
    // Compute skinning of SceneUtil::RigGeometry for the native renderer.
    // Bind-pose vertices and influences upload once per source mesh; each
    // frame uploads only bone matrices of visible rigs, and one dispatch per
    // instance writes a vertex buffer that every pass draws. Rigs the GPU path
    // rejects keep CPU skinning. Owner-thread only.
    class GpuSkinning
    {
    public:
        explicit GpuSkinning(Render::Backend& backend);
        ~GpuSkinning();
        GpuSkinning(const GpuSkinning&) = delete;
        GpuSkinning& operator=(const GpuSkinning&) = delete;

        // Once per frame, before culling: applies [Shaders] gpu skinning.
        void beginFrame(std::uint64_t serial);
        // The leaf belongs to a rig the GPU path will try: plan no CPU stream.
        bool handles(const osg::Geometry& geometry) const;
        // The skinned mesh for a rig leaf (skinning queued at most once per
        // frame), or an empty handle: draw the CPU-skinned geometry instead.
        Render::MeshHandle mesh(const osg::Geometry& geometry, unsigned uvUnit);
        // Retire instances and skins no longer drawn.
        void collect();

        bool active() const { return mActive; }
        std::size_t instances() const { return mInstances.size(); }
        std::size_t dispatches() const { return mDispatches; }

    private:
        struct Skin
        {
            Render::Backend& mBackend;
            Render::SkinHandle mHandle;
            osg::ref_ptr<const osg::Geometry> mSource;
            std::shared_ptr<const void> mInfluences;
            std::size_t mRevision = 0;
            std::size_t mBones = 0;
            std::uint64_t mSeen = 0;
            explicit Skin(Render::Backend& backend)
                : mBackend(backend)
            {
            }
            ~Skin();
        };
        struct Instance
        {
            osg::observer_ptr<SceneUtil::RigGeometry> mRig;
            std::shared_ptr<Skin> mSkin;
            Render::MeshHandle mOutput;
            std::uint64_t mPoseRevision = 0;
            std::uint64_t mFrame = 0;
            std::uint64_t mSeen = 0;
            bool mPosed = false;
            bool mRejected = false;
        };

        std::shared_ptr<Skin> skin(const SceneUtil::RigGeometry& rig, unsigned uvUnit);
        void release(Instance& instance);
        void clear();

        Render::Backend& mBackend;
        std::uint64_t mSerial = 0;
        bool mActive = false;
        bool mSupportChecked = false;
        bool mSupported = false;
        std::size_t mDispatches = 0;
        std::map<std::pair<const SceneUtil::RigGeometry*, unsigned>, Instance> mInstances;
        std::map<std::tuple<const void*, const void*, unsigned>, std::shared_ptr<Skin>> mSkins;
        std::set<std::string> mWarnings;
        // Scratch, reused across frames.
        std::vector<std::uint32_t> mSourceOffsets, mOffsets;
        std::vector<std::pair<std::uint32_t, float>> mSourceInfluences;
        std::vector<Render::SkinInfluence> mInfluences;
        std::vector<Render::SkinMatrix> mBones;
    };
}

#endif
