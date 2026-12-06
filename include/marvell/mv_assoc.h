/*
 * MarvellAirPort - association and deauthentication commands.
 *
 * The 8897 firmware performs the 802.11 state machine itself: the host sends
 * one ASSOCIATE command carrying the peer address, the BSS parameters and the
 * information elements the AP expects, and firmware drives authentication,
 * association, and the WPA2 4-way handshake.  The host is told the outcome
 * through the command response (status code) and later events.
 *
 * Wire layout follows mwifiex_cmd_802_11_associate() (join.c:375-575):
 *
 *   u8   peer_sta_addr[6]
 *   le16 cap_info_bitmap      (& CAPINFO_MASK, join.c:17, 568)
 *   le16 listen_interval
 *   le16 beacon_period
 *   u8   dtim_period
 *   TLV SSID        (id 0)    ssid_len bytes
 *   TLV DS params   (id 3)    one byte: channel
 *   TLV CF params   (id 4)    eight zero bytes -- see the note below
 *   TLV rates       (id 1)    the rates to advertise
 *   TLV auth type   (0x011f)  le16 auth algorithm
 *   TLV chan list   (0x0101)  one 7-byte entry: channel, radio type, 0,0,0
 *   TLV RSN         (id 48)   20 bytes, WPA2-PSK/CCMP, only when requested
 *
 * The CF-parameter element is emitted with an eight-byte body even though
 * IEEE 802.11 defines a six-byte one: the reference fills the element with
 * the size of the whole `ieee_types_cf_param_set` structure, id and length
 * bytes included (join.c:430-433).  The firmware is the consumer of this
 * buffer in both drivers, so the reference quirk is reproduced verbatim
 * rather than "corrected"; the body is zero.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_ASSOC_H
#define MARVELL_MV_ASSOC_H

#include "marvell/mv_mlan.h"

/* 802.11 element ids used here. */
#define MV_EID_SSID          0u
#define MV_EID_SUPP_RATES    1u
#define MV_EID_DS_PARAMS     3u
#define MV_EID_CF_PARAMS     4u
#define MV_EID_RSN           48u

#define MV_TLV_TYPE_AUTH_TYPE  0x011fu  /* PROPRIETARY_TLV_BASE_ID + 31 */

#define MV_AUTH_OPEN_SYSTEM  0u
#define MV_AUTH_SHARED_KEY   1u

/* join.c:17 -- bits we must never echo back from the beacon. */
#define MV_CAPINFO_MASK      0x25ffu

/* Fixed part of host_cmd_ds_802_11_associate (fw.h:1180-1187). */
#define MV_ASSOC_FIXED_LEN   13u
#define MV_ASSOC_RSN_IE_LEN  20u
#define MV_ASSOC_CHAN_TLV_LEN 11u
#define MV_ASSOC_MAX_IE_LEN  160u
#define MV_CMD_ASSOCIATE_MAX_LEN (MV_CMD_HDR_LEN + MV_ASSOC_FIXED_LEN + \
                                  MV_ASSOC_MAX_IE_LEN)

#define MV_CMD_DEAUTH_LEN    16u   /* 8-byte header + mac[6] + reason */

typedef struct mv_assoc_params {
    uint8_t bssid[6];
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t channel;        /* 1..200, 0 is rejected */
    uint8_t radio_type;     /* 0 = 2.4 GHz (BG), 1 = 5 GHz (A) */
    uint16_t cap_info;      /* masked with MV_CAPINFO_MASK */
    uint16_t listen_interval;
    uint16_t beacon_period;
    uint8_t dtim_period;
    uint8_t auth_type;      /* MV_AUTH_OPEN_SYSTEM / MV_AUTH_SHARED_KEY */
    const uint8_t *rates;   /* supported-rates element body */
    uint8_t rates_len;      /* 1..32 */
    int wpa2;               /* append the WPA2-PSK/CCMP RSN element */
} mv_assoc_params_t;

/*
 * Builds ASSOCIATE.  Returns the number of bytes written (also the header's
 * size field) or a negative mv_status_t:
 *   MV_EINVAL  NULL argument, ssid_len > 32, channel 0, rates_len 0 or > 32,
 *              rates NULL, bssid NULL, unknown auth_type
 *   MV_ENOSPC  cap too small; nothing is written
 *
 * The host allocates MV_CMD_ASSOCIATE_MAX_LEN or checks the return value;
 * it never has to predict the exact size.
 */
int mv_cmd_802_11_associate(uint8_t *buf, size_t cap, uint16_t seq,
                            const mv_assoc_params_t *p);

/*
 * Builds DEAUTHENTICATE (station mode: disconnect from the current AP).
 * reason_code is passed through; 3 ("station leaving") is the usual value.
 */
int mv_cmd_802_11_deauthenticate(uint8_t *buf, size_t cap, uint16_t seq,
                                 const uint8_t *bssid, uint16_t reason_code);

/* Decoded associate response (ieee_types_assoc_rsp, fw.h:1189-1194). */
typedef struct mv_assoc_rsp {
    uint16_t cap_info;
    uint16_t status_code;   /* 0 = success, else an IEEE status code */
    uint16_t aid;           /* association id, masked with 0x3fff */
    const uint8_t *ie;      /* borrowed; NULL when the body has no IEs */
    size_t ie_len;
} mv_assoc_rsp_t;

/*
 * Parses the response body (bytes after the 8-byte command header).
 * MV_EBADMSG when the body is shorter than the fixed six bytes, or when the
 * header's status code is not accompanied by as many IE bytes as claimed --
 * a failed association is MV_OK with a non-zero status_code, not an error.
 */
mv_status_t mv_rsp_802_11_associate(const void *rsp, size_t len,
                                    mv_assoc_rsp_t *out);

#endif /* MARVELL_MV_ASSOC_H */
