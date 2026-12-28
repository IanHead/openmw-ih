#ifndef OPENMW_EXTERN_SPEECH_H
#define OPENMW_EXTERN_SPEECH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* Needs a processor with AVX2 and FMA on x86. */

    typedef struct openmw_speech openmw_speech;

    /* The directory holds what getmodel.py makes. NULL on failure, with the reason in error. */
    openmw_speech* openmw_speech_open(const char* directory, char* error, size_t size);
    void openmw_speech_close(openmw_speech* speech);
    int openmw_speech_sample_rate(const openmw_speech* speech);

    /* Adds a voice from the contents of a .voice file. 0 on failure, with the reason in error. */
    int openmw_speech_add_voice(const openmw_speech* speech, const char* voice, const uint8_t* data, size_t length,
        char* error, size_t size);

    /* Takes mono audio as it is made, on another thread. 0 stops the speech. */
    typedef int (*openmw_speech_sink)(void* user, const float* samples, size_t count);

    /* Speaks the text, returning when all of it has been made. 0 on failure, with the reason in error. */
    int openmw_speech_say(const openmw_speech* speech, const char* voice, const char* text, uint64_t seed,
        openmw_speech_sink sink, void* user, char* error, size_t size);

    /* Makes a voice from mono audio of one person, 10 to 30 seconds. The weights are Kyutai's own model file, which has
       the part that copies voices. The sink gets the contents of a .voice file, on this thread, and loudness the value
       for loudness.txt. Takes a while. 0 on failure, with the reason in error. */
    int openmw_speech_make_voice(const char* directory, const char* weights, const float* samples, size_t count,
        int rate, void (*sink)(void* user, const uint8_t* data, size_t length), void* user, float* loudness,
        char* error, size_t size);

#ifdef __cplusplus
}
#endif

#endif
