/*
 * MHI2 RCC PCIe endpoint (TI 104c:b800) shared by the host bridge models.
 * Endpoint ABI recovered from the firmware's devnp-mib-{mmx,rcc}.so,
 * devb-eide-mmx, devp-iso-mmx-mib2 and mmx-pcie-init.
 * Models enumeration, RCC shared descriptor rings, DMA and MSI transport.
 * The optional external Ethernet peer implements companion CPU services.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "hw/misc/mhi2_rcc_ep.h"

/* A companion is allowed to be slow. Never sleep on its pipe under the BQL:
 * keep ownership of unaccepted descriptors and copy accepted data before
 * returning them to the guest. The existing 1 ms poll drains bounded work. */
static void output_drain(MHI2RCCOutput *out)
{
    unsigned budget = 64 * KiB;
    while (out->count && budget && qemu_chr_fe_backend_open(&out->chr)) {
        unsigned n = MIN(budget, MIN(out->count, MHI2_RCC_TX_BYTES - out->head));
        int written = qemu_chr_fe_write(&out->chr, out->bytes + out->head, n);
        if (written <= 0) { break; }
        out->head = (out->head + written) % MHI2_RCC_TX_BYTES;
        out->count -= written;
        budget -= written;
    }
}

static void output_append(MHI2RCCOutput *out, const uint8_t *data, unsigned size)
{
    unsigned tail = (out->head + out->count) % MHI2_RCC_TX_BYTES;
    unsigned first = MIN(size, MHI2_RCC_TX_BYTES - tail);
    memcpy(out->bytes + tail, data, first);
    memcpy(out->bytes, data + first, size - first);
    out->count += size;
}

static bool output_packet(MHI2RCCOutput *out, const uint8_t *data,
                          unsigned size, bool big_endian)
{
    uint8_t header[4];
    if (!qemu_chr_fe_backend_connected(&out->chr)) { return true; }
    if (size + sizeof(header) > MHI2_RCC_TX_BYTES - out->count) { return false; }
    if (big_endian) { stl_be_p(header, size); }
    else { stl_le_p(header, size); }
    output_append(out, header, sizeof(header));
    output_append(out, data, size);
    return true;
}

static void peer_event(void *opaque, QEMUChrEvent event)
{
    MHI2RCCEndpoint *ep = opaque;
    if (event == CHR_EVENT_CLOSED) {
        ep->peer.head = ep->peer.count = ep->pending_len = 0;
        ep->link_notified = false;
    }
}

static void most_event(void *opaque, QEMUChrEvent event)
{
    MHI2RCCEndpoint *ep = opaque;
    if (event == CHR_EVENT_CLOSED) {
        ep->most_video.head = ep->most_video.count = 0;
    }
}

/* MSI data in cfg 0x58, enable in cfg 0x50 bit 16. */
static void rcc_msi(MHI2RCCEndpoint *ep, unsigned offset)
{
    if (ep->config[0x50 / 4] & BIT(16)) {
        ep->msi(ep->msi_opaque, ((ep->config[0x58 / 4] & 0xff) + offset) & 0xff);
    }
}

static bool rcc_dma(MHI2RCCEndpoint *ep, uint32_t addr, void *data,
                    size_t length, bool write)
{
    unsigned index = (addr & 0xfffffff) >> 23;
    uint32_t window = ep->app[(0x200 + index * 8) / 4];
    uint32_t offset = addr & 0x7fffff;
    if (!(window & 1) || length > 0x800000 - offset) return false;
    hwaddr physical = (window & 0xff800000) + offset;
    return address_space_rw(&address_space_memory, physical,
                            MEMTXATTRS_UNSPECIFIED, data, length, write) == MEMTX_OK;
}

/* devb-eide-mmx forwards ATA accesses through BAR2 and rings doorbell 1.
 * The first two words publish readiness and the controller timing clock.
 * Commands 1/2 are register vectors / repeated data-port I/O; command 3
 * copies up to 64 DMA descriptors and command 4 stops the bus master.
 * Descriptor addresses use the same RCC outbound windows as Ethernet. */
static void ata_irq(void *opaque, int n, int level)
{
    MHI2RCCEndpoint *ep = opaque;
    if (!level) { return; }
    ep->ata_bm_status |= 4;
    rcc_msi(ep, 1);
}

static MHI2RCCEndpoint *ata_dma_owner(const IDEDMA *dma)
{
    return container_of(dma, MHI2RCCEndpoint, ata_dma);
}

static void ata_dma_start(const IDEDMA *dma, IDEState *ide,
                          BlockCompletionFunc *cb)
{
    MHI2RCCEndpoint *ep = ata_dma_owner(dma);
    ep->ata_active = ide;
    ep->ata_dma_cb = cb;
    if (ep->ata_bm_cmd & 1) { cb(ide, 0); }
}

static void ata_dma_inactive(const IDEDMA *dma, bool more)
{
    MHI2RCCEndpoint *ep = ata_dma_owner(dma);
    ep->ata_dma_cb = NULL;
    ep->ata_active = NULL;
    ep->ata_bm_status = (ep->ata_bm_status & ~1) | more;
}

static void ata_dma_restart(const IDEDMA *dma)
{
    MHI2RCCEndpoint *ep = ata_dma_owner(dma);
    ep->ata_prd_index = ep->ata_prd_offset = 0;
}

static void ata_dma_reset(const IDEDMA *dma)
{
    MHI2RCCEndpoint *ep = ata_dma_owner(dma);
    ata_dma_inactive(dma, false);
    ata_dma_restart(dma);
    ep->ata_prd_count = ep->ata_bm_cmd = ep->ata_bm_status = 0;
}

static int ata_dma_rw(const IDEDMA *dma, bool is_write)
{
    MHI2RCCEndpoint *ep = ata_dma_owner(dma);
    IDEState *ide = ep->ata_active;
    while (ide->io_buffer_index < ide->io_buffer_size) {
        unsigned i = ep->ata_prd_index;
        if (i >= ep->ata_prd_count || is_write != ep->ata_dma_read ||
            is_write != !!(ep->ata_bm_cmd & 8)) {
            goto error;
        }
        unsigned length = MIN(ide->io_buffer_size - ide->io_buffer_index,
                              ep->ata_prd[i].size - ep->ata_prd_offset);
        if (!rcc_dma(ep, ep->ata_prd[i].addr + ep->ata_prd_offset,
                     ide->io_buffer + ide->io_buffer_index, length, is_write)) {
            goto error;
        }
        ide->io_buffer_index += length;
        ep->ata_prd_offset += length;
        if (ep->ata_prd_offset == ep->ata_prd[i].size) {
            ep->ata_prd_index++;
            ep->ata_prd_offset = 0;
        }
    }
    return 1;
error:
    ep->ata_bm_status |= 2;
    ide_abort_command(ide);
    ide_bus_set_irq(&ep->ata_bus);
    return 0;
}

static const IDEDMAOps ata_dma_ops = {
    .start_dma = ata_dma_start, .rw_buf = ata_dma_rw,
    .restart_dma = ata_dma_restart, .set_inactive = ata_dma_inactive,
    .reset = ata_dma_reset,
};

static bool ata_port_valid(unsigned port, unsigned bits)
{
    if (port == 0x1f0) { return bits == 16 || bits == 32; }
    if ((port > 0x1f0 && port <= 0x1f7) || port == 0x3f6) {
        return bits == 8;
    }
    if (port == 0 || port == 2 || port == 0x48) {
        return bits == 8 || bits == 16;
    }
    return port >= 0x50 && port <= 0x74 && !(port & 3) && bits == 32;
}

static uint32_t ata_port_read(MHI2RCCEndpoint *ep, unsigned port, unsigned bits)
{
    if (port == 0x1f0) {
        return bits == 16 ? ide_data_readw(&ep->ata_bus, 0) :
                            ide_data_readl(&ep->ata_bus, 0);
    }
    if (port >= 0x1f1 && port <= 0x1f7) {
        return ide_ioport_read(&ep->ata_bus, port & 7);
    }
    if (port == 0x3f6) { return ide_status_read(&ep->ata_bus, 0); }
    if (port == 0) { return ep->ata_bm_cmd; }
    if (port == 2) { return ep->ata_bm_status; }
    return ep->ata_timing[port / 4];
}

static void ata_port_write(MHI2RCCEndpoint *ep, unsigned port,
                           unsigned bits, uint32_t value)
{
    if (port == 0x1f0) {
        if (bits == 16) { ide_data_writew(&ep->ata_bus, 0, value); }
        else { ide_data_writel(&ep->ata_bus, 0, value); }
    } else if (port >= 0x1f1 && port <= 0x1f7) {
        ide_ioport_write(&ep->ata_bus, port & 7, value);
    } else if (port == 0x3f6) {
        ide_ctrl_write(&ep->ata_bus, 0, value);
    } else if (port == 0) {
        bool start = !(ep->ata_bm_cmd & 1) && (value & 1);
        if (!(value & 1)) {
            ide_cancel_dma_sync(&ep->ata_bus.ifs[ep->ata_bus.unit]);
            ata_dma_inactive(&ep->ata_dma, false);
        }
        ep->ata_bm_cmd = value & 9;
        if (start) {
            ep->ata_bm_status |= 1;
            if (ep->ata_dma_cb) { ep->ata_dma_cb(ep->ata_active, 0); }
        }
    } else if (port == 2) {
        ep->ata_bm_status &= ~(value & 6); /* error / interrupt W1C */
    } else {
        /* Timing and UDMA-enable registers are retained. Transfers use the
         * virtual controller clock; no host port I/O is performed. */
        ep->ata_timing[port / 4] = value;
    }
}

static void rcc_ata_command(MHI2RCCEndpoint *ep)
{
    uint8_t *m = ep->ata_mailbox;
    unsigned command = ldl_le_p(m + 8), count = ldl_le_p(m + 12);
    if (!(command & 0x80)) { return; }
    if (command == 0x81) {
        if (count > (sizeof(ep->ata_mailbox) - 20) / 8) { goto invalid; }
        for (unsigned i = 0; i < count; i++) {
            uint8_t *r = m + 20 + i * 8;
            if (!ata_port_valid(lduw_le_p(r), r[2]) || r[3] > 1) {
                goto invalid;
            }
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t *r = m + 20 + i * 8;
            if (r[3]) { stl_le_p(r + 4, ata_port_read(ep, lduw_le_p(r), r[2])); }
            else { ata_port_write(ep, lduw_le_p(r), r[2], ldl_le_p(r + 4)); }
        }
    } else if (command == 0x82) {
        unsigned port = lduw_le_p(m + 20), bits = m[22], bytes = bits / 8;
        if (port != 0x1f0 || !ata_port_valid(port, bits) || m[23] > 1 ||
            count > 8192 / bytes) { goto invalid; }
        for (unsigned i = 0; i < count; i++) {
            uint8_t *p = m + 24 + i * bytes;
            if (m[23]) {
                uint32_t value = ata_port_read(ep, port, bits);
                if (bytes == 2) { stw_le_p(p, value); }
                else { stl_le_p(p, value); }
            } else {
                ata_port_write(ep, port, bits,
                               bytes == 2 ? lduw_le_p(p) : ldl_le_p(p));
            }
        }
    } else if (command == 0x83) {
        unsigned n, total = 0;
        if (ep->ata_bm_cmd & 1 || ldl_le_p(m + 16) > 1) { goto invalid; }
        for (n = 0; n < ARRAY_SIZE(ep->ata_prd); n++) {
            uint32_t addr = ldl_le_p(m + 20 + n * 8);
            uint32_t length = ldl_le_p(m + 24 + n * 8);
            unsigned size = length & 0x7fffffff;
            if (!size || (size & 1) || (addr & 3) || size > 0x40000 - total ||
                size > 0x800000 - (addr & 0x7fffff)) { goto invalid; }
            total += size;
            if (length & BIT(31)) { break; }
        }
        if (n == ARRAY_SIZE(ep->ata_prd)) { goto invalid; }
        ep->ata_prd_count = n + 1;
        for (unsigned i = 0; i <= n; i++) {
            ep->ata_prd[i].addr = ldl_le_p(m + 20 + i * 8);
            ep->ata_prd[i].size = ldl_le_p(m + 24 + i * 8) & 0x7fffffff;
        }
        ep->ata_dma_read = ldl_le_p(m + 16);
        ata_dma_restart(&ep->ata_dma);
    } else if (command == 0x84) {
        ata_port_write(ep, 0, 16, 0);
        ata_port_write(ep, 2, 16, 6);
    } else {
        goto invalid;
    }
    stl_le_p(m + 8, command & ~0x80);
    return;
invalid:
    /* Unknown requests remain busy: never acknowledge an operation we did
     * not perform. The native driver has a bounded timeout for this case. */
    qemu_log_mask(LOG_GUEST_ERROR, "RCC ATA: invalid mailbox command %#x count %u\n",
                  command, count);
}

/* K3342 devp-iso-mmx-mib2: BAR3 channel doorbells, DMA buffer and length.
 * Unencrypted ISO transmit blocks are exported to the simulated MOST sink.
 */
static void rcc_most_command(MHI2RCCEndpoint *ep, unsigned channel)
{
    if (channel >= 8 || !(ep->most_pending & BIT(channel))) return;
    uint32_t command = ep->most[channel];
    uint32_t addr = ep->most[channel + 8], length = ep->most[channel + 16];
    if (command != 0x22222222 || length < 4 || length > 1024 * 1024) {
        ep->most_pending &= ~BIT(channel);
        return;
    }
    if (channel == 3 && qemu_chr_fe_backend_connected(&ep->most_video.chr) &&
        length + 4 > MHI2_RCC_TX_BYTES - ep->most_video.count) {
        return;
    }
    g_autofree uint8_t *block = g_malloc(length);
    if (!rcc_dma(ep, addr, block, length, false)) return;
    if (channel == 3 && !output_packet(&ep->most_video, block, length, false)) {
        return;
    }
    uint32_t done = 0;
    if (!rcc_dma(ep, addr, &done, sizeof(done), true)) return;
    ep->most[channel] = 0;
    ep->most_pending &= ~BIT(channel);
    /* MOST completions ignore the MSI enable bit and never wrap. */
    unsigned vector = (ep->config[0x58 / 4] & 0xff) + channel + 2;
    if (vector < 256) {
        ep->msi(ep->msi_opaque, vector);
    }
}

static ssize_t rcc_deliver(MHI2RCCEndpoint *ep, const uint8_t *buf, size_t size)
{
    if (!(ep->shared[1] & 2) || size > 2048) return size;
    uint32_t *desc = &ep->shared[(0x48 + ep->rx_head * 28) / 4];
    if (!(desc[4] & 0x80000000)) return 0;
    if (!rcc_dma(ep, desc[0], (void *)buf, size, true)) return size;
    desc[1] = size;
    desc[2] = size;
    desc[4] = (desc[4] & 0x3fffffff) | 0x40000000;
    ep->rx_head = (ep->rx_head + 1) % 32;
    ep->shared[0x20 / 4] = ep->rx_head;
    rcc_msi(ep, 0);
    return size;
}

static ssize_t rcc_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    return rcc_deliver(qemu_get_nic_opaque(nc), buf, size);
}

static int peer_can_receive(void *opaque)
{
    MHI2RCCEndpoint *ep = opaque;
    return sizeof(ep->pending) - ep->pending_len;
}

static void peer_receive(void *opaque, const uint8_t *buf, int size)
{
    MHI2RCCEndpoint *ep = opaque;
    memcpy(ep->pending + ep->pending_len, buf, size);
    ep->pending_len += size;
}

static void rcc_poll(void *opaque)
{
    MHI2RCCEndpoint *ep = opaque;
    output_drain(&ep->peer);
    output_drain(&ep->most_video);
    for (unsigned i = 0; i < 8; i++) {
        rcc_most_command(ep, i);
    }
    if (ep->shared[1] & 2) {
        if (!ep->link_notified) {
            ep->link_notified = true;
            rcc_msi(ep, 0);
        }
        for (unsigned packets = 0; packets < 32; packets++) {
            uint8_t packet[2048];
            unsigned total = 0, count, head = ep->tx_head;
            uint32_t *first = &ep->shared[(0x3c8 + head * 28) / 4];
            if (!(first[4] & 0x80000000)) break;
            count = first[4] & 0xffff;
            if (!count || count > 32) break;
            bool valid = true;
            for (unsigned i = 0; i < count; i++) {
                uint32_t *desc = &ep->shared[(0x3c8 + ((head + i) % 32) * 28) / 4];
                unsigned length = desc[1];
                if (!(desc[4] & 0x80000000) || length > sizeof(packet) - total ||
                    !rcc_dma(ep, desc[0], packet + total, length, false)) {
                    valid = false;
                    break;
                }
                total += length;
            }
            if (!valid || total != first[2]) break;
            if (!output_packet(&ep->peer, packet, total, true)) break;
            qemu_send_packet(qemu_get_queue(ep->nic), packet, total);
            for (unsigned i = 0; i < count; i++) {
                uint32_t *desc = &ep->shared[(0x3c8 + ((head + i) % 32) * 28) / 4];
                desc[4] = (desc[4] & 0x3fffffff) | 0x40000000;
            }
            ep->tx_head = (head + count) % 32;
            ep->shared[0x44 / 4] = (ep->tx_head + 31) % 32;
            rcc_msi(ep, 0);
        }
        qemu_flush_queued_packets(qemu_get_queue(ep->nic));
        while (ep->pending_len >= 4) {
            unsigned length = ldl_be_p(ep->pending);
            if (length > 2048) {
                ep->pending_len = 0;
                break;
            }
            if (ep->pending_len < length + 4) break;
            if (!rcc_deliver(ep, ep->pending + 4, length)) break;
            ep->pending_len -= length + 4;
            memmove(ep->pending, ep->pending + length + 4, ep->pending_len);
        }
        qemu_chr_fe_accept_input(&ep->peer.chr);
    }
    timer_mod(ep->poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

uint32_t mhi2_rcc_ep_cfg_read(MHI2RCCEndpoint *ep, unsigned reg)
{
    reg &= ~3U;
    if (reg >= sizeof(ep->config)) {
        return 0; /* No extended capabilities on the RCC endpoint. */
    }
    if (reg == 0x10 && ep->bar_probe[0]) return 0xfffff000;
    if (reg == 0x14 && ep->bar_probe[1]) return 0xffffc000;
    if (reg == 0x18 && ep->bar_probe[2]) return 0xffffc000;
    if (reg == 0x1c && ep->bar_probe[3]) return 0xfffff000;
    return ep->config[reg / 4];
}

void mhi2_rcc_ep_cfg_write(MHI2RCCEndpoint *ep, unsigned reg, uint32_t value)
{
    reg &= ~3U;
    if (reg >= sizeof(ep->config)) {
        return;
    }
    if (reg == 0x10 || reg == 0x14 || reg == 0x18 || reg == 0x1c) {
        unsigned index = (reg - 0x10) / 4;
        ep->bar_probe[index] = value == UINT32_MAX;
        if (!ep->bar_probe[index]) {
            ep->config[reg / 4] = value &
                (index == 1 || index == 2 ? 0xffffc000 : 0xfffff000);
        }
    } else if (reg >= 0x18 && reg <= 0x30) {
        /* BAR4, BAR5 and expansion ROM are absent. */
    } else if (reg == 0x50) {
        ep->config[reg / 4] = (value & 0x00710000) | 0x00080005;
    } else if (reg != 0 && reg != 8 && reg != 0xc && reg != 0x34) {
        ep->config[reg / 4] = value;
    }
}

bool mhi2_rcc_ep_mem_read(MHI2RCCEndpoint *ep, uint64_t addr, uint32_t *value)
{
    uint64_t bar0 = ep->config[0x10 / 4] & ~0xfffU;
    uint64_t bar1 = ep->config[0x14 / 4] & ~0x3fffU;
    uint64_t bar2 = ep->config[0x18 / 4] & ~0x3fffU;
    uint64_t bar3 = ep->config[0x1c / 4] & ~0xfffU;
    if (bar0 && addr >= bar0 && addr - bar0 < sizeof(ep->app)) {
        *value = ep->app[(addr - bar0) / 4];
    } else if (bar1 && addr >= bar1 && addr - bar1 < sizeof(ep->shared)) {
        *value = ep->shared[(addr - bar1) / 4];
    } else if (bar2 && addr >= bar2 && addr - bar2 < sizeof(ep->ata_mailbox)) {
        *value = ldl_le_p(ep->ata_mailbox + addr - bar2);
    } else if (bar3 && addr >= bar3 && addr - bar3 < sizeof(ep->most)) {
        *value = ep->most[(addr - bar3) / 4];
    } else {
        return false;
    }
    return true;
}

bool mhi2_rcc_ep_mem_write(MHI2RCCEndpoint *ep, uint64_t addr, uint32_t value)
{
    uint64_t bar0 = ep->config[0x10 / 4] & ~0xfffU;
    uint64_t bar1 = ep->config[0x14 / 4] & ~0x3fffU;
    uint64_t bar2 = ep->config[0x18 / 4] & ~0x3fffU;
    uint64_t bar3 = ep->config[0x1c / 4] & ~0xfffU;
    if (bar0 && addr >= bar0 && addr - bar0 < sizeof(ep->app)) {
        unsigned offset = addr - bar0;
        ep->app[offset / 4] = value;
        if (offset == 0x54 && value == 1) { rcc_ata_command(ep); }
        if (offset == 0x54 && value >= 2 && value < 10) {
            ep->most_pending |= BIT(value - 2);
            rcc_most_command(ep, value - 2);
        }
        if (offset == 0x7c && value == 0xdeadbeef) {
            /* RCC publishes its ring layout after MMX outbound DMA setup. */
            ep->tx_head = ep->rx_head = 0;
            ep->link_notified = false;
            memset(ep->shared, 0, sizeof(ep->shared));
            ep->shared[0x18 / 4] = 0x48;
            ep->shared[0x1c / 4] = 32;
            ep->shared[0x30 / 4] = 0x48 + 32 * 28;
            ep->shared[0x34 / 4] = 32;
            ep->shared[0x44 / 4] = 31;
            ep->shared[0] = 1;
            qemu_log_mask(LOG_GUEST_ERROR, "RCC PCIe: DMA window ready, rings published\n");
        }
    } else if (bar1 && addr >= bar1 && addr - bar1 < sizeof(ep->shared)) {
        ep->shared[(addr - bar1) / 4] = value;
    } else if (bar2 && addr >= bar2 && addr - bar2 < sizeof(ep->ata_mailbox)) {
        if (addr - bar2 >= 8) { stl_le_p(ep->ata_mailbox + addr - bar2, value); }
    } else if (bar3 && addr >= bar3 && addr - bar3 < sizeof(ep->most)) {
        ep->most[(addr - bar3) / 4] = value;
    } else {
        return false;
    }
    return true;
}

void mhi2_rcc_ep_reset(MHI2RCCEndpoint *ep)
{
    memset(ep->config, 0, sizeof(ep->config));
    memset(ep->app, 0, sizeof(ep->app));
    memset(ep->shared, 0, sizeof(ep->shared));
    memset(ep->ata_mailbox, 0, sizeof(ep->ata_mailbox));
    memset(ep->ata_timing, 0, sizeof(ep->ata_timing));
    stl_le_p(ep->ata_mailbox, 0x80000001); /* ready, DMA stop command */
    stl_le_p(ep->ata_mailbox + 4, 100000000); /* virtual ATA clock, Hz */
    ide_bus_reset(&ep->ata_bus, IDE_RESET_HARDWARE);
    memset(ep->most, 0, sizeof(ep->most));
    ep->most_pending = 0;
    memset(ep->bar_probe, 0, sizeof(ep->bar_probe));
    ep->tx_head = ep->rx_head = 0;
    ep->link_notified = false;
    ep->pending_len = 0;
    ep->peer.head = ep->peer.count = 0;
    ep->most_video.head = ep->most_video.count = 0;
    timer_mod(ep->poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    ep->config[0] = 0xb800104c;
    ep->config[4 / 4] = 0x00100000;
    ep->config[8 / 4] = 0x02000001;
    ep->config[0x34 / 4] = 0x50;
    ep->config[0x50 / 4] = 0x00080005; /* 32-bit, 16 vectors: net, ATA, MOST */
    ep->config[0x3c / 4] = 0x000001ff;
    ep->app[0x300 / 4] = 1;
}

/*
 * Guest-visible register and mailbox state, so a snapshot restore keeps what
 * the guest programmed.  Not carried: an IDE command or bus-master DMA in
 * flight (ata_prd, ata_active), and bytes queued to or from the host-side
 * chardevs (most_video, peer, pending), which belong to the host connection
 * rather than the guest.  The 1 ms poll timer is re-armed by reset and
 * rearms itself, so it needs no state either.
 */
static int mhi2_rcc_ep_post_load(void *opaque, int version_id)
{
    MHI2RCCEndpoint *ep = opaque;

    return ep->tx_head < 32 && ep->rx_head < 32 ? 0 : -EINVAL;
}

/* The field order is that of tegra30-pcie before the endpoint had a file. */
const VMStateDescription vmstate_mhi2_rcc_ep = {
    .name = "mhi2-rcc-ep",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mhi2_rcc_ep_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(config, MHI2RCCEndpoint, 256 / 4),
        VMSTATE_UINT32_ARRAY(app, MHI2RCCEndpoint, 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(shared, MHI2RCCEndpoint, 0x4000 / 4),
        VMSTATE_UINT8_ARRAY(ata_mailbox, MHI2RCCEndpoint, 0x4000),
        VMSTATE_UINT32_ARRAY(ata_timing, MHI2RCCEndpoint, 0x80 / 4),
        VMSTATE_UINT8(ata_bm_cmd, MHI2RCCEndpoint),
        VMSTATE_UINT8(ata_bm_status, MHI2RCCEndpoint),
        VMSTATE_BOOL_ARRAY(bar_probe, MHI2RCCEndpoint, 4),
        VMSTATE_UINT32_ARRAY(most, MHI2RCCEndpoint, 0x1000 / 4),
        VMSTATE_UINT8(most_pending, MHI2RCCEndpoint),
        VMSTATE_UINT32(tx_head, MHI2RCCEndpoint),
        VMSTATE_UINT32(rx_head, MHI2RCCEndpoint),
        VMSTATE_BOOL(link_notified, MHI2RCCEndpoint),
        VMSTATE_END_OF_LIST()
    }
};

void mhi2_rcc_ep_init(MHI2RCCEndpoint *ep, DeviceState *owner,
                      MHI2RCCMSIFn *msi, void *msi_opaque)
{
    ep->owner = owner;
    ep->msi = msi;
    ep->msi_opaque = msi_opaque;
    ep->poll = timer_new_ns(QEMU_CLOCK_VIRTUAL, rcc_poll, ep);
    ide_bus_init(&ep->ata_bus, sizeof(ep->ata_bus), owner, 0, 2);
}

static NetClientInfo rcc_net_info = {
    .type = NET_CLIENT_DRIVER_NIC, .size = sizeof(NICState), .receive = rcc_receive,
};

bool mhi2_rcc_ep_realize(MHI2RCCEndpoint *ep, const char *nic_model,
                         Error **errp)
{
    DeviceState *dev = ep->owner;
    ide_bus_init_output_irq(&ep->ata_bus, qemu_allocate_irq(ata_irq, ep, 0));
    ep->ata_dma.ops = &ata_dma_ops;
    ep->ata_bus.dma = &ep->ata_dma;
    DeviceState *cd = qdev_new("ide-cd");
    qdev_prop_set_uint32(cd, "unit", 0);
    qdev_prop_set_string(cd, "model", "MHI2 VIRTUAL DVD");
    qdev_prop_set_string(cd, "serial", "MHI2-DVD-0001");
    if (ep->ata_drive) {
        BlockBackend *drive = blk_by_name(ep->ata_drive);
        if (!drive) {
            error_setg(errp, "RCC DVD backend '%s' does not exist", ep->ata_drive);
            object_unref(OBJECT(cd));
            return false;
        }
        qdev_prop_set_drive(cd, "drive", drive);
    }
    if (!qdev_realize_and_unref(cd, &ep->ata_bus.qbus, errp)) { return false; }
    qemu_macaddr_default_if_unset(&ep->conf.macaddr);
    ep->nic = qemu_new_nic(&rcc_net_info, &ep->conf, nic_model, dev->id,
                           &dev->mem_reentrancy_guard, ep);
    Chardev *most = qemu_chr_find("mostvideo");
    if (most) {
        if (!qemu_chr_fe_init(&ep->most_video.chr, most, errp)) { return false; }
        qemu_chr_fe_set_handlers(&ep->most_video.chr, NULL, NULL,
                                 most_event, NULL, ep, NULL, true);
    }
    Chardev *peer = qemu_chr_find("rcceth");
    if (peer) {
        if (!qemu_chr_fe_init(&ep->peer.chr, peer, errp)) { return false; }
        qemu_chr_fe_set_handlers(&ep->peer.chr, peer_can_receive, peer_receive,
                                 peer_event, NULL, ep, NULL, true);
    }
    return true;
}
