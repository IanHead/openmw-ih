#ifndef GAME_SOUND_MOOD_H
#define GAME_SOUND_MOOD_H

#include <string_view>

namespace MWSound
{
    /// How somebody feels while they speak.
    enum class Mood
    {
        Plain,
        Friendly,
        Angry,
        Sad,
        Afraid,
        Scornful, // cold, and never loud
    };

    struct MoodClues
    {
        int mDisposition = 50; // towards the player
        bool mHostile = false;
        bool mHurt = false;
    };

    /// Guesses from what is said and the clues. Plain, unless they are clear: a wrong feeling is worse than none.
    Mood guessMood(std::string_view text, const MoodClues& clues);

    std::string_view getMoodName(Mood mood);

    /// A cry, a grunt or a yawn, or the name of one, and no word besides. Made voices cannot do them.
    bool isOnlySounds(std::string_view text);
    /// Somebody screams or drawls a word, as in "Noooo!".
    bool hasDrawnOutWord(std::string_view text);
}

#endif
