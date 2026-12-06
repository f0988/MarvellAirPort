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

## Scan request construction

`mv_cmd_802_11_scan_multi()` (`src/core/mv_cmd.c`) builds one `802_11_SCAN`
command for 1..14 channels, using `mv_scan_chan_t` entries:

```c
typedef struct mv_scan_chan {
    uint8_t  channel;   /* IEEE channel number, 1..255          */
    uint8_t  passive;   /* non-zero: passive dwell + PASSIVE bit */
    uint16_t dwell_ms;  /* 0: mwifiex default for the mode       */
} mv_scan_chan_t;
```

The limit of 14 matches mwifiex's `MWIFIEX_MAX_CHANNELS_PER_SPECIFIC_SCAN`
(`scan.c:987-999`); the firmware's own user-scan limit is 50 channels
(`MWIFIEX_USER_SCAN_CHAN_MAX`), but the driver never exceeds one batch of 14.
`mv_cmd_802_11_scan()` remains as a thin wrapper that calls it with one active
channel and no BSSID filter, so its bytes are unchanged.

Wire layout: the 8-byte host header, the 7-byte fixed part (`bss_mode` +
`bssid[6]`), a WILDCARDSSID TLV, then a CHANLIST TLV holding `count`
`chan_scan_param_set` entries of 7 bytes each. Each entry gets
`radio_type = 0` for channels ≤ 14 and `1` above, `DISABLE_CHAN_FILT`
always, plus `PASSIVE_SCAN | HIDDEN_SSID_REPORT` when `passive` is set.
A zero `dwell_ms` resolves to 40 ms active / 110 ms passive
(`MV_CMD_SCAN_TIME_*`), and both `min_scan_time` and `max_scan_time` carry it.
A non-zero `bssid` argument is copied into the fixed header as a
specific-BSSID filter; no BSSID TLV is emitted.

This is what lets the controller scan DFS channels: it marks 52–64 and 100–144
passive instead of leaving them out of the sweep.

## RSSI_INFO response

`mv_cmd_802_11_rssi_info()` (0x00a4, action GET, `ndata = nbcn = 8`) is a
40-byte command; the reply body is 30 packed bytes
(`host_cmd_ds_802_11_rssi_info_rsp`, `fw.h:1145-1158`): action, `ndata`,
`nbcn`, eight `le16` readings and a `le64` beacon TSF.
`mv_rsp_rssi_info()` decodes it into `mv_rssi_info_t`, sign-extending the
readings because mwifiex keeps them in `s16` fields (`main.h:558-562`).
The kext's `getRSSI()` asks for a fresh measurement and prefers
`bcn_rssi_last`, then `data_rssi_last`, then the averages, falling back to the
cached value when the query fails — a failed query is not an error for a
getter.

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
* The scan-timeout/`scanDone()` plumbing in the controller. Request
  construction itself is done; see the section above.
