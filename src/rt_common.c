/* rt_common.c - see rt_common.h */
#define _GNU_SOURCE
#include "rt_common.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int parse_long(const char *s, long lo, long hi, long *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

int rt_parse_opt(int c, const char *arg, struct rt_opts *o)
{
    long v;
    switch (c) {
    case RT_OPT_POLICY:
        if (strcmp(arg, "fifo") == 0)       o->fifo = 1;
        else if (strcmp(arg, "other") == 0) o->fifo = 0;
        else { fprintf(stderr, "bad --policy '%s'\n", arg); return -1; }
        return 1;
    case RT_OPT_PRIO: {
        int lo = sched_get_priority_min(SCHED_FIFO);
        int hi = sched_get_priority_max(SCHED_FIFO);
        if (parse_long(arg, lo, hi, &v)) {
            fprintf(stderr, "bad --prio '%s' (allowed %d..%d)\n", arg, lo, hi);
            return -1;
        }
        o->prio = (int)v;
        return 1;
    }
    case RT_OPT_CPU: {
        long ncpu = sysconf(_SC_NPROCESSORS_CONF);
        if (parse_long(arg, -1, ncpu - 1, &v)) {
            fprintf(stderr, "bad --cpu '%s' (allowed -1..%ld)\n", arg, ncpu - 1);
            return -1;
        }
        o->cpu = (int)v;
        return 1;
    }
    }
    return 0;
}

/* noinline + volatile: the array must really be written on this call's stack. */
static __attribute__((noinline)) void prefault_stack(void)
{
    volatile unsigned char buf[STACK_PREFAULT];
    memset((void *)buf, 0, sizeof buf);
}

int rt_setup(const struct rt_opts *o, struct rt_errs *e)
{
    memset(e, 0, sizeof *e);

    if (o->cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(o->cpu, &set);
        if (sched_setaffinity(0, sizeof set, &set) != 0)
            e->aff = errno;
    }
    if (o->fifo) {
        struct sched_param sp = { .sched_priority = o->prio };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
            e->rt = errno;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        e->lock = errno;
    prefault_stack();

    return (e->aff || e->rt) ? -1 : 0;
}

int rt_report_errs(const struct rt_opts *o, const struct rt_errs *e)
{
    if (e->aff) {
        fprintf(stderr, "sched_setaffinity(cpu %d) failed: %s\n", o->cpu, strerror(e->aff));
        return 1;
    }
    if (e->rt) {
        fprintf(stderr, "sched_setscheduler(SCHED_FIFO, %d) failed: %s\n", o->prio, strerror(e->rt));
        return 1;
    }
    if (e->lock)
        fprintf(stderr, "warning: mlockall failed: %s\n", strerror(e->lock));
    return 0;
}

int rt_mutex_init_pi(pthread_mutex_t *m)
{
    pthread_mutexattr_t a;
    int rc = pthread_mutexattr_init(&a);
    if (rc)
        return rc;
    rc = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    if (!rc)
        rc = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    return rc;
}

static int cmp64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

void rt_stats_compute(int64_t *v, size_t n, struct rt_stats *s)
{
    double sum = 0;
    for (size_t i = 0; i < n; i++)
        sum += (double)v[i];
    qsort(v, n, sizeof *v, cmp64);
    s->min  = v[0];
    s->max  = v[n - 1];
    s->p50  = v[n / 2];
    s->p99  = v[(size_t)(n * 0.99)];
    s->p999 = v[(size_t)(n * 0.999)];
    s->mean = sum / (double)n;
}
