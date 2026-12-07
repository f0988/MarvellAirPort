<!--
    SPDX-License-Identifier: GPL-2.0-or-later
-->

# MarvellAirPort (kext layer) — `src/kext`

The macOS-specific half of the driver: an `IO80211Controller` subclass that
brings up the Marvell 88W8897 (PCI `11ab:2b38`) and exposes it through
`IO80211FamilyLegacy`. Everything portable lives in `src/core` and is included
here with C linkage; this directory is the only place that touches IOKit.

**Read this before trusting anything below:** this layer was written against the
vendored headers in `include/Airport/` and `include/marvell/` on a machine with
no macOS SDK, no Mac and no 88W8897 card. It has **never been compiled**, let
alone loaded. Section [Status](#status-what-is-verified-and-what-is-not) is the
honest breakdown, section [Build](#build) is what a Mac has to run.

## Files

| File | Role |
| --- | --- |
| `MarvellAirPort.hpp/.cpp` | `IO80211Controller` subclass: IOService lifecycle, PCI bring-up, firmware download, ring publication, the six-step MLAN bring-up, interrupt dispatch, the `apple80211` ioctl surface, scan, association, the 4-way handshake |
| `MarvellAirPortLink.hpp/.cpp` | owns no IOKit class: borrows the interface the 802.11 family creates (`IO80211Controller::createInterface()`), mirrors SSID/BSSID/channel/RSSI/rates, injects RX, publishes link state |
| `mv_pci_hw.hpp/.cpp` | `mv_hw_ops_t` over the mapped BAR2 plus 32-bit physically-contiguous DMA buffers (`IOBufferMemoryDescriptor`) |
| `Info.plist` | personality: `IOPCIDevice` provider, `0x2b3811ab`, `IONetworkRootType airport` |
| `README.md` | this file |

Generated at build time (not in the repository):

| File | Role |
| --- | --- |
| `mv_fw_blob.c` | the firmware image as a byte array, linked strongly into the kext |

## Bring-up order (as implemented)

The order is fixed by `docs/ARCHITECTURE.md` and enforced by `start()`:

1. **PCI.** Validate the identity = `0x11ab`/`0x2b38` and read the revision
   **from the `vendor-id`/`device-id`/`revision-id` IORegistry properties**, not
   from a live config-space read: `IOPCIDevice::configRead16()` goes through
   `configAccess()` and returns all-ones when the device cannot be reached
   (D3cold, link down, protected config space), which says "this read failed",
   not "this is another card". The properties are the enumeration snapshot
   (`nub->savedConfig[]`) that `IOPCIPrimaryMatch` was compared against, so
   they cannot disagree with the personality that matched. The live read still
   runs, but only corroborates: a disagreeing all-ones value is logged
   (`start: config space reads …`) and does not fail the check. Then
   `open()` the provider, enable memory/IO decoding and bus mastering, ask the
   power domain for `kIOPMPowerOn` (and log whether config space answers
   afterwards), map **BAR2**.
2. **Firmware.** `mv_fw_download()` → `mv_fw_wait_ready()`
   (`src/core/mv_fwdl.c`; the download allocates its own DMA buffer through
   `mv_hw_dma_alloc`, so the kext's DMA callbacks are already live).
3. **Rings.** `initRings()` allocates the TX/RX/event descriptor rings (32/32/8
   × 20/20/12 bytes) and frame buffers (32 × 4096, 32 × 4096, 8 × 2048) from
   `mv_dma_block`s that already exist, and hands them to
   `mv_tx_ring_init()`/`mv_rx_ring_init()`/`mv_evt_ring_init()`. Only the core
   writes the ring pointers in `0xC05C`/`0xC08C`; this layer never touches those
   registers.
4. **MLAN.** `mlanBringup()` fills an `mv_bringup_cfg_t` with the ring base
   addresses and the sleep-cookie buffer and calls `mv_bringup()`, which runs
   exactly:

   | # | Command | What it establishes |
   | --- | --- | --- |
   | 1 | `PCIE_DESC_DETAILS` | ring base addresses + counts + sleep cookie |
   | 2 | `FUNC_INIT` | firmware tables, channel list |
   | 3 | `GET_HW_SPEC` | MAC address, antenna count, region code |
   | 4 | `RECONFIGURE_TX_BUFF` | per-frame TX buffer size (4096) |
   | 5 | `PS_MODE_ENH` | station power-save off |
   | 6 | `MAC_CONTROL` | **last**: RX on, TX on, Ethernet-II framing, dynamic bandwidth (`0x00010013`) |

   The kext logs each step boundary itself (`mv_bringup_step_name()`) so a
   failure names the command that failed as well as the count of completed
   steps.
5. **Station machine.** `initStation()` calls `mv_station_init()` with the MAC
   from `GET_HW_SPEC` and the op table, then the 250 ms tick timer is armed.
   A failure here fails `start()`: a kext whose connection state machine did
   not initialise would answer ioctls with a lie.
6. **Interface.** `IO80211Controller::start(provider)` creates, configures and
   attaches the interface; `attachInterface()` then publishes the link *down*.

Any failure before step 6 calls `teardown()` and returns `false`: the interface
is never published, nothing leaks, the failing stage is named in the kernel log.
Nothing "continues anyway".

## The data path, as wired

* **TX.** `outputPacket()` hands the mbuf to `gateOutputAction()` on the
  command gate, which linearises the chain into one DMA staging buffer and calls
  `mv_tx_send_frame()`. `kIOReturnOutputSuccess` only when the core accepted the
  frame; otherwise `kIOReturnOutputDropped`. The mbuf is never freed here
  (`requiresExplicitMBufRelease()` is `false`, so the stack owns it).
* **RX.** `HOST_INTR_UPLD_RDY` → `drainRx()` → `mv_rx_next()` →
  `IO80211Interface::inputPacket()` (via `MarvellAirPortLink::injectRxPacket()`), then
  `mv_rx_ring_release()`. Frames are dropped — counted, first one logged — when
  the interface is gone, the data path is disabled, or the link is not up.
* **TX completion.** `HOST_INTR_DNLD_DONE` → `mv_tx_ring_complete()`.
* **Events.** `HOST_INTR_EVENT_RDY` → `drainEvents()` → `mv_evt_ring_next()` →
  scan-complete (informational; the command response is the trusted source),
  link-loss/deauth, power-save chatter (debug only).
* **EAPOL.** A received frame with ethertype `0x888E` never reaches the network
  stack. `deliverRxFrame()` checks that the source address is the BSSID the
  station machine selected, then hands the frame to
  `mv_station_rx_eapol()`. Message 2 and message 4 go back out through the
  `send_eapol` op → `mv_tx_send_frame()`.
* **Connection state.** There is no second copy of it. Scanning, AP selection,
  association, the 4-way handshake, retries and backoff belong to
  `src/core/mv_station.c` (35 tests, `docs/PHASE-05-STATION.md`); this layer
  implements its nine operations and nothing else. `STATE` reports
  `mv_station_state_name()`'s state through `fStation.state`, so the ioctl and
  the machine cannot disagree.
* **Keys.** The passphrase arrives through `APPLE80211_IOC_CIPHER_KEY`
  (8..63 characters; a raw 64-hex PSK is refused with a log, because the PMK
  path in `mv_station` is PBKDF2-only). The PMK is derived by
  `mv_station_connect()`, the PTK/GTK come out of `mv_wpa_*` inside the
  machine, and `install_ptk`/`install_gtk` are the only code that talks to
  `mv_cmd_key_material_*()`. The link is published **up** only after both were
  acknowledged and the machine reports `CONNECTED`.

* **Re-entrancy.** The RX path sends frames (message 2 and message 4 of the
  handshake), and it runs on the work loop inside the interrupt delegate.
  `sendCommand()` therefore checks `fInContext`: on the work loop it calls
  `mv_dev_send()` directly, off it, it goes through `IOCommandGate::runAction()`.
  Calling `runAction()` from the work loop thread would wait for a gate that
  thread is already inside. The flag is set by `interruptAction()` and by
  `gateSendAction()` and restored afterwards, so nesting is safe. This is a
  design decision of this layer, not something any vendored header documents.

### The station state machine

`mv_station` is driven from a single place in this layer:

* **The op table** (`sStationOps`) is the whole seam: `scan`, `associate`,
  `send_eapol`, `install_ptk`, `install_gtk`, `set_link`, `disconnect`,
  `now_ms`, `get_random`. The field order is taken from
  `include/marvell/mv_station.h:219`; every op is a static member of
  `MarvellAirPort` whose `ctx` is the instance.
* **The tick** is an `IOTimerEventSource` on the same `IOWorkLoop`, period
  `MV_STATION_TICK_MS` (250 ms). Two reasons for that choice: the work loop
  serialises it against the command gate, so a tick cannot start in the middle
  of a command, and every op it triggers runs on the work-loop thread, where
  `sendCommand()`'s in-context path (`fInContext`) is valid. A
  `thread_call`/`IOSleep`-based timer would have needed its own locking and
  would have to hop contexts to issue commands.
* **The SNonce** comes from `read_random()`, the KXN entropy KPI — the kernel
  CSPRNG. The earlier version of this file mixed `mach_absolute_time()` with a
  counter, which is predictable and therefore wrong for WPA2; that code is
  gone. `read_random` is declared in `<kern/random.h>`, which is not part of
  the vendored tree, so the prototype is written out in `MarvellAirPort.cpp`
  and listed under "Not verified".
* **Scanning** has two callers: the `SCAN_REQ` ioctl and the machine's `scan`
  op. Both run the same channel loop and both write `fScanRsp` and the result
  cache, so `scanChannels()` refuses a second concurrent scan with a log
  instead of letting two loops interleave over one buffer.
* **What the ops cannot express** is reported, not worked around: only
  WPA2-PSK (the selector refuses open/WPA1/enterprise/SAE by design), only
  CCMP (16-byte keys), and no runtime `MAC_CONTROL`.

**One consequence worth knowing before reading the code:** `MAC_CONTROL` is sent
only inside `mv_bringup()`. There is therefore no supported way to power the MAC
down at runtime, so the `POWER` ioctl and `enable()`/`disable()` gate the *data
path* rather than the radio. A request to power the device "off" leaves the MAC
on and says so in the log; see
[`docs/PHASE-07-IO80211.md`](../../docs/PHASE-07-IO80211.md) §5.8.

## Build

### Option A — the scripts in `scripts/` (the authoritative route)

```sh
bash scripts/build-kext.sh   # on macOS only
bash scripts/check-kext.sh   # structural checks on the built bundle
```

`build-kext.sh` compiles `src/core/*.c` + `src/crypto/*.c` + `src/kext/*.c` +
`src/kext/*.cpp` with `clang -mkernel`, links them the way an Xcode
kernel-extension target links (`clang++ -nostdlib -Xlinker -kext -Xlinker
-export_dynamic … -lkmodc++ -lkmod -lcc_kext`, kernel symbols left undefined),
and copies + `plutil -lint`s the `Info.plist`. It refuses to run anywhere but
macOS ("a kernel extension can only be built on macOS"), which is why nothing in
this directory has been through a compiler here — see
[Status](#status-what-is-verified-and-what-is-not).

The link is not `ld -r`: a kext must be a finished `MH_KEXT_BUNDLE` that
exports `_kmod_info`, and `kmutil` rejects one without that symbol
(`KMErrorDomain 31`, "kexts must have a _kmod_info symbol"). `src/kext/kmod_info.c`
supplies it — Xcode's kext target generates the equivalent file — and takes its
version string from `Info.plist`'s `CFBundleVersion` through
`-DMV_KEXT_VERSION`, so the module version and the bundle version cannot
disagree. An IOKit driver still needs no module entry point: the kext is matched
through `IOKitPersonalities`, and `kmod_info`'s `_start`/`_stop` trampolines
reach the null `_realmain`/`_antimain` that this file defines.

Pass `--keep-going` to compile every translation unit even after a failure and
report all diagnostics in one run; CI always does this. `--verbose` prints the
compiler command for each file. Clang itself is given `-ferror-limit=0`, so a
single file is not cut off at the default 20 errors either.

The flags it uses that this layer depends on:

| Flag | Why it matters here |
| --- | --- |
| `-I include -I include/Airport` | vendored Apple declarations must win over any SDK copy |
| `-I …/Kernel.framework/Headers` | `IOCommandGate`, `IOService`, `IOPCIDevice` and the BSD KPI headers live in `Kernel.framework`; they are not in the user-space `IOKit.framework`. The script reads the path from `xcrun --show-sdk-path` and falls back to `/Library/Developer/KDKs` |
| `-Wno-inconsistent-missing-override -Wno-deprecated-declarations` | `Kernel.framework` is not override-clean and marks the IOKit networking family deprecated in favour of DriverKit; `-Werror` would otherwise reject Apple's own headers |
| `-D__IO80211_TARGET=__MAC_12_0` | selects the `apple80211_scan_result` layout and the `apple80211_capability_data` size: `asr_ie_data` is the inline `uint8_t[1024]` at 0x8c for 12.0+, and `capabilities[11]` below 14.0 |
| `-DKERNEL=1 -D__KERNEL__=1` | libkern/kernel headers |
| `-fapple-kext -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdinc++` | kernel C++: no EH, no RTTI, no guard variables, no STL |
| `-mkernel -mcmodel=kernel` | kernel code model |

If the deployment target is raised, `__IO80211_TARGET` must be raised with it —
the two must agree, because the header chooses field layout from it.

### Option B — `xcodebuild`

An `.xcodeproj` is not checked in (it cannot be created or tested here). The
settings that matter are `PRODUCT_MODULE_NAME=MarvellAirPort`,
`INFOPLIST_FILE=src/kext/Info.plist`, `GCC_ENABLE_CPP_EXCEPTIONS=NO`,
`GCC_ENABLE_CPP_RTTI=NO`, `GCC_PREPROCESSOR_DEFINITIONS=__IO80211_TARGET=__MAC_12_0`,
`ARCHS=x86_64`, `HEADER_SEARCH_PATHS=$(SRCROOT)/include $(SRCROOT)/include/Airport`,
and `OTHER_LDFLAGS=-nostdlib -Wl,-kext` (kexts do not link libc).

### Firmware blob

The firmware is **not** redistributed. Put the 8897 image at
`firmware/pcie8897_uapsta.bin` (B0/rev 0x1200) or `firmware/pcie8897_uapsta_a0.bin`
(A0/rev 0x1100), then generate the C file:

```sh
python3 - <<'PY'
src = 'firmware/pcie8897_uapsta.bin'
dst = 'src/kext/mv_fw_blob.c'
data = open(src, 'rb').read()
with open(dst, 'w') as f:
    f.write('/* generated from %s — SPDX-License-Identifier: GPL-2.0-or-later */\n' % src)
    f.write('#include <stdint.h>\n')
    f.write('const uint8_t mv_fw_8897_bin[] = {\n')
    for off in range(0, len(data), 16):
        f.write('    ' + ','.join('0x%02x' % b for b in data[off:off+16]) + ',\n')
    f.write('};\n')
    f.write('const uint32_t mv_fw_8897_bin_len = %d;\n' % len(data))
PY
```

`scripts/build-kext.sh` runs this step itself — it regenerates the blob whenever
the image is newer and stops with an error if neither exists — so the snippet
above is only for regenerating it by hand. The file is git-ignored because it
contains the vendor firmware bytes verbatim.

The two symbols are **strong** references. Declaring them `weak_import` so that
a build without the blob would still link looked harmless and was not: a kext
carrying weak references is refused when the kernel collection is built —
`KMErrorDomain Code=31 "Has weak references but does not test for them.  Test for
weak references with OSKextSymbolIsResolved()."` — because the collection linker
binds every undefined symbol at load time and cannot tell an optional import from
a required one. `scripts/check-kext.sh` fails a bundle that still has undefined
weak symbols, and `start()` logs if the linked image is empty.

## Checks that run without a compiler

`scripts/check-surface.py` (wired into `scripts/build-kext.sh` and CI) scans
this directory for the four mistakes that would otherwise wait for a macOS
runner to surface: a misspelled `mv_*` symbol, a core call with the wrong
argument count, a log format that disagrees with its arguments, and an
`IO80211*`/`apple80211*` identifier that no vendored header declares.
`--self-test` proves the checker still detects each class.  It does not check
types or the IOKit KPI, and it never substitutes for the first real compile.

## Private symbols this layer depends on

Every entry is a declaration that exists **only** in the vendored headers (or in
`Kernel.framework`), never in a public SDK header. Each use in the sources is
marked `/* PRIVATE: ... */`.

### From `com.apple.iokit.IO80211FamilyLegacy`

| Symbol | Used by | Vendored declaration |
| --- | --- | --- |
| `IO80211Controller` (abstract class) | `MarvellAirPort.cpp` | `include/Airport/IO80211Controller.h:76` |
| `IO80211Controller::init/free/start/stop` | lifecycle | same header |
| `IO80211Controller::createWorkLoop/getWorkLoop` | work loop | `:152-157` |
| `IO80211Controller::createInterface/configureInterface/attachInterface/detachInterface` | interface | `:156-163` |
| `IO80211Controller::getHardwareAddress/enable/disable/outputPacket` | data path | `:165-176` |
| `IO80211Controller::apple80211Request` (pure virtual) | ioctl | `:184` |
| `IO80211Controller::stopDMA/hardwareOutputQueueDepth/performCountryCodeOperation/enableFeature` (pure virtuals) | virtuals | `:189-195` |
| `IO80211Controller::useAppleRSNSupplicant` | supplicant | `:192` |
| `IO80211Controller::dataLinkLayerAttachComplete` | link up | `:194` |
| `IO80211Controller::requiresExplicitMBufRelease` | mbuf ownership | `:199` |
| `IO80211Interface` + `inputPacket/setLinkState/update*Property/setLinkQualityMetric/updateLinkStatus/updateLinkSpeed` | `MarvellAirPortLink.cpp` | `include/Airport/IO80211Interface.h` |
| `IOWorkLoop::workLoop()` (public; the family's `IO80211WorkLoop::workLoop()` is not exported on 15.8.3) | `createWorkLoop()` | `<IOKit/IOWorkLoop.h>` |
| `IO80211LinkState` (`kIO80211NetworkLinkUp/Down`) | link state | `apple80211_var.h:598` |
| `apple80211req`, `SIOCGA80211`, `SIOCSA80211`, `APPLE80211_IOC_*` | ioctl | `apple80211_ioctl.h` |
| `apple80211_*_data`, `apple80211_key`, `apple80211_scan_result`, `APPLE80211_CAP_*`, `APPLE80211_C_FLAG_*`, `APPLE80211_S_*`, `APPLE80211_AUTHTYPE_*`, `APPLE80211_CIPHER_*`, `APPLE80211_KEY_BUFF_LEN`, `APPLE80211_VERSION` | ioctl + scan + keys | `apple80211_ioctl.h`, `apple80211_var.h` |

### From `com.apple.iokit.IONetworkingFamily`

`IOEthernetController`, `IONetworkController`, `IONetworkInterface`,
`IOEthernetAddress`, `mbuf_t`, `kIOReturnOutputSuccess`,
`kIOReturnOutputDropped`. `IO80211Controller` derives from
`IOEthernetController`, so the family must be a declared dependency or the
personality matches and the class lookup fails at load time.

### From `com.apple.iokit.IOPCIFamily`

`IOPCIDevice`, `configRead8/16/32`, `setMemoryEnable`, `setIOEnable`,
`setBusMasterEnable`, `getDeviceMemoryWithIndex`, `kIOPCIConfigVendorID`,
`kIOPCIConfigDeviceID`, `kIOPCIConfigRevisionID`.

### From `com.apple.kpi.*`

`IOService::open/close/getParentEntry/requestPowerDomainState/registerService`,
`gIOPowerPlane`, `IOPMLowestState`, `kIOPMPowerOn`, `kIOPMAckImplied`;
`OSObject`/`OSDictionary`/`OSDynamicCast`/`OSDefineMetaClassAndStructors`;
`IOCommandGate`, `IOInterruptEventSource`, `IOWorkLoop`; `IOLog`, `IOSleep`,
`IODelay`; `IOBufferMemoryDescriptor`, `IOMemoryMap`,
`IOMemoryDescriptor::createMappingInTask`, `kernel_task`, `kIOMapAnywhere`,
`kIODirectionInOut`, `kIOMemoryPhysicallyContiguous`, `kIOMemoryMapperNone`;
`mbuf_get`, `mbuf_copyback`, `mbuf_data`, `mbuf_len`, `mbuf_next`,
`MBUF_DONTWAIT`, `MBUF_TYPE_DATA` (`<sys/kpi_mbuf.h>`); `mach_absolute_time()`,
`absolutetime_to_nanoseconds()` (`<kern/clock.h>`); `IOTimerEventSource`
(`timerEventSource`, `setTimeout`, `cancelTimeout`) and `IOWorkLoop::
addEventSource`/`removeEventSource`.

`read_random(void *, unsigned int)` is the one KPI whose header
(`<kern/random.h>`) is not vendored **and** which is not otherwise pulled in by
the IOKit headers this layer includes, so `MarvellAirPort.cpp` declares the
prototype itself, with a `PRIVATE:` comment. It is the SNonce source; see
"The station state machine" above. A Mac build must confirm the declaration
against the SDK (it is `void read_random(void *, u_int)` in `kern/random.h`;
both C prototypes are ABI-compatible, but the compiler will warn if they
disagree).

### Not present in any vendored header

| Symbol / key | Where | Why it is still there |
| --- | --- | --- |
| `IOService::registerWithPolicyMaker(IOService *)` | `MarvellAirPort::registerWithPolicyMaker` | asked for by the integration brief; **no vendored header declares it** and this driver never calls `PMinit()`, so the method is unreachable. It is a plain non-virtual method returning `kIOReturnUnsupported`. |
| `IONetworkRootType = airport` | `Info.plist` | a plist convention, not a C++ symbol; nothing in `include/Airport/` documents it. A Mac build must confirm `IO80211FamilyLegacy` keys off it on 15.x. |
| `MV_PCI_DEVICE_8897 0x2b38` | `MarvellAirPort.cpp` | no vendored header defines a device-ID constant (`mv_pcie.h` has only `MV_PCI_VENDOR_MARVELL`); the value matches `Info.plist` and the brief. |
| `MV_ACT_MAC_ETHERNETII_ENABLE` | **used** (0x10, sent by `mv_bringup()`) | The first pass of this layer reported that `src/core/mv_bringup.c` sent `RX_ON\|TX_ON` only, which would have left the firmware in 802.11 framing. That was correct and has been fixed: the step now sends `0x00010013` = `DYNAMIC_BW \| RX_ON \| TX_ON \| ETHERNETII_ENABLE`, matching the reference station filter (`_src/init.c:94-96`, `_src/sta_cmd.c:2483-2488`), and `tests/test_bringup.c` asserts that exact value. |

## SIP, AMFI and signing

A kext only loads if the platform lets it. On macOS 15 (Intel, x86_64) the
minimum for a locally built development kext is:

1. **Signed** with a certificate the platform trusts. For distribution: an Apple
   Developer ID Application certificate plus notarization; ad-hoc signing works
   only with SIP reduced.
2. **Installed outside the sealed system volume**, i.e. in
   `/Library/Extensions/`.
3. **User consent**: on macOS 11+ loading a third-party kext needs approval:
   `sudo spctl kext-consent add <TEAMID>` (Team ID must match the signing
   identity), then a reboot and approval in System Settings → Privacy & Security.
4. **Startup Security Policy**: on Intel Macs with a T2 (or Apple silicon) a
   Developer ID kext still requires "Reduced Security". This driver targets a
   non-T2 Intel Mac, where `csrutil` is the only switch.
5. **Notarization** is required for distribution, not for local development.

```sh
sudo cp -R MarvellAirPort.kext /Library/Extensions/
sudo chown -R root:wheel /Library/Extensions/MarvellAirPort.kext
sudo kmutil load -p /Library/Extensions/MarvellAirPort.kext   # macOS 11+
# older: sudo kextutil -v /Library/Extensions/MarvellAirPort.kext
```

For a throwaway development machine the usual shortcut is
`csrutil enable --without kext` (or `csrutil disable`) from Recovery — that
lowers security system-wide and is not a distribution path.

**Kernel panics are expected during bring-up.** This driver writes PCIe
registers and programs DMA addresses; a wrong offset or a stale descriptor can
take the machine down before anything is logged. Boot with `keepsyms=1
debug=0x144` (or attach over `kdp`) before loading it.

**One thing this build cannot do:** `kextutil -n`-style dependency checks. If an
`OSBundleLibraries` identifier is wrong for 15.x (for example if
`com.apple.iokit.IO80211FamilyLegacy` was renamed), the load fails with "can't
resolve library" and the fix is the identifier, not the code.

## Status: what is verified and what is not

### Verified here (mechanically)

* `scripts/build-kext.sh` and `scripts/check-kext.sh` exist, and the former
  refuses to run off-Darwin — so **no file in this directory has been compiled**.
  What could be run here (`cmake --build build`) built every `src/core` object and
  then stopped in the archiver with `ranlib.exe: libmvcore.a: No such file or
  directory`, an environment problem in the MinGW toolchain, not a source error.
  Useful signal: every core header and prototype this layer calls does compile.
* Every `src/core` function and type used here was read from its header:
  `mv_station_init/connect/scan_done/assoc_result/rx_eapol/tick/link_lost/
  disconnect/reset` + `mv_station_ops_t`/`mv_station_cfg_t`/`mv_station_t`/
  `mv_station_state_t`/`mv_station_reason_t`/`mv_station_state_name`/
  `mv_station_reason_name`/`mv_station_last_error`,
  `mv_bringup`/`mv_bringup_cfg_t`/`mv_bringup_result_t`/`mv_bringup_step_name`,
  `mv_tx_ring_init/send_frame/ring_complete/ring_full`, `mv_rx_ring_init/next/
  ring_release`, `mv_evt_ring_init/pending/next/release` + `mv_evt_t`,
  `mv_assoc_params_t`/`mv_cmd_802_11_associate`/`mv_rsp_802_11_associate`,
  `mv_cmd_key_material_ptk/gtk`, `mv_dev_*`, `mv_scan_*`, `mv_ie_next`,
  `mv_log_set_sink`, `mv_hw_read32`.
* The `mv_station_ops_t` field order was checked against
  `include/marvell/mv_station.h:219-233` (scan, associate, send_eapol,
  install_ptk, install_gtk, set_link, disconnect, now_ms, get_random), and the
  synchronous shape of the API against `tests/test_station.c`
  (`station_happy_path` expects `scan → associate → M2 → PTK → GTK → M4 →
  link up`, i.e. `"SAEPGEU"`): `mv_station_connect()` runs the scan op inline,
  the scan result is handed back with `mv_station_scan_done()`, which runs the
  associate op inline, and the associate result is handed back with
  `mv_station_assoc_result()` — exactly the order `handleAssociate()` uses.
  No op calls back into the machine (the header forbids it), and the
  asynchronous entries (`scan_done`, `assoc_result`, `rx_eapol`, `tick`,
  `link_lost`) are only ever issued from this file.
* `Info.plist` parses as XML; its `IOClass` is `MarvellAirPort`, which is the
  class name in `MarvellAirPort.hpp` (the two are checked against each other).
* `src/kext/kmod_info.c` declares the module symbol every kext must export, with
  the bundle identifier `org.marvellw8897.MarvellAirPort` spelled as a token (as
  `KMOD_EXPLICIT_DECL` requires) and the version taken from the plist at build
  time. Its absence was the actual cause of
  `KMErrorDomain Code=31 "kexts must have a _kmod_info symbol"`; the fix and the
  way to check a built bundle are in
  [`docs/GETTING-STARTED.zh-CN.md`](../../docs/GETTING-STARTED.zh-CN.md) §7.5.2.
* The `apple80211_scan_result` offsets used by `fillScanResult()` are
  `static_assert`ed against `include/Airport/apple80211_var.h`:
  `asr_channel 0x04`, `asr_rssi 0x16`, `asr_beacon_int 0x18`, `asr_cap 0x1a`,
  `asr_bssid 0x1c`, `asr_nrates 0x22`, `asr_rates 0x24`, `asr_ssid_len 0x60`,
  `asr_ssid 0x61`, `asr_ie_len 0x8a`, `asr_ie_data 0x8c`.
* Brace, parenthesis, comment (`/* … */`) and `#if`/`#endif` balance across every
  file in this directory: all zero-drift. Grep for leftovers (`mlanInit`,
  `mlanPublishRings`, `setRadioEnabled`, `MV_HAVE_RING_BUILDERS`,
  `fIrqEventWarned`, `fOutputPathWarned`, `TODO(phase`, `handleEapol`,
  `installKeys`, `wpaNonce`, `wpaSendFrame`, `fWpa`, `fPmk`, `findScanEntry`,
  `MV_WPA_`) : none. The old inline handshake is deleted, not flagged off.
* The host suite the machine is tested by is green and was run from this tree:
  `cmake --build build && ./build/mv_tests.exe` → **3401 checks, 0 failures**
  (36 station tests included). The core gained `mv_cmd_802_11_scan_multi()` and
  `mv_rsp_rssi_info()` for the batch scan and fresh-RSSI paths in this layer.
* Every method defined in `MarvellAirPort.cpp` is declared in `MarvellAirPort.hpp`
  with a matching signature, and every `fLink.…()` call resolves to a
  declaration in `MarvellAirPortLink.hpp` (checked by name, mechanically).
* No named parameter is left unused in a kext method: `scripts/build-kext.sh`
  compiles with `-Wall -Wextra -Werror` and **no** `-Wno-unused-parameter`, so
  every ignored parameter carries an explicit `(void)` cast. Every private member
  is referenced at least once (`-Wunused-private-field` would otherwise fail the
  build).
* `bash scripts/build-kext.sh` was run: it refuses off-Darwin with
  `error: a kernel extension can only be built on macOS (this is Linux).` and
  exit status 1 — by design, not faked.

### Not verified (needs a Mac with the card)

1. **Compilation.** Not run. Likely first errors: whether `IO80211Controller.h`
   compiles against the 15.x SDK without Apple's own private headers, whether
   `-fapple-kext` accepts the C++17 constructs used (no exceptions, no RTTI, no
   statics with non-trivial initialisers are used), and include order.
2. **`apple80211Request` argument semantics.** No vendored header names the two
   parameters; `apple80211_ioctl.h:60-61` annotates request types
   "`// req_val, SIOCGA80211 only`", which is why this build reads them as
   ioctl number + `APPLE80211_IOC_*`. If the family passes them the other way
   round, every request logs "is neither SIOCGA80211 … nor SIOCSA80211" and
   returns `kIOReturnError` — loud and non-corrupting, but nothing works until
   the two parameters are swapped in `apple80211Request()`.
3. **Work loop ownership.** `createWorkLoop()` now calls the public
   `IOWorkLoop::workLoop()` factory instead of the family's private
   `IO80211WorkLoop::workLoop()`: 15.8.3 does not export the latter and the
   loader refuses to bind it (docs 7.5.7). The loop lives as long as the service;
   `free()` only drops the pointer, because the superclass releases the loop on
   the way down and a second release panics at unload.
4. **BAR index.** `getDeviceMemoryWithIndex(2)` follows `_src/pcie.c:2967`
   (`pci_iomap(pdev, 2, 0)`), but `_src/notes.md` shows only that BAR2 is mapped
   with length 0x100000, not that it is the register file. If the call returns
   NULL, the log says so and `start()` fails; the fix is the index in
   `mv_pci_hw.cpp`.
5. **DMA mapping.** 32-bit physically contiguous buffers via
   `inTaskWithPhysicalMask(..., 0xFFFFFFFF)` are what the card needs; whether the
   platform honours that depends on VT-d/IOMMU setup. Failure is logged, never
   silently truncated.
6. **The firmware handshake and the six bring-up commands.** Tested against the
   protocol description in `docs/PHASE-02-PCIE-FIRMWARE.md` and the reference
   driver, on a card that has never been present.
7. **RX frame format.** The driver asks the firmware for Ethernet-II framing
   (`ETHERNETII_ENABLE` in the `MAC_CONTROL` filter), so `inputPacket()` should
   be handed Ethernet frames. Nothing has confirmed that the firmware honours
   it on this card; if the stack rejects what arrives, a conversion step is
   missing.
8. **Scan result paging and association.** The scan returns one cached result
   per `SCAN_RESULT` call (see `docs/PHASE-07-IO80211.md` §5.2); nothing has
   ever associated with a real AP.
9. **`read_random()`.** The SNonce source. The prototype is declared in
   `MarvellAirPort.cpp` because `<kern/random.h>` is not vendored. If the SDK's
   declaration differs, the build fails and the fix is the prototype — the call
   must not be replaced by a counter or by `arc4random`-style userspace
   convenience, both of which are predictable. There is no stub for it in
   `scripts/build-kext.sh`.
10. **`IOTimerEventSource` wiring.** The 250 ms tick is created in
    `createGateAndInterrupt()` and added to `IOWorkLoop`, so the work loop
    serialises it against the command gate. That it really does (and that a
    tick cannot interleave with a gate action on 15.x) is an assumption about
    the work-loop implementation, not something the vendored headers state; the
    failure mode would be the deadlock described in
    `docs/PHASE-07-IO80211.md` §5.10, and the log would stop after "station:
    tick" on the work-loop thread.

### Deliberately not implemented

* **Power management.** `PMinit()`/`registerPowerDriver()` are never called, so
  IOPM will not offer sleep/wake. `setPowerState()` is implemented and
  unreachable; it masks the interrupt and drops the data path, nothing more.
* **Runtime radio off.** `MAC_CONTROL` lives inside `mv_bringup()`; `POWER off`,
  `disable()` and `stopDMA()` therefore stop the data path and deauthenticate but
  leave the MAC powered, and say so.
* **Country-code programming.** Recorded, not applied: no 802.11d builder exists,
  so `setCountryCode()` returns `kIOReturnUnsupported`.
* **11n/HT toggling.** `enableFeature()` returns `kIOReturnUnsupported`; only
  `kIO80211Feature80211n` exists in the vendored header and there is no interface
  to change it.
* **DTIM.** `mv_bss_t` carries no DTIM period, so `mv_station` fills
  `mv_assoc_params_t.dtim_period` with 0 (the field mwifiex leaves zeroed) and
  the firmware tracks DTIM itself.
* **Open networks, WPA1, WPA3/SAE, 802.1X.** Not a gap in this layer: the
  station machine's selector refuses them by design (`docs/PHASE-05-STATION.md`),
  and `handleAssociate()` says so in the log instead of failing silently.
* **Raw 64-hex PSKs.** `APPLE80211_IOC_CIPHER_KEY` accepts a passphrase only;
  `mv_station_connect()` is PBKDF2-only, so a raw PSK has no path through it.
* **DFS scanning.** The channels are advertised and scanned with the passive
  dwell time (no probes): `channelNeedsPassive()` marks 52–64 and 100–144, and
  `mv_cmd_802_11_scan_multi()` turns that into `PASSIVE_SCAN |
  HIDDEN_SSID_REPORT`. Active scanning on DFS is not permitted, so only beacons
  are collected there.
* **Monitor mode, WPA3, 802.1X/EAP.** Not attempted.

## Conventions

* Kernel C++: no exceptions, no STL, no RTTI, `new`/`release` on `OSObject`
  subclasses only, no blocking in the interrupt path.
* All command traffic and all ring access is serialised through one
  `IOCommandGate` on the controller's `IOWorkLoop`; `mv_dev_send()` polls
  `HOST_INT_STATUS` itself, so an interrupt handler running concurrently would
  eat the completion bit it waits for. The interrupt event source and the gate
  share that work loop, which is what makes it safe.
* Failures log and return an error; nothing returns success for an operation that
  did not happen.
