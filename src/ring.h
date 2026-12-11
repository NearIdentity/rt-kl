/*
 * ring.h - lock-free single-producer / single-consumer ring buffer (C11
 * atomics) carrying per-cycle log records from the scan thread to a non-RT
 * logging thread.
 *
 * Guarantees for the producer (the scan thread):
 *   - ring_push() never blocks, never takes a lock and never makes a system
 *     call (no futex wake: the consumer polls).
 *   - If the buffer is full the record is DROPPED and counted, so a slow or
 *     stopped consumer can never delay the scan cycle.
 *
 * Exactly one producer thread and one consumer thread may use a ring.
 * Memory ordering: the producer writes the slot, then publishes it with a
 * release store to head; the consumer observes head with an acquire load
 * before reading the slot, and returns the slot with a release store to
 * tail (acquired by the producer before it reuses the slot).
 */
#ifndef RING_H
#define RING_H

#include <stdalign.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef RING_CAP
#define RING_CAP 65536u          /* records; must be a power of two */
#endif
#define RING_MASK (RING_CAP - 1u)
_Static_assert((RING_CAP & (RING_CAP - 1u)) == 0, "RING_CAP must be a power of two");

#define LOGF_EXEC_OVERRUN 0x1u   /* exec time over budget */
#define LOGF_WAKE_OVERRUN 0x2u   /* woke >= 1 period late */
#define LOGF_ALARM        0x4u   /* alarm output state */

struct log_rec {
    uint64_t cycle;
    int64_t  t_ns;               /* CLOCK_MONOTONIC wake time */
    int64_t  lateness_ns;
    int64_t  exec_ns;
    double   sine;
    uint32_t flags;              /* LOGF_* */
    uint32_t reserved;
};

struct ring {
    alignas(64) _Atomic uint64_t head;      /* next slot to write (producer owns) */
    alignas(64) _Atomic uint64_t dropped;   /* records lost to a full ring (producer owns) */
    alignas(64) _Atomic uint64_t tail;      /* next slot to read (consumer owns) */
    alignas(64) struct log_rec buf[RING_CAP];
};

/*
 * ring_push - producer: append one record.
 *
 * @r:      ring (producer side only).
 * @rec:    record to copy in.
 * Returns: 0 if stored; -1 if the ring was full (record dropped, counter
 *          incremented). Wait-free.
 */
static inline int ring_push(struct ring *r, const struct log_rec *rec)
{
    uint64_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint64_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (h - t >= RING_CAP) {
        atomic_store_explicit(&r->dropped,
            atomic_load_explicit(&r->dropped, memory_order_relaxed) + 1,
            memory_order_relaxed);
        return -1;
    }
    r->buf[h & RING_MASK] = *rec;
    atomic_store_explicit(&r->head, h + 1, memory_order_release);
    return 0;
}

/*
 * ring_pop - consumer: remove the oldest record.
 *
 * @r:      ring (consumer side only).
 * @out:    receives the record when one is available.
 * Returns: 0 if a record was returned; -1 if the ring is empty.
 */
static inline int ring_pop(struct ring *r, struct log_rec *out)
{
    uint64_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint64_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    if (t == h)
        return -1;
    *out = r->buf[t & RING_MASK];
    atomic_store_explicit(&r->tail, t + 1, memory_order_release);
    return 0;
}

/* ring_dropped - number of records dropped so far (any thread). */
static inline uint64_t ring_dropped(const struct ring *r)
{
    return atomic_load_explicit(&r->dropped, memory_order_relaxed);
}

#endif
