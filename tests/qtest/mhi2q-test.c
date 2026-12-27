/*
 * QTest testcases for the mhi2q machine (APQ8064 SoC devices)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/un.h>
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/units.h"

#define UART_GSBI4      0x16340000
#define UART_GSBI5      0x16440000
#define UART_RXFS       0x50
#define UART_DMRX       0x34
#define UART_RX_SNAP    0x38
#define SR_RXRDY        (1 << 0)
#define SR_OVERRUN      (1 << 4)
#define ISR_RXSTALE     (1 << 3)
#define CR_RESET_STALE  0x80
#define CR_STALE_ENABLE 0x500
#define UART_SR         0x08
#define UART_CR         0x10
#define UART_MISR       0x10
#define UART_IMR        0x14
#define UART_ISR        0x14
#define UART_NCF_TX     0x40
#define UART_TF         0x70
#define SR_TXRDY        (1 << 2)
#define SR_TXEMT        (1 << 3)
#define ISR_TX_READY    (1 << 7)
#define CR_RESET_TX_READY 0x300

#define KPSS_TIMER_CPU0 0x0208a000
#define KPSS_GPT0       0x04
#define KPSS_DGT        0x24
#define KPSS_COUNT      0x04
#define KPSS_ENABLE     0x08
#define KPSS_CLEAR      0x0c
#define KPSS_DGT_CLK_CTL 0x34
#define KPSS_STS        0x88

#define SSBI_PM8921     0x00500000
#define SSBI_CMD        0x00
#define SSBI_RD_STATUS  0x04
#define SSBI_RDWRN      (1 << 24)
#define SSBI_TRANS_DONE (1 << 27)

#define EBI1_CH0        0x00a40000
#define EBI1_CH1        0x00d40000

#define SDC1            0x12400000
#define SDC2            0x12140000
#define SDC3            0x12180000
#define SDC2_BAM        0x12142000
#define SDC3_BAM        0x12182000
#define SDC4            0x121c0000
#define SDC4_BAM        0x121c2000
#define SDC4_GIC_IRQ    (32 + 101)
#define SDCC_ARGUMENT   0x08
#define SDCC_COMMAND    0x0c
#define SDCC_RESPONSE0  0x14
#define SDCC_DATALENGTH 0x28
#define SDCC_DATACTRL   0x2c
#define SDCC_STATUS     0x34
#define SDCC_CLEAR      0x38
#define SDCC_MASK0      0x3c
#define SDCC_FIFO       0x80
#define SDCC_DML_CONFIG         0x800
#define SDCC_DML_PRODUCER_START 0x80c
#define SDCC_DML_PIPE_ID        0x81c
#define CMD_RESPONSE    (1 << 6)
#define CMD_LONGRESP    (1 << 7)
#define CMD_ENABLE      (1 << 10)
#define CMD_PROGENA     (1 << 11)
#define CMD_DAT         (1 << 12)
#define ST_CMDTIMEOUT   (1 << 2)
#define ST_CMDRESPEND   (1 << 6)
#define ST_CMDSENT      (1 << 7)
#define ST_DATAEND      (1 << 8)
#define ST_RXDATAAVLBL  (1 << 21)
#define ST_PROGDONE     (1 << 23)
#define EMMC_RCA        2

#define SDC1_BAM        0x12402000
#define RPM_MSG_RAM     0x00108000
#define BAM_CTRL        0xf80
#define BAM_NUM_PIPES   0xfbc
#define BAM_P_CTRL(n)   (0x80 * (n))
#define BAM_P_RST(n)    (0x80 * (n) + 0x04)
#define BAM_P_IRQ_STTS(n) (0x80 * (n) + 0x10)
#define BAM_P_SW_OFSTS(n) (0x1000 + 0x40 * (n))
#define BAM_P_EVNT_REG(n) (0x1018 + 0x40 * (n))
#define BAM_P_DESC_FIFO_ADDR(n) (0x101c + 0x40 * (n))
#define BAM_P_FIFO_SIZES(n) (0x1020 + 0x40 * (n))
#define P_IRQ_PRCSD_DESC (1 << 0)
#define P_IRQ_TRNSFR_END (1 << 5)
#define DESC_FLAG_EOT   (1 << 14)
#define DESC_FLAG_INT   (1 << 15)

#define TIMETICK        0x00062000
#define SCM             0x7ff00000
#define SCM_ARGS        0x100
#define SCM_RES         0x120
#define KPSS_ACC_CPU1   0x02098000
#define TEST_CMD        0x81200000

#define TEST_DESC       0x81000000
#define TEST_BUF        0x81100000

/* "b ." so the CPU has something harmless at the reset address. */
static const uint32_t spin_image[] = { 0xeafffffe };

typedef struct {
    QTestState *qts;
    char *image;
    char *console;
    char *disk;
} Fixture;

static void fixture_setup_args(Fixture *f, const char *extra)
{
    int fd;

    fd = g_file_open_tmp("mhi2q-image-XXXXXX", &f->image, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, spin_image, sizeof(spin_image)) ==
             sizeof(spin_image));
    close(fd);
    fd = g_file_open_tmp("mhi2q-console-XXXXXX", &f->console, NULL);
    g_assert(fd >= 0);
    close(fd);

    f->qts = qtest_initf("-machine mhi2q -bios %s "
                         "-chardev file,id=console,path=%s "
                         "-serial chardev:console %s",
                         f->image, f->console, extra);
}

static void fixture_setup(Fixture *f)
{
    f->disk = NULL;
    fixture_setup_args(f, "");
}

/* A 1 MiB eMMC whose byte at offset i is (i * 7) >> 3. */
static void fixture_setup_emmc(Fixture *f)
{
    g_autofree uint8_t *data = g_malloc(1 * MiB);
    g_autofree char *drive = NULL;
    int fd;

    for (int i = 0; i < 1 * MiB; i++) {
        data[i] = (i * 7) >> 3;
    }
    fd = g_file_open_tmp("mhi2q-emmc-XXXXXX", &f->disk, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, data, 1 * MiB) == 1 * MiB);
    close(fd);
    drive = g_strdup_printf("-drive if=sd,format=raw,file=%s", f->disk);
    fixture_setup_args(f, drive);
}

static void fixture_teardown(Fixture *f)
{
    qtest_quit(f->qts);
    unlink(f->image);
    unlink(f->console);
    g_free(f->image);
    g_free(f->console);
    if (f->disk) {
        unlink(f->disk);
        g_free(f->disk);
    }
}

static void test_uart_tx(void)
{
    Fixture f;

    fixture_setup(&f);

    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI4 + UART_SR) &
                    (SR_TXRDY | SR_TXEMT), ==, SR_TXRDY | SR_TXEMT);
    /* Byte reads work too; QNX polls SR that way. */
    g_assert_cmphex(qtest_readb(f.qts, UART_GSBI4 + UART_SR) & SR_TXEMT, ==,
                    SR_TXEMT);

    /* Five characters: one full FIFO word, then one partial word. */
    qtest_writel(f.qts, UART_GSBI4 + UART_NCF_TX, 5);
    qtest_writel(f.qts, UART_GSBI4 + UART_TF, 0x6c6c6548);
    g_assert_false(qtest_readl(f.qts, UART_GSBI4 + UART_ISR) & ISR_TX_READY);
    qtest_writel(f.qts, UART_GSBI4 + UART_TF, 0x2121216f);
    g_assert_true(qtest_readl(f.qts, UART_GSBI4 + UART_ISR) & ISR_TX_READY);

    /* MISR reports only interrupts enabled in IMR. */
    g_assert_false(qtest_readl(f.qts, UART_GSBI4 + UART_MISR) &
                   ISR_TX_READY);
    qtest_writel(f.qts, UART_GSBI4 + UART_IMR, ISR_TX_READY);
    g_assert_true(qtest_readl(f.qts, UART_GSBI4 + UART_MISR) & ISR_TX_READY);

    qtest_writel(f.qts, UART_GSBI4 + UART_CR, CR_RESET_TX_READY);
    g_assert_false(qtest_readl(f.qts, UART_GSBI4 + UART_ISR) & ISR_TX_READY);

    fixture_teardown(&f);
}

static void test_uart_tx_output(void)
{
    Fixture f;
    g_autofree char *out = NULL;
    gsize len = 0;
    char *console;

    fixture_setup(&f);
    qtest_writel(f.qts, UART_GSBI4 + UART_NCF_TX, 5);
    qtest_writel(f.qts, UART_GSBI4 + UART_TF, 0x6c6c6548);
    qtest_writel(f.qts, UART_GSBI4 + UART_TF, 0x2121216f);
    /* Words written beyond the NCF_TX count are not sent. */
    qtest_writel(f.qts, UART_GSBI4 + UART_TF, 0x58585858);

    /* Read the console before the fixture deletes it. */
    console = g_strdup(f.console);
    qtest_quit(f.qts);
    g_assert_true(g_file_get_contents(console, &out, &len, NULL));
    g_assert_cmpstr(out, ==, "Hello");
    unlink(f.image);
    unlink(console);
    g_free(console);
    g_free(f.image);
    g_free(f.console);
}

/*
 * GSBI5 is the third serial port: bytes from its chardev reach the RX FIFO.
 * --emu-keypanel's guest provider reads its input records there.
 */
static void test_uart_rx_gsbi5(void)
{
    Fixture f;
    g_autofree char *in = NULL;
    g_autofree char *out = NULL;
    g_autofree char *extra = NULL;
    const char record[] = "K 1 78 1\n";
    char got[sizeof(record)] = "";
    uint32_t rxfs, count;
    int fd, i;

    fd = g_file_open_tmp("mhi2q-gsbi5-in-XXXXXX", &in, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, record, strlen(record)) == strlen(record));
    close(fd);
    fd = g_file_open_tmp("mhi2q-gsbi5-out-XXXXXX", &out, NULL);
    g_assert(fd >= 0);
    close(fd);
    extra = g_strdup_printf("-serial null "
                            "-chardev file,id=kp,path=%s,input-path=%s "
                            "-serial chardev:kp", out, in);
    f.disk = NULL;
    fixture_setup_args(&f, extra);

    for (i = 0; i < 1000; i++) {
        if (qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY) {
            break;
        }
        qtest_clock_step(f.qts, 1000000);
    }
    g_assert_true(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY);
    /* The console port received nothing. */
    g_assert_false(qtest_readl(f.qts, UART_GSBI4 + UART_SR) & SR_RXRDY);

    /* RXFS: full words in bits 0-6, leftover bytes in bits 7-9. */
    rxfs = qtest_readl(f.qts, UART_GSBI5 + UART_RXFS);
    count = (rxfs & 0x7f) * 4 + ((rxfs >> 7) & 7);
    g_assert_cmpuint(count, ==, strlen(record));
    for (i = 0; i < strlen(record); i += 4) {
        uint32_t word = qtest_readl(f.qts, UART_GSBI5 + UART_TF);

        for (int b = 0; b < 4 && i + b < strlen(record); b++) {
            got[i + b] = word >> (8 * b);
        }
    }
    g_assert_cmpstr(got, ==, record);
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY);

    fixture_teardown(&f);
    unlink(in);
    unlink(out);
}

/* Start the machine with <data> queued on GSBI5's chardev input. */
static void fixture_setup_gsbi5_input(Fixture *f, const uint8_t *data,
                                      size_t len, char **in, char **out)
{
    g_autofree char *extra = NULL;
    int fd;

    fd = g_file_open_tmp("mhi2q-gsbi5-in-XXXXXX", in, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, data, len) == len);
    close(fd);
    fd = g_file_open_tmp("mhi2q-gsbi5-out-XXXXXX", out, NULL);
    g_assert(fd >= 0);
    close(fd);
    extra = g_strdup_printf("-serial null "
                            "-chardev file,id=kp,path=%s,input-path=%s "
                            "-serial chardev:kp", *out, *in);
    f->disk = NULL;
    fixture_setup_args(f, extra);
}

static uint32_t uart_rx_count(QTestState *qts, uint32_t base)
{
    uint32_t rxfs = qtest_readl(qts, base + UART_RXFS);

    /* Words: bits 0-6 (LSB) and 14-31 (MSB); bytes of a partial word: 7-9. */
    return ((rxfs & 0x7f) | (rxfs >> 14 << 7)) * 4 + ((rxfs >> 7) & 7);
}

/*
 * Input that arrives before the driver enables the stale event must still
 * raise RXSTALE once it does (and when it re-arms with DMRX), or a driver
 * that waits for that interrupt never reads it.
 */
static void test_uart_rx_stale_pending(void)
{
    Fixture f;
    g_autofree char *in = NULL;
    g_autofree char *out = NULL;
    uint8_t data[64];
    int i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = 'a' + i % 26;
    }
    fixture_setup_gsbi5_input(&f, data, sizeof(data), &in, &out);
    for (i = 0; i < 1000 && uart_rx_count(f.qts, UART_GSBI5) < sizeof(data);
         i++) {
        qtest_clock_step(f.qts, 1000000);
    }
    g_assert_cmpuint(uart_rx_count(f.qts, UART_GSBI5), ==, sizeof(data));
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_ISR) & ISR_RXSTALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_IMR, ISR_RXSTALE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==, 0);

    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);
    g_assert_cmpuint(qtest_readl(f.qts, UART_GSBI5 + UART_RX_SNAP), ==,
                     sizeof(data));

    /* Re-arming with characters still waiting raises it again. */
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_RESET_STALE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==, 0);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0xffffff);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);

    /* Drained, re-arming leaves it clear. */
    for (i = 0; i < sizeof(data); i += 4) {
        g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                        ldl_le_p(&data[i]));
    }
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_RESET_STALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0xffffff);
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==, 0);

    fixture_teardown(&f);
    unlink(in);
    unlink(out);
}

/*
 * Input beyond the 512-byte FIFO waits in the chardev instead of being
 * dropped: the chardev delivers at host speed, so a burst a little over the
 * FIFO (here one 516-byte relay frame) must reach the guest byte-exact once
 * it reads, with no overrun.
 */
static void test_uart_rx_backpressure(void)
{
    Fixture f;
    g_autofree char *in = NULL;
    g_autofree char *out = NULL;
    uint8_t data[516];
    uint32_t got = 0;
    int i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = i * 7 + (i >> 8);
    }
    fixture_setup_gsbi5_input(&f, data, sizeof(data), &in, &out);
    for (i = 0; i < 1000 && uart_rx_count(f.qts, UART_GSBI5) < 512; i++) {
        qtest_clock_step(f.qts, 1000000);
    }
    g_assert_cmpuint(uart_rx_count(f.qts, UART_GSBI5), ==, 512);
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_OVERRUN);

    /* Each RF read makes room; the held-back bytes follow in order. */
    for (i = 0; i < 10000 && got < sizeof(data); i++) {
        if (uart_rx_count(f.qts, UART_GSBI5) < 4) {
            qtest_clock_step(f.qts, 1000000);
            g_usleep(1000);
            continue;
        }
        g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_OVERRUN);
        g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                        (uint32_t)ldl_le_p(&data[got]));
        got += 4;
    }
    g_assert_cmpuint(got, ==, sizeof(data));
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY);

    fixture_teardown(&f);
    unlink(in);
    unlink(out);
}

/* Start the machine with GSBI5 on a unix socket; return the connected peer. */
static int fixture_setup_gsbi5_socket(Fixture *f, char **path)
{
    g_autofree char *extra = NULL;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int fd, i;

    *path = g_strdup_printf("/tmp/mhi2q-kp-%d.sock", getpid());
    unlink(*path);
    extra = g_strdup_printf("-serial null "
                            "-chardev socket,id=kp,path=%s,server=on,wait=off "
                            "-serial chardev:kp", *path);
    f->disk = NULL;
    fixture_setup_args(f, extra);
    g_strlcpy(addr.sun_path, *path, sizeof(addr.sun_path));
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert(fd >= 0);
    for (i = 0; i < 100 &&
         connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0; i++) {
        g_usleep(10000);
    }
    g_assert_cmpint(i, <, 100);
    return fd;
}

static void uart_wait_rx_count(QTestState *qts, uint32_t base, uint32_t n)
{
    for (int i = 0; i < 1000 && uart_rx_count(qts, base) < n; i++) {
        qtest_clock_step(qts, 1000000);
        g_usleep(1000);
    }
    g_assert_cmpuint(uart_rx_count(qts, base), ==, n);
}

/*
 * A stale event ends the transfer: the driver reads RX_TOTAL_SNAP
 * characters, the last word holding only the 1-3 tail characters.
 * Characters that arrive while it reads must start a new word, not be
 * packed into the tail word and lost.
 */
static void test_uart_rx_stale_tail_word(void)
{
    Fixture f;
    g_autofree char *path = NULL;
    int fd;

    fd = fixture_setup_gsbi5_socket(&f, &path);
    qtest_writel(f.qts, UART_GSBI5 + UART_IMR, ISR_RXSTALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==, 0);

    g_assert_cmpint(write(fd, "ABCDE", 5), ==, 5);
    uart_wait_rx_count(f.qts, UART_GSBI5, 5);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);
    g_assert_cmpuint(qtest_readl(f.qts, UART_GSBI5 + UART_RX_SNAP), ==, 5);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                    ldl_le_p("ABCD"));

    /* More input while the driver is between its two RF reads. */
    g_assert_cmpint(write(fd, "fgh", 3), ==, 3);
    uart_wait_rx_count(f.qts, UART_GSBI5, 4);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==, 'E');
    g_assert_cmpuint(uart_rx_count(f.qts, UART_GSBI5), ==, 3);

    /* The driver's re-arm reports the new characters as the next transfer. */
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_RESET_STALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);
    g_assert_cmpuint(qtest_readl(f.qts, UART_GSBI5 + UART_RX_SNAP), ==, 3);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                    'f' | 'g' << 8 | 'h' << 16);
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY);

    close(fd);
    fixture_teardown(&f);
    unlink(path);
}

/*
 * A transfer ends at the count armed in DMRX: the QNX driver arms 256 and
 * reads RX_TOTAL_SNAP / 4 words, so the snapshot must not exceed DMRX.
 * The rest is the next transfer, reported when the driver re-arms.
 */
static void test_uart_rx_dmrx_transfer(void)
{
    Fixture f;
    g_autofree char *path = NULL;
    uint8_t data[300];
    int fd, i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = i * 5 + 1;
    }
    fd = fixture_setup_gsbi5_socket(&f, &path);
    qtest_writel(f.qts, UART_GSBI5 + UART_IMR, ISR_RXSTALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    g_assert_cmpint(write(fd, data, sizeof(data)), ==, sizeof(data));
    uart_wait_rx_count(f.qts, UART_GSBI5, sizeof(data));

    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);
    g_assert_cmpuint(qtest_readl(f.qts, UART_GSBI5 + UART_RX_SNAP), ==, 0x100);
    for (i = 0; i < 0x100; i += 4) {
        g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                        (uint32_t)ldl_le_p(&data[i]));
    }

    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_RESET_STALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE);
    g_assert_cmpuint(qtest_readl(f.qts, UART_GSBI5 + UART_RX_SNAP), ==,
                     sizeof(data) - 0x100);
    for (i = 0x100; i < sizeof(data); i += 4) {
        g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                        (uint32_t)ldl_le_p(&data[i]));
    }
    g_assert_false(qtest_readl(f.qts, UART_GSBI5 + UART_SR) & SR_RXRDY);

    close(fd);
    fixture_teardown(&f);
    unlink(path);
}

#define GICD_ISPENDR(n) (0x02000200 + 4 * (n))
#define GICD_ICPENDR(n) (0x02000280 + 4 * (n))
#define GICD_ICFGR(n)   (0x02000c00 + 4 * (n))
#define GICD_ITARGETSR(n) (0x02000800 + (n))
#define GSBI5_GIC_IRQ   (32 + 154)

static bool gic_pending(QTestState *qts, int irq)
{
    return qtest_readl(qts, GICD_ISPENDR(irq / 32)) &
           (1u << (irq % 32));
}

static void gic_clear_pending(QTestState *qts, int irq)
{
    qtest_writel(qts, GICD_ICPENDR(irq / 32), 1u << (irq % 32));
    g_assert_false(gic_pending(qts, irq));
}

/*
 * The guest configures the UART interrupts edge-triggered. A cause that
 * appears while another one already holds the line high (TX_READY from the
 * TX path, then RXSTALE for new input) must still reach the GIC as an
 * edge, or the RX handler never runs again.
 */
static void test_uart_irq_edge_per_cause(void)
{
    Fixture f;
    g_autofree char *path = NULL;
    uint32_t cfg;
    int fd, irq = GSBI5_GIC_IRQ;

    fd = fixture_setup_gsbi5_socket(&f, &path);
    cfg = qtest_readl(f.qts, GICD_ICFGR(irq / 16));
    qtest_writel(f.qts, GICD_ICFGR(irq / 16),
                 cfg | 2u << (irq % 16 * 2));
    qtest_writeb(f.qts, GICD_ITARGETSR(irq), 1);
    qtest_writel(f.qts, UART_GSBI5 + UART_IMR, ISR_RXSTALE | ISR_TX_READY);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_false(gic_pending(f.qts, irq));

    g_assert_cmpint(write(fd, "ABCD", 4), ==, 4);
    uart_wait_rx_count(f.qts, UART_GSBI5, 4);
    g_assert_true(gic_pending(f.qts, irq));
    gic_clear_pending(f.qts, irq);

    /* TX completes while RXSTALE still holds the line. */
    qtest_writel(f.qts, UART_GSBI5 + UART_NCF_TX, 1);
    qtest_writel(f.qts, UART_GSBI5 + UART_TF, 'x');
    g_assert_true(gic_pending(f.qts, irq));
    gic_clear_pending(f.qts, irq);

    /* The RX handler drains and re-arms; TX_READY keeps the line high. */
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_TF), ==,
                    ldl_le_p("ABCD"));
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_RESET_STALE);
    qtest_writel(f.qts, UART_GSBI5 + UART_DMRX, 0x100);
    qtest_writel(f.qts, UART_GSBI5 + UART_CR, CR_STALE_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_TX_READY);

    /* New input must give a new edge although the line never dropped. */
    g_assert_cmpint(write(fd, "EFGH", 4), ==, 4);
    uart_wait_rx_count(f.qts, UART_GSBI5, 4);
    g_assert_cmphex(qtest_readl(f.qts, UART_GSBI5 + UART_MISR), ==,
                    ISR_RXSTALE | ISR_TX_READY);
    g_assert_true(gic_pending(f.qts, irq));

    close(fd);
    fixture_teardown(&f);
    unlink(path);
}

static void test_kpss_dgt(void)
{
    Fixture f;
    uint32_t base = KPSS_TIMER_CPU0 + KPSS_DGT;

    fixture_setup(&f);

    /* 27 MHz divided by 4: one tick every 148.148 ns. */
    qtest_writel(f.qts, KPSS_TIMER_CPU0 + KPSS_DGT_CLK_CTL, 3);
    qtest_writel(f.qts, base + KPSS_CLEAR, 0);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), ==, 0);

    /* A stopped counter does not move. */
    qtest_clock_step(f.qts, 1000000);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), ==, 0);

    qtest_writel(f.qts, base + KPSS_ENABLE, 1);
    qtest_clock_step(f.qts, 1000000);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), ==, 6750);

    qtest_writel(f.qts, base + KPSS_ENABLE, 0);
    qtest_clock_step(f.qts, 1000000);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), ==, 6750);

    qtest_writel(f.qts, base + KPSS_CLEAR, 0);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), ==, 0);

    fixture_teardown(&f);
}

static void test_kpss_gpt_clear_on_match(void)
{
    Fixture f;
    uint32_t base = KPSS_TIMER_CPU0 + KPSS_GPT0;

    fixture_setup(&f);

    /* 32768 Hz sleep clock; match at 16 ticks, then count from zero. */
    qtest_writel(f.qts, base + 0x0, 16);
    qtest_writel(f.qts, base + KPSS_CLEAR, 0);
    qtest_writel(f.qts, base + KPSS_ENABLE, 3);
    /* STS bit 8 reports GPT0 enabled. */
    g_assert_true(qtest_readl(f.qts, KPSS_TIMER_CPU0 + KPSS_STS) & (1 << 8));
    qtest_clock_step(f.qts, 20 * 1000000000ULL / 32768);
    g_assert_cmpuint(qtest_readl(f.qts, base + KPSS_COUNT), <, 16);

    fixture_teardown(&f);
}

static void test_ssbi_pmic(void)
{
    Fixture f;

    fixture_setup(&f);

    /* Write 0x5a to PMIC register 0x10a, then read it back. */
    qtest_writel(f.qts, SSBI_PM8921 + SSBI_CMD, (0x10a << 8) | 0x5a);
    g_assert_true(qtest_readl(f.qts, SSBI_PM8921 + SSBI_RD_STATUS) &
                  SSBI_TRANS_DONE);
    qtest_writel(f.qts, SSBI_PM8921 + SSBI_CMD, SSBI_RDWRN | (0x10a << 8));
    g_assert_cmphex(qtest_readl(f.qts, SSBI_PM8921 + SSBI_RD_STATUS), ==,
                    SSBI_TRANS_DONE | 0x5a);

    /* An untouched register reads as zero. */
    qtest_writel(f.qts, SSBI_PM8921 + SSBI_CMD, SSBI_RDWRN | (0x002 << 8));
    g_assert_cmphex(qtest_readl(f.qts, SSBI_PM8921 + SSBI_RD_STATUS), ==,
                    SSBI_TRANS_DONE);

    fixture_teardown(&f);
}

static void test_ebi1_reports_ram(void)
{
    Fixture f;
    static const uint32_t channel[] = { EBI1_CH0, EBI1_CH1 };

    fixture_setup(&f);

    /* Default 2 GiB: two interleaved 1 GiB channels at 0x80000000. */
    for (int i = 0; i < ARRAY_SIZE(channel); i++) {
        g_assert_cmphex(qtest_readl(f.qts, channel[i] + 0x20), ==, 0x8000);
        g_assert_true(qtest_readl(f.qts, channel[i] + 0x30) & (1 << 15));
        g_assert_cmphex(qtest_readl(f.qts, channel[i] + 0x40), ==, 0xc000);
    }

    fixture_teardown(&f);
}

/*
 * SDCC4 (the WLAN/BT SDIO slot) is an SDCC with no card: io-sdiorm's CMD5
 * probe must end in a command timeout, signaled on SPI 101 (irq=0x85 on
 * its command line). Unmodeled, the slot read 0 and the driver crashed.
 */
static void test_sdcc4_no_card(void)
{
    Fixture f;

    fixture_setup(&f);
    qtest_writeb(f.qts, GICD_ITARGETSR(SDC4_GIC_IRQ), 1);
    g_assert_cmpuint(qtest_readl(f.qts, SDC4_BAM + BAM_NUM_PIPES), !=, 0);
    qtest_writel(f.qts, SDC4 + SDCC_MASK0, ST_CMDTIMEOUT);
    qtest_writel(f.qts, SDC4 + SDCC_ARGUMENT, 0);
    qtest_writel(f.qts, SDC4 + SDCC_COMMAND, 5 | CMD_RESPONSE | CMD_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, SDC4 + SDCC_STATUS) &
                    (ST_CMDTIMEOUT | ST_CMDRESPEND), ==, ST_CMDTIMEOUT);
    g_assert_true(gic_pending(f.qts, SDC4_GIC_IRQ));

    qtest_writel(f.qts, SDC4 + SDCC_CLEAR, ST_CMDTIMEOUT);
    g_assert_cmphex(qtest_readl(f.qts, SDC4 + SDCC_STATUS), ==, 0);
    gic_clear_pending(f.qts, SDC4_GIC_IRQ);
    fixture_teardown(&f);
}

/* Send a command on the SDCC at base; fail the test unless it completes. */
static uint32_t sdcc_cmd(QTestState *qts, uint32_t base, uint32_t cmd,
                         uint32_t arg)
{
    uint32_t done = (cmd & CMD_RESPONSE) ? ST_CMDRESPEND : ST_CMDSENT;

    qtest_writel(qts, base + SDCC_CLEAR, 0xffffffff);
    qtest_writel(qts, base + SDCC_ARGUMENT, arg);
    qtest_writel(qts, base + SDCC_COMMAND, cmd | CMD_ENABLE);
    if (!(qtest_readl(qts, base + SDCC_STATUS) & done)) {
        g_error("0x%08x CMD%u: status 0x%08x", base, cmd & 0x3f,
                qtest_readl(qts, base + SDCC_STATUS));
    }
    return qtest_readl(qts, base + SDCC_RESPONSE0);
}

static uint32_t emmc_cmd(QTestState *qts, uint32_t cmd, uint32_t arg)
{
    return sdcc_cmd(qts, SDC1, cmd, arg);
}

/* Bring the eMMC to the transfer state (byte addressing: under 2 GiB). */
static void emmc_init(QTestState *qts)
{
    emmc_cmd(qts, 0, 0);
    /* Repeat CMD1 until the card reports power-up done (OCR bit 31). */
    for (int i = 0; !(emmc_cmd(qts, 1 | CMD_RESPONSE, 0x40ff8080) &
                      (1u << 31)); i++) {
        g_assert_cmpint(i, <, 10);
        qtest_clock_step(qts, 1000000);
    }
    emmc_cmd(qts, 2 | CMD_RESPONSE | CMD_LONGRESP, 0);
    emmc_cmd(qts, 3 | CMD_RESPONSE, EMMC_RCA << 16);
    emmc_cmd(qts, 7 | CMD_RESPONSE, EMMC_RCA << 16);
}

/*
 * Bring an SD card on the SDCC at base to the transfer state with a 4-bit
 * bus, the way devb-sdmmc does: CMD0, CMD8, ACMD41 until ready, CMD2,
 * CMD3, CMD7, ACMD6. Returns the OCR and the RCA the card published.
 */
static uint32_t sd_init(QTestState *qts, uint32_t base, uint32_t *rca)
{
    uint32_t ocr;

    sdcc_cmd(qts, base, 0, 0);
    /* CMD8 echoes the voltage and check pattern (SD 2.0 and later). */
    g_assert_cmphex(sdcc_cmd(qts, base, 8 | CMD_RESPONSE, 0x1aa) & 0xfff,
                    ==, 0x1aa);
    for (int i = 0;; i++) {
        g_assert_cmpint(i, <, 10);
        sdcc_cmd(qts, base, 55 | CMD_RESPONSE, 0);
        ocr = sdcc_cmd(qts, base, 41 | CMD_RESPONSE, 0x40ff8000);
        if (ocr & (1u << 31)) {
            break;
        }
        qtest_clock_step(qts, 1000000000);
    }
    sdcc_cmd(qts, base, 2 | CMD_RESPONSE | CMD_LONGRESP, 0);
    *rca = sdcc_cmd(qts, base, 3 | CMD_RESPONSE, 0) & 0xffff0000;
    g_assert_cmphex(*rca, !=, 0);
    sdcc_cmd(qts, base, 7 | CMD_RESPONSE, *rca);
    sdcc_cmd(qts, base, 55 | CMD_RESPONSE, *rca);
    sdcc_cmd(qts, base, 6 | CMD_RESPONSE, 2);
    return ocr;
}

/* Fill a temporary 1 MiB SD image whose byte i is (i * seed) >> 3. */
static char *sd_image(unsigned seed)
{
    g_autofree uint8_t *data = g_malloc(1 * MiB);
    char *path;
    int fd;

    for (int i = 0; i < 1 * MiB; i++) {
        data[i] = (i * seed) >> 3;
    }
    fd = g_file_open_tmp("mhi2q-sd-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, data, 1 * MiB) == 1 * MiB);
    close(fd);
    return path;
}

static void put_desc(QTestState *qts, int i, uint32_t addr, uint16_t size,
                     uint16_t flags)
{
    qtest_writel(qts, TEST_DESC + 8 * i, addr);
    qtest_writel(qts, TEST_DESC + 8 * i + 4, size | (flags << 16));
}

static void check_pattern(QTestState *qts, uint32_t addr, uint32_t offset,
                          size_t len)
{
    g_autofree uint8_t *buf = g_malloc(len);

    qtest_memread(qts, addr, buf, len);
    for (size_t i = 0; i < len; i++) {
        g_assert_cmpuint(buf[i], ==, (uint8_t)(((offset + i) * 7) >> 3));
    }
}

/* qcore exits unless the RPM status page reports protocol major 3. */
static void test_rpm_version(void)
{
    Fixture f;

    fixture_setup(&f);
    g_assert_cmpuint(qtest_readl(f.qts, RPM_MSG_RAM), ==, 3);
    g_assert_cmpuint(qtest_readl(f.qts, RPM_MSG_RAM + 4), ==, 0);
    fixture_teardown(&f);
}

/*
 * qcore creates an RPM-backed NPA resource only if its bit (0..90) is set
 * in the status page bitmap at word 3; rpm=on advertises them all.
 */
static void test_rpm_supported(void)
{
    static const struct {
        const char *args;
        uint32_t words[3];
    } runs[] = {
        { "", { 0, 0, 0 } },
        { "-machine rpm=on", { 0xffffffff, 0xffffffff, 0x07ffffff } },
    };

    for (int i = 0; i < ARRAY_SIZE(runs); i++) {
        Fixture f;

        f.disk = NULL;
        fixture_setup_args(&f, runs[i].args);
        for (int w = 0; w < 3; w++) {
            g_assert_cmphex(qtest_readl(f.qts, RPM_MSG_RAM + 12 + 4 * w), ==,
                            runs[i].words[w]);
        }
        fixture_teardown(&f);
    }
}

#define RPM_CTRL        (RPM_MSG_RAM + 0x400)
#define APCS_IPC        0x02011008
#define RPM_ACK_GIC_ID  51

static bool rpm_ack_pending(QTestState *qts)
{
    uint32_t pending = qtest_readl(qts, GICD_ISPENDR(RPM_ACK_GIC_ID / 32));

    return (pending >> (RPM_ACK_GIC_ID % 32)) & 1;
}

/*
 * With rpm=on, a request rung on the APCS IPC doorbell moves to the ack
 * words and raises the RPM ack interrupt; without it nothing answers.
 * The guest configures the ack edge-triggered, so every request must
 * make a new edge, even one rung right after the previous ack was taken.
 */
static void test_rpm_ack(void)
{
    static const struct {
        const char *args;
        bool acked;
    } runs[] = { { "", false }, { "-machine rpm=on", true } };

    for (int i = 0; i < ARRAY_SIZE(runs); i++) {
        bool acked = runs[i].acked;
        Fixture f;

        f.disk = NULL;
        fixture_setup_args(&f, runs[i].args);
        /* Like the guest: edge-triggered, routed to CPU 0. */
        qtest_writel(f.qts, GICD_ICFGR(RPM_ACK_GIC_ID / 16),
                     2 << (RPM_ACK_GIC_ID % 16 * 2));
        qtest_writeb(f.qts, GICD_ITARGETSR(RPM_ACK_GIC_ID), 1);
        qtest_writel(f.qts, RPM_CTRL + 0x0c, 1);
        qtest_writel(f.qts, RPM_CTRL + 0x2c, 8);
        qtest_writel(f.qts, RPM_CTRL + 0x30, 0x10);
        qtest_writel(f.qts, APCS_IPC, 1 << 2);
        /* Ack words get the request; the request words are cleared. */
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x3c), ==, acked);
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x5c), ==, 8 * acked);
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x60), ==,
                        0x10 * acked);
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x0c), ==, !acked);
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x2c), ==, 8 * !acked);
        g_assert_cmpuint(rpm_ack_pending(f.qts), ==, acked);
        /* The guest takes the ack and rings again at once. */
        qtest_writel(f.qts, GICD_ICPENDR(RPM_ACK_GIC_ID / 32),
                     1 << (RPM_ACK_GIC_ID % 32));
        g_assert_false(rpm_ack_pending(f.qts));
        qtest_writel(f.qts, RPM_CTRL + 0x0c, 2);
        qtest_writel(f.qts, APCS_IPC, 1 << 2);
        g_assert_cmphex(qtest_readl(f.qts, RPM_CTRL + 0x3c), ==, 2 * acked);
        g_assert_cmpuint(rpm_ack_pending(f.qts), ==, acked);
        fixture_teardown(&f);
    }
}

static void test_bam_regs(void)
{
    Fixture f;

    fixture_setup(&f);
    g_assert_cmpuint(qtest_readl(f.qts, SDC1_BAM + BAM_NUM_PIPES), ==, 6);
    qtest_writel(f.qts, SDC1_BAM + BAM_P_DESC_FIFO_ADDR(1), TEST_DESC);
    qtest_writel(f.qts, SDC1_BAM + BAM_P_EVNT_REG(1), 0x18);
    g_assert_cmphex(qtest_readl(f.qts, SDC1_BAM + BAM_P_DESC_FIFO_ADDR(1)),
                    ==, TEST_DESC);
    g_assert_cmphex(qtest_readl(f.qts, SDC1_BAM + BAM_P_EVNT_REG(1)),
                    ==, 0x18);

    /* A pipe reset clears its ring state. */
    qtest_writel(f.qts, SDC1_BAM + BAM_P_RST(1), 1);
    g_assert_cmphex(qtest_readl(f.qts, SDC1_BAM + BAM_P_EVNT_REG(1)), ==, 0);
    g_assert_cmphex(qtest_readl(f.qts, SDC1_BAM + BAM_P_DESC_FIFO_ADDR(1)),
                    ==, 0);
    fixture_teardown(&f);
}

/* Multi-block read through DML and BAM pipe 0, as QNX startup does it. */
static void test_sdcc_dma_read(void)
{
    QTestState *qts;
    Fixture f;

    fixture_setup_emmc(&f);
    qts = f.qts;
    emmc_init(qts);

    /* 1.5 KiB into a 1 KiB and a 512-byte descriptor, EOT on the last. */
    put_desc(qts, 0, TEST_BUF, 1024, DESC_FLAG_INT);
    put_desc(qts, 1, TEST_BUF + 0x1000, 512, DESC_FLAG_EOT);

    qtest_writel(qts, SDC1 + SDCC_DML_PIPE_ID, 1 << 16);
    qtest_writel(qts, SDC1 + SDCC_DML_CONFIG, 0x11);
    qtest_writel(qts, SDC1_BAM + BAM_CTRL, 2);
    qtest_writel(qts, SDC1_BAM + BAM_P_RST(0), 1);
    qtest_writel(qts, SDC1_BAM + BAM_P_FIFO_SIZES(0), 0x100);
    qtest_writel(qts, SDC1_BAM + BAM_P_DESC_FIFO_ADDR(0), TEST_DESC);
    qtest_writel(qts, SDC1_BAM + BAM_P_CTRL(0), 0x2a);
    qtest_writel(qts, SDC1 + SDCC_DML_PRODUCER_START, 0);
    qtest_writel(qts, SDC1_BAM + BAM_P_EVNT_REG(0), 16);

    qtest_writel(qts, SDC1 + SDCC_DATALENGTH, 1536);
    qtest_writel(qts, SDC1 + SDCC_DATACTRL, (512 << 4) | 0xb);
    emmc_cmd(qts, 18 | CMD_RESPONSE | CMD_DAT, 0x200);

    g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_DATAEND);
    g_assert_cmphex(qtest_readl(qts, SDC1_BAM + BAM_P_IRQ_STTS(0)), ==,
                    P_IRQ_PRCSD_DESC | P_IRQ_TRNSFR_END);
    g_assert_cmphex(qtest_readl(qts, SDC1_BAM + BAM_P_SW_OFSTS(0)), ==, 16);
    check_pattern(qts, TEST_BUF, 0x200, 1024);
    check_pattern(qts, TEST_BUF + 0x1000, 0x600, 512);
    emmc_cmd(qts, 12 | CMD_RESPONSE, 0);
    fixture_teardown(&f);
}

/* DATALENGTH holds lengths past 16 MiB (25 bits). */
static void test_sdcc_datalength(void)
{
    Fixture f;

    fixture_setup(&f);
    qtest_writel(f.qts, SDC1 + SDCC_DATALENGTH, 0x191f000);
    g_assert_cmphex(qtest_readl(f.qts, SDC1 + SDCC_DATALENGTH), ==,
                    0x191f000);
    fixture_teardown(&f);
}

/*
 * The QNX eMMC driver offers only 1.70-1.95 V, so CMD1 must report the
 * dual-voltage OCR, and R1b commands must end with PROGDONE.
 */
static void test_sdcc_emmc_ocr_progdone(void)
{
    QTestState *qts;
    Fixture f;

    fixture_setup_emmc(&f);
    qts = f.qts;
    emmc_cmd(qts, 0, 0);
    g_assert_cmphex(emmc_cmd(qts, 1 | CMD_RESPONSE, 0) & 0x00ffffff, ==,
                    0x00ff8080);
    emmc_init(qts);

    /* SWITCH ERASE_GROUP_DEF to 1, an R1b command. */
    emmc_cmd(qts, 6 | CMD_RESPONSE | CMD_PROGENA, 0x03af0100);
    g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_PROGDONE);
    emmc_cmd(qts, 13 | CMD_RESPONSE, EMMC_RCA << 16);
    g_assert_false(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_PROGDONE);
    fixture_teardown(&f);
}

/*
 * The QNX driver writes with DATACTRL AUTO_PROG_DONE (bit 19) and waits
 * for PROGDONE after the data ends; without it the write is retried.
 */
static void test_sdcc_write_auto_prog_done(void)
{
    QTestState *qts;
    Fixture f;

    fixture_setup_emmc(&f);
    qts = f.qts;
    emmc_init(qts);

    for (int auto_prog = 0; auto_prog < 2; auto_prog++) {
        qtest_writel(qts, SDC1 + SDCC_CLEAR, 0xffffffff);
        qtest_writel(qts, SDC1 + SDCC_DATALENGTH, 512);
        qtest_writel(qts, SDC1 + SDCC_DATACTRL,
                     (512 << 4) | 0x1 | (auto_prog ? 1 << 19 : 0));
        emmc_cmd(qts, 24 | CMD_RESPONSE | CMD_DAT, 0x800);
        for (int i = 0; i < 512; i += 4) {
            qtest_writel(qts, SDC1 + SDCC_FIFO, 0x5a5a0000 | i);
        }
        g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_DATAEND);
        g_assert_cmpint(!!(qtest_readl(qts, SDC1 + SDCC_STATUS) &
                           ST_PROGDONE), ==, auto_prog);
    }
    fixture_teardown(&f);
}

/* Short of descriptors, the read waits until software posts more. */
static void test_sdcc_dma_read_resume(void)
{
    QTestState *qts;
    Fixture f;

    fixture_setup_emmc(&f);
    qts = f.qts;
    emmc_init(qts);

    put_desc(qts, 0, TEST_BUF, 512, 0);
    put_desc(qts, 1, TEST_BUF + 0x1000, 512, DESC_FLAG_EOT);
    qtest_writel(qts, SDC1 + SDCC_DML_PIPE_ID, 1 << 16);
    qtest_writel(qts, SDC1 + SDCC_DML_CONFIG, 0x11);
    qtest_writel(qts, SDC1_BAM + BAM_CTRL, 2);
    qtest_writel(qts, SDC1_BAM + BAM_P_FIFO_SIZES(0), 0x100);
    qtest_writel(qts, SDC1_BAM + BAM_P_DESC_FIFO_ADDR(0), TEST_DESC);
    qtest_writel(qts, SDC1_BAM + BAM_P_CTRL(0), 0x2a);
    qtest_writel(qts, SDC1 + SDCC_DML_PRODUCER_START, 1);
    qtest_writel(qts, SDC1_BAM + BAM_P_EVNT_REG(0), 8);

    qtest_writel(qts, SDC1 + SDCC_DATALENGTH, 1024);
    qtest_writel(qts, SDC1 + SDCC_DATACTRL, (512 << 4) | 0xb);
    emmc_cmd(qts, 18 | CMD_RESPONSE | CMD_DAT, 0);

    g_assert_false(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_DATAEND);
    g_assert_cmphex(qtest_readl(qts, SDC1_BAM + BAM_P_SW_OFSTS(0)), ==, 8);

    qtest_writel(qts, SDC1_BAM + BAM_P_EVNT_REG(0), 16);
    g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_DATAEND);
    g_assert_true(qtest_readl(qts, SDC1_BAM + BAM_P_IRQ_STTS(0)) &
                  P_IRQ_TRNSFR_END);
    check_pattern(qts, TEST_BUF, 0, 512);
    check_pattern(qts, TEST_BUF + 0x1000, 512, 512);
    fixture_teardown(&f);
}

/* Without DMAENABLE, a block read goes through the 16-word FIFO. */
static void test_sdcc_pio_read(void)
{
    QTestState *qts;
    uint8_t buf[512];
    Fixture f;

    fixture_setup_emmc(&f);
    qts = f.qts;
    emmc_init(qts);

    qtest_writel(qts, SDC1 + SDCC_DATALENGTH, sizeof(buf));
    qtest_writel(qts, SDC1 + SDCC_DATACTRL, (512 << 4) | 0x3);
    emmc_cmd(qts, 17 | CMD_RESPONSE | CMD_DAT, 0x400);
    for (int i = 0; i < sizeof(buf); i += 4) {
        g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_RXDATAAVLBL);
        stl_le_p(buf + i, qtest_readl(qts, SDC1 + SDCC_FIFO));
    }
    g_assert_true(qtest_readl(qts, SDC1 + SDCC_STATUS) & ST_DATAEND);
    for (int i = 0; i < sizeof(buf); i++) {
        g_assert_cmpuint(buf[i], ==, (uint8_t)(((0x400 + i) * 7) >> 3));
    }
    fixture_teardown(&f);
}

/*
 * The RPM leaves the timetick running from reset, at the 6.75 MHz the QNX
 * syspage gives ClockCycles().
 */
static void test_timetick(void)
{
    Fixture f;
    uint32_t before;

    fixture_setup(&f);
    g_assert_cmphex(qtest_readl(f.qts, TIMETICK + 0x08), ==, 1);
    before = qtest_readl(f.qts, TIMETICK + 0x04);
    qtest_clock_step(f.qts, 1000000000);
    g_assert_cmpuint(qtest_readl(f.qts, TIMETICK + 0x04) - before, ==, 6750000);
    fixture_teardown(&f);
}

static uint32_t scm_call(QTestState *qts, uint32_t r0, uint32_t r2)
{
    qtest_writel(qts, SCM + SCM_ARGS + 0x00, r0);
    qtest_writel(qts, SCM + SCM_ARGS + 0x04, 0x1234);
    qtest_writel(qts, SCM + SCM_ARGS + 0x08, r2);
    for (int i = 3; i < 6; i++) {
        qtest_writel(qts, SCM + SCM_ARGS + 4 * i, 0);
    }
    /* r1 and r2 come back unchanged. */
    g_assert_cmphex(qtest_readl(qts, SCM + SCM_RES + 0x04), ==, 0x1234);
    g_assert_cmphex(qtest_readl(qts, SCM + SCM_RES + 0x08), ==, r2);
    return qtest_readl(qts, SCM + SCM_RES);
}

/* Legacy SCM call: set the cold-boot address of CPUs 1-3. */
static void test_scm_boot_addr(void)
{
    Fixture f;

    fixture_setup(&f);
    /* The monitor's SMC vector branches to its handler. */
    g_assert_cmphex(qtest_readl(f.qts, SCM + 0x08), ==, 0xea000004);

    qtest_writel(f.qts, TEST_CMD + 0x00, 0x20);         /* len */
    qtest_writel(f.qts, TEST_CMD + 0x04, 0x10);         /* buf_offset */
    qtest_writel(f.qts, TEST_CMD + 0x08, 0x18);         /* resp_hdr_offset */
    qtest_writel(f.qts, TEST_CMD + 0x0c, 0x401);        /* BOOT_ADDR */
    qtest_writel(f.qts, TEST_CMD + 0x10, 0x01 | 0x08 | 0x20);
    qtest_writel(f.qts, TEST_CMD + 0x14, 0x80001000);
    qtest_writel(f.qts, TEST_CMD + 0x20, 0);
    g_assert_cmphex(scm_call(f.qts, 1, TEST_CMD), ==, 0);
    g_assert_cmphex(qtest_readl(f.qts, TEST_CMD + 0x20), ==, 1);

    /* Unknown service: SCM_EOPNOTSUPP. */
    qtest_writel(f.qts, TEST_CMD + 0x0c, 0x3ff);
    g_assert_cmphex(scm_call(f.qts, 1, TEST_CMD), ==, (uint32_t)-4);
    fixture_teardown(&f);
}

static void test_kpss_acc(void)
{
    Fixture f;

    fixture_setup(&f);
    qtest_writel(f.qts, KPSS_ACC_CPU1 + 0x04, 0x109);
    g_assert_cmphex(qtest_readl(f.qts, KPSS_ACC_CPU1 + 0x04), ==, 0x109);
    fixture_teardown(&f);
}

#define SMEM            0x80000000
#define SMEM_TOC(id)    (SMEM + 0xd0 + 16 * (id))
#define SFPB_MUTEX(n)   (0x01200604 + 4 * (n))

static uint32_t smem_item(QTestState *qts, unsigned id, uint32_t size)
{
    g_assert_cmphex(qtest_readl(qts, SMEM_TOC(id)), ==, 1);
    g_assert_cmphex(qtest_readl(qts, SMEM_TOC(id) + 8), ==, size);
    return SMEM + qtest_readl(qts, SMEM_TOC(id) + 4);
}

/* SMEM as the boot loaders leave it: heap ready, socinfo for MMX2. */
static void test_smem_socinfo(void)
{
    Fixture f;
    uint32_t socinfo;

    fixture_setup(&f);
    g_assert_cmphex(qtest_readl(f.qts, SMEM + 0xc0), ==, 1);
    g_assert_cmphex(qtest_readl(f.qts, SMEM + 0x40 + 4 * 7), ==, 0x000b0000);
    socinfo = smem_item(f.qts, 137, 0x50);
    g_assert_cmphex(qtest_readl(f.qts, socinfo), ==, 7);
    g_assert_cmphex(qtest_readl(f.qts, socinfo + 52), ==, 5);
    g_assert_cmphex(qtest_readl(f.qts, socinfo + 56), ==, 0x00010000);
    /* No BCT given: item 12 is not allocated. */
    g_assert_cmphex(qtest_readl(f.qts, SMEM_TOC(12)), ==, 0);
    /* Free space starts after the last item. */
    g_assert_cmphex(qtest_readl(f.qts, SMEM + 0xc4), ==, socinfo + 0x50 - SMEM);
    g_assert_cmphex(qtest_readl(f.qts, SMEM + 0xc8), ==,
                    0x200000 - (socinfo + 0x50 - SMEM));

    /* GPIO 77 reads high (not ULP); clock block done bits all set. */
    g_assert_cmphex(qtest_readl(f.qts, 0x00801004 + 0x10 * 77) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(f.qts, 0x00903420), ==, 0xffffffff);
    /* PLL8 and PLL14 report active, so a vote does not spin forever. */
    g_assert_cmphex(qtest_readl(f.qts, 0x00903158) & 0x10000, ==, 0x10000);
    g_assert_cmphex(qtest_readl(f.qts, 0x009031d8) & 0x10000, ==, 0x10000);
    /* TSENS readings report ready. */
    g_assert_cmphex(qtest_readl(f.qts, 0x0090363c) & 0x80, ==, 0x80);

    /* SFPB mutex: the owner's write reads back. */
    qtest_writel(f.qts, SFPB_MUTEX(3), 1);
    g_assert_cmphex(qtest_readl(f.qts, SFPB_MUTEX(3)), ==, 1);
    fixture_teardown(&f);
}

/*
 * bct=FILE publishes the file as SMEM item 12, padded to 8 bytes;
 * hw-platform and platform-version override the socinfo board.
 */
static void test_smem_bct(void)
{
    static const char bct[] = "CDT\0bct-test";
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    Fixture f;
    uint32_t item;
    int fd;

    fd = g_file_open_tmp("mhi2q-bct-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, bct, sizeof(bct) - 1) == sizeof(bct) - 1);
    close(fd);
    /* Also override the board: socinfo carries the given platform. */
    args = g_strdup_printf("-machine mhi2q,bct=%s,hw-platform=25,"
                           "platform-version=0x10001", path);
    f.disk = NULL;
    fixture_setup_args(&f, args);

    item = smem_item(f.qts, 12, 16);
    for (int i = 0; i < sizeof(bct) - 1; i++) {
        g_assert_cmphex(qtest_readb(f.qts, item + i), ==, (uint8_t)bct[i]);
    }
    item = smem_item(f.qts, 137, 0x50);
    g_assert_cmphex(qtest_readl(f.qts, item + 52), ==, 25);
    g_assert_cmphex(qtest_readl(f.qts, item + 56), ==, 0x10001);
    fixture_teardown(&f);
    unlink(path);
}

/* SDC2 and SDC3 (the SD card slots) and their BAMs answer. */
static void test_sd_slot_regs(void)
{
    static const uint32_t sdcc[] = { SDC2, SDC3 };
    static const uint32_t bam[] = { SDC2_BAM, SDC3_BAM };
    Fixture f;

    fixture_setup(&f);
    for (int i = 0; i < 2; i++) {
        qtest_writel(f.qts, sdcc[i] + SDCC_ARGUMENT, 0x12345678 + i);
        g_assert_cmphex(qtest_readl(f.qts, sdcc[i] + SDCC_ARGUMENT), ==,
                        0x12345678 + i);
        g_assert_cmpuint(qtest_readl(f.qts, bam[i] + BAM_NUM_PIPES), ==, 6);
    }
    /* The slots do not alias SDC1. */
    g_assert_cmphex(qtest_readl(f.qts, SDC1 + SDCC_ARGUMENT), ==, 0);
    fixture_teardown(&f);
}

/* An empty slot times out commands, as a slot with no card does. */
static void test_sd_slot_empty(void)
{
    Fixture f;

    fixture_setup(&f);
    qtest_writel(f.qts, SDC2 + SDCC_CLEAR, 0xffffffff);
    qtest_writel(f.qts, SDC2 + SDCC_ARGUMENT, 0x1aa);
    qtest_writel(f.qts, SDC2 + SDCC_COMMAND, 8 | CMD_RESPONSE | CMD_ENABLE);
    g_assert_cmphex(qtest_readl(f.qts, SDC2 + SDCC_STATUS) &
                    (ST_CMDTIMEOUT | ST_CMDRESPEND), ==, ST_CMDTIMEOUT);
    fixture_teardown(&f);
}

/*
 * -drive if=sd,index=1 is an SD card on SDC2: it runs the SD init sequence
 * and answers the data commands the driver sends before mounting (ACMD51
 * SCR, CMD6 switch query) through the FIFO.
 */
static void test_sd_slot_init(void)
{
    g_autofree char *drive = sd_image(7);
    g_autofree char *args = g_strdup_printf(
        "-drive if=sd,index=1,format=raw,file=%s", drive);
    uint32_t rca, ocr, scr;
    Fixture f;

    f.disk = NULL;
    fixture_setup_args(&f, args);
    ocr = sd_init(f.qts, SDC2, &rca);
    /* A 1 MiB card is standard capacity: no CCS. */
    g_assert_cmphex(ocr & (1u << 30), ==, 0);

    sdcc_cmd(f.qts, SDC2, 55 | CMD_RESPONSE, rca);
    qtest_writel(f.qts, SDC2 + SDCC_DATALENGTH, 8);
    qtest_writel(f.qts, SDC2 + SDCC_DATACTRL, (8 << 4) | 0x3);
    sdcc_cmd(f.qts, SDC2, 51 | CMD_RESPONSE | CMD_DAT, 0);
    scr = qtest_readl(f.qts, SDC2 + SDCC_FIFO);
    qtest_readl(f.qts, SDC2 + SDCC_FIFO);
    g_assert_true(qtest_readl(f.qts, SDC2 + SDCC_STATUS) & ST_DATAEND);
    /* SCR byte 1 bit 2: 4-bit bus supported (bytes are big-endian). */
    g_assert_cmphex(scr & 0x0400, ==, 0x0400);

    qtest_writel(f.qts, SDC2 + SDCC_DATALENGTH, 64);
    qtest_writel(f.qts, SDC2 + SDCC_DATACTRL, (64 << 4) | 0x3);
    sdcc_cmd(f.qts, SDC2, 6 | CMD_RESPONSE | CMD_DAT, 0x00fffff1);
    for (int i = 0; i < 64; i += 4) {
        qtest_readl(f.qts, SDC2 + SDCC_FIFO);
    }
    g_assert_true(qtest_readl(f.qts, SDC2 + SDCC_STATUS) & ST_DATAEND);

    /* Nothing reached the eMMC controller or the other slot. */
    g_assert_cmphex(qtest_readl(f.qts, SDC1 + SDCC_ARGUMENT), ==, 0);
    g_assert_cmphex(qtest_readl(f.qts, SDC3 + SDCC_ARGUMENT), ==, 0);
    unlink(drive);
    fixture_teardown(&f);
}

/* One block from the slot at base through its DML and BAM pipe 0. */
static void sd_dma_read_block(QTestState *qts, uint32_t base, uint32_t bam,
                              uint32_t card_addr, uint32_t buf)
{
    put_desc(qts, 0, buf, 512, DESC_FLAG_EOT);
    qtest_writel(qts, base + SDCC_DML_PIPE_ID, 1 << 16);
    qtest_writel(qts, base + SDCC_DML_CONFIG, 0x11);
    qtest_writel(qts, bam + BAM_CTRL, 2);
    qtest_writel(qts, bam + BAM_P_RST(0), 1);
    qtest_writel(qts, bam + BAM_P_FIFO_SIZES(0), 0x100);
    qtest_writel(qts, bam + BAM_P_DESC_FIFO_ADDR(0), TEST_DESC);
    qtest_writel(qts, bam + BAM_P_CTRL(0), 0x2a);
    qtest_writel(qts, base + SDCC_DML_PRODUCER_START, 0);
    qtest_writel(qts, bam + BAM_P_EVNT_REG(0), 8);
    qtest_writel(qts, base + SDCC_DATALENGTH, 512);
    qtest_writel(qts, base + SDCC_DATACTRL, (512 << 4) | 0xb);
    sdcc_cmd(qts, base, 17 | CMD_RESPONSE | CMD_DAT, card_addr);
    g_assert_true(qtest_readl(qts, base + SDCC_STATUS) & ST_DATAEND);
    g_assert_true(qtest_readl(qts, bam + BAM_P_IRQ_STTS(0)) &
                  P_IRQ_TRNSFR_END);
}

static void check_seed(QTestState *qts, uint32_t addr, uint32_t offset,
                       unsigned seed)
{
    uint8_t buf[512];

    qtest_memread(qts, addr, buf, sizeof(buf));
    for (int i = 0; i < sizeof(buf); i++) {
        g_assert_cmpuint(buf[i], ==, (uint8_t)(((offset + i) * seed) >> 3));
    }
}

/*
 * Cards in both slots and the eMMC at once: each controller reads its own
 * medium by DMA, so the drives do not cross.
 */
static void test_sd_slot_dma_both(void)
{
    g_autofree char *sd1 = sd_image(5);
    g_autofree char *sd2 = sd_image(11);
    uint32_t rca;
    Fixture f;

    fixture_setup_emmc(&f);
    qtest_quit(f.qts);
    f.qts = qtest_initf("-machine mhi2q -bios %s "
                        "-chardev file,id=console,path=%s "
                        "-serial chardev:console "
                        "-drive if=sd,format=raw,file=%s "
                        "-drive if=sd,index=1,format=raw,file=%s "
                        "-drive if=sd,index=2,format=raw,file=%s",
                        f.image, f.console, f.disk, sd1, sd2);

    sd_init(f.qts, SDC2, &rca);
    sd_init(f.qts, SDC3, &rca);
    emmc_init(f.qts);

    /* Standard-capacity cards take byte addresses. */
    sd_dma_read_block(f.qts, SDC2, SDC2_BAM, 0x400, TEST_BUF);
    check_seed(f.qts, TEST_BUF, 0x400, 5);
    sd_dma_read_block(f.qts, SDC3, SDC3_BAM, 0x400, TEST_BUF + 0x1000);
    check_seed(f.qts, TEST_BUF + 0x1000, 0x400, 11);
    sd_dma_read_block(f.qts, SDC1, SDC1_BAM, 0x400, TEST_BUF + 0x2000);
    check_seed(f.qts, TEST_BUF + 0x2000, 0x400, 7);

    unlink(sd1);
    unlink(sd2);
    fixture_teardown(&f);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/mhi2q/uart/tx", test_uart_tx);
    qtest_add_func("/mhi2q/uart/tx-output", test_uart_tx_output);
    qtest_add_func("/mhi2q/uart/rx-gsbi5", test_uart_rx_gsbi5);
    qtest_add_func("/mhi2q/uart/rx-stale-pending", test_uart_rx_stale_pending);
    qtest_add_func("/mhi2q/uart/rx-backpressure", test_uart_rx_backpressure);
    qtest_add_func("/mhi2q/uart/rx-stale-tail-word",
                   test_uart_rx_stale_tail_word);
    qtest_add_func("/mhi2q/uart/rx-dmrx-transfer",
                   test_uart_rx_dmrx_transfer);
    qtest_add_func("/mhi2q/uart/irq-edge-per-cause",
                   test_uart_irq_edge_per_cause);
    qtest_add_func("/mhi2q/kpss-timer/dgt", test_kpss_dgt);
    qtest_add_func("/mhi2q/kpss-timer/gpt-clear-on-match",
                   test_kpss_gpt_clear_on_match);
    qtest_add_func("/mhi2q/ssbi-pmic/read-write", test_ssbi_pmic);
    qtest_add_func("/mhi2q/ebi1/ram", test_ebi1_reports_ram);
    qtest_add_func("/mhi2q/timetick/count", test_timetick);
    qtest_add_func("/mhi2q/scm/boot-addr", test_scm_boot_addr);
    qtest_add_func("/mhi2q/kpss-acc/regs", test_kpss_acc);
    qtest_add_func("/mhi2q/smem/socinfo", test_smem_socinfo);
    qtest_add_func("/mhi2q/smem/bct", test_smem_bct);
    qtest_add_func("/mhi2q/rpm/version", test_rpm_version);
    qtest_add_func("/mhi2q/rpm/ack", test_rpm_ack);
    qtest_add_func("/mhi2q/rpm/supported", test_rpm_supported);
    qtest_add_func("/mhi2q/bam/regs", test_bam_regs);
    qtest_add_func("/mhi2q/sdcc/dma-read", test_sdcc_dma_read);
    qtest_add_func("/mhi2q/sdcc/dma-read-resume", test_sdcc_dma_read_resume);
    qtest_add_func("/mhi2q/sdcc/pio-read", test_sdcc_pio_read);
    qtest_add_func("/mhi2q/sdcc/write-auto-prog-done",
                   test_sdcc_write_auto_prog_done);
    qtest_add_func("/mhi2q/sdcc/datalength", test_sdcc_datalength);
    qtest_add_func("/mhi2q/sd-slot/regs", test_sd_slot_regs);
    qtest_add_func("/mhi2q/sd-slot/empty", test_sd_slot_empty);
    qtest_add_func("/mhi2q/sd-slot/init", test_sd_slot_init);
    qtest_add_func("/mhi2q/sd-slot/dma-both", test_sd_slot_dma_both);
    qtest_add_func("/mhi2q/sdcc4/no-card", test_sdcc4_no_card);
    qtest_add_func("/mhi2q/sdcc/emmc-ocr-progdone",
                   test_sdcc_emmc_ocr_progdone);

    return g_test_run();
}
