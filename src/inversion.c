/*
 * inversion.c - priority-inversion experiment.
 *
 * Three SCHED_FIFO threads share ONE CPU (inversion needs a shared core):
 *
 *   L  low    prio  10: takes the mutex at the start of each round and holds
 *                       it for --hold-ms of CPU time.
 *   H  high   prio  80: wakes --h-delay-ms into the round and needs the mutex.
 *   M  medium prio  50: wakes --m-delay-ms into the round and burns
 *                       --burn-ms of CPU time. It never touches the mutex.
 *
 * With a plain mutex (PTHREAD_PRIO_NONE) H blocks on L, but M outranks L, so M
 * runs for its whole burst while L (holding H's lock) is starved: H waits for
 * M, a thread that has nothing to do with H. That is priority inversion.
 *
 * With PTHREAD_PRIO_INHERIT, when H blocks the kernel boosts L to H's
 * priority, M can no longer preempt L, L finishes its critical section and
 * H gets the lock after roughly (hold - time already run) instead of after
 * M's whole burst.
 *
 * Timeline per round (defaults, times relative to the round start):
 *    0 ms  L locks
 *    2 ms  H wakes, blocks on the mutex
 *    4 ms  M wakes, wants 50 ms of CPU
 *   plain: L resumes only after M finishes -> H waits ~58 ms
 *   PI   : L is boosted, finishes at ~10 ms  -> H waits ~8 ms
 *
 * Usage:
 *   inversion --mode none|pi [--cpu N] [--rounds N] [--hold-ms N]
 *             [--h-delay-ms N] [--m-delay-ms N] [--burn-ms N] [--gap-ms N]
 *             [--trace-marker] [--out FILE.csv]
 *
 * --trace-marker writes markers to tracefs trace_marker ("inv: ...") so the
 * events can be located in a trace-cmd recording.
 *
 * SAFETY: M busy-loops at SCHED_FIFO 50 for --burn-ms per round on the chosen
 * CPU. Use an isolated or otherwise spare core, not the one running your
 * shell, and keep --burn-ms small. RT throttling (sched_rt_runtime_us) is a
 * second line of defence.
 *
 * Needs root (or CAP_SYS_NICE) for SCHED_FIFO. Exit: 0 ok, 1 failure, 2 usage.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "rt_common.h"

#define MS 1000000LL

static int  pi_mode;
static int  cpu = 3;
static long rounds = 10, hold_ms = 10, h_delay_ms = 2, m_delay_ms = 4;
static long burn_ms = 50, gap_ms = 200;
static int  prio_l = 10, prio_m = 50, prio_h = 80;
static const char *out_path;
static int  trace_fd = -1;

static pthread_mutex_t mu;
static int64_t base_ns;          /* common absolute start of round 0 */
static int64_t *h_wait_ns;       /* per-round time H spent waiting for the mutex */

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ts_ns(&t);
}

static int64_t thread_cpu_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return ts_ns(&t);
}

/* burn_cpu - spin until the calling thread has consumed @ns of CPU time.
 * Counts CPU time (not wall time), so being preempted does not shorten it. */
static void burn_cpu(int64_t ns)
{
    int64_t end = thread_cpu_ns() + ns;
    while (thread_cpu_ns() < end)
        ;
}

/* sleep_until - sleep to the absolute CLOCK_MONOTONIC time @abs_ns. */
static void sleep_until(int64_t abs_ns)
{
    struct timespec t = { abs_ns / NSEC_PER_SEC, abs_ns % NSEC_PER_SEC };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR)
        ;
}

/* mark - printf-style marker into the ftrace ring buffer (no-op when off). */
static void mark(const char *fmt, ...)
{
    if (trace_fd < 0)
        return;
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0 && write(trace_fd, buf, (size_t)n) < 0) { /* ignore */ }
}

/* thread_l - low-priority lock holder. @arg unused; returns NULL. */
static void *thread_l(void *arg)
{
    (void)arg;
    for (long r = 0; r < rounds; r++) {
        sleep_until(base_ns + r * gap_ms * MS);
        pthread_mutex_lock(&mu);
        mark("inv: L locked round=%ld", r);
        burn_cpu(hold_ms * MS);                  /* the critical section */
        mark("inv: L unlocking round=%ld", r);
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

/* thread_m - medium-priority CPU burner. @arg unused; returns NULL. */
static void *thread_m(void *arg)
{
    (void)arg;
    for (long r = 0; r < rounds; r++) {
        sleep_until(base_ns + r * gap_ms * MS + m_delay_ms * MS);
        mark("inv: M burning round=%ld", r);
        burn_cpu(burn_ms * MS);
        mark("inv: M done round=%ld", r);
    }
    return NULL;
}

/* thread_h - high-priority thread that needs the lock. Records, per round,
 * how long it waited for the mutex. @arg unused; returns NULL. */
static void *thread_h(void *arg)
{
    (void)arg;
    for (long r = 0; r < rounds; r++) {
        sleep_until(base_ns + r * gap_ms * MS + h_delay_ms * MS);
        mark("inv: H wants lock round=%ld", r);
        int64_t t0 = mono_ns();
        pthread_mutex_lock(&mu);
        int64_t t1 = mono_ns();
        mark("inv: H got lock round=%ld", r);
        pthread_mutex_unlock(&mu);
        h_wait_ns[r] = t1 - t0;
    }
    return NULL;
}

/* start - create one SCHED_FIFO thread pinned to @cpu with the given name.
 * Returns 0 on success, otherwise a pthread error number. */
static int start(pthread_t *t, void *(*fn)(void *), int prio, const char *name)
{
    pthread_attr_t a;
    struct sched_param sp = { .sched_priority = prio };
    cpu_set_t set;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    pthread_attr_setschedparam(&a, &sp);
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_attr_setaffinity_np(&a, sizeof set, &set);
    int rc = pthread_create(t, &a, fn, NULL);
    pthread_attr_destroy(&a);
    if (!rc)
        pthread_setname_np(*t, name);
    return rc;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s --mode none|pi [--cpu N] [--rounds N] [--hold-ms N] [--h-delay-ms N]\n"
            "          [--m-delay-ms N] [--burn-ms N] [--gap-ms N] [--trace-marker] [--out FILE]\n", p);
}

/*
 * main - run the experiment and print H's lock-wait per round.
 *
 * Validation: mode is required; h-delay < hold (L must still hold the lock
 * when H arrives); h-delay < m-delay; gap > hold + burn + delays (rounds must
 * not overlap); counts are range-checked.
 *
 * Returns: 0 on success, 1 on runtime failure, 2 on bad arguments.
 * Output:  one line per round "round,h_wait_us" (stdout or --out), then a
 *          summary line with mean and max wait in ms.
 */
int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "mode", required_argument, 0, 'm' }, { "cpu", required_argument, 0, 'c' },
        { "rounds", required_argument, 0, 'r' }, { "hold-ms", required_argument, 0, 'H' },
        { "h-delay-ms", required_argument, 0, 'h' }, { "m-delay-ms", required_argument, 0, 'd' },
        { "burn-ms", required_argument, 0, 'b' }, { "gap-ms", required_argument, 0, 'g' },
        { "trace-marker", no_argument, 0, 't' }, { "out", required_argument, 0, 'o' },
        { 0 }
    };
    int c, have_mode = 0;
    long v;
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'm':
            if (!strcmp(optarg, "pi")) pi_mode = 1;
            else if (!strcmp(optarg, "none")) pi_mode = 0;
            else { fprintf(stderr, "bad --mode '%s'\n", optarg); return 2; }
            have_mode = 1; break;
        case 'c': if (parse_long(optarg, 0, ncpu - 1, &v)) { fprintf(stderr, "bad --cpu\n"); return 2; } cpu = (int)v; break;
        case 'r': if (parse_long(optarg, 1, 10000, &rounds)) { fprintf(stderr, "bad --rounds\n"); return 2; } break;
        case 'H': if (parse_long(optarg, 1, 1000, &hold_ms)) { fprintf(stderr, "bad --hold-ms\n"); return 2; } break;
        case 'h': if (parse_long(optarg, 0, 1000, &h_delay_ms)) { fprintf(stderr, "bad --h-delay-ms\n"); return 2; } break;
        case 'd': if (parse_long(optarg, 0, 1000, &m_delay_ms)) { fprintf(stderr, "bad --m-delay-ms\n"); return 2; } break;
        case 'b': if (parse_long(optarg, 1, 500, &burn_ms)) { fprintf(stderr, "bad --burn-ms (max 500)\n"); return 2; } break;
        case 'g': if (parse_long(optarg, 1, 10000, &gap_ms)) { fprintf(stderr, "bad --gap-ms\n"); return 2; } break;
        case 't': trace_fd = -2; break;     /* opened below */
        case 'o': out_path = optarg; break;
        default: usage(argv[0]); return 2;
        }
    }
    if (!have_mode || optind != argc) { usage(argv[0]); return 2; }
    if (h_delay_ms >= hold_ms || h_delay_ms >= m_delay_ms) {
        fprintf(stderr, "need h-delay < hold and h-delay < m-delay so H blocks on L before M runs\n");
        return 2;
    }
    if (gap_ms <= hold_ms + burn_ms + m_delay_ms + 20) {
        fprintf(stderr, "--gap-ms must exceed hold + burn + m-delay + 20 so rounds do not overlap\n");
        return 2;
    }

    if (trace_fd == -2) {
        trace_fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY);
        if (trace_fd < 0)
            trace_fd = open("/sys/kernel/debug/tracing/trace_marker", O_WRONLY);
        if (trace_fd < 0)
            fprintf(stderr, "warning: cannot open trace_marker (%s); markers off\n", strerror(errno));
    }

    int rc;
    if (pi_mode) {
        rc = rt_mutex_init_pi(&mu);
    } else {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_NONE);
        rc = pthread_mutex_init(&mu, &a);
        pthread_mutexattr_destroy(&a);
    }
    if (rc) { fprintf(stderr, "mutex init: %s\n", strerror(rc)); return 1; }

    h_wait_ns = calloc((size_t)rounds, sizeof *h_wait_ns);
    if (!h_wait_ns) { perror("calloc"); return 1; }
    mlockall(MCL_CURRENT | MCL_FUTURE);

    base_ns = mono_ns() + 200 * MS;          /* let the threads start first */
    pthread_t tl, tm, th;
    if ((rc = start(&tl, thread_l, prio_l, "inv-L")) ||
        (rc = start(&tm, thread_m, prio_m, "inv-M")) ||
        (rc = start(&th, thread_h, prio_h, "inv-H"))) {
        fprintf(stderr, "pthread_create (needs root for SCHED_FIFO): %s\n", strerror(rc));
        return 1;
    }
    pthread_join(th, NULL);
    pthread_join(tm, NULL);
    pthread_join(tl, NULL);

    FILE *f = out_path ? fopen(out_path, "w") : stdout;
    if (!f) { perror("fopen"); return 1; }
    fputs("round,h_wait_us\n", f);
    int64_t sum = 0, max = 0;
    for (long r = 0; r < rounds; r++) {
        fprintf(f, "%ld,%.1f\n", r, h_wait_ns[r] / 1e3);
        sum += h_wait_ns[r];
        if (h_wait_ns[r] > max) max = h_wait_ns[r];
    }
    if (out_path && fclose(f) != 0) { perror("fclose"); return 1; }
    printf("mode=%s cpu=%d rounds=%ld hold=%ldms M-burn=%ldms: H lock wait mean=%.2f ms max=%.2f ms\n",
           pi_mode ? "PTHREAD_PRIO_INHERIT" : "PTHREAD_PRIO_NONE", cpu, rounds, hold_ms, burn_ms,
           sum / (double)rounds / 1e6, max / 1e6);
    return 0;
}
