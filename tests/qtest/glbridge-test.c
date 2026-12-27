/*
 * QTest testcases for the experimental GLES forwarding aperture (glbridge)
 *
 * Runs on the mhi2q machine, which maps the aperture when a chardev with
 * id=glbridge exists. The test plays the host renderer on a unix socket.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/units.h"

#define GLB_MMIO        0x5f000000
#define GLB_RAM         0x5e000000
#define GLB_MAGIC       0x00
#define GLB_SEND        0x04
#define GLB_RX_AVAIL    0x08
#define GLB_RX_POP      0x0c
#define GLB_LOCK        0x10
#define GLB_RX_DROP     0x14
#define GLB_BULK_SIZE   0x18
#define GLB_BULK_SEND   0x1c
#define GLB_RX_COUNT    0x20
#define GLB_RX_DROP_ANY 0x24
#define GLB_TX_WINDOW   0x1000
#define GLB_RX_WINDOW   0x2000

/* ARM "b ." so the CPU idles while the test drives the aperture. */
static const uint32_t spin_image[] = { 0xeafffffe };

typedef struct Fixture {
    QTestState *qts;
    char *image, *iram, *dir, *sock_path;
    int listener, peer;
} Fixture;

/*
 * mhi2-harman needs a 64 MiB NOR image and an IRAM image; blank sparse
 * files are enough to bring the board up for register tests.
 */
#define HARMAN_NOR_SIZE (64 * MiB)
#define HARMAN_IRAM_SIZE (256 * KiB)

/*
 * The host renderer side is a unix socket the test accepts: QEMU connects
 * as a client at startup, and the test reads records and writes replies.
 */
static void fixture_setup_machine(Fixture *f, const char *machine)
{
    struct timeval timeout = { .tv_sec = 10 };
    bool harman = !strcmp(machine, "mhi2-harman");
    int fd;

    fd = g_file_open_tmp("glbridge-image-XXXXXX", &f->image, NULL);
    g_assert(fd >= 0);
    g_assert(write(fd, spin_image, sizeof(spin_image)) == sizeof(spin_image));
    if (harman) {
        g_assert(!ftruncate(fd, HARMAN_NOR_SIZE));
    }
    close(fd);
    f->iram = NULL;
    if (harman) {
        fd = g_file_open_tmp("glbridge-iram-XXXXXX", &f->iram, NULL);
        g_assert(fd >= 0);
        g_assert(!ftruncate(fd, HARMAN_IRAM_SIZE));
        close(fd);
    }
    f->dir = g_dir_make_tmp("glbridge-XXXXXX", NULL);
    g_assert(f->dir);
    f->sock_path = g_build_filename(f->dir, "sock", NULL);
    f->listener = qtest_socket_server(f->sock_path);
    f->qts = qtest_initf("-machine %s%s%s -bios %s "
                         "-chardev socket,id=glbridge,path=%s",
                         machine, harman ? ",iram=" : "",
                         harman ? f->iram : "", f->image, f->sock_path);
    f->peer = accept(f->listener, NULL, NULL);
    g_assert(f->peer >= 0);
    g_assert(!setsockopt(f->peer, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout)));
}

static void fixture_setup(Fixture *f)
{
    fixture_setup_machine(f, "mhi2q");
}

static void fixture_teardown(Fixture *f)
{
    qtest_quit(f->qts);
    close(f->peer);
    close(f->listener);
    unlink(f->sock_path);
    rmdir(f->dir);
    unlink(f->image);
    if (f->iram) {
        unlink(f->iram);
    }
    g_free(f->iram);
    g_free(f->sock_path);
    g_free(f->dir);
    g_free(f->image);
}

static void expect_tx(Fixture *f, const void *data, size_t len)
{
    g_autofree uint8_t *got = g_malloc(len);
    size_t have = 0;

    while (have < len) {
        ssize_t n = read(f->peer, got + have, len - have);

        g_assert_cmpint(n, >, 0);
        have += n;
    }
    g_assert(memcmp(got, data, len) == 0);
}

static void send_rx(Fixture *f, const void *data, size_t len)
{
    g_assert(write(f->peer, data, len) == len);
}

/* Socket input arrives through the main loop; wait for it. */
static void wait_rx(Fixture *f, uint32_t expected)
{
    for (int i = 0; i < 1000; i++) {
        if (qtest_readl(f->qts, GLB_MMIO + GLB_RX_COUNT) == expected) {
            return;
        }
        g_usleep(1000);
    }
    g_assert_cmpuint(qtest_readl(f->qts, GLB_MMIO + GLB_RX_COUNT), ==,
                     expected);
}

static void test_absent_without_chardev(void)
{
    QTestState *qts;
    g_autofree char *image = NULL;
    int fd = g_file_open_tmp("glbridge-image-XXXXXX", &image, NULL);

    g_assert(fd >= 0);
    g_assert(write(fd, spin_image, sizeof(spin_image)) == sizeof(spin_image));
    close(fd);
    qts = qtest_initf("-machine mhi2q -bios %s", image);
    /* Falls through to the unimplemented-device background region. */
    g_assert_cmphex(qtest_readl(qts, GLB_MMIO + GLB_MAGIC), ==, 0);
    qtest_quit(qts);
    unlink(image);
}

static void test_magic_and_sizes(void)
{
    Fixture f;

    fixture_setup(&f);
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_MAGIC), ==, 0x474c4252);
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_BULK_SIZE), ==, 1 * MiB);
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_RX_COUNT), ==, 0);
    fixture_teardown(&f);
}

static void test_lock(void)
{
    Fixture f;

    fixture_setup(&f);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_LOCK), ==, 0);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_LOCK), ==, 1);
    qtest_writel(f.qts, GLB_MMIO + GLB_LOCK, 0);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_LOCK), ==, 0);
    fixture_teardown(&f);
}

static void test_tx_window(void)
{
    Fixture f;

    fixture_setup(&f);
    qtest_writel(f.qts, GLB_MMIO + GLB_TX_WINDOW, 0x44434241);
    qtest_writeb(f.qts, GLB_MMIO + GLB_TX_WINDOW + 4, 'E');
    /* Over-long send requests are ignored. */
    qtest_writel(f.qts, GLB_MMIO + GLB_SEND, 4097);
    qtest_writel(f.qts, GLB_MMIO + GLB_SEND, 5);
    expect_tx(&f, "ABCDE", 5);
    fixture_teardown(&f);
}

static void test_bulk_tx(void)
{
    Fixture f;
    static const char msg[] = "bulk-record";

    fixture_setup(&f);
    qtest_memwrite(f.qts, GLB_RAM, msg, sizeof(msg) - 1);
    qtest_writel(f.qts, GLB_MMIO + GLB_BULK_SEND, 1 * MiB + 1);
    qtest_writel(f.qts, GLB_MMIO + GLB_BULK_SEND, sizeof(msg) - 1);
    expect_tx(&f, msg, sizeof(msg) - 1);
    fixture_teardown(&f);
}

static void test_rx(void)
{
    Fixture f;
    static const uint8_t reply[] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t buf[2];

    fixture_setup(&f);
    send_rx(&f, reply, sizeof(reply));
    wait_rx(&f, sizeof(reply));
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_RX_AVAIL), ==, 6);
    /* In-place reads do not consume. */
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_RX_WINDOW), ==,
                    0x44332211);
    /* Reads past the pending data return zero. */
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_RX_WINDOW + 4), ==, 0);
    g_assert_cmphex(qtest_readb(f.qts, GLB_MMIO + GLB_RX_POP), ==, 0x11);
    qtest_writel(f.qts, GLB_MMIO + GLB_RX_DROP, 2);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_RX_COUNT), ==, 3);
    /* The RX buffer is also visible in RAM after the bulk window. */
    qtest_memread(f.qts, GLB_RAM + 1 * MiB, buf, sizeof(buf));
    g_assert_cmphex(buf[0], ==, 0x44);
    g_assert_cmphex(buf[1], ==, 0x55);
    /* Dropping more than is pending is ignored. */
    qtest_writel(f.qts, GLB_MMIO + GLB_RX_DROP_ANY, 4);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_RX_COUNT), ==, 3);
    qtest_writel(f.qts, GLB_MMIO + GLB_RX_DROP_ANY, 3);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_RX_COUNT), ==, 0);
    g_assert_cmphex(qtest_readb(f.qts, GLB_MMIO + GLB_RX_POP), ==, 0);
    fixture_teardown(&f);
}

static void test_reset_clears_state(void)
{
    Fixture f;
    static const uint8_t reply[] = { 1, 2, 3 };

    fixture_setup(&f);
    send_rx(&f, reply, sizeof(reply));
    wait_rx(&f, sizeof(reply));
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_LOCK), ==, 0);
    qtest_system_reset(f.qts);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_RX_COUNT), ==, 0);
    g_assert_cmpuint(qtest_readl(f.qts, GLB_MMIO + GLB_LOCK), ==, 0);
    fixture_teardown(&f);
}

/* The Tegra machine maps the same device at the same addresses. */
static void test_harman(void)
{
    Fixture f;

    fixture_setup_machine(&f, "mhi2-harman");
    g_assert_cmphex(qtest_readl(f.qts, GLB_MMIO + GLB_MAGIC), ==, 0x474c4252);
    qtest_writel(f.qts, GLB_MMIO + GLB_TX_WINDOW, 0x44434241);
    qtest_writel(f.qts, GLB_MMIO + GLB_SEND, 4);
    expect_tx(&f, "ABCD", 4);
    fixture_teardown(&f);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/glbridge/absent-without-chardev",
                   test_absent_without_chardev);
    qtest_add_func("/glbridge/magic-and-sizes", test_magic_and_sizes);
    qtest_add_func("/glbridge/lock", test_lock);
    qtest_add_func("/glbridge/tx-window", test_tx_window);
    qtest_add_func("/glbridge/bulk-tx", test_bulk_tx);
    qtest_add_func("/glbridge/rx", test_rx);
    qtest_add_func("/glbridge/reset", test_reset_clears_state);
    if (qtest_has_machine("mhi2-harman")) {
        qtest_add_func("/glbridge/mhi2-harman", test_harman);
    }

    return g_test_run();
}
