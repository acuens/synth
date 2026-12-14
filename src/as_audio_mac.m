/*
 * as_audio_mac.m - playback on macOS with an AudioQueue (AudioToolbox): 48 kHz stereo float,
 * three buffers of 1024 frames refilled from the queue's own callback thread. The stop flag
 * is read and written atomically.
 *
 * MIT License. See LICENSE.
 */
#if defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "as_audio_plat.h"

#define NBUF 3
#define FRAMES 1024

struct as_audio {
    AudioQueueRef q;
    AudioQueueBufferRef buf[NBUF];
    as_audio_cb cb;
    void *user;
    int stop; /* __atomic */
};

static void refill(void *user, AudioQueueRef q, AudioQueueBufferRef b) {
    as_audio *a = (as_audio *)user;
    if (__atomic_load_n(&a->stop, __ATOMIC_ACQUIRE)) return;
    a->cb(a->user, (float *)b->mAudioData, FRAMES);
    b->mAudioDataByteSize = FRAMES * 2 * sizeof(float);
    AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

as_audio *as_audio_open(as_audio_cb cb, void *user, char *why, size_t cap) {
    AudioStreamBasicDescription f;
    as_audio *a;
    const char *off = getenv("ACUENS_SYNTH_NO_AUDIO");
    int i;
    if (off && *off && *off != '0') {
        snprintf(why, cap, "audio off (ACUENS_SYNTH_NO_AUDIO)");
        return NULL;
    }
    a = (as_audio *)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cb = cb;
    a->user = user;
    memset(&f, 0, sizeof f);
    f.mSampleRate = 48000;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 8;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 8;
    f.mChannelsPerFrame = 2;
    f.mBitsPerChannel = 32;
    if (AudioQueueNewOutput(&f, refill, a, NULL, NULL, 0, &a->q) != noErr) {
        snprintf(why, cap, "AudioQueue refused 48 kHz stereo float");
        free(a);
        return NULL;
    }
    for (i = 0; i < NBUF; i++) {
        if (AudioQueueAllocateBuffer(a->q, FRAMES * 2 * sizeof(float), &a->buf[i]) != noErr) {
            AudioQueueDispose(a->q, true);
            free(a);
            snprintf(why, cap, "no AudioQueue buffers");
            return NULL;
        }
        refill(a, a->q, a->buf[i]);
    }
    if (AudioQueueStart(a->q, NULL) != noErr) {
        AudioQueueDispose(a->q, true);
        free(a);
        snprintf(why, cap, "AudioQueue would not start");
        return NULL;
    }
    return a;
}

void as_audio_close(as_audio *a) {
    if (!a) return;
    __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
    AudioQueueStop(a->q, true);
    AudioQueueDispose(a->q, true);
    free(a);
}

double as_audio_latency(const as_audio *a) { return a ? (double)NBUF * FRAMES / 48000.0 : 0; }
const char *as_audio_backend(void) { return "AudioQueue"; }
#endif
