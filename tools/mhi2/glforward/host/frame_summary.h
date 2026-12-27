/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
#ifndef MHI2_FRAME_SUMMARY_H
#define MHI2_FRAME_SUMMARY_H

#include <stdio.h>

/* MHI2_GL_FRAME_SUMMARY=1: one line per swap listing how many draws went to
 * each render target since the previous swap, keyed by framebuffer id
 * (0: the window) and color attachment size. Shows when a cached layer is
 * re-rendered into its framebuffer, without tracing every draw. */
#define FRAME_SUMMARY_TARGETS 32

struct frame_summary {
    unsigned n, dropped;
    struct { unsigned fbo; int w, h; unsigned draws; } t[FRAME_SUMMARY_TARGETS];
};

/* Count one draw to target (fbo, w x h); draws past a full table go to
 * "dropped". */
static void frame_summary_add(struct frame_summary *s, unsigned fbo, int w, int h)
{
    unsigned i = 0;
    while (i < s->n && (s->t[i].fbo != fbo || s->t[i].w != w || s->t[i].h != h)) i++;
    if (i == s->n) {
        if (s->n == FRAME_SUMMARY_TARGETS) { s->dropped++; return; }
        s->t[i].fbo = fbo; s->t[i].w = w; s->t[i].h = h; s->t[i].draws = 0;
        s->n++;
    }
    s->t[i].draws++;
}

/* Format "fsum swap S pid P ms M fbo:WxH=draws ..." into out and reset the
 * counts. Returns the line length (truncated to size - 1). */
static int frame_summary_line(struct frame_summary *s, char *out, size_t size, unsigned long swap,
                              unsigned pid, unsigned long long ms)
{
    int n = snprintf(out, size, "fsum swap %lu pid %u ms %llu", swap, pid, ms);
    for (unsigned i = 0; i < s->n && n >= 0 && (size_t)n < size; i++)
        n += snprintf(out + n, size - n, " %u:%dx%d=%u", s->t[i].fbo, s->t[i].w, s->t[i].h, s->t[i].draws);
    if (s->dropped && n >= 0 && (size_t)n < size) n += snprintf(out + n, size - n, " dropped=%u", s->dropped);
    s->n = 0; s->dropped = 0;
    if (n < 0) return 0;
    return (size_t)n < size ? n : (int)size - 1;
}

#endif
