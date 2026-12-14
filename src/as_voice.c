/*
 * as_voice.c - the instruments of Acuens Synth, every one pure arithmetic: kicks, a snare
 * with three shell modes, wires and a gated room, hats, toms, shimmers and a sweep; the
 * pulse sequencer, the bass, the glass pane, crystal bells, a divided string ensemble; and
 * the six re-orchestrated lead voices of the collection.
 *
 * Each voice writes a fresh buffer (mono or interleaved stereo double) and returns its
 * length in samples. Noise comes from the band-limited bank (as_fft.c), read from a random
 * offset; every random draw comes from the caller's seeded PRNG.
 *
 * Fast paths: harmonic series by the Chebyshev recurrence sin((k+1)a) = 2 cos(a) sin(ka) -
 * sin((k-1)a), fixed-frequency partials by turning phasors, decays by geometric sequences,
 * and the strings by band-limited wavetables. The waveforms are the formulas below.
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"

#define T(n) ((double)(n) * (1.0 / AS_SR))
#define AS_MAX_NOTES 8

/* an iterator over a piecewise linear envelope for t increasing */
typedef struct envit { const as_pt *p; int n, i; } envit;
static double env_next(envit *e, double t) {
    if (t <= e->p[0].t) return e->p[0].v;
    while (e->i < e->n - 1 && t > e->p[e->i + 1].t) e->i++;
    if (e->i >= e->n - 1) return e->p[e->n - 1].v;
    {
        const as_pt *a = &e->p[e->i], *b = &e->p[e->i + 1];
        double span = b->t - a->t;
        return span > 0 ? a->v + (b->v - a->v) * (t - a->t) / span : b->v;
    }
}

static inline double nz(const as_noise_bank *nb, int which, uint64_t off, long n) {
    long mask = (which >= AS_NZ_SWEEP_A ? (1L << 17) : (1L << 16)) - 1;
    return nb->buf[which][((long)(off & (uint64_t)mask) + n) & mask];
}

static uint64_t noff(as_vctx *v) { return as_rng_next(&v->rng) >> 20; }

/* ------------------------------------------------------------------ drums */

AS_COLD long as_v_kick(as_vctx *v, int large, double *out) {
    static const as_pt big[] = {{0, 0}, {.002, .76}, {.025, 1}, {.058, .78}, {.099, .52}, {.151, .31}, {.215, .122},
                                {.295, .022}, {.355, 0}};
    static const as_pt tight[] = {{0, 0}, {.002, .55}, {.016, .96}, {.042, 1}, {.066, .93}, {.087, .2}, {.105, .06},
                                  {.127, 0}};
    long len = as_len(.36), n;
    envit e;
    as_decay d49 = as_decay_init(49), d21 = as_decay_init(21), d475 = as_decay_init(475), d19 = as_decay_init(19),
             d255 = as_decay_init(255), d25 = as_decay_init(25), d24 = as_decay_init(24), d187 = as_decay_init(187);
    uint64_t off = noff(v);
    double a = 0;
    e.p = large ? big : tight;
    e.n = large ? 9 : 8;
    e.i = 0;
    for (n = 0; n < len; n++) {
        double t = T(n), f, skin, beater, x;
        if (large) f = 48.7 + 132 * as_decay_next(&d49) + 27 * as_decay_next(&d21) + 450 * as_decay_next(&d475);
        else f = 42 + 100 * as_decay_next(&d19) + 197 * as_decay_next(&d255);
        a += AS_TAU * f / AS_SR; /* tone(): the running sum of the frequency */
        skin = .20 * as_sin(AS_TAU * t * (175 + 33 * as_decay_next(&d25))) * as_decay_next(&d24);
        beater = (.128 * nz(v->nb, AS_NZ_KICK, off, n) + .2 * as_sin(a * 3.1)) * as_decay_next(&d187);
        x = as_sin(a) + .095 * as_sin(a * 2 + .3) + skin + beater;
        out[n] = as_tanh(1.27 * x) * env_next(&e, t);
    }
    return len;
}

/* (mid + width * side) / sqrt(1 + width^2) with three independent reads */
typedef struct wide { int which; uint64_t m, l, r; double w, norm; } wide;
AS_COLD static wide wide_init(as_vctx *v, int which, double width) {
    wide w;
    w.which = which;
    w.m = noff(v);
    w.l = noff(v);
    w.r = noff(v);
    w.w = width;
    w.norm = 1.0 / sqrt(1 + width * width);
    return w;
}
static inline void wide_at(const as_noise_bank *nb, const wide *w, long n, double *l, double *r) {
    double mid = nz(nb, w->which, w->m, n);
    *l = (mid + w->w * nz(nb, w->which, w->l, n)) * w->norm;
    *r = (mid + w->w * nz(nb, w->which, w->r, n)) * w->norm;
}

AS_COLD long as_v_snare(as_vctx *v, double *out) {
    long len = as_len(.445), n, k;
    double a = 0, *head = (double *)malloc(sizeof(double) * (size_t)len * 2);
    wide wire = wide_init(v, AS_NZ_WIRE, .98), air = wide_init(v, AS_NZ_AIR, 2.3), cloud;
    uint64_t snap = noff(v), hi = noff(v);
    as_decay d34 = as_decay_init(34), d360 = as_decay_init(360), d12 = as_decay_init(12), d4 = as_decay_init(4),
             d14 = as_decay_init(14), d21 = as_decay_init(21), d42 = as_decay_init(42), d55 = as_decay_init(55),
             d39 = as_decay_init(39), d13 = as_decay_init(13), d6 = as_decay_init(6), d4b = as_decay_init(4);
    if (!head) {
        memset(out, 0, sizeof(double) * (size_t)len * 2);
        return len;
    }
    /* head (both channels) and the wires: the source of the room reflections */
    for (n = 0; n < len; n++) {
        double t = T(n), body, sn, tick, h, wl, wr, al, ar, we, ae;
        a += AS_TAU * (156.8 + 43 * as_decay_next(&d34) + 126 * as_decay_next(&d360)) / AS_SR;
        body = as_sin(a) * (.78 * as_decay_next(&d12) + .17 * as_decay_next(&d4));
        {
            double e14 = as_decay_next(&d14), e21 = as_decay_next(&d21);
            body += .37 * as_sin(1.109 * a + .37) * e14 + .16 * as_sin(2.18 * a) * e21;
        }
        sn = nz(v->nb, AS_NZ_SNARE_SNAP, snap, n) * as_decay_next(&d42) + .23 * nz(v->nb, AS_NZ_SNARE_HI, hi, n) * as_decay_next(&d55);
        tick = as_sin(AS_TAU * 306 * t) * as_decay_next(&d39);
        h = as_tanh(1.28 * (body + .24 * tick + .54 * sn));
        wide_at(v->nb, &wire, n, &wl, &wr);
        we = .149 * as_decay_next(&d13) + .098 * as_decay_next(&d6);
        wide_at(v->nb, &air, n, &al, &ar);
        ae = .114 * as_decay_next(&d4b) * as_ramp(t / .019);
        /* head + wire into head[] (the reflection source); everything into out */
        head[2 * n] = h + .6 * wl * we;
        head[2 * n + 1] = h + .6 * wr * we;
        out[2 * n] = h + wl * we + al * ae;
        out[2 * n + 1] = h + wr * we + ar * ae;
    }
    /* 19 early reflections, 7 - 88 ms, of (head + .6 wire) * e^-7t */
    for (k = 0; k < 19; k++) {
        double delay = as_rng_uniform(&v->rng, .007, .088), g = as_rng_uniform(&v->rng, -.182, .182);
        double p = as_rng_uniform(&v->rng, -.86, .86), gl = g * sqrt(1 - p), gr = g * sqrt(1 + p);
        long st = as_len(delay);
        as_decay d7 = as_decay_init(7);
        for (n = 0; n + st < len; n++) {
            double e = as_decay_next(&d7);
            out[2 * (n + st)] += gl * head[2 * n] * e;
            out[2 * (n + st) + 1] += gr * head[2 * n + 1] * e;
        }
    }
    /* the cloud around the drum's pitched resonance, then the 273 ms gate */
    cloud = wide_init(v, AS_NZ_ROOM, 3.1);
    {
        as_decay d32 = as_decay_init(3.2);
        for (n = 0; n < len; n++) {
            double t = T(n), cl, cr, e = .273 * as_ramp(t / .032) * as_decay_next(&d32), gate;
            wide_at(v->nb, &cloud, n, &cl, &cr);
            out[2 * n] += cl * e;
            out[2 * n + 1] += cr * e;
            gate = as_ramp((.273 - t) / .042);
            gate = (gate > 0 ? as_pow(gate, 1.2) : 0) * as_ramp(t / .001);
            out[2 * n] *= gate;
            out[2 * n + 1] *= gate;
        }
    }
    free(head);
    return len;
}

AS_COLD long as_v_hat(as_vctx *v, int opened, int full, double *out) {
    static const double fr[8] = {3741, 4953, 5819, 7050, 8093, 9672, 10839, 13075};
    long len = as_len(opened ? .23 : .149), n;
    double f0 = as_rng_uniform(&v->rng, .981, 1.019), tl = T(len - 1);
    uint64_t oe = noff(v), ot = noff(v), om = noff(v);
    as_phasor mod[8];
    double car[8];
    as_decay dop = as_decay_init(opened ? 21 : 39), d230 = as_decay_init(230), d160 = as_decay_init(160),
             d52 = as_decay_init(52);
    int k;
    for (k = 0; k < 8; k++) {
        mod[k] = as_phasor_init(AS_TAU * fr[k] * .364 / AS_SR, 0);
        car[k] = AS_TAU * f0 * fr[k] / AS_SR;
    }
    for (n = 0; n < len; n++) {
        double t = T(n), metal = 0, edge, top, s, e;
        for (k = 0; k < 8; k++) {
            metal += as_sin(car[k] * (double)n + .93 * mod[k].s);
            as_phasor_next(&mod[k]);
        }
        edge = nz(v->nb, AS_NZ_HAT_EDGE, oe, n) + .16 * metal;
        top = nz(v->nb, AS_NZ_HAT_TOP, ot, n);
        if (full) s = .25 * edge + 1.03 * top;
        else s = .44 * edge + .75 * nz(v->nb, AS_NZ_HAT_MID, om, n) + .18 * top;
        e = as_decay_next(&dop) + .98 * as_decay_next(&d230);
        if (full) {
            double g = (t - .023) / .016;
            s *= 1.17 + .48 * as_decay_next(&d160) + .48 * as_exp(-g * g);
        } else {
            s += (as_sin(AS_TAU * 4207 * t) + .51 * as_sin(AS_TAU * 8413 * t)) * .87 * as_decay_next(&d52);
        }
        out[n] = s * as_ramp(t / .0011) * e * as_ramp((tl - t) / .018);
    }
    return len;
}

AS_COLD long as_v_tom(as_vctx *v, double f0, double release, double *out) {
    long len = as_len(release), n;
    double a = 0;
    uint64_t off = noff(v);
    as_decay d37 = as_decay_init(3.7), d29 = as_decay_init(29), d240 = as_decay_init(240), d8 = as_decay_init(8),
             d63 = as_decay_init(63), drel = as_decay_init(2.65 / release);
    for (n = 0; n < len; n++) {
        double t = T(n), f, head, e8, edge;
        f = f0 * (.88 + .14 * as_decay_next(&d37) + .39 * as_decay_next(&d29)) + 125 * as_decay_next(&d240);
        a += AS_TAU * f / AS_SR;
        e8 = as_decay_next(&d8);
        head = as_sin(a) + .27 * as_sin(1.61 * a + .3) * e8 + .13 * as_sin(2.03 * a) * e8;
        edge = nz(v->nb, AS_NZ_TOM, off, n) * as_decay_next(&d63) * .21;
        out[n] = as_tanh(1.28 * (head + edge)) * as_ramp(t / .001) * as_decay_next(&drel) * as_ramp((release - t) / .072);
    }
    return len;
}

AS_COLD long as_v_shimmer(as_vctx *v, double dur, int rev, double *out) {
    long len = as_len(dur), n;
    wide hi = wide_init(v, AS_NZ_SHIM_HI, 1.45), lo = wide_init(v, AS_NZ_SHIM_LO, 1.8);
    as_decay d = as_decay_init(4.55 / dur);
    for (n = 0; n < len; n++) {
        double t = T(n), hl, hr, ll, lr, e;
        long o = rev ? len - 1 - n : n;
        wide_at(v->nb, &hi, n, &hl, &hr);
        wide_at(v->nb, &lo, n, &ll, &lr);
        e = as_decay_next(&d) * as_ramp(t / .004) * as_ramp((dur - t) / .051);
        out[2 * o] = (hl + .42 * ll) * e;
        out[2 * o + 1] = (hr + .42 * lr) * e;
    }
    return len;
}

long as_v_sweep(as_vctx *v, double *out) {
    const double dur = 2.53;
    long len = as_len(dur), n;
    int k;
    wide wa = wide_init(v, AS_NZ_SWEEP_A, 2), wb = wide_init(v, AS_NZ_SWEEP_B, 1.08);
    as_decay d11 = as_decay_init(1.1), d184 = as_decay_init(1.84);
    for (n = 0; n < len; n++) {
        double t = T(n), al, ar, bl, br, e1 = as_decay_next(&d11), e2 = as_decay_next(&d184), env;
        wide_at(v->nb, &wa, n, &al, &ar);
        wide_at(v->nb, &wb, n, &bl, &br);
        env = as_ramp(t / .041) * e2 * as_ramp((dur - t) / .5);
        out[2 * n] = (al + bl * e1) * env;
        out[2 * n + 1] = (ar + br * e1) * env;
    }
    /* 36 cascading resonators, each a gliding sine panned across the field, four at a time
     * under the one envelope they share */
    {
        double *env = (double *)malloc(sizeof(double) * (size_t)len), p[36], f0[36];
        as_decay d11b = as_decay_init(1.1), d184b = as_decay_init(1.84);
        if (!env) return len;
        for (n = 0; n < len; n++) {
            double t = T(n);
            env[n] = .071 * as_decay_next(&d11b) * as_ramp(t / .041) * as_decay_next(&d184b) * as_ramp((dur - t) / .5);
        }
        for (k = 0; k < 36; k++) {
            p[k] = as_rng_uniform(&v->rng, -1, 1);
            f0[k] = as_rng_uniform(&v->rng, 2090, 2790);
        }
        for (k = 0; k < 36; k += 4) {
            double ph[4] = {0, 0, 0, 0}, gl[4], gr[4];
            as_phasor lfo[4];
            int q;
            for (q = 0; q < 4; q++) {
                gl[q] = sqrt(1 - p[k + q]);
                gr[q] = sqrt(1 + p[k + q]);
                lfo[q] = as_phasor_init(4.0 / AS_SR, p[k + q] * 6);
            }
            for (n = 0; n < len; n++) {
                double t = T(n), l = 0, r = 0;
                for (q = 0; q < 4; q++) {
                    double fq = f0[k + q] * (1 + .26 * t + .019 * lfo[q].s), sv;
                    ph[q] += AS_TAU * fq / AS_SR;
                    sv = as_sin(ph[q] + 5 * p[k + q]);
                    l += gl[q] * sv;
                    r += gr[q] * sv;
                    as_phasor_next(&lfo[q]);
                }
                out[2 * n] += l * env[n];
                out[2 * n + 1] += r * env[n];
            }
        }
        free(env);
    }
    return len;
}

/* ------------------------------------------------------------------ the sequencer and the bass */

AS_COLD long as_v_pulse(as_vctx *v, double m, double vel, double *out) {
    static const as_pt amp_pts[] = {{0, 0}, {.006, .35}, {.028, .74}, {.064, 1}, {.109, .9}, {.144, .69}, {.178, .38},
                                    {.207, .16}, {.248, .045}, {.34, 0}};
    static const double osc[2][3] = {{-.0028, 1.30, -.18}, {.0104, -1.30, .18}};
    long len = as_len(.344), n;
    double f = as_hz(m), phase = as_rng_uniform(&v->rng, -.22, .22), lp[19];
    int o, i;
    for (i = 2; i <= 18; i++) {
        double x = i * f / 4070.0, x2 = x * x;
        lp[i] = sqrt(1.0 / (1 + x2 * x2));
    }
    memset(out, 0, sizeof(double) * (size_t)len * 2);
    for (o = 0; o < 2; o++) {
        double fo = f * (1 + osc[o][0]), gl = .555 * sqrt(1 - osc[o][2]), gr = .555 * sqrt(1 + osc[o][2]);
        double coef[19];
        as_phasor vib = as_phasor_init(AS_TAU * 4 / AS_SR, 0);
        as_decay d11 = as_decay_init(11);
        for (n = 0; n < len; n++) {
            double t = T(n), a = AS_TAU * fo * t + osc[o][1] + phase + .021 * vib.s, s1, c1, sp, sc, wave, harm;
            if ((n & 31) == 0) {
                /* the duty cycle drifts at 2.7 Hz: its Fourier weights sin(pi duty i) / i
                 * are refreshed every 32 samples (0.67 ms) */
                double duty = .5 + .021 * as_sin(AS_TAU * 2.7 * t + phase), ds, dc, s0 = 0, s_1, s_2;
                as_sincos(AS_PI * duty, &ds, &dc);
                s_1 = ds; /* sin(pi duty * 1) */
                s_2 = 0;  /* sin(0) */
                (void)s0;
                for (i = 2; i <= 18; i++) {
                    double si = 2 * dc * s_1 - s_2;
                    s_2 = s_1;
                    s_1 = si;
                    coef[i] = si / i * lp[i];
                }
            }
            as_sincos(a, &s1, &c1);
            /* sum of coef[i] sin(i a), i = 2 .. 18, by the Chebyshev recurrence */
            sp = s1;
            sc = 2 * c1 * s1; /* sin 2a */
            harm = coef[2] * sc;
            for (i = 3; i <= 18; i++) {
                double si = 2 * c1 * sc - sp;
                sp = sc;
                sc = si;
                harm += coef[i] * si;
            }
            wave = s1 + harm * (.68 + .44 * as_decay_next(&d11));
            out[2 * n] += gl * wave;
            out[2 * n + 1] += gr * wave;
            as_phasor_next(&vib);
        }
    }
    {
        envit e;
        as_decay d38 = as_decay_init(38);
        e.p = amp_pts;
        e.n = 10;
        e.i = 0;
        for (n = 0; n < len; n++) {
            double t = T(n), bite = as_sin(AS_TAU * f * t * 1.008 + .36 * as_sin(AS_TAU * 6 * f * t)) * as_decay_next(&d38);
            double g = env_next(&e, t) * vel;
            out[2 * n] = (out[2 * n] + .34 * bite) * g;
            out[2 * n + 1] = (out[2 * n + 1] + .34 * bite) * g;
        }
    }
    return len;
}

AS_COLD long as_v_bass(as_vctx *v, double m, double accent, double gate, double opening, double *out) {
    as_pt pts[9];
    long len = as_len(gate + .070), n;
    double f = as_hz(m), vph = as_rng_uniform(&v->rng, -.32, .32), w[26], cv, sv, c18, s18;
    envit e;
    int j;
    as_decay d60 = as_decay_init(60), d24 = as_decay_init(24), d8 = as_decay_init(8);
    pts[0].t = 0, pts[0].v = 0;
    pts[1].t = .004, pts[1].v = .82;
    pts[2].t = .020, pts[2].v = 1;
    pts[3].t = .042, pts[3].v = .98;
    pts[4].t = .083, pts[4].v = .77;
    pts[5].t = gate - .013, pts[5].v = .61;
    pts[6].t = gate, pts[6].v = .32;
    pts[7].t = gate + .024, pts[7].v = .035;
    pts[8].t = gate + .056, pts[8].v = 0;
    e.p = pts;
    e.n = 9;
    e.i = 0;
    for (j = 4; j <= 25; j++) w[j] = (2.15 / j) * as_sin(.37 * AS_PI * j);
    as_sincos(vph, &sv, &cv);
    as_sincos(.18, &s18, &c18);
    for (n = 0; n < len; n++) {
        double t = T(n), a = AS_TAU * f * t + .13 * (1 - as_decay_next(&d60)), s1, c1, s2, c2, s3, c3, s4, c4;
        double wave, bright, y0, y1, hs = 0;
        as_sincos(a, &s1, &c1);
        s2 = 2 * s1 * c1;
        c2 = c1 * c1 - s1 * s1;
        s3 = s2 * c1 + c2 * s1;
        c3 = c2 * c1 - s2 * s1;
        s4 = 2 * s2 * c2;
        c4 = c2 * c2 - s2 * s2;
        /* 1.03 sin a + .76 sin(2a + v) + .68 sin(3a + .18) */
        wave = 1.03 * s1 + .76 * (s2 * cv + c2 * sv) + .68 * (s3 * c18 + c3 * s18);
        bright = opening * (.76 * as_decay_next(&d24) + .24 * as_decay_next(&d8));
        /* sum w_j sin(j a + v), j = 4 .. 25: the recurrence holds for any phase offset */
        y0 = s3 * cv + c3 * sv; /* sin(3a + v) */
        y1 = s4 * cv + c4 * sv; /* sin(4a + v) */
        hs = w[4] * y1;
        for (j = 5; j <= 25; j++) {
            double y2 = 2 * c1 * y1 - y0;
            y0 = y1;
            y1 = y2;
            hs += w[j] * y2;
        }
        wave += hs * bright;
        out[n] = .94 * accent * env_next(&e, t) * as_tanh(.79 * wave);
    }
    return len;
}

/* ------------------------------------------------------------------ glass, bells and strings */

long as_v_pane(as_vctx *v, double m, double dur, double loud, double attack, double tail, double brilliance,
               double *out) {
    static const double vo[3][3] = {{0, 0, .78}, {.0057, -.48, .28}, {-.004, .47, .21}};
    long len = as_len(dur + tail), n, ring_len;
    double f = as_hz(m), c01, s01, mp[3], gl[3], gr[3], w[3];
    as_phasor lfo[3];
    as_decay d14 = as_decay_init(14), d6 = as_decay_init(6);
    int k;
    as_sincos(.1, &s01, &c01);
    for (k = 0; k < 3; k++) {
        mp[k] = as_rng_uniform(&v->rng, 0, AS_TAU);
        gl[k] = vo[k][2] * sqrt(1 - vo[k][1]);
        gr[k] = vo[k][2] * sqrt(1 + vo[k][1]);
        w[k] = AS_TAU * f * (1 + vo[k][0]);
        lfo[k] = as_phasor_init(AS_TAU * 4.14 / AS_SR, mp[k]);
    }
    /* the three chorused registers side by side: three independent chains a sample */
    for (n = 0; n < len; n++) {
        double t = T(n), e14 = .12 + .34 * as_decay_next(&d14), e6 = brilliance * (.52 + .34 * as_decay_next(&d6)), l = 0, r = 0;
        for (k = 0; k < 3; k++) {
            double a = w[k] * t + .36 * lfo[k].s + mp[k], s1, c1, s2, c2, s3, s4, snd;
            a += e14 * as_sinf(2 * a);
            as_sincosf(a, &s1, &c1);
            s2 = 2 * s1 * c1;
            c2 = 1 - 2 * s1 * s1;
            s3 = s2 * c1 + c2 * s1;
            s4 = 2 * s2 * c2;
            snd = s1 + e6 * (s2 * c01 + c2 * s01) + brilliance * (.15 * s3 + .064 * s4);
            l += gl[k] * snd;
            r += gr[k] * snd;
            as_phasor_next(&lfo[k]);
        }
        out[2 * n] = l;
        out[2 * n + 1] = r;
    }
    /* the ring: an octave-up FM partial, gone after ~1 s (e^-15t) */
    ring_len = as_len(1.2) < len ? as_len(1.2) : len;
    {
        as_decay d15 = as_decay_init(15);
        as_phasor pm = as_phasor_init(AS_TAU * f / AS_SR, 0);
        for (n = 0; n < ring_len; n++) {
            double rg = .26 * as_sinf(AS_TAU * 2.003 * f * T(n) + .63 * pm.s) * as_decay_next(&d15);
            out[2 * n] += rg;
            out[2 * n + 1] += rg;
            as_phasor_next(&pm);
        }
    }
    {
        as_decay d3 = as_decay_init(3), dtail = as_decay_init(4.7 / tail);
        as_phasor trem = as_phasor_init(AS_TAU * 3.75 / AS_SR, 0);
        for (n = 0; n < len; n++) {
            double t = T(n), at = as_ramp(t / attack), amp;
            amp = (at < 1 ? (at > 0 ? as_pow(at, .75) : 0) : 1) * (.85 + .26 * as_decay_next(&d3)) * (1 + .075 * trem.s);
            if (t >= dur) amp *= as_decay_next(&dtail);
            amp *= as_ramp((dur + tail - t) / .025) * loud;
            out[2 * n] *= amp;
            out[2 * n + 1] *= amp;
            as_phasor_next(&trem);
        }
    }
    return len;
}

long as_v_crystal(double m, double dur, double stereo, double *out) {
    long len = as_len(dur), n, strike_len = as_len(1.1);
    double f = as_hz(m), w = AS_TAU * f / AS_SR;
    double pl = sqrt(1 - stereo), pr = sqrt(1 + stereo);
    as_phasor p2001 = as_phasor_init(w * 2.001, 0), p3 = as_phasor_init(w * 3, 0), p101 = as_phasor_init(w * 1.01, 0),
              p1013 = as_phasor_init(w * 1.013, 0), p4012 = as_phasor_init(w * 4.012, .32), p501 = as_phasor_init(w * 5.01, 0);
    as_decay d7 = as_decay_init(7), d14 = as_decay_init(14), d19 = as_decay_init(19), d22 = as_decay_init(22),
             denv = as_decay_init(2.24 / dur);
    for (n = 0; n < len; n++) {
        double t = T(n), a = w * (double)n, dry, rim, rim2, strike = 0, env, l, r;
        dry = as_sinf(a + .52 * p2001.s * as_decay_next(&d7));
        if (n < strike_len) {
            dry += .19 * p3.s * as_decay_next(&d14);
            strike = .21 * p4012.s * as_decay_next(&d19) + .20 * p501.s * as_decay_next(&d22);
            as_phasor_next(&p3);
            as_phasor_next(&p4012);
            as_phasor_next(&p501);
        }
        rim = as_sinf(2.003 * a + .14 * p101.s);
        rim2 = as_sinf(1.993 * a - .10 * p1013.s + 1.4);
        env = as_ramp(t / .007) * as_decay_next(&denv) * as_ramp((dur - t) / .12);
        l = .34 * dry + .87 * rim * pl + .59 * rim2 * pr + strike;
        r = .34 * dry + .87 * rim * pr + .59 * rim2 * pl + strike;
        out[2 * n] = l * env;
        out[2 * n + 1] = r * env;
        as_phasor_next(&p2001);
        as_phasor_next(&p101);
        as_phasor_next(&p1013);
    }
    return len;
}

/* the strings: each voice reads a band-limited wavetable of its note, 11 harmonics
 * weighted (.82 + .18 (-1)^(k+1)) / (k sqrt(1 + (f k / bright)^4)) */
#define WT_LOG 12
#define WT_N (1 << WT_LOG)
AS_COLD static void wavetable(double f, double bright, float *tab) {
    double sc[12];
    int k, j;
    for (k = 1; k <= 11; k++) {
        double x = f * k / bright, x2 = x * x;
        sc[k] = (.82 + .18 * ((k & 1) ? 1 : -1)) / (k * sqrt(1 + x2 * x2));
    }
    for (j = 0; j <= WT_N; j++) {
        double s1, c1, sp = 0, s = 0, acc = 0;
        as_sincos(AS_TAU * (double)j / WT_N, &s1, &c1);
        sp = 0;
        s = s1;
        acc = sc[1] * s1;
        for (k = 2; k <= 11; k++) {
            double sn = 2 * c1 * s - sp;
            sp = s;
            s = sn;
            acc += sc[k] * sn;
        }
        tab[j] = (float)acc;
    }
}

long as_v_ensemble(as_vctx *v, const int *notes, int nn, double dur, double attack, double release, double bright,
                   double *out) {
    static const double cp[3][2] = {{-7.1, -.7}, {6.4, .76}, {.4, -.12}};
    typedef struct ev { const float *tab; double inc, cyc, ra, rb, f, gl, gr, m0, m1, dm; } ev;
    long len = as_len(dur + release), n, na = as_len(attack), nr0 = as_len(dur);
    float *tabs;
    ev vs[3 * AS_MAX_NOTES];
    int i, k, nv = 0;
    double norm = 1.0 / sqrt(3.0 * nn);
    if (nn > AS_MAX_NOTES) nn = AS_MAX_NOTES;
    tabs = (float *)malloc(sizeof(float) * (size_t)(WT_N + 1) * (size_t)(nn > 0 ? nn : 1));
    if (!tabs) {
        memset(out, 0, sizeof(double) * (size_t)len * 2);
        return len;
    }
    for (i = 0; i < nn; i++) {
        double f = as_hz(notes[i]), lvl = (i == 0) ? .78 : 1.0;
        wavetable(f, bright, tabs + (size_t)i * (WT_N + 1));
        for (k = 0; k < 3; k++) {
            ev *e = &vs[nv++];
            e->ra = as_rng_uniform(&v->rng, 0, 6.28);
            e->rb = as_rng_uniform(&v->rng, .25, .54);
            e->f = f;
            e->tab = tabs + (size_t)i * (WT_N + 1);
            e->inc = f * as_exp(cp[k][0] / 1200.0 * AS_LN2) / AS_SR;
            e->cyc = 0;
            e->gl = lvl * sqrt(1 - cp[k][1]);
            e->gr = lvl * sqrt(1 + cp[k][1]);
            /* the slow drift and the 5.2 Hz vibrato as a phase offset in cycles, linear across
             * 32-sample blocks */
            e->m0 = (e->ra + f * .00095 * as_sin(2 * e->ra) + .09 * as_sin(e->ra)) * AS_INV_TAU;
            e->m1 = e->m0;
            e->dm = 0;
        }
    }
    for (n = 0; n < len; n++) {
        double l = 0, r = 0, amp = norm, t = T(n);
        int q;
        if ((n & 31) == 0) {
            double t1 = T(n + 32);
            for (q = 0; q < nv; q++) {
                ev *e = &vs[q];
                double m1 = (e->ra + e->f * .00095 * as_sin(AS_TAU * e->rb * t1 + 2 * e->ra) + .09 * as_sin(AS_TAU * 5.2 * t1 + e->ra)) *
                            AS_INV_TAU;
                e->m0 = e->m1; /* the end of the last block, exactly */
                e->m1 = m1;
                e->dm = (m1 - e->m0) / 32.0;
            }
        }
        for (q = 0; q < nv; q++) {
            ev *e = &vs[q];
            double ph = e->cyc + e->m0 + e->dm * (double)(n & 31), x, fr, smp;
            long j;
            e->cyc += e->inc;
            if (e->cyc >= 1.0) e->cyc -= 1.0;
            x = ph - (double)(long)ph;
            if (x < 0) x += 1.0;
            x *= WT_N;
            j = (long)x;
            fr = x - (double)j;
            smp = e->tab[j] + (e->tab[j + 1] - e->tab[j]) * fr;
            l += e->gl * smp;
            r += e->gr * smp;
        }
        if (n < na) {
            double rr = as_ramp(t / attack);
            amp *= rr > 0 ? as_pow(rr, .77) : 0;
        }
        if (n >= nr0) {
            double rr = as_ramp((dur + release - t) / release);
            amp *= rr > 0 ? as_pow(rr, 1.85) : 0;
        }
        out[2 * n] = l * amp;
        out[2 * n + 1] = r * amp;
    }
    free(tabs);
    return len;
}

/* ------------------------------------------------------------------ the lead voices */

const char *const as_voice_names[AS_VOICE_COUNT] = {"pulse", "felt_ep", "fm_glass", "low_brass", "twin_saw",
                                                     "clav_pluck", "poly_horizon"};

/* sum over j = 1..10 of sin(j x) .88^(j-1) / j: a saw with its top softened */
AS_COLD static double saw10(double x) {
    double s1, c1, sp = 0, s, acc, g = 1.0;
    int j;
    as_sincos(x, &s1, &c1);
    s = s1;
    acc = s1;
    for (j = 2; j <= 10; j++) {
        double sn = 2 * c1 * s - sp;
        sp = s;
        s = sn;
        g *= .88;
        acc += sn * g / j;
    }
    return acc;
}
AS_COLD static double hv(double x) { /* the horizon voice's partials: sin x + .23 sin(2x + .15) + .13 sin 3x + .054 sin 5x */
    double s1, c1, s2, c2, s3, s5, c3;
    as_sincos(x, &s1, &c1);
    s2 = 2 * s1 * c1;
    c2 = 1 - 2 * s1 * s1;
    s3 = s2 * c1 + c2 * s1;
    c3 = c2 * c1 - s2 * s1;
    s5 = s3 * c2 + c3 * s2;
    return s1 + .23 * (s2 * .9887710779360422 + c2 * .14943813247359922) + .13 * s3 + .054 * s5;
}

/* decays e^(-r t) of a lead voice, by geometric sequences */
#define LD_RATES 8
typedef struct ldec { as_decay d[LD_RATES]; double v[LD_RATES]; int n; } ldec;
AS_COLD static void ld_init(ldec *L, const double *rates, int n) {
    int i;
    L->n = n;
    for (i = 0; i < n; i++) L->d[i] = as_decay_init(rates[i]);
}
AS_COLD static void ld_next(ldec *L) {
    int i;
    for (i = 0; i < L->n; i++) L->v[i] = as_decay_next(&L->d[i]);
}

AS_COLD long as_v_lead(int voice, double m, int idx, double *out) {
    static const double rates[AS_VOICE_COUNT][LD_RATES] = {
        {0},
        {9, 4, 13, 46, 370, 7.2},          /* felt_ep */
        {15, 14, 5, 640, 19, 4.8},         /* fm_glass */
        {84, 3.9},                         /* low_brass */
        {21, 490, 5.8},                    /* twin_saw */
        {30, 6, 68, 17, 50, 680, 10.1},    /* clav_pluck */
        {164, 3.2},                        /* poly_horizon */
    };
    static const int nrates[AS_VOICE_COUNT] = {0, 6, 6, 2, 3, 7, 2};
    long len = as_len(.344), n;
    double f = as_hz(m), w = AS_TAU * f, ss = 0, g;
    int k = idx % 8;
    ldec L;
    as_phasor drift = as_phasor_init(3.61 / AS_SR, .85 * idx);
    if (voice < 1 || voice >= AS_VOICE_COUNT) voice = AS_VOICE_POLY_HORIZON;
    ld_init(&L, rates[voice], nrates[voice]);
    for (n = 0; n < len; n++) {
        double t = T(n), a = w * t, d = .26 * drift.s, left = a * 1.0036 + d, right = a * .9965 - d, *e = L.v;
        double l, r, am, mono;
        ld_next(&L);
        switch (voice) {
        case AS_VOICE_FELT_EP: /* felt attack, tines with their own decay, a low mallet body */
            mono = as_sin(a + .38 * e[0] * as_sin(a * 2.001)) + .34 * as_sin(a * .5 + .05) * e[1] +
                   .46 * (as_sin(3.006 * a + .38 * as_sin(a * 1.998)) * e[2] + .36 * as_sin(6.19 * a) * e[3]);
            l = mono + .24 * as_sin(left);
            r = mono + .24 * as_sin(right);
            am = (1 - e[4]) * e[5];
            break;
        case AS_VOICE_FM_GLASS: { /* interlocking high and low FM glass */
            double b = (k == 1 || k == 3 || k == 6) ? 2.0 : 1.0;
            mono = .8 * as_sin(a + .94 * e[0] * as_sin(2.003 * a)) + .24 * e[1] * as_sin(3.99 * a) + .32 * as_sin(2.004 * a + .33) * e[2];
            l = mono + .66 * as_sin(b * left + .24 * as_sin(3 * left));
            r = mono + .66 * as_sin(b * right + .24 * as_sin(3 * right));
            am = (1 - e[3]) * (.64 * e[4] + .36 * e[5]);
        } break;
        case AS_VOICE_LOW_BRASS: /* stopped low brass, an octave shadow, a slowly opening reed */
            mono = .76 * as_sin(.5 * a + .21 * as_sin(a)) +
                   (.30 * as_sin(1.5 * a) + .23 * as_sin(2 * a - .2) + .13 * as_sin(3 * a)) * (.35 + .65 * as_ramp(t / .063));
            l = as_tanh(.83 * as_sin(left + .25 * as_sin(left)) + mono);
            r = as_tanh(.83 * as_sin(right + .25 * as_sin(right)) + mono);
            am = (1 - e[0]) * e[1] * as_ramp((.234 - t) / .049);
            break;
        case AS_VOICE_TWIN_SAW: /* saturated twin pulse, a damped picked attack */
            mono = .31 * as_sin(a * 2.99) * e[0];
            l = as_tanh(1.51 * saw10(left + .24) + .67 * saw10(left * .5) + mono);
            r = as_tanh(1.51 * saw10(right - .24) + .67 * saw10(right * .5) + mono);
            am = (1 - e[1]) * e[2] * as_ramp((.204 - t) / .052);
            break;
        case AS_VOICE_CLAV_PLUCK: /* a short snap: the bridge partials decay ahead of the body */
            mono = as_sin(a + .08 * (1 - e[2]) + (1.55 * e[0] + .20 * e[1]) * as_sin(a * 2)) + .38 * as_sin(2 * a + .72 * as_sin(3 * a)) * e[3] +
                   .12 * as_sin(a * 5.02) * e[4];
            l = mono + .17 * as_sin(left);
            r = mono + .17 * as_sin(right);
            if (k == 2 || k == 5 || k == 7) {
                l += .68 * as_sin(2 * left);
                r += .68 * as_sin(2 * right);
            }
            am = (1 - e[5]) * e[6] * as_ramp((.204 - t) / .069);
            break;
        default: { /* wide, octave-doubled polysynth of chorused triangles */
            double upper = (k == 1 || k == 2 || k == 4 || k == 7) ? .51 : .24, c = .32 * hv(a);
            l = hv(left) + c + upper * hv(1.993 * a + .39);
            r = hv(right) + c + upper * hv(2.007 * a - .39);
            am = (1 - e[0]) * e[1];
        } break;
        }
        am *= as_ramp((.344 - t) / .074);
        out[2 * n] = l * am;
        out[2 * n + 1] = r * am;
        ss += out[2 * n] * out[2 * n] + out[2 * n + 1] * out[2 * n + 1];
        as_phasor_next(&drift);
    }
    g = ss > 0 ? .36 / sqrt(ss / (2.0 * len)) : 0;
    for (n = 0; n < 2 * len; n++) out[n] *= g;
    return len;
}
