/*
 * periodic.c - 10 ms periodic thread with absolute-time sleep and wakeup
 *              lateness measurement.
 *
 * A single worker thread sleeps with clock_nanosleep(CLOCK_MONOTONIC,
 * TIMER_ABSTIME) and advances its deadline by exactly one period per cycle
 * (never now + period). Each cycle's lateness (actual wake time minus
 * intended wake time) is stored in a preallocated, prefaulted array.
 * Nothing in the timed loop calls printf, malloc or any other I/O.
 *
 * Usage:
 *   periodic [--policy other|fifo] [--prio 1..99] [--cpu N]
 *            [--duration SECONDS] [--out FILE.csv]
 *
 * Exit status: 0 success, 1 runtime failure, 2 bad command line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NSEC_PER_SEC   1000000000LL
#define PERIOD_NS      10000000LL        /* 10 ms */
#define STACK_PREFAULT (512 * 1024)      /* stack bytes touched before the loop */
#define MAX_DURATION_S 86400L            /* 24 h cap: 8.64M samples, ~69 MB */

/* Run configuration, filled in by main() from the command line. */
struct cfg {
    int fifo;          /* 1 = SCHED_FIFO, 0 = SCHED_OTHER */
    int prio;          /* SCHED_FIFO priority (ignored for SCHED_OTHER) */
    int cpu;           /* CPU to pin the worker to; -1 = no pinning */
    long duration_s;   /* run length in seconds */
    const char *out;   /* CSV output path, or NULL for none */
};

static struct cfg cfg = { 1, 80, -1, 600, NULL };

/* State shared between main() and the worker. The worker writes these and
 * main() reads them only after pthread_join(), so no locking is needed. */
static int64_t *lateness;       /* nsamples entries, preallocated + prefaulted */
static size_t   nsamples;       /* number of cycles = duration / period */
static long     missed;         /* number of distinct overrun episodes */
static int      aff_err, rt_err, lock_err;   /* saved errno values; 0 = OK */

/*
 * ts_ns - convert a timespec to nanoseconds.
 *
 * @t:      time to convert (tv_nsec expected in [0, 1e9)).
 * Returns: t expressed in nanoseconds as int64_t. The 64-bit cast happens
 *          before the multiply so a 32-bit time_t cannot overflow.
 */
static inline int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * NSEC_PER_SEC + t->tv_nsec;
}

/*
 * ts_add_ns - add a (non-negative) number of nanoseconds to a timespec.
 *
 * @t:      in/out. Time to advance; left normalized with tv_nsec in [0, 1e9).
 * @ns:     amount to add, in nanoseconds (>= 0).
 * Returns: nothing; the result is written through @t.
 */
static inline void ts_add_ns(struct timespec *t, int64_t ns)
{
    t->tv_nsec += ns;
    while (t->tv_nsec >= NSEC_PER_SEC) {
        t->tv_nsec -= NSEC_PER_SEC;
        t->tv_sec++;
    }
}

/*
 * prefault_stack - force STACK_PREFAULT bytes of stack to be mapped.
 *
 * Writes every page of a large local array so the pages are resident (and,
 * once mlockall(MCL_FUTURE) is active, locked) before the timed loop runs,
 * so the loop cannot take a stack page fault.
 *
 * Parameters: none.
 * Returns:    nothing.
 */
static void prefault_stack(void)
{
    volatile unsigned char buf[STACK_PREFAULT];
    memset((void *)buf, 0, sizeof buf);
}

/*
 * worker - thread body: set up real-time state, then run the timed loop.
 *
 * Setup order: pin to a CPU, switch to SCHED_FIFO, mlockall, prefault the
 * stack and the result array. Any failure is stored in aff_err / rt_err /
 * lock_err (the worker never prints) and, for aff_err and rt_err, the
 * thread returns before the loop so a mislabelled run cannot produce data.
 *
 * @arg:    unused (NULL).
 * Returns: NULL always. Results are delivered through the globals
 *          lateness[], missed, aff_err, rt_err and lock_err.
 */
static void *worker(void *arg)
{
    (void)arg;

    if (cfg.cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cfg.cpu, &set);
        if (sched_setaffinity(0, sizeof set, &set) != 0)
            aff_err = errno;
    }

    if (cfg.fifo) {
        struct sched_param sp = { .sched_priority = cfg.prio };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
            rt_err = errno;
    }

    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        lock_err = errno;
    prefault_stack();

    /* Prefault the heap-allocated result array after locking. */
    memset(lateness, 0, nsamples * sizeof *lateness);

    if (aff_err || rt_err)
        return NULL;

    struct timespec next, now;
    clock_gettime(CLOCK_MONOTONIC, &next);   /* only read of "now" for the schedule */
    ts_add_ns(&next, PERIOD_NS);

    int in_overrun = 0;   /* inside a stall that has already been counted */
    for (size_t i = 0; i < nsamples; i++) {
        /* Sleep until the absolute deadline; retry the same deadline on EINTR. */
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
            ;
        clock_gettime(CLOCK_MONOTONIC, &now);

        int64_t late = ts_ns(&now) - ts_ns(&next);   /* actual - intended */
        lateness[i] = late;

        /* Count each stall once: the catch-up cycles that follow a long stall
         * are also >= 1 period late but belong to the same episode. */
        if (late >= PERIOD_NS) {
            if (!in_overrun)
                missed++;
            in_overrun = 1;
        } else {
            in_overrun = 0;
        }

        ts_add_ns(&next, PERIOD_NS);   /* exactly one period, never now+period */
    }
    return NULL;
}

/*
 * cmp64 - qsort comparator for int64_t values (ascending).
 *
 * @a, @b:  pointers to the two int64_t elements to compare.
 * Returns: -1, 0 or +1. Uses comparisons rather than subtraction so extreme
 *          values cannot overflow.
 */
static int cmp64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/*
 * parse_long - strictly parse a base-10 integer command-line argument.
 *
 * @s:      the string to parse (rejects empty strings and trailing junk).
 * @lo,@hi: inclusive allowed range.
 * @out:    out parameter; set only on success.
 * Returns: 0 on success, -1 on a syntax or range error.
 */
static int parse_long(const char *s, long lo, long hi, long *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

/*
 * usage - print the command-line synopsis to stderr.
 *
 * @prog:   program name (argv[0]).
 * Returns: nothing.
 */
static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [--policy other|fifo] [--prio N] [--cpu N] "
            "[--duration S] [--out FILE]\n", prog);
}

/*
 * main - parse and validate options, run the worker, report results.
 *
 * Validation: policy must be "other" or "fifo"; prio must lie in the
 * kernel's SCHED_FIFO range (normally 1..99); cpu must be -1 or a configured
 * CPU index; duration must be 1..MAX_DURATION_S; no stray positional args.
 *
 * @argc, @argv: standard command-line arguments.
 * Returns:      0 on success;
 *               1 if allocation, thread creation, CPU pinning,
 *                 SCHED_FIFO or file output fails;
 *               2 on invalid command-line arguments.
 * Output:       stdout: a configuration line and a statistics line (us);
 *               --out FILE: CSV "cycle,lateness_ns" in cycle order.
 */
int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "policy",   required_argument, 0, 'p' },
        { "prio",     required_argument, 0, 'r' },
        { "cpu",      required_argument, 0, 'c' },
        { "duration", required_argument, 0, 'd' },
        { "out",      required_argument, 0, 'o' },
        { 0 }
    };
    int c;
    long v;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'p':
            if (strcmp(optarg, "fifo") == 0)       cfg.fifo = 1;
            else if (strcmp(optarg, "other") == 0) cfg.fifo = 0;
            else { fprintf(stderr, "bad --policy '%s'\n", optarg); usage(argv[0]); return 2; }
            break;
        case 'r': {
            int lo = sched_get_priority_min(SCHED_FIFO);
            int hi = sched_get_priority_max(SCHED_FIFO);
            if (parse_long(optarg, lo, hi, &v)) {
                fprintf(stderr, "bad --prio '%s' (allowed %d..%d)\n", optarg, lo, hi);
                return 2;
            }
            cfg.prio = (int)v;
            break;
        }
        case 'c': {
            long ncpu = sysconf(_SC_NPROCESSORS_CONF);
            if (parse_long(optarg, -1, ncpu - 1, &v)) {
                fprintf(stderr, "bad --cpu '%s' (allowed -1..%ld)\n", optarg, ncpu - 1);
                return 2;
            }
            cfg.cpu = (int)v;
            break;
        }
        case 'd':
            if (parse_long(optarg, 1, MAX_DURATION_S, &v)) {
                fprintf(stderr, "bad --duration '%s' (allowed 1..%ld seconds)\n",
                        optarg, MAX_DURATION_S);
                return 2;
            }
            cfg.duration_s = v;
            break;
        case 'o': cfg.out = optarg; break;
        default:
            usage(argv[0]);
            return 2;
        }
    }
    if (optind != argc) {
        fprintf(stderr, "unexpected argument '%s'\n", argv[optind]);
        usage(argv[0]);
        return 2;
    }

    /* Keep glibc from trimming/unmapping memory behind our back. */
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TRIM_THRESHOLD, -1);

    nsamples = (size_t)(cfg.duration_s * NSEC_PER_SEC / PERIOD_NS);   /* >= 100 */
    lateness = malloc(nsamples * sizeof *lateness);
    if (!lateness) { perror("malloc"); return 1; }

    pthread_t th;
    int rc = pthread_create(&th, NULL, worker, NULL);
    if (rc) {   /* pthread_create returns the error number; it does not set errno */
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        return 1;
    }
    pthread_join(th, NULL);

    if (aff_err) {
        fprintf(stderr, "sched_setaffinity(cpu %d) failed: %s\n", cfg.cpu, strerror(aff_err));
        return 1;
    }
    if (rt_err) {
        fprintf(stderr, "sched_setscheduler(SCHED_FIFO, %d) failed: %s\n", cfg.prio, strerror(rt_err));
        return 1;
    }
    if (lock_err)
        fprintf(stderr, "warning: mlockall failed: %s\n", strerror(lock_err));

    if (cfg.out) {
        FILE *f = fopen(cfg.out, "w");
        if (!f) { perror("fopen"); return 1; }
        fputs("cycle,lateness_ns\n", f);
        for (size_t i = 0; i < nsamples; i++)
            fprintf(f, "%zu,%lld\n", i, (long long)lateness[i]);
        if (fclose(f) != 0) { perror("fclose"); return 1; }
    }

    int64_t min = lateness[0], max = lateness[0];
    double sum = 0;
    for (size_t i = 0; i < nsamples; i++) {
        if (lateness[i] < min) min = lateness[i];
        if (lateness[i] > max) max = lateness[i];
        sum += lateness[i];
    }
    qsort(lateness, nsamples, sizeof *lateness, cmp64);   /* after the CSV: destroys order */
    printf("policy=%s prio=%d cpu=%d samples=%zu mlock=%s\n",
           cfg.fifo ? "FIFO" : "OTHER", cfg.fifo ? cfg.prio : 0, cfg.cpu, nsamples,
           lock_err ? "no" : "yes");
    printf("lateness us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f missed=%ld\n",
           min / 1e3, sum / nsamples / 1e3, lateness[nsamples / 2] / 1e3,
           lateness[(size_t)(nsamples * 0.99)] / 1e3,
           lateness[(size_t)(nsamples * 0.999)] / 1e3, max / 1e3, missed);
    return 0;
}
