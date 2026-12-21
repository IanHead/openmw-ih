#include "commulativeaabb.hpp"

#include <components/bullethelpers/aabb.hpp>

namespace DetourNavigator
{
    CommulativeAabb::CommulativeAabb(std::size_t lastChangeRevision, const btAABB& aabb)
        : mLastChangeRevision(lastChangeRevision)
        , mAabb(aabb)
        , mReported(aabb)
    {
    }

    bool CommulativeAabb::update(std::size_t lastChangeRevision, const btAABB& aabb, btScalar tolerance)
    {
        const auto beyond = [&](const btAABB& reported) {
            for (int i = 0; i < 3; ++i)
                if (mAabb.m_min[i] < reported.m_min[i] - tolerance || mAabb.m_max[i] > reported.m_max[i] + tolerance)
                    return true;
            return false;
        };
        if (mLastChangeRevision != lastChangeRevision)
        {
            // A navmesh change was reported since: restart from the bounds it saw.
            mLastChangeRevision = lastChangeRevision;
            // btAABB doesn't have copy-assignment operator
            mAabb.m_min = aabb.m_min;
            mAabb.m_max = aabb.m_max;
            if (tolerance > 0 && !beyond(mReported))
                return false;
            mReported.m_min = mAabb.m_min;
            mReported.m_max = mAabb.m_max;
            return true;
        }
        const btAABB currentAabb = mAabb;
        mAabb.merge(aabb);
        if (currentAabb == mAabb)
            return false;
        if (tolerance > 0 && !beyond(mReported))
            return false;
        mReported.m_min = mAabb.m_min;
        mReported.m_max = mAabb.m_max;
        return true;
    }
}
