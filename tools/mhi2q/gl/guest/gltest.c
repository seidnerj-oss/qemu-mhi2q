/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/*
 * GL bridge test client for the mhi2q machine.
 *
 * Built as a shared library whose DT_INIT function renders one frame
 * through the forwarding shim (libEGL.so.1/libGLESv2.so.1) on a pbuffer
 * and then ends the process. Load it into any small program with
 * LD_PRELOAD; no QNX Screen server is needed. The host renderer writes
 * the frame to its frame file on eglSwapBuffers.
 *
 * Draws a dark blue background, a red/green/blue triangle and, when
 * GLTEST_PROGRAM_BINARY names a Z400 program blob file, nothing more:
 * the binary path is exercised separately by the host checks.
 */
typedef unsigned int u32;
typedef int i32;

extern long write(int, const void *, unsigned long);
extern void _exit(int) __attribute__((noreturn));
extern unsigned long strlen(const char *);

extern void *eglGetDisplay(void *);
extern u32 eglInitialize(void *, i32 *, i32 *);
extern u32 eglChooseConfig(void *, const i32 *, void **, i32, i32 *);
extern void *eglCreatePbufferSurface(void *, void *, const i32 *);
extern void *eglCreateContext(void *, void *, void *, const i32 *);
extern u32 eglMakeCurrent(void *, void *, void *, void *);
extern u32 eglSwapBuffers(void *, void *);

extern void glViewport(i32, i32, i32, i32);
extern void glClearColor(float, float, float, float);
extern void glClear(u32);
extern u32 glCreateShader(u32);
extern void glShaderSource(u32, i32, const char *const *, const i32 *);
extern void glCompileShader(u32);
extern u32 glCreateProgram(void);
extern void glAttachShader(u32, u32);
extern void glBindAttribLocation(u32, u32, const char *);
extern void glLinkProgram(u32);
extern void glUseProgram(u32);
extern void glVertexAttribPointer(u32, i32, u32, u32, i32, const void *);
extern void glEnableVertexAttribArray(u32);
extern void glDrawArrays(u32, i32, i32);
extern void glFinish(void);
extern i32 glGetError(void);

#define GL_COLOR_BUFFER_BIT     0x4000
#define GL_FRAGMENT_SHADER      0x8b30
#define GL_VERTEX_SHADER        0x8b31
#define GL_FLOAT                0x1406
#define GL_TRIANGLES            0x0004

static void say(const char *s)
{
    write(1, s, strlen(s));
}

static const char vertex_source[] =
    "attribute vec2 pos;\n"
    "attribute vec3 col;\n"
    "varying vec3 v;\n"
    "void main() { v = col; gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char fragment_source[] =
    "precision mediump float;\n"
    "varying vec3 v;\n"
    "void main() { gl_FragColor = vec4(v, 1.0); }\n";

static u32 shader(u32 type, const char *source)
{
    u32 s = glCreateShader(type);

    glShaderSource(s, 1, &source, 0);
    glCompileShader(s);
    return s;
}

void gltest_init(void)
{
    static const i32 config_attribs[] = { 0x3038 };            /* EGL_NONE */
    static const i32 pbuffer_attribs[] = { 0x3057, 800, 0x3056, 480, 0x3038 };
    static const i32 context_attribs[] = { 0x3098, 2, 0x3038 };
    static const float positions[] = { -0.8f, -0.8f, 0.8f, -0.8f, 0.0f, 0.8f };
    static const float colors[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    void *display, *config = 0, *surface, *context;
    i32 count = 0;
    u32 program;

    say("gltest: start\n");
    display = eglGetDisplay(0);
    if (!eglInitialize(display, 0, 0) ||
        !eglChooseConfig(display, config_attribs, &config, 1, &count)) {
        say("gltest: EGL init failed\n");
        _exit(1);
    }
    surface = eglCreatePbufferSurface(display, config, pbuffer_attribs);
    context = eglCreateContext(display, config, 0, context_attribs);
    eglMakeCurrent(display, surface, surface, context);

    glViewport(0, 0, 800, 480);
    glClearColor(0.05f, 0.10f, 0.30f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, vertex_source));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER, fragment_source));
    glBindAttribLocation(program, 0, "pos");
    glBindAttribLocation(program, 1, "col");
    glLinkProgram(program);
    glUseProgram(program);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, positions);
    glVertexAttribPointer(1, 3, GL_FLOAT, 0, 0, colors);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    eglSwapBuffers(display, surface);
    say(glGetError() ? "gltest: GL error\n" : "gltest: frame sent\n");
    _exit(0);
}
