# Acceptance status against the project's own criteria

This page exists so that "does it work?" has one answer that cannot drift. Every
row below is a criterion from the project brief. A row is only **verified** when
the evidence was produced on the physical Surface Pro 6; everything else is
**not verified**, whatever the code looks like.

No row in the "verified" column is ticked today. This repository has never been
loaded on the target machine.

| # | Criterion | Code that would do it | Status | Evidence that would settle it |
|---|---|---|---|---|
| 1 | Driver loads | `src/kext/`, `Info.plist`, `scripts/build-kext.sh` | **not verified** — never compiled, let alone loaded | `kmutil showloaded \| grep -i marvell`, and `ioreg -p IOService -n MarvellAirPort` |
| 2 | macOS recognises a native Wi-Fi controller | `MarvellAirPort : IO80211Controller`; the interface object comes from `IO80211Controller::createInterface()` (no `IO80211Interface` subclass since the 15.x metaclass-symbol fix) | **not verified** | `ioreg -l -p IO80211Controller` lists the object; `networksetup -listallhardwareports` shows a Wi-Fi port |
| 3 | System Settings shows Wi-Fi | publication order in `docs/PHASE-07-IO80211.md` §3 | **not verified** | Wi-Fi pane appears with a working toggle, plus `log stream --predicate 'subsystem == "com.apple.wifi"'` showing the interface attached |
| 4 | Scans real networks | `mv_cmd_802_11_scan`, `mv_scan_parse_response`, `setSCAN_REQ`/`getSCAN_RESULT` | **not verified** | `airport -s` (or `wdutil scan`) lists SSIDs that a phone also sees, with plausible BSSIDs and RSSI |
| 5 | Connects to a WPA2 network | `mv_station_*`, `mv_wpa_*`, key-material builders | **not verified** | log sequence `scan → associate → wpa message 1 → install_ptk → install_gtk → link up` |
| 6 | Passes real traffic | `mv_data_*` rings, TX/RX path | **not verified** | `ping` to the gateway and a DHCP lease held for minutes, with `netstat -I enX` counters increasing in both directions |
| 7 | Disconnects and reconnects | station machine, `setDISASSOCIATE` | **not verified** | disconnect via the menu bar, then a reconnect without an unload/reload |
| 8 | Sleep/wake recovers | `setPowerState()` (data path only), `docs/PHASE-09-SLEEP-WAKE.md` | **not verified** — the radio is not power-managed at all; `PMinit()` is never called | sleep 60 s, wake, then a successful scan *and* a fresh association |

## What counts as proof, and what does not

A run can look successful while proving nothing. Each of these has been seen in
this problem space:

* **An interface exists after unload.** `enX` can survive a kext unload; a live
  interface is not evidence of a live driver. Check `kmutil showloaded` and the
  driver's own log line at the same second.
* **A network appears in a scan list.** A scan list can be served from a cache
  written by a previous boot, or by a location service. The evidence is a fresh
  `setSCAN_REQ` in the driver log followed by matching `SCAN_RESULT` reads.
* **"Connected" in the UI.** The menu bar shows the link state the driver
  publishes. Publishing it is not the same as being associated: the acceptance
  evidence is the driver's own EAPOL log plus `install_ptk`/`install_gtk`, then
  a successful ping.
* **DHCP succeeded.** A lease can arrive from a network the machine was already
  associated with on another interface. `ifconfig enX` must show the same BSSID
  the station machine logged, and the gateway must answer ARP.
* **No panic on unload.** A panic is obvious; a leaked DMA mapping that corrupts
  memory later is not. Unload/reload five times with a scan between each and
  check `kmutil showloaded` plus the memory statistics the driver logs.

## The honest summary

The portable core is implemented and tested against the reference sources (3321
host checks). The kext layer is written but has never been compiled, so criteria
1–8 are all open. The remaining work is not more code in the portable core; it
is the first compile on a macOS runner and then a hardware session following
`docs/HARDWARE-SETUP.md`, whose ordered evidence list is designed to make each
row above falsifiable.
