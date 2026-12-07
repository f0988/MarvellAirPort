# Phase 9 — sleep, wake and stability

Plan and design only. Nothing here has been executed on hardware; the code in
`src/kext/MarvellAirPort.cpp` currently has no `setPowerState` implementation
beyond what `IOService` requires, and the portable core has no sleep/wake path.
This document exists so the design decisions and the unknowns are written down
before anyone starts typing, and so the phase cannot later be "passed" by
ignoring it.

## Why this is hard on this card

The 8897 is a firmware-driven PCIe device with **no non-volatile state** the host
can rely on across a power transition. Everything the driver owns lives either
in registers (lost on D3) or in host memory the firmware reads by physical
address through descriptors (still valid, but the firmware has forgotten how to
find them unless the register file is restored).

The reference driver's approach, in summary:

* It never lets the firmware idle on its own. The host sends
  `PS_MODE_ENH` with an explicit bitmap; if station power save is on, the
  firmware can enter sleep and **expects the host to confirm** with a sleep
  cookie written to a scratch register. This driver deliberately sends
  `DIS_AUTO_PS` during bring-up (`mv_cmd_ps_mode_enh()` with bit 0 cleared),
  because the confirm path is not implemented and an unanswered sleep request
  would hang the command channel.
* For system sleep, the reference stops the rings, disables host interrupts and
  puts the device into D3. On resume it re-runs the register/ring programming
  it needs — it does not assume the firmware kept anything.
* A reset (FLR or a hung firmware) is a *different* path: the device is power
  cycled and the firmware is downloaded again.

## Design for this driver

Two strategies, chosen at runtime by what the hardware reports, because we
cannot test either here:

**Strategy A — resume without re-downloading firmware (preferred).**
On `setPowerState(kIOPMPowerStateOff)`:
1. Stop the TX path: refuse new frames, ring the doorbell once, drain
   completions with a bounded loop, then stop accepting.
2. Mask host interrupts (`MV_HOST_INTR_MASK` register) and disable the
   `IOInterruptEventSource`.
3. Cancel all `IOCommandGate` timeouts and outstanding command transactions.
4. Save the ring pointers, descriptor base addresses and the MAC/hw-spec.
5. `IOPCIDevice::setPowerState` to D3hot (the provider does this for us when our
   `setPowerState` returns success for the sleep state).

On `setPowerState(kIOPMPowerStateOn)`:
1. Ask the provider for D0, `setMemoryEnable(true)`, `setBusMasterEnable(true)`.
2. Re-check the device identity (`vendor-id`/`device-id` must still be
   `11ab:2b38`) **and** that config space answers again: after sleep a live
   `configRead16()` returning all-ones means the device did not come back, which
   is the case this check exists for. The identity itself never comes from that
   read (see `src/kext/README.md`, bring-up step 1).
3. **Read back the firmware readiness cookie.** If `0xC44` no longer reports
   `0xFEDCBA00`, the firmware did not survive: fall back to strategy B rather
   than pretending.
4. Restore the four pointer fields in `0xC05C`/`0xC08C` from the saved values,
   unmask interrupts, re-arm the interrupt source, restart the rings.
5. Reconnect: the association is almost certainly gone (the AP aged the client
   out). Mark the link down and let the station state machine reconnect with
   backoff — do *not* re-use the old key state.
6. Re-issue `PS_MODE_ENH(DIS_AUTO_PS)` if the firmware was re-downloaded.

**Strategy B — full re-initialise (fallback).** Tear down everything and run
the probe path again: reset the device (FLR, and if the platform requires it,
D3cold power cycle of the device and its upstream bridge), download the
firmware, run the six-step bring-up, program new rings, then reconnect. This is
slower (a firmware download is 2827 transfers) but it is the path the reference
uses after a reset, so it is the one with the most evidence behind it.

## Instrumentation this phase needs before it can pass

* A per-sleep-event record: timestamp, which strategy ran, how long each step
  took, whether the readiness cookie survived, whether the association was
  re-established and how many reconnect attempts it took.
* A wake-time sanity dump: `0xC05C`, `0xC08C`, `0xC44`, host interrupt mask,
  ring occupancy — logged once per wake so a stall can be diagnosed from a
  single log capture.
* Counters that survive (host memory): wakes, failed wakes, re-downloads,
  dropped frames during resume, reconnect attempts.

## Test matrix

| Test | Method | Pass criterion |
|---|---|---|
| Idle sleep | `pmset sleepnow`, wake after 30 s | interface back, link down then reconnected within the backoff window |
| Sleep under load | continuous `ping -i 0.2` during sleep request | no kernel panic, no stuck command gate, TX drops counted |
| 10 cycles | script 10 sleep/wake cycles | every cycle ends with traffic working; no leak in the DMA block accounting |
| Wireless off/on across sleep | `networksetup -setairportpower off` before sleep | radio stays off after wake until explicitly enabled |
| Sleep during handshake | request sleep immediately after join | no panic; on wake the join is retried from the start |
| Repeated rapid sleep/wake | 5 cycles with 2 s gaps | no double-free, no interrupt storm, no wedge |
| Battery/thermal idle | 30 min connected idle | no firmware watchdog reset, no ring stall |

Stability beyond sleep/wake: an overnight `ping -i 1` run against the gateway
with a 0.1 % loss budget, and a multi-hour download to catch TX completion
stalls. A hang after several hours is the classic symptom of a ring whose
completion path lost the firmware's pointer, and it is exactly what the
`mv_tx_ring_complete()` bounded loop and the RX recycle path were written to
survive.

## Explicit unknowns

1. Whether this device keeps its firmware across D3hot on the Surface Pro 6's
   PCIe root complex. The reference implies it does not trust it, which is why
   strategy B exists.
2. Whether the platform delivers a wake-capable interrupt for this card at all
   (WoWLAN is out of scope: no magic-packet or pattern configuration is
   implemented, and Apple's stack would have to request it).
3. Whether `IOService::setPowerState` ordering gives us the device in D0 before
   the interface is expected to be usable; the interface must therefore be
   marked down during the transition rather than left "up but dead".
4. Whether the firmware's watchdog resets the command channel after a long
   idle period, which would require the readiness check to run periodically,
   not only on wake.

None of these can be answered by reading code. Until they are, the roadmap keeps
phase 9 at "not started" and the README keeps saying that sleep/wake behaviour
is unknown.
