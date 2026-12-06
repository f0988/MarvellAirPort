# Phase 6 — the data path

How Ethernet frames travel between macOS and the 88W8897, what the ring code
does, and precisely what the host test suite proves about it. Everything here
was read out of `_src/pcie.c` / `_src/pcie.h` (the Linux `mwifiex` sources
checked in for reference) and then pinned by tests; nothing was inferred from a
summary.

## Two registers, two owners, four fields

The 8897 has no separate TX/RX doorbells. Two registers carry all four pointers,
split into bit fields, and **each side of the link owns one field of each
register**:

| Register | Bits 16..26 | Bits 0..10 | Owner |
|---|---|---|---|
| `0xC05C` `WR_DATA_PTR_Q0_Q1` | host TX write pointer | host RX read pointer | host writes, firmware reads |
| `0xC08C` `RD_DATA_PTR_Q0_Q1` | firmware TX read pointer | firmware RX write pointer | firmware writes, host reads |

Consequence: writing a pointer means read-modify-write. The host publishes
`(own pointer) | (peer field read back from the same register)`; anything else
silently corrupts the ring the host is not currently thinking about. This is
the single most likely way to write a driver that "works" until traffic flows
both ways, and it is why `mv_data.c` never takes a raw register value from its
caller.

A live dump from the reference driver shows the split in practice:
`0xC05C = 0x041d0003` (TX index 0x1d = 29, RX index 3), `0xC08C = 0x041d0403`
(firmware TX index 29, RX index 0x403 = index 3 with rollover bit).

One deliberate correction against the task brief: the TX write pointer must be
OR'd with the **RX read** pointer from `0xC05C`, not with the RX write pointer
from `0xC08C`. The two low fields are different things, and the reference
(`pcie.c:1482-1485`) uses `0xC05C`.

## Initial pointer values differ per ring

| Ring | Initial host pointer | Where |
|---|---|---|
| TX write | `0` | `pcie.c:987` — unconditional; PFU mode never seeds the rollover bit |
| RX read | `1 << 10` | `pcie.c:1060-1061` |
| Event read | `1 << 7` | `pcie.c:1134`, `1180` |

The RX and event rings start with their rollover bit *set*, which is what makes
"empty" unambiguous against a firmware pointer of 0: empty means same index
**and** different rollover bit, so a plain `rd == wr` test either fires on an
empty ring or hangs on the first wrap.

This is easy to get backwards — the first draft of this repository asserted a
TX pointer that started with the rollover bit set, justified by an incorrect
comment in `mv_pcie.h`. It was wrong, and the fix is recorded here because the
comment outlived the code it described: `MV_TX_PTR_INIT` is now `0`, with
`MV_RX_PTR_INIT` and `MV_EVT_PTR_INIT` naming the two rings that really do start
with the bit set.

## Transmitting a frame (`mv_tx_send_frame`)

1. Refuse the frame when `len + 4 > 1700`, when the ring is full, or when the
   buffer argument is NULL — counted, not silently dropped.
2. Write the 4-byte interface header: total length (`len + 4`, header included)
   and type `MV_TYPE_DATA`.
3. Fill the PFU descriptor: physical address of the frame buffer, flags
   `FIRST_DESC | LAST_DESC` (0x3), offset 0, `len = frag_len = total`.
4. Advance the write pointer with the rollover arithmetic, then publish it with
   the peer's RX bits.
5. Read PCI config offset `0x00` (`PCI_VENDOR_ID`) — the ASPM workaround the
   reference performs after every write-pointer update (`pcie.c:1487-1492`).
   The read's *value* is irrelevant; its *existence* is the workaround. A host
   that cannot do config reads is not built for this card, but the ring code
   treats a failed read as non-fatal (the descriptor is already visible) and
   counts an error instead of refusing to send.
6. Ring the doorbell `MV_CPU_INTR_DNLD_RDY` (0x02) in `0xC18`.

A full ring returns `MV_EAGAIN` **after** still ringing the doorbell, matching
the reference's `-EBUSY` branch (`pcie.c:1509-1516`): the firmware may have
completed frames that the host has not yet reclaimed, and the doorbell gives it
a chance to run.

## Reclaiming TX descriptors (`mv_tx_ring_complete`)

Reads `0xC08C` for the firmware's TX read pointer, then walks from the host's
read pointer while `(index, rollover)` differ, zeroing each descriptor as it is
reclaimed so a stale physical address can never be read back by firmware, and
advancing the host read pointer with the same rollover arithmetic. The loop is
capped at the ring size so a bogus firmware pointer cannot spin forever.

## Receiving (`mv_rx_next`)

Buffers are 4096 bytes, descriptors carry `SOP | EOP` with offset 0
(`pcie.c:804-812`). A slot is pending when the firmware's write pointer differs
in index, or matches in index but also matches in rollover (the lap case).

Validation, in order: total length at least 4 (a header-only frame is not a
frame), type must be `MV_TYPE_DATA`, total must not exceed the descriptor's
recorded length, and the descriptor length must be inside `[4, 4096]`. Any
failure recycles the descriptor, advances and republishes the read pointer,
counts an error and returns `MV_EBADMSG` — a malformed slot can therefore never
wedge the ring, which is the failure mode that matters on real hardware because
the ring would otherwise stop consuming forever.

A returned frame excludes the 4-byte interface header, and its bytes stay valid
until `mv_rx_ring_release()`, which is idempotent and republishes the host read
pointer with the TX bits taken from `0xC05C`.

## Single queue

The 8897 PCIe data path is single-queue. Port numbers in the reference exist
only for USB/SDIO aggregation (`init.c:77`, `11n_aggr.c:244`); the PFU
descriptor has no port field and no data-port register is written. The API
therefore stays single-queue rather than growing an argument that would be
ignored.

## What the tests prove, and what they do not

`tests/test_data.c` drives the rings against a simulated firmware that owns
`0xC08C` and shares the descriptor/buffer memory: 16 cases covering initial
values, one frame, a full ring, a missing `pci_read32` op, oversize frames,
completion of zero/one/32 descriptors, wrap-around on both rings, empty rings,
and five malformed RX slots. Each case asserts the register writes, not just
the return code.

They cannot prove the firmware agrees. Specifically unproven: whether the
firmware tolerates a doorbell per frame instead of the reference's possible
batching, whether it needs the ASPM read on this exact chip revision, whether
the 4096-byte RX buffers and 32-descriptor rings are enough under load, and
whether real frames survive the `inputPacket` handoff in the kext layer. Those
need the hardware.

## Divergences from the reference, all deliberate

* The initial TX write pointer is *published* during ring init; the reference
  only stores it in RAM and first writes the register from `send_data`.
* A failed PCI config read is counted, not fatal.
* The completion loop is bounded by the ring size.
* Every frame rings the doorbell (no `next_pkt_len` batching hint exists in
  this API).
* RX also rejects frames longer than the descriptor length, not just longer
  than the buffer.
* RX recycles its buffers instead of replacing them per slot.
