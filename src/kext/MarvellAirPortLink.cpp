/*
 * MarvellAirPort - link-state mirror for the 88W8897.
 *
 * See MarvellAirPortLink.hpp for why this is not an IO80211Interface subclass.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "MarvellAirPortLink.hpp"

#include <IOKit/IOLib.h>
#include <string.h>

/* mbuf_freem(): the frame is ours when no interface is there to take it. */
#include <sys/kpi_mbuf.h>

extern "C" {
#include "marvell/mv_log.h"
}

void MarvellAirPortLink::init(void)
{
    fNetIf = NULL;
    fSSIDLength = 0;
    memset(fSSID, 0, sizeof(fSSID));
    memset(fBSSID, 0, sizeof(fBSSID));
    fHasBSSID = false;
    fChannel = 0;
    fChannelFlags = 0;
    fRssi = 0;
    fLinkQuality = 0;
    memset(fRates, 0, sizeof(fRates));
    fRateCount = 0;
    fLinkUp = false;
}

void MarvellAirPortLink::attach(IO80211Interface *netif)
{
    if (fNetIf != NULL && netif != NULL && fNetIf != netif) {
        MV_LOGW("if: replacing the interface with a different one");
    }
    fNetIf = netif;
}

/*
 * The controller calls this from the RX drain (drainRx() -> deliverRxFrame()),
 * which runs on the work loop after the ring has handed it a frame and before
 * it releases the ring buffer.  EAPOL frames never arrive here: they are
 * diverted to the WPA state machine first.
 *
 * IO80211Interface::inputPacket() takes ownership of the mbuf whether or not
 * the stack keeps it, so the only honest return is "consumed".  The family
 * does not document a failure value, and inventing one here would make a
 * dropped frame look retryable.
 */
IOReturn MarvellAirPortLink::injectRxPacket(mbuf_t packet, UInt32 length)
{
    if (packet == NULL) {
        return kIOReturnBadArgument;
    }
    if (fNetIf == NULL) {
        /* Nowhere to deliver: the frame is still ours, so free it here. */
        if (length > 0) {
            MV_LOGW("if: dropping a %u-byte frame with no interface",
                    (unsigned)length);
        }
        mbuf_freem(packet);
        return kIOReturnNotReady;
    }
    (void)fNetIf->inputPacket(packet, length, 0, NULL);
    return kIOReturnSuccess;
}

void MarvellAirPortLink::updateSSID(const uint8_t *ssid, uint8_t ssidLen,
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
}

void MarvellAirPortLink::clearNetwork(void)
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

void MarvellAirPortLink::setCurrentChannel(uint8_t channel, uint32_t flags)
{
    fChannel = channel;
    fChannelFlags = flags;
}

void MarvellAirPortLink::setCurrentRssi(int32_t rssi, int linkQuality)
{
    fRssi = rssi;
    if (linkQuality < 0) {
        linkQuality = 0;
    }
    if (linkQuality > 100) {
        linkQuality = 100;
    }
    fLinkQuality = linkQuality;
    if (fNetIf != NULL) {
        /* PRIVATE: IO80211Interface::setLinkQualityMetric(int) */
        (void)fNetIf->setLinkQualityMetric(fLinkQuality);
    }
}

bool MarvellAirPortLink::setCurrentRates(const uint32_t *rates500kbps,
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
 * PRIVATE: IO80211Interface::setLinkState(IO80211LinkState, unsigned int)
 *
 * Only *virtual* members of IO80211Interface are called here on purpose: a
 * virtual call goes through the object's vtable and imports no symbol, while
 * updateLinkStatus()/updateLinkSpeed()/update*Property() are non-virtual and
 * would add undefined IO80211Interface member symbols to the binary.  Keeping
 * the binary free of that class's symbols is what lets it load on 15.8.3 (see
 * MarvellAirPortLink.hpp).
 *
 * The second argument of setLinkState() is not documented by the vendored
 * header.  Every open-source driver that publishes this state passes 0, so we
 * do the same; docs/PHASE-07-IO80211.md records this as unverified.
 */
bool MarvellAirPortLink::publishLink(bool up)
{
    fLinkUp = up;

    if (fNetIf == NULL) {
        /*
         * Before the interface exists there is nobody to tell: the state is
         * still mirrored, so the first publishLink() after attach() reports
         * the truth.
         */
        MV_LOGD("if: link %s mirrored, no interface yet", up ? "up" : "down");
        return true;
    }

    IO80211LinkState state =
        up ? kIO80211NetworkLinkUp : kIO80211NetworkLinkDown;

    bool ok = fNetIf->setLinkState(state, 0);
    if (!ok) {
        MV_LOGE("if: setLinkState(%s) failed", up ? "up" : "down");
    }
    return ok;
}
