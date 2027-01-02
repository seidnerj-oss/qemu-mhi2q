.. SPDX-License-Identifier: GPL-2.0-or-later

Hexagon machines
================

Choose a machine that matches the runtime environment for the program and
the Hexagon ISA it targets. Hexagon machines fall into two broad categories:
simulator-compatible machines and board-specific DSP subsystem machines.

Simulator-compatible machines
-----------------------------

Simulator-compatible machines support standalone SDK OS and QuRT programs
intended for the Hexagon simulator environment. They provide the common
Hexagon system facilities expected by those programs, including interrupt
and timer services, local memory, semihosting, and a configuration table
that describes the selected model's capabilities.

Select the model that matches the program's target ISA and threading
requirements. ``V66G_1024`` is the default when ``-M`` is omitted; ``sim``
selects the most modern simulator-style machine.

The virtual machine (``virt``)
------------------------------

``virt`` is a synthetic simulator-compatible board for operating systems and
bare-metal programs. QEMU supplies a device tree that describes the virtual
hardware available to the guest, including CPUs, interrupt controller,
console, virtio devices, and accelerator capabilities. See :doc:`boot` for
its boot protocol.

Board-specific CDSP and NSP machines
------------------------------------

Board-specific CDSP and NSP machines model the DSP subsystem of a named
SoC.

Firmware choices are listed in :doc:`cdsp`.

The modem DSP machine (``mdm9607-modem``)
-----------------------------------------

``mdm9607-modem`` models the Hexagon v55 modem DSP of the MDM9x07 family, with
three hardware threads. Only the interrupt controller, the timer, the tightly
coupled memory, the random number generator, the crypto engine, the NAND flash
and the bus to the power management chip are modeled. That chip is a PM8019
whose voltage converters measure fixed voltages and whose real-time clock counts
the seconds since the machine started; its other parts only store what is
written to them. Every other device address returns the last value written to
it, except that PLLs report that they have locked, clock generators finish their
updates and some clocks report whether they are on, and ``-d unimp`` lists the
accesses. Pass the guest as an ELF image with ``-kernel``. With ``-kernel``, the
machine also prepares the shared memory that a boot loader would leave behind: a
heap with its header, and the register that holds its address. The heap already
has the channel to the power management processor, because the guest waits for
it. Requests for regulators, clocks and bus bandwidth are acknowledged there but
change nothing; ``-d unimp`` lists the requests that get no answer.

The application processor of the chip is a machine of ``qemu-system-arm``. See
:doc:`/system/arm/mdm9607` for how to link the two. Without that, no other
processor is modeled.

The modem offers its services to the application processor on channels in shared
memory. To talk to them, name up to eight channels, separated by colons, and give
the machine a serial port for each, in the same order::

  $ qemu-system-hexagon -M mdm9607-modem,smd-channels=DS:IPCRTR \
      -kernel modem.elf -serial unix:at.sock,server=on,wait=off \
      -serial unix:router.sock,server=on,wait=off

The machine then opens the application processor's half of a channel when the
modem opens its own, and passes the data on unchanged. On a channel that carries
packets, such as the one of the IPC router, each packet has the 20-byte header
that it has in shared memory: its length as a little-endian 32-bit number, and 16
bytes that are not used. The modem finds all other channels closed.

The modem has a small processor of its own that controls the radio. Guests load
its program and wait until it runs. The machine does not emulate this processor
and does not run that program. It only answers as the program would: that it has
started, and that it has turned on or off what the guest asked for. No radio
command is carried out, and nothing reaches a radio chip.

The NAND flash is a drive::

  $ qemu-system-hexagon -M mdm9607-modem -kernel modem.elf \
      -drive if=mtd,format=raw,file=nand.bin

The image holds the chip as it is, page after page with the spare bytes: 4096
plus 256 bytes for a page, and 64 pages for a block. Its size gives the number
of blocks, and an erased chip is all 0xff. Parity bytes are written as zeros and
never checked. If one of the first 64 blocks holds a partition table, the
machine copies the newest one to shared memory, like the boot loader. Without a
drive there is no flash chip.

These values are assumptions, because no public document gives them. Guests
only check them against a limit or a list of values that they know:

- the exact revision of the core
- the entries marked "assumed" in the configuration table
  (``machine_cfg_v55_mdm9607.h.inc``)
- the setting of the modem's bus clock at start: the undivided 19.2 MHz crystal
- the size of the sequence memory of the DSP's power sequencer: 32 words
- the revision of the DMA engines of the flash controller and the crypto engine,
  with four execution environments, and the number of their pipes
- the ID of the flash chip
- the bit that interrupts the application processor for state bits (SMSM): the one
  between those for channels and for point-to-point signals
- the number with which the power switch of the satellite positioning block
  reports that it is on, and the bits with which a clock of that block is
  stopped and reports that it runs
- the status with which the DSP's coprocessor reports that it has power; the
  coprocessor itself is not modeled
- the meaning of one instruction that modem firmware runs and no public document
  describes: a write of a general register to a register of that coprocessor.
  The value is dropped, and ``-d unimp`` lists the instruction. Other
  instructions of the coprocessor are not known, and a guest stops there

These are ordinary values that guests can see:

- the inputs of the voltage converters: a battery of 3.7 V, and 25 degrees
  Celsius for the chip and all thermistors
- the real-time clock starts at 0, as if it had never been set
- the secret keys inside the crypto engine: all zeros
- the modem owns all channels of the PMIC arbiter, because no other processor
  is modeled
