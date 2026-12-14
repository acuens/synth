# Acuens Synth: architecture

```text
 .asynth text ──► as_score.c ──► as_render.c ─────────────────────────────────────────────► stems
 (or a preset)    parser,        the form: every event on its sample          rooms          │
                  presets        tasks ─► buses (drums, fills, bass, pulse,  ─► as_reverb.c ─┤
                                          glass, strings, choir, tails, cues)  FFT rooms     │
                                 voices: as_voice.c      cues: as_sfx.c                      ▼
                                 noise, FFT: as_fft.c                       as_master.c ─► WAV / f32le
                                                                            shape, width, tanh,
                                                                            limiter, BS.1770, TP, gain
```

Three programs: `as_cli.c` (the headless factory), `as_studio.c` (the desk, on Acuens UI
1.0.0, pinned in `deps.lock`) and anything that embeds `acuens_sfx.h`. The engine
(`include/acuens_synth.h`, `src/as_*.c` but the programs and platform files) has no platform
header and no libm transcendental call; its files go through the platform layer `as_os.c`
(UTF-8 paths on every system, whole files read into buffers of their own size).

## 1. FFT and the frequency domain (`as_fft.c`)

- **Transform**: iterative radix-2 Cooley-Tukey on split real and imaginary arrays, the first two
  stages as one radix-4 pass with trivial twiddles. One twiddle table serves every size
  (stage `h` holds `exp(-i pi j / h)` at offset `h - 1`; an eighth computed by a Taylor series to
  x^24, the rest by symmetry). The stages whose butterflies stay within 2048 points run chunk by
  chunk in cache, the others two at a time in one pass over the arrays: the same butterflies with
  the same operations, so the same bits, with a fraction of the memory traffic. The inverse is
  `conj(FFT(conj(x))) / n`. Round trip below 1e-15.
- **Two real signals per transform**: left in the real part, right in the imaginary part; the
  spectra separate as `U = (Z[k] + Z*[N-k]) / 2`, `V = (Z[k] - Z*[N-k]) / 2i`.
- **Convolution**: overlap-add with the block size that minimises `blocks * N log N` for the
  impulse length (2^14 to 2^19), a 2048-sample margin on each side for the impulse's ringing.
  A unit impulse comes back with an error of 1e-7.
- **Zero-phase shaping**: the magnitude of a Butterworth of order n, `(1 + (f/hi)^2n)^-1/2`
  times the high-pass `(1 + (lo/f)^2n)^-1/2`, applied as a real, even response to blocks whose
  margin (`4 / fc` seconds each side, the decay of the zero-phase kernel, whose nearest pole is
  `fc / 2` off the real axis) holds the kernel's tails. No delay: transients stay on their samples.
- **Six bands**: Hann-windowed 2^14 blocks at half overlap, two blocks per transform, power
  summed into 20–90, 90–250, 250–700, 700–2500, 2500–8000 and 8000–20000 Hz.
- **Noise bank**: band-limited Gaussian noise for every (lo, hi, order) the voices use, made in
  the frequency domain (random spectra times the band response, one inverse transform for two
  bands), RMS 1, periodic; each hit reads it from a random offset.

## 2. Voices (`as_voice.c`)

Each voice writes a buffer and returns its length; randomness comes from the caller's stream.

- **Kick**: a sine swept by exponentials (large: 48.7 + 132 e^-49t + 27 e^-21t + 450 e^-475t Hz),
  integrated phase, a skin partial, a beater of band noise and a 3.1x partial, `tanh(1.27 x)`.
- **Snare**: three shell modes at 1.0, 1.109 and 2.18 times a falling fundamental, a two-band snap,
  stereo wires, 19 early reflections between 7 and 88 ms with random gains and pans, a narrow-band
  reflection cloud around the drum's pitch, then a 273 ms gate.
- **Hats, toms, shimmers, sweep**: eight inharmonic FM partials and band noise; pitch-falling
  toms through tanh; reversed or forward air; 36 gliding resonators.
- **Pulse**: two detuned band-limited pulse oscillators (17 harmonics, the duty cycle drifting at
  2.7 Hz) plus an FM bite; harmonics by the Chebyshev recurrence
  `sin((k+1)a) = 2 cos(a) sin(ka) - sin((k-1)a)`.
- **Bass**: `1.03 sin a + .76 sin(2a + v) + .68 sin(3a + .18)` plus weighted harmonics 4–25 that
  close with the attack, a pitch scoop, `tanh(.79 x)`.
- **Pane, crystal, ensemble**: three chorused phase-modulated registers; bell partials at 2.003x
  and 1.993x; divided strings of three detuned voices per note, each reading a band-limited
  wavetable of its note (11 harmonics), drift and vibrato as a phase offset.
- **Six leads**: felt electric piano, FM glass, low brass, twin saw, short pluck, octave
  polysynth; each note normalised to the same RMS.

Inner loops use the inlined polynomial kernels; decays are geometric sequences; fixed partials
are turning phasors resynchronised every 4096 samples.

## 3. Interaction sounds (`as_sfx.c`, `acuens_sfx.h`)

Two files, nothing else: a folded Taylor sine, a halving exponential, no allocation. Each
function adds a sound into the caller's interleaved stereo float buffer at `round(at * rate)`,
clipped to the buffer. Chime notes follow the key: C minor and A minor have hand-tuned pairs
(logo F5–C6; copy G5–D6 or A5–E6; scan an octave; save), other tonics transpose the nearer one.
`as_sfx_mix_cue_pack` plays a product's sheet (otp, beam, entropy, ui); `AS_SFX_AIR` adds six
soft reflections (11–71 ms) when no FFT room is at hand. Under 8 KB of code and data.

Embedding: copy the two files, call the functions from your audio callback or offline.

## 4. The score and its grid (`as_score.c`, `as_render.c`)

The parser checks every statement (see `SCORE_FORMAT.md`). The renderer resolves the form against
the score's acts: anchors (bar 1, bar 2, act 2, the middle of act 2, act 3, the stop) plus offsets
in reference seconds scaled by `bar / 2`. Every event's sample is `round(t * 48000)`; the
sequencer's notes are recorded and `verify_sync` checks they sit exactly on the grid, then
measures the transient lag of the master against the dry rhythm (second differences, a 1500-sample
window 3 ms after each beat, the reference prototype's method) and of each keystroke against the
dry cue (the first 10 ms of the click from its onset, before any room answers).

**Determinism with threads**: work is cut into tasks that write buses of their own: drums, fills,
bass, sequencer, glass and chimes (two bar ranges), strings (two), choir (three), the sting, the
cues, the lead; then four ranges of cuts; then the rooms (the halls in two halves, the climax,
the drum room in two halves, the cue air). Bar ranges are balanced by what the bars play, never
by the number of threads, and each task seeds its random streams from what it plays (a bar, a
note, an index). Buses are summed in a fixed order. The host may run the tasks on any number of
threads (`as_executor`); the bits do not change. The longest tasks are started first (the choir, the lead, the
fills), each task zeroes the bus it writes on its own thread, and the element-wise joins and sums (the divided
buses, the stems, the mix sent to the master) run in four ranges: the same expression for each sample whatever
the split, so the same bits.

## 5. Rooms and the stereo field (`as_reverb.c`)

An impulse is two channels of Gaussian noise under `exp(-6.9078 u / rt)` (-60 dB at `rt` after
the predelay), faded in over 18 ms, **each channel scaled to unit L2 energy**, then four early
reflections; the band-pass (order 2) is applied in the convolution's own transform. Each output
channel hears 78 % of its side and 22 % of the other.

| room | rt | band | predelay | send |
| --- | --- | --- | --- | --- |
| hall | 1.67 s | 275–6350 Hz | 18 ms | glass .56, strings .38, choir .57, pulse .145, sting 1.15 |
| climax hall | 3.44 s | 402–4230 Hz | 37 ms | glass .47, choir .53, sting 1.45, opening over the last bar |
| drum room | 0.78 s | 220–6900 Hz | 11 ms | fills .33, kit .10 |
| foley air | 0.65 s | 900–9500 Hz | 12 ms | cues .14 |

Width: `mid + w (x - mid)`; the master automates the side signal per act.

## 6. The master and the meters (`as_master.c`)

1. Zero-phase shaping 24 Hz–17.8 kHz (order 3).
2. Mid/side: `side = (L - R) / 2 * env(t)` added to L, taken from R (wider through the acts).
3. A gain trim per section, then `1.075 tanh(0.976 x)`.
4. The limiter: the peak of every 1 ms block, the gain it needs for a 0.803 ceiling; forward
   release of 0.0095 a block, a backward lookahead attack of 0.042 a block, a 3-block minimum,
   linear interpolation to the samples. Fades: 4 ms in, 320 ms out.
5. **BS.1770-4**: per channel, stage 1 (a +4 dB high shelf near 1681 Hz) and stage 2 (the RLB
   high-pass at 38 Hz) with the recommendation's 48 kHz coefficients (other rates: the same
   analog prototypes through the bilinear transform); 100 ms energies, 400 ms blocks every 100 ms,
   the absolute gate at -70 LKFS, the relative gate 10 LU under the mean of what passed it,
   `L = -0.691 + 10 log10(mean)`. A 1 kHz sine at -3 dBFS in both channels reads -3.01 LUFS.
6. **True peak**: 4x oversampling by a polyphase windowed sinc (16 taps a phase, Kaiser beta 8);
   a window whose largest sample times the filter's largest gain cannot pass the running peak is
   skipped: the result equals evaluating every window.
7. The final gain: `min(target - I, max_tp - TP)` (or a fixed gain, for the desk's mute and solo).

The stems (drums, bass, lead, strings, reverb, ui) sum exactly to what the master receives:
`as_remaster` with all gains at 1 gives the render's master bit for bit.

## 7. The desk (`as_studio.c`)

A worker thread renders the nine tracks (BGM and UI masters, all cores through the executor),
re-renders the UI masters when the cue pack changes, and masters the selected track again from
its stems when a stem is muted or soloed (at the full mix's final gain, so the rest keeps its
level). The audio callback reads the current master under a mutex and crossfades 672 samples
(14 ms) whenever the source changes: a track, the cues on or off, a new mix; the position never
moves. A score of your own with cue lines plays its own cues, whatever the selected pack.

**Threads and memory.** Four kinds of thread share the desk: the UI (frames), the worker
(renders and mixes), the executor's, and the audio device's. A master is an immutable view
(samples, overview peaks, meter blocks) with a reference count kept under the one mutex; each
holder owns a reference: a track's slot, the player's current and crossfading sources, a frame
being drawn, an export being written. A frame takes its references and copies what the other
threads change (the position, playing, each track's state) under the lock, then draws from
those alone. A score and its stems are counted the same way, with a generation per slot: when
a new score replaces yours while the worker renders the old one, the worker keeps the old one
alive until it is done and then drops its result instead of publishing it. The last release
only queues an object; the UI thread and the worker free the queue outside the lock, so the
audio callback never frees anything. A stress test (`build.sh test`, and under ASan + UBSan on
Linux) runs all of them at once for seconds: track switches, mutes and solos, cue packs, seeks,
zones, exports and scores replaced mid-render; then the desk must settle with A1's masters
bit-identical to fresh renders.

The frame (immediate mode, Acuens UI): the title bar (brand, track, tempo, loudness, open,
export, theme, window controls), the shelf (nine tracks and your own, right-click menu,
tooltips), the oscilloscope (40 ms, L and R), six band levels and a 3.2 s waterfall (a 2048-point
spectrum a frame, 64 log bins), the overview with its bar lines, playhead, drag to seek and five
loop zones, the transport, mute and solo, and M / S / TP meters from precomputed 100 ms blocks.

Playback: waveOut (Windows), ALSA through `dlopen` (Linux; none: a silent transport on the clock),
AudioQueue (macOS); one thread owns each stream: on Linux the feeder alone calls ALSA after the
open (it waits at most 40 ms at a time, so a stop request is seen within 40 ms) and the close
joins it before closing the PCM. `--snapshot` draws three screens without a window;
`--selftest [file]` renders a short score with cues and checks the spectrum and the PNG
encoder, and with a score of your own that the desk plays its cues exactly as
`acuens-synth render` does; `--probe-audio N` opens and closes the output N times with the
callback running.

## 8. Platform layers and sizes

| program | Windows | Linux | macOS |
| --- | --- | --- | --- |
| `acuens-synth` | kernel32 + UCRT | libc.so.6, libm.so.6 | libSystem |
| `acuens-synth-studio` | + user32 gdi32 imm32 shell32 dwmapi winmm | libc.so.6, libm.so.6 (X11 by socket, ALSA by dlopen) | + Cocoa, AudioToolbox |

`build.sh audit` holds the CLI under 180 KB (target 150 KB), the desk under 450 KB (target
380 KB), `as_sfx.o` under 12 KB; glibc symbols at most 2.34; PIE, RELRO, BIND_NOW, NX and the
stack protector on Linux; ASLR and DEP on Windows; macOS 12 and an ad-hoc signature.
Code that runs once (parsing, scheduling, printing) is marked cold and compiled for size; the
DSP loops stay optimised for speed. With glibc the CLI, which renders and exits, keeps freed
buffers in the heap (`mallopt`: no mapping and unmapping of each multi-megabyte buffer, whose
page faults and TLB shootdowns would otherwise cost more than the synthesis on several
threads); the resident desk keeps buffers up to 16 MiB and gives back what lies free beyond
64 MiB.

**The dependency.** `deps.lock` pins Acuens UI: repository, version, tag, the commit (40 hex
digits), the archive URL of that commit and its SHA-256, and the SHA-256 of each of the 12
files the desk uses. `build.sh` takes the tree from `ACUENS_UI_DIR`, else from
`build/_deps/acuens-ui-<version>` (checked file by file on every use), else downloads the
pinned archive into `build/_deps/.tmp-<pid>`, checks it, unpacks it, checks every file and moves
the 12 files into place in one rename. `build.sh audit` refuses a `third_party/` directory, a
pin that follows a branch, and a tree in use that differs from `deps.lock` by one byte.
