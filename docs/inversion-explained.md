# `src/inversion.c`: line-by-line explainer

Line numbers refer to the committed file. This is the code behind `docs/priority-inversion.md`, which
has the measured result and the annotated traces; this file explains how the program produces them.

## The idea in one paragraph
Three `SCHED_FIFO` threads share one CPU. **L** (low priority) takes a mutex and holds it for a while.
**H** (high priority) wakes up and needs the mutex, so it blocks. **M** (medium priority) wakes up and
burns CPU; it has nothing to do with the mutex. With a plain mutex, M outranks L, so M runs and L (which
H is waiting for) cannot: H waits for M. With a priority-inheritance mutex, the kernel boosts L to H's
priority when H blocks, so M cannot preempt L, L finishes, and H gets the lock.

The program runs this scenario for a number of rounds and records how long H waited for the lock in each.

## Timeline of one round (defaults, relative to the round start)
```
 0 ms  L locks the mutex, starts a 10 ms critical section (CPU time)
 2 ms  H wakes (preempts L), calls lock, blocks
 4 ms  M wakes, wants 50 ms of CPU
plain: M preempts L, runs to ~54 ms, L finishes at ~60 ms     -> H waits ~58 ms
PI   : L is boosted to H's priority, M cannot run, L ends ~10 ms -> H waits ~8 ms
```

## Function reference

| Function | Lines | Purpose | Inputs | Output |
|---|---|---|---|---|
| `mono_ns` | 74-79 | `CLOCK_MONOTONIC` in ns | none | `int64_t` ns |
| `thread_cpu_ns` | 81-86 | CPU time consumed by the calling thread | none | `int64_t` ns |
| `burn_cpu` | 90-95 | Spin until the thread has used `ns` of CPU time | `ns` | none |
| `sleep_until` | 98-103 | Sleep to an absolute monotonic time | `abs_ns` | none |
| `mark` | 106-116 | printf-style marker into the ftrace buffer | format, args | none (no-op if tracing off) |
| `thread_l` | 119-131 | Low-priority lock holder | `arg` (unused) | `NULL` |
| `thread_m` | 134-144 | Medium-priority CPU burner | `arg` (unused) | `NULL` |
| `thread_h` | 148-162 | High-priority thread needing the lock; records its wait | `arg` (unused) | `NULL`; fills `h_wait_ns[]` |
| `start` | 166-183 | Create one pinned `SCHED_FIFO` thread with a name | `t`, `fn`, `prio`, `name` | 0 or a `pthread` error number |
| `usage` | 185-190 | Print the synopsis | `p` | none (stderr) |
| `main` | 203-295 | Validate, set up, run, report | `argc`, `argv` | exit 0 / 1 / 2; CSV; summary line |

Exit status: **0** success; **1** runtime failure (mutex init, allocation, thread creation, file
I/O; thread creation fails without root); **2** invalid arguments.

## Lines 1-72: header, includes, state
- **1-43** Header: the three threads, the two outcomes, the per-round timeline, usage and safety.
- **44-58** Includes. `<fcntl.h>`/`<unistd.h>` for the `trace_marker` file, `<stdarg.h>` for `mark`,
  `"rt_common.h"` for `ts_ns`, `parse_long` and `rt_mutex_init_pi`.
- **60** `MS`: nanoseconds per millisecond, to keep the timing arithmetic readable.
- **62-68** Configuration with defaults: mutex mode, CPU 3, 10 rounds, hold 10 ms, H delay 2 ms,
  M delay 4 ms, M burst 50 ms, round spacing 200 ms; priorities L=10, M=50, H=80; output path; the
  `trace_marker` file descriptor.
- **70** `mu`: the mutex under test.
- **71** `base_ns`: one common absolute start time shared by all threads, so every thread schedules its
  wake-ups against the same clock.
- **72** `h_wait_ns[]`: per-round result, written only by H and read by `main` after the joins.

## Lines 74-103: time helpers
- **`mono_ns`, `thread_cpu_ns`**: wall-clock monotonic time versus the *calling thread's* CPU time
  (`CLOCK_THREAD_CPUTIME_ID`).
- **`burn_cpu` (90-95)**: spins until the thread has consumed `ns` of **CPU time**. Using CPU time and
  not wall time matters: when L is preempted it is not consuming CPU, so its 10 ms critical section
  really lasts 10 ms *of running*, however long it is held up. That is what makes the inversion
  measurable. The same applies to M's burst.
- **`sleep_until` (98-103)**: absolute `clock_nanosleep`, retried on `EINTR`, so each thread wakes at an
  exact instant of the round.

## Lines 105-116: `mark`
Writes a short string to ftrace's `trace_marker` file, which inserts an event into the trace with the
same timestamp clock as the scheduler events. That is how the trace shows "L locked", "H wants lock",
"H got lock", "M burning", etc. It does nothing if `--trace-marker` was not given. The write is a system
call, so it adds a little time to each step; it is for tracing runs only, and the measured wait is
unaffected in practice (the difference between 58 ms and 8 ms is far larger). The result of `write` is
deliberately ignored: a lost marker must not change the experiment.

## Lines 118-162: the three threads
Each loops over the rounds and starts each round at an absolute time, so nothing depends on the
previous round's duration.

- **`thread_l` (119-131)** At the round start: lock, mark, `burn_cpu(hold_ms)` (the critical section),
  mark, unlock.
- **`thread_m` (134-144)** At `round start + m_delay`: mark, `burn_cpu(burn_ms)`, mark. It never touches
  the mutex.
- **`thread_h` (148-162)** At `round start + h_delay`: mark, record `t0`, **lock**, record `t1`, mark,
  unlock. `h_wait_ns[r] = t1 - t0` is the measurement: the time H spent waiting for the lock.

The order of events is forced by the delays: H arrives after L has the lock (`h_delay < hold`), and M
arrives after H has blocked (`h_delay < m_delay`).

## Lines 164-183: `start`
Creates one thread with explicit scheduling attributes:
- `PTHREAD_EXPLICIT_SCHED` (172): use the attributes given here, **not** the creator's. Without it the
  new thread silently inherits `main`'s normal policy and the priorities below are ignored.
- `SCHED_FIFO` with the requested priority (173-174).
- A one-CPU affinity mask (175-177): all three threads share the same core, which is what makes the
  inversion possible. On different cores M could run in parallel and nothing would be inverted.
- `pthread_setname_np` (181) names the thread `inv-L`/`inv-M`/`inv-H` so the traces are readable.
Returns the `pthread_create` error number so `main` can say why it failed (usually "Operation not
permitted" without root).

## Lines 185-190: `usage`
Prints the synopsis.

## Lines 192-295: `main`

**205-212 Option table.** `--mode` is required; `--cpu`, `--rounds`, `--hold-ms`, `--h-delay-ms`,
`--m-delay-ms`, `--burn-ms`, `--gap-ms`, `--trace-marker`, `--out`.

**216-234 Parsing.** Every numeric value is strictly parsed and range-checked (`--cpu` against the
number of configured CPUs; `--burn-ms` capped at 500 ms as a safety limit). `--mode` must be `pi` or
`none`.

**235-243 Consistency checks.** `h-delay` must be less than `hold` (L must still hold the lock when H
arrives) and less than `m-delay` (H must be blocked before M starts). The round spacing must exceed
`hold + burn + m-delay + 20` ms so rounds cannot overlap. Violations exit **2**.

**245-251** If `--trace-marker` was given, open `trace_marker` (the `/sys/kernel/tracing` path, falling
back to `/sys/kernel/debug/tracing`). If neither opens, warn and carry on without markers.

**253-263 The mutex under test.** In PI mode: `rt_mutex_init_pi` (`PTHREAD_PRIO_INHERIT`). Otherwise a
default mutex with `PTHREAD_PRIO_NONE` set explicitly, so the two modes differ in exactly one attribute.

**265-267** Allocate the per-round result array and `mlockall`, so page faults cannot distort the
timing.

**269 Common start time.** `base_ns = now + 200 ms`: all threads are created first and sleep until
this absolute time, so round 0 starts together.

**270-276 Create the threads** (L, M, H in that order) with `start`. Failure is reported with the hint
that `SCHED_FIFO` needs root.

**277-279** Join all three.

**281-293 Report.** One line per round `round,h_wait_us` (to stdout or `--out`), then a summary line:
the mode (`PTHREAD_PRIO_NONE` or `PTHREAD_PRIO_INHERIT`), CPU, rounds, hold and burst times, and
H's mean and maximum lock wait in milliseconds. `fclose` is checked when writing a file.

---

## What the result should be, and how to read it
| Mode | Expected H wait (defaults) | Why |
|---|---:|---|
| `none` | about 58 ms | M's whole 50 ms burst, plus the rest of L's critical section |
| `pi` | about 8 ms | only the remaining part of L's critical section (10 ms minus the 2 ms already done) |

Measured on the development VM: 58.3 ms and 8.1 ms (`docs/priority-inversion.md`). If your numbers
do not follow this pattern, check that the three threads are really on one CPU (`--cpu`), that you are
root (otherwise the threads are not real-time), and that no other RT task is running there.

## Safety
M busy-loops at `SCHED_FIFO` 50 for `--burn-ms` on the chosen CPU, every round. Run on a spare or
isolated core, not the one that runs your shell. The burst is capped (500 ms) and rounds are bounded;
`sched_rt_runtime_us` (RT throttling, default 95%) is a second line of defence.

## Known limitations
- PI helps only for locks the kernel knows about (PI futexes). It does nothing for spinlocks, for a
  holder blocked on something else, or for data protected by a plain flag.
- `mark` and the trace itself add a little overhead. For the lock-wait numbers, run once with
  `--trace-marker` off.
- Three rounds already show the effect (the numbers are stable to about 0.2 ms); more rounds only
  tighten the mean.
