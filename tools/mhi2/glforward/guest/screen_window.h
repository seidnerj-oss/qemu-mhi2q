/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Local experiment: QNX Screen windows and pixmaps for the Qualcomm (mhi2q)
 * shim, in place of the Tegra NvRm/CWM layer in native_window.h.
 *
 * Window surfaces: the host renders; eglSwapBuffers reads the frame back
 * into the window's current render buffer (CPU pointer) and posts it with
 * screen_post_window, so the firmware's Screen server composes it as usual.
 * Pixmap surfaces (eglCreatePixmapSurface, used by the display manager) get
 * the frame on glFinish and when another surface is made current.
 * EGLImages: clients (libipte, the display manager) pass a screen_pixmap_t
 * with target EGL_NATIVE_PIXMAP_KHR and bind the image to
 * GL_TEXTURE_EXTERNAL_OES; the pixmap buffer's CPU pixels are uploaded to
 * the bound host texture (the host treats external textures as 2D).
 *
 * Inside the Screen server, the GLES2 compositor (screen-gles2.so) passes
 * its own native pixmap object instead: tag "xip_" with a 0x38-byte header
 * whose word at 0x34 points to a buffer object holding a copy of the
 * buffer's win_image_t at 0x38 (width, height, format, stride at 0x30,
 * CPU pointer at 0x38). Those are read directly, without libscreen, in a
 * process that does not link libscreen; client pixmaps have the same tag.
 *
 * Property numbers are QNX 6.6 Screen's, checked against libdisplayinit and
 * libipte call sites. SCREEN_FORMAT_RGBA8888/RGBX8888 (8/9) store B, G, R, A
 * bytes. Screen rows run top-down, GL framebuffer rows bottom-up.
 */
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int snprintf(char *, unsigned long, const char *, ...);
extern int memcmp(const void *, const void *, unsigned long);
extern void *memcpy(void *, const void *, unsigned long);
extern void *memset(void *, int, unsigned long);
extern int *__get_errno_ptr(void);
void glTexImage2D(u32, i32, i32, i32, i32, i32, u32, u32, const void *);

#define SCREEN_PROPERTY_BUFFER_SIZE 5
#define SCREEN_PROPERTY_FORMAT 14
#define SCREEN_PROPERTY_POINTER 34
#define SCREEN_PROPERTY_RENDER_BUFFERS 37
#define SCREEN_PROPERTY_STRIDE 44
#define SCREEN_PROPERTY_USAGE 48
#define SCREEN_PROPERTY_RENDER_BUFFER_COUNT 53
/* Values from the usage-name table in the firmware's screen-debug.so. */
#define SCREEN_USAGE_READ 0x2
#define SCREEN_USAGE_WRITE 0x4
#define SCREEN_FORMAT_RGBA8888 8
#define SCREEN_FORMAT_RGBX8888 9
#define TEXTURE_EXTERNAL_OES 0x8d65u

/* Weak references bind to libscreen when the client already loaded it (or
 * to a test's stand-ins); otherwise the functions are looked up by name. */
#define SCREEN_FUNCTIONS(X) \
    X(int, screen_get_window_property_iv, (void *, int, int *)) \
    X(int, screen_get_window_property_pv, (void *, int, void **)) \
    X(int, screen_set_window_property_iv, (void *, int, const int *)) \
    X(int, screen_create_window_buffers, (void *, int)) \
    X(int, screen_destroy_window_buffers, (void *)) \
    X(int, screen_get_buffer_property_iv, (void *, int, int *)) \
    X(int, screen_get_buffer_property_pv, (void *, int, void **)) \
    X(int, screen_get_pixmap_property_pv, (void *, int, void **)) \
    X(int, screen_get_pixmap_property_iv, (void *, int, int *)) \
    X(int, screen_set_pixmap_property_iv, (void *, int, const int *)) \
    X(int, screen_destroy_pixmap_buffer, (void *)) \
    X(int, screen_create_pixmap_buffer, (void *)) \
    X(int, screen_post_window, (void *, void *, int, const int *, int))
#define DECLARE(ret, name, args) extern ret name args __attribute__((weak));
SCREEN_FUNCTIONS(DECLARE)
#undef DECLARE
static struct {
#define FIELD(ret, name, args) ret (*name) args;
    SCREEN_FUNCTIONS(FIELD)
#undef FIELD
} scr;
static int screen_init_once(void)
{
    void *lib = 0;
#define RESOLVE(ret, name, args) \
    scr.name = name; \
    if (!scr.name) { \
        if (!lib) lib = dlopen("libscreen.so.1", 2); \
        scr.name = lib ? dlsym(lib, #name) : 0; \
        if (!scr.name) return 0; \
    }
    SCREEN_FUNCTIONS(RESOLVE)
#undef RESOLVE
    return 1;
}
static volatile u32 screen_init_state;
static int screen_init(void)
{
    for (;;) {
        if (__atomic_load_n(&screen_init_state, __ATOMIC_ACQUIRE) == 2) return 1;
        if (__sync_bool_compare_and_swap(&screen_init_state, 0, 1)) break;
        usleep(1000);
    }
    int ok = screen_init_once();
    __atomic_store_n(&screen_init_state, ok ? 2 : 0, __ATOMIC_RELEASE);
    return ok;
}
/* With GLBRIDGE_TRACE set, or /dev/shmem/glbridge-trace present (for
 * processes whose launcher resets the environment, like the HMI), log
 * surface, readback and WFD calls with the process ID (first 600). */
extern int access(const char *, int);
static int trace_count = -1;
static void trace(const char *what, u32 a, u32 b, u32 c)
{
    char line[112];
    if (trace_count < 0) trace_count = getenv("GLBRIDGE_TRACE") || !access("/dev/shmem/glbridge-trace", 0) ? 0 : 600;
    if (trace_count >= 600) return;
    trace_count++;
    int n = snprintf(line, sizeof(line), "glbridge: [%d] %s %#x %#x %#x\n", getpid(), what, a, b, c);
    write(2, line, n);
}
static void screen_log(const char *what, void *object)
{
    char log[160];
    int n = snprintf(log, sizeof(log), "glbridge: screen %s %p\n", what, object);
    write(2, log, n);
}

/* Width, height, stride and pixels of a Screen buffer in a 32-bit format. */
static int screen_buffer_info(void *buffer, i32 size[2], i32 *stride, unsigned char **pixels)
{
    i32 format = 0;
    void *pointer = 0;
    if (scr.screen_get_buffer_property_iv(buffer, SCREEN_PROPERTY_BUFFER_SIZE, size) ||
        scr.screen_get_buffer_property_iv(buffer, SCREEN_PROPERTY_STRIDE, stride) ||
        scr.screen_get_buffer_property_iv(buffer, SCREEN_PROPERTY_FORMAT, &format) ||
        scr.screen_get_buffer_property_pv(buffer, SCREEN_PROPERTY_POINTER, &pointer))
        return 0;
    if (format != SCREEN_FORMAT_RGBA8888 && format != SCREEN_FORMAT_RGBX8888) {
        screen_log("buffer format unsupported, buffer", buffer);
        return 0;
    }
    if (!pointer || size[0] <= 0 || size[1] <= 0 || size[0] > 4096 || size[1] > 4096 ||
        *stride < size[0] * 4)
        return 0;
    *pixels = pointer;
    return 1;
}

/* Screen-internal pixmap objects (see the header comment). libscreen's own
 * client pixmaps carry the same tag, so the tag alone does not tell them
 * apart: only a process that does not link libscreen (the Screen server)
 * reads them directly. */
static int screen_internal_pixmap(void *pixmap)
{
    const u32 *object = pixmap;
    return !screen_get_pixmap_property_pv && object[0] == 0x5f706978 && object[1] == 0x38;
}
static int screen_pixmap_info(void *pixmap, i32 size[2], i32 *stride, unsigned char **pixels)
{
    if (screen_internal_pixmap(pixmap)) {
        const u32 *image = (const u32 *)(((unsigned char **)pixmap)[0x34 / 4] + 0x38);
        if (image[2] != SCREEN_FORMAT_RGBA8888 && image[2] != SCREEN_FORMAT_RGBX8888) return 0;
        size[0] = image[0]; size[1] = image[1]; *stride = image[12];
        *pixels = (unsigned char *)image[14];
        return *pixels && size[0] > 0 && size[1] > 0 && size[0] <= 4096 && size[1] <= 4096 &&
               *stride >= size[0] * 4;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        void *buffers[1] = {0}, *pointer = 0;
        i32 usage = 0;
        if (!screen_init()) return 0;
        if (scr.screen_get_pixmap_property_pv(pixmap, SCREEN_PROPERTY_RENDER_BUFFERS, buffers) || !buffers[0]) {
            /* A pixmap with no buffer yet: create one the CPU can map. */
            char log[160];
            i32 format = -1, wh[2] = {-1, -1}, n, error;
            scr.screen_get_pixmap_property_iv(pixmap, SCREEN_PROPERTY_USAGE, &usage);
            scr.screen_get_pixmap_property_iv(pixmap, SCREEN_PROPERTY_FORMAT, &format);
            scr.screen_get_pixmap_property_iv(pixmap, SCREEN_PROPERTY_BUFFER_SIZE, wh);
            usage |= SCREEN_USAGE_READ | SCREEN_USAGE_WRITE;
            error = attempt || scr.screen_set_pixmap_property_iv(pixmap, SCREEN_PROPERTY_USAGE, &usage) ||
                    scr.screen_create_pixmap_buffer(pixmap) ? *__get_errno_ptr() : 0;
            n = snprintf(log, sizeof(log), "glbridge: pixmap %p had no buffer (%dx%d format %d usage %#x): create %s %d\n",
                         pixmap, wh[0], wh[1], format, usage, error ? "failed" : "ok", error);
            write(2, log, n);
            if (error) return 0;
            continue;
        }
        if (screen_buffer_info(buffers[0], size, stride, pixels)) return 1;
        if (attempt) {
            /* Say which property made the buffer unusable. */
            char log[160];
            i32 format = -1, n;
            size[0] = size[1] = *stride = -1;
            scr.screen_get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_BUFFER_SIZE, size);
            scr.screen_get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_STRIDE, stride);
            scr.screen_get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_FORMAT, &format);
            scr.screen_get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, &pointer);
            scr.screen_get_pixmap_property_iv(pixmap, SCREEN_PROPERTY_USAGE, &usage);
            n = snprintf(log, sizeof(log), "glbridge: pixmap %p buffer %dx%d stride %d format %d pointer %p usage %#x\n",
                         pixmap, size[0], size[1], *stride, format, pointer, usage);
            write(2, log, n);
            return 0;
        }
        /* Like windows, the display manager's pixmaps may have no CPU
         * mapping: add READ|WRITE and recreate the pixmap's buffer once. */
        if ((!scr.screen_get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, &pointer) && pointer) ||
            scr.screen_get_pixmap_property_iv(pixmap, SCREEN_PROPERTY_USAGE, &usage))
            continue;  /* not a missing mapping: the next pass logs why */
        usage |= SCREEN_USAGE_READ | SCREEN_USAGE_WRITE;
        if (scr.screen_destroy_pixmap_buffer(pixmap) ||
            scr.screen_set_pixmap_property_iv(pixmap, SCREEN_PROPERTY_USAGE, &usage) ||
            scr.screen_create_pixmap_buffer(pixmap)) {
            screen_log("could not give CPU access to pixmap", pixmap);
            return 0;
        }
        screen_log("recreated buffer with CPU access for pixmap", pixmap);
    }
    return 0;
}

/* A window surface (posted on eglSwapBuffers) or a pixmap surface (filled
 * on glFinish, which is how the display manager renders its output). */
struct NativeWindow { void *window, *pixmap; i32 width, height; unsigned char *frame; };
static struct NativeWindow *current_surface;

static struct NativeWindow *screen_surface_new(void *window, void *pixmap, i32 width, i32 height)
{
    struct NativeWindow *s = malloc(sizeof(*s));
    if (!s) return 0;
    s->window = window; s->pixmap = pixmap; s->width = width; s->height = height;
    s->frame = malloc((unsigned long)width * height * 4);
    if (!s->frame) { free(s); return 0; }
    trace(window ? "window surface" : "pixmap surface", (u32)(window ? window : pixmap),
          width << 16 | height, (u32)s);
    return s;
}
/* The HMI (libdisplayinit) asks only for SCREEN_USAGE_OPENGL_ES2, so its
 * buffers need not have a CPU mapping. Without one the frame cannot be
 * written back: add READ|WRITE and recreate the window's buffers. */
static void screen_window_cpu_access(void *window)
{
    void *buffers[2] = {0, 0}, *pointer = 0;
    i32 usage = 0, count = 0;
    if (scr.screen_get_window_property_pv(window, SCREEN_PROPERTY_RENDER_BUFFERS, buffers) || !buffers[0] ||
        (!scr.screen_get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, &pointer) && pointer))
        return;
    if (scr.screen_get_window_property_iv(window, SCREEN_PROPERTY_USAGE, &usage) ||
        scr.screen_get_window_property_iv(window, SCREEN_PROPERTY_RENDER_BUFFER_COUNT, &count) || count <= 0)
        return;
    usage |= SCREEN_USAGE_READ | SCREEN_USAGE_WRITE;
    if (scr.screen_destroy_window_buffers(window) ||
        scr.screen_set_window_property_iv(window, SCREEN_PROPERTY_USAGE, &usage) ||
        scr.screen_create_window_buffers(window, count)) {
        screen_log("could not give CPU access to window", window);
        return;
    }
    screen_log("recreated buffers with CPU access for window", window);
}
static void *native_window_create(void *window)
{
    i32 size[2] = {0, 0};
    if (!window || !screen_init()) { screen_log("window without libscreen", window); return (void *)1; }
    if (scr.screen_get_window_property_iv(window, SCREEN_PROPERTY_BUFFER_SIZE, size) ||
        size[0] <= 0 || size[1] <= 0 || size[0] > 4096 || size[1] > 4096) {
        screen_log("window has no buffer size", window);
        return 0;
    }
    screen_window_cpu_access(window);
    return screen_surface_new(window, 0, size[0], size[1]);
}
static void *native_pixmap_surface_create(void *pixmap)
{
    i32 size[2], stride;
    unsigned char *pixels;
    if (!pixmap || !screen_pixmap_info(pixmap, size, &stride, &pixels)) {
        screen_log("pixmap has no usable buffer", pixmap);
        egl_error = 0x300a;
        return 0;
    }
    return screen_surface_new(0, pixmap, size[0], size[1]);
}
static void native_window_size(void *surface, i32 *width, i32 *height)
{
    if ((u32)surface <= 1) return;
    struct NativeWindow *s = surface;
    *width = s->width; *height = s->height;
}
/* Copy the host frame into a Screen buffer: rows flipped, B, G, R, A. */
static int screen_readback(struct NativeWindow *s, const i32 size[2], i32 stride, unsigned char *pixels)
{
    i32 w = size[0] < s->width ? size[0] : s->width, h = size[1] < s->height ? size[1] : s->height;
    i32 readback[6] = {0, 0, w, h, 0x1908, 0x1401};
    emit_iv(120, readback, 6);
    if (recv_all(s->frame, (unsigned long)w * h * 4)) return 0;
    /* The centre pixel as 0xAARRGGBB (the host frame is R, G, B, A). */
    const unsigned char *c = s->frame + ((unsigned long)(h / 2) * w + w / 2) * 4;
    trace("readback", (u32)s, w << 16 | h, (u32)c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2]);
    for (i32 y = 0; y < h; y++) {
        const unsigned char *src = s->frame + (unsigned long)(h - 1 - y) * w * 4;
        unsigned char *dst = pixels + (unsigned long)y * stride;
        for (i32 x = 0; x < w; x++, src += 4, dst += 4) {
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
        }
    }
    __sync_synchronize();
    return 1;
}
static void screen_fill_pixmap(struct NativeWindow *s)
{
    i32 size[2], stride;
    unsigned char *pixels;
    if (screen_pixmap_info(s->pixmap, size, &stride, &pixels))
        screen_readback(s, size, stride, pixels);
}
static void native_window_swap(void *surface)
{
    if ((u32)surface <= 1) return;
    struct NativeWindow *s = surface;
    if (s->pixmap) { screen_fill_pixmap(s); return; }
    void *buffers[2] = {0, 0};
    i32 size[2], stride;
    unsigned char *pixels;
    if (scr.screen_get_window_property_pv(s->window, SCREEN_PROPERTY_RENDER_BUFFERS, buffers) ||
        !buffers[0] || !screen_buffer_info(buffers[0], size, &stride, &pixels) ||
        !screen_readback(s, size, stride, pixels))
        return;
    /* The whole buffer is dirty: Screen composites only damaged regions and
     * takes no damage from a post without rectangles. */
    i32 dirty[4] = {0, 0, size[0], size[1]};
    trace("post", (u32)s->window, (u32)buffers[0], scr.screen_post_window(s->window, buffers[0], 1, dirty, 0));
}
/* A pixmap surface's contents are complete after glFinish and when the
 * client switches to another surface. */
static void native_finish(void)
{
    if (current_surface && current_surface->pixmap) screen_fill_pixmap(current_surface);
}
static void native_make_current(void *draw)
{
    struct NativeWindow *next = (u32)draw > 1 ? draw : 0;
    if (next != current_surface) trace("current", (u32)next, 0, 0);
    if (current_surface && current_surface != next) native_finish();
    current_surface = next;
}
static void native_window_destroy(void *surface)
{
    if ((u32)surface <= 1) return;
    struct NativeWindow *s = surface;
    if (current_surface == s) current_surface = 0;
    free(s->frame);
    free(s);
}

struct NativeImage { void *pixmap; unsigned char *cached; u32 cached_texture; };

void *eglCreateImageKHR(void *dpy, void *ctx, u32 target, void *buffer, const i32 *attrs)
{
    (void)dpy; (void)ctx; (void)attrs;
    if (target != 0x30b0 || !buffer || (!screen_internal_pixmap(buffer) && !screen_init())) {
        egl_error = 0x300c;
        return 0;
    }
    trace("egl image", (u32)buffer, screen_internal_pixmap(buffer), 0);
    struct NativeImage *image = malloc(sizeof(*image));
    if (!image) return 0;
    image->pixmap = buffer; image->cached = 0; image->cached_texture = 0;
    return image;
}
static struct { u32 texture; struct NativeImage *image; } image_bindings[256];
static u32 native_bound_texture;
static void native_upload_image(u32 target, struct NativeImage *image)
{
    i32 size[2], stride;
    unsigned char *pixels;
    if (!screen_pixmap_info(image->pixmap, size, &stride, &pixels)) return;
    unsigned long bytes = (unsigned long)size[0] * size[1] * 4;
    unsigned char *rgba = malloc(bytes);
    if (!rgba) return;
    __sync_synchronize();
    /* EGLImage texel rows follow buffer memory order, first row at t = 0. */
    for (i32 y = 0; y < size[1]; y++) {
        const unsigned char *src = pixels + (unsigned long)y * stride;
        unsigned char *dst = rgba + (unsigned long)y * size[0] * 4;
        for (i32 x = 0; x < size[0]; x++, src += 4, dst += 4) {
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
        }
    }
    const unsigned char *c = rgba + ((unsigned long)(size[1] / 2) * size[0] + size[0] / 2) * 4;
    int changed = !image->cached || image->cached_texture != native_bound_texture || memcmp(image->cached, rgba, bytes);
    trace(changed ? "upload" : "upload same", (u32)image, native_bound_texture,
          (u32)c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2]);
    if (changed) {
        glTexImage2D(target, 0, 0x1908, size[0], size[1], 0, 0x1908, 0x1401, rgba);
        free(image->cached); image->cached = rgba; image->cached_texture = native_bound_texture;
    } else {
        free(rgba);
    }
}
static void native_texture_bind(u32 target, u32 texture)
{
    if (target != 0xde1 && target != TEXTURE_EXTERNAL_OES) return;
    native_bound_texture = texture;
    if (!texture) return;
    for (unsigned i = 0; i < 256; i++)
        if (image_bindings[i].texture == texture && image_bindings[i].image) {
            native_upload_image(target, image_bindings[i].image);
            break;
        }
}
u32 eglDestroyImageKHR(void *dpy, void *p)
{
    (void)dpy;
    if (!p) return 0;
    struct NativeImage *image = p;
    for (unsigned i = 0; i < 256; i++)
        if (image_bindings[i].image == image) { image_bindings[i].texture = 0; image_bindings[i].image = 0; }
    free(image->cached); free(image);
    return 1;
}
void glEGLImageTargetTexture2DOES(u32 target, void *p)
{
    if (!p || (target != 0xde1 && target != TEXTURE_EXTERNAL_OES) || !native_bound_texture) return;
    unsigned slot = 256;
    for (unsigned i = 0; i < 256; i++) if (image_bindings[i].texture == native_bound_texture) { slot = i; break; }
    if (slot == 256) for (unsigned i = 0; i < 256; i++) if (!image_bindings[i].image) { slot = i; break; }
    if (slot == 256) return;
    trace("image texture", (u32)p, native_bound_texture, 0);
    image_bindings[slot].texture = native_bound_texture; image_bindings[slot].image = p;
    native_upload_image(target, p);
}
/* NVIDIA's client-API registration has no Qualcomm counterpart. */
static void native_register_api(u32 api) { (void)api; }
