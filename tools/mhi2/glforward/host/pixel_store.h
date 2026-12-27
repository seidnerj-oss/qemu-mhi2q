/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 *
 * glhost's own pixel transfers use tightly packed buffers. The guest sets
 * GL_PACK_* and GL_UNPACK_* freely (record 55), and its row length and skips
 * would move those transfers outside glhost's buffers.
 */
#ifndef PIXEL_STORE_H
#define PIXEL_STORE_H

#include <stdbool.h>
#include <string.h>

#define PIXEL_STORE_PARAMS 8
/* Alignments first; the rest (row length, skip rows, skip pixels) exists
 * from GLES 3 and <GLES2/gl2.h> does not declare it. */
static const GLenum pixel_store_names[PIXEL_STORE_PARAMS] = {
    GL_PACK_ALIGNMENT, GL_UNPACK_ALIGNMENT,
    0x0D02, 0x0D03, 0x0D04, 0x0CF2, 0x0CF3, 0x0CF4
};

/* Setting or querying GLES 3 state on a GLES 2 context would leave an error
 * the guest reads with glGetError. */
static bool gles3_context(void)
{
    static int gles3 = -1;
    if (gles3 < 0) {
        const char *version = (const char *)glGetString(GL_VERSION);
        gles3 = version && !strncmp(version, "OpenGL ES 3", 11);
    }
    return gles3;
}

/* Whether glhost tracks this parameter. An extension can add the row length
 * and skips to a GLES 2 context, where nothing here would reset them. */
static bool pixel_store_known(GLenum name)
{
    for (int i = 0; i < (gles3_context() ? PIXEL_STORE_PARAMS : 2); i++)
        if (pixel_store_names[i] == name) return true;
    return false;
}

static void pixel_store_tight(GLint saved[PIXEL_STORE_PARAMS])
{
    for (int i = 0; i < (gles3_context() ? PIXEL_STORE_PARAMS : 2); i++) {
        glGetIntegerv(pixel_store_names[i], &saved[i]);
        glPixelStorei(pixel_store_names[i], i < 2 ? 1 : 0);
    }
}

static void pixel_store_restore(const GLint saved[PIXEL_STORE_PARAMS])
{
    for (int i = 0; i < (gles3_context() ? PIXEL_STORE_PARAMS : 2); i++)
        glPixelStorei(pixel_store_names[i], saved[i]);
}

#endif
