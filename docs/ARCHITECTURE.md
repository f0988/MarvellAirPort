# Architecture

MarvellAirPort is split along one hard line: everything that can be proven
without a Mac lives above it, everything Apple-specific lives below it.

```
┌──────────────────────────────────────────────────────────────────────┐
│  macOS surface (private)                                             │
│  IO80211Controller / IO80211Interface / apple80211 ioctls            │
│  src/kext/  — airport controller, interface, ioctl translation        │
└───────────────▲──────────────────────────────────────────────────────┘
                │ mv_dev / mv_scan / mv_mlan / mv_cmd   (portable)
┌───────────────┴──────────────────────────────────────────────────────┐
│  Driver core (portable C99, host-tested)                             │
│  firmware image parsing · download state machine · MLAN framing ·    │
│  command builders · scan/IE parsing · crypto (AES/SHA1/HMAC/PRF)      │
└───────────────▲──────────────────────────────────────────────────────┘
                │ mv_hw_ops vtable (reg_read/reg_write/dma_alloc/delay)
┌───────────────┴──────────────────────────────────────────────────────┐
│  Platform layer                                                      │
│  kext: IOPCIDevice + IOMemoryDescriptor + interrupt work loop        │
│  tests: simulated 8897 card (register protocol emulation)            │
└──────────────────────────────────────────────────────────────────────┘
```

## Why a vtable rather than direct IOKit calls

The only thing the driver does to the card is 32-bit register reads/writes,
DMA allocation, and delays. Those four operations are the entire hardware
interface (`include/marvell/mv_hw.h`). Pushing them behind a vtable buys two
things:

1. **The protocol logic is testable off-target.** `tests/test_fwdl.c` runs the
   real download state machine against a card simulator that implements the
   boot-helper register protocol — including CRC-error retries and a helper
   that stops acknowledging. That is the closest thing to hardware validation
   available without the hardware.
2. **The kext layer stays thin.** `src/kext/` only maps BAR2, implements
   `mv_hw_ops`, owns the interrupt, and translates Apple's ioctls. It contains
   no protocol knowledge, so a macOS-version regression is confined to one
   directory.

## Module map

| Module | Responsibility | Depends on |
|---|---|---|
| `mv_types.h` | types, `mv_status_t`, endian accessors, mem helpers | — |
| `mv_log.h` / `mv_log.c` | level + sink logging (no printf in the core) | `mv_types.h` |
| `mv_pcie.h` / `mv_pcie.c` | 8897 register map, doorbell/host-interrupt bits, ring pointer arithmetic | `mv_types.h` |
| `mv_bd.h` / `mv_bd.c` | PFU + event descriptor packing, ring occupancy | `mv_pcie.h` |
| `mv_fw.h` / `mv_fw.c` | firmware block chain, payload offset extraction | `mv_types.h` |
| `mv_fwdl.h` / `mv_fwdl.c` | download state machine, readiness handshake | `mv_fw.h`, `mv_hw.h` |
| `mv_mlan.h` / `mv_mlan.c` | interface header, command header, sequence, response checks | `mv_types.h` |
| `mv_crypto.h` / `mv_crypto.c` | AES-128 (encrypt + decrypt), SHA-1, HMAC-SHA1, PBKDF2-SHA1, WPA2 PRF, RFC 3394 unwrap | `mv_types.h` |
| `mv_scan.*` | scan response → BSS list, IE iteration, RSN parsing, channel/RSSI helpers | `mv_types.h` |
| `mv_cmd.*` | host command builders (init, scan, assoc, keys, PS mode, A-MSDU, ring publish), HW-spec parser | `mv_mlan.h` |
| `mv_dev.*` | command transport: doorbell, response buffer, interrupt acknowledge, per-BSS sequence | `mv_mlan.h`, `mv_pcie.h`, `mv_hw.h` |
| `mv_evt.*` | event ring: pending test, frame decode, acknowledge | `mv_pcie.h`, `mv_bd.h`, `mv_dev.h` |
| `mv_bringup.*` | the six-step firmware bring-up sequence, aborting on the first failure | `mv_cmd.h`, `mv_dev.h` |
| `mv_assoc.*` | association command (TLVs), deauthenticate, response body | `mv_cmd.h`, `mv_mlan.h` |
| `mv_data.*` | TX/RX descriptor rings, the shared pointer register, ASPM workaround | `mv_pcie.h`, `mv_bd.h`, `mv_hw.h` |
| `mv_wpa.*` | WPA2-PSK supplicant: PMK, PTK, M1/M3 handling, GTK unwrap | `mv_crypto.h` |
| `mv_hw.h` | hardware vtable | `mv_types.h` |
| `src/kext/` | IOPCIDevice, IO80211Controller, IO80211Interface, ioctl glue | IOKit, IO80211Family |

## Bring-up sequence (phase 2 and 3)

The order matters and is taken from mwifiex; each step's failure has a defined
outcome, never an implicit "continue anyway".

1. Enable memory/IO decoding and bus mastering on `IOPCIDevice`; map BAR2.
2. `mv_fw_download()`: mask host interrupts, extract the Wi-Fi payload from
   the firmware image, run the boot-helper handshake block by block.
3. `mv_fw_wait_ready()`: write the driver-ready cookie, poll the firmware
   status register.
4. MLAN commands: `FUNC_INIT`, `GET_HW_SPEC` (MAC address, capabilities),
   `PCIE_DESC_DETAILS`, `RECONFIGURE_TX_BUFF`, `PS_MODE_ENH`,
   `AMSDU_AGGR_CTRL`, and **`MAC_CONTROL` last** — it enables the RF and must
   not be sent earlier.
5. Prepare TX/RX/event descriptors, publish ring base addresses, enable host
   interrupts.
6. Only then does the interface go up and `apple80211` requests become valid.

## Data path (phase 6, design)

* TX: mbuf → linearised copy into a 4096-byte DMA buffer with 4 bytes of
  headroom for the interface header (`le16 len`, `le16 type=0`), one PFU
  descriptor per frame, write the TX write pointer, ring the doorbell, and
  read back `PCI_VENDOR_ID` (the ASPM workaround the reference driver needs).
* RX: firmware fills the ring; each interrupt drains descriptors, strips the
  interface header, and hands the frame to `IO80211Interface::inputPacket()`.
* EAPOL frames (ethertype `0x888e`) take the same path but are flagged so the
  supplicant sees them without WMM classification.

## Private-API boundary

Everything in `src/kext/` that touches Apple's Wi-Fi stack is marked with
`/* PRIVATE: ... */` and documented in `docs/PHASE-07-IO80211.md`, including
the exact header and line the declaration came from. The portable core neither
includes nor references any Apple header, which keeps the test suite buildable
on Linux, Windows and CI runners without an SDK.

## Failure policy

* Hardware operations return `mv_status_t`; nothing is silently ignored.
* A failed firmware download leaves the interface detached rather than
  half-initialised.
* Command timeouts are reported to the caller with `MV_ETIMEDOUT`, and the
  caller decides whether to reset the card.
