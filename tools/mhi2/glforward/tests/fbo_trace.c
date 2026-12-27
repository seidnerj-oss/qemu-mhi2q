/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* MHI2_GL_TRACE_FBO arms on a draw into a matching framebuffer, traces a
 * span of frames, records the framebuffers drawn, and stops after N triggers.
 * cc -I tools/mhi2/glforward/host tools/mhi2/glforward/tests/fbo_trace.c */
#include <assert.h>
#include "fbo_trace.h"

int main(void)
{
    static struct fbo_trace t;

    /* Bad or missing values leave it off. */
    assert(!fbo_trace_parse(&t, NULL));
    assert(!fbo_trace_parse(&t, "670x340"));
    assert(!fbo_trace_parse(&t, "670x340,0,3"));
    assert(!fbo_trace_draw(&t, 5, 5, 40, 670, 340));

    assert(fbo_trace_parse(&t, "670x340,2,2"));
    /* Window and other-size draws do not arm it. */
    assert(!fbo_trace_draw(&t, 10, 0, 0, 0, 0));
    assert(!fbo_trace_draw(&t, 10, 3, 61, 582, 52));
    assert(!fbo_trace_active(&t, 10));

    /* A matching draw arms frames 20 and 21; window draws in them count as traced
     * but are not recorded, other framebuffers are recorded once each. */
    assert(fbo_trace_draw(&t, 20, 5, 40, 670, 340));
    assert(fbo_trace_draw(&t, 20, 5, 40, 670, 340));
    assert(fbo_trace_draw(&t, 20, 0, 0, 0, 0));
    assert(fbo_trace_draw(&t, 20, 17, 543, 1440, 540));
    assert(t.n == 2 && t.t[0].fbo == 5 && t.t[0].tex == 40 && t.t[1].fbo == 17 && t.t[1].w == 1440);
    assert(fbo_trace_active(&t, 20) && fbo_trace_active(&t, 21) && !fbo_trace_active(&t, 22));
    t.n = 0;                                   /* glhost resets after dumping */
    assert(fbo_trace_draw(&t, 21, 0, 0, 0, 0));
    /* A matching draw inside the window does not re-arm or extend it. */
    assert(fbo_trace_draw(&t, 21, 6, 41, 670, 340));
    assert(t.until == 21 && t.triggers == 1 && t.n == 1);
    assert(!fbo_trace_draw(&t, 22, 0, 0, 0, 0));

    /* Second trigger, then the budget is spent. */
    assert(fbo_trace_draw(&t, 30, 6, 41, 670, 340) && t.triggers == 2 && t.n == 1);
    assert(!fbo_trace_draw(&t, 40, 6, 41, 670, 340));
    assert(t.triggers == 2 && !fbo_trace_active(&t, 40));

    /* The table caps at FBO_TRACE_TARGETS distinct framebuffers. */
    assert(fbo_trace_parse(&t, "8x8,1,1"));
    for (unsigned f = 1; f <= FBO_TRACE_TARGETS + 4; f++) fbo_trace_draw(&t, 50, f, f + 100, 8, 8);
    assert(t.n == FBO_TRACE_TARGETS);

    /* "*": a framebuffer drawn every frame never triggers, one that was not
     * drawn in the previous frame does, from swap `from` on. */
    assert(!fbo_trace_parse(&t, "*"));
    assert(fbo_trace_parse(&t, "*,1,2,100"));
    assert(!fbo_trace_draw(&t, 5, 7, 85, 670, 340));   /* before `from` */
    fbo_trace_swap(&t);
    for (unsigned long s = 100; s < 110; s++) {        /* fbo 3 every frame */
        int traced = fbo_trace_draw(&t, s, 3, 61, 582, 52);
        assert(s == 100 ? traced : !traced);           /* fresh only at first sight */
        fbo_trace_swap(&t);
    }
    assert(t.triggers == 1);
    assert(fbo_trace_draw(&t, 110, 3, 61, 582, 52) == 0);
    assert(fbo_trace_draw(&t, 110, 6, 72, 670, 340) == 1);   /* fresh framebuffer */
    assert(t.triggers == 2);
    fbo_trace_swap(&t);
    assert(!fbo_trace_draw(&t, 120, 9, 90, 96, 92));          /* budget spent */
    return 0;
}
