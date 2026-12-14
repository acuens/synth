/*
 * test_dsp.c - unit tests of the Acuens Synth core.
 *
 *   test_dsp [--fuzz N] [--quick]
 *
 * FFT and inverse FFT round trip (< 1e-6) and against a direct DFT; convolution of a unit
 * impulse (< 1e-5); zero-phase band shaping (a symmetric kernel); the PRNG's fixed sequence;
 * BS.1770-4: a 1 kHz sine at -3 dBFS in both channels reads -3.01 LUFS (< 0.1 dB), the
 * gates, other sample rates; true peak of a quarter-rate sine between its samples; the
 * limiter holding a hot mix under its ceiling; the rooms' unit-energy impulses; the .asynth
 * parser against malformed and hostile input (mutations, long lines, huge numbers and
 * lengths, notes out of range) and its write / parse round trip; every preset rendered
 * without NaN or Inf at -12.8 LUFS and <= -1.0 dBTP; beats and keystrokes on the grid with
 * no lag; the same bits with and without an executor; the SFX mixed in place inside the
 * buffer's bounds, and nonsense arguments to the SFX core refused; WAV encode / decode and
 * malformed WAV files; UTF-8 (Chinese) directory and file names through the engine's file
 * calls and whole-file reads sized to the file; a silent or faint mix left at 0 dB.
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"
#include "as_os.h"
#include "as_score.h"
#include "acuens_sfx.h"

#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fprintf(stderr, "\n");                                                                                     \
        }                                                                                                              \
    } while (0)

static int quick;

/* ------------------------------------------------------------------ FFT */

static void test_fft(void) {
    int logn;
    as_rng rng;
    double worst = 0, dft_err = 0;
    as_rng_seed(&rng, 7);
    for (logn = 1; logn <= 17; logn++) {
        long n = 1L << logn, i;
        as_fft_plan *p = as_fft_plan_new(logn);
        double *re = (double *)malloc(sizeof(double) * (size_t)n), *im = (double *)malloc(sizeof(double) * (size_t)n);
        double *r0 = (double *)malloc(sizeof(double) * (size_t)n), *i0 = (double *)malloc(sizeof(double) * (size_t)n);
        CHECK(p && re && im && r0 && i0, "fft plan 2^%d", logn);
        if (!p || !re || !im || !r0 || !i0) return;
        for (i = 0; i < n; i++) {
            r0[i] = re[i] = as_rng_uniform(&rng, -1, 1);
            i0[i] = im[i] = as_rng_uniform(&rng, -1, 1);
        }
        as_fft(p, re, im, 0);
        if (logn == 6) { /* against a direct DFT */
            long k, j;
            for (k = 0; k < n; k++) {
                double sr = 0, si = 0;
                for (j = 0; j < n; j++) {
                    double s, c;
                    as_sincos_precise(-AS_TAU * (double)(k * j % n) / (double)n, &s, &c);
                    sr += r0[j] * c - i0[j] * s;
                    si += r0[j] * s + i0[j] * c;
                }
                dft_err = as_maxd(dft_err, as_maxd(as_absd(sr - re[k]), as_absd(si - im[k])));
            }
        }
        as_fft(p, re, im, 1);
        for (i = 0; i < n; i++) worst = as_maxd(worst, as_maxd(as_absd(re[i] - r0[i]), as_absd(im[i] - i0[i])));
        free(re);
        free(im);
        free(r0);
        free(i0);
        as_fft_plan_free(p);
    }
    CHECK(worst < 1e-6, "FFT + IFFT round trip: max error %.3g (want < 1e-6)", worst);
    CHECK(dft_err < 1e-9, "FFT against a direct DFT (64 points): max error %.3g", dft_err);
    printf("fft: 2^1 .. 2^17 round trip max error %.2e, 64-point DFT error %.2e\n", worst, dft_err);
}

/* ------------------------------------------------------------------ convolution and shaping */

static void test_conv(void) {
    as_plans ps;
    long n = 300000, nh = 96000, i;
    float *x, *y;
    double *hl, *hr, worst = 0;
    as_rng rng;
    if (as_plans_make(&ps, 12, 19)) {
        CHECK(0, "plans");
        return;
    }
    x = (float *)calloc((size_t)n * 2, sizeof(float));
    y = (float *)calloc((size_t)n * 2, sizeof(float));
    hl = (double *)malloc(sizeof(double) * (size_t)nh);
    hr = (double *)malloc(sizeof(double) * (size_t)nh);
    as_rng_seed(&rng, 11);
    for (i = 0; i < nh; i++) {
        hl[i] = as_rng_normal(&rng) * as_exp(-(double)i / 20000.0);
        hr[i] = as_rng_normal(&rng) * as_exp(-(double)i / 15000.0);
    }
    x[0] = 1.0f; /* left: delta; right: delta two blocks later */
    x[2 * 150000 + 1] = 1.0f;
    as_convolve(&ps, x, n, 0, n, 1.0, 0.0, hl, hr, nh, 0, 0, 2, y);
    for (i = 0; i < n; i++) {
        double el = (i < nh ? hl[i] : 0) - y[2 * i];
        double er = ((i >= 150000 && i - 150000 < nh) ? hr[i - 150000] : 0) - y[2 * i + 1];
        worst = as_maxd(worst, as_maxd(as_absd(el), as_absd(er)));
    }
    CHECK(worst < 1e-5, "convolution of a unit impulse reproduces the impulse: max error %.3g (want < 1e-5)", worst);
    printf("convolution: unit impulse through a 96000-tap stereo impulse, max error %.2e\n", worst);
    /* zero-phase shaping: the response to an impulse is symmetric about it */
    {
        long c = 100000, k;
        double asym = 0, peak = 0;
        memset(x, 0, sizeof(float) * (size_t)n * 2);
        x[2 * c] = x[2 * c + 1] = 1.0f;
        as_shape(&ps, x, n, 85, 7800, 3);
        for (k = 1; k < 20000; k++) asym = as_maxd(asym, as_absd((double)x[2 * (c + k)] - x[2 * (c - k)]));
        peak = x[2 * c];
        CHECK(asym < 1e-6 && peak > .3, "zero-phase shaping: symmetric impulse response (asymmetry %.3g, centre %.3f)", asym, peak);
        printf("shaping: 85 Hz - 7.8 kHz zero-phase kernel, asymmetry %.2e, centre tap %.4f\n", asym, peak);
    }
    /* a sine in the pass band keeps its level and its phase */
    {
        double err = 0;
        for (i = 0; i < n; i++) x[2 * i] = x[2 * i + 1] = (float)as_sin(AS_TAU * 1000.0 * i / AS_SR);
        as_shape(&ps, x, n, 24, 17800, 3);
        for (i = 50000; i < 250000; i++) err = as_maxd(err, as_absd(x[2 * i] - as_sin(AS_TAU * 1000.0 * i / AS_SR) * as_bw_response(1000, 24, 17800, 3)));
        CHECK(err < 2e-4, "1 kHz through the master band: level and phase kept (error %.3g)", err);
    }
    free(x);
    free(y);
    free(hl);
    free(hr);
    as_plans_free(&ps);
}

/* ------------------------------------------------------------------ PRNG and math */

static void test_rng_math(void) {
    as_rng a, b;
    uint64_t first[4];
    double mean = 0, var = 0, emax = 0;
    int i;
    as_rng_seed(&a, 2085);
    as_rng_seed(&b, 2085);
    for (i = 0; i < 4; i++) first[i] = as_rng_next(&a);
    for (i = 0; i < 4; i++) CHECK(as_rng_next(&b) == first[i], "the PRNG repeats its sequence");
    /* xoshiro256** seeded by SplitMix64: a fixed sequence on every platform */
    as_rng_seed(&a, 1);
    CHECK(as_rng_next(&a) == 0xB3F2AF6D0FC710C5ull, "xoshiro256** first output for seed 1");
    for (i = 0; i < 100000; i++) {
        double z = as_rng_normal(&b);
        mean += z;
        var += z * z;
    }
    mean /= 100000;
    var = var / 100000 - mean * mean;
    CHECK(as_absd(mean) < .02 && as_absd(var - 1) < .02, "Gaussian: mean %.4f, variance %.4f", mean, var);
    for (i = -2000; i <= 2000; i++) {
        double x = i * .01;
        emax = as_maxd(emax, as_absd(as_sin(x) - sin(x)));
        emax = as_maxd(emax, as_absd(as_cos(x) - cos(x)));
    }
    CHECK(emax < 1e-8, "sin / cos against libm: %.3g", emax);
    emax = 0;
    for (i = -700; i <= 50; i++) {
        double x = i * .1, e = exp(x);
        emax = as_maxd(emax, as_absd(as_exp(x) - e) / e);
    }
    CHECK(emax < 1e-14, "exp against libm: relative %.3g", emax);
    emax = 0;
    for (i = 1; i <= 1000; i++) {
        double x = i * .037;
        emax = as_maxd(emax, as_absd(as_log(x) - log(x)));
        emax = as_maxd(emax, as_absd(as_tanh(x - 18) - tanh(x - 18)));
    }
    CHECK(emax < 1e-13, "log / tanh against libm: %.3g", emax);
    printf("prng and math: xoshiro256** sequence fixed, Gaussian mean %.4f var %.4f; polynomial sin/cos/exp/log/tanh within bounds\n", mean,
           var);
}

/* ------------------------------------------------------------------ loudness and peaks */

static float *tone(long n, double f, double amp, int rate, int left_only) {
    float *x = (float *)malloc(sizeof(float) * (size_t)n * 2);
    long i;
    for (i = 0; x && i < n; i++) {
        double v = amp * as_sin(AS_TAU * f * (double)i / rate);
        x[2 * i] = (float)v;
        x[2 * i + 1] = left_only ? 0.0f : (float)v;
    }
    return x;
}

static void test_loudness(void) {
    int rates[3] = {48000, 44100, 96000}, k;
    for (k = 0; k < 3; k++) {
        int rate = rates[k];
        long n = 20L * rate;
        float *x = tone(n, 1000, as_db_to_gain(-3.0), rate, 0);
        double l = as_loudness_i(x, n, rate);
        CHECK(as_absd(l - (-3.01)) < .1, "1 kHz sine at -3 dBFS in both channels, %d Hz: %.3f LUFS (want -3.01 +- 0.1)", rate, l);
        if (k == 0) printf("loudness: 1 kHz -3 dBFS stereo sine at 48 kHz reads %.3f LUFS (theory -3.01)", l);
        free(x);
    }
    {
        /* 0 dBFS in one channel: -3.01 LUFS too (the recommendation's own calibration) */
        long n = 20L * 48000;
        float *x = tone(n, 997, 1.0, 48000, 1);
        double l = as_loudness_i(x, n, 48000);
        CHECK(as_absd(l + 3.01) < .1, "997 Hz full-scale sine, one channel: %.3f LUFS", l);
        printf("; 997 Hz full scale, one channel %.3f LUFS", l);
        free(x);
    }
    {
        /* gates: 10 s of tone at -20 dBFS and 10 s at -40 dBFS: the quieter half is below the
         * relative gate (-10 LU) and does not count */
        long n = 20L * 48000, i;
        float *x = tone(n, 1000, as_db_to_gain(-20.0), 48000, 0);
        double l;
        for (i = n / 2; i < n; i++) {
            x[2 * i] = (float)(x[2 * i] * .01);
            x[2 * i + 1] = (float)(x[2 * i + 1] * .01);
        }
        l = as_loudness_i(x, n, 48000);
        CHECK(as_absd(l - (-20.01 - .02)) < .3, "relative gate: %.3f LUFS (want ~ -20)", l);
        printf("; gated mix %.3f LUFS\n", l);
        free(x);
    }
    {
        /* true peak: a quarter-rate sine sampled 45 degrees off its peaks: samples at 0.707,
         * the waveform at 1.0 between them */
        long n = 48000, i;
        float *x = (float *)malloc(sizeof(float) * (size_t)n * 2);
        double tp, sp;
        for (i = 0; i < n; i++) x[2 * i] = x[2 * i + 1] = (float)(.5 * as_sin(AS_PI / 2 * i + AS_PI / 4));
        tp = as_gain_to_db(as_true_peak(x, n));
        sp = as_gain_to_db(as_sample_peak(x, n));
        CHECK(as_absd(tp - (-6.02)) < .25 && sp < -8.5, "true peak between samples: %.2f dBTP (want -6.02), sample peak %.2f dBFS", tp, sp);
        printf("true peak: 0.5 sine at fs/4, 45 degrees off: sample peak %.2f dBFS, true peak %.2f dBTP (theory -6.02)\n", sp, tp);
        free(x);
    }
}

/* ------------------------------------------------------------------ the master chain */

static void test_limiter(void) {
    as_plans ps;
    as_master_plan mp;
    as_master_out out;
    long n = 10L * AS_SR, i;
    float *x = (float *)malloc(sizeof(float) * (size_t)n * 2);
    as_rng rng;
    int err;
    as_rng_seed(&rng, 5);
    for (i = 0; i < n; i++) {
        double s = 4.0 * as_rng_normal(&rng) * (i % 9600 < 400 ? 3 : .5);
        x[2 * i] = (float)s;
        x[2 * i + 1] = (float)(-s * .8);
    }
    memset(&mp, 0, sizeof mp);
    mp.side[0].t = 0, mp.side[0].v = .2, mp.nside = 1;
    mp.trim[0].t = 0, mp.trim[0].v = 1, mp.ntrim = 1;
    mp.target_lufs = -1; /* asks for more than the ceiling allows */
    mp.max_tp = -1.36;
    as_plans_make(&ps, 12, 16);
    err = as_master_run(&ps, &mp, x, n, &out, NULL);
    CHECK(!err, "master run");
    if (!err) {
        CHECK(out.sample_peak < .99, "limiter: sample peak %.4f under 0.99", out.sample_peak);
        CHECK(as_absd(out.true_peak + 1.36) < .01, "limiter: true peak %.2f dBTP at the ceiling", out.true_peak);
        CHECK(out.lufs < -1, "the true-peak ceiling wins over the loudness target (%.2f LUFS)", out.lufs);
        printf("limiter: a mix at +12 dB of headroom ends at sample peak %.4f, %.2f dBTP, %.2f LUFS (target -1 refused)\n",
               out.sample_peak, out.true_peak, out.lufs);
        as_master_out_free(&out);
    }
    as_plans_free(&ps);
    free(x);
}

static void test_rooms(void) {
    static const as_space rooms[4] = {{1.67, 275, 6350, .018, 620}, {3.44, 402, 4230, .037, 812}, {.78, 220, 6900, .011, 727},
                                      {.65, 900, 9500, .012, 911}};
    /* the energy of the four early reflections, left and right */
    const double rl = .17 * .17 + .05 * .05 + .1 * .1 + .08 * .08, rr = .04 * .04 + .18 * .18 + .045 * .045 + .13 * .13;
    int k;
    for (k = 0; k < 4; k++) {
        double *hl, *hr, el = 0, er = 0;
        long nh, i;
        CHECK(!as_space_impulse(&rooms[k], &hl, &hr, &nh), "impulse %d", k);
        for (i = 0; i < nh; i++) {
            el += hl[i] * hl[i];
            er += hr[i] * hr[i];
        }
        /* unit noise energy plus the four reflections (at most 0.17^2 + .1^2 + .08^2 + .05^2) */
        CHECK(as_absd(el - 1 - rl) < .02 && as_absd(er - 1 - rr) < .02, "room %d: L2 energy %.4f / %.4f (unit noise + reflections %.4f / %.4f)",
              k, el, er, 1 + rl, 1 + rr);
        free(hl);
        free(hr);
    }
    printf("rooms: 1.67 s, 3.44 s, 0.78 s and 0.65 s impulses at unit L2 energy per channel (+ the early reflections)\n");
}

/* ------------------------------------------------------------------ scores */

static const char *VALID =
    "asynth 1\n"
    "title \"Test score\"\nbpm 120\nkey A minor\nvoice pulse\nstyle tight\nseed 7\nacts 4 8\n"
    "bar 0 root=33 arp=57,64,60,59,64,60,57,59 chord=45,52,59,60,64 top=76 chimes=81,84\n"
    "bar 1 root=F1 arp=A3,F4,D4,C4,F4,D4,A3,C4 chord=45,53,57,60,64 top=81 chimes=79,81\n"
    "bar 2 root=38 arp=57,64,62,60,64,62,57,60 chord=50,53,57,60,64 top=79 chimes=76,79\n"
    "bar 3 root=28 arp=56,64,59,57,64,59,56,59 chord=47,52,57,59,64 top=76 chimes=79,83\n"
    "bar 4 root=33 arp=57,64,60,59,64,60,57,59 chord=45,52,59,60,64 top=76 chimes=81,84\n"
    "bar 5 root=29 arp=57,65,62,60,65,62,57,60 chord=45,53,57,60,64 top=81 chimes=79,81\n"
    "bar 6 root=31 arp=55,64,62,59,64,62,55,59 chord=47,55,59,62,64 top=79 chimes=76,79\n"
    "bar 7 root=28 arp=56,64,62,59,62,59,56,59 chord=47,52,56,59,62 top=76 chimes=74,83\n"
    "bar 8 root=29 arp=57,65,62,60,65,62,57,60 chord=45,53,57,60,64 top=81 chimes=76,84\n"
    "bar 9 root=33 arp=57,64,60,59,64,60,59,62 chord=45,52,60,64,67 top=81 chimes=79,88\n"
    "reply 29 root=28 chord=47,52,56,59,62 top=80\n"
    "accent 4.75 79 0.03\nsting root=33 chord=69,76,81,84\n"
    "mix drums=0.97 cut=3650\n"
    "cue 2.0 crown n=14 span=0.52\ncue 2.52 chime role=logo amp=0.27\ncue 12.5 keys n=8 step=0.25 amp=0.26\n";

static void test_parser(int fuzz) {
    char err[256], *buf;
    as_score *s = as_score_parse(VALID, strlen(VALID), err, sizeof err);
    as_rng rng;
    int i, accepted = 0, rejected = 0;
    size_t vlen = strlen(VALID);
    CHECK(s != NULL, "the valid score parses: %s", err);
    if (s) {
        as_score_info info;
        as_score_get_info(s, &info);
        CHECK(info.bars == 10 && info.act2 == 4 && info.act3 == 8 && info.cues == 3 && !strcmp(info.voice, "pulse"),
              "fields: bars %d acts %d/%d cues %d", info.bars, info.act2, info.act3, info.cues);
        CHECK(s->bars[1].root == 29 && s->bars[1].arp[0] == 57 && s->bars[1].arp[1] == 65, "note names: F1 = 29, A3 = 57, F4 = 65");
        CHECK(s->mix.drums == .97 && s->mix.cut == 3650 && s->mix.width == 1, "mix overrides on the voice's defaults");
        CHECK(as_absd(info.length - 23.2) < 1e-9, "default length: 10 bars + 1.6 bars at 120 BPM = %.3f s", info.length);
        as_score_free(s);
    }
    /* hostile input: each must be refused with a message, never crash */
    {
        static const char *bad[] = {
            "", "bpm 120\n", "asynth 2\n", "asynth 1\nbar 0 root=200 arp=1,2,3,4,5,6,7,8 chord=1,2 top=60 chimes=70\n",
            "asynth 1\nbpm 9999\n", "asynth 1\nbpm nan\n", "asynth 1\nbpm inf\n", "asynth 1\nbpm 1e400\n",
            "asynth 1\nlength 301\n", "asynth 1\nlength -1\n", "asynth 1\nbar 64 root=33\n", "asynth 1\nbar -1 root=33\n",
            "asynth 1\nbar 0 root=33 arp=57,64 chord=45,52 top=76 chimes=81\n", "asynth 1\ntitle \"unclosed\n",
            "asynth 1\nkey H minor\n", "asynth 1\nvoice kazoo\n", "asynth 1\nmix volume=11\n", "asynth 1\ncue 2 explode\n",
            "asynth 1\ncue -1 click\n", "asynth 1\nseed 1.5\n", "asynth 1\nbar 0 root=33 arp=57,64,60,59,64,60,57,59,60 chord=45 top=76 chimes=81\n",
            "asynth 1\nreply 0 root=33\n", "asynth 1\nunknown 1\n", "asynth 1\nbpm 120 120\n", "asynth 1\nbar 0 root=C99\n",
            "asynth 1\nbar 0 root=33 arp=,,,,,,, chord=45 top=76 chimes=81\n", "asynth 1\ncue 1e30 tick\n",
            "asynth 1\nacts 8 4\n", "asynth 1\nmix cut=100\n", "asynth 1\ntarget_lufs 0\n", "asynth 1\nbpm 12000000000000000000000\n",
            /* notes far outside int: refused before any conversion (UBSan's float-cast-overflow) */
            "asynth 1\nbar 0 root=7e9 arp=57,64,60,59,64,60,57,59 chord=45 top=76 chimes=81\n",
            "asynth 1\nbar 0 root=33 arp=57,64,60,59,64,60,57,59 chord=45 top=-3e9 chimes=81\n",
        };
        unsigned k;
        for (k = 0; k < sizeof bad / sizeof bad[0]; k++) {
            as_score *b = as_score_parse(bad[k], strlen(bad[k]), err, sizeof err);
            CHECK(!b && err[0], "hostile input %u refused with a message (%s)", k, err);
            as_score_free(b);
        }
        /* a long line, a NUL in the text, a control character */
        buf = (char *)malloc(5000);
        memset(buf, 'a', 5000);
        memcpy(buf, "asynth 1\ntitle ", 15);
        s = as_score_parse(buf, 5000, err, sizeof err);
        CHECK(!s && strstr(err, "1024"), "a line over 1024 bytes refused: %s", err);
        as_score_free(s);
        s = as_score_parse("asynth 1\nbpm 1\0002\n", 16, err, sizeof err);
        CHECK(!s, "a NUL byte refused");
        as_score_free(s);
        /* a score that asks for more than 300 s */
        s = as_score_parse("asynth 1\nbpm 40\n", 16, err, sizeof err);
        as_score_free(s);
        free(buf);
    }
    /* 64 bars at 40 BPM is 384 s: refused */
    {
        char *big = (char *)malloc(64 * 200 + 64);
        size_t len = 0;
        int b;
        len += (size_t)sprintf(big + len, "asynth 1\nbpm 40\n");
        for (b = 0; b < 64; b++)
            len += (size_t)sprintf(big + len, "bar %d root=33 arp=57,64,60,59,64,60,57,59 chord=45,52,59,60,64 top=76 chimes=81,84\n", b);
        s = as_score_parse(big, len, err, sizeof err);
        CHECK(!s && strstr(err, "300"), "a 384 s score refused (%s)", err);
        as_score_free(s);
        free(big);
    }
    /* mutations of the valid score */
    as_rng_seed(&rng, 99);
    buf = (char *)malloc(vlen + 64);
    for (i = 0; i < fuzz; i++) {
        size_t len = vlen, k;
        int muts = 1 + (int)(as_rng_next(&rng) % 4), m;
        memcpy(buf, VALID, vlen);
        for (m = 0; m < muts; m++) {
            uint64_t r = as_rng_next(&rng);
            size_t at = (size_t)(r >> 8) % len;
            switch (r & 7) {
            case 0: buf[at] = (char)(r >> 40); break;                        /* any byte */
            case 1: buf[at] = "0123456789-.,=e "[(r >> 40) % 16]; break;     /* a digit or a separator */
            case 2: len = at; break;                                          /* truncate */
            case 3: memmove(buf + at, buf + at + 1, len - at - 1); len--; break; /* delete */
            case 4:
                if (len < vlen + 60) {
                    memmove(buf + at + 1, buf + at, len - at);
                    buf[at] = "9e+#\"\n,="[(r >> 40) % 8];
                    len++;
                }
                break;
            case 5: buf[at] = '9'; break;
            default:
                for (k = at; k < len && k < at + 6; k++) buf[k] = '7';
                break;
            }
            if (!len) break;
        }
        s = as_score_parse(buf, len, err, sizeof err);
        if (s) {
            as_score_info info;
            accepted++;
            as_score_get_info(s, &info);
            CHECK(info.length <= AS_MAX_SECONDS && info.bars >= 4 && info.bars <= AS_MAX_BARS, "an accepted mutation stays in bounds");
            CHECK(s->act2 >= 1 && s->act3 > s->act2 && s->act3 < s->nbars, "acts in bounds");
            as_score_free(s);
        } else {
            rejected++;
            CHECK(err[0] != 0, "a rejection carries a message");
        }
    }
    free(buf);
    printf("parser: 33 hostile inputs, a 5000-byte line, NUL bytes and a 384 s score refused; %d mutations: %d accepted (in bounds), "
           "%d refused with a message\n",
           fuzz, accepted, rejected);
}

/* the presets as text and back: the same text, and the same render */
static void test_roundtrip(void) {
    int i;
    for (i = 0; i < as_preset_count(); i++) {
        as_score *p = as_score_preset(i), *q;
        char err[256], *t1, *t2;
        size_t n1 = as_score_write(p, NULL, 0), n2;
        t1 = (char *)malloc(n1 + 1);
        as_score_write(p, t1, n1 + 1);
        q = as_score_parse(t1, n1, err, sizeof err);
        CHECK(q != NULL, "preset %d's text parses: %s", i, err);
        if (q) {
            n2 = as_score_write(q, NULL, 0);
            t2 = (char *)malloc(n2 + 1);
            as_score_write(q, t2, n2 + 1);
            CHECK(n1 == n2 && !memcmp(t1, t2, n1), "preset %d: write / parse / write is the same text", i);
            CHECK(!memcmp(&p->mix, &q->mix, sizeof p->mix) && !memcmp(p->bars, q->bars, sizeof p->bars) && p->seed == q->seed &&
                      p->voice == q->voice && p->style == q->style,
                  "preset %d: the parsed score equals the preset", i);
            free(t2);
            as_score_free(q);
        }
        free(t1);
        as_score_free(p);
    }
    printf("round trip: the 9 presets written as .asynth and parsed back to the same scores and text\n");
}

/* ------------------------------------------------------------------ renders */

static void reverse_exec(void *user, as_task_fn fn, void **args, int n) {
    int i;
    (void)user;
    for (i = n - 1; i >= 0; i--) fn(args[i]); /* another order: the result must not change */
}

static void test_renders(void) {
    as_executor rev = {NULL, reverse_exec};
    int i, i_max = quick ? 2 : as_preset_count();
    for (i = 0; i < i_max; i++) {
        as_score *s = as_score_preset(i);
        as_render_opts o;
        as_result r;
        long k, bad = 0;
        int err;
        as_render_opts_init(&o);
        o.ui = AS_UI_OTP;
        o.want_ui_mix = 1;
        o.verify_sync = 1;
        o.keep_stems = i == 0;
        err = as_render(s, &o, &r);
        CHECK(!err, "render %d", i);
        if (err) {
            as_score_free(s);
            continue;
        }
        for (k = 0; k < 2 * r.frames; k++) bad += !(r.bgm.pcm[k] == r.bgm.pcm[k]) || as_absd(r.bgm.pcm[k]) > 1.0 || !(r.ui.pcm[k] == r.ui.pcm[k]);
        CHECK(bad == 0, "preset %d: %ld NaN, Inf or out-of-range samples", i, bad);
        CHECK(as_absd(r.bgm.lufs + 12.8) <= .25 && as_absd(r.ui.lufs + 12.8) <= .25, "preset %d: %.2f / %.2f LUFS", i, r.bgm.lufs, r.ui.lufs);
        CHECK(r.bgm.true_peak <= -1.0 && r.ui.true_peak <= -1.0, "preset %d: %.2f / %.2f dBTP", i, r.bgm.true_peak, r.ui.true_peak);
        CHECK(r.bgm.sample_peak < .99 && r.ui.sample_peak < .99, "preset %d: sample peaks %.4f / %.4f", i, r.bgm.sample_peak, r.ui.sample_peak);
        CHECK(r.sync.events_on_grid && r.sync.beats == 81 && r.sync.beat_max_lag <= 2 && r.sync.keys == 8 && r.sync.key_max_lag <= 2,
              "preset %d: sync %d beats lag %d, %d keys lag %d", i, r.sync.beats, r.sync.beat_max_lag, r.sync.keys, r.sync.key_max_lag);
        printf("render %s: BGM %.2f LUFS %.2f dBTP peak %.4f | UI %.2f LUFS %.2f dBTP | 81 beats lag %d, 8 keys lag %d\n", as_preset_get(i)->code,
               r.bgm.lufs, r.bgm.true_peak, r.bgm.sample_peak, r.ui.lufs, r.ui.true_peak, r.sync.beat_max_lag, r.sync.key_max_lag);
        if (i == 0) {
            /* the same bits again, with the tasks run in another order */
            as_result r2;
            as_master_out m2;
            const float *stems[AS_STEM_COUNT];
            double gains[AS_STEM_COUNT] = {1, 1, 1, 1, 1, 1};
            o.exec = &rev;
            o.keep_stems = 0;
            err = as_render(s, &o, &r2);
            CHECK(!err && !memcmp(r.bgm.pcm, r2.bgm.pcm, sizeof(float) * (size_t)r.frames * 2) &&
                      !memcmp(r.ui.pcm, r2.ui.pcm, sizeof(float) * (size_t)r.frames * 2),
                  "the same bits whatever the order of the tasks");
            if (!err) as_result_free(&r2);
            /* the stems sum back to the master */
            for (k = 0; k < AS_STEM_COUNT; k++) stems[k] = r.stems[k];
            err = as_remaster(s, stems, gains, r.frames, NULL, &m2);
            CHECK(!err && !memcmp(m2.pcm, r.ui.pcm, sizeof(float) * (size_t)r.frames * 2), "remastering the stems gives the UI master bit for bit");
            if (!err) as_master_out_free(&m2);
            gains[AS_STEM_UI] = 0;
            err = as_remaster(s, stems, gains, r.frames, NULL, &m2);
            CHECK(!err && !memcmp(m2.pcm, r.bgm.pcm, sizeof(float) * (size_t)r.frames * 2), "the stems without UI give the BGM master bit for bit");
            if (!err) as_master_out_free(&m2);
        }
        as_result_free(&r);
        as_score_free(s);
    }
}

/* the parsed text of a preset renders like the preset */
static void test_text_render(void) {
    as_score *p = as_score_preset(0), *q;
    char err[256], *t;
    size_t n = as_score_write(p, NULL, 0);
    as_result a, b;
    as_render_opts o;
    t = (char *)malloc(n + 1);
    as_score_write(p, t, n + 1);
    q = as_score_parse(t, n, err, sizeof err);
    as_render_opts_init(&o);
    if (q && !as_render(p, &o, &a)) {
        if (!as_render(q, &o, &b)) {
            CHECK(!memcmp(a.bgm.pcm, b.bgm.pcm, sizeof(float) * (size_t)a.frames * 2), "A1 as .asynth text renders to the same bits");
            as_result_free(&b);
        }
        as_result_free(&a);
    }
    printf("text render: A1 written as .asynth and parsed back renders to the same samples\n");
    free(t);
    as_score_free(p);
    as_score_free(q);
}

/* a custom short score: another tempo, other acts, custom cues */
static void test_custom(void) {
    static const char *text =
        "asynth 1\ntitle \"Short\"\nbpm 96\nkey D dorian\nvoice fm_glass\nstyle punchy\n"
        "bar 0 root=D2 arp=62,69,65,64,69,65,62,64 chord=50,57,64,65,69 top=81 chimes=86,89\n"
        "bar 1 root=34 arp=62,70,67,65,70,67,62,65 chord=50,58,62,65,69 top=86 chimes=84,86\n"
        "bar 2 root=31 arp=62,67,65,62,67,65,62,65 chord=55,59,62,65,69 top=83 chimes=81,83\n"
        "bar 3 root=33 arp=61,69,64,62,69,64,61,64 chord=52,57,61,64,69 top=81 chimes=84,88\n"
        "bar 4 root=D2 arp=62,69,65,64,69,65,62,64 chord=50,57,64,65,69 top=81 chimes=86,89\n"
        "bar 5 root=33 arp=61,69,64,62,69,64,61,64 chord=52,57,61,64,69 top=81 chimes=84,88\n"
        "cue 1.0 click f=1850 amp=0.3\ncue 1.5 chime f1=880 f2=1318.51 amp=0.25\ncue 3.0 keys n=4 step=0.3125 amp=0.2\n";
    char err[256];
    as_score *s = as_score_parse(text, strlen(text), err, sizeof err);
    as_render_opts o;
    as_result r;
    CHECK(s != NULL, "custom score: %s", err);
    if (!s) return;
    as_render_opts_init(&o);
    o.want_ui_mix = 1;
    o.verify_sync = 1;
    CHECK(!as_render(s, &o, &r), "custom render");
    {
        as_score_info info;
        as_score_get_info(s, &info);
        CHECK(r.frames == info.frames && info.act2 == 2 && info.act3 == 4, "6 bars at 96 BPM: acts %d/%d, %ld frames", info.act2, info.act3,
              r.frames);
        CHECK(r.ui.pcm && as_absd(r.ui.lufs + 12.8) < .3 && r.sync.beat_max_lag <= 2 && r.sync.keys == 4 && r.sync.key_max_lag <= 2,
              "custom: %.2f LUFS, beats lag %d, %d keys lag %d", r.ui.lufs, r.sync.beat_max_lag, r.sync.keys, r.sync.key_max_lag);
        printf("custom score: 6 bars at 96 BPM in D dorian, fm_glass, 3 custom cues: %.2f s, %.2f LUFS, beats lag %d, keys lag %d\n",
               info.length, r.ui.lufs, r.sync.beat_max_lag, r.sync.key_max_lag);
    }
    as_result_free(&r);
    as_score_free(s);
}

/* ------------------------------------------------------------------ SFX */

static void test_sfx(void) {
    const long n = 48000;
    float *buf = (float *)calloc((size_t)(n + 64) * 2, sizeof(float)), *lr = buf + 64;
    double f1, f2;
    long i;
    int canary_ok = 1, nz = 0;
    for (i = 0; i < 64; i++) buf[i] = 7.0f; /* the 32 frames before the buffer */
    as_sfx_click(lr, n - 32, 48000, -.01, 2000, .3);  /* starts before 0 */
    as_sfx_bell_chime(lr, n - 32, 48000, .9, 698.46, 1046.5, .27); /* runs past the end */
    as_sfx_crown(lr, n - 32, 48000, .1, 14, .52, 1);
    as_sfx_keys(lr, n - 32, 48000, .2, 8, .05, .26);
    as_sfx_latch(lr, n - 32, 48000, .7, 1);
    as_sfx_haptic_tick(lr, n - 32, 48000, 2.0, 2400, .24); /* entirely after the end */
    for (i = 0; i < 64; i++) canary_ok &= buf[i] == 7.0f;
    for (i = 2 * (n - 32); i < 2 * n; i++) canary_ok &= lr[i] == 0.0f;
    for (i = 0; i < 2 * (n - 32); i++) nz += lr[i] != 0;
    CHECK(canary_ok, "the SFX never write outside [0, frames)");
    CHECK(nz > 10000, "the SFX wrote their sounds (%d samples)", nz);
    as_sfx_key_pair(0, AS_SFX_COPY, &f1, &f2);
    CHECK(as_absd(f1 - 783.99) < .01 && as_absd(f2 - 1174.66) < .01, "C minor copy chime G5-D6: %.2f %.2f", f1, f2);
    as_sfx_key_pair(9, AS_SFX_SAVE, &f1, &f2);
    CHECK(as_absd(f1 - 987.77) < .01 && as_absd(f2 - 1318.51) < .01, "A minor save chime B5-E6: %.2f %.2f", f1, f2);
    as_sfx_key_pair(9, AS_SFX_LOGO, &f1, &f2);
    CHECK(as_absd(f1 - 698.46) < .01 && as_absd(f2 - 1046.50) < .01, "logo chime F5-C6: %.2f %.2f", f1, f2);
    as_sfx_key_pair(2, AS_SFX_QR, &f1, &f2);
    CHECK(as_absd(f2 / f1 - 2) < 1e-9, "D minor scan chime: an octave (%.2f %.2f)", f1, f2);
    {
        const as_sfx_cue *c;
        int k, kinds[4] = {AS_SFX_PACK_OTP, AS_SFX_PACK_BEAM, AS_SFX_PACK_ENTROPY, AS_SFX_PACK_UI};
        for (k = 0; k < 4; k++) CHECK(as_sfx_pack(kinds[k], &c) >= 9, "cue pack %d", kinds[k]);
        CHECK(as_sfx_pack(99, &c) == 0, "unknown pack");
    }
    free(buf);
    printf("sfx: in-place mixing inside the buffer's bounds (canaries intact), key-mapped chime pairs, four cue packs\n");
}

/* ------------------------------------------------------------------ files, silence, SFX edges */

/* UTF-8 (Chinese) directory and file names through the engine's own file calls, and the
 * platform layer's whole-file reads: a buffer of the file's size, the limit, empty files */
static void test_utf8_paths(void) {
    const char *dir = "build/utf8-测试目录", *wav = "build/utf8-测试目录/中文输出.wav", *txt = "build/utf8-测试目录/自定义谱面.asynth";
    const char *empty = "build/utf8-测试目录/空文件.txt", *big = "build/utf8-测试目录/超大谱面.asynth";
    long n = 4800, i, nf = 0;
    float *x = (float *)malloc(sizeof(float) * (size_t)n * 2), *y = NULL;
    char e[256], *data = NULL, *pad;
    size_t len = 0, len2 = 0, want = as_encoded_size(n, AS_FMT_WAV32F);
    int rate = 0, err;
    as_score *s;
    CHECK(x && !as_os_mkdir(dir), "mkdir %s", dir);
    if (!x) return;
    for (i = 0; i < n; i++) {
        x[2 * i] = (float)(.5 * sin(2 * 3.141592653589793 * 440 * i / 48000.0));
        x[2 * i + 1] = -x[2 * i];
    }
    CHECK(!as_write_audio(wav, x, n, 48000, AS_FMT_WAV32F), "as_write_audio to %s", wav);
    err = as_read_wav(wav, &y, &nf, &rate);
    CHECK(!err && nf == n && rate == 48000 && y && !memcmp(x, y, sizeof(float) * 2 * (size_t)n), "as_read_wav of %s: the same samples", wav);
    free(y);
    CHECK(!as_os_write_file(txt, VALID, strlen(VALID)), "write %s", txt);
    s = as_score_load(txt, e, sizeof e);
    CHECK(s != NULL, "as_score_load(%s): %s", txt, e);
    if (s) {
        as_score_info info;
        as_score_get_info(s, &info);
        CHECK(info.bars == 10 && info.cues == 3, "the score read through a UTF-8 path");
        as_score_free(s);
    }
    err = as_os_read_file(wav, (size_t)1 << 20, &data, &len);
    CHECK(!err && len == want && data && data[len] == 0, "a whole file read: %lu bytes and a NUL", (unsigned long)len);
    free(data);
    data = (char *)1;
    CHECK(as_os_read_file(wav, want - 1, &data, &len2) == AS_ERR_ARG && data == NULL, "a file one byte over the limit refused, nothing returned");
    CHECK(!as_os_write_file(empty, "", 0) && !as_os_read_file(empty, 16, &data, &len2) && len2 == 0 && data && !data[0], "an empty file");
    free(data);
    CHECK(as_os_read_file("build/utf8-测试目录/没有这个文件.wav", 16, &data, &len2) == AS_ERR_IO && !data, "a missing file: AS_ERR_IO");
    pad = (char *)malloc(((size_t)1 << 20) + 10);
    if (pad) {
        memset(pad, '#', ((size_t)1 << 20) + 10);
        CHECK(!as_os_write_file(big, pad, ((size_t)1 << 20) + 10), "write %s", big);
        s = as_score_load(big, e, sizeof e);
        CHECK(!s && strstr(e, "1 MiB"), "a score of 1 MiB + 10 bytes refused: %s", e);
        as_score_free(s);
        free(pad);
    }
    free(x);
    printf("utf-8 paths: %s written and read back, %s loaded; whole files read into buffers of their size, one byte over the "
           "limit refused with nothing allocated, empty and missing files, a 1 MiB + 10 B score refused\n", wav, txt);
}

/* a silent or faint mix: no loudness to match (no 400 ms block over -70 LKFS), no gain */
static void test_silence(void) {
    as_score *s = as_score_preset(0);
    as_render_opts o;
    as_result r;
    as_master_out m;
    double zero[AS_STEM_COUNT] = {0}, faint[AS_STEM_COUNT] = {0}, tp_faint = 0;
    int err;
    as_render_opts_init(&o);
    o.keep_stems = 1;
    if (!s || as_render(s, &o, &r)) {
        CHECK(0, "render A1 with stems");
        as_score_free(s);
        return;
    }
    as_render_opts_init(&o);
    err = as_remaster(s, (const float *const *)r.stems, zero, r.frames, &o, &m);
    CHECK(!err && m.gain_db == 0.0 && m.sample_peak == 0.0, "an all-zero mix: final gain %+.2f dB (want 0), sample peak %g", m.gain_db, m.sample_peak);
    if (!err) as_master_out_free(&m);
    faint[AS_STEM_BASS] = 1e-5;
    err = as_remaster(s, (const float *const *)r.stems, faint, r.frames, &o, &m);
    CHECK(!err && m.gain_db == 0.0 && m.true_peak < -80, "the bass alone at -100 dB: final gain %+.2f dB (want 0), %.1f dBTP", m.gain_db, m.true_peak);
    if (!err) {
        tp_faint = m.true_peak;
        as_master_out_free(&m);
    }
    as_result_free(&r);
    as_score_free(s);
    printf("silence: an all-zero mix keeps a final gain of +0.00 dB, the bass alone at -100 dB stays there (%.1f dBTP, no +57 dB "
           "lift)\n", tp_faint);
}

/* the SFX core as other programs embed it: nonsense in, nothing out of place */
static void test_sfx_edges(void) {
    enum { N = 4800 };
    float *buf = (float *)calloc(2 * N + 64, sizeof(float));
    as_sfx_cue bad[4];
    const as_sfx_cue *c = NULL;
    double f1 = 0, f2 = 0;
    long i, nonzero = 0, nan = 0, k;
    if (!buf) return;
    for (k = 0; k < 64; k++) buf[2 * N + k] = 12345.0f; /* canaries */
    as_sfx_click(NULL, N, 48000, 0, 1000, .3);
    as_sfx_click(buf, 0, 48000, 0, 1000, .3);
    as_sfx_click(buf, -5, 48000, 0, 1000, .3);
    as_sfx_haptic_tick(buf, N, 0, 0, 1000, .3);
    as_sfx_haptic_tick(buf, N, -48000, 0, 1000, .3);
    as_sfx_bell_chime(buf, N, 48000, NAN, 700, 1050, .3);
    as_sfx_bell_chime(buf, N, 48000, HUGE_VAL, 700, 1050, .3);
    as_sfx_click(buf, N, 48000, -1e300, 1000, .3);
    as_sfx_click(buf, N, 48000, 1e300, 1000, .3);
    as_sfx_keys(buf, N, 48000, 0, -5, .01, .3);
    as_sfx_mix_cues(buf, N, 48000, NULL, 5, 0, 1, 1, AS_SFX_AIR);
    bad[0].at = 0, bad[0].type = AS_CUE_CROWN, bad[0].a = NAN, bad[0].b = .5, bad[0].c = 1;
    bad[1].at = 0, bad[1].type = AS_CUE_KEYS, bad[1].a = 1e300, bad[1].b = .01, bad[1].c = .3;
    bad[2].at = 0, bad[2].type = AS_CUE_CHIME, bad[2].a = -1e300, bad[2].b = 0, bad[2].c = .3;
    bad[3].at = NAN, bad[3].type = AS_CUE_CLICK, bad[3].a = 1000, bad[3].b = .3, bad[3].c = 0;
    as_sfx_mix_cues(buf, N, 48000, bad, 2, 0, 1, 1, AS_SFX_AIR); /* counts from NaN and 1e300: none */
    as_sfx_mix_cues(buf, N, 48000, bad + 3, 1, 0, 1, 1, 0);       /* a NaN time: none */
    for (i = 0; i < 2 * N; i++) nonzero += buf[i] != 0;
    CHECK(nonzero == 0, "nonsense calls wrote nothing (%ld samples changed)", nonzero);
    as_sfx_mix_cues(buf, N, 48000, bad + 2, 1, 0, 1, 1, 0); /* a role from -1e300: role 0, a real chime */
    as_sfx_crown(buf, N, 48000, 0, 2000000000, .05, 1);    /* clamped: 1024 ticks */
    for (i = 0; i < 2 * N; i++) {
        nonzero += buf[i] != 0;
        nan += buf[i] != buf[i];
    }
    for (k = 0; k < 64; k++) CHECK(buf[2 * N + k] == 12345.0f, "canary %ld intact", k);
    CHECK(nonzero > 0 && nan == 0, "a chime and a clamped crown inside the buffer, no NaN (%ld samples, %ld NaN)", nonzero, nan);
    CHECK(as_sfx_pack(AS_SFX_PACK_OTP, NULL) >= 9 && as_sfx_pack(AS_SFX_PACK_OTP, &c) >= 9 && c, "as_sfx_pack with a NULL output");
    as_sfx_key_pair(0, 0, NULL, NULL);
    as_sfx_key_pair(0, 99, &f1, &f2);
    CHECK(f1 > 600 && f2 > f1, "an unknown role falls back to the logo pair (%.1f, %.1f Hz)", f1, f2);
    free(buf);
    printf("sfx edges: NULL buffer, no frames, no or negative rate, NaN and far times, a negative and a 2-billion count (1024 "
           "played), NaN and 1e300 cue fields, NULL cue lists and outputs: nothing written out of place, canaries intact, no NaN\n");
}

/* ------------------------------------------------------------------ WAV */

static void test_wav(int fuzz) {
    long n = 4800, i, nf;
    float *x = (float *)malloc(sizeof(float) * (size_t)n * 2), *y;
    size_t nb24 = as_encoded_size(n, AS_FMT_WAV24), nb32 = as_encoded_size(n, AS_FMT_WAV32F);
    uint8_t *b24 = (uint8_t *)malloc(nb24), *b32 = (uint8_t *)malloc(nb32);
    int rate, k, refused = 0;
    double worst = 0;
    as_rng rng;
    as_rng_seed(&rng, 3);
    for (i = 0; i < 2 * n; i++) x[i] = (float)as_rng_uniform(&rng, -1.2, 1.2);
    CHECK(as_encode(x, n, 48000, AS_FMT_WAV24, b24) == nb24 && as_encode(x, n, 48000, AS_FMT_WAV32F, b32) == nb32, "encode");
    CHECK(!as_decode_wav(b24, nb24, &y, &nf, &rate) && nf == n && rate == 48000, "decode 24-bit");
    for (i = 0; i < 2 * n; i++) worst = as_maxd(worst, as_absd(as_clampd(x[i], -1, 8388607.0 / 8388608.0) - y[i]));
    CHECK(worst <= .5 / 8388608.0 + 1e-12, "24-bit: error %.3g (half a step at most, clipped at full scale)", worst);
    free(y);
    CHECK(!as_decode_wav(b32, nb32, &y, &nf, &rate) && nf == n && !memcmp(x, y, sizeof(float) * (size_t)n * 2), "32-bit float: exact");
    free(y);
    {
        char hex[65];
        as_sha256_hex("abc", 3, hex);
        CHECK(!strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 of abc");
        as_sha256_hex("", 0, hex);
        CHECK(!strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "SHA-256 of nothing");
    }
    for (k = 0; k < fuzz; k++) {
        size_t len = 44 + as_rng_next(&rng) % 200;
        uint8_t *m = (uint8_t *)malloc(len);
        size_t j;
        memcpy(m, b24, len < nb24 ? len : nb24);
        for (j = 0; j < 1 + as_rng_next(&rng) % 6; j++) m[as_rng_next(&rng) % (len < 60 ? len : 60)] = (uint8_t)as_rng_next(&rng);
        if (as_decode_wav(m, len, &y, &nf, &rate)) refused++;
        else free(y);
        free(m);
    }
    free(x);
    free(b24);
    free(b32);
    /* a data chunk of 2^28 + 1 frames (8-bit mono: 256 MiB of zero pages, never touched): too long,
     * refused before any allocation, so that every sample index fits a 32-bit long */
    {
        size_t big = ((size_t)1 << 28) + 1, len = 44 + big;
        uint8_t *m = (uint8_t *)calloc(len, 1);
        static const uint8_t head[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
                                         0x80, 0xBB, 0, 0, 0x80, 0xBB, 0, 0, 1, 0, 8, 0, 'd', 'a', 't', 'a', 1, 0, 0, 0x10};
        if (m) {
            memcpy(m, head, sizeof head);
            m[4] = (uint8_t)((len - 8) & 0xFF); /* the RIFF size: 2^28 + 37 */
            m[5] = (uint8_t)(((len - 8) >> 8) & 0xFF);
            m[6] = (uint8_t)(((len - 8) >> 16) & 0xFF);
            m[7] = (uint8_t)(((len - 8) >> 24) & 0xFF);
            y = (float *)m; /* must come back NULL */
            CHECK(as_decode_wav(m, len, &y, &nf, &rate) == AS_ERR_ARG && !y, "a WAV of 2^28 + 1 frames refused as too long, nothing allocated");
            free(m);
        }
    }
    printf("wav: 24-bit within half a step, float exact, SHA-256 vectors; %d malformed headers: %d refused, the rest read in bounds; "
           "2^28 + 1 frames refused\n", fuzz, refused);
}

int main(int argc, char **argv) {
    int i, fuzz = 2000;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fuzz") && i + 1 < argc) fuzz = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quick")) quick = 1;
    }
    test_fft();
    test_conv();
    test_rng_math();
    test_loudness();
    test_limiter();
    test_rooms();
    test_parser(fuzz);
    test_roundtrip();
    test_sfx();
    test_wav(fuzz);
    test_utf8_paths();
    test_silence();
    test_sfx_edges();
    test_text_render();
    test_custom();
    test_renders();
    printf("test_dsp %s: %d checks, %d failures\n", AS_VERSION, checks, fails);
    return fails ? 1 : 0;
}
