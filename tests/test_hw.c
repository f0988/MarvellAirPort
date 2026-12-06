/*
 * MarvellAirPort - hardware contract tests: descriptor packing, ring pointer
 * arithmetic and host ring bookkeeping.
 *
 * The expected values here are derived from the mwifiex reference code, not
 * from our own implementation: each pointer case is a sequence mwifiex can
 * actually produce (initial value, first advance, wrap, second wrap).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "mv_test.h"

#include "marvell/mv_bd.h"
#include "marvell/mv_pcie.h"
#include "marvell/mv_types.h"

MV_STATIC_ASSERT(MV_PFU_DESC_SIZE == 20, "PFU descriptor is 20 bytes");
MV_STATIC_ASSERT(MV_EVT_DESC_SIZE == 12, "event descriptor is 12 bytes");
MV_STATIC_ASSERT(sizeof(mv_pfu_desc_t) == 20, "packed PFU struct");
MV_STATIC_ASSERT(sizeof(mv_evt_desc_t) == 12, "packed event struct");

TEST_CASE(hw_pfu_desc)
{
    uint8_t d[MV_PFU_DESC_SIZE];
    int i;

    memset(d, 0xa5, sizeof(d));
    mv_pfu_desc_set(d, MV_BD_FIRST_DESC | MV_BD_LAST_DESC, 0x0010, 0x0100,
                    0x00ff, 0x1234567800009000ull);

    /* Exact byte layout: flags, offset, frag_len, len, paddr, reserved. */
    CHECK_EQ(d[0], 0x03);
    CHECK_EQ(d[1], 0x00);
    CHECK_EQ(d[2], 0x10);
    CHECK_EQ(d[3], 0x00);
    CHECK_EQ(d[4], 0x00);
    CHECK_EQ(d[5], 0x01);
    CHECK_EQ(d[6], 0xff);
    CHECK_EQ(d[7], 0x00);
    CHECK_EQ(d[8], 0x00);
    CHECK_EQ(d[9], 0x90);
    CHECK_EQ(d[10], 0x00);
    CHECK_EQ(d[11], 0x00);
    CHECK_EQ(d[12], 0x78);
    CHECK_EQ(d[13], 0x56);
    CHECK_EQ(d[14], 0x34);
    CHECK_EQ(d[15], 0x12);
    for (i = 16; i < 20; i++)
        CHECK_EQ(d[i], 0x00);

    CHECK_EQ(mv_pfu_desc_flags(d), MV_BD_FIRST_DESC | MV_BD_LAST_DESC);
    CHECK_EQ(mv_pfu_desc_len(d), 0x00ff);
    CHECK_EQ(mv_pfu_desc_paddr(d), 0x1234567800009000ull);

    /* A 32-bit-only card must round-trip a 32-bit address unchanged. */
    mv_pfu_desc_set(d, 0, 0, 0x0400, 0x0400, 0xdeadb000ull);
    CHECK_EQ(mv_pfu_desc_paddr(d), 0xdeadb000ull);
    CHECK_EQ(mv_pfu_desc_flags(d), 0);
}

TEST_CASE(hw_evt_desc)
{
    uint8_t d[MV_EVT_DESC_SIZE];

    memset(d, 0xa5, sizeof(d));
    mv_evt_desc_set(d, 0, 0x0200, 0x00000000fedcb000ull);

    CHECK_EQ(mv_evt_desc_paddr(d), 0xfedcb000ull);
    CHECK_EQ(mv_evt_desc_len(d), 0x0200);
    CHECK_EQ(mv_evt_desc_flags(d), 0);

    mv_evt_desc_set(d, 0x0001, 0x0010, 0x1000);
    CHECK_EQ(mv_evt_desc_flags(d), 1);
    CHECK_EQ(mv_evt_desc_len(d), 0x10);
    CHECK_EQ(mv_evt_desc_paddr(d), 0x1000);
}

TEST_CASE(hw_tx_ptr)
{
    /* The reference stores 0 as the initial TX write pointer (pcie.c:987) and
     * PFU mode never seeds the rollover bit, unlike RX and event. */
    uint32_t p = MV_TX_PTR_INIT;
    int i;

    CHECK_EQ(MV_TX_PTR_INIT, 0u);
    CHECK_EQ(mv_tx_ptr_index(p), 0);
    p = mv_tx_ptr_advance(p);
    CHECK_EQ(p, MV_BD_TX_STEP);
    CHECK_EQ(mv_tx_ptr_index(p), 1);

    /* Advance to the wrap point: index returns to zero and the rollover bit
     * toggles from clear to set. */
    for (i = 1; i < MV_TX_RING_SIZE; i++)
        p = mv_tx_ptr_advance(p);
    CHECK_EQ(mv_tx_ptr_index(p), 0);
    CHECK_EQ(p, MV_BD_TX_ROLLOVER);

    /* Second lap toggles it back off. */
    for (i = 0; i < MV_TX_RING_SIZE; i++)
        p = mv_tx_ptr_advance(p);
    CHECK_EQ(mv_tx_ptr_index(p), 0);
    CHECK_EQ(p, 0u);

    /* Encoding keeps our pointer and takes only the peer's RX wrap bits. */
    CHECK_EQ(mv_tx_ptr_encode(0x00020000u, 0x00000400u), 0x00020400u);
    CHECK_EQ(mv_tx_ptr_encode(0x04020000u, 0x00000FFFu), 0x040207FFu);
    CHECK_EQ(mv_tx_ptr_encode(0x04020000u, 0x03FF0000u), 0x04020000u);
}

TEST_CASE(hw_rx_ptr)
{
    uint32_t p = MV_BD_RX_ROLLOVER; /* 1 << 10, index 0 */
    int i;

    CHECK_EQ(mv_rx_ptr_index(p), 0);
    p = mv_rx_ptr_advance(p);
    CHECK_EQ(mv_rx_ptr_index(p), 1);
    CHECK_EQ(p, MV_BD_RX_ROLLOVER | 1u);

    for (i = 1; i < MV_RX_RING_SIZE; i++)
        p = mv_rx_ptr_advance(p);
    CHECK_EQ(mv_rx_ptr_index(p), 0);
    CHECK_EQ(p, 0u);

    for (i = 0; i < MV_RX_RING_SIZE; i++)
        p = mv_rx_ptr_advance(p);
    CHECK_EQ(p, MV_BD_RX_ROLLOVER);

    /* The RX read pointer carries the TX wrap bits of the shared register. */
    CHECK_EQ(mv_rx_ptr_encode(MV_BD_RX_ROLLOVER, 0x04000000u),
             MV_BD_RX_ROLLOVER | 0x04000000u);
    CHECK_EQ(mv_rx_ptr_encode(0x0405, 0x04000000u), 0x04000405u);
}

TEST_CASE(hw_evt_ptr)
{
    uint32_t p = MV_BD_EVT_ROLLOVER; /* 1 << 7, index 0 */
    int i;

    CHECK_EQ(mv_evt_ptr_index(p), 0);
    p = mv_evt_ptr_advance(p);
    CHECK_EQ(mv_evt_ptr_index(p), 1);

    for (i = 1; i < MV_EVT_RING_SIZE; i++)
        p = mv_evt_ptr_advance(p);
    CHECK_EQ(mv_evt_ptr_index(p), 0);
    CHECK_EQ(p, 0u);

    for (i = 0; i < MV_EVT_RING_SIZE; i++)
        p = mv_evt_ptr_advance(p);
    CHECK_EQ(p, MV_BD_EVT_ROLLOVER);
}

TEST_CASE(hw_ring_counts)
{
    const uint32_t size = MV_TX_RING_SIZE;

    CHECK_EQ(mv_ring_next(0, size), 1);
    CHECK_EQ(mv_ring_next(size - 1, size), 0);

    CHECK_EQ(mv_ring_used(0, 0, size), 0);
    CHECK_EQ(mv_ring_free(0, 0, size), size - 1);
    CHECK_EQ(mv_ring_used(5, 2, size), 3);
    /* Producer wrapped past the end, consumer still behind. */
    CHECK_EQ(mv_ring_used(2, 30, size), size - 28);
    CHECK_EQ(mv_ring_free(2, 30, size), size - 1 - (size - 28));

    /* Fill to capacity: one slot stays empty by construction. */
    {
        uint32_t wr = 0, rd = 0, i;
        uint32_t accepted = 0;

        for (i = 0; i < size + 5; i++) {
            if (mv_ring_free(wr, rd, size) == 0)
                break;
            wr = mv_ring_next(wr, size);
            accepted++;
        }
        CHECK_EQ(accepted, size - 1);
        CHECK_EQ(mv_ring_used(wr, rd, size), size - 1);

        for (i = 0; i < accepted; i++)
            rd = mv_ring_next(rd, size);
        CHECK_EQ(rd, wr);
        CHECK_EQ(mv_ring_used(wr, rd, size), 0);
    }
}
