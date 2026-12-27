/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* The pixel watch keeps a per-probe line budget for each render target,
 * keyed by framebuffer id and attachment size, and picks targets by size.
 * cc -I tools/mhi2/glforward/host tools/mhi2/glforward/tests/watch_budget.c */
#include <assert.h>
#include "watch_budget.h"

int main(void)
{
    static struct watch_budget b;
    b.limit = 2;

    /* Each (fbo, size) target has its own budget per probe. */
    assert(watch_take(&b, 0, 1440, 540, 3));
    assert(watch_take(&b, 0, 1440, 540, 3));
    assert(!watch_take(&b, 0, 1440, 540, 3));
    assert(watch_take(&b, 0, 1440, 540, 4));
    assert(watch_take(&b, 7, 1440, 540, 3));
    /* A reused framebuffer id with a new attachment size is a new target. */
    assert(watch_take(&b, 7, 512, 256, 3));
    assert(watch_take(&b, 7, 512, 256, 3));
    assert(!watch_take(&b, 7, 512, 256, 3));
    assert(b.n == 3);

    /* Out-of-range probes and a full table never take. */
    assert(!watch_take(&b, 0, 1440, 540, WATCH_PROBES));
    for (unsigned f = 100; b.n < WATCH_TARGETS; f++) assert(watch_take(&b, f, 8, 8, 0));
    assert(!watch_take(&b, 999, 8, 8, 0));

    /* Target filter: unset = window only; "*" = every target; "WxH" = window
     * plus framebuffers of that attachment size. */
    assert(watch_wants(0, 0, 1440, 540));
    assert(!watch_wants(0, 5, 1440, 540));
    assert(watch_wants("*", 5, 64, 64));
    assert(watch_wants("1440x540", 5, 1440, 540));
    assert(!watch_wants("1440x540", 5, 720, 540));
    assert(watch_wants("1440x540", 0, 1440, 540));
    assert(!watch_wants("bogus", 5, 1440, 540));
    return 0;
}
