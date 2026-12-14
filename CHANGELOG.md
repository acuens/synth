# Changelog

All notable user-facing changes to this project are documented here.

## v1.0.0

- **Initial release**: a pure C99 procedural music engine with no third-party audio, DSP or math library. Nine original
  tracks (Obsidian A1–A4 in A minor Dorian, Glassline B1–B5 in C minor, 120 BPM, 23.2 s) render from code alone to a
  48 kHz broadcast master at -12.8 LUFS with true peak under -1.0 dBTP, every beat and keystroke on its exact sample.
- **`acuens-synth`**, the headless audio factory: `render` a preset or a plain-text `.asynth` score to 24-bit WAV, 32-bit
  float WAV or raw f32le on stdout (pipe it into a video encoder); `render-pack` all nine with their UI mixes and a
  `manifest.json`; `analyze` any WAV (BS.1770-4 loudness, 4x true peak, six bands); `bench`; `--verify-sync`.
- **`acuens-synth-studio`**, a 60 fps desk drawn by Acuens UI 1.0.0 (pinned in `deps.lock`, fetched and checked on the
  first build): switch tracks, UI cues and cue packs through a 14 ms crossfade without losing the position, live
  oscilloscope, six-band spectrum and waterfall, a draggable overview with the bar lines and five loop zones, mute and
  solo per stem, LUFS and true-peak meters, drop a `.asynth` to hear it with its own cues.
- **`as_sfx`**, the interaction sounds of the Acuens family as a two-file micro-library (no allocation, no FFT, no libm):
  watch-crown ticks, clicks, the two-note crystal chime in any key, and the otp, beam, entropy and ui cue sheets.
- **The same bytes everywhere**: the render path uses its own sine, exponential and logarithm; a score renders to the
  same SHA-256 on every run, with or without threads, built by GCC or Clang.
