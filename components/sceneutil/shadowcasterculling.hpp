#ifndef OPENMW_COMPONENTS_SCENEUTIL_SHADOWCASTERCULLING_H
#define OPENMW_COMPONENTS_SCENEUTIL_SHADOWCASTERCULLING_H

#include <osg/BoundingBox>
#include <osg/BoundingSphere>
#include <osg/Matrixd>
#include <osg/Plane>
#include <osg/Vec3d>

#include "nodecallback.hpp"

#include <atomic>
#include <unordered_map>
#include <vector>

namespace osg
{
    class Group;
    class Node;
}
namespace osgUtil
{
    class CullVisitor;
}

namespace SceneUtil
{
    class OcclusionCuller;

    /// Per-cascade context for rejecting sun-shadow casters whose shadow cannot
    /// reach anything the player sees. Set by MWShadowTechnique around each
    /// directional cascade's caster traversal; read by object cull callbacks.
    struct ShadowCasterCullContext
    {
        const osgUtil::CullVisitor* mVisitor = nullptr;
        /// The shadow camera's view inverse: cascade eye space to world.
        osg::Matrixd mViewInverse;
        /// Direction the light travels, in world space (normalised).
        osg::Vec3d mLightDir;
        /// Main view eye, in world space.
        osg::Vec3d mEye;
        /// Main view: screen pixels per unit of radius/distance.
        double mPixelScale = 0;
        /// Skip casters whose bounds span fewer screen pixels than this (radius). 0 = off.
        double mMinScreenRadius = 0;
        /// Lowest world height any visible receiver can have this frame.
        double mReceiverFloor = 0;
        /// Main view frustum out to the shadow distance, in world space.
        std::vector<osg::Plane> mView;
        /// GPU scene depth test; null when no depth is available.
        const OcclusionCuller* mCuller = nullptr;
        /// Sides (left, right, bottom, top) on which this view reaches past the
        /// one that depth was drawn from: nothing is known of what is there.
        unsigned mDepthOpenSides = 0xf;
        /// Earlier cascades of this frame, for skipping casters in a cascade the
        /// shader never samples for their receivers (see ShadowCasterCulling).
        struct InnerCascade
        {
            /// World to the cascade's clip space (the sampled map).
            osg::Matrixd mMap;
            /// World to the cascade's valid region (its crop).
            osg::Matrixd mRegion;
        };
        std::vector<InnerCascade> mInner;

        struct Verdict
        {
            bool mReject = false;
            /// The caster's shadow volume was bounded (to the lowest receiver);
            /// these pieces of it reach visible surfaces.
            bool mSwept = false;
            std::vector<osg::BoundingBox> mVisiblePieces;
        };
        /// Verdicts already reached this frame: cascades share the same light,
        /// so one test per caster serves them all.
        mutable std::unordered_map<const void*, Verdict> mVerdicts;
    };

    struct ShadowCasterCullStats
    {
        std::atomic<unsigned> mTested{ 0 };
        std::atomic<unsigned> mSmall{ 0 };
        std::atomic<unsigned> mHidden{ 0 };
        std::atomic<unsigned> mNoDepth{ 0 };
        std::atomic<unsigned> mUnbounded{ 0 };
        std::atomic<unsigned> mBelow{ 0 };
        std::atomic<unsigned> mOutsideView{ 0 };
        std::atomic<unsigned> mInnerCovered{ 0 };
    };

    class ShadowCasterCulling
    {
    public:
        /// The active context for this visitor, or null outside a sun cascade traversal.
        static const ShadowCasterCullContext* active(const osgUtil::CullVisitor& visitor)
        {
            return sContext && sContext->mVisitor == &visitor ? sContext : nullptr;
        }

        /// True when a caster with these world bounds cannot affect the visible image.
        static ShadowCasterCullContext::Verdict judge(
            const ShadowCasterCullContext& context, const osg::BoundingSphere& worldBound);

        /// True when every receiver in sweep lies where an earlier cascade
        /// covers it: the shader stops there and never samples this cascade.
        static bool coveredByInnerCascade(const ShadowCasterCullContext& context, const osg::BoundingBox& sweep);

        /// Traverse a group's children (cell objects), skipping rejected casters.
        static void traverseChildren(
            osg::Group& group, osgUtil::CullVisitor& visitor, const ShadowCasterCullContext& context);

        /// One of them. parentToWorld: from the space of their group.
        static void traverseChild(osg::Node& child, osgUtil::CullVisitor& visitor,
            const ShadowCasterCullContext& context, const osg::Matrixd& parentToWorld);

        static ShadowCasterCullStats& stats() { return sStats; }

    private:
        static bool reject(const ShadowCasterCullContext& context, const osg::BoundingSphere& worldBound,
            ShadowCasterCullContext::Verdict& verdict);

    public:

        /// Developer A/B switch (feature cycle set "caster-cull-off").
        static void setEnabled(bool enabled) { sEnabled.store(enabled, std::memory_order_relaxed); }
        static bool enabled() { return sEnabled.load(std::memory_order_relaxed); }
        /// Developer A/B switch for far cascade reuse (feature cycle set "far-cascade-every-frame").
        static void setFarCascadeReuseEnabled(bool enabled) { sFarReuse.store(enabled, std::memory_order_relaxed); }
        static bool farCascadeReuseEnabled() { return sFarReuse.load(std::memory_order_relaxed); }

        class Scope
        {
        public:
            explicit Scope(const ShadowCasterCullContext* context)
                : mPrevious(sContext)
            {
                sContext = context;
            }
            ~Scope() { sContext = mPrevious; }
            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;

        private:
            const ShadowCasterCullContext* mPrevious;
        };

    private:
        static inline thread_local const ShadowCasterCullContext* sContext = nullptr;
        static inline ShadowCasterCullStats sStats;
        static inline std::atomic<bool> sEnabled{ true };
        static inline std::atomic<bool> sFarReuse{ true };
    };

    /// Cull callback for cell roots without occlusion culling: applies only
    /// the sun-shadow caster rejection.
    class ShadowCasterCellCallback
        : public NodeCallback<ShadowCasterCellCallback, osg::Group*, osgUtil::CullVisitor*>
    {
    public:
        void operator()(osg::Group* node, osgUtil::CullVisitor* visitor)
        {
            if (const ShadowCasterCullContext* context = ShadowCasterCulling::active(*visitor))
                ShadowCasterCulling::traverseChildren(*node, *visitor, *context);
            else
                traverse(node, visitor);
        }
    };
}

#endif
