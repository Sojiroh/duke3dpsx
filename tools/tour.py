#!/usr/bin/env python3
"""Level sweep ("tour") of the PS1 port: runs a -DPS1_TOUR=1 build in the PCSX-Redux harness, collects the TOUR/PROF
lines, detects crashes and hangs and writes shots/tour_report.txt.  Builds nothing.

Build (own build dir; add -DPS1_TOUR_ONLY=n for a single level, n = 1..30; -DPS1_NOSPROF=1 keeps the 72 KB primitive
buffers of the release build, see src/ps1/video.c, and the sweep does not use the sampler):
  BUILD_DIR=build-tour EXTRA_CFLAGS="-DPS1_PROF=1 -DPS1_NOSPROF=1 -DPS1_TOUR=1 -DPS1_NOAUDIO=1" ./build.sh iso
Run:
  python3 tools/tour.py --build-dir build-tour                  # all 30 levels, resumes past crashes/hangs
  python3 tools/tour.py --build-dir build-tour --first 12 --last 14

Levels are numbered 1..30: E1L1-8 = 1-8, E2L1-11 = 9-19, E3L1-11 = 20-30.  The first/last level are two words of
initialised data in the game (tour_first/tour_last): this script patches them in a copy of the .exe
(build-dir/duke3d_tour.exe), so resuming after a crash needs no rebuild (a build with -DPS1_TOUR_START=n does the same).
The game prints (per level) TOUR START, TOUR STOP (one per visited sector), TOUR H (heading change), TOUR <map> key=value
and TOUR TOP; after the last level TOUR DONE.  This script also reads the PS1_PROF lines (PROF tex / PROF alloc fail /
PROF frame max) for what the game itself cannot see (flat quads, allocation failures).
A run that dies (CPU exception, watchdog, no output for --stall seconds) is attributed to the level and stop/heading it
died in; the sweep goes on with the next level (--no-resume stops instead).
"""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu  # noqa: E402  (harness: Lua script generator, PCSX-Redux lookup, symbolizer)

ROOT = emu.ROOT
NLEVELS = 30
LIMITS = {"spr": 2048, "sort": 512, "scans": 1024, "prim": 73728}   # prim = PRIMBUF_SIZE (src/ps1/video.c)


def label(n):
    m = n - 1
    if m < 8:
        return "E1L%d" % (m + 1)
    if m < 19:
        return "E2L%d" % (m - 8 + 1)
    return "E3L%d" % (m - 19 + 1)


def warp_args(r):
    """Compile-time flags that start the level at a recorded view (PS1_WARP=EL, the benchmarks' WARPX/Y/ANG/SECT)."""
    lab = r["label"]
    pos = "-DPS1_WARPX=%d -DPS1_WARPY=%d -DPS1_WARPANG=%d -DPS1_WARPSECT=%d" % (r["x"], r["y"], r["ang"], r["sect"])
    if len(lab) > 4:   # E2L10, E2L11...: PS1_WARP=EL has one digit for the level
        return "(PS1_WARP cannot name %s: set ud.m_level_number by hand) %s" % (lab, pos)
    return "-DPS1_WARP=%s%s %s" % (lab[1], lab[3:], pos)


def patch_exe(src, dst, elf, first, last):
    """Copy of the PS-X EXE with tour_first/tour_last (initialised .data words) set."""
    emu.ELF = elf
    data = bytearray(open(src, "rb").read())
    if data[:8] != b"PS-X EXE":
        raise SystemExit("%s is not a PS-X EXE" % src)
    taddr, tsize = struct.unpack_from("<II", data, 0x18)
    for name, val in (("tour_first", first), ("tour_last", last)):
        a = emu.symbol_addr(name)
        if not a:
            raise SystemExit("symbol %s not found in %s: build with -DPS1_TOUR=1" % (name, elf))
        off = a - taddr
        if not 0 <= off <= tsize - 4:
            raise SystemExit("%s (0x%08x) is outside the EXE image" % (name, a))
        struct.pack_into("<I", data, 0x800 + off, val)
    open(dst, "wb").write(data)


REPORT_KEYS = ("n", "frames", "stops", "skipped", "sectors", "rmax", "rmax_x", "rmax_y", "rmax_sect", "rmax_ang", "rmax_stop",
               "rmean", "rwarm", "minfree", "drops", "maxspr", "maxsort", "maxscans", "vram", "eol", "healed", "aborted")
KV = re.compile(r"(\w+)=(-?\d+)")
RE_TEX = re.compile(r"PROF tex: .*?vram (\d+)%.*?flat/frame (\d+)\.(\d+) \| prims: max list (\d+) bytes, dropped 3D (\d+)")
RE_FMAX = re.compile(r"PROF frame max (\d+) vsyncs \(phase ([^)]*)\)")
RE_SPR = re.compile(r"PROF sprites: peak (\d+) of")


class Level:
    def __init__(self, n):
        self.n = n
        self.d = {"n": n, "label": label(n), "status": "NOT RUN", "anomalies": []}
        self.prof = {"flat": 0.0, "flatmax": 0.0, "drops": 0, "vram": 0, "list": 0, "fmax": 0, "allocfail": 0, "spr": 0}
        self.stops = 0
        self.last_stop = None
        self.head = 0


def run_once(args, first, last, results, logf, anomalies):
    """One emulator run for levels first..last.  Returns (next level to run, stop sweep)."""
    build = os.path.abspath(os.path.join(ROOT, args.build_dir))
    elf = os.path.join(build, "duke3d.elf")
    exe_src = os.path.join(build, "duke3d.exe")
    exe = os.path.join(build, "duke3d_tour%s.exe" % args.tag)
    iso = os.path.join(build, "duke3d.cue")
    out = os.path.join(build, "shots_tour%s" % args.tag)
    for p in (elf, exe_src, iso):
        if not os.path.exists(p):
            raise SystemExit("missing %s (build first)" % p)
    patch_exe(exe_src, exe, elf, first, last)
    os.makedirs(out, exist_ok=True)
    for stale in ("crash.png", "hang.png", "crash.raw", "hang.raw", "crash.meta", "hang.meta"):
        try:
            os.remove(os.path.join(out, stale))
        except OSError:
            pass
    redux = emu.find_redux(args.redux)
    lua = os.path.join(out, "script.lua")
    open(lua, "w").write(emu.gen_lua(["wait 1000000000", "quit"], out, emu.symbol_addr("video_framecount"), args.watchdog))
    cmd = [redux, "-no-ui", "-run", "-fastboot", "-no-update", "-stdout", "-lua_stdout", "-dofile", lua,
           "-interpreter", "-2mb", "-iso", iso, "-exe", exe]
    env = dict(os.environ, HOME=os.path.join(out, "home"))
    os.makedirs(env["HOME"], exist_ok=True)
    print("[tour] levels %d-%d: %s" % (first, last, " ".join(cmd)), flush=True)

    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True, errors="replace")
    st = {"last": time.time(), "killed": None}

    def monitor():
        t0 = time.time()
        while p.poll() is None:
            time.sleep(2)
            now = time.time()
            if now - st["last"] > args.stall:
                st["killed"] = "stalled: no emulator output for %d s" % args.stall
            elif now - t0 > args.timeout:
                st["killed"] = "run timeout (%d s)" % args.timeout
            else:
                continue
            p.kill()
            return

    threading.Thread(target=monitor, daemon=True).start()

    cur = first                 # level the game is in / loading
    phase = "load"              # "load" until TOUR START, then "tour"
    lv = {}                     # n -> Level
    exc_line = None
    done = False
    fatal_lines = []
    watchdogs = 0

    def level(n):
        if n not in lv:
            lv[n] = Level(n)
        return lv[n]

    for raw in p.stdout:
        st["last"] = time.time()
        ln = raw.rstrip("\r\n")
        if not ln.strip() or ln.startswith("(Table)") or "ImGui" in ln:
            continue
        if ln.startswith("(String)") and not (".lua" in ln or "attempt" in ln or "error" in ln.lower()):
            continue
        if ln.startswith("EXCEPTION"):
            ln = emu.symbolize(ln)
        logf.write(ln + "\n")
        if ln.startswith("TOUR"):
            logf.flush()
            w = ln.split()
            if ln.startswith("TOUR START "):
                cur = int(dict(KV.findall(ln)).get("n", cur))
                phase = "tour"
                level(cur).d["status"] = "RUNNING"
                print("[tour] " + ln, flush=True)
            elif ln.startswith("TOUR STOP "):
                L = level(cur)
                m = re.search(r"STOP \S+ (\d+) sect=(-?\d+) x=(-?\d+) y=(-?\d+)", ln)
                if m:
                    L.stops = int(m.group(1)) + 1
                    L.last_stop = {"stop": int(m.group(1)), "sect": int(m.group(2)), "x": int(m.group(3)), "y": int(m.group(4))}
                    L.head = 0
            elif ln.startswith("TOUR H "):
                level(cur).head = int(w[2])
            elif ln.startswith("TOUR TOP "):
                kv = dict((k, int(v)) for k, v in KV.findall(ln))
                L = level(int(kv["n"]))
                L.d["top"] = {"ticks": kv["ticks"], "x": kv["x"], "y": kv["y"], "sect": kv["sect"], "ang": kv["ang"],
                              "stop": kv["stop"], "n": kv["n"], "label": label(kv["n"])}
            elif ln.startswith("TOUR ANOMALY"):
                L = level(cur)
                L.d["anomalies"].append(ln[len("TOUR ANOMALY "):] + "  [last stop %s heading %d]" % (
                    L.last_stop and "%d sect %d (%d,%d)" % (L.last_stop["stop"], L.last_stop["sect"], L.last_stop["x"], L.last_stop["y"]), L.head))
                print("[tour] " + ln, flush=True)
            elif ln.startswith("TOUR DONE"):
                done = True
                print("[tour] TOUR DONE", flush=True)
                break
            elif ln.startswith("TOUR BEGIN"):
                print("[tour] " + ln, flush=True)
            elif re.match(r"TOUR E\d+L+\d+ n=", ln):
                kv = dict((k, int(v)) for k, v in KV.findall(ln))
                for key in REPORT_KEYS:   # the console sometimes duplicates/drops a character ("maxsscans=85")
                    if key not in kv:
                        alt = [k for k in kv if k not in REPORT_KEYS and len(k) == len(key) + 1 and
                               any(k[:i] + k[i + 1:] == key for i in range(len(k)))]
                        kv[key] = kv.pop(alt[0]) if alt else 0
                        if not alt:
                            level(kv["n"]).d["anomalies"].append("garbled TOUR line: key %s missing (see tour_log.txt)" % key)
                n = kv["n"]
                L = level(n)
                L.d.update(kv)
                L.d["status"] = "ABORTED (gameexit)" if kv.get("aborted") else "OK"
                print("[tour] " + ln, flush=True)
                cur = n + 1
                phase = "load"
            continue
        if ln.startswith("PROF"):
            L = level(cur)
            m = RE_TEX.search(ln)
            if m and phase == "tour":
                fl = int(m.group(2)) + int(m.group(3)) / 100.0
                L.prof["flat"] += fl * 120
                L.prof["flatmax"] = max(L.prof["flatmax"], fl)
                L.prof["vram"] = max(L.prof["vram"], int(m.group(1)))
                L.prof["list"] = max(L.prof["list"], int(m.group(4)))
                L.prof["drops"] += int(m.group(5))
            elif ln.startswith("PROF alloc fail") and phase == "tour":
                L.prof["allocfail"] += 1
            else:
                m = RE_FMAX.search(ln)
                if m and phase == "tour":
                    if int(m.group(1)) >= 60:   # a 1+ second frame inside a 120-frame window
                        L.d["anomalies"].append("one frame took %s vsyncs (phase %s) in the 120-frame window ending at stop %s heading %d" % (
                            m.group(1), m.group(2), L.last_stop and L.last_stop["stop"], L.head))
                    L.prof["fmax"] = max(L.prof["fmax"], int(m.group(1)))
                m = RE_SPR.search(ln)
                if m and phase == "tour":
                    L.prof["spr"] = max(L.prof["spr"], int(m.group(1)))
            continue
        if ln.startswith("FATAL") or ln.startswith("gameexit"):
            L = level(cur)
            fatal_lines.append((cur, ln))
            L.d["anomalies"].append("%s  [phase %s, last stop %s heading %d]" % (
                ln, phase, L.last_stop and "%d sect %d" % (L.last_stop["stop"], L.last_stop["sect"]), L.head))
            print("[tour] " + ln, flush=True)
            continue
        if ln.startswith("EXCEPTION"):
            if "WATCHDOG" in ln:
                watchdogs += 1
                level(cur).d["watchdog"] = level(cur).d.get("watchdog", 0) + 1
            elif "final state" in ln or "(sample)" in ln:
                pass
            else:
                exc_line = ln
                print("[tour] " + ln, flush=True)
    try:
        if done or st["killed"]:
            p.kill()
        rc = p.wait(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = p.wait()

    for stem in ("crash", "hang"):
        emu.raw_to_png(out, stem)

    # attribute an abnormal end to the level it happened in
    stop_sweep = False
    nxt = last + 1
    if not done and cur > NLEVELS:
        print("[tour] run ended after the last level report without TOUR DONE")
    elif not done:
        L = level(cur)
        if rc == 3 or exc_line:
            kind = "CRASH"
        elif rc == 4:
            kind = "HANG (watchdog)"
        elif st["killed"]:
            kind = "HANG (%s)" % st["killed"]
        elif rc == 0:
            kind = "TRUNCATED (run ended before TOUR DONE)"
        else:
            kind = "ABNORMAL EXIT rc=%s" % rc
        L.d["status"] = kind
        L.d["phase"] = phase
        if L.last_stop:
            L.d["crash_at"] = {"stop": L.last_stop["stop"], "sect": L.last_stop["sect"], "x": L.last_stop["x"],
                               "y": L.last_stop["y"], "head": L.head, "ang": L.head * 256, "phase": phase}
        else:
            L.d["crash_at"] = {"phase": phase}
        if exc_line:
            L.d["exception"] = exc_line
        for stem in ("crash", "hang"):
            src = os.path.join(out, stem + ".png")
            if os.path.exists(src):
                dst = os.path.join(args.shots, "tour_%s_%s.png" % (stem, L.d["label"]))
                shutil.copyfile(src, dst)
                L.d["shot"] = dst
        msg = "%s in %s (level %d)%s" % (kind, L.d["label"], cur, " at stop %s heading %d" % (L.last_stop["stop"], L.head) if L.last_stop else " during %s" % phase)
        print("[tour] " + msg, flush=True)
        nxt = cur + 1
        if kind.startswith("TRUNCATED") or args.no_resume:
            stop_sweep = True

    for n, L in lv.items():
        if n < first or n > last or L.d["status"] == "NOT RUN":
            continue
        L.d["prof"] = L.prof
        results[n] = L.d
    return nxt, stop_sweep


def fmt(v, w=0):
    s = "-" if v is None else str(v)
    return s.rjust(w) if w else s


def write_report(args, results, path):
    L = []
    L.append("PS1 level sweep (tools/tour.py), %s" % time.strftime("%Y-%m-%d %H:%M"))
    L.append("build: %s; levels E1L1-8 (1-8), E2L1-11 (9-19), E3L1-11 (20-30); ~50 stops/level, 8 headings x 4 frames" % args.build_dir)
    L.append("rooms = displayrooms() time in hblank ticks (262 = one vsync); rwarm = worst frame after the first heading of a stop")
    L.append("minfree = bytes left in the primitive buffer before the flip; flat/fr, flatTot, allocF come from the PROF lines (every stop is a teleport onto a cold texture cache, so flat quads are worse than in normal play)")
    L.append("")
    hdr = ("rmax", "rmean", "rwarm", "minfree", "drop3d", "spr", "sort", "scans", "vram%", "flat/fr", "flatTot", "allocF", "fmaxVs")
    L.append("%-9s %-22s %7s %7s %7s " % ("level", "status", "frames", "stops", "skip") + " ".join(h.rjust(7) for h in hdr))
    tot = {"spr": 0, "sort": 0, "scans": 0, "minfree": 1 << 30, "drops": 0, "alloc": 0, "vram": 0, "flatmax": 0.0, "rmax": 0, "rwarm": 0}
    done_levels = 0
    for n in range(1, NLEVELS + 1):
        r = results.get(n)
        if not r:
            L.append("%-9s %-22s" % (label(n), "NOT RUN"))
            continue
        pr = r.get("prof", {})
        st = r["status"]
        top = r.get("top")
        if top and r.get("rwarm", 0) > r.get("rmax", 1 << 30) and top["ticks"] <= r["rmax"]:
            r.setdefault("anomalies", []).append("rwarm garbled by the console (%d), taken from the TOP line (%d)" % (r["rwarm"], top["ticks"]))
            r["rwarm"] = top["ticks"]
        if st == "OK":
            done_levels += 1
        if "frames" in r:
            drops = max(r.get("drops", 0), pr.get("drops", 0))
            L.append("%-9s %-22s %7d %7d %7d %7d %7d %7d %7d %7d %7d %7d %7d %7d %7.2f %7d %7d %7d" % (
                r["label"], st[:22], r["frames"], r["stops"], r["skipped"], r["rmax"], r["rmean"], r["rwarm"], r["minfree"],
                drops, r["maxspr"], r["maxsort"], r["maxscans"], max(r["vram"], pr.get("vram", 0)), pr.get("flatmax", 0),
                int(pr.get("flat", 0)), pr.get("allocfail", 0), pr.get("fmax", 0)))
            tot["spr"] = max(tot["spr"], r["maxspr"]); tot["sort"] = max(tot["sort"], r["maxsort"])
            tot["scans"] = max(tot["scans"], r["maxscans"]); tot["minfree"] = min(tot["minfree"], r["minfree"])
            tot["drops"] += drops; tot["alloc"] += pr.get("allocfail", 0); tot["vram"] = max(tot["vram"], r["vram"], pr.get("vram", 0))
            tot["flatmax"] = max(tot["flatmax"], pr.get("flatmax", 0)); tot["rmax"] = max(tot["rmax"], r["rmax"]); tot["rwarm"] = max(tot["rwarm"], r["rwarm"])
        else:
            L.append("%-9s %-22s" % (r["label"], st[:22]))
    L.append("")
    L.append("levels completed: %d of %d" % (done_levels, NLEVELS))
    L.append("")
    L.append("WORST CASES over the sweep")
    L.append("  min free primitive bytes before the flip : %d of %d (3D emitters stop at the PRIM_RESERVE=6144 bytes left)" % (tot["minfree"], LIMITS["prim"]))
    L.append("  dropped 3D quads (sum of per-level max of game/PROF counters): %d" % tot["drops"])
    L.append("  max sprites in use                       : %d of %d" % (tot["spr"], LIMITS["spr"]))
    L.append("  max spritesortcnt (after animatesprites) : %d of %d (MAXSPRITESONSCREEN)" % (tot["sort"], LIMITS["sort"]))
    L.append("  max numscans                             : %d of %d (MAXWALLSB; scansector stops adding at %d)" % (tot["scans"], LIMITS["scans"], LIMITS["scans"] - 2))
    L.append("  numbunches / smostcnt / maskwallcnt      : NOT MEASURED (static in engine.c, and numbunches/maskwallcnt are consumed by drawrooms/drawmasks): needs a 3-line accessor")
    L.append("  peak texture cache use                   : %d%%" % tot["vram"])
    L.append("  worst flat (placeholder) quads per frame : %.2f (PROF 120-frame windows)" % tot["flatmax"])
    L.append("  texture alloc failures                   : %d PROF 'alloc fail' lines (the game only prints the first 6 per class per boot: a lower bound)" % tot["alloc"])
    L.append("  worst displayrooms frame                 : %d ticks (%.2f vsyncs); worst warm frame %d ticks" % (tot["rmax"], tot["rmax"] / 262.0, tot["rwarm"]))
    L.append("")
    tops = sorted([r["top"] | {"label": r["label"]} for r in results.values() if "top" in r], key=lambda t: -t["ticks"])[:10]
    L.append("10 HEAVIEST VIEWS (displayrooms ticks, warm frames; rerun = rebuild with these flags, e.g. the rotate benchmark)")
    for i, t in enumerate(tops):
        r = dict(t)
        L.append("  %2d. %-5s %5d ticks  %s" % (i + 1, t["label"], t["ticks"], warp_args(r)))
    if not tops:
        L.append("  (none)")
    L.append("")
    L.append("ANOMALIES")
    any_a = False
    for n in range(1, NLEVELS + 1):
        r = results.get(n)
        if not r:
            continue
        if r["status"] not in ("OK",):
            any_a = True
            L.append("  %s (level %d): %s" % (r["label"], n, r["status"]))
            c = r.get("crash_at")
            if c:
                if "stop" in c:
                    L.append("      last stop %d sector %d at (%d,%d), heading %d (ang %d); reproduce: %s" % (
                        c["stop"], c["sect"], c["x"], c["y"], c["head"], c["ang"],
                        warp_args({"label": r["label"], "x": c["x"], "y": c["y"], "ang": c["ang"], "sect": c["sect"]})))
                else:
                    L.append("      died during the %s phase before the first stop (no stop recorded)" % c.get("phase"))
                L.append("      whole level: rebuild with -DPS1_TOUR_ONLY=%d" % n)
            if r.get("exception"):
                L.append("      " + r["exception"])
            if r.get("shot"):
                L.append("      screenshot: " + r["shot"])
        for a in r.get("anomalies", []):
            any_a = True
            L.append("  %s: %s" % (r["label"], a))
        if r.get("eol"):
            any_a = True
            L.append("  %s: level-end/restart requested %d time(s) by the player's position (guarded)" % (r["label"], r["eol"]))
        if r.get("healed"):
            L.append("  %s: player health refilled %d time(s) (god mode)" % (r["label"], r["healed"]))
        if r.get("skipped"):
            L.append("  %s: %d of the sampled sectors had no interior point and were skipped" % (r["label"], r["skipped"]))
        if r.get("watchdog"):
            L.append("  %s: %d WATCHDOG samples (no frame for 240+ vsyncs; level loads cause a few)" % (r["label"], r["watchdog"]))
        if r.get("drops") or r.get("prof", {}).get("drops"):
            any_a = True
            L.append("  %s: dropped 3D quads: game counter %d, PROF windows %d" % (r["label"], r.get("drops", 0), r["prof"]["drops"]))
    if len(L) == 0 or L[-1] == "ANOMALIES":
        L.append("  none")
    bad = [n for n, r in sorted(results.items()) if r["status"] not in ("OK",) and r["status"] != "NOT RUN" and "crash_at" in r]
    if bad:
        L.append("")
        L.append("RESUME: the run died in level %d; to restart right after it: python3 tools/tour.py --build-dir %s --first %d (PS1_TOUR_START=%d in a build)" % (
            bad[-1], args.build_dir, bad[-1] + 1, bad[-1] + 1))
    L.append("")
    L.append("RERUN")
    L.append("  BUILD_DIR=%s EXTRA_CFLAGS=\"-DPS1_PROF=1 -DPS1_TOUR=1 -DPS1_NOAUDIO=1\" ./build.sh iso" % args.build_dir)
    L.append("  python3 tools/tour.py --build-dir %s [--first N --last M]" % args.build_dir)
    L.append("  parallel: three runs with --tag a/b/c --first/--last 1-10, 11-20, 21-30 and a separate --shots dir each, then --merge-from shots/tour_?/tour_results.json")
    open(path, "w").write("\n".join(L) + "\n")
    return L


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", default="build-tour")
    ap.add_argument("--first", type=int, default=1, help="first level (1..30)")
    ap.add_argument("--last", type=int, default=NLEVELS, help="last level (1..30)")
    ap.add_argument("--timeout", type=int, default=14400, help="wall-clock limit of one emulator run (s)")
    ap.add_argument("--stall", type=int, default=600, help="kill the run after this many seconds without any emulator output")
    ap.add_argument("--watchdog", type=int, default=150, help="harness watchdog samples (first after 240 vsyncs without a frame, then one per 40)")
    ap.add_argument("--redux")
    ap.add_argument("--no-resume", action="store_true", help="stop at the first crash/hang instead of continuing with the next level")
    ap.add_argument("--merge", action="store_true", help="keep the rows of an earlier tour_results.json for levels not run now")
    ap.add_argument("--shots", default=os.path.join(ROOT, "shots"))
    ap.add_argument("--tag", default="", help="suffix for the emulator work dir/exe copy: lets several sweeps of different level ranges run in parallel (use a different --shots for each)")
    ap.add_argument("--merge-from", nargs="*", default=[], metavar="tour_results.json",
                    help="only merge the result files of parallel sweeps into --shots/tour_report.txt (runs nothing)")
    args = ap.parse_args()
    os.makedirs(args.shots, exist_ok=True)
    resfile = os.path.join(args.shots, "tour_results.json")
    results = {}
    if args.merge_from:
        for f in args.merge_from:
            for k, v in json.load(open(f)).items():
                if int(k) not in results or results[int(k)]["status"] in ("NOT RUN",):
                    results[int(k)] = v
        json.dump(results, open(resfile, "w"), indent=1)
        print("\n".join(write_report(args, results, os.path.join(args.shots, "tour_report.txt"))))
        return
    if args.merge and os.path.exists(resfile):
        results = {int(k): v for k, v in json.load(open(resfile)).items()}
    logpath = os.path.join(args.shots, "tour_log.txt")
    first = args.first
    t0 = time.time()
    with open(logpath, "a" if args.merge else "w") as logf:
        while first <= args.last:
            logf.write("=== run levels %d-%d ===\n" % (first, args.last))
            nxt, stop = run_once(args, first, args.last, results, logf, None)
            json.dump(results, open(resfile, "w"), indent=1)
            write_report(args, results, os.path.join(args.shots, "tour_report.txt"))
            if stop or nxt <= first:
                if nxt <= first:
                    print("[tour] no progress, giving up")
                break
            first = nxt
    lines = write_report(args, results, os.path.join(args.shots, "tour_report.txt"))
    print("\n".join(lines))
    print("[tour] %d s; report: %s; full log: %s" % (time.time() - t0, os.path.join(args.shots, "tour_report.txt"), logpath))


if __name__ == "__main__":
    main()
