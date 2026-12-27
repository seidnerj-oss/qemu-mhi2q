/*
 * TI TLV320DAC3100 audio DAC, I2C control interface only.
 *
 * Registers are 8-bit and paged: register 0 of every page selects the page,
 * the first byte of a write sets the register pointer and later bytes are
 * stored with auto-increment.  Page 0 register 1 bit 0 is a self-clearing
 * soft reset.  Page 0 register 3 is the overtemperature flag, active low
 * (bit 1 set means normal); drivers check it after setup.  No audio path is
 * modelled: written values are kept so they read back, and the read-only
 * page 0 flag registers keep their reset values.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_TLV320DAC3100 "tlv320dac3100"
OBJECT_DECLARE_SIMPLE_TYPE(TLV320DAC3100State, TLV320DAC3100)

#define DAC_PAGES       16
#define DAC_PAGE_REGS   128

#define P0_SOFT_RESET   0x01
#define P0_OT_FLAG      0x03
#define OT_FLAG_NORMAL  0x02

struct TLV320DAC3100State {
    I2CSlave parent_obj;

    uint8_t regs[DAC_PAGES][DAC_PAGE_REGS];
    uint8_t page;
    uint8_t ptr;
    bool ptr_set;
};

static void tlv320dac3100_reset_regs(TLV320DAC3100State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[0][P0_OT_FLAG] = OT_FLAG_NORMAL;
    s->page = 0;
}

static void tlv320dac3100_reset(DeviceState *dev)
{
    TLV320DAC3100State *s = TLV320DAC3100(dev);

    tlv320dac3100_reset_regs(s);
    s->ptr = 0;
    s->ptr_set = false;
}

/* Page 0 status registers the host cannot write. */
static bool tlv320dac3100_read_only(uint8_t page, uint8_t reg)
{
    return page == 0 && (reg == P0_OT_FLAG || (reg >= 0x24 && reg <= 0x27) ||
                         reg == 0x2c || reg == 0x2e);
}

static int tlv320dac3100_event(I2CSlave *i2c, enum i2c_event event)
{
    TLV320DAC3100State *s = TLV320DAC3100(i2c);

    if (event == I2C_START_SEND) {
        s->ptr_set = false;
    }
    return 0;
}

static uint8_t tlv320dac3100_recv(I2CSlave *i2c)
{
    TLV320DAC3100State *s = TLV320DAC3100(i2c);
    uint8_t reg = s->ptr;

    s->ptr = (s->ptr + 1) % DAC_PAGE_REGS;
    if (reg == 0) {
        return s->page;
    }
    return s->page < DAC_PAGES ? s->regs[s->page][reg] : 0;
}

static int tlv320dac3100_send(I2CSlave *i2c, uint8_t data)
{
    TLV320DAC3100State *s = TLV320DAC3100(i2c);
    uint8_t reg;

    if (!s->ptr_set) {
        s->ptr = data % DAC_PAGE_REGS;
        s->ptr_set = true;
        return 0;
    }
    reg = s->ptr;
    s->ptr = (s->ptr + 1) % DAC_PAGE_REGS;
    if (reg == 0) {
        s->page = data;
    } else if (s->page == 0 && reg == P0_SOFT_RESET) {
        if (data & 1) {
            tlv320dac3100_reset_regs(s);
        }
    } else if (s->page < DAC_PAGES && !tlv320dac3100_read_only(s->page, reg)) {
        s->regs[s->page][reg] = data;
    }
    return 0;
}

static int tlv320dac3100_post_load(void *opaque, int version_id)
{
    TLV320DAC3100State *s = opaque;

    return s->ptr < DAC_PAGE_REGS ? 0 : -EINVAL;
}

static const VMStateDescription tlv320dac3100_vmstate = {
    .name = TYPE_TLV320DAC3100,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = tlv320dac3100_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, TLV320DAC3100State),
        VMSTATE_UINT8_2DARRAY(regs, TLV320DAC3100State, DAC_PAGES,
                              DAC_PAGE_REGS),
        VMSTATE_UINT8(page, TLV320DAC3100State),
        VMSTATE_UINT8(ptr, TLV320DAC3100State),
        VMSTATE_BOOL(ptr_set, TLV320DAC3100State),
        VMSTATE_END_OF_LIST()
    }
};

static void tlv320dac3100_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    device_class_set_legacy_reset(dc, tlv320dac3100_reset);
    dc->vmsd = &tlv320dac3100_vmstate;
    sc->event = tlv320dac3100_event;
    sc->recv = tlv320dac3100_recv;
    sc->send = tlv320dac3100_send;
}

static const TypeInfo tlv320dac3100_info = {
    .name = TYPE_TLV320DAC3100,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(TLV320DAC3100State),
    .class_init = tlv320dac3100_class_init,
};

static void tlv320dac3100_register_types(void)
{
    type_register_static(&tlv320dac3100_info);
}

type_init(tlv320dac3100_register_types)
