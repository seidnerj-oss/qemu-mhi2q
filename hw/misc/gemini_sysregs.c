/*
 * Sunplus GEMINI small register blocks
 *
 * Four blocks the unit's kernel needs an answer from while it boots. None
 * has anything attached to it in this model:
 *
 *   region 0  hardware semaphores shared with the RTOS core
 *   region 1  GPIO input levels
 *   region 2  I2C master 0 (every transfer ends with an address NACK)
 *   region 3  Vivante GPU identity and idle registers
 *
 * The interrupt output belongs to the I2C master.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/misc/gemini_sysregs.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(GeminiSysregsState, GEMINI_SYSREGS)

#define HWSEM_COUNT             32
#define GPIO_IN_WORDS           4
#define I2CM_SIZE               0x100
#define GPU_SIZE                0x10000

struct GeminiSysregsState {
    SysBusDevice parent_obj;

    MemoryRegion hwsem_mr;
    MemoryRegion gpio_in_mr;
    MemoryRegion i2cm_mr;
    MemoryRegion gpu_mr;
    qemu_irq i2cm_irq;

    bool hwsem_taken[HWSEM_COUNT];
    uint32_t i2cm[I2CM_SIZE / 4];
    uint32_t gpu[GPU_SIZE / 4];
};

/*
 * Hardware semaphores. The kernel takes semaphore n by reading word n until
 * the read returns nonzero, and releases it by writing the word. A read of a
 * free semaphore takes it and returns 1; a read of a taken one returns 0.
 * With no RTOS core, only the kernel ever holds one.
 */
static uint64_t hwsem_read(void *opaque, hwaddr addr, unsigned size)
{
    GeminiSysregsState *s = opaque;
    bool *taken = &s->hwsem_taken[addr >> 2];

    if (*taken) {
        return 0;
    }
    *taken = true;
    return 1;
}

static void hwsem_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned size)
{
    GeminiSysregsState *s = opaque;

    s->hwsem_taken[addr >> 2] = false;
}

static const MemoryRegionOps hwsem_ops = {
    .read = hwsem_read,
    .write = hwsem_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * GPIO input levels, one bit per pin for pins 0-127. Nothing is wired to the
 * pins. Pin 17 is the USB power overcurrent input, active low, so it reads 1
 * (no overcurrent). Every other pin reads 0.
 */
#define GPIO_USB_OC_N           17

static uint64_t gpio_in_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr >> 2 == GPIO_USB_OC_N / 32 ? 1u << (GPIO_USB_OC_N % 32) : 0;
}

static void gpio_in_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "gemini-sysregs: write to GPIO input "
                  "register 0x%" HWADDR_PRIx "\n", addr);
}

static const MemoryRegionOps gpio_in_ops = {
    .read = gpio_in_read,
    .write = gpio_in_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * I2C master 0, with its DMA block at +0x80. No I2C device is modeled, so
 * every transfer the driver starts (manual trigger in the mode register, or
 * GO in the DMA config register) ends at once with an address NACK. Without
 * an answer the driver waits 10 s for each transfer. Other registers are
 * plain storage.
 */
#define I2CM_CTL0               0x00
#define I2CM_CTL1               0x04    /* write 1 clears status bits */
#define I2CM_INT                0x1c
#define I2CM_INT_EN             0x20
#define I2CM_MODE               0x24
#define I2CM_DMA_CONFIG         0x84
#define I2CM_CTL0_SW_RESET      (1u << 15)
#define I2CM_STATUS_MASK        0x3ff
#define I2CM_INT_ADDRESS_NACK   (1u << 4)
#define I2CM_MODE_MANUAL_TRIG   (1u << 0)
#define I2CM_DMA_GO             (1u << 8)

static void i2cm_update(GeminiSysregsState *s)
{
    qemu_set_irq(s->i2cm_irq, !!(s->i2cm[I2CM_INT / 4] &
                                 s->i2cm[I2CM_INT_EN / 4] &
                                 I2CM_STATUS_MASK));
}

static uint64_t i2cm_read(void *opaque, hwaddr addr, unsigned size)
{
    GeminiSysregsState *s = opaque;

    return s->i2cm[addr >> 2];
}

static void i2cm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GeminiSysregsState *s = opaque;

    switch (addr) {
    case I2CM_CTL0:
        if (val & I2CM_CTL0_SW_RESET) {
            s->i2cm[I2CM_INT / 4] = 0;
        }
        s->i2cm[I2CM_CTL0 / 4] = val & ~I2CM_CTL0_SW_RESET;
        break;
    case I2CM_CTL1:
        s->i2cm[I2CM_INT / 4] &= ~(val & I2CM_STATUS_MASK);
        break;
    case I2CM_MODE:
        s->i2cm[I2CM_MODE / 4] = val & ~I2CM_MODE_MANUAL_TRIG;
        if (val & I2CM_MODE_MANUAL_TRIG) {
            s->i2cm[I2CM_INT / 4] |= I2CM_INT_ADDRESS_NACK;
        }
        break;
    case I2CM_DMA_CONFIG:
        s->i2cm[I2CM_DMA_CONFIG / 4] = val & ~I2CM_DMA_GO;
        if (val & I2CM_DMA_GO) {
            s->i2cm[I2CM_INT / 4] |= I2CM_INT_ADDRESS_NACK;
        }
        break;
    default:
        s->i2cm[addr >> 2] = val;
        break;
    }
    i2cm_update(s);
}

static const MemoryRegionOps i2cm_ops = {
    .read = i2cm_read,
    .write = i2cm_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * Vivante GPU: identity and idle registers only, no command execution. The
 * GPU driver refuses to start on an identity it does not know; this is a
 * GC320 one it accepts. Other registers are plain storage.
 */
#define GPU_CLOCK_CONTROL       0x000
#define GPU_IDLE                0x004
#define GPU_CHIP_ID             0x020
#define GPU_CHIP_REV            0x024
#define GPU_CUSTOMER_ID         0x030
#define GPU_PRODUCT_ID          0x0a8
#define GPU_ECO_ID              0x0e8
#define GPU_CLOCK_SOFT_RESET    (1u << 12)
#define GPU_CLOCK_IDLE_ALL      (7u << 16)      /* 3D, 2D and VG idle */

static uint64_t gpu_read(void *opaque, hwaddr addr, unsigned size)
{
    GeminiSysregsState *s = opaque;

    switch (addr) {
    case GPU_CLOCK_CONTROL:
        return (s->gpu[GPU_CLOCK_CONTROL / 4] & ~GPU_CLOCK_SOFT_RESET) |
               GPU_CLOCK_IDLE_ALL;
    case GPU_IDLE:
        return 0x7fffffff;
    case GPU_CHIP_ID:
        return 0x320;
    case GPU_CHIP_REV:
        return 0x5350;
    case GPU_CUSTOMER_ID:
        return 0x206;
    case GPU_PRODUCT_ID:
        return 0x5202;
    case GPU_ECO_ID:
        return 0;
    default:
        return s->gpu[addr >> 2];
    }
}

static void gpu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GeminiSysregsState *s = opaque;

    s->gpu[addr >> 2] = val;
}

static const MemoryRegionOps gpu_ops = {
    .read = gpu_read,
    .write = gpu_write,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void gemini_sysregs_reset(DeviceState *dev)
{
    GeminiSysregsState *s = GEMINI_SYSREGS(dev);

    memset(s->hwsem_taken, 0, sizeof(s->hwsem_taken));
    memset(s->i2cm, 0, sizeof(s->i2cm));
    memset(s->gpu, 0, sizeof(s->gpu));
    i2cm_update(s);
}

static void gemini_sysregs_init(Object *obj)
{
    GeminiSysregsState *s = GEMINI_SYSREGS(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->hwsem_mr, obj, &hwsem_ops, s,
                          "gemini-hwsem", HWSEM_COUNT * 4);
    memory_region_init_io(&s->gpio_in_mr, obj, &gpio_in_ops, s,
                          "gemini-gpio-in", GPIO_IN_WORDS * 4);
    memory_region_init_io(&s->i2cm_mr, obj, &i2cm_ops, s,
                          "gemini-i2cm0", I2CM_SIZE);
    memory_region_init_io(&s->gpu_mr, obj, &gpu_ops, s,
                          "gemini-gpu", GPU_SIZE);
    sysbus_init_mmio(sbd, &s->hwsem_mr);
    sysbus_init_mmio(sbd, &s->gpio_in_mr);
    sysbus_init_mmio(sbd, &s->i2cm_mr);
    sysbus_init_mmio(sbd, &s->gpu_mr);
    sysbus_init_irq(sbd, &s->i2cm_irq);
}

static const VMStateDescription vmstate_gemini_sysregs = {
    .name = TYPE_GEMINI_SYSREGS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(hwsem_taken, GeminiSysregsState, HWSEM_COUNT),
        VMSTATE_UINT32_ARRAY(i2cm, GeminiSysregsState, I2CM_SIZE / 4),
        VMSTATE_UINT32_ARRAY(gpu, GeminiSysregsState, GPU_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void gemini_sysregs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, gemini_sysregs_reset);
    dc->vmsd = &vmstate_gemini_sysregs;
    dc->desc = "Sunplus GEMINI semaphore, GPIO, I2C and GPU ID registers";
}

static const TypeInfo gemini_sysregs_types[] = {
    {
        .name = TYPE_GEMINI_SYSREGS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(GeminiSysregsState),
        .instance_init = gemini_sysregs_init,
        .class_init = gemini_sysregs_class_init,
    },
};

DEFINE_TYPES(gemini_sysregs_types)
