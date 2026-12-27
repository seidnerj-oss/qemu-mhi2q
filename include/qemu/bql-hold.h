/*
 * BQL hold recorder: log long BQL holds with the site
 * that acquired the lock, the stack that released it and the slowest
 * callbacks that ran inside the hold, plus any single slow callback.
 *
 * Each record gives wall time and the thread's CPU time: a hold with little
 * CPU was blocked or descheduled, not computing.
 *
 * Off unless MHI2_BQL_HOLD_US=<threshold in microseconds> is set. Records
 * go to the file named by MHI2_BQL_HOLD_LOG, or to stderr.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef QEMU_BQL_HOLD_H
#define QEMU_BQL_HOLD_H

#include "qemu/timer.h"

/* Threshold in ns, or -1 when the recorder is off. */
int64_t bql_hold_threshold_ns(void);

/* The calling thread took (begin) or is about to drop (end) the BQL. */
void bql_hold_begin(const char *file, int line);
void bql_hold_end(void);

/*
 * A callback of the given kind ran for ns nanoseconds of wall time, cpu_ns
 * of them on this thread's CPU. code names it by address (symbolized only
 * when logged), label and addr by name, e.g. a memory region and offset.
 * Kept as a contributor of the current hold on this thread; logged on its
 * own when it alone reaches the threshold.
 */
void bql_hold_note(const char *kind, const void *code, const char *label,
                   uint64_t addr, int64_t ns, int64_t cpu_ns);

/* CPU time the calling thread has used, in ns. */
int64_t bql_hold_thread_cpu_ns(void);

/* Wall and thread CPU start of a timed callback; wall 0: recorder off. */
typedef struct BqlHoldT {
    int64_t wall, cpu;
} BqlHoldT;

static inline BqlHoldT bql_hold_start(void)
{
    BqlHoldT t = { 0, 0 };

    if (bql_hold_threshold_ns() >= 0) {
        t.wall = get_clock();
        t.cpu = bql_hold_thread_cpu_ns();
    }
    return t;
}

static inline void bql_hold_done(BqlHoldT t0, const char *kind,
                                 const void *code, const char *label,
                                 uint64_t addr)
{
    if (t0.wall) {
        bql_hold_note(kind, code, label, addr, get_clock() - t0.wall,
                      bql_hold_thread_cpu_ns() - t0.cpu);
    }
}

/* Name a code address for a log line: symbol+off or image+off. */
void bql_hold_symbolize(const void *addr, char *buf, size_t len);

#endif
