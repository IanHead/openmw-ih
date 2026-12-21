#include "shadowcasterculling.hpp"

#include "occlusioncallback.hpp"
#include "occlusionculling.hpp"

#include <osg/Group>
#include <osgUtil/CullVisitor>

#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    ShadowCasterCullContext::Verdict ShadowCasterCulling::judge(
        const ShadowCasterCullContext& context, const osg::BoundingSphere& bound)
    {
        ShadowCasterCullContext::Verdict verdict;
        if (!bound.valid() || !reject(context, bound, verdict))
            return verdict;
        verdict.mReject = true;
        return verdict;
    }

    bool ShadowCasterCulling::coveredByInnerCascade(const ShadowCasterCullContext& context, const osg::BoundingBox& sweep)
    {
        // The shader samples cascades in order and stops at the first whose
        // map holds the point inside its 5% border (and its valid region).
        // Both regions are convex, so the box corners decide.
        for (const auto& inner : context.mInner)
        {
            bool inside = true;
            for (unsigned c = 0; inside && c < 8; ++c)
            {
                const osg::Vec4d corner(osg::Vec3d(sweep.corner(c)), 1.0);
                const osg::Vec4d map = corner * inner.mMap;
                const osg::Vec4d region = corner * inner.mRegion;
                if (!(map.w() > 0) || !(region.w() > 1e-8))
                {
                    inside = false;
                    break;
                }
                const double x = map.x() / map.w(), y = map.y() / map.w(), z = map.z() / map.w();
                const double rx = region.x() / region.w(), ry = region.y() / region.w(), rz = region.z() / region.w();
                inside = std::abs(x) < 0.9 && std::abs(y) < 0.9 && std::abs(z) < 1.0 && std::abs(rx) < 1.0
                    && std::abs(ry) < 1.0 && rz < 1.0;
            }
            if (inside)
                return true;
        }
        return false;
    }

    bool ShadowCasterCulling::reject(
        const ShadowCasterCullContext& context, const osg::BoundingSphere& bound, ShadowCasterCullContext::Verdict& verdict)
    {
        if (!bound.valid())
            return false;
        sStats.mTested.fetch_add(1, std::memory_order_relaxed);
        const osg::Vec3d center(bound.center());
        const double radius = bound.radius();

        // Small: the caster spans only a few pixels of the player's view, so
        // its shadow does too (a long shadow at a low sun is still that thin).
        if (context.mMinScreenRadius > 0 && context.mPixelScale > 0)
        {
            const double distance = (center - context.mEye).length() - radius;
            if (distance > 0 && radius / distance * context.mPixelScale < context.mMinScreenRadius)
            {
                sStats.mSmall.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        // Hidden: every receiver the caster can shade lies in its bounds swept
        // along the light until the sweep is below the lowest visible receiver.
        // If last frame's depth hides that whole volume, no visible pixel is in
        // its shadow. Tested in pieces so a long sweep stays tight.
        if (!context.mCuller)
        {
            sStats.mNoDepth.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const double down = -context.mLightDir.z();
        if (down < 0.05)
            return false; // Sun near the horizon: sweeps are too long to bound.
        const double top = center.z() + radius;
        const double length = (top - context.mReceiverFloor) / down;
        if (!(length >= 0) || length > 32768)
        {
            sStats.mUnbounded.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        osg::BoundingBox box;
        box.expandBy(bound);
        verdict.mSwept = true;
        const double piece = std::max(2.0 * radius, length / 8.0);
        const int pieces = std::max(1, static_cast<int>(std::ceil(length / std::max(piece, 1.0))));
        for (int i = 0; i < pieces; ++i)
        {
            const osg::Vec3d from = context.mLightDir * (piece * i);
            const osg::Vec3d to = context.mLightDir * std::min(piece * (i + 1), length);
            osg::BoundingBox segment;
            segment.expandBy(box._min + from);
            segment.expandBy(box._max + from);
            segment.expandBy(box._min + to);
            segment.expandBy(box._max + to);
            // Pieces outside the shadowed part of the view shade nothing seen.
            if (std::any_of(context.mView.begin(), context.mView.end(),
                    [&](const osg::Plane& plane) { return plane.intersect(segment) < 0; }))
                continue;
            if (context.mCuller->testShadowVolumeGpu(segment))
                verdict.mVisiblePieces.push_back(segment);
        }
        if (!verdict.mVisiblePieces.empty())
            return false;
        sStats.mHidden.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void ShadowCasterCulling::traverseChildren(
        osg::Group& group, osgUtil::CullVisitor& visitor, const ShadowCasterCullContext& context)
    {
        // Cell roots sit directly under the world root: parent space is world
        // space up to the shadow camera's view.
        const osg::Matrixd parentToWorld = *visitor.getModelViewMatrix() * context.mViewInverse;
        for (unsigned int i = 0; i < group.getNumChildren(); ++i)
        {
            osg::Node* child = group.getChild(i);
            if (!visitor.validNodeMask(*child))
                continue;
            // One verdict per caster and frame, shared by the cascades.
            auto [verdict, added] = context.mVerdicts.try_emplace(child);
            if (added && mayTestOcclusionBounds(*child))
            {
                const osg::BoundingSphere& local = child->getBound();
                if (local.valid())
                    verdict->second
                        = judge(context, osg::BoundingSphere(local.center() * parentToWorld, local.radius()));
            }
            if (verdict->second.mReject)
                continue;
            // Each piece still in view lies where an earlier cascade covers it.
            if (verdict->second.mSwept && !context.mInner.empty()
                && std::all_of(verdict->second.mVisiblePieces.begin(), verdict->second.mVisiblePieces.end(),
                    [&](const osg::BoundingBox& piece) { return coveredByInnerCascade(context, piece); }))
            {
                sStats.mInnerCovered.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            child->accept(visitor);
        }
    }
}
