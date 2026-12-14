/*
 * as_audio_win.c - playback on Windows with waveOut (winmm): IEEE float when the mapper
 * takes it, 16-bit PCM otherwise; four buffers of 1024 frames; a thread refills each buffer
 * the moment the device returns it (CALLBACK_EVENT). The stop flag is read and written with
 * Interlocked operations; any allocation or the thread failing closes what was opened.
 *
 * MIT License. See LICENSE.
 */
#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "as_audio_plat.h"

#define NBUF 4
#define FRAMES 1024

struct as_audio {
    HWAVEOUT wo;
    HANDLE event, thread;
    WAVEHDR hdr[NBUF];
    float *fbuf[NBUF];
    short *sbuf[NBUF];
    float *mix;
    int pcm16;
    volatile LONG stop;
    as_audio_cb cb;
    void *user;
};

static void fill(as_audio *a, int i) {
    WAVEHDR *h = &a->hdr[i];
    if (a->pcm16) {
        int k;
        a->cb(a->user, a->mix, FRAMES);
        for (k = 0; k < 2 * FRAMES; k++) {
            float v = a->mix[k] * 32767.0f;
            a->sbuf[i][k] = (short)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)(v >= 0 ? v + .5f : v - .5f));
        }
    } else {
        a->cb(a->user, a->fbuf[i], FRAMES);
    }
    h->dwFlags &= ~(DWORD)WHDR_DONE;
    waveOutWrite(a->wo, h, sizeof *h);
}

static int stopping(as_audio *a) { return InterlockedCompareExchange(&a->stop, 0, 0) != 0; }

static DWORD WINAPI feeder(LPVOID p) {
    as_audio *a = (as_audio *)p;
    int i;
    for (i = 0; i < NBUF; i++) fill(a, i);
    while (!stopping(a)) {
        WaitForSingleObject(a->event, 50);
        for (i = 0; i < NBUF && !stopping(a); i++)
            if (a->hdr[i].dwFlags & WHDR_DONE) fill(a, i);
    }
    return 0;
}

/* whatever was opened, in reverse */
static void release(as_audio *a) {
    int i;
    if (a->wo) {
        waveOutReset(a->wo);
        for (i = 0; i < NBUF; i++)
            if (a->hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(a->wo, &a->hdr[i], sizeof a->hdr[i]);
        waveOutClose(a->wo);
    }
    for (i = 0; i < NBUF; i++) free(a->hdr[i].lpData);
    if (a->event) CloseHandle(a->event);
    free(a->mix);
    free(a);
}

static int open_format(as_audio *a, int pcm16) {
    WAVEFORMATEX f;
    memset(&f, 0, sizeof f);
    f.wFormatTag = pcm16 ? WAVE_FORMAT_PCM : 3; /* 3: WAVE_FORMAT_IEEE_FLOAT */
    f.nChannels = 2;
    f.nSamplesPerSec = 48000;
    f.wBitsPerSample = pcm16 ? 16 : 32;
    f.nBlockAlign = (WORD)(f.nChannels * f.wBitsPerSample / 8);
    f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
    return waveOutOpen(&a->wo, WAVE_MAPPER, &f, (DWORD_PTR)a->event, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR;
}

as_audio *as_audio_open(as_audio_cb cb, void *user, char *why, size_t cap) {
    as_audio *a;
    int i;
    const char *off = getenv("ACUENS_SYNTH_NO_AUDIO");
    if (off && *off && *off != '0') {
        snprintf(why, cap, "audio off (ACUENS_SYNTH_NO_AUDIO)");
        return NULL;
    }
    if (!waveOutGetNumDevs()) {
        snprintf(why, cap, "no audio output device");
        return NULL;
    }
    a = (as_audio *)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cb = cb;
    a->user = user;
    a->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!a->event || (!open_format(a, 0) && !(a->pcm16 = open_format(a, 1)))) {
        snprintf(why, cap, "waveOut refused 48 kHz stereo");
        a->wo = NULL;
        release(a);
        return NULL;
    }
    a->mix = (float *)calloc(2 * FRAMES, sizeof(float));
    if (!a->mix) {
        snprintf(why, cap, "out of memory");
        release(a);
        return NULL;
    }
    for (i = 0; i < NBUF; i++) {
        size_t bytes = a->pcm16 ? 2 * FRAMES * sizeof(short) : 2 * FRAMES * sizeof(float);
        void *mem = calloc(1, bytes);
        if (!mem) {
            snprintf(why, cap, "out of memory");
            release(a);
            return NULL;
        }
        if (a->pcm16) a->sbuf[i] = (short *)mem;
        else a->fbuf[i] = (float *)mem;
        memset(&a->hdr[i], 0, sizeof a->hdr[i]);
        a->hdr[i].lpData = (LPSTR)mem;
        a->hdr[i].dwBufferLength = (DWORD)bytes;
        if (waveOutPrepareHeader(a->wo, &a->hdr[i], sizeof a->hdr[i]) != MMSYSERR_NOERROR) {
            snprintf(why, cap, "waveOut would not prepare its buffers");
            release(a);
            return NULL;
        }
    }
    a->thread = CreateThread(NULL, 0, feeder, a, 0, NULL);
    if (!a->thread) {
        snprintf(why, cap, "no audio thread");
        release(a);
        return NULL;
    }
    SetThreadPriority(a->thread, THREAD_PRIORITY_TIME_CRITICAL);
    return a;
}

void as_audio_close(as_audio *a) {
    if (!a) return;
    InterlockedExchange(&a->stop, 1);
    if (a->thread) {
        SetEvent(a->event);
        WaitForSingleObject(a->thread, INFINITE);
        CloseHandle(a->thread);
    }
    release(a);
}

double as_audio_latency(const as_audio *a) { return a ? (double)(NBUF - 1) * FRAMES / 48000.0 : 0; }
const char *as_audio_backend(void) { return "waveOut"; }
#endif
