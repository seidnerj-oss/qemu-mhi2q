#define _GNU_SOURCE
/*
 * glhost - Linux/macOS host renderer for the MIB2 GL-forward shim.
 *
 * Experimental QNX GLES/EGL forwarding over stdin/stdout, backed by a Mesa
 * surfaceless EGL pbuffer. Guest records use [u32 opcode][u32 length][payload].
 * Replies are written to stdout; diagnostics go to stderr. This is a local
 * bring-up prototype with incomplete APIs and context isolation.
 *
 * Payload layouts are paired with guest/gl_shim.c.
 *   1 eglInitialize{w,h} 2 glViewport 3 glClearColor 4 glClear 5 swap 6 glFinish
 *   7-14 shaders/programs  15-18 buffers  19-21 vertex attribs  22-30 uniforms
 *   31-32 draws  33-43 pipeline state  50-58 textures  100/101 sync getters
 */
#include <GLES2/gl2.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "known_shaders.h"
#include "external_texture.h"
#include "program_binary.h"
#include <dirent.h>

#define DEFAULT_PORT 5005
#define DEFAULT_W    800
#define DEFAULT_H    480
#define MAXOBJ       (1 << 20)

static int win;
static EGLDisplay display;
static EGLSurface surface;
static EGLConfig config;
static int win_w, win_h;
static uint32_t current_pid, current_ctx;
static uint32_t primary_display_pid;
static GLuint default_gmap[MAXOBJ];
static GLuint *gmap = default_gmap;        /* guest object id -> real GL object */

/* NVIDIA binaries bake the source-over operation into the fragment program.
 * GLES2 can express these three programs without framebuffer-fetch extensions:
 * emit premultiplied source, then blend ONE / ONE_MINUS_SRC_ALPHA. Road fill
 * keeps destination alpha. Scope the override to the draw, preserving guest
 * state and keeping shader/program metadata isolated between guest contexts. */
/* Shader and program metadata belongs to a process's shared object
 * namespace; the rest is per-context state (one BlendMetadata per guest
 * EGL context, pointing at its process's object metadata). */
struct ObjectMetadata {
    uint8_t shader[MAXOBJ], program[MAXOBJ];
    uint32_t fragment[MAXOBJ];
    uint8_t external_shader[1 << 16], external_program[1 << 16];
};
struct BlendMetadata {
    uint8_t *shader, *program, *external_shader, *external_program;
    uint32_t *fragment, active_program;
    void *client_arrays[16];
    unsigned client_array_bytes[16];
    struct MenuTexture *menu;
    /* GL_TEXTURE_EXTERNAL_OES is mapped to GL_TEXTURE_2D on the host, but
     * the two are separate bindings per unit in the client's GL. Each
     * unit's external and 2D textures are kept here and the right one is
     * bound for texture calls and draws (see select_texture_slot). */
    GLuint external_texture[8], texture_2d[8];
    unsigned active_unit;
};
static struct ObjectMetadata default_objects;
static struct BlendMetadata default_blend = {
    default_objects.shader, default_objects.program, default_objects.external_shader,
    default_objects.external_program, default_objects.fragment,
}, *blend = &default_blend;

struct BlendState {
    GLboolean enabled;
    GLint src_rgb, dst_rgb, src_alpha, dst_alpha, equation_rgb, equation_alpha;
};

static void begin_binary_blend(unsigned mode, struct BlendState *saved)
{
    if (!mode) return;
    saved->enabled = glIsEnabled(GL_BLEND);
    glGetIntegerv(GL_BLEND_SRC_RGB, &saved->src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &saved->dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &saved->src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &saved->dst_alpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &saved->equation_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &saved->equation_alpha);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(mode == 5 ? GL_ZERO : (mode == 3 ? GL_SRC_ALPHA : GL_ONE),
                        mode >= 4 ? GL_ZERO : GL_ONE_MINUS_SRC_ALPHA,
                        (mode == 2 || mode == 5) ? GL_ZERO : (mode == 3 ? GL_SRC_ALPHA : GL_ONE),
                        mode == 2 ? GL_ONE : (mode >= 4 ? GL_ZERO : GL_ONE_MINUS_SRC_ALPHA));
}

static void end_binary_blend(unsigned mode, const struct BlendState *saved)
{
    if (!mode) return;
    glBlendFuncSeparate(saved->src_rgb, saved->dst_rgb, saved->src_alpha, saved->dst_alpha);
    glBlendEquationSeparate(saved->equation_rgb, saved->equation_alpha);
    if (!saved->enabled) glDisable(GL_BLEND);
}

/* Local GLSL extracted from paired source/binary Kanzi firmware resources.
 * The .blend file holds the blend mode, then "decoded" when the GLSL is the
 * firmware program's own logic rather than a stand-in, which sets *decoded. */
static char *load_firmware_shader(uint64_t hash, uint32_t size, unsigned *mode, bool *decoded)
{
    const char *directory = getenv("MHI2_SHADER_CACHE");
    char path[4096], origin[16] = "";
    *decoded = false;
    if (!directory) return NULL;
    int n = snprintf(path, sizeof(path), "%s/%016llx-%u.blend",
                     directory, (unsigned long long)hash, size);
    if (n < 0 || n >= sizeof(path)) return NULL;
    FILE *file = fopen(path, "r");
    if (!file) return NULL;
    int valid = fscanf(file, "%u", mode) == 1 && *mode <= 5;
    if (valid && fscanf(file, "%15s", origin) == 1) *decoded = !strcmp(origin, "decoded");
    fclose(file);
    if (!valid) return NULL;
    snprintf(path, sizeof(path), "%s/%016llx-%u.glsl",
             directory, (unsigned long long)hash, size);
    file = fopen(path, "rb");
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END)) { fclose(file); return NULL; }
    long length = ftell(file);
    if (length <= 0 || length > 1024*1024) { fclose(file); return NULL; }
    rewind(file);
    char *source = malloc(length + 1);
    if (!source) { fclose(file); return NULL; }
    valid = fread(source, 1, length, file) == length;
    fclose(file);
    if (!valid) { free(source); return NULL; }
    source[length] = 0;
    return source;
}

/* Source and blend mode for a single-shader binary. A decoded cache entry
 * (the firmware's own program) wins over the built-in table, which wins over
 * a cache stand-in; with the table first, decoded programs for built-in
 * hashes would never be drawn. *owned is the malloc'd source to free. */
static const char *select_shader(uint64_t hash, uint32_t size, unsigned *mode, char **owned,
                                 const char **origin)
{
    bool decoded;
    *owned = load_firmware_shader(hash, size, mode, &decoded);
    const struct ShaderTranslation *translation = decoded ? NULL : find_shader(hash, size);
    if (translation) {
        free(*owned); *owned = NULL;
        *mode = translation->blend;
        *origin = "translated shader";
        return translation->source;
    }
    *origin = decoded ? "decoded firmware shader" : "firmware source shader";
    return *owned;
}

static GLuint M(uint32_t id) { return id < MAXOBJ ? gmap[id] : 0; }
/* GLES 2 lets glBind* create an object from any unused name, without a
 * glGen* call first (the display manager binds its layer textures that
 * way). Bind sites create the host object for a name seen first there. */
static void mark_external(uint8_t *set, GLuint name) { if (name < (1u << 16)) set[name] = 1; }
static bool is_external(const uint8_t *set, GLuint name) { return name < (1u << 16) && set[name]; }

/* Bind the active unit's texture for target (external or 2D) on the host,
 * before a call that operates on that target. */
static void select_texture_slot(GLenum target)
{
    unsigned u = blend->active_unit;
    if (u >= 8 || (target != TEXTURE_EXTERNAL_OES && target != GL_TEXTURE_2D)) return;
    glBindTexture(GL_TEXTURE_2D, target == TEXTURE_EXTERNAL_OES ? blend->external_texture[u]
                                                                 : blend->texture_2d[u]);
}

/* Before a draw: on each unit, the external texture if the current program
 * samples external images (and the unit has one), else the 2D texture. */
static void select_draw_textures(void)
{
    GLint program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    bool external = is_external(blend->external_program, (GLuint)program);
    for (unsigned u = 0; u < 8; u++) {
        GLuint want = external && blend->external_texture[u] ? blend->external_texture[u]
                                                             : blend->texture_2d[u];
        if (!want && !blend->external_texture[u]) continue;
        glActiveTexture(GL_TEXTURE0 + u);
        glBindTexture(GL_TEXTURE_2D, want);
    }
    glActiveTexture(GL_TEXTURE0 + blend->active_unit);
}

static GLuint bound_name(uint32_t id, void (*gen)(GLsizei, GLuint *))
{
    if (!id || id >= MAXOBJ) return 0;
    if (!gmap[id]) gen(1, &gmap[id]);
    return gmap[id];
}

/* read a little-endian i32/u32/f32 from a payload at byte offset */
static int32_t i32(const uint8_t *p, int off) { int32_t v; memcpy(&v, p + off, 4); return v; }
static uint32_t u32(const uint8_t *p, int off) { uint32_t v; memcpy(&v, p + off, 4); return v; }

#include "pixel_store.h"
#include "encoder.h"
#include "video_decoder.h"
#include "menu_texture.h"

static unsigned char *display_rgba;

static const char *frame_path(void)
{ const char *p=getenv("MHI2_GL_FRAME");return p&&*p?p:"/tmp/glhost_frame.ppm"; }

/* Tightly packed RGBA from the bound framebuffer, whatever pack state the
 * guest left. */
static void read_rgba(GLint x, GLint y, GLsizei w, GLsizei h, void *pixels)
{
    GLint store[PIXEL_STORE_PARAMS];
    pixel_store_tight(store);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    pixel_store_restore(store);
}

/* Read the window surface (framebuffer 0). A guest can end a frame with an
 * offscreen layer FBO still bound; the swap still presents the window, so
 * readbacks must not read whatever FBO happens to be bound. */
static void read_window(GLint x, GLint y, GLsizei w, GLsizei h, void *pixels)
{
    GLint fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    if (fbo) glBindFramebuffer(GL_FRAMEBUFFER, 0);
    read_rgba(x, y, w, h, pixels);
    if (fbo) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
}

static void dump_frame(const char *path)
{
    if (!win) return;
    size_t n = (size_t)win_w * win_h;
    unsigned char *rgba = malloc(n * 4);
    if (!rgba) return;
    read_window(0, 0, win_w, win_h, rgba);
    if (!strcmp(path,frame_path())) {
        display_rgba=realloc(display_rgba,n*4);
        if(display_rgba)memcpy(display_rgba,rgba,n*4);
        video_composite(rgba,win_w,win_h);
    }
    char temporary[4096];
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    FILE *f = fopen(temporary, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", win_w, win_h);
        for (int y = win_h - 1; y >= 0; y--) {       /* flip: GL origin bottom-left */
            const unsigned char *row = rgba + (size_t)y * win_w * 4;
            for (int x = 0; x < win_w; x++)
                fwrite(row + x * 4, 1, 3, f);          /* RGBA -> RGB */
        }
        if (fclose(f) == 0) rename(temporary, path);
    }
    free(rgba);
}

/* Op 140 (mhi2q WFD stand-in): a scanned-out Screen buffer {port, width,
 * height, SCREEN_FORMAT_*, rows top-down}. RGBA8888/RGBX8888 (8/9) rows are
 * B, G, R, A bytes. Written as <frame path without .ppm>-port<N>.ppm. */
static void wfd_frame(const uint8_t *p, uint32_t len)
{
    if (len < 16) return;
    uint32_t port, w, h, format;
    memcpy(&port, p, 4); memcpy(&w, p + 4, 4); memcpy(&h, p + 8, 4); memcpy(&format, p + 12, 4);
    if ((format != 8 && format != 9) || !w || !h || (uint64_t)w * h * 4 != len - 16) return;
    char path[4096], temporary[4100];
    const char *base = frame_path();
    size_t n = strlen(base);
    if (n > 4 && !strcmp(base + n - 4, ".ppm")) n -= 4;
    snprintf(path, sizeof(path), "%.*s-port%u.ppm", (int)n, base, port);
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    FILE *f = fopen(temporary, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    const uint8_t *px = p + 16;
    for (size_t i = 0; i < (size_t)w * h; i++, px += 4) {
        uint8_t rgb[3] = {px[2], px[1], px[0]};
        fwrite(rgb, 1, 3, f);
    }
    if (fclose(f) || rename(temporary, path)) return;
    static unsigned long count;
    if (count++ < 3 || count % 20 == 0) {
        fprintf(stderr, "glhost: wfd port %u frame %ux%u (%lu)\n", port, w, h, count);
        /* MHI2_WFD_KEEP: also keep every 20th frame as -port<N>-<count>.ppm. */
        if (getenv("MHI2_WFD_KEEP")) {
            snprintf(temporary, sizeof(temporary), "%.*s-port%u-%lu.ppm", (int)n, base, port, count);
            link(path, temporary);
        }
    }
}

/* Decoder callbacks only retain images. Publication occurs on the bridge thread. */
static void video_display_changed(void)
{
    const char *cluster_path=getenv("MHI2_CLUSTER_VIDEO_FRAME");
    if(cluster_path && *cluster_path){
        bool active=false;
        for(unsigned i=0;i<4;i++){
            struct VideoDecoder *v=&video_decoders[i];
            if(v->used&&v->target&&!v->hidden)active=true;
            if(!v->used||!v->target||v->hidden||!v->rgba||v->published_frames==v->frames)continue;
            char tmp[4096];snprintf(tmp,sizeof(tmp),"%s.tmp",cluster_path);
            FILE *f=fopen(tmp,"wb");
            /* source is validated by video_attributes, and defaults to the
             * whole frame. Publish the negotiated viewport at native size. */
            int *s=v->source;
            if(f){fprintf(f,"P6\n%d %d\n255\n",s[2],s[3]);
                for(int y=0;y<s[3];y++)for(int x=0;x<s[2];x++)
                    fwrite(v->rgba+((size_t)(y+s[1])*v->width+x+s[0])*4,1,3,f);
                if(!fclose(f)&&!rename(tmp,cluster_path))v->published_frames=v->frames;}
        }
        if(!active)unlink(cluster_path);
    }
    if(!display_rgba||!win_w||!win_h)return;
    size_t bytes=(size_t)win_w*win_h*4;
    uint8_t *rgba=malloc(bytes);if(!rgba)return;
    memcpy(rgba,display_rgba,bytes);video_composite(rgba,win_w,win_h);
    char tmp[4096];snprintf(tmp,sizeof(tmp),"%s.tmp",frame_path());
    FILE *f=fopen(tmp,"wb");
    if(f){fprintf(f,"P6\n%d %d\n255\n",win_w,win_h);
        for(int y=win_h-1;y>=0;y--)for(int x=0;x<win_w;x++)fwrite(rgba+((size_t)y*win_w+x)*4,1,3,f);
        if(!fclose(f))rename(tmp,frame_path());}
    free(rgba);
}

static int read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r == 0) return -1;
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

static void ensure_window(int w, int h)
{
    if (win) return;
    /* A client may issue GL before eglInitialize sends its size; then the
     * surface takes MHI2_GL_WINDOW ("WxH") or the default. */
    const char *size = getenv("MHI2_GL_WINDOW");
    int dw = DEFAULT_W, dh = DEFAULT_H;
    if (size && sscanf(size, "%dx%d", &dw, &dh) != 2) dw = DEFAULT_W, dh = DEFAULT_H;
    if (w <= 0 || w > 8192) w = dw;
    if (h <= 0 || h > 8192) h = dh;

    display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    EGLint major, minor, count;
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    const EGLint pb[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
    const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    if (!eglInitialize(display, &major, &minor) ||
        !eglChooseConfig(display, attrs, &config, 1, &count) || !count) {
        fprintf(stderr, "EGL initialization failed %x\n", eglGetError()); exit(1);
    }
    surface = eglCreatePbufferSurface(display, config, pb);
    EGLContext ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, ca);
    if (!eglMakeCurrent(display, surface, surface, ctx)) {
        fprintf(stderr, "EGL context failed %x\n", eglGetError()); exit(1);
    }
    win = 1;
    win_w = w; win_h = h;
    fprintf(stderr, "glhost: window %dx%d, GLES = %s | %s\n",
            w, h, glGetString(GL_VERSION), glGetString(GL_RENDERER));
    glViewport(0, 0, w, h);
    glClearColor(0.05f, 0.05f, 0.10f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    dump_frame(frame_path());
    eglSwapBuffers(display, surface);
}

/* Separate guest processes have separate object namespaces and GL state.
 * Within a process each guest EGL context (the second word of record 119)
 * has its own host context and state, sharing the process's objects: the
 * display manager's startup animation leaves GL_TEXTURE1 active in its own
 * context, which must not change the active unit of its layer context. */
static void select_client(uint32_t pid, uint32_t ctx)
{
    struct Client { uint32_t pid, ctx; EGLContext context; EGLSurface surface; GLuint *objects;
                    struct ObjectMetadata *metadata; struct BlendMetadata *blend; };
    static struct Client clients[64];
    static unsigned count;
    if (pid == current_pid && ctx == current_ctx) return;
    ensure_window(0,0);
    if (!count)
        clients[count++]=(struct Client){current_pid,current_ctx,eglGetCurrentContext(),surface,
                                         gmap,&default_objects,blend};
    unsigned i, group;
    for (i=0;i<count;i++) if (clients[i].pid==pid && clients[i].ctx==ctx) break;
    for (group=0;group<count;group++) if (clients[group].pid==pid) break;
    if (i==count) {
        if (count==64) { fprintf(stderr,"Too many graphics clients\n"); exit(1); }
        const EGLint ca[]={EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
        const EGLint pb[]={EGL_WIDTH,win_w,EGL_HEIGHT,win_h,EGL_NONE};
        struct Client *c=&clients[i];
        c->pid=pid; c->ctx=ctx;
        if (group<count) {
            c->context=eglCreateContext(display,config,clients[group].context,ca);
            c->surface=clients[group].surface;
            c->objects=clients[group].objects;
            c->metadata=clients[group].metadata;
        } else {
            c->context=eglCreateContext(display,config,EGL_NO_CONTEXT,ca);
            c->surface=eglCreatePbufferSurface(display,config,pb);
            c->objects=calloc(MAXOBJ,sizeof(GLuint));
            c->metadata=calloc(1,sizeof(struct ObjectMetadata));
        }
        c->blend=calloc(1,sizeof(struct BlendMetadata));
        if (!c->objects || !c->metadata || !c->blend || c->context==EGL_NO_CONTEXT || c->surface==EGL_NO_SURFACE) exit(1);
        *c->blend=(struct BlendMetadata){c->metadata->shader,c->metadata->program,
            c->metadata->external_shader,c->metadata->external_program,c->metadata->fragment};
        count++;
    }
    surface=clients[i].surface;
    if (!eglMakeCurrent(display,surface,surface,clients[i].context)) exit(1);
    gmap=clients[i].objects;
    blend=clients[i].blend;
    current_pid=pid;
    current_ctx=ctx;
}

#include "native_frames.h"

/* GLES 3.1 query; the host Mesa provides it, <GLES2/gl2.h> does not declare it. */
#ifndef GL_TEXTURE_WIDTH
#define GL_TEXTURE_WIDTH 0x1000
#define GL_TEXTURE_HEIGHT 0x1001
#endif
GL_APICALL void GL_APIENTRY glGetTexLevelParameteriv(GLenum, GLint, GLenum, GLint *);

#include "line_append.h"
#include "watch_budget.h"
#include "frame_summary.h"
#include "fbo_trace.h"
#include "guest_bounds.h"
#include <sys/time.h>

/* MHI2_GL_FRAME_SUMMARY=1 (see frame_summary.h); off by default. */
static struct frame_summary fsum;
static int fsum_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *s = getenv("MHI2_GL_FRAME_SUMMARY"); on = s && *s == '1'; }
    return on;
}

/* Color attachment 0 of the bound framebuffer: object name and size (0 and
 * 0x0 for the window or an attachment it cannot size). */
static void fbo_color_size(GLint *name, int *w, int *h)
{
    GLint type = 0;
    *name = 0; *w = *h = 0;
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, name);
    if (type == GL_TEXTURE && *name) {
        GLint saved = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved);
        glBindTexture(GL_TEXTURE_2D, *name);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, h);
        glBindTexture(GL_TEXTURE_2D, saved);
    } else if (type == GL_RENDERBUFFER && *name) {
        GLint saved = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &saved);
        glBindRenderbuffer(GL_RENDERBUFFER, *name);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, h);
        glBindRenderbuffer(GL_RENDERBUFFER, saved);
    }
}

/* MHI2_GL_TRACE_TEXDIR=<dir>: with MHI2_GL_TRACE_DRAWS, write each traced
 * sampler's texture (bound to the current framebuffer) once, as
 * <dir>/tex-<name>-<w>x<h>.pam (RGBA, rows bottom-up as GL reads them). */
static void dump_texture(GLint tex, GLint w, GLint h)
{
    static const char *dir; static int init; static unsigned char seen[4096];
    if (!init) { dir = getenv("MHI2_GL_TRACE_TEXDIR"); init = 1; }
    if (!dir || tex <= 0 || tex >= (GLint)sizeof(seen) || seen[tex] || w <= 0 || h <= 0 ||
        w > 4096 || h > 4096)
        return;
    seen[tex] = 1;
    unsigned char *px = malloc((size_t)w * h * 4);
    if (!px) return;
    read_rgba(0, 0, w, h, px);
    char path[512];
    snprintf(path, sizeof(path), "%s/tex-%d-%dx%d.pam", dir, tex, w, h);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
        fwrite(px, 4, (size_t)w * h, f);
        fclose(f);
    }
    free(px);
}

/* MHI2_GL_TRACE_FBO (see fbo_trace.h): off unless set. */
static struct fbo_trace ftrace;
static int ftrace_enabled(void)
{
    static int on = -1;
    if (on < 0) on = fbo_trace_parse(&ftrace, getenv("MHI2_GL_TRACE_FBO"));
    return on;
}

/* At the end of traced frame `swap`, write the color texture of every
 * framebuffer drawn in it as <MHI2_GL_TRACE_TEXDIR>/fbo-<fbo>-tex-<tex>-<w>x<h>-s<swap>.pam
 * and log the framebuffer -> texture mapping. */
static void ftrace_dump_frame(unsigned long swap)
{
    const char *dir = getenv("MHI2_GL_TRACE_TEXDIR");
    GLint saved = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &saved);
    for (unsigned i = 0; i < ftrace.n; i++) {
        unsigned fbo = ftrace.t[i].fbo, tex = ftrace.t[i].tex; int w = ftrace.t[i].w, h = ftrace.t[i].h;
        fprintf(stderr, "fbotex swap %lu fbo %u tex %u %dx%d\n", swap, fbo, tex, w, h);
        if (!dir || !tex || w <= 0 || h <= 0 || w > 4096 || h > 4096) continue;
        unsigned char *px = malloc((size_t)w * h * 4);
        if (!px) continue;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        read_rgba(0, 0, w, h, px);
        char path[512];
        snprintf(path, sizeof(path), "%s/fbo-%u-tex-%u-%dx%d-s%lu.pam", dir, fbo, tex, w, h, swap);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
            fwrite(px, 4, (size_t)w * h, f);
            fclose(f);
        }
        free(px);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, saved);
    ftrace.n = 0;
}

static unsigned long trace_swaps;     /* frames swapped so far */
static long trace_frame = -1;         /* frame to trace, -1: none */
static uint64_t shader_fw_hash[4096]; /* host shader -> guest binary hash */

/* MHI2_GL_TRACE_DRAWS=<uniform name>: for draws whose program has that
 * uniform ("*": every program), log the draw state, blending and the
 * program's float uniforms (the first 80 such draws and every 500th after).
 * MHI2_GL_TRACE_FRAME=<n>: instead, every such draw after the n-th swap and
 * before the next one (MHI2_GL_TRACE_TRIGGER=<file> picks the frame at run
 * time: the one after the file appears). */
/* MHI2_GL_TRACE_PROBE="x,y x,y ...": with MHI2_GL_TRACE_FRAME, read those
 * pixels (GL window coordinates of the bound framebuffer) before and after
 * each traced draw and log the ones the draw changed. */
static int probe_n = -1, probe_xy[32][2];

static void probe_init(void)
{
    if (probe_n >= 0) return;
    const char *s = getenv("MHI2_GL_TRACE_PROBE");
    probe_n = 0;
    while (s && probe_n < 32 && sscanf(s, "%d,%d", &probe_xy[probe_n][0], &probe_xy[probe_n][1]) == 2) {
        probe_n++;
        s = strchr(s, ' ');
        if (s) s++;
    }
}

/* Set probe pixel i to rgba (0..255) without disturbing scissor, mask or
 * clear color. */
static void probe_set(int i, const unsigned char *c)
{
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST), mask[4];
    GLint box[4]; GLfloat cc[4];
    glGetIntegerv(GL_SCISSOR_BOX, box); glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glEnable(GL_SCISSOR_TEST); glScissor(probe_xy[i][0], probe_xy[i][1], 1, 1);
    glColorMask(1, 1, 1, 1);
    glClearColor(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, c[3] / 255.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (!sc) glDisable(GL_SCISSOR_TEST);
}

/* Sentinel probe around one traced draw: stage 0 saves each probe pixel and
 * paints it magenta, stage 1 (after a first draw) records what the draw left
 * on magenta and restores the saved pixel, stage 2 (after the real draw)
 * logs every probe the draw touched as "x,y before>after over-magenta". */
static unsigned char probe_pre[32][4], probe_mag[32][4];
static void trace_probe(int stage, unsigned long count)
{
    static const unsigned char magenta[4] = {255, 0, 255, 255};
    probe_init();
    char line[1024]; int n = 0, hit = 0;
    n = append(line, sizeof(line), n, "probe %lu", count);
    for (int i = 0; i < probe_n && n < (int)sizeof(line) - 60; i++) {
        unsigned char px[4] = {0};
        read_rgba(probe_xy[i][0], probe_xy[i][1], 1, 1, px);
        if (stage == 0) { memcpy(probe_pre[i], px, 4); probe_set(i, magenta); continue; }
        if (stage == 1) { memcpy(probe_mag[i], px, 4); probe_set(i, probe_pre[i]); continue; }
        if (!memcmp(probe_mag[i], magenta, 4)) continue;
        hit++;
        n = append(line, sizeof(line), n, " %d,%d %02x%02x%02x%02x>%02x%02x%02x%02x m%02x%02x%02x%02x",
                   probe_xy[i][0], probe_xy[i][1], probe_pre[i][0], probe_pre[i][1], probe_pre[i][2],
                   probe_pre[i][3], px[0], px[1], px[2], px[3],
                   probe_mag[i][0], probe_mag[i][1], probe_mag[i][2], probe_mag[i][3]);
    }
    if (stage == 2 && hit) fprintf(stderr, "%s\n", line);
}

static unsigned long trace_count; /* number of the last traced draw */
static int trace_force;           /* log this draw whatever the filters */

static int trace_draw(unsigned op)
{
    static const char *want; static int init; static unsigned long count;
    if (!init) {
        const char *f = getenv("MHI2_GL_TRACE_FRAME");
        want = getenv("MHI2_GL_TRACE_DRAWS");
        if (f) trace_frame = atol(f);
        init = 1;
    }
    long frame = trace_frame;
    GLint program = 0, fbo = 0, view[4] = {0}, src = 0, dst = 0, uniforms = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    if (trace_force) { count++; goto log; }
    if (!want) return 0;
    if (!program || (strcmp(want, "*") && glGetUniformLocation(program, want) < 0)) return 0;
    if (frame >= 0) {
        if ((long)trace_swaps != frame) return 0;
        count++;
    } else if (count++ >= 80 && count % 500) return 0;
    trace_count = count;
log:
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, view);
    glGetIntegerv(GL_BLEND_SRC_RGB, &src); glGetIntegerv(GL_BLEND_DST_RGB, &dst);
    char line[1024];
    int n = append(line, sizeof(line), 0, "draw %u pid %u op %u prog %d fbo %d view %d,%d %dx%d blend %d %x/%x",
                     (unsigned)count, current_pid, op, program, fbo, view[0], view[1], view[2], view[3],
                     glIsEnabled(GL_BLEND), src, dst);
    {   /* which guest binaries the program came from */
        GLuint attached[2]; GLsizei shaders = 0;
        glGetAttachedShaders(program, 2, &shaders, attached);
        for (GLsizei i = 0; i < shaders; i++)
            if (attached[i] < 4096 && shader_fw_hash[attached[i]])
                n = append(line, sizeof(line), n, " fw %016llx",
                           (unsigned long long)shader_fw_hash[attached[i]]);
    }
    if (program) glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniforms);
    for (GLint i = 0; i < uniforms && n < (int)sizeof(line) - 80; i++) {
        char name[64]; GLint size; GLenum type; GLfloat v[4];
        glGetActiveUniform(program, i, sizeof(name), NULL, &size, &type, name);
        if (type != GL_FLOAT && type != GL_FLOAT_VEC2 && type != GL_FLOAT_VEC4) continue;
        glGetUniformfv(program, glGetUniformLocation(program, name), v);
        n = append(line, sizeof(line), n, " %s=%.3g", name, v[0]);
        if (type != GL_FLOAT) n = append(line, sizeof(line), n, ",%.3g", v[1]);
        if (type == GL_FLOAT_VEC4) n = append(line, sizeof(line), n, ",%.3g,%.3g", v[2], v[3]);
    }
    /* The texture each sampler uniform reads: unit, name, size, filter and
     * centre texel (read through a temporary framebuffer). */
    GLint active = 0, saved_fbo = fbo;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    for (GLint i = 0; i < uniforms && n < (int)sizeof(line) - 120; i++) {
        char name[64]; GLint size, unit = 0, tex = 0, w = 0, h = 0, minf = 0; GLenum type;
        glGetActiveUniform(program, i, sizeof(name), NULL, &size, &type, name);
        if (type != GL_SAMPLER_2D) continue;
        glGetUniformiv(program, glGetUniformLocation(program, name), &unit);
        glActiveTexture(GL_TEXTURE0 + unit);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        unsigned char texel[4] = {0};
        if (tex) {
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
            glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minf);
            GLuint tmp; glGenFramebuffers(1, &tmp); glBindFramebuffer(GL_FRAMEBUFFER, tmp);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                read_rgba(w / 2, h / 2, 1, 1, texel);
                dump_texture(tex, w, h);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, saved_fbo); glDeleteFramebuffers(1, &tmp);
        }
        n = append(line, sizeof(line), n, " %s@%d=unit%d tex %d %dx%d min %x texel %02x%02x%02x%02x",
                      name, glGetUniformLocation(program, name), unit, tex, w, h, minf,
                      texel[0], texel[1], texel[2], texel[3]);
    }
    /* Every unit with a 2D texture bound, in case the sampler's unit is not
     * where the client bound its texture. */
    for (GLint u = 0; u < 8 && n < (int)sizeof(line) - 40; u++) {
        GLint tex = 0;
        glActiveTexture(GL_TEXTURE0 + u);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        if (tex) n = append(line, sizeof(line), n, " unit%d=tex%d", u, tex);
    }
    n = append(line, sizeof(line), n, " active=%d", active - GL_TEXTURE0);
    glActiveTexture(active);
    for (GLuint a = 0; a < 2 && n < (int)sizeof(line) - 80; a++) {
        GLint on = 0, buffer = 0, size = 0, type = 0, stride = 0; void *pointer = NULL;
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &on);
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
        glGetVertexAttribPointerv(a, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
        n = append(line, sizeof(line), n, " attr%u %d buf %d %dx%x stride %d at %p",
                      a, on, buffer, size, type, stride, pointer);
    }
    fprintf(stderr, "%s\n", line);
    if (frame >= 0 && !trace_force) { trace_probe(0, count); return 1; }
    return 0;
}


static void pump_events(void) {}

static void check_shader(const char *what, GLuint obj, int is_prog)
{
    GLint ok = 1;
    if (is_prog) glGetProgramiv(obj, GL_LINK_STATUS, &ok);
    else         glGetShaderiv(obj, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]; GLsizei n = 0;
        if (is_prog) glGetProgramInfoLog(obj, sizeof(log), &n, log);
        else         glGetShaderInfoLog(obj, sizeof(log), &n, log);
        log[n < (GLsizei)sizeof(log) ? n : (GLsizei)sizeof(log) - 1] = 0;
        fprintf(stderr, "glhost: %s FAILED: %s\n", what, log);
    }
}

/* Reject a broken command boundary before it reaches Mesa or object tables. */
static int valid_record(uint32_t op,uint32_t len,const uint8_t *p)
{
    static const int sizes[120] = {
        [1]=9,
        [2]=17,
        [3]=17,
        [4]=5,
        [5]=1,
        [6]=1,
        [7]=9,
        [9]=5,
        [10]=5,
        [11]=9,
        [12]=5,
        [13]=5,
        [16]=9,
        [19]=25,
        [20]=5,
        [21]=5,
        [29]=9,
        [30]=9,
        [31]=13,
        [32]=17,
        [33]=5,
        [34]=5,
        [35]=9,
        [36]=5,
        [37]=5,
        [38]=5,
        [39]=5,
        [40]=5,
        [42]=5,
        [43]=9,
        [51]=9,
        [53]=13,
        [54]=5,
        [55]=9,
        [57]=5,
        [58]=13,
        [60]=9,
        [61]=9,
        [62]=21,
        [63]=17,
        [64]=17,
        [65]=17,
        [66]=17,
        [67]=5,
        [68]=5,
        [69]=13,
        [70]=13,
        [71]=17,
        [72]=5,
        [73]=9,
        [75]=9,
        [76]=17,
        [77]=17,
        [84]=21,
        [85]=9,
        [86]=17,
        [87]=9,
        [102]=9,
        [103]=9,
        [104]=5,
        [105]=1,
        [106]=5,
        [107]=5,
        [108]=9,
        [109]=5
    };
    if(op==134)return (len==12 || (len==16 && u32(p,12)<=1)) && u32(p,4)>0 && u32(p,4)<=2048 && u32(p,8)>0 && u32(p,8)<=2048;
    if(op==135)return len>8 && len<=VIDEO_MAX_PACKET+8 && u32(p,4)==len-8;
    if(op==136)return len==68;
    if(op==137)return len==4;
    if(op==140)return len>=16 && u32(p,4)>0 && u32(p,4)<=4096 && u32(p,8)>0 && u32(p,8)<=4096 &&
        (uint64_t)u32(p,4)*u32(p,8)*4==len-16;
    if(op==131)return len==28 && i32(p,8)>0 && i32(p,8)<=2048 &&
        i32(p,12)>0 && i32(p,12)<=2048 && u32(p,16)==GL_RGBA && u32(p,20)==GL_UNSIGNED_BYTE;
    if(op==132)return len==12 && u32(p,4)>0 && u32(p,4)<=2048 && u32(p,8)>0 && u32(p,8)<=2048;
    if(op==133)return len==4;
    if(op==128)return len>=24 && u32(p,0)<16 && u32(p,20)==len-24;
    if(op==130)return len>=8 && u32(p,0)<=3 && (uint64_t)u32(p,4)*4==len-8;
    if(op==129)return len>=16 && u32(p,12)==len-16 && (uint64_t)u32(p,4)*(u32(p,8)==GL_UNSIGNED_BYTE?1:u32(p,8)==GL_UNSIGNED_SHORT?2:4)==len-16;
    if(op==127)return len>=24 && u32(p,4)>0 && u32(p,4)<=2048 && u32(p,8)>0 && u32(p,8)<=2048 &&
        !(u32(p,4)&1) && !(u32(p,8)&1) && u32(p,12)>0 && u32(p,12)<=60 &&
        u32(p,16)>=64000 && u32(p,16)<=20000000 && u32(p,20)<=1 && (uint64_t)u32(p,4)*u32(p,8)*4==len-24;
    if(op==138)return len==12 && u32(p,0)<=16*1024*1024 &&
        (u32(p,4)==GL_UNSIGNED_BYTE || u32(p,4)==GL_UNSIGNED_SHORT || u32(p,4)==GL_UNSIGNED_INT);
    if(op==122 || op==126)return len==4;
    if(op==123 || op==124)return len==12 && u32(p,8)<=4096;
    if(op==125)return len==4 && u32(p,0)==1;
    if(op==120)return len==24 && i32(p,8)>0 && i32(p,8)<=2048 &&
        i32(p,12)>0 && i32(p,12)<=2048 && u32(p,16)==GL_RGBA && u32(p,20)==GL_UNSIGNED_BYTE;
    if(op==139)return len>=12 && u32(p,0)<MAXOBJ && u32(p,8)==len-12;
    if(op==119)return len==4 || len==8;
    if(op>=120)return 0;
    if(sizes[op] && len!=(unsigned)sizes[op]-1)return 0;
    if(op==7 || op==10 || op==12 || op==13)return u32(p,0)<MAXOBJ;
    if(op==11)return u32(p,0)<MAXOBJ && u32(p,4)<MAXOBJ;
    if(op==15 || op==50 || op==78 || op==79) {
        if(len<4 || (len-4)%4 || u32(p,0)!=(len-4)/4)return 0;
        for(unsigned i=4;i<len;i+=4)if(u32(p,i)>=MAXOBJ)return 0;
        return 1;
    }
    if(op==8 || op==100 || op==101)return len>=8 && u32(p,0)<MAXOBJ && u32(p,4)==len-8;
    if(op==14)return len>=12 && u32(p,8)==len-12;
    if(op==17)return len>=12 && (len==12 || u32(p,4)==len-12);
    if(op==18)return len>=12 && u32(p,8)==len-12;
    if(op>=22 && op<=25)return len>=8 && (uint64_t)u32(p,4)*(op-21)*4==len-8;
    if(op>=26 && op<=28)return len>=12 && (uint64_t)u32(p,4)*(op-24)*(op-24)*4==len-12;
    if(op>=80 && op<=83)return len>=8 && (uint64_t)u32(p,4)*(op-79)*4==len-8;
    if(op==52 || op==56)return len>=36 && u32(p,32)==len-36;
    if(op==110) {
        if(len<12 || (uint64_t)u32(p,0)*4+u32(p,8)!=len-12)return 0;
        for(unsigned i=0;i<u32(p,0);i++)if(u32(p,12+4*i)>=MAXOBJ)return 0;
        return 1;
    }
    return sizes[op]!=0;
}

static void serve(int cfd)
{
    uint8_t *p = NULL;
    size_t cap = 0;
    unsigned long frames = 0;
    uint32_t request_pid = 0, request_ctx = 0;
    const char *capture_path=getenv("MHI2_GL_CAPTURE");
    FILE *capture = capture_path && *capture_path ? fopen(capture_path, "wb") : NULL;
    bool trace = getenv("MHI2_GL_TRACE") != NULL;
    bool dump_clients = getenv("MHI2_GL_DUMP_CLIENTS") != NULL;

    for (;;) {
        uint32_t hdr[2];
        if (trace) fprintf(stderr, "glhost wait\n");
        if (read_full(cfd, hdr, 8) < 0) break;
        uint32_t op = hdr[0], len = hdr[1];
        if (len > 64 * 1024 * 1024) break;
        if (trace) fprintf(stderr, "glhost op=%u len=%u\n", op, len);
        if (len > cap) {
            cap = len + 4096;
            p = realloc(p, cap);
            if (!p) { fprintf(stderr, "glhost: OOM %u\n", len); break; }
        }
        if (len && read_full(cfd, p, len) < 0) break;
        if (trace) fprintf(stderr, "glhost payload op=%u\n", op);
        if(capture){fwrite(hdr,1,8,capture);fwrite(p,1,len,capture);fflush(capture);}
        /* Pre-merge Audi shims used 128 for a 12-byte query. Porsche 128
         * carries at least 24 bytes. Retain both wire formats without ambiguity. */
        if(op==128 && len==12)op=138;
        if(!valid_record(op,len,p)){
            fprintf(stderr,"Invalid graphics record: op=%u len=%u\n",op,len);
            break;
        }
        pump_events();
        /* Encoder traffic has no GL state. Polling must not flush another
         * client's renderer by repeatedly making the encoder owner's context
         * current. Owner selection takes effect lazily for graphics commands. */
        if(op!=119 && op!=122 && op!=126 && op!=127 && !(op>=134&&op<=137))select_client(request_pid,request_ctx);

        /* MHI2_GL_TRACE_CALLS=<uniform name>: log glUseProgram, glUniform1i(v),
         * glActiveTexture, glBindTexture and glTexImage2D while the current
         * program has that uniform (first 600), with the client pid. */
        { static const char *want; static int init; static unsigned count;
          if (!init) { want = getenv("MHI2_GL_TRACE_CALLS"); init = 1; }
          GLint prog = 0;
          if (want && count < 600 &&
              (op == 13 || op == 30 || op == 51 || op == 52 || op == 54 || op == 80) && len >= 4) {
              glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
              GLuint next = op == 13 ? M(u32(p,0)) : 0;
              if ((prog && glGetUniformLocation(prog, want) >= 0) ||
                  (next && glGetUniformLocation(next, want) >= 0))
                  fprintf(stderr, "call %u pid %u op %u %#x %#x %#x prog %d active %u\n", count++,
                          current_pid, op, u32(p,0), len >= 8 ? u32(p,4) : 0,
                          op == 52 && len >= 16 ? u32(p,12) << 16 | u32(p,16) : 0,
                          prog, blend->active_unit);
          } }
        switch (op) {
        case 134: case 135: case 136: case 137: {
            uint32_t status=0;
            if(op==134){status=video_open(request_pid,p);
                if(!status)video_find(request_pid,u32(p,0))->target=len==16?u32(p,12):0;}
            if(op==135)status=video_decode(request_pid,p);
            if(op==136)status=video_attributes(request_pid,p);
            if(op==137)video_close(request_pid,u32(p,0));
            if(write(STDOUT_FILENO,&status,4)!=4)return;
            break;
        }
        case 119: request_pid=u32(p,0); request_ctx=len>=8?u32(p,4):0; break;
        case 125: primary_display_pid=current_pid;break;
        case 122: encoder_close(request_pid,u32(p,0));break;
        case 123: case 124: {
            uint32_t count=u32(p,8),header[3]={0};
            char name[4096]={0};GLsizei length=0;GLint size=0;GLenum type=0;
            if(op==123)glGetActiveAttrib(M(u32(p,0)),u32(p,4),count,&length,&size,&type,name);
            else glGetActiveUniform(M(u32(p,0)),u32(p,4),count,&length,&size,&type,name);
            header[0]=length;header[1]=size;header[2]=type;
            if(write(STDOUT_FILENO,header,12)!=12)return;
            unsigned done=0;while(done<count){ssize_t n=write(STDOUT_FILENO,name+done,count-done);
                if(n<0&&errno==EINTR)continue;if(n<=0)return;done+=n;}
            break;
        }
        case 127: {
            uint32_t status=encoder_submit(request_pid,p);
            if(write(STDOUT_FILENO,&status,4)!=4)return;
            break;
        }
        case 126: {
            uint8_t *data;uint32_t count=encoder_poll(request_pid,u32(p,0),&data);
            if(write(STDOUT_FILENO,&count,4)!=4){free(data);return;}
            size_t off=0;while(data&&off<count){ssize_t n=write(STDOUT_FILENO,data+off,count-off);
                if(n<0&&errno==EINTR)continue;if(n<=0){free(data);return;}off+=n;}
            free(data);break;
        }
        case 132: {
            uint32_t hit=native_frame_upload(u32(p,0),u32(p,4),u32(p,8));
            if(write(STDOUT_FILENO,&hit,4)!=4)return;
            break;
        }
        case 133: native_frame_remove(u32(p,0));break;
        case 140: wfd_frame(p, len); break;
        case 120: case 131: {
            size_t size=(size_t)u32(p,8)*u32(p,12)*4;
            unsigned char *pixels=calloc(1,size);if(!pixels)return;
            read_window(i32(p,0),i32(p,4),i32(p,8),i32(p,12),pixels);
            size_t done=0;
            while(done<size){ssize_t n=write(STDOUT_FILENO,pixels+done,size-done);
                if(n<0&&errno==EINTR)continue;
                if(n<=0){free(pixels);return;}done+=n;}
            if(op==131)native_frame_store(u32(p,24),u32(p,8),u32(p,12),pixels);
            else free(pixels);
            break;
        }
        case 1:  ensure_window(len >= 8 ? i32(p, 0) : 0, len >= 8 ? i32(p, 4) : 0); break;
        case 2:  ensure_window(0, 0); glViewport(i32(p,0), i32(p,4), i32(p,8), i32(p,12)); break;
        case 3:  ensure_window(0, 0); { float c[4]; memcpy(c, p, 16);
                 glClearColor(c[0], c[1], c[2], c[3]); } break;
        case 4:  ensure_window(0, 0); menu_texture_reset_draw(); glClear(u32(p, 0)); break;
        case 5:  ensure_window(0, 0);
                 menu_texture_reset_draw();
                 if (ftrace_enabled() && fbo_trace_active(&ftrace, frames)) ftrace_dump_frame(frames);
                 if(!primary_display_pid || current_pid==primary_display_pid)
                     dump_frame(frame_path());
                 if(dump_clients){char path[128];snprintf(path,sizeof(path),"/tmp/mhi2-client-%u.ppm",current_pid);dump_frame(path);}
                 /* MHI2_GL_FRAME_SERIES=<dir>: keep the first 64 swapped frames. */
                 { const char *dir=getenv("MHI2_GL_FRAME_SERIES");
                   if(dir&&*dir&&frames<64){char path[4096];
                       snprintf(path,sizeof(path),"%s/frame-%03lu-%u.ppm",dir,frames,current_pid);dump_frame(path);} }
                 eglSwapBuffers(display, surface);
                 if (fsum_enabled()) { char fl[1024]; struct timeval tv; gettimeofday(&tv, NULL);
                     frame_summary_line(&fsum, fl, sizeof(fl), frames, current_pid,
                                        (unsigned long long)tv.tv_sec * 1000 + tv.tv_usec / 1000);
                     fprintf(stderr, "%s\n", fl); }
                 if (frames < 3 || (frames % 120) == 0)
                     fprintf(stderr, "glhost: %lu frames swapped\n", frames + 1);
                 frames++; trace_swaps = frames;
                 if (ftrace_enabled()) fbo_trace_swap(&ftrace);
                 if (ftrace_enabled() && fbo_trace_active(&ftrace, frames)) {
                     trace_frame = (long)frames;
                     fprintf(stderr, "glhost: tracing frame %lu (fbo span)\n", frames);
                 }
                 {   /* MHI2_GL_TRACE_TRIGGER=<file>: when it appears, trace the next frame */
                     const char *t = getenv("MHI2_GL_TRACE_TRIGGER");
                     if (t && !access(t, F_OK) && !unlink(t)) {
                         trace_frame = (long)frames;
                         fprintf(stderr, "glhost: tracing frame %lu\n", frames);
                     }
                 }
                 break;
        case 6:  ensure_window(0, 0); glFinish(); break;

        case 7: { /* glCreateShader {id, type} */
            uint32_t id = u32(p,0), type = u32(p,4);
            blend->shader[id]=0;
            gmap[id] = glCreateShader(type); } break;
        case 8: { /* glShaderSource {id, len, src} */
            uint32_t id = u32(p,0); GLint sl = (GLint)u32(p,4);
            const GLchar *src = (const GLchar *)(p + 8);
            char path[128];snprintf(path,sizeof(path),"/tmp/mhi2-source-%u.glsl",id);
            FILE *f=fopen(path,"wb");if(f){fwrite(src,1,sl,f);fclose(f);}
            blend->shader[id]=0;
            char *plain = external_to_2d(src, sl);
            if (plain) { const GLchar *text = plain; glShaderSource(M(id), 1, &text, NULL); free(plain);
                         mark_external(blend->external_shader, M(id)); }
            else glShaderSource(M(id), 1, &src, &sl); } break;
        case 9:  glCompileShader(M(u32(p,0))); check_shader("compile", M(u32(p,0)), 0); break;
        case 10:
            blend->program[u32(p,0)]=0;blend->fragment[u32(p,0)]=0;
            gmap[u32(p,0)] = glCreateProgram(); break;
        case 11: {
            GLint type=0;glGetShaderiv(M(u32(p,4)),GL_SHADER_TYPE,&type);
            if(type==GL_FRAGMENT_SHADER)blend->fragment[u32(p,0)]=u32(p,4);
            glAttachShader(M(u32(p,0)), M(u32(p,4))); break;
        }
        case 12:
            glLinkProgram(M(u32(p,0))); check_shader("link", M(u32(p,0)), 1);
            { GLuint shaders[8]; GLsizei n = 0;
              glGetAttachedShaders(M(u32(p,0)), 8, &n, shaders);
              for (GLsizei i = 0; i < n; i++)
                  if (is_external(blend->external_shader, shaders[i])) mark_external(blend->external_program, M(u32(p,0))); }
            blend->program[u32(p,0)]=blend->shader[blend->fragment[u32(p,0)]];break;
        case 13: {
            uint32_t id=u32(p,0);GLint active=0;
            glUseProgram(M(id));glGetIntegerv(GL_CURRENT_PROGRAM,&active);
            if((GLuint)active==M(id))blend->active_program=id;break;
        }
        case 14: { /* glBindAttribLocation {pid, index, namelen, name} */
            uint32_t pid = u32(p,0), idx = u32(p,4), nl = u32(p,8);
            char nm[256]; uint32_t k = nl < 255 ? nl : 255; memcpy(nm, p+12, k); nm[k]=0;
            glBindAttribLocation(M(pid), idx, nm); } break;

        case 15: { /* glGenBuffers {n, ids[n]} */
            uint32_t n = u32(p,0);
            for (uint32_t i = 0; i < n; i++) { GLuint b; glGenBuffers(1, &b); gmap[u32(p,4+i*4)] = b; }
            } break;
        case 16: glBindBuffer(u32(p,0), bound_name(u32(p,4), glGenBuffers)); break;
        case 17: { /* glBufferData {target, size, usage, data} */
            uint32_t tgt = u32(p,0), sz = u32(p,4), usage = u32(p,8);
            /* The guest's GLsizeiptr is 32-bit signed. In 32 bits, 12 + sz
             * wrapped for sz near 4 GiB and passed a data-less record as one
             * carrying sz bytes. */
            if (sz > INT32_MAX) { GUEST_DROP("glBufferData of %u bytes\n", sz); break; }
            const void *data = (sz && payload_holds(len, 12, sz)) ? (p + 12) : NULL;
            glBufferData(tgt, sz, data, usage); } break;
        case 18: { /* glBufferSubData {target, offset, size, data} */
            uint32_t tgt = u32(p,0), off = u32(p,4), sz = u32(p,8);
            glBufferSubData(tgt, off, sz, (sz && payload_holds(len, 12, sz)) ? (p + 12) : NULL); } break;

        case 19: { /* Guest pointers are offsets into a bound VBO only. */
            GLint binding = 0;
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &binding);
            if (!binding) {
                fprintf(stderr, "glhost: vertex array lacks transferred buffer\n");
                return;
            }
            glVertexAttribPointer(u32(p,0), i32(p,4), u32(p,8), u32(p,12) ? GL_TRUE : GL_FALSE,
                                  i32(p,16), (const void *)(uintptr_t)u32(p,20)); break;
        }
        case 138: { /* Maximum EBO index for copying guest client attributes. */
            uint32_t maximum = buffered_max_index(u32(p,0), u32(p,4), u32(p,8));
            fwrite(&maximum, 4, 1, stdout); fflush(stdout);
            break;
        }
        case 20: glEnableVertexAttribArray(u32(p,0)); break;
        case 21: glDisableVertexAttribArray(u32(p,0)); break;

        case 22: glUniform1fv(i32(p,0), i32(p,4), (const GLfloat *)(p+8)); break;
        case 23: glUniform2fv(i32(p,0), i32(p,4), (const GLfloat *)(p+8)); break;
        case 24: glUniform3fv(i32(p,0), i32(p,4), (const GLfloat *)(p+8)); break;
        case 25: glUniform4fv(i32(p,0), i32(p,4), (const GLfloat *)(p+8)); break;
        case 26: glUniformMatrix2fv(i32(p,0), i32(p,4), u32(p,8)?GL_TRUE:GL_FALSE, (const GLfloat *)(p+12)); break;
        case 27: glUniformMatrix3fv(i32(p,0), i32(p,4), u32(p,8)?GL_TRUE:GL_FALSE, (const GLfloat *)(p+12)); break;
        case 28: glUniformMatrix4fv(i32(p,0), i32(p,4), u32(p,8)?GL_TRUE:GL_FALSE, (const GLfloat *)(p+12)); break;
        case 29: { float v; memcpy(&v, p+4, 4); glUniform1f(i32(p,0), v); } break;
        case 30: glUniform1i(i32(p,0), i32(p,4)); break;

        case 128: {
            unsigned index=u32(p,0),bytes=u32(p,20);GLint binding;
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&binding);
            void *data=realloc(blend->client_arrays[index],bytes);
            if(!data && bytes)exit(1);blend->client_arrays[index]=data;
            blend->client_array_bytes[index]=bytes;
            memcpy(data,p+24,bytes);glBindBuffer(GL_ARRAY_BUFFER,0);
            glVertexAttribPointer(index,i32(p,4),u32(p,8),u32(p,12),i32(p,16),data);
            glBindBuffer(GL_ARRAY_BUFFER,binding);break;
        }
        case 31: case 32: case 129: {
            if(!draw_in_bounds(op,p))break;
            GLuint menu_binding=menu_texture_begin_draw(op,p,len);
            unsigned mode=blend->program[blend->active_program];
            struct BlendState saved;
            begin_binary_blend(mode,&saved);
            select_draw_textures();
            if(fsum_enabled()){GLint ff=0,ft=0;int fw=0,fh=0;glGetIntegerv(GL_FRAMEBUFFER_BINDING,&ff);
                if(ff)fbo_color_size(&ft,&fw,&fh);frame_summary_add(&fsum,(unsigned)ff,fw,fh);}
            if(ftrace_enabled()){GLint ff=0,ft=0;int fw=0,fh=0;glGetIntegerv(GL_FRAMEBUFFER_BINDING,&ff);
                if(ff)fbo_color_size(&ft,&fw,&fh);
                if(fbo_trace_draw(&ftrace,trace_swaps,(unsigned)ff,(unsigned)ft,fw,fh)&&trace_frame!=(long)trace_swaps){
                    trace_frame=(long)trace_swaps;
                    fprintf(stderr,"glhost: tracing frame %lu (fbo %d %dx%d)\n",trace_swaps,ff,fw,fh);}}
            int traced=trace_draw(op);
            /* MHI2_GL_TRACE_WATCH=1 with MHI2_GL_TRACE_PROBE: around every
             * draw to a watched target, log the draws that change a probe
             * pixel. Targets: the window, plus the framebuffers that
             * MHI2_GL_TRACE_WATCH_FBO picks ("*" or "WxH" of the color
             * attachment), where dirty-region compositors draw static
             * widgets once. MHI2_GL_TRACE_WATCH_FROM=<swap> skips the boot
             * frames, which would otherwise use up the budget of 40 lines
             * per probe per target (framebuffer id and attachment size). */
            static int watch=-1; static unsigned long watch_from; static const char *watch_fbo;
            static struct watch_budget wb={.limit=40};
            unsigned char wpre[32][4]; GLint wfbo=0,wtex=0; int ww=0,wh=0,won=0;
            if(watch<0){const char *w=getenv("MHI2_GL_TRACE_WATCH");watch=w&&*w=='1';probe_init();
                const char *f=getenv("MHI2_GL_TRACE_WATCH_FROM");watch_from=f?strtoul(f,NULL,10):0;
                watch_fbo=getenv("MHI2_GL_TRACE_WATCH_FBO");}
            if(watch&&!traced&&trace_swaps>=watch_from){glGetIntegerv(GL_FRAMEBUFFER_BINDING,&wfbo);
                if(wfbo)fbo_color_size(&wtex,&ww,&wh);
                won=watch_wants(watch_fbo,(unsigned)wfbo,ww,wh);
                if(won)for(int i=0;i<probe_n;i++)read_rgba(probe_xy[i][0],probe_xy[i][1],1,1,wpre[i]);}
            for(int pass=traced?0:1;pass<2;pass++){   /* traced: a sentinel pass first */
            if(op==31)glDrawArrays(u32(p,0),i32(p,4),i32(p,8));
            else if(op==129){GLint binding;glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING,&binding);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,0);glDrawElements(u32(p,0),i32(p,4),u32(p,8),p+16);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,binding);
            }else glDrawElements(u32(p,0),i32(p,4),u32(p,8),(const void *)(uintptr_t)u32(p,12));
            if(traced&&pass==0)trace_probe(1,trace_count);
            }
            if(won){char wl[512];int wn=0,ch=0;
                wn=append(wl,sizeof(wl),wn,"watch swap %lu fbo %d tex %d %dx%d",trace_swaps,wfbo,wtex,ww,wh);
                for(int i=0;i<probe_n;i++){unsigned char px[4];
                    if(wfbo&&(probe_xy[i][0]>=ww||probe_xy[i][1]>=wh))continue;
                    read_rgba(probe_xy[i][0],probe_xy[i][1],1,1,px);
                    if(memcmp(px,wpre[i],4)&&watch_take(&wb,(unsigned)wfbo,ww,wh,i)){ch++;
                        wn=append(wl,sizeof(wl),wn," %d,%d %02x%02x%02x%02x>%02x%02x%02x%02x",probe_xy[i][0],probe_xy[i][1],
                                  wpre[i][0],wpre[i][1],wpre[i][2],wpre[i][3],px[0],px[1],px[2],px[3]);}}
                if(ch){fprintf(stderr,"%s\n",wl);trace_force=1;trace_draw(op);trace_force=0;}}
            end_binary_blend(mode,&saved);
            if(traced)trace_probe(2,trace_count);
            if(menu_binding)glBindTexture(GL_TEXTURE_2D,menu_binding);
            break;
        }

        case 33: glEnable(u32(p,0)); break;
        case 34: glDisable(u32(p,0)); break;
        case 35: glBlendFunc(u32(p,0), u32(p,4)); break;
        case 36: glDepthFunc(u32(p,0)); break;
        case 37: glCullFace(u32(p,0)); break;
        case 38: glFrontFace(u32(p,0)); break;
        case 39: glDepthMask(u32(p,0) ? GL_TRUE : GL_FALSE); break;
        case 40: { float d; memcpy(&d, p, 4); glClearDepthf(d); } break;
        case 42: { float w; memcpy(&w, p, 4); glLineWidth(w); } break;
        case 43: { float f[2]; memcpy(f, p, 8); glPolygonOffset(f[0], f[1]); } break;

        case 130: { /* Delete texture/buffer/framebuffer/renderbuffer names. */
            if (len < 8 || u32(p,4) > (len - 8) / 4) break;
            unsigned kind = u32(p,0), count = u32(p,4);
            if (kind > 3) break;
            for (unsigned i = 0; i < count; i++) {
                unsigned id = u32(p,8+4*i);
                if (!id || id >= MAXOBJ || !gmap[id]) continue;
                GLuint object = gmap[id];
                switch (kind) {
                case 0: menu_texture_deleted(object); glDeleteTextures(1, &object); break;
                case 1: glDeleteBuffers(1, &object); break;
                case 2: glDeleteFramebuffers(1, &object); break;
                case 3: glDeleteRenderbuffers(1, &object); break;
                }
                gmap[id] = 0;
            }
            break;
        }

        case 50: { uint32_t n = u32(p,0);
            for (uint32_t i = 0; i < n; i++) { GLuint t; glGenTextures(1, &t); gmap[u32(p,4+i*4)] = t; }
            } break;
        case 51: { GLuint name = bound_name(u32(p,4), glGenTextures);
                 unsigned u = blend->active_unit;
                 if (u < 8 && u32(p,0) == TEXTURE_EXTERNAL_OES) blend->external_texture[u] = name;
                 else if (u < 8 && u32(p,0) == GL_TEXTURE_2D) blend->texture_2d[u] = name;
                 glBindTexture(tex_target(u32(p,0)), name);
                 if (u32(p,0) == TEXTURE_EXTERNAL_OES && name) external_texture_defaults();
                 break; }
        case 52: { /* glTexImage2D {target,level,ifmt,w,h,border,fmt,type,size,data} */
            uint32_t sz = u32(p,32);
            if (sz && texture_upload_bytes(i32(p,12), i32(p,16), u32(p,24), u32(p,28)) > sz) {
                GUEST_DROP("glTexImage2D %dx%d %#x/%#x with only %u bytes\n",
                           i32(p,12), i32(p,16), u32(p,24), u32(p,28), sz);
                break;
            }
            if (menu_texture_upload(52,p,len)) break;
            select_texture_slot(u32(p,0));
            glTexImage2D(tex_target(u32(p,0)), i32(p,4), i32(p,8), i32(p,12), i32(p,16), i32(p,20),
                         u32(p,24), u32(p,28), (sz && payload_holds(len, 36, sz)) ? (p + 36) : NULL); } break;
        case 53: select_texture_slot(u32(p,0)); glTexParameteri(tex_target(u32(p,0)), u32(p,4), i32(p,8)); break;
        case 54: glActiveTexture(u32(p,0)); blend->active_unit = u32(p,0) - GL_TEXTURE0; break;
        case 55:
            if (!pixel_store_known(u32(p,0))) { GUEST_DROP("glPixelStorei %#x\n", u32(p,0)); break; }
            glPixelStorei(u32(p,0), i32(p,4)); break;
        case 56: { /* glTexSubImage2D {target,level,x,y,w,h,fmt,type,size,data} */
            uint32_t sz = u32(p,32);
            /* Unlike glTexImage2D, no data (sz 0) is no allocation-only form. */
            if (texture_upload_bytes(i32(p,16), i32(p,20), u32(p,24), u32(p,28)) > sz) {
                GUEST_DROP("glTexSubImage2D %dx%d %#x/%#x with only %u bytes\n",
                           i32(p,16), i32(p,20), u32(p,24), u32(p,28), sz);
                break;
            }
            if (menu_texture_upload(56,p,len)) break;
            select_texture_slot(u32(p,0));
            glTexSubImage2D(tex_target(u32(p,0)), i32(p,4), i32(p,8), i32(p,12), i32(p,16), i32(p,20),
                            u32(p,24), u32(p,28), (sz && payload_holds(len, 36, sz)) ? (p + 36) : NULL); } break;
        case 57: select_texture_slot(u32(p,0)); glGenerateMipmap(tex_target(u32(p,0))); break;
        case 58: { float v; memcpy(&v, p+8, 4); select_texture_slot(u32(p,0)); glTexParameterf(tex_target(u32(p,0)), u32(p,4), v); } break;

        case 110: {
            static unsigned binary_id;
            char path[128];
            uint32_t count=u32(p,0), format=u32(p,4), size=u32(p,8);
            snprintf(path,sizeof(path),"/tmp/mhi2-shader-%u-%x.bin",binary_id++,format);
            FILE *f=fopen(path,"wb");
            if(f){fwrite(p+12+count*4,1,size,f);fclose(f);}
            fprintf(stderr,"shader binary %s count=%u size=%u\n",path,count,size);
            const uint8_t *binary = p+12+count*4;
            uint64_t hash = UINT64_C(14695981039346656037);
            for (unsigned i=0;i<size;i++) hash=(hash^binary[i])*UINT64_C(1099511628211);
            bool matched=false;
            if (count == 1 && M(u32(p,12)) < 4096) shader_fw_hash[M(u32(p,12))] = hash;
            if (count == 1) {
                unsigned mode;
                char *owned;
                const char *origin;
                const char *text = select_shader(hash, size, &mode, &owned, &origin);
                if (text) {
                    GLuint shader = M(u32(p,12));
                    blend->shader[u32(p,12)] = mode;
                    glShaderSource(shader, 1, &text, NULL);
                    glCompileShader(shader);
                    check_shader(origin, shader, 0);
                    matched = true;
                }
                free(owned);
            }
            /* Qualcomm (Kanzi and EAL): one Z400 blob for a vertex and a
             * fragment shader, which carries both sources like a
             * glProgramBinaryOES blob. Handles come in either order. */
            char *vs, *fs;
            if (!matched && count == 2 && format == PROGRAM_BINARY_Z400 &&
                program_binary_sources(binary, size, &vs, &fs)) {
                for (unsigned i = 0; i < 2; i++) {
                    uint32_t id = u32(p, 12 + i*4);
                    GLint type = 0;
                    glGetShaderiv(M(id), GL_SHADER_TYPE, &type);
                    char *text = type == GL_VERTEX_SHADER ? vs : fs;
                    char *plain = external_to_2d(text, -1);
                    if (plain) mark_external(blend->external_shader, M(id));
                    const char *source = plain ? plain : text;
                    glShaderSource(M(id), 1, &source, NULL);
                    glCompileShader(M(id));
                    check_shader("shader binary source", M(id), 0);
                    free(plain);
                }
                free(vs); free(fs);
                matched = true;
            }
            if (!matched) fprintf(stderr,"UNSUPPORTED shader binary format=%x count=%u hash=%016llx\n",
                                  format,count,(unsigned long long)hash);

            break;
        }
        case 139: {
            /* glProgramBinaryOES: program, format, length, blob */
            uint32_t format=u32(p,4), size=u32(p,8);
            if (format != PROGRAM_BINARY_Z400 || !program_binary_link(M(u32(p,0)), p+12, size))
                fprintf(stderr,"UNSUPPORTED program binary format=%x size=%u\n",format,size);
            else if (program_binary_external) mark_external(blend->external_program, M(u32(p,0)));
            break;
        }
        case 104: {
            GLint out[16]={0};
            GLenum pname = u32(p,0);
            if (pname != GL_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_SHADER_BINARY_FORMATS &&
                pname != GL_NUM_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_NUM_SHADER_BINARY_FORMATS) {
                glGetIntegerv(pname,out);
            }
            if(write(STDOUT_FILENO,out,sizeof(out)) != sizeof(out))return;
            break;
        }
        case 106: {
            GLboolean out[16]={0};
            GLenum pname = u32(p,0);
            if (pname != GL_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_SHADER_BINARY_FORMATS &&
                pname != GL_NUM_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_NUM_SHADER_BINARY_FORMATS) {
                glGetBooleanv(pname,out);
            }
            if(write(STDOUT_FILENO,out,sizeof(out))!=sizeof(out))return;
            break;
        }
        case 107: {
            GLfloat out[16]={0};
            GLenum pname = u32(p,0);
            if (pname != GL_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_SHADER_BINARY_FORMATS &&
                pname != GL_NUM_COMPRESSED_TEXTURE_FORMATS &&
                pname != GL_NUM_SHADER_BINARY_FORMATS) {
                glGetFloatv(pname,out);
            }
            if(write(STDOUT_FILENO,out,sizeof(out))!=sizeof(out))return;
            break;
        }
        case 108: {
            GLint out[3]={0};glGetShaderPrecisionFormat(u32(p,0),u32(p,4),out,out+2);
            if(write(STDOUT_FILENO,out,sizeof(out))!=sizeof(out))return;
            break;
        }
        case 105: {
            int32_t out=glGetError();
            if(write(STDOUT_FILENO,&out,4)!=4)return;
            break;
        }
        case 102: case 103: {
            GLint out = 0;
            if (op == 102) glGetShaderiv(M(u32(p,0)),u32(p,4),&out);
            else glGetProgramiv(M(u32(p,0)),u32(p,4),&out);
            if (write(STDOUT_FILENO,&out,4) != 4) return;
            break;
        }
        case 60: glBindFramebuffer(u32(p,0),bound_name(u32(p,4), glGenFramebuffers)); break;
        case 61: glBindRenderbuffer(u32(p,0),bound_name(u32(p,4), glGenRenderbuffers)); break;
        case 62: glFramebufferTexture2D(u32(p,0),u32(p,4),tex_target(u32(p,8)),M(u32(p,12)),i32(p,16)); break;
        case 63: glRenderbufferStorage(u32(p,0),u32(p,4),i32(p,8),i32(p,12)); break;
        case 64: glFramebufferRenderbuffer(u32(p,0),u32(p,4),u32(p,8),M(u32(p,12))); break;
        case 65: glScissor(i32(p,0),i32(p,4),i32(p,8),i32(p,12)); break;
        case 66: glColorMask(u32(p,0),u32(p,4),u32(p,8),u32(p,12)); break;
        case 67: glClearStencil(i32(p,0)); break;
        case 68: glStencilMask(u32(p,0)); break;
        case 69: glStencilFunc(u32(p,0),i32(p,4),u32(p,8)); break;
        case 70: glStencilOp(u32(p,0),u32(p,4),u32(p,8)); break;
        case 71: glBlendFuncSeparate(u32(p,0),u32(p,4),u32(p,8),u32(p,12)); break;
        case 72: glBlendEquation(u32(p,0)); break;
        case 73: glBlendEquationSeparate(u32(p,0),u32(p,4)); break;
        case 75: glStencilMaskSeparate(u32(p,0),u32(p,4)); break;
        case 76: glStencilFuncSeparate(u32(p,0),u32(p,4),i32(p,8),u32(p,12)); break;
        case 77: glStencilOpSeparate(u32(p,0),u32(p,4),u32(p,8),u32(p,12)); break;
        case 78: {unsigned count=u32(p,0);for(unsigned i=0;i<count;i++){GLuint o;glGenFramebuffers(1,&o);gmap[u32(p,4+4*i)]=o;}break;}
        case 79: {unsigned count=u32(p,0);for(unsigned i=0;i<count;i++){GLuint o;glGenRenderbuffers(1,&o);gmap[u32(p,4+4*i)]=o;}break;}
        case 109: {uint32_t out=glCheckFramebufferStatus(u32(p,0));if(write(STDOUT_FILENO,&out,4)!=4)return;break;}
        case 80: glUniform1iv(i32(p,0),i32(p,4),(const GLint *)(p+8));break;
        case 81: glUniform2iv(i32(p,0),i32(p,4),(const GLint *)(p+8));break;
        case 82: glUniform3iv(i32(p,0),i32(p,4),(const GLint *)(p+8));break;
        case 83: glUniform4iv(i32(p,0),i32(p,4),(const GLint *)(p+8));break;
        case 84: {float v[4];memcpy(v,p+4,16);glVertexAttrib4fv(u32(p,0),v);break;}
        case 85: {float v[2];memcpy(v,p,8);glDepthRangef(v[0],v[1]);break;}
        case 86: {float v[4];memcpy(v,p,16);glBlendColor(v[0],v[1],v[2],v[3]);break;}
        case 87: glHint(u32(p,0),u32(p,4));break;
        case 100: case 101: { /* sync getters {pid, namelen, name} -> i32 */
            uint32_t pid = u32(p,0), nl = u32(p,4);
            char nm[256]; uint32_t k = nl < 255 ? nl : 255; memcpy(nm, p+8, k); nm[k]=0;
            GLint loc = (op == 100) ? glGetAttribLocation(M(pid), nm)
                                    : glGetUniformLocation(M(pid), nm);
            int32_t out = loc;
            if (write(STDOUT_FILENO, &out, 4) != 4) { fprintf(stderr, "glhost: getter reply failed\n"); }
            } break;

        default: /* unknown: drained, stay in sync */ break;
        }
    }
    for(unsigned i=0;i<4;i++)encoder_stop(&encoders[i]);
    if(capture)fclose(capture);
    free(p);
    fprintf(stderr, "glhost: client disconnected after %lu frames\n", frames);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE,SIG_IGN);
    menu_texture_init();
    if (argc == 2 && strcmp(argv[1], "--check-shaders") == 0) {
        ensure_window(DEFAULT_W, DEFAULT_H);
        int failed = 0;
        for (size_t i = 0; i < sizeof(shaders) / sizeof(shaders[0]); i++) {
            GLuint shader = glCreateShader(strstr(shaders[i].source, "gl_Position") ?
                                           GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
            glShaderSource(shader, 1, &shaders[i].source, NULL);
            glCompileShader(shader);
            GLint compiled = 0;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
            check_shader("self-check", shader, 0);
            failed += !compiled;
            glDeleteShader(shader);
        }
        fprintf(stderr, "glhost: %zu translated shaders checked, %d failed\n",
                sizeof(shaders) / sizeof(shaders[0]), failed);
        return failed != 0;
    }
    if (argc == 3 && strcmp(argv[1], "--check-program-binaries") == 0) {
        /* Compile and link every Z400 blob (*.bin) in a directory. */
        ensure_window(DEFAULT_W, DEFAULT_H);
        DIR *dir = opendir(argv[2]);
        if (!dir) { perror(argv[2]); return 2; }
        int checked = 0, failed = 0;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            size_t n = strlen(entry->d_name);
            if (n < 5 || strcmp(entry->d_name + n - 4, ".bin")) continue;
            char path[4096];
            snprintf(path, sizeof(path), "%s/%s", argv[2], entry->d_name);
            FILE *f = fopen(path, "rb");
            if (!f) { perror(path); failed++; continue; }
            static uint8_t blob[1 << 20];
            size_t size = fread(blob, 1, sizeof(blob), f);
            fclose(f);
            GLuint program = glCreateProgram();
            bool ok = program_binary_link(program, blob, size);
            glDeleteProgram(program);
            checked++;
            if (!ok) { failed++; fprintf(stderr, "FAILED %s\n", entry->d_name); }
        }
        closedir(dir);
        fprintf(stderr, "glhost: %d program binaries checked, %d failed\n", checked, failed);
        return failed != 0;
    }
    serve(STDIN_FILENO);
    return 0;
}
