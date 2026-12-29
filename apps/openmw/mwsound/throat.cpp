#include "throat.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>

namespace MWSound
{
    namespace
    {
        constexpr float sPi = std::numbers::pi_v<float>;
        constexpr float sLowest = 60, sHighest = 420;
        // What a creaking voice does in a second.
        constexpr float sFryRate = 55;
        // A throat that tightens for a higher note is shorter too.
        constexpr float sFollow = 0.2f;
        // Hops on both sides that the pitch is smoothed over.
        constexpr std::ptrdiff_t sSmooth = 5;
    }

    Throat::Throat(const ThroatSettings& settings, float rate, float usual)
        : mSettings(settings)
        , mRate(rate)
        , mHop(static_cast<std::size_t>(rate / 200))
        , mWindow(static_cast<std::size_t>(rate / 25))
        , mUsual(usual)
    {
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
        process(out, true);
    }

    void Throat::listen(bool last)
    {
        const float a = 1 - std::exp(-2 * sPi * 1000 / mRate);
        for (std::size_t i = mLow.size(); i < mIn.size(); ++i)
        {
            mLow1 += (mIn[i] - mLow1) * a;
            mLow2 += (mLow1 - mLow2) * a;
            mLow.push_back(mLow2);
        }
        // How well the lower part fits itself one period later, at half the rate. The middle of both pieces is at the
        // hop, so that long periods are not heard late.
        const std::size_t count = mWindow / 2;
        const auto shortest = static_cast<std::size_t>(mRate / 2 / sHighest);
        const auto longest = static_cast<std::size_t>(mRate / 2 / sLowest);
        const std::size_t around = mWindow / 2 + longest;
        const auto get = [&](std::ptrdiff_t i) {
            return i < 0 || i >= static_cast<std::ptrdiff_t>(mLow.size()) ? 0.f : mLow[i];
        };
        std::vector<float> part(count + longest + 2), like(longest + 2);
        while (mPitch.size() * mHop + (last ? 0 : around) < mIn.size())
        {
            const auto center = static_cast<std::ptrdiff_t>(mPitch.size() * mHop);
            float best = 0;
            std::size_t found = 0;
            const std::ptrdiff_t start = center - static_cast<std::ptrdiff_t>(around);
            float mean = 0;
            for (std::size_t i = 0; i < part.size(); ++i)
                mean += part[i] = get(start + 2 * static_cast<std::ptrdiff_t>(i));
            mean /= static_cast<float>(part.size());
            for (float& value : part)
                value -= mean;
            float loudest = 0;
            for (std::size_t lag = shortest - 1; lag <= longest + 1; ++lag)
            {
                const std::size_t from = (longest + 1 - lag) / 2;
                float sum = 0, one = 0, two = 0;
                for (std::size_t i = from; i < from + count; ++i)
                {
                    sum += part[i] * part[i + lag];
                    one += part[i] * part[i];
                    two += part[i + lag] * part[i + lag];
                }
                like[lag] = sum / std::sqrt(one * two + 1e-9f);
                loudest = std::max(loudest, one);
            }
            for (std::size_t lag = shortest; lag <= longest; ++lag)
            {
                if (like[lag] < like[lag - 1] || like[lag] < like[lag + 1])
                    continue;
                // Twice the period fits as well, and no voice jumps far in a hundredth of a second.
                const float pitch = mRate / 2 / static_cast<float>(lag);
                float score = like[lag] - 0.04f * static_cast<float>(lag) / static_cast<float>(longest);
                if (mLastPitch > 0)
                    score -= std::min(0.35f * std::abs(std::log2(pitch / mLastPitch)), 0.3f);
                if (score > best)
                {
                    best = score;
                    found = lag;
                }
            }
            const float needed = mLastPitch > 0 ? 0.5f : 0.65f;
            float pitch = 0;
            if (found != 0 && like[found] > needed && loudest / static_cast<float>(count) > 1e-5f)
            {
                const float left = like[found - 1], right = like[found + 1], bend = left - 2 * like[found] + right;
                pitch = mRate / 2 / (static_cast<float>(found) + (bend < 0 ? 0.5f * (left - right) / bend : 0.f));
            }
            mLastPitch = pitch;
            mPitch.push_back(pitch);
        }
    }

    void Throat::smooth(bool last)
    {
        const auto size = static_cast<std::ptrdiff_t>(mPitch.size());
        const std::ptrdiff_t end = last ? size : size - 2 * sSmooth;
        const float usual = std::log2(mUsual);
        for (auto i = static_cast<std::ptrdiff_t>(mSmooth.size()); i < end; ++i)
        {
            float sum = 0, weight = 0;
            for (std::ptrdiff_t j = std::max<std::ptrdiff_t>(0, i - 2 * sSmooth); j < std::min(size, i + 2 * sSmooth); ++j)
            {
                if (mPitch[j] <= 0)
                    continue;
                const float value = std::log2(mPitch[j]);
                // A pitch that was heard an octave off.
                if (std::abs(value - usual) > 1.2f)
                    continue;
                const float w = std::exp(-0.5f * static_cast<float>((i - j) * (i - j)) / (0.36f * sSmooth * sSmooth));
                sum += value * w;
                weight += w;
            }
            // Without a pitch around it, slowly back to the usual one.
            const float before = mSmooth.empty() ? usual : mSmooth.back();
            const float known = std::min(1.f, weight);
            mSmooth.push_back((weight > 0 ? sum / weight : 0.f) * known + (before + (usual - before) * 0.05f) * (1 - known));
        }
    }

    float Throat::smoothAt(double at) const
    {
        const double hop = std::clamp(at / static_cast<double>(mHop), 0.0, static_cast<double>(mSmooth.size() - 1));
        const auto i = static_cast<std::size_t>(hop);
        const std::size_t next = std::min(i + 1, mSmooth.size() - 1);
        return mSmooth[i] + (mSmooth[next] - mSmooth[i]) * static_cast<float>(hop - static_cast<double>(i));
    }

    float Throat::sampleAt(double at) const
    {
        const double whole = std::floor(at);
        const auto i = static_cast<std::ptrdiff_t>(whole);
        const auto get = [&](std::ptrdiff_t j) {
            return j < 0 || j >= static_cast<std::ptrdiff_t>(mIn.size()) ? 0.f : mIn[j];
        };
        const auto part = static_cast<float>(at - whole);
        const float b = get(i);
        if (part == 0)
            return b;
        const float a = get(i - 1), c = get(i + 1), d = get(i + 2);
        // A curve through the four of them. A straight line would take the high notes away.
        return b + 0.5f * part * (c - a + part * (2 * a - 5 * b + 4 * c - d + part * (3 * (b - c) + d - a)));
    }

    float Throat::changeOf(float smooth) const
    {
        if (mSettings.mMelody == 1)
            return mSettings.mPitch * mSettings.mLift;
        // Away from the usual pitch. Low voices are the flat ones.
        const float times = mSettings.mMelody <= 1
            ? mSettings.mMelody
            : std::min(1 + (mSettings.mMelody - 1) * std::clamp(1 + (170 - mUsual) / 110, 1.f, 1.85f), 2.9f);
        // Not more than about 8 semitones, however wrong a pitch was heard.
        constexpr float most = 0.65f;
        const float away = smooth - std::log2(mUsual);
        return mSettings.mPitch * mSettings.mLift * std::exp2(most * std::tanh(times * away / most) - away);
    }

    double Throat::sourceAt(double out) const
    {
        const auto next = std::lower_bound(
            mMap.begin(), mMap.end(), out, [](const Point& point, double value) { return point.mOut < value; });
        if (next == mMap.end())
            return mSource + (out - mNextBase) * mSettings.mSpeed;
        if (next == mMap.begin())
            return next->mIn;
        const Point& before = *(next - 1);
        return before.mIn + (next->mIn - before.mIn) * (out - before.mOut) / std::max(next->mOut - before.mOut, 1e-6);
    }

    float Throat::weaknessOf(const Mark& mark, float period)
    {
        const auto half = static_cast<std::size_t>(period);
        const std::size_t end = std::min(mark.mAt + half, mLow.size());
        float sum = 0;
        std::size_t count = 0;
        for (std::size_t i = mark.mAt > half ? mark.mAt - half : 0; i < end; ++i, ++count)
            sum += mLow[i] * mLow[i];
        const float force = std::sqrt(sum / static_cast<float>(std::max<std::size_t>(count, 1)));
        const float time = period / mRate;
        if (mUsualForce == 0)
            mUsualForce = force;
        mForce += (force - mForce) * std::min(time / 0.03f, 1.f);
        mUsualForce += (force - mUsualForce) * std::min(time / 0.6f, 1.f);
        return std::clamp(1.6f - 0.8f * mForce / std::max(mUsualForce, 1e-4f), 0.4f, 1.4f);
    }

    float Throat::stressAt(double at) const
    {
        float result = 0;
        for (const Stress& stress : mStresses)
        {
            const double away = std::abs(at - stress.mAt) / stress.mWidth;
            if (away < 1)
                result = std::max(result, stress.mStrength * (0.5f + 0.5f * std::cos(sPi * static_cast<float>(away))));
        }
        return result;
    }

    void Throat::findStresses(std::size_t begin, std::size_t end)
    {
        // Loud and high, for as long as a syllable.
        const auto smooth = [&](std::size_t at) {
            float sum = 0, weight = 0;
            for (int k = -7; k <= 7; ++k)
            {
                const auto i = static_cast<std::ptrdiff_t>(at) + k;
                if (i < static_cast<std::ptrdiff_t>(begin) || i >= static_cast<std::ptrdiff_t>(end))
                    continue;
                const float w = 8.f - static_cast<float>(std::abs(k));
                sum += mLoud[i] * w;
                weight += w;
            }
            return sum / std::max(weight, 1.f);
        };
        std::vector<float> loud;
        for (std::size_t i = begin; i < end; ++i)
            loud.push_back(smooth(i));
        struct Peak
        {
            std::size_t mAt;
            float mScore;
        };
        std::vector<Peak> peaks;
        for (std::size_t i = 1; i + 1 < loud.size(); ++i)
        {
            const std::size_t hop = begin + i;
            if (loud[i] < loud[i - 1] || loud[i] <= loud[i + 1] || mPitch[hop] <= 0 || hop >= mSmooth.size())
                continue;
            const float height = 12 * (mSmooth[hop] - std::log2(mUsual));
            peaks.push_back({ i, 20 * std::log10(std::max(loud[i], 1e-5f)) + std::clamp(height, -6.f, 6.f) });
        }
        if (peaks.empty())
            return;
        const auto add = [&](const Peak& peak, float strength) {
            std::size_t first = peak.mAt, last = peak.mAt;
            while (first > 0 && loud[first - 1] > 0.45f * loud[peak.mAt])
                --first;
            while (last + 1 < loud.size() && loud[last + 1] > 0.45f * loud[peak.mAt])
                ++last;
            const double width = std::clamp(0.6 * static_cast<double>(last - first), 16.0, 32.0); // 80 to 160 ms
            mStresses.push_back({ static_cast<double>((begin + peak.mAt) * mHop), width * static_cast<double>(mHop), strength });
        };
        const Peak best = *std::max_element(
            peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.mScore < b.mScore; });
        add(best, 1);
        // Another one that is nearly as strong, in a long phrase.
        const Peak* second = nullptr;
        for (const Peak& peak : peaks)
        {
            const std::size_t away = peak.mAt > best.mAt ? peak.mAt - best.mAt : best.mAt - peak.mAt;
            if (away > 140 && peak.mScore > best.mScore - 2 && (second == nullptr || peak.mScore > second->mScore))
                second = &peak;
        }
        if (second != nullptr)
            add(*second, 0.8f);
    }

    void Throat::planStresses(bool last)
    {
        constexpr std::size_t pause = 20, longest = 500;
        const std::size_t size = std::min(mSmooth.size(), last ? mSmooth.size() : mLow.size() / mHop);
        while (mLoud.size() < size)
        {
            const std::size_t middle = mLoud.size() * mHop;
            float sum = 0;
            for (std::size_t i = middle > 2 * mHop ? middle - 2 * mHop : 0; i < std::min(middle + 2 * mHop, mLow.size()); ++i)
                sum += mLow[i] * mLow[i];
            mLoud.push_back(std::sqrt(sum / static_cast<float>(4 * mHop)));
        }
        // Up to the next pause.
        float loudest = 0;
        std::size_t quiet = 0, spoken = 0;
        for (std::size_t i = mPlanned; i < mLoud.size(); ++i)
        {
            loudest = std::max(loudest, mLoud[i]);
            const bool silent = mLoud[i] < std::max(0.1f * loudest, 0.004f);
            quiet = silent ? quiet + 1 : 0;
            spoken += silent ? 0 : 1;
            if ((quiet >= pause && spoken > 30) || i - mPlanned >= longest)
            {
                findStresses(mPlanned, i + 1);
                mPlanned = i + 1;
                loudest = 0;
                quiet = spoken = 0;
            }
        }
        if (last)
        {
            if (spoken > 15)
                findStresses(mPlanned, mLoud.size());
            mPlanned = mLoud.size();
        }
    }

    void Throat::findMarks(std::size_t end)
    {
        const std::size_t step = mHop;
        const auto pitchAt = [&](std::size_t at) { return mPitch[std::min((at + mHop / 2) / mHop, mPitch.size() - 1)]; };
        const auto low = [&](std::ptrdiff_t i) {
            return i < 0 || i >= static_cast<std::ptrdiff_t>(mLow.size()) ? 0.f : mLow[i];
        };
        if (mMarks.empty())
            mMarks.push_back({ 0, false });
        while (true)
        {
            const Mark before = mMarks.back();
            const float pitch = pitchAt(before.mAt + step);
            if (pitch <= 0)
            {
                if (before.mAt + step >= end)
                    return;
                mMarks.push_back({ before.mAt + step, false });
                continue;
            }
            const float period = mRate / pitch;
            if (before.mAt + static_cast<std::size_t>(2.5f * period) >= end)
                return;
            if (!before.mVoiced)
            {
                // The middle of the strongest pulse that comes next.
                const std::size_t from = before.mAt + static_cast<std::size_t>(0.4f * period);
                std::size_t best = from;
                for (std::size_t i = from; i < from + static_cast<std::size_t>(period); ++i)
                    if (std::abs(low(i)) > std::abs(low(best)))
                        best = i;
                mMarks.push_back({ best, true });
                continue;
            }
            // Where the sound is most like the last pulse, and still on top of its own.
            const auto half = static_cast<std::ptrdiff_t>(0.6f * period);
            const auto last = static_cast<std::ptrdiff_t>(before.mAt);
            const auto from = last + static_cast<std::ptrdiff_t>(0.82f * period);
            const auto to = last + static_cast<std::ptrdiff_t>(1.2f * period);
            const float sign = low(last) < 0 ? -1.f : 1.f;
            float highest = 1e-6f;
            for (std::ptrdiff_t i = from; i <= to; ++i)
                highest = std::max(highest, low(i) * sign);
            float most = -1e9f;
            std::ptrdiff_t best = last + static_cast<std::ptrdiff_t>(period);
            for (std::ptrdiff_t i = from; i <= to; ++i)
            {
                float sum = 0, one = 0, two = 0;
                for (std::ptrdiff_t k = -half; k <= half; k += 2)
                {
                    const float x = low(last + k), y = low(i + k);
                    sum += x * y;
                    one += x * x;
                    two += y * y;
                }
                const float score = sum / std::sqrt(one * two + 1e-9f) + 0.25f * low(i) * sign / highest
                    - 0.3f * std::abs(static_cast<float>(i - last) / period - 1);
                if (score > most)
                {
                    most = score;
                    best = i;
                }
            }
            mMarks.push_back({ static_cast<std::size_t>(best), true });
        }
    }

    void Throat::placeGrains()
    {
        if (mMarks.size() < 3)
            return;
        const double speed = mSettings.mSpeed;
        double known = std::min(
            static_cast<double>(mMarks[mMarks.size() - 2].mAt), static_cast<double>((mSmooth.size() - 1) * mHop));
        if (mSettings.mHarsh > 0)
            known = std::min(known, static_cast<double>(mPlanned * mHop));
        const auto nearest = [&](double at) {
            const auto next = std::lower_bound(mMarks.begin() + 1, mMarks.end() - 1, at,
                [](const Mark& mark, double value) { return static_cast<double>(mark.mAt) < value; });
            std::size_t i = static_cast<std::size_t>(next - mMarks.begin());
            if (i >= mMarks.size() - 1)
                i = mMarks.size() - 2;
            if (i > 1 && at - static_cast<double>(mMarks[i - 1].mAt) < static_cast<double>(mMarks[i].mAt) - at)
                --i;
            return i;
        };
        const auto place = [&](std::vector<float>& to, double at, std::size_t mark, float formant, float gain,
                               float left, float right, float flat) {
            const auto middle = static_cast<double>(mMarks[mark].mAt);
            const double begin = std::ceil(at - left), end = at + right;
            for (double i = std::max(begin, static_cast<double>(mFirst)); i < end; ++i)
            {
                const auto away = static_cast<float>(i - at);
                const float width = away < 0 ? left : right;
                const float in = std::abs(away) / width;
                const float shape = in <= flat ? 1.f : 0.5f + 0.5f * std::cos(sPi * (in - flat) / (1 - flat));
                const std::size_t index = static_cast<std::size_t>(i) - mFirst;
                if (index >= to.size())
                    to.resize(index + 1, 0.f);
                to[index] += sampleAt(middle + static_cast<double>(away) * formant) * gain * shape;
            }
        };

        while (mSource < known)
        {
            const std::size_t i = nearest(mSource);
            const Mark& mark = mMarks[i];
            const auto left = static_cast<float>(mark.mAt - mMarks[i - 1].mAt);
            const auto right = static_cast<float>(mMarks[i + 1].mAt - mark.mAt);
            float change = 1, formant = mSettings.mFormant, stress = 0, rough = 0;
            if (mark.mVoiced)
            {
                change = changeOf(smoothAt(static_cast<double>(mark.mAt)));
                if (mSettings.mHarsh > 0)
                {
                    stress = stressAt(static_cast<double>(mark.mAt));
                    change *= std::exp2(stress * 1.5f / 12);
                }
                formant *= std::pow(change / mSettings.mPitch, sFollow);
            }
            // A pulse that is played faster has higher resonances. It must not reach into the pulses beside it then.
            const float narrow = 1 / std::max(1.f, formant);
            float gain = std::sqrt(1 / change);
            if (mark.mVoiced)
            {
                if (mWeak)
                    gain *= 1 - mSettings.mGrowl * (0.85f + 0.15f * noise());
                if (mSettings.mHarsh > 0)
                {
                    gain *= 1 + 0.25f * stress;
                    // Every second to fifth pulse is stronger, as in a rough voice (ANGUS, Gentilucci et al. 2018).
                    const int every = std::clamp(static_cast<int>(std::lround(mRate / right * change / 60)), 2, 5);
                    ++mPulse;
                    const float turn = static_cast<float>(mPulse % every) / static_cast<float>(every);
                    rough = gain * mSettings.mHarsh * stress * (std::cos(2 * sPi * turn) + 0.15f * noise());
                }
                mWeak = !mWeak;
            }
            // Pulses nearer to each other than they were overlap more than they should.
            const float reach = narrow * std::clamp(1.15f / change, 0.7f, 1.f);
            const float leftWidth = change > 1 ? left * reach : left * narrow;
            const float rightWidth = change > 1 ? right * reach : right * narrow;
            place(mBase, mNextBase, i, formant, gain, leftWidth, rightWidth, 0);
            if (rough != 0)
                place(mRough, mNextBase, i, formant, rough, leftWidth, rightWidth, 0);
            if (mSettings.mAir > 0 && mark.mVoiced)
            {
                // The same pulse again and again, either way up, is a whisper of the same sound. It comes in puffs with
                // the pulses: steady noise is heard as something beside the voice (Hermes 1991).
                constexpr int count = 5;
                const float air = mSettings.mAir * weaknessOf(mark, right) / std::sqrt(count * 0.5f);
                for (int k = 0; k < count; ++k)
                    place(mWhisper, mNextBase + 0.22 * noise() * right / change, i, formant,
                        noise() < 0 ? -air : air, 0.35f * left * narrow, 0.35f * right * narrow, 0);
            }
            const double step = right / change * (1 + 0.03f * mSettings.mGrowl * noise());
            mMap.push_back({ mNextBase, mSource });
            mNextBase += step;
            // A stressed syllable is longer too.
            mSource += step * speed * (1 - 0.18 * stress);
        }
        for (; mSettings.mFry > 0 && mNextFry < mNextBase;)
        {
            const std::size_t i = nearest(sourceAt(mNextFry));
            const Mark& mark = mMarks[i];
            if (!mark.mVoiced)
            {
                mNextFry += static_cast<double>(mHop);
                continue;
            }
            const auto period = static_cast<float>(mMarks[i + 1].mAt - mark.mAt);
            const float change = changeOf(smoothAt(static_cast<double>(mark.mAt)));
            const float formant = mSettings.mFormant * std::pow(change / mSettings.mPitch, sFollow);
            const float length = period / std::max(1.f, formant);
            place(mCreak, mNextFry, i, formant, 1 + 0.2f * noise(), 0.3f * length, 0.95f * length, 0.4f);
            const float times = std::max(2.f, std::round(mRate / period * change / sFryRate));
            mNextFry += times * period / change * (1 + 0.2f * noise());
        }
    }

    void Throat::process(std::vector<float>& out, bool last)
    {
        const std::size_t length = mIn.size();
        if (last)
            mIn.resize(length + mWindow, 0.f);
        listen(last);
        if (!mStarted)
        {
            // The pitch of the first half second, where the voice is.
            if (!last && mIn.size() < static_cast<std::size_t>(0.6f * mRate))
                return;
            mStarted = true;
        }
        std::vector<float> heard;
        std::copy_if(mPitch.begin(), mPitch.end(), std::back_inserter(heard), [](float pitch) { return pitch > 0; });
        if (heard.size() > 10)
        {
            std::nth_element(heard.begin(), heard.begin() + heard.size() / 2, heard.end());
            mHeard = heard[heard.size() / 2];
        }
        // Stays the same for all of the sentence, or its melody would lean.
        if (mUsual <= 0)
            mUsual = mHeard > 0 ? mHeard : 130;
        smooth(last);
        if (mSmooth.size() < 2)
            return;
        findMarks(last ? mIn.size() + mWindow : (mSmooth.size() - 1) * mHop);
        if (mSettings.mHarsh > 0)
            planStresses(last);
        placeGrains();

        // What no later pulse reaches back to.
        const double reach = mRate / sLowest * 1.5;
        double ready = mNextBase - reach;
        if (mSettings.mFry > 0)
            ready = std::min(ready, mNextFry - reach);
        std::size_t end = ready > 0 ? static_cast<std::size_t>(ready) : 0;
        if (last)
            end = static_cast<std::size_t>(
                std::max(mNextBase + (static_cast<double>(length) - mSource) / mSettings.mSpeed, 0.0));
        if (end <= mFirst)
            return;
        const std::size_t count = end - mFirst;
        if (mBase.size() < count)
            mBase.resize(count, 0.f);
        if (mCreak.size() < count)
            mCreak.resize(count, 0.f);
        if (mWhisper.size() < count)
            mWhisper.resize(count, 0.f);
        if (mRough.size() < count)
            mRough.resize(count, 0.f);
        // Roughness leaves the lowest harmonics as they are.
        const float clean = 1 - std::exp(-2 * sPi * 4 * mUsual / mRate);
        const float high = 1 - std::exp(-2 * sPi * 1200 / mRate);

        const float fry = mSettings.mFry <= 0
            ? 0.f
            : std::clamp(mSettings.mFry * std::clamp(0.5f + (mUsual - 79) / 40 * 0.25f, 0.4f, 0.8f), 0.f, 0.95f);
        const float follow = 1 - std::exp(-1 / (0.02f * mRate));
        for (std::size_t i = 0; i < count; ++i)
        {
            float value = mBase[i];
            if (fry > 0)
            {
                const float creak = mCreak[i];
                mPowerBase += (value * value - mPowerBase) * follow;
                mPowerFry += (creak * creak - mPowerFry) * follow;
                // Only as much creak as there is voice.
                const double hop = std::min(sourceAt(static_cast<double>(mFirst + i)) / static_cast<double>(mHop),
                    static_cast<double>(mPitch.size() - 1));
                float voiced = 0;
                for (int k = -2; k <= 2; ++k)
                {
                    const double at = std::clamp(hop + k, 0.0, static_cast<double>(mPitch.size() - 1));
                    voiced += mPitch[static_cast<std::size_t>(at)] > 0 ? 0.2f : 0.f;
                }
                const float level = std::min(std::sqrt((mPowerBase + 1e-9f) / (mPowerFry + 1e-9f)), 2.2f);
                value += (creak * level - value) * fry * voiced;
            }
            if (mSettings.mHarsh > 0)
            {
                mRough1 += (mRough[i] - mRough1) * clean;
                const float above = mRough[i] - mRough1;
                mRough2 += (above - mRough2) * clean;
                value += above - mRough2;
            }
            if (mSettings.mAir > 0)
            {
                // Its low part would only be a rumble.
                mHigh1 += (mWhisper[i] - mHigh1) * high;
                const float above = mWhisper[i] - mHigh1;
                mHigh2 += (above - mHigh2) * high;
                value += above - mHigh2;
            }
            out.push_back(value);
        }
        mBase.erase(mBase.begin(), mBase.begin() + static_cast<std::ptrdiff_t>(count));
        mRough.erase(mRough.begin(), mRough.begin() + static_cast<std::ptrdiff_t>(count));
        mWhisper.erase(mWhisper.begin(), mWhisper.begin() + static_cast<std::ptrdiff_t>(count));
        mCreak.erase(mCreak.begin(), mCreak.begin() + static_cast<std::ptrdiff_t>(count));
        mFirst = end;
    }
}
