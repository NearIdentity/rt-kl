#!/usr/bin/env python3
"""Build the tuning-ladder table (step vs max and p99.9 latency) from
results/ablation/step*.csv. Usage: ablation_table.py [dir] [out.md]"""
import sys, glob, os, re
import numpy as np

STEPS = {
    0: "Baseline: FIFO 80, not pinned",
    1: "+ pin to the test core (sched_setaffinity)",
    2: "+ steer IRQs off the test core",
    3: "+ governor / EPP = performance",
    4: "+ deep C-states held off",
    5: "+ isolcpus on the boot command line",
    6: "+ nohz_full + rcu_nocbs",
    7: "+ SMT sibling also isolated",
}

d = sys.argv[1] if len(sys.argv) > 1 else "results/ablation"
out = sys.argv[2] if len(sys.argv) > 2 else "docs/ablation.md"

def meta(step):
    p = f"{d}/step{step}.meta"
    m = {}
    if os.path.exists(p):
        for line in open(p):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                m[k] = v
    return m

rows = []
for f in sorted(glob.glob(f"{d}/step*.csv")):
    s = int(re.search(r"step(\d+)\.csv", f).group(1))
    v = np.loadtxt(f, delimiter=",", skiprows=1, usecols=1) / 1e3   # us
    period_us = float(re.search(r"period_us=(\d+)", meta(s).get("step", "")).group(1)) if "period_us" in meta(s).get("step", "") else 1000.0
    rows.append((s, len(v), np.percentile(v, 50), np.percentile(v, 99), np.percentile(v, 99.9),
                 v.max(), int((v >= period_us).sum())))
rows.sort()
if not rows:
    sys.exit(f"no step*.csv in {d}")

lines = ["# Tuning ladder: wakeup lateness at 1 ms, loaded", "",
         "SCHED_FIFO 80, `stress-ng` load on all CPUs, 10 min per row unless noted. "
         "Each row adds one tuning step to the row above. Lateness in microseconds.", "",
         "| Step | Change | Samples | p50 | p99 | p99.9 | max | max vs prev | p99.9 vs prev | cycles ≥ 1 period | Warnings |",
         "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|"]
prev = None
for s, n, p50, p99, p999, mx, over in rows:
    dm = f"{mx - prev[5]:+.0f}" if prev else "-"
    dp = f"{p999 - prev[4]:+.0f}" if prev else "-"
    m = meta(s)
    warn = []
    if m.get("ac_online") == "0": warn.append("battery")
    tc = [l for l in open(f"{d}/step{s}.meta") if "WARNING" in l] if os.path.exists(f"{d}/step{s}.meta") else []
    if any("throttle" in l for l in tc): warn.append("thermal throttle")
    lines.append(f"| {s} | {STEPS.get(s, '?')} | {n} | {p50:.0f} | {p99:.0f} | {p999:.0f} | {mx:.0f} | {dm} | {dp} | {over} | {', '.join(warn) or '-'} |")
    prev = (s, n, p50, p99, p999, mx, over)
lines += ["", "Reading the table: a step is only worth keeping if it lowers p99.9 or max by more than the "
          "run-to-run noise. Repeat any pair of rows within about 20% of each other before drawing a conclusion. "
          "Max is a single sample; p99.9 is the more stable tail measure at 600k samples."]
os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
open(out, "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
