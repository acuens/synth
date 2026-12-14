# The `.asynth` score format

A score is plain UTF-8 text, one statement a line, written to be read and written by a person
or an agent. `acuens-synth score A1` prints a preset in this format; every preset printed and
read back renders to the same bytes as the preset itself.

```text
asynth 1
title "Aurora"
bpm 112
key E minor
voice poly_horizon
bar 0 root=E1 arp=59,66,64,62,67,64,59,62 chord=52,59,62,66,67 top=79 chimes=83,86
bar 1 root=C2 arp=60,67,64,62,66,64,60,62 chord=48,55,59,64,66 top=79 chimes=84,88
...
cue 2.142857 crown n=12 span=0.5
cue 2.678571 chime role=logo
```

## Lexical rules

- The first statement is `asynth 1`.
- `#` at the start of a word starts a comment to the end of the line (`F#1` is a note, not a comment).
- Words are separated by spaces or tabs; a title with spaces is quoted: `title "Obsidian Core"`
  (`\"` and `\\` inside).
- A line holds at most 1024 bytes; a file at most 1 MiB. Control characters and NUL bytes are refused.
- Numbers are decimal: `120`, `-12.8`, `0.03`, `1e-2`; at most 17 significant digits and an
  exponent within 22; no `inf` or `nan`.
- Notes are MIDI numbers (0–127) or names: a letter `A`–`G`, an optional `#` or `b`, an octave
  (`C4` = 60, `A3` = 57, `Bb-1` = 10).
- Lists are comma-separated without spaces: `arp=57,64,60,59,64,60,57,59`.
- A mistake ends the parse with `line N: what` and a non-zero exit; nothing is guessed.

## Statements

| statement | meaning | range | default |
| --- | --- | --- | --- |
| `title "<text>"` | the name shown by the CLI and the desk | 1–95 bytes | `Untitled` |
| `bpm <n>` | tempo; the whole form scales with it (a bar is 240 / bpm s) | 40–240 | 120 |
| `length <s>` | the output length in seconds | the last bar line + 0.5 s – 300 s | last bar line + 1.6 bars |
| `key <tonic> [mode]` | tonic `C`…`B` (`C#`, `Db`…), mode `minor` `major` `dorian` `phrygian` `lydian` `mixolydian` `locrian` | | `C minor` |
| `voice <name>` | the lead: `pulse`, `felt_ep`, `fm_glass`, `low_brass`, `twin_saw`, `clav_pluck`, `poly_horizon` | | `pulse` |
| `style <name>` | `tight`, or `punchy` (a heavier kit, staccato toms in act 3) | | `tight` |
| `seed <n>` | the seed of every random stream | 0 – 2^53 | 1085 |
| `target_lufs <n>` | integrated loudness of the master | -40 – -5 | -12.8 |
| `max_tp <n>` | true-peak ceiling, dBTP | -12 – -0.1 | -1.36 |
| `acts <a2> <a3>` | the bars where act 2 and act 3 start | 1 ≤ a2 < a3 < bars | 4 and 8 for 10 bars |
| `ui <pack>` | the cues mixed in: `none`, `otp`, `beam`, `entropy`, `ui`, `custom` (the `cue` lines) | | `custom` with cue lines, else `none` |
| `bar <i> ...` | a bar of harmony (below) | 0–63, all of 0..n-1, at least 4 | |
| `reply <eighth> ...` | an answer inside a bar (below) | eighth index < 8 × bars | |
| `accent <bars> <note> <gain>` | a glancing crystal accent at a position in bars | note 36–108, gain 0–0.5 | |
| `sting root=<n> chord=<list>` | the hard stop on the last bar line: a bass note and 1–4 notes | | from bar 0 |
| `mix <name>=<v> ...` | the mix of the re-orchestration (below) | | the voice's defaults |
| `cue <s> <type> ...` | a UI sound at a time in seconds (below) | 0 ≤ s < length, 256 at most | |

### Bars

```text
bar <i> root=<note> arp=<8 notes> chord=<2-8 notes> top=<note> chimes=<1-2 notes>
```

- `root`: the bass note of the bar (12–72).
- `arp`: the eight eighth notes of the pulse sequencer (24–108), each with two echoes and, from
  act 2, an octave above.
- `chord`: the held harmony, low to high (12–96): the strings play it, the choir its three highest
  notes an octave (and in act 3 two octaves) up.
- `top`: the glass pane's note (24–108).
- `chimes`: the crystal bells on the downbeat (36–108): both in act 1, the first an octave down in
  act 2, the first in act 3.

### Replies

```text
reply <eighth> root=<note> chord=<notes> top=<note>
```

At that eighth note (`bar * 8 + eighth in the bar`) the bass moves to `root`; the first reply of a
bar that is not on its downbeat splits the bar's harmony there: `chord` and `top` take over until
the bar line.

### The form

The arrangement is the collection's, anchored to the acts rather than to fixed seconds:

| part | bars | what plays |
| --- | --- | --- |
| intro | 0 | the sequencer, soft strings, the glass and the chimes; a snare pickup on the last eighth |
| act 1 | 1 – act 2 | the drop on bar 1's downbeat: kick, bass, the syncopated pulse; snares on the odd bars |
| act 2 | act 2 – act 3 | the full kit, open hats, ghost snares, divided strings and the choir |
| act 3 | act 3 – the last bar | the last voicings, louder strings, the tom roll of the last bar |
| stop | the last bar line | everything rhythmic cut on the sample; the sting and the climax hall's tail |

Fills land on their anchors (a tom fill into act 2, a sweep into act 3, reversed shimmers into
each act and the stop); every time inside the form is reference seconds at 120 BPM scaled by
`bpm / 120`.

### Mix

The re-orchestration path (any `voice` but `pulse`, or any `mix` line) rebuilds the mix from the
composed buses. Each `voice` has its own defaults; a `mix` line overrides the names it gives.

| name | what | range |
| --- | --- | --- |
| `drums`, `fills` | levels of the kit and of the fills | 0–4 |
| `bass` | level of the bass after its parallel drive | 0–4 |
| `drive` | the bass's tanh drive (0: none) | 0–10 |
| `punch` | a 85–230 Hz band of the kit added back | 0–4 |
| `keep` | how much of the composed pulse stays under the new lead | 0–1 |
| `lead`, `glass`, `strings`, `choir`, `end` | levels | 0–4 |
| `room` | level of the rooms | 0–4 |
| `space` | reverberation time of the lead's own room, s (0: none) | 0 or 0.2–4 |
| `cut` | a low-pass on the keys, Hz (0: none) | 0 or 500–20000 |
| `width` | stereo width of keys and rooms | 0–4 |
| `echo` | level of the lead's echoes | 0–1 |

### Cues

```text
cue <seconds> tick  [f=<Hz>] [amp=<0-1>]                    a watch-crown detent
cue <seconds> click [f=<Hz>] [amp=<0-1>]                    a mechanical click
cue <seconds> chime role=<logo|copy|qr|save> [amp=<0-1>]    the rising two-note chime, in the key
cue <seconds> chime f1=<Hz> f2=<Hz> [amp=<0-1>]             the same on two given notes
cue <seconds> crown [n=<1-64>] [span=<s>] [gain=<0-4>]      decelerating ticks
cue <seconds> latch [gain=<0-4>]                            the double click of a lock
cue <seconds> keys [n=<1-64>] [step=<s>] [amp=<0-1>]        keystrokes on a grid
```

A cue lands on the sample `round(seconds * 48000)`. `ui otp` (or `beam`, `entropy`, `ui`) uses a
built-in sheet instead, written at 120 BPM and scaled with the tempo. `--verify-sync` measures
every keystroke of the sheet in use.

## Limits and safety

300 s of audio at most, 64 bars, 64 replies, 64 accents, 256 cues, 8 notes a chord. Every
number and note is range-checked before anything is rendered; a refused score allocates
nothing that outlives the parse. The parser is fuzzed by `test/test_dsp.c` (thousands of
mutations, hostile inputs) and runs clean under AddressSanitizer and UndefinedBehaviorSanitizer.
