#!/usr/bin/env python3
"""Acoustic parity of acuens-synth against an independent meter and a reference. Standard library only.

    test_parity.py --cli build/acuens-synth [--pack DIR] [--ffmpeg PATH] [--ref DIR] [--ui otp]

1. Renders the nine tracks with render-pack (or reads a pack already made).
2. Every WAV (nine BGM masters, nine with UI cues): the engine's own BS.1770-4 loudness and true
   peak (acuens-synth analyze, pure C99) against ffmpeg's ebur128 filter (peak=true): within
   0.25 LU and 0.35 dB. Gates on ffmpeg's numbers: -12.8 +- 0.25 LUFS, true peak <= -1.00 dBTP;
   the 24-bit samples decoded here: peak < 0.990.
3. The 6-band energy shares (20-90, 90-250, 250-700, 700-2500, 2500-8000, 8000-20000 Hz) of the
   BGM masters: the warm low mids and the chest, in their ranges; with --ref DIR, each band
   within 5 points of the same track rendered by the reference (files named like the pack's,
   analysed with the same meter).
4. The manifest's sync report: 81 beats and 8 keystrokes, no lag over 2 samples.

ffmpeg: --ffmpeg, else $FFMPEG, else ffmpeg on PATH; without it, step 2 compares nothing and says so.
"""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

fails = []


def check(cond, msg):
    if not cond:
        fails.append(msg)
        print(f"  FAIL: {msg}")


def analyze(cli, path):
    out = subprocess.run([cli, "analyze", path, "--json"], capture_output=True, check=True).stdout
    return json.loads(out)


def ffmpeg_meter(ff, path):
    err = subprocess.run([ff, "-nostats", "-hide_banner", "-nostdin", "-i", path, "-af", "ebur128=peak=true", "-f", "null", "-"],
                         capture_output=True).stderr.decode(errors="replace").split("Summary:")[-1]
    i = re.search(r"I:\s*(-?\d+(?:\.\d+)?)\s*LUFS", err)
    p = re.search(r"Peak:\s*(-?\d+(?:\.\d+)?)\s*dBFS", err)
    return (float(i.group(1)) if i else None), (float(p.group(1)) if p else None)


def wav_peak24(path):
    d = open(path, "rb").read()
    pos = 12
    while pos + 8 <= len(d):
        cid, n = d[pos:pos + 4], struct.unpack("<I", d[pos + 4:pos + 8])[0]
        if cid == b"data":
            body = d[pos + 8:pos + 8 + n]
            peak = 0
            for k in range(0, len(body), 3):
                v = body[k] | body[k + 1] << 8 | body[k + 2] << 16
                if v & 0x800000:
                    v -= 0x1000000
                peak = max(peak, abs(v))
            return peak / 8388608.0
        pos += 8 + n + (n & 1)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--pack")
    ap.add_argument("--ffmpeg")
    ap.add_argument("--ref")
    ap.add_argument("--ui", default="otp")
    a = ap.parse_args()
    cli = os.path.abspath(a.cli)
    ff = a.ffmpeg or os.environ.get("FFMPEG") or shutil.which("ffmpeg")
    tmp = None
    pack = a.pack
    if not pack:
        tmp = tempfile.mkdtemp(prefix="as-parity-")
        pack = tmp
        subprocess.run([cli, "render-pack", pack, "--ui", a.ui], check=True, capture_output=True)
    try:
        m = json.load(open(os.path.join(pack, "manifest.json"), encoding="utf-8"))
        print(f"parity: {len(m['tracks'])} tracks, UI cues '{m['ui']}', engine {m['version']}; ffmpeg: {'yes' if ff else 'not found'}")
        print(f"{'track':<24} {'file':<4} {'C99 I':>7} {'ffmpeg I':>8} {'dI':>6} {'C99 TP':>7} {'ff TP':>6} {'dTP':>5} {'peak':>6}  "
              f"bands % (20-90 / 90-250 / 250-700 / 0.7-2.5k / 2.5-8k / 8-20k)")
        worst_i = worst_tp = 0.0
        for t in m["tracks"]:
            for key in ("bgm", "ui_mix"):
                if key not in t:
                    continue
                path = os.path.join(pack, t[key]["file"])
                ours = analyze(cli, path)
                fi, ftp = ffmpeg_meter(ff, path) if ff else (None, None)
                peak = wav_peak24(path)
                bands = [100 * b for b in ours["bands"]]
                di = abs(ours["lufs"] - fi) if fi is not None else 0
                dtp = abs(ours["true_peak_dbtp"] - ftp) if ftp is not None else 0
                worst_i, worst_tp = max(worst_i, di), max(worst_tp, dtp)
                print(f"{t['code'] + ' ' + t['title']:<24} {'BGM' if key == 'bgm' else 'UI':<4} {ours['lufs']:7.2f} "
                      f"{fi if fi is not None else float('nan'):8.2f} {di:6.2f} {ours['true_peak_dbtp']:7.2f} "
                      f"{ftp if ftp is not None else float('nan'):6.2f} {dtp:5.2f} {peak:6.4f}  " + " / ".join(f"{b:4.1f}" for b in bands))
                check(peak < .990, f"{t['code']} {key}: decoded sample peak {peak:.4f}")
                check(ours["true_peak_dbtp"] <= -1.0, f"{t['code']} {key}: true peak {ours['true_peak_dbtp']:.2f} dBTP")
                check(abs(ours["lufs"] + 12.8) <= .25, f"{t['code']} {key}: {ours['lufs']:.2f} LUFS")
                if fi is not None:
                    check(di <= .25 and abs(fi + 12.8) <= .25, f"{t['code']} {key}: ffmpeg I {fi} vs {ours['lufs']:.2f}")
                    check(dtp <= .35 and ftp <= -1.0, f"{t['code']} {key}: ffmpeg TP {ftp} vs {ours['true_peak_dbtp']:.2f}")
                if key == "bgm":
                    check(30 <= bands[1] <= 52, f"{t['code']}: 90-250 Hz {bands[1]:.1f}% (warm low mids)")
                    check(8 <= bands[2] <= 22, f"{t['code']}: 250-700 Hz {bands[2]:.1f}% (chest)")
                    check(25 <= bands[0] <= 45, f"{t['code']}: 20-90 Hz {bands[0]:.1f}%")
                    if a.ref:
                        rp = os.path.join(a.ref, os.path.basename(path))
                        if os.path.exists(rp):
                            rb = [100 * b for b in analyze(cli, rp)["bands"]]
                            diff = [x - y for x, y in zip(bands, rb)]
                            print(f"{'  reference':<24} {'':<4} {'':>7} {'':>8} {'':>6} {'':>7} {'':>6} {'':>5} {'':>6}  " +
                                  " / ".join(f"{b:4.1f}" for b in rb) + "   (delta " + " ".join(f"{x:+.1f}" for x in diff) + ")")
                            check(max(abs(x) for x in diff) <= 5.0, f"{t['code']}: a band {max(diff, key=abs):+.1f} points from the reference")
                        else:
                            print(f"  (no reference {os.path.basename(path)})")
            s = t["sync"]
            check(s["beats"] == 81 and s["beat_max_lag_samples"] <= 2 and s["keys"] in (0, 8) and s["key_max_lag_samples"] <= 2,
                  f"{t['code']}: sync {s}")
        if ff:
            print(f"parity: C99 meter vs ffmpeg ebur128: worst |dI| {worst_i:.2f} LU (gate 0.25), worst |dTP| {worst_tp:.2f} dB (gate 0.35)")
        print(f"parity: {'PASS' if not fails else 'FAIL: ' + str(len(fails)) + ' checks'}")
        return 1 if fails else 0
    finally:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
