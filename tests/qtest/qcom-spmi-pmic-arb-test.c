/*
 * QTest for the Qualcomm SPMI PMIC arbiter and the PMIC behind it, on the
 * mdm9607-modem machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define CORE            0x0200f000
#define TABLE           (CORE + 0x800)
#define CHNLS           0x02400000
#define OBSRVR          0x02c00000
#define CHANNELS        128
#define NO_CHANNEL      CHANNELS

#define CMD             0x00
#define STATUS          0x08
#define WDATA0          0x10
#define WDATA1          0x14
#define RDATA0          0x18
#define RDATA1          0x1c

#define DONE            1
#define FAILURE         2
#define DENIED          4

#define OP_EXT_WRITEL   0
#define OP_EXT_READL    1
#define OP_RESET        3
#define OP_ZERO_WRITE   16

#define MODEM_EE        2
#define GPIO            0xc0

static unsigned find_channel(unsigned slave, unsigned periph)
{
    unsigned found = NO_CHANNEL;

    for (unsigned i = 0; i < CHANNELS; i++) {
        if (readl(TABLE + i * 4) == (slave << 16 | periph << 8)) {
            g_assert_cmpuint(found, ==, NO_CHANNEL);
            found = i;
        }
    }
    return found;
}

static uint32_t channel_reg(uint32_t base, unsigned chan, unsigned ee)
{
    return base + chan * 0x8000 + ee * 0x1000;
}

static uint32_t command(uint32_t chan, unsigned op, uint8_t reg, unsigned len)
{
    writel(chan + CMD, op << 27 | reg << 4 | (len - 1));
    return readl(chan + STATUS);
}

static void test_identity(void)
{
    uint32_t c = channel_reg(OBSRVR, find_channel(0, 1), MODEM_EE);

    g_assert_cmphex(readl(CORE) >> 16, ==, 0x2001);
    /* An idle channel reads as done. */
    g_assert_cmphex(readl(c + STATUS), ==, DONE);
    g_assert_cmphex(command(c, OP_EXT_READL, 4, 2), ==, DONE);
    g_assert_cmphex(readl(c + RDATA0), ==, 0x0351);

    /* The identity is read-only. */
    c = channel_reg(CHNLS, find_channel(0, 1), MODEM_EE);
    writel(c + WDATA0, 0xffffffff);
    g_assert_cmphex(command(c, OP_EXT_WRITEL, 4, 2), ==, DONE);
    g_assert_cmphex(command(c, OP_EXT_READL, 4, 2), ==, DONE);
    g_assert_cmphex(readl(c + RDATA0), ==, 0x0351);
}

static void test_registers(void)
{
    unsigned chan = find_channel(0, GPIO);
    uint32_t w = channel_reg(CHNLS, chan, MODEM_EE);
    uint32_t r = channel_reg(OBSRVR, chan, MODEM_EE);

    writel(w + WDATA0, 0x44332211);
    writel(w + WDATA1, 0x88776655);
    g_assert_cmphex(command(w, OP_EXT_WRITEL, 0x40, 8), ==, DONE);

    /* The bytes after the requested ones read as zero. */
    for (unsigned len = 1; len <= 8; len++) {
        uint64_t want = 0x8877665544332211 & (UINT64_MAX >> (64 - len * 8));

        g_assert_cmphex(command(r, OP_EXT_READL, 0x40, len), ==, DONE);
        g_assert_cmphex(readl(r + RDATA0), ==, (uint32_t)want);
        g_assert_cmphex(readl(r + RDATA1), ==, want >> 32);
    }

    /* A write changes only the bytes it names. */
    writel(w + WDATA0, 0xffffffaa);
    g_assert_cmphex(command(w, OP_EXT_WRITEL, 0x41, 1), ==, DONE);
    g_assert_cmphex(command(w, OP_ZERO_WRITE, 0x42, 1), ==, DONE);
    g_assert_cmphex(command(r, OP_EXT_READL, 0x40, 4), ==, DONE);
    g_assert_cmphex(readl(r + RDATA0), ==, 0x4400aa11);

    /* Another peripheral and another environment see none of this. */
    g_assert_cmphex(readl(channel_reg(OBSRVR, chan, 0) + RDATA0), ==, 0);
    r = channel_reg(OBSRVR, find_channel(0, GPIO + 1), MODEM_EE);
    g_assert_cmphex(command(r, OP_EXT_READL, 0x40, 4), ==, DONE);
    g_assert_cmphex(readl(r + RDATA0), ==, 0);

    qtest_system_reset(global_qtest);
    r = channel_reg(OBSRVR, chan, MODEM_EE);
    g_assert_cmphex(readl(r + STATUS), ==, DONE);
    g_assert_cmphex(command(r, OP_EXT_READL, 0x40, 4), ==, DONE);
    g_assert_cmphex(readl(r + RDATA0), ==, 0);
}

static void test_errors(void)
{
    unsigned chan = find_channel(0, GPIO);
    uint32_t r = channel_reg(OBSRVR, chan, MODEM_EE);

    writel(r + WDATA0, 0x55);
    g_assert_cmphex(command(r, OP_EXT_WRITEL, 0x50, 1), ==, DONE | DENIED);
    g_assert_cmphex(command(r, OP_RESET, 0, 1), ==, DONE | FAILURE);
    g_assert_cmphex(command(r, OP_EXT_READL, 0x50, 1), ==, DONE);
    g_assert_cmphex(readl(r + RDATA0), ==, 0);

    /* Channels that no peripheral uses */
    g_assert_cmpuint(find_channel(2, 1), ==, NO_CHANNEL);
    g_assert_cmphex(readl(TABLE + (CHANNELS - 1) * 4), ==, 0);
    r = channel_reg(OBSRVR, CHANNELS - 1, MODEM_EE);
    g_assert_cmphex(command(r, OP_EXT_READL, 4, 2), ==, DONE | FAILURE);
    g_assert_cmphex(readl(r + RDATA0), ==, 0);
    r = channel_reg(OBSRVR, CHANNELS, 0);
    g_assert_cmphex(command(r, OP_EXT_READL, 4, 2), ==, 0);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/qcom-spmi-pmic-arb/identity", test_identity);
    qtest_add_func("/qcom-spmi-pmic-arb/registers", test_registers);
    qtest_add_func("/qcom-spmi-pmic-arb/errors", test_errors);
    qtest_start("-machine mdm9607-modem");
    ret = g_test_run();
    qtest_end();
    return ret;
}
