/*
 * as_studio.c - acuens-synth-studio: the engine at a 60 fps desk drawn by Acuens UI.
 *
 *   acuens-synth-studio [file.asynth] [--dark | --light] [--frames N]
 *   acuens-synth-studio --snapshot DIR [--scale S]   three PNG screens, no window
 *   acuens-synth-studio --selftest [file.asynth] | --version
 *   acuens-synth-studio --stress SECONDS [file.asynth]   the threads at full tilt, checked
 *                                                        (built with -DAS_STUDIO_STRESS only)
 *   acuens-synth-studio --probe-audio [CYCLES]           open and close the output
 *
 * The nine originals render in the background (all cores) as BGM and UI masters; the desk
 * plays them through a 14 ms crossfade, so a change of track, of the UI cues or of the mix
 * never jumps in time. Mute and solo master the selected track again from its stems, in the
 * background, at the full mix's final gain. Without an audio device (or without libasound on
 * Linux) the transport runs on the clock, silent: everything else works.
 *
 * Threads: the UI (frames), the worker (renders, mixes), the executor's, and the audio
 * device's (the callback). Masters are immutable views counted under one mutex; scores and
 * stems likewise; whatever a thread reads outside the lock it holds a reference to, and the
 * last release only queues the object for the reaper, so the audio callback never frees.
 *
 * MIT License. See LICENSE.
 */
#include "acuens_ui.h"
#include "aui_internal.h" /* the input state of Acuens UI 1.0.0 (deps.lock): buttons held, overlays */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acuens_synth.h"
#include "as_audio_plat.h"
#include "as_os.h"

#define NT 10       /* the nine originals and one score of your own */
#define XF 672      /* 14 ms crossfade */
#define PK 1200     /* columns of the overview */
#define NBIN 64     /* waterfall bins, 20 Hz - 20 kHz */
#define HIST 192    /* waterfall columns */
#define SCOPE 1920  /* 40 ms of oscilloscope */

enum { TS_PENDING, TS_RENDERING, TS_READY, TS_FAILED };
enum { SRC_BGM, SRC_UI, SRC_MIX };
static const char *const STEM_CN[AS_STEM_COUNT] = {"鼓组", "贝斯", "主奏", "弦乐合唱", "混响", "UI 音效"};
static const char *const TPL_NAMES[4] = {"OTP", "Beam", "Entropy", "UI"};
static const char *const ZONES[5] = {"全片", "开场+Logo 0–4s", "进鼓 7.5–12s", "高频按键 12–15s", "重锤+急停 16–23.2s"};
static const double ZONE_T[5][2] = {{0, -1}, {0, 4}, {7.5, 12}, {12, 15}, {16, -1}}; /* at 120 BPM; -1: the end */

/* A master as the desk shows and plays it: the samples, the overview's peaks and the meter
 * blocks. Immutable once published; each holder (a track's slot, the player's current and
 * crossfading sources, a frame being drawn, an export being written) owns one reference,
 * counted under S.mx. The last release only puts it on the reaper's list: the audio callback
 * never frees, and nothing is freed while anyone can still read it. */
typedef struct master_view master_view;
struct master_view {
    int refs;
    master_view *next;     /* on the reaper's list */
    float *pcm;
    long frames;
    float peaks[2 * PK];   /* min, max of the mono mix per column */
    float *ms, *tp;        /* 100 ms meter blocks */
    long nb;
    double lufs, true_peak, gain_db;
};

/* What the renders of a track need: its score, and the stems of its last render with stems
 * (written by the worker only). Counted like the views: a slot replaced while the worker
 * renders it keeps the old assets alive until the worker lets go. */
typedef struct assets assets;
struct assets {
    int refs;
    assets *next;
    as_score *score;
    float *stems[AS_STEM_COUNT];
};

typedef struct track {
    assets *as;
    unsigned gen;          /* bumped when the slot takes another score: a render of the old one is dropped */
    char code[8], title[96], sub[160], best[160];
    char series;
    int own_cues, ncues;   /* a score of your own with cue lines plays those, not a pack */
    int state, tpl;        /* tpl: the UI master's cue pack */
    long frames;           /* fixed by the score */
    double bpm, bar, end, length;
    int bars;
    master_view *m[3];     /* SRC_BGM, SRC_UI, SRC_MIX: one reference each */
    int mix_state;         /* 0 none, 2 ready for mix_done */
    unsigned mix_done;
} track;

struct studio {
    aui_ctx *ctx;
    as_os_mutex *mx;
    track tr[NT];
    int ntr, sel, dark, snapshot;
    /* the player: under mx (the audio thread reads it in its callback) */
    master_view *cur, *xcur;
    long frames, pos, xframes;
    int playing, xf, zone;
    long loop_a, loop_b;
    int ui_on, tpl;
    int mute[AS_STEM_COUNT], solo[AS_STEM_COUNT];
    /* the worker */
    as_os_thread *worker;
    int quit;              /* under mx */
    as_executor exec;
    as_os_pool pool;
    /* what the last release left, freed outside the lock (reap) */
    master_view *dead_views;
    assets *dead_assets;
    /* counters (under mx): the stress test reports them */
    long st_renders, st_remixes, st_dropped, st_reaped, st_callbacks;
    /* output */
    as_audio *audio;
    char audio_why[160];
    double clock_last;
    /* view: the UI thread's own */
    as_spectrum *spec;
    double band_db[AS_BANDS];
    float bins[NBIN];
    uint8_t heat_px[HIST * NBIN * 4];
    aui_image heat;
    long last_col_pos;
    int dragging;
    char status[1400];
    double status_t;
    int panel;             /* 0 none, 1 open, 2 export */
    char path_buf[1024];
    aui_input_state path_in;
    char **files;
    int nfiles, files_sel;
    const char *exe_dir;
    int stress_stop;       /* under mx */
};
/* the desk's state on the heap: a third of a megabyte of overviews and waterfall pixels that
 * should not sit in the program file */
static struct studio *g_studio;
#define S (*g_studio)

static double now(void) { return as_os_time(); }

AS_COLD static void say(const char *msg) {
    snprintf(S.status, sizeof S.status, "%s", msg);
    S.status_t = now();
}

/* ------------------------------------------------------------------ views, assets, the reaper */

/* a new view of a master (outside the lock: peaks and meter blocks take a while); takes pcm */
AS_COLD static master_view *view_new(float *pcm, long n, double lufs, double tp, double gain) {
    master_view *v;
    long c, i;
    if (!pcm) return NULL;
    v = (master_view *)calloc(1, sizeof *v);
    if (!v) {
        free(pcm);
        return NULL;
    }
    v->refs = 1;
    v->pcm = pcm;
    v->frames = n;
    v->lufs = lufs;
    v->true_peak = tp;
    v->gain_db = gain;
    for (c = 0; c < PK; c++) {
        long a = (long)((long long)n * c / PK), b = (long)((long long)n * (c + 1) / PK);
        float lo = 0, hi = 0;
        for (i = a; i < b; i++) {
            float s = .5f * (pcm[2 * i] + pcm[2 * i + 1]);
            if (s < lo) lo = s;
            if (s > hi) hi = s;
        }
        v->peaks[2 * c] = lo;
        v->peaks[2 * c + 1] = hi;
    }
    as_meter_blocks(pcm, n, &v->ms, &v->tp, &v->nb);
    return v;
}

/* under mx */
static master_view *view_retain(master_view *v) {
    if (v) v->refs++;
    return v;
}
static void view_release(master_view *v) {
    if (v && --v->refs == 0) {
        v->next = S.dead_views;
        S.dead_views = v;
    }
}
static assets *assets_retain(assets *a) {
    if (a) a->refs++;
    return a;
}
static void assets_release(assets *a) {
    if (a && --a->refs == 0) {
        a->next = S.dead_assets;
        S.dead_assets = a;
    }
}

/* outside mx (UI thread, worker, exit): frees what the last releases left */
static void reap(void) {
    master_view *v, *vn;
    assets *a, *an;
    long n = 0;
    int k;
    as_os_lock(S.mx);
    v = S.dead_views;
    a = S.dead_assets;
    S.dead_views = NULL;
    S.dead_assets = NULL;
    for (vn = v; vn; vn = vn->next) n++;
    for (an = a; an; an = an->next) n++;
    S.st_reaped += n;
    as_os_unlock(S.mx);
    for (; v; v = vn) {
        vn = v->next;
        free(v->pcm);
        free(v->ms);
        free(v->tp);
        free(v);
    }
    for (; a; a = an) {
        an = a->next;
        for (k = 0; k < AS_STEM_COUNT; k++) free(a->stems[k]);
        as_score_free(a->score);
        free(a);
    }
}

/* ------------------------------------------------------------------ tracks */

/* takes s (freed on failure); keeps the slot's generation counting */
AS_COLD static int track_init(track *t, as_score *s, const char *code, const char *title, const char *sub, const char *best, char series) {
    as_score_info info;
    unsigned gen = t->gen;
    assets *a = (assets *)calloc(1, sizeof *a);
    if (!a) {
        as_score_free(s);
        return -1;
    }
    a->refs = 1;
    a->score = s;
    memset(t, 0, sizeof *t);
    t->gen = gen + 1;
    t->as = a;
    snprintf(t->code, sizeof t->code, "%s", code);
    snprintf(t->title, sizeof t->title, "%s", title);
    snprintf(t->sub, sizeof t->sub, "%s", sub);
    snprintf(t->best, sizeof t->best, "%s", best);
    t->series = series;
    as_score_get_info(s, &info);
    t->bpm = info.bpm;
    t->bar = info.bar_seconds;
    t->end = info.end_time;
    t->length = info.length;
    t->bars = info.bars;
    t->frames = info.frames;
    t->ncues = info.cues;
    t->own_cues = series == 'C' && (info.cues > 0 || info.ui == AS_UI_CUSTOM);
    t->state = TS_PENDING;
    t->tpl = -1;
    return 0;
}

/* under mx: the slot gives up its views and assets */
AS_COLD static void track_clear(track *t) {
    int k;
    for (k = 0; k < 3; k++) {
        view_release(t->m[k]);
        t->m[k] = NULL;
    }
    assets_release(t->as);
    t->as = NULL;
}

static unsigned mix_key(void) {
    unsigned k = 0;
    int i;
    for (i = 0; i < AS_STEM_COUNT; i++) k |= (unsigned)S.mute[i] << i | (unsigned)S.solo[i] << (8 + i);
    return k | (unsigned)S.ui_on << 16;
}
static int mixer_neutral(void) {
    int i;
    for (i = 0; i < AS_STEM_COUNT; i++)
        if (S.mute[i] || S.solo[i]) return 0;
    return 1;
}
static void mix_gains(double *g) {
    int i, any = 0;
    for (i = 0; i < AS_STEM_COUNT; i++) any |= S.solo[i];
    for (i = 0; i < AS_STEM_COUNT; i++) g[i] = ((any && !S.solo[i]) || S.mute[i]) ? 0.0 : 1.0;
    if (!S.ui_on) g[AS_STEM_UI] = 0;
}

/* ------------------------------------------------------------------ the worker */

/* Renders track i (its BGM and UI masters, and its stems when asked). The score is used
 * through a reference taken under the lock: the slot may take another score meanwhile, and
 * then this render is dropped, not published. */
AS_COLD static void render_track(int i, int tpl, int stems) {
    track *t = &S.tr[i];
    as_render_opts o;
    as_result r;
    assets *a;
    unsigned gen;
    int err, own, k;
    master_view *vb = NULL, *vu = NULL;
    float *old[AS_STEM_COUNT];
    as_os_lock(S.mx);
    a = assets_retain(t->as);
    gen = t->gen;
    own = t->own_cues;
    as_os_unlock(S.mx);
    if (!a) return;
    as_render_opts_init(&o);
    o.ui = own ? AS_UI_CUSTOM : tpl + 1; /* a score of your own plays its own cues; else AS_UI_OTP .. AS_UI_UI */
    o.want_ui_mix = 1;
    o.keep_stems = stems;
    o.exec = &S.exec;
    err = as_render(a->score, &o, &r);
    if (!err) {
        vb = view_new(r.bgm.pcm, r.frames, r.bgm.lufs, r.bgm.true_peak, r.bgm.gain_db);
        vu = view_new(r.ui.pcm, r.frames, r.ui.lufs, r.ui.true_peak, r.ui.gain_db);
        r.bgm.pcm = r.ui.pcm = NULL; /* the views own them (or freed them) */
        if (!vb || !vu) err = AS_ERR_NOMEM;
    }
    for (k = 0; k < AS_STEM_COUNT; k++) old[k] = NULL;
    as_os_lock(S.mx);
    if (t->gen != gen) {
        S.st_dropped++; /* another score took the slot */
        view_release(vb);
        view_release(vu);
    } else if (err) {
        t->state = TS_FAILED;
        view_release(vb);
        view_release(vu);
    } else {
        view_release(t->m[SRC_BGM]);
        view_release(t->m[SRC_UI]);
        t->m[SRC_BGM] = vb;
        t->m[SRC_UI] = vu;
        t->tpl = tpl;
        t->state = TS_READY;
        S.st_renders++;
        if (stems)
            for (k = 0; k < AS_STEM_COUNT; k++) {
                old[k] = a->stems[k];
                a->stems[k] = r.stems[k];
                r.stems[k] = NULL;
            }
    }
    assets_release(a);
    as_os_unlock(S.mx);
    for (k = 0; k < AS_STEM_COUNT; k++) free(old[k]); /* only the worker reads stems */
    as_result_free(&r);                               /* what was not handed over */
    reap();
}

/* Masters track i again from its stems with the mixer's gains, at the full mix's final gain
 * (a muted stem leaves the rest where it was). */
AS_COLD static void remix_track(int i, unsigned key, const double *gains) {
    track *t = &S.tr[i];
    as_render_opts o;
    as_master_out m;
    assets *a;
    unsigned gen;
    long frames;
    double gain = 0;
    int err = AS_ERR_ARG;
    master_view *v = NULL;
    as_os_lock(S.mx);
    a = assets_retain(t->as);
    gen = t->gen;
    frames = t->frames;
    if (t->m[SRC_UI]) gain = t->m[SRC_UI]->gain_db;
    as_os_unlock(S.mx);
    if (a && a->stems[0]) {
        as_render_opts_init(&o);
        o.exec = &S.exec;
        o.fixed_gain = 1;
        o.gain_db = gain;
        err = as_remaster(a->score, (const float *const *)a->stems, gains, frames, &o, &m);
        if (!err && !(v = view_new(m.pcm, m.frames, m.lufs, m.true_peak, m.gain_db))) err = AS_ERR_NOMEM;
    }
    as_os_lock(S.mx);
    if (t->gen != gen) {
        S.st_dropped++;
        view_release(v);
    } else if (err) {
        t->mix_done = key; /* not again for this mix: the plain master plays */
        t->mix_state = 0;
    } else {
        view_release(t->m[SRC_MIX]);
        t->m[SRC_MIX] = v;
        t->mix_done = key;
        t->mix_state = 2;
        S.st_remixes++;
    }
    assets_release(a);
    as_os_unlock(S.mx);
    reap();
}

AS_COLD static void worker(void *arg) {
    (void)arg;
    for (;;) {
        int i, job = -1, kind = 0, tpl, sel;
        unsigned key = 0;
        double gains[AS_STEM_COUNT];
        as_os_lock(S.mx);
        if (S.quit) {
            as_os_unlock(S.mx);
            break;
        }
        tpl = S.tpl;
        sel = S.sel;
        /* the selected track first, then the others; then the cue pack; then the mix */
        for (i = 0; i < S.ntr && job < 0; i++) {
            int k = (sel + i) % S.ntr;
            if (S.tr[k].state == TS_PENDING) job = k, kind = 1;
        }
        for (i = 0; i < S.ntr && job < 0; i++) {
            int k = (sel + i) % S.ntr;
            if (S.tr[k].state == TS_READY && !S.tr[k].own_cues && S.tr[k].tpl != tpl) job = k, kind = 1;
        }
        if (job < 0 && S.tr[sel].state == TS_READY && !mixer_neutral() && S.tr[sel].mix_done != mix_key()) {
            job = sel;
            kind = S.tr[sel].as->stems[0] ? 2 : 3;
            key = mix_key();
            mix_gains(gains);
        }
        if (job >= 0 && kind == 1) S.tr[job].state = TS_RENDERING;
        as_os_unlock(S.mx);
        if (job < 0) {
            as_os_sleep_ms(15);
            continue;
        }
        if (kind == 1) render_track(job, tpl, job == sel && !mixer_neutral());
        else if (kind == 3) render_track(job, tpl, 1);
        else remix_track(job, key, gains);
    }
}

/* ------------------------------------------------------------------ the player */

/* under mx: what the selection wants to hear */
static master_view *wanted_view(const track *t) {
    if (!mixer_neutral() && t->mix_state == 2 && t->mix_done == mix_key() && t->m[SRC_MIX]) return t->m[SRC_MIX];
    if (S.ui_on && t->m[SRC_UI]) return t->m[SRC_UI];
    return t->m[SRC_BGM];
}

AS_COLD static void zone_bounds(const track *t, int z, long *a, long *b) {
    double k = t->bar / 2.0, x0 = ZONE_T[z][0] * k, x1 = ZONE_T[z][1] < 0 ? t->length : ZONE_T[z][1] * k;
    *a = (long)(x0 * AS_RATE);
    *b = (long)(x1 * AS_RATE);
    if (*b > t->frames) *b = t->frames;
    if (*a >= *b) *a = 0;
}

/* under mx: the crossfade's old source lets go */
AS_COLD static void drop_xfade(void) {
    S.xf = 0;
    view_release(S.xcur);
    S.xcur = NULL;
}

/* under mx: point the player at what the selection wants, crossfading if it changed */
AS_COLD static void retarget(void) {
    const track *t = &S.tr[S.sel];
    master_view *v = wanted_view(t);
    zone_bounds(t, S.zone, &S.loop_a, &S.loop_b);
    if (v != S.cur) {
        drop_xfade();
        if (S.cur) {
            S.xcur = S.cur; /* its reference moves over */
            S.xframes = S.frames;
            S.xf = XF;
        }
        S.cur = view_retain(v);
        S.frames = t->frames;
        if (S.pos >= S.frames) S.pos = S.frames ? S.frames - 1 : 0;
    }
}

/* the audio thread: reads the sources under the lock and never frees (a release here only
 * hands the view to the reaper) */
static void audio_cb(void *user, float *out, int n) {
    int k;
    (void)user;
    as_os_lock(S.mx);
    S.st_callbacks++;
    for (k = 0; k < n; k++) {
        float l = 0, r = 0;
        if (S.playing && S.cur && S.pos < S.frames) {
            const float *src = S.cur->pcm;
            l = src[2 * S.pos];
            r = src[2 * S.pos + 1];
            if (S.xf > 0) {
                float g = (float)S.xf / XF;
                if (S.xcur && S.pos < S.xframes) {
                    l = l * (1 - g) + S.xcur->pcm[2 * S.pos] * g;
                    r = r * (1 - g) + S.xcur->pcm[2 * S.pos + 1] * g;
                } else {
                    l *= 1 - g;
                    r *= 1 - g;
                }
                if (--S.xf == 0) drop_xfade();
            }
            if (++S.pos >= S.loop_b) {
                if (S.zone) S.pos = S.loop_a;
                else S.playing = 0;
            }
        }
        out[2 * k] = l;
        out[2 * k + 1] = r;
    }
    as_os_unlock(S.mx);
}

/* under mx; without a device the transport runs on the clock */
static void clock_advance(void) {
    double t = now();
    if (S.playing && !S.audio && !S.snapshot) {
        long adv = (long)((t - S.clock_last) * AS_RATE);
        S.pos += adv;
        if (S.pos >= S.loop_b) {
            if (S.zone && S.loop_b > S.loop_a) S.pos = S.loop_a + (S.pos - S.loop_b) % (S.loop_b - S.loop_a);
            else {
                S.pos = S.loop_b;
                S.playing = 0;
            }
        }
        drop_xfade();
    }
    S.clock_last = t;
}

/* under mx */
static long shown_pos(void) {
    long p = S.pos;
    if (S.audio && S.playing) p -= (long)(as_audio_latency(S.audio) * AS_RATE);
    return p < 0 ? 0 : p;
}

AS_COLD static void play_toggle(void) {
    as_os_lock(S.mx);
    if (!S.playing && S.pos >= S.loop_b - 1) S.pos = S.loop_a;
    if (!S.playing && (S.pos < S.loop_a || S.pos >= S.loop_b)) S.pos = S.loop_a;
    S.playing = !S.playing && S.cur != NULL;
    S.clock_last = now();
    as_os_unlock(S.mx);
}

AS_COLD static void select_track(int j) {
    as_os_lock(S.mx);
    S.sel = (j + S.ntr) % S.ntr;
    retarget();
    as_os_unlock(S.mx);
}

AS_COLD static void seek(long p) {
    as_os_lock(S.mx);
    if (p < 0) p = 0;
    if (p >= S.frames) p = S.frames ? S.frames - 1 : 0;
    S.pos = p;
    drop_xfade();
    as_os_unlock(S.mx);
}

/* a loop zone, from its tab or from keys 1 - 5: a jump, no crossfade */
AS_COLD static void set_zone(int z) {
    long a, b;
    as_os_lock(S.mx);
    S.zone = z;
    zone_bounds(&S.tr[S.sel], z, &a, &b);
    S.loop_a = a;
    S.loop_b = b;
    S.pos = a;
    drop_xfade();
    as_os_unlock(S.mx);
}

/* ------------------------------------------------------------------ files */

AS_COLD static void add_custom(as_score *s, const char *path) {
    as_score_info info;
    const char *base = path, *p;
    char title[96], sub[160];
    int ok;
    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    as_score_get_info(s, &info);
    snprintf(title, sizeof title, "%s", info.title);
    snprintf(sub, sizeof sub, "%s · %.3f BPM · %d 小节 · %s", info.key, info.bpm, info.bars, info.voice);
    as_os_lock(S.mx);
    if (S.ntr == NT) { /* the slot of your own score: the old one lets go (a render in flight keeps it alive) */
        track_clear(&S.tr[NT - 1]);
        S.ntr--;
    }
    ok = !track_init(&S.tr[S.ntr], s, "C1", title, sub, base, 'C');
    if (ok) {
        S.ntr++;
        S.sel = S.ntr - 1;
    } else if (S.sel >= S.ntr) {
        S.sel = 0;
    }
    retarget();
    as_os_unlock(S.mx);
    reap();
    if (!ok) say("内存不足，无法载入总谱");
}

AS_COLD static int load_path(const char *path) {
    char err[256], msg[400], *text;
    size_t len;
    as_score *s;
    if (as_os_read_file(path, 1u << 20, &text, &len)) {
        snprintf(msg, sizeof msg, "无法读取 %s", path);
        say(msg);
        return -1;
    }
    s = as_score_parse(text, len, err, sizeof err);
    free(text);
    if (!s) {
        snprintf(msg, sizeof msg, "总谱有误：%s", err);
        say(msg);
        return -1;
    }
    add_custom(s, path);
    snprintf(msg, sizeof msg, "已载入 %s，后台渲染中", path);
    say(msg);
    return 0;
}

AS_COLD static void export_wav(const char *path) {
    master_view *v;
    char msg[1200];
    size_t n;
    uint8_t *buf;
    double lufs;
    int ok = 0;
    as_os_lock(S.mx);
    v = view_retain(wanted_view(&S.tr[S.sel]));
    as_os_unlock(S.mx);
    if (!v) {
        say("这一轨还在渲染");
        return;
    }
    /* the view is ours until released: encoded and written outside the lock */
    lufs = v->lufs;
    n = as_encoded_size(v->frames, AS_FMT_WAV24);
    buf = (uint8_t *)malloc(n);
    if (buf && as_encode(v->pcm, v->frames, AS_RATE, AS_FMT_WAV24, buf) == n) ok = !as_os_write_file(path, buf, n);
    free(buf);
    as_os_lock(S.mx);
    view_release(v);
    as_os_unlock(S.mx);
    reap();
    if (ok) snprintf(msg, sizeof msg, "已导出 %s（24-bit · 48 kHz · %.2f LUFS）", path, lufs);
    else snprintf(msg, sizeof msg, "无法写入 %s", path);
    say(msg);
}

AS_COLD static void scan_files(void) {
    static const char *dirs[3] = {".", "presets", NULL};
    char *all[256];
    int n = 0, d, k;
    as_os_free_list(S.files, S.nfiles);
    S.files = NULL;
    S.nfiles = 0;
    for (d = 0; d < 3; d++) {
        char dir[1024], **names;
        int cnt;
        if (d == 2) {
            if (!S.exe_dir) break;
            snprintf(dir, sizeof dir, "%s/presets", S.exe_dir);
        } else {
            snprintf(dir, sizeof dir, "%s", dirs[d]);
        }
        if (as_os_list(dir, ".asynth", &names, &cnt)) continue;
        for (k = 0; k < cnt && n < 256; k++) {
            char *p = (char *)malloc(strlen(dir) + strlen(names[k]) + 2);
            if (!p) break;
            sprintf(p, "%s/%s", dir, names[k]);
            all[n++] = p;
        }
        as_os_free_list(names, cnt);
    }
    if (n) {
        S.files = (char **)malloc(sizeof(char *) * (size_t)n);
        if (S.files) {
            memcpy(S.files, all, sizeof(char *) * (size_t)n);
            S.nfiles = n;
        } else {
            for (k = 0; k < n; k++) free(all[k]);
        }
    }
    S.files_sel = 0;
}

AS_COLD static void open_panel(int kind) {
    S.panel = kind;
    memset(&S.path_in, 0, sizeof S.path_in);
    S.path_in.buf = S.path_buf;
    S.path_in.cap = sizeof S.path_buf;
    if (kind == 1) {
        scan_files();
        snprintf(S.path_buf, sizeof S.path_buf, "%s", S.nfiles ? S.files[0] : "presets/custom_demo.asynth");
    } else {
        const track *t = &S.tr[S.sel];
        char stem[128], *p;
        snprintf(stem, sizeof stem, "%s_%s", t->code, t->title);
        for (p = stem; *p; p++)
            if (*p == ' ' || *p == '/' || *p == '\\' || *p == ':') *p = '_';
        if (S.ui_on) snprintf(S.path_buf, sizeof S.path_buf, "%s_%s.wav", stem, t->own_cues ? "Custom" : TPL_NAMES[S.tpl]);
        else snprintf(S.path_buf, sizeof S.path_buf, "%s.wav", stem);
    }
    S.path_in.len = S.path_in.cursor = S.path_in.anchor = (int)strlen(S.path_buf);
}

/* ------------------------------------------------------------------ drawing helpers */

AS_COLD static aui_color series_color(const aui_theme *t, char s) {
    if (s == 'A') return t->green;
    if (s == 'B') return t->dark ? AUI_HEX(0x93ceff) : AUI_HEX(0x2f6f9f);
    return t->accent;
}

AS_COLD static aui_color lerp_c(aui_color a, aui_color b, float x) {
    int k;
    aui_color o = 0;
    if (x < 0) x = 0;
    if (x > 1) x = 1;
    for (k = 0; k < 4; k++) {
        int sh = 24 - 8 * k;
        float va = (float)((a >> sh) & 0xFF), vb = (float)((b >> sh) & 0xFF);
        o |= (aui_color)(int)(va + (vb - va) * x + .5f) << sh;
    }
    return o;
}

AS_COLD static void card(aui_ctx *ctx, aui_rect r) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_draw_rect(ctx, r, 8, t->canvas, t->line_soft, 1);
}

AS_COLD static void card_title(aui_ctx *ctx, aui_rect *r, const char *title, const char *right) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_rect h = aui_cut_top(r, 30);
    h = aui_inset(h, 14, 0);
    h.y += 4;
    aui_text_box(ctx, h, title, 13, t->ink2, 0);
    if (right) aui_text_box(ctx, h, right, 12, t->muted, AUI_TEXT_RIGHT | AUI_TEXT_MONO | AUI_TEXT_TNUM);
}

static int held(aui_ctx *ctx) { return ctx->down[AUI_MOUSE_LEFT]; }
static int pressed_in(aui_ctx *ctx, aui_rect r) { return !ctx->blocked && !ctx->menu_open && ctx->pressed[AUI_MOUSE_LEFT] && aui_mouse_in(ctx, r); }

/* ------------------------------------------------------------------ the title bar */

/* the title bar's line: the loudness of what plays (the mix when a stem is muted or soloed) */
AS_COLD static void topbar_text(char *buf, size_t cap, const track *tr, const master_view *v) {
    if (v) snprintf(buf, cap, "%s · %s · %.3f BPM · 48 kHz · %.1f LUFS", tr->code, tr->title, tr->bpm, v->lufs);
    else snprintf(buf, cap, "%s · %s · %.3f BPM · 48 kHz · 渲染中", tr->code, tr->title, tr->bpm);
}

AS_COLD static void topbar(aui_ctx *ctx, aui_rect bar, const master_view *v) {
    const aui_theme *t = aui_theme_get(ctx);
    const track *tr = &S.tr[S.sel];
    aui_rect r = bar, b;
    char info[256];
    aui_draw_rect(ctx, bar, 0, t->canvas, 0, 0);
    aui_window_drag_rect(ctx, bar);
    aui_window_controls(ctx, &r);
    aui_draw_line(ctx, bar.x, bar.y + bar.h - .5f, bar.x + bar.w, bar.y + bar.h - .5f, 1, t->line);
    r.x += 16;
    r.w -= 24;
    r = aui_inset(r, 0, 10);
    b = aui_cut_left(&r, aui_text_width(ctx, "Acuens", -1, 17, 0) + 4);
    aui_text_box(ctx, b, "Acuens", 17, t->ink, 0);
    b = aui_cut_left(&r, aui_text_width(ctx, "/ synth", -1, 17, 0) + 20);
    aui_text_box(ctx, b, "/ synth", 17, t->accent, 0);
    b = aui_cut_right(&r, 32);
    if (aui_icon_button(ctx, b, S.dark ? AUI_ICON_SUN : AUI_ICON_MOON, "theme", AUI_BTN_SUBTLE, 0, 0)) {
        S.dark = !S.dark;
        aui_theme_set_dark(ctx, S.dark);
    }
    aui_tooltip(ctx, b, S.dark ? "切换到暖纸浅色主题\tT" : "切换到墨黑深色主题\tT");
    aui_cut_right(&r, 8);
    b = aui_cut_right(&r, aui_button_width(ctx, "导出 WAV"));
    if (aui_button(ctx, b, "导出 WAV", AUI_BTN_SECONDARY, !v)) open_panel(2);
    aui_tooltip(ctx, b, "把正在试听的这一版写成 24-bit WAV\tCtrl+E");
    aui_cut_right(&r, 8);
    b = aui_cut_right(&r, aui_button_width(ctx, "打开 .asynth"));
    if (aui_button(ctx, b, "打开 .asynth", AUI_BTN_PRIMARY, 0)) open_panel(1);
    aui_tooltip(ctx, b, "载入一份 .asynth 纯文本总谱（也可直接拖进窗口）\tCtrl+O");
    aui_cut_right(&r, 16);
    topbar_text(info, sizeof info, tr, v);
    aui_text_box(ctx, r, info, 13, t->muted, AUI_TEXT_TNUM | AUI_TEXT_ELLIPSIS);
}

/* ------------------------------------------------------------------ the shelf */

AS_COLD static void shelf(aui_ctx *ctx, aui_rect r, const int *state) {
    const aui_theme *t = aui_theme_get(ctx);
    int i;
    char last = 0;
    card(ctx, r);
    r = aui_inset(r, 10, 8);
    for (i = 0; i < S.ntr; i++) {
        track *tr = &S.tr[i];
        aui_rect it, b;
        aui_color sc = series_color(t, tr->series);
        char id[24];
        if (tr->series != last) {
            aui_rect h = aui_cut_top(&r, 30);
            const char *head = tr->series == 'A' ? "A 系列 · Obsidian（A 小调 Dorian）" : tr->series == 'B' ? "B 系列 · Glassline（C 小调）" : "自定义总谱";
            h.y += 6;
            aui_text_box(ctx, h, head, 12, sc, 0);
            last = tr->series;
        }
        it = aui_cut_top(&r, 56);
        it.h -= 4;
        snprintf(id, sizeof id, "##trk%d", i);
        if (i == S.sel) aui_draw_rect(ctx, it, 7, lerp_c(t->canvas, sc, t->dark ? .13f : .09f), sc, 1);
        if (aui_button(ctx, it, id, AUI_BTN_SUBTLE, 0)) select_track(i);
        if (!ctx->blocked && !ctx->menu_open && ctx->pressed[AUI_MOUSE_RIGHT] && aui_mouse_in(ctx, it)) {
            static const aui_menu_item items[] = {{1, "试听这一轨", 0}, {2, "导出 WAV…\tCtrl+E", 0}, {0, "", AUI_MENU_SEPARATOR},
                                                  {3, "重新渲染这一轨", 0}};
            select_track(i);
            aui_popup_menu(ctx, items, 4);
        }
        b = aui_inset(it, 10, 9);
        {
            aui_rect badge = aui_cut_left(&b, 34);
            badge.h = 26;
            badge.y += 4;
            aui_draw_rect(ctx, badge, 6, i == S.sel ? sc : t->tag, 0, 0);
            aui_text_box(ctx, badge, tr->code, 13, i == S.sel ? t->canvas : sc, AUI_TEXT_CENTER | AUI_TEXT_MONO);
        }
        aui_cut_left(&b, 10);
        {
            aui_rect l1 = aui_cut_top(&b, 19), l2 = b;
            const char *st = state[i] == TS_READY ? NULL : state[i] == TS_RENDERING ? "渲染中…" : state[i] == TS_FAILED ? "失败" : "排队";
            aui_text_box(ctx, l1, tr->title, 14, i == S.sel ? sc : t->ink, AUI_TEXT_ELLIPSIS);
            if (st) {
                aui_rect sr = aui_cut_right(&l1, 60);
                aui_text_box(ctx, sr, st, 11, t->muted, AUI_TEXT_RIGHT);
            }
            aui_text_box(ctx, l2, tr->sub, 12, t->muted, AUI_TEXT_ELLIPSIS);
        }
        aui_tooltip(ctx, it, tr->best);
        if (r.h < 40) break;
    }
}

/* ------------------------------------------------------------------ the visuals */

AS_COLD static void scope(aui_ctx *ctx, aui_rect r, const float *src, long frames, long pos) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_vec2 lp[322], rp[322], area[644];
    int k, n = 320;
    float mid = r.y + r.h * .5f, amp = r.h * .46f;
    aui_color cl = t->accent, cr = series_color(t, S.tr[S.sel].series);
    aui_draw_line(ctx, r.x, mid, r.x + r.w, mid, 1, t->line_soft);
    if (!src) return;
    for (k = 0; k < n; k++) {
        long i = pos - SCOPE + (long)k * SCOPE / n;
        float l = (i >= 0 && i < frames) ? src[2 * i] : 0, rr = (i >= 0 && i < frames) ? src[2 * i + 1] : 0;
        float x = r.x + r.w * (float)k / (n - 1);
        lp[k].x = rp[k].x = x;
        lp[k].y = mid - l * amp;
        rp[k].y = mid - rr * amp;
    }
    for (k = 0; k < n; k++) {
        area[k] = lp[k];
        area[2 * n - 1 - k].x = lp[k].x;
        area[2 * n - 1 - k].y = mid;
    }
    aui_draw_path(ctx, area, 2 * n, 0, AUI_ALPHA(cl, 46), AUI_PATH_FILL | AUI_PATH_CLOSED);
    aui_draw_path(ctx, lp, n, 1.6f, cl, AUI_PATH_STROKE);
    aui_draw_path(ctx, rp, n, 1.3f, AUI_ALPHA(cr, 220), AUI_PATH_STROKE);
}

AS_COLD static void heat_color(const aui_theme *t, float db, uint8_t *px) {
    float x = (db + 92.0f) / 78.0f;
    aui_color c, base = t->canvas, mid = series_color(t, S.tr[S.sel].series), hot = t->accent;
    if (x < 0) x = 0;
    if (x > 1) x = 1;
    if (x < .45f) c = lerp_c(base, mid, x / .45f);
    else if (x < .8f) c = lerp_c(mid, hot, (x - .45f) / .35f);
    else c = lerp_c(hot, t->dark ? AUI_HEX(0xfff3e0) : AUI_HEX(0x3a1a05), (x - .8f) / .2f);
    px[0] = (uint8_t)(c >> 24);
    px[1] = (uint8_t)(c >> 16);
    px[2] = (uint8_t)(c >> 8);
    px[3] = 255;
}

/* one new column of the waterfall at its right edge */
AS_COLD static void heat_push(const aui_theme *t) {
    int y, x;
    for (y = 0; y < NBIN; y++) {
        uint8_t *row = S.heat_px + (size_t)y * HIST * 4;
        memmove(row, row + 4, (HIST - 1) * 4);
        for (x = 0; x < 1; x++) heat_color(t, S.bins[NBIN - 1 - y], row + (HIST - 1) * 4);
    }
    S.heat.gen++;
}

AS_COLD static void spectrum(aui_ctx *ctx, aui_rect r) {
    static const char *const names[AS_BANDS] = {"20–90", "90–250", "250–700", "0.7–2.5k", "2.5–8k", "8–20k"};
    const aui_theme *t = aui_theme_get(ctx);
    aui_rect bars = aui_cut_left(&r, r.w * .38f), b;
    int k;
    float bw = (bars.w - 10) / AS_BANDS;
    for (k = 0; k < AS_BANDS; k++) {
        float v = (float)((S.band_db[k] + 80.0) / 74.0), h;
        aui_rect col, lab;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        col.x = bars.x + k * bw + 4;
        col.w = bw - 8;
        col.y = bars.y + 4;
        col.h = bars.h - 26;
        aui_draw_rect(ctx, col, 4, t->tag, 0, 0);
        h = col.h * v;
        b = col;
        b.y = col.y + col.h - h;
        b.h = h;
        aui_draw_rect(ctx, b, 4, lerp_c(series_color(t, S.tr[S.sel].series), t->accent, v), 0, 0);
        lab = col;
        lab.y = col.y + col.h + 4;
        lab.h = 16;
        aui_text_box(ctx, lab, names[k], 10, t->muted, AUI_TEXT_CENTER | AUI_TEXT_MONO);
    }
    aui_cut_left(&r, 10);
    S.heat.pixels = S.heat_px;
    S.heat.w = HIST;
    S.heat.h = NBIN;
    S.heat.stride = HIST * 4;
    {
        aui_rect src;
        src.x = src.y = 0;
        src.w = HIST;
        src.h = NBIN;
        r.h -= 22;
        aui_draw_image(ctx, r, src, &S.heat, AUI_FILTER_BILINEAR, 6, 0xFFFFFFFFu, 0);
        b = r;
        b.y = r.y + r.h + 4;
        b.h = 16;
        aui_text_box(ctx, b, "20 Hz", 10, t->muted, AUI_TEXT_MONO);
        aui_text_box(ctx, b, "瀑布热力图 · 最近 3.2 秒 →", 10, t->muted, AUI_TEXT_RIGHT);
    }
}

AS_COLD static void overview(aui_ctx *ctx, aui_rect r, const master_view *v, const track *tr, long pos) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_color sc = series_color(t, tr->series);
    int c, b;
    float mid = r.y + r.h * .5f;
    long za, zb;
    zone_bounds(tr, S.zone, &za, &zb);
    if (S.zone && tr->frames) {
        aui_rect z = r;
        z.x = r.x + r.w * (float)za / tr->frames;
        z.w = r.w * (float)(zb - za) / tr->frames;
        aui_draw_rect(ctx, z, 4, AUI_ALPHA(t->accent, t->dark ? 34 : 26), 0, 0);
    }
    if (v) {
        float colw = r.w / PK;
        for (c = 0; c < PK; c += 2) {
            float lo = v->peaks[2 * c], hi = v->peaks[2 * c + 1], x = r.x + c * colw;
            aui_rect bar;
            if (c + 1 < PK) {
                lo = lo < v->peaks[2 * c + 2] ? lo : v->peaks[2 * c + 2];
                hi = hi > v->peaks[2 * c + 3] ? hi : v->peaks[2 * c + 3];
            }
            bar.x = x;
            bar.w = colw * 2 * .78f;
            bar.y = mid - hi * r.h * .55f;
            bar.h = (hi - lo) * r.h * .55f + 1;
            aui_draw_rect(ctx, bar, 0, (long)c * tr->frames / PK < pos ? sc : (t->dark ? AUI_HEX(0x3d474e) : AUI_HEX(0xc9c2b4)), 0, 0);
        }
    }
    /* the bar lines: every bar, the hard stop included (11 for the originals) */
    for (b = 0; b <= tr->bars; b++) {
        double ts = b * tr->bar;
        float x = r.x + r.w * (float)(ts / tr->length);
        char lab[16];
        aui_rect lr;
        aui_draw_line(ctx, x, r.y, x, r.y + r.h, 1, AUI_ALPHA(t->ink2, b == tr->bars ? 150 : 60));
        snprintf(lab, sizeof lab, "%g", ts);
        lr.x = x + 3;
        lr.y = r.y;
        lr.w = 40;
        lr.h = 14;
        aui_text_box(ctx, lr, lab, 10, t->muted, AUI_TEXT_MONO);
    }
    if (tr->frames) {
        float x = r.x + r.w * (float)pos / tr->frames;
        aui_draw_rect(ctx, (aui_rect){x - 1, r.y - 3, 2.5f, r.h + 6}, 1, t->ink, 0, 0);
    }
}

/* ------------------------------------------------------------------ the transport and the mixer */

AS_COLD static void meters(aui_ctx *ctx, aui_rect r, const master_view *v, long pos) {
    const aui_theme *t = aui_theme_get(ctx);
    double mom = -70, st = -70, tp = -70, lim[3];
    const char *lab[3] = {"M", "S", "TP"};
    char txt[64];
    int k;
    if (v && v->ms && v->nb) {
        long b = pos / (AS_RATE / 10), i, n;
        double s4 = 0, s30 = 0, pk = 0;
        if (b >= v->nb) b = v->nb - 1;
        for (i = b, n = 0; i >= 0 && n < 4; i--, n++) s4 += v->ms[i];
        mom = as_power_db(s4 / (n ? n : 1));
        for (i = b, n = 0; i >= 0 && n < 30; i--, n++) {
            s30 += v->ms[i];
            if (v->tp[i] > pk) pk = v->tp[i];
        }
        st = as_power_db(s30 / (n ? n : 1));
        tp = pk > 0 ? 20.0 * (double)log10f((float)pk) : -70;
    }
    lim[0] = mom;
    lim[1] = st;
    lim[2] = tp;
    for (k = 0; k < 3; k++) {
        aui_rect row = aui_cut_top(&r, 18), l = aui_cut_left(&row, 22), num = aui_cut_right(&row, 74), bar = row;
        float x = (float)((lim[k] + (k == 2 ? 30.0 : 40.0)) / (k == 2 ? 30.0 : 40.0));
        aui_color c = k == 2 ? (lim[k] > -1.0 ? t->red : t->green) : (lim[k] > -9 ? t->accent : series_color(t, S.tr[S.sel].series));
        aui_text_box(ctx, l, lab[k], 11, t->muted, AUI_TEXT_MONO);
        bar = aui_inset(bar, 0, 5);
        aui_draw_rect(ctx, bar, 3, t->tag, 0, 0);
        if (x > 0) {
            aui_rect f = bar;
            f.w = bar.w * (x > 1 ? 1 : x);
            aui_draw_rect(ctx, f, 3, c, 0, 0);
        }
        if (k == 2) snprintf(txt, sizeof txt, "%6.1f dBTP", lim[k]);
        else snprintf(txt, sizeof txt, "%6.1f LUFS", lim[k]);
        aui_text_box(ctx, num, txt, 11, t->ink2, AUI_TEXT_RIGHT | AUI_TEXT_MONO | AUI_TEXT_TNUM);
    }
}

AS_COLD static void transport(aui_ctx *ctx, aui_rect r, const master_view *v, int playing, int has_src, long pos) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_rect row1 = aui_cut_top(&r, 44), row2 = r, b;
    char txt[96];
    int k, tpl = S.tpl;
    const track *tr = &S.tr[S.sel];
    /* row 1: play, back to the start, tracks, time, UI cues and their pack */
    b = aui_cut_left(&row1, 40);
    if (aui_icon_button(ctx, b, playing ? AUI_ICON_PAUSE : AUI_ICON_PLAY, "play", AUI_BTN_PRIMARY, !has_src, 0)) play_toggle();
    aui_tooltip(ctx, b, playing ? "暂停\tSpace" : "播放\tSpace");
    aui_cut_left(&row1, 6);
    b = aui_cut_left(&row1, 36);
    if (aui_icon_button(ctx, b, AUI_ICON_ROTATE_LEFT, "rewind", AUI_BTN_SUBTLE, 0, 0)) seek(S.loop_a);
    aui_tooltip(ctx, b, "从头\tHome");
    b = aui_cut_left(&row1, 36);
    if (aui_icon_button(ctx, b, AUI_ICON_CHEVRON_LEFT, "prev", AUI_BTN_SUBTLE, 0, 0)) select_track(S.sel - 1);
    aui_tooltip(ctx, b, "上一轨（14 ms 交叉淡化，进度不跳）\t←");
    b = aui_cut_left(&row1, 36);
    if (aui_icon_button(ctx, b, AUI_ICON_CHEVRON_RIGHT, "next", AUI_BTN_SUBTLE, 0, 0)) select_track(S.sel + 1);
    aui_tooltip(ctx, b, "下一轨\t→");
    aui_cut_left(&row1, 10);
    b = aui_cut_left(&row1, 120);
    snprintf(txt, sizeof txt, "%05.2f / %05.2f", (double)pos / AS_RATE, tr->length);
    aui_text_box(ctx, b, txt, 14, t->ink, AUI_TEXT_MONO | AUI_TEXT_TNUM);
    b = aui_cut_left(&row1, 172);
    if (aui_button(ctx, b, S.ui_on ? "UI 音效：开##uitoggle" : "UI 音效：关（纯 BGM）##uitoggle", S.ui_on ? AUI_BTN_PRIMARY : AUI_BTN_SECONDARY, 0)) {
        as_os_lock(S.mx);
        S.ui_on = !S.ui_on;
        retarget();
        as_os_unlock(S.mx);
    }
    aui_tooltip(ctx, b, "开关入调交互音效（同一时间轴无缝切换）\tS");
    aui_cut_left(&row1, 10);
    b = aui_cut_left(&row1, aui_tabs_width(ctx, TPL_NAMES, 4));
    b = aui_inset(b, 0, 4);
    if (aui_tabs(ctx, b, TPL_NAMES, 4, &tpl)) {
        as_os_lock(S.mx);
        S.tpl = tpl;
        as_os_unlock(S.mx);
        say("UI 音效模板已切换，后台为 9 轨重渲染");
    }
    aui_tooltip(ctx, b, "UI 音效模板：otp / beam / entropy / ui 的卡点音效表");
    if (tr->own_cues) {
        /* a score of your own with cue lines plays its own cues, whatever the pack */
        char tag[64];
        aui_cut_left(&row1, 10);
        b = aui_cut_left(&row1, 170);
        b = aui_inset(b, 0, 8);
        snprintf(tag, sizeof tag, "Custom · 谱面自带 %d 个卡点", tr->ncues);
        aui_draw_rect(ctx, b, 6, AUI_ALPHA(t->accent, t->dark ? 40 : 30), t->accent, 1);
        aui_text_box(ctx, b, tag, 12, t->accent, AUI_TEXT_CENTER | AUI_TEXT_ELLIPSIS);
        aui_tooltip(ctx, b, "这份总谱用自己的 cue 行：模板只作用于 9 首原创");
    }
    b = aui_cut_right(&row1, 300);
    if (S.status[0] && now() - S.status_t < 6) aui_text_box(ctx, b, S.status, 12, t->accent, AUI_TEXT_RIGHT | AUI_TEXT_ELLIPSIS);
    else if (!S.audio) aui_text_box(ctx, b, "无音频输出 · 静音浏览模式", 12, t->muted, AUI_TEXT_RIGHT | AUI_TEXT_ELLIPSIS);
    /* row 2: mute and solo of each stem, then the meters */
    {
        aui_rect m = aui_cut_right(&row2, 300);
        meters(ctx, aui_inset(m, 6, 0), v, pos);
    }
    for (k = 0; k < AS_STEM_COUNT; k++) {
        aui_rect cell = aui_cut_left(&row2, (row2.w + 0) / (AS_STEM_COUNT - k)), lb, bm, bs;
        char id[24];
        cell = aui_inset(cell, 4, 4);
        aui_draw_rect(ctx, cell, 6, t->tag, t->line_soft, 1);
        bs = aui_cut_right(&cell, 28);
        bm = aui_cut_right(&cell, 28);
        lb = aui_inset(cell, 8, 0);
        aui_text_box(ctx, lb, STEM_CN[k], 12, S.mute[k] ? t->muted : t->ink2, AUI_TEXT_ELLIPSIS);
        bm = aui_inset(bm, 2, 5);
        bs = aui_inset(bs, 2, 5);
        snprintf(id, sizeof id, "##m%d", k);
        if (S.mute[k]) aui_draw_rect(ctx, bm, 5, AUI_ALPHA(t->red, 70), 0, 0);
        aui_text_box(ctx, bm, "M", 12, S.mute[k] ? t->red : t->muted, AUI_TEXT_CENTER | AUI_TEXT_MONO);
        if (aui_button(ctx, bm, id, AUI_BTN_SUBTLE, 0)) {
            as_os_lock(S.mx);
            S.mute[k] = !S.mute[k];
            as_os_unlock(S.mx);
        }
        aui_tooltip(ctx, bm, "静音这一组（后台重混，保持整体增益）");
        snprintf(id, sizeof id, "##s%d", k);
        if (S.solo[k]) aui_draw_rect(ctx, bs, 5, AUI_ALPHA(t->green, 80), 0, 0);
        aui_text_box(ctx, bs, "S", 12, S.solo[k] ? t->green : t->muted, AUI_TEXT_CENTER | AUI_TEXT_MONO);
        if (aui_button(ctx, bs, id, AUI_BTN_SUBTLE, 0)) {
            as_os_lock(S.mx);
            S.solo[k] = !S.solo[k];
            as_os_unlock(S.mx);
        }
        aui_tooltip(ctx, bs, "独奏这一组");
    }
}

/* ------------------------------------------------------------------ panels */

AS_COLD static void panel(aui_ctx *ctx, aui_vec2 size) {
    const aui_theme *t = aui_theme_get(ctx);
    aui_rect bg, c, b;
    int k, res;
    bg.x = bg.y = 0;
    bg.w = size.x;
    bg.h = size.y;
    aui_draw_rect(ctx, bg, 0, AUI_ALPHA(t->dark ? AUI_HEX(0x000000) : t->ink, 110), 0, 0);
    c.w = 640;
    c.h = S.panel == 1 ? 420 : 200;
    c.x = (size.x - c.w) * .5f;
    c.y = (size.y - c.h) * .5f;
    aui_draw_rect(ctx, c, 10, t->canvas, t->line, 1);
    c = aui_inset(c, 20, 16);
    b = aui_cut_top(&c, 28);
    aui_text_box(ctx, b, S.panel == 1 ? "打开 .asynth 总谱" : "导出 WAV（24-bit · 48 kHz）", 16, t->ink, 0);
    aui_cut_top(&c, 8);
    b = aui_cut_top(&c, 34);
    res = aui_input(ctx, b, &S.path_in, S.panel == 1 ? "总谱路径" : "输出路径");
    aui_cut_top(&c, 10);
    if (S.panel == 1) {
        aui_rect list = aui_cut_top(&c, c.h - 46);
        aui_text_box(ctx, aui_cut_top(&list, 20), "当前目录与 presets/ 下的总谱：", 12, t->muted, 0);
        for (k = 0; k < S.nfiles && list.h >= 28; k++) {
            aui_rect it = aui_cut_top(&list, 28);
            char id[1100];
            snprintf(id, sizeof id, "%s##f%d", S.files[k], k);
            if (aui_button(ctx, it, id, k == S.files_sel ? AUI_BTN_SECONDARY : AUI_BTN_SUBTLE, 0)) {
                S.files_sel = k;
                snprintf(S.path_buf, sizeof S.path_buf, "%s", S.files[k]);
                S.path_in.len = S.path_in.cursor = S.path_in.anchor = (int)strlen(S.path_buf);
            }
        }
        if (!S.nfiles) aui_text_box(ctx, aui_cut_top(&list, 24), "（没有找到；输入路径，或把文件拖进窗口）", 12, t->muted, 0);
    } else {
        char line[200];
        snprintf(line, sizeof line, "%s · %s", S.tr[S.sel].code, S.ui_on ? "含 UI 音效" : "纯 BGM");
        aui_text_box(ctx, aui_cut_top(&c, 24), line, 13, t->muted, 0);
    }
    b = aui_cut_bottom(&c, 34);
    {
        aui_rect ok = aui_cut_right(&b, 96), cancel;
        aui_cut_right(&b, 8);
        cancel = aui_cut_right(&b, 96);
        if (aui_button(ctx, ok, S.panel == 1 ? "打开" : "导出", AUI_BTN_PRIMARY, S.path_in.len == 0) || (res & AUI_INPUT_SUBMIT)) {
            S.path_buf[S.path_in.len] = 0;
            if (S.panel == 1) load_path(S.path_buf);
            else export_wav(S.path_buf);
            S.panel = 0;
        }
        if (aui_button(ctx, cancel, "取消", AUI_BTN_SECONDARY, 0) || aui_key_pressed(ctx, AUI_KEY_ESCAPE, 0)) S.panel = 0;
        if (!S.panel) aui_request_frame(ctx, 0); /* the desk behind it was drawn blocked */
    }
}

/* ------------------------------------------------------------------ the frame */

/* The frame takes, under the lock, one reference to the source playing and one to the view
 * the selection wants, and a copy of everything the audio thread or the worker may change
 * (the position, playing, each track's state); it draws from those alone, outside the lock,
 * and lets the references go at the end. */
static void frame(aui_ctx *ctx, void *user) {
    const aui_theme *t;
    aui_vec2 size = aui_size(ctx);
    aui_rect all, bar, body, left, mid, bottom, c, w;
    const track *tr;
    master_view *v, *cur;
    long pos;
    int k, busy = 0, cmd, acted, playing, ready = 0, st[NT];
    const char *const *dropped;
    (void)user;
    t = aui_theme_get(ctx);
    as_os_lock(S.mx);
    retarget();
    clock_advance();
    cur = view_retain(S.cur);
    pos = shown_pos();
    playing = S.playing;
    for (k = 0; k < S.ntr; k++) {
        st[k] = S.tr[k].state;
        busy |= st[k] != TS_READY;
        ready += st[k] == TS_READY;
    }
    busy |= !mixer_neutral() && S.tr[S.sel].mix_done != mix_key();
    tr = &S.tr[S.sel];
    v = view_retain(wanted_view(tr));
    as_os_unlock(S.mx);
    /* the live analysis: spectrum, a waterfall column per frame while playing */
    if (cur) {
        as_spectrum_run(S.spec, cur->pcm, cur->frames, pos, S.band_db, S.bins, NBIN);
        if (playing || S.last_col_pos < 0) {
            heat_push(t);
            S.last_col_pos = pos;
        }
    }
    all.x = all.y = 0;
    all.w = size.x;
    all.h = size.y;
    aui_draw_rect(ctx, all, 0, t->page, 0, 0);
    bar = aui_cut_top(&all, 52);
    body = aui_inset(all, 14, 12);
    if (S.panel) ctx->blocked = 1;
    topbar(ctx, bar, v);
    if (busy) {
        /* background work: the share of tracks ready, and a sweep that moves every frame */
        aui_rect p = bar, q;
        float sw = 160, x;
        p.y = bar.y + bar.h - 2;
        p.h = 2;
        aui_draw_rect(ctx, p, 0, t->line_soft, 0, 0);
        q = p;
        q.w = p.w * (float)ready / (float)(S.ntr ? S.ntr : 1);
        aui_draw_rect(ctx, q, 0, AUI_ALPHA(t->accent, 150), 0, 0);
        /* integer arithmetic: glibc 2.38 versioned fmod anew, past the GLIBC_2.34 gate */
        x = (float)((long long)(now() * 520.0) % ((long long)(p.w + sw) + 1)) - sw;
        q.x = p.x + (x < 0 ? 0 : x);
        q.w = (x < 0 ? sw + x : sw);
        if (q.x + q.w > p.x + p.w) q.w = p.x + p.w - q.x;
        if (q.w > 0) aui_draw_rect(ctx, q, 0, t->accent, 0, 0);
    }
    bottom = aui_cut_bottom(&body, 104);
    aui_cut_bottom(&body, 10);
    left = aui_cut_left(&body, 316);
    aui_cut_left(&body, 12);
    mid = body;
    shelf(ctx, left, st);
    /* the oscilloscope */
    c = aui_cut_top(&mid, mid.h * .27f);
    card(ctx, c);
    card_title(ctx, &c, "实时示波器 · L / R", S.audio ? as_audio_backend() : "静音模式");
    scope(ctx, aui_inset(c, 14, 6), cur ? cur->pcm : NULL, cur ? cur->frames : 0, pos);
    aui_cut_top(&mid, 12);
    /* spectrum and waterfall */
    c = aui_cut_top(&mid, mid.h * .5f);
    card(ctx, c);
    card_title(ctx, &c, "6 频段频谱 · 瀑布热力图", playing ? "60 FPS" : "暂停");
    spectrum(ctx, aui_inset(c, 14, 8));
    aui_cut_top(&mid, 12);
    /* the whole track */
    card(ctx, mid);
    {
        char rt[96];
        aui_rect z;
        int zone = S.zone;
        snprintf(rt, sizeof rt, "%d 小节 · %g 秒一小节 · 点击或拖动定位", tr->bars, tr->bar);
        card_title(ctx, &mid, "全曲波形 · 卡点刻度", rt);
        z = aui_cut_bottom(&mid, 40);
        z = aui_inset(z, 14, 4);
        z.w = aui_tabs_width(ctx, ZONES, 5) < z.w ? aui_tabs_width(ctx, ZONES, 5) : z.w;
        if (aui_tabs(ctx, z, ZONES, 5, &zone)) set_zone(zone);
        aui_tooltip(ctx, z, "循环试听区（1 – 5）");
        w = aui_inset(mid, 14, 10);
        overview(ctx, w, v, tr, pos);
        if (pressed_in(ctx, w)) S.dragging = 1;
        if (S.dragging && held(ctx) && tr->frames) {
            float x = (aui_mouse(ctx).x - w.x) / w.w;
            seek((long)((x < 0 ? 0 : x > 1 ? 1 : x) * tr->frames));
        }
        if (!held(ctx)) S.dragging = 0;
        if (aui_mouse_in(ctx, w)) aui_set_cursor(ctx, AUI_CURSOR_HAND);
    }
    transport(ctx, bottom, v, playing, cur != NULL, pos);
    ctx->blocked = 0;
    if (S.panel) panel(ctx, size);
    /* the context menu anywhere else */
    if (!S.panel && !ctx->menu_open && ctx->pressed[AUI_MOUSE_RIGHT] && !aui_mouse_in(ctx, left)) {
        static const aui_menu_item items[] = {{10, "播放 / 暂停\tSpace", 0}, {11, "从头\tHome", 0}, {0, "", AUI_MENU_SEPARATOR},
                                              {12, "打开 .asynth…\tCtrl+O", 0}, {2, "导出 WAV…\tCtrl+E", 0},
                                              {0, "", AUI_MENU_SEPARATOR}, {13, "切换主题\tT", 0}};
        aui_popup_menu(ctx, items, 7);
    }
    /* the frame's references go before anything below can replace a track */
    as_os_lock(S.mx);
    view_release(cur);
    view_release(v);
    as_os_unlock(S.mx);
    /* commands, keys and drops act after this frame was drawn: each asks for the next frame */
    cmd = aui_menu_result(ctx);
    acted = cmd > 0; /* -1: none */
    switch (cmd) {
    case 1: if (!playing) play_toggle(); break;
    case 2: open_panel(2); break;
    case 3:
        as_os_lock(S.mx);
        if (S.tr[S.sel].state == TS_READY || S.tr[S.sel].state == TS_FAILED) S.tr[S.sel].state = TS_PENDING;
        as_os_unlock(S.mx);
        break;
    case 10: play_toggle(); break;
    case 11: seek(S.loop_a); break;
    case 12: open_panel(1); break;
    case 13:
        S.dark = !S.dark;
        aui_theme_set_dark(ctx, S.dark);
        break;
    default: break;
    }
    /* keys */
    if (!S.panel) {
        if (aui_key_pressed(ctx, AUI_KEY_SPACE, 0)) acted = 1, play_toggle();
        if (aui_key_pressed(ctx, AUI_KEY_HOME, 0)) acted = 1, seek(S.loop_a);
        if (aui_key_pressed(ctx, AUI_KEY_LEFT, 0)) acted = 1, select_track(S.sel - 1);
        if (aui_key_pressed(ctx, AUI_KEY_RIGHT, 0)) acted = 1, select_track(S.sel + 1);
        if (aui_key_pressed(ctx, AUI_KEY_S, 0)) {
            acted = 1;
            as_os_lock(S.mx);
            S.ui_on = !S.ui_on;
            retarget();
            as_os_unlock(S.mx);
        }
        if (aui_key_pressed(ctx, AUI_KEY_T, 0)) {
            acted = 1;
            S.dark = !S.dark;
            aui_theme_set_dark(ctx, S.dark);
        }
        if (aui_key_pressed(ctx, AUI_KEY_O, AUI_MOD_CTRL)) acted = 1, open_panel(1);
        if (aui_key_pressed(ctx, AUI_KEY_E, AUI_MOD_CTRL)) acted = 1, open_panel(2);
        for (k = 0; k < 5; k++)
            if (aui_key_pressed(ctx, AUI_KEY_1 + k, 0)) acted = 1, set_zone(k); /* as the tabs do: a jump, no crossfade */
    }
    {
        int n = aui_dropped(ctx, &dropped);
        if (n > 0) acted = 1, load_path(dropped[0]);
    }
    reap();
    if (acted) aui_request_frame(ctx, 0);
    if (playing) aui_request_frame(ctx, 1.0 / 60.0);
    else if (busy || (S.status[0] && now() - S.status_t < 6.2)) aui_request_frame(ctx, .1);
}

/* ------------------------------------------------------------------ PNG (headless snapshots) */

typedef struct obuf { uint8_t *p; size_t n, cap; uint64_t acc; int nb, err; } obuf;
AS_COLD static void ob_byte(obuf *o, uint8_t b) {
    if (o->n == o->cap) {
        size_t c = o->cap ? o->cap * 2 : 65536;
        uint8_t *q = (uint8_t *)realloc(o->p, c);
        if (!q) {
            o->err = 1;
            return;
        }
        o->p = q;
        o->cap = c;
    }
    o->p[o->n++] = b;
}
AS_COLD static void ob_bits(obuf *o, uint32_t v, int n) {
    o->acc |= (uint64_t)v << o->nb;
    o->nb += n;
    while (o->nb >= 8) {
        ob_byte(o, (uint8_t)o->acc);
        o->acc >>= 8;
        o->nb -= 8;
    }
}
AS_COLD static uint32_t rev(uint32_t c, int n) {
    uint32_t r = 0;
    int i;
    for (i = 0; i < n; i++) r |= ((c >> i) & 1u) << (n - 1 - i);
    return r;
}
AS_COLD static void lit(obuf *o, int s) {
    if (s < 144) ob_bits(o, rev(0x30u + (uint32_t)s, 8), 8);
    else if (s < 256) ob_bits(o, rev(0x190u + (uint32_t)(s - 144), 9), 9);
    else if (s < 280) ob_bits(o, rev((uint32_t)(s - 256), 7), 7);
    else ob_bits(o, rev(0xC0u + (uint32_t)(s - 280), 8), 8);
}
AS_COLD static void match(obuf *o, int len, int dist) {
    static const int lb[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int le[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int db[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                             4097, 6145, 8193, 12289, 16385, 24577};
    static const int de[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    int i = 28, j = 29;
    while (lb[i] > len) i--;
    lit(o, 257 + i);
    if (le[i]) ob_bits(o, (uint32_t)(len - lb[i]), le[i]);
    while (db[j] > dist) j--;
    ob_bits(o, rev((uint32_t)j, 5), 5);
    if (de[j]) ob_bits(o, (uint32_t)(dist - db[j]), de[j]);
}
AS_COLD static void deflate_fixed(obuf *o, const uint8_t *d, size_t n) {
    int32_t *head = (int32_t *)malloc(sizeof(int32_t) * 65536);
    size_t i = 0;
    if (!head) {
        o->err = 1;
        return;
    }
    memset(head, 0xFF, sizeof(int32_t) * 65536);
    ob_bits(o, 1, 1);
    ob_bits(o, 1, 2);
    while (i < n) {
        int best = 0;
        size_t cand = 0;
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)d[i] * 506832829u ^ (uint32_t)d[i + 1] * 2654435761u ^ (uint32_t)d[i + 2] * 40503u) >> 16;
            int32_t c = head[h];
            head[h] = (int32_t)i;
            if (c >= 0 && i - (size_t)c <= 32768) {
                size_t m = 0, lim = n - i < 258 ? n - i : 258;
                while (m < lim && d[(size_t)c + m] == d[i + m]) m++;
                if (m >= 3) {
                    best = (int)m;
                    cand = (size_t)c;
                }
            }
        }
        if (best) {
            size_t k;
            match(o, best, (int)(i - cand));
            for (k = 1; k < (size_t)best && i + k + 3 <= n; k++) {
                uint32_t h = ((uint32_t)d[i + k] * 506832829u ^ (uint32_t)d[i + k + 1] * 2654435761u ^ (uint32_t)d[i + k + 2] * 40503u) >> 16;
                head[h] = (int32_t)(i + k);
            }
            i += (size_t)best;
        } else {
            lit(o, d[i++]);
        }
    }
    lit(o, 256);
    if (o->nb) ob_bits(o, 0, 8 - o->nb);
    free(head);
}
AS_COLD static uint32_t crc32_of(const uint8_t *p, size_t n, uint32_t c) {
    static uint32_t tab[256];
    size_t i;
    if (!tab[1]) {
        uint32_t k, b;
        for (k = 0; k < 256; k++) {
            uint32_t x = k;
            for (b = 0; b < 8; b++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1;
            tab[k] = x;
        }
    }
    c = ~c;
    for (i = 0; i < n; i++) c = tab[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}
AS_COLD static void be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
AS_COLD static void chunk(obuf *o, const char *type, const uint8_t *data, size_t n) {
    uint8_t h[8];
    uint32_t c;
    size_t i;
    be32(h, (uint32_t)n);
    memcpy(h + 4, type, 4);
    for (i = 0; i < 8; i++) ob_byte(o, h[i]);
    for (i = 0; i < n; i++) ob_byte(o, data[i]);
    c = crc32_of((const uint8_t *)type, 4, 0);
    c = crc32_of(data, n, c);
    be32(h, c);
    for (i = 0; i < 4; i++) ob_byte(o, h[i]);
}
/* RGB PNG of an opaque RGBA8 frame, every row filtered with Sub */
AS_COLD static uint8_t *png_encode(const uint8_t *rgba, int w, int h, size_t *len) {
    size_t rl = (size_t)w * 3 + 1, i;
    uint8_t *raw = (uint8_t *)malloc(rl * (size_t)h), ihdr[13];
    obuf z, png;
    uint32_t a = 1, b = 0;
    int x, y;
    memset(&z, 0, sizeof z);
    memset(&png, 0, sizeof png);
    if (!raw) return NULL;
    for (y = 0; y < h; y++) {
        const uint8_t *s = rgba + (size_t)y * (size_t)w * 4;
        raw[(size_t)y * rl] = 1;
        for (x = 0; x < w * 3; x++) {
            int px = x / 3, ch = x % 3;
            raw[(size_t)y * rl + 1 + (size_t)x] = (uint8_t)(s[px * 4 + ch] - (px ? s[(px - 1) * 4 + ch] : 0));
        }
    }
    ob_byte(&z, 0x78);
    ob_byte(&z, 0x01);
    deflate_fixed(&z, raw, rl * (size_t)h);
    for (i = 0; i < rl * (size_t)h; i++) {
        a = (a + raw[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    free(raw);
    {
        uint8_t ad[4];
        be32(ad, b << 16 | a);
        for (i = 0; i < 4; i++) ob_byte(&z, ad[i]);
    }
    {
        static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        for (i = 0; i < 8; i++) ob_byte(&png, sig[i]);
    }
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;
    ihdr[9] = 2;
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(&png, "IHDR", ihdr, 13);
    chunk(&png, "IDAT", z.p, z.n);
    chunk(&png, "IEND", NULL, 0);
    free(z.p);
    if (z.err || png.err) {
        free(png.p);
        return NULL;
    }
    *len = png.n;
    return png.p;
}

/* ------------------------------------------------------------------ headless */

static double snap_clock;
AS_COLD static void render_frame(aui_ctx *ctx, aui_target *tg, float scale) {
    aui_irect rects[32];
    snap_clock += 1.0 / 60.0;
    aui_begin(ctx, tg->w, tg->h, scale, snap_clock);
    frame(ctx, NULL);
    aui_end(ctx);
    aui_render(ctx, tg, rects, 32);
}

/* the waterfall as it would have filled while playing up to pos */
AS_COLD static void fill_waterfall(long pos) {
    const aui_theme *t = aui_theme_get(S.ctx);
    int k;
    for (k = HIST; k > 0; k--) {
        long p = pos - (long)k * AS_RATE / 60;
        if (S.cur) as_spectrum_run(S.spec, S.cur->pcm, S.cur->frames, p, S.band_db, S.bins, NBIN);
        heat_push(t);
    }
}

AS_COLD static int render_all_now(void) {
    int i;
    for (i = 0; i < S.ntr; i++) render_track(i, S.tpl, 0);
    for (i = 0; i < S.ntr; i++)
        if (S.tr[i].state != TS_READY) return -1;
    return 0;
}

AS_COLD static int snapshot(aui_ctx *ctx, const char *dir, float scale) {
    static const char *const names[3] = {"studio-dark.png", "studio-light.png", "studio-playing.png"};
    int w = (int)(1280 * scale + .5f), h = (int)(800 * scale + .5f), i;
    uint8_t *px = (uint8_t *)calloc((size_t)w * (size_t)h, 4);
    aui_target tg;
    if (!px || as_os_mkdir(dir)) {
        fprintf(stderr, "acuens-synth-studio: cannot create %s\n", dir);
        free(px);
        return 1;
    }
    if (render_all_now()) {
        fprintf(stderr, "acuens-synth-studio: a render failed\n");
        free(px);
        return 1;
    }
    S.snapshot = 1;
    tg.pixels = px;
    tg.w = w;
    tg.h = h;
    tg.stride = w * 4;
    tg.format = AUI_PIX_RGBA8;
    snap_clock = 1000.0;
    for (i = 0; i < 3; i++) {
        char path[1024];
        size_t len = 0;
        uint8_t *png;
        S.dark = i != 1;
        aui_theme_set_dark(ctx, S.dark);
        aui_invalidate_all(ctx);
        S.playing = 0;
        S.status[0] = 0;
        if (i < 2) {
            S.sel = 0;
            S.zone = 0;
            S.ui_on = 1;
            retarget();
            S.pos = (long)(8.40 * AS_RATE);
        } else {
            /* the spectrum while playing: B5 in the zone of the keystrokes, its reverb muted
             * (the stems rendered and mastered again at the full mix's gain, as the worker does) */
            double g[AS_STEM_COUNT];
            S.sel = 8;
            S.zone = 3;
            S.ui_on = 1;
            S.mute[AS_STEM_REVERB] = 1;
            render_track(8, S.tpl, 1);
            mix_gains(g);
            remix_track(8, mix_key(), g);
            retarget();
            S.pos = (long)(13.10 * AS_RATE);
        }
        fill_waterfall(S.pos);
        render_frame(ctx, &tg, scale);
        if (i == 2) S.playing = 1; /* drawn as playing; the snapshot's clock does not move the transport */
        render_frame(ctx, &tg, scale);
        render_frame(ctx, &tg, scale);
        png = png_encode(px, w, h, &len);
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        if (!png || as_os_write_file(path, png, len)) {
            fprintf(stderr, "acuens-synth-studio: cannot write %s\n", path);
            free(png);
            free(px);
            return 1;
        }
        printf("snapshot %s  %d x %d  %lu bytes\n", path, w, h, (unsigned long)len);
        free(png);
    }
    S.playing = 0;
    S.mute[AS_STEM_REVERB] = 0;
    free(px);
    return 0;
}

/* ------------------------------------------------------------------ self-test */

AS_COLD static unsigned lcg(unsigned *s) {
    *s = *s * 1103515245u + 12345u;
    return *s >> 16;
}

AS_COLD static int selftest_engine(void) {
    static const char *text =
        "asynth 1\ntitle \"Self test\"\nbpm 150\nvoice clav_pluck\n"
        "bar 0 root=36 arp=60,67,63,62,67,63,60,62 chord=48,55,62,63,67 top=79 chimes=84,87\n"
        "bar 1 root=29 arp=60,68,65,63,68,65,60,63 chord=48,53,60,63,68 top=84 chimes=80,84\n"
        "bar 2 root=32 arp=58,67,63,60,67,63,58,60 chord=51,56,60,63,67 top=82 chimes=79,82\n"
        "bar 3 root=31 arp=55,62,60,57,62,59,55,59 chord=50,55,60,62,65 top=79 chimes=81,86\n"
        "cue 1.0 chime role=logo\n";
    char err[256];
    as_score *s = as_score_parse(text, strlen(text), err, sizeof err);
    as_render_opts o;
    as_result r;
    int fails = 0;
    double bands[AS_BANDS];
    float bins[NBIN];
    uint8_t px[64 * 48 * 4], *png;
    size_t len;
    if (!s) {
        fprintf(stderr, "selftest: %s\n", err);
        return 1;
    }
    as_render_opts_init(&o);
    o.want_ui_mix = 1;
    o.verify_sync = 1;
    o.exec = &S.exec;
    if (as_render(s, &o, &r)) fails++;
    else {
        if (r.ui.true_peak > -1.0 || r.ui.sample_peak >= .99 || r.sync.beat_max_lag > 2) fails++;
        as_spectrum_run(S.spec, r.ui.pcm, r.frames, r.frames / 2, bands, bins, NBIN);
        if (!(bands[1] > -60)) fails++;
        as_result_free(&r);
    }
    as_score_free(s);
    memset(px, 0x80, sizeof px);
    png = png_encode(px, 64, 48, &len);
    if (!png || len < 60 || memcmp(png + 1, "PNG", 3)) fails++;
    free(png);
    return fails;
}

/* a score of your own with cue lines: the desk's own render path plays those cues, exactly as
 * acuens-synth render does, and not the selected pack */
AS_COLD static int selftest_custom(const char *path, char *line, size_t cap) {
    as_render_opts o;
    as_result r, p;
    track *t;
    char sha[65] = "?";
    size_t n, bytes;
    uint8_t *wav;
    int i, fails = 0;
    if (load_path(path)) {
        snprintf(line, cap, "cannot load %.160s: %.160s", path, S.status);
        return 1;
    }
    i = S.ntr - 1;
    t = &S.tr[i];
    if (!t->own_cues) fails++;
    render_track(i, S.tpl, 0); /* the worker's path, here in this thread */
    if (t->state != TS_READY || !t->m[SRC_UI]) {
        snprintf(line, cap, "%.160s: the desk could not render it", path);
        return fails + 1;
    }
    bytes = sizeof(float) * 2 * (size_t)t->m[SRC_UI]->frames;
    as_render_opts_init(&o); /* as acuens-synth render: the score's own choice of cues */
    o.want_ui_mix = 1;
    o.exec = &S.exec;
    if (as_render(t->as->score, &o, &r)) {
        snprintf(line, cap, "%.160s: the reference render failed", path);
        return fails + 1;
    }
    if (r.frames != t->m[SRC_UI]->frames || memcmp(r.ui.pcm, t->m[SRC_UI]->pcm, bytes)) fails++;
    o.ui = AS_UI_OTP;
    if (as_render(t->as->score, &o, &p)) fails++;
    else {
        if (p.frames == r.frames && !memcmp(p.ui.pcm, t->m[SRC_UI]->pcm, bytes)) fails++; /* the pack would sound different */
        as_result_free(&p);
    }
    n = as_encoded_size(r.frames, AS_FMT_WAV24);
    wav = (uint8_t *)malloc(n);
    if (wav && as_encode(t->m[SRC_UI]->pcm, r.frames, AS_RATE, AS_FMT_WAV24, wav) == n) as_sha256_hex(wav, n, sha);
    else fails++;
    free(wav);
    as_result_free(&r);
    snprintf(line, cap, "%.160s: its %d cue lines, not the %s pack: the desk's UI master equals acuens-synth render's sample for sample "
             "(wav24 SHA-256 %s)", path, t->ncues, TPL_NAMES[S.tpl], sha);
    return fails;
}

/* keys 1 - 5 jump like the tabs (no crossfade left behind); the title bar reads the mix in use */
AS_COLD static int selftest_desk(char *line, size_t cap) {
    int i = S.ntr - 1, fails = 0;
    track *t = &S.tr[i];
    double g[AS_STEM_COUNT], full;
    char txt[256], want[32];
    master_view *v;
    as_os_lock(S.mx);
    S.sel = i;
    retarget();
    drop_xfade();
    S.xcur = view_retain(t->m[SRC_BGM]); /* a crossfade under way */
    S.xframes = t->frames;
    S.xf = XF;
    as_os_unlock(S.mx);
    set_zone(2);
    as_os_lock(S.mx);
    if (S.xf || S.xcur || S.zone != 2 || S.pos != S.loop_a) fails++;
    as_os_unlock(S.mx);
    render_track(i, S.tpl, 1);
    as_os_lock(S.mx);
    S.mute[AS_STEM_REVERB] = 1;
    mix_gains(g);
    as_os_unlock(S.mx);
    remix_track(i, mix_key(), g);
    as_os_lock(S.mx);
    v = view_retain(wanted_view(t));
    full = t->m[SRC_UI] ? t->m[SRC_UI]->lufs : 0;
    as_os_unlock(S.mx);
    if (!v || v != t->m[SRC_MIX]) {
        snprintf(line, cap, "the reverb muted: no mix to play");
        fails++;
    } else {
        topbar_text(txt, sizeof txt, t, v);
        snprintf(want, sizeof want, "%.1f LUFS", v->lufs);
        if (!strstr(txt, want) || fabs(v->lufs - full) < .05) fails++;
        snprintf(line, cap, "keys 1-5 leave no crossfade; the title bar follows the mix: %.2f LUFS with the reverb muted, %.2f "
                 "the full mix", v->lufs, full);
    }
    as_os_lock(S.mx);
    view_release(v);
    S.mute[AS_STEM_REVERB] = 0;
    retarget();
    as_os_unlock(S.mx);
    reap();
    return fails;
}

AS_COLD static int selftest(const char *file) {
    char custom[512] = "", desk[512] = "";
    int fails = selftest_engine();
    if (file) {
        fails += selftest_custom(file, custom, sizeof custom);
        fails += selftest_desk(desk, sizeof desk);
    }
    printf("acuens-synth-studio %s selftest (Acuens UI %s, audio %s): a 4-bar score at 150 BPM rendered with its cues, the live "
           "spectrum, the PNG encoder: %s\n",
           AS_VERSION, AUI_VERSION, S.audio ? as_audio_backend() : "none", fails ? "FAIL" : "PASS");
    if (file) printf("  %s\n  %s\n", custom, desk);
    return fails ? 1 : 0;
}

#if defined(AS_STUDIO_STRESS) /* the test build only (build.sh test): not in the program shipped */
/* ------------------------------------------------------------------ the stress test */

/* an audio device's thread: a 10 ms period every few milliseconds, through the real callback */
AS_COLD static void fake_device(void *arg) {
    float buf[2 * 480];
    (void)arg;
    for (;;) {
        int stop;
        as_os_lock(S.mx);
        stop = S.stress_stop;
        as_os_unlock(S.mx);
        if (stop) break;
        audio_cb(NULL, buf, 480);
        as_os_sleep_ms(3);
    }
}

/* waits (drawing frames, as the desk would) until the worker has nothing left to do */
AS_COLD static int settle(aui_ctx *ctx, aui_target *tg, double limit, long *frames) {
    double t0 = now();
    while (now() - t0 < limit) {
        int k, idle = 1;
        as_os_lock(S.mx);
        for (k = 0; k < S.ntr; k++)
            if (S.tr[k].state == TS_PENDING || S.tr[k].state == TS_RENDERING ||
                (S.tr[k].state == TS_READY && !S.tr[k].own_cues && S.tr[k].tpl != S.tpl))
                idle = 0;
        if (!mixer_neutral() && S.tr[S.sel].mix_done != mix_key()) idle = 0;
        as_os_unlock(S.mx);
        render_frame(ctx, tg, 1.0f);
        (*frames)++;
        if (idle) return 0;
        as_os_sleep_ms(10);
    }
    return 1;
}

/* a master of the desk against a render of its own: the same bits */
AS_COLD static int same_as_render(const track *t, int ui, int src) {
    as_render_opts o;
    as_result r;
    const master_view *v = t->m[src];
    int differ = 1;
    as_render_opts_init(&o);
    o.ui = ui;
    o.want_ui_mix = 1;
    o.exec = &S.exec;
    if (!v || as_render(t->as->score, &o, &r)) return 0;
    if (r.frames == v->frames) differ = memcmp(src == SRC_BGM ? r.bgm.pcm : r.ui.pcm, v->pcm, sizeof(float) * 2 * (size_t)r.frames);
    as_result_free(&r);
    return !differ;
}

/* The desk's threads at full tilt for secs seconds: the worker rendering and mixing, a device
 * pulling the callback, and this thread drawing real frames (off screen) while it switches
 * tracks, mutes and solos, changes the cue pack, plays, seeks, jumps between zones, exports,
 * asks for renders again and replaces the score of your own (with file) while the worker may
 * be rendering it. Then the desk must settle: all tracks ready, a mix with the reverb muted
 * playing, A1's masters the bits of fresh renders; everything is freed (ASan/LSan, UBSan,
 * TSan). */
AS_COLD static int stress(aui_ctx *ctx, double secs, const char *file) {
    const int w = 1280, h = 800;
    uint8_t *px = (uint8_t *)calloc((size_t)w * (size_t)h, 4);
    aui_target tg;
    as_os_thread *dev = NULL;
    unsigned seed = 20261214u;
    long frames = 0, loads = 0, exports = 0, actions = 0;
    double t0 = now(), storm = 0;
    const char *tmp = "acuens-synth-stress-export.wav";
    int k, fails = 0, ready = 0, settled = 0, mixed = 0, a1 = 0;
    if (!px) return 1;
    tg.pixels = px;
    tg.w = w;
    tg.h = h;
    tg.stride = w * 4;
    tg.format = AUI_PIX_RGBA8;
    S.worker = as_os_thread_start(worker, NULL);
    dev = as_os_thread_start(fake_device, NULL);
    if (!S.worker || !dev) fails++;
    while (!fails && now() - t0 < secs) {
        unsigned r = lcg(&seed) % 256;
        actions++;
        if (r < 24) select_track((int)(lcg(&seed) % (unsigned)S.ntr));
        else if (r < 48) {
            k = (int)(lcg(&seed) % AS_STEM_COUNT);
            as_os_lock(S.mx);
            if (r & 1) S.mute[k] = !S.mute[k];
            else S.solo[k] = !S.solo[k];
            as_os_unlock(S.mx);
        } else if (r < 56) {
            as_os_lock(S.mx);
            S.ui_on = !S.ui_on;
            retarget();
            as_os_unlock(S.mx);
        } else if (r < 59) {
            as_os_lock(S.mx);
            S.tpl = (int)(lcg(&seed) % 4);
            as_os_unlock(S.mx);
        } else if (r < 80) play_toggle();
        else if (r < 100) seek((long)(lcg(&seed) % 1000u) * (S.frames / 1000 + 1));
        else if (r < 116) set_zone((int)(lcg(&seed) % 5));
        else if (r < 128) {
            if (file && !load_path(file)) loads++;
        } else if (r < 130) {
            export_wav(tmp);
            exports++;
        } else if (r < 132) {
            as_os_lock(S.mx);
            if (S.tr[S.sel].state == TS_READY || S.tr[S.sel].state == TS_FAILED) S.tr[S.sel].state = TS_PENDING;
            as_os_unlock(S.mx);
        }
        render_frame(ctx, &tg, 1.0f);
        frames++;
        as_os_sleep_ms(2);
    }
    storm = now() - t0;
    /* settle: the plain desk, A1 selected, every track rendered for the OTP pack */
    as_os_lock(S.mx);
    for (k = 0; k < AS_STEM_COUNT; k++) S.mute[k] = S.solo[k] = 0;
    S.ui_on = 1;
    S.tpl = 0;
    S.sel = 0;
    retarget();
    as_os_unlock(S.mx);
    settled = !fails && !settle(ctx, &tg, 60 + 20 * secs, &frames);
    /* then the reverb muted: the worker masters A1 again from its stems, and that mix plays */
    if (settled) {
        as_os_lock(S.mx);
        S.mute[AS_STEM_REVERB] = 1;
        as_os_unlock(S.mx);
        if (!settle(ctx, &tg, 60 + 20 * secs, &frames)) {
            as_os_lock(S.mx);
            retarget();
            mixed = S.tr[0].mix_state == 2 && S.tr[0].m[SRC_MIX] && S.cur == S.tr[0].m[SRC_MIX];
            as_os_unlock(S.mx);
        }
    }
    as_os_lock(S.mx);
    S.stress_stop = 1;
    S.quit = 1;
    as_os_unlock(S.mx);
    if (dev) as_os_thread_join(dev);
    if (S.worker) as_os_thread_join(S.worker);
    S.worker = NULL;
    remove(tmp);
    reap();
    free(px);
    /* the threads are gone: the state may be read freely */
    for (k = 0; k < S.ntr; k++)
        if (S.tr[k].state == TS_READY) {
            ready++;
            if (!S.tr[k].m[SRC_BGM] || !S.tr[k].m[SRC_UI]) fails++;
        }
    a1 = S.tr[0].state == TS_READY && same_as_render(&S.tr[0], AS_UI_NONE, SRC_BGM) && same_as_render(&S.tr[0], AS_UI_OTP, SRC_UI);
    if (!settled || !mixed || !a1 || ready != S.ntr || !frames || !S.st_callbacks || (file && !loads)) fails++;
    printf("stress: %.1f s of storm, %ld frames drawn, %ld actions (%ld score loads replacing the custom slot, %ld exports); "
           "worker: %ld renders and %ld remixes published, %ld dropped (slot replaced mid-render); %ld views and assets reaped; "
           "audio callback %ld periods; settled %s, %d of %d tracks ready, A1's masters bit-identical to fresh renders %s, the "
           "reverb-muted mix playing %s: %s\n",
           storm, frames, actions, loads, exports, S.st_renders, S.st_remixes, S.st_dropped, S.st_reaped, S.st_callbacks,
           settled ? "yes" : "NO", ready, S.ntr, a1 ? "yes" : "NO", mixed ? "yes" : "NO", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}

#endif

/* opens the output, lets the callback run a little and closes it, cycles times */
AS_COLD static int probe_audio(int cycles) {
    unsigned seed = 7;
    double worst = 0;
    int i;
    for (i = 0; i < cycles; i++) {
        double t;
        S.audio = as_audio_open(audio_cb, NULL, S.audio_why, sizeof S.audio_why);
        if (!S.audio) {
            if (i) {
                printf("audio: reopening failed after %d cycles (%s)\n", i, S.audio_why);
                return 1;
            }
            printf("audio: none (%s); the desk runs silent, everything else works\n", S.audio_why);
            return 0;
        }
        if (!i) printf("audio: %s, 48 kHz stereo float, %.0f ms of latency\n", as_audio_backend(), as_audio_latency(S.audio) * 1000);
        if (cycles > 1) as_os_sleep_ms(10 + (int)(lcg(&seed) % 90));
        t = now();
        as_audio_close(S.audio);
        t = now() - t;
        if (t > worst) worst = t;
        S.audio = NULL;
    }
    if (cycles > 1)
        printf("audio: %d open / close cycles with the callback running (%ld periods), slowest close %.1f ms: %s\n", cycles,
               S.st_callbacks, worst * 1000, worst < .5 ? "PASS" : "FAIL");
    return worst < .5 ? 0 : 1;
}

/* ------------------------------------------------------------------ main */

/* every reference let go, everything freed (the worker and the audio already stopped) */
AS_COLD static void studio_free(void) {
    int i;
    if (!g_studio) return;
    if (S.mx) {
        as_os_lock(S.mx);
        for (i = 0; i < NT; i++) track_clear(&S.tr[i]);
        view_release(S.cur);
        view_release(S.xcur);
        S.cur = S.xcur = NULL;
        as_os_unlock(S.mx);
        reap();
    }
    as_os_free_list(S.files, S.nfiles);
    as_spectrum_free(S.spec);
    if (S.ctx) aui_destroy(S.ctx);
    as_os_mutex_free(S.mx);
    free(g_studio);
    g_studio = NULL;
}

AS_COLD static int usage(void) {
    fprintf(stderr, "usage: acuens-synth-studio [file.asynth] [--dark | --light] [--frames N]\n"
                    "       acuens-synth-studio --snapshot DIR [--scale S] | --selftest [file.asynth] | --version\n"
                    "       acuens-synth-studio --probe-audio [CYCLES]\n"
#if defined(AS_STUDIO_STRESS)
                    "       acuens-synth-studio --stress SECONDS [file.asynth]   (the test build)\n"
#endif
    );
    return 2;
}

AS_COLD int main(int argc, char **argv) {
    aui_app app;
    const char *snap = NULL, *file = NULL;
    float scale = 1.5f;
    double stress_secs = 0;
    (void)stress_secs;
    int i, mode = 0, frames = 0, rc = 0, dark = 1, cycles = 1;
    aui_main_args(&argc, &argv);
    as_set_clock(as_os_time);
    as_os_heap(0); /* resident: gives memory back */
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--snapshot") && i + 1 < argc) {
            mode = 1;
            snap = argv[++i];
        } else if (!strcmp(argv[i], "--selftest")) mode = 2;
        else if (!strcmp(argv[i], "--probe-audio")) {
            mode = 3;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') cycles = atoi(argv[++i]);
            if (cycles < 1 || cycles > 10000) return usage();
        }
#if defined(AS_STUDIO_STRESS)
        else if (!strcmp(argv[i], "--stress") && i + 1 < argc) {
            mode = 4;
            stress_secs = atof(argv[++i]);
            if (!(stress_secs > 0 && stress_secs <= 3600)) return usage();
        }
#endif
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--light")) dark = 0;
        else if (!strcmp(argv[i], "--dark")) dark = 1;
        else if (!strcmp(argv[i], "--version")) {
            printf("acuens-synth-studio %s (Acuens UI %s)\n", AS_VERSION, AUI_VERSION);
            return 0;
        } else if (argv[i][0] != '-') file = argv[i];
        else return usage();
    }
    if (!(scale >= 1 && scale <= 3)) scale = 1.5f;
    g_studio = (struct studio *)calloc(1, sizeof *g_studio);
    if (!g_studio) return 1;
    S.dark = dark;
    S.ui_on = 1;
    S.last_col_pos = -1;
    if (argv[0]) {
        static char dir[1024];
        const char *p, *cut = NULL;
        for (p = argv[0]; *p; p++)
            if (*p == '/' || *p == '\\') cut = p;
        if (cut && (size_t)(cut - argv[0]) < sizeof dir) {
            memcpy(dir, argv[0], (size_t)(cut - argv[0]));
            dir[cut - argv[0]] = 0;
            S.exe_dir = dir;
        }
    }
    S.mx = as_os_mutex_new();
    S.spec = as_spectrum_new(11);
    as_os_executor(&S.exec, &S.pool, 0);
    S.ctx = aui_create();
    if (!S.mx || !S.spec || !S.ctx) {
        fprintf(stderr, "acuens-synth-studio: out of memory\n");
        studio_free();
        return 1;
    }
    aui_font_autodetect(S.ctx);
    aui_theme_set_dark(S.ctx, S.dark);
    for (i = 0; i < as_preset_count(); i++) {
        const as_preset *p = as_preset_get(i);
        if (track_init(&S.tr[i], as_score_preset(i), p->code, p->title, p->subtitle, p->best_for, p->series)) {
            fprintf(stderr, "acuens-synth-studio: out of memory\n");
            studio_free();
            return 1;
        }
        S.ntr = i + 1;
    }
    if (mode == 3) {
        rc = probe_audio(cycles);
    } else if (mode == 2) {
        rc = selftest(file);
    } else if (mode == 1) {
        rc = snapshot(S.ctx, snap, scale);
    }
#if defined(AS_STUDIO_STRESS)
    else if (mode == 4) {
        rc = stress(S.ctx, stress_secs, file);
    }
#endif
    else {
        if (file) load_path(file);
        S.audio = as_audio_open(audio_cb, NULL, S.audio_why, sizeof S.audio_why);
        if (!S.audio) say(S.audio_why);
        S.worker = as_os_thread_start(worker, NULL);
        memset(&app, 0, sizeof app);
        app.title = "Acuens / synth — 调音台";
        app.width = 1280;
        app.height = 800;
        app.frame = frame;
        app.exit_after_frames = frames;
        S.clock_last = now();
        rc = aui_run(S.ctx, &app);
        as_audio_close(S.audio);
        S.audio = NULL;
        as_os_lock(S.mx);
        S.quit = 1;
        as_os_unlock(S.mx);
        as_os_thread_join(S.worker);
        S.worker = NULL;
    }
    studio_free();
    return rc;
}
