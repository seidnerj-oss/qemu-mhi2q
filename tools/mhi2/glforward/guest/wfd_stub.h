/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 seidnerj
 */
/* Local experiment: an OpenWF Display stand-in for the mhi2q Screen server,
 * in place of libWFD.so.1 and the Adreno/MDP driver behind it.
 *
 * One device (ID 1) with the two ports graphics.conf names: port 1
 * (1440x542, pipeline 1) and port 4 (1024x480, pipeline 2), one 60 Hz mode
 * each. WFD_QNX_egl_images and WFD_QNX_vsync are supported, so Screen
 * allocates every buffer here (physically contiguous memory it hands to
 * gmem_fdopen) and needs no alloc module. On a commit, the image bound to
 * each committed pipeline is sent to the host as op 140 {port, width,
 * height, format, rows top-down in the buffer's byte order}. Every commit is sent: Screen
 * commits only when content changes, so a dropped commit is a lost frame.
 *
 * Call contract (argument order, enum values, startup order) is from the
 * firmware's screen call sites; see docs/mhi2q/GRAPHICS.md.
 */
extern void *mmap(void *, unsigned long, int, int, int, long);
extern int mem_offset64(const void *, int, unsigned, long long *, unsigned *);
extern unsigned sleep(unsigned);
extern int strcmp(const char *, const char *);
extern void *calloc(unsigned long, unsigned long);
extern int ClockTime(int, const unsigned long long *, unsigned long long *);

#define WFD_DEVICE 0x10
#define WFD_PORT(i) (0x100 + (i))
#define WFD_MODE(i) (0x180 + (i))
#define WFD_PIPELINE(i) (0x200 + (i))
#define WFD_EVENT 0x300

static const struct { i32 id, width, height, pipeline; } wfd_ports[2] = {
    {1, 1440, 542, 1}, {4, 1024, 480, 2},
};
/* Screen's win_image_t (0x58 bytes), as words. */
enum { IMG_W, IMG_H, IMG_FORMAT, IMG_USAGE, IMG_FLAGS, IMG_FD, IMG_OFFSET, IMG_SIZE = 8,
       IMG_STRIDE = 12, IMG_VADDR = 14, IMG_WORDS = 22 };
struct WfdSource { u32 *image; };
static struct WfdSource *wfd_bound[3];

#define wfd_log trace
static int wfd_port_index(u32 port)
{
    for (int i = 0; i < 2; i++) if (port == WFD_PORT(wfd_ports[i].id)) return i;
    return -1;
}
static int wfd_pipeline_port(u32 pipeline)
{
    for (int i = 0; i < 2; i++) if (pipeline == WFD_PIPELINE(wfd_ports[i].pipeline)) return i;
    return -1;
}
static i32 wfd_fill(i32 *ids, i32 count, i32 a, i32 b)
{
    if (ids && count > 0) ids[0] = a;
    if (ids && count > 1) ids[1] = b;
    return 2;
}

i32 wfdEnumerateDevices(i32 *ids, i32 count, const i32 *filter)
{ (void)filter; if (ids && count > 0) ids[0] = 1; return 1; }
u32 wfdCreateDevice(i32 id, const i32 *attribs) { (void)attribs; return id == 1 ? WFD_DEVICE : 0; }
i32 wfdDestroyDevice(u32 dev) { (void)dev; return 0; }
i32 wfdIsExtensionSupported(u32 dev, const char *name)
{ (void)dev; return !strcmp(name, "WFD_QNX_egl_images") || !strcmp(name, "WFD_QNX_vsync"); }
i32 wfdGetStrings(u32 dev, i32 name, const char **strings, i32 count)
{ (void)dev; (void)name; if (strings && count > 0) strings[0] = "glbridge"; return 1; }

u32 wfdCreateEvent(u32 dev, const i32 *attribs) { (void)dev; (void)attribs; return WFD_EVENT; }
void wfdDestroyEvent(u32 dev, u32 event) { (void)dev; (void)event; }
/* No hot-plug: the event thread waits forever, as with a fixed panel. */
i32 wfdDeviceEventWait(u32 dev, u32 event, unsigned long long timeout)
{ (void)dev; (void)event; (void)timeout; for (;;) sleep(3600); }
i32 wfdGetEventAttribi(u32 dev, u32 event, i32 attrib) { (void)dev; (void)event; (void)attrib; return 0; }

i32 wfdEnumeratePorts(u32 dev, i32 *ids, i32 count, const i32 *filter)
{ (void)dev; (void)filter; return wfd_fill(ids, count, 1, 4); }
u32 wfdCreatePort(u32 dev, i32 id, const i32 *attribs)
{ (void)dev; (void)attribs; return id == 1 || id == 4 ? WFD_PORT(id) : 0; }
void wfdDestroyPort(u32 dev, u32 port) { (void)dev; (void)port; }
i32 wfdGetPortModes(u32 dev, u32 port, u32 *modes, i32 count)
{
    (void)dev;
    if (wfd_port_index(port) < 0) return 0;
    if (modes && count > 0) modes[0] = WFD_MODE(port & 0xff);
    return 1;
}
i32 wfdGetPortModeAttribi(u32 dev, u32 port, u32 mode, i32 attrib)
{
    (void)dev; (void)mode;
    int i = wfd_port_index(port);
    if (i < 0) return 0;
    if (attrib == 0x7600) return wfd_ports[i].width;
    if (attrib == 0x7601) return wfd_ports[i].height;
    if (attrib == 0x7602) return 60;
    return 0;
}
float wfdGetPortModeAttribf(u32 dev, u32 port, u32 mode, i32 attrib)
{ (void)dev; (void)port; (void)mode; return attrib == 0x7602 ? 60.0f : 0.0f; }
void wfdSetPortMode(u32 dev, u32 port, u32 mode) { (void)dev; wfd_log("wfd port mode", port, mode, 0); }
i32 wfdGetPortAttribi(u32 dev, u32 port, i32 attrib)
{
    (void)dev;
    int i = wfd_port_index(port);
    if (i < 0) return 0;
    switch (attrib) {
    case 0x7620: return wfd_ports[i].id;      /* PORT_ID */
    case 0x7621: return 0x7660;               /* PORT_TYPE */
    case 0x7623: case 0x7626: return 1;       /* ATTACHED, FILL_PORT_AREA */
    case 0x762b: return 0x7683;               /* POWER_MODE ON */
    case 0x7632: return 1;                    /* PIPELINE_ID_COUNT */
    }
    return 0;
}
void wfdGetPortAttribiv(u32 dev, u32 port, i32 attrib, i32 count, i32 *value)
{
    (void)dev;
    int i = wfd_port_index(port);
    for (i32 n = 0; n < count; n++) value[n] = 0;
    if (i < 0) return;
    if (attrib == 0x7624) wfd_fill(value, count, wfd_ports[i].width, wfd_ports[i].height);
    if (attrib == 0x7633 && count > 0) value[0] = wfd_ports[i].pipeline;
}
void wfdGetPortAttribfv(u32 dev, u32 port, i32 attrib, i32 count, float *value)
{
    (void)dev; (void)port;
    for (i32 n = 0; n < count; n++) value[n] = 0;
    if (count < 2) return;
    if (attrib == 0x7625) { value[0] = 200; value[1] = 75; }      /* PHYSICAL_SIZE, mm */
    if (attrib == 0x762c) { value[0] = 0.1f; value[1] = 10.0f; }  /* GAMMA_RANGE */
}
void wfdSetPortAttribi(u32 dev, u32 port, i32 attrib, i32 value) { (void)dev; wfd_log("wfd set port", port, attrib, value); }
void wfdSetPortAttribf(u32 dev, u32 port, i32 attrib, float value) { (void)dev; (void)port; (void)attrib; (void)value; }
void wfdSetPortAttribiv(u32 dev, u32 port, i32 attrib, i32 count, const i32 *value)
{ (void)dev; (void)port; (void)attrib; (void)count; (void)value; }
/* Port 4 is the main panel. Screen names a display after the product
 * identification block of its DisplayID data ("%s-%d-%s-%d-%d": vendor,
 * product, serial, year, week), and the display manager looks the panel up
 * by that name ("PLN-8721-283-2009-34", /etc/eso/production/
 * displaymanager.json terminal LVDS1). Without it the display manager has
 * no main display and hides the startup animation. */
#define WFD_DISPLAYID 0x76a3
/* Screen stops reading blocks only once it has seen both a product
 * identification block and a display device data block. */
static const unsigned char wfd_panel_displayid[] = {
    0x12, 31, 0, 0,                         /* DisplayID 1.2, 31 bytes, no extensions */
    0x00, 0, 12,                            /* product identification block */
    'P', 'L', 'N', 0x11, 0x22,              /* vendor, product 8721 */
    0x1b, 0x01, 0, 0,                       /* serial 283 */
    34, 9, 0,                               /* week 34, 2009, no product string */
    0x0c, 0, 13,                            /* display device data block */
    0x30, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* technology: none Screen names */
    0                                       /* checksum, not checked */
};
i32 wfdGetDisplayDataFormats(u32 dev, u32 port, i32 *formats, i32 count)
{
    (void)dev;
    if (wfd_port_index(port) < 0 || wfd_ports[wfd_port_index(port)].id != 4) return 0;
    if (formats && count > 0) formats[0] = WFD_DISPLAYID;
    return 1;
}
i32 wfdGetDisplayData(u32 dev, u32 port, i32 format, unsigned char *data, i32 count)
{
    if (format != WFD_DISPLAYID || !wfdGetDisplayDataFormats(dev, port, 0, 0)) return 0;
    i32 n = sizeof(wfd_panel_displayid);
    if (!data) return n;
    if (count < n) n = count;
    memcpy(data, wfd_panel_displayid, n);
    return n;
}

i32 wfdEnumeratePipelines(u32 dev, i32 *ids, i32 count, const i32 *filter)
{ (void)dev; (void)filter; return wfd_fill(ids, count, 1, 2); }
u32 wfdCreatePipeline(u32 dev, i32 id, const i32 *attribs)
{ (void)dev; (void)attribs; wfd_log("wfd create pipeline", id, 0, 0); return id == 1 || id == 2 ? WFD_PIPELINE(id) : 0; }
void wfdDestroyPipeline(u32 dev, u32 pipeline) { (void)dev; (void)pipeline; }
void wfdBindPipelineToPort(u32 dev, u32 port, u32 pipeline) { (void)dev; (void)port; (void)pipeline; }
i32 wfdGetPipelineAttribi(u32 dev, u32 pipeline, i32 attrib)
{
    (void)dev;
    int i = wfd_pipeline_port(pipeline);
    if (i < 0) return 0;
    switch (attrib) {
    case 0x7720: case 0x7722: return wfd_ports[i].pipeline;  /* ID, LAYER */
    case 0x7721: return wfd_ports[i].id;                     /* PORTID */
    case 0x7729: return 0x76d0;                              /* ROTATION_SUPPORT NONE */
    }
    return 0;
}
void wfdGetPipelineAttribfv(u32 dev, u32 pipeline, i32 attrib, i32 count, float *value)
{
    (void)dev; (void)pipeline; (void)attrib;
    for (i32 n = 0; n < count; n++) value[n] = 1.0f;  /* SCALE_RANGE: no scaling */
}
void wfdSetPipelineAttribi(u32 dev, u32 pipeline, i32 attrib, i32 value)
{ (void)dev; (void)pipeline; (void)attrib; (void)value; }
void wfdSetPipelineAttribiv(u32 dev, u32 pipeline, i32 attrib, i32 count, const i32 *value)
{
    (void)dev;
    if (count == 4) wfd_log(attrib == 0x7726 ? "src rect" : attrib == 0x772d ? "dst rect" : "rect",
                            pipeline, value[0] << 16 | value[1], value[2] << 16 | value[3]);
}
i32 wfdGetPipelineTransparency(u32 dev, u32 pipeline, u32 *trans, i32 count)
{ (void)dev; (void)pipeline; if (trans && count > 0) trans[0] = 0; if (trans && count > 1) trans[1] = 4; return 2; }
void wfdSetPipelineTSColor(u32 dev, u32 pipeline, i32 format, i32 count, const void *color)
{ (void)dev; (void)pipeline; (void)format; (void)count; (void)color; }
i32 wfdGetPipelineLayerOrder(u32 dev, u32 port, u32 pipeline)
{ (void)dev; (void)port; int i = wfd_pipeline_port(pipeline); return i < 0 ? 0 : wfd_ports[i].pipeline; }

/* Buffers: shared memory Screen passes to gmem_fdopen and its clients map. */
static unsigned wfd_bytes_per_pixel(i32 format)
{
    static const unsigned char bpp[10] = {0, 1, 2, 2, 2, 2, 2, 3, 4, 4};
    return format > 0 && format < 10 ? bpp[format] : 0;
}
i32 wfdDestroyWFDEGLImagesQNX(u32 dev, i32 count, u32 **images);
i32 wfdCreateWFDEGLImagesQNX(u32 dev, i32 width, i32 height, i32 format, i32 usage, i32 count, u32 **images)
{
    (void)dev;
    unsigned bpp = wfd_bytes_per_pixel(format);
    if (width <= 0 || height <= 0 || count <= 0 || !images || !bpp || width > 4096 || height > 4096) {
        char log[128];
        int n = snprintf(log, sizeof(log), "glbridge: wfd images %dx%d format %d usage %#x count %d refused\n",
                         width, height, format, usage, count);
        write(2, log, n);
        return width <= 0 || height <= 0 || count <= 0 || !images ? 0x7511 : 0x7512;
    }
    wfd_log("wfd images", width << 16 | height, format << 16 | usage, count);
    for (i32 n = 0; n < count; n++) {
        u32 stride = (width * bpp + 63) & ~63u, size = stride * height;
        u32 *image = calloc(1, IMG_WORDS * 4);
        /* Physically contiguous, like the pmem buffers the real driver
         * hands out: MAP_PHYS|MAP_ANON (0x10000|0x80000), MAP_SHARED. */
        void *pixels = image ? mmap(0, size, 0x300 /* PROT_READ|PROT_WRITE */,
                                    0x90001, -1 /* NOFD */, 0) : (void *)-1;
        if (pixels == (void *)-1) {
            free(image);
            while (n--) wfdDestroyWFDEGLImagesQNX(dev, 1, &images[n]);
            return 0x7510;
        }
        long long paddr = -1;
        unsigned contig = 0;
        mem_offset64(pixels, -1, size, &paddr, &contig);
        {
            char log[112];
            int len = snprintf(log, sizeof(log), "glbridge: wfd image %ux%u paddr %#llx contiguous %u of %u\n",
                               width, height, paddr, contig, size);
            write(2, log, len);
        }
        image[IMG_W] = width; image[IMG_H] = height; image[IMG_FORMAT] = format;
        image[IMG_USAGE] = usage; image[IMG_FD] = -1; image[IMG_SIZE] = size;
        image[IMG_STRIDE] = stride; image[IMG_VADDR] = (u32)pixels;
        /* Flag 0x8: clients map the buffer's physical pages (libgmem walks
         * mem_offset64 over vaddr) rather than screen's fd through
         * mmap_peer, so the client's writes land in this mapping. */
        image[IMG_FLAGS] = 0x8;
        images[n] = image;
        trace("wfd image", (u32)image, (u32)pixels, size);
    }
    return 0;
}
i32 wfdDestroyWFDEGLImagesQNX(u32 dev, i32 count, u32 **images)
{
    (void)dev;
    /* The pixels stay allocated: clients map their physical pages
     * directly, which holds no reference, so freeing them while a client
     * still has a mapping would let it write into reused memory. Screen
     * destroys images only when buffers are resized or released. */
    for (i32 n = 0; n < count; n++)
        free(images[n]);
    return 0;
}

u32 wfdCreateSourceFromImage(u32 dev, u32 pipeline, u32 *image, const i32 *attribs)
{
    (void)dev; (void)attribs;
    wfd_log("wfd source", pipeline, (u32)image, image ? image[IMG_FLAGS] << 16 | image[IMG_FD] : 0);
    struct WfdSource *source = image ? malloc(sizeof(*source)) : 0;
    if (source) source->image = image;
    return (u32)source;
}
void wfdDestroySource(u32 dev, u32 source)
{
    (void)dev;
    for (int i = 0; i < 3; i++) if (wfd_bound[i] == (struct WfdSource *)source) wfd_bound[i] = 0;
    free((void *)source);
}
void wfdBindSourceToPipeline(u32 dev, u32 pipeline, u32 source, i32 transition, const i32 *region)
{
    (void)dev; (void)region;
    wfd_log("wfd bind", pipeline, source, transition);
    if (pipeline == WFD_PIPELINE(1) || pipeline == WFD_PIPELINE(2))
        wfd_bound[pipeline & 0xff] = (struct WfdSource *)source;
}

static void wfd_present(int port)
{
    struct WfdSource *source = wfd_bound[wfd_ports[port].pipeline];
    if (!source) return;
    native_finish();
    const u32 *image = source->image;
    u32 w = image[IMG_W], h = image[IMG_H], bpp = wfd_bytes_per_pixel(image[IMG_FORMAT]);
    u32 header[4] = {wfd_ports[port].id, w, h, image[IMG_FORMAT]};
    const unsigned char *pixels = (const unsigned char *)image[IMG_VADDR];
    __sync_synchronize();
    trace("wfd present", wfd_ports[port].id, (u32)image, (u32)pixels);
    rec(140, 16 + w * h * bpp);
    PART(header, 16);
    for (u32 y = 0; y < h; y++) PART(pixels + y * image[IMG_STRIDE], w * bpp);
}
void wfdDeviceCommit(u32 dev, i32 type, u32 handle)
{
    (void)dev;
    wfd_log("wfd commit", type, handle, 0);
    for (int i = 0; i < 2; i++)
        if (type == 0x7550 || (type == 0x7551 && handle == WFD_PORT(wfd_ports[i].id)) ||
            (type == 0x7552 && wfd_pipeline_port(handle) == i))
            wfd_present(i);
}
i32 wfdWaitForVSyncQNX(u32 dev, u32 port) { (void)dev; (void)port; usleep(16667); return 0; }

/* Display duplication (writeback) is not on the boot path. */
u32 wfdCreateDestinationFromStreamQNX(u32 dev, u32 port, void *stream, const i32 *attribs)
{ (void)dev; (void)port; (void)stream; (void)attribs; return 0; }
void wfdDestroyDestinationQNX(u32 dev, u32 destination) { (void)dev; (void)destination; }
i32 wfdBindDestinationToPortQNX(u32 dev, u32 port, u32 destination, i32 transition)
{ (void)dev; (void)port; (void)destination; (void)transition; return 0x7512; }
