/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* The per-swap summary counts draws per render target and resets at each swap.
 * cc -I tools/mhi2/glforward/host tools/mhi2/glforward/tests/frame_summary.c */
#include <assert.h>
#include <string.h>
#include "frame_summary.h"

int main(void)
{
    static struct frame_summary s;
    char line[1024];

    /* Draws to the window and two layer framebuffers, one id reused at a new size. */
    frame_summary_add(&s, 0, 1440, 540);
    frame_summary_add(&s, 0, 1440, 540);
    frame_summary_add(&s, 4, 582, 52);
    frame_summary_add(&s, 4, 884, 84);
    frame_summary_add(&s, 0, 1440, 540);
    int n = frame_summary_line(&s, line, sizeof(line), 7, 40983, 123456);
    assert(!strcmp(line, "fsum swap 7 pid 40983 ms 123456 0:1440x540=3 4:582x52=1 4:884x84=1"));
    assert(n == (int)strlen(line));

    /* The line resets the counts: an empty frame lists no targets. */
    frame_summary_line(&s, line, sizeof(line), 8, 40983, 123470);
    assert(!strcmp(line, "fsum swap 8 pid 40983 ms 123470"));

    /* A full table counts the rest as dropped. */
    for (unsigned f = 0; f < FRAME_SUMMARY_TARGETS + 3; f++) frame_summary_add(&s, f, 8, 8);
    frame_summary_line(&s, line, sizeof(line), 9, 1, 1);
    assert(strstr(line, " 31:8x8=1 dropped=3"));
    assert(s.n == 0 && s.dropped == 0);

    /* A short buffer truncates without overflow. */
    frame_summary_add(&s, 0, 1440, 540);
    n = frame_summary_line(&s, line, 20, 10, 1, 1);
    assert(n == 19 && strlen(line) == 19);
    return 0;
}
