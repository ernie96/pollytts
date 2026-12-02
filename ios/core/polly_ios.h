/* C interface to the speech engines for the iOS speech extension (Swift imports this through the
 * extension's bridging header). The engines run in this process on the ahead-of-time translated
 * ARM code; no other process is started.
 *
 * Threads: polly_speak blocks until the utterance ends and may run on any one thread at a time;
 * polly_stop may be called from any thread while it runs. */
#ifndef POLLY_IOS_H
#define POLLY_IOS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PollyEngines PollyEngines;

enum {
    POLLY_SPEAK_DONE = 0,
    POLLY_SPEAK_STOPPED = 1,
    POLLY_SPEAK_ENGINE_ERROR = 2, /* failed part way; some audio may have been delivered */
    POLLY_SPEAK_FAILED = -1       /* nothing was spoken */
};

/* Called once before the first audio of an utterance. Return 0 to stop. */
typedef int (*polly_start_fn)(void* context, int sample_rate);
/* Called with 16-bit mono PCM as it is produced. Return 0 to stop. */
typedef int (*polly_audio_fn)(void* context, const int16_t* samples, size_t count);

/* bundle_dir: folder laid out like bundle\ (madeleine_ntts, kindle_ivona_android, common).
 * state_dir: a writable folder for engine state. Returns NULL when no voice was found; the reason
 * is copied into error (always NUL-terminated when error_size > 0). */
PollyEngines* polly_create(const char* bundle_dir, const char* state_dir, char* error, size_t error_size);
void polly_destroy(PollyEngines* engines);

/* Starts the voice's engine if needed and loads the voice. Returns 1 on success. */
int polly_load(PollyEngines* engines, const char* voice_id, char* error, size_t error_size);

/* Speaks UTF-8 text. rate and pitch: 1.0 is normal (the engine clamps out-of-range values). */
int polly_speak(PollyEngines* engines, const char* voice_id, double rate, double pitch, const char* text,
                polly_start_fn on_start, polly_audio_fn on_audio, void* context, char* error, size_t error_size);

/* Stops the utterance being spoken. Returns at once. */
void polly_stop(PollyEngines* engines);

#ifdef __cplusplus
}
#endif

#endif
