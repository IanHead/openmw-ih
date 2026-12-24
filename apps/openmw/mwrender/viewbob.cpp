#include "viewbob.hpp"

#include <algorithm>
#include <cmath>

#include <osg/Math>

#include <components/settings/values.hpp>

namespace MWRender
{
    namespace
    {
        constexpr float sSlowest = 10;
    }

    void ViewBob::footfall(bool left, const Walk& walk)
    {
        if (!walk.mOnGround || walk.mSpeed < sSlowest)
            return;
        // The rhythm of the animation itself, evened out.
        if (mSinceFootfall > 0.15f && mSinceFootfall < 1.2f)
            mStepInterval = std::clamp(mStepInterval + (mSinceFootfall - mStepInterval) * 0.5f, 0.2f, 1.2f);
        mSinceFootfall = 0;
        mPhase = left ? 0.f : osg::PIf;
    }

    void ViewBob::reset()
    {
        mWeight = 0;
        mHeight = 0;
        mTurn = {};
    }

    void ViewBob::update(float duration, const Walk& walk)
    {
        if (duration <= 0)
            return;
        const auto& settings = Settings::camera();
        mSinceFootfall = std::min(mSinceFootfall + duration, 1e6f);
        // Gently up to speed, but quickly to rest: no long tail.
        mSpeed += std::clamp(walk.mSpeed - mSpeed, -1500 * duration, 300 * duration);
        const bool walking = walk.mOnGround && mSpeed > sSlowest;
        mWeight = walking ? std::min(1.f, mWeight + 5 * duration) : std::max(0.f, mWeight - 8 * duration);

        // Without footfalls, or until the next: as fast as the speed suggests, softened for the very fast.
        constexpr float stepLength = 90;
        const float steps = mSpeed / (1 + mSpeed / 500) / stepLength;
        float interval = std::clamp(1 / std::max(steps, 0.001f), 0.2f, 1.2f);
        if (mSinceFootfall < 2.5f * interval)
            interval = mStepInterval;
        mPhase = std::fmod(mPhase + osg::PIf / interval * duration, 2 * osg::PIf);

        const float weight = settings.mViewBob * mWeight * std::clamp(mSpeed / 250, 0.f, 1.f)
            * (walk.mSneaking ? settings.mViewBobSneaking.get() : 1.f);
        const float height = -0.5f * settings.mViewBobHeight * weight * std::cos(2 * mPhase);
        // Camera counts its angles the other way round from those of objects.
        const osg::Vec3f turn(-osg::DegreesToRadians(settings.mViewBobPitch.get()) * weight * std::sin(2 * mPhase),
            -osg::DegreesToRadians(settings.mViewBobRoll.get()) * weight * std::sin(mPhase),
            -osg::DegreesToRadians(settings.mViewBobYaw.get()) * weight * std::sin(mPhase));

        // Hides the small corrections at each footfall.
        const float smoothing = walking ? settings.mViewBobSmoothing.get() : std::min(settings.mViewBobSmoothing.get(), 0.05f);
        const float share = 1 - std::exp(-duration / std::max(smoothing, 0.001f));
        mHeight += (height - mHeight) * share;
        mTurn += (turn - mTurn) * share;
    }
}
