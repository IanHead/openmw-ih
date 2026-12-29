#ifndef GAME_SOUND_SPEECH_H
#define GAME_SOUND_SPEECH_H

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "mood.hpp"
#include "throat.hpp"

namespace VFS
{
    class Manager;
}

namespace MWSound
{
    struct SoundDecoder;

    struct SpeechVoice
    {
        std::string mName;
        float mPitch = 1.f; // with the size of the speaker
        ThroatSettings mThroat;
        std::string mEffect;
        bool mExact = false; // spoken without feeling
        std::optional<Mood> mMood = {};
        float mFeeling = 1; // how strongly it is heard
    };

    /// Makes speech from text with a small neural network, on a thread of its own.
    class Speech
    {
    public:
        using Voice = SpeechVoice;

        /// What the lists say about somebody.
        struct Choice
        {
            std::string mVoice;
            bool mExact = false; // the voice as it was recorded, no faster or slower for anybody
            ThroatSettings mThroat;
            std::optional<Mood> mMood; // always the same
            std::string mEffect;
        };

        struct VoiceInfo
        {
            std::string mName;
            std::string mDescription;
            bool mOwn = false; // made by the player
        };

        /// One line being made. The audio can be heard before all of it is there.
        class Line;

        /// \param directory holds the model, the voices and the lists
        /// \param userDirectory the player's own voices and lists, which count most
        Speech(const std::filesystem::path& directory, const std::filesystem::path& userDirectory,
            const VFS::Manager& vfs);
        ~Speech();

        /// False if it was built without, or if the processor or the files don't allow it.
        static bool isSupported(const std::filesystem::path& directory);

        /// \param id the person, who always gets the same voice
        Voice findVoice(std::string_view id, std::string_view race, bool female) const;

        /// Whom races without a voice of their own sound like, all with m or f.
        void setRelatives(std::map<std::string, std::string, std::less<>>&& relatives) { mRelatives = std::move(relatives); }

        /// Whether this person has a voice chosen by name.
        bool hasOwnVoice(std::string_view id, bool creature) const;

        /// \param who a race with m or f, or the id of a person, which may have stars
        /// \param kind the race of the person, with m or f, or nothing
        Choice getChoice(std::string_view who, std::string_view kind, bool female) const;
        /// How a word is said.
        struct WordInfo
        {
            std::string mWord;
            std::string mSpoken; // the way it is written for the voices
            bool mOwn; // the player's
            bool mGiven; // comes with the game or a mod, perhaps said in another way
        };
        std::vector<WordInfo> getWords() const;
        /// Saves how a word is said, as it is written if \a spoken is empty. False if it cannot be a word.
        bool setWord(std::string_view word, std::string_view spoken);
        /// Forgets what the player has set for a word.
        void resetWord(std::string_view word);
        /// Speaks with a word that is not saved.
        void tryWord(std::string_view word, std::string_view spoken, const std::function<void()>& speak);
        /// The part of the text that can be found in what somebody says.
        static std::string toWord(std::string_view text);

        /// The same without what the player has chosen.
        Choice getGivenChoice(std::string_view who, std::string_view kind, bool female);
        /// Counts from the next line on.
        void setChoice(std::string_view who, const Choice& choice);
        /// Back to what comes with the game and the mods.
        void resetChoice(std::string_view who);
        /// Reads the lists again, and the voices when they are needed.
        void reload();

        std::vector<VoiceInfo> getVoices() const;
        /// Whether an id fits a name from the lists, in which a star stands for anything.
        static bool fits(std::string_view pattern, std::string_view id);
        const std::filesystem::path& getDirectory() const { return mDirectory; }
        const std::filesystem::path& getUserDirectory() const { return mUserDirectory; }

        /// Makes a voice of the player from a recording of somebody, which takes some seconds. Can run on any thread.
        /// \param weights Kyutai's model file, which has the part that copies voices
        /// \return what went wrong, or nothing
        static std::string makeVoice(const std::filesystem::path& directory,
            const std::filesystem::path& userDirectory, const std::filesystem::path& recording,
            const std::filesystem::path& weights, const std::string& name);

        /// Starts to make a line. Null if there is nothing to say.
        /// \param urgent goes before the lines that wait, and has the current one given up
        std::shared_ptr<Line> speak(const Voice& voice, std::string_view text, bool urgent);

        /// Whether enough is there to play without a gap.
        static bool isReady(const Line& line);
        static bool hasFailed(const Line& line);
        static void cancel(Line& line);
        /// The line is given up when the decoder goes.
        static std::shared_ptr<SoundDecoder> makeDecoder(std::shared_ptr<Line> line);

        /// The text as it is spoken: without stage directions, and with names written the way they sound.
        std::string toSpoken(std::string_view text) const;

    private:
        std::filesystem::path mDirectory;
        std::filesystem::path mUserDirectory;
        const VFS::Manager& mVFS;
        std::map<std::string, Choice, std::less<>> mChoices;
        std::vector<std::pair<std::string, Choice>> mPatterns; // names with a star, the longest first
        std::map<std::string, Choice, std::less<>> mGivenChoices; // without the player's own
        std::vector<std::pair<std::string, Choice>> mGivenPatterns;
        std::map<std::string, std::string, std::less<>> mRelatives;
        std::map<std::string, float, std::less<>> mLoudness;
        std::map<std::string, std::string, std::less<>> mDescriptions;
        struct Word
        {
            std::string mWritten, mSpoken;
            bool mOwn = false;
        };
        std::map<std::string, Word, std::less<>> mWords, mGivenWords;
        bool mReadingOwn = false;
        std::size_t mLongestWord = 0;

        std::mutex mMutex;
        std::condition_variable mWake;
        std::deque<std::shared_ptr<Line>> mWaiting;
        std::shared_ptr<Line> mCurrent;
        bool mQuit = false;
        bool mForgetVoices = false;
        std::thread mThread;

        void readLists();
        /// Puts a line in the place of the one for \a name in one of the player's lists. An empty one takes it out.
        void saveLine(std::string_view file, std::string_view name, std::string_view line) const;
        void addPattern(std::string&& name, const Choice& choice);
        void saveChoice(std::string_view who, const Choice* choice) const;
        void readVoices(std::istream& stream);
        void readWords(std::istream& stream);
        void readLoudness(std::istream& stream);
        const Choice* findKind(std::string_view kind, bool female) const;
        const Choice* findOwn(std::string_view id, bool creature) const;
        void run();
    };
}

#endif
