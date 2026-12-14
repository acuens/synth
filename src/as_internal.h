/*
 * as_internal.h - shared internals of the Acuens Synth core: deterministic math, the
 * PRNG, envelopes, stereo buses, and the interfaces between the six DSP modules.
 *
 * Determinism: the render path calls no libm transcendental function. sin, cos, exp, log,
 * pow and tanh below are polynomials evaluated in IEEE double with a fixed order of
 * operations; sqrt is correctly rounded by IEEE 754 everywhere. Built with -ffp-contract=off
 * (no fused multiply-add), a score renders to the same bits on every platform.
 *
 * MIT License. See LICENSE.
 */
#ifndef AS_INTERNAL_H
#define AS_INTERNAL_H

#include "acuens_synth.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AS_SR 48000

/* files through the platform layer (as_os.c, the one source with platform headers): UTF-8
 * paths on every system (Windows: _wfopen), stdout without CRLF translation, and whole files
 * read into a buffer of their own size (a file larger than max: AS_ERR_ARG, nothing
 * allocated) */
FILE *as_os_fopen(const char *path, const char *mode);
FILE *as_os_stdout_binary(void);
int as_os_read_file(const char *path, size_t max, char **data, size_t *len);

/* a cold helper called from many places: one copy, not one per call site */
#if defined(__GNUC__) || defined(__clang__)
#define AS_NOINLINE __attribute__((noinline))
#else
#define AS_NOINLINE
#endif
/* a simple loop bound by memory, not arithmetic: no runtime unrolling (clang unrolls them at -O2,
 * gcc does not) */
#if defined(__clang__)
#define AS_NOUNROLL _Pragma("clang loop unroll(disable) vectorize(disable)")
#else
#define AS_NOUNROLL
#endif
/* code that runs once a render or once a command (parsing, scheduling, printing): compiled
 * for size; the DSP loops stay optimized for speed */
#ifndef AS_COLD
#if defined(__clang__)
#define AS_COLD __attribute__((cold, minsize))
#elif defined(__GNUC__)
#define AS_COLD __attribute__((cold))
#else
#define AS_COLD
#endif
#endif
#define AS_PI 3.141592653589793
#define AS_PI_2 1.5707963267948966
#define AS_TAU 6.283185307179586
#define AS_INV_TAU 0.15915494309189535
#define AS_LN2 0.6931471805599453
#define AS_LN10 2.302585092994046

/* ------------------------------------------------------------------ math */

static inline double as_absd(double x) { return x < 0 ? -x : x; }
static inline double as_mind(double a, double b) { return a < b ? a : b; }
static inline double as_maxd(double a, double b) { return a > b ? a : b; }
static inline double as_clampd(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }
static inline double as_ramp(double x) { return x < 0 ? 0 : x > 1 ? 1 : x; } /* clip to [0, 1] */

/* nearest integer, halves away from zero */
static inline long as_lround(double x) { return x >= 0 ? (long)(x + 0.5) : -(long)(-x + 0.5); }
static inline double as_rint(double x) { return (double)(int64_t)(x >= 0 ? x + 0.5 : x - 0.5); }

/* sin and cos: the argument reduced to [-pi, pi] by a two-part 2 pi (exact for |x| < 2^27
 * 2 pi), then near-minimax polynomials (|error| < 2.5e-9, below -170 dB): the fast kernels,
 * inlined in the instruments' inner loops */
static inline double as_reduce(double x) {
    double k = as_rint(x * AS_INV_TAU);
    return (x - k * 6.283185243606567) - k * 6.357301909411278e-08;
}
/* Estrin's scheme: short dependency chains, so that independent voices overlap in the CPU */
static inline double as_sin_k(double r) { /* r in [-pi, pi] */
    double x = r * r, x2 = x * x, x4 = x2 * x2;
    double q0 = 0.9999999992646957 + x * -0.16666665931489305, q1 = 0.008333321353773968 + x * -0.00019840536648369175;
    double q2 = 2.75358999591354e-06 + x * -2.4729261804967706e-08;
    return r * ((q0 + x2 * q1) + x4 * (q2 + x2 * 1.3614612215384625e-10));
}
static inline double as_cos_k(double r) {
    double x = r * r, x2 = x * x, x4 = x2 * x2;
    double q0 = 1.000000000934096 + x * -0.4999999966555345, q1 = 0.04166666071141154 + x * -0.001388884805566555;
    double q2 = 2.4800158800471748e-05 + x * -2.752936231449968e-07, q3 = 2.0565884481515972e-09 + x * -9.618750240747431e-12;
    return (q0 + x2 * q1) + x4 * (q2 + x2 * q3);
}
static inline double as_sinf(double x) { return as_sin_k(as_reduce(x)); }
static inline void as_sincosf(double x, double *s, double *c) {
    double r = as_reduce(x);
    *s = as_sin_k(r);
    *c = as_cos_k(r);
}

/* e^x for x <= 0 (decays, gains): x = k ln 2 + r, |r| <= ln 2 / 2, Taylor to r^11 */
static inline double as_exp_k(double x) {
    double k, r, p;
    union { double d; uint64_t u; } b;
    if (x < -708.0) return 0.0;
    if (x > 709.0) x = 709.0;
    k = as_rint(x * 1.4426950408889634);
    r = (x - k * 6.93147180369123816490e-01) - k * 1.90821492927058770002e-10;
    {
        double r2 = r * r, r4 = r2 * r2, r8 = r4 * r4;
        double q0 = 1.0 + r, q1 = 0.5 + r * (1.0 / 6.0), q2 = 1.0 / 24.0 + r * (1.0 / 120.0), q3 = 1.0 / 720.0 + r * (1.0 / 5040.0);
        double q4 = 1.0 / 40320.0 + r * (1.0 / 362880.0), q5 = 1.0 / 3628800.0 + r * (1.0 / 39916800.0);
        p = (q0 + r2 * q1) + r4 * (q2 + r2 * q3) + r8 * (q4 + r2 * q5);
    }
    b.u = (uint64_t)((int64_t)k + 1023) << 52;
    return p * b.d;
}
static inline double as_tanh_k(double x) {
    double e, ax = x < 0 ? -x : x;
    if (ax > 19.0) return x < 0 ? -1.0 : 1.0;
    if (ax < 1e-5) return x;
    e = as_exp_k(-2.0 * ax);
    e = (1.0 - e) / (1.0 + e);
    return x < 0 ? -e : e;
}

/* the same functions out of line (as_fft.c), for everything that is not an inner loop */
double as_sin(double x);
double as_cos(double x);
void as_sincos(double x, double *s, double *c);
void as_sincos_precise(double x, double *s, double *c); /* Taylor to x^24 after reduction: FFT twiddles */
double as_exp(double x);
double as_log(double x); /* natural log, x > 0 (x <= 0 gives -745) */
double as_log10(double x);
double as_pow(double x, double y);
double as_tanh(double x);
double as_hz(double midi);
double as_db_to_gain(double db);
double as_gain_to_db(double g);

/* e^(-rate * n / SR) for n = 0, 1, 2 ...: a geometric sequence, one multiply a sample */
typedef struct as_decay { double v, k; } as_decay;
as_decay as_decay_init(double rate);
static inline double as_decay_next(as_decay *d) {
    double v = d->v;
    d->v *= d->k;
    return v;
}

/* a unit phasor turning by w radians a sample: sin(w n + p) and cos(w n + p) */
typedef struct as_phasor { double c, s, kc, ks; long n; double w, p; } as_phasor;
as_phasor as_phasor_init(double w, double p);
void as_phasor_resync(as_phasor *q);
static inline void as_phasor_next(as_phasor *q) {
    double c = q->c * q->kc - q->s * q->ks, s = q->s * q->kc + q->c * q->ks;
    q->c = c;
    q->s = s;
    if ((++q->n & 4095) == 0) as_phasor_resync(q);
}

/* ------------------------------------------------------------------ PRNG */

/* SplitMix64 seeds xoshiro256**; never libc rand() */
typedef struct as_rng { uint64_t s[4]; int has_spare; double spare; } as_rng;
static inline uint64_t as_splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static inline uint64_t as_rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
void as_rng_seed(as_rng *r, uint64_t seed); /* as_fft.c */
uint64_t as_rng_next(as_rng *r);
double as_rng_u01(as_rng *r);
double as_rng_uniform(as_rng *r, double a, double b);
double as_rng_normal(as_rng *r);
uint64_t as_seed_mix(uint64_t seed, uint64_t a, uint64_t b); /* a seed for stream (a, b) of a render seed */

/* ------------------------------------------------------------------ envelopes */

typedef struct as_pt { double t, v; } as_pt;
/* piecewise linear through pts (sorted by t), constant outside (numpy.interp) */
double as_env(const as_pt *pts, int n, double t);
/* number of samples of d seconds */
static inline long as_len(double seconds) { return as_lround(seconds * AS_SR); }

/* ------------------------------------------------------------------ buses */

/* stereo bus: interleaved float, n frames */
typedef struct as_bus { float *lr; long n; } as_bus;
int as_bus_alloc(as_bus *b, long n);
/* not zeroed: the task that writes the bus zeroes it (as_bus_zero), on its own thread */
int as_bus_alloc_raw(as_bus *b, long n);
void as_bus_free(as_bus *b);
void as_bus_zero(as_bus *b);
/* bus[start + i] += x[i] * gain, mono x panned (gains sqrt(1 - p), sqrt(1 + p)) */
void as_put_mono(as_bus *b, long start, const double *x, long len, double gain, double pan);
/* stereo x (interleaved); swap: channels exchanged; pan applied only when nonzero */
void as_put_stereo(as_bus *b, long start, const double *x, long len, double gain, double pan, int swap);
void as_bus_add(as_bus *dst, const as_bus *src, double gain);
double as_bus_rms(const as_bus *b);
double as_buf_rms(const float *lr, long n);
/* vector operations over n2 floats (as_reverb.c) */
void as_vscale(float *x, long n2, double g);
void as_vaxpby(float *y, double b, const float *x, double a, long n2);              /* y = a x + b y */
void as_vdrive(float *dst, const float *src, long n2, double a, double b, double drive); /* a x + b tanh(drive x) */
void as_vsum(float *dst, const float *const *src, const double *g, int k, long n2);  /* sum of g[j] src[j] */
void as_venv(float *lr, long n, const as_pt *p, int np);                           /* frames times env(t) */
/* frames times a + b ramp((t - t0) / w) for w > 0, a + b ramp((t0 - t) / -w) for w < 0 */
void as_vfade(float *lr, long n, double t0, double w, double a, double b);
double as_venergy(const float *x, long a, long b); /* sum of squares of frames [a, b) */

/* ------------------------------------------------------------------ FFT (as_fft.c) */

/* complex radix-2 FFT, split real and imaginary arrays; the plan is read-only once made and
 * may be shared by threads */
typedef struct as_fft_plan { int logn, n, shared; double *twr, *twi; uint32_t *rev; } as_fft_plan;
as_fft_plan *as_fft_plan_new(int logn); /* 1 <= logn <= 22 */
void as_fft_plan_free(as_fft_plan *p);
/* in place; inverse also divides by n */
void as_fft(const as_fft_plan *p, double *re, double *im, int inverse);

/* plans of every size a render needs (sharing one twiddle table), made before any task runs */
typedef struct as_plans { as_fft_plan *p[23]; double *twr, *twi; } as_plans;
int as_plans_make(as_plans *ps, int logn_lo, int logn_hi);
void as_plans_free(as_plans *ps);
const as_fft_plan *as_plans_get(const as_plans *ps, int logn);

/* zero-phase Butterworth magnitude: (1 + (f/hi)^(2 order))^-1/2, times the high-pass
 * (1 + (lo/f)^(2 order))^-1/2 when lo > 0 (0 at DC); hi <= 0: no low-pass */
double as_bw_response(double f, double lo, double hi, int order);

/* Zero-phase band shaping of a stereo float buffer in place, by overlap-add of 2^logn-point
 * FFT blocks (the kernel's two sides within a quarter block each). */
int as_shape(const as_plans *ps, float *lr, long n, double lo, double hi, int order);
/* the same into dst (dst may equal src) with a gain */
int as_shape_to(const as_plans *ps, const float *src, float *dst, long n, double lo, double hi, int order, double gain,
                const as_executor *ex);

/* Linear convolution of a stereo input with a stereo impulse (hl, hr, nh), by overlap-add:
 * y[ch] += conv(a * x[ch] + b * x[1 - ch], h[ch]) for the input frames [x0, x1); the impulse
 * is shaped by as_bw_response(lo, hi, order) in the same FFT (lo = hi = 0: not shaped).
 * Output beyond y's n frames is dropped. */
int as_convolve(const as_plans *ps, const float *x, long n, long x0, long x1, double a, double b, const double *hl,
                const double *hr, long nh, double lo, double hi, int order, float *y);

/* the 6-band energy shares of a stereo buffer (mono sum, Hann-windowed 2^14 blocks) */
void as_bands6(const as_plans *ps, const float *lr, long n, int rate, double out[AS_BANDS]);

/* ------------------------------------------------------------------ noise bank (as_fft.c) */

/* Band-limited Gaussian noise, periodic, RMS 1: one buffer per (lo, hi, order), made in the
 * frequency domain. A voice reads it from a random offset, wrapping around. */
enum {
    AS_NZ_KICK, AS_NZ_SNARE_SNAP, AS_NZ_SNARE_HI, AS_NZ_WIRE, AS_NZ_AIR, AS_NZ_ROOM, AS_NZ_HAT_EDGE, AS_NZ_HAT_TOP,
    AS_NZ_HAT_MID, AS_NZ_TOM, AS_NZ_SHIM_HI, AS_NZ_SHIM_LO, AS_NZ_SWEEP_A, AS_NZ_SWEEP_B, AS_NZ_COUNT
};
#define AS_NZ_LOG 17
#define AS_NZ_LEN (1L << AS_NZ_LOG)
typedef struct as_noise_bank { float *buf[AS_NZ_COUNT]; } as_noise_bank;
int as_noise_bank_make(as_noise_bank *nb, const as_plans *ps, uint64_t seed, const as_executor *ex);
void as_noise_bank_free(as_noise_bank *nb);
/* x[i] (+)= g * noise[(off + i) mod len] */
void as_noise_read(const as_noise_bank *nb, int which, uint64_t off, double *x, long n);

/* ------------------------------------------------------------------ voices (as_voice.c) */

typedef struct as_vctx { const as_noise_bank *nb; as_rng rng; } as_vctx;

/* lengths in samples of each voice's output */
long as_v_kick(as_vctx *v, int large, double *out);             /* mono, as_len(.36) */
long as_v_snare(as_vctx *v, double *out);                       /* stereo, as_len(.445) */
long as_v_hat(as_vctx *v, int opened, int full, double *out);   /* mono */
long as_v_tom(as_vctx *v, double f0, double release, double *out);
long as_v_shimmer(as_vctx *v, double dur, int rev, double *out);/* stereo */
long as_v_sweep(as_vctx *v, double *out);                       /* stereo, 2.53 s */
long as_v_sub_tail(double *out);                                /* mono, .85 s */
long as_v_pulse(as_vctx *v, double m, double vel, double *out); /* stereo, .344 s */
long as_v_bass(as_vctx *v, double m, double accent, double gate, double opening, double *out); /* mono */
long as_v_pane(as_vctx *v, double m, double dur, double loud, double attack, double tail, double brilliance,
               double *out);                                    /* stereo */
long as_v_crystal(double m, double dur, double stereo, double *out); /* stereo */
long as_v_ensemble(as_vctx *v, const int *notes, int n, double dur, double attack, double release, double bright,
                   double *out);                                /* stereo */
/* the six re-orchestrated lead voices (and the plain pulse); edition: AS_VOICE_* */
enum { AS_VOICE_PULSE = 0, AS_VOICE_FELT_EP, AS_VOICE_FM_GLASS, AS_VOICE_LOW_BRASS, AS_VOICE_TWIN_SAW,
       AS_VOICE_CLAV_PLUCK, AS_VOICE_POLY_HORIZON, AS_VOICE_COUNT };
extern const char *const as_voice_names[AS_VOICE_COUNT];
long as_v_lead(int voice, double m, int i, double *out);       /* stereo, .344 s, RMS .36 */

/* ------------------------------------------------------------------ reverb and space (as_reverb.c) */

typedef struct as_space {
    double rt, lo, hi, predelay;
    uint64_t seed;
} as_space;
/* the impulse of a space: two channels of nh samples; unit L2 noise per channel plus the four
 * early reflections, before the band shaping (which as_convolve applies) */
int as_space_impulse(const as_space *sp, double **hl, double **hr, long *nh);
/* y += space(x) for x's nonzero frames [x0, x1) (y and x: n frames) */
int as_space_apply(const as_plans *ps, const as_space *sp, const float *x, long n, long x0, long x1, float *y);
/* mid + w (x - mid) */
void as_width(float *lr, long n, double w);

/* ------------------------------------------------------------------ master (as_master.c) */

/* K-weighted loudness of interleaved stereo at rate: the integrated value (LUFS), or -70.0
 * below the absolute gate */
double as_loudness_i(const float *lr, long n, int rate);
double as_true_peak(const float *lr, long n); /* linear, 4x oversampled */
double as_sample_peak(const float *lr, long n);

/* the master chain's score-dependent automation and the loudness targets */
#define AS_ENV_MAX 16
typedef struct as_master_plan {
    as_pt side[AS_ENV_MAX];
    int nside;
    as_pt trim[AS_ENV_MAX];
    int ntrim;
    double target_lufs, max_tp;
    int fixed_gain;  /* 1: apply gain_db, measure nothing */
    double gain_db;
} as_master_plan;
/* masters mix (n frames, not modified) into out (allocated) */
int as_master_run(const as_plans *ps, const as_master_plan *mp, const float *mix, long n, as_master_out *out,
                  const as_executor *ex);

/* ------------------------------------------------------------------ sfx (as_sfx.c via acuens_sfx.h) */

/* ------------------------------------------------------------------ utility */

int as_parallel(const as_executor *ex, as_task_fn fn, void **args, int n);
double as_now(void);

#endif /* AS_INTERNAL_H */
