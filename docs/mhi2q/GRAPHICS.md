# mhi2q graphics: forwarding GLES to the host

Goal: render the MHI2Q (APQ8064, Adreno 320) user interface the way the
Tegra machine does, by replacing the firmware's `libEGL`/`libGLESv2` with a
shim that forwards calls through a QEMU aperture to a Mesa renderer on the
host. This file records the phase 1 research (17 November 2026, firmware
MHI2Q_ER_AUG22_P5092, MU1329). Unless "First frame" below says otherwise,
claims come from static analysis of the extracted firmware. Paths below are
relative to the extracted firmware root.

## First frame (18 November 2026)

A test client rendered through the bridge on the emulated MHI2Q: the guest
ran the shim's EGL/GLES calls, they crossed the glbridge aperture, and
Mesa on the host swapped one 800x480 frame (blue background, RGB triangle)
to the frame file. This also shows that ldqnx loads our clang-built
soft-float library (e_flags 0x5000200) and runs its init function.

```
tools/mhi2q/gl/build_guest.sh <guest dir>
python3 tools/mhi2q/gl/inject_gl_test.py test-client <prepared dir> <out dir> <guest dir>/gltest-bundled.so
cp <prepared dir>/bct.bin <out dir>/    # bct.bin as described in PROGRESS.md
python3 tools/mhi2q/gl/with_glhost.py <glhost> /tmp/mhi2q-gl /tmp/mhi2q-frame.ppm glhost.log -- \
    <qemu-system-arm> -M mhi2q,bct=<out dir>/bct.bin -bios <out dir>/ifs.bin \
    -drive if=sd,format=raw,file=<out dir>/emmc.img,snapshot=on -display none -serial stdio
sips -s format png /tmp/mhi2q-frame.ppm --out frame.png
```

The console shows `gltest: starting`, `gltest: start`, `gltest: frame sent`
and `gltest: exit status 0` from start_qcore.sh (after a KPSS timer fix;
before it, about half of all boots stopped with every CPU idle).

### Screen windows and pixmap images

`build_guest.sh` builds the shim with `GLBRIDGE_SCREEN`, which uses
`tools/mhi2/glforward/guest/screen_window.h` instead of the Tegra layer:

- `eglSwapBuffers` on a Screen window reads the host frame back into the
  window's render buffer (rows flipped, B, G, R, A bytes) and calls
  `screen_post_window`;
- `eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR, screen_pixmap_t)`, as `libipte`
  and the display manager call it (through `eglGetProcAddress`), uploads the
  pixmap's buffer to the texture it is bound to; the host treats
  `GL_TEXTURE_EXTERNAL_OES` as `GL_TEXTURE_2D` and rewrites
  `samplerExternalOES` to `sampler2D` (`host/external_texture.h`).

Window buffers need a CPU mapping for the readback. The HMI's window
(`libdisplayinit.so`, 0x1014) asks only for `SCREEN_USAGE_OPENGL_ES2`
(0x20); the usage values come from the name table in the firmware's
`screen-debug.so` (DISPLAY 0x1, READ 0x2, WRITE 0x4, NATIVE 0x8, ES1 0x10,
ES2 0x20, ES3 0x800). `libipte` adds READ to its pixmaps' usage
conditionally; the display manager's usage values come from memory and
were not traced. When a window's render buffer has no pointer, the shim
adds READ|WRITE and recreates the buffers. Whether the real `libscreen`
gives an ES2-only buffer a pointer is still UNVERIFIED.

### The firmware's display stack (18 November 2026)

`inject_gl_test.py display-stack <prepared> <out> libglbridge-small.so` (on
media from `prepare.py ... --emu-sdio-args --emu-skip-map-wait`) puts the
shim in front of the Adreno libraries for everything start_qcore.sh starts
(`LD_LIBRARY_PATH=/glbridge`, links to the shim) and starts the firmware's
`screen` with a copy of `graphics_MMX2.conf` that uses the GLES2 blitter.
Findings from the boot:

- `screen -c <file>` sets GRAPHICS_ROOT to the file's directory, and
  libkhronos then reads `graphics.conf` there; with any other name the
  khronos section is lost ("no display device", alloc module `stdbuf`).
- With the config found, `screen` and `kgsl` both block in
  `Resource_BlockWait` on `/dev/mmpm`. That resource manager is the MMPM2
  power manager inside `qcore`, which crashes, so the display
  stack cannot start until qcore runs. The display manager also waits for
  `/dev/ooc/startup`.

Two BYPASSES in the display-stack hook, to remove once the real services
start: `/dev/mmpm` is linked to `/dev/null` (qcore; the MMPM
client open then fails, but screen and kgsl go on), and `/dev/ooc/startup`
is linked over OOC's never-answered entry to a file reading `normal`.
With both, screen stops at WFD: `QDI_Device_Open() FAILED` in
`libopenwfd.so`, "could not create display device 1".

The `/dev/mmpm` link is only made if the real entry does not appear within
60 s; with `rpm=on` qcore serves it. The
`/dev/ooc/startup` link must exist before start_display reads it: start_display
runs `screen &` and then, in the foreground, reads `/dev/ooc/startup`, so a
link made from the backgrounded screen() loses the race and the read blocks
on OOC for good, before start_display reaches its display manager launch.
The hook links it from a bridgechip_server() wrapper that start_display runs
in the foreground first. Boot of 18 November (rpm off): start_display now
gets to `qwaitfor /dev/i2c_service`, which it never reached before. With
`rpm=on` (i2c_service served) and the camera bypass below, start_display
launches the display manager itself (`displaymanager 2_lvds`, 35 s into
the IFS2 boot). BYPASS: qcore sometimes never serves
`/dev/npa` under `rpm=on` (two boots in three on a loaded host), and then
there is no i2c_service either; when `/dev/i2c_service` is still missing as
screen starts (60 s in), the hook starts the display manager and powers the
displays on itself, as start_display would. Remove it once qcore always
serves `/dev/npa`.

Finding: the HMI's `display_init()` (`libdisplayinit.so`) is
only `screen_create_context` plus `SCREEN_PROPERTY_SIZE` of the first
display, so it fails wherever Screen is not running. The HMI's start script
(`/mnt/app/eso/hmi/lsd/lsd.sh`) sets `LD_LIBRARY_PATH` from scratch
(`.:/mnt/app/eso/hmi/graphics:...`), so j9 does not see `/glbridge` and
would load the Adreno `libEGL.so.1` from `/proc/boot`; the hook links
`libEGL.so.1` and `libGLESv2.so.1` in the graphics directory to the shim.
With that, EAL creates its 1024x480 window and its first frames reach the
host. The HMI then needs a channel to the display manager ("failed to
create channel to displaymanager" when it is not running).

Finding: with `rpm=on`, i2c_service serves `/dev/i2c2`, the
rear-camera bus, which only the display manager's capture module
(`libdm_modCap.so`, `libcamera_config-mib2_8064.so`) uses. The machine has
no QUP I2C model, so the ADV7282 IDENT read (`I2CReadAtomic: FAILED 0x40,
0x0011`) fails cleanly, detection fails ("Forcing uninitialization of camera
modules!"), and the firmware's own failure path then crashes:
`libcapture-cam_asic_AF.so`
`Camera::Core::Sensor::CService::ReleaseServiceManagers+0x3c` loads
`this->[0x1c]` (a stale value, 0x007390cd) and calls through its vtable. A
car always has the decoder, so this path never runs there. BYPASS (emulator
only): the hook links `/dev/i2c2` to a missing path once i2c_service has
registered it, so the camera's open fails as it does without i2c_service,
and the display manager goes on without a camera. Remove it once the
machine models the QUP controller and an ADV7282 (parked).

The shim therefore also stands in for `libWFD.so.1`
(`tools/mhi2/glforward/guest/wfd_stub.h`, built into
`libglbridge-small.so` with `GLBRIDGE_WFD`; the hook links
`/glbridge/libWFD.so.1` to it). The firmware's `libWFD.so.1` is only a
redirector that dlopens the `wfd-dlls` driver and forwards every call, so
a replacement exports the 45 `wfd*` functions `screen` imports and nothing
else. Contract, read from `screen`'s call sites:

- `wfdEnumerateDevices` > 0, then `wfdCreateDevice(1, NULL)` != 0, or
  "could not create display device". `display N` and `pipeline N` in
  graphics.conf are WFD port and pipeline IDs, so the device has ports 1
  (1440x542, pipeline 1) and 4 (1024x480, pipeline 2); a port with no
  modes gets no pipelines. Port attribute 0x7633 lists bindable pipeline
  IDs, read up to the count in 0x7632.
- With `WFD_QNX_egl_images` supported, every Screen buffer comes from
  `wfdCreateWFDEGLImagesQNX(dev, w, h, format, usage, count, images)`: a
  0x58-byte `win_image_t` (width, height, format, usage, flags, fd,
  offset, size, ..., stride at 0x30, pointer at 0x38) that `screen` passes
  to `gmem_fdopen`. The stand-in backs them with shared memory. Without
  the extension `screen` loads an alloc module (`screen-<alloc-config>.so`,
  default `stdbuf`, which the firmware lacks) instead.
- Each update binds a source (`wfdCreateSourceFromImage` on a buffer) to a
  pipeline and calls `wfdDeviceCommit` (0x7552 pipeline, 0x7551 port). The
  stand-in sends the bound buffer to the host as op 140, at most every
  500 ms per port; the host writes `<frame path>-port<N>.ppm`
  (`check_wfd_frame.py` covers that).
- The GLES2 compositor (`screen-gles2.so`) renders into its buffers as
  EGL pixmaps of its own type (tag `xip_`, buffer object with a copy of the
  `win_image_t` at 0x38), not libscreen pixmaps; the shim reads those
  directly.

With the stand-in, `screen` starts, allocates its buffers through it and
registers `/dev/screen`. Further findings:

- `start_display` then waits for `/dev/i2c_service`, which only `rpm=on`
  provides, so with rpm off it never starts the display manager. (An
  earlier hook started it after 90 s; removed once rpm=on made that
  unnecessary.)
- A class's `usage` in graphics.conf names its blit module
  (`screen-<usage>.so`, `c2d` in the firmware's file), while `blit-config`
  names the composition module. `screen-gles2.so` only composes (it has no
  `win_blit_module_getfuncs`), so the copy keeps `blit-config = gles2` and
  sets `usage = sw`, the firmware's software blitter
  (`/armle/lib/dll/screen-sw.so` on the app partition, linked into
  `/glbridge`). With any other usage every `screen_flush_blits` failed
  (EINVAL).
- `gles2_init` takes the first EGL config with `EGL_PIXMAP_BIT` in
  `EGL_SURFACE_TYPE`, ES2 renderable and 8,8,8,8 color ("couldn't find
  config format 8,8,8,8" otherwise); the shim's config now has the pixmap
  bit.
- libscreen's client pixmaps carry the same `xip_` tag as screen-gles2's
  internal ones, so the shim reads pixmaps directly only in a process that
  does not link libscreen (the server); the display manager's pixmaps
  (which wrap its window buffers through `screen_attach_pixmap_buffer`)
  go through libscreen. A pixmap without a CPU mapping gets READ|WRITE and
  a recreated buffer, as windows do (`screentest`'s pixmap case).
- The host surface is shared by every client, so Screen builds of the shim
  default to 1440x542 (the larger display); `GLBRIDGE_W`/`GLBRIDGE_H` do not
  reach the display manager. A client can issue GL before its
  `eglInitialize` sends that size, so the host also takes
  `MHI2_GL_WINDOW=1440x542` for the surface it creates first.

### First firmware frame: the startup splash (18 November 2026)

The display manager plays `/var/splash.canim` (persist partition). In the
package that file is a 48-byte ANIM1 placeholder with one empty frame;
vehicle coding copies a car's splash there from `/eso/hmi/splashscreen/`
(1024x480 ANIM1, zlib, about 5.8 MB unpacked). With the placeholder the
animation ends at once and screen commits one black frame.
`/etc/eso/startup_anim.conf` does not exist in the firmware either; its
read failing only selects sticker 0. `/var` is not mounted on the
emulator, so the hook (emulator only) links `/var/splash.canim` to
`A4_NavigationPlus.canim` in the process manager's path space.

With that, the firmware's own display manager renders the splash through
the GL bridge (host surface, before screen's composition), at both 800x480
and 1440x542 host surface sizes.

On WFD, the splash window (1024x480, display 4, pipeline 2) was hidden by
the display manager after its first post: it shows the startup animation
(displayable -123, context -8) only on its "Main Display", which
`/etc/eso/production/displaymanager.json` binds to terminal LVDS1 =
`PLN-8721-283-2009-34`. Screen names a display after the product
identification block of the port's DisplayID data (`%s-%d-%s-%d-%d`:
vendor, product, serial, year, week) and otherwise calls it `INTERNAL<n>`,
so the display manager logged `addDisplay:: terminal "LVDS1" for display
"Main Display" not found` and hid the window. The stand-in now returns
DisplayID data for port 4 with that identity (and a display device data
block: screen keeps parsing until it has seen both). With it the window
stays visible and screen presents it on pipeline 2 at every post
(boot of 18 November, 203 presents). Two more fixes made those frames
carry the splash:

- WFD images set flag 0x8, so libgmem maps a client's window buffer by
  its physical pages (`mem_offset64` over screen's mapping) instead of
  screen's fd through `mmap_peer`; the display manager's readback then
  lands in screen's image.
  The buffers are physically contiguous (`MAP_PHYS|MAP_ANON`, as the
  real driver's pmem buffers are) and are never freed: a client's
  physical mapping holds no reference to the pages. Changed on 18
  November while chasing guest kernel faults (procnto
  scheduler state corrupted, 2 faults in about 10 rpm=on GL boots with
  the earlier shm buffers, none seen without GL so far). libgmem maps a
  0x8 buffer run by run, so the shm buffers were not wrong by
  construction; whether this change removes the faults needs more boots.
- The shim posts with one dirty rectangle covering the buffer. Screen
  composites only damaged regions and takes no damage from a post
  without rectangles, so with `screen_post_window(win, buf, 0, NULL, 0)`
  the software composition into display 4's framebuffer never drew and
  scanout showed its zeroed memory.
- The host gives textures bound to `GL_TEXTURE_EXTERNAL_OES` the external
  defaults (LINEAR filtering, CLAMP_TO_EDGE). The host maps the external
  target to 2D, and a 2D texture starts with `NEAREST_MIPMAP_LINEAR` and
  REPEAT, so the display manager's layer textures (1024x480, no mipmaps,
  no parameters set) were incomplete and sampled as opaque black. Found on
  18 November (boots 49-51): the HMI posted its frames, the display manager
  uploaded them (centre pixel 0xff2b2b2b) and drew them with
  `uOpacity` 1 and blending off, yet its output pixmaps read 0xff000000.
  Boot 52 with this change still read 0xff000000, so it was not the
  cause.
- The host creates an object when a client binds a texture, buffer,
  framebuffer or renderbuffer name it never generated, as GLES 2 allows.
  The display manager binds its layer textures that way, so on the host
  they would map to texture 0. `MHI2_GL_TRACE_DRAWS=uOpacity` (boot 53)
  showed every layer draw sampling texture 0 with no image, but boot 54
  with this change still did.
- The host keeps each texture unit's external and 2D bindings apart. It
  maps `GL_TEXTURE_EXTERNAL_OES` to `GL_TEXTURE_2D`, so a client's
  `glBindTexture(GL_TEXTURE_2D, 0)` after binding an external image
  replaced it, while in the client's GL the two targets are separate and
  the external one stays bound. The host now records both per unit, binds
  the one a texture call names, and before a draw binds the external one
  on each unit when the program samples external images. This matches
  boot 54 (layer drawn with texture 0 on unit 0) and the regression check
  reproduces it. Boot 56 confirmed the HMI frames then reach host
  textures, but on unit 1 while the layer sampler reads unit 0.
- Each guest EGL context has its own GL state on the host. Boot 58's
  call trace showed the display manager's layer program drawing with
  unit 1 active, binding each layer's EGL-image texture (0x11 or 0x12)
  to `GL_TEXTURE_EXTERNAL_OES` there while its `uTex` sampler reads unit
  0. The cause is in the bridge, not the Adreno driver:
  - `libdm_modMain.so` 0x6b5d4 sets `glUniform1i(uTex, 0)` right after
    loading the layer program (blob 0x97378); the call trace, filtered
    on programs that have `uTex`, ran before any was current and missed
    it. Its only `glActiveTexture` (0x86194, through a wrapper table)
    resets to `GL_TEXTURE0`.
  - `libdm_modAnim.so` (`CStartupAnimModule`, the startup animation, in
    the same process) creates its own context (`eglCreateContext`
    0x28f4, `eglMakeCurrent` 0x2914), binds a texture on unit 0 and
    leaves `GL_TEXTURE1` active (0x5764).
  - The shim returned the same handle for every context, and the host
    kept one GL context per process, so the animation's active unit
    became the layer context's.

  The shim now gives each context its own handle and sends the calling
  thread's current context with every command (the second word of record
  119); the host keeps a GL context per (process, context), sharing the
  process's objects. This replaces an earlier BYPASS that made an
  external sampler read the active unit's image.
  `check_program_binary.py` covers it with two contexts of one client.
  Boot 61 (per-context state, no bypass) shows the HMI's idle screen on
  WFD port 4 and on the host window, with no kernel fault. Boot 59, with
  the bypass, showed the same result: the display manager's output reads the HMI's frame (0xff2b2b2b) and WFD port 4
  shows the HMI's own idle screen, composited by the firmware's display
  manager.

Display 4 (WFD port 4) now shows the splash from the firmware's own
display path, screen's software composition into its framebuffer.

With `GLBRIDGE_DEBUG` set in QEMU's environment, the bridge device logs a
record lock that stays busy for over 1 s or is held for over 250 ms, with the
process and operation that hold it, and a growing transmit backlog.

With `GLBRIDGE_TRACE` set in the guest environment, the stand-in logs WFD
calls and the shim logs its surface, readback and post calls with the
process ID (`glbridge: [pid] ...`, first 600).

Open: attaching to QEMU's gdbstub (`-gdb tcp:...`) after the display
manager starts and continuing with breakpoints set in screen stalled the
guest: no breakpoint hit, no posts, no presents within five minutes (boot
of 18 November). Not investigated; static reading of screen found the
missing damage instead.

`screentest-bundled.so` (`tools/mhi2q/gl/guest/screentest.c`) checks both
with stand-in libscreen functions; injected the same way as gltest it prints
`screentest: window ok` and `screentest: image ok` on the emulated MHI2Q.
`eglCreatePixmapSurface` on a Screen pixmap fills the pixmap buffer on
`glFinish` and when another surface is made current (`screentest: pixmap
ok`). Not done yet:
running against the real Screen server.

## Graphics stack in the firmware

`ifs2-display/files/proc/boot/`:

| Piece | Role |
|---|---|
| `libEGL.so.1`, `libGLESv2.so.1` | QNX Khronos loaders. They read `graphics.conf` and load the vendor DLLs below |
| `egl14.so`, `OpenGLES20.so`, `libGSLUser.so`, `libOSUser.so` | Qualcomm EGL/GLES 2.0 driver (user side) |
| `kgsl`, `GSLKernel-A320.so` | GPU kernel driver, started as a process by `start_qcore.sh` |
| `eglsub-screen.so` | EGL window-system layer for QNX Screen (`screen_window_t` native windows) |
| `screen`, `libscreen.so.1` | QNX Screen server and client library (`/dev/screen`) |
| `screen-c2d.so`, `c2d30.so` | Screen blit module (`blit-config = c2d`, Adreno 2D core) |
| `screen-gles2.so` | Screen GLES 2 composition module (links `libEGL`/`libGLESv2`) |
| `libWFD.so.1`, `libopenwfd.so` | OpenWF Display loader and Qualcomm driver (MDP, panels, HDCP, bridge chips) |
| `libgmem.so.1` | Screen buffer memory; libc only, plain `mmap64` |

`graphics_MMX2.conf` declares EGL display 1 (`egl14.so`, `eglsub-screen.so`),
WFD device 1 (`libopenwfd.so`), and two Screen displays: 1 at 1440x542 and
4 at 1024x480 (default). `start_qcore.sh` `start_display()` starts `kgsl`,
then `screen`, then `/eso/bin/apps/displaymanager`, then `screen_power_app`.

All Qualcomm libraries are EABI5 soft-float (`e_flags` 0x5000002), the same
ABI the Tegra shim is built for (`-mfloat-abi=soft`).

## Who calls EGL/GLES

Every ELF linking `libEGL`, `libGLESv2` or `libscreen` (36 files; script:
NEEDED scan with `llvm-readelf`). The ones that render:

| Client | Imports | Shaders |
|---|---|---|
| `app/eso/lib/libeal.so` (Java HMI native layer, contains the Kanzi engine) | 105 EGL/GL entry points, ES 2.0 core only; `eglCreateWindowSurface` | KZB GLSL source plus `"QC"` program binaries; 15 built-in GLSL sources and ~29 built-in program binaries in the library |
| `app/eso/lib/libdm_modMain.so` (display manager, main module) | 59; `eglCreatePixmapSurface`, `eglCreateImageKHR`, `glEGLImageTargetTexture2DOES` via `eglGetProcAddress` | program binaries only, no GLSL source |
| `ifs2-coreservices3/.../libdm_modAnim.so` (startup animation) | 54 | one program binary |
| `app/eso/lib/libipte.so` (texture exchange between processes) | `eglCreateImageKHR`, `glEGLImageTargetTexture2DOES` on Screen buffers | none |
| `app/armle/graphics/libgpuDeinterlacer.so` | 54, pbuffer surface | GLSL source |
| `app/eso/bin/apps/dmminimal` | 30, window surface | GLSL source (2 programs) |
| `app/eso/bin/apps/mandelbox`, `browser` | 37 / 40 | program binaries |
| `screen-gles2.so`, `io-winmgr-gles2.so`, `screen-gles1.so` | 50 / 52 / 35 | GLSL source (only used if Screen composes with GLES) |

No client imports any GLES 3.0 function, although the Qualcomm
`libGLESv2.so.1` exports them. EGL extension use is `EGL_KHR_image`
(`eglCreateImageKHR` on Screen buffers and pixmaps), resolved through
`eglGetProcAddress`.

## Precompiled shaders: the main risk is real, but mostly covered by source

The firmware does submit precompiled Adreno programs. The format is
`GL_Z400_BINARY_AMD` (0x8740) through `glProgramBinaryOES` (whole linked
programs, not per-stage `glShaderBinary`). Each blob starts with its own
length, a checksum, then the words 6, 14, 2.

Evidence:

- `libdm_modMain.so` 0x83904: `glCreateProgram`, then
  `glProgramBinaryOES(prog, 0x8740, blob, len)` (0x8394c), then
  `glGetProgramiv(LINK_STATUS)`. Called from 0x6b43c (blob 0x97378, 3342
  bytes) and 0x6b600 (blob 0x988dc, 2458 bytes). The module contains no GLSL
  at all, so there is no source fallback. Uniform names in its strings:
  `u_size u_source u_target u_opacity u_texUnit u_start u_end`.
- `libeal.so` 0x101360 and 0x11c8fc, `libdm_modAnim.so` 0x6af8,
  `browser` 0x1b3894, `mandelbox` 0x103cb4: the same 0x8740 call.
- Kanzi KZBs (`app/eso/hmi/lsd/kzbs/HMISystemEvoHigh/`, 63 files): shader
  resources (kind 2010) hold GLSL source, and each material also carries a
  platform record `count=1, name="QC", 1, length, <Z400 blob>` (for example
  `ARA_AU426.kzb` +0x10083). This is the same layout the Tegra KZBs use with
  `"Tegra"`, which `tools/mhi2/extract_kanzi_shaders.py` already pairs with
  source.

Correction from the first HMI boot with the shim (18 November): Kanzi and
EAL do not use `glProgramBinaryOES` for KZB materials and EAL built-ins.
They call `glShaderBinary(2, {vertex, fragment}, 0x8740, blob, len)`, one
blob for both shaders (113 blobs in one boot: 88 KZB `"QC"` records, 25 EAL
built-ins from a KZB embedded in `libeal.so` at 0x2a4bd4 whose own source
resources are empty). Every one of them carries both GLSL sources in its
last section, XOR 0xff, exactly like the `glProgramBinaryOES` blobs, so the
host compiles them from that source (`program_binary_sources`) into the two
handles by shader type; no KZB pairing or hand translation is needed.

Inventory (`tools/mhi2q/gl/scan_program_binaries.py`): 204 unique program
binaries.

| Where | Unique programs | Plan |
|---|---|---|
| KZB `"QC"` records | 165 | Done: embedded source (`glShaderBinary`) |
| `libeal.so` built-ins | ~29 | Done for the 25 loaded: embedded source (`glShaderBinary`) |
| `libdm_modMain.so` | 3 (one shared with `libeal`) | Hand-written GLSL; this is the display compositor, so it is on the critical path |
| `libdm_modAnim.so`, `browser`, `mandelbox` | 3 | Translate when needed; not needed for a first frame |
| `OpenGLES20.so` | 7 | Driver internal; irrelevant once the driver is replaced |

So the KZB path needs no translation, only pairing, and about 35 programs
need GLSL written by hand. That is fewer than the Tegra effort (17 known
translations plus the Kanzi cache). Mesa's freedreno tools include a decoder
for the `GL_OES_get_program_binary` blob format (`src/freedreno/decode/pgmdump2.c`)
that feeds the a3xx disassembler; whether it parses these exact blobs is
UNVERIFIED and is the first spike of phase 2. If it does, translations can
follow the disassembly the way the Tegra ones followed the NVIDIA ISA.

Correction (18 November 2026): the table above predates the finding that
blobs carry their GLSL XOR-masked with 0xff (a plain string scan cannot see
it). No hand translation is needed: of the 204 blobs in the firmware, 199
link on the host from their own source, including the display manager's
three (`d8c15c5d1516`, `e46d2098fd73`, `49faaba3b646`). The five that do not
are the four `OpenGLES20.so` internals, which carry no source and are never
submitted by clients, and `mandelbox` (non-constant global initializers).

## Window, display and output path

Clients never touch the display hardware directly:

- The HMI (`libeal` via `libdisplayinit.so`) creates a Screen context and a
  window (`screen_create_window_type`, `screen_create_window_buffers`,
  `screen_manage_window`) and passes the `screen_window_t` to
  `eglCreateWindowSurface`.
- The display manager (`libdm_modMain`) uses about 50 Screen calls:
  streams (`screen_create_stream`, `screen_consume_stream_buffers`), window
  groups, shared window buffers, pixmaps, `screen_post_window`,
  `screen_read_display`, `screen_wait_vsync`. It samples other processes'
  buffers with `eglCreateImageKHR` + `glEGLImageTargetTexture2DOES`
  (`libipte` does the same for texture exchange), then renders the final
  picture into its own windows on displays 0 (main, `LVDS1`) and 4
  (cluster, `LVDS2`, `/etc/eso/production/displaymanager.json`).
- The `screen` server composes posted windows into WFD pipelines through
  `libWFD.so.1` and the `c2d` blitter. Buffer memory is `libgmem` shared
  memory, not GPU memory.

Two ways to get frames to the host:

1. Keep Screen (recommended). Run the real `screen` server and
   `libscreen`, so window, stream, group, event and buffer-sharing semantics
   stay the firmware's own. Replace only the GPU and display pieces:
   - the shim's `eglCreateWindowSurface` takes a `screen_window_t`, renders
     on the host, and on `eglSwapBuffers` reads the pixels back into the
     window's current render buffer (`SCREEN_PROPERTY_POINTER`) and calls
     `screen_post_window`. This is the Tegra `native_window.h` pattern
     (host pixels published through the firmware's window manager);
   - `eglCreateImageKHR` on a Screen buffer or pixmap uploads that buffer's
     CPU pixels to a host texture (the Tegra `NativeImage` pattern);
   - a stub WFD driver in place of `libopenwfd.so` (or of `libWFD.so.1`):
     two ports with the configured modes; on commit it sends the bound
     source buffer to the host as the displayed frame. The Screen binary
     imports 45 `wfd*` functions including QNX extensions
     (`wfdCreateWFDEGLImagesQNX`, `wfdCreateDestinationFromStreamQNX`,
     `wfdWaitForVSyncQNX`, `wfdBindDestinationToPortQNX`) whose signatures
     must be recovered from `screen`;
   - `blit-config = gles2` (Screen loads `screen-gles2.so`, which then uses
     the shim) instead of `c2d`, set on the media copy only;
   - do not start `kgsl`.
   The display manager's own output windows can also be captured at swap
   time, as the Tegra host does, so a frame appears even before the WFD stub
   works.
2. Replace `libscreen.so.1` with an in-process implementation backed by the
   host. Smaller dependency surface (no `screen`, no WFD), but the display
   manager needs cross-process streams, groups and shared buffers, which the
   host would have to arbitrate. Keep as the fallback if the Screen server
   will not start without display hardware.

## How much of the Tegra bridge carries over

- `bridge_transport.h`: unchanged (record framing, bulk staging, MMIO
  aperture at 0x5f000000 plus bulk RAM at 0x5e000000).
- `gl_shim.c` (827 lines): the GLES forwarding (most of the file) carries
  over unchanged. The EGL part changes: drop `NvEglRegClientApi`,
  `native_window.h` (NvRm/CWM), `native_encoder.h`, `nvss_*`, `nvvsenc`; add
  Screen window surfaces and Screen-buffer EGLImages. Add
  `glProgramBinaryOES` forwarding (today a no-op stub) and the EGL sync and
  image entry points the Qualcomm `libEGL` exports
  (`eglCreateImageKHR`, `eglCreateSyncKHR`, ...). Export both sonames
  `libEGL.so.1` and `libGLESv2.so.1`.
- `glhost.c` (847 lines): the record server, object mapping, per-process
  client state and frame dump carry over. New: a program-binary op that
  looks up the blob hash in a QC table (KZB pairs plus hand translations,
  replacing `known_shaders.h`/`audi_shaders.h`), and per-display frame
  output. The NVIDIA blend pragmas and FX10 notes do not apply.
- `extract_kanzi_shaders.py`: the KZB walker carries over; the record
  matcher changes from per-stage `"Tegra"` pairs to one `"QC"` program blob
  per material.
- The MOST video encoder path (`encoder.h`, `video_decoder*.h`) is
  Tegra-specific; the Qualcomm cluster stream is a separate later question.

## Aperture placement on mhi2q

The Tegra machine wires the aperture inside `hw/arm/mhi2_harman.c` (MMIO
0x5f000000, 0x3000 bytes; RAM 0x5e000000, 2 x bulk size; chardev
`glbridge`). On mhi2q the same addresses are free: DDR starts at
0x80000000, the highest modeled peripheral is IMEM at 0x2a000000, and the
only thing below DDR is the low-priority `apq8064-unimplemented` catch-all
(`hw/arm/apq8064.c`), which a mapped region overrides. Nothing in the
upstream Linux APQ8064 device tree sits in 0x40000000-0x7fffffff; whether
real hardware decodes anything there is UNVERIFIED and does not matter for
an emulator-only device. Keeping 0x5f000000 lets the guest transport stay
byte-identical. Phase 2 moves the aperture into its own device
(`hw/misc`) shared by both machines so it can have a qtest.

`mmap_device_memory` needs the process to hold the physical-memory ability
(root on QNX 6.x). The Tegra HMI ran as root; the Qualcomm boot scripts
start `displaymanager` with `on -p 15 -d` (no user switch), so this is
expected to hold. UNVERIFIED until a client runs.

## Phase 2 estimate

| Step | Days |
|---|---|
| Aperture device in `hw/misc`, wired into mhi2q, qtest | 1 |
| Guest shim: Screen window surfaces, readback, Screen-buffer EGLImages, `glProgramBinaryOES` | 2-3 |
| Host: program-binary table, KZB `"QC"` extractor, per-display frames | 1-2 |
| Media building on a copy (swap libraries, `graphics.conf`, skip `kgsl`) | 1 |
| First frame from a small client (`dmminimal`, or a pbuffer test client) | 1 |
| Stub WFD and Screen server bring-up | 2-4 |
| Display manager and built-in program translations (pgmdump spike first) | 2-4 |
| Full HMI on screen | 2-4 |

First visible frame: about 4-6 working days after the boot reaches a point
where the IFS2 script launches programs. Full HMI: about 12-20 days.

Risks, highest first:

1. The boot is not there yet (the port is on SMEM for `qcsku`). Every
   runtime step waits on that. Static work (aperture device and qtest,
   shim, host table, extractor, translations) can proceed now.
2. The Screen server may need more than WFD to start (GPU enumeration under
   `/dev/screen/gpus`, `kgsl`, input via `libhiddi.so`). If it cannot be
   satisfied cheaply, switch to option 2 above.
3. QNX WFD extension signatures must be recovered from `screen`.
4. About 35 programs need hand GLSL; the display compositor's 3 block the
   main display. The pgmdump spike decides how fast this goes.
5. Readback cost: 1024x480x4 bytes per HMI swap through the bulk window,
   plus the cluster display. The Tegra bridge already does this.
6. Process privileges for `mmap_device_memory` in non-root clients.

## Tools

- `tools/mhi2q/gl/scan_program_binaries.py <firmware> <out>`: inventory
  and dump Z400 program blobs (keep the output outside the repository).
- `tools/mhi2q/gl/arm_plt_xrefs.py <elf> <regex> --context N`: call sites
  of imported functions in 32-bit ARM ELFs whose symbol tables break
  `llvm-objdump` ("invalid section index"). Needs `capstone` and
  `pyelftools`.
- `tools/mhi2q/gl/build_guest.sh <out>`: the shim (`libEGL.so.1`,
  `libGLESv2.so.1`), `gltest.so` and `gltest-bundled.so` (client plus shim
  in one library) with Homebrew clang and lld.

  **Size limit.** `libglbridge-small.so` takes the place of a file inside
  the firmware's boot image, so it can't be larger than that file: 76,987
  bytes in the tested firmware. The current build is 76,812 bytes, which
  leaves 175. If it grows past the limit, `inject_gl_test.py` stops with
  "library is N bytes, slot holds 76987". A different compiler version can
  also change the size.
- `tools/mhi2q/gl/inject_gl_test.py`: copy of prepared media that runs
  the bundled client from start_qcore.sh.
- `tools/mhi2q/gl/with_glhost.py`: run QEMU with the host renderer on the
  `glbridge` chardev.
