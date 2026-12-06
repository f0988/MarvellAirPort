/*
 * MarvellAirPort - MLAN host command framing.
 *
 * Every unit exchanged with the firmware is framed twice:
 *
 *   PCIe interface header (4 bytes, added in place before DMA):
 *       le16 total_len        whole packet length, this header included
 *       le16 type             MV_TYPE_CMD / MV_TYPE_DATA / MV_TYPE_EVENT
 *
 * The length field counts the header itself. That is not a guess: the
 * reference driver writes skb->len with the header already pushed
 * (pcie.c:1741) and the receive path takes the same field to be the total
 * frame length before peeling the header off (pcie.c:1571-1583).
 *
 *   Firmware command header `host_cmd_ds_command` (8 bytes):
 *       le16 command          command id, RET_BIT set in responses
 *       le16 size             whole command, header included
 *       le16 seq_num          sequence, bss number and bss type packed
 *       le16 result           0 = success
 *
 * Layout transcribed from mwifiex fw.h:1037 and pcie.c:1439/1741.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_MLAN_H
#define MARVELL_MV_MLAN_H

#include "marvell/mv_types.h"

#define MV_INTF_HDR_LEN     4
#define MV_TYPE_DATA        0x0000
#define MV_TYPE_CMD         0x0001
#define MV_TYPE_EVENT       0x0003

#define MV_CMD_HDR_LEN      8
#define MV_MLAN_MAX_CMD     2048   /* fw limit for one host command */
#define MV_CMD_TIMEOUT_MS   10000

#define MV_CMD_ID_MASK      0x0fff
#define MV_CMD_RET_BIT      0x8000
#define MV_CMD_RESULT_OK    0x0000

/* Command ids we actually issue, all confirmed in mwifiex fw.h. */
#define MV_CMD_MAC_MULTICAST_ADR    0x0010
#define MV_CMD_GET_HW_SPEC          0x0003
#define MV_CMD_802_11_SCAN          0x0006
#define MV_CMD_802_11_ASSOCIATE     0x0012
#define MV_CMD_802_11_SNMP_MIB      0x0016
#define MV_CMD_802_11_DEAUTHENTICATE 0x0024
#define MV_CMD_MAC_CONTROL          0x0028
#define MV_CMD_802_11_MAC_ADDRESS   0x004d
#define MV_CMD_802_11_KEY_MATERIAL  0x005e
#define MV_CMD_FUNC_INIT            0x00a9
#define MV_CMD_FUNC_SHUTDOWN        0x00aa
#define MV_CMD_RSSI_INFO            0x00a4
#define MV_CMD_VERSION_EXT          0x0097
#define MV_CMD_802_11_PS_MODE_ENH   0x00e4
#define MV_CMD_PCIE_DESC_DETAILS    0x00fa
#define MV_CMD_RECONFIGURE_TX_BUFF  0x00d9
#define MV_CMD_AMSDU_AGGR_CTRL      0x00df
#define MV_CMD_802_11D_DOMAIN_INFO  0x005b

/* Generic action codes used in the first le16 of most command payloads. */
#define MV_ACT_GEN_GET        0x0000
#define MV_ACT_GEN_SET        0x0001
#define MV_ACT_BITWISE_SET    0x0002
#define MV_ACT_BITWISE_CLR    0x0003
#define MV_ACT_GEN_REMOVE     0x0004

typedef struct mv_cmd_hdr {
    uint16_t command;
    uint16_t size;
    uint16_t seq_num;
    uint16_t result;
} mv_cmd_hdr_t;

/* total_len includes the 4-byte header. */
void mv_intf_hdr_write(uint8_t *buf, uint16_t total_len, uint16_t type);
uint16_t mv_intf_hdr_len(const uint8_t *buf);          /* total, header included */
uint16_t mv_intf_hdr_payload_len(const uint8_t *buf);  /* total - 4, or 0 */
uint16_t mv_intf_hdr_type(const uint8_t *buf);

void mv_cmd_hdr_write(uint8_t *buf, uint16_t command, uint16_t size,
                      uint16_t seq_num);
void mv_cmd_hdr_read(const uint8_t *buf, mv_cmd_hdr_t *out);

uint16_t mv_cmd_seq_encode(uint8_t seq, uint8_t bss_num, uint8_t bss_type);
void mv_cmd_seq_decode(uint16_t seq_num, uint8_t *seq, uint8_t *bss_num,
                       uint8_t *bss_type);

/*
 * Validates a command response body (interface header already removed):
 *   MV_OK       - well formed, matches expected_cmd, result == 0
 *   MV_EBADMSG  - too short, wrong command, size inconsistent
 *   MV_EIO      - firmware reported a non-zero result (*result_out holds it)
 */
mv_status_t mv_cmd_response_check(const void *resp, size_t len,
                                  uint16_t expected_cmd, uint16_t *result_out);

#endif /* MARVELL_MV_MLAN_H */
