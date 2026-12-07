/*
 * MarvellAirPort - the IO80211Controller subclass for the Marvell 88W8897.
 *
 * Layering (docs/ARCHITECTURE.md): this file and its .cpp are the only place
 * where the portable core (src/core) meets IOKit.  Everything the core does
 * -- command framing, firmware download, descriptor rings, the data path, the
 * scan parser, the station state machine including the WPA2 handshake -- is
 * IOKit-free and lives behind the mv_hw_ops / mv_dev / mv_station_ops vtables.
 * This class owns the PCI device, the DMA allocations, the work loop, the
 * interrupt, the tick timer and the ioctl surface the 802.11 framework calls
 * into, and it sequences the core's entry points:
 *
 *      mv_fw_download / mv_fw_wait_ready     (mv_fwdl.h)
 *      mv_tx_ring_init / mv_rx_ring_init      (mv_data.h)
 *      mv_evt_ring_init                       (mv_evt.h)
 *      mv_bringup                             (mv_bringup.h)  <- MAC_CONTROL
 *      mv_tx_send_frame, mv_rx_next           (mv_data.h)
 *      mv_evt_ring_next                       (mv_evt.h)
 *      mv_station_*                           (mv_station.h)  <- connect,
 *                                              scan_done, assoc_result,
 *                                              rx_eapol, tick, link_lost
 *
 * The connection logic deliberately lives in mv_station.c and not here: that
 * module is the tested definition of the sequence (35 cases in
 * tests/test_station.c) and this file only supplies its side effects.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MARVELL_MARVELL_AIRPORT_HPP
#define MARVELL_MARVELL_AIRPORT_HPP

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/pci/IOPCIDevice.h>

#include <Airport/IO80211Controller.h>

#include "MarvellAirPortLink.hpp"
#include "mv_pci_hw.hpp"

extern "C" {
#include "marvell/mv_assoc.h"
#include "marvell/mv_bringup.h"
#include "marvell/mv_cmd.h"
#include "marvell/mv_data.h"
#include "marvell/mv_dev.h"
#include "marvell/mv_evt.h"
#include "marvell/mv_fwdl.h"
#include "marvell/mv_log.h"
#include "marvell/mv_pcie.h"
#include "marvell/mv_scan.h"
#include "marvell/mv_station.h"
}

/*
 * XNU defines this as an empty macro in the open-source headers; the macOS
 * SDK may define it as a real attribute.  Do not redefine it if it exists.
 */
#ifndef APPLE_KEXT_OVERRIDE
#define APPLE_KEXT_OVERRIDE
#endif

/*
 * The 8897 register file lives in BAR2 (see mv_pci_hw.cpp).
 */
#define MV_BAR_REGISTERS 2

/*
 * DMA sizes for the command and response buffers.  mv_dev_init() only needs
 * MV_INTF_HDR_LEN + MV_CMD_HDR_LEN bytes, and mv_dev_send() refuses bodies
 * larger than MV_MLAN_MAX_CMD - MV_CMD_HDR_LEN, so one host page each is
 * plenty and keeps both buffers independently aligned.
 */
#define MV_CMD_BUFFER_SIZE 4096
#define MV_RSP_BUFFER_SIZE 4096

/*
 * One slot for the frame being handed to mv_tx_send_frame().  mv_tx_send_frame()
 * copies the whole Ethernet frame in one go, while an mbuf can be a chain of
 * segments, so the segments are linearised here first.  This is real DMA
 * memory rather than a kernel stack buffer because 4096 bytes of stack in the
 * network output path is not acceptable.
 */
#define MV_TX_STAGING_SIZE MV_TX_BUF_SIZE

/*
 * The host sleep cookie is a small DMA buffer whose address the firmware keeps
 * and writes to when the host must be woken (mv_pcie_desc_t.sleep_cookie_addr).
 * The driver does not implement host sleep yet, so nothing reads it; it is
 * allocated because PCIE_DESC_DETAILS has a field for it and the firmware is
 * entitled to write to whatever address it was given.
 */
#define MV_SLEEP_COOKIE_SIZE 64

/* Number of scan results kept between SCAN_REQ and SCAN_RESULT. */
#define MV_MAX_SCAN_RESULTS 64

/* Largest passphrase the WPA2 PMK derivation accepts (8..63 octets). */
#define MV_MAX_PASSPHRASE_LEN 63

/* The EtherType of a 802.1X EAPOL frame (IEEE 802.1X-2010). */
#define MV_ETHERTYPE_EAPOL 0x888eu
#define MV_ETHERNET_HDR_LEN 14u

/*
 * Period of the tick that drives mv_station_tick().  The station's own timers
 * are seconds (mv_station.h), so 250 ms bounds the worst-case lateness of a
 * scan/association/handshake timeout or of a backoff retry without making an
 * idle tick expensive: mv_station_tick() is a comparison against a deadline
 * unless something is actually due.
 */
#define MV_STATION_TICK_MS 250u

/*
 * One cached scan result.  The IEs are copied because mv_scan_parse_response()
 * hands back pointers into the command response buffer, which is reused by the
 * next command.
 */
struct mv_scan_entry {
    uint8_t bssid[6];
    uint8_t ssid[APPLE80211_MAX_SSID_LEN];
    uint8_t ssid_len;
    int16_t rssi;
    uint8_t channel;
    uint8_t band;
    uint16_t beacon_period;
    uint16_t cap_info;
    uint16_t ie_len;
    /*
     * The IBSS capability bit of the beacon, kept because the station's
     * selector refuses IBSS networks and needs the real value to do it
     * (mv_scan_parse_response() sets mv_bss_t::bss_type from the same bit).
     */
    bool ibss;
    uint8_t ie[256];
};

/*
 * PRIVATE: IO80211Controller (include/Airport/IO80211Controller.h),
 *          IO80211Interface, IO80211LinkState,
 *          apple80211_* data structures (apple80211_ioctl.h/_var.h).
 */
class MarvellAirPort : public IO80211Controller {
    OSDeclareDefaultStructors(MarvellAirPort)

public:
    /* --- IOService ---------------------------------------------------- */
    bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;

    /*
     * PRIVATE: IOService::probe(IOService *, SInt32 *)
     *
     * IOService::probe() returns the service to probe, not a bool: NULL means
     * this driver declined the provider, anything else is the match the kernel
     * goes on to start.  Declaring bool here is a compile error against the
     * modern SDK ("virtual function 'probe' has a different return type").
     *
     * Only overridden to log.  "Loaded but no IORegistry instance" has three
     * very different causes (personality never matched, probe declined, or
     * start() failed before its first log), and without a line from probe()
     * they are indistinguishable: init() and start() log, but a candidate
     * that never matches never reaches either.
     */
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

    /* PRIVATE: IOService::setPowerState(unsigned long, IOService *) */
    IOReturn setPowerState(unsigned long powerStateOrdinal,
                           IOService *device) APPLE_KEXT_OVERRIDE;

    /*
     * PRIVATE: IOService::registerWithPolicyMaker(IOService *)
     *
     * This driver does not call PMinit()/registerPowerDriver(), so there is no
     * policy maker to register with.  Declared here because the integration
     * brief requires it; if IOService does not declare it, this is simply an
     * unused private method and the build tells us so (README.md,
     * "unverified symbols").
     */
    IOReturn registerWithPolicyMaker(IOService *policyMaker);

    /* --- IO80211Controller -------------------------------------------- */
    bool createWorkLoop(void) APPLE_KEXT_OVERRIDE;
    IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE;

    IONetworkInterface *createInterface(void) APPLE_KEXT_OVERRIDE;
    bool configureInterface(IONetworkInterface *interface) APPLE_KEXT_OVERRIDE;
    bool attachInterface(IONetworkInterface **interface,
                         bool attach = true) APPLE_KEXT_OVERRIDE;
    void detachInterface(IONetworkInterface *interface,
                         bool sync = false) APPLE_KEXT_OVERRIDE;
    void dataLinkLayerAttachComplete(IO80211Interface *interface) APPLE_KEXT_OVERRIDE;

    IOReturn getHardwareAddress(IOEthernetAddress *address) APPLE_KEXT_OVERRIDE;
    IOReturn enable(IONetworkInterface *interface) APPLE_KEXT_OVERRIDE;
    IOReturn disable(IONetworkInterface *interface) APPLE_KEXT_OVERRIDE;
    UInt32 outputPacket(mbuf_t packet, void *param) APPLE_KEXT_OVERRIDE;

    SInt32 apple80211Request(unsigned int request, int type,
                             IO80211Interface *interface,
                             void *data) APPLE_KEXT_OVERRIDE;

    SInt32 stopDMA(void) APPLE_KEXT_OVERRIDE;
    UInt32 hardwareOutputQueueDepth(IO80211Interface *interface) APPLE_KEXT_OVERRIDE;
    SInt32 performCountryCodeOperation(IO80211Interface *interface,
                                       IO80211CountryCodeOp op) APPLE_KEXT_OVERRIDE;
    SInt32 enableFeature(IO80211FeatureCode feature, void *data) APPLE_KEXT_OVERRIDE;
    bool useAppleRSNSupplicant(IO80211Interface *interface) APPLE_KEXT_OVERRIDE;
    bool requiresExplicitMBufRelease(void) APPLE_KEXT_OVERRIDE;

    /*
     * --- vtable padding for 15.x --------------------------------------
     *
     * kmutil compares our vtable with the running superclass's and rejects a
     * shorter one (15.8.3, after the IO80211Interface metadata problem was
     * fixed):
     *
     *   Malformed vtable.  Super class '__ZTV17IO80211Controller' has 463
     *   entries vs subclass '__ZTV14MarvellAirPort' with 457 entries
     *
     * Why a subclass compiled from our header is short by six entries:
     * IO80211Controller.h ends its virtual list with sixteen
     * OSMetaClassDeclareReservedUnused() slots.  That macro declares nothing,
     * so it adds nothing to the vtable the subclass is compiled with -- it only
     * reserves the *positions* for the class's vendor.  A class built today
     * therefore has as many entries as Apple has since consumed reserved
     * slots, and 15.8.3 has consumed six.
     *
     * Those slots sit at the very end of the superclass vtable (they are its
     * last declaration before the data filler), so appending virtuals here puts
     * them at the same indices, in order.  That is all kmutil's length check
     * needs, and it is why the count below must stay in step with the number
     * the loader prints.
     *
     * The entries are NOT unreachable, whatever their names: the framework
     * dispatches through the index, so if it calls one of its six new methods
     * on this object, the body below runs instead.  We cannot know those
     * signatures, so each one returns zero -- the neutral value for a bool
     * (false), a pointer (NULL) and an integer result (0) alike -- instead of
     * leaving the return register holding whatever the previous call left
     * there.  Naming them mvVtablePad* keeps them out of the way: nothing in
     * this driver calls them.
     *
     * If a later build reports a bigger superclass table, raise the count here
     * -- the loader prints both numbers, and the delta is the number to add.
     */
    virtual unsigned long mvVtablePad0(void);
    virtual unsigned long mvVtablePad1(void);
    virtual unsigned long mvVtablePad2(void);
    virtual unsigned long mvVtablePad3(void);
    virtual unsigned long mvVtablePad4(void);
    virtual unsigned long mvVtablePad5(void);

private:
    /* --- bring-up stages, in order ------------------------------------ */
    bool openProvider(void);
    bool createGateAndInterrupt(void);
    bool allocateDma(void);
    bool downloadFirmware(void);
    bool enableFirmwareInterrupts(void);
    bool initRings(void);
    bool mlanBringup(void);
    void shutdownRings(void);

    void teardown(void);
    void freeDma(void);

    /* --- command transport -------------------------------------------- */
    mv_status_t sendCommand(uint16_t command, const void *body,
                            uint16_t bodyLength, void *response,
                            uint32_t responseCapacity, uint32_t *responseLength);
    mv_status_t submitBuilt(const uint8_t *built, int builtLength,
                            void *response, uint32_t responseCapacity,
                            uint32_t *responseLength);

    static IOReturn gateNoopAction(OSObject *owner, void *arg0, void *arg1,
                                   void *arg2, void *arg3);
    static IOReturn gateSendAction(OSObject *owner, void *arg0, void *arg1,
                                   void *arg2, void *arg3);
    static IOReturn gateOutputAction(OSObject *owner, void *arg0, void *arg1,
                                     void *arg2, void *arg3);
    static void interruptAction(OSObject *owner, IOInterruptEventSource *source,
                                int count);
    /* PRIVATE: IOTimerEventSource::Action (IOKit/IOTimerEventSource.h) */
    static void timerAction(OSObject *owner, IOTimerEventSource *timer);
    void handleInterrupt(void);

    /* --- data path ---------------------------------------------------- */
    void drainRx(void);
    void drainTxComplete(void);
    void drainEvents(void);
    void handleEvent(const mv_evt_t &event);
    bool deliverRxFrame(const uint8_t *frame, size_t length);
    void countRxDrop(const char *reason);
    bool transmitEapol(const uint8_t *frame, size_t length);

    /* --- station glue (mv_station_ops_t) ------------------------------ */
    bool initStation(void);
    uint32_t stationNowMs(void) const;
    void buildStationScanList(void);
    static mv_status_t stationScan(void *context, const uint8_t *ssid,
                                   uint8_t ssidLength);
    static mv_status_t stationAssociate(void *context, const mv_bss_t *bss,
                                        const mv_assoc_params_t *params);
    static mv_status_t stationSendEapol(void *context, const uint8_t *frame,
                                        size_t length);
    static mv_status_t stationInstallPtk(void *context, const uint8_t peer[6],
                                         const uint8_t *key, uint8_t keyLength,
                                         const uint8_t pn[8]);
    static mv_status_t stationInstallGtk(void *context, uint8_t keyIndex,
                                         const uint8_t *key, uint8_t keyLength,
                                         const uint8_t pn[8]);
    static mv_status_t stationSetLink(void *context, bool up,
                                      mv_station_reason_t reason);
    static mv_status_t stationDisconnect(void *context,
                                         mv_station_reason_t reason);
    static uint32_t stationNow(void *context);
    static void stationRandom(void *context, uint8_t *out, size_t length);

    /* --- association -------------------------------------------------- */
    IOReturn handleAssociate(void *data);
    IOReturn handleDisassociate(void *data);
    /*
     * The firmware told us the link is gone.  Hands the event to the station
     * machine, which schedules the reconnect and owns the backoff.
     */
    void stationLinkLost(mv_station_reason_t reason);
    int sendAssociateCommand(const mv_assoc_params_t *params, uint16_t *status,
                             uint16_t *aid);
    bool sendDeauthenticate(uint16_t reason);
    bool publishLinkUp(void);
    void publishLinkDown(void);
    void clearAssocState(void);
    void mirrorAssocParams(const mv_assoc_params_t *params);

    /* --- apple80211 get/set handlers ---------------------------------- */
    IOReturn getPower(void *data);
    IOReturn setPower(void *data);
    IOReturn getState(void *data);
    IOReturn getSSID(void *data);
    IOReturn getBSSID(void *data);
    IOReturn getChannel(void *data);
    IOReturn getRSSI(void *data);
    IOReturn getCurrentNetwork(void *data);
    IOReturn getCardCapabilities(void *data);
    IOReturn getSupportedChannels(void *data);
    IOReturn getCountryCode(void *data);
    IOReturn setCountryCode(void *data);
    IOReturn getRSNIe(void *data);
    IOReturn setRSNIe(void *data);
    IOReturn setCipherKey(void *data);
    IOReturn getDriverVersion(void *data);
    IOReturn getHardwareVersion(void *data);

    /* --- scan --------------------------------------------------------- */
    IOReturn handleScanRequest(void *data);
    IOReturn handleScanResult(void *data);
    bool scanChannels(const uint8_t *channels, uint32_t count,
                      const uint8_t *ssid, uint8_t ssidLength);
    bool scanChannelBatch(const mv_scan_chan_t *channels, uint32_t count,
                          const uint8_t *ssid, uint8_t ssidLength);
    void storeScanResponse(const uint8_t *response, uint32_t responseLength);
    void fillScanResult(apple80211_scan_result *result,
                        const mv_scan_entry &entry);
    static void fillResultRates(apple80211_scan_result *result,
                                const uint8_t *ie, uint16_t ieLength);

    void logUnsupported(const char *what, unsigned int request, int type);
    SInt32 rejectSet(unsigned int request, int type);
    static const char *requestName(int type);

    /* --- the tested connection machine -------------------------------- */
    static const mv_station_ops_t sStationOps;
    mv_station_t fStation;
    bool fStationReady;

    /*
     * The station's scan list.  `ie` points into fScanResults[] (copied there
     * by storeScanResponse), so the entries stay valid until the next scan --
     * which is exactly how long mv_station_scan_done() needs them.
     */
    mv_bss_t fStationBss[MV_SCAN_MAX_AP];
    size_t fStationBssCount;

    /* Outcome of the ASSOCIATE command, delivered to mv_station_assoc_result()
     * immediately after mv_station_scan_done() returns: the command is
     * synchronous, but the machine is not reentrant, so the result may only be
     * handed back once the op has returned. */
    uint16_t fAssocStatus;
    uint16_t fAssocAid;
    bool fAssocPending;

    /* --- members ------------------------------------------------------ */

    IOPCIDevice *fProvider;             /* borrowed from IOService::attach */
    MVPCIHardware *fHardware;           /* owned */
    IOCommandGate *fGate;               /* owned, added to fWorkLoop */
    IOInterruptEventSource *fInterrupt; /* owned, added to fWorkLoop */
    IOTimerEventSource *fTimer;         /* owned, added to fWorkLoop */
    IOWorkLoop *fWorkLoop;              /* created in createWorkLoop(), kept for life */
    bool fWorkLoopOwned;                /* true if we allocated it with new and must release */
    /*
     * The interface object belongs to the 802.11 family: it is created by
     * IO80211Controller::createInterface() and only borrowed here, so that we
     * never import a metaclass symbol for a class the running kernel may not
     * export.  fLink mirrors the current network and drives the link state.
     */
    IO80211Interface *fInterface; /* borrowed, cleared in detach */
    MarvellAirPortLink fLink;

    bool fProviderOpen;
    bool fTransportUp;      /* mv_dev_init() succeeded */
    bool fHwReady;          /* mv_bringup() completed */
    bool fRingsProgrammed;  /* TX/RX/event rings initialised */
    bool fRadioOn;          /* mv_bringup() sent MAC_CONTROL successfully */
    bool fDataPathEnabled;  /* enable() ran: TX accepted, RX delivered */
    bool fDmaFreed;
    bool fDataLinkUp;       /* dataLinkLayerAttachComplete() has run */
    bool fTxDropWarned;
    bool fRxDropWarned;

    /*
     * True while this thread is executing one of our actions on the work loop
     * (the interrupt delegate, a command-gate action or the tick timer).
     * sendCommand() must then call mv_dev_send() directly: IOCommandGate::
     * runAction() from the work loop thread would wait for a gate this thread
     * is already inside.  This matters twice over now: the station installs
     * keys and turns the link up from the RX path, and it re-scans from the
     * tick timer.
     */
    bool fInContext;
    mv_dev_t fDev;
    mv_hw_spec_t fHwSpec;
    bool fHaveHwSpec;

    mv_dma_block fCmdBuffer;
    mv_dma_block fRspBuffer;
    mv_dma_block fTxStaging;
    mv_dma_block fSleepCookie;

    /* Ring storage and the core's ring state.  Each ring is one physically
     * contiguous allocation because the firmware is given a single base
     * address per ring (mv_pcie_desc_t). */
    mv_dma_block fTxDescRing;
    mv_dma_block fRxDescRing;
    mv_dma_block fEvtDescRing;
    mv_dma_block fTxBuffers;
    mv_dma_block fRxBuffers;
    mv_dma_block fEvtBuffers;

    mv_tx_ring_t fTxRing;
    mv_rx_ring_t fRxRing;
    mv_evt_ring_t fEvtRing;
    bool fTxRingReady;
    bool fRxRingReady;
    bool fEvtRingReady;

    /* WPA2-PSK passphrase, handed to mv_station_connect() which derives the
     * PMK itself (mv_station.c).  A raw pre-shared key is not accepted: the
     * tested machine's connect() takes a passphrase, see README.md. */
    uint8_t fPassphrase[MV_MAX_PASSPHRASE_LEN];
    uint8_t fPassphraseLength;

    uint8_t fMacAddr[6];
    bool fMacValid;
    char fHwVersion[64];
    uint8_t fCountryCode[3];

    /* Current network, mirrored from the station/interface for the gets. */
    uint8_t fAssocSSID[APPLE80211_MAX_SSID_LEN];
    uint8_t fAssocSSIDLength;
    uint8_t fAssocBSSID[APPLE80211_ADDR_LEN];
    bool fAssocBSSIDValid;
    uint8_t fAssocChannel;
    uint8_t fAssocBand;
    uint32_t fRequestedPower;

    uint8_t fRSNIe[257];
    uint16_t fRSNIeLength;

    mv_scan_entry fScanResults[MV_MAX_SCAN_RESULTS];
    uint32_t fScanCount;
    /* See scanChannels(): set while a channel loop owns fScanRsp. */
    bool fScanBusy;
    uint32_t fScanCursor;

    /*
     * Scratch for one channel's scan response, and the parser's output.
     * fScanRsp mirrors the size of the registered command-response buffer:
     * the firmware writes every response there, so nothing larger can ever
     * arrive and there is no point in a bigger copy.
     */
    uint8_t fScanRsp[MV_RSP_BUFFER_SIZE];
    mv_bss_t fParsedBss[MV_SCAN_MAX_AP];

    uint32_t fCmdCount;
    uint32_t fCmdErrors;
    uint32_t fTxSent;
    uint32_t fTxDropped;
    uint32_t fRxDelivered;
    uint32_t fRxDropped;
    uint32_t fEvtCount;
    uint32_t fKeysInstalled;
    uint32_t fIrqCount;
    uint32_t fLastEventLogged;
};

#endif /* MARVELL_MARVELL_AIRPORT_HPP */
