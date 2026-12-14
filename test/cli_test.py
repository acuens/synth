#!/usr/bin/env python3
"""End-to-end tests of the acuens-synth CLI. Standard library only.

    cli_test.py build/acuens-synth[.exe]

Every command and its errors: list, render (24-bit, 32-bit float, raw f32le on stdout), the same
bytes twice, a preset as .asynth text rendering to the same bytes, the custom demo with its own
cues and the sync check, analyze (text, JSON, standard input, and its peak memory), loudness and
true-peak targets, a silent score left at 0 dB, UTF-8 (Chinese) directories and file names for
render, analyze, scores and render-pack (nine BGM and nine UI WAVs, their SHA-256 in
manifest.json, the sync and loudness gates), and malformed input or unknown options refused
with the documented exit status.
"""
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

checks = 0


def check(cond, msg):
    global checks
    checks += 1
    if not cond:
        print(f"cli_test: FAIL: {msg}", file=sys.stderr)
        sys.exit(1)


def run(cli, *args, stdin=None):
    p = subprocess.run([cli, *args], input=stdin, capture_output=True)
    return p.returncode, p.stdout, p.stderr.decode("utf-8", "replace")


def peak_memory_mib(cmd):
    """exit status, stdout and the peak memory of a child in MiB: Windows the commit peak
    (PeakPagefileUsage) or the working set peak, whichever is larger; POSIX the largest RSS"""
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        class PMC(ctypes.Structure):
            _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD), ("PeakWorkingSetSize", ctypes.c_size_t),
                        ("WorkingSetSize", ctypes.c_size_t), ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPagedPoolUsage", ctypes.c_size_t), ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                        ("PeakPagefileUsage", ctypes.c_size_t)]
        k32 = ctypes.WinDLL("kernel32")
        k32.K32GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.POINTER(PMC), wintypes.DWORD]
        k32.K32GetProcessMemoryInfo.restype = wintypes.BOOL
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out, _ = p.communicate()  # the process handle stays open: its counters outlive it
        pmc = PMC()
        pmc.cb = ctypes.sizeof(PMC)
        check(k32.K32GetProcessMemoryInfo(int(p._handle), ctypes.byref(pmc), pmc.cb), "GetProcessMemoryInfo")
        return p.returncode, out, max(pmc.PeakPagefileUsage, pmc.PeakWorkingSetSize) / 2 ** 20
    helper = ("import resource, subprocess, sys; p = subprocess.run(sys.argv[1:], capture_output=True); "
              "sys.stdout.buffer.write(b'%d %d\\n' % (p.returncode, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss) + p.stdout)")
    out = subprocess.run([sys.executable, "-I", "-c", helper, *cmd], capture_output=True).stdout
    head, _, rest = out.partition(b"\n")
    rc, rss = (int(x) for x in head.split())
    return rc, rest, rss / (2 ** 20 if sys.platform == "darwin" else 2 ** 10)


def wav_info(data):
    check(data[:4] == b"RIFF" and data[8:12] == b"WAVE", "RIFF/WAVE header")
    pos, fmt, dpos, dlen = 12, None, None, None
    while pos + 8 <= len(data):
        cid, n = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", data[pos + 8:pos + 24])
        elif cid == b"data":
            dpos, dlen = pos + 8, n
            break
        pos += 8 + n + (n & 1)
    check(fmt is not None and dpos is not None, "fmt and data chunks")
    check(struct.unpack("<I", data[4:8])[0] == len(data) - 8, "RIFF length")
    return fmt, dpos, dlen


def main():
    cli = os.path.abspath(sys.argv[1])
    tmp = tempfile.mkdtemp(prefix="as-cli-")
    try:
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        rc, out, _ = run(cli, "--version")
        check(rc == 0 and out.decode().startswith("acuens-synth 1.0.0"), f"--version: {out!r}")
        rc, out, _ = run(cli, "list")
        text = out.decode("utf-8")
        check(rc == 0 and all(c in text for c in ("A1", "A2", "A3", "A4", "B1", "B2", "B3", "B4", "B5")), "list: the nine presets")
        rc, out, _ = run(cli, "--help")
        check(rc == 0 and b"render-pack" in out, "--help")

        # render, 24-bit, twice: the same bytes
        a = os.path.join(tmp, "a1.wav")
        b = os.path.join(tmp, "a1b.wav")
        rc, _, err = run(cli, "render", "A1", "-o", a, "--verify-sync", "--diagnostic")
        check(rc == 0 and "sync verification: PASS" in err and "LUFS" in err, f"render A1: {err}")
        data = open(a, "rb").read()
        fmt, dpos, dlen = wav_info(data)
        check(fmt == (1, 2, 48000, 288000, 6, 24) and dlen == 1113600 * 6, f"24-bit stereo 48 kHz, 23.2 s: {fmt} {dlen}")
        run(cli, "render", "a1", "-o", b)
        check(open(b, "rb").read() == data, "the same score renders to the same bytes")
        sha = hashlib.sha256(data).hexdigest()

        # 32-bit float and raw f32le to stdout: the same samples
        f = os.path.join(tmp, "a1f.wav")
        rc, _, _ = run(cli, "render", "A1", "-o", f, "--format", "wav32")
        fd = open(f, "rb").read()
        fmt, dpos, dlen = wav_info(fd)
        check(rc == 0 and fmt[0] == 3 and fmt[5] == 32 and b"fact" in fd[:80] and dlen == 1113600 * 8, f"32-bit float WAV: {fmt}")
        rc, raw, _ = run(cli, "render", "A1", "-o", "-", "--format", "raw-f32")
        check(rc == 0 and len(raw) == 1113600 * 8 and raw == fd[dpos:dpos + dlen], "raw f32le on stdout: the float WAV's samples")
        first = struct.unpack("<8f", raw[48000 * 8 * 4:48000 * 8 * 4 + 32])
        check(any(abs(v) > 1e-4 for v in first) and all(abs(v) < 1 for v in first), "audible, in range")

        # a preset as text renders to the same bytes
        rc, score, _ = run(cli, "score", "A1")
        sp = os.path.join(tmp, "a1.asynth")
        open(sp, "wb").write(score)
        c = os.path.join(tmp, "a1c.wav")
        rc, _, err = run(cli, "render", sp, "-o", c)
        check(rc == 0 and hashlib.sha256(open(c, "rb").read()).hexdigest() == sha, f"A1 as .asynth text: the same bytes ({err})")
        po = os.path.join(root, "presets", "obsidian_core.asynth")
        rc, _, err = run(cli, "render", po, "-o", c)
        check(rc == 0 and hashlib.sha256(open(c, "rb").read()).hexdigest() == sha, "presets/obsidian_core.asynth is A1")

        # the custom demo with its own cues, then without
        demo = os.path.join(root, "presets", "custom_demo.asynth")
        d = os.path.join(tmp, "demo.wav")
        rc, _, err = run(cli, "render", demo, "-o", d, "--verify-sync")
        check(rc == 0 and "UI cues: custom" in err and "8 keystrokes, max lag 0" in err, f"custom demo with its cues: {err}")
        check(" + UI: " in err, f"the label reads ' + UI:': {err.splitlines()[0]}")
        demo_sha = hashlib.sha256(open(d, "rb").read()).hexdigest()
        rc, _, err = run(cli, "render", demo, "-o", d, "--ui", "none")
        check(rc == 0 and " + UI " not in err, "custom demo, music alone")

        # analyze
        rc, out, _ = run(cli, "analyze", a, "--json")
        j = json.loads(out)
        check(rc == 0 and abs(j["lufs"] + 12.8) < .05 and j["true_peak_dbtp"] <= -1.0 and abs(sum(j["bands"]) - 1) < 1e-3,
              f"analyze --json: {j}")
        check(abs(j["seconds"] - 23.2) < 1e-6 and j["rate"] == 48000, "analyze: length and rate")
        rc, out, _ = run(cli, "analyze", a)
        check(rc == 0 and b"LUFS" in out and b"dBTP" in out and b"90-250 Hz" in out, "analyze, text")
        # standard input: a pipe, read in growing chunks (no size to ask)
        rc, out, _ = run(cli, "analyze", "-", "--json", stdin=open(a, "rb").read())
        js = json.loads(out)
        check(rc == 0 and all(js[k] == j[k] for k in ("lufs", "true_peak_dbtp", "sample_peak", "frames", "bands")),
              f"analyze - (standard input): {js}")
        # the memory analyze takes: a buffer of the file's size, never of its 2000 MiB limit
        rc, out, mem = peak_memory_mib([cli, "analyze", a, "--json"])
        check(rc == 0 and json.loads(out)["frames"] == 1113600, "analyze under the memory probe")
        check(mem < 100, f"analyze of a {os.path.getsize(a) / 2 ** 20:.1f} MiB WAV peaks at {mem:.1f} MiB (limit 100)")
        analyze_mib = mem

        # UTF-8 paths: a Chinese directory and file names, for render, analyze and a score
        cn = os.path.join(tmp, "中文目录")
        os.makedirs(cn)
        cw = os.path.join(cn, "中文输出.wav")
        rc, _, err = run(cli, "render", "A1", "-o", cw)
        check(rc == 0 and os.path.isfile(cw) and hashlib.sha256(open(cw, "rb").read()).hexdigest() == sha,
              f"render A1 -o 中文目录/中文输出.wav: {err.strip()[-200:]}")
        rc, out, _ = run(cli, "analyze", cw, "--json")
        jc = json.loads(out) if rc == 0 else {}
        check(rc == 0 and b'"lufs": -12.800' in out and jc.get("file") == cw, f"analyze 中文目录/中文输出.wav --json: {out[:200]!r}")
        cs = os.path.join(cn, "自定义谱面.asynth")
        shutil.copyfile(demo, cs)
        co = os.path.join(cn, "自定义输出.wav")
        rc, _, err = run(cli, "render", cs, "-o", co)
        check(rc == 0 and hashlib.sha256(open(co, "rb").read()).hexdigest() == demo_sha,
              f"render 中文目录/自定义谱面.asynth -o 中文目录/自定义输出.wav: {err.strip()[-200:]}")

        # a silent mix: no gain to lift the floor (BS.1770 has no block above -70 LKFS)
        rc, text, _ = run(cli, "score", "A1")
        for name, mix in (("silent", "bass=0"), ("faint", "bass=0.00001")):
            sp = os.path.join(tmp, name + ".asynth")
            open(sp, "wb").write(text + ("mix drums=0 fills=0 %s keep=0 lead=0 glass=0 strings=0 choir=0 end=0 room=0 punch=0 echo=0\n"
                                         % mix).encode())
            so = os.path.join(tmp, name + ".wav")
            rc, _, err = run(cli, "render", sp, "-o", so)
            check(rc == 0 and "final gain +0.00 dB" in err, f"a {name} mix keeps a final gain of 0 dB: {err.strip()[-200:]}")
            rc, out, _ = run(cli, "analyze", so, "--json")
            jo = json.loads(out)
            check(rc == 0 and jo["true_peak_dbtp"] < (-200 if name == "silent" else -90), f"the {name} mix stays where it was: {jo}")

        # loudness and true-peak targets
        rc, _, err = run(cli, "render", "B1", "-o", c, "--lufs", "-16", "--tp", "-2")
        rc2, out, _ = run(cli, "analyze", c, "--json")
        j = json.loads(out)
        check(rc == 0 and j["true_peak_dbtp"] <= -2.0 + 1e-3 and j["lufs"] <= -16 + .05, f"--lufs -16 --tp -2: {j['lufs']} {j['true_peak_dbtp']}")
        rc, _, err = run(cli, "render", "B2", "-o", c, "--ui", "entropy")
        check(rc == 0 and "UI cues: entropy" in err, "--ui entropy")

        # errors and their exit status
        bad = os.path.join(tmp, "bad.asynth")
        open(bad, "w").write("asynth 1\nbpm 120\nbar 0 root=33 arp=1,2 chord=45 top=76 chimes=81\n")
        for args, want, what in (((), 2, "no command"), (("render", "A1"), 2, "render without -o"),
                                 (("render", "Z9", "-o", c), 1, "an unknown preset"),
                                 (("render", bad, "-o", c), 1, "a malformed score"),
                                 (("render", "A1", "-o", c, "--lufs", "0"), 2, "--lufs out of range"),
                                 (("render", "A1", "-o", c, "--format", "mp3"), 2, "an unknown format"),
                                 (("render", "A1", "-o", c, "--ui", "custom"), 2, "custom cues without cue lines"),
                                 (("render", "A1", "-o", os.path.join(tmp, "no", "such", "dir", "x.wav")), 1, "an unwritable path"),
                                 (("analyze", bad), 1, "analyze of a text file"), (("frobnicate",), 2, "an unknown command"),
                                 (("analyze", "--bogus", a), 2, "analyze --bogus"), (("analyze", "-x", a), 2, "analyze -x"),
                                 (("analyze", a, a), 2, "analyze of two files"), (("bench", "--bogus"), 2, "bench --bogus"),
                                 (("bench", "--runs"), 2, "bench --runs without a count")):
            rc, _, err = run(cli, *args)
            check(rc == want and err.strip(), f"{what}: exit {rc} (want {want}): {err.strip()[:120]}")
        rc, _, err = run(cli, "render", bad, "-o", c)
        check("line 3" in err, f"the parse error names its line: {err.strip()}")

        # render-pack: nine BGM, nine UI mixes, the manifest
        pk = os.path.join(tmp, "合集 pack")  # UTF-8 and a space: directories, nine and nine WAVs, the manifest
        rc, _, err = run(cli, "render-pack", pk, "--ui", "otp")
        check(rc == 0 and "9 tracks" in err, f"render-pack: {err[-400:]}")
        m = json.load(open(os.path.join(pk, "manifest.json"), encoding="utf-8"))
        check(m["version"] == "1.0.0" and len(m["tracks"]) == 9 and m["ui"] == "otp", "manifest: version, nine tracks")
        for t in m["tracks"]:
            for key in ("bgm", "ui_mix"):
                e = t[key]
                p = os.path.join(pk, e["file"])
                blob = open(p, "rb").read()
                check(hashlib.sha256(blob).hexdigest() == e["sha256"] and len(blob) == e["bytes"], f"{t['code']} {key}: SHA-256 and size")
                check(abs(e["lufs"] + 12.8) <= .25 and e["true_peak_dbtp"] <= -1.0 and e["sample_peak"] < .99,
                      f"{t['code']} {key}: {e['lufs']} LUFS {e['true_peak_dbtp']} dBTP")
            s = t["sync"]
            check(s["pass"] and s["beats"] == 81 and s["beat_max_lag_samples"] <= 2 and s["keys"] == 8 and s["key_max_lag_samples"] <= 2,
                  f"{t['code']} sync {s}")
        check(m["tracks"][0]["bgm"]["sha256"] == sha, "render-pack's A1 is the A1 of render")
        print(f"cli_test: {checks} checks PASS (render 24/32-bit and raw stdout, the same bytes twice and from .asynth text, the "
              f"custom demo and its cues, analyze from a file and from standard input (peak memory {analyze_mib:.1f} MiB for a "
              f"{os.path.getsize(a) / 2 ** 20:.1f} MiB WAV), targets, a silent and a faint mix at 0 dB, Chinese directory and file "
              f"names for render, analyze, a score and render-pack, 15 error cases, render-pack of 18 WAVs with SHA-256, sync and "
              f"loudness in manifest.json)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
