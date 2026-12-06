/*
 * MarvellAirPort - 802.11 scan response and information element parsing.
 *
 * The firmware answers HostCmd_CMD_802_11_SCAN with the response body
 * described in fw.h:1633 (struct host_cmd_ds_802_11_scan_rsp), optionally
 * followed by TLVs:
 *
 *   le16 bss_descript_size      size of all BSS descriptions, header excluded
 *   u8   number_of_sets         number of BSS descriptors
 *   BSS descriptions            (scan.c:2086-2104, 1768-1834)
 *       le16 beacon_size        length of the beacon body that follows
 *       u8   bssid[6]
 *       u8   rssi               legacy scan only, |dBm| as a positive byte
 *       le64 timestamp
 *       le16 beacon_period
 *       le16 cap_info_bitmap
 *       u8   ie[beacon_size - 19]
 *   TLVs, e.g. TLV_TYPE_CHANNELBANDLIST (fw.h:167, scan.c:2176-2194)
 *
 * mv_scan_parse_response() expects the bytes *after* the 8-byte
 * host_cmd_ds_command header: for the resp/len pair that
 * mv_cmd_response_check() has validated, that is
 * (const uint8_t *)resp + 8 with len - 8.
 *
 * Extended-scan reports are a different format: they arrive as an event with
 * TLV_TYPE_BSS_SCAN_RSP / TLV_TYPE_BSS_SCAN_INFO per BSS and carry RSSI out of
 * band (scan.c:2615-2744).  This module parses the command response format
 * only; the legacy one-byte RSSI inside each descriptor is what tells the two
 * apart.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_SCAN_H
#define MARVELL_MV_SCAN_H

#include "marvell/mv_types.h"

/* MWIFIEX_MAX_AP, main.h:65.  mwifiex rejects a response above this count
 * before parsing anything (scan.c:2143-2149). */
#define MV_SCAN_MAX_AP          64

/* Fixed part of a scan response body: the two fields above. */
#define MV_SCAN_RSP_HDR_LEN     3

/* BSS descriptor bookkeeping (scan.c:1795-1834): bssid + legacy RSSI byte +
 * struct mwifiex_fixed_bcn_param (fw.h:1516: le64 timestamp, le16 period,
 * le16 capability). */
#define MV_SCAN_BCN_HDR_LEN     19

/* 802.11 element ids used by the parser.  Values are the standard element
 * numbers; each macro names the mwifiex use site that fixes its meaning. */
#define MV_IE_SSID              0u    /* WLAN_EID_SSID, scan.c:1239          */
#define MV_IE_DS_PARAMS         3u    /* WLAN_EID_DS_PARAMS, scan.c:1271     */
#define MV_IE_HT_CAP            45u   /* WLAN_EID_HT_CAPABILITY, scan.c:1405 */
#define MV_IE_RSN               48u   /* WLAN_EID_RSN, scan.c:1387           */
#define MV_IE_VENDOR            221u  /* WLAN_EID_VENDOR_SPECIFIC,
                                       * scan.c:1353                         */

/* TLV_TYPE_CHANNELBANDLIST = PROPRIETARY_TLV_BASE_ID + 42, fw.h:167.
 * One 2-byte {radio_type, chan_number} entry per BSS, in response order
 * (fw.h:819-827, scan.c:2219-2226). */
#define MV_TLV_TYPE_CHANNELBANDLIST 0x012au

/* Radio type values carried in that TLV (fw.h:478-479). */
#define MV_RADIO_TYPE_BG        0u    /* HostCmd_SCAN_RADIO_TYPE_BG */
#define MV_RADIO_TYPE_A         1u    /* HostCmd_SCAN_RADIO_TYPE_A  */

/* Band numbers used by mv_bss_t.band: 0 = 2.4 GHz, 1 = 5 GHz. */
#define MV_BAND_2GHZ            0u
#define MV_BAND_5GHZ            1u

typedef struct mv_bss {
    uint8_t  bssid[6];
    uint8_t  ssid[32];
    uint8_t  ssid_len;
    int16_t  rssi;             /* signed dBm */
    uint8_t  channel;
    uint8_t  band;             /* 0 = 2.4 GHz, 1 = 5 GHz */
    uint16_t beacon_period;
    uint16_t cap_info;
    uint8_t  bss_type;         /* 0 = infrastructure, 1 = IBSS */
    const uint8_t *ie;         /* borrowed pointer into the input buffer */
    uint16_t ie_len;
} mv_bss_t;

/*
 * Parses a firmware 802_11_SCAN command response into an array of BSS
 * entries.  Returns MV_OK / MV_EBADMSG / MV_ENOSPC (too many entries:
 * *count_out tells how many were written before stopping).
 *
 * On MV_EBADMSG *count_out is 0: the response is not partially trusted.
 * Entries whose beacon has no DS parameter IE keep channel 0; mwifiex drops
 * such BSSes later, when it looks up the channel (scan.c:1858-1911), and that
 * filtering is left to the caller.
 */
mv_status_t mv_scan_parse_response(const void *rsp, size_t len,
                                   mv_bss_t *out, size_t max,
                                   size_t *count_out);

/*
 * Iterates the IE blob of one BSS.  Returns MV_OK with *payload and *plen set,
 * MV_EAGAIN after the last IE, MV_EBADMSG on a truncated IE.
 *
 * A single trailing byte (too short to be even an IE header) is reported as
 * MV_EBADMSG.  mwifiex's own loops stop silently at that point because their
 * condition is `bytes_left >= 2` (scan.c:1836, 1227); the stricter result is
 * what lets callers tell a clean end from a corrupt blob.
 */
mv_status_t mv_ie_next(const uint8_t *ies, size_t len, size_t *off,
                       uint8_t *id, const uint8_t **payload, uint8_t *plen);

/*
 * Finds the first IE with the given id (and, for vendor IEs 221, the
 * optional 3-byte OUI).  Returns MV_OK / MV_ENOTSUP (not found) / MV_EBADMSG.
 * A vendor IE shorter than the OUI cannot match and is skipped.
 */
mv_status_t mv_ie_find(const uint8_t *ies, size_t len, uint8_t id,
                       const uint8_t *oui3, const uint8_t **payload,
                       uint8_t *plen);

typedef struct mv_rsn {
    uint16_t version;
    uint32_t group_cipher;      /* 4-byte OUI||type as a big-endian u32 */
    uint16_t pairwise_count;
    uint32_t pairwise[4];
    uint16_t akm_count;
    uint32_t akm[4];
    uint16_t rsn_caps;          /* bit 7 = MFP required, bit 6 = MFP capable */
    uint8_t  pmkid_count;
} mv_rsn_t;

#define MV_RSN_CAP_MFPR         0x0080u
#define MV_RSN_CAP_MFPC         0x0040u

/*
 * Parses an RSN (id 48) or WPA (id 221, OUI 00:50:F2, type 1) element body.
 * MV_ENOTSUP if the element is too short to be a valid RSN.
 *
 * For a WPA element the caller must strip the four vendor bytes (3-byte OUI
 * plus type) first; both element kinds share the same suite layout.  Suite
 * selector values are kept exactly as transmitted, e.g. CCMP is
 * 0x000fac04.  A count larger than this structure can hold (4) is reported
 * as MV_ENOTSUP rather than silently clipped.
 */
mv_status_t mv_rsn_parse(const uint8_t *ie_body, uint8_t ie_len, mv_rsn_t *out);

/*
 * Channel/frequency conversion for the channel plan mwifiex advertises to
 * cfg80211 (cfg80211.c:1668-1724): 2.4 GHz 2412..2472 in steps of 5 plus
 * channel 14 at 2484, 5 GHz 5000 + 5*channel (5180 = ch 36, 5745 = ch 149).
 * mv_freq_to_channel() returns 0 for a frequency that is not a centre
 * frequency in the plan, and sets *band_out to 0 in that case.
 */
uint8_t  mv_freq_to_channel(uint16_t freq_mhz, uint8_t *band_out);
uint16_t mv_channel_to_freq(uint8_t channel, uint8_t band);

/*
 * Link-quality metric in 0..100 from a signed dBm reading: -100 dBm or worse
 * maps to 0, -50 dBm or better to 100, linear (2 points per dB) in between.
 * This is the usual Apple driver convention; the firmware only reports dBm.
 */
uint8_t mv_rssi_to_metric(int16_t rssi);

#endif /* MARVELL_MV_SCAN_H */
