# Vendored Apple `IO80211` / `Apple80211` headers

These eight headers are **Apple's private `IO80211Family` / `Apple80211` declarations**, not part
of the public macOS SDK. They are vendored here **byte-for-byte** so that the MarvellAirPort kext
can subclass `IO80211Controller` and speak the kernel-side `apple80211` ioctl ABI with correct
struct layouts and vtable ordering at compile time.

Nothing in this directory is original work of this project, and no header body has been edited,
reformatted, or "fixed".

## Provenance

* Source repository: **OpenIntelWireless/itlwm** — <https://github.com/OpenIntelWireless/itlwm>
* Source directory: <https://github.com/OpenIntelWireless/itlwm/tree/master/include/Airport>
* Fetched from `master` via `https://raw.githubusercontent.com/OpenIntelWireless/itlwm/master/include/Airport/<name>`
  on **2026-12-05**, as raw bytes (no reformatting, LF line endings preserved).
* Last commit touching `IO80211Controller.h` on `master` at fetch time:
  `0c91138ea02a5b0624e13524b818bba855f3f355` ("Clean legacy IO80211SkywalkInterface import.",
  zxystd, 2023-06-26). That is *not* a pin of the whole directory: `master` may move, so re-check
  hashes below if you re-vendor.

The itlwm project reconstructed these declarations by reverse-engineering the shipping
`IO80211Family.kext` / `Apple80211` interfaces; they are reproductions of Apple's interface, and
some files still carry itlwm authorship banners (e.g. `IO80211InfraInterface.h`: "itlwm / Created by
qcwap on 2023/6/12"). They are the de-facto headers third-party Wi-Fi drivers build against.

## Licensing — read this before redistributing

* itlwm's **own** code is **GPL-2.0**. That covers itlwm's reconstruction work and its driver code.
* The **declarations themselves originate from Apple** (`IO80211Family`, `Apple80211`). Apple has
  not published them as SDK headers and grants no license to them here. They are used under the
  same reverse-engineering / interoperability practice as itlwm itself.
* Vendoring them does not relicense them, and nothing in this repository grants rights to Apple's
  interface. If you redistribute a binary built from these headers, you own that compliance
  question.

## ABI warning — there is no stable ABI

These headers compile, but **macOS makes no ABI promise for `IO80211Family` across releases**:

* Class layouts, vtable slot order, method signatures, and `apple80211_*` structs change between
  macOS versions (that is why every file here is gated on `__IO80211_TARGET`).
* The kext does **not** link against these headers at runtime in any checked way. Symbols and
  vtable slots are **resolved at load time** by the kernel's kext loader.
* A missing symbol, or a signature/slot-order mismatch with the running kernel, makes the kext
  **fail to load — often silently**: no compile error, `kextload` may report only a generic
  failure, and the observable symptom is usually just "the card does not work". Always test on the
  exact macOS build you target, and check `kextload -v` / `dmesg` / `log show --predicate
  'process == "kernel"'` rather than trusting a successful build.

## Build requirements

* `__IO80211_TARGET` **must** be defined (e.g. `-D__IO80211_TARGET=__MAC_12_0`); otherwise these
  headers `#error` out deliberately.
* `IO80211VirtualInterface.h` includes `apple_private_spi.h` and derives from
  `IO80211SkywalkInterface`. **`apple_private_spi.h` is not vendored here** — it must come from
  the itlwm `include/Airport/` tree (or your own copy) for that header, and
  `IO80211InfraInterface.h`, to compile.
* Nothing here is wired into `CMakeLists.txt` by this vendoring step.

## Files (bytes, SHA-256 prefix)

| File | Bytes | SHA-256 (first 16 hex) |
| --- | ---: | --- |
| `IO80211Controller.h` | 15982 | `da65f89256ccd09f` |
| `IO80211Interface.h` | 12250 | `b4a219c086eaaa8d` |
| `IO80211WorkLoop.h` | 975 | `6cda5df5267cedfa` |
| `IO80211WorkQueue.h` | 981 | `8b287b10a0685efe` |
| `IO80211InfraInterface.h` | 5294 | `32082b01e52fdaae` |
| `IO80211VirtualInterface.h` | 11948 | `054cbd0c5d47572b` |
| `apple80211_ioctl.h` | 48100 | `df2a67cf0df19fe1` |
| `apple80211_var.h` | 29912 | `4af5e3dbb54d12a6` |

`IO80211WorkLoop.h` (975 B) and `IO80211WorkQueue.h` (981 B) are legitimately just under 1 KB
upstream; both are complete (closing `#endif` present), not truncated.
