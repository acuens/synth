/*
 * as_audio_linux.c - playback on Linux through ALSA, loaded at run time: dlopen of
 * libasound.so.2 and dlsym of the functions used. The program links no libasound: on a
 * machine without it, or without a sound device, as_audio_open returns NULL and the studio
 * goes on in silence.
 *
 * A snd_pcm_t is not thread-safe: one thread, the feeder, makes every call on it once it is
 * open (wait, avail, write, recover, drop). It waits at most 40 ms at a time and writes only
 * what fits, so it sees a stop request within 40 ms, drops the stream itself and returns;
 * as_audio_close sets the flag (atomically), joins it, and only then closes the PCM.
 *
 * MIT License. See LICENSE.
 */
#if defined(__linux__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "as_audio_plat.h"

#define FRAMES 1024

/* the ALSA ABI used, declared here: no alsa/asoundlib.h at build time */
typedef struct snd_pcm snd_pcm_t;
enum { SND_PCM_STREAM_PLAYBACK = 0, SND_PCM_FORMAT_FLOAT_LE = 14, SND_PCM_ACCESS_RW_INTERLEAVED = 3 };
typedef int (*pcm_open_fn)(snd_pcm_t **, const char *, int, int);
typedef int (*pcm_set_params_fn)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned);
typedef long (*pcm_writei_fn)(snd_pcm_t *, const void *, unsigned long);
typedef int (*pcm_recover_fn)(snd_pcm_t *, int, int);
typedef int (*pcm_close_fn)(snd_pcm_t *);
typedef int (*pcm_drop_fn)(snd_pcm_t *);
typedef int (*pcm_wait_fn)(snd_pcm_t *, int);
typedef long (*pcm_avail_fn)(snd_pcm_t *);
typedef const char *(*strerror_fn)(int);

struct as_audio {
    void *lib;
    snd_pcm_t *pcm;
    pcm_writei_fn writei;
    pcm_recover_fn recover;
    pcm_close_fn close;
    pcm_drop_fn drop;
    pcm_wait_fn wait;
    pcm_avail_fn avail;
    pthread_t thread;
    int started;
    int stop; /* __atomic: the one word two threads share */
    as_audio_cb cb;
    void *user;
    float buf[2 * FRAMES];
};

static int stopping(as_audio *a) { return __atomic_load_n(&a->stop, __ATOMIC_ACQUIRE); }

/* the only thread that touches the PCM after open */
static void *feeder(void *p) {
    as_audio *a = (as_audio *)p;
    long have = 0, off = 0;
    while (!stopping(a)) {
        long n, room;
        int w;
        if (!have) {
            a->cb(a->user, a->buf, FRAMES);
            have = FRAMES;
            off = 0;
        }
        w = a->wait(a->pcm, 40); /* at most 40 ms, then look at the flag again */
        if (w == 0) continue;
        if (w < 0) {
            if (stopping(a) || a->recover(a->pcm, w, 1) < 0) break;
            continue;
        }
        room = a->avail(a->pcm);
        if (room < 0) {
            if (stopping(a) || a->recover(a->pcm, (int)room, 1) < 0) break;
            continue;
        }
        n = a->writei(a->pcm, a->buf + 2 * off, (unsigned long)(room < have ? room : have)); /* fits: does not block */
        if (n < 0) {
            if (stopping(a) || a->recover(a->pcm, (int)n, 1) < 0) break;
            continue;
        }
        off += n;
        have -= n;
    }
    a->drop(a->pcm);
    return NULL;
}

as_audio *as_audio_open(as_audio_cb cb, void *user, char *why, size_t cap) {
    const char *off = getenv("ACUENS_SYNTH_NO_AUDIO"), *soname = getenv("ACUENS_SYNTH_ALSA");
    as_audio *a;
    pcm_open_fn open_;
    pcm_set_params_fn set;
    strerror_fn errstr;
    int err;
    if (off && *off && *off != '0') {
        snprintf(why, cap, "audio off (ACUENS_SYNTH_NO_AUDIO)");
        return NULL;
    }
    a = (as_audio *)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cb = cb;
    a->user = user;
    a->lib = dlopen(soname && *soname ? soname : "libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!a->lib) {
        snprintf(why, cap, "no ALSA library (%s): silent mode", soname && *soname ? soname : "libasound.so.2");
        free(a);
        return NULL;
    }
    /* object-to-function pointer conversions through a union (ISO C) */
    {
        union { void *p; pcm_open_fn f; } u1;
        union { void *p; pcm_set_params_fn f; } u2;
        union { void *p; pcm_writei_fn f; } u3;
        union { void *p; pcm_recover_fn f; } u4;
        union { void *p; pcm_close_fn f; } u5;
        union { void *p; pcm_drop_fn f; } u6;
        union { void *p; strerror_fn f; } u7;
        union { void *p; pcm_wait_fn f; } u8;
        union { void *p; pcm_avail_fn f; } u9;
        u1.p = dlsym(a->lib, "snd_pcm_open");
        u2.p = dlsym(a->lib, "snd_pcm_set_params");
        u3.p = dlsym(a->lib, "snd_pcm_writei");
        u4.p = dlsym(a->lib, "snd_pcm_recover");
        u5.p = dlsym(a->lib, "snd_pcm_close");
        u6.p = dlsym(a->lib, "snd_pcm_drop");
        u7.p = dlsym(a->lib, "snd_strerror");
        u8.p = dlsym(a->lib, "snd_pcm_wait");
        u9.p = dlsym(a->lib, "snd_pcm_avail_update");
        open_ = u1.f;
        set = u2.f;
        a->writei = u3.f;
        a->recover = u4.f;
        a->close = u5.f;
        a->drop = u6.f;
        errstr = u7.f;
        a->wait = u8.f;
        a->avail = u9.f;
    }
    if (!open_ || !set || !a->writei || !a->recover || !a->close || !a->drop || !a->wait || !a->avail) {
        snprintf(why, cap, "the ALSA library lacks the PCM functions: silent mode");
        dlclose(a->lib);
        free(a);
        return NULL;
    }
    err = open_(&a->pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err >= 0) err = set(a->pcm, SND_PCM_FORMAT_FLOAT_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 80000);
    if (err < 0) {
        snprintf(why, cap, "no ALSA output (%s): silent mode", errstr ? errstr(err) : "error");
        if (a->pcm) a->close(a->pcm);
        dlclose(a->lib);
        free(a);
        return NULL;
    }
    if (pthread_create(&a->thread, NULL, feeder, a)) {
        snprintf(why, cap, "no audio thread");
        a->close(a->pcm);
        dlclose(a->lib);
        free(a);
        return NULL;
    }
    a->started = 1;
    return a;
}

void as_audio_close(as_audio *a) {
    if (!a) return;
    __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
    if (a->started) pthread_join(a->thread, NULL); /* the feeder drops the stream itself */
    a->close(a->pcm);
    dlclose(a->lib);
    free(a);
}

double as_audio_latency(const as_audio *a) { return a ? .08 : 0; }
const char *as_audio_backend(void) { return "ALSA"; }
#endif
