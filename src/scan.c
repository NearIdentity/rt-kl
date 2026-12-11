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
 *        [--out FILE.csv] [--log FILE.csv] [--ctl-ms MS]
 *        [--stall-us US --stall-every N] [--logger-pause-s S]
 *
 * --out   dump per-cycle lateness/exec after the run (no threads involved).
 * --log   live per-cycle log: the scan thread pushes records into a lock-free
 *         SPSC ring (ring.h); a non-RT logger thread, pinned away from the
 *         scan CPU, drains it to the file. The scan thread never blocks on
 *         the logger; if the ring fills, records are dropped and counted.
 * --ctl-ms  start a non-RT control thread that rewrites the alarm threshold
 *         every MS ms through a mutex shared with the scan thread. That mutex
 *         is created with PTHREAD_PRIO_INHERIT.
 * --stall-us/--stall-every deliberately burn CPU inside run_logic() every N
 *         cycles, to prove the overrun detection works.
 * --logger-pause-s  test hook: the logger sleeps S s before draining, to show
 *         a stuck logger does not affect the scan thread.
 *
 * Exit status: 0 success, 1 runtime failure, 2 bad command line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "ring.h"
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
static long ctl_ms, logger_pause_s;
static const char *out_path, *log_path;

/* ----------------------------------------------------------- scan state */

static uint64_t cycle;                    /* cycle counter, incremented per scan */
static double   phase_step;               /* radians per cycle of the sine input */
static atomic_bool watchdog;              /* latched when any cycle exceeds budget */
static long     exec_overruns;            /* cycles over budget */
static long     wake_overruns;            /* distinct late-wake episodes */
static long     alarm_rises;              /* alarm 0->1 transitions (self-check) */
static int64_t  first_overrun_cycle = -1;

/* Scan-thread resource usage over the timed loop only (getrusage deltas).
 * minflt/majflt must be 0 (prefaulted + locked); invol_cs counts times the
 * scan thread was preempted by something else. */
static long ru_minflt, ru_majflt, ru_vol_cs, ru_invol_cs;

/* Logging: static ring (3 MB .bss), written by the scan thread only. */
static struct ring ring;
static atomic_int  scan_done;             /* set by the scan thread when it ends */
static FILE       *log_file;
static unsigned long log_written;         /* records the logger wrote */

/* Runtime parameters shared with the control thread. The mutex is a
 * priority-inheritance mutex: if a low-priority thread holds it while the
 * scan thread waits, the holder is boosted to the scan priority. */
static pthread_mutex_t params_mu;
static struct { double threshold, hysteresis; } params =
    { ALARM_THRESHOLD, ALARM_HYSTERESIS };
static unsigned long ctl_updates;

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
 * sync_params - copy the runtime parameters (written by the control thread)
 * into the tag table. Holds params_mu (PI mutex) for a few instructions;
 * uncontended, this is a single atomic operation with no system call.
 *
 * Parameters: none. Returns: nothing. Output: tags[T_THRESHOLD],
 * tags[T_HYSTERESIS].
 */
static void sync_params(void)
{
    pthread_mutex_lock(&params_mu);
    tags[T_THRESHOLD].v.r  = params.threshold;
    tags[T_HYSTERESIS].v.r = params.hysteresis;
    pthread_mutex_unlock(&params_mu);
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
    memset(&ring, 0, sizeof ring);
    sync_params();
    read_inputs();

    if (setup_failed)
        return NULL;

    struct rusage ru0, ru1;

    cycle = 0;
    alarm_rises = 0;
    tags[T_ALARM].v.b = 0;

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);   /* first vDSO clock read faults in its data page */
    ts_add_ns(&next, period_ns);

    /* Baseline AFTER the first clock read, so the unavoidable one-time vDSO
     * page fault is outside the measured window. */
    getrusage(RUSAGE_THREAD, &ru0);
    int in_wake_overrun = 0;
    for (size_t i = 0; i < nsamples; i++) {
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
            ;
        int64_t wake = now_ns();
        int64_t late = wake - ts_ns(&next);              /* actual - intended */

        sync_params();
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

        if (log_file) {                                  /* wait-free; drops if full */
            struct log_rec rec = {
                .cycle = cycle, .t_ns = wake, .lateness_ns = late, .exec_ns = exec,
                .sine = tags[T_SINE_IN].v.r,
                .flags = (exec > budget_ns ? LOGF_EXEC_OVERRUN : 0u)
                       | (late >= period_ns ? LOGF_WAKE_OVERRUN : 0u)
                       | (tags[T_ALARM_OUT].v.b ? LOGF_ALARM : 0u),
            };
            ring_push(&ring, &rec);
        }

        cycle++;
        ts_add_ns(&next, period_ns);   /* exactly one period, never now+period */
    }
    getrusage(RUSAGE_THREAD, &ru1);
    ru_minflt   = ru1.ru_minflt  - ru0.ru_minflt;
    ru_majflt   = ru1.ru_majflt  - ru0.ru_majflt;
    ru_vol_cs   = ru1.ru_nvcsw   - ru0.ru_nvcsw;
    ru_invol_cs = ru1.ru_nivcsw  - ru0.ru_nivcsw;
    atomic_store_explicit(&scan_done, 1, memory_order_release);
    return NULL;
}

/*
 * logger_thread - non-real-time consumer: drains the ring into log_file.
 * Polls every 5 ms (the scan thread never signals it, so the scan thread
 * makes no wake-up system call). Keeps draining until the scan thread has
 * finished and the ring is empty.
 *
 * @arg:    unused (NULL).
 * Returns: NULL. Output: CSV lines "cycle,t_ns,lateness_ns,exec_ns,sine,flags"
 *          written to log_file; counts them in log_written.
 */
static void *logger_thread(void *arg)
{
    (void)arg;
    if (logger_pause_s)
        sleep((unsigned)logger_pause_s);

    fputs("cycle,t_ns,lateness_ns,exec_ns,sine,flags\n", log_file);
    struct log_rec r;
    for (;;) {
        /* Read the done flag BEFORE draining: if it was already set, every
         * record is in the ring and this pass is the last one. */
        int done = atomic_load_explicit(&scan_done, memory_order_acquire);
        while (ring_pop(&ring, &r) == 0) {
            fprintf(log_file, "%llu,%lld,%lld,%lld,%.6f,%u\n",
                    (unsigned long long)r.cycle, (long long)r.t_ns,
                    (long long)r.lateness_ns, (long long)r.exec_ns, r.sine, r.flags);
            log_written++;
        }
        if (done)
            break;
        nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
    }
    return NULL;
}

/*
 * control_thread - non-real-time writer of the shared parameters. Every
 * ctl_ms milliseconds it takes params_mu and toggles the alarm threshold
 * between ALARM_THRESHOLD and 0.5, standing in for an operator or an OPC UA
 * write. Stops when the scan thread is done.
 *
 * @arg:    unused (NULL).
 * Returns: NULL. Counts its writes in ctl_updates.
 */
static void *control_thread(void *arg)
{
    (void)arg;
    struct timespec d = { ctl_ms / 1000, (ctl_ms % 1000) * 1000000L };
    while (!atomic_load_explicit(&scan_done, memory_order_acquire)) {
        nanosleep(&d, NULL);
        pthread_mutex_lock(&params_mu);
        params.threshold = params.threshold > 0.6 ? 0.5 : ALARM_THRESHOLD;
        ctl_updates++;
        pthread_mutex_unlock(&params_mu);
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
            "          [--budget-us US] [--duration S] [--out FILE] [--log FILE]\n"
            "          [--ctl-ms MS] [--stall-us US --stall-every N]\n"
            "          [--logger-pause-s S]\n", prog);
}

/*
 * main - parse and validate options, run the scan thread, report results.
 *
 * Validation: policy/prio/cpu via rt_parse_opt(); period 100..1000000 us;
 * budget 1..period; duration 1..MAX_DURATION_S; ctl-ms 1..3600000;
 * logger-pause-s 1..3600; stall-us and stall-every must be given together;
 * no stray arguments.
 *
 * Starts, in order: the optional non-RT logger (--log) and control (--ctl-ms)
 * threads, pinned to every CPU except the scan CPU, then the scan thread.
 *
 * @argc, @argv: standard command-line arguments.
 * Returns:      0 on success; 1 on setup or output failure (allocation, PI
 *               mutex, thread creation, pinning, SCHED_FIFO, file I/O);
 *               2 on bad arguments.
 * Output:       stdout: configuration line; scan counters (cycles, overruns,
 *               watchdog, alarm rises); "log:" (--log) and "control:" (--ctl-ms)
 *               lines; scan-thread minflt/majflt/context switches; lateness and
 *               exec statistics in us.
 *               --out FILE: CSV "cycle,lateness_ns,exec_ns" written after the run.
 *               --log FILE: CSV "cycle,t_ns,lateness_ns,exec_ns,sine,flags" written
 *               live by the logger thread.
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
        { "log",         required_argument, 0, 'l' },
        { "ctl-ms",      required_argument, 0, 'm' },
        { "logger-pause-s", required_argument, 0, 'P' },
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
        case 'l': log_path = optarg; break;
        case 'm':
            if (parse_long(optarg, 1, 3600000, &ctl_ms)) {
                fprintf(stderr, "bad --ctl-ms '%s'\n", optarg);
                return 2;
            }
            break;
        case 'P':
            if (parse_long(optarg, 1, 3600, &logger_pause_s)) {
                fprintf(stderr, "bad --logger-pause-s '%s'\n", optarg);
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

    int rc = rt_mutex_init_pi(&params_mu);
    if (rc) {
        fprintf(stderr, "PI mutex init: %s\n", strerror(rc));
        return 1;
    }
    if (log_path) {
        log_file = fopen(log_path, "w");
        if (!log_file) { perror("fopen --log"); return 1; }
    }

    /* Non-RT helper threads: started first, kept off the scan CPU. */
    pthread_t th, lth, cth;
    int have_logger = 0, have_ctl = 0;
    pthread_attr_t nrt;
    pthread_attr_init(&nrt);
    if (rt.cpu >= 0) {
        cpu_set_t others;
        CPU_ZERO(&others);
        long ncpu = sysconf(_SC_NPROCESSORS_CONF);
        for (long i = 0; i < ncpu; i++)
            if (i != rt.cpu)
                CPU_SET(i, &others);
        if (ncpu > 1)
            pthread_attr_setaffinity_np(&nrt, sizeof others, &others);
    }
    if (log_file) {
        if ((rc = pthread_create(&lth, &nrt, logger_thread, NULL))) {
            fprintf(stderr, "logger pthread_create: %s\n", strerror(rc));
            return 1;
        }
        have_logger = 1;
    }
    if (ctl_ms) {
        if ((rc = pthread_create(&cth, &nrt, control_thread, NULL))) {
            fprintf(stderr, "control pthread_create: %s\n", strerror(rc));
            return 1;
        }
        have_ctl = 1;
    }

    rc = pthread_create(&th, NULL, scan_thread, NULL);
    if (rc) {
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        return 1;
    }
    pthread_join(th, NULL);
    /* If setup failed the loop never ran; release the helpers either way. */
    atomic_store_explicit(&scan_done, 1, memory_order_release);
    if (have_logger) pthread_join(lth, NULL);
    if (have_ctl)    pthread_join(cth, NULL);
    if (log_file && fclose(log_file) != 0) { perror("fclose --log"); return 1; }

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
    if (log_path)
        printf("log: written=%lu dropped=%llu file=%s\n", log_written,
               (unsigned long long)ring_dropped(&ring), log_path);
    if (ctl_ms)
        printf("control: updates=%lu (PI mutex)\n", ctl_updates);
    printf("scan thread: minflt=%ld majflt=%ld voluntary_cs=%ld involuntary_cs=%ld\n",
           ru_minflt, ru_majflt, ru_vol_cs, ru_invol_cs);
    printf("lateness us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f\n",
           lat.min / 1e3, lat.mean / 1e3, lat.p50 / 1e3, lat.p99 / 1e3,
           lat.p999 / 1e3, lat.max / 1e3);
    printf("exec     us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f\n",
           ex.min / 1e3, ex.mean / 1e3, ex.p50 / 1e3, ex.p99 / 1e3,
           ex.p999 / 1e3, ex.max / 1e3);
    return 0;
}
