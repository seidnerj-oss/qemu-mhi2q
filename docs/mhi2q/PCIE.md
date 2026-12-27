# MHI2Q PCIe link to the RCC (`-M mhi2q,rcc=on`)

`apq8064-pcie` (hw/misc/apq8064_pcie.c) models the APQ8064 DesignWare root
complex as the firmware's `pci-asic_AF.so` programs it. The MHI2 RCC endpoint
(hw/misc/mhi2_rcc_ep.c, TI 104c:b800, shared with `tegra30-pcie` on mhi2) is
the only device on its link. It is off by default. `rcc=on` maps DBI
0x1b500000, ELBI 0x1b502000, PARF 0x1b600000 and the AXI window
0x08000000-0x0fffffff, and wires the MSI controller to GIC SPI 238. Endpoint
MSI data n sets DBI MSI status bit n (write 1 to clear at
DBI+0x830+12*group).

qcom-scm (the TrustZone monitor stand-in) is at 0x7ff00000, because the
guest's configuration window is at 0x0ff00000.

## Running it

`rpm=on` is needed: without it the firmware never starts its PCIe driver.
`run.sh` passes extra arguments through:

```sh
tools/mhi2q/run.sh <qemu-system-arm> <out dir> -machine rpm=on,rcc=on
```

For the companion's services, add the `-chardev ...,id=rcceth` that
`tools/mhi2/rcc_peer.py` uses on mhi2 (framed Ethernet; the endpoint finds
the chardev by id), and prepare the media with `--emu-no-ooc-wait` instead of
`--emu-no-rcc`: that keeps persistence on the RCC, where the peer serves it.
`MHI2_CAR_CODING=<50 hex digits>` in the peer's environment sets the car
coding it serves; `CODING` in `emu_car_coding.py` is one that the HMI
accepts.

## What works

On boots with `rcc=on` the firmware enumerates the endpoint, sets up its DMA
window, publishes the rings and brings up the network interface; packets
leave through the TX ring and the guest acknowledges every MSI. The HMI also
came up over this path with the peer. `/net/rcc` (QNET) stays missing: there
is no QNET peer, and persistence does not need it.
