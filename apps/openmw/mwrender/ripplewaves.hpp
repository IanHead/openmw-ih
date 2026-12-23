#ifndef OPENMW_MWRENDER_RIPPLEWAVES_H
#define OPENMW_MWRENDER_RIPPLEWAVES_H

#include <cstdint>
#include <memory>
#include <vector>

#include <osg/Vec3f>

#include <components/render/backend.hpp>

namespace MWRender
{
    /// What disturbs the water around the player, for the Vulkan renderer's wave simulation (ripples.comp).
    class RippleWaves
    {
    public:
        ~RippleWaves();

        void emit(const osg::Vec3f& position, float radius);

        /// @param dt simulation time since the last frame, 0 while paused
        void update(float dt, const osg::Vec3f& player);

        /// Makes the water still.
        void clear();

        /// This frame's; null while the water is still.
        static const std::shared_ptr<const Render::RippleFrame>& current() { return sCurrent; }

    private:
        static std::shared_ptr<const Render::RippleFrame> sCurrent;

        std::vector<osg::Vec3f> mSources; // z: radius
        double mRemainder = 0;
        double mSeconds = 0;
        double mQuiet = 0; // seconds since the last source
        std::uint64_t mSteps = 0;
        std::uint64_t mSerial = 0;
    };
}

#endif
