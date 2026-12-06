/*
 * MarvellAirPort - WPA2-PSK 4-Way Handshake (supplicant side).
 *
 * Protocol references:
 *   IEEE 802.11-2016 12.7.1.3   PTK derivation (PRF-512)
 *   IEEE 802.11-2016 12.7.1.2   passphrase -> PSK (PBKDF2, 4096 iterations)
 *   IEEE 802.11-2016 12.7.2     EAPOL-Key frame layout / Key Info bits
 *   IEEE 802.11-2016 12.7.6.2-5 4-Way Handshake messages 1-4
 *   IEEE 802.1X-2010 11.1.1     EAPOL frame header
 *   RFC 3394                    AES Key Wrap (GTK KDE inside message 3)
 *
 * The state machine only ever looks at the EAPOL-Key descriptor; EAPOL-Start
 * and EAPOL-Logoff are reported as not-applicable so the caller can keep
 * dispatching them elsewhere.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_wpa.h"

#include "marvell/mv_crypto.h"
#include "marvell/mv_types.h"

/* EAPOL header: version(1), type(1), body length(2). */
#define MV_EAPOL_HDR_LEN 4

/* EAPOL-Key descriptor without key data: 95 bytes (802.11-2016 12.7.2). */
#define MV_EAPOL_KEY_DESC_LEN 95
#define MV_EAPOL_KEY_MIN_LEN  (MV_EAPOL_HDR_LEN + MV_EAPOL_KEY_DESC_LEN)

#define MV_EAPOL_TYPE_KEY 3
#define MV_EAPOL_DESC_RSN 2

/* Byte offsets from the start of the EAPOL frame (802.11-2016 Figure 12-35). */
enum {
    MV_EOFF_VERSION     = 0,
    MV_EOFF_TYPE        = 1,
    MV_EOFF_BODY_LEN    = 2,
    MV_EOFF_DESC_TYPE   = 4,
    MV_EOFF_KEY_INFO    = 5,
    MV_EOFF_KEY_LEN     = 7,
    MV_EOFF_REPLAY      = 9,
    MV_EOFF_NONCE       = 17,
    MV_EOFF_IV          = 49,
    MV_EOFF_RSC         = 65,
    MV_EOFF_KEY_ID      = 73,
    MV_EOFF_MIC         = 81,
    MV_EOFF_DATA_LEN    = 97,
    MV_EOFF_DATA        = 99
};

/* Key Info bits, big-endian word (802.11-2016 12.7.2 Figure 12-35). */
#define MV_WPA_KEY_VERSION_MASK  0x0007u
#define MV_WPA_KEY_VERSION_2     0x0002u /* HMAC-SHA1-AES, i.e. CCMP */
#define MV_WPA_KEY_PAIRWISE      0x0008u
#define MV_WPA_KEY_INSTALL       0x0040u
#define MV_WPA_KEY_ACK           0x0080u
#define MV_WPA_KEY_MIC           0x0100u
#define MV_WPA_KEY_SECURE        0x0200u
#define MV_WPA_KEY_REQUEST       0x0800u
#define MV_WPA_KEY_ENCRYPTED     0x1000u

/* KDE element (802.11-2016 12.7.2, Table 12-6). */
#define MV_KDE_ID   0xdd
#define MV_KDE_OUI0 0x00
#define MV_KDE_OUI1 0x0f
#define MV_KDE_OUI2 0xac

/*
 * RSN key data selector values.  1 = GTK and 9 = IGTK are the assigned
 * values (802.11-2016 Table 12-6).  The task's wire contract also names
 * 0x0F/0x10 for GTK and 0x0E for IGTK, which are not assigned in the
 * standard; they are accepted here as aliases so the module interoperates
 * with both conventions.  INFERRED (alias set) - standard 1/9 wins.
 */
#define MV_KDE_TYPE_GTK       1
#define MV_KDE_TYPE_IGTK      9
#define MV_KDE_TYPE_GTK_ALT1  0x0f
#define MV_KDE_TYPE_GTK_ALT2  0x10
#define MV_KDE_TYPE_IGTK_ALT  0x0e

/* IGTK KDE payload after OUI+type: KeyID[2] || IPN[6] || IGTK. */
#define MV_IGTK_KDE_PREFIX_LEN 8

/* Parsed view of one EAPOL-Key frame.  All pointers alias the input frame. */
typedef struct {
    uint16_t key_info;
    uint16_t key_len;
    uint64_t replay;
    const uint8_t *nonce;
    const uint8_t *mic;
    const uint8_t *key_data;
    size_t key_data_len;
    size_t frame_len;   /* declared EAPOL length, excluding link padding */
} mv_eapol_key_t;

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;

    for (i = 0; i < 8; i++)
        v = (v << 8) | (uint64_t)p[i];
    return v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;

    for (i = 7; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

/*
 * Structural validation only; descriptor semantics are checked by mv_wpa_rx.
 * The EAPOL body length covers the descriptor and key data only (802.1X-2010
 * 11.1.1), so any Ethernet padding past it is ignored for MIC computation.
 */
static mv_status_t parse_key(const uint8_t *frame, size_t len,
                             mv_eapol_key_t *k)
{
    size_t body;
    size_t kd_len;

    mv_memset(k, 0, sizeof(*k));
    if (len < MV_EAPOL_HDR_LEN)
        return MV_EBADMSG;
    /* 802.1X-2004 uses version 1, 802.1X-2010 uses 2; both carry the same
     * EAPOL-Key descriptor.  INFERRED: accept both. */
    if (frame[MV_EOFF_VERSION] != 1 && frame[MV_EOFF_VERSION] != 2)
        return MV_EBADMSG;
    if (frame[MV_EOFF_TYPE] != MV_EAPOL_TYPE_KEY)
        return MV_EBADMSG;

    body = get_be16(frame + MV_EOFF_BODY_LEN);
    if (body < MV_EAPOL_KEY_DESC_LEN || body > len - MV_EAPOL_HDR_LEN)
        return MV_EBADMSG;
    if (MV_EAPOL_HDR_LEN + body > MV_WPA_EAPOL_MAX)
        return MV_EBADMSG;

    k->frame_len = MV_EAPOL_HDR_LEN + body;
    k->key_info = get_be16(frame + MV_EOFF_KEY_INFO);
    k->key_len = get_be16(frame + MV_EOFF_KEY_LEN);
    k->replay = get_be64(frame + MV_EOFF_REPLAY);
    k->nonce = frame + MV_EOFF_NONCE;
    k->mic = frame + MV_EOFF_MIC;

    kd_len = get_be16(frame + MV_EOFF_DATA_LEN);
    if (kd_len != body - MV_EAPOL_KEY_DESC_LEN)
        return MV_EBADMSG;
    k->key_data_len = kd_len;
    k->key_data = frame + MV_EOFF_DATA;
    return MV_OK;
}

/*
 * MIC = HMAC-SHA1(KCK, EAPOL frame with the 16-byte MIC field zeroed)[0..15]
 * (802.11-2016 12.7.6.2).  Computed in three pieces so the frame itself is
 * not modified.
 */
static void compute_mic(const uint8_t kck[16], const uint8_t *frame,
                        size_t len, uint8_t out[MV_WPA_MIC_LEN])
{
    static const uint8_t zero[MV_WPA_MIC_LEN] = { 0 };
    mv_hmac_sha1_ctx hmac;
    uint8_t digest[MV_SHA1_DIGEST_LEN];

    mv_hmac_sha1_init(&hmac, kck, 16);
    mv_hmac_sha1_update(&hmac, frame, MV_EOFF_MIC);
    mv_hmac_sha1_update(&hmac, zero, sizeof(zero));
    /* Everything after the MIC field, including the 2-byte Key Data Length,
     * is covered by the MIC (802.11-2016 12.7.2). */
    mv_hmac_sha1_update(&hmac, frame + MV_EOFF_DATA_LEN,
                        len - MV_EOFF_DATA_LEN);
    mv_hmac_sha1_final(&hmac, digest);

    mv_memcpy(out, digest, MV_WPA_MIC_LEN);
    mv_memset(digest, 0, sizeof(digest));
}

static int mic_ok(const uint8_t kck[16], const uint8_t *frame, size_t len)
{
    uint8_t mic[MV_WPA_MIC_LEN];
    int ok;

    compute_mic(kck, frame, len, mic);
    ok = mv_const_time_eq(mic, frame + MV_EOFF_MIC, MV_WPA_MIC_LEN);
    mv_memset(mic, 0, sizeof(mic));
    return ok;
}

static mv_status_t tx(mv_wpa_ctx_t *w, const uint8_t *frame, size_t len)
{
    if (!w->send)
        return MV_EIO;
    return w->send(w->send_ctx, frame, len) == MV_OK ? MV_OK : MV_EIO;
}

/*
 * Message 2 (802.11-2016 12.7.6.3): Replay Counter from message 1, our
 * SNonce, Key Info {version 2, Pairwise, MIC}, Key Length 0 (hostapd and
 * wpa_supplicant both send 0 for RSN message 2), key data = the RSN IE from
 * message 1 copied verbatim.
 */
static mv_status_t build_m2(mv_wpa_ctx_t *w, const uint8_t *key_data,
                            size_t key_data_len)
{
    uint8_t *f = w->m2_frame;
    size_t total;

    if (key_data_len > MV_WPA_EAPOL_MAX - MV_EAPOL_KEY_MIN_LEN)
        return MV_EBADMSG;
    total = MV_EAPOL_KEY_MIN_LEN + key_data_len;
    mv_memset(f, 0, total);

    f[MV_EOFF_VERSION] = 2;
    f[MV_EOFF_TYPE] = MV_EAPOL_TYPE_KEY;
    put_be16(f + MV_EOFF_BODY_LEN, (uint16_t)(total - MV_EAPOL_HDR_LEN));
    f[MV_EOFF_DESC_TYPE] = MV_EAPOL_DESC_RSN;
    put_be16(f + MV_EOFF_KEY_INFO,
             MV_WPA_KEY_VERSION_2 | MV_WPA_KEY_PAIRWISE | MV_WPA_KEY_MIC);
    put_be16(f + MV_EOFF_KEY_LEN, 0);
    put_be64(f + MV_EOFF_REPLAY, w->replay);
    mv_memcpy(f + MV_EOFF_NONCE, w->snonce, MV_WPA_NONCE_LEN);
    put_be16(f + MV_EOFF_DATA_LEN, (uint16_t)key_data_len);
    if (key_data_len)
        mv_memcpy(f + MV_EOFF_DATA, key_data, key_data_len);

    compute_mic(w->keys.kck, f, total, f + MV_EOFF_MIC);
    w->m2_len = total;
    return MV_OK;
}

/* Message 1: ANonce, Replay Counter, ACK, no MIC (802.11-2016 12.7.6.2). */
static mv_status_t handle_m1(mv_wpa_ctx_t *w, const mv_eapol_key_t *k,
                             mv_wpa_result_t *result)
{
    mv_status_t rc;

    if (w->state == MV_WPA_KEY_READY || w->state == MV_WPA_DONE) {
        *result = MV_WPA_IGNORED;
        return MV_OK;
    }
    /* Version 2 is HMAC-SHA1-AES/CCMP; this driver has no TKIP path. */
    if ((k->key_info & MV_WPA_KEY_VERSION_MASK) != MV_WPA_KEY_VERSION_2)
        return MV_EBADMSG;

    w->m1_count++;

    if (w->state == MV_WPA_WAIT_M3 && k->replay == w->replay &&
        mv_memcmp(k->nonce, w->anonce, MV_WPA_NONCE_LEN) == 0) {
        /* Retransmission: same SNonce, so the cached message 2 is resent
         * unchanged (802.11-2016 12.7.6.2: the supplicant MUST retransmit
         * message 2 when message 1 is retried). */
        if (w->m2_len == 0)
            return MV_EBADMSG;
        rc = tx(w, w->m2_frame, w->m2_len);
        *result = (rc == MV_OK) ? MV_WPA_SENT_M2 : MV_WPA_ERROR;
        return rc;
    }

    w->replay = k->replay;
    mv_memcpy(w->anonce, k->nonce, MV_WPA_NONCE_LEN);
    if (!w->nonce)
        return MV_EINVAL;
    w->nonce(w->nonce_ctx, w->snonce);

    rc = mv_wpa_derive_ptk(w->pmk, w->aa, w->spa, w->anonce, w->snonce,
                           &w->keys);
    if (rc != MV_OK)
        return rc;
    rc = build_m2(w, k->key_data, k->key_data_len);
    if (rc != MV_OK)
        return rc;
    rc = tx(w, w->m2_frame, w->m2_len);
    if (rc != MV_OK) {
        *result = MV_WPA_ERROR;
        return rc;
    }
    w->state = MV_WPA_WAIT_M3;
    *result = MV_WPA_SENT_M2;
    return MV_OK;
}

/*
 * GTK/IGTK KDE parsing (802.11-2016 12.7.2).  Non-KDE elements in the key
 * data (typically the RSN IE) are skipped.  A malformed KDE is fatal for the
 * message, never silently ignored.
 */
static mv_status_t parse_kdes(mv_wpa_ctx_t *w, const uint8_t *p, size_t len)
{
    size_t off = 0;

    while (off < len) {
        uint8_t id;
        size_t elen;
        const uint8_t *body;

        if (len - off < 2)
            return MV_EBADMSG;
        id = p[off];
        elen = p[off + 1];
        if (elen > len - off - 2)
            return MV_EBADMSG;
        body = p + off + 2;
        off += 2 + elen;

        if (id != MV_KDE_ID)
            continue;
        if (elen < 4)
            return MV_EBADMSG;
        if (body[0] != MV_KDE_OUI0 || body[1] != MV_KDE_OUI1 ||
            body[2] != MV_KDE_OUI2)
            continue;

        switch (body[3]) {
        case MV_KDE_TYPE_GTK:
        case MV_KDE_TYPE_GTK_ALT1:
        case MV_KDE_TYPE_GTK_ALT2: {
            /* payload: KeyID/Tx(1), Reserved(1), GTK */
            uint8_t gtk_len;

            if (elen < 6)
                return MV_EBADMSG;
            gtk_len = (uint8_t)(elen - 6);
            if (gtk_len == 0 || gtk_len > MV_WPA_GTK_MAX)
                return MV_EBADMSG;
            w->keys.gtk_key_id = (uint8_t)(body[4] & 0x03);
            w->keys.gtk_len = gtk_len;
            mv_memcpy(w->keys.gtk, body + 6, gtk_len);
            w->keys.gtk_valid = 1;
            break;
        }
        case MV_KDE_TYPE_IGTK:
        case MV_KDE_TYPE_IGTK_ALT:
            /* payload: KeyID[2] || IPN[6] || IGTK; parsed for bounds but
             * intentionally not stored (no BIP in this driver). */
            if (elen < 4 + MV_IGTK_KDE_PREFIX_LEN)
                return MV_EBADMSG;
            break;
        default:
            break;
        }
    }
    return MV_OK;
}

/*
 * Message 3 (802.11-2016 12.7.6.4): Replay Counter must increase, ANonce
 * must match message 1's, MIC over the frame with the MIC field zeroed, then
 * the GTK KDE - encrypted with the KEK under RFC 3394 when the Encrypted Key
 * Data bit is set, plaintext otherwise.
 */
static mv_status_t handle_m3(mv_wpa_ctx_t *w, const mv_eapol_key_t *k,
                             const uint8_t *frame, mv_wpa_result_t *result,
                             uint8_t *plain, size_t plain_cap)
{
    size_t plain_len = 0;
    mv_status_t rc;

    *result = MV_WPA_ERROR;
    if (w->state != MV_WPA_WAIT_M3)
        return MV_ESTATE;
    if ((k->key_info & MV_WPA_KEY_VERSION_MASK) != MV_WPA_KEY_VERSION_2)
        return MV_EBADMSG;
    if (k->key_len != 16) {
        /* CCMP pairwise key length (802.11-2016 12.7.2); hostapd sets 16 in
         * both message 1 and message 3, wpa_supplicant refuses anything
         * else. */
        w->errors++;
        return MV_EBADMSG;
    }
    if (k->replay <= w->replay)
        return MV_ESTATE;
    if (mv_memcmp(k->nonce, w->anonce, MV_WPA_NONCE_LEN) != 0) {
        /* Message 3 must echo message 1's ANonce; otherwise the PTK we
         * derived cannot possibly be the AP's. */
        w->errors++;
        return MV_EBADMSG;
    }
    if (!mic_ok(w->keys.kck, frame, k->frame_len)) {
        w->errors++;
        return MV_EBADMSG;
    }

    w->keys.gtk_valid = 0;
    if (k->key_data_len == 0) {
        plain_len = 0;
    } else if (k->key_info & MV_WPA_KEY_ENCRYPTED) {
        /* RFC 3394 output is 8 bytes shorter than the wrapped input and the
         * wrapped form is at least 24 bytes. */
        if (k->key_data_len < 24 || (k->key_data_len % 8) != 0) {
            w->errors++;
            return MV_EBADMSG;
        }
        rc = mv_aes_unwrap_key(w->keys.kek, k->key_data, k->key_data_len,
                               plain, plain_cap, &plain_len);
        if (rc != MV_OK) {
            w->errors++;
            return MV_EBADMSG;
        }
    } else {
        if (k->key_data_len > plain_cap) {
            w->errors++;
            return MV_EBADMSG;
        }
        mv_memcpy(plain, k->key_data, k->key_data_len);
        plain_len = k->key_data_len;
    }

    rc = parse_kdes(w, plain, plain_len);
    if (rc != MV_OK) {
        w->errors++;
        return rc;
    }

    w->replay = k->replay;
    w->m3_count++;
    w->state = MV_WPA_KEY_READY;
    *result = MV_WPA_KEYS_READY;
    return MV_OK;
}

mv_status_t mv_wpa_pmk_from_passphrase(const uint8_t *pass, size_t pass_len,
                                       const uint8_t *ssid, size_t ssid_len,
                                       uint8_t pmk[MV_WPA_PMK_LEN])
{
    if (!pass || !ssid || !pmk)
        return MV_EINVAL;
    /* WPA passphrase constraints (IEEE 802.11-2016 12.7.1.2): 8..63
     * printable characters, SSID 1..32 octets. */
    if (pass_len < 8 || pass_len > 63)
        return MV_EINVAL;
    if (ssid_len < 1 || ssid_len > 32)
        return MV_EINVAL;
    return mv_pbkdf2_sha1(pass, pass_len, ssid, ssid_len, 4096, pmk,
                          MV_WPA_PMK_LEN);
}

mv_status_t mv_wpa_derive_ptk(const uint8_t pmk[MV_WPA_PMK_LEN],
                              const uint8_t aa[6], const uint8_t spa[6],
                              const uint8_t anonce[MV_WPA_NONCE_LEN],
                              const uint8_t snonce[MV_WPA_NONCE_LEN],
                              mv_wpa_keys_t *keys)
{
    /*
     * Data = min(AA,SPA) || max(AA,SPA) || min(ANonce,SNonce) ||
     *        max(ANonce,SNonce), compared as octet strings
     * (IEEE 802.11-2016 12.7.1.3).
     */
    uint8_t data[6 + 6 + MV_WPA_NONCE_LEN + MV_WPA_NONCE_LEN];
    uint8_t ptk[MV_WPA_PTK_LEN];
    int rc;

    if (!pmk || !aa || !spa || !anonce || !snonce || !keys)
        return MV_EINVAL;

    if (mv_memcmp(aa, spa, 6) <= 0) {
        mv_memcpy(data, aa, 6);
        mv_memcpy(data + 6, spa, 6);
    } else {
        mv_memcpy(data, spa, 6);
        mv_memcpy(data + 6, aa, 6);
    }
    if (mv_memcmp(anonce, snonce, MV_WPA_NONCE_LEN) <= 0) {
        mv_memcpy(data + 12, anonce, MV_WPA_NONCE_LEN);
        mv_memcpy(data + 12 + MV_WPA_NONCE_LEN, snonce, MV_WPA_NONCE_LEN);
    } else {
        mv_memcpy(data + 12, snonce, MV_WPA_NONCE_LEN);
        mv_memcpy(data + 12 + MV_WPA_NONCE_LEN, anonce, MV_WPA_NONCE_LEN);
    }

    rc = mv_wpa2_prf(pmk, MV_WPA_PMK_LEN, "Pairwise key expansion",
                     data, sizeof(data), ptk, sizeof(ptk));
    if (rc != MV_OK) {
        mv_memset(data, 0, sizeof(data));
        return MV_EINVAL;
    }

    mv_memset(keys, 0, sizeof(*keys));
    mv_memcpy(keys->kck, ptk, 16);
    mv_memcpy(keys->kek, ptk + 16, 16);
    mv_memcpy(keys->tk, ptk + 32, 16);

    mv_memset(ptk, 0, sizeof(ptk));
    mv_memset(data, 0, sizeof(data));
    return MV_OK;
}

mv_status_t mv_wpa_init(mv_wpa_ctx_t *w, const uint8_t pmk[MV_WPA_PMK_LEN],
                        const uint8_t aa[6], const uint8_t spa[6],
                        mv_wpa_send_fn send, void *send_ctx,
                        mv_wpa_nonce_fn nonce, void *nonce_ctx)
{
    if (!w || !pmk || !aa || !spa || !send || !nonce)
        return MV_EINVAL;

    mv_memset(w, 0, sizeof(*w));
    mv_memcpy(w->pmk, pmk, MV_WPA_PMK_LEN);
    mv_memcpy(w->aa, aa, 6);
    mv_memcpy(w->spa, spa, 6);
    w->send = send;
    w->send_ctx = send_ctx;
    w->nonce = nonce;
    w->nonce_ctx = nonce_ctx;
    w->state = MV_WPA_IDLE;
    return MV_OK;
}

mv_status_t mv_wpa_rx(mv_wpa_ctx_t *w, const uint8_t *frame, size_t len,
                      mv_wpa_result_t *result)
{
    mv_eapol_key_t k;
    mv_status_t rc;
    uint8_t plain[MV_WPA_EAPOL_MAX];

    if (!w || !frame || !result)
        return MV_EINVAL;
    *result = MV_WPA_IGNORED;

    if (len < 2)
        return MV_EBADMSG;
    /* EAPOL-Start / EAPOL-Logoff are valid but not ours. */
    if (frame[MV_EOFF_TYPE] != MV_EAPOL_TYPE_KEY)
        return MV_OK;

    rc = parse_key(frame, len, &k);
    if (rc != MV_OK)
        return rc;

    /* Only RSN (WPA2) descriptors are handled; WPA1 uses descriptor 254. */
    if (frame[MV_EOFF_DESC_TYPE] != MV_EAPOL_DESC_RSN)
        return MV_OK;

    /* EAPOL-Key Request frames (e.g. Michael error report) are not part of
     * the 4-way handshake. */
    if (k.key_info & MV_WPA_KEY_REQUEST)
        return MV_OK;
    /* Group-key handshake messages are not handled here. */
    if (!(k.key_info & MV_WPA_KEY_PAIRWISE))
        return MV_OK;

    if ((k.key_info & MV_WPA_KEY_ACK) && !(k.key_info & MV_WPA_KEY_MIC))
        return handle_m1(w, &k, result);
    if ((k.key_info & MV_WPA_KEY_ACK) && (k.key_info & MV_WPA_KEY_MIC))
        return handle_m3(w, &k, frame, result, plain, sizeof(plain));

    /* Anything else (message 2/4 arriving at the supplicant, or a frame
     * with neither ACK nor MIC) is not applicable. */
    return MV_OK;
}

mv_status_t mv_wpa_complete(mv_wpa_ctx_t *w)
{
    uint8_t frame[MV_EAPOL_KEY_MIN_LEN];
    mv_status_t rc;

    if (!w)
        return MV_EINVAL;
    if (w->state != MV_WPA_KEY_READY)
        return MV_ESTATE;

    /*
     * Message 4 (802.11-2016 12.7.6.5): 16-byte EAPOL header, no key data,
     * MIC set, ACK clear, Secure set (the PTK is about to be installed),
     * Replay Counter from message 3.
     */
    mv_memset(frame, 0, sizeof(frame));
    frame[MV_EOFF_VERSION] = 2;
    frame[MV_EOFF_TYPE] = MV_EAPOL_TYPE_KEY;
    put_be16(frame + MV_EOFF_BODY_LEN, MV_EAPOL_KEY_DESC_LEN);
    frame[MV_EOFF_DESC_TYPE] = MV_EAPOL_DESC_RSN;
    put_be16(frame + MV_EOFF_KEY_INFO,
             MV_WPA_KEY_VERSION_2 | MV_WPA_KEY_PAIRWISE |
             MV_WPA_KEY_MIC | MV_WPA_KEY_SECURE);
    put_be16(frame + MV_EOFF_KEY_LEN, 0);
    put_be64(frame + MV_EOFF_REPLAY, w->replay);
    put_be16(frame + MV_EOFF_DATA_LEN, 0);
    compute_mic(w->keys.kck, frame, sizeof(frame), frame + MV_EOFF_MIC);

    rc = tx(w, frame, sizeof(frame));
    if (rc != MV_OK)
        return rc;
    w->state = MV_WPA_DONE;
    return MV_OK;
}

void mv_wpa_reset(mv_wpa_ctx_t *w)
{
    if (!w)
        return;

    w->state = MV_WPA_IDLE;
    mv_memset(w->snonce, 0, sizeof(w->snonce));
    mv_memset(w->anonce, 0, sizeof(w->anonce));
    w->replay = 0;
    mv_memset(&w->keys, 0, sizeof(w->keys));
    mv_memset(w->m2_frame, 0, sizeof(w->m2_frame));
    w->m2_len = 0;
    w->m1_count = 0;
    w->m3_count = 0;
    w->errors = 0;
}
