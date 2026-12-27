/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Window readbacks read framebuffer 0 even while a layer FBO is bound. */
#define main glhost_main
#include "glhost.c"
#undef main
#include <assert.h>

int main(void)
{
    ensure_window(8, 8);
    glClearColor(1, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);   /* window: red */
    GLuint tex, fbo;
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);   /* layer: blue */
    unsigned char p[4];
    read_window(3, 3, 1, 1, p);
    assert(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255);
    GLint bound = 0; glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
    assert(bound == (GLint)fbo);                                /* binding restored */
    puts("check_window_readback: ok");
    return 0;
}
