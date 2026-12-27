/*
 * Sunplus GEMINI RTOS-core IPC stand-in
 *
 * The GEMINI SoC runs Linux on one core and an RTOS on another; the RTOS
 * owns the display, audio DSP and video input. Linux reaches it through a
 * mailbox block and an interrupt. There is no RTOS core in this machine, so
 * this device plays its side of the protocol: it answers every request
 * Linux sends, with real contents for the calls the boot and the UI depend
 * on.
 *
 * Mailbox layout:
 *   +0x00        doorbell, Linux writes 1 after filling its slot
 *   +0x04        busy; must read 0 before Linux sends
 *   +0x10..+0x5f Linux -> RTOS slot: +0x10 request tag, +0x14 word,
 *                +0x18 u16 len | u16 cmd << 16 (bit 15 = response),
 *                +0x1c and +0x20 sequence, +0x24 payload when len <= 0x3c,
 *                else +0x28 = physical address of the payload buffer
 *   +0x5c        Linux's answer to the ready handshake
 *   +0x90..+0xdf RTOS -> Linux slot, same layout
 *   +0xdc        RTOS-ready word, 0x5a5aa5a5
 * A reply echoes the header, sets bit 15 of the cmd field with a 10-bit
 * return code (0 = success) below it, and carries the reply payload inline
 * or in the caller's buffer in RAM. There is one reply slot and no
 * acknowledge, so replies are queued and the next one is posted after the
 * guest has read the last word of the current one.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/gemini_fb.h"
#include "hw/misc/gemini_rtos_ipc.h"
#include "migration/vmstate.h"
#include "system/physmem.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(GeminiRtosIpcState, GEMINI_RTOS_IPC)

#define MBOX_SIZE           0x100
#define MBOX_DOORBELL       0x00
#define MBOX_BUSY           0x04
#define MBOX_TX             0x10    /* Linux -> RTOS slot */
#define MBOX_READY_ANSWER   0x5c
#define MBOX_RX             0x90    /* RTOS -> Linux slot */
#define MBOX_READY          0xdc
#define SLOT_WORDS          (0x50 / 4)
#define INLINE_MAX          0x3c
#define MSG_MAX             0x1000
#define RTOS_READY_MAGIC    0x5a5aa5a5

/* Requests that can wait for their reply at once; more are dropped. */
#define QUEUE_MAX           64

#define CMD_RESPONSE        0x8000
#define CMD_MODE_MASK       0x7000
#define CMD_COUNT           0x1000

/* RTOS commands */
#define IPC_DISP_INIT       0x02
#define IPC_DISP_GET_FB     0x03
#define IPC_AUDIF           0x05
#define IPC_DISP_SWAP_BUFF  0x06
#define IPC_VIDEOIN         0x0f
#define IPC_DISP_WAIT_VSYNC 0x12
#define IPC_DISP_FBBLANK    0x19

/* Display: one 32-bit window. The panel size is UNVERIFIED. */
#define PANEL_W             1024
#define PANEL_H             600
#define PANEL_BPP           32
#define PANEL_NBUF          2
#define FB_ENTRY_SIZE       0x7c
#define VSYNC_NS            (NANOSECONDS_PER_SECOND / 60)

/*
 * Memory the RTOS hands out, in RAM above what the kernel uses. The machine
 * needs 1 GiB of RAM for these to exist.
 */
#define AUDIF_BS_BASE       0x30000000u     /* + stream * 1 MiB */
#define AUDIF_BS_SIZE       0x20000u
#define AUDIF_STREAMS       8
#define RAL_IMG_BASE        0x31000000u     /* + index * 4 MiB */
#define RAL_AUX_BASE        0x32000000u     /* + index * 4 KiB */
#define RAL_COUNT           2

typedef struct GeminiIpcReply {
    uint32_t slot[SLOT_WORDS];
    uint32_t last_off;      /* mailbox offset the guest reads last */
} GeminiIpcReply;

struct GeminiRtosIpcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    bool ready;
    DeviceState *display;

    uint32_t regs[MBOX_SIZE / 4];

    GeminiIpcReply replies[QUEUE_MAX];      /* oldest first */
    uint32_t num_replies;
    GeminiIpcReply vsync_waiters[QUEUE_MAX];
    uint32_t num_vsync_waiters;
    uint32_t posted_last_off;               /* 0 = reply slot is free */
    QEMUTimer *vsync_timer;

    /* display state learned from IPC_DISP_INIT */
    uint32_t fb_base, fb_frame, fb_w, fb_h, fb_nbuf;    /* fb_w 0 = none */

    uint32_t audif_wptr[AUDIF_STREAMS];

    DECLARE_BITMAP(logged, CMD_COUNT);      /* unknown commands seen */
};

static void rtos_post_next(GeminiRtosIpcState *s)
{
    if (s->posted_last_off || !s->num_replies) {
        return;
    }
    memcpy(&s->regs[MBOX_RX / 4], s->replies[0].slot,
           sizeof(s->replies[0].slot));
    s->posted_last_off = s->replies[0].last_off;
    s->num_replies--;
    memmove(&s->replies[0], &s->replies[1],
            s->num_replies * sizeof(s->replies[0]));
    qemu_irq_pulse(s->irq);
}

static void rtos_enqueue(GeminiIpcReply *queue, uint32_t *count,
                         const GeminiIpcReply *r)
{
    if (*count == QUEUE_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "gemini-rtos-ipc: too many requests "
                      "without a reply read, reply dropped\n");
        return;
    }
    queue[(*count)++] = *r;
}

static void rtos_reply(GeminiRtosIpcState *s, const GeminiIpcReply *r)
{
    rtos_enqueue(s->replies, &s->num_replies, r);
    rtos_post_next(s);
}

static void rtos_show(GeminiRtosIpcState *s, uint32_t index)
{
    if (s->display && index < s->fb_nbuf) {
        gemini_fb_show(s->display,
                       s->fb_base + (hwaddr)index * s->fb_frame,
                       s->fb_w, s->fb_h, s->fb_w * 4);
    }
}

static void rtos_disp_get_fb(GeminiRtosIpcState *s, uint8_t *p, uint32_t len)
{
    static const uint32_t bitfields[12] = {
        16, 8, 0,   8, 8, 0,   0, 8, 0,   24, 8, 0,   /* ARGB8888 */
    };
    int i;

    if (len < FB_ENTRY_SIZE) {
        return;
    }
    memset(p, 0, FB_ENTRY_SIZE);
    stl_le_p(p + 0x00, 0);              /* window */
    stl_le_p(p + 0x04, PANEL_W);
    stl_le_p(p + 0x08, PANEL_H);
    stl_le_p(p + 0x0c, PANEL_NBUF);
    stl_le_p(p + 0x10, 0x1000);         /* buffer alignment */
    stl_le_p(p + 0x18, 0);              /* true color */
    pstrcpy((char *)p + 0x1c, 0x16, "osd0");
    stl_le_p(p + 0x34, PANEL_BPP);
    for (i = 0; i < ARRAY_SIZE(bitfields); i++) {
        stl_le_p(p + 0x3c + i * 4, bitfields[i]);
    }
    /* while 0, the kernel asks for the mode again on every pan */
    stl_le_p(p + 0x6c, s->fb_w != 0);
}

static void rtos_disp_init(GeminiRtosIpcState *s, const uint8_t *p,
                           uint32_t len)
{
    uint32_t w, h, nbuf, bpp, align;

    if (len < FB_ENTRY_SIZE || ldl_le_p(p + 0x00) != 0) {
        return;
    }
    w = ldl_le_p(p + 0x04);
    h = ldl_le_p(p + 0x08);
    nbuf = ldl_le_p(p + 0x0c);
    align = ldl_le_p(p + 0x10);
    bpp = ldl_le_p(p + 0x34);
    if (!w || w > GEMINI_FB_MAX_DIM || !h || h > GEMINI_FB_MAX_DIM ||
        bpp != PANEL_BPP || !is_power_of_2(align) || align > MiB) {
        qemu_log_mask(LOG_GUEST_ERROR, "gemini-rtos-ipc: bad display mode "
                      "%ux%u, %u bits, alignment 0x%x\n", w, h, bpp, align);
        return;
    }
    s->fb_base = ldl_le_p(p + 0x70);
    s->fb_w = w;
    s->fb_h = h;
    s->fb_nbuf = nbuf;
    s->fb_frame = ROUND_UP(w * h * 4, align);   /* at most 64 MiB */
    rtos_show(s, 0);
}

/*
 * Audio DSP interface: u32 words, w0 subcommand, w1 status, w2 stream,
 * w3 bitstream buffer address, w4 free, w5 used, w6 size, w7 write pointer,
 * w8 barrier. The stand-in DSP consumes at once: the barrier always equals
 * the write pointer and no sound is played.
 */
static void rtos_audif(GeminiRtosIpcState *s, uint8_t *p, uint32_t len)
{
    uint32_t id;

    if (len < 0x24) {
        return;
    }
    id = ldl_le_p(p + 8) % AUDIF_STREAMS;
    stl_le_p(p + 4, 0);
    switch (ldl_le_p(p)) {
    case 0x09:                          /* get write pointer */
        stl_le_p(p + 28, s->audif_wptr[id]);
        break;
    case 0x0a:                          /* get barrier */
        stl_le_p(p + 32, s->audif_wptr[id]);
        break;
    case 0x0c:                          /* set write pointer */
        s->audif_wptr[id] = ldl_le_p(p + 28);
        break;
    case 0x0e:                          /* get free space */
        stl_le_p(p + 16, AUDIF_BS_SIZE);
        break;
    case 0x0f:                          /* get used space */
        stl_le_p(p + 20, 0);
        break;
    case 0x11:                          /* get buffer address */
        stl_le_p(p + 12, AUDIF_BS_BASE + id * 0x100000);
        break;
    case 0x12:                          /* get buffer address and size */
        stl_le_p(p + 12, AUDIF_BS_BASE + id * 0x100000);
        stl_le_p(p + 24, AUDIF_BS_SIZE);
        break;
    }
}

/*
 * Video input (reverse camera): u16 subcommand at +0, status at +4.
 * 0x3000 returns an assist-line buffer pair (+0x14 image address, +0x18 aux
 * address, +0x1c bytes per pixel, +0x20 width, +0x24 height), 0x3002 the
 * buffer count. Sizes UNVERIFIED.
 */
static void rtos_videoin(uint8_t *p, uint32_t len)
{
    uint32_t sub, idx;

    if (len < 8) {
        return;
    }
    sub = lduw_le_p(p);
    if (sub == 0x3002) {
        stl_le_p(p + 4, RAL_COUNT);
        return;
    }
    stl_le_p(p + 4, 0);
    if (sub == 0x3000 && len >= 0x28) {
        idx = ldl_le_p(p + 12) % RAL_COUNT;
        stl_le_p(p + 0x14, RAL_IMG_BASE + idx * 0x400000);
        stl_le_p(p + 0x18, RAL_AUX_BASE + idx * 0x1000);
        stl_le_p(p + 0x1c, 4);
        stl_le_p(p + 0x20, PANEL_W);
        stl_le_p(p + 0x24, PANEL_H);
    }
}

static void rtos_vsync_tick(void *opaque)
{
    GeminiRtosIpcState *s = opaque;
    uint32_t i;

    for (i = 0; i < s->num_vsync_waiters; i++) {
        rtos_reply(s, &s->vsync_waiters[i]);
    }
    s->num_vsync_waiters = 0;
}

static void rtos_doorbell(GeminiRtosIpcState *s)
{
    uint32_t tx[SLOT_WORDS];
    uint32_t len, cmdword, cmd, phys = 0;
    uint8_t buf[MSG_MAX] = {};
    GeminiIpcReply r = {};
    bool big;

    memcpy(tx, &s->regs[MBOX_TX / 4], sizeof(tx));
    len = tx[2] & 0xffff;
    cmdword = tx[2] >> 16;
    cmd = cmdword & (CMD_COUNT - 1);
    if (cmdword & CMD_RESPONSE) {
        /* Linux answering an RTOS request; this RTOS never sends any */
        return;
    }
    if (len > MSG_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "gemini-rtos-ipc: cmd 0x%x len 0x%x "
                      "is too long, cut\n", cmd, len);
        len = MSG_MAX;
    }
    /* The payload is a byte stream in little-endian registers or in RAM. */
    big = len > INLINE_MAX;
    if (big) {
        phys = tx[6];
        physical_memory_read(phys, buf, len);
    } else {
        for (int i = 0; i < INLINE_MAX / 4; i++) {
            stl_le_p(buf + i * 4, tx[5 + i]);
        }
    }

    switch (cmd) {
    case IPC_DISP_GET_FB:
        rtos_disp_get_fb(s, buf, len);
        break;
    case IPC_DISP_INIT:
        rtos_disp_init(s, buf, len);
        break;
    case IPC_DISP_SWAP_BUFF:
        if (len >= 8 && ldl_le_p(buf) == 0) {
            rtos_show(s, ldl_le_p(buf + 4));
        }
        break;
    case IPC_AUDIF:
        rtos_audif(s, buf, len);
        break;
    case IPC_VIDEOIN:
        rtos_videoin(buf, len);
        break;
    case IPC_DISP_WAIT_VSYNC:
    case IPC_DISP_FBBLANK:
        break;
    default:
        if (!test_and_set_bit(cmd, s->logged)) {
            qemu_log_mask(LOG_UNIMP, "gemini-rtos-ipc: cmd 0x%x len 0x%x "
                          "answered with success, no data\n", cmd, len);
        }
        break;
    }

    r.slot[0] = tx[0];
    r.slot[1] = tx[1];
    r.slot[2] = len | (CMD_RESPONSE | (cmdword & CMD_MODE_MASK)) << 16;
    r.slot[3] = tx[3];
    r.slot[4] = tx[4];
    if (big) {
        physical_memory_write(phys, buf, len);
        r.slot[6] = phys;
        r.last_off = MBOX_RX + 0x18;
    } else {
        for (int i = 0; i < DIV_ROUND_UP(len, 4); i++) {
            r.slot[5 + i] = ldl_le_p(buf + i * 4);
        }
        r.last_off = MBOX_RX + 0x10 + ROUND_UP(len, 4);
    }

    if (cmd == IPC_DISP_WAIT_VSYNC) {
        rtos_enqueue(s->vsync_waiters, &s->num_vsync_waiters, &r);
        if (!timer_pending(s->vsync_timer)) {
            timer_mod(s->vsync_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VSYNC_NS);
        }
        return;
    }
    rtos_reply(s, &r);
}

static uint64_t rtos_read(void *opaque, hwaddr off, unsigned size)
{
    GeminiRtosIpcState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (off == MBOX_BUSY) {
        return 0;   /* never busy */
    }
    if (s->posted_last_off && off == s->posted_last_off) {
        s->posted_last_off = 0;
        rtos_post_next(s);
    }
    return v;
}

static void rtos_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    GeminiRtosIpcState *s = opaque;

    if (off == MBOX_DOORBELL) {
        if (val == 1) {
            rtos_doorbell(s);
        }
        return;
    }
    s->regs[off / 4] = val;
    if (off < MBOX_TX || off > MBOX_READY_ANSWER) {
        qemu_log_mask(LOG_UNIMP, "gemini-rtos-ipc: write 0x%" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", off, val);
    }
}

static const MemoryRegionOps rtos_ops = {
    .read = rtos_read,
    .write = rtos_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rtos_reset(DeviceState *dev)
{
    GeminiRtosIpcState *s = GEMINI_RTOS_IPC(dev);

    timer_del(s->vsync_timer);
    s->num_replies = 0;
    s->num_vsync_waiters = 0;
    s->posted_last_off = 0;
    memset(s->regs, 0, sizeof(s->regs));
    if (s->ready) {
        s->regs[MBOX_READY / 4] = RTOS_READY_MAGIC;
    }
    s->fb_base = 0;
    s->fb_frame = 0;
    s->fb_w = 0;
    s->fb_h = 0;
    s->fb_nbuf = 0;
    memset(s->audif_wptr, 0, sizeof(s->audif_wptr));
}

static void rtos_realize(DeviceState *dev, Error **errp)
{
    GeminiRtosIpcState *s = GEMINI_RTOS_IPC(dev);

    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rtos_vsync_tick, s);
}

static void rtos_init(Object *obj)
{
    GeminiRtosIpcState *s = GEMINI_RTOS_IPC(obj);

    memory_region_init_io(&s->iomem, obj, &rtos_ops, s,
                          TYPE_GEMINI_RTOS_IPC, MBOX_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static bool rtos_state_valid(void *opaque, int version_id)
{
    GeminiRtosIpcState *s = opaque;

    return s->num_replies <= QUEUE_MAX && s->num_vsync_waiters <= QUEUE_MAX &&
           s->fb_w <= GEMINI_FB_MAX_DIM && s->fb_h <= GEMINI_FB_MAX_DIM;
}

static const VMStateDescription vmstate_reply = {
    .name = "gemini-rtos-ipc/reply",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(slot, GeminiIpcReply, SLOT_WORDS),
        VMSTATE_UINT32(last_off, GeminiIpcReply),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_rtos = {
    .name = TYPE_GEMINI_RTOS_IPC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, GeminiRtosIpcState, MBOX_SIZE / 4),
        VMSTATE_STRUCT_ARRAY(replies, GeminiRtosIpcState, QUEUE_MAX, 1,
                             vmstate_reply, GeminiIpcReply),
        VMSTATE_UINT32(num_replies, GeminiRtosIpcState),
        VMSTATE_STRUCT_ARRAY(vsync_waiters, GeminiRtosIpcState, QUEUE_MAX, 1,
                             vmstate_reply, GeminiIpcReply),
        VMSTATE_UINT32(num_vsync_waiters, GeminiRtosIpcState),
        VMSTATE_UINT32(posted_last_off, GeminiRtosIpcState),
        VMSTATE_TIMER_PTR(vsync_timer, GeminiRtosIpcState),
        VMSTATE_UINT32(fb_base, GeminiRtosIpcState),
        VMSTATE_UINT32(fb_frame, GeminiRtosIpcState),
        VMSTATE_UINT32(fb_w, GeminiRtosIpcState),
        VMSTATE_UINT32(fb_h, GeminiRtosIpcState),
        VMSTATE_UINT32(fb_nbuf, GeminiRtosIpcState),
        VMSTATE_UINT32_ARRAY(audif_wptr, GeminiRtosIpcState, AUDIF_STREAMS),
        VMSTATE_VALIDATE("queue and display sizes", rtos_state_valid),
        VMSTATE_END_OF_LIST()
    }
};

static const Property rtos_props[] = {
    DEFINE_PROP_BOOL("ready", GeminiRtosIpcState, ready, true),
    DEFINE_PROP_LINK("display", GeminiRtosIpcState, display,
                     TYPE_GEMINI_FB, DeviceState *),
};

static void rtos_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = rtos_realize;
    device_class_set_legacy_reset(dc, rtos_reset);
    device_class_set_props(dc, rtos_props);
    dc->vmsd = &vmstate_rtos;
    dc->desc = "Sunplus GEMINI RTOS-core IPC stand-in (mailbox responder)";
}

static const TypeInfo rtos_types[] = {
    {
        .name = TYPE_GEMINI_RTOS_IPC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(GeminiRtosIpcState),
        .instance_init = rtos_init,
        .class_init = rtos_class_init,
    },
};

DEFINE_TYPES(rtos_types)
