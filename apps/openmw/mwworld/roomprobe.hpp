#ifndef OPENMW_MWWORLD_ROOMPROBE_H
#define OPENMW_MWWORLD_ROOMPROBE_H

#include <array>
#include <cstddef>

#include <osg/Vec3f>

#include "../mwsound/room.hpp"

namespace MWPhysics
{
    class RayCastingInterface;
}

namespace MWWorld
{
    class CellStore;

    /// Feels out the room around the listener with a few rays, one now and then, for its echo.
    class RoomProbe
    {
    public:
        MWSound::Room update(
            const CellStore& cell, const osg::Vec3f& listener, const MWPhysics::RayCastingInterface& physics, float time);

        void clear() { mCell = nullptr; }

    private:
        struct Wall
        {
            float mDistance = 0; // In metres
            float mAbsorption = 1;
            float mBrightness = 0;
        };

        static constexpr std::size_t sCount = 13;

        void cast(std::size_t index, const osg::Vec3f& listener, const MWPhysics::RayCastingInterface& physics);

        std::array<Wall, sCount> mWalls{};
        std::size_t mNext = 0;
        const CellStore* mCell = nullptr;
        osg::Vec3f mListener;
        float mLastCast = 0;
        MWSound::Room mRoom;
    };
}

#endif
