# Phase 5 — Association and WPA2

Scope of this document: what the driver sends to make the 8897 join a BSS, what
it must do itself for WPA2, and what is still missing. Implemented in
`include/marvell/mv_assoc.h`, `src/core/mv_assoc.c`; tested in
`tests/test_assoc.c` (9 cases, byte-exact frames).

## Division of labour

The 8897 firmware performs 802.11 authentication and association itself. The
host does not transmit auth or assoc request frames: it sends one
`HostCmd_CMD_802_11_ASSOCIATE` (0x0012) describing the peer, the BSS
parameters and the information elements, and firmware drives the exchange and
reports the result in the command response.

WPA2 is the opposite split. Firmware never sees the PSK or the PMK: the host
runs the 4-way handshake over EAPOL frames and installs the resulting pairwise
and group keys with `HostCmd_CMD_802_11_KEY_MATERIAL` (0x005e). Only then does
firmware encrypt and decrypt data frames with CCMP. This is why phase 5 is two
separate pieces of work, and why the key installer
(`mv_cmd_key_material_ptk`/`_gtk`) was built before this module.

## ASSOCIATE wire format

`mwifiex_cmd_802_11_associate`, `join.c:375-575`:

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | command id 0x0012 |
| 2 | 2 | total size, header included |
| 4 | 2 | sequence number (`mv_cmd_seq_encode`) |
| 6 | 2 | result, zero on request |
| 8 | 6 | peer MAC (the AP's BSSID) |
| 14 | 2 | capability info, masked with `~0xDA00` (`join.c:17`) |
| 16 | 2 | listen interval |
| 18 | 2 | beacon period |
| 20 | 1 | DTIM period |
| 21 | | TLVs, each a 4-byte `{le16 type; le16 len}` header plus a body |

TLVs emitted, in order: SSID (id 0), DS parameters (id 3, body is the
channel), CF parameters (id 4), supported rates (id 1), auth type
(`0x011f`, body is a `le16` algorithm), channel list (`0x0101`, one 7-byte
entry), and RSN (id 48) when WPA2 was requested.

Two details that a from-scratch implementation gets wrong:

1. **The CF-parameter element carries eight bytes, not six.** The reference
   fills the element with `sizeof(ieee_types_cf_param_set)`, which counts its
   own id and length bytes (`join.c:430-433`), and the firmware is the only
   consumer of the buffer in both drivers. The eight bytes are zero. This is
   reproduced verbatim and commented in the source, because "fixing" it to the
   six bytes IEEE 802.11 defines would be a silent deviation from the only
   implementation known to drive this firmware.
2. **The RSN element body is 20 bytes.** RSN elements in this command are
   written with a 4-byte TLV header whose `len` is the *element body* length
   taken from the driver's own `wpa_ie` (`join.c:318-345`): version, group
   cipher, one pairwise CCMP suite, one PSK AKM suite, no capabilities. The
   first draft of this module used 22 (the whole element including its id and
   length byte) and the byte-exact test caught it immediately — the firmware
   would have read two stray bytes as the next element header.

The capability mask matters: beacons advertise bits (15, 14, 12, 11, 9) that
must not be echoed into the association request, so `mv_assoc_params_t.cap_info`
is masked on the way out.

The channel-list TLV is always emitted. mwifiex only omits it when the adapter
is running 11n against an 11n-capable AP, a path this driver does not
implement yet; a join without the channel TLV on a 5 GHz BSS would let
firmware pick a channel on its own.

## DEAUTHENTICATE

`mv_cmd_802_11_deauthenticate()` builds the 16-byte
`{mac[6], le16 reason}` command (0x0024). Reason 3 ("station is leaving") is
the normal disconnect; the caller supplies it rather than the builder assuming
it.

## ASSOCIATE response

`{le16 cap_info; le16 status_code; le16 aid; u8 ie[]}` (`fw.h:1189-1194`).
The AID is masked with `0x3fff`. A non-zero status code is a *successful
command with a failed join*, not a transport error: `mv_rsp_802_11_associate()`
returns `MV_OK` and the caller decides. A status of 0 with no IE bytes at all
is rejected as `MV_EBADMSG`, because the host would otherwise not learn the
AP's rates and the reference always sends them.

## The 4-way handshake (`mv_wpa`)

`include/marvell/mv_wpa.h` + `src/core/mv_wpa.c` implement the supplicant side of
WPA2-PSK, which this driver keeps because `useAppleRSNSupplicant()` returns
false: the firmware never sees the PMK, so the host must derive the keys and
install them with `KEY_MATERIAL`.

* **PMK** — `mv_wpa_pmk_from_passphrase()` runs PBKDF2-SHA1 with the SSID as
  salt, 4096 iterations, 256-bit output (`mv_pbkdf2_sha1()`), rejecting
  passphrases outside 8..63 characters and SSIDs outside 1..32 bytes.
* **PTK** — `mv_wpa_derive_ptk()` applies the 802.11-2016 12.7.1.3 PRF-512 with
  the canonical data layout *min(AA,SPA) | max(AA,SPA) | min(ANonce,SNonce) |
  max(ANonce,SNonce)*, cutting KCK, KEK and TK out of the result.
* **M1 → M2** — `mv_wpa_rx()` on an M1 generates the SNonce once per handshake,
  builds M2 with the RSN IE the caller supplied, computes the MIC over the
  frame with the 16 MIC bytes zeroed, caches the frame so a repeated M1 is
  answered with a byte-identical M2, and reports `MV_WPA_SENT_M2`.
* **M3 → keys** — the MIC is verified (computed by the real
  `mv_hmac_sha1`), the replay counter is checked, the encrypted key data is
  unwrapped with `mv_aes_unwrap_key()` (RFC 3394), and the GTK plus its key id
  are extracted from the Key Data KDEs — GTK KDE 1 and IGTK KDE 9 per Table
  12-6, with 0x0F/0x10 and 0x0E accepted as aliases because reference drivers
  disagree. The state machine then reports `MV_WPA_KEYS_READY`; installing the
  keys and sending M4 is the caller's step so the kext can gate link-up on the
  firmware accepting both `KEY_MATERIAL` commands.
* **Failures** — a MIC failure, a replayed or out-of-order M3, a truncated
  frame, a non-16-byte key length, an unwrap AIV mismatch, or a send failure
  all return a negative status and increment the context's error counter;
  `mv_wpa_reset()` returns the context to its initial state for a retry.

Replay handling is deliberately narrow: a repeated M1 is a retransmission only
when **both** the replay counter and the ANonce match; otherwise it starts a
fresh handshake. That is the behaviour needed against APs that restart the
handshake after a deauth, and it is what the tests pin.

## Still missing before a real join works

* The station state machine tying scan → associate → handshake → key install →
  link up, including failure paths (association rejected, handshake timeout,
  deauth/link-loss events) and reconnection with backoff. The kext layer has the
  pieces but no verified end-to-end run.
* The kext-side EAPOL plumbing: classifying received 802.1X frames before they
  are handed to the network stack, feeding them to `mv_wpa_rx()`, transmitting
  M2/M4, and calling `mv_cmd_key_material_ptk()`/`_gtk()` with the results.
* Selecting the AP's rates and capability bits from the scan entry — the
  association builder takes them as arguments, so this remains caller work.

Until those exist, the driver can bring the card up, scan, issue a join command
and run the handshake against frames it is given, but it cannot claim WPA2
connectivity on hardware.
