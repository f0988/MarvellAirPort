# Getting this kext onto the Surface Pro 6 (procedural, untested)

**Status: none of this has been executed.** This machine runs Windows; there is
no Apple SDK, no Provisioning Profile and no macOS install available, so every
step below is written from the macOS 15 / OpenCore facts it depends on and is
marked with what must be confirmed on the real machine. It is a runbook for the
hardware phase, not evidence that the hardware phase happened.

The target is a Surface Pro 6 with macOS Sequoia 15.x installed through
OpenCore/OCLP (there is no other supported way to run macOS 15 on this
machine), the Marvell 88W8897 at `11ab:2b38`, and a self-signed kext.

## 0. What must be true before starting

* A working macOS 15 install on the Surface Pro 6, with OpenCore in use (the
  boot picker appears and `nvram -p` shows OpenCore variables).
* Knowledge of how to edit `config.plist` **and a USB stick with a known-good
  copy of it**, because a bad kext entry prevents boot.
* The firmware blob `pcie8897_uapsta.bin` (B0, chip rev `0x1200`) — or
  `pcie8897_uapsta_a0.bin` for rev `0x1100` — placed at
  `firmware/pcie8897_uapsta.bin` in the source tree before building. The
  revision is readable from config space: write `0x80C00000` to register
  `0xC58` and read it back (see `firmware/README.md`).

## 1. Relax AMFI and SIP — required, not optional

`IO80211Controller` is a private class. A kext linking against it will not load
with AMFI enforcing and SIP full:

* `boot-args` must include `amfi_get_out_of_my_way=1` (OCLP does this on
  non-Apple hardware already — **confirm with `nvram boot-args`**).
* `csr-active-config` must have SIP reduced enough to allow unsigned kexts
  (`EF0F0000` is the OCLP default; **confirm with `csrutil status`**).

Without these, the failure is a load refusal, not a crash — check `log show`
for the rejection before blaming the driver.

## 2. Build

On the Mac:

```sh
bash scripts/build-kext.sh          # compiles and links build/kext/MarvellAirPort.kext
bash scripts/check-kext.sh          # plist, symbol and identity checks
```

The script requires Xcode command line tools (`xcode-select -p`), rejects a
non-Darwin host, and fails loudly if `src/kext/Info.plist` is missing. **It has
never been run: everything it does is inferred from the documented behaviour of
`clang -mkernel`, `-fapple-kext` and `ld -r -kext`.** Expect to fix compiler
flags on the first run; report what broke rather than editing the checks away.

Ad-hoc sign the result so the kernel accepts it:

```sh
codesign --force --deep --sign - build/kext/MarvellAirPort.kext
```

## 3. Load

Preferably inject through OpenCore (`Kernel → Add` with the `.kext` copied into
`EFI/OC/Kexts`), so it survives reboots and the boot is reproducible. To iterate
without rebooting:

```sh
sudo kmutil load -p build/kext/MarvellAirPort.kext    # confirm: does 15.x accept -p here?
sudo kmutil showloaded | grep -i marvell
```

If `kmutil` refuses, the message is the diagnosis (unsigned, wrong identifier,
unsatisfied `OSBundleLibraries`). Do not work around it by disabling a check
that the kernel needs.

Unload with `sudo kmutil unload -b org.marvellw8897.MarvellAirPort` (the
identifier in `src/kext/Info.plist`) — **confirm it with
`plutil -extract CFBundleIdentifier raw build/kext/MarvellAirPort.kext/Contents/Info.plist`**,
since unloading by bundle id is the only reliable way.

## 4. What to capture, in order

1. `kmutil showloaded | grep -i marvell` — did it load? (A loaded kext is not
   necessarily the binary on disk: `kmutil load -p` is a no-op for an already
   loaded kext, so if the bundle was replaced after boot the running code is the
   old one. Compare `stat -f%m` of the binary with `sysctl -n kern.boottime`.)
2. Live capture first:
   `log stream --style compact --level debug --predicate 'senderImagePath CONTAINS "MarvellAirPort" OR eventMessage CONTAINS "MarvellAirPort:"'`
   while you load/unload. On 15.x `log show` often renders a third-party kext's
   historical messages as `<compose failure [UUID]>`; that is an archive-decoding
   artifact, not silence from the driver. Read the stages from the live stream:
   no `probe:` line at all means the personality never matched; `probe: declined`
   means it matched and was refused; `probe: accepted` with no `start:` line
   means `start()` failed before its first log; `start: [N/7] ... failed` names
   the stage. Historical `log show` is useful only when it decodes.
   Fastest bypass if the archive is unreadable: `sudo dmesg | grep -i MarvellAirPort`
   reads the kernel ring buffer, which normally keeps the formatted text.
3. `ioreg -r -n MarvellAirPort -l` and `ioreg -p IOService -n IOPCIDevice` —
   did the personality attach, and to which device?
4. `networksetup -listallhardwareports`, `ifconfig -l` — is there an `enN`
   whose hardware port is Wi-Fi?
5. `airport -s` — real SSIDs/BSSID/RSSI, or the ioctl error from
   `docs/PHASE-07-IO80211.md` §5.1.
6. Screenshots of the network pane and the menu bar, for phase 8.

Save the raw output next to the phase report. A phase report that says "Wi-Fi
works" without these files is not a phase report.

## 5. Recovering from a bad load

If the machine panics on kext load, boot with the USB stick's config, remove the
entry, and capture the panic log (`/Library/Logs/DiagnosticReports/` or the
`panic` output from `nvram`). A panic in `start()` is almost always a bad BAR
mapping (no memory descriptor for BAR2, config register `0x18`) or a NULL work
loop — both are logged before use, including the memory ranges macOS assigned,
so the log should say which.

## 6. Things that will make this look "working" while it is not

* An `enN` created by something else, or a `utun` — the project's rules forbid
  either from counting as Wi-Fi.
* AirPort reporting a network list built from a cached or injected list.
* A join that "succeeds" without keys installed — the handshake must be visible
  in the log, with `KEY_MATERIAL` accepted for both PTK and GTK.
* DHCP succeeding over a different interface.

Each of those is a named failure in `docs/PHASE-08-SYSTEM-INTEGRATION.md`, not a
shorthand for progress.
