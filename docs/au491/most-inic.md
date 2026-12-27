# MOST INIC (OS81118) control model

`mostcoreapp` (stage2.2) runs the MOST NetServices stack in "mixed i2c, usb" mode: control
messages (MCM and INIC control, ICM) go over I2C, packet data (MDP) over the USB INIC driver.
Without a slave at I2C address 0x20 every transfer NACKs and the stack starts over every 3 s.

`hw/misc/os81118_inic.c` is an I2C slave at 0x20 on I2C1 (`/dev/i2c0`), wired in
`hw/arm/mhi2_au491.c`.

## Wire protocol

- One `DCMD_I2C_SEND` per host port message. Reads are plain `DCMD_I2C_RECV`s with no register
  byte: first 2 bytes (big-endian PML), then PML+2 bytes, which the host parses from byte 0.
  So the slave replays the head message from its first byte on every read, and consumes it
  only once a read covered all of it. PML 0 means "nothing queued".
- INT: `most_most_int`, GPIO Y5, active low. The host reads one message per falling edge, so after
  each read that leaves messages queued the model releases INT for 50 us and pulls it low again.
- Reset: `most_rst_in`, GPIO Z1 output, pulsed low 70 ms. The model clears its state on the
  rising edge.

## What is modeled

The model plays a lone node on an unlocked ring through the MNS init handshake:

| Host sends | Model replies |
|---|---|
| FIFO sync `00 03 02 18 C0` | status `00 03 02 1A 90` only (the host drops ICM until it has processed the sync status) |
| any data message on FIFO f | status `00 03 02 (f<<3 or 2) 04` (XMIT_SUCCESS; 0x20 would mean wrong target) |
| ICM INIC.EHCIState (0x300) Get/Set | Status with the stored state byte (0 Protected after reset) |
| first EHCIState request of a sync cycle while Protected | its Status, then 100 ms (guest time) later INIC.Version (0x200); Version again after 300 ms if the host has not sent its 0x303 SetGet |
| ICM 0x303 SetGet (the host sends it once it accepted Version) | Status echoing it, then ICM Status 0x40E, 0x407, 0x503, 0x502, 0x506, 0x50A, 0x50E, 0x30A (WatchdogMode, 500 ms) and the MCM NetBlock NodeAddress (0x003), GroupAddress (0x004) and RetryParameters (0x007) statuses; after a second unanswered Version the model sends an unsolicited 0x303 status and the same set |
| MCM NetBlock.NodeAddress (0x003) Set | MCM Status with the address |
| status `00 03 02 02 44` (MCM RX credit) | the next pending MCM status; MCM statuses leave one per credit because the host drops MCM while a credit is outstanding |
| any other ICM function | Status echoing the last data set for that function (empty if none) |

Protected makes the host reset its required-status mask, but later, in its MNS task, so anything
read in between is wiped; hence the delay and the 0x303 handshake. Send Protected once per sync
cycle. The host never requests the NetBlock statuses during init, so they are unsolicited. Once all required statuses are in,
the host sends EHCIState Set [02] (GoAttached); the Attached Status completes MNS init.

INIC.Version reports `08 11 10 10 04` / `11` / `00 90 00`, the second entry of the host's
supported-version table. The status payloads have the lengths
the host handlers read; their values are a plausible idle node, not a real INIC capture.

## Not modeled

- The MOST ring itself: no other nodes, no lock, no network events after init.
- MCM beyond the NetBlock statuses above, and MDP, which normally goes over USB (not modeled).
- Segmented messages, error statuses, flow control, the FPH bit 7 flag, and the real INIC's
  replies to most ICM functions. Unknown functions get an echo, which may not be what a real
  INIC sends.
- Firmware update and flash mode (`I2C_INIC_LLD_Enter_Flash_Mode`).

Trace events `os81118_inic_rx`, `os81118_inic_icm` (FktID, OpType, length),
`os81118_inic_msg` (direction tx = queued, rd = read by the host, rx = from the host; length;
first 32 bytes in hex) and `os81118_inic_reset` log the
exchange.

## Tests

`tests/qtest/mhi2-au491-test.c` `/arm/mhi2-au491/i2c1/inic` drives I2C1 in packet mode: idle INT
level, sync alone, a size read does not consume, Version 100 ms after Protected, the 0x303 handshake and
the required statuses, MCM credit pacing with a host NodeAddress Set, GoAttached, reset pulse on Z1,
the Version resend and unsolicited-0x303 fallback, and a sync cancelling a pending Version.

## Status

With this model the MOST stack finishes its initialization on a boot of
package 0379: the host reads every queued message, sends its SetGet once the
version is in, and goes on to EHCIState Set [02] (GoAttached). It logs one
initialization timeout at the start, before the first attach, and no I2C
failures.
