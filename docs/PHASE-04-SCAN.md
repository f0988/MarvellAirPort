# Phase 4 — Scan response parsing

Scope: turn the firmware's `802_11_SCAN` response into a BSS list that the
AirPort layer can publish. Implemented in `include/marvell/mv_scan.h`,
`src/core/mv_scan.c`; tested in `tests/test_scan.c` (12 cases).

## What the firmware returns

```
host_cmd_ds_command (8 B, validated by mv_cmd_response_check)
le16 bss_descript_size      bytes of descriptors, header excluded   fw.h:1633
u8   number_of_sets         advisory BSS count
BSS descriptor, repeated:                                          scan.c:1768
  le16 beacon_size          length of the body that follows it
  u8   bssid[6]
  u8   rssi                 legacy scans: |dBm| as a positive byte
  le64 timestamp
  le16 beacon_period
  le16 cap_info
  u8   ie[beacon_size - 19]
TLVs, e.g. CHANNELBANDLIST 0x012a: {u8 radio_type; u8 chan_number} per BSS
```

`mv_scan_parse_response()` takes the bytes *after* the 8-byte command header —
that is `resp + 8, len - 8` for the pair `mv_cmd_response_check()` accepted.
Handing it the whole command makes it read `desc_size` from the command id.

The RSSI in the descriptor is **stored negated**: the firmware sends a positive
magnitude and mwifiex negates it (`scan.c:1806`), so a byte of `0x30` is
-48 dBm, not +48. `mv_bss_t.rssi` is signed dBm.

## Reference behaviours reproduced (and why)

| Behaviour | Reference | Consequence |
|---|---|---|
| `number_of_sets` is advisory, the descriptor byte count is authoritative | `scan.c:2210` | a response promising more sets than it carries returns `MV_OK` with a shorter count, not an error |
| A BSS without a DS parameter element keeps `channel = 0` | `scan.c:1909` | the caller drops it later, exactly where mwifiex logs "missing BSS channel IE" |
| The IE walk stops once SSID and DS are seen | `scan.c:1846` | garbage after the DS element is never validated, so a scan does not fail on it |
| Only `RADIO_TYPE_A` means 5 GHz | `fw.h:478`, `scan.c:1471` | the band comes from the TLV radio type, not from the channel number |
| 5 GHz conversion is `5000 + 5*channel`, including the driver's odd 4.9 GHz entries | `cfg80211.c:1693` | 5040/5060/5080 map to channels 8/12/16 as the reference table does |

Where this module is *stricter* than mwifiex: a trailing byte too short to be
an IE header is reported as `MV_EBADMSG` instead of being silently ignored, so
a corrupt blob is distinguishable from a clean end. Truncated descriptors,
oversized `bss_descript_size`, and `number_of_sets > 64` are all rejected, and
on rejection `*count_out` is 0 — a partially parsed response is never trusted.

## Information elements and RSN

`mv_ie_next()` walks elements; `mv_ie_find()` matches an id and, for vendor
elements, a 3-byte OUI. `mv_rsn_parse()` handles both RSN (id 48) and WPA
vendor element bodies (after the caller strips the 4-byte vendor prefix), and
reports the pairwise/AKM lists, group cipher and the MFP capability bits.
Suite selectors are kept as transmitted (`0x000fac04` = CCMP), never
normalised, so the association path can compare them byte for byte with what
the AP and the firmware expect.

## Integration with the AirPort layer (phase 7)

`mv_bss_t` maps almost field-for-field onto `apple80211_scan_result`:

| `mv_bss_t` | scan result field |
|---|---|
| `bssid` | `asr_bssid` |
| `ssid`, `ssid_len` | `asr_ssid`, `asr_ssid_len` |
| `rssi` | `asr_rssi` (dBm, signed) and `mv_rssi_to_metric()` for link quality |
| `channel`, `band` | `asr_channel.channel`, `asr_channel.flags` |
| `beacon_period` | `asr_beacon_int` |
| `cap_info` | `asr_cap` |
| `ie`, `ie_len` | `asr_ie_data`/`asr_ie_len` (copied, since `ie` is borrowed) |

`mv_rssi_to_metric()` is a **convention, not protocol**: the firmware reports
dBm only, so the 0..100 link metric is a linear map clamped at -100..-50 dBm.
It is labelled INFERRED in the header rather than presented as a Marvell rule.

## Not done yet in this phase

* Extended-scan results, which arrive as *events* (`TLV_TYPE_BSS_SCAN_RSP` /
  `BSS_SCAN_INFO`, `scan.c:2615`) rather than as a command response. The
  parser is deliberately limited to the legacy response format; the two are
  distinguishable because only the legacy descriptor carries an inline RSSI.
* The `asr_ie_data` inline-versus-pointer difference on macOS < 12 (the kext
  layer pins `__IO80211_TARGET` to the target release).
* Passive/active scan request construction (belongs with the command builders)
  and the scan-timeout/`scanDone()` plumbing in the controller.
