/*
 * QTest testcases for the mhi2-harman machine (Tegra 3)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

#define HOST1X_BASE         0x50000000u
#define HOST1X_DMAPUT       0x18
#define HOST1X_DMAGET       0x1c
#define HOST1X_DMACTRL      0x24
#define HOST1X_DMAINITGET   (1u << 2)
#define HOST1X_SYNCPT(id)   (0x3400 + (id) * 4)
#define HOST1X_INCR         0x3700      /* CPU increment, one bit per id */
#define HOST1X_CMDBUF       0x81000000u

#define DC_BASE             0x54200000u     /* DC-A */
#define DC_FRAME_NS         16666667

static QTestState *start(void)
{
    return qtest_init("-machine mhi2-harman -m 1G");
}

static uint32_t syncpt(QTestState *qts, unsigned id)
{
    return qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(id));
}

/* Run cmds on channel 0 from HOST1X_CMDBUF, with GET reset to the start. */
static void host1x_submit(QTestState *qts, const uint32_t *cmds, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        qtest_writel(qts, HOST1X_CMDBUF + i * 4, cmds[i]);
    }
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT, HOST1X_CMDBUF);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMACTRL, HOST1X_DMAINITGET);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMACTRL, 0);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT, HOST1X_CMDBUF + n * 4);
}

/*
 * Generic qtests (qom-test, device-introspect-test) start every machine
 * without -bios; the board must come up under qtest without firmware.
 */
static void test_no_bios(void)
{
    QTestState *qts = qtest_init("-machine mhi2-harman");
    QDict *resp = qtest_qmp(qts, "{ 'execute': 'query-status' }");

    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    qtest_quit(qts);
}

/*
 * NvDC flips end with a host DELAY_USEC before the window syncpoint
 * increment; the channel must run past the delay.
 */
static void test_host1x_delay(void)
{
    static const uint32_t cmds[] = {
        0x00000040,             /* SETCLASS host1x */
        0x20100001, 0x00000050, /* DELAY_USEC 80 */
        0x20000001, 0x00000005, /* INCR_SYNCPT 5 */
    };
    QTestState *qts = start();

    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    g_assert_cmphex(qtest_readl(qts, HOST1X_BASE + HOST1X_DMAGET), ==,
                    HOST1X_CMDBUF + sizeof(cmds));
    g_assert_cmpuint(syncpt(qts, 5), ==, 1);
    qtest_quit(qts);
}

/*
 * A WAIT_SYNCPT whose threshold is not met stops the channel. Once the
 * syncpoint is reached, the channel continues at the wait: the gather
 * commands before it (INCR_SYNCPT 1) must not run a second time.
 */
static void test_host1x_wait_resume_gather(void)
{
    const uint32_t gather = HOST1X_CMDBUF + 0x100;
    static const uint32_t gcmds[] = {
        0x10000001, 0x00000001, /* INCR_SYNCPT 1 */
        0x10080001, 0x02000001, /* WAIT_SYNCPT 2 >= 1 */
        0x10000001, 0x00000003, /* INCR_SYNCPT 3 */
    };
    const uint32_t cmds[] = {
        0x00000040,                         /* SETCLASS host1x */
        0x60000000 | ARRAY_SIZE(gcmds), gather,
    };
    QTestState *qts = start();

    for (unsigned i = 0; i < ARRAY_SIZE(gcmds); i++) {
        qtest_writel(qts, gather + i * 4, gcmds[i]);
    }
    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(syncpt(qts, 1), ==, 1);
    g_assert_cmpuint(syncpt(qts, 3), ==, 0);

    qtest_writel(qts, HOST1X_BASE + HOST1X_INCR, 1u << 2);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT,
                 HOST1X_CMDBUF + sizeof(cmds));
    g_assert_cmpuint(syncpt(qts, 1), ==, 1);
    g_assert_cmpuint(syncpt(qts, 3), ==, 1);
    g_assert_cmphex(qtest_readl(qts, HOST1X_BASE + HOST1X_DMAGET), ==,
                    HOST1X_CMDBUF + sizeof(cmds));
    qtest_quit(qts);
}

/*
 * The increment that meets the threshold resumes the channel by itself;
 * the guest does not write DMAPUT again.
 */
static void test_host1x_wait_resume_on_incr(void)
{
    static const uint32_t cmds[] = {
        0x00000040,                         /* SETCLASS host1x */
        0x10080001, 0x02000001,             /* WAIT_SYNCPT 2 >= 1 */
        0x10000001, 0x00000003,             /* INCR_SYNCPT 3 */
    };
    QTestState *qts = start();

    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(syncpt(qts, 3), ==, 0);
    qtest_writel(qts, HOST1X_BASE + HOST1X_INCR, 1u << 2);
    g_assert_cmpuint(syncpt(qts, 3), ==, 1);
    g_assert_cmphex(qtest_readl(qts, HOST1X_BASE + HOST1X_DMAGET), ==,
                    HOST1X_CMDBUF + sizeof(cmds));
    qtest_quit(qts);
}

/* The same within one MASK opcode: its first data word must not rerun. */
static void test_host1x_wait_resume_mask(void)
{
    static const uint32_t cmds[] = {
        0x00000040,                         /* SETCLASS host1x */
        0x30000101,                         /* MASK: methods 0 and 8 */
        0x00000001,                         /*   INCR_SYNCPT 1 */
        0x02000001,                         /*   WAIT_SYNCPT 2 >= 1 */
        0x10000001, 0x00000003,             /* INCR_SYNCPT 3 */
    };
    QTestState *qts = start();

    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(syncpt(qts, 1), ==, 1);
    g_assert_cmpuint(syncpt(qts, 3), ==, 0);

    qtest_writel(qts, HOST1X_BASE + HOST1X_INCR, 1u << 2);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT,
                 HOST1X_CMDBUF + sizeof(cmds));
    g_assert_cmpuint(syncpt(qts, 1), ==, 1);
    g_assert_cmpuint(syncpt(qts, 3), ==, 1);
    qtest_quit(qts);
}

/*
 * Run cmds on channel ch from buffer buf with one memwrite and one DMAPUT.
 * The commands are little-endian words, as the CPU stores them.
 */
static void host1x_submit_at(QTestState *qts, unsigned ch, uint32_t buf,
                             const uint32_t *cmds, unsigned n)
{
    uint32_t base = HOST1X_BASE + ch * 0x4000;
    g_autofree uint32_t *le = g_new(uint32_t, n);

    for (unsigned i = 0; i < n; i++) {
        le[i] = cpu_to_le32(cmds[i]);
    }
    qtest_memwrite(qts, buf, le, n * 4);
    qtest_writel(qts, base + HOST1X_DMAPUT, buf);
    qtest_writel(qts, base + HOST1X_DMACTRL, HOST1X_DMAINITGET);
    qtest_writel(qts, base + HOST1X_DMACTRL, 0);
    qtest_writel(qts, base + HOST1X_DMAPUT, buf + n * 4);
}

/* More INCR_SYNCPT 6 words than one run's 4096-word budget covers. */
#define BUDGET_INCRS        2100

static uint32_t *budget_incrs(uint32_t *p)
{
    for (unsigned i = 0; i < BUDGET_INCRS; i++) {
        *p++ = 0x10000001;                  /* INCR_SYNCPT 6 */
        *p++ = 0x00000006;
    }
    return p;
}

/*
 * A channel that uses up its per-run budget stops, and must continue on
 * its own: the guest writes DMAPUT once and then only waits on a syncpoint.
 */
static void test_host1x_budget_resume(void)
{
    g_autofree uint32_t *cmds = g_new(uint32_t, 1 + 2 * BUDGET_INCRS + 2);
    uint32_t *p = cmds;
    QTestState *qts = start();
    unsigned n;

    *p++ = 0x00000040;                      /* SETCLASS host1x */
    p = budget_incrs(p);
    *p++ = 0x10000001;                      /* INCR_SYNCPT 5 */
    *p++ = 0x00000005;
    n = p - cmds;
    host1x_submit_at(qts, 0, HOST1X_CMDBUF, cmds, n);
    g_assert_cmpuint(syncpt(qts, 6), <, BUDGET_INCRS);
    g_assert_cmpuint(syncpt(qts, 5), ==, 0);

    qtest_clock_step(qts, 1000000);
    g_assert_cmpuint(syncpt(qts, 6), ==, BUDGET_INCRS);
    g_assert_cmpuint(syncpt(qts, 5), ==, 1);
    g_assert_cmphex(qtest_readl(qts, HOST1X_BASE + HOST1X_DMAGET), ==,
                    HOST1X_CMDBUF + n * 4);
    qtest_quit(qts);
}

/* The same with the budget running out inside a gather (depth 1). */
static void test_host1x_budget_resume_gather(void)
{
    const uint32_t gather = HOST1X_CMDBUF + 0x10000;
    g_autofree uint32_t *g = g_new(uint32_t, 2 * BUDGET_INCRS);
    const uint32_t cmds[] = {
        0x00000040,                                 /* SETCLASS host1x */
        0x60000000 | (2 * BUDGET_INCRS), gather,    /* GATHER */
        0x10000001, 0x00000005,                     /* INCR_SYNCPT 5 */
    };
    QTestState *qts = start();

    budget_incrs(g);
    for (unsigned i = 0; i < 2 * BUDGET_INCRS; i++) {
        g[i] = cpu_to_le32(g[i]);
    }
    qtest_memwrite(qts, gather, g, 2 * BUDGET_INCRS * 4);
    host1x_submit_at(qts, 0, HOST1X_CMDBUF, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(syncpt(qts, 5), ==, 0);

    qtest_clock_step(qts, 1000000);
    g_assert_cmpuint(syncpt(qts, 6), ==, BUDGET_INCRS);
    g_assert_cmpuint(syncpt(qts, 5), ==, 1);
    qtest_quit(qts);
}

/*
 * A channel stopped on an MLOCK another channel holds continues when that
 * channel releases the lock, without another DMAPUT.
 */
static void test_host1x_mlock_handoff(void)
{
    static const uint32_t holder[] = {
        0x00000040,                         /* SETCLASS host1x */
        0xe0000000,                         /* MLOCK acquire 0 */
        0x10080001, 0x07000001,             /* WAIT_SYNCPT 7 >= 1 */
        0xe1000000,                         /* MLOCK release 0 */
    };
    static const uint32_t waiter[] = {
        0x00000040,
        0xe0000000,                         /* MLOCK acquire 0 */
        0x10000001, 0x00000008,             /* INCR_SYNCPT 8 */
        0xe1000000,
    };
    QTestState *qts = start();

    host1x_submit_at(qts, 0, HOST1X_CMDBUF, holder, ARRAY_SIZE(holder));
    host1x_submit_at(qts, 1, HOST1X_CMDBUF + 0x1000, waiter,
                     ARRAY_SIZE(waiter));
    g_assert_cmpuint(syncpt(qts, 8), ==, 0);

    qtest_writel(qts, HOST1X_BASE + HOST1X_INCR, 1u << 7);
    g_assert_cmpuint(syncpt(qts, 8), ==, 1);
    g_assert_cmphex(qtest_readl(qts, HOST1X_BASE + 0x4000 + HOST1X_DMAGET), ==,
                    HOST1X_CMDBUF + 0x1000 + sizeof(waiter));
    qtest_quit(qts);
}

/*
 * A frame-done INCR_SYNCPT fires at the next frame. When the increment
 * drained at a frame end wakes a channel that queues the next frame-done
 * increment on the same syncpoint, that one belongs to the following
 * frame, not to the frame being drained.
 */
static void test_dc_frame_syncpt_per_frame(void)
{
    static const uint32_t cmds[] = {
        0x00000040,                         /* SETCLASS host1x */
        0x10080001, 0x04000001,             /* WAIT_SYNCPT 4 >= 1 */
        0x00001c00,                         /* SETCLASS DC */
        0x10000001, 0x00000104,             /* frame-done INCR_SYNCPT 4 */
        0x00000040,
        0x10080001, 0x04000002,             /* WAIT_SYNCPT 4 >= 2 */
        0x00001c00,
        0x10000001, 0x00000104,
        0x00000040,
        0x10080001, 0x04000003,             /* WAIT_SYNCPT 4 >= 3 */
        0x10000001, 0x00000005,             /* INCR_SYNCPT 5 */
    };
    QTestState *qts = start();

    qtest_writel(qts, DC_BASE + 0x032 * 4, 0x20);    /* frame timer on */
    qtest_writel(qts, DC_BASE + 0x000 * 4, 0x104);   /* first increment */
    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(syncpt(qts, 4), ==, 0);

    for (unsigned frame = 1; frame <= 3; frame++) {
        qtest_clock_step(qts, DC_FRAME_NS);
        g_assert_cmpuint(syncpt(qts, 4), ==, frame);
        g_assert_cmpuint(syncpt(qts, 5), ==, frame == 3);
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/mhi2-harman/no-bios", test_no_bios);
    qtest_add_func("/mhi2-harman/host1x/delay-usec", test_host1x_delay);
    qtest_add_func("/mhi2-harman/host1x/wait-resume-gather",
                   test_host1x_wait_resume_gather);
    qtest_add_func("/mhi2-harman/host1x/wait-resume-mask",
                   test_host1x_wait_resume_mask);
    qtest_add_func("/mhi2-harman/host1x/wait-resume-on-incr",
                   test_host1x_wait_resume_on_incr);
    qtest_add_func("/mhi2-harman/host1x/budget-resume",
                   test_host1x_budget_resume);
    qtest_add_func("/mhi2-harman/host1x/budget-resume-gather",
                   test_host1x_budget_resume_gather);
    qtest_add_func("/mhi2-harman/host1x/mlock-handoff",
                   test_host1x_mlock_handoff);
    qtest_add_func("/mhi2-harman/dc/frame-syncpt-per-frame",
                   test_dc_frame_syncpt_per_frame);

    return g_test_run();
}
