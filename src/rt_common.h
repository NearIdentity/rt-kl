/*
 * rt_common.h - helpers shared by periodic.c and scan.c: time arithmetic,
 * real-time thread setup, strict option parsing and latency statistics.
 */
#ifndef RT_COMMON_H
#define RT_COMMON_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define NSEC_PER_SEC   1000000000LL
#define STACK_PREFAULT (512 * 1024)   /* stack bytes touched by rt_setup() */

/* Real-time settings common to every tool. */
struct rt_opts {
    int fifo;   /* 1 = SCHED_FIFO, 0 = SCHED_OTHER */
    int prio;   /* SCHED_FIFO priority (ignored for SCHED_OTHER) */
    int cpu;    /* CPU to pin to; -1 = no pinning */
};

/* errno values saved by rt_setup(); 0 = success. */
struct rt_errs {
    int aff;    /* sched_setaffinity */
    int rt;     /* sched_setscheduler */
    int lock;   /* mlockall (non-fatal) */
};

/* Latency summary in nanoseconds. */
struct rt_stats {
    int64_t min, max, p50, p99, p999;
    double  mean;
};

/* ts_ns - timespec to nanoseconds (64-bit safe). */
static inline int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * NSEC_PER_SEC + t->tv_nsec;
}

/* ts_add_ns - add ns (>= 0) to *t and keep tv_nsec in [0, 1e9). */
static inline void ts_add_ns(struct timespec *t, int64_t ns)
{
    t->tv_nsec += ns;
    while (t->tv_nsec >= NSEC_PER_SEC) {
        t->tv_nsec -= NSEC_PER_SEC;
        t->tv_sec++;
    }
}

/* parse_long - strict base-10 parse of s into *out, range [lo, hi].
 * Returns 0 on success, -1 on syntax or range error (*out untouched). */
int parse_long(const char *s, long lo, long hi, long *out);

/* Option codes handled by rt_parse_opt(); programs add them to their table. */
#define RT_OPT_POLICY 'p'
#define RT_OPT_PRIO   'r'
#define RT_OPT_CPU    'c'

/* rt_parse_opt - handle --policy / --prio / --cpu.
 * @c: getopt code; @arg: optarg; @o: in/out settings.
 * Returns 1 if handled, 0 if @c is not an rt option, -1 (message printed)
 * if the value is invalid. */
int rt_parse_opt(int c, const char *arg, struct rt_opts *o);

/* rt_setup - call from the thread that will run the timed loop. Pins to
 * o->cpu, applies SCHED_FIFO, mlockall(MCL_CURRENT|MCL_FUTURE) and prefaults
 * the stack. Failures are stored in *e; nothing is printed.
 * Returns 0 if the loop may run (aff and rt succeeded), -1 otherwise.
 * An mlockall failure alone is not fatal. */
int rt_setup(const struct rt_opts *o, struct rt_errs *e);

/* rt_report_errs - print any failure in *e to stderr.
 * Returns 1 if a fatal error was reported (caller should exit 1), else 0. */
int rt_report_errs(const struct rt_opts *o, const struct rt_errs *e);

/* rt_mutex_init_pi - initialize *m as a priority-inheritance mutex
 * (pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT)). Every mutex shared
 * with a real-time thread must be created this way.
 * Returns 0 on success, otherwise a pthread error number (message not printed). */
int rt_mutex_init_pi(pthread_mutex_t *m);

/* rt_stats_compute - summarize n samples. SORTS v IN PLACE (ascending), so
 * write any per-cycle output first. n must be >= 1. */
void rt_stats_compute(int64_t *v, size_t n, struct rt_stats *s);

#endif
