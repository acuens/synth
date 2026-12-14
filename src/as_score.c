/*
 * as_score.c - scores: the nine built-in originals, the .asynth parser (defensive: every
 * line, number, note and list is checked, nothing is trusted) and the writer.
 *
 * The two original scores of the collection, both 10 bars at 120.000 BPM:
 *   Obsidian   A minor, Dorian colour: Am9, Fmaj9, Dm9, E7sus4 | Am9, Fmaj9, G6/9, E7 | Fmaj9, Am
 *   Glassline  C minor: Cm(add9), Fm, Ab, G | Cm, Fm, Ab, Gm-D7 | Cm, Fm
 *
 * MIT License. See LICENSE.
 */
#include "as_score.h"

#include <stdio.h>

/* ------------------------------------------------------------------ the originals */

typedef struct score_src {
    int bars[10][1 + 8 + 5 + 1 + 2]; /* root, arp x8, chord x5, top, chimes x2 */
    int replies[4][1 + 1 + 5 + 1];   /* idx, root, chord x5, top */
    double accents[8][3];            /* seconds at 120 BPM, midi, gain */
} score_src;

static const score_src OBSIDIAN = {
    {{33, 57, 64, 60, 59, 64, 60, 57, 59, 45, 52, 59, 60, 64, 76, 81, 84},
     {29, 57, 65, 62, 60, 65, 62, 57, 60, 45, 53, 57, 60, 64, 81, 79, 81},
     {38, 57, 64, 62, 60, 64, 62, 57, 60, 50, 53, 57, 60, 64, 79, 76, 79},
     {28, 56, 64, 59, 57, 64, 59, 56, 59, 47, 52, 57, 59, 64, 76, 79, 83},
     {33, 57, 64, 60, 59, 64, 60, 57, 59, 45, 52, 59, 60, 64, 76, 81, 84},
     {29, 57, 65, 62, 60, 65, 62, 57, 60, 45, 53, 57, 60, 64, 81, 79, 81},
     {31, 55, 64, 62, 59, 64, 62, 55, 59, 47, 55, 59, 62, 64, 79, 76, 79},
     {28, 56, 64, 62, 59, 62, 59, 56, 59, 47, 52, 56, 59, 62, 76, 74, 83},
     {29, 57, 65, 62, 60, 65, 62, 57, 60, 45, 53, 57, 60, 64, 81, 76, 84},
     {33, 57, 64, 60, 59, 64, 60, 59, 62, 45, 52, 60, 64, 67, 81, 79, 88}},
    {{29, 28, 47, 52, 56, 59, 62, 80},
     {60, 28, 47, 52, 56, 59, 62, 80},
     {68, 31, 47, 55, 59, 62, 64, 79},
     {76, 28, 47, 52, 56, 59, 62, 80}},
    {{9.5, 79, .030}, {11.25, 76, .032}, {13.5, 81, .034}, {15.25, 83, .042},
     {16.75, 84, .042}, {17.5, 79, .040}, {18.5, 76, .044}, {19.5, 83, .052}},
};

static const score_src GLASSLINE = {
    {{36, 60, 67, 63, 62, 67, 63, 60, 62, 48, 55, 62, 63, 67, 79, 84, 87},
     {29, 60, 68, 65, 63, 68, 65, 60, 63, 48, 53, 60, 63, 68, 84, 80, 84},
     {32, 58, 67, 63, 60, 67, 63, 58, 60, 51, 56, 60, 63, 67, 82, 79, 82},
     {31, 55, 62, 60, 57, 62, 59, 55, 59, 50, 55, 60, 62, 65, 79, 81, 86},
     {36, 60, 67, 63, 62, 67, 63, 60, 62, 48, 55, 62, 63, 67, 79, 84, 87},
     {29, 60, 68, 65, 63, 68, 65, 60, 63, 48, 53, 60, 63, 68, 84, 80, 84},
     {32, 58, 67, 63, 60, 67, 63, 58, 60, 51, 56, 60, 63, 67, 82, 79, 82},
     {38, 56, 65, 62, 60, 62, 59, 55, 62, 50, 56, 60, 62, 65, 80, 77, 86},
     {36, 60, 67, 63, 62, 67, 63, 60, 63, 48, 55, 60, 63, 67, 84, 79, 87},
     {29, 60, 68, 65, 63, 62, 59, 62, 65, 48, 53, 60, 65, 68, 84, 80, 89}},
    {{29, 31, 50, 55, 59, 62, 65, 83},
     {60, 31, 50, 55, 59, 62, 65, 83},
     {68, 32, 51, 56, 60, 63, 67, 79},
     {76, 31, 50, 55, 59, 62, 65, 83}},
    {{9.5, 82, .029}, {11.25, 79, .032}, {13.5, 84, .033}, {15.25, 86, .041},
     {16.75, 87, .040}, {17.5, 82, .039}, {18.5, 80, .043}, {19.5, 86, .052}},
};

static const as_preset PRESETS[9] = {
    {"A1", "01_Obsidian_Core", "Obsidian Core", "A 小调基准 · 深邃暗色合成器", "acuens/otp 旗舰基准 · 品牌辨识度最高",
     "pulse", "A minor (Dorian)", 'A'},
    {"A2", "02_Obsidian_Midnight", "Obsidian Midnight", "暖电钢琴 · 柔厚丝绒低音", "acuens/ui 设计展示 · 克制高端产品片",
     "felt_ep", "A minor (Dorian)", 'A'},
    {"A3", "03_Obsidian_Mercury", "Obsidian Mercury", "FM 玻璃琴音 · 明亮晶莹颗粒", "acuens/otp · acuens/entropy 精密密码学",
     "fm_glass", "A minor (Dorian)", 'A'},
    {"A4", "04_Obsidian_Eclipse", "Obsidian Eclipse", "低八度铜管 · 史诗厚重弦乐", "acuens/entropy 硬件级安全 · 冷静厚重叙事",
     "low_brass", "A minor (Dorian)", 'A'},
    {"B1", "05_Glassline_Pure", "Glassline Pure", "C 小调经典 · 丝绒复古科技质感", "复古科技氛围 · 全能安全工具片",
     "pulse", "C minor", 'B'},
    {"B2", "06_Glassline_Punchy", "Glassline Punchy", "重低音强拍 · 电影级推进冲击", "强节奏发布片 · 核心参数重锤卡点",
     "pulse", "C minor", 'B'},
    {"B3", "07_Glassline_Impact", "Glassline Impact", "失真双脉冲 · 重压缩爆发鼓组", "acuens/beam 局域网闪传 · 光速传输片",
     "twin_saw", "C minor", 'B'},
    {"B4", "08_Glassline_Flash", "Glassline Flash", "短拨弦 · 极紧弹跳律动", "高频交互演示 · 轻量极速 CLI / 工具片",
     "clav_pluck", "C minor", 'B'},
    {"B5", "09_Glassline_Horizon", "Glassline Horizon", "宽声场八度叠奏 · 辽阔合唱弦乐", "Acuens 全家桶总宣传片 · 宏观愿景片",
     "poly_horizon", "C minor", 'B'},
};

AS_COLD int as_preset_count(void) { return 9; }
AS_COLD const as_preset *as_preset_get(int i) { return (i >= 0 && i < 9) ? &PRESETS[i] : NULL; }

AS_COLD static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
AS_COLD static int ieq(const char *a, const char *b) {
    while (*a && *b) {
        int x = lower((unsigned char)*a), y = lower((unsigned char)*b);
        if (x == '_' || x == '-' || x == ' ') x = '_';
        if (y == '_' || y == '-' || y == ' ') y = '_';
        if (x != y) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

AS_COLD int as_preset_find(const char *name) {
    int i;
    if (!name) return -1;
    for (i = 0; i < 9; i++)
        if (ieq(name, PRESETS[i].code) || ieq(name, PRESETS[i].stem) || ieq(name, PRESETS[i].title) ||
            ieq(name, PRESETS[i].stem + 3))
            return i;
    return -1;
}

/* ------------------------------------------------------------------ mixes */

const char *const as_mix_names[AS_MIX_COUNT] = {"drums", "fills", "bass", "keep", "lead", "glass", "strings", "choir",
                                                 "end", "room", "cut", "drive", "width", "punch", "echo", "space"};

AS_COLD double *as_mix_field(as_mix *m, int i) {
    switch (i) {
    case AS_MIX_DRUMS: return &m->drums;
    case AS_MIX_FILLS: return &m->fills;
    case AS_MIX_BASS: return &m->bass;
    case AS_MIX_KEEP: return &m->keep;
    case AS_MIX_LEAD: return &m->lead;
    case AS_MIX_GLASS: return &m->glass;
    case AS_MIX_STRINGS: return &m->strings;
    case AS_MIX_CHOIR: return &m->choir;
    case AS_MIX_END: return &m->end;
    case AS_MIX_ROOM: return &m->room;
    case AS_MIX_CUT: return &m->cut;
    case AS_MIX_DRIVE: return &m->drive;
    case AS_MIX_WIDTH: return &m->width;
    case AS_MIX_PUNCH: return &m->punch;
    case AS_MIX_ECHO: return &m->echo;
    default: return &m->space;
    }
}

AS_COLD void as_mix_defaults(int voice, as_mix *m) {
    /* drums fills bass keep lead glass strings choir end room cut drive width punch echo space */
    static const double tab[AS_VOICE_COUNT][AS_MIX_COUNT] = {
        {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 0, 0, 0},                                  /* pulse: as composed */
        {.97, .84, 1.07, .16, 1.22, .61, 1.60, .73, 1.08, 1.20, 3650, 1.7, 1.05, .08, .29, 1.84},  /* felt_ep */
        {.94, .91, .90, .22, 1.05, .84, .89, .96, 1.00, 1.04, 8200, 1.9, 1.16, .06, .24, 1.31},    /* fm_glass */
        {1.05, 1.24, 1.16, .23, 1.17, .54, 1.86, 1.29, 1.17, 1.28, 2950, 3.8, 1.09, .26, .18, 2.05}, /* low_brass */
        {1.07, 1.18, 1.05, .19, 1.21, .59, .99, .79, 1.02, .80, 5130, 4.7, .94, .27, .13, .89},    /* twin_saw */
        {.94, .84, 1.06, .13, 1.21, .81, .68, .68, .96, .65, 7500, 2.7, .86, .07, .21, .55},       /* clav_pluck */
        {.94, .90, .87, .24, 1.12, .89, 1.69, 1.32, 1.16, 1.26, 6800, 1.6, 1.14, .14, .25, 2.10},  /* poly_horizon */
    };
    int i;
    if (voice < 0 || voice >= AS_VOICE_COUNT) voice = 0;
    for (i = 0; i < AS_MIX_COUNT; i++) *as_mix_field(m, i) = tab[voice][i];
}

/* ------------------------------------------------------------------ keys */

static const char *const NOTE_NAMES[12] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
static const char *const MODES[7] = {"minor", "major", "dorian", "phrygian", "lydian", "mixolydian", "locrian"};

AS_COLD const char *as_key_name(int root, int mode, char *buf, size_t cap) {
    if (root < 0 || root > 11) root = 0;
    if (mode < 0 || mode > 6) mode = 0;
    snprintf(buf, cap, "%s %s", NOTE_NAMES[root], MODES[mode]);
    return buf;
}

/* ------------------------------------------------------------------ presets as scores */

AS_COLD static void load_src(as_score *s, const score_src *src) {
    int b, r, a, k;
    s->nbars = 10;
    s->act2 = 4;
    s->act3 = 8;
    for (b = 0; b < 10; b++) {
        as_bar *bar = &s->bars[b];
        bar->root = src->bars[b][0];
        for (k = 0; k < 8; k++) bar->arp[k] = src->bars[b][1 + k];
        for (k = 0; k < 5; k++) bar->chord[k] = src->bars[b][9 + k];
        bar->nchord = 5;
        bar->top = src->bars[b][14];
        bar->chimes[0] = src->bars[b][15];
        bar->chimes[1] = src->bars[b][16];
        bar->nchimes = 2;
    }
    s->nreplies = 4;
    for (r = 0; r < 4; r++) {
        as_reply *rp = &s->replies[r];
        rp->idx = src->replies[r][0];
        rp->root = src->replies[r][1];
        for (k = 0; k < 5; k++) rp->chord[k] = src->replies[r][2 + k];
        rp->nchord = 5;
        rp->top = src->replies[r][7];
    }
    s->naccents = 8;
    for (a = 0; a < 8; a++) {
        s->accents[a].at = src->accents[a][0] / 2.0; /* seconds at 120 BPM to bars */
        s->accents[a].m = (int)src->accents[a][1];
        s->accents[a].g = src->accents[a][2];
    }
}

AS_COLD static void default_sting(as_score *s) {
    const as_bar *b = &s->bars[0];
    int c0 = b->chord[0];
    s->sting_root = b->root;
    if (b->nchord >= 4) {
        s->sting_chord[0] = c0 + 24;
        s->sting_chord[1] = b->chord[1] + 24;
        s->sting_chord[2] = c0 + 36;
        s->sting_chord[3] = b->chord[3] + 24;
    } else {
        s->sting_chord[0] = c0 + 24;
        s->sting_chord[1] = c0 + 31;
        s->sting_chord[2] = c0 + 36;
        s->sting_chord[3] = c0 + 39;
    }
    s->nsting = 4;
}

AS_COLD static void score_defaults(as_score *s) {
    memset(s, 0, sizeof *s);
    strcpy(s->title, "Untitled");
    s->bpm = 120;
    s->key_root = 0;
    s->key_mode = 0;
    s->voice = AS_VOICE_PULSE;
    s->style = AS_STYLE_TIGHT;
    s->seed = 1085;
    s->target_lufs = -12.8;
    s->max_tp = -1.36;
    s->ui = -1;
    as_mix_defaults(AS_VOICE_PULSE, &s->mix);
}

AS_COLD as_score *as_score_preset(int i) {
    const as_preset *p = as_preset_get(i);
    as_score *s;
    int v;
    if (!p) return NULL;
    s = (as_score *)malloc(sizeof *s);
    if (!s) return NULL;
    score_defaults(s);
    snprintf(s->title, sizeof s->title, "%s", p->title);
    if (p->series == 'A') {
        load_src(s, &OBSIDIAN);
        s->key_root = 9;
        s->key_mode = 2;
        s->seed = 2085;
        s->style = AS_STYLE_TIGHT;
    } else {
        load_src(s, &GLASSLINE);
        s->key_root = 0;
        s->key_mode = 0;
        s->seed = 1085;
        s->style = (i == 4) ? AS_STYLE_TIGHT : AS_STYLE_PUNCHY;
    }
    for (v = 0; v < AS_VOICE_COUNT; v++)
        if (!strcmp(p->voice, as_voice_names[v])) s->voice = v;
    as_mix_defaults(s->voice, &s->mix);
    default_sting(s);
    s->ui = AS_UI_NONE;
    s->length = 23.2;
    s->length_set = 1;
    as_key_name(s->key_root, s->key_mode, s->key_name, sizeof s->key_name);
    return s;
}

AS_COLD void as_score_free(as_score *s) { free(s); }

/* ------------------------------------------------------------------ timing */

AS_COLD void as_score_timing(const as_score *s, as_timing *t) {
    t->bar = 240.0 / s->bpm;
    t->eighth = t->bar / 8;
    t->k = t->bar / 2.0;
    t->a1 = t->bar;
    t->a2b = 2 * t->bar;
    t->act2 = s->act2 * t->bar;
    t->act3 = s->act3 * t->bar;
    t->mid = .5 * (t->act2 + t->act3);
    t->end = s->nbars * t->bar;
    t->length = s->length_set ? s->length : t->end + 1.6 * t->bar;
    t->frames = as_len(t->length);
}

/* ------------------------------------------------------------------ the parser */

typedef struct parser {
    const char *p, *end;
    int line;
    char *err;
    size_t errcap;
    int failed;
} parser;

AS_COLD static AS_NOINLINE int fail(parser *ps, const char *msg, const char *detail) {
    if (!ps->failed) {
        if (detail) snprintf(ps->err, ps->errcap, "line %d: %s '%.40s'", ps->line, msg, detail);
        else snprintf(ps->err, ps->errcap, "line %d: %s", ps->line, msg);
        ps->failed = 1;
    }
    return -1;
}

/* a decimal number: [+-]digits[.digits][e[+-]digits], at most 17 significant digits and an
 * exponent within 22 of them: then mantissa * 10^e is one correctly rounded operation */
AS_COLD static AS_NOINLINE int parse_num(const char *s, double *out) {
    static const double P10[23] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
                                   1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    int neg = 0, digits = 0, frac = 0, ex = 0, exneg = 0, exd = 0, seen = 0;
    uint64_t m = 0;
    if (*s == '+' || *s == '-') neg = *s++ == '-';
    while ((*s >= '0' && *s <= '9') || (*s == '.' && !frac)) {
        if (*s == '.') {
            frac = 1;
            s++;
            continue;
        }
        seen = 1;
        if (m || *s != '0') {
            if (digits >= 17) return -1;
            m = m * 10 + (uint64_t)(*s - '0');
            digits++;
        }
        if (frac) ex--;
        s++;
    }
    if (!seen) return -1;
    if (*s == 'e' || *s == 'E') {
        int e = 0;
        s++;
        if (*s == '+' || *s == '-') exneg = *s++ == '-';
        while (*s >= '0' && *s <= '9') {
            if (++exd > 3) return -1;
            e = e * 10 + (*s++ - '0');
        }
        if (!exd) return -1;
        ex += exneg ? -e : e;
    }
    if (*s) return -1;
    if (m == 0) {
        *out = 0;
        return 0;
    }
    if (ex < -22 || ex > 22) return -1;
    *out = ex < 0 ? (double)m / P10[-ex] : (double)m * P10[ex];
    if (neg) *out = -*out;
    return 0;
}

/* a MIDI note: 0-127, or a name: C4 = 60, C#4, Db4, Bb-1 */
AS_COLD static AS_NOINLINE int parse_note(const char *s, int *out) {
    static const int pcs[7] = {9, 11, 0, 2, 4, 5, 7}; /* A B C D E F G */
    double v;
    if ((*s >= 'A' && *s <= 'G') || (*s >= 'a' && *s <= 'g')) {
        int pc = pcs[lower((unsigned char)*s) - 'a'], oct = 0, neg = 0, nd = 0;
        s++;
        if (*s == '#') {
            pc++;
            s++;
        } else if (*s == 'b') {
            pc--;
            s++;
        }
        if (*s == '-') {
            neg = 1;
            s++;
        }
        while (*s >= '0' && *s <= '9') {
            if (++nd > 1) return -1;
            oct = oct * 10 + (*s++ - '0');
        }
        if (!nd || *s) return -1;
        if (neg) oct = -oct;
        *out = 12 * (oct + 1) + pc;
        return (*out >= 0 && *out <= 127) ? 0 : -1;
    }
    if (parse_num(s, &v) || !(v >= 0 && v <= 127) || v != (double)(int)v) return -1; /* in range before the cast */
    *out = (int)v;
    return 0;
}

AS_COLD static AS_NOINLINE int parse_notes(const char *s, int *out, int maxn, int *n) {
    char tok[16];
    int k = 0;
    while (*s) {
        size_t len = 0;
        while (s[len] && s[len] != ',') len++;
        if (len == 0 || len >= sizeof tok || k >= maxn) return -1;
        memcpy(tok, s, len);
        tok[len] = 0;
        if (parse_note(tok, &out[k])) return -1;
        k++;
        s += len;
        if (*s == ',') {
            s++;
            if (!*s) return -1;
        }
    }
    *n = k;
    return k ? 0 : -1;
}

#define MAX_TOK 24
#define LINE_MAX_BYTES 1024

/* splits a line into words (a "quoted" word may hold spaces); returns the count, -1 on error */
AS_COLD static int tokenize(char *line, char **tok, int max) {
    int n = 0;
    char *p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') break;
        if (n >= max) return -1;
        if (*p == '"') {
            char *w = ++p, *o = p;
            while (*p && *p != '"') {
                if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
                *o++ = *p++;
            }
            if (*p != '"') return -1;
            p++;
            *o = 0;
            tok[n++] = w - 1; /* keep the quote mark as a flag */
            w[-1] = '"';
            if (*p && *p != ' ' && *p != '\t') return -1;
            if (*p) *p++ = 0;
            continue;
        }
        tok[n++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) *p++ = 0;
    }
    return n;
}

AS_COLD static AS_NOINLINE int want_num(parser *ps, const char *s, double lo, double hi, double *out, const char *what) {
    if (parse_num(s, out)) return fail(ps, "not a number:", s);
    if (*out < lo || *out > hi) {
        char m[96];
        snprintf(m, sizeof m, "%s out of range (%g .. %g):", what, lo, hi);
        return fail(ps, m, s);
    }
    return 0;
}

AS_COLD static AS_NOINLINE int want_note(parser *ps, const char *s, int lo, int hi, int *out, const char *what) {
    if (parse_note(s, out)) return fail(ps, "not a note (0-127 or a name like A2, C#4):", s);
    if (*out < lo || *out > hi) {
        char m[96];
        snprintf(m, sizeof m, "%s out of range (%d .. %d):", what, lo, hi);
        return fail(ps, m, s);
    }
    return 0;
}

AS_COLD static AS_NOINLINE int want_notes(parser *ps, const char *s, int lo, int hi, int *out, int minn, int maxn, int *n, const char *what) {
    int k;
    if (parse_notes(s, out, maxn, n) || *n < minn) {
        char m[96];
        snprintf(m, sizeof m, "%s: %d to %d notes separated by commas:", what, minn, maxn);
        return fail(ps, m, s);
    }
    for (k = 0; k < *n; k++)
        if (out[k] < lo || out[k] > hi) {
            char m[96];
            snprintf(m, sizeof m, "%s: a note out of range (%d .. %d):", what, lo, hi);
            return fail(ps, m, s);
        }
    return 0;
}

/* key=value */
AS_COLD static AS_NOINLINE int split_kv(char *t, char **k, char **v) {
    char *e = strchr(t, '=');
    if (!e || e == t || !e[1]) return -1;
    *e = 0;
    *k = t;
    *v = e + 1;
    return 0;
}

AS_COLD static AS_NOINLINE int find_word(const char *const *names, int n, const char *w) {
    int i;
    for (i = 0; i < n; i++)
        if (ieq(names[i], w)) return i;
    return -1;
}

static const char *const CUE_NAMES[AS_CUE_TYPES] = {"tick", "click", "chime", "crown", "latch", "keys"};
static const char *const ROLE_NAMES[AS_SFX_ROLES] = {"logo", "copy", "qr", "save"};
static const char *const UI_NAMES[AS_UI_COUNT] = {"none", "otp", "beam", "entropy", "ui", "custom"};

AS_COLD const char *as_ui_name(int ui) { return (ui >= 0 && ui < AS_UI_COUNT) ? UI_NAMES[ui] : "?"; }
AS_COLD int as_ui_find(const char *name) { return name ? find_word(UI_NAMES, AS_UI_COUNT, name) : -1; }

AS_COLD static AS_NOINLINE int parse_cue(parser *ps, char **tok, int nt, as_score *s) {
    as_sfx_cue *c;
    double at;
    int type, i;
    if (s->ncues >= AS_MAX_CUES) return fail(ps, "too many cues (256 at most)", NULL);
    if (nt < 3) return fail(ps, "cue <seconds> <tick|click|chime|crown|latch|keys> [key=value ...]", NULL);
    if (want_num(ps, tok[1], 0, AS_MAX_SECONDS, &at, "cue time")) return -1;
    type = find_word(CUE_NAMES, AS_CUE_TYPES, tok[2]);
    if (type < 0) return fail(ps, "unknown cue type:", tok[2]);
    c = &s->cues[s->ncues];
    c->at = at;
    c->type = type;
    /* defaults: the otp sheet's levels */
    switch (type) {
    case AS_CUE_TICK: c->a = 2400; c->b = .24; c->c = 0; break;
    case AS_CUE_CLICK: c->a = 1950; c->b = .30; c->c = 0; break;
    case AS_CUE_CHIME: c->a = AS_SFX_LOGO; c->b = 0; c->c = .27; break;
    case AS_CUE_CROWN: c->a = 14; c->b = .52; c->c = 1; break;
    case AS_CUE_LATCH: c->a = 0; c->b = 0; c->c = 1; break;
    default: c->a = 8; c->b = .25; c->c = .26; break;
    }
    for (i = 3; i < nt; i++) {
        char *k, *v;
        double x;
        if (split_kv(tok[i], &k, &v)) return fail(ps, "expected key=value:", tok[i]);
        if (type == AS_CUE_CHIME && ieq(k, "role")) {
            int r = find_word(ROLE_NAMES, AS_SFX_ROLES, v);
            if (r < 0) return fail(ps, "chime role must be logo, copy, qr or save:", v);
            c->a = r;
            c->b = 0;
            continue;
        }
        if ((type == AS_CUE_TICK || type == AS_CUE_CLICK) && ieq(k, "f")) {
            if (want_num(ps, v, 100, 16000, &c->a, "f")) return -1;
        } else if ((type == AS_CUE_TICK || type == AS_CUE_CLICK) && ieq(k, "amp")) {
            if (want_num(ps, v, 0, 1, &c->b, "amp")) return -1;
        } else if (type == AS_CUE_CHIME && (ieq(k, "f1") || ieq(k, "f2"))) {
            if (want_num(ps, v, 100, 16000, &x, k)) return -1;
            if (ieq(k, "f1")) c->a = x;
            else c->b = x;
        } else if ((type == AS_CUE_CHIME || type == AS_CUE_KEYS) && ieq(k, "amp")) {
            if (want_num(ps, v, 0, 1, &c->c, "amp")) return -1;
        } else if ((type == AS_CUE_CROWN || type == AS_CUE_KEYS) && ieq(k, "n")) {
            if (want_num(ps, v, 1, 64, &x, "n") || x != (double)(int)x) return fail(ps, "n must be a whole number 1-64:", v);
            c->a = x;
        } else if (type == AS_CUE_CROWN && ieq(k, "span")) {
            if (want_num(ps, v, 0, 4, &c->b, "span")) return -1;
        } else if (type == AS_CUE_KEYS && ieq(k, "step")) {
            if (want_num(ps, v, .01, 4, &c->b, "step")) return -1;
        } else if ((type == AS_CUE_CROWN || type == AS_CUE_LATCH) && ieq(k, "gain")) {
            if (want_num(ps, v, 0, 4, &c->c, "gain")) return -1;
        } else {
            return fail(ps, "unknown cue parameter:", k);
        }
    }
    if (type == AS_CUE_CHIME && ((c->b > 0) != (c->a >= 100)))
        return fail(ps, "a chime takes role=... or both f1= and f2=", NULL);
    s->ncues++;
    return 0;
}

AS_COLD static AS_NOINLINE int parse_bar_fields(parser *ps, char **tok, int nt, int first, as_bar *b, int *have, int is_reply, as_reply *rp) {
    int i, n;
    for (i = first; i < nt; i++) {
        char *k, *v;
        if (split_kv(tok[i], &k, &v)) return fail(ps, "expected key=value:", tok[i]);
        if (ieq(k, "root")) {
            if (want_note(ps, v, 12, 72, is_reply ? &rp->root : &b->root, "root")) return -1;
            *have |= 1;
        } else if (ieq(k, "arp") && !is_reply) {
            if (want_notes(ps, v, 24, 108, b->arp, 8, 8, &n, "arp")) return -1;
            *have |= 2;
        } else if (ieq(k, "chord")) {
            if (want_notes(ps, v, 12, 96, is_reply ? rp->chord : b->chord, 2, AS_MAX_CHORD,
                           is_reply ? &rp->nchord : &b->nchord, "chord"))
                return -1;
            *have |= 4;
        } else if (ieq(k, "top")) {
            if (want_note(ps, v, 24, 108, is_reply ? &rp->top : &b->top, "top")) return -1;
            *have |= 8;
        } else if (ieq(k, "chimes") && !is_reply) {
            if (want_notes(ps, v, 36, 108, b->chimes, 1, 2, &b->nchimes, "chimes")) return -1;
            *have |= 16;
        } else {
            return fail(ps, "unknown field:", k);
        }
    }
    return 0;
}

AS_COLD static int parse_line(parser *ps, char *line, as_score *s, int *seen_header, unsigned char *bar_seen, int *acts_set) {
    char *tok[MAX_TOK];
    int nt = tokenize(line, tok, MAX_TOK), i;
    const char *w;
    double x;
    if (nt < 0) return fail(ps, "malformed line (an unclosed quote or too many words)", NULL);
    if (nt == 0) return 0;
    w = tok[0];
    if (!*seen_header) {
        if (!ieq(w, "asynth") || nt != 2 || strcmp(tok[1], "1")) return fail(ps, "the first statement must be 'asynth 1'", NULL);
        *seen_header = 1;
        return 0;
    }
    if (ieq(w, "title")) {
        size_t len;
        const char *t;
        if (nt != 2) return fail(ps, "title \"...\" (quote a title with spaces)", NULL);
        t = tok[1][0] == '"' ? tok[1] + 1 : tok[1];
        len = strlen(t);
        if (len == 0 || len >= sizeof s->title) return fail(ps, "title: 1 to 95 bytes", NULL);
        for (i = 0; t[i]; i++)
            if ((unsigned char)t[i] < 0x20 || t[i] == 0x7F) return fail(ps, "title: control character", NULL);
        memcpy(s->title, t, len + 1);
    } else if (ieq(w, "bpm")) {
        if (nt != 2 || want_num(ps, tok[1], 40, 240, &s->bpm, "bpm")) return fail(ps, "bpm <40-240>", NULL);
    } else if (ieq(w, "length")) {
        if (nt != 2 || want_num(ps, tok[1], 1, AS_MAX_SECONDS, &s->length, "length")) return fail(ps, "length <seconds, 1-300>", NULL);
        s->length_set = 1;
    } else if (ieq(w, "key")) {
        int root = -1, mode = 0;
        if (nt < 2 || nt > 3) return fail(ps, "key <C .. B> [minor|major|dorian|...]", NULL);
        for (i = 0; i < 12; i++)
            if (ieq(tok[1], NOTE_NAMES[i])) root = i;
        if (root < 0) {
            static const char *const alt[12] = {"B#", "Db", "D", "D#", "Fb", "E#", "Gb", "G", "G#", "A", "A#", "Cb"};
            for (i = 0; i < 12; i++)
                if (ieq(tok[1], alt[i])) root = i;
        }
        if (root < 0) return fail(ps, "key: unknown tonic:", tok[1]);
        if (nt == 3) {
            mode = find_word(MODES, 7, tok[2]);
            if (mode < 0) mode = ieq(tok[2], "aeolian") ? 0 : ieq(tok[2], "ionian") ? 1 : -1;
            if (mode < 0) return fail(ps, "key: unknown mode:", tok[2]);
        }
        s->key_root = root;
        s->key_mode = mode;
    } else if (ieq(w, "voice")) {
        int v = nt == 2 ? find_word(as_voice_names, AS_VOICE_COUNT, tok[1]) : -1;
        if (v < 0) return fail(ps, "voice: pulse, felt_ep, fm_glass, low_brass, twin_saw, clav_pluck or poly_horizon", NULL);
        s->voice = v;
    } else if (ieq(w, "style")) {
        if (nt == 2 && ieq(tok[1], "tight")) s->style = AS_STYLE_TIGHT;
        else if (nt == 2 && ieq(tok[1], "punchy")) s->style = AS_STYLE_PUNCHY;
        else return fail(ps, "style: tight or punchy", NULL);
    } else if (ieq(w, "seed")) {
        if (nt != 2 || want_num(ps, tok[1], 0, 9007199254740991.0, &x, "seed") || x != (double)(int64_t)x)
            return fail(ps, "seed <a whole number>", NULL);
        s->seed = (uint64_t)x;
    } else if (ieq(w, "target_lufs")) {
        if (nt != 2 || want_num(ps, tok[1], -40, -5, &s->target_lufs, "target_lufs")) return fail(ps, "target_lufs <-40 .. -5>", NULL);
    } else if (ieq(w, "max_tp")) {
        if (nt != 2 || want_num(ps, tok[1], -12, -0.1, &s->max_tp, "max_tp")) return fail(ps, "max_tp <-12 .. -0.1>", NULL);
    } else if (ieq(w, "acts")) {
        double a2, a3;
        if (nt != 3 || want_num(ps, tok[1], 1, 62, &a2, "act 2") || want_num(ps, tok[2], 2, 63, &a3, "act 3") ||
            a2 != (double)(int)a2 || a3 != (double)(int)a3)
            return fail(ps, "acts <bar of act 2> <bar of act 3>", NULL);
        s->act2 = (int)a2;
        s->act3 = (int)a3;
        *acts_set = 1;
    } else if (ieq(w, "ui")) {
        int u = nt == 2 ? find_word(UI_NAMES, AS_UI_COUNT, tok[1]) : -1;
        if (u < 0) return fail(ps, "ui: none, otp, beam, entropy, ui or custom", NULL);
        s->ui = u;
    } else if (ieq(w, "bar")) {
        int have = 0;
        as_bar b;
        if (nt < 2 || want_num(ps, tok[1], 0, AS_MAX_BARS - 1, &x, "bar index") || x != (double)(int)x)
            return fail(ps, "bar <0-63> root=.. arp=.. chord=.. top=.. chimes=..", NULL);
        memset(&b, 0, sizeof b);
        if (parse_bar_fields(ps, tok, nt, 2, &b, &have, 0, NULL)) return -1;
        if (have != 31) return fail(ps, "a bar needs root=, arp= (8 notes), chord=, top= and chimes=", NULL);
        if (bar_seen[(int)x]) return fail(ps, "bar given twice:", tok[1]);
        bar_seen[(int)x] = 1;
        s->bars[(int)x] = b;
    } else if (ieq(w, "reply")) {
        int have = 0;
        as_reply r;
        if (s->nreplies >= AS_MAX_REPLIES) return fail(ps, "too many replies", NULL);
        if (nt < 2 || want_num(ps, tok[1], 1, 8 * AS_MAX_BARS - 1, &x, "eighth index") || x != (double)(int)x)
            return fail(ps, "reply <eighth index> root=.. chord=.. top=..", NULL);
        memset(&r, 0, sizeof r);
        r.idx = (int)x;
        if (parse_bar_fields(ps, tok, nt, 2, NULL, &have, 1, &r)) return -1;
        if (have != (1 | 4 | 8)) return fail(ps, "a reply needs root=, chord= and top=", NULL);
        for (i = 0; i < s->nreplies; i++)
            if (s->replies[i].idx == r.idx) return fail(ps, "reply given twice:", tok[1]);
        s->replies[s->nreplies++] = r;
    } else if (ieq(w, "accent")) {
        as_accent a;
        int m;
        if (s->naccents >= AS_MAX_ACCENTS) return fail(ps, "too many accents (64 at most)", NULL);
        if (nt != 4 || want_num(ps, tok[1], 0, AS_MAX_BARS, &a.at, "accent position (bars)") ||
            want_note(ps, tok[2], 36, 108, &m, "accent note") || want_num(ps, tok[3], 0, .5, &a.g, "accent gain"))
            return fail(ps, "accent <bars> <note> <gain>", NULL);
        a.m = m;
        s->accents[s->naccents++] = a;
    } else if (ieq(w, "sting")) {
        int have = 0, n = 0;
        for (i = 1; i < nt; i++) {
            char *k, *v;
            if (split_kv(tok[i], &k, &v)) return fail(ps, "expected key=value:", tok[i]);
            if (ieq(k, "root")) {
                if (want_note(ps, v, 12, 72, &s->sting_root, "sting root")) return -1;
                have |= 1;
            } else if (ieq(k, "chord")) {
                if (want_notes(ps, v, 36, 108, s->sting_chord, 1, 4, &n, "sting chord")) return -1;
                s->nsting = n;
                have |= 2;
            } else {
                return fail(ps, "unknown field:", k);
            }
        }
        if (have != 3) return fail(ps, "sting root=.. chord=..", NULL);
    } else if (ieq(w, "mix")) {
        if (nt < 2) return fail(ps, "mix <name=value> ...", NULL);
        for (i = 1; i < nt; i++) {
            char *k, *v;
            int f;
            double lo = 0, hi = 4;
            if (split_kv(tok[i], &k, &v)) return fail(ps, "expected key=value:", tok[i]);
            f = find_word(as_mix_names, AS_MIX_COUNT, k);
            if (f < 0) return fail(ps, "unknown mix parameter:", k);
            if (f == AS_MIX_CUT) hi = 20000;
            if (f == AS_MIX_DRIVE) hi = 10;
            if (f == AS_MIX_KEEP || f == AS_MIX_ECHO) hi = 1;
            if (f == AS_MIX_SPACE) hi = 4;
            if (want_num(ps, v, lo, hi, as_mix_field(&s->mix, f), k)) return -1;
            s->mix_given |= 1u << f;
            if (f == AS_MIX_CUT && *as_mix_field(&s->mix, f) > 0 && *as_mix_field(&s->mix, f) < 500)
                return fail(ps, "cut: 0 (off) or 500 - 20000 Hz:", v);
            if (f == AS_MIX_SPACE && *as_mix_field(&s->mix, f) > 0 && *as_mix_field(&s->mix, f) < .2)
                return fail(ps, "space: 0 (off) or 0.2 - 4 s:", v);
        }
        s->mix_set = 1;
    } else if (ieq(w, "cue")) {
        return parse_cue(ps, tok, nt, s);
    } else {
        return fail(ps, "unknown statement:", w);
    }
    return ps->failed ? -1 : 0;
}

AS_COLD as_score *as_score_parse(const char *text, size_t len, char *err, size_t errcap) {
    parser ps;
    as_score *s;
    char line[LINE_MAX_BYTES + 2], dummy[8];
    unsigned char bar_seen[AS_MAX_BARS];
    int header = 0, acts_set = 0, i;
    if (!err || errcap == 0) {
        err = dummy;
        errcap = sizeof dummy;
    }
    err[0] = 0;
    if (!text) {
        snprintf(err, errcap, "no text");
        return NULL;
    }
    if (len > (1u << 20)) {
        snprintf(err, errcap, "the score is larger than 1 MiB");
        return NULL;
    }
    s = (as_score *)malloc(sizeof *s);
    if (!s) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    score_defaults(s);
    memset(bar_seen, 0, sizeof bar_seen);
    ps.p = text;
    ps.end = text + len;
    ps.line = 0;
    ps.err = err;
    ps.errcap = errcap;
    ps.failed = 0;
    /* a UTF-8 byte order mark is allowed */
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) ps.p += 3;
    while (ps.p < ps.end && !ps.failed) {
        size_t n = 0;
        ps.line++;
        while (ps.p + n < ps.end && ps.p[n] != '\n') {
            if (n >= LINE_MAX_BYTES) {
                fail(&ps, "line longer than 1024 bytes", NULL);
                break;
            }
            n++;
        }
        if (ps.failed) break;
        memcpy(line, ps.p, n);
        line[n] = 0;
        ps.p += n + (ps.p + n < ps.end ? 1 : 0); /* past the line and its newline */
        if (n && line[n - 1] == '\r') line[--n] = 0;
        for (i = 0; i < (int)n; i++)
            if (line[i] == 0 || ((unsigned char)line[i] < 0x20 && line[i] != '\t')) {
                fail(&ps, "control character in the text", NULL);
                break;
            }
        if (ps.failed) break;
        parse_line(&ps, line, s, &header, bar_seen, &acts_set);
    }
    if (!ps.failed && !header) fail(&ps, "empty score: the first statement must be 'asynth 1'", NULL);
    if (!ps.failed) {
        /* bars 0 .. n-1, all of them */
        int nb = 0;
        for (i = 0; i < AS_MAX_BARS; i++)
            if (bar_seen[i]) nb = i + 1;
        for (i = 0; i < nb; i++)
            if (!bar_seen[i]) {
                snprintf(err, errcap, "bar %d is missing (bars must run from 0)", i);
                ps.failed = 1;
                break;
            }
        if (!ps.failed && nb < 4) {
            snprintf(err, errcap, "a score needs at least 4 bars (bar 0 .. bar 3)");
            ps.failed = 1;
        }
        if (!ps.failed) {
            s->nbars = nb;
            if (!acts_set) {
                s->act2 = nb >= 10 ? 4 : (nb * 2 + 2) / 5;
                if (s->act2 < 1) s->act2 = 1;
                s->act3 = nb - 2 > s->act2 ? nb - 2 : s->act2 + 1;
            }
            if (s->act2 < 1 || s->act3 <= s->act2 || s->act3 >= nb) {
                snprintf(err, errcap, "acts: need 1 <= act 2 < act 3 < bars (%d)", nb);
                ps.failed = 1;
            }
        }
        for (i = 0; !ps.failed && i < s->nreplies; i++)
            if (s->replies[i].idx >= 8 * nb) {
                snprintf(err, errcap, "reply %d is past the last bar", s->replies[i].idx);
                ps.failed = 1;
            }
        for (i = 0; !ps.failed && i < s->naccents; i++)
            if (s->accents[i].at > nb) {
                snprintf(err, errcap, "accent at bar %g is past the end", s->accents[i].at);
                ps.failed = 1;
            }
    }
    if (!ps.failed) {
        as_timing t;
        /* sort replies by index (stable: indices are unique) */
        int a, b;
        for (a = 1; a < s->nreplies; a++)
            for (b = a; b > 0 && s->replies[b - 1].idx > s->replies[b].idx; b--) {
                as_reply tmp = s->replies[b];
                s->replies[b] = s->replies[b - 1];
                s->replies[b - 1] = tmp;
            }
        if (!s->nsting) default_sting(s);
        as_score_timing(s, &t);
        if (t.length > AS_MAX_SECONDS || t.end + .5 > t.length) {
            snprintf(err, errcap, "length %.3f s: the score needs %.3f s (its last bar line plus 0.5 s) and at most 300 s",
                     t.length, t.end + .5);
            ps.failed = 1;
        }
        for (i = 0; !ps.failed && i < s->ncues; i++)
            if (s->cues[i].at >= t.length) {
                snprintf(err, errcap, "cue at %.3f s is past the end (%.3f s)", s->cues[i].at, t.length);
                ps.failed = 1;
            }
        if (s->ui < 0) s->ui = s->ncues ? AS_UI_CUSTOM : AS_UI_NONE;
        if (!ps.failed && s->ui == AS_UI_CUSTOM && !s->ncues) {
            snprintf(err, errcap, "ui custom needs cue lines");
            ps.failed = 1;
        }
    }
    if (ps.failed) {
        free(s);
        return NULL;
    }
    /* the voice's mix defaults, under the parameters the score named */
    {
        as_mix m;
        as_mix_defaults(s->voice, &m);
        for (i = 0; i < AS_MIX_COUNT; i++)
            if (s->mix_given & (1u << i)) *as_mix_field(&m, i) = *as_mix_field(&s->mix, i);
        s->mix = m;
    }
    as_key_name(s->key_root, s->key_mode, s->key_name, sizeof s->key_name);
    return s;
}

AS_COLD as_score *as_score_load(const char *path, char *err, size_t errcap) {
    char *buf;
    size_t n;
    as_score *s;
    char dummy[8];
    int rc;
    if (!err || !errcap) {
        err = dummy;
        errcap = sizeof dummy;
    }
    /* a buffer of the file's size, a file over 1 MiB refused before any allocation */
    rc = as_os_read_file(path, (size_t)1 << 20, &buf, &n);
    if (rc == AS_ERR_ARG) {
        snprintf(err, errcap, "%s is larger than 1 MiB", path);
        return NULL;
    }
    if (rc == AS_ERR_NOMEM) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    if (rc) {
        snprintf(err, errcap, "cannot open %s", path);
        return NULL;
    }
    s = as_score_parse(buf, n, err, errcap);
    free(buf);
    return s;
}

/* ------------------------------------------------------------------ the writer */

typedef struct wbuf { char *p; size_t cap, len; } wbuf;
AS_COLD static void wputs(wbuf *w, const char *s) {
    size_t n = strlen(s);
    if (w->p && w->len + n < w->cap) memcpy(w->p + w->len, s, n + 1);
    else if (w->p && w->len < w->cap) w->p[w->len] = 0;
    w->len += n;
}
/* the shortest decimal that reads back as v */
AS_COLD static const char *num(double v, char *b, size_t cap) {
    int prec;
    /* plain decimals first (120, 0.03, -12.8), the exponent form only when they cannot */
    for (prec = 0; prec <= 12; prec++) {
        double back;
        char *c;
        snprintf(b, cap, "%.*f", prec, v);
        for (c = b; *c; c++)
            if (*c == ',') *c = '.';
        if (!parse_num(b, &back) && back == v) return b;
    }
    for (prec = 1; prec <= 17; prec++) {
        double back;
        char *c;
        snprintf(b, cap, "%.*g", prec, v);
        for (c = b; *c; c++)
            if (*c == ',') *c = '.';
        if (!parse_num(b, &back) && back == v) return b;
    }
    return b;
}

AS_COLD size_t as_score_write(const as_score *s, char *out, size_t cap) {
    wbuf w;
    char line[1100], a[40], b[40], c[40];
    int i, k;
    as_mix def;
    w.p = out;
    w.cap = cap;
    w.len = 0;
    if (out && cap) out[0] = 0;
    wputs(&w, "asynth 1\n");
    {
        char t[200], *o = t;
        const char *p = s->title;
        while (*p && o < t + sizeof t - 3) {
            if (*p == '"' || *p == '\\') *o++ = '\\';
            *o++ = *p++;
        }
        *o = 0;
        snprintf(line, sizeof line, "title \"%s\"\n", t);
        wputs(&w, line);
    }
    snprintf(line, sizeof line, "bpm %s\n", num(s->bpm, a, sizeof a));
    wputs(&w, line);
    if (s->length_set) {
        snprintf(line, sizeof line, "length %s\n", num(s->length, a, sizeof a));
        wputs(&w, line);
    }
    snprintf(line, sizeof line, "key %s %s\n", NOTE_NAMES[s->key_root], MODES[s->key_mode]);
    wputs(&w, line);
    snprintf(line, sizeof line, "voice %s\nstyle %s\nseed %llu\n", as_voice_names[s->voice],
             s->style == AS_STYLE_PUNCHY ? "punchy" : "tight", (unsigned long long)s->seed);
    wputs(&w, line);
    snprintf(line, sizeof line, "target_lufs %s\nmax_tp %s\nacts %d %d\nui %s\n", num(s->target_lufs, a, sizeof a),
             num(s->max_tp, b, sizeof b), s->act2, s->act3, UI_NAMES[s->ui]);
    wputs(&w, line);
    wputs(&w, "\n");
    for (i = 0; i < s->nbars; i++) {
        const as_bar *br = &s->bars[i];
        char tmp[64];
        snprintf(line, sizeof line, "bar %d root=%d arp=", i, br->root);
        for (k = 0; k < 8; k++) {
            snprintf(tmp, sizeof tmp, k ? ",%d" : "%d", br->arp[k]);
            strcat(line, tmp);
        }
        strcat(line, " chord=");
        for (k = 0; k < br->nchord; k++) {
            snprintf(tmp, sizeof tmp, k ? ",%d" : "%d", br->chord[k]);
            strcat(line, tmp);
        }
        snprintf(tmp, sizeof tmp, " top=%d chimes=", br->top);
        strcat(line, tmp);
        for (k = 0; k < br->nchimes; k++) {
            snprintf(tmp, sizeof tmp, k ? ",%d" : "%d", br->chimes[k]);
            strcat(line, tmp);
        }
        strcat(line, "\n");
        wputs(&w, line);
    }
    for (i = 0; i < s->nreplies; i++) {
        const as_reply *r = &s->replies[i];
        char tmp[32];
        snprintf(line, sizeof line, "reply %d root=%d chord=", r->idx, r->root);
        for (k = 0; k < r->nchord; k++) {
            snprintf(tmp, sizeof tmp, k ? ",%d" : "%d", r->chord[k]);
            strcat(line, tmp);
        }
        snprintf(tmp, sizeof tmp, " top=%d\n", r->top);
        strcat(line, tmp);
        wputs(&w, line);
    }
    for (i = 0; i < s->naccents; i++) {
        snprintf(line, sizeof line, "accent %s %d %s\n", num(s->accents[i].at, a, sizeof a), s->accents[i].m,
                 num(s->accents[i].g, b, sizeof b));
        wputs(&w, line);
    }
    snprintf(line, sizeof line, "sting root=%d chord=", s->sting_root);
    for (k = 0; k < s->nsting; k++) {
        char tmp[16];
        snprintf(tmp, sizeof tmp, k ? ",%d" : "%d", s->sting_chord[k]);
        strcat(line, tmp);
    }
    strcat(line, "\n");
    wputs(&w, line);
    /* the mix parameters that differ from the voice's defaults; a score that had a mix line
     * keeps one (it selects the re-orchestration path even for the pulse voice) */
    as_mix_defaults(s->voice, &def);
    {
        int any = 0;
        as_mix m = s->mix;
        line[0] = 0;
        for (i = 0; i < AS_MIX_COUNT; i++)
            if (*as_mix_field(&m, i) != *as_mix_field(&def, i)) {
                char tmp[64];
                snprintf(tmp, sizeof tmp, " %s=%s", as_mix_names[i], num(*as_mix_field(&m, i), a, sizeof a));
                strcat(line, tmp);
                any = 1;
            }
        if (!any && s->mix_set) snprintf(line, sizeof line, " width=%s", num(s->mix.width, a, sizeof a));
        if (any || s->mix_set) {
            wputs(&w, "mix");
            wputs(&w, line);
            wputs(&w, "\n");
        }
    }
    for (i = 0; i < s->ncues; i++) {
        const as_sfx_cue *q = &s->cues[i];
        snprintf(line, sizeof line, "cue %s %s", num(q->at, a, sizeof a), CUE_NAMES[q->type]);
        switch (q->type) {
        case AS_CUE_TICK:
        case AS_CUE_CLICK:
            snprintf(line + strlen(line), sizeof line - strlen(line), " f=%s amp=%s", num(q->a, b, sizeof b), num(q->b, c, sizeof c));
            break;
        case AS_CUE_CHIME:
            if (q->b > 0)
                snprintf(line + strlen(line), sizeof line - strlen(line), " f1=%s f2=%s", num(q->a, b, sizeof b), num(q->b, c, sizeof c));
            else
                snprintf(line + strlen(line), sizeof line - strlen(line), " role=%s", ROLE_NAMES[(int)q->a]);
            snprintf(line + strlen(line), sizeof line - strlen(line), " amp=%s", num(q->c, b, sizeof b));
            break;
        case AS_CUE_CROWN:
            snprintf(line + strlen(line), sizeof line - strlen(line), " n=%d span=%s gain=%s", (int)q->a, num(q->b, b, sizeof b),
                     num(q->c, c, sizeof c));
            break;
        case AS_CUE_LATCH: snprintf(line + strlen(line), sizeof line - strlen(line), " gain=%s", num(q->c, b, sizeof b)); break;
        default:
            snprintf(line + strlen(line), sizeof line - strlen(line), " n=%d step=%s amp=%s", (int)q->a, num(q->b, b, sizeof b),
                     num(q->c, c, sizeof c));
            break;
        }
        strcat(line, "\n");
        wputs(&w, line);
    }
    return w.len;
}

/* ------------------------------------------------------------------ info */

AS_COLD void as_score_get_info(const as_score *s, as_score_info *info) {
    as_timing t;
    as_score_timing(s, &t);
    memset(info, 0, sizeof *info);
    info->title = s->title;
    info->key = s->key_name;
    info->voice = as_voice_names[s->voice];
    info->style = s->style == AS_STYLE_PUNCHY ? "punchy" : "tight";
    info->bpm = s->bpm;
    info->bar_seconds = t.bar;
    info->length = t.length;
    info->end_time = t.end;
    info->target_lufs = s->target_lufs;
    info->max_tp = s->max_tp;
    info->bars = s->nbars;
    info->act2 = s->act2;
    info->act3 = s->act3;
    info->key_root = s->key_root;
    info->ui = s->ui;
    info->cues = s->ncues;
    info->frames = t.frames;
}
