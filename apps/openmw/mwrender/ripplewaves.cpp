#include "ripplewaves.hpp"

#include <algorithm>
#include <cmath>

namespace MWRender
{
    std::shared_ptr<const Render::RippleFrame> RippleWaves::sCurrent;

    RippleWaves::~RippleWaves()
    {
        sCurrent.reset();
    }

    void RippleWaves::emit(const osg::Vec3f& position, float radius)
    {
        const osg::Vec3f source(position.x(), position.y(), radius);
        // Frames may be shorter than the simulation's steps.
        for (osg::Vec3f& other : mSources)
            if ((other - source).length2() < 4)
            {
                other = source;
                return;
            }
        mSources.push_back(source);
    }

    void RippleWaves::update(float dt, const osg::Vec3f& player)
    {
        // The waves die away in less.
        constexpr double quietAfter = 6;
        constexpr double stepsPerSecond = 60;
        constexpr double texel = Render::RippleFrame::TexelSize;
        constexpr double half = Render::RippleFrame::Size / 2;

        const auto away = [&](const osg::Vec3f& source) {
            return std::hypot(source.x() - player.x(), source.y() - player.y());
        };
        std::erase_if(mSources, [&](const osg::Vec3f& source) { return away(source) > half * texel; });
        mQuiet = mSources.empty() ? mQuiet + dt : 0;
        if (mQuiet > quietAfter || (!sCurrent && mSources.empty()))
        {
            clear();
            return;
        }

        mRemainder += dt * stepsPerSecond;
        const double steps = std::floor(mRemainder);
        if (steps < 1 && sCurrent)
            return;
        mRemainder -= steps;
        mSteps += static_cast<std::uint64_t>(steps);
        mSeconds = std::fmod(mSeconds + steps / stepsPerSecond, 1000.0);

        auto frame = std::make_shared<Render::RippleFrame>();
        frame->mSerial = mSerial;
        frame->mSteps = mSteps;
        frame->mSeconds = static_cast<float>(mSeconds);
        frame->mCentre = { static_cast<std::int64_t>(std::floor(player.x() / texel)),
            static_cast<std::int64_t>(std::floor(player.y() / texel)) };
        std::sort(mSources.begin(), mSources.end(),
            [&](const osg::Vec3f& left, const osg::Vec3f& right) { return away(left) < away(right); });
        for (const osg::Vec3f& source : mSources)
        {
            if (frame->mSourceCount == frame->mSources.size())
                break;
            frame->mRadius = static_cast<float>(source.z() / texel);
            frame->mSources[frame->mSourceCount++]
                = { static_cast<float>(source.x() / texel - static_cast<double>(frame->mCentre[0]) + half),
                      static_cast<float>(source.y() / texel - static_cast<double>(frame->mCentre[1]) + half) };
        }
        mSources.clear();
        sCurrent = std::move(frame);
    }

    void RippleWaves::clear()
    {
        ++mSerial;
        mSources.clear();
        mRemainder = 0;
        mQuiet = 0;
        sCurrent.reset();
    }
}
