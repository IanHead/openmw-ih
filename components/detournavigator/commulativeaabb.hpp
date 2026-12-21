#ifndef OPENMW_COMPONENTS_DETOURNAVIGATOR_COMMULATIVEAABB_H
#define OPENMW_COMPONENTS_DETOURNAVIGATOR_COMMULATIVEAABB_H

#include <BulletCollision/Gimpact/btBoxCollision.h>

#include <cstddef>

namespace DetourNavigator
{
    class CommulativeAabb
    {
    public:
        explicit CommulativeAabb(std::size_t lastChangeRevision, const btAABB& aabb);

        /// Growth within tolerance (world units) on every side is merged but not
        /// reported: motion below the navmesh voxel size cannot change it.
        bool update(std::size_t lastChangeRevision, const btAABB& aabb, btScalar tolerance = 0);

    private:
        std::size_t mLastChangeRevision;
        btAABB mAabb;
        // The bounds last reported as a change.
        btAABB mReported;
    };
}

#endif
