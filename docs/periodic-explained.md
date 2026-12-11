# `src/periodic.c` (and the shared `src/rt_common.{h,c}`): line-by-line explainer

Line numbers refer to the committed files. The source carries a documentation comment on every
function (purpose, parameters, return value); this file walks through the code in reading order and
adds the reasoning. `scan.c` shares the same helpers and is documented by its own comments.

`periodic.c` was refactored: the real-time setup, option parsing, time helpers and statistics moved
into `rt_common`, so they are explained once, below, in the second half of this file.

The program runs one thread that wakes every period (default 10 ms, `--period-us` to change),
records how late each wakeup was, and prints statistics.

## Big picture
1. `main` parses and validates options, allocates the result array, starts one worker thread and
   waits for it.
2. The worker calls `rt_setup()` (pin, `SCHED_FIFO`, `mlockall`, stack prefault), prefaults the result
   array, then runs the timed loop.
3. After the loop, `main` reports setup errors, writes the CSV and prints a summary.

Everything that could cause a page fault, an unbounded system call, or heap activity happens
*before* the loop. Inside it there are only two clock reads, one sleep, an array store and
arithmetic.

---

# Part 1: `src/periodic.c`

## Function reference

| Function | Lines | Purpose | Inputs | Output |
|---|---|---|---|---|
| `worker` | 52-91 | Thread body: RT setup, then the timed loop | `arg` (unused) | `NULL`; results in globals `lateness[]`, `missed`, `errs` |
| `usage` | 99-104 | Print the synopsis | `prog` (argv[0]) | none (stderr) |
| `main` | 120-209 | Validate options, run, report | `argc`, `argv` | exit 0 / 1 / 2; stdout summary; optional CSV |

Exit status: **0** success; **1** runtime failure (allocation, thread creation, pinning, `SCHED_FIFO`,
file output); **2** invalid command line.

## Lines 1-43: header, constants, state
- **1-16** Header: what it does, usage (now including `--period-us`), exit codes.
- **17** `_GNU_SOURCE` before any include (Linux extensions).
- **30-32** `DEFAULT_PERIOD_US` (10 ms), `MAX_DURATION_S` (24 h) and `MAX_SAMPLES` (10 M samples,
  80 MB) bound the run so allocation stays sane. The period itself is no longer a compile-time
  constant.
- **34** `rt`: the common real-time settings (`struct rt_opts`: policy, priority, CPU). Defaults: FIFO,
  80, no pinning.
- **35-37** `duration_s` (600 s), `period_ns` (runtime variable, set by `--period-us`), `out_path`.
- **40** `lateness`: the result array, preallocated, written only by the worker.
- **41** `nsamples`: number of cycles = duration / period.
- **42** `missed`: number of distinct overrun *episodes*.
- **43** `errs`: the saved `errno` values from `rt_setup()` (`struct rt_errs`: aff, rt, lock; 0 = OK).
  The worker never prints; `main` reports them after the join.

These are plain variables: the worker writes them and `main` reads them only after `pthread_join`,
which is a synchronization point.

## Lines 45-91: `worker`, the real-time thread

**52-54** Entry; `(void)arg` silences the unused-parameter warning.

**56 Setup.** `rt_setup(&rt, &errs)` (described in Part 2) pins the thread, switches to `SCHED_FIFO`,
locks memory and prefaults the stack. Its result is kept in `setup_failed`, and the work continues
for one more step so the array is prefaulted either way.

**58-59 Heap prefault.** `memset` over the result array maps and (thanks to `mlockall`) locks every
page, so the first write to a page inside the loop cannot page-fault in the measured path.

**61-62** If pinning or `SCHED_FIFO` failed, return before the loop, so no mislabelled data is produced.

**64-66 Initial deadline.** `next` is read once from `CLOCK_MONOTONIC` (immune to wall-clock and NTP
steps) and advanced by one period. This is the *only* time the schedule derives from the current time.

**68** `in_overrun`: true while inside a stall that has already been counted.

**69 Loop.** Exactly `nsamples` iterations: deterministic length, no array overflow.

**71-72 The sleep.** `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)` sleeps until the
absolute time `next`. With `TIMER_ABSTIME` the remaining-time argument is unused, hence `NULL`.
The `while (... == EINTR)` retries after a signal; the target is absolute, so retrying with the same
`next` loses and double-counts nothing. If `next` is already in the past the call returns at once,
so a late cycle is followed by quick catch-up cycles instead of a shifted schedule.

**73 Timestamp.** Read the clock immediately after waking: the "actual" wake time (about 100 ns of
read cost, constant, included in every sample).

**75-76 Lateness.** `late = now - next` (actual minus intended), stored by index in preallocated,
locked memory.

**78-86 Overrun counting.** A wakeup at least one full period late is an overrun. After a long stall
the following catch-up cycles are also late (their deadlines are all in the past), so counting every
late cycle would inflate `missed`. Instead the first late cycle of an episode counts and sets
`in_overrun`; later late cycles in the same run are skipped; a cycle with `late < period_ns` clears
the flag. `missed` is therefore the number of distinct stalls.

**88 Advance the deadline.** `ts_add_ns(&next, period_ns)` adds exactly one period to the *previous
deadline*, never `now + period`. Using `now` would bake each wakeup's lateness into the next
deadline; errors would accumulate and the average period would exceed the nominal one. Advancing from
`next` keeps the long-term rate exact, and a late wake only affects its own cycle.

**91** Return `NULL`.

## Lines 93-104: `usage`
Prints the synopsis to stderr.

## Lines 106-209: `main`

**120-130 Option table.** `getopt_long` with `--policy`, `--prio`, `--cpu` (codes owned by `rt_common`),
`--period-us` (`T`), `--duration` (`d`), `--out` (`o`).

**131-157 Parsing loop.** Every option is first offered to `rt_parse_opt()` (line 134): it returns 1
(handled: `--policy`/`--prio`/`--cpu`), 0 (not an rt option, so the local `switch` takes it), or -1
(invalid, message already printed, so usage and exit **2**).
- `--period-us` (138): 100..1,000,000 us, strictly parsed with `parse_long`; stored in nanoseconds.
- `--duration` (145): 1..`MAX_DURATION_S`.
- `--out` (153): stores the path.

**158-163 Positional arguments.** A stray argument (for example a typo missing `--`) exits **2**.

**165-171 Sample count.** `n = duration * 1e9 / period_ns` must be in `1..MAX_SAMPLES`. This closes
the old out-of-bounds read at duration 0 and also stops a 100 us period over a 24 h run from asking
for gigabytes. At least one sample is guaranteed, so the statistics code can always index the array.

**173-175 Allocator tuning.** `M_MMAP_MAX = 0` keeps `malloc` on the main heap (`brk`);
`M_TRIM_THRESHOLD = -1` stops glibc returning memory to the OS, so the locked, prefaulted pages stay.

**177-178 Allocation.** `malloc` the array (8 bytes x samples; about 480 KB for 600 s at 10 ms,
4.8 MB at 1 ms). Failure exits **1**.

**180-186 Run the worker.** `pthread_create` returns an error *number* and does not set `errno`, so the
message uses `strerror(rc)`. `pthread_join` blocks; `main` does nothing during measurement.

**188 Report setup errors.** `rt_report_errs()` prints a pinning or FIFO failure and returns 1 (exit
**1**); an `mlockall` failure is only a warning and shows as `mlock=no`.

**190-198 CSV output.** Header `cycle,lateness_ns`, one line per cycle. It happens *before* the
statistics because `rt_stats_compute()` sorts the array in place and would destroy the time order.
`fclose` is checked because a delayed write error (disk full) surfaces there.

**200-208 Statistics.** `rt_stats_compute()` fills min, mean, p50, p99, p99.9 and max. The two
`printf`s print the configuration line (now including `period_us`) and the statistics in us
(`/1e3`), plus `missed`. With very few samples p99.9 and max coincide: a sample-size limit, not a bug.

---

# Part 2: `src/rt_common.h` / `src/rt_common.c` (shared with `scan.c`, `inversion.c`)

## Function and type reference

| Item | Where | Purpose | Inputs | Output |
|---|---|---|---|---|
| `struct rt_opts` | h:17 | Common settings | n/a | `fifo`, `prio`, `cpu` |
| `struct rt_errs` | h:24 | Saved `errno`s from setup | n/a | `aff`, `rt`, `lock` (0 = OK) |
| `struct rt_stats` | h:31 | Latency summary (ns) | n/a | min, max, p50, p99, p99.9, mean |
| `ts_ns` | h:37 | `timespec` to ns | `t` | `int64_t` ns |
| `ts_add_ns` | h:43 | Add ns to a `timespec`, normalized | `t` (in/out), `ns` >= 0 | none |
| `parse_long` | c:13 | Strict integer parse + range | `s`, `lo`, `hi`, `out` | 0 ok (sets `*out`), -1 error |
| `rt_parse_opt` | c:24 | Handle `--policy/--prio/--cpu` | `c`, `arg`, `o` | 1 handled, 0 not mine, -1 invalid |
| `prefault_stack` (static) | c:57 | Touch 512 KB of stack | none | none |
| `rt_setup` | c:63 | Pin, FIFO, `mlockall`, prefault | `o`, `e` (out) | 0 loop may run, -1 fatal |
| `rt_report_errs` | c:86 | Print saved setup errors | `o`, `e` | 1 fatal reported, 0 otherwise |
| `rt_mutex_init_pi` | c:101 | Create a priority-inheritance mutex | `m` | 0 or a `pthread` error number |
| `cmp64` (static) | c:114 | `qsort` comparator | two `const void *` | -1 / 0 / +1 |
| `rt_stats_compute` | c:120 | Summarize samples; **sorts in place** | `v`, `n` >= 1, `s` | none |

## Key points
- **`ts_ns` / `ts_add_ns`**: `tv_sec` is cast to `int64_t` *before* multiplying, so a 32-bit `time_t`
  cannot overflow; the add carries whole seconds so `tv_nsec` stays in `[0, 1e9)`, which is what lets the
  deadline advance by *exactly* one period with no rounding drift.
- **`parse_long`**: clears `errno`, calls `strtol`, and rejects a `strtol` error, an empty string,
  trailing characters and out-of-range values. On failure `*out` is untouched. It replaces the permissive
  `atoi`.
- **`rt_parse_opt`**: `--policy` must be exactly `fifo` or `other`; `--prio` must lie in the kernel's own
  `sched_get_priority_min/max(SCHED_FIFO)` range (normally 1..99); `--cpu` is -1 or
  `0 .. sysconf(_SC_NPROCESSORS_CONF) - 1`. It prints the error message itself.
- **`prefault_stack`**: `noinline`, with a `volatile` 512 KB array zeroed by `memset`. Writing every
  page maps it; with `mlockall(MCL_FUTURE)` active it stays resident. `noinline` and `volatile` make sure
  the writes really happen on this call's stack.
- **`rt_setup`** order: (1) `sched_setaffinity` if `cpu >= 0` (failure -> `e->aff`), (2)
  `sched_setscheduler(SCHED_FIFO)` if requested (failure -> `e->rt`), (3) `mlockall(MCL_CURRENT |
  MCL_FUTURE)` (failure -> `e->lock`, **not** fatal), (4) `prefault_stack()`. It clears `*e` first and
  prints nothing, so it is safe in a real-time thread. A pinning or FIFO failure is fatal so a run is
  never recorded under the wrong label.
- **`rt_report_errs`**: prints `aff` and `rt` failures (fatal, returns 1) and the `lock` warning
  (returns 0).
- **`rt_mutex_init_pi`**: `pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT)` then
  `pthread_mutex_init`. Every mutex shared with a real-time thread must be created this way, or a
  mid-priority thread can starve the holder (see `docs/priority-inversion.md`).
- **`rt_stats_compute`**: one pass for the mean, `qsort`, then index the sorted array: p50 = `[n/2]`,
  p99 = `[0.99 n]`, p99.9 = `[0.999 n]`. The sort destroys the original order; write any per-cycle output
  first.

## Design rules this code follows
| Rule | Where |
|---|---|
| Absolute-time sleep, advance by exactly one period | periodic.c 64-66, 71, 88 |
| No `printf` / `malloc` / file I/O in the loop | periodic.c 69-89 contain none |
| Preallocated, prefaulted result storage | periodic.c 177, 59 |
| `SCHED_FIFO` via `sched_setscheduler`, fail loudly | rt_common.c `rt_setup`, `rt_report_errs` |
| `mlockall(MCL_CURRENT \| MCL_FUTURE)` plus stack and heap prefault | rt_common.c `rt_setup`; periodic.c 59, 173-175 |
| Handle signal interruption | periodic.c 71-72 |
| Monotonic clock | periodic.c 65, 71, 73 |
| Validate input, fail with a clear message | `parse_long`, `rt_parse_opt`, periodic.c 131-171 |

## Remaining limitations
- A long stall still produces several large samples in the histogram (the catch-up cycles). That is
  deliberate: they are real late wakeups relative to the intended schedule. `missed` counts episodes;
  `scripts/outlier_report.py` folds catch-up cycles the same way.
- Sleep errors other than `EINTR` (impossible with valid arguments) would leave a sample that is not a
  true wakeup; they are not checked.
- The first `clock_gettime` touches the vDSO data page, which `mlockall` cannot pre-populate. It happens
  before the first cycle (line 65), so it is not in the data.
- Not a full real-time design: no `PREEMPT_RT`, the main thread stays at normal priority, and there are
  no locks in `periodic.c`. See `PLAYBOOK.md` for what the numbers do and do not mean.
