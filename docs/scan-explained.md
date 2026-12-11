# `src/scan.c` and `src/ring.h`: line-by-line explainer

Line numbers refer to the committed files. The source carries a documentation comment on every
function; this file walks through the code in reading order and adds the reasoning. The helpers
`rt_setup`, `rt_parse_opt`, `parse_long`, `rt_stats_compute`, `rt_mutex_init_pi` and the time
helpers live in `src/rt_common.{h,c}` and are explained in `docs/periodic-explained.md`, Part 2.

`scan.c` is a PLC-style scan-cycle runtime. One `SCHED_FIFO` thread repeats, every period
(default 1 ms):

```
wake (absolute clock_nanosleep) -> sync_params -> read_inputs -> run_logic -> write_outputs
                                -> measure exec time, watchdog check, push a log record
```

Two non-real-time helper threads are optional: a logger that drains a lock-free ring buffer to a
CSV file (`--log`), and a control thread that rewrites a parameter through a priority-inheritance
mutex (`--ctl-ms`).

## Threads and who writes what

| Thread | Policy | CPU | Writes | Reads |
|---|---|---|---|---|
| scan | `SCHED_FIFO` (default 80) | `--cpu` | tags, result arrays, counters, ring (push) | `params` (under the PI mutex) |
| logger (`--log`) | normal | every CPU except the scan CPU | log file, `log_written` | ring (pop) |
| control (`--ctl-ms`) | normal | every CPU except the scan CPU | `params` (under the PI mutex), `ctl_updates` | n/a |
| main | normal | any | CSV, report | everything, **after** joining the threads |

The scan thread shares exactly two things with other threads: the ring (lock-free, one producer and
one consumer) and `params` (a PI mutex, held for a few instructions). Everything else is written by
one thread and read by `main` after `pthread_join`, which is a synchronization point.

## Function reference

| Function | Lines | Purpose | Inputs | Output |
|---|---|---|---|---|
| `now_ns` | 142-147 | `CLOCK_MONOTONIC` in ns | none | `int64_t` ns |
| `sync_params` | 157-163 | Copy the shared parameters into the tag table | globals `params` | tags `T_THRESHOLD`, `T_HYSTERESIS` |
| `read_inputs` | 173-177 | Input phase: simulated sine wave | `cycle`, `phase_step` | tag `T_SINE_IN` |
| `run_logic` | 188-206 | Logic phase: alarm with hysteresis, optional stall injection | tags `T_SINE_IN`, `T_THRESHOLD`, `T_HYSTERESIS` | tag `T_ALARM`; `alarm_rises` |
| `write_outputs` | 215-218 | Output phase: copy alarm to the output | tag `T_ALARM` | tag `T_ALARM_OUT` |
| `scan_thread` | 227-307 | RT setup, then the scan loop | `arg` (unused) | `NULL`; results in globals |
| `logger_thread` | 319-342 | Drain the ring to the CSV | `arg` (unused) | `NULL`; CSV lines; `log_written` |
| `control_thread` | 353-365 | Toggle the threshold every `--ctl-ms` | `arg` (unused) | `NULL`; `ctl_updates` |
| `usage` | 373-380 | Print the synopsis | `prog` | none (stderr) |
| `main` | 405-603 | Validate, start threads, report | `argc`, `argv` | exit 0 / 1 / 2; stdout report; optional CSVs |

Exit status: **0** success; **1** runtime failure (allocation, PI mutex, thread creation, pinning,
`SCHED_FIFO`, file I/O); **2** invalid command line.

---

## Lines 1-65: header, includes, constants
- **1-39** Header: the cycle shape, the two kinds of overrun (below), usage, what each option does,
  exit codes.
- **40** `_GNU_SOURCE` before any include (Linux extensions: affinity, `pthread_attr_setaffinity_np`).
- **41-57** Includes. `<math.h>` for `sin`, `<stdatomic.h>` for the flag and ring, `<sys/resource.h>`
  for `getrusage`, `"ring.h"` and `"rt_common.h"` for the project headers.
- **59-61** `DEFAULT_PERIOD_US` is 1 ms for the scan (the `periodic` tool defaults to 10 ms),
  `MAX_DURATION_S` caps a run at 24 h, `MAX_SAMPLES` bounds the arrays (10 M samples, 80 MB each).
- **63-65** Simulated process: a 0.2 Hz sine, alarm threshold 0.8, hysteresis 0.1.

**Two kinds of overrun are counted separately,** and they mean different things:
- **exec overrun** (the watchdog): the *work* of one cycle, from waking to the end of
  `write_outputs`, took longer than the budget. This is a program problem (logic too slow).
- **wake overrun**: the thread woke at least one whole period *late*. This is a system problem
  (preemption, interrupts, hypervisor); the program did nothing wrong.

## Lines 67-96: the tag table
- **69-70** Tag type (`TAG_REAL`, `TAG_BOOL`) and quality (`Q_GOOD`, `Q_BAD`, as in a PLC/OPC UA
  data point).
- **73-80** `enum tag_id`: the index of each tag. `T_COUNT` is the table size, so the table length
  is known at compile time. Adding a tag means adding an enumerator here and an initializer below.
- **82-87** `struct tag`: name, type, quality and a union holding either a `double` or an `int`.
- **90-96** `tags[]`: the table, in static storage with designated initializers. No allocation ever
  happens for it; because it is initialized data it is mapped (and, with `mlockall`, locked) before
  the loop starts.

Tag roles: `T_SINE_IN` simulated analog input; `T_THRESHOLD` and `T_HYSTERESIS` setpoints;
`T_ALARM` the logic result; `T_ALARM_OUT` the simulated digital output.

## Lines 98-140: configuration and state
- **100** `rt`: common real-time options (FIFO, priority 80, no pinning by default).
- **101-106** Run length, period, `budget_ns` (0 means "half the period", resolved in `main`), the stall
  injection settings, the helper-thread settings, and the output paths.
- **110-116** Scan state: the `cycle` counter, `phase_step`, the latched `watchdog` flag, the overrun
  counters, `alarm_rises` (a self-check: a 0.2 Hz sine must cross the threshold 0.2 times per second) and
  `first_overrun_cycle`.
- **118-121** `ru_*`: `getrusage` deltas over the timed loop only. `minflt` and `majflt` must be 0;
  `involuntary_cs` counts times the scan thread was preempted.
- **123-127** Logging state: `ring` (a static 3 MiB structure, 65,536 records of 48 bytes, in `.bss`),
  `scan_done` (set by the scan thread when it ends), the log `FILE`, `log_written`.
- **129-135** The shared parameters and their mutex `params_mu`. It is initialized as a
  priority-inheritance mutex in `main`: if a low-priority thread holds it while the scan thread waits,
  the holder is boosted to the scan priority (see `docs/priority-inversion.md`).
- **137-140** The two result arrays (`lateness`, `exec_ns`), the sample count and the saved setup errors.

## Lines 142-147: `now_ns`
`clock_gettime(CLOCK_MONOTONIC)` converted to nanoseconds. On Linux this is a vDSO call, not a system
call (the strace test confirms the loop makes none).

## Lines 149-163: `sync_params`
Takes `params_mu`, copies the threshold and hysteresis into the tag table, releases it. This is how a
non-real-time writer (the control thread, standing in for an operator or an OPC UA write) changes a
setpoint without the scan thread ever seeing a half-updated pair. Uncontended, a PI mutex lock is one
atomic compare-and-swap in user space; only a contended unlock enters the kernel.

## Lines 165-177: `read_inputs` (input phase)
Writes `sin(phase_step * cycle)` into `T_SINE_IN`. The signal comes from the **cycle counter**, not
from the clock, so it is deterministic and independent of wake-up jitter (a late cycle does not distort
the waveform). `phase_step` is radians per cycle, computed in `main` (line 503).

## Lines 179-206: `run_logic` (logic phase)
- **190-192** Read the input and the setpoints from the tag table.
- **194-199** Alarm with hysteresis: set when the input rises above the threshold, clear only when it
  falls below `threshold - hysteresis`. The gap prevents the output chattering around the threshold.
  `alarm_rises` counts 0-to-1 transitions.
- **201-205** Optional fault injection: every `--stall-every` cycles, busy-wait `--stall-us`. This
  simulates an expensive scan and exists to prove the watchdog works (50 stalls give exactly 50 exec
  overruns).

## Lines 208-218: `write_outputs` (output phase)
Copies `T_ALARM` to `T_ALARM_OUT`. In a real system this is where values would go to a fieldbus or an
OPC UA server.

## Lines 220-307: `scan_thread`

**231 Setup.** `rt_setup()` pins the thread, applies `SCHED_FIFO`, calls `mlockall` and prefaults the
stack.

**233-238 Prefault after locking.** `memset` over the two result arrays and over the whole ring maps
and locks every page. `sync_params()` and `read_inputs()` are called once so the mutex and libm's
`sin()` code pages are touched before the loop.

**240-241** If pinning or FIFO failed, return before the loop (no mislabelled data).

**245-247** Reset the cycle counter and alarm state.

**249-251 Initial deadline.** Read `CLOCK_MONOTONIC` once and add one period. This is the only time the
schedule derives from the current time. The first vDSO clock read also faults in the vDSO data page
(which `mlockall` cannot pre-populate).

**253-256** `getrusage(RUSAGE_THREAD)` baseline taken **after** that first clock read, so the one-time
vDSO fault is outside the measured window. The counters then show the loop itself.

**257 Loop.** Exactly `nsamples` iterations.

**258-259 The sleep.** Absolute-time `clock_nanosleep`, retried with the same deadline on `EINTR`.

**260-261 Wake timestamp and lateness.** `wake` is the actual wake time; `late = wake - next` is
actual minus intended.

**263-266 The scan.** `sync_params`, `read_inputs`, `run_logic`, `write_outputs`.

**268 Execution time.** `exec = now_ns() - wake`: the work of this cycle only (not the wake-up delay).

**269-270** Store lateness and exec time by index (preallocated, locked memory).

**272-277 Watchdog.** If `exec > budget_ns`: count it, **latch** the `watchdog` flag (it stays set for
the rest of the run, as a PLC watchdog would) and remember the first offending cycle.

**278-284 Wake overruns, once per episode.** After a stall longer than a period, the following catch-up
cycles are also late (their deadlines are already past). The `in_wake_overrun` flag counts the stall
once, not once per catch-up cycle.

**286-295 Logging.** If `--log` is on, build a `log_rec` (cycle, wake time, lateness, exec, sine,
flags) and `ring_push` it. This is wait-free: when the ring is full the record is dropped and counted;
it never blocks and never makes a system call.

**297-298** Increment the cycle counter, then advance the deadline by exactly one period
(`next += period`, never `now + period`).

**300-304** Second `getrusage`; the deltas are stored.

**305** Set `scan_done` with a release store so the helper threads stop.

## Lines 309-342: `logger_thread` (non-real-time consumer)
- **322-323** Test hook `--logger-pause-s`: sleep before draining, to show a stuck logger does not
  disturb the scan thread (the ring fills and drops are counted).
- **325** CSV header.
- **327-340 Drain loop.** The key detail is the order at **330**: read `scan_done` **before** draining.
  If it was already set, every record the scan thread will ever produce is already in the ring, so this
  pass is the last one. Reading it after the drain could miss records pushed between the drain and
  the flag check.
- **339** Poll every 5 ms. The scan thread never signals the logger, because a wake-up (a `futex` call)
  would be a system call in the timed loop; polling costs nothing for the scan thread.

## Lines 344-365: `control_thread`
Every `--ctl-ms` it locks `params_mu`, toggles the threshold between 0.8 and 0.5, counts the update and
unlocks, until `scan_done`. It stands in for an operator or an OPC UA client writing a setpoint. The
critical section is a few instructions: **never sleep or block while holding a mutex the scan thread
needs.**

## Lines 367-380: `usage`
Prints the synopsis to stderr.

## Lines 382-603: `main`

**407-421 Option table.** `--policy`, `--prio`, `--cpu` (owned by `rt_common`), then `--period-us`,
`--budget-us`, `--duration`, `--out`, `--stall-us`, `--stall-every`, `--log`, `--ctl-ms`,
`--logger-pause-s`.

**424-480 Parsing.** Each option is offered to `rt_parse_opt()` first (1 = handled, 0 = not an rt
option, -1 = invalid, so usage and exit 2). The rest are strictly parsed with `parse_long` and range
checked.

**481-494 Cross-checks.** No stray positional arguments; `--stall-us` and `--stall-every` must come
together; `budget_ns` defaults to half the period and must not exceed it.

**496-503 Sample count.** `n = duration / period` must be in `1..MAX_SAMPLES`. `phase_step` is
`2*pi * 0.2 Hz * period`.

**505-510 Allocator tuning and allocation.** `M_MMAP_MAX = 0` and `M_TRIM_THRESHOLD = -1` keep `malloc`
on the main heap and stop glibc returning memory, so the prefaulted, locked pages stay put. The two
arrays are allocated before any thread exists.

**512-520** Initialize the PI mutex and open the log file **before** starting threads, so any failure is
reported while nothing is running.

**522-550 Helper threads.** The logger and control threads share one attribute set whose affinity mask
is every CPU **except** the scan CPU, so they can never run on (and disturb) the isolated core. They
are created before the scan thread.

**552-562 Run and join.** Create the scan thread and join it. Then set `scan_done` again: if setup
failed the loop never ran, and the helpers must still be released. Join the helpers and close the log
(`fclose` is checked, since a delayed write error surfaces there).

**564** `rt_report_errs()` prints pinning/FIFO failures (exit 1) or the `mlockall` warning.

**567-574 CSV output** (`--out`): one line per cycle with lateness and exec time. Written **before** the
statistics, which sort the arrays in place.

**576-578** Statistics for both arrays.

**580-601 Report.** Configuration line; scan counters (cycles, exec overruns, wake overruns, watchdog
state, first overrun cycle, alarm rises); the optional `log:` and `control:` lines; the scan thread's
fault and context-switch counters; lateness and exec statistics in microseconds.

---

# `src/ring.h`: the lock-free ring buffer

One producer (the scan thread) and one consumer (the logger) share a fixed array. There are no
locks and no system calls on the producer side.

| Item | Lines | Purpose | Inputs | Output |
|---|---|---|---|---|
| `RING_CAP` / `RING_MASK` | 25-29 | Capacity 65,536 (power of two, checked by `_Static_assert`) and its index mask | `-DRING_CAP=N` overrides | n/a |
| `LOGF_*` | 31-33 | Flag bits in a record | n/a | n/a |
| `struct log_rec` | 35-43 | One cycle: cycle, wake time, lateness, exec, sine, flags (48 bytes) | n/a | n/a |
| `struct ring` | 45-50 | `head`, `dropped`, `tail`, `buf[]` | n/a | n/a |
| `ring_push` | 60 | Producer: append one record | `r`, `rec` | 0 stored, -1 full (dropped) |
| `ring_pop` | 82 | Consumer: remove the oldest | `r`, `out` | 0 got one, -1 empty |
| `ring_dropped` | 94 | Records dropped so far | `r` | count |

## How it stays correct
- **Indices** `head` and `tail` only ever increase. The slot is `index & RING_MASK`, which works because
  the capacity is a power of two. The number of records inside is `head - tail`; the ring is full when
  that equals `RING_CAP`. Unsigned wrap-around keeps the subtraction right.
- **Ownership:** only the producer writes `head` and `dropped`; only the consumer writes `tail`. No
  variable has two writers, so no compare-and-swap is needed.
- **Memory ordering** (the part that matters):
  1. Producer: write the slot (plain stores), then `head` with a **release** store. That publishes the
     slot's contents.
  2. Consumer: load `head` with **acquire**; if it sees the new value it is guaranteed to see the
     slot's contents. Read the slot, then store `tail` with **release**.
  3. Producer: before reusing a slot, load `tail` with **acquire**, so it never overwrites a slot the
     consumer is still reading.
  Relaxed loads are used where a thread reads its *own* index.
- **Full ring:** `ring_push` increments `dropped` and returns -1; the scan thread carries on. A stopped
  logger therefore costs data, never timing.
- **False sharing:** `head`, `dropped`, `tail` and `buf` each start on their own 64-byte cache line
  (`alignas(64)`), so the producer's and consumer's counters do not bounce one cache line between cores.

## Limits
- Exactly one producer thread and one consumer thread. Two producers would race on `head`.
- At 1 ms per cycle the ring holds about 65 s of records, so the logger must be paused longer than that
  before records are lost in a real run (the tests use `-DRING_CAP=1024` to show it quickly).
- The ring is static memory (3 MiB in `.bss`), prefaulted by the scan thread at line 236.

---

## Design rules this code follows
| Rule | Where |
|---|---|
| Absolute-time sleep, advance by exactly one period | scan.c 249-251, 258, 298 |
| Fixed tag table in static memory, no allocation after startup | scan.c 73-96 |
| Phases read_inputs / run_logic / write_outputs | scan.c 173, 188, 215, 263-266 |
| Cycle counter and latched watchdog for overruns | scan.c 110-116, 272-277 |
| Nothing blocks the scan thread: lock-free ring, polling logger | ring.h; scan.c 286-295, 339 |
| Mutex shared with the scan thread uses priority inheritance | scan.c 129-135, 512 |
| Helper threads kept off the scan CPU | scan.c 522-536 |
| Prefault and lock everything before the loop | scan.c 231-238 |
| Measure faults and preemption inside the loop | scan.c 253-255, 300-304 |

## Known limitations
- The inputs and outputs are simulated; there is no real I/O (that is the planned OPC UA step).
- `exec` is measured from the first clock read after waking, so the cost of that one read and of
  the wake-up itself is in `lateness`, not in `exec`.
- `watchdog` only latches; it does not stop or fault the scan. A real runtime would decide what to do on
  an overrun (skip outputs, go to a safe state).
- `log_written` and `ctl_updates` are plain counters read after the joins, which is safe only because of
  those joins.
- If creating the scan thread fails after the helpers started, `main` returns 1 immediately and the
  process exit reaps the helpers.
