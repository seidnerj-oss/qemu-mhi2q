# pioneer-gemini: Pioneer DMH-AP6650BT machine

`pioneer-gemini` is an experimental QEMU machine for the Pioneer DMH-AP6650BT
head unit, built on a Sunplus SoC whose Linux 4.9.217 kernel calls its board
"GEMINI" (one Cortex-A7 for Linux and a second core running an RTOS). It
boots the unit's own kernel and root file system from an emulated SPI-NAND,
and the unit's own application starts and draws on the emulated display.

This is not a product and not a faithful hardware model. The RTOS core, the
GPU, sound, touch, Bluetooth and the radio tuner are missing or answered by
simple stand-ins; the tables below say which.

## Build

```sh
mkdir build && cd build
../configure --target-list=arm-softmmu --disable-docs --disable-werror
ninja qemu-system-arm
```

The machine is enabled by default in `arm-softmmu` (`CONFIG_PIONEER_GEMINI`).
So far it has been booted on macOS only: this version on an Intel Mac, earlier
ones on Apple silicon.

## What you must supply

Firmware is not included and never will be. You need these partitions of your
own unit's firmware, each as a separate file:

| Partition | Format | What it holds |
| --- | --- | --- |
| kernel | legacy uImage, loads at 0x00408000 | Linux 4.9.217 |
| root file system | squashfs, lzo | init, base system |
| `spsdk` | squashfs, lzo | mounted on `/usr/local` |
| `spapp` | squashfs, lzo | mounted on `/application`, the user interface |
| `runtime_cfg` | raw | settings read by the vendor's services |

If you have two copies of a partition, take all five from the same copy. Only
one firmware version has been booted (kernel built on 4 February 2026).

`tools/pioneer-gemini/prepare.py` turns them into boot media. It needs
Python 3.11 or newer and squashfs-tools with lzo support (`brew install
squashfs`, or `apt install squashfs-tools`):

```sh
python3 tools/pioneer-gemini/prepare.py \
    --kernel kernel.bin --rootfs rootfs.bin --spsdk spsdk.bin \
    --spapp spapp.bin --runtime-cfg runtime_cfg.bin --output media
```

It writes `kernel.img`, a 256 MiB `nand.img` and `mtdparts.txt`, the kernel
argument that names the partitions. Your input files are only read. One
setting is changed, in the copy of the root file system inside `nand.img`:
DirectFB's `gal` module (the GPU driver) is disabled, so DirectFB draws in
software. With it enabled, the application waits forever for the GPU.

The output contains firmware: keep it private.

## Run

```sh
tools/pioneer-gemini/run.sh build/qemu-system-arm media
```

The kernel's log (UART0) and QEMU's monitor share the terminal; press Ctrl-A
then C to switch between them, and Ctrl-A then X to quit. To see the screen,
use the monitor command `screendump screen.ppm`, or add `-display cocoa` or
`-display gtk` at the end of the command.

Extra QEMU arguments go at the end. Useful ones:

- `-d unimp,guest_errors -D qemu.log` logs accesses to registers that have no
  model, and RTOS commands that have no real answer.

Options of `run.sh` go before the QEMU binary:

- `--console-sock <path>` serves UART0 on a Unix socket, so that a program of
  your own can use the console. The log still goes to standard output.
- `--mcu-sock <path>` serves UART1, the link to the unit's MCU, on a Unix
  socket for a program of your own. This repository has none.
- `--append <args>` adds kernel command line arguments, and can be repeated.

Guest writes to the flash stay in memory. `nand.img` never changes, and each
run starts from the same state.

## What works

- The kernel boots with its log on UART0, finds the SPI-NAND and mounts the
  root file system from it.
- The unit's init starts the vendor's services and the user interface.
- The application draws through DirectFB on the framebuffer, and `screendump`
  shows it. In a test on an Intel Mac from 2018 this took under 30 seconds.
- **With `run.sh` alone, the screen stays on the application's background
  picture**, because the application waits for the MCU. With a test program
  answering on UART1, it goes on to the first-start language page, with a
  message about missing GPS hardware on top.
- The devices added for this machine support system reset and migration. The
  qtest checks both; neither has been tried with the unit's software running.

## What is only a stand-in

| Part | What the machine does |
| --- | --- |
| RTOS core | Absent. `gemini-rtos-ipc` answers Linux's requests: display setup, buffer swaps and vsync get real answers, audio and reverse camera get plausible ones, everything else gets "success" with no data |
| Display panel | `gemini-fb` shows the framebuffer that Linux hands to the RTOS. 1024x600 at 32 bits is an assumption (UNVERIFIED) |
| GPU (Vivante) | Identity and idle registers only, so the kernel's driver loads. The identity is one the driver accepts, not one read from a unit (UNVERIFIED) |
| BCH engine | Reports "no bit errors" for every page |
| SPI-NAND | Commands and page transfers finish at once; no wear, bad blocks or bit errors |
| I2C master 0 | No devices: every transfer ends with an address NACK |
| GPIO inputs | Constant levels. Pin 17 (USB overcurrent, active low) reads 1, the rest 0 |
| USB host port 0 | QEMU's platform EHCI controller, with nothing attached |

## What is missing

- **MCU.** The microcontroller that handles power, keys and the tuner has no
  model. Its serial link is UART1, and the application waits for it (see
  above).
- **Touch.** The touch controller (Goodix, on I2C) has no model, so the user
  interface cannot be operated.
- **Bluetooth.** Nothing answers on UART2, and the vendor's stack keeps
  restarting.
- **Sound, radio tuner, GPS, Wi-Fi, RTC and the reverse camera picture.**
- **GPU command execution.**
- **USB port 1** and USB device mode.
- **Persistent storage.** Changes to the flash are lost when QEMU exits.
- **The boot loader.** QEMU loads the kernel directly. The real memory
  reservations for the framebuffer and the vendor's chunk memory are not
  known; `run.sh` picks values that work.

## Machine

Interrupt numbers are GIC IDs, the same as the kernel's own numbers.

| Block | Address | Interrupt | Model |
| --- | --- | --- | --- |
| RAM | 0x00000000 | | 1 GiB by default. The kernel uses the first 696 MiB; the RTOS stand-in hands out buffers above that |
| GIC and generic timer | 0x9f100000 | | `a15mpcore_priv`, 256 interrupts; timer at 27 MHz |
| GPIO input levels | 0x9c000360 | | `gemini-sysregs` |
| Hardware semaphores | 0x9c000580 | | `gemini-sysregs`; 32 words, a read takes one and a write releases it |
| UART0 to UART3 | 0x9c000900, 0x9c000980, 0x9c000800, 0x9c000880 | 97 to 100 | `sunplus-uart` |
| SPI-NAND | 0x9c002b80 | 55 | `sunplus-spinand`, 256 MiB, 2 KiB pages |
| I2C master 0 | 0x9c004600 | 40 | `gemini-sysregs` |
| RTOS mailbox | 0x9c008100 | 84 | `gemini-rtos-ipc` |
| BCH engine | 0x9c101000 | 56 | `sunplus-bch` |
| USB host port 0 | 0x9c102100 | 215 | `platform-ehci-usb` |
| GPU | 0x9c110000 | | `gemini-sysregs` |
| SRAM | 0x9e800000 | | 40 KiB, the SPI-NAND driver's DMA buffer |
| Everything else | 0x80000000 to 0x9fffffff | | reads 0, logged with `-d unimp` |

The kernel has no device tree: QEMU passes machine number 3892 and ATAGS. It
also has no initrd support, and no USB host driver at the point where it
mounts the root file system, so the SPI-NAND is the only way to give it one.

The machine option `rtos-handshake=on` makes the RTOS stand-in report that it
is ready. `run.sh` always sets it. Without it the kernel waits 3 seconds,
gives up on the RTOS, and has no display.

### RTOS mailbox

Linux fills a request slot and rings a doorbell; the RTOS fills a reply slot
and raises interrupt 84. Both slots have the same layout:

| Offset in slot | Content |
| --- | --- |
| 0x00 | request tag |
| 0x04 | one word, echoed in the reply |
| 0x08 | length (low 16 bits); command (high 16 bits). In a reply, bit 31 is set and bits 16 to 25 hold a return code instead of the command, 0 for success |
| 0x0c, 0x10 | sequence, echoed in the reply |
| 0x14 | payload, when it is at most 0x3c bytes |
| 0x18 | physical address of the payload, when it is longer |

The request slot is at +0x10, the reply slot at +0x90, the doorbell at +0x00,
a busy flag at +0x04 and the ready word (0x5a5aa5a5) at +0xdc. There is one
reply slot and no acknowledge, so the stand-in posts the next reply after the
guest has read the last word of the current one.

| Command | Meaning | Answer |
| --- | --- | --- |
| 0x02 | display: set mode | takes the framebuffer address and shows buffer 0 |
| 0x03 | display: get mode | one 1024x600 window, 32 bits, two buffers |
| 0x05 | audio DSP | a buffer per stream, consumed at once |
| 0x06 | display: swap buffers | shows the requested buffer |
| 0x0f | reverse camera | assist-line buffers (sizes UNVERIFIED) |
| 0x12 | display: wait for vsync | answered on a 60 Hz tick |
| 0x19 | display: blank | success |

## Tests

```sh
ninja tests/qtest/pioneer-gemini-test
QTEST_QEMU_BINARY=./qemu-system-arm tests/qtest/pioneer-gemini-test
python3 -m unittest ../tools/pioneer-gemini/test_prepare.py
python3 -m unittest ../tools/pioneer-gemini/test_run.py
```

They use synthetic data only and need no firmware.

## How it was made

This machine was developed with AI assistance. In line with QEMU's policy
in `docs/devel/code-provenance.rst`, it is a local experiment and is not
offered for inclusion in upstream QEMU.

The register descriptions were worked out by studying the unit's own kernel
and how it behaves; no vendor code is included.

## Disclaimer

This project is not affiliated with, endorsed by or supported by Pioneer,
Sunplus or Vivante (VeriSilicon). All product names and trademarks belong to
their owners and are used here only to identify the hardware and software the
emulator works with. Use it only with firmware you are entitled to use. It is
provided as is, without warranty of any kind.

## License

Like QEMU, GPL-2.0-or-later.
