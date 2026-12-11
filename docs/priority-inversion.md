# Priority-inversion experiment

`src/inversion.c`, recorded by `scripts/run_inversion.sh`. Raw data and the full per-round
timelines are in `results/inversion/`.

## Setup
Three `SCHED_FIFO` threads pinned to one CPU (core 3), one round every 200 ms:

| Thread | RT prio | Does |
|---|---:|---|
| L | 10 | locks the mutex at t=0 and holds it for 10 ms of CPU time |
| H | 80 | wakes at t=2 ms and needs the mutex |
| M | 50 | wakes at t=4 ms and burns 50 ms of CPU; never touches the mutex |

Kernel priorities in the traces are `99 - RT prio`: L=89, M=49, H=19 (lower number = higher priority).

## Result (3 rounds each; the numbers are stable to about 0.2 ms)

| Mutex protocol | H waits for the lock | Expected |
|---|---:|---|
| `PTHREAD_PRIO_NONE` | **58.3 ms** (max 58.4) | M's whole burst + the rest of L's section |
| `PTHREAD_PRIO_INHERIT` | **8.1 ms** (max 8.1) | only the rest of L's section |

H's wait is 7 times longer without inheritance, and it is caused by M, a thread that never
touches H's lock.

## Before: plain mutex (`results/inversion/plain.timeline`, round 0)

| t (ms) | Event |
|---:|---|
| 0.00 | L locks the mutex |
| 1.95 | H wakes, preempts L (`sched_switch L -> H`) |
| 1.96 | H calls `futex(FUTEX_WAIT)` (op `0x80`) and blocks. L is **still prio 89** |
| 1.97 | L resumes (only 2 ms of its 10 ms critical section done) |
| 3.95 | M wakes and **preempts L** (`sched_switch L -> M`): M outranks L |
| 3.95-54.3 | M burns CPU. L, which holds H's lock, cannot run. This is the inversion |
| 54.3 | M finishes; L runs again |
| 60.4 | L unlocks (`futex(FUTEX_WAKE)`, op `0x81`) |
| 60.38 | H gets the lock: **58.4 ms after it asked** |

## After: `PTHREAD_PRIO_INHERIT` (`results/inversion/pi.timeline`, round 0)

| t (ms) | Event |
|---:|---|
| 0.00 | L locks the mutex |
| 1.95 | H wakes, preempts L |
| 1.96 | H calls `futex(FUTEX_LOCK_PI)` (op `0x86`) |
| 1.96 | **`sched_pi_setprio`: L oldprio=89 newprio=19**. L now runs at H's priority |
| 1.97 | L resumes |
| 3.95 | M wakes (`sched_wakeup`) but there is **no `sched_switch` to M**: L outranks it now |
| 10.04 | L unlocks (`FUTEX_UNLOCK_PI`, op `0x87`); a second `sched_pi_setprio` drops L back to 89 |
| 10.04 | H gets the lock: **8.1 ms after it asked** |
| 10.05 | H releases the lock; M finally runs and burns its 50 ms |

## What to look for in a trace
- **The signature of the fix is the `sched_pi_setprio` event** (6 in the PI traces for 3 rounds: one boost and
  one un-boost per round; 0 in the plain traces).
- **The signature of the bug is a `sched_switch` from the lock holder to an unrelated thread while a
  higher-priority thread is blocked on the lock.**
- futex ops differ: plain `FUTEX_WAIT/WAKE` (`0x80`/`0x81`) vs PI `FUTEX_LOCK_PI/UNLOCK_PI` (`0x86`/`0x87`).

## Consequence for `scan.c`
Any mutex the scan thread shares with a non-real-time thread must be a PI mutex, or a mid-priority thread can
starve the lock holder and delay the scan cycle by its full run time. `scan.c` creates its parameter mutex with
`rt_mutex_init_pi()`. Even better is to share nothing: the log path uses the lock-free ring, which has no lock to invert.
Note that PI only helps for locks the kernel knows about; it does not help with spinlocks, with `SCHED_OTHER`
holders starved for other reasons, or with a holder that is blocked on something else.

## How this was recorded
This sandbox's `trace-cmd` cannot run (it needs to write `/proc/sys/kernel/ftrace_enabled`, which is refused here),
so these traces were taken through tracefs directly: the same events, with the trace limited to CPU 3 and the
`mono` clock. `scripts/run_inversion.sh` tries `trace-cmd` first and falls back automatically, so on your machine
you should get `plain.dat` and `pi.dat` as well, which open in KernelShark.

## Safety
M busy-loops at `SCHED_FIFO` 50 for 50 ms per round, so run it on a spare core and not the one running your shell.
Rounds are bounded (default 5); RT throttling (`sched_rt_runtime_us`) is a second line of defence.

## Reproduce
```bash
sudo scripts/run_inversion.sh --cpu 3 --rounds 5
```
