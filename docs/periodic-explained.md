# `src/periodic.c`: line-by-line explainer

Line numbers refer to `src/periodic.c` as committed. The source itself now carries a
documentation comment on every function (purpose, parameters, return value). This file
explains the same code in reading order and adds the reasoning.

The program runs one thread that wakes every 10 ms, records how late each wakeup was,
and prints statistics.

## Big picture
1. `main` parses and validates options, allocates the result array, starts one worker
   thread and waits for it.
2. The worker pins itself, optionally becomes `SCHED_FIFO`, locks and prefaults memory,
   then runs the timed loop.
3. After the loop, `main` reports setup errors, writes the CSV and prints a summary.

Everything that could cause a page fault, an unbounded system call, or heap activity
happens *before* the loop. Inside the loop there are only two clock reads, one sleep, an
array store and some arithmetic.

## Function reference

| Function | Lines | Purpose | Inputs | Output |
|---|---|---|---|---|
| `ts_ns` | 61-64 | Convert a `timespec` to nanoseconds | `t`: time (`tv_nsec` in `[0,1e9)`) | `int64_t` ns |
| `ts_add_ns` | 73-80 | Add ns to a `timespec`, keep it normalized | `t` (in/out), `ns` (>= 0) | none; result written through `t` |
| `prefault_stack` | 92-96 | Touch 512 KB of stack so it is resident | none | none |
| `worker` | 110-165 | Thread body: RT setup, then the timed loop | `arg` (unused) | `NULL`; results in globals `lateness[]`, `missed`, `aff_err`, `rt_err`, `lock_err` |
| `cmp64` | 174-178 | `qsort` comparator, ascending `int64_t` | two `const void *` | -1 / 0 / +1 |
| `parse_long` | 188-197 | Strict integer parse with range check | `s`, `lo`, `hi`, `out` | 0 on success (sets `*out`), -1 on error |
| `usage` | 205-210 | Print the command-line synopsis | `prog` (argv[0]) | none (writes to stderr) |
| `main` | 227-337 | Validate options, run, report | `argc`, `argv` | exit status 0 / 1 / 2; stdout summary; optional CSV |

Exit status: **0** success; **1** runtime failure (allocation, thread creation, CPU pinning,
`SCHED_FIFO`, file output); **2** invalid command line.

---

## Lines 1-34: header, includes, constants
- **1-16** File header: what the program does, usage and exit codes.
- **17** `_GNU_SOURCE` must precede every include. It exposes Linux extensions such as
  `sched_setaffinity`, `CPU_SET` and the `mallopt` constants.
- **18-30** Includes: `errno`/`EINTR`; `getopt_long`; `mallopt`; `pthread_*`; `sched_*`;
  `int64_t`; stdio, stdlib and string functions; `mlockall`; `clock_*`; `sysconf`.
- **31** `NSEC_PER_SEC` has an `LL` suffix so it is 64-bit and `tv_sec * NSEC_PER_SEC`
  cannot overflow.
- **32** `PERIOD_NS`: 10 ms in ns, the only place the period is defined.
- **33** `STACK_PREFAULT`: 512 KB of stack to touch up front, far more than the loop uses.
- **34** `MAX_DURATION_S`: 24 h cap, so `nsamples` and the allocation stay sane
  (8.64 M samples, about 69 MB).

## Lines 36-52: configuration and shared state
- **37-43** `struct cfg`: policy flag, RT priority, CPU to pin to (`-1` = none), run length in
  seconds, optional CSV path.
- **45** Global instance, defaults: FIFO, priority 80, no pinning, 600 s, no output.
- **49** `lateness`: result array, written only by the worker.
- **50** `nsamples`: number of cycles.
- **51** `missed`: number of distinct overrun *episodes* (see the loop, below).
- **52** `aff_err`, `rt_err`, `lock_err`: saved `errno` values (0 = OK). The worker never
  prints; `main` reports them after the join.

These are plain variables. That is safe because the worker writes them and `main` reads them
only after `pthread_join`, which is a synchronization point.

## Lines 54-80: time helpers
- **`ts_ns` (61-64)**: casts `tv_sec` to `int64_t` *before* multiplying, so a 32-bit `time_t`
  cannot overflow, then adds `tv_nsec`.
- **`ts_add_ns` (73-80)**: adds `ns` to `tv_nsec`, then carries whole seconds so `tv_nsec` stays
  in `[0, 1e9)`. For a 10 ms step the `while` runs at most once. This is what lets the
  deadline advance by *exactly* one period with no rounding drift.

## Lines 82-96: `prefault_stack`
A 512 KB `volatile` local array is zeroed with `memset`. Writing every page makes the kernel map
real memory for it; with `mlockall(MCL_FUTURE)` active those pages stay resident, so the loop
cannot take a stack page fault. `volatile` stops the compiler from removing the dead array.

## Lines 98-165: `worker`, the real-time thread

**110-113** Entry; `(void)arg` silences the unused-parameter warning.

**115-121 CPU pinning.** With `--cpu N`, build a one-CPU mask and call `sched_setaffinity(0, ...)`
(`0` = calling thread). Pinning removes migration as a jitter source and, in the loaded test,
makes the thread compete with the load on its own core. **A failure is now recorded in
`aff_err`**, not ignored, so an unpinned run can't be mistaken for a pinned one.

**123-126 Real-time policy.** For FIFO, call `sched_setscheduler(0, SCHED_FIFO, &sp)` (line 124).
On failure (typically `EPERM`) the error goes to `rt_err`. `SCHED_OTHER` is the default, so
nothing is called for it.

**128-130 Memory locking.** `mlockall(MCL_CURRENT | MCL_FUTURE)` pins current and future pages in
RAM. A failure is recorded in `lock_err` and becomes a warning, not an abort. Then
`prefault_stack()` runs.

**132-133 Heap prefault.** `memset` over the result array maps and (because of `mlockall`) locks
every page, so the first write to each page in the loop can't page-fault in the measured path.

**135-136** If pinning or FIFO failed, return before the loop so no mislabelled data is produced.

**138-140 Initial deadline.** `next` is read once from `CLOCK_MONOTONIC` (unaffected by wall-clock
or NTP steps) and advanced by one period. This is the *only* time the schedule derives from
the current time; after this `next` moves only by `+PERIOD_NS`.

**142** `in_overrun` flag: true while inside a stall that has already been counted.

**143 Loop.** Exactly `nsamples` iterations: deterministic run length, no array overflow.

**145-146 The sleep.** `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)` sleeps
until the absolute time `next` (the remaining-time argument is unused with `TIMER_ABSTIME`).
The `while (... == EINTR)` retries after a signal; because the target is absolute, retrying
with the same `next` is exact. If `next` is already in the past the call returns at once, so a
late cycle is followed by catch-up cycles instead of a shifted schedule. (The old unused
variable `r` has been removed.)

**147 Timestamp.** Read the clock immediately after waking: the "actual" wake time. The call
itself costs about 100 ns, a small constant included in every sample.

**149-150 Lateness.** `late = now - next`, actual minus intended, in ns; stored by index in
preallocated, locked memory.

**152-160 Overrun counting (fixed).** A cycle that wakes at least one full period late is an
overrun. After a long stall the following catch-up cycles are *also* late (their deadlines are
all in the past), so counting every late cycle inflated `missed`. Now:
- first late cycle of an episode: `missed++` and `in_overrun = 1`;
- later late cycles in the same run of lateness: not counted;
- a cycle with `late < PERIOD_NS`: `in_overrun = 0`, ready to count the next episode.

So `missed` is the number of distinct stalls. Test: two SIGSTOP/SIGCONT freezes of 150 ms and
80 ms produced 21 cycles with lateness over one period but `missed=2`.

**162 Advance the deadline.** `ts_add_ns(&next, PERIOD_NS)` adds exactly one period to the
*previous deadline*, never `now + period`. Using `now` would bake each wakeup's lateness into the
next deadline, the errors would accumulate, and the average period would exceed 10 ms. Advancing
from `next` keeps the long-term rate exact, and a late wake only affects its own cycle.

**164** Return `NULL`; the thread result is unused.

## Lines 167-178: `cmp64`
`qsort` comparator. Casts both `const void *` to `int64_t` and returns `(x > y) - (x < y)`,
i.e. -1/0/+1. It avoids `x - y`, which can overflow.

## Lines 180-210: `parse_long` and `usage`
- **`parse_long` (188-197)**: clears `errno`, calls `strtol` base 10, and rejects an error from
  `strtol`, an empty string (`end == s`), trailing characters (`*end != '\0'`) and out-of-range
  values. On success it writes `*out` and returns 0; otherwise -1 and `*out` is untouched.
  This replaces the permissive `atoi`/`atol` of the first version.
- **`usage` (205-210)**: prints the synopsis to stderr.

## Lines 212-337: `main`

**229-236 Option table.** `getopt_long` maps `--policy`, `--prio`, `--cpu`, `--duration`, `--out`
to codes `p r c d o`. The all-zero entry ends the table.

**237-277 Parsing and validation (new).** The short-option string is empty, so only long options
exist.
- `--policy`: must be exactly `fifo` or `other`; anything else is an error (previously any
  non-`fifo` value silently meant `SCHED_OTHER`).
- `--prio`: must be within `sched_get_priority_min/max(SCHED_FIFO)`, normally 1..99, so the
  limits come from the kernel and not a hard-coded guess.
- `--cpu`: `-1` (no pinning) or `0 .. sysconf(_SC_NPROCESSORS_CONF) - 1`.
- `--duration`: 1..`MAX_DURATION_S`. This closes the old hole where `--duration 0` made
  `nsamples` 0 and `lateness[0]` was read out of bounds. A valid duration gives at least 100
  samples, so the statistics code can always index the array.
- `--out`: just stores the path.
- Any bad value prints a message plus usage and returns **2**.

**279-284 Positional arguments.** If `optind != argc` there is a stray argument (for example a
typo missing `--`); it is reported and the program exits **2**.

**285-287 Allocator tuning.** `M_MMAP_MAX = 0` makes `malloc` use the main heap (`brk`) and not
separate `mmap` regions; `M_TRIM_THRESHOLD = -1` stops glibc from returning memory to the OS.
The locked, prefaulted pages therefore stay put.

**289-291 Allocation.** `nsamples = duration * 1e9 / PERIOD_NS`; 600 s gives 60,000. The array
(about 480 KB) is allocated before the thread starts, so the pointer is stable and visible to the
worker. `malloc` failure exits **1**.

**293-299 Run the worker.** `pthread_create` returns an error *number* and does not set `errno`,
so the old `perror` call would have printed a misleading message. It now uses
`strerror(rc)`. `pthread_join` blocks until the loop ends; `main` does nothing during measurement.

**301-310 Report setup errors.** Pinning failure and FIFO failure each print their `strerror` and
exit **1**. An `mlockall` failure is only a warning, and the summary shows `mlock=no`.

**312-319 CSV output** (with `--out`). Header `cycle,lateness_ns`, then one line per cycle
(`%zu` for `size_t`, `%lld` with a cast for `int64_t`). The write happens *before* sorting, so
cycle order is preserved for time-series analysis. `fclose` is now checked, because a delayed
write error (disk full) surfaces there and would otherwise be lost.

**321-327 Summary pass.** One linear pass for min, max and a `double` running sum.

**328 Sort.** `qsort` destroys the order, so it comes last; percentiles read straight from the
sorted array.

**329-331** Configuration line: policy, priority, cpu, samples, `mlock=yes/no`.

**332-335** Statistics in µs (`/1e3`): min, mean, p50 (`[n/2]`), p99 (`[0.99n]`), p99.9
(`[0.999n]`), max, and `missed`. With very few samples p99.9 and max coincide; that is a
sample-size limit, not a bug.

**336** Return 0.

---

## Design rules this code follows
| Rule | Where |
|---|---|
| Absolute-time sleep, advance by exactly one period | 138-140, 145, 162 |
| No `printf` / `malloc` / file I/O in the loop | 143-163 contain none |
| Preallocated, prefaulted result storage | 290, 133 |
| `SCHED_FIFO` via `sched_setscheduler`, fail loudly | 123-126, 135-136, 305-308 |
| `mlockall(MCL_CURRENT \| MCL_FUTURE)` plus stack and heap prefault | 128-133, 92-96, 286-287 |
| Handle signal interruption | 145-146 |
| Monotonic clock | 139, 145, 147 |
| Validate input, fail with a clear message | 237-284 |

## Remaining limitations
- **Single-sample exposure to stalls:** `missed` counts episodes, but a long stall still
  produces several large samples in the histogram (the catch-up cycles). That is deliberate: they
  are real late wakeups relative to the intended schedule.
- **Sleep errors other than `EINTR`** (impossible with these valid arguments) would leave a sample
  that isn't a true wakeup. They are not checked.
- **Pinning succeeds only for a CPU the process is allowed to use.** In a cgroup or `taskset`
  restricted environment the CPU may be valid for `sysconf` but not permitted, and then
  `sched_setaffinity` fails; this is now reported as exit 1.
- **Not a full RT design:** no `PREEMPT_RT`, the main thread stays at normal priority, and there
  are no locks, so priority inheritance isn't exercised. See `PLAYBOOK.md` for what the numbers do
  and do not mean.
