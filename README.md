# Acuens / synth

[中文](README_CN.md)

Procedural music, interaction sounds and a broadcast master in pure C99, written from scratch:
no FFTW, no PortAudio, no libsndfile, no loudness library, no FFmpeg, no C++. It is the audio
base of the Acuens family, next to [Acuens UI](https://github.com/acuens/ui) for pictures.

Three programs share one engine:

- **`acuens-synth`**, a headless audio factory (about 170 KB): a 23.2 s studio master of one of
  the nine original tracks in about 0.3 s, from code alone, ready for a video encoder.
- **`acuens-synth-studio`**, a native 60 fps desk (about 375 KB) drawn by
  [Acuens UI 1.0.0](https://github.com/acuens/ui), pinned in `deps.lock`: listen, compare,
  mute, solo, measure, export.
- **`as_sfx`** (`include/acuens_sfx.h` + `src/as_sfx.c`, under 8 KB of code), the family's
  interaction sounds for any program to embed: no allocation, no FFT, no libm.

## The engine

- **Six DSP primitives** ([architecture](docs/ARCHITECTURE.md)): a radix-2 FFT with
  overlap-add convolution, zero-phase Butterworth shaping and six-band analysis; physical and
  analog-style voices (kicks, a snare with three shell modes, wires, 19 room reflections and a
  gated cloud, hats, toms, a sweep; the pulse sequencer, the bass, glass panes, crystal bells,
  divided strings, and six re-orchestrated leads); the interaction sounds; the score and its
  grid; three FFT rooms (1.67 s hall, 3.44 s climax hall, 0.78 s drum room, plus 0.65 s of air
  for the cues), each channel's impulse at exactly unit L2 energy; the master.
- **A broadcast master that measures itself.** Zero-phase band shaping 24 Hz–17.8 kHz,
  mid/side automation, tanh saturation, a stereo-linked 1 ms lookahead limiter, then
  ITU-R BS.1770-4 loudness (K-weighting, 400 ms blocks, -70 LKFS and -10 LU gates) and 4x
  oversampled true peak, written here, set the final gain:
  `gain_db = min(target_lufs - I, max_tp - TP)`, by default -12.8 LUFS and -1.36 dBTP. The
  meter reads ffmpeg's `ebur128` numbers to the hundredth of a LU on the nine tracks.
- **Zero latency.** Every event lands on the sample `round(t * 48000)`; the shaping filters
  are zero-phase. `--verify-sync` measures the 81 quarter-second beats and the 8 keystrokes of
  the otp cues against the dry rhythm: 0 samples of lag.
- **The same bytes everywhere.** The render path calls no libm transcendental function: its
  sine, cosine, exponential, logarithm and tanh are polynomials evaluated in a fixed order;
  the PRNG is SplitMix64 + xoshiro256**. Built with `-ffp-contract=off`, a score renders to
  the same SHA-256 on every run, with any number of threads, by GCC or Clang.
- **Text scores.** A `.asynth` file is a few dozen lines of plain text a person or an agent can
  write: tempo, key, voice, bars of harmony, answers inside a bar, accents, the sting, the mix,
  and UI cues to the millisecond ([format](docs/SCORE_FORMAT.md)). Every line is checked:
  malformed input, notes out of range, more than 300 s are refused with the line number.

## Build

Linux, macOS (12+), Windows (MinGW-w64 gcc or clang in MSYS2 or Git Bash). Bash 3.2 to 5.

```sh
./build.sh build      # build/acuens-synth and build/acuens-synth-studio (+ build/as_sfx.o)
./build.sh test       # unit tests, the CLI end to end, the studio's self-test and snapshots
./build.sh bench      # render speed
./build.sh audit      # sizes, libraries, hardening, sources, workflows, privacy
```

The desk needs one dependency, [Acuens UI](https://github.com/acuens/ui) 1.0.0, pinned in
`deps.lock` to an immutable commit, its archive and every file used, by SHA-256. The first
build downloads it into `build/_deps/acuens-ui-1.0.0` (curl, or Python where there is no curl)
and checks it before anything is kept; later builds check the cached files again and download
nothing. Offline, or with a checkout of your own: `ACUENS_UI_DIR=/path/to/ui ./build.sh build`
(`./build.sh audit` still requires it to match `deps.lock`). Nothing follows a branch: only
`./build.sh update-deps v1.2.3` moves the pin. The CLI and the engine need nothing at all.

The CLI links only the C library and libm. The studio adds the system's window libraries
(user32, gdi32, imm32, shell32, dwmapi and winmm on Windows; Cocoa and AudioToolbox on macOS);
on Linux it still links only `libc.so.6` and `libm.so.6`: it speaks X11 over its socket and
loads ALSA with `dlopen("libasound.so.2")` when it is there, else it stays silent and
everything else works.

## Use

```sh
acuens-synth list
acuens-synth render A1 -o obsidian_core.wav
acuens-synth render B4 -o flash_otp.wav --ui otp --verify-sync
acuens-synth render presets/custom_demo.asynth -o aurora.wav
acuens-synth render A3 -o - --format raw-f32 | ffmpeg -f f32le -ar 48000 -ac 2 -i - mercury.flac
acuens-synth render-pack out/ --ui beam
acuens-synth analyze any.wav            # or "-": a WAV on standard input
acuens-synth score B1 > my_score.asynth
acuens-synth bench
acuens-synth-studio                       # Space, Home, left/right, S, T, 1-5, Ctrl+O, Ctrl+E
acuens-synth-studio --snapshot shots/     # three PNG screens, no window
```

| code | title | voice | key |
| --- | --- | --- | --- |
| A1 | Obsidian Core | pulse sequencer | A minor (Dorian) |
| A2 | Obsidian Midnight | felt electric piano | A minor (Dorian) |
| A3 | Obsidian Mercury | FM glass | A minor (Dorian) |
| A4 | Obsidian Eclipse | low brass | A minor (Dorian) |
| B1 | Glassline Pure | pulse sequencer | C minor |
| B2 | Glassline Punchy | pulse sequencer, heavier kit | C minor |
| B3 | Glassline Impact | twin saw | C minor |
| B4 | Glassline Flash | clavinet-style pluck | C minor |
| B5 | Glassline Horizon | octave polysynth | C minor |

## Embedding the interaction sounds

```c
#include "acuens_sfx.h"
/* lr: interleaved stereo float, frames long: the sounds are added in place */
as_sfx_bell_chime(lr, frames, 48000, 0.520, 698.46, 1046.50, 0.27);
as_sfx_crown(lr, frames, 48000, 0.0, 14, 0.52, 1.0);
as_sfx_mix_cue_pack(lr, frames, 48000, AS_SFX_PACK_OTP, 9 /* A */, 1.0, AS_SFX_AIR);
```

## License

MIT. The nine scores are original works of this project. [Acuens UI](https://github.com/acuens/ui)
is MIT as well.
