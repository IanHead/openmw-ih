#ifndef GAME_SOUND_THROAT_H
#define GAME_SOUND_THROAT_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace MWSound
{
    /// How the vocal cords of a voice behave, and the size of the mouth and throat around them.
    struct ThroatSettings
    {
        float mPitch = 1; // of the cords alone
        float mFormant = 1; // the resonances: lower for a bigger speaker, higher for a smaller one
        float mMelody = 1; // how far the pitch goes up and down
        float mFry = 0; // creak: slow uneven pulses. 1 is the usual amount for the voice, more for high ones.
        float mGrowl = 0; // every second pulse is weaker, 0 to 1

        bool isPlain() const { return !isShifted() && mFry <= 0; }
        bool isShifted() const { return mPitch != 1 || mFormant != 1 || mMelody != 1 || mGrowl > 0; }
    };

    /// Takes a voice apart into its single pulses and puts them together with other distances, as it is made.
    class Throat
    {
    public:
        /// \param usual the pitch of what was said before, or 0
        Throat(const ThroatSettings& settings, float rate, float usual = 0);

        /// The pitch around which the voice goes up and down, or 0.
        float getUsual() const { return mPitchCount == 0 ? 0 : static_cast<float>(mPitchSum / mPitchCount); }

        /// Adds what is finished to \a out, some 80 ms less than was given.
        void add(std::span<const float> in, std::vector<float>& out);
        /// The rest of it.
        void finish(std::vector<float>& out);

    private:
        ThroatSettings mSettings;
        float mRate;
        std::size_t mHop, mWindow;
        std::vector<float> mIn, mLow; // the line so far, and its lower part
        float mLow1 = 0, mLow2 = 0;
        std::vector<float> mPitch, mVoiced; // for every hop
        float mLastPitch = 110;
        double mPitchSum = 0;
        std::size_t mPitchCount = 0;
        std::vector<std::size_t> mPulses;
        std::vector<float> mBase, mFryOut;
        double mNextBase = 0, mNextFry = 0;
        bool mWeak = false;
        std::size_t mDone = 0;
        float mPowerIn = 0, mPowerBase = 0, mPowerFry = 0;
        std::uint32_t mNoise = 1;

        float noise();
        float pitchAt(double at) const;
        float sampleAt(double at) const;
        float changeOf(float pitch) const;
        void listen();
        void findPulses(std::size_t end);
        void placePulses(std::size_t end);
        void process(std::vector<float>& out, bool last);
    };
}

#endif
