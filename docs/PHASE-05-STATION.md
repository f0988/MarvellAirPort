# Phase 5 — Station state machine

Scope of this document: the portable module that ties a connection together —
scan, AP selection, association, the WPA2 4-way handshake, key installation and
link-up — as a poll-driven state machine with no IOKit, DMA or register access.
Implemented in `include/marvell/mv_station.h`, `src/core/mv_station.c`; tested in
`tests/test_station.c` (35 cases, a scripted fake vtable).

## Why a separate module

The pieces below it already exist and are byte-tested: `mv_scan` parses scan
results into `mv_bss_t`, `mv_assoc` builds the ASSOCIATE command and masks the
capability bits, `mv_wpa` runs the supplicant side of the handshake, `mv_cmd`
installs key material. What was missing was the glue that knows *in which order*
those pieces may run and what to do when each of them fails. That glue is also
the part with the most failure modes, so it is the part that most needs to be
testable without a card: all side effects go through a vtable
(`mv_station_ops_t`) and all time comes from the caller
(`mv_station_tick(st, now_ms)`), so a test can move time and script errors.

The module depends on nothing below it that is host-specific. It never touches
`uint8_t *` command buffers, I/O or threads. The kext is expected to provide the
ops: issue the scan, send the ASSOCIATE command, transmit EAPOL frames, build and
issue `KEY_MATERIAL` commands, place the interface in the right link state, and
deauthenticate.

## States

```
                  connect() (PMK derived first)
   IDLE ─────────────────────────────────────► SCANNING
    ▲   ▲                                         │ scan_done(list)
    │   │                                         ▼
    │   │                                      SELECTING ──refused──┐
    │   │                                         │ a BSS chosen   │
    │   │                                         ▼                │
    │   │                                     ASSOCIATING ─────────┤
    │   │                                         │ assoc_result 0 │
    │   │                                         ▼                │
    │   │                                     HANDSHAKING ─────────┤
    │   │                                         │ M3 + keys     │
    │   │                                         ▼                │
    │   │                                      CONNECTED           │
    │   │                                         │                │
    │   └────────── disconnect() ───────────► DISCONNECTING ◄───────┘
    │                                               │ teardown
    │                                               ▼
    │                                              IDLE
    │
    │        fail (any state)     tick() at deadline
    │        ┌──────────────► BACKOFF ───────────────► SCANNING
    │        │                  │
    │        │                  └─ 6 failed attempts ─► FAILED
    └────────┴───────────────────────────────────────────┘
          connect() from FAILED starts a fresh budget
```

State names are exposed by `mv_station_state_name()`; `mv_station_reason_name()`
names the failure reason, and `mv_station_last_error()` returns a static string
for the last reason (e.g. `"no matching AP"`,
`"handshake failed (MIC or key data)"`, `"connected"`).

The transient `DISCONNECTING` state exists so the vtable can observe the
teardown ordering: link down first, then deauthenticate. It is never a resting
state.

## Inputs

| Call | Accepted in | Effect |
|---|---|---|
| `mv_station_init` | any | validate ops/MAC, zero the struct |
| `mv_station_connect` | any except it restarts the attempt | derive PMK, remember SSID/BSSID, start scan |
| `mv_station_scan_done` | `SCANNING` | select an AP, issue the association |
| `mv_station_assoc_result` | `ASSOCIATING` | start the handshake, or fail/retry |
| `mv_station_rx_eapol` | `HANDSHAKING` | feed `mv_wpa_rx`, install keys on `KEYS_READY` |
| `mv_station_tick` | any | enforce timeouts, fire the backoff retry |
| `mv_station_link_lost` | `HANDSHAKING`, `ASSOCIATING`, `CONNECTED` | fail/reconnect |
| `mv_station_disconnect` | any non-IDLE, non-DISCONNECTING | user-requested teardown, no retry |
| `mv_station_reset` | any | zero everything, keep the vtable and its context |

Events that do not belong to the current state are refused with `MV_ESTATE`
and counted (`stats.scan_late`, `assoc_late`, `eapol_ignored`,
`link_lost_ignored`). This is deliberate: a late scan or association completion
must not re-enter the machine, and an EAPOL frame arriving before the
association result is dropped rather than buffered, because the AP will
retransmit M1 when the 4-way handshake times out on its side.

## AP selection

`mv_station_scan_done()` runs a deterministic scan of the list. A candidate is
usable only if all of the following hold:

* the SSID matches the requested one exactly (empty SSID is refused outright —
  the driver is told what to join, it never guesses); the one exception is a
  hidden AP, which the scan reports with `ssid_len == 0`, and which is accepted
  only when the caller pinned its BSSID — the association still uses the
  requested SSID;
* if a BSSID was supplied, the BSSID matches it exactly (no fallback to another
  BSS: a pinned BSSID means the caller has a reason);
* the BSS is infrastructure (`bss_type == 0`), not IBSS;
* the channel is known (0 means the scan entry did not carry a channel);
* an RSN element is present — an AP without one is either open or WPA1-only,
  and both are refused with a specific reason (`OPEN_NETWORK`, `WPA1_ONLY`);
* the pairwise cipher list contains CCMP (TKIP-only and CCMP+TKIP are refused
  as `TKIP_ONLY`; anything else as `CIPHER_UNSUPPORTED`);
* the group cipher is CCMP (`GROUP_CIPHER`);
* the AKM list contains PSK. If it has only SAE it is `SAE_ONLY`; if it has
  802.1X it is `ENTERPRISE`; PSK-SHA256 without plain PSK is
  `AKM_UNSUPPORTED`; anything else is `AKM_UNSUPPORTED`;
* `MFPR` is not set (`MFP_REQUIRED`) — a station that has not implemented
  802.11w must not join a BSS that requires it;
* a supported-rates element (id 1) is present, or failing that an extended
  supported-rates element (id 50) (`NO_RATES`).

Among usable candidates the strongest RSSI wins; ties keep the first entry in
list order, so the result depends only on the scan list, not on the machine.
Refused candidates are skipped, and if nothing survives, the failure reason is
the refusal reason of the *strongest* refused candidate, which makes the error
message useful ("WPA3-only network") instead of always "no matching AP".

The selected entry is copied into the station: capability info (already masked
by `mv_assoc_params_t` semantics), listen interval (default 10, matching
`MWIFIEX_DEFAULT_LISTEN_INTERVAL` in the reference driver), beacon period
(falling back to 100 when the scan entry has none), rates, channel and the
`wpa2 = 1` flag. Two values are copied rather than invented: DTIM period is 0,
which is what the reference driver actually puts on the wire (`join.c` advances
the buffer past the field without ever assigning it, and the command buffer is
zeroed); and the key PN at install time is all zeroes ("no frame received
yet"), because no PN assignment exists anywhere in the reference driver — the
PN is wpa_supplicant's job in the vendor stack.

## Timers

All timeouts are in milliseconds and start when the state is entered:

| Timer | Value | Why |
|---|---|---|
| `MV_STATION_SCAN_TIMEOUT_MS` | 15000 | a full active scan across both bands takes seconds; 15 s covers a channel list the firmware scans serially and still catches a wedged scan |
| `MV_STATION_ASSOC_TIMEOUT_MS` | 15000 | the firmware reports the association result in the command response; 15 s covers a busy AP retrying auth/assoc and the command queue behind a scan |
| `MV_STATION_HANDSHAKE_TIMEOUT_MS` | 10000 | M1 usually arrives within a second; 10 s tolerates an AP that is slow to start the handshake after association, and is far longer than the AP's own retransmission interval |
| `MV_STATION_BACKOFF_INITIAL_MS` | 2000 | first retry two seconds after a failure, so a transient failure recovers quickly |
| `MV_STATION_BACKOFF_MAX_MS` | 60000 | caps the exponential growth when the AP is gone for minutes |
| `MV_STATION_MAX_RETRIES` | 6 | 2+4+8+16+32+60 s ≈ 2 minutes of trying before parking in `FAILED`, long enough for an AP reboot, short enough to surface a real configuration problem |

The backoff schedule is `min(initial << (n-1), max)`, i.e. 2, 4, 8, 16, 32,
60, 60… seconds. The retry counter resets to zero when the link comes up, and a
new `connect()` starts a fresh budget (it also tears down an in-flight attempt,
counted in `stats.restarts`), so the budget bounds the retries inside one
connection attempt. `disconnect()` clears it explicitly as well.

Deadlines are `uint32_t` and compared with a signed difference
(`(int32_t)(now - deadline) >= 0`), so the 49-day millisecond wrap does not
freeze a timer. All deadlines are absolute times from the caller's `now_ms`
op, which `mv_station_init` requires, so the machine never stamps a deadline
from a clock it does not own.

## Retry / failure policy

Any failure below `CONNECTED` funnels into one place:
`station_teardown()` (link down if up, deauthenticate if a BSS was chosen, reset
the WPA context), then if the retry budget is not exhausted the machine enters
`BACKOFF` with `deadline = now + backoff`, and `mv_station_tick()` at that
deadline starts a fresh scan. Once the budget is exhausted it enters `FAILED`
and stays there until `connect()` or `reset()`.

Failures that map to distinct reasons (all counted):

* scan/associate/EAPOL/key/link op returned an error → `SCAN_FAILED`,
  `ASSOC_FAILED`, `TX_FAILED`, `KEY_INSTALL_FAILED`, `LINK_FAILED`; the
  `stats.op_failures` counter increments;
* association status code non-zero → `ASSOC_REJECTED` (the command succeeded,
  the AP said no);
* timeout in scan/assoc/handshake → the matching `*_TIMEOUT` reason,
  `stats.timeouts++`;
* M3 with a bad MIC, an unexpected replay, or a malformed key frame when
  `mv_wpa_rx` reports an error → `HANDSHAKE_FAILED`, then teardown and backoff.
  This is the "do not get stuck" rule: a repeated MIC failure would otherwise
  sit in `HANDSHAKING` until the timer fires with no useful diagnostics;
* `set_link(true)` failure → `LINK_FAILED`. Link-up is never optimistic: the
  vtable's `set_link` is the last call and `CONNECTED` is only entered after it
  returned `MV_OK`.

## Handshake gating

`CONNECTED` is reached in exactly one place (`station_finish_link`):

1. `install_ptk()` with the PTK derived by `mv_wpa_rx` (16-byte CCMP key,
   all-zero PN, peer = the selected BSSID);
2. `install_gtk()` only when M3 carried a GTK (`gtk_valid`), key id from the
   KDE, all-zero PN;
3. `mv_wpa_complete()` — sends M4;
4. `set_link(true, ...)` — last, and only if steps 1–3 all returned `MV_OK`.

If any of those fail, the machine tears down and backs off instead of entering
`CONNECTED`, and the error is attributed to the failing step. A GTK-less M3 is
valid (some APs omit the GTK when nothing needs group traffic), so
`install_gtk` is skipped rather than failed, but the frame is still required to
have passed the MIC check.

The SNonce is generated through a `get_random` op the caller must supply. This
is the one op that is not a pure side effect, and it is not optional: the
portable core has no entropy source, and a predictable SNonce would make the
handshake breakable. Tests supply a fixed nonce; the kext must supply a CSPRNG.

## Diagnostics

`mv_station_stats_t` counts, per connection attempt and in total: scans,
scan completions and late scans, selections and refusals, association attempts,
successes, rejections, errors and late results, handshakes, EAPOL frames
received, M2 frames sent, ignored EAPOL, handshake errors, transmit failures,
key-install failures, link-up failures, links established, link losses (and
ignored ones), disconnects, timeouts, retries and overall failures.

Every state change logs at INFO (`station: A -> B`); failures log at WARN/ERROR
with the reason. The log line is the primary diagnostic on hardware, where the
counters are not visible.

## Reset

`mv_station_reset()` returns the structure to its post-`init` state. If the
machine was not already idle it tears down first — link down then
deauthenticate, exactly like `disconnect()` — so the AP is not left with a
half-open association; then the fields, counters, retry budget and retained
SSID/PMK/pin are zeroed. The vtable, its context and the `station_mac` are
kept, because they are configuration, not connection state.

## What is still unproven without hardware

* **Real AP timing.** The timeouts are chosen from first principles and the
  reference driver's behaviour; only a real scan/assoc/handshake against a
  retail AP can confirm that M1 reliably arrives inside 10 s and that the
  firmware reports association inside 15 s on a busy channel.
* **Firmware acceptance of the key material.** `install_ptk`/`install_gtk` map
  to `KEY_MATERIAL` commands whose exact PN/key-id encoding is byte-tested but
  never exercised against firmware; an all-zero PN at install time is the
  vendor behaviour, but whether this firmware version accepts it is unverified.
* **M1 retransmission window.** The machine relies on the AP retransmitting M1
  when our M2 was lost; the retry interval and the number of retries are the
  AP's policy, not ours, so the 10 s handshake timeout is a guess bounded by
  the AP's behaviour.
* **Deauth/link-loss events.** `mv_station_link_lost()` is driven by the
  firmware's event ring; the mapping from real firmware events (deauth,
  disassoc, link loss, beacon loss) to this call is implemented in the kext
  layer, not here, and has never been run against a card that actually roams
  away or is deauthenticated by the AP.
* **Reconnect after a real link loss.** The backoff schedule is validated with
  a fake clock; whether a real AP accepts a re-association two seconds later
  (and whether the firmware needs a full reset in between) is untested.
* **Regulatory/scan behaviour.** Selection assumes the scan list is complete
  and already filtered by the caller; passive-only channels, DFS and regulatory
  restrictions are the caller's problem.
* **Power save / listen interval.** The listen interval of 10 is copied from
  the reference driver; its interaction with the AP's DTIM schedule and the
  firmware's power-save mode is untested.

Until those are validated on a Surface Pro 6 with an 88W8897, the machine can
be exercised end-to-end against scripted frames (as the tests do), but "the
driver associates in the real world" remains an unproven claim.

## How this relates to the kext layer (status)

The kext layer (`src/kext/MarvellAirPort.cpp`) currently drives the handshake
inline from its interrupt and EAPOL paths instead of calling `mv_station_*`.
Those two paths must converge before a hardware run, because keeping the logic
in two places means two sets of retry and failure semantics that cannot both be
tested. Moving the kext onto this machine needs three plumbing pieces it does
not yet have:

1. A `get_random()` source for the SNonce — the portable core has no entropy,
   so `mv_station_ops_t.get_random` must be implemented with a kernel CSPRNG
   (`RandomNumber` / `IOCryptoRandomBuffer`); a predictable SNonce would defeat
   the handshake.
2. A single work-loop context for both the command gate and the interrupt path,
   since the machine installs keys from the RX path and must not re-enter the
   gate (the kext already has an `fInContext` guard for its inline path).
3. Event plumbing: `link_lost`/deauth/disassoc events dispatched from the
   event ring into `mv_station_link_lost()`.

Until then, this module is the tested definition of the connection logic and
the kext's inline path is the unverified duplicate. That duplication is a known
defect, not a design.
