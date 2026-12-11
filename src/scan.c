/*
 * scan.c - PLC-style scan cycle runtime on a Linux real-time thread.
 *
 * One SCHED_FIFO thread runs a fixed-period scan cycle:
 *
 *      wake (absolute clock_nanosleep) -> read_inputs() -> run_logic()
 *                                       -> write_outputs() -> check budget
 *
 * Data lives in a fixed tag table in static memory; nothing is allocated or
 * printed inside the cycle. Inputs and outputs are simulated: a sine wave in,
 * a threshold alarm with hysteresis out.
 *
 * Two different problems are counted separately:
 *   - exec overrun : the cycle's work (wake -> end of write_outputs) took
 *                    longer than the budget. This is the watchdog.
 *   - wake overrun : the thread woke at least one whole period late
 *                    (counted once per stall episode).
 *
 * Usage:
 *   scan [--policy other|fifo] [--prio 1..99] [--cpu N]
 *        [--period-us US] [--budget-us US] [--duration SECONDS]
 *        [--out FILE.csv] [--stall-us US --stall-every N]
 *
 * --stall-us/--stall-every deliberately burn CPU inside run_logic() every N
 * cycles, to prove the overrun detection works.
 *
 * Exit status: 0 success, 1 runtime failure, 2 bad command line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rt_common.h"

#define DEFAULT_PERIOD_US 1000L          /* 1 ms scan */
#define MAX_DURATION_S    86400L
#define MAX_SAMPLES       10000000L

#define SINE_HZ           0.2            /* simulated input frequency */
#define ALARM_THRESHOLD   0.8
#define ALARM_HYSTERESIS  0.1

/* ------------------------------------------------------------------ tags */

enum tag_type    { TAG_REAL, TAG_BOOL };
enum tag_quality { Q_GOOD, Q_BAD };

/* Index into tags[]. Adding a tag means adding an entry here and below. */
enum tag_id {
    T_SINE_IN,       /* AI  simulated analog input        */
    T_THRESHOLD,     /* SP  alarm threshold               */
    T_HYSTERESIS,    /* SP  alarm hysteresis              */
    T_ALARM,         /* MEM alarm state computed by logic */
    T_ALARM_OUT,     /* DO  alarm output (lamp)           */
    T_COUNT
};

struct tag {
    const char      *name;
    enum tag_type    type;
    enum tag_quality quality;
    union { double r; int b; } v;
};

/* The fixed tag table: static storage, size known at compile time. */
static struct tag tags[T_COUNT] = {
    [T_SINE_IN]    = { "sine_in",    TAG_REAL, Q_GOOD, { .r = 0.0 } },
    [T_THRESHOLD]  = { "threshold",  TAG_REAL, Q_GOOD, { .r = ALARM_THRESHOLD } },
    [T_HYSTERESIS] = { "hysteresis", TAG_REAL, Q_GOOD, { .r = ALARM_HYSTERESIS } },
    [T_ALARM]      = { "alarm",      TAG_BOOL, Q_GOOD, { .b = 0 } },
    [T_ALARM_OUT]  = { "alarm_out",  TAG_BOOL, Q_GOOD, { .b = 0 } },
};

/* ---------------------------------------------------------------- config */

static struct rt_opts rt  = { 1, 80, -1 };
static long duration_s    = 600;
static int64_t period_ns  = DEFAULT_PERIOD_US * 1000LL;
static int64_t budget_ns;                 /* 0 = default: half the period */
static long stall_us, stall_every;
static const char *out_path;

/* ----------------------------------------------------------- scan state */

static uint64_t cycle;                    /* cycle counter, incremented per scan */
static double   phase_step;               /* radians per cycle of the sine input */
static atomic_bool watchdog;              /* latched when any cycle exceeds budget */
static long     exec_overruns;            /* cycles over budget */
static long     wake_overruns;            /* distinct late-wake episodes */
static long     alarm_rises;              /* alarm 0->1 transitions (self-check) */
static int64_t  first_overrun_cycle = -1;

/* Result arrays: preallocated and prefaulted before the loop. */
static int64_t *lateness, *exec_ns;
static size_t   nsamples;
static struct rt_errs errs;

static inline int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ts_ns(&t);
}

/*
 * read_inputs - input phase. Simulates the field: writes a sine wave
 * (amplitude 1, SINE_HZ) into T_SINE_IN, derived from the cycle counter so
 * the signal is deterministic and independent of wake-up jitter.
 *
 * Parameters: none (uses the global cycle counter and tag table).
 * Returns:    nothing. Output: tags[T_SINE_IN].
 */
static void read_inputs(void)
{
    tags[T_SINE_IN].v.r = sin(phase_step * (double)cycle);
    tags[T_SINE_IN].quality = Q_GOOD;
}

/*
 * run_logic - logic phase. Alarm with hysteresis: sets T_ALARM when the input
 * exceeds the threshold, clears it when the input falls below
 * threshold - hysteresis. With --stall-us it also burns CPU every
 * --stall-every cycles to simulate an expensive scan.
 *
 * Parameters: none. Inputs: T_SINE_IN, T_THRESHOLD, T_HYSTERESIS.
 * Returns:    nothing. Output: tags[T_ALARM].
 */
static void run_logic(void)
{
    double in  = tags[T_SINE_IN].v.r;
    double thr = tags[T_THRESHOLD].v.r;
    double hys = tags[T_HYSTERESIS].v.r;

    if (!tags[T_ALARM].v.b && in > thr) {
        tags[T_ALARM].v.b = 1;
        alarm_rises++;
    } else if (tags[T_ALARM].v.b && in < thr - hys) {
        tags[T_ALARM].v.b = 0;
    }

    if (stall_every && cycle % (uint64_t)stall_every == 0) {
        int64_t end = now_ns() + stall_us * 1000LL;
        while (now_ns() < end)
            ;
    }
}

/*
 * write_outputs - output phase. Copies the logic result to the simulated
 * digital output T_ALARM_OUT.
 *
 * Parameters: none. Inputs: T_ALARM.
 * Returns:    nothing. Output: tags[T_ALARM_OUT].
 */
static void write_outputs(void)
{
    tags[T_ALARM_OUT].v.b = tags[T_ALARM].v.b;
}

/*
 * scan_thread - real-time setup, then the scan loop.
 *
 * @arg:    unused (NULL).
 * Returns: NULL always. Results are delivered through the globals above. On a
 *          fatal setup error the loop is skipped (errs says why).
 */
static void *scan_thread(void *arg)
{
    (void)arg;

    int setup_failed = rt_setup(&rt, &errs);

    /* Prefault result arrays and libm's sin() after mlockall. */
    memset(lateness, 0, nsamples * sizeof *lateness);
    memset(exec_ns, 0, nsamples * sizeof *exec_ns);
    read_inputs();

    if (setup_failed)
        return NULL;

    cycle = 0;
    alarm_rises = 0;
    tags[T_ALARM].v.b = 0;

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    ts_add_ns(&next, period_ns);

    int in_wake_overrun = 0;
    for (size_t i = 0; i < nsamples; i++) {
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
            ;
        int64_t wake = now_ns();
        int64_t late = wake - ts_ns(&next);              /* actual - intended */

        read_inputs();
        run_logic();
        write_outputs();

        int64_t exec = now_ns() - wake;                  /* work done this cycle */
        lateness[i] = late;
        exec_ns[i]  = exec;

        if (exec > budget_ns) {                          /* watchdog */
            exec_overruns++;
            atomic_store_explicit(&watchdog, 1, memory_order_relaxed);
            if (first_overrun_cycle < 0)
                first_overrun_cycle = (int64_t)cycle;
        }
        if (late >= period_ns) {                         /* once per episode */
            if (!in_wake_overrun)
                wake_overruns++;
            in_wake_overrun = 1;
        } else {
            in_wake_overrun = 0;
        }

        cycle++;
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
            "usage: %s [--policy other|fifo] [--prio N] [--cpu N] [--period-us US]\n"
            "          [--budget-us US] [--duration S] [--out FILE]\n"
            "          [--stall-us US --stall-every N]\n", prog);
}

/*
 * main - parse and validate options, run the scan thread, report results.
 *
 * Validation: policy/prio/cpu via rt_parse_opt(); period 100..1000000 us;
 * budget 1..period; duration 1..MAX_DURATION_S; stall-us and stall-every must
 * be given together; no stray arguments.
 *
 * @argc, @argv: standard command-line arguments.
 * Returns:      0 on success; 1 on setup or output failure; 2 on bad arguments.
 * Output:       stdout: configuration line, scan counters, lateness and exec
 *               statistics; --out FILE: CSV "cycle,lateness_ns,exec_ns".
 */
int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "policy",      required_argument, 0, RT_OPT_POLICY },
        { "prio",        required_argument, 0, RT_OPT_PRIO },
        { "cpu",         required_argument, 0, RT_OPT_CPU },
        { "period-us",   required_argument, 0, 'T' },
        { "budget-us",   required_argument, 0, 'b' },
        { "duration",    required_argument, 0, 'd' },
        { "out",         required_argument, 0, 'o' },
        { "stall-us",    required_argument, 0, 's' },
        { "stall-every", required_argument, 0, 'e' },
        { 0 }
    };
    int c;
    long v, budget_us = 0;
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
        case 'b':
            if (parse_long(optarg, 1, 1000000, &budget_us)) {
                fprintf(stderr, "bad --budget-us '%s'\n", optarg);
                return 2;
            }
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
        case 's':
            if (parse_long(optarg, 1, 1000000, &stall_us)) {
                fprintf(stderr, "bad --stall-us '%s'\n", optarg);
                return 2;
            }
            break;
        case 'e':
            if (parse_long(optarg, 1, 100000000, &stall_every)) {
                fprintf(stderr, "bad --stall-every '%s'\n", optarg);
                return 2;
            }
            break;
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
    if (!stall_us != !stall_every) {
        fprintf(stderr, "--stall-us and --stall-every must be given together\n");
        return 2;
    }
    budget_ns = budget_us ? budget_us * 1000LL : period_ns / 2;
    if (budget_ns > period_ns) {
        fprintf(stderr, "--budget-us must not exceed the period\n");
        return 2;
    }

    int64_t n = duration_s * NSEC_PER_SEC / period_ns;
    if (n < 1 || n > MAX_SAMPLES) {
        fprintf(stderr, "duration/period gives %lld samples (allowed 1..%ld)\n",
                (long long)n, MAX_SAMPLES);
        return 2;
    }
    nsamples = (size_t)n;
    phase_step = 2.0 * M_PI * SINE_HZ * ((double)period_ns / NSEC_PER_SEC);

    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TRIM_THRESHOLD, -1);

    lateness = malloc(nsamples * sizeof *lateness);
    exec_ns  = malloc(nsamples * sizeof *exec_ns);
    if (!lateness || !exec_ns) { perror("malloc"); return 1; }

    pthread_t th;
    int rc = pthread_create(&th, NULL, scan_thread, NULL);
    if (rc) {
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        return 1;
    }
    pthread_join(th, NULL);

    if (rt_report_errs(&rt, &errs))
        return 1;

    if (out_path) {
        FILE *f = fopen(out_path, "w");
        if (!f) { perror("fopen"); return 1; }
        fputs("cycle,lateness_ns,exec_ns\n", f);
        for (size_t i = 0; i < nsamples; i++)
            fprintf(f, "%zu,%lld,%lld\n", i, (long long)lateness[i], (long long)exec_ns[i]);
        if (fclose(f) != 0) { perror("fclose"); return 1; }
    }

    struct rt_stats lat, ex;
    rt_stats_compute(lateness, nsamples, &lat);   /* sorts in place: after the CSV */
    rt_stats_compute(exec_ns, nsamples, &ex);

    printf("policy=%s prio=%d cpu=%d period_us=%lld budget_us=%lld mlock=%s\n",
           rt.fifo ? "FIFO" : "OTHER", rt.fifo ? rt.prio : 0, rt.cpu,
           (long long)(period_ns / 1000), (long long)(budget_ns / 1000),
           errs.lock ? "no" : "yes");
    printf("cycles=%llu exec_overruns=%ld wake_overruns=%ld watchdog=%s "
           "first_overrun_cycle=%lld alarm_rises=%ld\n",
           (unsigned long long)cycle, exec_overruns, wake_overruns,
           atomic_load(&watchdog) ? "TRIPPED" : "ok",
           (long long)first_overrun_cycle, alarm_rises);
    printf("lateness us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f\n",
           lat.min / 1e3, lat.mean / 1e3, lat.p50 / 1e3, lat.p99 / 1e3,
           lat.p999 / 1e3, lat.max / 1e3);
    printf("exec     us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f\n",
           ex.min / 1e3, ex.mean / 1e3, ex.p50 / 1e3, ex.p99 / 1e3,
           ex.p999 / 1e3, ex.max / 1e3);
    return 0;
}
