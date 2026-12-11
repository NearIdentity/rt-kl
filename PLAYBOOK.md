# Testing playbook: periodic wakeup latency without PREEMPT_RT

Goal: measure `clock_nanosleep(TIMER_ABSTIME)` wakeup lateness at a 10 ms period
(the default; `periodic --period-us` changes it, e.g. 1000 for the 1 ms tests in section 9)
for `SCHED_OTHER` vs `SCHED_FIFO` (prio 80), unloaded vs loaded, on a stock
(non-PREEMPT_RT) Linux kernel, and judge whether that is good enough for the
planned OPC UA work.

Expectation: without PREEMPT_RT, typical lateness is tens of µs, but the tail
(p99.9 / max) can reach hundreds of µs to several ms under load, because parts
of the kernel (long non-preemptible sections, IRQ/softirq work, locks) can
delay a high-priority task. The playbook exists to quantify that tail, not to
promise hard real-time.

## 0. Prerequisites
- Linux, gcc, make, python3 with matplotlib and numpy, `stress-ng`.
- Root, or `CAP_SYS_NICE` + `CAP_IPC_LOCK` (or `RLIMIT_RTPRIO`/`RLIMIT_MEMLOCK` raised).
- At least 2 cores (the RT thread is pinned to cpu 1; load runs everywhere).
- Build: `make`

## 1. Record the platform (do this every session)
```bash
uname -a
grep -m1 'model name' /proc/cpuinfo; nproc
# /boot/config-* is plain text (not gzipped); /proc/config.gz is gzipped.
grep -E 'CONFIG_PREEMPT|CONFIG_HZ=|NO_HZ' /boot/config-$(uname -r) \
  || zcat /proc/config.gz | grep -E 'CONFIG_PREEMPT|CONFIG_HZ=|NO_HZ'
cat /sys/kernel/realtime 2>/dev/null || echo "no PREEMPT_RT"
sudo cat /sys/kernel/debug/sched/preempt 2>/dev/null   # PREEMPT_DYNAMIC: active mode in ( )
```
`scripts/run_matrix.sh` saves `uname`, CPU and core count to `results/env.txt`.

**Preemption model matters most.** Without PREEMPT_RT the options are
`PREEMPT_NONE` < `PREEMPT_VOLUNTARY` < `PREEMPT` (full). If the kernel is
`PREEMPT_DYNAMIC`, switch to full preemption for the best non-RT result:
- boot parameter `preempt=full`, or
- at runtime: `echo full > /sys/kernel/debug/sched/preempt` (needs debugfs).

Run the matrix once per preemption model you can reach and keep the results in
separate directories (e.g. `results-none/`, `results-full/`). This is the main
lever available without PREEMPT_RT.

## 2. System preparation and takedown
Two scripts automate this section. Use them around every measurement session:
```bash
sudo scripts/rt_prepare.sh --cpu 1 --dry-run   # preview, changes nothing
sudo scripts/rt_prepare.sh --cpu 1             # --cpu = the core the test thread is pinned to
# ... run the matrix (sections 3-4) ...
sudo scripts/rt_restore.sh                     # undo everything
```
`rt_prepare.sh` records every change in `/run/rt-kl-prepare.state`; `rt_restore.sh` replays it
backwards and deletes it. Running prepare twice is refused, and restore with nothing prepared
is a no-op. Each step is skipped with a note if the machine doesn't support it (VMs often have
no cpufreq or C-state control). Reboot also undoes everything, since `/run` and all settings are
volatile.

What `rt_prepare.sh` does:
- CPU governor -> `performance` (avoids frequency-ramp latency).
- Deep C-states off, by holding `/dev/cpu_dma_latency` at 0 in a background process.
- `irqbalance` stopped.
- Swap off (`swapoff -a`); restore re-enables the same devices.
- Every IRQ whose affinity can be changed is moved off the test core. Some (timers, per-CPU
  IRQs) refuse; that is normal.

What it only checks and reports, never changes:
- RT throttling: `sched_rt_runtime_us` (default 950000 = RT tasks limited to 95% CPU). Leave it
  at default for the main runs; it protects the box if the thread spins. Only set `-1` for a
  deliberate experiment, by hand.
- `isolcpus`: needs a boot parameter (`isolcpus=1 nohz_full=1 rcu_nocbs=1`) and run with
  `--cpu 1`. Record it as a separate configuration.

Also do by hand: close browsers and IDEs. Skip the whole section on VMs and CI; it will do little.

## 3. Smoke test (about 1 minute)
```bash
make
./periodic --policy fifo  --duration 5 --cpu 1     # must NOT print a sched_setscheduler error
./periodic --policy other --duration 5 --cpu 1
scripts/run_matrix.sh 10 && python3 scripts/plot_hist.py
```
Checks:
- `mlock=yes` in the output. If `no`, raise `ulimit -l` or run as root.
- FIFO run does not fail with `EPERM`. If it does, use root, `setcap cap_sys_nice+ep`,
  or raise `ulimit -r`.
- `samples` equals duration / period (60,000 for 600 s at the default 10 ms).
- `results/histogram.png` is produced.

## 4. Full run (about 40 minutes)
```bash
scripts/run_matrix.sh 600 2>&1 | tee results/matrix.log
python3 scripts/plot_hist.py
```
Order: other/unloaded, fifo/unloaded, other/loaded, fifo/loaded, 10 minutes
each (60,000 cycles). Do not use the machine while it runs. Run it at least twice,
on different days or after a reboot, to see run-to-run variation.

## 5. Reading the results
Per-run summary is in `results/<name>.txt`: min, mean, p50, p99, p99.9, max and
`missed` (cycles late by at least one full period).

| Question | Look at |
|---|---|
| Does FIFO help? | fifo vs other at the same load: p99 and max |
| How bad is load? | loaded vs unloaded within one policy |
| Is the tail acceptable? | p99.9 and max vs your budget (see below) |
| Any lost cycles? | `missed` must be 0 for FIFO |

Suggested acceptance budget for the OPC UA work (adjust to the real requirement):
- FIFO unloaded: max < 500 µs, missed = 0.
- FIFO loaded: p99.9 < 1 ms, max < 5 ms, missed = 0.
- If max exceeds ~10 ms in a few runs, the platform cannot be treated as real-time
  for a 10 ms cycle; document it and treat the OPC UA publisher as soft real-time.

Caveats:
- One outlier in 60,000 samples is the max. Compare p99.9 across repeats and
  look at the histogram's tail shape, not a single max.
- On a VM, hypervisor steal time shows up as latency. Do not attribute it to the kernel.
- Lateness includes the timer interrupt, wake path and `clock_gettime` itself
  (small, about 100 ns).

## 6. Diagnosing outliers
1. Cross-check with `cyclictest -m -S -p80 -i10000 -D 10m` (rt-tests package). If it
   shows the same maximum, the problem is the platform and not `periodic.c`.
2. Find the cause with ftrace: `trace-cmd record -e sched -e irq -p function_graph`
   (or `latency-tsc`/`wakeup_rt` tracer) and look at what ran on cpu 1 just before the
   late wakeup.
3. Common causes without PREEMPT_RT: long IRQ or softirq handlers, driver code with
   preemption disabled, SMIs / firmware, frequency or C-state transitions, page
   faults (check `/proc/<pid>/status` VmLck and `minflt` stays flat during the run),
   and other RT tasks or kernel threads on the same core.
4. Re-run with `--cpu` on a different core, and with isolation (section 2), to separate
   scheduler contention from interrupt and hardware effects.

## 7. Recording results
Commit `results/histogram.png`, `results/*.txt` and `results/env.txt`. Raw CSVs are
git-ignored; archive them out of band. Note in the README: kernel version, preemption
model, isolation settings, load definition (`scripts/load.sh`), and the date.

## 8. Known limits of this setup
- Without PREEMPT_RT there is no bounded worst case. The numbers describe observed
  behaviour for that workload and time window only.
- `stress-ng` load is a proxy; the production load (network I/O, the OPC UA stack
  itself) should be added to the loaded configuration once it exists.
- A longer soak (hours) is the only way to find rare multi-ms events.

## 9. Isolated-core campaign (hybrid i7-12650H, 4+ cores)
Order of work. All scripts need root. Use AC power. Details of each tool are in the script headers.

1. **Topology.** `lscpu -e` and `cat /sys/devices/system/cpu/cpu3/topology/thread_siblings_list`.
   On a Hyper-Threaded P-core CPU 3 shares a physical core with a sibling (probably CPU 2); a busy sibling
   is a major jitter source. `rt_isolate_install.sh` warns about it and offers `--also-sibling`.
2. **Install the persistent config** (boot parameters + boot-time governor/IRQ service), then reboot:
   ```bash
   sudo scripts/rt_isolate_install.sh --cpu 3 --dry-run
   sudo scripts/rt_isolate_install.sh --cpu 3
   sudo reboot
   cat /proc/cmdline; sudo rt-kl-apply --dry-run     # verify
   ```
   Undo with `--uninstall`.
3. **Functional check of the runtime:** `make && scripts/test_scan.sh 3`.
4. **Tuning ladder** (docs/ablation.md is generated from it). Steps 0-4 need no reboot, steps 5-7 need the
   matching boot parameters (the script refuses to run a mislabelled row):
   ```bash
   for s in 0 1 2 3 4; do sudo scripts/run_ablation.sh --step $s --duration 600; done
   # reinstall with --nohz-full / --also-sibling and reboot for steps 6 and 7
   python3 scripts/ablation_table.py
   ```
   Repeat any pair of rows within about 20% of each other.
5. **Priority inversion:** `sudo scripts/run_inversion.sh --cpu 3` (result: docs/priority-inversion.md).
6. **Outliers:** `sudo scripts/outlier_probe.sh --cpu 3 --duration 600 --load --tracers 60` (method: docs/outlier-attribution.md).

