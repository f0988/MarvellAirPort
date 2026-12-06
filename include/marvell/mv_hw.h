/*
 * MarvellAirPort - hardware access contract.
 *
 * The portable core never touches PCI space directly.  It talks to a vtable
 * supplied by the platform layer: the kext provides an IOPCIDevice-backed
 * implementation, the host tests provide a fake card.  Everything above this
 * boundary is therefore testable on any machine.
 *
 * Only 32-bit register accesses exist: the 8897 register file is a 32-bit
 * little-endian aperture (mwifiex performs every access with a single
 * ioread32/iowrite32).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_HW_H
#define MARVELL_MV_HW_H

#include "marvell/mv_types.h"

typedef struct mv_hw_ops {
    mv_status_t (*reg_read)(void *ctx, uint32_t reg, uint32_t *val);
    mv_status_t (*reg_write)(void *ctx, uint32_t reg, uint32_t val);
    /* Allocates DMA-visible memory and returns both addresses.  paddr must
     * be usable by the device (32-bit mask on this card). */
    mv_status_t (*dma_alloc)(void *ctx, size_t size, void **vaddr,
                             uint64_t *paddr);
    void (*dma_free)(void *ctx, size_t size, void *vaddr, uint64_t paddr);
    void (*delay_us)(void *ctx, uint32_t us);
    void (*delay_ms)(void *ctx, uint32_t ms);
    /* PCI configuration-space read.  The data path needs exactly one: the
     * 8897 firmware crashes under ASPM unless the host reads PCI_VENDOR_ID
     * right after publishing the TX write pointer (pcie.c:1487-1492).
     * `where` is a byte offset into config space (0x00 = vendor id). */
    mv_status_t (*pci_read32)(void *ctx, uint8_t where, uint32_t *val);
} mv_hw_ops_t;

typedef struct mv_hw {
    const mv_hw_ops_t *ops;
    void *ctx;
} mv_hw_t;

static inline mv_status_t mv_hw_read32(const mv_hw_t *hw, uint32_t reg,
                                       uint32_t *val)
{
    return hw->ops->reg_read(hw->ctx, reg, val);
}

static inline mv_status_t mv_hw_write32(const mv_hw_t *hw, uint32_t reg,
                                        uint32_t val)
{
    return hw->ops->reg_write(hw->ctx, reg, val);
}

static inline mv_status_t mv_hw_dma_alloc(const mv_hw_t *hw, size_t size,
                                          void **vaddr, uint64_t *paddr)
{
    return hw->ops->dma_alloc(hw->ctx, size, vaddr, paddr);
}

static inline void mv_hw_dma_free(const mv_hw_t *hw, size_t size, void *vaddr,
                                  uint64_t paddr)
{
    hw->ops->dma_free(hw->ctx, size, vaddr, paddr);
}

static inline void mv_hw_delay_us(const mv_hw_t *hw, uint32_t us)
{
    hw->ops->delay_us(hw->ctx, us);
}

static inline void mv_hw_delay_ms(const mv_hw_t *hw, uint32_t ms)
{
    hw->ops->delay_ms(hw->ctx, ms);
}

static inline mv_status_t mv_hw_pci_read32(const mv_hw_t *hw, uint8_t where,
                                           uint32_t *val)
{
    /* Optional operation: the only user is the ASPM workaround read, which is
     * best effort (see mv_data.c).  Never call through a NULL slot. */
    if (hw == NULL || hw->ops == NULL || hw->ops->pci_read32 == NULL)
        return MV_ENOTSUP;
    return hw->ops->pci_read32(hw->ctx, where, val);
}

#endif /* MARVELL_MV_HW_H */
