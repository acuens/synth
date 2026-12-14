#!/usr/bin/env python3
"""Static and binary audit gates of acuens/synth (./build.sh audit). Standard library only
(PyYAML, where installed, also parses the workflows).

    audit.py --source .                    layout; the public headers; the stand-alone SFX core; no
                                           third-party audio, DSP or math library and no C++; no
                                           platform header in the engine; no libm transcendental
                                           call in the render path; no _GNU_SOURCE; no third_party:
                                           deps.lock pins acuens/ui to a commit, and with --deps DIR
                                           the tree in use matches it file for file; only the
                                           approved original scores; compiler flags and gates; Bash
                                           3.2 rules; LF
    audit.py --workflows .github/workflows YAML syntax line by line; started only by hand; pinned
                                           actions; runners; artifacts kept a day; the release
                                           notes standard (CHANGELOG.md, git fallback, compare link);
                                           three CLIs, three studios, the source tarball,
                                           SHA256SUMS.txt, acuens-release.json, SLSA v4.2.2
    audit.py --privacy . [--deny-list F]   personal paths, tokens, keys and e-mail addresses in files,
                                           names, git objects and commits; commit identity; file
                                           modes; with a word list kept outside the repository,
                                           none of its words anywhere either
    audit.py --binaries build --os OS ...  sizes, linked libraries, hardening, glibc symbol versions,
                                           the macOS deployment target and signature, as_sfx.o
    audit.py --png DIR                     the studio's three snapshots
"""
import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import zlib

checks = 0


def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        print(f"audit: FAIL: {msg}", file=sys.stderr)
        sys.exit(1)


def read(root, path):
    with open(os.path.join(root, path), encoding="utf-8") as f:
        return f.read()


def code_only(text):
    """C source without comments and string literals"""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return re.sub(r'"(?:[^"\\\n]|\\.)*"', '""', text)


# ---------------------------------------------------------------- source

LAYOUT = ["include/acuens_synth.h", "include/acuens_sfx.h", "src/as_internal.h", "src/as_score.h", "src/as_fft.c", "src/as_sfx.c",
          "src/as_voice.c", "src/as_reverb.c", "src/as_master.c", "src/as_score.c", "src/as_render.c", "src/as_wav.c",
          "src/as_cli.c", "src/as_os.c", "src/as_os.h", "src/as_audio_plat.h", "src/as_audio_win.c", "src/as_audio_linux.c",
          "src/as_audio_mac.m", "src/as_studio.c", "presets/obsidian_core.asynth", "presets/custom_demo.asynth",
          "test/test_dsp.c", "test/cli_test.py", "test/test_parity.py", "test/audit.py", "test/x11_mock_test.py",
          ".github/workflows/ci.yml", ".github/workflows/release.yml", "docs/ARCHITECTURE.md", "docs/SCORE_FORMAT.md",
          "build.sh", "deps.lock", "CHANGELOG.md", "LICENSE", "README.md", "README_CN.md"]
# the engine: everything the CLI and the desk share
ENGINE = ["src/as_fft.c", "src/as_voice.c", "src/as_reverb.c", "src/as_master.c", "src/as_score.c", "src/as_render.c", "src/as_wav.c",
          "src/as_sfx.c", "src/as_internal.h", "src/as_score.h", "include/acuens_synth.h", "include/acuens_sfx.h"]
# deps.lock: acuens/ui pinned to an immutable commit; these are the files the desk compiles (and
# the licence), each by its SHA-256
LOCK_KEYS = ("repo", "version", "tag", "commit", "url", "tarball_sha256")
UI_FILES = ["LICENSE", "include/acuens_ui.h", "src/aui_cmd.c", "src/aui_cursor.c", "src/aui_internal.h", "src/aui_plat_mac.m",
            "src/aui_plat_win.c", "src/aui_plat_x11.c", "src/aui_rast.c", "src/aui_svg.c", "src/aui_ttf.c", "src/aui_ui.c"]
# The only score material in the repository: the two original scores of the collection and the
# custom demo, each by the digest of its bars (root, eighth-note sequence, harmony, glass voice,
# chimes). A score that is not one of these fails the audit.
APPROVED_SCORES = {
    "2297620535bab8131c5d6be1eaafdbacb2524c7bb67026b855dcb5113c71a5d3": "Obsidian (A minor, Dorian)",
    "25e36b096a1c126babce6d2d486b61fa6a65c8801f3e6e91996ccf6ed79f4a5d": "Glassline (C minor)",
    "76c0e3d77d139aa30cc6b2b2f1407839d9177cdd3845a0afce41de2ee52508bc": "Aurora (the custom demo, E minor)",
}
# third-party audio, DSP, numerics and C++: none
FOREIGN = re.compile(r"#\s*(?:include|import)\s*[<\"](?:fftw|kiss_?fft|pocketfft|portaudio|miniaudio|SDL|sndfile|samplerate|"
                     r"soxr|ebur128|libav|libsw|ffmpeg|alsa/|pulse/|jack/|AudioUnit/AudioUnit|rtaudio|openal|AL/|gsl/|"
                     r"iostream|vector|string>|cmath|cstdio|algorithm)", re.I)
GNU = re.compile(r"#\s*define\s+_GNU_SOURCE|-D\s*_GNU_SOURCE")
# libm functions with a glibc 2.38 symbol version: caught on Linux by the binary audit, here
# also on systems that build something else
NEW_GLIBC = re.compile(r"(?<![\w.>])(?:fmod|fmodf|fmodl)\s*\(")
LIBM = re.compile(r"(?<![\w.>])(?:sin|cos|tan|exp|exp2|expm1|log|log2|log10|log1p|pow|tanh|sinh|cosh|atan|atan2|asin|acos|cbrt|"
                  r"erf|lgamma|tgamma|sinf|cosf|tanf|expf|logf|log10f|powf|tanhf|sqrtf)\s*\(")
STD = {"stddef.h", "stdint.h", "stdlib.h", "string.h", "stdio.h", "math.h"}
ALLOWED = {
    "src/as_os.c": {"windows.h", "fcntl.h", "io.h", "malloc.h", "dirent.h", "errno.h", "pthread.h", "sys/stat.h", "time.h",
                    "unistd.h"},
    "src/as_cli.c": {"windows.h", "fcntl.h", "io.h"},
    "src/as_audio_win.c": {"windows.h", "mmsystem.h"},
    "src/as_audio_linux.c": {"dlfcn.h", "pthread.h"},
    "src/as_audio_mac.m": {"AudioToolbox/AudioToolbox.h"},
    "src/as_studio.c": set(),
    "test/test_dsp.c": set(),
}
NOTE = {"c": 0, "d": 2, "e": 4, "f": 5, "g": 7, "a": 9, "b": 11}


def note(s):
    m = re.fullmatch(r"([A-Ga-g])([#b]?)(-?\d)", s)
    if m:
        pc = NOTE[m.group(1).lower()] + (1 if m.group(2) == "#" else -1 if m.group(2) == "b" else 0)
        return 12 * (int(m.group(3)) + 1) + pc
    return int(s)


def bars_digest(bars):
    s = ";".join("%d:%d:%s:%s:%d:%s" % (i, r, ",".join(map(str, a)), ",".join(map(str, c)), t, ",".join(map(str, ch)))
                 for i, r, a, c, t, ch in sorted(bars))
    return hashlib.sha256(s.encode()).hexdigest()


def asynth_bars(text):
    out = []
    for line in text.splitlines():
        line = re.sub(r"(^|\s)#.*", "", line).strip()  # '#' starts a comment at a word's start only (F#1 is a note)
        if not line.startswith("bar "):
            continue
        t = line.split()
        kv = dict(x.split("=", 1) for x in t[2:])
        out.append((int(t[1]), note(kv["root"]), [note(x) for x in kv["arp"].split(",")], [note(x) for x in kv["chord"].split(",")],
                    note(kv["top"]), [note(x) for x in kv["chimes"].split(",")]))
    return out


def c_score_bars(src, name):
    m = re.search(r"static const score_src %s = \{\s*\{(.*?)\},\s*\{\{" % name, src, re.S)
    check(m is not None, f"the score table {name} in src/as_score.c")
    out = []
    for i, row in enumerate(re.findall(r"\{([\d, ]+)\}", m.group(1))):
        v = [int(x) for x in row.split(",")]
        out.append((i, v[0], v[1:9], v[9:14], v[14], v[15:17]))
    return out


def tracked(root):
    out = subprocess.run(["git", "-C", root, "ls-files", "-z", "--cached", "--others", "--exclude-standard"], capture_output=True).stdout
    return sorted(set(p for p in out.decode().split("\0") if p and os.path.isfile(os.path.join(root, p))))


def parse_lock(text):
    keys, files = {}, {}
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        t = line.split()
        if t[0] == "file":
            check(len(t) == 3 and re.fullmatch(r"[0-9a-f]{64}", t[1]) is not None and t[2] not in files,
                  f"deps.lock line {n}: file <sha256> <path>, once per path: {line!r}")
            files[t[2]] = t[1]
        else:
            check(len(t) == 2 and t[0] in LOCK_KEYS and t[0] not in keys, f"deps.lock line {n}: <key> <value>, a known key once: {line!r}")
            keys[t[0]] = t[1]
    return keys, files


def audit_deps(root, deps_dir):
    """no copy of another acuens repository; the pin; the tree in use, file for file"""
    check(not os.path.exists(os.path.join(root, "third_party")), "no third_party/: dependencies come through deps.lock")
    for f in tracked(root):
        check(not f.startswith(("third_party/", "build/")), f"{f}: tracked under third_party/ or build/")
    check(re.search(r"^/?build/?$", read(root, ".gitignore"), re.M) is not None, ".gitignore ignores build/ (build/_deps never committed)")
    keys, files = parse_lock(read(root, "deps.lock"))
    for k in LOCK_KEYS:
        check(k in keys, f"deps.lock: {k}")
    check(keys["repo"] == "acuens/ui", f"deps.lock: repo acuens/ui ({keys['repo']})")
    check(re.fullmatch(r"\d+\.\d+\.\d+", keys["version"]) is not None and keys["tag"] == "v" + keys["version"],
          f"deps.lock: version {keys['version']} and tag {keys['tag']}")
    check(keys["version"] == "1.0.0", "deps.lock: acuens/ui 1.0.0")
    check(re.fullmatch(r"[0-9a-f]{40}", keys["commit"]) is not None, f"deps.lock: commit {keys['commit']}: 40 hex digits")
    check(keys["url"] == "https://github.com/%s/archive/%s.tar.gz" % (keys["repo"], keys["commit"]),
          f"deps.lock: url {keys['url']}: must be the archive of the pinned commit")
    check(re.search(r"(?i)/(?:main|master|latest|head|heads)\b|refs/", keys["url"]) is None, "deps.lock: url follows no branch")
    check(re.fullmatch(r"[0-9a-f]{64}", keys["tarball_sha256"]) is not None, "deps.lock: tarball_sha256: 64 hex digits")
    check(sorted(files) == sorted(UI_FILES), f"deps.lock: the files {sorted(files)}")
    for f in files:
        check(not f.startswith("/") and ".." not in f.split("/"), f"deps.lock: {f}: a relative path inside the archive")
    if deps_dir:
        for f, digest in sorted(files.items()):
            path = os.path.join(deps_dir, f)
            check(os.path.isfile(path), f"{deps_dir}: {f} is missing")
            got = hashlib.sha256(open(path, "rb").read()).hexdigest()
            check(got == digest, f"{deps_dir}/{f}: sha256 {got}, deps.lock says {digest}")
        hdr = open(os.path.join(deps_dir, "include/acuens_ui.h"), encoding="utf-8").read()
        check('#define AUI_VERSION "%s"' % keys["version"] in hdr, f"{deps_dir}: AUI_VERSION {keys['version']}")
    return keys, files


def audit_source(root, deps_dir=None):
    for p in LAYOUT:
        check(os.path.isfile(os.path.join(root, p)), f"layout: {p}")
    hdr = read(root, "include/acuens_synth.h")
    incs = re.findall(r"#\s*include\s*[<\"]([^>\"]+)[>\"]", hdr)
    check(incs == ["stddef.h", "stdint.h"], f"acuens_synth.h includes only stddef.h and stdint.h: {incs}")
    check(re.search(r"windows\.h|HWND|pthread|X11|Cocoa|AudioToolbox|snd_pcm", hdr) is None, "no platform type in the public header")
    check(re.search(r'#define AS_VERSION "1\.0\.0"', hdr) is not None, "AS_VERSION 1.0.0")
    sfxh = read(root, "include/acuens_sfx.h")
    check(re.findall(r"#\s*include\s*[<\"]([^>\"]+)[>\"]", sfxh) == ["stddef.h"], "acuens_sfx.h includes only stddef.h")
    # the SFX core stands alone: its own header, no allocation, no FFT, no rooms, no libm
    sfx = read(root, "src/as_sfx.c")
    sc = code_only(sfx)
    check(re.findall(r"#\s*include\s*[<\"]([^>\"]+)[>\"]", sfx) == ["acuens_sfx.h"], "as_sfx.c includes acuens_sfx.h alone")
    check(re.search(r"\b(?:malloc|calloc|realloc|free)\s*\(", sc) is None, "as_sfx.c allocates nothing")
    check(re.search(r"\bas_(?:fft|convolve|shape|space|plans|noise|internal|render)", sc) is None, "as_sfx.c uses no FFT, room or engine code")
    check(LIBM.search(sc) is None and "math.h" not in sfx, "as_sfx.c calls no libm function")
    sources = []
    for d in ("src", "test", "include"):
        for f in sorted(os.listdir(os.path.join(root, d))):
            if f.endswith((".c", ".h", ".m")):
                sources.append(f"{d}/{f}")
    for f in tracked(root):
        check(not f.endswith((".cpp", ".cc", ".cxx", ".hpp", ".hh")), f"{f}: no C++")
    for p in sources:
        t = read(root, p)
        check(FOREIGN.search(t) is None, f"{p}: includes a third-party audio / DSP / numerics or C++ header")
        check(GNU.search(t) is None, f"{p}: defines _GNU_SOURCE (glibc symbol versions)")
        m = NEW_GLIBC.search(code_only(t))
        check(m is None, f"{p}: calls {m.group(0) if m else ''}, versioned anew in glibc 2.38 (past the GLIBC_2.34 gate)")
        allowed = STD | ALLOWED.get(p, set())
        for inc in re.findall(r"#\s*(?:include|import)\s*<([^>]+)>", t):
            check(inc in allowed, f"{p}: <{inc}> is not on its allow-list")
    for p in ENGINE:
        t = read(root, p)
        for inc in re.findall(r"#\s*include\s*<([^>]+)>", t):
            check(inc in STD, f"{p}: the engine includes <{inc}>")
        if p.endswith(".c") and p != "src/as_sfx.c":
            m = LIBM.search(code_only(t))
            check(m is None, f"{p}: a libm transcendental call in the render path ({m.group(0) if m else ''}): use the engine's own math")
    hdr_i = read(root, "src/as_internal.h")
    check("ffp-contract" in hdr_i or "fused" in hdr_i, "as_internal.h documents the floating-point contract")
    keys, files = audit_deps(root, deps_dir)
    # the scores: the approved originals only
    src = read(root, "src/as_score.c")
    tables = re.findall(r"static const score_src (\w+) =", src)
    check(tables == ["OBSIDIAN", "GLASSLINE"], f"two score tables in the engine: {tables}")
    seen = []
    for name in tables:
        d = bars_digest(c_score_bars(src, name))
        check(d in APPROVED_SCORES, f"src/as_score.c {name}: not an approved original score")
        seen.append(APPROVED_SCORES[d])
    for f in tracked(root):
        if f.endswith(".asynth"):
            d = bars_digest(asynth_bars(read(root, f)))
            check(d in APPROVED_SCORES, f"{f}: not an approved original score")
            seen.append(f"{f}: {APPROVED_SCORES[d]}")
    build = read(root, "build.sh")
    for name in ("build.sh", ".github/workflows/ci.yml", ".github/workflows/release.yml"):
        t = read(root, name)
        check(re.search(r"-mavx2|-march=|-mavx\b|-mfma|-ffast-math|-Ofast", t) is None, f"{name}: no global AVX, -march or fast-math")
        check(GNU.search(t) is None, f"{name}: defines _GNU_SOURCE")
    check("WARN=(-std=c99 -O2 -Wall -Wextra -Werror -ffp-contract=off" in build, "build.sh: -std=c99 -O2 -Wall -Wextra -Werror -ffp-contract=off")
    for gate in ("CLI_MAX=180000", "STUDIO_MAX=450000", "SFX_MAX=12000", "GLIBC_MAX=2.34", "MACOS_MIN=12.0"):
        check(gate in build, f"build.sh: {gate}")
    check(build.startswith("#!/usr/bin/env bash\n"), "build.sh: bash shebang")
    for pat, what in ((r"declare\s+-A|local\s+-A", "associative arrays"), (r"\bmapfile\b|\breadarray\b", "mapfile"),
                      (r"\$\{\w+(,,|\^\^)", "case conversion"), (r"\|&", "|&"), (r"&>>", "&>>"), (r"\bcoproc\b", "coproc"),
                      (r"\$\{\w+\[-\d+\]\}", "negative array index")):
        check(re.search(pat, build) is None, f"build.sh: {what} (Bash 4+)")
    empty = set(re.findall(r"\b(\w+)=\(\)", build))
    for name in sorted(empty):
        for m in re.finditer(r'"\$\{' + name + r'\[@\]\}"', build):
            before = build[max(0, m.start() - len(name) - 8):m.start()]
            check(before.endswith("${" + name + "[@]+"), f"build.sh: {name} can be empty: expand as ${{{name}[@]+\"${{{name}[@]}}\"}}")
    for f in tracked(root):
        if f.endswith((".png", ".wav", ".bin")):
            continue
        with open(os.path.join(root, f), "rb") as fh:
            check(b"\r" not in fh.read(), f"{f}: LF line endings")
    print(f"audit source: layout; public headers (stddef.h, stdint.h); the SFX core alone (its header, no allocation, no FFT, no "
          f"libm); {len(sources)} C sources without third-party audio / DSP / numerics or C++ headers or _GNU_SOURCE, platform "
          f"headers only in the platform files; no libm transcendental call in the engine; no third_party: deps.lock pins "
          f"{keys['repo']} {keys['tag']} at {keys['commit'][:12]} ({len(files)} files"
          f"{', the tree in use matches it file for file' if deps_dir else ''}); scores: {'; '.join(seen)}; C99 -O2 -Wall -Wextra -Werror -ffp-contract=off and the size, glibc and "
          f"macOS gates; Bash 3.2-safe build.sh; LF ({checks} checks)")


# ---------------------------------------------------------------- workflows

PINS = {
    "actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1",
    "actions/upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
    "actions/download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333",
    "actions/attest-build-provenance": "4d101475d8b20a2381f78447822ac1eab6504dd8",
}
YAML_KEY = re.compile(r":(?=[ \t]|$)")
YAML_COMMENT = re.compile(r"[ \t]#")
YAML_BLOCK = re.compile(r"[|>](?:[1-9][+-]?|[+-][1-9]?)?(?:[ \t]+#.*)?")
YAML_SAMPLES = [
    ("- name: Benchmark (shared runners, informative)\n  run: a\n", []),
    ("- name: Benchmark (shared runners: informative)\n", [1]),
    ("name: ends with a colon:\n", [1]),
    ("a: 'b: c'\nd: \"e: f\" # g: h\ni: j # k: l\nm: c:d\n", []),
    ("run: |\n  echo a: b\n\n  - x: y: z\nnext: a: b\n", [5]),
    ("- |\n  a: b\n- >-\n  c: d\n", []),
    ("if: !cancelled()\nx: *alias\ny: @z\n", [1, 2, 3]),
    ("a: 'b\nc: [d, e\nf: |x\n", [1, 2, 3]),
    ("needs: [tag, build]\npermissions: {}\next: ''\n", []),
    ("\tname: a\nb: c\t# d\ne: f # g\th\n# i\tj\n", [1, 2]),
    ("on: x\n  workflow_dispatch:\n", [2]),
    ("a: 'b'\n  c: d\ne: [f]\n  g\n", [2, 4]),
    ("a: b\n  c d\n  - e [f] !g\n", []),
    ("a: b\n  c: d\n", [2]),
    ("- e\n  f\n- g\n", []),
]


def yaml_quoted_end(s):
    q, i = s[0], 1
    while i < len(s):
        if q == '"' and s[i] == "\\":
            i += 2
        elif s[i] == q and q == "'" and s[i + 1:i + 2] == "'":
            i += 2
        elif s[i] == q:
            return i + 1
        else:
            i += 1
    return -1


def yaml_value_error(v):
    v = v.strip(" \t")
    if not v or v[0] == "#":
        return None
    if v[0] in "\"'":
        end = yaml_quoted_end(v)
        if end < 0:
            return "a quoted value that does not close on its line"
        rest = v[end:]
        if rest.strip(" \t") and not re.match(r"[ \t]+#", rest):
            return f"text after the quoted value: {rest.strip()!r}"
        return None
    if v[0] in "|>":
        return None if YAML_BLOCK.fullmatch(v) else f"a bad block scalar header {v!r}"
    text = YAML_COMMENT.split(v, 1)[0].rstrip(" \t")
    if v[0] in "[{":
        close = "]" if v[0] == "[" else "}"
        if not text.endswith(close) or text.count(v[0]) != text.count(close):
            return "a flow collection that does not close on its line"
        return None
    if v[0] in ",]}&*!%@`" or re.match(r"[-?:](?:[ \t]|$)", v):
        return f"the unquoted value {text!r} starts with the indicator {v[0]!r} (quote it)"
    return yaml_plain_error(text)


def yaml_plain_error(text):
    if YAML_KEY.search(text):
        return f"': ' or a final ':' inside the unquoted value {text!r}: mapping values are not allowed in this context"
    return None


def yaml_errors(text):
    """the syntax errors a single line can hold, for the YAML the workflows use"""
    errors, block, under = [], None, None
    for n, line in enumerate(text.split("\n"), 1):
        body = line.lstrip(" ")
        col = len(line) - len(body)
        if block is not None:
            if not body.strip(" \t") or col > block:
                continue
            block = None
        m = re.search(r"(?:^|[ \t])#", body)
        if "\t" in body[:m.end() - 1 if m else len(body)]:
            errors.append((n, "a tab outside a comment or block scalar"))
            continue
        if not body or body[0] == "#":
            continue
        if under is not None and col > under[0]:
            err = ("a line indented under a quoted value or flow collection" if under[1] else
                   yaml_plain_error(YAML_COMMENT.split(body, 1)[0].rstrip(" \t")))
            if err:
                errors.append((n, f"{err} (the line goes on with the value above)"))
            continue
        under = None
        dash = -1
        while body == "-" or body.startswith(("- ", "-\t")):
            rest = body[1:].lstrip(" \t")
            dash, col, body = col, col + len(body) - len(rest), rest
        if not body or body[0] == "#":
            continue
        value, owner = body, dash
        if body[0] in "\"'":
            end = yaml_quoted_end(body)
            after = body[end:].lstrip(" \t") if end > 0 else ""
            if YAML_KEY.match(after):
                value, owner = after[1:], col
        elif body[0] not in "[{":
            m = YAML_KEY.search(YAML_COMMENT.split(body, 1)[0])
            if m:
                value, owner = body[m.end():], col
        v = value.strip(" \t")
        err = yaml_value_error(v)
        if err:
            errors.append((n, err))
        elif v[:1] in ("|", ">"):
            block = owner
        elif v and v[0] != "#":
            under = (owner, v[0] in "\"'[{")
    return errors


def audit_workflows(d):
    ci = open(os.path.join(d, "ci.yml"), encoding="utf-8").read()
    rel = open(os.path.join(d, "release.yml"), encoding="utf-8").read()
    try:
        import yaml
    except ImportError:
        yaml = None
    for text, lines in YAML_SAMPLES:
        got = [n for n, _ in yaml_errors(text)]
        check(got == lines, f"the YAML check on {text!r} reports lines {got}, not {lines}")
        if yaml is not None:
            try:
                yaml.safe_load(text)
                rejected = False
            except yaml.YAMLError:
                rejected = True
            check(rejected == bool(lines), f"PyYAML {'rejects' if rejected else 'accepts'} {text!r}")
    for name, y in (("ci.yml", ci), ("release.yml", rel)):
        # the pinned dependency: fetched and checked on the runner itself, never from a local tree
        check("./build.sh deps" in y, f"{name}: a step fetches and checks deps.lock's acuens/ui")
        check("ACUENS_UI_DIR" not in y and "third_party" not in y, f"{name}: no ACUENS_UI_DIR, no third_party")
        errs = yaml_errors(y)
        check(not errs, f"{name}: YAML syntax: " + "; ".join(f"line {n}: {e}" for n, e in errs))
        check("\r" not in y and "\t" not in y, f"{name}: LF, no tabs")
        if yaml is not None:
            try:
                doc = yaml.safe_load(y)
            except yaml.YAMLError as e:
                check(False, f"{name}: PyYAML: {e}")
            check(isinstance(doc, dict) and isinstance(doc.get("jobs"), dict), f"{name}: PyYAML reads a mapping with jobs")
        on = re.search(r"^on:\n((?:[ \t].*\n|\n)*?)^\S", y, re.M)
        check(on is not None, f"{name}: an on: block")
        triggers = re.findall(r"^  (\w[\w-]*):", on.group(1), re.M)
        check(triggers == ["workflow_dispatch"], f"{name}: started only by hand, triggers {triggers}")
        for bad in ("push:", "pull_request", "pull_request_target", "schedule:", "workflow_run", "release:"):
            check(re.search(r"^\s*" + re.escape(bad), y, re.M) is None, f"{name}: {bad}")
        uses = re.findall(r"uses:\s*(\S+)", y)
        check(uses, f"{name}: uses actions")
        for u in uses:
            m = re.fullmatch(r"([\w.-]+/[\w.-]+)@([0-9a-f]{40})", u)
            check(m is not None, f"{name}: {u} not pinned to a commit")
            check(PINS.get(m.group(1)) == m.group(2), f"{name}: {u} is not the agreed commit")
        for m in re.finditer(r"retention-days:\s*(\d+)", y):
            check(m.group(1) == "1", f"{name}: retention-days {m.group(1)}")
        check("persist-credentials: false" in y, f"{name}: checkout without persisted credentials")
        for os_ in ("ubuntu-24.04", "macos-26", "windows-latest"):
            check(os_ in y, f"{name}: runner {os_}")
    check(re.search(r"^permissions:\n  contents: read", ci, re.M) is not None, "ci.yml: contents: read")
    check(re.search(r"all_platforms:\n(?:.*\n)*?\s+default: false", ci) is not None, "ci.yml: all_platforms defaults to false")
    for step in ("./build.sh build", "./build.sh test", "./build.sh bench", "./build.sh audit"):
        check(step in ci, f"ci.yml: {step}")
    check(re.search(r"^permissions: \{\}", rel, re.M) is not None, "release.yml: no default permissions")
    check(re.search(r"dry_run:\n(?:.*\n)*?\s+default: true", rel) is not None, "release.yml: dry_run defaults to true")
    check(re.search(r"tag:\n(?:.*\n)*?\s+required: true", rel) is not None, "release.yml: tag required")
    check(r"^v[0-9]+\.[0-9]+\.[0-9]+$" in rel, "release.yml: the tag is checked")
    check("publish:" in rel and "contents: write" in rel.split("publish:")[1], "a separate publish job")
    check(rel.count("contents: write") == 1, "only publish may write")
    check(f"actions/attest-build-provenance@{PINS['actions/attest-build-provenance']} # v4.2.2" in rel, "SLSA attestation v4.2.2")
    # the release notes standard
    for s in ("Extract release highlights", "CHANGELOG.md", "fetch-depth: 0", "release-changelog", "path: notes",
              "### What's changed", "### Highlights", "**Full Changelog**", "--sort=-v:refname", "changelog-snippet.md"):
        check(s in rel, f"release.yml: release notes standard ({s})")
    for f in ("acuens-synth-$TAG-linux-x86_64", "acuens-synth-$TAG-macos-arm64", "acuens-synth-$TAG-windows-x86_64.exe",
              "acuens-synth-studio-$TAG-linux-x86_64", "acuens-synth-studio-$TAG-macos-arm64", "acuens-synth-studio-$TAG-windows-x86_64.exe",
              "acuens-synth-$TAG-source.tar.gz", "SHA256SUMS.txt", "acuens-release.json"):
        check(f in rel, f"release asset {f}")
    for k in ('"name"', '"version"', '"tag"', '"commit"', '"license"', '"homepage"', '"repository"', '"artifacts"'):
        check(k in rel, f"acuens-release.json field {k}")
    print(f"audit workflows: ci.yml and release.yml are valid YAML (checked line by line, the check tried on {len(YAML_SAMPLES)} "
          f"samples first; PyYAML {'parses them too' if yaml else 'is not installed, not used'}), start only by hand, actions pinned "
          "to the agreed commits, ubuntu-24.04 / macos-26 / windows-latest, artifacts kept 1 day; a dry-run release from the tag with a "
          "separate publish job, the release notes standard (CHANGELOG.md section, git log fallback, Full Changelog link), three CLIs, "
          "three studios, the source tarball, SHA256SUMS.txt, acuens-release.json and SLSA attestation v4.2.2")


# ---------------------------------------------------------------- privacy

# Generic leak patterns only: no person, account, repository or machine is named here. Each
# pattern is written so that its own source text does not match it.
LEAKS = [
    ("a Windows or MSYS user directory", re.compile(rb"\b[a-z]:[/\\]+(?:users|home)[/\\]", re.I)),
    ("an MSYS drive path to a user directory", re.compile(rb"/[a-z]/(?:users|home)/", re.I)),
    ("a Unix home directory", re.compile(rb"/(?:home|users)/[a-z0-9._-]+/", re.I)),
    ("a GitHub token", re.compile(rb"github_pat_[A-Za-z0-9_]{20,}|\bgh[pousr]_[A-Za-z0-9]{30,}")),
    ("a private key", re.compile(rb"-----BEGIN [A-Z ]*PRIVATE KEY-----")),
]
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
EMAIL_OK = re.compile(rb"[0-9]+\+[a-z0-9-]+@users\.noreply\.github\.com|noreply@github\.com")
EXECUTABLE = {"build.sh", "test/audit.py", "test/cli_test.py", "test/test_parity.py", "test/x11_mock_test.py"}


def leaks(data, deny):
    found = [what for what, rx in LEAKS if rx.search(data)]
    for m in EMAIL.finditer(data):
        if not EMAIL_OK.fullmatch(m.group(0)):
            found.append("an e-mail address other than a GitHub noreply address")
            break
    if deny is not None and deny.search(data):
        found.append(f"a word of the deny list ({deny.search(data).group(0).decode(errors='replace')})")
    return found


def audit_privacy(root, identity_required=True, deny_file=None):
    identity = "Acuens <367625276+acuens@users.noreply.github.com>"
    web_flow = "GitHub <noreply@github.com>"
    deny = None
    if deny_file:
        words = [w.strip() for w in open(deny_file, encoding="utf-8").read().splitlines() if w.strip() and not w.startswith("#")]
        check(words, "the deny list has words")
        deny = re.compile(rb"(?i)(?<![A-Za-z0-9])(?:" + b"|".join(re.escape(w.encode()) for w in words) + rb")(?![A-Za-z0-9])")
    files = tracked(root)
    check(files, "git lists the files")
    for f in files:
        found = leaks(open(os.path.join(root, f), "rb").read(), deny) + leaks(f.encode(), deny)
        check(not found, f"{f} contains {', '.join(found)}")
    raw = subprocess.run(["git", "-C", root, "cat-file", "--batch-all-objects", "--batch"], capture_output=True).stdout
    nobj, p = 0, 0
    while p < len(raw):
        nl = raw.index(b"\n", p)
        sha, kind, size = raw[p:nl].split()
        body = raw[nl + 1:nl + 1 + int(size)]
        p = nl + 1 + int(size) + 1
        nobj += 1
        found = leaks(body, deny)
        check(not found, f"git object {sha[:12].decode()} ({kind.decode()}) contains {', '.join(found)}")
    commits = 0
    log = subprocess.run(["git", "-C", root, "log", "--all", "--format=%an <%ae>%x00%cn <%ce>%x00%B%x01"], capture_output=True, text=True,
                         encoding="utf-8")
    if log.returncode == 0:
        for entry in filter(None, (e.strip() for e in log.stdout.split("\x01"))):
            author, committer, body = entry.split("\x00", 2)
            commits += 1
            if identity_required:
                check(author == identity and committer in (identity, web_flow), f"commit identity {author} / {committer}")
            found = leaks(body.encode(), deny)
            check(not found, f"a commit message contains {', '.join(found)}")
    modes = subprocess.run(["git", "-C", root, "ls-files", "-s"], capture_output=True, text=True).stdout
    for line in modes.splitlines():
        mode, _, _, path = line.split(None, 3)
        if path in EXECUTABLE:
            check(mode == "100755", f"{path} is executable in git (mode {mode})")
        else:
            check(mode == "100644", f"{path} is not executable in git (mode {mode})")
    print(f"audit privacy: {len(files)} files, {nobj} git objects and {commits} commits: 0 personal directory paths, tokens, "
          f"private keys or non-noreply e-mail addresses" + (f"; every commit by {identity}" if commits and identity_required else "") +
          (f"; none of the {len(words)} words of the deny list" if deny is not None else "") + "; file modes")


# ---------------------------------------------------------------- binaries

def run(*cmd):
    p = subprocess.run(list(cmd), capture_output=True, text=True)
    return p.returncode, p.stdout.replace("\r", "")


def find_tool(*names):
    import shutil
    for n in names:
        if shutil.which(n):
            return n
    return None


def audit_binaries(d, osname, cli_max, studio_max, sfx_max, glibc_max, macos_min):
    ext = ".exe" if osname == "windows" else ""
    cli, studio, sfx = os.path.join(d, "acuens-synth" + ext), os.path.join(d, "acuens-synth-studio" + ext), os.path.join(d, "as_sfx.o")
    report = []
    for path, limit, kind in ((cli, cli_max, "cli"), (studio, studio_max, "studio")):
        size = os.path.getsize(path)
        check(size < limit, f"{path}: {size} bytes, limit {limit}")
        if osname == "windows":
            od = find_tool("objdump", "llvm-objdump")
            check(od, "objdump")
            _, pe = run(od, "-p", path)
            dlls = sorted(set(m.lower() for m in re.findall(r"DLL Name: (\S+)", pe)))
            allowed = {"kernel32.dll", "msvcrt.dll", "ucrtbase.dll"} | ({"user32.dll", "gdi32.dll", "imm32.dll", "shell32.dll",
                                                                         "dwmapi.dll", "winmm.dll"} if kind == "studio" else set())
            bad = [x for x in dlls if x not in allowed and not re.fullmatch(r"api-ms-win-crt-[a-z0-9-]+\.dll", x)]
            check(dlls and not bad, f"{path}: imports {bad} (allowed: {sorted(allowed)} and the C runtime)")
            check("HIGH_ENTROPY_VA" in pe and "DYNAMIC_BASE" in pe and "NX_COMPAT" in pe, f"{path}: ASLR and DEP")
            report.append(f"{os.path.basename(path)} {size} B, imports {' '.join(x for x in dlls if not x.startswith('api-ms'))} + UCRT")
        elif osname == "linux":
            re_ = find_tool("readelf", "llvm-readelf")
            check(re_, "readelf")
            _, hdr = run(re_, "-hW", path)
            _, dyn = run(re_, "-dW", path)
            _, seg = run(re_, "-lW", path)
            _, syms = run(re_, "--dyn-syms", "-W", path)
            libs = re.findall(r"\(NEEDED\).*\[(.*)\]", dyn)
            check(set(libs) <= {"libc.so.6", "libm.so.6"} and "libc.so.6" in libs, f"{path}: links {libs} (allowed: libc.so.6, libm.so.6)")
            check("Type:" in hdr and "DYN" in hdr and re.search(r"FLAGS_1.*PIE", dyn), f"{path}: PIE")
            check("GNU_RELRO" in seg and re.search(r"BIND_NOW|FLAGS_1.*NOW", dyn), f"{path}: RELRO and BIND_NOW")
            stack = [l for l in seg.splitlines() if "GNU_STACK" in l]
            check(stack and "RWE" not in stack[0], f"{path}: a non-executable stack")
            check("__stack_chk_fail" in syms, f"{path}: stack protector")
            vers = sorted(set(re.findall(r"GLIBC_(\d+(?:\.\d+)+)", syms)), key=lambda v: tuple(int(x) for x in v.split(".")))
            newest = vers[-1] if vers else "0"
            check(tuple(int(x) for x in newest.split(".")) <= tuple(int(x) for x in glibc_max.split(".")),
                  f"{path}: needs GLIBC_{newest}, newer than GLIBC_{glibc_max}")
            check("asound" not in dyn and "X11" not in dyn, f"{path}: no libasound or libX11 linked")
            report.append(f"{os.path.basename(path)} {size} B, NEEDED {' '.join(libs)}, GLIBC <= {newest}, PIE RELRO BIND_NOW NX SSP")
        else:
            _, ot = run("otool", "-L", path)
            libs = [l.split()[0] for l in ot.splitlines()[1:] if l.strip()]
            bad = [x for x in libs if not re.fullmatch(r"/System/Library/Frameworks/\w+\.framework/Versions/[A-Z]/\w+|/usr/lib/libSystem\.B\.dylib|"
                                                     r"/usr/lib/libobjc\.A\.dylib", x)]
            check(not bad, f"{path}: links {bad}")
            _, lc = run("otool", "-l", path)
            minos = re.search(r"\bminos (\S+)", lc)
            check(minos and minos.group(1) == macos_min, f"{path}: deployment target {minos.group(1) if minos else '?'} (want {macos_min})")
            rc, _ = run("codesign", "--verify", "--strict", path)
            check(rc == 0, f"{path}: a valid ad-hoc signature")
            report.append(f"{os.path.basename(path)} {size} B, links {' '.join(os.path.basename(x) for x in libs)}, macOS {macos_min}")
    # the SFX core alone: the object file, and its code and constant data
    osz = os.path.getsize(sfx)
    check(osz < sfx_max, f"{sfx}: {osz} bytes, limit {sfx_max}")
    sz = find_tool("size", "llvm-size")
    code = None
    if sz:
        rc, out = run(sz, sfx)
        m = re.search(r"^\s*(\d+)\s+(\d+)\s+(\d+)", out, re.M)
        if m:
            code = int(m.group(1)) + int(m.group(2))
    check(code is not None and code < 8000, f"{sfx}: {code} bytes of code and data (target < 8 KB)")
    report.append(f"as_sfx.o {osz} B (code and data {code} B)")
    print(f"audit binaries ({osname}): " + "; ".join(report))


# ---------------------------------------------------------------- snapshots

def png_decode(path):
    b = open(path, "rb").read()
    check(b[:8] == b"\x89PNG\r\n\x1a\n", f"{path}: PNG signature")
    p, idat, ihdr, end = 8, b"", None, False
    while p < len(b):
        n, kind = struct.unpack(">I4s", b[p:p + 8])
        data = b[p + 8:p + 8 + n]
        crc = struct.unpack(">I", b[p + 8 + n:p + 12 + n])[0]
        check(zlib.crc32(kind + data) & 0xFFFFFFFF == crc, f"{path}: CRC of {kind}")
        if kind == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", data)
        elif kind == b"IDAT":
            idat += data
        elif kind == b"IEND":
            end = True
        p += 12 + n
    check(ihdr is not None and end, f"{path}: IHDR and IEND")
    w, h, depth, ctype, comp, filt, inter = ihdr
    check(depth == 8 and ctype in (2, 6) and comp == 0 and filt == 0 and inter == 0, f"{path}: 8-bit RGB(A), not interlaced")
    ch = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * ch
    check(len(raw) == h * (stride + 1), f"{path}: image data size")
    m7 = int.from_bytes(b"\x7f" * stride, "big")
    m8 = int.from_bytes(b"\x80" * stride, "big")

    def add(a, b):
        return ((a & m7) + (b & m7)) ^ ((a ^ b) & m8)

    rows, prev = [], bytes(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)]
        check(f <= 4, f"{path}: filter type {f}")
        if f == 1:
            s, k = int.from_bytes(line, "big"), 1
            while k * ch < stride:
                s = add(s, s >> (8 * ch * k))
                k *= 2
            line = s.to_bytes(stride, "big")
        elif f == 2:
            line = add(int.from_bytes(line, "big"), int.from_bytes(prev, "big")).to_bytes(stride, "big")
        elif f in (3, 4):
            out = bytearray(line)
            for i in range(stride):
                a = out[i - ch] if i >= ch else 0
                up = prev[i]
                c = prev[i - ch] if i >= ch else 0
                if f == 3:
                    out[i] = (out[i] + ((a + up) >> 1)) & 0xFF
                else:
                    pa, pb, pc = abs(up - c), abs(a - c), abs(a + up - 2 * c)
                    out[i] = (out[i] + (a if pa <= pb and pa <= pc else up if pb <= pc else c)) & 0xFF
            line = bytes(out)
        rows.append(line)
        prev = line
    return w, h, ch, rows


LIGHT = {"page": (0xF1, 0xED, 0xE5), "canvas": (0xFA, 0xF8, 0xF4), "border": (194, 188, 177), "accent": (0xA8, 0x4C, 0x12),
         "red": (0xA3, 0x32, 0x1F)}
DARK = {"page": (0x0B, 0x0D, 0x0E), "canvas": (0x11, 0x13, 0x15), "border": (69, 71, 73), "accent": (0xD6, 0x8A, 0x50),
        "red": (0xE0, 0x80, 0x6A)}


def audit_png(d):
    shots = {"studio-dark.png": DARK, "studio-light.png": LIGHT, "studio-playing.png": DARK}
    summary, sizes = [], set()
    for name, th in shots.items():
        w, h, ch, rows = png_decode(os.path.join(d, name))
        sizes.add((w, h))
        s = w / 1280.0
        check(w >= 1280 and abs(h / s - 800) < 1, f"{name}: {w} x {h} is 1280 x 800 at a scale")

        def px(x, y):
            o = int(x * s) * ch
            return tuple(rows[int(y * s)][o:o + 3])

        def phys(x, y):
            return tuple(rows[y][x * ch:x * ch + 3])

        def near(c, want, tol=3):
            return all(abs(c[k] - want[k]) <= tol for k in range(3))

        def count(x0, y0, x1, y1, pred, step=2):
            n = 0
            for y in range(int(y0 * s), int(y1 * s), step):
                r = rows[y]
                for x in range(int(x0 * s), int(x1 * s), step):
                    n += pred(tuple(r[x * ch:x * ch + 3]))
            return n

        # the page, the cards, the UI's own 1-pixel window border and its title bar buttons
        check(px(6, 60) == th["page"], f"{name}: page colour at (6, 60) is {px(6, 60)}, want {th['page']}")
        check(px(20, 75) == th["canvas"], f"{name}: the shelf card at (20, 75) is {px(20, 75)}, want {th['canvas']}")
        for where, (x, y) in (("left", (0, h // 2)), ("right", (w - 1, h // 2)), ("top", (w // 2, 0)), ("bottom", (w // 2, h - 1))):
            check(phys(x, y) == th["border"], f"{name}: {where} border pixel {phys(x, y)}, want {th['border']}")
        check(phys(1, h // 2) == th["page"], f"{name}: the border is one pixel wide")
        for label, lx in (("minimize", 1280 - 126), ("maximize", 1280 - 84), ("close", 1280 - 42)):
            ink = count(lx, 1, lx + 42, 50, lambda c: max(abs(c[k] - th["canvas"][k]) for k in range(3)) > 60, 1)
            check(ink >= 10, f"{name}: the {label} button's glyph ({ink} pixels)")
        # the brand: the accent of "/ synth" in the title bar's first 220 units
        brand = count(80, 10, 220, 45, lambda c: near(c, th["accent"], 40), 1)
        check(brand >= 30, f"{name}: the accent '/ synth' of the brand ({brand} pixels)")
        # the shelf: nine code badges and titles drawn (ink in each row of the shelf)
        rows_inked = 0
        for i in range(9):
            y0 = 66 + 12 + 8 + (30 if i < 4 else 60) + i * 56
            rows_inked += count(30, y0, 300, y0 + 50, lambda c: max(abs(c[k] - th["canvas"][k]) for k in range(3)) > 70) > 40
        check(rows_inked >= 9, f"{name}: the nine tracks of the shelf drawn ({rows_inked})")
        # the waterfall: many colours; the overview: bars in the series colour
        colours = set()
        for y in range(int(285 * s), int(420 * s), 3):
            r = rows[y]
            for x in range(int(710 * s), int(1250 * s), 3):
                colours.add(r[x * ch:x * ch + 3])
        check(len(colours) > 400, f"{name}: the waterfall heat map ({len(colours)} colours)")
        sat = count(360, 510, 1250, 625, lambda c: max(c) - min(c) > 35)
        check(sat > 2000, f"{name}: the waveform overview's coloured bars ({sat} samples)")
        if name == "studio-playing.png":
            red = count(640, 735, 800, 790, lambda c: c[0] > c[1] + 40 and c[0] > c[2] + 40)
            check(red > 10, f"{name}: the muted reverb's red M ({red} pixels)")
        summary.append(f"{name} {w}x{h} {len(colours)} waterfall colours")
    check(len(sizes) == 1, f"one size for all snapshots: {sizes}")
    print(f"audit png: {', '.join(summary)}; valid PNG (CRC, zlib, filters decoded here), theme page and card colours exact, the "
          f"1-pixel window border and title bar buttons, the brand, the nine tracks, the waterfall, the overview, the muted stem")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source")
    ap.add_argument("--deps")
    ap.add_argument("--workflows")
    ap.add_argument("--privacy")
    ap.add_argument("--deny-list")
    ap.add_argument("--any-author", action="store_true")
    ap.add_argument("--png")
    ap.add_argument("--binaries")
    ap.add_argument("--os")
    ap.add_argument("--cli-max", type=int, default=180000)
    ap.add_argument("--studio-max", type=int, default=450000)
    ap.add_argument("--sfx-max", type=int, default=12000)
    ap.add_argument("--glibc-max", default="2.34")
    ap.add_argument("--macos-min", default="12.0")
    a = ap.parse_args()
    if a.source:
        audit_source(a.source, a.deps)
    if a.workflows:
        audit_workflows(a.workflows)
    if a.privacy:
        audit_privacy(a.privacy, not a.any_author, a.deny_list or os.environ.get("ACUENS_DENY_LIST"))
    if a.binaries:
        audit_binaries(a.binaries, a.os, a.cli_max, a.studio_max, a.sfx_max, a.glibc_max, a.macos_min)
    if a.png:
        audit_png(a.png)


if __name__ == "__main__":
    main()
