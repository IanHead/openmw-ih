#ifndef OPENMW_COMPONENTS_SCENEUTIL_SPELLVOLUME_H
#define OPENMW_COMPONENTS_SCENEUTIL_SPELLVOLUME_H

#include <array>
#include <atomic>
#include <optional>
#include <string_view>

#include <osg/Geometry>

namespace SceneUtil
{
    /// A box in which a shader draws a whole spell effect (spell.glsl): what it is and when it began. Its space is that
    /// of the effect, which fills the sphere of radius 1; bolts fly along +y.
    class SpellVolume : public osg::Geometry
    {
    public:
        enum class School : unsigned
        {
            Fire,
            Frost,
            Shock,
            Poison,
            Restoration,
            Conjuration,
            Mysticism,
            Illusion,
            Drain
        };

        enum class Phase : unsigned
        {
            Cast,
            Hit,
            Area,
            Bolt,
            Shield
        };

        struct Look
        {
            School mSchool = School::Mysticism;
            Phase mPhase = Phase::Hit;
            std::array<float, 3> mHue{ 1, 1, 1 };
        };

        /// The look that takes the place of one of the game's own spell models; none for any other model.
        static std::optional<Look> lookOf(std::string_view model);

        /// \param duration in seconds; 0 for one that lasts.
        /// \param strength how much of it shows.
        SpellVolume(const Look& look, double duration, float strength = 1.f);

        const Look& getLook() const { return mLook; }
        double getDuration() const { return mDuration; }
        float getStrength() const { return mStrength; }
        /// Simulation time of its first update; negative before that.
        double getStart() const { return mStart.load(std::memory_order_relaxed); }
        void setStart(double time) { mStart.store(time, std::memory_order_relaxed); }

    private:
        Look mLook;
        double mDuration;
        float mStrength;
        std::atomic<double> mStart{ -1 };
    };
}

#endif
