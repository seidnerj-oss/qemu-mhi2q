/*
 * The connection between two processors of one Qualcomm chip that run in two
 * QEMU processes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/misc/qcom-proc-link.h"
#include "migration/vmstate.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/runstate.h"
#include "trace.h"

/* Events: one bit for each interrupt line, and these */
#define EVENT_BOOT              BIT(29)
#define EVENT_START             BIT(30)
#define EVENT_RESET             BIT(31)

#define LOCK_STRIDE             0x1000

struct QcomProcLinkControl {
    uint32_t pending[2];        /* events for the owner, and for the other */
    uint32_t lock[QCOM_PROC_LINK_LOCKS]; /* who holds it, or 0 */
    uint32_t entry;             /* where the other CPU starts */
};

/*
 * An event that is still pending is not sent twice, like an interrupt that the
 * other processor has not taken yet.  So the few bytes on their way never fill
 * the connection.  Without a connection the event waits for one.
 */
static void link_send(QcomProcLinkState *s, uint32_t event)
{
    static const uint8_t wake;

    trace_qcom_proc_link_send(event);
    if (!qatomic_fetch_or(&s->control->pending[s->owner], event)) {
        qemu_chr_fe_write_all(&s->chr, &wake, sizeof(wake));
    }
}

static void link_start(QcomProcLinkState *s)
{
    s->running = true;
    if (s->owner) {
        link_send(s, EVENT_START);
    } else if (!s->wait_for_boot || s->boot_after_reset) {
        s->booted = true;
        s->boot_after_reset = false;
        qemu_irq_pulse(s->start);
    }
}

static void link_boot(QcomProcLinkState *s)
{
    if (s->booted) {
        /* The owner has loaded the program again.  Only this side resets. */
        s->reset_by_peer = true;
        s->start_after_reset = true;
        s->boot_after_reset = true;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        s->boot_after_reset = true;
        link_start(s);
    }
}

/* Runs as soon as the reset of the whole machine is done. */
static void link_timer(void *opaque)
{
    link_start(opaque);
}

static void link_receive(QcomProcLinkState *s)
{
    uint32_t events = qatomic_xchg(&s->control->pending[!s->owner], 0);

    if (events) {
        trace_qcom_proc_link_receive(events);
    }
    if (events & EVENT_START) {
        if (s->running) {
            /* The owner has written the RAM again. */
            events |= EVENT_RESET;
        }
        if (s->reset_by_peer || (events & EVENT_RESET)) {
            s->start_after_reset = true;
        } else {
            link_start(s);
        }
    }
    if (events & EVENT_RESET) {
        s->reset_by_peer = true;
        s->boot_after_reset = false;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
    if ((events & EVENT_BOOT) && s->wait_for_boot && s->running &&
        !s->reset_by_peer) {
        link_boot(s);
    }
    for (int i = 0; i < QCOM_PROC_LINK_LINES; i++) {
        if (events & BIT(i)) {
            qemu_irq_pulse(s->interrupt[i]);
        }
    }
}

static int link_can_read(void *opaque)
{
    return 64;
}

static void link_read(void *opaque, const uint8_t *buf, int size)
{
    link_receive(opaque);
}

static void link_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_OPENED) {
        link_receive(opaque);
    }
}

static void link_doorbell(void *opaque, int n, int level)
{
    if (level) {
        link_send(opaque, BIT(n));
    }
}

static uint64_t locks_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomProcLinkState *s = opaque;

    return addr % LOCK_STRIDE ? 0 :
           qatomic_load_acquire(&s->control->lock[addr / LOCK_STRIDE]);
}

/* A processor takes a free lock with its number, and releases it with 0. */
static void locks_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomProcLinkState *s = opaque;
    uint32_t *lock = &s->control->lock[addr / LOCK_STRIDE];

    if (addr % LOCK_STRIDE) {
        return;
    }
    if (val) {
        qatomic_cmpxchg(lock, 0, (uint32_t)val);
    } else {
        qatomic_store_release(lock, 0);
    }
}

static const MemoryRegionOps locks_ops = {
    .read = locks_read,
    .write = locks_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qcom_proc_link_reset_hold(Object *obj, ResetType type)
{
    QcomProcLinkState *s = QCOM_PROC_LINK(obj);

    if (s->running && !s->reset_by_peer) {
        link_send(s, EVENT_RESET);
    }
    if (s->owner) {
        memset(s->control->lock, 0, sizeof(s->control->lock));
    }
    if (s->owner || s->start_after_reset) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    } else {
        timer_del(s->timer);
    }
    s->running = false;
    s->booted = false;
    s->reset_by_peer = false;
    s->start_after_reset = false;
}

static void qcom_proc_link_realize(DeviceState *dev, Error **errp)
{
    QcomProcLinkState *s = QCOM_PROC_LINK(dev);
    MemoryRegion *mr;

    if (!s->backend || !qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "the link needs a control file and a chardev");
        return;
    }
    mr = host_memory_backend_get_memory(s->backend);
    if (!memory_region_is_ram(mr) ||
        memory_region_size(mr) < sizeof(*s->control)) {
        error_setg(errp, "the control file is too small");
        return;
    }
    s->control = memory_region_get_ram_ptr(mr);
    host_memory_backend_set_mapped(s->backend, true);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, link_timer, s);

    memory_region_init_io(&s->locks, OBJECT(dev), &locks_ops, s,
                          TYPE_QCOM_PROC_LINK ".locks",
                          QCOM_PROC_LINK_LOCKS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->locks);
    qdev_init_gpio_in(dev, link_doorbell, QCOM_PROC_LINK_LINES);
    qdev_init_gpio_out_named(dev, s->interrupt, "interrupt",
                             QCOM_PROC_LINK_LINES);
    qdev_init_gpio_out_named(dev, &s->start, "start", 1);
    qemu_chr_fe_set_handlers(&s->chr, link_can_read, link_read, link_event,
                             NULL, s, NULL, true);
}

void qcom_proc_link_boot(DeviceState *dev, uint32_t entry)
{
    QcomProcLinkState *s = QCOM_PROC_LINK(dev);

    qatomic_set(&s->control->entry, entry);
    link_send(s, EVENT_BOOT);
}

uint32_t qcom_proc_link_entry(DeviceState *dev)
{
    return qatomic_read(&QCOM_PROC_LINK(dev)->control->entry);
}

DeviceState *qcom_proc_link_create(MachineState *ms, const char *chardev,
                                   const char *control, bool owner,
                                   bool wait_for_boot, hwaddr locks_base)
{
    DeviceState *dev = qdev_new(TYPE_QCOM_PROC_LINK);
    Chardev *chr = chardev ? qemu_chr_find(chardev) : NULL;
    Object *backend = control ?
        object_resolve_path_component(object_get_objects_root(), control) :
        NULL;

    if (!chr || !backend) {
        error_report("link-chardev and link-control must name a character "
                     "device and a memory backend");
        exit(EXIT_FAILURE);
    }
    if (!ms->ram || !qemu_ram_is_shared(ms->ram->ram_block)) {
        error_report("a linked machine needs shared RAM: -machine "
                     "memory-backend=<a memory-backend-file with share=on>");
        exit(EXIT_FAILURE);
    }
    qdev_prop_set_bit(dev, "owner", owner);
    qdev_prop_set_bit(dev, "wait-for-boot", wait_for_boot);
    qdev_prop_set_chr(dev, "chardev", chr);
    object_property_set_link(OBJECT(dev), "control", backend, &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, locks_base);
    return dev;
}

static const Property qcom_proc_link_properties[] = {
    DEFINE_PROP_BOOL("owner", QcomProcLinkState, owner, false),
    DEFINE_PROP_BOOL("wait-for-boot", QcomProcLinkState, wait_for_boot, false),
    DEFINE_PROP_LINK("control", QcomProcLinkState, backend,
                     TYPE_MEMORY_BACKEND, HostMemoryBackend *),
    DEFINE_PROP_CHR("chardev", QcomProcLinkState, chr),
};

static const VMStateDescription vmstate_qcom_proc_link = {
    .name = TYPE_QCOM_PROC_LINK,
    .unmigratable = 1,
};

static void qcom_proc_link_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = qcom_proc_link_realize;
    dc->vmsd = &vmstate_qcom_proc_link;
    rc->phases.hold = qcom_proc_link_reset_hold;
    device_class_set_props(dc, qcom_proc_link_properties);
}

static const TypeInfo qcom_proc_link_types[] = {
    {
        .name = TYPE_QCOM_PROC_LINK,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomProcLinkState),
        .class_init = qcom_proc_link_class_init,
    },
};

DEFINE_TYPES(qcom_proc_link_types)
