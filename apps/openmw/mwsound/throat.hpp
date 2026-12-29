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
        float mLift = 1; // also of the pitch, but of a voice that acts: its resonances go along a little
        float mHarsh = 0; // roughness, only in the most stressed syllable of a phrase
        float mAir = 0; // whisper mixed into the voice, most of it where the voice is weak
        float mGrowl = 0; // every second pulse is weaker, 0 to 1
        float mSpeed = 1; // of the speech, which changes nothing else

        bool isPlain() const
        {
            return mPitch == 1 && mLift == 1 && mFormant == 1 && mMelody == 1 && mSpeed == 1 && mGrowl <= 0 && mHarsh <= 0 && mAir <= 0 && mFry <= 0;
        }
    };

    /// Takes a voice apart into its single pulses and puts them together with other distances, as it is made.
    /// Sounds without a pulse, such as an s, are cut into short pieces and go the same way.
    class Throat
    {
    public:
        /// \param usual the pitch of what the voice said before, or 0
        Throat(const ThroatSettings& settings, float rate, float usual = 0);

        /// Adds what is finished to \a out. The first half second is kept until there is enough to know the pitch.
        void add(std::span<const float> in, std::vector<float>& out);
        /// The rest of it.
        void finish(std::vector<float>& out);

        /// The pitch around which the voice goes up and down, or 0.
        float getUsual() const { return mHeard > 0 ? mHeard : mUsual; }

    private:
        struct Mark
        {
            std::size_t mAt;
            bool mVoiced;
        };

        ThroatSettings mSettings;
        float mRate;
        std::size_t mHop, mWindow;
        std::vector<float> mIn, mLow; // the line so far, and its lower part
        float mLow1 = 0, mLow2 = 0;
        std::vector<float> mPitch; // for every hop, 0 without one
        std::vector<float> mSmooth; // the logarithm of it, without gaps and corners
        float mLastPitch = 0;
        float mUsual = 0, mHeard = 0;
        bool mStarted = false;
        std::vector<Mark> mMarks;
        std::vector<float> mBase, mCreak; // what comes out, from mFirst on
        std::size_t mFirst = 0;
        double mNextBase = 0, mNextFry = 0;
        bool mWeak = false;
        float mForce = 0, mUsualForce = 0;
        struct Stress
        {
            double mAt, mWidth;
            float mStrength;
        };
        std::vector<Stress> mStresses;
        std::vector<float> mLoud; // for every hop
        std::size_t mPlanned = 0; // hops whose stresses are known
        std::uint32_t mPulse = 0;
        std::vector<float> mRough;
        float mRough1 = 0, mRough2 = 0;
        struct Point
        {
            double mOut, mIn;
        };
        std::vector<Point> mMap; // which moment of the line is heard when
        double mSource = 0;
        std::vector<float> mWhisper;
        float mHigh1 = 0, mHigh2 = 0;
        float mPowerBase = 0, mPowerFry = 0;
        std::uint32_t mNoise = 1;

        float noise();
        double sourceAt(double out) const;
        float weaknessOf(const Mark& mark, float period);
        float stressAt(double at) const;
        void planStresses(bool last);
        void findStresses(std::size_t begin, std::size_t end);
        float sampleAt(double at) const;
        float changeOf(float smooth) const;
        float smoothAt(double at) const;
        void listen(bool last);
        void smooth(bool last);
        void findMarks(std::size_t end);
        void placeGrains();
        void process(std::vector<float>& out, bool last);
    };
}

#endif
