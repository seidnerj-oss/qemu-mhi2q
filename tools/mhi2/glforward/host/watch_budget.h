/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
#ifndef MHI2_WATCH_BUDGET_H
#define MHI2_WATCH_BUDGET_H

#include <stdio.h>
#include <string.h>

/* Bookkeeping for the pixel watch (MHI2_GL_TRACE_WATCH): each render target,
 * keyed by framebuffer id (0: the window) and color attachment size, gets
 * its own per-probe line budget. A framebuffer id the guest reuses with a
 * new attachment size counts as a new target. */
#define WATCH_PROBES 32
#define WATCH_TARGETS 64

struct watch_budget {
    unsigned limit;   /* lines per probe per target */
    unsigned n;       /* targets seen */
    struct { unsigned fbo; int w, h; unsigned short hits[WATCH_PROBES]; } t[WATCH_TARGETS];
};

/* Spend one line of probe's budget on target (fbo, w x h); 0 when spent,
 * out of range or the target table is full. */
static int watch_take(struct watch_budget *b, unsigned fbo, int w, int h, int probe)
{
    if (probe < 0 || probe >= WATCH_PROBES) return 0;
    unsigned i = 0;
    while (i < b->n && (b->t[i].fbo != fbo || b->t[i].w != w || b->t[i].h != h)) i++;
    if (i == b->n) {
        if (b->n == WATCH_TARGETS) return 0;
        memset(&b->t[i], 0, sizeof(b->t[i]));
        b->t[i].fbo = fbo; b->t[i].w = w; b->t[i].h = h;
        b->n++;
    }
    if (b->t[i].hits[probe] >= b->limit) return 0;
    b->t[i].hits[probe]++;
    return 1;
}

/* MHI2_GL_TRACE_WATCH_FBO: unset watches the window only, "*" every target,
 * "WxH" the window plus framebuffers whose color attachment is W x H. */
static int watch_wants(const char *spec, unsigned fbo, int w, int h)
{
    int sw, sh;
    if (!fbo) return 1;
    if (!spec) return 0;
    if (!strcmp(spec, "*")) return 1;
    return sscanf(spec, "%dx%d", &sw, &sh) == 2 && sw == w && sh == h;
}

#endif
