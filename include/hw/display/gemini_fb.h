/*
 * Sunplus GEMINI display output stand-in
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_GEMINI_FB_H
#define HW_DISPLAY_GEMINI_FB_H

#include "hw/core/sysbus.h"

#define TYPE_GEMINI_FB "gemini-fb"

#define GEMINI_FB_MAX_DIM   4096    /* largest width or height, in pixels */

/*
 * Show the guest RAM at @addr as an ARGB8888 (little-endian, B G R A in
 * memory) picture of @width x @height with @stride bytes per line.
 * Called by the RTOS IPC stand-in when the kernel's framebuffer driver
 * configures or flips its buffers. A bad size or address is logged and
 * leaves the picture as it was.
 */
void gemini_fb_show(DeviceState *dev, hwaddr addr, uint32_t width,
                    uint32_t height, uint32_t stride);

#endif
