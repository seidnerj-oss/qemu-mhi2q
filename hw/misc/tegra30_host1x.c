/* Tegra30 HOST1X syncpoints, display methods and limited linear GR2D copies.
 * Register layout: NVIDIA T30 arhost1x_sync.h and Linux host1x01_sync.h.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "hw/misc/tegra30_host1x.h"

static void host1x_update(Tegra30Host1xState *s)
{
    uint32_t pending = 0;
    for (unsigned id = 0; id < 32; id++) {
        if ((int32_t)(s->regs[(0x3400 + id * 4) / 4] -
                      s->regs[(0x3500 + id * 4) / 4]) >= 0) {
            pending |= 1u << id;
        }
    }
    s->regs[0x3040 / 4] |= pending & s->enabled;
    qemu_set_irq(s->irq, !!(s->regs[0x3040 / 4] & s->enabled));
}

static void host1x_schedule(Tegra30Host1xState *s, uint32_t channels);

/* A syncpoint moved: channels waiting on one may continue. */
static void host1x_syncpt_changed(Tegra30Host1xState *s)
{
    host1x_update(s);
    host1x_schedule(s, s->wait_blocked);
}

void tegra30_host1x_increment(Tegra30Host1xState *s, unsigned id)
{
    if (s && id < 32) {
        s->regs[(0x3400 + id * 4) / 4]++;
        host1x_syncpt_changed(s);
    }
}

static bool host1x_fetch(Tegra30Host1xState *s, uint32_t iova, uint32_t *word)
{
    hwaddr pa;
    MemTxResult result;
    if (!tegra30_mc_translate(s->mc, 0x250, iova, &pa)) {
        return false;
    }
    *word = address_space_ldl_le(&address_space_memory, pa,
                                 MEMTXATTRS_UNSPECIFIED, &result);
    return result == MEMTX_OK;
}

/* GR2D register layout follows the T20/T30 G2SB register interface.
 * Only linear, identity stretch blits are implemented at present.
 */
static bool host1x_gr2d_copy(Tegra30Host1xState *s, uint32_t *r)
{
    unsigned format = r[0x1c] & 31;
    unsigned bpp = format == 8 || format == 12 ? 2 : 4;
    unsigned width = r[0x38] & 0x7fff;
    unsigned height = ((r[0x38] >> 16) & 0x7fff) + 1;
    unsigned src_stride = r[0x33] & 0xffff;
    unsigned dst_stride = r[0x2e] & 0xffff;
    uint32_t src = r[0x31], dst = r[0x2b];
    uint8_t buf[0x1000];

    if ((format != 8 && format != 12 && format != 14 && format != 15) ||
        ((r[0x1c] >> 8) & 31) != format || r[0x46] ||
        r[0x11] != 0x1000 || r[0x13] != 0x1000 ||
        r[0x12] || r[0x14] || r[0x39] || r[0x3a] ||
        r[0x37] != r[0x38] || (r[0x1d] & 0x18082038) ||
        width > 4096 || height > 4096 ||
        width * bpp > src_stride || width * bpp > dst_stride) {
        qemu_log_mask(LOG_UNIMP, "host1x: unsupported GR2D stretch blit\n");
        return false;
    }
    /*
     * Copy each row in runs that stay inside one 4 KiB SMMU page on both
     * sides, so each run needs one translation per side and one bulk read
     * and write. The copy runs with the BQL held; per-byte translation
     * made a full-screen blit take ~100 ms.
     */
    for (unsigned y = 0; y < height; y++) {
        uint32_t sa = src + y * src_stride, da = dst + y * dst_stride;
        unsigned left = width * bpp;

        while (left) {
            unsigned n = MIN(left, MIN(0x1000 - (sa & 0xfff),
                                       0x1000 - (da & 0xfff)));
            hwaddr sp, dp;

            if (!tegra30_mc_translate(s->mc, 0x24c, sa, &sp) ||
                !tegra30_mc_translate(s->mc, 0x24c, da, &dp) ||
                address_space_read(&address_space_memory, sp,
                    MEMTXATTRS_UNSPECIFIED, buf, n) != MEMTX_OK ||
                address_space_write(&address_space_memory, dp,
                    MEMTXATTRS_UNSPECIFIED, buf, n) != MEMTX_OK) {
                return false;
            }
            sa += n;
            da += n;
            left -= n;
        }
    }
    return true;
}

static bool host1x_gr2d_method(Tegra30Host1xState *s, unsigned cls,
                               unsigned method, uint32_t value)
{
    unsigned context = cls >= 0x58 ? 2 : cls >= 0x54 ? 1 : 0;
    uint32_t *r = s->gr2d[context];
    if (method >= 0x80) {
        return false;
    }
    if (!method) {
        if ((value & 0xff) >= 32 || ((value >> 8) & 0xff) > 1) {
            return false;
        }
        /* Work is executed synchronously before OP_DONE is reached. */
        tegra30_host1x_increment(s, value & 0xff);
        return true;
    }
    r[method] = value;
    if (method > 0xb && ((r[9] & 0x7f) == method ||
                        (r[10] & 0x7f) == method ||
                        (r[11] & 0x7f) == method)) {
        if (cls == 0x52 || cls == 0x56 || cls == 0x5a) {
            return host1x_gr2d_copy(s, r);
        }
        qemu_log_mask(LOG_UNIMP, "host1x: unsupported GR2D operation\n");
        return false;
    }
    return true;
}

static bool host1x_method(Tegra30Host1xState *s, unsigned ch,
                          unsigned method, uint32_t value)
{
    unsigned cls = s->channel_class[ch];
    if (getenv("TEGRA_DC_DEBUG")) {
        fprintf(stderr, "host1x method class=%03x reg=%03x value=%08x\n", cls, method, value);
    }
    if (cls == 0x51 || cls == 0x52 || cls == 0x55 ||
        cls == 0x56 || cls == 0x59 || cls == 0x5a) {
        return host1x_gr2d_method(s, cls, method, value);
    }
    if (cls == 0x70 || cls == 0x71) {
        hwaddr base = cls == 0x70 ? 0x54200000 : 0x54240000;
        address_space_stl_le(&address_space_memory, base + method * 4,
                             value, MEMTXATTRS_UNSPECIFIED, NULL);
        return true;
    }
    if (cls == 1 && method == 0) {
        tegra30_host1x_increment(s, value & 0xff);
        return true;
    }
    if (cls == 1 && method == 0x10) {
        /* DELAY_USEC: commands already execute synchronously. */
        return true;
    }
    if (cls == 1 && method == 8) {
        unsigned id = value >> 24;
        if (id >= 32) {
            return false;
        }
        if ((int32_t)(s->regs[(0x3400 + id * 4) / 4] -
                      (value & 0xffffff)) < 0) {
            s->wait_blocked |= 1u << ch;
            return false;
        }
        return true;
    }
    if (cls == 1 && (method == 0xb || method == 0xc)) {
        unsigned id = value >> 24;
        if (id >= 8) {
            /* QNX emits base 0xff for jobs without an assigned wait base. */
            return true;
        }
        if (method == 0xb) {
            s->regs[(0x3600 + id * 4) / 4] = value & 0xffffff;
        } else {
            s->regs[(0x3600 + id * 4) / 4] += value & 0xffffff;
        }
        return true;
    }
    qemu_log_mask(LOG_UNIMP, "host1x: unsupported class %x method %x\n", cls, method);
    return false;
}

static void host1x_clear_stop(Tegra30Host1xState *s, unsigned ch)
{
    s->stop_depth[ch] = 0;
    s->op_count[ch] = 0;
}

/*
 * Execute opcodes from *get to end at nesting level depth.  On a stop (an
 * unmet WAIT_SYNCPT, a missing data word, an exhausted budget or an
 * unsupported command) *get stays at the opcode that did not finish and
 * the channel records how to continue (see Tegra30Host1xState), so the
 * next run starts at the word that stopped and nothing before it repeats.
 */
static bool host1x_stream(Tegra30Host1xState *s, unsigned ch,
                          uint32_t *get, uint32_t end, unsigned depth,
                          unsigned *budget)
{
    while (*get != end) {
        uint32_t op, value, next;
        unsigned method, count, mask = 0, code;

        if (depth < s->stop_depth[ch]) {
            /* The gather opened by the opcode at *get stopped earlier. */
            uint32_t gget = s->gather_get[ch][depth];
            if (!host1x_stream(s, ch, &gget, s->gather_end[ch][depth],
                               depth + 1, budget)) {
                s->gather_get[ch][depth] = gget;
                return false;
            }
            s->stop_depth[ch] = depth;
            *get += 8;
            continue;
        }
        if (depth == s->stop_depth[ch] && s->op_count[ch]) {
            /* This level stopped inside the opcode at *get. */
            code = s->op_code[ch];
            method = s->op_method[ch];
            mask = s->op_mask[ch];
            count = s->op_count[ch];
            next = s->op_next[ch];
            s->op_count[ch] = 0;
            goto data;
        }
        if (!*budget) {
            s->budget_blocked |= 1u << ch;
            goto stop;
        }
        if (!host1x_fetch(s, *get, &op)) {
            goto stop;
        }
        (*budget)--;
        next = *get + 4;
        method = (op >> 16) & 0xfff;
        count = op & 0xffff;
        code = op >> 28;
        if (getenv("TEGRA_DC_DEBUG")) {
            fprintf(stderr, "host1x ch%u get=%08x op=%08x\n", ch, *get, op);
        }
        switch (code) {
        case 0:
            s->channel_class[ch] = (op >> 6) & 0x3ff;
            mask = op & 0x3f;
            count = ctpop32(mask);
            break;
        case 1:
        case 2:
            break;
        case 3:
            mask = count;
            count = ctpop32(mask);
            break;
        case 4:
            if (!host1x_method(s, ch, method, op & 0xffff)) {
                goto stop;
            }
            count = 0;
            break;
        case 5:
            *get = (op & 0x0fffffff) << 4;
            continue;
        case 6: {
            uint32_t gather, gend;
            if (depth >= TEGRA30_HOST1X_GATHER_DEPTH ||
                (op & 0xffffc000) != 0x60000000 ||
                !host1x_fetch(s, next, &gather)) {
                goto stop;
            }
            if (getenv("TEGRA_DC_DEBUG")) {
                for (unsigned i = 0; i < MIN(count, 256); i++) {
                    uint32_t word;
                    if (!host1x_fetch(s, gather + i * 4, &word)) {
                        break;
                    }
                    fprintf(stderr, "gather ch%u %08x: %08x\n", ch,
                            gather + i * 4, word);
                }
            }
            gend = gather + count * 4;
            if (!host1x_stream(s, ch, &gather, gend, depth + 1, budget)) {
                /* The inner level recorded stop_depth; keep its position. */
                s->gather_get[ch][depth] = gather;
                s->gather_end[ch][depth] = gend;
                return false;
            }
            next += 4;
            count = 0;
            break;
        }
        case 14: {
            unsigned lock = op & 0xff;
            unsigned subop = (op >> 24) & 15;
            if (lock >= 16 || subop > 1) {
                goto stop;
            }
            uint32_t *owner = &s->regs[(0x3340 + lock * 4) / 4];
            if (!subop) {
                if (*owner && *owner != (1u | (ch << 8))) {
                    s->mlock_blocked |= 1u << ch;
                    goto stop;
                }
                *owner = 1u | (ch << 8);
            } else {
                *owner = 0;
                /* Queued behind this run: schedule never nests runs. */
                host1x_schedule(s, s->mlock_blocked);
            }
            count = 0;
            break;
        }
        default:
            qemu_log_mask(LOG_UNIMP, "host1x: unsupported opcode %08x\n", op);
            goto stop;
        }
    data:
        while (count) {
            unsigned reg = mask ? method + ctz32(mask) : method;
            if (!*budget || next == end || !host1x_fetch(s, next, &value) ||
                !host1x_method(s, ch, reg, value)) {
                if (!*budget) {
                    s->budget_blocked |= 1u << ch;
                }
                /* Resume at this data word, not at the opcode. */
                s->op_code[ch] = code;
                s->op_method[ch] = method;
                s->op_mask[ch] = mask;
                s->op_count[ch] = count;
                s->op_next[ch] = next;
                goto stop;
            }
            (*budget)--;
            mask &= mask - 1;
            if (code == 1) {
                method++;
            }
            count--;
            next += 4;
        }
        *get = next;
    }
    return true;

stop:
    s->stop_depth[ch] = depth;
    return false;
}

static void host1x_channel_run(Tegra30Host1xState *s, unsigned ch)
{
    unsigned base = ch * 0x4000;
    unsigned budget = 4096;
    if (!(s->regs[(base + 0x24) / 4] & 1)) {
        s->wait_blocked &= ~(1u << ch);
        s->budget_blocked &= ~(1u << ch);
        s->mlock_blocked &= ~(1u << ch);
        host1x_stream(s, ch, &s->regs[(base + 0x1c) / 4],
                     s->regs[(base + 0x18) / 4], 0, &budget);
    }
}

/*
 * A channel that used up its budget continues a little later in guest
 * time, so a looping command stream cannot hold the BQL, and the rerun
 * stays deterministic under icount and record/replay.
 */
#define HOST1X_BUDGET_RERUN_NS  1000

static void host1x_arm_budget_timer(Tegra30Host1xState *s)
{
    if (s->budget_blocked && !timer_pending(s->budget_timer)) {
        timer_mod(s->budget_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                   HOST1X_BUDGET_RERUN_NS);
    }
}

static void host1x_budget_rerun(void *opaque)
{
    Tegra30Host1xState *s = opaque;

    host1x_schedule(s, s->budget_blocked);
}

/*
 * Run the given channels.  A run started while another is in progress (an
 * increment inside a command stream waking a waiter) is queued and done
 * after it, so channel runs never nest.
 */
static void host1x_schedule(Tegra30Host1xState *s, uint32_t channels)
{
    s->run_pending |= channels;
    if (s->running) {
        return;
    }
    s->running = true;
    while (s->run_pending) {
        unsigned ch = ctz32(s->run_pending);
        s->run_pending &= s->run_pending - 1;
        host1x_channel_run(s, ch);
    }
    s->running = false;
    host1x_arm_budget_timer(s);
}

static uint64_t host1x_read(void *opaque, hwaddr offset, unsigned size)
{
    Tegra30Host1xState *s = opaque;
    return s->regs[offset / 4];
}

static void host1x_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    Tegra30Host1xState *s = opaque;
    if (getenv("TEGRA_DC_DEBUG")) {
        fprintf(stderr, "host1x %04x <- %08x\n", (unsigned)offset, (unsigned)value);
    }
    if (offset / 0x4000 < 8 && offset % 0x4000 < 0x1000) {
        unsigned ch = offset / 0x4000;
        unsigned reg = offset % 0x4000;
        s->regs[offset / 4] = value;
        if (reg == 0x24 && (value & 4)) {
            s->regs[(ch * 0x4000 + 0x1c) / 4] = s->regs[(ch * 0x4000 + 0x18) / 4];
        }
        if ((reg == 0x24 && (value & 4)) || reg == 0x1c) {
            /* GET moved: a recorded resume point no longer applies. */
            host1x_clear_stop(s, ch);
        }
        if (reg == 0x24 || reg == 0x18) {
            host1x_schedule(s, 1u << ch);
        }
        return;
    }
    switch (offset) {
    case 0x3040:
        s->regs[offset / 4] &= ~value;
        break;
    case 0x3060:
        s->enabled &= ~value;
        break;
    case 0x3068:
        s->enabled |= value;
        break;
    case 0x3700:
        for (unsigned id = 0; id < 32; id++) {
            if (value & (1u << id)) {
                tegra30_host1x_increment(s, id);
            }
        }
        break;
    case 0x3400 ... 0x347f:
        /* The CPU sets a syncpoint value directly. */
        s->regs[offset / 4] = value;
        host1x_syncpt_changed(s);
        return;
    default:
        s->regs[offset / 4] = value;
        break;
    }
    host1x_update(s);
}

static const MemoryRegionOps host1x_ops = {
    .read = host1x_read,
    .write = host1x_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void host1x_reset(DeviceState *dev)
{
    Tegra30Host1xState *s = TEGRA30_HOST1X(dev);
    memset(s->regs, 0, sizeof(s->regs));
    s->enabled = 0;
    memset(s->gr2d, 0, sizeof(s->gr2d));
    memset(s->channel_class, 0, sizeof(s->channel_class));
    for (unsigned ch = 0; ch < 8; ch++) {
        host1x_clear_stop(s, ch);
    }
    s->wait_blocked = 0;
    s->budget_blocked = 0;
    s->mlock_blocked = 0;
    timer_del(s->budget_timer);
    s->run_pending = 0;
    s->running = false;
    qemu_set_irq(s->irq, 0);
}

static void host1x_init(Object *obj)
{
    Tegra30Host1xState *s = TEGRA30_HOST1X(obj);
    memory_region_init_io(&s->iomem, obj, &host1x_ops, s,
                          TYPE_TEGRA30_HOST1X, 0x24000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->budget_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, host1x_budget_rerun, s);
}

static void host1x_finalize(Object *obj)
{
    timer_free(TEGRA30_HOST1X(obj)->budget_timer);
}

/* Resume state indexes gather_get/end and drives the opcode decoder. */
static int host1x_post_load(void *opaque, int version_id)
{
    Tegra30Host1xState *s = opaque;

    for (unsigned ch = 0; ch < 8; ch++) {
        if (s->stop_depth[ch] > TEGRA30_HOST1X_GATHER_DEPTH ||
            s->op_count[ch] > 0xffff ||
            (s->op_count[ch] && s->op_code[ch] > 3)) {
            return -EINVAL;
        }
    }
    s->wait_blocked &= 0xff;
    s->budget_blocked &= 0xff;
    s->mlock_blocked &= 0xff;
    /* A stream without the subsection carries no pending budget rerun. */
    host1x_arm_budget_timer(s);
    return 0;
}

/* Sent only while a channel waits for a budget rerun or an MLOCK release. */
static bool host1x_blocked_needed(void *opaque)
{
    Tegra30Host1xState *s = opaque;

    return s->budget_blocked || s->mlock_blocked;
}

static const VMStateDescription host1x_blocked_vmstate = {
    .name = TYPE_TEGRA30_HOST1X "/blocked",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = host1x_blocked_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(budget_blocked, Tegra30Host1xState),
        VMSTATE_UINT32(mlock_blocked, Tegra30Host1xState),
        VMSTATE_TIMER_PTR(budget_timer, Tegra30Host1xState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription host1x_vmstate = {
    .name = TYPE_TEGRA30_HOST1X,
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = host1x_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Tegra30Host1xState, 0x24000 / 4),
        VMSTATE_UINT32(enabled, Tegra30Host1xState),
        VMSTATE_UINT32_2DARRAY(gr2d, Tegra30Host1xState, 3, 0x80),
        VMSTATE_UINT32_ARRAY(channel_class, Tegra30Host1xState, 8),
        VMSTATE_UINT32_ARRAY_V(stop_depth, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_2DARRAY_V(gather_get, Tegra30Host1xState, 8,
                                 TEGRA30_HOST1X_GATHER_DEPTH, 2),
        VMSTATE_UINT32_2DARRAY_V(gather_end, Tegra30Host1xState, 8,
                                 TEGRA30_HOST1X_GATHER_DEPTH, 2),
        VMSTATE_UINT32_ARRAY_V(op_count, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_ARRAY_V(op_code, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_ARRAY_V(op_method, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_ARRAY_V(op_mask, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_ARRAY_V(op_next, Tegra30Host1xState, 8, 2),
        VMSTATE_UINT32_V(wait_blocked, Tegra30Host1xState, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &host1x_blocked_vmstate,
        NULL
    }
};

static void host1x_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &host1x_vmstate;
    device_class_set_legacy_reset(dc, host1x_reset);
}

static const TypeInfo host1x_info = {
    .name = TYPE_TEGRA30_HOST1X,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Tegra30Host1xState),
    .instance_init = host1x_init,
    .instance_finalize = host1x_finalize,
    .class_init = host1x_class_init,
};
static void host1x_register_types(void)
{
    type_register_static(&host1x_info);
}
type_init(host1x_register_types)
