/*
 * BQL hold recorder (util/bql-hold.c) checks.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bql-hold.h"

#define THRESHOLD_US 20000

static char *log_path;
static size_t log_seen;

/* Lines the recorder wrote since the previous call. */
static char *new_log(void)
{
    g_autofree char *all = NULL;
    size_t len = 0;
    char *fresh;

    g_assert_true(g_file_get_contents(log_path, &all, &len, NULL));
    g_assert_cmpuint(len, >=, log_seen);
    fresh = g_strndup(all + log_seen, len - log_seen);
    log_seen = len;
    return fresh;
}

static void timer_cb(void *opaque)
{
}

static void test_long_hold_logs_site_and_top_callbacks(void)
{
    g_autofree char *out = NULL;
    const char *hold;

    bql_hold_begin("dev/site.c", 42);
    bql_hold_note("timer", (const void *)timer_cb, NULL, 0, 1000000, 1000000);
    bql_hold_note("mmio-read", NULL, "regs", 0x10, 3000000, 3000000);
    bql_hold_note("bh", (const void *)timer_cb, NULL, 0, 2000000, 2000000);
    bql_hold_note("fd-read", (const void *)timer_cb, NULL, 0, 500000, 500000);
    g_usleep(THRESHOLD_US * 3 / 2);
    bql_hold_end();

    out = new_log();
    hold = strstr(out, " hold ");
    g_assert_nonnull(hold);
    g_assert_nonnull(strstr(hold, " acquired dev/site.c:42 "));
    /* The three longest callbacks, longest first; the fourth is dropped. */
    g_assert_nonnull(strstr(hold, " mmio-read=regs+0x10:3000us,cpu3000us bh="));
    g_assert_nonnull(strstr(hold, ":2000us,cpu2000us timer="));
    g_assert_nonnull(strstr(hold, ":1000us,cpu1000us released <"));
    g_assert_null(strstr(hold, "fd-read"));
    g_assert_null(strstr(out, " slow "));
}

static void test_short_hold_is_silent(void)
{
    g_autofree char *out = NULL;

    bql_hold_begin("dev/site.c", 7);
    bql_hold_note("timer", (const void *)timer_cb, NULL, 0, 1000, 1000);
    bql_hold_end();

    out = new_log();
    g_assert_cmpstr(out, ==, "");
}

static void test_slow_callback_logged_alone(void)
{
    g_autofree char *out = NULL;

    /* Outside any hold: only a callback over the threshold is logged. */
    bql_hold_note("mmio-write", NULL, "fast", 0x4, 1000, 1000);
    bql_hold_note("mmio-write", NULL, "dc", 0x32, THRESHOLD_US * 1000LL * 2,
                  5000);

    out = new_log();
    g_assert_nonnull(strstr(out, " slow mmio-write=dc+0x32:40000us,cpu5us\n"));
    g_assert_null(strstr(out, "fast"));
    g_assert_null(strstr(out, " hold "));
}

static void test_contributors_reset_per_hold(void)
{
    g_autofree char *out = NULL;

    bql_hold_begin("a.c", 1);
    bql_hold_note("bh", (const void *)timer_cb, NULL, 0, 5000000, 5000000);
    bql_hold_end();
    new_log();

    bql_hold_begin("b.c", 2);
    g_usleep(THRESHOLD_US * 3 / 2);
    bql_hold_end();

    out = new_log();
    g_assert_nonnull(strstr(out, "acquired b.c:2 released <"));
    g_assert_null(strstr(out, "bh="));
}

/* A hold spent sleeping (blocked) shows wall time but almost no CPU. */
static void test_blocked_hold_reports_low_cpu(void)
{
    g_autofree char *out = NULL;
    long long wall = -1, cpu = -1;
    const char *hold;

    bql_hold_begin("dev/wait.c", 9);
    g_usleep(THRESHOLD_US * 2);
    bql_hold_end();

    out = new_log();
    hold = strstr(out, " hold ");
    g_assert_nonnull(hold);
    g_assert_cmpint(sscanf(hold, " hold %lldus cpu %lldus", &wall, &cpu),
                    ==, 2);
    g_assert_cmpint(wall, >=, THRESHOLD_US * 2);
    g_assert_cmpint(cpu, >=, 0);
    g_assert_cmpint(cpu, <, wall / 4);
}

static void test_end_without_begin_is_silent(void)
{
    g_autofree char *out = NULL;

    bql_hold_end();
    out = new_log();
    g_assert_cmpstr(out, ==, "");
}

int main(int argc, char **argv)
{
    g_autofree char *dir = g_dir_make_tmp("bql-hold-XXXXXX", NULL);
    g_autofree char *us = g_strdup_printf("%d", THRESHOLD_US);
    int ret;

    g_assert_nonnull(dir);
    log_path = g_build_filename(dir, "log", NULL);
    g_setenv("MHI2_BQL_HOLD_US", us, true);
    g_setenv("MHI2_BQL_HOLD_LOG", log_path, true);
    /* Opens (creates) the log; the directory is fresh, so it starts empty. */
    g_assert_cmpint(bql_hold_threshold_ns(), ==, THRESHOLD_US * 1000LL);

    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/bql-hold/long-hold",
                    test_long_hold_logs_site_and_top_callbacks);
    g_test_add_func("/bql-hold/short-hold", test_short_hold_is_silent);
    g_test_add_func("/bql-hold/slow-callback", test_slow_callback_logged_alone);
    g_test_add_func("/bql-hold/reset-per-hold",
                    test_contributors_reset_per_hold);
    g_test_add_func("/bql-hold/blocked-hold",
                    test_blocked_hold_reports_low_cpu);
    g_test_add_func("/bql-hold/end-without-begin",
                    test_end_without_begin_is_silent);
    ret = g_test_run();

    unlink(log_path);
    rmdir(dir);
    g_free(log_path);
    return ret;
}
