#include "apps/openmw/mwsound/mood.hpp"

#include <string_view>

#include <gtest/gtest.h>

namespace MWSound
{
    namespace
    {
        // All of them are lines of the game.
        TEST(MWSoundMoodTest, criesAreOnlySounds)
        {
            for (const std::string_view text : { "HAAAA!", "Unghaaaah!", "Argh!", "Hurrgah!", "Aughph!", "Krr- AWWGH!",
                     "Woo-hoo-hoo-hoo!", "Ha-ha!", "Hmmph!", "Umphf.", "Unulph!", "Grunt. Grunt. Grunt.", "Whistling.",
                     "Sniff, sniff.", "Purrs.", "[Wide yawn.]", "*Pfbbbbbbbt*", "Rrrarrwlll!", "Oomph!", "Hrarh!", "Harragh!", "" })
                EXPECT_TRUE(isOnlySounds(text)) << text;
        }

        TEST(MWSoundMoodTest, wordsAreNotOnlySounds)
        {
            for (const std::string_view text : { "Yes?", "Ugh! Disgusting!", "Hmm. Probably nothing.", "You n'wah!",
                     "Praise Vivec!", "Wet fur.", "Nord?", "To Sovngarde!", "Dagoth Ur.", "Not now.", "Rough night?", "Highness?", "Hey! Be careful!", "The stronghold.",
                     "Enough!", "A high cough, though.", "Triumph!", "100 gold.", "Stoopid.", "Scram, f'lah." })
                EXPECT_FALSE(isOnlySounds(text)) << text;
        }

        TEST(MWSoundMoodTest, whoDislikesThePlayerIsScornful)
        {
            constexpr std::string_view way = "The road to Balmora follows the river.";
            EXPECT_EQ(guessMood(way, { .mDisposition = 20 }), Mood::Scornful);
            EXPECT_EQ(guessMood(way, { .mDisposition = 50 }), Mood::Plain);
            EXPECT_EQ(guessMood("Get out of my sight, you filthy n'wah!", { .mDisposition = 20 }), Mood::Angry);
            EXPECT_EQ(guessMood("Alas, my poor brother died.", { .mDisposition = 20 }), Mood::Sad);
            EXPECT_EQ(guessMood("Thank you, my friend!", { .mDisposition = 20 }), Mood::Friendly);
        }

        TEST(MWSoundMoodTest, drawnOutWordsAreFound)
        {
            EXPECT_TRUE(hasDrawnOutWord("Ummm... pudding!"));
            EXPECT_TRUE(hasDrawnOutWord("Filthy Bosmer! AAAAAAYYYY."));
            EXPECT_FALSE(hasDrawnOutWord("Look, a tall mill... 1000 feet."));
        }
    }
}
