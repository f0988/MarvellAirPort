# MarvellAirPort

A native macOS Wi-Fi driver for the **Marvell Avastar 88W8897** (PCIe), written
for the Microsoft Surface Pro 6 and targeting **macOS Sequoia 15** on Intel
x86_64.

MarvellAirPort does not emulate Broadcom hardware, does not fake a PCI device
ID, and does not hand control of the Marvell radio to another vendor's driver.
It drives the 88W8897 directly: real PCIe bring-up, real firmware download,
real MLAN commands and events, and a native `IO80211` wireless interface.

> **Status: work in progress.** The portable driver core is implemented and
> covered by host tests. The macOS kext layer and on-hardware validation are
> not complete, and nothing in this repository has yet been run on a Surface
> Pro 6. Every "verified" statement below refers to code correctness against
> the reference sources and the test suite — never to hardware behaviour.

## Why this is hard, stated up front

`IO80211Controller`, `IO80211Interface`, `apple80211_*` and the AirPort ioctl
surface are **Apple private APIs**. They have no stable ABI, no documentation,
and no third-party support commitment. Any working driver in this space
(airportitlwm, AirportMtk, AirportBCM) depends on:

* loading a self-signed kext with SIP and AMFI relaxed,
* linking against `com.apple.iokit.IO80211FamilyLegacy` and matching its
  internal object layouts,
* tolerating breakage across macOS releases.

MarvellAirPort is honest about that: the private boundary is isolated in
`src/kext/`, every private symbol is marked, and the portable core underneath
(it, and the tests) have no Apple dependency at all. Section
[Limits](#limits-and-non-goals) lists what cannot be promised.

## Layout

```
include/marvell/     portable core headers (no Apple, no IOKit)
  mv_types.h         freestanding types, mv_status_t, endian accessors
  mv_log.h           level + sink based logging
  mv_mem.h           (via mv_types.h) freestanding mem/string helpers
  mv_pcie.h          8897 register map, doorbell bits, ring geometry, pointer math
  mv_bd.h            PFU/event descriptors, host ring bookkeeping
  mv_fw.h            firmware image block format and Wi-Fi payload extraction
  mv_fwdl.h          firmware download state machine + readiness handshake
  mv_mlan.h          MLAN framing (interface header, command header, sequence)
  mv_hw.h            hardware vtable the platform layer must implement
  mv_crypto.h        AES-128 (both directions), SHA-1, HMAC-SHA1, PBKDF2, WPA2 PRF, RFC 3394 unwrap
  mv_dev.h           command transport (doorbell, response, interrupt acknowledge)
  mv_evt.h           event ring
  mv_cmd.h           host command builders / response parsers
  mv_assoc.h         association command, deauthenticate, response parsing
  mv_bringup.h       the six-step firmware bring-up sequence
  mv_scan.h          scan response + IE + RSN parsing, channel/RSSI helpers
  mv_data.h          TX/RX descriptor rings
  mv_wpa.h           WPA2 4-way handshake and key derivation
  mv_station.h       connection state machine (scan -> select -> assoc -> keys -> link)
src/core/            portable implementation (host-testable)
src/crypto/          cipher implementations
src/kext/            macOS-specific layer (IOKit / IO80211) - in progress
tests/               host test suite, no framework, no external dependency
docs/                architecture, phase notes, protocol references
tools/               host-side utilities (firmware inspector, etc.)
```

## Build and test the portable core

Requirements: any C99 compiler, CMake ≥ 3.16. No macOS, no IOKit, no firmware.

```sh
cmake -S . -B build -G "Unix Makefiles"   # or "MinGW Makefiles" on Windows
cmake --build build
./build/mv_tests
```

On Windows with the MinGW toolchain used during development:

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
.\build\mv_tests.exe
```

The suite prints one line per test and a `N checks, M failures` summary; the
exit status is non-zero on any failure. It is also run under
`-fsanitize=address,undefined` with clang (see `docs/PHASE-01-ANALYSIS.md`).

The kext layer cannot be compiled off macOS, so `scripts/check-surface.py` runs
on any host and checks the four mistakes a compiler would otherwise be needed
to find: a core symbol the kext misspells, a call with the wrong argument count,
a log format string that disagrees with its arguments, and an Apple identifier
that no vendored header declares. It is not a compiler — it checks no types and
knows nothing about IOKit — and it says so; it is wired into CI and into
`scripts/build-kext.sh`.

```sh
python3 scripts/check-surface.py --self-test   # proves the checker still detects things
python3 scripts/check-surface.py
```

## What the tests actually prove

* **Descriptor and pointer arithmetic** — byte-exact PFU and event descriptor
  layouts, TX/RX/event pointer wrap and rollover behaviour, ring occupancy.
* **Firmware image parsing** — Wi-Fi-only and combo image block chains,
  truncation, overflow, unknown download commands.
* **Firmware download** — the full boot-helper handshake against a *simulated
  card* implementing the 8897 register protocol, including CRC-error retry,
  retry exhaustion, doorbell timeout and end-of-download detection.
* **MLAN framing** — interface header, command header, sequence packing and
  response validation.
* **Command transport** — the doorbell/response/interrupt handshake against a
  simulated CMDRSP buffer, including per-BSS sequence numbers, firmware error
  results, malformed responses, timeouts and a late interrupt.
* **Bring-up order** — the six commands the reference sends after the firmware
  is up, byte-checked field by field, plus abort-on-failure behaviour.
* **Scan parsing** — BSS descriptors as the firmware writes them (RSSI as a
  negated magnitude, band from the radio type, channel 0 preserved), IE walking,
  RSN and WPA element parsing, channel/frequency conversion.
* **Association** — the association request TLVs (including the CF-parameter
  quirk), the deauthenticate frame and the response body.
* **Data path** — descriptor rings in both directions, the shared pointer
  register (each side must preserve the peer's wrap bits), full/empty
  conditions, wrap-around, and malformed descriptors being recycled rather than
  wedging the ring.
* **WPA2** — PBKDF2 passphrase→PMK, the PTK derivation, a full 4-way handshake
  driven by synthetic M1/M2/M3 frames (MIC verification, replay detection, GTK
  unwrap, alternative KDE types, retransmission), and the failure paths.
* **Connection logic** — the station state machine against a scripted adapter:
  AP selection (strongest RSSI, explicit-BSSID override, refusal of open /
  WPA1-only / WPA3 / TKIP-only / enterprise / MFP-required APs), association
  retry with exponential backoff, scan/association/handshake timeouts, MIC
  failure, key-install failure, link loss and reconnect, and disconnect/reset
  from every state.
* **Diagnostics** — the log sink receives formatted lines, level filtering
  keeps errors and drops informational noise, an over-long message is truncated
  and still NUL-terminated, logging with no sink installed is silent, and every
  status code has a name (including an unknown one).
* **Crypto** — FIPS-197 known-answer AES vectors in both directions, RFC 3394
  unwrap vectors, SHA-1 and HMAC-SHA1 vectors, PRF consistency.

They do **not** prove anything about the physical card. That needs the hardware
sections below.

## Hardware

| | |
|---|---|
| Machine | Microsoft Surface Pro 6 |
| Radio | Marvell Avastar 88W8897, PCIe |
| PCI ID | `11ab:2b38` (read from the card; not spoofed) |
| Firmware | `pcie8897_uapsta.bin` (B0, chip rev `0x1200`) / `pcie8897_uapsta_a0.bin` (A0, `0x1100`) |
| BARs | BAR0 mapped but unused by the reference driver, BAR2 = register file |

The firmware image is **not** redistributed here. Place it at
`firmware/pcie8897_uapsta.bin`; its licence terms come from the vendor, and the
driver treats it as an opaque blob validated only structurally.

## Roadmap

| Phase | Content | State |
|---|---|---|
| 1 | Source and interface analysis | done (docs) |
| 2 | PCIe bring-up, firmware download | core done + simulated-card tests; kext glue written, never compiled |
| 3 | MLAN init (HW spec, MAC control, PS mode) | command transport, event ring and the six-step bring-up sequence done + tests |
| 4 | Scan and scan-result conversion | parser done + tests; ioctl wiring written in the kext layer, unverified |
| 5 | Association and WPA2 | association, 4-way handshake and the station state machine (scan → select → assoc → handshake → keys → link) done + tests; the kext layer now drives that machine instead of its own inline path, and has still never been compiled |
| 6 | Data path (TX/RX rings) | ring code done + 16 tests; never exercised against firmware |
| 7 | Native `IO80211` integration | kext layer written, **never compiled** (no SDK here); ring programming wired |
| 8 | System Settings / menu bar verification | not started — requires hardware |
| 9 | Sleep, wake, stability | not started |

## Building the kext (macOS only) and CI

`scripts/build-kext.sh` compiles the portable core with `-mkernel`, compiles
`src/kext/*.cpp` with `-fapple-kext`, links with `ld -r -kext`, and assembles
`build/kext/MarvellAirPort.kext`; `scripts/check-kext.sh` then lints the bundle
(`plutil -lint`, `file`, personality keys, required `OSBundleLibraries`, and a
check that no host libc symbol leaked into the binary). Both refuse to run off
Darwin. `.github/workflows/build.yml` runs the core suite on Linux (gcc and
clang+ASan/UBSan), a freestanding compile check of `src/core`/`src/crypto`, and
that kext build on a `macos-14` runner.

**None of the kext path has ever been executed**, here or in CI: there is no
Apple SDK in this environment, so "it compiles" is not a claim this repository
makes. `docs/HARDWARE-SETUP.md` is the runbook for the first real attempt, and
it lists the evidence each step must produce.

## Documentation

| Document | Content |
|---|---|
| `docs/ARCHITECTURE.md` | layers, module map, bring-up order, private-API policy |
| `docs/PHASE-01-ANALYSIS.md` | sources analysed, reference behaviours kept, version risk |
| `docs/PHASE-02-PCIE-FIRMWARE.md` | register map, firmware download, measured image structure |
| `docs/PHASE-03-MLAN.md` | framing, command transaction, bring-up sequence |
| `docs/PHASE-04-SCAN.md` | scan response format, IE/RSN parsing, result mapping |
| `docs/PHASE-05-ASSOCIATION.md` | association TLVs, the WPA2 handshake, what remains |
| `docs/PHASE-05-STATION.md` | the connection state machine, timers, backoff, kext relationship |
| `docs/PHASE-06-DATA-PATH.md` | the shared pointer register, TX/RX rings, divergences |
| `docs/PHASE-07-IO80211.md` | private IO80211 surface, ioctl set, interpretation risks |
| `docs/PHASE-08-SYSTEM-INTEGRATION.md` | acceptance evidence, failure-mode table |
| `docs/PHASE-09-SLEEP-WAKE.md` | sleep/wake strategies, test matrix, unknowns |
| `docs/HARDWARE-SETUP.md` | loading the kext on the Surface Pro 6, what to capture |
| `docs/GETTING-STARTED.zh-CN.md` | 简体中文上手教程：构建、测试、加载与取证 |
| `docs/ACCEPTANCE.md` | the eight acceptance criteria, what proves each one, and the traps |

## Limits and non-goals

* No Broadcom emulation, no device-ID spoofing, no pivoting through another
  vendor's driver.
* No faked APIs: private interfaces are declared exactly as found in Apple's
  headers, and anything inferred is labelled as such in the code and docs.
* No claim of full compatibility. If Apple's private Wi-Fi interface cannot be
  entered safely on a given macOS release, the documented fallback is a
  user-space helper plus a virtual interface — *not* a fake native Wi-Fi
  interface, and not a `utun`.
* Sleep/wake and stability behaviour are unknown until measured on hardware.

## Licence

Portions are derived from the Linux `mwifiex` driver (GPL-2.0) and from
itlwm's Apple-header transcriptions (GPL-2.0). The whole project is therefore
**GPL-2.0-or-later**; see `LICENSE` and `NOTICE`.
