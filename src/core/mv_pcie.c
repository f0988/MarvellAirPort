/*
 * MarvellAirPort - 8897 ring pointer arithmetic.
 *
 * Mirrors mwifiex's mwifiex_pcie_update_tx_* / rx pointer bookkeeping: the
 * rollover bit toggles exactly when the index wraps, and both directions
 * share one register, so each side must preserve the other side's wrap bits
 * when writing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "marvell/mv_pcie.h"

uint32_t mv_tx_ptr_index(uint32_t ptr)
{
    return (ptr & MV_TX_PTR_MASK) >> MV_TX_PTR_SHIFT;
}

uint32_t mv_tx_ptr_advance(uint32_t ptr)
{
    ptr += MV_BD_TX_STEP;
    if (mv_tx_ptr_index(ptr) == MV_TX_RING_SIZE)
        ptr = (ptr & MV_BD_TX_ROLLOVER) ^ MV_BD_TX_ROLLOVER;
    return ptr;
}

uint32_t mv_tx_ptr_encode(uint32_t tx_ptr, uint32_t rx_ptr)
{
    return tx_ptr | (rx_ptr & MV_RX_WRAP_MASK);
}

uint32_t mv_rx_ptr_index(uint32_t ptr)
{
    return ptr & MV_RX_PTR_MASK;
}

uint32_t mv_rx_ptr_advance(uint32_t ptr)
{
    ptr++;
    if (mv_rx_ptr_index(ptr) == MV_RX_RING_SIZE)
        ptr = (ptr & MV_BD_RX_ROLLOVER) ^ MV_BD_RX_ROLLOVER;
    return ptr;
}

uint32_t mv_rx_ptr_encode(uint32_t rx_ptr, uint32_t tx_ptr)
{
    return rx_ptr | (tx_ptr & MV_TX_WRAP_MASK);
}

uint32_t mv_evt_ptr_index(uint32_t ptr)
{
    return ptr & MV_EVT_PTR_MASK;
}

uint32_t mv_evt_ptr_advance(uint32_t ptr)
{
    ptr++;
    if (mv_evt_ptr_index(ptr) == MV_EVT_RING_SIZE)
        ptr = (ptr & MV_BD_EVT_ROLLOVER) ^ MV_BD_EVT_ROLLOVER;
    return ptr;
}
