/*
 * MarvellAirPort - IOPCIDevice-backed implementation of the mv_hw_ops vtable.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_pci_hw.hpp"

#include <IOKit/IOLib.h>
#include <string.h>

extern "C" {
#include "marvell/mv_log.h"
}

/*
 * Everything the portable core is allowed to tell the firmware about memory:
 * the card is a 32-bit DMA device, so no physical address may exceed 4 GiB.
 */
#define MV_PCI_DMA_MASK 0xFFFFFFFFULL

OSDefineMetaClassAndStructors(MVPCIHardware, OSObject)

/*
 * The vtable.  Static storage duration is fine: the function pointers do not
 * depend on the instance, and `ctx` carries the instance.
 */
const mv_hw_ops_t MVPCIHardware::sOps = {
    &MVPCIHardware::opRegRead,
    &MVPCIHardware::opRegWrite,
    &MVPCIHardware::opDmaAlloc,
    &MVPCIHardware::opDmaFree,
    &MVPCIHardware::opDelayUs,
    &MVPCIHardware::opDelayMs,
    &MVPCIHardware::opPciRead32,
};

bool MVPCIHardware::initWithProvider(IOPCIDevice *provider)
{
    if (!OSObject::init()) {
        return false;
    }
    if (!provider) {
        MV_LOGE("pci: no provider");
        return false;
    }

    fProvider = provider;
    fBarMap = NULL;
    fBarBase = NULL;
    fBarLength = 0;
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        fAllocs[i].desc = NULL;
        fAllocs[i].virt = NULL;
        fAllocs[i].phys = 0;
        fAllocs[i].size = 0;
    }

    fHw.ops = &sOps;
    fHw.ctx = this;

    if (!mapBar(2)) {
        return false;
    }
    return true;
}

void MVPCIHardware::free(void)
{
    unmapBar();

    /* Defensive: the controller is supposed to have released everything. */
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        if (fAllocs[i].desc != NULL) {
            MV_LOGE("pci: freeing leaked DMA block %u (%u bytes) at %#llx",
                    (unsigned)i, (unsigned)fAllocs[i].size,
                    (unsigned long long)fAllocs[i].phys);
            releaseBlock(&fAllocs[i]);
        }
    }
    OSObject::free();
}

/*
 * BAR2 is the register file.  The reference driver maps it with
 * pci_iomap(pdev, 2, 0) and reaches every register through it
 * (_src/pcie.c:2967 for the map, :230/:247/:260 for the accesses).
 *
 * NOTE: `barIndex` is the PCI BAR *number* (2 here), not an index into the
 * IOPCIDevice memory-descriptor array; mapBar() resolves it through the BAR's
 * config-space register.  If a future board exposes the register block on a
 * different BAR, this constant is the only thing that changes.
 */
bool MVPCIHardware::mapBar(uint32_t barIndex)
{
    /*
     * `barIndex` is the PCI BAR *number* (2 = the register file).  That is not
     * the same thing as an index into IOPCIDevice's memory-descriptor array:
     * I/O BARs are not in that array, and a 64-bit BAR takes one entry, so
     * getDeviceMemoryWithIndex(2) can return NULL even when BAR2 exists.
     * Resolve by config-space register first, then keep the old index-based
     * lookup as a fallback for layouts where the two happen to coincide.
     */
    UInt8 barReg = (UInt8)(kIOPCIConfigBaseAddress0 + barIndex * sizeof(UInt32));
    IOMemoryDescriptor *mem = fProvider->getDeviceMemoryWithRegister(barReg);
    if (mem == NULL) {
        mem = fProvider->getDeviceMemoryWithIndex(barIndex);
    }
    if (mem == NULL) {
        MV_LOGE("pci: no memory descriptor for BAR%u (config 0x%02x)",
                (unsigned)barIndex, (unsigned)barReg);
        UInt32 barValue = fProvider->configRead32(barReg);
        const char *barKind = (barValue & 1) ? "I/O"
                            : ((barValue & 0x6) == 0x4) ? "64-bit memory"
                            : "32-bit memory";
        MV_LOGE("pci: BAR%u config[0x%02x] = 0x%08x (%s)",
                (unsigned)barIndex, (unsigned)barReg, (unsigned)barValue,
                barKind);
        /* The enumeration makes the next log self-explanatory: it shows which
         * memory ranges macOS did assign, and how big each one is. */
        IOItemCount count = fProvider->getDeviceMemoryCount();
        for (IOItemCount i = 0; i < count; i++) {
            IOMemoryDescriptor *m = fProvider->getDeviceMemoryWithIndex((UInt32)i);
            if (m != NULL) {
                MV_LOGE("pci: memory[%u] is %llu bytes", (unsigned)i,
                        (unsigned long long)m->getLength());
            }
        }
        return false;
    }

    fBarMap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (fBarMap == NULL) {
        MV_LOGE("pci: could not map BAR%u", (unsigned)barIndex);
        return false;
    }

    fBarBase = (volatile uint8_t *)fBarMap->getVirtualAddress();
    fBarLength = (vm_size_t)fBarMap->getLength();
    if (fBarBase == NULL || fBarLength == 0) {
        MV_LOGE("pci: BAR%u mapped with no virtual address", (unsigned)barIndex);
        unmapBar();
        return false;
    }

    MV_LOGI("pci: BAR%u mapped, %u bytes at %p", (unsigned)barIndex,
            (unsigned)fBarLength, (const void *)fBarBase);
    return true;
}

void MVPCIHardware::unmapBar(void)
{
    if (fBarMap != NULL) {
        fBarMap->release();
        fBarMap = NULL;
    }
    fBarBase = NULL;
    fBarLength = 0;
}

mv_status_t MVPCIHardware::opRegRead(void *ctx, uint32_t reg, uint32_t *val)
{
    MVPCIHardware *self = (MVPCIHardware *)ctx;
    if (self == NULL || !self->barMapped() || val == NULL) {
        return MV_EINVAL;
    }
    if ((vm_size_t)reg + sizeof(uint32_t) > self->fBarLength) {
        MV_LOGE("pci: read of %#x outside the %u-byte BAR", reg,
                (unsigned)self->fBarLength);
        return MV_EINVAL;
    }
    /*
     * The register file is little-endian and the only supported host is
     * x86_64, so a plain 32-bit load is the correct access.  The BAR mapping
     * is device memory (uncached, strongly ordered), which is why no extra
     * cache maintenance is required here.
     */
    *val = *(volatile const uint32_t *)(const void *)(self->fBarBase + reg);
    return MV_OK;
}

mv_status_t MVPCIHardware::opRegWrite(void *ctx, uint32_t reg, uint32_t val)
{
    MVPCIHardware *self = (MVPCIHardware *)ctx;
    if (self == NULL || !self->barMapped()) {
        return MV_EINVAL;
    }
    if ((vm_size_t)reg + sizeof(uint32_t) > self->fBarLength) {
        MV_LOGE("pci: write of %#x outside the %u-byte BAR", reg,
                (unsigned)self->fBarLength);
        return MV_EINVAL;
    }
    *(volatile uint32_t *)(void *)(self->fBarBase + reg) = val;
    /*
     * Order the device write before any following load (doorbell followed by
     * a status poll).  Compiles to an mfence on x86_64.
     */
    __sync_synchronize();
    return MV_OK;
}

mv_status_t MVPCIHardware::opPciRead32(void *ctx, uint8_t where, uint32_t *val)
{
    MVPCIHardware *self = (MVPCIHardware *)ctx;
    if (self == NULL || self->fProvider == NULL || val == NULL) {
        return MV_EINVAL;
    }
    /*
     * One config-space read of PCI_VENDOR_ID after the TX doorbell: the
     * reference driver relies on it to keep the 8897 firmware out of an ASPM
     * crash (pcie.c:1487-1492).  configRead32() ignores offset bits 0-1.
     */
    *val = self->fProvider->configRead32(where);
    return MV_OK;
}

int MVPCIHardware::freeSlot(void) const
{
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        if (fAllocs[i].desc == NULL) {
            return i;
        }
    }
    return -1;
}

int MVPCIHardware::findSlot(uint64_t paddr) const
{
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        if (fAllocs[i].desc != NULL && fAllocs[i].phys == paddr) {
            return i;
        }
    }
    return -1;
}

bool MVPCIHardware::allocate(size_t size, mv_dma_block *out)
{
    if (out == NULL) {
        return false;
    }
    out->desc = NULL;
    out->virt = NULL;
    out->phys = 0;
    out->size = 0;

    if (size == 0) {
        return false;
    }

    int slot = freeSlot();
    if (slot < 0) {
        MV_LOGE("pci: out of DMA slots (%d); raise MV_PCI_MAX_DMA_ALLOCS",
                (int)MV_PCI_MAX_DMA_ALLOCS);
        return false;
    }

    /*
     * One physically contiguous block below 4 GiB.  kIOMemoryMapperNone keeps
     * the allocation in the kernel's direct-mapped window so getBytesNoCopy()
     * is a real, stable virtual address (the firmware needs the physical one
     * anyway).
     */
    IOBufferMemoryDescriptor *desc =
        IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous |
                kIOMemoryMapperNone,
            (mach_vm_size_t)size, (mach_vm_address_t)MV_PCI_DMA_MASK);
    if (desc == NULL) {
        MV_LOGE("pci: DMA allocation of %u bytes failed",
                (unsigned)size);
        return false;
    }

    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        MV_LOGE("pci: prepare of %u-byte DMA block failed", (unsigned)size);
        desc->release();
        return false;
    }

    void *virt = desc->getBytesNoCopy();
    if (virt == NULL) {
        MV_LOGE("pci: DMA block has no kernel virtual address");
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }

    IOByteCount segLen = 0;
    addr64_t phys = desc->getPhysicalSegment(0, &segLen, 0);
    if (phys == 0 || (uint64_t)segLen < (uint64_t)size) {
        MV_LOGE("pci: DMA block is not physically contiguous (%llu of %u "
                "bytes in the first segment)",
                (unsigned long long)segLen, (unsigned)size);
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }
    if (((uint64_t)phys + (uint64_t)size - 1) > MV_PCI_DMA_MASK) {
        MV_LOGE("pci: DMA block at %#llx is above the 32-bit limit",
                (unsigned long long)phys);
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }

    /* The firmware and the driver both treat unused descriptors as zero. */
    bzero(virt, size);

    fAllocs[slot].desc = desc;
    fAllocs[slot].virt = virt;
    fAllocs[slot].phys = (uint64_t)phys;
    fAllocs[slot].size = size;

    *out = fAllocs[slot];
    return true;
}

void MVPCIHardware::releaseBlock(mv_dma_block *block)
{
    if (block == NULL || block->desc == NULL) {
        return;
    }
    int slot = -1;
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        if (fAllocs[i].desc == block->desc) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        MV_LOGE("pci: release of an unknown DMA block (%p)",
                (const void *)block->desc);
        return;
    }
    fAllocs[slot].desc->complete(kIODirectionInOut);
    fAllocs[slot].desc->release();
    fAllocs[slot].desc = NULL;
    fAllocs[slot].virt = NULL;
    fAllocs[slot].phys = 0;
    fAllocs[slot].size = 0;

    block->desc = NULL;
    block->virt = NULL;
    block->phys = 0;
    block->size = 0;
}

uint32_t MVPCIHardware::allocationCount(void) const
{
    uint32_t n = 0;
    for (int i = 0; i < MV_PCI_MAX_DMA_ALLOCS; i++) {
        if (fAllocs[i].desc != NULL) {
            n++;
        }
    }
    return n;
}

/* --- mv_hw_ops entry points ------------------------------------------- */

mv_status_t MVPCIHardware::opDmaAlloc(void *ctx, size_t size, void **vaddr,
                                     uint64_t *paddr)
{
    MVPCIHardware *self = (MVPCIHardware *)ctx;
    if (self == NULL || vaddr == NULL || paddr == NULL) {
        return MV_EINVAL;
    }

    mv_dma_block block;
    if (!self->allocate(size, &block)) {
        return MV_ENOMEM;
    }
    *vaddr = block.virt;
    *paddr = block.phys;
    return MV_OK;
}

void MVPCIHardware::opDmaFree(void *ctx, size_t size, void *vaddr,
                              uint64_t paddr)
{
    MVPCIHardware *self = (MVPCIHardware *)ctx;
    if (self == NULL) {
        return;
    }
    (void)size;
    (void)vaddr;

    int slot = self->findSlot(paddr);
    if (slot < 0) {
        MV_LOGE("pci: dma_free of unknown physical address %#llx",
                (unsigned long long)paddr);
        return;
    }
    mv_dma_block block = self->fAllocs[slot];
    self->releaseBlock(&block);
}

void MVPCIHardware::opDelayUs(void *ctx, uint32_t us)
{
    (void)ctx;
    if (us > 0) {
        IODelay(us);
    }
}

void MVPCIHardware::opDelayMs(void *ctx, uint32_t ms)
{
    (void)ctx;
    /* IODelay() is spin-wait based and cannot be used for milliseconds. */
    while (ms > 0) {
        uint32_t chunk = (ms > 1000) ? 1000 : ms;
        IOSleep(chunk);
        ms -= chunk;
    }
}
