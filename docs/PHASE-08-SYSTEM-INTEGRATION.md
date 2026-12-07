# Phase 8 — native Wi-Fi integration and what "verified" will have to mean

This document is a **plan and a checklist, not a report**: nothing in it has been
observed on a Mac, because no Apple SDK, no signed kext and no test machine are
available in the environment where this repository is being written. Everything
below is either (a) what the code is supposed to do, keyed to the file that does
it, or (b) the exact evidence that would prove or disprove it on hardware. Until
that evidence exists, no claim of Wi-Fi support is made anywhere in this
repository.

## What has to be true for System Settings to show Wi-Fi

In order, and each step can fail on its own:

1. **The kext loads.** The bundle must link against
   `com.apple.iokit.IO80211FamilyLegacy` and resolve every private symbol at
   load time. A missing symbol is not a build error here (the link is `ld -r`
   with undefined symbols bound at load), so the first real test is
   `kmutil showloaded`.
2. **The personality matches the card.** `IOPCIPrimaryMatch = 0x2b3811ab` in
   `src/kext/Info.plist`, `IOProbeScore` high enough to beat nothing else, and
   `IONetworkRootType = airport` so the family treats it as a Wi-Fi controller.
3. **`start()` reaches interface attach.** Firmware download → six-step MLAN
   bring-up → ring programming → `attachInterface()`. If any step fails the
   driver detaches and logs; it must never attach an interface whose data path
   is not running, because that produces an `enN` that looks alive and drops
   every frame.
4. **airportd sees an AirPort interface.** It talks `SIOCGA80211`/`SIOCSA80211`
   to the ifnet's service. The ioctl argument convention is the single most
   likely integration bug (see `docs/PHASE-07-IO80211.md` §5.1) and its
   signature is either `"scan: N result(s)"` in the log or a
   `"is neither SIOCGA80211 nor SIOCSA80211"` error.
5. **The framework's scan cache gets populated.** macOS itself fetches
   `SCAN_RESULT` (the reader is `kernel_task`, not `airportd`), so the driver
   must have called `scanDone()` after the firmware's scan event.

## Evidence to capture on the machine (per step)

Each line is a command whose *actual output* — not a description of it — belongs
in the phase report.

| Step | Command | What proves it |
|---|---|---|
| Loaded | `kmutil showloaded \| grep -i marvell` | version and index, i.e. the kext is in the kernel |
| Attached | `ioreg -r -n MarvellAirPort -l` | the service exists under the PCI device, with our properties |
| Firmware | `log show --last 2m --predicate 'process == "kernel"' \| grep -i marvell` | download progress lines, readiness cookie, HW-spec MAC |
| Interface | `ifconfig -l`, `networksetup -listallhardwareports` | an `enN` reported as Wi-Fi/AirPort, not Ethernet |
| Scan | `airport -s` (or `wdutil info`) | SSIDs, BSSIDs, RSSI, channels — real ones |
| Join | `log stream --predicate 'subsystem == "com.apple.WiFiPolicy"'` while joining | association, key install, link up |
| DHCP | `ipconfig getpacket enN`, `networksetup -getinfo Wi-Fi` | a lease from the AP's DHCP server |
| Traffic | `ping -c 20 <gateway>`, `curl -sI https://example.com` | loss and latency, i.e. the data path really moves frames |
| Menu bar | screenshot of the Wi-Fi menu with the SSID connected | native UI, not a third-party app |
| Settings | screenshot of Network → Wi-Fi with the network listed | the native pane, not a helper |

A claim without the corresponding output is not a verification. In particular,
"the kext compiled" proves nothing about loading, and "an interface exists"
proves nothing about Wi-Fi (a virtual `utun` would satisfy that and is explicitly
not acceptable for this project).

## Screen-by-screen acceptance

1. **Driver loads** — `kmutil showloaded` lists it; no "failed to load" in the
   kernel log; `kextstat`-equivalent shows it as a dependency of nothing else.
2. **macOS recognizes native Wi-Fi** — the interface appears in
   `networksetup -listallhardwareports` with hardware port "Wi-Fi" and the
   MAC address the firmware reports via `GET_HW_SPEC`.
3. **Settings shows Wi-Fi** — the Wi-Fi pane lists networks. If the pane says
   "Wi-Fi: Not Configured" while `airport -s` works, the ioctl path to
   `airportd` is broken, not the radio.
4. **Scan** — at least ten distinct real networks with plausible RSSI. RSSI is
   reported as the negated magnitude the firmware supplies; a positive dBm or a
   constant -100 means the conversion is wrong.
5. **WPA2 join** — association response success, then a completed 4-way
   handshake in the log (M1/M2/M3/M4 with the MIC verified), then
   `KEY_MATERIAL` accepted for PTK and GTK.
6. **Internet** — DHCP lease, gateway ping, an HTTPS request.
7. **Disconnect and reconnect** — `networksetup -setairportpower off/on` and a
   join to a different SSID, twice, without unloading the kext.
8. **Sleep/wake** — see `docs/PHASE-09-SLEEP-WAKE.md`.

## Failure modes to expect, and what each one means

| Symptom | Most likely cause | Where to look |
|---|---|---|
| kext does not appear in `kmutil showloaded` | unresolved private symbol, wrong `OSBundleLibraries`, SIP/AMFI refusal | `log show` for "kext load" errors; `kmutil showloaded --list-only` |
| loads, no personality matched | `IOPCIPrimaryMatch`/`IOProbeScore`, or the card is not 11ab:2b38 | `ioreg -p IOService -n IOPCIDevice` |
| `probe: offered PCI ffff:ffff`, `probe: accepted`, then `start: refusing to drive ffff:ffff` | the live config-space read failed (D3cold, link down, or a protected config space) — not a wrong ID. Since 2026-12-07 the identity comes from the `vendor-id`/`device-id` properties (the same enumeration snapshot the personality matched); the live read only corroborates it | the `probe:`/`start:` lines in `log show`, plus `ioreg` for the properties |
| attaches, no interface | `createInterface`/`attachInterface` failed, or the family rejected the class | our own `start()` log lines |
| interface exists, Settings empty | `apple80211Request` convention or the scan cache never filled | `"is neither SIOCGA80211"` lines |
| scans, join fails at assoc | capability/rate TLVs, or the firmware rejected the channel | association status code in the log |
| assoc fine, no traffic | rings programmed but the pointer register clobbered, or EAPOL never classified | `0xC05C`/`0xC08C` dumps, handshake lines |
| traffic then stall | TX completion not reclaiming, or RX malformed-slot recycling | ring counters in the interface statistics |

## Honest position

Phases 1–7 produced code and host tests. Phase 8 is the first phase whose
acceptance cannot be met by anything in this environment, and the project's
rules forbid manufacturing the result: this document therefore contains targets
and evidence requirements, and the README's roadmap marks phase 8 "not started —
requires hardware". Any future claim in this repository about System Settings or
the menu bar must be accompanied by the artifacts listed above.
