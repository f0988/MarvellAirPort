/*
 * MarvellAirPort - event ring reception.
 *
 * The 8897 reports asynchronous things (scan completion, deauthentication,
 * link loss, ADDBA, firmware dumps) through a third DMA ring with eight
 * 12-byte descriptors.  The host prepares the buffers; firmware writes an
 * event into the next one and advances its write pointer.  The host reads,
 * refills the descriptor, advances its read pointer and writes it back to
 * MV_REG_EVT_RDPTR.
 *
 * Pointer encoding (pcie.c:1134, 1935-1938, 2035-2039):
 *   host read pointer starts at MV_BD_EVT_ROLLOVER   (index 0, 0x80)
 *   firmware write pointer starts at 0               (index 0, 0x00)
 * so "empty" is index-equal-with-different-rollover and "eight pending" is
 * index-equal-with-equal-rollover.  Reimplementing this as a plain
 * rd==wr test would either hang on the first wrap or fire on an empty ring.
 *
 * Event frame layout (pcie.c:1954-1970):
 *   le16 total_length   includes this 4-byte interface header
 *   le16 type           3 = event
 *   le32 event_cause    low 16 bits are the cause id
 *   u8   body[]         cause specific
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_EVT_H
#define MARVELL_MV_EVT_H

#include "marvell/mv_bd.h"
#include "marvell/mv_hw.h"
#include "marvell/mv_pcie.h"

#define MV_EVT_HDR_LEN      4u   /* interface header inside the frame */
#define MV_EVT_CAUSE_LEN    4u
#define MV_EVT_MIN_FRAME    (MV_EVT_HDR_LEN + MV_EVT_CAUSE_LEN)

/* Event cause ids (fw.h) that the driver acts on. */
#define MV_EVT_SCAN_COMPLETE     0x0058
#define MV_EVT_LINK_LOST         0x0003
#define MV_EVT_DEAUTHENTICATED   0x0008
#define MV_EVT_DISASSOCIATED     0x0009
#define MV_EVT_PS_AWAKE          0x000a
#define MV_EVT_PS_SLEEP          0x000b
#define MV_EVT_ADDBA             0x0033
#define MV_EVT_HS_ACT_REQ        0x0047
#define MV_EVT_FW_DUMP           0x0073

/* One event, valid until mv_evt_ring_release() is called. */
typedef struct mv_evt {
    uint32_t cause;          /* raw le32 cause word */
    uint32_t id;             /* cause & 0xffff */
    const uint8_t *body;     /* bytes after the cause field */
    size_t body_len;
} mv_evt_t;

typedef struct mv_evt_ring {
    mv_hw_t hw;
    void *desc;              /* MV_EVT_RING_SIZE * MV_EVT_DESC_SIZE bytes */
    uint8_t *frames;         /* MV_EVT_RING_SIZE * MV_EVT_BUF_SIZE bytes */
    uint64_t frames_paddr;   /* DMA address of the first frame */
    uint16_t rdptr;
    int in_flight;           /* an event was handed out and not yet released */
    uint32_t events;
    uint32_t errors;
} mv_evt_ring_t;

/*
 * Prepares the ring: zeroes the descriptors, points each at its buffer,
 * publishes the initial read pointer.  Returns MV_EIO if the register write
 * fails.
 */
mv_status_t mv_evt_ring_init(mv_evt_ring_t *r, const mv_hw_t *hw, void *desc,
                             uint8_t *frames, uint64_t frames_paddr);

/*
 * Reports whether firmware has at least one event for the host.
 * MV_OK with *pending set to 0 or 1.
 */
mv_status_t mv_evt_ring_pending(mv_evt_ring_t *r, int *pending);

/*
 * Hands out the next event.
 *    1        - *out describes a valid event; call mv_evt_ring_release()
 *    0        - ring empty; CPU_INTR_EVENT_DONE has been acknowledged
 *    MV_EAGAIN- the previous event has not been released yet
 *    <0       - register or descriptor error
 *
 * A malformed frame (bad type, length outside the descriptor, truncated
 * cause) is reported as MV_EBADMSG *after* the descriptor has been recycled,
 * so a single bad event cannot wedge the ring; the caller is expected to log
 * it and keep draining.
 */
int mv_evt_ring_next(mv_evt_ring_t *r, mv_evt_t *out);

/*
 * Recycles the descriptor of the event last handed out, advances the read
 * pointer and publishes it.  Idempotent: releasing with nothing in flight
 * does nothing and succeeds.
 */
mv_status_t mv_evt_ring_release(mv_evt_ring_t *r);

#endif /* MARVELL_MV_EVT_H */
