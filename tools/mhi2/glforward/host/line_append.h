/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
#ifndef MHI2_LINE_APPEND_H
#define MHI2_LINE_APPEND_H

#include <stdarg.h>
#include <stdio.h>

/* Append to buf[0..cap) at offset n; returns the new offset, never past
 * cap - 1, so later appends cannot write beyond buf (names come from the
 * guest's shaders). */
static int __attribute__((format(printf, 4, 5)))
append(char *buf, int cap, int n, const char *fmt, ...)
{
    if (n < 0 || n >= cap - 1) return n < 0 ? 0 : cap - 1;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf + n, cap - n, fmt, ap);
    va_end(ap);
    if (r < 0) return n;
    return r >= cap - n ? cap - 1 : n + r;
}

#endif
