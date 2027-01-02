/*
 * QTest for the Qualcomm SPMI PMIC arbiter and the PMIC behind it, on the
 * mdm9607-modem machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"
#include "qemu/bitops.h"

#define CORE            0x0200f000
#define TABLE           (CORE + 0x800)
#define CHNLS           0x02400000
#define OBSRVR          0x02c00000
#define INTR            0x03800000
#define INTR_SUMMARY    0x03900000
#define OWNER           0x0200a700
#define TREE            0x0200ab00
#define L2VIC_PENDING2  0x04110508
#define PMIC_LINE       (1u << (75 - 64))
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
#define VADC_MODEM      0x32
#define RTC             0x60
#define RTC_ALARM       0x61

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

static void reg_write(unsigned chan, uint8_t reg, uint8_t val)
{
    uint32_t c = channel_reg(CHNLS, chan, MODEM_EE);

    writel(c + WDATA0, val);
    g_assert_cmphex(command(c, OP_EXT_WRITEL, reg, 1), ==, DONE);
}

static uint32_t reg_read(unsigned chan, uint8_t reg, unsigned len)
{
    uint32_t c = channel_reg(OBSRVR, chan, MODEM_EE);

    g_assert_cmphex(command(c, OP_EXT_READL, reg, len), ==, DONE);
    return readl(c + RDATA0);
}

static uint32_t vadc_measure(unsigned chan, uint8_t input)
{
    reg_write(chan, 0x48, input);
    reg_write(chan, 0x52, 0x80);
    return reg_read(chan, 0x60, 2);
}

static void test_vadc(void)
{
    unsigned chan = find_channel(0, VADC_MODEM);

    qtest_system_reset(global_qtest);
    g_assert_cmphex(reg_read(chan, 4, 1), ==, 8);

    /* Nothing happens while it is off. */
    g_assert_cmphex(vadc_measure(chan, 0x0f), ==, 0);
    g_assert_cmphex(reg_read(chan, 0x08, 1), ==, 0);

    /* The references are what guests calibrate with. */
    reg_write(chan, 0x46, 0x80);
    g_assert_cmphex(vadc_measure(chan, 0x0f), ==, 0xa800);
    g_assert_cmphex(vadc_measure(chan, 0x0e), ==, 0x6000);
    g_assert_cmphex(vadc_measure(chan, 0x09), ==, 0x6000 + 6400);
    g_assert_cmphex(vadc_measure(chan, 0x0a), ==, 0x6000 + 12800);
    g_assert_cmphex(vadc_measure(chan, 0x30), ==, 0x6000 + 9216);
    g_assert_cmphex(reg_read(chan, 0x08, 1), ==, 1);

    /* The result is read-only. */
    reg_write(chan, 0x60, 0x55);
    reg_write(chan, 0x61, 0x55);
    g_assert_cmphex(reg_read(chan, 0x60, 2), ==, 0x6000 + 9216);
}

static bool pmic_line(void)
{
    return readl(L2VIC_PENDING2) & PMIC_LINE;
}

static void test_interrupts(void)
{
    unsigned chan = find_channel(0, VADC_MODEM);
    uint32_t intr = INTR + chan * 0x1000;
    uint32_t summary = INTR_SUMMARY + chan / 32 * 4;

    qtest_system_reset(global_qtest);
    g_assert_cmpuint(readl(OWNER + chan * 4), ==, MODEM_EE);
    reg_write(chan, 0x46, 0x80);

    /* A disabled interrupt is not latched. */
    vadc_measure(chan, 0x0f);
    g_assert_cmphex(reg_read(chan, 0x18, 1), ==, 0);
    g_assert_cmphex(readl(intr + 4), ==, 0);

    /* The enable bits are set and cleared one by one. */
    reg_write(chan, 0x15, 0x03);
    reg_write(chan, 0x15, 0x04);
    reg_write(chan, 0x16, 0x02);
    g_assert_cmphex(reg_read(chan, 0x15, 2), ==, 0x0505);

    /* The arbiter shows it, but passes it on only if its own bit allows. */
    vadc_measure(chan, 0x0f);
    g_assert_cmphex(reg_read(chan, 0x18, 1), ==, 1);
    g_assert_cmphex(readl(intr + 4), ==, 1);
    g_assert_cmphex(readl(summary + MODEM_EE * 0x1000), ==, 0);
    writel(intr, 1);
    g_assert_cmphex(readl(summary + MODEM_EE * 0x1000), ==, 1u << chan % 32);
    g_assert_cmphex(readl(summary), ==, 0);
    g_assert_true(pmic_line());

    writel(intr + 8, 1);
    g_assert_cmphex(readl(intr + 4), ==, 0);
    g_assert_cmphex(readl(summary + MODEM_EE * 0x1000), ==, 0);
    g_assert_false(pmic_line());
    g_assert_cmphex(reg_read(chan, 0x18, 1), ==, 1);
    reg_write(chan, 0x14, 1);
    g_assert_cmphex(reg_read(chan, 0x18, 1), ==, 0);

    vadc_measure(chan, 0x0f);
    g_assert_cmphex(readl(intr + 4), ==, 1);
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(intr + 4), ==, 0);
    g_assert_false(pmic_line());
}

static void rtc_step(unsigned seconds)
{
    clock_step(seconds * 1000000000LL);
}

static void test_rtc(void)
{
    unsigned rtc = find_channel(0, RTC);
    unsigned alarm = find_channel(0, RTC_ALARM);
    uint32_t intr = INTR + alarm * 0x1000;
    uint32_t start;

    qtest_system_reset(global_qtest);
    g_assert_cmphex(reg_read(rtc, 5, 1), ==, 1);
    g_assert_cmphex(reg_read(alarm, 5, 1), ==, 3);

    /* It runs from the start, and a reset does not stop it. */
    start = reg_read(rtc, 0x48, 4);
    rtc_step(300);
    g_assert_cmpuint(reg_read(rtc, 0x48, 4), ==, start + 300);
    qtest_system_reset(global_qtest);
    g_assert_cmpuint(reg_read(rtc, 0x48, 4), ==, start + 300);

    /* The guest can set it, and stop it. */
    for (unsigned i = 0; i < 4; i++) {
        reg_write(rtc, 0x40 + i, 0x12345678 >> i * 8);
    }
    g_assert_cmphex(reg_read(rtc, 0x48, 4), ==, 0x12345678);
    reg_write(rtc, 0x48, 0);
    g_assert_cmphex(reg_read(rtc, 0x48, 4), ==, 0x12345678);
    reg_write(rtc, 0x46, 0);
    rtc_step(5);
    g_assert_cmphex(reg_read(rtc, 0x48, 4), ==, 0x12345678);
    reg_write(rtc, 0x46, 0x80);
    rtc_step(5);
    g_assert_cmphex(reg_read(rtc, 0x48, 4), ==, 0x1234567d);

    /* The alarm goes off at its time, if it is on. */
    writel(intr, 1);
    reg_write(alarm, 0x15, 2);
    for (unsigned i = 0; i < 4; i++) {
        reg_write(alarm, 0x40 + i, 0x12345687 >> i * 8);
    }
    rtc_step(20);
    g_assert_cmphex(readl(intr + 4), ==, 0);
    reg_write(alarm, 0x40, 0x9b);
    reg_write(alarm, 0x46, 0x80);
    rtc_step(9);
    g_assert_cmphex(readl(intr + 4), ==, 0);
    rtc_step(1);
    g_assert_cmphex(readl(intr + 4), ==, 2);
    g_assert_cmphex(reg_read(alarm, 0x10, 1), ==, 2);
    g_assert_true(pmic_line());

    /* After that, its time is over. */
    reg_write(alarm, 0x48, 1);
    reg_write(alarm, 0x14, 2);
    writel(intr + 8, 2);
    g_assert_cmphex(reg_read(alarm, 0x10, 1), ==, 0);
    g_assert_false(pmic_line());
    rtc_step(5);
    reg_write(alarm, 0x46, 0x80);
    rtc_step(5);
    g_assert_cmphex(readl(intr + 4), ==, 0);
}

/* The tree of peripheral numbers leads to the same channels as the table. */
static void test_tree(void)
{
    unsigned count = 0;

    for (unsigned i = 0; i < CHANNELS; i++) {
        uint32_t ppid = readl(TABLE + i * 4) >> 8;
        unsigned next = 0, steps = 0;
        bool is_word = ppid != 0;

        count += is_word;
        while (is_word) {
            uint32_t word = readl(TREE + next * 4);

            g_assert_cmpuint(steps++, <, 12);
            if (extract32(ppid, word >> 18, 1)) {
                is_word = extract32(word, 8, 1);
                next = extract32(word, 0, 8);
            } else {
                is_word = extract32(word, 17, 1);
                next = extract32(word, 9, 8);
            }
        }
        if (ppid) {
            g_assert_cmpuint(next, ==, i);
        }
    }
    g_assert_cmpuint(count, >, 10);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/qcom-spmi-pmic-arb/identity", test_identity);
    qtest_add_func("/qcom-spmi-pmic-arb/tree", test_tree);
    qtest_add_func("/qcom-spmi-pmic-arb/registers", test_registers);
    qtest_add_func("/qcom-spmi-pmic-arb/errors", test_errors);
    qtest_add_func("/qcom-spmi-pmic-arb/vadc", test_vadc);
    qtest_add_func("/qcom-spmi-pmic-arb/interrupts", test_interrupts);
    qtest_add_func("/qcom-spmi-pmic-arb/rtc", test_rtc);
    qtest_start("-machine mdm9607-modem");
    ret = g_test_run();
    qtest_end();
    return ret;
}
