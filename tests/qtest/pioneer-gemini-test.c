/*
 * QTest testcases for the pioneer-gemini machine (Sunplus GEMINI devices)
 *
 * All data here is synthetic; no firmware is involved.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qemu/units.h"

#define GICD_ISPENDR    0x9f101200
#define GICD_ICFGR      0x9f101c00

#define UART0           0x9c000900
#define UART_DATA       0x00
#define UART_LSR        0x04
#define UART_LCR        0x0c
#define UART_ISC        0x1c
#define UART_RX_RESIDUE 0x24
#define UART0_IRQ       97
#define LSR_TX          (1 << 0)
#define LSR_RX          (1 << 1)
#define LSR_TXEMPTY     (1 << 6)
#define ISC_RX          (1 << 1)
#define ISC_RXM         (1 << 5)

#define NAND            0x9c002b80
#define NAND_CTRL       0x00
#define NAND_PAGE_ADDR  0x08
#define NAND_DATA       0x0c
#define NAND_AUTO_CFG   0x14
#define NAND_LEN        0x18
#define NAND_MEM_ADDR   0x34
#define NAND_COL_ADDR   0x3c
#define NAND_INT_MASK   0x44
#define NAND_INT_STS    0x48
#define NAND_IRQ        55
#define AUTO_USR_CMD    (1 << 21)
#define AUTO_READ       ((1 << 20) | (1 << 17))
#define AUTO_PROGRAM    ((1 << 17) | (1 << 0))
#define INT_CMD_DONE    (1 << 2)
#define INT_DMA_DONE    (1 << 1)
#define PAGE_SIZE_      2048
#define OOB_SIZE        128

#define BCH             0x9c101000
#define BCH_CR0         0x00
#define BCH_ISR         0x0c
#define BCH_SR          0x18
#define BCH_IRQ         56

#define HWSEM           0x9c000580
#define GPIO_IN         0x9c000360

#define I2CM            0x9c004600
#define I2CM_CTL1       0x04
#define I2CM_INT        0x1c
#define I2CM_INT_EN     0x20
#define I2CM_MODE       0x24
#define I2CM_IRQ        40
#define I2CM_ADDR_NACK  (1 << 4)

#define MBOX            0x9c008100
#define MBOX_TX         (MBOX + 0x10)
#define MBOX_RX         (MBOX + 0x90)
#define MBOX_READY      (MBOX + 0xdc)
#define MBOX_IRQ        84
#define IPC_SUCCESS     0x80000000u     /* reply bit, return code 0 */
#define IPC_DISP_INIT   0x02
#define IPC_DISP_GET_FB 0x03
#define IPC_AUDIF       0x05
#define IPC_WAIT_VSYNC  0x12
#define IPC_QUEUE_MAX   64
#define FB_ENTRY_SIZE   0x7c

#define VSYNC_NS        (1000000000 / 60)

#define TEST_BUF        0x01000000
#define TEST_FB         0x02000000

/* Interrupt @irq (GIC ID) is asserted or latched at the distributor. */
static bool irq_pending(QTestState *qts, int irq)
{
    return qtest_readl(qts, GICD_ISPENDR + irq / 32 * 4) & (1u << (irq % 32));
}

/* Byte @i of the synthetic flash image; differs between pages. */
static uint8_t pattern(uint32_t i)
{
    return (i * 7) ^ (i >> 11);
}

static char *nand_image(void)
{
    g_autofree uint8_t *data = g_malloc(1 * MiB);
    char *path;
    int fd, i;

    for (i = 0; i < 1 * MiB; i++) {
        data[i] = pattern(i);
    }
    fd = g_file_open_tmp("gemini-nand-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, data, 1 * MiB) == 1 * MiB);
    close(fd);
    return path;
}

static QTestState *start(const char *extra)
{
    return qtest_initf("-machine pioneer-gemini,rtos-handshake=on %s", extra);
}

static QTestState *start_nand(char **path)
{
    g_autofree char *args = NULL;

    *path = nand_image();
    args = g_strdup_printf("-drive if=mtd,format=raw,readonly=on,file=%s",
                           *path);
    return start(args);
}

static void stop_nand(QTestState *qts, char *path)
{
    qtest_quit(qts);
    unlink(path);
    g_free(path);
}

static void test_uart_tx(void)
{
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    g_autofree char *out = NULL;
    const char *text = "Hello";
    QTestState *qts;
    int fd;

    fd = g_file_open_tmp("gemini-console-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    args = g_strdup_printf("-serial file:%s", path);
    qts = start(args);
    for (const char *p = text; *p; p++) {
        g_assert_cmphex(qtest_readl(qts, UART0 + UART_LSR), ==,
                        LSR_TX | LSR_TXEMPTY);
        qtest_writel(qts, UART0 + UART_DATA, *p);
    }
    qtest_quit(qts);
    g_assert_true(g_file_get_contents(path, &out, NULL, NULL));
    g_assert_cmpstr(out, ==, text);
    unlink(path);
}

static void test_uart_rx(void)
{
    g_autofree char *in = NULL;
    g_autofree char *args = NULL;
    const char *text = "abc";
    QTestState *qts;
    int fd, i;

    fd = g_file_open_tmp("gemini-rx-XXXXXX", &in, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, text, strlen(text)) == strlen(text));
    close(fd);
    args = g_strdup_printf("-chardev file,id=rx,path=/dev/null,input-path=%s "
                           "-serial chardev:rx", in);
    qts = start(args);
    for (i = 0; i < 1000; i++) {
        if (qtest_readl(qts, UART0 + UART_RX_RESIDUE) == strlen(text)) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmpuint(qtest_readl(qts, UART0 + UART_RX_RESIDUE), ==,
                     strlen(text));
    g_assert_true(qtest_readl(qts, UART0 + UART_LSR) & LSR_RX);

    /* The interrupt follows the enable bit and the FIFO level. */
    g_assert_false(irq_pending(qts, UART0_IRQ));
    qtest_writel(qts, UART0 + UART_ISC, ISC_RXM);
    g_assert_true(qtest_readl(qts, UART0 + UART_ISC) & ISC_RX);
    g_assert_true(irq_pending(qts, UART0_IRQ));
    for (const char *p = text; *p; p++) {
        g_assert_cmphex(qtest_readl(qts, UART0 + UART_DATA), ==, *p);
    }
    g_assert_false(irq_pending(qts, UART0_IRQ));
    g_assert_false(qtest_readl(qts, UART0 + UART_LSR) & LSR_RX);
    qtest_quit(qts);
    unlink(in);
}

static void nand_cmd(QTestState *qts, uint8_t op, uint32_t addr)
{
    qtest_writel(qts, NAND + NAND_CTRL, op << 8);
    qtest_writel(qts, NAND + NAND_PAGE_ADDR, addr);
    qtest_writel(qts, NAND + NAND_AUTO_CFG, AUTO_USR_CMD);
    g_assert_cmphex(qtest_readl(qts, NAND + NAND_AUTO_CFG), ==, 0);
    g_assert_true(qtest_readl(qts, NAND + NAND_INT_STS) & INT_CMD_DONE);
    qtest_writel(qts, NAND + NAND_INT_STS, INT_CMD_DONE);
}

static void nand_dma(QTestState *qts, uint32_t mode, uint32_t page,
                     uint32_t col, uint32_t len, uint32_t addr)
{
    qtest_writel(qts, NAND + NAND_PAGE_ADDR, page);
    qtest_writel(qts, NAND + NAND_COL_ADDR, col);
    qtest_writel(qts, NAND + NAND_LEN, len);
    qtest_writel(qts, NAND + NAND_MEM_ADDR, addr);
    qtest_writel(qts, NAND + NAND_AUTO_CFG, mode);
    g_assert_true(qtest_readl(qts, NAND + NAND_INT_STS) & INT_DMA_DONE);
    qtest_writel(qts, NAND + NAND_INT_STS, INT_DMA_DONE);
}

static void test_nand_id(void)
{
    char *path;
    QTestState *qts = start_nand(&path);

    nand_cmd(qts, 0x9f, 0);
    g_assert_cmphex(qtest_readl(qts, NAND + NAND_DATA), ==, 0xeb98);
    /* Set a feature register and read it back. */
    qtest_writel(qts, NAND + NAND_DATA, 0x10);
    nand_cmd(qts, 0x1f, 0xb0);
    qtest_writel(qts, NAND + NAND_DATA, 0);
    nand_cmd(qts, 0x0f, 0xb0);
    g_assert_cmphex(qtest_readl(qts, NAND + NAND_DATA), ==, 0x10);
    stop_nand(qts, path);
}

static void test_nand_read(void)
{
    uint8_t buf[PAGE_SIZE_ + OOB_SIZE + 4];
    char *path;
    QTestState *qts = start_nand(&path);
    int i;

    /* Page 3 with its spare area, and nothing past it. */
    qtest_memset(qts, TEST_BUF, 0x5a, sizeof(buf));
    nand_dma(qts, AUTO_READ, 3, 0, PAGE_SIZE_ + OOB_SIZE, TEST_BUF);
    qtest_memread(qts, TEST_BUF, buf, sizeof(buf));
    for (i = 0; i < PAGE_SIZE_; i++) {
        g_assert_cmphex(buf[i], ==, pattern(3 * PAGE_SIZE_ + i));
    }
    for (; i < PAGE_SIZE_ + OOB_SIZE; i++) {
        g_assert_cmphex(buf[i], ==, 0xff);
    }
    g_assert_cmphex(buf[i], ==, 0x5a);

    /* Space after the image is erased. */
    nand_dma(qts, AUTO_READ, 1 * MiB / PAGE_SIZE_, 0, 4, TEST_BUF);
    g_assert_cmphex(qtest_readl(qts, TEST_BUF), ==, 0xffffffff);

    /* The interrupt follows the mask. */
    qtest_writel(qts, NAND + NAND_AUTO_CFG, AUTO_READ);
    g_assert_false(irq_pending(qts, NAND_IRQ));
    qtest_writel(qts, NAND + NAND_INT_MASK, ~INT_DMA_DONE);
    g_assert_true(irq_pending(qts, NAND_IRQ));
    qtest_writel(qts, NAND + NAND_INT_STS, INT_DMA_DONE);
    g_assert_false(irq_pending(qts, NAND_IRQ));
    stop_nand(qts, path);
}

/* Sizes and offsets past the page are cut, not followed. */
static void test_nand_read_bounds(void)
{
    char *path;
    QTestState *qts = start_nand(&path);

    qtest_memset(qts, TEST_BUF, 0x5a, 0x10000);
    nand_dma(qts, AUTO_READ, 0, 0, 0xffff, TEST_BUF);
    g_assert_cmphex(qtest_readb(qts, TEST_BUF + PAGE_SIZE_ + OOB_SIZE - 1),
                    ==, 0xff);
    g_assert_cmphex(qtest_readb(qts, TEST_BUF + PAGE_SIZE_ + OOB_SIZE),
                    ==, 0x5a);

    qtest_memset(qts, TEST_BUF, 0x5a, 16);
    nand_dma(qts, AUTO_READ, 0, 0xffff, 0xffff, TEST_BUF);
    g_assert_cmphex(qtest_readl(qts, TEST_BUF), ==, 0x5a5a5a5a);

    /* A page number past the end wraps. */
    nand_dma(qts, AUTO_READ, 256 * MiB / PAGE_SIZE_ + 1, 0, 4, TEST_BUF);
    g_assert_cmphex(qtest_readb(qts, TEST_BUF + 1), ==,
                    pattern(PAGE_SIZE_ + 1));
    stop_nand(qts, path);
}

static void test_nand_program_erase(void)
{
    g_autofree char *before = NULL;
    g_autofree char *after = NULL;
    gsize len_before, len_after;
    char *path;
    QTestState *qts = start_nand(&path);

    g_assert_true(g_file_get_contents(path, &before, &len_before, NULL));

    nand_cmd(qts, 0xd8, 64 + 5);        /* erases pages 64..127 */
    nand_dma(qts, AUTO_READ, 64, 0, 4, TEST_BUF);
    g_assert_cmphex(qtest_readl(qts, TEST_BUF), ==, 0xffffffff);
    nand_dma(qts, AUTO_READ, 63, 1, 1, TEST_BUF);
    g_assert_cmphex(qtest_readb(qts, TEST_BUF), ==,
                    pattern(63 * PAGE_SIZE_ + 1));
    nand_dma(qts, AUTO_READ, 128, 1, 1, TEST_BUF);
    g_assert_cmphex(qtest_readb(qts, TEST_BUF), ==,
                    pattern(128 * PAGE_SIZE_ + 1));

    /* Programming only clears bits, in the data and in the spare area. */
    qtest_writel(qts, TEST_BUF, 0x0ff0f00f);
    nand_dma(qts, AUTO_PROGRAM, 64, PAGE_SIZE_ - 2, 4, TEST_BUF);
    qtest_writel(qts, TEST_BUF, 0xff00ffff);
    nand_dma(qts, AUTO_PROGRAM, 64, PAGE_SIZE_ - 2, 4, TEST_BUF);
    nand_dma(qts, AUTO_READ, 64, PAGE_SIZE_ - 2, 4, TEST_BUF);
    g_assert_cmphex(qtest_readl(qts, TEST_BUF), ==, 0x0f00f00f);

    /* The image file never changes. */
    g_assert_true(g_file_get_contents(path, &after, &len_after, NULL));
    g_assert_cmpmem(before, len_before, after, len_after);
    stop_nand(qts, path);
}

static void test_bch(void)
{
    QTestState *qts = start("");

    qtest_writel(qts, BCH + BCH_CR0, 1);
    g_assert_cmphex(qtest_readl(qts, BCH + BCH_CR0), ==, 0);
    g_assert_cmphex(qtest_readl(qts, BCH + BCH_SR), ==, 1);
    g_assert_true(irq_pending(qts, BCH_IRQ));
    qtest_writel(qts, BCH + BCH_ISR, 1);
    g_assert_false(irq_pending(qts, BCH_IRQ));
    qtest_quit(qts);
}

static void ipc_send(QTestState *qts, uint32_t tag, uint32_t cmd,
                     uint32_t len)
{
    qtest_writel(qts, MBOX_TX, tag);
    qtest_writel(qts, MBOX_TX + 0x08, len | cmd << 16);
    qtest_writel(qts, MBOX, 1);
}

static void test_ipc_ready(void)
{
    QTestState *qts = start("");

    g_assert_cmphex(qtest_readl(qts, MBOX_READY), ==, 0x5a5aa5a5);
    qtest_quit(qts);
    qts = qtest_init("-machine pioneer-gemini");
    g_assert_cmphex(qtest_readl(qts, MBOX_READY), ==, 0);
    qtest_quit(qts);
}

/* Payload inside the mailbox slot, and one reply at a time. */
static void test_ipc_inline(void)
{
    QTestState *qts = start("");

    /* The kernel takes this interrupt as an edge. */
    qtest_writel(qts, GICD_ICFGR + MBOX_IRQ / 16 * 4,
                 2u << (MBOX_IRQ % 16 * 2));
    g_assert_false(irq_pending(qts, MBOX_IRQ));

    /* Audio: subcommand 0x12, stream 2 -> buffer address and size. */
    qtest_writel(qts, MBOX_TX + 0x14, 0x12);
    qtest_writel(qts, MBOX_TX + 0x14 + 4, 0xffffffff);
    qtest_writel(qts, MBOX_TX + 0x14 + 8, 2);
    ipc_send(qts, 0x1111, IPC_AUDIF, 0x24);
    g_assert_true(irq_pending(qts, MBOX_IRQ));
    ipc_send(qts, 0x2222, 0x16, 0);

    g_assert_cmphex(qtest_readl(qts, MBOX + 0x04), ==, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0x1111);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x08), ==,
                    IPC_SUCCESS | 0x24);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x14 + 4), ==, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x14 + 12), ==, 0x30200000);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x14 + 24), ==, 0x20000);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0x1111);

    /* Reading the last payload word lets the next reply in. */
    qtest_readl(qts, MBOX_RX + 0x14 + 0x20);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0x2222);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x08), ==, IPC_SUCCESS);
    qtest_quit(qts);
}

/*
 * Show a 64x32 picture, all pixels R=0x11 G=0x22 B=0x33. TEST_BUF holds the
 * answer to IPC_DISP_GET_FB.
 */
static void show_picture(QTestState *qts, uint32_t tag)
{
    for (int i = 0; i < 64 * 32; i++) {
        qtest_writel(qts, TEST_FB + i * 4, 0xff112233);
    }
    qtest_writel(qts, TEST_BUF + 0x04, 64);
    qtest_writel(qts, TEST_BUF + 0x08, 32);
    qtest_writel(qts, TEST_BUF + 0x70, TEST_FB);
    ipc_send(qts, tag, IPC_DISP_INIT, FB_ENTRY_SIZE);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, tag);
    qtest_readl(qts, MBOX_RX + 0x18);
}

static void check_picture(QTestState *qts)
{
    g_autofree char *path = NULL;
    g_autofree char *ppm = NULL;
    const char header[] = "P6\n64 32\n255\n";
    gsize len;
    int fd;

    fd = g_file_open_tmp("gemini-screen-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    qtest_qmp_assert_success(qts, "{ 'execute': 'screendump',"
                             " 'arguments': { 'filename': %s } }", path);
    g_assert_true(g_file_get_contents(path, &ppm, &len, NULL));
    g_assert_cmpuint(len, ==, strlen(header) + 64 * 32 * 3);
    g_assert_cmpmem(ppm, strlen(header), header, strlen(header));
    g_assert_cmpmem(ppm + strlen(header), 3, "\x11\x22\x33", 3);
    g_assert_cmpmem(ppm + len - 3, 3, "\x11\x22\x33", 3);
    unlink(path);
}

/* Payload in guest RAM: ask for the display mode, set it, look at it. */
static void test_ipc_display(void)
{
    QTestState *qts = start("");

    qtest_writel(qts, MBOX_TX + 0x18, TEST_BUF);
    ipc_send(qts, 1, IPC_DISP_GET_FB, FB_ENTRY_SIZE);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX + 0x18), ==, TEST_BUF);
    g_assert_cmpuint(qtest_readl(qts, TEST_BUF + 0x04), ==, 1024);
    g_assert_cmpuint(qtest_readl(qts, TEST_BUF + 0x08), ==, 600);
    g_assert_cmpuint(qtest_readl(qts, TEST_BUF + 0x34), ==, 32);
    g_assert_cmpuint(qtest_readl(qts, TEST_BUF + 0x6c), ==, 0);

    /* A size whose byte count overflows 32 bits is refused. */
    qtest_writel(qts, TEST_BUF + 0x04, 0x10000);
    qtest_writel(qts, TEST_BUF + 0x08, 0x10001);
    qtest_writel(qts, TEST_BUF + 0x70, TEST_FB);
    ipc_send(qts, 2, IPC_DISP_INIT, FB_ENTRY_SIZE);
    qtest_readl(qts, MBOX_RX + 0x18);
    ipc_send(qts, 3, IPC_DISP_GET_FB, FB_ENTRY_SIZE);
    qtest_readl(qts, MBOX_RX + 0x18);
    g_assert_cmpuint(qtest_readl(qts, TEST_BUF + 0x6c), ==, 0);

    show_picture(qts, 4);
    check_picture(qts);
    qtest_quit(qts);
}

static void test_ipc_vsync(void)
{
    QTestState *qts = start("");

    ipc_send(qts, 7, IPC_WAIT_VSYNC, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0);
    qtest_clock_step(qts, VSYNC_NS);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 7);
    qtest_quit(qts);
}

/* Requests without replies read do not pile up without limit. */
static void test_ipc_queue_limit(void)
{
    QTestState *qts = start("");
    uint32_t i;

    for (i = 1; i <= 4 * IPC_QUEUE_MAX; i++) {
        ipc_send(qts, i, 0x16, 0);
    }
    /* One in the reply slot, the rest queued in order. */
    for (i = 1; i <= IPC_QUEUE_MAX + 1; i++) {
        g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, i);
        qtest_readl(qts, MBOX_RX + 0x10);
    }
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, IPC_QUEUE_MAX + 1);
    ipc_send(qts, 0xabcd, 0x16, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0xabcd);
    qtest_quit(qts);
}

static void test_sysregs(void)
{
    QTestState *qts = start("");

    /* Semaphore: read takes it, write releases it. */
    g_assert_cmpuint(qtest_readl(qts, HWSEM + 4 * 31), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, HWSEM + 4 * 31), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, HWSEM), ==, 1);
    qtest_writel(qts, HWSEM + 4 * 31, 0);
    g_assert_cmpuint(qtest_readl(qts, HWSEM + 4 * 31), ==, 1);

    /* Only pin 17 (USB overcurrent, active low) reads high. */
    g_assert_cmphex(qtest_readl(qts, GPIO_IN), ==, 1 << 17);
    g_assert_cmphex(qtest_readl(qts, GPIO_IN + 12), ==, 0);

    /* An I2C transfer ends at once with an address NACK. */
    qtest_writel(qts, I2CM + I2CM_INT_EN, I2CM_ADDR_NACK);
    g_assert_false(irq_pending(qts, I2CM_IRQ));
    qtest_writel(qts, I2CM + I2CM_MODE, 1);
    g_assert_cmphex(qtest_readl(qts, I2CM + I2CM_INT), ==, I2CM_ADDR_NACK);
    g_assert_true(irq_pending(qts, I2CM_IRQ));
    qtest_writel(qts, I2CM + I2CM_CTL1, I2CM_ADDR_NACK);
    g_assert_false(irq_pending(qts, I2CM_IRQ));
    qtest_quit(qts);
}

static void test_reset(void)
{
    QTestState *qts = start("");

    qtest_readl(qts, HWSEM);
    qtest_writel(qts, UART0 + UART_LCR, 3);
    qtest_writel(qts, NAND + NAND_DATA, 0x10);
    nand_cmd(qts, 0x1f, 0xb0);
    ipc_send(qts, 1, 0x16, 0);
    ipc_send(qts, 2, 0x16, 0);
    ipc_send(qts, 3, IPC_WAIT_VSYNC, 0);
    qtest_system_reset(qts);

    g_assert_cmpuint(qtest_readl(qts, HWSEM), ==, 1);
    g_assert_cmphex(qtest_readl(qts, UART0 + UART_LCR), ==, 0);
    nand_cmd(qts, 0x0f, 0xb0);
    g_assert_cmphex(qtest_readl(qts, NAND + NAND_DATA), ==, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_READY), ==, 0x5a5aa5a5);
    qtest_clock_step(qts, VSYNC_NS);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 0);
    ipc_send(qts, 4, 0x16, 0);
    g_assert_cmphex(qtest_readl(qts, MBOX_RX), ==, 4);
    qtest_quit(qts);
}

static void wait_migration(QTestState *src, QTestState *dst)
{
    bool done = false;

    while (!done) {
        QDict *rsp = qtest_qmp_assert_success_ref(src,
                         "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");

        g_assert_cmpstr(status, !=, "failed");
        done = !g_strcmp0(status, "completed");
        qobject_unref(rsp);
        g_usleep(10000);
    }
    qtest_qmp_eventwait(dst, "RESUME");
}

/* Device state, and flash contents changed by the guest, survive migration. */
static void test_migrate(void)
{
    g_autofree char *dir = g_dir_make_tmp("gemini-migrate-XXXXXX", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s/sock", dir);
    g_autofree char *sock = g_strdup_printf("%s/sock", dir);
    g_autofree char *args = NULL;
    g_autofree char *dst_args = NULL;
    char *path = nand_image();
    QTestState *src, *dst;

    args = g_strdup_printf("-drive if=mtd,format=raw,readonly=on,file=%s",
                           path);
    dst_args = g_strdup_printf("%s -incoming %s", args, uri);
    src = start(args);
    dst = start(dst_args);

    qtest_readl(src, HWSEM + 4);
    qtest_writel(src, UART0 + UART_LCR, 3);
    nand_cmd(src, 0xd8, 0);
    qtest_writel(src, MBOX_TX + 0x18, TEST_BUF);
    ipc_send(src, 10, IPC_DISP_GET_FB, FB_ENTRY_SIZE);
    qtest_readl(src, MBOX_RX + 0x18);
    show_picture(src, 11);
    ipc_send(src, 1, 0x16, 0);
    ipc_send(src, 2, 0x16, 0);
    ipc_send(src, 3, IPC_WAIT_VSYNC, 0);

    qtest_qmp_assert_success(src, "{ 'execute': 'migrate-set-parameters',"
                             " 'arguments': { 'max-bandwidth': 0 } }");
    qtest_qmp_assert_success(src, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    wait_migration(src, dst);

    g_assert_cmpuint(qtest_readl(dst, HWSEM + 4), ==, 0);
    g_assert_cmpuint(qtest_readl(dst, HWSEM), ==, 1);
    g_assert_cmphex(qtest_readl(dst, UART0 + UART_LCR), ==, 3);
    check_picture(dst);
    nand_dma(dst, AUTO_READ, 0, 0, 4, TEST_BUF);
    g_assert_cmphex(qtest_readl(dst, TEST_BUF), ==, 0xffffffff);
    nand_dma(dst, AUTO_READ, 64, 1, 1, TEST_BUF);
    g_assert_cmphex(qtest_readb(dst, TEST_BUF), ==,
                    pattern(64 * PAGE_SIZE_ + 1));
    for (uint32_t tag = 1; tag <= 2; tag++) {
        g_assert_cmphex(qtest_readl(dst, MBOX_RX), ==, tag);
        qtest_readl(dst, MBOX_RX + 0x10);
    }
    qtest_clock_step(dst, VSYNC_NS);
    g_assert_cmphex(qtest_readl(dst, MBOX_RX), ==, 3);

    qtest_quit(src);
    stop_nand(dst, path);
    unlink(sock);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/pioneer-gemini/uart/tx", test_uart_tx);
    qtest_add_func("/pioneer-gemini/uart/rx", test_uart_rx);
    qtest_add_func("/pioneer-gemini/nand/id", test_nand_id);
    qtest_add_func("/pioneer-gemini/nand/read", test_nand_read);
    qtest_add_func("/pioneer-gemini/nand/read-bounds", test_nand_read_bounds);
    qtest_add_func("/pioneer-gemini/nand/program-erase",
                   test_nand_program_erase);
    qtest_add_func("/pioneer-gemini/bch/done", test_bch);
    qtest_add_func("/pioneer-gemini/ipc/ready", test_ipc_ready);
    qtest_add_func("/pioneer-gemini/ipc/inline", test_ipc_inline);
    qtest_add_func("/pioneer-gemini/ipc/display", test_ipc_display);
    qtest_add_func("/pioneer-gemini/ipc/vsync", test_ipc_vsync);
    qtest_add_func("/pioneer-gemini/ipc/queue-limit", test_ipc_queue_limit);
    qtest_add_func("/pioneer-gemini/sysregs", test_sysregs);
    qtest_add_func("/pioneer-gemini/reset", test_reset);
    qtest_add_func("/pioneer-gemini/migrate", test_migrate);

    return g_test_run();
}
