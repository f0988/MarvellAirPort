/*
 * MarvellAirPort - firmware bring-up sequence.
 *
 * Runs the part of mwifiex_sta_init_cmd() (sta_cmd.c:2356-2470) that can be
 * expressed without adapter context: publish the host descriptor rings,
 * initialise the firmware interface, read the hardware specification, set the
 * TX buffer size, apply the power-save policy and finally switch the MAC on.
 *
 * The order is not cosmetic.  mwifiex sends PCIE_DESC_DETAILS before
 * FUNC_INIT because the firmware needs ring addresses before it can
 * acknowledge anything, and MAC_CONTROL is documented as "this must be the
 * last command to initialize firmware" (sta_cmd.c:2350-2355).  Both facts are
 * encoded in the step table below and asserted by the tests.
 *
 * Everything before this sequence is the PCIe layer: reset, firmware
 * download (mv_fwdl.h), the readiness handshake and enabling the host
 * interrupt mask.  Everything after it is radio work (scan, associate).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MV_BRINGUP_H
#define MARVELL_MV_BRINGUP_H

#include "marvell/mv_cmd.h"
#include "marvell/mv_dev.h"

/* Step identifiers, in execution order.  `steps_done` in the result counts
 * how many of these completed, so a failure at step N leaves steps_done ==
 * N - 1 and the caller can name the step from the enum. */
typedef enum mv_bringup_step {
    MV_BRINGUP_STEP_DESC_DETAILS = 1,
    MV_BRINGUP_STEP_FUNC_INIT    = 2,
    MV_BRINGUP_STEP_HW_SPEC      = 3,
    MV_BRINGUP_STEP_TX_BUFF      = 4,
    MV_BRINGUP_STEP_PS_MODE      = 5,
    MV_BRINGUP_STEP_MAC_CONTROL  = 6
} mv_bringup_step_t;

typedef struct mv_bringup_cfg {
    /* Host rings, already allocated and mapped by the caller. */
    mv_pcie_desc_t rings;

    /* Bytes of TX buffering the host provides.  mwifiex derives this from
     * the TX buffer pool (adapter->tx_buf_size); a caller that allocated
     * n TX buffers of size s passes n * s.  Zero means "do not send the
     * command", which is only useful in tests. */
    uint16_t tx_buf_size;

    /* Station power save.  Off by default: enabling it makes the firmware
     * sleep between beacons and requires the sleep-confirm path, which this
     * driver does not implement yet, so the default keeps the link awake. */
    int enable_sta_ps;
} mv_bringup_cfg_t;

typedef struct mv_bringup_result {
    mv_hw_spec_t hw_spec;    /* decoded GET_HW_SPEC response */
    uint16_t tx_buf_size;    /* value actually sent */
    uint16_t ps_action;      /* EN_AUTO_PS or DIS_AUTO_PS */
    uint8_t steps_done;      /* count of completed steps, 0..6 */
} mv_bringup_result_t;

/*
 * Runs the sequence against an initialised device.  Stops at the first
 * failing command and returns its status, so the caller can distinguish a
 * dead transport (MV_ETIMEDOUT), a firmware rejection (MV_EIO) and a
 * protocol mismatch (MV_EBADMSG).  `out` may be NULL.
 *
 * A NULL device or config, or a config whose ring counts are zero, returns
 * MV_EINVAL before any command is sent.
 */
mv_status_t mv_bringup(mv_dev_t *dev, const mv_bringup_cfg_t *cfg,
                       mv_bringup_result_t *out);

/* Human readable step name, for logs and test failures. */
const char *mv_bringup_step_name(mv_bringup_step_t step);

#endif /* MARVELL_MV_BRINGUP_H */
