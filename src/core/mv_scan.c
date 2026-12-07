/*
 * MarvellAirPort - 802.11 scan response and information element parsing.
 *
 * Layouts come from the Linux mwifiex driver (see the comments next to each
 * constant); the wire format is the firmware's, not ours, so nothing here is
 * invented:
 *
 *   scan response body          fw.h:1633  host_cmd_ds_802_11_scan_rsp
 *     le16 bss_descript_size
 *     u8   number_of_sets
 *     BSS descriptions          scan.c:1768-1834
 *       le16 beacon_size
 *       u8   bssid[6]
 *       u8   rssi               legacy scan only, |dBm| as a positive byte
 *       le64 timestamp          \ struct mwifiex_fixed_bcn_param
 *       le16 beacon_period      | fw.h:1516, 12 bytes
 *       le16 cap_info_bitmap    /
 *       u8   ie[]               the beacon's information elements
 *     TLVs                      scan.c:2163-2226
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_scan.h"

/* Offsets inside one BSS description, relative to its beacon_size field.
 * scan.c:1795 spells the minimum out as
 * ETH_ALEN + sizeof(u8) + sizeof(struct mwifiex_fixed_bcn_param). */
#define SCAN_BCN_BSSID_OFF      0u
#define SCAN_BCN_RSSI_OFF       6u
#define SCAN_BCN_PARAM_OFF      7u   /* struct mwifiex_fixed_bcn_param */
#define SCAN_BCN_PERIOD_OFF     (SCAN_BCN_PARAM_OFF + 8u)
#define SCAN_BCN_CAP_OFF        (SCAN_BCN_PERIOD_OFF + 2u)
#define SCAN_BCN_IE_OFF         MV_SCAN_BCN_HDR_LEN

/* WLAN_CAPABILITY_IBSS, the only capability bit this module interprets. */
#define SCAN_CAP_IBSS           0x0002u

/*
 * Finds the first TLV of the wanted type and returns a pointer to its payload.
 * The walk mirrors mwifiex's TLV scanner (scan.c:1136-1160): a TLV whose
 * declared length runs past the end of the buffer ends the search rather than
 * failing the whole response, because mwifiex's own scan path just stops
 * looking for the channel/band TLV in that case.
 */
static const uint8_t *scan_find_tlv(const uint8_t *tlv, size_t len,
                                    uint16_t want_type, size_t *payload_len)
{
    size_t off = 0;

    *payload_len = 0;
    while (len - off >= 4) {
        uint16_t type = mv_get_le16(tlv + off);
        uint16_t tlen = mv_get_le16(tlv + off + 2);

        if ((size_t)tlen > len - off - 4)
            break;
        if (type == want_type) {
            *payload_len = tlen;
            return tlv + off + 4;
        }
        off += 4u + (size_t)tlen;
    }
    return NULL;
}

/*
 * scan.c:1471-1478 maps HostCmd_SCAN_RADIO_TYPE_A (1) to BAND_A and every
 * other value, including BG (0), to BAND_G.
 */
static uint8_t scan_band_from_radio(uint8_t radio_type)
{
    return (radio_type & 0x3u) == MV_RADIO_TYPE_A ? MV_BAND_5GHZ : MV_BAND_2GHZ;
}

mv_status_t mv_ie_next(const uint8_t *ies, size_t len, size_t *off,
                       uint8_t *id, const uint8_t **payload, uint8_t *plen)
{
    size_t pos;
    size_t remaining;

    if (!off || !id || !payload || !plen)
        return MV_EBADMSG;
    pos = *off;
    if (pos >= len)
        return MV_EAGAIN;
    if (!ies)
        return MV_EBADMSG;
    remaining = len - pos;
    if (remaining < 2)
        return MV_EBADMSG;
    /* struct ieee_types_header is element_id then len (main.h:341-344). */
    if ((size_t)ies[pos + 1] > remaining - 2u)
        return MV_EBADMSG;
    *id = ies[pos];
    *plen = ies[pos + 1];
    *payload = ies + pos + 2u;
    *off = pos + 2u + (size_t)ies[pos + 1];
    return MV_OK;
}

mv_status_t mv_ie_find(const uint8_t *ies, size_t len, uint8_t id,
                       const uint8_t *oui3, const uint8_t **payload,
                       uint8_t *plen)
{
    size_t off = 0;

    if (!payload || !plen)
        return MV_EBADMSG;
    for (;;) {
        const uint8_t *body;
        uint8_t cur;
        uint8_t body_len;
        mv_status_t st = mv_ie_next(ies, len, &off, &cur, &body, &body_len);

        if (st == MV_EAGAIN)
            return MV_ENOTSUP;
        if (st != MV_OK)
            return st;
        if (cur != id)
            continue;
        if (oui3) {
            /* The 3-byte OUI is the prefix of a vendor element body; a body
             * shorter than that cannot match (main.h:341, scan.c:1362). */
            if (body_len < 3 || mv_memcmp(body, oui3, 3) != 0)
                continue;
        }
        *payload = body;
        *plen = body_len;
        return MV_OK;
    }
}

mv_status_t mv_rsn_parse(const uint8_t *ie_body, uint8_t ie_len, mv_rsn_t *out)
{
    size_t len = ie_len;
    size_t pos;
    uint16_t count;
    unsigned i;

    if (!ie_body || !out)
        return MV_ENOTSUP;
    mv_memset(out, 0, sizeof(*out));

    /* version(2) + group cipher(4) + pairwise count(2) = 8.  Anything
     * shorter is not an RSN element at all. */
    if (len < 8u)
        return MV_ENOTSUP;

    out->version = mv_get_le16(ie_body);            /* body + 0 */
    out->group_cipher = mv_get_be32(ie_body + 2);   /* body + 2, OUI||type */
    count = mv_get_le16(ie_body + 6);
    if (count > MV_ARRAY_SIZE(out->pairwise))
        return MV_ENOTSUP;
    pos = 8u;
    if (len - pos < (size_t)count * 4u + 2u)
        return MV_ENOTSUP;
    for (i = 0; i < count; i++)
        out->pairwise[i] = mv_get_be32(ie_body + pos + (size_t)i * 4u);
    out->pairwise_count = count;
    pos += (size_t)count * 4u;

    count = mv_get_le16(ie_body + pos);
    if (count > MV_ARRAY_SIZE(out->akm))
        return MV_ENOTSUP;
    pos += 2u;
    if (len - pos < (size_t)count * 4u)
        return MV_ENOTSUP;
    for (i = 0; i < count; i++)
        out->akm[i] = mv_get_be32(ie_body + pos + (size_t)i * 4u);
    out->akm_count = count;
    pos += (size_t)count * 4u;

    /* RSN capabilities: 2 bytes, bit 7 = MFP required, bit 6 = MFP capable. */
    if (len - pos >= 2u) {
        out->rsn_caps = mv_get_le16(ie_body + pos);
        pos += 2u;
    }
    /* PMKID count (le16) followed by that many 16-byte PMKIDs. */
    if (len - pos >= 2u) {
        count = mv_get_le16(ie_body + pos);
        pos += 2u;
        if (len - pos < (size_t)count * 16u)
            return MV_ENOTSUP;
        out->pmkid_count = (uint8_t)count;
    }
    return MV_OK;
}

mv_status_t mv_scan_parse_response(const void *rsp, size_t len,
                                   mv_bss_t *out, size_t max,
                                   size_t *count_out)
{
    const uint8_t *buf = (const uint8_t *)rsp;
    const uint8_t *chan_band;
    size_t chan_band_len = 0;
    size_t remaining;
    size_t off = MV_SCAN_RSP_HDR_LEN;
    size_t idx;
    uint16_t desc_size;
    uint8_t nsets;

    if (!count_out)
        return MV_EBADMSG;
    *count_out = 0;
    if (!rsp || len < MV_SCAN_RSP_HDR_LEN)
        return MV_EBADMSG;
    if (max > 0 && !out)
        return MV_EBADMSG;

    /* fw.h:1635-1636.  mwifiex rejects an absurd set count before parsing
     * anything (scan.c:2143-2149). */
    desc_size = mv_get_le16(buf);
    nsets = buf[2];
    if (nsets > MV_SCAN_MAX_AP)
        return MV_EBADMSG;
    /* scan.c:2170: bss_descript_size must fit in the received body. */
    if ((size_t)desc_size > len - MV_SCAN_RSP_HDR_LEN)
        return MV_EBADMSG;
    remaining = desc_size;

    /* The per-BSS radio type lives in a TLV that follows the whole block of
     * descriptors (scan.c:2163-2176). */
    chan_band = scan_find_tlv(buf + MV_SCAN_RSP_HDR_LEN + desc_size,
                              len - MV_SCAN_RSP_HDR_LEN - desc_size,
                              MV_TLV_TYPE_CHANNELBANDLIST, &chan_band_len);

    for (idx = 0; idx < (size_t)nsets; idx++) {
        const uint8_t *bcn;
        const uint8_t *ies;
        size_t ie_len;
        size_t ie_off = 0;
        uint16_t bcn_size;
        uint16_t beacon_period;
        uint16_t cap_info;
        uint8_t ssid_len = 0;
        uint8_t channel = 0;
        uint8_t band;
        int16_t rssi;
        int have_ssid = 0;
        int have_ds = 0;

        /* scan.c:2210: stop when the byte count runs out even if
         * number_of_sets promised more. */
        if (remaining == 0)
            break;
        if (remaining < 2)
            return MV_EBADMSG;
        bcn_size = mv_get_le16(buf + off);
        off += 2;
        remaining -= 2;
        /* scan.c:1772-1779: zero or oversized beacon body is fatal. */
        if (bcn_size == 0 || (size_t)bcn_size > remaining)
            return MV_EBADMSG;
        bcn = buf + off;
        if ((size_t)bcn_size < MV_SCAN_BCN_HDR_LEN)
            return MV_EBADMSG;              /* scan.c:1795-1800 */
        if (idx == max) {
            *count_out = max;
            return MV_ENOSPC;
        }
        off += bcn_size;
        remaining -= bcn_size;

        mv_memset(&out[idx], 0, sizeof(out[idx]));
        mv_memcpy(out[idx].bssid, bcn + SCAN_BCN_BSSID_OFF, 6);
        /* Legacy scan reports RSSI as a positive magnitude byte and mwifiex
         * negates it into dBm (scan.c:1806-1812).  The parser is documented
         * as consuming the legacy format; extended-scan reports carry RSSI in
         * a TLV and use a different framing (scan.c:2615-2744). */
        /* Negating a byte promotes to int; cast back explicitly, because clang
         * now warns (-Wimplicit-int-conversion-on-negation) on the implicit
         * narrowing. */
        rssi = (int16_t)(-(int32_t)bcn[SCAN_BCN_RSSI_OFF]);
        beacon_period = mv_get_le16(bcn + SCAN_BCN_PERIOD_OFF);
        cap_info = mv_get_le16(bcn + SCAN_BCN_CAP_OFF);

        /* Walk the beacon's IEs just far enough to get SSID and DS channel;
         * mwifiex breaks at the DS element too (scan.c:1836-1846).  A
         * malformed element anywhere before that point fails the response. */
        ies = bcn + SCAN_BCN_IE_OFF;
        ie_len = (size_t)bcn_size - SCAN_BCN_IE_OFF;
        while (!(have_ssid && have_ds)) {
            const uint8_t *payload;
            uint8_t id;
            uint8_t plen;
            mv_status_t st = mv_ie_next(ies, ie_len, &ie_off, &id,
                                        &payload, &plen);

            if (st == MV_EAGAIN)
                break;
            if (st != MV_OK)
                return MV_EBADMSG;
            if (id == MV_IE_SSID && !have_ssid) {
                if ((size_t)plen > sizeof(out[idx].ssid))
                    return MV_EBADMSG;      /* scan.c:1239-1245 */
                mv_memcpy(out[idx].ssid, payload, plen);
                ssid_len = plen;
                have_ssid = 1;
            } else if (id == MV_IE_DS_PARAMS && !have_ds) {
                if (plen < 1)
                    return MV_EBADMSG;
                channel = payload[0];
                have_ds = 1;
            }
        }

        /* With the TLV the firmware's radio type is authoritative.  Without
         * it, a channel above 14 can only be 5 GHz.  A BSS with no DS
         * parameter keeps channel 0; mwifiex does not reject it here, it
         * fails the channel lookup later (scan.c:1885-1911). */
        band = (channel > 14u) ? MV_BAND_5GHZ : MV_BAND_2GHZ;
        if (chan_band && chan_band_len >= 2u * (idx + 1u))
            band = scan_band_from_radio(chan_band[2u * idx]);

        out[idx].ssid_len = ssid_len;
        out[idx].rssi = rssi;
        out[idx].channel = channel;
        out[idx].band = band;
        out[idx].beacon_period = beacon_period;
        out[idx].cap_info = cap_info;
        out[idx].bss_type = (cap_info & SCAN_CAP_IBSS) ? 1u : 0u;
        out[idx].ie = ies;
        out[idx].ie_len = (uint16_t)ie_len;
    }

    *count_out = idx;
    return MV_OK;
}

uint8_t mv_freq_to_channel(uint16_t freq_mhz, uint8_t *band_out)
{
    uint8_t channel = 0;
    uint8_t band = MV_BAND_2GHZ;

    if (freq_mhz == 2484u) {
        channel = 14;
    } else if (freq_mhz >= 2412u && freq_mhz <= 2472u &&
               (freq_mhz - 2407u) % 5u == 0u) {
        channel = (uint8_t)((freq_mhz - 2407u) / 5u);
    } else if (freq_mhz >= 5000u && freq_mhz <= 6000u &&
               (freq_mhz - 5000u) % 5u == 0u) {
        channel = (uint8_t)((freq_mhz - 5000u) / 5u);
        band = MV_BAND_5GHZ;
    }
    /* Channel 0 is not a centre frequency in either band; report the
     * 2.4 GHz band then, so a caller cannot mistake it for 5 GHz. */
    if (channel == 0)
        band = MV_BAND_2GHZ;
    if (band_out)
        *band_out = band;
    return channel;
}

uint16_t mv_channel_to_freq(uint8_t channel, uint8_t band)
{
    if (band == MV_BAND_5GHZ) {
        if (channel >= 1u && channel <= 200u)
            return (uint16_t)(5000u + 5u * (uint16_t)channel);
        return 0;
    }
    if (channel == 14u)
        return 2484u;
    if (channel >= 1u && channel <= 13u)
        return (uint16_t)(2407u + 5u * (uint16_t)channel);
    return 0;
}

uint8_t mv_rssi_to_metric(int16_t rssi)
{
    int32_t v;

    if (rssi <= -100)
        return 0;
    if (rssi >= -50)
        return 100;
    v = ((int32_t)rssi + 100) * 2;
    return (uint8_t)v;
}
