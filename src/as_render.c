/*
 * as_render.c - from a score to a master: the arrangement (every event on its exact sample,
 * 0.000 ms from the grid), the buses, the rooms, the re-orchestrations and the stems.
 *
 * The arrangement is the collection's form, anchored to the score's acts rather than to
 * fixed seconds: an intro bar, act 1 (bar 1 to act 2: the syncopated pulse), act 2 (the full
 * kit and strings), act 3 (the last bars, the tom roll) and the hard stop on the last bar
 * line with its sting and hall tail. Times inside the form are reference seconds at 120 BPM
 * relative to an anchor, scaled to the score's tempo.
 *
 * Work is cut into tasks that write separate buses, each with random streams seeded by what
 * it plays (a bar, a note, an index), never by the order of execution: with or without an
 * executor, with any number of threads, a score renders to the same bits.
 *
 * MIT License. See LICENSE.
 */
#include "as_score.h"

#include <stdio.h>

/* ------------------------------------------------------------------ small utilities */

static double (*host_clock)(void);
AS_COLD void as_set_clock(double (*clock)(void)) { host_clock = clock; }
AS_COLD double as_now(void) { return host_clock ? host_clock() : 0.0; }

AS_COLD int as_parallel(const as_executor *ex, as_task_fn fn, void **args, int n) {
    int i;
    if (n <= 0) return 0;
    if (ex && ex->run && n > 1) ex->run(ex->user, fn, args, n);
    else
        for (i = 0; i < n; i++) fn(args[i]);
    return 0;
}

/* element-wise work over [0, n) frames in four ranges at once: each element is computed by the
 * same expression in the same order whatever the split, so the bits are those of one loop */
typedef struct span { void (*fn)(void *, long, long); void *ctx; long a, b; } span;
static void span_run(void *arg) {
    span *s = (span *)arg;
    s->fn(s->ctx, s->a, s->b);
}
AS_COLD static void par_frames(const as_executor *ex, long n, void (*fn)(void *, long, long), void *ctx) {
    span sp[4];
    void *args[4];
    int k;
    for (k = 0; k < 4; k++) {
        sp[k].fn = fn;
        sp[k].ctx = ctx;
        sp[k].a = (long)((long long)n * k / 4);
        sp[k].b = (long)((long long)n * (k + 1) / 4);
        args[k] = &sp[k];
    }
    as_parallel(ex, span_run, args, 4);
}

AS_COLD const char *as_strerror(int err) {
    switch (err) {
    case AS_OK: return "ok";
    case AS_ERR_NOMEM: return "out of memory";
    case AS_ERR_PARSE: return "malformed score";
    case AS_ERR_ARG: return "invalid argument";
    case AS_ERR_IO: return "file error";
    case AS_ERR_FORMAT: return "unsupported audio format";
    default: return "unknown error";
    }
}

AS_COLD const char *as_stem_name(int stem) {
    static const char *const n[AS_STEM_COUNT] = {"drums", "bass", "lead", "strings", "reverb", "ui"};
    return (stem >= 0 && stem < AS_STEM_COUNT) ? n[stem] : "?";
}

AS_COLD void as_render_opts_init(as_render_opts *o) {
    memset(o, 0, sizeof *o);
    o->ui = -1;
}

/* ------------------------------------------------------------------ the render context */

enum { A_START, A_BAR1, A_BAR2, A_ACT2, A_MID, A_ACT3, A_END };
typedef struct apt { int anchor; double off, v; } apt; /* off: reference seconds */

typedef struct R {
    const as_score *s;
    as_timing t;
    long n;
    int ui;
    as_plans ps;
    as_noise_bank nb;
    const as_executor *ex;
    int punchy;
    double kb, sdb;
    as_bus drum, fill, low, seq, rings, rings2, pad, pad2, choir, choir2, choir3, tails, foley, lead;
    as_bus hall, hall2, climax, droom, droom2, fair;
    double *sting_bass;
    long sting_len, sting_at;
    double sting_gain;
    long seq_pos[8 * AS_MAX_BARS];
    int split_rings[3], split_pad[3], split_choir[4]; /* bar ranges of the harmony tasks */
} R;

/* contiguous bar ranges of about equal work: k ranges, boundaries in out[0..k] */
AS_COLD static void balance_bars(const double *w, int nbars, int k, int *out) {
    double total = 0, acc = 0;
    int b, j = 1;
    for (b = 0; b < nbars; b++) total += w[b];
    out[0] = 0;
    for (b = 0; b < nbars && j < k; b++) {
        acc += w[b];
        if (acc >= total * j / k) out[j++] = b + 1;
    }
    while (j <= k) out[j++] = nbars;
    for (j = 1; j <= k; j++)
        if (out[j] < out[j - 1]) out[j] = out[j - 1];
}

AS_COLD static double anc(const R *r, int a) {
    switch (a) {
    case A_BAR1: return r->t.a1;
    case A_BAR2: return r->t.a2b;
    case A_ACT2: return r->t.act2;
    case A_MID: return r->t.mid;
    case A_ACT3: return r->t.act3;
    case A_END: return r->t.end;
    default: return 0;
    }
}
AS_COLD static double at(const R *r, int a, double off) { return anc(r, a) + off * r->t.k; }
AS_COLD static int resolve(const R *r, const apt *src, int n, as_pt *dst) {
    int i;
    for (i = 0; i < n; i++) {
        dst[i].t = at(r, src[i].anchor, src[i].off);
        dst[i].v = src[i].v;
        if (i && dst[i].t < dst[i - 1].t) dst[i].t = dst[i - 1].t; /* short forms: keep it monotonic */
    }
    return n;
}
AS_COLD static long smp(double seconds) { return as_lround(seconds * AS_SR); }

AS_COLD static uint64_t rseed(const R *r, uint64_t task, uint64_t key) { return as_seed_mix(r->s->seed, task, key); }

/* a scratch buffer for one voice: big enough for the longest (the sweep, 2.53 s stereo, or a
 * section's strings) */
typedef struct scratch { double *x; long cap; } scratch;
AS_COLD static double *need(scratch *sc, long len) {
    if (len > sc->cap) {
        double *p = (double *)realloc(sc->x, sizeof(double) * (size_t)len);
        if (!p) return NULL;
        sc->x = p;
        sc->cap = len;
    }
    return sc->x;
}

/* ------------------------------------------------------------------ tasks: the drums */

enum { TK_DRUM = 1, TK_FILL, TK_LOW, TK_SEQ, TK_RINGS, TK_PAD, TK_CHOIR, TK_TAILS, TK_LEAD, TK_HAT, TK_TOM };

AS_COLD static int task_drums(R *r) {
    const as_score *s = r->s;
    const int total = 8 * s->nbars;
    as_vctx v;
    double *k1 = NULL, *k2 = NULL, *sd = NULL, *hats[3][4];
    long lk1, lk2, lsd, lhat[3][4];
    int i, c, w, err = AS_ERR_NOMEM;
    memset(hats, 0, sizeof hats);
    v.nb = &r->nb;
    k1 = (double *)malloc(sizeof(double) * (size_t)as_len(.36));
    k2 = (double *)malloc(sizeof(double) * (size_t)as_len(.36));
    sd = (double *)malloc(sizeof(double) * (size_t)as_len(.445) * 2);
    if (!k1 || !k2 || !sd) goto done;
    as_rng_seed(&v.rng, rseed(r, TK_DRUM, 1));
    lk1 = as_v_kick(&v, 0, k1);
    as_rng_seed(&v.rng, rseed(r, TK_DRUM, 2));
    lk2 = as_v_kick(&v, 1, k2);
    as_rng_seed(&v.rng, rseed(r, TK_DRUM, 3));
    lsd = as_v_snare(&v, sd);
    /* hats: closed (act 1), closed (full kit), open (full kit); four takes of each */
    for (c = 0; c < 3; c++)
        for (w = 0; w < 4; w++) {
            hats[c][w] = (double *)malloc(sizeof(double) * (size_t)as_len(.23));
            if (!hats[c][w]) goto done;
            as_rng_seed(&v.rng, rseed(r, TK_HAT, (uint64_t)(c * 4 + w)));
            lhat[c][w] = as_v_hat(&v, c == 2, c >= 1, hats[c][w]);
        }
    for (i = 0; i < total; i++) {
        int bar = i / 8, j = i % 8, full = bar >= s->act2, opened, combo;
        double t = i * r->t.eighth, val, level;
        static const double vals[8] = {1.0, .68, .90, .65, 1.0, .76, .90, .69};
        if (bar == 0) {
            if (j == 7) as_put_stereo(&r->drum, smp(t), sd, lsd, .36 * r->sdb, 0, 0); /* the pickup into bar 1 */
        } else if (!full) {
            if (j == 0 || j == 3 || j == 4) {
                int drop = (bar == 1 && j == 0);
                as_put_mono(&r->drum, smp(t), drop ? k2 : k1, drop ? lk2 : lk1,
                            (drop ? .76 : (j == 0 ? .56 : .51)) * r->kb, 0);
            }
            if (j == 6 && (bar % 2) == 1)
                as_put_stereo(&r->drum, smp(t), sd, lsd, (bar == s->act2 - 1 ? .62 : .52) * r->sdb, 0, 0);
        } else {
            if ((j == 0 || j == 4 || j == 7) && i < total - 2) {
                double acc = j == 0 ? .80 : j == 4 ? .82 : .70;
                if (r->punchy && bar >= s->act3 && (j == 0 || j == 4)) acc *= 1.12;
                as_put_mono(&r->drum, smp(t), k2, lk2, acc * r->kb, 0);
            }
            if (j == 3) as_put_mono(&r->drum, smp(t), k1, lk1, .34 * r->kb, 0);
            if (j == 2 || j == 6) as_put_stereo(&r->drum, smp(t), sd, lsd, (bar < s->act3 ? .44 : .40) * r->sdb, 0, 0);
            if ((bar == s->act2 + 1 && j == 5) || (bar == s->act3 - 1 && j == 3) || (bar == s->act3 && j == 5))
                as_put_stereo(&r->drum, smp(t + .125 * r->t.k), sd, lsd, .12 * r->sdb, -.19, 0);
        }
        val = vals[j];
        opened = full && ((j == 7 && bar <= s->act3) || (bar == s->act3 - 1 && j == 3));
        level = (full ? .090 : (bar == 0 ? .036 : .048)) * val;
        if (i >= total - 2) level *= .62;
        if (!full && (j % 2) == 1) level *= .54;
        combo = opened ? 2 : full ? 1 : 0;
        as_put_mono(&r->drum, smp(t), hats[combo][i % 4], lhat[combo][i % 4], level, (j % 2) ? .23 : -.16);
        if (i >= total - 2) as_put_mono(&r->drum, smp(t + .125 * r->t.k), hats[1][(i + 1) % 4], lhat[1][(i + 1) % 4], .045, .29);
    }
    /* the hard stop's kick */
    as_put_mono(&r->drum, smp(r->t.end), k2, lk2, r->punchy ? .72 : .54, 0);
    err = AS_OK;
done:
    free(k1);
    free(k2);
    free(sd);
    for (c = 0; c < 3; c++)
        for (w = 0; w < 4; w++) free(hats[c][w]);
    return err;
}

AS_COLD static int task_fill(R *r) {
    /* shimmers: reverse ones land on their anchor */
    static const struct { int anchor; double off, dur, g, gp; int rev; } SH[] = {
        {A_BAR1, -.65, .65, .022, .022, 1}, {A_BAR1, 0, .80, .018, .018, 0},
        {A_ACT2, -.75, .75, .020, .020, 1}, {A_ACT2, 0, 1.10, .019, .024, 0},
        {A_ACT3, -.95, .95, .036, .036, 1}, {A_ACT3, 0, 1.55, .022, .028, 0},
        {A_END, -1.05, 1.05, .026, .026, 1}, {A_END, 0, 1.85, .017, .024, 0},
    };
    /* the tom fills: into act 2, through act 2's last bars, and the roll of the last bar */
    static const struct { int anchor; double off, f0, g, gp, pan, dec; } TOMS[] = {
        {A_ACT2, -.375, 195, .22, .22, -.35, .35}, {A_ACT2, -.25, 148, .28, .28, .20, .38},
        {A_ACT2, -.125, 108, .34, .34, .55, .42},  {A_ACT3, -2.25, 114, .23, .23, -.24, .50},
        {A_ACT3, -.75, 245, .24, .24, .31, .42},   {A_ACT3, -.25, 115, .34, .34, -.39, .51},
        {A_END, -2.25, 116, .38, .38, .74, .46},   {A_END, -2.0, 55, .36, .40, -.58, .62},
        {A_END, -1.75, 189, .20, .20, -.62, .51},  {A_END, -1.625, 181, .22, .22, -.45, .48},
        {A_END, -1.375, 176, .24, .24, -.36, .49}, {A_END, -1.25, 172, .33, .33, -.51, .45},
        {A_END, -1.0, 146, .42, .44, .59, .55},    {A_END, -.75, 135, .34, .34, .31, .45},
        {A_END, -.625, 129, .30, .30, .45, .45},   {A_END, -.5, 89, .43, .46, -.74, .79},
        {A_END, -.375, 244, .28, .28, .75, .38},   {A_END, -.25, 82, .36, .36, -.86, .77},
        {A_END, -.125, 235, .24, .24, .76, .28},
    };
    scratch sc = {NULL, 0};
    as_vctx v;
    unsigned i;
    int err = AS_ERR_NOMEM;
    double *x;
    v.nb = &r->nb;
    for (i = 0; i < sizeof SH / sizeof SH[0]; i++) {
        double dur = SH[i].dur * r->t.k, g = r->punchy ? SH[i].gp : SH[i].g;
        if (!(x = need(&sc, 2 * as_len(dur) + 2))) goto done;
        as_rng_seed(&v.rng, rseed(r, TK_FILL, i));
        as_put_stereo(&r->fill, smp(at(r, SH[i].anchor, SH[i].off)), x, as_v_shimmer(&v, dur, SH[i].rev, x), g, 0, 0);
    }
    if (!(x = need(&sc, 2 * as_len(2.53) + 2))) goto done;
    as_rng_seed(&v.rng, rseed(r, TK_FILL, 100));
    as_put_stereo(&r->fill, smp(at(r, A_ACT3, -.08)), x, as_v_sweep(&v, x), r->punchy ? .056 : .050, 0, 0);
    for (i = 0; i < sizeof TOMS / sizeof TOMS[0]; i++) {
        double g = (r->punchy ? TOMS[i].gp : TOMS[i].g) * (r->punchy ? 1.10 : 1.0);
        if (!(x = need(&sc, as_len(TOMS[i].dec) + 1))) goto done;
        as_rng_seed(&v.rng, rseed(r, TK_TOM, i));
        as_put_mono(&r->fill, smp(at(r, TOMS[i].anchor, TOMS[i].off)), x, as_v_tom(&v, TOMS[i].f0, TOMS[i].dec, x), g, TOMS[i].pan);
    }
    if (r->punchy) {
        static const double st[4][2] = {{0, 92}, {1, 108}, {2, 84}, {3, 74}};
        for (i = 0; i < 4; i++) {
            if (!(x = need(&sc, as_len(.36) + 1))) goto done;
            as_rng_seed(&v.rng, rseed(r, TK_TOM, 100 + i));
            as_put_mono(&r->fill, smp(at(r, A_ACT3, st[i][0])), x, as_v_tom(&v, st[i][1], .36, x), .28, 0);
        }
    }
    err = AS_OK;
done:
    free(sc.x);
    return err;
}

/* ------------------------------------------------------------------ tasks: bass and sequencer */

typedef struct cached { double key[3]; double *x; long len; } cached;
typedef struct cache { cached e[96]; int n; } cache;
AS_COLD static cached *cache_find(cache *c, double a, double b, double d) {
    int i;
    for (i = 0; i < c->n; i++)
        if (c->e[i].key[0] == a && c->e[i].key[1] == b && c->e[i].key[2] == d) return &c->e[i];
    return NULL;
}
AS_COLD static void cache_free(cache *c) {
    int i;
    for (i = 0; i < c->n; i++) free(c->e[i].x);
    c->n = 0;
}

static const double VEL[8] = {1.0, .96, .95, .94, .98, .91, 1.0, .89};

AS_COLD static const as_reply *reply_at(const as_score *s, int i) {
    int k;
    for (k = 0; k < s->nreplies; k++)
        if (s->replies[k].idx == i) return &s->replies[k];
    return NULL;
}

/* a bass note through the cache (the note, its gate and its opening make the waveform) */
AS_COLD static const cached *bass_note(R *r, cache *c, as_vctx *v, int m, double gate, double opening) {
    cached *e = cache_find(c, m, gate, opening);
    if (e) return e;
    if (c->n >= 96) return NULL;
    e = &c->e[c->n];
    e->x = (double *)malloc(sizeof(double) * (size_t)(as_len(gate + .070) + 1));
    if (!e->x) return NULL;
    as_rng_seed(&v->rng, rseed(r, TK_LOW, (uint64_t)m * 1000003u + (uint64_t)as_lround(gate * 1e4) * 101 + (uint64_t)as_lround(opening * 100)));
    e->len = as_v_bass(v, m, 1.0, gate, opening, e->x);
    e->key[0] = m;
    e->key[1] = gate;
    e->key[2] = opening;
    c->n++;
    return e;
}

AS_COLD static int task_low(R *r) {
    const as_score *s = r->s;
    const int total = 8 * s->nbars;
    cache c;
    as_vctx v;
    int i, err = AS_ERR_NOMEM;
    double boost = r->punchy ? 1.16 : 1.04;
    c.n = 0;
    v.nb = &r->nb;
    for (i = 0; i < total; i++) {
        int bar = i / 8, j = i % 8, early = bar < s->act2, bassnote = s->bars[bar].root, q;
        double g = (double[]){1.0, .76, .89, .93, .91, .89, .93, 1.0}[j], gate, t = i * r->t.eighth;
        const cached *e;
        /* the bass note in force: the bar's root, changed by any reply at or before this eighth */
        for (q = bar * 8; q <= i; q++) {
            const as_reply *rp = reply_at(s, q);
            if (rp) bassnote = rp->root;
        }
        if (bar == 0) g *= .42 * as_ramp((j + .5) / 5.0);
        if ((j == 2 || j == 6) && !early) g *= .86;
        gate = early ? .128 : .145;
        if (j == 7 && bar % 2 == 1) gate = .221;
        if (i >= total - 4) g *= .85;
        if (j == 7 || i == 8 * s->act3 + 4) {
            if (!(e = bass_note(r, &c, &v, bassnote + 12, .122, .82))) goto done;
            as_put_mono(&r->low, smp(t), e->x, e->len, .72 * (early ? .13 : .095) * (bar == 0 ? .5 : 1.0), 0);
        }
        if (!(e = bass_note(r, &c, &v, bassnote, gate, early ? .84 : 1.12))) goto done;
        as_put_mono(&r->low, smp(t), e->x, e->len, (early ? .255 : .165) * boost * g, 0);
    }
    /* the sting's root, placed after the bus is cut at the hard stop */
    r->sting_len = as_len(.24 + .070);
    r->sting_bass = (double *)malloc(sizeof(double) * (size_t)(r->sting_len + 1));
    if (!r->sting_bass) goto done;
    as_rng_seed(&v.rng, rseed(r, TK_LOW, 999999));
    as_v_bass(&v, s->sting_root, .90, .24, .95, r->sting_bass);
    r->sting_at = smp(r->t.end);
    r->sting_gain = r->punchy ? .24 : .18;
    err = AS_OK;
done:
    cache_free(&c);
    return err;
}

AS_COLD static const cached *pulse_note(R *r, cache *c, as_vctx *v, int m) {
    cached *e = cache_find(c, m, 0, 0);
    if (e) return e;
    if (c->n >= 96) return NULL;
    e = &c->e[c->n];
    e->x = (double *)malloc(sizeof(double) * (size_t)(as_len(.344) + 1) * 2);
    if (!e->x) return NULL;
    as_rng_seed(&v->rng, rseed(r, TK_SEQ, (uint64_t)m));
    e->len = as_v_pulse(v, m, 1.0, e->x);
    e->key[0] = m;
    e->key[1] = e->key[2] = 0;
    c->n++;
    return e;
}

AS_COLD static int task_seq(R *r) {
    const as_score *s = r->s;
    const int total = 8 * s->nbars;
    cache c;
    as_vctx v;
    int i, err = AS_ERR_NOMEM;
    c.n = 0;
    v.nb = &r->nb;
    for (i = 0; i < total; i++) {
        int bar = i / 8, j = i % 8, early = bar < s->act2, last = bar >= s->act3, m = s->bars[bar].arp[j];
        double t = i * r->t.eighth, level = early ? .175 : (last ? .125 : .138), vel = VEL[j];
        const cached *e = pulse_note(r, &c, &v, m);
        long st = smp(t);
        if (!e) goto done;
        r->seq_pos[i] = st;
        as_put_stereo(&r->seq, st, e->x, e->len, level * vel, .05 * as_sin(i * 2.2), 0);
        as_put_stereo(&r->seq, smp(t + .300 * r->t.k), e->x, e->len, level * vel * .29, .36 * as_sin(i * 2.2 + 1), 1);
        as_put_stereo(&r->seq, smp(t + .600 * r->t.k), e->x, e->len, level * vel * .088, -.39 * as_sin(i * 2.2 + 1), 0);
        if (!early) {
            const cached *o = pulse_note(r, &c, &v, m + 12);
            if (!o) goto done;
            as_put_stereo(&r->seq, smp(t + .003 * r->t.k), o->x, o->len, (last ? .046 : .049) * vel, .19 * as_sin(i * 2.5), 0);
        }
    }
    err = AS_OK;
done:
    cache_free(&c);
    return err;
}

/* ------------------------------------------------------------------ tasks: harmony */

/* a bar's harmony: one section, or two when a reply splits the bar */
typedef struct section { double st, dur; const int *voicing; int nv; int note; } section;
AS_COLD static int bar_sections(const R *r, int bar, section *out) {
    const as_score *s = r->s;
    const as_bar *b = &s->bars[bar];
    int k, split = -1;
    double start = bar * r->t.bar;
    for (k = 0; k < s->nreplies; k++)
        if (s->replies[k].idx / 8 == bar && s->replies[k].idx % 8 != 0) {
            split = k;
            break;
        }
    out[0].st = start;
    out[0].voicing = b->chord;
    out[0].nv = b->nchord;
    out[0].note = b->top;
    if (split < 0) {
        out[0].dur = r->t.bar;
        return 1;
    }
    out[0].dur = (s->replies[split].idx % 8) * r->t.eighth;
    out[1].st = start + out[0].dur;
    out[1].dur = r->t.bar - out[0].dur;
    out[1].voicing = s->replies[split].chord;
    out[1].nv = s->replies[split].nchord;
    out[1].note = s->replies[split].top;
    return 2;
}

AS_COLD static int task_rings(R *r, as_bus *bus, int b0, int b1) {
    const as_score *s = r->s;
    scratch sc = {NULL, 0};
    as_vctx v;
    int bar, err = AS_ERR_NOMEM;
    double *x;
    v.nb = &r->nb;
    for (bar = b0; bar < b1; bar++) {
        section sec[2];
        int ns = bar_sections(r, bar, sec), k, early = bar < s->act2, last = bar >= s->act3;
        const as_bar *b = &s->bars[bar];
        double start = bar * r->t.bar;
        as_rng_seed(&v.rng, rseed(r, TK_RINGS, (uint64_t)bar));
        for (k = 0; k < ns; k++) {
            double dur = sec[k].dur - .015;
            if (!(x = need(&sc, 2 * as_len(dur + .26) + 2))) goto done;
            as_put_stereo(bus, smp(sec[k].st), x, as_v_pane(&v, sec[k].note, dur, early ? .072 : .064, .008, .26, early ? 1.20 : .68, x), 1, 0, 0);
        }
        if (!(x = need(&sc, 2 * as_len(1.88) + 2))) goto done;
        if (early) {
            for (k = 0; k < b->nchimes; k++)
                as_put_stereo(bus, smp(start + k * .010 * r->t.k), x,
                              as_v_crystal(b->chimes[k], 1.85 - .21 * k, (k & 1 ? -1 : 1) * .22, x), k ? .054 : .084, 0, 0);
        } else if (!last) {
            as_put_stereo(bus, smp(start), x, as_v_crystal(b->chimes[0] - 12, 1.68, .3, x), .032, 0, 0);
        } else {
            as_put_stereo(bus, smp(start), x, as_v_crystal(b->chimes[0], 1.88, .3, x), .058, 0, 0);
        }
    }
    err = AS_OK;
done:
    free(sc.x);
    return err;
}

AS_COLD static int task_pad(R *r, as_bus *bus, int b0, int b1) {
    const as_score *s = r->s;
    scratch sc = {NULL, 0};
    as_vctx v;
    int bar, err = AS_ERR_NOMEM;
    double *x;
    v.nb = &r->nb;
    for (bar = b0; bar < b1; bar++) {
        section sec[2];
        int ns = bar_sections(r, bar, sec), k, early = bar < s->act2, last = bar >= s->act3, i;
        as_rng_seed(&v.rng, rseed(r, TK_PAD, (uint64_t)bar));
        for (k = 0; k < ns; k++) {
            int up[AS_MAX_CHORD];
            double dur = sec[k].dur;
            if (!(x = need(&sc, 2 * as_len(dur + .23) + 2))) goto done;
            for (i = 1; i < sec[k].nv; i++) up[i - 1] = sec[k].voicing[i] + 12;
            if (!early) {
                as_put_stereo(bus, smp(sec[k].st), x, as_v_ensemble(&v, sec[k].voicing, sec[k].nv, dur, .055, .18, last ? 2250 : 1680, x),
                              last ? .080 : .054, 0, 0);
                as_put_stereo(bus, smp(sec[k].st), x, as_v_ensemble(&v, up, sec[k].nv - 1, dur, .14, .23, 2600, x), last ? .039 : .026, 0, 0);
            } else {
                as_put_stereo(bus, smp(sec[k].st), x, as_v_ensemble(&v, sec[k].voicing + 1, sec[k].nv - 1, dur, .30, .18, 1300, x), .016, 0, 0);
            }
        }
    }
    err = AS_OK;
done:
    free(sc.x);
    return err;
}

AS_COLD static int task_choir(R *r, as_bus *bus, int b0, int b1) {
    static const double pan1[3] = {-.35, .25, .13}, pan2[3] = {.49, -.36, .26};
    const as_score *s = r->s;
    scratch sc = {NULL, 0};
    as_vctx v;
    int bar, err = AS_ERR_NOMEM, a;
    double *x;
    v.nb = &r->nb;
    for (bar = b0; bar < b1 && bar < s->nbars; bar++) {
        section sec[2];
        int ns = bar_sections(r, bar, sec), k, last = bar >= s->act3, idx;
        if (bar < s->act2) continue;
        as_rng_seed(&v.rng, rseed(r, TK_CHOIR, (uint64_t)bar));
        for (k = 0; k < ns; k++) {
            int first = sec[k].nv > 3 ? sec[k].nv - 3 : 0;
            for (idx = 0; idx < 3 && first + idx < sec[k].nv; idx++) {
                int pitch = sec[k].voicing[first + idx];
                if (!(x = need(&sc, 2 * as_len(sec[k].dur + .247) + 2))) goto done;
                as_put_stereo(bus, smp(sec[k].st), x, as_v_pane(&v, pitch + 12, sec[k].dur - .04, .035, .13, .247, .65, x), 1, pan1[idx], 0);
                if (last)
                    as_put_stereo(bus, smp(sec[k].st), x, as_v_pane(&v, pitch + 24, sec[k].dur - .03, .048, .025, .22, .90, x), 1, pan2[idx], 0);
            }
        }
    }
    /* the glancing crystal accents of this task's bars */
    for (a = 0; a < s->naccents; a++) {
        const as_accent *ac = &s->accents[a];
        int bar = (int)ac->at;
        if (bar >= s->nbars) bar = s->nbars - 1;
        if (bar < b0 || bar >= b1) continue;
        if (!(x = need(&sc, 2 * as_len(.89) + 2))) goto done;
        as_put_stereo(bus, smp(ac->at * r->t.bar), x, as_v_crystal(ac->m, .89, .3, x), ac->g, 0, 0);
    }
    err = AS_OK;
done:
    free(sc.x);
    return err;
}

AS_COLD static int task_tails(R *r) {
    static const double pans[4] = {-.48, .42, .14, -.18};
    const as_score *s = r->s;
    scratch sc = {NULL, 0};
    as_vctx v;
    int j, err = AS_ERR_NOMEM;
    double *x;
    v.nb = &r->nb;
    as_rng_seed(&v.rng, rseed(r, TK_TAILS, 0));
    for (j = 0; j < s->nsting; j++) {
        int m = s->sting_chord[j];
        if (!(x = need(&sc, 2 * as_len(2.2) + 2))) goto done;
        as_put_stereo(&r->tails, smp(r->t.end + .008 * r->t.k * j), x, as_v_pane(&v, m, .28, j == 0 ? .062 : .036, .018, .95, .58, x), 1,
                      pans[j], 0);
        if (j >= 1)
            as_put_stereo(&r->tails, smp(r->t.end + .010 * r->t.k * j), x, as_v_crystal(m, 2.2, (j & 1 ? -1 : 1) * .28, x), .048, 0, 0);
    }
    err = AS_OK;
done:
    free(sc.x);
    return err;
}

AS_COLD static int task_foley(R *r) {
    const as_score *s = r->s;
    double ts = r->t.k; /* the packs are written at 120 BPM */
    if (r->ui == AS_UI_CUSTOM) as_sfx_mix_cues(r->foley.lr, r->foley.n, AS_SR, s->cues, s->ncues, s->key_root, 1.0, 1.0, 0);
    else if (r->ui > AS_UI_NONE) as_sfx_mix_cue_pack(r->foley.lr, r->foley.n, AS_SR, r->ui, s->key_root, ts, 0);
    return AS_OK;
}

/* the re-orchestrated lead: every sequencer slot again, in the new voice */
AS_COLD static int task_lead(R *r) {
    const as_score *s = r->s;
    const int total = 8 * s->nbars;
    double *x = (double *)malloc(sizeof(double) * (size_t)(as_len(.344) + 1) * 2), echo = s->mix.echo;
    int i;
    if (!x) return AS_ERR_NOMEM;
    for (i = 0; i < total; i++) {
        int bar = i / 8, j = i % 8, early = bar < s->act2, last = bar >= s->act3, m = s->bars[bar].arp[j];
        double t = i * r->t.eighth, lev = VEL[j] * (early ? .175 : (last ? .125 : .138));
        long len = as_v_lead(s->voice, m, i, x);
        as_put_stereo(&r->lead, smp(t), x, len, lev, .05 * as_sin(i * 2.2), 0);
        as_put_stereo(&r->lead, smp(t + .300 * r->t.k), x, len, lev * echo, .36 * as_sin(i * 2.2 + 1), 1);
        as_put_stereo(&r->lead, smp(t + .600 * r->t.k), x, len, lev * .30 * echo, -.39 * as_sin(i * 2.2 + 1), 0);
        if (!early) {
            len = as_v_lead(s->voice, m + 12, i, x);
            as_put_stereo(&r->lead, smp(t + .003 * r->t.k), x, len, VEL[j] * (last ? .046 : .049), .19 * as_sin(i * 2.5), 0);
        }
    }
    free(x);
    return AS_OK;
}

/* ------------------------------------------------------------------ running tasks */

typedef struct job { int kind; R *r; long a, b; int err; } job;
enum { J_DRUMS, J_FILL, J_LOW, J_SEQ, J_RINGS1, J_RINGS2, J_PAD1, J_PAD2, J_CHOIR1, J_CHOIR2, J_CHOIR3, J_TAILS, J_FOLEY,
       J_LEAD, J_HALL1, J_HALL2, J_CLIMAX, J_DROOM1, J_DROOM2, J_FAIR, J_CUTS };
static AS_NOINLINE void cuts_range(R *r, long a, long b);

typedef struct src_mix { int n; const float *bus[6]; double g[6]; double r0, r1; } src_mix;
static AS_NOINLINE int conv_src(R *r, const src_mix *src, const as_space *sp, long x0, long x1, float *y);

/* the one bus a job writes */
static as_bus *job_bus(R *r, int kind) {
    switch (kind) {
    case J_DRUMS: return &r->drum;
    case J_FILL: return &r->fill;
    case J_LOW: return &r->low;
    case J_SEQ: return &r->seq;
    case J_RINGS1: return &r->rings;
    case J_RINGS2: return &r->rings2;
    case J_PAD1: return &r->pad;
    case J_PAD2: return &r->pad2;
    case J_CHOIR1: return &r->choir;
    case J_CHOIR2: return &r->choir2;
    case J_CHOIR3: return &r->choir3;
    case J_TAILS: return &r->tails;
    case J_FOLEY: return &r->foley;
    case J_LEAD: return &r->lead;
    case J_HALL1: return &r->hall;
    case J_HALL2: return &r->hall2;
    case J_CLIMAX: return &r->climax;
    case J_DROOM1: return &r->droom;
    case J_DROOM2: return &r->droom2;
    case J_FAIR: return &r->fair;
    default: return NULL; /* the cuts work in place */
    }
}

AS_COLD static void run_job(void *arg) {
    job *j = (job *)arg;
    R *r = j->r;
    as_bus *own = job_bus(r, j->kind);
    /* the bus was allocated without zeroing: zeroed here, in parallel, by its only writer */
    if (own) as_bus_zero(own);
    switch (j->kind) {
    case J_DRUMS: j->err = task_drums(r); break;
    case J_FILL: j->err = task_fill(r); break;
    case J_LOW: j->err = task_low(r); break;
    case J_SEQ: j->err = task_seq(r); break;
    case J_RINGS1: j->err = task_rings(r, &r->rings, r->split_rings[0], r->split_rings[1]); break;
    case J_RINGS2: j->err = task_rings(r, &r->rings2, r->split_rings[1], r->split_rings[2]); break;
    case J_PAD1: j->err = task_pad(r, &r->pad, r->split_pad[0], r->split_pad[1]); break;
    case J_PAD2: j->err = task_pad(r, &r->pad2, r->split_pad[1], r->split_pad[2]); break;
    case J_CHOIR1: j->err = task_choir(r, &r->choir, r->split_choir[0], r->split_choir[1]); break;
    case J_CHOIR2: j->err = task_choir(r, &r->choir2, r->split_choir[1], r->split_choir[2]); break;
    case J_CHOIR3: j->err = task_choir(r, &r->choir3, r->split_choir[2], r->split_choir[3]); break;
    case J_CUTS:
        cuts_range(r, j->a, j->b);
        j->err = AS_OK;
        break;
    case J_TAILS: j->err = task_tails(r); break;
    case J_FOLEY: j->err = task_foley(r); break;
    case J_LEAD: j->err = task_lead(r); break;
    case J_HALL1:
    case J_HALL2: {
        src_mix m = {5, {r->rings.lr, r->pad.lr, r->choir.lr, r->seq.lr, r->tails.lr}, {.56, .38, .57, .145, 1.15}, 0, 0};
        as_space sp = {1.67, 275, 6350, .018, 620};
        j->err = conv_src(r, &m, &sp, j->a, j->b, j->kind == J_HALL1 ? r->hall.lr : r->hall2.lr);
    } break;
    case J_CLIMAX: {
        src_mix m = {3, {r->rings.lr, r->choir.lr, r->tails.lr}, {.47, .53, 1.45}, 0, 0};
        as_space sp = {3.44, 402, 4230, .037, 812};
        m.r0 = at(r, A_END, -2.01);
        m.r1 = m.r0 + 1.91 * r->t.k;
        j->err = conv_src(r, &m, &sp, smp(m.r0), r->n, r->climax.lr);
    } break;
    case J_DROOM1:
    case J_DROOM2: {
        src_mix m = {2, {r->fill.lr, r->drum.lr}, {.33, .10}, 0, 0};
        as_space sp = {.78, 220, 6900, .011, 727};
        j->err = conv_src(r, &m, &sp, j->a, j->b, j->kind == J_DROOM1 ? r->droom.lr : r->droom2.lr);
    } break;
    case J_FAIR: {
        src_mix m = {1, {r->foley.lr}, {.14}, 0, 0};
        as_space sp = {.65, 900, 9500, .012, 911};
        j->err = conv_src(r, &m, &sp, 0, r->n, r->fair.lr);
    } break;
    default: j->err = AS_ERR_ARG; break;
    }
}

/* the send is mixed into a temporary input over [x0, x1) only */
static int conv_src(R *r, const src_mix *src, const as_space *sp, long x0, long x1, float *y) {
    float *x;
    long i;
    int k, err;
    if (x0 < 0) x0 = 0;
    if (x1 > r->n) x1 = r->n;
    if (x1 <= x0) return AS_OK;
    x = (float *)malloc(sizeof(float) * (size_t)(x1 - x0) * 2);
    if (!x) return AS_ERR_NOMEM;
    AS_NOUNROLL for (i = x0; i < x1; i++) {
        double l = 0, rr = 0, g = 1;
        if (src->r1 > src->r0) g = as_ramp(((double)i / AS_SR - src->r0) / (src->r1 - src->r0));
        AS_NOUNROLL for (k = 0; k < src->n; k++) {
            l += src->g[k] * src->bus[k][2 * i];
            rr += src->g[k] * src->bus[k][2 * i + 1];
        }
        x[2 * (i - x0)] = (float)(l * g);
        x[2 * (i - x0) + 1] = (float)(rr * g);
    }
    /* the input starts at x0: convolve it as a buffer of its own, the output shifted by x0 and
     * running to the end of the score (the room's tail goes past x1) */
    err = as_space_apply(&r->ps, sp, x, r->n - x0, 0, x1 - x0, y + 2 * x0);
    free(x);
    return err;
}

AS_COLD static int run_jobs(R *r, const int *kinds, const long (*ranges)[2], int n) {
    job jobs[32];
    void *args[32];
    int i;
    for (i = 0; i < n; i++) {
        jobs[i].kind = kinds[i];
        jobs[i].r = r;
        jobs[i].a = ranges ? ranges[i][0] : 0;
        jobs[i].b = ranges ? ranges[i][1] : 0;
        jobs[i].err = AS_ERR_NOMEM;
        args[i] = &jobs[i];
    }
    as_parallel(r->ex, run_job, args, n);
    for (i = 0; i < n; i++)
        if (jobs[i].err) return jobs[i].err;
    return AS_OK;
}

/* ------------------------------------------------------------------ envelopes of the form */

static void cuts_range(R *r, long a, long b) {
    static const apt F[] = {{A_START, 0, 1}, {A_ACT3, -.1, 1}, {A_ACT3, 1.0, .96}, {A_END, -1.5, .88}, {A_END, -.05, .90}, {A_END, .02, 1}};
    const double k = r->t.k, e8 = r->t.eighth, end = r->t.end;
    as_pt duck[5], fp[6];
    long i;
    resolve(r, F, 6, fp);
    duck[0].t = 0, duck[0].v = 1;
    duck[1].t = .022 * k, duck[1].v = .65;
    duck[2].t = .07 * k, duck[2].v = .92;
    duck[3].t = .137 * k, duck[3].v = 1;
    duck[4].t = e8, duck[4].v = 1;
    AS_NOUNROLL for (i = a; i < b; i++) {
        double t = (double)i / AS_SR, ph = t + .013 * k, d, cseq, cpad, crings, cchoir, g;
        ph -= e8 * (double)(long)(ph / e8);
        d = as_env(duck, 5, ph);
        cseq = as_ramp((end - t) / .045);
        cpad = as_ramp((end + .03 * k - t) / .085) * (.33 + .67 * d);
        crings = d * as_ramp((end - .04 * k - t) / .08);
        cchoir = as_ramp((end + .01 * k - t) / .08);
        r->seq.lr[2 * i] = (float)(r->seq.lr[2 * i] * cseq);
        r->seq.lr[2 * i + 1] = (float)(r->seq.lr[2 * i + 1] * cseq);
        r->low.lr[2 * i] = (float)(r->low.lr[2 * i] * cseq);
        r->low.lr[2 * i + 1] = (float)(r->low.lr[2 * i + 1] * cseq);
        r->pad.lr[2 * i] = (float)(r->pad.lr[2 * i] * cpad);
        r->pad.lr[2 * i + 1] = (float)(r->pad.lr[2 * i + 1] * cpad);
        r->rings.lr[2 * i] = (float)(r->rings.lr[2 * i] * crings);
        r->rings.lr[2 * i + 1] = (float)(r->rings.lr[2 * i + 1] * crings);
        r->choir.lr[2 * i] = (float)(r->choir.lr[2 * i] * cchoir);
        r->choir.lr[2 * i + 1] = (float)(r->choir.lr[2 * i + 1] * cchoir);
        g = as_env(fp, 6, t);
        r->fill.lr[2 * i] = (float)(r->fill.lr[2 * i] * g);
        r->fill.lr[2 * i + 1] = (float)(r->fill.lr[2 * i + 1] * g);
    }
}

/* the bar ranges of the harmony tasks, balanced by what each bar plays */
AS_COLD static void plan_splits(R *r) {
    const as_score *s = r->s;
    double wr[AS_MAX_BARS], wp[AS_MAX_BARS], wc[AS_MAX_BARS];
    int b, a;
    for (b = 0; b < s->nbars; b++) {
        section sec[2];
        int ns = bar_sections(r, b, sec), k, early = b < s->act2, last = b >= s->act3;
        wr[b] = ns + (early ? s->bars[b].nchimes : 1) * .8;
        wp[b] = 0;
        wc[b] = 0;
        for (k = 0; k < ns; k++) {
            wp[b] += early ? sec[k].nv - 1 : 2 * sec[k].nv - 1;
            if (!early) wc[b] += (last ? 6 : 3) * (sec[k].dur + .25);
        }
    }
    for (a = 0; a < s->naccents; a++) {
        b = (int)s->accents[a].at;
        if (b >= s->nbars) b = s->nbars - 1;
        if (b >= 0) wc[b] += .4;
    }
    balance_bars(wr, s->nbars, 2, r->split_rings);
    balance_bars(wp, s->nbars, 2, r->split_pad);
    balance_bars(wc, s->nbars, 3, r->split_choir);
}

AS_COLD static void master_plan(const R *r, const as_render_opts *o, as_master_plan *mp) {
    static const apt SIDE[] = {{A_START, 0, .19}, {A_ACT2, -.08, .2}, {A_ACT2, .06, .29}, {A_ACT3, -.25, .29}, {A_ACT3, 0, .42},
                               {A_ACT3, 2, .52}, {A_END, -.1, .65}, {A_END, .12, .14}, {A_END, .7, -.08}, {A_END, 2, -.24}};
    static const apt TRIM[] = {{A_START, 0, 1}, {A_ACT2, -.1, 1}, {A_ACT2, .051, .966}, {A_MID, -.04, .96}, {A_MID, .09, .917},
                               {A_ACT3, -.02, .917}, {A_ACT3, .04, .881}, {A_ACT3, 1.75, .895}, {A_END, -.08, .901},
                               {A_END, .04, .855}, {A_END, .62, .849}, {A_END, 1.18, .97}};
    memset(mp, 0, sizeof *mp);
    mp->nside = resolve(r, SIDE, 10, mp->side);
    mp->ntrim = resolve(r, TRIM, 12, mp->trim);
    mp->target_lufs = (o && o->set_targets) ? o->target_lufs : r->s->target_lufs;
    mp->max_tp = (o && o->set_targets) ? o->max_tp : r->s->max_tp;
    mp->fixed_gain = o ? o->fixed_gain : 0;
    mp->gain_db = o ? o->gain_db : 0;
}

/* ------------------------------------------------------------------ the re-orchestration */

static float *bufdup(const float *x, long n) {
    float *y = (float *)malloc(sizeof(float) * (size_t)n * 2);
    if (y) memcpy(y, x, sizeof(float) * (size_t)n * 2);
    return y;
}

/* the base room: the halls (both halves), the climax hall and the drum room */
static AS_NOINLINE void base_room(const R *r, float *dst) {
    const float *src[5];
    static const double one[5] = {1, 1, 1, 1, 1};
    src[0] = r->hall.lr;
    src[1] = r->hall2.lr;
    src[2] = r->climax.lr;
    src[3] = r->droom.lr;
    src[4] = r->droom2.lr;
    as_vsum(dst, src, one, 5, 2 * r->n);
}

AS_COLD static int orchestrate(R *r, float **stems) {
    const as_score *s = r->s;
    const as_mix *m = &s->mix;
    const int v = s->voice;
    const long n = r->n, n2 = 2 * r->n;
    float *pulse = NULL, *bass = NULL, *drums = NULL, *kit = NULL, *rings = NULL, *choir = NULL, *strings = NULL, *lead = NULL,
          *keys_s = NULL, *room = NULL, *tmp = NULL, *sp = NULL, *ref = NULL;
    int err = AS_ERR_NOMEM;
    if (!(tmp = (float *)malloc(sizeof(float) * (size_t)n2))) goto done;
    /* 1. the lead: the new voice level-matched to the composed sequence, cut at the stop */
    if (v != AS_VOICE_PULSE && r->lead.lr) {
        as_vfade(r->lead.lr, n, r->t.end, -.045, 0, 1);
        as_vscale(r->lead.lr, n2, as_bus_rms(&r->seq) / as_bus_rms(&r->lead));
    }
    if (!(pulse = bufdup(r->seq.lr, n))) goto done;
    if (m->keep < 1 && r->lead.lr) {
        as_vaxpby(pulse, m->keep, r->lead.lr, 1 - m->keep, n2);
        as_vscale(pulse, n2, as_bus_rms(&r->seq) / as_buf_rms(pulse, n));
    }
    /* 2. the bass: a parallel drive, level-matched */
    if (!(bass = bufdup(r->low.lr, n))) goto done;
    if (m->drive > 0) {
        as_vdrive(bass, r->low.lr, n2, .26, .74 / m->drive, m->drive);
        as_vscale(bass, n2, as_bus_rms(&r->low) / as_buf_rms(bass, n) * m->bass);
        if (v == AS_VOICE_TWIN_SAW || v == AS_VOICE_CLAV_PLUCK || v == AS_VOICE_LOW_BRASS) {
            as_vdrive(tmp, r->low.lr, n2, 0, 1, m->drive * 2.3);
            if ((err = as_shape_to(&r->ps, tmp, tmp, n, 170, 1750, 3, 1.0, r->ex))) goto done;
            err = AS_ERR_NOMEM;
            as_vaxpby(bass, 1, tmp, v == AS_VOICE_CLAV_PLUCK ? .055 : .074, n2);
        }
    } else {
        as_vscale(bass, n2, m->bass);
    }
    /* 3. the drums' colour, then the kit */
    if (!(drums = bufdup(r->drum.lr, n))) goto done;
    if (v == AS_VOICE_FELT_EP || v == AS_VOICE_LOW_BRASS || v == AS_VOICE_CLAV_PLUCK) {
        if (v == AS_VOICE_CLAV_PLUCK) err = as_shape_to(&r->ps, drums, tmp, n, 1450, 8100, 3, 1.0, r->ex);
        else err = as_shape_to(&r->ps, drums, tmp, n, 0, 7800, 3, 1.0, r->ex);
        if (err) goto done;
        err = AS_ERR_NOMEM;
        if (v == AS_VOICE_CLAV_PLUCK) as_vaxpby(drums, 1, tmp, .15, n2);
        else as_vaxpby(drums, .68, tmp, .32, n2);
    } else if (v == AS_VOICE_TWIN_SAW) {
        as_vdrive(tmp, drums, n2, 0, 1, 2.8);
        as_vscale(tmp, n2, as_buf_rms(drums, n) / as_buf_rms(tmp, n));
        as_vaxpby(drums, .66, tmp, .34, n2);
    }
    if (!(kit = (float *)malloc(sizeof(float) * (size_t)n2))) goto done;
    {
        const float *src[2];
        double g[2];
        src[0] = drums, g[0] = m->drums;
        src[1] = r->fill.lr, g[1] = m->fills;
        as_vsum(kit, src, g, 2, n2);
    }
    if (m->punch > 0) {
        if ((err = as_shape_to(&r->ps, drums, tmp, n, 85, 230, 3, 1.0, r->ex))) goto done;
        err = AS_ERR_NOMEM;
        as_vaxpby(kit, 1, tmp, m->punch, n2);
    }
    free(drums);
    drums = NULL;
    /* 4. glass, choir and strings */
    if (!(rings = bufdup(r->rings.lr, n)) || !(choir = bufdup(r->choir.lr, n)) || !(strings = bufdup(r->pad.lr, n))) goto done;
    as_vscale(rings, n2, m->glass);
    as_vscale(choir, n2, m->choir);
    as_vscale(strings, n2, m->strings);
    if (v == AS_VOICE_POLY_HORIZON || v == AS_VOICE_LOW_BRASS) {
        as_width(strings, n, 1.23);
        as_width(choir, n, 1.16);
    }
    if (v == AS_VOICE_FELT_EP || v == AS_VOICE_CLAV_PLUCK) {
        static const apt E[] = {{A_START, 0, 1}, {A_BAR1, -.30, .92}, {A_BAR1, 0, .82}, {A_ACT2, -.1, .90}, {A_ACT2, 0, 1},
                                {A_ACT3, 1.0, 1.08}, {A_END, 0, .94}};
        as_pt ep[7];
        resolve(r, E, 7, ep);
        as_venv(rings, n, ep, 7);
    }
    if (v == AS_VOICE_LOW_BRASS) {
        if ((err = as_shape_to(&r->ps, choir, tmp, n, 0, 1720, 3, 1.0, r->ex))) goto done;
        err = AS_ERR_NOMEM;
        as_vaxpby(choir, .58, tmp, .42, n2);
    }
    /* 5. the room: the composed one opening into the tail, plus the edition's own from the new patch */
    if (!(room = (float *)malloc(sizeof(float) * (size_t)n2))) goto done;
    base_room(r, room);
    as_vfade(room, n, at(r, A_END, -.14), .18, m->room * .75, m->room * .25);
    if (m->space > 0) {
        static const uint64_t seeds[AS_VOICE_COUNT] = {1085, 1085, 1086, 1087, 1085, 1086, 1087};
        src_mix sm;
        as_space spc;
        sm.n = 4;
        sm.bus[0] = pulse, sm.g[0] = .32;
        sm.bus[1] = rings, sm.g[1] = .21;
        sm.bus[2] = strings, sm.g[2] = .23;
        sm.bus[3] = choir, sm.g[3] = .21;
        sm.r0 = sm.r1 = 0;
        spc.rt = m->space;
        spc.lo = 315;
        spc.hi = m->cut > 0 ? as_mind(m->cut, 6400) : 6400;
        spc.predelay = .018;
        spc.seed = seeds[v];
        if (!(sp = (float *)calloc((size_t)n2, sizeof(float)))) goto done;
        if ((err = conv_src(r, &sm, &spc, 0, n, sp))) goto done;
        err = AS_ERR_NOMEM;
        as_vaxpby(room, 1, sp, m->room * .66, n2);
        free(sp);
        sp = NULL;
    }
    /* 6. keys: the lead and the strings band-limited apart (the same linear filter as their sum) */
    if (!(lead = bufdup(pulse, n))) goto done;
    as_vscale(lead, n2, m->lead);
    if (!(keys_s = (float *)malloc(sizeof(float) * (size_t)n2))) goto done;
    {
        const float *src[3];
        static const double one[3] = {1, 1, 1};
        src[0] = rings, src[1] = choir, src[2] = strings;
        as_vsum(keys_s, src, one, 3, n2);
    }
    if (m->cut > 0) {
        if ((err = as_shape_to(&r->ps, lead, lead, n, 0, m->cut, 3, 1.0, r->ex))) goto done;
        if ((err = as_shape_to(&r->ps, keys_s, keys_s, n, 0, m->cut, 3, 1.0, r->ex))) goto done;
        err = AS_ERR_NOMEM;
    }
    as_vfade(lead, n, at(r, A_END, .031), -.002, 0, 1);
    as_vfade(keys_s, n, at(r, A_END, .031), -.002, 0, 1);
    as_vaxpby(keys_s, 1, r->tails.lr, s->mix.end, n2);
    as_width(lead, n, m->width);
    as_width(keys_s, n, m->width);
    as_width(room, n, m->width);
    stems[AS_STEM_DRUMS] = kit;
    stems[AS_STEM_BASS] = bass;
    stems[AS_STEM_LEAD] = lead;
    stems[AS_STEM_STRINGS] = keys_s;
    stems[AS_STEM_REVERB] = room;
    kit = bass = lead = keys_s = room = NULL;
    /* 7. the sections' levels matched to the composed mix (all the base buses, the room included) */
    if (!(ref = (float *)malloc(sizeof(float) * (size_t)n2))) goto done;
    {
        static const apt MK[] = {{A_START, 0, 0}, {A_BAR1, -.25, 0}, {A_BAR2, 0, 0}, {A_ACT2, 0, 0}, {A_MID, 0, 0}, {A_ACT3, 0, 0},
                                 {A_END, 0, 0}, {A_END, .6, 0}, {A_END, 2.8, 0}};
        static const double one[AS_STEM_UI] = {1, 1, 1, 1, 1};
        const float *src[8];
        double gains[8], g8[8] = {1, 1, 1, 1, 1, 1, 1, 1};
        as_pt mk[9], curve[20];
        int ns = 0, q, nc = 0;
        base_room(r, tmp);
        src[0] = r->drum.lr, src[1] = r->fill.lr, src[2] = r->low.lr, src[3] = r->seq.lr;
        src[4] = r->rings.lr, src[5] = r->pad.lr, src[6] = r->choir.lr, src[7] = r->tails.lr;
        as_vsum(ref, src, g8, 8, n2);
        as_vaxpby(ref, 1, tmp, 1, n2);
        as_vsum(tmp, (const float *const *)stems, one, AS_STEM_UI, n2); /* the new mix */
        resolve(r, MK, 9, mk);
        mk[8].t = as_mind(mk[8].t, (double)n / AS_SR);
        for (q = 0; q < 8; q++) {
            long a = smp(mk[q].t), b = smp(mk[q + 1].t - (q < 7 ? .02 * r->t.k : 0));
            if (b > n) b = n;
            if (b <= a) {
                gains[q] = ns ? gains[ns - 1] : 1.0;
                continue;
            }
            gains[q] = as_clampd(sqrt(as_venergy(ref, a, b) / (as_venergy(tmp, a, b) + 1e-30)), .76, 1.29);
            ns = q + 1;
        }
        curve[nc].t = 0, curve[nc++].v = gains[0];
        for (q = 1; q < 8; q++) {
            curve[nc].t = mk[q].t - .137 * r->t.k, curve[nc++].v = gains[q - 1];
            curve[nc].t = mk[q].t + .019 * r->t.k, curve[nc++].v = gains[q];
        }
        for (q = 1; q < nc; q++)
            if (curve[q].t < curve[q - 1].t) curve[q].t = curve[q - 1].t;
        for (q = 0; q < AS_STEM_UI; q++) as_venv(stems[q], n, curve, nc);
    }
    err = AS_OK;
done:
    free(pulse);
    free(bass);
    free(drums);
    free(kit);
    free(rings);
    free(choir);
    free(strings);
    free(lead);
    free(keys_s);
    free(room);
    free(tmp);
    free(sp);
    free(ref);
    return err;
}

/* ------------------------------------------------------------------ sync verification */

/* the lag of the audio's transients against the reference's around pos. Beats (diff2 1): the
 * reference prototype's method, second differences of a 1500-sample window 3 ms after the grid
 * point, lags +-80. Keys (diff2 0): the waveform itself over the first 10 ms from the onset (no
 * room has answered yet) and lags +-40, under two periods of the click: its attack decides. */
static AS_NOINLINE int window_lag(const float *ref, const float *aud, long n, long pos, int diff2, double *corr) {
    const long W = diff2 ? 1500 : 480, L = diff2 ? 80 : 40;
    long p = pos + (diff2 ? 144 : 0), k, best = 0;
    double bz = -1e300, xx = 0, x[1500], y[1500 + 160];
    if (p - L - 2 < 0 || p + W + L + 2 > n) {
        *corr = 1;
        return 0;
    }
    for (k = 0; k < W; k++) {
        long i = p + k;
        double a0 = .5 * ((double)ref[2 * i] + ref[2 * i + 1]), a1 = .5 * ((double)ref[2 * (i + 1)] + ref[2 * (i + 1) + 1]),
               a2 = .5 * ((double)ref[2 * (i + 2)] + ref[2 * (i + 2) + 1]);
        x[k] = diff2 ? a2 - 2 * a1 + a0 : a0;
        xx += x[k] * x[k];
    }
    for (k = 0; k < W + 2 * L; k++) {
        long i = p - L + k;
        double a0 = .5 * ((double)aud[2 * i] + aud[2 * i + 1]), a1 = .5 * ((double)aud[2 * (i + 1)] + aud[2 * (i + 1) + 1]),
               a2 = .5 * ((double)aud[2 * (i + 2)] + aud[2 * (i + 2) + 1]);
        y[k] = diff2 ? a2 - 2 * a1 + a0 : a0;
    }
    for (k = 0; k <= 2 * L; k++) {
        double z = 0;
        long j;
        for (j = 0; j < W; j++) z += y[k + j] * x[j];
        if (z > bz) {
            bz = z;
            best = k;
        }
    }
    {
        double yy = 0;
        long j;
        for (j = 0; j < W; j++) yy += y[best + j] * y[best + j];
        *corr = (xx > 0 && yy > 0) ? bz / sqrt(xx * yy) : 1;
    }
    return (int)(best - L);
}

AS_COLD static void verify(R *r, const as_master_out *mb, const as_master_out *mu, as_sync_report *rep) {
    const float *bgm = mb->pcm, *ui = mu ? mu->pcm : NULL;
    const as_score *s = r->s;
    float *ref = (float *)malloc(sizeof(float) * (size_t)r->n * 2);
    int k, total = 8 * s->nbars;
    memset(rep, 0, sizeof *rep);
    rep->beat_min_corr = rep->key_min_corr = 1;
    rep->events_on_grid = 1;
    for (k = 0; k < total; k++)
        if (r->seq_pos[k] != smp(k * r->t.eighth)) rep->events_on_grid = 0;
    if (!ref) return;
    /* the dry rhythm: drums and the sequencer before any room or master */
    {
        const float *src[3];
        static const double one[3] = {1, 1, 1};
        src[0] = r->drum.lr, src[1] = r->seq.lr, src[2] = r->fill.lr;
        as_vsum(ref, src, one, 3, 2 * r->n);
    }
    for (k = 0; k <= total; k++) {
        double c;
        int lag = window_lag(ref, bgm, r->n, smp(k * r->t.eighth), 1, &c);
        rep->beats++;
        if ((lag < 0 ? -lag : lag) > rep->beat_max_lag) rep->beat_max_lag = lag < 0 ? -lag : lag;
        if (c < rep->beat_min_corr) rep->beat_min_corr = c;
    }
    if (ui && r->foley.lr) {
        int q;
        /* the cues alone: the UI master minus the music master at the UI master's final gain */
        {
            const float *src[2];
            double g[2];
            src[0] = ui, g[0] = 1;
            src[1] = bgm, g[1] = -as_db_to_gain(mu->gain_db - mb->gain_db);
            as_vsum(ref, src, g, 2, 2 * r->n);
        }
        const as_sfx_cue *cues = s->cues;
        int nc = s->ncues;
        double ts = 1.0;
        if (r->ui != AS_UI_CUSTOM) {
            nc = as_sfx_pack(r->ui, &cues);
            ts = r->t.k;
        }
        for (q = 0; q < nc; q++)
            if (cues[q].type == AS_CUE_KEYS)
                for (k = 0; k < (int)cues[q].a; k++) {
                    double c;
                    int lag = window_lag(r->foley.lr, ref, r->n, smp(cues[q].at * ts + k * cues[q].b * ts), 0, &c);
                    rep->keys++;
                    if ((lag < 0 ? -lag : lag) > rep->key_max_lag) rep->key_max_lag = lag < 0 ? -lag : lag;
                    if (c < rep->key_min_corr) rep->key_min_corr = c;
                }
    }
    free(ref);
}

/* ------------------------------------------------------------------ mixing and the master */

typedef struct vsum_ctx { float *dst; const float *src[AS_STEM_COUNT]; double g[AS_STEM_COUNT]; int m; } vsum_ctx;
static void vsum_span(void *c, long a, long b) {
    vsum_ctx *v = (vsum_ctx *)c;
    const float *src[AS_STEM_COUNT];
    int j;
    for (j = 0; j < v->m; j++) src[j] = v->src[j] + 2 * a;
    as_vsum(v->dst + 2 * a, src, v->g, v->m, 2 * (b - a));
}

AS_COLD static int mixsum(const float *const *stems, const double *gains, long n, float **out, const as_executor *ex) {
    static const double one[AS_STEM_COUNT] = {1, 1, 1, 1, 1, 1};
    vsum_ctx v;
    int k;
    float *x = (float *)malloc(sizeof(float) * (size_t)n * 2);
    if (!x) return AS_ERR_NOMEM;
    /* stems with a zero gain contribute nothing: skip them (the sum is then the same as without them) */
    v.dst = x;
    v.m = 0;
    for (k = 0; k < AS_STEM_COUNT; k++) {
        double g = gains ? gains[k] : one[k];
        if (stems[k] && g != 0) {
            v.src[v.m] = stems[k];
            v.g[v.m++] = g;
        }
    }
    par_frames(ex, n, vsum_span, &v);
    *out = x;
    return AS_OK;
}

/* the divided buses joined, frames [a, b) */
static void join_span(void *c, long a, long b) {
    R *r = (R *)c;
    long i;
    AS_NOUNROLL for (i = 2 * a; i < 2 * b; i++) {
        r->rings.lr[i] = (float)(r->rings.lr[i] + r->rings2.lr[i] * 1.0);
        r->pad.lr[i] = (float)(r->pad.lr[i] + r->pad2.lr[i] * 1.0);
        r->choir.lr[i] = (float)(r->choir.lr[i] + r->choir2.lr[i] * 1.0);
        r->choir.lr[i] = (float)(r->choir.lr[i] + r->choir3.lr[i] * 1.0);
    }
}

/* the composed mix's stems (the pulse voice as written), frames [a, b) */
typedef struct stems_ctx { const R *r; float **stems; } stems_ctx;
static void stems_span(void *c, long a, long b) {
    const R *r = ((stems_ctx *)c)->r;
    float **stems = ((stems_ctx *)c)->stems;
    long i;
    AS_NOUNROLL for (i = 2 * a; i < 2 * b; i++) {
        stems[AS_STEM_DRUMS][i] = r->drum.lr[i] + r->fill.lr[i];
        stems[AS_STEM_BASS][i] = r->low.lr[i];
        stems[AS_STEM_LEAD][i] = r->seq.lr[i];
        stems[AS_STEM_STRINGS][i] = (float)((double)r->rings.lr[i] + r->pad.lr[i] + r->choir.lr[i] + r->tails.lr[i]);
        stems[AS_STEM_REVERB][i] = (float)((double)r->hall.lr[i] + (r->hall2.lr ? r->hall2.lr[i] : 0) + r->climax.lr[i] + r->droom.lr[i] +
                                           (r->droom2.lr ? r->droom2.lr[i] : 0));
    }
}
static void stems_core(const R *r, float **stems) {
    stems_ctx c;
    c.r = r;
    c.stems = stems;
    par_frames(r->ex, r->n, stems_span, &c);
}
static void ui_span(void *c, long a, long b) {
    const R *r = ((stems_ctx *)c)->r;
    float *ui = ((stems_ctx *)c)->stems[AS_STEM_UI];
    long i;
    AS_NOUNROLL for (i = 2 * a; i < 2 * b; i++) ui[i] = (float)(.92 * r->foley.lr[i] + r->fair.lr[i]);
}
static void stem_ui(const R *r, float **stems) {
    stems_ctx c;
    c.r = r;
    c.stems = stems;
    par_frames(r->ex, r->n, ui_span, &c);
}

AS_COLD static void stem_levels(const R *r, float *const *stems, double db[AS_STEM_COUNT][6]) {
    double b[7];
    int k, q;
    b[0] = 0;
    b[1] = r->t.act2;
    b[2] = r->t.act3;
    b[3] = r->t.end;
    b[4] = r->t.end + .5 * r->t.bar;
    b[5] = (double)r->n / AS_SR;
    for (k = 0; k < AS_STEM_COUNT; k++)
        for (q = 0; q < 6; q++) {
            long a = q == 5 ? 0 : smp(b[q]), e = q == 5 ? r->n : smp(b[q + 1]), i;
            double ss = 0;
            if (e > r->n) e = r->n;
            if (!stems[k] || e <= a) {
                db[k][q] = -200;
                continue;
            }
            for (i = 2 * a; i < 2 * e; i++) ss += (double)stems[k][i] * stems[k][i];
            db[k][q] = 10 * as_log10(ss / (2.0 * (e - a)) + 1e-20);
        }
}

AS_COLD static void r_free(R *r) {
    as_bus *all[] = {&r->drum, &r->fill, &r->low, &r->seq, &r->rings, &r->rings2, &r->pad, &r->pad2, &r->choir, &r->choir2,
                     &r->choir3, &r->tails, &r->foley, &r->lead, &r->hall, &r->hall2, &r->climax, &r->droom, &r->droom2, &r->fair};
    unsigned i;
    for (i = 0; i < sizeof all / sizeof all[0]; i++) as_bus_free(all[i]);
    free(r->sting_bass);
    r->sting_bass = NULL;
    as_noise_bank_free(&r->nb);
    as_plans_free(&r->ps);
}

AS_COLD int as_render(const as_score *s, const as_render_opts *opt, as_result *res) {
    R r;
    as_render_opts o;
    float *stems[AS_STEM_COUNT];
    double t0 = as_now(), t1, t2;
    int err, k, split_hall, nj = 0, kinds[24];
    long ranges[24][2];
    if (!s || !res) return AS_ERR_ARG;
    memset(res, 0, sizeof *res);
    memset(stems, 0, sizeof stems);
    if (opt) o = *opt;
    else as_render_opts_init(&o);
    memset(&r, 0, sizeof r);
    r.s = s;
    as_score_timing(s, &r.t);
    r.n = r.t.frames;
    r.ex = o.exec;
    r.ui = o.ui >= 0 ? o.ui : s->ui;
    if (r.ui == AS_UI_CUSTOM && !s->ncues) r.ui = AS_UI_NONE;
    if (r.n <= 0 || r.t.length > AS_MAX_SECONDS + 1e-9) return AS_ERR_ARG;
    r.punchy = s->style == AS_STYLE_PUNCHY;
    r.kb = r.punchy ? 1.24 : 1.04;
    r.sdb = r.punchy ? 1.26 : 1.05;
    split_hall = r.t.length <= 90.0;
    err = as_plans_make(&r.ps, 12, 19);
    if (!err) err = as_noise_bank_make(&r.nb, &r.ps, s->seed ^ 0x6E6F697365ull, r.ex);
    {
        as_bus *need_all[] = {&r.drum, &r.fill, &r.low, &r.seq, &r.rings, &r.rings2, &r.pad, &r.pad2, &r.choir, &r.choir2,
                              &r.choir3, &r.tails};
        unsigned i;
        for (i = 0; !err && i < sizeof need_all / sizeof need_all[0]; i++) err = as_bus_alloc_raw(need_all[i], r.n);
    }
    if (!err && r.ui != AS_UI_NONE && (o.want_ui_mix || o.keep_stems)) err = as_bus_alloc_raw(&r.foley, r.n);
    if (!err && (s->voice != AS_VOICE_PULSE)) err = as_bus_alloc_raw(&r.lead, r.n);
    if (err) goto fail;
    /* phase A: the buses. Each task writes its own bus with its own random streams, so the
     * order of the tasks changes no sample; the longest usually go first (the choir, the
     * re-orchestrated lead, the fills, the pads, the glass), so that no thread waits on one
     * started last. */
    plan_splits(&r);
    kinds[nj++] = J_CHOIR1;
    kinds[nj++] = J_CHOIR2;
    if (r.lead.lr) kinds[nj++] = J_LEAD;
    kinds[nj++] = J_FILL;
    kinds[nj++] = J_PAD1;
    kinds[nj++] = J_RINGS1;
    kinds[nj++] = J_CHOIR3;
    kinds[nj++] = J_RINGS2;
    kinds[nj++] = J_PAD2;
    kinds[nj++] = J_SEQ;
    kinds[nj++] = J_TAILS;
    kinds[nj++] = J_LOW;
    kinds[nj++] = J_DRUMS;
    if (r.foley.lr) kinds[nj++] = J_FOLEY;
    if ((err = run_jobs(&r, kinds, NULL, nj))) goto fail;
    par_frames(r.ex, r.n, join_span, &r); /* rings += rings2, pad += pad2, choir += choir2 then choir3 */
    as_bus_free(&r.rings2);
    as_bus_free(&r.pad2);
    as_bus_free(&r.choir2);
    as_bus_free(&r.choir3);
    /* the cuts and ducks at the hard stop, in four ranges; then the sting's root */
    nj = 0;
    for (k = 0; k < 4; k++) {
        kinds[nj] = J_CUTS;
        ranges[nj][0] = r.n * k / 4;
        ranges[nj][1] = r.n * (k + 1) / 4;
        nj++;
    }
    if ((err = run_jobs(&r, kinds, (const long(*)[2])ranges, nj))) goto fail;
    as_put_mono(&r.low, r.sting_at, r.sting_bass, r.sting_len, r.sting_gain, 0);
    t1 = as_now();
    /* phase B: the rooms */
    if ((err = as_bus_alloc_raw(&r.hall, r.n)) || (err = as_bus_alloc_raw(&r.climax, r.n)) || (err = as_bus_alloc_raw(&r.droom, r.n))) goto fail;
    if (split_hall && ((err = as_bus_alloc_raw(&r.hall2, r.n)) || (err = as_bus_alloc_raw(&r.droom2, r.n)))) goto fail;
    if (r.foley.lr && (err = as_bus_alloc_raw(&r.fair, r.n))) goto fail;
    nj = 0;
    if (split_hall) {
        kinds[nj] = J_HALL1, ranges[nj][0] = 0, ranges[nj][1] = r.n / 2, nj++;
        kinds[nj] = J_HALL2, ranges[nj][0] = r.n / 2, ranges[nj][1] = r.n, nj++;
    } else {
        kinds[nj] = J_HALL1, ranges[nj][0] = 0, ranges[nj][1] = r.n, nj++;
    }
    kinds[nj] = J_CLIMAX, ranges[nj][0] = ranges[nj][1] = 0, nj++;
    /* droom2 sums into droom below; hall2 likewise */
    if (split_hall) {
        kinds[nj] = J_DROOM1, ranges[nj][0] = 0, ranges[nj][1] = r.n / 2, nj++;
        kinds[nj] = J_DROOM2, ranges[nj][0] = r.n / 2, ranges[nj][1] = r.n, nj++;
    } else {
        kinds[nj] = J_DROOM1, ranges[nj][0] = 0, ranges[nj][1] = r.n, nj++;
    }
    if (r.fair.lr) kinds[nj] = J_FAIR, ranges[nj][0] = ranges[nj][1] = 0, nj++;
    if ((err = run_jobs(&r, kinds, (const long(*)[2])ranges, nj))) goto fail;
    /* the stems */
    if (s->voice == AS_VOICE_PULSE && !s->mix_set) {
        for (k = 0; k < AS_STEM_REVERB + 1; k++)
            if (!(stems[k] = (float *)malloc(sizeof(float) * (size_t)r.n * 2))) {
                err = AS_ERR_NOMEM;
                goto fail;
            }
        stems_core(&r, stems);
    } else if ((err = orchestrate(&r, stems))) {
        goto fail;
    }
    if (r.foley.lr) {
        if (!(stems[AS_STEM_UI] = (float *)malloc(sizeof(float) * (size_t)r.n * 2))) {
            err = AS_ERR_NOMEM;
            goto fail;
        }
        stem_ui(&r, stems);
    }
    if (o.levels) stem_levels(&r, stems, res->stem_db);
    t2 = as_now();
    /* phase C: the masters */
    {
        as_master_plan mp;
        float *mix;
        double g_bgm[AS_STEM_COUNT] = {1, 1, 1, 1, 1, 0};
        master_plan(&r, &o, &mp);
        if ((err = mixsum((const float *const *)stems, g_bgm, r.n, &mix, r.ex))) goto fail;
        err = as_master_run(&r.ps, &mp, mix, r.n, &res->bgm, r.ex);
        free(mix);
        if (err) goto fail;
        if (o.want_ui_mix && stems[AS_STEM_UI]) {
            if ((err = mixsum((const float *const *)stems, NULL, r.n, &mix, r.ex))) goto fail;
            err = as_master_run(&r.ps, &mp, mix, r.n, &res->ui, r.ex);
            free(mix);
            if (err) goto fail;
        }
    }
    if (o.verify_sync) verify(&r, &res->bgm, res->ui.pcm ? &res->ui : NULL, &res->sync);
    res->frames = r.n;
    res->ms_synth = (t1 - t0) * 1000;
    res->ms_reverb = (t2 - t1) * 1000;
    res->ms_master = (as_now() - t2) * 1000;
    res->ms_total = (as_now() - t0) * 1000;
    if (o.keep_stems) memcpy(res->stems, stems, sizeof stems);
    else
        for (k = 0; k < AS_STEM_COUNT; k++) free(stems[k]);
    r_free(&r);
    return AS_OK;
fail:
    for (k = 0; k < AS_STEM_COUNT; k++) free(stems[k]);
    as_master_out_free(&res->bgm);
    as_master_out_free(&res->ui);
    r_free(&r);
    return err;
}

AS_COLD void as_result_free(as_result *r) {
    int k;
    if (!r) return;
    as_master_out_free(&r->bgm);
    as_master_out_free(&r->ui);
    for (k = 0; k < AS_STEM_COUNT; k++) {
        free(r->stems[k]);
        r->stems[k] = NULL;
    }
}

AS_COLD int as_remaster(const as_score *s, const float *const *stems, const double *gains, long frames, const as_render_opts *o,
                as_master_out *out) {
    R r;
    as_master_plan mp;
    float *mix;
    int err;
    if (!s || !stems || !out || frames <= 0) return AS_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.s = s;
    as_score_timing(s, &r.t);
    master_plan(&r, o, &mp);
    if ((err = as_plans_make(&r.ps, 12, 16))) return err;
    err = mixsum(stems, gains, frames, &mix, o ? o->exec : NULL);
    if (!err) {
        err = as_master_run(&r.ps, &mp, mix, frames, out, o ? o->exec : NULL);
        free(mix);
    }
    as_plans_free(&r.ps);
    return err;
}
