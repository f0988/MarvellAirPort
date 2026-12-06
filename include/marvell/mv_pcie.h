/*
 * MarvellAirPort - 88W8897 PCIe hardware contract.
 *
 * Every constant in this file is transcribed from the Linux mwifiex driver
 * (drivers/net/wireless/marvell/mwifiex/pcie.h, pcie.c), which is the only
 * public documentation of these registers.  Nothing here is guessed; where
 * the value was confirmed against a live card the comment says so.
 *
 * Register access is 32-bit little-endian through BAR2.  BAR0 is mapped by
 * the Linux driver but never dereferenced, so this driver does not use it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_PCIE_H
#define MARVELL_MV_PCIE_H

#include "marvell/mv_types.h"

/* PCI identity. */
#define MV_PCI_VENDOR_MARVELL       0x11ab
#define MV_PCI_DEV_88W8766P         0x2b30
#define MV_PCI_DEV_88W8897          0x2b38
#define MV_PCI_DEV_88W8997          0x2b42

/* Chip revision, read from the vendor-defined register after reset. */
#define MV_CHIP_VER_8897_A0         0x1100
#define MV_CHIP_VER_8897_B0         0x1200

/* Register file (BAR2).  Names follow mwifiex. */
#define MV_REG_CMD_ADDR_LO          0xC10   /* scratch 0 */
#define MV_REG_CMD_ADDR_HI          0xC14   /* scratch 1 */
#define MV_REG_CPU_INT_EVENT        0xC18
#define MV_REG_CPU_INT_STATUS       0xC1C
#define MV_REG_HOST_INT_STATUS      0xC30
#define MV_REG_HOST_INT_MASK        0xC34
#define MV_REG_HOST_INT_STATUS_MASK 0xC3C
#define MV_REG_CMD_SIZE             0xC40   /* scratch 2; also dnld block len */
#define MV_REG_FW_STATUS            0xC44   /* scratch 3 */
#define MV_REG_CMDRSP_ADDR_LO       0xCD0   /* scratch 4 */
#define MV_REG_CMDRSP_ADDR_HI       0xCD4   /* scratch 5 */
#define MV_REG_EVT_RDPTR            0xCE8   /* scratch 10 */
#define MV_REG_EVT_WRPTR            0xCEC   /* scratch 11 */
#define MV_REG_DRV_RDY              0xCF0   /* scratch 12 */
#define MV_REG_FW_DUMP_CTRL         0xCF4   /* scratch 13 */
#define MV_REG_FW_DUMP_START        0xCF8   /* scratch 14 */
#define MV_REG_FW_DUMP_END          0xCFF
/* The 8897 shares one register for TX write and RX read pointers, and a
 * second one for TX read and RX write pointers. */
#define MV_REG_WR_DATA_PTR_Q0_Q1    0xC05C
#define MV_REG_RD_DATA_PTR_Q0_Q1    0xC08C

/* Host -> firmware doorbell bits (written to CPU_INT_EVENT). */
#define MV_CPU_INTR_DNLD_RDY        (1u << 0)
#define MV_CPU_INTR_DOOR_BELL       (1u << 1)
#define MV_CPU_INTR_SLEEP_CFM_DONE  (1u << 2)
#define MV_CPU_INTR_RESET           (1u << 3)
#define MV_CPU_INTR_EVENT_DONE      (1u << 5)

/* Firmware -> host interrupt bits (HOST_INT_STATUS / HOST_INT_MASK). */
#define MV_HOST_INTR_DNLD_DONE      (1u << 0)
#define MV_HOST_INTR_UPLD_RDY       (1u << 1)
#define MV_HOST_INTR_CMD_DONE       (1u << 2)
#define MV_HOST_INTR_EVENT_RDY      (1u << 3)
#define MV_HOST_INTR_MASK           (MV_HOST_INTR_DNLD_DONE | \
                                     MV_HOST_INTR_UPLD_RDY  | \
                                     MV_HOST_INTR_CMD_DONE  | \
                                     MV_HOST_INTR_EVENT_RDY)

/* Descriptor flags (PFU descriptors, 8897 only -- 8766 has no PFU mode). */
#define MV_BD_FIRST_DESC            (1u << 0)
#define MV_BD_LAST_DESC             (1u << 1)
#define MV_BD_SOP                   (1u << 0)
#define MV_BD_EOP                   (1u << 1)
#define MV_BD_XS_SOP                (1u << 2)
#define MV_BD_XS_EOP                (1u << 3)
#define MV_BD_EVT_ROLLOVER          (1u << 7)
#define MV_BD_RX_ROLLOVER           (1u << 10)
/* TX descriptors advance by one index unit in the pointer field.
 *
 * Initial values differ per ring and this is easy to get wrong:
 *   TX  write pointer starts at 0      (pcie.c:987, unconditional; PFU mode
 *                                       never seeds the rollover bit)
 *   RX  read  pointer starts at 1<<10  (pcie.c:1060-1061)
 *   EVT read  pointer starts at 1<<7   (pcie.c:1134, 1180)
 * The RX/EVT rings therefore start with the rollover bit "used", which is what
 * makes their empty condition unambiguous against a firmware pointer of 0. */
#define MV_BD_TX_STEP               (1u << 16)
#define MV_TX_PTR_INIT              0u
#define MV_RX_PTR_INIT              MV_BD_RX_ROLLOVER
#define MV_EVT_PTR_INIT             MV_BD_EVT_ROLLOVER
#define MV_BD_TX_START_PTR          (1u << 16)
#define MV_BD_TX_ROLLOVER           (1u << 26)

/* Pointer register packing for the 8897. */
#define MV_TX_PTR_MASK              0x03FF0000u
#define MV_TX_WRAP_MASK             0x07FF0000u
#define MV_TX_PTR_SHIFT             16
#define MV_RX_PTR_MASK              0x000003FFu
#define MV_RX_WRAP_MASK             0x000007FFu
#define MV_EVT_PTR_MASK             0x0000000Fu

/* Ring geometry. */
#define MV_TX_RING_SIZE             32      /* MWIFIEX_MAX_TXRX_BD */
#define MV_RX_RING_SIZE             32
#define MV_EVT_RING_SIZE            8       /* MWIFIEX_MAX_EVT_BD */

/* Buffer sizes.  RX buffers carry 64 bytes of headroom so the firmware's
 * 4-byte transfer header stays writable. */
#define MV_TX_BUF_SIZE              4096
#define MV_RX_BUF_SIZE              4096
#define MV_RX_HEADROOM              64
#define MV_EVT_BUF_SIZE             2048
#define MV_MAX_CMD_SIZE             2048    /* ioctl.h: MWIFIEX_MAX_CMD_SIZE */
#define MV_MAX_UPLD_SIZE            2312    /* main.h: MWIFIEX_UPLD_SIZE */

/* Firmware/host handshake magic values. */
#define MV_FW_READY_COOKIE          0xFEDCBA00u  /* written to DRV_RDY */
#define MV_SLEEP_COOKIE             0xBEEFBEEFu
#define MV_FW_AWAKE_COOKIE          0xAA55AA55u
#define MV_FLR_HAPPENS              0xFEDCBABAu

/* Retry limits. */
#define MV_MAX_WRITE_IOMEM_RETRY    2
#define MV_MAX_POLL_TRIES           100
#define MV_FW_STATUS_POLL_COUNT     150
#define MV_FW_STATUS_POLL_MS        100

/*
 * Pure pointer arithmetic.  These mirror mwifiex exactly, including the
 * "rollover" bits that double as the wrap indicator.  They are separated
 * from any register access so they can be unit tested.
 */

/* Index of the next TX descriptor: (ptr & TX_PTR_MASK) >> 16. */
uint32_t mv_tx_ptr_index(uint32_t ptr);
/* Advance after queueing one frame: ptr += TX_START_PTR, wrapping at 32. */
uint32_t mv_tx_ptr_advance(uint32_t ptr);
/* Value to write to WR_DATA_PTR_Q0_Q1: our TX pointer plus the RX wrap bits
 * owned by the firmware side. */
uint32_t mv_tx_ptr_encode(uint32_t tx_ptr, uint32_t rx_ptr);

uint32_t mv_rx_ptr_index(uint32_t ptr);
uint32_t mv_rx_ptr_advance(uint32_t ptr);
uint32_t mv_rx_ptr_encode(uint32_t rx_ptr, uint32_t tx_ptr);

uint32_t mv_evt_ptr_index(uint32_t ptr);
uint32_t mv_evt_ptr_advance(uint32_t ptr);

#endif /* MARVELL_MV_PCIE_H */
