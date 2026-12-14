/*
 * as_fft.c - the frequency domain of Acuens Synth: a radix-2 Cooley-Tukey FFT on split
 * real / imaginary arrays, zero-phase Butterworth band shaping and stereo convolution by
 * overlap-add, the 6-band energy analysis and the band-limited noise bank.
 *
 * Two real signals share one complex FFT throughout (left in the real part, right in the
 * imaginary part): a stereo block costs one forward and one inverse transform.
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"

/* ------------------------------------------------------------------ deterministic math */

AS_COLD void as_rng_seed(as_rng *r, uint64_t seed) {
    uint64_t x = seed;
    r->s[0] = as_splitmix64(&x);
    r->s[1] = as_splitmix64(&x);
    r->s[2] = as_splitmix64(&x);
    r->s[3] = as_splitmix64(&x);
    r->has_spare = 0;
    r->spare = 0;
}

AS_COLD as_decay as_decay_init(double rate) {
    as_decay d;
    d.v = 1.0;
    d.k = as_exp(-rate / AS_SR);
    return d;
}

AS_COLD as_phasor as_phasor_init(double w, double p) {
    as_phasor q;
    as_sincos(p, &q.s, &q.c);
    as_sincos(w, &q.ks, &q.kc);
    q.n = 0;
    q.w = w;
    q.p = p;
    return q;
}

uint64_t as_rng_next(as_rng *r) {
    uint64_t *s = r->s, out = as_rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = as_rotl(s[3], 45);
    return out;
}
double as_rng_u01(as_rng *r) { return (double)(as_rng_next(r) >> 11) * (1.0 / 9007199254740992.0); }
double as_rng_uniform(as_rng *r, double a, double b) { return a + (b - a) * as_rng_u01(r); }
double as_rng_normal(as_rng *r) {
    double u1, u2, m, s, c;
    if (r->has_spare) {
        r->has_spare = 0;
        return r->spare;
    }
    do u1 = as_rng_u01(r); while (u1 <= 0);
    u2 = as_rng_u01(r);
    m = sqrt(-2.0 * as_log(u1));
    as_sincos(AS_TAU * u2, &s, &c);
    r->spare = m * s;
    r->has_spare = 1;
    return m * c;
}
uint64_t as_seed_mix(uint64_t seed, uint64_t a, uint64_t b) {
    uint64_t x = seed ^ (a * 0xD6E8FEB86659FD93ull) ^ (b * 0x9E3779B97F4A7C15ull);
    return as_splitmix64(&x);
}


AS_COLD void as_phasor_resync(as_phasor *q) { as_sincos(q->w * (double)q->n + q->p, &q->s, &q->c); }

double as_sin(double x) { return as_sinf(x); }
double as_cos(double x) { return as_cos_k(as_reduce(x)); }
void as_sincos(double x, double *s, double *c) { as_sincosf(x, s, c); }

void as_sincos_precise(double x, double *s, double *c) {
    double r = as_reduce(x), r2 = r * r;
    *s = r * (1.0 + r2 * (-1.0 / 6.0 + r2 * (1.0 / 120.0 + r2 * (-1.0 / 5040.0 + r2 * (1.0 / 362880.0 +
         r2 * (-1.0 / 39916800.0 + r2 * (1.0 / 6227020800.0 + r2 * (-1.0 / 1307674368000.0 +
         r2 * (1.0 / 355687428096000.0 + r2 * (-1.0 / 121645100408832000.0 +
         r2 * (1.0 / 51090942171709440000.0 + r2 * (-1.0 / 25852016738884976640000.0))))))))))));
    *c = 1.0 + r2 * (-0.5 + r2 * (1.0 / 24.0 + r2 * (-1.0 / 720.0 + r2 * (1.0 / 40320.0 + r2 * (-1.0 / 3628800.0 +
         r2 * (1.0 / 479001600.0 + r2 * (-1.0 / 87178291200.0 + r2 * (1.0 / 20922789888000.0 +
         r2 * (-1.0 / 6402373705728000.0 + r2 * (1.0 / 2432902008176640000.0 +
         r2 * (-1.0 / 1124000727777607680000.0 + r2 * (1.0 / 620448401733239439360000.0))))))))))));
}

double as_exp(double x) { return as_exp_k(x); }

/* x = m 2^e, m in [sqrt(1/2), sqrt(2)), log m = 2 atanh((m - 1) / (m + 1)) */
double as_log(double x) {
    union { double d; uint64_t u; } b;
    int e;
    double m, s, s2, t;
    if (!(x > 0)) return -745.0;
    if (x < 2.2250738585072014e-308) return -708.4; /* subnormal: far below anything audible */
    b.d = x;
    e = (int)((b.u >> 52) & 0x7FF) - 1023;
    b.u = (b.u & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
    m = b.d;
    if (m > 1.4142135623730951) {
        m *= 0.5;
        e++;
    }
    s = (m - 1.0) / (m + 1.0);
    s2 = s * s;
    t = s2 * (1.0 / 3.0 + s2 * (1.0 / 5.0 + s2 * (1.0 / 7.0 + s2 * (1.0 / 9.0 + s2 * (1.0 / 11.0 + s2 * (1.0 / 13.0 +
        s2 * (1.0 / 15.0 + s2 * (1.0 / 17.0 + s2 * (1.0 / 19.0 + s2 * (1.0 / 21.0))))))))));
    return (double)e * 6.93147180369123816490e-01 + (2.0 * s + 2.0 * s * t + (double)e * 1.90821492927058770002e-10);
}
double as_log10(double x) { return as_log(x) * 0.4342944819032518; }
double as_pow(double x, double y) { return x <= 0 ? (y == 0 ? 1.0 : 0.0) : as_exp(y * as_log(x)); }
double as_tanh(double x) { return as_tanh_k(x); }
double as_hz(double midi) { return 440.0 * as_exp((midi - 69.0) * (AS_LN2 / 12.0)); }
double as_db_to_gain(double db) { return as_exp(db * (AS_LN10 / 20.0)); }
double as_gain_to_db(double g) { return 20.0 * as_log10(g > 1e-12 ? g : 1e-12); }

/* ------------------------------------------------------------------ the transform */

/* Twiddles exp(-i pi j / h) for every stage h = 1, 2, 4 ... n/2, stage h at offset h - 1:
 * the same numbers for every transform size, so one table of the largest size serves all.
 * The last stage is computed (an eighth of it by sin / cos, the rest by symmetry), the
 * earlier ones are strides of it. */
AS_COLD static int twiddles_make(long n, double **twr, double **twi) {
    long half = n / 2, off = half - 1, j, h;
    double *r = (double *)malloc(sizeof(double) * (size_t)n), *i = (double *)malloc(sizeof(double) * (size_t)n);
    if (!r || !i) {
        free(r);
        free(i);
        return AS_ERR_NOMEM;
    }
    r[0] = 1.0;
    i[0] = 0.0;
    if (half >= 8) {
        long q = half / 2, e = half / 4; /* angle pi j / half: q is pi / 2, e is pi / 4 */
        for (j = 0; j <= e; j++) {
            double s, c;
            as_sincos_precise(AS_PI * (double)j / (double)half, &s, &c);
            r[off + j] = c;            /* cos(a) */
            i[off + j] = -s;           /* -sin(a) */
            r[off + q - j] = s;        /* cos(pi/2 - a) = sin(a) */
            i[off + q - j] = -c;       /* -sin(pi/2 - a) = -cos(a) */
        }
        for (j = 1; j < q; j++) {      /* a + pi/2: cos = -sin(a), -sin = -cos(a) */
            r[off + q + j] = i[off + j];
            i[off + q + j] = -r[off + j];
        }
        r[off + q] = 0.0;
        i[off + q] = -1.0;
    } else {
        for (j = 0; j < half; j++) {
            double s, c;
            as_sincos_precise(-AS_PI * (double)j / (double)half, &s, &c);
            r[off + j] = c;
            i[off + j] = s;
        }
    }
    for (h = half / 2; h >= 1; h /= 2) {
        long stride = half / h;
        for (j = 0; j < h; j++) {
            r[h - 1 + j] = r[off + j * stride];
            i[h - 1 + j] = i[off + j * stride];
        }
    }
    *twr = r;
    *twi = i;
    return AS_OK;
}

AS_COLD static as_fft_plan *plan_new(int logn, double *twr, double *twi) {
    as_fft_plan *p;
    long n;
    uint32_t i;
    if (logn < 1 || logn > 22) return NULL;
    n = 1L << logn;
    p = (as_fft_plan *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->logn = logn;
    p->n = (int)n;
    p->rev = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)n);
    if (twr) {
        p->twr = twr;
        p->twi = twi;
        p->shared = 1;
    } else if (twiddles_make(n, &p->twr, &p->twi)) {
        free(p->rev);
        p->rev = NULL;
    }
    if (!p->twr || !p->rev) {
        as_fft_plan_free(p);
        return NULL;
    }
    p->rev[0] = 0;
    for (i = 1; i < (uint32_t)n; i++) p->rev[i] = (p->rev[i >> 1] >> 1) | ((i & 1u) << (logn - 1));
    return p;
}

AS_COLD as_fft_plan *as_fft_plan_new(int logn) { return plan_new(logn, NULL, NULL); }

AS_COLD void as_fft_plan_free(as_fft_plan *p) {
    if (!p) return;
    if (!p->shared) {
        free(p->twr);
        free(p->twi);
    }
    free(p->rev);
    free(p);
}

/* one stage over n points: the butterflies (k + j, k + j + h), twiddle j of the stage */
AS_NOINLINE static void fft_stage(double *re, double *im, long n, long h, const double *twr, const double *twi) {
    const double *wr = twr + (h - 1), *wi = twi + (h - 1);
    long k, j;
    for (k = 0; k < n; k += 2 * h) {
        double *ar = re + k, *ai = im + k, *br = re + k + h, *bi = im + k + h;
        AS_NOUNROLL for (j = 0; j < h; j++) {
            double xr = br[j], xi = bi[j];
            double tr = wr[j] * xr - wi[j] * xi, ti = wr[j] * xi + wi[j] * xr;
            double yr = ar[j], yi = ai[j];
            ar[j] = yr + tr;
            ai[j] = yi + ti;
            br[j] = yr - tr;
            bi[j] = yi - ti;
        }
    }
}

/* stages h and 2h in one pass over n points (4h <= n): for each group of four points, stage
 * h's two butterflies, then stage 2h's two; the same operations on the same values as two
 * passes of fft_stage, in half the memory traffic */
AS_NOINLINE static void fft_stage2(double *re, double *im, long n, long h, const double *twr, const double *twi) {
    const double *ur = twr + (h - 1), *ui = twi + (h - 1), *vr = twr + (2 * h - 1), *vi = twi + (2 * h - 1);
    long k, j;
    for (k = 0; k < n; k += 4 * h) {
        double *r0 = re + k, *i0 = im + k, *r1 = r0 + h, *i1 = i0 + h, *r2 = r1 + h, *i2 = i1 + h, *r3 = r2 + h, *i3 = i2 + h;
        AS_NOUNROLL for (j = 0; j < h; j++) {
            double a0r = r0[j], a0i = i0[j], a1r = r1[j], a1i = i1[j], a2r = r2[j], a2i = i2[j], a3r = r3[j], a3i = i3[j];
            double tr, ti, wr = ur[j], wi = ui[j];
            /* stage h: (0, 1) and (2, 3), both with twiddle j */
            tr = wr * a1r - wi * a1i;
            ti = wr * a1i + wi * a1r;
            a1r = a0r - tr;
            a1i = a0i - ti;
            a0r = a0r + tr;
            a0i = a0i + ti;
            tr = wr * a3r - wi * a3i;
            ti = wr * a3i + wi * a3r;
            a3r = a2r - tr;
            a3i = a2i - ti;
            a2r = a2r + tr;
            a2i = a2i + ti;
            /* stage 2h: (0, 2) with twiddle j, (1, 3) with twiddle j + h */
            wr = vr[j];
            wi = vi[j];
            tr = wr * a2r - wi * a2i;
            ti = wr * a2i + wi * a2r;
            r0[j] = a0r + tr;
            i0[j] = a0i + ti;
            r2[j] = a0r - tr;
            i2[j] = a0i - ti;
            wr = vr[j + h];
            wi = vi[j + h];
            tr = wr * a3r - wi * a3i;
            ti = wr * a3i + wi * a3r;
            r1[j] = a1r + tr;
            i1[j] = a1i + ti;
            r3[j] = a1r - tr;
            i3[j] = a1i - ti;
        }
    }
}

/* the stages h, 2h, .. below hend over n points, two at a time where they fit */
static void fft_stages(double *re, double *im, long n, long h, long hend, const double *twr, const double *twi) {
    while (h < hend) {
        if (4 * h <= hend) {
            fft_stage2(re, im, n, h, twr, twi);
            h <<= 2;
        } else {
            fft_stage(re, im, n, h, twr, twi);
            h <<= 1;
        }
    }
}

/* the stages whose butterflies stay inside FFT_CHUNK points run chunk by chunk, in cache;
 * the result does not depend on the order of independent butterflies */
#define FFT_CHUNK 2048

static void fft_forward(const as_fft_plan *p, double *re, double *im) {
    long n = p->n, i, h, k, c, chunk = n < FFT_CHUNK ? n : FFT_CHUNK;
    for (i = 0; i < n; i++) {
        long r = (long)p->rev[i];
        if (r > i) {
            double t = re[i];
            re[i] = re[r];
            re[r] = t;
            t = im[i];
            im[i] = im[r];
            im[r] = t;
        }
    }
    if (n < 4) {
        for (k = 0; k < n; k += 2) {
            double ar = re[k], ai = im[k], br = re[k + 1], bi = im[k + 1];
            re[k] = ar + br;
            im[k] = ai + bi;
            re[k + 1] = ar - br;
            im[k + 1] = ai - bi;
        }
        return;
    }
    for (c = 0; c < n; c += chunk) {
        double *cr = re + c, *ci = im + c;
        /* first two stages together: a radix-4 butterfly with twiddles 1 and -i */
        for (k = 0; k < chunk; k += 4) {
            double a0r = cr[k] + cr[k + 1], a0i = ci[k] + ci[k + 1];
            double a1r = cr[k] - cr[k + 1], a1i = ci[k] - ci[k + 1];
            double b0r = cr[k + 2] + cr[k + 3], b0i = ci[k + 2] + ci[k + 3];
            double b1r = cr[k + 2] - cr[k + 3], b1i = ci[k + 2] - ci[k + 3];
            cr[k] = a0r + b0r;
            ci[k] = a0i + b0i;
            cr[k + 2] = a0r - b0r;
            ci[k + 2] = a0i - b0i;
            /* b1 times -i: (b1i, -b1r) */
            cr[k + 1] = a1r + b1i;
            ci[k + 1] = a1i - b1r;
            cr[k + 3] = a1r - b1i;
            ci[k + 3] = a1i + b1r;
        }
        fft_stages(cr, ci, chunk, 4, chunk, p->twr, p->twi);
    }
    h = chunk;
    fft_stages(re, im, n, h, n, p->twr, p->twi);
}

void as_fft(const as_fft_plan *p, double *re, double *im, int inverse) {
    long i, n = p->n;
    if (!inverse) {
        fft_forward(p, re, im);
        return;
    }
    /* inverse: conj(FFT(conj(x))) / n */
    AS_NOUNROLL for (i = 0; i < n; i++) im[i] = -im[i];
    fft_forward(p, re, im);
    {
        double s = 1.0 / (double)n;
        AS_NOUNROLL for (i = 0; i < n; i++) {
            re[i] *= s;
            im[i] = -im[i] * s;
        }
    }
}

AS_COLD int as_plans_make(as_plans *ps, int lo, int hi) {
    int k;
    memset(ps, 0, sizeof *ps);
    if (lo < 1 || hi > 22 || lo > hi) return AS_ERR_ARG;
    if (twiddles_make(1L << hi, &ps->twr, &ps->twi)) return AS_ERR_NOMEM;
    for (k = lo; k <= hi; k++) {
        ps->p[k] = plan_new(k, ps->twr, ps->twi);
        if (!ps->p[k]) {
            as_plans_free(ps);
            return AS_ERR_NOMEM;
        }
    }
    return AS_OK;
}

AS_COLD void as_plans_free(as_plans *ps) {
    int k;
    for (k = 0; k < 23; k++) {
        as_fft_plan_free(ps->p[k]);
        ps->p[k] = NULL;
    }
    free(ps->twr);
    free(ps->twi);
    ps->twr = ps->twi = NULL;
}

AS_COLD const as_fft_plan *as_plans_get(const as_plans *ps, int logn) {
    return (logn >= 0 && logn < 23) ? ps->p[logn] : NULL;
}

/* ------------------------------------------------------------------ responses */

double as_bw_response(double f, double lo, double hi, int order) {
    double r = 1.0, x;
    int k;
    if (f < 0) f = -f;
    if (hi > 0) {
        x = f / hi;
        {
            double x2 = x * x, p = 1.0;
            for (k = 0; k < order; k++) p *= x2;
            r = 1.0 / sqrt(1.0 + p);
        }
    }
    if (lo > 0) {
        if (f <= 0) return 0.0;
        x = lo / f;
        {
            double x2 = x * x, p = 1.0;
            for (k = 0; k < order; k++) p *= x2;
            r *= 1.0 / sqrt(1.0 + p);
        }
    }
    return r;
}

static long pow2_at_least(long v) {
    long p = 1;
    while (p < v) p <<= 1;
    return p;
}
static int log2_of(long p) {
    int k = 0;
    while ((1L << k) < p) k++;
    return k;
}

/* ------------------------------------------------------------------ band shaping */

/* One group of consecutive blocks, accumulated into a buffer of its own. The groups are fixed
 * by the length alone (never by the executor), and their buffers are summed in group order:
 * every sample receives the same additions in the same order, with or without threads. */
typedef struct shape_job {
    const as_fft_plan *p;
    const float *src;
    const double *resp;
    long n, q, nfft, l, b0, b1, buf0, buflen;
    float *buf;
    int err;
} shape_job;

static void shape_blocks(void *arg) {
    shape_job *j = (shape_job *)arg;
    long nfft = j->nfft, half = nfft / 2, b, k;
    double *re = (double *)malloc(sizeof(double) * (size_t)nfft), *im = (double *)malloc(sizeof(double) * (size_t)nfft);
    if (!re || !im) {
        free(re);
        free(im);
        j->err = AS_ERR_NOMEM;
        return;
    }
    AS_NOUNROLL for (b = j->b0; b < j->b1; b++) {
        long start = b * j->l, cnt = (j->n - start < j->l) ? j->n - start : j->l;
        memset(re, 0, sizeof(double) * (size_t)nfft);
        memset(im, 0, sizeof(double) * (size_t)nfft);
        AS_NOUNROLL for (k = 0; k < cnt; k++) {
            re[k] = j->src[2 * (start + k)];
            im[k] = j->src[2 * (start + k) + 1];
        }
        as_fft(j->p, re, im, 0);
        /* a real, even response applies to both packed channels at once */
        re[0] *= j->resp[0];
        im[0] *= j->resp[0];
        AS_NOUNROLL for (k = 1; k < half; k++) {
            re[k] *= j->resp[k];
            im[k] *= j->resp[k];
            re[nfft - k] *= j->resp[k];
            im[nfft - k] *= j->resp[k];
        }
        re[half] *= j->resp[half];
        im[half] *= j->resp[half];
        as_fft(j->p, re, im, 1);
        /* the block's output covers [start - q, start + cnt + q): the part before start is
         * wrapped to the end of the circular result */
        AS_NOUNROLL for (k = 0; k < cnt + j->q && start + k < j->n; k++) {
            long o = start + k - j->buf0;
            j->buf[2 * o] += (float)re[k];
            j->buf[2 * o + 1] += (float)im[k];
        }
        AS_NOUNROLL for (k = 1; k <= j->q && start - k >= 0; k++) {
            long o = start - k - j->buf0;
            j->buf[2 * o] += (float)re[nfft - k];
            j->buf[2 * o + 1] += (float)im[nfft - k];
        }
    }
    free(re);
    free(im);
    j->err = AS_OK;
}

#define SHAPE_GROUPS 4

int as_shape_to(const as_plans *ps, const float *src, float *dst, long n, double lo, double hi, int order, double gain,
                const as_executor *ex) {
    double fc = (lo > 0) ? lo : hi, *resp;
    long q, nfft, l, i, nblocks, half;
    int logn, g, ng, err = AS_OK;
    const as_fft_plan *p;
    shape_job jobs[SHAPE_GROUPS];
    void *args[SHAPE_GROUPS];
    if (n <= 0) return AS_OK;
    if (fc <= 0) { /* nothing to shape */
        AS_NOUNROLL for (i = 0; i < 2 * n; i++) dst[i] = (float)(src[i] * gain);
        return AS_OK;
    }
    /* the zero-phase kernel decays within ~4 / fc on each side (its nearest pole is fc / 2
     * off the real axis): that margin on each side of every block */
    q = pow2_at_least((long)(4.0 * AS_SR / fc));
    if (q < 256) q = 256;
    if (q > 8192) q = 8192;
    nfft = 8 * q;
    if (nfft < 4096) nfft = 4096;
    logn = log2_of(nfft);
    p = as_plans_get(ps, logn);
    if (!p) return AS_ERR_ARG;
    l = nfft - 2 * q;
    half = nfft / 2;
    nblocks = (n + l - 1) / l;
    ng = nblocks < SHAPE_GROUPS ? (int)nblocks : SHAPE_GROUPS;
    resp = (double *)malloc(sizeof(double) * (size_t)(half + 1));
    if (!resp) return AS_ERR_NOMEM;
    AS_NOUNROLL for (i = 0; i <= half; i++) resp[i] = gain * as_bw_response((double)i * AS_SR / (double)nfft, lo, hi, order);
    AS_NOUNROLL for (g = 0; g < ng; g++) {
        shape_job *j = &jobs[g];
        j->p = p;
        j->src = src;
        j->resp = resp;
        j->n = n;
        j->q = q;
        j->nfft = nfft;
        j->l = l;
        j->b0 = nblocks * g / ng;
        j->b1 = nblocks * (g + 1) / ng;
        j->buf0 = j->b0 * l - q;
        if (j->buf0 < 0) j->buf0 = 0;
        j->buflen = (j->b1 * l + q < n ? j->b1 * l + q : n) - j->buf0;
        j->buf = (float *)calloc((size_t)(j->buflen > 0 ? j->buflen : 1) * 2, sizeof(float));
        j->err = j->buf ? AS_OK : AS_ERR_NOMEM;
        args[g] = j;
    }
    AS_NOUNROLL for (g = 0; g < ng; g++)
        if (jobs[g].err) err = jobs[g].err;
    if (!err) {
        as_parallel(ex, shape_blocks, args, ng);
        AS_NOUNROLL for (g = 0; g < ng; g++)
            if (jobs[g].err) err = jobs[g].err;
    }
    if (!err) {
        /* the groups in order; dst may be src, which no group reads any more */
        AS_NOUNROLL for (i = 0; i < 2 * n; i++) dst[i] = 0.0f;
        AS_NOUNROLL for (g = 0; g < ng; g++) {
            const shape_job *j = &jobs[g];
            float *d = dst + 2 * j->buf0;
            long k;
            AS_NOUNROLL for (k = 0; k < 2 * j->buflen; k++) d[k] += j->buf[k];
        }
    }
    AS_NOUNROLL for (g = 0; g < ng; g++) free(jobs[g].buf);
    free(resp);
    return err;
}

int as_shape(const as_plans *ps, float *lr, long n, double lo, double hi, int order) {
    return as_shape_to(ps, lr, lr, n, lo, hi, order, 1.0, NULL);
}

/* ------------------------------------------------------------------ convolution */

int as_convolve(const as_plans *ps, const float *x, long n, long x0, long x1, double a, double b, const double *hl,
                const double *hr, long nh, double lo, double hi, int order, float *y) {
    const long slack = 2048; /* room for the shaped impulse's ringing on both sides */
    long best_n = 0, l, half, k, start;
    double best_cost = 0, *re, *im, *hlr, *hli, *hrr, *hri;
    int logn, best_log = 0;
    const as_fft_plan *p;
    if (x0 < 0) x0 = 0;
    if (x1 > n) x1 = n;
    if (x1 <= x0 || nh <= 0) return AS_OK;
    /* the block size with the least work: blocks * N log N */
    AS_NOUNROLL for (logn = 14; logn <= 19; logn++) {
        long nf = 1L << logn, lb = nf - nh - 2 * slack, blocks;
        double cost;
        if (lb < 4096 || !as_plans_get(ps, logn)) continue;
        blocks = (x1 - x0 + lb - 1) / lb;
        cost = (double)blocks * (double)nf * logn + (double)nf * logn; /* + the impulse's own FFT */
        if (!best_n || cost < best_cost) {
            best_n = nf;
            best_cost = cost;
            best_log = logn;
        }
    }
    if (!best_n) return AS_ERR_ARG;
    p = as_plans_get(ps, best_log);
    l = best_n - nh - 2 * slack;
    half = best_n / 2;
    re = (double *)calloc((size_t)best_n, sizeof(double));
    im = (double *)calloc((size_t)best_n, sizeof(double));
    hlr = (double *)malloc(sizeof(double) * (size_t)(half + 1));
    hli = (double *)malloc(sizeof(double) * (size_t)(half + 1));
    hrr = (double *)malloc(sizeof(double) * (size_t)(half + 1));
    hri = (double *)malloc(sizeof(double) * (size_t)(half + 1));
    if (!re || !im || !hlr || !hli || !hrr || !hri) {
        free(re);
        free(im);
        free(hlr);
        free(hli);
        free(hrr);
        free(hri);
        return AS_ERR_NOMEM;
    }
    /* the two impulses in one transform, separated: HL = (P[k] + P*[N-k]) / 2,
     * HR = (P[k] - P*[N-k]) / 2i; then the band shaping */
    AS_NOUNROLL for (k = 0; k < nh; k++) {
        re[k] = hl[k];
        im[k] = hr[k];
    }
    as_fft(p, re, im, 0);
    AS_NOUNROLL for (k = 0; k <= half; k++) {
        long m = (best_n - k) & (best_n - 1);
        double pr = re[k], pi = im[k], qr = re[m], qi = -im[m]; /* q = conj(P[N-k]) */
        double g = (lo > 0 || hi > 0) ? as_bw_response((double)k * AS_SR / (double)best_n, lo, hi, order) : 1.0;
        hlr[k] = 0.5 * (pr + qr) * g;
        hli[k] = 0.5 * (pi + qi) * g;
        /* (P - q) / 2i = ((pi - qi) - i (pr - qr)) / 2 */
        hrr[k] = 0.5 * (pi - qi) * g;
        hri[k] = -0.5 * (pr - qr) * g;
    }
    AS_NOUNROLL for (start = x0; start < x1; start += l) {
        long cnt = (x1 - start < l) ? x1 - start : l;
        memset(re, 0, sizeof(double) * (size_t)best_n);
        memset(im, 0, sizeof(double) * (size_t)best_n);
        AS_NOUNROLL for (k = 0; k < cnt; k++) {
            double xl = x[2 * (start + k)], xr = x[2 * (start + k) + 1];
            re[k] = a * xl + b * xr;
            im[k] = a * xr + b * xl;
        }
        as_fft(p, re, im, 0);
        AS_NOUNROLL for (k = 0; k <= half; k++) {
            long m = (best_n - k) & (best_n - 1);
            double zr = re[k], zi = im[k], cr = re[m], ci = -im[m];
            /* U = (Z + C) / 2, V = (Z - C) / 2i with C = conj(Z[N-k]) */
            double ur = 0.5 * (zr + cr), ui = 0.5 * (zi + ci);
            double vr = 0.5 * (zi - ci), vi = -0.5 * (zr - cr);
            /* A = U HL, B = V HR; Y[k] = A + iB, Y[N-k] = conj(A) + i conj(B) */
            double ar = ur * hlr[k] - ui * hli[k], ai = ur * hli[k] + ui * hlr[k];
            double br = vr * hrr[k] - vi * hri[k], bi = vr * hri[k] + vi * hrr[k];
            re[k] = ar - bi;
            im[k] = ai + br;
            if (m != k) {
                re[m] = ar + bi;
                im[m] = -ai + br;
            }
        }
        as_fft(p, re, im, 1);
        AS_NOUNROLL for (k = 0; k < best_n - slack && start + k < n; k++) {
            y[2 * (start + k)] += (float)re[k];
            y[2 * (start + k) + 1] += (float)im[k];
        }
        AS_NOUNROLL for (k = 1; k <= slack && start - k >= 0; k++) {
            y[2 * (start - k)] += (float)re[best_n - k];
            y[2 * (start - k) + 1] += (float)im[best_n - k];
        }
    }
    free(re);
    free(im);
    free(hlr);
    free(hli);
    free(hrr);
    free(hri);
    return AS_OK;
}

/* ------------------------------------------------------------------ 6-band analysis */

const double as_band_edges[AS_BANDS + 1] = {20, 90, 250, 700, 2500, 8000, 20000};

void as_bands6(const as_plans *ps, const float *lr, long n, int rate, double out[AS_BANDS]) {
    const int logn = 14;
    const long nf = 1L << logn, hop = nf / 2;
    const as_fft_plan *p = as_plans_get(ps, logn);
    double *re, *im, *win, tot = 0;
    long start, k;
    int b;
    AS_NOUNROLL for (b = 0; b < AS_BANDS; b++) out[b] = 0;
    if (!p || n <= 0) return;
    re = (double *)malloc(sizeof(double) * (size_t)nf);
    im = (double *)malloc(sizeof(double) * (size_t)nf);
    win = (double *)malloc(sizeof(double) * (size_t)nf);
    if (!re || !im || !win) {
        free(re);
        free(im);
        free(win);
        return;
    }
    AS_NOUNROLL for (k = 0; k < nf; k++) win[k] = 0.5 - 0.5 * as_cos(AS_TAU * (double)k / (double)nf);
    /* two hops at a time: block s in the real part, block s + hop in the imaginary part */
    AS_NOUNROLL for (start = -hop; start < n; start += 2 * hop) {
        long half = nf / 2;
        AS_NOUNROLL for (k = 0; k < nf; k++) {
            long i0 = start + k, i1 = start + hop + k;
            re[k] = (i0 >= 0 && i0 < n) ? 0.5 * ((double)lr[2 * i0] + lr[2 * i0 + 1]) * win[k] : 0.0;
            im[k] = (i1 >= 0 && i1 < n) ? 0.5 * ((double)lr[2 * i1] + lr[2 * i1 + 1]) * win[k] : 0.0;
        }
        as_fft(p, re, im, 0);
        AS_NOUNROLL for (k = 1; k < half; k++) {
            long m = nf - k;
            double ur = 0.5 * (re[k] + re[m]), ui = 0.5 * (im[k] - im[m]);
            double vr = 0.5 * (im[k] + im[m]), vi = -0.5 * (re[k] - re[m]);
            double e = ur * ur + ui * ui + vr * vr + vi * vi, f = (double)k * rate / (double)nf;
            AS_NOUNROLL for (b = 0; b < AS_BANDS; b++)
                if (f >= as_band_edges[b] && f < as_band_edges[b + 1]) {
                    out[b] += e;
                    break;
                }
        }
    }
    AS_NOUNROLL for (b = 0; b < AS_BANDS; b++) tot += out[b];
    if (tot > 0)
        AS_NOUNROLL for (b = 0; b < AS_BANDS; b++) out[b] /= tot;
    free(re);
    free(im);
    free(win);
}

/* ------------------------------------------------------------------ the noise bank */

static const struct { double lo, hi; int order, logn; } NZ[AS_NZ_COUNT] = {
    {1250, 5200, 3, 16},   /* kick beater */
    {1050, 8700, 3, 16},   /* snare snap */
    {7800, 14900, 3, 16},  /* snare sizzle */
    {2780, 7240, 5, 16},   /* snare wires */
    {890, 7000, 3, 16},    /* snare air */
    {142, 208, 6, 16},     /* the snare room's resonance cloud */
    {6650, 14800, 3, 16},  /* hat edge */
    {11900, 16300, 8, 16}, /* hat top */
    {6030, 8000, 6, 16},   /* hat body */
    {1150, 7400, 3, 16},   /* tom edge */
    {4300, 13300, 3, 16},  /* shimmer, high */
    {1940, 7800, 3, 16},   /* shimmer, low */
    {1560, 4030, 6, 17},   /* sweep */
    {2750, 5450, 6, 17},   /* sweep, upper */
};

typedef struct nz_job { as_noise_bank *nb; const as_plans *ps; uint64_t seed; int a, b, err; } nz_job;

/* two specifications of the same length in one inverse transform: random Gaussian spectra,
 * Hermitian each, times the band response; real part a, imaginary part b */
AS_COLD static void nz_pair(void *arg) {
    nz_job *j = (nz_job *)arg;
    int logn = NZ[j->a].logn;
    long nf = 1L << logn, half = nf / 2, k;
    const as_fft_plan *p = as_plans_get(j->ps, logn);
    double *re = (double *)calloc((size_t)nf, sizeof(double)), *im = (double *)calloc((size_t)nf, sizeof(double));
    as_rng rng;
    int w;
    if (!re || !im || !p) {
        free(re);
        free(im);
        j->err = AS_ERR_NOMEM;
        return;
    }
    as_rng_seed(&rng, as_seed_mix(j->seed, 0x4E5A, (uint64_t)j->a));
    for (k = 1; k < half; k++) {
        double f = (double)k * AS_SR / (double)nf;
        double ga = as_bw_response(f, NZ[j->a].lo, NZ[j->a].hi, NZ[j->a].order);
        double gb = as_bw_response(f, NZ[j->b].lo, NZ[j->b].hi, NZ[j->b].order);
        double ar = as_rng_normal(&rng) * ga, ai = as_rng_normal(&rng) * ga;
        double br = as_rng_normal(&rng) * gb, bi = as_rng_normal(&rng) * gb;
        /* Z[k] = A + iB, Z[N-k] = conj(A) + i conj(B) */
        re[k] = ar - bi;
        im[k] = ai + br;
        re[nf - k] = ar + bi;
        im[nf - k] = -ai + br;
    }
    as_fft(p, re, im, 1);
    for (w = 0; w < 2; w++) {
        int which = w ? j->b : j->a;
        double *v = w ? im : re, ss = 0, g;
        float *dst = j->nb->buf[which];
        for (k = 0; k < nf; k++) ss += v[k] * v[k];
        g = ss > 0 ? 1.0 / sqrt(ss / (double)nf) : 0.0;
        for (k = 0; k < nf; k++) dst[k] = (float)(v[k] * g);
    }
    free(re);
    free(im);
    j->err = AS_OK;
}

AS_COLD int as_noise_bank_make(as_noise_bank *nb, const as_plans *ps, uint64_t seed, const as_executor *ex) {
    nz_job jobs[AS_NZ_COUNT / 2];
    void *args[AS_NZ_COUNT / 2];
    int i;
    memset(nb, 0, sizeof *nb);
    for (i = 0; i < AS_NZ_COUNT; i++) {
        nb->buf[i] = (float *)malloc(sizeof(float) * (size_t)(1L << NZ[i].logn));
        if (!nb->buf[i]) {
            as_noise_bank_free(nb);
            return AS_ERR_NOMEM;
        }
    }
    for (i = 0; i < AS_NZ_COUNT / 2; i++) {
        jobs[i].nb = nb;
        jobs[i].ps = ps;
        jobs[i].seed = seed;
        jobs[i].a = 2 * i;
        jobs[i].b = 2 * i + 1;
        jobs[i].err = AS_ERR_NOMEM;
        /* the last pair (the two sweeps, 2^17 points) is the longest: started first. Each pair
         * is seeded by its own bands, so the order changes no sample. */
        args[AS_NZ_COUNT / 2 - 1 - i] = &jobs[i];
    }
    as_parallel(ex, nz_pair, args, AS_NZ_COUNT / 2);
    for (i = 0; i < AS_NZ_COUNT / 2; i++)
        if (jobs[i].err) {
            as_noise_bank_free(nb);
            return jobs[i].err;
        }
    return AS_OK;
}

AS_COLD void as_noise_bank_free(as_noise_bank *nb) {
    int i;
    for (i = 0; i < AS_NZ_COUNT; i++) {
        free(nb->buf[i]);
        nb->buf[i] = NULL;
    }
}

void as_noise_read(const as_noise_bank *nb, int which, uint64_t off, double *x, long n) {
    long mask = (1L << NZ[which].logn) - 1, i, o = (long)(off & (uint64_t)mask);
    const float *src = nb->buf[which];
    AS_NOUNROLL for (i = 0; i < n; i++) x[i] = src[(o + i) & mask];
}

/* ------------------------------------------------------------------ live spectrum */

struct as_spectrum { as_fft_plan *p; double *re, *im, *win; int logn; };

AS_COLD as_spectrum *as_spectrum_new(int logn) {
    as_spectrum *sp;
    long n, i;
    if (logn < 8 || logn > 15) return NULL;
    n = 1L << logn;
    sp = (as_spectrum *)calloc(1, sizeof *sp);
    if (!sp) return NULL;
    sp->logn = logn;
    sp->p = as_fft_plan_new(logn);
    sp->re = (double *)malloc(sizeof(double) * (size_t)n);
    sp->im = (double *)malloc(sizeof(double) * (size_t)n);
    sp->win = (double *)malloc(sizeof(double) * (size_t)n);
    if (!sp->p || !sp->re || !sp->im || !sp->win) {
        as_spectrum_free(sp);
        return NULL;
    }
    for (i = 0; i < n; i++) sp->win[i] = 0.5 - 0.5 * as_cos(AS_TAU * (double)i / (double)n);
    return sp;
}

AS_COLD void as_spectrum_free(as_spectrum *sp) {
    if (!sp) return;
    as_fft_plan_free(sp->p);
    free(sp->re);
    free(sp->im);
    free(sp->win);
    free(sp);
}

void as_spectrum_run(as_spectrum *sp, const float *lr, long frames, long pos, double band_db[AS_BANDS], float *bins, int nbins) {
    long n = 1L << sp->logn, half = n / 2, i;
    double band[AS_BANDS], norm;
    int b, k;
    for (i = 0; i < n; i++) {
        long s = pos - n + i;
        sp->re[i] = (s >= 0 && s < frames) ? .5 * ((double)lr[2 * s] + lr[2 * s + 1]) * sp->win[i] : 0.0;
        sp->im[i] = 0;
    }
    as_fft(sp->p, sp->re, sp->im, 0);
    /* power relative to a full-scale sine through the Hann window (coherent gain 1/2) */
    norm = 1.0 / ((double)n * (double)n / 16.0);
    for (b = 0; b < AS_BANDS; b++) band[b] = 0;
    for (k = 0; k < nbins; k++) bins[k] = 0;
    for (i = 1; i < half; i++) {
        double f = (double)i * AS_SR / (double)n, e = (sp->re[i] * sp->re[i] + sp->im[i] * sp->im[i]) * norm;
        sp->re[i] = e; /* keep the power for the log bins */
        for (b = 0; b < AS_BANDS; b++)
            if (f >= as_band_edges[b] && f < as_band_edges[b + 1]) band[b] += e;
    }
    for (b = 0; b < AS_BANDS; b++) band_db[b] = 10.0 * as_log10(band[b] + 1e-12);
    /* log-spaced bins, 20 Hz .. 20 kHz: the mean power of the FFT bins inside each, or (where a
     * bin is narrower than the FFT's resolution, in the bass) the power at its centre */
    for (k = 0; k < nbins; k++) {
        double f0 = 20.0 * as_exp(as_log(1000.0) * k / nbins), f1 = 20.0 * as_exp(as_log(1000.0) * (k + 1) / nbins), acc = 0;
        long a = (long)(f0 * n / AS_SR + .5), z = (long)(f1 * n / AS_SR + .5), j;
        if (a < 1) a = 1;
        if (z <= a) z = a + 1;
        if (z > half) z = half;
        for (j = a; j < z; j++) acc += sp->re[j];
        bins[k] = (float)(10.0 * as_log10(acc / (double)(z - a > 0 ? z - a : 1) + 1e-12));
    }
}
