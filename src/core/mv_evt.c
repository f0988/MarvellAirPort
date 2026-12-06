/*
 * MarvellAirPort - event ring reception.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_evt.h"

#include "marvell/mv_mlan.h"

static const uint8_t *desc_at(const mv_evt_ring_t *r, uint32_t index)
{
    return (const uint8_t *)r->desc + (size_t)index * MV_EVT_DESC_SIZE;
}

static uint8_t *frame_at(const mv_evt_ring_t *r, uint32_t index)
{
    return r->frames + (size_t)index * MV_EVT_BUF_SIZE;
}

static void desc_recycle(mv_evt_ring_t *r, uint32_t index)
{
    mv_evt_desc_set((uint8_t *)r->desc + (size_t)index * MV_EVT_DESC_SIZE, 0,
                    MV_EVT_BUF_SIZE,
                    r->frames_paddr + (uint64_t)index * MV_EVT_BUF_SIZE);
}

/*
 * Rejects the descriptor at the read pointer: recycle it, advance, publish
 * the new pointer and report the frame as malformed.  Both frame-validation
 * failures in mv_evt_ring_next() use this path; a failed pointer write is
 * counted but not returned, because the frame itself was already invalid and
 * the caller must not mistake it for a transport error.
 */
static int evt_discard(mv_evt_ring_t *r, uint32_t index)
{
    r->errors++;
    desc_recycle(r, index);
    r->rdptr = (uint16_t)mv_evt_ptr_advance(r->rdptr);
    (void)mv_hw_write32(&r->hw, MV_REG_EVT_RDPTR, r->rdptr);
    return MV_EBADMSG;
}

mv_status_t mv_evt_ring_init(mv_evt_ring_t *r, const mv_hw_t *hw, void *desc,
                             uint8_t *frames, uint64_t frames_paddr)
{
    uint32_t i;

    if (r == NULL || hw == NULL || desc == NULL || frames == NULL)
        return MV_EINVAL;

    r->hw = *hw;
    r->desc = desc;
    r->frames = frames;
    r->frames_paddr = frames_paddr;
    r->in_flight = 0;
    r->events = 0;
    r->errors = 0;

    for (i = 0; i < MV_EVT_RING_SIZE; i++) {
        mv_memset((uint8_t *)desc + (size_t)i * MV_EVT_DESC_SIZE, 0,
                  MV_EVT_DESC_SIZE);
        desc_recycle(r, i);
    }

    /* Empty ring: index 0 with the rollover bit already set. */
    r->rdptr = (uint16_t)MV_BD_EVT_ROLLOVER;
    if (mv_hw_write32(&r->hw, MV_REG_EVT_RDPTR, r->rdptr) != MV_OK)
        return MV_EIO;
    return MV_OK;
}

mv_status_t mv_evt_ring_pending(mv_evt_ring_t *r, int *pending)
{
    uint32_t wr;
    mv_status_t st;

    if (r == NULL || pending == NULL)
        return MV_EINVAL;

    st = mv_hw_read32(&r->hw, MV_REG_EVT_WRPTR, &wr);
    if (st != MV_OK)
        return st;

    /* Indexes differ, or the ring wrapped exactly onto the read pointer. */
    *pending = ((wr & MV_EVT_PTR_MASK) != (r->rdptr & MV_EVT_PTR_MASK)) ||
               ((wr & MV_BD_EVT_ROLLOVER) ==
                (r->rdptr & MV_BD_EVT_ROLLOVER));
    return MV_OK;
}

int mv_evt_ring_next(mv_evt_ring_t *r, mv_evt_t *out)
{
    uint32_t index;
    uint32_t wr;
    const uint8_t *desc;
    const uint8_t *frame;
    uint32_t desc_len;
    uint16_t total;
    mv_status_t st;

    if (r == NULL || out == NULL)
        return MV_EINVAL;
    if (r->in_flight)
        return MV_EAGAIN;

    st = mv_hw_read32(&r->hw, MV_REG_EVT_WRPTR, &wr);
    if (st != MV_OK) {
        r->errors++;
        return st;
    }

    if (((wr & MV_EVT_PTR_MASK) != (r->rdptr & MV_EVT_PTR_MASK)) ||
        ((wr & MV_BD_EVT_ROLLOVER) == (r->rdptr & MV_BD_EVT_ROLLOVER))) {
        /* An event is waiting. */
    } else {
        /* Nothing pending: tell firmware the ring is drained. */
        if (mv_hw_write32(&r->hw, MV_REG_CPU_INT_EVENT,
                          MV_CPU_INTR_EVENT_DONE) != MV_OK) {
            r->errors++;
            return MV_EIO;
        }
        return 0;
    }

    index = r->rdptr & MV_EVT_PTR_MASK;
    desc = desc_at(r, index);
    desc_len = mv_evt_desc_len(desc);
    frame = frame_at(r, index);

    if (desc_len < MV_EVT_MIN_FRAME || desc_len > MV_EVT_BUF_SIZE)
        return evt_discard(r, index);

    total = mv_intf_hdr_len(frame);
    if (mv_intf_hdr_type(frame) != MV_TYPE_EVENT ||
        total < MV_EVT_MIN_FRAME || total > desc_len)
        return evt_discard(r, index);

    out->cause = mv_get_le32(frame + MV_EVT_HDR_LEN);
    out->id = out->cause & 0xffffu;
    out->body = frame + MV_EVT_MIN_FRAME;
    out->body_len = (size_t)total - MV_EVT_MIN_FRAME;

    r->in_flight = 1;
    r->events++;
    return 1;
}

mv_status_t mv_evt_ring_release(mv_evt_ring_t *r)
{
    uint32_t index;

    if (r == NULL)
        return MV_EINVAL;
    if (!r->in_flight)
        return MV_OK;

    index = r->rdptr & MV_EVT_PTR_MASK;
    desc_recycle(r, index);
    r->rdptr = (uint16_t)mv_evt_ptr_advance(r->rdptr);
    r->in_flight = 0;

    if (mv_hw_write32(&r->hw, MV_REG_EVT_RDPTR, r->rdptr) != MV_OK) {
        r->errors++;
        return MV_EIO;
    }
    return MV_OK;
}
