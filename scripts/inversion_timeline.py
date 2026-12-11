#!/usr/bin/env python3
"""Print a compact timeline of the FIRST round of an inversion trace.

Input: `trace-cmd report` text from run_inversion.sh. Keeps only events about
the inv-L / inv-M / inv-H threads and the program's trace_marker lines, from
the "L locked round=0" marker until the "H got lock round=0" marker plus the
following M/L events of that round, with times relative to the start.
"""
import re, sys

ev = re.compile(r"^\s*(\S+)-(\d+)\s+\[(\d+)\]\s+[\w.]*\s*([\d.]+):\s+(\S+?):\s*(.*)$")
rows = []
for line in open(sys.argv[1], errors="replace"):
    m = ev.match(line)
    if not m:
        continue
    comm, pid, cpu, ts, name, rest = m.groups()
    if "inv-" not in comm and "inv-" not in rest and "inv:" not in rest:
        continue
    rows.append((float(ts), comm, name, rest.strip()))

start = next((i for i, r in enumerate(rows) if "L locked round=0" in r[3]), None)
if start is None:
    sys.exit("no 'L locked round=0' marker found (was --trace-marker used?)")
end = next((i for i, r in enumerate(rows) if "round=1" in r[3] and "inv:" in r[3]), len(rows))
t0 = rows[start][0]
print(f"{'t (ms)':>9}  {'thread':<8} {'event':<18} detail")
for ts, comm, name, rest in rows[start:end]:
    if name == "sys_enter_futex" or name == "sys_exit_futex":
        short = rest[:60]
    elif name == "sched_switch":
        short = rest.replace(" ==> ", "  ->  ")[:90]
    elif name == "print" or name == "bprint":
        short = rest.replace("inv: ", "")
    else:
        short = rest[:90]
    print(f"{(ts - t0) * 1000:9.3f}  {comm:<8} {name:<18} {short}")
