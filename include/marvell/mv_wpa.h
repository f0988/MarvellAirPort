/*
 * MarvellAirPort - WPA2-PSK supplicant: the 4-way handshake.
 *
 * The firmware on the 88W8897 never sees the PMK.  WPA2 is host-side: the
 * host derives the PMK from the passphrase (or receives a raw PSK), runs
 * IEEE 802.11-2016 12.7.6.2-12.7.6.5 (4-Way Handshake) over EAPOL-Key
 * frames, and installs the resulting PTK/GTK through mv_cmd_key_material_*.
 *
 * This module is pure protocol state: no allocation, no I/O, no logging.
 * Frame transmission is delegated to a callback so the caller (kext or host
 * test) decides how EAPOL leaves the machine.
 *
 * Wire format (IEEE 802.1X-2010 11.1.1 Figure 11-1, IEEE 802.11-2016
 * 12.7.2 Figure 12-35):
 *   u8 version (2), u8 type (3 = EAPOL-Key), be16 body length,
 *   u8 descriptor_type (2 = RSN),
 *   be16 key_info, be16 key_length, be64 replay, u8 nonce[32],
 *   u8 iv[16], u8 rsc[8], u8 key_id[8], u8 mic[16], be16 key_data_len,
 *   u8 key_data[].
 * key_info bits (big-endian word): version 0-2, key type 3, install 6,
 * ack 7, mic 8, secure 9, error 10, request 11, encrypted key data 12.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MV_WPA_H
#define MV_WPA_H

#include <stddef.h>
#include <stdint.h>

#include "marvell/mv_types.h"

#define MV_WPA_PMK_LEN    32
#define MV_WPA_PTK_LEN    48
#define MV_WPA_NONCE_LEN  32
#define MV_WPA_MIC_LEN    16
#define MV_WPA_GTK_MAX    32
#define MV_WPA_EAPOL_MAX  256

/* PTK = KCK || KEK || TK (IEEE 802.11-2016 12.7.1.3, CCMP). */
typedef struct mv_wpa_keys {
    uint8_t kck[16], kek[16], tk[16];
    uint8_t gtk[MV_WPA_GTK_MAX];
    uint8_t gtk_len;
    uint8_t gtk_key_id;
    int gtk_valid;
} mv_wpa_keys_t;

/* Passphrase -> PMK: PBKDF2-SHA1(pass, ssid, 4096, 32). */
mv_status_t mv_wpa_pmk_from_passphrase(const uint8_t *pass, size_t pass_len,
                                       const uint8_t *ssid, size_t ssid_len,
                                       uint8_t pmk[MV_WPA_PMK_LEN]);

/* IEEE 802.11-2016 12.7.1.3 PTK derivation for CCMP: PRF-512 with
 * "Pairwise key expansion", data = min(AA,SPA)||max(AA,SPA)||min(ANonce,SNonce)||max(ANonce,SNonce). */
mv_status_t mv_wpa_derive_ptk(const uint8_t pmk[MV_WPA_PMK_LEN],
                              const uint8_t aa[6], const uint8_t spa[6],
                              const uint8_t anonce[MV_WPA_NONCE_LEN],
                              const uint8_t snonce[MV_WPA_NONCE_LEN],
                              mv_wpa_keys_t *keys);

typedef mv_status_t (*mv_wpa_send_fn)(void *ctx, const uint8_t *frame, size_t len);
typedef void (*mv_wpa_nonce_fn)(void *ctx, uint8_t out[MV_WPA_NONCE_LEN]);

typedef enum mv_wpa_state {
    MV_WPA_IDLE = 0,
    MV_WPA_WAIT_M3,
    MV_WPA_KEY_READY,
    MV_WPA_DONE,
    MV_WPA_FAILED
} mv_wpa_state_t;

typedef enum mv_wpa_result {
    MV_WPA_IGNORED = 0,   /* frame not for us, or wrong state; host ignores */
    MV_WPA_SENT_M2 = 1,   /* message 1 handled, message 2 transmitted */
    MV_WPA_KEYS_READY = 2,/* message 3 verified; caller installs keys now */
    MV_WPA_ERROR = -1
} mv_wpa_result_t;

typedef struct mv_wpa_ctx {
    mv_wpa_state_t state;
    uint8_t pmk[MV_WPA_PMK_LEN];
    uint8_t aa[6], spa[6];
    uint8_t snonce[MV_WPA_NONCE_LEN];
    uint8_t anonce[MV_WPA_NONCE_LEN];
    uint64_t replay;              /* last accepted replay counter, big-endian on the wire */
    mv_wpa_keys_t keys;
    mv_wpa_send_fn send;
    void *send_ctx;
    mv_wpa_nonce_fn nonce;
    void *nonce_ctx;
    uint32_t m1_count, m3_count, errors;

    /*
     * Cached message 2, byte for byte.  A retransmitted message 1 must be
     * answered with the same SNonce and therefore the same MIC; caching the
     * built frame is cheaper and safer than re-deriving.  Internal - the
     * caller must not touch it.
     */
    uint8_t m2_frame[MV_WPA_EAPOL_MAX];
    size_t m2_len;
} mv_wpa_ctx_t;

/*
 * pmk is copied; aa is the AP (authenticator) MAC, spa the station MAC.
 * send and nonce must both be non-NULL.  On return the context is IDLE.
 */
mv_status_t mv_wpa_init(mv_wpa_ctx_t *w, const uint8_t pmk[MV_WPA_PMK_LEN],
                        const uint8_t aa[6], const uint8_t spa[6],
                        mv_wpa_send_fn send, void *send_ctx,
                        mv_wpa_nonce_fn nonce, void *nonce_ctx);

/*
 * Feeds one received EAPOL-Key frame (the whole 802.1X frame, i.e. starting
 * with the 2-byte EAPOL version):
 *   1 has handled it (see *result)
 *   0 has rejected it as not-applicable (result IGNORED, still MV_OK)
 *   <0 MV_EBADMSG for a malformed frame, MV_ESTATE for a frame valid but out
 *      of order (e.g. message 3 before message 1), MV_EIO if the send
 *      callback failed.
 *
 * M1 handling: replay counter and ANonce are recorded, SNonce comes from
 * nonce(), the PTK is derived and message 2 carries the RSN IE copied
 * verbatim from message 1's key data.
 * M3 handling: replay must increase, MIC must verify with the KCK, the
 * encrypted key data is unwrapped with the KEK (RFC 3394) and the GTK KDE
 * is stored.  The caller installs mv_wpa_keys_t, then calls mv_wpa_complete().
 */
mv_status_t mv_wpa_rx(mv_wpa_ctx_t *w, const uint8_t *frame, size_t len,
                      mv_wpa_result_t *result);

/* After the caller installed the PTK/GTK (mv_wpa_rx returned KEYS_READY),
 * transmits message 4 and moves to DONE. */
mv_status_t mv_wpa_complete(mv_wpa_ctx_t *w);

/* Forget the session (disconnect). Keeps pmk/aa/spa and the callbacks. */
void mv_wpa_reset(mv_wpa_ctx_t *w);

#endif /* MV_WPA_H */
