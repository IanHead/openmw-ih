#include "speech.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <istream>
#include <iterator>
#include <numbers>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <utility>

#ifdef _MSC_VER
#include <intrin.h> // SDL defines some of it again if it comes first, which clang refuses
#endif
#include <SDL_cpuinfo.h>

#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>
#include <components/vfs/pathutil.hpp>

#include "ffmpegdecoder.hpp"
#include "sounddecoder.hpp"

#ifdef OPENMW_HAS_SPEECH
#include <openmw_speech.h>
#endif

namespace MWSound
{
    namespace
    {
        constexpr float sPi = std::numbers::pi_v<float>;
        // As much as the output reads before it starts to play, so that nothing is missing in between.
        constexpr float sLead = 0.85f;
        // The voices are recorded at different volumes.
        constexpr float sLoudness = 0.13f;

        std::string_view trim(std::string_view text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos)
                return {};
            return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        }

        // Stays the same between games and systems, unlike std::hash.
        std::uint64_t hash(std::string_view text)
        {
            std::uint64_t value = 14695981039346656037ull;
            for (const char c : text)
                value = (value ^ static_cast<unsigned char>(c)) * 1099511628211ull;
            return value ^ (value >> 29);
        }

        bool isLetter(char c)
        {
            const auto u = static_cast<unsigned char>(c);
            return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u >= 128;
        }

        // The usual second order filters (Robert Bristow-Johnson's cookbook).
        class Filter
        {
            float mB0 = 1, mB1 = 0, mB2 = 0, mA1 = 0, mA2 = 0;
            float mZ1 = 0, mZ2 = 0;

            Filter(float b0, float b1, float b2, float a0, float a1, float a2)
                : mB0(b0 / a0)
                , mB1(b1 / a0)
                , mB2(b2 / a0)
                , mA1(a1 / a0)
                , mA2(a2 / a0)
            {
            }

        public:
            static Filter highPass(float rate, float frequency)
            {
                const float w = 2 * sPi * frequency / rate, c = std::cos(w), a = std::sin(w) / std::numbers::sqrt2_v<float>;
                return { (1 + c) / 2, -1 - c, (1 + c) / 2, 1 + a, -2 * c, 1 - a };
            }

            static Filter lowPass(float rate, float frequency)
            {
                const float w = 2 * sPi * frequency / rate, c = std::cos(w), a = std::sin(w) / std::numbers::sqrt2_v<float>;
                return { (1 - c) / 2, 1 - c, (1 - c) / 2, 1 + a, -2 * c, 1 - a };
            }

            static Filter peak(float rate, float frequency, float q, float gain)
            {
                const float w = 2 * sPi * frequency / rate, c = std::cos(w), a = std::sin(w) / (2 * q);
                const float g = std::pow(10.f, gain / 40);
                return { 1 + a * g, -2 * c, 1 - a * g, 1 + a / g, -2 * c, 1 - a / g };
            }

            float run(float in)
            {
                const float out = mB0 * in + mZ1;
                mZ1 = mB1 * in - mA1 * out + mZ2;
                mZ2 = mB2 * in - mA2 * out;
                return out;
            }
        };

        /// Changes the character of a voice. Most settings are LORKHAN's (tts/TtsFilterPresets.php, GPL-3.0), which
        /// runs them through FFmpeg on finished files.
        class Effect
        {
            struct Echo
            {
                std::size_t mDelay;
                float mGain;
            };

            float mRate;
            float mGain = 1;
            std::vector<Filter> mFilters;
            std::vector<Echo> mEchoes;
            std::vector<float> mPast;
            std::size_t mAt = 0;
            float mRasp = 0, mPhase = 0, mWander = 0;
            float mBreath = 0, mEnvelope = 0;
            float mCrush = 0;
            float mStress = 0, mNow = 0;
            float mUsual = 0.75f * sLoudness; // so that the first word is not taken for a loud one
            float mLoudness = 1, mMoodBreath = 0;
            std::optional<Filter> mBreathFilter, mBrightness, mMoodBreathFilter;
            std::uint32_t mNoise = 1;

            float noise()
            {
                mNoise = mNoise * 1664525u + 1013904223u;
                return static_cast<float>(static_cast<std::int32_t>(mNoise)) / 2147483648.f;
            }

            void echo(float milliseconds, float gain)
            {
                mEchoes.push_back({ static_cast<std::size_t>(milliseconds * mRate / 1000), gain });
            }

        public:
            Effect(std::string_view name, float gain, float rate)
                : mRate(rate)
                , mGain(gain)
            {
                const auto high = [&](float f) { mFilters.push_back(Filter::highPass(rate, f)); };
                const auto low = [&](float f) { mFilters.push_back(Filter::lowPass(rate, f)); };
                const auto peak = [&](float f, float q, float g) { mFilters.push_back(Filter::peak(rate, f, q, g)); };
                if (name == "warm")
                {
                    high(70);
                    peak(140, 0.9f, 2);
                    peak(3000, 1, 1);
                }
                else if (name == "deep")
                {
                    high(55);
                    peak(100, 0.8f, 3);
                    peak(250, 1, -1);
                    peak(2200, 1, -1.5f);
                }
                else if (name == "ethereal")
                {
                    high(120);
                    peak(3500, 1, 1.5f);
                    echo(45, 0.18f);
                    echo(90, 0.08f);
                }
                else if (name == "sinister")
                {
                    high(60);
                    low(9500);
                    peak(110, 0.8f, 2.5f);
                    peak(1800, 1, -2);
                    peak(4200, 1.1f, 1);
                    echo(65, 0.12f);
                    mRasp = 0.25f;
                }
                else if (name == "haunted")
                {
                    high(90);
                    peak(1800, 1, -1.5f);
                    echo(95, 0.16f);
                    echo(190, 0.07f);
                }
                else if (name == "automaton")
                {
                    high(240);
                    low(3800);
                    peak(1200, 0.8f, 3);
                    echo(28, 0.08f);
                    mCrush = 0.18f;
                }
                else if (name == "rasp")
                {
                    peak(160, 0.9f, 1.5f);
                    peak(2600, 1, 1.5f);
                    mRasp = 0.35f;
                }
                else if (name == "hiss")
                {
                    peak(500, 0.8f, 2);
                    peak(5500, 0.9f, 4);
                    mRasp = 0.2f;
                    mBreath = 0.35f;
                    mBreathFilter = Filter::highPass(rate, 3500);
                }
                if (!mEchoes.empty())
                    mPast.resize(mEchoes.back().mDelay + 1);
            }

            /// \param stress how much louder the loud words get
            /// \param bright of a tense voice, in dB, below zero for a weak one
            void feel(float stress, float bright, float gain, float breath)
            {
                mStress = stress;
                mLoudness = std::pow(10.f, gain / 20);
                mBrightness.reset();
                if (bright != 0)
                    mBrightness = Filter::peak(mRate, 3000, 0.6f, bright);
                mMoodBreath = breath;
                if (breath > 0)
                    mMoodBreathFilter = Filter::highPass(mRate, 3000);
            }

            /// How long it goes on after the voice.
            std::size_t getTail() const { return mEchoes.empty() ? 0 : mEchoes.back().mDelay; }

            float run(float value)
            {
                value *= mGain * mLoudness;
                for (Filter& filter : mFilters)
                    value = filter.run(value);
                if (mBrightness)
                    value = mBrightness->run(value);
                if (mStress > 0)
                {
                    // Against the last second, without the pauses.
                    mNow += (std::abs(value) - mNow) / (0.05f * mRate);
                    if (mNow > 0.01f)
                        mUsual += (mNow - mUsual) / ((mUsual < 0.01f ? 0.1f : 1.f) * mRate);
                    if (mUsual > 0.005f)
                        value *= std::clamp(std::pow(std::max(mNow, 0.001f) / mUsual, mStress), 0.5f, 1.5f)
                            * (1 - 0.3f * mStress); // as loud as before on the whole
                }
                if (mRasp > 0)
                {
                    // A slow uneven flutter, as of loose vocal cords.
                    mWander += (noise() - mWander) * 0.002f;
                    mPhase += (52 + 260 * mWander) / mRate;
                    mPhase -= std::floor(mPhase);
                    value *= 1 - mRasp * (0.5f + 0.5f * std::cos(2 * sPi * mPhase));
                }
                if (mBreath > 0 || mMoodBreath > 0)
                {
                    mEnvelope += (std::abs(value) - mEnvelope) * 0.004f;
                    if (mBreath > 0)
                        value += mBreathFilter->run(noise()) * mEnvelope * mBreath;
                    if (mMoodBreath > 0)
                        value += mMoodBreathFilter->run(noise()) * mEnvelope * mMoodBreath;
                }
                if (mCrush > 0)
                    value += (std::round(value * 64) / 64 - value) * mCrush;
                if (!mPast.empty())
                {
                    mPast[mAt] = value;
                    for (const Echo& echo : mEchoes)
                        value += mPast[(mAt + mPast.size() - echo.mDelay) % mPast.size()] * echo.mGain;
                    mAt = (mAt + 1) % mPast.size();
                }
                // Loud peaks are bent instead of cut.
                const float size = std::abs(value);
                if (size > 0.7f)
                    value = std::copysign(0.7f + 0.3f * std::tanh((size - 0.7f) / 0.3f), value);
                return value;
            }
        };
    }

    namespace
    {
        /// Makes sound shorter or longer, which also makes it higher or lower. The throat takes that back.
        class Pace
        {
            double mStep;
            double mAt = 1;
            std::vector<float> mIn = { 0.f }; // one before the first

        public:
            explicit Pace(float speed)
                : mStep(speed)
            {
            }

            void add(std::span<const float> in, std::vector<float>& out)
            {
                mIn.insert(mIn.end(), in.begin(), in.end());
                for (; mAt + 2 < static_cast<double>(mIn.size()); mAt += mStep)
                {
                    const auto i = static_cast<std::size_t>(mAt);
                    const auto part = static_cast<float>(mAt - static_cast<double>(i));
                    const float a = mIn[i - 1], b = mIn[i], c = mIn[i + 1], d = mIn[i + 2];
                    out.push_back(
                        b + 0.5f * part * (c - a + part * (2 * a - 5 * b + 4 * c - d + part * (3 * (b - c) + d - a))));
                }
                const std::size_t gone = std::min(static_cast<std::size_t>(mAt) - 1, mIn.size());
                mIn.erase(mIn.begin(), mIn.begin() + static_cast<std::ptrdiff_t>(gone));
                mAt -= static_cast<double>(gone);
            }
        };
    }

    class Speech::Line
    {
    public:
        Voice mVoice;
        std::string mText;
        float mGain = 1;

        std::atomic<bool> mCancelled = false;
        std::mutex mMutex;
        std::vector<std::int16_t> mSamples;
        int mRate = 24000;
        bool mFinished = false;
        bool mFailed = false;

        std::unique_ptr<Effect> mEffect;
        std::unique_ptr<Throat> mThroat;
        std::optional<Pace> mPace;
        std::vector<float> mPaced, mPart;

        bool add(const float* samples, std::size_t count)
        {
            if (mCancelled)
                return false;
            std::span<const float> sound(samples, count);
            if (mPace)
            {
                mPaced.clear();
                mPace->add(sound, mPaced);
                sound = mPaced;
            }
            if (mThroat == nullptr)
                return put(sound);
            mPart.clear();
            mThroat->add(sound, mPart);
            return put(mPart);
        }

        /// What the throat still holds of a sentence.
        void endSentence()
        {
            if (mThroat == nullptr)
                return;
            mPart.clear();
            mThroat->finish(mPart);
            put(mPart);
        }

        /// What the echo still holds.
        void close()
        {
            mPart.clear();
            mPart.resize(mPart.size() + mEffect->getTail(), 0.f);
            put(mPart);
        }

        bool put(std::span<const float> samples)
        {
            std::vector<std::int16_t> made(samples.size());
            for (std::size_t i = 0; i < samples.size(); ++i)
                made[i] = static_cast<std::int16_t>(std::clamp(mEffect->run(samples[i]), -1.f, 1.f) * 32767);
            const std::lock_guard lock(mMutex);
            mSamples.insert(mSamples.end(), made.begin(), made.end());
            return true;
        }

        void finish(bool failed)
        {
            const std::lock_guard lock(mMutex);
            mFinished = true;
            mFailed = failed || mSamples.empty();
        }
    };

    namespace
    {
        class SpeechDecoder final : public SoundDecoder
        {
            std::shared_ptr<Speech::Line> mLine;
            std::size_t mAt = 0;
            std::size_t mRead = 0;

        public:
            explicit SpeechDecoder(std::shared_ptr<Speech::Line> line)
                : SoundDecoder(nullptr)
                , mLine(std::move(line))
            {
            }

            ~SpeechDecoder() override { mLine->mCancelled = true; }

            void open(VFS::Path::NormalizedView /*name*/) override {}
            void close() override { mLine->mCancelled = true; }
            std::string getName() override { return "speech"; }

            void getInfo(int* rate, ChannelConfig* channels, SampleType* type) override
            {
                const std::lock_guard lock(mLine->mMutex);
                // Played faster or slower than it was made, a voice sounds smaller or larger.
                *rate = static_cast<int>(std::lround(mLine->mRate * mLine->mVoice.mPitch));
                *channels = ChannelConfig_Mono;
                *type = SampleType_Int16;
            }

            size_t read(char* buffer, size_t bytes) override
            {
                const std::size_t wanted = bytes / sizeof(std::int16_t);
                const std::lock_guard lock(mLine->mMutex);
                std::size_t count = std::min(wanted, mLine->mSamples.size() - mAt);
                std::memcpy(buffer, mLine->mSamples.data() + mAt, count * sizeof(std::int16_t));
                mAt += count;
                // Less than asked for means the end, so a line that is late gets silence.
                if (count < wanted && !mLine->mFinished)
                {
                    std::memset(buffer + count * sizeof(std::int16_t), 0, (wanted - count) * sizeof(std::int16_t));
                    count = wanted;
                }
                mRead += count;
                return count * sizeof(std::int16_t);
            }

            size_t getSampleOffset() override { return mRead; }
        };
    }

    bool Speech::isSupported(const std::filesystem::path& directory)
    {
#ifdef OPENMW_HAS_SPEECH
        if (!std::filesystem::exists(directory / "model.safetensors"))
        {
            Log(Debug::Info) << "Spoken dialogue: no model in " << directory;
            return false;
        }
#if defined(__x86_64__) || defined(_M_X64)
        if (!SDL_HasAVX2())
        {
            Log(Debug::Info) << "Spoken dialogue: needs a processor with AVX2";
            return false;
        }
#endif
        return true;
#else
        return false;
#endif
    }

    Speech::Speech(const std::filesystem::path& directory, const std::filesystem::path& userDirectory,
        const VFS::Manager& vfs)
        : mDirectory(directory)
        , mUserDirectory(userDirectory)
        , mVFS(vfs)
    {
        readLists();
        mThread = std::thread([this] { run(); });
    }

    void Speech::readLists()
    {
        const auto readBoth = [&](const char* file, void (Speech::*read)(std::istream&), auto&& beforeOwn) {
            if (std::ifstream stream(mDirectory / file); stream)
                (this->*read)(stream);
            if (const Files::IStreamPtr stream = mVFS.find(VFS::Path::Normalized(std::string("speech/") + file)))
                (this->*read)(*stream);
            beforeOwn();
            // The game only knows the files that were there when it started.
            if (std::ifstream stream(mUserDirectory / file); stream)
                (this->*read)(stream);
        };
        readBoth("voices.txt", &Speech::readVoices, [&] {
            mGivenChoices = mChoices;
            mGivenPatterns = mPatterns;
        });
        readBoth("loudness.txt", &Speech::readLoudness, [] {});
        readBoth("pronunciation.txt", &Speech::readWords, [&] {
            mGivenWords = mWords;
            mReadingOwn = true;
        });
        mReadingOwn = false;
    }

    void Speech::reload()
    {
        mChoices.clear();
        mPatterns.clear();
        mLoudness.clear();
        mDescriptions.clear();
        mWords.clear();
        mLongestWord = 0;
        readLists();
        const std::lock_guard lock(mMutex);
        mForgetVoices = true;
    }

    Speech::Choice Speech::getChoice(std::string_view who, std::string_view kind, bool female) const
    {
        const std::string name = Misc::StringUtils::lowerCase(who);
        for (const auto& [pattern, choice] : mPatterns)
            if (pattern == name)
                return choice;
        const Choice* choice = findOwn(name, kind.empty());
        if (choice == nullptr)
            choice = findKind(kind.empty() ? name : Misc::StringUtils::lowerCase(kind), female);
        return choice == nullptr ? Choice{} : *choice;
    }

    void Speech::setChoice(std::string_view who, const Choice& choice)
    {
        if (choice.mVoice.empty())
            return;
        std::string name = Misc::StringUtils::lowerCase(who);
        if (name.find('*') == std::string::npos)
            mChoices.insert_or_assign(std::move(name), choice);
        else
            addPattern(std::move(name), choice);
        saveChoice(who, &choice);
    }

    Speech::Choice Speech::getGivenChoice(std::string_view who, std::string_view kind, bool female)
    {
        const auto swap = [&] {
            std::swap(mChoices, mGivenChoices);
            std::swap(mPatterns, mGivenPatterns);
        };
        swap();
        Choice choice = getChoice(who, kind, female);
        swap();
        return choice;
    }

    void Speech::resetChoice(std::string_view who)
    {
        saveChoice(who, nullptr);
        reload();
    }

    void Speech::saveChoice(std::string_view who, const Choice* choice) const
    {
        const std::string name = Misc::StringUtils::lowerCase(who);
        std::string line;
        if (choice != nullptr)
        {
            std::ostringstream text;
            text << name << " = " << choice->mVoice;
            if (choice->mExact)
                text << "; exact";
            if (choice->mMood)
                text << "; mood " << getMoodName(*choice->mMood);
            if (choice->mThroat.mFry > 0)
                text << "; fry " << choice->mThroat.mFry;
            if (choice->mThroat.mPitch != 1)
                text << "; pitch " << choice->mThroat.mPitch;
            if (choice->mThroat.mFormant != 1)
                text << "; formant " << choice->mThroat.mFormant;
            if (choice->mThroat.mGrowl > 0)
                text << "; growl " << choice->mThroat.mGrowl;
            if (!choice->mEffect.empty())
                text << "; effect " << choice->mEffect;
            line = text.str();
        }
        saveLine("voices.txt", name, line);
    }

    void Speech::saveLine(std::string_view file, std::string_view name, std::string_view line) const
    {
        const std::filesystem::path path = mUserDirectory / file;
        std::ostringstream text;
        if (std::ifstream old(path); old)
        {
            std::string other;
            while (std::getline(old, other))
            {
                const auto equals = other.find('=');
                if (equals == std::string::npos
                    || Misc::StringUtils::lowerCase(trim(std::string_view(other).substr(0, equals))) != name)
                    text << other << '\n';
            }
        }
        if (!line.empty())
            text << line << '\n';
        std::error_code error;
        std::filesystem::create_directories(mUserDirectory, error);
        std::ofstream stream(path);
        stream << text.str();
        stream.close();
        if (!stream)
            Log(Debug::Error) << "Spoken dialogue: cannot write " << path;
    }

    std::string Speech::toWord(std::string_view text)
    {
        // What toSpoken takes out is never found, and it only looks where a word begins.
        std::string result;
        for (const char c : text)
        {
            if (std::string_view("=@#*\"~_[]<>()").find(c) != std::string_view::npos || (result.empty() && !isLetter(c)))
                continue;
            const bool space = c == ' ' || c == '\n' || c == '\r' || c == '\t';
            if (!space)
                result += c;
            else if (result.back() != ' ')
                result += ' ';
        }
        return std::string(trim(result));
    }

    std::vector<Speech::WordInfo> Speech::getWords() const
    {
        std::vector<WordInfo> result;
        for (const auto& [key, word] : mWords)
            result.push_back({ word.mWritten, word.mSpoken, word.mOwn, mGivenWords.contains(key) });
        return result;
    }

    bool Speech::setWord(std::string_view word, std::string_view spoken)
    {
        const std::string written = toWord(word);
        std::string said(trim(spoken));
        std::replace_if(
            said.begin(), said.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
        if (written.empty())
            return false;
        saveLine("pronunciation.txt", Misc::StringUtils::lowerCase(written),
            written + " = " + (said.empty() ? written : said));
        reload();
        return true;
    }

    void Speech::resetWord(std::string_view word)
    {
        saveLine("pronunciation.txt", Misc::StringUtils::lowerCase(toWord(word)), {});
        reload();
    }

    void Speech::tryWord(std::string_view word, std::string_view spoken, const std::function<void()>& speak)
    {
        const std::string written = toWord(word);
        if (written.empty())
            return;
        const auto words = mWords;
        const std::size_t longest = mLongestWord;
        const std::string_view said = trim(spoken);
        mWords.insert_or_assign(
            Misc::StringUtils::lowerCase(written), Word{ written, std::string(said.empty() ? written : said), true });
        mLongestWord = std::max(mLongestWord, written.size());
        speak();
        mWords = words;
        mLongestWord = longest;
    }

    std::vector<Speech::VoiceInfo> Speech::getVoices() const
    {
        std::map<std::string, bool> names;
        const auto look = [&](const std::filesystem::path& directory, bool own) {
            std::error_code error;
            for (std::filesystem::directory_iterator i(directory / "voices", error), end; !error && i != end;
                 i.increment(error))
                if (i->path().extension() == ".voice")
                    names.insert_or_assign(Files::pathToUnicodeString(i->path().stem()), own);
        };
        look(mDirectory, false);
        for (const VFS::Path::Normalized& file : mVFS.getRecursiveDirectoryIterator("speech/voices/"))
            if (const std::string_view name = file.view(); name.ends_with(".voice"))
            {
                const std::size_t start = name.rfind('/') + 1;
                names.emplace(name.substr(start, name.size() - start - 6), false);
            }
        look(mUserDirectory, true);

        std::vector<VoiceInfo> result;
        for (const auto& [name, own] : names)
        {
            const auto description = mDescriptions.find(name);
            result.push_back({ name, description == mDescriptions.end() ? std::string() : description->second, own });
        }
        return result;
    }

    Speech::~Speech()
    {
        {
            const std::lock_guard lock(mMutex);
            mQuit = true;
            if (mCurrent != nullptr)
                mCurrent->mCancelled = true;
        }
        mWake.notify_all();
        mThread.join();
    }

    namespace
    {
        struct Delivery
        {
            float mMelody, mPitch, mSpeed;
            float mStress; // how much louder the loud words get
            float mBright, mGain; // in dB
            float mBreath;
        };
        // By Mood. Many voices were recorded reading books, so that even the plain one is livelier than they are.
        constexpr Delivery sDeliveries[] = {
            { 1.45f, 1.f, 1.03f, 0.3f, 0.5f, 0.f, 0.f },
            { 1.8f, 1.12f, 1.08f, 0.35f, 2.f, 0.f, 0.f },
            { 1.6f, 1.12f, 1.17f, 0.5f, 5.f, 0.f, 0.f },
            { 0.7f, 0.92f, 0.84f, 0.1f, -4.f, -2.5f, 0.12f },
            { 1.6f, 1.2f, 1.2f, 0.4f, 2.f, -1.f, 0.25f },
        };

        struct Sentence
        {
            std::string mText;
            Mood mMood = Mood::Plain;
            Delivery mDelivery{};
        };

        std::vector<std::string> splitSentences(std::string_view text)
        {
            // Shorter ones go with the next: the model needs a few words.
            constexpr std::size_t least = 12;
            std::vector<std::string> result;
            std::size_t begin = 0;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (std::string_view(".!?").find(text[i]) == std::string_view::npos)
                    continue;
                while (i + 1 < text.size() && std::string_view(".!?\"')").find(text[i + 1]) != std::string_view::npos)
                    ++i;
                std::size_t next = i + 1;
                while (next < text.size() && (text[next] == ' ' || text[next] == '\n'))
                    ++next;
                // Not after an abbreviation or three dots in the middle.
                if (next == i + 1 || next >= text.size() || (text[next] >= 'a' && text[next] <= 'z')
                    || i + 1 - begin < least || text.size() - next < least)
                    continue;
                result.emplace_back(trim(text.substr(begin, next - begin)));
                begin = next;
            }
            if (const std::string_view rest = trim(text.substr(begin)); !rest.empty())
                result.emplace_back(rest);
            return result;
        }

        /// How each sentence is said. Nobody says all of them alike.
        std::vector<Sentence> planSentences(std::string_view text, Mood mood, float strength)
        {
            std::vector<Sentence> result;
            std::vector<std::string> texts = splitSentences(text);
            for (std::size_t i = 0; i < texts.size(); ++i)
            {
                Sentence& sentence = result.emplace_back();
                sentence.mText = std::move(texts[i]);
                const std::string_view said = sentence.mText;
                sentence.mMood = mood == Mood::Plain && texts.size() > 1 ? guessMood(said, {}) : mood;
                Delivery delivery = sDeliveries[static_cast<std::size_t>(sentence.mMood)];
                const bool sad = sentence.mMood == Mood::Sad;

                const std::string_view end = said.substr(said.size() - std::min<std::size_t>(said.size(), 4));
                if (end.find('!') != std::string_view::npos)
                {
                    delivery.mMelody += 0.2f;
                    delivery.mPitch *= sad ? 1.02f : 1.06f;
                    delivery.mStress += 0.1f;
                    delivery.mGain += sad ? 0.3f : 0.8f;
                    delivery.mBright += sad ? 0.f : 1.f;
                }
                else if (end.find('?') != std::string_view::npos)
                {
                    delivery.mMelody += 0.25f;
                    delivery.mPitch *= 1.04f;
                }
                else if (end.find("...") != std::string_view::npos)
                {
                    delivery.mSpeed *= 0.92f;
                    delivery.mPitch *= 0.97f;
                    delivery.mGain -= 1;
                }

                // A speech begins high and ends low and slow. In between no two sentences are alike.
                if (texts.size() > 1)
                {
                    const float at = static_cast<float>(i) / static_cast<float>(texts.size() - 1);
                    delivery.mPitch *= 1.04f - 0.07f * at;
                    delivery.mSpeed *= 1.02f - 0.05f * at;
                    const std::uint64_t dice = hash(said);
                    const auto roll = [&](int shift) { return static_cast<float>((dice >> shift) & 255) / 127.5f - 1; };
                    delivery.mPitch *= 1 + 0.035f * roll(8);
                    delivery.mSpeed *= 1 + 0.05f * roll(20);
                    delivery.mMelody *= 1 + 0.12f * roll(32);
                    delivery.mGain += 0.8f * roll(44);
                }

                const auto change = [&](float value) { return std::pow(value, strength); };
                delivery.mMelody = std::clamp(change(delivery.mMelody), 0.4f, 2.6f);
                delivery.mPitch = std::clamp(change(delivery.mPitch), 0.75f, 1.45f);
                delivery.mSpeed = std::clamp(change(delivery.mSpeed), 0.7f, 1.35f);
                delivery.mStress = std::min(delivery.mStress * strength, 0.9f);
                delivery.mBright = std::clamp(delivery.mBright * strength, -7.f, 8.f);
                delivery.mGain = std::clamp(delivery.mGain * strength, -4.f, 3.f);
                delivery.mBreath = std::min(delivery.mBreath * strength, 0.4f);
                sentence.mDelivery = delivery;
            }
            return result;
        }
    }

    void Speech::readVoices(std::istream& stream)
    {
        std::string line;
        while (std::getline(stream, line))
        {
            const std::string_view text = trim(line);
            const auto equals = text.find('=');
            if (text.empty() || text.front() == '#' || equals == std::string_view::npos)
                continue;
            Choice choice;
            std::istringstream parts{ std::string(text.substr(equals + 1)) };
            std::string part;
            for (bool first = true; std::getline(parts, part, ';'); first = false)
            {
                std::istringstream words(part);
                std::string word;
                if (first)
                {
                    words >> choice.mVoice; // one for all of them
                    continue;
                }
                std::string value;
                words >> word >> value;
                const auto number = [&](float least, float most, float& target) {
                    float read = 0;
                    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), read);
                    if (error == std::errc() && std::isfinite(read))
                        target = std::clamp(read, least, most);
                };
                if (word == "pitch")
                    number(0.7f, 1.4f, choice.mThroat.mPitch);
                else if (word == "formant")
                    number(0.75f, 1.35f, choice.mThroat.mFormant);
                else if (word == "fry")
                    number(0.f, 1.5f, choice.mThroat.mFry);
                else if (word == "growl")
                    number(0.f, 1.f, choice.mThroat.mGrowl);
                else if (word == "effect")
                    choice.mEffect = value;
                else if (word == "mood")
                {
                    for (const Mood mood : { Mood::Plain, Mood::Friendly, Mood::Angry, Mood::Sad, Mood::Afraid })
                        if (getMoodName(mood) == value)
                            choice.mMood = mood;
                }
                else if (word == "exact")
                    choice.mExact = true;
            }
            if (choice.mVoice.empty())
                continue;
            std::string who = Misc::StringUtils::lowerCase(trim(text.substr(0, equals)));
            if (who.find('*') == std::string::npos)
                mChoices.insert_or_assign(std::move(who), std::move(choice));
            else
                addPattern(std::move(who), choice);
        }
    }

    void Speech::readLoudness(std::istream& stream)
    {
        // <voice> <loudness> <who it is>
        std::string line;
        while (std::getline(stream, line))
        {
            std::istringstream words(line);
            std::string name, description;
            float loudness = 0;
            if (!(words >> name >> loudness) || loudness <= 0)
                continue;
            mLoudness.insert_or_assign(name, loudness);
            std::getline(words >> std::ws, description);
            mDescriptions.insert_or_assign(name, std::string(trim(description)));
        }
    }

    bool Speech::fits(std::string_view pattern, std::string_view id)
    {
        const auto star = pattern.find('*');
        if (star == std::string_view::npos)
            return pattern == id;
        if (!id.starts_with(pattern.substr(0, star)))
            return false;
        pattern.remove_prefix(star + 1);
        for (std::size_t i = star; i <= id.size(); ++i)
            if (fits(pattern, id.substr(i)))
                return true;
        return false;
    }

    void Speech::addPattern(std::string&& name, const Choice& choice)
    {
        std::erase_if(mPatterns, [&](const auto& pattern) { return pattern.first == name; });
        // The longer one says more about who is meant.
        const auto place = std::find_if(mPatterns.begin(), mPatterns.end(),
            [&](const auto& pattern) { return pattern.first.size() <= name.size(); });
        mPatterns.emplace(place, std::move(name), choice);
    }

    const Speech::Choice* Speech::findOwn(std::string_view id, bool creature) const
    {
        const std::string person = Misc::StringUtils::lowerCase(id);
        if (const auto found = mChoices.find(person); found != mChoices.end())
            return &found->second;
        // Races say more about people than parts of their id.
        if (creature)
            for (const auto& [pattern, choice] : mPatterns)
                if (fits(pattern, person))
                    return &choice;
        return nullptr;
    }

    const Speech::Choice* Speech::findKind(std::string_view kind, bool female) const
    {
        // Relatives of relatives count too, but two that only know each other must not go on forever.
        for (int i = 0; i < 4 && !kind.empty(); ++i)
        {
            if (const auto found = mChoices.find(kind); found != mChoices.end())
                return &found->second;
            for (const auto& [pattern, choice] : mPatterns)
                if (fits(pattern, kind))
                    return &choice;
            const auto relative = mRelatives.find(kind);
            kind = relative == mRelatives.end() ? std::string_view() : relative->second;
        }
        const auto usual = mChoices.find(female ? "default f" : "default m");
        return usual == mChoices.end() ? nullptr : &usual->second;
    }

    void Speech::readWords(std::istream& stream)
    {
        std::string line;
        while (std::getline(stream, line))
        {
            const std::string_view text = trim(line);
            const auto equals = text.find('=');
            if (text.empty() || text.front() == '#' || equals == std::string_view::npos)
                continue;
            const std::string_view written = trim(text.substr(0, equals));
            std::string word = Misc::StringUtils::lowerCase(written);
            const std::string_view spoken = trim(text.substr(equals + 1));
            if (word.empty() || spoken.empty())
                continue;
            mLongestWord = std::max(mLongestWord, word.size());
            mWords.insert_or_assign(std::move(word), Word{ std::string(written), std::string(spoken), mReadingOwn });
        }
    }

    Speech::Voice Speech::findVoice(std::string_view id, std::string_view race, bool female) const
    {
        const std::string person = Misc::StringUtils::lowerCase(id);
        const char* const sex = female ? " f" : " m";
        const Choice* choice = findOwn(person, race.empty());
        const bool own = choice != nullptr;
        const std::string kind = Misc::StringUtils::lowerCase(race) + sex;
        if (choice == nullptr)
            choice = findKind(race.empty() ? std::string_view() : kind, female);
        if (choice == nullptr)
            return { female ? "mary" : "george", 1.f, {}, {} };

        Voice voice{ choice->mVoice, 1.f, choice->mThroat, choice->mEffect, choice->mExact, choice->mMood };
        // People who share a voice still differ a little.
        if (!own && !choice->mExact)
            voice.mPitch = 0.985f + 0.03f * static_cast<float>((hash(person) >> 16) % 1000) / 999;
        return voice;
    }

    bool Speech::hasOwnVoice(std::string_view id, bool creature) const
    {
        return findOwn(id, creature) != nullptr;
    }

    namespace
    {
        /// Whether what stands between stars is stressed, and not a sound or something that is done.
        bool isEmphasis(std::string_view text)
        {
            static constexpr std::string_view sounds[] = { "ahem", "belch", "blush", "bow", "burp", "chuckle", "clap",
                "clear", "cough", "cries", "cry", "frown", "gasp", "giggle", "glare", "grin", "groan", "growl", "grunt",
                "gulp", "hic", "hick", "hiccough", "hiccup", "hiss", "hmpf", "hmph", "laugh", "moan", "mumble",
                "mutter", "nod", "pant", "purr", "scoff", "shiver", "shrug", "shudder", "sigh", "smile", "smirk",
                "snap", "sneeze", "sniff", "sniffle", "snore", "snort", "sob", "squeak", "wheeze", "whimper", "whisper",
                "whistle", "wink", "yawn" };
            if (text.find_first_of(".!?") != std::string_view::npos)
                return false;
            std::istringstream words(Misc::StringUtils::lowerCase(text));
            std::string word;
            int count = 0;
            while (words >> word)
            {
                ++count;
                while (!word.empty() && !isLetter(word.back()))
                    word.pop_back();
                std::string_view stem = word;
                for (const std::string_view ending : { "", "s", "es", "ing" })
                    if (stem.ends_with(ending)
                        && std::ranges::find(sounds, stem.substr(0, stem.size() - ending.size())) != std::end(sounds))
                        return false;
                // "squeeeeak"
                for (std::size_t i = 2; i < stem.size(); ++i)
                    if (stem[i] == stem[i - 1] && stem[i] == stem[i - 2])
                        return false;
            }
            return count > 0 && count <= 3;
        }
    }

    std::string Speech::toSpoken(std::string_view text) const
    {
        std::string clean;
        clean.reserve(text.size());
        std::size_t foreign = 0;
        for (std::size_t i = 0; i < text.size();)
        {
            const char c = text[i];
            // Notes of the author, "( situation )". Ordinary asides have no space there.
            if (c == '(' && text.substr(i + 1).starts_with(' '))
            {
                const auto end = text.find(')', i + 1);
                if (end != std::string_view::npos)
                {
                    i = end + 1;
                    continue;
                }
            }
            // "[He takes the ring.]" and "<sigh>" are not said. Emphasis like "*is*" is, "*sigh*" is not.
            if (c == '[' || c == '<' || c == '*')
            {
                const auto end = text.find(c == '[' ? ']' : c == '<' ? '>' : '*', i + 1);
                if (end != std::string_view::npos)
                {
                    const std::string_view inside = text.substr(i + 1, end - i - 1);
                    if (c == '*' && isEmphasis(inside))
                        clean += inside;
                    else
                        clean += ' ';
                    i = end + 1;
                    continue;
                }
            }
            if (c == '\n' || c == '\r')
            {
                // A paragraph ends a sentence, also without a mark.
                const std::string_view before = trim(clean);
                if (!before.empty() && isLetter(before.back()))
                    clean += '.';
                clean += ' ';
            }
            else if (static_cast<unsigned char>(c) >= 128)
            {
                // Typographic quotes and dots, the others are left to the model.
                const std::string_view rest = text.substr(i);
                if (rest.starts_with("\u201c") || rest.starts_with("\u201d"))
                    i += 2;
                else if (rest.starts_with("\u2026"))
                {
                    clean += "...";
                    i += 2;
                }
                else
                {
                    clean += c;
                    ++foreign;
                }
            }
            else if (c != '@' && c != '#' && c != '*' && c != '"' && c != '~' && c != '_')
                clean += c;
            ++i;
        }
        // The voices only speak English.
        if (foreign * 5 > clean.size())
            return {};

        const std::string lower = Misc::StringUtils::lowerCase(clean);
        std::string result;
        result.reserve(clean.size() + 32);
        bool letters = false;
        for (std::size_t i = 0; i < clean.size();)
        {
            if (isLetter(clean[i]) && (i == 0 || !isLetter(clean[i - 1])))
            {
                bool replaced = false;
                for (std::size_t length = std::min(mLongestWord, clean.size() - i); length > 0; --length)
                {
                    std::size_t end = i + length;
                    // The ending of a plural stays.
                    const bool plural = end < clean.size() && lower[end] == 's';
                    if (end + plural < clean.size() && isLetter(clean[end + plural]))
                        continue;
                    const auto word = mWords.find(std::string_view(lower).substr(i, length));
                    if (word == mWords.end())
                        continue;
                    result += word->second.mSpoken;
                    if (plural)
                        result += 's';
                    i = end + plural;
                    replaced = letters = true;
                    break;
                }
                if (replaced)
                    continue;
            }
            letters = letters || isLetter(clean[i]);
            result += clean[i++];
        }
        return letters ? std::string(trim(result)) : std::string();
    }

    std::shared_ptr<Speech::Line> Speech::speak(const Voice& voice, std::string_view text, bool urgent)
    {
        auto line = std::make_shared<Line>();
        line->mVoice = voice;
        if (const auto loudness = mLoudness.find(voice.mName); loudness != mLoudness.end())
            line->mGain = sLoudness * 32768 / loudness->second;
        line->mText = toSpoken(text);
        if (line->mText.empty())
            return nullptr;
        Log(Debug::Verbose) << "Speaking as " << voice.mName << ", " << getMoodName(voice.mMood.value_or(Mood::Plain))
                            << (voice.mExact ? ", exact: " : ": ") << line->mText;
        {
            const std::lock_guard lock(mMutex);
            if (urgent)
            {
                if (mCurrent != nullptr)
                    mCurrent->mCancelled = true;
                mWaiting.push_front(line);
            }
            else
                mWaiting.push_back(line);
        }
        mWake.notify_all();
        return line;
    }

    void Speech::run()
    {
#ifdef OPENMW_HAS_SPEECH
        std::array<char, 512> error{};
        openmw_speech* model = nullptr;
        std::map<std::string, bool, std::less<>> added;
        bool failed = false;
        std::shared_ptr<Line> line;
        std::unique_lock lock(mMutex);
        while (true)
        {
            mWake.wait(lock, [&] { return mQuit || !mWaiting.empty(); });
            if (mQuit)
                break;
            line = std::move(mWaiting.front());
            mWaiting.pop_front();
            if (line->mCancelled)
            {
                line->finish(true);
                continue;
            }
            // Where an urgent one finds it to stop it.
            mCurrent = line;
            if (std::exchange(mForgetVoices, false))
                added.clear();
            lock.unlock();

            // Not before somebody speaks.
            if (model == nullptr && !failed)
            {
                model = openmw_speech_open(Files::pathToUnicodeString(mDirectory).c_str(), error.data(), error.size());
                failed = model == nullptr;
                if (failed)
                    Log(Debug::Error) << "Spoken dialogue failed to load: " << error.data();
            }
            if (failed)
                line->finish(true);
            else
            {
                const int rate = openmw_speech_sample_rate(model);
                // Voices of mods and players. False if there is none with that name.
                const auto load = [&](const std::string& voice) {
                    if (const auto found = added.find(voice); found != added.end())
                        return found->second;
                    Files::IStreamPtr stream;
                    if (auto own = std::make_unique<std::ifstream>(
                            mUserDirectory / "voices" / Files::pathFromUnicodeString(voice + ".voice"),
                            std::ios::binary);
                        *own)
                        stream = std::move(own);
                    else
                        stream = mVFS.find(VFS::Path::Normalized("speech/voices/" + voice + ".voice"));
                    bool there = false;
                    if (stream != nullptr)
                    {
                        const std::string data{ std::istreambuf_iterator<char>(*stream), {} };
                        there = openmw_speech_add_voice(model, voice.c_str(),
                                    reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), error.data(),
                                    error.size())
                            != 0;
                        if (!there)
                            Log(Debug::Error) << "Spoken dialogue: " << error.data();
                    }
                    return added[voice] = there;
                };
                load(line->mVoice.mName);
                line->mEffect = std::make_unique<Effect>(line->mVoice.mEffect, line->mGain, static_cast<float>(rate));
                {
                    const std::lock_guard lineLock(line->mMutex);
                    line->mRate = rate;
                }
                const auto sink = [](void* user, const float* samples, std::size_t count) -> int {
                    return static_cast<Line*>(user)->add(samples, count);
                };

                const Mood mood = line->mVoice.mMood.value_or(Mood::Plain);
                std::vector<Sentence> sentences;
                if (line->mVoice.mExact)
                    sentences.push_back({ line->mText, mood });
                else
                    sentences = planSentences(line->mText, mood, line->mVoice.mFeeling);
                bool made = true;
                float usual = 0;
                for (const Sentence& sentence : sentences)
                {
                    ThroatSettings throat = line->mVoice.mThroat;
                    std::string voice = line->mVoice.mName;
                    // A recording of somebody who feels that way is better than anything done to a plain one.
                    bool acted = false;
                    if (sentence.mMood != Mood::Plain)
                    {
                        std::string other = voice + "_" + std::string(getMoodName(sentence.mMood));
                        if (load(other))
                        {
                            acted = true;
                            usual = 0;
                            voice = std::move(other);
                        }
                    }
                    line->mPace.reset();
                    float speed = 1;
                    if (!line->mVoice.mExact)
                    {
                        Delivery delivery = sentence.mDelivery;
                        if (acted)
                            delivery = { 1.15f, 1.f, 1.f, 0.2f, 0.f, 0.f, 0.f };
                        speed = delivery.mSpeed;
                        line->mPace.emplace(speed);
                        throat.mMelody = delivery.mMelody;
                        throat.mPitch *= delivery.mPitch / speed;
                        throat.mFormant /= speed;
                        line->mEffect->feel(delivery.mStress, delivery.mBright, delivery.mGain, delivery.mBreath);
                    }
                    line->mThroat.reset();
                    if (!throat.isPlain())
                        line->mThroat = std::make_unique<Throat>(throat, static_cast<float>(rate), usual * speed);
                    made = openmw_speech_say(model, voice.c_str(), sentence.mText.c_str(), hash(sentence.mText), sink,
                               line.get(), error.data(), error.size())
                        != 0;
                    if (!made || line->mCancelled)
                        break;
                    line->endSentence();
                    if (line->mThroat != nullptr && !acted)
                        usual = line->mThroat->getUsual() / speed;
                }
                if (!made)
                    Log(Debug::Error) << "Failed to speak as " << line->mVoice.mName << ": " << error.data();
                if (made)
                    line->close();
                line->finish(!made);
            }

            lock.lock();
            mCurrent = nullptr;
        }
        lock.unlock();
        openmw_speech_close(model);
#endif
    }

    bool Speech::isReady(const Line& line)
    {
        Line& own = const_cast<Line&>(line);
        const std::lock_guard lock(own.mMutex);
        return own.mFinished || static_cast<float>(own.mSamples.size()) >= sLead * own.mRate * own.mVoice.mPitch;
    }

    bool Speech::hasFailed(const Line& line)
    {
        Line& own = const_cast<Line&>(line);
        const std::lock_guard lock(own.mMutex);
        return own.mFailed;
    }

    void Speech::cancel(Line& line)
    {
        line.mCancelled = true;
    }

    namespace
    {
        /// One channel of a recording, as much of it as a voice can need.
        std::vector<float> readRecording(const std::filesystem::path& path, int& rate)
        {
            constexpr std::size_t mostSeconds = 120;
            auto stream = std::make_unique<std::ifstream>(path, std::ios::binary);
            if (!*stream)
                throw std::runtime_error("Cannot open the file");
            FFmpegDecoder ffmpeg(nullptr, nullptr, false);
            ffmpeg.open(std::move(stream),
                VFS::Path::Normalized("recording" + Files::pathToUnicodeString(path.extension())));
            SoundDecoder& decoder = ffmpeg;
            ChannelConfig config;
            SampleType type;
            decoder.getInfo(&rate, &config, &type);
            if (rate <= 0)
                throw std::runtime_error("No sample rate");
            const std::size_t channels = framesToBytes(1, config, SampleType_UInt8);
            const std::size_t size = framesToBytes(1, config, type);

            std::vector<float> result;
            std::vector<char> data(4096 * size);
            while (result.size() < mostSeconds * rate)
            {
                const std::size_t frames = decoder.read(data.data(), data.size()) / size;
                if (frames == 0)
                    break;
                for (std::size_t i = 0; i < frames; ++i)
                {
                    float sum = 0;
                    for (std::size_t channel = 0; channel < channels; ++channel)
                    {
                        const std::size_t at = i * channels + channel;
                        if (type == SampleType_UInt8)
                            sum += (static_cast<float>(static_cast<unsigned char>(data[at])) - 128) / 128;
                        else if (type == SampleType_Int16)
                        {
                            std::int16_t value;
                            std::memcpy(&value, data.data() + at * sizeof(value), sizeof(value));
                            sum += static_cast<float>(value) / 32768;
                        }
                        else
                        {
                            float value;
                            std::memcpy(&value, data.data() + at * sizeof(value), sizeof(value));
                            sum += value;
                        }
                    }
                    result.push_back(sum / static_cast<float>(channels));
                }
            }
            return result;
        }
    }

    std::string Speech::makeVoice([[maybe_unused]] const std::filesystem::path& directory,
        [[maybe_unused]] const std::filesystem::path& userDirectory,
        [[maybe_unused]] const std::filesystem::path& recording,
        [[maybe_unused]] const std::filesystem::path& weights, [[maybe_unused]] const std::string& name)
    {
#ifdef OPENMW_HAS_SPEECH
        std::vector<float> samples;
        int rate = 0;
        try
        {
            samples = readRecording(recording, rate);
        }
        catch (const std::exception& e)
        {
            return std::string("the recording cannot be read: ") + e.what();
        }

        std::array<char, 1024> error{};
        std::vector<char> voice;
        float loudness = 0;
        const auto sink = [](void* user, const std::uint8_t* data, std::size_t length) {
            static_cast<std::vector<char>*>(user)->assign(data, data + length);
        };
        if (openmw_speech_make_voice(Files::pathToUnicodeString(directory).c_str(),
                Files::pathToUnicodeString(weights).c_str(), samples.data(), samples.size(), rate, sink, &voice,
                &loudness, error.data(), error.size())
            == 0)
            return error.data();

        // Under its name only when all of it is there.
        const std::filesystem::path path
            = userDirectory / "voices" / Files::pathFromUnicodeString(name + ".voice");
        std::filesystem::path part = path;
        part += ".part";
        std::error_code failure;
        std::filesystem::create_directories(path.parent_path(), failure);
        {
            std::ofstream stream(part, std::ios::binary);
            stream.write(voice.data(), static_cast<std::streamsize>(voice.size()));
            stream.close();
            if (!stream)
                return "the voice cannot be saved";
        }
        std::filesystem::rename(part, path, failure);
        if (failure)
            return "the voice cannot be saved: " + failure.message();
        // The last line for a voice counts.
        std::ofstream list(userDirectory / "loudness.txt", std::ios::app);
        list << name << ' ' << std::lround(loudness) << '\n';
        return {};
#else
        return "the game was built without speech";
#endif
    }

    std::shared_ptr<SoundDecoder> Speech::makeDecoder(std::shared_ptr<Line> line)
    {
        return std::make_shared<SpeechDecoder>(std::move(line));
    }
}
