/*
 * MarvellAirPort - 88W8897 PCIe bulk data path.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_data.h"

static uint8_t *tx_buf_at(const mv_tx_ring_t *t, uint32_t index)
{
    return t->bufs + (size_t)index * MV_TX_BUF_SIZE;
}

static const uint8_t *rx_desc_at(const mv_rx_ring_t *r, uint32_t index)
{
    return (const uint8_t *)r->desc + (size_t)index * MV_PFU_DESC_SIZE;
}

static uint8_t *rx_buf_at(const mv_rx_ring_t *r, uint32_t index)
{
    return r->bufs + (size_t)index * MV_RX_BUF_SIZE;
}

/*
 * pcie.h:277-283 for the 8897: "not full" is index different or rollover
 * equal, so full is index equal with rollover different.  All 32 slots are
 * available, unlike mv_ring_free().
 */
int mv_tx_ring_full(const mv_tx_ring_t *t)
{
    if (t == NULL)
        return 1;
    return (t->wrptr & MV_TX_PTR_MASK) == (t->rdptr & MV_TX_PTR_MASK) &&
           ((t->wrptr ^ t->rdptr) & MV_BD_TX_ROLLOVER) != 0;
}

/* 0xC05C holds our TX write pointer in bits 16..26 and the host-owned RX read
 * pointer in bits 0..10 (pcie.c:67, 1482-1485, 1637-1640), so read it back
 * and preserve the low field. */
static mv_status_t tx_write_wrptr(mv_tx_ring_t *t, uint32_t wrptr)
{
    uint32_t cur;
    mv_status_t st;

    st = mv_hw_read32(&t->hw, MV_REG_WR_DATA_PTR_Q0_Q1, &cur);
    if (st != MV_OK)
        return st;
    return mv_hw_write32(&t->hw, MV_REG_WR_DATA_PTR_Q0_Q1,
                         mv_tx_ptr_encode(wrptr, cur));
}

static mv_status_t rx_publish_rdptr(mv_rx_ring_t *r)
{
    uint32_t cur;
    mv_status_t st;

    st = mv_hw_read32(&r->hw, MV_REG_WR_DATA_PTR_Q0_Q1, &cur);
    if (st != MV_OK)
        return st;
    return mv_hw_write32(&r->hw, MV_REG_WR_DATA_PTR_Q0_Q1,
                         mv_rx_ptr_encode(r->rdptr, cur));
}

/* pcie.c:804-812 / 1613-1619: the descriptor a host hands back to firmware. */
static void rx_desc_recycle(mv_rx_ring_t *r, uint32_t index)
{
    mv_pfu_desc_set((uint8_t *)r->desc + (size_t)index * MV_PFU_DESC_SIZE,
                    (uint16_t)(MV_BD_SOP | MV_BD_EOP), 0, MV_RX_BUF_SIZE,
                    MV_RX_BUF_SIZE,
                    r->bufs_paddr + (uint64_t)index * MV_RX_BUF_SIZE);
}

mv_status_t mv_tx_ring_init(mv_tx_ring_t *t, const mv_hw_t *hw, void *desc,
                            uint32_t desc_paddr, uint8_t *bufs,
                            uint64_t bufs_paddr)
{
    mv_status_t st;

    if (t == NULL || hw == NULL || hw->ops == NULL || desc == NULL ||
        bufs == NULL)
        return MV_EINVAL;

    t->hw = *hw;
    t->desc = desc;
    t->desc_paddr = desc_paddr;
    t->bufs = bufs;
    t->bufs_paddr = bufs_paddr;
    t->wrptr = 0; /* pcie.c:987; PFU mode never sets an initial rollover */
    t->rdptr = 0; /* pcie.c:989-990 */
    t->pending = 0;
    t->sent = 0;
    t->dropped = 0;
    t->completed = 0;
    t->errors = 0;

    mv_memset(desc, 0, (size_t)MV_TX_RING_SIZE * MV_PFU_DESC_SIZE);

    st = tx_write_wrptr(t, t->wrptr);
    if (st != MV_OK) {
        t->errors++;
        return MV_EIO;
    }
    return MV_OK;
}

mv_status_t mv_tx_send_frame(mv_tx_ring_t *t, const uint8_t *frame, size_t len)
{
    uint32_t index, next;
    uint8_t *buf;
    uint16_t total;
    uint32_t dummy;
    mv_status_t st;

    if (t == NULL || frame == NULL)
        return MV_EINVAL;
    if (len == 0 || len > (size_t)(MV_TX_BUF_SIZE - MV_INTF_HDR_LEN)) {
        t->dropped++;
        return MV_EINVAL;
    }
    if (mv_tx_ring_full(t)) {
        /* pcie.c:1509-1516: firmware still owns every descriptor, but the
         * reference kicks DNLD_RDY anyway so firmware drains the ring, then
         * reports -EBUSY (MV_EAGAIN here). */
        (void)mv_hw_write32(&t->hw, MV_REG_CPU_INT_EVENT,
                            MV_CPU_INTR_DNLD_RDY);
        t->dropped++;
        return MV_EAGAIN;
    }

    index = mv_tx_ptr_index(t->wrptr);
    if (index >= MV_TX_RING_SIZE) {
        /* The cached pointer can only get here after corruption; refuse
         * rather than write outside the caller's buffer area. */
        t->dropped++;
        return MV_EINVAL;
    }
    buf = tx_buf_at(t, index);

    total = (uint16_t)((uint32_t)len + MV_INTF_HDR_LEN);
    /* pcie.c:1439-1440: the length field counts the header itself. */
    mv_intf_hdr_write(buf, total, MV_TYPE_DATA);
    mv_memcpy(buf + MV_INTF_HDR_LEN, frame, len);

    /* pcie.c:1451-1458: one buffer holds the whole frame. */
    mv_pfu_desc_set((uint8_t *)t->desc + (size_t)index * MV_PFU_DESC_SIZE,
                    (uint16_t)(MV_BD_FIRST_DESC | MV_BD_LAST_DESC), 0, total,
                    total,
                    t->bufs_paddr + (uint64_t)index * MV_TX_BUF_SIZE);

    next = mv_tx_ptr_advance(t->wrptr);
    st = tx_write_wrptr(t, next);
    if (st != MV_OK) {
        /* Nothing was published, so firmware never sees this slot; the next
         * send rewrites it from the same index. */
        t->dropped++;
        return st;
    }
    t->wrptr = next;
    t->pending++;
    t->sent++;

    /*
     * pcie.c:1487-1492: keep the bus busy after the write pointer store, or
     * firmware 15.68.19.p21 crashes under ASPM.  Nothing uses the value.
     *
     * INFERRED: this read is best effort.  The descriptor is already published
     * at this point, so refusing to ring the doorbell because an unused config
     * read failed would strand a frame firmware is entitled to consume.  A
     * failure is counted in t->errors instead; a host without the optional
     * mv_hw_pci_read32 op gets MV_ENOTSUP here and keeps working (minus the
     * workaround).
     */
    if (mv_hw_pci_read32(&t->hw, MV_PCI_CFG_VENDOR_ID, &dummy) != MV_OK)
        t->errors++;

    /* pcie.c:1500-1503: tell firmware there is work.  The reference may
     * defer this when more packets follow (tx_param->next_pkt_len); this API
     * has no such hint, so it always rings. */
    if (mv_hw_write32(&t->hw, MV_REG_CPU_INT_EVENT, MV_CPU_INTR_DNLD_RDY) !=
        MV_OK) {
        t->errors++;
        return MV_EIO;
    }
    return MV_OK;
}

mv_status_t mv_tx_ring_complete(mv_tx_ring_t *t, uint32_t *completed)
{
    uint32_t fw;
    uint32_t n = 0;
    uint32_t index;
    mv_status_t st;

    if (t == NULL)
        return MV_EINVAL;

    st = mv_hw_read32(&t->hw, MV_REG_RD_DATA_PTR_Q0_Q1, &fw);
    if (st != MV_OK) {
        t->errors++;
        return st;
    }

    /* pcie.c:1337-1340: firmware's read pointer differs in index, or in
     * rollover, from ours. */
    while (n < MV_TX_RING_SIZE &&
           (((t->rdptr & MV_TX_PTR_MASK) != (fw & MV_TX_PTR_MASK)) ||
            ((t->rdptr ^ fw) & MV_BD_TX_ROLLOVER) != 0)) {
        index = mv_tx_ptr_index(t->rdptr);
        if (index >= MV_TX_RING_SIZE)
            break;
        /* pcie.c:1365-1371: clear it so firmware cannot read a stale
         * paddr/len out of the reclaimed slot. */
        mv_memset((uint8_t *)t->desc + (size_t)index * MV_PFU_DESC_SIZE, 0,
                  MV_PFU_DESC_SIZE);
        t->rdptr = mv_tx_ptr_advance(t->rdptr);
        if (t->pending != 0)
            t->pending--;
        n++;
    }

    t->completed += n;
    if (completed != NULL)
        *completed = n;
    return MV_OK;
}

mv_status_t mv_rx_ring_init(mv_rx_ring_t *r, const mv_hw_t *hw, void *desc,
                            uint32_t desc_paddr, uint8_t *bufs,
                            uint64_t bufs_paddr)
{
    uint32_t i;
    mv_status_t st;

    if (r == NULL || hw == NULL || hw->ops == NULL || desc == NULL ||
        bufs == NULL)
        return MV_EINVAL;

    r->hw = *hw;
    r->desc = desc;
    r->desc_paddr = desc_paddr;
    r->bufs = bufs;
    r->bufs_paddr = bufs_paddr;
    r->in_flight = 0;
    r->received = 0;
    r->dropped = 0;
    r->errors = 0;

    for (i = 0; i < MV_RX_RING_SIZE; i++) {
        mv_memset((uint8_t *)desc + (size_t)i * MV_PFU_DESC_SIZE, 0,
                  MV_PFU_DESC_SIZE);
        rx_desc_recycle(r, i);
    }

    /* pcie.c:1061: index 0 with the rollover bit already set, so an empty
     * ring cannot be mistaken for a ring firmware wrapped onto. */
    r->rdptr = MV_BD_RX_ROLLOVER;
    st = rx_publish_rdptr(r);
    if (st != MV_OK)
        return MV_EIO;
    return MV_OK;
}

/* One malformed entry: recycle, advance, publish, count, report.  Never
 * leaves the read pointer where it was, so the ring cannot wedge. */
static int rx_bad(mv_rx_ring_t *r, uint32_t index)
{
    r->dropped++;
    r->errors++;
    rx_desc_recycle(r, index);
    r->rdptr = mv_rx_ptr_advance(r->rdptr);
    if (rx_publish_rdptr(r) != MV_OK)
        r->errors++;
    return MV_EBADMSG;
}

int mv_rx_next(mv_rx_ring_t *r, const uint8_t **frame, size_t *len)
{
    uint32_t fw;
    uint32_t index;
    uint32_t desc_len;
    uint16_t total;
    uint8_t *buf;
    mv_status_t st;

    if (r == NULL || frame == NULL || len == NULL)
        return MV_EINVAL;
    if (r->in_flight)
        return MV_EAGAIN;

    st = mv_hw_read32(&r->hw, MV_REG_RD_DATA_PTR_Q0_Q1, &fw);
    if (st != MV_OK) {
        r->errors++;
        return (int)st;
    }

    /* pcie.c:1549-1552: same test as the event ring. */
    if (((fw & MV_RX_PTR_MASK) == (r->rdptr & MV_RX_PTR_MASK)) &&
        ((fw & MV_BD_RX_ROLLOVER) != (r->rdptr & MV_BD_RX_ROLLOVER)))
        return 0;

    index = r->rdptr & MV_RX_PTR_MASK;
    if (index >= MV_RX_RING_SIZE) {
        r->errors++;
        return MV_EBADMSG;
    }
    desc_len = mv_pfu_desc_len(rx_desc_at(r, index));
    buf = rx_buf_at(r, index);

    /* The host wrote this length; firmware is not allowed to shrink it below
     * the interface header or grow it past the mapped buffer. */
    if (desc_len < MV_INTF_HDR_LEN || desc_len > MV_RX_BUF_SIZE)
        return rx_bad(r, index);

    total = mv_intf_hdr_len(buf);
    /* pcie.c:1571-1577: firmware's total must be longer than the header and
     * no longer than the receive buffer; here it must also fit the declared
     * descriptor. */
    if (mv_intf_hdr_type(buf) != MV_TYPE_DATA ||
        total <= MV_INTF_HDR_LEN || total > desc_len ||
        total > MV_RX_BUF_SIZE)
        return rx_bad(r, index);

    *frame = buf + MV_INTF_HDR_LEN;
    *len = (size_t)total - MV_INTF_HDR_LEN;
    r->in_flight = 1;
    r->received++;
    return 1;
}

mv_status_t mv_rx_ring_release(mv_rx_ring_t *r)
{
    uint32_t index;
    mv_status_t st;

    if (r == NULL)
        return MV_EINVAL;
    if (!r->in_flight)
        return MV_OK;

    index = r->rdptr & MV_RX_PTR_MASK;
    if (index >= MV_RX_RING_SIZE)
        return MV_EINVAL;

    rx_desc_recycle(r, index);
    r->rdptr = mv_rx_ptr_advance(r->rdptr);
    r->in_flight = 0;

    st = rx_publish_rdptr(r);
    if (st != MV_OK) {
        r->errors++;
        return MV_EIO;
    }
    return MV_OK;
}
