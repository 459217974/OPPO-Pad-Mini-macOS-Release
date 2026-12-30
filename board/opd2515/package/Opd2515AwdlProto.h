// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 (zero XNU dependency) Apple AWDL L2 wire protocol engine for OPD2515 WCN7750.
//
// Shared directly between kernel driver (Opd2515Wifi.cpp / Opd2515WifiAwdl.cpp) and
// Mac host ASan+UBSan unit test suite (tests/awdl_host_test.cpp) — single source of truth.
//
// Covers:
//   - AWDL PSF/MIF 802.11 Management Action frame codec (Category 0x7f, OUI 00:17:f2, Type 0x08)
//   - Sync Params (0x04), ChanSeq (0x05), Election v1/v2 (0x0b/0x17), DataPathState (0x0c), Version (0x15)
//   - 802.11 QoS-Data RAW (ToDS=0, FromDS=0, BSSID 00:25:00:ff:94:73, LLC/SNAP 00:17:f2:08:00) <-> Ethernet
//   - QTimer/CNTVCT_EL0 calibrated 64-bit TSF clock + 32-bit RX TSF wrap reconstruction + 16-slot AW schedule
//   - Election tree & bounded 16-slot LRU peer table with explicit aging & zero-silence drop counters
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515WifiProto.h"

namespace opd2515_awdl {

// ---- Hardware / WCN7750 hard-boundary invariants ----
// Verified from wpss_seg06.elf @ 0xc03ee950 / 0xc03e34c4..0xc03e36d0 / 0xc03ea7f4:
//   WMI_VDEV_TYPE_AP   = 1 (opmode=2): allocates vdev+0x210, schedules radio on VDEV_START,
//                                      skips beacon TX when no BCN_TMPL is sent, multi-peer RAW!
//   WMI_VDEV_TYPE_IBSS = 3 (opmode=0): omits vdev+0x210 allocator -> NULL deref at 0xc03ea7f8 in VDEV_UP!
//   WMI_VDEV_TYPE_OCB  = 6           : HARD ASSERTION at 0xc03ee9f8 in VDEV_CREATE!
constexpr uint32_t kWmiVdevTypeAp   = 1u;
constexpr uint32_t kWmiVdevTypeIbss = 3u;
constexpr uint32_t kWmiVdevTypeOcb  = 6u;

inline constexpr bool isAllowedAwdlVdevType(uint32_t vdevType) {
    return vdevType == kWmiVdevTypeAp && vdevType != kWmiVdevTypeOcb && vdevType != kWmiVdevTypeIbss;
}
static_assert(isAllowedAwdlVdevType(kWmiVdevTypeAp), "AWDL must use WMI_VDEV_TYPE_AP (1, beaconless RAW)");
static_assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss), "WMI_VDEV_TYPE_IBSS (3) NULL-derefs vdev+0x210 in VDEV_UP");
static_assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb), "WMI_VDEV_TYPE_OCB (6) crashes WPSS");

// ---- AWDL Wire Constants ----
constexpr uint8_t  kAwdlBssid[6]     = { 0x00u, 0x25u, 0x00u, 0xffu, 0x94u, 0x73u };
constexpr uint8_t  kAwdlBcast[6]     = { 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu };
constexpr uint8_t  kAwdlOui[3]       = { 0x00u, 0x17u, 0xf2u };
constexpr uint8_t  kAwdlLlcSnap[8]   = { 0xaau, 0xaau, 0x03u, 0x00u, 0x17u, 0xf2u, 0x08u, 0x00u };

constexpr uint8_t  kAwdlCategoryVendor = 0x7fu;
constexpr uint8_t  kAwdlType           = 0x08u;
constexpr uint8_t  kAwdlVersion10      = 0x10u;
constexpr uint8_t  kAwdlSubtypePsf     = 0x00u;
constexpr uint8_t  kAwdlSubtypeMif     = 0x03u;

constexpr uint16_t kAwdlDataMagicLe    = 0x0403u; // Apple AWDL_DATA_HEAD (wire bytes 0x03, 0x04)
constexpr uint32_t kAwdlAfHdrLen       = 16u;
constexpr uint32_t kAwdl80211MgmtHdr   = 24u;
constexpr uint32_t kAwdl80211QosHdr    = 26u;
constexpr uint32_t kAwdlRawDataHdrLen  = 26u + 8u + 8u; // 802.11 QoS(26) + LLC/SNAP(8) + AWDL Data(8) = 42 B

constexpr uint32_t kAwdlTuUs           = 1024u;
constexpr uint32_t kAwdlAwPeriodTu     = 16u;
constexpr uint32_t kAwdlAwUs           = kAwdlAwPeriodTu * kAwdlTuUs; // 16384 us
constexpr uint32_t kAwdlEawSlots       = 16u;
constexpr uint32_t kAwdlAwsPerSlot     = 4u;                          // step_count = 3 => 4 AWs = 64 TU
constexpr uint32_t kAwdlSlotUs         = kAwdlAwUs * kAwdlAwsPerSlot; // 65536 us
constexpr uint32_t kAwdlMaxPeers       = 16u;
constexpr uint32_t kAwdlPeerTimeoutMs  = 20000u;

// AWDL TLV Types (3-byte header: u8 type, le16 len) — Apple AWDL / OWL verified wire IDs
constexpr uint8_t kTlvSsthReq          = 0x00u;
constexpr uint8_t kTlvServiceReq       = 0x01u;
constexpr uint8_t kTlvServiceResp      = 0x02u;
constexpr uint8_t kTlvSyncParams       = 0x04u; // 73 B (33 B fixed + 38 B embedded ChanSeq + 2 B pad)
constexpr uint8_t kTlvElectionV1       = 0x05u; // 21 B (NOT ChanSeq!)
constexpr uint8_t kTlvServiceParams    = 0x06u; // 9 B
constexpr uint8_t kTlvHtCaps           = 0x07u; // 8 B
constexpr uint8_t kTlvDataPathState    = 0x0cu; // 15 B
constexpr uint8_t kTlvArpa             = 0x10u; // hostname
constexpr uint8_t kTlvVhtCaps          = 0x11u; // IEEE 802.11 container
constexpr uint8_t kTlvChanSeq          = 0x12u; // 41 B (38 B ChanSeq + 3 B pad)
constexpr uint8_t kTlvSyncTree         = 0x14u; // 6 B * depth
constexpr uint8_t kTlvVersion          = 0x15u; // 2 B
constexpr uint8_t kTlvNanSync          = 0x17u; // NAN sync (NOT ElectionV2!)
constexpr uint8_t kTlvElectionV2       = 0x18u; // 40 B

// AWDL Channel Sequence Encoding (struct awdl_chanseq.encoding)
constexpr uint8_t kChanEncSimple       = 0u; // 1 B/slot: {chan}
constexpr uint8_t kChanEncLegacy       = 1u; // 2 B/slot: {flags, chan}
constexpr uint8_t kChanEncOpClass      = 3u; // 2 B/slot: {chan, opclass}

// ---- Endian Helpers ----
inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rdBe16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline void wrBe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

inline void deriveAwdlMac(const uint8_t en0Mac[6], uint8_t out[6]) {
    memcpy(out, en0Mac, 6u);
    out[0] = static_cast<uint8_t>(((out[0] ^ 0x04u) & 0xfcu) | 0x02u);
}

inline uint32_t chanToFreqMhz(uint8_t ch) {
    if (ch >= 1u && ch <= 13u) return 2407u + static_cast<uint32_t>(ch) * 5u;
    if (ch == 14u) return 2484u;
    if (ch >= 36u && ch <= 177u) return 5000u + static_cast<uint32_t>(ch) * 5u;
    return 0u;
}

inline uint8_t freqMhzToChan(uint32_t mhz) {
    if (mhz >= 2412u && mhz <= 2472u) return static_cast<uint8_t>((mhz - 2407u) / 5u);
    if (mhz == 2484u) return 14u;
    if (mhz >= 5180u && mhz <= 5885u) return static_cast<uint8_t>((mhz - 5000u) / 5u);
    return 0u;
}

inline uint8_t chanToOpClass(uint8_t ch) {
    // Matches Apple AWDL / OWL CHAN_OPCLASS_* (ch 6 -> 0x51/81, ch 44/149 -> 0x80/128)
    if (ch >= 1u && ch <= 13u) return 81u;
    if (ch >= 36u && ch <= 48u) return 128u;
    if (ch >= 149u && ch <= 165u) return 128u;
    if (ch >= 52u && ch <= 64u) return 118u;
    if (ch >= 100u && ch <= 144u) return 121u;
    return 81u;
}

inline uint8_t decodeLegacyChanEntry(uint8_t flags, uint8_t chan) {
    if (chan == 0u) return 0u;
    if (chanToFreqMhz(chan) != 0u) {
        // Apple macOS 27 40 MHz center channels in legacy encoding:
        //   0x1d 0x97 (center 151, lower) -> primary 149
        //   0x1e 0x36 (center 54, upper)  -> primary 56
        if (chan == 151u) return 149u;
        if (chan == 159u) return 157u;
        if (chan == 38u)  return 36u;
        if (chan == 46u)  return 44u;
        if (chan == 54u)  return (flags & 0x02u) ? 56u : 52u;
        if (chan == 62u)  return (flags & 0x02u) ? 64u : 60u;
        return chan;
    }
    return 0u;
}

inline bool parseAwdlChanSeqBody(const uint8_t *cs, uint32_t csLen,
                                 uint8_t outSeq[16], uint8_t *outCnt,
                                 uint8_t *outEnc, uint8_t *outStep) {
    if (!cs || csLen < 6u) return false;
    uint8_t cnt = static_cast<uint8_t>(cs[0] + 1u);
    if (cnt > 16u) cnt = 16u;
    uint8_t enc = cs[1];
    if (outCnt)  *outCnt  = cnt;
    if (outEnc)  *outEnc  = enc;
    if (outStep) *outStep = cs[3];
    memset(outSeq, 0, 16u);
    if (enc == kChanEncSimple) {
        for (uint8_t i = 0; i < cnt && (6u + i) < csLen; ++i) {
            outSeq[i] = cs[6u + i];
        }
        return true;
    }
    if (enc == kChanEncLegacy) {
        // 2 B/slot: {flags, chan_num}
        for (uint8_t i = 0; i < cnt && (6u + i * 2u + 1u) < csLen; ++i) {
            outSeq[i] = decodeLegacyChanEntry(cs[6u + i * 2u], cs[6u + i * 2u + 1u]);
        }
        return true;
    }
    if (enc == kChanEncOpClass) {
        // 2 B/slot: {chan_num, opclass}
        for (uint8_t i = 0; i < cnt && (6u + i * 2u + 1u) < csLen; ++i) {
            uint8_t ch = cs[6u + i * 2u];
            outSeq[i] = chanToFreqMhz(ch) ? ch : 0u;
        }
        return true;
    }
    return false;
}

inline void fillCountryChanSeq(const char cc[2], uint8_t seq[16], uint8_t *masterCh, uint8_t *secCh) {
    char c0 = cc ? cc[0] : 'C';
    char c1 = cc ? cc[1] : 'N';
    uint8_t pri = 149u;
    uint8_t sec = 6u;
    if ((c0 == 'U' && c1 == 'S') || (c0 == 'C' && c1 == 'A')) {
        pri = 44u;
        sec = 149u;
    } else if ((c0 == 'D' && c1 == 'E') || (c0 == 'G' && c1 == 'B') ||
               (c0 == 'F' && c1 == 'R') || (c0 == 'J' && c1 == 'P') ||
               (c0 == 'E' && c1 == 'U')) {
        pri = 44u;
        sec = 6u;
    }
    if (masterCh) *masterCh = pri;
    if (secCh) *secCh = sec;
    if (seq) {
        // Exact Apple macOS 27 production high-throughput MCC-balanced schedule observed in Host Mac wifip2pd:
        //   [pri, pri, pri, pri, pri, pri, 0, 0, sec, pri, pri, pri, pri, pri, 0, 0]
        // Gives 11/16 (68.75%) VHT80 airtime on primary ch 149 (3.7x vs 3/16) while preserving 4/16 (25%)
        // off-slots (6,7,14,15) for single-MAC MCC en0 traffic and slot 8 on secondary social ch 6.
        memset(seq, 0, 16u);
        for (uint32_t i = 0u; i <= 5u; ++i)  seq[i] = pri;
        seq[8] = sec;
        for (uint32_t i = 9u; i <= 13u; ++i) seq[i] = pri;
    }
}

// ---- Zero-Silence Drop & Diagnostic Counters ----
struct AwdlDropCounters {
    uint32_t afShort = 0u;
    uint32_t afBadOui = 0u;
    uint32_t afSelfLoop = 0u;
    uint32_t afTruncTlv = 0u;
    uint32_t dataTxBadLen = 0u;
    uint32_t dataTxCap = 0u;
    uint32_t dataRxShort = 0u;
    uint32_t dataRxNotData = 0u;
    uint32_t dataRxBadDs = 0u;
    uint32_t dataRxBadLlc = 0u;
    uint32_t dataRxBadMagic = 0u;
    uint32_t dataRxCap = 0u;
    uint32_t dataRxAmsdu = 0u;
    uint32_t dataRxQosPad = 0u;
    uint32_t dataRxOuterSnap = 0u;
    uint32_t dataRxFcsTrim = 0u;
    uint32_t peerTableEvict = 0u;
};

// ---- 1. AWDL Action Frame Parser & Builder ----
inline bool isAwdlActionBody(const uint8_t *body, uint32_t len) {
    if (!body || len < kAwdlAfHdrLen) return false;
    return body[0] == kAwdlCategoryVendor &&
           body[1] == kAwdlOui[0] && body[2] == kAwdlOui[1] && body[3] == kAwdlOui[2] &&
           body[4] == kAwdlType && body[5] != 0x00u;
}

inline bool isAwdlActionFrame80211(const uint8_t *frm, uint32_t len) {
    if (!frm || len < kAwdl80211MgmtHdr + kAwdlAfHdrLen) return false;
    if ((frm[0] & 0xfcu) != 0xd0u) return false; // Mgmt Action (type=0, subtype=0xd)
    return isAwdlActionBody(frm + kAwdl80211MgmtHdr, len - kAwdl80211MgmtHdr);
}

struct ParsedAwdlAction {
    bool     valid = false;
    uint8_t  version = 0u;
    uint8_t  subtype = 0u; // 0=PSF, 3=MIF
    uint8_t  srcMac[6] = {};
    uint8_t  bssid[6] = {};
    uint32_t phyTxTime = 0u;
    uint32_t targetTxTime = 0u;

    // Sync Params (0x04)
    bool     hasSyncParams = false;
    uint8_t  nextAwChan = 0u;
    uint16_t txDownCounter = 0u;
    uint8_t  masterChan = 0u;
    uint8_t  guardTime = 0u;
    uint16_t awPeriod = 16u;
    uint16_t afPeriod = 110u;
    uint8_t  masterAddr[6] = {};
    uint8_t  presenceMode = 4u;
    uint16_t nextAwSeq = 0u;

    // Channel Sequence (0x05)
    bool     hasChanSeq = false;
    uint8_t  chanSeqCount = 0u;
    uint8_t  chanSeqEncoding = 0u;
    uint8_t  chanSeqStep = 3u;
    uint8_t  chanSeq[16] = {};

    // Election (0x17 v2 preferred, fallback 0x0b v1)
    bool     hasElection = false;
    uint8_t  topMaster[6] = {};
    uint32_t topMasterMetric = 0u;
    uint32_t selfMetric = 0u;
    uint32_t distToMaster = 0u;
    uint32_t masterCounter = 0u;

    // Version (0x15)
    bool     hasVersion = false;
    uint8_t  peerVer = 0u;
    uint8_t  devClass = 0u;

    // 802.11 capabilities: HT (0x07) and VHT, element 191 inside 0x11
    bool     hasHt = false;
    bool     hasVht = false;
    uint16_t htCaps = 0u;
    uint32_t vhtCaps = 0u;
    uint8_t  htStreams = 0u;  // streams at which it takes MCS 0 to 7; 0: not even one
    uint8_t  vhtStreams = 0u;

    // Service TLVs present
    bool     hasServiceResp = false;
    bool     hasServiceParams = false;
    uint32_t tlvCount = 0u;
};

inline bool parseAwdlActionBody(const uint8_t *body, uint32_t len,
                                const uint8_t srcMac[6], const uint8_t bssid[6],
                                ParsedAwdlAction *out, AwdlDropCounters *drops = nullptr) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->awPeriod = 16u;
    out->afPeriod = 110u;
    out->presenceMode = 4u;
    out->chanSeqStep = 3u;
    if (!body || len < kAwdlAfHdrLen) {
        if (drops) drops->afShort++;
        return false;
    }
    if (!isAwdlActionBody(body, len)) {
        if (drops) drops->afBadOui++;
        return false;
    }
    out->version      = body[5];
    out->subtype      = body[6];
    out->phyTxTime    = rdLe32(body + 8u);
    out->targetTxTime = rdLe32(body + 12u);
    if (srcMac) memcpy(out->srcMac, srcMac, 6u);
    if (bssid)  memcpy(out->bssid, bssid, 6u);

    uint32_t pos = kAwdlAfHdrLen;
    while (pos + 3u <= len) {
        uint8_t  tType = body[pos];
        uint16_t tLen  = rdLe16(body + pos + 1u);
        pos += 3u;
        if (pos + tLen > len) {
            if (drops) drops->afTruncTlv++;
            break;
        }
        const uint8_t *val = body + pos;
        out->tlvCount++;

        switch (tType) {
        case kTlvSyncParams:
            if (tLen >= 31u) {
                out->hasSyncParams = true;
                out->nextAwChan    = val[0];
                out->txDownCounter = rdLe16(val + 1u);
                out->masterChan    = val[3] ? val[3] : val[0];
                out->guardTime     = val[4];
                out->awPeriod      = rdLe16(val + 5u);
                out->afPeriod      = rdLe16(val + 7u);
                memcpy(out->masterAddr, val + 21u, 6u);
                out->presenceMode  = val[27];
                out->nextAwSeq     = rdLe16(val + 29u);
                // macOS 27 / Apple AWDL embeds struct awdl_chanseq at +33 inside TLV 0x04 (total 73 B)
                if (tLen >= 39u) {
                    if (parseAwdlChanSeqBody(val + 33u, tLen - 33u,
                                             out->chanSeq, &out->chanSeqCount,
                                             &out->chanSeqEncoding, &out->chanSeqStep)) {
                        out->hasChanSeq = true;
                    }
                }
            }
            break;

        case kTlvChanSeq:
            if (tLen >= 6u) {
                if (parseAwdlChanSeqBody(val, tLen,
                                         out->chanSeq, &out->chanSeqCount,
                                         &out->chanSeqEncoding, &out->chanSeqStep)) {
                    out->hasChanSeq = true;
                }
            }
            break;

        case kTlvElectionV1:
            // struct awdl_election_params_tlv payload (21 B):
            // +0 flags(1), +1 id(2), +3 distancetop(1), +4 unk(1), +5 top_master(6), +11 top_metric(4), +15 self_metric(4), +19 pad(2)
            if (!out->hasElection && tLen >= 19u) {
                out->hasElection     = true;
                out->distToMaster    = val[3];
                memcpy(out->topMaster, val + 5u, 6u);
                out->topMasterMetric = rdLe32(val + 11u);
                out->selfMetric      = rdLe32(val + 15u);
            }
            break;

        case kTlvElectionV2:
            if (tLen >= 28u) {
                out->hasElection     = true;
                memcpy(out->topMaster, val + 0u, 6u);
                out->masterCounter   = rdLe32(val + 12u);
                out->distToMaster    = rdLe32(val + 16u);
                out->topMasterMetric = rdLe32(val + 20u);
                out->selfMetric      = rdLe32(val + 24u);
            }
            break;

        case kTlvVersion:
            if (tLen >= 2u) {
                out->hasVersion = true;
                out->peerVer    = val[0];
                out->devClass   = val[1];
            }
            break;

        case kTlvHtCaps:
            if (tLen >= 4u) {
                out->hasHt  = true;
                out->htCaps = rdLe16(val + 2u);
                // One octet of the RX MCS set per stream from offset 5, and two octets after the last one.
                out->htStreams = tLen < 6u || val[5] != 0xffu ? 0u : tLen >= 9u && val[6] == 0xffu ? 2u : 1u;
            }
            break;

        case kTlvVhtCaps:
            for (uint32_t at = 0u; at + 2u <= tLen && at + 2u + val[at + 1u] <= tLen; at += 2u + val[at + 1u]) {
                if (val[at] != 191u || val[at + 1u] < 12u) continue;
                out->hasVht  = true;
                out->vhtCaps = rdLe32(val + at + 2u);
                // Two bits per stream in the RX MCS map; 3 means that it does not take that many.
                const uint32_t map = rdLe16(val + at + 6u);
                out->vhtStreams = (map & 3u) == 3u ? 0u : (map & 0x0cu) == 0x0cu ? 1u : 2u;
            }
            break;

        case kTlvServiceResp:
            out->hasServiceResp = true;
            break;

        case kTlvServiceParams:
            out->hasServiceParams = true;
            break;

        default:
            break;
        }
        pos += tLen;
    }

    out->valid = true;
    return true;
}

// Parts of what our MIF announces that `s6 wifi awdl caps` changes, to see what other devices make of them.
constexpr uint8_t kAwdlOurVersion = 0x42u;
struct AwdlCaps {
    // The HT TLV has two octets after the RX MCS set (Wireshark packet-awdl.c, OWL frame.h). With 8 bytes there is room for the
    // octet of one stream, and the second 0xff is in those two; with 9 bytes both streams are in the set.
    bool    htLong = false;
    bool    vht = false;    // VHT capabilities, element 191 in the container TLV 0x11
    uint8_t version = kAwdlOurVersion; // TLV 0x15, major and minor in one half each
};

struct AwdlBuildActionParams {
    uint8_t        subtype = kAwdlSubtypePsf;
    const uint8_t *dstMac = kAwdlBcast;
    const uint8_t *srcMac = nullptr;
    const uint8_t *bssid = kAwdlBssid;
    uint16_t       seq80211 = 0u;
    uint32_t       phyTxTimeUs = 0u;
    uint32_t       targetTxTimeUs = 0u;
    uint8_t        masterChan = 149u;
    uint8_t        nextAwChan = 149u;
    uint16_t       txDownCounter = 0u;
    uint16_t       remainingAwLen = 0u;
    uint16_t       nextAwSeq = 0u;
    uint8_t        chanSeq[16] = {};
    uint8_t        topMaster[6] = {};
    uint8_t        syncAddr[6] = {};
    uint32_t       topMasterMetric = 60u;
    uint32_t       selfMetric = 60u;
    uint32_t       distToMaster = 0u;
    uint32_t       masterCounter = 0u;
    uint32_t       selfCounter = 0u;
    char           country[2] = {'C', 'N'};
    const uint8_t *serviceParamsVal = nullptr;
    uint16_t       serviceParamsLen = 0u;
    const uint8_t *extraTlvs = nullptr;
    uint32_t       extraTlvsLen = 0u;
    AwdlCaps       caps = {};
};

// Locate the first TLV of `wantType` in a packed [u8 type, u16le len, val[len]] buffer.
inline bool findAwdlTlv(const uint8_t *tlvs, uint32_t len, uint8_t wantType,
                        const uint8_t **outVal, uint16_t *outLen) {
    if (!tlvs || len < 3u) return false;
    uint32_t pos = 0u;
    while (pos + 3u <= len) {
        uint8_t  tt = tlvs[pos];
        uint16_t tl = rdLe16(tlvs + pos + 1u);
        pos += 3u;
        if (pos + tl > len) break;
        if (tt == wantType) {
            if (outVal) *outVal = tlvs + pos;
            if (outLen) *outLen = tl;
            return true;
        }
        pos += tl;
    }
    return false;
}

inline uint32_t appendAwdlTlv(uint8_t *buf, uint32_t pos, uint32_t cap,
                              uint8_t type, const uint8_t *val, uint16_t len) {
    if (pos + 3u + len > cap) return 0u;
    buf[pos] = type;
    wrLe16(buf + pos + 1u, len);
    if (len > 0u && val) memcpy(buf + pos + 3u, val, len);
    return pos + 3u + len;
}

inline void fillOpClassChanSeqBytes(uint8_t out[38], const uint8_t chanSeq[16]) {
    memset(out, 0, 38u);
    out[0] = 15u;             // count - 1 = 15 (16 slots)
    out[1] = kChanEncOpClass; // encoding = 3 (OPCLASS: {chan, opclass})
    out[2] = 0u;              // duplicate_count
    out[3] = 3u;              // step_count = 3 (4 AWs per slot)
    out[4] = 0xffu;           // fill_channel = 0xffff
    out[5] = 0xffu;
    for (uint32_t i = 0; i < 16u; ++i) {
        uint8_t ch = chanSeq[i];
        out[6u + i * 2u]      = ch;
        out[6u + i * 2u + 1u] = ch ? chanToOpClass(ch) : 0u;
    }
}

inline uint32_t buildAwdlActionFrame80211(uint8_t *out, uint32_t cap, const AwdlBuildActionParams &p) {
    if (!out || !p.srcMac || cap < 360u) return 0u;
    const uint8_t *da = p.dstMac ? p.dstMac : kAwdlBcast;
    const uint8_t *bssid = p.bssid ? p.bssid : kAwdlBssid;

    // 1. 24B 802.11 Management Action header
    memset(out, 0, kAwdl80211MgmtHdr);
    out[0] = 0xd0u; // Mgmt Action
    out[1] = 0x00u;
    memcpy(out + 4u, da, 6u);
    memcpy(out + 10u, p.srcMac, 6u);
    memcpy(out + 16u, bssid, 6u);
    wrLe16(out + 22u, static_cast<uint16_t>((p.seq80211 & 0x0fffu) << 4));

    // 2. 16B AWDL Action Frame header
    uint32_t pos = kAwdl80211MgmtHdr;
    out[pos + 0u] = kAwdlCategoryVendor;
    out[pos + 1u] = kAwdlOui[0];
    out[pos + 2u] = kAwdlOui[1];
    out[pos + 3u] = kAwdlOui[2];
    out[pos + 4u] = kAwdlType;
    out[pos + 5u] = kAwdlVersion10;
    out[pos + 6u] = p.subtype;
    out[pos + 7u] = 0x00u;
    wrLe32(out + pos + 8u, p.phyTxTimeUs);
    wrLe32(out + pos + 12u, p.targetTxTimeUs);
    pos += kAwdlAfHdrLen;

    uint8_t cseqBody[38];
    fillOpClassChanSeqBytes(cseqBody, p.chanSeq);

    // 3. TLV 0x04: Synchronization Parameters (73 bytes: 33 B fixed + 38 B embedded ChanSeq + 2 B pad)
    uint8_t sync[73] = {};
    sync[0] = p.nextAwChan ? p.nextAwChan : p.masterChan;
    wrLe16(sync + 1u, p.txDownCounter);
    sync[3] = p.masterChan;
    sync[4] = 0u; // guard_time
    wrLe16(sync + 5u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 7u, 110u); // af_period
    wrLe16(sync + 9u, 0x1800u);
    wrLe16(sync + 11u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 13u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 15u, p.remainingAwLen);
    sync[17] = 3u; sync[18] = 3u; sync[19] = 3u; sync[20] = 3u;
    memcpy(sync + 21u, p.topMaster, 6u);
    sync[27] = 4u; // presence_mode
    sync[28] = 0u;
    wrLe16(sync + 29u, p.nextAwSeq);
    wrLe16(sync + 31u, p.nextAwSeq); // ap_alignment = next_aw_seq (matches OWL)
    memcpy(sync + 33u, cseqBody, 38u);
    sync[71] = 0u; sync[72] = 0u;
    pos = appendAwdlTlv(out, pos, cap, kTlvSyncParams, sync, sizeof(sync));
    if (!pos) return 0u;

    // 4. TLV 0x05: Election Parameters v1 (21 bytes)
    uint8_t el1[21] = {};
    el1[3] = static_cast<uint8_t>(p.distToMaster & 0xffu);
    memcpy(el1 + 5u, p.topMaster, 6u);
    wrLe32(el1 + 11u, p.topMasterMetric);
    wrLe32(el1 + 15u, p.selfMetric);
    pos = appendAwdlTlv(out, pos, cap, kTlvElectionV1, el1, sizeof(el1));
    if (!pos) return 0u;

    // 5. TLV 0x12: Channel Sequence (41 bytes: 38 B ChanSeq + 3 B pad)
    uint8_t cseqTlv[41] = {};
    memcpy(cseqTlv, cseqBody, 38u);
    pos = appendAwdlTlv(out, pos, cap, kTlvChanSeq, cseqTlv, sizeof(cseqTlv));
    if (!pos) return 0u;

    // 6. TLV 0x18: Election Parameters v2 (40 bytes)
    uint8_t el2[40] = {};
    memcpy(el2 + 0u, p.topMaster, 6u);
    const bool hasSyncAddr = (p.syncAddr[0] | p.syncAddr[1] | p.syncAddr[2] |
                              p.syncAddr[3] | p.syncAddr[4] | p.syncAddr[5]) != 0u;
    memcpy(el2 + 6u, hasSyncAddr ? p.syncAddr : p.topMaster, 6u);
    wrLe32(el2 + 12u, p.masterCounter);
    wrLe32(el2 + 16u, p.distToMaster);
    wrLe32(el2 + 20u, p.topMasterMetric);
    wrLe32(el2 + 24u, p.selfMetric);
    wrLe32(el2 + 36u, p.selfCounter ? p.selfCounter : p.masterCounter);
    pos = appendAwdlTlv(out, pos, cap, kTlvElectionV2, el2, sizeof(el2));
    if (!pos) return 0u;

    // 7. TLV 0x06: Service Parameters — preserve wifip2pd's exact SUI + SSTH on BOTH PSF & MIF!
    // Never emit a zeroed 0x06 when serviceParamsVal (or extraTlvs's 0x06) carries a real SUI,
    // otherwise Apple IO80211AWDLPeer sees SUI oscillate N <-> 0 and ages out _airdrop._tcp!
    const uint8_t *svcVal = p.serviceParamsVal;
    uint16_t       svcLen = p.serviceParamsLen;
    if (!svcVal && p.extraTlvs && p.extraTlvsLen >= 3u) {
        (void)findAwdlTlv(p.extraTlvs, p.extraTlvsLen, kTlvServiceParams, &svcVal, &svcLen);
    }
    if (svcVal && svcLen >= 6u) {
        pos = appendAwdlTlv(out, pos, cap, kTlvServiceParams, svcVal, svcLen);
    } else {
        uint8_t svcP[9] = {};
        pos = appendAwdlTlv(out, pos, cap, kTlvServiceParams, svcP, sizeof(svcP));
    }
    if (!pos) return 0u;

    // 8. TLV 0x07: HT Capabilities (8 or 9 bytes, on MIF) — Apple 0x11ce caps, see AwdlCaps::htLong
    if (p.subtype == kAwdlSubtypeMif) {
        uint8_t ht[9] = {};
        wrLe16(ht + 2u, 0x11ceu);
        ht[4] = 0x1bu;
        ht[5] = 0xffu;
        ht[6] = 0xffu;
        pos = appendAwdlTlv(out, pos, cap, kTlvHtCaps, ht, p.caps.htLong ? 9u : 8u);
        if (!pos) return 0u;
        if (p.caps.vht) {
            // What en0 announces at 80 MHz: MPDUs up to 3895 bytes, since a receive buffer has 2048; MCS 0 to 9, two streams.
            const uint8_t vht[14] = { 191u, 12u, 0xb0u, 0x01u, 0xc0u, 0x31u, 0xfau, 0xffu, 0x0cu, 0x03u, 0xfau, 0xffu, 0x0cu, 0x03u };
            pos = appendAwdlTlv(out, pos, cap, kTlvVhtCaps, vht, sizeof(vht));
            if (!pos) return 0u;
        }
    }

    // 9. TLV 0x14: Sync Tree (6 bytes if master, 12 bytes if child)
    uint8_t stree[12] = {};
    memcpy(stree, p.topMaster, 6u);
    uint16_t streeLen = 6u;
    if (memcmp(p.topMaster, p.srcMac, 6u) != 0) {
        memcpy(stree + 6u, p.srcMac, 6u);
        streeLen = 12u;
    }
    pos = appendAwdlTlv(out, pos, cap, kTlvSyncTree, stree, streeLen);
    if (!pos) return 0u;

    // 10. TLV 0x0c: Data Path State (15 bytes, exact OWL struct awdl_data_path_state_tlv)
    uint8_t dp[15] = {};
    wrLe16(dp + 0u, 0x8f24u); // flags: country + social + unicast + awdl_addr + ext_flags
    dp[2] = static_cast<uint8_t>(p.country[0]);
    dp[3] = static_cast<uint8_t>(p.country[1]);
    dp[4] = 0x00u; // NUL-terminated 2-char country code
    uint16_t socialBits = 0x0005u; // ch 6 (bit 0) | ch 149 (bit 2)
    if (p.masterChan == 44u) socialBits |= 0x0002u;
    wrLe16(dp + 5u, socialBits);
    memcpy(dp + 7u, p.srcMac, 6u);
    wrLe16(dp + 13u, 0x0000u); // ext_flags
    pos = appendAwdlTlv(out, pos, cap, kTlvDataPathState, dp, sizeof(dp));
    if (!pos) return 0u;

    // 11. TLV 0x15: Version (2 bytes: version, devClass=0x01 macOS)
    const uint8_t ver[2] = { p.caps.version, 0x01u };
    pos = appendAwdlTlv(out, pos, cap, kTlvVersion, ver, sizeof(ver));
    if (!pos) return 0u;

    // 12. Optional caller-provided service / DNS-SD TLVs (skip duplicate TLV 0x06 already emitted above)
    if (p.extraTlvs && p.extraTlvsLen > 0u) {
        uint32_t epos = 0u;
        while (epos + 3u <= p.extraTlvsLen) {
            uint8_t  tt = p.extraTlvs[epos];
            uint16_t tl = rdLe16(p.extraTlvs + epos + 1u);
            uint32_t rl = 3u + static_cast<uint32_t>(tl);
            if (epos + rl > p.extraTlvsLen) break;
            if (tt != kTlvServiceParams) {
                if (pos + rl > cap) break; // the frame goes out with the records that fit
                memcpy(out + pos, p.extraTlvs + epos, rl);
                pos += rl;
            }
            epos += rl;
        }
    }
    return pos;
}

inline bool extractEui64MacFromIpv6Eth(const uint8_t *eth, uint32_t len, uint8_t outMac[6]) {
    if (!eth || !outMac || len < 54u) return false;
    // EtherType == 0x86dd (IPv6) and version == 6
    if (eth[12] != 0x86u || eth[13] != 0xddu || (eth[14] >> 4) != 6u) return false;
    const uint8_t *src = eth + 22u; // 14B Eth + 8B IPv6 src offset
    // fe80::XXYY:ZZff:feAA:BBCC
    if (src[0] != 0xfeu || src[1] != 0x80u) return false;
    if (src[2] | src[3] | src[4] | src[5] | src[6] | src[7]) return false;
    if (src[11] != 0xffu || src[12] != 0xfeu) return false;
    uint8_t b0 = static_cast<uint8_t>(src[8] ^ 0x02u);
    if ((b0 & 1u) != 0u) return false; // reject multicast
    outMac[0] = b0;
    outMac[1] = src[9];
    outMac[2] = src[10];
    outMac[3] = src[13];
    outMac[4] = src[14];
    outMac[5] = src[15];
    return true;
}

// ---- 2. 802.11 QoS-Data RAW <-> Ethernet Frame Conversion ----
inline uint32_t encapEthToAwdlRaw80211(const uint8_t *eth, uint32_t ethLen,
                                       const uint8_t bssid[6], uint16_t seq80211, uint16_t awdlDataSeq,
                                       uint8_t *out, uint32_t outCap,
                                       AwdlDropCounters *drops = nullptr) {
    if (!eth || ethLen < 14u || ethLen > 1518u) {
        if (drops) drops->dataTxBadLen++;
        return 0u;
    }
    const uint32_t payloadLen = ethLen - 14u;
    const uint32_t total = kAwdlRawDataHdrLen + payloadLen;
    if (!out || outCap < total) {
        if (drops) drops->dataTxCap++;
        return 0u;
    }
    const uint8_t *useBssid = bssid ? bssid : kAwdlBssid;

    // 26B 802.11 QoS-Data header (ToDS=0, FromDS=0)
    memset(out, 0, kAwdl80211QosHdr);
    out[0] = 0x88u; // Type=Data(2), Subtype=QoS-Data(8)
    out[1] = 0x00u; // ToDS=0, FromDS=0
    memcpy(out + 4u,  eth + 0u, 6u);   // Addr1 = DA
    memcpy(out + 10u, eth + 6u, 6u);   // Addr2 = SA
    memcpy(out + 16u, useBssid, 6u);   // Addr3 = BSSID (00:25:00:ff:94:73)
    wrLe16(out + 22u, static_cast<uint16_t>((seq80211 & 0x0fffu) << 4));
    wrLe16(out + 24u, 0x0000u);        // QoS control: TID 0

    // 8B Apple AWDL LLC/SNAP
    memcpy(out + 26u, kAwdlLlcSnap, 8u);

    // 8B AWDL Data Header
    wrLe16(out + 34u, kAwdlDataMagicLe);
    wrLe16(out + 36u, awdlDataSeq);
    wrLe16(out + 38u, 0x0000u);
    out[40] = eth[12]; // EtherType BE16 (e.g. 0x86 0xdd)
    out[41] = eth[13];

    if (payloadLen > 0u) memcpy(out + 42u, eth + 14u, payloadLen);
    return total;
}

// Decapsulate one or more AWDL RAW 802.11 Data/QoS-Data/A-MSDU frames into Ethernet frames.
// Handles:
//   - Standard Data (24B) / QoS-Data (26B) + optional HTC/Order (+4B)
//   - Optional 2-byte HW QoS-header alignment padding before LLC/SNAP
//   - Optional 8-byte outer RFC-1042 SNAP+Length wrapper (`aa aa 03 00 00 00 <len_be16>`)
//     emitted by Apple macOS Wi-Fi on QoS-Data AWDL frames (exact inner length strips 4B FCS!)
//   - Trailing 4-byte 802.11 FCS trimming on direct IPv6 RAW frames (WCN7750 RX_DECAP_TYPE=0)
//   - 802.11n/ac QoS A-MSDU (QoS Control bit 7 = 0x80): 1..N subframes (DA[6]+SA[6]+Len[2]+LLC+AWDL+Payload)
inline bool hasRfc1042OuterSnap(const uint8_t *p, uint32_t avail, uint32_t *outInnerLen) {
    static constexpr uint8_t kRfc1042[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    if (avail < 8u + 16u) return false;
    if (memcmp(p, kRfc1042, 6u) != 0) return false;
    uint32_t innerLen = (static_cast<uint32_t>(p[6]) << 8) | p[7];
    if (innerLen < 16u || 8u + innerLen > avail) return false;
    if (memcmp(p + 8u, kAwdlLlcSnap, 8u) != 0) return false;
    if (outInnerLen) *outInnerLen = innerLen;
    return true;
}

template <typename EmitFn>
inline uint32_t decapAwdlRaw80211Multi(const uint8_t *raw, uint32_t rawLen,
                                       uint8_t *outEth, uint32_t outCap,
                                       AwdlDropCounters *drops, EmitFn &&emit) {
    if (!raw || rawLen < 24u + 16u) {
        if (drops) drops->dataRxShort++;
        return 0u;
    }
    uint8_t ftype = static_cast<uint8_t>((raw[0] >> 2) & 0x03u);
    uint8_t fsub  = static_cast<uint8_t>((raw[0] >> 4) & 0x0fu);
    if (ftype != 2u || (fsub != 0u && fsub != 8u)) {
        if (drops) drops->dataRxNotData++;
        return 0u;
    }
    // Must be IBSS / Ad-hoc (ToDS=0, FromDS=0)
    if ((raw[1] & 0x03u) != 0u) {
        if (drops) drops->dataRxBadDs++;
        return 0u;
    }
    uint32_t hdrLen = (fsub == 8u) ? 26u : 24u;
    if (raw[1] & 0x80u) hdrLen += 4u; // +Order/HTC field if present
    if (rawLen < hdrLen + 16u) {
        if (drops) drops->dataRxShort++;
        return 0u;
    }

    // Case A: QoS A-MSDU (QoS Control bit 7 == 0x80)
    if (fsub == 8u && (raw[24] & 0x80u) != 0u) {
        uint32_t pos = hdrLen;
        // Skip optional 2-byte HW QoS alignment padding if subframe header starts at +2
        if (pos + 16u + 16u <= rawLen &&
            memcmp(raw + pos + 14u, kAwdlLlcSnap, 8u) != 0 &&
            memcmp(raw + pos + 16u, kAwdlLlcSnap, 8u) == 0) {
            pos += 2u;
            if (drops) drops->dataRxQosPad++;
        }
        uint32_t emitted = 0u;
        while (pos + 14u + 16u <= rawLen) {
            const uint8_t *sub = raw + pos;
            uint16_t subLen = static_cast<uint16_t>((static_cast<uint16_t>(sub[12]) << 8) | sub[13]);
            if (subLen < 16u || pos + 14u + subLen > rawLen) break;
            const uint8_t *llc = sub + 14u;
            uint32_t effSubLen = subLen;
            uint32_t outerInner = 0u;
            if (memcmp(llc, kAwdlLlcSnap, 8u) != 0 && hasRfc1042OuterSnap(llc, subLen, &outerInner)) {
                llc += 8u;
                effSubLen = outerInner;
                if (drops) drops->dataRxOuterSnap++;
            }
            if (memcmp(llc, kAwdlLlcSnap, 8u) == 0) {
                const uint8_t *awdlHdr = llc + 8u;
                if (awdlHdr[0] == 0x03u) {
                    const uint32_t payloadLen = effSubLen - 16u;
                    const uint32_t ethLen = 14u + payloadLen;
                    if (outEth && outCap >= ethLen) {
                        memcpy(outEth + 0u, sub + 0u, 6u); // Subframe DA
                        memcpy(outEth + 6u, sub + 6u, 6u); // Subframe SA
                        outEth[12] = awdlHdr[6];
                        outEth[13] = awdlHdr[7];
                        if (payloadLen > 0u) memcpy(outEth + 14u, awdlHdr + 8u, payloadLen);
                        if (drops) drops->dataRxAmsdu++;
                        emit(outEth, ethLen);
                        emitted++;
                    } else if (drops) {
                        drops->dataRxCap++;
                    }
                } else if (drops) {
                    drops->dataRxBadMagic++;
                }
            } else if (drops) {
                drops->dataRxBadLlc++;
            }
            uint32_t adv = (14u + static_cast<uint32_t>(subLen) + 3u) & ~3u;
            if (adv == 0u || pos + adv > rawLen) break;
            pos += adv;
        }
        if (emitted == 0u && drops && drops->dataRxBadLlc == 0u && drops->dataRxBadMagic == 0u) {
            drops->dataRxBadLlc++;
        }
        return emitted;
    }

    // Case B: Single MSDU (with optional 2-byte HW QoS alignment padding and/or 8B outer RFC-1042 SNAP+Len)
    uint32_t outerInnerLen = 0u;
    bool usedOuterSnap = false;
    if (hasRfc1042OuterSnap(raw + hdrLen, rawLen - hdrLen, &outerInnerLen)) {
        hdrLen += 8u;
        usedOuterSnap = true;
        if (drops) drops->dataRxOuterSnap++;
    } else if (fsub == 8u && rawLen >= hdrLen + 2u + 16u &&
               memcmp(raw + hdrLen, kAwdlLlcSnap, 8u) != 0) {
        if (memcmp(raw + hdrLen + 2u, kAwdlLlcSnap, 8u) == 0) {
            hdrLen += 2u;
            if (drops) drops->dataRxQosPad++;
        } else if (hasRfc1042OuterSnap(raw + hdrLen + 2u, rawLen - hdrLen - 2u, &outerInnerLen)) {
            hdrLen += 10u;
            usedOuterSnap = true;
            if (drops) { drops->dataRxQosPad++; drops->dataRxOuterSnap++; }
        }
    }
    const uint8_t *llc = raw + hdrLen;
    if (memcmp(llc, kAwdlLlcSnap, 8u) != 0) {
        if (drops) drops->dataRxBadLlc++;
        return 0u;
    }
    const uint8_t *awdlHdr = llc + 8u;
    // Apple AWDL data header: le16 0x0403 -> wire bytes 0x03, 0x04 (accept version byte 0x03)
    if (awdlHdr[0] != 0x03u) {
        if (drops) drops->dataRxBadMagic++;
        return 0u;
    }
    const uint32_t payloadOff = hdrLen + 16u;
    uint32_t payloadLen = usedOuterSnap ? (outerInnerLen - 16u) : (rawLen - payloadOff);
    // WCN7750 RX_DECAP_TYPE=0 (RAW) appends 4-byte 802.11 FCS to msduLen; trim exact 4B FCS on IPv6
    // when outer SNAP length was not present so full-MTU 1500B IPv6 frames stay <= 1514B Ethernet.
    if (!usedOuterSnap && awdlHdr[6] == 0x86u && awdlHdr[7] == 0xddu && payloadLen >= 44u) {
        const uint8_t *ip6 = raw + payloadOff;
        if ((ip6[0] >> 4) == 6u) {
            uint32_t ip6Total = 40u + ((static_cast<uint32_t>(ip6[4]) << 8) | ip6[5]);
            if (payloadLen == ip6Total + 4u) {
                payloadLen = ip6Total;
                if (drops) drops->dataRxFcsTrim++;
            }
        }
    }
    const uint32_t ethLen = 14u + payloadLen;
    if (!outEth || outCap < ethLen) {
        if (drops) drops->dataRxCap++;
        return 0u;
    }
    memcpy(outEth + 0u, raw + 4u, 6u);      // DA = Addr1
    memcpy(outEth + 6u, raw + 10u, 6u);     // SA = Addr2
    outEth[12] = awdlHdr[6];                // EtherType BE16
    outEth[13] = awdlHdr[7];
    if (payloadLen > 0u) memcpy(outEth + 14u, raw + payloadOff, payloadLen);
    emit(outEth, ethLen);
    return 1u;
}

inline uint32_t decapAwdlRaw80211ToEth(const uint8_t *raw, uint32_t rawLen,
                                       uint8_t *outEth, uint32_t outCap,
                                       AwdlDropCounters *drops = nullptr) {
    uint32_t lastLen = 0u;
    (void)decapAwdlRaw80211Multi(raw, rawLen, outEth, outCap, drops,
                                 [&](const uint8_t *, uint32_t ethLen) { lastLen = ethLen; });
    return lastLen;
}

// ---- 3. Calibrated TSF Clock & 16-Slot Schedule ----
// CNTVCT_EL0 at the moment the firmware sampled the TSF. The report gives that moment in microseconds of the QTimer, the
// counter behind CNTVCT_EL0, so the time the event waits in the ring (20 ms at the AWDL start) does not shift the clock.
// Without a plausible QTimer value the sample counts as taken at `cntvct`, when the event is handled.
inline uint64_t awdlTsfSampleTicks(uint64_t cntvct, uint64_t cntfrq, uint64_t qtimerUs) {
    if (qtimerUs == 0u || cntfrq == 0u) return cntvct;
    const uint64_t cntUs = (cntvct / cntfrq) * 1000000ULL + ((cntvct % cntfrq) * 1000000ULL) / cntfrq;
    const int64_t lateUs = static_cast<int64_t>(cntUs - qtimerUs);
    if (lateUs <= -500000 || lateUs >= 500000) return cntvct;
    return cntvct - static_cast<uint64_t>(lateUs * static_cast<int64_t>(cntfrq) / 1000000);
}

struct AwdlTsfClock {
    bool     calibrated = false;
    uint64_t tsfAtCalUs = 0u;
    uint64_t cntvctAtCal = 0u;
    uint64_t cntfrqHz = 19200000ULL;

    void calibrate(uint64_t tsfUs, uint64_t cntvct, uint64_t cntfrq) {
        tsfAtCalUs  = tsfUs;
        cntvctAtCal = cntvct;
        cntfrqHz    = cntfrq ? cntfrq : 19200000ULL;
        calibrated  = true;
    }

    uint64_t nowTsfUs(uint64_t cntvct) const {
        if (!calibrated) return 0u;
        int64_t dticks = static_cast<int64_t>(cntvct - cntvctAtCal);
        // Avoid overflow: split integer seconds + remainder ticks
        int64_t sec = dticks / static_cast<int64_t>(cntfrqHz);
        int64_t rem = dticks % static_cast<int64_t>(cntfrqHz);
        int64_t dus = sec * 1000000LL + (rem * 1000000LL) / static_cast<int64_t>(cntfrqHz);
        return static_cast<uint64_t>(static_cast<int64_t>(tsfAtCalUs) + dus);
    }

    // Reconstruct 64-bit RX TSF from WMI_MGMT_RX 32-bit tsf_l32 using signed wrap delta (~71.58 min window).
    static uint64_t reconstructRxTsf64(uint32_t rxTsfL32, uint64_t refTsf64) {
        int32_t delta = static_cast<int32_t>(rxTsfL32 - static_cast<uint32_t>(refTsf64));
        return static_cast<uint64_t>(static_cast<int64_t>(refTsf64) + static_cast<int64_t>(delta));
    }

    static uint32_t awIndex(uint64_t tsfUs) {
        return static_cast<uint32_t>((tsfUs / kAwdlAwUs) & 0xffffu);
    }

    static uint32_t slotIndex(uint64_t tsfUs) {
        return static_cast<uint32_t>((tsfUs / kAwdlSlotUs) % kAwdlEawSlots);
    }

    static uint8_t activeChanForTsf(uint64_t tsfUs, const uint8_t chanSeq[16], uint8_t fallbackChan) {
        uint8_t ch = chanSeq[slotIndex(tsfUs)];
        return ch ? ch : fallbackChan;
    }
};

// ---- 4. Master Election & Bounded 16-Slot LRU Peer Table ----
inline int compareMac(const uint8_t a[6], const uint8_t b[6]) {
    return memcmp(a, b, 6u);
}

// Returns true if candidate (metricA, macA) outranks (metricB, macB) in AWDL master election.
inline bool electionOutranks(uint32_t metricA, const uint8_t macA[6],
                             uint32_t metricB, const uint8_t macB[6]) {
    if (metricA != metricB) return metricA > metricB;
    return compareMac(macA, macB) > 0;
}

struct AwdlPeerEntry {
    bool     inUse = false;
    uint8_t  mac[6] = {};
    uint64_t lastSeenMs = 0u;
    uint32_t rxPsfCount = 0u;
    uint32_t rxMifCount = 0u;
    int32_t  lastRssi = -50;
    uint32_t lastFreqMhz = 0u;
    uint8_t  masterChan = 0u;
    bool     hasChanSeq = false;
    uint8_t  chanSeq[16] = {};
    uint8_t  topMaster[6] = {};
    uint32_t topMasterMetric = 0u;
    uint32_t selfMetric = 0u;
    uint32_t distToMaster = 0u;
    uint64_t lastRxTsfUs = 0u;
    uint32_t lastPhyTxTime = 0u;
    uint8_t  peerVer = 0u;
    uint8_t  devClass = 0u;
    bool     hasHt = false;
    bool     hasVht = false;
    uint16_t htCaps = 0u;
    uint32_t vhtCaps = 0u;
    uint8_t  htStreams = 0u;  // streams at which it takes MCS 0 to 7; 0: not even one
    uint8_t  vhtStreams = 0u;
    uint64_t lastUnicastMs = 0u; // last unicast data frame from it
    uint64_t hwRetryMs = 0u; // no firmware peer is requested for it before this time
    uint64_t rcResetMs = 0u; // when its firmware peer was last given up for awdlShouldResetPeerRateCtrl()
    // Availability-window phase from the device's own frames. A device that follows another master hops at other times.
    bool     hasPhase = false;
    uint64_t awAnchorLocalUs = 0u; // local TSF at which AW awAnchorSeq started
    uint16_t awAnchorSeq = 0u;
    uint16_t awPeriodTu = 16u;
};

struct AwdlEngineState {
    uint8_t  selfMac[6] = {};
    char     country[2] = {'C', 'N'};
    uint8_t  masterChan = 149u;
    uint8_t  secMasterChan = 6u;
    uint8_t  chanSeq[16] = {};
    uint32_t selfMetric = 60u;

    // Current election result
    bool     isMaster = true;
    uint8_t  topMaster[6] = {};
    uint8_t  syncAddr[6] = {};
    uint32_t topMasterMetric = 60u;
    uint32_t distToMaster = 0u;
    uint32_t masterCounter = 0u;
    int64_t  masterTsfOffsetUs = 0; // master_tsf - local_tsf (for sync drift tracking)
    bool     hasMasterSyncPhase = false;
    uint64_t masterAwAnchorLocalUs = 0u; // local TSF when master's anchor AW started
    uint16_t masterAwAnchorSeq = 0u;
    uint16_t masterAwPeriodTu = 16u;
    uint8_t  masterPresenceMode = 4u;

    // Counters
    uint32_t rxPsfTotal = 0u;
    uint32_t rxMifTotal = 0u;
    uint32_t txPsfTotal = 0u;
    uint32_t txMifTotal = 0u;
    uint32_t txDataTotal = 0u;
    uint32_t rxDataTotal = 0u;
    uint16_t nextAwSeq = 0u;
    uint16_t tx80211Seq = 1u;
    uint16_t txDataSeq = 1u;

    AwdlTsfClock     clock = {};
    AwdlDropCounters drops = {};
    AwdlPeerEntry    peers[kAwdlMaxPeers] = {};

    void init(const uint8_t mac[6], const char cc[2] = "CN", uint32_t metric = 60u) {
        memset(this, 0, sizeof(*this));
        country[0] = (cc && cc[0]) ? cc[0] : 'C';
        country[1] = (cc && cc[1]) ? cc[1] : 'N';
        masterChan = 149u;
        secMasterChan = 6u;
        selfMetric = metric;
        tx80211Seq = 1u;
        txDataSeq = 1u;
        clock.cntfrqHz = 19200000ULL;
        if (mac) memcpy(selfMac, mac, 6u);
        fillCountryChanSeq(country, chanSeq, &masterChan, &secMasterChan);
        resetElectionToSelf();
    }

    void resetElectionToSelf() {
        isMaster        = true;
        memcpy(topMaster, selfMac, 6u);
        memcpy(syncAddr, selfMac, 6u);
        topMasterMetric = selfMetric;
        distToMaster    = 0u;
        masterTsfOffsetUs = 0;
        hasMasterSyncPhase = false;
    }

    // Compute phase-aligned nextAwSeq, txDownCounter (TUs), remainingAwLen (TUs), and phyTxTimeUs.
    // Verified against live macOS 27 MIF/PSF captures:
    //   - nextAwSeq advances by 1 per AW (awPeriodTu = 16 TU = 16384 us), NOT per EAW (64 TU).
    //   - txDownCounter counts down in TUs to the next EAW boundary (eawTu = awPeriodTu * presenceMode = 64 TU).
    void computeSyncFields(uint64_t nowLocalTsfUs,
                           uint16_t *outAwSeq, uint16_t *outTxDownTu,
                           uint16_t *outRemAwTu, uint32_t *outPhyTxUs) const {
        const uint32_t awPeriodTu = masterAwPeriodTu ? masterAwPeriodTu : kAwdlAwPeriodTu;
        const uint32_t presMode   = masterPresenceMode ? masterPresenceMode : 4u;
        const uint32_t eawTu      = awPeriodTu * presMode; // typically 64 TU
        const uint64_t awUs       = static_cast<uint64_t>(awPeriodTu) * kAwdlTuUs;
        const uint64_t eawUs      = static_cast<uint64_t>(eawTu) * kAwdlTuUs;
        if (!isMaster && hasMasterSyncPhase && eawUs > 0u && awUs > 0u) {
            int64_t elapsedUs  = static_cast<int64_t>(nowLocalTsfUs - masterAwAnchorLocalUs);
            int64_t awSteps    = elapsedUs / static_cast<int64_t>(awUs);
            int64_t remAwUs    = elapsedUs % static_cast<int64_t>(awUs);
            if (remAwUs < 0) { awSteps -= 1; }
            int64_t remEawUs   = elapsedUs % static_cast<int64_t>(eawUs);
            if (remEawUs < 0) { remEawUs += static_cast<int64_t>(eawUs); }
            uint32_t elapsedTu = static_cast<uint32_t>(remEawUs / kAwdlTuUs);
            uint16_t txDown    = (elapsedTu < eawTu) ? static_cast<uint16_t>(eawTu - elapsedTu) : 0u;
            uint16_t awSeq     = static_cast<uint16_t>(masterAwAnchorSeq + static_cast<int32_t>(awSteps) + 1);
            uint16_t remAw     = (elapsedTu < awPeriodTu) ? static_cast<uint16_t>(awPeriodTu - elapsedTu) : 0u;
            uint32_t phyTx     = static_cast<uint32_t>(static_cast<int64_t>(nowLocalTsfUs) + masterTsfOffsetUs);
            if (outAwSeq)    *outAwSeq    = awSeq;
            if (outTxDownTu) *outTxDownTu = txDown;
            if (outRemAwTu)  *outRemAwTu  = remAw;
            if (outPhyTxUs)  *outPhyTxUs  = phyTx;
            return;
        }
        uint32_t elapsedTu = static_cast<uint32_t>((nowLocalTsfUs % eawUs) / kAwdlTuUs);
        uint16_t txDown    = (elapsedTu < eawTu) ? static_cast<uint16_t>(eawTu - elapsedTu) : 0u;
        uint16_t awSeq     = static_cast<uint16_t>(((nowLocalTsfUs / awUs) + 1u) & 0xffffu);
        uint16_t remAw     = (elapsedTu < awPeriodTu) ? static_cast<uint16_t>(awPeriodTu - elapsedTu) : 0u;
        if (outAwSeq)    *outAwSeq    = awSeq;
        if (outTxDownTu) *outTxDownTu = txDown;
        if (outRemAwTu)  *outRemAwTu  = remAw;
        if (outPhyTxUs)  *outPhyTxUs  = static_cast<uint32_t>(nowLocalTsfUs);
    }

    // Current 16-slot ChanSeq index (0..15) aligned with Master's AW sequence:
    // Verified against 4 live macOS 27 Boot #135/#136 MIF/PSF captures:
    //   slot = (nextAwSeq >> 2) & 0x0f (step_count=3 -> 4 AWs per slot).
    uint8_t currentChanSeqSlot(uint64_t nowLocalTsfUs, uint16_t *outTxDownTu = nullptr) const {
        uint16_t awSeq = 0u, txDown = 0u;
        computeSyncFields(nowLocalTsfUs, &awSeq, &txDown, nullptr, nullptr);
        if (outTxDownTu) *outTxDownTu = txDown;
        return static_cast<uint8_t>((awSeq >> 2) & 0x0fu);
    }

    // Takes over a TSF report. Every phase is kept in local TSF, so none of them holds when the counter jumps, as it can when
    // the firmware restarts the interface. The next frame of each device brings a new one.
    void calibrateClock(uint64_t tsfUs, uint64_t cntvct, uint64_t cntfrq) {
        if (clock.calibrated) {
            const int64_t jump = static_cast<int64_t>(tsfUs - clock.nowTsfUs(cntvct));
            if (jump > kTsfJumpUs || jump < -kTsfJumpUs) {
                for (uint32_t i = 0u; i < kAwdlMaxPeers; ++i) peers[i].hasPhase = false;
                hasMasterSyncPhase = false;
                tsfJumps++;
            }
        }
        clock.calibrate(tsfUs, cntvct, cntfrq);
    }
    uint32_t tsfJumps = 0u;
    static constexpr int64_t kTsfJumpUs = 8 * static_cast<int64_t>(kAwdlTuUs); // half an AW; drift between reports is far less

    // Records the phase of the device that sent `pa`. In captured macOS frames nextAwSeq & 3 is the index of the AW that is
    // running, so the extended window starts at a multiple of 4. Rounding to it also absorbs a sender that already counts
    // the following AW, which would otherwise move every slot of the device by 16 TU.
    static void updatePeerPhase(AwdlPeerEntry &p, const ParsedAwdlAction &pa, uint64_t rxTsfUs) {
        const uint32_t awTu  = pa.awPeriod ? pa.awPeriod : kAwdlAwPeriodTu;
        const uint32_t mode  = pa.presenceMode ? pa.presenceMode : kAwdlAwsPerSlot;
        const uint32_t eawTu = awTu * mode;
        if (!pa.hasSyncParams || rxTsfUs == 0u || pa.txDownCounter > eawTu) return;
        const uint32_t intoTu = eawTu - pa.txDownCounter;
        uint16_t seq = static_cast<uint16_t>(pa.nextAwSeq - intoTu / awTu);
        if (mode == kAwdlAwsPerSlot) seq = static_cast<uint16_t>((seq + 1u) & ~3u);
        p.awAnchorLocalUs = rxTsfUs - static_cast<uint64_t>(intoTu) * kAwdlTuUs;
        p.awAnchorSeq     = seq;
        p.awPeriodTu      = static_cast<uint16_t>(awTu);
        p.hasPhase        = true;
    }

    // Channel-sequence slot of the device at `nowLocalTsfUs` and the TUs left in it. Its own phase is used when known, the
    // phase of the elected master otherwise. False when neither is known.
    bool peerSlotNow(const AwdlPeerEntry &p, uint64_t nowLocalTsfUs, uint8_t *outSlot, uint32_t *outLeftTu) const {
        if (!p.hasPhase) {
            if (!hasMasterSyncPhase) return false;
            uint16_t txDownTu = 0u;
            *outSlot   = currentChanSeqSlot(nowLocalTsfUs, &txDownTu);
            *outLeftTu = txDownTu;
            return true;
        }
        const int64_t awUs = static_cast<int64_t>(p.awPeriodTu) * kAwdlTuUs;
        const int64_t d    = static_cast<int64_t>(nowLocalTsfUs - p.awAnchorLocalUs);
        int64_t steps = d / awUs, rem = d % awUs;
        if (rem < 0) { rem += awUs; steps -= 1; }
        const uint16_t aw = static_cast<uint16_t>(p.awAnchorSeq + steps);
        *outSlot   = static_cast<uint8_t>((aw >> 2) & 0x0fu);
        *outLeftTu = (kAwdlAwsPerSlot - (aw & 3u)) * p.awPeriodTu - static_cast<uint32_t>(rem / kAwdlTuUs);
        return true;
    }

    // The slot counter (AWs / 4, not wrapped at 16) at `nowLocalTsfUs` and the µs left in that slot, in the master's phase:
    // from the master's own frames when the tablet hears it, else from the device it synchronises through, which shares that
    // phase (a master two hops away is never heard). False when neither is known.
    bool syncSlotClock(uint64_t nowLocalTsfUs, uint16_t *outSlotSeq, uint32_t *outLeftUs) const {
        if (isMaster || hasMasterSyncPhase) {
            uint16_t awSeq = 0u, txDownTu = 0u;
            computeSyncFields(nowLocalTsfUs, &awSeq, &txDownTu, nullptr, nullptr);
            // Local sync fields name the next AW, but the countdown belongs to the current slot.
            // A follower's anchor already accounts for the one-AW offset.
            if (isMaster) awSeq = static_cast<uint16_t>(awSeq - 1u);
            *outSlotSeq = static_cast<uint16_t>(awSeq >> 2);
            *outLeftUs  = static_cast<uint32_t>(txDownTu) * kAwdlTuUs;
            return true;
        }
        const AwdlPeerEntry *p = findPeer(syncAddr);
        if (!p || !p->hasPhase || p->awPeriodTu == 0u) return false;
        const int64_t awUs = static_cast<int64_t>(p->awPeriodTu) * kAwdlTuUs;
        const int64_t d    = static_cast<int64_t>(nowLocalTsfUs - p->awAnchorLocalUs);
        int64_t steps = d / awUs, rem = d % awUs;
        if (rem < 0) { rem += awUs; steps -= 1; }
        const uint16_t aw = static_cast<uint16_t>(p->awAnchorSeq + steps);
        *outSlotSeq = static_cast<uint16_t>(aw >> 2);
        *outLeftUs  = static_cast<uint32_t>((kAwdlAwsPerSlot - (aw & 3u)) * static_cast<uint64_t>(awUs) - static_cast<uint64_t>(rem));
        return true;
    }

    // Channel-sequence slot of `mac` at `nowLocalTsfUs`, or -1 when the device or its phase is not known.
    int slotOf(const uint8_t mac[6], uint64_t nowLocalTsfUs) const {
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (!peers[i].inUse || memcmp(peers[i].mac, mac, 6u) != 0) continue;
            uint8_t slot = 0u;
            uint32_t leftTu = 0u;
            return peerSlotNow(peers[i], nowLocalTsfUs, &slot, &leftTu) ? slot : -1;
        }
        return -1;
    }

    // Returns true if peerMac is expected to be tuned to `curChan` right now (or unknown/multicast).
    // When false (peer is away on infra Ch 56 / Ch 6), caller defers unicast TX until peer enters `curChan`!
    // The last `tailTu` before the device leaves `curChan` and the first `headTu` after it arrives do not count.
    bool isPeerOnChanNow(const uint8_t peerMac[6], uint64_t nowLocalTsfUs, uint8_t curChan,
                         uint32_t tailTu = 3u, uint32_t headTu = 0u) const {
        if (!peerMac || (peerMac[0] & 1u) != 0u || curChan == 0u) return true;
        const AwdlPeerEntry *peer = nullptr;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse && memcmp(peers[i].mac, peerMac, 6u) == 0) {
                peer = &peers[i];
                break;
            }
        }
        if (!peer || !peer->hasChanSeq) return true;
        bool hasCurChanAnywhere = false;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (peer->chanSeq[s] == curChan) { hasCurChanAnywhere = true; break; }
        }
        if (!hasCurChanAnywhere) return true; // never stall forever if peer doesn't advertise curChan
        uint8_t slot = 0u;
        uint32_t leftTu = 0u;
        if (!peerSlotNow(*peer, nowLocalTsfUs, &slot, &leftTu)) return true;
        if (peer->chanSeq[slot] != curChan) return false;
        if (leftTu <= tailTu && peer->chanSeq[(slot + 1u) & 0x0fu] != curChan) return false;
        const uint32_t slotTu = kAwdlSlotUs / kAwdlTuUs;
        return leftTu + headTu <= slotTu || peer->chanSeq[(slot + 15u) & 0x0fu] == curChan;
    }

    void noteUnicast(const uint8_t mac[6], uint64_t nowMs) {
        if (AwdlPeerEntry *p = findPeer(mac)) p->lastUnicastMs = nowMs;
    }

    // Whether the device spends only a few slots of its sequence on `chan`, as one without a transfer does.
    static constexpr uint32_t kSparseSlots = 3u;
    bool isSparse(const uint8_t mac[6], uint8_t chan) const {
        const AwdlPeerEntry *p = findPeer(mac);
        if (!p || !p->hasChanSeq) return false;
        uint32_t n = 0u;
        for (uint8_t c : p->chanSeq) n += c == chan ? 1u : 0u;
        return n != 0u && n <= kSparseSlots;
    }

    // Whether the device is on `chan` for more slots than a sparse one. False when its sequence is not known.
    bool isDense(const uint8_t mac[6], uint8_t chan) const {
        const AwdlPeerEntry *p = findPeer(mac);
        if (!p || !p->hasChanSeq) return false;
        uint32_t n = 0u;
        for (uint8_t c : p->chanSeq) n += c == chan ? 1u : 0u;
        return n > kSparseSlots;
    }

    // Whether a sparse device still listens `airTu` from now when it only does so in the first `windowTu` of a slot. One that
    // sent a frame a moment ago is awake in any case.
    static constexpr uint32_t kAwakeMs = 20u;
    bool isAwake(const uint8_t mac[6], uint64_t nowLocalTsfUs, uint64_t nowMs, uint32_t windowTu, uint32_t airTu) const {
        const AwdlPeerEntry *p = findPeer(mac);
        uint8_t slot = 0u;
        uint32_t leftTu = 0u;
        if (!p || (p->lastUnicastMs != 0u && nowMs < p->lastUnicastMs + kAwakeMs)) return true;
        return !peerSlotNow(*p, nowLocalTsfUs, &slot, &leftTu) || kAwdlSlotUs / kAwdlTuUs - leftTu + airTu <= windowTu;
    }

    // Whether a frame for `mac` may go on the TCL ring at `cntvct` when both interfaces share a channel. Such a frame is not
    // sent again, so it waits for the device whenever its times are known, whoever is the master. Without a clock they are not.
    bool mayRingNow(const uint8_t mac[6], uint64_t cntvct, uint8_t curChan, uint32_t tailTu) const {
        return !clock.calibrated || isPeerOnChanNow(mac, clock.nowTsfUs(cntvct), curChan, tailTu);
    }

    uint32_t activePeerCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse) n++;
        }
        return n;
    }

    const AwdlPeerEntry *findPeer(const uint8_t mac[6]) const { return const_cast<AwdlEngineState *>(this)->findPeer(mac); }

    AwdlPeerEntry *findPeer(const uint8_t mac[6]) {
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse && memcmp(peers[i].mac, mac, 6u) == 0) return &peers[i];
        }
        return nullptr;
    }

    static constexpr int32_t kAwdlMinElectionRssi = -72;

    void recomputeElection() {
        const bool oldIsMaster = isMaster;
        uint8_t oldTopMaster[6];
        memcpy(oldTopMaster, topMaster, 6u);

        bool     bestIsMaster = true;
        uint8_t  bestTop[6];
        uint8_t  bestSync[6];
        uint32_t bestMetric = selfMetric;
        uint32_t bestDist = 0u;
        memcpy(bestTop, selfMac, 6u);
        memcpy(bestSync, selfMac, 6u);

        // Pass 1: prefer nearby peers (>= -72 dBm) so distant weak neighbors (-87..-89 dBm)
        // never hijack our master election and cause SameTree=No / STALE RLFC.
        bool foundNearby = false;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            const AwdlPeerEntry &p = peers[i];
            if (!p.inUse || p.topMasterMetric == 0u) continue;
            if (p.lastRssi < kAwdlMinElectionRssi) continue;
            if (electionOutranks(p.topMasterMetric, p.topMaster, bestMetric, bestTop)) {
                bestIsMaster = false;
                memcpy(bestTop, p.topMaster, 6u);
                memcpy(bestSync, p.mac, 6u);
                bestMetric = p.topMasterMetric;
                bestDist   = p.distToMaster + 1u;
                foundNearby = true;
            }
        }
        // Pass 2: fallback to weaker peers only if zero nearby peers outrank us.
        if (!foundNearby) {
            for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
                const AwdlPeerEntry &p = peers[i];
                if (!p.inUse || p.topMasterMetric == 0u) continue;
                if (electionOutranks(p.topMasterMetric, p.topMaster, bestMetric, bestTop)) {
                    bestIsMaster = false;
                    memcpy(bestTop, p.topMaster, 6u);
                    memcpy(bestSync, p.mac, 6u);
                    bestMetric = p.topMasterMetric;
                    bestDist   = p.distToMaster + 1u;
                }
            }
        }

        isMaster        = bestIsMaster;
        memcpy(topMaster, bestTop, 6u);
        memcpy(syncAddr, bestSync, 6u);
        topMasterMetric = bestMetric;
        distToMaster    = bestDist;

        // Preserve masterTsfOffsetUs & hasMasterSyncPhase when topMaster did NOT change!
        if (isMaster != oldIsMaster || memcmp(topMaster, oldTopMaster, 6u) != 0) {
            masterTsfOffsetUs  = 0;
            hasMasterSyncPhase = false;
        }
    }

    // Ingest a received AWDL Action body (already stripped of 24B 802.11 header).
    // Returns pointer to updated peer entry, or nullptr on drop/self-loop.
    AwdlPeerEntry *onRxActionBody(const uint8_t *body, uint32_t len,
                                  const uint8_t srcMac[6], const uint8_t bssid[6],
                                  int32_t rssiDbm, uint32_t freqMhz,
                                  uint64_t rxTsfUs, uint64_t nowMs,
                                  ParsedAwdlAction *outParsed = nullptr,
                                  bool *outWasNew = nullptr,
                                  uint8_t evictedMac[6] = nullptr,
                                  bool *outEvicted = nullptr) {
        if (outWasNew) *outWasNew = false;
        if (outEvicted) *outEvicted = false;
        if (srcMac && memcmp(srcMac, selfMac, 6u) == 0) {
            drops.afSelfLoop++;
            return nullptr;
        }
        ParsedAwdlAction pa = {};
        if (!parseAwdlActionBody(body, len, srcMac, bssid, &pa, &drops)) return nullptr;
        if (outParsed) *outParsed = pa;

        if (pa.subtype == kAwdlSubtypePsf) rxPsfTotal++;
        else if (pa.subtype == kAwdlSubtypeMif) rxMifTotal++;

        AwdlPeerEntry *slot = findPeer(srcMac);
        if (!slot) {
            // Find free slot or evict oldest (LRU)
            uint32_t victim = 0u;
            uint64_t oldest = ~0ULL;
            for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
                if (!peers[i].inUse) {
                    slot = &peers[i];
                    break;
                }
                if (peers[i].lastSeenMs < oldest) {
                    oldest = peers[i].lastSeenMs;
                    victim = i;
                }
            }
            if (!slot) {
                slot = &peers[victim];
                drops.peerTableEvict++;
                if (evictedMac) memcpy(evictedMac, slot->mac, 6u);
                if (outEvicted) *outEvicted = true;
            }
            memset(slot, 0, sizeof(*slot));
            slot->inUse = true;
            slot->lastRssi = -50;
            memcpy(slot->mac, srcMac, 6u);
            if (outWasNew) *outWasNew = true;
        }

        slot->lastSeenMs    = nowMs;
        slot->lastRssi      = rssiDbm;
        slot->lastFreqMhz   = freqMhz;
        slot->lastRxTsfUs   = rxTsfUs;
        slot->lastPhyTxTime = pa.phyTxTime;
        if (pa.subtype == kAwdlSubtypePsf) slot->rxPsfCount++;
        else if (pa.subtype == kAwdlSubtypeMif) slot->rxMifCount++;
        if (pa.hasSyncParams) {
            slot->masterChan = pa.masterChan;
            updatePeerPhase(*slot, pa, rxTsfUs);
        }
        if (pa.hasChanSeq) {
            slot->hasChanSeq = true;
            memcpy(slot->chanSeq, pa.chanSeq, 16u);
        }
        if (pa.hasElection) {
            memcpy(slot->topMaster, pa.topMaster, 6u);
            slot->topMasterMetric = pa.topMasterMetric;
            slot->selfMetric      = pa.selfMetric;
            slot->distToMaster    = pa.distToMaster;
        } else if (pa.hasSyncParams) {
            // Fallback: use sync params masterAddr with default metric 60
            memcpy(slot->topMaster, pa.masterAddr, 6u);
            if (slot->topMasterMetric == 0u) slot->topMasterMetric = 60u;
        }
        if (pa.hasHt) {
            slot->hasHt  = true;
            slot->htCaps = pa.htCaps;
            slot->htStreams = pa.htStreams;
        }
        if (pa.hasVht) {
            slot->hasVht  = true;
            slot->vhtCaps = pa.vhtCaps;
            slot->vhtStreams = pa.vhtStreams;
        }
        if (pa.hasVersion) {
            slot->peerVer  = pa.peerVer;
            slot->devClass = pa.devClass;
        }

        recomputeElection();
        if (!isMaster && memcmp(slot->mac, topMaster, 6u) == 0) {
            memcpy(syncAddr, slot->mac, 6u);
            if (rxTsfUs != 0u && pa.phyTxTime != 0u) {
                int32_t d = static_cast<int32_t>(pa.phyTxTime - static_cast<uint32_t>(rxTsfUs));
                masterTsfOffsetUs = static_cast<int64_t>(d);
                if (pa.hasSyncParams) {
                    const uint32_t awP = pa.awPeriod ? pa.awPeriod : kAwdlAwPeriodTu;
                    const uint32_t pm  = pa.presenceMode ? pa.presenceMode : 4u;
                    const uint32_t eawTu = awP * pm;
                    masterAwPeriodTu   = static_cast<uint16_t>(awP);
                    masterPresenceMode = static_cast<uint8_t>(pm);
                    // Anchor = local TSF when the current EAW cycle started (rxTsf - (eawTu - txDownCounter) * 1024)
                    uint32_t intoCycleTu = (pa.txDownCounter <= eawTu) ? (eawTu - pa.txDownCounter) : 0u;
                    uint32_t intoCycleAws = awP ? (intoCycleTu / awP) : 0u;
                    masterAwAnchorLocalUs = rxTsfUs - static_cast<uint64_t>(intoCycleTu) * kAwdlTuUs;
                    // pa.nextAwSeq is the sequence of the NEXT AW (intoCycleAws + 1 after EAW start),
                    // so normalize anchorSeq back to the EAW start boundary.
                    masterAwAnchorSeq     = static_cast<uint16_t>(pa.nextAwSeq - static_cast<uint16_t>(intoCycleAws + 1u));
                    hasMasterSyncPhase    = true;
                }
            }
            if (pa.hasElection && pa.masterCounter != 0u) {
                masterCounter = pa.masterCounter;
            }
        }
        return slot;
    }

    // Age out inactive peers; returns number of expired peers written to evictedMacs.
    uint32_t expirePeers(uint64_t nowMs, uint32_t timeoutMs,
                         uint8_t evictedMacs[][6], uint32_t maxEvict) {
        uint32_t n = 0u;
        bool changed = false;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (!peers[i].inUse) continue;
            if (nowMs >= peers[i].lastSeenMs && (nowMs - peers[i].lastSeenMs) >= timeoutMs) {
                if (evictedMacs && n < maxEvict) memcpy(evictedMacs[n], peers[i].mac, 6u);
                n++;
                memset(&peers[i], 0, sizeof(peers[i]));
                changed = true;
            }
        }
        if (changed) recomputeElection();
        return n;
    }
};

// Firmware peers on the AWDL interface. There are fewer of them than devices in a busy room, and only a device that holds
// one can exchange unicast data, so the rules below keep them for near devices and for transfers that are running.
enum AwdlHwSlotState : uint8_t {
    kAwdlHwFree  = 0u,
    kAwdlHwLive  = 1u,
    kAwdlHwStuck = 2u, // the firmware has not confirmed PEER_DELETE and may still write the slot's reorder queues
};

struct AwdlHwSlot {
    uint8_t  state = kAwdlHwFree;
    uint8_t  mac[6] = {};
    bool     kicked = false;  // the firmware reported PEER_STA_KICKOUT; see awdlHwKicked()
    bool     ready = false;   // the firmware has its rates and lets data through; a live peer can still wait for that
    uint16_t baTids = 0u;     // TIDs with a receive block-ack session
    uint64_t lastDataMs = 0u; // last unicast frame or block-ack request from the peer
};

constexpr int32_t  kAwdlHwWeakDbm        = -72;    // a device below this only gets a slot while many are free
constexpr uint32_t kAwdlHwNearReserve    = 4u;     // free slots a weak device leaves alone
constexpr int32_t  kAwdlHwEvictMarginDb  = 10;     // how much stronger a device has to be to take a slot over
constexpr uint32_t kAwdlHwDataHoldMs     = 10000u;
constexpr uint32_t kAwdlHwBaHoldMs       = 60000u; // peers do not always send DELBA, so a session does not hold a slot forever
constexpr uint32_t kAwdlHwRetryMs        = 30000u;
constexpr uint32_t kAwdlHwMaxStuck       = 4u; // with this many unconfirmed deletions, live peers are left where they are
constexpr int32_t  kAwdlHwUnknownDbm     = -127;

inline int32_t awdlPeerRssi(const AwdlPeerEntry *peers, uint32_t nPeers, const uint8_t mac[6]) {
    for (uint32_t i = 0u; i < nPeers; ++i) {
        if (peers[i].inUse && memcmp(peers[i].mac, mac, 6u) == 0) return peers[i].lastRssi;
    }
    return kAwdlHwUnknownDbm;
}

inline AwdlHwSlot *awdlHwFindLive(AwdlHwSlot *slots, uint32_t nSlots, const uint8_t mac[6]) {
    for (uint32_t i = 0u; i < nSlots; ++i) {
        if (slots[i].state == kAwdlHwLive && memcmp(slots[i].mac, mac, 6u) == 0) return &slots[i];
    }
    return nullptr;
}

inline bool awdlHwSlotBusy(const AwdlHwSlot &s, uint64_t nowMs) {
    if (s.state != kAwdlHwLive || s.lastDataMs == 0u) return false;
    const uint64_t idle = nowMs > s.lastDataMs ? nowMs - s.lastDataMs : 0u;
    return idle < (s.baTids ? kAwdlHwBaHoldMs : kAwdlHwDataHoldMs);
}

// A live slot whose device is no longer heard from and has no transfer running.
inline bool awdlHwSlotOrphan(const AwdlHwSlot &s, const AwdlPeerEntry *peers, uint32_t nPeers, uint64_t nowMs) {
    return s.state == kAwdlHwLive && !awdlHwSlotBusy(s, nowMs) &&
           awdlPeerRssi(peers, nPeers, s.mac) == kAwdlHwUnknownDbm;
}

inline bool awdlHwMayDelete(const AwdlHwSlot *slots, uint32_t nSlots) {
    uint32_t stuck = 0u;
    for (uint32_t i = 0u; i < nSlots; ++i) stuck += slots[i].state == kAwdlHwStuck ? 1u : 0u;
    return stuck < kAwdlHwMaxStuck;
}

// The live slot to rebuild next, or nSlots. After PEER_STA_KICKOUT the firmware fails every frame the TCL ring carries to that
// peer until the peer is deleted and created again. That ends the peer's receive block-ack sessions and keeps the worker, which
// also serves the station, waiting for up to 0.8 s, so only a device that `wanted(mac)` says has frames to get is rebuilt. The
// device with the latest traffic comes first.
template <typename Wanted>
uint32_t awdlHwKicked(const AwdlHwSlot *slots, uint32_t nSlots, Wanted wanted) {
    uint32_t best = nSlots;
    for (uint32_t i = 0u; i < nSlots; ++i) {
        if (slots[i].state != kAwdlHwLive || !slots[i].kicked || !wanted(slots[i].mac)) continue;
        if (best == nSlots || slots[i].lastDataMs > slots[best].lastDataMs) best = i;
    }
    return best;
}

// The devices that unicast frames on the TCL ring went to last.
struct AwdlRecentTx {
    static constexpr uint32_t kHoldMs = 2000u;
    struct { uint8_t mac[6]; uint64_t ms; } to[8] = {};

    void note(const uint8_t mac[6], uint64_t nowMs) {
        if (mac[0] & 1u) return;
        uint32_t k = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (memcmp(to[i].mac, mac, 6u) == 0) { k = i; break; }
            if (to[i].ms < to[k].ms) k = i;
        }
        memcpy(to[k].mac, mac, 6u);
        to[k].ms = nowMs;
    }

    bool has(const uint8_t mac[6], uint64_t nowMs) const {
        for (const auto &t : to) {
            if (t.ms != 0u && nowMs < t.ms + kHoldMs && memcmp(t.mac, mac, 6u) == 0) return true;
        }
        return false;
    }
};

// Unicast frames for a shared channel that wait for their device. Each device is judged by itself, so that one that is away does
// not hold back the frames for another, and the frames for one device keep their order. The caller serializes all calls and has
// a buffer for each `buf`.
struct AwdlDeferList {
    static constexpr uint32_t kCap = 256u;
    static constexpr uint32_t kWaitMs = 600u; // then a frame goes out without its device being there
    static constexpr uint32_t kSequenceMs = 1200u; // longer than the 16 slots: a device that comes back at all was there
    struct Item {
        uint32_t ms;
        uint8_t  dst[6];
        uint8_t  buf;
    };
    Item     items[kCap] = {}; // in the order they came
    uint64_t used[kCap / 64u] = {}; // buffers
    uint32_t count = 0u;

    void clear() {
        memset(used, 0, sizeof(used));
        count = 0u;
    }

    bool waiting(const uint8_t dst[6]) const {
        for (uint32_t i = 0u; i < count; ++i) {
            if (memcmp(items[i].dst, dst, 6u) == 0) return true;
        }
        return false;
    }

    // The buffer for the new frame, or -1 when all are in use.
    int add(const uint8_t dst[6], uint64_t nowMs) {
        for (uint32_t w = 0u; w < kCap / 64u; ++w) {
            if (used[w] == ~0ULL) continue;
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(~used[w]));
            used[w] |= 1ULL << bit;
            Item &it = items[count++];
            it.ms  = static_cast<uint32_t>(nowMs);
            it.buf = static_cast<uint8_t>(w * 64u + bit);
            memcpy(it.dst, dst, 6u);
            return it.buf;
        }
        return -1;
    }

    // Removes the first frame whose device is `ready(dst)`, or that has waited for `waitMs`, and returns its buffer, or -1. The
    // buffer is free for the next add(). `ready` must not change its answer for a device within one call.
    template <typename Ready>
    int take(uint64_t nowMs, Ready ready, bool *late, uint32_t waitMs = kWaitMs) {
        uint8_t held[kAwdlMaxPeers]; // the first frame of each device that is not ready; an unknown device always is
        uint32_t nHeld = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            const Item &it = items[i];
            uint32_t h = 0u;
            while (h < nHeld && memcmp(items[held[h]].dst, it.dst, 6u) != 0) ++h;
            if (h < nHeld) continue;
            const bool now = ready(it.dst);
            // Signed: a frame can be newer than the caller's time.
            if (now || static_cast<int32_t>(static_cast<uint32_t>(nowMs) - it.ms) >= static_cast<int32_t>(waitMs)) {
                const uint8_t buf = it.buf;
                *late = !now;
                used[buf / 64u] &= ~(1ULL << (buf % 64u));
                count--;
                memmove(&items[i], &items[i + 1u], (count - i) * sizeof(Item));
                return buf;
            }
            if (nHeld == kAwdlMaxPeers) return -1;
            held[nHeld++] = static_cast<uint8_t>(i);
        }
        return -1;
    }
};

// When the AWDL interface is restarted after the firmware has refused its management frames, and when a restart that failed is
// tried again. Without the latter the interface would stay down until the system configures it anew.
struct AwdlRestarts {
    static constexpr uint32_t kErrors = 6u;         // refused management frames in a row
    static constexpr uint32_t kBusyErrors = 24u;    // the same while data arrives: a restart loses the frames in the air
    // Data arrives while the last frame did so within this time. It covers the 524 ms a device with half of the slots is away. It
    // is close to the time in which 6 frames are refused, 0.6 to 0.9 s at the usual rate: when the firmware refuses the data
    // too, the restart comes at most 0.1 s later and before the frames that wait reach kAwdlUniDeadlineMs.
    static constexpr uint32_t kBusyMs = 700u;
    static constexpr uint32_t kGapMs = 5000u;       // between two restarts
    static constexpr uint32_t kQuickGapMs = 1000u;  // the same when the last one helped; frames that wait live for 2 s at most
    static constexpr uint32_t kQuickMax = 3u;       // so many in a row, then the long gap again
    static constexpr uint32_t kRetryMs = 500u, kRetryMaxMs = 60000u; // it doubles; one try can take a second

    uint64_t lastMs = 0u;
    uint32_t okMark = 0u;
    uint32_t quick = 0u;
    bool     failed = false;
    uint32_t retryMs = 0u;
    uint64_t retryAtMs = 0u;
    uint32_t failures = 0u;

    // `okFrames`: management frames delivered so far. `quickly`: frames that are sent again wait for the interface, so a restart
    // costs little and comes early. `arrivedMs`: when a device last acknowledged a unicast frame; handing one over says nothing.
    // `busyMs`: for how long that counts, 0 for never.
    bool due(uint32_t errors, uint32_t okFrames, bool quickly, uint64_t nowMs, uint64_t arrivedMs = 0u, uint32_t busyMs = kBusyMs) const {
        const bool helped = quickly && quick < kQuickMax && okFrames != okMark;
        const bool busy = !quickly && arrivedMs != 0u && nowMs < arrivedMs + busyMs;
        return errors >= (busy ? kBusyErrors : kErrors) && nowMs >= lastMs + (helped ? kQuickGapMs : kGapMs);
    }

    void done(bool ok, uint32_t okFrames, uint64_t nowMs) {
        if (!ok) {
            failures++;
            retryMs = !failed ? kRetryMs : retryMs * 2u < kRetryMaxMs ? retryMs * 2u : kRetryMaxMs;
            retryAtMs = nowMs + retryMs;
            failed = true;
            return;
        }
        failed = false;
        quick = lastMs != 0u && nowMs < lastMs + kGapMs ? quick + 1u : 0u;
        lastMs = nowMs;
        okMark = okFrames;
    }

    bool retry(uint64_t nowMs) const { return failed && nowMs >= retryAtMs; }
};

// Both WMI management completion events carry WMI_MGMT_TX_COMP_STATUS_TYPE.
// COMPLETE_NO_ACK counts as a failed delivery, but the firmware did send the frame.
// Only the first report for one ADDBA response can add to the refusal streak.
struct AwdlMgmtCompletions {
    enum : uint32_t { kOk = 0u, kDiscard = 1u, kInspect = 2u, kNoAck = 3u };
    uint32_t ok = 0u, errors = 0u, refused = 0u;
    uint32_t discard = 0u, inspect = 0u, noAck = 0u, other = 0u;

    void note(uint32_t status, bool resend) {
        if (status == kOk) {
            ok++;
            refused = 0u;
            return;
        }
        errors++;
        if (status == kNoAck) {
            noAck++;
            refused = 0u;
            return;
        }
        if (status == kDiscard) discard++;
        else if (status == kInspect) inspect++;
        else other++;
        if (!resend) refused++;
    }
};

// A firmware parameter of the AWDL interface that the serial console turns on and off. The command has no answer, so `told` is
// only what was sent.
struct AwdlVdevFlag {
    static constexpr uint8_t kUnknown = 2u;
    uint8_t want = 0u;
    uint8_t told = 0u; // a new interface has 0
    bool    need = false; // `txmode 4` needs the value 1, whatever `want` says

    uint8_t value() const { return need ? uint8_t{1} : want; }
    void created() { told = 0u; }
    void restarted() { if (value() != 0u || told != 0u) told = kUnknown; } // whether the value outlives a restart is not known
    bool due() const { return told != value(); }
};

// ---- Cross-channel unicast on the TCL ring, `txmode 4` ----
// The firmware's rate control can end at VHT20 MCS 0 (rate code 0x300), where a device acknowledges nothing more and no lower rate
// is allowed; every further frame then fails with release reason 2 until the firmware peer is deleted and created again. The rule,
// its limits and AwdlTclPeerFailTracker are from upstream #174, commits b1c00afa and 9c29a8ad by Rose Ding, measured there with
// firmware 16.0.8.310: at least 8 such failures in a row, 250 ms apart from the third to the last, by a device that is still heard.
constexpr uint32_t kAwdlRcResetMinConsecR2 = 8u;
constexpr uint32_t kAwdlRcResetLatchAtR2   = 3u;
constexpr uint64_t kAwdlRcResetMinSpanMs   = 250u;
constexpr uint64_t kAwdlRcResetMaxGapMs    = 5000u;
constexpr uint64_t kAwdlRcResetPeerAliveMs = 3000u;
constexpr uint64_t kAwdlRcResetCooldownMs  = 2000u;
constexpr uint8_t  kAwdlTxNotAcked         = 2u; // TxCompInfo::releaseReason: sent, not acknowledged

struct AwdlTclPeerFailCand {
    uint8_t  mac[6] = {};
    uint32_t consecR2 = 0u;
    uint64_t firstR2Ms = 0u; // of the third failure in the row
    uint64_t lastR2Ms = 0u;

    bool lasts(uint64_t nowMs) const {
        return consecR2 >= kAwdlRcResetMinConsecR2 && firstR2Ms != 0u && lastR2Ms >= firstR2Ms + kAwdlRcResetMinSpanMs &&
               nowMs >= lastR2Ms && nowMs - lastR2Ms <= kAwdlRcResetMaxGapMs;
    }
};

// `heardMs`: when a frame of the device last came in. A sparse device misses frames without any fault of the rate control.
inline bool awdlShouldResetPeerRateCtrl(const AwdlTclPeerFailCand &c, uint64_t nowMs, uint64_t heardMs, bool sparse, uint64_t resetMs) {
    if (!c.lasts(nowMs) || sparse) return false;
    if (heardMs == 0u || nowMs < heardMs || nowMs - heardMs > kAwdlRcResetPeerAliveMs) return false;
    return resetMs == 0u || nowMs >= resetMs + kAwdlRcResetCooldownMs;
}

// Failures in a row for each device. The caller serializes all calls.
struct AwdlTclPeerFailTracker {
    static constexpr uint32_t kMaxTracked = 8u;
    AwdlTclPeerFailCand entries[kMaxTracked] = {}; // consecR2 is 0 in one that is not in use

    void resetAll() {
        for (auto &e : entries) e = {};
    }

    void clearPeer(const uint8_t mac[6]) {
        for (auto &e : entries) {
            if (e.consecR2 != 0u && memcmp(e.mac, mac, 6u) == 0) e = {};
        }
    }

    void recordResult(const uint8_t mac[6], bool acked, uint64_t nowMs) {
        if ((mac[0] & 1u) != 0u) return;
        if (acked) {
            clearPeer(mac);
            return;
        }
        uint32_t k = 0u;
        for (uint32_t i = 0u; i < kMaxTracked; ++i) {
            if (entries[i].consecR2 != 0u && memcmp(entries[i].mac, mac, 6u) == 0) { k = i; break; }
            if (entries[i].lastR2Ms < entries[k].lastR2Ms) k = i; // a free one has 0
        }
        AwdlTclPeerFailCand &e = entries[k];
        if (memcmp(e.mac, mac, 6u) != 0) {
            e = {};
            memcpy(e.mac, mac, 6u);
        }
        // The gap covers the pauses of a TCP connection that sends the same segment again after 1, 2 and 4 s.
        if (e.consecR2 != 0u && (nowMs < e.lastR2Ms || nowMs - e.lastR2Ms > kAwdlRcResetMaxGapMs)) {
            e.consecR2 = 0u;
            e.firstR2Ms = 0u;
        }
        if (++e.consecR2 == kAwdlRcResetLatchAtR2) e.firstR2Ms = nowMs;
        e.lastR2Ms = nowMs;
    }

    uint32_t copyCandidates(uint64_t nowMs, AwdlTclPeerFailCand *out, uint32_t cap) const {
        uint32_t n = 0u;
        for (const auto &e : entries) {
            if (n < cap && e.lasts(nowMs)) out[n++] = e;
        }
        return n;
    }
};

// What unicast to each device did on one path, for `awdl peers`: frames given to it and, for the ring, the reports by release
// reason; 7 is any larger one. The caller serializes all calls.
struct AwdlPathTally {
    struct Dev {
        uint8_t  mac[6];
        uint64_t ms;
        uint32_t frames, done[8];
    } dev[8] = {};

    void clear() { memset(dev, 0, sizeof(dev)); }

    const Dev *find(const uint8_t mac[6]) const {
        for (const auto &d : dev) {
            if (d.ms != 0u && memcmp(d.mac, mac, 6u) == 0) return &d;
        }
        return nullptr;
    }

    void sent(const uint8_t mac[6], uint64_t nowMs) {
        if ((mac[0] & 1u) != 0u) return;
        Dev *d = const_cast<Dev *>(find(mac));
        if (!d) {
            d = &dev[0];
            for (auto &o : dev) if (o.ms < d->ms) d = &o;
            *d = {};
            memcpy(d->mac, mac, 6u);
        }
        d->ms = nowMs;
        d->frames++;
    }

    void done(const uint8_t mac[6], uint8_t reason) {
        if (Dev *d = const_cast<Dev *>(find(mac))) d->done[reason < 7u ? reason : 7u]++;
    }
};

// When en0 goes to 20 MHz and back, without a new association. With en0 at 40 MHz or more on 5150-5350 MHz and awdl0 at 80 MHz on
// 5745 MHz the firmware's receiver calibration fails at every change of the channel, which then takes about 23 ms; with en0 at 20 MHz
// it takes 3 to 6 ms (upstream #174, Finding 5B, firmware 16.0.8.310). That was measured with associations of these widths; whether
// a width changed later has the same effect is not known, and #174 reports none for WMI_VDEV_PARAM_CHWIDTH.
struct AwdlNarrow {
    enum Mode : uint8_t { kOff = 0u, kOn = 1u, kAuto = 2u };
    enum Answer : uint8_t { kUnknown = 0u, kFollowed = 1u, kIgnored = 2u, kSilent = 3u }; // how the AP sends since the change
    static constexpr uint32_t kSliceMs = 1049u;  // traffic is counted over the 16 slots: a device can be away for half of them
    static constexpr uint32_t kBusy = 128u;      // unicast frames in it that make a transfer; discovery has fewer
    static constexpr uint32_t kCalm = 32u;       // fewer are no transfer
    static constexpr uint32_t kCalmSlices = 3u;  // after so many slices in a row
    static constexpr uint32_t kRetryMs = 1000u;
    static constexpr uint32_t kTries = 3u;       // commands to narrow that were not sent, before it is left as it is
    static constexpr uint32_t kSettleMs = 1000u; // the AP may use the old width for this long
    static constexpr uint32_t kJudge = 20u;      // frames after that which decide about the AP

    struct In {
        uint64_t nowMs = 0u;
        bool     up = false;    // connected on 5 GHz
        bool     free = false;  // no scan, no check of the link, no sleep
        bool     apart = false; // awdl0 is up on another channel
        uint32_t joinMhz = 20u; // width of the association
        uint32_t link = 0u;     // changes with each association
        uint32_t frames = 0u;   // unicast frames on awdl0 so far, both directions
        uint32_t rxAll = 0u, rxWide = 0u; // unicast frames from the AP so far, and those wider than 20 MHz
        uint32_t quiet = 0u;    // times QuietWatch found that nothing comes back on en0
    };

    uint8_t  mode = kOff;
    bool     narrow = false;   // the firmware was told 20 MHz
    bool     transfer = false;
    uint8_t  answer = kUnknown;
    uint32_t narrowed = 0u, restored = 0u, failed = 0u, ignored = 0u;
    // A connection ended at 20 MHz. Whether the firmware forgets the width with it is not known, and a 20 MHz receiver would lose
    // what the AP sends at the full width, so the next connection is given its width once.
    bool     owed = false;

    // The width to set now in MHz, or 0. The caller sends the command and calls sent().
    uint32_t step(const In &in) {
        if (in.link != link || !in.up) {
            // A new association starts at its full width.
            link = in.link;
            owed = owed || narrow;
            narrow = transfer = refused = false;
            answer = kUnknown;
            tries = calm = 0u;
            retryMs = 0u;
            sliceMs = in.nowMs;
            sliceFrames = in.frames;
            if (!in.up) return 0u;
        }
        count(in);
        judge(in);
        const bool want = in.joinMhz > 20u && (mode == kOn || (mode == kAuto && transfer && in.apart && !refused));
        if (!want) tries = narrow ? tries : 0u;
        const bool due = want != narrow || (owed && in.joinMhz > 20u);
        if (!due || !in.free || in.nowMs < retryMs || (want && tries >= kTries)) return 0u;
        return want ? 20u : in.joinMhz;
    }

    void sent(uint32_t mhz, bool ok, const In &in) {
        if (!ok) {
            failed++;
            tries++;
            retryMs = in.nowMs + kRetryMs;
            return;
        }
        narrow = mhz == 20u;
        owed = false;
        quietAt = in.quiet;
        (narrow ? narrowed : restored)++;
        tries = 0u;
        retryMs = 0u;
        answer = kUnknown;
        judgeMs = in.nowMs + kSettleMs;
        based = false;
    }

    // `s6 wifi awdl narrow`: a new choice gets new tries.
    void set(uint8_t m) {
        mode = m;
        tries = 0u;
        retryMs = 0u;
        refused = false;
    }

private:
    uint32_t link = 0u, tries = 0u, calm = 0u, sliceFrames = 0u, baseAll = 0u, baseWide = 0u, quietAt = 0u;
    uint64_t retryMs = 0u, sliceMs = 0u, judgeMs = 0u;
    bool     refused = false; // the AP kept its width; not tried again by itself on this association
    bool     based = false;

    void count(const In &in) {
        if (in.nowMs - sliceMs < kSliceMs) return;
        const uint32_t seen = in.frames < sliceFrames ? 0u : in.frames - sliceFrames;
        sliceMs = in.nowMs;
        sliceFrames = in.frames;
        calm = seen < kCalm ? calm + 1u : 0u;
        if (seen >= kBusy) transfer = true;
        if (calm >= kCalmSlices) transfer = false;
    }

    void judge(const In &in) {
        if (narrow && in.quiet != quietAt) {
            // Frames wider than the receiver do not come in at all, so an AP that kept its width can also show as silence.
            quietAt = in.quiet;
            answer = kSilent;
            ignored++;
            refused = mode == kAuto;
            return;
        }
        if (!narrow || answer != kUnknown || in.nowMs < judgeMs) return;
        if (!based || in.rxAll < baseAll || in.rxWide < baseWide) { // `tune clear` starts the counters again
            baseAll = in.rxAll;
            baseWide = in.rxWide;
            based = true;
            return;
        }
        const uint32_t all = in.rxAll - baseAll, wide = in.rxWide - baseWide;
        if (all < kJudge) return;
        answer = wide * 4u > all ? kIgnored : kFollowed;
        if (answer == kFollowed) return;
        ignored++;
        refused = mode == kAuto;
    }
};

enum AwdlHwPickKind : uint8_t {
    kAwdlHwReject = 0u,
    kAwdlHwHave   = 1u, // the device already holds `slot`
    kAwdlHwUse    = 2u, // `slot` is free
    kAwdlHwEvict  = 3u, // delete the peer in `slot` first
};

struct AwdlHwPick {
    AwdlHwPickKind kind = kAwdlHwReject;
    uint32_t       slot = 0u;
};

inline AwdlHwPick pickAwdlHwSlot(const AwdlHwSlot *slots, uint32_t nSlots, const AwdlPeerEntry *peers, uint32_t nPeers,
                                 const uint8_t mac[6], uint64_t nowMs) {
    const int32_t rssi = awdlPeerRssi(peers, nPeers, mac);
    uint32_t nFree = 0u, freeSlot = 0u, victim = nSlots;
    int32_t victimRssi = 0;
    for (uint32_t i = 0u; i < nSlots; ++i) {
        const AwdlHwSlot &s = slots[i];
        if (s.state == kAwdlHwFree) {
            if (nFree++ == 0u) freeSlot = i;
            continue;
        }
        if (memcmp(s.mac, mac, 6u) == 0) return { s.state == kAwdlHwLive ? kAwdlHwHave : kAwdlHwReject, i };
        if (s.state != kAwdlHwLive || awdlHwSlotBusy(s, nowMs)) continue;
        const int32_t r = awdlPeerRssi(peers, nPeers, s.mac);
        if (victim == nSlots || r < victimRssi) {
            victim = i;
            victimRssi = r;
        }
    }
    const bool weak = rssi < kAwdlHwWeakDbm;
    if (nFree > (weak ? kAwdlHwNearReserve : 0u)) return { kAwdlHwUse, freeSlot };
    if (weak || victim == nSlots || !awdlHwMayDelete(slots, nSlots) || rssi < victimRssi + kAwdlHwEvictMarginDb) return {};
    return { kAwdlHwEvict, victim };
}

// Whether a frame for the device `p` asks for a firmware peer: it has none, and no try failed a moment ago. Each failed try can
// keep the worker, which also serves the station, for 0.3 s. A device that is not in the table keeps no time for the next try.
inline bool awdlHwWanted(const AwdlHwSlot *slots, uint32_t nSlots, const AwdlPeerEntry *p, uint64_t nowMs) {
    if (!p || nowMs < p->hwRetryMs) return false;
    for (uint32_t i = 0u; i < nSlots; ++i) {
        if (slots[i].state != kAwdlHwFree && memcmp(slots[i].mac, p->mac, 6u) == 0) return false;
    }
    return true;
}

// The strongest near device that has no slot and could get one, or nPeers. A device can come close, or a slot can become
// available, long after the device was first heard.
inline uint32_t nextAwdlHwPeer(const AwdlHwSlot *slots, uint32_t nSlots, const AwdlPeerEntry *peers, uint32_t nPeers,
                               uint64_t nowMs) {
    uint32_t best = nPeers;
    for (uint32_t i = 0u; i < nPeers; ++i) {
        const AwdlPeerEntry &p = peers[i];
        if (!p.inUse || p.lastRssi < kAwdlHwWeakDbm || nowMs < p.hwRetryMs) continue;
        if (best != nPeers && p.lastRssi <= peers[best].lastRssi) continue;
        const AwdlHwPickKind k = pickAwdlHwSlot(slots, nSlots, peers, nPeers, p.mac, nowMs).kind;
        if (k == kAwdlHwUse || k == kAwdlHwEvict) best = i;
    }
    return best;
}

// True when AWDL and the station use different primary channels inside the same 5 GHz 80 MHz block, for example awdl0 on
// 149 and en0 on 157. An 80 MHz AWDL interface then shares its block with the station's narrower channel on the only MAC.
inline constexpr bool awdlSharesBlock(uint32_t awdlFreqMhz, uint32_t awdlCenterMhz, uint32_t staFreqMhz, uint32_t staCenterMhz) {
    return staFreqMhz != 0u && staFreqMhz != awdlFreqMhz && awdlCenterMhz != 0u && awdlCenterMhz == staCenterMhz;
}

// ---- 5. The tablet's own absence from the AWDL channel ----
// With the station on another channel the firmware takes the only radio to that channel once per beacon interval, for about
// a third of it. It does not say when, but the time shows in what the tablet receives and in which frames get through. The
// position is fixed in our own TSF until an interface restarts, and differs after each restart.
struct AwdlSelfAway {
    static constexpr uint32_t kTus = 100u;        // the beacon interval of both interfaces; one bin per TU
    static constexpr uint32_t kSamples = 32u;     // samples and
    static constexpr uint32_t kPeriods = 12u;     // beacon intervals they come from, before the gap between them is trusted
    static constexpr uint32_t kLearnMs = 30000u;  // the window moves by a few TU per minute, so older samples do not count
    static constexpr uint32_t kMinTu = 25u, kMaxTu = 48u;     // a length outside is not this window
    static constexpr uint32_t kLearnTu = 30u;     // a shorter gap can be a part of it, cut by a report that waited long
    static constexpr uint32_t kNearTu = 10u;      // evidence of absence farther outside has another cause

    uint16_t hits[kTus] = {};
    uint32_t samples = 0u, periods = 0u;
    uint64_t lastPeriod = 0u;
    uint64_t sinceMs = 0u;
    bool     known = false;
    uint32_t startTu = 0u, lenTu = 0u;
    uint32_t learned = 0u, forgot = 0u, moved = 0u;
    // Single frames arrive on the AWDL channel deep inside a window that is right. The window is only wrong when they are a
    // large part of what arrives, and an edge only when frames keep arriving behind it.
    static constexpr uint32_t kEdgeTu = 4u, kEdgeHits = 2u;
    static constexpr uint32_t kJudge = 64u;       // the deep frames are judged against this many
    static constexpr uint32_t kDeepMax = 10u;
    uint32_t judged = 0u, deep = 0u, edge[2] = {}; // edge: frames behind the start and the end since the edge last moved
    static constexpr uint32_t kSeenTu = 5u;
    uint16_t seenOn[kTus / kSeenTu] = {}, seenOff[kTus / kSeenTu] = {}; // exact arrivals on the AWDL and the station's channel
    static constexpr uint32_t kKeys = 6u;
    uint32_t key[kKeys] = {};

    static uint32_t phase(uint64_t tsfUs) { return static_cast<uint32_t>(tsfUs / kAwdlTuUs % kTus); }
    uint32_t intoTu(uint64_t tsfUs) const { return (phase(tsfUs) + kTus - startTu) % kTus; }
    bool inside(uint64_t tsfUs) const { return known && intoTu(tsfUs) < lenTu; }

    void restart() {
        memset(hits, 0, sizeof(hits));
        samples = periods = 0u;
        lastPeriod = sinceMs = 0u;
        judged = deep = edge[0] = edge[1] = 0u;
    }

    void clearSeen() {
        memset(seenOn, 0, sizeof(seenOn));
        memset(seenOff, 0, sizeof(seenOff));
    }

    void forget() {
        if (known) forgot++;
        known = false;
        restart();
    }

    // Forgets the window when one of the things it depends on is another one than at the last call. Each counter is compared by
    // itself: `tsfJumps` starts at 0 again with each start, so a sum of them can stay the same.
    void bind(uint32_t staMhz, uint32_t awdlMhz, uint32_t bssid, uint32_t starts, uint32_t recovers, uint32_t tsfJumps) {
        const uint32_t now[kKeys] = { staMhz, awdlMhz, bssid, starts, recovers, tsfJumps };
        if (memcmp(key, now, sizeof(key)) == 0) return;
        memcpy(key, now, sizeof(key));
        forget();
    }

    // The tablet received something on the AWDL channel at `tsfUs`, a time taken by the hardware. The time of a report from the
    // firmware does not serve: it includes the wait for the frame's turn and for the worker, and hides the window.
    void here(uint64_t tsfUs, uint64_t nowMs) {
        note(seenOn, tsfUs);
        if (known) {
            judge(tsfUs);
            return;
        }
        if (samples != 0u && nowMs > sinceMs + kLearnMs) restart();
        if (samples == 0u) sinceMs = nowMs;
        uint16_t &h = hits[phase(tsfUs)];
        if (h < 0xffffu) h++;
        samples++;
        const uint64_t period = tsfUs / (kTus * kAwdlTuUs);
        if (periods == 0u || period != lastPeriod) periods++;
        lastPeriod = period;
        if (samples >= kSamples && periods >= kPeriods) learn();
    }

    // The tablet was on the station's channel at `tsfUs`.
    void away(uint64_t tsfUs) {
        note(seenOff, tsfUs);
        if (!known || inside(tsfUs)) return;
        const uint32_t before = kTus - intoTu(tsfUs), after = intoTu(tsfUs) - lenTu + 1u;
        if ((before < after ? before : after) > kNearTu) return;
        if (before < after) startTu = phase(tsfUs), lenTu += before;
        else lenTu += after;
        edge[before < after ? 0u : 1u] = 0u;
        checkMoved();
    }

    // Whether a frame may go out: `leadTu` before the tablet leaves is too late, `backTu` after it returns too early.
    bool clear(uint64_t tsfUs, uint32_t leadTu, uint32_t backTu) const {
        const uint32_t into = intoTu(tsfUs);
        return known && into >= lenTu + backTu && kTus - into > leadTu;
    }

private:
    static void note(uint16_t (&seen)[kTus / kSeenTu], uint64_t tsfUs) {
        uint16_t &n = seen[phase(tsfUs) / kSeenTu];
        if (n < 0xffffu) n++;
    }

    void judge(uint64_t tsfUs) {
        if (inside(tsfUs)) {
            const uint32_t into = intoTu(tsfUs), side = into < lenTu / 2u ? 0u : 1u;
            const uint32_t depth = side == 0u ? into + 1u : lenTu - into;
            if (depth > kEdgeTu) {
                deep++;
            } else if (++edge[side] >= kEdgeHits) {
                edge[side] = 0u;
                if (side == 0u) startTu = (startTu + 1u) % kTus;
                lenTu--;
                checkMoved();
                if (!known) return;
            }
        }
        if (++judged < kJudge) return;
        const bool wrong = deep > kDeepMax;
        judged = deep = 0u;
        if (wrong) forget();
    }

    void checkMoved() {
        moved++;
        if (lenTu < kMinTu || lenTu > kMaxTu) forget();
    }

    // The window is the longest run of TUs without samples.
    void learn() {
        uint32_t best = 0u, bestStart = 0u, run = 0u;
        for (uint32_t i = 0u; i < 2u * kTus; ++i) {
            run = hits[i % kTus] == 0u ? run + 1u : 0u;
            if (run <= best || run > kTus) continue;
            best = run;
            bestStart = (i + 1u - run) % kTus;
        }
        if (best < kLearnTu || best > kMaxTu) return;
        known = true;
        startTu = bestStart;
        lenTu = best;
        learned++;
        restart();
    }
};

// ---- 6. Unicast frames while AWDL and the station are on different channels ----
// The firmware sends such a frame either by itself with WMI_OFFCHAN_DATA_TX, one after the other, or from the TCL ring, where
// the hardware sends it at the rate of the link. For both it reports whether the device answered. The ring is only used
// while both the device and the tablet are on the channel, and little enough is handed over that nothing is left there when
// one of them leaves: frames that wait in the hardware across an absence fail in groups, and after enough failures the
// firmware refuses all frames for the device. When the ring does not deliver, WMI_OFFCHAN_DATA_TX takes over for a while.
// The queue holds a frame until that report arrives, so a frame that was missed can be sent again. It picks the oldest
// frame of any device that is reachable: a device that is away does not hold up the others, and each device's frames keep
// their order unless one of several frames already handed over fails. The caller serializes all calls.
constexpr uint32_t kAwdlUniCap        = 256u;
constexpr uint32_t kAwdlUniFlowCap    = 64u; // for one device; more would reach the deadline before their turn at 6 Mbit/s
constexpr uint32_t kAwdlUniInFlight   = 8u; // handed to the firmware and not reported yet, all devices together
constexpr uint32_t kAwdlUniFlowFlight = 6u; // the same for one device, so that others always find a place
constexpr uint32_t kAwdlUniRetries    = 3u;
constexpr uint32_t kAwdlUniDeadlineMs = 1000u; // about one 1049 ms channel sequence
constexpr uint32_t kAwdlUniSilentMs   = 300u;  // a frame without a report no longer takes a place in the air after this time
constexpr uint32_t kAwdlUniMaxUnreported = 24u; // all frames without a report; 8 of the 32 DMA slots stay for group frames
constexpr uint32_t kAwdlUniReportMs   = 2000u; // a report this late does not come; the driver reuses the DMA slot then too
constexpr uint32_t kAwdlUniHoldMs     = 20u;   // pause after a first failure; it doubles with each further one
constexpr uint32_t kAwdlUniHoldMaxMs  = 160u;
constexpr uint32_t kAwdlUniTailTu     = 3u;    // no frame in the last TUs before the device leaves the channel,
constexpr uint32_t kAwdlSameTailTu    = 8u;    // the same on a shared channel, where the ring takes any number of frames at once
constexpr uint32_t kAwdlUniHeadTu     = 2u;    // and none in the first after it arrives; both cover the error of its phase
constexpr uint32_t kAwdlUniPeriodTu   = 100u;  // the beacon interval both of our interfaces use
constexpr uint32_t kAwdlUniRateWindow = 64u;    // reports of first tries at the chosen rate that are judged together
constexpr uint32_t kAwdlUniRateFails  = 24u;    // failures among them after which the device gets the firmware's 6 Mbit/s
constexpr uint32_t kAwdlUniSlowMs     = 2000u;  // for this long; it doubles each time the chosen rate fails again
constexpr uint32_t kAwdlUniSlowMaxMs  = 16000u;
constexpr uint32_t kAwdlUniGraceMs    = 1000u; // added to the deadline of a frame that lost time to a restart, a lost report or a
                                               // ring that stopped, and of one behind kAwdlUniFlowCap others
constexpr uint32_t kAwdlRingFlow      = 8u;    // frames on the ring without a report, for one device
constexpr uint32_t kAwdlRingTotal     = 12u;   // and for all together
constexpr uint32_t kAwdlRingLeadTu    = 3u;    // error of the times at which the device and the tablet leave
constexpr uint32_t kAwdlRingBackTu    = 4u;    // and at which they return
constexpr uint32_t kAwdlRingHoldMs    = 5u;    // pause after a first failure; it doubles with each further one
constexpr uint32_t kAwdlRingHoldMaxMs = 40u;
constexpr uint32_t kAwdlRingTries     = 2u;    // a frame that failed this often on the ring takes WMI_OFFCHAN_DATA_TX
constexpr uint32_t kAwdlRingQueue     = 128u;  // frames for one device while the ring carries them; a full queue makes TCP start
                                               // over with a small window
constexpr uint32_t kAwdlRingOffMs     = 1000u; // time without the ring after it did not deliver; it doubles each time
constexpr uint32_t kAwdlRingOffMaxMs  = 64000u;
constexpr uint32_t kAwdlRingLateMs    = 20u;   // a frame on the ring this long has waited for the tablet to return
constexpr uint32_t kAwdlRingOverdueMs = 100u;  // no absence of the tablet is that long: the ring does not work
constexpr uint32_t kAwdlRingLostMs    = 250u;  // the frame is sent again, although it may have arrived
constexpr uint32_t kAwdlRingBothFails = 4u;    // failures in a row, the last with WMI_OFFCHAN_DATA_TX, that stop the ring
constexpr uint32_t kAwdlDeadFails     = 5u;    // failures with WMI_OFFCHAN_DATA_TX and nothing delivered, with the ring stopped, that
                                               // make the driver rebuild the device's peer. They are up to 160 ms apart, so
                                               // the tablet's own absence does not explain them
constexpr uint32_t kAwdlDeadHeardMs   = 3000u; // only for a device heard this recently
constexpr uint32_t kAwdlDeadGapMs     = 2000u; // between two of them for one device; it doubles until a frame arrives
constexpr uint32_t kAwdlDeadGapMaxMs  = 64000u;
constexpr uint32_t kAwdlRingFrameUs   = 1000u; // time per frame until it is measured, and the limits of the measured one
constexpr uint32_t kAwdlRingFrameMinUs = 300u, kAwdlRingFrameMaxUs = 3000u;
constexpr uint32_t kAwdlAmsduMinLen   = 1000u; // shorter frames, such as TCP acknowledgments, go alone
constexpr uint32_t kAwdlAmsduMaxLen   = 3839u; // the smaller of the two 802.11n limits, which every device accepts
constexpr uint32_t kAwdlAmsduLongLen  = 7935u; // the larger one, for a device that announces it
constexpr uint32_t kAwdlAmsduFrames   = 5u;    // full frames that fit in the larger one
constexpr uint32_t kAwdlOfdmMaxLen    = 4095u; // the length field of an OFDM frame has 12 bits; it covers the header and the FCS
constexpr uint32_t kAwdlHtMaxUs       = 5400u; // an HT or VHT frame takes at most 5484 us, up to 44 us of them the preamble
constexpr uint32_t kAwdlUniOfdmMbps   = 24u;   // rate of a first try with WMI_OFFCHAN_DATA_TX, unless `txrate` changes it

constexpr uint32_t kAwdlUniFastFlight = 3u;    // A-MSDUs in the air when the rate is chosen by itself. The firmware sends one after the
                                               // other; more of them only wait there, and are lost when the tablet leaves
constexpr uint32_t kAwdlFastFrameUs   = 2000u; // time per frame at an HT or VHT rate until it is measured; nearly all of it is spent
                                               // in the firmware, whatever the rate and length
constexpr uint32_t kAwdlFastFrameMaxUs = 6000u; // a longer time is an absence and not a measurement

// What `s6 wifi awdl tune` can change while the driver runs.
struct AwdlUniTune {
    uint32_t flow      = kAwdlUniFlowFlight;
    uint32_t total     = kAwdlUniInFlight;
    uint32_t holdMs    = kAwdlUniHoldMs;
    uint32_t holdMaxMs = kAwdlUniHoldMaxMs;
    uint32_t tailTu    = kAwdlUniTailTu;
    uint32_t headTu    = kAwdlUniHeadTu;
    uint32_t periodTu  = kAwdlUniPeriodTu; // only for the measurement, see AwdlUniMeter::okPhase
    uint32_t rateFails = kAwdlUniRateFails; // 0 keeps the chosen rate whatever happens
    uint32_t ring      = kAwdlRingFlow;
    uint32_t ringTotal = kAwdlRingTotal;
    uint32_t leadTu    = kAwdlRingLeadTu;
    uint32_t backTu    = kAwdlRingBackTu;
    uint32_t ringHoldMs = kAwdlRingHoldMs;
    uint32_t ringOffMs = kAwdlRingOffMs;
    uint32_t queue     = kAwdlRingQueue;
    uint32_t amsdu     = 1u; // frames in one A-MSDU on the ring
    uint32_t offAmsdu  = 1u; // the same with WMI_OFFCHAN_DATA_TX
    uint32_t offLen    = kAwdlAmsduMaxLen; // the longest A-MSDU there, kAwdlAmsduMaxLen or kAwdlAmsduLongLen
    uint32_t offSelf   = 0u; // 1: frames for WMI_OFFCHAN_DATA_TX also wait while the tablet itself is known to be away

    uint32_t fast      = kAwdlUniFastFlight;
    uint32_t sameTailTu = kAwdlSameTailTu;
    uint32_t busyMs    = AwdlRestarts::kBusyMs;
    uint32_t coldTu    = 0u; // not 0: frames for a sparse device go out in the first TUs of its slots only, see isAwake()

    // False for an unknown name or a value out of range; nothing changes then.
    bool set(const char *name, uint32_t v) {
        static constexpr struct { const char *name; uint32_t AwdlUniTune::*value; uint32_t min, max; } kItems[] = {
            { "flow", &AwdlUniTune::flow, 1u, kAwdlUniMaxUnreported }, { "total", &AwdlUniTune::total, 1u, kAwdlUniMaxUnreported },
            { "hold", &AwdlUniTune::holdMs, 0u, 500u },                { "holdmax", &AwdlUniTune::holdMaxMs, 0u, 500u },
            { "tail", &AwdlUniTune::tailTu, 0u, 32u },                 { "head", &AwdlUniTune::headTu, 0u, 32u },
            { "period", &AwdlUniTune::periodTu, 10u, 2000u },          { "slow", &AwdlUniTune::rateFails, 0u, kAwdlUniRateWindow },
            { "ring", &AwdlUniTune::ring, 1u, kAwdlUniMaxUnreported }, { "ringtotal", &AwdlUniTune::ringTotal, 1u, kAwdlUniMaxUnreported },
            { "lead", &AwdlUniTune::leadTu, 0u, 32u },                 { "back", &AwdlUniTune::backTu, 0u, 32u },
            { "ringhold", &AwdlUniTune::ringHoldMs, 0u, 500u },        { "ringoff", &AwdlUniTune::ringOffMs, 10u, kAwdlRingOffMaxMs },
            { "queue", &AwdlUniTune::queue, 8u, 192u },                { "amsdu", &AwdlUniTune::amsdu, 1u, 2u },
            { "offamsdu", &AwdlUniTune::offAmsdu, 1u, kAwdlAmsduFrames }, { "offlen", &AwdlUniTune::offLen, kAwdlAmsduMaxLen, kAwdlAmsduLongLen },
            { "offself", &AwdlUniTune::offSelf, 0u, 1u },             { "fast", &AwdlUniTune::fast, 1u, kAwdlUniInFlight },
            { "sametail", &AwdlUniTune::sameTailTu, 0u, 32u },         { "cold", &AwdlUniTune::coldTu, 0u, 64u },
            { "busy", &AwdlUniTune::busyMs, 0u, 5000u },
        };
        for (const auto &it : kItems) {
            if (strcmp(it.name, name) != 0) continue;
            if (v < it.min || v > it.max || (it.value == &AwdlUniTune::offLen && v != it.min && v != it.max)) return false;
            this->*it.value = v;
            return true;
        }
        return false;
    }
};

// Why no further frame goes out at the moment.
enum AwdlUniWait : uint8_t {
    kAwdlUniIdle = 0u, // no frame waits
    kAwdlUniAway,      // the device is on another channel
    kAwdlUniMargin,    // it is on the channel, but too close to the edge of its slot
    kAwdlUniHeld,      // pause after a failure
    kAwdlUniProbe,     // one frame is on its way after a failure, and its report decides
    kAwdlUniFlowFull,  // AwdlUniTune::flow
    kAwdlUniTotalFull, // AwdlUniTune::total, or too many frames without a report
    kAwdlUniNoRoom,    // no WMI credit, CE3 entry or DMA slot
    kAwdlUniPaused,    // scan or join
    kAwdlUniSelfAway,  // the tablet is on the station's channel, or about to go there
    kAwdlUniSwitch,    // frames on the other of the two paths have to be reported first, so that none overtakes them
    kAwdlUniWaitKinds,
};

// Measurement for the serial console: where the time goes, and when the tablet itself is away from the AWDL channel. The
// firmware does not tell the latter, but frames then fail or are reported late.
struct AwdlUniMeter {
    static constexpr uint32_t kBuckets = 8u;
    uint32_t okDelay[kBuckets] = {};   // hand-over to report: < 2, 4, 8, 16, 32, 64, 128 ms and longer
    uint32_t failDelay[kBuckets] = {};
    uint32_t gap[kBuckets] = {};       // between two reports while frames were in the air: < 1, 2, 4 .. 64 ms and longer
    uint32_t okSlot[16] = {};          // reports by the slot of the device's channel sequence
    uint32_t failSlot[16] = {};
    uint32_t okPhase[16] = {};         // reports by the sixteenth of AwdlUniTune::periodTu in our own TSF
    uint32_t failPhase[16] = {};
    uint64_t waitUs[kAwdlUniWaitKinds] = {};
    uint64_t waitSinceUs = 0u;         // 0: not waiting
    uint64_t lastReportUs = 0u;        // 0: no frame was in the air after the last report
    uint8_t  waitKind = kAwdlUniIdle;

    static uint32_t bucket(uint64_t us, uint64_t firstUs) {
        uint32_t k = 0u;
        while (k < kBuckets - 1u && us >= (firstUs << k)) ++k;
        return k;
    }

    // Adds the time since the last waitFor() to its reason.
    void waitEnd(uint64_t nowUs) {
        if (waitSinceUs != 0u && nowUs > waitSinceUs) waitUs[waitKind] += nowUs - waitSinceUs;
        waitSinceUs = 0u;
    }

    void waitFor(AwdlUniWait kind, uint64_t nowUs) {
        waitEnd(nowUs);
        waitKind = kind;
        waitSinceUs = nowUs;
    }

    void report(bool ok, uint64_t sentUs, uint64_t nowUs, int slot, uint64_t tsfUs, uint32_t periodTu, bool moreInAir) {
        (ok ? okDelay : failDelay)[bucket(nowUs > sentUs ? nowUs - sentUs : 0u, 2000u)]++;
        if (lastReportUs != 0u) gap[bucket(nowUs > lastReportUs ? nowUs - lastReportUs : 0u, 1000u)]++;
        lastReportUs = moreInAir ? nowUs : 0u;
        if (slot >= 0) (ok ? okSlot : failSlot)[slot & 0x0f]++;
        const uint64_t periodUs = static_cast<uint64_t>(periodTu) * kAwdlTuUs;
        (ok ? okPhase : failPhase)[(tsfUs % periodUs) * 16u / periodUs]++;
    }
};

// Whether one device gets its first tries at the chosen rate or at the firmware's 6 Mbit/s. A failed try costs a pause and
// several tries inside the firmware, so a rate that often fails is slower than 6 Mbit/s. Failures also come from the time the
// tablet spends on the station's channel, several at once and at any rate; the limit is above what those reach.
struct AwdlUniRate {
    uint8_t  tries = 0u;
    uint8_t  fails = 0u;
    uint32_t slowMs = 0u; // length of the last slow time; 0 after a window in which the chosen rate worked
    uint64_t slowUntilMs = 0u;

    bool slow(uint64_t nowMs) const { return nowMs < slowUntilMs; }

    // The report for a first try at the chosen rate. True when it starts a slow time.
    bool report(bool ok, uint64_t nowMs, uint32_t maxFails) {
        if (slow(nowMs)) return false; // handed over before the change
        tries++;
        if (!ok) fails++;
        const bool bad = maxFails != 0u && fails >= maxFails;
        if (!bad && tries < kAwdlUniRateWindow) return false;
        tries = fails = 0u;
        if (!bad) {
            slowMs = 0u;
            return false;
        }
        slowMs = slowMs == 0u ? kAwdlUniSlowMs : slowMs * 2u < kAwdlUniSlowMaxMs ? slowMs * 2u : kAwdlUniSlowMaxMs;
        slowUntilMs = nowMs + slowMs;
        return true;
    }
};

// Why a device does without the ring for a while.
enum AwdlRingStop : uint8_t {
    kAwdlRingFails = 0u, // several failures while both sides were on the channel
    kAwdlRingAged,       // the hardware gave a frame up because of its age, so frames had piled up
    kAwdlRingOverdue,    // no report within kAwdlRingOverdueMs
    kAwdlRingMgmt,       // the firmware refuses the interface's management frames
    kAwdlRingKickout,    // PEER_STA_KICKOUT
    kAwdlRingStops,
};

struct AwdlRingHealth {
    static constexpr uint32_t kStreak = 6u, kWindowFails = 8u; // of the last 32 reports
    static constexpr uint32_t kTrial = 8u;  // frames that have to arrive one by one after a time without the ring
    static constexpr uint32_t kTrialFails = 2u;
    static constexpr uint32_t kGood = 64u;  // delivered frames after which the next time without the ring is short again

    uint32_t history = 0u; // one bit per report, 1 for a failure
    uint32_t offMs = 0u;
    uint64_t offUntilMs = 0u;
    uint8_t  streak = 0u;
    uint8_t  trial = 0u;
    uint8_t  good = 0u;

    bool off(uint64_t nowMs) const { return nowMs < offUntilMs; }

    void stop(uint64_t nowMs, uint32_t baseMs) {
        offMs = offMs == 0u ? baseMs : offMs * 2u < kAwdlRingOffMaxMs ? offMs * 2u : kAwdlRingOffMaxMs;
        offUntilMs = nowMs + offMs;
        history = 0u;
        streak = good = 0u;
        trial = kTrial;
    }

    // True when the ring has to stop.
    bool report(bool ok) {
        history = history << 1 | (ok ? 0u : 1u);
        if (ok) {
            streak = 0u;
            if (trial) trial--;
            if (good < kGood && ++good == kGood) offMs = 0u;
            return false;
        }
        good = 0u;
        streak++;
        return streak >= (trial ? kTrialFails : kStreak) || static_cast<uint32_t>(__builtin_popcount(history)) >= kWindowFails;
    }
};

struct AwdlRingStats {
    uint32_t sent = 0u, ok = 0u, fail = 0u; // reports, each for one frame or one A-MSDU
    uint32_t lost = 0u;      // no report within kAwdlRingLostMs
    uint32_t late = 0u;      // reported after more than kAwdlRingLateMs
    uint32_t joined = 0u;    // A-MSDUs
    uint32_t stops[kAwdlRingStops] = {};
    uint32_t leaves = 0u;    // times the tablet left the channel while the queue was in use
    uint32_t leftover = 0u;  // most frames that were still on the ring then
};

// Frames that WMI_OFFCHAN_DATA_TX sends in another way than one frame at an OFDM rate: `txrate vht`, `txrate ht`,
// `txrate type`, `tune offamsdu` and AwdlAutoRate. When this does not work the queue returns to kAwdlUniOfdmMbps and single
// frames until someone changes a setting. With AwdlAutoRate only missing reports and a firmware stop have that effect;
// failures lower the rate of the one device.
enum AwdlFastStop : uint8_t {
    kAwdlFastOn = 0u,
    kAwdlFastRow,      // nothing arrived over kRow failures in a row, or reports did not come
    kAwdlFastWindow,   // AwdlUniTune::rateFails of kAwdlUniRateWindow results were failures
    kAwdlFastFirmware, // the firmware stopped shortly after such a frame
};
struct AwdlFastTx {
    static constexpr uint32_t kRow = 8u;      // several frames that fail together count once: the tablet was away
    static constexpr uint32_t kSilent = 4u;   // a report that does not come weighs as much as so many failures
    static constexpr uint32_t kCrashMs = 30000u; // the driver needs seconds to notice a stop
    uint32_t sent = 0u, ok = 0u, fail = 0u, noReport = 0u; // each for one frame or one A-MSDU
    uint32_t joined[kAwdlAmsduFrames + 1u] = {};           // A-MSDUs by the number of frames
    uint32_t noCaps = 0u;                                  // frames that went alone because of what the device announces
    uint8_t  row = 0u;
    uint8_t  tries = 0u, fails = 0u; // in the present window
    AwdlFastStop stop = kAwdlFastOn;
    bool     tell = false; // the driver has not printed the stop yet
    uint64_t failMs = 0u;
    uint64_t sentMs = 0u;

    // The result for a frame handed over at `atMs`. Other than kAwdlFastOn when this way of sending does not work. Frames
    // that were out when another one failed are not looked at: they fail together when the tablet leaves the channel.
    AwdlFastStop report(bool good, uint64_t atMs, uint64_t nowMs, uint32_t maxFails, uint32_t weight = 1u) {
        if (good) {
            row = 0u;
        } else {
            if (failMs != 0u && atMs <= failMs) return kAwdlFastOn;
            failMs = nowMs;
            row = static_cast<uint8_t>(row + weight);
            fails++;
            if (row >= kRow) return kAwdlFastRow;
        }
        if (maxFails != 0u && fails >= maxFails) return kAwdlFastWindow;
        if (++tries >= kAwdlUniRateWindow) tries = fails = 0u;
        return kAwdlFastOn;
    }

    void again() {
        stop = kAwdlFastOn;
        tell = false;
        row = tries = fails = 0u;
    }
};

// The rate for full frames to one device, from what it announces and how many arrive. Level 0 is a single frame at
// kAwdlUniOfdmMbps, as for a device without an announcement. The others are A-MSDUs with VHT, or HT without it. MCS 8 and 9
// are not used: a frame takes about as long in the firmware at MCS 7, and they need a better signal.
struct AwdlAutoRate {
    static constexpr uint32_t kTop = 4u, kStart = 2u;
    static constexpr uint32_t kWindow = 32u;   // results judged together
    static constexpr uint32_t kUpFails = 1u;   // at most so many of them failed: one level up
    static constexpr uint32_t kDownFails = 8u; // so many, or
    static constexpr uint32_t kDownRow = 4u;   // so many in a row: one level down
    static constexpr uint32_t kWaitMs = 4000u, kWaitMaxMs = 64000u; // before the next step up; doubles with each step down
    static constexpr uint32_t kSettled = 8u;   // good windows in a row at `failLevel` or above after which that time is short again

    uint8_t  level = kStart;
    uint8_t  tries = 0u, fails = 0u, row = 0u, good = 0u;
    uint8_t  failLevel = 0u; // highest level that was given up since waitMs was last 0
    uint32_t waitMs = 0u;
    uint32_t ups = 0u, downs = 0u;
    uint64_t failMs = 0u, changedMs = 0u, upAtMs = 0u;

    // The word of offchanRateCode() for full frames to `peer` now, or 0 for level 0. `wide`: the interface has 80 MHz.
    uint32_t rate(const AwdlPeerEntry *peer, bool wide, uint64_t nowMs) {
        const uint32_t streams = most(peer);
        if (streams == 0u) return 0u;
        if (level == 0u) {
            if (nowMs < upAtMs) return 0u;
            step(1u, nowMs);
        }
        constexpr uint8_t kMcs[kTop + 1u] = { 0u, 2u, 4u, 7u, 7u };
        const bool vht = peer->hasVht && peer->vhtStreams != 0u;
        const uint32_t bw = !wide ? 20u : vht ? 80u : (peer->htCaps & 2u) != 0u ? 40u : 20u;
        return opd2515_wmi::offchanRateCode(vht ? opd2515_wmi::kOffchanVht : opd2515_wmi::kOffchanHt, kMcs[level],
                                            level == kTop && streams > 1u ? 2u : 1u, bw);
    }

    // The result for a frame handed over at `atMs`. Frames that were out when another one failed count as one failure: they
    // fail together when one side leaves the channel, at any rate.
    void report(bool ok, uint64_t atMs, uint64_t nowMs, const AwdlPeerEntry *peer) {
        if (level == 0u || (changedMs != 0u && atMs <= changedMs)) return;
        if (ok) {
            row = 0u;
        } else {
            if (failMs != 0u && atMs <= failMs) return;
            failMs = nowMs;
            row++;
            fails++;
        }
        tries++;
        if (row >= kDownRow || fails >= kDownFails) {
            waitMs = waitMs == 0u ? kWaitMs : waitMs * 2u < kWaitMaxMs ? waitMs * 2u : kWaitMaxMs;
            upAtMs = nowMs + waitMs;
            if (level > failLevel) failLevel = level;
            downs++;
            step(level - 1u, nowMs);
            return;
        }
        if (tries < kWindow) return;
        const bool fine = fails <= kUpFails;
        tries = fails = 0u;
        if (!fine) {
            good = 0u;
            return;
        }
        // Good results at a lower level say nothing about the one that failed.
        if (level >= failLevel && good < kSettled && ++good == kSettled) {
            waitMs = 0u;
            failLevel = 0u;
        }
        if (level < (most(peer) > 1u ? kTop : kTop - 1u) && nowMs >= upAtMs) {
            ups++;
            step(level + 1u, nowMs);
        }
    }

private:
    static uint32_t most(const AwdlPeerEntry *peer) {
        if (!peer) return 0u;
        return peer->hasVht && peer->vhtStreams != 0u ? peer->vhtStreams : peer->hasHt ? peer->htStreams : 0u;
    }

    void step(uint32_t to, uint64_t nowMs) {
        level = static_cast<uint8_t>(to);
        changedMs = nowMs;
        tries = fails = row = good = 0u;
    }
};

struct AwdlUniStats {
    uint32_t queued = 0u;
    uint32_t delivered = 0u;
    uint32_t retries = 0u;     // frames put back after a failure
    uint32_t dropTimeout = 0u; // not delivered before the deadline
    uint32_t dropRetries = 0u; // failed kAwdlUniRetries + 1 times
    uint32_t dropFull = 0u;
    uint32_t slowed = 0u;      // times a device was put on 6 Mbit/s, see AwdlUniRate
    uint32_t noReport = 0u;    // handed to the firmware without a report; not sent again, since it may have arrived
    uint32_t dead = 0u;        // times neither path reached a device, see takeDead()
};

// Length of an A-MSDU with its 802.11 header after a frame of `len` bytes from encapEthToAwdlRaw80211() is added to `at`
// bytes, 0 for the first one. All subframes but the last are padded to a multiple of 4.
inline uint32_t awdlAmsduEnd(uint32_t at, uint32_t len) {
    const uint32_t body = at > kAwdl80211QosHdr ? (at - kAwdl80211QosHdr + 3u) & ~3u : 0u;
    return body + 14u + len; // `len` includes the one 802.11 header that stays
}

// Adds the frame to the A-MSDU in `out`, which has room for it. The first one brings the 802.11 header, and each one DA, SA,
// length and what follows its own header. Returns the new length.
inline uint32_t awdlAmsduAdd(uint8_t *out, uint32_t at, const uint8_t *frame, uint32_t len) {
    if (at == 0u) {
        memcpy(out, frame, kAwdl80211QosHdr);
        out[24] |= 0x80u; // QoS control: A-MSDU present
        at = kAwdl80211QosHdr;
    }
    const uint32_t end = awdlAmsduEnd(at, len), body = len - kAwdl80211QosHdr;
    uint8_t *to = out + end - body - 14u;
    memset(out + at, 0, static_cast<size_t>(to - (out + at)));
    memcpy(to, frame + 4u, 12u); // DA, SA
    to[12] = static_cast<uint8_t>(body >> 8);
    to[13] = static_cast<uint8_t>(body);
    memcpy(to + 14u, frame + kAwdl80211QosHdr, body);
    return end;
}

// Time the firmware needs at least for `frames` frames in an A-MSDU at `rate`, a word of offchanRateCode(). Not less than for a
// single frame at kAwdlUniOfdmMbps: most of the time does not depend on the rate.
inline uint32_t awdlUniFrameUs(uint32_t rate, uint32_t frames) {
    const uint32_t us = 200u + frames * 12500u / opd2515_wmi::offchanRateMbps(rate), least = 200u + 12500u / kAwdlUniOfdmMbps;
    return (rate <= 0xffu && frames < 2u) || us > least ? us : least;
}

// TUs before a device leaves in which no further frame is handed over: the firmware needs `airUs` for all it has then, and
// `marginTu` remain for the error of the phase.
inline uint32_t awdlUniTailTu(uint32_t airUs, uint32_t marginTu) { return marginTu + (airUs + kAwdlTuUs - 1u) / kAwdlTuUs; }

struct AwdlUniQueue {
    enum State : uint8_t { kFree = 0u, kQueued, kSending, kSent, kSilent }; // kSilent: sent, overdue report
    struct Entry {
        uint8_t *frame = nullptr;
        uint64_t enqMs = 0u;
        uint64_t sentMs = 0u;
        uint64_t sentUs = 0u; // for AwdlUniMeter
        uint32_t order = 0u;
        uint32_t descId = 0u;
        uint16_t len = 0u;
        uint8_t  flow = 0u;
        uint8_t  sends = 0u;     // with WMI_OFFCHAN_DATA_TX
        uint8_t  ringSends = 0u;
        uint8_t  ahead = 0u;     // frames on the ring before this one
        uint8_t  state = kFree;
        bool     ring = false;   // the last try was on the ring
        bool     grace = false;  // kAwdlUniGraceMs
        bool     rated = false; // the last try went out at the chosen rate
        bool     fast = false;  // the last try counts for AwdlFastTx
        bool     fastAir = false; // part of fastInFlight
        bool     mate = false;  // follows another frame in an A-MSDU of WMI_OFFCHAN_DATA_TX and is not counted as in flight
    };
    struct Flow {
        uint8_t  dst[6] = {};
        uint8_t  failStreak = 0u;
        uint16_t frames = 0u;
        uint16_t inFlight = 0u;
        uint64_t usedMs = 0u; // when a frame was last added
        uint64_t failMs = 0u;
        uint64_t holdUntilMs = 0u;
        AwdlUniRate rate = {};
        AwdlAutoRate fit = {};
        AwdlRingHealth health = {};
        bool     ring = false; // path of the frames in flight
        bool     ringPeer = false; // the ring could reach the device when pick() last looked
        uint8_t  offFails = 0u;    // failures with WMI_OFFCHAN_DATA_TX since a frame last arrived
        bool     cold = false;     // AwdlUniTune::coldTu applied when pick() last looked
        uint32_t deadGapMs = 0u;
        uint64_t deadAtMs = 0u;    // not reported by takeDead() before this time
    };

    Entry        entries[kAwdlUniCap] = {};
    Flow         flows[kAwdlMaxPeers] = {};
    uint32_t     count = 0u;
    uint32_t     inFlight = 0u;
    uint32_t     silent = 0u;
    uint32_t     mates = 0u;
    uint32_t     nextOrder = 0u;
    AwdlUniStats stats = {};
    AwdlUniTune  tune = {};
    AwdlUniMeter meter = {};
    AwdlFastTx   fastTx = {};
    bool         autoOn = false;   // AwdlAutoRate chooses for full frames; `tune off*` does not count then
    bool         wide = false;     // the interface has 80 MHz, for AwdlAutoRate
    uint32_t     fastInFlight = 0u; // part of inFlight: those that count for AwdlFastTx
    uint32_t     fastFrameUs = kAwdlFastFrameUs; // time the firmware needs for each of them
    uint64_t     arrivedMs = 0u;   // when a device last acknowledged a frame
    uint64_t     offReportUs = 0u; // last report for WMI_OFFCHAN_DATA_TX
    uint32_t     looked = 0u;      // the entry pick() asks ready() about
    bool         ringOn = false;   // the ring may be used
    bool         sick = false;     // the firmware refuses management frames; it refuses these frames then too
    uint32_t     ringInFlight = 0u; // part of inFlight
    uint32_t     ringFrameUs = kAwdlRingFrameUs;
    bool         wasInside = false;
    AwdlSelfAway  away = {};
    AwdlRingStats ringStats = {};
    AwdlUniWait  blocked = kAwdlUniIdle; // what held the oldest waiting frame when pick() last returned -1

    // The flow of `dst`, else one that was never used, else the one without frames that is unused for longest: a flow holds what
    // was learned about its device. kAwdlMaxPeers when all have frames.
    uint32_t flowFor(const uint8_t dst[6]) const {
        constexpr uint8_t kNone[6] = {};
        uint32_t best = kAwdlMaxPeers;
        bool fresh = false;
        for (uint32_t i = 0u; i < kAwdlMaxPeers; ++i) {
            const Flow &f = flows[i];
            if (memcmp(f.dst, dst, 6u) == 0) return i;
            if (fresh || f.frames != 0u) continue;
            fresh = memcmp(f.dst, kNone, 6u) == 0;
            if (fresh || best == kAwdlMaxPeers || f.usedMs < flows[best].usedMs) best = i;
        }
        return best;
    }

    // Takes ownership of `frame` when it returns true.
    bool add(const uint8_t dst[6], uint8_t *frame, uint16_t len, uint64_t nowMs) {
        const uint32_t fi = flowFor(dst);
        uint32_t ei = 0u;
        while (ei < kAwdlUniCap && entries[ei].state != kFree) ++ei;
        if (fi == kAwdlMaxPeers || ei == kAwdlUniCap || flows[fi].frames >= flowCap(flows[fi], dst, nowMs)) {
            stats.dropFull++;
            return false;
        }
        Flow &f = flows[fi];
        if (memcmp(f.dst, dst, 6u) != 0) {
            f = Flow{};
            memcpy(f.dst, dst, 6u);
        }
        f.usedMs = nowMs;
        Entry &e = entries[ei];
        e = Entry{};
        e.frame = frame;
        e.len   = len;
        e.enqMs = nowMs;
        e.order = nextOrder++;
        e.flow  = static_cast<uint8_t>(fi);
        // The ring can stop while many frames are in front of this one, and the other path is slower.
        e.grace = f.cold || (ringOn && (sick || f.frames >= kAwdlUniFlowCap));
        e.state = kQueued;
        f.frames++;
        count++;
        stats.queued++;
        return true;
    }

    // Frames `f` may hold for `dst`: more than kAwdlUniFlowCap only while the ring is fast enough for them.
    uint32_t flowCap(const Flow &f, const uint8_t dst[6], uint64_t nowMs) const {
        const bool fast = ringOn && !sick && away.known && f.ringPeer && f.health.trial == 0u && !f.health.off(nowMs) &&
                          memcmp(f.dst, dst, 6u) == 0;
        return fast || (ringOn && tune.queue < kAwdlUniFlowCap) ? tune.queue : kAwdlUniFlowCap;
    }

    // True while a frame for `dst` waits to be sent, so that a later one does not take another path ahead of it.
    bool waiting(const uint8_t dst[6]) const {
        for (uint32_t i = 0u; i < kAwdlUniCap && count != 0u; ++i) {
            const Entry &e = entries[i];
            if ((e.state == kQueued || e.state == kSending) && memcmp(flows[e.flow].dst, dst, 6u) == 0) return true;
        }
        return false;
    }

    // Rate of a first try to `dst`: `rate`, a word of offchanRateCode(), or 0 for the firmware's 6 Mbit/s.
    uint32_t firstRate(const uint8_t dst[6], uint32_t rate, uint64_t nowMs) const {
        if (fastTx.stop != kAwdlFastOn && rate > 0xffu) {
            rate = opd2515_wmi::offchanRateFormat(rate) == opd2515_wmi::kOffchanOfdm ? rate & 0xffu : kAwdlUniOfdmMbps;
        }
        for (const Flow &f : flows) {
            if (memcmp(f.dst, dst, 6u) == 0) return f.rate.slow(nowMs) ? 0u : rate;
        }
        return rate;
    }

    // Most frames in one A-MSDU of WMI_OFFCHAN_DATA_TX.
    uint32_t offFrames() const { return fastTx.stop == kAwdlFastOn ? tune.offAmsdu : 1u; }

    // How a frame goes out with WMI_OFFCHAN_DATA_TX.
    struct Plan {
        uint32_t rate;   // a word of offchanRateCode(), 0 for the firmware's choice
        uint32_t frames; // most frames in the A-MSDU
        uint32_t maxLen; // and its length
        bool     fast;   // AwdlAutoRate chose it
        bool     fit;    // the device gets full frames that way at the moment, this one or others
    };

    // The plan for the first try of `e` to `peer`. Short frames, such as TCP acknowledgments, stay at the `chosen` rate, and
    // a device with few chances to hear them gets all at the firmware's 6 Mbit/s.
    Plan plan(const Entry &e, const AwdlPeerEntry *peer, uint32_t chosen, uint64_t nowMs) {
        Flow &f = flows[e.flow];
        if (f.cold) return { 0u, 1u, kAwdlAmsduMaxLen, false, false };
        const uint32_t rate = firstRate(f.dst, chosen, nowMs);
        if (!autoOn) return { rate, offFrames(), tune.offLen, false, false };
        const uint32_t best = fastTx.stop == kAwdlFastOn && rate != 0u ? f.fit.rate(peer, wide, nowMs) : 0u;
        if (best == 0u || !joinable(e)) return { rate, 1u, kAwdlAmsduMaxLen, false, best != 0u };
        return { best, kAwdlAmsduFrames, kAwdlAmsduLongLen, true, true };
    }

    // Time until the firmware has sent what it already has, and one more frame as in `p`.
    uint32_t airUs(const Plan &p) const {
        const bool fast = p.rate > 0xffu || p.frames > 1u;
        const uint32_t oneUs = awdlUniFrameUs(p.rate <= 0xffu ? p.rate : kAwdlUniOfdmMbps, 1u);
        const uint32_t planUs = awdlUniFrameUs(p.rate, p.frames), fastUs = fast && planUs > fastFrameUs ? planUs : fastFrameUs;
        return fastInFlight * fastUs + (inFlight - fastInFlight) * oneUs + (fast ? fastUs : oneUs);
    }

    // Frames for a cold device wait for more than one channel sequence.
    void setCold(uint32_t flow, bool cold) {
        if (cold && !flows[flow].cold) {
            for (Entry &e : entries) e.grace = e.grace || (e.state != kFree && e.flow == flow);
        }
        flows[flow].cold = cold;
    }

    // Back to single frames at an OFDM rate.
    void fastStop(AwdlFastStop why) {
        if (fastTx.stop != kAwdlFastOn || why == kAwdlFastOn) return;
        fastTx.stop = why;
        fastTx.tell = true;
    }

    // The firmware stopped. A frame it could not handle would stop it again after the restart.
    void firmwareStopped(uint64_t nowMs) {
        if (fastTx.sentMs != 0u && nowMs < fastTx.sentMs + AwdlFastTx::kCrashMs) fastStop(kAwdlFastFirmware);
    }

    template <typename Ready>
    int pick(uint64_t nowMs, Ready ready) {
        return pick(nowMs, [&](const uint8_t *dst, bool) { return ready(dst); }, [](const uint8_t *) { return false; });
    }

    // Index of the frame to send now, or -1; entries[index].ring is its path. `ready(dst, ring)` tells whether the device can
    // hear it, `ringPeer(dst)` whether the ring can reach the device. sent(), unpick() or finish() has to follow. After a
    // failure a device is left alone for a moment and then tried with one frame at a time until one arrives. For
    // WMI_OFFCHAN_DATA_TX that also covers the time the tablet spends on the station's channel: only one frame spends its
    // retries there.
    template <typename Ready, typename RingPeer>
    int pick(uint64_t nowMs, Ready ready, RingPeer ringPeer) {
        blocked = kAwdlUniIdle;
        if (count == 0u) return -1;
        int head[kAwdlMaxPeers];
        for (uint32_t i = 0u; i < kAwdlMaxPeers; ++i) head[i] = -1;
        for (uint32_t i = 0u; i < kAwdlUniCap; ++i) {
            Entry &e = entries[i];
            if (e.state == kSent && e.ring) {
                if (nowMs >= e.sentMs + kAwdlRingOverdueMs) ringOverdue(e, nowMs);
            } else if (e.state == kSent && nowMs >= e.sentMs + kAwdlUniSilentMs) {
                if (!e.mate) {
                    landed(e);
                    silent++;
                }
                e.state = kSilent;
            }
            if (e.state != kQueued) continue;
            int &h = head[e.flow];
            if (h < 0 || older(e, entries[h])) h = static_cast<int>(i);
        }
        const bool full = inFlight + silent >= kAwdlUniMaxUnreported;
        int best = -1, first = -1;
        for (uint32_t i = 0u; i < kAwdlMaxPeers; ++i) {
            Flow &f = flows[i];
            if (head[i] < 0) continue;
            Entry &e = entries[head[i]];
            f.ringPeer = ringOn && ringPeer(f.dst);
            const bool ring = f.ringPeer && !sick && away.known && !f.health.off(nowMs) && e.ringSends < kAwdlRingTries;
            const bool single = f.failStreak != 0u || (ring && f.health.trial != 0u);
            AwdlUniWait why = kAwdlUniAway;
            if (full || (ring ? ringInFlight >= tune.ringTotal : inFlight - ringInFlight >= tune.total)) why = kAwdlUniTotalFull;
            else if (nowMs < f.holdUntilMs) why = kAwdlUniHeld;
            else if (f.inFlight != 0u && f.ring != ring) why = kAwdlUniSwitch;
            else if (f.inFlight >= (single ? 1u : ring ? tune.ring : tune.flow)) why = single ? kAwdlUniProbe : kAwdlUniFlowFull;
            else if (autoOn && !ring && fastInFlight >= tune.fast && joinable(e)) why = kAwdlUniFlowFull;
            else if (best >= 0 && older(entries[best], e)) continue;
            else if (looked = static_cast<uint32_t>(head[i]), ready(f.dst, ring)) {
                best = head[i];
                e.ring = ring;
                continue;
            }
            if (first >= 0 && older(entries[first], e)) continue;
            first = head[i];
            blocked = why;
        }
        if (best >= 0) take(entries[best]);
        return best;
    }

    // A frame to join the picked frame `idx` in an A-MSDU, or -1: the next one for the same device, if neither is short nor was
    // sent before. It is picked like `idx`.
    int pickMate(int idx) {
        const Entry &e = entries[idx];
        const Flow &f = flows[e.flow];
        if (tune.amsdu < 2u || !e.ring || !joinable(e) || f.failStreak != 0u || f.health.trial != 0u || f.inFlight >= tune.ring ||
            ringInFlight >= tune.ringTotal || inFlight + silent >= kAwdlUniMaxUnreported) return -1;
        int next = -1;
        for (uint32_t i = 0u; i < kAwdlUniCap; ++i) {
            if (entries[i].state != kQueued || entries[i].flow != e.flow) continue;
            if (next < 0 || older(entries[i], entries[next])) next = static_cast<int>(i);
        }
        if (next < 0 || !joinable(entries[next])) return -1;
        entries[next].ring = true;
        take(entries[next]);
        return next;
    }

    // Frames to follow the picked frame `idx` in an A-MSDU of WMI_OFFCHAN_DATA_TX: the next ones for the same device, as long
    // as none is short or was sent before and the A-MSDU has at most `most` frames and `maxLen` bytes. They are picked like
    // `idx`.
    uint32_t pickMates(int idx, uint32_t most, uint32_t maxLen, int out[kAwdlAmsduFrames - 1u]) {
        const Entry &e = entries[idx];
        if (most < 2u || e.ring || !joinable(e) || flows[e.flow].failStreak != 0u) return 0u;
        uint32_t n = 0u, len = awdlAmsduEnd(0u, e.len);
        while (n + 1u < most) {
            int next = -1;
            for (uint32_t i = 0u; i < kAwdlUniCap; ++i) {
                if (entries[i].state != kQueued || entries[i].flow != e.flow) continue;
                if (next < 0 || older(entries[i], entries[next])) next = static_cast<int>(i);
            }
            if (next < 0 || !joinable(entries[next])) break;
            Entry &m = entries[next];
            len = awdlAmsduEnd(len, m.len);
            if (len > kAwdl80211QosHdr + maxLen) {
                if (maxLen == 0u) fastTx.noCaps++;
                break;
            }
            m.ring = false;
            m.mate = true;
            mates++;
            m.state = kSending;
            out[n++] = next;
        }
        return n;
    }

    // The frame was handed to the firmware, `rated` at the chosen rate. Does nothing when the queue was cleared in between.
    void sent(int idx, uint32_t descId, uint64_t nowMs, uint64_t nowUs = 0u, bool rated = false) {
        Entry &e = entries[idx];
        if (e.state != kSending) return;
        e.state  = kSent;
        e.descId = descId;
        e.sentMs = nowMs;
        e.sentUs = nowUs;
        e.rated  = rated;
        e.fast   = false;
        if (e.ring) e.ringSends++;
        else e.sends++;
    }

    // The frame handed over last, `idx` with `extra` more in an A-MSDU, counts for AwdlFastTx. Follows sent().
    void sentFast(int idx, uint32_t extra, uint64_t nowMs) {
        fastTx.sent++;
        fastTx.sentMs = nowMs;
        if (extra != 0u) fastTx.joined[extra + 1u]++;
        if (entries[idx].state != kSent) return;
        entries[idx].fast = entries[idx].fastAir = true;
        fastInFlight++;
    }

    // The report for the ring frames with `descId`: one frame, or two in an A-MSDU. `aged`: the hardware gave them up because of
    // their age. Returns the number of buffers to free in `out`.
    uint32_t ringReport(uint32_t descId, bool ok, bool aged, const AwdlEngineState &st, uint64_t nowMs, uint64_t nowUs,
                        uint64_t tsfUs, uint8_t *out[2]) {
        const auto match = [&](const Entry &e) { return e.state == kSent && e.ring && e.descId == descId; };
        const Entry *last = nullptr;
        for (const Entry &e : entries) {
            if (match(e) && (!last || e.ahead > last->ahead)) last = &e;
        }
        if (!last) return 0u;
        ringMeasure(*last, ok, st, nowUs, tsfUs);
        Flow &f = flows[last->flow];
        if (!f.health.off(nowMs)) { // reports of frames handed over before a stop say nothing new
            const bool bad = f.health.report(ok);
            if (aged) ringStop(f, kAwdlRingAged, nowMs);
            else if (bad) ringStop(f, kAwdlRingFails, nowMs);
        }
        uint32_t n = 0u;
        for (Entry &e : entries) {
            if (!match(e)) continue;
            uint8_t *done = finishTry(e, ok, nowMs);
            if (done && n < 2u) out[n++] = done;
        }
        return n;
    }

    // The ring does not work for `dst`, or for any device when it is null.
    void ringStopFor(const uint8_t *dst, AwdlRingStop why, uint64_t nowMs) {
        for (Flow &f : flows) {
            if (f.frames == 0u || f.health.off(nowMs) || (dst && memcmp(f.dst, dst, 6u) != 0)) continue;
            ringStop(f, why, nowMs);
        }
    }

    // Whether the firmware refuses the interface's management frames.
    void setSick(bool now, uint64_t nowMs) {
        if (now && !sick) {
            if (ringOn) ringStopFor(nullptr, kAwdlRingMgmt, nowMs);
            for (Entry &e : entries) e.grace = e.grace || (ringOn && e.state != kFree);
        }
        sick = now;
    }

    // The interface was restarted: reports of the frames handed over before do not come any more, and it is not known whether
    // they arrived. They go out again, in their order. All peers are new; see rebuilt().
    void resendSent() {
        for (Entry &e : entries) {
            if (e.state >= kSent) backToQueue(e);
        }
        for (const Flow &f : flows) {
            if (f.frames != 0u) rebuilt(f.dst);
        }
    }

    // A device that neither path reaches although it is heard: the firmware refuses it without having reported a kickout. The
    // driver rebuilds its peer then.
    bool takeDead(const AwdlEngineState &st, uint64_t nowMs, uint8_t mac[6]) {
        for (Flow &f : flows) {
            if (f.frames == 0u || f.health.trial == 0u || f.offFails < kAwdlDeadFails || nowMs < f.deadAtMs) continue;
            bool heard = false;
            for (const AwdlPeerEntry &p : st.peers) {
                heard = heard || (p.inUse && memcmp(p.mac, f.dst, 6u) == 0 && nowMs < p.lastSeenMs + kAwdlDeadHeardMs);
            }
            if (!heard) continue;
            f.deadGapMs = f.deadGapMs == 0u ? kAwdlDeadGapMs : f.deadGapMs * 2u < kAwdlDeadGapMaxMs ? f.deadGapMs * 2u : kAwdlDeadGapMaxMs;
            f.deadAtMs = nowMs + f.deadGapMs;
            f.offFails = 0u;
            stats.dead++;
            memcpy(mac, f.dst, 6u);
            return true;
        }
        return false;
    }

    // The peer of `dst` was rebuilt. Failures before that say nothing about a frame, so all tries are open to it again.
    void rebuilt(const uint8_t dst[6]) {
        for (Entry &e : entries) {
            if (e.state == kFree || memcmp(flows[e.flow].dst, dst, 6u) != 0) continue;
            e.grace = true;
            if (e.state == kQueued) e.sends = e.ringSends = 0u;
            flows[e.flow].holdUntilMs = 0u;
            flows[e.flow].offFails = 0u;
        }
    }

    // Notes how much is left on the ring when the tablet leaves the channel.
    void watchLeave(uint64_t tsfUs) {
        const bool in = away.inside(tsfUs);
        if (in && !wasInside) {
            ringStats.leaves++;
            if (ringInFlight > ringStats.leftover) ringStats.leftover = ringInFlight;
        }
        wasInside = in;
    }

    // TUs before a departure from which on nothing more goes on the ring: what is there already has to be sent by then.
    uint32_t ringLeadTu() const { return tune.leadTu + ((ringInFlight + tune.amsdu) * ringFrameUs + kAwdlTuUs - 1u) / kAwdlTuUs; }

    // The frame could not be handed over; it keeps its place and its retries.
    void unpick(int idx) {
        if (entries[idx].state == kSending) backToQueue(entries[idx]);
    }

    // The frame went out on a path without a report. Returns the buffer to free, or nullptr.
    uint8_t *finish(int idx) {
        return entries[idx].state == kSending ? release(entries[idx]) : nullptr;
    }

    // The firmware's report for `descId`, one frame or all of an A-MSDU: measurement first, since complete() forgets the
    // frame. Returns the number of buffers to free in `out`; frames that stay or are not known are not among them.
    uint32_t report(uint32_t descId, bool ok, const AwdlEngineState &st, uint64_t nowMs, uint64_t nowUs, uint64_t tsfUs,
                    uint8_t *out[kAwdlAmsduFrames]) {
        measure(descId, ok, st, nowUs, tsfUs);
        if (const Entry *e = findFast(descId); autoOn && e) {
            Flow &f = flows[e->flow];
            f.fit.report(ok, e->sentMs, nowMs, st.findPeer(f.dst));
        }
        uint32_t n = 0u;
        for (uint32_t k = 0u; k < kAwdlAmsduFrames && find(descId); ++k) {
            uint8_t *done = complete(descId, ok, nowMs);
            if (done) out[n++] = done;
        }
        return n;
    }

    // Enters the firmware's report for `descId` into the measurement.
    void measure(uint32_t descId, bool ok, const AwdlEngineState &st, uint64_t nowUs, uint64_t tsfUs) {
        const Entry *e = find(descId);
        if (!e) return;
        meter.report(ok, e->sentUs, nowUs, st.slotOf(flows[e->flow].dst, tsfUs), tsfUs, tune.periodTu,
                     inFlight > (e->state == kSent ? 1u : 0u));
        // The firmware began with this frame when it had it and was done with the one before.
        const uint64_t fromUs = e->sentUs > offReportUs ? e->sentUs : offReportUs;
        offReportUs = nowUs;
        if (!ok || !findFast(descId) || nowUs < fromUs) return; // a failure includes the firmware's own tries
        const uint32_t us = nowUs - fromUs < kAwdlFastFrameMaxUs ? static_cast<uint32_t>(nowUs - fromUs) : kAwdlFastFrameMaxUs;
        fastFrameUs = (fastFrameUs * 15u + us + 8u) / 16u;
    }

    // Acts on the firmware's report for one frame with `descId`. Returns the buffer to free, or nullptr.
    uint8_t *complete(uint32_t descId, bool ok, uint64_t nowMs) {
        Entry *e = find(descId);
        return e ? finishTry(*e, ok, nowMs) : nullptr;
    }

    // Removes one frame that is past its deadline or has no report. Call until it returns nullptr.
    uint8_t *expire(uint64_t nowMs) {
        for (uint32_t i = 0u; i < kAwdlUniCap && count != 0u; ++i) {
            Entry &e = entries[i];
            if (e.state == kQueued && tooOld(e, nowMs)) {
                stats.dropTimeout++;
                return release(e);
            }
            if (e.state >= kSent && nowMs >= e.sentMs + kAwdlUniReportMs) {
                stats.noReport++;
                if (e.fast) {
                    fastTx.noReport++;
                    fastStop(fastTx.report(false, e.sentMs, nowMs, tune.rateFails, AwdlFastTx::kSilent));
                }
                return release(e);
            }
        }
        return nullptr;
    }

    // Removes one frame whose report cannot come any more because the interface went down. Call until it returns nullptr.
    uint8_t *abandonSent() {
        for (uint32_t i = 0u; i < kAwdlUniCap && inFlight + silent + mates != 0u; ++i) {
            if (entries[i].state < kSent) continue;
            stats.noReport++;
            return release(entries[i]);
        }
        return nullptr;
    }

    // Removes one waiting frame whose 802.11 source is not `src`. No device answers to an address the interface has given up,
    // so such a frame can only fail and hold up those behind it. Call until it returns nullptr.
    uint8_t *takeOtherSource(const uint8_t src[6]) {
        for (uint32_t i = 0u; i < kAwdlUniCap && count != 0u; ++i) {
            if (entries[i].state == kQueued && memcmp(entries[i].frame + 10u, src, 6u) != 0) return release(entries[i]);
        }
        return nullptr;
    }

    // Removes one frame in any state. Call until it returns nullptr.
    uint8_t *takeAny() {
        for (uint32_t i = 0u; i < kAwdlUniCap && count != 0u; ++i) {
            if (entries[i].state != kFree) return release(entries[i]);
        }
        return nullptr;
    }

private:
    static bool older(const Entry &a, const Entry &b) { return static_cast<int32_t>(a.order - b.order) < 0; }
    static uint64_t age(const Entry &e, uint64_t nowMs) { return nowMs > e.enqMs ? nowMs - e.enqMs : 0u; }

    static bool tooOld(const Entry &e, uint64_t nowMs) {
        return age(e, nowMs) >= kAwdlUniDeadlineMs + (e.grace ? kAwdlUniGraceMs : 0u);
    }
    Entry *find(uint32_t descId) {
        for (Entry &e : entries) {
            if (e.state >= kSent && e.descId == descId) return &e;
        }
        return nullptr;
    }
    // The frame that stands for a frame or an A-MSDU that counts for AwdlFastTx.
    const Entry *findFast(uint32_t descId) const {
        for (const Entry &e : entries) {
            if (e.state >= kSent && e.fast && e.descId == descId) return &e;
        }
        return nullptr;
    }
    static bool joinable(const Entry &e) { return e.len >= kAwdlAmsduMinLen && e.sends == 0u && e.ringSends == 0u; }

    void take(Entry &e) {
        e.state = kSending;
        flows[e.flow].ring = e.ring;
        flows[e.flow].inFlight++;
        inFlight++;
        if (!e.ring) return;
        e.ahead = static_cast<uint8_t>(ringInFlight);
        ringInFlight++;
    }

    // Acts on the result of a try. Returns the buffer to free, or nullptr when the frame goes back to the queue.
    uint8_t *finishTry(Entry &e, bool ok, uint64_t nowMs) {
        Flow &f = flows[e.flow];
        if (e.fast) {
            (ok ? fastTx.ok : fastTx.fail)++;
            if (!autoOn) fastStop(fastTx.report(ok, e.sentMs, nowMs, tune.rateFails));
            else if (ok) fastTx.row = fastTx.tries = fastTx.fails = 0u; // only missing reports count, see expire()
        } else if (!e.ring && e.rated && f.rate.report(ok, nowMs, tune.rateFails)) {
            stats.slowed++;
        }
        if (ok) {
            f.failStreak  = 0u;
            f.holdUntilMs = 0u;
            f.offFails    = 0u;
            f.deadGapMs   = 0u;
            arrivedMs     = nowMs;
            stats.delivered++;
            return release(e);
        }
        // Frames handed over before the last failure was known say nothing new.
        if (f.failStreak == 0u || e.sentMs > f.failMs) {
            f.failMs      = nowMs;
            const uint32_t maxMs = e.ring ? kAwdlRingHoldMaxMs : tune.holdMaxMs;
            const uint32_t holdMs = (e.ring ? tune.ringHoldMs : tune.holdMs) << (f.failStreak < 8u ? f.failStreak : 8u);
            f.holdUntilMs = nowMs + (holdMs < maxMs ? holdMs : maxMs);
            if (f.failStreak < 255u) f.failStreak++;
            if (ringOn && !sick && !e.ring) {
                if (f.offFails < 255u) f.offFails++;
                // With few frames the ring alone takes long to show that nothing arrives any more.
                if (f.failStreak >= kAwdlRingBothFails && f.health.trial == 0u) ringStop(f, kAwdlRingFails, nowMs);
            }
        }
        if (tooOld(e, nowMs)) {
            stats.dropTimeout++;
            return release(e);
        }
        // Until the ring works again the firmware may refuse all frames, which says nothing about this one. The deadline holds,
        // and the next try is still a later one, with the firmware's own rate.
        if (ringOn && !e.ring && e.sends > 1u && (sick || f.health.trial != 0u)) e.sends--;
        if (e.sends > kAwdlUniRetries) {
            stats.dropRetries++;
            return release(e);
        }
        stats.retries++;
        backToQueue(e);
        return nullptr;
    }

    void ringStop(Flow &f, AwdlRingStop why, uint64_t nowMs) {
        f.health.stop(nowMs, tune.ringOffMs);
        ringStats.stops[why]++;
        for (Entry &e : entries) e.grace = e.grace || (e.state != kFree && &flows[e.flow] == &f);
    }

    void ringOverdue(Entry &e, uint64_t nowMs) {
        Flow &f = flows[e.flow];
        if (!f.health.off(nowMs)) ringStop(f, kAwdlRingOverdue, nowMs);
        if (nowMs < e.sentMs + kAwdlRingLostMs) return;
        ringStats.lost++;
        e.grace = true;
        backToQueue(e);
    }

    void ringMeasure(const Entry &e, bool ok, const AwdlEngineState &st, uint64_t nowUs, uint64_t tsfUs) {
        (ok ? ringStats.ok : ringStats.fail)++;
        meter.report(ok, e.sentUs, nowUs, st.slotOf(flows[e.flow].dst, tsfUs), tsfUs, tune.periodTu, inFlight > 1u);
        const uint64_t tookUs = nowUs > e.sentUs ? nowUs - e.sentUs : 0u;
        if (tookUs > kAwdlRingLateMs * 1000u) {
            ringStats.late++;
            away.away(tsfUs - tookUs); // it left right after the hand-over, unless that was far from the window
            return;
        }
        if (!ok) return; // includes the tries inside the hardware
        uint32_t us = static_cast<uint32_t>(tookUs) / (e.ahead + 1u);
        us = us < kAwdlRingFrameMinUs ? kAwdlRingFrameMinUs : us > kAwdlRingFrameMaxUs ? kAwdlRingFrameMaxUs : us;
        ringFrameUs = (ringFrameUs * 7u + us + 4u) / 8u;
    }

    void landed(Entry &e) {
        if (e.mate) {
            e.mate = false;
            mates--;
            return;
        }
        if (e.state == kSilent) silent--;
        if (e.state != kSending && e.state != kSent) return;
        flows[e.flow].inFlight--;
        inFlight--;
        if (e.fastAir) fastInFlight--;
        e.fastAir = false;
        if (e.ring) ringInFlight--;
    }

    void backToQueue(Entry &e) {
        landed(e);
        e.state = kQueued;
    }

    uint8_t *release(Entry &e) {
        landed(e);
        uint8_t *frame = e.frame;
        flows[e.flow].frames--;
        count--;
        e = Entry{};
        return frame;
    }
};

// The longest A-MSDU `peer` takes at `rate`, a word of offchanRateCode(): what it announces for the format, at most `most`,
// and what fits in one frame: by its length field with an OFDM rate, by its air time with HT and VHT. 0 without an announcement.
inline uint32_t awdlAmsduLimit(const AwdlPeerEntry *peer, uint32_t rate, uint32_t most) {
    if (!peer) return 0u;
    const uint32_t format = opd2515_wmi::offchanRateFormat(rate);
    const bool ht = peer->hasHt && format != opd2515_wmi::kOffchanVht, vht = peer->hasVht && format != opd2515_wmi::kOffchanHt;
    if (!ht && !vht) return 0u;
    // HT capabilities bit 11, and the maximum MPDU length in VHT capabilities bits 0 and 1 (3895, 7991, 11454).
    const bool isLong = (ht && (peer->htCaps & 0x0800u) != 0u) || (vht && (peer->vhtCaps & 3u) != 0u);
    uint32_t limit = isLong ? kAwdlAmsduLongLen : kAwdlAmsduMaxLen;
    if (limit > most) limit = most;
    const uint32_t frame = format == opd2515_wmi::kOffchanOfdm ? kAwdlOfdmMaxLen : opd2515_wmi::offchanRateMbps(rate) * kAwdlHtMaxUs / 8u;
    const uint32_t fits = frame - 4u - kAwdl80211QosHdr;
    return limit > fits ? fits : limit;
}

// Joins two frames from encapEthToAwdlRaw80211() for the same device into one A-MSDU: the first frame's 802.11 header, and
// for each frame DA, SA, length and what follows its own 802.11 header. Returns the length, or 0 when it is too long.
inline uint32_t awdlJoinAmsdu(uint8_t *out, uint32_t cap, const uint8_t *a, uint32_t aLen, const uint8_t *b, uint32_t bLen) {
    if (aLen <= kAwdl80211QosHdr || bLen <= kAwdl80211QosHdr) return 0u;
    const uint32_t total = awdlAmsduEnd(awdlAmsduEnd(0u, aLen), bLen);
    if (total > kAwdl80211QosHdr + kAwdlAmsduMaxLen || total > cap) return 0u;
    return awdlAmsduAdd(out, awdlAmsduAdd(out, 0u, a, aLen), b, bLen);
}

// The interface was stopped, which ends every frame handed over. With `resend` the queue takes the reports that still come and
// sends all other frames again; without it their fate stays unknown and they are dropped. `io` has collect(), which passes on
// the reports that have come, sleepMs(), and lock(), unlock() and free() as for awdlUniPump().
constexpr uint32_t kAwdlRestartWaitMs = 100u;
template <typename Io>
void awdlUniRestarted(AwdlUniQueue &q, bool resend, Io &io) {
    for (uint32_t ms = 0u; resend && ms < kAwdlRestartWaitMs && __atomic_load_n(&q.ringInFlight, __ATOMIC_RELAXED) != 0u; ms += 5u) {
        io.collect();
        if (__atomic_load_n(&q.ringInFlight, __ATOMIC_RELAXED) != 0u) io.sleepMs(5u);
    }
    io.lock();
    if (resend) q.resendSent();
    else while (uint8_t *frame = q.abandonSent()) io.free(frame);
    io.unlock();
}

constexpr uint32_t kAwdlRingScratch = 3200u; // two full frames in an A-MSDU
constexpr uint32_t kAwdlUniScratch = kAwdl80211QosHdr + kAwdlAmsduLongLen;

// Sends the queued frames whose device is on `chan` now. `io` is the driver, or a model of it in the host test:
//   lock(), unlock()                    around every use of the queue; never held during a send
//   nowMs(), nowUs(), tsfUs()
//   room()                              whether the firmware can take one more WMI_OFFCHAN_DATA_TX
//   ringPeer(dst)                       whether the firmware has a usable peer for `dst`; called with the lock held
//   sendOffchan(frm, len, rate, &desc)  hands a frame over by WMI_OFFCHAN_DATA_TX; its report comes with `desc`
//   sendRing(frm, len, &desc)           puts a frame on the TCL ring; its report comes with `desc`
//   free(frm)
// `offchan` is false when the two channels have become the same since the frames were queued; they then take the ring like
// all others, without a report. `blind` skips the test for the device's channel. `scratch` holds kAwdlUniScratch bytes, or as
// many as the longest frame when nothing is joined. `chosen` is the rate of first tries, a word of offchanRateCode().
template <typename Io>
void awdlUniPump(AwdlUniQueue &q, const AwdlEngineState &st, uint8_t chan, uint32_t chosen, bool offchan, bool blind,
                 uint8_t *scratch, Io &io) {
    const uint64_t startTsf = io.tsfUs();
    io.lock();
    q.meter.waitEnd(io.nowUs());
    q.watchLeave(startTsf);
    const uint32_t passes = offchan ? 2u * (q.tune.total + (q.ringOn ? q.tune.ringTotal : 0u)) : 128u;
    io.unlock();
    AwdlUniWait why = kAwdlUniNoRoom;
    for (uint32_t pass = 0u; pass < passes; ++pass) {
        const bool room = !offchan || io.room();
        const uint64_t tsf = io.tsfUs();
        uint32_t len = 0u, rate = 0u;
        io.lock();
        const uint64_t nowMs = io.nowMs();
        bool margin = false, self = false;
        int mate = -1, mates[kAwdlAmsduFrames - 1u];
        uint32_t extra = 0u;
        int idx = q.pick(nowMs, [&](const uint8_t *dst, bool ring) {
            const AwdlUniQueue::Entry &e = q.entries[q.looked];
            const bool planned = offchan && !ring;
            q.setCold(e.flow, planned && !blind && q.tune.coldTu != 0u && st.isSparse(dst, chan));
            const bool cold = q.flows[e.flow].cold;
            const AwdlUniQueue::Plan p = planned ? q.plan(e, st.findPeer(dst), chosen, nowMs) : AwdlUniQueue::Plan{};
            const uint32_t airUs = planned ? q.airUs(p) : 0u;
            const uint32_t tailTu = ring ? q.ringLeadTu() : planned ? awdlUniTailTu(airUs, q.tune.tailTu) : q.tune.sameTailTu;
            if (blind || st.isPeerOnChanNow(dst, tsf, chan, tailTu, ring ? q.tune.backTu : q.tune.headTu)) {
                if (cold && !st.isAwake(dst, tsf, nowMs, q.tune.coldTu, awdlUniTailTu(airUs, 0u))) return false;
                // The ring needs the times of the tablet's own absence to be known; WMI_OFFCHAN_DATA_TX works without them.
                const bool waits = ring || (planned && !blind && q.away.known && (cold || (q.autoOn ? p.fit : q.tune.offSelf != 0u)));
                if (!waits || q.away.clear(tsf, tailTu, q.tune.backTu)) return true;
                // A short frame costs little when it is lost at the edge of the absence, so it only waits inside.
                if (q.autoOn && planned && e.len < kAwdlAmsduMinLen && q.away.clear(tsf, awdlUniTailTu(airUs, 0u), 0u)) return true;
                self = true;
                return false;
            }
            margin = margin || st.isPeerOnChanNow(dst, tsf, chan, 0u, 0u);
            return false;
        }, [&](const uint8_t *dst) {
            return offchan && !blind && (q.tune.coldTu == 0u || !st.isSparse(dst, chan)) && io.ringPeer(dst);
        });
        const bool ring = idx >= 0 && q.entries[idx].ring;
        if (idx >= 0 && !room && !ring) {
            // Only now is the lack of room what holds a frame back.
            q.unpick(idx);
            idx = -1;
            why = kAwdlUniNoRoom;
        } else if (idx >= 0) {
            len  = q.entries[idx].len;
            // Later tries use the firmware's own choice: the most robust rate, and an internal queue that differs from the one
            // for frames with a given rate, so a cause in either of them does not hit all tries of a frame.
            const uint8_t *dst = q.flows[q.entries[idx].flow].dst;
            const AwdlPeerEntry *peer = st.findPeer(dst);
            const AwdlUniQueue::Plan p = q.plan(q.entries[idx], peer, chosen, nowMs);
            rate = !ring && q.entries[idx].sends == 0u ? p.rate : 0u;
            if (ring) mate = q.pickMate(idx);
            if (mate >= 0) {
                const uint32_t both = awdlJoinAmsdu(scratch, kAwdlRingScratch, q.entries[idx].frame, len, q.entries[mate].frame,
                                                    q.entries[mate].len);
                if (both == 0u) q.unpick(mate), mate = -1;
                else len = both;
            }
            if (offchan && rate != 0u && p.frames > 1u) {
                extra = q.pickMates(idx, p.frames, awdlAmsduLimit(peer, rate, p.maxLen), mates);
            }
            if (extra != 0u) {
                len = awdlAmsduAdd(scratch, 0u, q.entries[idx].frame, len);
                for (uint32_t k = 0u; k < extra; ++k) {
                    len = awdlAmsduAdd(scratch, len, q.entries[mates[k]].frame, q.entries[mates[k]].len);
                }
            } else if (mate < 0) {
                memcpy(scratch, q.entries[idx].frame, len);
            }
        } else {
            why = q.blocked != kAwdlUniAway ? q.blocked : self ? kAwdlUniSelfAway : margin ? kAwdlUniMargin : kAwdlUniAway;
        }
        io.unlock();
        if (idx < 0) break;

        uint32_t descId = 0u;
        const bool ok = offchan && !ring ? io.sendOffchan(scratch, len, rate, &descId) : io.sendRing(scratch, len, &descId);
        uint8_t *done = nullptr;
        io.lock();
        if (!ok) {
            q.unpick(idx);
            if (mate >= 0) q.unpick(mate);
            for (uint32_t k = 0u; k < extra; ++k) q.unpick(mates[k]);
        } else if (offchan) {
            q.sent(idx, descId, io.nowMs(), io.nowUs(), rate != 0u);
            for (uint32_t k = 0u; k < extra; ++k) q.sent(mates[k], descId, io.nowMs(), io.nowUs());
            if (rate > 0xffu || extra != 0u) q.sentFast(idx, extra, io.nowMs());
            if (mate >= 0) q.sent(mate, descId, io.nowMs(), io.nowUs());
            if (ring) q.ringStats.sent++;
            if (mate >= 0) q.ringStats.joined++;
        } else {
            done = q.finish(idx);
        }
        io.unlock();
        if (done) io.free(done);
        if (!ok) break;
    }
    io.lock();
    q.meter.waitFor(why, io.nowUs());
    io.unlock();
}

// ---- 7. Received data frames: how the other device sends ----
// Everything comes from the frame's own 802.11 header and from the descriptor the hardware delivered it with. Frames the
// hardware drops as duplicates are not seen here.
struct AwdlRxMeter {
    static constexpr uint32_t kBuckets = 8u, kStreams = 8u;
    uint32_t frames = 0u;   // unicast, one for an A-MSDU
    uint32_t group = 0u;    // group frames, in none of the others
    uint32_t retry = 0u;    // retry bit
    uint32_t pm = 0u;       // power management bit: the sender says that it goes to sleep
    uint32_t dup = 0u;      // the same sequence number as the frame before
    uint32_t old = 0u;      // an earlier one
    uint32_t gaps = 0u;     // times numbers were skipped
    uint32_t missing = 0u;  // skipped numbers
    uint32_t described = 0u; // frames whose descriptor is known; the next three are among them
    uint32_t ampdu = 0u;    // part of an A-MPDU
    uint32_t retryDiffers = 0u; // descriptor and header disagree about the retry bit; not 0 means the wrong bits are read
    uint32_t tid[16] = {};      // by the descriptor
    uint32_t headTid[17] = {};  // by the QoS control field of the header; 16: none
    uint32_t headAmpdu[17] = {}; // of those the ones in an A-MPDU
    uint32_t tidDiffers = 0u;   // descriptor and header disagree about the TID
    uint32_t slotFrames[16] = {}; // by the slot of the sender's channel sequence at the time of handling
    uint64_t slotBytes[16] = {};
    uint32_t noSlot = 0u;
    uint32_t gap[kBuckets] = {}; // time between two frames when they are handled: < 1, 2, 4 .. 64 ms and longer
    uint64_t lastUs = 0u;
    struct Stream {
        uint8_t  mac[6] = {};
        uint8_t  tid = 0u; // 16 without QoS control
        bool     used = false;
        uint16_t seq = 0u;
        uint64_t lastUs = 0u;
    };
    Stream streams[kStreams] = {};

    struct Desc { bool known, retry, ampdu; uint8_t tid; };

    // `raw` is a data frame with at least 26 bytes, `slot` that of AwdlEngineState::slotOf().
    void note(const uint8_t *raw, uint32_t len, const Desc &d, int slot, uint64_t nowUs) {
        if ((raw[4] & 1u) != 0u) {
            group++;
            return;
        }
        const bool again = (raw[1] & 0x08u) != 0u;
        frames++;
        if (again) retry++;
        if ((raw[1] & 0x10u) != 0u) pm++;
        const uint8_t qosTid = (raw[0] & 0x80u) != 0u ? raw[24] & 0x0fu : 16u;
        headTid[qosTid]++;
        if (d.known) {
            if (d.ampdu) headAmpdu[qosTid]++;
            if (qosTid < 16u && qosTid != (d.tid & 15u)) tidDiffers++;
            described++;
            if (d.ampdu) ampdu++;
            if (d.retry != again) retryDiffers++;
            tid[d.tid & 15u]++;
        }
        if (slot >= 0) {
            slotFrames[slot & 15]++;
            slotBytes[slot & 15] += len;
        } else {
            noSlot++;
        }
        if (lastUs != 0u) gap[AwdlUniMeter::bucket(nowUs > lastUs ? nowUs - lastUs : 0u, 1000u)]++;
        lastUs = nowUs;

        const uint16_t seq = static_cast<uint16_t>(rdLe16(raw + 22u) >> 4);
        Stream *s = nullptr, *oldest = &streams[0];
        for (Stream &it : streams) {
            if (it.used && it.tid == qosTid && memcmp(it.mac, raw + 10u, 6u) == 0) s = &it;
            if (!it.used ? oldest->used : oldest->used && it.lastUs < oldest->lastUs) oldest = &it;
        }
        if (!s) {
            *oldest = Stream{};
            memcpy(oldest->mac, raw + 10u, 6u);
            oldest->tid = qosTid;
            oldest->used = true;
            oldest->seq = seq;
            oldest->lastUs = nowUs;
            return;
        }
        const uint32_t step = (seq - s->seq) & 0x0fffu;
        s->lastUs = nowUs;
        if (step == 0u) {
            dup++;
        } else if (step >= 0x800u) {
            old++;
            return;
        } else if (step > 1u) {
            gaps++;
            missing += step - 1u;
        }
        s->seq = seq;
    }
};

// The last MIF of each device in the peer table as it arrived, for `s6 wifi awdl mif`.
struct AwdlMifStore {
    static constexpr uint32_t kBytes = 1024u, kMaxDumps = 40u, kLine = 32u;
    static constexpr uint32_t kGapMs = 500u;
    struct Mif {
        uint8_t  mac[6] = {};
        uint16_t len = 0u;  // as it arrived; more than kBytes are cut
        uint8_t  body[kBytes] = {};
    };
    Mif      mifs[kAwdlMaxPeers] = {};
    uint32_t dumps = 0u;
    uint64_t dumpMs = 0u;

    void keep(uint32_t i, const uint8_t mac[6], const uint8_t *body, uint32_t len) {
        if (i >= kAwdlMaxPeers) return;
        Mif &m = mifs[i];
        memcpy(m.mac, mac, 6u);
        m.len = static_cast<uint16_t>(len < 0xffffu ? len : 0xffffu);
        memcpy(m.body, body, len < kBytes ? len : kBytes);
    }

    // The MIF to print of device `i`, whose address is `mac`, or nullptr: none there, too many printed, or too soon.
    const Mif *take(uint32_t i, const uint8_t mac[6], uint64_t nowMs) {
        if (i >= kAwdlMaxPeers || mifs[i].len == 0u || memcmp(mifs[i].mac, mac, 6u) != 0) return nullptr;
        if (dumps >= kMaxDumps || (dumps != 0u && nowMs < dumpMs + kGapMs)) return nullptr;
        dumps++;
        dumpMs = nowMs;
        return &mifs[i];
    }

    // Calls line(type, length, at, bytes, count) for every TLV in pieces of at most kLine bytes, once for an empty one. A TLV
    // that is longer than what is there is cut.
    template <typename Line>
    static void each(const Mif &m, Line line) {
        const uint32_t end = m.len < kBytes ? m.len : kBytes;
        for (uint32_t pos = kAwdlAfHdrLen; pos + 3u <= end;) {
            const uint32_t len = rdLe16(m.body + pos + 1u), type = m.body[pos];
            pos += 3u;
            const uint32_t have = len < end - pos ? len : end - pos;
            uint32_t at = 0u;
            do {
                const uint32_t n = have - at < kLine ? have - at : kLine;
                line(type, len, at, m.body + pos + at, n);
                at += n;
            } while (at < have);
            pos += have;
        }
    }
};

// ---- 8. ADDBA responses that were not acknowledged ----
// Without the response the other device sends every frame on its own. It is sent again with the token of the request, as long
// as the reorder queue it promises exists.
struct AwdlAddbaResponses {
    static constexpr uint32_t kResends = 3u, kItems = 4u;
    static constexpr uint32_t kGapMs = 30u;    // before the first resend, then doubled: one absence must not use up all of them
    static constexpr uint32_t kKeepMs = 1000u; // after this time the other device has given its request up
    struct Item {
        bool     used = false;
        bool     due = false;   // not acknowledged, to be sent again
        uint8_t  mac[6] = {};
        uint8_t  token = 0u;
        uint8_t  tid = 0u;
        uint8_t  resends = 0u;
        uint16_t status = 0u;
        uint16_t window = 0u;
        uint32_t descId = 0u;
        uint64_t atMs = 0u;     // of the request
        uint64_t dueMs = 0u;    // not sent again before
    };
    Item items[kItems] = {};
    uint32_t resentIds[2u * kItems] = {}; // descIds of resends without a report, also of items that are gone; 0 is free
    uint32_t resentPos = 0u;
    uint32_t acked = 0u, resent = 0u, given = 0u; // given up: after kResends or kKeepMs

    // The response to a new request went out with `descId`. It replaces the one for an earlier request.
    void sent(const uint8_t mac[6], uint8_t token, uint8_t tid, uint16_t status, uint16_t window, uint32_t descId, uint64_t nowMs) {
        forget(mac, tid);
        Item *it = &items[0];
        for (Item &i : items) {
            if (!i.used ? it->used : it->used && i.atMs < it->atMs) it = &i;
        }
        *it = Item{};
        it->used = true;
        memcpy(it->mac, mac, 6u);
        it->token = token;
        it->tid = tid;
        it->status = status;
        it->window = window;
        it->descId = descId;
        it->atMs = nowMs;
    }

    // The firmware's report for a management frame; 0 means acknowledged. True when the frame was a resend.
    bool report(uint32_t descId, uint32_t status, uint64_t nowMs) {
        bool resend = false;
        for (uint32_t &id : resentIds) {
            if (descId == 0u || id != descId) continue;
            id = 0u;
            resend = true;
        }
        for (Item &i : items) {
            if (!i.used || i.due || i.descId != descId) continue;
            if (status == 0u) {
                acked++;
                i.used = false;
            } else if (i.resends >= kResends) {
                given++;
                i.used = false;
            } else {
                i.due = true;
                i.dueMs = nowMs + (kGapMs << i.resends);
            }
            break;
        }
        return resend;
    }

    // The next response to send again to a device for which `ready(mac)` holds, or nullptr. resentAs() has to follow.
    // `agreed(mac, tid)`: the reorder queue still has the window of the response. An acceptance without it is dropped: the
    // other device would send A-MPDUs into a queue with a small window and another start.
    template <typename Agreed, typename Ready>
    Item *next(uint64_t nowMs, Agreed agreed, Ready ready) {
        for (Item &i : items) {
            if (!i.used) continue;
            if (nowMs >= i.atMs + kKeepMs) {
                if (i.due) given++;
                i.used = false;
                continue;
            }
            if (!i.due) continue;
            if (i.status == 0u && !agreed(i.mac, i.tid)) {
                i.used = false;
                continue;
            }
            if (nowMs >= i.dueMs && ready(i.mac)) return &i;
        }
        return nullptr;
    }

    void resentAs(Item &i, uint32_t descId) {
        i.due = false;
        i.descId = descId;
        i.resends++;
        resent++;
        resentIds[resentPos++ % (2u * kItems)] = descId;
    }

    void forget(const uint8_t mac[6], uint8_t tid) {
        for (Item &i : items) {
            if (i.used && i.tid == tid && memcmp(i.mac, mac, 6u) == 0) i.used = false;
        }
    }

    // The peer of this device is deleted, and its reorder queues with it.
    void forgetAll(const uint8_t mac[6]) {
        for (Item &i : items) {
            if (i.used && memcmp(i.mac, mac, 6u) == 0) i.used = false;
        }
    }

    // The interface went down. The counters stay.
    void forgetAll() {
        for (Item &i : items) i.used = false;
    }

    bool any() const {
        for (const Item &i : items) {
            if (i.used) return true;
        }
        return false;
    }
};

// ---- Parking vdev 1 on the station's channel while AWDL is idle ----
// With vdev 1 on another channel than the station, the firmware gives each channel half of the radio's time, in turns of one
// beacon interval (100 TU), whatever the AWDL channel sequence asks for; every station frame then waits up to 100 ms. Idle Macs
// and iPhones spend at most three of the sixteen 64 TU slots on the AWDL channel. While nothing needs more, vdev 1 sits on the
// station's channel ("parked"), and the tablet goes to the AWDL channel only for a few slots of each sequence, with a passive
// remain-on-channel scan that starts at the slot's start. Anything that needs AWDL for real moves vdev 1 back at once.

// The 5 GHz 80 MHz block of a channel, 0 outside 5 GHz.
inline constexpr uint32_t awdlBlock80(uint8_t ch) {
    return (ch >= 36u && ch <= 64u)    ? 1u + (ch - 36u) / 16u
         : (ch >= 100u && ch <= 144u) ? 3u + (ch - 100u) / 16u
         : (ch >= 149u && ch <= 177u) ? 6u + (ch - 149u) / 16u
                                      : 0u;
}

// Whether `ch` is the station's channel `staCh` or in its 80 MHz block; sequences name the station's slots by a channel of
// that block (44 for a station on 40).
inline constexpr bool awdlOnStaChan(uint8_t ch, uint8_t staCh) {
    return ch != 0u && staCh != 0u && (ch == staCh || (awdlBlock80(ch) != 0u && awdlBlock80(ch) == awdlBlock80(staCh)));
}

// Whether slot channel `ch` is the AWDL channel `awdlCh` (or in its block) and not the station's.
inline constexpr bool awdlOnAwdlChan(uint8_t ch, uint8_t awdlCh, uint8_t staCh) {
    return ch != 0u && !awdlOnStaChan(ch, staCh) &&
           (ch == awdlCh || (awdlBlock80(ch) != 0u && awdlBlock80(ch) == awdlBlock80(awdlCh)));
}

inline uint32_t awdlAwaySlots(const uint8_t seq[16], uint8_t awdlCh, uint8_t staCh) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) n += awdlOnAwdlChan(seq[i], awdlCh, staCh) ? 1u : 0u;
    return n;
}

// The channel to start AWDL on from the sequence in force (the country's default, or one set through the ioctl): its first
// 5 GHz slot that is not the station's, slot 0 when there is none. Slot 0 of the US default is 44, the station's block for a
// station on 40.
inline uint8_t awdlStartChan(const uint8_t seq[16], uint8_t staCh) {
    for (uint32_t i = 0u; i < 16u; ++i) {
        if (seq[i] >= 36u && !awdlOnStaChan(seq[i], staCh)) return seq[i];
    }
    return seq[0];
}

// DFS channels (52 to 64, 100 to 144). vdev 1 is not parked on them by itself: starting it there can ask the firmware for radar
// detection, which nobody has looked at.
inline constexpr bool awdlDfsChan(uint8_t ch) { return (ch >= 52u && ch <= 64u) || (ch >= 100u && ch <= 144u); }

// Whether a device heard in the last `freshMs` spends more than `idleSlots` slots of its sequence on the AWDL channel, as Macs
// and iPhones do while they look for devices or send to one. Such a device may be about to send to the tablet, and frames it
// sends while the tablet is parked arrive only during a visit, if the firmware passes them on during a scan at all. A device
// whose own station is on the AWDL channel also counts: its slots cannot be told from those of a search.
inline bool awdlPeerBusy(const AwdlPeerEntry *peers, uint32_t nPeers, uint8_t awdlCh, uint8_t staCh, uint32_t idleSlots,
                         uint64_t nowMs, uint32_t freshMs) {
    for (uint32_t p = 0u; p < nPeers; ++p) {
        const AwdlPeerEntry &e = peers[p];
        if (!e.inUse || !e.hasChanSeq || nowMs >= e.lastSeenMs + freshMs) continue;
        if (awdlAwaySlots(e.chanSeq, awdlCh, staCh) > idleSlots) return true;
    }
    return false;
}

struct AwdlPark {
    static constexpr uint32_t kIdleSlots = 3u;   // the most AWDL slots of an idle sequence: macOS asks for 1 to 3
    static constexpr uint32_t kCalmMs = 3000u;   // parking waits this long after the last reason against it
    static constexpr uint32_t kDataMs = 2000u;   // an AWDL data frame this recently keeps vdev 1 on the AWDL channel
    static constexpr uint32_t kPeerMs = 5000u;   // a device heard this recently counts for awdlPeerBusy()
    static constexpr uint32_t kRetryMs = 1000u;  // after the first failure on a station; it doubles with each further one
    // Failures on one station (channel and association) before parking stops until the station changes: a move the firmware
    // refused, or visits whose frames it refused. Each move that fails blocks the worker for up to a second and restarts vdev 1.
    static constexpr uint32_t kStrikes = 3u;
    enum Policy : uint8_t { kPolicyOff = 0u, kPolicyAuto = 1u, kPolicyForce = 2u };
    // Why vdev 1 is not parked (kWhyNone: it may be).
    enum Why : uint8_t {
        kWhyNone = 0u, kWhyOff, kWhyStation, kWhySlots, kWhyTraffic, kWhyAction, kWhyData, kWhyPeer, kWhyDfs,
        kWhyRefused, kWhyGaveUp, kWhyCount
    };
    // wifip2pd on macOS 27 does not set the sequence: it reads the driver's (APPLE80211_IOC_AWDL_SYNC_CHANNEL_SEQUENCE get) and
    // logs it as "Updated AWDL channel sequence". A sequence set with that ioctl still limits parking to idle sequences.
    struct In {
        uint8_t  want[16] = {};   // a sequence set through the ioctl, channel numbers, 0 for none
        bool     haveWant = false;
        uint8_t  awdlCh = 0u;     // the AWDL channel of the interface
        uint8_t  staCh = 0u;      // the station's channel, 0 without one
        uint64_t staKey = 0u;     // changes with the station's channel and with each association
        bool     traffic = false; // wifip2pd registered peer traffic that needs AWDL
        bool     action = false;  // frames of wifip2pd wait to go out
        bool     peerBusy = false;// awdlPeerBusy()
        bool     refused = false; // parked, and the firmware refused the management frames of the visits (AwdlRestarts::kErrors)
        uint64_t lastDataMs = 0u; // last AWDL data frame in or out, 0 for none
        uint64_t nowMs = 0u;
    };

    // Off until the parked visits are known to keep the tablet visible: `s6 wifi awdl park auto` turns it on.
    uint8_t  policy = kPolicyOff;
    bool     parked = false;
    uint8_t  why = kWhyNone;
    bool     calm = false;
    uint64_t calmSinceMs = 0u;
    uint64_t retryMs = 0u;
    uint64_t strikeKey = 0u;
    uint32_t strikes = 0u;     // failures on the station of strikeKey
    uint32_t parks = 0u, unparks = 0u, fails = 0u;
    uint32_t ended[kWhyCount] = {}; // parks ended, by reason

    // kPolicyForce parks whenever there is a station on another channel, DFS included; for measurements.
    uint8_t blocker(const In &in) const {
        if (policy == kPolicyOff) return kWhyOff;
        // One channel has nothing to share. Inside one 80 MHz block (149 and 157) the slots of the two cannot be told apart.
        if (in.awdlCh == 0u || in.staCh == 0u || awdlOnStaChan(in.awdlCh, in.staCh)) return kWhyStation;
        if (in.refused) return kWhyRefused;
        if (strikes >= kStrikes && in.staKey == strikeKey) return kWhyGaveUp;
        if (policy == kPolicyForce) return kWhyNone;
        if (awdlDfsChan(in.staCh)) return kWhyDfs;
        if (in.haveWant && awdlAwaySlots(in.want, in.awdlCh, in.staCh) > kIdleSlots) return kWhySlots;
        if (in.traffic) return kWhyTraffic;
        if (in.action) return kWhyAction;
        if (in.lastDataMs != 0u && in.nowMs < in.lastDataMs + kDataMs) return kWhyData;
        if (in.peerBusy) return kWhyPeer;
        return kWhyNone;
    }

    // Whether vdev 1 should be parked now. Leaving is at once; parking waits until no reason against it has been seen for
    // kCalmMs, and until retryMs after a failure.
    bool want(const In &in) {
        if (in.staKey != strikeKey) {
            strikeKey = in.staKey;
            strikes = 0u;
        }
        why = blocker(in);
        if (why != kWhyNone) {
            calm = false;
            return false;
        }
        if (parked) return true;
        if (!calm) {
            calm = true;
            calmSinceMs = in.nowMs;
        }
        return in.nowMs >= calmSinceMs + kCalmMs && in.nowMs >= retryMs;
    }

    // The driver tried to move vdev 1 as want() asked.
    void moved(bool toParked, bool ok, uint64_t nowMs) {
        if (!ok) {
            fails++;
            strike(nowMs);
            parked = false; // a failed move leaves vdev 1 to the recovery, which starts it on the AWDL channel
            return;
        }
        if (toParked) parks++;
        else {
            unparks++;
            ended[why < kWhyCount ? why : 0u]++;
            if (why == kWhyRefused) strike(nowMs);
        }
        parked = toParked;
    }

    // vdev 1 was started again on the AWDL channel by other code (a start, a new address, a stop).
    void reset() {
        parked = false;
        calm = false;
    }

    // A new policy from the console; it also forgets the failures.
    void setPolicy(uint8_t p) {
        policy = p;
        strikes = 0u;
        retryMs = 0u;
    }

private:
    void strike(uint64_t nowMs) {
        strikes++;
        const uint32_t shift = strikes <= kStrikes ? strikes - 1u : kStrikes - 1u;
        retryMs = nowMs + (static_cast<uint64_t>(kRetryMs) << shift);
        calm = false;
    }
};

// The slots an idle Mac spends on the AWDL channel (2 and 10). Parked visits take them when nothing else names a slot, so that
// the tablet keeps listening and announcing with no device heard, as when it is the master alone.
constexpr uint16_t kAwdlParkIdleMask = static_cast<uint16_t>((1u << 2) | (1u << 10));

// Slots of one sequence to visit while parked, at most `maxVisits`: those of the device the tablet takes its times from
// (`masterSeq`, null when the tablet is the master), so that it keeps hearing it; then those of `want`, a sequence set through
// the ioctl (all 0 without one); then those of devices that spend at most AwdlEngineState::kSparseSlots slots on the AWDL
// channel, as idle Macs and iPhones do. Devices on it for more slots are found in any of them. With none of these, the slots
// of kAwdlParkIdleMask: the result is never empty while `maxVisits` is not 0. Slots are counted in the master's phase, which
// synchronised devices share.
inline uint16_t awdlParkVisitMask(const uint8_t want[16], const uint8_t *masterSeq, const AwdlPeerEntry *peers, uint32_t nPeers,
                                  uint8_t awdlCh, uint8_t staCh, uint32_t maxVisits) {
    uint32_t score[16] = {};
    for (uint32_t i = 0u; i < 16u; ++i) {
        if (masterSeq && awdlOnAwdlChan(masterSeq[i], awdlCh, staCh)) score[i] += 1024u;
        if (want && awdlOnAwdlChan(want[i], awdlCh, staCh)) score[i] += 64u;
    }
    for (uint32_t p = 0u; p < nPeers; ++p) {
        if (!peers[p].inUse || !peers[p].hasChanSeq) continue;
        const uint32_t n = awdlAwaySlots(peers[p].chanSeq, awdlCh, staCh);
        if (n == 0u || n > AwdlEngineState::kSparseSlots) continue;
        for (uint32_t i = 0u; i < 16u; ++i) score[i] += awdlOnAwdlChan(peers[p].chanSeq[i], awdlCh, staCh) ? 1u : 0u;
    }
    uint16_t mask = 0u;
    for (uint32_t k = 0u; k < maxVisits; ++k) {
        uint32_t best = 16u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (score[i] != 0u && !(mask & (1u << i)) && (best == 16u || score[i] > score[best])) best = i;
        }
        if (best == 16u) break;
        mask = static_cast<uint16_t>(mask | (1u << best));
    }
    if (mask != 0u) return mask;
    for (uint32_t i = 0u, k = 0u; i < 16u && k < maxVisits; ++i) {
        if (!(kAwdlParkIdleMask & (1u << i))) continue;
        mask = static_cast<uint16_t>(mask | (1u << i));
        k++;
    }
    return mask;
}

// The sequence the tablet announces while parked: the AWDL channel in the visited slots, the station slots of `want` (a
// sequence set through the ioctl), nothing elsewhere. Devices then send to it only while it is there.
inline void awdlParkAdvert(uint16_t mask, const uint8_t want[16], uint8_t awdlCh, uint8_t staCh, uint8_t out[16]) {
    for (uint32_t i = 0u; i < 16u; ++i) {
        out[i] = (mask & (1u << i)) ? awdlCh : (want && awdlOnStaChan(want[i], staCh)) ? want[i] : 0u;
    }
}

// When to start the visits of `mask`. A visit begins `leadUs` before its slot, so that the firmware is on the AWDL channel when
// the slot starts, and lasts `dwellMs` into it; one that missed its start still goes when enough of the dwell is left.
struct AwdlParkVisits {
    static constexpr uint32_t kMinDwellMs = 20u; // buildWmiStartRocScanCmd() makes a shorter dwell this long
    uint16_t mask = 0u;
    uint32_t dwellMs = 32u; // the first half of the slot; a device that is idle listens at its start
    uint32_t leadUs = 3000u;
    bool     have = false;
    uint16_t lastSeq = 0u;  // the slot of the last visit

    // The dwell in ms of a visit to start now, 0 for none. `slotSeq` counts slots, `leftUs` is the time left in slot `slotSeq`.
    uint32_t plan(uint16_t slotSeq, uint32_t leftUs) {
        const uint16_t next = static_cast<uint16_t>(slotSeq + 1u);
        if (visit(next) && leftUs <= leadUs) {
            lastSeq = next;
            have = true;
            return dwellMs + (leftUs + 999u) / 1000u;
        }
        const uint32_t intoMs = leftUs < kAwdlSlotUs ? (kAwdlSlotUs - leftUs) / 1000u : 0u;
        if (visit(slotSeq) && intoMs + kMinDwellMs <= dwellMs) {
            lastSeq = slotSeq;
            have = true;
            return dwellMs - intoMs;
        }
        return 0u;
    }

private:
    bool visit(uint16_t seq) const { return (mask & (1u << (seq & 0x0fu))) && !(have && lastSeq == seq); }
};

} // namespace opd2515_awdl
