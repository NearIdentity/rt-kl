// periodic.c - 10 ms periodic thread with absolute-time sleep and lateness measurement.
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

#define NSEC_PER_SEC 1000000000LL
#define PERIOD_NS    10000000LL      /* 10 ms */
#define STACK_PREFAULT (512 * 1024)

struct cfg {
    int fifo;          /* 1 = SCHED_FIFO, 0 = SCHED_OTHER */
    int prio;
    int cpu;           /* -1 = no pinning */
    long duration_s;
    const char *out;
};

static struct cfg cfg = { 1, 80, -1, 600, NULL };

static int64_t *lateness;       /* preallocated, prefaulted */
static size_t   nsamples;
static long     missed;         /* cycles where wake was >= 1 period late */
static int      rt_err, lock_err;

static inline int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * NSEC_PER_SEC + t->tv_nsec;
}

static inline void ts_add_ns(struct timespec *t, int64_t ns)
{
    t->tv_nsec += ns;
    while (t->tv_nsec >= NSEC_PER_SEC) {
        t->tv_nsec -= NSEC_PER_SEC;
        t->tv_sec++;
    }
}

static void prefault_stack(void)
{
    volatile unsigned char buf[STACK_PREFAULT];
    memset((void *)buf, 0, sizeof buf);
}

static void *worker(void *arg)
{
    (void)arg;

    if (cfg.cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cfg.cpu, &set);
        sched_setaffinity(0, sizeof set, &set);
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

    if (rt_err)
        return NULL;

    struct timespec next, now;
    clock_gettime(CLOCK_MONOTONIC, &next);
    ts_add_ns(&next, PERIOD_NS);

    for (size_t i = 0; i < nsamples; i++) {
        int r;
        while ((r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)) == EINTR)
            ;
        clock_gettime(CLOCK_MONOTONIC, &now);

        int64_t late = ts_ns(&now) - ts_ns(&next);   /* actual - intended */
        lateness[i] = late;
        if (late >= PERIOD_NS)
            missed++;

        ts_add_ns(&next, PERIOD_NS);                 /* exactly one period, never now+period */
    }
    return NULL;
}

static int cmp64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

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
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'p': cfg.fifo = strcmp(optarg, "fifo") == 0; break;
        case 'r': cfg.prio = atoi(optarg); break;
        case 'c': cfg.cpu = atoi(optarg); break;
        case 'd': cfg.duration_s = atol(optarg); break;
        case 'o': cfg.out = optarg; break;
        default:
            fprintf(stderr, "usage: %s [--policy other|fifo] [--prio N] [--cpu N] [--duration S] [--out FILE]\n", argv[0]);
            return 2;
        }
    }

    /* Keep glibc from trimming/unmapping memory behind our back. */
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TRIM_THRESHOLD, -1);

    nsamples = (size_t)(cfg.duration_s * NSEC_PER_SEC / PERIOD_NS);
    lateness = malloc(nsamples * sizeof *lateness);
    if (!lateness) { perror("malloc"); return 1; }

    pthread_t th;
    if (pthread_create(&th, NULL, worker, NULL)) { perror("pthread_create"); return 1; }
    pthread_join(th, NULL);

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
        fclose(f);
    }

    int64_t min = lateness[0], max = lateness[0];
    double sum = 0;
    for (size_t i = 0; i < nsamples; i++) {
        if (lateness[i] < min) min = lateness[i];
        if (lateness[i] > max) max = lateness[i];
        sum += lateness[i];
    }
    qsort(lateness, nsamples, sizeof *lateness, cmp64);
    printf("policy=%s prio=%d cpu=%d samples=%zu mlock=%s\n",
           cfg.fifo ? "FIFO" : "OTHER", cfg.fifo ? cfg.prio : 0, cfg.cpu, nsamples,
           lock_err ? "no" : "yes");
    printf("lateness us: min=%.1f mean=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f missed=%ld\n",
           min / 1e3, sum / nsamples / 1e3, lateness[nsamples / 2] / 1e3,
           lateness[(size_t)(nsamples * 0.99)] / 1e3,
           lateness[(size_t)(nsamples * 0.999)] / 1e3, max / 1e3, missed);
    return 0;
}
