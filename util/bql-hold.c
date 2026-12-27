/*
 * BQL hold recorder. See include/qemu/bql-hold.h.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bql-hold.h"
#include "qemu/cutils.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#if defined(__APPLE__) || defined(__GLIBC__)
#include <execinfo.h>
#define BQL_HOLD_BACKTRACE 1
#endif

#define TOP 3
#define FRAMES 10

typedef struct {
    int64_t ns, cpu_ns;
    const char *kind;
    const void *code;
    const char *label;
    uint64_t addr;
} Item;

static int64_t threshold_ns = -2;
static FILE *out;
static QemuMutex out_lock;

static __thread int64_t hold_t0, hold_cpu0;
static __thread const char *hold_file;
static __thread int hold_line;
static __thread Item top[TOP];

static void bql_hold_init(void)
{
    const char *us = getenv("MHI2_BQL_HOLD_US");
    const char *path = getenv("MHI2_BQL_HOLD_LOG");
    int64_t v;

    qemu_mutex_init(&out_lock);
    out = path ? fopen(path, "a") : NULL;
    if (!out) {
        out = stderr;
    }
    setvbuf(out, NULL, _IOLBF, 0);
    if (!us || qemu_strtoi64(us, NULL, 0, &v) < 0 || v < 0) {
        v = -1;
    } else {
        v *= 1000;
    }
    qatomic_set(&threshold_ns, v);
}

int64_t bql_hold_threshold_ns(void)
{
    int64_t t = qatomic_read(&threshold_ns);
    static GOnce once = G_ONCE_INIT;

    if (likely(t != -2)) {
        return t;
    }
    g_once(&once, (GThreadFunc)bql_hold_init, NULL);
    return qatomic_read(&threshold_ns);
}

int64_t bql_hold_thread_cpu_ns(void)
{
#ifdef CLOCK_THREAD_CPUTIME_ID
    struct timespec ts;

    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }
#endif
    return 0;
}

void bql_hold_symbolize(const void *addr, char *buf, size_t len)
{
#ifndef _WIN32
    Dl_info info;

    if (addr && dladdr(addr, &info) && info.dli_fbase) {
        if (info.dli_sname && info.dli_saddr) {
            snprintf(buf, len, "%s+0x%tx", info.dli_sname,
                     (const char *)addr - (const char *)info.dli_saddr);
        } else {
            const char *base = strrchr(info.dli_fname, '/');
            snprintf(buf, len, "%s+0x%tx", base ? base + 1 : info.dli_fname,
                     (const char *)addr - (const char *)info.dli_fbase);
        }
        return;
    }
#endif
    snprintf(buf, len, "%p", addr);
}

/* " kind=what" for one item into s (size n). */
static void describe(const Item *it, char *s, size_t n)
{
    char sym[160];

    if (it->label) {
        snprintf(s, n, " %s=%s+0x%" PRIx64 ":%" PRId64 "us,cpu%" PRId64 "us",
                 it->kind, it->label, it->addr, it->ns / 1000,
                 it->cpu_ns / 1000);
    } else {
        bql_hold_symbolize(it->code, sym, sizeof(sym));
        snprintf(s, n, " %s=%s:%" PRId64 "us,cpu%" PRId64 "us", it->kind, sym,
                 it->ns / 1000, it->cpu_ns / 1000);
    }
}

static void emit(const char *line)
{
    qemu_mutex_lock(&out_lock);
    fprintf(out, "%" PRId64 " tid=%d %s\n", get_clock_realtime() / 1000,
            qemu_get_thread_id(), line);
    qemu_mutex_unlock(&out_lock);
}

void bql_hold_begin(const char *file, int line)
{
    if (bql_hold_threshold_ns() < 0) {
        return;
    }
    hold_t0 = get_clock();
    hold_cpu0 = bql_hold_thread_cpu_ns();
    hold_file = file;
    hold_line = line;
    memset(top, 0, sizeof(top));
}

void bql_hold_end(void)
{
    int64_t t = bql_hold_threshold_ns(), ns, cpu;
    g_autoptr(GString) s = NULL;
    char buf[256];

    if (t < 0 || !hold_t0) {
        return;
    }
    ns = get_clock() - hold_t0;
    cpu = bql_hold_thread_cpu_ns() - hold_cpu0;
    hold_t0 = 0;
    if (ns < t) {
        return;
    }
    s = g_string_new(NULL);
    g_string_printf(s, "hold %" PRId64 "us cpu %" PRId64 "us acquired %s:%d",
                    ns / 1000, cpu / 1000, hold_file ? hold_file : "?",
                    hold_line);
    for (int i = 0; i < TOP && top[i].kind; i++) {
        describe(&top[i], buf, sizeof(buf));
        g_string_append(s, buf);
    }
#ifdef BQL_HOLD_BACKTRACE
    {
        void *frames[FRAMES];
        int n = backtrace(frames, FRAMES);

        g_string_append(s, " released");
        /* Frame 0 is this function. */
        for (int i = 1; i < n; i++) {
            bql_hold_symbolize(frames[i], buf, sizeof(buf));
            g_string_append_printf(s, " <%s", buf);
        }
    }
#endif
    emit(s->str);
}

void bql_hold_note(const char *kind, const void *code, const char *label,
                   uint64_t addr, int64_t ns, int64_t cpu_ns)
{
    int64_t t = bql_hold_threshold_ns();
    Item it = { ns, cpu_ns, kind, code, label, addr };
    char buf[256];

    if (t < 0) {
        return;
    }
    if (ns >= t) {
        g_autofree char *line = NULL;

        describe(&it, buf, sizeof(buf));
        line = g_strdup_printf("slow%s", buf);
        emit(line);
    }
    if (!hold_t0) {
        return;
    }
    for (int i = 0; i < TOP; i++) {
        if (!top[i].kind || ns > top[i].ns) {
            memmove(&top[i + 1], &top[i], (TOP - 1 - i) * sizeof(Item));
            top[i] = it;
            break;
        }
    }
}
