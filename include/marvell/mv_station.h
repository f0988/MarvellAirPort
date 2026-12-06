/*
 * MarvellAirPort - station connection state machine.
 *
 * This module owns the sequence that turns "join this network" into a
 * link: scan, pick a BSS, associate, run the WPA2-PSK 4-way handshake,
 * install the keys, bring the link up.  It also owns everything that can go
 * wrong on the way there (no usable AP, association rejected, timeouts,
 * MIC failure, key installation failure, link loss) and the bounded
 * reconnection backoff.
 *
 * It is pure state: no IOKit, no DMA, no registers, no threads, no
 * blocking calls, no allocation, no static mutable state.  Every side
 * effect goes through mv_station_ops_t, which the caller supplies; every
 * operation may fail, and the machine handles that failure without
 * corrupting its own state.
 *
 * Transitions:
 *
 *   IDLE --connect()--> SCANNING --scan_done()--> SELECTING
 *                         |   ^                      |
 *              timeout    |   | retry                | acceptable AP
 *                         v   |                      v
 *                      BACKOFF <------------------ ASSOCIATING
 *                         |                          |
 *                         | retry (tick)             | assoc_result(0)
 *                         v                          v
 *                      SCANNING                  HANDSHAKING
 *                                                    |
 *                                    M3 verified, PTK+GTK installed, M4 sent,
 *                                    set_link(true) succeeded
 *                                                    v
 *                                                CONNECTED
 *
 *   Any state --disconnect()--> DISCONNECTING --> IDLE
 *   Any failure (or link loss) --> BACKOFF; after MV_STATION_MAX_RETRIES
 *   consecutive failures --> FAILED, which only connect()/disconnect() leave.
 *
 * SELECTING exists as a state so the transition is observable, but it lasts
 * only for the duration of one mv_station_scan_done() call: selection is
 * pure computation over the caller's scan list.
 *
 * Every public entry point is a single event: it validates its arguments,
 * performs at most one vtable call (the ones that do several - installing
 * keys - say so below), updates the state, and returns.  The only time
 * source is ops.now_ms(), plus the now_ms argument of mv_station_tick(),
 * which exists so tests (and an interrupt-context caller) can advance time
 * without sleeping.  Both must be the same clock.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_STATION_H
#define MARVELL_MV_STATION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "marvell/mv_assoc.h"
#include "marvell/mv_scan.h"
#include "marvell/mv_types.h"
#include "marvell/mv_wpa.h"

/* SSID and passphrase limits: IEEE 802.11-2016 9.4.2.2 and 12.7.1.2. */
#define MV_STATION_MAX_SSID       32u
#define MV_STATION_PASS_MIN       8u
#define MV_STATION_PASS_MAX       63u

/* Guards an initialised machine against use before mv_station_init();
 * "STAT" in ASCII, stored in mv_station_t.magic. */
#define MV_STATION_MAGIC          0x53544154u

/* Supported-rates element body is at most 32 octets (one per rate). */
#define MV_STATION_MAX_RATES      32u

/*
 * Association parameters the reference driver fills in unconditionally.
 *
 * The listen interval is 10 because mwifiex hard-codes it
 * (MWIFIEX_DEFAULT_LISTEN_INTERVAL, main.h:89, written at init.c:101); the
 * firmware multiplies it by the beacon interval to get the station
 * power-save sleep period.  The beacon period fallback of 100 ms is the
 * driver's own default (init.c:98) and is only used if a scan entry claims
 * a beacon interval of 0, which no real beacon does.
 */
#define MV_STATION_LISTEN_INTERVAL 10u
#define MV_STATION_BEACON_PERIOD   100u

/*
 * Timers.  All of these are deliberately seconds, not the few hundred
 * milliseconds that would be enough on a quiet bench.
 *
 * MV_STATION_SCAN_TIMEOUT_MS: a full 2.4 GHz + 5 GHz scan with a 100 ms
 *   dwell per channel is 2-4 s with firmware overhead; a single DFS channel
 *   can add a 60 s CAC only for APs, not for scanning, but a busy radio can
 *   still take several seconds to report.  15 s is longer than any scan this
 *   driver issues and short enough that a wedged firmware is noticed.
 *
 * MV_STATION_ASSOC_TIMEOUT_MS: association is one command/response round
 *   trip that normally completes in tens of milliseconds.  The reference
 *   driver's cfg80211 connect timeout is 10 s; 15 s leaves room for a
 *   retried authentication exchange on a loaded AP before we declare the
 *   attempt dead and deauthenticate.
 *
 * MV_STATION_HANDSHAKE_TIMEOUT_MS: the AP retransmits message 1 and message 3
 *   roughly once per second, so a healthy exchange finishes in well under a
 *   second.  10 s covers several lost EAPOL frames in each direction, which
 *   is the realistic failure mode on a congested channel (EAPOL is sent
 *   without aggregation and can be dropped).
 *
 * Backoff: 2, 4, 8, 16, 32, 60, 60 s.  Doubling from 2 s means a transient
 *   failure (AP rebooting, one lost beacon) recovers quickly, while the
 *   60 s cap keeps a permanently wrong passphrase from generating a join
 *   attempt every two seconds for as long as the machine is up.  Six
 *   consecutive failures cover about two minutes, after which the machine
 *   parks in FAILED instead of hammering the radio; a user-initiated
 *   connect() or disconnect() clears it.
 */
#define MV_STATION_SCAN_TIMEOUT_MS       15000u
#define MV_STATION_ASSOC_TIMEOUT_MS      15000u
#define MV_STATION_HANDSHAKE_TIMEOUT_MS  10000u
#define MV_STATION_BACKOFF_INITIAL_MS     2000u
#define MV_STATION_BACKOFF_MAX_MS        60000u
#define MV_STATION_MAX_RETRIES               6u

/*
 * Why an attempt failed, why the link went down, or what the machine is
 * doing now.  One enum serves both mv_station_t.last_reason and the reason
 * passed to set_link()/disconnect(): the caller gets one vocabulary in its
 * logs and one in its tests.
 */
typedef enum mv_station_reason {
    MV_STATION_REASON_NONE = 0,
    MV_STATION_REASON_CONNECTED,        /* not a failure: link is up          */
    MV_STATION_REASON_USER,             /* caller asked to disconnect         */
    MV_STATION_REASON_LINK_LOST,        /* firmware/beacon-reported link loss */
    MV_STATION_REASON_RESET,            /* mv_station_reset()                 */
    MV_STATION_REASON_SCAN_TIMEOUT,
    MV_STATION_REASON_ASSOC_TIMEOUT,
    MV_STATION_REASON_HANDSHAKE_TIMEOUT,
    MV_STATION_REASON_ASSOC_REJECTED,   /* AP answered with a non-zero status */
    MV_STATION_REASON_ASSOC_FAILED,     /* the associate op itself failed     */
    MV_STATION_REASON_HANDSHAKE_FAILED, /* MIC/key-data failure, not a timeout*/
    MV_STATION_REASON_TX_FAILED,        /* send_eapol() failed                */
    MV_STATION_REASON_KEY_INSTALL_FAILED,
    MV_STATION_REASON_LINK_FAILED,      /* set_link(true) failed              */
    MV_STATION_REASON_SCAN_FAILED,      /* scan op itself failed              */
    MV_STATION_REASON_RETRIES_EXHAUSTED,
    MV_STATION_REASON_INTERNAL,         /* invariant violated; a bug          */
    MV_STATION_REASON_NO_AP,            /* SSID not found in the scan list    */
    MV_STATION_REASON_BSSID_MISMATCH,   /* pinned BSSID absent/unusable       */
    MV_STATION_REASON_OPEN_NETWORK,     /* no RSN and no WPA element          */
    MV_STATION_REASON_WPA1_ONLY,        /* vendor WPA element, no RSN         */
    MV_STATION_REASON_ENTERPRISE,       /* 802.1X / Suite-B AKM only          */
    MV_STATION_REASON_SAE_ONLY,         /* WPA3/SAE or OWE AKM only           */
    MV_STATION_REASON_AKM_UNSUPPORTED,  /* e.g. PSK-SHA256 alone              */
    MV_STATION_REASON_TKIP_ONLY,        /* no CCMP pairwise suite             */
    MV_STATION_REASON_CIPHER_UNSUPPORTED,
    MV_STATION_REASON_GROUP_CIPHER,     /* group cipher is not CCMP           */
    MV_STATION_REASON_MFP_REQUIRED,     /* PMF set, but the driver has none   */
    MV_STATION_REASON_BAD_RSN,          /* RSN element does not parse         */
    MV_STATION_REASON_BAD_IE,           /* malformed IE chain                 */
    MV_STATION_REASON_NO_RATES,         /* no usable rates element            */
    MV_STATION_REASON_NO_CHANNEL,       /* scan entry carried no channel      */
    MV_STATION_REASON_IBSS,             /* not an infrastructure BSS          */
    MV_STATION_REASON_BAD_ARG,
    MV_STATION_REASON_BAD_STATE
} mv_station_reason_t;

typedef enum mv_station_state {
    MV_STATION_IDLE = 0,
    MV_STATION_SCANNING,
    MV_STATION_SELECTING,
    MV_STATION_ASSOCIATING,
    MV_STATION_HANDSHAKING,
    MV_STATION_CONNECTED,
    MV_STATION_DISCONNECTING,
    MV_STATION_BACKOFF,
    MV_STATION_FAILED
} mv_station_state_t;

/*
 * Side effects, supplied by the caller.  The ops run synchronously in the
 * caller's context and must not call back into the station (the machine is
 * not reentrant).  Each returns MV_OK or a negative mv_status_t; the machine
 * logs, counts, and tears down on failure.
 *
 *   scan:         start a scan.  ssid/ssid_len are the directed scan SSID
 *                 (always 1..32 bytes, never NULL).  The result is delivered
 *                 later through mv_station_scan_done().
 *   associate:    send one ASSOCIATE command.  `bss` points at the caller's
 *                 scan entry and is borrowed only for this call; `params` is
 *                 station-owned (its rates pointer is valid for this call
 *                 only).  The outcome arrives through
 *                 mv_station_assoc_result().
 *   send_eapol:   transmit one complete 802.1X frame, starting with the
 *                 EAPOL version byte.  Used for M2 and M4.
 *   install_ptk:  program the pairwise key.  `pn` is 8 octets of receive
 *                 packet number; the station passes all zeroes because the
 *                 reference driver never leaves the host with a replay
 *                 counter for a freshly derived key (the firmware's replay
 *                 state starts empty, so a zero PN means "accept the first
 *                 protected frame").  peer is the AP's BSSID.
 *   install_gtk:  program the group key, key_idx and key_len taken from the
 *                 handshake.
 *   set_link:     up=true only after every key is installed and the
 *                 handshake is complete; up=false when the link goes away.
 *                 On failure the link must be left DOWN, so the machine's
 *                 bookkeeping stays truthful.
 *   disconnect:   tell firmware/the AP to leave.  Called at most once per
 *                 association attempt, including when the reason is that the
 *                 link was already lost, so it must tolerate a dead link.
 *   now_ms:       monotonic milliseconds, uint32_t, may wrap.  must not
 *                 decrease.
 *   get_random:   fill `len` bytes with cryptographic randomness.  The
 *                 portable core has no entropy source of its own and the
 *                 SNonce is security-critical, so this is a required op, not
 *                 a defaulted one.
 */
typedef struct mv_station_ops {
    mv_status_t (*scan)(void *cfg_ctx, const uint8_t *ssid, uint8_t ssid_len);
    mv_status_t (*associate)(void *cfg_ctx, const mv_bss_t *bss,
                             const mv_assoc_params_t *params);
    mv_status_t (*send_eapol)(void *cfg_ctx, const uint8_t *frame, size_t len);
    mv_status_t (*install_ptk)(void *cfg_ctx, const uint8_t peer[6],
                               const uint8_t *key, uint8_t key_len,
                               const uint8_t pn[8]);
    mv_status_t (*install_gtk)(void *cfg_ctx, uint8_t key_idx,
                               const uint8_t *key, uint8_t key_len,
                               const uint8_t pn[8]);
    mv_status_t (*set_link)(void *cfg_ctx, bool up, mv_station_reason_t reason);
    mv_status_t (*disconnect)(void *cfg_ctx, mv_station_reason_t reason);
    uint32_t (*now_ms)(void *cfg_ctx);
    void (*get_random)(void *cfg_ctx, uint8_t *out, size_t len);
} mv_station_ops_t;

typedef struct mv_station_cfg {
    /* Opaque caller context passed as cfg_ctx to every op; typically the
     * adapter object that owns the card.  May be NULL. */
    void *ctx;

    /* The station's own MAC; the SPA of the PTK derivation and the address
     * the firmware filters on.  Must be a unicast address (group bit clear),
     * and must not be all zeroes. */
    uint8_t station_mac[6];

    /* Listen interval in beacon intervals.  0 selects the reference value
     * (MV_STATION_LISTEN_INTERVAL). */
    uint16_t listen_interval;
} mv_station_cfg_t;

typedef struct mv_station_stats {
    uint32_t connects;        /* connect() accepted                          */
    uint32_t restarts;        /* connect() while not IDLE                    */
    uint32_t scans;           /* scan op issued                              */
    uint32_t scan_completions;/* scan_done() accepted while SCANNING         */
    uint32_t scan_late;       /* scan_done() in any other state              */
    uint32_t selects;         /* scan list evaluated                         */
    uint32_t select_refusals; /* no acceptable AP in the list                */
    uint32_t assoc_attempts;  /* associate op issued                         */
    uint32_t assoc_ok;        /* assoc_result(0)                             */
    uint32_t assoc_rejects;   /* assoc_result(positive IEEE status)          */
    uint32_t assoc_errors;    /* assoc_result(negative) or associate failed   */
    uint32_t assoc_late;      /* assoc_result() outside ASSOCIATING          */
    uint32_t handshakes;      /* mv_wpa_init() run                           */
    uint32_t eapol_rx;        /* EAPOL frames handed to mv_wpa_rx()          */
    uint32_t m2_sent;         /* M1 answered with M2                         */
    uint32_t eapol_ignored;   /* frame in a state/order that ignores it      */
    uint32_t handshake_errors;/* fatal MIC/key-data failure                  */
    uint32_t tx_failures;     /* send_eapol() failed                         */
    uint32_t key_failures;    /* install_ptk()/install_gtk() failed          */
    uint32_t link_up_failures;/* set_link(true) failed                       */
    uint32_t links;           /* reached CONNECTED                           */
    uint32_t link_losts;      /* link_lost() handled                         */
    uint32_t link_lost_ignored;/* link_lost() with no link to lose           */
    uint32_t disconnects;     /* explicit disconnect()                       */
    uint32_t timeouts;        /* tick-driven scan/assoc/handshake timeout    */
    uint32_t retries;         /* scan attempts started from BACKOFF          */
    uint32_t failures;        /* entries into BACKOFF                        */
    uint32_t op_failures;     /* any vtable op returned negative             */
} mv_station_stats_t;

/*
 * The machine.  All storage is caller-owned; initialise in place with
 * mv_station_init() and never memcpy an initialised machine (its wpa context
 * holds pointers to its own buffers).  Fields may be read for diagnostics;
 * only the functions below may write them.
 */
typedef struct mv_station {
    uint32_t magic;                 /* MV_STATION_MAGIC once initialised */
    mv_station_ops_t ops;
    mv_station_cfg_t cfg;
    void *cfg_ctx;                  /* passed to every op (cfg.ctx)      */

    mv_station_state_t state;
    mv_station_reason_t last_reason;/* last failure, or CONNECTED        */
    uint32_t deadline_ms;           /* timeout of the timed state, or the
                                     * retry instant while in BACKOFF    */
    uint32_t backoff_ms;            /* last backoff delay, diagnostics   */
    uint32_t retries;               /* consecutive failed attempts       */

    uint8_t ssid[MV_STATION_MAX_SSID];
    uint8_t ssid_len;
    uint8_t bssid[6];
    bool bssid_pinned;              /* connect() was given a BSSID       */
    uint8_t pmk[MV_WPA_PMK_LEN];    /* derived at connect() time         */

    mv_assoc_params_t params;       /* the AP we selected (rates == NULL) */
    uint8_t rates[MV_STATION_MAX_RATES];
    uint16_t aid;
    bool have_ap;                   /* associate was issued, no teardown */
    bool link_up;                   /* set_link(true) succeeded          */

    mv_wpa_ctx_t wpa;
    mv_station_stats_t stats;
} mv_station_t;

/*
 * Validates and stores ops/cfg, then puts the machine in IDLE.  Requires
 * every function pointer including now_ms and get_random, a unicast,
 * non-zero station_mac.  cfg.ctx is stored as given (may be NULL).
 * Returns MV_EINVAL before touching anything if an argument is missing.
 */
mv_status_t mv_station_init(mv_station_t *st, const mv_station_ops_t *ops,
                            const mv_station_cfg_t *cfg);

/*
 * Begins a connection attempt.  The PMK is derived from the passphrase
 * immediately, before any op is called, so an invalid passphrase is refused
 * with MV_EINVAL and no side effects.  bssid_or_NULL pins the attempt to one
 * BSS: if that BSS is absent or unusable the attempt is refused with
 * MV_STATION_REASON_BSSID_MISMATCH rather than silently joining another AP
 * of the same SSID - a directed join is what the caller asked for, and the
 * caller can reconnect without a BSSID to allow selection.
 *
 * A connect() while a link is up (or an attempt is in flight) tears the old
 * one down first (set_link(false) and disconnect(), reason USER), then
 * starts over with a fresh retry budget.
 *
 * Returns MV_OK with state SCANNING, or the scan op's negative status (state
 * is then BACKOFF).
 */
mv_status_t mv_station_connect(mv_station_t *st, const uint8_t *ssid,
                               size_t ssid_len, const uint8_t *passphrase,
                               size_t passphrase_len,
                               const uint8_t *bssid_or_NULL);

/*
 * Delivers a scan result.  With the machine SCANNING the list is evaluated
 * (SELECTING) and, if an acceptable AP exists, the associate op is called and
 * the state becomes ASSOCIATING.  If no AP is acceptable the state becomes
 * BACKOFF with a specific last_reason.  A list delivered in any other state is
 * dropped (scan_late) and returns MV_ESTATE.
 *
 * Returns MV_OK when the event was handled - including the refusal path - or
 * the associate op's negative status when that op failed (the state is
 * already BACKOFF and consistent).
 */
mv_status_t mv_station_scan_done(mv_station_t *st, const mv_bss_t *list,
                                 size_t count);

/*
 * Association outcome.  status is the firmware/IEEE status code: 0 success,
 * positive = the AP refused (reason ASSOC_REJECTED), negative = the command
 * itself failed (reason ASSOC_FAILED).  On success the WPA context is
 * initialised and the state becomes HANDSHAKING.
 *
 * Returns MV_OK when handled (a rejection included), the negative status when
 * status < 0, MV_ESTATE if the machine is not ASSOCIATING.
 */
mv_status_t mv_station_assoc_result(mv_station_t *st, int status,
                                    uint16_t aid);

/*
 * Feeds one received EAPOL-Key frame.  The caller must have checked that the
 * frame's source address is the selected BSSID and classified it as 802.1X;
 * the frame starts at the EAPOL version byte.
 *
 * The frame is ignored (MV_ESTATE) unless the machine is HANDSHAKING, because
 * the AP retransmits M1/M3 and a stale frame must not disturb a later state.
 *
 * M1 -> M2 goes out through send_eapol.  M3 -> install_ptk, then install_gtk
 * (only if the AP supplied a GTK), then M4, then set_link(true) - in that
 * order, and CONNECTED is reported only if every step succeeded.  A MIC or
 * key-data failure (as opposed to a malformed or out-of-order frame) is fatal
 * to the attempt: the machine deauthenticates and backs off rather than
 * sitting in HANDSHAKING until the timeout.
 *
 * Returns MV_OK when the frame was consumed, the mv_wpa_rx() negative status,
 * or the failing op's negative status; the state is consistent either way.
 */
mv_status_t mv_station_rx_eapol(mv_station_t *st, const uint8_t *frame,
                                size_t len);

/*
 * Advances time.  Drives the scan/association/handshake timeouts and the
 * reconnect backoff; in BACKOFF a due tick issues the next scan.  now_ms must
 * be the same clock as ops.now_ms().  Returns MV_OK, or the scan op's
 * negative status if a retry could not be issued.
 */
mv_status_t mv_station_tick(mv_station_t *st, uint32_t now_ms);

/*
 * The link dropped (firmware event, missed beacons, deauth from the AP).
 * While CONNECTED, ASSOCIATING or HANDSHAKING this tears the attempt down and
 * enters BACKOFF with `reason` (or LINK_LOST if reason is NONE), and returns
 * MV_OK.  In any other state there is nothing to lose: the event is counted
 * and MV_ESTATE is returned.
 */
mv_status_t mv_station_link_lost(mv_station_t *st, mv_station_reason_t reason);

/*
 * Caller-initiated disconnect.  Tears down whatever the machine owns, clears
 * the retry budget, and returns to IDLE.  Op failures are logged and counted
 * but do not prevent the return to IDLE: the caller asked for the link to be
 * gone and the machine must not keep a half-state.  Returns MV_OK, MV_ESTATE
 * if a disconnect is already in progress (reentrancy guard), or MV_EINVAL.
 */
mv_status_t mv_station_disconnect(mv_station_t *st, mv_station_reason_t reason);

/*
 * Forgets everything and returns to IDLE, keeping ops/cfg so the machine is
 * immediately reusable.  If a link or an AP context still exists it is torn
 * down first (set_link(false) and disconnect(), reason RESET).  The counters
 * are cleared as well; this is the "as if freshly initialised" operation.
 */
mv_status_t mv_station_reset(mv_station_t *st);

/* Human-readable names for logs and test failures; never NULL. */
const char *mv_station_state_name(mv_station_state_t state);
const char *mv_station_reason_name(mv_station_reason_t reason);

/* The last failure in words ("none" before the first one, "connected" while
 * the link is up).  Never NULL. */
const char *mv_station_last_error(const mv_station_t *st);

#endif /* MARVELL_MV_STATION_H */
