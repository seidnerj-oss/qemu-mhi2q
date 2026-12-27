/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Drive mhi2-glhost through the real guest shim, built for the host with the
 * pipe transport: records go to stdout, replies come from stdin.
 * Draws a 3x3 texture over a 16x16 window and writes the center pixel, the
 * texture's middle texel, as 8 hex digits to the output file. The context
 * scenarios check that vertex state follows the GL context, not the thread: a
 * draw that picks up another context's state misses the center.
 * Usage: shim_upload <scenario> <output>; see scenario() for the names. */
#define GLBRIDGE_PIPE_TRANSPORT
/* The shim assumes 32-bit pointers; these tests use no client pointers. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"
#pragma GCC diagnostic ignored "-Wpointer-to-int-cast"
#ifdef __clang__
#pragma GCC diagnostic ignored "-Wvoid-pointer-to-int-cast"
#pragma GCC diagnostic ignored "-Wint-to-void-pointer-cast"
#endif
#include "../guest/gl_shim.c"
#pragma GCC diagnostic pop
#include <stdio.h>
#include <string.h>

int ClockTime(int clock, const unsigned long long *next, unsigned long long *now)
{ (void)clock;(void)next;(void)now; return -1; }

#define GL_TEXTURE_2D 0x0DE1
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNPACK_ALIGNMENT 0x0CF5

static const char *VS = "attribute vec2 pos; varying vec2 uv;"
    " void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }";
static const char *FS = "precision mediump float; varying vec2 uv; uniform sampler2D t;"
    " void main() { gl_FragColor = texture2D(t, uv); }";
static const float TRIANGLE[6] = { -1, -1, 3, -1, -1, 3 };   /* covers the window */
static const float CORNER[6] = { -1, -1, -0.5f, -1, -1, -0.5f };   /* misses the centre */
static const unsigned short INDICES[3] = { 0, 1, 2 };
static u32 program;
static const char *output;

/* 3x3 RGB: the middle texel 445566, the rest 112233. Rows are 9 bytes; the
 * padded layout pads rows 0 and 1 to stride bytes with 0xAB, as GL reads it. */
static unsigned rgb_image(unsigned char *out, unsigned stride)
{
    memset(out, 0xAB, 3 * stride);
    for (unsigned y = 0; y < 3; y++)
        for (unsigned x = 0; x < 3; x++)
            memcpy(out + y * stride + x * 3, x == 1 && y == 1 ? "\x44\x55\x66" : "\x11\x22\x33", 3);
    return 2 * stride + 9;
}

static void *make_current(void)
{
    void *context = eglCreateContext((void *)1, (void *)1, 0, 0);
    eglMakeCurrent((void *)1, (void *)1, (void *)1, context);
    return context;
}
static void release_current(void) { eglMakeCurrent((void *)1, 0, 0, 0); }

static void draw_setup(void)
{
    u32 vs = glCreateShader(0x8B31), fs = glCreateShader(0x8B30);
    program = glCreateProgram();
    glShaderSource(vs, 1, &VS, 0); glCompileShader(vs);
    glShaderSource(fs, 1, &FS, 0); glCompileShader(fs);
    glAttachShader(program, vs); glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "pos");
    glLinkProgram(program); glUseProgram(program);
    u32 vbo; glGenBuffers(1, &vbo); glBindBuffer(0x8892, vbo);
    glBufferData(0x8892, sizeof(TRIANGLE), TRIANGLE, 0x88E4);
    glVertexAttribPointer(0, 2, 0x1406, 0, 0, 0); glEnableVertexAttribArray(0);
    u32 texture; glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, 0x2801, 0x2600);   /* MIN_FILTER NEAREST */
    glTexParameteri(GL_TEXTURE_2D, 0x2800, 0x2600);   /* MAG_FILTER NEAREST */
}

/* Clear, draw (glDrawElements when elements is set) and write the centre
 * pixel to the output file. 0 on success. */
static int finish(int elements)
{
    glClearColor(0, 0, 1, 1); glClear(0x4000);
    if (elements) glDrawElements(4, 3, 0x1403, 0);
    else glDrawArrays(4, 0, 3);
    unsigned char pixel[4] = { 0 };
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    FILE *out = fopen(output, "w");
    if (!out) return 1;
    fprintf(out, "%02x%02x%02x%02x\n", pixel[0], pixel[1], pixel[2], pixel[3]);
    return fclose(out) ? 1 : 0;
}

/* A second context on this thread that draws CORNER from a client array,
 * leaving its own state behind; the caller then returns to its context. */
static void draw_corner_in_other_context(void)
{
    make_current();
    glUseProgram(program);
    glBindBuffer(0x8892, 0);
    glVertexAttribPointer(0, 2, 0x1406, 0, 0, CORNER); glEnableVertexAttribArray(0);
    glBindBuffer(0x8893, 0);
    glDrawArrays(4, 0, 3);
}

/* The context moved to this thread: draw there without re-specifying. */
static float moved_vertices[6];
static void *moved_context;
static int moved_result;
static void *draw_on_second_thread(void *unused)
{
    (void)unused;
    eglMakeCurrent((void *)1, (void *)1, (void *)1, moved_context);
    moved_result = finish(0);
    return 0;
}
/* The shim declares pthreads with the guest's 32-bit pthread_t; the host's
 * is pointer sized, so bind the real functions under other names. */
#define HOST_LABEL2(prefix, name) #prefix #name
#define HOST_LABEL(prefix, name) HOST_LABEL2(prefix, name)
extern int host_pthread_create(void **, const void *, void *(*)(void *), void *)
    __asm__(HOST_LABEL(__USER_LABEL_PREFIX__, pthread_create));
extern int host_pthread_join(void *, void **) __asm__(HOST_LABEL(__USER_LABEL_PREFIX__, pthread_join));

static int scenario(const char *name)
{
    unsigned char image[64];
    if (!strncmp(name, "context-", 8)) {   /* all draw the default-aligned image */
        rgb_image(image, 12);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 3, 3, 0, GL_RGB, GL_UNSIGNED_BYTE, image);
    }
    void *context = eglGetCurrentContext();
    if (!strcmp(name, "context-switch-keeps-attribs")) {
        /* This context's attribute 0 reads the VBO; the other one's reads
         * a client array that must not be uploaded here. */
        draw_corner_in_other_context();
        eglMakeCurrent((void *)1, (void *)1, (void *)1, context);
    } else if (!strcmp(name, "context-switch-keeps-array-buffer")) {
        /* The VBO stays bound here while the other context binds 0, so a
         * pointer set after switching back is an offset into the VBO. */
        draw_corner_in_other_context();
        eglMakeCurrent((void *)1, (void *)1, (void *)1, context);
        glVertexAttribPointer(0, 2, 0x1406, 0, 0, 0);
    } else if (!strcmp(name, "context-switch-keeps-element-buffer")) {
        /* Indices come from this context's EBO, not from a client pointer. */
        u32 ebo; glGenBuffers(1, &ebo); glBindBuffer(0x8893, ebo);
        glBufferData(0x8893, sizeof(INDICES), INDICES, 0x88E4);
        draw_corner_in_other_context();
        eglMakeCurrent((void *)1, (void *)1, (void *)1, context);
        return 2;
    } else if (!strcmp(name, "context-moves-thread")) {
        /* A client array drawn once here, then changed in memory: GL reads
         * client arrays at draw time, so the second thread's draw must
         * upload the new vertices rather than reuse the old upload. */
        memcpy(moved_vertices, CORNER, sizeof(CORNER));
        glBindBuffer(0x8892, 0);
        glVertexAttribPointer(0, 2, 0x1406, 0, 0, moved_vertices);
        glClearColor(0, 0, 1, 1); glClear(0x4000); glDrawArrays(4, 0, 3);
        release_current();
        memcpy(moved_vertices, TRIANGLE, sizeof(TRIANGLE));
        moved_context = context;
        void *thread;
        if (host_pthread_create(&thread, 0, draw_on_second_thread, 0) || host_pthread_join(thread, 0)) return -1;
        return moved_result ? -1 : 3;
    } else if (!strcmp(name, "context-none-ignores-calls")) {
        /* With no current context GL ignores these; none may touch this
         * context's state or read the client pointers. */
        release_current();
        glBindBuffer(0x8892, 0); glBindBuffer(0x8893, 0);
        glVertexAttribPointer(0, 2, 0x1406, 0, 0, 0);
        glEnableVertexAttribArray(1); glDisableVertexAttribArray(0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glDrawArrays(4, 0, 3); glDrawElements(4, 3, 0x1403, 0);
        eglMakeCurrent((void *)1, (void *)1, (void *)1, context);
        if (context_state()->alignment != 4) {
            fprintf(stderr, "alignment changed with no context: %d\n", context_state()->alignment);
            return -1;
        }
    } else if (!strcmp(name, "image-default-alignment")) {
        rgb_image(image, 12);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 3, 3, 0, GL_RGB, GL_UNSIGNED_BYTE, image);
    } else if (!strcmp(name, "image-alignment-one")) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        rgb_image(image, 9);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 3, 3, 0, GL_RGB, GL_UNSIGNED_BYTE, image);
    } else if (!strcmp(name, "image-invalid-alignment-ignored")) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 3);   /* GL_INVALID_VALUE: stays 4 */
        rgb_image(image, 12);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 3, 3, 0, GL_RGB, GL_UNSIGNED_BYTE, image);
    } else if (!strcmp(name, "sub-image-default-alignment")) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 3, 3, 0, GL_RGB, GL_UNSIGNED_BYTE, 0);
        rgb_image(image, 12);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 3, 3, GL_RGB, GL_UNSIGNED_BYTE, image);
    } else if (!strcmp(name, "packed-rgba-under-alignment-eight")) {
        /* The shim's own RGBA images are packed whatever the app set; at
         * alignment 8 GL would read 3x3 RGBA as 16-byte rows (44 bytes). */
        glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        for (unsigned i = 0; i < 9; i++)
            memcpy(image + i * 4, i == 4 ? "\x44\x55\x66\xff" : "\x11\x22\x33\xff", 4);
        packed_rgba_image(GL_TEXTURE_2D, 3, 3, image);
        i32 host = 0;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &host);
        if (host != 8 || context_state()->alignment != 8) {
            fprintf(stderr, "app alignment not restored: host %d, shim %d\n", host, context_state()->alignment);
            return -1;
        }
    } else return 0;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: shim_upload <scenario> <output>\n"); return 2; }
    output = argv[2];
    g_id = 710000;   /* object names clear of other glhost runs' /tmp dumps */
    eglInitialize((void *)1, 0, 0);
    /* Each scenario runs in a second context, so the first one's unpack
     * state (alignment 1 here) must not leak into it. */
    make_current();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    make_current();
    draw_setup();
    int known = scenario(argv[1]);
    if (!known) { fprintf(stderr, "unknown scenario %s\n", argv[1]); return 2; }
    if (known < 0) return 3;
    if (known == 3) return 0;   /* the second thread already wrote the pixel */
    return finish(known == 2);
}
