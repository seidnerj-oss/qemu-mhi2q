/*
 * Sunplus GEMINI small register blocks
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_GEMINI_SYSREGS_H
#define HW_MISC_GEMINI_SYSREGS_H

#define TYPE_GEMINI_SYSREGS "gemini-sysregs"

/* Order of the device's sysbus memory regions */
enum {
    GEMINI_SYSREGS_HWSEM,
    GEMINI_SYSREGS_GPIO_IN,
    GEMINI_SYSREGS_I2CM,
    GEMINI_SYSREGS_GPU,
};

#endif
