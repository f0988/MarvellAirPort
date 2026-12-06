/*
 * MarvellAirPort - host command builders and response parsers.
 *
 * Every builder is pure and allocation free: it fills a caller-provided
 * buffer with one complete firmware command -- the 8-byte host command
 * header (mv_mlan.h) followed by the command payload -- and returns the
 * number of bytes written, which is also the value written into the
 * header's `size` field.  The caller prefixes the 4-byte PCIe interface
 * header afterwards (mv_mlan.h, mv_intf_hdr_write()).
 *
 * All builders return a negative mv_status_t on failure:
 *   MV_EINVAL  NULL buffer, malformed argument, unsupported key length
 *   MV_ENOSPC  cap is smaller than the command; nothing is written.  The
 *              command sizes never depend on runtime state, so a caller
 *              that needs them before allocating should use the
 *              MV_CMD_*_LEN constants below instead of probing.
 *
 * Wire layouts are transcribed from the Linux mwifiex reference sources in
 * _src/ (fw.h, sta_cmd.c, scan.c, cmdevt.c, init.c).  The comments in
 * src/core/mv_cmd.c carry the per-byte map and the exact reference lines;
 * this header only records the constants that a caller needs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_CMD_H
#define MARVELL_MV_CMD_H

#include "marvell/mv_mlan.h"

/* ---------------------------------------------------------------------
 * MV_CMD_MAC_CONTROL action bitmap (fw.h:466-473)
 *
 * A MAC_CONTROL command carries the complete desired state as a 32-bit
 * bitmap (HostCmd_ACT_MAC_*), not a delta.  keep this in sync with fw.h.
 * ------------------------------------------------------------------ */
#define MV_ACT_MAC_RX_ON                 0x00000001u  /* BIT(0)  */
#define MV_ACT_MAC_TX_ON                 0x00000002u  /* BIT(1)  */
#define MV_ACT_MAC_WEP_ENABLE            0x00000008u  /* BIT(3)  */
#define MV_ACT_MAC_ETHERNETII_ENABLE     0x00000010u  /* BIT(4)  */
#define MV_ACT_MAC_PROMISCUOUS_ENABLE    0x00000080u  /* BIT(7)  */
#define MV_ACT_MAC_ALL_MULTICAST_ENABLE  0x00000100u  /* BIT(8)  */
#define MV_ACT_MAC_ADHOC_G_PROTECTION_ON 0x00002000u  /* BIT(13) */
#define MV_ACT_MAC_DYNAMIC_BW_ENABLE     0x00010000u  /* BIT(16) */

/* BSS modes carried in the 802_11_SCAN payload (fw.h:475-476 for IBSS/ANY;
 * MWIFIEX_BSS_MODE_INFRA = 1, see scan.c mwifiex_config_scan bss_mode). */
#define MV_BSS_MODE_INFRA  1u
#define MV_BSS_MODE_IBSS   2u
#define MV_BSS_MODE_ANY    3u

/* ---------------------------------------------------------------------
 * 802_11_SCAN TLV constants
 * ------------------------------------------------------------------ */
#define MV_TLV_HDR_LEN                4u     /* struct mwifiex_ie_types_header */
#define MV_TLV_TYPE_CHANLIST          0x0101u  /* TLV_TYPE_CHANLIST, fw.h:155 */
#define MV_TLV_TYPE_WILDCARDSSID      0x0112u  /* fw.h:160 */

#define MV_CMD_SCAN_FIXED_LEN         7u   /* bss_mode + bssid[6], fw.h:1627 */
#define MV_CMD_SCAN_CHAN_ENTRY_LEN    7u   /* chan_scan_param_set, fw.h:796 */
#define MV_CMD_SCAN_2GHZ_MAX_CHANNEL  14u  /* 802.11b/g band edge           */
#define MV_CMD_SCAN_MAX_SSID_LEN      32u  /* IEEE80211_MAX_SSID_LEN        */
/* mwifiex splits a channel list into scan commands of at most this many
 * entries (MWIFIEX_MAX_CHANNELS_PER_SPECIFIC_SCAN, scan.c:987-999). */
#define MV_CMD_SCAN_MAX_CHANNELS      14u

#define MV_CMD_SCAN_RADIO_2GHZ        0u   /* HostCmd_SCAN_RADIO_TYPE_BG    */
#define MV_CMD_SCAN_RADIO_5GHZ        1u   /* HostCmd_SCAN_RADIO_TYPE_A     */

#define MV_CMD_SCAN_CHAN_MODE_PASSIVE        0x01u  /* BIT(0) PASSIVE_SCAN  */
#define MV_CMD_SCAN_CHAN_MODE_DISABLE_FILT   0x02u  /* BIT(1) DISABLE_CHAN_FILT */
#define MV_CMD_SCAN_CHAN_MODE_HIDDEN         0x10u  /* BIT(4) HIDDEN_SSID_REPORT */

/* Channel dwell times used by mwifiex for a user-supplied channel list:
 * MWIFIEX_ACTIVE_SCAN_CHAN_TIME = 40, MWIFIEX_PASSIVE_SCAN_CHAN_TIME = 110
 * (main.h:105-107).  A directed scan on one channel uses the active value. */
#define MV_CMD_SCAN_TIME_ACTIVE_MS    40u
#define MV_CMD_SCAN_TIME_PASSIVE_MS   110u

/*
 * One entry of a multi-channel scan request.  channel is the IEEE channel
 * number; passive selects the passive dwell and HIDDEN_SSID_REPORT;
 * dwell_ms == 0 asks for the mwifiex default (40 ms active, 110 ms
 * passive).  The band is inferred from the channel, exactly like the
 * single-channel builder.
 */
typedef struct mv_scan_chan {
    uint8_t  channel;
    uint8_t  passive;
    uint16_t dwell_ms;
} mv_scan_chan_t;

/* ---------------------------------------------------------------------
 * 802_11_KEY_MATERIAL v2 TLV constants
 *
 * mwifiex_ie_type_key_param_set_v2 (fw.h:1006-1020), used by
 * mwifiex_cmd_802_11_key_material_v2 (sta_cmd.c:626-786) for WPA2 CCMP.
 * ------------------------------------------------------------------ */
#define MV_TLV_TYPE_KEY_PARAM_V2 0x019cu /* TLV_TYPE_KEY_PARAM_V2, fw.h:198 */

#define MV_KEY_INDEX_MASK       0x000fu  /* KEY_INDEX_MASK, fw.h:101 */
#define MV_KEY_PARAMS_FIXED_LEN 10u      /* mac[6]+idx+type+key_info, fw.h:100 */

/* key_info bits, fw.h:104-110.  There is no CCMP bit: the cipher is
 * selected by key_type == MV_KEY_TYPE_ID_AES. */
#define MV_KEY_MCAST    0x0001u  /* BIT(0) group key              */
#define MV_KEY_UNICAST  0x0002u  /* BIT(1) pairwise key           */
#define MV_KEY_ENABLED  0x0004u  /* BIT(2) always set on install  */
#define MV_KEY_DEFAULT  0x0008u  /* BIT(3) default key            */
#define MV_KEY_TX_KEY   0x0010u  /* BIT(4) transmit key           */
#define MV_KEY_RX_KEY   0x0020u  /* BIT(5) receive key            */
#define MV_KEY_IGTK     0x0400u  /* BIT(10) BIP integrity key     */

#define MV_KEY_TYPE_ID_WEP   0u  /* KEY_TYPE_ID_WEP  */
#define MV_KEY_TYPE_ID_TKIP  1u  /* KEY_TYPE_ID_TKIP */
#define MV_KEY_TYPE_ID_AES   2u  /* KEY_TYPE_ID_AES  */

/* The two bitmaps an initial WPA2 install uses (see mv_cmd.c for the
 * derivation and the mwifiex lines):
 *   PTK: KEY_ENABLED | KEY_UNICAST | KEY_TX_KEY | KEY_RX_KEY | KEY_DEFAULT
 *   GTK: KEY_ENABLED | KEY_MCAST   |            KEY_RX_KEY | KEY_DEFAULT
 * mwifiex clears KEY_DEFAULT from a GTK only once wpa_is_gtk_set is true
 * (sta_cmd.c:757-759), and that flag is set by the *response* handler
 * (sta_cmdresp.c:602-634), so the install command itself still carries it. */
#define MV_KEY_INFO_PTK  (MV_KEY_ENABLED | MV_KEY_UNICAST | MV_KEY_TX_KEY | \
                          MV_KEY_RX_KEY | MV_KEY_DEFAULT)
#define MV_KEY_INFO_GTK  (MV_KEY_ENABLED | MV_KEY_MCAST | MV_KEY_RX_KEY | \
                          MV_KEY_DEFAULT)

/* struct mwifiex_aes_param is pn[WPA_PN_SIZE=8] + le16 key_len +
 * key[WLAN_KEY_LEN_CCMP_256=32] = 42 bytes (fw.h:988-992), so the TLV is
 * 4 + 10 + 42 = 56 bytes and the whole command is 8 + 2 + 56 = 66 bytes.
 * The 32-byte key array is always present on the wire even for a 16-byte
 * CCMP-128 key; mwifiex zeroes the TLV first and copies key_len bytes. */
#define MV_KEY_PN_LEN              8u   /* WPA_PN_SIZE, fw.h:99            */
#define MV_KEY_LEN_CCMP           16u   /* WLAN_KEY_LEN_CCMP (CCMP-128)    */
#define MV_KEY_AES_KEY_ARRAY_LEN  32u   /* WLAN_KEY_LEN_CCMP_256           */
#define MV_KEY_AES_PARAM_LEN      42u   /* pn + key_len + key[32]          */
#define MV_KEY_TLV_LEN            56u   /* header + fixed + aes param      */
#define MV_CMD_KEY_MATERIAL_LEN   66u   /* host header + action + TLV      */
#define MV_CMD_KEY_TLV_OFFSET     10u   /* 8-byte header + le16 action      */

/* ---------------------------------------------------------------------
 * MV_CMD_GET_HW_SPEC
 *
 * Command payload is struct host_cmd_ds_get_hw_spec (fw.h:1113-1135),
 * sizeof == 63 bytes: mwifiex_cmd_get_hw_spec() sets size to
 * S_DS_GEN + sizeof(hw_spec) = 71 (cmdevt.c:1454-1464).  mwifiex also
 * copies the driver's current MAC into permanent_addr at offset 8; this
 * builder has no MAC argument, so that field is sent as zero and the
 * firmware fills the real address into the response.
 * ------------------------------------------------------------------ */
#define MV_HW_SPEC_PAYLOAD_LEN  63u
#define MV_CMD_HW_SPEC_LEN      (MV_CMD_HDR_LEN + MV_HW_SPEC_PAYLOAD_LEN)

/* Payload offsets inside host_cmd_ds_get_hw_spec (fw.h:1113-1135).  These
 * are the fields the response parser reads; the struct is __packed, so the
 * offsets are exact for both request and response payloads. */
#define MV_HW_SPEC_OFF_MAC          8    /* permanent_addr[6]               */
#define MV_HW_SPEC_OFF_REGION       14   /* le16 region_code                */
#define MV_HW_SPEC_OFF_ANTENNA      16   /* le16 number_of_antenna          */
#define MV_HW_SPEC_OFF_FW_RELEASE   18   /* le32 fw_release_number          */
#define MV_HW_SPEC_OFF_FW_CAP       34   /* le32 fw_cap_info                */

/* ---------------------------------------------------------------------
 * Other command sizes
 * ------------------------------------------------------------------ */
#define MV_CMD_FUNC_LEN         8u    /* header only: no HostCmd_DS_FUNC_* */
#define MV_CMD_MAC_CONTROL_LEN  12u   /* host_cmd_ds_mac_control, fw.h:1165 */
#define MV_CMD_RSSI_INFO_LEN    40u   /* host_cmd_ds_802_11_rssi_info, fw.h:1137 */
#define MV_RSSI_DEFAULT_AVG_FACTOR 8u /* DEFAULT_{DATA,BCN}_AVG_FACTOR, main.h:92 */

/* ---------------------------------------------------------------------
 * Bring-up commands (PCIE_DESC_DETAILS, RECONFIGURE_TX_BUFF, PS_MODE_ENH)
 *
 * These three are the parts of mwifiex_sta_init_cmd() (sta_cmd.c:2356-2470)
 * that describe host resources rather than radio state, so they can be sent
 * by any port of the driver without adapter context.
 * ------------------------------------------------------------------ */

/* host_cmd_ds_pcie_details (fw.h:1050-1075): 11 le32 = 44 bytes, so the
 * command is 52 bytes.  Every address is published as a lo/hi pair even
 * though the 8897 is 32-bit DMA only. */
#define MV_CMD_PCIE_DESC_DETAILS_LEN 52u

typedef struct mv_pcie_desc {
    uint64_t txbd_addr;        /* TX descriptor ring DMA address        */
    uint32_t txbd_count;       /* entries in that ring (32)             */
    uint64_t rxbd_addr;        /* RX descriptor ring DMA address        */
    uint32_t rxbd_count;       /* entries in that ring (32)             */
    uint64_t evtbd_addr;       /* event descriptor ring DMA address     */
    uint32_t evtbd_count;      /* entries in that ring (8)              */
    uint64_t sleep_cookie_addr;/* host sleep cookie buffer              */
} mv_pcie_desc_t;

/* host_cmd_ds_txbuf_cfg (fw.h:1745-1750): action, buff_size, mp_end_port,
 * reserved3 = 8 bytes, so the command is 16.  mwifiex sets mp_end_port and
 * reserved3 to zero on PCIe (11n.c:202-227 leaves them untouched, and the
 * union is zeroed beforehand). */
#define MV_CMD_RECONFIGURE_TX_BUFF_LEN 16u

/* host_cmd_ds_802_11_ps_mode_enh (fw.h:1078-1085): action + a union that is
 * a le16 ps_bitmap when the action is one of the AUTO_PS values, so the
 * minimal command is 12 bytes.  mwifiex appends a PS_PARAM TLV only when
 * adapter->sleep_period.period is non-zero (cmdevt.c:1320-1340), which is
 * not the case for a default station bring-up. */
#define MV_CMD_PS_MODE_ENH_LEN  12u

/* ENH_PS_MODES, fw.h:1063-1071 */
#define MV_PS_ACTION_GET            0x0000u
#define MV_PS_ACTION_EN_PS          0x0001u
#define MV_PS_ACTION_DIS_PS         0x0002u
#define MV_PS_ACTION_EN_AUTO_DS     0x0003u
#define MV_PS_ACTION_DIS_AUTO_DS    0x0004u
#define MV_PS_ACTION_SLEEP_CONFIRM  0x0005u
#define MV_PS_ACTION_EN_AUTO_PS     0x00ffu
#define MV_PS_ACTION_DIS_AUTO_PS    0x00feu

/* BITMAP_STA_PS, fw.h:1071 */
#define MV_PS_BITMAP_STA_PS         0x0010u

/* host_cmd_ds_amsdu_aggr_ctrl (fw.h:1752-1756): action, enable,
 * curr_buf_size = 6 bytes, so the command is 14.  mwifiex_cmd_amsdu_aggr_ctrl
 * (11n.c:430-460) only writes curr_buf_size = 0 and lets the enable word be
 * whatever the caller asked for. */
#define MV_CMD_AMSDU_AGGR_CTRL_LEN  14u

/* ---------------------------------------------------------------------
 * mv_rsp_get_hw_spec(): decoded GET_HW_SPEC response.
 *
 * The wire response has no device-id or hardware-revision field anywhere
 * (fw.h:1113-1135; the Linux v3.10 and Marvell mlan sources agree), so
 * hw_dev_id and hw_rev are always zero.  They exist here so the bring-up
 * log can carry the PCI ids from mv_pcie.h without a second struct; do not
 * expect firmware to fill them.
 *
 * fw_release[] holds the four raw little-endian bytes of fw_release_number
 * as they appear on the wire; mv_get_le32(fw_release) reproduces the
 * numeric value, including the firmware API version in bits 16-23 that
 * mwifiex_ret_get_hw_spec() decodes (cmdevt.c:1532).
 * ------------------------------------------------------------------ */
typedef struct mv_hw_spec {
    uint8_t  fw_release[4];  /* fw_release_number, raw wire bytes at +18 */
    uint32_t hw_dev_id;      /* not in GET_HW_SPEC: always 0             */
    uint8_t  hw_rev;         /* not in GET_HW_SPEC: always 0             */
    uint32_t fw_cap_info;    /* FW_CAPINFO_* bitmap, le32 payload +34    */
    uint8_t  mac[6];         /* permanent_addr, payload +8               */
    uint8_t  num_of_antenna; /* le16 payload +16, low nibble             */
    uint32_t region_code;    /* le16 region_code, payload +14           */
} mv_hw_spec_t;

/* ---------------------------------------------------------------------
 * mv_rsp_rssi_info(): decoded 802_11_RSSI_INFO response.
 *
 * host_cmd_ds_802_11_rssi_info_rsp (fw.h:1145-1158) is 30 packed bytes:
 * le16 action, ndata, nbcn, then eight signal/noise readings as le16 and a
 * le64 beacon TSF.  mwifiex stores the readings in s16 fields
 * (main.h:558-562), so a negative dBm value is sign-extended here too.
 * The RSSI fields are data/beacon last and average; the NF fields are the
 * corresponding noise floors.
 * ------------------------------------------------------------------ */
#define MV_RSSI_INFO_RSP_LEN 30u

typedef struct mv_rssi_info {
    uint16_t action;
    uint16_t ndata;
    uint16_t nbcn;
    int16_t  data_rssi_last;
    int16_t  data_nf_last;
    int16_t  data_rssi_avg;
    int16_t  data_nf_avg;
    int16_t  bcn_rssi_last;
    int16_t  bcn_nf_last;
    int16_t  bcn_rssi_avg;
    int16_t  bcn_nf_avg;
    uint64_t tsf_bcn;
} mv_rssi_info_t;

/* ---- builders ---------------------------------------------------------
 *
 * All builders take the already-packed 16-bit sequence number
 * (mv_cmd_seq_encode()) and return the number of bytes written, or a
 * negative mv_status_t.  They never write outside [buf, buf + cap). */
int mv_cmd_func_init(uint8_t *buf, size_t cap, uint16_t seq);
int mv_cmd_func_shutdown(uint8_t *buf, size_t cap, uint16_t seq);
int mv_cmd_get_hw_spec(uint8_t *buf, size_t cap, uint16_t seq);
int mv_cmd_mac_control(uint8_t *buf, size_t cap, uint16_t seq, uint32_t action);

/*
 * GET/SET the current MAC address (HostCmd_CMD_802_11_MAC_ADDRESS, 0x004d).
 * The payload is action + the 6-byte address; for GET the firmware fills the
 * address into the response.  get may pass NULL, set requires a non-NULL
 * address.  Use mv_rsp_802_11_mac_address() to decode the reply.
 */
int mv_cmd_802_11_mac_address(uint8_t *buf, size_t cap, uint16_t seq,
                              uint16_t action, const uint8_t *mac);

/*
 * Replace the firmware multicast filter list (HostCmd_CMD_MAC_MULTICAST_ADR,
 * 0x0010).  count is 0..MV_CMD_MAC_MULTICAST_MAX; the list is count * 6
 * bytes and may be NULL when count is 0.  The wire command is
 * 8 + 4 + count * 6 bytes: action, count, then the addresses.
 */
#define MV_CMD_MAC_ADDRESS_LEN        16u  /* 8 header + action + mac[6]  */
#define MV_CMD_MAC_MULTICAST_FIXED_LEN 12u /* 8 header + action + count   */
#define MV_CMD_MAC_MULTICAST_MAX      32u  /* MWIFIEX_MAX_MULTICAST_LIST_SIZE */

int mv_cmd_mac_multicast_adr(uint8_t *buf, size_t cap, uint16_t seq,
                             uint16_t action, const uint8_t *list,
                             uint16_t count);

/*
 * One-channel scan of one SSID (directed if ssid_len != 0, wildcard
 * otherwise).  bss_mode is MV_BSS_MODE_INFRA / IBSS / ANY.  channel must
 * be 1..255; channels <= 14 are scanned on the 2.4 GHz radio, the rest on
 * the 5 GHz radio.
 *
 * This is a thin wrapper around mv_cmd_802_11_scan_multi() with one active
 * channel and no BSSID filter, kept for callers that scan a single channel.
 */
int mv_cmd_802_11_scan(uint8_t *buf, size_t cap, uint16_t seq,
                       const uint8_t *ssid, uint8_t ssid_len,
                       uint8_t bss_mode, uint8_t channel);

/*
 * Multi-channel scan: one WILDCARDSSID TLV plus a CHANLIST TLV holding
 * count entries (1..MV_CMD_SCAN_MAX_CHANNELS, matching mwifiex's
 * MWIFIEX_MAX_CHANNELS_PER_SPECIFIC_SCAN).  bssid is an optional 6-byte
 * filter copied into the fixed scan header (NULL means "no filter", all
 * zeros); mwifiex uses the same field for specific-BSSID scans.
 *
 * Each entry's passive flag sets PASSIVE_SCAN | HIDDEN_SSID_REPORT, while
 * active entries only set DISABLE_CHAN_FILT.  A zero dwell_ms selects the
 * mwifiex defaults (MV_CMD_SCAN_TIME_ACTIVE_MS / _PASSIVE_MS); min and max
 * scan time are both written from it, as scan.c:1097-1100 does.
 *
 * The command sets the scan configuration TLVs that do not depend on
 * adapter state.  It deliberately omits BSS_MODE, NUMPROBES, HT capability
 * and per-command rates, which mwifiex adds only for an extended-capable
 * adapter (fw_cap_info, band, rate table).
 */
int mv_cmd_802_11_scan_multi(uint8_t *buf, size_t cap, uint16_t seq,
                             const uint8_t *ssid, uint8_t ssid_len,
                             uint8_t bss_mode, const uint8_t *bssid,
                             const mv_scan_chan_t *chans, size_t count);
int mv_cmd_802_11_rssi_info(uint8_t *buf, size_t cap, uint16_t seq);

/*
 * Bring-up commands.  mv_cmd_pcie_desc_details() publishes the three host
 * descriptor rings and the host-sleep cookie buffer; it must be the first
 * command after the firmware is running.  mv_cmd_reconfigure_tx_buff() tells
 * the firmware how many bytes of TX buffers the host provides.
 * mv_cmd_ps_mode_enh() sets the power-save bitmap: pass
 * MV_PS_ACTION_EN_AUTO_PS + MV_PS_BITMAP_STA_PS to enable station power
 * save, or MV_PS_ACTION_DIS_AUTO_PS to leave it off.
 */
int mv_cmd_pcie_desc_details(uint8_t *buf, size_t cap, uint16_t seq,
                             const mv_pcie_desc_t *desc);
int mv_cmd_reconfigure_tx_buff(uint8_t *buf, size_t cap, uint16_t seq,
                               uint16_t buf_size);
int mv_cmd_ps_mode_enh(uint8_t *buf, size_t cap, uint16_t seq,
                       uint16_t action, uint16_t ps_bitmap);

/*
 * AMSDU aggregation control.  mwifiex sends this during station init with
 * the aggregation state it wants the firmware to keep; enable is the same
 * boolean the driver exposes as a knob (main.h MWIFIEX_SW_UAP_AMSDU etc.).
 * curr_buf_size is always zero on the wire.
 */
int mv_cmd_amsdu_aggr_ctrl(uint8_t *buf, size_t cap, uint16_t seq,
                           uint16_t action, uint16_t enable);

/*
 * WPA2 CCMP key install, v2 key-param-set TLV format.  key_len must be 16
 * (MV_KEY_LEN_CCMP); the wire key array is 32 bytes and is zero padded.
 * pn8 is the 8-byte PN field: CCMP only uses the low 6 bytes, so a caller
 * with a 6-byte PN must pass {p0..p5, 0, 0}.  NULL pn8 leaves the field
 * zero, matching mwifiex when is_rx_seq_valid is false.
 *
 * The PTK builder sets KEY_UNICAST | KEY_TX_KEY | KEY_RX_KEY; the GTK
 * builder uses the broadcast peer address and sets KEY_MCAST | KEY_RX_KEY.
 * Both set KEY_ENABLED and KEY_DEFAULT on the initial install.
 */
int mv_cmd_key_material_ptk(uint8_t *buf, size_t cap, uint16_t seq,
                            const uint8_t *peer, uint8_t key_idx,
                            const uint8_t *key, uint8_t key_len,
                            const uint8_t *pn8);
int mv_cmd_key_material_gtk(uint8_t *buf, size_t cap, uint16_t seq,
                            uint8_t key_idx, const uint8_t *key,
                            uint8_t key_len, const uint8_t *pn8);

/* ---- response parsers -------------------------------------------------
 *
 * Both take the response BODY, i.e. the bytes after the 8-byte host
 * command header, exactly like mv_scan_parse_response() in mv_scan.h.  A
 * caller that holds the full frame runs mv_cmd_response_check() first (it
 * validates command id / RET bit / size) and then passes resp + 8 and
 * len - 8. */
mv_status_t mv_rsp_get_hw_spec(const void *rsp, size_t len, mv_hw_spec_t *out);

/*
 * Decodes the 30-byte 802_11_RSSI_INFO response body.  Short frames return
 * MV_EBADMSG; a longer frame is accepted (the fixed fields are at the start).
 */
mv_status_t mv_rsp_rssi_info(const void *rsp, size_t len, mv_rssi_info_t *out);

/*
 * Decodes the MAC address reply into a 6-byte address.  The firmware echoes
 * the address for a GET; for a SET mwifiex still copies the echoed field
 * (sta_cmdresp.c:481-493).  The body must hold action + address.
 */
mv_status_t mv_rsp_802_11_mac_address(const void *rsp, size_t len,
                                      uint8_t mac[6]);

/*
 * MV_ENOTSUP always: mwifiex_ret_mac_control() ignores the response body
 * (its caller only checks the result code), so the firmware does not echo
 * the action bitmap.  *action is set to 0 when non-NULL.  Provided so the
 * command layer can treat both responses uniformly.
 */
mv_status_t mv_rsp_mac_control(const void *rsp, size_t len, uint32_t *action);

#endif /* MARVELL_MV_CMD_H */
