# rt-kl: RTOS-style processing on the Linux kernel

Exploring how close a stock (non-`PREEMPT_RT`) Linux kernel gets to real-time behaviour, using mostly C,
as groundwork for an OPC UA server/client. Everything here is measured, not assumed: each tool prints
or records latency so a claim can be checked.

**Status:** the measurement tools, the scan-cycle runtime and the priority-inversion experiment are
built and tested. The tuning-ladder numbers and the real outlier attribution still need to be run on the
target machine (see [Status and what is pending](#status-and-what-is-pending)).

## What is in here

| Program | Source | What it does |
|---|---|---|
| `periodic` | `src/periodic.c` | Periodic thread (default 10 ms) on `clock_nanosleep(TIMER_ABSTIME)`; records wakeup lateness per cycle |
| `scan` | `src/scan.c`, `src/ring.h` | PLC-style scan cycle (default 1 ms): tag table, read/logic/write phases, overrun watchdog, lock-free logging to a non-RT thread |
| `inversion` | `src/inversion.c` | Priority-inversion experiment: plain mutex vs `PTHREAD_PRIO_INHERIT` |
| (library) | `src/rt_common.{c,h}` | Shared: RT thread setup, strict option parsing, time helpers, statistics, PI mutex |

Shared real-time recipe used everywhere: absolute-time sleep with the deadline advanced by exactly one
period (never `now + period`); `SCHED_FIFO` via `sched_setscheduler`; `mlockall(MCL_CURRENT|MCL_FUTURE)`;
stack and heap prefaulted before the loop; no `printf`/`malloc`/I/O inside the loop.

## Requirements
- Linux, `gcc`, `make`. Root (or `CAP_SYS_NICE`, `CAP_IPC_LOCK`) for `SCHED_FIFO` and `mlockall`.
- Python 3 with the packages in `requirements.txt` (`pip install -r requirements.txt`) for the plots and tables.
- `stress-ng` (`apt install stress-ng`) for the loaded runs.
- Optional: `trace-cmd`, `strace`, `perf`, `turbostat`, `msr-tools` (tracing and outlier attribution).

## Quick start
```bash
make                                   # builds periodic, scan, inversion
sudo ./periodic --policy fifo --cpu 3 --duration 10        # 10 ms period
sudo ./scan --cpu 3 --duration 10                          # 1 ms scan cycle
sudo scripts/test_scan.sh 3                                # 10 functional checks of scan
sudo scripts/run_inversion.sh --cpu 3 --rounds 5           # inversion before/after
```
Every program validates its arguments and prints a usage line on a mistake (exit status 2); runtime
failures exit 1. `--help`-style detail is in each file's header comment.

### `scan` options that matter
| Option | Meaning |
|---|---|
| `--period-us`, `--duration` | Cycle time (default 1000 us) and run length (seconds) |
| `--budget-us` | Execution-time budget per cycle for the watchdog (default: half the period) |
| `--log FILE` | Live per-cycle CSV through the lock-free ring and a non-RT logger thread |
| `--ctl-ms MS` | Non-RT thread rewrites a parameter through a priority-inheritance mutex |
| `--stall-us` / `--stall-every` | Inject a CPU stall every N cycles, to prove the watchdog works |

The report separates two things: **exec overruns** (the cycle's work exceeded the budget: a program
problem) and **wake overruns** (the thread woke a whole period late: a system problem).

## Repository layout
```
src/        C sources (above)
scripts/    measurement, tuning and analysis scripts (below)
docs/       explainers and write-ups (below)
results/    recorded data: first-iteration latency runs, inversion traces (large CSVs are git-ignored)
PLAYBOOK.md how to run the tests, read the results and diagnose outliers (start here)
```

### Scripts
| Script | Purpose |
|---|---|
| `run_matrix.sh` | First-iteration matrix: `SCHED_OTHER`/`SCHED_FIFO` x unloaded/loaded, 10 ms |
| `plot_hist.py` | Log-y histogram of the matrix results |
| `load.sh` | The `stress-ng` background load |
| `rt_prepare.sh` / `rt_restore.sh` | Temporary quiet-system setup and exact undo (volatile) |
| `rt_isolate_install.sh` / `rt_apply.sh` | **Reboot-persistent** core isolation: boot parameters and a boot-time service for governor and IRQ steering |
| `run_ablation.sh` / `ablation_table.py` | Tuning ladder at 1 ms: one change per row, table of max and p99.9 |
| `test_scan.sh` | Functional tests for `scan` (logic, watchdog, logger, syscalls, page faults) |
| `run_inversion.sh` / `inversion_timeline.py` | Record and summarize the priority-inversion trace |
| `outlier_probe.sh` / `outlier_report.py` | Record a run with ftrace and attribute each late wakeup to its cause |

All system-changing scripts support `--dry-run` where it makes sense, and none of them reboots the machine.

## Documentation
| Document | Contents |
|---|---|
| [PLAYBOOK.md](PLAYBOOK.md) | Step-by-step testing playbook, including the isolated-core campaign (section 9) |
| [docs/periodic-explained.md](docs/periodic-explained.md) | Line-by-line: `periodic.c` and the shared `rt_common` |
| [docs/scan-explained.md](docs/scan-explained.md) | Line-by-line: `scan.c` and the ring buffer `ring.h` |
| [docs/inversion-explained.md](docs/inversion-explained.md) | Line-by-line: `inversion.c` |
| [docs/priority-inversion.md](docs/priority-inversion.md) | Measured result and annotated before/after traces |
| [docs/outlier-attribution.md](docs/outlier-attribution.md) | Method and findings so far for "why are some wakeups late?" |
| `docs/ablation.md` | Generated by `ablation_table.py` once the ladder has been run (not yet present) |

## Status and what is pending
Done and tested:
- `periodic`, `scan` (with watchdog, tag table, lock-free logging, PI mutex), `inversion`, the shared library.
- Priority inversion: H waited **58.3 ms** with a plain mutex and **8.1 ms** with priority inheritance
  (development VM, 3 rounds each). Traces in `results/inversion/`.
- The timed loop is page-fault-free (asserted by a test) and makes only `clock_nanosleep` system calls.
- The outlier-attribution method, validated by injecting a known cause.

Pending, because it needs the target machine (hybrid Intel i7-12650H) and a reboot:
- Installing the isolation config and running the tuning ladder (`docs/ablation.md`).
- Outlier attribution for SMIs, thermal/power throttling and timer ticks on the isolated core.
- Only one 10-minute run of the first-iteration matrix completed (`SCHED_OTHER`, unloaded); the other
  three configurations there are short smoke runs and should be re-run.

## Caveats
- A stock kernel has **no bounded worst case**. The numbers describe what was observed for a workload and
  a time window, not a guarantee. The kernel's preemption model (`none`/`voluntary`/`full`) matters a lot
  without `PREEMPT_RT`; record it with every run.
- A VM adds hypervisor jitter that is not the kernel's. The development environment is a VM, so its
  numbers show that the tools work, not how the target machine behaves.
- On a Hyper-Threaded CPU, isolating one logical CPU leaves its sibling running other work on the same
  physical core; consider isolating both (`rt_isolate_install.sh --also-sibling`).
- The `inversion` experiment busy-loops at real-time priority: run it on a spare or isolated core.

## Branches
- `main` (default): the first iteration (`periodic`, the 10 ms matrix, the first playbook and explainer).
- `claude/inception`: adds `rt_prepare.sh` / `rt_restore.sh`, `requirements.txt` and playbook fixes on top of `main`.
- `claude/host-scancycle-runtime` (this work): builds on `claude/inception` and adds `rt_common`, the `scan`
  runtime, `inversion`, the isolation, ablation and outlier tooling, and the explainers.

Neither feature branch has been merged into `main` yet.
