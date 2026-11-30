# `src/periodic.c`: line-by-line explainer

Line numbers refer to `src/periodic.c` as committed. The program runs one thread
that wakes every 10 ms, records how late each wakeup was, and prints statistics.

## Big picture
1. `main` parses options, allocates the result array, starts one worker thread, waits for it.
2. The worker pins itself, optionally becomes `SCHED_FIFO`, locks and prefaults memory,
   then runs the timed loop.
3. After the loop, `main` writes the CSV and prints a summary.

Everything that could cause a page fault, a system call with unbounded cost, or
heap activity happens *before* the loop. Inside the loop there are only two clock
reads, one sleep, an array store and some arithmetic.

---

## Lines 1-14: headers and feature macro
| Line | What it does |
|---|---|
| 1 | Header comment. |
| 2 | `_GNU_SOURCE` must come before any include. It exposes Linux extensions: `sched_setaffinity`, `CPU_SET`, `SCHED_FIFO` details, `mallopt` constants. |
| 3 | `errno` and `EINTR`. |
| 4 | `getopt_long` for `--policy` style options. |
| 5 | `mallopt` and `M_MMAP_MAX`, `M_TRIM_THRESHOLD`. |
| 6 | `pthread_create`, `pthread_join`. |
| 7 | `sched_setscheduler`, `sched_setaffinity`, `struct sched_param`. |
| 8 | `int64_t`: fixed-width so nanosecond math never overflows (a 32-bit `long` overflows at ~2.1 s of ns). |
| 9-11 | `printf`/`fopen`, `malloc`/`qsort`/`atoi`, `memset`/`strcmp`/`strerror`. |
| 12 | `mlockall` and `MCL_*`. |
| 13 | `clock_nanosleep`, `clock_gettime`, `struct timespec`. |
| 14 | Standard POSIX declarations (unused functionality kept for portability; harmless). |

## Lines 16-18: constants
- **16** `NSEC_PER_SEC`: `LL` suffix makes it 64-bit so `tv_sec * NSEC_PER_SEC` doesn't overflow.
- **17** `PERIOD_NS`: 10 ms in ns. The only place the period is defined.
- **18** `STACK_PREFAULT`: 512 KB of stack to touch up front, much more than the loop needs, so
  the loop never grows the stack.

## Lines 20-28: configuration
- **20-26** `struct cfg`: policy flag (`fifo`), RT priority, CPU to pin to (`-1` means don't pin),
  run length in seconds, and an optional output path.
- **28** Global instance with defaults: FIFO, priority 80, no pinning, 600 s (10 min), no output file.
  Globals are used so the worker thread can read them without passing arguments.

## Lines 30-33: shared state
- **30** `lateness`: pointer to the result array. Allocated in `main`, written only by the worker.
- **31** `nsamples`: number of cycles (`duration / period`).
- **32** `missed`: counts cycles whose wakeup was at least one whole period late.
- **33** `rt_err`, `lock_err`: the worker can't safely `printf` or exit, so it stores `errno` here
  and `main` reports it after `pthread_join`. `0` means success.

These are plain (non-atomic) variables. That is correct because the worker writes them and
`main` reads them only after `pthread_join`, which is a synchronization point.

## Lines 35-47: time helpers
- **35-38** `ts_ns`: converts a `timespec` to a single `int64_t` of nanoseconds. Casting
  `tv_sec` to `int64_t` *before* multiplying prevents overflow on 32-bit `time_t`.
- **40-47** `ts_add_ns`: adds `ns` to a `timespec` and normalizes. `tv_nsec` must stay in
  `[0, 1e9)`, so the `while` carries whole seconds. For a 10 ms step it runs at most once.
  This is how the deadline advances by *exactly* one period with no rounding drift.

## Lines 49-53: `prefault_stack`
- **51** Declares a 512 KB array on the stack. `volatile` stops the compiler from deleting it.
- **52** `memset` writes every page, forcing the kernel to map real memory for each one.
  After `mlockall(MCL_FUTURE)` those pages stay resident, so no page fault can hit the loop.
  (The cast drops `volatile` for `memset`; `volatile` is still enough to keep the array alive.)

## Lines 55-100: `worker`: the real-time thread

**55-57** Thread entry. `(void)arg` silences the unused-parameter warning.

**59-64 CPU pinning.** If `--cpu N` was given, build a one-CPU mask and call
`sched_setaffinity(0, ...)` (`0` = calling thread). Pinning removes migration as a source of
jitter and, in the loaded test, makes the thread compete with the load on its own core.
The return value is ignored: if pinning fails the test still runs, just unpinned.

**66-70 Real-time policy.** For FIFO, build a `sched_param` with the priority and call
`sched_setscheduler(0, SCHED_FIFO, &sp)`. On failure (typically `EPERM`), the error is saved in
`rt_err` instead of silently continuing as `SCHED_OTHER`. `SCHED_OTHER` is simply the thread's
default policy, so nothing is called for it.

**72-74 Memory locking.** `mlockall(MCL_CURRENT | MCL_FUTURE)` pins all current and future pages
in RAM so they can't be swapped out or reclaimed. A failure is recorded as `lock_err` (and later
a warning) but doesn't abort. `prefault_stack()` then touches the stack.

The thread calls these *inside* the worker, after pinning and FIFO, so they apply to the
process. `MCL_CURRENT` covers memory mapped so far, including the `malloc`ed array and this
thread's stack.

**76-77 Heap prefault.** `memset` over the whole result array touches every page, so each is
mapped and, because of `mlockall`, locked. Without this the first write to each new page in the
loop would page-fault, adding microseconds to lateness at the exact moment being measured.

**79-80** If FIFO failed, return before the loop so the process doesn't pollute the data with a
non-FIFO run labelled FIFO. `main` prints the error and exits non-zero.

**82-84 Initial deadline.** `next` is read once from `CLOCK_MONOTONIC` (immune to wall-clock
jumps and NTP steps), and advanced by one period. This is the *only* time `next` derives from
the current time. From here it moves only by `+PERIOD_NS`.

**86 Loop.** Exactly `nsamples` iterations, so the run length is deterministic and the
array can't overflow.

**87-89 The sleep.**
- `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)` sleeps until the absolute time
  `next`. With `TIMER_ABSTIME` the last argument (remaining time) is unused, hence `NULL`.
- The `while ... == EINTR` retries if a signal interrupts the sleep. Because the target is
  absolute, retrying with the same `next` resumes correctly. No time is lost or double-counted.
- The empty body `;` on line 89 is intentional.
- If `next` is already in the past, the call returns immediately. A late cycle is therefore
  followed by quick catch-up cycles rather than a shifted schedule.

**90 Timestamp.** Read the clock immediately after waking. This is the "actual" wake time.
The `clock_gettime` itself costs about 100 ns, a small constant included in every sample.

**92-93 Lateness.** `late = now - next` is actual minus intended, in ns. Stored by index, so
the storage is a single write to preallocated, locked memory.

**94-95 Overrun counter.** If a wakeup was a full period or more late, count it. This flags
deadline misses (a whole cycle's worth of delay), not merely jitter.

**97 Advance the deadline.** `ts_add_ns(&next, PERIOD_NS)`: add exactly one period to the
*previous deadline*. This is the central rule from the task: it never uses `now + period`.
Using `now` would bake each wakeup's lateness into the next deadline, so errors accumulate and
the average period becomes longer than 10 ms. Advancing from `next` keeps long-term frequency
exact; a late wake only affects its own cycle.

**99** Return NULL (the `void *` result is unused).

## Lines 102-106: `cmp64`
Comparator for `qsort`. Casts both `const void *` to `int64_t`. `(x > y) - (x < y)` yields
`-1/0/+1` without the overflow risk of returning `x - y`.

## Lines 108-176: `main`

**108** Standard `argc/argv`.

**110-117 Option table.** `getopt_long` maps `--policy`, `--prio`, `--cpu`, `--duration`, `--out`
to single-character codes. Each takes an argument. The all-zero element ends the table.

**118-130 Parsing loop.** The short-option string is `""` (only long options).
- `p`: `cfg.fifo = (strcmp(optarg, "fifo") == 0)`. Anything other than `fifo` means `SCHED_OTHER`.
- `r`, `c`: `atoi` for priority and CPU. `d`: `atol` for seconds. `o`: store the path pointer.
- Default branch (unknown option) prints usage and returns 2.
`atoi` doesn't detect bad input; fine for a controlled test tool.

**132-134 Allocator tuning.** `M_MMAP_MAX = 0` makes `malloc` use the main heap (`brk`) instead of
separate `mmap` regions. `M_TRIM_THRESHOLD = -1` stops glibc from returning memory to the OS.
Together they keep the heap stable so the locked, prefaulted pages stay put.

**136 Sample count.** `duration * 1e9 / 10e6` cycles; 600 s gives 60,000.

**137-138 Allocate.** `malloc(nsamples * sizeof *lateness)`: about 480 KB for the 10-minute run.
Done before the thread starts so the pointer is stable and visible to the worker.

**140-142 Run the worker.** Create the thread, check for failure, then `pthread_join` blocks until
the loop ends. `main` does nothing during measurement, so it can't add interference.

**144-147** If FIFO setup failed in the worker, print the reason (`strerror`) and exit 1.
**148-149** If only `mlockall` failed, warn and continue. The summary line then reports `mlock=no`.

**151-158 CSV output** (when `--out` is given). Header `cycle,lateness_ns`, then one line per
cycle. `%zu` is for `size_t`, `%lld` with a `long long` cast for `int64_t`, which is portable.
The write happens *before* sorting so cycle order is preserved, which matters for time-series
analysis.

**160-166 Summary pass.** Track min, max and a running sum in `double`. One linear pass over
60,000 elements; this is after the measurement, so cost doesn't matter.

**167 Sort.** `qsort` destroys the array order, so it's done last. Percentiles read straight from
sorted positions.

**168-170** Print the configuration line: policy, priority, cpu, sample count, and whether
`mlockall` succeeded.

**171-174** Print the statistics in µs (`/1e3`):
- `min`, `max`, `mean = sum / nsamples`;
- `p50 = sorted[n/2]`, `p99 = sorted[0.99n]`, `p99.9 = sorted[0.999n]`;
- `missed` from the worker.
With very few samples (e.g. 500), p99.9 and max coincide; that is a limitation of the sample
size, not a bug.

**175-176** Return 0.

---

## Design rules this code follows (checklist)
| Rule | Where |
|---|---|
| Absolute-time sleep, advance by exactly one period | 82-84, 88, 97 |
| No `printf` / `malloc` / file I/O in the loop | 86-98 contain none |
| Preallocated, prefaulted result storage | 137, 77 |
| `SCHED_FIFO` via `sched_setscheduler`, fail loudly | 66-70, 79-80, 144-147 |
| `mlockall(MCL_CURRENT \| MCL_FUTURE)` and stack/heap prefault | 72-77, 49-53, 133-134 |
| Handle signal interruption | 88-89 |
| Monotonic clock, immune to wall-clock changes | 83, 88, 90 |

## Known limitations and sharp edges
- **Zero samples:** `--duration 0` makes `nsamples` 0, and line 160 reads `lateness[0]`, which is
  out of bounds. Not guarded since the tool is only meant for positive durations.
- **No input validation:** negative `--cpu` disables pinning, an invalid CPU makes
  `sched_setaffinity` fail silently, and an out-of-range `--prio` produces an `rt_err`.
- **Sleep return value `r`:** it only drives the retry loop. Errors other than `EINTR`
  (which shouldn't occur with valid arguments) would leave a sample that isn't a true wakeup.
- **Overrun accounting:** after a long stall the following catch-up cycles also show large
  lateness (the deadlines are all in the past), so one real stall can raise `missed` several times.
- **Pinning is best effort** and silent; check the printed `cpu=` is what you intended and that
  the load test is really using that core.
- **Not a full RT design:** there is no `PREEMPT_RT`, no priority inheritance concerns (no locks
  here), and the main thread stays at normal priority. See `PLAYBOOK.md` for what the numbers do
  and do not tell you.
