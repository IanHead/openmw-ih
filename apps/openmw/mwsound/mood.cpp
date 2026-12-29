#include "mood.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace MWSound
{
    namespace
    {
        struct Sign
        {
            std::string_view mWords; // a star at the end stands for more letters
            Mood mMood;
            float mWeight;
        };

        constexpr Sign sSigns[] = {
            { "fool*", Mood::Angry, 1.5f }, { "scum", Mood::Angry, 2 }, { "get out", Mood::Angry, 1.5f },
            { "go away", Mood::Angry, 2 }, { "kill you", Mood::Angry, 2 }, { "n'wah*", Mood::Angry, 2 },
            { "fetcher*", Mood::Angry, 2 }, { "s'wit*", Mood::Angry, 2 }, { "how dare", Mood::Angry, 2.5f },
            { "insult*", Mood::Angry, 1 }, { "filth*", Mood::Angry, 1.5f }, { "leave me alone", Mood::Angry, 2 },
            { "get lost", Mood::Angry, 2 }, { "out of my way", Mood::Angry, 2 }, { "out of my sight", Mood::Angry, 2.5f },
            { "stupid", Mood::Angry, 1 }, { "idiot*", Mood::Angry, 1.5f }, { "coward*", Mood::Angry, 1 },
            { "i hate", Mood::Angry, 1.5f }, { "liar", Mood::Angry, 1.5f }, { "you'll pay", Mood::Angry, 2 },
            { "you will pay", Mood::Angry, 2 }, { "you will die", Mood::Angry, 2 }, { "prepare to die", Mood::Angry, 2 },
            { "wasting my time", Mood::Angry, 2 }, { "waste my time", Mood::Angry, 2 }, { "bother me", Mood::Angry, 1 },
            { "disgust*", Mood::Angry, 1 }, { "don't like you", Mood::Angry, 2 }, { "murderer", Mood::Angry, 1 },
            { "shut up", Mood::Angry, 2 }, { "damn", Mood::Angry, 1 }, { "traitor", Mood::Angry, 1 },
            { "break every bone", Mood::Angry, 2 }, { "nothing to say to you", Mood::Angry, 2 },

            { "died", Mood::Sad, 1 }, { "is dead", Mood::Sad, 1 }, { "are dead", Mood::Sad, 1 },
            { "alas", Mood::Sad, 1.5f }, { "sad", Mood::Sad, 1.5f }, { "sadly", Mood::Sad, 1.5f },
            { "grief", Mood::Sad, 1.5f }, { "griev*", Mood::Sad, 1.5f }, { "mourn*", Mood::Sad, 1.5f },
            { "weep*", Mood::Sad, 1.5f }, { "tears", Mood::Sad, 1 }, { "i'm sorry", Mood::Sad, 1 },
            { "i am sorry", Mood::Sad, 1 }, { "so sorry", Mood::Sad, 1.5f }, { "i miss", Mood::Sad, 1.5f },
            { "miss him", Mood::Sad, 1.5f }, { "miss her", Mood::Sad, 1.5f }, { "my poor", Mood::Sad, 1.5f },
            { "never see him", Mood::Sad, 1.5f }, { "never see her", Mood::Sad, 1.5f }, { "goodbye", Mood::Sad, 0.5f },
            { "never even", Mood::Sad, 0.5f }, { "terrible news", Mood::Sad, 1.5f }, { "tragic", Mood::Sad, 1.5f },
            { "tragedy", Mood::Sad, 1.5f }, { "heartbroken", Mood::Sad, 2 }, { "lost my", Mood::Sad, 1.5f },
            { "i regret", Mood::Sad, 1 }, { "all is lost", Mood::Sad, 2 }, { "no hope", Mood::Sad, 1.5f },
            { "my late", Mood::Sad, 1 }, { "rest in peace", Mood::Sad, 1.5f }, { "lonely", Mood::Sad, 1 },
            { "my brother", Mood::Sad, 0.5f }, { "my son", Mood::Sad, 0.5f }, { "my daughter", Mood::Sad, 0.5f },
            { "my husband", Mood::Sad, 0.5f }, { "my wife", Mood::Sad, 0.5f }, { "my sister", Mood::Sad, 0.5f },

            { "help me", Mood::Afraid, 1.5f }, { "i'm afraid of", Mood::Afraid, 2 }, { "i'm scared", Mood::Afraid, 2 },
            { "so scared", Mood::Afraid, 2 }, { "frighten*", Mood::Afraid, 1.5f }, { "terrif*", Mood::Afraid, 1.5f },
            { "don't hurt me", Mood::Afraid, 3 }, { "don't kill me", Mood::Afraid, 3 }, { "spare me", Mood::Afraid, 2 },
            { "spare my life", Mood::Afraid, 3 }, { "mercy", Mood::Afraid, 1 }, { "please, don't", Mood::Afraid, 1.5f },
            { "please don't", Mood::Afraid, 1.5f }, { "save me", Mood::Afraid, 1.5f }, { "save us", Mood::Afraid, 1.5f },
            { "going to die", Mood::Afraid, 1.5f }, { "kill me", Mood::Afraid, 1 }, { "they're coming", Mood::Afraid, 2 },
            { "something is out there", Mood::Afraid, 2 }, { "did you hear that", Mood::Afraid, 1.5f },
            { "nightmare*", Mood::Afraid, 0.5f }, { "horrible", Mood::Afraid, 0.5f },

            { "thank you", Mood::Friendly, 1.5f }, { "thanks", Mood::Friendly, 1 }, { "welcome", Mood::Friendly, 1 },
            { "warmest", Mood::Friendly, 1 }, { "friend", Mood::Friendly, 1 }, { "my friend", Mood::Friendly, 0.5f },
            { "wonderful", Mood::Friendly, 1.5f }, { "glad", Mood::Friendly, 1 }, { "pleased", Mood::Friendly, 1 },
            { "pleasure", Mood::Friendly, 1 }, { "my dear", Mood::Friendly, 1 }, { "happy", Mood::Friendly, 1 },
            { "excellent", Mood::Friendly, 1.5f }, { "delight*", Mood::Friendly, 1.5f }, { "well met", Mood::Friendly, 1.5f },
            { "good to see you", Mood::Friendly, 2 }, { "congratulations", Mood::Friendly, 2 },
            { "well done", Mood::Friendly, 1.5f }, { "splendid", Mood::Friendly, 1.5f }, { "honor*", Mood::Friendly, 0.5f },
            { "you came back", Mood::Friendly, 1.5f }, { "i love", Mood::Friendly, 1 }, { "grateful", Mood::Friendly, 1.5f },
            { "sweet", Mood::Friendly, 0.5f }, { "good day", Mood::Friendly, 1 }, { "greetings", Mood::Friendly, 0.5f },
            { "you've done", Mood::Friendly, 0.5f }, { "good luck", Mood::Friendly, 1 }, { "marvelous", Mood::Friendly, 1.5f },
            { "good work", Mood::Friendly, 1.5f }, { "great", Mood::Friendly, 0.5f }, { "of course", Mood::Friendly, 0.5f },
        };

        bool isPart(char c)
        {
            return (c >= 'a' && c <= 'z') || c == '\'' || static_cast<unsigned char>(c) >= 128;
        }

        /// "Not welcome" is not a welcome.
        bool isDenied(std::string_view before)
        {
            if (before.size() > 14)
                before.remove_prefix(before.size() - 14);
            if (const auto end = before.find_last_of(".!?;:,"); end != std::string_view::npos)
                before.remove_prefix(end + 1);
            constexpr std::string_view words[] = { "not ", "n't ", "no ", "never ", "hardly ", "isn't ", "without " };
            return std::ranges::any_of(
                words, [&](std::string_view word) { return before.find(word) != std::string_view::npos; });
        }
    }

    namespace
    {
        // Upper case makes no difference, and what stands in brackets or between stars is not said.
        std::vector<std::string> findWords(std::string_view text)
        {
            std::vector<std::string> words;
            bool inside = false;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                char c = text[i];
                if (c == '[' || c == '<' || c == '*')
                {
                    const char closing = c == '[' ? ']' : c == '<' ? '>' : '*';
                    const auto end = text.find(closing, i + 1);
                    if (end != std::string_view::npos)
                        i = end;
                    inside = false;
                    continue;
                }
                if (c >= 'A' && c <= 'Z')
                    c += 'a' - 'A';
                const bool part = isPart(c) || (c >= '0' && c <= '9');
                if (part && !inside)
                    words.emplace_back();
                if (part)
                    words.back() += c;
                inside = part;
            }
            return words;
        }

        bool isDrawnOut(std::string_view word)
        {
            for (std::size_t i = 2; i < word.size(); ++i)
                if (word[i] >= 'a' && word[i] <= 'z' && word[i] == word[i - 1] && word[i] == word[i - 2])
                    return true;
            return false;
        }

        bool isSound(std::string_view word)
        {
            constexpr std::string_view sounds[] = { "belch", "burp", "chuckle", "cough", "cry", "gasp", "giggle", "groan",
                "growl", "growwl", "grunt", "gulp", "hiccough", "hiccup", "hiss", "howl", "humm", "laugh", "laughter",
                "moan", "pant", "purr", "roar", "scream", "sigh", "snarl", "sneeze", "sniff", "sniffle", "snore",
                "snort", "sob", "squeak", "wheeze", "whimper", "whistle", "whistling", "yawn", "yell", "yelp" };
            constexpr std::string_view cries[] = { "ack", "ah", "aha", "ahh", "aw", "bah", "boo", "eek", "eh", "er", "ha",
                "hah", "haha", "hahaha", "hahahaha", "hee", "heh", "hehe", "hm", "ho", "hoo", "hooah", "huh",
                "huhh", "huhhah", "hughah", "hughahh", "hunh", "oh", "oho", "oi", "ooh", "ooph", "oof", "ouch", "ow",
                "pah", "phew", "rar", "ugh", "uh", "um", "umm", "whoa", "woo" };
            if (word.starts_with('\''))
                word.remove_prefix(1);
            if (word.empty() || isDrawnOut(word) || std::ranges::find(cries, word) != std::end(cries))
                return true;
            for (const std::string_view ending : { "", "s", "es" })
                if (word.ends_with(ending)
                    && std::ranges::find(sounds, word.substr(0, word.size() - ending.size())) != std::end(sounds))
                    return true;
            // Not a number, a letter by itself or a word of another language.
            if (std::ranges::any_of(word, [](char c) { return c < 'a' || c > 'z'; }))
                return false;
            if (word.find_first_of("aeiouy") == std::string_view::npos)
                return true;
            // Letters that no word has together, except for a few that were taken from elsewhere.
            constexpr std::string_view grunts[] = { "rgh", "rrh", "ggh", "ngh", "ghn", "gnh", "ghp", "ghh", "ggah", "rgah",
                "grrf", "wggh", "awwgh", "rarh", "hrar", "rragah" };
            constexpr std::string_view others[] = { "burgh", "igh", "ough", "ngho", "orrh", "yrrh" };
            const auto isIn = [&](std::string_view part) { return word.find(part) != std::string_view::npos; };
            if (std::ranges::any_of(others, isIn))
                return false;
            if (word.ends_with("agh") || std::ranges::any_of(grunts, isIn))
                return true;
            return word.size() <= 7 && word != "triumph" && word != "nymph"
                && (word.ends_with("mph") || word.ends_with("mphf") || word.ends_with("mpfh") || word.ends_with("lph"));
        }
    }

    bool isOnlySounds(std::string_view text)
    {
        return std::ranges::all_of(findWords(text), isSound);
    }

    bool hasDrawnOutWord(std::string_view text)
    {
        return std::ranges::any_of(findWords(text), isDrawnOut);
    }

    Mood guessMood(std::string_view text, const MoodClues& clues)
    {
        std::string lower(text);
        for (char& c : lower)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        const std::string_view all = lower;

        std::array<float, 5> scores{}; // scorn is what is left when somebody dislikes the player
        const auto add = [&](Mood mood, float weight) { scores[static_cast<std::size_t>(mood)] += weight; };
        for (const Sign& sign : sSigns)
        {
            std::string_view words = sign.mWords;
            const bool open = words.ends_with('*');
            if (open)
                words.remove_suffix(1);
            for (auto at = all.find(words); at != std::string_view::npos; at = all.find(words, at + 1))
            {
                const auto end = at + words.size();
                if ((at > 0 && isPart(all[at - 1])) || (!open && end < all.size() && isPart(all[end])))
                    continue;
                if (sign.mMood == Mood::Friendly && isDenied(all.substr(0, at)))
                    add(Mood::Angry, 0.5f);
                else
                    add(sign.mMood, sign.mWeight);
                break; // once is enough
            }
        }

        const bool loud = all.find('!') != std::string_view::npos;
        if (clues.mHostile)
            add(Mood::Angry, 2);
        if (clues.mHurt)
            add(Mood::Afraid, 1);
        if (clues.mDisposition >= 70)
            add(Mood::Friendly, clues.mDisposition >= 85 ? 1.5f : 1);
        else if (clues.mDisposition <= 30)
            add(Mood::Angry, clues.mDisposition <= 15 ? 1.5f : 1);

        const auto best = std::max_element(scores.begin() + 1, scores.end());
        float second = 0;
        for (auto i = scores.begin() + 1; i != scores.end(); ++i)
            if (i != best)
                second = std::max(second, *i);
        // A long explanation has some of these words by chance.
        const float needed = 1.5f + std::min(static_cast<float>(all.size()) / 600, 1.5f) - (loud ? 0.5f : 0.f);
        if (*best >= needed && *best >= second + 0.5f)
            return static_cast<Mood>(best - scores.begin());
        const float kind = std::max({ scores[static_cast<std::size_t>(Mood::Friendly)],
            scores[static_cast<std::size_t>(Mood::Sad)], scores[static_cast<std::size_t>(Mood::Afraid)] });
        return clues.mDisposition <= 30 && !clues.mHostile && kind < 1 ? Mood::Scornful : Mood::Plain;
    }

    std::string_view getMoodName(Mood mood)
    {
        constexpr std::string_view names[] = { "plain", "friendly", "angry", "sad", "afraid", "scornful" };
        return names[static_cast<std::size_t>(mood)];
    }
}
