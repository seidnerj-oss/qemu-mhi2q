/*
 * QTest for the devices and memory of the mdm9607-modem machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define TCM_BASE        0x04400000
#define TCM_SIZE        0x00080000
#define DDR_BASE        0x80000000
#define PRNG_DATA_OUT   0x00022000
#define PRNG_STATUS     0x00022004
#define CHIP_VERSION    0x0194d000
#define UNMODELED       0x01900000

static void check_ram(uint64_t addr)
{
    writel(addr, 0x12345678);
    g_assert_cmphex(readl(addr), ==, 0x12345678);
    g_assert_cmphex(readb(addr), ==, 0x78);
}

static void test_memory(void)
{
    check_ram(TCM_BASE);
    check_ram(TCM_BASE + TCM_SIZE - 4);
    check_ram(DDR_BASE);
}

static void test_prng(void)
{
    uint32_t first = readl(PRNG_DATA_OUT);
    bool changed = false;

    g_assert_cmphex(readl(PRNG_STATUS) & 1, ==, 1);
    for (int i = 0; i < 8; i++) {
        changed |= readl(PRNG_DATA_OUT) != first;
    }
    g_assert_true(changed);
}

static void test_unmodeled(void)
{
    g_assert_cmphex(readl(UNMODELED), ==, 0);
    writel(UNMODELED, 0xa5a5a5a5);
    g_assert_cmphex(readl(UNMODELED), ==, 0xa5a5a5a5);
    g_assert_cmphex(readl(UNMODELED + 4), ==, 0);
    g_assert_cmphex(readl(CHIP_VERSION), ==, 0x20090000);
}

/* Accesses of every size share one 32-bit register. */
static void test_unmodeled_narrow(void)
{
    const uint32_t reg = UNMODELED + 0x10;

    writel(reg, 0x44332211);
    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(readb(reg + i), ==, 0x11 * (i + 1));
        g_assert_cmphex(readb(CHIP_VERSION + i), ==,
                        (0x20090000 >> (i * 8)) & 0xff);
    }
    g_assert_cmphex(readw(reg), ==, 0x2211);
    g_assert_cmphex(readw(reg + 2), ==, 0x4433);

    writeb(reg + 1, 0xaa);
    g_assert_cmphex(readl(reg), ==, 0x4433aa11);
    writew(reg + 2, 0xbbcc);
    g_assert_cmphex(readl(reg), ==, 0xbbccaa11);
}

/* This core has no vector registers to print. */
static void test_info_registers(void)
{
    g_autofree char *out = qtest_hmp(global_qtest, "info registers -a");

    g_assert_nonnull(strstr(out, "General Purpose Registers"));
    g_assert_null(strstr(out, "Vector Registers"));
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/mdm9607/memory", test_memory);
    qtest_add_func("/mdm9607/prng", test_prng);
    qtest_add_func("/mdm9607/unmodeled", test_unmodeled);
    qtest_add_func("/mdm9607/unmodeled-narrow", test_unmodeled_narrow);
    qtest_add_func("/mdm9607/info-registers", test_info_registers);
    qtest_start("-machine mdm9607-modem");
    ret = g_test_run();
    qtest_end();
    return ret;
}
