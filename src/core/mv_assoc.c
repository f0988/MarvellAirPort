/*
 * MarvellAirPort - association and deauthentication commands.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_assoc.h"

#include "marvell/mv_cmd.h"   /* MV_TLV_TYPE_CHANLIST */

/* 4-byte IE/TLV header shared by every element in this command. */
#define TLV_HDR 4u

static size_t put_tlv_hdr(uint8_t *buf, uint16_t type, uint16_t len)
{
    mv_put_le16(buf, type);
    mv_put_le16(buf + 2, len);
    return TLV_HDR;
}

int mv_cmd_802_11_associate(uint8_t *buf, size_t cap, uint16_t seq,
                            const mv_assoc_params_t *p)
{
    size_t off;
    size_t total;

    if (buf == NULL || p == NULL || p->ssid_len > sizeof(p->ssid) ||
        p->channel == 0u || p->rates == NULL || p->rates_len == 0u ||
        p->rates_len > 32u)
        return MV_EINVAL;
    if (p->auth_type != MV_AUTH_OPEN_SYSTEM &&
        p->auth_type != MV_AUTH_SHARED_KEY)
        return MV_EINVAL;

    total = (size_t)MV_CMD_HDR_LEN + MV_ASSOC_FIXED_LEN +
            (TLV_HDR + p->ssid_len) +          /* SSID         */
            (TLV_HDR + 1u) +                   /* DS params    */
            (TLV_HDR + 8u) +                   /* CF params    */
            (TLV_HDR + p->rates_len) +         /* supported rates */
            (TLV_HDR + 2u) +                   /* auth type    */
            MV_ASSOC_CHAN_TLV_LEN;             /* channel list */
    if (p->wpa2)
        total += TLV_HDR + MV_ASSOC_RSN_IE_LEN;

    if (total > MV_MLAN_MAX_CMD)
        return MV_EINVAL;
    if (cap < total)
        return MV_ENOSPC;

    mv_memset(buf, 0, total);
    mv_cmd_hdr_write(buf, MV_CMD_802_11_ASSOCIATE, (uint16_t)total, seq);

    off = MV_CMD_HDR_LEN;
    mv_memcpy(buf + off, p->bssid, 6);
    off += 6;
    mv_put_le16(buf + off, (uint16_t)(p->cap_info & MV_CAPINFO_MASK));
    off += 2;
    mv_put_le16(buf + off, p->listen_interval);
    off += 2;
    mv_put_le16(buf + off, p->beacon_period);
    off += 2;
    buf[off] = p->dtim_period;
    off += 1;

    off += put_tlv_hdr(buf + off, MV_EID_SSID, p->ssid_len);
    mv_memcpy(buf + off, p->ssid, p->ssid_len);
    off += p->ssid_len;

    off += put_tlv_hdr(buf + off, MV_EID_DS_PARAMS, 1);
    buf[off] = p->channel;
    off += 1;

    /* Eight zero bytes: the reference emits sizeof(ieee_types_cf_param_set),
     * id and length included (join.c:430-433).  See the header note. */
    off += put_tlv_hdr(buf + off, MV_EID_CF_PARAMS, 8);
    off += 8;

    off += put_tlv_hdr(buf + off, MV_EID_SUPP_RATES, p->rates_len);
    mv_memcpy(buf + off, p->rates, p->rates_len);
    off += p->rates_len;

    off += put_tlv_hdr(buf + off, MV_TLV_TYPE_AUTH_TYPE, 2);
    mv_put_le16(buf + off, p->auth_type);
    off += 2;

    off += put_tlv_hdr(buf + off, MV_TLV_TYPE_CHANLIST, 7);
    buf[off] = p->channel;
    buf[off + 1] = p->radio_type;
    /* buf[off + 2..6] stay zero: scan mode and dwell times are irrelevant
     * for a join, and the reference memset()s the entry (join.c:498). */
    off += 7;

    if (p->wpa2) {
        uint8_t *ie;

        /* 20-byte body: version, group CCMP, one pairwise CCMP, one AKM PSK,
         * no capabilities.  This is exactly the element mwifiex copies out of
         * priv->wpa_ie (join.c:318-345), whose length byte is the body length. */
        off += put_tlv_hdr(buf + off, MV_EID_RSN, MV_ASSOC_RSN_IE_LEN);
        ie = buf + off;
        mv_put_le16(ie, 1);                 /* version */
        ie[2] = 0x00;                       /* group cipher: 00:0f:ac:04 */
        ie[3] = 0x0f;
        ie[4] = 0xac;
        ie[5] = 4;                          /* CCMP */
        mv_put_le16(ie + 6, 1);             /* one pairwise suite */
        ie[8] = 0x00;
        ie[9] = 0x0f;
        ie[10] = 0xac;
        ie[11] = 4;                         /* CCMP */
        mv_put_le16(ie + 12, 1);            /* one AKM suite */
        ie[14] = 0x00;
        ie[15] = 0x0f;
        ie[16] = 0xac;
        ie[17] = 2;                         /* PSK */
        mv_put_le16(ie + 18, 0);            /* no RSN capabilities */
        off += MV_ASSOC_RSN_IE_LEN;
    }

    if (off != total)
        return MV_EIO;  /* size computed above disagrees with what was written */

    return (int)total;
}

int mv_cmd_802_11_deauthenticate(uint8_t *buf, size_t cap, uint16_t seq,
                                 const uint8_t *bssid, uint16_t reason_code)
{
    if (buf == NULL || bssid == NULL)
        return MV_EINVAL;
    if (cap < MV_CMD_DEAUTH_LEN)
        return MV_ENOSPC;

    mv_memset(buf, 0, MV_CMD_DEAUTH_LEN);
    mv_cmd_hdr_write(buf, MV_CMD_802_11_DEAUTHENTICATE, MV_CMD_DEAUTH_LEN,
                     seq);
    mv_memcpy(buf + MV_CMD_HDR_LEN, bssid, 6);
    mv_put_le16(buf + MV_CMD_HDR_LEN + 6, reason_code);
    return (int)MV_CMD_DEAUTH_LEN;
}

mv_status_t mv_rsp_802_11_associate(const void *rsp, size_t len,
                                    mv_assoc_rsp_t *out)
{
    const uint8_t *p = (const uint8_t *)rsp;

    if (p == NULL || out == NULL)
        return MV_EINVAL;
    if (len < 6u)
        return MV_EBADMSG;

    out->cap_info = mv_get_le16(p);
    out->status_code = mv_get_le16(p + 2);
    out->aid = (uint16_t)(mv_get_le16(p + 4) & 0x3fffu);
    out->ie = len > 6u ? p + 6 : NULL;
    out->ie_len = len - 6u;

    /* A success response without IEs would leave the caller unable to learn
     * the AP's rates; the reference always sends them.  Report it rather than
     * silently proceeding with an empty capability set. */
    if (out->status_code == 0u && out->ie_len == 0u)
        return MV_EBADMSG;

    return MV_OK;
}
