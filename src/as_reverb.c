/*
 * as_reverb.c - rooms and stereo field: algorithmic impulses convolved by FFT (as_fft.c).
 *
 * A space is two independent channels of Gaussian noise under an exponential decay (-60 dB
 * at rt seconds after the predelay, faded in over 18 ms), each scaled to exactly unit L2
 * energy so that no room can boost the mix, then four early reflections; the impulse is
 * band-limited (a high-pass between 220 and 402 Hz keeps the low end clean, a low-pass
 * between 4.2 and 6.9 kHz damps the top) and each output channel hears 78 % of its own side
 * and 22 % of the other.
 *
 *   main hall      1.67 s   275 Hz - 6350 Hz   18 ms predelay
 *   climax hall    3.44 s   402 Hz - 4230 Hz   37 ms  (the last bar and the sting's tail)
 *   drum room      0.78 s   220 Hz - 6900 Hz   11 ms
 *   foley air      0.65 s   900 Hz - 9500 Hz   12 ms  (the UI cues)
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"

int as_space_impulse(const as_space *sp, double **hl, double **hr, long *nh) {
    static const double refl[4][3] = {{9.8, .17, .04}, {17.2, -.05, -.18}, {30.7, .1, -.045}, {48, -.08, .13}};
    long n = as_len(sp->rt * 1.18 + sp->predelay), i;
    double *l, *r, el = 0, er = 0, gl, gr;
    as_rng rng;
    int k;
    if (n <= 0 || sp->rt <= 0) return AS_ERR_ARG;
    l = (double *)malloc(sizeof(double) * (size_t)n);
    r = (double *)malloc(sizeof(double) * (size_t)n);
    if (!l || !r) {
        free(l);
        free(r);
        return AS_ERR_NOMEM;
    }
    as_rng_seed(&rng, as_seed_mix(sp->seed, 0x5350, 1));
    {
        as_decay d = as_decay_init(6.9078 / sp->rt);
        long pre = 0;
        AS_NOUNROLL for (i = 0; i < n; i++) {
            double t = (double)i / AS_SR, u = t - sp->predelay, a;
            if (u < 0) u = 0;
            if (u > 0 && pre == 0) pre = i;
            a = (u > 0 ? as_decay_next(&d) : 1.0) * as_ramp(u / .018);
            l[i] = as_rng_normal(&rng) * a;
            r[i] = as_rng_normal(&rng) * a;
            el += l[i] * l[i];
            er += r[i] * r[i];
        }
    }
    /* unit L2 energy in each channel */
    gl = el > 0 ? 1.0 / sqrt(el) : 0;
    gr = er > 0 ? 1.0 / sqrt(er) : 0;
    AS_NOUNROLL for (i = 0; i < n; i++) {
        l[i] *= gl;
        r[i] *= gr;
    }
    AS_NOUNROLL for (k = 0; k < 4; k++) {
        long at = as_lround((refl[k][0] * .001 + sp->predelay) * AS_SR);
        if (at >= 0 && at < n) {
            l[at] += refl[k][1];
            r[at] += refl[k][2];
        }
    }
    *hl = l;
    *hr = r;
    *nh = n;
    return AS_OK;
}

int as_space_apply(const as_plans *ps, const as_space *sp, const float *x, long n, long x0, long x1, float *y) {
    double *hl, *hr;
    long nh;
    int err = as_space_impulse(sp, &hl, &hr, &nh);
    if (err) return err;
    err = as_convolve(ps, x, n, x0, x1, .78, .22, hl, hr, nh, sp->lo, sp->hi, 2, y);
    free(hl);
    free(hr);
    return err;
}

void as_width(float *lr, long n, double w) {
    long i;
    AS_NOUNROLL for (i = 0; i < n; i++) {
        double l = lr[2 * i], r = lr[2 * i + 1], mid = .5 * (l + r);
        lr[2 * i] = (float)(mid + w * (l - mid));
        lr[2 * i + 1] = (float)(mid + w * (r - mid));
    }
}

/* ------------------------------------------------------------------ buses and envelopes */

double as_env(const as_pt *p, int n, double t) {
    int lo = 0, hi = n - 1;
    if (n <= 0) return 0;
    if (t <= p[0].t) return p[0].v;
    if (t >= p[n - 1].t) return p[n - 1].v;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (p[mid].t < t) lo = mid;
        else hi = mid;
    }
    {
        double span = p[hi].t - p[lo].t;
        return span > 0 ? p[lo].v + (p[hi].v - p[lo].v) * (t - p[lo].t) / span : p[hi].v;
    }
}

int as_bus_alloc(as_bus *b, long n) {
    b->n = n;
    b->lr = (float *)calloc((size_t)(n > 0 ? n : 1) * 2, sizeof(float));
    return b->lr ? AS_OK : AS_ERR_NOMEM;
}
int as_bus_alloc_raw(as_bus *b, long n) {
    b->n = n;
    b->lr = (float *)malloc(sizeof(float) * (size_t)(n > 0 ? n : 1) * 2);
    return b->lr ? AS_OK : AS_ERR_NOMEM;
}
void as_bus_free(as_bus *b) {
    free(b->lr);
    b->lr = NULL;
    b->n = 0;
}
void as_bus_zero(as_bus *b) { memset(b->lr, 0, sizeof(float) * (size_t)b->n * 2); }

void as_put_mono(as_bus *b, long start, const double *x, long len, double gain, double pan) {
    double gl = gain * sqrt(1 - pan), gr = gain * sqrt(1 + pan);
    long i = start < 0 ? -start : 0, e = (start + len > b->n) ? b->n - start : len;
    AS_NOUNROLL for (; i < e; i++) {
        b->lr[2 * (start + i)] += (float)(x[i] * gl);
        b->lr[2 * (start + i) + 1] += (float)(x[i] * gr);
    }
}

void as_put_stereo(as_bus *b, long start, const double *x, long len, double gain, double pan, int swap) {
    double gl = gain, gr = gain;
    long i = start < 0 ? -start : 0, e = (start + len > b->n) ? b->n - start : len;
    int a = swap ? 1 : 0;
    if (pan != 0) {
        gl *= sqrt(1 - pan);
        gr *= sqrt(1 + pan);
    }
    AS_NOUNROLL for (; i < e; i++) {
        b->lr[2 * (start + i)] += (float)(x[2 * i + a] * gl);
        b->lr[2 * (start + i) + 1] += (float)(x[2 * i + 1 - a] * gr);
    }
}

void as_bus_add(as_bus *dst, const as_bus *src, double gain) {
    long i;
    AS_NOUNROLL for (i = 0; i < 2 * dst->n; i++) dst->lr[i] = (float)(dst->lr[i] + src->lr[i] * gain);
}

double as_buf_rms(const float *lr, long n) {
    double ss = 0;
    long i;
    AS_NOUNROLL for (i = 0; i < 2 * n; i++) ss += (double)lr[i] * lr[i];
    return n > 0 ? sqrt(ss / (2.0 * n)) + 1e-16 : 1e-16;
}
double as_bus_rms(const as_bus *b) { return as_buf_rms(b->lr, b->n); }

/* ------------------------------------------------------------------ vector operations
 * The few loops every stage of the mix shares, compiled once. n2: floats (2 per frame). */

void as_vscale(float *x, long n2, double g) {
    long i;
    AS_NOUNROLL for (i = 0; i < n2; i++) x[i] = (float)(x[i] * g);
}

void as_vaxpby(float *y, double b, const float *x, double a, long n2) {
    long i;
    AS_NOUNROLL for (i = 0; i < n2; i++) y[i] = (float)(a * x[i] + b * y[i]);
}

void as_vdrive(float *dst, const float *src, long n2, double a, double b, double drive) {
    long i;
    AS_NOUNROLL for (i = 0; i < n2; i++) dst[i] = (float)(a * src[i] + b * as_tanh_k(drive * src[i]));
}

void as_vsum(float *dst, const float *const *src, const double *g, int k, long n2) {
    long i;
    int j;
    AS_NOUNROLL for (i = 0; i < n2; i++) {
        double acc = 0;
        AS_NOUNROLL for (j = 0; j < k; j++)
            if (src[j]) acc += g[j] * src[j][i];
        dst[i] = (float)acc;
    }
}

void as_venv(float *lr, long n, const as_pt *p, int np) {
    long i;
    int seg = 0;
    AS_NOUNROLL for (i = 0; i < n; i++) {
        double t = (double)i / AS_SR, g;
        if (t <= p[0].t) g = p[0].v;
        else {
            while (seg < np - 1 && t > p[seg + 1].t) seg++;
            if (seg >= np - 1) g = p[np - 1].v;
            else {
                double span = p[seg + 1].t - p[seg].t;
                g = span > 0 ? p[seg].v + (p[seg + 1].v - p[seg].v) * (t - p[seg].t) / span : p[seg + 1].v;
            }
        }
        lr[2 * i] = (float)(lr[2 * i] * g);
        lr[2 * i + 1] = (float)(lr[2 * i + 1] * g);
    }
}

void as_vfade(float *lr, long n, double t0, double w, double a, double b) {
    long i;
    AS_NOUNROLL for (i = 0; i < n; i++) {
        double t = (double)i / AS_SR, g = a + b * as_ramp(w > 0 ? (t - t0) / w : (t0 - t) / -w);
        lr[2 * i] = (float)(lr[2 * i] * g);
        lr[2 * i + 1] = (float)(lr[2 * i + 1] * g);
    }
}

double as_venergy(const float *x, long a, long b) {
    double s = 0;
    long i;
    AS_NOUNROLL for (i = 2 * a; i < 2 * b; i++) s += (double)x[i] * x[i];
    return s;
}
