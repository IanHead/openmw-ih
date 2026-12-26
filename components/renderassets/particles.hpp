#ifndef OPENMW_COMPONENTS_RENDERASSETS_PARTICLES_H
#define OPENMW_COMPONENTS_RENDERASSETS_PARTICLES_H

#include <components/render/backend.hpp>

#include <array>

#include <osg/Matrixd>
#include <osgParticle/ParticleSystem>

namespace RenderAssets
{
    struct ParticleOrder
    {
        std::vector<int> mIndices;
        std::vector<osg::Vec3> mCenters;
        double mLockWaitMs = 0;
    };
    // For fire and smoke whose shape the shader draws (fireandsmoke.glsl).
    // Smoke rises further and grows wider than the simulation takes it, and
    // each vertex gets its place in the cloud that rises with them.
    // How far the wind has blown. The game rolls its strength anew every frame;
    // smoke must be told of a calm wind, and only of what blew since it left.
    class WindPath
    {
    public:
        // strength: 0 to 1, as the game has it now.
        void advance(double time, double strength);
        double strength() const { return mStrength; }
        // The way within the last so many seconds, for a full wind one each.
        double blown(double seconds) const;

    private:
        struct Entry
        {
            double mTime = 0, mWay = 0;
        };
        double mStrength = 0;
        Entry mNow;
        std::array<Entry, 48> mPast{};
        std::size_t mCount = 0;
    };

    struct Plume
    {
        osg::Vec3d mRisen;
        double mTime = -1;
        bool mGrow = false;
        // Where the wind blows, in view space; its length the speed, 0 to 1.
        osg::Vec3d mWind;
        const WindPath* mWindPath = nullptr; // The same wind over time; none indoors.
        // Up in the world, in view space.
        osg::Vec3d mUp;
        // Embers: they dance on the hot air and cool as they rise.
        bool mEmbers = false;
        // An atronach's: not clouds of glowing balls but small flames on its
        // skin, cold breath that sinks, sparks that crawl over stone.
        enum class Body
        {
            None,
            Fire,
            Frost,
            Storm
        };
        Body mBody = Body::None;
        // Fires: the few flames of the game tell where one burns, how wide
        // and how high; one steady fire is drawn there. In model space.
        bool mFire = false;
        bool mThread = false; // Smoke rises from candles.
        // Glowing vapour that streams out of a vent, as from the censers of
        // Daedric shrines: mWay is its speed there, mDrift what bends its way.
        bool mFume = false;
        bool mBurning = false;
        bool mPlaced = false; // Smoke: its emitter has told where it leaves.
        osg::Vec3d mBase, mWay, mDrift;
        double mSettled = 0; // Seconds since it was last carried about.
        double mRadius = 0, mHeight = 0, mPhase = 0;
        // How far the pattern of level cuts has come, seen along its way.
        double mCutPhase = 0;
        // Out: half the width of the fire as drawn. In, for smoke: that of the
        // fire it rises from, or 0. In model space.
        double mHalf = 0, mOverFire = 0;
        // How hard the wind blew as the smoke now at each height left; it
        // travels up with it. mCarried: how far to the next entry; mWave: how
        // far the bends of the plume have risen, in plumes.
        std::array<float, 34> mGusts{};
        double mCarried = -1, mWave = 0;
        osg::Vec3d mFireBase; // Where that fire burns.
        // From the space of the particles to the world.
        osg::Matrixd mWorldFromModel;
        // One that is or was carried about, as a torch in a hand: mSeat is its
        // place in the space of its emitter, mPace how fast that moves, mTrail
        // where it was in the world, trailStep seconds apart.
        static constexpr double trailStep = 0.05;
        bool mHeld = false;
        double mPace = 0, mTrailed = 0, mTracked = -1;
        // Of a stream of vapour: how long it lives, its size, how much of it
        // there is, the puffs so far and how far its pattern has run.
        double mLife = 0, mWidth = 0, mAlive = 0, mPuffs = 0;
        osg::Vec3d mStreamed;
        // mShed: how many places that trail has held so far.
        osg::Vec3d mSeat, mLastAt, mTrailNow;
        std::uint32_t mShed = 0;
        std::array<osg::Vec3d, 50> mTrail{};
        osg::Vec4f mColor;
    };
    // Reuses storage and topology; positions are emitted in view space so each
    // camera gets its own billboard orientation, including reflected views.
    std::uint32_t importParticles(const osgParticle::ParticleSystem& source, const osg::Matrixd& viewFromModel,
        std::vector<Render::Vertex>& vertices, std::vector<std::uint32_t>& indices, ParticleOrder& scratch,
        Plume* plume = nullptr, double time = 0);
}

#endif
