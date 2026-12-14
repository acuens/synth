/*
 * as_master.c - the broadcast master and the meters of Acuens Synth.
 *
 * Loudness: ITU-R BS.1770-4. Two biquads K-weight each channel (stage 1, a +4 dB high shelf
 * around 1681 Hz; stage 2, the RLB high-pass at 38 Hz; the exact 48 kHz coefficients of the
 * recommendation, the same filters designed for other rates); 400 ms blocks every 100 ms;
 * an absolute gate at -70 LKFS and a relative gate 10 LU under the mean of what passed it.
 *
 * True peak: 4x oversampling by a polyphase windowed-sinc FIR (16 taps a phase, Kaiser
 * beta 8); the original samples are phase 0. A window whose samples cannot reach the peak
 * found so far (its largest sample times the filter's largest absolute gain is below it) is
 * skipped: the result is that of evaluating every window.
 *
 * Master chain: zero-phase band shaping 24 Hz - 17.8 kHz (Butterworth, order 3), a
 * mid / side width automation, a gain trim, tanh saturation (1.075 tanh(0.976 x)), a
 * stereo-linked limiter on 1 ms blocks (ceiling 0.803, a lookahead attack of 0.042 a block,
 * release 0.0095 a block, then a 3-block minimum and linear interpolation to the samples),
 * a 4 ms fade in and a 320 ms fade out. Then the final gain: gain_db = min(target - I,
 * max_tp - TP), measured by the meters above.
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"

/* ------------------------------------------------------------------ K-weighting */

typedef struct biquad { double b0, b1, b2, a1, a2; } biquad;

static double tan_own(double x) {
    double s, c;
    as_sincos(x, &s, &c);
    return s / c;
}

AS_COLD static void k_filters(int rate, biquad *pre, biquad *rlb) {
    if (rate == 48000) {
        pre->b0 = 1.53512485958697;
        pre->b1 = -2.69169618940638;
        pre->b2 = 1.19839281085285;
        pre->a1 = -1.69065929318241;
        pre->a2 = 0.73248077421585;
        rlb->b0 = 1.0;
        rlb->b1 = -2.0;
        rlb->b2 = 1.0;
        rlb->a1 = -1.99004745483398;
        rlb->a2 = 0.99007225036621;
        return;
    }
    {
        /* the same analog prototypes through the bilinear transform */
        double f0 = 1681.974450955533, g = 3.999843853973347, q = 0.7071752369554196, k, vh, vb, a0;
        k = tan_own(AS_PI * f0 / rate);
        vh = as_exp(g / 20.0 * AS_LN10);
        vb = as_pow(vh, 0.4996667741545416);
        a0 = 1.0 + k / q + k * k;
        pre->b0 = (vh + vb * k / q + k * k) / a0;
        pre->b1 = 2.0 * (k * k - vh) / a0;
        pre->b2 = (vh - vb * k / q + k * k) / a0;
        pre->a1 = 2.0 * (k * k - 1.0) / a0;
        pre->a2 = (1.0 - k / q + k * k) / a0;
        f0 = 38.13547087602444;
        q = 0.5003270373238773;
        k = tan_own(AS_PI * f0 / rate);
        rlb->b0 = 1.0;
        rlb->b1 = -2.0;
        rlb->b2 = 1.0;
        rlb->a1 = 2.0 * (k * k - 1.0) / (1.0 + k / q + k * k);
        rlb->a2 = (1.0 - k / q + k * k) / (1.0 + k / q + k * k);
    }
}

/* K-weighted energy (sum over both channels of the squared filtered signal) of every block of
 * `step` frames; the caller frees *out */
static int k_energy(const float *lr, long n, int rate, long step, double **out, long *nb) {
    biquad pre, rlb;
    double s1[2][2] = {{0, 0}, {0, 0}}, s2[2][2] = {{0, 0}, {0, 0}}, *e;
    long blocks = n / step, i;
    int ch;
    k_filters(rate, &pre, &rlb);
    *nb = blocks;
    e = (double *)calloc((size_t)(blocks > 0 ? blocks : 1), sizeof(double));
    if (!e) return AS_ERR_NOMEM;
    AS_NOUNROLL for (i = 0; i < blocks * step; i++) {
        double acc = 0;
        AS_NOUNROLL for (ch = 0; ch < 2; ch++) {
            /* transposed direct form II, the two stages in series */
            double x = lr[2 * i + ch], y, z;
            y = pre.b0 * x + s1[ch][0];
            s1[ch][0] = pre.b1 * x - pre.a1 * y + s1[ch][1];
            s1[ch][1] = pre.b2 * x - pre.a2 * y;
            z = rlb.b0 * y + s2[ch][0];
            s2[ch][0] = rlb.b1 * y - rlb.a1 * z + s2[ch][1];
            s2[ch][1] = rlb.b2 * y - rlb.a2 * z;
            acc += z * z;
        }
        e[i / step] += acc;
    }
    *out = e;
    return AS_OK;
}

double as_power_db(double ms) { return ms > 1e-20 ? -0.691 + 10.0 * as_log10(ms) : -200.0; }

double as_loudness_i(const float *lr, long n, int rate) {
    long step = rate / 10, nb, nblk, j, cnt = 0;
    double *e, sum = 0, gate, mean, *z;
    if (rate < 8000 || n < 4 * step) return -70.0;
    if (k_energy(lr, n, rate, step, &e, &nb)) return -70.0;
    nblk = nb - 3; /* 400 ms blocks every 100 ms */
    z = (double *)malloc(sizeof(double) * (size_t)(nblk > 0 ? nblk : 1));
    if (!z) {
        free(e);
        return -70.0;
    }
    for (j = 0; j < nblk; j++) z[j] = (e[j] + e[j + 1] + e[j + 2] + e[j + 3]) / (4.0 * step);
    for (j = 0; j < nblk; j++)
        if (as_power_db(z[j]) > -70.0) {
            sum += z[j];
            cnt++;
        }
    if (!cnt) {
        free(e);
        free(z);
        return -70.0;
    }
    gate = as_power_db(sum / cnt) - 10.0;
    sum = 0;
    cnt = 0;
    for (j = 0; j < nblk; j++) {
        double l = as_power_db(z[j]);
        if (l > -70.0 && l > gate) {
            sum += z[j];
            cnt++;
        }
    }
    mean = cnt ? sum / cnt : 0;
    free(e);
    free(z);
    return cnt ? as_power_db(mean) : -70.0;
}

double as_integrated_loudness(const float *lr, long frames, int rate) { return as_loudness_i(lr, frames, rate); }

AS_COLD int as_meter_blocks(const float *lr, long frames, float **ms, float **tp, long *nblocks) {
    long step = AS_RATE / 10, nb, i;
    double *e;
    float *m, *p;
    if (k_energy(lr, frames, AS_RATE, step, &e, &nb)) return AS_ERR_NOMEM;
    m = (float *)malloc(sizeof(float) * (size_t)(nb > 0 ? nb : 1));
    p = (float *)malloc(sizeof(float) * (size_t)(nb > 0 ? nb : 1));
    if (!m || !p) {
        free(e);
        free(m);
        free(p);
        return AS_ERR_NOMEM;
    }
    for (i = 0; i < nb; i++) {
        m[i] = (float)(e[i] / step);
        p[i] = (float)as_true_peak(lr + 2 * i * step, step);
    }
    free(e);
    *ms = m;
    *tp = p;
    *nblocks = nb;
    return AS_OK;
}

/* ------------------------------------------------------------------ true peak */

#define TP_TAPS 16 /* a phase */
typedef struct tp_filter { double h[4][TP_TAPS], gain; } tp_filter;

static double bessel_i0(double x) {
    double s = 1, t = 1, q = x * x / 4;
    int k;
    for (k = 1; k < 40; k++) {
        t *= q / ((double)k * k);
        s += t;
    }
    return s;
}

/* phase p, tap m multiplies x[i - 7 + m] for the output at i + p / 4: the windowed sinc at
 * distance d + p / 4, d = 7 - m (even, so the sign of the distance does not matter) */
AS_COLD static void tp_init(tp_filter *f) {
    int p, m;
    const double beta = 8.0, half = TP_TAPS * 4 / 2.0, i0b = bessel_i0(beta);
    f->gain = 0;
    for (p = 0; p < 4; p++) {
        double sum = 0, abs = 0;
        for (m = 0; m < TP_TAPS; m++) {
            double k = (double)(m - TP_TAPS / 2 + 1) * 4.0 - p, x = k / 4.0, s, r = k / half, w;
            s = (x == 0) ? 1.0 : as_sin(AS_PI * x) / (AS_PI * x);
            w = (r * r < 1) ? bessel_i0(beta * sqrt(1 - r * r)) / i0b : 0;
            f->h[p][m] = s * w;
            sum += f->h[p][m];
        }
        for (m = 0; m < TP_TAPS; m++) {
            f->h[p][m] /= sum;
            abs += as_absd(f->h[p][m]);
        }
        if (abs > f->gain) f->gain = abs;
    }
}

double as_sample_peak(const float *lr, long n) {
    double pk = 0;
    size_t i, m = (size_t)(n > 0 ? n : 0) * 2;
    AS_NOUNROLL for (i = 0; i < m; i++) {
        double v = as_absd(lr[i]);
        if (v > pk) pk = v;
    }
    return pk;
}

double as_true_peak(const float *lr, long n) {
    const long B = 16;
    long nb, i, b;
    double pk, *bm;
    tp_filter f;
    int ch;
    pk = as_sample_peak(lr, n);
    if (n < TP_TAPS) return pk;
    tp_init(&f);
    nb = (n + B - 1) / B;
    bm = (double *)malloc(sizeof(double) * (size_t)nb);
    if (!bm) return pk;
    for (b = 0; b < nb; b++) {
        double mx = 0;
        long e = (b + 1) * B < n ? (b + 1) * B : n;
        for (i = b * B; i < e; i++) {
            double l = as_absd(lr[2 * i]), r = as_absd(lr[2 * i + 1]);
            if (l > mx) mx = l;
            if (r > mx) mx = r;
        }
        bm[b] = mx;
    }
    /* the outputs between x[i] and x[i+1] read x[i - 7 .. i + 8], blocks b0 .. b1 */
    for (i = TP_TAPS / 2 - 1; i + TP_TAPS / 2 < n; i++) {
        long b0 = (i - (TP_TAPS / 2 - 1)) / B, b1 = (i + TP_TAPS / 2) / B, k;
        double local = 0;
        for (k = b0; k <= b1; k++)
            if (bm[k] > local) local = bm[k];
        if (local * f.gain <= pk) {
            /* no output can pass pk while the window stays on these blocks: skip to where it
             * leaves b0 or enters b1 + 1 */
            long n0 = (b0 + 1) * B + (TP_TAPS / 2 - 1), n1 = (b1 + 1) * B - TP_TAPS / 2, next = (n0 < n1 ? n0 : n1) - 1;
            if (next > i) i = next;
            continue;
        }
        for (ch = 0; ch < 2; ch++) {
            const float *x = lr + 2 * (i - (TP_TAPS / 2 - 1)) + ch;
            int p, m;
            for (p = 1; p < 4; p++) {
                double acc = 0;
                for (m = 0; m < TP_TAPS; m++) acc += f.h[p][m] * x[2 * m];
                acc = as_absd(acc);
                if (acc > pk) pk = acc;
            }
        }
    }
    free(bm);
    return pk;
}

double as_true_peak_db(const float *lr, long frames) { return as_gain_to_db(as_true_peak(lr, frames)); }

/* ------------------------------------------------------------------ analysis */

AS_COLD int as_analyze(const float *lr, long frames, int rate, as_analysis *a) {
    as_plans ps;
    memset(a, 0, sizeof *a);
    if (!lr || frames <= 0 || rate < 8000 || rate > 384000) return AS_ERR_ARG;
    a->frames = frames;
    a->rate = rate;
    a->seconds = (double)frames / rate;
    a->lufs = as_loudness_i(lr, frames, rate);
    a->true_peak = as_gain_to_db(as_true_peak(lr, frames));
    a->sample_peak = as_sample_peak(lr, frames);
    if (as_plans_make(&ps, 14, 14)) return AS_ERR_NOMEM;
    as_bands6(&ps, lr, frames, rate, a->bands);
    as_plans_free(&ps);
    return AS_OK;
}

/* ------------------------------------------------------------------ the chain */

/* the per-sample parts of the chain, by ranges of samples */
typedef struct mjob {
    const as_master_plan *mp;
    float *x;
    const double *gain;
    long nb, a, b, n;
    int stage; /* 0: width, trim, saturation; 1: the limiter's gain and the fades; 2: true peak */
    double peak;
} mjob;

static double env_it(const as_pt *p, int n, int *i, double t) {
    if (n <= 0) return 0;
    if (t <= p[0].t) return p[0].v;
    while (*i < n - 1 && t > p[*i + 1].t) (*i)++;
    if (*i >= n - 1) return p[n - 1].v;
    {
        double span = p[*i + 1].t - p[*i].t;
        return span > 0 ? p[*i].v + (p[*i + 1].v - p[*i].v) * (t - p[*i].t) / span : p[*i + 1].v;
    }
}

static void master_stage(void *arg) {
    mjob *j = (mjob *)arg;
    long i;
    if (j->stage == 0) {
        int si = 0, ti = 0;
        AS_NOUNROLL for (i = j->a; i < j->b; i++) {
            double t = (double)i / AS_SR, l = j->x[2 * i], r = j->x[2 * i + 1];
            double side = .5 * (l - r) * env_it(j->mp->side, j->mp->nside, &si, t);
            double trim = env_it(j->mp->trim, j->mp->ntrim, &ti, t) * .976;
            l += side;
            r -= side;
            j->x[2 * i] = (float)(1.075 * as_tanh_k(l * trim));
            j->x[2 * i + 1] = (float)(1.075 * as_tanh_k(r * trim));
        }
    } else if (j->stage == 1) {
        const long BL = 48;
        double len_s = (double)j->n / AS_SR;
        AS_NOUNROLL for (i = j->a; i < j->b; i++) {
            /* block centres at (b + .5) ms; the sample at i / 48 ms */
            double tm = (double)i / BL - .5, g, fade, t = (double)i / AS_SR;
            long k = (long)tm;
            if (tm < 0) g = j->gain[0];
            else if (k >= j->nb - 1) g = j->gain[j->nb - 1];
            else g = j->gain[k] + (j->gain[k + 1] - j->gain[k]) * (tm - (double)k);
            fade = as_ramp(t / .004) * as_ramp((len_s - t) / .32);
            j->x[2 * i] = (float)(j->x[2 * i] * g * fade);
            j->x[2 * i + 1] = (float)(j->x[2 * i + 1] * g * fade);
        }
    } else {
        /* true peak of [a, b) with its neighbours as the filter's context */
        long lo = j->a - 8 > 0 ? j->a - 8 : 0, hi = j->b + 8 < j->n ? j->b + 8 : j->n;
        j->peak = as_true_peak(j->x + 2 * lo, hi - lo);
    }
}

#define MASTER_PARTS 4

static void run_stage(const as_executor *ex, mjob *jobs, int stage) {
    void *args[MASTER_PARTS];
    int k;
    for (k = 0; k < MASTER_PARTS; k++) {
        jobs[k].stage = stage;
        args[k] = &jobs[k];
    }
    as_parallel(ex, master_stage, args, MASTER_PARTS);
}

static double peak_par(const as_executor *ex, mjob *jobs, float *x) {
    double pk = 0;
    int k;
    for (k = 0; k < MASTER_PARTS; k++) jobs[k].x = x;
    run_stage(ex, jobs, 2);
    for (k = 0; k < MASTER_PARTS; k++)
        if (jobs[k].peak > pk) pk = jobs[k].peak;
    return pk;
}

int as_master_run(const as_plans *ps, const as_master_plan *mp, const float *mix, long n, as_master_out *out,
                  const as_executor *ex) {
    const long BL = 48; /* 1 ms */
    float *x;
    double *gain, lim_min = 1;
    long nb, i, b;
    int err, k;
    mjob jobs[MASTER_PARTS];
    memset(out, 0, sizeof *out);
    if (n <= 0) return AS_ERR_ARG;
    x = (float *)malloc(sizeof(float) * (size_t)n * 2);
    nb = (n + BL - 1) / BL;
    gain = (double *)malloc(sizeof(double) * (size_t)(nb > 0 ? nb : 1));
    if (!x || !gain) {
        free(x);
        free(gain);
        return AS_ERR_NOMEM;
    }
    err = as_shape_to(ps, mix, x, n, 24, 17800, 3, 1.0, ex);
    if (err) {
        free(x);
        free(gain);
        return err;
    }
    AS_NOUNROLL for (k = 0; k < MASTER_PARTS; k++) {
        jobs[k].mp = mp;
        jobs[k].x = x;
        jobs[k].gain = gain;
        jobs[k].nb = nb;
        jobs[k].n = n;
        jobs[k].a = (long)((long long)n * k / MASTER_PARTS);
        jobs[k].b = (long)((long long)n * (k + 1) / MASTER_PARTS);
        jobs[k].peak = 0;
    }
    run_stage(ex, jobs, 0); /* width automation, trim, saturation */
    /* the limiter: the reduction each 1 ms block needs, attack ahead, release behind */
    AS_NOUNROLL for (b = 0; b < nb; b++) {
        double pk = 0;
        long e = (b + 1) * BL < n ? (b + 1) * BL : n;
        AS_NOUNROLL for (i = b * BL; i < e; i++) {
            double l = as_absd(x[2 * i]), r = as_absd(x[2 * i + 1]);
            if (l > pk) pk = l;
            if (r > pk) pk = r;
        }
        gain[b] = as_mind(1.0, .803 / (pk + 1e-8));
    }
    AS_NOUNROLL for (b = 1; b < nb; b++) gain[b] = as_mind(gain[b], gain[b - 1] + .0095);
    AS_NOUNROLL for (b = nb - 2; b >= 0; b--) gain[b] = as_mind(gain[b], gain[b + 1] + .042);
    {
        double prev = gain[0];
        AS_NOUNROLL for (b = 0; b < nb; b++) {
            double cur = gain[b], next = b + 1 < nb ? gain[b + 1] : gain[b];
            gain[b] = as_mind(prev, as_mind(cur, next));
            prev = cur;
        }
    }
    AS_NOUNROLL for (b = 0; b < nb; b++)
        if (gain[b] < lim_min) lim_min = gain[b];
    run_stage(ex, jobs, 1); /* the gain and the fades */
    free(gain);
    out->limiter_db = as_gain_to_db(lim_min);
    /* the final gain */
    {
        double li = as_loudness_i(x, n, AS_SR), tpl = peak_par(ex, jobs, x), tp = as_gain_to_db(tpl), gdb, g;
        if (mp->fixed_gain) gdb = mp->gain_db;
        /* silence, or a mix below the absolute gate (no 400 ms block over -70 LKFS): no
         * loudness to match, and no reason to lift the noise floor by 57 dB */
        else if (li <= -70.0 || tpl <= 1e-7) gdb = 0.0;
        else gdb = as_mind(mp->target_lufs - li, mp->max_tp - tp);
        g = as_db_to_gain(gdb);
        AS_NOUNROLL for (i = 0; i < 2 * n; i++) x[i] = (float)(x[i] * g);
        out->gain_db = gdb;
        out->lufs = as_loudness_i(x, n, AS_SR);
        out->true_peak = as_gain_to_db(peak_par(ex, jobs, x));
        out->sample_peak = as_sample_peak(x, n);
    }
    out->pcm = x;
    out->frames = n;
    return AS_OK;
}

AS_COLD void as_master_out_free(as_master_out *m) {
    if (!m) return;
    free(m->pcm);
    m->pcm = NULL;
    m->frames = 0;
}
