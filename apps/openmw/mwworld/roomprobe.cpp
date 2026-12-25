#include "roomprobe.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include <components/misc/constants.hpp>
#include <components/misc/strings/lower.hpp>

#include "../mwphysics/collisiontype.hpp"
#include "../mwphysics/raycasting.hpp"

#include "cellstore.hpp"
#include "class.hpp"

namespace MWWorld
{
    namespace
    {
        constexpr float sReach = 40; // Metres; anything farther is as good as open

        struct Material
        {
            float mAbsorption;
            float mBrightness;
        };

        // By the names of the original interior models, which mods follow. Absorption includes what stands about.
        Material materialOf(std::string_view model)
        {
            const auto has = [&](auto... names) { return ((model.find(names) != std::string_view::npos) || ...); };
            if (has("cave", "rock", "mine", "kwama", "egg", "glacier", "_ic_"))
                return { 0.16f, 0.55f };
            if (has("dwrv", "dwe_"))
                return { 0.1f, 0.85f };
            if (has("velothi", "tomb", "strong", "dae", "imp", "sewer", "_v_", "stone", "vivec", "crypt", "ruin"))
                return { 0.12f, 0.65f };
            if (has("tent", "yurt", "ashl", "tapestry", "banner", "curtain"))
                return { 0.6f, 0.15f };
            if (has("com_", "nord", "shack", "wood", "ship", "cabin", "furn"))
                return { 0.28f, 0.35f };
            return { 0.22f, 0.45f }; // Plaster and clay: Hlaalu, Redoran, Telvanni
        }

        osg::Vec3f direction(std::size_t index)
        {
            if (index == 12)
                return osg::Vec3f(0, 0, 1);
            const bool wall = index < 8;
            const float angle = static_cast<float>(index) * osg::PIf / (wall ? 4 : 2) + (wall ? 0 : osg::PI_4f);
            const float up = wall ? 0.1f : 1.f;
            osg::Vec3f result(std::sin(angle), std::cos(angle), up);
            result.normalize();
            return result;
        }
    }

    void RoomProbe::cast(
        std::size_t index, const osg::Vec3f& listener, const MWPhysics::RayCastingInterface& physics)
    {
        const auto hit = physics.castRay(listener, listener + direction(index) * (sReach * Constants::UnitsPerMeter),
            MWPhysics::CollisionType_World | MWPhysics::CollisionType_Door | MWPhysics::CollisionType_HeightMap);
        if (!hit.mHit)
        {
            mWalls[index] = { sReach, 1, 0 };
            return;
        }
        Material material{ 0.16f, 0.55f };
        if (!hit.mHitObject.isEmpty())
            material = materialOf(Misc::StringUtils::lowerCase(hit.mHitObject.getClass().getModel(hit.mHitObject).value()));
        mWalls[index] = { (hit.mHitPos - listener).length() / Constants::UnitsPerMeter, material.mAbsorption,
            material.mBrightness };
    }

    MWSound::Room RoomProbe::update(
        const CellStore& cell, const osg::Vec3f& listener, const MWPhysics::RayCastingInterface& physics, float time)
    {
        // Through a door, or somewhere else at once: all of it anew. Else one ray at a time.
        if (mCell != &cell || (listener - mListener).length2() > 500 * 500 || time < mLastCast)
        {
            for (std::size_t i = 0; i < sCount; ++i)
                cast(i, listener, physics);
        }
        else if (time - mLastCast < 0.05f)
        {
            mListener = listener;
            return mRoom;
        }
        else
        {
            cast(mNext, listener, physics);
            mNext = (mNext + 1) % sCount;
        }
        mCell = &cell;
        mListener = listener;
        mLastCast = time;

        float distance = 0, absorption = 0, brightness = 0;
        for (const Wall& wall : mWalls)
        {
            distance += wall.mDistance;
            absorption += wall.mAbsorption;
            brightness += wall.mBrightness;
        }
        distance = std::max(distance / sCount, 1.f);
        absorption /= sCount;
        brightness /= sCount;
        // Sabine's formula: 0.161 s/m times volume over absorbing surface, a third of the distance to the walls.
        // In steps, so that the effect is not reloaded for nothing.
        const auto step = [](float value, float size) { return std::round(value / size) * size; };
        mRoom.mLevel = 1;
        mRoom.mDecay = step(std::clamp(0.161f / 3 * distance / absorption, 0.3f, 5.f), 0.1f);
        mRoom.mDistance = step(distance, 0.5f);
        mRoom.mBrightness = step(brightness, 0.05f);
        return mRoom;
    }
}
