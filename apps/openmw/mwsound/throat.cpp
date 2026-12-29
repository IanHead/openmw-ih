#include "throat.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace MWSound
{
    namespace
    {
        constexpr float sPi = std::numbers::pi_v<float>;
        constexpr float sLowest = 60, sHighest = 340;
        // What a creaking voice does in a second.
        constexpr float sFryRate = 55;
    }

    Throat::Throat(const ThroatSettings& settings, float rate, float usual)
        : mSettings(settings)
        , mRate(rate)
        , mHop(static_cast<std::size_t>(rate / 100))
        , mWindow(static_cast<std::size_t>(rate / 20))
    {
        if (usual > 0)
        {
            mPitchCount = 50;
            mPitchSum = usual * mPitchCount;
            mLastPitch = usual;
        }
    }

    float Throat::noise()
    {
        mNoise = mNoise * 1664525u + 1013904223u;
        return static_cast<float>(static_cast<std::int32_t>(mNoise)) / 2147483648.f;
    }

    void Throat::add(std::span<const float> in, std::vector<float>& out)
    {
        mIn.insert(mIn.end(), in.begin(), in.end());
        process(out, false);
    }

    void Throat::finish(std::vector<float>& out)
    {
        const std::size_t length = mIn.size();
        mIn.resize(length + 4 * mWindow, 0.f);
        process(out, true);
        // Without the silence that was added.
        const std::size_t extra = mDone > length ? mDone - length : 0;
        out.resize(out.size() - std::min(extra, out.size()));
    }

    void Throat::listen()
    {
        const float a = 1 - std::exp(-2 * sPi * 900 / mRate);
        for (std::size_t i = mLow.size(); i < mIn.size(); ++i)
        {
            mLow1 += (mIn[i] - mLow1) * a;
            mLow2 += (mLow1 - mLow2) * a;
            mLow.push_back(mLow2);
        }
        // Autocorrelation of the lower part, at half the rate.
        const std::size_t count = mWindow / 2;
        const auto shortest = static_cast<std::size_t>(mRate / 2 / sHighest);
        const auto longest = static_cast<std::size_t>(mRate / 2 / sLowest);
        std::vector<float> part(count), like(longest + 2);
        while (mPitch.size() * mHop + mWindow <= mIn.size())
        {
            const float* const from = mLow.data() + mPitch.size() * mHop;
            float mean = 0;
            for (std::size_t i = 0; i < count; ++i)
                mean += part[i] = from[2 * i];
            mean /= count;
            float power = 0;
            for (float& value : part)
            {
                value -= mean;
                power += value * value;
            }
            float best = 0;
            std::size_t found = 0;
            for (std::size_t lag = shortest - 1; lag <= longest + 1; ++lag)
            {
                float sum = 0;
                for (std::size_t i = 0; i + lag < count; ++i)
                    sum += part[i] * part[i + lag];
                like[lag] = sum * count / (count - lag * 0.6f);
            }
            for (std::size_t lag = shortest; lag <= longest; ++lag)
                if (like[lag] > best && like[lag] >= like[lag - 1] && like[lag] >= like[lag + 1])
                {
                    // Twice the period fits as well; it has to be clearly better to count.
                    if (found == 0 || like[lag] > best * 1.08f)
                    {
                        best = like[lag];
                        found = lag;
                    }
                }
            const bool voiced = found != 0 && power / count > 1e-5f && best > 0.45f * power;
            if (voiced)
            {
                const float left = like[found - 1], right = like[found + 1], bend = left - 2 * like[found] + right;
                const float exact = found + (bend < 0 ? 0.5f * (left - right) / bend : 0.f);
                mLastPitch = std::clamp(mRate / 2 / exact, sLowest, sHighest);
                mPitchSum += mLastPitch;
                ++mPitchCount;
            }
            mPitch.push_back(mLastPitch);
            mVoiced.push_back(voiced ? 1.f : 0.f);
        }
    }

    float Throat::pitchAt(double at) const
    {
        const auto hop = static_cast<std::ptrdiff_t>((at - mWindow / 2.0) / mHop + 0.5);
        std::array<float, 5> near;
        for (std::ptrdiff_t i = 0; i < 5; ++i)
            near[i] = mPitch[std::clamp<std::ptrdiff_t>(hop + i - 2, 0, mPitch.size() - 1)];
        std::nth_element(near.begin(), near.begin() + 2, near.end());
        return near[2];
    }

    float Throat::sampleAt(double at) const
    {
        const double whole = std::floor(at);
        const auto i = static_cast<std::ptrdiff_t>(whole);
        const auto get = [&](std::ptrdiff_t j) {
            return j < 0 || j >= static_cast<std::ptrdiff_t>(mIn.size()) ? 0.f : mIn[j];
        };
        const auto part = static_cast<float>(at - whole);
        const float a = get(i - 1), b = get(i), c = get(i + 1), d = get(i + 2);
        // A curve through the four of them. A straight line would take the high notes away.
        return b + 0.5f * part * (c - a + part * (2 * a - 5 * b + 4 * c - d + part * (3 * (b - c) + d - a)));
    }

    float Throat::changeOf(float pitch) const
    {
        if (mSettings.mMelody == 1 || mPitchCount == 0)
            return mSettings.mPitch;
        // Away from the usual pitch of the line so far, once that is known. Low voices are the flat ones.
        const auto usual = static_cast<float>(mPitchSum / mPitchCount);
        const float sure = std::min(1.f, static_cast<float>(mPitchCount) / 15);
        const float times = 1 + (mSettings.mMelody * std::clamp(1 + (170 - usual) / 110, 1.f, 1.85f) - 1) * sure;
        // Not more than about 8 semitones, however wrong a pitch was heard.
        constexpr float most = 0.65f;
        const float away = std::log2(pitch / usual);
        return mSettings.mPitch * std::exp2(most * std::tanh(times * away / most) - away);
    }

    void Throat::findPulses(std::size_t end)
    {
        double up = 0, down = 0;
        for (const float value : mLow)
            (value > 0 ? up : down) += static_cast<double>(value) * value * std::abs(value);
        const float sign = up >= down ? 1.f : -1.f;
        const auto highest = [&](std::size_t from, std::size_t to, float middle, float width) {
            std::size_t best = from;
            float most = -1e9f;
            for (std::size_t i = from; i < to; ++i)
            {
                const float value = mLow[i] * sign, weight = 1 - 0.3f * std::abs(i - middle) / width;
                const float score = value > 0 ? value * weight : value;
                if (score > most)
                {
                    most = score;
                    best = i;
                }
            }
            return best;
        };
        if (mPulses.empty())
            mPulses.push_back(highest(0, static_cast<std::size_t>(mRate / 50), mRate / 100, mRate / 100));
        while (true)
        {
            const float period = mRate / pitchAt(static_cast<double>(mPulses.back()));
            const auto from = mPulses.back() + static_cast<std::size_t>(0.75f * period);
            const auto to = mPulses.back() + static_cast<std::size_t>(1.3f * period);
            if (to >= end)
                return;
            mPulses.push_back(highest(from, to, (from + to) / 2.f, (to - from) / 2.f));
        }
    }

    void Throat::placePulses(std::size_t end)
    {
        if (mPulses.size() < 2)
            return;
        mBase.resize(mIn.size() + mWindow, 0.f);
        mFryOut.resize(mIn.size() + mWindow, 0.f);
        const auto nearest = [&](double at) {
            const auto next = std::lower_bound(mPulses.begin(), mPulses.end(), static_cast<std::size_t>(at));
            if (next == mPulses.begin())
                return *next;
            if (next == mPulses.end() || at - *(next - 1) < *next - at)
                return *(next - 1);
            return *next;
        };
        const auto limit = static_cast<double>(std::min(end, mPulses.back()));
        const bool shifted = mSettings.isShifted();
        // A pulse that is played faster has higher resonances. It must not reach into the pulses beside it then.
        const float formant = mSettings.mFormant, shorter = 1 / std::max(1.f, formant);
        const auto read = [&](std::size_t pulse, std::ptrdiff_t i) {
            if (formant != 1)
                return sampleAt(static_cast<double>(pulse) + static_cast<double>(i) * formant);
            const std::ptrdiff_t source = static_cast<std::ptrdiff_t>(pulse) + i;
            return source < 0 || source >= static_cast<std::ptrdiff_t>(mIn.size()) ? 0.f : mIn[source];
        };
        for (; shifted && mNextBase < limit;)
        {
            const std::size_t pulse = nearest(mNextBase);
            const float period = mRate / pitchAt(static_cast<double>(pulse));
            const auto half = static_cast<std::ptrdiff_t>(period * shorter);
            const float gain = mWeak ? 1 - mSettings.mGrowl * (0.85f + 0.15f * noise()) : 1.f;
            const auto to = static_cast<std::ptrdiff_t>(mNextBase);
            for (std::ptrdiff_t i = -half; i < half; ++i)
            {
                if (to + i < 0)
                    continue;
                mBase[to + i] += read(pulse, i) * gain * (0.5f + 0.5f * std::cos(sPi * i / half));
            }
            mWeak = !mWeak;
            mNextBase += period / changeOf(mRate / period) * (1 + 0.03f * mSettings.mGrowl * noise());
        }
        for (; mSettings.mFry > 0 && mNextFry < limit;)
        {
            const std::size_t pulse = nearest(mNextFry);
            const float pitch = pitchAt(static_cast<double>(pulse)), period = mRate / pitch, length = period * shorter;
            const auto rise = static_cast<std::ptrdiff_t>(0.3f * length),
                       fall = static_cast<std::ptrdiff_t>(0.95f * length);
            const auto flat = static_cast<std::ptrdiff_t>(0.52f * length);
            const float gain = 1 + 0.2f * noise();
            const auto to = static_cast<std::ptrdiff_t>(mNextFry);
            for (std::ptrdiff_t i = -rise; i < fall; ++i)
            {
                if (to + i < 0)
                    continue;
                const float shape = i < 0 ? 0.5f + 0.5f * std::cos(sPi * i / rise)
                    : i < flat            ? 1.f
                                          : 0.5f + 0.5f * std::cos(sPi * (i - flat) / (fall - flat));
                mFryOut[to + i] += read(pulse, i) * gain * shape;
            }
            const float times = std::max(2.f, std::round(pitch * changeOf(pitch) / sFryRate));
            mNextFry += times * period / changeOf(pitch) * (1 + 0.2f * noise());
        }
    }

    void Throat::process(std::vector<float>& out, bool last)
    {
        listen();
        // Everything below needs the hops around it.
        const std::size_t known = mPitch.size() < 4 ? 0 : (mPitch.size() - 3) * mHop + mWindow / 2;
        if (known <= mWindow)
            return;
        findPulses(known);
        placePulses(known);

        // A pulse that comes later still reaches back by up to its period.
        const auto reach = static_cast<double>(mRate / sLowest);
        double ready = static_cast<double>(known) - mHop;
        const bool shifted = mSettings.isShifted();
        if (shifted)
            ready = std::min(ready, mNextBase - reach);
        if (mSettings.mFry > 0)
            ready = std::min(ready, mNextFry - reach);
        const std::size_t end = ready > 0 ? std::min(static_cast<std::size_t>(ready), mIn.size()) : 0;

        const float usual = mPitchCount > 0 ? static_cast<float>(mPitchSum / mPitchCount) : 110.f;
        const float fry = mSettings.mFry <= 0
            ? 0.f
            : std::clamp(mSettings.mFry * std::clamp(0.5f + (usual - 79) / 40 * 0.25f, 0.4f, 0.8f), 0.f, 0.95f);
        const float follow = 1 - std::exp(-1 / (0.02f * mRate));
        for (; mDone < end; ++mDone)
        {
            const std::size_t i = mDone;
            const float in = mIn[i], base = shifted && i < mBase.size() ? mBase[i] : in;
            const float creak = i < mFryOut.size() ? mFryOut[i] : 0.f;
            mPowerIn += (in * in - mPowerIn) * follow;
            mPowerBase += (base * base - mPowerBase) * follow;
            mPowerFry += (creak * creak - mPowerFry) * follow;
            const auto level = [&](float power) { return std::min(std::sqrt((mPowerIn + 1e-9f) / (power + 1e-9f)), 2.2f); };

            const float at = std::max(0.f, (static_cast<float>(i) - mWindow / 2.f) / mHop);
            const auto hop = std::min(static_cast<std::size_t>(at), mVoiced.size() - 2);
            const auto around = [&](std::size_t h) {
                return (mVoiced[h == 0 ? 0 : h - 1] + mVoiced[h] + mVoiced[std::min(h + 1, mVoiced.size() - 1)]) / 3;
            };
            const float part = std::min(1.f, at - hop);
            const float voiced = around(hop) * (1 - part) + around(hop + 1) * part;

            const float changed = base * (shifted ? level(mPowerBase) : 1.f) * (1 - fry)
                + (fry > 0 ? creak * level(mPowerFry) * fry : 0.f);
            out.push_back(in + (changed - in) * voiced);
        }
        if (last)
            for (; mDone < mIn.size(); ++mDone)
                out.push_back(mIn[mDone]);
    }
}
