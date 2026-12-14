/*
 * as_audio_plat.h - real-time playback, as thin as it gets: one output stream, 48 kHz,
 * stereo float, pulled by a callback on the backend's own thread.
 *
 *   Windows  waveOut (winmm), four buffers of 1024 frames, an event wakes the feeder thread
 *   Linux    ALSA through dlopen("libasound.so.2") at run time: the program does not link
 *            libasound, and without it (or without a device) it opens no stream and the
 *            studio browses, analyses and exports in silence
 *   macOS    AudioQueue (AudioToolbox), three buffers of 1024 frames
 *
 * Environment: ACUENS_SYNTH_NO_AUDIO=1 opens no stream (tests, headless machines);
 * ACUENS_SYNTH_ALSA=<soname> loads another ALSA library name (Linux).
 *
 * MIT License. See LICENSE.
 */
#ifndef AS_AUDIO_PLAT_H
#define AS_AUDIO_PLAT_H

#include <stddef.h>

/* fills frames stereo frames (interleaved float) at 48 kHz; called on the audio thread */
typedef void (*as_audio_cb)(void *user, float *out, int frames);

typedef struct as_audio as_audio;
/* NULL when no stream could be opened; why then says what happened */
as_audio *as_audio_open(as_audio_cb cb, void *user, char *why, size_t cap);
void as_audio_close(as_audio *a);
double as_audio_latency(const as_audio *a); /* seconds from the callback to the speaker */
const char *as_audio_backend(void);         /* "waveOut", "ALSA", "AudioQueue" */

#endif /* AS_AUDIO_PLAT_H */
