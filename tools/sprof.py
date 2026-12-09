#!/usr/bin/env python3
"""Report for the statistical PC profiler (PS1_PROF builds, src/ps1/sprof.c).

Usage: sprof.py FILE.sprof --elf build-x/duke3d.elf [--top 40] [--func NAME] [--buckets 12] [--sum REGEX]
FILE.sprof is written by tools/emu.py `profdump NAME` (header: u32 magic, text_base, total, other, nbuckets,
shift, period, clk; then u16 hist[nbuckets], one count per 2**shift bytes of text).

Default: flat profile by function.  Function boundaries come from `mipsel-none-elf-nm -n` (text symbols; a symbol
runs to the next one); a bucket that straddles two functions is split in proportion to the bytes in each.
  samples   count; "%all" = share of every sample (including `other`: BIOS/kernel and anything outside the
            executable's text); "%busy" = share of the non-idle samples; "cum" = cumulative %busy.
  idle      = the vblank wait (VSync, _default_vsync_halt) and `other` (BIOS).  The CPU is waiting for the next
            frame there, so %busy is the share of the work the game actually does.
--func NAME: the hottest buckets of that function (default 12; --buckets N; a bucket is 2**shift bytes of text, 32
in current builds) with the disassembly and
source lines (addr2line -i; needs a -g build: EXTRA_CFLAGS="-DPS1_PROF=1 -g"; -g does not change the code
generated), followed by the hottest source lines (a bucket's samples are spread evenly over its instructions: the
sampler only knows the bucket, so a line is accurate to one bucket, ~8 instructions).
--sum REGEX: adds the total of all functions whose name matches REGEX (e.g. a call tree's members).
Needs mipsel-none-elf-nm/objdump/addr2line (tools/gcc/bin, tools/sdk/.../bin or PATH).
"""
import argparse
import glob
import os
import re
import shutil
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IDLE_FUNCS = {"VSync", "_default_vsync_halt"}


def tool(name):
    exe = "mipsel-none-elf-" + name + (".exe" if os.name == "nt" else "")
    dirs = [os.path.join(ROOT, "tools", "gcc", "bin")]
    dirs += sorted(glob.glob(os.path.join(ROOT, "tools", "sdk", "PSn00bSDK-0.24-*", "bin")))
    for d in dirs:
        p = os.path.join(d, exe)
        if os.path.isfile(p):
            return p
    return shutil.which(exe) or exe


def load(path):
    b = open(path, "rb").read()
    magic, base, total, other, nb, shift, period, clk = struct.unpack_from("<8I", b, 0)
    if magic != 0x46525053:
        sys.exit("%s: not a .sprof file" % path)
    hist = struct.unpack_from("<%dH" % nb, b, 32)
    return dict(base=base, total=total, other=other, shift=shift, period=period, clk=clk, hist=hist)


def symbols(elf):
    """Sorted [(addr, name)] of the text symbols."""
    out = subprocess.run([tool("nm"), "-n", "--defined-only", elf], capture_output=True, text=True).stdout
    syms = []
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3 and p[1] in "tTwW":
            syms.append((int(p[0], 16) & 0xffffffff, p[2]))
    return syms


def func_table(prof, syms):
    """name -> [samples, start, end]; samples are split by overlap when a bucket straddles symbols."""
    bsz = 1 << prof["shift"]
    base = prof["base"]
    addrs = [a for a, _ in syms]
    import bisect
    funcs = {}
    order = []
    last_end = base + len(prof["hist"]) * bsz
    for i, (a, n) in enumerate(syms):
        e = syms[i + 1][0] if i + 1 < len(syms) else last_end
        # a name can occur twice (static functions): keep them apart by address
        key = n if n not in funcs else "%s@%08x" % (n, a)
        funcs[key] = [0.0, a, e]
        order.append(key)
    for bi, c in enumerate(prof["hist"]):
        if not c:
            continue
        lo = base + bi * bsz
        hi = lo + bsz
        j = max(0, bisect.bisect_right(addrs, lo) - 1)
        while j < len(syms) and syms[j][0] < hi:
            f = funcs[order[j]]
            ov = min(hi, f[2]) - max(lo, f[1])
            if ov > 0:
                f[0] += c * ov / bsz
            j += 1
    return funcs


def flat(prof, funcs, top, sumre):
    in_text = sum(prof["hist"])
    total = in_text + prof["other"]  # `total` counts the same samples (up to a race at profreset/profdump)
    idle = prof["other"] + sum(funcs[k][0] for k in funcs if k.split("@")[0] in IDLE_FUNCS)
    busy = total - idle
    hz = {1: 5369318.0}.get(prof["clk"], 33868800.0) / prof["period"]
    print("%d samples (%d in the executable, %d other = BIOS/kernel), ~%.0f Hz sampling, sampler total counter %d"
          % (total, in_text, prof["other"], hz, prof["total"]))
    print("idle %d (%.1f%%: vblank wait %d + BIOS/other %d), busy %d (%.1f%%)"
          % (idle, 100.0 * idle / total, idle - prof["other"], prof["other"], busy, 100.0 * busy / total))
    sat = sum(1 for c in prof["hist"] if c == 0xffff)
    if sat:
        print("WARNING: %d saturated bucket(s) (65535): the profile is truncated, profile a shorter window" % sat)
    print("%8s %6s %6s %6s  %s" % ("samples", "%all", "%busy", "cum", "function"))
    cum = 0.0
    shown = 0
    rows = sorted(funcs.items(), key=lambda kv: -kv[1][0])
    for k, (c, a, e) in rows:
        if shown >= top or c < 0.5:
            break
        nm = k.split("@")[0]
        if nm in IDLE_FUNCS:
            print("%8.0f %6.2f %6s %6s  %s   [idle]" % (c, 100.0 * c / total, "-", "-", k))
        else:
            cum += c
            print("%8.0f %6.2f %6.2f %6.2f  %s" % (c, 100.0 * c / total, 100.0 * c / busy, 100.0 * cum / busy, k))
        shown += 1
    if sumre:
        rx = re.compile(sumre)
        s = sum(c for k, (c, a, e) in funcs.items() if rx.search(k))
        print("sum of functions matching /%s/: %.0f samples = %.2f%% of all, %.2f%% of busy" %
              (sumre, s, 100.0 * s / total, 100.0 * s / busy))


def func_detail(prof, funcs, elf, name, nbuckets):
    cand = [k for k in funcs if k == name or k.split("@")[0] == name]
    if not cand:
        sys.exit("no function %r in %s" % (name, elf))
    for key in cand:
        c, start, end = funcs[key]
        bsz = 1 << prof["shift"]
        base = prof["base"]
        print("== %s  0x%08x-0x%08x (%d bytes), %.0f samples" % (key, start, end, end - start, c))
        bl = []
        for a in range(start & ~(bsz - 1), end, bsz):
            cnt = prof["hist"][(a - base) // bsz]
            if cnt:
                # share of the bucket that lies in this function
                ov = min(a + bsz, end) - max(a, start)
                bl.append((cnt * ov / bsz, a, cnt))
        bl.sort(reverse=True)
        # source lines for every instruction of the function in one call
        addrs = list(range(start, end, 4))
        src = {}
        if addrs:
            r = subprocess.run([tool("addr2line"), "-e", elf, "-f", "-i", "-a"] + ["0x%x" % a for a in addrs],
                               capture_output=True, text=True).stdout.splitlines()
            cur = None
            for l in r:
                if l.startswith("0x") and re.fullmatch(r"0x[0-9a-f]+", l):
                    cur = int(l, 16) & 0xffffffff
                    src[cur] = []
                elif cur is not None:
                    src[cur].append(l)
        def srcname(a):
            ls = src.get(a, [])
            # entries are (function, file:line) pairs, innermost first
            if len(ls) >= 2:
                loc = re.sub(r"^.*/(src|tools|upstream)/", r"\1/", ls[1].split(" (discriminator")[0])
                if loc.startswith("??"):
                    return ""
                inl = ls[0] if len(ls) > 2 else ""
                return loc + ((" (inlined %s)" % inl) if inl else "")
            return ""
        print("hottest %d of %d buckets (%d-byte buckets, %% = of this function):" % (min(nbuckets, len(bl)), len(bl), bsz))
        for cnt, a, raw in bl[:nbuckets]:
            lo, hi = max(a, start), min(a + bsz, end)
            print("--- 0x%08x  %.0f samples  %.1f%%" % (a, cnt, 100.0 * cnt / c if c else 0))
            d = subprocess.run([tool("objdump"), "-d", "--no-show-raw-insn", "--start-address=0x%x" % lo,
                                "--stop-address=0x%x" % hi, elf], capture_output=True, text=True).stdout
            last = None
            for l in d.splitlines():
                m = re.match(r"\s*([0-9a-f]+):\s+(.*)", l)
                if not m:
                    continue
                a2 = int(m.group(1), 16)
                s = srcname(a2)
                note = ("   ; " + s) if s and s != last else ""
                if s:
                    last = s
                print("  %08x  %-34s%s" % (a2, m.group(2).strip(), note))
        # spread each bucket evenly over its instructions, then sum per source line
        lines = {}
        for a in range(start & ~(bsz - 1), end, bsz):
            cnt = prof["hist"][(a - base) // bsz]
            if not cnt:
                continue
            ins = [x for x in range(a, a + bsz, 4) if start <= x < end]
            if not ins:
                continue
            for x in ins:
                lines[srcname(x) or "?"] = lines.get(srcname(x) or "?", 0.0) + cnt / len(ins)
        print("hottest source lines (samples spread evenly over each bucket's instructions):")
        for s, v in sorted(lines.items(), key=lambda kv: -kv[1])[:12]:
            print("  %6.1f  %5.1f%%  %s" % (v, 100.0 * v / c if c else 0, s))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sprof")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--func")
    ap.add_argument("--buckets", type=int, default=12)
    ap.add_argument("--sum")
    a = ap.parse_args()
    prof = load(a.sprof)
    funcs = func_table(prof, symbols(a.elf))
    if a.func:
        func_detail(prof, funcs, a.elf, a.func, a.buckets)
    else:
        flat(prof, funcs, a.top, a.sum)


if __name__ == "__main__":
    main()
