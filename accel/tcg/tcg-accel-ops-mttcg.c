/*
 * QEMU TCG Multi Threaded vCPUs implementation
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2014 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "exec/cpu-common.h"
#include "system/tcg.h"
#include "system/replay.h"
#include "exec/icount.h"
#include "qemu/main-loop.h"
#include "qemu/notify.h"
#include "qemu/guest-random.h"
#include "qemu/bql-hold.h"
#include "qemu/cutils.h"
#include "hw/core/boards.h"
#include "accel/tcg/cpu-loop.h"
#include "tcg/startup.h"
#include "tcg-accel-ops.h"
#include "tcg-accel-ops-mttcg.h"

typedef struct MttcgForceRcuNotifier {
    Notifier notifier;
    CPUState *cpu;
} MttcgForceRcuNotifier;

static void do_nothing(CPUState *cpu, run_on_cpu_data d)
{
}

static void mttcg_force_rcu(Notifier *notify, void *data)
{
    CPUState *cpu = container_of(notify, MttcgForceRcuNotifier, notifier)->cpu;

    /*
     * Called with rcu_registry_lock held, using async_run_on_cpu() ensures
     * that there are no deadlocks.
     */
    async_run_on_cpu(cpu, do_nothing, RUN_ON_CPU_NULL);
}

/*
 * Stall log: with MHI2_VCPU_STALL_US=<us>, each vCPU thread writes a line to
 * stderr for every gap of at least that long between two runs of guest code,
 * with the part spent waiting for the BQL after the first run, the thread's
 * CPU time in the gap, and the start of the gap (g_get_monotonic_time()).
 * A halted or paused vCPU is a gap too.
 *
 * Lines are collected per thread and written outside the BQL, at most once a
 * second unless the buffer fills up, so the log does not cause stalls itself.
 * Lines of the last second can be missing when QEMU exits.
 */
#define STALL_BUF_SIZE 65536
#define STALL_FLUSH_US 1000000

typedef struct StallLog {
    int64_t min_us;             /* 0: off */
    int64_t exited_us;          /* end of the last run; 0 before the first */
    int64_t exited_cpu_ns;
    int64_t bql_us;
    int64_t flushed_us;
    size_t len;
    char *buf;
} StallLog;

static void stall_init(StallLog *l)
{
    const char *us = getenv("MHI2_VCPU_STALL_US");

    if (us && qemu_strtoi64(us, NULL, 0, &l->min_us) == 0 && l->min_us > 0) {
        l->buf = g_malloc(STALL_BUF_SIZE);
    } else {
        l->min_us = 0;
    }
}

static void stall_flush(StallLog *l)
{
    if (l->len && write(STDERR_FILENO, l->buf, l->len) < 0) {
        /* Only a debug log: drop the lines. */
    }
    l->len = 0;
}

/* Before guest code runs, without the BQL. */
static void stall_enter(StallLog *l, int cpu_index)
{
    int64_t now, gap;

    if (!l->min_us || !l->exited_us) {
        return;
    }
    now = g_get_monotonic_time();
    gap = now - l->exited_us;
    if (gap >= l->min_us) {
        size_t room = STALL_BUF_SIZE - l->len;
        int64_t cpu_ns = bql_hold_thread_cpu_ns() - l->exited_cpu_ns;
        int n = snprintf(l->buf + l->len, room,
                         "vcpu-stall cpu=%d gap_us=%" PRId64 " bql_us=%" PRId64
                         " cpu_us=%" PRId64 " at_us=%" PRId64 "\n",
                         cpu_index, gap, l->bql_us, cpu_ns / 1000,
                         l->exited_us);

        if (n > 0 && n < room) {
            l->len += n;
        }
    }
    if (l->len > STALL_BUF_SIZE * 3 / 4 ||
        (l->len && now - l->flushed_us > STALL_FLUSH_US)) {
        stall_flush(l);
        l->flushed_us = now;
    }
}

/* After guest code ran, before the BQL is taken. */
static void stall_exit(StallLog *l)
{
    if (l->min_us) {
        l->exited_cpu_ns = bql_hold_thread_cpu_ns();
        l->exited_us = g_get_monotonic_time();
    }
}

/* The BQL is taken again. */
static void stall_locked(StallLog *l)
{
    if (l->min_us) {
        l->bql_us = g_get_monotonic_time() - l->exited_us;
    }
}

/*
 * In the multi-threaded case each vCPU has its own thread. The TLS
 * variable current_cpu can be used deep in the code to find the
 * current CPUState for a given thread.
 */

static void *mttcg_cpu_thread_fn(void *arg)
{
    MttcgForceRcuNotifier force_rcu;
    CPUState *cpu = arg;
    StallLog stall = { 0 };

    assert(tcg_enabled());
    g_assert(!icount_enabled());

    rcu_register_thread();
    force_rcu.notifier.notify = mttcg_force_rcu;
    force_rcu.cpu = cpu;
    rcu_add_force_rcu_notifier(&force_rcu.notifier);
    tcg_register_thread();
    stall_init(&stall);

    bql_lock();
    qemu_thread_get_self(cpu->thread);

    cpu->thread_id = qemu_get_thread_id();
    cpu->neg.can_do_io = true;
    current_cpu = cpu;
    cpu_thread_signal_created(cpu);
    qemu_guest_random_seed_thread_part2(cpu->random_seed);

    do {
        qemu_process_cpu_events(cpu);

        if (cpu_can_run(cpu)) {
            int excp;

            bql_unlock();
            stall_enter(&stall, cpu->cpu_index);
            excp = tcg_cpu_exec(cpu);
            stall_exit(&stall);
            bql_lock();
            stall_locked(&stall);
            switch (excp) {
            case EXCP_DEBUG:
                cpu_handle_guest_debug(cpu);
                break;
            case EXCP_HALTED:
                /*
                 * Usually cpu->halted is set, but may have already been
                 * reset by another thread by the time we arrive here.
                 */
                break;
            case EXCP_ATOMIC:
                bql_unlock();
                cpu_exec_step_atomic(cpu);
                bql_lock();
            default:
                /* Ignore everything else? */
                break;
            }
        }
    } while (!cpu->unplug || cpu_can_run(cpu));

    tcg_cpu_destroy(cpu);
    bql_unlock();
    stall_flush(&stall);
    g_free(stall.buf);
    rcu_remove_force_rcu_notifier(&force_rcu.notifier);
    rcu_unregister_thread();
    return NULL;
}

void mttcg_start_vcpu_thread(CPUState *cpu)
{
    char thread_name[VCPU_THREAD_NAME_SIZE];

    g_assert(tcg_enabled());
    tcg_cpu_init_cflags(cpu, current_machine->smp.max_cpus > 1);

    /* create a thread per vCPU with TCG (MTTCG) */
    snprintf(thread_name, VCPU_THREAD_NAME_SIZE, "CPU %d/TCG",
             cpu->cpu_index);

    qemu_thread_create(cpu->thread, thread_name, mttcg_cpu_thread_fn,
                       cpu, QEMU_THREAD_JOINABLE);
}
