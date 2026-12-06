/*
 * MarvellAirPort - descriptor packing and host ring bookkeeping.
 *
 * DMA descriptors are written through byte accessors because the descriptor
 * rings are 8-byte aligned at best and accessing a packed struct directly is
 * undefined behaviour on some targets; these helpers are portable and unit
 * tested.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_bd.h"

/* ---- PFU descriptor (TX/RX, 8897) -------------------------------------- */

void mv_pfu_desc_set(void *desc, uint16_t flags, uint16_t offset,
                     uint16_t frag_len, uint16_t len, uint64_t paddr)
{
    uint8_t *d = (uint8_t *)desc;

    mv_put_le16(d + MV_PFU_OFF_FLAGS, flags);
    mv_put_le16(d + MV_PFU_OFF_OFFSET, offset);
    mv_put_le16(d + MV_PFU_OFF_FRAGLEN, frag_len);
    mv_put_le16(d + MV_PFU_OFF_LEN, len);
    mv_put_le32(d + MV_PFU_OFF_PADDR, (uint32_t)(paddr & 0xffffffffu));
    mv_put_le32(d + MV_PFU_OFF_PADDR + 4, (uint32_t)(paddr >> 32));
    mv_put_le32(d + MV_PFU_OFF_RESERVED, 0);
}

uint16_t mv_pfu_desc_flags(const void *desc)
{
    return mv_get_le16((const uint8_t *)desc + MV_PFU_OFF_FLAGS);
}

uint16_t mv_pfu_desc_len(const void *desc)
{
    return mv_get_le16((const uint8_t *)desc + MV_PFU_OFF_LEN);
}

uint64_t mv_pfu_desc_paddr(const void *desc)
{
    const uint8_t *d = (const uint8_t *)desc;

    return (uint64_t)mv_get_le32(d + MV_PFU_OFF_PADDR) |
           ((uint64_t)mv_get_le32(d + MV_PFU_OFF_PADDR + 4) << 32);
}

/* ---- Event descriptor (12 bytes) --------------------------------------- */

void mv_evt_desc_set(void *desc, uint16_t flags, uint16_t len, uint64_t paddr)
{
    uint8_t *d = (uint8_t *)desc;

    mv_put_le32(d + MV_EVT_OFF_PADDR, (uint32_t)(paddr & 0xffffffffu));
    mv_put_le32(d + MV_EVT_OFF_PADDR + 4, (uint32_t)(paddr >> 32));
    mv_put_le16(d + MV_EVT_OFF_LEN, len);
    mv_put_le16(d + MV_EVT_OFF_FLAGS, flags);
}

uint16_t mv_evt_desc_flags(const void *desc)
{
    return mv_get_le16((const uint8_t *)desc + MV_EVT_OFF_FLAGS);
}

uint16_t mv_evt_desc_len(const void *desc)
{
    return mv_get_le16((const uint8_t *)desc + MV_EVT_OFF_LEN);
}

uint64_t mv_evt_desc_paddr(const void *desc)
{
    const uint8_t *d = (const uint8_t *)desc;

    return (uint64_t)mv_get_le32(d + MV_EVT_OFF_PADDR) |
           ((uint64_t)mv_get_le32(d + MV_EVT_OFF_PADDR + 4) << 32);
}

/* ---- Host ring bookkeeping --------------------------------------------- */

uint32_t mv_ring_next(uint32_t idx, uint32_t size)
{
    idx++;
    return (idx == size) ? 0 : idx;
}

uint32_t mv_ring_used(uint32_t wr, uint32_t rd, uint32_t size)
{
    return (wr >= rd) ? (wr - rd) : (size - rd + wr);
}

uint32_t mv_ring_free(uint32_t wr, uint32_t rd, uint32_t size)
{
    /* One slot is always left empty so that wr == rd unambiguously means
     * "empty" rather than "full". */
    return size - 1 - mv_ring_used(wr, rd, size);
}
