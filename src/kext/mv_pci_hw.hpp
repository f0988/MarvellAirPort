/*
 * MarvellAirPort - IOPCIDevice-backed implementation of the mv_hw_ops vtable.
 *
 * This is the only file in the project that talks to PCI hardware.  It owns:
 *
 *   - the BAR2 mapping (the 8897 register file; mwifiex reaches every register
 *     through pci_mmap1, which is BAR2: reference pcie.c:2967 maps it and
 *     pcie.c:230/247/260 read and write through it),
 *   - the DMA allocator the portable core calls through mv_hw_ops, and
 *   - the timed delay callbacks used by the command and firmware-download
 *     polling loops.
 *
 * The card is a 32-bit DMA device (docs/PHASE-02-PCIE-FIRMWARE.md).  Every
 * allocation therefore goes through IOBufferMemoryDescriptor with a physical
 * mask of 0xffffffff and is checked to be physically contiguous: the firmware
 * is handed one base address per ring, so a scattered ring would be read as
 * garbage.  See README.md, "Not verified (needs the card)", for what this does
 * *not* prove on hardware behind an IOMMU, and source/core's mv_data.h for the
 * descriptor addresses the firmware receives.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_PCI_HW_HPP
#define MARVELL_MV_PCI_HW_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>  /* also declares IOMemoryMap */
#include <IOKit/pci/IOPCIDevice.h>

extern "C" {
#include "marvell/mv_hw.h"
}

/*
 * One DMA allocation as seen by both halves of this layer.
 *
 * `phys` is the address handed to the firmware.  It is only meaningful while
 * `desc` is prepared; `virt` is a kernel virtual address that stays valid for
 * the lifetime of `desc`.
 */
struct mv_dma_block {
    IOBufferMemoryDescriptor *desc;
    void *virt;
    uint64_t phys;
    size_t size;
};

/*
 * Fixed cap on outstanding allocations.  The controller uses at most:
 *   1 command buffer + 1 response buffer + 3 descriptor rings
 *   + MV_TX_RING_SIZE + MV_RX_RING_SIZE frame buffers
 * = 5 + 32 + 32 = 69, plus one transient firmware-download buffer allocated
 * by mv_fw_download() itself = 70.  96 leaves room for a future event buffer
 * pool without touching this number.
 */
#define MV_PCI_MAX_DMA_ALLOCS 96

/*
 * PRIVATE: IOPCIDevice (public IOKit class) and the mv_hw_ops vtable contract
 * from include/marvell/mv_hw.h.  No Apple private symbol is used here.
 */
class MVPCIHardware : public OSObject {
    OSDeclareDefaultStructors(MVPCIHardware)

public:
    /*
     * Maps the register window and prepares the vtable.  The provider is not
     * retained: the controller owns it for longer than this object lives.
     * Returns false with an IOLog explanation on any failure.
     */
    bool initWithProvider(IOPCIDevice *provider);

    void free(void) APPLE_KEXT_OVERRIDE;

    /* vtable view handed to mv_dev_init()/mv_fw_download(). */
    const mv_hw_t *hw(void) const { return &fHw; }

    bool barMapped(void) const { return fBarBase != NULL; }
    vm_size_t barLength(void) const { return fBarLength; }

    /*
     * Allocation used by the controller for its own buffers.  Same pool and
     * same constraints as the mv_hw_ops dma_alloc callback, but with the
     * descriptor kept so the caller can get the virtual address again.
     * `out` is zeroed on failure.
     */
    bool allocate(size_t size, mv_dma_block *out);
    void releaseBlock(mv_dma_block *block);

    /* Number of live allocations; used by the start()/stop() leak check. */
    uint32_t allocationCount(void) const;

private:
    /* mv_hw_ops entry points.  ctx is the MVPCIHardware pointer. */
    static mv_status_t opRegRead(void *ctx, uint32_t reg, uint32_t *val);
    static mv_status_t opRegWrite(void *ctx, uint32_t reg, uint32_t val);
    static mv_status_t opPciRead32(void *ctx, uint8_t where, uint32_t *val);
    static mv_status_t opDmaAlloc(void *ctx, size_t size, void **vaddr,
                                  uint64_t *paddr);
    static void opDmaFree(void *ctx, size_t size, void *vaddr, uint64_t paddr);
    static void opDelayUs(void *ctx, uint32_t us);
    static void opDelayMs(void *ctx, uint32_t ms);

    static const mv_hw_ops_t sOps;

    bool mapBar(uint32_t barIndex);
    void unmapBar(void);

    int findSlot(uint64_t paddr) const;
    int freeSlot(void) const;

    IOPCIDevice *fProvider;         /* borrowed */
    IOMemoryMap *fBarMap;           /* owned (+1) */
    volatile uint8_t *fBarBase;     /* inside fBarMap */
    vm_size_t fBarLength;

    mv_dma_block fAllocs[MV_PCI_MAX_DMA_ALLOCS];
    mv_hw_t fHw;
};

#endif /* MARVELL_MV_PCI_HW_HPP */
