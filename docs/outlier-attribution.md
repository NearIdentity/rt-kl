# Outlier attribution: where do the slow wakeups come from?

Status: **method built and validated; the real attribution still has to be run on your
machine.** The numbers below come from the development sandbox (a 4-vCPU VM, kernel
`PREEMPT_NONE`, no isolation) and show what the tools can and cannot see. They say nothing about
your i7-12650H.

## Method
`scripts/outlier_probe.sh` runs `scan` with its per-cycle log while ftrace records, on the scan
CPU only and on the same `CLOCK_MONOTONIC` clock: `sched_switch`, `irq_handler_entry`,
`softirq_entry`, `irq_vectors:*` (IPIs, local timer), `hrtimer_expire_entry`, `tick_stop` and
page faults. `scripts/outlier_report.py` then takes every cycle that woke late and looks at the events
between its intended and actual wake time.

- The scan thread's own wake chain (its `hrtimer_wakeup`, the switch from idle) is removed; what is left
  explains the delay.
- Each delay is split into **timer delivery** (intended wake -> its hrtimer callback ran) and **wake path**
  (callback -> scan running). Large delivery with nothing in the window means the interrupt itself arrived
  late: deep C-state exit, SMI/firmware, hypervisor steal, or interrupts disabled in the kernel.
- A stall longer than one period is followed by catch-up cycles (each late by the previous lateness minus a
  period). They are folded into their episode, so one 11 ms stall counts once, not twelve times.
- Counters around the run (`counters.txt`): `/proc/interrupts` and `/proc/softirqs` for the scan CPU, thermal
  throttle counts, SMI count (MSR 0x34 with `rdmsr`), temperatures. `turbostat` runs alongside if present.
- `--tracers S` additionally runs the `hwlat` tracer (finds SMIs, nothing else can) and the `osnoise` tracer
  (noise on the CPU split into IRQ / softirq / thread / NMI) for S seconds each.

## Validation (injected known cause)
A SCHED_FIFO 90 burner ran on the scan CPU for 3 ms every 100 ms for 20 s (about 200 bursts).
The report attributed **201 episodes to `task:python3`**; the remaining ~33 episodes were VM noise
and the interpreter's own start-up (one 24.8 ms event, page faults visible in the window). The method finds a cause
it was told about.

## Findings so far, by suspect

| Suspect | Evidence | Verdict |
|---|---|---|
| **Page faults** | `scan` reports `getrusage` deltas for the timed loop only: **minflt=0, majflt=0** in every run. Tracing the faults found exactly one in the loop window: the first `clock_gettime` touching the vDSO data page, which `mlockall` cannot pre-populate. It happens before the first cycle and is now outside the measured window. | **Ruled out** for the loop, given the prefault and lock setup. The test `test_scan.sh` asserts it. |
| **Preemption by other tasks** | In the sandbox, 99% of outliers on the non-isolated core had a non-scan task running when the wake was due (`stress-ng-vm/io/cpu/switch`, kworkers). Because this kernel is `PREEMPT_NONE`, the woken RT thread waits until the task leaves a non-preemptible kernel section. The worst case was an 11.7 ms stall. | **Dominant cause without isolation.** This is what `isolcpus` is for; re-measure on the isolated core. |
| **Timer ticks** | Seen in windows as `hrtimer tick_nohz_handler`, usually one of several events. Cannot be judged on an unisolated, busy core. | **Open.** On the isolated core, count `tick_stop` / `tick_nohz_handler` events and compare with `nohz_full` on/off (ladder step 5 vs 6). |
| **SMIs** | Not visible in a VM (no MSRs, no `hwlat`). | **Open, needs your machine:** `--tracers`, `rdmsr 0x34`, `turbostat` SMI column. Expect them on a laptop. |
| **Thermal / power throttling** | No sensors in the sandbox. | **Open, needs your machine.** `run_ablation.sh` already warns when the throttle counters change or the machine is on battery. |
| **Interrupt delivery latency** | In the sandbox, outliers with an empty window and a long delivery time are the hypervisor. On bare metal the same signature means C-state exit or SMI. | **Open.** Ladder step 4 (C-states held) isolates the C-state part. |

## What to look at first on your machine
1. Isolated core, loaded: `sudo scripts/outlier_probe.sh --cpu 3 --duration 600 --load --tracers 60 --threshold-us 100`
2. `attribution.md`: if the top cause is `timer delivery` with an empty window, go to `hwlat.txt`, the SMI delta in `counters.txt` and `turbostat.txt`.
   If it is `task:<name>`, find that task and move or pin it; check `irqaffinity` and `isolcpus` took effect.
   If it is `irq:` / `ipi:`, compare the delta table in `counters.txt` and steer the IRQ away.
3. A residual of "unexplained" above a few percent means events were lost: reduce load, use a smaller threshold window, or check
   `trace.txt` for a lost-events note.

## Caveats
- Tracing is not free. At 12 million events per minute (an unisolated, loaded core) the recording itself perturbs latency;
  use the probe on the isolated core, where the event rate is low, and compare against an untraced run.
- Event timestamps have 1 us resolution, so windows have a few microseconds of slop; outliers below about 20 us are not attributable.
- Attribution says what was running or arriving, not why the kernel could not preempt it. For `PREEMPT_NONE` / `VOLUNTARY` kernels
  the preemption model itself is a cause (see the playbook, section 1).
