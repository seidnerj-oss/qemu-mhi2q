/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
#ifndef MHI2_FBO_TRACE_H
#define MHI2_FBO_TRACE_H

#include <stdio.h>
#include <string.h>

/* MHI2_GL_TRACE_FBO="WxH,frames,triggers[,from]": the first draw into a
 * framebuffer whose color attachment is WxH starts tracing
 * (MHI2_GL_TRACE_DRAWS) for that frame and the next frames-1, up to
 * triggers times, from swap `from` on (default 0). WxH "*" matches any
 * framebuffer that was not drawn in the previous frame, so layers redrawn
 * every frame do not trigger and a cache that is re-rendered only now and
 * then does, whatever its size. At the end of each traced frame glhost
 * dumps the color texture of every framebuffer drawn in it. */
#define FBO_TRACE_TARGETS 16

struct fbo_trace {
    int w, h, any; unsigned span, max_triggers; unsigned long first;  /* configuration */
    unsigned triggers; long from, until;     /* traced swaps [from, until] */
    unsigned n;                              /* framebuffers drawn this traced frame */
    struct { unsigned fbo, tex; int w, h; } t[FBO_TRACE_TARGETS];
    unsigned prev_n, cur_n, prev[FBO_TRACE_TARGETS], cur[FBO_TRACE_TARGETS];
};

/* Parse the variable; returns 1 and arms t, or 0 (t left off) on a bad or
 * missing value. */
static int fbo_trace_parse(struct fbo_trace *t, const char *s)
{
    int w = 0, h = 0, any = 0; unsigned span, max; unsigned long first = 0;
    memset(t, 0, sizeof(*t));
    t->from = t->until = -1;
    if (!s) return 0;
    if (s[0] == '*') {
        any = 1;
        if (sscanf(s + 1, ",%u,%u,%lu", &span, &max, &first) < 2) return 0;
    } else if (sscanf(s, "%dx%d,%u,%u,%lu", &w, &h, &span, &max, &first) < 4 || w <= 0 || h <= 0) {
        return 0;
    }
    if (!span || !max) return 0;
    t->w = w; t->h = h; t->any = any; t->span = span; t->max_triggers = max; t->first = first;
    return 1;
}

static int fbo_trace_active(const struct fbo_trace *t, unsigned long swap)
{
    return t->span && t->from >= 0 && (long)swap >= t->from && (long)swap <= t->until;
}

static int fbo_trace_in(const unsigned *set, unsigned n, unsigned fbo)
{
    for (unsigned i = 0; i < n; i++) if (set[i] == fbo) return 1;
    return 0;
}

/* Call once per swap, before the next frame's draws. */
static void fbo_trace_swap(struct fbo_trace *t)
{
    memcpy(t->prev, t->cur, sizeof(t->cur));
    t->prev_n = t->cur_n; t->cur_n = 0;
}

/* One draw in frame `swap` into framebuffer fbo (0: the window) whose color
 * attachment is texture tex of w x h. Returns 1 when the frame is traced. */
static int fbo_trace_draw(struct fbo_trace *t, unsigned long swap, unsigned fbo, unsigned tex, int w, int h)
{
    if (!t->span) return 0;
    int fresh = fbo && !fbo_trace_in(t->prev, t->prev_n, fbo);
    if (fbo && !fbo_trace_in(t->cur, t->cur_n, fbo) && t->cur_n < FBO_TRACE_TARGETS) t->cur[t->cur_n++] = fbo;
    int match = fbo && (t->any ? fresh : (w == t->w && h == t->h));
    if (!fbo_trace_active(t, swap) && match && swap >= t->first && t->triggers < t->max_triggers) {
        t->triggers++;
        t->from = (long)swap; t->until = (long)swap + (long)t->span - 1;
        t->n = 0;
    }
    if (!fbo_trace_active(t, swap)) return 0;
    if (fbo) {
        unsigned i = 0;
        while (i < t->n && (t->t[i].fbo != fbo || t->t[i].tex != tex)) i++;
        if (i == t->n && t->n < FBO_TRACE_TARGETS) {
            t->t[i].fbo = fbo; t->t[i].tex = tex; t->t[i].w = w; t->t[i].h = h;
            t->n++;
        }
    }
    return 1;
}

#endif
