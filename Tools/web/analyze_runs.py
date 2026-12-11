#!/usr/bin/env python3
"""A/B verdict tool: parse MKW run logs into speed profiles.

Usage: python analyze_runs.py log1.log [log2.log ...]
For each: per-30s-emulated-bucket median speed, overall stats, exits breakdown
(if present), compile curve. Prints a comparison table.
"""
import re, sys, statistics

status_re = re.compile(r"\[status\].*speed (\d+)%\s+emulated ([\d.]+)s")
jit_re = re.compile(r"\[jit\] compiled (\d+)")
exits_re = re.compile(r"\[exits\] linked ([\d.]+)M\s+map ([\d.]+)M\s+cached ([\d.]+)M\s+"
                      r"returned ([\d.]+)M \(downcount ([\d.]+)M\)\s+exceptions ([\d.]+)M\s+"
                      r"dispatcher entries ([\d.]+)M")

def parse(path):
    samples, compiles, last_exits = [], [], None
    for line in open(path, encoding="utf-8", errors="replace"):
        m = status_re.search(line)
        if m:
            samples.append((float(m.group(2)), int(m.group(1))))
            continue
        m = jit_re.search(line)
        if m:
            compiles.append((samples[-1][0] if samples else 0.0, int(m.group(1))))
            continue
        m = exits_re.search(line)
        if m:
            last_exits = [float(x) for x in m.groups()]
    return samples, compiles, last_exits

def report(path, samples, compiles, exits):
    print(f"\n=== {path} ===")
    if not samples:
        print("  no [status] samples (crash before first status?)")
        return
    end_em, end_sp = samples[-1]
    speeds = [s for _, s in samples]
    # skip first 10s emulated (boot/menu spike)
    core = [s for e, s in samples if e >= 10] or speeds
    print(f"  samples {len(samples)}  emulated at end {end_em:.1f}s  compiled {compiles[-1][1] if compiles else 0}")
    print(f"  speed: median {statistics.median(core):.0f}%  mean {statistics.mean(core):.0f}%  "
          f"p10 {sorted(core)[len(core)//10]:.0f}%  p90 {sorted(core)[len(core)*9//10]:.0f}%")
    # per-bucket medians
    buckets = {}
    for e, s in samples:
        buckets.setdefault(int(e // 30) * 30, []).append(s)
    prof = "  ".join(f"{b}s:{int(statistics.median(v))}%" for b, v in sorted(buckets.items()))
    print(f"  30s buckets: {prof}")
    if exits:
        tot = sum(exits[:6]) or 1
        names = ["linked", "map", "cached(exit-ic)", "returned", "downcount", "exceptions"]
        print("  exits: " + "  ".join(f"{n} {v/tot*100:.1f}%" for n, v in zip(names, exits[:6])))
        print(f"         dispatcher entries {exits[6]/1e6:.1f}M")

for path in sys.argv[1:]:
    report(path, *parse(path))
