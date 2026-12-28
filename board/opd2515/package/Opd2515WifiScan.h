// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) macOS 27.3 (26C5035r) Apple80211 wire ABI structs,
// static_asserts, capability bitmap, and scan request/result codecs.
// Shared by the Wi-Fi driver, network bridge and host unit tests.
#pragma once

#include "Opd2515Wifi.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_a80211 {

constexpr unsigned long kSiocSa80211 = 0x802869c8UL; // _IOW('i', 200, apple80211req)
constexpr unsigned long kSiocGa80211 = 0xc02869c9UL; // _IOWR('i', 201, apple80211req)

// Apple80211 ioctl request types (26C5035r)
enum ReqType : int32_t {
    kSsid                   = 1,
    kAuthType               = 2,
    kCipherKey              = 3,
    kChannel                = 4,
    kPowerSave              = 5,
    kTxPower                = 7,
    kRate                   = 8,
    kBssid                  = 9,
    kScanReq                = 10,
    kScanResult             = 11,
    kCardCaps               = 12,
    kState                  = 13,
    kPhyMode                = 14,
    kOpMode                 = 15,
    kRssi                   = 16,
    kNoise                  = 17,
    kPower                  = 19,
    kAssociate              = 20,
    kAssociateResult        = 21,
    kDisassociate           = 22,
    kSupportedChannels      = 27,
    kLocale                 = 28,
    kDeauth                 = 29,
    kDriverVersion          = 43,
    kHardwareVersion        = 44,
    kRsnIe                  = 46,
    kWpaIe                  = 47,
    kCountryCode            = 51,
    kMcs                    = 57,
    kScanReqMultiple        = 86,
    kScanCacheClear         = 90,
    kCurrentNetwork         = 103,
    kChannelsInfo           = 207,
    kHwSupportedChannels    = 254,
    kAbortScan              = 382,
    kVirtualIfState         = 503,
    kDeviceTypeInDhcpAllow  = 552,
    kProtocolCleanupComplete = 560,
    kConnectionId           = 563,
};

enum EvCode : uint32_t {
    kEvPowerChanged    = 1,
    kEvSsidChanged     = 2,
    kEvBssidChanged    = 3,
    kEvLinkChanged     = 4,
    kEvAssocDone       = 9,
    kEvScanDone        = 10,
    kEvScanCacheUpdated = 15, // APPLE80211_M_SCAN_CACHE_UPDATED on 26C5035r
    kEvDriverAvailable = 55,
};

constexpr uint32_t kBssCacheMax = 256u;
constexpr uint64_t kBssCacheMaxAgeMs = 60000ULL;

inline bool bssIsFresh(uint64_t nowMs, uint64_t lastSeenMs, uint64_t maxAgeMs = kBssCacheMaxAgeMs) {
    return lastSeenMs != 0 && nowMs >= lastSeenMs && nowMs - lastSeenMs <= maxAgeMs;
}

// Interface link quality for ifnet_set_link_quality(). XNU knows only these steps (net/if_private.h) and rounds up to them.
// 10 (IFNET_LQM_THRESH_ABORT) is missing on purpose: the kernel drops the TCP connections of an interface that reports it.
constexpr int kLinkQualityOff     = -2;
constexpr int kLinkQualityUnknown = -1; // what a new interface has
constexpr int kLinkQualityWeak    = 20;
constexpr int kLinkQualityPoor    = 50;
constexpr int kLinkQualityGood    = 100;

inline int linkQualityStep(int rssiDbm) {
    return rssiDbm >= -75 ? kLinkQualityGood : rssiDbm >= -82 ? kLinkQualityPoor : kLinkQualityWeak;
}

// `last` is the value reported before. A better step needs 3 dB more, so that a signal on the edge does not post an event at
// every reading. 0 dBm and above is no reading: a link that is up stays as it is.
inline int linkQuality(int last, bool up, int rssiDbm) {
    if (!up) return kLinkQualityOff;
    if (rssiDbm >= 0) return last > 0 ? last : kLinkQualityGood;
    const int now = linkQualityStep(rssiDbm);
    if (last <= 0 || now <= last) return now;
    const int sure = linkQualityStep(rssiDbm - 3);
    return sure > last ? sure : last;
}

inline bool hasJoinBssid(const uint8_t *bssid) {
    return bssid && (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5]) != 0u;
}

inline bool isAllZeroSsid(const uint8_t *ssid, uint8_t len) {
    if (!ssid || len == 0u) return false;
    for (uint8_t i = 0u; i < len; ++i) {
        if (ssid[i] != 0u) return false;
    }
    return true;
}

// Select which BSS slot to evict when the cache is full:
// 1) never evict pinnedBssid (connected/joining AP) when other slots exist;
// 2) evict stale (> kBssCacheMaxAgeMs) entries first (oldest lastSeenMs, tie-break weakest RSSI);
// 3) when all candidates are fresh, evict weakest RSSI (tie-break oldest lastSeenMs) so nearby
//    hotspots survive dense -90 dBm office AP floods across 38-channel sweeps.
inline uint32_t selectBssEvictionSlot(const Opd2515WifiBss *aps, uint32_t count,
                                      const uint8_t *pinnedBssid, uint64_t nowMs) {
    if (!aps || count == 0u) return 0u;
    const bool hasPin = hasJoinBssid(pinnedBssid);
    int bestStale = -1;
    int bestFresh = -1;
    int firstNonPin = -1;
    for (uint32_t i = 0u; i < count; ++i) {
        const auto &ap = aps[i];
        if (hasPin && memcmp(ap.bssid, pinnedBssid, 6u) == 0) continue;
        if (firstNonPin < 0) firstNonPin = static_cast<int>(i);
        const bool fresh = bssIsFresh(nowMs, ap.lastSeenMs);
        if (!fresh) {
            if (bestStale < 0 ||
                ap.lastSeenMs < aps[bestStale].lastSeenMs ||
                (ap.lastSeenMs == aps[bestStale].lastSeenMs && ap.rssiDbm < aps[bestStale].rssiDbm)) {
                bestStale = static_cast<int>(i);
            }
        } else {
            if (bestFresh < 0 ||
                ap.rssiDbm < aps[bestFresh].rssiDbm ||
                (ap.rssiDbm == aps[bestFresh].rssiDbm && ap.lastSeenMs < aps[bestFresh].lastSeenMs)) {
                bestFresh = static_cast<int>(i);
            }
        }
    }
    if (bestStale >= 0) return static_cast<uint32_t>(bestStale);
    if (bestFresh >= 0) return static_cast<uint32_t>(bestFresh);
    return (firstNonPin >= 0) ? static_cast<uint32_t>(firstNonPin) : 0u;
}

// A non-null target pins the BSSID, including when a directed scan is needed.
inline int selectJoinBss(const Opd2515WifiBss *aps, uint32_t count, const uint8_t *ssid,
                         uint8_t ssidLen, const uint8_t *target, uint64_t nowMs) {
    if (!aps || !ssid || !ssidLen || ssidLen > sizeof(aps[0].ssid)) return -1;
    int best = -1;
    int bestScore = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &ap = aps[i];
        if (!bssIsFresh(nowMs, ap.lastSeenMs)) continue;
        const bool sameSsid = ap.ssidLen == ssidLen && memcmp(ap.ssid, ssid, ssidLen) == 0;
        if (target) {
            if ((!ap.ssidLen || sameSsid) && memcmp(ap.bssid, target, 6u) == 0)
                return static_cast<int>(i);
            continue;
        }
        if (!sameSsid) continue;
        int score = ap.rssiDbm + ((ap.freqMhz >= 5000u && ap.rssiDbm >= -72) ? 25 : 0);
        if (ap.lastSeenMs != 0u && nowMs > ap.lastSeenMs && (nowMs - ap.lastSeenMs) > 10000ULL) {
            score -= 20;
        }
        if (best < 0 || score > bestScore || (score == bestScore && ap.lastSeenMs > aps[best].lastSeenMs)) {
            best = static_cast<int>(i);
            bestScore = score;
        }
    }
    return best;
}

// Apple80211 AUTH_UPPER values returned by IOC_AUTH_TYPE.  The macOS 27
// eapolclient association gate accepts the EAP/802.1X family below; 0x0080 is
// the observed WPA2-Enterprise member required before CIPHER_KEY/MSK delivery.
constexpr uint32_t kAuthUpperWpa2Psk       = 0x0010u;
constexpr uint32_t kAuthUpperWpa3Sae       = 0x0040u;
constexpr uint32_t kAuthUpperWpa2Enterprise = 0x0080u;
constexpr uint32_t kAuthUpperEapFamilyMask = 0x8000u | 0x4000u | 0x0800u | 0x0080u | 0x0004u | 0x0001u;

// A completion alone does not say whether any BSS was refreshed. Access
// under the Wi-Fi lock. Cached replies never begin a firmware scan.
struct ScanCacheRefresh {
    uint32_t id;
    bool changed;

    void begin(uint32_t scanId) { id = scanId; changed = false; }
    void noteBss() { if (id) changed = true; }
    void cancel() { begin(0); }
    bool finish(uint32_t scanId, bool success) {
        if (!id || id != scanId) return false;
        const bool publish = success && changed;
        cancel();
        return publish;
    }
};

enum AssocResultCode : int32_t {
    kAssocPending = 0,
    kAssocOk      = 1,
    kAssocFailed  = 2,
    kAssocTimeout = 9,
    kAssocBadKey  = 21,
};

struct Apple80211Req {
    char     req_if_name[16];
    int32_t  req_type;
    int32_t  req_val;
    uint32_t req_len;
    uint32_t req_kernel;
    uint64_t req_data;
};
static_assert(sizeof(Apple80211Req) == 40 && __builtin_offsetof(Apple80211Req, req_data) == 32,
              "Apple80211Req ABI layout");

struct WifiChannel {
    uint32_t version;
    uint32_t channel;
    uint32_t flags;
};
static_assert(sizeof(WifiChannel) == 12, "WifiChannel ABI layout");

struct ChannelsList {
    uint32_t    version;
    uint32_t    count;
    WifiChannel list[401];
    uint32_t    unused;
};
static_assert(sizeof(ChannelsList) == 4824, "ChannelsList ABI layout");

// CHANNELS_INFO (207): 0x2720 (10016) bytes (26C5035r copyChanInfoListForInterfaceWithName)
struct ChannelsInfo {
    uint8_t  unknown0[12];
    uint16_t count;
    uint8_t  unknown1[800];
    uint8_t  number[400];
    uint8_t  indoor[400];
    uint8_t  dfs[400];
    uint8_t  passive[400];
    uint8_t  wide40[400];
    uint8_t  wide80[400];
    uint8_t  unknown2[1602];
    uint32_t flags[400];
    uint8_t  unknown3[3600];
} __attribute__((packed));
static_assert(sizeof(ChannelsInfo) == 0x2720 &&
              __builtin_offsetof(ChannelsInfo, count) == 0x0c &&
              __builtin_offsetof(ChannelsInfo, number) == 0x32e &&
              __builtin_offsetof(ChannelsInfo, dfs) == 0x64e &&
              __builtin_offsetof(ChannelsInfo, passive) == 0x7de &&
              __builtin_offsetof(ChannelsInfo, flags) == 0x12d0,
              "26C5035r ChannelsInfo ABI layout");

// DRIVER_AVAILABLE (event 55): 0xf8 (248) bytes, available at +8 (requires XNU KEV cluster patch)
struct DriverAvailableEvent {
    uint32_t version;
    uint32_t flags;
    uint32_t available;
    uint32_t unused0;
    uint32_t reason;
    uint32_t subreason;
    uint8_t  unused1[0xf8 - 24];
};
static_assert(sizeof(DriverAvailableEvent) == 0xf8 &&
              __builtin_offsetof(DriverAvailableEvent, available) == 8,
              "26C5035r DriverAvailableEvent ABI layout");

constexpr uint32_t kScanResultBytes   = 0x8e8u;
constexpr uint32_t kScanElementsOff   = 0x8cu;
constexpr uint32_t kScanElementsMax   = 2048u;
constexpr uint32_t kScanTimestampOff  = 0x8d0u;

struct ScanResult {
    uint32_t    version;
    WifiChannel ch;
    uint16_t    noise_known;
    int16_t     noise;
    int16_t     snr;
    int16_t     rssi;
    uint16_t    beacon_interval;
    uint16_t    capability;
    uint8_t     bssid[6];
    uint8_t     rate_count;
    uint8_t     unused0;
    uint32_t    rates[15];
    uint8_t     ssid_length;
    uint8_t     ssid[32];
    uint8_t     unused1[3];
    uint32_t    age_ms;
    uint8_t     flags;
    uint8_t     unused2;
    uint16_t    elements_length;
    uint8_t     elements[kScanElementsMax];
    uint8_t     unused3[68];
    uint64_t    timestamp;
    uint8_t     unused4[16];
};
static_assert(sizeof(ScanResult) == kScanResultBytes &&
              __builtin_offsetof(ScanResult, ssid_length) == 0x60 &&
              __builtin_offsetof(ScanResult, age_ms) == 0x84 &&
              __builtin_offsetof(ScanResult, elements) == kScanElementsOff &&
              __builtin_offsetof(ScanResult, timestamp) == kScanTimestampOff,
              "26C5035r ScanResult ABI layout");

struct AssocParams {
    uint32_t ssid_length;
    uint8_t  ssid[32];
    uint8_t  bssid[6];
    uint8_t  unused[2];
    uint32_t key_version;
    uint32_t key_length;
    uint32_t key_cipher;
    uint16_t key_flags;
    uint16_t key_index;
    uint8_t  key[64];
};
static_assert(sizeof(AssocParams) == 0x7c &&
              __builtin_offsetof(AssocParams, key_length) == 0x30 &&
              __builtin_offsetof(AssocParams, key_cipher) == 0x34 &&
              __builtin_offsetof(AssocParams, key) == 0x3c,
              "AssocParams ABI layout");

struct AssocReqLegacy {
    uint32_t    version;
    uint16_t    mode;
    uint16_t    auth_lower;
    uint16_t    auth_upper;
    uint16_t    unused;
    AssocParams network;
    uint8_t     rest[0x250 - 0x88];
};
static_assert(sizeof(AssocReqLegacy) == 592 && __builtin_offsetof(AssocReqLegacy, network) == 0x0c &&
              __builtin_offsetof(AssocReqLegacy, network.bssid) == 0x30,
              "AssocReqLegacy ABI layout");

// Apple80211 SET(APPLE80211_IOC_CIPHER_KEY=3) descriptor used by macOS
// eapolclient after WPA2-Enterprise EAP success. The 64-byte MSK starts at
// offset 0x10; RSN PMK is the first 32 bytes. Disassembly of the macOS 27
// eapolclient confirms a 0x94-byte Apple80211Set payload with this layout.
struct Apple80211CipherKey {
    uint32_t version;
    uint32_t key_length;
    uint32_t cipher;
    uint16_t flags;
    uint16_t index;
    uint8_t  key[128];
    uint8_t  tail[0x94u - 0x10u - 128u];
};
static_assert(sizeof(Apple80211CipherKey) == 0x94u, "Apple80211CipherKey ABI size");
static_assert(__builtin_offsetof(Apple80211CipherKey, key_length) == 0x04u, "key_length offset");
static_assert(__builtin_offsetof(Apple80211CipherKey, key) == 0x10u, "key offset");

struct AssocReq27 {
    uint32_t    version;
    uint16_t    mode;
    uint16_t    unused;
    uint32_t    auth_lower;
    uint32_t    auth_upper;
    AssocParams network;
    uint8_t     rest[0x290 - 0x8c];
};
static_assert(sizeof(AssocReq27) == 656 && __builtin_offsetof(AssocReq27, network) == 0x10 &&
              __builtin_offsetof(AssocReq27, network.bssid) == 0x34,
              "AssocReq27 ABI layout");

struct AssocEvent27 {
    uint8_t  attempts[10][52];
    uint32_t reserved[2];
    uint32_t reason;
    uint32_t result;
    uint32_t has_result;
    uint8_t  join_addr[6];
    uint8_t  join_pad[2];
};
static_assert(sizeof(AssocEvent27) == 548 &&
              __builtin_offsetof(AssocEvent27, result) == 0x214 &&
              __builtin_offsetof(AssocEvent27, has_result) == 0x218 &&
              __builtin_offsetof(AssocEvent27, join_addr) == 0x21c,
              "26C5035r AssocEvent27 ABI layout");

struct LinkEvent {
    uint8_t  down;
    uint8_t  unused0[3];
    int32_t  rssi;
    uint16_t snr;
    uint16_t noise;
    uint8_t  unused1[4];
    uint8_t  involuntary;
    uint8_t  unused2[3];
    uint32_t reason;
    uint32_t subreason;
    uint8_t  unused3[4];
};
static_assert(sizeof(LinkEvent) == 32, "LinkEvent ABI layout");

// Card capabilities bitmap (23 bytes for macOS 27.3 26C5035r):
// AES/CCMP, WPA2, WME, SGI20, NAMED_SCAN(22), SCAN_DONE_EVENT(46), MFP_CAPABLE(48), MFP_REQUIRED(49), SAE(75), SAE_SHA256(76).
constexpr uint32_t kCapsBytes = 23u;
inline void fillCardCaps(uint8_t caps[kCapsBytes]) {
    static const uint8_t bits[] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 22, 46, 48, 49, 75, 76 };
    memset(caps, 0, kCapsBytes);
    for (size_t i = 0; i < sizeof(bits); ++i) {
        caps[bits[i] / 8u] |= static_cast<uint8_t>(1u << (bits[i] % 8u));
    }
}

inline bool isRadarChannelMhz(uint32_t mhz) {
    return mhz >= 5260u && mhz <= 5720u;
}

inline void fillChannel(WifiChannel &c, uint32_t mhz) {
    c.version = 1u;
    if (mhz >= 5955u && mhz <= 7115u) {
        c.channel = (mhz - 5950u) / 5u;
        c.flags = 0x2u | 0x2000u; // 20MHz | 6GHz
    } else if (mhz >= 4900u) {
        c.channel = (mhz - 5000u) / 5u;
        c.flags = 0x2u | 0x10u; // 20MHz | 5GHz
    } else {
        c.channel = (mhz == 2484u) ? 14u : ((mhz >= 2412u) ? (mhz - 2407u) / 5u : 1u);
        c.flags = 0x2u | 0x8u;  // 20MHz | 2.4GHz
    }
}

// The width of the connection in the record of its channel: one flag each for 20, 40, 80 and 160 MHz. A list of channels keeps 20 MHz.
inline void setChannelWidth(WifiChannel &c, uint32_t mhz) {
    c.flags = (c.flags & ~0xc06u) | (mhz >= 160u ? 0x800u : mhz >= 80u ? 0x400u : mhz >= 40u ? 0x4u : 0x2u);
}

inline uint32_t channelToMhz(uint32_t channel, uint32_t flags) {
    if (flags & 0x2000u) {
        if (channel >= 1u && channel <= 233u) return 5950u + 5u * channel;
        return 0u;
    }
    if (flags & 0x8u) {
        if (channel == 14u) return 2484u;
        if (channel >= 1u && channel <= 13u) return 2407u + 5u * channel;
        return 0u;
    }
    if (flags & 0x10u) {
        if (channel >= 1u && channel <= 196u) return 5000u + 5u * channel;
        return 0u;
    }
    return 0u;
}

inline uint32_t scanRdU32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, 4u);
    return v;
}

// kScanReq (10) and kScanReqMultiple (86) channel & SSID parsers (26C5035r __getScanData layout)
constexpr uint32_t kScanMultipleSsidCountOff = 0x08u;
constexpr uint32_t kScanMultipleSsidsOff     = 0x0cu;
constexpr uint32_t kScanMultipleSsidEntrySz  = 40u;
constexpr uint32_t kScanMultipleSsidMax      = 10u;
constexpr uint32_t kScanMultipleTypeOff      = 0x200u;
constexpr uint32_t kScanOneChanCountOff      = 0x44u;
constexpr uint32_t kScanOneChansOff          = 0x48u;
constexpr uint32_t kScanMultChanCountOff     = 0x210u;
constexpr uint32_t kScanMultChansOff         = 0x214u;
constexpr uint32_t kScanChanEntrySz          = 12u;
constexpr uint32_t kScanMaxChansRead         = 128u;
constexpr uint32_t kScanMaxFreqs             = 64u;

constexpr uint32_t kDefaultScanFreqCount = 38u;
static const uint32_t kDefaultScanFreqs[kDefaultScanFreqCount] = {
    2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u, 2447u, 2452u, 2457u, 2462u, 2467u, 2472u,
    5180u, 5200u, 5220u, 5240u,
    5260u, 5280u, 5300u, 5320u,
    5500u, 5520u, 5540u, 5560u, 5580u, 5600u, 5620u, 5640u, 5660u, 5680u, 5700u, 5720u,
    5745u, 5765u, 5785u, 5805u, 5825u,
};

// A single channel sweep is not evidence that the whole band was scanned.
// Accessed under the Wi-Fi lock. Only completed wildcard sweeps can satisfy
// later requests. Keep the existing 20-second limit and use no heap storage.
struct ScanCoverage {
    static_assert(kDefaultScanFreqCount <= 64u, "coverage mask size");
    uint64_t completed[kDefaultScanFreqCount];
    uint64_t pending;

    static uint64_t bit(uint32_t mhz) {
        for (uint32_t i = 0; i < kDefaultScanFreqCount; ++i)
            if (kDefaultScanFreqs[i] == mhz) return 1ULL << i;
        return 0;
    }
    void clear() {
        memset(completed, 0, sizeof(completed));
        pending = 0;
    }
    void begin(const uint32_t *freqs, uint32_t count, bool wildcard) {
        pending = 0;
        if (!wildcard || !freqs || count > kScanMaxFreqs) return;
        for (uint32_t i = 0; i < count; ++i) pending |= bit(freqs[i]);
    }
    void finish(bool successful, uint64_t now) {
        if (successful) {
            for (uint32_t i = 0; i < kDefaultScanFreqCount; ++i)
                if (pending & (1ULL << i)) completed[i] = now;
        }
        pending = 0;
    }
    bool covers(const uint32_t *freqs, uint32_t count, uint64_t now, uint64_t maxAgeMs = 20000ULL) const {
        if (!count) { freqs = kDefaultScanFreqs; count = kDefaultScanFreqCount; }
        if (!freqs || count > kScanMaxFreqs) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t mask = bit(freqs[i]);
            if (!mask) return false;
            const uint64_t seen = completed[__builtin_ctzll(mask)];
            if (!seen || now < seen || now - seen >= maxAgeMs) return false;
        }
        return true;
    }
};

struct ScanMultipleParsed {
    uint32_t named;
    uint32_t wildcard;
    uint32_t scanType;
    uint8_t  length[kScanMultipleSsidMax];
    uint8_t  ssid[kScanMultipleSsidMax][32];
};

inline bool parseScanMultiple(const uint8_t *req, size_t size, ScanMultipleParsed *out) {
    if (!req || !out) return false;
    memset(out, 0, sizeof(*out));
    if (size < kScanMultipleTypeOff + 4u) return false;
    const uint32_t count = scanRdU32(req + kScanMultipleSsidCountOff);
    if (count > kScanMultipleSsidMax) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *ent = req + kScanMultipleSsidsOff + i * kScanMultipleSsidEntrySz;
        const uint32_t len = scanRdU32(ent + 4u);
        if (len > 32u) return false;
        if (len == 0u) {
            out->wildcard = 1u;
            continue;
        }
        out->length[out->named] = static_cast<uint8_t>(len);
        memcpy(out->ssid[out->named], ent + 8u, len);
        out->named++;
    }
    out->scanType = scanRdU32(req + kScanMultipleTypeOff);
    return true;
}

// A wildcard scan of all channels (no list) or of more than three is a background sweep, also when it names a network:
// airportd adds the names of known networks to its sweeps. Without the wildcard it looks for the named networks only.
inline bool scanIsBackgroundSweep(bool wildcard, uint32_t numFreqs) {
    return wildcard && (numFreqs == 0u || numFreqs > 3u);
}

struct QueuedNetScan {
    bool     pending;
    bool     targeted;
    bool     wildcard;
    uint8_t  numSsids;
    uint8_t  ssidLens[kScanMultipleSsidMax];
    uint8_t  ssids[kScanMultipleSsidMax][32];
    uint32_t numFreqs;
    uint32_t freqs[kScanMaxFreqs];
};

// Serialize concurrent targeted scans (e.g., user clicking a hotspot while WiFiAgent's
// 25/38-ch background scan or 500ms cached-scan timer is active) without double-chaining
// wildcard background scans. Accessed under gNet.ioctlLock.
struct NetScanQueue {
    bool          activeTargeted;
    bool          cachedTimerActive;
    QueuedNetScan queued;

    void reset() {
        activeTargeted = false;
        cachedTimerActive = false;
        memset(&queued, 0, sizeof(queued));
    }

    void beginActive(bool targeted, bool cachedTimer) {
        activeTargeted = targeted;
        cachedTimerActive = cachedTimer;
    }

    bool enqueueWhileBusy(const QueuedNetScan &req, bool *outShouldAbortActive) {
        if (outShouldAbortActive) *outShouldAbortActive = false;
        if (!req.targeted && req.numFreqs == 0u) return false;
        if (req.targeted) {
            queued = req;
            queued.pending = true;
            if (outShouldAbortActive) *outShouldAbortActive = !activeTargeted && !cachedTimerActive;
            return true;
        }
        // Complementary band scan (e.g. 5 GHz nFreqs=25 arriving 10ms behind 2.4 GHz nFreqs=13):
        // queue or merge unique frequencies instead of dropping 5 GHz on the floor.
        if (!queued.pending) {
            queued = req;
            queued.pending = true;
            return true;
        }
        if (queued.targeted) {
            // Keep pending targeted scan ahead of background band sweeps.
            return false;
        }
        queued.wildcard = queued.wildcard || req.wildcard;
        for (uint32_t i = 0u; i < req.numFreqs && queued.numFreqs < kScanMaxFreqs; ++i) {
            const uint32_t f = req.freqs[i];
            bool dup = false;
            for (uint32_t j = 0u; j < queued.numFreqs; ++j) {
                if (queued.freqs[j] == f) { dup = true; break; }
            }
            if (!dup) queued.freqs[queued.numFreqs++] = f;
        }
        return true;
    }

    bool takeFollowup(QueuedNetScan *out) {
        if (!queued.pending || !out) return false;
        *out = queued;
        out->pending = false;
        memset(&queued, 0, sizeof(queued));
        activeTargeted = out->targeted;
        cachedTimerActive = false;
        return true;
    }
};

inline void pickScanMultipleTarget(const ScanMultipleParsed &s, const uint8_t **ssid, uint32_t *len) {
    if (s.named == 1u && !s.wildcard) {
        *ssid = s.ssid[0];
        *len  = s.length[0];
        return;
    }
    *ssid = nullptr;
    *len  = 0u;
}

inline uint32_t parseScanFrequencies(const uint8_t *req, size_t size,
                                     uint32_t countOff, uint32_t listOff,
                                     uint32_t outMhz[kScanMaxFreqs]) {
    if (!req || size < static_cast<size_t>(countOff) + 4u) return 0u;
    const uint32_t count = scanRdU32(req + countOff);
    if (count == 0u || count > kScanMaxChansRead ||
        size < static_cast<size_t>(listOff) + static_cast<size_t>(count) * kScanChanEntrySz) {
        return 0u;
    }
    uint32_t n = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *ent = req + listOff + i * kScanChanEntrySz;
        const uint32_t mhz = channelToMhz(scanRdU32(ent + 4u), scanRdU32(ent + 8u));
        if (!mhz) continue;
        bool dup = false;
        for (uint32_t k = 0; k < n; ++k) {
            if (outMhz[k] == mhz) { dup = true; break; }
        }
        if (dup) continue;
        if (n >= kScanMaxFreqs) return 0u; // fall back to full sweep
        outMhz[n++] = mhz;
    }
    return n;
}

// Truncate an 802.11 IE stream strictly on TLV boundaries so CoreWLAN never sees a half-TLV.
inline uint32_t trimIeToBoundary(const uint8_t *ies, uint32_t len, uint32_t cap) {
    if (!ies || len == 0u || cap < 2u) return 0u;
    const uint32_t lim = len < cap ? len : cap;
    uint32_t off = 0u;
    while (off + 2u <= lim) {
        uint32_t elemLen = 2u + static_cast<uint32_t>(ies[off + 1u]);
        if (off + elemLen > lim) break;
        off += elemLen;
    }
    return off;
}

inline void stampScanResult(ScanResult &r, const uint8_t *ies, uint32_t ieLen,
                            uint32_t ageMs, uint64_t nowNs, uint32_t reqBytes) {
    uint16_t room = 0u;
    if (reqBytes > kScanElementsOff) {
        uint32_t avail = reqBytes - kScanElementsOff;
        room = static_cast<uint16_t>(avail < kScanElementsMax ? avail : kScanElementsMax);
    }
    // CoreWLAN parses this field as a sequence of complete information elements.
    const uint16_t copyLen = static_cast<uint16_t>(trimIeToBoundary(ies, ieLen, room));
    r.age_ms = ageMs;
    const uint64_t ageNs = static_cast<uint64_t>(ageMs) * 1000000ULL;
    r.timestamp = nowNs > ageNs ? nowNs - ageNs : 0ULL;
    r.elements_length = copyLen;
    if (copyLen > 0u && ies) memcpy(r.elements, ies, copyLen);
}

// IEEE 802.11 / cfg80211_get_bss_channel primary channel & off-channel bleed resolution.
// Prevents adjacent-channel bleed (e.g., strong 5 GHz 80 MHz AP on ch 36 / 5180 MHz heard
// while dwelling on ch 48 / 5240 MHz) from poisoning the cached BSS frequency/channel or
// clobbering fresh on-channel RSSI/IE observations.
constexpr uint64_t kBssFreshWindowMs = 60000ULL;

struct BssChannelInfo {
    uint16_t primaryFreqMhz;
    uint8_t  primaryChan;
    uint8_t  dsChan;          // IE 3 (DS Parameter Set) if seen, else 0
    uint8_t  htPrimaryChan;   // IE 61 (HT Operation) body[0] if seen, else 0
    bool     fromIe;          // True when primaryFreqMhz came from a valid IE 3 or IE 61
    bool     offChannelBleed; // True when rxFreqMhz != 0 && primaryFreqMhz != 0 && rxFreqMhz != primaryFreqMhz
};

struct BssCacheUpdateDecision {
    bool acceptFreq;      // Update ap.freqMhz and ap.channel to ch.primaryFreqMhz / ch.primaryChan
    bool acceptRssi;      // Update ap.rssiDbm / beaconInt / caps / lastSeenMs
    bool acceptIe;        // Eligible to update ap.ie (caller still applies hidden-SSID guard)
    bool channelChanged;  // Existing entry's declared primaryFreqMhz changed
    bool suppressedBleed; // Off-channel bleed against an already-fresh same-channel entry
};

inline bool isValid5gPrimaryChan(uint8_t ch) {
    if (ch >= 36u && ch <= 64u)   return (ch & 3u) == 0u;
    if (ch >= 100u && ch <= 144u) return (ch & 3u) == 0u;
    if (ch >= 149u && ch <= 177u) return ((ch - 149u) & 3u) == 0u;
    return false;
}

inline uint16_t bssChanToFreqForBand(uint8_t ch, uint32_t rxFreqMhz) {
    if (rxFreqMhz >= 5955u && rxFreqMhz <= 7115u) {
        // 6 GHz: IE 3 / IE 61 do not carry 6 GHz channel numbers; rely on rxFreqMhz.
        return 0u;
    }
    if (rxFreqMhz >= 4900u && rxFreqMhz < 5955u) {
        if (isValid5gPrimaryChan(ch)) {
            return static_cast<uint16_t>(5000u + static_cast<uint32_t>(ch) * 5u);
        }
        return 0u;
    }
    if (rxFreqMhz >= 2412u && rxFreqMhz <= 2484u) {
        if (ch >= 1u && ch <= 13u) return static_cast<uint16_t>(2407u + static_cast<uint32_t>(ch) * 5u);
        if (ch == 14u) return 2484u;
        return 0u;
    }
    if (rxFreqMhz == 0u) {
        if (ch >= 1u && ch <= 13u) return static_cast<uint16_t>(2407u + static_cast<uint32_t>(ch) * 5u);
        if (ch == 14u) return 2484u;
        if (isValid5gPrimaryChan(ch)) return static_cast<uint16_t>(5000u + static_cast<uint32_t>(ch) * 5u);
    }
    return 0u;
}

inline uint8_t bssFreqToChan(uint32_t freqMhz) {
    if (freqMhz >= 2412u && freqMhz <= 2472u) return static_cast<uint8_t>((freqMhz - 2407u) / 5u);
    if (freqMhz == 2484u) return 14u;
    if (freqMhz >= 5180u && freqMhz <= 5885u) return static_cast<uint8_t>((freqMhz - 5000u) / 5u);
    if (freqMhz >= 5955u && freqMhz <= 7115u) return static_cast<uint8_t>((freqMhz - 5950u) / 5u);
    return 0u;
}

inline BssChannelInfo resolveBssChannelFromIes(const uint8_t *ies, uint32_t ieLen, uint32_t rxFreqMhz) {
    BssChannelInfo info = {};
    if (ies && ieLen >= 2u) {
        uint32_t off = 0u;
        while (off + 2u <= ieLen) {
            const uint8_t id = ies[off];
            const uint8_t il = ies[off + 1u];
            off += 2u;
            if (off + il > ieLen) break;
            if (id == 3u && il >= 1u && info.dsChan == 0u) {
                info.dsChan = ies[off];
            } else if (id == 61u && il >= 1u && info.htPrimaryChan == 0u) {
                info.htPrimaryChan = ies[off];
            }
            off += il;
        }
    }

    const uint16_t dsFreq = bssChanToFreqForBand(info.dsChan, rxFreqMhz);
    const uint16_t htFreq = bssChanToFreqForBand(info.htPrimaryChan, rxFreqMhz);
    if (dsFreq != 0u) {
        info.primaryFreqMhz = dsFreq;
        info.primaryChan    = info.dsChan;
        info.fromIe         = true;
    } else if (htFreq != 0u) {
        info.primaryFreqMhz = htFreq;
        info.primaryChan    = info.htPrimaryChan;
        info.fromIe         = true;
    } else if (rxFreqMhz != 0u) {
        info.primaryFreqMhz = static_cast<uint16_t>(rxFreqMhz);
        info.primaryChan    = bssFreqToChan(rxFreqMhz);
        info.fromIe         = false;
    }

    info.offChannelBleed = (rxFreqMhz != 0u &&
                            info.primaryFreqMhz != 0u &&
                            rxFreqMhz != static_cast<uint32_t>(info.primaryFreqMhz));
    return info;
}

inline BssCacheUpdateDecision evaluateBssCacheUpdate(uint16_t existingFreqMhz,
                                                     uint64_t existingLastSeenMs,
                                                     uint16_t existingIeLen,
                                                     const BssChannelInfo &ch,
                                                     uint64_t nowMs) {
    BssCacheUpdateDecision d = {};
    const bool hasExisting = (existingFreqMhz != 0u && existingLastSeenMs != 0u);
    const bool existingFresh = hasExisting &&
                               (nowMs >= existingLastSeenMs) &&
                               ((nowMs - existingLastSeenMs) <= kBssFreshWindowMs);
    const bool samePrimary = hasExisting &&
                             (ch.primaryFreqMhz == 0u || ch.primaryFreqMhz == existingFreqMhz);
    d.channelChanged = hasExisting &&
                       (ch.primaryFreqMhz != 0u) &&
                       (ch.primaryFreqMhz != existingFreqMhz);

    if (ch.offChannelBleed && existingFresh && samePrimary) {
        d.acceptFreq      = false;
        d.acceptRssi      = false;
        d.acceptIe        = (existingIeLen == 0u);
        d.suppressedBleed = true;
        return d;
    }

    d.acceptFreq      = (ch.primaryFreqMhz != 0u);
    d.acceptRssi      = true;
    d.acceptIe        = true;
    d.suppressedBleed = false;
    return d;
}

} // namespace opd2515_a80211
