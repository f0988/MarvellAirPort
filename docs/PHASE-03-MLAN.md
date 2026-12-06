# Phase 3 — MLAN command transport

Scope: a correct, testable host↔firmware command channel. Implemented in
`include/marvell/mv_mlan.h`, `include/marvell/mv_dev.h`, `src/core/mv_mlan.c`,
`src/core/mv_dev.c`; tested in `tests/test_mlan.c` and `tests/test_dev.c`.

## Framing

Two headers, both little-endian:

```
PCIe interface header (4 B)          firmware command header (8 B)
  le16 total_len   incl. this hdr      le16 command   id | RET_BIT on responses
  le16 type        CMD(1)/DATA(0)/EVENT(3)
                                       le16 size      cmd hdr + payload, hdr EXCLUDED
                                       le16 seq_num   bss_type:4 | bss_num:4 | seq:8
                                       le16 result    0 = success
```

The asymmetry between `total_len` (includes the 4-byte interface header) and
`size` (excludes it) is real and comes straight from the reference driver:
`mwifiex_pcie_send_cmd()` writes `skb->len` into the interface header with the
header already pushed (`pcie.c:1741`), while the builders write
`sizeof(struct host_cmd_ds_command) + payload` into `size` (`fw.h`). Getting
this wrong makes the firmware read the header as payload and reject the
command, so both fields are asserted in `tests/test_mlan.c` and again on the
wire in `tests/test_dev.c`.

## One transaction, step by step

`mv_dev_send()` implements exactly the reference sequence:

| # | Action | Register |
|---|---|---|
| 1 | clear any stale interrupt bits | `0xC30 ← ~status` for whatever was pending |
| 2 | publish response buffer | `0xCD0/0xCD4 ← rsp_paddr` |
| 3 | publish command buffer | `0xC10/0xC14 ← cmd_paddr` |
| 4 | publish command length | `0xC40 ← total` |
| 5 | ring the doorbell | `0xC18 ← 0x02` |
| 6 | wait for `HOST_INTR_CMD_DONE` | poll `0xC30`, bit `0x04` |
| 7 | read response length | `0xC40` |
| 8 | acknowledge | `0xC30 ← ~status` |
| 9 | release response buffer | `0xCD0/0xCD4 ← 0` |
| 10 | validate | `mv_cmd_response_check()` |

Notes that matter:

* **The command and response buffers are different buffers with different
  registers.** `cmd_addr` is SCRATCH_0/1 (`0xC10/0xC14`), `cmdrsp_addr` is
  SCRATCH_4/5 (`0xCD0/0xCD4`) for the 8897 (`pcie.c:61-75`). Conflating them
  silently corrupts every command.
* The response buffer address is zeroed after each response so the firmware
  cannot write into a buffer the host has handed to its upper layer.
* Stale interrupt state is cleared *before* ringing the doorbell; otherwise a
  late completion from the previous command is consumed as this one's.
* The status register is **write-0-to-clear**: the driver writes `~status`, so
  the pending bits receive `0` and are cleared while every other bit keeps its
  current value (`pcie.c:2428`). Treating it as write-1-to-clear — the obvious
  guess — acknowledges nothing, and the next command immediately "succeeds"
  against the stale completion. `tests/test_dev.c` models the clearing rule
  explicitly for this reason.
* One command is outstanding at a time — the firmware offers no queue — so
  serialisation is a property of the transport, not of the callers.

## Sequence numbers

`seq_num` is packed as `bss_type:4 | bss_num:4 | seq:8`, and each BSS keeps its
own 8-bit counter that wraps at 256 (`mv_dev_next_seq`). The firmware matches
responses by sequence and BSS; using one global counter works in practice
until two BSSes interleave, so the per-BSS table is deliberate and covered by
`dev_sequence_numbers`.

## Error mapping

| Condition | Result |
|---|---|
| doorbell never acknowledged within the timeout | `MV_ETIMEDOUT`, `stats.cmd_timeouts++` |
| response shorter than two headers, or longer than the buffer | `MV_EBADMSG`, `stats.bad_responses++` |
| `size` inconsistent with the received length | `MV_EBADMSG` |
| `RET_BIT` missing, or wrong command id | `MV_EBADMSG` |
| firmware `result != 0` | `MV_EIO`, `stats.fw_errors++` |
| command larger than the buffer or the 2048-byte MLAN limit | `MV_ENOSPC`, nothing sent |
| register access failure | the underlying `mv_status_t` |

Every branch is exercised: `tests/test_dev.c` runs a simulated card that
decodes the doorbell, reads the command through the address registers, writes
a response, publishes its length and raises the interrupt — and can be told to
stall, to answer with the wrong command id, or to answer with an error result.

## The bring-up sequence (mv_bringup)

`mwifiex_sta_init_cmd()` (`sta_cmd.c:2356-2470`) is the reference for the order
in which a freshly booted firmware is introduced to the host. Everything in it
that does not need radio or adapter state is implemented as `mv_bringup()`,
which stops at the first failing command and reports how many steps completed:

| # | Command | Wire size | Why here |
|---|---|---|---|
| 1 | `PCIE_DESC_DETAILS` (0x00fa) | 52 | The firmware must know the TX/RX/event ring and sleep-cookie addresses before it can acknowledge anything; mwifiex sends it before `FUNC_INIT` (`sta_cmd.c:2360-2370`). |
| 2 | `FUNC_INIT` (0x00a9) | 8 | Header only — no `HostCmd_DS_FUNC_INIT` type exists (`sta_cmd.c:2188-2193`). |
| 3 | `GET_HW_SPEC` (0x0003) | 71 | First response that carries state worth keeping: MAC, region, antenna count, firmware release, capability bitmap. |
| 4 | `RECONFIGURE_TX_BUFF` (0x00d9) | 16 | Tells the firmware how much TX buffering the host provides (`11n.c:202-227`). Skipped when the caller passes 0. |
| 5 | `802_11_PS_MODE_ENH` (0x00e4) | 12 | Power-save policy. |
| 6 | `MAC_CONTROL` (0x0028) | 12 | Filter `0x00010013` = `RX_ON \| TX_ON \| ETHERNETII_ENABLE \| DYNAMIC_BW_ENABLE`; the reference comment says this must be the last init command (`sta_cmd.c:2483-2488`), and the value is the station's `curr_pkt_filter` (`init.c:94-96`). |

Order and payloads are asserted by `tests/test_bringup.c` against a simulated
card that logs every command, so a reordering or a stray field fails the build
rather than producing a driver that silently never finishes bring-up.

**Power save is off by default.** mwifiex enables station power save at this
point (`sta_cmd.c:2440-2446`), and `mv_bringup()` can do the same
(`cfg.enable_sta_ps`), but enabling it makes the firmware sleep between
beacons and then requires the sleep-confirm path (below), which is not
implemented. Sending `DIS_AUTO_PS` is not a no-op: it cancels the firmware's
own default, which keeps the link awake while the driver is being brought up.

## What is still missing in this phase

* Command builders and response parsers for the radio commands (`mv_cmd.*`,
  `mv_assoc.*`) — delivered separately, wire formats cited per command.
* Sleep/wake handling of the sleep-confirm path (`0xC18 ← 0x04`, cookie
  `0xBEEFBEEF` written to a dedicated cookie buffer, `pcie.h:106`) — phase 9.
  `mv_bringup()` already publishes the cookie buffer address to the firmware;
  the host side of the handshake does not exist yet.
