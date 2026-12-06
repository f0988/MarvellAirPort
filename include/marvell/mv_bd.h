/*
 * MarvellAirPort - descriptor and ring pointer arithmetic.
 *
 * The 8897 uses "PFU" descriptors (20 bytes) for TX/RX rings and plain
 * 12-byte descriptors for the event ring.  Layouts come from struct
 * mwifiex_pfu_buf_desc / mwifiex_evt_buf_desc in pcie.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_BD_H
#define MARVELL_MV_BD_H

#include "marvell/mv_pcie.h"
#include "marvell/mv_types.h"

/* struct mwifiex_pfu_buf_desc, __packed. */
#define MV_PFU_DESC_SIZE   20
#define MV_EVT_DESC_SIZE   12

typedef struct mv_pfu_desc {
    uint16_t flags;
    uint16_t offset;
    uint16_t frag_len;
    uint16_t len;
    uint64_t paddr;
    uint32_t reserved;
} MV_PACKED mv_pfu_desc_t;

/* struct mwifiex_evt_buf_desc, __packed. */
typedef struct mv_evt_desc {
    uint64_t paddr;
    uint16_t len;
    uint16_t flags;
} MV_PACKED mv_evt_desc_t;

/* The structs above are for documentation; DMA memory is written through
 * explicit byte accessors so that no struct is ever aliased onto
 * unaligned memory.  Offsets within a PFU descriptor: */
#define MV_PFU_OFF_FLAGS    0
#define MV_PFU_OFF_OFFSET   2
#define MV_PFU_OFF_FRAGLEN  4
#define MV_PFU_OFF_LEN      6
#define MV_PFU_OFF_PADDR    8
#define MV_PFU_OFF_RESERVED 16

#define MV_EVT_OFF_PADDR    0
#define MV_EVT_OFF_LEN      8
#define MV_EVT_OFF_FLAGS    10

void mv_pfu_desc_set(void *desc, uint16_t flags, uint16_t offset,
                     uint16_t frag_len, uint16_t len, uint64_t paddr);
uint16_t mv_pfu_desc_flags(const void *desc);
uint16_t mv_pfu_desc_len(const void *desc);
uint64_t mv_pfu_desc_paddr(const void *desc);

void mv_evt_desc_set(void *desc, uint16_t flags, uint16_t len, uint64_t paddr);
uint16_t mv_evt_desc_flags(const void *desc);
uint16_t mv_evt_desc_len(const void *desc);
uint64_t mv_evt_desc_paddr(const void *desc);

/*
 * Single-producer/single-consumer index helpers for host-side rings where
 * producer and consumer are the same driver (numbers of descriptors in use).
 * Kept separate from the register encoding above, which has its own rollover
 * convention.
 */
uint32_t mv_ring_used(uint32_t wr, uint32_t rd, uint32_t size);
uint32_t mv_ring_free(uint32_t wr, uint32_t rd, uint32_t size);
uint32_t mv_ring_next(uint32_t idx, uint32_t size);

#endif /* MARVELL_MV_BD_H */
