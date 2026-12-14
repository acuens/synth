/*
 * as_score.h - the score model shared by the parser (as_score.c) and the renderer
 * (as_render.c).
 *
 * MIT License. See LICENSE.
 */
#ifndef AS_SCORE_H
#define AS_SCORE_H

#include "as_internal.h"
#include "acuens_sfx.h"

#define AS_MAX_BARS 64
#define AS_MAX_CHORD 8
#define AS_MAX_REPLIES 64
#define AS_MAX_ACCENTS 64
#define AS_MAX_CUES 256

typedef struct as_bar {
    int root;            /* the bass note */
    int arp[8];          /* the eighth-note sequence */
    int chord[AS_MAX_CHORD], nchord; /* the held harmony, low to high */
    int top;             /* the glass voice */
    int chimes[2], nchimes;
} as_bar;

typedef struct as_reply { int idx; int root; int chord[AS_MAX_CHORD], nchord; int top; } as_reply;
typedef struct as_accent { double at; int m; double g; } as_accent; /* at: bars */

/* the re-orchestration of a lead voice: levels and colours of the mix */
typedef struct as_mix {
    double drums, fills, bass, keep, lead, glass, strings, choir, end, room, cut, drive, width, punch, echo, space;
} as_mix;
enum {
    AS_MIX_DRUMS, AS_MIX_FILLS, AS_MIX_BASS, AS_MIX_KEEP, AS_MIX_LEAD, AS_MIX_GLASS, AS_MIX_STRINGS, AS_MIX_CHOIR,
    AS_MIX_END, AS_MIX_ROOM, AS_MIX_CUT, AS_MIX_DRIVE, AS_MIX_WIDTH, AS_MIX_PUNCH, AS_MIX_ECHO, AS_MIX_SPACE, AS_MIX_COUNT
};
extern const char *const as_mix_names[AS_MIX_COUNT];
double *as_mix_field(as_mix *m, int i);

enum { AS_STYLE_TIGHT = 0, AS_STYLE_PUNCHY = 1 };

struct as_score {
    char title[96];
    double bpm, length;
    int length_set;
    int key_root, key_mode;
    char key_name[24];
    int voice, style;
    uint64_t seed;
    double target_lufs, max_tp;
    int nbars, act2, act3;
    as_bar bars[AS_MAX_BARS];
    int nreplies;
    as_reply replies[AS_MAX_REPLIES];
    int naccents;
    as_accent accents[AS_MAX_ACCENTS];
    int sting_root, sting_chord[4], nsting;
    as_mix mix;
    int mix_set;      /* any mix line: the re-orchestration path even for the pulse voice */
    unsigned mix_given; /* the parameters a mix line named */
    int ui;           /* AS_UI_* */
    int ncues;
    as_sfx_cue cues[AS_MAX_CUES];
};

/* the edition defaults of a voice */
void as_mix_defaults(int voice, as_mix *m);
const char *as_key_name(int root, int mode, char *buf, size_t cap);

/* derived timing */
typedef struct as_timing {
    double bar, eighth, k; /* k: seconds per reference second (bar / 2) */
    double a1, a2b, act2, mid, act3, end, length;
    long frames;
} as_timing;
void as_score_timing(const as_score *s, as_timing *t);

#endif /* AS_SCORE_H */
