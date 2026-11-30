#!/usr/bin/env python3
"""Overlayed lateness histograms (log y-axis) from results/*.csv."""
import sys, numpy as np, matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

d = sys.argv[1] if len(sys.argv) > 1 else "results"
runs = [("other_unloaded", "SCHED_OTHER, unloaded"), ("other_loaded", "SCHED_OTHER, loaded"),
        ("fifo_unloaded", "SCHED_FIFO 80, unloaded"), ("fifo_loaded", "SCHED_FIFO 80, loaded")]
data = {k: np.loadtxt(f"{d}/{k}.csv", delimiter=",", skiprows=1, usecols=1) / 1e3 for k, _ in runs}
hi = max(v.max() for v in data.values())
bins = np.linspace(0, hi * 1.02, 200)
fig, ax = plt.subplots(figsize=(10, 6))
for (k, label), c in zip(runs, ["#e69f00", "#d55e00", "#56b4e9", "#0072b2"]):
    v = data[k]
    ax.hist(np.clip(v, 0, None), bins=bins, histtype="step", lw=1.6, color=c,
            label=f"{label} (p99.9={np.percentile(v,99.9):.0f}, max={v.max():.0f} µs)")
ax.set_yscale("log"); ax.set_xlabel("wakeup lateness (µs)"); ax.set_ylabel("cycles (log)")
ax.set_title("clock_nanosleep wakeup lateness, 10 ms period"); ax.legend(); ax.grid(alpha=.3, which="both")
fig.tight_layout(); fig.savefig(f"{d}/histogram.png", dpi=150)
