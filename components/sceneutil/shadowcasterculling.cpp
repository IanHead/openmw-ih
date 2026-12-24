#include "shadowcasterculling.hpp"

#include "occlusioncallback.hpp"
#include "occlusionculling.hpp"

#include <osg/Group>
#include <osgUtil/CullVisitor>

#include <algorithm>
#include <cmath>
#include <limits>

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
        // Only the stretch of the sweep inside the shadowed part of the view
        // matters. The view is bounded, so this ends even a sunset's shadow.
        double first = 0, last = std::numeric_limits<double>::max();
        for (const osg::Plane& plane : context.mView)
        {
            const osg::Vec3d normal(plane.getNormal());
            const double reach = plane.distance(center) + radius * normal.length();
            const double slope = normal * context.mLightDir;
            if (std::abs(slope) < 1e-9)
            {
                if (reach < 0)
                    last = -1;
            }
            else if (slope > 0)
                first = std::max(first, -reach / slope);
            else
                last = std::min(last, -reach / slope);
        }
        if (first > last)
        {
            sStats.mOutsideView.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // Shadows fall downwards: below the lowest receiver nothing is shaded.
        const double down = -context.mLightDir.z();
        const double above = center.z() + radius - context.mReceiverFloor;
        if (down >= 0 && above < 0)
        {
            sStats.mBelow.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (down > 1e-3)
            last = std::min(last, above / down);
        if (first > last)
        {
            sStats.mBelow.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (last - first > 65536)
        {
            sStats.mUnbounded.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        osg::BoundingBox box;
        box.expandBy(bound);
        verdict.mSwept = true;
        const double length = last - first;
        const double piece = std::max({ radius, length / 12.0, 1.0 });
        const int pieces = std::max(1, static_cast<int>(std::ceil(length / piece)));
        for (int i = 0; i < pieces; ++i)
        {
            const osg::Vec3d from = context.mLightDir * (first + piece * i);
            const osg::Vec3d to = context.mLightDir * std::min(first + piece * (i + 1), last);
            osg::BoundingBox segment;
            segment.expandBy(box._min + from);
            segment.expandBy(box._max + from);
            segment.expandBy(box._min + to);
            segment.expandBy(box._max + to);
            // Pieces outside the shadowed part of the view shade nothing seen.
            if (std::any_of(context.mView.begin(), context.mView.end(),
                    [&](const osg::Plane& plane) { return plane.intersect(segment) < 0; }))
                continue;
            if (context.mCuller->testShadowVolumeGpu(segment, context.mDepthOpenSides))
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
            traverseChild(*group.getChild(i), visitor, context, parentToWorld);
    }

    void ShadowCasterCulling::traverseChild(osg::Node& child, osgUtil::CullVisitor& visitor,
        const ShadowCasterCullContext& context, const osg::Matrixd& parentToWorld)
    {
        if (!visitor.validNodeMask(child))
            return;
        // One verdict per caster and frame, shared by the cascades.
        auto [verdict, added] = context.mVerdicts.try_emplace(&child);
        if (added && mayTestOcclusionBounds(child))
        {
            const osg::BoundingSphere& local = child.getBound();
            if (local.valid())
                verdict->second = judge(context, osg::BoundingSphere(local.center() * parentToWorld, local.radius()));
        }
        if (verdict->second.mReject)
            return;
        // Each piece still in view lies where an earlier cascade covers it.
        if (verdict->second.mSwept && !context.mInner.empty()
            && std::all_of(verdict->second.mVisiblePieces.begin(), verdict->second.mVisiblePieces.end(),
                [&](const osg::BoundingBox& piece) { return coveredByInnerCascade(context, piece); }))
        {
            sStats.mInnerCovered.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        child.accept(visitor);
    }
}
