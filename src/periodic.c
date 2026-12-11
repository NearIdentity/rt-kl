/*
 * periodic.c - periodic thread with absolute-time sleep and wakeup lateness
 *              measurement (default period 10 ms).
 *
 * A single worker thread sleeps with clock_nanosleep(CLOCK_MONOTONIC,
 * TIMER_ABSTIME) and advances its deadline by exactly one period per cycle
 * (never now + period). Each cycle's lateness (actual wake time minus
 * intended wake time) is stored in a preallocated, prefaulted array.
 * Nothing in the timed loop calls printf, malloc or any other I/O.
 *
 * Usage:
 *   periodic [--policy other|fifo] [--prio 1..99] [--cpu N]
 *            [--period-us US] [--duration SECONDS] [--out FILE.csv]
 *
 * Exit status: 0 success, 1 runtime failure, 2 bad command line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rt_common.h"

#define DEFAULT_PERIOD_US 10000L
#define MAX_DURATION_S    86400L          /* 24 h cap */
#define MAX_SAMPLES       10000000L       /* 80 MB of int64_t */

static struct rt_opts rt  = { 1, 80, -1 };
static long duration_s    = 600;
static int64_t period_ns  = DEFAULT_PERIOD_US * 1000LL;
static const char *out_path;

/* Shared with main(); the worker writes them, main reads after the join. */
static int64_t *lateness;       /* nsamples entries, preallocated + prefaulted */
static size_t   nsamples;
static long     missed;         /* distinct overrun episodes (see worker) */
static struct rt_errs errs;

/*
 * worker - thread body: real-time setup, then the timed loop.
 *
 * @arg:    unused (NULL).
 * Returns: NULL always. Results are delivered through the globals lateness[],
 *          missed and errs. On a fatal setup error the loop is skipped.
 */
static void *worker(void *arg)
{
    (void)arg;

    int setup_failed = rt_setup(&rt, &errs);

    /* Prefault the heap-allocated result array after locking. */
    memset(lateness, 0, nsamples * sizeof *lateness);

    if (setup_failed)
        return NULL;

    struct timespec next, now;
    clock_gettime(CLOCK_MONOTONIC, &next);   /* only read of "now" for the schedule */
    ts_add_ns(&next, period_ns);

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
        if (late >= period_ns) {
            if (!in_overrun)
                missed++;
            in_overrun = 1;
        } else {
            in_overrun = 0;
        }

        ts_add_ns(&next, period_ns);   /* exactly one period, never now+period */
    }
    return NULL;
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
            "[--period-us US] [--duration S] [--out FILE]\n", prog);
}

/*
 * main - parse and validate options, run the worker, report results.
 *
 * Validation: policy, prio and cpu via rt_parse_opt(); period 100..1000000 us;
 * duration 1..MAX_DURATION_S; at most MAX_SAMPLES cycles; no stray arguments.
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
        { "policy",    required_argument, 0, RT_OPT_POLICY },
        { "prio",      required_argument, 0, RT_OPT_PRIO },
        { "cpu",       required_argument, 0, RT_OPT_CPU },
        { "period-us", required_argument, 0, 'T' },
        { "duration",  required_argument, 0, 'd' },
        { "out",       required_argument, 0, 'o' },
        { 0 }
    };
    int c;
    long v;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        int h = rt_parse_opt(c, optarg, &rt);
        if (h < 0) { usage(argv[0]); return 2; }
        if (h > 0) continue;
        switch (c) {
        case 'T':
            if (parse_long(optarg, 100, 1000000, &v)) {
                fprintf(stderr, "bad --period-us '%s' (allowed 100..1000000)\n", optarg);
                return 2;
            }
            period_ns = v * 1000LL;
            break;
        case 'd':
            if (parse_long(optarg, 1, MAX_DURATION_S, &v)) {
                fprintf(stderr, "bad --duration '%s' (allowed 1..%ld seconds)\n",
                        optarg, MAX_DURATION_S);
                return 2;
            }
            duration_s = v;
            break;
        case 'o': out_path = optarg; break;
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

    int64_t n = duration_s * NSEC_PER_SEC / period_ns;
    if (n < 1 || n > MAX_SAMPLES) {
        fprintf(stderr, "duration/period gives %lld samples (allowed 1..%ld)\n",
                (long long)n, MAX_SAMPLES);
        return 2;
    }
    nsamples = (size_t)n;

    /* Keep glibc from trimming/unmapping memory behind our back. */
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TRIM_THRESHOLD, -1);

    lateness = malloc(nsamples * sizeof *lateness);
    if (!lateness) { perror("malloc"); return 1; }

    pthread_t th;
    int rc = pthread_create(&th, NULL, worker, NULL);
    if (rc) {   /* pthread_create returns the error number; it does not set errno */
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        return 1;
    }
    pthread_join(th, NULL);

    if (rt_report_errs(&rt, &errs))
        return 1;

    if (out_path) {
        FILE *f = fopen(out_path, "w");
        if (!f) { perror("fopen"); return 1; }
        fputs("cycle,lateness_ns\n", f);
        for (size_t i = 0; i < nsamples; i++)
            fprintf(f, "%zu,%lld\n", i, (long long)lateness[i]);
        if (fclose(f) != 0) { perror("fclose"); return 1; }
    }

    struct rt_stats st;
    rt_stats_compute(lateness, nsamples, &st);   /* after the CSV: sorts in place */
    printf("policy=%s prio=%d cpu=%d period_us=%lld samples=%zu mlock=%s\n",
           rt.fifo ? "FIFO" : "OTHER", rt.fifo ? rt.prio : 0, rt.cpu,
           (long long)(period_ns / 1000), nsamples, errs.lock ? "no" : "yes");
    printf("lateness us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f missed=%ld\n",
           st.min / 1e3, st.mean / 1e3, st.p50 / 1e3, st.p99 / 1e3,
           st.p999 / 1e3, st.max / 1e3, missed);
    return 0;
}
