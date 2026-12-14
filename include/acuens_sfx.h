/*
 * acuens_sfx.h - Acuens SFX 1.0, the interaction sounds of the Acuens family as a pure C99
 * micro-library: two files (this header and as_sfx.c), no allocation, no FFT, no libm.
 *
 * Every function adds (mixes) its sound into an interleaved stereo float buffer the caller
 * owns: lr[2 * i] left, lr[2 * i + 1] right, for i < frames, at any sample rate. A sound that
 * starts before 0 or runs past the end is cut at the buffer's edges. Times in seconds,
 * placed on the exact sample round(at * rate).
 *
 *   as_sfx_haptic_tick   a watch-crown detent: 2.1x partial, gone in 22 ms
 *   as_sfx_click         a crisp mechanical click with a fifth above, 55 ms
 *   as_sfx_bell_chime    the two-note rising crystal chime: the second note 65 ms later,
 *                        the right channel 1.0025x sharp for width
 *   as_sfx_crown         a decelerating run of ticks (14 over 0.52 s by default)
 *   as_sfx_latch         the double click of a lock: 1500 Hz, then 920 Hz 45 ms later
 *   as_sfx_keys          keystrokes on a grid (8 every 0.25 s)
 *   as_sfx_key_pair      the two chime notes for a role in any key
 *   as_sfx_mix_cue_pack  a whole product's cue sheet (otp, beam, entropy, ui) on the grid
 *
 * MIT License. See LICENSE.
 */
#ifndef ACUENS_SFX_H
#define ACUENS_SFX_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AS_SFX_VERSION "1.0.0"

void as_sfx_haptic_tick(float *lr, long frames, int rate, double at, double freq, double amp);
void as_sfx_click(float *lr, long frames, int rate, double at, double freq, double amp);
void as_sfx_bell_chime(float *lr, long frames, int rate, double at, double f1, double f2, double amp);
/* ticks k = 0 .. n-1 at at + 0.015 + span (k / (n-1))^1.65, 1800 + 120 k Hz, amp gain (0.22 + 0.06 (1 - k/(n-1))) */
void as_sfx_crown(float *lr, long frames, int rate, double at, int n, double span, double gain);
void as_sfx_latch(float *lr, long frames, int rate, double at, double gain);
/* n clicks every step seconds, 2050 + 170 (k mod 4) Hz */
void as_sfx_keys(float *lr, long frames, int rate, double at, int n, double step, double amp);

/* Chime roles, and their notes in the key whose tonic is pitch class tonic_pc (0 = C ... 9 = A):
 * in C minor logo F5-C6, copy G5-D6, scan G5-G6, save G5-D6; in A minor logo F5-C6, copy
 * A5-E6, scan A5-A6, save B5-E6; other keys take the nearer of the two patterns, transposed. */
enum { AS_SFX_LOGO = 0, AS_SFX_COPY, AS_SFX_QR, AS_SFX_SAVE, AS_SFX_ROLES };
void as_sfx_key_pair(int tonic_pc, int role, double *f1, double *f2);

/* A cue sheet. Parameters by type:
 *   TICK   a: Hz, b: amplitude
 *   CLICK  a: Hz, b: amplitude
 *   CHIME  b == 0: a is a role (AS_SFX_*) in the key; else a and b are the two notes (Hz); c: amplitude
 *   CROWN  a: ticks, b: span (s), c: gain
 *   LATCH  c: gain
 *   KEYS   a: count, b: step (s), c: amplitude */
enum { AS_CUE_TICK = 0, AS_CUE_CLICK, AS_CUE_CHIME, AS_CUE_CROWN, AS_CUE_LATCH, AS_CUE_KEYS, AS_CUE_TYPES };
typedef struct as_sfx_cue { double at; int type; double a, b, c; } as_sfx_cue;

#define AS_SFX_AIR 1 /* flags: a light room (six soft reflections, 11 - 71 ms) around every cue */
/* time_scale multiplies every cue time (2 / the bar length for another tempo); gain every level */
void as_sfx_mix_cues(float *lr, long frames, int rate, const as_sfx_cue *cues, int n, int tonic_pc, double time_scale,
                     double gain, int flags);

enum { AS_SFX_PACK_OTP = 1, AS_SFX_PACK_BEAM = 2, AS_SFX_PACK_ENTROPY = 3, AS_SFX_PACK_UI = 4 };
/* the built-in cue sheet of a product (120 BPM: a bar is 2 s); returns its length, 0 if unknown */
int as_sfx_pack(int pack, const as_sfx_cue **cues);
void as_sfx_mix_cue_pack(float *lr, long frames, int rate, int pack, int tonic_pc, double time_scale, int flags);

#ifdef __cplusplus
}
#endif
#endif /* ACUENS_SFX_H */
