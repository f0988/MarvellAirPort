/*
 * MarvellAirPort - station connection state machine.
 *
 * See include/marvell/mv_station.h for the contract.  This file is the
 * implementation: selection policy, timers, backoff, and the ordering of the
 * key installation / link-up steps.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_station.h"

#include "marvell/mv_log.h"

/* ------------------------------------------------------------------ */
/* protocol constants not exported by the other headers               */
/* ------------------------------------------------------------------ */

/*
 * Suite selectors are the 4-byte OUI||type big-endian values mv_rsn_t keeps
 * verbatim (mv_scan.h documents CCMP as 0x000fac04; the others are IEEE
 * 802.11-2016 Table 9-131 for ciphers and Table 9-133 for AKMs).
 */
#define MV_STATION_SUITE_CCMP          0x000fac04u
#define MV_STATION_SUITE_TKIP          0x000fac02u
#define MV_STATION_AKM_8021X           0x000fac01u
#define MV_STATION_AKM_PSK             0x000fac02u
#define MV_STATION_AKM_PSK_SHA256      0x000fac06u
#define MV_STATION_AKM_SAE             0x000fac08u
#define MV_STATION_AKM_8021X_SUITE_B   0x000fac0cu
#define MV_STATION_AKM_OWE             0x000fac12u

/*
 * WLAN_EID_EXT_SUPP_RATES.  mv_scan.h exports the element ids the scan
 * parser needs; the extended rates element is only used here, so it is
 * local.  Value from _src/scan.c:1327.
 */
#define MV_STATION_EID_EXT_RATES       50u

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

static int station_valid(const mv_station_t *st)
{
    return st != NULL && st->magic == MV_STATION_MAGIC;
}

static uint32_t station_now(mv_station_t *st)
{
    return st->ops.now_ms(st->cfg_ctx);
}

static void station_set_state(mv_station_t *st, mv_station_state_t next)
{
    mv_station_state_t prev;

    if (st->state == next)
        return;
    prev = st->state;
    st->state = next;
    /* Transitions are the main diagnostic when a join misbehaves on
     * hardware; INFO keeps them visible without a debug build. */
    mv_logf(next == MV_STATION_FAILED ? MV_LOG_ERROR : MV_LOG_INFO,
            "station: %s -> %s", mv_station_state_name(prev),
            mv_station_state_name(next));
}

/*
 * Predicate run against the body of an element whose id already matched.
 * Returning 0 skips the element and keeps walking.
 */
typedef int (*station_ie_match_fn)(const uint8_t *body, uint8_t len);

/*
 * Finds the first IE with `id` in a scan entry, optionally constrained by
 * `match`.  MV_ENOTSUP when absent, MV_EBADMSG when the IE chain itself is
 * truncated.  One walker serves both lookups below so the traversal rules
 * (truncation is an error, an absent element is ENOTSUP) cannot drift apart.
 */
static mv_status_t station_find_ie_where(const mv_bss_t *bss, uint8_t id,
                                         station_ie_match_fn match,
                                         const uint8_t **body,
                                         uint8_t *body_len)
{
    size_t off = 0;
    uint8_t cur_id = 0;
    uint8_t cur_len = 0;
    const uint8_t *cur_body = NULL;

    for (;;) {
        mv_status_t rc = mv_ie_next(bss->ie, bss->ie_len, &off, &cur_id,
                                    &cur_body, &cur_len);

        if (rc != MV_OK)
            return rc;
        if (cur_id != id)
            continue;
        if (match != NULL && !match(cur_body, cur_len))
            continue;
        *body = cur_body;
        *body_len = cur_len;
        return MV_OK;
    }
}

static mv_status_t station_find_ie(const mv_bss_t *bss, uint8_t id,
                                   const uint8_t **body, uint8_t *body_len)
{
    return station_find_ie_where(bss, id, NULL, body, body_len);
}

/*
 * WPA1 vendor element: id 221, OUI 00:50:F2, type 1.  A plain
 * mv_ie_find(221, oui) cannot be used because WMM shares the OUI and only
 * the type byte distinguishes them (the reference checks the same four bytes
 * with has_vendor_hdr(), scan.c:186).
 */
static int station_is_wpa1(const uint8_t *body, uint8_t len)
{
    return len >= 4u && body[0] == 0x00u && body[1] == 0x50u &&
           body[2] == 0xf2u && body[3] == 0x01u;
}

static mv_status_t station_find_wpa1(const mv_bss_t *bss)
{
    const uint8_t *body = NULL;
    uint8_t body_len = 0;

    return station_find_ie_where(bss, MV_IE_VENDOR, station_is_wpa1, &body,
                                 &body_len);
}

static int station_suite_present(const uint32_t *suites, uint16_t count,
                                 uint32_t suite)
{
    uint16_t i;

    for (i = 0; i < count; i++) {
        if (suites[i] == suite)
            return 1;
    }
    return 0;
}

/*
 * Decides whether this BSS can be joined at all, and returns the rates to
 * advertise when it can.  This is the "refuse with a reason, never attempt
 * blindly" policy: only RSN with PSK + CCMP (pairwise and group) is
 * implemented.  WPA1, WPA3/SAE, OWE, enterprise, TKIP, PMF-required and open
 * networks each get their own reason so the log says what to fix.
 */
static mv_station_reason_t station_check_ap(const mv_bss_t *bss,
                                            const uint8_t **rates,
                                            uint8_t *rates_len)
{
    mv_rsn_t rsn;
    const uint8_t *body = NULL;
    uint8_t body_len = 0;
    mv_status_t rc;

    if (bss->bss_type != 0u)
        return MV_STATION_REASON_IBSS;
    /* mwifiex drops BSSes without a channel when it looks one up
     * (scan.c:1858-1911) because the association command cannot express it;
     * refuse here with the same effect but a clearer reason. */
    if (bss->channel == 0u)
        return MV_STATION_REASON_NO_CHANNEL;

    rc = station_find_ie(bss, MV_IE_RSN, &body, &body_len);
    if (rc == MV_EBADMSG)
        return MV_STATION_REASON_BAD_IE;
    if (rc != MV_OK) {
        /* No RSN element.  A WPA1 vendor element means WPA1-only; with
         * neither, the AP is open.  Both are refused: the station is told
         * which network to join and only WPA2-PSK is implemented. */
        rc = station_find_wpa1(bss);
        if (rc == MV_EBADMSG)
            return MV_STATION_REASON_BAD_IE;
        return rc == MV_OK ? MV_STATION_REASON_WPA1_ONLY
                           : MV_STATION_REASON_OPEN_NETWORK;
    }

    if (mv_rsn_parse(body, body_len, &rsn) != MV_OK || rsn.version != 1u)
        return MV_STATION_REASON_BAD_RSN;

    /* PMF required (802.11-2016 12.7.3): no management frame protection in
     * this driver, so the association would be dropped by the AP. */
    if ((rsn.rsn_caps & MV_RSN_CAP_MFPR) != 0u)
        return MV_STATION_REASON_MFP_REQUIRED;

    /* Pairwise suites come first: a TKIP-only AP also advertises a TKIP group
     * cipher, and "TKIP-only" is the more useful diagnosis than "group
     * cipher". */
    if (!station_suite_present(rsn.pairwise, rsn.pairwise_count,
                               MV_STATION_SUITE_CCMP)) {
        if (station_suite_present(rsn.pairwise, rsn.pairwise_count,
                                  MV_STATION_SUITE_TKIP))
            return MV_STATION_REASON_TKIP_ONLY;
        return MV_STATION_REASON_CIPHER_UNSUPPORTED;
    }
    if (rsn.group_cipher != MV_STATION_SUITE_CCMP)
        return MV_STATION_REASON_GROUP_CIPHER;

    if (!station_suite_present(rsn.akm, rsn.akm_count, MV_STATION_AKM_PSK)) {
        /* A WPA3-only AP advertises SAE (and often OWE); a WPA2/3 transition
         * AP advertises PSK as well and is accepted above. */
        if (station_suite_present(rsn.akm, rsn.akm_count,
                                  MV_STATION_AKM_SAE) ||
            station_suite_present(rsn.akm, rsn.akm_count,
                                  MV_STATION_AKM_OWE))
            return MV_STATION_REASON_SAE_ONLY;
        if (station_suite_present(rsn.akm, rsn.akm_count,
                                  MV_STATION_AKM_8021X) ||
            station_suite_present(rsn.akm, rsn.akm_count,
                                  MV_STATION_AKM_8021X_SUITE_B))
            return MV_STATION_REASON_ENTERPRISE;
        /*
         * PSK-SHA256 alone (AKM 6) changes the PTK derivation to the SHA-256
         * based KDF, which mv_wpa does not implement (it derives with the
         * SHA-1 PRF of 802.11-2016 12.7.1.3).  Refuse it instead of joining
         * and failing the MIC check.
         */
        return MV_STATION_REASON_AKM_UNSUPPORTED;
    }

    rc = station_find_ie(bss, MV_EID_SUPP_RATES, &body, &body_len);
    if (rc == MV_EBADMSG)
        return MV_STATION_REASON_BAD_IE;
    if (rc != MV_OK) {
        /* 5 GHz-only BSSes may carry the rates only in the extended
         * element. */
        rc = station_find_ie(bss, MV_STATION_EID_EXT_RATES, &body,
                             &body_len);
        if (rc == MV_EBADMSG)
            return MV_STATION_REASON_BAD_IE;
    }
    if (rc != MV_OK || body_len == 0u || body_len > MV_STATION_MAX_RATES)
        return MV_STATION_REASON_NO_RATES;

    *rates = body;
    *rates_len = body_len;
    return MV_STATION_REASON_NONE;
}

/* ------------------------------------------------------------------ */
/* Selection helpers - reduce cyclomatic complexity of station_select */
/* ------------------------------------------------------------------ */

/*
 * Check if BSS SSID matches the target SSID.
 * Hidden APs (empty SSID) can only match if BSSID is pinned.
 */
static int station_ssid_matches(const mv_bss_t *bss, const mv_station_t *st)
{
    if (bss->ssid_len == 0u)
        return st->bssid_pinned;
    
    return bss->ssid_len == st->ssid_len &&
           mv_memcmp(bss->ssid, st->ssid, st->ssid_len) == 0;
}

/*
 * Check if BSS BSSID matches the pinned BSSID (if any).
 * Returns 1 if no BSSID is pinned (all match), or if it matches.
 */
static int station_bssid_matches(const mv_bss_t *bss, const mv_station_t *st)
{
    if (!st->bssid_pinned)
        return 1;
    return mv_memcmp(bss->bssid, st->bssid, 6) == 0;
}

/*
 * Update best candidate if current BSS has stronger signal.
 */
static void station_update_best(const mv_bss_t *bss, int16_t rssi,
                                const uint8_t *rates, uint8_t rates_len,
                                const mv_bss_t **best, int16_t *best_rssi,
                                const uint8_t **best_rates, uint8_t *best_rates_len)
{
    *best = bss;
    *best_rssi = rssi;
    *best_rates = rates;
    *best_rates_len = rates_len;
}

/*
 * Chooses one entry from the scan list and fills the association parameters.
 * Deterministic: an exact SSID match is required, a pinned BSSID is an exact
 * filter with no fallback, and among acceptable candidates the highest RSSI
 * wins with the first entry winning ties (list order is the firmware's).
 *
 * Unacceptable candidates are skipped so a TKIP AP cannot shadow a CCMP AP
 * of the same SSID; if nothing is acceptable, the strongest refused
 * candidate's reason is reported, because that is the AP the user meant.
 */
static mv_station_reason_t station_select(mv_station_t *st,
                                          const mv_bss_t *list, size_t count,
                                          const mv_bss_t **chosen)
{
    const mv_bss_t *best = NULL;
    const uint8_t *best_rates = NULL;
    uint8_t best_rates_len = 0;
    int16_t best_rssi = 0;
    mv_station_reason_t refused_why = MV_STATION_REASON_NO_AP;
    int16_t refused_rssi = 0;
    int refused_seen = 0;
    int pinned_seen = 0;
    size_t ssid_matches = 0;
    size_t i;

    for (i = 0; i < count; i++) {
        const mv_bss_t *bss = &list[i];
        const uint8_t *rates = NULL;
        uint8_t rates_len = 0;
        mv_station_reason_t why;

        /* Filter: SSID must match (hidden APs need pinned BSSID) */
        if (!station_ssid_matches(bss, st))
            continue;
        
        ssid_matches++;

        /* Filter: BSSID must match (if pinned) */
        if (!station_bssid_matches(bss, st))
            continue;
        
        if (st->bssid_pinned)
            pinned_seen = 1;

        /* Check AP capabilities and supported rates */
        why = station_check_ap(bss, &rates, &rates_len);
        if (why != MV_STATION_REASON_NONE) {
            /* Track the best refusal reason */
            if (!refused_seen || bss->rssi > refused_rssi) {
                refused_seen = 1;
                refused_rssi = bss->rssi;
                refused_why = why;
            }
            continue;
        }
        
        /* Select AP with strongest signal */
        if (best == NULL || bss->rssi > best_rssi) {
            station_update_best(bss, bss->rssi, rates, rates_len,
                              &best, &best_rssi, &best_rates, &best_rates_len);
        }
    }

    if (best == NULL) {
        if (ssid_matches == 0)
            return MV_STATION_REASON_NO_AP;
        if (st->bssid_pinned && !pinned_seen)
            return MV_STATION_REASON_BSSID_MISMATCH;
        return refused_why;
    }

    mv_memset(&st->params, 0, sizeof(st->params));
    mv_memcpy(st->params.bssid, best->bssid, 6);
    mv_memcpy(st->params.ssid, st->ssid, st->ssid_len);
    st->params.ssid_len = st->ssid_len;
    st->params.channel = best->channel;
    /* MV_BAND_* and MV_RADIO_TYPE_* are the same wire values, but map them
     * explicitly so the two enums can diverge without a silent bug. */
    st->params.radio_type = best->band == MV_BAND_5GHZ ? MV_RADIO_TYPE_A
                                                       : MV_RADIO_TYPE_BG;
    st->params.cap_info = (uint16_t)(best->cap_info & MV_CAPINFO_MASK);
    st->params.listen_interval =
        st->cfg.listen_interval != 0u ? st->cfg.listen_interval
                                      : (uint16_t)MV_STATION_LISTEN_INTERVAL;
    st->params.beacon_period = best->beacon_period != 0u
                                   ? best->beacon_period
                                   : (uint16_t)MV_STATION_BEACON_PERIOD;
    /*
     * DTIM period stays 0.  mwifiex advances past the field without ever
     * assigning it (join.c:405-413) and the command buffer is zeroed, so the
     * firmware has always received 0 here; inventing a real value would be a
     * change in behaviour that no reference supports.
     */
    st->params.dtim_period = 0u;
    st->params.auth_type = MV_AUTH_OPEN_SYSTEM;
    st->params.rates = NULL;   /* replaced with st->rates at the call site */
    st->params.rates_len = best_rates_len;
    st->params.wpa2 = 1;
    mv_memcpy(st->rates, best_rates, best_rates_len);

    *chosen = best;
    return MV_STATION_REASON_NONE;
}

/* ------------------------------------------------------------------ */
/* teardown, failure and retry                                         */
/* ------------------------------------------------------------------ */

/*
 * Brings the link down and tells the caller to leave the AP.  Both ops are
 * best effort: their failure is counted and logged, but the machine still
 * forgets the link, because there is no other action available - keeping
 * link_up set after teardown would only make the next connect() skip a
 * needed set_link(false).
 */
static void station_teardown(mv_station_t *st, mv_station_reason_t reason)
{
    mv_status_t rc;

    if (st->link_up) {
        rc = st->ops.set_link(st->cfg_ctx, false, reason);
        st->link_up = false;
        if (rc != MV_OK) {
            st->stats.op_failures++;
            MV_LOGW("station: set_link(down) failed (%d)", (int)rc);
        }
    }
    if (st->have_ap) {
        rc = st->ops.disconnect(st->cfg_ctx, reason);
        st->have_ap = false;
        if (rc != MV_OK) {
            st->stats.op_failures++;
            MV_LOGW("station: disconnect failed (%d)", (int)rc);
        }
    }
    mv_wpa_reset(&st->wpa);
}

static uint32_t station_backoff_delay(uint32_t retries)
{
    uint32_t delay = MV_STATION_BACKOFF_INITIAL_MS;
    uint32_t i;

    /* retries is 1-based here and never exceeds MV_STATION_MAX_RETRIES, so
     * the shift stays well inside 32 bits; the loop is used rather than a
     * shift to keep the intent obvious. */
    for (i = 1u; i < retries; i++) {
        if (delay >= MV_STATION_BACKOFF_MAX_MS / 2u) {
            delay = MV_STATION_BACKOFF_MAX_MS;
            break;
        }
        delay *= 2u;
    }
    if (delay > MV_STATION_BACKOFF_MAX_MS)
        delay = MV_STATION_BACKOFF_MAX_MS;
    return delay;
}

/*
 * Common failure path: tear down, count, and either schedule a retry or park
 * in FAILED once the budget is spent.  Every failing event funnels through
 * here so there is exactly one place where retry bookkeeping lives.
 */
static void station_fail(mv_station_t *st, mv_station_reason_t reason,
                         uint32_t now_ms)
{
    station_teardown(st, reason);
    st->last_reason = reason;
    st->stats.failures++;

    if (st->retries >= MV_STATION_MAX_RETRIES) {
        MV_LOGE("station: giving up after %u attempts: %s",
                (unsigned)st->retries, mv_station_reason_name(reason));
        station_set_state(st, MV_STATION_FAILED);
        return;
    }

    st->retries++;
    st->backoff_ms = station_backoff_delay(st->retries);
    st->deadline_ms = now_ms + st->backoff_ms;
    MV_LOGW("station: %s, retry %u/%u in %u ms",
            mv_station_reason_name(reason), (unsigned)st->retries,
            (unsigned)MV_STATION_MAX_RETRIES, (unsigned)st->backoff_ms);
    station_set_state(st, MV_STATION_BACKOFF);
}

/* ------------------------------------------------------------------ */
/* wpa callbacks                                                       */
/* ------------------------------------------------------------------ */

static mv_status_t station_wpa_send(void *ctx, const uint8_t *frame, size_t len)
{
    mv_station_t *st = (mv_station_t *)ctx;

    return st->ops.send_eapol(st->cfg_ctx, frame, len);
}

static void station_wpa_nonce(void *ctx, uint8_t out[MV_WPA_NONCE_LEN])
{
    mv_station_t *st = (mv_station_t *)ctx;

    st->ops.get_random(st->cfg_ctx, out, MV_WPA_NONCE_LEN);
}

/* ------------------------------------------------------------------ */
/* steps of a connection                                               */
/* ------------------------------------------------------------------ */

static mv_status_t station_start_scan(mv_station_t *st, uint32_t now_ms)
{
    mv_status_t rc;

    st->deadline_ms = now_ms + MV_STATION_SCAN_TIMEOUT_MS;
    st->stats.scans++;
    station_set_state(st, MV_STATION_SCANNING);
    MV_LOGI("station: scanning for \"%.*s\"", (int)st->ssid_len,
            (const char *)st->ssid);

    rc = st->ops.scan(st->cfg_ctx, st->ssid, st->ssid_len);
    if (rc != MV_OK) {
        st->stats.op_failures++;
        MV_LOGW("station: scan op failed (%d)", (int)rc);
        station_fail(st, MV_STATION_REASON_SCAN_FAILED, now_ms);
    }
    return rc;
}

/*
 * Installs both keys.  The PN is eight zero octets: the host has no receive
 * sequence for a key it just derived, the reference never supplies one
 * (mwifiex only copies a PN when cfg80211 provides it), and a zero replay
 * counter is exactly "no protected frame seen yet" - the firmware accepts the
 * AP's first PN.
 */
static mv_status_t station_install_keys(mv_station_t *st, uint32_t now_ms)
{
    static const uint8_t pn[8] = { 0 };
    mv_status_t rc;

    rc = st->ops.install_ptk(st->cfg_ctx, st->params.bssid, st->wpa.keys.tk,
                             (uint8_t)sizeof(st->wpa.keys.tk), pn);
    if (rc != MV_OK) {
        st->stats.op_failures++;
        st->stats.key_failures++;
        MV_LOGW("station: install_ptk failed (%d)", (int)rc);
        station_fail(st, MV_STATION_REASON_KEY_INSTALL_FAILED, now_ms);
        return rc;
    }

    if (st->wpa.keys.gtk_valid) {
        rc = st->ops.install_gtk(st->cfg_ctx, st->wpa.keys.gtk_key_id,
                                 st->wpa.keys.gtk, st->wpa.keys.gtk_len, pn);
        if (rc != MV_OK) {
            st->stats.op_failures++;
            st->stats.key_failures++;
            MV_LOGW("station: install_gtk failed (%d), key id %u", (int)rc,
                    (unsigned)st->wpa.keys.gtk_key_id);
            station_fail(st, MV_STATION_REASON_KEY_INSTALL_FAILED, now_ms);
            return rc;
        }
    }
    return MV_OK;
}

/*
 * Final step of the handshake: M4, then link up.  CONNECTED is only reported
 * when every previous step succeeded, which is why this is a separate
 * function with a single exit into the CONNECTED transition.
 */
static mv_status_t station_finish_link(mv_station_t *st, uint32_t now_ms)
{
    mv_status_t rc;

    rc = mv_wpa_complete(&st->wpa);
    if (rc != MV_OK) {
        st->stats.op_failures++;
        if (rc == MV_EIO)
            st->stats.tx_failures++;
        MV_LOGW("station: message 4 not sent (%d)", (int)rc);
        station_fail(st, rc == MV_EIO ? MV_STATION_REASON_TX_FAILED
                                      : MV_STATION_REASON_INTERNAL,
                     now_ms);
        return rc;
    }

    rc = st->ops.set_link(st->cfg_ctx, true, MV_STATION_REASON_CONNECTED);
    if (rc != MV_OK) {
        st->stats.op_failures++;
        st->stats.link_up_failures++;
        MV_LOGE("station: set_link(up) failed (%d)", (int)rc);
        station_fail(st, MV_STATION_REASON_LINK_FAILED, now_ms);
        return rc;
    }

    st->link_up = true;
    st->retries = 0;
    st->backoff_ms = 0;
    st->last_reason = MV_STATION_REASON_CONNECTED;
    st->stats.links++;
    station_set_state(st, MV_STATION_CONNECTED);
    MV_LOGI("station: connected to %02x:%02x:%02x:%02x:%02x:%02x aid %u",
            (unsigned)st->params.bssid[0], (unsigned)st->params.bssid[1],
            (unsigned)st->params.bssid[2], (unsigned)st->params.bssid[3],
            (unsigned)st->params.bssid[4], (unsigned)st->params.bssid[5],
            (unsigned)st->aid);
    return MV_OK;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

const char *mv_station_state_name(mv_station_state_t state)
{
    switch (state) {
    case MV_STATION_IDLE:
        return "idle";
    case MV_STATION_SCANNING:
        return "scanning";
    case MV_STATION_SELECTING:
        return "selecting";
    case MV_STATION_ASSOCIATING:
        return "associating";
    case MV_STATION_HANDSHAKING:
        return "handshaking";
    case MV_STATION_CONNECTED:
        return "connected";
    case MV_STATION_DISCONNECTING:
        return "disconnecting";
    case MV_STATION_BACKOFF:
        return "backoff";
    case MV_STATION_FAILED:
        return "failed";
    }
    return "unknown";
}

const char *mv_station_reason_name(mv_station_reason_t reason)
{
    switch (reason) {
    case MV_STATION_REASON_NONE:
        return "none";
    case MV_STATION_REASON_CONNECTED:
        return "connected";
    case MV_STATION_REASON_USER:
        return "user disconnect";
    case MV_STATION_REASON_LINK_LOST:
        return "link lost";
    case MV_STATION_REASON_RESET:
        return "reset";
    case MV_STATION_REASON_SCAN_TIMEOUT:
        return "scan timeout";
    case MV_STATION_REASON_ASSOC_TIMEOUT:
        return "association timeout";
    case MV_STATION_REASON_HANDSHAKE_TIMEOUT:
        return "handshake timeout";
    case MV_STATION_REASON_ASSOC_REJECTED:
        return "association rejected by AP";
    case MV_STATION_REASON_ASSOC_FAILED:
        return "association command failed";
    case MV_STATION_REASON_HANDSHAKE_FAILED:
        return "handshake failed (MIC or key data)";
    case MV_STATION_REASON_TX_FAILED:
        return "send failed";
    case MV_STATION_REASON_KEY_INSTALL_FAILED:
        return "key installation failed";
    case MV_STATION_REASON_LINK_FAILED:
        return "link-up failed";
    case MV_STATION_REASON_SCAN_FAILED:
        return "scan command failed";
    case MV_STATION_REASON_RETRIES_EXHAUSTED:
        return "retries exhausted";
    case MV_STATION_REASON_INTERNAL:
        return "internal error";
    case MV_STATION_REASON_NO_AP:
        return "no matching AP";
    case MV_STATION_REASON_BSSID_MISMATCH:
        return "requested BSSID not usable";
    case MV_STATION_REASON_OPEN_NETWORK:
        return "open network refused";
    case MV_STATION_REASON_WPA1_ONLY:
        return "WPA1-only network refused";
    case MV_STATION_REASON_ENTERPRISE:
        return "enterprise (802.1X) network refused";
    case MV_STATION_REASON_SAE_ONLY:
        return "WPA3/SAE network refused";
    case MV_STATION_REASON_AKM_UNSUPPORTED:
        return "unsupported AKM refused";
    case MV_STATION_REASON_TKIP_ONLY:
        return "TKIP-only network refused";
    case MV_STATION_REASON_CIPHER_UNSUPPORTED:
        return "unsupported pairwise cipher refused";
    case MV_STATION_REASON_GROUP_CIPHER:
        return "unsupported group cipher refused";
    case MV_STATION_REASON_MFP_REQUIRED:
        return "PMF-required network refused";
    case MV_STATION_REASON_BAD_RSN:
        return "malformed RSN element";
    case MV_STATION_REASON_BAD_IE:
        return "malformed information elements";
    case MV_STATION_REASON_NO_RATES:
        return "no supported-rates element";
    case MV_STATION_REASON_NO_CHANNEL:
        return "AP reports no channel";
    case MV_STATION_REASON_IBSS:
        return "IBSS network refused";
    case MV_STATION_REASON_BAD_ARG:
        return "bad argument";
    case MV_STATION_REASON_BAD_STATE:
        return "event in wrong state";
    }
    return "unknown";
}

const char *mv_station_last_error(const mv_station_t *st)
{
    if (!station_valid(st))
        return "uninitialised";
    if (st->last_reason == MV_STATION_REASON_NONE)
        return "none";
    return mv_station_reason_name(st->last_reason);
}

mv_status_t mv_station_init(mv_station_t *st, const mv_station_ops_t *ops,
                            const mv_station_cfg_t *cfg)
{
    if (st == NULL || ops == NULL || cfg == NULL)
        return MV_EINVAL;
    if (ops->scan == NULL || ops->associate == NULL ||
        ops->send_eapol == NULL || ops->install_ptk == NULL ||
        ops->install_gtk == NULL || ops->set_link == NULL ||
        ops->disconnect == NULL || ops->now_ms == NULL ||
        ops->get_random == NULL)
        return MV_EINVAL;
    if ((cfg->station_mac[0] & 0x01u) != 0u)
        return MV_EINVAL;   /* group address, never a station MAC */
    if (cfg->station_mac[0] == 0u && cfg->station_mac[1] == 0u &&
        cfg->station_mac[2] == 0u && cfg->station_mac[3] == 0u &&
        cfg->station_mac[4] == 0u && cfg->station_mac[5] == 0u)
        return MV_EINVAL;

    mv_memset(st, 0, sizeof(*st));
    st->ops = *ops;
    st->cfg = *cfg;
    st->cfg_ctx = cfg->ctx;
    st->state = MV_STATION_IDLE;
    st->last_reason = MV_STATION_REASON_NONE;
    st->magic = MV_STATION_MAGIC;
    return MV_OK;
}

mv_status_t mv_station_connect(mv_station_t *st, const uint8_t *ssid,
                               size_t ssid_len, const uint8_t *passphrase,
                               size_t passphrase_len,
                               const uint8_t *bssid_or_NULL)
{
    uint8_t pmk[MV_WPA_PMK_LEN];
    mv_status_t rc;

    if (!station_valid(st))
        return MV_EINVAL;
    if (ssid == NULL || ssid_len < 1u || ssid_len > MV_STATION_MAX_SSID)
        return MV_EINVAL;
    if (passphrase == NULL || passphrase_len < MV_STATION_PASS_MIN ||
        passphrase_len > MV_STATION_PASS_MAX)
        return MV_EINVAL;
    if (bssid_or_NULL != NULL && (bssid_or_NULL[0] & 0x01u) != 0u)
        return MV_EINVAL;

    /*
     * Derive the PMK before anything else, so a wrong-length passphrase is
     * refused without touching the radio, tearing down a working link, or
     * counting an attempt.  PBKDF2 is 4096 iterations of SHA-1: this is the
     * slowest step of connect() and runs in the caller's context.
     */
    rc = mv_wpa_pmk_from_passphrase(passphrase, passphrase_len, ssid,
                                    ssid_len, pmk);
    if (rc != MV_OK) {
        mv_memset(pmk, 0, sizeof(pmk));
        return rc;
    }

    if (st->state != MV_STATION_IDLE && st->state != MV_STATION_FAILED) {
        /* reconnect while a link or attempt exists: take the old one down
         * first so the caller never sees two joins in flight */
        st->stats.restarts++;
        station_teardown(st, MV_STATION_REASON_USER);
        station_set_state(st, MV_STATION_IDLE);
    }

    st->retries = 0;
    st->backoff_ms = 0;
    st->aid = 0;
    mv_memset(&st->params, 0, sizeof(st->params));
    mv_memcpy(st->ssid, ssid, ssid_len);
    st->ssid_len = (uint8_t)ssid_len;
    mv_memcpy(st->pmk, pmk, sizeof(st->pmk));
    mv_memset(pmk, 0, sizeof(pmk));
    if (bssid_or_NULL != NULL) {
        mv_memcpy(st->bssid, bssid_or_NULL, 6);
        st->bssid_pinned = true;
    } else {
        mv_memset(st->bssid, 0, sizeof(st->bssid));
        st->bssid_pinned = false;
    }
    st->stats.connects++;
    MV_LOGI("station: connect request for \"%.*s\"%s", (int)ssid_len,
            (const char *)ssid,
            st->bssid_pinned ? " (BSSID pinned)" : "");

    return station_start_scan(st, station_now(st));
}

mv_status_t mv_station_scan_done(mv_station_t *st, const mv_bss_t *list,
                                 size_t count)
{
    const mv_bss_t *chosen = NULL;
    mv_station_reason_t why;
    mv_assoc_params_t params;
    mv_status_t rc;
    uint32_t now_ms;

    if (!station_valid(st))
        return MV_EINVAL;
    if (list == NULL && count != 0u)
        return MV_EINVAL;
    if (st->state != MV_STATION_SCANNING) {
        st->stats.scan_late++;
        MV_LOGD("station: dropping scan result in state %s",
                mv_station_state_name(st->state));
        return MV_ESTATE;
    }

    now_ms = station_now(st);
    st->stats.scan_completions++;
    st->stats.selects++;
    station_set_state(st, MV_STATION_SELECTING);

    why = count == 0u ? MV_STATION_REASON_NO_AP
                      : station_select(st, list, count, &chosen);
    if (why != MV_STATION_REASON_NONE) {
        st->stats.select_refusals++;
        MV_LOGW("station: no usable AP for \"%.*s\": %s", (int)st->ssid_len,
                (const char *)st->ssid, mv_station_reason_name(why));
        station_fail(st, why, now_ms);
        return MV_OK;
    }

    st->have_ap = true;
    st->stats.assoc_attempts++;
    st->deadline_ms = now_ms + MV_STATION_ASSOC_TIMEOUT_MS;
    station_set_state(st, MV_STATION_ASSOCIATING);

    /* params.rates points into st->rates, which is only valid for this call;
     * the op must copy what it needs (mv_cmd_802_11_associate() serialises it
     * immediately). */
    params = st->params;
    params.rates = st->rates;

    MV_LOGI("station: joining %02x:%02x:%02x:%02x:%02x:%02x ch %u",
            (unsigned)params.bssid[0], (unsigned)params.bssid[1],
            (unsigned)params.bssid[2], (unsigned)params.bssid[3],
            (unsigned)params.bssid[4], (unsigned)params.bssid[5],
            (unsigned)params.channel);

    rc = st->ops.associate(st->cfg_ctx, chosen, &params);
    if (rc != MV_OK) {
        st->stats.op_failures++;
        st->stats.assoc_errors++;
        MV_LOGW("station: associate op failed (%d)", (int)rc);
        station_fail(st, MV_STATION_REASON_ASSOC_FAILED, now_ms);
        return rc;
    }
    return MV_OK;
}

mv_status_t mv_station_assoc_result(mv_station_t *st, int status,
                                    uint16_t aid)
{
    mv_status_t rc;

    if (!station_valid(st))
        return MV_EINVAL;
    if (st->state != MV_STATION_ASSOCIATING) {
        st->stats.assoc_late++;
        return MV_ESTATE;
    }

    if (status < 0) {
        st->stats.assoc_errors++;
        MV_LOGW("station: association command failed (%d)", status);
        station_fail(st, MV_STATION_REASON_ASSOC_FAILED, station_now(st));
        return (mv_status_t)status;
    }
    if (status != 0) {
        /* A positive IEEE status code is a successful command with a failed
         * join (mv_assoc.h): the AP said no.  Retry with backoff, not
         * immediately - a "try again later" (17) or a busy AP (30) is
         * exactly what the retry budget is for. */
        st->stats.assoc_rejects++;
        MV_LOGW("station: AP refused association, status %d", status);
        station_fail(st, MV_STATION_REASON_ASSOC_REJECTED, station_now(st));
        return MV_OK;
    }

    st->stats.assoc_ok++;
    st->aid = aid;
    rc = mv_wpa_init(&st->wpa, st->pmk, st->params.bssid, st->cfg.station_mac,
                     station_wpa_send, st, station_wpa_nonce, st);
    if (rc != MV_OK) {
        /* Only a null argument can fail here; reaching this means an
         * invariant was broken, so park rather than spin. */
        st->stats.op_failures++;
        station_fail(st, MV_STATION_REASON_INTERNAL, station_now(st));
        return rc;
    }

    st->stats.handshakes++;
    st->deadline_ms = station_now(st) + MV_STATION_HANDSHAKE_TIMEOUT_MS;
    station_set_state(st, MV_STATION_HANDSHAKING);
    MV_LOGI("station: associated (aid %u), starting 4-way handshake",
            (unsigned)aid);
    return MV_OK;
}

mv_status_t mv_station_rx_eapol(mv_station_t *st, const uint8_t *frame,
                                size_t len)
{
    mv_wpa_result_t result = MV_WPA_IGNORED;
    uint32_t errors_before;
    mv_status_t rc;
    uint32_t now_ms;

    if (!station_valid(st) || frame == NULL || len == 0u)
        return MV_EINVAL;
    if (st->state != MV_STATION_HANDSHAKING) {
        /* The AP retransmits M1/M3; a frame that arrives after the machine
         * moved on must not be able to restart anything. */
        st->stats.eapol_ignored++;
        return MV_ESTATE;
    }

    now_ms = station_now(st);
    st->stats.eapol_rx++;
    errors_before = st->wpa.errors;

    rc = mv_wpa_rx(&st->wpa, frame, len, &result);
    if (rc == MV_OK) {
        if (result == MV_WPA_SENT_M2) {
            st->stats.m2_sent++;
            return MV_OK;
        }
        if (result != MV_WPA_KEYS_READY) {
            st->stats.eapol_ignored++;
            return MV_OK;
        }
        /* M3 verified: install PTK, then GTK if the AP sent one, then M4,
         * then - only then - the link. */
        rc = station_install_keys(st, now_ms);
        if (rc != MV_OK)
            return rc;
        return station_finish_link(st, now_ms);
    }

    if (rc == MV_EIO) {
        /* M2 could not be transmitted.  The handshake cannot progress, so
         * fail the attempt now instead of waiting for the timeout. */
        st->stats.op_failures++;
        st->stats.tx_failures++;
        MV_LOGW("station: EAPOL transmit failed");
        station_fail(st, MV_STATION_REASON_TX_FAILED, now_ms);
        return rc;
    }

    if (rc == MV_EBADMSG && st->wpa.errors > errors_before) {
        /*
         * A MIC failure, a wrong ANonce or a bad key length is not a stray
         * frame: either the passphrase is wrong, the AP is not who it claims
         * to be, or the handshake is corrupted.  Tear the attempt down so the
         * retry budget starts over instead of sitting in HANDSHAKING until
         * the timeout fires.
         */
        st->stats.handshake_errors++;
        MV_LOGW("station: handshake failed verification, disconnecting");
        station_fail(st, MV_STATION_REASON_HANDSHAKE_FAILED, now_ms);
        return rc;
    }

    /*
     * Out of order (M3 before M1), a replayed M3, or a malformed frame: the
     * AP retransmits, so drop it and keep waiting.  This mirrors
     * wpa_supplicant, which ignores rather than aborts on these.
     */
    st->stats.eapol_ignored++;
    MV_LOGD("station: EAPOL ignored (%d)", (int)rc);
    return rc;
}

mv_status_t mv_station_tick(mv_station_t *st, uint32_t now_ms)
{
    if (!station_valid(st))
        return MV_EINVAL;
    if ((int32_t)(now_ms - st->deadline_ms) < 0)
        return MV_OK;

    switch (st->state) {
    case MV_STATION_SCANNING:
        st->stats.timeouts++;
        MV_LOGW("station: scan timed out");
        station_fail(st, MV_STATION_REASON_SCAN_TIMEOUT, now_ms);
        return MV_OK;
    case MV_STATION_ASSOCIATING:
        st->stats.timeouts++;
        MV_LOGW("station: association timed out");
        station_fail(st, MV_STATION_REASON_ASSOC_TIMEOUT, now_ms);
        return MV_OK;
    case MV_STATION_HANDSHAKING:
        st->stats.timeouts++;
        MV_LOGW("station: handshake timed out");
        station_fail(st, MV_STATION_REASON_HANDSHAKE_TIMEOUT, now_ms);
        return MV_OK;
    case MV_STATION_BACKOFF:
        st->stats.retries++;
        MV_LOGI("station: retrying connection (%u/%u)", (unsigned)st->retries,
                (unsigned)MV_STATION_MAX_RETRIES);
        return station_start_scan(st, now_ms);
    default:
        /* No timed state: CONNECTED waits for events, FAILED waits for a
         * caller decision, IDLE does nothing. */
        return MV_OK;
    }
}

mv_status_t mv_station_link_lost(mv_station_t *st, mv_station_reason_t reason)
{
    if (!station_valid(st))
        return MV_EINVAL;

    if (st->state != MV_STATION_CONNECTED &&
        st->state != MV_STATION_HANDSHAKING &&
        st->state != MV_STATION_ASSOCIATING) {
        st->stats.link_lost_ignored++;
        return MV_ESTATE;
    }

    st->stats.link_losts++;
    if (reason == MV_STATION_REASON_NONE)
        reason = MV_STATION_REASON_LINK_LOST;
    MV_LOGW("station: link lost while %s: %s",
            mv_station_state_name(st->state), mv_station_reason_name(reason));
    station_fail(st, reason, station_now(st));
    return MV_OK;
}

mv_status_t mv_station_disconnect(mv_station_t *st, mv_station_reason_t reason)
{
    if (!station_valid(st))
        return MV_EINVAL;
    if (st->state == MV_STATION_DISCONNECTING) {
        /* Reentrancy guard: an op called out of disconnect() must not be
         * able to start a second teardown. */
        return MV_ESTATE;
    }
    if (reason == MV_STATION_REASON_NONE)
        reason = MV_STATION_REASON_USER;

    if (st->state == MV_STATION_IDLE) {
        st->last_reason = reason;
        return MV_OK;
    }

    st->stats.disconnects++;
    station_set_state(st, MV_STATION_DISCONNECTING);
    station_teardown(st, reason);
    st->retries = 0;
    st->backoff_ms = 0;
    st->last_reason = reason;
    station_set_state(st, MV_STATION_IDLE);
    return MV_OK;
}

mv_status_t mv_station_reset(mv_station_t *st)
{
    mv_station_ops_t ops;
    mv_station_cfg_t cfg;
    void *cfg_ctx;

    if (!station_valid(st))
        return MV_EINVAL;

    if (st->state != MV_STATION_IDLE)
        station_teardown(st, MV_STATION_REASON_RESET);

    /* Keep the wiring so the machine is immediately reusable; forget
     * everything else, including the counters. */
    ops = st->ops;
    cfg = st->cfg;
    cfg_ctx = st->cfg_ctx;
    mv_memset(st, 0, sizeof(*st));
    st->ops = ops;
    st->cfg = cfg;
    st->cfg_ctx = cfg_ctx;
    st->state = MV_STATION_IDLE;
    st->last_reason = MV_STATION_REASON_NONE;
    st->magic = MV_STATION_MAGIC;
    MV_LOGI("station: reset to idle");
    return MV_OK;
}
