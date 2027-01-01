/*
 * QTest for the mdm9607-linux machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/timer.h"

#define MACHINE         "-machine mdm9607-linux"

#define SMEM_BASE       0x87d00000
#define SMEM_INFO_REG   0x0193d000
#define IPC_REG         0x0b011008

/* Interrupt 168 of the devices is number 200 of the controller. */
#define GIC_PENDING     0x0b000218
#define GIC_CONFIG      0x0b000c30
#define RPM_PENDING     (1u << 8)
#define RPM_EDGE        (1u << 17)

#define TIMER_FRAME     0x0b021000
#define UART            0x078b0000
#define BOARD_SHARED    0x8ff00000

/* The RPM opens its half of the channel as soon as Linux starts to. */
static void test_rpm_channel(void)
{
    QTestState *qts = qtest_init(MACHINE);
    uint32_t info = qtest_readl(qts, SMEM_INFO_REG);
    uint32_t entry = SMEM_BASE + 0xd0 + 16 * 16;
    uint32_t client, rpm;

    g_assert_cmphex(qtest_readl(qts, info), ==, 0x49494953);
    g_assert_cmphex(qtest_readl(qts, info + 8), ==, SMEM_BASE);
    g_assert_cmpuint(qtest_readl(qts, entry), ==, 1);
    client = SMEM_BASE + qtest_readl(qts, entry + 4);
    rpm = client + 44;
    qtest_writel(qts, GIC_CONFIG, RPM_EDGE);

    qtest_writel(qts, IPC_REG, 1);
    g_assert_cmpuint(qtest_readl(qts, rpm), ==, 1);
    g_assert_cmphex(qtest_readl(qts, GIC_PENDING) & RPM_PENDING, ==, 0);

    qtest_writel(qts, client, 1);
    qtest_writel(qts, IPC_REG, 1);
    g_assert_cmpuint(qtest_readl(qts, rpm), ==, 2);
    g_assert_cmphex(qtest_readl(qts, GIC_PENDING) & RPM_PENDING, ==,
                    RPM_PENDING);
    qtest_quit(qts);
}

static void test_clocks(void)
{
    const uint32_t gcc = 0x01800000;
    QTestState *qts = qtest_init(MACHINE);

    /* A branch reports that it is off until it is turned on. */
    g_assert_cmphex(qtest_readl(qts, gcc + 0x5020), ==, 1u << 31);
    qtest_writel(qts, gcc + 0x5020, 1);
    g_assert_cmphex(qtest_readl(qts, gcc + 0x5020), ==, 1);
    /* A root clock takes its configuration at once. */
    qtest_writel(qts, gcc + 0x5000, 3);
    g_assert_cmphex(qtest_readl(qts, gcc + 0x5000), ==, 2);
    /* The PLL locks when it gets a vote. */
    g_assert_cmphex(qtest_readl(qts, gcc + 0x21000), ==, 0);
    qtest_writel(qts, gcc + 0x45000, 1);
    g_assert_cmphex(qtest_readl(qts, gcc + 0x21000), ==, 1u << 30);
    qtest_quit(qts);
}

/* The virtual count of the memory-mapped timer is the physical one. */
static void test_timer(void)
{
    QTestState *qts = qtest_init(MACHINE);
    uint32_t start = qtest_readl(qts, TIMER_FRAME + 8);

    qtest_clock_step(qts, NANOSECONDS_PER_SECOND);
    g_assert_cmpuint(qtest_readl(qts, TIMER_FRAME + 8) - start, ==, 19200000);
    g_assert_cmpuint(qtest_readl(qts, TIMER_FRAME), ==,
                     qtest_readl(qts, TIMER_FRAME + 8));
    g_assert_cmpuint(qtest_readl(qts, TIMER_FRAME + 12), ==, 0);
    qtest_quit(qts);
}

/* The serial port sends through its version 1.4 registers. */
static void test_uart(void)
{
    g_autofree char *path = NULL;
    g_autofree char *out = NULL;
    QTestState *qts;
    size_t len;
    int fd = g_file_open_tmp("mdm9607-XXXXXX.txt", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qts = qtest_initf(MACHINE " -serial file:%s", path);
    qtest_writel(qts, UART + 0xa8, 1 << 2);     /* enable the transmitter */
    qtest_writel(qts, UART + 0x40, 3);
    qtest_writel(qts, UART + 0x100, 0x00434241);
    qtest_quit(qts);
    g_assert_true(g_file_get_contents(path, &out, &len, NULL));
    unlink(path);
    g_assert_cmpuint(len, ==, 3);
    g_assert_cmpstr(out, ==, "ABC");
}

/*
 * The second shared region gives both serial ports to the console, and has the
 * region that the modem needs.
 */
static void test_board_shared(void)
{
    QTestState *qts = qtest_init(MACHINE);
    uint32_t versions = BOARD_SHARED + 16;
    uint32_t table, entry, board, modem;

    g_assert_cmphex(qtest_readl(qts, BOARD_SHARED), ==, 0x5345524d);
    g_assert_cmphex(qtest_readl(qts, versions), ==, 0x01000001);
    table = versions + qtest_readl(qts, versions + 4) + 8;
    g_assert_cmphex(qtest_readl(qts, table), ==, 0x01000002);
    entry = table + 16 + 21 * 16;
    g_assert_cmpuint(qtest_readl(qts, entry), ==, 1);
    board = BOARD_SHARED + qtest_readl(qts, entry + 4);
    g_assert_cmphex(qtest_readl(qts, board), ==, 0x01000015);
    g_assert_cmphex(qtest_readw(qts, board + 16 + 8), ==, 0x1010);
    /* The region of the modem: its length is not a multiple of 4. */
    entry = table + 16 + 15 * 16;
    g_assert_cmpuint(qtest_readl(qts, entry), ==, 1);
    modem = BOARD_SHARED + qtest_readl(qts, entry + 4);
    g_assert_cmphex(qtest_readl(qts, modem), ==, 0x0100000f);
    g_assert_cmphex(qtest_readl(qts, modem + 12), ==, 0x159);
    g_assert_cmphex(qtest_readl(qts, modem + 4), ==, 0x15c + 12);
    g_assert_cmphex(qtest_readl(qts, entry + 8), ==, 0x15c + 20);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/mdm9607-linux/rpm-channel", test_rpm_channel);
    qtest_add_func("/mdm9607-linux/clocks", test_clocks);
    qtest_add_func("/mdm9607-linux/timer", test_timer);
    qtest_add_func("/mdm9607-linux/uart", test_uart);
    qtest_add_func("/mdm9607-linux/board-shared", test_board_shared);
    return g_test_run();
}
