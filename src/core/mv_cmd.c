/*
 * MarvellAirPort - host command builders and response parsers.
 *
 * Pure byte assembly, no allocation, no locking, no I/O: every function
 * below is a deterministic function of its arguments.  The wire layouts are
 * transcribed from the mwifiex reference driver in _src/; the per-byte maps
 * in the comments are the authority for this file and for tests/test_cmd.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_cmd.h"

/* ---- derived sizes, checked at compile time ---------------------------- */

/* struct host_cmd_ds_get_hw_spec: 4 le16 + mac[6] + le16 + le16 + le32 +
 * 3*le32 + le32 + le32 + u8 + le16 + le16 + 2*le32 + 2*le32 (fw.h:1113). */
MV_STATIC_ASSERT(MV_HW_SPEC_PAYLOAD_LEN == 63,
                 "host_cmd_ds_get_hw_spec must stay 63 packed bytes");

/* mwifiex_aes_param = pn[8] + le16 + key[32] (fw.h:988-992). */
MV_STATIC_ASSERT(MV_KEY_AES_PARAM_LEN == 42,
                 "mwifiex_aes_param must stay 42 packed bytes");

/* 8 (header) + 2 (action) + 4 (TLV header) + 10 (fixed) + 42 (aes). */
MV_STATIC_ASSERT(MV_CMD_KEY_MATERIAL_LEN == 66,
                 "v2 CCMP key install command is 66 bytes");

/* key_info bitmaps derived in mv_cmd.h, spelled out so a typo is caught. */
MV_STATIC_ASSERT(MV_KEY_INFO_PTK == 0x003eu, "PTK key_info must be 0x003e");
MV_STATIC_ASSERT(MV_KEY_INFO_GTK == 0x002du, "GTK key_info must be 0x002d");

/* ---------------------------------------------------------------------
 * Common prologue
 * ------------------------------------------------------------------ */
static int mv_cmd_begin(uint8_t *buf, size_t cap, size_t size,
                        uint16_t command, uint16_t seq_num)
{
    if (!buf)
        return MV_EINVAL;
    if (size < MV_CMD_HDR_LEN || size > MV_MLAN_MAX_CMD)
        return MV_EINVAL;
    if (cap < size)
        return MV_ENOSPC;

    /*
     * Zero the command first so every reserved/padding byte is
     * deterministic.  mwifiex relies on its command buffer being reused
     * and only zeroes the parts it cares about; the firmware ignores the
     * reserved fields either way, and zeroing lets the host tests compare
     * complete frames.
     */
    mv_memset(buf, 0, size);
    mv_cmd_hdr_write(buf, command, (uint16_t)size, seq_num);
    return (int)size;
}

/* ---------------------------------------------------------------------
 * FUNC_INIT / FUNC_SHUTDOWN
 *
 * mwifiex handles both in sta_cmd.c:2188-2197 by setting
 * cmd->size = cpu_to_le16(S_DS_GEN) -- there is no HostCmd_DS_FUNC_INIT
 * structure and no payload.  The firmware responds with the RET_BIT
 * command id and an empty body.
 * ------------------------------------------------------------------ */
int mv_cmd_func_init(uint8_t *buf, size_t cap, uint16_t seq)
{
    return mv_cmd_begin(buf, cap, MV_CMD_FUNC_LEN, MV_CMD_FUNC_INIT, seq);
}

int mv_cmd_func_shutdown(uint8_t *buf, size_t cap, uint16_t seq)
{
    return mv_cmd_begin(buf, cap, MV_CMD_FUNC_LEN, MV_CMD_FUNC_SHUTDOWN, seq);
}

/* ---------------------------------------------------------------------
 * GET_HW_SPEC (0x0003)
 *
 * mwifiex_cmd_get_hw_spec() (cmdevt.c:1454-1464) sends
 * S_DS_GEN + sizeof(struct host_cmd_ds_get_hw_spec) bytes and copies
 * priv->curr_addr into permanent_addr.  This builder has no MAC argument,
 * so the whole 63-byte payload is zero: permanent_addr is then filled by
 * the firmware into the response (mwifiex_ret_get_hw_spec(),
 * cmdevt.c:1655-1662, only trusts curr_addr when it is not 0xff).
 * ------------------------------------------------------------------ */
int mv_cmd_get_hw_spec(uint8_t *buf, size_t cap, uint16_t seq)
{
    return mv_cmd_begin(buf, cap, MV_CMD_HW_SPEC_LEN, MV_CMD_GET_HW_SPEC,
                        seq);
}

/* ---------------------------------------------------------------------
 * MAC_CONTROL (0x0028)
 *
 * Payload is struct host_cmd_ds_mac_control { __le32 action; }
 * (fw.h:1165-1167); mwifiex_cmd_mac_control() (sta_cmd.c:65-83) sends
 * S_DS_GEN + 4 bytes with the bitmap in little endian.  The response body
 * is empty; see mv_rsp_mac_control().
 *
 *   +0..7   host command header, size 12
 *   +8..11  action bitmap, le32
 * ------------------------------------------------------------------ */
int mv_cmd_mac_control(uint8_t *buf, size_t cap, uint16_t seq, uint32_t action)
{
    int rc = mv_cmd_begin(buf, cap, MV_CMD_MAC_CONTROL_LEN,
                          MV_CMD_MAC_CONTROL, seq);

    if (rc < 0)
        return rc;

    mv_put_le32(buf + MV_CMD_HDR_LEN, action);
    return rc;
}

/* ---------------------------------------------------------------------
 * 802_11_MAC_ADDRESS (0x004d)
 *
 * Payload is struct host_cmd_ds_802_11_mac_address { le16 action;
 * u8 mac_addr[6]; } (fw.h:1160-1163).  mwifiex_cmd_802_11_mac_address()
 * (sta_cmd.c:412-427) always sends 8 + 8 bytes and only fills mac_addr for
 * a SET; the zeroed GET payload is what the firmware answers with the
 * current address (sta_cmdresp.c:481-493 copies it unconditionally).
 * ------------------------------------------------------------------ */
int mv_cmd_802_11_mac_address(uint8_t *buf, size_t cap, uint16_t seq,
                              uint16_t action, const uint8_t *mac)
{
    int rc;

    if (action == MV_ACT_GEN_SET && mac == NULL)
        return MV_EINVAL;

    rc = mv_cmd_begin(buf, cap, MV_CMD_MAC_ADDRESS_LEN,
                      MV_CMD_802_11_MAC_ADDRESS, seq);
    if (rc < 0)
        return rc;

    mv_put_le16(buf + MV_CMD_HDR_LEN, action);
    if (mac != NULL)
        mv_memcpy(buf + MV_CMD_HDR_LEN + 2, mac, 6);
    return rc;
}

/* ---------------------------------------------------------------------
 * MAC_MULTICAST_ADR (0x0010)
 *
 * Payload is struct host_cmd_ds_mac_multicast_adr { le16 action;
 * le16 num_of_adrs; u8 mac_list[][6]; } (fw.h:1169-1173).
 * mwifiex_cmd_mac_multicast_adr() (sta_cmd.c:437-455) writes the action,
 * the count actually supplied, and exactly count addresses -- the struct's
 * fixed 32-entry array is not sent whole.
 * ------------------------------------------------------------------ */
int mv_cmd_mac_multicast_adr(uint8_t *buf, size_t cap, uint16_t seq,
                             uint16_t action, const uint8_t *list,
                             uint16_t count)
{
    size_t total;
    int rc;

    if (count > MV_CMD_MAC_MULTICAST_MAX)
        return MV_EINVAL;
    if (count != 0u && list == NULL)
        return MV_EINVAL;

    total = (size_t)MV_CMD_MAC_MULTICAST_FIXED_LEN + (size_t)count * 6u;
    rc = mv_cmd_begin(buf, cap, total, MV_CMD_MAC_MULTICAST_ADR, seq);
    if (rc < 0)
        return rc;

    mv_put_le16(buf + MV_CMD_HDR_LEN, action);
    mv_put_le16(buf + MV_CMD_HDR_LEN + 2, count);
    if (count != 0u)
        mv_memcpy(buf + MV_CMD_MAC_MULTICAST_FIXED_LEN, list,
                  (size_t)count * 6u);
    return rc;
}

/* ---------------------------------------------------------------------
 * 802_11_RSSI_INFO (0x00a4), action = get
 *
 * Payload is struct host_cmd_ds_802_11_rssi_info (fw.h:1137-1143):
 *   le16 action; le16 ndata; le16 nbcn; le16 reserved[9]; long long
 *   reserved_1;                        == 32 bytes, command 40 bytes.
 * mwifiex_cmd_802_11_rssi_info() (sta_cmd.c:34-56) fills ndata from
 * priv->data_avg_factor and nbcn from priv->bcn_avg_factor; both default
 * to DEFAULT_DATA_AVG_FACTOR / DEFAULT_BCN_AVG_FACTOR = 8 (main.h:92-93,
 * init.c:82-83), which is what we ask for.
 * ------------------------------------------------------------------ */
int mv_cmd_802_11_rssi_info(uint8_t *buf, size_t cap, uint16_t seq)
{
    int rc = mv_cmd_begin(buf, cap, MV_CMD_RSSI_INFO_LEN, MV_CMD_RSSI_INFO,
                          seq);

    if (rc < 0)
        return rc;

    mv_put_le16(buf + MV_CMD_HDR_LEN, MV_ACT_GEN_GET);
    mv_put_le16(buf + MV_CMD_HDR_LEN + 2, MV_RSSI_DEFAULT_AVG_FACTOR);
    mv_put_le16(buf + MV_CMD_HDR_LEN + 4, MV_RSSI_DEFAULT_AVG_FACTOR);
    return rc;
}

/* ---------------------------------------------------------------------
 * 802_11_SCAN (0x0006), one or more channels
 *
 * Payload starts with struct host_cmd_ds_802_11_scan (fw.h:1627-1631):
 *   u8 bss_mode; u8 bssid[6]; u8 tlv_buffer[];
 * i.e. 7 fixed bytes, then TLVs.  mwifiex_cmd_802_11_scan()
 * (scan.c:1594-1613) has the same fixed part and appends the configuration
 * TLVs built by mwifiex_config_scan() (scan.c:807-1119).  For a directed
 * scan of one SSID over count channels, the TLVs are:
 *
 *   mwifiex_ie_types_wildcard_ssid_params (fw.h:880-884):
 *     +0  le16 type = 0x0112 (TLV_TYPE_WILDCARDSSID)
 *     +2  le16 len  = 1 + ssid_len   (max_ssid_length counts too)
 *     +4  u8  max_ssid_length        = 0 for a directed SSID, 32 for an
 *                                      empty wildcard (scan.c:907-917)
 *     +5  u8  ssid[ssid_len]
 *
 *   mwifiex_ie_types_chan_list_param_set holding count chan_scan_param_set
 *   entries (fw.h:796-807):
 *     +0  le16 type = 0x0101 (TLV_TYPE_CHANLIST)
 *     +2  le16 len  = 7 * count (no alignment bytes)
 *     then per entry:
 *       +0  u8  radio_type       = 0 for ch <= 14, else 1 (fw.h:478-479).
 *                                mwifiex gets this from cfg80211's band via
 *                                mwifiex_band_to_radio_type() (join.c:1586-1600,
 *                                called from scan.c:1037-1038); this API takes
 *                                only a channel number, so the band is inferred
 *                                from the IEEE channel plan (1..14 = 2.4 GHz).
 *       +1  u8  chan_number
 *       +2  u8  chan_scan_mode_bitmap
 *       +3  le16 min_scan_time
 *       +5  le16 max_scan_time
 *
 * Mode and dwell follow the user-supplied channel path in mwifiex
 * (scan.c:1055-1101): DISABLE_CHAN_FILT is always set, a passive entry adds
 * PASSIVE_SCAN | HIDDEN_SSID_REPORT, and an unset dwell defaults to the
 * passive 110 ms or the active 40 ms respectively (main.h:105-107).  Both
 * min and max receive the same value.  mwifiex uses one dwell for the whole
 * batch; here each entry carries its own, which is what lets the caller mix
 * active and DFS channels in one command.
 *
 * bssid is the filter in the fixed header, not a TLV: mwifiex copies
 * adapter->specific_bssid into those six bytes (scan.c:873-880), and an
 * all-zero address means "no filter".  No BSSID TLV is ever emitted; mwifiex
 * adds one only for an extended-scan adapter with a specific BSSID
 * (scan.c:884-893).
 *
 * Deliberately absent (adapter-state dependent, see mv_cmd.h):
 *   - TLV_TYPE_BSS_MODE (0x01ce): only for ext_scan adapters
 *   - TLV_TYPE_NUMPROBES (0x0102): adapter->scan_probes
 *   - HT capability TLV and the per-command supported-rates TLV
 *     (scan.c:572-601, 1029-1041): band and rate table state
 * ------------------------------------------------------------------ */
int mv_cmd_802_11_scan_multi(uint8_t *buf, size_t cap, uint16_t seq,
                             const uint8_t *ssid, uint8_t ssid_len,
                             uint8_t bss_mode, const uint8_t *bssid,
                             const mv_scan_chan_t *chans, size_t count)
{
    size_t total, off;
    size_t i;
    int rc;

    if (ssid_len > MV_CMD_SCAN_MAX_SSID_LEN)
        return MV_EINVAL;
    if (ssid_len != 0u && !ssid)
        return MV_EINVAL;
    if (chans == NULL || count == 0u || count > MV_CMD_SCAN_MAX_CHANNELS)
        return MV_EINVAL;
    for (i = 0; i < count; i++) {
        if (chans[i].channel == 0u)
            return MV_EINVAL;
    }

    /* fixed part + SSID TLV (header + max_ssid_length + ssid) + chan TLV */
    total = (size_t)MV_CMD_HDR_LEN + MV_CMD_SCAN_FIXED_LEN +
            MV_TLV_HDR_LEN + 1u + (size_t)ssid_len +
            MV_TLV_HDR_LEN + (size_t)MV_CMD_SCAN_CHAN_ENTRY_LEN * count;

    rc = mv_cmd_begin(buf, cap, total, MV_CMD_802_11_SCAN, seq);
    if (rc < 0)
        return rc;

    buf[MV_CMD_HDR_LEN] = bss_mode;
    /* The firmware treats an all-zero address as "no filter"; mwifiex
     * copies the configured specific BSSID into the same six bytes
     * (scan.c:873-880). */
    if (bssid != NULL)
        mv_memcpy(buf + MV_CMD_HDR_LEN + 1, bssid, 6);

    off = (size_t)MV_CMD_HDR_LEN + MV_CMD_SCAN_FIXED_LEN;

    mv_put_le16(buf + off, MV_TLV_TYPE_WILDCARDSSID);
    mv_put_le16(buf + off + 2, (uint16_t)(1u + (uint16_t)ssid_len));
    buf[off + 4] = (uint8_t)(ssid_len != 0u ? 0u : MV_CMD_SCAN_MAX_SSID_LEN);
    if (ssid_len != 0u)
        mv_memcpy(buf + off + 5, ssid, ssid_len);

    off += MV_TLV_HDR_LEN + 1u + (size_t)ssid_len;

    mv_put_le16(buf + off, MV_TLV_TYPE_CHANLIST);
    mv_put_le16(buf + off + 2,
                (uint16_t)(MV_CMD_SCAN_CHAN_ENTRY_LEN * count));
    off += MV_TLV_HDR_LEN;

    for (i = 0; i < count; i++) {
        uint8_t mode = (uint8_t)MV_CMD_SCAN_CHAN_MODE_DISABLE_FILT;
        uint16_t dwell = chans[i].dwell_ms;
        uint8_t *entry = buf + off + (size_t)MV_CMD_SCAN_CHAN_ENTRY_LEN * i;

        entry[0] = (uint8_t)((chans[i].channel <= MV_CMD_SCAN_2GHZ_MAX_CHANNEL)
                                 ? MV_CMD_SCAN_RADIO_2GHZ
                                 : MV_CMD_SCAN_RADIO_5GHZ);
        entry[1] = chans[i].channel;
        if (chans[i].passive != 0u) {
            mode |= (uint8_t)(MV_CMD_SCAN_CHAN_MODE_PASSIVE |
                              MV_CMD_SCAN_CHAN_MODE_HIDDEN);
            if (dwell == 0u)
                dwell = (uint16_t)MV_CMD_SCAN_TIME_PASSIVE_MS;
        } else if (dwell == 0u) {
            dwell = (uint16_t)MV_CMD_SCAN_TIME_ACTIVE_MS;
        }
        entry[2] = mode;
        mv_put_le16(entry + 3, dwell);
        mv_put_le16(entry + 5, dwell);
    }
    return rc;
}

int mv_cmd_802_11_scan(uint8_t *buf, size_t cap, uint16_t seq,
                       const uint8_t *ssid, uint8_t ssid_len,
                       uint8_t bss_mode, uint8_t channel)
{
    mv_scan_chan_t chan;

    chan.channel = channel;
    chan.passive = 0;
    chan.dwell_ms = 0;
    return mv_cmd_802_11_scan_multi(buf, cap, seq, ssid, ssid_len, bss_mode,
                                    NULL, &chan, 1u);
}

/* ---------------------------------------------------------------------
 * 802_11_KEY_MATERIAL v2 (0x005e)
 *
 * Host command, 66 bytes total:
 *
 *   +0   le16 command  = 0x005e
 *   +2   le16 size     = 66
 *   +4   le16 seq_num
 *   +6   le16 result   = 0
 *   +8   le16 action   = HostCmd_ACT_GEN_SET (1)         sta_cmd.c:683
 *   +10  le16 TLV type = 0x019c (TLV_TYPE_KEY_PARAM_V2)  fw.h:198
 *   +12  le16 TLV len  = 52 = KEY_PARAMS_FIXED_LEN (10) +
 *                        sizeof(struct mwifiex_aes_param) (42), i.e. the
 *                        bytes after the 4-byte TLV header (fw.h:1006);
 *                        command size = 8 + 2 + 4 + 52 = 66
 *                        (sta_cmd.c:610-613)
 *   +14  u8   mac_addr[6]      peer (ff:ff:... for the GTK)
 *   +20  u8   key_idx & 0xf    sta_cmd.c:684
 *   +21  u8   key_type = 2 (KEY_TYPE_ID_AES)            sta_cmd.c:602
 *   +22  le16 key_info         bitmaps in mv_cmd.h
 *   +24  u8   aes.pn[8]        PN; mwifiex copies enc_key->pn_len bytes
 *                              (6 for CCMP) into this zeroed field
 *                              (sta_cmd.c:599-601).  This API takes the
 *                              full 8-byte PN, so callers zero-extend it.
 *   +32  le16 aes.key_len      = 16 for CCMP-128          sta_cmd.c:603
 *   +34  u8   aes.key[32]      key_len meaningful bytes, rest zero
 *
 * Every multi-byte field except the key material itself is little endian,
 * key_info included: mwifiex assigns it with cpu_to_le16() (sta_cmd.c:762)
 * after building the bitmap with plain C bit operations.
 *
 * key_info derivation, initial install (sta_cmd.c:686-687, 722-725,
 * 756-760): KEY_ENABLED always; broadcast peer -> KEY_MCAST | KEY_RX_KEY,
 * otherwise KEY_UNICAST | KEY_TX_KEY | KEY_RX_KEY; then KEY_DEFAULT while
 * !priv->wpa_is_gtk_set -- which is the state during the install command
 * itself, because the flag is only set by the command *response*
 * (mwifiex_ret_802_11_key_material_v2, sta_cmdresp.c:602-634).
 * ------------------------------------------------------------------ */

/* Shared builder: key_info and the peer address distinguish PTK from GTK. */
static int mv_cmd_key_material(uint8_t *buf, size_t cap, uint16_t seq,
                               const uint8_t *peer, uint8_t key_idx,
                               const uint8_t *key, uint8_t key_len,
                               const uint8_t *pn8, uint16_t key_info)
{
    uint8_t *tlv;
    int rc;

    if (!peer || !key)
        return MV_EINVAL;
    if (key_len != MV_KEY_LEN_CCMP)
        return MV_EINVAL;  /* this is the CCMP-128 builder only */

    rc = mv_cmd_begin(buf, cap, MV_CMD_KEY_MATERIAL_LEN,
                      MV_CMD_802_11_KEY_MATERIAL, seq);
    if (rc < 0)
        return rc;

    mv_put_le16(buf + MV_CMD_HDR_LEN, MV_ACT_GEN_SET);

    tlv = buf + MV_CMD_KEY_TLV_OFFSET;
    mv_put_le16(tlv, MV_TLV_TYPE_KEY_PARAM_V2);
    mv_put_le16(tlv + 2, (uint16_t)(MV_KEY_TLV_LEN - MV_TLV_HDR_LEN));
    mv_memcpy(tlv + 4, peer, 6);
    tlv[10] = (uint8_t)(key_idx & MV_KEY_INDEX_MASK);
    tlv[11] = (uint8_t)MV_KEY_TYPE_ID_AES;
    mv_put_le16(tlv + 12, key_info);

    /* mwifiex zeroes the TLV and then copies enc_key->pn_len bytes into the
     * 8-byte pn field (sta_cmd.c:599-601, 665-666).  This API always copies
     * the full 8-byte PN, and leaves the field zero when the caller has no
     * receive sequence (pn8 == NULL, mirroring !is_rx_seq_valid). */
    if (pn8)
        mv_memcpy(tlv + 14, pn8, MV_KEY_PN_LEN);

    mv_put_le16(tlv + 22, (uint16_t)key_len);
    mv_memcpy(tlv + 24, key, key_len);
    return rc;
}

int mv_cmd_key_material_ptk(uint8_t *buf, size_t cap, uint16_t seq,
                            const uint8_t *peer, uint8_t key_idx,
                            const uint8_t *key, uint8_t key_len,
                            const uint8_t *pn8)
{
    return mv_cmd_key_material(buf, cap, seq, peer, key_idx, key, key_len,
                               pn8, (uint16_t)MV_KEY_INFO_PTK);
}

int mv_cmd_key_material_gtk(uint8_t *buf, size_t cap, uint16_t seq,
                            uint8_t key_idx, const uint8_t *key,
                            uint8_t key_len, const uint8_t *pn8)
{
    static const uint8_t broadcast[6] = { 0xff, 0xff, 0xff,
                                          0xff, 0xff, 0xff };

    return mv_cmd_key_material(buf, cap, seq, broadcast, key_idx, key,
                               key_len, pn8, (uint16_t)MV_KEY_INFO_GTK);
}

/* ---------------------------------------------------------------------
 * Response parsers
 * ------------------------------------------------------------------ */

/*
 * GET_HW_SPEC response body (struct host_cmd_ds_get_hw_spec, fw.h:1113).
 *
 * mwifiex_ret_get_hw_spec() (cmdevt.c:1487-1666) takes
 * resp_size = le16(resp->size) - S_DS_GEN and, when it is larger than the
 * fixed struct, walks the optional TLVs (fw.h:1100-1111: API revision,
 * hotfix version, max connections) with tlv_len = 4 + le16(tlv->len) as
 * long as at least a header is left (cmdevt.c:1543-1555).  We do the same
 * validation but expose only the fixed fields.
 *
 * The fixed tail is NOT a permanent-address tail: permanent_addr is a
 * fixed 6-byte field at payload +8 (fw.h:1118) and the variable part is
 * the TLV list after +63.
 *
 * Note the 32-bit hardware device id and revision that the API struct
 * carries are not part of this response at all; nothing in fw.h or in
 * mwifiex_ret_get_hw_spec() reads them, so they are reported as zero.
 */
static uint64_t cmd_get_le64(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;

    return (uint64_t)b[0] | ((uint64_t)b[1] << 8) |
           ((uint64_t)b[2] << 16) | ((uint64_t)b[3] << 24) |
           ((uint64_t)b[4] << 32) | ((uint64_t)b[5] << 40) |
           ((uint64_t)b[6] << 48) | ((uint64_t)b[7] << 56);
}

mv_status_t mv_rsp_get_hw_spec(const void *rsp, size_t len, mv_hw_spec_t *out)
{
    const uint8_t *b = (const uint8_t *)rsp;
    size_t off;

    if (!b || !out)
        return MV_EINVAL;
    if (len < MV_HW_SPEC_PAYLOAD_LEN)
        return MV_EBADMSG;

    /* Optional TLV tail: each header must fit and declare a body that fits.
     * A partial trailing header is a malformed frame, same as mwifiex
     * treating it as the end of the list. */
    off = MV_HW_SPEC_PAYLOAD_LEN;
    while (off < len) {
        size_t tlv_len;

        if (len - off < MV_TLV_HDR_LEN)
            return MV_EBADMSG;
        tlv_len = MV_TLV_HDR_LEN + (size_t)mv_get_le16(b + off + 2);
        if (tlv_len > len - off)
            return MV_EBADMSG;
        off += tlv_len;
    }

    mv_memcpy(out->fw_release, b + MV_HW_SPEC_OFF_FW_RELEASE,
              sizeof(out->fw_release));
    out->hw_dev_id = 0;
    out->hw_rev = 0;
    out->fw_cap_info = mv_get_le32(b + MV_HW_SPEC_OFF_FW_CAP);
    mv_memcpy(out->mac, b + MV_HW_SPEC_OFF_MAC, sizeof(out->mac));
    out->num_of_antenna =
        (uint8_t)(mv_get_le16(b + MV_HW_SPEC_OFF_ANTENNA) & 0x000fu);
    out->region_code = mv_get_le16(b + MV_HW_SPEC_OFF_REGION);
    return MV_OK;
}

/* ---------------------------------------------------------------------
 * 802_11_RSSI_INFO response parser
 *
 * host_cmd_ds_802_11_rssi_info_rsp (fw.h:1145-1158), 30 packed bytes:
 *   +0 action, +2 ndata, +4 nbcn, then eight s16 readings:
 *   data_rssi_last, data_nf_last, data_rssi_avg, data_nf_avg,
 *   bcn_rssi_last, bcn_nf_last, bcn_rssi_avg, bcn_nf_avg,
 *   and a le64 tsf_bcn at +22.
 * mwifiex reads each reading as a signed value (main.h:558-562); a
 * physical RSSI is negative dBm, so no conversion beyond sign extension is
 * wanted here.
 * ------------------------------------------------------------------ */
mv_status_t mv_rsp_rssi_info(const void *rsp, size_t len, mv_rssi_info_t *out)
{
    const uint8_t *b = (const uint8_t *)rsp;

    if (!b || !out)
        return MV_EINVAL;
    if (len < MV_RSSI_INFO_RSP_LEN)
        return MV_EBADMSG;

    out->action = mv_get_le16(b + 0);
    out->ndata = mv_get_le16(b + 2);
    out->nbcn = mv_get_le16(b + 4);
    out->data_rssi_last = (int16_t)mv_get_le16(b + 6);
    out->data_nf_last = (int16_t)mv_get_le16(b + 8);
    out->data_rssi_avg = (int16_t)mv_get_le16(b + 10);
    out->data_nf_avg = (int16_t)mv_get_le16(b + 12);
    out->bcn_rssi_last = (int16_t)mv_get_le16(b + 14);
    out->bcn_nf_last = (int16_t)mv_get_le16(b + 16);
    out->bcn_rssi_avg = (int16_t)mv_get_le16(b + 18);
    out->bcn_nf_avg = (int16_t)mv_get_le16(b + 20);
    out->tsf_bcn = cmd_get_le64(b + 22);
    return MV_OK;
}

/* ---------------------------------------------------------------------
 * 802_11_MAC_ADDRESS response parser
 *
 * The body is the same action + address layout as the request
 * (fw.h:1160-1163); mwifiex_ret_802_11_mac_address() copies the six bytes
 * into priv->curr_addr without checking the action
 * (sta_cmdresp.c:481-493).
 * ------------------------------------------------------------------ */
mv_status_t mv_rsp_802_11_mac_address(const void *rsp, size_t len,
                                      uint8_t mac[6])
{
    const uint8_t *b = (const uint8_t *)rsp;

    if (!b || !mac)
        return MV_EINVAL;
    if (len < 8u)
        return MV_EBADMSG;

    mv_memcpy(mac, b + 2, 6);
    return MV_OK;
}

/* ---------------------------------------------------------------------
 * PCIE_DESC_DETAILS (0x00fa)
 *
 * Payload is struct host_cmd_ds_pcie_details (fw.h:2167-2189), eleven
 * little-endian 32-bit words in this order:
 *
 *   +0  txbd_addr_lo     +4  txbd_addr_hi     +8  txbd_count
 *   +12 rxbd_addr_lo     +16 rxbd_addr_hi     +20 rxbd_count
 *   +24 evtbd_addr_lo    +28 evtbd_addr_hi    +32 evtbd_count
 *   +36 sleep_cookie_lo  +40 sleep_cookie_hi
 *
 * mwifiex_cmd_pcie_host_spec() (sta_cmd.c:1214-1245) fills the same fields
 * from pcie_service_card and reports size = S_DS_GEN + 44.  The 8897 is
 * 32-bit DMA only (fw.h's own PCIe quirks), but the hi words are still part
 * of the wire format, so a 64-bit address here simply contributes zero in
 * the hi word.
 *
 * This is the FIRST command of mwifiex_sta_init_cmd() for PCIe
 * (sta_cmd.c:2360-2370), sent before FUNC_INIT: the firmware needs the ring
 * addresses before it can acknowledge anything.
 * ------------------------------------------------------------------ */
int mv_cmd_pcie_desc_details(uint8_t *buf, size_t cap, uint16_t seq,
                             const mv_pcie_desc_t *d)
{
    int rc;
    uint8_t *p;

    if (!d)
        return MV_EINVAL;

    rc = mv_cmd_begin(buf, cap, MV_CMD_PCIE_DESC_DETAILS_LEN,
                      MV_CMD_PCIE_DESC_DETAILS, seq);
    if (rc < 0)
        return rc;

    p = buf + MV_CMD_HDR_LEN;
    mv_put_le32(p + 0, (uint32_t)(d->txbd_addr & 0xffffffffu));
    mv_put_le32(p + 4, (uint32_t)(d->txbd_addr >> 32));
    mv_put_le32(p + 8, d->txbd_count);
    mv_put_le32(p + 12, (uint32_t)(d->rxbd_addr & 0xffffffffu));
    mv_put_le32(p + 16, (uint32_t)(d->rxbd_addr >> 32));
    mv_put_le32(p + 20, d->rxbd_count);
    mv_put_le32(p + 24, (uint32_t)(d->evtbd_addr & 0xffffffffu));
    mv_put_le32(p + 28, (uint32_t)(d->evtbd_addr >> 32));
    mv_put_le32(p + 32, d->evtbd_count);
    mv_put_le32(p + 36, (uint32_t)(d->sleep_cookie_addr & 0xffffffffu));
    mv_put_le32(p + 40, (uint32_t)(d->sleep_cookie_addr >> 32));
    return rc;
}

/* ---------------------------------------------------------------------
 * RECONFIGURE_TX_BUFF (0x00d9)
 *
 * Payload is struct host_cmd_ds_txbuf_cfg (fw.h:1745-1750):
 *   +0 action (SET = 1)   +2 buff_size (le16)
 *   +4 mp_end_port        +6 reserved3      (both zero on PCIe)
 *
 * mwifiex_cmd_recfg_tx_buf() (11n.c:202-227) writes only action and
 * buff_size and lets the zeroed union cover the rest, so mp_end_port and
 * reserved3 go out as zero.  The value comes from adapter->tx_buf_size,
 * which the interface layer sizes from the host's TX buffer area.
 * ------------------------------------------------------------------ */
int mv_cmd_reconfigure_tx_buff(uint8_t *buf, size_t cap, uint16_t seq,
                               uint16_t buf_size)
{
    int rc;
    uint8_t *p;

    rc = mv_cmd_begin(buf, cap, MV_CMD_RECONFIGURE_TX_BUFF_LEN,
                      MV_CMD_RECONFIGURE_TX_BUFF, seq);
    if (rc < 0)
        return rc;

    p = buf + MV_CMD_HDR_LEN;
    mv_put_le16(p + 0, MV_ACT_GEN_SET);
    mv_put_le16(p + 2, buf_size);
    /* mp_end_port and reserved3 stay zero. */
    return rc;
}

/* ---------------------------------------------------------------------
 * 802_11_PS_MODE_ENH (0x00e4)
 *
 * Payload is struct host_cmd_ds_802_11_ps_mode_enh (fw.h:1078-1085):
 * a le16 action followed by a union whose le16 ps_bitmap member is the one
 * used for the AUTO_PS actions.  mwifiex_cmd_802_11_ps_mode_enh()
 * (cmdevt.c:1290-1350) appends struct mwifiex_ie_types_ps_param (a 4-byte
 * TLV header plus seven le16 values) only when the caller passes a
 * non-NULL sleep_period with a non-zero period; the plain call site in
 * mwifiex_sta_init_cmd() (sta_cmd.c:2440-2446) passes NULL, so the
 * command is exactly 12 bytes.
 *
 * That call site enables PS by default (EN_AUTO_PS with BITMAP_STA_PS).
 * Power save is a behaviour choice, not a protocol requirement, and it
 * interacts with the sleep-confirm path that the driver does not implement
 * yet, so the bring-up below defaults to DIS_AUTO_PS and leaves the switch
 * to the caller.
 * ------------------------------------------------------------------ */
int mv_cmd_ps_mode_enh(uint8_t *buf, size_t cap, uint16_t seq,
                       uint16_t action, uint16_t ps_bitmap)
{
    int rc;
    uint8_t *p;

    rc = mv_cmd_begin(buf, cap, MV_CMD_PS_MODE_ENH_LEN,
                      MV_CMD_802_11_PS_MODE_ENH, seq);
    if (rc < 0)
        return rc;

    p = buf + MV_CMD_HDR_LEN;
    mv_put_le16(p + 0, action);
    mv_put_le16(p + 2, ps_bitmap);
    return rc;
}

/* ---------------------------------------------------------------------
 * AMSDU_AGGR_CTRL (0x00df)
 *
 * Payload is struct host_cmd_ds_amsdu_aggr_ctrl (fw.h:1752-1756):
 *   +0 action (le16)  +2 enable (le16)  +4 curr_buf_size (le16)
 *
 * mwifiex_cmd_amsdu_aggr_ctrl() (11n.c:430-460) writes curr_buf_size = 0 in
 * both the SET and GET paths.  The station init path sends it with
 * adapter->amsdu_aggr_ctrl.enable, i.e. the driver's aggregation policy.
 * ------------------------------------------------------------------ */
int mv_cmd_amsdu_aggr_ctrl(uint8_t *buf, size_t cap, uint16_t seq,
                           uint16_t action, uint16_t enable)
{
    int rc;
    uint8_t *p;

    rc = mv_cmd_begin(buf, cap, MV_CMD_AMSDU_AGGR_CTRL_LEN,
                      MV_CMD_AMSDU_AGGR_CTRL, seq);
    if (rc < 0)
        return rc;

    p = buf + MV_CMD_HDR_LEN;
    mv_put_le16(p + 0, action);
    mv_put_le16(p + 2, enable);
    mv_put_le16(p + 4, 0);      /* curr_buf_size: firmware owned */
    return rc;
}

/*
 * MAC_CONTROL response: there is nothing to parse.  mwifiex's
 * wlan_ret_mac_control() (sta_cmdresp.c) does not look at the body, and
 * mwifiex_cmd_mac_control() never asks for the action back, so the
 * firmware response is an empty command header.  Kept for symmetry with
 * mv_rsp_get_hw_spec(); a caller that needs the bitmap must remember what
 * it sent.
 */
mv_status_t mv_rsp_mac_control(const void *rsp, size_t len, uint32_t *action)
{
    (void)rsp;
    (void)len;

    if (action)
        *action = 0;
    return MV_ENOTSUP;
}
