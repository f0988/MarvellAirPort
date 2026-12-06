/*
 * MarvellAirPort - link-state mirror for the 88W8897.
 *
 * The interface object is NOT ours.  It is the one the 802.11 family itself
 * creates in IO80211Controller::createInterface(); this class only keeps a
 * borrowed pointer to it and drives its public API.
 *
 * Why not subclass IO80211Interface any more: a subclass leaves the parent
 * metaclass data symbol (__ZN16IO80211Interface10gMetaClassE) undefined in our
 * binary, and every kext in the collection has to bind its data symbols up
 * front.  On macOS 15.8.3 that symbol is not in the boot kernel collection and
 * not in IO80211Family.kext, so kmutil refuses the kext with
 *
 *   Cannot find symbol for metaclass pointed to by
 *   '__ZN23MarvellAirPortInterface10superClassE'.  Expected symbol
 *   '__ZN16IO80211Interface10gMetaClassE' to be defined in another kext
 *
 * Calling methods on an interface the family already owns needs no such
 * symbol: virtual calls go through the object's own vtable, and the class is
 * declared in the vendored headers.
 *
 * What this class owns: the current-network mirror (SSID/BSSID/channel/RSSI/
 * rates) that the ioctl handlers answer from, and the link-state publication.
 * What it does not own: the ifnet, the packet queues, the BPF taps -- all of
 * that stays with the family's interface object.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MARVELL_AIRPORT_LINK_HPP
#define MARVELL_MARVELL_AIRPORT_LINK_HPP

/*
 * The vendored apple80211 headers refuse to compile without a target.
 * scripts/build-kext.sh passes -D__IO80211_TARGET=__MAC_12_0; this fallback
 * only keeps a hand-run compiler honest.  See README.md for why it must match
 * the deployment target exactly (it selects the layout of apple80211_scan_result
 * and of the interface class's vtable).
 */
#ifndef __IO80211_TARGET
#define __IO80211_TARGET __MAC_12_0
#endif

#include <IOKit/network/IOEthernetInterface.h>
#include <stddef.h>

/*
 * IO80211Interface.h is not self-contained: it uses IO80211LinkState and
 * ether_addr and returns IO80211FlowQueue without declaring any of them.  In
 * Apple's family those come from the controller header, so include it first.
 */
#include "Airport/IO80211Controller.h"
#include "Airport/IO80211Interface.h"

/* Widest rate table the stack accepts (APPLE80211_MAX_RATES). */
#define MV_IF_MAX_RATES 15

class MarvellAirPortLink {
public:
    /* Clears the mirror.  Safe to call before attach(). */
    void init(void);

    /* Borrows the family's interface; pass NULL to detach. */
    void attach(IO80211Interface *netif);
    IO80211Interface *netif(void) const { return fNetIf; }
    bool hasInterface(void) const { return fNetIf != NULL; }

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
     *
     * These only update the mirror: the interface's own SSID/BSSID/channel
     * properties are the family's private state, and there is no public setter
     * for them.  The values the system reads come from the controller's ioctl
     * handlers, which answer from this mirror.
     */
    void updateSSID(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid);
    void clearNetwork(void);
    void setCurrentChannel(uint8_t channel, uint32_t flags);
    void setCurrentRssi(int32_t rssi, int linkQuality);
    bool setCurrentRates(const uint32_t *rates500kbps, size_t count);

    /*
     * Publishes the link state through the interface's setLinkState().  `up`
     * is the only way the link is ever reported up; there is no other path
     * that can pretend the interface is associated.
     *
     * Only virtual members of the interface are ever called: see the warning
     * in the .cpp about non-virtual ones importing symbols.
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
    IO80211Interface *fNetIf; /* borrowed, never released */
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

#endif /* MARVELL_MARVELL_AIRPORT_LINK_HPP */