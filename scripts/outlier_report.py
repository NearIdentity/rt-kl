#!/usr/bin/env python3
"""Attribute scan-cycle wakeup outliers to their cause.

Usage: outlier_report.py SCAN_LOG.csv TRACE.txt [--threshold-us N] [--top N]
                         [--scan-comm scan] [--margin-us N]

SCAN_LOG.csv  from `scan --log` (columns cycle,t_ns,lateness_ns,exec_ns,sine,flags);
              t_ns is the CLOCK_MONOTONIC time the scan thread actually woke.
TRACE.txt     ftrace text recorded with trace_clock=mono, limited to the scan CPU,
              with sched_switch, irq/softirq/irq_vectors, hrtimer, page-fault events.

For every cycle whose lateness >= threshold, the window [intended wake, actual
wake] is searched for events on that CPU. The scan thread's OWN wake chain
(the hrtimer that wakes it, and the switch from idle to scan) is removed; what
is left explains the delay:

  task:<comm>        another task ran on the CPU (preemption)
  page fault         a page fault
  softirq:<name>     softirq work
  irq:<name>         a device interrupt handler
  ipi:<vector>       reschedule / function-call / other vector interrupts
  tick               the scheduler tick or another hrtimer callback
  timer delivery     NOTHING happened in the window and the wake-up timer fired
                     late: the CPU or hypervisor delayed the interrupt (deep C-state
                     exit, SMI, firmware, VM steal, interrupts disabled in the kernel)
  wake path          timer fired on time but waking/scheduling the thread was slow
  unexplained        no wake chain found in the trace (events lost or not traced)

Each outlier's delay is split into "delivery" (intended wake -> hrtimer_wakeup
callback) and "wake path" (callback -> scan running).
"""
import argparse, csv, re, statistics, sys
from collections import Counter, defaultdict

ap = argparse.ArgumentParser()
ap.add_argument("log"); ap.add_argument("trace")
ap.add_argument("--threshold-us", type=float, default=200.0)
ap.add_argument("--top", type=int, default=10)
ap.add_argument("--scan-comm", default="scan")
ap.add_argument("--margin-us", type=float, default=3.0)
a = ap.parse_args()

LINE = re.compile(r"^\s*(.*)-(\d+)\s+\[(\d+)\]\s+\S+\s+([\d.]+):\s+(\w+):\s*(.*)$")
events = []   # (ts_ns, comm, event, detail)
for ln in open(a.trace, errors="replace"):
    m = LINE.match(ln)
    if m:
        comm, pid, cpu, ts, ev, det = m.groups()
        events.append((int(round(float(ts) * 1e9)), comm, ev, det.strip()))
events.sort(key=lambda e: e[0])
if not events:
    sys.exit("no trace events parsed from " + a.trace)
ts_list = [e[0] for e in events]

import bisect
def window(t0, t1):
    return events[bisect.bisect_left(ts_list, t0):bisect.bisect_right(ts_list, t1)]

rows = []
with open(a.log) as f:
    for r in csv.DictReader(f):
        rows.append((int(r["cycle"]), int(r["t_ns"]), int(r["lateness_ns"])))
thr = int(a.threshold_us * 1000)
margin = int(a.margin_us * 1000)
diffs = sorted(rows[i + 1][1] - rows[i][1] for i in range(min(len(rows) - 1, 5000)))
period = diffs[len(diffs) // 2] if diffs else 1_000_000   # median spacing = the period

# A stall longer than one period is followed by catch-up cycles: their deadlines
# are already past, so each wakes immediately and is late by (previous lateness
# - one period). They are one episode, not many. Fold them into the first cycle.
out, catchup = [], 0
prev = None
for r in rows:
    if r[2] < thr:
        continue
    if prev and r[0] == prev[0] + 1 and prev[2] >= period and abs(r[2] - (prev[2] - period)) < period // 2:
        catchup += 1
    else:
        out.append(r)
    prev = r

def classify(cycle, t_wake, late):
    t0, t1 = t_wake - late - margin, t_wake + margin
    w = window(t0, t1)
    t_exp = None
    for ts, comm, ev, det in w:
        if ev == "hrtimer_expire_entry" and "hrtimer_wakeup" in det:
            t_exp = ts                                # last one wins: the scan thread's timer
    causes, detail = [], []
    for ts, comm, ev, det in w:
        rel = (ts - t0) / 1e3
        if ev == "sched_switch":
            p = re.search(r"prev_comm=(\S+)", det); n = re.search(r"next_comm=(\S+)", det)
            for c in (p.group(1) if p else "", n.group(1) if n else ""):
                if c and not c.startswith("swapper") and not c.startswith(a.scan_comm) and c != a.scan_comm:
                    causes.append(("task:" + c, 0)); detail.append(f"+{rel:.0f}us switch {c}")
        elif ev.startswith("page_fault"):
            causes.append(("page fault", 1)); detail.append(f"+{rel:.0f}us {ev}")
        elif ev == "softirq_entry":
            m = re.search(r"action=(\w+)", det)
            causes.append(("softirq:" + (m.group(1) if m else "?"), 2)); detail.append(f"+{rel:.0f}us softirq {m.group(1) if m else ''}")
        elif ev == "irq_handler_entry":
            m = re.search(r"name=(\S+)", det)
            causes.append(("irq:" + (m.group(1) if m else "?"), 3)); detail.append(f"+{rel:.0f}us irq {m.group(1) if m else ''}")
        elif ev.endswith("_entry") and ev not in ("hrtimer_expire_entry", "softirq_entry", "irq_handler_entry", "local_timer_entry"):
            causes.append(("ipi:" + ev[:-6], 4)); detail.append(f"+{rel:.0f}us {ev}")
        elif ev == "hrtimer_expire_entry" and "hrtimer_wakeup" not in det:
            fn = re.search(r"function=(\S+)", det)
            causes.append(("tick", 5)); detail.append(f"+{rel:.0f}us hrtimer {fn.group(1) if fn else ''}")
        elif ev == "tick_stop":
            detail.append(f"+{rel:.0f}us tick_stop")
    delivery = wakepath = None
    if t_exp is not None:
        delivery = t_exp - (t_wake - late)
        wakepath = t_wake - t_exp
    if causes:
        causes.sort(key=lambda c: c[1])
        primary = causes[0][0]
    elif t_exp is None:
        primary = "unexplained"
    elif delivery >= wakepath:
        primary = "timer delivery"
    else:
        primary = "wake path"
    return primary, delivery, wakepath, detail

res = [(c, t, l) + classify(c, t, l) for c, t, l in out]
by = defaultdict(list)
for c, t, l, prim, dl, wp, det in res:
    by[prim.split(":")[0] if prim.startswith(("task:", "softirq:", "irq:", "ipi:")) else prim].append(l)

total = len(rows)
print(f"# Outlier attribution\n")
print(f"{total} cycles; {len(out)} outlier episodes at or above {a.threshold_us:.0f} us "
      f"({100.0 * len(out) / max(total, 1):.3f}% of cycles); {catchup} further cycles were catch-up "
      f"after a stall longer than one period and are folded into their episode. "
      f"{len(events)} trace events parsed.\n")
if not out:
    print("No outliers at this threshold."); sys.exit(0)
print("| Cause | Count | Share | Median late (us) | Max late (us) |")
print("|---|---:|---:|---:|---:|")
for k, v in sorted(by.items(), key=lambda kv: -len(kv[1])):
    print(f"| {k} | {len(v)} | {100.0 * len(v) / len(out):.1f}% | {statistics.median(v) / 1e3:.0f} | {max(v) / 1e3:.0f} |")
detail_cnt = Counter(p for _, _, _, p, *_ in res)
print("\nBreakdown of the specific sources:\n")
for k, v in detail_cnt.most_common():
    print(f"- `{k}`: {v}")
dl = [r[4] for r in res if r[4] is not None]; wp = [r[5] for r in res if r[5] is not None]
if dl:
    print(f"\nMedian split of an outlier's delay: timer delivery {statistics.median(dl) / 1e3:.0f} us, "
          f"wake path {statistics.median(wp) / 1e3:.0f} us (over {len(dl)} outliers with a traced wake timer).")
print(f"\n## Worst {a.top}\n")
print("| cycle | late (us) | delivery (us) | wake path (us) | cause | events in window |")
print("|---:|---:|---:|---:|---|---|")
for c, t, l, prim, dly, wpath, det in sorted(res, key=lambda r: -r[2])[:a.top]:
    f = lambda x: "-" if x is None else f"{x / 1e3:.0f}"
    print(f"| {c} | {l / 1e3:.0f} | {f(dly)} | {f(wpath)} | {prim} | {'; '.join(det[:6]) or '-'} |")
