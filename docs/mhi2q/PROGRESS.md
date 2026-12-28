# mhi2q bring-up progress

The `mhi2q` machine emulates the Harman MHI2Q head unit (Audi MIB2 High,
Qualcomm APQ8064, board MMX2) to boot firmware MHI2Q_ER_AUG22_P5092 (MU1329).
This is AI-assisted experimental work, like the rest of this fork; per
`AGENTS.md` it is not a contribution to upstream QEMU.

## Status (18 November 2026)

startup-msm8064 loads the first IFS from eMMC through the SDCC DML and BAM,
brings up all four CPUs through the emulated TrustZone call, and hands over
to procnto. procnto runs the boot script and its output appears on the
console (GSBI4, `/dev/ser1`).

`ifsloader` then reads the three compressed IFS chunks of the `ifs2`
partition (+0x4d1000, +0x7d2000, +0xd9c000) with its own DMA reads,
decompresses and verifies them, and the IFS2 script `start_qcore.sh` runs:
rstp on `/dev/ser2`, OOC talking to the (absent) IOC, qcore, and qcsku,
which reads the BCT from SMEM ("start_qcore.sh: Proper BCT detected"), then
io-pkt. Startup takes the full (non-ULP) path. With media prepared using
`--emu-sdio-args`, devb-sdmmc-rim-msmsdcc brings up the eMMC, fsmounter
mounts all 14 file systems of the IFS2 fstab (system, persist, app, ...)
and services from `/mnt/app` start (OOC, SdisWlan, AsiTempMon). Open:
the qcore crash seen earlier (dumper writes `/dev/shmem/qcore.core.gz`)
needs a recheck now that the file systems exist.

## How to run

```
python3 tools/mhi2q/prepare.py <unpacked package> <out dir> --variant 10 \
    --emmc-mib 2048 --bct <bct file> --emu-sdio-args --emu-no-ioc \
    [--emu-skip-map-wait] [--emu-no-emmc-temp] [--emu-no-rcc] \
    [--emu-car-coding] [--emu-no-sdcc-slots]
tools/mhi2q/run.sh <build>/qemu-system-arm <out dir>
```

`-M mhi2q,rpm=on` acknowledges RPM requests (each with its own edge on the
ack interrupt, SPI 19, which the guest sets edge-triggered; a timed level
lost acks under host load and qcore then never served /dev/npa) and
advertises every RPM
resource as supported, so qcore brings up its RPM-backed NPA resources (bus
clocks, ICB fabrics, PMIC rails) and serves /dev/npa and /dev/mmpm; boot
media for it need `--emu-no-emmc-temp` (below).

`prepare.py` strips the MBN header from `MMX2QC/mifs-stage1/10/default/mifs.mbn`
(the image loads at 0x80200000) and builds a GPT eMMC with `ifs2` and `eifs`
from the package plus empty `startup_config`, `cust_info`, `splash`,
`bootram` and `CDT` partitions (the names startup looks up). Keep the
outputs out of git: they contain firmware.

For qcsku, copy `proc/boot/mmx2_oem_bct_128gb.bin` out of the IFS2
(coreservices2 chunk) to `<out dir>/bct.bin`; `run.sh` then passes it as
`-M mhi2q,bct=...` and the machine publishes it in SMEM.

`ifs_list.py <ifs>` lists the files in each boot file system of an IFS
image (raw, LZO or UCL), and `ifs_extract.py` copies one out.

Single-threaded TCG (`-accel tcg,thread=single`, for example for
repeatable debugging) needs `-icount shift=auto`. Without it QNX hangs
right after `coproc_attach(11)`: each round-robin kick preempts the
running vCPU, and CPU0 spends every slice in its tick handler sending
IPIs, so it never reaches the SMP start-up barrier. The machine warns
when it sees this combination. The default multi-threaded TCG is not
affected.

Useful while debugging: `-trace 'qcom_*' -trace sdcard_normal_command`
shows every eMMC command, DML/BAM register write and BAM transfer;
`-d unimp,guest_errors` shows accesses to unmodeled blocks.

`--emu-sdio-args` (emulator-only, recorded in `manifest.json`) appends
the SDC1 controller to the eMMC driver call in `start_qcore.sh` of the
generated disk; see "eMMC driver" below. Without it nothing mounts.

`--emu-no-ioc` is a BYPASS, not a model: the unit's OOC learns the run mode
from the IOC and publishes /dev/ooc/startup. Without an IOC, startup.sh
waits on that node before starting the broker, and OOC's firmware library
("COMM agent") waits on the broker. The option sets RUN_MODE=normal in
startup.sh (system partition) and makes the blocking debug `mount` listing
after the mounts in start_qcore.sh a no-op, so boot.sh runs, the broker
starts and OOC reports "Successfully loaded fw library".

`IOC_SOCKET=<path> tools/mhi2q/run.sh ...` puts serial 1 (GSBI3, the IOC
UART) on a unix socket and starts `tools/mhi2q/ioc_standin.py` on it. The
stand-in sends IOC status frames with clamps S and 15 on, so OOC reports
clamp 15 on instead of "IOC data timeout". It does not replace
`--emu-no-ioc`. Its log goes to stderr, and it stops with QEMU.

`--emu-no-emmc-temp` is a BYPASS for rpm=on: the eMMC driver reads the
eMMC temperature every 60 s (`temp_log_freq=60000`) through io_service's
/dev/thermalmgr, which waits on a PMIC ADC conversion nothing here
completes. The driver's request thread blocks on that reply and every
disk request queues behind it (first visible as `mount -t cd icu.iso`
in check_filesystems hanging). The option sets `temp_log_freq=0`.
Without rpm=on io_service has no /dev/thermalmgr and the read fails fast.

`--emu-no-rcc` is a BYPASS for the missing RCC board and OOC startup mode:
the service manager waits for OOC to report a startup mode and, without
one, never runs on_startup_normal, so persistence never starts and the HMI
aborts in `waitForDSIPersistence`. Persistence also keeps most partitions
on the RCC. The option edits dsistartup.json (no OOC wait,
`default_startup_mode` on_startup_normal) and persistence.json (every
partition in the local SQLite file under /mnt/persist). With rpm=on,
/dev/eso/persistence and about 20 more ESO services come up and the HMI
gets past persistence; it next stops on car coding (all zero) and
`display_init()`.

`--emu-no-ooc-wait` is the first half of `--emu-no-rcc` alone, for runs with
the PCIe link and a stand-in for the RCC: see [PCIE.md](PCIE.md).

`--emu-car-coding` (with `--emu-no-rcc`) is a BYPASS for the missing car
coding: the HMI reads 25 bytes from persistence partition 28180695
(DIAG_COD) key 1, which diagnostics writes on a unit. Unwritten, the HMI
uses an all-zero coding and `CarCodingHelper.calculateCarType` throws
"UNKNOWN CAR TYPE". The option replaces a comment line in
/mnt/app/eso/hmi/lsd/lsd.sh, same length, with a loop that runs the
firmware's `dumb_persistence_writer` until persistence accepts an A4 B9
Limousine coding (class 4, generation 9, derivate 1: car type 30), so j9
starts about 10 s later. `KzbMappingHelper` picks the menu car model from
the car type: 30 loads `CARMENU_AU491.kzb` (A4 Limousine), 31 (derivate 2,
used until 18 Nov) loads `CARMENU_AU492.kzb`, the A4 Avant that the first
main-menu frames show. With rpm=on the
exception is gone; the HMI next stops in `EALManager.createLayers`
(display stack).

With the GL forwarding display stack (docs/mhi2q/GRAPHICS.md) and a guest
DSIKeyPanel provider, the HMI reaches "HMI STARTUP FINISHED" and an
injected MENU key opens its main menu on display 1. Encoder ticks then
move the selection one item each (+1 Media, +1 Telephone, -1 Media).

`--emu-keypanel` installs that provider (tools/mhi2q/keypanel/):
the service manager starts it from a same-length startup entry in
dsistartup.json, it reads text records from GSBI5 (/dev/ser3), and
`keypanel_input.py` sends them live from the host through QEMU's third
serial port. On a boot with `--emu-keypanel` and the A4 B9 Limousine
coding, `key MENU`, `enc select +1`, `+1` and `-1` sent from the CLI open
the main menu with the sedan and move Radio, Media, Telephone, Media.
The first try started the provider at
00:00:47, its spawn timed out and the service manager reset the system;
it now starts after the sec-30 block's 26 s sleep. The provider also serves
DSIPowerManagement and reports clamp 15 as on; without it the HMI disables
menu entries that need the ignition. `keypanel/build.sh <out dir> my.c` links
more services into it (`keypanel/keypanel.h`). The standard provider
boots as one process per link; a link with more services has run its host
tests only, not a boot.

`--emu-edit my_edit.py[=ARGUMENT]` applies edits of your own to the generated
eMMC image; `prepare.py --help` describes the two functions it calls.

`--emu-no-sdcc-slots` is a BYPASS for hardware the emulator does not
model: startup.sh starts devb-sdmmc for the two SD card slots (sdio
idx=1/2) and io-sdiorm for WLAN SDIO (SDCC4, 0x121C0000). The SD slot
drivers died with SIGSEGV (mapaddr 0, in a shared library) and left
core files on /mnt/ota. SDCC4 is modeled as an empty slot, so the WLAN
driver's commands time out as on a unit without the chip. The option
replaces those six driver names with `:` of the same length. The eMMC
driver (idx=0, from start_qcore.sh) is untouched.

`--emu-sd-slots` starts the SD slot drivers instead, without the PMIC
card-detect pins that made them crash. SDCC2 (0x12140000) and SDCC3
(0x12180000) are modeled, and `-drive if=sd,index=1` or `index=2` puts a
card in them. On boots with a FAT32 card in slot SD2 (SDCC3), the firmware
mounted it and read its files. Slot SD1 (SDCC2) does not work: its driver
waits for the PMIC to report a card. `make_sd_card.sh` makes a card image
on macOS, and `check_sd_slots.py` boots with one and reports what the guest
read from it.

The empty QNX6 partitions (ota, ols, navdb, media) once had a block bitmap
sized for their empty content rather than the partition: on /mnt/ota it
covered 2080 of 131068 blocks, so `df` showed 2% used while every mkdir
and file write failed with ENOSPC (core dumps, error logs, systracker).
`tools/mhi2/qnx6_image.py` now sizes the bitmap for the whole partition,
and ota is 512 MiB (the unit's size is UNVERIFIED).

Tests: `tests/qtest/mhi2q-test.c`, 28 cases (UART_DM, KPSS timer and STS,
SSBI PMIC, EBI1, timetick, SCM call, ACC, SMEM socinfo and BCT, SFPB
mutex, BAM registers, SDCC DMA reads including a read that waits for
descriptors, FIFO read, DATALENGTH width, eMMC OCR and R1b PROGDONE), and
`python3 -m unittest tools/mhi2q/test_emu_sdio.py
tools/mhi2q/test_emu_no_ioc.py tools/mhi2q/test_emu_no_rcc.py
tools/mhi2q/test_emu_car_coding.py
tools/mhi2q/test_emu_no_sdcc_slots.py
tools/mhi2q/test_ioc_standin.py`.

## What is modeled

| Block | Model | Notes |
|---|---|---|
| CPUs | 4x Cortex-A15 class with EL3, MIDR 0x511F06F0 | start in non-secure SVC with SCR.FW/AW set, MVBAR at qcom-scm. Krait IMPDEF cp15 `p15,7,c15,c0,2` and `p15,3,c9,c0,3` read as zero. MIDR UNVERIFIED |
| TrustZone | `qcom-scm` at 0x0FF00000 (emulator-only address) | monitor stub forwards SMC r0-r5; legacy BOOT_ADDR call only, others return SCM_EOPNOTSUPP |
| KPSS ACC | `msm-kpss-acc` at 0x02088000 + 0x10000 n | power-up sequence releases CPU n at its cold-boot address |
| QGIC2 | `arm_gic` rev 2, 288 lines, dist 0x02000000, cpu 0x02002000 | startup also writes the 32 lines past the reported count; ignored |
| KPSS timer | `msm-kpss-timer` at 0x0200A000 (banked) and 0x0208A000 + 0x10000 n | GPT0/1 32768 Hz, DGT 27 MHz / div; STS bit 8 = GPT0 enabled. PPIs 18/19/17 UNVERIFIED |
| Timetick | `msm-timetick` at 0x00062000 | RPM's free-running counter, enabled from reset, 6.75 MHz: the rate the QNX startup puts in the syspage for ClockCycles() (qtime cycles_per_sec 6750000 << 32, read from the emulated guest). Not measured on hardware |
| UART_DM | `msm-uart-dm` (v1.3) at GSBI3/4/5/6/7/9 + 0x40000 | serial 0 = GSBI4 console, serial 1 = GSBI3 IOC link; byte accesses allowed. IRQs wired (SPI table below), one edge per new cause. A full receive FIFO holds the host back, so no input is lost |
| SSBI | `msm-ssbi-pmic` at 0x500000 (PM8921) and 0xC00000 (PM8821) | PMIC is a byte register file |
| EBI1 | register files at 0xA40000 / 0xD40000 | report RAM as two interleaved channels at 0x80000000 |
| SDC1 | `qcom-sdcc` at 0x12400000 (DML at +0x800), SPI 104 | PL180-style command path and FIFO, 25-bit DATALENGTH, DMA through the DML |
| SDC1 BAM | `qcom-bam` at 0x12402000, SPI 98, 6 pipes | v1.3 descriptor rings; pipe count UNVERIFIED |
| SMEM | built by the board at 0x80000000 (2 MiB) | what SBL leaves: heap info, version word 7 = 0x000b0000, item 137 socinfo v7, item 12 BCT from `bct=` |
| RAM-backed stubs | IMEM, RPM msg RAM, SFPB mutexes, MPM, TLMM, clock controller, MMSS CC, TCSR, GSBI control | read back what firmware writes |
| Everything else | `unimplemented-device` | log with `-d unimp` |

SDCC and BAM interrupt numbers come from the upstream Linux
`qcom-apq8064.dtsi`; the register layouts were checked against the Linux
`bam_dma.c` and `mmci_qcom_dml.c` drivers (reference only).

## Board ID and SMEM

Startup picks its CDT block (console UART and board settings) by comparing
a 5-byte platform ID with the first bytes of each block of the CDT embedded
at image + 0x100 (blocks MMXF, MMX, ADP, CDP, MMX2). It builds that ID from
SMEM item 137 (socinfo, format 7) at 0x8020f4a0:
`{ 0, platform_version minor, platform_version major, hw_platform, 2 }`.
The `MMX2` block is `00 00 01 05 02`, so the machine publishes
hw_platform 5 and platform_version 1.0. Without SMEM the item is missing,
the ID stays zero, the lookup fails and the first `kprintf` spins. (An
earlier gdb watchpoint saw no write to the ID only because the item was
absent; the `board-id=` image patch that worked around it is gone.) To try
another block, override socinfo: `-M mhi2q,hw-platform=25,platform-version=0x10001`
selects MMXF.

qcsku's libsmem expects the classic layout: heap info `initialized` = 1 at
+0xc0 (else `bkpt` in smem_init), a 512-entry table of contents at +0xd0,
the SFPB hardware mutexes at 0x01200604 for its spinlocks, and version
words whose top half is 0 or 0x000b. It reads SMEM item 12, a CDT whose
first block is the OEM BCT (project, SKU, revision, serial number);
the IFS2 ships `mmx2_oem_bct_128gb.bin` for units with a mis-flashed BCT
partition, and the machine takes that file as `bct=`. On the unit SBL
fills item 12 from the eMMC BCT partition (inferred from the boot script's
"Update BCT partition" message; which GPT name it is is UNVERIFIED). The
socinfo SoC id (109) and version (2.0) are UNVERIFIED.

## Findings along the way

- startup reads the inner 5 MB IFS at `ifs2`+0x1000 with one CMD18 through
  BAM pipe 0 (DML producer pipe 0, consumer pipe 1), then polls SDCC status
  for DATAEND|DATABLOCKEND and BAM P_IRQ_STTS for end of transfer.
- Secondary CPUs: SCM `SCM_SVC_BOOT/SCM_BOOT_ADDR` (id 0x401, cold-boot flags
  0x01/0x08/0x20), then SAW 0xAA at +0x14 and ACC APCS_CPU_PWR_CTL steps
  0x109, 0x101, 0x121, 0x20, 0x00, 0x80.
- Each later IFS chunk is a compressed (LZO) image behind a QNX startup
  header; `stored_size` at +0x24 is what ifsloader reads in one transfer
  (up to 26 MB here).
- The kernel's reboot callout arms the KPSS watchdog and spins; a silent
  reboot there was a kernel fault inside the UART debug callout.
- Full vs ULP startup: the CDT names GPIO 77 (active low) as the ULP strap;
  the model reads it high, so startup takes the full path, which polls the
  clock "done" bits at 0x00903420 (preset to all ones).
- With the MMU off, startup does unaligned data accesses that QEMU faults
  on (it treats untranslated data as Device memory). Krait has no
  Virtualization Extensions, so the CPU property `x-mmu-off-normal`, set
  for APQ8064, makes that data Normal memory.
- eMMC driver: `devb-sdmmc-rim-msmsdcc ... sdio idx=0` looks up a `sdio`
  device in the syspage hwinfo (items `location`, `irq`, `inputclk`,
  `drvr_dll`, `busattr`, `optstr`). The package's startup adds only four
  stale OMAP-style `uart` devices, so the driver reports "No sdmmc
  interfaces found". It also accepts the controller as options:
  `hc=sdcc` and repeated `addr=base:size` (SDCC 0x12400000, DML
  0x12400800, BAM 0x12402000) and `irq=` (136, 130). Without `hc=` a
  manual `addr=` fails with ENODEV ("SIM attach failure").
- The driver offers the card only 1.70-1.95 V (OCR bit 7): QEMU's eMMC
  reported 0x00ffff00 until it was given the JESD84 dual-voltage OCR
  0x00ff8080. It then waits for PROGDONE (status bit 23) after R1b
  commands that set PROGENA (command bit 11), e.g. CMD6 SWITCH.

## Interrupt cross-check

GIC ID = SPI + 32. Sources: the base-to-IRQ table in the firmware's
`devc-sermsm8x60`, the IFS2 boot scripts, the upstream Linux
`qcom-apq8064.dtsi`, and a public log from a running MHI2Q.

| Block | Firmware | Linux DTS | Public log | Model |
|---|---|---|---|---|
| GSBI3 UART 0x16240000 (ser2, IOC) | 182 | not listed | 182 | SPI 150 |
| GSBI4 UART 0x16340000 (ser1, console) | 184 | SPI 152 | 184 | SPI 152 |
| GSBI5 UART 0x16440000 | 186 | SPI 154, but at 0x1a240000 | - | SPI 154 |
| GSBI6 UART 0x16540000 | not listed | SPI 156 | - | SPI 156 |
| GSBI7 UART 0x16640000 | 190 | SPI 158 | - | SPI 158 |
| 0x12450000 (not a GSBI UART) | 225 | - | - | not modeled |
| SDC1 / its BAM | - | SPI 104 / 98 | - | SPI 104 / 98 |
| KPSS DGT, GPT0, GPT1 | - | PPI 1, 2, 3 | - | PPI 17, 18, 19 (GIC IDs) |
| USB EHCI 0x12500000, 0x12520000 | - | - | 132, 220 | not modeled |
| WLAN SDIO 0x121C0000 | - | - | 0x85 | SPI 101 (BAM SPI 95), empty slot |

Disagreement: Linux places GSBI5's UART at 0x1a240000 with SPI 154, while
the firmware has a port at 0x16440000 with GIC ID 186 (SPI 154). The model
follows the firmware.

The syspage read back from the guest (`pidin syspage=intrinfo|hwinfo`)
cannot confirm these: its hwinfo has only the four stale OMAP-style `uart`
devices (0x4806a000 and so on, IRQs 102-106), and its intrinfo describes
controllers, not devices. It does show the controller layout: the GIC with
283 vectors from 0; a 152-vector cascade at 0x800 off vector 0x30 (SPI 16,
the MSM TLMM summary interrupt, so GPIO n is vector 0x800 + n); and a
32-vector cascade at 0x1000 off vector 0x10e (SPI 238, source UNVERIFIED).
Its `diskpartition` entries mirror the GPT on the emulated eMMC, so they
say nothing about the real unit's layout. The table above stays based on
the firmware drivers and boot scripts.

## Open questions

1. Which eMMC partition SBL reads the BCT (SMEM item 12) from.
2. Interrupt numbers for the GSBI UARTs and the KPSS timers.
   `devc-sermsm8x60` and procnto need them.
3. RAM size (2 GiB assumed), CPU MIDR, BAM pipe count.
4. Real eMMC partition table: the package has no GPT (the bootloader blob
   holds no GPT header or UTF-16 partition names), so partition order and
   sizes are invented; contents of `startup_config`, `cust_info`, `CDT`.
5. Which other SCM calls the QNX drivers make (none seen yet).
6. Where the unit's `sdio` hwinfo device comes from: no `sdio` string is in
   mifs, eifs or the IFS2 startup image, and the startup's
   `optstr`/`drvr_dll` hwinfo helpers have no callers.

## Next step

Follow `/etc/boot/boot.sh` and the services from `/mnt/app` toward the
Screen server and the HMI (the GL forwarding work needs them), recheck the qcore crash, and read the syspage hwinfo back from the
guest.
