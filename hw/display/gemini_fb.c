/*
 * Sunplus GEMINI display output stand-in
 *
 * On the GEMINI SoC the display controller belongs to the second (RTOS)
 * core; Linux only gets framebuffer memory and asks the RTOS over IPC to
 * show it. This device stands in for the panel: it shows whatever guest
 * RAM the RTOS IPC stand-in last pointed it at, as a QEMU console, so
 * screendump and a display backend see what the unit would show.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/display/gemini_fb.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "system/physmem.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(GeminiFbState, GEMINI_FB)

struct GeminiFbState {
    SysBusDevice parent_obj;

    QemuConsole *con;
    DisplaySurface *pending;    /* shown at the next display update */
    bool blank;                 /* show nothing at the next update */

    /* the picture being shown; width 0 means none */
    uint64_t addr;
    uint32_t width, height, stride;
};

static void gemini_fb_unmap(pixman_image_t *image, void *data)
{
    void *ptr = pixman_image_get_data(image);
    hwaddr len = (hwaddr)pixman_image_get_stride(image) *
                 pixman_image_get_height(image);

    physical_memory_unmap(ptr, len, 0, 0);
}

void gemini_fb_show(DeviceState *dev, hwaddr addr, uint32_t width,
                    uint32_t height, uint32_t stride)
{
    GeminiFbState *s = GEMINI_FB(dev);
    hwaddr size, mapsize;
    DisplaySurface *surface;
    void *data;

    if (width < 16 || width > GEMINI_FB_MAX_DIM ||
        height < 16 || height > GEMINI_FB_MAX_DIM ||
        stride < width * 4 || stride > GEMINI_FB_MAX_DIM * 4 || stride % 4) {
        qemu_log_mask(LOG_GUEST_ERROR, "gemini-fb: bad mode %ux%u stride %u\n",
                      width, height, stride);
        return;
    }
    mapsize = size = (hwaddr)stride * height;
    data = physical_memory_map(addr, &mapsize, false);
    if (!data || mapsize != size) {
        if (data) {
            physical_memory_unmap(data, mapsize, 0, 0);
        }
        qemu_log_mask(LOG_GUEST_ERROR, "gemini-fb: 0x%" HWADDR_PRIx
                      " is not RAM\n", addr);
        return;
    }
    surface = qemu_create_displaysurface_from(width, height, PIXMAN_x8r8g8b8,
                                              stride, data);
    pixman_image_set_destroy_function(surface->image, gemini_fb_unmap, NULL);
    g_clear_pointer(&s->pending, qemu_free_displaysurface);
    s->pending = surface;
    s->blank = false;
    s->addr = addr;
    s->width = width;
    s->height = height;
    s->stride = stride;
}

static bool gemini_fb_update(void *opaque)
{
    GeminiFbState *s = opaque;

    if (s->blank) {
        s->blank = false;
        qemu_console_set_surface(s->con, NULL);
    }
    if (s->pending) {
        qemu_console_set_surface(s->con, s->pending);
        s->pending = NULL;
    }
    if (s->width) {
        qemu_console_update_full(s->con);
    }
    return true;
}

static const GraphicHwOps gemini_fb_ops = {
    .gfx_update = gemini_fb_update,
};

static void gemini_fb_reset(DeviceState *dev)
{
    GeminiFbState *s = GEMINI_FB(dev);

    g_clear_pointer(&s->pending, qemu_free_displaysurface);
    s->blank = s->width != 0;
    s->addr = 0;
    s->width = 0;
    s->height = 0;
    s->stride = 0;
}

static void gemini_fb_realize(DeviceState *dev, Error **errp)
{
    GeminiFbState *s = GEMINI_FB(dev);

    s->con = qemu_graphic_console_create(dev, 0, &gemini_fb_ops, s);
}

static int gemini_fb_post_load(void *opaque, int version_id)
{
    GeminiFbState *s = opaque;

    if (s->width) {
        gemini_fb_show(DEVICE(s), s->addr, s->width, s->height, s->stride);
    }
    return 0;
}

static const VMStateDescription vmstate_gemini_fb = {
    .name = TYPE_GEMINI_FB,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = gemini_fb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(addr, GeminiFbState),
        VMSTATE_UINT32(width, GeminiFbState),
        VMSTATE_UINT32(height, GeminiFbState),
        VMSTATE_UINT32(stride, GeminiFbState),
        VMSTATE_END_OF_LIST()
    }
};

static void gemini_fb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = gemini_fb_realize;
    device_class_set_legacy_reset(dc, gemini_fb_reset);
    dc->vmsd = &vmstate_gemini_fb;
    dc->desc = "Sunplus GEMINI display output (RTOS-owned panel stand-in)";
}

static const TypeInfo gemini_fb_types[] = {
    {
        .name = TYPE_GEMINI_FB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(GeminiFbState),
        .class_init = gemini_fb_class_init,
    },
};

DEFINE_TYPES(gemini_fb_types)
