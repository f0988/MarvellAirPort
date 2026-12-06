/*
 * MarvellAirPort - 88W8897 PCIe bulk data path.
 *
 * The 8897 moves station data through two 32-slot PFU rings in host DMA
 * memory: a TX ring the host produces into and firmware consumes, and an RX
 * ring firmware produces into and the host consumes.  Every frame carries the
 * same 4-byte interface header the command and event rings use:
 *
 *   le16 total_len    whole frame, this header included
 *   le16 type         0 = data (fw.h MWIFIEX_TYPE_DATA)
 *
 *   Ethernet frame (14-byte header + payload, no FCS) follows immediately
 *   and is opaque to this layer: firmware prepends 802.11 and CCMP.
 *
 * Pointer encoding (this is the part that is easy to get backwards):
 * the 8897 packs two pointers into each of two registers.
 *
 *   MV_REG_WR_DATA_PTR_Q0_Q1 (0xC05C):
 *       bits 16..26  TX write pointer, host owned   (txbd_wrptr)
 *       bits  0..10  RX read  pointer, host owned   (rxbd_rdptr)
 *   MV_REG_RD_DATA_PTR_Q0_Q1 (0xC08C):
 *       bits 16..26  TX read  pointer, firmware owned (txbd_rdptr)
 *       bits  0..10  RX write pointer, firmware owned (rxbd_wrptr)
 *
 * pcie.c:1482-1485 writes `txbd_wrptr | (rxbd_rdptr & rx_wrap_mask)` to
 * reg->tx_wrptr and pcie.c:1637-1640 writes `rxbd_rdptr | (txbd_wrptr &
 * tx_wrap_mask)` to reg->rx_rdptr, which is the *same* 0xC05C for both
 * directions (pcie.c:67-68 maps tx_wrptr = rx_rdptr = 0xC05C).  So each side
 * must read the register back and preserve the other pointer's bits; a naive
 * write of only its own pointer would make firmware see a wrapped ring and
 * drop every frame.  The RX read pointer's rollover lives at bit 10, so the
 * whole 0x7FF field is preserved (MV_RX_WRAP_MASK).
 *
 * Ring state (pcie.c:982-992, 1055-1061):
 *   TX: host write pointer starts 0, firmware read pointer starts 0.
 *       PFU mode has no initial rollover bit (pcie.c:989-990).
 *   RX: host read pointer starts index 0 with the rollover bit set (0x400),
 *       firmware write pointer starts 0 (pcie.c:1060-1061).
 * So "TX ring full" is index-equal-with-different-rollover, and "RX has a
 * frame" is index-different-or-rollover-equal (pcie.h:277-283, pcie.c:1549).
 *
 * All 32 descriptors are usable: unlike the single-producer helpers in
 * mv_bd.h, neither ring reserves an empty slot.
 *
 * Queue 0 only: the 8897 station data path uses a single TX queue and a single
 * RX queue, addressed by the Q0 fields of the two registers above.  mwifiex
 * carries a port number only for its USB and SDIO transports (private
 * usb_port, set to MWIFIEX_USB_EP_DATA at init.c:77 and passed to
 * host_to_card at 11n_aggr.c:244); the PCIe PFU descriptor has no port field
 * and no data-port register is written here, so the API stays single-queue
 * rather than inventing generality the reference does not have.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_DATA_H
#define MARVELL_MV_DATA_H

#include "marvell/mv_bd.h"
#include "marvell/mv_hw.h"
#include "marvell/mv_mlan.h"
#include "marvell/mv_pcie.h"

/* PCI config-space offset read after publishing the TX write pointer.  The
 * reference reads PCI_VENDOR_ID at this point to keep the bus busy while ASPM
 * is enabled; firmware 15.68.19.p21 crashes randomly otherwise
 * (pcie.c:1487-1492).  The value is not used. */
#define MV_PCI_CFG_VENDOR_ID 0x00u

/* One TX ring: 32 PFU descriptors and 32 frame buffers. */
typedef struct mv_tx_ring {
    mv_hw_t hw;
    void *desc;              /* MV_TX_RING_SIZE * MV_PFU_DESC_SIZE bytes */
    uint32_t desc_paddr;     /* DMA address of the descriptor ring */
    uint8_t *bufs;           /* MV_TX_RING_SIZE * MV_TX_BUF_SIZE bytes */
    uint64_t bufs_paddr;     /* DMA address of the first buffer */
    uint32_t wrptr;          /* encoded host write pointer (bits 16..26) */
    uint32_t rdptr;          /* cached firmware read pointer (bits 16..26) */
    uint32_t pending;        /* frames queued and not yet completed */
    uint32_t sent;           /* frames published to the ring */
    uint32_t dropped;        /* frames rejected: oversize, empty or full ring */
    uint32_t completed;      /* descriptors reclaimed by mv_tx_ring_complete */
    uint32_t errors;         /* register or PCI config-space failures */
} mv_tx_ring_t;

/* One RX ring: 32 PFU descriptors and 32 frame buffers. */
typedef struct mv_rx_ring {
    mv_hw_t hw;
    void *desc;
    uint32_t desc_paddr;
    uint8_t *bufs;
    uint64_t bufs_paddr;
    uint32_t rdptr;          /* encoded host read pointer (bits 0..10) */
    int in_flight;           /* a frame was handed out and not yet released */
    uint32_t received;       /* frames handed to the caller */
    uint32_t dropped;        /* malformed frames discarded */
    uint32_t errors;         /* malformed frames + register failures */
} mv_rx_ring_t;

/*
 * Prepares the TX ring.  Zeroes every descriptor (pcie.c:739-763 leaves them
 * all zero until a frame is queued), records the pointers, sets the host write
 * pointer to 0 -- the reference's initial txbd_wrptr (pcie.c:987), because the
 * 8897 is a PFU device and pcie.c:989-990 only preloads the rollover bit for
 * the non-PFU 8766 -- and publishes it to MV_REG_WR_DATA_PTR_Q0_Q1, preserving
 * whatever RX read pointer bits are already there.
 *
 * Returns MV_EINVAL for a NULL argument, MV_EIO if the register is unreadable
 * or unwritable.
 */
mv_status_t mv_tx_ring_init(mv_tx_ring_t *t, const mv_hw_t *hw, void *desc,
                            uint32_t desc_paddr, uint8_t *bufs,
                            uint64_t bufs_paddr);

/*
 * Queues one Ethernet frame: writes the 4-byte interface header (total length
 * including header, MV_TYPE_DATA), copies the frame, fills the PFU descriptor
 * (flags FIRST|LAST, offset 0, len = frag_len = total, buffer paddr), advances
 * the write pointer, publishes it OR'd with the RX read pointer bits read back
 * from MV_REG_WR_DATA_PTR_Q0_Q1, performs the PCI_VENDOR_ID config-space read,
 * and rings CPU_INTR_DNLD_RDY (pcie.c:1439-1503).
 *
 *   MV_OK      - queued
 *   MV_EINVAL  - NULL ring/frame, len == 0, or len + header > MV_TX_BUF_SIZE
 *   MV_EAGAIN  - all 32 descriptors are in firmware's hands; the interrupt is
 *                still kicked so firmware drains the ring (pcie.c:1509-1516)
 *   MV_EIO     - the write pointer or the host interrupt register failed
 *
 * The PCI_VENDOR_ID read is best effort (INFERRED: the frame is already
 * published when it happens, so its failure is only counted in errors and the
 * doorbell is still rung).
 */
mv_status_t mv_tx_send_frame(mv_tx_ring_t *t, const uint8_t *frame, size_t len);

/*
 * Reclaims every descriptor firmware has consumed.  Reads firmware's TX read
 * pointer from MV_REG_RD_DATA_PTR_Q0_Q1, walks forward until it matches,
 * zeroes each reclaimed descriptor so a stale paddr/len can never be fetched
 * again (pcie.c:1365-1371), and advances the cached read pointer with the
 * same wrap rule firmware uses (pcie.c:1372-1386).  A bogus firmware pointer
 * cannot spin forever: at most MV_TX_RING_SIZE descriptors are reclaimed.
 *
 * *completed receives the count (may be 0).  MV_OK on success.
 */
mv_status_t mv_tx_ring_complete(mv_tx_ring_t *t, uint32_t *completed);

/* Non-zero when all 32 TX descriptors are queued (pcie.h:277-283 inverted). */
int mv_tx_ring_full(const mv_tx_ring_t *t);

/*
 * Prepares the RX ring.  Every descriptor points at its buffer with
 * len = frag_len = MV_RX_BUF_SIZE, offset 0 and flags SOP|EOP, exactly as
 * mwifiex_init_rxq_ring fills them (pcie.c:804-812).  The read pointer starts
 * at MV_BD_RX_ROLLOVER (pcie.c:1061) and is published OR'd with the current
 * TX write pointer bits read back from MV_REG_WR_DATA_PTR_Q0_Q1
 * (pcie.c:1699-1710).  Returns MV_EINVAL / MV_EIO.
 */
mv_status_t mv_rx_ring_init(mv_rx_ring_t *r, const mv_hw_t *hw, void *desc,
                            uint32_t desc_paddr, uint8_t *bufs,
                            uint64_t bufs_paddr);

/*
 * Hands out the next received Ethernet frame.
 *    1         - `*frame` and `*len` describe a frame; call
 *                mv_rx_ring_release()
 *                before fetching the next one.  *frame points just past the
 *                4-byte interface header, *len excludes it and the FCS.
 *    0         - ring empty
 *    MV_EAGAIN - the previous frame has not been released yet
 *    MV_EBADMSG- malformed entry (descriptor length outside 4..MV_RX_BUF_SIZE,
 *                interface type not MV_TYPE_DATA, total length below the
 *                header or above the descriptor/buffer, or not longer than
 *                the header per pcie.c:1571-1577).  The descriptor has been
 *                recycled and the pointer advanced before returning, so one
 *                bad frame cannot wedge the ring; the caller should keep
 *                draining.  The frame is counted in dropped and errors.
 *    <0        - register access failed
 */
int mv_rx_next(mv_rx_ring_t *r, const uint8_t **frame, size_t *len);

/*
 * Recycles the descriptor of the frame last handed out, advances the read
 * pointer with firmware's wrap rule (pcie.c:1627-1632) and publishes it OR'd
 * with the TX write pointer bits read back from MV_REG_WR_DATA_PTR_Q0_Q1
 * (pcie.c:1637-1640).  Idempotent when nothing is in flight.
 */
mv_status_t mv_rx_ring_release(mv_rx_ring_t *r);

#endif /* MARVELL_MV_DATA_H */
