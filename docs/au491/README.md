# mhi2-au491: Audi virtual cockpit (NVIDIA Tegra 3) machine

`mhi2-au491` is an experimental QEMU machine for the instrument cluster
display unit AU491, the "Audi virtual cockpit" (NVIDIA Tegra 3 with four
Cortex-A9 cores, 1440x540 display). It boots the unit's own QNX firmware
from an emulated NOR flash and eMMC. With GL forwarding, the firmware draws
its dials on the host GPU stack and the Tegra display controller scans them
out, so a QEMU screendump shows the cluster.

It uses the Tegra 3 model of the fork's `mhi2-harman` machine and the same
GL bridge as the head unit machines.

This is not a product and not a faithful hardware model. See
[Known limits](#known-limits).

## Build

```sh
mkdir build && cd build
../configure --target-list=arm-softmmu --disable-docs --disable-werror
ninja qemu-system-arm
cd ..
MHI2_BUILD_DIR=build bash tools/mhi2/glforward/build_host.sh
tools/au491/build_guest.sh <guest dir>
```

The machine is enabled by default in `arm-softmmu` (`CONFIG_MHI2_AU491`).

`build_host.sh` builds the host renderer, `build/mhi2-glhost`. It needs Mesa
EGL and GLES and the FFmpeg libraries, found with pkg-config.

`build_guest.sh` builds the libraries that run inside the guest, with clang
and lld (no QNX SDK): the GL forwarding shim as `libEGL.so` and
`libGLESv2.so`, and the cluster link stand-in as `libnvspislave.so`.

On macOS, install clang and lld with `brew install llvm lld`.

## What you must supply

Firmware is not included and never will be. You need the unit's update
package, unpacked: the directory that contains `KI_FPK_AU491/`.

```sh
python3 tools/au491/prepare.py <unpacked package> <prepared dir>
```

This writes the first boot image (`stage1.bin`), the NOR flash (`nor.img`)
and the eMMC (`emmc.img`). It reads the package, never changes it, and uses
every file as it is. The outputs contain firmware: keep them private.

Tested firmware: package version **0379** only.

## Run

The firmware loads compiled Tegra shaders, which the host GL cannot use.
They are decoded on the host in advance, so the first run only collects
them:

```sh
export MHI2_GL_WINDOW=1440x540
python3 tools/mhi2q/gl/with_glhost.py build/mhi2-glhost /tmp/au491-gl \
    frame.ppm glhost.log -- \
    tools/au491/run.sh build/qemu-system-arm <prepared dir> <guest dir>
```

The host renderer writes every shader it receives to
`/tmp/mhi2-shader-*-890b.bin`. After about three minutes, quit QEMU (Ctrl-a
x) and make the shader cache:

```sh
python3 tools/au491/ar20_glsl.py <shader cache> /tmp/mhi2-shader-*-890b.bin
```

Then run the same command again with the cache:

```sh
export MHI2_SHADER_CACHE=<shader cache>
```

The guest's boot log and QEMU's monitor share the terminal (Ctrl-a c
switches). The dials are up about two and a half minutes after the start on
an Apple M-series host. `screendump <file>.ppm` in the monitor saves what the
display controller shows. The shader cache comes from the firmware, so keep
it private too. Make it again after an update of `tools/au491/ar20_*.py`.

Do not use `-icount`: GL output stalls and the dials stay gray.

## How it works

**Boot.** `-bios` takes the decompressed first QNX image. The machine starts
it the way the unit's boot loader would. It then mounts the second image from
the NOR flash and the file systems from the eMMC.

**Stand-ins for missing hardware.** The machine has no GPU and no cluster
microcontroller. The GL shim and the link stand-in that `build_guest.sh`
builds take their place inside the guest. The machine option
`guest-files=<dir>` loads these libraries into the boot file system in the
emulated RAM. The images on disk stay byte for byte as they are.

**Link to the cluster's microcontroller.** On the board, a microcontroller
drives an SPI link to the Tegra, and the firmware waits for it.
`tools/au491/guest/spislave.c` replaces the firmware's driver library and
plays that microcontroller: it requests the application mode, switches the
ignition on, and sends speed, engine speed, fuel, temperatures, odometer,
clock, gear and lamps. By default the speed sweeps from 0 to 120 km/h and
back. `build_guest.sh <guest dir> -DLINK_MOTION_STEPS` follows a fixed
schedule instead and logs each step. Your own `.c` files can add signals and
exchange records on any channel through the hooks in `guest/link.h`:
`build_guest.sh <guest dir> my_records.c`. With
`-DLINK_NO_TACHO_RANGE_LAMPS` the stand-in leaves out the tachometer range
(signal 0x004) and the lamps (0x01b), so that your file can send them.

**Input pins.** `-global tegra30-gpio.input-high=<pin>` makes one GPIO input
high from power-on, for a board strap that no model drives. The pin number is
port * 8 + pin, with port A as 0.

**Graphics.** The shim sends GL calls over the `glbridge` device to
`mhi2-glhost`, which renders them on Mesa. Each finished frame goes back into
the guest's window buffer, and the Tegra display controller model scans it
out. See `tools/mhi2/glforward/README.md`.

**Shaders.** `ar20_fp.py` and `ar20_vp.py` decode compiled fragment and
vertex programs, and `ar20_glsl.py` writes them as GLSL. Only programs on its
two hash lists use their decoded logic: those were checked on rendered
frames. Every other program gets a stand-in made from its list of inputs,
which places the geometry and samples the texture but only guesses colors.

**MOST network controller and audio DAC.** The I2C control interfaces of the
OS81118 and the TLV320DAC3100 are modeled, so their drivers start. There is no
MOST network and no sound. [most-inic.md](most-inic.md) describes the
OS81118 model.

## Test tools

In `tools/au491`; each file's header has its usage. All but the last need
Pillow.

- `qmp_shots.py` takes screendumps at given times of a run.
- `needles.py` measures the needle angles in them, and `motion_sheet.py`
  makes a contact sheet and a table of a whole run.
- `frame_regress.py` compares screendumps with your own reference pictures.
- `vcsnap.py` boots once, saves a snapshot and restores it in seconds, for
  work that does not need the pictures.

QEMU itself has three switches for slow runs. `MHI2_BQL_HOLD_US=<us>` logs every
hold of QEMU's big lock that lasts at least that long, with the code that
took it and the slowest callbacks inside, to stderr or the file in
`MHI2_BQL_HOLD_LOG`. `MHI2_VCPU_STALL_US=<us>` logs to stderr every gap of at
least that long in which a virtual CPU ran no guest code, idle time included.
`MHI2_CHR_FILE_LINEBUF=1` makes a `file:` serial port
write whole lines instead of single bytes.

## Known limits

- The cluster link carries only the signals listed above. Warning lamps,
  driver assistance, navigation and media have no source, so those views are
  empty or missing.
- The digital clock starts at a fixed date, 18 November 2026, 08:00.
- Programs that are not on the hash lists are drawn by stand-ins, so some
  secondary views have wrong colors.
- The shader decoder was checked against rendered frames, not against real
  hardware.
- Emulation is slower than the unit. On a loaded or slow host the firmware's
  own watchdogs can restart the display application.
- Boot loader state, eMMC partition sizes and the network controller's
  replies are plausible values, not taken from a unit.
- `-M mhi2-au491,wifi=off` is needed for snapshots; the Wi-Fi model cannot
  be migrated.

## Status

With package 0379 and unmodified media, the firmware boots to the drawn
dials: both needles, numerals, the digital speed, gear, clock, date,
temperature and odometer. All boots so far were on macOS hosts with Apple
silicon. The code also builds and passes its tests on Linux (Debian 13,
arm64), but the firmware has not been booted there.

## Tests

No firmware is needed:

- `tests/qtest/mhi2-au491-test.c`, in QEMU's qtest suite.
- `python3 -m pytest tools/au491`: media preparation, link stand-in, test
  tools, shader decoder. With `SHADER_DUMP_DIR` set to a directory with dumped shaders, the
  decoder is also checked against Mesa.
- `python3 -m unittest tools/mhi2/glforward/tests/test_shim_upload.py`: the
  guest shim against the host renderer.

## How it was made

This machine was developed with AI assistance. In line with QEMU's policy
in `docs/devel/code-provenance.rst`, it is a local experiment and is not
offered for inclusion in upstream QEMU.

The shader instruction formats come from the
[grate project](https://github.com/grate-driver/grate)'s documentation.

## Disclaimer

This project is not affiliated with, endorsed by or supported by Audi, the
Volkswagen Group, NVIDIA, Microchip, Texas Instruments or QNX (BlackBerry).
All product names and trademarks belong to their owners and are used here
only to identify the hardware and software the emulator works with. Use it
only with firmware you are entitled to use. It is provided as is, without
warranty of any kind. Do not connect it to a vehicle.

## License

Like QEMU, GPL-2.0-or-later. New files carry an SPDX line and a copyright
notice; files changed from upstream keep their original terms.
