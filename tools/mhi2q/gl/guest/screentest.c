/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/*
 * Screen path test client for the mhi2q GL shim (built with GLBRIDGE_SCREEN).
 *
 * Like gltest.c, a shared library whose DT_INIT function runs the test and
 * ends the process, loaded with LD_PRELOAD. It defines stand-ins for the
 * libscreen functions the shim uses, backed by static buffers, so no Screen
 * server is needed:
 *
 * - window: a 64x32 RGBA8888 window whose usage, like the HMI's, is only
 *   OPENGL_ES2, so its buffers have no CPU pointer until the shim adds
 *   READ|WRITE and recreates them. The test clears it to one color and
 *   its top half (GL rows 16-31) to another, swaps, and checks that the
 *   posted buffer holds the top color in row 0 and the bottom color in the
 *   last row, in Screen's B, G, R, A byte order;
 * - image: a 2x2 pixmap of one color, made into an EGLImage with
 *   EGL_NATIVE_PIXMAP_KHR (through eglGetProcAddress, as libipte does),
 *   bound to GL_TEXTURE_EXTERNAL_OES and drawn with samplerExternalOES over
 *   the whole window; the posted buffer must hold that color;
 * - pixmap surface: a 16x8 pixmap made current with eglCreatePixmapSurface,
 *   cleared, then glFinish; the pixmap buffer must hold the clear color, as
 *   the display manager relies on. Like the display manager's, the pixmap
 *   starts with GLES-only usage and no CPU pointer, so the shim must add
 *   READ|WRITE and recreate its buffer first.
 *
 * Prints "screentest: window ok", "image ok" and "pixmap ok", or what differed.
 */
typedef unsigned int u32;
typedef int i32;
#define EXPORT __attribute__((visibility("default")))

extern long write(int, const void *, unsigned long);
extern void _exit(int) __attribute__((noreturn));
extern unsigned long strlen(const char *);
extern int snprintf(char *, unsigned long, const char *, ...);

extern void *eglGetDisplay(void *);
extern u32 eglInitialize(void *, i32 *, i32 *);
extern u32 eglChooseConfig(void *, const i32 *, void **, i32, i32 *);
extern void *eglCreateWindowSurface(void *, void *, void *, const i32 *);
extern void *eglCreatePixmapSurface(void *, void *, void *, const i32 *);
extern void glFinish(void);
extern void *eglCreateContext(void *, void *, void *, const i32 *);
extern u32 eglMakeCurrent(void *, void *, void *, void *);
extern u32 eglSwapBuffers(void *, void *);
extern void *eglGetProcAddress(const char *);

extern void glViewport(i32, i32, i32, i32);
extern void glClearColor(float, float, float, float);
extern void glClear(u32);
extern void glEnable(u32);
extern void glDisable(u32);
extern void glScissor(i32, i32, i32, i32);
extern void glGenTextures(i32, u32 *);
extern void glBindTexture(u32, u32);
extern void glTexParameteri(u32, u32, i32);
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

#define W 64
#define H 32

/* Stand-ins for libscreen, backed by these buffers. */
static unsigned char window_pixels[H][W * 4];
static unsigned char pixmap_pixels[2][2 * 4];
static unsigned char target_pixels[8][16 * 4];
static int window_object, pixmap_object, target_object;
static int window_buffer, pixmap_buffer, target_buffer, posted;
/* The window starts with GLES-only usage and no CPU mapping, like the HMI's. */
static int window_usage = 0x20, window_recreated;
static int target_usage = 0x20, target_recreated;

EXPORT int screen_get_window_property_iv(void *w, int name, int *value)
{
    if (w != &window_object) return -1;
    switch (name) {
    case 5: value[0] = W; value[1] = H; return 0;
    case 48: value[0] = window_usage; return 0;
    case 53: value[0] = 2; return 0;
    }
    return -1;
}
EXPORT int screen_set_window_property_iv(void *w, int name, const int *value)
{
    if (w != &window_object || name != 48) return -1;
    window_usage = value[0];
    return 0;
}
EXPORT int screen_destroy_window_buffers(void *w) { return w == &window_object ? 0 : -1; }
EXPORT int screen_create_window_buffers(void *w, int count)
{
    if (w != &window_object || count != 2) return -1;
    window_recreated = 1;
    return 0;
}
EXPORT int screen_get_window_property_pv(void *w, int name, void **value)
{
    if (w != &window_object || name != 37) return -1;
    value[0] = &window_buffer;
    return 0;
}
EXPORT int screen_get_pixmap_property_pv(void *p, int name, void **value)
{
    if (name != 37) return -1;
    if (p == &pixmap_object) value[0] = &pixmap_buffer;
    else if (p == &target_object) value[0] = &target_buffer;
    else return -1;
    return 0;
}
EXPORT int screen_get_pixmap_property_iv(void *p, int name, int *value)
{
    if (p != &target_object || name != 48) return -1;
    value[0] = target_usage;
    return 0;
}
EXPORT int screen_set_pixmap_property_iv(void *p, int name, const int *value)
{
    if (p != &target_object || name != 48) return -1;
    target_usage = value[0];
    return 0;
}
EXPORT int screen_destroy_pixmap_buffer(void *p) { return p == &target_object ? 0 : -1; }
EXPORT int screen_create_pixmap_buffer(void *p)
{
    if (p != &target_object) return -1;
    target_recreated = 1;
    return 0;
}
EXPORT int screen_get_buffer_property_iv(void *b, int name, int *value)
{
    int w = b == &window_buffer ? W : b == &pixmap_buffer ? 2 : b == &target_buffer ? 16 : 0;
    int h = b == &window_buffer ? H : b == &pixmap_buffer ? 2 : 8;
    if (!w) return -1;
    switch (name) {
    case 5: value[0] = w; value[1] = h; return 0;
    case 44: value[0] = w * 4; return 0;
    case 14: value[0] = 8; return 0;
    }
    return -1;
}
EXPORT int screen_get_buffer_property_pv(void *b, int name, void **value)
{
    if (name != 34) return -1;
    if (b == &window_buffer) value[0] = (window_usage & 6) == 6 && window_recreated ? window_pixels : 0;
    else if (b == &pixmap_buffer) value[0] = pixmap_pixels;
    else if (b == &target_buffer) value[0] = (target_usage & 6) == 6 && target_recreated ? target_pixels : 0;
    else return -1;
    return 0;
}
EXPORT int screen_post_window(void *w, void *b, int count, const int *dirty, int flags)
{
    (void)count; (void)dirty; (void)flags;
    if (w == &window_object && b == &window_buffer) posted++;
    return 0;
}

static int failures;
static void say(const char *s) { write(1, s, strlen(s)); }
static int close_to(const unsigned char *p, int b, int g, int r)
{
    return p[0] - b <= 2 && b - p[0] <= 2 && p[1] - g <= 2 && g - p[1] <= 2 &&
           p[2] - r <= 2 && r - p[2] <= 2 && p[3] == 255;
}
static void expect(const char *what, const unsigned char *p, int b, int g, int r)
{
    char line[128];
    if (close_to(p, b, g, r)) return;
    failures++;
    snprintf(line, sizeof(line), "screentest: %s is %d,%d,%d,%d, expected %d,%d,%d,255 (BGRA)\n",
             what, p[0], p[1], p[2], p[3], b, g, r);
    say(line);
}

static u32 shader(u32 type, const char *source)
{
    u32 s = glCreateShader(type);
    glShaderSource(s, 1, &source, 0);
    glCompileShader(s);
    return s;
}

void screentest_init(void)
{
    static const i32 config_attribs[] = { 0x3038 };
    static const i32 context_attribs[] = { 0x3098, 2, 0x3038 };
    static const float positions[] = { -1, -1, 3, -1, -1, 3 };
    static const char vertex_source[] =
        "attribute vec2 pos;\n"
        "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char fragment_source[] =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "uniform samplerExternalOES tex;\n"
        "void main() { gl_FragColor = texture2D(tex, vec2(0.5)); }\n";
    void *display, *config = 0, *surface, *context;
    i32 count = 0;
    u32 texture, program;

    say("screentest: start\n");
    display = eglGetDisplay(0);
    eglInitialize(display, 0, 0);
    eglChooseConfig(display, config_attribs, &config, 1, &count);
    surface = eglCreateWindowSurface(display, config, &window_object, 0);
    context = eglCreateContext(display, config, 0, context_attribs);
    eglMakeCurrent(display, surface, surface, context);
    if ((u32)surface <= 1) { say("screentest: no window surface\n"); _exit(1); }

    /* Window: bottom half (32, 64, 128), top half (192, 128, 64) as RGB. */
    glViewport(0, 0, W, H);
    glClearColor(32 / 255.0f, 64 / 255.0f, 128 / 255.0f, 1);
    glClear(0x4000);
    glEnable(0x0c11);
    glScissor(0, H / 2, W, H / 2);
    glClearColor(192 / 255.0f, 128 / 255.0f, 64 / 255.0f, 1);
    glClear(0x4000);
    glDisable(0x0c11);
    eglSwapBuffers(display, surface);
    expect("window row 0", window_pixels[0] + W * 2, 64, 128, 192);
    expect("window last row", window_pixels[H - 1] + W * 2, 128, 64, 32);
    if (posted != 1) { failures++; say("screentest: window not posted\n"); }
    if (!window_recreated) { failures++; say("screentest: window buffers not recreated for CPU access\n"); }
    if (!failures) say("screentest: window ok\n");

    /* Image: a 2x2 pixmap of RGB (32, 96, 160), stored as B, G, R, A. */
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) {
            unsigned char *p = pixmap_pixels[y] + x * 4;
            p[0] = 160; p[1] = 96; p[2] = 32; p[3] = 255;
        }
    void *(*create_image)(void *, void *, u32, void *, const i32 *) =
        (void *(*)(void *, void *, u32, void *, const i32 *))eglGetProcAddress("eglCreateImageKHR");
    void (*target_texture)(u32, void *) =
        (void (*)(u32, void *))eglGetProcAddress("glEGLImageTargetTexture2DOES");
    void *image = create_image ? create_image(display, 0, 0x30b0, &pixmap_object, 0) : 0;
    if (!image || !target_texture) { say("screentest: no EGLImage\n"); _exit(1); }
    glGenTextures(1, &texture);
    glBindTexture(0x8d65, texture);
    glTexParameteri(0x8d65, 0x2801, 0x2601);
    target_texture(0x8d65, image);
    program = glCreateProgram();
    glAttachShader(program, shader(0x8b31, vertex_source));
    glAttachShader(program, shader(0x8b30, fragment_source));
    glBindAttribLocation(program, 0, "pos");
    glLinkProgram(program);
    glUseProgram(program);
    glVertexAttribPointer(0, 2, 0x1406, 0, 0, positions);
    glEnableVertexAttribArray(0);
    glDrawArrays(0x0004, 0, 3);
    eglSwapBuffers(display, surface);
    int before = failures;
    expect("image draw", window_pixels[H / 2] + W * 2, 160, 96, 32);
    if (failures == before) say("screentest: image ok\n");

    /* Pixmap surface: clear to RGB (200, 100, 50), then glFinish. */
    void *target = eglCreatePixmapSurface(display, config, &target_object, 0);
    if ((u32)target <= 1) { say("screentest: no pixmap surface\n"); _exit(1); }
    eglMakeCurrent(display, target, target, context);
    glUseProgram(0);
    glViewport(0, 0, 16, 8);
    glClearColor(200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 1);
    glClear(0x4000);
    glFinish();
    before = failures;
    expect("pixmap surface", target_pixels[4] + 8 * 4, 50, 100, 200);
    if (!target_recreated) { failures++; say("screentest: pixmap buffer not recreated for CPU access\n"); }
    if (failures == before) say("screentest: pixmap ok\n");
    _exit(failures ? 1 : 0);
}
