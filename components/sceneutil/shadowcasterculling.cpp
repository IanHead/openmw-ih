#include "shadowcasterculling.hpp"

#include "occlusioncallback.hpp"
#include "occlusionculling.hpp"

#include <osg/Group>
#include <osgUtil/CullVisitor>

#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    bool ShadowCasterCulling::reject(const ShadowCasterCullContext& context, const osg::BoundingSphere& bound)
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
                return false;
        }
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
            if (mayTestOcclusionBounds(*child))
            {
                const osg::BoundingSphere& local = child->getBound();
                if (local.valid())
                {
                    auto [verdict, added] = context.mVerdicts.try_emplace(child, false);
                    if (added)
                        verdict->second
                            = reject(context, osg::BoundingSphere(local.center() * parentToWorld, local.radius()));
                    if (verdict->second)
                        continue;
                }
            }
            child->accept(visitor);
        }
    }
}
