/*
 * as_sfx.c - Acuens SFX: the interaction sounds, mixed in place. No allocation, no FFT, no
 * libm: a sine (folded to +-pi/2, Taylor to x^11) and an exponential (2^k times a Taylor
 * series) of its own, so that the sounds are the same bits everywhere.
 *
 * MIT License. See LICENSE.
 */
#include "acuens_sfx.h"

/* everything here runs a few times a second at most: compiled for size */
#if defined(__clang__)
#define SFX_COLD __attribute__((cold, minsize))
#elif defined(__GNUC__)
#define SFX_COLD __attribute__((cold))
#else
#define SFX_COLD
#endif

#define PI 3.141592653589793
#define TAU 6.283185307179586

SFX_COLD static double sn(double x) {
    double k = x * (1.0 / TAU), r, r2;
    k = (double)(long long)(k >= 0 ? k + .5 : k - .5);
    r = x - k * TAU;
    if (r > PI / 2) r = PI - r;
    else if (r < -PI / 2) r = -PI - r;
    r2 = r * r;
    return r * (1 + r2 * (-1.0 / 6 + r2 * (1.0 / 120 + r2 * (-1.0 / 5040 + r2 * (1.0 / 362880 + r2 * (-1.0 / 39916800))))));
}

SFX_COLD static double ex(double x) { /* x <= 0 here */
    double p = 1, t = 1;
    int k = 0, i;
    if (x < -700) return 0;
    while (x < -.5) {
        x += .6931471805599453;
        k++;
    }
    for (i = 1; i < 18; i++) {
        t *= x / i;
        p += t;
    }
    while (k--) p *= .5;
    return p;
}

SFX_COLD static long rnd(double x) { return x >= 0 ? (long)(x + .5) : -(long)(-x + .5); }

/* one sound at sample offset round(at * rate), panned (gains sqrt(1 -+ pan)) */
enum { S_TICK, S_CLICK, S_NOTE };
SFX_COLD static void voice(float *lr, long frames, int rate, int kind, double at, double f, double amp, double pan, double sharp) {
    double dur, w, k, e = 1, gl, gr, rate_decay, phr, pl, pr;
    long st, len, i;
    /* every public entry ends here: no buffer, no rate, or a time (NaN, or beyond a day either
     * way) no buffer reaches: nothing; a pan (NaN: centre) within -1 .. 1 */
    if (!lr || frames <= 0 || rate <= 0 || !(at * at < 1e10)) return;
    if (!(pan * pan <= 1)) pan = pan > 0 ? 1 : pan < 0 ? -1 : 0;
    dur = kind == S_TICK ? .022 : kind == S_CLICK ? .055 : .60 - sharp;
    w = TAU * f / rate;
    st = rnd(at * rate);
    len = rnd(dur * rate);
    rate_decay = kind == S_TICK ? 235 : kind == S_CLICK ? 92 : 7;
    phr = kind == S_NOTE ? .3 : 0;
    pl = 1 - pan;
    pr = 1 + pan;
    /* square roots of pl and pr by Newton (no libm) */
    gl = pl > 0 ? 1 : 0;
    gr = 1; /* pr >= 0: pan is clamped */
    for (i = 0; i < 30 && pl > 0; i++) gl = .5 * (gl + pl / gl);
    for (i = 0; i < 30; i++) gr = .5 * (gr + pr / gr);
    k = ex(-rate_decay / rate);
    for (i = 0; i < len; i++) {
        long o = st + i;
        double t = (double)i / rate, l, r, a = w * (double)i;
        if (o >= frames) break;
        if (o >= 0) {
            if (kind != S_NOTE) {
                /* two partials: the tick 0.65 + 0.35 at 2.1 f, the click 0.70 + 0.30 at 1.5 f
                 * with a 1.5 ms onset (the tick's factor 1 changes no bit) */
                static const double part[2][3] = {{.65, .35, 2.1}, {.70, .30, 1.5}};
                const double *q = part[kind];
                double ramp = kind == S_CLICK ? t / .0015 : 1;
                l = r = amp * (q[0] * sn(a) + q[1] * sn(q[2] * a)) * (ramp < 1 ? ramp : 1) * e;
            } else {
                double ramp = t / .004, g = amp * (ramp < 1 ? ramp : 1) * e, oct = .25 * sn(2 * a);
                l = (sn(a) + oct) * g;
                r = (sn(1.0025 * a + phr) + oct) * g;
            }
            lr[2 * o] += (float)(l * gl);
            lr[2 * o + 1] += (float)(r * gr);
        }
        e *= k;
    }
}

SFX_COLD void as_sfx_haptic_tick(float *lr, long frames, int rate, double at, double freq, double amp) {
    voice(lr, frames, rate, S_TICK, at, freq, amp, 0, 0);
}
SFX_COLD void as_sfx_click(float *lr, long frames, int rate, double at, double freq, double amp) {
    voice(lr, frames, rate, S_CLICK, at, freq, amp, 0, 0);
}
SFX_COLD static void chime(float *lr, long frames, int rate, double at, double f1, double f2, double amp, double pan) {
    voice(lr, frames, rate, S_NOTE, at, f1, amp, pan, 0);
    voice(lr, frames, rate, S_NOTE, at + .065, f2, amp, pan, .065);
}
SFX_COLD void as_sfx_bell_chime(float *lr, long frames, int rate, double at, double f1, double f2, double amp) {
    chime(lr, frames, rate, at, f1, f2, amp, 0);
}

SFX_COLD static double pw165(double u) { /* u^1.65 = u * u^0.65, u in [0, 1]: exp(0.65 ln u) */
    double l = 0, y, z;
    int i;
    if (u <= 0) return 0;
    if (u >= 1) return 1;
    /* ln u by Newton on e^y = u */
    y = -1;
    for (i = 0; i < 40; i++) {
        z = ex(y);
        y -= (z - u) / z;
        if (y > 0) y = 0;
    }
    l = y;
    return u * ex(.65 * l);
}

SFX_COLD static void crown(float *lr, long frames, int rate, double at, int n, double span, double gain, double pan) {
    int k;
    if (n > 1024) n = 1024;
    for (k = 0; k < n; k++) {
        double u = n > 1 ? (double)k / (n - 1) : 0;
        voice(lr, frames, rate, S_TICK, at + .015 + span * pw165(u), 1800 + k * 120.0, gain * (.22 + .06 * (1 - u)), pan, 0);
    }
}
SFX_COLD void as_sfx_crown(float *lr, long frames, int rate, double at, int n, double span, double gain) {
    crown(lr, frames, rate, at, n, span, gain, 0);
}
/* two clicks at a * g (.36 * a * g: as_sfx_latch passes g = 1, which changes no bit) */
SFX_COLD static void latch(float *lr, long frames, int rate, double at, double a, double g, double pan) {
    voice(lr, frames, rate, S_CLICK, at, 1500, .36 * a * g, pan, 0);
    voice(lr, frames, rate, S_CLICK, at + .045, 920, .40 * a * g, pan, 0);
}
SFX_COLD void as_sfx_latch(float *lr, long frames, int rate, double at, double gain) {
    latch(lr, frames, rate, at, gain, 1, 0);
}
SFX_COLD static void keys(float *lr, long frames, int rate, double at, int n, double step, double amp, double pan) {
    int k;
    if (n > 1024) n = 1024;
    for (k = 0; k < n; k++) voice(lr, frames, rate, S_CLICK, at + k * step, 2050 + (k % 4) * 170.0, amp, pan, 0);
}
SFX_COLD void as_sfx_keys(float *lr, long frames, int rate, double at, int n, double step, double amp) {
    keys(lr, frames, rate, at, n, step, amp, 0);
}

SFX_COLD void as_sfx_key_pair(int tonic_pc, int role, double *f1, double *f2) {
    /* MIDI notes of the two hand-tuned patterns: tonic C (0) and tonic A (9) */
    static const signed char cmin[4][2] = {{77, 84}, {79, 86}, {79, 91}, {79, 86}};
    static const signed char amin[4][2] = {{77, 84}, {81, 88}, {81, 93}, {83, 88}};
    int pc = ((tonic_pc % 12) + 12) % 12, dc = pc > 6 ? pc - 12 : pc, da = pc - 9;
    const signed char *p;
    int d;
    double m1, m2;
    if (!f1 || !f2) return;
    if (da < -6) da += 12;
    if (role < 0 || role >= AS_SFX_ROLES) role = 0;
    if ((dc < 0 ? -dc : dc) <= (da < 0 ? -da : da)) {
        p = cmin[role];
        d = dc;
    } else {
        p = amin[role];
        d = da;
    }
    m1 = p[0] + d;
    m2 = p[1] + d;
    /* 440 * 2^((m - 69) / 12) */
    *f1 = 440 * ex((m1 - 69 - 48) / 12 * .6931471805599453) * 16;
    *f2 = 440 * ex((m2 - 69 - 48) / 12 * .6931471805599453) * 16;
}

SFX_COLD static void cue(float *lr, long frames, int rate, const as_sfx_cue *c, int tonic, double ts, double gain, double pan,
                double delay, double g2) {
    double at = c->at * ts + delay, g = gain * g2, f1, f2, n = c->a;
    if (!(n >= 0 && n <= 1024)) n = 0; /* a count or a role: 0 .. 1024, NaN and the rest 0 */
    switch (c->type) {
    case AS_CUE_TICK: voice(lr, frames, rate, S_TICK, at, c->a, c->b * g, pan, 0); break;
    case AS_CUE_CLICK: voice(lr, frames, rate, S_CLICK, at, c->a, c->b * g, pan, 0); break;
    case AS_CUE_CHIME:
        if (c->b > 0) {
            f1 = c->a;
            f2 = c->b;
        } else {
            as_sfx_key_pair(tonic, (int)n, &f1, &f2);
        }
        chime(lr, frames, rate, at, f1, f2, c->c * g, pan);
        break;
    case AS_CUE_CROWN: crown(lr, frames, rate, at, (int)n, c->b * ts, c->c * g, pan); break;
    case AS_CUE_LATCH: latch(lr, frames, rate, at, c->c, g, pan); break;
    case AS_CUE_KEYS: keys(lr, frames, rate, at, (int)n, c->b * ts, c->c * g, pan); break;
    default: break;
    }
}

SFX_COLD void as_sfx_mix_cues(float *lr, long frames, int rate, const as_sfx_cue *cues, int n, int tonic_pc, double time_scale,
                     double gain, int flags) {
    static const double air[6][3] = {{.011, .10, -.5}, {.019, .08, .5}, {.029, .065, -.4}, {.041, .05, .4},
                                     {.053, .04, -.3}, {.071, .03, .3}};
    int i, k;
    if (!lr || !cues || n <= 0 || frames <= 0 || rate <= 0) return;
    for (i = 0; i < n; i++) {
        cue(lr, frames, rate, &cues[i], tonic_pc, time_scale, gain, 0, 0, 1);
        if (flags & AS_SFX_AIR)
            for (k = 0; k < 6; k++) cue(lr, frames, rate, &cues[i], tonic_pc, time_scale, gain, air[k][2], air[k][0], air[k][1]);
    }
}

static const as_sfx_cue PACK_OTP[] = {
    {2.000, AS_CUE_CROWN, 14, .52, 1},   {2.520, AS_CUE_CHIME, AS_SFX_LOGO, 0, .27},
    {6.000, AS_CUE_CLICK, 1850, .34, 0}, {6.075, AS_CUE_CHIME, AS_SFX_COPY, 0, .26},
    {8.000, AS_CUE_LATCH, 0, 0, 1},      {10.000, AS_CUE_CLICK, 1650, .30, 0},
    {11.500, AS_CUE_CHIME, AS_SFX_QR, 0, .28}, {12.500, AS_CUE_KEYS, 8, .25, .26},
    {14.500, AS_CUE_CHIME, AS_SFX_SAVE, 0, .26},
};
static const as_sfx_cue PACK_BEAM[] = {
    {2.000, AS_CUE_CROWN, 10, .40, 1},   {2.520, AS_CUE_CHIME, AS_SFX_LOGO, 0, .27},
    {4.000, AS_CUE_CLICK, 1750, .30, 0}, {4.500, AS_CUE_CLICK, 1900, .28, 0},
    {6.000, AS_CUE_CHIME, AS_SFX_COPY, 0, .26}, {8.000, AS_CUE_LATCH, 0, 0, 1},
    {9.000, AS_CUE_KEYS, 8, .25, .20},   {11.500, AS_CUE_CHIME, AS_SFX_QR, 0, .28},
    {14.000, AS_CUE_CLICK, 1650, .30, 0}, {14.500, AS_CUE_CHIME, AS_SFX_SAVE, 0, .26},
};
static const as_sfx_cue PACK_ENTROPY[] = {
    {2.000, AS_CUE_CROWN, 14, .52, 1},   {2.520, AS_CUE_CHIME, AS_SFX_LOGO, 0, .27},
    {4.000, AS_CUE_KEYS, 8, .125, .22},  {6.000, AS_CUE_CLICK, 1850, .34, 0},
    {6.075, AS_CUE_CHIME, AS_SFX_COPY, 0, .26}, {8.000, AS_CUE_LATCH, 0, 0, 1},
    {10.000, AS_CUE_KEYS, 8, .25, .24},  {12.000, AS_CUE_CHIME, AS_SFX_QR, 0, .28},
    {14.500, AS_CUE_CHIME, AS_SFX_SAVE, 0, .26},
};
static const as_sfx_cue PACK_UI[] = {
    {2.000, AS_CUE_CROWN, 12, .48, 1},   {2.520, AS_CUE_CHIME, AS_SFX_LOGO, 0, .27},
    {4.000, AS_CUE_CLICK, 2050, .28, 0}, {4.500, AS_CUE_CLICK, 2220, .28, 0},
    {5.000, AS_CUE_CLICK, 2390, .28, 0}, {6.000, AS_CUE_CHIME, AS_SFX_COPY, 0, .24},
    {8.000, AS_CUE_LATCH, 0, 0, 1},      {10.000, AS_CUE_CROWN, 10, .45, 1},
    {11.500, AS_CUE_CHIME, AS_SFX_QR, 0, .28}, {12.500, AS_CUE_KEYS, 8, .25, .24},
    {14.500, AS_CUE_CHIME, AS_SFX_SAVE, 0, .26},
};

SFX_COLD int as_sfx_pack(int pack, const as_sfx_cue **cues) {
    const as_sfx_cue *none;
    if (!cues) cues = &none;
    switch (pack) {
    case AS_SFX_PACK_OTP: *cues = PACK_OTP; return (int)(sizeof PACK_OTP / sizeof PACK_OTP[0]);
    case AS_SFX_PACK_BEAM: *cues = PACK_BEAM; return (int)(sizeof PACK_BEAM / sizeof PACK_BEAM[0]);
    case AS_SFX_PACK_ENTROPY: *cues = PACK_ENTROPY; return (int)(sizeof PACK_ENTROPY / sizeof PACK_ENTROPY[0]);
    case AS_SFX_PACK_UI: *cues = PACK_UI; return (int)(sizeof PACK_UI / sizeof PACK_UI[0]);
    default: *cues = 0; return 0;
    }
}

SFX_COLD void as_sfx_mix_cue_pack(float *lr, long frames, int rate, int pack, int tonic_pc, double time_scale, int flags) {
    const as_sfx_cue *c;
    int n = as_sfx_pack(pack, &c);
    as_sfx_mix_cues(lr, frames, rate, c, n, tonic_pc, time_scale, 1.0, flags);
}
