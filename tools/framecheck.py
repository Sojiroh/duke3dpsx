#!/usr/bin/env python3
"""Frozen-scene regression + timing check for renderer work.

Each scene is a debug build that warps into a level, runs PS1_FREEZE game tics without input and then stops
the world and the game clock (src/game/game.c), so the renderer redraws exactly the same frame for ever.
That gives (a) a screenshot that must be pixel-identical before and after a pure optimisation and (b)
per-frame timings without noise (the PROF lines of a frozen scene repeat exactly).

  python3 tools/framecheck.py --tag base            # build + run every scene, store results under fc-base/
  python3 tools/framecheck.py --tag new --ref base  # same, then compare screenshots and timings with fc-base/
  options: --scenes start,corridor   --jobs 2   --flags=-DFOO=1 (extra compiler flags for this tag; with "=",
  argparse rejects a separate value that starts with "-")

Results: fc-<tag>/<scene>.png, fc-<tag>/<scene>.txt (the PROF lines of the last frozen window) and a table on
stdout: rooms / drawrooms / drawmasks / drawalls / wallspans / planespans hblank ticks per frame (262 = one
vsync), quads per frame, vsyncs per 120 frames, and with --ref the number of differing pixels.
Exit code 1 when a scene failed to run or (with --ref) a screenshot differs.
"""
import argparse
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
COMMON = "-DPS1_PROF=1 -DPS1_NOSPROF=1 -DPS1_NOAUDIO=1 -DPS1_FREEZE=90"
SCENES = {
    # name: (extra flags, vsyncs to wait before the capture)
    "start":    ("-DPS1_WARP=11", 3000),                       # E1L1 opening view: outdoor, 44 sprites, heaviest
    "corridor": ("-DPS1_WARP=11 -DPS1_WARPX=18816 -DPS1_WARPY=40992 -DPS1_WARPANG=1536 -DPS1_WARPSECT=133", 2600),
    "e1l2":     ("-DPS1_WARP=12", 2800),
    "e2l1":     ("-DPS1_WARP=21", 2800),
    # heaviest views found by the level sweep (tools/tour.py, shots/tour_report.txt)
    "e2l9":     ("-DPS1_WARP=29 -DPS1_WARPX=60544 -DPS1_WARPY=49920 -DPS1_WARPANG=1024 -DPS1_WARPSECT=192", 5200),
    "e3l6":     ("-DPS1_WARP=36 -DPS1_WARPX=9600 -DPS1_WARPY=-29376 -DPS1_WARPANG=1792 -DPS1_WARPSECT=176", 5200),
    "e1l7":     ("-DPS1_WARP=17 -DPS1_WARPX=512 -DPS1_WARPY=36864 -DPS1_WARPANG=768 -DPS1_WARPSECT=95", 4600),
}
DEFAULT_SCENES = "start,corridor,e1l2,e2l1"   # the quick set; add e2l9,e3l6,e1l7 for the heavy views


def run_scene(tag, name, extra):
    flags, wait = SCENES[name]
    bdir = "build-fc-%s" % name   # one build dir per scene, reused by every tag (each holds a 190 MB disc image)
    out = os.path.join(ROOT, "fc-" + tag)
    env = dict(os.environ, BUILD_DIR=bdir, EXTRA_CFLAGS=" ".join([COMMON, flags, extra]).strip())
    b = subprocess.run(["./build.sh", "iso"], cwd=ROOT, env=env, capture_output=True, text=True)
    if b.returncode != 0:
        return name, None, "build failed:\n" + (b.stdout + b.stderr)[-1500:]
    shots = os.path.join(ROOT, bdir, "shots")
    cmd = [sys.executable, os.path.join(ROOT, "tools", "emu.py"), "--timeout", "900", "--watchdog", "400",
           "--out", shots, "--exe", os.path.join(ROOT, bdir, "duke3d.exe"),
           "--iso", os.path.join(ROOT, bdir, "duke3d.cue"), "wait %d" % wait, "shot frozen", "quit"]
    r = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True)
    log = r.stdout + r.stderr
    png = os.path.join(shots, "frozen.png")
    if r.returncode != 0 or not os.path.exists(png):
        return name, None, "run failed (rc %d):\n%s" % (r.returncode, log[-1500:])
    os.makedirs(out, exist_ok=True)
    os.replace(png, os.path.join(out, name + ".png"))
    # last complete PROF block (frozen: every block after streaming settled is the same)
    # a PROF cycle starts with its "PROF tex:" line and contains one "PROF <n> frames in" line
    lines = [l for l in log.splitlines() if l.startswith("PROF ")]
    idx = [i for i, l in enumerate(lines) if l.startswith("PROF tex:")]
    cycles = [lines[a:b] for a, b in zip(idx, idx[1:] + [len(lines)])]
    cycles = [c for c in cycles if any(re.match(r"PROF \d+ frames in", l) for l in c)]
    block = cycles[-1] if cycles else []
    prev = cycles[-2] if len(cycles) > 1 else []
    last3 = cycles[-3:]
    def num1(pat, src):
        for l in src:
            m = re.search(pat, l)
            if m:
                return int(m.group(1))
        return -1
    def num(pat):
        # the emulator console occasionally garbles a character: a frozen scene repeats its numbers, so take
        # the most common value of the last three cycles
        v = [x for x in (num1(pat, c) for c in last3) if x >= 0]
        return max(set(v), key=v.count) if v else -1
    vals = {
        "vsyncs": num(r"frames in (\d+) vsyncs"), "rooms": num(r" rooms (\d+) rest"),
        "drawrooms": num(r"drawrooms (\d+) "), "drawmasks": num(r"drawmasks (\d+) "),
        "drawalls": num(r"drawalls (\d+) "), "wallspans": num(r"wallspans (\d+) "),
        "planespans": num(r"planespans (\d+) "), "quads": num(r"quads (\d+) "),
        "prev_rooms": num1(r" rooms (\d+) rest", prev),
        "flat": 0 if sum(any("flat/frame 0.00" in l for l in c) for c in last3) * 2 >= len(last3) else 1,
    }
    with open(os.path.join(out, name + ".txt"), "w") as f:
        f.write("".join("%s=%d\n" % kv for kv in vals.items()) + "\n".join(block) + "\n")
    return name, vals, ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--ref")
    ap.add_argument("--scenes", default=DEFAULT_SCENES)
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--flags", default="")
    a = ap.parse_args()
    names = [s for s in a.scenes.split(",") if s]
    with ThreadPoolExecutor(max_workers=a.jobs) as ex:
        res = list(ex.map(lambda n: run_scene(a.tag, n, a.flags), names))
    bad = 0
    keys = ["rooms", "drawrooms", "drawmasks", "drawalls", "wallspans", "planespans", "quads", "vsyncs"]
    print("%-9s " % "scene" + " ".join("%10s" % k for k in keys) + ("   diff_px  rooms_vs_ref" if a.ref else ""))
    for name, vals, err in res:
        if vals is None:
            print("%-9s FAILED: %s" % (name, err))
            bad = 1
            continue
        row = "%-9s " % name + " ".join("%10d" % vals[k] for k in keys)
        if vals["prev_rooms"] >= 0 and abs(vals["prev_rooms"] - vals["rooms"]) > 3 and abs(vals["prev_rooms"] - vals["rooms"]) < 200:
            row += "  (not settled: previous window rooms %d)" % vals["prev_rooms"]
        if vals["flat"]:
            row += "  (untextured quads present: streaming not settled)"
        if a.ref:
            from PIL import Image
            import numpy as np
            p0 = os.path.join(ROOT, "fc-" + a.ref, name + ".png")
            p1 = os.path.join(ROOT, "fc-" + a.tag, name + ".png")
            if not os.path.exists(p0):
                row += "   no reference"
            else:
                x = np.array(Image.open(p0).convert("RGB")).astype(int)
                y = np.array(Image.open(p1).convert("RGB")).astype(int)
                d = int((np.abs(x - y).sum(axis=2) > 0).sum()) if x.shape == y.shape else -1
                ref_rooms = -1
                t0 = os.path.join(ROOT, "fc-" + a.ref, name + ".txt")
                if os.path.exists(t0):
                    m = re.search(r"^rooms=(\d+)", open(t0).read(), re.M)
                    ref_rooms = int(m.group(1)) if m else -1
                pct = (" %+.1f%%" % (100.0 * (vals["rooms"] - ref_rooms) / ref_rooms)) if ref_rooms > 0 else ""
                row += "   %7d  %d -> %d%s" % (d, ref_rooms, vals["rooms"], pct)
                if d != 0:
                    bad = 1
        print(row)
    sys.exit(bad)


if __name__ == "__main__":
    main()
