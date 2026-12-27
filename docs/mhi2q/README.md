# mhi2q: Harman MHI2Q (Qualcomm APQ8064) machine

`mhi2q` is an experimental QEMU machine for the Harman MHI2Q head unit
(MIB2 High, Qualcomm APQ8064 with four Krait cores and an Adreno 320, board
MMX2). It boots the unit's own QNX firmware from an emulated eMMC: the QNX
kernel, the boot scripts, the file systems and the services start, and with
the optional GL forwarding the firmware's display stack and HMI render on
the host. It sits next to the upstream fork's Tegra `mhi2` machine and
shares its GL bridge.

This is not a product and not a faithful hardware model. Several boot
blockers are worked around with emulator-only edits to a generated disk
image (the `--emu-*` options), each marked BYPASS in the code and docs.

- [PROGRESS.md](PROGRESS.md): what is modeled, how to run it, findings and
  open questions.
- [GRAPHICS.md](GRAPHICS.md): GLES forwarding to the host and the display
  stack.

## Build

```sh
mkdir build && cd build
../configure --target-list=arm-softmmu --disable-docs --disable-werror
ninja qemu-system-arm
```

The machine is enabled by default in `arm-softmmu` (`CONFIG_MHI2Q`). The
optional host GL renderer is built from `tools/mhi2/glforward/` (see its
README); it needs Mesa EGL and GLES.

All boots so far were on macOS hosts (Apple silicon and Intel). QEMU with
the `mhi2q` machine also builds on Ubuntu 24.04 in GitHub Actions, with the
packages listed in `.github/workflows/mhi2-build.yml`, but the firmware has
not been booted on Linux. Nothing in the code is meant to be macOS-specific,
apart from the guest build script `tools/mhi2q/gl/build_guest.sh`, which
looks for Homebrew's clang.

## What you must supply

Firmware is not included and never will be. You need:

1. **The unit's firmware update package**, unpacked (the directory that
   contains `MMX2QC/`). `tools/mhi2q/prepare.py` reads it, never changes it,
   and writes the boot image (`ifs.bin`) and an eMMC image (`emmc.img`) to
   an output directory. Those outputs contain firmware: keep them private.
2. **The board configuration table (BCT)**, for the services that read it
   (qcsku). It ships inside the same package: copy
   `proc/boot/mmx2_oem_bct_128gb.bin` out of the IFS2 image (the
   `coreservices2` chunk) with a QNX IFS tool and pass it with `--bct`.

Nothing has to be captured from a real unit. Values the emulator cannot
learn from the package (some interrupt numbers, RAM size, the real eMMC
partition table) are filled in from the firmware and public sources and
marked UNVERIFIED; the open questions in PROGRESS.md list them.

## Tested firmware

Only one firmware train has been booted: **MHI2Q_ER_AUG22_P5092 (MU1329)**,
hardware variant directory `10`. Other trains may differ in boot scripts,
partition contents and the strings the `--emu-*` edits look for; those edits
fail loudly when their target text is missing.

## Quick start

```sh
python3 tools/mhi2q/prepare.py <unpacked package> <out dir> --variant 10 \
    --emmc-mib 2048 --bct <bct file> --emu-sdio-args --emu-no-ioc
tools/mhi2q/run.sh build/qemu-system-arm <out dir>
```

The QNX console is on stdio. PROGRESS.md describes the other options
(`-M mhi2q,rpm=on`, `--emu-no-rcc`, `--emu-car-coding`, `--emu-keypanel`
and the rest). Set `IOC_SOCKET=<path>` to run a stand-in for the missing I/O
controller, which switches the ignition on.

## Tests

- `tests/qtest/mhi2q-test.c` and `tests/qtest/glbridge-test.c` (QEMU's
  qtest suite, no firmware needed).
- Python unit tests, no firmware needed, for example
  `python3 -m unittest tools/mhi2q/test_prepare.py`.

## How it was made

This machine was developed with AI assistance. In line with QEMU's policy
in `docs/devel/code-provenance.rst`, it is a local experiment and is not
offered for inclusion in upstream QEMU.

## Disclaimer

This project is not affiliated with, endorsed by or supported by Harman,
Qualcomm, Audi, the Volkswagen Group or QNX (BlackBerry). All product names
and trademarks belong to their owners and are used here only to identify
the hardware and software the emulator works with. Use it only with
firmware you are entitled to use. It is provided as is, without warranty
of any kind.

## License

Like QEMU, GPL-2.0-or-later. New files carry an SPDX line and a copyright
notice; files changed from upstream keep their original terms.
