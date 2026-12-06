# Phase 1 — Source and interface analysis

Goal of the phase: decide *how* a native 88W8897 Wi-Fi driver can exist on
macOS at all, and pin down every protocol fact before writing hardware code.

## Sources analysed

| Source | What it gave us | How it was used |
|---|---|---|
| Linux `mwifiex` (`drivers/net/wireless/marvell/mwifiex/`) | The only complete, working 8897 PCIe implementation in existence: register map, firmware download, MLAN framing, command/event layouts, WPA2 split | Ground truth for every hardware constant. Local copies in `_src/` for line-level citation |
| `itlwm` (`include/Airport/`) | Apple's private headers as actually used by a working third-party Wi-Fi kext | Vendored into `include/Airport/` (GPL-2.0, byte-identical) |
| `AirportMtk-macOS` | A shipped airport-style driver for MediaTek: how the controller subclass, ioctl translation layer and full 802.11 state machine fit together | Structural template for `src/kext/` |
| Black Hat USA 2020, *Dive into AppleIO80211Family* | Public documentation of the AirPort kext object model | Confirms hierarchy and attach requirements |
| `samjay22/MarvellW8897` | Project framing and firmware filename; its README states the driver is not functional | Nothing copied; no code reuse |
| Apple headers on disk (`IO80211Family*.kext`) | Cross-check of the vendored declarations against the actual target release | Deferred to phase 7 (needs a macOS host) |

## Finding 1 — there is no public Wi-Fi driver interface on macOS

`IO80211Controller` / `IO80211Interface` / `apple80211_*` are private. There is
no NetworkDriverKit path for Wi-Fi (NetworkDriverKit is Ethernet/USB/PCIe
networking only), so "native Wi-Fi in System Settings" means exactly one thing:
subclassing Apple's AirPort stack. Every third-party Intel/MediaTek/Realtek
Wi-Fi driver on macOS does this, which makes it a known-working approach, not a
guessed one — but it is an undocumented ABI that changes between releases.

Consequences, accepted explicitly:

* the kext must be built against vendored private headers, with
  `__IO80211_TARGET` pinned to the target release;
* it must link `com.apple.iokit.IO80211FamilyLegacy`;
* it needs SIP/AMFI relaxed and a locally trusted signing identity to load;
* a macOS update can break it, and that is a design constraint, not a bug.

## Finding 2 — the 8897 path that matters is PCIe + MLAN, not the SDIO/USB one

mwifiex supports 8897 over PCIe, SDIO and USB with shared `main.c`/`cmdevt.c`
but different bus layers. The Surface Pro 6 card is PCIe (`11ab:2b38`), so the
relevant firmware interface is the boot-helper register protocol in `pcie.c`,
not the SDIO CIS/`download` path and not the USB aggregation path. Several
blog posts and the `mwlwifi` project describe a different Marvell family
(88W8864/8997 AP chips over a custom PCIe-DMA design); `mwlwifi` was therefore
read for context only and **not** used as a protocol source.

## Finding 3 — the firmware does the crypto, but the host does the handshake

This split is the single most important architectural fact, and getting it
wrong produces a driver that associates and never passes traffic:

* the 4-way handshake is a host responsibility: the firmware never receives
  the PMK;
* after the handshake the host installs PTK/GTK with `KEY_MATERIAL` TLVs;
* thereafter the firmware performs CCMP encapsulation/decapsulation and PN
  management in hardware.

So MarvellAirPort needs AES-128, SHA-1, HMAC-SHA1 and the WPA2 PRF in the
driver (`src/crypto/`), a supplicant to run the handshake, and only a TLV
builder to install keys. Confirmed against `sta_cmd.c` and the `useAppleRSNSupplicant()`
behaviour of shipping drivers.

## Finding 4 — reference-driver behaviours that look like bugs but are required

These are preserved deliberately, each with a comment at the call site:

| Behaviour | Location | Why it is kept |
|---|---|---|
| Read `PCI_VENDOR_ID` after every TX write-pointer update | `pcie.c`, `mwifiex_pcie_host_to_card` | ASPM/FLR crash workaround on firmware 15.68.19.p21 |
| No CRC, size or signature validation of firmware blocks | `pcie.c`, `mwifiex_prog_fw_w_helper` | The boot helper reports CRC errors; the host only retries. Adding a host-side CRC check would reject images the hardware accepts |
| `MAC_CONTROL` must be the last initialisation command | `main.c` | It enables the RF; earlier commands still need the radio quiet |
| Downward rounding of `len & ~1` on a CRC report | `pcie.c` | The length register keeps its low bit set on error |
| 32-bit DMA only, single MSI vector | `pcie.c` | 8897 descriptor format; no MSI-X support in firmware |

The one place where MarvellAirPort deliberately diverges: the reference driver
DMA-sends ~256 bytes of stale heap memory as block padding; this driver zeroes
it instead. Invisible to the boot helper (it only consumes `len` bytes) and
strictly safer.

## Finding 5 — private-API version matrix (risk register)

| macOS | Change that matters | Status |
|---|---|---|
| 10.15 | new AirPort ioctl numbers, V2 controller introduced | not targeted |
| 12 | `asr_ie_data` becomes inline in the scan result | handled in phase 4 |
| 13 | IO80211Family splits; legacy stack = `IO80211FamilyLegacy`; vif changes | must link the legacy family |
| 14 | capability data widened; extra interface virtual appears | to verify |
| **15 (Sequoia)** | V1 stack verified working by other drivers | **target** |
| 26 (Tahoe) | V2 vtable renumbering | out of scope |

## Deliverables of this phase

* `docs/ARCHITECTURE.md` — layer split and module map.
* Vendored private headers under `include/Airport/` with provenance.
* The portable core contract: `mv_pcie.h`, `mv_bd.h`, `mv_fw.h`, `mv_mlan.h`,
  `mv_hw.h` — every constant traceable to a reference line.
* The decision to keep all protocol logic off-target-testable (phase 2+).

## What this phase did *not* establish

* Whether the specific card revision in a Surface Pro 6 is A0 (`0x1100`) or B0
  (`0x1200`) — read at runtime from `0x0C58`, both paths implemented.
* Whether Apple's `IO80211` stack on 15.x accepts an interface created this way
  on this machine — phase 7/8, needs hardware.
* Anything about real throughput, power or stability.
