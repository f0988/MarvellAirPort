/*
 * MarvellAirPort - IO80211Interface subclass for the 88W8897.
 *
 * The interface object is what the 802.11 framework and the rest of the
 * system see.  It owns the "current network" state (SSID/BSSID/channel/
 * RSSI/link) so there is exactly one copy of it in the driver, and it is the
 * single entry point the RX path uses to hand a frame to the stack.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MARVELL_AIRPORT_INTERFACE_HPP
#define MARVELL_MARVELL_AIRPORT_INTERFACE_HPP

/*
 * The vendored apple80211 headers refuse to compile without a target.
 * Sequoia is macOS 15.  See README.md for why this must match the deployment
 * target exactly (it selects the layout of apple80211_scan_result etc.).
 */
#ifndef __IO80211_TARGET
#define __IO80211_TARGET __MAC_15_0
#endif

#include <IOKit/network/IOEthernetInterface.h>

/*
 * IO80211Interface.h is not self-contained: it uses IO80211LinkState and
 * ether_addr and returns IO80211FlowQueue without declaring any of them.  In
 * Apple's family those come from the controller header, so include it first.
 */
#include "Airport/IO80211Controller.h"
#include "Airport/IO80211Interface.h"

/* Widest rate table the stack accepts (APPLE80211_MAX_RATES). */
#define MV_IF_MAX_RATES 15

/*
 * PRIVATE: IO80211Interface, IOEthernetInterface, IONetworkInterface,
 * IO80211LinkState (apple80211_var.h).  Every override below is declared in
 * the vendored headers; nothing here is guessed.
 */
class MarvellAirPortInterface : public IO80211Interface {
    OSDeclareDefaultStructors(MarvellAirPortInterface)

public:
    bool init(IONetworkController *controller) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;

    /* Control path: the controller sends frames to the NIC through here. */
    UInt32 outputPacket(mbuf_t m, void *param) APPLE_KEXT_OVERRIDE;

    /* Data path: the controller delivers received frames through here. */
    UInt32 inputPacket(mbuf_t packet, UInt32 length = 0,
                       IOOptionBits options = 0,
                       void *param = 0) APPLE_KEXT_OVERRIDE;

    /* --- controller-facing helpers ------------------------------------ */

    /*
     * RX injection entry point.  Takes ownership of `packet` on success and
     * on failure (it is consumed either way; the caller must not free it).
     * Returns kIOReturnSuccess when the frame was accepted by the stack.
     */
    IOReturn injectRxPacket(mbuf_t packet, UInt32 length);

    /*
     * Current-network state.  updateSSID()/setCurrentChannel() are called by the
     * controller when association succeeds and again when the link comes back
     * after a roam; clearNetwork() when the link is lost or the interface is
     * disabled.  None of them talks to the firmware.
     */
    void updateSSID(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid);
    void clearNetwork(void);
    void setCurrentChannel(uint8_t channel, uint32_t flags);
    void setCurrentRssi(int32_t rssi, int linkQuality);
    bool setCurrentRates(const uint32_t *rates500kbps, size_t count);

    /*
     * Publishes the link state to the framework and refreshes the derived
     * properties (SSID/BSSID/channel/link status).  `up` is the only way the
     * link is ever reported up; there is no other path that can pretend the
     * interface is associated.
     */
    bool publishLink(bool up);
    bool linkIsUp(void) const { return fLinkUp; }

    uint8_t currentSSIDLength(void) const { return fSSIDLength; }
    const uint8_t *currentSSID(void) const { return fSSID; }
    const uint8_t *currentBSSID(void) const { return fBSSID; }
    bool hasBSSID(void) const { return fHasBSSID; }
    uint8_t currentChannelNumber(void) const { return fChannel; }
    uint32_t currentChannelFlags(void) const { return fChannelFlags; }
    int32_t currentRssi(void) const { return fRssi; }
    size_t currentRateCount(void) const { return fRateCount; }
    const uint32_t *currentRates(void) const { return fRates; }

private:
    uint8_t fSSID[APPLE80211_MAX_SSID_LEN];
    uint8_t fSSIDLength;
    uint8_t fBSSID[APPLE80211_ADDR_LEN];
    bool fHasBSSID;
    uint8_t fChannel;
    uint32_t fChannelFlags;
    int32_t fRssi;
    int fLinkQuality;
    uint32_t fRates[MV_IF_MAX_RATES];
    size_t fRateCount;
    bool fLinkUp;
};

#endif /* MARVELL_MARVELL_AIRPORT_INTERFACE_HPP */
