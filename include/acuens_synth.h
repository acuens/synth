/*
 * acuens_synth.h - Acuens Synth 1.0, a pure C99 procedural audio engine.
 *
 * One public header, as_ prefix, no platform headers. The engine renders a score (one of the
 * nine built-in originals, or a plain-text .asynth file) into a 48 kHz stereo broadcast master:
 * physical and analog-style instruments, FFT convolution rooms, a zero-phase band shaper, a
 * saturating 1 ms lookahead limiter and an ITU-R BS.1770-4 loudness and true-peak meter that
 * sets the final gain. Every sample comes from the engine's own arithmetic (no libm
 * transcendental function in the render path): one score renders to the same bytes on every
 * run and on every platform built with -ffp-contract=off.
 *
 * Audio buffers are interleaved stereo float (L, R, L, R ...), frames = samples per channel.
 *
 * MIT License. See LICENSE.
 */
#ifndef ACUENS_SYNTH_H
#define ACUENS_SYNTH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AS_VERSION "1.0.0"
#define AS_RATE 48000        /* the engine's sample rate */
#define AS_MAX_SECONDS 300.0 /* the longest score the engine renders */

enum {
    AS_OK = 0,
    AS_ERR_NOMEM = -1,  /* out of memory */
    AS_ERR_PARSE = -2,  /* malformed score (the message says where) */
    AS_ERR_ARG = -3,    /* invalid argument */
    AS_ERR_IO = -4,     /* file could not be read or written */
    AS_ERR_FORMAT = -5  /* unsupported or malformed audio file */
};
const char *as_strerror(int err);

/* ------------------------------------------------------------------ presets */

/* The official collection: A1-A4 (Obsidian, A minor Dorian), B1-B5 (Glassline, C minor). */
typedef struct as_preset {
    const char *code;     /* "A1" */
    const char *stem;     /* "01_Obsidian_Core": file name without extension */
    const char *title;    /* "Obsidian Core" */
    const char *subtitle; /* UTF-8, the sound in a few words */
    const char *best_for; /* UTF-8, what it suits */
    const char *voice;    /* lead voice: pulse, felt_ep, fm_glass, low_brass, twin_saw, clav_pluck, poly_horizon */
    const char *key;      /* "A minor (Dorian)" */
    char series;          /* 'A' or 'B' */
} as_preset;

int as_preset_count(void);
const as_preset *as_preset_get(int index);
/* "A1", "a1", "01_Obsidian_Core" or "Obsidian Core"; -1 when unknown */
int as_preset_find(const char *name);

/* ------------------------------------------------------------------ scores */

typedef struct as_score as_score;

as_score *as_score_preset(int index);
/* Parses .asynth text (UTF-8). On error returns NULL and writes "line N: what" into err. */
as_score *as_score_parse(const char *text, size_t len, char *err, size_t errcap);
/* Reads and parses a file (at most 1 MiB). */
as_score *as_score_load(const char *path, char *err, size_t errcap);
void as_score_free(as_score *s);
/* Writes the score as .asynth text; returns the length it needs (excluding the final 0). */
size_t as_score_write(const as_score *s, char *buf, size_t cap);

enum { AS_UI_NONE = 0, AS_UI_OTP, AS_UI_BEAM, AS_UI_ENTROPY, AS_UI_UI, AS_UI_CUSTOM, AS_UI_COUNT };
const char *as_ui_name(int ui);            /* "none", "otp", "beam", "entropy", "ui", "custom" */
int as_ui_find(const char *name);          /* -1 when unknown */

typedef struct as_score_info {
    const char *title;
    const char *key;       /* "A minor" */
    const char *voice;
    const char *style;     /* obsidian, tight, punchy */
    double bpm, bar_seconds, length, end_time;  /* end_time: the hard stop (the last bar line) */
    double target_lufs, max_tp;
    int bars, act2, act3;  /* bars of harmony; the bars where act 2 and act 3 start */
    int key_root;          /* pitch class 0-11 */
    int ui;                /* AS_UI_*: the cue pack the score asks for */
    int cues;              /* cue lines in the score */
    long frames;           /* length * AS_RATE */
} as_score_info;
void as_score_get_info(const as_score *s, as_score_info *info);

/* ------------------------------------------------------------------ executor */

/* Optional parallelism, supplied by the host: run fn(args[i]) for every i < n, in any order
 * or at the same time, and return when all are done. The engine splits its work the same way
 * whatever the executor does, so the result does not depend on it. NULL: one after another. */
typedef void (*as_task_fn)(void *arg);
typedef struct as_executor {
    void *user;
    void (*run)(void *user, as_task_fn fn, void **args, int n);
} as_executor;

/* ------------------------------------------------------------------ rendering */

/* Stems: the mix before the master, summing exactly to it. */
enum { AS_STEM_DRUMS = 0, AS_STEM_BASS, AS_STEM_LEAD, AS_STEM_STRINGS, AS_STEM_REVERB, AS_STEM_UI, AS_STEM_COUNT };
const char *as_stem_name(int stem); /* "drums", "bass", "lead", "strings", "reverb", "ui" */

typedef struct as_render_opts {
    int ui;             /* AS_UI_*, or -1: the score's own */
    int set_targets;    /* 1: use target_lufs and max_tp below instead of the score's */
    double target_lufs, max_tp;
    int want_ui_mix;    /* 1: also master the mix with the UI cues (result.ui) */
    int keep_stems;     /* 1: keep the pre-master stems (result.stems) */
    int verify_sync;    /* 1: measure the beat and key transients (result.sync) */
    int levels;         /* 1: measure the stems' levels (result.stem_db) */
    int fixed_gain;     /* 1: the final gain is gain_db instead of min(target - I, max_tp - TP) */
    double gain_db;
    const as_executor *exec;
} as_render_opts;
void as_render_opts_init(as_render_opts *o); /* ui -1, everything else 0 */

typedef struct as_master_out {
    float *pcm;              /* frames * 2 */
    long frames;
    double lufs;             /* integrated loudness after the final gain */
    double true_peak;        /* dBTP after the final gain */
    double sample_peak;      /* largest |sample| */
    double gain_db;          /* the final gain: min(target - I, max_tp - TP) */
    double limiter_db;       /* deepest limiter attenuation, dB (<= 0) */
} as_master_out;

typedef struct as_sync_report {
    int beats;               /* grid points checked (81: every quarter second, 0 to 20 s) */
    int beat_max_lag;        /* largest transient lag, samples */
    double beat_min_corr;    /* weakest correlation of a beat window */
    int keys;                /* keystrokes checked (8 with the otp cues) */
    int key_max_lag;
    double key_min_corr;
    int events_on_grid;      /* 1: every sequencer note was placed on its exact sample */
} as_sync_report;

typedef struct as_result {
    long frames;
    as_master_out bgm;               /* the music alone */
    as_master_out ui;                /* with UI cues, when want_ui_mix (else pcm NULL) */
    float *stems[AS_STEM_COUNT];     /* when keep_stems; the UI stem is NULL without cues */
    double stem_db[AS_STEM_COUNT][6];/* stem level (dB RMS) per section: act 1, act 2, act 3, sting, tail, all */
    double ms_synth, ms_reverb, ms_master, ms_total; /* wall times, filled when the host sets as_set_clock */
    as_sync_report sync;
} as_result;

/* Renders a score. Returns AS_OK, AS_ERR_NOMEM or AS_ERR_ARG; free the result with as_result_free. */
int as_render(const as_score *s, const as_render_opts *o, as_result *r);
void as_result_free(as_result *r);

/* Masters a mix of stems again (mute / solo): gains[i] multiplies stems[i] (a stem may be
 * NULL), then the score's master chain and final gain. */
int as_remaster(const as_score *s, const float *const *stems, const double *gains, long frames, const as_render_opts *o,
                as_master_out *out);
void as_master_out_free(as_master_out *m);

/* A monotonic clock in seconds for the timings above (the core has no clock of its own). */
void as_set_clock(double (*clock)(void));

/* ------------------------------------------------------------------ analysis */

/* 6 bands: 20-90, 90-250, 250-700, 700-2500, 2500-8000, 8000-20000 Hz */
#define AS_BANDS 6
extern const double as_band_edges[AS_BANDS + 1];

typedef struct as_analysis {
    long frames;
    int rate;
    double seconds;
    double lufs;             /* integrated, BS.1770-4 (-70 LKFS absolute and -10 LU relative gates) */
    double true_peak;        /* dBTP, 4x oversampled */
    double sample_peak;      /* largest |sample| */
    double bands[AS_BANDS];  /* share of the energy, 0-1 */
} as_analysis;
/* lr: interleaved stereo at rate (any rate the K-weighting supports: 8 kHz - 384 kHz) */
int as_analyze(const float *lr, long frames, int rate, as_analysis *a);
double as_integrated_loudness(const float *lr, long frames, int rate);
double as_true_peak_db(const float *lr, long frames);

/* Loudness blocks for live meters: K-weighted mean square and true peak (linear) of every
 * 100 ms block; momentary loudness = -0.691 + 10 log10(mean of 4 blocks), short-term of 30. */
int as_meter_blocks(const float *lr, long frames, float **ms, float **tp, long *nblocks);
double as_power_db(double ms);   /* -0.691 + 10 log10(ms), -inf as -200 */

/* Spectrum of the 2^logn frames ending at pos: the 6 band levels (dB) and nbins
 * log-spaced bins from 20 Hz to 20 kHz (dB). */
typedef struct as_spectrum as_spectrum;
as_spectrum *as_spectrum_new(int logn);
void as_spectrum_free(as_spectrum *sp);
void as_spectrum_run(as_spectrum *sp, const float *lr, long frames, long pos, double band_db[AS_BANDS], float *bins,
                     int nbins);

/* ------------------------------------------------------------------ files */

enum { AS_FMT_WAV24 = 0, AS_FMT_WAV32F, AS_FMT_RAW_F32 };
const char *as_format_name(int fmt);   /* "wav24", "wav32", "raw-f32" */
int as_format_find(const char *name);  /* -1 when unknown */

/* Encodes interleaved stereo float as a WAV (24-bit PCM or 32-bit float) or raw f32le bytes.
 * Returns the bytes written to out (as_encoded_size bytes), 0 on error. */
size_t as_encoded_size(long frames, int fmt);
size_t as_encode(const float *lr, long frames, int rate, int fmt, uint8_t *out);
/* path "-" writes to stdout (binary). Returns AS_OK or AS_ERR_IO. */
int as_write_audio(const char *path, const float *lr, long frames, int rate, int fmt);
/* Reads a WAV (PCM 8/16/24/32-bit, float 32/64-bit, WAVE_FORMAT_EXTENSIBLE; mono is duplicated,
 * more channels keep the first two), at most 2^28 frames (AS_ERR_ARG beyond). Paths are UTF-8 on
 * every system. The caller frees *lr. */
int as_read_wav(const char *path, float **lr, long *frames, int *rate);
int as_decode_wav(const uint8_t *data, size_t n, float **lr, long *frames, int *rate);

void as_sha256(const void *data, size_t n, uint8_t out[32]);
void as_sha256_hex(const void *data, size_t n, char out[65]);

#ifdef __cplusplus
}
#endif
#endif /* ACUENS_SYNTH_H */
