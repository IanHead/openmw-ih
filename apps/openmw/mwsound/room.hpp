#ifndef GAME_SOUND_ROOM_H
#define GAME_SOUND_ROOM_H

namespace MWSound
{
    /// How the space around the listener echoes. Silent by default, as the open air.
    struct Room
    {
        float mLevel = 0; ///< 0 to 1
        float mDecay = 0.5f; ///< Seconds until the echo has faded by 60 dB
        float mDistance = 3; ///< To the walls, in metres
        float mBrightness = 0.5f; ///< How much of the high tones the walls return

        bool operator==(const Room&) const = default;
    };
}

#endif
