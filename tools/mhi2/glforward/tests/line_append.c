/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* append() never writes past its buffer, however much is appended.
 * cc -I tools/mhi2/glforward/host tools/mhi2/glforward/tests/line_append.c */
#include <assert.h>
#include <string.h>
#include "line_append.h"

int main(void)
{
    struct { char line[64]; char guard[16]; } b;
    char name[64];
    memset(&b, 0, sizeof(b));
    memset(b.guard, 0x5a, sizeof(b.guard));
    memset(name, 'u', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;

    /* The old n += snprintf() pattern passed the buffer end here. */
    int n = append(b.line, sizeof(b.line), 0, "draw %u", 1u);
    for (int i = 0; i < 8; i++) {
        n = append(b.line, sizeof(b.line), n, " %s=%.3g,%.3g,%.3g,%.3g", name, 1.0, 2.0, 3.0, 4.0);
        assert(n >= 0 && n <= (int)sizeof(b.line) - 1);
    }
    n = append(b.line, sizeof(b.line), n, " active=%d", 3);
    assert(n == (int)sizeof(b.line) - 1);
    assert(b.line[sizeof(b.line) - 1] == 0);
    for (size_t i = 0; i < sizeof(b.guard); i++) {
        assert(b.guard[i] == 0x5a);
    }

    /* Short appends are exact. */
    char s[32];
    n = append(s, sizeof(s), 0, "a%d", 1);
    n = append(s, sizeof(s), n, "b");
    assert(n == 3 && !strcmp(s, "a1b"));
    return 0;
}
