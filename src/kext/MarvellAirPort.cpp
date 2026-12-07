/*
 * MarvellAirPort - the IO80211Controller subclass for the Marvell 88W8897.
 *
 * Structure of this file, in the order the driver runs:
 *   1. firmware blob symbols and small helpers
 *   2. IOService lifecycle: init/free/start/stop/teardown
 *   3. bring-up stages: provider, gate/interrupt, DMA, firmware, MLAN, rings
 *   4. the command transport and the interrupt handler
 *   5. the IONetworkController surface (interface, MAC, enable/disable, TX)
 *   6. the apple80211 ioctl surface (get/set, scan, associate)
 *   7. the remaining IO80211Controller virtuals
 *
 * Nothing in this file is verified on hardware: there is no macOS host in the
 * build environment.  Every place where the vendored headers leave a question
 * open is marked with a comment that says what the question is, and the same
 * list is in README.md and docs/PHASE-07-IO80211.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "MarvellAirPort.hpp"

#include <IOKit/IOLib.h>
/* OSData: the PCI identity properties are OSData and are read byte-wise
 * (pciIdentityProperty()).  IOKit headers usually pull this in, but the
 * property read is the only thing here that needs the class itself. */
#include <libkern/c++/OSData.h>
#include <IOKit/network/IOOutputQueue.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPowerConnection.h>
#include <stddef.h>
#include <string.h>

/* PRIVATE: mbuf_data/mbuf_len/mbuf_next/mbuf_get/mbuf_copyback/mbuf_freem
 * (KPI, <sys/kpi_mbuf.h>).  The IOKit network headers pull this in as well;
 * including it explicitly keeps the RX/tX mbuf use self-documenting. */
#include <sys/kpi_mbuf.h>

/* PRIVATE: mach_absolute_time() and absolutetime_to_nanoseconds()
 * (<kern/clock.h>, kpi).  The station machine wants milliseconds from a
 * monotonic clock (mv_station_ops_t::now_ms); see stationNowMs(). */
#include <kern/clock.h>

/*
 * PRIVATE: read_random(void *, unsigned int) -- the KXN entropy KPI, declared in
 * <kern/random.h>.
 *
 * That header is not part of the vendored tree (include/ holds no macOS SDK
 * headers at all), so the prototype is written out here rather than guessed at
 * each call site.  This is the kernel CSPRNG and it is the only acceptable
 * source for the SNonce: a predictable nonce would repeat the CCMP keystream
 * under one PTK.  README.md, "Not verified", records that a Mac build must
 * confirm the declaration against the SDK, and that no stub may replace it.
 */
extern "C" void read_random(void *buffer, unsigned int numbytes);

extern "C" {
#include "marvell/mv_bd.h"
}

/* ---------------------------------------------------------------------- */
/* 1. Firmware, versions and small helpers                                */
/* ---------------------------------------------------------------------- */

/*
 * The firmware image is linked in from src/kext/mv_fw_blob.c, which
 * build-kext.sh generates from firmware/pcie8897_uapsta.bin.  The symbols are
 * strong references on purpose: a kext that carries weak references is refused
 * when the kernel collection is built --
 *
 *   KMErrorDomain Code=31 "Has weak references but does not test for them.
 *   Test for weak references with OSKextSymbolIsResolved()."
 *
 * -- because a kernel extension must either resolve its imports at load time or
 * probe them with OSKextSymbolIsResolved(), and kxld cannot tell which is meant
 * from a bare weak_import.  Declaring them weak "so the kext still builds
 * without the blob" therefore produced a bundle that could not load at all;
 * build-kext.sh now generates the blob (or stops) instead.
 */
extern "C" {
extern const uint8_t mv_fw_8897_bin[];
extern const uint32_t mv_fw_8897_bin_len;
}

#define MV_DRIVER_VERSION_STRING "MarvellAirPort 0.7.0"
#define MV_PCI_DEVICE_8897 0x2b38

/*
 * Log sink for the portable core.  mv_log.h defaults to a no-op sink, so
 * without this call every MV_LOG* from src/core would disappear.
 */
static void marvellLogSink(void *ctx, mv_log_level_t level, const char *message)
{
    (void)ctx;
    static const char *prefix = "MarvellAirPort: ";
    switch (level) {
    case MV_LOG_ERROR:
        IOLog("%sE %s\n", prefix, message);
        break;
    case MV_LOG_WARN:
        IOLog("%sW %s\n", prefix, message);
        break;
    case MV_LOG_INFO:
        IOLog("%sI %s\n", prefix, message);
        break;
    default:
        IOLog("%sD %s\n", prefix, message);
        break;
    }
}

/* Returns the linked firmware image, or NULL for an empty generated blob. */
static const uint8_t *firmwareImage(size_t *length)
{
    if (mv_fw_8897_bin_len == 0) {
        return NULL;
    }
    *length = (size_t)mv_fw_8897_bin_len;
    return mv_fw_8897_bin;
}

/*
 * 读 IORegistry 里的 PCI 身份属性（vendor-id / device-id / revision-id）。
 *
 * 这才是 personality 匹配时用的那份身份证：IOPCIBridge::pciMatchNub 比较的是
 * nub->savedConfig[]，即枚举时抓下来的 config space 快照，同一份数据被发布成
 * 这三个属性（ioreg 里 vendor 0x11ab 显示为 <ab110000>，小端）。
 *
 * 不能用 configRead16() 代替：IOPCIDevice::configAccess() 在设备不可达时会
 * 直接返回全 1（0xFFFF / 0xFFFFFFFF），典型原因是 D3cold、链路断开或配置空间
 * 被 protectDevice() 保护住。把"读不到"当成"ID 不对"会把内核已经匹配上的卡
 * 拒掉——2026-12-07 那次安装正是如此（probe: offered PCI ffff:ffff）。
 *
 * 值按小端逐字节拼低 16 位；长度不足或属性缺失返回 false。
 */
static bool pciIdentityProperty(IORegistryEntry *entry, const char *key,
                                uint16_t *value)
{
    OSData *data;
    const uint8_t *bytes;

    if (entry == NULL || value == NULL) {
        return false;
    }
    data = OSDynamicCast(OSData, entry->getProperty(key));
    if (data == NULL || data->getLength() < sizeof(uint16_t)) {
        return false;
    }
    bytes = (const uint8_t *)data->getBytesNoCopy();
    if (bytes == NULL) {
        return false;
    }
    *value = (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
    return true;
}

/*
 * Substring search for the kernel dialect.  A kext's <string.h> is libkern,
 * not libc: it declares strlen/strcmp/strncmp but not strstr, so a call to
 * strstr compiles in a user-space test and fails here with "use of undeclared
 * identifier".  This is all the class-name check in createInterface() needs.
 */
static bool containsSubstring(const char *text, const char *pattern)
{
    if (*pattern == '\0') {
        return true;
    }
    for (const char *start = text; *start != '\0'; start++) {
        const char *t = start;
        const char *p = pattern;
        while (*p != '\0' && *t == *p) {
            t++;
            p++;
        }
        if (*p == '\0') {
            return true;
        }
    }
    return false;
}

/*
 * All apple80211 request/response structures start with a version field and
 * are allocated by Apple.  A mismatched version is the cheapest signal that
 * the struct layout we compiled against is not the one we were handed, so it
 * is worth a loud log; we still refuse only on a nonzero, unequal value,
 * because 0 appears in the wild for a few requests.
 */
static bool versionOk(uint32_t versionValue, const char *what)
{
    if (versionValue == (uint32_t)APPLE80211_VERSION) {
        return true;
    }
    if (versionValue == 0) {
        MV_LOGW("ioctl: %s has version 0 (expected %u); continuing on the "
                "assumption that the layout is unchanged",
                what, (unsigned)APPLE80211_VERSION);
        return true;
    }
    MV_LOGE("ioctl: %s has version %u but this build was compiled for %u; "
            "refusing to touch a struct that may have a different layout",
            what, (unsigned)versionValue, (unsigned)APPLE80211_VERSION);
    return false;
}

static void setCapability(uint8_t *capabilities, unsigned int bit)
{
    /* APPLE80211_CAP_* values are bit *indices*, not masks. */
    if (bit < 8u * 14u) {
        capabilities[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
    }
}

/*
 * The channels this driver scans, with the flags reported to the stack.
 * `active` is false for DFS channels (52-64, 100-144): they are advertised and
 * scanned, but with the passive dwell time, because active scanning on a DFS
 * channel is not permitted.  mv_cmd_802_11_scan_multi() selects the dwell and
 * the PASSIVE_SCAN bit from this flag.
 */
struct mv_channel_desc {
    uint8_t channel;
    uint8_t band;
    uint32_t flags;   /* APPLE80211_C_FLAG_* */
    bool active;
};

static const struct mv_channel_desc kChannels[] = {
    {1, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {2, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {3, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {4, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {5, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {6, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {7, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {8, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {9, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {10, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {11, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {12, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {13, MV_BAND_2GHZ, APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {36, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {40, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {44, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {48, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {52, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {56, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {60, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {64, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {100, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {104, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {108, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {112, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {116, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {120, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {124, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {128, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {132, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {136, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {140, MV_BAND_5GHZ,
     APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ | APPLE80211_C_FLAG_DFS,
     false},
    {149, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {153, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {157, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {161, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
    {165, MV_BAND_5GHZ, APPLE80211_C_FLAG_5GHZ | APPLE80211_C_FLAG_20MHZ, true},
};

static const uint32_t kChannelCount =
    (uint32_t)(sizeof(kChannels) / sizeof(kChannels[0]));

static const struct mv_channel_desc *channelDesc(uint8_t channel)
{
    for (uint32_t i = 0; i < kChannelCount; i++) {
        if (kChannels[i].channel == channel) {
            return &kChannels[i];
        }
    }
    return NULL;
}

/*
 * True when the channel must be scanned passively.  The table is authoritative
 * for the channels this driver advertises; the numeric fallback keeps a
 * channel that only appeared in an apple80211 request from being actively
 * probed when it falls in the DFS ranges.
 */
static bool channelNeedsPassive(uint8_t channel)
{
    const struct mv_channel_desc *desc = channelDesc(channel);
    if (desc != NULL) {
        return !desc->active;
    }
    return (channel >= 52 && channel <= 64) ||
           (channel >= 100 && channel <= 144);
}

/*
 * Offsets of apple80211_scan_result, asserted against the vendored header
 * rather than against prose.  The integration brief quoted 0x61 for
 * asr_ssid_len and 0x62 for asr_ssid; include/Airport/apple80211_var.h:465-497
 * (the struct is __attribute__((packed))) says 0x60 and 0x61, and these
 * assertions are the authority.  If a future SDK changes the layout the build
 * fails here instead of silently reporting a broken scan.
 */
static_assert(offsetof(apple80211_scan_result, asr_channel) == 0x04,
              "asr_channel moved");
static_assert(offsetof(apple80211_scan_result, asr_rssi) == 0x16,
              "asr_rssi moved");
static_assert(offsetof(apple80211_scan_result, asr_beacon_int) == 0x18,
              "asr_beacon_int moved");
static_assert(offsetof(apple80211_scan_result, asr_cap) == 0x1a,
              "asr_cap moved");
static_assert(offsetof(apple80211_scan_result, asr_bssid) == 0x1c,
              "asr_bssid moved");
static_assert(offsetof(apple80211_scan_result, asr_nrates) == 0x22,
              "asr_nrates moved");
static_assert(offsetof(apple80211_scan_result, asr_rates) == 0x24,
              "asr_rates moved");
static_assert(offsetof(apple80211_scan_result, asr_ssid_len) == 0x60,
              "asr_ssid_len moved");
static_assert(offsetof(apple80211_scan_result, asr_ssid) == 0x61,
              "asr_ssid moved");
static_assert(offsetof(apple80211_scan_result, asr_ie_len) == 0x8a,
              "asr_ie_len moved");
static_assert(offsetof(apple80211_scan_result, asr_ie_data) == 0x8c,
              "asr_ie_data moved (the >= macOS 12 inline IE buffer)");

static_assert(sizeof(apple80211_channel) == 12, "apple80211_channel");
static_assert(sizeof(apple80211_ssid_data) == 40, "apple80211_ssid_data");
/* version + apple80211_channel, unpadded: 4 + 12. */
static_assert(sizeof(apple80211_channel_data) == 16, "apple80211_channel_data");
/* version + 6-byte address, padded to 12 by the compiler. */
static_assert(sizeof(apple80211_bssid_data) == 12, "apple80211_bssid_data");
static_assert(sizeof(apple80211_state_data) == 8, "apple80211_state_data");
static_assert(sizeof(apple80211_country_code_data) == 8,
              "apple80211_country_code_data");

/* ---------------------------------------------------------------------- */
/* 2. IOService lifecycle                                                 */
/* ---------------------------------------------------------------------- */

OSDefineMetaClassAndStructors(MarvellAirPort, IO80211Controller)

bool MarvellAirPort::init(OSDictionary *properties)
{
    if (!IO80211Controller::init(properties)) {
        return false;
    }

    fProvider = NULL;
    fHardware = NULL;
    fGate = NULL;
    fInterrupt = NULL;
    fTimer = NULL;
    fWorkLoop = NULL;
    fWorkLoopOwned = false;
    fInterface = NULL;
    fLink.init();

    fProviderOpen = false;
    fTransportUp = false;
    fHwReady = false;
    fRingsProgrammed = false;
    fRadioOn = false;
    fDataPathEnabled = false;
    fDmaFreed = true;
    fDataLinkUp = false;
    fTxDropWarned = false;
    fRxDropWarned = false;
    fInContext = false;
    fHaveHwSpec = false;
    fMacValid = false;

    fTxRingReady = false;
    fRxRingReady = false;
    fEvtRingReady = false;
    memset(&fTxRing, 0, sizeof(fTxRing));
    memset(&fRxRing, 0, sizeof(fRxRing));
    memset(&fEvtRing, 0, sizeof(fEvtRing));

    memset(&fTxStaging, 0, sizeof(fTxStaging));
    memset(&fSleepCookie, 0, sizeof(fSleepCookie));

    /*
     * The connection state itself lives in fStation (mv_station.h); the
     * kext only keeps the passphrase and the mirror of the current network
     * that the apple80211 gets report.
     */
    memset(&fStation, 0, sizeof(fStation));
    fStationReady = false;
    memset(fStationBss, 0, sizeof(fStationBss));
    fStationBssCount = 0;
    fAssocStatus = 0;
    fAssocAid = 0;
    fAssocPending = false;
    memset(fPassphrase, 0, sizeof(fPassphrase));
    fPassphraseLength = 0;

    memset(&fDev, 0, sizeof(fDev));
    memset(&fHwSpec, 0, sizeof(fHwSpec));
    memset(&fCmdBuffer, 0, sizeof(fCmdBuffer));
    memset(&fRspBuffer, 0, sizeof(fRspBuffer));
    memset(&fTxDescRing, 0, sizeof(fTxDescRing));
    memset(&fRxDescRing, 0, sizeof(fRxDescRing));
    memset(&fEvtDescRing, 0, sizeof(fEvtDescRing));
    memset(&fTxBuffers, 0, sizeof(fTxBuffers));
    memset(&fRxBuffers, 0, sizeof(fRxBuffers));
    memset(&fEvtBuffers, 0, sizeof(fEvtBuffers));

    memset(fMacAddr, 0, sizeof(fMacAddr));
    memset(fHwVersion, 0, sizeof(fHwVersion));
    memset(fCountryCode, 0, sizeof(fCountryCode));
    memset(fAssocSSID, 0, sizeof(fAssocSSID));
    fAssocSSIDLength = 0;
    memset(fAssocBSSID, 0, sizeof(fAssocBSSID));
    fAssocBSSIDValid = false;
    fAssocChannel = 0;
    fAssocBand = MV_BAND_2GHZ;
    fRequestedPower = 0;

    memset(fRSNIe, 0, sizeof(fRSNIe));
    fRSNIeLength = 0;

    memset(fScanResults, 0, sizeof(fScanResults));
    memset(fParsedBss, 0, sizeof(fParsedBss));
    memset(fScanRsp, 0, sizeof(fScanRsp));
    fScanCount = 0;
    fScanCursor = 0;
    fScanBusy = false;

    fCmdCount = 0;
    fCmdErrors = 0;
    fTxSent = 0;
    fTxDropped = 0;
    fRxDelivered = 0;
    fRxDropped = 0;
    fEvtCount = 0;
    fKeysInstalled = 0;
    fLastEventLogged = 0;
    fIrqCount = 0;

    /* Route the portable core's logging into the kernel log. */
    mv_log_set_sink(&marvellLogSink, NULL);

    snprintf(fHwVersion, sizeof(fHwVersion), "Marvell 88W8897 (PCI %04x:%04x)",
             (unsigned)MV_PCI_VENDOR_MARVELL, (unsigned)MV_PCI_DEVICE_8897);
    return true;
}

void MarvellAirPort::free(void)
{
    /*
     * start()/stop() are supposed to have released everything; if they did
     * not, say so instead of leaking silently.
     */
    if (fHardware != NULL || fGate != NULL || fInterrupt != NULL) {
        MV_LOGE("free: resources are still live (hardware %p gate %p irq %p); "
                "stop() did not run or failed",
                (const void *)fHardware, (const void *)fGate,
                (const void *)fInterrupt);
    }
    /*
     * Release the work loop if we allocated it ourselves with new.
     * Singleton and borrowed loops must not be released (the system manages them).
     */
    if (fWorkLoop != NULL && fWorkLoopOwned) {
        MV_LOGI("free: releasing owned work loop");
        fWorkLoop->release();
    }
    fWorkLoop = NULL;
    fWorkLoopOwned = false;
    IO80211Controller::free();
}

/*
 * 有了这一条，"加载成功但 IORegistry 里没有实例"才分得清是哪一层：
 *   没有 probe 行        → personality 没匹配上（卡不在，或 IOPCIPrimaryMatch 不对）
 *   probe: declined      → 匹配上了，但被家族或本类的 probe 拒了
 *   probe: accepted 之后没有 start 行 → start() 之前就失败了
 * 以前这三层只能靠猜，因为 init()/start() 都在这之后，卡在匹配上时根本不会被调用。
 *
 * 只读 config space，不碰硬件：这里比 start() 早，任何寄存器操作都可能踩到
 * 还没映射的 BAR。
 */
IOService *MarvellAirPort::probe(IOService *provider, SInt32 *score)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (pci != NULL) {
        uint16_t propVendor = 0;
        uint16_t propDevice = 0;
        bool haveProp = pciIdentityProperty(pci, "vendor-id", &propVendor) &&
                        pciIdentityProperty(pci, "device-id", &propDevice);

        /*
         * 两套 ID 一起打：config space 读不通时是 ffff:ffff，属性仍是枚举时的
         * 真值。两者不一致本身就说明活体访问这条路不可用，而不是卡不对。
         */
        if (haveProp) {
            MV_LOGI("probe: offered PCI %04x:%04x (config space), %04x:%04x (IORegistry)",
                    (unsigned)pci->configRead16(kIOPCIConfigVendorID),
                    (unsigned)pci->configRead16(kIOPCIConfigDeviceID),
                    (unsigned)propVendor, (unsigned)propDevice);
        } else {
            MV_LOGI("probe: offered PCI %04x:%04x (config space); no vendor-id/device-id property",
                    (unsigned)pci->configRead16(kIOPCIConfigVendorID),
                    (unsigned)pci->configRead16(kIOPCIConfigDeviceID));
        }
    } else {
        MV_LOGI("probe: offered a non-PCI provider");
    }

    IOService *accepted = IO80211Controller::probe(provider, score);
    MV_LOGI("probe: %s (score %d)", accepted != NULL ? "accepted" : "declined",
            score ? (int)*score : -1);
    return accepted;
}

bool MarvellAirPort::start(IOService *provider)
{
    fProvider = OSDynamicCast(IOPCIDevice, provider);
    if (fProvider == NULL) {
        MV_LOGE("start: provider is not an IOPCIDevice");
        return false;
    }

    /*
     * Info.plist already matched this device, but a wrong IOPCIPrimaryMatch
     * would attach us to the wrong card and then program registers with
     * unknown meaning, so verify before touching anything.
     *
     * 判据是 IORegistry 里的 vendor-id/device-id（枚举快照，也就是 personality
     * 匹配时比较的那一份），不是活体 config space 读：configRead16() 在设备
     * 不可达时返回 0xFFFF，代表"这次读不到"，不代表"这块卡不对"。2026-12-07
     * 的安装日志里 probe 已经 accepted（快照 ID 正确），start() 却因为活体读
     * 回 ffff:ffff 而拒绝，从来没有走到第一个寄存器。活体读现在只作佐证：
     * 读得通且与属性不一致时才怀疑，读不通只记一条 warn。
     */
    uint16_t vendor = 0;
    uint16_t device = 0;
    uint16_t revision = 0;
    bool haveVendor = pciIdentityProperty(fProvider, "vendor-id", &vendor);
    bool haveDevice = pciIdentityProperty(fProvider, "device-id", &device);
    bool haveRevision = pciIdentityProperty(fProvider, "revision-id", &revision);
    uint16_t liveVendor = fProvider->configRead16(kIOPCIConfigVendorID);
    uint16_t liveDevice = fProvider->configRead16(kIOPCIConfigDeviceID);

    if (!haveVendor || !haveDevice) {
        /* 属性缺失（很老的平台）：只能退回活体读，全 1 仍视为不可用。 */
        vendor = liveVendor;
        device = liveDevice;
        haveVendor = haveDevice = (vendor != 0xffff) && (device != 0xffff);
    }
    if (!haveVendor || !haveDevice) {
        MV_LOGE("start: PCI identity unavailable: no vendor-id/device-id "
                "property and config space reads %04x:%04x",
                (unsigned)liveVendor, (unsigned)liveDevice);
        fProvider = NULL;
        return false;
    }
    if (vendor != MV_PCI_VENDOR_MARVELL || device != MV_PCI_DEVICE_8897) {
        MV_LOGE("start: refusing to drive %04x:%04x (expected %04x:%04x)",
                (unsigned)vendor, (unsigned)device,
                (unsigned)MV_PCI_VENDOR_MARVELL, (unsigned)MV_PCI_DEVICE_8897);
        fProvider = NULL;
        return false;
    }
    if (liveVendor != vendor || liveDevice != device) {
        MV_LOGW("start: config space reads %04x:%04x while the IORegistry says "
                "%04x:%04x; the device is not answering config reads right now "
                "(D3cold, link down, or a protected config space). Continuing on "
                "the IORegistry identity, which is what the personality matched.",
                (unsigned)liveVendor, (unsigned)liveDevice,
                (unsigned)vendor, (unsigned)device);
    }
    if (!haveRevision) {
        revision = fProvider->configRead8(kIOPCIConfigRevisionID);
    }
    snprintf(fHwVersion, sizeof(fHwVersion),
             "Marvell 88W8897 (PCI %04x:%04x rev %02x)", (unsigned)vendor,
             (unsigned)device, (unsigned)revision);

    MV_LOGI("start: %s", fHwVersion);
    MV_LOGI("start: beginning initialization sequence");

    /*
     * SAFETY: Each stage logs success/failure and cleans up on failure.
     * teardown() is idempotent and safe to call even if initialization
     * is incomplete.
     */
    if (!openProvider()) {
        MV_LOGE("start: openProvider() failed");
        goto cleanup;
    }
    MV_LOGI("start: [1/7] openProvider() succeeded");
    
    if (!createWorkLoop()) {
        MV_LOGE("start: createWorkLoop() failed");
        goto cleanup;
    }
    MV_LOGI("start: [2/7] createWorkLoop() succeeded");
    
    if (!createGateAndInterrupt()) {
        MV_LOGE("start: createGateAndInterrupt() failed");
        goto cleanup;
    }
    MV_LOGI("start: [3/7] createGateAndInterrupt() succeeded");
    
    if (!allocateDma()) {
        MV_LOGE("start: allocateDma() failed");
        goto cleanup;
    }
    MV_LOGI("start: [4/7] allocateDma() succeeded");
    
    if (!downloadFirmware()) {
        MV_LOGE("start: downloadFirmware() failed");
        goto cleanup;
    }
    MV_LOGI("start: [5/7] downloadFirmware() succeeded");
    
    if (!initRings()) {
        MV_LOGE("start: initRings() failed");
        goto cleanup;
    }
    MV_LOGI("start: [6/7] initRings() succeeded");

    /*
     * Unmask the firmware's status sources before the first command: the
     * bring-up path polls HOST_INT_STATUS instead of taking interrupts, and
     * on this part the mask also gates those status bits.  The IOKit event
     * source stays disabled until the station exists (below).
     */
    if (mv_fw_enable_host_int(fHardware->hw()) != MV_OK) {
        MV_LOGE("start: could not unmask the firmware host interrupts");
        goto cleanup;
    }

    if (!mlanBringup()) {
        MV_LOGE("start: mlanBringup() failed");
        goto cleanup;
    }
    MV_LOGI("start: [7/7] mlanBringup() succeeded");

    /*
     * Now that the rings and the station exist, let the IOKit event source
     * deliver.  The firmware mask is already up, so any event that arrived
     * during bring-up is still latched and will be drained here.
     */
    if (!enableFirmwareInterrupts()) {
        MV_LOGE("start: enableFirmwareInterrupts() failed");
        goto cleanup;
    }
    MV_LOGI("start: host interrupts unmasked");

    /*
     * The interface is created, configured and attached by the family inside
     * IO80211Controller::start(), so it is published (and can be ioctl'ed)
     * only after all of the above succeeded.
     */
    if (!IO80211Controller::start(provider)) {
        MV_LOGE("start: IO80211Controller::start() failed");
        goto cleanup;
    }

    registerService();
    MV_LOGI("start: controller published successfully");
    return true;

cleanup:
    MV_LOGE("start: initialization failed, performing cleanup");
    teardown();
    return false;
}

void MarvellAirPort::stop(IOService *provider)
{
    /*
     * Detach the interface first: after this the family stops calling the
     * ioctl and output paths, so the DMA teardown below cannot race a
     * command in flight.
     */
    if (fInterface != NULL) {
        detachInterface(fInterface, true);
    }
    teardown();
    IO80211Controller::stop(provider);
}

/* ---------------------------------------------------------------------- */
/* 3. Bring-up stages                                                     */
/* ---------------------------------------------------------------------- */

bool MarvellAirPort::openProvider(void)
{
    /* PRIVATE: IOService::open(IOService *, IOOptionBits, void *) */
    if (!fProvider->open(this)) {
        MV_LOGE("start: cannot open the PCI provider");
        return false;
    }
    fProviderOpen = true;

    /*
     * Memory decoding first (the register file must answer before anything
     * else), bus mastering second (the firmware and the rings need DMA).
     * These return void, so there is nothing to check; the first register
     * read does the checking.
     */
    fProvider->setMemoryEnable(true);
    fProvider->setIOEnable(true);
    fProvider->setBusMasterEnable(true);

    /*
     * PRIVATE: IOService::requestPowerDomainState(IOPMPowerFlags,
     * IOPowerConnection *, unsigned long) and the IOPM globals
     * gIOPowerPlane / IOPMLowestState / kIOPMPowerOn.
     *
     * This is the classic PCI-driver idiom.  It only asks the parent to keep
     * the device powered; it does not install a power policy (see
     * setPowerState() for what is deliberately missing).
     */
    IOReturn powerResult = fProvider->requestPowerDomainState(
        kIOPMPowerOn, (IOPowerConnection *)fProvider->getParentEntry(gIOPowerPlane),
        IOPMLowestState);
    if (powerResult != kIOReturnSuccess) {
        MV_LOGW("start: requestPowerDomainState returned %#x; continuing",
                (unsigned)powerResult);
    }

    /*
     * 电源域刚被要求上电，再看一眼 config space。start() 里读到全 1 时，这一行
     * 能区分"D3cold 且已经救回来"和"这块卡根本不理 config 读"；后者接下来会在
     * BAR2 的第一次寄存器访问上暴露（寄存器访问不走 configAccess）。
     */
    {
        uint16_t cfgVendor = fProvider->configRead16(kIOPCIConfigVendorID);
        uint16_t cfgDevice = fProvider->configRead16(kIOPCIConfigDeviceID);

        if (cfgVendor == 0xffff && cfgDevice == 0xffff) {
            MV_LOGW("openProvider: config space still reads ffff:ffff after the "
                    "power domain was asked for kIOPMPowerOn; the BAR%d register "
                    "access will show whether the device is reachable",
                    (int)MV_BAR_REGISTERS);
        } else {
            MV_LOGI("openProvider: config space now reads %04x:%04x",
                    (unsigned)cfgVendor, (unsigned)cfgDevice);
        }
    }

    fHardware = new MVPCIHardware;
    if (fHardware == NULL) {
        MV_LOGE("start: out of memory for the hardware layer");
        return false;
    }
    if (!fHardware->initWithProvider(fProvider)) {
        MV_LOGE("start: hardware layer initialisation failed (BAR%d)",
                (unsigned)MV_BAR_REGISTERS);
        fHardware->release();
        fHardware = NULL;
        return false;
    }
    return true;
}

bool MarvellAirPort::createWorkLoop(void)
{
    if (fWorkLoop != NULL) {
        MV_LOGI("workloop: already exists, reusing");
        return true;
    }
    
    /*
     * Create a new IOWorkLoop instance for this controller instead of using
     * the global singleton from IOWorkLoop::workLoop().
     *
     * This used to call IO80211WorkLoop::workLoop(), the family's private
     * static accessor (include/Airport/IO80211WorkLoop.h).  15.8.3 does not
     * export it, and the loader says so exactly once per load:
     *
     *   Failed to bind '__ZN15IO80211WorkLoop8workLoopEv' ... as could not
     *   find a kext which exports this symbol
     *
     * The correct replacement is IOWorkLoop::init(), not the singleton getter.
     * Each IO80211Controller requires its own dedicated work loop instance
     * for proper serialization of commands, interrupts, and timers.
     *
     * SAFETY: Multiple fallback strategies to ensure startup succeeds:
     *   1. Try new IOWorkLoop + init()     [primary, correct approach]
     *   2. Try IOWorkLoop::workLoop()      [fallback to singleton]
     *   3. Try IO80211Controller::getWorkLoop() [family's loop]
     */
    IOWorkLoop *loop = NULL;
    
    /* Primary: Create dedicated instance */
    loop = new IOWorkLoop;
    if (loop != NULL) {
        if (loop->init()) {
            fWorkLoop = loop;
            fWorkLoopOwned = true;  /* We allocated it, we must release it */
            MV_LOGI("workloop: created dedicated IOWorkLoop instance");
            return true;
        } else {
            MV_LOGW("workloop: IOWorkLoop::init() failed, releasing");
            loop->release();
            loop = NULL;
        }
    } else {
        MV_LOGW("workloop: failed to allocate IOWorkLoop");
    }
    
    /* Fallback 1: Try global singleton (not ideal but functional) */
    MV_LOGW("workloop: attempting fallback to IOWorkLoop::workLoop()");
    loop = IOWorkLoop::workLoop();
    if (loop != NULL) {
        fWorkLoop = loop;
        fWorkLoopOwned = false;  /* Singleton, not owned */
        MV_LOGI("workloop: using IOWorkLoop singleton (fallback mode)");
        return true;
    }
    MV_LOGW("workloop: IOWorkLoop::workLoop() returned NULL");
    
    /* Fallback 2: Try superclass work loop */
    MV_LOGW("workloop: attempting fallback to superclass work loop");
    loop = IO80211Controller::getWorkLoop();
    if (loop != NULL) {
        fWorkLoop = loop;
        fWorkLoopOwned = false;  /* Borrowed from superclass */
        MV_LOGI("workloop: using IO80211Controller work loop (fallback mode)");
        return true;
    }
    
    MV_LOGE("workloop: all fallback strategies exhausted, cannot create work loop");
    return false;
}

IOWorkLoop *MarvellAirPort::getWorkLoop(void) const
{
    /*
     * Deliberately no fallback to IO80211Controller::getWorkLoop(): a
     * qualified call is one more symbol the loader has to bind, and there is
     * nothing to fall back to -- createWorkLoop() either produced a loop or
     * start() has already failed.
     */
    return fWorkLoop;
}

bool MarvellAirPort::createGateAndInterrupt(void)
{
    if (fWorkLoop == NULL) {
        MV_LOGE("gate: no work loop");
        return false;
    }

    /*
     * The command transport polls HOST_INT_STATUS inside mv_dev_send(), so a
     * command must never run while the interrupt handler ack's the same bits.
     * Both run on this work loop, and every command goes through this gate:
     * that is the whole concurrency design of the layer.
     */
    fGate = IOCommandGate::commandGate(this, &MarvellAirPort::gateNoopAction);
    if (fGate == NULL) {
        MV_LOGE("gate: IOCommandGate::commandGate failed");
        return false;
    }
    if (fWorkLoop->addEventSource(fGate) != kIOReturnSuccess) {
        MV_LOGE("gate: could not add the command gate to the work loop");
        fGate->release();
        fGate = NULL;
        return false;
    }

    fInterrupt = IOInterruptEventSource::interruptEventSource(
        this, &MarvellAirPort::interruptAction, fProvider, 0);
    if (fInterrupt == NULL) {
        MV_LOGE("irq: IOInterruptEventSource::interruptEventSource failed");
        return false;
    }
    if (fWorkLoop->addEventSource(fInterrupt) != kIOReturnSuccess) {
        MV_LOGE("irq: could not add the interrupt source to the work loop");
        fInterrupt->release();
        fInterrupt = NULL;
        return false;
    }
    /*
     * Stays disabled until the firmware is ready: until then the status
     * register is owned by mv_fw_download()/mv_fw_wait_ready(), which poll it.
     */
    fInterrupt->disable();

    /*
     * The tick that drives mv_station_tick().
     *
     * It is an IOTimerEventSource on the same work loop as the gate and the
     * interrupt source rather than a thread or a kernel timer for two reasons:
     * the station's ops call sendCommand(), which must run on the work loop
     * thread (see fInContext in the header), and a timer event source is
     * serialised with the gate by the work loop itself, so a tick cannot start
     * while a command is in flight.
     *
     * IOTimerEventSource::setTimeout() is documented to be callable from the
     * timer's own action, which is how the tick re-arms itself.
     */
    fTimer = IOTimerEventSource::timerEventSource(this,
                                                  &MarvellAirPort::timerAction);
    if (fTimer == NULL) {
        MV_LOGE("timer: IOTimerEventSource::timerEventSource failed");
        return false;
    }
    if (fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
        MV_LOGE("timer: could not add the tick timer to the work loop");
        fTimer->release();
        fTimer = NULL;
        return false;
    }
    if (fTimer->setTimeout(MV_STATION_TICK_MS) != kIOReturnSuccess) {
        /*
         * Not fatal: mlanBringup() arms it again once the station exists, and
         * a station without ticks would simply never time out -- which
         * mv_station_connect() reports as a timeout, so it fails visibly.
         */
        MV_LOGW("timer: could not arm the station tick; it will be armed "
                "after bring-up");
    }
    return true;
}

bool MarvellAirPort::allocateDma(void)
{
    fDmaFreed = false;

    if (!fHardware->allocate(MV_CMD_BUFFER_SIZE, &fCmdBuffer)) {
        MV_LOGE("dma: command buffer allocation failed");
        return false;
    }
    if (!fHardware->allocate(MV_RSP_BUFFER_SIZE, &fRspBuffer)) {
        MV_LOGE("dma: response buffer allocation failed");
        return false;
    }

    /*
     * One staging buffer for the frame being handed to mv_tx_send_frame(), and
     * the host sleep cookie the firmware may write to on wake.  Both are DMA
     * (not stack) because one is a 4 KiB copy in the output path and the other
     * is a physical address handed to the firmware.
     */
    if (!fHardware->allocate(MV_TX_STAGING_SIZE, &fTxStaging)) {
        MV_LOGE("dma: tx staging buffer allocation failed");
        return false;
    }
    if (!fHardware->allocate(MV_SLEEP_COOKIE_SIZE, &fSleepCookie)) {
        MV_LOGE("dma: sleep cookie allocation failed");
        return false;
    }

    if (mv_dev_init(&fDev, fHardware->hw(), (uint8_t *)fCmdBuffer.virt,
                    fCmdBuffer.phys, (uint32_t)fCmdBuffer.size,
                    (uint8_t *)fRspBuffer.virt, fRspBuffer.phys,
                    (uint32_t)fRspBuffer.size) != MV_OK) {
        MV_LOGE("dma: mv_dev_init rejected the command/response buffers");
        return false;
    }
    fTransportUp = true;
    mv_dev_set_bss(&fDev, MV_BSS_MODE_INFRA, 0);

    /*
     * Ring storage.  The geometry comes from include/marvell/mv_pcie.h and the
     * descriptor sizes from include/marvell/mv_bd.h; mwifiex hands the firmware
     * one base address per ring (_src/pcie.c), which is why each ring is a
     * single physically contiguous allocation.
     */
    if (!fHardware->allocate((size_t)MV_TX_RING_SIZE * MV_PFU_DESC_SIZE,
                             &fTxDescRing) ||
        !fHardware->allocate((size_t)MV_RX_RING_SIZE * MV_PFU_DESC_SIZE,
                             &fRxDescRing) ||
        !fHardware->allocate((size_t)MV_EVT_RING_SIZE * MV_EVT_DESC_SIZE,
                             &fEvtDescRing)) {
        MV_LOGE("dma: descriptor ring allocation failed");
        return false;
    }
    if (!fHardware->allocate((size_t)MV_TX_RING_SIZE * MV_TX_BUF_SIZE,
                             &fTxBuffers) ||
        !fHardware->allocate((size_t)MV_RX_RING_SIZE * MV_RX_BUF_SIZE,
                             &fRxBuffers) ||
        !fHardware->allocate((size_t)MV_EVT_RING_SIZE * MV_EVT_BUF_SIZE,
                             &fEvtBuffers)) {
        MV_LOGE("dma: frame buffer allocation failed");
        return false;
    }

    MV_LOGI("dma: cmd/rsp %u/%u bytes, tx %u x %u, rx %u x %u, evt %u x %u",
            (unsigned)fCmdBuffer.size, (unsigned)fRspBuffer.size,
            (unsigned)MV_TX_RING_SIZE, (unsigned)MV_TX_BUF_SIZE,
            (unsigned)MV_RX_RING_SIZE, (unsigned)MV_RX_BUF_SIZE,
            (unsigned)MV_EVT_RING_SIZE, (unsigned)MV_EVT_BUF_SIZE);
    return true;
}

void MarvellAirPort::freeDma(void)
{
    if (fHardware == NULL) {
        return;
    }
    fHardware->releaseBlock(&fEvtBuffers);
    fHardware->releaseBlock(&fRxBuffers);
    fHardware->releaseBlock(&fTxBuffers);
    fHardware->releaseBlock(&fEvtDescRing);
    fHardware->releaseBlock(&fRxDescRing);
    fHardware->releaseBlock(&fTxDescRing);
    fHardware->releaseBlock(&fSleepCookie);
    fHardware->releaseBlock(&fTxStaging);
    fHardware->releaseBlock(&fRspBuffer);
    fHardware->releaseBlock(&fCmdBuffer);

    fTransportUp = false;
    fDataPathEnabled = false;
    fTxRingReady = false;
    fRxRingReady = false;
    fEvtRingReady = false;
    fDmaFreed = true;

    uint32_t left = fHardware->allocationCount();
    if (left != 0) {
        MV_LOGE("dma: %u allocation(s) still live after teardown", (unsigned)left);
    }
}

bool MarvellAirPort::downloadFirmware(void)
{
    size_t length = 0;
    const uint8_t *image = firmwareImage(&length);
    if (image == NULL || length == 0) {
        MV_LOGE("fw: the linked firmware image is empty; start() cannot "
                "continue.  Regenerate src/kext/mv_fw_blob.c from "
                "firmware/pcie8897_uapsta.bin (scripts/build-kext.sh does this).");
        return false;
    }

    /*
     * Linux mwifiex_dnld_fw() checks two things before it downloads anything:
     * whether the firmware is already running, and whether this function is
     * the one that won the right to download it.  Without those checks a
     * card that booted with live firmware will answer the command-size
     * register with something that is not a download request, and the host
     * will feed a bogus block to a boot helper that is not listening.
     */
    const mv_hw_t *hw = fHardware->hw();
    uint32_t fwStatus = 0;
    int alreadyReady = 0;

    mv_status_t status = mv_fw_check_state(hw, &fwStatus, &alreadyReady);
    if (status != MV_OK) {
        MV_LOGE("fw: cannot read the firmware state (%d)", (int)status);
        return false;
    }

    if (alreadyReady) {
        MV_LOGI("fw: firmware already running (status %#x); skipping download",
                (unsigned)fwStatus);
        return true;
    }

    if (fwStatus != 0) {
        /*
         * A nonzero status means another function (normally Bluetooth) owns
         * this card's download.  Do not race it; wait for its firmware to
         * report ready, exactly as the reference driver does.
         */
        MV_LOGW("fw: firmware status %#x means this function is not the "
                "download winner; waiting for the other function instead",
                (unsigned)fwStatus);
        status = mv_fw_wait_ready(hw, MV_FW_STATUS_POLL_MS,
                                  MV_FW_STATUS_POLL_COUNT);
        if (status != MV_OK) {
            MV_LOGE("fw: the winning function did not bring the firmware up "
                    "(status %d); the card may need a reset", (int)status);
            return false;
        }
        MV_LOGI("fw: the winning function finished; ready cookie accepted");
        return true;
    }

    mv_fwdl_result_t result;
    memset(&result, 0, sizeof(result));

    /* mv_fw_download() uses the default tuning; NULL means "defaults". */
    status = mv_fw_download(hw, image, length, NULL, &result);
    if (status != MV_OK) {
        MV_LOGE("fw: download failed (%d) after %u bytes / %u transfers",
                (int)status, (unsigned)result.bytes_sent,
                (unsigned)result.transfers);
        return false;
    }

    status = mv_fw_wait_ready(hw, MV_FW_STATUS_POLL_MS,
                              MV_FW_STATUS_POLL_COUNT);
    if (status != MV_OK) {
        MV_LOGE("fw: firmware never reported ready (status %d) after %u x %u "
                "ms; the card may need a reset",
                (int)status, (unsigned)MV_FW_STATUS_POLL_COUNT,
                (unsigned)MV_FW_STATUS_POLL_MS);
        return false;
    }

    MV_LOGI("fw: %u bytes in %u transfers, ready cookie accepted",
            (unsigned)result.bytes_sent, (unsigned)result.transfers);

    return enableFirmwareInterrupts();
}

/*
 * Linux enables the firmware's host interrupt sources (0xC34 <- 0x0F) as a
 * separate step after the firmware is ready, and only then installs the
 * handler.  mv_fw_download() deliberately leaves 0xC34 at zero while the boot
 * helper owns the card.  This is called from start() after mlanBringup(), not
 * from downloadFirmware(): an interrupt raised the moment the mask goes up
 * may drain rings and touch station state that do not exist yet.
 */
bool MarvellAirPort::enableFirmwareInterrupts(void)
{
    mv_status_t status = mv_fw_enable_host_int(fHardware->hw());
    if (status != MV_OK) {
        MV_LOGE("irq: could not unmask the firmware host interrupts (%d)",
                (int)status);
        return false;
    }
    if (fInterrupt != NULL) {
        fInterrupt->enable();
    }
    return true;
}

/*
 * The rings are handed to the firmware as three base addresses, so each plane
 * is one physically contiguous allocation (mv_pci_hw.cpp enforces both the
 * contiguity and the 32-bit address limit).
 *
 * mv_tx_ring_init()/mv_rx_ring_init() take the *physical* descriptor base in a
 * uint32_t because the 8897 can only DMA below 4 GiB; the range check below
 * makes that assumption explicit instead of letting a cast truncate silently.
 */
bool MarvellAirPort::initRings(void)
{
    if (!fTransportUp) {
        MV_LOGE("rings: refusing to initialise the rings before mv_dev_init()");
        return false;
    }
    if (fTxDescRing.phys > 0xffffffffu || fRxDescRing.phys > 0xffffffffu ||
        fTxBuffers.phys > 0xffffffffu || fRxBuffers.phys > 0xffffffffu) {
        MV_LOGE("rings: a DMA allocation is above 4 GiB (tx desc %#llx, rx desc "
                "%#llx, tx bufs %#llx, rx bufs %#llx); the 8897 cannot address it",
                (unsigned long long)fTxDescRing.phys,
                (unsigned long long)fRxDescRing.phys,
                (unsigned long long)fTxBuffers.phys,
                (unsigned long long)fRxBuffers.phys);
        return false;
    }

    if (mv_tx_ring_init(&fTxRing, fHardware->hw(), fTxDescRing.virt,
                        (uint32_t)fTxDescRing.phys, (uint8_t *)fTxBuffers.virt,
                        fTxBuffers.phys) != MV_OK) {
        MV_LOGE("rings: mv_tx_ring_init() failed");
        return false;
    }
    fTxRingReady = true;

    if (mv_rx_ring_init(&fRxRing, fHardware->hw(), fRxDescRing.virt,
                        (uint32_t)fRxDescRing.phys, (uint8_t *)fRxBuffers.virt,
                        fRxBuffers.phys) != MV_OK) {
        MV_LOGE("rings: mv_rx_ring_init() failed");
        return false;
    }
    fRxRingReady = true;

    if (mv_evt_ring_init(&fEvtRing, fHardware->hw(), fEvtDescRing.virt,
                         (uint8_t *)fEvtBuffers.virt,
                         fEvtBuffers.phys) != MV_OK) {
        MV_LOGE("rings: mv_evt_ring_init() failed");
        return false;
    }
    fEvtRingReady = true;

    fRingsProgrammed = true;
    MV_LOGI("rings: tx %u x %u buffers at %#llx, rx %u x %u at %#llx, "
            "evt %u x %u at %#llx",
            (unsigned)MV_TX_RING_SIZE, (unsigned)MV_TX_BUF_SIZE,
            (unsigned long long)fTxBuffers.phys, (unsigned)MV_RX_RING_SIZE,
            (unsigned)MV_RX_BUF_SIZE, (unsigned long long)fRxBuffers.phys,
            (unsigned)MV_EVT_RING_SIZE, (unsigned)MV_EVT_BUF_SIZE,
            (unsigned long long)fEvtBuffers.phys);
    return true;
}

/*
 * The six-step sequence lives in src/core/mv_bringup.c so that it is testable
 * without IOKit; this function supplies the ring addresses, logs the step
 * boundaries and interprets the result.  MAC_CONTROL -- which enables RX and
 * TX in the firmware -- is sent by mv_bringup() and nowhere else, so a radio
 * that is on here is on because the firmware acknowledged it, and a radio that
 * failed leaves the whole driver down.
 */
bool MarvellAirPort::mlanBringup(void)
{
    if (!fTransportUp) {
        MV_LOGE("mlan: no command transport");
        return false;
    }
    if (!fRingsProgrammed) {
        MV_LOGE("mlan: refusing to bring the firmware up: the rings are not "
                "initialised, and PCIE_DESC_DETAILS must publish real rings");
        return false;
    }

    mv_bringup_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.rings.txbd_addr = fTxDescRing.phys;
    cfg.rings.txbd_count = MV_TX_RING_SIZE;
    cfg.rings.rxbd_addr = fRxDescRing.phys;
    cfg.rings.rxbd_count = MV_RX_RING_SIZE;
    cfg.rings.evtbd_addr = fEvtDescRing.phys;
    cfg.rings.evtbd_count = MV_EVT_RING_SIZE;
    cfg.rings.sleep_cookie_addr = fSleepCookie.phys;
    /*
     * Per-frame TX buffer size, not the size of the whole ring: mwifiex hands
     * the 8897 MWIFIEX_TX_DATA_BUF_SIZE_4K (_src/pcie.c:150-160, copied into
     * card->pcie.tx_buf_size at :397 and sent by mwifiex_cmd_recfg_tx_buf(),
     * _src/11n.c:209-222).
     */
    cfg.tx_buf_size = (uint16_t)MV_TX_BUF_SIZE;
    /*
     * The driver does not implement 802.11 power save, so it asks the firmware
     * for none instead of letting it assume a host that handles it.
     */
    cfg.enable_sta_ps = 0;

    MV_LOGI("mlan: bring-up order: %s -> %s -> %s -> %s -> %s -> %s",
            mv_bringup_step_name(MV_BRINGUP_STEP_DESC_DETAILS),
            mv_bringup_step_name(MV_BRINGUP_STEP_FUNC_INIT),
            mv_bringup_step_name(MV_BRINGUP_STEP_HW_SPEC),
            mv_bringup_step_name(MV_BRINGUP_STEP_TX_BUFF),
            mv_bringup_step_name(MV_BRINGUP_STEP_PS_MODE),
            mv_bringup_step_name(MV_BRINGUP_STEP_MAC_CONTROL));

    mv_bringup_result_t result;
    memset(&result, 0, sizeof(result));

    mv_status_t status = mv_bringup(&fDev, &cfg, &result);
    if (status != MV_OK) {
        const char *failed = "an unknown step";
        if ((unsigned)result.steps_done <
            (unsigned)MV_BRINGUP_STEP_MAC_CONTROL) {
            failed = mv_bringup_step_name(
                (mv_bringup_step_t)((unsigned)result.steps_done + 1u));
        } else {
            failed = mv_bringup_step_name(MV_BRINGUP_STEP_MAC_CONTROL);
        }
        MV_LOGE("mlan: bring-up failed at %s (status %d) after %u completed "
                "step(s); MAC_CONTROL %s, so the radio stays off",
                (failed != NULL) ? failed : "an unknown step", (int)status,
                (unsigned)result.steps_done,
                ((unsigned)result.steps_done >=
                 (unsigned)MV_BRINGUP_STEP_MAC_CONTROL)
                    ? "was sent"
                    : "was not sent");
        return false;
    }

    if (result.steps_done < (uint8_t)MV_BRINGUP_STEP_MAC_CONTROL) {
        /*
         * mv_bringup() returning MV_OK already implies all six steps ran; check
         * it anyway rather than trusting two things at once.
         */
        MV_LOGE("mlan: mv_bringup() reported success after only %u step(s)",
                (unsigned)result.steps_done);
        return false;
    }

    fHwSpec = result.hw_spec;
    fHaveHwSpec = true;

    memcpy(fMacAddr, fHwSpec.mac, sizeof(fMacAddr));
    uint8_t macOr = (uint8_t)(fMacAddr[0] | fMacAddr[1] | fMacAddr[2] |
                              fMacAddr[3] | fMacAddr[4] | fMacAddr[5]);
    bool multicast = (fMacAddr[0] & 0x01u) != 0;
    if (macOr == 0 || multicast) {
        MV_LOGE("mlan: firmware reported an unusable MAC address "
                "%02x:%02x:%02x:%02x:%02x:%02x",
                fMacAddr[0], fMacAddr[1], fMacAddr[2], fMacAddr[3],
                fMacAddr[4], fMacAddr[5]);
        return false;
    }
    fMacValid = true;

    /*
     * getHardwareAddress() publishes this address when the family attaches the
     * interface, which is why the interface can appear with the address the
     * firmware owns rather than a locally invented one.
     */
    MV_LOGI("mlan: firmware %u.%u.%u.%u, mac %02x:%02x:%02x:%02x:%02x:%02x, "
            "antennas %u, region %u, %u step(s) done, radio on",
            fHwSpec.fw_release[0], fHwSpec.fw_release[1], fHwSpec.fw_release[2],
            fHwSpec.fw_release[3], fMacAddr[0], fMacAddr[1], fMacAddr[2],
            fMacAddr[3], fMacAddr[4], fMacAddr[5],
            (unsigned)fHwSpec.num_of_antenna, (unsigned)fHwSpec.region_code,
            (unsigned)result.steps_done);

    fHwReady = true;
    fRadioOn = true;

    /*
     * The station machine needs the MAC address for the PTK derivation, so it
     * is initialised here, after GET_HW_SPEC, and not in init().  A failure is
     * fatal for bring-up: without it the driver could scan but never connect,
     * and "connected" is the only state worth publishing.
     */
    if (!initStation()) {
        MV_LOGE("mlan: the station state machine could not be initialised; "
                "refusing to finish bring-up");
        fHwReady = false;
        fRadioOn = false;
        return false;
    }

    if (fTimer != NULL) {
        if (fTimer->setTimeout(MV_STATION_TICK_MS) != kIOReturnSuccess) {
            MV_LOGW("timer: could not arm the station tick; timeouts will not "
                    "fire");
        }
    }
    return true;
}

/*
 * Rings are quiesced, not reprogrammed: there is no runtime MAC_CONTROL in this
 * driver (it lives inside mv_bringup()), so after this the firmware still owns
 * the ring addresses it was given.  That is why the interrupt must already be
 * masked and why the DMA has to stay mapped until the device is closed -- both
 * of which teardown() guarantees before freeDma() runs.
 */
void MarvellAirPort::shutdownRings(void)
{
    fDataPathEnabled = false;
    fTxRingReady = false;
    fRxRingReady = false;
    fEvtRingReady = false;
    fRingsProgrammed = false;
}

void MarvellAirPort::teardown(void)
{
    /*
     * SAFETY: This function is idempotent and can be called multiple times
     * or even when initialization is incomplete. Each resource is checked
     * before cleanup and cleared after release to prevent double-free.
     */
    MV_LOGI("teardown: beginning shutdown sequence");
    
    if (fInterrupt != NULL) {
        MV_LOGI("teardown: disabling interrupt");
        fInterrupt->disable();
    }
    
    /*
     * The tick must stop before the rings and the command transport go away:
     * mv_station_tick() may decide to re-scan or to install keys, and both run
     * commands.  cancelTimeout() only guarantees no *new* timer for a timer
     * event source on this work loop; this function also runs on the work loop
     * (from stop()), so no tick can be in flight while it is cancelled.
     */
    if (fTimer != NULL) {
        MV_LOGI("teardown: canceling timer");
        fTimer->cancelTimeout();
    }

    /* Stops the radio, shuts the firmware down and frees every DMA block. */
    MV_LOGI("teardown: stopping DMA");
    (void)stopDMA();

    if (fTimer != NULL) {
        if (fWorkLoop != NULL) {
            MV_LOGI("teardown: removing timer from work loop");
            fWorkLoop->removeEventSource(fTimer);
        }
        fTimer->release();
        fTimer = NULL;
    }
    
    if (fInterrupt != NULL) {
        if (fWorkLoop != NULL) {
            MV_LOGI("teardown: removing interrupt from work loop");
            fWorkLoop->removeEventSource(fInterrupt);
        }
        fInterrupt->release();
        fInterrupt = NULL;
    }
    
    if (fGate != NULL) {
        if (fWorkLoop != NULL) {
            MV_LOGI("teardown: removing gate from work loop");
            fWorkLoop->removeEventSource(fGate);
        }
        fGate->release();
        fGate = NULL;
    }
    
    if (fHardware != NULL) {
        MV_LOGI("teardown: releasing hardware layer");
        fHardware->release();
        fHardware = NULL;
    }
    
    if (fProviderOpen && fProvider != NULL) {
        /* PRIVATE: IOService::close(IOService *) */
        MV_LOGI("teardown: closing PCI provider");
        fProvider->close(this);
        fProviderOpen = false;
    }
    
    fInterface = NULL;
    fLink.attach(NULL);
    
    MV_LOGI("teardown: shutdown complete");
}

SInt32 MarvellAirPort::stopDMA(void)
{
    if (fDmaFreed) {
        return kIOReturnSuccess;
    }

    /*
     * Mask first: the rings are about to stop being drained and then freed, and
     * an interrupt between those two points would run mv_rx_next() on memory
     * that is about to be unmapped.
     */
    if (fInterrupt != NULL) {
        fInterrupt->disable();
    }

    /*
     * Tear the station down while the transport still works: reset() publishes
     * the link down and, if it is associated, deauthenticates with reason 3.
     * After shutdownRings() and freeDma() neither is possible any more.
     */
    if (fStationReady) {
        mv_station_reset(&fStation);
        fStationReady = false;
    }
    fDataPathEnabled = false;

    /* Both rings stop being served here; the firmware is not told to stop
     * using them because there is no runtime MAC_CONTROL in this driver,
     * which is why the DMA below stays mapped until the device is closed. */
    if (fRingsProgrammed) {
        uint32_t txSent = fTxRing.sent;
        uint32_t txDone = fTxRing.completed;
        MV_LOGI("stop: quiescing rings (tx %u sent / %u completed, rx %u "
                "received / %u dropped, evt %u)",
                (unsigned)txSent, (unsigned)txDone, (unsigned)fRxRing.received,
                (unsigned)fRxRing.dropped, (unsigned)fEvtRing.events);
        shutdownRings();
    }

    /* Best effort: tell the firmware to shut down while the transport works. */
    if (fHwReady && fTransportUp && fGate != NULL) {
        uint8_t command[64];
        int built = mv_cmd_func_shutdown(command, sizeof(command), 0);
        if (built > 0) {
            if (submitBuilt(command, built, NULL, 0, NULL) != MV_OK) {
                MV_LOGW("stop: FUNC_SHUTDOWN was not acknowledged");
            }
        } else {
            MV_LOGW("stop: mv_cmd_func_shutdown() failed (%d)", built);
        }
    }

    fHwReady = false;
    fRadioOn = false;
    fDataPathEnabled = false;
    freeDma();
    return kIOReturnSuccess;
}

/* ---------------------------------------------------------------------- */
/* 4. Command transport and interrupt                                     */
/* ---------------------------------------------------------------------- */

struct mv_gate_send {
    uint16_t command;
    const void *body;
    uint16_t bodyLength;
    void *response;
    uint32_t responseCapacity;
    uint32_t responseLength;
    mv_status_t status;
};

IOReturn MarvellAirPort::gateNoopAction(OSObject *owner, void *arg0, void *arg1,
                                        void *arg2, void *arg3)
{
    (void)owner;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::gateSendAction(OSObject *owner, void *arg0, void *arg1,
                                        void *arg2, void *arg3)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;

    MarvellAirPort *self = OSDynamicCast(MarvellAirPort, owner);
    mv_gate_send *request = (mv_gate_send *)arg0;
    if (self == NULL || request == NULL) {
        return kIOReturnBadArgument;
    }

    bool saved = self->fInContext;
    self->fInContext = true;
    request->status = mv_dev_send(&self->fDev, request->command,
                                  request->body, request->bodyLength,
                                  request->response,
                                  request->responseCapacity,
                                  &request->responseLength);
    self->fInContext = saved;
    self->fCmdCount++;
    if (request->status != MV_OK) {
        self->fCmdErrors++;
    }
    return kIOReturnSuccess;
}

mv_status_t MarvellAirPort::sendCommand(uint16_t command, const void *body,
                                        uint16_t bodyLength, void *response,
                                        uint32_t responseCapacity,
                                        uint32_t *responseLength)
{
    if (!fTransportUp || fGate == NULL || fHardware == NULL) {
        MV_LOGE("cmd: transport is not up (command %#x)", (unsigned)command);
        return MV_ESTATE;
    }

    mv_gate_send request;
    memset(&request, 0, sizeof(request));
    request.command = command;
    request.body = body;
    request.bodyLength = bodyLength;
    request.response = response;
    request.responseCapacity = responseCapacity;
    request.status = MV_ESTATE;

    IOReturn result = kIOReturnSuccess;
    if (fInContext) {
        /*
         * Already on the work loop inside our own action (the RX path sending a
         * handshake reply, for instance).  Blocking on the gate here would wait
         * for a gate held by this very thread, so the transport is called
         * directly: nothing else can be using it at this point, which is the
         * same guarantee the gate provides.
         */
        result = gateSendAction(this, &request, NULL, NULL, NULL);
    } else {
        result = fGate->runAction(&MarvellAirPort::gateSendAction, &request);
    }
    if (result != kIOReturnSuccess) {
        MV_LOGE("cmd: command gate refused %#x", (unsigned)command);
        return MV_ESTATE;
    }
    if (request.status != MV_OK) {
        MV_LOGD("cmd: %#x failed with %d", (unsigned)command,
                (int)request.status);
        return request.status;
    }
    if (responseLength != NULL) {
        *responseLength = request.responseLength;
    }
    return MV_OK;
}

mv_status_t MarvellAirPort::submitBuilt(const uint8_t *built, int builtLength,
                                        void *response, uint32_t responseCapacity,
                                        uint32_t *responseLength)
{
    if (built == NULL || builtLength < MV_CMD_HDR_LEN ||
        builtLength > (int)0xffff) {
        return MV_EINVAL;
    }

    /*
     * The mv_cmd_* builders return a complete command (header + body), while
     * mv_dev_send() writes the header itself and takes only the body.  The
     * builder's sequence number is therefore irrelevant; mv_dev_send() assigns
     * one from mv_dev_next_seq().  The *response* keeps its header: callers
     * skip MV_CMD_HDR_LEN bytes before parsing a payload.
     */
    mv_cmd_hdr_t header;
    memset(&header, 0, sizeof(header));
    /* mv_cmd_hdr_read() has no failure mode: builtLength was checked above. */
    mv_cmd_hdr_read(built, &header);

    uint16_t bodyLength = (uint16_t)(builtLength - MV_CMD_HDR_LEN);
    return sendCommand(header.command, built + MV_CMD_HDR_LEN, bodyLength,
                       response, responseCapacity, responseLength);
}

void MarvellAirPort::interruptAction(OSObject *owner,
                                     IOInterruptEventSource *source, int count)
{
    (void)source;
    (void)count;
    MarvellAirPort *self = OSDynamicCast(MarvellAirPort, owner);
    if (self != NULL) {
        bool saved = self->fInContext;
        self->fInContext = true;
        self->handleInterrupt();
        self->fInContext = saved;
    }
}

void MarvellAirPort::handleInterrupt(void)
{
    if (fHardware == NULL || !fHardware->barMapped()) {
        return;
    }

    uint32_t status = 0;
    if (mv_hw_read32(fHardware->hw(), MV_REG_HOST_INT_STATUS, &status) !=
        MV_OK) {
        return;
    }
    fIrqCount++;

    uint32_t pending = status & MV_HOST_INTR_MASK;
    if (pending == 0) {
        return;
    }

    /*
     * Bit -> ring mapping, taken from the reference driver's interrupt
     * dispatch (_src/pcie.c:2536-2553):
     *   UPLD_RDY   -> mwifiex_pcie_process_recv_data()    (RX ring has frames)
     *   DNLD_DONE  -> mwifiex_pcie_send_data_complete()   (TX ring has completions)
     *   EVENT_RDY  -> mwifiex_pcie_process_event_ready()  (event ring)
     *   CMD_DONE   -> mwifiex_pcie_process_cmd_complete() (mv_dev_send polls it)
     *
     * Status bits stay set until they are acknowledged, so the order here is
     * drain first and ack afterwards: acking first would let the firmware raise
     * the same bit again while the drain is still running and lose it on the
     * next read.
     */
    uint32_t acknowledged = 0;

    if ((pending & MV_HOST_INTR_CMD_DONE) != 0) {
        /*
         * Deliberately not acknowledged here: mv_dev_send() polls this bit,
         * reads CMD_SIZE and only then acks it.  Acking in the handler would
         * race the polling command path (the handler runs on the work loop
         * while start()/sendCommand() may be on another thread) and make the
         * command time out with its response already sitting in the buffer.
         */
        MV_LOGD("irq: command done (left for mv_dev_send)");
    }

    if ((pending & MV_HOST_INTR_UPLD_RDY) != 0) {
        acknowledged |= MV_HOST_INTR_UPLD_RDY;
        drainRx();
    }

    if ((pending & MV_HOST_INTR_DNLD_DONE) != 0) {
        acknowledged |= MV_HOST_INTR_DNLD_DONE;
        drainTxComplete();
    }

    if ((pending & MV_HOST_INTR_EVENT_RDY) != 0) {
        acknowledged |= MV_HOST_INTR_EVENT_RDY;
        drainEvents();
    }

    if (acknowledged != 0) {
        if (mv_dev_ack_int(&fDev, acknowledged) != MV_OK) {
            MV_LOGW("irq: could not ack status %#x", (unsigned)acknowledged);
        }
    }
}

/* ---------------------------------------------------------------------- */
/* 4b. The data path: RX drain, TX completion, events                     */
/* ---------------------------------------------------------------------- */

void MarvellAirPort::countRxDrop(const char *reason)
{
    fRxDropped++;
    if (!fRxDropWarned) {
        MV_LOGW("rx: dropping frames (%s); further drops are counted silently",
                reason);
        fRxDropWarned = true;
    }
}

void MarvellAirPort::drainTxComplete(void)
{
    if (!fTxRingReady) {
        return;
    }

    uint32_t completed = 0;
    mv_status_t status = mv_tx_ring_complete(&fTxRing, &completed);
    if (status != MV_OK) {
        MV_LOGW("tx: mv_tx_ring_complete() failed (%d)", (int)status);
        return;
    }
    if (completed != 0) {
        MV_LOGD("tx: %u frame(s) completed", (unsigned)completed);
    }
}

/*
 * RX: pull one frame at a time out of the ring, hand it to the 802.11
 * interface, and release the buffer before fetching the next one (the core
 * refuses to fetch while a frame is outstanding, which is what makes the
 * borrow safe).
 *
 * Frames are dropped -- counted, with the first one logged -- when there is no
 * interface, when the data path is disabled, or when the link is not up: a
 * frame delivered for a BSSID the stack does not believe in is worse than a
 * dropped frame, because it would make an unrelated interface see traffic.
 */
void MarvellAirPort::drainRx(void)
{
    if (!fRxRingReady) {
        return;
    }

    /*
     * Bounded by the ring size: the firmware can have at most that many frames
     * queued, and an unbounded loop here would monopolise the work loop if the
     * ring state ever got out of step.
     */
    for (uint32_t guard = 0; guard < MV_RX_RING_SIZE; guard++) {
        const uint8_t *frame = NULL;
        size_t length = 0;

        int fetched = mv_rx_next(&fRxRing, &frame, &length);
        if (fetched == 0) {
            return;
        }
        if (fetched == MV_EAGAIN) {
            /*
             * A previous frame was not released: that is a bug in this file,
             * not a device condition.  Stop rather than release somebody
             * else's buffer.
             */
            MV_LOGE("rx: mv_rx_next() reports an unreleased frame; stopping "
                    "the drain");
            return;
        }
        if (fetched < 0) {
            MV_LOGW("rx: mv_rx_next() failed (%d)", fetched);
            return;
        }

        (void)deliverRxFrame(frame, length);

        if (mv_rx_ring_release(&fRxRing) != MV_OK) {
            MV_LOGW("rx: mv_rx_ring_release() failed");
            return;
        }
    }
}

/*
 * Returns true when the frame was consumed (delivered to the stack or to the
 * 802.1X handshake), false when it was dropped.  The ring release is the
 * caller's job either way.
 */
bool MarvellAirPort::deliverRxFrame(const uint8_t *frame, size_t length)
{
    if (frame == NULL) {
        countRxDrop("NULL frame pointer");
        return false;
    }
    if (length < MV_ETHERNET_HDR_LEN) {
        countRxDrop("runt");
        return false;
    }

    uint16_t etherType =
        (uint16_t)(((uint16_t)frame[12] << 8) | (uint16_t)frame[13]);

    /*
     * EAPOL never goes to the stack: Apple's supplicant is not used
     * (useAppleRSNSupplicant() returns false), so the 4-way handshake belongs
     * to the station machine and this is where its frames are fed in.
     *
     * Two checks before the frame reaches the machine, for reasons that are
     * about security rather than tidiness: the source address must be the
     * BSSID the machine selected (otherwise anyone on a nearby BSS could
     * inject message 1 and force a downgrade or a replay), and the machine must
     * be in a state where EAPOL is expected at all.
     */
    if (etherType == MV_ETHERTYPE_EAPOL) {
        if (!fStationReady) {
            countRxDrop("EAPOL before the station exists");
            return false;
        }
        if (fStation.state != MV_STATION_HANDSHAKING &&
            fStation.state != MV_STATION_CONNECTED) {
            MV_LOGD("station: EAPOL while %s; ignored",
                    mv_station_state_name(fStation.state));
            return true;
        }
        if (memcmp(frame + APPLE80211_ADDR_LEN, fStation.params.bssid,
                   APPLE80211_ADDR_LEN) != 0) {
            MV_LOGW("station: EAPOL from a source other than the selected "
                    "BSSID; ignored");
            return true;
        }

        mv_status_t status =
            mv_station_rx_eapol(&fStation, frame + MV_ETHERNET_HDR_LEN,
                                length - MV_ETHERNET_HDR_LEN);
        if (status != MV_OK) {
            MV_LOGW("station: mv_station_rx_eapol() rejected a %u-byte frame "
                    "(%d, state %s)",
                    (unsigned)(length - MV_ETHERNET_HDR_LEN), (int)status,
                    mv_station_state_name(fStation.state));
        }
        return true;
    }

    if (fInterface == NULL) {
        countRxDrop("no interface");
        return false;
    }
    if (!fDataPathEnabled) {
        countRxDrop("data path disabled");
        return false;
    }
    if (!fLink.linkIsUp()) {
        countRxDrop("link is down");
        return false;
    }

    mbuf_t packet = NULL;
    /* PRIVATE: mbuf_get(errno_t, mbuf_type_t, mbuf_t *) (<sys/kpi_mbuf.h>) */
    if (mbuf_get(MBUF_DONTWAIT, MBUF_TYPE_DATA, &packet) != 0 ||
        packet == NULL) {
        countRxDrop("no mbuf");
        return false;
    }
    /* PRIVATE: mbuf_copyback() (<sys/kpi_mbuf.h>) */
    if (mbuf_copyback(packet, 0, (size_t)length, frame, MBUF_DONTWAIT) != 0) {
        countRxDrop("mbuf_copyback failed");
        mbuf_freem(packet);
        return false;
    }

    /*
     * injectRxPacket() takes ownership of the mbuf (IO80211Interface::inputPacket
     * consumes it), so there is nothing to release here.
     */
    (void)fLink.injectRxPacket(packet, (UInt32)length);
    fRxDelivered++;
    return true;
}

/* Sends an already framed 802.1X frame (Ethernet header included). */
bool MarvellAirPort::transmitEapol(const uint8_t *frame, size_t length)
{
    if (frame == NULL) {
        MV_LOGE("station: transmitEapol called with NULL frame pointer");
        return false;
    }
    if (!fTxRingReady || !fDataPathEnabled) {
        MV_LOGW("station: cannot send a %u byte EAPOL frame: the data path is "
                "down",
                (unsigned)length);
        return false;
    }
    if (length == 0 || length > MV_TX_STAGING_SIZE) {
        MV_LOGW("station: %u bytes is not a frame this driver can send",
                (unsigned)length);
        return false;
    }

    memcpy(fTxStaging.virt, frame, length);
    mv_status_t status = mv_tx_send_frame(&fTxRing,
                                          (const uint8_t *)fTxStaging.virt,
                                          length);
    if (status != MV_OK) {
        MV_LOGW("station: EAPOL send failed (%d)", (int)status);
        fTxDropped++;
        return false;
    }
    fTxSent++;
    return true;
}

/* ---------------------------------------------------------------------- */
/* 4c. The station state machine (mv_station.h)                           */
/* ---------------------------------------------------------------------- */

/*
 * The vtable the machine drives.  Every entry is a static member, so the
 * function-pointer types match exactly, and every one of them runs on the work
 * loop thread: the tick timer, the interrupt delegate or a command-gate action.
 * That is what makes sendCommand()'s in-context shortcut safe -- see fInContext
 * in MarvellAirPort.hpp.
 *
 * None of these ops calls back into the machine.  The machine is explicitly not
 * reentrant (include/marvell/mv_station.h, "ops must not call back"), and the
 * asynchronous results it expects -- scan_done(), assoc_result(), rx_eapol(),
 * tick(), link_lost() -- are issued by the kext from its own code.
 */
const mv_station_ops_t MarvellAirPort::sStationOps = {
    &MarvellAirPort::stationScan,
    &MarvellAirPort::stationAssociate,
    &MarvellAirPort::stationSendEapol,
    &MarvellAirPort::stationInstallPtk,
    &MarvellAirPort::stationInstallGtk,
    &MarvellAirPort::stationSetLink,
    &MarvellAirPort::stationDisconnect,
    &MarvellAirPort::stationNow,
    &MarvellAirPort::stationRandom,
};

/*
 * Called once, from mlanBringup() after GET_HW_SPEC: the machine needs the
 * station MAC as the supplicant address of the PTK derivation, and a MAC that
 * is zero or multicast would make every key wrong, so this cannot happen
 * before fMacValid.
 */
bool MarvellAirPort::initStation(void)
{
    mv_station_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ctx = this;
    memcpy(cfg.station_mac, fMacAddr, sizeof(cfg.station_mac));
    cfg.listen_interval = MV_STATION_LISTEN_INTERVAL;

    mv_status_t status = mv_station_init(&fStation, &sStationOps, &cfg);
    if (status != MV_OK) {
        MV_LOGE("station: mv_station_init() failed (%d)", (int)status);
        return false;
    }

    fStationReady = true;
    MV_LOGI("station: state machine ready (station %02x:%02x:%02x:%02x:%02x:%02x)",
            fMacAddr[0], fMacAddr[1], fMacAddr[2], fMacAddr[3], fMacAddr[4],
            fMacAddr[5]);
    return true;
}

/*
 * The tick.  IOTimerEventSource::setTimeout() is called before the work so a
 * failed tick never stops the clock; the machine's own deadlines are in its
 * state, so a skipped tick only delays a timeout instead of losing it.
 */
void MarvellAirPort::timerAction(OSObject *owner, IOTimerEventSource *timer)
{
    MarvellAirPort *self = OSDynamicCast(MarvellAirPort, owner);
    if (self == NULL) {
        return;
    }
    if (timer != NULL) {
        (void)timer->setTimeout(MV_STATION_TICK_MS);
    }
    if (!self->fStationReady) {
        /*
         * The timer is armed as soon as the work loop exists, which is before
         * the firmware is up, so ticks before bring-up are expected and
         * cheap.
         */
        return;
    }

    bool saved = self->fInContext;
    self->fInContext = true;
    mv_status_t status = mv_station_tick(&self->fStation, self->stationNowMs());
    self->fInContext = saved;

    if (status != MV_OK) {
        MV_LOGD("station: tick returned %d (state %s)", (int)status,
                mv_station_state_name(self->fStation.state));
    }
}

/* Milliseconds since boot, from the monotonic clock the machine expects. */
uint32_t MarvellAirPort::stationNowMs(void) const
{
    /* PRIVATE: mach_absolute_time() (<kern/clock.h>) */
    uint64_t ticks = mach_absolute_time();
    /* PRIVATE: absolutetime_to_nanoseconds() (<kern/clock.h>) */
    uint64_t nanoseconds = 0;
    absolutetime_to_nanoseconds(ticks, &nanoseconds);
    return (uint32_t)(nanoseconds / 1000000ull);
}

uint32_t MarvellAirPort::stationNow(void *context)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL) {
        return 0;
    }
    return self->stationNowMs();
}

/*
 * SNonce source.  A predictable SNonce breaks WPA2 (the nonce is what keeps the
 * CCMP keystream from repeating under one PTK), so this is the kernel CSPRNG
 * and not a counter mixed with the clock: the earlier version of this file did
 * the latter and was wrong.
 *
 * PRIVATE: read_random(void *, unsigned int) -- the KXN entropy KPI declared in
 *          <kern/random.h>, which is not part of the vendored tree.  The
 *          prototype is written out at the top of this file; README.md,
 *          "Not verified", records that a Mac build must confirm it, and
 *          scripts/build-kext.sh does not link a stub for it.
 */
void MarvellAirPort::stationRandom(void *context, uint8_t *out, size_t length)
{
    (void)context;
    if (out == NULL || length == 0) {
        return;
    }
    read_random(out, (unsigned int)length);
}

/*
 * Scan op: the same channel-by-channel sweep the SCAN_REQ ioctl uses, on every
 * channel this driver advertises, directed at the SSID the machine asked for.
 * The result cache is reset here because this scan replaces it -- SCAN_RESULT
 * reports what the last scan saw, and it must not mix two scans.
 *
 * The machine consumes the list in mv_station_scan_done(), which the caller
 * issues after mv_station_connect() returns; this op deliberately does not
 * call it (see the note on sStationOps).
 */
mv_status_t MarvellAirPort::stationScan(void *context, const uint8_t *ssid,
                                        uint8_t ssidLength)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL) {
        return MV_EINVAL;
    }
    if (!self->fHwReady || !self->fRingsProgrammed) {
        MV_LOGW("station: scan requested before the device is ready");
        return MV_ESTATE;
    }

    uint8_t channels[kChannelCount];
    uint32_t count = 0;
    for (uint32_t i = 0; i < kChannelCount; i++) {
        channels[count++] = kChannels[i].channel;
    }
    if (count == 0) {
        MV_LOGE("station: no scannable channels");
        return MV_ESTATE;
    }

    self->fScanCount = 0;
    self->fScanCursor = 0;
    memset(self->fScanResults, 0, sizeof(self->fScanResults));

    MV_LOGI("station: scanning for \"%.*s\" on %u channel(s)",
            (int)ssidLength, (const char *)ssid, (unsigned)count);

    if (!self->scanChannels(channels, count, ssid, ssidLength)) {
        MV_LOGW("station: the channel sweep failed");
        return MV_EIO;
    }

    self->buildStationScanList();
    MV_LOGI("station: sweep done, %u BSS(es) for selection",
            (unsigned)self->fStationBssCount);
    return MV_OK;
}

/*
 * Copies the cached scan results into the mv_bss_t array the machine's selector
 * reads.  The IEs stay in fScanResults[] and are only borrowed: the machine
 * parses them inside mv_station_scan_done(), which runs before the next scan
 * can overwrite them.
 */
void MarvellAirPort::buildStationScanList(void)
{
    fStationBssCount = 0;

    uint32_t count = fScanCount;
    if (count > (uint32_t)MV_SCAN_MAX_AP) {
        count = (uint32_t)MV_SCAN_MAX_AP;
    }

    for (uint32_t i = 0; i < count; i++) {
        const mv_scan_entry &entry = fScanResults[i];

        mv_bss_t &bss = fStationBss[fStationBssCount];
        memset(&bss, 0, sizeof(bss));
        memcpy(bss.bssid, entry.bssid, sizeof(bss.bssid));
        memcpy(bss.ssid, entry.ssid, sizeof(bss.ssid));
        bss.ssid_len = entry.ssid_len;
        bss.rssi = entry.rssi;
        bss.channel = entry.channel;
        bss.band = entry.band;
        bss.beacon_period = entry.beacon_period;
        bss.cap_info = entry.cap_info;
        /*
         * The parser derives this from the IBSS capability bit
         * (src/core/mv_scan.c:318); the selector refuses IBSS networks, so
         * carrying the real value is what makes that refusal work.
         */
        bss.bss_type = entry.ibss ? 1u : 0u;
        bss.ie = entry.ie;
        bss.ie_len = entry.ie_len;

        fStationBssCount++;
    }
}

/*
 * Associate op.  The machine has already built and validated the parameters
 * (mv_station.c:301-326): BSSID, SSID, channel, radio type, capability bits,
 * listen interval, beacon period, DTIM, auth type, the rate set pointer and the
 * WPA2 flag.  This op sends them and keeps the firmware's answer for
 * mv_station_assoc_result(), which the caller issues once the machine is out of
 * this call again.
 */
mv_status_t MarvellAirPort::stationAssociate(void *context, const mv_bss_t *bss,
                                             const mv_assoc_params_t *params)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL || bss == NULL || params == NULL) {
        return MV_EINVAL;
    }

    MV_LOGI("station: associating with %02x:%02x:%02x:%02x:%02x:%02x on "
            "channel %u",
            bss->bssid[0], bss->bssid[1], bss->bssid[2], bss->bssid[3],
            bss->bssid[4], bss->bssid[5], (unsigned)params->channel);

    self->mirrorAssocParams(params);

    uint16_t status = 0;
    uint16_t aid = 0;
    int rc = self->sendAssociateCommand(params, &status, &aid);
    if (rc < 0) {
        /*
         * The command itself failed: no association result exists, so the
         * machine has to fail the attempt (assoc_errors) rather than wait for
         * one.
         */
        return MV_EIO;
    }

    self->fAssocStatus = status;
    self->fAssocAid = aid;
    self->fAssocPending = true;
    return MV_OK;
}

mv_status_t MarvellAirPort::stationSendEapol(void *context,
                                             const uint8_t *frame, size_t len)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL || frame == NULL) {
        return MV_EINVAL;
    }
    return self->transmitEapol(frame, len) ? MV_OK : MV_EIO;
}

/*
 * Key installation.  The firmware's acknowledgement is the only thing that
 * makes keys "installed": a nonzero result aborts the connection with
 * KEY_INSTALL_FAILED instead of publishing a link that cannot carry traffic.
 */
mv_status_t MarvellAirPort::stationInstallPtk(void *context,
                                              const uint8_t peer[6],
                                              const uint8_t *key,
                                              uint8_t keyLength,
                                              const uint8_t pn[8])
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL || peer == NULL || key == NULL) {
        return MV_EINVAL;
    }
    if (keyLength != (uint8_t)MV_KEY_LEN_CCMP) {
        MV_LOGE("station: PTK is %u bytes, and only CCMP (%u) is supported",
                (unsigned)keyLength, (unsigned)MV_KEY_LEN_CCMP);
        return MV_EINVAL;
    }

    uint8_t command[MV_CMD_KEY_MATERIAL_LEN];
    int built = mv_cmd_key_material_ptk(command, sizeof(command), 0, peer, 0,
                                        key, keyLength, pn);
    if (built <= 0) {
        MV_LOGE("station: mv_cmd_key_material_ptk() failed (%d)", built);
        return MV_EIO;
    }
    if (self->submitBuilt(command, built, NULL, 0, NULL) != MV_OK) {
        MV_LOGE("station: the firmware rejected the PTK");
        return MV_EIO;
    }

    self->fKeysInstalled++;
    MV_LOGI("station: PTK installed for %02x:%02x:%02x:%02x:%02x:%02x",
            peer[0], peer[1], peer[2], peer[3], peer[4], peer[5]);
    return MV_OK;
}

mv_status_t MarvellAirPort::stationInstallGtk(void *context, uint8_t keyIndex,
                                              const uint8_t *key,
                                              uint8_t keyLength,
                                              const uint8_t pn[8])
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL || key == NULL) {
        return MV_EINVAL;
    }
    if (keyLength != (uint8_t)MV_KEY_LEN_CCMP) {
        MV_LOGE("station: GTK %u is %u bytes, and only CCMP (%u) is supported",
                (unsigned)keyIndex, (unsigned)keyLength,
                (unsigned)MV_KEY_LEN_CCMP);
        return MV_EINVAL;
    }

    uint8_t command[MV_CMD_KEY_MATERIAL_LEN];
    int built = mv_cmd_key_material_gtk(command, sizeof(command), 0, keyIndex,
                                        key, keyLength, pn);
    if (built <= 0) {
        MV_LOGE("station: mv_cmd_key_material_gtk() failed (%d)", built);
        return MV_EIO;
    }
    if (self->submitBuilt(command, built, NULL, 0, NULL) != MV_OK) {
        MV_LOGE("station: the firmware rejected GTK %u", (unsigned)keyIndex);
        return MV_EIO;
    }

    self->fKeysInstalled++;
    MV_LOGI("station: GTK %u installed (%u bytes)", (unsigned)keyIndex,
            (unsigned)keyLength);
    return MV_OK;
}

/*
 * The only place that publishes the link.  The machine calls this exactly once
 * per connection, after M4 has gone out and both keys have been accepted, so a
 * failure here is reported back as LINK_FAILED instead of being swallowed.
 */
mv_status_t MarvellAirPort::stationSetLink(void *context, bool up,
                                          mv_station_reason_t reason)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL) {
        return MV_EINVAL;
    }

    if (!up) {
        MV_LOGI("station: link down (%s)", mv_station_reason_name(reason));
        self->publishLinkDown();
        return MV_OK;
    }

    if (!self->publishLinkUp()) {
        return MV_EIO;
    }
    self->fDataLinkUp = true;
    MV_LOGI("station: link up (%s)", mv_station_reason_name(reason));
    return MV_OK;
}

/*
 * Called by the machine when it gives up on an association (and by
 * mv_station_reset()).  Deauthenticating is the firmware's job and it may
 * legitimately have nothing to do -- the AP may already have dropped us -- so a
 * failed DEAUTHENTICATE is reported as a failure for the counters but the link
 * is brought down regardless.
 */
mv_status_t MarvellAirPort::stationDisconnect(void *context,
                                              mv_station_reason_t reason)
{
    MarvellAirPort *self = (MarvellAirPort *)context;
    if (self == NULL) {
        return MV_EINVAL;
    }

    bool deauthenticated = true;
    if (self->fAssocBSSIDValid) {
        deauthenticated = self->sendDeauthenticate(3 /* station leaving */);
        if (!deauthenticated) {
            MV_LOGW("station: DEAUTHENTICATE was not acknowledged (%s)",
                    mv_station_reason_name(reason));
        }
    }

    self->publishLinkDown();
    self->clearAssocState();
    MV_LOGI("station: disconnected (%s)", mv_station_reason_name(reason));
    return deauthenticated ? MV_OK : MV_EIO;
}

void MarvellAirPort::drainEvents(void)
{
    if (!fEvtRingReady) {
        return;
    }

    for (uint32_t guard = 0; guard < MV_EVT_RING_SIZE; guard++) {
        mv_evt_t event;
        memset(&event, 0, sizeof(event));

        int fetched = mv_evt_ring_next(&fEvtRing, &event);
        if (fetched == 0) {
            return;
        }
        if (fetched == MV_EAGAIN) {
            MV_LOGE("evt: an event is still unreleased; stopping the drain");
            return;
        }
        if (fetched < 0) {
            MV_LOGW("evt: mv_evt_ring_next() failed (%d)", fetched);
            return;
        }

        fEvtCount++;
        handleEvent(event);

        if (mv_evt_ring_release(&fEvtRing) != MV_OK) {
            MV_LOGW("evt: mv_evt_ring_release() failed");
            return;
        }
    }
}

void MarvellAirPort::handleEvent(const mv_evt_t &event)
{
    fLastEventLogged = event.cause;

    switch (event.cause) {
    case MV_EVT_SCAN_COMPLETE:
        /*
         * Informational: the scan results already arrived in the 802_11_SCAN
         * command response (storeScanResponse()), which is the single source
         * this driver trusts.  The event carries the same information for
         * firmware-initiated scans, which this driver does not start.
         */
        MV_LOGI("evt: scan complete (id %u)", (unsigned)event.id);
        break;

    case MV_EVT_LINK_LOST:
        MV_LOGW("evt: link lost (id %u)", (unsigned)event.id);
        stationLinkLost(MV_STATION_REASON_LINK_LOST);
        break;

    case MV_EVT_DEAUTHENTICATED:
        /*
         * The AP threw us out.  The machine treats this like a lost link: the
         * link goes down, a reconnect is scheduled, and the backoff is the
         * machine's, not a second timer in this file.
         */
        MV_LOGW("evt: deauthenticated by the AP (id %u)", (unsigned)event.id);
        stationLinkLost(MV_STATION_REASON_LINK_LOST);
        break;

    case MV_EVT_DISASSOCIATED:
        MV_LOGW("evt: disassociated (id %u)", (unsigned)event.id);
        stationLinkLost(MV_STATION_REASON_LINK_LOST);
        break;

    case MV_EVT_PS_AWAKE:
    case MV_EVT_PS_SLEEP:
        /* STA power save is not implemented (mv_bringup() asks for none). */
        MV_LOGD("evt: power state change (cause %#x)", (unsigned)event.cause);
        break;

    default:
        MV_LOGD("evt: cause %#x id %u (%u body bytes) is not handled",
                (unsigned)event.cause, (unsigned)event.id,
                (unsigned)event.body_len);
        break;
    }
}

/*
 * Firmware-reported link loss.  The machine keeps the SSID, the PMK and the
 * retry budget, so the reconnect is scheduled by mv_station_link_lost() and
 * executed by the tick -- this function must not start a scan of its own, or
 * two reconnects would race.
 */
void MarvellAirPort::stationLinkLost(mv_station_reason_t reason)
{
    if (!fStationReady) {
        return;
    }
    mv_status_t status = mv_station_link_lost(&fStation, reason);
    if (status != MV_OK) {
        MV_LOGD("station: link_lost() returned %d (state %s)", (int)status,
                mv_station_state_name(fStation.state));
    }
}

/* ---------------------------------------------------------------------- */
/* 5. IONetworkController surface                                         */
/* ---------------------------------------------------------------------- */
/* 5. IONetworkController surface                                         */
/* ---------------------------------------------------------------------- */

/*
 * The interface object is the family's, not ours.
 *
 * A subclass would put an undefined __ZN16IO80211Interface10gMetaClassE data
 * symbol in this binary, and a kernel collection binds every data symbol up
 * front: on systems where IO80211Family.kext does not export that class
 * (macOS 15.8.3 ships the implementation inside the boot collection and/or
 * IO80211FamilyLegacy.kext), kmutil refuses the whole kext with "Cannot find
 * symbol for metaclass pointed to by ...".  Letting IO80211Controller build its
 * own interface avoids the symbol entirely; fLink then drives its public API.
 *
 * If the family returns something that is not an IO80211Interface, the stack
 * would hand us an object we cannot drive, so say so and fail instead of
 * carrying on with a half-working interface.
 */
IONetworkInterface *MarvellAirPort::createInterface(void)
{
    IONetworkInterface *netif = IO80211Controller::createInterface();
    if (netif == NULL) {
        MV_LOGE("if: IO80211Controller::createInterface() returned NULL");
        return NULL;
    }
    /*
     * Deliberately a plain static_cast and not OSDynamicCast(): OSDynamicCast
     * references `IO80211Interface::metaClass`, i.e. the very class-name symbol
     * this change exists to keep out of the binary.  IO80211Controller's
     * createInterface() is documented to return an IO80211Interface, and the
     * pointer adjustment is compile-time, so no symbol is imported.
     * 
     * SAFETY: Verify that the returned interface has the expected class name
     * without using OSDynamicCast. This prevents silent failures if the system
     * returns an incompatible interface type.
     */
    const OSMetaClass *meta = netif->getMetaClass();
    if (meta == NULL) {
        MV_LOGE("if: interface has no metaclass; cannot verify type");
        netif->release();
        return NULL;
    }
    const char *className = meta->getClassName();
    if (className == NULL) {
        MV_LOGE("if: interface metaclass has no name; cannot verify type");
        netif->release();
        return NULL;
    }
    /*
     * Check that the class name contains "IO80211Interface" - this avoids
     * importing the metaclass symbol while still verifying the type.  libkern
     * has no strstr, hence the local helper.
     */
    if (!containsSubstring(className, "IO80211Interface")) {
        MV_LOGE("if: family returned unexpected interface type '%s' (expected "
                "IO80211Interface); driver cannot use this interface",
                className);
        netif->release();
        return NULL;
    }
    
    IO80211Interface *wifi = static_cast<IO80211Interface *>(netif);
    fInterface = wifi;
    fLink.attach(wifi);
    MV_LOGI("if: the family created the interface (type: %s)", className);
    return netif;
}

bool MarvellAirPort::configureInterface(IONetworkInterface *interface)
{
    if (interface == NULL) {
        MV_LOGE("if: configureInterface(NULL)");
        return false;
    }
    if (!IO80211Controller::configureInterface(interface)) {
        MV_LOGE("if: IO80211Controller::configureInterface failed");
        return false;
    }
    if (!fMacValid) {
        /*
         * getHardwareAddress() is consulted while the interface is set up; a
         * zero MAC would be published as the interface address.
         */
        MV_LOGE("if: refusing to configure the interface without a MAC "
                "address from GET_HW_SPEC");
        return false;
    }
    return true;
}

bool MarvellAirPort::attachInterface(IONetworkInterface **interface,
                                     bool attach)
{
    if (interface == NULL) {
        MV_LOGE("if: attachInterface(NULL)");
        return false;
    }
    /*
     * IONetworkController::start() calls this with *interface == NULL when it
     * wants the driver to supply one; IO80211Controller's own contract allows
     * that, so create it here instead of refusing.
     */
    if (*interface == NULL) {
        *interface = createInterface();
        if (*interface == NULL) {
            MV_LOGE("if: could not create the interface");
            return false;
        }
    }
    /* static_cast, not OSDynamicCast: see createInterface(). */
    IO80211Interface *wifi = static_cast<IO80211Interface *>(*interface);
    if (!IO80211Controller::attachInterface(interface, attach)) {
        MV_LOGE("if: IO80211Controller::attachInterface failed");
        return false;
    }

    if (attach) {
        fInterface = wifi;
        fLink.attach(wifi);
        (void)fLink.publishLink(false);
        MV_LOGI("if: interface attached");
    } else {
        fInterface = NULL;
        fLink.attach(NULL);
        MV_LOGI("if: interface detached");
    }
    return true;
}

void MarvellAirPort::detachInterface(IONetworkInterface *interface, bool sync)
{
    if (interface != NULL && interface == (IONetworkInterface *)fInterface) {
        fInterface = NULL;
        fLink.attach(NULL);
    }
    IO80211Controller::detachInterface(interface, sync);
}

void MarvellAirPort::dataLinkLayerAttachComplete(IO80211Interface *interface)
{
    IO80211Controller::dataLinkLayerAttachComplete(interface);
    fDataLinkUp = true;
    MV_LOGI("if: data link layer attach complete");
}

IOReturn MarvellAirPort::getHardwareAddress(IOEthernetAddress *address)
{
    if (address == NULL) {
        return kIOReturnBadArgument;
    }
    if (!fMacValid) {
        MV_LOGE("if: getHardwareAddress() before GET_HW_SPEC gave a MAC");
        return kIOReturnError;
    }
    memcpy(address->bytes, fMacAddr, APPLE80211_ADDR_LEN);
    return kIOReturnSuccess;
}

/*
 * enable() is the data-path gate, not a radio switch.
 *
 * The radio is already on: MAC_CONTROL is the last step of mv_bringup() and is
 * deliberately sent from nowhere else (see mlanBringup()), so there is no
 * supported way to power the MAC down again at runtime -- the firmware has no
 * command left that the driver may send for that.  What enable() can honestly
 * control is whether this driver accepts frames from the stack and hands
 * received frames up, which is what fDataPathEnabled gates.
 */
IOReturn MarvellAirPort::enable(IONetworkInterface *interface)
{
    (void)interface;
    if (!fHwReady || !fRadioOn) {
        MV_LOGE("if: enable() before the firmware is ready (hw %d, radio %d)",
                (int)fHwReady, (int)fRadioOn);
        return kIOReturnNotReady;
    }
    if (!fRingsProgrammed || !fTxRingReady || !fRxRingReady) {
        MV_LOGE("if: enable() with no usable rings (programmed %d, tx %d, rx %d)",
                (int)fRingsProgrammed, (int)fTxRingReady, (int)fRxRingReady);
        return kIOReturnNotReady;
    }

    fDataPathEnabled = true;
    fTxDropWarned = false;
    fRxDropWarned = false;
    if (fInterrupt != NULL) {
        fInterrupt->enable();
    }
    MV_LOGI("if: data path enabled");
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::disable(IONetworkInterface *interface)
{
    (void)interface;

    /*
     * Stop accepting frames first, then leave the network: if the counter
     * order were reversed, a frame could be accepted for a BSSID that is
     * already gone.
     */
    fDataPathEnabled = false;

    if (fAssocBSSIDValid) {
        if (!sendDeauthenticate(3 /* reason: station is leaving */)) {
            MV_LOGW("if: disable() could not send DEAUTHENTICATE");
        }
    }
    if (fInterface != NULL) {
        fLink.clearNetwork();
        (void)fLink.publishLink(false);
    }
    clearAssocState();
    MV_LOGI("if: data path disabled");
    return kIOReturnSuccess;
}

/*
 * One TX frame, linearised into the staging buffer and handed to the core's
 * ring in the same gate action.
 *
 * Why the gate: mv_tx_send_frame() advances the shared TX write pointer in
 * 0xC05C and the staging buffer is shared, while the RX path and the command
 * transport run on the same work loop through this same gate.  Serialising
 * here is what makes the single staging buffer safe.
 *
 * Memory: requiresExplicitMBufRelease() returns false, so the network stack
 * owns the mbuf once this returns -- the frame is copied, never retained.
 */
struct mv_gate_output {
    mbuf_t packet;
    mv_status_t status;
};

IOReturn MarvellAirPort::gateOutputAction(OSObject *owner, void *arg0,
                                          void *arg1, void *arg2, void *arg3)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;

    MarvellAirPort *self = OSDynamicCast(MarvellAirPort, owner);
    mv_gate_output *request = (mv_gate_output *)arg0;
    if (self == NULL || request == NULL) {
        return kIOReturnBadArgument;
    }

    request->status = MV_EINVAL;

    if (!self->fTxRingReady) {
        return kIOReturnSuccess;
    }

    size_t total = 0;
    for (mbuf_t m = request->packet; m != NULL; m = mbuf_next(m)) {
        total += (size_t)mbuf_len(m);
    }
    if (total == 0) {
        MV_LOGD("tx: dropping a zero-length frame");
        return kIOReturnSuccess;
    }
    if (total > MV_TX_STAGING_SIZE) {
        MV_LOGW("tx: dropping a %u byte frame: larger than the %u byte staging "
                "buffer",
                (unsigned)total, (unsigned)MV_TX_STAGING_SIZE);
        return kIOReturnSuccess;
    }

    uint8_t *base = (uint8_t *)self->fTxStaging.virt;
    size_t offset = 0;
    for (mbuf_t m = request->packet; m != NULL; m = mbuf_next(m)) {
        size_t length = (size_t)mbuf_len(m);
        if (length == 0) {
            continue;
        }
        /* PRIVATE: mbuf_data() (<sys/kpi_mbuf.h>) */
        memcpy(base + offset, mbuf_data(m), length);
        offset += length;
    }

    request->status = mv_tx_send_frame(&self->fTxRing, base, offset);
    if (request->status == MV_OK) {
        self->fTxSent++;
    } else if (request->status == MV_EAGAIN) {
        /* The ring is full; the core already kicked the firmware. */
        self->fTxDropped++;
    } else {
        MV_LOGW("tx: mv_tx_send_frame() failed (%d)", (int)request->status);
        self->fTxDropped++;
    }
    return kIOReturnSuccess;
}

UInt32 MarvellAirPort::outputPacket(mbuf_t packet, void *param)
{
    (void)param;

    if (packet == NULL) {
        return kIOReturnOutputDropped;
    }
    if (fGate == NULL || !fDataPathEnabled) {
        fTxDropped++;
        if (!fTxDropWarned) {
            MV_LOGW("tx: dropping frames while the data path is down (enabled "
                    "%d, gate %d); this message is logged once",
                    (int)fDataPathEnabled, (int)(fGate != NULL));
            fTxDropWarned = true;
        }
        return kIOReturnOutputDropped;
    }

    mv_gate_output request;
    memset(&request, 0, sizeof(request));
    request.packet = packet;
    request.status = MV_ESTATE;

    if (fGate->runAction(&MarvellAirPort::gateOutputAction, &request) !=
        kIOReturnSuccess) {
        MV_LOGW("tx: the command gate refused a frame");
        fTxDropped++;
        return kIOReturnOutputDropped;
    }
    if (request.status != MV_OK) {
        return kIOReturnOutputDropped;
    }
    return kIOReturnOutputSuccess;
}

UInt32 MarvellAirPort::hardwareOutputQueueDepth(IO80211Interface *interface)
{
    (void)interface;
    /*
     * Half the TX ring: the ring is what bounds outstanding frames, and leaving
     * half of it to the driver means the stack does not hit a full ring in
     * practice.  Values are in packets.
     */
    return (UInt32)(MV_TX_RING_SIZE / 2);
}

IOReturn MarvellAirPort::setPowerState(unsigned long powerStateOrdinal,
                                      IOService *device)
{
    (void)device;

    /*
     * NOTE: start() does not call PMinit()/registerPowerDriver(), so IOPM never
     * calls this method today.  It is implemented so that turning PM on later
     * is a matter of registering the driver.
     *
     * What it can do without a re-initialisation path: mask the interrupt and
     * drop the data path on sleep, and re-enable them on wake.  It cannot power
     * the MAC down or bring it back up, because MAC_CONTROL lives inside
     * mv_bringup() and mv_bringup() needs the firmware to be freshly started.
     * Returning kIOPMAckImplied is honest about that: the CPU-side state really
     * did change, and nothing claims the radio followed it.
     */
    if (powerStateOrdinal == 0) {
        MV_LOGI("pm: going to sleep (masking the interrupt, stopping the data "
                "path and the station tick)");
        fDataPathEnabled = false;
        if (fInterrupt != NULL) {
            fInterrupt->disable();
        }
        /*
         * The tick is stopped rather than left running: it can fire at most
         * once more per period, and a timer callback that issues commands
         * while the device is suspended would time out and push the machine
         * into BACKOFF for a reason the user did not cause.  The machine's
         * state itself is kept: whether the link survived the sleep is
         * something the firmware reports after wake.
         */
        if (fTimer != NULL) {
            fTimer->cancelTimeout();
        }
        return kIOPMAckImplied;
    }

    MV_LOGI("pm: waking (state %lu)", powerStateOrdinal);
    if (!fHwReady) {
        MV_LOGW("pm: wake with no firmware; the data path stays down");
        return kIOPMAckImplied;
    }
    if (fInterface != NULL) {
        fDataPathEnabled = true;
        if (fInterrupt != NULL) {
            fInterrupt->enable();
        }
        if (fTimer != NULL && fStationReady) {
            fTimer->setTimeout(MV_STATION_TICK_MS);
        }
        MV_LOGI("pm: data path re-enabled after wake");
    }
    return kIOPMAckImplied;
}
IOReturn MarvellAirPort::registerWithPolicyMaker(IOService *policyMaker)
{
    (void)policyMaker;
    /*
     * No policy maker exists: this driver never calls PMinit().  Reporting
     * success here would make IOPM believe a power relationship was
     * established.  See README.md, "Deliberately not implemented", for what
     * enabling PM would require.
     */
    MV_LOGW("pm: registerWithPolicyMaker() called, but this driver has no "
            "power policy (PMinit() was never called)");
    return kIOReturnUnsupported;
}

/* ---------------------------------------------------------------------- */
/* 6. The apple80211 ioctl surface                                        */
/* ---------------------------------------------------------------------- */

/*
 * PRIVATE: IO80211Controller::apple80211Request(unsigned int, int,
 *          IO80211Interface *, void *)
 *
 * The vendored header declares only the types (include/Airport/
 * IO80211Controller.h:184) and no comment names the parameters, so this build
 * reads them as:
 *
 *   request = the ioctl number, SIOCGA80211 for a get, SIOCSA80211 for a set
 *   type    = the APPLE80211_IOC_* request type
 *
 * Evidence for that reading: apple80211_ioctl.h defines SIOCSA80211 /
 * SIOCGA80211 for exactly this purpose (lines 47-54) and annotates individual
 * constants with "req_val, SIOCGA80211 only" (e.g. lines 60-61), i.e. that
 * header itself treats the SIOC number as the get/set discriminator.
 *
 * If macOS 15 passes something else, the failure is loud: the branch below
 * logs both arguments and returns an error instead of writing into whatever
 * `data` points at.
 */
SInt32 MarvellAirPort::apple80211Request(unsigned int request, int type,
                                         IO80211Interface *interface,
                                         void *data)
{
    (void)interface;

    const bool isGet = (request == (unsigned int)SIOCGA80211);
    const bool isSet = (request == (unsigned int)SIOCSA80211);
    if (!isGet && !isSet) {
        MV_LOGE("ioctl: request %#x (type %d) is neither SIOCGA80211 (%#x) nor "
                "SIOCSA80211 (%#x); this build's argument convention does not "
                "match the one macOS is using (see docs/PHASE-07-IO80211.md)",
                request, type, (unsigned)SIOCGA80211,
                (unsigned)SIOCSA80211);
        return kIOReturnError;
    }

    /*
     * Requests Apple may send on a SET that this driver only implements as a
     * GET fall through to rejectSet(), which returns kIOReturnUnsupported --
     * an error, never a success that leaves Apple believing the value was
     * stored.
     */
    switch (type) {
    case APPLE80211_IOC_POWER:
        return isSet ? setPower(data) : getPower(data);

    case APPLE80211_IOC_STATE:
        return isSet ? rejectSet(request, type) : getState(data);

    case APPLE80211_IOC_SSID:
        return isSet ? rejectSet(request, type) : getSSID(data);

    case APPLE80211_IOC_BSSID:
        return isSet ? rejectSet(request, type) : getBSSID(data);

    case APPLE80211_IOC_CHANNEL:
        return isSet ? rejectSet(request, type) : getChannel(data);

    case APPLE80211_IOC_RSSI:
        return isSet ? rejectSet(request, type) : getRSSI(data);

    case APPLE80211_IOC_CURRENT_NETWORK:
        return isSet ? rejectSet(request, type) : getCurrentNetwork(data);

    case APPLE80211_IOC_CARD_CAPABILITIES:
        return isSet ? rejectSet(request, type) : getCardCapabilities(data);

    case APPLE80211_IOC_SUPPORTED_CHANNELS:
        return isSet ? rejectSet(request, type) : getSupportedChannels(data);

    case APPLE80211_IOC_COUNTRY_CODE:
        return isSet ? setCountryCode(data) : getCountryCode(data);

    case APPLE80211_IOC_RSN_IE:
        return isSet ? setRSNIe(data) : getRSNIe(data);

    case APPLE80211_IOC_CIPHER_KEY:
        return isSet ? setCipherKey(data) : rejectSet(request, type);

    case APPLE80211_IOC_DRIVER_VERSION:
        return isSet ? rejectSet(request, type) : getDriverVersion(data);

    case APPLE80211_IOC_HARDWARE_VERSION:
        return isSet ? rejectSet(request, type) : getHardwareVersion(data);

    case APPLE80211_IOC_SCAN_REQ:
        if (!isSet) {
            /* A get on SCAN_REQ has no meaning: results come via SCAN_RESULT. */
            return rejectSet(request, type);
        }
        return handleScanRequest(data);

    case APPLE80211_IOC_SCAN_RESULT:
        return isSet ? rejectSet(request, type) : handleScanResult(data);

    case APPLE80211_IOC_ASSOCIATE:
        return isSet ? handleAssociate(data) : rejectSet(request, type);

    case APPLE80211_IOC_DISASSOCIATE:
        return isSet ? handleDisassociate(data) : rejectSet(request, type);

    default:
        logUnsupported(requestName(type), request, type);
        return kIOReturnUnsupported;
    }
}

IOReturn MarvellAirPort::getPower(void *data)
{
    apple80211_power_data *power = (apple80211_power_data *)data;
    if (power == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(power->version, "apple80211_power_data")) {
        return kIOReturnUnsupported;
    }
    power->num_radios = 1;
    power->power_state[0] = fRadioOn ? 1 : 0;
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::setPower(void *data)
{
    apple80211_power_data *power = (apple80211_power_data *)data;
    if (power == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(power->version, "apple80211_power_data")) {
        return kIOReturnUnsupported;
    }
    if (power->num_radios == 0) {
        MV_LOGE("ioctl: POWER set with num_radios == 0");
        return kIOReturnBadArgument;
    }

    bool enable = (power->power_state[0] != 0);
    fRequestedPower = enable ? 1 : 0;

    if (enable) {
        if (!fHwReady) {
            MV_LOGE("ioctl: POWER on before the firmware is ready");
            return kIOReturnNotReady;
        }
        fDataPathEnabled = true;
        fTxDropWarned = false;
        fRxDropWarned = false;
        if (fInterrupt != NULL) {
            fInterrupt->enable();
        }
        MV_LOGI("ioctl: radio %s", "reported on; the data path is enabled");
        return kIOReturnSuccess;
    }

    /*
     * Power off cannot switch the MAC off: MAC_CONTROL is the last step of
     * mv_bringup() and this driver has no runtime MAC_CONTROL to undo it (see
     * mlanBringup()).  What is honestly reachable is the user-visible state, so
     * that is what changes -- data path off, association dropped, link down --
     * and the fact that the firmware still has RX/TX enabled is logged rather
     * than hidden behind a silent success.
     */
    fDataPathEnabled = false;
    if (fStationReady) {
        mv_status_t status = mv_station_disconnect(&fStation, MV_STATION_REASON_USER);
        if (status != MV_OK) {
            MV_LOGD("ioctl: mv_station_disconnect() returned %d", (int)status);
        }
    } else if (fInterface != NULL) {
        fLink.clearNetwork();
        (void)fLink.publishLink(false);
    }
    MV_LOGI("ioctl: radio reported off; the data path is disabled (the MAC "
            "itself stays powered, see docs/PHASE-07-IO80211.md)");
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getState(void *data)
{
    apple80211_state_data *state = (apple80211_state_data *)data;
    if (state == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(state->version, "apple80211_state_data")) {
        return kIOReturnUnsupported;
    }

    /*
     * The station machine is the only source of connection state: there are no
     * ad-hoc booleans left to disagree with it.  Its nine states map onto
     * apple80211's coarser five:
     *
     *   SCANNING / SELECTING  -> S_SCAN   (looking for a BSS)
     *   ASSOCIATING           -> S_ASSOC  (association request in flight)
     *   HANDSHAKING           -> S_AUTH   (the 4-way handshake supplies the
     *                                      authentication the stack expects)
     *   CONNECTED             -> S_RUN    (link up, keys installed)
     *   everything else       -> S_INIT
     *
     * BACKOFF is deliberately S_INIT: the link is down while it waits, and
     * reporting S_SCAN would claim a scan that is not running.
     */
    if (!fRadioOn || !fStationReady) {
        state->state = APPLE80211_S_INIT;
        return kIOReturnSuccess;
    }

    switch (fStation.state) {
    case MV_STATION_SCANNING:
    case MV_STATION_SELECTING:
        state->state = APPLE80211_S_SCAN;
        break;
    case MV_STATION_ASSOCIATING:
        state->state = APPLE80211_S_ASSOC;
        break;
    case MV_STATION_HANDSHAKING:
        state->state = APPLE80211_S_AUTH;
        break;
    case MV_STATION_CONNECTED:
        state->state = APPLE80211_S_RUN;
        break;
    default:
        state->state = APPLE80211_S_INIT;
        break;
    }
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getSSID(void *data)
{
    apple80211_ssid_data *ssid = (apple80211_ssid_data *)data;
    if (ssid == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(ssid->version, "apple80211_ssid_data")) {
        return kIOReturnUnsupported;
    }

    /*
     * An empty SSID with success is the truthful answer for "not associated":
     * there is no SSID yet, which is different from a failed request.
     */
    ssid->ssid_len = 0;
    memset(ssid->ssid_bytes, 0, sizeof(ssid->ssid_bytes));
    if (fInterface != NULL && fLink.currentSSIDLength() > 0) {
        ssid->ssid_len = fLink.currentSSIDLength();
        memcpy(ssid->ssid_bytes, fLink.currentSSID(), ssid->ssid_len);
    }
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getBSSID(void *data)
{
    apple80211_bssid_data *bssid = (apple80211_bssid_data *)data;
    if (bssid == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(bssid->version, "apple80211_bssid_data")) {
        return kIOReturnUnsupported;
    }
    if (!fAssocBSSIDValid) {
        /* No current BSSID: an error is the honest answer. */
        return kIOReturnNotFound;
    }
    /* memcpy through the struct address avoids depending on the ether_addr
     * member name, which comes from the SDK's net/ethernet.h. */
    memcpy(&bssid->bssid, fAssocBSSID, APPLE80211_ADDR_LEN);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getChannel(void *data)
{
    apple80211_channel_data *channel = (apple80211_channel_data *)data;
    if (channel == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(channel->version, "apple80211_channel_data")) {
        return kIOReturnUnsupported;
    }
    if (fAssocChannel == 0) {
        return kIOReturnNotFound;
    }

    channel->channel.version = APPLE80211_VERSION;
    channel->channel.channel = fAssocChannel;
    const struct mv_channel_desc *desc = channelDesc(fAssocChannel);
    channel->channel.flags =
        (desc != NULL) ? desc->flags
                       : (uint32_t)((fAssocBand == MV_BAND_5GHZ)
                                        ? (APPLE80211_C_FLAG_5GHZ |
                                           APPLE80211_C_FLAG_20MHZ)
                                        : (APPLE80211_C_FLAG_2GHZ |
                                           APPLE80211_C_FLAG_20MHZ));
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getRSSI(void *data)
{
    apple80211_rssi_data *rssi = (apple80211_rssi_data *)data;
    if (rssi == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(rssi->version, "apple80211_rssi_data")) {
        return kIOReturnUnsupported;
    }

    if (fInterface == NULL || !fLink.linkIsUp()) {
        /* Nothing to measure without a link; do not report 0 dBm as if it
         * were a reading. */
        return kIOReturnNotFound;
    }

    int32_t value = fLink.currentRssi();

    /*
     * Ask the firmware for a fresh measurement.  The cached value only changes
     * when the station publishes link state, so without this an idle link
     * would report the same RSSI forever.  A failed query is not an error for
     * the getter: the last known value is still a real reading from this
     * association.
     */
    uint8_t command[MV_CMD_RSSI_INFO_LEN];
    int built = mv_cmd_802_11_rssi_info(command, sizeof(command), 0);
    if (built > 0) {
        uint8_t response[MV_CMD_HDR_LEN + MV_RSSI_INFO_RSP_LEN];
        uint32_t responseLength = 0;
        if (submitBuilt(command, built, response, sizeof(response),
                        &responseLength) == MV_OK &&
            responseLength >= MV_CMD_HDR_LEN + MV_RSSI_INFO_RSP_LEN) {
            mv_rssi_info_t info;
            if (mv_rsp_rssi_info(response + MV_CMD_HDR_LEN,
                                 responseLength - MV_CMD_HDR_LEN,
                                 &info) == MV_OK) {
                /*
                 * Prefer the last beacon: it is updated while idle and is the
                 * value the framework's RSSI display is about.  A zero means
                 * "no sample yet", so fall back through data and averages.
                 */
                int32_t measured = 0;
                if (info.bcn_rssi_last != 0) {
                    measured = info.bcn_rssi_last;
                } else if (info.data_rssi_last != 0) {
                    measured = info.data_rssi_last;
                } else if (info.bcn_rssi_avg != 0) {
                    measured = info.bcn_rssi_avg;
                } else if (info.data_rssi_avg != 0) {
                    measured = info.data_rssi_avg;
                }
                if (measured != 0) {
                    value = measured;
                    /* dBm fits int16_t by a wide margin; the cast is explicit
                     * so a newer clang's -Wimplicit-int-conversion stays quiet. */
                    fLink.setCurrentRssi(value,
                                         mv_rssi_to_metric((int16_t)value));
                }
            } else {
                MV_LOGD("rssi: response did not decode");
            }
        } else {
            MV_LOGD("rssi: query did not return a full measurement");
        }
    } else {
        MV_LOGD("rssi: command build failed (%d)", built);
    }

    rssi->num_radios = 1;
    rssi->rssi_unit = APPLE80211_UNIT_DBM;
    rssi->rssi[0] = value;
    rssi->aggregate_rssi = value;
    for (unsigned int i = 1; i < APPLE80211_MAX_RADIO; i++) {
        rssi->rssi[i] = 0;
        rssi->rssi_ext[i] = 0;
    }
    rssi->rssi_ext[0] = 0;
    rssi->aggregate_rssi_ext = 0;
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getCurrentNetwork(void *data)
{
    apple80211_network_data *network = (apple80211_network_data *)data;
    if (network == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(network->version, "apple80211_network_data")) {
        return kIOReturnUnsupported;
    }
    if (fInterface == NULL || !fLink.linkIsUp()) {
        return kIOReturnNotFound;
    }

    network->nd_mode = APPLE80211_AP_MODE_INFRA;
    /* Cipher/AKM of the current network are not tracked: association records
     * the PSK, but not which AKM the AP offered.  Reporting zeros (CIPHER_NONE,
     * AUTHTYPE_NONE) is accurate for "unknown", not a claim about the AP. */
    network->nd_auth_lower = APPLE80211_AUTHTYPE_OPEN;
    network->nd_auth_upper = APPLE80211_AUTHTYPE_NONE;

    network->nd_channel.version = APPLE80211_VERSION;
    network->nd_channel.channel = fAssocChannel;
    const struct mv_channel_desc *desc = channelDesc(fAssocChannel);
    network->nd_channel.flags = (desc != NULL) ? desc->flags : 0;

    network->nd_ssid_len = fLink.currentSSIDLength();
    memset(network->nd_ssid, 0, sizeof(network->nd_ssid));
    if (network->nd_ssid_len > 0) {
        memcpy(network->nd_ssid, fLink.currentSSID(),
               network->nd_ssid_len);
    }

    memset(&network->nd_key, 0, sizeof(network->nd_key));
    network->nd_key.version = APPLE80211_VERSION;
    network->nd_ie_len = 0;
    network->nd_ie_data = NULL;
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getCardCapabilities(void *data)
{
    apple80211_capability_data *capabilities =
        (apple80211_capability_data *)data;
    if (capabilities == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(capabilities->version, "apple80211_capability_data")) {
        return kIOReturnUnsupported;
    }

    memset(capabilities->capabilities, 0, sizeof(capabilities->capabilities));

    /*
     * What the hardware can do, not what this driver can do end to end.
     * WPA1/WPA2/WPA are deliberately absent: the driver can only associate
     * with a WPA2-PSK key it was handed, and advertising an AKM it cannot
     * complete would make the stack offer networks that can never connect.  Add
     * APPLE80211_CAP_WPA1/WPA2/WPA in the same call once association works.
     */
    setCapability(capabilities->capabilities, APPLE80211_CAP_WEP);
    setCapability(capabilities->capabilities, APPLE80211_CAP_TKIP);
    setCapability(capabilities->capabilities, APPLE80211_CAP_AES);
    setCapability(capabilities->capabilities, APPLE80211_CAP_AES_CCM);
    setCapability(capabilities->capabilities, APPLE80211_CAP_IBSS);
    setCapability(capabilities->capabilities, APPLE80211_CAP_SHSLOT);
    setCapability(capabilities->capabilities, APPLE80211_CAP_SHPREAMBLE);
    setCapability(capabilities->capabilities, APPLE80211_CAP_WME);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getSupportedChannels(void *data)
{
    apple80211_sup_channel_data *sup = (apple80211_sup_channel_data *)data;
    if (sup == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(sup->version, "apple80211_sup_channel_data")) {
        return kIOReturnUnsupported;
    }

    uint32_t count = kChannelCount;
    if (count > (uint32_t)APPLE80211_MAX_CHANNELS) {
        count = (uint32_t)APPLE80211_MAX_CHANNELS;
    }
    sup->num_channels = count;
    for (uint32_t i = 0; i < count; i++) {
        sup->supported_channels[i].version = APPLE80211_VERSION;
        sup->supported_channels[i].channel = kChannels[i].channel;
        sup->supported_channels[i].flags = kChannels[i].flags;
    }
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getCountryCode(void *data)
{
    apple80211_country_code_data *country = (apple80211_country_code_data *)data;
    if (country == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(country->version, "apple80211_country_code_data")) {
        return kIOReturnUnsupported;
    }
    memcpy(country->cc, fCountryCode, APPLE80211_MAX_CC_LEN);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::setCountryCode(void *data)
{
    apple80211_country_code_data *country = (apple80211_country_code_data *)data;
    if (country == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(country->version, "apple80211_country_code_data")) {
        return kIOReturnUnsupported;
    }

    memcpy(fCountryCode, country->cc, APPLE80211_MAX_CC_LEN);

    /*
     * The code is remembered so the GET is consistent, but the radio is not
     * reprogrammed: the 802.11d domain command (MV_CMD_802_11D_DOMAIN_INFO)
     * has no builder in include/marvell/mv_cmd.h, and inventing the payload
     * would put the card on frequencies its regulatory domain forbids.
     * kIOReturnUnsupported tells the caller the request did not take effect.
     */
    MV_LOGE("ioctl: COUNTRY_CODE '%c%c%c' recorded but the radio is NOT "
            "reprogrammed (no 802.11d builder) -- reporting failure",
            fCountryCode[0], fCountryCode[1], fCountryCode[2]);
    return kIOReturnUnsupported;
}

IOReturn MarvellAirPort::getRSNIe(void *data)
{
    apple80211_rsn_ie_data *rsn = (apple80211_rsn_ie_data *)data;
    if (rsn == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(rsn->version, "apple80211_rsn_ie_data")) {
        return kIOReturnUnsupported;
    }
    if (fRSNIeLength == 0) {
        rsn->len = 0;
        memset(rsn->ie, 0, sizeof(rsn->ie));
        return kIOReturnSuccess;
    }
    rsn->len = fRSNIeLength;
    memset(rsn->ie, 0, sizeof(rsn->ie));
    memcpy(rsn->ie, fRSNIe, fRSNIeLength);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::setRSNIe(void *data)
{
    apple80211_rsn_ie_data *rsn = (apple80211_rsn_ie_data *)data;
    if (rsn == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(rsn->version, "apple80211_rsn_ie_data")) {
        return kIOReturnUnsupported;
    }
    if (rsn->len > (uint16_t)sizeof(fRSNIe)) {
        MV_LOGE("ioctl: RSN_IE set with %u bytes, maximum is %u",
                (unsigned)rsn->len, (unsigned)sizeof(fRSNIe));
        return kIOReturnBadArgument;
    }

    /*
     * Recording the IE is a real state change (it is what an ASSOCIATE would
     * carry), so this returns success -- but nothing is installed in the
     * hardware and no key material is derived from it.
     */
    memcpy(fRSNIe, rsn->ie, rsn->len);
    fRSNIeLength = rsn->len;
    MV_LOGI("ioctl: RSN_IE of %u bytes recorded (not installed: the "
            "handshake derives key material from the PMK)",
            (unsigned)fRSNIeLength);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getDriverVersion(void *data)
{
    apple80211_version_data *versionData = (apple80211_version_data *)data;
    if (versionData == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(versionData->version, "apple80211_version_data")) {
        return kIOReturnUnsupported;
    }

    size_t length = strlen(MV_DRIVER_VERSION_STRING);
    if (length >= sizeof(versionData->string)) {
        length = sizeof(versionData->string) - 1;
    }
    memset(versionData->string, 0, sizeof(versionData->string));
    memcpy(versionData->string, MV_DRIVER_VERSION_STRING, length);
    versionData->string_len = (uint16_t)length;
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::getHardwareVersion(void *data)
{
    apple80211_version_data *versionData = (apple80211_version_data *)data;
    if (versionData == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(versionData->version, "apple80211_version_data")) {
        return kIOReturnUnsupported;
    }

    size_t length = strlen(fHwVersion);
    if (length >= sizeof(versionData->string)) {
        length = sizeof(versionData->string) - 1;
    }
    memset(versionData->string, 0, sizeof(versionData->string));
    memcpy(versionData->string, fHwVersion, length);
    versionData->string_len = (uint16_t)length;
    return kIOReturnSuccess;
}

/*
 * APPLE80211_IOC_CIPHER_KEY.
 *
 * The material the WPA2 handshake needs before the first EAPOL frame arrives is
 * the PMK.  Apple delivers it here as a passphrase of 8..63 printable
 * characters, or - with APPLE80211_CIPHER_NONE - as a request to forget
 * whatever was stored.  A raw 32-byte PSK is refused: see setCipherKey().
 *
 * Nothing goes to the firmware at this point.  The station machine derives the
 * PMK when it connects, and the PTK and GTK only come into existence during the
 * 4-way handshake, where they are installed through the machine's install_ptk /
 * install_gtk operations.  Answering "success" is honest because what succeeded
 * is "the passphrase was recorded", and association refuses outright when no
 * passphrase is known.
 */
IOReturn MarvellAirPort::setCipherKey(void *data)
{
    apple80211_key *key = (apple80211_key *)data;
    if (key == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(key->version, "apple80211_key")) {
        return kIOReturnUnsupported;
    }

    if (key->key_cipher_type == APPLE80211_CIPHER_NONE) {
        memset(fPassphrase, 0, sizeof(fPassphrase));
        fPassphraseLength = 0;
        MV_LOGI("key: stored passphrase cleared");
        return kIOReturnSuccess;
    }

    /*
     * Only a passphrase is accepted.  The station machine derives the PMK from
     * it with PBKDF2 at connect() time, where the SSID (the salt) is known, and
     * it is also the machine that turns the PMK into the PTK/GTK.  A raw 32-byte
     * PSK has no path through that API, so handing one in would be recorded and
     * then silently ignored at association time -- refusing says so up front.
     *
     * APPLE80211_KEY_BUFF_LEN is 32, which is the buffer size in apple80211_key.
     * WPA2-PSK allows passphrases up to 63 characters, but the Apple ioctl
     * structure cannot carry more than 32 bytes.  key_len reports what the
     * caller tried to pass; if it exceeds the buffer, reject the whole request
     * rather than silently truncating and accepting a wrong passphrase.
     */
    if (key->key_len > (uint32_t)APPLE80211_KEY_BUFF_LEN) {
        MV_LOGE("key: CIPHER_KEY with a %u-character key exceeds the %u-byte "
                "apple80211_key.key buffer; cannot accept truncated passphrase",
                (unsigned)key->key_len, (unsigned)APPLE80211_KEY_BUFF_LEN);
        return kIOReturnBadArgument;
    }

    uint16_t length = (uint16_t)key->key_len;

    if (length < MV_STATION_PASS_MIN || length > MV_STATION_PASS_MAX) {
        MV_LOGE("key: CIPHER_KEY with a %u-character key; WPA2-PSK needs %u..%u "
                "characters",
                (unsigned)length, (unsigned)MV_STATION_PASS_MIN,
                (unsigned)MV_STATION_PASS_MAX);
        return kIOReturnBadArgument;
    }

    memcpy(fPassphrase, key->key, length);
    fPassphraseLength = (uint8_t)length;
    MV_LOGI("key: passphrase recorded (%u characters); the PMK is derived by "
            "the station machine when it connects",
            (unsigned)length);
    return kIOReturnSuccess;
}
/* ---------------------------------------------------------------------- */
/* 6b. Scanning                                                           */
/* ---------------------------------------------------------------------- */

IOReturn MarvellAirPort::handleScanRequest(void *data)
{
    apple80211_scan_data *scan = (apple80211_scan_data *)data;
    if (scan == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(scan->version, "apple80211_scan_data")) {
        return kIOReturnUnsupported;
    }
    if (scan->num_channels > (uint32_t)APPLE80211_MAX_CHANNELS) {
        MV_LOGE("scan: request asks for %u channels, maximum is %u",
                (unsigned)scan->num_channels,
                (unsigned)APPLE80211_MAX_CHANNELS);
        return kIOReturnBadArgument;
    }

    uint8_t channels[APPLE80211_MAX_CHANNELS];
    uint32_t count = 0;
    if (scan->num_channels > 0) {
        for (uint32_t i = 0; i < scan->num_channels && count < APPLE80211_MAX_CHANNELS; i++) {
            uint8_t channel = (uint8_t)scan->channels[i].channel;
            if (channel != 0) {
                channels[count++] = channel;
            }
        }
    }
    if (count == 0) {
        /*
         * No channel list: scan every channel this driver advertises.  DFS
         * channels are included and marked passive by scanChannels(), so the
         * sweep no longer has to skip them.
         */
        for (uint32_t i = 0; i < kChannelCount && count < APPLE80211_MAX_CHANNELS; i++) {
            channels[count++] = kChannels[i].channel;
        }
    }

    const uint8_t *ssid = NULL;
    uint8_t ssidLength = 0;
    if (scan->ssid_len > 0) {
        ssid = scan->ssid;
        ssidLength = (scan->ssid_len > APPLE80211_MAX_SSID_LEN)
                         ? (uint8_t)APPLE80211_MAX_SSID_LEN
                         : (uint8_t)scan->ssid_len;
    }

    /*
     * The cache is replaced, not appended to: results from the previous scan
     * would otherwise leak into this one.
     */
    fScanCount = 0;
    fScanCursor = 0;

    bool complete = scanChannels(channels, count, ssid, ssidLength);
    if (!complete) {
        if (fScanCount == 0) {
            MV_LOGE("scan: no channel could be scanned; the request failed");
            return kIOReturnError;
        }
        MV_LOGW("scan: stopped after repeated command failures but kept %u "
                "result(s)",
                (unsigned)fScanCount);
    }
    MV_LOGI("scan: %u result(s) from %u channel(s)", (unsigned)fScanCount,
            (unsigned)count);
    return kIOReturnSuccess;
}

IOReturn MarvellAirPort::handleScanResult(void *data)
{
    apple80211_scan_result *result = (apple80211_scan_result *)data;
    if (result == NULL) {
        return kIOReturnBadArgument;
    }
    if (fScanCount == 0) {
        /*
         * PRIVATE (interpretation): this build returns one access point per
         * call and relies on the caller asking again; the alternative (one
         * call returning the whole list) is described in
         * docs/PHASE-07-IO80211.md.  With no cached result there is nothing to
         * report, which is an error rather than an empty BSS entry.
         */
        return kIOReturnNotFound;
    }

    if (fScanCursor >= fScanCount) {
        fScanCursor = 0;
    }
    const mv_scan_entry &entry = fScanResults[fScanCursor];
    fScanCursor = (fScanCursor + 1) % fScanCount;

    memset(result, 0, sizeof(*result));
    result->version = APPLE80211_VERSION;
    fillScanResult(result, entry);
    return kIOReturnSuccess;
}

bool MarvellAirPort::scanChannels(const uint8_t *channels, uint32_t count,
                                  const uint8_t *ssid, uint8_t ssidLength)
{
    if (channels == NULL || count == 0) {
        return false;
    }

    /*
     * Two callers can ask for a scan: apple80211's SCAN_REQ, and the station
     * machine when it connects.  Both write fScanRsp and the result cache, and
     * neither may block, so the second caller is refused rather than allowed to
     * interleave two channel loops over the same buffers.  The refusal is
     * visible: a user scan reports an error, and the machine records
     * SCAN_FAILED and retries after its backoff.
     */
    if (fScanBusy) {
        MV_LOGW("scan: already running; refusing a second scan");
        return false;
    }
    fScanBusy = true;

    bool ok = true;
    uint32_t failures = 0;
    for (uint32_t offset = 0; offset < count;
         offset += (uint32_t)MV_CMD_SCAN_MAX_CHANNELS) {
        mv_scan_chan_t batch[MV_CMD_SCAN_MAX_CHANNELS];
        uint32_t batchCount = 0;

        for (uint32_t i = offset;
             i < count && batchCount < (uint32_t)MV_CMD_SCAN_MAX_CHANNELS; i++) {
            uint8_t channel = channels[i];
            if (channel == 0) {
                continue;
            }
            batch[batchCount].channel = channel;
            batch[batchCount].passive = channelNeedsPassive(channel) ? 1 : 0;
            batch[batchCount].dwell_ms = 0;
            batchCount++;
        }
        if (batchCount == 0) {
            continue;
        }

        if (scanChannelBatch(batch, batchCount, ssid, ssidLength)) {
            failures = 0;
            continue;
        }
        failures++;
        MV_LOGW("scan: batch of %u channel(s) starting at %u failed (%u "
                "consecutive)",
                (unsigned)batchCount, (unsigned)batch[0].channel,
                (unsigned)failures);
        if (failures >= 2) {
            /* Two commands in a row failing is a firmware problem, not a
             * quiet band; stop instead of hammering the command path. */
            ok = false;
            break;
        }
    }

    fScanBusy = false;
    return ok;
}

bool MarvellAirPort::scanChannelBatch(const mv_scan_chan_t *channels,
                                      uint32_t count, const uint8_t *ssid,
                                      uint8_t ssidLength)
{
    if (channels == NULL || count == 0 ||
        count > (uint32_t)MV_CMD_SCAN_MAX_CHANNELS) {
        return false;
    }

    /*
     * A batch is at most 14 entries.  The largest command is a wildcard scan
     * with 14 channels: 8 header + 7 fixed + 5 SSID TLV + 32 SSID + 4 chan TLV
     * + 98 entries = 154 bytes, so 256 is comfortably above the maximum.
     */
    uint8_t command[256];
    int built = mv_cmd_802_11_scan_multi(command, sizeof(command), 0, ssid,
                                         ssidLength, MV_BSS_MODE_INFRA, NULL,
                                         channels, count);
    if (built <= 0) {
        MV_LOGE("scan: mv_cmd_802_11_scan_multi(%u channels) failed (%d)",
                (unsigned)count, built);
        return false;
    }

    uint32_t responseLength = 0;
    if (submitBuilt(command, built, fScanRsp, sizeof(fScanRsp),
                    &responseLength) != MV_OK) {
        return false;
    }
    if (responseLength <= MV_CMD_HDR_LEN) {
        MV_LOGD("scan: batch of %u channel(s) returned an empty response",
                (unsigned)count);
        return true;
    }

    storeScanResponse(fScanRsp, responseLength);
    return true;
}

void MarvellAirPort::storeScanResponse(const uint8_t *response,
                                       uint32_t responseLength)
{
    if (response == NULL || responseLength <= MV_CMD_HDR_LEN) {
        return;
    }

    size_t count = 0;
    mv_status_t status = mv_scan_parse_response(
        response + MV_CMD_HDR_LEN, responseLength - MV_CMD_HDR_LEN, fParsedBss,
        (size_t)MV_SCAN_MAX_AP, &count);
    if (status != MV_OK) {
        MV_LOGW("scan: response of %u bytes did not parse (%d)",
                (unsigned)responseLength, (int)status);
        return;
    }

    for (size_t i = 0; i < count; i++) {
        const mv_bss_t &bss = fParsedBss[i];
        if (bss.channel == 0) {
            /* No DS-parameter IE: the parser cannot place it on a channel, so
             * it cannot be reported as a scannable BSS. */
            continue;
        }

        int32_t existing = -1;
        for (uint32_t j = 0; j < fScanCount; j++) {
            if (memcmp(fScanResults[j].bssid, bss.bssid,
                       APPLE80211_ADDR_LEN) == 0) {
                existing = (int32_t)j;
                break;
            }
        }

        if (existing >= 0) {
            /* Same BSS seen again (overlapping channel scan): keep the
             * stronger signal. */
            if (bss.rssi > fScanResults[existing].rssi) {
                fScanResults[existing].rssi = bss.rssi;
            }
            continue;
        }
        if (fScanCount >= (uint32_t)MV_MAX_SCAN_RESULTS) {
            MV_LOGW("scan: result cache full (%u), dropping further BSSes",
                    (unsigned)fScanCount);
            return;
        }

        mv_scan_entry &entry = fScanResults[fScanCount];
        memset(&entry, 0, sizeof(entry));
        memcpy(entry.bssid, bss.bssid, APPLE80211_ADDR_LEN);
        entry.ssid_len = (bss.ssid_len > APPLE80211_MAX_SSID_LEN)
                             ? (uint8_t)APPLE80211_MAX_SSID_LEN
                             : bss.ssid_len;
        memcpy(entry.ssid, bss.ssid, entry.ssid_len);
        entry.rssi = bss.rssi;
        entry.channel = bss.channel;
        entry.band = bss.band;
        entry.beacon_period = bss.beacon_period;
        entry.cap_info = bss.cap_info;
        entry.ibss = (bss.bss_type != 0u);

        /*
         * mv_bss_t.ie points into fScanRsp, which the next channel's response
         * overwrites, so the IEs are copied here.  Truncation is recorded
         * through ie_len, never hidden.
         */
        uint16_t ieLength = bss.ie_len;
        if (ieLength > (uint16_t)sizeof(entry.ie)) {
            ieLength = (uint16_t)sizeof(entry.ie);
        }
        entry.ie_len = ieLength;
        if (ieLength > 0 && bss.ie != NULL) {
            memcpy(entry.ie, bss.ie, ieLength);
        }

        fScanCount++;
    }
}

void MarvellAirPort::fillScanResult(apple80211_scan_result *result,
                                    const mv_scan_entry &entry)
{
    memcpy(result->asr_bssid, entry.bssid, APPLE80211_ADDR_LEN);

    result->asr_ssid_len = entry.ssid_len;
    memcpy(result->asr_ssid, entry.ssid, entry.ssid_len);

    /*
     * The core reports RSSI in dBm (negative, as received); asr_rssi is
     * int16 dBm, so it is copied unchanged.  The 0..100 metric is a separate
     * value used for link quality, not for scan results.
     */
    result->asr_rssi = entry.rssi;
    result->asr_beacon_int = (int16_t)entry.beacon_period;
    result->asr_cap = (int16_t)entry.cap_info;

    result->asr_channel.version = APPLE80211_VERSION;
    result->asr_channel.channel = entry.channel;
    const struct mv_channel_desc *desc = channelDesc(entry.channel);
    result->asr_channel.flags =
        (desc != NULL)
            ? desc->flags
            : (uint32_t)((entry.band == MV_BAND_5GHZ)
                             ? (APPLE80211_C_FLAG_5GHZ |
                                APPLE80211_C_FLAG_20MHZ)
                             : (APPLE80211_C_FLAG_2GHZ |
                                APPLE80211_C_FLAG_20MHZ));

    /*
     * asr_age is "milliseconds since this BSS was last seen".  The scan result
     * is handed to the stack within the same request that produced it, so 0 is
     * accurate here.  A cached/offloaded scan would need a timestamp per entry.
     */
    result->asr_age = 0;

    uint16_t ieLength = entry.ie_len;
#if __IO80211_TARGET >= __MAC_12_0
    if (ieLength > (uint16_t)sizeof(result->asr_ie_data)) {
        ieLength = (uint16_t)sizeof(result->asr_ie_data);
    }
    result->asr_ie_len = (int16_t)ieLength;
    if (ieLength > 0) {
        memcpy(result->asr_ie_data, entry.ie, ieLength);
    }
#else
    /* Pre-macOS 12 the IE buffer is a pointer the kext has to supply and keep
     * alive; this build targets 15, where the buffer is inline. */
    if (ieLength > 0) {
        MV_LOGW("scan: this build targets macOS 12+ inline IE storage but was "
                "compiled against an older target");
    }
    result->asr_ie_len = 0;
#endif

    fillResultRates(result, entry.ie, ieLength);
}

void MarvellAirPort::fillResultRates(apple80211_scan_result *result,
                                     const uint8_t *ie, uint16_t ieLength)
{
    if (ie == NULL || ieLength == 0) {
        result->asr_nrates = 0;
        return;
    }

    uint8_t nrates = 0;
    size_t offset = 0;
    uint8_t id = 0;
    uint8_t length = 0;
    const uint8_t *payload = NULL;

    /*
     * mv_ie_next returns MV_EAGAIN at the end of the buffer and MV_EBADMSG on
     * a truncated IE; either way the walk stops.
     */
    while (mv_ie_next(ie, ieLength, &offset, &id, &payload, &length) == MV_OK) {
        if (id != 1 && id != 50) { /* supported rates, extended rates */
            continue;
        }
        for (uint8_t i = 0; i < length && nrates < APPLE80211_MAX_RATES; i++) {
            uint8_t rate = (uint8_t)(payload[i] & 0x7f); /* 500 kbps units */
            if (rate == 0) {
                continue;
            }
            result->asr_rates[nrates++] = rate;
        }
    }
    result->asr_nrates = nrates;
}

/* ---------------------------------------------------------------------- */
/* 6c. Association: the kext side of mv_station                           */
/* ---------------------------------------------------------------------- */

/*
 * ASSOCIATE.
 *
 * The sequence itself lives in src/core/mv_station.c and is covered by
 * tests/test_station.c; this handler only drives it, in the order the machine
 * expects:
 *
 *   mv_station_connect()       -> ops.scan runs synchronously (stationScan)
 *   mv_station_scan_done()     -> selection, then ops.associate runs
 *   mv_station_assoc_result()  -> HANDSHAKING
 *
 * After that the handshake runs from EAPOL frames on the RX path, and the link
 * is published by ops.set_link -- which the machine calls only once the
 * firmware has accepted both the PTK and the GTK.
 *
 * A network without RSN is refused by the machine's selector (open, WPA1,
 * enterprise and SAE-only networks all end in a named reason), so this driver
 * never connects without encryption; the ioctl reports that as "unsupported"
 * once the machine says so.
 */
IOReturn MarvellAirPort::handleAssociate(void *data)
{
    apple80211_assoc_data *assoc = (apple80211_assoc_data *)data;
    if (assoc == NULL) {
        return kIOReturnBadArgument;
    }
    if (!versionOk(assoc->version, "apple80211_assoc_data")) {
        return kIOReturnUnsupported;
    }
    if (!fStationReady || !fHwReady || !fDataPathEnabled) {
        MV_LOGE("ioctl: ASSOCIATE before the device is ready (station %d, hw "
                "%d, data path %d)",
                (int)fStationReady, (int)fHwReady, (int)fDataPathEnabled);
        return kIOReturnNotReady;
    }
    if (fStation.state == MV_STATION_CONNECTED || fStation.link_up) {
        MV_LOGE("ioctl: ASSOCIATE while already associated; disassociate first");
        return kIOReturnBusy;
    }

    uint8_t length = (assoc->ad_ssid_len > APPLE80211_MAX_SSID_LEN)
                         ? (uint8_t)APPLE80211_MAX_SSID_LEN
                         : (uint8_t)assoc->ad_ssid_len;
    if (length == 0) {
        MV_LOGE("ioctl: ASSOCIATE with an empty SSID");
        return kIOReturnBadArgument;
    }

    /*
     * The machine derives the PMK with PBKDF2 and does not accept a raw key, so
     * without a passphrase there is nothing to try: an open network would be
     * refused by the selector anyway, and pretending to associate would hand
     * the stack a link with no encryption.
     */
    if (fPassphraseLength < MV_STATION_PASS_MIN) {
        MV_LOGE("ioctl: ASSOCIATE to '%.*s' needs a WPA2-PSK passphrase, and "
                "none has arrived through APPLE80211_IOC_CIPHER_KEY (%u "
                "characters recorded); open and WPA1 networks are refused by "
                "the station machine by design",
                (int)length, (const char *)assoc->ad_ssid,
                (unsigned)fPassphraseLength);
        return kIOReturnUnsupported;
    }

    memcpy(fAssocSSID, assoc->ad_ssid, length);
    fAssocSSIDLength = length;

    /*
     * ad_bssid is an ether_addr from the SDK's net/ethernet.h, which is not
     * vendored; copying through the address keeps this independent of the
     * member name (`octet` in BSD).
     */
    uint8_t bssid[APPLE80211_ADDR_LEN];
    memcpy(bssid, &assoc->ad_bssid, sizeof(bssid));
    bool haveBSSID = (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] |
                      bssid[5]) != 0;

    if (fStation.state != MV_STATION_IDLE &&
        fStation.state != MV_STATION_FAILED) {
        /*
         * Legitimate: the user picked another network while a previous attempt
         * was still backing off.  connect() tears the old attempt down with
         * set_link(false) + disconnect(USER) before it starts.
         */
        MV_LOGI("ioctl: ASSOCIATE while the station is %s; restarting the "
                "attempt",
                mv_station_state_name(fStation.state));
    }

    mv_status_t status = mv_station_connect(&fStation, fAssocSSID,
                                            fAssocSSIDLength, fPassphrase,
                                            fPassphraseLength,
                                            haveBSSID ? bssid : NULL);
    if (status != MV_OK) {
        MV_LOGE("ioctl: mv_station_connect() failed (%d): %s", (int)status,
                mv_station_last_error(&fStation));
        clearAssocState();
        return kIOReturnError;
    }

    /*
     * The scan already ran inside connect(); hand its outcome to the machine.
     * The list is fStationBss/fStationBssCount, filled by stationScan().
     */
    (void)mv_station_scan_done(&fStation, fStationBss, fStationBssCount);
    if (fStation.state == MV_STATION_BACKOFF ||
        fStation.state == MV_STATION_FAILED) {
        MV_LOGE("ioctl: no usable AP for '%.*s': %s (station is %s)",
                (int)fAssocSSIDLength, (const char *)fAssocSSID,
                mv_station_last_error(&fStation),
                mv_station_state_name(fStation.state));
        mv_station_reason_t reason = fStation.last_reason;
        (void)mv_station_disconnect(&fStation, MV_STATION_REASON_USER);
        clearAssocState();
        return (reason == MV_STATION_REASON_NO_AP) ? kIOReturnNotFound
                                                   : kIOReturnUnsupported;
    }

    /*
     * The association command is synchronous, but the machine is not
     * reentrant, so its result is delivered here, after the op returned.
     */
    if (fAssocPending) {
        fAssocPending = false;
        (void)mv_station_assoc_result(&fStation, (int)fAssocStatus, fAssocAid);
    }

    if (fStation.state == MV_STATION_HANDSHAKING) {
        MV_LOGI("ioctl: associated to '%.*s' (state %s); the link stays down "
                "until the 4-way handshake has installed the keys",
                (int)fAssocSSIDLength, (const char *)fAssocSSID,
                mv_station_state_name(fStation.state));
        return kIOReturnSuccess;
    }
    if (fStation.state == MV_STATION_CONNECTED) {
        /*
         * Not reachable through the current machine (it always handshakes),
         * but a connect() that completes instantly must not be reported as a
         * failure.
         */
        MV_LOGI("ioctl: connected to '%.*s'", (int)fAssocSSIDLength,
                (const char *)fAssocSSID);
        return kIOReturnSuccess;
    }

    MV_LOGE("ioctl: association with '%.*s' failed: %s (station is %s)",
            (int)fAssocSSIDLength, (const char *)fAssocSSID,
            mv_station_last_error(&fStation),
            mv_station_state_name(fStation.state));
    (void)mv_station_disconnect(&fStation, MV_STATION_REASON_USER);
    clearAssocState();
    return kIOReturnError;
}

IOReturn MarvellAirPort::handleDisassociate(void *data)
{
    (void)data;

    if (!fStationReady) {
        MV_LOGE("ioctl: DISASSOCIATE before the station exists");
        return kIOReturnNotReady;
    }

    if (fStation.state == MV_STATION_IDLE && !fStation.link_up) {
        /*
         * Nothing is associated: dropping the mirror and reporting the link
         * down is the whole effect, and it really did happen.
         */
        if (fInterface != NULL) {
            fLink.clearNetwork();
            (void)fLink.publishLink(false);
        }
        clearAssocState();
        return kIOReturnSuccess;
    }

    /*
     * The machine tears down in a fixed order -- set_link(false), then the
     * disconnect op that sends DEAUTHENTICATE -- so both halves happen exactly
     * once, and a firmware that refuses DEAUTHENTICATE still leaves the link
     * down instead of reporting a success that did not happen.
     */
    mv_status_t status = mv_station_disconnect(&fStation,
                                               MV_STATION_REASON_USER);
    if (status != MV_OK) {
        MV_LOGE("ioctl: DISASSOCIATE failed (%d): the firmware did not accept "
                "DEAUTHENTICATE",
                (int)status);
        return kIOReturnError;
    }

    clearAssocState();
    MV_LOGI("ioctl: disassociated");
    return kIOReturnSuccess;
}

/*
 * Sends the association command and decodes the firmware's answer.
 *
 * Returns 0 when a well-formed answer arrived (including an IEEE status that
 * refuses the association, which is a *result* for the state machine, not a
 * transport failure), and -1 when no answer could be had.
 */
int MarvellAirPort::sendAssociateCommand(const mv_assoc_params_t *params,
                                         uint16_t *status, uint16_t *aid)
{
    uint8_t command[MV_CMD_ASSOCIATE_MAX_LEN];
    int built = mv_cmd_802_11_associate(command, sizeof(command), 0, params);
    if (built <= 0) {
        MV_LOGE("assoc: mv_cmd_802_11_associate() failed (%d)", built);
        return -1;
    }

    uint8_t response[256];
    uint32_t responseLength = 0;
    if (submitBuilt(command, built, response, sizeof(response),
                    &responseLength) != MV_OK) {
        MV_LOGE("assoc: the firmware rejected the association command");
        return -1;
    }
    if (responseLength < MV_CMD_HDR_LEN) {
        MV_LOGE("assoc: the association response is %u bytes, shorter than a "
                "command header",
                (unsigned)responseLength);
        return -1;
    }

    mv_assoc_rsp_t rsp;
    memset(&rsp, 0, sizeof(rsp));
    if (mv_rsp_802_11_associate(response + MV_CMD_HDR_LEN,
                                responseLength - MV_CMD_HDR_LEN,
                                &rsp) != MV_OK) {
        MV_LOGE("assoc: the association response did not parse");
        return -1;
    }

    if (rsp.status_code != 0) {
        MV_LOGW("assoc: the AP refused the association (status %u, aid %#x)",
                (unsigned)rsp.status_code, (unsigned)rsp.aid);
    } else {
        MV_LOGI("assoc: associated (aid %#x, capability %#x)",
                (unsigned)rsp.aid, (unsigned)rsp.cap_info);
    }

    if (status != NULL) {
        *status = rsp.status_code;
    }
    if (aid != NULL) {
        *aid = rsp.aid;
    }
    return 0;
}

/*
 * Keeps the driver's mirror of the current network in step with what the
 * machine selected: the apple80211 gets (SSID, BSSID, CHANNEL) read this, and
 * publishLinkUp() needs the channel to report the right flags.
 */
void MarvellAirPort::mirrorAssocParams(const mv_assoc_params_t *params)
{
    uint8_t length = (params->ssid_len > APPLE80211_MAX_SSID_LEN)
                         ? (uint8_t)APPLE80211_MAX_SSID_LEN
                         : params->ssid_len;
    memset(fAssocSSID, 0, sizeof(fAssocSSID));
    memcpy(fAssocSSID, params->ssid, length);
    fAssocSSIDLength = length;

    memcpy(fAssocBSSID, params->bssid, sizeof(fAssocBSSID));
    fAssocBSSIDValid = true;

    fAssocChannel = params->channel;
    fAssocBand = (params->radio_type == MV_RADIO_TYPE_A) ? MV_BAND_5GHZ
                                                         : MV_BAND_2GHZ;
}

bool MarvellAirPort::sendDeauthenticate(uint16_t reason)
{
    if (!fHwReady || !fTransportUp) {
        MV_LOGW("deauth: the transport is down; nothing was sent");
        return false;
    }
    if (!fAssocBSSIDValid) {
        MV_LOGE("deauth: no BSSID to deauthenticate from");
        return false;
    }

    uint8_t command[MV_CMD_DEAUTH_LEN];
    int built = mv_cmd_802_11_deauthenticate(command, sizeof(command), 0,
                                             fAssocBSSID, reason);
    if (built <= 0) {
        MV_LOGE("deauth: mv_cmd_802_11_deauthenticate() failed (%d)", built);
        return false;
    }
    if (submitBuilt(command, built, NULL, 0, NULL) != MV_OK) {
        MV_LOGE("deauth: the firmware did not acknowledge DEAUTHENTICATE");
        return false;
    }
    MV_LOGI("deauth: sent (reason %u)", (unsigned)reason);
    return true;
}

/*
 * Publishes the link as up.  This is the last step of a connection and the only
 * place that reports success to the 802.11 family, which is why it returns the
 * result: mv_station turns a refusal from the `set_link` op into
 * MV_STATION_REASON_LINK_FAILED instead of leaving a "connected" station whose
 * interface is down.
 */
bool MarvellAirPort::publishLinkUp(void)
{
    if (fInterface == NULL) {
        MV_LOGE("link: cannot publish a link without an interface");
        return false;
    }

    const struct mv_channel_desc *desc = channelDesc(fAssocChannel);
    fLink.updateSSID(fAssocSSID, fAssocSSIDLength, fAssocBSSID);
    fLink.setCurrentChannel(fAssocChannel,
                                  (desc != NULL) ? desc->flags : 0u);
    if (!fLink.publishLink(true)) {
        MV_LOGW("link: setLinkState() refused to publish the link as up");
        return false;
    }

    MV_LOGI("link: up on channel %u", (unsigned)fAssocChannel);
    return true;
}

void MarvellAirPort::publishLinkDown(void)
{
    if (fInterface != NULL) {
        fLink.clearNetwork();
        (void)fLink.publishLink(false);
    }
    fDataLinkUp = false;
    MV_LOGI("link: down");
}

void MarvellAirPort::clearAssocState(void)
{
    memset(fAssocSSID, 0, sizeof(fAssocSSID));
    fAssocSSIDLength = 0;
    memset(fAssocBSSID, 0, sizeof(fAssocBSSID));
    fAssocBSSIDValid = false;
    fAssocChannel = 0;
    fAssocBand = MV_BAND_2GHZ;
}

/* ---------------------------------------------------------------------- */
/* 7. The remaining IO80211Controller virtuals                            */
/* ---------------------------------------------------------------------- */

SInt32 MarvellAirPort::performCountryCodeOperation(IO80211Interface *interface,
                                                   IO80211CountryCodeOp op)
{
    (void)interface;

    switch (op) {
    case kIO80211CountryCodeReset:
        /*
         * Resetting to "unknown" is the one country-code operation that has a
         * real effect: it forgets the code the driver was told.  The radio is
         * not touched (see setCountryCode()).
         */
        memset(fCountryCode, 0, sizeof(fCountryCode));
        MV_LOGI("country: code reset to unset");
        return kIOReturnSuccess;
    }

    /*
     * IO80211CountryCodeOp has one enumerator in the vendored header, so this
     * is unreachable in practice; a new enumerator must not silently succeed.
     */
    MV_LOGW("country: unknown country-code operation %d", (int)op);
    return kIOReturnUnsupported;
}

SInt32 MarvellAirPort::enableFeature(IO80211FeatureCode feature, void *data)
{
    (void)data;

    /*
     * The vendored header defines a single feature, kIO80211Feature80211n, and
     * no interface to turn 11n on or off: HT is whatever the firmware and the
     * association parameters say.  Claiming success would report a capability
     * change that did not happen.
     */
    MV_LOGW("feature: enableFeature(%d) is not implemented; 11n is decided by "
            "the firmware and the association parameters",
            (int)feature);
    return kIOReturnUnsupported;
}

bool MarvellAirPort::useAppleRSNSupplicant(IO80211Interface *interface)
{
    (void)interface;

    /*
     * false: this driver runs the 4-way handshake itself.  EAPOL frames are
     * recognised on the RX path (deliverRxFrame()) and handed to the station
     * machine in src/core/mv_station.c, which drives mv_wpa.c; the PTK/GTK that
     * come out of it are installed from the machine's install_ptk/install_gtk
     * operations with mv_cmd_key_material_ptk()/_gtk() before the link is
     * published as up.
     *
     * Returning true would ask the family to drive the handshake through a
     * key-material API whose exact contract is not visible in the vendored
     * headers, and it would then install keys on a schedule this driver cannot
     * observe.  The honest answer is therefore "not us, we do it ourselves".
     */
    return false;
}

bool MarvellAirPort::requiresExplicitMBufRelease(void)
{
    /*
     * false: after outputPacket() returns, the network stack owns the mbuf.
     * outputPacket() therefore must not free it (it does not), and a return
     * value that implies the frame was queued would be a lie.
     */
    return false;
}

/* ---------------------------------------------------------------------- */
/* 8. Helpers                                                             */
/* ---------------------------------------------------------------------- */

void MarvellAirPort::logUnsupported(const char *what, unsigned int request,
                                    int type)
{
    MV_LOGW("ioctl: %s (type %d, request %#x) is not implemented; returning "
            "kIOReturnUnsupported",
            what, type, request);
}

SInt32 MarvellAirPort::rejectSet(unsigned int request, int type)
{
    /*
     * A read-only request arrived as a SET.  This must be an error: returning
     * success would leave Apple's stack believing it stored a value that this
     * driver never read.
     */
    MV_LOGE("ioctl: %s (type %d) is read-only but arrived as a SET (%#x); "
            "refusing instead of pretending it was applied",
            requestName(type), type, request);
    return kIOReturnUnsupported;
}

const char *MarvellAirPort::requestName(int type)
{
    /*
     * Names for the requests this driver knows about; everything else is
     * reported by number.  Keeping the switch here (instead of a table) makes
     * the list of handled requests the same list the dispatch above uses.
     */
    switch (type) {
    case APPLE80211_IOC_POWER:
        return "POWER";
    case APPLE80211_IOC_STATE:
        return "STATE";
    case APPLE80211_IOC_SSID:
        return "SSID";
    case APPLE80211_IOC_BSSID:
        return "BSSID";
    case APPLE80211_IOC_CHANNEL:
        return "CHANNEL";
    case APPLE80211_IOC_RSSI:
        return "RSSI";
    case APPLE80211_IOC_CURRENT_NETWORK:
        return "CURRENT_NETWORK";
    case APPLE80211_IOC_CARD_CAPABILITIES:
        return "CARD_CAPABILITIES";
    case APPLE80211_IOC_SUPPORTED_CHANNELS:
        return "SUPPORTED_CHANNELS";
    case APPLE80211_IOC_COUNTRY_CODE:
        return "COUNTRY_CODE";
    case APPLE80211_IOC_RSN_IE:
        return "RSN_IE";
    case APPLE80211_IOC_CIPHER_KEY:
        return "CIPHER_KEY";
    case APPLE80211_IOC_DRIVER_VERSION:
        return "DRIVER_VERSION";
    case APPLE80211_IOC_HARDWARE_VERSION:
        return "HARDWARE_VERSION";
    case APPLE80211_IOC_SCAN_REQ:
        return "SCAN_REQ";
    case APPLE80211_IOC_SCAN_RESULT:
        return "SCAN_RESULT";
    case APPLE80211_IOC_ASSOCIATE:
        return "ASSOCIATE";
    case APPLE80211_IOC_DISASSOCIATE:
        return "DISASSOCIATE";
    default:
        return "request";
    }
}

/*
 * Vtable padding for 15.x -- see MarvellAirPort.hpp for why these exist.
 *
 * Nothing in this driver calls them, but the framework can: they occupy the
 * indices 15.8.3 uses for the reserved slots it has consumed, and a call goes
 * by index, not by name.  Returning zero keeps the return register defined
 * whatever the unknown signature expects (false / NULL / 0).
 */
unsigned long MarvellAirPort::mvVtablePad0(void) { return 0; }
unsigned long MarvellAirPort::mvVtablePad1(void) { return 0; }
unsigned long MarvellAirPort::mvVtablePad2(void) { return 0; }
unsigned long MarvellAirPort::mvVtablePad3(void) { return 0; }
unsigned long MarvellAirPort::mvVtablePad4(void) { return 0; }
unsigned long MarvellAirPort::mvVtablePad5(void) { return 0; }

