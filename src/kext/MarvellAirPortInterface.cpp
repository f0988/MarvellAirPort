/*
 * MarvellAirPort - IO80211Interface subclass for the 88W8897.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "MarvellAirPortInterface.hpp"

#include <IOKit/IOLib.h>
#include <string.h>

extern "C" {
#include "marvell/mv_log.h"
}

OSDefineMetaClassAndStructors(MarvellAirPortInterface, IO80211Interface)

/* PRIVATE: IO80211Interface::init(IONetworkController *) */
bool MarvellAirPortInterface::init(IONetworkController *controller)
{
    if (!IO80211Interface::init(controller)) {
        MV_LOGE("if: super::init failed");
        return false;
    }

    memset(fSSID, 0, sizeof(fSSID));
    fSSIDLength = 0;
    memset(fBSSID, 0, sizeof(fBSSID));
    fHasBSSID = false;
    fChannel = 0;
    fChannelFlags = 0;
    fRssi = 0;
    fLinkQuality = 0;
    memset(fRates, 0, sizeof(fRates));
    fRateCount = 0;
    fLinkUp = false;
    return true;
}

void MarvellAirPortInterface::free(void)
{
    IO80211Interface::free();
}

/*
 * PRIVATE: IO80211Interface::outputPacket(mbuf_t, void *)
 *
 * The default implementation is what hands the frame to the controller's
 * outputPacket(); there is no reason to duplicate that routing here, so this
 * override only defers.  It stays because phase 8 (EAPOL prioritisation, the
 * monitor-mode TX path) needs a hook here, and because it documents that TX
 * decision-making lives in the controller, not in the interface.
 */
UInt32 MarvellAirPortInterface::outputPacket(mbuf_t m, void *param)
{
    return IO80211Interface::outputPacket(m, param);
}

/*
 * PRIVATE: IO80211Interface::inputPacket(mbuf_t, UInt32, IOOptionBits, void *)
 *
 * The base class owns the delivery to the network stack (and any 802.11 -> 802.3
 * decapsulation the family performs), so the driver must not reimplement it.
 * What the RX path hands over is therefore the Ethernet frame exactly as the
 * firmware delivered it, with the firmware's interface header already stripped
 * by src/core/mv_data.c.  Whether the 8897 firmware really delivers an Ethernet
 * frame (and not an 802.11 frame plus a radiotap-like header) is the open
 * question recorded in docs/PHASE-07-IO80211.md ("RX frame form"): if the first
 * frames on hardware are garbage, this is the first thing to check.
 */
UInt32 MarvellAirPortInterface::inputPacket(mbuf_t packet, UInt32 length,
                                            IOOptionBits options, void *param)
{
    return IO80211Interface::inputPacket(packet, length, options, param);
}

IOReturn MarvellAirPortInterface::injectRxPacket(mbuf_t packet, UInt32 length)
{
    if (packet == NULL) {
        return kIOReturnBadArgument;
    }
    /*
     * The controller calls this from the RX drain (drainRx() ->
     * deliverRxFrame()), which runs on the work loop after the ring has handed
     * it a frame and before it releases the ring buffer.  EAPOL frames never
     * arrive here: they are diverted to the WPA state machine first.
     *
     * IO80211Interface::inputPacket() takes ownership of the mbuf whether or
     * not the stack keeps it, so the only honest return is "consumed".  The
     * base class does not document a failure value, and inventing one here
     * would make a dropped frame look retryable.
     */
    (void)inputPacket(packet, length, 0, NULL);
    return kIOReturnSuccess;
}

void MarvellAirPortInterface::updateSSID(const uint8_t *ssid, uint8_t ssidLen,
                                         const uint8_t *bssid)
{
    if (ssidLen > APPLE80211_MAX_SSID_LEN) {
        MV_LOGW("if: SSID length %u truncated to %u", (unsigned)ssidLen,
                (unsigned)APPLE80211_MAX_SSID_LEN);
        ssidLen = APPLE80211_MAX_SSID_LEN;
    }
    if (ssid == NULL && ssidLen != 0) {
        MV_LOGW("if: updateSSID with a NULL body, clearing");
        ssidLen = 0;
    }

    memset(fSSID, 0, sizeof(fSSID));
    if (ssidLen > 0) {
        memcpy(fSSID, ssid, ssidLen);
    }
    fSSIDLength = ssidLen;

    if (bssid != NULL) {
        memcpy(fBSSID, bssid, APPLE80211_ADDR_LEN);
        fHasBSSID = true;
    } else {
        memset(fBSSID, 0, sizeof(fBSSID));
        fHasBSSID = false;
    }

    /* PRIVATE: IO80211Interface::updateSSIDProperty() / updateBSSIDProperty() */
    updateSSIDProperty();
    updateBSSIDProperty();
}

void MarvellAirPortInterface::clearNetwork(void)
{
    memset(fSSID, 0, sizeof(fSSID));
    fSSIDLength = 0;
    memset(fBSSID, 0, sizeof(fBSSID));
    fHasBSSID = false;
    fChannel = 0;
    fChannelFlags = 0;
    fRssi = 0;
    fLinkQuality = 0;
    memset(fRates, 0, sizeof(fRates));
    fRateCount = 0;
}

void MarvellAirPortInterface::setCurrentChannel(uint8_t channel,
                                                uint32_t flags)
{
    fChannel = channel;
    fChannelFlags = flags;
    /* PRIVATE: IO80211Interface::updateChannelProperty() */
    updateChannelProperty();
}

void MarvellAirPortInterface::setCurrentRssi(int32_t rssi, int linkQuality)
{
    fRssi = rssi;
    if (linkQuality < 0) {
        linkQuality = 0;
    }
    if (linkQuality > 100) {
        linkQuality = 100;
    }
    fLinkQuality = linkQuality;
    /* PRIVATE: IO80211Interface::setLinkQualityMetric(int) */
    setLinkQualityMetric(fLinkQuality);
}

bool MarvellAirPortInterface::setCurrentRates(const uint32_t *rates500kbps,
                                              size_t count)
{
    if (rates500kbps == NULL || count == 0) {
        return false;
    }
    if (count > MV_IF_MAX_RATES) {
        MV_LOGW("if: %u rates exceed the %u the stack accepts, truncating",
                (unsigned)count, (unsigned)MV_IF_MAX_RATES);
        count = MV_IF_MAX_RATES;
    }
    memset(fRates, 0, sizeof(fRates));
    memcpy(fRates, rates500kbps, count * sizeof(uint32_t));
    fRateCount = count;
    return true;
}

/*
 * PRIVATE: IO80211Interface::setLinkState(IO80211LinkState, unsigned int),
 *          IO80211Interface::updateLinkStatus(),
 *          IO80211Interface::updateLinkSpeed()
 *
 * The second argument of setLinkState() is not documented by the vendored
 * header.  Every open-source driver that publishes this state passes 0, so we
 * do the same; docs/PHASE-07-IO80211.md records this as unverified.
 */
bool MarvellAirPortInterface::publishLink(bool up)
{
    IO80211LinkState state =
        up ? kIO80211NetworkLinkUp : kIO80211NetworkLinkDown;

    fLinkUp = up;

    bool ok = setLinkState(state, 0);
    if (!ok) {
        MV_LOGE("if: setLinkState(%s) failed", up ? "up" : "down");
    }

    (void)updateLinkStatus();
    if (up) {
        /*
         * updateLinkSpeed() derives the reported rate from state the family
         * keeps itself; a false return here only means "no speed to report",
         * not that the link is down.
         */
        if (!updateLinkSpeed()) {
            MV_LOGW("if: updateLinkSpeed() had nothing to publish");
        }
    }
    return ok;
}
